/**************************************************************************/
/*  test_occlusion_cull.cpp                                               */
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

TEST_FORCE_LINK(test_occlusion_cull)

#include "servers/rendering/renderer_scene_occlusion_cull.h"

namespace TestOcclusionCull {

struct DepthBuffer : public RendererSceneOcclusionCull::HZBuffer {
	using HZBuffer::mips;
	using HZBuffer::sizes;
};

TEST_CASE("[HZBuffer] Odd extents cover overlapping texels and single axes stay in bounds") {
	DepthBuffer buffer;
	const Size2i sizes[] = {
		{ 159, 89 }, { 32, 16 }, { 15, 8 }, { 8, 15 }, { 5, 5 }, { 3, 2 }, { 2, 3 }, { 1, 17 }, { 17, 1 }, { 1, 1 }
	};
	for (Size2i size : sizes) {
		buffer.resize(size);
		REQUIRE_FALSE(buffer.is_empty());
		for (int i = 0; i < size.x * size.y; i++) {
			buffer.mips[0][i] = float((i * 37 + (i / size.x) * 53 + 11) % 101);
		}
		buffer.update_mips();
		for (uint32_t mip = 1; mip < buffer.mips.size(); mip++) {
			const Size2i src = buffer.sizes[mip - 1];
			const Size2i dst = buffer.sizes[mip];
			for (int y = 0; y < dst.y; y++) {
				for (int x = 0; x < dst.x; x++) {
					float expected = 0.0f;
					for (int j = 0; j < 2 + src.y % 2; j++) {
						for (int i = 0; i < 2 + src.x % 2; i++) {
							const int index = MIN(2 * y + j, src.y - 1) * src.x + MIN(2 * x + i, src.x - 1);
							expected = MAX(expected, buffer.mips[mip - 1][index]);
						}
					}
					REQUIRE(buffer.mips[mip][y * dst.x + x] == expected);
				}
			}
		}
		CHECK(buffer.sizes[buffer.sizes.size() - 1] == Size2i(1, 1));
	}
	buffer.resize(Size2i(0, 1));
	CHECK(buffer.is_empty());
	buffer.resize(Size2i(7, 3));
	buffer.resize(Size2i(1, 0));
	CHECK(buffer.is_empty());
}

} // namespace TestOcclusionCull
