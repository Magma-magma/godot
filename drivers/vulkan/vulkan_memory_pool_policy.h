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

#include "core/math/math_funcs.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/safe_refcount.h"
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

// Vulkan API version encoding matching VK_MAKE_API_VERSION(0, major, minor, patch) without Vulkan headers.
inline constexpr uint32_t make_vulkan_api_version(uint32_t p_major, uint32_t p_minor, uint32_t p_patch = 0u) {
	return (p_major << 22) | (p_minor << 12) | p_patch;
}

inline constexpr uint32_t vma_compiled_vulkan_version_to_api_version(uint32_t p_vma_vulkan_version) {
	const uint32_t major = p_vma_vulkan_version / 1000000u;
	const uint32_t minor = (p_vma_vulkan_version % 1000000u) / 1000u;
	if (major == 0u) {
		return make_vulkan_api_version(1u, 0u, 0u);
	}
	return make_vulkan_api_version(major, minor, 0u);
}

// Caps the VMA allocator API version to the minimum of physical device version, application version,
// and VMA's compile-time VMA_VULKAN_VERSION limit (strip patch since VMA only checks major.minor).
inline constexpr uint32_t compute_vma_allocator_api_version(uint32_t p_device_api_version, uint32_t p_app_api_version, uint32_t p_vma_compiled_version) {
	const uint32_t v10 = make_vulkan_api_version(1u, 0u, 0u);
	const uint32_t device_mm = (p_device_api_version != 0u) ? (p_device_api_version & ~0xFFFu) : v10;
	const uint32_t app_mm = (p_app_api_version != 0u) ? (p_app_api_version & ~0xFFFu) : v10;
	const uint32_t vma_cap = vma_compiled_vulkan_version_to_api_version(p_vma_compiled_version);
	const uint32_t runtime_min = MIN(device_mm, app_mm);
	return MIN(runtime_min, vma_cap);
}

inline bool uses_custom_pool(bool p_isolated_pools_enabled, VulkanMemoryPoolClass p_class) {
	if (p_isolated_pools_enabled) {
		return p_class < VULKAN_POOL_DEFAULT_FALLBACK;
	}
	return p_class == VULKAN_POOL_SMALL_BUFFER || p_class == VULKAN_POOL_SMALL_IMAGE;
}

// Fixed-size custom pools (VmaPoolCreateInfo::blockSize != 0) cannot serve dedicated allocations in VMA.
inline bool pool_has_explicit_block_size(VulkanMemoryPoolClass p_class, const VulkanMemoryPoolConfig &p_config) {
	return p_config.isolated_pools_enabled &&
			p_config.small_pool_block_size != 0 &&
			(p_class == VULKAN_POOL_SMALL_BUFFER || p_class == VULKAN_POOL_SMALL_IMAGE);
}

// Redirects resources that require dedicated allocation or exceed the explicit small-pool block size
// away from fixed-size small pools into auto-block static pools (blockSize == 0) before pool acquisition.
inline VulkanMemoryPoolClass resolve_pool_class_for_requirements(
		VulkanMemoryPoolClass p_class,
		uint64_t p_required_size,
		bool p_requires_dedicated,
		const VulkanMemoryPoolConfig &p_config) {
	if (pool_has_explicit_block_size(p_class, p_config) &&
			(p_requires_dedicated || p_required_size > p_config.small_pool_block_size)) {
		return get_small_pool_fallback_class(p_class);
	}
	return p_class;
}

// Only blocks owned by an isolated custom pool carry class-specific eviction tags;
// shared default-pool blocks (or legacy non-isolated blocks) must stay VULKAN_POOL_DEFAULT_FALLBACK.
inline VulkanMemoryPoolClass get_device_memory_callback_tag(
		VulkanMemoryPoolClass p_class,
		bool p_using_custom_pool,
		bool p_isolated_pools_enabled) {
	if (!p_using_custom_pool || !p_isolated_pools_enabled || p_class >= VULKAN_POOL_DEFAULT_FALLBACK) {
		return VULKAN_POOL_DEFAULT_FALLBACK;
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

// Thread-safe leaf tracker for VkDeviceMemory allocations and VK_EXT_pageable_device_local_memory
// priority transitions. Serializes high-pressure flag transitions and block registration under the
// same leaf mutex so concurrent allocate/free callbacks can never observe stale priority state.
class VulkanDeviceMemoryPriorityTracker {
public:
	typedef void (*PrioritySetterFn)(void *p_ctx, uint64_t p_memory_handle, float p_priority);

private:
	struct TrackedEntry {
		uint64_t memory_handle = 0;
		uint32_t memory_type_index = 0;
		uint64_t size = 0;
		VulkanMemoryPoolClass pool_class = VULKAN_POOL_DEFAULT_FALLBACK;
		float current_priority = 0.5f;
	};

	mutable BinaryMutex mutex;
	HashMap<uint64_t, TrackedEntry> tracked_memories;
	bool pageable_supported = false;
	PrioritySetterFn priority_setter = nullptr;
	void *setter_ctx = nullptr;

	SafeFlag high_budget_pressure;
	SafeNumeric<uint64_t> priority_demotions;
	SafeNumeric<uint64_t> total_allocs;
	SafeNumeric<uint64_t> total_frees;
	SafeNumeric<uint64_t> total_live_bytes;

public:
	void configure(bool p_pageable_supported, PrioritySetterFn p_setter, void *p_ctx) {
		MutexLock lock(mutex);
		pageable_supported = p_pageable_supported && (p_setter != nullptr);
		priority_setter = p_setter;
		setter_ctx = p_ctx;
	}

	void clear() {
		MutexLock lock(mutex);
		tracked_memories.clear();
		pageable_supported = false;
		priority_setter = nullptr;
		setter_ctx = nullptr;
	}

	void on_allocate(uint64_t p_memory_handle, uint32_t p_memory_type_index, uint64_t p_size, VulkanMemoryPoolClass p_pool_class) {
		total_allocs.increment();
		total_live_bytes.add(p_size);

		// VMA passes the custom pool's fixed base priority to VkMemoryPriorityAllocateInfoEXT.
		const float initial_priority = VulkanMemoryPoolPolicy::get_pool_priority(p_pool_class, false);
		float active_priority = initial_priority;

		// Read high_budget_pressure under the same leaf lock that registers the block so either
		// this registration sees a concurrent pressure transition or the transition sweep sees this block.
		MutexLock lock(mutex);
		const bool high_pressure = high_budget_pressure.is_set();
		const float target_priority = VulkanMemoryPoolPolicy::get_pool_priority(p_pool_class, high_pressure);
		if (high_pressure &&
				VulkanMemoryPoolPolicy::is_evictable_under_pressure(p_pool_class) &&
				pageable_supported &&
				priority_setter != nullptr &&
				Math::abs(initial_priority - target_priority) > 0.001f) {
			priority_setter(setter_ctx, p_memory_handle, target_priority);
			active_priority = target_priority;
			if (target_priority < initial_priority) {
				priority_demotions.increment();
			}
		}

		TrackedEntry entry;
		entry.memory_handle = p_memory_handle;
		entry.memory_type_index = p_memory_type_index;
		entry.size = p_size;
		entry.pool_class = p_pool_class;
		entry.current_priority = active_priority;
		tracked_memories[p_memory_handle] = entry;
	}

	void on_free(uint64_t p_memory_handle, uint64_t p_size) {
		total_frees.increment();
		total_live_bytes.sub(p_size);

		MutexLock lock(mutex);
		tracked_memories.erase(p_memory_handle);
	}

	void set_high_pressure(bool p_high_pressure) {
		uint64_t demotions = 0;
		{
			// Hold leaf mutex across flag update and vkSetDeviceMemoryPriorityEXT sweep so
			// on_allocate cannot miss the transition and on_free cannot free a handle mid-sweep.
			MutexLock lock(mutex);
			const bool was_high = high_budget_pressure.is_set();
			if (p_high_pressure == was_high) {
				return;
			}

			if (p_high_pressure) {
				high_budget_pressure.set();
			} else {
				high_budget_pressure.clear();
			}

			if (pageable_supported && priority_setter != nullptr) {
				for (KeyValue<uint64_t, TrackedEntry> &E : tracked_memories) {
					TrackedEntry &entry = E.value;
					if (!VulkanMemoryPoolPolicy::is_evictable_under_pressure(entry.pool_class)) {
						continue;
					}
					const float target_priority = VulkanMemoryPoolPolicy::get_pool_priority(entry.pool_class, p_high_pressure);
					if (Math::abs(entry.current_priority - target_priority) > 0.001f) {
						priority_setter(setter_ctx, entry.memory_handle, target_priority);
						if (target_priority < entry.current_priority) {
							demotions++;
						}
						entry.current_priority = target_priority;
					}
				}
			}
		}

		if (demotions > 0) {
			priority_demotions.add(demotions);
		}
	}

	bool is_high_pressure() const { return high_budget_pressure.is_set(); }
	uint64_t get_priority_demotions() const { return priority_demotions.get(); }
	uint64_t get_total_allocs() const { return total_allocs.get(); }
	uint64_t get_total_frees() const { return total_frees.get(); }
	uint64_t get_total_live_bytes() const { return total_live_bytes.get(); }
};
