#pragma once

// Only the rendering thread sees the grant captured for this queued draw.
struct ShadowPrep {
	static inline thread_local bool enabled = false;
};
