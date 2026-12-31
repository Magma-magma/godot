#[compute]

#version 450

#VERSION_DEFINES

// Each group reduces 64 x 64 depth samples. The three levels occupy
// separate row ranges of one R32F image, including partial border tiles.
layout(local_size_x = 16, local_size_y = 16) in;
layout(set = 0, binding = 0) uniform sampler2D depth;
layout(r32f, set = 0, binding = 1) uniform writeonly restrict image2D tiles;
layout(push_constant, std430) uniform Params {
	ivec2 size;
	ivec2 offsets;
} params;

shared float fine[256];
shared float medium[16];

void main() {
	ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
	ivec2 p = cell * 4;
	uint lane = gl_LocalInvocationIndex;
	float z = 1.0;
	if (all(lessThan(p, params.size))) {
		vec2 uv = vec2(p + 1) / vec2(params.size);
		// The sampler clamps to the last valid sample at odd resolutions.
		vec4 a = min(textureGather(depth, uv), textureGatherOffset(depth, uv, ivec2(2, 0)));
		vec4 b = min(textureGatherOffset(depth, uv, ivec2(0, 2)), textureGatherOffset(depth, uv, ivec2(2, 2)));
		vec4 v = min(a, b);
		z = min(min(v.x, v.y), min(v.z, v.w));
		imageStore(tiles, cell, vec4(z));
	}
	fine[lane] = z;
	barrier();
	if (lane < 16u) {
		ivec2 group = ivec2(int(lane) & 3, int(lane) >> 2);
		int base = 4 * group.x + 64 * group.y;
		float m = 1.0;
		for (int y = 0; y < 4; ++y) {
			int i = base + 16 * y;
			m = min(m, min(min(fine[i], fine[i + 1]), min(fine[i + 2], fine[i + 3])));
		}
		medium[lane] = m;
		ivec2 dst = ivec2(gl_WorkGroupID.xy) * 4 + group;
		if (all(lessThan(dst * 16, params.size))) {
			imageStore(tiles, dst + ivec2(0, params.offsets.x), vec4(m));
		}
	}
	barrier();
	if (lane == 0u) {
		float m = 1.0;
		for (int i = 0; i < 16; ++i) {
			m = min(m, medium[i]);
		}
		imageStore(tiles, ivec2(gl_WorkGroupID.xy) + ivec2(0, params.offsets.y), vec4(m));
	}
}
