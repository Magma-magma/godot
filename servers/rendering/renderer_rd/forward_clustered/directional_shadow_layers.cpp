/**************************************************************************/
/*  directional_shadow_layers.cpp                                         */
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

#include "core/profiling/profiling.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/rendering_server_default.h"

using namespace RendererSceneRenderImplementation;

void RenderForwardClustered::_free_shadow_layers() {
	for (StaticShadowLayer &layer : static_shadow_layers) {
		if (layer.atlas_fb.is_null()) {
			continue;
		}
		if (layer.depth.is_valid()) {
			RD::get_singleton()->free_rid(layer.depth);
		}
		layer = {};
	}
	shadow_layers_last_frame = 0;
	shadow_casters.reset();
	shadow_static_draws.reset();
	shadow_dynamic_draws.reset();
}

bool RenderForwardClustered::StaticShadowLayer::within_half_texel(const Transform3D &p_transform, const Projection &p_projection, const Size2i &p_size) const {
	// Map the cached clip cube into the new orthographic view. The sum of the absolute
	// coefficients bounds the displacement along each axis for every point in the cube.
	const Projection change = p_projection * Projection(p_transform.inverse() * transform) * projection.inverse();
	const real_t half_texel = 1.0 / MAX(Math::abs(projection[0][0]) * p_size.width, Math::abs(projection[1][1]) * p_size.height);
	const Vector3 limit(1.0 / p_size.width, 1.0 / p_size.height, Math::abs(projection[2][2]) * half_texel);
	for (int axis = 0; axis < 3; axis++) {
		real_t displacement = 0;
		for (int col = 0; col < 4; col++) {
			displacement += Math::abs(change[col][axis] - (col == axis ? 1.0 : 0.0));
		}
		if (displacement > limit[axis]) {
			return false;
		}
	}
	return true;
}

bool RenderForwardClustered::_render_shadow_layer(const SceneState::ShadowPass &p_pass, RenderListParameters &p_params) {
	GodotProfileZone("Forward+ directional shadow layer");
	shadow_layers_last_frame = RSG::rasterizer->get_frame_number();
	StaticShadowLayer &layer = static_shadow_layers[p_pass.static_layer];
	RendererRD::MeshStorage *meshes = RendererRD::MeshStorage::get_singleton();
	shadow_casters.clear();
	shadow_static_draws.clear();
	shadow_dynamic_draws.clear();

	// Consecutive projection changes cannot reuse any depth. Stop collecting
	// casters until the view settles, then require two matching caster sets.
	if (!layer.same_view && !layer.valid) {
		layer.casters.clear();
		if (trace_shadow_layers) {
			layer.frames++;
		}
		return false;
	}

	// Keep an entire instanced draw together. Its push constant indexes the original instance buffer.
	const uint64_t frame = shadow_layers_last_frame;
	for (int first = 0; first < p_params.element_count;) {
		const int end = first + p_params.element_info[first].repeat;
		const uint32_t before = shadow_casters.size();
		bool fixed = true;
		for (int i = first; i < end; i++) {
			const GeometryInstanceSurfaceDataCache *surface = p_params.elements[i];
			const GeometryInstanceForwardClustered *owner = surface->owner;
			const bool far = p_pass.far_shadow_pass && (surface->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SHARED_SHADOW_MATERIAL_FAR);
			if ((!far && !(surface->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SHARED_SHADOW_MATERIAL)) ||
					owner->data->base_type != RSE::INSTANCE_MESH || owner->mesh_instance.is_valid() || owner->data->skeleton.is_valid() ||
					owner->instance_count != 1 || owner->prev_transform_change_frame + 8 >= frame) {
				fixed = false;
				break;
			}
			StaticShadowCaster caster;
			caster.surface = reinterpret_cast<uintptr_t>(surface);
			// set_transform() updates this stamp on the first write in every
			// frame. The eight-frame delay above excludes all current writers.
			caster.transform_frame = owner->prev_transform_change_frame;
			caster.vertices = meshes->mesh_surface_get_geometry_revision(far ? surface->surface_shadow_far : surface->surface_shadow, caster.geometry_revision);
			caster.lod_cull = p_params.element_info[i].lod_index | (uint32_t(owner->mirror) << 8) |
					(uint32_t(bool(surface->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS)) << 9);
			shadow_casters.push_back(caster);
		}
		if (fixed) {
			shadow_static_draws.push_back(first);
		} else {
			shadow_casters.resize(before);
			shadow_dynamic_draws.push_back(first);
		}
		first = end;
	}

	// The render list is already sorted by draw key. Compare in that order first.
	// Parallel culling can still reorder equal keys, so check the full set on a mismatch.
	bool unchanged = layer.same_view && layer.casters.span() == shadow_casters.span();
	if (!unchanged && layer.same_view && layer.casters.size() == shadow_casters.size()) {
		GodotProfileZone("Forward+ reorder shadow casters");
		if (!layer.casters_sorted) {
			layer.casters.sort();
			layer.casters_sorted = true;
		}
		shadow_casters.sort();
		unchanged = layer.casters.span() == shadow_casters.span();
	}
	if (trace_shadow_layers) {
		layer.frames++;
		layer.unchanged += layer.same_view;
		layer.hits += unchanged && layer.valid;
		if ((layer.frames % 120) == 0) {
			print_line(vformat("SHADOW_LAYER split=%d frames=%d same_view=%d hits=%d static=%d dynamic=%d", int(p_pass.static_layer), layer.frames, layer.unchanged, layer.hits, shadow_static_draws.size(), shadow_dynamic_draws.size()));
		}
	}
	// Seed a layer only after two identical sets. Keep the single draw list during movement.
	if (!unchanged || shadow_static_draws.is_empty()) {
		SWAP(layer.casters, shadow_casters);
		layer.casters_sorted = false;
		layer.valid = false;
		return false;
	}

	RD *rd = RD::get_singleton();
	const RID atlas = RendererRD::LightStorage::get_singleton()->directional_shadow_get_texture();
	const Size2i size = p_pass.rect.size;
	RenderListParameters subset = p_params;
	if (!layer.valid) {
		if (layer.depth.is_null()) {
			RD::TextureFormat format = rd->texture_get_format(atlas);
			format.width = size.width;
			format.height = size.height;
			format.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
			layer.depth = rd->texture_create(format, RD::TextureView());
			ERR_FAIL_COND_V(layer.depth.is_null(), false);
		}
		subset.element_order = shadow_static_draws.ptr();
		subset.element_count = shadow_static_draws.size();
		const RID fb = FramebufferCacheRD::get_singleton()->get_cache(layer.depth);
		_render_list_with_draw_list(&subset, fb, RD::DRAW_CLEAR_DEPTH, Vector<Color>(), 0.0f);
		layer.valid = true;
	}
	const Vector3 dst(p_pass.rect.position.x, p_pass.rect.position.y, 0);
	if (rd->texture_copy(layer.depth, atlas, Vector3(), dst, Vector3(size.width, size.height, 1), 0, 0, 0, 0) != OK) {
		layer.valid = false;
		return false;
	}
	if (!shadow_dynamic_draws.is_empty()) {
		subset.element_order = shadow_dynamic_draws.ptr();
		subset.element_count = shadow_dynamic_draws.size();
		_render_list_with_draw_list(&subset, p_pass.framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0, p_pass.rect);
	}
	return true;
}
