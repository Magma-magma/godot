/**************************************************************************/
/*  terrain_horizon.cpp                                                     */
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

#include "terrain_horizon.h"

#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"

#include "core/os/os.h"

#include <algorithm>

using namespace RendererRD;

void TextureStorage::render_target_set_occlusion_terrain(RID p_target, const PackedVector3Array &p_faces, const Rect2 &p_opening) {
	RenderTarget *target = get_render_target(p_target);
	ERR_FAIL_NULL(target);
	target->terrain_horizon.set_faces(p_faces, p_opening);
	if (!p_faces.is_empty() && OS::get_singleton()->get_environment("HAKUREI_RENDER_TRACE_INSTANCE_CULL") == "1") {
		print_line(vformat("OCCLUSION_TERRAIN faces=%d valid=%d opening=%s", p_faces.size() / 3, int(target->terrain_horizon.is_valid()), p_opening));
	}
}

void TerrainHorizon::set_faces(const Vector<Vector3> &p_faces, const Rect2 &p_opening) {
	heights.clear();
	if (p_faces.is_empty()) {
		return;
	}
	ERR_FAIL_COND(p_faces.size() % 3 || !p_opening.is_finite());
	const Vector3 *points = p_faces.ptr();
	AABB bounds(points[0], Vector3());
	for (int i = 0; i < p_faces.size(); i++) {
		ERR_FAIL_COND(!points[i].is_finite());
		bounds.expand_to(points[i]);
	}
	// The height cache is optional. Avoid allocating a dense grid for a
	// sparse world or accepting coordinates outside the precision of this grid.
	if (bounds.size.x <= 0 || bounds.size.z <= 0 || bounds.size.x * SCALE > 4096 ||
			bounds.size.z * SCALE > 4096 || Math::abs(bounds.position.x) > 1000000 || Math::abs(bounds.position.z) > 1000000) {
		return;
	}
	origin = Vector2(bounds.position.x, bounds.position.z);
	size = Size2i(int(bounds.size.x * SCALE) + 1, int(bounds.size.z * SCALE) + 1);
	if (size.x * size.y > 8 * 1024 * 1024) {
		return;
	}
	heights.resize(size.x * size.y);
	float *data = heights.ptrw();
	std::fill_n(data, heights.size(), FLT_MAX);
	int64_t remaining = 64 * 1024 * 1024;
	for (int i = 0; i < p_faces.size(); i += 3) {
		const Vector3 lo = points[i].min(points[i + 1]).min(points[i + 2]);
		const Vector3 hi = points[i].max(points[i + 1]).max(points[i + 2]);
		const int x0 = CLAMP(int((lo.x - origin.x) * SCALE), 0, size.x - 1);
		const int z0 = CLAMP(int((lo.z - origin.y) * SCALE), 0, size.y - 1);
		const int x1 = CLAMP(int((hi.x - origin.x) * SCALE), x0, size.x - 1);
		const int z1 = CLAMP(int((hi.z - origin.y) * SCALE), z0, size.y - 1);
		remaining -= (x1 - x0 + 1) * (z1 - z0 + 1);
		if (remaining < 0) {
			heights.clear();
			return;
		}
		for (int z = z0; z <= z1; z++) {
			float *row = data + z * size.x;
			for (int x = x0; x <= x1; x++) {
				row[x] = MIN(row[x], float(lo.y));
			}
		}
	}
	if (p_opening.has_area()) {
		const Rect2 gap = p_opening.intersection(Rect2(origin, Vector2(size) / SCALE));
		if (gap.has_area()) {
			const Vector2i lo = Vector2i(((gap.position - origin) * SCALE).floor()).clamp(Vector2i(), size);
			const Vector2i hi = Vector2i(((gap.get_end() - origin) * SCALE).ceil()).clamp(lo, size);
			for (int z = lo.y; z < hi.y; z++) {
				std::fill(data + z * size.x + lo.x, data + z * size.x + hi.x, FLT_MAX);
			}
		}
	}
	for (int i = 0; i < heights.size(); i++) {
		if (data[i] == FLT_MAX) {
			data[i] = -FLT_MAX;
		}
	}
}

bool TerrainHorizon::predicts_hidden(const Vector3 &p_eye, const AABB &p_box) const {
	const Vector3 lo = p_box.position - p_eye;
	const Vector3 hi = p_box.get_end() - p_eye;
	const float dx = MAX(lo.x, -hi.x);
	const float dz = MAX(lo.z, -hi.z);
	const bool along_z = dz >= dx;
	const float near_distance = MAX(dx, dz);
	if (near_distance < 4.0f) {
		return false;
	}
	const int axis = along_z ? 2 : 0;
	const int side = 2 - axis;
	const float sign = lo[axis] > 0 ? 1.0f : -1.0f;
	const float far_distance = MAX(hi[axis], -lo[axis]);
	const float slope = hi.y / (hi.y > 0 ? near_distance : far_distance);
	const float left = lo[side] / (lo[side] < 0 ? near_distance : far_distance);
	const float right = hi[side] / (hi[side] > 0 ? near_distance : far_distance);
	const float a = (p_eye[axis] - origin[axis / 2]) * SCALE;
	const float b = (p_eye[side] - origin[side / 2]) * SCALE;
	const float along_limit = size[axis / 2];
	const float across_limit = size[side / 2];
	const int stride = along_z ? 1 : size.x;
	const float *data = heights.ptr();
	// The projected cross-section covers the entire bound, including its
	// far corners when the camera looks down. No centre-point ray shortcuts.
	const int steps = int(MIN(near_distance, 32.0f));
	for (int j = 1; j < steps; j++) {
		const float dist = j * (near_distance / steps);
		const float along = a + sign * dist * SCALE;
		const float first = b + left * dist * SCALE;
		const float last = b + right * dist * SCALE;
		if (along < 0 || along >= along_limit || first < 0 || last >= across_limit || last - first > 128) {
			continue;
		}
		const int row = int(along) * (along_z ? size.x : 1);
		const float top = p_eye.y + slope * dist + 0.10f;
		int x = int(first);
		while (x <= int(last) && data[row + x * stride] > top) {
			x++;
		}
		if (x > int(last)) {
			return true;
		}
	}
	return false;
}
