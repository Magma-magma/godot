#include "jolt_collision_trace.h"

#ifdef WINDOWS_ENABLED
#include "jolt_physics_server_3d.h"
#include "jolt_project_settings.h"
#include "shapes/jolt_shape_3d.h"

#include "core/crypto/crypto_core.h"
#include "core/io/marshalls.h"
#include "core/os/os.h"
#include "core/os/thread.h"

#include <Jolt/Core/StreamIn.h>
#include <Jolt/Core/StreamOut.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>

namespace {
constexpr int MAX_BYTES = 128 * 1024;
constexpr int CACHE_BYTES = 6 * 1024 * 1024;
constexpr int SETTINGS_BYTES = 9;

// Include the mesh builder settings in the pinned bytes. Older untagged blobs
// must be baked again, even when both processes use the same engine binary.
void encode_mesh_settings(uint8_t *p_header) {
	encode_uint32(0x314d4957, p_header); // WIM1
	p_header[4] = JoltProjectSettings::enable_ray_cast_face_index;
	encode_float(JoltProjectSettings::active_edge_threshold_cos, p_header + 5);
}

struct Writer final : JPH::StreamOut {
	PackedByteArray data;
	int bytes = 0;
	bool copy = false;
	bool failed = false;

	void WriteBytes(const void *p_data, size_t p_size) override {
		if (p_size > size_t(MAX_BYTES - bytes)) {
			failed = true;
			return;
		}
		if (copy) {
			if (data.resize(bytes + p_size) != OK) {
				failed = true;
				return;
			}
			memcpy(data.ptrw() + bytes, p_data, p_size);
		}
		bytes += int(p_size);
	}
	bool IsFailed() const override { return failed; }
};

struct Reader final : JPH::StreamIn {
	const uint8_t *src;
	size_t left;
	bool failed = false;
	explicit Reader(const PackedByteArray &p_blob) :
			src(p_blob.ptr() + SETTINGS_BYTES), left(p_blob.size() - SETTINGS_BYTES) {}
	void ReadBytes(void *p_dst, size_t p_size) override {
		if (p_size > left) {
			failed = true;
			return;
		}
		memcpy(p_dst, src, p_size);
		src += p_size;
		left -= p_size;
	}
	bool IsEOF() const override { return failed; }
	bool IsFailed() const override { return failed; }
};

JoltShape3D *lookup(RID p_rid) {
	JoltPhysicsServer3D *server = JoltPhysicsServer3D::get_singleton();
	if (!server || !Thread::is_main_thread() || server->is_on_separate_thread()) {
		return nullptr;
	}
	JoltShape3D *shape = server->get_shape(p_rid);
	if (!shape || shape->get_type() != JoltShape3D::ShapeType::SHAPE_CONCAVE_POLYGON || shape->has_back_face_collision()) {
		return nullptr;
	}
	return shape;
}
} // namespace

struct JoltCollisionTrace::MeshPool {
	struct Entry {
		JPH::ShapeRefC ref;
		uint8_t digest[32];
		uint8_t settings[SETTINGS_BYTES];
		int bytes;
		List<int64_t>::Element *position;
	};
	HashMap<int64_t, Entry> slots;
	List<int64_t> lru;
	int used = 0;
	int peak = 0;
	int hits = 0;
	int evictions = 0;
};

PackedByteArray JoltCollisionTrace::bake_mesh(RID p_rid) {
	JoltShape3D *shape = lookup(p_rid);
	if (!shape || !shape->ref_counts_by_owner.is_empty() || OS::get_singleton()->get_environment("WI_MESH_CONVERTER") != "1") {
		return {};
	}
	const Dictionary data = shape->get_data();
	const PackedVector3Array faces = data["faces"];
	if (faces.is_empty() || faces.size() > 3840 || faces.size() % 3) {
		return {};
	}
	// A previously built RID may still hold a tree from before a settings change.
	MutexLock lock(shape->jolt_ref_mutex);
	JPH::ShapeRefC built = shape->_build();
	if (built == nullptr || built->GetSubType() != JPH::EShapeSubType::Mesh) {
		return {};
	}
	Writer out;
	out.copy = true;
	uint8_t settings[SETTINGS_BYTES];
	encode_mesh_settings(settings);
	out.WriteBytes(settings, sizeof(settings));
	built->SaveBinaryState(out);
	return out.failed ? PackedByteArray() : out.data;
}

int JoltCollisionTrace::prepare_mesh(RID p_rid, int64_t p_key, const PackedByteArray &p_blob, const PackedByteArray &p_pin) {
	JoltShape3D *shape = lookup(p_rid);
	if (!active() || !shape || !shape->ref_counts_by_owner.is_empty() || shape->get_jolt_ref() ||
			p_blob.is_empty() != p_pin.is_empty() || p_blob.size() > MAX_BYTES) {
		return -1;
	}
	uint8_t settings[SETTINGS_BYTES];
	encode_mesh_settings(settings);
	if (!p_blob.is_empty() && (p_blob.size() <= SETTINGS_BYTES + 13 || memcmp(settings, p_blob.ptr(), SETTINGS_BYTES) != 0)) {
		return -1;
	}
	// Every window owns a separate pool. A part key cannot authorize different coordinates.
	uint8_t hash[32] = {};
	if (p_key >= 0 || !p_blob.is_empty()) {
		const Dictionary data = shape->get_data();
		const PackedVector3Array faces = data["faces"];
		CryptoCore::SHA256Context ctx;
		if (faces.is_empty() || faces.size() > 3840 || faces.size() % 3 || ctx.start() != OK ||
				ctx.update(reinterpret_cast<const uint8_t *>(faces.ptr()), faces.size() * sizeof(Vector3)) != OK ||
				(!p_blob.is_empty() && ctx.update(p_blob.ptr(), p_blob.size()) != OK) || ctx.finish(hash) != OK) {
			return -1;
		}
		if (!p_blob.is_empty() && (p_pin.size() != 32 || memcmp(hash, p_pin.ptr(), 32) != 0)) {
			return -1;
		}
	}
	if (p_key >= 0 && pool) {
		MeshPool::Entry *hit = pool->slots.getptr(p_key);
		if (hit && memcmp(hit->settings, settings, SETTINGS_BYTES) != 0) {
			pool->used -= hit->bytes;
			pool->lru.erase(hit->position);
			pool->slots.erase(p_key);
			pool->evictions++;
			hit = nullptr;
		}
		if (hit) {
			if (memcmp(hash, hit->digest, 32) != 0) {
				return -1;
			}
			pool->lru.move_to_back(hit->position);
			pool->hits++;
			MutexLock lock(shape->jolt_ref_mutex);
			shape->jolt_ref = hit->ref;
			return 1;
		}
	}
	JPH::ShapeRefC built;
	if (!p_blob.is_empty()) {
		// Only the private, locked Converter catalog supplies the face+state pin. Check
		// the exact type, user-data and byte count before Jolt allocates the packed tree.
		const uint8_t *state = p_blob.ptr() + SETTINGS_BYTES;
		if (state[0] != uint8_t(JPH::EShapeSubType::Mesh) ||
				decode_uint64(state + 1) != 0 || decode_uint32(state + 9) != uint32_t(p_blob.size() - SETTINGS_BYTES - 13)) {
			return -1;
		}
		Reader input(p_blob);
		auto result = JPH::Shape::sRestoreFromBinaryState(input);
		if (!result.IsValid() || input.failed || input.left != 0) {
			return -1;
		}
		built = result.Get();
	} else {
		MutexLock lock(shape->jolt_ref_mutex);
		built = shape->_build();
		if (built == nullptr) {
			return -1;
		}
	}
	if (p_key >= 0) {
		if (!pool) {
			pool = memnew(MeshPool);
		}
		Writer measure;
		built->SaveBinaryState(measure);
		if (measure.failed) {
			return -1;
		}
		const int bytes = measure.bytes + sizeof(JPH::MeshShape) + sizeof(MeshPool::Entry);
		while (pool->used + bytes > CACHE_BYTES || pool->slots.size() >= 384) {
			const int64_t victim = pool->lru.front()->get();
			pool->used -= pool->slots[victim].bytes;
			pool->slots.erase(victim);
			pool->lru.pop_front();
			pool->evictions++;
		}
		MeshPool::Entry &entry = pool->slots[p_key];
		entry.ref = built;
		entry.bytes = bytes;
		memcpy(entry.digest, hash, 32);
		memcpy(entry.settings, settings, SETTINGS_BYTES);
		entry.position = pool->lru.push_back(p_key);
		pool->used += bytes;
		pool->peak = MAX(pool->used, pool->peak);
	}
	MutexLock lock(shape->jolt_ref_mutex);
	shape->jolt_ref = built;
	return p_blob.is_empty() ? 0 : 2;
}

PackedInt64Array JoltCollisionTrace::release_meshes() {
	ERR_FAIL_COND_V_MSG(!Thread::is_main_thread(), PackedInt64Array(), "Release prepared collision meshes on the main thread.");
	PackedInt64Array stats;
	if (pool) {
		stats.push_back(pool->hits);
		stats.push_back(pool->evictions);
		stats.push_back(pool->peak);
		stats.push_back(pool->used);
		stats.push_back(pool->slots.size());
		memdelete(pool);
		pool = nullptr;
	}
	return stats;
}

JoltCollisionTrace::~JoltCollisionTrace() {
	if (pool) {
		memdelete(pool);
	}
}
#endif
