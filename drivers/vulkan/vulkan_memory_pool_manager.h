/**************************************************************************/
/*  vulkan_memory_pool_manager.h                                          */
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

#include "core/os/mutex.h"
#include "core/os/rw_lock.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/safe_refcount.h"
#include "drivers/vulkan/vulkan_memory_pool_policy.h"

#ifdef VULKAN_ENABLED
#ifdef DEBUG_ENABLED
#ifndef _MSC_VER
#define _DEBUG
#endif
#endif
#include <thirdparty/vulkan/vk_mem_alloc.h>
#include <drivers/vulkan/godot_vulkan.h>

class VulkanMemoryPoolManager {
public:
	static constexpr uint32_t INVALID_SLOT = UINT32_MAX;
	typedef void(VKAPI_PTR *SetDeviceMemoryPriorityFn)(VkDevice, VkDeviceMemory, float);

	struct ScopedPoolClassTag {
		VulkanMemoryPoolClass previous = VULKAN_POOL_DEFAULT_FALLBACK;
		explicit ScopedPoolClassTag(VulkanMemoryPoolClass p_class);
		~ScopedPoolClassTag();
	};

private:
	struct PoolSlot {
		// Shared lock held across concurrent VMA alloc/free/stats on this pool;
		// exclusive write_try_lock held by trim_idle_pools() across vmaDestroyPool
		// and vmaBeginDefragmentation..vmaEndDefragmentation + empty-block probe.
		// Lock order (strict DAG): slot->access_lock < pool_mutex < VMA < device_memory_mutex.
		mutable RWLock access_lock;

		VulkanMemoryPoolClass pool_class = VULKAN_POOL_DEFAULT_FALLBACK;
		uint32_t memory_type_index = 0;
		uint32_t heap_index = 0;
		float base_priority = 0.5f;
		bool ignores_buffer_image_granularity = false;
		bool creation_failed = false;

		VmaPool vma_pool = VK_NULL_HANDLE;
		uint64_t live_allocations = 0;
		uint64_t in_flight_ops = 0;
		uint64_t last_activity_frame = 0;
		uint64_t last_defrag_frame = 0;

		uint64_t idle_blocks_released = 0;
		uint64_t idle_bytes_released = 0;
		uint64_t idle_pools_destroyed = 0;
		uint64_t defrag_passes = 0;
		uint64_t defrag_movable_allocations = 0;
		uint64_t defrag_movable_bytes = 0;
	};

	struct TrackedDeviceMemory {
		VkDeviceMemory memory = VK_NULL_HANDLE;
		uint32_t memory_type_index = 0;
		uint64_t size = 0;
		VulkanMemoryPoolClass pool_class = VULKAN_POOL_DEFAULT_FALLBACK;
		float current_priority = 0.5f;
	};

	VulkanMemoryPoolConfig config;
	VmaAllocator allocator = VK_NULL_HANDLE;
	VkDevice vk_device = VK_NULL_HANDLE;
	const VkPhysicalDeviceMemoryProperties *memory_properties = nullptr;
	uint64_t buffer_image_granularity = 1;
	bool ext_memory_budget_supported = false;
	bool ext_memory_priority_supported = false;
	bool ext_pageable_device_local_memory_supported = false;
	bool rebar_supported = false;
	SetDeviceMemoryPriorityFn fn_set_device_memory_priority = nullptr;

	mutable BinaryMutex pool_mutex;
	HashMap<uint64_t, uint32_t> pool_lookup;
	LocalVector<PoolSlot *> pool_slots;
	uint32_t trim_cursor = 0;

	uint64_t current_frame = 0;
	uint64_t total_idle_blocks_released = 0;
	uint64_t total_idle_bytes_released = 0;
	uint64_t total_idle_pools_destroyed = 0;
	uint64_t total_defrag_passes = 0;
	uint64_t total_defrag_movable_allocations = 0;
	uint64_t total_defrag_movable_bytes = 0;

	SafeNumeric<uint64_t> priority_demotions;
	SafeFlag under_soft_budget_pressure;
	SafeFlag under_high_budget_pressure;

	// Leaf mutex strictly for VmaDeviceMemoryCallbacks and vkSetDeviceMemoryPriorityEXT.
	// Never acquires pool_mutex or invokes VMA while held.
	mutable BinaryMutex device_memory_mutex;
	HashMap<uint64_t, TrackedDeviceMemory> tracked_device_memories;
	SafeNumeric<uint64_t> total_vk_device_memory_allocs;
	SafeNumeric<uint64_t> total_vk_device_memory_frees;
	SafeNumeric<uint64_t> total_vk_device_memory_live_bytes;

	static uint64_t _make_pool_key(VulkanMemoryPoolClass p_class, uint32_t p_memory_type_index) {
		return (uint64_t(p_class) << 32) | uint64_t(p_memory_type_index);
	}

	void _refresh_budget_pressure();
	void _update_pageable_residency_priorities(bool p_high_pressure);

public:
	static void VKAPI_PTR on_vma_device_memory_allocate(VmaAllocator p_allocator, uint32_t p_memory_type, VkDeviceMemory p_memory, VkDeviceSize p_size, void *p_user_data);
	static void VKAPI_PTR on_vma_device_memory_free(VmaAllocator p_allocator, uint32_t p_memory_type, VkDeviceMemory p_memory, VkDeviceSize p_size, void *p_user_data);

	void set_config(const VulkanMemoryPoolConfig &p_config);
	const VulkanMemoryPoolConfig &get_config() const { return config; }

	void initialize(
			VmaAllocator p_allocator,
			VkDevice p_device,
			uint64_t p_buffer_image_granularity,
			bool p_ext_memory_budget_supported,
			bool p_ext_memory_priority_supported,
			bool p_ext_pageable_device_local_memory_supported,
			bool p_rebar_supported,
			SetDeviceMemoryPriorityFn p_set_device_memory_priority);

	void shutdown();

	// Acquires a custom pool for allocation and increments its in-flight op count.
	// Returns VK_NULL_HANDLE (with r_slot_index = INVALID_SLOT) if falling back to the default VMA pool.
	VmaPool acquire_pool_for_allocation(VulkanMemoryPoolClass p_pool_class, uint32_t p_memory_type_index, uint32_t &r_slot_index);
	void finish_allocation(uint32_t p_slot_index, bool p_succeeded);

	void begin_free(uint32_t p_slot_index);
	void end_free(uint32_t p_slot_index);

	void begin_frame(uint64_t p_frames_drawn);
	uint64_t trim_idle_pools(bool p_force_immediate = false);

	bool is_under_budget_pressure() const {
		return under_soft_budget_pressure.is_set() || under_high_budget_pressure.is_set();
	}

	bool is_under_high_budget_pressure() const {
		return under_high_budget_pressure.is_set();
	}

	RDD::MemoryAllocatorTelemetry get_telemetry() const;

	VulkanMemoryPoolManager() = default;
	~VulkanMemoryPoolManager();
};

#endif // VULKAN_ENABLED
