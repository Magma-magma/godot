/**************************************************************************/
/*  positional_shadow_atlas_cache.h                                       */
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

#pragma once

#include "core/math/projection.h"
#include "core/math/rect2i.h"
#include "core/math/transform_3d.h"
#include "core/templates/hash_map.h"
#include "core/templates/hashfuncs.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "servers/rendering/rendering_device.h"

#include <type_traits>

namespace RendererRD {

// Per-slot static depth slice cache, resolution hysteresis policy, and per-frame
// screen-coverage static rebuild budget for local positional lights (Spot/Omni/Area).
class PositionalShadowAtlasCache {
public:
	struct Config {
		bool enabled = false;
		uint32_t rebuild_budget_slices = 4;
		float rebuild_budget_msec = 1.0f;
		float hysteresis_margin = 0.15f;
		uint64_t hysteresis_msec = 1500;
		uint64_t max_vram_bytes = 64ULL * 1024ULL * 1024ULL;
		uint32_t settle_frames = 4;
		uint32_t idle_evict_frames = 180;
		uint32_t starvation_boost_frames = 4;
		bool trace = false;
		uint32_t trace_interval_frames = 60;
	};

	struct HysteresisQuery {
		uint32_t quad_size = 0;
		uint32_t current_subdivision = 0;
		uint32_t candidate_subdivision = 0;
		float coverage = 0.0f;
		uint64_t elapsed_msec = 0;
		uint64_t default_tolerance_msec = 500;
		bool renderer_supports_cache = true;
	};

	struct DrawBatchKey {
		uint64_t key1 = 0;
		uint64_t key2 = 0;
		uint32_t mirror_spec = 0;

		bool operator<(const DrawBatchKey &p_other) const {
			if (key2 != p_other.key2) {
				return key2 < p_other.key2;
			}
			if (key1 != p_other.key1) {
				return key1 < p_other.key1;
			}
			return mirror_spec < p_other.mirror_spec;
		}

		bool operator==(const DrawBatchKey &p_other) const {
			return key1 == p_other.key1 && key2 == p_other.key2 && mirror_spec == p_other.mirror_spec;
		}
	};

	struct DrawBatch {
		DrawBatchKey key;
		uint32_t count = 1;

		bool operator<(const DrawBatch &p_other) const {
			return key < p_other.key;
		}
	};

	struct SliceKey {
		uint64_t atlas_id = 0;
		uint32_t slot = 0;
		uint8_t quadrant = 0;
		uint8_t pass = 0;
		uint8_t is_cubemap = 0;
		uint8_t pad = 0;

		bool operator==(const SliceKey &p_other) const {
			return atlas_id == p_other.atlas_id &&
					slot == p_other.slot &&
					quadrant == p_other.quadrant &&
					pass == p_other.pass &&
					is_cubemap == p_other.is_cubemap;
		}
	};

	struct SliceKeyHasher {
		static _FORCE_INLINE_ uint32_t hash(const SliceKey &p_key) {
			uint32_t h = hash_murmur3_one_64(p_key.atlas_id);
			h = hash_murmur3_one_32(p_key.slot, h);
			const uint32_t packed = uint32_t(p_key.quadrant) | (uint32_t(p_key.pass) << 8) | (uint32_t(p_key.is_cubemap) << 16);
			return hash_fmix32(hash_murmur3_one_32(packed, h));
		}
	};

	struct StaticCasterRecord {
		uint64_t surface = 0;
		uint64_t transform_frame = 0;
		uint64_t vertices_id = 0;
		uint32_t geometry_revision = 0;
		uint32_t lod_cull = 0;

		bool operator<(const StaticCasterRecord &p_other) const {
			if (surface != p_other.surface) {
				return surface < p_other.surface;
			}
			if (vertices_id != p_other.vertices_id) {
				return vertices_id < p_other.vertices_id;
			}
			if (transform_frame != p_other.transform_frame) {
				return transform_frame < p_other.transform_frame;
			}
			if (geometry_revision != p_other.geometry_revision) {
				return geometry_revision < p_other.geometry_revision;
			}
			return lod_cull < p_other.lod_cull;
		}

		bool operator==(const StaticCasterRecord &p_other) const {
			return surface == p_other.surface &&
					transform_frame == p_other.transform_frame &&
					vertices_id == p_other.vertices_id &&
					geometry_revision == p_other.geometry_revision &&
					lod_cull == p_other.lod_cull;
		}
	};
	static_assert(std::has_unique_object_representations_v<StaticCasterRecord>);

	struct SliceDescriptor {
		SliceKey key;
		uint64_t slot_epoch = 0;
		uint64_t light_instance_id = 0;
		uint64_t light_version = 0;
		uint32_t depth_format = 0;
		Size2i slice_size;
		Rect2i atlas_rect;
		Transform3D light_transform;
		Projection light_projection;
		float zfar = 0.0f;
		uint8_t light_type = 0;
		uint8_t pass_mode = 0;
		bool dp_flip = false;
		bool flip_y = false;
		bool reverse_cull = false;
		bool use_pancake = false;

		bool matches_slot(const SliceDescriptor &p_other) const;
		bool matches_light(const SliceDescriptor &p_other) const;
		bool matches_exact(const SliceDescriptor &p_other) const;
	};

	enum class SliceAction : uint8_t {
		FULL_REDRAW = 0,
		USE_CACHED_STATIC = 1,
		REBUILD_STATIC = 2,
		BUDGET_FALLBACK_FULL = 3,
	};

	struct PassPlanInput {
		SliceDescriptor desc;
		LocalVector<StaticCasterRecord> static_casters;
		LocalVector<DrawBatch> static_draw_batches;
		LocalVector<DrawBatch> dynamic_draw_batches;
		float screen_coverage = 0.0f;
		uint32_t static_instance_count = 0;
		uint32_t static_draw_count = 0;
		uint32_t static_primitive_count = 0;
		uint32_t dynamic_instance_count = 0;
		bool defer_hit_draw_accounting = false;
	};

	struct PassPlanDecision {
		SliceAction action = SliceAction::FULL_REDRAW;
		RID static_depth_texture;
		uint64_t slice_bytes = 0;
		uint32_t rebuild_priority_rank = UINT32_MAX;
	};

	struct Stats {
		uint64_t frames_evaluated = 0;
		uint64_t passes_evaluated = 0;
		uint64_t static_cache_hits = 0;
		uint64_t static_rebuilds = 0;
		uint64_t dynamic_only_redraws = 0;
		uint64_t budget_fallbacks = 0;
		uint64_t full_redraws_no_static = 0;
		uint64_t static_draws_skipped = 0;
		uint64_t static_primitives_skipped = 0;
		uint64_t static_instances_skipped = 0;
		uint64_t invalidations_caster_change = 0;
		uint64_t invalidations_light_change = 0;
		uint64_t invalidations_slot_change = 0;
		uint64_t evictions_vram = 0;
		uint64_t evictions_idle = 0;
		uint64_t active_slices = 0;
		uint64_t vram_bytes = 0;
		uint64_t peak_active_slices = 0;
		uint64_t peak_vram_bytes = 0;
	};

	struct TextureOps {
		using CreateFn = RID (*)(void *p_userdata, const Size2i &p_size, RD::DataFormat p_format, bool p_is_cubemap_slice);
		using FreeFn = void (*)(void *p_userdata, RID p_texture);
		CreateFn create = nullptr;
		FreeFn free = nullptr;
		void *userdata = nullptr;
	};

private:
	struct SliceEntry {
		SliceDescriptor desc;
		LocalVector<StaticCasterRecord> casters;
		LocalVector<DrawBatch> static_draw_batches;
		RID depth_texture;
		Size2i tex_size;
		RD::DataFormat tex_format = RD::DATA_FORMAT_MAX;
		uint64_t tex_bytes = 0;
		uint64_t last_used_frame = 0;
		uint32_t deferred_frames = 0;
		uint32_t pending_deferred_frames = 0;
		uint32_t cached_static_draw_count = 0;
		uint32_t cached_static_primitive_count = 0;
		uint32_t cached_static_instance_count = 0;
		bool casters_sorted = false;
		bool pending_rebuild = false;
		bool valid = false;

		bool matches_casters_ordered(const LocalVector<StaticCasterRecord> &p_current) const;
	};

	struct EnvOverrides {
		bool initialized = false;
		bool has_enabled = false;
		bool enabled = false;
		bool has_rebuild_budget_slices = false;
		uint32_t rebuild_budget_slices = 0;
		bool has_rebuild_budget_msec = false;
		float rebuild_budget_msec = 0.0f;
		bool has_hysteresis_margin = false;
		float hysteresis_margin = 0.0f;
		bool has_hysteresis_msec = false;
		uint64_t hysteresis_msec = 0;
		bool has_max_vram_bytes = false;
		uint64_t max_vram_bytes = 0;
		bool has_settle_frames = false;
		uint32_t settle_frames = 0;
		bool has_trace = false;
		bool trace = false;
		bool has_trace_interval_frames = false;
		uint32_t trace_interval_frames = 60;
	};

	Config config;
	EnvOverrides env_overrides;
	TextureOps texture_ops;
	HashMap<SliceKey, SliceEntry, SliceKeyHasher> slices;

	Stats total_stats;
	Stats frame_stats;

	uint64_t current_frame = 0;
	uint64_t last_planned_frame = UINT64_MAX;
	uint32_t frame_rebuilds_used = 0;
	uint64_t frame_rebuild_usec = 0;
	uint64_t vram_bytes = 0;
	uint64_t active_slices = 0;
	uint32_t synced_project_settings_version = 0;
	uint64_t runtime_settings_refresh_count = 0;
	mutable bool summary_printed = false;

	void _load_env_overrides();
	RID _create_texture(const Size2i &p_size, RD::DataFormat p_format, bool p_is_cubemap_slice);
	void _free_texture(RID p_texture);
	void _release_entry_texture(SliceEntry &p_entry);
	void _enforce_vram_budget(uint64_t p_protected_frame);
	bool _evict_for_budget(uint64_t p_needed_bytes, const SliceKey &p_protected_key);
	bool _ensure_entry_texture(SliceEntry &p_entry, const SliceDescriptor &p_desc);

public:
	static Config load_config_from_project_settings();
	static bool should_reallocate_slot(const Config &p_config, const HysteresisQuery &p_query);
	static uint64_t estimate_texture_bytes(const Size2i &p_size, RD::DataFormat p_format);
	static void normalize_draw_batches(LocalVector<DrawBatch> &r_batches);
	static uint32_t compute_saved_draw_calls(const LocalVector<DrawBatch> &p_static_batches, const LocalVector<DrawBatch> &p_dynamic_batches, uint32_t p_max_repeats = (1u << 20) - 1u);

	PositionalShadowAtlasCache() = default;
	~PositionalShadowAtlasCache();

	void init_from_project_settings();
	void reload_env_overrides();
	void set_config(const Config &p_config);
	const Config &get_config() const { return config; }
	bool is_enabled() const { return config.enabled; }
	void set_texture_ops(const TextureOps &p_ops) { texture_ops = p_ops; }

	void begin_frame(uint64_t p_frame);
	void plan_passes(uint64_t p_frame, LocalVector<PassPlanInput> &p_inputs, LocalVector<PassPlanDecision> &r_decisions);
	void set_slice_static_metrics(const SliceKey &p_key, uint32_t p_draws, uint32_t p_primitives, uint32_t p_instances);
	void set_slice_static_metrics(const SliceKey &p_key, const LocalVector<DrawBatch> &p_static_batches, uint32_t p_primitives, uint32_t p_instances);
	uint32_t record_hit_dynamic_batches(const SliceKey &p_key, const LocalVector<DrawBatch> &p_dynamic_batches);
	void commit_rebuild(const SliceKey &p_key);
	void downgrade_rebuild_to_fallback(const SliceKey &p_key);
	void record_rebuild_time_usec(uint64_t p_elapsed_usec);
	bool is_within_time_budget() const;
	void sync_runtime_settings();

	void invalidate_slice(const SliceKey &p_key);
	void invalidate_slot(uint64_t p_atlas_id, uint8_t p_quadrant, uint32_t p_slot);
	void invalidate_quadrant(uint64_t p_atlas_id, uint8_t p_quadrant);
	void free_atlas(uint64_t p_atlas_id);
	void evict_idle(uint64_t p_current_frame);
	void clear();

	const Stats &get_stats() const { return total_stats; }
	const Stats &get_frame_stats() const { return frame_stats; }
	uint64_t get_active_slice_count() const { return active_slices; }
	uint64_t get_vram_bytes() const { return vram_bytes; }
	uint32_t get_slice_deferred_frames(const SliceKey &p_key) const;
	uint64_t get_runtime_settings_refresh_count() const { return runtime_settings_refresh_count; }

	void maybe_print_trace(uint64_t p_frame) const;
	void print_summary_trace() const;
};

} // namespace RendererRD
