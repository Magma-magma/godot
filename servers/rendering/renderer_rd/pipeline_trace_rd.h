#pragma once

#include "core/os/os.h"
#include "core/os/mutex.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "servers/rendering/rendering_server_enums.h"

#include <atomic>

// One record per actual compilation. The identifier follows a full-key lookup
// through the worker and its single waiter, never a hash-only lookup.
class PipelineTraceRD {
public:
	struct Draw {
		uint64_t frame = 0;
		uint32_t mesh = 0, surface = 0, material = 0;
	};
	struct Record {
		uint64_t queued = 0, started = 0, completed = 0, published = 0;
		uint64_t wait_begin = 0, wait_end = 0, specialize_us = 0, driver_us = 0;
		uint64_t shader = 0, vertex = 0, framebuffer = 0;
		uint32_t pass = 0, flags = 0, primitive = 0, cull = 0, wireframe = 0, uber = 0;
		uint32_t spec0 = 0, spec1 = 0, spec2 = 0;
		int source = -1, waiter = -1;
		bool valid = false;
		Draw origin;
		Draw draw;
	};

private:
	static inline Mutex mutex;
	static inline LocalVector<Record> records;
	static inline thread_local Record *current = nullptr;
	static inline bool enabled = false;
	static inline uint32_t dropped = 0;
	static inline std::atomic<uint64_t> ready[RSE::PIPELINE_SOURCE_MAX] = {};
	static inline std::atomic<uint64_t> pending[RSE::PIPELINE_SOURCE_MAX] = {};
	static inline std::atomic<uint64_t> failed[RSE::PIPELINE_SOURCE_MAX] = {};
	static inline std::atomic<uint64_t> skipped_mesh_surfaces = 0;

public:
	static void initialize();
	static void finish();
	static thread_local Draw origin;
	static void count_skipped_surfaces(uint32_t p_count) {
		skipped_mesh_surfaces.fetch_add(p_count, std::memory_order_relaxed);
	}
	static void hit(int p_source, const RID *p_cached) {
		if (!p_cached) {
			pending[p_source].fetch_add(1, std::memory_order_relaxed);
		} else if (p_cached->is_valid()) {
			ready[p_source].fetch_add(1, std::memory_order_relaxed);
		} else {
			failed[p_source].fetch_add(1, std::memory_order_relaxed);
		}
	}
	static _FORCE_INLINE_ bool active() { return enabled; }
	static _FORCE_INLINE_ uint64_t now() { return OS::get_singleton()->get_ticks_usec(); }
	static _FORCE_INLINE_ Record *worker() { return current; }
	static uint32_t enqueue(int p_source);
	static void publish(uint32_t p_job);
	static void waited(uint32_t p_job, int p_source, uint64_t p_start, uint64_t p_end, const Draw &p_draw);

	// A pool worker can execute a second job while waiting for a dependency.
	class Compilation {
		Record *previous;
		uint32_t job;

	public:
		Compilation(uint32_t p_job, Record &p_record);
		~Compilation();
	};
};
