/**************************************************************************/
/*  instance_culling.cpp                                                  */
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

#include "render_forward_clustered.h"

#include "core/object/callable_mp.h"
#include "core/profiling/profiling.h"
#include "servers/rendering/renderer_compositor.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"

using namespace RendererSceneRenderImplementation;

static void report_instance_draws(const PackedByteArray &p_commands, int64_t p_before, int64_t p_instances, int64_t p_jobs, bool p_shadow) {
	const uint32_t *cmd = reinterpret_cast<const uint32_t *>(p_commands.ptr());
	int64_t indices = 0;
	int64_t instances = 0;
	for (int i = 0; i < p_commands.size() / 20; i++) {
		indices += int64_t(cmd[5 * i]) * cmd[5 * i + 1];
		instances += cmd[5 * i + 1];
	}
	print_line(vformat("INSTANCE_CULL %s jobs=%d draws=%d instances=%d/%d triangles=%d/%d", p_shadow ? "shadow" : "camera", p_jobs, p_commands.size() / 20, instances, p_instances, indices / 3, p_before / 3));
}

void RenderForwardClustered::_queue_instance_culling(const RenderDataRD *p_render_data, const Size2i &p_size, uint32_t p_from, uint32_t p_count, bool p_far, bool p_pancake) {
	GodotProfileZone("Forward+ queue instance culling");
	const RenderSceneDataRD &scene = *p_render_data->scene_data;
	const bool shadow = scene.shadow_pass;
	if ((!shadow && (scene.view_count != 1 || scene.cam_orthogonal)) || get_debug_draw_mode() != RSE::VIEWPORT_DEBUG_DRAW_DISABLED) {
		return;
	}
	const RenderList &list = render_list[shadow ? RENDER_LIST_SECONDARY : RENDER_LIST_OPAQUE];
	InstanceCullBatch &c = shadow ? instance_cull.shadows : instance_cull.camera;
	if (shadow) {
		const uint32_t first = instance_cull.shadow_jobs.size();
		instance_cull.shadow_jobs.resize(p_from + p_count);
		// Passes that did not queue jobs can leave a gap before this cascade.
		for (uint32_t i = first; i < p_from; i++) {
			instance_cull.shadow_jobs[i] = UINT32_MAX;
		}
	}
	RD *rd = RD::get_singleton();
	// Only projects opting a MultiMesh into culling need this pipeline.
	if (instance_cull.version.is_null()) {
		Vector<String> modes;
		modes.push_back("\n");
		instance_cull.shader.initialize(modes);
		instance_cull.version = instance_cull.shader.version_create();
		instance_cull.pipeline = rd->compute_pipeline_create(instance_cull.shader.version_get_shader(instance_cull.version, 0));
		if (instance_cull.pipeline.is_null()) {
			instance_cull.enabled = false;
			ERR_FAIL_MSG("Cannot create the MultiMesh culling pipeline. Using regular draws.");
		}
	}
	RendererRD::MeshStorage *meshes = RendererRD::MeshStorage::get_singleton();
	constexpr uint32_t max_vectors = (64 * 1024 * 1024) / 16;
	auto &pool = instance_cull.sources;
	const uint32_t frame = RSG::rasterizer->get_frame_number();
	if (pool.frame != frame) {
		// Count each source once across all cameras and cascades. Repacking a full
		// pool saves nothing if every slot was still referenced last frame.
		if ((pool.overflow || pool.used > pool.MAX_BYTES * 3 / 4) && pool.referenced < pool.used) {
			pool.used = 0;
			pool.generation = 0;
		}
		pool.frame = frame;
		pool.referenced = 0;
		pool.overflow = false;
	}
	InstanceCullView params = {};
	params.first_job = c.jobs.size();
	const float threshold = scene.lod_distance_multiplier * scene.screen_mesh_lod_threshold;
	const GeometryInstanceForwardClustered *source_owner = nullptr;
	RendererRD::MeshStorage::InstanceCullSource source;

	for (uint32_t i = p_from; i < p_from + p_count; i++) {
		GeometryInstanceSurfaceDataCache *surface = list.elements[i];
		if (!(surface->flags & GeometryInstanceSurfaceDataCache::FLAG_CULL_MULTIMESH)) {
			continue;
		}
		uint32_t &job_index = shadow ? instance_cull.shadow_jobs[i] : surface->instance_cull_job;
		job_index = UINT32_MAX;
		const GeometryInstanceForwardClustered *owner = surface->owner;
		if (owner->instance_count < 2 || c.jobs.size() >= 65535 ||
				(!shadow && (!(surface->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE) || (surface->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA)))) {
			continue;
		}
		void *geometry = surface->surface;
		if (shadow) {
			const bool frozen = p_far && (surface->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SHARED_SHADOW_MATERIAL_FAR);
			geometry = frozen ? surface->surface_shadow_far : surface->surface_shadow;
		}
		const uint32_t lod = list.element_info[i].lod_index;
		if (meshes->mesh_surface_get_index_array(geometry, lod).is_null()) {
			continue;
		}
		if (source_owner != owner) {
			if (!meshes->multimesh_prepare_cull_source(owner->data->base, pool, source)) {
				continue;
			}
			source_owner = owner;
		}

		InstanceCullJob job = {};
		RendererRD::MaterialStorage::store_transform_transposed_3x4(owner->transform, job.transform);
		const AABB box = meshes->mesh_surface_get_aabb(surface->surface);
		const Vector3 center = box.get_center();
		for (int j = 0; j < 3; j++) {
			job.center_margin[j] = center[j];
			job.extent[j] = box.size[j] * 0.5f;
		}
		job.center_margin[3] = source.margin;
		job.extent[3] = source.card_limit;
		job.source_offset = source.offset;
		job.stride = source.stride;
		job.instance_count = owner->instance_count;
		job.card_offset = shadow ? 0 : source.card_offset;
		job.first_instance = Math::division_round_up(c.vectors, job.stride);
		job.first_command = c.command_count;
		job.index_count = meshes->mesh_surface_get_index_count(geometry, lod);
		job.levels = 1;
		if (instance_cull.use_lod && threshold > 0.0f) {
			// Preserve the batch's selected level as the finest available level.
			const uint32_t last = MIN(lod + 4, MIN(meshes->mesh_surface_get_lod_count(surface->surface), meshes->mesh_surface_get_lod_count(geometry)));
			for (uint32_t level = lod + 1; level <= last; level++) {
				job.distances[level - lod - 1] = meshes->mesh_surface_get_lod_error(surface->surface, level) * owner->lod_bias / threshold;
				job.counts[level - lod - 1] = meshes->mesh_surface_get_index_count(geometry, level);
				job.levels++;
			}
		}
		const uint64_t end = (uint64_t(job.first_instance) + uint64_t(job.instance_count) * job.levels) * job.stride;
		if (end > max_vectors) {
			continue;
		}
		c.vectors = end;
		c.command_count += job.levels;
		job_index = c.jobs.size();
		c.jobs.push_back(job);
	}
	params.count = c.jobs.size() - params.first_job;
	if (!params.count) {
		return;
	}

	const Vector<Plane> planes = scene.cam_projection.get_projection_planes(scene.cam_transform);
	// Pancaked directional shadows keep casters in front of the near plane.
	for (int i = p_pancake ? 1 : 0; i < 6; i++) {
		for (int axis = 0; axis < 3; axis++) {
			params.planes[i][axis] = planes[i].normal[axis];
		}
		params.planes[i][3] = planes[i].d;
	}
	for (int axis = 0; axis < 3; axis++) {
		params.eye_focal[axis] = scene.main_cam_transform.origin[axis];
	}
	params.eye_focal[3] = 0.5f * p_size.y * Math::abs(scene.cam_projection[1][1]);
	c.views.push_back(params);
}

void RenderForwardClustered::_dispatch_instance_culling(InstanceCullBatch &c, bool p_shadow) {
	GodotProfileZone("Forward+ dispatch instance culling");
	if (c.jobs.is_empty()) {
		return;
	}
	RD *rd = RD::get_singleton();
	if (c.jobs.size() > c.input_capacity || c.vectors > c.output_capacity) {
		if (c.inputs.is_valid()) {
			rd->free_rid(c.inputs);
			rd->free_rid(c.commands);
			rd->free_rid(c.output);
		}
		c.input_capacity = MAX(c.input_capacity, Math::next_power_of_2(c.jobs.size()));
		c.output_capacity = MAX(c.output_capacity, Math::next_power_of_2(c.vectors));
		c.inputs = rd->storage_buffer_create(c.input_capacity * sizeof(InstanceCullJob));
		const uint32_t draws_per_job = instance_cull.use_lod ? 5 : 1;
		c.commands = rd->storage_buffer_create(c.input_capacity * draws_per_job * 20, {}, RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		c.output = rd->storage_buffer_create(c.output_capacity * 16);
		const RD::Uniform transform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, c.output);
		c.transforms = rd->uniform_set_create(VectorView(&transform, 1), scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);
		c.compute_set = RID();
	}
	// Growing the shared source buffer invalidates the compute sets of both batches.
	if (c.compute_set.is_null() || c.bound_sources != instance_cull.sources.buffer) {
		c.bound_sources = instance_cull.sources.buffer;
		const RD::Uniform uniforms[] = {
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, c.inputs),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, c.bound_sources),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, c.output),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, c.commands),
		};
		c.compute_set = rd->uniform_set_create(VectorView(uniforms, 4), instance_cull.shader.version_get_shader(instance_cull.version, 0), 0);
	}
	if (c.compute_set.is_null() || c.transforms.is_null() || rd->buffer_update(c.inputs, 0, c.jobs.size() * sizeof(InstanceCullJob), c.jobs.ptr()) != OK) {
		c.jobs.clear();
		return;
	}

	if (p_shadow) {
		rd->draw_command_begin_label("MultiMesh Instance Shadow Visibility and LOD");
	} else {
		rd->draw_command_begin_label("MultiMesh Instance Visibility and LOD");
	}
	RD::ComputeListID cl = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(cl, instance_cull.pipeline);
	rd->compute_list_bind_uniform_set(cl, c.compute_set, 0);
	for (const InstanceCullView &params : c.views) {
		rd->compute_list_set_push_constant(cl, &params, sizeof(params));
		rd->compute_list_dispatch(cl, params.count, 1, 1);
	}
	rd->compute_list_end();
	rd->draw_command_end_label();
	if (instance_cull.trace && (++c.frames % 120) == 0) {
		const auto &pool = instance_cull.sources;
		print_line(vformat("INSTANCE_SOURCES used=%d capacity=%d generation=%d", pool.used, pool.capacity, pool.generation));
		int64_t indices = 0;
		int64_t instances = 0;
		for (const InstanceCullJob &job : c.jobs) {
			indices += int64_t(job.index_count) * job.instance_count;
			instances += job.instance_count;
		}
		rd->buffer_get_data_async(c.commands, callable_mp_static(&report_instance_draws).bind(indices, instances, int64_t(c.jobs.size()), p_shadow), 0, c.command_count * 20);
	}
}

void RenderForwardClustered::_free_instance_cull_buffers() {
	for (RID buffer : { instance_cull.sources.buffer, instance_cull.camera.inputs, instance_cull.camera.commands, instance_cull.camera.output,
				 instance_cull.shadows.inputs, instance_cull.shadows.commands, instance_cull.shadows.output }) {
		if (buffer.is_valid()) {
			RD::get_singleton()->free_rid(buffer);
		}
	}
	instance_cull.sources = RendererRD::MeshStorage::InstanceCullPool();
	instance_cull.camera = InstanceCullBatch();
	instance_cull.shadows = InstanceCullBatch();
	instance_cull.shadow_jobs.reset();
}
