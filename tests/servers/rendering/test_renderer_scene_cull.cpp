/**************************************************************************/
/*  test_renderer_scene_cull.cpp                                          */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_renderer_scene_cull)

#include "servers/rendering/renderer_scene_cull.h"
#include "servers/rendering/rendering_light_culler.h"

namespace TestRendererSceneCull {

static_assert(alignof(RendererSceneCull::Frustum) <= Memory::MAX_ALIGN, "Frustum must fit the renderer's default heap alignment.");

RendererSceneCull::Frustum make_frustum(const Plane (&p_planes)[6]) {
	RendererSceneCull::Frustum frustum;
	for (int i = 0; i < RendererSceneCull::Frustum::PLANE_COUNT; i++) {
		frustum.set_plane(i, p_planes[i]);
	}
	return frustum;
}

void check_frustum_matches_scalar(const RendererSceneCull::Frustum &p_frustum, const AABB &p_aabb) {
	const RendererSceneCull::InstanceBounds bounds(p_aabb);
	CHECK_MESSAGE(
			bounds.in_frustum(p_frustum) == bounds.in_frustum_scalar(p_frustum),
			"InstanceBounds SIMD frustum result should match the scalar oracle.");
}

TEST_CASE("[RendererSceneCull] InstanceBounds six-plane frustum path matches scalar oracle") {
	const Plane planes[6] = {
		Plane(Vector3(1.0f, 0.5f, 0.0f), 2.0f),
		Plane(Vector3(-0.5f, 1.0f, 0.25f), 2.0f),
		Plane(Vector3(0.0f, -1.0f, 0.5f), 1.5f),
		Plane(Vector3(0.25f, 0.0f, -1.0f), 1.5f),
		Plane(Vector3(-1.0f, -0.25f, 0.0f), 2.5f),
		Plane(Vector3(0.0f, 0.25f, 1.0f), 2.5f),
	};
	const RendererSceneCull::Frustum frustum = make_frustum(planes);

	const AABB aabbs[] = {
		AABB(Vector3(-0.5f, -0.5f, -0.5f), Vector3(0.5f, 0.5f, 0.5f)),
		AABB(Vector3(0.5f, -0.25f, -0.25f), Vector3(0.75f, 0.5f, 0.5f)),
		AABB(Vector3(-2.0f, 0.25f, -0.75f), Vector3(0.5f, 0.5f, 0.5f)),
		AABB(Vector3(0.25f, 1.25f, 0.25f), Vector3(0.5f, 0.5f, 0.5f)),
		AABB(Vector3(-0.25f, -0.25f, 2.25f), Vector3(0.5f, 0.5f, 0.5f)),
		AABB(Vector3(5.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)),
		AABB(Vector3(-5.0f, -5.0f, -5.0f), Vector3(0.5f, 0.5f, 0.5f)),
	};

	for (const AABB &aabb : aabbs) {
		check_frustum_matches_scalar(frustum, aabb);
	}
}

TEST_CASE("[RendererSceneCull] InstanceBounds frustum boundary remains an outside rejection") {
	const Plane planes[6] = {
		Plane(Vector3(1.0f, 0.0f, 0.0f), 1.0f),
		Plane(Vector3(-1.0f, 0.0f, 0.0f), 1.0f),
		Plane(Vector3(0.0f, 1.0f, 0.0f), 1.0f),
		Plane(Vector3(0.0f, -1.0f, 0.0f), 1.0f),
		Plane(Vector3(0.0f, 0.0f, 1.0f), 1.0f),
		Plane(Vector3(0.0f, 0.0f, -1.0f), 1.0f),
	};
	const RendererSceneCull::Frustum frustum = make_frustum(planes);

	const RendererSceneCull::InstanceBounds inside_bounds(AABB(Vector3(-0.5f, -0.5f, -0.5f), Vector3(1.0f, 1.0f, 1.0f)));
	const RendererSceneCull::InstanceBounds boundary_bounds(AABB(Vector3(1.0f, -0.5f, -0.5f), Vector3(0.25f, 1.0f, 1.0f)));

	CHECK(inside_bounds.in_frustum(frustum));
	CHECK_FALSE(boundary_bounds.in_frustum(frustum));
	CHECK_FALSE(boundary_bounds.in_frustum_scalar(frustum));
}

TEST_CASE("[RenderingLightCuller] Plane support sign matches AABB::project_range_in_plane") {
	// Verify the plane distance convention normal.dot(p) - d (not + d) across mixed-sign normals and d offsets.
	const Plane test_planes[] = {
		Plane(Vector3(1.0f, 0.0f, 0.0f), 5.0f),
		Plane(Vector3(-1.0f, 0.0f, 0.0f), -2.0f),
		Plane(Vector3(0.6f, -0.8f, 0.0f), 3.25f),
		Plane(Vector3(-0.3f, 0.4f, -0.8660254f), -1.75f),
	};
	const AABB test_aabbs[] = {
		AABB(Vector3(0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)),
		AABB(Vector3(6.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)),
		AABB(Vector3(-4.0f, 2.0f, -3.0f), Vector3(2.0f, 3.0f, 1.5f)),
		AABB(Vector3(4.5f, -1.0f, 2.0f), Vector3(1.0f, 2.0f, 2.0f)),
	};
	for (const Plane &pl : test_planes) {
		for (const AABB &bb : test_aabbs) {
			real_t r_min = 0.0, r_max = 0.0;
			bb.project_range_in_plane(pl, r_min, r_max);
			const Vector3 bmin = bb.position;
			const Vector3 bmax = bb.position + bb.size;
			const Vector3 support(
					pl.normal.x >= 0.0 ? bmin.x : bmax.x,
					pl.normal.y >= 0.0 ? bmin.y : bmax.y,
					pl.normal.z >= 0.0 ? bmin.z : bmax.z);
			const real_t fast_min = pl.normal.dot(support) - pl.d;
			CHECK(Math::is_equal_approx(fast_min, r_min));
			CHECK((fast_min > 0.0) == (r_min > 0.0));
		}
	}
}

} // namespace TestRendererSceneCull
