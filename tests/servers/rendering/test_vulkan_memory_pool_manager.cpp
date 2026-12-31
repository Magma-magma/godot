/**************************************************************************/
/*  test_vulkan_memory_pool_manager.cpp                                   */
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

TEST_FORCE_LINK(test_vulkan_memory_pool_manager)

#include "drivers/vulkan/vulkan_memory_pool_policy.h"

namespace TestVulkanMemoryPoolManager {

using namespace VulkanMemoryPoolPolicy;

constexpr uint64_t KiB = 1024ull;
constexpr uint64_t MiB = 1024ull * 1024ull;
constexpr uint64_t GiB = 1024ull * 1024ull * 1024ull;

TEST_CASE("[VulkanMemoryPoolManager] Buffer lifetime and staging classification") {
	// Write-only CPU -> GPU upload staging.
	CHECK(classify_buffer_pool(4 * MiB, RDD::BUFFER_USAGE_TRANSFER_FROM_BIT, RDD::MEMORY_ALLOCATION_TYPE_CPU) == VULKAN_POOL_UPLOAD_STAGING);

	// CPU readback / download staging and bidirectional CPU buffers.
	CHECK(classify_buffer_pool(4 * MiB, RDD::BUFFER_USAGE_TRANSFER_TO_BIT, RDD::MEMORY_ALLOCATION_TYPE_CPU) == VULKAN_POOL_HOST_READBACK);
	CHECK(classify_buffer_pool(64 * KiB, RDD::BUFFER_USAGE_TRANSFER_FROM_BIT | RDD::BUFFER_USAGE_TRANSFER_TO_BIT, RDD::MEMORY_ALLOCATION_TYPE_CPU) == VULKAN_POOL_HOST_READBACK);

	// Dynamic persistent and ReBAR GPU-mappable buffers go to transient buffer pool.
	CHECK(classify_buffer_pool(64 * KiB, RDD::BUFFER_USAGE_UNIFORM_BIT | RDD::BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_TRANSIENT_BUFFER);
	CHECK(classify_buffer_pool(512, RDD::BUFFER_USAGE_STORAGE_BIT | RDD::BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_TRANSIENT_BUFFER);
	CHECK(classify_buffer_pool(2 * MiB, RDD::BUFFER_USAGE_STORAGE_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU_MAPPABLE) == VULKAN_POOL_TRANSIENT_BUFFER);

	// Indirect / RT scratch / pure transfer GPU buffers isolate into transient buffer pool.
	CHECK(classify_buffer_pool(1 * MiB, RDD::BUFFER_USAGE_INDIRECT_BIT | RDD::BUFFER_USAGE_STORAGE_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_TRANSIENT_BUFFER);
	CHECK(classify_buffer_pool(16 * MiB, RDD::BUFFER_USAGE_STORAGE_BIT | RDD::BUFFER_USAGE_DEVICE_ADDRESS_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_TRANSIENT_BUFFER);

	// Static/streamed GPU geometry, uniforms, storage, and AS storage buffers isolate into static/small buffer pools.
	CHECK(classify_buffer_pool(2 * MiB, RDD::BUFFER_USAGE_VERTEX_BIT | RDD::BUFFER_USAGE_TRANSFER_TO_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_STATIC_BUFFER);
	CHECK(classify_buffer_pool(1 * MiB, RDD::BUFFER_USAGE_INDEX_BIT | RDD::BUFFER_USAGE_TRANSFER_TO_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_STATIC_BUFFER);
	CHECK(classify_buffer_pool(512 * KiB, RDD::BUFFER_USAGE_STORAGE_BIT | RDD::BUFFER_USAGE_TRANSFER_TO_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_STATIC_BUFFER);
	CHECK(classify_buffer_pool(8 * MiB, RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT | RDD::BUFFER_USAGE_DEVICE_ADDRESS_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_STATIC_BUFFER);
	CHECK(classify_buffer_pool(2048, RDD::BUFFER_USAGE_UNIFORM_BIT | RDD::BUFFER_USAGE_TRANSFER_TO_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_SMALL_BUFFER);
	CHECK(classify_buffer_pool(4096, RDD::BUFFER_USAGE_STORAGE_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_SMALL_BUFFER);
	CHECK(classify_buffer_pool(4097, RDD::BUFFER_USAGE_STORAGE_BIT, RDD::MEMORY_ALLOCATION_TYPE_GPU) == VULKAN_POOL_STATIC_BUFFER);
}

TEST_CASE("[VulkanMemoryPoolManager] Texture lifetime and tiling classification") {
	RDD::TextureFormat fmt;
	fmt.width = 1024;
	fmt.height = 1024;

	// Long-lived static / streamed sampled texture.
	fmt.usage_bits = RDD::TEXTURE_USAGE_SAMPLING_BIT | RDD::TEXTURE_USAGE_CAN_UPDATE_BIT | RDD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	CHECK(classify_texture_pool(4 * MiB, fmt) == VULKAN_POOL_STATIC_IMAGE);
	CHECK(classify_texture_pool(2048, fmt) == VULKAN_POOL_SMALL_IMAGE);

	// Frame-critical render targets (color, depth, VRS) isolate into render target pool.
	fmt.usage_bits = RDD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RDD::TEXTURE_USAGE_SAMPLING_BIT;
	CHECK(classify_texture_pool(8 * MiB, fmt) == VULKAN_POOL_RENDER_TARGET);
	fmt.usage_bits = RDD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RDD::TEXTURE_USAGE_SAMPLING_BIT;
	CHECK(classify_texture_pool(8 * MiB, fmt) == VULKAN_POOL_RENDER_TARGET);
	fmt.usage_bits = RDD::TEXTURE_USAGE_VRS_ATTACHMENT_BIT;
	CHECK(classify_texture_pool(64 * KiB, fmt) == VULKAN_POOL_RENDER_TARGET);

	// Transient, discardable, and compute storage optimal images isolate into transient image pool.
	fmt.usage_bits = RDD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RDD::TEXTURE_USAGE_TRANSIENT_BIT;
	CHECK(classify_texture_pool(8 * MiB, fmt) == VULKAN_POOL_TRANSIENT_IMAGE);

	fmt.usage_bits = RDD::TEXTURE_USAGE_SAMPLING_BIT | RDD::TEXTURE_USAGE_STORAGE_BIT;
	CHECK(classify_texture_pool(4 * MiB, fmt) == VULKAN_POOL_TRANSIENT_IMAGE);

	fmt.usage_bits = RDD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
	fmt.is_discardable = true;
	CHECK(classify_texture_pool(4 * MiB, fmt) == VULKAN_POOL_TRANSIENT_IMAGE);
	fmt.is_discardable = false;

	// CPU-readable textures use VK_IMAGE_TILING_LINEAR and isolate into linear host pool.
	fmt.usage_bits = RDD::TEXTURE_USAGE_CPU_READ_BIT | RDD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	CHECK(classify_texture_pool(4 * MiB, fmt) == VULKAN_POOL_HOST_READBACK);
}

TEST_CASE("[VulkanMemoryPoolManager] Multi-layer array, cubemap array, MSAA texture size estimation and small-pool fallback") {
	// Single-layer 16x16 RGBA8 stays small (1024 B <= 4096 B).
	RDD::TextureFormat fmt;
	fmt.width = 16;
	fmt.height = 16;
	fmt.array_layers = 1;
	fmt.samples = RDD::TEXTURE_SAMPLES_1;
	fmt.usage_bits = RDD::TEXTURE_USAGE_SAMPLING_BIT | RDD::TEXTURE_USAGE_CAN_UPDATE_BIT;
	const uint64_t small_1layer = estimate_total_texture_bytes(16 * 16 * 4, fmt.array_layers, fmt.samples);
	CHECK(small_1layer == 1024ull);
	CHECK(classify_texture_pool(small_1layer, fmt) == VULKAN_POOL_SMALL_IMAGE);

	// 32x32 RGBA8 2D_ARRAY with 256 layers (1 MiB total) must NOT route to small_image.
	fmt.width = 32;
	fmt.height = 32;
	fmt.texture_type = RDD::TEXTURE_TYPE_2D_ARRAY;
	fmt.array_layers = 256;
	const uint64_t arr_256 = estimate_total_texture_bytes(32 * 32 * 4, fmt.array_layers, fmt.samples);
	CHECK(arr_256 == 1 * MiB);
	CHECK(classify_texture_pool(arr_256, fmt) == VULKAN_POOL_STATIC_IMAGE);

	// 32x32 RGBA8 2D_ARRAY with 32 layers (128 KiB total) must route to static_image.
	fmt.array_layers = 32;
	const uint64_t arr_32 = estimate_total_texture_bytes(32 * 32 * 4, fmt.array_layers, fmt.samples);
	CHECK(arr_32 == 128 * KiB);
	CHECK(classify_texture_pool(arr_32, fmt) == VULKAN_POOL_STATIC_IMAGE);

	// 16x16 RGBA32F CUBE_ARRAY with 132 layers (22 cubemaps, 528 KiB total) must route to static_image.
	fmt.width = 16;
	fmt.height = 16;
	fmt.texture_type = RDD::TEXTURE_TYPE_CUBE_ARRAY;
	fmt.array_layers = 132;
	const uint64_t cube_arr_132 = estimate_total_texture_bytes(16 * 16 * 16, fmt.array_layers, fmt.samples);
	CHECK(cube_arr_132 == 528 * KiB);
	CHECK(classify_texture_pool(cube_arr_132, fmt) == VULKAN_POOL_STATIC_IMAGE);

	// 32x32 RGBA8 4x MSAA sampled image (16 KiB total) must route to static_image.
	fmt.width = 32;
	fmt.height = 32;
	fmt.texture_type = RDD::TEXTURE_TYPE_2D;
	fmt.array_layers = 1;
	fmt.samples = RDD::TEXTURE_SAMPLES_4;
	const uint64_t msaa_4x = estimate_total_texture_bytes(32 * 32 * 4, fmt.array_layers, fmt.samples);
	CHECK(msaa_4x == 16 * KiB);
	CHECK(classify_texture_pool(msaa_4x, fmt) == VULKAN_POOL_STATIC_IMAGE);

	// Zero layers clamps to 1 layer; zero bytes stays 0; huge products saturate without wraparound.
	CHECK(estimate_total_texture_bytes(1024, 0, RDD::TEXTURE_SAMPLES_1) == 1024ull);
	CHECK(estimate_total_texture_bytes(0, 256, RDD::TEXTURE_SAMPLES_8) == 0ull);
	CHECK(estimate_total_texture_bytes(UINT64_MAX / 4, 8, RDD::TEXTURE_SAMPLES_1) == UINT64_MAX);
	CHECK(estimate_total_texture_bytes(UINT64_MAX / 2, 1, RDD::TEXTURE_SAMPLES_4) == UINT64_MAX);

	// Small-pool overflow fallback maps strictly to the matching static auto-block pool class.
	CHECK(get_small_pool_fallback_class(VULKAN_POOL_SMALL_IMAGE) == VULKAN_POOL_STATIC_IMAGE);
	CHECK(get_small_pool_fallback_class(VULKAN_POOL_SMALL_BUFFER) == VULKAN_POOL_STATIC_BUFFER);
	CHECK(get_small_pool_fallback_class(VULKAN_POOL_STATIC_IMAGE) == VULKAN_POOL_STATIC_IMAGE);
	CHECK(get_small_pool_fallback_class(VULKAN_POOL_RENDER_TARGET) == VULKAN_POOL_RENDER_TARGET);
}

TEST_CASE("[VulkanMemoryPoolManager] Strict bufferImageGranularity linear vs optimal separation") {
	for (uint32_t i = 0; i < uint32_t(VULKAN_POOL_DEFAULT_FALLBACK); i++) {
		const VulkanMemoryPoolClass pool_class = VulkanMemoryPoolClass(i);
		const bool linear = is_linear_only_pool(pool_class);
		const bool optimal = is_optimal_only_pool(pool_class);

		// Every dedicated pool must be strictly linear-only OR strictly optimal-only, never both and never mixed.
		CHECK(linear != optimal);

		// When bufferImageGranularity > 1, every dedicated pool safely ignores granularity padding.
		CHECK(should_ignore_buffer_image_granularity(pool_class, 4096) == true);
		CHECK(should_ignore_buffer_image_granularity(pool_class, 65536) == true);
		CHECK(should_ignore_buffer_image_granularity(pool_class, 1) == false);
	}

	CHECK(is_linear_only_pool(VULKAN_POOL_DEFAULT_FALLBACK) == false);
	CHECK(is_optimal_only_pool(VULKAN_POOL_DEFAULT_FALLBACK) == false);
	CHECK(should_ignore_buffer_image_granularity(VULKAN_POOL_DEFAULT_FALLBACK, 65536) == false);
}

TEST_CASE("[VulkanMemoryPoolManager] WDDM memory priority hierarchy and pressure demotion") {
	const float rt_normal = get_pool_priority(VULKAN_POOL_RENDER_TARGET, false);
	const float rt_pressure = get_pool_priority(VULKAN_POOL_RENDER_TARGET, true);
	const float static_img_normal = get_pool_priority(VULKAN_POOL_STATIC_IMAGE, false);
	const float static_img_pressure = get_pool_priority(VULKAN_POOL_STATIC_IMAGE, true);
	const float static_buf_normal = get_pool_priority(VULKAN_POOL_STATIC_BUFFER, false);
	const float transient_normal = get_pool_priority(VULKAN_POOL_TRANSIENT_IMAGE, false);
	const float transient_pressure = get_pool_priority(VULKAN_POOL_TRANSIENT_IMAGE, true);
	const float staging_normal = get_pool_priority(VULKAN_POOL_UPLOAD_STAGING, false);
	const float staging_pressure = get_pool_priority(VULKAN_POOL_UPLOAD_STAGING, true);

	// Strict priority ordering: render targets > core static assets > transient > staging/readback.
	CHECK(rt_normal > static_img_normal);
	CHECK(static_img_normal == doctest::Approx(static_buf_normal));
	CHECK(static_img_normal > transient_normal);
	CHECK(transient_normal > staging_normal);

	// All priorities remain valid Vulkan [0.0, 1.0] floats.
	CHECK(rt_normal <= 1.0f);
	CHECK(staging_pressure >= 0.0f);

	// Under high pressure, frame-critical render targets and static core assets stay pinned;
	// only evictable transient/staging pools reduce residency priority hints.
	CHECK(rt_pressure == doctest::Approx(rt_normal));
	CHECK(static_img_pressure == doctest::Approx(static_img_normal));
	CHECK(transient_pressure < transient_normal);
	CHECK(staging_pressure < staging_normal);
	CHECK(is_evictable_under_pressure(VULKAN_POOL_RENDER_TARGET) == false);
	CHECK(is_evictable_under_pressure(VULKAN_POOL_STATIC_IMAGE) == false);
	CHECK(is_evictable_under_pressure(VULKAN_POOL_STATIC_BUFFER) == false);
	CHECK(is_evictable_under_pressure(VULKAN_POOL_UPLOAD_STAGING) == true);
	CHECK(is_evictable_under_pressure(VULKAN_POOL_HOST_READBACK) == true);
	CHECK(is_evictable_under_pressure(VULKAN_POOL_TRANSIENT_IMAGE) == true);
	CHECK(is_evictable_under_pressure(VULKAN_POOL_TRANSIENT_BUFFER) == true);
}

TEST_CASE("[VulkanMemoryPoolManager] Fragmentation ratio telemetry and > 1.35 flagging") {
	// Empty pool with zero blocks is healthy.
	CHECK(compute_fragmentation_ratio(0, 0) == doctest::Approx(1.0));
	CHECK(is_fragmentation_flagged(0, 0, 1.35) == false);

	// Empty pool still holding lingering VkDeviceMemory block(s) is flagged for idle release.
	CHECK(compute_fragmentation_ratio(64 * MiB, 0) == doctest::Approx(0.0));
	CHECK(is_fragmentation_flagged(64 * MiB, 0, 1.35) == true);

	// Exact boundary at 1.35 is not flagged; anything strictly above 1.35 is flagged.
	CHECK(compute_fragmentation_ratio(135 * MiB, 100 * MiB) == doctest::Approx(1.35));
	CHECK(is_fragmentation_flagged(135 * MiB, 100 * MiB, 1.35) == false);
	CHECK(is_fragmentation_flagged(136 * MiB, 100 * MiB, 1.35) == true);
	CHECK(is_fragmentation_flagged(256 * MiB, 100 * MiB, 1.35) == true);
	CHECK(is_fragmentation_flagged(64 * MiB, 60 * MiB, 1.35) == false);
}

TEST_CASE("[VulkanMemoryPoolManager] Budget pressure hysteresis and idle release threshold scaling") {
	VulkanMemoryPoolConfig cfg;
	cfg.idle_release_frames = 120;
	cfg.budget_soft_pressure_ratio = 0.80;
	cfg.budget_high_pressure_ratio = 0.90;
	cfg.budget_hysteresis_delta = 0.05;
	cfg.clamp_to_safe_bounds();

	bool soft = false;
	bool high = false;

	// Below soft threshold -> normal idle release window (120 frames).
	evaluate_budget_pressure(7 * GiB, 10 * GiB, cfg, soft, high, soft, high);
	CHECK(soft == false);
	CHECK(high == false);
	CHECK(compute_effective_idle_release_frames(cfg, soft, high, false) == 120u);

	// Crosses 80% -> soft pressure compresses idle wait to <= 30 frames.
	evaluate_budget_pressure(81 * 100 * MiB, 100 * 100 * MiB, cfg, soft, high, soft, high);
	CHECK(soft == true);
	CHECK(high == false);
	CHECK(compute_effective_idle_release_frames(cfg, soft, high, false) == 30u);

	// Drops slightly to 78% -> hysteresis keeps soft pressure active until < 75%.
	evaluate_budget_pressure(78 * 100 * MiB, 100 * 100 * MiB, cfg, soft, high, soft, high);
	CHECK(soft == true);
	CHECK(high == false);

	// Crosses 90% -> high pressure triggers immediate (0-frame) idle block release.
	evaluate_budget_pressure(92 * 100 * MiB, 100 * 100 * MiB, cfg, soft, high, soft, high);
	CHECK(soft == true);
	CHECK(high == true);
	CHECK(compute_effective_idle_release_frames(cfg, soft, high, false) == 0u);

	// Drops to 87% -> hysteresis keeps high pressure until < 85%.
	evaluate_budget_pressure(87 * 100 * MiB, 100 * 100 * MiB, cfg, soft, high, soft, high);
	CHECK(soft == true);
	CHECK(high == true);

	// Drops to 70% -> clears both soft and high pressure.
	evaluate_budget_pressure(70 * 100 * MiB, 100 * 100 * MiB, cfg, soft, high, soft, high);
	CHECK(soft == false);
	CHECK(high == false);

	// Force immediate always yields 0 frames even without pressure.
	CHECK(compute_effective_idle_release_frames(cfg, false, false, true) == 0u);

	// Anti-thrash idle eviction gate: active churn (< idle window, no pressure) must not evict prematurely.
	CHECK(should_evict_idle_blocks(10, 120, false, false, false) == false);
	CHECK(should_evict_idle_blocks(119, 120, false, false, false) == false);
	CHECK(should_evict_idle_blocks(120, 120, false, false, false) == true);
	CHECK(should_evict_idle_blocks(15, 30, true, false, false) == false);
	CHECK(should_evict_idle_blocks(30, 30, true, false, false) == true);
	CHECK(should_evict_idle_blocks(0, 0, true, true, false) == true);
	CHECK(should_evict_idle_blocks(0, 120, false, false, true) == true);
}

TEST_CASE("[VulkanMemoryPoolManager] Config safety bounds clamping") {
	VulkanMemoryPoolConfig cfg;
	cfg.small_allocation_max_size = 16;
	cfg.preferred_large_heap_block_size = 1 * MiB;
	cfg.small_pool_block_size = 1024;
	cfg.idle_release_frames = 0;
	cfg.fragmentation_warning_threshold = 0.5;
	cfg.budget_soft_pressure_ratio = 0.10;
	cfg.budget_high_pressure_ratio = 0.10;
	cfg.max_pools_trimmed_per_frame = 0;
	cfg.max_blocks_released_per_frame = 999;
	cfg.clamp_to_safe_bounds();

	CHECK(cfg.small_allocation_max_size == 256u);
	CHECK(cfg.preferred_large_heap_block_size == 8 * MiB);
	CHECK(cfg.small_pool_block_size == 256 * KiB);
	CHECK(cfg.idle_release_frames == VulkanMemoryPoolConfig::MIN_IDLE_RELEASE_FRAMES);
	CHECK(cfg.fragmentation_warning_threshold >= 1.05);
	CHECK(cfg.budget_soft_pressure_ratio == doctest::Approx(0.50));
	CHECK(cfg.budget_high_pressure_ratio > cfg.budget_soft_pressure_ratio);
	CHECK(cfg.max_pools_trimmed_per_frame == 1u);
	CHECK(cfg.max_blocks_released_per_frame == 32u);
}

} // namespace TestVulkanMemoryPoolManager
