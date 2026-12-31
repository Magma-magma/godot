/**************************************************************************/
/*  vulkan_memory_pool_manager.cpp                                        */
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

#include "vulkan_memory_pool_manager.h"

#include "core/config/project_settings.h"
#include "core/os/os.h"

VulkanMemoryPoolConfig VulkanMemoryPoolConfig::load_from_environment_and_settings() {
	VulkanMemoryPoolConfig cfg;

	// Optional ProjectSettings overrides (read only if explicitly set by a project;
	// avoids registering new global defaults that would modify ProjectSettings.xml).
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps != nullptr) {
		if (ps->has_setting("rendering/rendering_device/vulkan/vma_isolated_pools")) {
			cfg.isolated_pools_enabled = bool(ps->get_setting("rendering/rendering_device/vulkan/vma_isolated_pools"));
		}
		if (ps->has_setting("rendering/rendering_device/vulkan/vma_idle_release_frames")) {
			cfg.idle_release_frames = uint32_t(int(ps->get_setting("rendering/rendering_device/vulkan/vma_idle_release_frames")));
		}
		if (ps->has_setting("rendering/rendering_device/vulkan/vma_preferred_block_size_mb")) {
			const int mb = int(ps->get_setting("rendering/rendering_device/vulkan/vma_preferred_block_size_mb"));
			cfg.preferred_large_heap_block_size = mb > 0 ? (uint64_t(mb) * 1024ull * 1024ull) : 0ull;
		}
	}

	// Environment variable overrides (useful for A/B benchmarks, CI, and diagnostics).
	OS *os = OS::get_singleton();
	if (os != nullptr) {
		const String env_isolated = os->get_environment("GODOT_VULKAN_VMA_ISOLATED_POOLS").strip_edges();
		if (!env_isolated.is_empty()) {
			cfg.isolated_pools_enabled = (env_isolated != "0" && env_isolated.to_lower() != "false");
		}
		const String env_idle = os->get_environment("GODOT_VULKAN_VMA_IDLE_RELEASE_FRAMES").strip_edges();
		if (!env_idle.is_empty() && env_idle.is_valid_int()) {
			cfg.idle_release_frames = uint32_t(MAX(1, env_idle.to_int()));
		}
		const String env_block_mb = os->get_environment("GODOT_VULKAN_VMA_BLOCK_SIZE_MB").strip_edges();
		if (!env_block_mb.is_empty() && env_block_mb.is_valid_int()) {
			const int mb = env_block_mb.to_int();
			cfg.preferred_large_heap_block_size = mb > 0 ? (uint64_t(mb) * 1024ull * 1024ull) : 0ull;
		}
		const String env_log = os->get_environment("GODOT_VULKAN_VMA_LOG_TELEMETRY").strip_edges();
		if (!env_log.is_empty()) {
			cfg.log_telemetry = (env_log != "0" && env_log.to_lower() != "false");
		}
	}

	cfg.clamp_to_safe_bounds();
	return cfg;
}

#ifdef VULKAN_ENABLED

namespace {
thread_local VulkanMemoryPoolClass tl_active_pool_class = VULKAN_POOL_DEFAULT_FALLBACK;
} // namespace

VulkanMemoryPoolManager::ScopedPoolClassTag::ScopedPoolClassTag(VulkanMemoryPoolClass p_class) {
	previous = tl_active_pool_class;
	tl_active_pool_class = p_class;
}

VulkanMemoryPoolManager::ScopedPoolClassTag::~ScopedPoolClassTag() {
	tl_active_pool_class = previous;
}

void VKAPI_PTR VulkanMemoryPoolManager::on_vma_device_memory_allocate(VmaAllocator p_allocator, uint32_t p_memory_type, VkDeviceMemory p_memory, VkDeviceSize p_size, void *p_user_data) {
	VulkanMemoryPoolManager *mgr = static_cast<VulkanMemoryPoolManager *>(p_user_data);
	if (mgr == nullptr) {
		return;
	}

	mgr->total_vk_device_memory_allocs.increment();
	mgr->total_vk_device_memory_live_bytes.add(uint64_t(p_size));

	const VulkanMemoryPoolClass pool_class = tl_active_pool_class;
	// VMA passes the custom pool's fixed base priority to VkMemoryPriorityAllocateInfoEXT.
	const float initial_priority = VulkanMemoryPoolPolicy::get_pool_priority(pool_class, false);
	float active_priority = initial_priority;

	const bool high_pressure = mgr->under_high_budget_pressure.is_set();
	const float target_priority = VulkanMemoryPoolPolicy::get_pool_priority(pool_class, high_pressure);

	MutexLock lock(mgr->device_memory_mutex);
	if (high_pressure &&
			VulkanMemoryPoolPolicy::is_evictable_under_pressure(pool_class) &&
			mgr->ext_pageable_device_local_memory_supported &&
			mgr->fn_set_device_memory_priority != nullptr &&
			mgr->vk_device != VK_NULL_HANDLE &&
			Math::abs(initial_priority - target_priority) > 0.001f) {
		mgr->fn_set_device_memory_priority(mgr->vk_device, p_memory, target_priority);
		active_priority = target_priority;
		if (target_priority < initial_priority) {
			mgr->priority_demotions.increment();
		}
	}

	TrackedDeviceMemory tracked;
	tracked.memory = p_memory;
	tracked.memory_type_index = p_memory_type;
	tracked.size = uint64_t(p_size);
	tracked.pool_class = pool_class;
	tracked.current_priority = active_priority;
	mgr->tracked_device_memories[uint64_t(p_memory)] = tracked;
}

void VKAPI_PTR VulkanMemoryPoolManager::on_vma_device_memory_free(VmaAllocator p_allocator, uint32_t p_memory_type, VkDeviceMemory p_memory, VkDeviceSize p_size, void *p_user_data) {
	VulkanMemoryPoolManager *mgr = static_cast<VulkanMemoryPoolManager *>(p_user_data);
	if (mgr == nullptr) {
		return;
	}

	mgr->total_vk_device_memory_frees.increment();
	mgr->total_vk_device_memory_live_bytes.sub(uint64_t(p_size));

	MutexLock lock(mgr->device_memory_mutex);
	mgr->tracked_device_memories.erase(uint64_t(p_memory));
}

void VulkanMemoryPoolManager::set_config(const VulkanMemoryPoolConfig &p_config) {
	config = p_config;
	config.clamp_to_safe_bounds();
}

void VulkanMemoryPoolManager::initialize(
		VmaAllocator p_allocator,
		VkDevice p_device,
		uint64_t p_buffer_image_granularity,
		bool p_ext_memory_budget_supported,
		bool p_ext_memory_priority_supported,
		bool p_ext_pageable_device_local_memory_supported,
		bool p_rebar_supported,
		SetDeviceMemoryPriorityFn p_set_device_memory_priority) {
	allocator = p_allocator;
	vk_device = p_device;
	buffer_image_granularity = MAX(uint64_t(1), p_buffer_image_granularity);
	ext_memory_budget_supported = p_ext_memory_budget_supported;
	ext_memory_priority_supported = p_ext_memory_priority_supported;
	ext_pageable_device_local_memory_supported = p_ext_pageable_device_local_memory_supported && (p_set_device_memory_priority != nullptr);
	rebar_supported = p_rebar_supported;
	fn_set_device_memory_priority = p_set_device_memory_priority;

	if (allocator != VK_NULL_HANDLE) {
		vmaGetMemoryProperties(allocator, &memory_properties);
		_refresh_budget_pressure();
	}

	const uint64_t effective_pref_block = config.isolated_pools_enabled ? config.preferred_large_heap_block_size : 0ull;
	const String summary = vformat(
			"Vulkan VMA 3.3.0 memory pool manager initialized: isolated_pools=%s, preferred_block_mb=%d, idle_release_frames=%d, bufferImageGranularity=%d, VK_EXT_memory_budget=%s, VK_EXT_memory_priority=%s, VK_EXT_pageable_device_local_memory=%s, ReBAR=%s",
			config.isolated_pools_enabled ? "true" : "false",
			int(effective_pref_block / (1024ull * 1024ull)),
			int(config.idle_release_frames),
			int(buffer_image_granularity),
			ext_memory_budget_supported ? "true" : "false",
			ext_memory_priority_supported ? "true" : "false",
			ext_pageable_device_local_memory_supported ? "true" : "false",
			rebar_supported ? "true" : "false");
	if (config.log_telemetry) {
		print_line(summary);
	} else {
		print_verbose(summary);
	}
}

void VulkanMemoryPoolManager::shutdown() {
	LocalVector<VmaPool> pools_to_destroy;
	{
		MutexLock lock(pool_mutex);
		for (uint32_t i = 0; i < pool_slots.size(); i++) {
			PoolSlot *slot = pool_slots[i];
			if (slot->vma_pool != VK_NULL_HANDLE) {
				pools_to_destroy.push_back(slot->vma_pool);
				slot->vma_pool = VK_NULL_HANDLE;
			}
			memdelete(slot);
		}
		pool_slots.clear();
		pool_lookup.clear();
	}

	if (allocator != VK_NULL_HANDLE) {
		for (VmaPool pool : pools_to_destroy) {
			vmaDestroyPool(allocator, pool);
		}
	}

	{
		MutexLock lock(device_memory_mutex);
		tracked_device_memories.clear();
	}

	allocator = VK_NULL_HANDLE;
	vk_device = VK_NULL_HANDLE;
	memory_properties = nullptr;
	fn_set_device_memory_priority = nullptr;
}

VmaPool VulkanMemoryPoolManager::acquire_pool_for_allocation(VulkanMemoryPoolClass p_pool_class, uint32_t p_memory_type_index, uint32_t &r_slot_index) {
	r_slot_index = INVALID_SLOT;
	if (allocator == VK_NULL_HANDLE || memory_properties == nullptr || p_memory_type_index >= memory_properties->memoryTypeCount) {
		return VK_NULL_HANDLE;
	}

	// When isolated pools are disabled, preserve Godot's legacy small-object pool path for <= small_allocation_max_size
	// and fall back to VMA default pool for everything else.
	if (!config.isolated_pools_enabled) {
		if (p_pool_class != VULKAN_POOL_SMALL_BUFFER && p_pool_class != VULKAN_POOL_SMALL_IMAGE) {
			return VK_NULL_HANDLE;
		}
		// Legacy behavior merges small buffers & images into one pool per memory type.
		p_pool_class = VULKAN_POOL_DEFAULT_FALLBACK;
	} else if (p_pool_class == VULKAN_POOL_DEFAULT_FALLBACK || p_pool_class >= VULKAN_POOL_CLASS_COUNT) {
		return VK_NULL_HANDLE;
	}

	const uint64_t key = _make_pool_key(p_pool_class, p_memory_type_index);

	// Step 1: Locate or allocate the stable PoolSlot pointer under pool_mutex, then release
	// pool_mutex BEFORE acquiring slot->access_lock (strict lock order: slot->access_lock < pool_mutex).
	uint32_t slot_idx = INVALID_SLOT;
	PoolSlot *slot = nullptr;
	{
		MutexLock lock(pool_mutex);
		if (const uint32_t *existing = pool_lookup.getptr(key)) {
			slot_idx = *existing;
			slot = pool_slots[slot_idx];
		} else {
			slot = memnew(PoolSlot);
			slot->pool_class = p_pool_class;
			slot->memory_type_index = p_memory_type_index;
			slot->heap_index = memory_properties->memoryTypes[p_memory_type_index].heapIndex;
			slot->base_priority = VulkanMemoryPoolPolicy::get_pool_priority(p_pool_class, false);
			slot->ignores_buffer_image_granularity = config.isolated_pools_enabled &&
					VulkanMemoryPoolPolicy::should_ignore_buffer_image_granularity(p_pool_class, buffer_image_granularity);
			slot->last_activity_frame = current_frame;
			slot_idx = pool_slots.size();
			pool_slots.push_back(slot);
			pool_lookup[key] = slot_idx;
		}
	}

	// Step 2: Take shared read lock on slot->access_lock (held until finish_allocation()).
	// Excludes trim_idle_pools() exclusive write_try_lock across vmaDestroyPool / defragmentation.
	slot->access_lock.read_lock();

	VmaPool result_pool = VK_NULL_HANDLE;
	{
		MutexLock lock(pool_mutex);
		if (slot->vma_pool == VK_NULL_HANDLE && !slot->creation_failed) {
			VmaPoolCreateInfo pci = {};
			pci.memoryTypeIndex = p_memory_type_index;
			pci.flags = slot->ignores_buffer_image_granularity ? VMA_POOL_CREATE_IGNORE_BUFFER_IMAGE_GRANULARITY_BIT : 0;
			if (config.isolated_pools_enabled && (p_pool_class == VULKAN_POOL_SMALL_BUFFER || p_pool_class == VULKAN_POOL_SMALL_IMAGE)) {
				// All allocations routed here are <= small_allocation_max_size (<= 64 KiB),
				// so a compact explicit block size avoids holding multi-megabyte slabs for tiny objects.
				pci.blockSize = config.small_pool_block_size;
			} else {
				// Auto block sizing scales up gradually to preferredLargeHeapBlockSize and supports dedicated allocations.
				pci.blockSize = 0;
			}
			pci.minBlockCount = 0;
			pci.maxBlockCount = SIZE_MAX;
			pci.priority = slot->base_priority;
			pci.minAllocationAlignment = 0;
			pci.pMemoryAllocateNext = nullptr;

			VmaPool pool = VK_NULL_HANDLE;
			VkResult res = vmaCreatePool(allocator, &pci, &pool);
			if (res == VK_SUCCESS && pool != VK_NULL_HANDLE) {
				vmaSetPoolName(allocator, pool, VulkanMemoryPoolPolicy::get_pool_class_name(p_pool_class));
				slot->vma_pool = pool;
				print_verbose(vformat("Vulkan VMA: Created pool '%s' (memType=%d, heap=%d, priority=%.2f, ignoreGranularity=%s)",
						VulkanMemoryPoolPolicy::get_pool_class_name(p_pool_class),
						int(p_memory_type_index),
						int(slot->heap_index),
						slot->base_priority,
						slot->ignores_buffer_image_granularity ? "true" : "false"));
			} else {
				slot->creation_failed = true;
				WARN_PRINT(vformat("Vulkan VMA: Failed to create custom pool '%s' for memory type %d (VkResult %d); falling back to default VMA pool.",
						VulkanMemoryPoolPolicy::get_pool_class_name(p_pool_class), int(p_memory_type_index), int(res)));
			}
		}

		if (slot->vma_pool != VK_NULL_HANDLE) {
			slot->in_flight_ops++;
			result_pool = slot->vma_pool;
		}
	}

	if (result_pool == VK_NULL_HANDLE) {
		slot->access_lock.read_unlock();
		return VK_NULL_HANDLE;
	}

	r_slot_index = slot_idx;
	return result_pool;
}

void VulkanMemoryPoolManager::finish_allocation(uint32_t p_slot_index, bool p_succeeded) {
	if (p_slot_index == INVALID_SLOT) {
		return;
	}
	PoolSlot *slot = nullptr;
	{
		MutexLock lock(pool_mutex);
		if (p_slot_index >= pool_slots.size()) {
			return;
		}
		slot = pool_slots[p_slot_index];
		if (slot->in_flight_ops > 0) {
			slot->in_flight_ops--;
		}
		slot->last_activity_frame = current_frame;
		if (p_succeeded) {
			slot->live_allocations++;
		}
	}
	slot->access_lock.read_unlock();
}

void VulkanMemoryPoolManager::begin_free(uint32_t p_slot_index) {
	if (p_slot_index == INVALID_SLOT) {
		return;
	}
	PoolSlot *slot = nullptr;
	{
		MutexLock lock(pool_mutex);
		if (p_slot_index >= pool_slots.size()) {
			return;
		}
		slot = pool_slots[p_slot_index];
	}
	// Shared read lock held until end_free(); prevents trim_idle_pools() exclusive defrag/destroy races.
	slot->access_lock.read_lock();
	{
		MutexLock lock(pool_mutex);
		slot->in_flight_ops++;
	}
}

void VulkanMemoryPoolManager::end_free(uint32_t p_slot_index) {
	if (p_slot_index == INVALID_SLOT) {
		return;
	}
	PoolSlot *slot = nullptr;
	{
		MutexLock lock(pool_mutex);
		if (p_slot_index >= pool_slots.size()) {
			return;
		}
		slot = pool_slots[p_slot_index];
		if (slot->in_flight_ops > 0) {
			slot->in_flight_ops--;
		}
		if (slot->live_allocations > 0) {
			slot->live_allocations--;
		}
		slot->last_activity_frame = current_frame;
	}
	slot->access_lock.read_unlock();
}

void VulkanMemoryPoolManager::_refresh_budget_pressure() {
	if (allocator == VK_NULL_HANDLE || memory_properties == nullptr) {
		return;
	}

	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
	vmaGetHeapBudgets(allocator, budgets);

	const bool was_soft = under_soft_budget_pressure.is_set();
	const bool was_high = under_high_budget_pressure.is_set();
	bool any_soft = false;
	bool any_high = false;

	for (uint32_t i = 0; i < memory_properties->memoryHeapCount; i++) {
		const bool is_device_local = (memory_properties->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
		if (!is_device_local) {
			continue;
		}
		bool heap_soft = false;
		bool heap_high = false;
		VulkanMemoryPoolPolicy::evaluate_budget_pressure(budgets[i].usage, budgets[i].budget, config, was_soft, was_high, heap_soft, heap_high);
		any_soft = any_soft || heap_soft;
		any_high = any_high || heap_high;
	}

	if (any_soft) {
		under_soft_budget_pressure.set();
	} else {
		under_soft_budget_pressure.clear();
	}

	if (any_high) {
		under_high_budget_pressure.set();
	} else {
		under_high_budget_pressure.clear();
	}

	if (any_high != was_high) {
		_update_pageable_residency_priorities(any_high);
	}
}

void VulkanMemoryPoolManager::_update_pageable_residency_priorities(bool p_high_pressure) {
	if (!ext_pageable_device_local_memory_supported || fn_set_device_memory_priority == nullptr || vk_device == VK_NULL_HANDLE) {
		return;
	}

	uint64_t demotions = 0;
	{
		// Hold leaf mutex across vkSetDeviceMemoryPriorityEXT so on_vma_device_memory_free
		// (which runs strictly before vkFreeMemory) cannot free any VkDeviceMemory concurrently.
		MutexLock lock(device_memory_mutex);
		for (KeyValue<uint64_t, TrackedDeviceMemory> &E : tracked_device_memories) {
			TrackedDeviceMemory &tracked = E.value;
			if (!VulkanMemoryPoolPolicy::is_evictable_under_pressure(tracked.pool_class)) {
				continue;
			}
			const float target_priority = VulkanMemoryPoolPolicy::get_pool_priority(tracked.pool_class, p_high_pressure);
			if (Math::abs(tracked.current_priority - target_priority) > 0.001f) {
				fn_set_device_memory_priority(vk_device, tracked.memory, target_priority);
				if (target_priority < tracked.current_priority) {
					demotions++;
				}
				tracked.current_priority = target_priority;
			}
		}
	}

	if (demotions > 0) {
		priority_demotions.add(demotions);
	}
}

void VulkanMemoryPoolManager::begin_frame(uint64_t p_frames_drawn) {
	if (allocator == VK_NULL_HANDLE) {
		return;
	}

	{
		MutexLock lock(pool_mutex);
		current_frame = p_frames_drawn;
	}

	// Required by VMA 3.x to refresh VK_EXT_memory_budget once per frame instead of on every allocation.
	vmaSetCurrentFrameIndex(allocator, uint32_t(p_frames_drawn & 0xffffffffu));
	_refresh_budget_pressure();

	if (config.isolated_pools_enabled) {
		trim_idle_pools(false);
	}
}

uint64_t VulkanMemoryPoolManager::trim_idle_pools(bool p_force_immediate) {
	if (allocator == VK_NULL_HANDLE || !config.isolated_pools_enabled) {
		return 0;
	}

	if (p_force_immediate) {
		_refresh_budget_pressure();
	}

	const bool soft_pressure = under_soft_budget_pressure.is_set();
	const bool high_pressure = under_high_budget_pressure.is_set();
	const uint32_t effective_idle_frames = VulkanMemoryPoolPolicy::compute_effective_idle_release_frames(config, soft_pressure, high_pressure, p_force_immediate);
	const uint32_t pool_trim_budget = p_force_immediate ? UINT32_MAX : config.max_pools_trimmed_per_frame;
	const uint32_t block_release_budget = p_force_immediate ? UINT32_MAX : config.max_blocks_released_per_frame;

	uint64_t total_bytes_released = 0;
	uint32_t pools_trimmed = 0;
	uint32_t blocks_released = 0;

	LocalVector<PoolSlot *> slots_snapshot;
	uint32_t start_cursor = 0;
	{
		MutexLock lock(pool_mutex);
		slots_snapshot = pool_slots;
		start_cursor = trim_cursor;
	}
	const uint32_t slot_count = slots_snapshot.size();
	if (slot_count == 0) {
		return 0;
	}

	for (uint32_t step = 0; step < slot_count && pools_trimmed < pool_trim_budget && blocks_released < block_release_budget; step++) {
		const uint32_t idx = (start_cursor + step) % slot_count;
		PoolSlot *slot = slots_snapshot[idx];

		// Non-blocking exclusive lock on this slot: skips busy pools without stalling worker threads,
		// and guarantees zero concurrent alloc/free/stats races across vmaDestroyPool and
		// vmaBeginDefragmentation..vmaEndDefragmentation (whose SortByFreeSize/pMoves are not thread-safe vs alloc/free).
		if (!slot->access_lock.write_try_lock()) {
			continue;
		}

		VmaPool pool_handle = VK_NULL_HANDLE;
		uint64_t live_allocs = 0;
		uint64_t frames_idle = 0;
		uint64_t frames_since_defrag = 0;
		uint32_t mem_type = 0;
		VulkanMemoryPoolClass pool_class = VULKAN_POOL_DEFAULT_FALLBACK;
		uint64_t frame_now = 0;
		{
			MutexLock lock(pool_mutex);
			DEV_ASSERT(slot->in_flight_ops == 0);
			pool_handle = slot->vma_pool;
			live_allocs = slot->live_allocations;
			frame_now = current_frame;
			frames_idle = (frame_now >= slot->last_activity_frame) ? (frame_now - slot->last_activity_frame) : 0;
			frames_since_defrag = (frame_now >= slot->last_defrag_frame) ? (frame_now - slot->last_defrag_frame) : UINT64_MAX;
			mem_type = slot->memory_type_index;
			pool_class = slot->pool_class;
		}

		if (pool_handle == VK_NULL_HANDLE) {
			slot->access_lock.write_unlock();
			continue;
		}

		const bool idle_evict_ready = VulkanMemoryPoolPolicy::should_evict_idle_blocks(
				frames_idle, effective_idle_frames, soft_pressure, high_pressure, p_force_immediate);

		// Path 1: Completely empty custom pool with lingering VMA hysteresis block(s).
		if (live_allocs == 0) {
			if (idle_evict_ready) {
				VmaStatistics stats = {};
				vmaGetPoolStatistics(allocator, pool_handle, &stats);
				if (stats.allocationCount == 0 && stats.blockCount > 0) {
					vmaDestroyPool(allocator, pool_handle);
					{
						MutexLock lock(pool_mutex);
						slot->vma_pool = VK_NULL_HANDLE;
						slot->idle_blocks_released += stats.blockCount;
						slot->idle_bytes_released += stats.blockBytes;
						slot->idle_pools_destroyed++;
						total_idle_blocks_released += stats.blockCount;
						total_idle_bytes_released += stats.blockBytes;
						total_idle_pools_destroyed++;
					}
					total_bytes_released += stats.blockBytes;
					blocks_released += stats.blockCount;
					pools_trimmed++;
				}
			}
			slot->access_lock.write_unlock();
			continue;
		}

		// Path 2: Non-empty pool with >1 blocks.
		// Evict lingering empty tail blocks ONLY after the idle window (or under pressure/force)
		// so back-to-back streaming bursts reuse hysteresis blocks without vkAllocateMemory thrash.
		const uint64_t defrag_cooldown = p_force_immediate ? 0 : MAX(uint64_t(30), uint64_t(effective_idle_frames) / 2);
		if (!idle_evict_ready || frames_since_defrag < defrag_cooldown) {
			slot->access_lock.write_unlock();
			continue;
		}

		VmaStatistics stats_before = {};
		vmaGetPoolStatistics(allocator, pool_handle, &stats_before);
		if (stats_before.blockCount <= 1) {
			slot->access_lock.write_unlock();
			continue;
		}

		uint64_t movable_count = 0;
		uint64_t movable_bytes = 0;
		bool ran_defrag_pass = false;
		bool moves_found = false;

		// 1. Run a bounded VMA 3.x fast defragmentation pass under exclusive slot lock:
		//    - Sorts block vector by free size so any empty block sits at m_Blocks.back().
		//    - Measures bounded movable candidates/bytes within maxBytesPerPass / maxAllocationsPerPass.
		//    - Marks live allocations IGNORE so bound RenderingDevice descriptor sets / BDA remain valid.
		VmaDefragmentationInfo defrag_info = {};
		defrag_info.flags = VMA_DEFRAGMENTATION_FLAG_ALGORITHM_FAST_BIT;
		defrag_info.pool = pool_handle;
		defrag_info.maxBytesPerPass = config.defrag_max_bytes_per_pass;
		defrag_info.maxAllocationsPerPass = config.defrag_max_allocations_per_pass;
		VmaDefragmentationContext defrag_ctx = VK_NULL_HANDLE;
		if (vmaBeginDefragmentation(allocator, &defrag_info, &defrag_ctx) == VK_SUCCESS) {
			ran_defrag_pass = true;
			VmaDefragmentationPassMoveInfo pass_info = {};
			VkResult pass_res = vmaBeginDefragmentationPass(allocator, defrag_ctx, &pass_info);
			if (pass_res == VK_INCOMPLETE && pass_info.moveCount > 0) {
				moves_found = true;
				for (uint32_t m = 0; m < pass_info.moveCount; m++) {
					VmaAllocationInfo src_info = {};
					vmaGetAllocationInfo(allocator, pass_info.pMoves[m].srcAllocation, &src_info);
					movable_count++;
					movable_bytes += src_info.size;
					pass_info.pMoves[m].operation = VMA_DEFRAGMENTATION_MOVE_OPERATION_IGNORE;
				}
				vmaEndDefragmentationPass(allocator, defrag_ctx, &pass_info);
			}
			vmaEndDefragmentation(allocator, defrag_ctx, nullptr);
		}

		// If IGNORE reordered immovable blocks, re-sort so any empty block is guaranteed at m_Blocks.back().
		if (moves_found) {
			VmaDefragmentationContext sort_ctx = VK_NULL_HANDLE;
			if (vmaBeginDefragmentation(allocator, &defrag_info, &sort_ctx) == VK_SUCCESS) {
				vmaEndDefragmentation(allocator, sort_ctx, nullptr);
			}
		}

		// 2. Evict any lingering empty tail block(s) without allocating new VkDeviceMemory:
		//    A 16-byte NEVER_ALLOCATE + MIN_MEMORY suballocation lands in the fullest non-empty block;
		//    freeing it triggers VMA's built-in hadEmptyBlockBeforeFree empty-block deletion (vkFreeMemory).
		VmaStatistics stats_cur = {};
		vmaGetPoolStatistics(allocator, pool_handle, &stats_cur);
		uint32_t probe_freed_blocks = 0;
		while (stats_cur.blockCount > 1 && (blocks_released + probe_freed_blocks) < block_release_budget) {
			VkMemoryRequirements probe_req = {};
			probe_req.size = 16;
			probe_req.alignment = 16;
			probe_req.memoryTypeBits = (1u << mem_type);

			VmaAllocationCreateInfo probe_ci = {};
			probe_ci.pool = pool_handle;
			probe_ci.flags = VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT | VMA_ALLOCATION_CREATE_STRATEGY_MIN_MEMORY_BIT;
			if (pool_class == VULKAN_POOL_UPLOAD_STAGING) {
				probe_ci.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
			} else if (pool_class == VULKAN_POOL_HOST_READBACK) {
				probe_ci.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
			}

			VmaAllocation probe_alloc = VK_NULL_HANDLE;
			if (vmaAllocateMemory(allocator, &probe_req, &probe_ci, &probe_alloc, nullptr) != VK_SUCCESS) {
				break;
			}
			vmaFreeMemory(allocator, probe_alloc);

			VmaStatistics stats_next = {};
			vmaGetPoolStatistics(allocator, pool_handle, &stats_next);
			if (stats_next.blockCount >= stats_cur.blockCount) {
				break;
			}
			probe_freed_blocks += (stats_cur.blockCount - stats_next.blockCount);
			stats_cur = stats_next;
		}

		const uint32_t freed_blocks = (stats_before.blockCount > stats_cur.blockCount) ? (stats_before.blockCount - stats_cur.blockCount) : 0u;
		const uint64_t freed_bytes = (stats_before.blockBytes > stats_cur.blockBytes) ? (stats_before.blockBytes - stats_cur.blockBytes) : 0ull;

		{
			MutexLock lock(pool_mutex);
			slot->last_defrag_frame = frame_now;
			if (ran_defrag_pass) {
				slot->defrag_passes++;
				slot->defrag_movable_allocations = movable_count;
				slot->defrag_movable_bytes = movable_bytes;
				total_defrag_passes++;
				total_defrag_movable_allocations += movable_count;
				total_defrag_movable_bytes += movable_bytes;
			}
			if (freed_blocks > 0) {
				slot->idle_blocks_released += freed_blocks;
				slot->idle_bytes_released += freed_bytes;
				total_idle_blocks_released += freed_blocks;
				total_idle_bytes_released += freed_bytes;
			}
		}

		slot->access_lock.write_unlock();

		if (freed_blocks > 0) {
			total_bytes_released += freed_bytes;
			blocks_released += freed_blocks;
		}
		pools_trimmed++;
	}

	{
		MutexLock lock(pool_mutex);
		if (!pool_slots.is_empty()) {
			trim_cursor = (trim_cursor + MAX(1u, pools_trimmed)) % pool_slots.size();
		}
	}

	return total_bytes_released;
}

RDD::MemoryAllocatorTelemetry VulkanMemoryPoolManager::get_telemetry() const {
	RDD::MemoryAllocatorTelemetry telemetry;
	telemetry.api_name = "Vulkan";
	telemetry.allocator_version = "VMA 3.3.0";
	telemetry.isolated_pools_enabled = config.isolated_pools_enabled;
	telemetry.ext_memory_budget_supported = ext_memory_budget_supported;
	telemetry.ext_memory_priority_supported = ext_memory_priority_supported;
	telemetry.ext_pageable_device_local_memory_supported = ext_pageable_device_local_memory_supported;
	telemetry.rebar_supported = rebar_supported;
	telemetry.buffer_image_granularity = buffer_image_granularity;
	telemetry.preferred_large_heap_block_size = config.isolated_pools_enabled ? config.preferred_large_heap_block_size : 0ull;
	telemetry.idle_release_frames = config.idle_release_frames;
	telemetry.fragmentation_threshold = config.fragmentation_warning_threshold;
	telemetry.under_soft_budget_pressure = under_soft_budget_pressure.is_set();
	telemetry.under_high_budget_pressure = under_high_budget_pressure.is_set();
	telemetry.total_vk_device_memory_allocs = total_vk_device_memory_allocs.get();
	telemetry.total_vk_device_memory_frees = total_vk_device_memory_frees.get();
	telemetry.total_vk_device_memory_live_bytes = total_vk_device_memory_live_bytes.get();

	if (allocator == VK_NULL_HANDLE || memory_properties == nullptr) {
		return telemetry;
	}

	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
	vmaGetHeapBudgets(allocator, budgets);

	telemetry.heaps.resize(memory_properties->memoryHeapCount);
	for (uint32_t i = 0; i < memory_properties->memoryHeapCount; i++) {
		RDD::MemoryHeapTelemetry heap;
		heap.heap_index = i;
		heap.device_local = (memory_properties->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
		heap.heap_size_bytes = memory_properties->memoryHeaps[i].size;
		heap.vma_block_bytes = budgets[i].statistics.blockBytes;
		heap.vma_allocation_bytes = budgets[i].statistics.allocationBytes;
		heap.vma_block_count = budgets[i].statistics.blockCount;
		heap.vma_allocation_count = budgets[i].statistics.allocationCount;
		heap.budget_bytes = budgets[i].budget;
		heap.usage_bytes = budgets[i].usage;
		heap.usage_ratio = (heap.budget_bytes > 0) ? (double(heap.usage_bytes) / double(heap.budget_bytes)) : 0.0;
		heap.fragmentation_ratio = VulkanMemoryPoolPolicy::compute_fragmentation_ratio(heap.vma_block_bytes, heap.vma_allocation_bytes);
		heap.fragmentation_flagged = VulkanMemoryPoolPolicy::is_fragmentation_flagged(heap.vma_block_bytes, heap.vma_allocation_bytes, config.fragmentation_warning_threshold);
		VulkanMemoryPoolPolicy::evaluate_budget_pressure(
				heap.usage_bytes, heap.budget_bytes, config,
				telemetry.under_soft_budget_pressure, telemetry.under_high_budget_pressure,
				heap.over_soft_budget, heap.over_high_budget);
		telemetry.heaps.write[i] = heap;

		telemetry.total_block_bytes += heap.vma_block_bytes;
		telemetry.total_allocation_bytes += heap.vma_allocation_bytes;
		telemetry.total_block_count += heap.vma_block_count;
		telemetry.total_allocation_count += heap.vma_allocation_count;
	}

	telemetry.total_fragmentation_ratio = VulkanMemoryPoolPolicy::compute_fragmentation_ratio(telemetry.total_block_bytes, telemetry.total_allocation_bytes);
	telemetry.total_fragmentation_flagged = VulkanMemoryPoolPolicy::is_fragmentation_flagged(telemetry.total_block_bytes, telemetry.total_allocation_bytes, config.fragmentation_warning_threshold);

	LocalVector<PoolSlot *> slots_snapshot;
	{
		MutexLock lock(pool_mutex);
		telemetry.current_frame = current_frame;
		telemetry.total_idle_blocks_released = total_idle_blocks_released;
		telemetry.total_idle_bytes_released = total_idle_bytes_released;
		telemetry.total_idle_pools_destroyed = total_idle_pools_destroyed;
		telemetry.total_defrag_passes = total_defrag_passes;
		telemetry.total_defrag_movable_allocations = total_defrag_movable_allocations;
		telemetry.total_defrag_movable_bytes = total_defrag_movable_bytes;
		telemetry.priority_demotions = priority_demotions.get();
		slots_snapshot = pool_slots;
	}

	telemetry.pools.resize(slots_snapshot.size());
	for (uint32_t i = 0; i < slots_snapshot.size(); i++) {
		const PoolSlot *slot = slots_snapshot[i];
		RWLockRead slot_guard(slot->access_lock);

		RDD::MemoryPoolTelemetry pt;
		VmaPool pool_handle = VK_NULL_HANDLE;
		{
			MutexLock lock(pool_mutex);
			pt.name = VulkanMemoryPoolPolicy::get_pool_class_name(slot->pool_class);
			pt.pool_class = uint32_t(slot->pool_class);
			pt.memory_type_index = slot->memory_type_index;
			pt.heap_index = slot->heap_index;
			pt.priority = slot->base_priority;
			pt.ignores_buffer_image_granularity = slot->ignores_buffer_image_granularity;
			pool_handle = slot->vma_pool;
			pt.active = (pool_handle != VK_NULL_HANDLE);
			pt.idle_frames = (current_frame >= slot->last_activity_frame) ? (current_frame - slot->last_activity_frame) : 0;
			pt.idle_blocks_released = slot->idle_blocks_released;
			pt.idle_bytes_released = slot->idle_bytes_released;
			pt.idle_pools_destroyed = slot->idle_pools_destroyed;
			pt.defrag_passes = slot->defrag_passes;
			pt.defrag_movable_allocations = slot->defrag_movable_allocations;
			pt.defrag_movable_bytes = slot->defrag_movable_bytes;
		}

		if (pool_handle != VK_NULL_HANDLE) {
			VmaStatistics stats = {};
			vmaGetPoolStatistics(allocator, pool_handle, &stats);
			pt.block_count = stats.blockCount;
			pt.allocation_count = stats.allocationCount;
			pt.block_bytes = stats.blockBytes;
			pt.allocation_bytes = stats.allocationBytes;
			pt.unused_bytes = (stats.blockBytes >= stats.allocationBytes) ? (stats.blockBytes - stats.allocationBytes) : 0;
		}

		pt.fragmentation_ratio = VulkanMemoryPoolPolicy::compute_fragmentation_ratio(pt.block_bytes, pt.allocation_bytes);
		pt.fragmentation_flagged = VulkanMemoryPoolPolicy::is_fragmentation_flagged(pt.block_bytes, pt.allocation_bytes, config.fragmentation_warning_threshold);
		if (pt.fragmentation_flagged) {
			telemetry.flagged_pool_count++;
		}

		telemetry.pools.write[i] = pt;
	}

	return telemetry;
}

VulkanMemoryPoolManager::~VulkanMemoryPoolManager() {
	shutdown();
}

#endif // VULKAN_ENABLED
