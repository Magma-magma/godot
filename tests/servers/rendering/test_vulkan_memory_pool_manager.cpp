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

#include "core/os/thread.h"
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

TEST_CASE("[VulkanMemoryPoolManager] VMA compiled Vulkan API version clamping across platforms") {
	constexpr uint32_t v10 = make_vulkan_api_version(1u, 0u, 0u);
	constexpr uint32_t v11 = make_vulkan_api_version(1u, 1u, 0u);
	constexpr uint32_t v12 = make_vulkan_api_version(1u, 2u, 0u);
	constexpr uint32_t v13 = make_vulkan_api_version(1u, 3u, 0u);
	constexpr uint32_t v14 = make_vulkan_api_version(1u, 4u, 0u);

	CHECK(vma_compiled_vulkan_version_to_api_version(1000000u) == v10);
	CHECK(vma_compiled_vulkan_version_to_api_version(1001000u) == v11);
	CHECK(vma_compiled_vulkan_version_to_api_version(1002000u) == v12);
	CHECK(vma_compiled_vulkan_version_to_api_version(1003000u) == v13);
	CHECK(vma_compiled_vulkan_version_to_api_version(1004000u) == v14);
	CHECK(vma_compiled_vulkan_version_to_api_version(0u) == v10);

	// Android non-Volk (VMA_VULKAN_VERSION=1000000) on Vulkan 1.1/1.2/1.3 devices must cap to 1.0.
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 1u, 200u), v12, 1000000u) == v10);
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 3u, 250u), v12, 1000000u) == v10);

	// macOS/iOS non-Volk (VMA_VULKAN_VERSION=1001000) on Vulkan 1.2/1.3 devices must cap to 1.1.
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 2u, 180u), v12, 1001000u) == v11);
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 3u, 280u), v12, 1001000u) == v11);
	// Patch on same minor (1.1.240) strips patch cleanly to 1.1.0.
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 1u, 240u), v12, 1001000u) == v11);

	// Desktop Volk (VMA_VULKAN_VERSION=1003000 / 1004000) respects MIN(device, app).
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 3u, 275u), v12, 1004000u) == v12);
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 1u, 128u), v12, 1004000u) == v11);
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 3u, 275u), v13, 1003000u) == v13);
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 4u, 10u), v14, 1003000u) == v13);

	// Vulkan 1.0 device or zero inputs fall back cleanly to 1.0.
	CHECK(compute_vma_allocator_api_version(make_vulkan_api_version(1u, 0u, 99u), v10, 1004000u) == v10);
	CHECK(compute_vma_allocator_api_version(0u, v12, 1004000u) == v10);
	CHECK(compute_vma_allocator_api_version(v13, 0u, 1004000u) == v10);
}

TEST_CASE("[VulkanMemoryPoolManager] Dedicated-required pool bypass and custom-pool gating") {
	VulkanMemoryPoolConfig cfg;
	cfg.isolated_pools_enabled = true;
	cfg.small_pool_block_size = 512 * KiB;
	cfg.clamp_to_safe_bounds();

	// Fixed-size pools exist ONLY for small_buffer and small_image when isolated pools are enabled.
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_SMALL_BUFFER, cfg) == true);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_SMALL_IMAGE, cfg) == true);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_STATIC_BUFFER, cfg) == false);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_STATIC_IMAGE, cfg) == false);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_RENDER_TARGET, cfg) == false);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_TRANSIENT_IMAGE, cfg) == false);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_TRANSIENT_BUFFER, cfg) == false);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_UPLOAD_STAGING, cfg) == false);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_HOST_READBACK, cfg) == false);
	CHECK(pool_has_explicit_block_size(VULKAN_POOL_DEFAULT_FALLBACK, cfg) == false);

	// Small image/buffer requiring dedicated allocation must bypass fixed-size pool (never hit VMA_ASSERT(0)).
	const VulkanMemoryPoolClass ded_small_img = resolve_pool_class_for_requirements(VULKAN_POOL_SMALL_IMAGE, 4096, true, cfg);
	CHECK(ded_small_img == VULKAN_POOL_STATIC_IMAGE);
	CHECK(pool_has_explicit_block_size(ded_small_img, cfg) == false);

	const VulkanMemoryPoolClass ded_small_buf = resolve_pool_class_for_requirements(VULKAN_POOL_SMALL_BUFFER, 256, true, cfg);
	CHECK(ded_small_buf == VULKAN_POOL_STATIC_BUFFER);
	CHECK(pool_has_explicit_block_size(ded_small_buf, cfg) == false);

	// Small image/buffer whose driver-aligned requirement exceeds small_pool_block_size also bypasses fixed-size pool.
	CHECK(resolve_pool_class_for_requirements(VULKAN_POOL_SMALL_IMAGE, 1 * MiB, false, cfg) == VULKAN_POOL_STATIC_IMAGE);
	CHECK(resolve_pool_class_for_requirements(VULKAN_POOL_SMALL_BUFFER, 1 * MiB, false, cfg) == VULKAN_POOL_STATIC_BUFFER);

	// Non-dedicated small resources fitting inside small_pool_block_size remain in small pools.
	CHECK(resolve_pool_class_for_requirements(VULKAN_POOL_SMALL_IMAGE, 64 * KiB, false, cfg) == VULKAN_POOL_SMALL_IMAGE);
	CHECK(resolve_pool_class_for_requirements(VULKAN_POOL_SMALL_BUFFER, 4096, false, cfg) == VULKAN_POOL_SMALL_BUFFER);

	// Large dedicated-required images/buffers already use blockSize=0 pools and keep their class.
	CHECK(resolve_pool_class_for_requirements(VULKAN_POOL_RENDER_TARGET, 8 * MiB, true, cfg) == VULKAN_POOL_RENDER_TARGET);
	CHECK(resolve_pool_class_for_requirements(VULKAN_POOL_STATIC_IMAGE, 4 * MiB, true, cfg) == VULKAN_POOL_STATIC_IMAGE);
	CHECK(resolve_pool_class_for_requirements(VULKAN_POOL_STATIC_BUFFER, 4 * MiB, true, cfg) == VULKAN_POOL_STATIC_BUFFER);
	CHECK(resolve_pool_class_for_requirements(VULKAN_POOL_TRANSIENT_IMAGE, 8 * MiB, true, cfg) == VULKAN_POOL_TRANSIENT_IMAGE);

	// Custom-pool gating skips memory-type lookups for large classes when isolation is disabled.
	CHECK(uses_custom_pool(false, VULKAN_POOL_SMALL_BUFFER) == true);
	CHECK(uses_custom_pool(false, VULKAN_POOL_SMALL_IMAGE) == true);
	CHECK(uses_custom_pool(false, VULKAN_POOL_STATIC_BUFFER) == false);
	CHECK(uses_custom_pool(false, VULKAN_POOL_STATIC_IMAGE) == false);
	CHECK(uses_custom_pool(false, VULKAN_POOL_RENDER_TARGET) == false);
	CHECK(uses_custom_pool(false, VULKAN_POOL_TRANSIENT_BUFFER) == false);
	CHECK(uses_custom_pool(false, VULKAN_POOL_TRANSIENT_IMAGE) == false);
	CHECK(uses_custom_pool(false, VULKAN_POOL_UPLOAD_STAGING) == false);
	CHECK(uses_custom_pool(false, VULKAN_POOL_HOST_READBACK) == false);
	CHECK(uses_custom_pool(false, VULKAN_POOL_DEFAULT_FALLBACK) == false);

	for (uint32_t i = 0; i < uint32_t(VULKAN_POOL_DEFAULT_FALLBACK); i++) {
		CHECK(uses_custom_pool(true, VulkanMemoryPoolClass(i)) == true);
	}
	CHECK(uses_custom_pool(true, VULKAN_POOL_DEFAULT_FALLBACK) == false);
}

TEST_CASE("[VulkanMemoryPoolManager] Shared default-pool callback tagging and pressure transition synchronization") {
	// Shared default-pool allocations (pool == VK_NULL_HANDLE) and non-isolated allocations MUST tag
	// as VULKAN_POOL_DEFAULT_FALLBACK so shared default blocks are never demoted as class-specific pools.
	CHECK(get_device_memory_callback_tag(VULKAN_POOL_TRANSIENT_BUFFER, false, true) == VULKAN_POOL_DEFAULT_FALLBACK);
	CHECK(get_device_memory_callback_tag(VULKAN_POOL_UPLOAD_STAGING, false, true) == VULKAN_POOL_DEFAULT_FALLBACK);
	CHECK(get_device_memory_callback_tag(VULKAN_POOL_TRANSIENT_IMAGE, true, false) == VULKAN_POOL_DEFAULT_FALLBACK);
	CHECK(get_device_memory_callback_tag(VULKAN_POOL_SMALL_BUFFER, true, false) == VULKAN_POOL_DEFAULT_FALLBACK);
	CHECK(get_device_memory_callback_tag(VULKAN_POOL_TRANSIENT_BUFFER, true, true) == VULKAN_POOL_TRANSIENT_BUFFER);
	CHECK(get_device_memory_callback_tag(VULKAN_POOL_RENDER_TARGET, true, true) == VULKAN_POOL_RENDER_TARGET);
	CHECK(is_evictable_under_pressure(VULKAN_POOL_DEFAULT_FALLBACK) == false);

	struct MockPriorityRecorder {
		BinaryMutex record_mutex;
		HashMap<uint64_t, float> last_priority;
		uint64_t call_count = 0;

		static void set_priority(void *p_ctx, uint64_t p_handle, float p_priority) {
			MockPriorityRecorder *rec = static_cast<MockPriorityRecorder *>(p_ctx);
			MutexLock lock(rec->record_mutex);
			rec->last_priority[p_handle] = p_priority;
			rec->call_count++;
		}
	};

	MockPriorityRecorder recorder;
	VulkanDeviceMemoryPriorityTracker tracker;
	tracker.configure(true, &MockPriorityRecorder::set_priority, &recorder);

	// 1. Register default-fallback, render-target, and transient blocks at normal pressure.
	constexpr uint64_t HANDLE_DEFAULT = 0x1001ull;
	constexpr uint64_t HANDLE_RT = 0x1002ull;
	constexpr uint64_t HANDLE_TRANSIENT = 0x1003ull;
	constexpr uint64_t HANDLE_DURING_HIGH = 0x1004ull;

	tracker.on_allocate(HANDLE_DEFAULT, 0, 32 * MiB, VULKAN_POOL_DEFAULT_FALLBACK);
	tracker.on_allocate(HANDLE_RT, 0, 32 * MiB, VULKAN_POOL_RENDER_TARGET);
	tracker.on_allocate(HANDLE_TRANSIENT, 0, 32 * MiB, VULKAN_POOL_TRANSIENT_BUFFER);
	CHECK(recorder.call_count == 0u);

	// 2. Transition to high pressure: only evictable transient block is demoted; default & RT stay untouched.
	tracker.set_high_pressure(true);
	CHECK(tracker.is_high_pressure() == true);
	CHECK(recorder.last_priority.has(HANDLE_DEFAULT) == false);
	CHECK(recorder.last_priority.has(HANDLE_RT) == false);
	CHECK(recorder.last_priority.has(HANDLE_TRANSIENT) == true);
	CHECK(recorder.last_priority[HANDLE_TRANSIENT] == doctest::Approx(get_pool_priority(VULKAN_POOL_TRANSIENT_BUFFER, true)));
	CHECK(tracker.get_priority_demotions() == 1u);

	// 3. Allocating a new evictable block while high pressure is active immediately demotes it under the same lock.
	tracker.on_allocate(HANDLE_DURING_HIGH, 0, 16 * MiB, VULKAN_POOL_UPLOAD_STAGING);
	CHECK(recorder.last_priority.has(HANDLE_DURING_HIGH) == true);
	CHECK(recorder.last_priority[HANDLE_DURING_HIGH] == doctest::Approx(get_pool_priority(VULKAN_POOL_UPLOAD_STAGING, true)));
	CHECK(tracker.get_priority_demotions() == 2u);

	// 4. Recovery to normal pressure restores both evictable blocks while default & RT remain untouched.
	tracker.set_high_pressure(false);
	CHECK(tracker.is_high_pressure() == false);
	CHECK(recorder.last_priority[HANDLE_TRANSIENT] == doctest::Approx(get_pool_priority(VULKAN_POOL_TRANSIENT_BUFFER, false)));
	CHECK(recorder.last_priority[HANDLE_DURING_HIGH] == doctest::Approx(get_pool_priority(VULKAN_POOL_UPLOAD_STAGING, false)));
	CHECK(recorder.last_priority.has(HANDLE_DEFAULT) == false);
	CHECK(recorder.last_priority.has(HANDLE_RT) == false);

	// 5. Concurrent pressure transition vs block registration stress: no newly registered block can end with stale priority.
	struct WorkerArgs {
		VulkanDeviceMemoryPriorityTracker *tracker = nullptr;
		uint64_t base_handle = 0;
		uint32_t count = 0;
	};

	auto run_concurrent_round = [&](uint64_t p_base_handle, bool p_final_high_pressure) {
		WorkerArgs args;
		args.tracker = &tracker;
		args.base_handle = p_base_handle;
		args.count = 256;

		Thread worker;
		worker.start(
				[](void *p_userdata) {
					WorkerArgs *a = static_cast<WorkerArgs *>(p_userdata);
					for (uint32_t i = 0; i < a->count; i++) {
						a->tracker->on_allocate(a->base_handle + i, 0, 1 * MiB, VULKAN_POOL_TRANSIENT_IMAGE);
					}
				},
				&args);

		for (uint32_t t = 0; t < 200; t++) {
			tracker.set_high_pressure((t & 1u) == 0u);
		}
		tracker.set_high_pressure(p_final_high_pressure);
		worker.wait_to_finish();

		const float expected_priority = get_pool_priority(VULKAN_POOL_TRANSIENT_IMAGE, p_final_high_pressure);
		const float base_priority = get_pool_priority(VULKAN_POOL_TRANSIENT_IMAGE, false);
		for (uint32_t i = 0; i < args.count; i++) {
			const uint64_t h = p_base_handle + i;
			const float *recorded = recorder.last_priority.getptr(h);
			const float effective = (recorded != nullptr) ? *recorded : base_priority;
			CHECK(effective == doctest::Approx(expected_priority));
			tracker.on_free(h, 1 * MiB);
		}
	};

	run_concurrent_round(0x20000ull, true);
	run_concurrent_round(0x30000ull, false);

	tracker.on_free(HANDLE_DEFAULT, 32 * MiB);
	tracker.on_free(HANDLE_RT, 32 * MiB);
	tracker.on_free(HANDLE_TRANSIENT, 32 * MiB);
	tracker.on_free(HANDLE_DURING_HIGH, 16 * MiB);
	CHECK(tracker.get_total_live_bytes() == 0u);
}

} // namespace TestVulkanMemoryPoolManager
