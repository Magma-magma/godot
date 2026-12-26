#pragma once

#ifdef WINDOWS_ENABLED
#include "core/object/ref_counted.h"

// Private Stage 2 diagnostic. One trace per process, on the thread that owns the collision window.
class JoltCollisionTrace : public RefCounted {
	GDCLASS(JoltCollisionTrace, RefCounted);
	struct MeshPool;
	MeshPool *pool = nullptr;

protected:
	static void _bind_methods();

public:
	enum Event { BUILD = 10, SETTINGS, CREATE, CREATED, BUILT };

	// Starts dispatch accounting once. Failure leaves no usable trace.
	bool start();
	// Private Converter only. The returned state contains no external materials or subshapes.
	PackedByteArray bake_mesh(RID p_rid);
	// Only a fresh, unattached shape is eligible. Returns -1 on failure, 0 built, 1 reused, 2 restored.
	int prepare_mesh(RID p_rid, int64_t p_key, const PackedByteArray &p_blob, const PackedByteArray &p_pin);
	// End the window generation and release every cached Jolt reference.
	PackedInt64Array release_meshes();
	~JoltCollisionTrace();
	void mark(int p_event, int p_value);
	static bool active();
	static void record(int p_event, int p_value);
	static void finish();
};
#endif
