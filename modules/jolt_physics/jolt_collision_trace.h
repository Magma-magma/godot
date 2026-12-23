#pragma once

#ifdef WINDOWS_ENABLED
#include "core/object/ref_counted.h"

// Private Stage 2 diagnostic. One trace per process, on the thread that owns the collision window.
class JoltCollisionTrace : public RefCounted {
	GDCLASS(JoltCollisionTrace, RefCounted);

protected:
	static void _bind_methods();

public:
	enum Event { BUILD = 10, SETTINGS, CREATE, CREATED, BUILT };

	// Starts dispatch accounting once. Failure leaves no usable trace.
	bool start();
	void mark(int p_event, int p_value);
	static bool active();
	static void record(int p_event, int p_value);
	static void finish();
};
#endif
