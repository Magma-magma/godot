/**************************************************************************/
/*  test_pipeline_hash_map.cpp                                            */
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

TEST_FORCE_LINK(test_pipeline_hash_map)

#include "servers/rendering/renderer_rd/pipeline_hash_map_rd.h"

namespace TestPipelineHashMap {

struct Key {
	uint32_t variant;

	uint32_t hash() const { return 7; }
	bool operator==(const Key &p_other) const { return variant == p_other.variant; }
};

struct Compiler {
	PipelineHashMapRD<Key, Compiler, RID (Compiler::*)(Key)> pipelines;

	RID publish(Key p_key) {
		// A cached failure still identifies a unique key. No GPU is required.
		return RID();
	}
};

TEST_CASE("[PipelineHashMapRD] Deferred failures publish once and can be retried after clear") {
	Mutex mutex;
	uint32_t submissions[RSE::PIPELINE_SOURCE_MAX] = {};
	Compiler compiler;
	auto &pipelines = compiler.pipelines;
	pipelines.set_compilations(submissions, &mutex);
	pipelines.set_creation_object_and_function(&compiler, &Compiler::publish);
	for (uint32_t attempt = 1; attempt <= 2; attempt++) {
		CHECK(pipelines.get_pipeline({ 1 }, true, RSE::PIPELINE_SOURCE_DRAW, true).is_null());
		pipelines.wait_for_pipeline({ 1 });
		CHECK(pipelines.get_pipeline({ 1 }, true, RSE::PIPELINE_SOURCE_DRAW).is_null());
		CHECK(submissions[RSE::PIPELINE_SOURCE_DRAW] == attempt);
		pipelines.clear_pipelines();
	}
}

TEST_CASE("[PipelineHashMapRD] Distinct keys sharing a hash stay independent during compilation and after publication") {
	Mutex mutex;
	uint32_t submissions[RSE::PIPELINE_SOURCE_MAX] = {};
	Compiler compiler;
	auto &pipelines = compiler.pipelines;
	pipelines.set_compilations(submissions, &mutex);
	pipelines.set_creation_object_and_function(&compiler, &Compiler::publish);

	for (uint32_t i = 0; i < 32; i++) {
		pipelines.compile_pipeline({ i }, RSE::PIPELINE_SOURCE_MESH, true);
		pipelines.compile_pipeline({ i }, RSE::PIPELINE_SOURCE_MESH, true);
	}
	CHECK(submissions[RSE::PIPELINE_SOURCE_MESH] == 32);
	for (uint32_t i = 32; i > 0; i--) {
		pipelines.wait_for_pipeline({ i - 1 });
	}

	// Import the results. A new key with the same hash must still miss.
	CHECK(pipelines.get_pipeline({ 0 }, true, RSE::PIPELINE_SOURCE_DRAW).is_null());
	CHECK(submissions[RSE::PIPELINE_SOURCE_DRAW] == 0);
	CHECK(pipelines.get_pipeline({ 32 }, true, RSE::PIPELINE_SOURCE_DRAW).is_null());
	CHECK(submissions[RSE::PIPELINE_SOURCE_DRAW] == 1);
	for (uint32_t i = 0; i < 33; i++) {
		pipelines.compile_pipeline({ i }, RSE::PIPELINE_SOURCE_MESH, true);
		CHECK(pipelines.get_pipeline({ i }, false, RSE::PIPELINE_SOURCE_DRAW).is_null());
	}
	CHECK(submissions[RSE::PIPELINE_SOURCE_MESH] == 32);
	CHECK(submissions[RSE::PIPELINE_SOURCE_DRAW] == 1);

	pipelines.clear_pipelines();
	CHECK(pipelines.get_pipeline({ 0 }, true, RSE::PIPELINE_SOURCE_DRAW).is_null());
	CHECK(submissions[RSE::PIPELINE_SOURCE_DRAW] == 2);
}

} // namespace TestPipelineHashMap
