/**************************************************************************/
/*  pipeline_hash_map_rd.h                                                */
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

#include "core/object/worker_thread_pool.h"
#include "core/os/mutex.h"
#include "core/templates/a_hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_enums.h"

#define PRINT_PIPELINE_COMPILATION_KEYS 0

template <typename Key, typename CreationClass, typename CreationFunction>
class PipelineHashMapRD {
private:
	CreationClass *creation_object = nullptr;
	CreationFunction creation_function = nullptr;
	Mutex *compilations_mutex = nullptr;
	uint32_t *compilations = nullptr;
	// Only the render thread writes the live map. Submissions check it under
	// local_mutex, so a published key can retire from the pending map.
	AHashMap<Key, RID> hash_map;
	LocalVector<Pair<Key, RID>> compiled_queue;
	AHashMap<Key, WorkerThreadPool::TaskID> compilation_tasks;
	Mutex local_mutex;
	bool clearing = false;
	LocalVector<WorkerThreadPool::TaskID> published_tasks;

	void _compile(Key p_key) {
		// Always publish a result, including failures returned by the renderer.
		const RID pipeline = (creation_object->*creation_function)(p_key);
		MutexLock lock(local_mutex);
		compiled_queue.push_back({ p_key, pipeline });
	}

	bool _add_new_pipelines_to_map() {
		MutexLock lock(local_mutex);
		WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
		for (uint32_t i = published_tasks.size(); i > 0; i--) {
			if (pool->is_task_completed(published_tasks[i - 1])) {
				pool->wait_for_task_completion(published_tasks[i - 1]);
				published_tasks.remove_at_unordered(i - 1);
			}
		}
		if (compiled_queue.is_empty()) {
			return false;
		}

		for (const Pair<Key, RID> &pair : compiled_queue) {
			hash_map[pair.first] = pair.second;
			WorkerThreadPool::TaskID task = compilation_tasks.get(pair.first);
			if (task != WorkerThreadPool::INVALID_TASK_ID) {
				if (pool->is_task_completed(task)) {
					pool->wait_for_task_completion(task);
				} else {
					published_tasks.push_back(task);
				}
			}
			compilation_tasks.erase(pair.first);
		}
		compiled_queue.clear();
		if (compilation_tasks.is_empty() && compilation_tasks.get_capacity() > compilation_tasks.INITIAL_CAPACITY) {
			compilation_tasks.reset();
			compiled_queue.reset();
		}

		return true;
	}

	void _wait_for_all_pipelines() {
		LocalVector<WorkerThreadPool::TaskID> tasks_to_wait;
		{
			MutexLock local_lock(local_mutex);
			clearing = true;
			SWAP(tasks_to_wait, published_tasks);
			for (KeyValue<Key, WorkerThreadPool::TaskID> &entry : compilation_tasks) {
				if (entry.value != WorkerThreadPool::INVALID_TASK_ID) {
					tasks_to_wait.push_back(entry.value);
					entry.value = WorkerThreadPool::INVALID_TASK_ID;
				}
			}
		}

		for (WorkerThreadPool::TaskID task_id : tasks_to_wait) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(task_id);
		}
	}

public:
	// Start compilation of a pipeline ahead of time. Source is only used for statistics.
	void compile_pipeline(const Key &p_key, RSE::PipelineSource p_source, bool p_high_priority) {
		DEV_ASSERT((creation_object != nullptr) && (creation_function != nullptr) && "Creation object and function was not set before attempting to compile a pipeline.");

		MutexLock local_lock(local_mutex);
		if (clearing || hash_map.has(p_key) || compilation_tasks.has(p_key)) {
			// Check if the pipeline was already submitted.
			return;
		}

		if (compilations_mutex != nullptr) {
			MutexLock compilations_lock(*compilations_mutex);
			compilations[p_source]++;
		}

#if PRINT_PIPELINE_COMPILATION_KEYS
		String source_name = "UNKNOWN";
		switch (p_source) {
			case RSE::PIPELINE_SOURCE_CANVAS:
				source_name = "CANVAS";
				break;
			case RSE::PIPELINE_SOURCE_MESH:
				source_name = "MESH";
				break;
			case RSE::PIPELINE_SOURCE_SURFACE:
				source_name = "SURFACE";
				break;
			case RSE::PIPELINE_SOURCE_DRAW:
				source_name = "DRAW";
				break;
			case RSE::PIPELINE_SOURCE_SPECIALIZATION:
				source_name = "SPECIALIZATION";
				break;
		}

		print_line("HASH:", p_key.hash(), "SOURCE:", source_name);
#endif

		// Queue a background compilation task.
		WorkerThreadPool::TaskID task_id = WorkerThreadPool::get_singleton()->add_template_task(this, &PipelineHashMapRD::_compile, p_key, p_high_priority, "PipelineCompilation");
		compilation_tasks.insert(p_key, task_id);
	}

	void wait_for_pipeline(const Key &p_key) {
		WorkerThreadPool::TaskID task_id_to_wait = WorkerThreadPool::INVALID_TASK_ID;

		{
			MutexLock local_lock(local_mutex);
			if (WorkerThreadPool::TaskID *task = compilation_tasks.getptr(p_key)) {
				task_id_to_wait = *task;
				*task = WorkerThreadPool::INVALID_TASK_ID;
			}
		}

		if (task_id_to_wait != WorkerThreadPool::INVALID_TASK_ID) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(task_id_to_wait);
		}
	}

	// A deferred draw queues its fallback at the same priority as a blocking
	// request, but lets the caller submit other work before waiting.
	RID get_pipeline(const Key &p_key, bool p_wait_for_compilation, RSE::PipelineSource p_source, bool p_defer_wait = false) {
		if (const RID *pipeline = hash_map.getptr(p_key)) {
			return *pipeline;
		}
		if (_add_new_pipelines_to_map()) {
			if (const RID *pipeline = hash_map.getptr(p_key)) {
				return *pipeline;
			}
		}

		compile_pipeline(p_key, p_source, p_wait_for_compilation);
		if (!p_wait_for_compilation || p_defer_wait) {
			return RID();
		}

		wait_for_pipeline(p_key);
		_add_new_pipelines_to_map();
		if (const RID *pipeline = hash_map.getptr(p_key)) {
			return *pipeline;
		}
		return RID();
	}

	// Delete all cached pipelines. Can stall if background compilation is in progress.
	void clear_pipelines() {
		_wait_for_all_pipelines();
		MutexLock lock(local_mutex);
		_add_new_pipelines_to_map();

		for (const KeyValue<Key, RID> &entry : hash_map) {
			if (entry.value.is_valid()) {
				RD::get_singleton()->free_rid(entry.value);
			}
		}

		hash_map.clear();
		compilation_tasks.clear();
		clearing = false;
	}

	// Set the external pipeline compilations array to increase the counters on every time a pipeline is compiled.
	void set_compilations(uint32_t *p_compilations, Mutex *p_compilations_mutex) {
		compilations = p_compilations;
		compilations_mutex = p_compilations_mutex;
	}

	void set_creation_object_and_function(CreationClass *p_creation_object, CreationFunction p_creation_function) {
		creation_object = p_creation_object;
		creation_function = p_creation_function;
	}

	PipelineHashMapRD() {}

	~PipelineHashMapRD() {
		clear_pipelines();
	}
};
