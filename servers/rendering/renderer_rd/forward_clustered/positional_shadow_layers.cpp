/**************************************************************************/
/*  positional_shadow_layers.cpp                                          */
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

#include "core/os/os.h"
#include "core/profiling/profiling.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/rendering_server_default.h"

using namespace RendererSceneRenderImplementation;

namespace PositionalShadowLayersInternal {

_FORCE_INLINE_ uint32_t _positional_indices_to_primitives(RSE::PrimitiveType p_primitive, uint32_t p_indices) {
	static const uint32_t divisor[RSE::PRIMITIVE_MAX] = { 1, 2, 1, 3, 1 };
	static const uint32_t subtractor[RSE::PRIMITIVE_MAX] = { 0, 0, 1, 0, 2 };
	if (p_primitive >= RSE::PRIMITIVE_MAX || p_indices <= subtractor[p_primitive]) {
		return 0;
	}
	return (p_indices - subtractor[p_primitive]) / divisor[p_primitive];
}

} // namespace PositionalShadowLayersInternal

void RenderForwardClustered::_free_positional_shadow_cache_scratch() {
	positional_shadow_plans.reset();
	positional_shadow_plan_indices.reset();
	positional_shadow_rebuild_order.reset();
	positional_shadow_plan_inputs.reset();
	positional_shadow_plan_decisions.reset();
	positional_shadow_batch_scratch.reset();
	positional_shadow_static_instances.reset();
	positional_shadow_dynamic_instances.reset();
	positional_shadow_append_list.reset();
	if (positional_shadow_instance_pool.is_configured()) {
		positional_shadow_instance_pool.reset();
	}
}

void RenderForwardClustered::_extract_positional_shadow_draw_batches(
		uint32_t p_element_from,
		uint32_t p_element_count,
		float p_lod_distance_multiplier,
		float p_screen_mesh_lod_threshold,
		const Vector3 &p_cam_origin,
		LocalVector<RendererRD::PositionalShadowAtlasCache::DrawBatch> &r_batches,
		uint32_t *r_primitives) {
	r_batches.clear();
	if (r_primitives != nullptr) {
		*r_primitives = 0;
	}
	if (p_element_count == 0) {
		return;
	}

	const RenderList *rl = &render_list[RENDER_LIST_SECONDARY];
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	const float lod_threshold = get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DISABLE_LOD ? 0.0f : p_screen_mesh_lod_threshold;
	uint32_t total_prims = 0;

	for (uint32_t i = 0; i < p_element_count;) {
		const uint32_t idx = p_element_from + i;
		const uint32_t rep = MAX(1u, uint32_t(rl->element_info[idx].repeat));
		const GeometryInstanceSurfaceDataCache *surf = rl->elements[idx];
		const GeometryInstanceForwardClustered *inst = surf->owner;
		const bool cant_repeat = (inst->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH) || inst->mesh_instance.is_valid();
		if (!cant_repeat) {
			RendererRD::PositionalShadowAtlasCache::DrawBatch batch;
			batch.key.key1 = surf->sort.sort_key1;
			batch.key.key2 = surf->sort.sort_key2;
			batch.key.mirror_spec = uint32_t(inst->mirror) | (uint32_t(surf->uses_lightmap_specular) << 1);
			batch.count = rep;
			r_batches.push_back(batch);
		}

		if (r_primitives != nullptr) {
			uint32_t indices_drawn = 0;
			if (surf->sort.lod_index > 0 && lod_threshold > 0.0f && mesh_storage->mesh_surface_has_lod(surf->surface)) {
				const Vector3 aabb_min = inst->transformed_aabb.position;
				const Vector3 aabb_max = inst->transformed_aabb.position + inst->transformed_aabb.size;
				const Vector3 surface_distance = Vector3(0.0, 0.0, 0.0).max(aabb_min - p_cam_origin).max(p_cam_origin - aabb_max);
				const float lod_distance = float(surface_distance.length());
				mesh_storage->mesh_surface_get_lod(
						surf->surface,
						inst->lod_model_scale * inst->lod_bias,
						lod_distance * p_lod_distance_multiplier,
						lod_threshold,
						indices_drawn);
			} else {
				indices_drawn = mesh_storage->mesh_surface_get_vertices_drawn_count(surf->surface);
			}
			total_prims += PositionalShadowLayersInternal::_positional_indices_to_primitives(surf->primitive, indices_drawn) * rep;
		}

		i += rep;
	}

	RendererRD::PositionalShadowAtlasCache::normalize_draw_batches(r_batches);
	if (r_primitives != nullptr) {
		*r_primitives = total_prims;
	}
}

void RenderForwardClustered::_prepare_positional_shadow_cache(const RenderDataRD *p_render_data, float p_lod_distance_multiplier) {
	GodotProfileZone("Forward+ plan positional shadow cache");
	positional_shadow_plans.clear();
	positional_shadow_rebuild_order.clear();
	positional_shadow_static_instances.clear();
	positional_shadow_dynamic_instances.clear();
	positional_rebuilds_executed_this_frame = 0;

	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	RendererRD::PositionalShadowAtlasCache &cache = light_storage->get_positional_shadow_cache();
	cache.sync_runtime_settings();

	if (!cache.is_enabled() ||
			p_render_data->reflection_probe.is_valid() ||
			p_render_data->shadow_atlas.is_null() ||
			!light_storage->owns_shadow_atlas(p_render_data->shadow_atlas) ||
			get_debug_draw_mode() != RSE::VIEWPORT_DEBUG_DRAW_DISABLED ||
			(p_render_data->cube_shadows.is_empty() && p_render_data->shadows.is_empty())) {
		return;
	}

	const uint32_t total_positional = p_render_data->cube_shadows.size() + p_render_data->shadows.size();
	if (total_positional == 0 || p_render_data->render_shadow_count <= 0) {
		return;
	}

	// Ensure shadow atlas texture is materialized before planning slices.
	light_storage->shadow_atlas_update(p_render_data->shadow_atlas);
	const RID atlas_tex = light_storage->shadow_atlas_get_texture(p_render_data->shadow_atlas);
	if (atlas_tex.is_null()) {
		return;
	}

	const uint64_t frame = RSG::rasterizer->get_frame_number();
	const uint32_t settle_frames = cache.get_config().settle_frames;
	const float lod_threshold = get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DISABLE_LOD ? 0.0f : p_render_data->scene_data->screen_mesh_lod_threshold;
	const Vector3 main_cam_origin = p_render_data->scene_data->cam_transform.origin;
	const bool atlas_16_bits = light_storage->shadow_atlas_is_using_16_bits(p_render_data->shadow_atlas);
	const uint32_t atlas_depth_format = uint32_t(RendererRD::LightStorage::get_shadow_atlas_depth_format(atlas_16_bits));
	const uint32_t cube_depth_format = uint32_t(RendererRD::LightStorage::get_cubemap_depth_format());
	const uint32_t shadow_atlas_size = uint32_t(light_storage->shadow_atlas_get_size(p_render_data->shadow_atlas));
	const uint32_t quadrant_size = shadow_atlas_size >> 1;
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();

	positional_shadow_plans.resize(uint32_t(p_render_data->render_shadow_count));
	for (uint32_t i = 0; i < positional_shadow_plans.size(); i++) {
		positional_shadow_plans[i] = {};
	}

	positional_shadow_plan_indices.clear();
	positional_shadow_plan_indices.reserve(total_positional);
	uint32_t plan_input_count = 0;
	if (positional_shadow_plan_inputs.size() < total_positional) {
		positional_shadow_plan_inputs.resize(total_positional);
	}

	auto enqueue_positional_shadow = [&](int p_shadow_index) {
		if (p_shadow_index < 0 || p_shadow_index >= p_render_data->render_shadow_count) {
			return;
		}
		const RenderShadowData &rsd = p_render_data->render_shadows[p_shadow_index];
		const RID li = rsd.light;
		if (!light_storage->owns_light_instance(li) || !light_storage->shadow_atlas_owns_light_instance(p_render_data->shadow_atlas, li)) {
			return;
		}
		const RID base = light_storage->light_instance_get_base_light(li);
		const RSE::LightType light_type = light_storage->light_get_type(base);
		if (light_type == RSE::LIGHT_DIRECTIONAL) {
			return;
		}

		const uint32_t key = light_storage->shadow_atlas_get_light_instance_key(p_render_data->shadow_atlas, li);
		const uint32_t quadrant = (key >> RendererRD::LightStorage::QUADRANT_SHIFT) & 0x3u;
		const uint32_t shadow = key & RendererRD::LightStorage::SHADOW_INDEX_MASK;
		const uint32_t subdivision = light_storage->shadow_atlas_get_quadrant_subdivision(p_render_data->shadow_atlas, quadrant);
		if (subdivision == 0 || int(shadow) >= light_storage->shadow_atlas_get_quadrant_shadow_size(p_render_data->shadow_atlas, quadrant)) {
			return;
		}

		Rect2i atlas_rect;
		atlas_rect.position.x = int((quadrant & 1u) * quadrant_size);
		atlas_rect.position.y = int((quadrant >> 1u) * quadrant_size);
		const uint32_t shadow_size = quadrant_size / subdivision;
		atlas_rect.position.x += int((shadow % subdivision) * shadow_size);
		atlas_rect.position.y += int((shadow / subdivision) * shadow_size);
		atlas_rect.size.width = int(shadow_size);
		atlas_rect.size.height = int(shadow_size);

		float zfar = light_storage->light_get_param(base, RSE::LIGHT_PARAM_RANGE);
		bool is_cubemap = false;
		bool using_dp = false;
		bool dp_flip = false;
		bool flip_y = false;
		Size2i slice_size = atlas_rect.size;
		Projection light_projection;
		Transform3D light_transform;

		if (light_type == RSE::LIGHT_OMNI) {
			const bool wrap = ((shadow + 1u) % subdivision) == 0u;
			const Vector2i dp_offset = wrap ? Vector2i(1 - int(subdivision), 1) : Vector2i(1, 0);
			if (light_storage->light_omni_get_shadow_mode(base) == RSE::LIGHT_OMNI_SHADOW_CUBE) {
				is_cubemap = true;
				const int face_size = int(shadow_size / 2u);
				slice_size = Size2i(face_size, face_size);
				light_projection = light_storage->light_instance_get_shadow_camera(li, rsd.pass);
				light_transform = light_storage->light_instance_get_shadow_transform(li, rsd.pass);
				flip_y = false;
			} else {
				atlas_rect.position.x += 1;
				atlas_rect.position.y += 1;
				atlas_rect.size.x -= 2;
				atlas_rect.size.y -= 2;
				atlas_rect.position += rsd.pass * atlas_rect.size * dp_offset;
				slice_size = atlas_rect.size;
				light_projection = light_storage->light_instance_get_shadow_camera(li, 0);
				light_transform = light_storage->light_instance_get_shadow_transform(li, 0);
				using_dp = true;
				dp_flip = (rsd.pass == 1);
				flip_y = true;
			}
		} else if (light_type == RSE::LIGHT_SPOT) {
			light_projection = light_storage->light_instance_get_shadow_camera(li, 0);
			light_transform = light_storage->light_instance_get_shadow_transform(li, 0);
			flip_y = true;
		} else if (light_type == RSE::LIGHT_AREA) {
			const Vector2 area_size = light_storage->light_area_get_size(base);
			zfar = light_storage->light_get_param(base, RSE::LIGHT_PARAM_RANGE) + float(area_size.length() / 2.0);
			light_projection = light_storage->light_instance_get_shadow_camera(li, 0);
			light_transform = light_storage->light_instance_get_shadow_transform(li, 0);
			using_dp = true;
			flip_y = true;
		} else {
			return;
		}

		if (slice_size.width <= 0 || slice_size.height <= 0) {
			return;
		}

		const bool reverse_cull = light_storage->light_get_reverse_cull_face_mode(base);

		RendererRD::PositionalShadowAtlasCache::PassPlanInput &input = positional_shadow_plan_inputs[plan_input_count];
		input.desc = {};
		input.static_casters.clear();
		input.static_draw_batches.clear();
		input.dynamic_draw_batches.clear();
		input.screen_coverage = 0.0f;
		input.static_instance_count = 0;
		input.static_draw_count = 0;
		input.static_primitive_count = 0;
		input.dynamic_instance_count = 0;
		input.defer_hit_draw_accounting = false;

		input.desc.key.atlas_id = p_render_data->shadow_atlas.get_id();
		input.desc.key.quadrant = uint8_t(quadrant);
		input.desc.key.slot = shadow;
		input.desc.key.pass = uint8_t(rsd.pass);
		input.desc.key.is_cubemap = is_cubemap ? 1u : 0u;
		input.desc.slot_epoch = light_storage->shadow_atlas_get_light_slot_epoch(p_render_data->shadow_atlas, li);
		input.desc.light_instance_id = li.get_id();
		input.desc.light_version = light_storage->light_get_version(base);
		input.desc.depth_format = is_cubemap ? cube_depth_format : atlas_depth_format;
		input.desc.slice_size = slice_size;
		input.desc.atlas_rect = is_cubemap ? Rect2i(0, 0, slice_size.width, slice_size.height) : atlas_rect;
		input.desc.light_transform = light_transform;
		input.desc.light_projection = light_projection;
		input.desc.zfar = zfar;
		input.desc.light_type = uint8_t(light_type);
		input.desc.pass_mode = uint8_t(using_dp ? PASS_MODE_SHADOW_DP : PASS_MODE_SHADOW);
		input.desc.dp_flip = dp_flip;
		input.desc.flip_y = flip_y;
		input.desc.reverse_cull = reverse_cull;
		input.desc.use_pancake = false;
		input.screen_coverage = light_storage->shadow_atlas_get_light_coverage(p_render_data->shadow_atlas, li);

		const uint32_t static_from = positional_shadow_static_instances.size();
		const uint32_t dynamic_from = positional_shadow_dynamic_instances.size();

		const uint32_t inst_count = uint32_t(rsd.instances.size());
		input.static_casters.reserve(inst_count);
		for (uint32_t j = 0; j < inst_count; j++) {
			RenderGeometryInstance *rgi = rsd.instances[j];
			GeometryInstanceForwardClustered *inst = static_cast<GeometryInstanceForwardClustered *>(rgi);

			const bool transform_settled =
					inst->prev_transform_change_frame != 0xFFFFFFFFULL &&
					frame > inst->prev_transform_change_frame &&
					(frame - inst->prev_transform_change_frame) > settle_frames;
			const bool no_fade = !inst->fade_near && !inst->fade_far && inst->force_alpha >= 1.0f && inst->parent_fade_alpha >= 1.0f;
			bool inst_is_static = transform_settled && no_fade && inst->instance_count == 1 && inst->surface_caches != nullptr;

			const uint32_t casters_before = input.static_casters.size();
			bool has_shadow_surface = false;

			float lod_distance = 0.0f;
			if (inst_is_static && lod_threshold > 0.0f) {
				const Vector3 aabb_min = inst->transformed_aabb.position;
				const Vector3 aabb_max = inst->transformed_aabb.position + inst->transformed_aabb.size;
				const Vector3 surface_distance = Vector3(0.0, 0.0, 0.0).max(aabb_min - main_cam_origin).max(main_cam_origin - aabb_max);
				lod_distance = float(surface_distance.length());
			}

			for (GeometryInstanceSurfaceDataCache *surf = inst->surface_caches; surf != nullptr; surf = surf->next) {
				if (!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW)) {
					continue;
				}
				has_shadow_surface = true;
				if (!inst_is_static) {
					break;
				}
				if (!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_RIGID_MESH) ||
						!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SHARED_SHADOW_MATERIAL) ||
						surf->surface_shadow == nullptr) {
					inst_is_static = false;
					break;
				}

				uint32_t lod_index = 0;
				if (lod_threshold > 0.0f && mesh_storage->mesh_surface_has_lod(surf->surface)) {
					uint32_t indices_drawn = 0;
					lod_index = mesh_storage->mesh_surface_get_lod(
							surf->surface,
							inst->lod_model_scale * inst->lod_bias,
							lod_distance * p_lod_distance_multiplier,
							lod_threshold,
							indices_drawn);
				}

				RendererRD::PositionalShadowAtlasCache::StaticCasterRecord rec;
				rec.surface = reinterpret_cast<uintptr_t>(surf);
				rec.transform_frame = inst->prev_transform_change_frame;
				rec.vertices_id = mesh_storage->mesh_surface_get_geometry_revision(surf->surface_shadow, rec.geometry_revision).get_id();
				rec.lod_cull = (lod_index & 0xFFu) |
						(uint32_t(inst->mirror) << 8) |
						(uint32_t(bool(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS)) << 9) |
						(uint32_t(inst->non_uniform_scale) << 10);
				input.static_casters.push_back(rec);
			}

			if (!has_shadow_surface) {
				continue;
			}

			if (inst_is_static) {
				positional_shadow_static_instances.push_back(rgi);
				input.static_instance_count++;
			} else {
				input.static_casters.resize(casters_before);
				positional_shadow_dynamic_instances.push_back(rgi);
				input.dynamic_instance_count++;
			}
		}

		// When dynamic casters exist on a hit, defer draw-savings accounting until the dynamic
		// pass is built so shared static+dynamic batches are subtracted accurately.
		input.defer_hit_draw_accounting = (input.dynamic_instance_count > 0);

		PositionalShadowPassPlan &plan = positional_shadow_plans[uint32_t(p_shadow_index)];
		plan.valid = true;
		plan.slice_key = input.desc.key;
		plan.atlas_rect = input.desc.atlas_rect;
		plan.slice_size = slice_size;
		plan.light_projection = light_projection;
		plan.light_transform = light_transform;
		plan.zfar = zfar;
		plan.is_cubemap = is_cubemap;
		plan.using_dp = using_dp;
		plan.dp_flip = dp_flip;
		plan.flip_y = flip_y;
		plan.reverse_cull = reverse_cull;
		plan.static_from = static_from;
		plan.static_count = positional_shadow_static_instances.size() - static_from;
		plan.dynamic_from = dynamic_from;
		plan.dynamic_count = positional_shadow_dynamic_instances.size() - dynamic_from;

		positional_shadow_plan_indices.push_back(uint32_t(p_shadow_index));
		plan_input_count++;
	};

	for (const int &idx : p_render_data->cube_shadows) {
		enqueue_positional_shadow(idx);
	}
	for (const int &idx : p_render_data->shadows) {
		enqueue_positional_shadow(idx);
	}

	if (plan_input_count == 0) {
		return;
	}

	positional_shadow_plan_inputs.resize(plan_input_count);
	cache.plan_passes(frame, positional_shadow_plan_inputs, positional_shadow_plan_decisions);

	uint32_t rebuild_count = 0;
	for (uint32_t i = 0; i < positional_shadow_plan_indices.size(); i++) {
		const uint32_t shadow_idx = positional_shadow_plan_indices[i];
		PositionalShadowPassPlan &plan = positional_shadow_plans[shadow_idx];
		plan.action = positional_shadow_plan_decisions[i].action;
		plan.static_depth_texture = positional_shadow_plan_decisions[i].static_depth_texture;
		plan.rebuild_priority_rank = positional_shadow_plan_decisions[i].rebuild_priority_rank;
		if (plan.action == RendererRD::PositionalShadowAtlasCache::SliceAction::REBUILD_STATIC) {
			rebuild_count++;
		}
	}

	if (rebuild_count > 0) {
		positional_shadow_rebuild_order.resize(rebuild_count);
		for (uint32_t i = 0; i < rebuild_count; i++) {
			positional_shadow_rebuild_order[i] = UINT32_MAX;
		}
		for (uint32_t i = 0; i < positional_shadow_plan_indices.size(); i++) {
			const uint32_t shadow_idx = positional_shadow_plan_indices[i];
			const PositionalShadowPassPlan &plan = positional_shadow_plans[shadow_idx];
			if (plan.action == RendererRD::PositionalShadowAtlasCache::SliceAction::REBUILD_STATIC && plan.rebuild_priority_rank < rebuild_count) {
				positional_shadow_rebuild_order[plan.rebuild_priority_rank] = shadow_idx;
			}
		}
	}
}

void RenderForwardClustered::_execute_positional_shadow_rebuilds(const RenderDataRD *p_render_data, float p_lod_distance_multiplier, const Size2i &p_viewport_size) {
	if (positional_shadow_rebuild_order.is_empty()) {
		return;
	}

	GodotProfileZone("Forward+ rebuild positional shadow slices");
	using SliceAction = RendererRD::PositionalShadowAtlasCache::SliceAction;

	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	RendererRD::PositionalShadowAtlasCache &cache = light_storage->get_positional_shadow_cache();
	const RID atlas_fb = light_storage->shadow_atlas_get_fb(p_render_data->shadow_atlas);
	const RID atlas_tex = light_storage->shadow_atlas_get_texture(p_render_data->shadow_atlas);

	// Execute static rebuilds strictly in plan_passes() coverage/anti-starvation priority order
	// so higher-priority slices always consume the millisecond budget before lower-priority ones.
	// Submit each rebuilt slice before timing ends so pipeline setup, draw-command recording, and
	// snapshot copies are accounted for before deciding whether to admit the next slice.
	for (uint32_t r = 0; r < positional_shadow_rebuild_order.size(); r++) {
		const uint32_t shadow_idx = positional_shadow_rebuild_order[r];
		if (shadow_idx >= positional_shadow_plans.size()) {
			continue;
		}
		PositionalShadowPassPlan &plan = positional_shadow_plans[shadow_idx];
		if (!plan.valid || plan.action != SliceAction::REBUILD_STATIC || plan.static_depth_texture.is_null()) {
			continue;
		}

		if (positional_rebuilds_executed_this_frame > 0 && !cache.is_within_time_budget()) {
			cache.downgrade_rebuild_to_fallback(plan.slice_key);
			plan.action = SliceAction::BUDGET_FALLBACK_FULL;
			continue;
		}

		const uint64_t t0 = OS::get_singleton()->get_ticks_usec();

		RID render_fb;
		Rect2i target_rect;
		if (plan.is_cubemap) {
			render_fb = FramebufferCacheRD::get_singleton()->get_cache(plan.static_depth_texture);
			if (render_fb.is_null()) {
				cache.downgrade_rebuild_to_fallback(plan.slice_key);
				plan.action = SliceAction::BUDGET_FALLBACK_FULL;
				continue;
			}
			target_rect = Rect2i();
		} else {
			if (atlas_fb.is_null() || atlas_tex.is_null()) {
				cache.downgrade_rebuild_to_fallback(plan.slice_key);
				plan.action = SliceAction::BUDGET_FALLBACK_FULL;
				continue;
			}
			render_fb = atlas_fb;
			target_rect = plan.atlas_rect;
		}

		_render_shadow_begin();

		positional_shadow_append_list.clear();
		for (uint32_t i = 0; i < plan.static_count; i++) {
			positional_shadow_append_list.push_back(positional_shadow_static_instances[plan.static_from + i]);
		}

		// Render atlas slots directly at their exact target viewport rect for bit-exact
		// subpixel/projection/reverse-Z parity with stock, then snapshot into the static slice.
		// Cubemap faces render at (0, 0, face_size, face_size) directly into their static slice.
		_render_shadow_append(
				render_fb,
				positional_shadow_append_list,
				plan.light_projection,
				plan.light_transform,
				plan.zfar,
				0,
				0,
				plan.reverse_cull,
				plan.using_dp,
				plan.dp_flip,
				false,
				p_lod_distance_multiplier,
				p_render_data->scene_data->screen_mesh_lod_threshold,
				target_rect,
				plan.flip_y,
				true,
				true,
				true,
				p_render_data->render_info,
				p_viewport_size,
				p_render_data->scene_data->cam_transform,
				false);

		SceneState::ShadowPass &static_pass = scene_state.shadow_passes[scene_state.shadow_passes.size() - 1];
		if (!plan.is_cubemap) {
			static_pass.positional_copy_after_draw = true;
			static_pass.positional_copy_whole_subresource = false;
			static_pass.positional_static_depth = plan.static_depth_texture;
			static_pass.positional_target_texture = atlas_tex;
			static_pass.positional_copy_rect = plan.atlas_rect;
			static_pass.positional_dst_layer = 0u;
			static_pass.positional_slice_key = plan.slice_key;
		}

		uint32_t static_prims = 0;
		_extract_positional_shadow_draw_batches(
				static_pass.element_from,
				static_pass.element_count,
				p_lod_distance_multiplier,
				p_render_data->scene_data->screen_mesh_lod_threshold,
				p_render_data->scene_data->cam_transform.origin,
				positional_shadow_batch_scratch,
				&static_prims);
		cache.set_slice_static_metrics(plan.slice_key, positional_shadow_batch_scratch, static_prims, plan.static_count);
		cache.commit_rebuild(plan.slice_key);

		_render_shadow_process();
		_render_shadow_end();

		plan.rebuilt_this_frame = true;
		positional_rebuilds_executed_this_frame++;
		const uint64_t t1 = OS::get_singleton()->get_ticks_usec();
		if (t1 >= t0) {
			cache.record_rebuild_time_usec(t1 - t0);
		}
	}

	positional_shadow_append_list.clear();
}

bool RenderForwardClustered::_append_positional_cached_shadow_pass(
		const PositionalShadowPassPlan &p_plan,
		RID p_render_fb,
		RID p_target_texture,
		const Rect2i &p_target_rect,
		const Rect2i &p_copy_rect,
		uint32_t p_dst_layer,
		const Projection &p_light_projection,
		const Transform3D &p_light_transform,
		float p_zfar,
		bool p_reverse_cull_face,
		bool p_using_dual_paraboloid,
		bool p_using_dual_paraboloid_flip,
		bool p_use_pancake,
		float p_lod_distance_multiplier,
		float p_screen_mesh_lod_threshold,
		bool p_flip_y,
		RenderingServerTypes::RenderInfo *p_render_info,
		const Size2i &p_viewport_size,
		const Transform3D &p_main_cam_transform) {
	using SliceAction = RendererRD::PositionalShadowAtlasCache::SliceAction;
	if (!p_plan.valid || p_plan.static_depth_texture.is_null() || p_target_texture.is_null()) {
		return false;
	}
	if (p_plan.action != SliceAction::USE_CACHED_STATIC && !p_plan.rebuilt_this_frame) {
		return false;
	}

	RendererRD::PositionalShadowAtlasCache &cache = RendererRD::LightStorage::get_singleton()->get_positional_shadow_cache();

	// Atlas slots rebuilt earlier this frame already have static depth in p_render_fb[p_target_rect].
	if (p_plan.rebuilt_this_frame && !p_plan.is_cubemap) {
		if (p_plan.dynamic_count == 0) {
			return true;
		}
		positional_shadow_append_list.clear();
		for (uint32_t i = 0; i < p_plan.dynamic_count; i++) {
			positional_shadow_append_list.push_back(positional_shadow_dynamic_instances[p_plan.dynamic_from + i]);
		}

		_render_shadow_append(
				p_render_fb,
				positional_shadow_append_list,
				p_light_projection,
				p_light_transform,
				p_zfar,
				0,
				0,
				p_reverse_cull_face,
				p_using_dual_paraboloid,
				p_using_dual_paraboloid_flip,
				p_use_pancake,
				p_lod_distance_multiplier,
				p_screen_mesh_lod_threshold,
				p_target_rect,
				p_flip_y,
				false,
				false,
				true,
				p_render_info,
				p_viewport_size,
				p_main_cam_transform,
				false);

		SceneState::ShadowPass &dyn_pass = scene_state.shadow_passes[scene_state.shadow_passes.size() - 1];
		dyn_pass.clear_depth = false;
		positional_shadow_append_list.clear();
		return true;
	}

	// Cache HIT (or cubemap face rebuilt into its static slice): copy static depth into target,
	// then overlay dynamic casters without clearing depth.
	const bool is_cache_hit = !p_plan.rebuilt_this_frame && p_plan.action == SliceAction::USE_CACHED_STATIC;
	if (p_plan.dynamic_count > 0) {
		positional_shadow_append_list.clear();
		for (uint32_t i = 0; i < p_plan.dynamic_count; i++) {
			positional_shadow_append_list.push_back(positional_shadow_dynamic_instances[p_plan.dynamic_from + i]);
		}

		_render_shadow_append(
				p_render_fb,
				positional_shadow_append_list,
				p_light_projection,
				p_light_transform,
				p_zfar,
				0,
				0,
				p_reverse_cull_face,
				p_using_dual_paraboloid,
				p_using_dual_paraboloid_flip,
				p_use_pancake,
				p_lod_distance_multiplier,
				p_screen_mesh_lod_threshold,
				p_target_rect,
				p_flip_y,
				false,
				false,
				true,
				p_render_info,
				p_viewport_size,
				p_main_cam_transform,
				false);

		SceneState::ShadowPass &dyn_pass = scene_state.shadow_passes[scene_state.shadow_passes.size() - 1];
		dyn_pass.clear_depth = false;
		dyn_pass.positional_copy_before_draw = true;
		dyn_pass.positional_copy_whole_subresource = p_plan.is_cubemap;
		dyn_pass.positional_static_depth = p_plan.static_depth_texture;
		dyn_pass.positional_target_texture = p_target_texture;
		dyn_pass.positional_copy_rect = p_copy_rect;
		dyn_pass.positional_dst_layer = p_dst_layer;
		dyn_pass.positional_slice_key = p_plan.slice_key;

		if (is_cache_hit) {
			_extract_positional_shadow_draw_batches(
					dyn_pass.element_from,
					dyn_pass.element_count,
					p_lod_distance_multiplier,
					p_screen_mesh_lod_threshold,
					p_main_cam_transform.origin,
					positional_shadow_batch_scratch);
			cache.record_hit_dynamic_batches(p_plan.slice_key, positional_shadow_batch_scratch);
		}
	} else {
		SceneState::ShadowPass copy_only_pass;
		copy_only_pass.element_from = 0;
		copy_only_pass.element_count = 0;
		copy_only_pass.pass_mode = p_using_dual_paraboloid ? PASS_MODE_SHADOW_DP : PASS_MODE_SHADOW;
		copy_only_pass.rp_uniform_set = RID();
		copy_only_pass.lod_distance_multiplier = p_lod_distance_multiplier;
		copy_only_pass.screen_mesh_lod_threshold = p_screen_mesh_lod_threshold;
		copy_only_pass.framebuffer = p_render_fb;
		copy_only_pass.rect = p_target_rect;
		copy_only_pass.clear_depth = false;
		copy_only_pass.flip_cull = false;
		copy_only_pass.far_shadow_pass = false;
		copy_only_pass.static_layer = -1;
		copy_only_pass.positional_static_depth = p_plan.static_depth_texture;
		copy_only_pass.positional_target_texture = p_target_texture;
		copy_only_pass.positional_copy_rect = p_copy_rect;
		copy_only_pass.positional_dst_layer = p_dst_layer;
		copy_only_pass.positional_slice_key = p_plan.slice_key;
		copy_only_pass.positional_copy_before_draw = true;
		copy_only_pass.positional_copy_after_draw = false;
		copy_only_pass.positional_copy_whole_subresource = p_plan.is_cubemap;
		copy_only_pass.uniform_buffer_index = 0;
		scene_state.shadow_passes.push_back(copy_only_pass);
	}

	positional_shadow_append_list.clear();
	return true;
}
