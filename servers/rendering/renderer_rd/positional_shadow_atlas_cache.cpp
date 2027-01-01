/**************************************************************************/
/*  positional_shadow_atlas_cache.cpp                                     */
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

#include "positional_shadow_atlas_cache.h"

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/string/print_string.h"
#include "core/templates/sort_array.h"

#include <cstring>

using namespace RendererRD;

namespace PositionalShadowAtlasCacheInternal {

bool _parse_env_bool(const char *p_env_name, bool p_default) {
	OS *os = OS::get_singleton();
	if (os == nullptr || !os->has_environment(p_env_name)) {
		return p_default;
	}
	const String val = os->get_environment(p_env_name).strip_edges().to_lower();
	return val == "1" || val == "true" || val == "yes" || val == "on";
}

uint32_t _parse_env_uint(const char *p_env_name, uint32_t p_default) {
	OS *os = OS::get_singleton();
	if (os == nullptr || !os->has_environment(p_env_name)) {
		return p_default;
	}
	const String val = os->get_environment(p_env_name).strip_edges();
	if (val.is_valid_int()) {
		const int64_t parsed = val.to_int();
		return parsed >= 0 ? uint32_t(parsed) : p_default;
	}
	return p_default;
}

float _parse_env_float(const char *p_env_name, float p_default) {
	OS *os = OS::get_singleton();
	if (os == nullptr || !os->has_environment(p_env_name)) {
		return p_default;
	}
	const String val = os->get_environment(p_env_name).strip_edges();
	if (val.is_valid_float()) {
		return float(val.to_float());
	}
	return p_default;
}

bool _transform_exact_equal(const Transform3D &p_a, const Transform3D &p_b) {
	for (int r = 0; r < 3; r++) {
		if (p_a.basis.rows[r].x != p_b.basis.rows[r].x ||
				p_a.basis.rows[r].y != p_b.basis.rows[r].y ||
				p_a.basis.rows[r].z != p_b.basis.rows[r].z) {
			return false;
		}
	}
	return p_a.origin.x == p_b.origin.x &&
			p_a.origin.y == p_b.origin.y &&
			p_a.origin.z == p_b.origin.z;
}

bool _projection_exact_equal(const Projection &p_a, const Projection &p_b) {
	for (int c = 0; c < 4; c++) {
		if (p_a.columns[c].x != p_b.columns[c].x ||
				p_a.columns[c].y != p_b.columns[c].y ||
				p_a.columns[c].z != p_b.columns[c].z ||
				p_a.columns[c].w != p_b.columns[c].w) {
			return false;
		}
	}
	return true;
}

uint32_t _depth_format_bytes_per_pixel(RD::DataFormat p_format) {
	switch (p_format) {
		case RD::DATA_FORMAT_D16_UNORM:
			return 2u;
		case RD::DATA_FORMAT_D32_SFLOAT:
		case RD::DATA_FORMAT_X8_D24_UNORM_PACK32:
		case RD::DATA_FORMAT_D24_UNORM_S8_UINT:
			return 4u;
		case RD::DATA_FORMAT_D32_SFLOAT_S8_UINT:
			return 8u;
		default:
			return 4u;
	}
}

constexpr uint32_t SHADOW_SLICE_USAGE_BITS =
		RD::TEXTURE_USAGE_SAMPLING_BIT |
		RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
		RD::TEXTURE_USAGE_CAN_COPY_TO_BIT |
		RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;

bool _slice_key_less(const PositionalShadowAtlasCache::SliceKey &p_a, const PositionalShadowAtlasCache::SliceKey &p_b) {
	if (p_a.atlas_id != p_b.atlas_id) {
		return p_a.atlas_id < p_b.atlas_id;
	}
	if (p_a.quadrant != p_b.quadrant) {
		return p_a.quadrant < p_b.quadrant;
	}
	if (p_a.slot != p_b.slot) {
		return p_a.slot < p_b.slot;
	}
	if (p_a.pass != p_b.pass) {
		return p_a.pass < p_b.pass;
	}
	return p_a.is_cubemap < p_b.is_cubemap;
}

bool _draw_batches_are_normalized(const LocalVector<PositionalShadowAtlasCache::DrawBatch> &p_batches) {
	for (uint32_t i = 0; i < p_batches.size(); i++) {
		if (p_batches[i].count == 0) {
			return false;
		}
		if (i > 0 && !(p_batches[i - 1].key < p_batches[i].key)) {
			return false;
		}
	}
	return true;
}

uint32_t _compute_saved_draw_calls_normalized(
		const LocalVector<PositionalShadowAtlasCache::DrawBatch> &p_static_batches,
		const LocalVector<PositionalShadowAtlasCache::DrawBatch> &p_dynamic_batches,
		uint32_t p_max_repeats) {
	const uint32_t max_repeats = MAX(1u, p_max_repeats);
	uint32_t saved = 0;
	uint32_t d_idx = 0;
	for (uint32_t s_idx = 0; s_idx < p_static_batches.size(); s_idx++) {
		const PositionalShadowAtlasCache::DrawBatch &sb = p_static_batches[s_idx];
		if (sb.count == 0) {
			continue;
		}
		while (d_idx < p_dynamic_batches.size() && p_dynamic_batches[d_idx].key < sb.key) {
			d_idx++;
		}
		uint32_t dyn_count = 0;
		if (d_idx < p_dynamic_batches.size() && p_dynamic_batches[d_idx].key == sb.key) {
			dyn_count = p_dynamic_batches[d_idx].count;
		}
		const uint64_t full_total = uint64_t(sb.count) + uint64_t(dyn_count);
		const uint64_t full_draws = (full_total + max_repeats - 1u) / max_repeats;
		const uint64_t dyn_draws = dyn_count > 0 ? (uint64_t(dyn_count) + max_repeats - 1u) / max_repeats : 0u;
		if (full_draws > dyn_draws) {
			saved += uint32_t(full_draws - dyn_draws);
		}
	}
	return saved;
}

} // namespace PositionalShadowAtlasCacheInternal

using namespace PositionalShadowAtlasCacheInternal;

bool PositionalShadowAtlasCache::SliceDescriptor::matches_slot(const SliceDescriptor &p_other) const {
	return key == p_other.key &&
			slot_epoch == p_other.slot_epoch &&
			depth_format == p_other.depth_format &&
			slice_size == p_other.slice_size &&
			atlas_rect == p_other.atlas_rect;
}

bool PositionalShadowAtlasCache::SliceDescriptor::matches_light(const SliceDescriptor &p_other) const {
	return light_instance_id == p_other.light_instance_id &&
			light_version == p_other.light_version &&
			light_type == p_other.light_type &&
			pass_mode == p_other.pass_mode &&
			dp_flip == p_other.dp_flip &&
			flip_y == p_other.flip_y &&
			reverse_cull == p_other.reverse_cull &&
			use_pancake == p_other.use_pancake &&
			zfar == p_other.zfar &&
			_transform_exact_equal(light_transform, p_other.light_transform) &&
			_projection_exact_equal(light_projection, p_other.light_projection);
}

bool PositionalShadowAtlasCache::SliceDescriptor::matches_exact(const SliceDescriptor &p_other) const {
	return matches_slot(p_other) && matches_light(p_other);
}

bool PositionalShadowAtlasCache::SliceEntry::matches_casters_ordered(const LocalVector<StaticCasterRecord> &p_current) const {
	return casters.size() == p_current.size() &&
			(casters.is_empty() || memcmp(casters.ptr(), p_current.ptr(), casters.size() * sizeof(StaticCasterRecord)) == 0);
}

PositionalShadowAtlasCache::Config PositionalShadowAtlasCache::load_config_from_project_settings() {
	Config cfg;

	if (ProjectSettings::get_singleton() != nullptr) {
		cfg.enabled = GLOBAL_DEF_RST("rendering/lights_and_shadows/positional_shadow/static_cache_enabled", false);
		cfg.rebuild_budget_slices = uint32_t(MAX(0, int(GLOBAL_DEF(PropertyInfo(Variant::INT, "rendering/lights_and_shadows/positional_shadow/static_cache_rebuild_budget_slices", PROPERTY_HINT_RANGE, "0,64,1"), 4))));
		cfg.rebuild_budget_msec = MAX(0.0f, float(GLOBAL_DEF(PropertyInfo(Variant::FLOAT, "rendering/lights_and_shadows/positional_shadow/static_cache_rebuild_budget_msec", PROPERTY_HINT_RANGE, "0.0,16.0,0.1"), 1.0f)));
		cfg.hysteresis_margin = CLAMP(float(GLOBAL_DEF(PropertyInfo(Variant::FLOAT, "rendering/lights_and_shadows/positional_shadow/static_cache_hysteresis_margin", PROPERTY_HINT_RANGE, "0.0,0.5,0.01"), 0.15f)), 0.0f, 0.5f);
		cfg.hysteresis_msec = uint64_t(MAX(0, int(GLOBAL_DEF(PropertyInfo(Variant::INT, "rendering/lights_and_shadows/positional_shadow/static_cache_hysteresis_msec", PROPERTY_HINT_RANGE, "0,10000,50"), 1500))));
		const uint64_t max_mb = uint64_t(MAX(0, int(GLOBAL_DEF(PropertyInfo(Variant::INT, "rendering/lights_and_shadows/positional_shadow/static_cache_max_vram_mb", PROPERTY_HINT_RANGE, "0,512,4"), 64))));
		cfg.max_vram_bytes = max_mb * 1024ULL * 1024ULL;
		cfg.trace = GLOBAL_DEF("rendering/lights_and_shadows/positional_shadow/static_cache_trace", false);
	}

	cfg.enabled = _parse_env_bool("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE", cfg.enabled);
	cfg.rebuild_budget_slices = _parse_env_uint("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_BUDGET_SLICES", cfg.rebuild_budget_slices);
	cfg.rebuild_budget_msec = MAX(0.0f, _parse_env_float("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_BUDGET_MSEC", cfg.rebuild_budget_msec));
	cfg.hysteresis_margin = CLAMP(_parse_env_float("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_HYSTERESIS_MARGIN", cfg.hysteresis_margin), 0.0f, 0.5f);
	cfg.hysteresis_msec = uint64_t(_parse_env_uint("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_HYSTERESIS_MSEC", uint32_t(cfg.hysteresis_msec)));
	const uint32_t env_vram_mb = _parse_env_uint("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_MAX_VRAM_MB", uint32_t(cfg.max_vram_bytes / (1024ULL * 1024ULL)));
	cfg.max_vram_bytes = uint64_t(env_vram_mb) * 1024ULL * 1024ULL;
	cfg.settle_frames = _parse_env_uint("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_SETTLE_FRAMES", cfg.settle_frames);
	cfg.trace = _parse_env_bool("HAKUREI_RENDER_TRACE_POSITIONAL_SHADOW_CACHE", cfg.trace);
	cfg.trace_interval_frames = MAX(1u, _parse_env_uint("HAKUREI_RENDER_TRACE_POSITIONAL_SHADOW_CACHE_INTERVAL", cfg.trace_interval_frames));

	return cfg;
}

bool PositionalShadowAtlasCache::should_reallocate_slot(const Config &p_config, const HysteresisQuery &p_query) {
	if (p_query.current_subdivision == 0 || p_query.candidate_subdivision == 0 ||
			p_query.current_subdivision == p_query.candidate_subdivision) {
		return false;
	}

	if (!p_config.enabled || !p_query.renderer_supports_cache) {
		return p_query.elapsed_msec > p_query.default_tolerance_msec;
	}

	const uint64_t min_hold_msec = MAX(p_query.default_tolerance_msec, p_config.hysteresis_msec);
	if (p_query.elapsed_msec <= min_hold_msec) {
		return false;
	}

	const float current_fit = float(p_query.quad_size) / float(p_query.current_subdivision);
	const float candidate_fit = float(p_query.quad_size) / float(p_query.candidate_subdivision);
	const float raw_desired = float(p_query.quad_size) * MAX(0.0f, p_query.coverage);
	const float margin = CLAMP(p_config.hysteresis_margin, 0.0f, 0.5f);

	if (candidate_fit > current_fit) {
		// Upgrading to a larger slot: require coverage to exceed the current slot size by the margin.
		return raw_desired > current_fit * (1.0f + margin);
	}
	// Downgrading to a smaller slot: require coverage to drop below the candidate slot size by the margin.
	return raw_desired < candidate_fit * (1.0f - margin);
}

uint64_t PositionalShadowAtlasCache::estimate_texture_bytes(const Size2i &p_size, RD::DataFormat p_format) {
	if (p_size.width <= 0 || p_size.height <= 0) {
		return 0;
	}
	return uint64_t(p_size.width) * uint64_t(p_size.height) * uint64_t(_depth_format_bytes_per_pixel(p_format));
}

void PositionalShadowAtlasCache::normalize_draw_batches(LocalVector<DrawBatch> &r_batches) {
	if (r_batches.is_empty()) {
		return;
	}
	if (r_batches.size() > 1) {
		SortArray<DrawBatch> sorter;
		sorter.sort(r_batches.ptr(), r_batches.size());
	}
	uint32_t write_idx = 0;
	for (uint32_t i = 0; i < r_batches.size(); i++) {
		if (r_batches[i].count == 0) {
			continue;
		}
		if (write_idx > 0 && r_batches[write_idx - 1].key == r_batches[i].key) {
			r_batches[write_idx - 1].count += r_batches[i].count;
		} else {
			r_batches[write_idx++] = r_batches[i];
		}
	}
	r_batches.resize(write_idx);
}

uint32_t PositionalShadowAtlasCache::compute_saved_draw_calls(const LocalVector<DrawBatch> &p_static_batches, const LocalVector<DrawBatch> &p_dynamic_batches, uint32_t p_max_repeats) {
	if (p_static_batches.is_empty()) {
		return 0;
	}
	const bool static_ok = _draw_batches_are_normalized(p_static_batches);
	const bool dyn_ok = _draw_batches_are_normalized(p_dynamic_batches);
	if (static_ok && dyn_ok) {
		return _compute_saved_draw_calls_normalized(p_static_batches, p_dynamic_batches, p_max_repeats);
	}
	LocalVector<DrawBatch> static_copy;
	const LocalVector<DrawBatch> *static_ptr = &p_static_batches;
	if (!static_ok) {
		static_copy = p_static_batches;
		normalize_draw_batches(static_copy);
		static_ptr = &static_copy;
	}
	LocalVector<DrawBatch> dyn_copy;
	const LocalVector<DrawBatch> *dyn_ptr = &p_dynamic_batches;
	if (!dyn_ok) {
		dyn_copy = p_dynamic_batches;
		normalize_draw_batches(dyn_copy);
		dyn_ptr = &dyn_copy;
	}
	return _compute_saved_draw_calls_normalized(*static_ptr, *dyn_ptr, p_max_repeats);
}

void PositionalShadowAtlasCache::_load_env_overrides() {
	env_overrides = {};
	env_overrides.initialized = true;
	OS *os = OS::get_singleton();
	if (os == nullptr) {
		return;
	}
	if (os->has_environment("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE")) {
		env_overrides.has_enabled = true;
		env_overrides.enabled = _parse_env_bool("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE", false);
	}
	if (os->has_environment("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_BUDGET_SLICES")) {
		env_overrides.has_rebuild_budget_slices = true;
		env_overrides.rebuild_budget_slices = _parse_env_uint("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_BUDGET_SLICES", config.rebuild_budget_slices);
	}
	if (os->has_environment("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_BUDGET_MSEC")) {
		env_overrides.has_rebuild_budget_msec = true;
		env_overrides.rebuild_budget_msec = MAX(0.0f, _parse_env_float("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_BUDGET_MSEC", config.rebuild_budget_msec));
	}
	if (os->has_environment("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_HYSTERESIS_MARGIN")) {
		env_overrides.has_hysteresis_margin = true;
		env_overrides.hysteresis_margin = CLAMP(_parse_env_float("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_HYSTERESIS_MARGIN", config.hysteresis_margin), 0.0f, 0.5f);
	}
	if (os->has_environment("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_HYSTERESIS_MSEC")) {
		env_overrides.has_hysteresis_msec = true;
		env_overrides.hysteresis_msec = uint64_t(_parse_env_uint("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_HYSTERESIS_MSEC", uint32_t(config.hysteresis_msec)));
	}
	if (os->has_environment("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_MAX_VRAM_MB")) {
		env_overrides.has_max_vram_bytes = true;
		const uint32_t env_vram_mb = _parse_env_uint("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_MAX_VRAM_MB", uint32_t(config.max_vram_bytes / (1024ULL * 1024ULL)));
		env_overrides.max_vram_bytes = uint64_t(env_vram_mb) * 1024ULL * 1024ULL;
	}
	if (os->has_environment("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_SETTLE_FRAMES")) {
		env_overrides.has_settle_frames = true;
		env_overrides.settle_frames = _parse_env_uint("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE_SETTLE_FRAMES", config.settle_frames);
	}
	if (os->has_environment("HAKUREI_RENDER_TRACE_POSITIONAL_SHADOW_CACHE")) {
		env_overrides.has_trace = true;
		env_overrides.trace = _parse_env_bool("HAKUREI_RENDER_TRACE_POSITIONAL_SHADOW_CACHE", false);
	}
	if (os->has_environment("HAKUREI_RENDER_TRACE_POSITIONAL_SHADOW_CACHE_INTERVAL")) {
		env_overrides.has_trace_interval_frames = true;
		env_overrides.trace_interval_frames = MAX(1u, _parse_env_uint("HAKUREI_RENDER_TRACE_POSITIONAL_SHADOW_CACHE_INTERVAL", config.trace_interval_frames));
	}
}

void PositionalShadowAtlasCache::init_from_project_settings() {
	_load_env_overrides();
	set_config(load_config_from_project_settings());
	if (ProjectSettings *ps = ProjectSettings::get_singleton()) {
		synced_project_settings_version = ps->get_version();
	}
}

void PositionalShadowAtlasCache::reload_env_overrides() {
	_load_env_overrides();
	synced_project_settings_version = 0;
}

PositionalShadowAtlasCache::~PositionalShadowAtlasCache() {
	clear();
}

void PositionalShadowAtlasCache::set_config(const Config &p_config) {
	const bool was_enabled = config.enabled;
	config = p_config;
	if (was_enabled && !config.enabled) {
		clear();
	} else if (config.enabled && config.max_vram_bytes > 0 && vram_bytes > config.max_vram_bytes) {
		_enforce_vram_budget(last_planned_frame != UINT64_MAX ? current_frame : UINT64_MAX);
	}
}

RID PositionalShadowAtlasCache::_create_texture(const Size2i &p_size, RD::DataFormat p_format, bool p_is_cubemap_slice) {
	if (texture_ops.create != nullptr) {
		return texture_ops.create(texture_ops.userdata, p_size, p_format, p_is_cubemap_slice);
	}
	RD *rd = RD::get_singleton();
	ERR_FAIL_NULL_V(rd, RID());
	RD::TextureFormat tf;
	tf.format = p_format;
	tf.width = uint32_t(p_size.width);
	tf.height = uint32_t(p_size.height);
	tf.texture_type = RD::TEXTURE_TYPE_2D;
	tf.usage_bits = SHADOW_SLICE_USAGE_BITS;
	return rd->texture_create(tf, RD::TextureView());
}

void PositionalShadowAtlasCache::_free_texture(RID p_texture) {
	if (p_texture.is_null()) {
		return;
	}
	if (texture_ops.free != nullptr) {
		texture_ops.free(texture_ops.userdata, p_texture);
		return;
	}
	RD *rd = RD::get_singleton();
	if (rd != nullptr) {
		rd->free_rid(p_texture);
	}
}

void PositionalShadowAtlasCache::_release_entry_texture(SliceEntry &p_entry) {
	if (p_entry.depth_texture.is_valid()) {
		_free_texture(p_entry.depth_texture);
		p_entry.depth_texture = RID();
		if (vram_bytes >= p_entry.tex_bytes) {
			vram_bytes -= p_entry.tex_bytes;
		} else {
			vram_bytes = 0;
		}
		if (active_slices > 0) {
			active_slices--;
		}
	}
	p_entry.tex_size = Size2i();
	p_entry.tex_format = RD::DATA_FORMAT_MAX;
	p_entry.tex_bytes = 0;
	p_entry.valid = false;
	p_entry.casters.clear();
	p_entry.static_draw_batches.clear();
	p_entry.casters_sorted = false;
	p_entry.pending_deferred_frames = 0;
	p_entry.pending_rebuild = false;
	total_stats.active_slices = active_slices;
	total_stats.vram_bytes = vram_bytes;
	frame_stats.active_slices = active_slices;
	frame_stats.vram_bytes = vram_bytes;
}

void PositionalShadowAtlasCache::_enforce_vram_budget(uint64_t p_protected_frame) {
	if (config.max_vram_bytes == 0 || vram_bytes <= config.max_vram_bytes) {
		return;
	}
	while (vram_bytes > config.max_vram_bytes) {
		bool found_victim = false;
		SliceKey victim_key;
		uint64_t oldest_frame = UINT64_MAX;
		for (const KeyValue<SliceKey, SliceEntry> &E : slices) {
			if (E.value.depth_texture.is_null()) {
				continue;
			}
			// Never free a texture already scheduled for copy/draw in the protected frame.
			if (p_protected_frame != UINT64_MAX && E.value.last_used_frame == p_protected_frame) {
				continue;
			}
			if (!found_victim || E.value.last_used_frame < oldest_frame || (E.value.last_used_frame == oldest_frame && _slice_key_less(E.key, victim_key))) {
				found_victim = true;
				victim_key = E.key;
				oldest_frame = E.value.last_used_frame;
			}
		}
		if (!found_victim) {
			break;
		}
		SliceEntry *victim = slices.getptr(victim_key);
		if (victim != nullptr) {
			_release_entry_texture(*victim);
			slices.erase(victim_key);
			total_stats.evictions_vram++;
			frame_stats.evictions_vram++;
		}
	}
}

bool PositionalShadowAtlasCache::_evict_for_budget(uint64_t p_needed_bytes, const SliceKey &p_protected_key) {
	if (config.max_vram_bytes == 0) {
		return true;
	}
	if (p_needed_bytes > config.max_vram_bytes) {
		return false;
	}
	while (vram_bytes + p_needed_bytes > config.max_vram_bytes) {
		bool found_victim = false;
		SliceKey victim_key;
		uint64_t oldest_frame = UINT64_MAX;
		for (const KeyValue<SliceKey, SliceEntry> &E : slices) {
			if (E.key == p_protected_key || E.value.depth_texture.is_null()) {
				continue;
			}
			// Never free a texture already scheduled for copy/draw in the current frame.
			if (E.value.last_used_frame == current_frame) {
				continue;
			}
			if (!found_victim || E.value.last_used_frame < oldest_frame || (E.value.last_used_frame == oldest_frame && _slice_key_less(E.key, victim_key))) {
				found_victim = true;
				victim_key = E.key;
				oldest_frame = E.value.last_used_frame;
			}
		}
		if (!found_victim) {
			return false;
		}
		SliceEntry *victim = slices.getptr(victim_key);
		if (victim != nullptr) {
			_release_entry_texture(*victim);
			slices.erase(victim_key);
			total_stats.evictions_vram++;
			frame_stats.evictions_vram++;
		}
	}
	return true;
}

bool PositionalShadowAtlasCache::_ensure_entry_texture(SliceEntry &p_entry, const SliceDescriptor &p_desc) {
	const RD::DataFormat format = RD::DataFormat(p_desc.depth_format);
	if (p_entry.depth_texture.is_valid() && p_entry.tex_size == p_desc.slice_size && p_entry.tex_format == format) {
		return true;
	}
	if (p_entry.depth_texture.is_valid()) {
		_release_entry_texture(p_entry);
	}
	const uint64_t needed_bytes = estimate_texture_bytes(p_desc.slice_size, format);
	if (needed_bytes == 0) {
		return false;
	}
	if (!_evict_for_budget(needed_bytes, p_desc.key)) {
		return false;
	}
	const RID tex = _create_texture(p_desc.slice_size, format, p_desc.key.is_cubemap != 0);
	if (tex.is_null()) {
		return false;
	}
	p_entry.depth_texture = tex;
	p_entry.tex_size = p_desc.slice_size;
	p_entry.tex_format = format;
	p_entry.tex_bytes = needed_bytes;
	vram_bytes += needed_bytes;
	active_slices++;
	total_stats.active_slices = active_slices;
	total_stats.vram_bytes = vram_bytes;
	total_stats.peak_active_slices = MAX(total_stats.peak_active_slices, active_slices);
	total_stats.peak_vram_bytes = MAX(total_stats.peak_vram_bytes, vram_bytes);
	frame_stats.active_slices = active_slices;
	frame_stats.vram_bytes = vram_bytes;
	frame_stats.peak_active_slices = MAX(frame_stats.peak_active_slices, active_slices);
	frame_stats.peak_vram_bytes = MAX(frame_stats.peak_vram_bytes, vram_bytes);
	return true;
}

void PositionalShadowAtlasCache::begin_frame(uint64_t p_frame) {
	if (p_frame == last_planned_frame) {
		return;
	}
	last_planned_frame = p_frame;
	current_frame = p_frame;
	frame_rebuilds_used = 0;
	frame_rebuild_usec = 0;
	frame_stats = {};
	frame_stats.active_slices = active_slices;
	frame_stats.vram_bytes = vram_bytes;
	total_stats.frames_evaluated++;
	frame_stats.frames_evaluated = 1;
	// Safely enforce any lowered VRAM cap before any slice is bound for p_frame.
	_enforce_vram_budget(p_frame);
}

bool PositionalShadowAtlasCache::is_within_time_budget() const {
	if (config.rebuild_budget_msec <= 0.0f) {
		return true;
	}
	const uint64_t budget_usec = uint64_t(config.rebuild_budget_msec * 1000.0);
	return frame_rebuild_usec < budget_usec;
}

void PositionalShadowAtlasCache::record_rebuild_time_usec(uint64_t p_elapsed_usec) {
	frame_rebuild_usec += p_elapsed_usec;
}

void PositionalShadowAtlasCache::commit_rebuild(const SliceKey &p_key) {
	SliceEntry *entry = slices.getptr(p_key);
	if (entry == nullptr) {
		return;
	}
	entry->pending_rebuild = false;
	entry->pending_deferred_frames = 0;
	entry->deferred_frames = 0;
}

void PositionalShadowAtlasCache::downgrade_rebuild_to_fallback(const SliceKey &p_key) {
	SliceEntry *entry = slices.getptr(p_key);
	if (entry != nullptr) {
		entry->valid = false;
		entry->casters.clear();
		entry->static_draw_batches.clear();
		entry->casters_sorted = false;
		if (entry->pending_rebuild) {
			entry->deferred_frames = entry->pending_deferred_frames + 1;
			entry->pending_deferred_frames = 0;
			entry->pending_rebuild = false;
		} else {
			entry->deferred_frames++;
		}
		entry->last_used_frame = current_frame;
	}
	if (frame_rebuilds_used > 0) {
		frame_rebuilds_used--;
	}
	if (total_stats.static_rebuilds > 0) {
		total_stats.static_rebuilds--;
	}
	if (frame_stats.static_rebuilds > 0) {
		frame_stats.static_rebuilds--;
	}
	total_stats.budget_fallbacks++;
	frame_stats.budget_fallbacks++;
}

void PositionalShadowAtlasCache::sync_runtime_settings() {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps == nullptr) {
		return;
	}
	if (!env_overrides.initialized) {
		_load_env_overrides();
	}
	const uint32_t ps_version = ps->get_version();
	if (synced_project_settings_version == ps_version) {
		return;
	}
	synced_project_settings_version = ps_version;
	runtime_settings_refresh_count++;

	Config updated = config;
	if (env_overrides.has_enabled) {
		updated.enabled = env_overrides.enabled;
	} else if (ps->has_setting("rendering/lights_and_shadows/positional_shadow/static_cache_enabled")) {
		updated.enabled = bool(ps->get_setting_with_override("rendering/lights_and_shadows/positional_shadow/static_cache_enabled"));
	}

	if (env_overrides.has_trace) {
		updated.trace = env_overrides.trace;
	} else if (ps->has_setting("rendering/lights_and_shadows/positional_shadow/static_cache_trace")) {
		updated.trace = bool(ps->get_setting_with_override("rendering/lights_and_shadows/positional_shadow/static_cache_trace"));
	}

	if (env_overrides.has_trace_interval_frames) {
		updated.trace_interval_frames = env_overrides.trace_interval_frames;
	}
	if (env_overrides.has_settle_frames) {
		updated.settle_frames = env_overrides.settle_frames;
	}

	if (updated.enabled) {
		if (env_overrides.has_rebuild_budget_slices) {
			updated.rebuild_budget_slices = env_overrides.rebuild_budget_slices;
		} else if (ps->has_setting("rendering/lights_and_shadows/positional_shadow/static_cache_rebuild_budget_slices")) {
			updated.rebuild_budget_slices = uint32_t(MAX(0, int(ps->get_setting_with_override("rendering/lights_and_shadows/positional_shadow/static_cache_rebuild_budget_slices"))));
		}
		if (env_overrides.has_rebuild_budget_msec) {
			updated.rebuild_budget_msec = env_overrides.rebuild_budget_msec;
		} else if (ps->has_setting("rendering/lights_and_shadows/positional_shadow/static_cache_rebuild_budget_msec")) {
			updated.rebuild_budget_msec = MAX(0.0f, float(ps->get_setting_with_override("rendering/lights_and_shadows/positional_shadow/static_cache_rebuild_budget_msec")));
		}
		if (env_overrides.has_hysteresis_margin) {
			updated.hysteresis_margin = env_overrides.hysteresis_margin;
		} else if (ps->has_setting("rendering/lights_and_shadows/positional_shadow/static_cache_hysteresis_margin")) {
			updated.hysteresis_margin = CLAMP(float(ps->get_setting_with_override("rendering/lights_and_shadows/positional_shadow/static_cache_hysteresis_margin")), 0.0f, 0.5f);
		}
		if (env_overrides.has_hysteresis_msec) {
			updated.hysteresis_msec = env_overrides.hysteresis_msec;
		} else if (ps->has_setting("rendering/lights_and_shadows/positional_shadow/static_cache_hysteresis_msec")) {
			updated.hysteresis_msec = uint64_t(MAX(0, int(ps->get_setting_with_override("rendering/lights_and_shadows/positional_shadow/static_cache_hysteresis_msec"))));
		}
		if (env_overrides.has_max_vram_bytes) {
			updated.max_vram_bytes = env_overrides.max_vram_bytes;
		} else if (ps->has_setting("rendering/lights_and_shadows/positional_shadow/static_cache_max_vram_mb")) {
			const uint64_t max_mb = uint64_t(MAX(0, int(ps->get_setting_with_override("rendering/lights_and_shadows/positional_shadow/static_cache_max_vram_mb"))));
			updated.max_vram_bytes = max_mb * 1024ULL * 1024ULL;
		}
	}

	set_config(updated);
}

void PositionalShadowAtlasCache::plan_passes(uint64_t p_frame, LocalVector<PassPlanInput> &p_inputs, LocalVector<PassPlanDecision> &r_decisions) {
	r_decisions.resize(p_inputs.size());
	for (uint32_t i = 0; i < r_decisions.size(); i++) {
		r_decisions[i] = {};
	}

	if (!config.enabled) {
		if (!slices.is_empty()) {
			clear();
		}
		return;
	}

	begin_frame(p_frame);

	struct RebuildCandidate {
		uint32_t input_index = 0;
		bool starved = false;
		float priority = 0.0f;
		uint32_t deferred_frames = 0;

		bool operator<(const RebuildCandidate &p_other) const {
			if (starved != p_other.starved) {
				return starved && !p_other.starved;
			}
			if (priority != p_other.priority) {
				return priority > p_other.priority;
			}
			if (deferred_frames != p_other.deferred_frames) {
				return deferred_frames > p_other.deferred_frames;
			}
			return input_index < p_other.input_index;
		}
	};

	LocalVector<RebuildCandidate> rebuild_candidates;
	rebuild_candidates.reserve(p_inputs.size());

	for (uint32_t i = 0; i < p_inputs.size(); i++) {
		PassPlanInput &input = p_inputs[i];
		total_stats.passes_evaluated++;
		frame_stats.passes_evaluated++;

		if (input.static_casters.is_empty() || input.desc.slice_size.width <= 0 || input.desc.slice_size.height <= 0) {
			SliceEntry *existing = slices.getptr(input.desc.key);
			if (existing != nullptr && existing->valid) {
				total_stats.invalidations_caster_change++;
				frame_stats.invalidations_caster_change++;
				existing->valid = false;
				existing->casters.clear();
				existing->static_draw_batches.clear();
				existing->casters_sorted = false;
				existing->deferred_frames = 0;
				existing->pending_deferred_frames = 0;
				existing->pending_rebuild = false;
			}
			total_stats.full_redraws_no_static++;
			frame_stats.full_redraws_no_static++;
			r_decisions[i].action = SliceAction::FULL_REDRAW;
			continue;
		}

		SliceEntry *entry = slices.getptr(input.desc.key);
		if (entry != nullptr && entry->valid && entry->depth_texture.is_valid() && entry->desc.matches_exact(input.desc)) {
			bool casters_match = entry->matches_casters_ordered(input.static_casters);
			if (!casters_match && entry->casters.size() == input.static_casters.size()) {
				if (!entry->casters_sorted) {
					entry->casters.sort();
					entry->casters_sorted = true;
				}
				input.static_casters.sort();
				casters_match = entry->matches_casters_ordered(input.static_casters);
			}
			if (casters_match) {
				entry->last_used_frame = p_frame;
				entry->deferred_frames = 0;
				entry->pending_deferred_frames = 0;
				entry->pending_rebuild = false;

				r_decisions[i].action = SliceAction::USE_CACHED_STATIC;
				r_decisions[i].static_depth_texture = entry->depth_texture;
				r_decisions[i].slice_bytes = entry->tex_bytes;

				total_stats.static_cache_hits++;
				frame_stats.static_cache_hits++;
				if (input.dynamic_instance_count > 0) {
					total_stats.dynamic_only_redraws++;
					frame_stats.dynamic_only_redraws++;
				}
				if (!input.defer_hit_draw_accounting) {
					uint32_t draws_skipped = 0;
					if (!entry->static_draw_batches.is_empty()) {
						draws_skipped = compute_saved_draw_calls(entry->static_draw_batches, input.dynamic_draw_batches);
					} else {
						draws_skipped = input.static_draw_count > 0 ? input.static_draw_count : entry->cached_static_draw_count;
					}
					total_stats.static_draws_skipped += draws_skipped;
					frame_stats.static_draws_skipped += draws_skipped;
				}
				const uint32_t prims_skipped = input.static_primitive_count > 0 ? input.static_primitive_count : entry->cached_static_primitive_count;
				const uint32_t insts_skipped = input.static_instance_count > 0 ? input.static_instance_count : entry->cached_static_instance_count;
				total_stats.static_primitives_skipped += prims_skipped;
				frame_stats.static_primitives_skipped += prims_skipped;
				total_stats.static_instances_skipped += insts_skipped;
				frame_stats.static_instances_skipped += insts_skipped;
				continue;
			}
		}

		// Cache miss: record invalidation reason if a previously valid slice was displaced.
		if (entry != nullptr && entry->valid) {
			if (!entry->desc.matches_slot(input.desc)) {
				total_stats.invalidations_slot_change++;
				frame_stats.invalidations_slot_change++;
			} else if (!entry->desc.matches_light(input.desc)) {
				total_stats.invalidations_light_change++;
				frame_stats.invalidations_light_change++;
			} else {
				total_stats.invalidations_caster_change++;
				frame_stats.invalidations_caster_change++;
			}
		}

		const uint32_t deferred = entry != nullptr ? entry->deferred_frames : 0u;
		const float coverage = MAX(0.0f, input.screen_coverage);
		RebuildCandidate cand;
		cand.input_index = i;
		cand.deferred_frames = deferred;
		cand.starved = config.starvation_boost_frames > 0 && deferred >= config.starvation_boost_frames;
		cand.priority = (coverage + 0.001f) * (1.0f + 0.5f * float(deferred));
		rebuild_candidates.push_back(cand);
	}

	if (rebuild_candidates.size() > 1) {
		SortArray<RebuildCandidate> sorter;
		sorter.sort(rebuild_candidates.ptr(), rebuild_candidates.size());
	}

	uint32_t next_rebuild_rank = 0;
	for (const RebuildCandidate &cand : rebuild_candidates) {
		PassPlanInput &input = p_inputs[cand.input_index];
		SliceEntry &entry = slices[input.desc.key];

		const bool within_slice_budget = config.rebuild_budget_slices == 0 || frame_rebuilds_used < config.rebuild_budget_slices;
		const bool within_time_budget = is_within_time_budget();

		if (within_slice_budget && within_time_budget && _ensure_entry_texture(entry, input.desc)) {
			entry.desc = input.desc;
			SWAP(entry.casters, input.static_casters);
			entry.static_draw_batches.clear();
			if (!input.static_draw_batches.is_empty()) {
				SWAP(entry.static_draw_batches, input.static_draw_batches);
				normalize_draw_batches(entry.static_draw_batches);
				entry.cached_static_draw_count = compute_saved_draw_calls(entry.static_draw_batches, {});
			} else {
				entry.cached_static_draw_count = input.static_draw_count;
			}
			entry.cached_static_primitive_count = input.static_primitive_count;
			entry.cached_static_instance_count = input.static_instance_count;
			entry.casters_sorted = false;
			entry.valid = true;
			entry.last_used_frame = p_frame;
			entry.pending_deferred_frames = entry.deferred_frames;
			entry.deferred_frames = 0;
			entry.pending_rebuild = true;

			frame_rebuilds_used++;
			total_stats.static_rebuilds++;
			frame_stats.static_rebuilds++;

			r_decisions[cand.input_index].action = SliceAction::REBUILD_STATIC;
			r_decisions[cand.input_index].static_depth_texture = entry.depth_texture;
			r_decisions[cand.input_index].slice_bytes = entry.tex_bytes;
			r_decisions[cand.input_index].rebuild_priority_rank = next_rebuild_rank++;
		} else {
			// Over budget or unable to allocate: never reuse stale depth; fall back to full redraw.
			entry.valid = false;
			entry.casters.clear();
			entry.static_draw_batches.clear();
			entry.casters_sorted = false;
			entry.pending_deferred_frames = 0;
			entry.pending_rebuild = false;
			if (entry.depth_texture.is_valid() && (entry.tex_size != input.desc.slice_size || entry.tex_format != RD::DataFormat(input.desc.depth_format))) {
				_release_entry_texture(entry);
			}
			entry.deferred_frames++;
			entry.last_used_frame = p_frame;
			total_stats.budget_fallbacks++;
			frame_stats.budget_fallbacks++;
			r_decisions[cand.input_index].action = SliceAction::BUDGET_FALLBACK_FULL;
		}
	}

	total_stats.active_slices = active_slices;
	total_stats.vram_bytes = vram_bytes;
	frame_stats.active_slices = active_slices;
	frame_stats.vram_bytes = vram_bytes;
}

void PositionalShadowAtlasCache::set_slice_static_metrics(const SliceKey &p_key, uint32_t p_draws, uint32_t p_primitives, uint32_t p_instances) {
	SliceEntry *entry = slices.getptr(p_key);
	if (entry == nullptr || !entry->valid) {
		return;
	}
	entry->static_draw_batches.clear();
	entry->cached_static_draw_count = p_draws;
	entry->cached_static_primitive_count = p_primitives;
	entry->cached_static_instance_count = p_instances;
}

void PositionalShadowAtlasCache::set_slice_static_metrics(const SliceKey &p_key, const LocalVector<DrawBatch> &p_static_batches, uint32_t p_primitives, uint32_t p_instances) {
	SliceEntry *entry = slices.getptr(p_key);
	if (entry == nullptr || !entry->valid) {
		return;
	}
	entry->static_draw_batches = p_static_batches;
	normalize_draw_batches(entry->static_draw_batches);
	entry->cached_static_draw_count = compute_saved_draw_calls(entry->static_draw_batches, {});
	entry->cached_static_primitive_count = p_primitives;
	entry->cached_static_instance_count = p_instances;
}

uint32_t PositionalShadowAtlasCache::record_hit_dynamic_batches(const SliceKey &p_key, const LocalVector<DrawBatch> &p_dynamic_batches) {
	SliceEntry *entry = slices.getptr(p_key);
	if (entry == nullptr || !entry->valid) {
		return 0;
	}
	uint32_t saved = 0;
	if (!entry->static_draw_batches.is_empty()) {
		saved = compute_saved_draw_calls(entry->static_draw_batches, p_dynamic_batches);
	} else if (p_dynamic_batches.is_empty()) {
		saved = entry->cached_static_draw_count;
	}
	total_stats.static_draws_skipped += saved;
	frame_stats.static_draws_skipped += saved;
	return saved;
}

uint32_t PositionalShadowAtlasCache::get_slice_deferred_frames(const SliceKey &p_key) const {
	const SliceEntry *entry = slices.getptr(p_key);
	if (entry == nullptr) {
		return 0;
	}
	return entry->deferred_frames;
}

void PositionalShadowAtlasCache::invalidate_slice(const SliceKey &p_key) {
	SliceEntry *entry = slices.getptr(p_key);
	if (entry == nullptr) {
		return;
	}
	entry->valid = false;
	entry->casters.clear();
	entry->static_draw_batches.clear();
	entry->casters_sorted = false;
	entry->pending_deferred_frames = 0;
	entry->pending_rebuild = false;
}

void PositionalShadowAtlasCache::invalidate_slot(uint64_t p_atlas_id, uint8_t p_quadrant, uint32_t p_slot) {
	if (slices.is_empty()) {
		return;
	}
	LocalVector<SliceKey> to_erase;
	for (const KeyValue<SliceKey, SliceEntry> &E : slices) {
		if (E.key.atlas_id == p_atlas_id && E.key.quadrant == p_quadrant && E.key.slot == p_slot) {
			to_erase.push_back(E.key);
		}
	}
	for (const SliceKey &key : to_erase) {
		SliceEntry *entry = slices.getptr(key);
		if (entry != nullptr) {
			if (entry->valid) {
				total_stats.invalidations_slot_change++;
			}
			_release_entry_texture(*entry);
			slices.erase(key);
		}
	}
}

void PositionalShadowAtlasCache::invalidate_quadrant(uint64_t p_atlas_id, uint8_t p_quadrant) {
	if (slices.is_empty()) {
		return;
	}
	LocalVector<SliceKey> to_erase;
	for (const KeyValue<SliceKey, SliceEntry> &E : slices) {
		if (E.key.atlas_id == p_atlas_id && E.key.quadrant == p_quadrant) {
			to_erase.push_back(E.key);
		}
	}
	for (const SliceKey &key : to_erase) {
		SliceEntry *entry = slices.getptr(key);
		if (entry != nullptr) {
			if (entry->valid) {
				total_stats.invalidations_slot_change++;
			}
			_release_entry_texture(*entry);
			slices.erase(key);
		}
	}
}

void PositionalShadowAtlasCache::free_atlas(uint64_t p_atlas_id) {
	if (slices.is_empty()) {
		return;
	}
	LocalVector<SliceKey> to_erase;
	for (const KeyValue<SliceKey, SliceEntry> &E : slices) {
		if (E.key.atlas_id == p_atlas_id) {
			to_erase.push_back(E.key);
		}
	}
	for (const SliceKey &key : to_erase) {
		SliceEntry *entry = slices.getptr(key);
		if (entry != nullptr) {
			_release_entry_texture(*entry);
			slices.erase(key);
		}
	}
}

void PositionalShadowAtlasCache::evict_idle(uint64_t p_current_frame) {
	if (slices.is_empty()) {
		return;
	}
	if (config.idle_evict_frames > 0) {
		LocalVector<SliceKey> to_erase;
		for (const KeyValue<SliceKey, SliceEntry> &E : slices) {
			if (p_current_frame > E.value.last_used_frame && (p_current_frame - E.value.last_used_frame) > config.idle_evict_frames) {
				to_erase.push_back(E.key);
			}
		}
		for (const SliceKey &key : to_erase) {
			SliceEntry *entry = slices.getptr(key);
			if (entry != nullptr) {
				const bool had_texture = entry->depth_texture.is_valid();
				_release_entry_texture(*entry);
				slices.erase(key);
				if (had_texture) {
					total_stats.evictions_idle++;
					frame_stats.evictions_idle++;
				}
			}
		}
	}
	if (config.max_vram_bytes > 0 && vram_bytes > config.max_vram_bytes) {
		_enforce_vram_budget(p_current_frame);
	}
}

void PositionalShadowAtlasCache::clear() {
	for (KeyValue<SliceKey, SliceEntry> &E : slices) {
		_release_entry_texture(E.value);
	}
	slices.clear();
	vram_bytes = 0;
	active_slices = 0;
	total_stats.active_slices = 0;
	total_stats.vram_bytes = 0;
	frame_stats.active_slices = 0;
	frame_stats.vram_bytes = 0;
}

void PositionalShadowAtlasCache::maybe_print_trace(uint64_t p_frame) const {
	if (!config.trace || config.trace_interval_frames == 0) {
		return;
	}
	if ((p_frame % config.trace_interval_frames) != 0) {
		return;
	}
	print_line(vformat(
			"POSITIONAL_SHADOW_CACHE frame=%d enabled=%d hits=%d rebuilds=%d dyn_only=%d budget_fallbacks=%d draws_skipped=%d tris_skipped=%d inst_skipped=%d inv_caster=%d inv_light=%d inv_slot=%d active_slices=%d vram_bytes=%d evictions_vram=%d evictions_idle=%d",
			p_frame,
			int(config.enabled),
			total_stats.static_cache_hits,
			total_stats.static_rebuilds,
			total_stats.dynamic_only_redraws,
			total_stats.budget_fallbacks,
			total_stats.static_draws_skipped,
			total_stats.static_primitives_skipped,
			total_stats.static_instances_skipped,
			total_stats.invalidations_caster_change,
			total_stats.invalidations_light_change,
			total_stats.invalidations_slot_change,
			total_stats.active_slices,
			total_stats.vram_bytes,
			total_stats.evictions_vram,
			total_stats.evictions_idle));
}

void PositionalShadowAtlasCache::print_summary_trace() const {
	if (!config.trace || summary_printed) {
		return;
	}
	summary_printed = true;
	print_line(vformat(
			"POSITIONAL_SHADOW_CACHE_SUMMARY frames=%d passes=%d enabled=%d hits=%d rebuilds=%d dyn_only=%d budget_fallbacks=%d no_static=%d draws_skipped=%d tris_skipped=%d inst_skipped=%d inv_caster=%d inv_light=%d inv_slot=%d active_slices=%d vram_bytes=%d peak_slices=%d peak_vram_bytes=%d evictions_vram=%d evictions_idle=%d",
			total_stats.frames_evaluated,
			total_stats.passes_evaluated,
			int(config.enabled),
			total_stats.static_cache_hits,
			total_stats.static_rebuilds,
			total_stats.dynamic_only_redraws,
			total_stats.budget_fallbacks,
			total_stats.full_redraws_no_static,
			total_stats.static_draws_skipped,
			total_stats.static_primitives_skipped,
			total_stats.static_instances_skipped,
			total_stats.invalidations_caster_change,
			total_stats.invalidations_light_change,
			total_stats.invalidations_slot_change,
			total_stats.active_slices,
			total_stats.vram_bytes,
			total_stats.peak_active_slices,
			total_stats.peak_vram_bytes,
			total_stats.evictions_vram,
			total_stats.evictions_idle));
}
