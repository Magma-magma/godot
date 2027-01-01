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
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererSceneRenderImplementation;

static void report_instance_draws(const PackedByteArray &p_commands, int64_t p_before, int64_t p_instances, int64_t p_jobs, String p_phase) {
	const uint32_t *cmd = reinterpret_cast<const uint32_t *>(p_commands.ptr());
	int64_t indices = 0;
	int64_t instances = 0;
	int nonempty = 0;
	for (int i = 0; i < p_commands.size() / 20; i++) {
		indices += int64_t(cmd[5 * i]) * cmd[5 * i + 1];
		instances += cmd[5 * i + 1];
		nonempty += cmd[5 * i + 1] != 0;
	}
	print_line(vformat("INSTANCE_CULL %s jobs=%d draws=%d instances=%d/%d triangles=%d/%d nonempty=%d", p_phase, p_jobs, p_commands.size() / 20, instances, p_instances, indices / 3, p_before / 3, nonempty));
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
		if (instance_depth.mode != InstanceDepth::OFF) {
			modes.push_back("\n#define INSTANCE_PREDICT\n");
			modes.push_back("\n#define INSTANCE_RESOLVE\n");
		}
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
		if (pool.overflow && pool.referenced < pool.used) {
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
		if (!shadow && (instance_depth.features & InstanceDepth::COLOR)) {
			// Hi-Z excludes LOD overrides. Use the last two unused counts for
			// the resolve exclusion and late draw eligibility respectively.
			if (surface->shader->writes_depth) {
				// Custom depth can occlude its own bounds. Keep frustum and card tests.
				job.counts[2] = 1;
			} else if ((instance_depth.features & InstanceDepth::PREDICT) && (instance_depth.feedback.is_null() || instance_depth.feedback->late_jobs.has(job.feedback_key()))) {
				job.counts[3] = 1;
				instance_depth.late_order.push_back(i);
			}
		}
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

void RenderForwardClustered::_dispatch_instance_culling(InstanceCullBatch &c, bool p_shadow, const RenderDataRD *p_depth_data) {
	GodotProfileZone("Forward+ dispatch instance culling");
	// Unloaded candidates produce no GPU callback. Count the missing work on
	// the same sampling schedule so that empty views also stop testing.
	if (p_depth_data && instance_depth.sample && (instance_depth.features & InstanceDepth::ADAPTIVE)) {
		OcclusionFeedback &feedback = **instance_depth.feedback;
		if (c.jobs.is_empty()) {
			feedback.miss(InstanceDepth::TEMPORAL);
			feedback.late_jobs.clear();
		}
		if (block_depth.blocks.is_empty()) {
			feedback.miss(InstanceDepth::RIGID | InstanceDepth::TERRAIN | InstanceDepth::PAGES);
		}
	}
	if (c.jobs.is_empty()) {
		if (p_depth_data && !block_depth.blocks.is_empty()) {
			instance_depth.active = _prepare_instance_depth(p_depth_data);
		}
		return;
	}
	RD *rd = RD::get_singleton();
	if (c.jobs.size() > c.input_capacity || c.vectors > c.output_capacity) {
		if (!p_shadow && instance_depth.late_output.is_valid()) {
			// Keep late_order. This view has already queued its MultiMesh draws.
			_free_instance_depth_buffers();
		}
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

	if (p_depth_data) {
		instance_depth.active = _prepare_instance_depth(p_depth_data);
	}
	const bool predict_pass = p_depth_data && instance_depth.active && instance_depth.instances;
	if (p_shadow) {
		rd->draw_command_begin_label("MultiMesh Instance Shadow Visibility and LOD");
	} else {
		rd->draw_command_begin_label("MultiMesh Instance Visibility and LOD");
	}
	RD::ComputeListID cl = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(cl, predict_pass ? instance_depth.predict_pipeline : instance_cull.pipeline);
	rd->compute_list_bind_uniform_set(cl, c.compute_set, 0);
	if (predict_pass) {
		rd->compute_list_bind_uniform_set(cl, instance_depth.history_set, 1);
		c.views[0].pad[0] = instance_depth.predict ? 1 : 0;
		c.views[0].pad[1] = instance_depth.sample ? c.input_capacity * 5 : 0;
	}
	for (const InstanceCullView &params : c.views) {
		rd->compute_list_set_push_constant(cl, &params, sizeof(params));
		rd->compute_list_dispatch(cl, params.count, 1, 1);
	}
	rd->compute_list_end();
	rd->draw_command_end_label();
	if (instance_cull.trace && (++c.frames % 120) == 0) {
		const auto &pool = instance_cull.sources;
		print_line(vformat("INSTANCE_SOURCES used=%d capacity=%d generation=%d", pool.used, pool.capacity, pool.generation));
		_trace_instance_culling(c, p_shadow ? "shadow" : (predict_pass ? "early" : "camera"), c.commands);
	}
}

void RenderForwardClustered::_trace_instance_culling(InstanceCullBatch &c, const char *p_phase, RID p_commands) {
	int64_t indices = 0;
	int64_t instances = 0;
	for (const InstanceCullJob &job : c.jobs) {
		indices += int64_t(job.index_count) * job.instance_count;
		instances += job.instance_count;
	}
	RD::get_singleton()->buffer_get_data_async(p_commands, callable_mp_static(&report_instance_draws).bind(indices, instances, int64_t(c.jobs.size()), String(p_phase)), 0, c.command_count * 20);
}

bool RenderForwardClustered::_prepare_instance_depth(const RenderDataRD *p_render_data) {
	InstanceDepth &d = instance_depth;
	InstanceCullBatch &c = instance_cull.camera;
	d.instances = (d.features & InstanceDepth::COLOR) && !c.jobs.is_empty() && c.views.size() == 1;
	if (!d.instances && block_depth.blocks.is_empty()) {
		return false;
	}
	const Ref<RenderSceneBuffersRD> &rb = p_render_data->render_buffers;
	const Size2i size = rb->get_internal_size();
	const RID depth = rb->get_depth_texture(0);
	if (depth.is_null() || size.x < 4 || size.y < 4) {
		return false;
	}
	RD *rd = RD::get_singleton();
	if (d.version.is_null()) {
		Vector<String> modes;
		modes.push_back("\n");
		d.shader.initialize(modes);
		d.version = d.shader.version_create();
		d.reduce_pipeline = rd->compute_pipeline_create(d.shader.version_get_shader(d.version, 0));
		if (d.reduce_pipeline.is_null()) {
			d.mode = InstanceDepth::OFF;
			ERR_FAIL_V_MSG(false, "Cannot create the shared depth reduction pipeline.");
		}
	}
	if (d.instances && d.predict_pipeline.is_null()) {
		d.predict_pipeline = rd->compute_pipeline_create(instance_cull.shader.version_get_shader(instance_cull.version, 1));
		d.resolve_pipeline = rd->compute_pipeline_create(instance_cull.shader.version_get_shader(instance_cull.version, 2));
		if (d.predict_pipeline.is_null() || d.resolve_pipeline.is_null()) {
			d.mode = InstanceDepth::OFF;
			ERR_FAIL_V_MSG(false, "Cannot create instance depth pipelines. Keeping frustum culling.");
		}
	}

	struct View {
		float view_projection[16];
		HizDownsamplePushConstant tiles;
	} view;
	static_assert(sizeof(View) == 80);
	if (d.view_buffer.is_null()) {
		d.view_buffer = rd->uniform_buffer_create(sizeof(View));
		ERR_FAIL_COND_V(d.view_buffer.is_null(), false);
	}
	// Only transient command and transform buffers are shared between views.
	Ref<RenderBufferDataForwardClustered> buffers = rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	if (d.instances && buffers->history_capacity < c.vectors) {
		const uint32_t capacity = Math::next_power_of_2(c.vectors);
		const uint32_t bytes = Math::division_round_up(capacity, 3u) * sizeof(uint32_t);
		const RID history = rd->storage_buffer_create(bytes);
		ERR_FAIL_COND_V(history.is_null(), false);
		if (rd->buffer_clear(history, 0, bytes) != OK) {
			rd->free_rid(history);
			return false;
		}
		if (buffers->instance_history.is_valid()) {
			rd->free_rid(buffers->instance_history);
		}
		buffers->instance_history = history;
		buffers->history_capacity = capacity;
		buffers->previous_depth = RID();
	}
	if (d.instances && d.late_output.is_null()) {
		d.late_output = rd->storage_buffer_create(c.output_capacity * 16);
		d.late_commands = rd->storage_buffer_create(c.input_capacity * 28, {}, RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		if (d.late_output.is_null() || d.late_commands.is_null()) {
			_free_instance_depth_buffers();
			return false;
		}
		const RD::Uniform transform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, d.late_output);
		d.late_transforms = rd->uniform_set_create(VectorView(&transform, 1), scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);
		if (d.late_transforms.is_null()) {
			_free_instance_depth_buffers();
			return false;
		}
	}
	const int fine_rows = (size.y + 3) / 4;
	const int coarse_row = fine_rows + (size.y + 15) / 16;
	const Size2i packed_size((size.x + 3) / 4, coarse_row + (size.y + 63) / 64);
	const StringName name = SNAME("instance_depth_tiles");
	RID tiles = rb->has_texture(RB_SCOPE_FORWARD_CLUSTERED, name) ? rb->get_texture(RB_SCOPE_FORWARD_CLUSTERED, name) :
			rb->create_texture(RB_SCOPE_FORWARD_CLUSTERED, name, RD::DATA_FORMAT_R32_SFLOAT, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT, RD::TEXTURE_SAMPLES_1, packed_size, 1, 1);
	if (tiles.is_null()) {
		return false;
	}
	d.tiles = { { size.x, size.y }, { fine_rows, coarse_row } };
	view.tiles = d.tiles;
	const RenderSceneDataRD &scene = *p_render_data->scene_data;
	const Projection matrix = scene.get_cam_projection() * Projection(scene.cam_transform.affine_inverse());
	RendererRD::MaterialStorage::store_camera(matrix, view.view_projection);
	if (rd->buffer_update(d.view_buffer, 0, sizeof(View), &view) != OK) {
		return false;
	}
	UniformSetCacheRD *cache = UniformSetCacheRD::get_singleton();
	const RID sampler = RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	RD::Uniform source(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, sampler);
	source.append_id(depth);
	d.reduce_set = cache->get_cache(d.shader.version_get_shader(d.version, 0), 0, source, RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 1, tiles));
	if (d.reduce_set.is_null() || (!block_depth.blocks.is_empty() && !_prepare_occlusion_blocks(tiles, sampler))) {
		return false;
	}
	const bool temporal = d.instances && (d.features & InstanceDepth::PREDICT);
	d.predict = temporal && buffers->previous_depth == depth;
	if (instance_cull.trace && temporal && (c.frames < 12 || c.frames % 120 == 0)) {
		print_line(vformat("OCCLUSION_HISTORY depth=%d history=%d predict=%d", depth.get_id(), buffers->instance_history.get_id(), int(d.predict)));
	}
	buffers->previous_depth = temporal ? depth : RID();
	if (!d.predict) {
		d.late_order.clear();
	}
	if (!d.instances) {
		return true;
	}
	const RID resolve = instance_cull.shader.version_get_shader(instance_cull.version, 2);
	d.history_set = cache->get_cache(resolve, 1, RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, buffers->instance_history));
	RD::Uniform pyramid(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, sampler);
	pyramid.append_id(tiles);
	d.resolve_set = cache->get_cache(resolve, 2, pyramid, RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 1, d.view_buffer),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, d.late_output), RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, d.late_commands));
	return d.history_set.is_valid() && d.resolve_set.is_valid();
}

void RenderForwardClustered::_resolve_instance_depth() {
	RD *rd = RD::get_singleton();
	const InstanceDepth &d = instance_depth;
	InstanceCullBatch &c = instance_cull.camera;
	rd->draw_command_begin_label("Shared Opaque Depth Tiles");
	RD::ComputeListID cl = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(cl, d.reduce_pipeline);
	rd->compute_list_bind_uniform_set(cl, d.reduce_set, 0);
	rd->compute_list_set_push_constant(cl, &d.tiles, sizeof(d.tiles));
	rd->compute_list_dispatch(cl, (d.tiles.src_size[0] + 63) / 64, (d.tiles.src_size[1] + 63) / 64, 1);
	rd->compute_list_end();
	rd->draw_command_end_label();

	rd->draw_command_begin_label("Opaque Blocks and MultiMesh Visibility");
	cl = rd->compute_list_begin();
	if (!block_depth.blocks.is_empty()) {
		const uint32_t count = block_depth.blocks.size();
		const uint32_t block_params[4] = { count, uint32_t(block_depth.compact), uint32_t(!(d.features & InstanceDepth::COARSE_TEST)), 0 };
		rd->compute_list_bind_compute_pipeline(cl, block_depth.pipeline);
		rd->compute_list_bind_uniform_set(cl, block_depth.bindings, 0);
		rd->compute_list_set_push_constant(cl, block_params, sizeof(block_params));
		rd->compute_list_dispatch(cl, Math::division_round_up(count, 64u), 1, 1);
	}
	if (d.instances) {
		rd->compute_list_bind_compute_pipeline(cl, d.resolve_pipeline);
		rd->compute_list_bind_uniform_set(cl, c.compute_set, 0);
		rd->compute_list_bind_uniform_set(cl, d.history_set, 1);
		rd->compute_list_bind_uniform_set(cl, d.resolve_set, 2);
		rd->compute_list_set_push_constant(cl, &c.views[0], sizeof(InstanceCullView));
		rd->compute_list_dispatch(cl, c.jobs.size(), 1, 1);
	}
	rd->compute_list_end();
	rd->draw_command_end_label();
	if (!block_depth.blocks.is_empty()) {
		const bool trace = instance_cull.trace && ++block_depth.frames % 120 == 0;
		if (trace || (d.sample && (d.features & InstanceDepth::ADAPTIVE))) {
			_sample_occlusion_blocks(trace);
		}
	}
	if (d.sample && d.instances) {
		_sample_instance_visibility();
	}
	if (d.instances && instance_cull.trace && c.frames % 120 == 0) {
		_trace_instance_culling(c, "color", c.commands);
		_trace_instance_culling(c, "late", d.late_commands);
	}
}

void RenderForwardClustered::_free_instance_depth_buffers() {
	InstanceDepth &d = instance_depth;
	for (RID *buffer : { &d.view_buffer, &d.late_output, &d.late_commands }) {
		if (buffer->is_valid()) {
			RD::get_singleton()->free_rid(*buffer);
			*buffer = RID();
		}
	}
	d.late_transforms = RID();
}

void RenderForwardClustered::_free_instance_cull_buffers() {
	_free_instance_depth_buffers();
	instance_depth.late_order.clear();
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
