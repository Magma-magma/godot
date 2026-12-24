#include "jolt_collision_trace.h"

#ifdef WINDOWS_ENABLED
#include "core/io/file_access.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/os/thread.h"

#include <windows.h>

namespace {
struct Sample {
	uint64_t usec;
	uint64_t cycles;
	uint64_t reasons;
	uint32_t switches;
	uint32_t probe_usec;
	int32_t event;
	int32_t value;
};
static_assert(sizeof(Sample) == 40);

constexpr int CAPACITY = 256 * 1024;
Sample *samples = nullptr;
int written = 0;
HANDLE dispatch = nullptr;
bool failed = false;
} // namespace

void JoltCollisionTrace::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start"), &JoltCollisionTrace::start);
	ClassDB::bind_method(D_METHOD("bake_mesh", "rid"), &JoltCollisionTrace::bake_mesh);
	ClassDB::bind_method(D_METHOD("prepare_mesh", "rid", "key", "blob", "pin"), &JoltCollisionTrace::prepare_mesh);
	ClassDB::bind_method(D_METHOD("release_meshes"), &JoltCollisionTrace::release_meshes);
	ClassDB::bind_method(D_METHOD("mark", "event", "value"), &JoltCollisionTrace::mark);
}

bool JoltCollisionTrace::start() {
	if (!Thread::is_main_thread() || samples || OS::get_singleton()->get_environment("WI_JOLT_TRACE").is_empty()) {
		return false;
	}
	if (EnableThreadProfiling(GetCurrentThread(), THREAD_PROFILING_FLAG_DISPATCH, 0, &dispatch) != ERROR_SUCCESS) {
		return false;
	}
	samples = memnew_arr(Sample, CAPACITY);
	memset(samples, 0, sizeof(Sample) * CAPACITY);
	record(1, GetCurrentThreadId());
	OS::get_singleton()->delay_usec(20000);
	record(2, GetCurrentThreadId());
	return !failed;
}

void JoltCollisionTrace::mark(int p_event, int p_value) {
	record(p_event, p_value);
}

bool JoltCollisionTrace::active() {
	return Thread::is_main_thread() && samples && !failed;
}

void JoltCollisionTrace::record(int p_event, int p_value) {
	if (!active()) {
		return;
	}
	if (written == CAPACITY) {
		failed = true;
		return;
	}
	OS *os = OS::get_singleton();
	Sample &sample = samples[written++];
	PERFORMANCE_DATA data = {};
	data.Size = sizeof(data);
	data.Version = PERFORMANCE_DATA_VERSION;
	sample.usec = os->get_ticks_usec();
	if (ReadThreadProfilingData(dispatch, READ_THREAD_PROFILING_FLAG_DISPATCHING, &data) != ERROR_SUCCESS ||
			!QueryThreadCycleTime(GetCurrentThread(), &sample.cycles)) {
		failed = true;
		return;
	}
	sample.probe_usec = os->get_ticks_usec() - sample.usec;
	sample.switches = data.ContextSwitchCount;
	sample.reasons = data.WaitReasonBitMap;
	sample.event = p_event;
	sample.value = p_value;
}

void JoltCollisionTrace::finish() {
	if (!samples) {
		return;
	}
	DisableThreadProfiling(dispatch);
	if (!failed) {
		Ref<FileAccess> file = FileAccess::open(OS::get_singleton()->get_environment("WI_JOLT_TRACE"), FileAccess::WRITE);
		if (file.is_valid()) {
			file->store_buffer(reinterpret_cast<const uint8_t *>(samples), sizeof(Sample) * written);
		}
	}
	memdelete_arr(samples);
	samples = nullptr;
	ERR_FAIL_COND_MSG(failed, "Invalid Jolt collision trace (buffer overflow or dispatch query failure).");
}
#endif
