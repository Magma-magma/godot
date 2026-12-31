/**************************************************************************/
/*  vulkan_memory_pool_policy.h                                           */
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

#include "servers/rendering/rendering_device_driver.h"

// Lifetime-isolated, bufferImageGranularity-separated VMA 3.x memory pool classes.
// Linear resources (buffers and VK_IMAGE_TILING_LINEAR images) never share a pool
// with optimal images (VK_IMAGE_TILING_OPTIMAL), eliminating bufferImageGranularity
// padding waste and preventing long-lived assets from pinning transient blocks.
enum VulkanMemoryPoolClass : uint32_t {
	VULKAN_POOL_STATIC_BUFFER = 0, // Long-lived GPU vertex/index/uniform/storage/AS buffers (> small threshold).
	VULKAN_POOL_TRANSIENT_BUFFER = 1, // Short-lived dynamic persistent, ReBAR GPU-mappable, or scratch buffers.
	VULKAN_POOL_SMALL_BUFFER = 2, // Small GPU buffers (<= small threshold), isolated from optimal images.
	VULKAN_POOL_STATIC_IMAGE = 3, // Long-lived optimal sampled textures (> small threshold).
	VULKAN_POOL_RENDER_TARGET = 4, // Frame-critical optimal render targets / depth-stencil / VRS attachments.
	VULKAN_POOL_TRANSIENT_IMAGE = 5, // Short-lived transient, discardable, or compute storage optimal images.
	VULKAN_POOL_SMALL_IMAGE = 6, // Small optimal static textures (<= small threshold).
	VULKAN_POOL_UPLOAD_STAGING = 7, // Write-only sequential CPU->GPU upload staging buffers.
	VULKAN_POOL_HOST_READBACK = 8, // CPU readback / download buffers and VK_IMAGE_TILING_LINEAR images.
	VULKAN_POOL_DEFAULT_FALLBACK = 9, // Default VMA pool fallback (when isolated pools are disabled or unavailable).
	VULKAN_POOL_CLASS_COUNT = 10,
};

struct VulkanMemoryPoolConfig {
	static constexpr uint32_t DEFAULT_SMALL_ALLOCATION_MAX_SIZE = 4096u;
	static constexpr uint64_t DEFAULT_PREFERRED_LARGE_HEAP_BLOCK_SIZE = 32ull * 1024ull * 1024ull;
	static constexpr uint64_t DEFAULT_SMALL_POOL_BLOCK_SIZE = 512ull * 1024ull;
	static constexpr uint32_t DEFAULT_IDLE_RELEASE_FRAMES = 120u;
	static constexpr uint32_t MIN_IDLE_RELEASE_FRAMES = 1u;
	static constexpr uint32_t MAX_IDLE_RELEASE_FRAMES = 3600u;
	static constexpr double DEFAULT_FRAGMENTATION_WARNING_THRESHOLD = 1.35;
	static constexpr double DEFAULT_SOFT_BUDGET_PRESSURE_RATIO = 0.80;
	static constexpr double DEFAULT_HIGH_BUDGET_PRESSURE_RATIO = 0.90;
	static constexpr double DEFAULT_BUDGET_HYSTERESIS_DELTA = 0.05;
	static constexpr uint32_t DEFAULT_MAX_POOLS_TRIMMED_PER_FRAME = 2u;
	static constexpr uint32_t DEFAULT_MAX_BLOCKS_RELEASED_PER_FRAME = 4u;
	static constexpr uint64_t DEFAULT_DEFRAG_MAX_BYTES_PER_PASS = 16ull * 1024ull * 1024ull;
	static constexpr uint32_t DEFAULT_DEFRAG_MAX_ALLOCATIONS_PER_PASS = 16u;

	bool isolated_pools_enabled = true;
	uint32_t small_allocation_max_size = DEFAULT_SMALL_ALLOCATION_MAX_SIZE;
	uint64_t preferred_large_heap_block_size = DEFAULT_PREFERRED_LARGE_HEAP_BLOCK_SIZE;
	uint64_t small_pool_block_size = DEFAULT_SMALL_POOL_BLOCK_SIZE;
	uint32_t idle_release_frames = DEFAULT_IDLE_RELEASE_FRAMES;
	double fragmentation_warning_threshold = DEFAULT_FRAGMENTATION_WARNING_THRESHOLD;
	double budget_soft_pressure_ratio = DEFAULT_SOFT_BUDGET_PRESSURE_RATIO;
	double budget_high_pressure_ratio = DEFAULT_HIGH_BUDGET_PRESSURE_RATIO;
	double budget_hysteresis_delta = DEFAULT_BUDGET_HYSTERESIS_DELTA;
	uint32_t max_pools_trimmed_per_frame = DEFAULT_MAX_POOLS_TRIMMED_PER_FRAME;
	uint32_t max_blocks_released_per_frame = DEFAULT_MAX_BLOCKS_RELEASED_PER_FRAME;
	uint64_t defrag_max_bytes_per_pass = DEFAULT_DEFRAG_MAX_BYTES_PER_PASS;
	uint32_t defrag_max_allocations_per_pass = DEFAULT_DEFRAG_MAX_ALLOCATIONS_PER_PASS;
	bool log_telemetry = false;

	void clamp_to_safe_bounds() {
		if (small_allocation_max_size < 256u) {
			small_allocation_max_size = 256u;
		} else if (small_allocation_max_size > 65536u) {
			small_allocation_max_size = 65536u;
		}

		if (preferred_large_heap_block_size != 0) {
			const uint64_t min_block = 8ull * 1024ull * 1024ull;
			const uint64_t max_block = 256ull * 1024ull * 1024ull;
			preferred_large_heap_block_size = CLAMP(preferred_large_heap_block_size, min_block, max_block);
		}

		if (small_pool_block_size != 0) {
			const uint64_t min_small = 256ull * 1024ull;
			const uint64_t max_small = 16ull * 1024ull * 1024ull;
			small_pool_block_size = CLAMP(small_pool_block_size, min_small, max_small);
		}

		idle_release_frames = CLAMP(idle_release_frames, MIN_IDLE_RELEASE_FRAMES, MAX_IDLE_RELEASE_FRAMES);
		fragmentation_warning_threshold = CLAMP(fragmentation_warning_threshold, 1.05, 8.0);
		budget_soft_pressure_ratio = CLAMP(budget_soft_pressure_ratio, 0.50, 0.95);
		budget_high_pressure_ratio = CLAMP(budget_high_pressure_ratio, budget_soft_pressure_ratio + 0.02, 0.99);
		budget_hysteresis_delta = CLAMP(budget_hysteresis_delta, 0.01, 0.20);
		max_pools_trimmed_per_frame = CLAMP(max_pools_trimmed_per_frame, 1u, 16u);
		max_blocks_released_per_frame = CLAMP(max_blocks_released_per_frame, 1u, 32u);
		defrag_max_bytes_per_pass = CLAMP(defrag_max_bytes_per_pass, 1ull * 1024ull * 1024ull, 128ull * 1024ull * 1024ull);
		defrag_max_allocations_per_pass = CLAMP(defrag_max_allocations_per_pass, 1u, 256u);
	}

	static VulkanMemoryPoolConfig load_from_environment_and_settings();
};

// Pure deterministic policy helpers (no Vulkan/OS header dependencies; directly unit-testable).
namespace VulkanMemoryPoolPolicy {

inline const char *get_pool_class_name(VulkanMemoryPoolClass p_class) {
	switch (p_class) {
		case VULKAN_POOL_STATIC_BUFFER:
			return "static_buffer";
		case VULKAN_POOL_TRANSIENT_BUFFER:
			return "transient_buffer";
		case VULKAN_POOL_SMALL_BUFFER:
			return "small_buffer";
		case VULKAN_POOL_STATIC_IMAGE:
			return "static_image";
		case VULKAN_POOL_RENDER_TARGET:
			return "render_target";
		case VULKAN_POOL_TRANSIENT_IMAGE:
			return "transient_image";
		case VULKAN_POOL_SMALL_IMAGE:
			return "small_image";
		case VULKAN_POOL_UPLOAD_STAGING:
			return "upload_staging";
		case VULKAN_POOL_HOST_READBACK:
			return "host_readback";
		case VULKAN_POOL_DEFAULT_FALLBACK:
		default:
			return "default_fallback";
	}
}

inline VulkanMemoryPoolClass classify_buffer_pool(uint64_t p_size, BitField<RDD::BufferUsageBits> p_usage, RDD::MemoryAllocationType p_allocation_type, uint32_t p_small_threshold = VulkanMemoryPoolConfig::DEFAULT_SMALL_ALLOCATION_MAX_SIZE) {
	switch (p_allocation_type) {
		case RDD::MEMORY_ALLOCATION_TYPE_CPU: {
			const bool is_src = p_usage.has_flag(RDD::BUFFER_USAGE_TRANSFER_FROM_BIT);
			const bool is_dst = p_usage.has_flag(RDD::BUFFER_USAGE_TRANSFER_TO_BIT);
			if (is_src && !is_dst) {
				return VULKAN_POOL_UPLOAD_STAGING;
			}
			return VULKAN_POOL_HOST_READBACK;
		}
		case RDD::MEMORY_ALLOCATION_TYPE_GPU_MAPPABLE: {
			return VULKAN_POOL_TRANSIENT_BUFFER;
		}
		case RDD::MEMORY_ALLOCATION_TYPE_GPU:
		default: {
			if (p_usage.has_flag(RDD::BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
				return VULKAN_POOL_TRANSIENT_BUFFER;
			}
			const bool has_static_asset_role =
					p_usage.has_flag(RDD::BUFFER_USAGE_VERTEX_BIT) ||
					p_usage.has_flag(RDD::BUFFER_USAGE_INDEX_BIT) ||
					p_usage.has_flag(RDD::BUFFER_USAGE_TEXEL_BIT) ||
					p_usage.has_flag(RDD::BUFFER_USAGE_UNIFORM_BIT) ||
					p_usage.has_flag(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT) ||
					p_usage.has_flag(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT);
			if (!has_static_asset_role) {
				const bool is_scratch_or_indirect =
						p_usage.has_flag(RDD::BUFFER_USAGE_INDIRECT_BIT) ||
						(p_usage.has_flag(RDD::BUFFER_USAGE_STORAGE_BIT) && p_usage.has_flag(RDD::BUFFER_USAGE_DEVICE_ADDRESS_BIT)) ||
						(p_usage.has_flag(RDD::BUFFER_USAGE_TRANSFER_FROM_BIT) && p_usage.has_flag(RDD::BUFFER_USAGE_TRANSFER_TO_BIT) && !p_usage.has_flag(RDD::BUFFER_USAGE_STORAGE_BIT));
				if (is_scratch_or_indirect) {
					return VULKAN_POOL_TRANSIENT_BUFFER;
				}
			}
			if (p_size <= p_small_threshold) {
				return VULKAN_POOL_SMALL_BUFFER;
			}
			return VULKAN_POOL_STATIC_BUFFER;
		}
	}
}

inline uint64_t estimate_total_texture_bytes(uint64_t p_single_layer_bytes, uint32_t p_array_layers, RDD::TextureSamples p_samples) {
	if (p_single_layer_bytes == 0) {
		return 0;
	}
	const uint64_t layers = MAX(uint64_t(1), uint64_t(p_array_layers));
	const uint32_t sample_shift = (uint32_t(p_samples) < uint32_t(RDD::TEXTURE_SAMPLES_MAX)) ? uint32_t(p_samples) : 0u;
	const uint64_t sample_count = (sample_shift < 31u) ? (uint64_t(1) << sample_shift) : 1ull;

	uint64_t total = (p_single_layer_bytes > UINT64_MAX / layers) ? UINT64_MAX : (p_single_layer_bytes * layers);
	total = (total > UINT64_MAX / sample_count) ? UINT64_MAX : (total * sample_count);
	return total;
}

inline VulkanMemoryPoolClass get_small_pool_fallback_class(VulkanMemoryPoolClass p_class) {
	if (p_class == VULKAN_POOL_SMALL_IMAGE) {
		return VULKAN_POOL_STATIC_IMAGE;
	}
	if (p_class == VULKAN_POOL_SMALL_BUFFER) {
		return VULKAN_POOL_STATIC_BUFFER;
	}
	return p_class;
}

inline VulkanMemoryPoolClass classify_texture_pool(uint64_t p_total_image_size, const RDD::TextureFormat &p_format, uint32_t p_small_threshold = VulkanMemoryPoolConfig::DEFAULT_SMALL_ALLOCATION_MAX_SIZE) {
	if ((p_format.usage_bits & RDD::TEXTURE_USAGE_CPU_READ_BIT) != 0) {
		return VULKAN_POOL_HOST_READBACK;
	}

	if ((p_format.usage_bits & RDD::TEXTURE_USAGE_TRANSIENT_BIT) != 0 || p_format.is_discardable) {
		return VULKAN_POOL_TRANSIENT_IMAGE;
	}

	constexpr uint32_t ATTACHMENT_BITS =
			RDD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT |
			RDD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
			RDD::TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT |
			RDD::TEXTURE_USAGE_INPUT_ATTACHMENT_BIT |
			RDD::TEXTURE_USAGE_VRS_ATTACHMENT_BIT;
	if ((p_format.usage_bits & ATTACHMENT_BITS) != 0) {
		return VULKAN_POOL_RENDER_TARGET;
	}

	if ((p_format.usage_bits & (RDD::TEXTURE_USAGE_STORAGE_BIT | RDD::TEXTURE_USAGE_STORAGE_ATOMIC_BIT)) != 0) {
		return VULKAN_POOL_TRANSIENT_IMAGE;
	}

	if (p_total_image_size <= p_small_threshold) {
		return VULKAN_POOL_SMALL_IMAGE;
	}
	return VULKAN_POOL_STATIC_IMAGE;
}

inline bool is_linear_only_pool(VulkanMemoryPoolClass p_class) {
	switch (p_class) {
		case VULKAN_POOL_STATIC_BUFFER:
		case VULKAN_POOL_TRANSIENT_BUFFER:
		case VULKAN_POOL_SMALL_BUFFER:
		case VULKAN_POOL_UPLOAD_STAGING:
		case VULKAN_POOL_HOST_READBACK:
			return true;
		default:
			return false;
	}
}

inline bool is_optimal_only_pool(VulkanMemoryPoolClass p_class) {
	switch (p_class) {
		case VULKAN_POOL_STATIC_IMAGE:
		case VULKAN_POOL_RENDER_TARGET:
		case VULKAN_POOL_TRANSIENT_IMAGE:
		case VULKAN_POOL_SMALL_IMAGE:
			return true;
		default:
			return false;
	}
}

inline bool should_ignore_buffer_image_granularity(VulkanMemoryPoolClass p_class, uint64_t p_buffer_image_granularity) {
	if (p_buffer_image_granularity <= 1) {
		return false;
	}
	return is_linear_only_pool(p_class) || is_optimal_only_pool(p_class);
}

inline bool is_evictable_under_pressure(VulkanMemoryPoolClass p_class) {
	switch (p_class) {
		case VULKAN_POOL_UPLOAD_STAGING:
		case VULKAN_POOL_HOST_READBACK:
		case VULKAN_POOL_TRANSIENT_BUFFER:
		case VULKAN_POOL_TRANSIENT_IMAGE:
			return true;
		default:
			return false;
	}
}

// Returns VK_EXT_memory_priority residency hint in [0.0, 1.0].
// Strictly residency hint only; NEVER alters visual quality, resolution, mips, or LOD.
inline float get_pool_priority(VulkanMemoryPoolClass p_class, bool p_under_high_pressure = false) {
	switch (p_class) {
		case VULKAN_POOL_RENDER_TARGET:
			return 1.0f;
		case VULKAN_POOL_STATIC_IMAGE:
		case VULKAN_POOL_STATIC_BUFFER:
		case VULKAN_POOL_SMALL_IMAGE:
		case VULKAN_POOL_SMALL_BUFFER:
			return 0.75f;
		case VULKAN_POOL_TRANSIENT_IMAGE:
		case VULKAN_POOL_TRANSIENT_BUFFER:
			return p_under_high_pressure ? 0.25f : 0.50f;
		case VULKAN_POOL_UPLOAD_STAGING:
		case VULKAN_POOL_HOST_READBACK:
			return p_under_high_pressure ? 0.05f : 0.20f;
		case VULKAN_POOL_DEFAULT_FALLBACK:
		default:
			return 0.50f;
	}
}

inline double compute_fragmentation_ratio(uint64_t p_block_bytes, uint64_t p_allocation_bytes) {
	if (p_allocation_bytes == 0) {
		return (p_block_bytes == 0) ? 1.0 : 0.0;
	}
	return double(p_block_bytes) / double(p_allocation_bytes);
}

inline bool is_fragmentation_flagged(uint64_t p_block_bytes, uint64_t p_allocation_bytes, double p_threshold = VulkanMemoryPoolConfig::DEFAULT_FRAGMENTATION_WARNING_THRESHOLD) {
	if (p_allocation_bytes == 0) {
		return p_block_bytes > 0;
	}
	return compute_fragmentation_ratio(p_block_bytes, p_allocation_bytes) > p_threshold;
}

inline uint32_t compute_effective_idle_release_frames(const VulkanMemoryPoolConfig &p_config, bool p_soft_pressure, bool p_high_pressure, bool p_force_immediate) {
	if (p_force_immediate || p_high_pressure) {
		return 0u;
	}
	if (p_soft_pressure) {
		return MIN(p_config.idle_release_frames, 30u);
	}
	return p_config.idle_release_frames;
}

inline bool should_evict_idle_blocks(uint64_t p_frames_idle, uint32_t p_effective_idle_frames, bool p_soft_pressure, bool p_high_pressure, bool p_force_immediate) {
	if (p_force_immediate || p_high_pressure) {
		return true;
	}
	if (p_soft_pressure) {
		return p_frames_idle >= p_effective_idle_frames;
	}
	return p_frames_idle >= p_effective_idle_frames;
}

inline void evaluate_budget_pressure(uint64_t p_usage_bytes, uint64_t p_budget_bytes, const VulkanMemoryPoolConfig &p_config, bool p_was_soft, bool p_was_high, bool &r_soft, bool &r_high) {
	if (p_budget_bytes == 0) {
		r_soft = false;
		r_high = false;
		return;
	}
	const double ratio = double(p_usage_bytes) / double(p_budget_bytes);
	const double soft_enter = p_config.budget_soft_pressure_ratio;
	const double soft_exit = MAX(0.0, soft_enter - p_config.budget_hysteresis_delta);
	const double high_enter = p_config.budget_high_pressure_ratio;
	const double high_exit = MAX(soft_enter, high_enter - p_config.budget_hysteresis_delta);

	r_high = p_was_high ? (ratio >= high_exit) : (ratio >= high_enter);
	r_soft = r_high || (p_was_soft ? (ratio >= soft_exit) : (ratio >= soft_enter));
}

} // namespace VulkanMemoryPoolPolicy
