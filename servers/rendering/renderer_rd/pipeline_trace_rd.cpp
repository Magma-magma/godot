#include "pipeline_trace_rd.h"

#include "core/io/file_access.h"
#include "core/io/json.h"

thread_local PipelineTraceRD::Draw PipelineTraceRD::origin;

void PipelineTraceRD::initialize() {
	enabled = OS::get_singleton()->get_environment("HAKUREI_PSO_TRACE") == "1";
	if (enabled && !OS::get_singleton()->get_environment("TRIVIA_TEMP").is_absolute_path()) {
		enabled = false;
		ERR_PRINT("HAKUREI_PSO_TRACE requires an absolute TRIVIA_TEMP directory.");
	}
}

uint32_t PipelineTraceRD::enqueue(int p_source) {
	MutexLock lock(mutex);
	if (records.size() >= 131072) {
		dropped++;
		return 0;
	}
	Record record;
	record.source = p_source;
	record.origin = origin;
	record.queued = now();
	records.push_back(record);
	return records.size();
}

PipelineTraceRD::Compilation::Compilation(uint32_t p_job, Record &p_record) :
		previous(current), job(p_job) {
	current = &p_record;
	current->started = now();
}

PipelineTraceRD::Compilation::~Compilation() {
	current->completed = now();
	MutexLock lock(mutex);
	Record &record = records[job - 1];
	current->queued = record.queued;
	current->source = record.source;
	current->origin = record.origin;
	record = *current;
	current = previous;
}

void PipelineTraceRD::publish(uint32_t p_job) {
	MutexLock lock(mutex);
	records[p_job - 1].published = now();
}

void PipelineTraceRD::waited(uint32_t p_job, int p_source, uint64_t p_start, uint64_t p_end, const Draw &p_draw) {
	MutexLock lock(mutex);
	Record &record = records[p_job - 1];
	record.waiter = p_source;
	record.wait_begin = p_start;
	record.wait_end = p_end;
	record.draw = p_draw;
}

void PipelineTraceRD::finish() {
	if (!enabled) {
		return;
	}
	enabled = false;
	const String path = OS::get_singleton()->get_environment("TRIVIA_TEMP").path_join("pso.csv");
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
	ERR_FAIL_COND_MSG(file.is_null(), "Cannot write " + path);
	file->store_line("id,source,queued,started,completed,published,waiter,wait_begin,wait_end,specialize_us,driver_us,frame,mesh,surface,material,shader,vertex,framebuffer,pass,flags,primitive,cull,wireframe,uber,spec0,spec1,spec2,valid,origin_mesh,origin_surface,origin_material");
	uint32_t id = 0;
	for (const Record &r : records) {
		file->store_line(vformat("%d,%d,%d,%d,%d,%d,%d,%d,%d", ++id, r.source, r.queued, r.started, r.completed, r.published, r.waiter, r.wait_begin, r.wait_end) +
				vformat(",%d,%d,%d,%d,%d,%d,%d,%d,%d", r.specialize_us, r.driver_us, r.draw.frame, r.draw.mesh, r.draw.surface, r.draw.material, r.shader, r.vertex, r.framebuffer) +
				vformat(",%d,%d,%d,%d,%d,%d,%d,%d,%d,%d", r.pass, r.flags, r.primitive, r.cull, r.wireframe, r.uber, r.spec0, r.spec1, r.spec2, int(r.valid)) +
				vformat(",%d,%d,%d", r.origin.mesh, r.origin.surface, r.origin.material));
	}
	// Godot can detach the application log before the renderer is finalized.
	file->close();
	Dictionary summary;
	summary["jobs"] = id;
	summary["dropped"] = dropped;
	summary["skipped_mesh_surfaces"] = skipped_mesh_surfaces.exchange(0);
	Array counts;
	for (int i = 0; i < RSE::PIPELINE_SOURCE_MAX; i++) {
		Dictionary item;
		item["source"] = i;
		item["ready"] = ready[i].exchange(0);
		item["pending"] = pending[i].exchange(0);
		item["failed"] = failed[i].exchange(0);
		counts.push_back(item);
	}
	summary["lookups"] = counts;
	records.reset();
	if (dropped) {
		ERR_PRINT(vformat("Incomplete PSO trace, dropped %d compilations.", dropped));
		dropped = 0;
	}
	const String summary_path = path.get_basename() + ".json";
	file = FileAccess::open(summary_path, FileAccess::WRITE);
	ERR_FAIL_COND_MSG(file.is_null(), "Cannot write " + summary_path);
	file->store_line(JSON::stringify(summary));
}
