#[compute]

#version 450

#VERSION_DEFINES

layout(local_size_x = 64) in;

struct Block {
	vec3 center;
	uint count;
	vec3 half_size;
	uint instance_count;
	uint first_index;
	uint span;
	uint kind;
	uint reserved;
};
layout(set = 0, binding = 0) uniform sampler2D depth_tiles;
layout(set = 0, binding = 1, std140) uniform Camera {
	mat4 view_projection;
	ivec2 size;
	ivec2 offsets;
} view;
layout(set = 0, binding = 2, std430) readonly restrict buffer Blocks {
	Block data[];
} blocks;
layout(set = 0, binding = 3, std430) writeonly restrict buffer Commands {
	uint data[];
} commands;
layout(push_constant, std430) uniform Params {
	uint count;
	uint compact_draws;
	uint refine_edges;
	uint reserved;
} params;

#include "occlusion_test_inc.glsl"

void main() {
	uint i = gl_GlobalInvocationID.x;
	if (i >= params.count) {
		return;
	}
	// A run shares buffers, pipeline and constants. Preserve primitive order
	// within it. The first invocation writes the whole compact prefix.
	uint span = blocks.data[i].span;
	if (span == 0u) {
		return;
	}
	uint visible = 0u;
	for (uint j = 0u; j < span; ++j) {
		Block b = blocks.data[i + j];
		bool hidden = fully_occluded(b.center, b.half_size, params.refine_edges != 0u);
		if (hidden && params.compact_draws != 0u && span > 1u) {
			continue;
		}
		uint offset = (i + (params.compact_draws != 0u ? visible : j)) * 5u;
		commands.data[offset] = b.count;
		commands.data[offset + 1u] = hidden ? 0u : b.instance_count;
		commands.data[offset + 2u] = b.first_index;
		commands.data[offset + 3u] = 0u;
		commands.data[offset + 4u] = 0u;
		visible += hidden ? 0u : 1u;
	}
	commands.data[params.count * 5u + i] = visible;
}
