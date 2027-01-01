/**************************************************************************/
/*  occlusion_blocks.cpp                                                  */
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
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererSceneRenderImplementation;

uint32_t RenderForwardClustered::InstanceDepth::parse(const String &p_name, bool p_study) {
	if (p_name == "color") {
		return COLOR;
	}
	if (p_name == "temporal" || p_name == "1") {
		return TEMPORAL;
	}
	if (p_name == "rigid") {
		return RIGID;
	}
	if (p_name == "solid") {
		return RIGID | TERRAIN | SPLIT | COMPACT;
	}
	if (p_name == "solid_color") {
		return RIGID | TERRAIN | SPLIT | COMPACT | COLOR;
	}
	if (p_name == "shared") {
		return SHARED;
	}
	if (p_name == "terrain") {
		return SHARED | TERRAIN;
	}
	if (p_name == "blocks") {
		return BLOCKS;
	}
	if (p_name == "cover") {
		return COVER;
	}
	if (p_name == "compact") {
		return PACKED;
	}
	if (p_name == "auto") {
		return PACKED | ADAPTIVE;
	}
	if (p_study && (p_name == "coarse" || p_name == "auto_coarse")) {
		return PACKED | COARSE_TEST | (p_name == "auto_coarse" ? ADAPTIVE : OFF);
	}
	if (p_name == "pages") {
		return TEMPORAL | TERRAIN | PAGES | COMPACT;
	}
	if (p_name == "packed") {
		return TEMPORAL | COMPACT;
	}
	return OFF;
}

void RenderForwardClustered::_queue_occlusion_blocks(const RenderDataRD *p_render_data) {
	RenderList &list = render_list[RENDER_LIST_OPAQUE];
	BlockDepth &b = block_depth;
	const bool split = instance_depth.features & InstanceDepth::SPLIT;
	const bool pages = instance_depth.features & InstanceDepth::PAGES;
	const bool rigid = instance_depth.features & InstanceDepth::RIGID;
	auto *meshes = RendererRD::MeshStorage::get_singleton();
	const Vector3 eye = p_render_data->scene_data->cam_transform.origin;
	const RendererRD::TerrainHorizon *horizon = (instance_depth.features & InstanceDepth::TERRAIN) ?
			RendererRD::TextureStorage::get_singleton()->render_target_get_occlusion_terrain(p_render_data->render_buffers->get_render_target()) : nullptr;
	b.slots.resize(list.elements.size());
	for (uint32_t &slot : b.slots) {
		slot = UINT32_MAX;
	}
	for (uint32_t i = 0, end = 0; i < list.elements.size(); i = end) {
		const auto *surf = list.elements[i];
		auto &info = list.element_info[i];
		end = i + MAX(info.repeat, 1u);
		using Surface = GeometryInstanceSurfaceDataCache;
		const uint32_t mask = Surface::FLAG_PASS_ALPHA | Surface::FLAG_PASS_OPAQUE;
		if ((surf->flags & mask) != Surface::FLAG_PASS_OPAQUE || surf->primitive != RSE::PRIMITIVE_TRIANGLES ||
				surf->owner->instance_count == 0 || surf->owner->base_flags & (INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT | INSTANCE_DATA_FLAG_PARTICLES)) {
			continue;
		}
		// The flag only denotes a triangle MultiMesh. Exclude a page only
		// when the per-instance path actually queued it for this camera.
		if ((surf->flags & Surface::FLAG_CULL_MULTIMESH) && !instance_cull.camera.jobs.is_empty() && surf->instance_cull_job != UINT32_MAX) {
			continue;
		}
		float margin;
		const RSE::OcclusionPage page = meshes->mesh_surface_get_occlusion_page(surf->surface, margin);
		const bool vegetation = page >= RSE::OCCLUSION_PAGE_CARD;
		const bool multi = surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH;
		if ((vegetation ? !pages : !rigid) || (!multi && !(surf->flags & Surface::FLAG_RIGID_MESH)) ||
				(multi && !vegetation && !split) || (multi && end != i + 1)) {
			continue;
		}
		const auto *shader = surf->shader;
		if (!meshes->mesh_surface_has_fixed_positions(surf->surface) ||
				shader->uses_position || (!vegetation && (shader->uses_vertex || shader->uses_vertex_time)) || shader->writes_depth ||
				shader->writes_modelview_or_projection || shader->uses_skip_vertex_transform || shader->uses_z_clip_scale ||
				shader->uses_point_size || shader->stencil_enabled) {
			continue;
		}
		const uint32_t index_count = meshes->mesh_surface_get_index_count(surf->surface, info.lod_index);
		const uint32_t count = index_count ? index_count : meshes->mesh_surface_get_vertex_count(surf->surface);
		const uint32_t minimum = vegetation ? 96 : 3000;
		if (uint64_t(count) * (multi ? surf->owner->instance_count : end - i) < minimum || b.blocks.size() + 16 > 64 * 65535) {
			continue;
		}
		const bool surface_bounds = split && !multi && !vegetation;
		const AABB local = meshes->mesh_surface_get_aabb(surf->surface);
		AABB box = surface_bounds ? surf->owner->transform.xform(local) : surf->owner->transformed_aabb;
		bool eligible = true;
		for (uint32_t j = i + 1; j < end; j++) {
			const auto *other = list.elements[j];
			if (!(other->flags & Surface::FLAG_RIGID_MESH) || other->surface != surf->surface) {
				eligible = false;
				break;
			}
			const AABB next = surface_bounds ? other->owner->transform.xform(local) : other->owner->transformed_aabb;
			// A repeated mesh can span several buildings. Split at an existing
			// instance boundary. Element offsets and instance data stay intact.
			if (surface_bounds && uint64_t(j - i) * count >= minimum && uint64_t(end - j) * count >= minimum &&
					box.get_center().distance_squared_to(next.get_center()) > MAX(64.0f, box.size.length_squared())) {
				end = j;
				for (uint32_t k = i; k < j; k++) {
					list.element_info[k].repeat = j - k;
				}
				break;
			}
			box.merge_with(next);
		}
		if (!eligible || !box.is_finite() || !box.get_end().is_finite()) {
			continue;
		}
		const uint32_t instances = multi ? surf->owner->instance_count : end - i;
		const auto &ranges = meshes->mesh_surface_get_occlusion_ranges(surf->surface);
		const bool subdivide = surface_bounds && instances == 1 && info.lod_index == 0 && index_count && !ranges.is_empty() && ranges.size() <= b.draw_limit;
		const uint32_t span = subdivide ? ranges.size() : 1;
		box.grow_by(margin);
		if (!subdivide && box.grow(0.15f).has_point(eye)) {
			continue;
		}
		b.slots[i] = b.blocks.size();
		for (uint32_t j = 0; j < span; j++) {
			const AABB bounds = subdivide ? surf->owner->transform.xform(ranges[j].bounds).grow(margin) : box;
			OcclusionBlock block;
			const Vector3 center = bounds.get_center();
			for (int axis = 0; axis < 3; axis++) {
				block.center[axis] = center[axis];
				block.half_size[axis] = bounds.size[axis] * 0.5f + 0.01f;
			}
			block.count = subdivide ? ranges[j].count : count;
			block.first_index = subdivide ? ranges[j].first : 0;
			block.instance_count = instances;
			block.span = j == 0 ? span : 0;
			block.kind = page;
			b.blocks.push_back(block);
		}
		if (horizon && horizon->predicts_hidden(eye, box.grow(0.10f))) {
			b.deferred.push_back(i);
		}
	}
}

void RenderForwardClustered::_partition_depth_order(const uint32_t *&r_order, int &r_count) {
	// Only change the depth list once all GPU resources have been prepared.
	// Each deferred command is tested again against actual current-frame depth.
	BlockDepth &b = block_depth;
	const auto &info = render_list[RENDER_LIST_OPAQUE].element_info;
	b.early_order.clear();
	for (uint32_t index : b.deferred) {
		b.slots[index] |= 0x80000000u;
		instance_depth.late_order.push_back(index);
	}
	for (int j = 0; j < r_count;) {
		const uint32_t i = r_order ? r_order[j] : uint32_t(j);
		if (b.slots[i] == UINT32_MAX || !(b.slots[i] & 0x80000000u)) {
			b.early_order.push_back(i);
		}
		j += r_order ? 1 : MAX(info[i].repeat, 1u);
	}
	for (uint32_t index : b.deferred) {
		b.slots[index] &= 0x7fffffffu;
	}
	r_order = b.early_order.ptr();
	r_count = b.early_order.size();
}

bool RenderForwardClustered::_prepare_occlusion_blocks(RID p_tiles, RID p_sampler) {
	BlockDepth &b = block_depth;
	RD *rd = RD::get_singleton();
	if (b.version.is_null()) {
		Vector<String> modes;
		modes.push_back("\n");
		b.shader.initialize(modes);
		b.version = b.shader.version_create();
		b.pipeline = rd->compute_pipeline_create(b.shader.version_get_shader(b.version, 0));
	}
	ERR_FAIL_COND_V(b.pipeline.is_null(), false);
	if (b.blocks.size() > b.capacity) {
		if (b.inputs.is_valid()) {
			rd->free_rid(b.inputs);
			rd->free_rid(b.commands);
		}
		b.capacity = Math::next_power_of_2(b.blocks.size());
		b.inputs = rd->storage_buffer_create(b.capacity * sizeof(OcclusionBlock));
		b.commands = rd->storage_buffer_create(b.capacity * 24, {}, RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		if (b.inputs.is_null() || b.commands.is_null()) {
			for (RID *buffer : { &b.inputs, &b.commands }) {
				if (buffer->is_valid()) {
					rd->free_rid(*buffer);
					*buffer = RID();
				}
			}
			b.capacity = 0;
			return false;
		}
	}
	if (rd->buffer_update(b.inputs, 0, b.blocks.size() * sizeof(OcclusionBlock), b.blocks.ptr()) != OK) {
		return false;
	}
	RD::Uniform pyramid(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, p_sampler);
	pyramid.append_id(p_tiles);
	b.bindings = UniformSetCacheRD::get_singleton()->get_cache(b.shader.version_get_shader(b.version, 0), 0, pyramid,
			RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 1, instance_depth.view_buffer),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, b.inputs), RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, b.commands));
	return b.bindings.is_valid();
}

void RenderForwardClustered::OcclusionFeedback::miss(uint32_t p_flags) {
	enabled &= ~(weak & p_flags);
	weak |= p_flags;
}

void RenderForwardClustered::OcclusionFeedback::observe(uint32_t p_flag, int64_t p_saved, int64_t p_budget) {
	// Two weak observations to disable. Re-enabling requires the full budget.
	if (p_saved >= p_budget) {
		enabled |= p_flag;
		weak &= ~p_flag;
	} else if (p_saved < p_budget * 2 / 3) {
		miss(p_flag);
	} else {
		weak &= ~p_flag;
	}
}

void RenderForwardClustered::_select_occlusion_features(RenderBufferDataForwardClustered &p_buffers, const Transform3D &p_camera) {
	InstanceDepth &d = instance_depth;
	const bool adaptive = d.features & InstanceDepth::ADAPTIVE;
	if (p_buffers.occlusion_feedback.is_null() || p_buffers.occlusion_feedback->requested != d.features) {
		p_buffers.occlusion_feedback.instantiate();
		p_buffers.occlusion_feedback->requested = d.features;
	}
	d.feedback = p_buffers.occlusion_feedback;
	OcclusionFeedback &f = **d.feedback;
	++f.frame;
	const bool moved = f.anchor.origin.distance_squared_to(p_camera.origin) > 25 ||
			f.anchor.basis.get_column(2).dot(p_camera.basis.get_column(2)) < 0.965f;
	const bool probe = f.frame == 1 || f.frame - f.last_probe >= (moved ? 24u : 180u);
	if (probe) {
		f.last_probe = f.frame;
		f.anchor = p_camera;
		f.pending_probe = 0;
	} else if (adaptive && f.pending_probe && f.frame - f.last_probe <= RD::get_singleton()->get_frame_delay()) {
		// Keep the probed features until both readbacks arrive. A failed readback
		// cannot leave an inactive view probing indefinitely.
		d.features = f.requested;
	} else if (adaptive) {
		d.features = f.enabled | InstanceDepth::COMPACT | InstanceDepth::ADAPTIVE | (f.requested & InstanceDepth::COARSE_TEST);
		if (f.enabled & InstanceDepth::RIGID) {
			d.features |= InstanceDepth::SPLIT;
		}
		if (!(f.enabled & (InstanceDepth::COLOR | InstanceDepth::RIGID | InstanceDepth::PAGES))) {
			d.features = InstanceDepth::OFF;
		}
	}
	d.sample = probe || (d.features && f.frame % 32 == 0 && f.frame - f.last_probe > RD::get_singleton()->get_frame_delay());
	if (instance_cull.trace && (probe || f.frame % 120 == 0)) {
		print_line(vformat("OCCLUSION_POLICY frame=%d probe=%d active=%d late_jobs=%d draw_limit=%d", f.frame, int(probe), d.features, f.late_jobs.size(), block_depth.draw_limit));
	}
}

void RenderForwardClustered::_sample_instance_visibility() {
	const InstanceCullBatch &c = instance_cull.camera;
	PackedInt64Array keys;
	keys.resize(c.jobs.size());
	int64_t *out = keys.ptrw();
	for (const InstanceCullJob &job : c.jobs) {
		*out++ = job.feedback_key();
	}
	const Error error = RD::get_singleton()->buffer_get_data_async(instance_depth.late_commands,
			callable_mp_static(&_receive_instance_sample).bind(keys, instance_cull.trace, instance_depth.feedback),
			c.input_capacity * 20, c.jobs.size() * 8);
	if (error == OK && instance_depth.feedback->frame == instance_depth.feedback->last_probe) {
		instance_depth.feedback->pending_probe |= InstanceDepth::COLOR;
	}
}

void RenderForwardClustered::_receive_instance_sample(const PackedByteArray &p_data, const PackedInt64Array &p_jobs, bool p_trace, const Ref<OcclusionFeedback> &p_feedback) {
	ERR_FAIL_COND(p_feedback.is_null());
	p_feedback->pending_probe &= ~InstanceDepth::COLOR;
	ERR_FAIL_COND(p_jobs.is_empty() || p_data.size() < p_jobs.size() * 8);
	const uint32_t *sample = reinterpret_cast<const uint32_t *>(p_data.ptr());
	p_feedback->late_jobs.clear();
	int64_t hidden = 0;
	int64_t recovered = 0;
	for (int i = 0; i < p_jobs.size(); ++i) {
		const uint64_t key = p_jobs[i];
		const uint32_t triangles = uint32_t(key) / 3;
		const int64_t saved = int64_t(sample[2 * i]) * triangles;
		const int64_t late = int64_t(sample[2 * i + 1]) * triangles;
		hidden += saved;
		recovered += late;
		if (saved > late + 512) {
			p_feedback->late_jobs.insert(key);
		}
	}
	if (p_feedback->requested & InstanceDepth::ADAPTIVE) {
		p_feedback->observe(InstanceDepth::TEMPORAL, hidden - recovered, 90000 + p_jobs.size() * 75);
	}
	if (p_trace) {
		print_line(vformat("OCCLUSION_INSTANCES hidden_tri=%d recovered_tri=%d late_jobs=%d/%d enabled=%d", hidden, recovered, p_feedback->late_jobs.size(), p_jobs.size(), p_feedback->enabled));
	}
}

void RenderForwardClustered::_sample_occlusion_blocks(bool p_trace) {
	const BlockDepth &b = block_depth;
	PackedInt64Array info;
	info.resize(b.blocks.size());
	int64_t *data = info.ptrw();
	for (uint32_t i = 0; i < b.blocks.size(); ++i) {
		const OcclusionBlock &block = b.blocks[i];
		data[i] = (int64_t(block.count) * block.instance_count / 3 << 16) | (block.kind << 8) | block.span;
	}
	for (uint32_t index : b.deferred) {
		data[b.slots[index]] |= 0x8000;
	}
	const Ref<OcclusionFeedback> feedback = instance_depth.sample ? instance_depth.feedback : Ref<OcclusionFeedback>();
	const Error error = RD::get_singleton()->buffer_get_data_async(b.commands, callable_mp_static(&_receive_block_sample).bind(info, b.compact, p_trace, feedback), 0, b.blocks.size() * 24);
	if (error == OK && feedback.is_valid() && feedback->frame == feedback->last_probe) {
		feedback->pending_probe |= InstanceDepth::RIGID;
	}
}

void RenderForwardClustered::_receive_block_sample(const PackedByteArray &p_data, const PackedInt64Array &p_info, bool p_packed, bool p_trace, const Ref<OcclusionFeedback> &p_feedback) {
	if (p_feedback.is_valid()) {
		p_feedback->pending_probe &= ~InstanceDepth::RIGID;
	}
	ERR_FAIL_COND(p_info.is_empty() || p_data.size() < p_info.size() * 24);
	const uint32_t *cmd = reinterpret_cast<const uint32_t *>(p_data.ptr());
	const uint32_t *counts = cmd + p_info.size() * 5;
	int64_t hidden[RSE::OCCLUSION_PAGE_MAX] = {};
	int tested[RSE::OCCLUSION_PAGE_MAX] = {};
	int rejected[RSE::OCCLUSION_PAGE_MAX] = {};
	int64_t total = 0, triangles = 0, terrain = 0;
	int64_t architecture = 0, architecture_late = 0;
	int structure_groups = 0, structure_hidden = 0, structure_split = 0;
	int visible = 0, deferred = 0, recovered = 0, split = 0;
	for (int i = 0; i < p_info.size();) {
		const int span = p_info[i] & 0xff;
		const int kind = (p_info[i] >> 8) & 0x7f;
		const int draws = counts[i];
		ERR_FAIL_COND(span < 1 || span > p_info.size() - i || kind >= RSE::OCCLUSION_PAGE_MAX || draws < 0 || draws > span);
		visible += draws;
		split += span > 1;
		int64_t submitted = 0;
		int64_t input = 0;
		for (int j = 0; j < span; j++) {
			input += p_info[i + j] >> 16;
			if (!p_packed || j < draws) {
				submitted += int64_t(cmd[(i + j) * 5]) * cmd[(i + j) * 5 + 1] / 3;
			}
		}
		if (kind == RSE::OCCLUSION_PAGE_STRUCTURE) {
			structure_groups++;
			structure_hidden += draws == 0;
			structure_split += span > 1;
			architecture += input;
			if (p_info[i] & 0x8000) {
				architecture_late += input - submitted;
			}
		}
		if (p_info[i] & 0x8000) {
			deferred++;
			recovered += draws != 0;
			terrain += input - submitted * 2;
		}
		total += input;
		triangles += submitted;
		hidden[kind] += input - submitted;
		tested[kind] += span;
		rejected[kind] += span - draws;
		i += span;
	}
	const int rigid = RSE::OCCLUSION_PAGE_NONE;
	const int structure = RSE::OCCLUSION_PAGE_STRUCTURE;
	tested[rigid] += tested[structure];
	rejected[rigid] += rejected[structure];
	hidden[rigid] += hidden[structure];
	const int card = RSE::OCCLUSION_PAGE_CARD;
	const int meadow = RSE::OCCLUSION_PAGE_MEADOW;
	const int turf = RSE::OCCLUSION_PAGE_TURF;
	const int shrub = RSE::OCCLUSION_PAGE_SHRUB;
	if (p_feedback.is_valid() && (p_feedback->requested & InstanceDepth::ADAPTIVE)) {
		// A previous category may have disappeared while the other is still present.
		p_feedback->observe(InstanceDepth::RIGID, hidden[rigid], 80000 + tested[rigid] * 200);
		p_feedback->observe(InstanceDepth::PAGES, hidden[card] + hidden[meadow] + hidden[turf] + hidden[shrub], 16000 + (p_info.size() - tested[rigid]) * 40);
		p_feedback->observe(InstanceDepth::TERRAIN, terrain, 25000 + p_info.size() * 50);
	}
	if (p_trace) {
		print_line(vformat("OCCLUSION_BLOCK visible=%d/%d triangles=%d/%d deferred=%d recovered=%d split=%d compact=%d reductions=1", visible, p_info.size(), triangles, total, deferred, recovered, split, int(p_packed)));
		print_line(vformat("OCCLUSION_REJECT rigid=%d/%d card=%d/%d meadow=%d/%d turf=%d/%d", rejected[rigid], tested[rigid], rejected[card], tested[card], rejected[meadow], tested[meadow], rejected[turf], tested[turf]));
		print_line(vformat("OCCLUSION_SAVED rigid=%d card=%d meadow=%d turf=%d terrain_net=%d", hidden[rigid], hidden[card], hidden[meadow], hidden[turf], terrain));
		print_line(vformat("OCCLUSION_SHRUB rejected=%d/%d hidden_tri=%d", rejected[shrub], tested[shrub], hidden[shrub]));
		print_line(vformat("OCCLUSION_ARCHITECTURE hidden_groups=%d/%d split=%d hidden_ranges=%d/%d hidden_tri=%d/%d deferred_hidden_tri=%d", structure_hidden, structure_groups, structure_split, rejected[structure], tested[structure], hidden[structure], architecture, architecture_late));
	}
}

void RenderForwardClustered::_free_occlusion_blocks() {
	BlockDepth &b = block_depth;
	for (RID *rid : { &b.inputs, &b.commands, &b.pipeline }) {
		if (rid->is_valid()) {
			RD::get_singleton()->free_rid(*rid);
			*rid = RID();
		}
	}
	if (b.version.is_valid()) {
		b.shader.version_free(b.version);
		b.version = RID();
	}
	b.capacity = 0;
}
