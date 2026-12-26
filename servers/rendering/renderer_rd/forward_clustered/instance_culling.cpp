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
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"

using namespace RendererSceneRenderImplementation;

static void report_instance_draws(const PackedByteArray &p_commands, int64_t p_before, int64_t p_instances, int64_t p_jobs) {
	const uint32_t *cmd = reinterpret_cast<const uint32_t *>(p_commands.ptr());
	int64_t indices = 0;
	int64_t instances = 0;
	for (int i = 0; i < p_commands.size() / 20; i++) {
		indices += int64_t(cmd[5 * i]) * cmd[5 * i + 1];
		instances += cmd[5 * i + 1];
	}
	print_line(vformat("INSTANCE_CULL jobs=%d draws=%d instances=%d/%d triangles=%d/%d", p_jobs, p_commands.size() / 20, instances, p_instances, indices / 3, p_before / 3));
}

void RenderForwardClustered::_prepare_instance_culling(const RenderDataRD *p_render_data, const Size2i &p_size) {
	InstanceCull &c = instance_cull;
	const RenderSceneDataRD &scene = *p_render_data->scene_data;
	if (scene.view_count != 1 || scene.cam_orthogonal || get_debug_draw_mode() != RSE::VIEWPORT_DEBUG_DRAW_DISABLED) {
		return;
	}
	const RenderList &list = render_list[RENDER_LIST_OPAQUE];
	RD *rd = RD::get_singleton();
	RendererRD::MeshStorage *meshes = RendererRD::MeshStorage::get_singleton();
	constexpr uint32_t source_limit = 4 * 1024 * 1024;
	constexpr uint32_t max_vectors = (64 * 1024 * 1024) / 16;
	if (c.source_used > source_limit * 3 / 4) {
		// Reclaim slots left by streamed-out pages, before allocating any jobs for this view.
		c.source_used = 0;
		c.generation++;
	}
	uint32_t output_vectors = 0;
	uint32_t command_count = 0;
	const float threshold = scene.lod_distance_multiplier * scene.screen_mesh_lod_threshold;
	const bool trace = c.trace && (++c.frames % 120) == 0;
	int64_t indices = 0;
	int64_t instances = 0;

	for (uint32_t i = 0; i < list.elements.size(); i++) {
		GeometryInstanceSurfaceDataCache *surface = list.elements[i];
		surface->instance_cull_job = UINT32_MAX;
		const GeometryInstanceForwardClustered *owner = surface->owner;
		if (owner->data->base_type != RSE::INSTANCE_MULTIMESH || owner->instance_count < 2 ||
				surface->primitive != RSE::PRIMITIVE_TRIANGLES || !(surface->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE) ||
				(surface->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) || c.jobs.size() >= 65535) {
			continue;
		}
		const uint32_t lod = list.element_info[i].lod_index;
		if (meshes->mesh_surface_get_index_array(surface->surface, lod).is_null()) {
			continue;
		}
		if (c.sources.is_null()) {
			c.sources = rd->storage_buffer_create(source_limit);
			ERR_FAIL_COND(c.sources.is_null());
		}
		RendererRD::MeshStorage::InstanceCullSource source;
		if (!meshes->multimesh_prepare_cull_source(owner->data->base, c.sources, c.generation, source_limit, c.source_used, source)) {
			continue;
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
		job.source_offset = source.offset;
		job.stride = source.stride;
		job.instance_count = owner->instance_count;
		job.card_offset = source.card_offset;
		job.first_instance = Math::division_round_up(output_vectors, job.stride);
		job.first_command = command_count;
		job.index_count = meshes->mesh_surface_get_index_count(surface->surface, lod);
		job.levels = 1;
		if (c.use_lod && threshold > 0.0f) {
			// Preserve the batch's selected level as the finest available level.
			const uint32_t last = MIN(lod + 4, meshes->mesh_surface_get_lod_count(surface->surface));
			for (uint32_t level = lod + 1; level <= last; level++) {
				job.distances[level - lod - 1] = meshes->mesh_surface_get_lod_error(surface->surface, level) * owner->lod_bias / threshold;
				job.counts[level - lod - 1] = meshes->mesh_surface_get_index_count(surface->surface, level);
				job.levels++;
			}
		}
		const uint64_t end = (uint64_t(job.first_instance) + uint64_t(job.instance_count) * job.levels) * job.stride;
		if (end > max_vectors) {
			continue;
		}
		output_vectors = end;
		command_count += job.levels;
		surface->instance_cull_job = c.jobs.size();
		c.jobs.push_back(job);
		if (trace) {
			indices += int64_t(job.index_count) * job.instance_count;
			instances += job.instance_count;
		}
	}
	if (c.jobs.is_empty()) {
		return;
	}

	if (c.jobs.size() > c.input_capacity || output_vectors > c.output_capacity) {
		if (c.inputs.is_valid()) {
			rd->free_rid(c.inputs);
			rd->free_rid(c.commands);
			rd->free_rid(c.output);
		}
		c.input_capacity = MAX(c.input_capacity, Math::next_power_of_2(c.jobs.size()));
		c.output_capacity = MAX(c.output_capacity, Math::next_power_of_2(output_vectors));
		c.inputs = rd->storage_buffer_create(c.input_capacity * sizeof(InstanceCullJob));
		c.commands = rd->storage_buffer_create(c.input_capacity * 5 * 20, {}, RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		c.output = rd->storage_buffer_create(c.output_capacity * 16);
		Vector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, c.output));
		c.transforms = rd->uniform_set_create(uniforms, scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);
		uniforms.write[0] = RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, c.inputs);
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, c.sources));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, c.output));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, c.commands));
		c.compute_set = rd->uniform_set_create(uniforms, c.shader.version_get_shader(c.version, 0), 0);
	}
	if (c.compute_set.is_null() || c.transforms.is_null() || rd->buffer_update(c.inputs, 0, c.jobs.size() * sizeof(InstanceCullJob), c.jobs.ptr()) != OK) {
		c.jobs.clear();
		return;
	}

	struct {
		float planes[6][4];
		float eye_focal[4];
	} params;
	const Vector<Plane> planes = scene.cam_projection.get_projection_planes(scene.cam_transform);
	for (int i = 0; i < 6; i++) {
		for (int axis = 0; axis < 3; axis++) {
			params.planes[i][axis] = planes[i].normal[axis];
		}
		params.planes[i][3] = planes[i].d;
	}
	for (int axis = 0; axis < 3; axis++) {
		params.eye_focal[axis] = scene.main_cam_transform.origin[axis];
	}
	params.eye_focal[3] = 0.5f * p_size.y * Math::abs(scene.cam_projection[1][1]);
	rd->draw_command_begin_label("MultiMesh Instance Visibility and LOD");
	RD::ComputeListID cl = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(cl, c.pipeline);
	rd->compute_list_bind_uniform_set(cl, c.compute_set, 0);
	rd->compute_list_set_push_constant(cl, &params, sizeof(params));
	rd->compute_list_dispatch(cl, c.jobs.size(), 1, 1);
	rd->compute_list_end();
	rd->draw_command_end_label();
	if (trace) {
		rd->buffer_get_data_async(c.commands, callable_mp_static(&report_instance_draws).bind(indices, instances, int64_t(c.jobs.size())), 0, command_count * 20);
	}
}

void RenderForwardClustered::_free_instance_culling() {
	for (RID buffer : { instance_cull.sources, instance_cull.inputs, instance_cull.commands, instance_cull.output, instance_cull.pipeline }) {
		if (buffer.is_valid()) {
			RD::get_singleton()->free_rid(buffer);
		}
	}
	if (instance_cull.version.is_valid()) {
		instance_cull.shader.version_free(instance_cull.version);
	}
}
