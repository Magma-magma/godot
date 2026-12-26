/**************************************************************************/
/*  raycast_occlusion_cull.cpp                                            */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "raycast_occlusion_cull.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/math/projection.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/os.h"

#include <cstring>

#ifdef __SSE2__
#include <pmmintrin.h>
#endif

RaycastOcclusionCull *RaycastOcclusionCull::raycast_singleton = nullptr;

void RaycastOcclusionCull::RaycastHZBuffer::raycast(RTCScene p_scene, const Transform3D &p_cam_transform, const Vector3 &p_near_bottom_left, const Vector2 &p_near_extents, real_t p_z_far, bool p_cam_orthogonal) {
	debug_tex_range = p_z_far * 1.05f;
	if (!p_scene) {
		// Embree commits the first scene asynchronously. Until it is ready all rays miss.
		for (int i = 0; i < sizes[0].width * sizes[0].height; i++) {
			mips[0][i] = debug_tex_range;
		}
		return;
	}

	CameraRayThreadData td;
	td.scene = p_scene;
	td.z_near = -p_near_bottom_left.z;
	td.z_far = debug_tex_range;
	td.camera_pos = p_cam_transform.origin;
	td.camera_dir = -p_cam_transform.basis.get_column(2);
	td.camera_orthogonal = p_cam_orthogonal;

	// Calculate the world coordinates of the viewport.
	td.pixel_corner = p_cam_transform.xform(p_near_bottom_left);
	Vector3 top_corner_world = p_cam_transform.xform(p_near_bottom_left + Vector3(0, p_near_extents.y, 0));
	Vector3 right_corner_world = p_cam_transform.xform(p_near_bottom_left + Vector3(p_near_extents.x, 0, 0));
	td.pixel_u_interp = right_corner_world - td.pixel_corner;
	td.pixel_v_interp = top_corner_world - td.pixel_corner;

	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	const int rows = Math::division_round_up(sizes[0].height, TILE_SIZE);
	// Limit the number of queued jobs on small buffers. Workers take another
	// group of four scanlines whenever they finish their current group.
	constexpr int rays_per_task = 2048;
	const int jobs = Math::division_round_up(sizes[0].width * sizes[0].height, rays_per_task);
	const int tasks = MIN(rows, MIN(jobs, MAX(1, pool->get_thread_count())));
	if (tasks == 1) {
		for (int i = 0; i < rows; i++) {
			_raycast_row(i, &td);
		}
		return;
	}
	WorkerThreadPool::GroupID group = pool->add_template_group_task(this, &RaycastHZBuffer::_raycast_row, &td, rows, tasks, true, SNAME("RaycastOcclusionCullRaycast"));
	pool->wait_for_group_task_completion(group);
}

void RaycastOcclusionCull::RaycastHZBuffer::_raycast_row(uint32_t p_row, const CameraRayThreadData *p_data) {
	// One worker owns these four scanlines from ray generation through depth output.
	const int width = sizes[0].width;
	const int height = sizes[0].height;
	const int top = p_row * TILE_SIZE;
	const int rows = MIN(TILE_SIZE, height - top);
	float *depth = mips[0] + top * width;
	Vector3 row_offset[TILE_SIZE];
	for (int y = 0; y < TILE_SIZE; y++) {
		const float v = (float(top + y) + 0.5f) / height;
		row_offset[y] = v * p_data->pixel_v_interp;
	}

	alignas(64) int masks[TILE_RAYS];
	alignas(64) RTCRayHit16 tile = {};
	for (int j = 0; j < TILE_RAYS; j++) {
		masks[j] = -1;
		tile.ray.mask[j] = ~0U;
		if (p_data->camera_orthogonal) {
			tile.ray.dir_x[j] = p_data->camera_dir.x;
			tile.ray.dir_y[j] = p_data->camera_dir.y;
			tile.ray.dir_z[j] = p_data->camera_dir.z;
			tile.ray.tnear[j] = p_data->z_near;
		} else {
			tile.ray.org_x[j] = p_data->camera_pos.x;
			tile.ray.org_y[j] = p_data->camera_pos.y;
			tile.ray.org_z[j] = p_data->camera_pos.z;
		}
	}

	for (int left = 0; left < width; left += TILE_SIZE) {
		Vector3 column[TILE_SIZE];
		for (int x = 0; x < TILE_SIZE; x++) {
			const float u = (float(left + x) + 0.5f) / width;
			column[x] = p_data->pixel_corner + u * p_data->pixel_u_interp;
		}

		if (p_data->camera_orthogonal) {
			const Vector3 near_offset = p_data->camera_dir * p_data->z_near;
			for (int j = 0; j < TILE_RAYS; j++) {
				const Vector3 origin = column[j % TILE_SIZE] + row_offset[j / TILE_SIZE] - near_offset;
				tile.ray.org_x[j] = origin.x;
				tile.ray.org_y[j] = origin.y;
				tile.ray.org_z[j] = origin.z;
			}
		} else {
			for (int j = 0; j < TILE_RAYS; j++) {
				const Vector3 pixel_pos = column[j % TILE_SIZE] + row_offset[j / TILE_SIZE];
				const Vector3 dir = (pixel_pos - p_data->camera_pos).normalized();
				tile.ray.dir_x[j] = dir.x;
				tile.ray.dir_y[j] = dir.y;
				tile.ray.dir_z[j] = dir.z;
				tile.ray.tnear[j] = p_data->z_near / dir.dot(p_data->camera_dir);
			}
		}
		for (int j = 0; j < TILE_RAYS; j++) {
			tile.ray.tfar[j] = p_data->z_far;
			tile.hit.geomID[j] = RTC_INVALID_GEOMETRY_ID;
		}

		RTCRayQueryContext context;
		rtcInitRayQueryContext(&context);
		RTCIntersectArguments args;
		rtcInitIntersectArguments(&args);
		args.flags = RTC_RAY_QUERY_FLAG_COHERENT;
		args.context = &context;
		rtcIntersect16(masks, p_data->scene, &tile, &args);

		const int columns = MIN(TILE_SIZE, width - left);
		for (int y = 0; y < rows; y++) {
			memcpy(depth + y * width + left, tile.ray.tfar + y * TILE_SIZE, columns * sizeof(float));
		}
	}
}

////////////////////////////////////////////////////////

bool RaycastOcclusionCull::is_occluder(RID p_rid) {
	return occluder_owner.owns(p_rid);
}

RID RaycastOcclusionCull::occluder_allocate() {
	return occluder_owner.allocate_rid();
}

void RaycastOcclusionCull::occluder_initialize(RID p_occluder) {
	Occluder *occluder = memnew(Occluder);
	occluder_owner.initialize_rid(p_occluder, occluder);
}

void RaycastOcclusionCull::occluder_set_mesh(RID p_occluder, const PackedVector3Array &p_vertices, const PackedInt32Array &p_indices) {
	Occluder *occluder = occluder_owner.get_or_null(p_occluder);
	ERR_FAIL_NULL(occluder);

	occluder->vertices = p_vertices;
	occluder->indices = p_indices;

	for (const InstanceID &E : occluder->users) {
		RID scenario_rid = E.scenario;
		RID instance_rid = E.instance;
		ERR_CONTINUE(!scenarios.has(scenario_rid));
		Scenario &scenario = scenarios[scenario_rid];
		ERR_CONTINUE(!scenario.instances.has(instance_rid));

		if (!scenario.dirty_instances.has(instance_rid)) {
			scenario.dirty_instances.insert(instance_rid);
			scenario.dirty_instances_array.push_back(instance_rid);
		}
	}
}

void RaycastOcclusionCull::free_occluder(RID p_occluder) {
	Occluder *occluder = occluder_owner.get_or_null(p_occluder);
	ERR_FAIL_NULL(occluder);
	memdelete(occluder);
	occluder_owner.free(p_occluder);
}

////////////////////////////////////////////////////////

void RaycastOcclusionCull::add_scenario(RID p_scenario) {
	ERR_FAIL_COND(scenarios.has(p_scenario));
	scenarios[p_scenario] = Scenario();
}

void RaycastOcclusionCull::remove_scenario(RID p_scenario) {
	Scenario *scenario = scenarios.getptr(p_scenario);
	ERR_FAIL_NULL(scenario);
	scenario->free();
	scenarios.erase(p_scenario);
}

void RaycastOcclusionCull::scenario_set_instance(RID p_scenario, RID p_instance, RID p_occluder, const Transform3D &p_xform, bool p_enabled) {
	ERR_FAIL_COND(!scenarios.has(p_scenario));
	Scenario &scenario = scenarios[p_scenario];

	if (!scenario.instances.has(p_instance)) {
		scenario.instances[p_instance] = OccluderInstance();
	}

	OccluderInstance &instance = scenario.instances[p_instance];

	bool changed = false;

	if (instance.removed) {
		instance.removed = false;
		scenario.removed_instances.erase(p_instance);
		changed = true; // It was removed and re-added, we might have missed some changes
	}

	if (instance.occluder != p_occluder) {
		Occluder *old_occluder = occluder_owner.get_or_null(instance.occluder);
		if (old_occluder) {
			old_occluder->users.erase(InstanceID(p_scenario, p_instance));
		}

		instance.occluder = p_occluder;

		if (p_occluder.is_valid()) {
			Occluder *occluder = occluder_owner.get_or_null(p_occluder);
			ERR_FAIL_NULL(occluder);
			occluder->users.insert(InstanceID(p_scenario, p_instance));
		}
		changed = true;
	}

	if (instance.xform != p_xform) {
		scenario.instances[p_instance].xform = p_xform;
		changed = true;
	}

	if (instance.enabled != p_enabled) {
		instance.enabled = p_enabled;
		scenario.dirty = true; // The scenario needs a scene re-build, but the instance doesn't need update
	}

	if (changed && !scenario.dirty_instances.has(p_instance)) {
		scenario.dirty_instances.insert(p_instance);
		scenario.dirty_instances_array.push_back(p_instance);
		scenario.dirty = true;
	}
}

void RaycastOcclusionCull::scenario_remove_instance(RID p_scenario, RID p_instance) {
	ERR_FAIL_COND(!scenarios.has(p_scenario));
	Scenario &scenario = scenarios[p_scenario];

	if (scenario.instances.has(p_instance)) {
		OccluderInstance &instance = scenario.instances[p_instance];

		if (!instance.removed) {
			Occluder *occluder = occluder_owner.get_or_null(instance.occluder);
			if (occluder) {
				occluder->users.erase(InstanceID(p_scenario, p_instance));
			}

			scenario.removed_instances.push_back(p_instance);
			instance.removed = true;
		}
	}
}

void RaycastOcclusionCull::Scenario::_update_dirty_instance_thread(int p_idx, RID *p_instances) {
	_update_dirty_instance(p_idx, p_instances);
}

void RaycastOcclusionCull::Scenario::_update_dirty_instance(int p_idx, RID *p_instances) {
	OccluderInstance *occ_inst = instances.getptr(p_instances[p_idx]);

	if (!occ_inst) {
		return;
	}

	Occluder *occ = raycast_singleton->occluder_owner.get_or_null(occ_inst->occluder);

	if (!occ) {
		return;
	}

	int vertices_size = occ->vertices.size();

	// Embree requires the last element to be readable by a 16-byte SSE load instruction, so we add padding to be safe.
	occ_inst->xformed_vertices.resize(3 * vertices_size + 3);

	const Vector3 *read_ptr = occ->vertices.ptr();
	float *write_ptr = occ_inst->xformed_vertices.ptr();

	if (vertices_size > 1024) {
		TransformThreadData td;
		td.xform = occ_inst->xform;
		td.read = read_ptr;
		td.write = write_ptr;
		td.vertex_count = vertices_size;
		td.thread_count = WorkerThreadPool::get_singleton()->get_thread_count();
		WorkerThreadPool::GroupID group_task = WorkerThreadPool::get_singleton()->add_template_group_task(this, &Scenario::_transform_vertices_thread, &td, td.thread_count, -1, true, SNAME("RaycastOcclusionCull"));
		WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group_task);

	} else {
		_transform_vertices_range(read_ptr, write_ptr, occ_inst->xform, 0, vertices_size);
	}

	occ_inst->indices.resize(occ->indices.size());
	memcpy(occ_inst->indices.ptr(), occ->indices.ptr(), occ->indices.size() * sizeof(int32_t));
}

void RaycastOcclusionCull::Scenario::_transform_vertices_thread(uint32_t p_thread, TransformThreadData *p_data) {
	uint32_t vertex_total = p_data->vertex_count;
	uint32_t total_threads = p_data->thread_count;
	uint32_t from = p_thread * vertex_total / total_threads;
	uint32_t to = (p_thread + 1 == total_threads) ? vertex_total : ((p_thread + 1) * vertex_total / total_threads);
	_transform_vertices_range(p_data->read, p_data->write, p_data->xform, from, to);
}

void RaycastOcclusionCull::Scenario::_transform_vertices_range(const Vector3 *p_read, float *p_write, const Transform3D &p_xform, int p_from, int p_to) {
	float *floats_w = p_write + 3 * p_from;
	for (int i = p_from; i < p_to; i++) {
		const Vector3 p = p_xform.xform(p_read[i]);
		floats_w[0] = p.x;
		floats_w[1] = p.y;
		floats_w[2] = p.z;
		floats_w += 3;
	}
}

void RaycastOcclusionCull::Scenario::free() {
	if (commit_thread) {
		if (commit_thread->is_started()) {
			commit_thread->wait_to_finish();
		}
		memdelete(commit_thread);
		commit_thread = nullptr;
	}

	for (int i = 0; i < 2; i++) {
		if (ebr_scene[i]) {
			rtcReleaseScene(ebr_scene[i]);
			ebr_scene[i] = nullptr;
		}
	}
}

void RaycastOcclusionCull::Scenario::_commit_scene(void *p_ud) {
	Scenario *scenario = (Scenario *)p_ud;
	int commit_idx = 1 - (scenario->current_scene_idx);
	rtcCommitScene(scenario->ebr_scene[commit_idx]);
	scenario->commit_done = true;
}

void RaycastOcclusionCull::Scenario::update() {
	ERR_FAIL_NULL(singleton);

	if (commit_thread == nullptr) {
		commit_thread = memnew(Thread);
	}

	if (commit_thread->is_started()) {
		if (commit_done) {
			commit_thread->wait_to_finish();
			current_scene_idx = 1 - current_scene_idx;
		} else {
			return;
		}
	}

	if (!dirty && removed_instances.is_empty() && dirty_instances_array.is_empty()) {
		return;
	}

	for (const RID &scenario : removed_instances) {
		instances.erase(scenario);
	}

	if (dirty_instances_array.size() / WorkerThreadPool::get_singleton()->get_thread_count() > 128) {
		// Lots of instances, use per-instance threading
		WorkerThreadPool::GroupID group_task = WorkerThreadPool::get_singleton()->add_template_group_task(this, &Scenario::_update_dirty_instance_thread, dirty_instances_array.ptr(), dirty_instances_array.size(), -1, true, SNAME("RaycastOcclusionCullUpdate"));
		WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group_task);

	} else {
		// Few instances, use threading on the vertex transforms
		for (unsigned int i = 0; i < dirty_instances_array.size(); i++) {
			_update_dirty_instance(i, dirty_instances_array.ptr());
		}
	}

	dirty_instances.clear();
	dirty_instances_array.clear();
	removed_instances.clear();

	if (raycast_singleton->ebr_device == nullptr) {
		raycast_singleton->_init_embree();
	}

	int next_scene_idx = 1 - current_scene_idx;
	RTCScene &next_scene = ebr_scene[next_scene_idx];

	if (next_scene) {
		rtcReleaseScene(next_scene);
	}

	next_scene = rtcNewScene(raycast_singleton->ebr_device);
	rtcSetSceneBuildQuality(next_scene, RTCBuildQuality(raycast_singleton->build_quality));

	for (const KeyValue<RID, OccluderInstance> &E : instances) {
		const OccluderInstance *occ_inst = &E.value;
		const Occluder *occ = raycast_singleton->occluder_owner.get_or_null(occ_inst->occluder);

		if (!occ || !occ_inst->enabled) {
			continue;
		}

		RTCGeometry geom = rtcNewGeometry(raycast_singleton->ebr_device, RTC_GEOMETRY_TYPE_TRIANGLE);
		rtcSetSharedGeometryBuffer(geom, RTC_BUFFER_TYPE_VERTEX, 0, RTC_FORMAT_FLOAT3, occ_inst->xformed_vertices.ptr(), 0, sizeof(float) * 3, occ_inst->xformed_vertices.size() / 3);
		rtcSetSharedGeometryBuffer(geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3, occ_inst->indices.ptr(), 0, sizeof(uint32_t) * 3, occ_inst->indices.size() / 3);
		rtcCommitGeometry(geom);
		rtcAttachGeometry(next_scene, geom);
		rtcReleaseGeometry(geom);
	}

	dirty = false;
	commit_done = false;
	commit_thread->start(&Scenario::_commit_scene, this);
}

////////////////////////////////////////////////////////

void RaycastOcclusionCull::add_buffer(RID p_buffer) {
	ERR_FAIL_COND(buffers.has(p_buffer));
	buffers[p_buffer] = RaycastHZBuffer();
}

void RaycastOcclusionCull::remove_buffer(RID p_buffer) {
	RaycastHZBuffer *buffer = buffers.getptr(p_buffer);
	ERR_FAIL_NULL(buffer);
	buffer->clear();
	buffers.erase(p_buffer);
}

void RaycastOcclusionCull::buffer_set_scenario(RID p_buffer, RID p_scenario) {
	ERR_FAIL_COND(!buffers.has(p_buffer));
	ERR_FAIL_COND(p_scenario.is_valid() && !scenarios.has(p_scenario));
	buffers[p_buffer].scenario_rid = p_scenario;
}

void RaycastOcclusionCull::buffer_set_size(RID p_buffer, const Vector2i &p_size) {
	ERR_FAIL_COND(!buffers.has(p_buffer));
	buffers[p_buffer].resize(p_size);
}

Vector2 RaycastOcclusionCull::_get_jitter(const Rect2 &p_viewport_rect, const Size2i &p_buffer_size) {
	if (!_jitter_enabled) {
		return Vector2();
	}

	// Prevent divide by zero when using NULL viewport.
	if ((p_buffer_size.x <= 0) || (p_buffer_size.y <= 0)) {
		return Vector2();
	}

	int32_t frame = Engine::get_singleton()->get_frames_drawn();
	frame %= 9;

	Vector2 jitter;

	switch (frame) {
		default:
			break;
		case 1: {
			jitter = Vector2(-1, -1);
		} break;
		case 2: {
			jitter = Vector2(1, -1);
		} break;
		case 3: {
			jitter = Vector2(-1, 1);
		} break;
		case 4: {
			jitter = Vector2(1, 1);
		} break;
		case 5: {
			jitter = Vector2(-0.5f, -0.5f);
		} break;
		case 6: {
			jitter = Vector2(0.5f, -0.5f);
		} break;
		case 7: {
			jitter = Vector2(-0.5f, 0.5f);
		} break;
		case 8: {
			jitter = Vector2(0.5f, 0.5f);
		} break;
	}
	Vector2 half_extents = p_viewport_rect.get_size() * 0.5;
	jitter *= Vector2(half_extents.x / (float)p_buffer_size.x, half_extents.y / (float)p_buffer_size.y);

	// The multiplier here determines the jitter magnitude in pixels.
	// It seems like a value of 0.66 matches well the above jittering pattern as it generates subpixel samples at 0, 1/3 and 2/3
	// Higher magnitude gives fewer false hidden, but more false shown.
	// False hidden is obvious to viewer, false shown is not.
	// False shown can lower percentage that are occluded, and therefore performance.
	jitter *= 0.66f;

	return jitter;
}

Rect2 _get_viewport_rect(const Projection &p_cam_projection) {
	// NOTE: This assumes a rectangular projection plane, i.e. that:
	// - the matrix is a projection across z-axis (i.e. is invertible and columns[0][1], [0][3], [1][0] and [1][3] == 0)
	// - the projection plane is rectangular (i.e. columns[0][2] and [1][2] == 0 if columns[2][3] != 0)
	Size2 half_extents = p_cam_projection.get_viewport_half_extents();
	Point2 bottom_left = -half_extents * Vector2(p_cam_projection.columns[3][0] * p_cam_projection.columns[3][3] + p_cam_projection.columns[2][0] * p_cam_projection.columns[2][3] + 1, p_cam_projection.columns[3][1] * p_cam_projection.columns[3][3] + p_cam_projection.columns[2][1] * p_cam_projection.columns[2][3] + 1);
	return Rect2(bottom_left, 2 * half_extents);
}

void RaycastOcclusionCull::buffer_update(RID p_buffer, const Transform3D &p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal) {
	if (!buffers.has(p_buffer)) {
		return;
	}

	RaycastHZBuffer &buffer = buffers[p_buffer];

	if (buffer.is_empty() || !scenarios.has(buffer.scenario_rid)) {
		return;
	}

	Scenario &scenario = scenarios[buffer.scenario_rid];
	scenario.update();

	Rect2 vp_rect = _get_viewport_rect(p_cam_projection);
	Vector2 bottom_left = vp_rect.position;
	bottom_left += _get_jitter(vp_rect, buffer.get_occlusion_buffer_size());
	Vector3 near_bottom_left = Vector3(bottom_left.x, bottom_left.y, -p_cam_projection.get_z_near());

	buffer.raycast(scenario.ebr_scene[scenario.current_scene_idx], p_cam_transform, near_bottom_left, vp_rect.get_size(), p_cam_projection.get_z_far(), p_cam_orthogonal);
	buffer.update_mips();
}

RaycastOcclusionCull::HZBuffer *RaycastOcclusionCull::buffer_get_ptr(RID p_buffer) {
	if (!buffers.has(p_buffer)) {
		return nullptr;
	}
	return &buffers[p_buffer];
}

RID RaycastOcclusionCull::buffer_get_debug_texture(RID p_buffer) {
	ERR_FAIL_COND_V(!buffers.has(p_buffer), RID());
	return buffers[p_buffer].get_debug_texture();
}

////////////////////////////////////////////////////////

void RaycastOcclusionCull::set_build_quality(RSE::ViewportOcclusionCullingBuildQuality p_quality) {
	if (build_quality == p_quality) {
		return;
	}

	build_quality = p_quality;

	for (KeyValue<RID, Scenario> &K : scenarios) {
		K.value.dirty = true;
	}
}

void RaycastOcclusionCull::_init_embree() {
#ifdef __SSE2__
	_MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
	_MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
#endif

	String settings = vformat("threads=%d", MAX(1, OS::get_singleton()->get_processor_count() - 2));
#ifdef WINDOWS_ENABLED
	// Embree pins by system index, which can put threads outside the launcher's CPU mask.
	settings += ",set_affinity=0";
#endif
	ebr_device = rtcNewDevice(settings.utf8().ptr());
}

RaycastOcclusionCull::RaycastOcclusionCull() {
	raycast_singleton = this;
	int default_quality = GLOBAL_GET("rendering/occlusion_culling/bvh_build_quality");
	_jitter_enabled = GLOBAL_GET("rendering/occlusion_culling/jitter_projection");
	build_quality = RSE::ViewportOcclusionCullingBuildQuality(default_quality);
}

RaycastOcclusionCull::~RaycastOcclusionCull() {
	for (KeyValue<RID, Scenario> &K : scenarios) {
		K.value.free();
	}

	if (ebr_device != nullptr) {
		rtcReleaseDevice(ebr_device);
	}

	raycast_singleton = nullptr;
}
