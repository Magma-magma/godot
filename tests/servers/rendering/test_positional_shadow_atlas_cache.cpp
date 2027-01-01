/**************************************************************************/
/*  test_positional_shadow_atlas_cache.cpp                                */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_positional_shadow_atlas_cache)

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/templates/hash_set.h"
#include "servers/rendering/renderer_rd/positional_shadow_atlas_cache.h"
#include "servers/rendering/renderer_scene_cull.h"

namespace TestPositionalShadowAtlasCache {

using Cache = RendererRD::PositionalShadowAtlasCache;

struct MockTexturePool {
	uint64_t next_id = 100;
	HashSet<uint64_t> live_ids;
	uint64_t create_calls = 0;
	uint64_t free_calls = 0;
	uint64_t double_free_errors = 0;
	bool fail_allocations = false;

	static RID create_cb(void *p_userdata, const Size2i &p_size, RD::DataFormat p_format, bool p_is_cubemap_slice) {
		MockTexturePool *pool = static_cast<MockTexturePool *>(p_userdata);
		pool->create_calls++;
		if (pool->fail_allocations || p_size.width <= 0 || p_size.height <= 0) {
			return RID();
		}
		const uint64_t id = pool->next_id++;
		pool->live_ids.insert(id);
		return RID::from_uint64(id);
	}

	static void free_cb(void *p_userdata, RID p_texture) {
		MockTexturePool *pool = static_cast<MockTexturePool *>(p_userdata);
		pool->free_calls++;
		const uint64_t id = p_texture.get_id();
		if (!pool->live_ids.has(id)) {
			pool->double_free_errors++;
			return;
		}
		pool->live_ids.erase(id);
	}

	Cache::TextureOps make_ops() {
		Cache::TextureOps ops;
		ops.create = &create_cb;
		ops.free = &free_cb;
		ops.userdata = this;
		return ops;
	}
};

static Cache::StaticCasterRecord make_caster(uint64_t p_surface, uint64_t p_frame = 1, uint64_t p_verts = 500, uint32_t p_rev = 1, uint32_t p_lod_cull = 0) {
	Cache::StaticCasterRecord rec;
	rec.surface = p_surface;
	rec.transform_frame = p_frame;
	rec.vertices_id = p_verts;
	rec.geometry_revision = p_rev;
	rec.lod_cull = p_lod_cull;
	return rec;
}

static Cache::PassPlanInput make_spot_input(
		uint64_t p_atlas_id,
		uint8_t p_quadrant,
		uint32_t p_slot,
		uint64_t p_light_id,
		float p_coverage,
		uint32_t p_static_count = 3,
		uint32_t p_dynamic_count = 1,
		int p_size = 512) {
	Cache::PassPlanInput in;
	in.desc.key.atlas_id = p_atlas_id;
	in.desc.key.quadrant = p_quadrant;
	in.desc.key.slot = p_slot;
	in.desc.key.pass = 0;
	in.desc.key.is_cubemap = 0;
	in.desc.slot_epoch = 1;
	in.desc.light_instance_id = p_light_id;
	in.desc.light_version = 10;
	in.desc.depth_format = uint32_t(RD::DATA_FORMAT_D16_UNORM);
	in.desc.slice_size = Size2i(p_size, p_size);
	in.desc.atlas_rect = Rect2i(int(p_slot) * p_size, 0, p_size, p_size);
	in.desc.light_transform = Transform3D(Basis(), Vector3(float(p_slot) * 4.0f, 3.0f, 0.0f));
	in.desc.light_projection.set_perspective(60.0f, 1.0f, 0.025f, 15.0f);
	in.desc.zfar = 15.0f;
	in.desc.light_type = 2;
	in.desc.pass_mode = 1;
	in.desc.flip_y = true;
	in.screen_coverage = p_coverage;
	in.static_instance_count = p_static_count;
	in.static_draw_count = p_static_count > 0 ? 2 : 0;
	in.static_primitive_count = p_static_count * 120;
	in.dynamic_instance_count = p_dynamic_count;
	for (uint32_t i = 0; i < p_static_count; i++) {
		in.static_casters.push_back(make_caster(1000 + p_slot * 100 + i));
	}
	return in;
}

TEST_CASE("[PositionalShadowAtlasCache] Resolution hysteresis suppresses boundary oscillation and enforces hold time") {
	Cache::Config cfg;
	cfg.enabled = false;
	cfg.hysteresis_margin = 0.15f;
	cfg.hysteresis_msec = 1500;

	// Disabled cache matches stock 500 ms tolerance without deadband.
	Cache::HysteresisQuery q;
	q.quad_size = 2048;
	q.current_subdivision = 4; // 512px
	q.candidate_subdivision = 2; // 1024px
	q.coverage = 514.0f / 2048.0f; // Just past 512 boundary.
	q.elapsed_msec = 500;
	q.default_tolerance_msec = 500;
	CHECK_FALSE(Cache::should_reallocate_slot(cfg, q));
	q.elapsed_msec = 501;
	CHECK(Cache::should_reallocate_slot(cfg, q));

	// Enabled cache: hold time and 15% upgrade margin reject tiny boundary crossing.
	cfg.enabled = true;
	q.elapsed_msec = 2000;
	CHECK_FALSE(Cache::should_reallocate_slot(cfg, q)); // 514 <= 512 * 1.15 (588.8)

	// Past upgrade threshold (600 > 588.8), still held until hysteresis_msec elapses.
	q.coverage = 600.0f / 2048.0f;
	q.elapsed_msec = 1500;
	CHECK_FALSE(Cache::should_reallocate_slot(cfg, q));
	q.elapsed_msec = 1501;
	CHECK(Cache::should_reallocate_slot(cfg, q));

	// Downgrade from 1024px (subdiv 2) -> 512px (subdiv 4): 510 is inside deadband (> 512 * 0.85 = 435.2).
	q.current_subdivision = 2;
	q.candidate_subdivision = 4;
	q.coverage = 510.0f / 2048.0f;
	q.elapsed_msec = 5000;
	CHECK_FALSE(Cache::should_reallocate_slot(cfg, q));

	// Dropping below 435.2 triggers clean downgrade after hold time.
	q.coverage = 420.0f / 2048.0f;
	q.elapsed_msec = 1200;
	CHECK_FALSE(Cache::should_reallocate_slot(cfg, q));
	q.elapsed_msec = 1600;
	CHECK(Cache::should_reallocate_slot(cfg, q));

	// Same subdivision never reallocates.
	q.candidate_subdivision = 2;
	CHECK_FALSE(Cache::should_reallocate_slot(cfg, q));

	// Unsupported renderer (e.g. Mobile) keeps stock 500 ms reallocation with no deadband
	// even when static_cache_enabled is true in ProjectSettings.
	q.current_subdivision = 4; // 512px
	q.candidate_subdivision = 2; // 1024px
	q.coverage = 514.0f / 2048.0f; // Inside 15% deadband.
	q.renderer_supports_cache = false;
	q.elapsed_msec = 500;
	CHECK_FALSE(Cache::should_reallocate_slot(cfg, q));
	q.elapsed_msec = 501;
	CHECK(Cache::should_reallocate_slot(cfg, q));

	q.current_subdivision = 2;
	q.candidate_subdivision = 4;
	q.coverage = 510.0f / 2048.0f; // Inside downgrade deadband.
	q.elapsed_msec = 501;
	CHECK(Cache::should_reallocate_slot(cfg, q));
}

TEST_CASE("[PositionalShadowAtlasCache] Static cache hit, reordered caster parity, and dynamic-only telemetry") {
	MockTexturePool pool;
	Cache cache;
	Cache::Config cfg;
	cfg.enabled = true;
	cfg.rebuild_budget_slices = 4;
	cfg.rebuild_budget_msec = 0.0f;
	cache.set_config(cfg);
	cache.set_texture_ops(pool.make_ops());

	// Frame 1: cold slot -> REBUILD_STATIC.
	LocalVector<Cache::PassPlanInput> inputs;
	LocalVector<Cache::PassPlanDecision> decisions;
	inputs.push_back(make_spot_input(1, 0, 0, 10, 0.5f, 4, 1, 512));
	cache.plan_passes(1, inputs, decisions);

	CHECK(decisions.size() == 1);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(decisions[0].static_depth_texture.is_valid());
	const RID cached_tex = decisions[0].static_depth_texture;
	CHECK(pool.live_ids.size() == 1);
	CHECK(cache.get_vram_bytes() == 512ULL * 512ULL * 2ULL);
	CHECK(cache.get_stats().static_rebuilds == 1);
	CHECK(cache.get_stats().static_cache_hits == 0);

	// Frame 2: dynamic caster moves inside light bounds while static casters stay identical -> USE_CACHED_STATIC.
	inputs.clear();
	inputs.push_back(make_spot_input(1, 0, 0, 10, 0.5f, 4, 2, 512));
	cache.plan_passes(2, inputs, decisions);

	CHECK(decisions[0].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(decisions[0].static_depth_texture == cached_tex);
	CHECK(pool.create_calls == 1);
	CHECK(cache.get_stats().static_cache_hits == 1);
	CHECK(cache.get_stats().dynamic_only_redraws == 1);
	CHECK(cache.get_stats().static_draws_skipped == 2);
	CHECK(cache.get_stats().static_primitives_skipped == 480);
	CHECK(cache.get_stats().static_instances_skipped == 4);

	// Frame 3: parallel culling reorders equal-key static casters -> sorted fallback still HITs.
	inputs.clear();
	Cache::PassPlanInput reordered = make_spot_input(1, 0, 0, 10, 0.5f, 4, 1, 512);
	SWAP(reordered.static_casters[0], reordered.static_casters[3]);
	SWAP(reordered.static_casters[1], reordered.static_casters[2]);
	inputs.push_back(std::move(reordered));
	cache.plan_passes(3, inputs, decisions);

	CHECK(decisions[0].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(cache.get_stats().static_cache_hits == 2);
	CHECK(cache.get_stats().dynamic_only_redraws == 2);

	// Frame 4: zero dynamic casters -> still HITs cache, dynamic_only_redraws not incremented.
	// Also verify cached static metrics recorded via set_slice_static_metrics() are used when
	// hit-frame inputs omit per-frame draw/primitive counting.
	Cache::SliceKey slot0_key;
	slot0_key.atlas_id = 1;
	slot0_key.quadrant = 0;
	slot0_key.slot = 0;
	slot0_key.pass = 0;
	slot0_key.is_cubemap = 0;
	cache.set_slice_static_metrics(slot0_key, 7, 1234, 4);

	inputs.clear();
	Cache::PassPlanInput hit_no_counts = make_spot_input(1, 0, 0, 10, 0.5f, 4, 0, 512);
	hit_no_counts.static_draw_count = 0;
	hit_no_counts.static_primitive_count = 0;
	inputs.push_back(std::move(hit_no_counts));
	cache.plan_passes(4, inputs, decisions);

	CHECK(decisions[0].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(cache.get_stats().static_cache_hits == 3);
	CHECK(cache.get_stats().dynamic_only_redraws == 2);
	CHECK(cache.get_stats().static_draws_skipped == 2 + 2 + 7);
	CHECK(cache.get_stats().static_primitives_skipped == 480 + 480 + 1234);

	cache.clear();
	CHECK(pool.live_ids.is_empty());
	CHECK(pool.double_free_errors == 0);
}

TEST_CASE("[PositionalShadowAtlasCache] Invalidates cleanly on static caster, light, projection, bias, and slot changes") {
	MockTexturePool pool;
	Cache cache;
	Cache::Config cfg;
	cfg.enabled = true;
	cfg.rebuild_budget_slices = 8;
	cfg.rebuild_budget_msec = 0.0f;
	cache.set_config(cfg);
	cache.set_texture_ops(pool.make_ops());

	LocalVector<Cache::PassPlanInput> inputs;
	LocalVector<Cache::PassPlanDecision> decisions;

	// Seed frame 1.
	inputs.push_back(make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 512));
	cache.plan_passes(1, inputs, decisions);
	REQUIRE(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	const RID tex0 = decisions[0].static_depth_texture;

	// 1) Static caster geometry revision edit -> caster invalidation, reuses same-size texture.
	inputs.clear();
	Cache::PassPlanInput rev_edit = make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 512);
	rev_edit.static_casters[1].geometry_revision = 2;
	inputs.push_back(std::move(rev_edit));
	cache.plan_passes(2, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(decisions[0].static_depth_texture == tex0);
	CHECK(cache.get_stats().invalidations_caster_change == 1);

	// 2) Static caster transform moved -> caster invalidation.
	inputs.clear();
	Cache::PassPlanInput moved = make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 512);
	moved.static_casters[1].geometry_revision = 2;
	moved.static_casters[0].transform_frame = 2;
	inputs.push_back(std::move(moved));
	cache.plan_passes(3, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(cache.get_stats().invalidations_caster_change == 2);

	// 3) Light transform nudged -> light invalidation (exact matrix parity, zero epsilon slack).
	inputs.clear();
	Cache::PassPlanInput light_moved = make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 512);
	light_moved.static_casters[1].geometry_revision = 2;
	light_moved.static_casters[0].transform_frame = 2;
	light_moved.desc.light_transform.origin.x += 0.0001f;
	inputs.push_back(std::move(light_moved));
	cache.plan_passes(4, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(cache.get_stats().invalidations_light_change == 1);

	// 4) Light projection / range / bias version changed -> light invalidation.
	inputs.clear();
	Cache::PassPlanInput bias_changed = make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 512);
	bias_changed.static_casters[1].geometry_revision = 2;
	bias_changed.static_casters[0].transform_frame = 2;
	bias_changed.desc.light_transform.origin.x += 0.0001f;
	bias_changed.desc.light_version = 11;
	inputs.push_back(std::move(bias_changed));
	cache.plan_passes(5, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(cache.get_stats().invalidations_light_change == 2);

	// 5) Slot resized (512 -> 1024, new slot_epoch) -> slot invalidation + old texture freed + new texture allocated.
	inputs.clear();
	Cache::PassPlanInput slot_resized = make_spot_input(1, 0, 0, 10, 0.8f, 3, 1, 1024);
	slot_resized.static_casters[1].geometry_revision = 2;
	slot_resized.static_casters[0].transform_frame = 2;
	slot_resized.desc.light_transform.origin.x += 0.0001f;
	slot_resized.desc.light_version = 11;
	slot_resized.desc.slot_epoch = 2;
	inputs.push_back(std::move(slot_resized));
	cache.plan_passes(6, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(decisions[0].static_depth_texture != tex0);
	CHECK(pool.live_ids.size() == 1);
	CHECK(cache.get_vram_bytes() == 1024ULL * 1024ULL * 2ULL);
	CHECK(cache.get_stats().invalidations_slot_change == 1);

	// 6) All static casters disappear -> FULL_REDRAW and invalidates cache so stale depth is never reused.
	inputs.clear();
	Cache::PassPlanInput no_static = make_spot_input(1, 0, 0, 10, 0.8f, 0, 2, 1024);
	no_static.desc.slot_epoch = 2;
	inputs.push_back(std::move(no_static));
	cache.plan_passes(7, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::FULL_REDRAW);

	// If original casters reappear on frame 8, slice must rebuild (never reuse stale pre-frame-7 depth).
	inputs.clear();
	Cache::PassPlanInput reappear = make_spot_input(1, 0, 0, 10, 0.8f, 3, 1, 1024);
	reappear.static_casters[1].geometry_revision = 2;
	reappear.static_casters[0].transform_frame = 2;
	reappear.desc.light_transform.origin.x += 0.0001f;
	reappear.desc.light_version = 11;
	reappear.desc.slot_epoch = 2;
	inputs.push_back(std::move(reappear));
	cache.plan_passes(8, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);

	cache.clear();
	CHECK(pool.live_ids.is_empty());
	CHECK(pool.double_free_errors == 0);
}

TEST_CASE("[PositionalShadowAtlasCache] Per-frame rebuild budget prioritizes screen coverage and prevents starvation") {
	MockTexturePool pool;
	Cache cache;
	Cache::Config cfg;
	cfg.enabled = true;
	cfg.rebuild_budget_slices = 2;
	cfg.rebuild_budget_msec = 0.0f;
	cfg.starvation_boost_frames = 3;
	cache.set_config(cfg);
	cache.set_texture_ops(pool.make_ops());

	const float coverages[5] = { 0.10f, 0.90f, 0.30f, 0.70f, 0.50f };
	LocalVector<Cache::PassPlanInput> inputs;
	LocalVector<Cache::PassPlanDecision> decisions;

	// Frame 1: top 2 coverages (idx 1: 0.90, idx 3: 0.70) rebuild; remaining 3 fall back to full redraw.
	for (uint32_t i = 0; i < 5; i++) {
		inputs.push_back(make_spot_input(1, 0, i, 100 + i, coverages[i], 3, 1, 512));
	}
	cache.plan_passes(1, inputs, decisions);
	CHECK(decisions[1].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(decisions[3].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(decisions[4].action == Cache::SliceAction::BUDGET_FALLBACK_FULL);
	CHECK(decisions[2].action == Cache::SliceAction::BUDGET_FALLBACK_FULL);
	CHECK(decisions[0].action == Cache::SliceAction::BUDGET_FALLBACK_FULL);
	CHECK(cache.get_frame_stats().static_rebuilds == 2);
	CHECK(cache.get_frame_stats().budget_fallbacks == 3);

	// Frame 2: idx 1 and 3 hit cache (0 rebuild budget); next top 2 (idx 4: 0.50, idx 2: 0.30) rebuild.
	inputs.clear();
	for (uint32_t i = 0; i < 5; i++) {
		inputs.push_back(make_spot_input(1, 0, i, 100 + i, coverages[i], 3, 1, 512));
	}
	cache.plan_passes(2, inputs, decisions);
	CHECK(decisions[1].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(decisions[3].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(decisions[4].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(decisions[2].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(decisions[0].action == Cache::SliceAction::BUDGET_FALLBACK_FULL);

	// Frame 3: idx 0 finally rebuilds while all others hit cache.
	inputs.clear();
	for (uint32_t i = 0; i < 5; i++) {
		inputs.push_back(make_spot_input(1, 0, i, 100 + i, coverages[i], 3, 1, 512));
	}
	cache.plan_passes(3, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(decisions[1].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(decisions[2].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(decisions[3].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(decisions[4].action == Cache::SliceAction::USE_CACHED_STATIC);

	// Anti-starvation test: budget=1, high-coverage light (slot 10) invalidates every frame,
	// low-coverage light (slot 11) must be promoted after starvation_boost_frames (3).
	cache.clear();
	cfg.rebuild_budget_slices = 1;
	cfg.starvation_boost_frames = 3;
	cache.set_config(cfg);

	bool low_cov_built = false;
	for (uint64_t f = 10; f <= 15; f++) {
		inputs.clear();
		Cache::PassPlanInput high_cov = make_spot_input(2, 0, 10, 200, 0.95f, 3, 1, 512);
		high_cov.desc.light_version = f; // Churns every frame.
		Cache::PassPlanInput low_cov = make_spot_input(2, 0, 11, 201, 0.05f, 3, 1, 512);
		inputs.push_back(std::move(high_cov));
		inputs.push_back(std::move(low_cov));
		cache.plan_passes(f, inputs, decisions);
		if (decisions[1].action == Cache::SliceAction::REBUILD_STATIC) {
			low_cov_built = true;
			break;
		}
	}
	CHECK(low_cov_built);

	// Time-budget throttling and mid-frame downgrade to fallback.
	cache.clear();
	cfg.rebuild_budget_slices = 4;
	cfg.rebuild_budget_msec = 0.5f; // 500 usec
	cache.set_config(cfg);
	cache.begin_frame(20);
	cache.record_rebuild_time_usec(600); // Already over 0.5 ms budget.
	CHECK_FALSE(cache.is_within_time_budget());

	inputs.clear();
	inputs.push_back(make_spot_input(3, 0, 0, 300, 0.8f, 3, 1, 512));
	cache.plan_passes(20, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::BUDGET_FALLBACK_FULL);

	// Downgrading an already-planned rebuild clears validity so stale slice is never reused.
	inputs.clear();
	Cache::PassPlanInput p = make_spot_input(3, 0, 0, 300, 0.8f, 3, 1, 512);
	const Cache::SliceKey downgraded_key = p.desc.key;
	inputs.push_back(std::move(p));
	cache.plan_passes(21, inputs, decisions);
	REQUIRE(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	cache.downgrade_rebuild_to_fallback(downgraded_key);

	inputs.clear();
	inputs.push_back(make_spot_input(3, 0, 0, 300, 0.8f, 3, 1, 512));
	cache.plan_passes(22, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC); // Must NOT hit stale slice!

	cache.clear();
	CHECK(pool.live_ids.is_empty());
	CHECK(pool.double_free_errors == 0);
}

TEST_CASE("[PositionalShadowAtlasCache] Omni cubemap per-face caching, VRAM LRU eviction, and clean free on destroy/resize") {
	MockTexturePool pool;
	Cache cache;
	Cache::Config cfg;
	cfg.enabled = true;
	cfg.rebuild_budget_slices = 6;
	cfg.rebuild_budget_msec = 0.0f;
	cfg.max_vram_bytes = 2ULL * 512ULL * 512ULL * 2ULL; // Exact room for 2x 512px D16 slices (1 MiB).
	cfg.idle_evict_frames = 10;
	cache.set_config(cfg);
	cache.set_texture_ops(pool.make_ops());

	LocalVector<Cache::PassPlanInput> inputs;
	LocalVector<Cache::PassPlanDecision> decisions;

	// Fill 2 slices on frame 1 and frame 2.
	inputs.push_back(make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 512));
	cache.plan_passes(1, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);

	inputs.clear();
	inputs.push_back(make_spot_input(1, 0, 1, 11, 0.5f, 3, 1, 512));
	cache.plan_passes(2, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(pool.live_ids.size() == 2);

	// Frame 3: 3rd slice exceeds 1 MiB cap -> LRU victim (slot 0 from frame 1) is evicted.
	inputs.clear();
	inputs.push_back(make_spot_input(1, 0, 2, 12, 0.5f, 3, 1, 512));
	cache.plan_passes(3, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(pool.live_ids.size() == 2);
	CHECK(cache.get_stats().evictions_vram == 1);
	CHECK(cache.get_vram_bytes() <= cfg.max_vram_bytes);

	// Frame 4: current-frame protection — requesting 3 slices in ONE frame never evicts a slice already scheduled this frame.
	inputs.clear();
	inputs.push_back(make_spot_input(1, 0, 1, 11, 0.9f, 3, 1, 512)); // Hits cache in frame 4
	inputs.push_back(make_spot_input(1, 0, 2, 12, 0.8f, 3, 1, 512)); // Hits cache in frame 4
	inputs.push_back(make_spot_input(1, 0, 3, 13, 0.7f, 3, 1, 512)); // Cannot evict frame-4 active slices -> fallback
	cache.plan_passes(4, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(decisions[1].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(decisions[2].action == Cache::SliceAction::BUDGET_FALLBACK_FULL);
	CHECK(pool.live_ids.size() == 2);

	// Idle eviction after > 10 frames frees all idle textures cleanly.
	cache.evict_idle(20);
	CHECK(pool.live_ids.is_empty());
	CHECK(cache.get_active_slice_count() == 0);
	CHECK(cache.get_vram_bytes() == 0);
	CHECK(cache.get_stats().evictions_idle == 2);

	// Omni cubemap 6-face independent caching + quadrant/atlas cleanup.
	cfg.max_vram_bytes = 64ULL * 1024ULL * 1024ULL;
	cache.set_config(cfg);

	inputs.clear();
	for (uint8_t face = 0; face < 6; face++) {
		Cache::PassPlanInput f = make_spot_input(7, 1, 0, 700, 0.6f, 3, 1, 256);
		f.desc.key.pass = face;
		f.desc.key.is_cubemap = 1;
		f.desc.depth_format = uint32_t(RD::DATA_FORMAT_D32_SFLOAT);
		f.desc.atlas_rect = Rect2i(0, 0, 256, 256);
		f.desc.flip_y = false;
		inputs.push_back(std::move(f));
	}
	cache.plan_passes(21, inputs, decisions);
	for (uint8_t face = 0; face < 6; face++) {
		CHECK(decisions[face].action == Cache::SliceAction::REBUILD_STATIC);
	}
	CHECK(pool.live_ids.size() == 6);

	// Change static caster on face 0 ONLY -> face 0 rebuilds, faces 1..5 HIT cache!
	inputs.clear();
	for (uint8_t face = 0; face < 6; face++) {
		Cache::PassPlanInput f = make_spot_input(7, 1, 0, 700, 0.6f, 3, 1, 256);
		f.desc.key.pass = face;
		f.desc.key.is_cubemap = 1;
		f.desc.depth_format = uint32_t(RD::DATA_FORMAT_D32_SFLOAT);
		f.desc.atlas_rect = Rect2i(0, 0, 256, 256);
		f.desc.flip_y = false;
		if (face == 0) {
			f.static_casters[0].geometry_revision = 99;
		}
		inputs.push_back(std::move(f));
	}
	cache.plan_passes(22, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	for (uint8_t face = 1; face < 6; face++) {
		CHECK(decisions[face].action == Cache::SliceAction::USE_CACHED_STATIC);
	}

	// Add a slice on atlas 8 too, then verify invalidate_quadrant and free_atlas isolate properly.
	inputs.clear();
	inputs.push_back(make_spot_input(8, 2, 0, 800, 0.5f, 3, 1, 512));
	cache.plan_passes(23, inputs, decisions);
	CHECK(pool.live_ids.size() == 7);

	cache.invalidate_quadrant(7, 1);
	CHECK(pool.live_ids.size() == 1); // Only atlas 8 slice remains.

	cache.free_atlas(8);
	CHECK(pool.live_ids.is_empty());
	CHECK(cache.get_active_slice_count() == 0);
	CHECK(cache.get_vram_bytes() == 0);
	CHECK(pool.double_free_errors == 0);
}

TEST_CASE("[PositionalShadowAtlasCache] Camera-frustum caster culling bypass matches static-cache eligibility gate") {
	const RID valid_atlas = RID::from_uint64(1);
	const RID valid_probe = RID::from_uint64(2);
	const RID null_rid;

	// Default disabled static cache keeps stock tighter_shadow_caster_culling 100% untouched.
	CHECK_FALSE(RendererSceneCull::should_skip_regular_light_camera_cull(
			false, true, valid_atlas, null_rid, RSE::VIEWPORT_DEBUG_DRAW_DISABLED));

	// Backends without positional static cache support (e.g. Mobile, GLES3, Dummy) never skip culling.
	CHECK_FALSE(RendererSceneCull::should_skip_regular_light_camera_cull(
			true, false, valid_atlas, null_rid, RSE::VIEWPORT_DEBUG_DRAW_DISABLED));

	// Missing shadow atlas, reflection probe render, or any viewport debug draw disables the bypass
	// to match RenderForwardClustered::_prepare_positional_shadow_cache()'s exact gate.
	CHECK_FALSE(RendererSceneCull::should_skip_regular_light_camera_cull(
			true, true, null_rid, null_rid, RSE::VIEWPORT_DEBUG_DRAW_DISABLED));
	CHECK_FALSE(RendererSceneCull::should_skip_regular_light_camera_cull(
			true, true, valid_atlas, valid_probe, RSE::VIEWPORT_DEBUG_DRAW_DISABLED));
	CHECK_FALSE(RendererSceneCull::should_skip_regular_light_camera_cull(
			true, true, valid_atlas, null_rid, RSE::VIEWPORT_DEBUG_DRAW_SHADOW_ATLAS));
	CHECK_FALSE(RendererSceneCull::should_skip_regular_light_camera_cull(
			true, true, valid_atlas, null_rid, RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME));
	CHECK_FALSE(RendererSceneCull::should_skip_regular_light_camera_cull(
			true, true, valid_atlas, null_rid, RSE::VIEWPORT_DEBUG_DRAW_DISABLE_LOD));

	// Active Forward+ viewport with valid shadow atlas, no reflection probe, and normal draw enables the bypass.
	CHECK(RendererSceneCull::should_skip_regular_light_camera_cull(
			true, true, valid_atlas, null_rid, RSE::VIEWPORT_DEBUG_DRAW_DISABLED));
}

TEST_CASE("[PositionalShadowAtlasCache] Runtime ProjectSettings sync toggles enabled state and clears slices on disable") {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	OS *os = OS::get_singleton();
	if (ps == nullptr || (os != nullptr && os->has_environment("HAKUREI_RENDER_OPT_POSITIONAL_SHADOW_CACHE"))) {
		return;
	}

	const String setting_name = "rendering/lights_and_shadows/positional_shadow/static_cache_enabled";
	const bool had_setting = ps->has_setting(setting_name);
	const Variant prev_value = had_setting ? ps->get_setting(setting_name) : Variant();

	MockTexturePool pool;
	Cache cache;
	cache.set_texture_ops(pool.make_ops());
	CHECK_FALSE(cache.is_enabled());

	// Runtime override to true takes effect immediately via sync_runtime_settings() (Frame 0 live state).
	cache.init_from_project_settings();
	const uint64_t initial_refreshes = cache.get_runtime_settings_refresh_count();
	// Steady-state calls without ProjectSettings mutations perform zero refreshes.
	for (int i = 0; i < 8; i++) {
		cache.sync_runtime_settings();
	}
	CHECK(cache.get_runtime_settings_refresh_count() == initial_refreshes);

	ps->set_setting(setting_name, true);
	cache.sync_runtime_settings();
	CHECK(cache.is_enabled());
	CHECK(cache.get_runtime_settings_refresh_count() == initial_refreshes + 1);

	// Subsequent steady-state calls while enabled also skip redundant refreshes.
	for (int i = 0; i < 8; i++) {
		cache.sync_runtime_settings();
	}
	CHECK(cache.get_runtime_settings_refresh_count() == initial_refreshes + 1);

	LocalVector<Cache::PassPlanInput> inputs;
	LocalVector<Cache::PassPlanDecision> decisions;
	inputs.push_back(make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 256));
	cache.plan_passes(1, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);
	CHECK(cache.get_active_slice_count() == 1);
	CHECK(pool.live_ids.size() == 1);

	// Runtime override back to false immediately disables caching and frees cached textures.
	ps->set_setting(setting_name, false);
	cache.sync_runtime_settings();
	CHECK_FALSE(cache.is_enabled());
	CHECK(cache.get_runtime_settings_refresh_count() == initial_refreshes + 2);
	CHECK(cache.get_active_slice_count() == 0);
	CHECK(cache.get_vram_bytes() == 0);
	CHECK(pool.live_ids.is_empty());
	CHECK(pool.double_free_errors == 0);

	if (had_setting) {
		ps->set_setting(setting_name, prev_value);
	} else {
		ps->clear(setting_name);
	}
}

TEST_CASE("[PositionalShadowAtlasCache] Execution-time ms budget follows priority rank and accumulates starvation boost") {
	MockTexturePool pool;
	Cache cache;
	Cache::Config cfg;
	cfg.enabled = true;
	cfg.rebuild_budget_slices = 4;
	cfg.rebuild_budget_msec = 0.5f; // 500 usec
	cfg.starvation_boost_frames = 3;
	cache.set_config(cfg);
	cache.set_texture_ops(pool.make_ops());

	// Render order has lowest coverage first (slot 0: 0.10, slot 1: 0.50, slot 2: 0.90).
	const float coverages[3] = { 0.10f, 0.50f, 0.90f };
	LocalVector<Cache::PassPlanInput> inputs;
	LocalVector<Cache::PassPlanDecision> decisions;

	// Helper simulating priority-ordered execution where each executed rebuild spends 600 usec
	// (> 500 usec budget), so only the rank-0 slice commits per frame and lower ranks downgrade.
	auto run_budgeted_frame = [&](uint64_t p_frame, bool p_churn_slot1, bool p_churn_slot2) -> int {
		inputs.clear();
		for (uint32_t s = 0; s < 3; s++) {
			Cache::PassPlanInput in = make_spot_input(1, 0, s, 100 + s, coverages[s], 3, 1, 512);
			if ((s == 1 && p_churn_slot1) || (s == 2 && p_churn_slot2)) {
				in.desc.light_version = 10 + p_frame;
			}
			inputs.push_back(std::move(in));
		}
		cache.plan_passes(p_frame, inputs, decisions);

		int rebuilt_order[3] = { -1, -1, -1 };
		for (uint32_t s = 0; s < 3; s++) {
			if (decisions[s].action == Cache::SliceAction::REBUILD_STATIC) {
				REQUIRE(decisions[s].rebuild_priority_rank < 3);
				rebuilt_order[decisions[s].rebuild_priority_rank] = int(s);
			}
		}

		int committed_slot = -1;
		uint32_t executed = 0;
		for (int rank = 0; rank < 3; rank++) {
			const int s = rebuilt_order[rank];
			if (s < 0) {
				continue;
			}
			if (executed > 0 && !cache.is_within_time_budget()) {
				cache.downgrade_rebuild_to_fallback(inputs[s].desc.key);
				continue;
			}
			cache.commit_rebuild(inputs[s].desc.key);
			cache.record_rebuild_time_usec(600);
			committed_slot = s;
			executed++;
		}
		return committed_slot;
	};

	Cache::SliceKey key0 = make_spot_input(1, 0, 0, 100, 0.10f).desc.key;
	Cache::SliceKey key1 = make_spot_input(1, 0, 1, 101, 0.50f).desc.key;
	Cache::SliceKey key2 = make_spot_input(1, 0, 2, 102, 0.90f).desc.key;

	// Frame 1: highest coverage (slot 2) gets rank 0 and survives ms budget; slots 1 and 0 downgrade (deferred=1).
	CHECK(run_budgeted_frame(1, true, true) == 2);
	CHECK(cache.get_slice_deferred_frames(key2) == 0);
	CHECK(cache.get_slice_deferred_frames(key1) == 1);
	CHECK(cache.get_slice_deferred_frames(key0) == 1);

	// Frame 2: slot 2 still leads (0.901 > 0.501 * 1.5 = 0.7515); slots 1 and 0 accumulate deferred=2!
	CHECK(run_budgeted_frame(2, true, true) == 2);
	CHECK(cache.get_slice_deferred_frames(key1) == 2);
	CHECK(cache.get_slice_deferred_frames(key0) == 2);

	// Frame 3: slot 1's deferred boost (0.501 * 2.0 = 1.002) beats slot 2 (0.901); slot 0 reaches deferred=3!
	CHECK(run_budgeted_frame(3, true, true) == 1);
	CHECK(cache.get_slice_deferred_frames(key1) == 0);
	CHECK(cache.get_slice_deferred_frames(key2) == 1);
	CHECK(cache.get_slice_deferred_frames(key0) == 3);

	// Frame 4: slot 0 hit starvation_boost_frames (3) -> promoted to rank 0 and commits first!
	CHECK(run_budgeted_frame(4, true, true) == 0);
	CHECK(cache.get_slice_deferred_frames(key0) == 0);

	// Frame 5: slot 0 now HITs the static cache cleanly.
	inputs.clear();
	inputs.push_back(make_spot_input(1, 0, 0, 100, coverages[0], 3, 1, 512));
	cache.plan_passes(5, inputs, decisions);
	CHECK(decisions[0].action == Cache::SliceAction::USE_CACHED_STATIC);

	cache.clear();
	CHECK(pool.live_ids.is_empty());
	CHECK(pool.double_free_errors == 0);
}

TEST_CASE("[PositionalShadowAtlasCache] Lowering max_vram_bytes at runtime evicts continuously hit slices safely") {
	MockTexturePool pool;
	Cache cache;
	Cache::Config cfg;
	cfg.enabled = true;
	cfg.rebuild_budget_slices = 8;
	cfg.rebuild_budget_msec = 0.0f;
	cfg.max_vram_bytes = 4ULL * 1024ULL * 1024ULL; // 4 MiB: room for 4x 512x512 D32 slices (1 MiB each).
	cfg.idle_evict_frames = 180;
	cache.set_config(cfg);
	cache.set_texture_ops(pool.make_ops());

	auto make_1mib_inputs = [&]() {
		LocalVector<Cache::PassPlanInput> res;
		for (uint32_t s = 0; s < 4; s++) {
			Cache::PassPlanInput in = make_spot_input(1, 0, s, 500 + s, 0.8f - 0.1f * float(s), 3, 1, 512);
			in.desc.depth_format = uint32_t(RD::DATA_FORMAT_D32_SFLOAT); // 512*512*4 = 1 MiB
			res.push_back(std::move(in));
		}
		return res;
	};

	LocalVector<Cache::PassPlanDecision> decisions;

	// Frame 1: allocate all 4 slices (4 MiB).
	LocalVector<Cache::PassPlanInput> inputs = make_1mib_inputs();
	cache.plan_passes(1, inputs, decisions);
	CHECK(cache.get_active_slice_count() == 4);
	CHECK(cache.get_vram_bytes() == 4ULL * 1024ULL * 1024ULL);
	CHECK(pool.live_ids.size() == 4);

	// Frame 2: all 4 slices hit continuously.
	inputs = make_1mib_inputs();
	cache.plan_passes(2, inputs, decisions);
	for (uint32_t s = 0; s < 4; s++) {
		CHECK(decisions[s].action == Cache::SliceAction::USE_CACHED_STATIC);
	}

	// Lower VRAM cap at runtime from 4 MiB -> 1 MiB while all 4 slices were used in frame 2.
	cfg.max_vram_bytes = 1ULL * 1024ULL * 1024ULL;
	cache.set_config(cfg);
	// Slices already scheduled in frame 2 remain protected until the next frame begins.
	CHECK(pool.live_ids.size() == 4);
	CHECK(pool.double_free_errors == 0);

	// Frame 3: begin_frame() safely evicts 3 slices down to the 1 MiB cap BEFORE binding frame 3!
	inputs = make_1mib_inputs();
	cache.plan_passes(3, inputs, decisions);
	CHECK(cache.get_vram_bytes() <= cfg.max_vram_bytes);
	CHECK(cache.get_active_slice_count() == 1);
	CHECK(pool.live_ids.size() == 1);
	CHECK(cache.get_stats().evictions_vram == 3);
	CHECK(pool.double_free_errors == 0);

	// Frame 4: continuous hits keep VRAM strictly within the reduced 1 MiB cap.
	inputs = make_1mib_inputs();
	cache.plan_passes(4, inputs, decisions);
	CHECK(cache.get_vram_bytes() <= cfg.max_vram_bytes);
	CHECK(cache.get_active_slice_count() == 1);
	CHECK(pool.live_ids.size() == 1);
	CHECK(pool.double_free_errors == 0);

	cache.clear();
	CHECK(pool.live_ids.is_empty());
	CHECK(pool.double_free_errors == 0);
}

TEST_CASE("[PositionalShadowAtlasCache] Cache hit counts only draw calls actually saved over full redraw") {
	auto make_batch = [](uint64_t p_key1, uint64_t p_key2, uint32_t p_mirror_spec, uint32_t p_count) {
		Cache::DrawBatch b;
		b.key.key1 = p_key1;
		b.key.key2 = p_key2;
		b.key.mirror_spec = p_mirror_spec;
		b.count = p_count;
		return b;
	};

	// 1) One static + one dynamic instance sharing the exact same batch key -> 0 draws saved.
	{
		LocalVector<Cache::DrawBatch> static_batches;
		static_batches.push_back(make_batch(10, 20, 0, 1));
		LocalVector<Cache::DrawBatch> dynamic_batches;
		dynamic_batches.push_back(make_batch(10, 20, 0, 1));
		CHECK(Cache::compute_saved_draw_calls(static_batches, dynamic_batches) == 0);
	}

	// 2) Mixed workload: key A shared (10 static + 2 dynamic -> 0 saved), keys B & C static-only (-> 2 saved).
	{
		LocalVector<Cache::DrawBatch> static_batches;
		static_batches.push_back(make_batch(10, 20, 0, 10));
		static_batches.push_back(make_batch(11, 20, 0, 4));
		static_batches.push_back(make_batch(12, 21, 1, 2));
		LocalVector<Cache::DrawBatch> dynamic_batches;
		dynamic_batches.push_back(make_batch(10, 20, 0, 2));
		CHECK(Cache::compute_saved_draw_calls(static_batches, dynamic_batches) == 2);
	}

	// 3) Same sort keys but different mirror/lightmap_specular state cannot batch -> 1 draw saved.
	{
		LocalVector<Cache::DrawBatch> static_batches;
		static_batches.push_back(make_batch(10, 20, 0, 1));
		LocalVector<Cache::DrawBatch> dynamic_batches;
		dynamic_batches.push_back(make_batch(10, 20, 1, 1));
		CHECK(Cache::compute_saved_draw_calls(static_batches, dynamic_batches) == 1);
	}

	// 4) MAX_REPEATS overflow boundary: full redraw needs 2 draws, dynamic-only needs 1 -> 1 saved.
	{
		LocalVector<Cache::DrawBatch> static_batches;
		static_batches.push_back(make_batch(10, 20, 0, 100));
		LocalVector<Cache::DrawBatch> dynamic_batches;
		dynamic_batches.push_back(make_batch(10, 20, 0, 100));
		CHECK(Cache::compute_saved_draw_calls(static_batches, dynamic_batches, 128) == 1);
	}

	// 5) End-to-end cache telemetry via plan_passes() + set_slice_static_metrics() + record_hit_dynamic_batches().
	MockTexturePool pool;
	Cache cache;
	Cache::Config cfg;
	cfg.enabled = true;
	cfg.rebuild_budget_slices = 4;
	cfg.rebuild_budget_msec = 0.0f;
	cache.set_config(cfg);
	cache.set_texture_ops(pool.make_ops());

	LocalVector<Cache::PassPlanInput> inputs;
	LocalVector<Cache::PassPlanDecision> decisions;

	// Frame 1: rebuild slice with 2 static batches (key A and key B).
	Cache::PassPlanInput f1 = make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 256);
	const Cache::SliceKey slice_key = f1.desc.key;
	inputs.push_back(std::move(f1));
	cache.plan_passes(1, inputs, decisions);
	REQUIRE(decisions[0].action == Cache::SliceAction::REBUILD_STATIC);

	LocalVector<Cache::DrawBatch> static_batches;
	static_batches.push_back(make_batch(100, 200, 0, 2)); // Key A
	static_batches.push_back(make_batch(101, 200, 0, 1)); // Key B
	cache.set_slice_static_metrics(slice_key, static_batches, 360, 3);
	cache.commit_rebuild(slice_key);

	// Frame 2: cache hit with 1 dynamic instance sharing Key A -> only Key B (1 draw) is actually saved.
	inputs.clear();
	Cache::PassPlanInput f2 = make_spot_input(1, 0, 0, 10, 0.5f, 3, 1, 256);
	f2.defer_hit_draw_accounting = true;
	inputs.push_back(std::move(f2));
	cache.plan_passes(2, inputs, decisions);
	REQUIRE(decisions[0].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(cache.get_stats().static_draws_skipped == 0); // Deferred until dynamic batches are recorded.

	LocalVector<Cache::DrawBatch> dyn_shared_a;
	dyn_shared_a.push_back(make_batch(100, 200, 0, 1));
	CHECK(cache.record_hit_dynamic_batches(slice_key, dyn_shared_a) == 1);
	CHECK(cache.get_stats().static_draws_skipped == 1);

	// Frame 3: cache hit with dynamic instances sharing BOTH Key A and Key B -> 0 draws saved.
	inputs.clear();
	Cache::PassPlanInput f3 = make_spot_input(1, 0, 0, 10, 0.5f, 3, 2, 256);
	f3.defer_hit_draw_accounting = true;
	inputs.push_back(std::move(f3));
	cache.plan_passes(3, inputs, decisions);
	REQUIRE(decisions[0].action == Cache::SliceAction::USE_CACHED_STATIC);

	LocalVector<Cache::DrawBatch> dyn_shared_both;
	dyn_shared_both.push_back(make_batch(100, 200, 0, 1));
	dyn_shared_both.push_back(make_batch(101, 200, 0, 1));
	CHECK(cache.record_hit_dynamic_batches(slice_key, dyn_shared_both) == 0);
	CHECK(cache.get_stats().static_draws_skipped == 1);

	// Frame 4: cache hit with 0 dynamic instances -> both Key A and Key B (2 draws) saved immediately.
	inputs.clear();
	Cache::PassPlanInput f4 = make_spot_input(1, 0, 0, 10, 0.5f, 3, 0, 256);
	f4.defer_hit_draw_accounting = false;
	inputs.push_back(std::move(f4));
	cache.plan_passes(4, inputs, decisions);
	REQUIRE(decisions[0].action == Cache::SliceAction::USE_CACHED_STATIC);
	CHECK(cache.get_stats().static_draws_skipped == 3);

	cache.clear();
	CHECK(pool.live_ids.is_empty());
	CHECK(pool.double_free_errors == 0);
}

} // namespace TestPositionalShadowAtlasCache
