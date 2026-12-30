#[compute]

#version 450

#VERSION_DEFINES

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D src_tex;
layout(r32f, set = 0, binding = 1) uniform restrict writeonly image2D dst_img;

layout(push_constant, std430) uniform Params {
	ivec2 src_size;
	ivec2 dst_size;
}
params;

void main() {
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (p.x >= params.dst_size.x || p.y >= params.dst_size.y) {
		return;
	}

	ivec2 max_c = params.src_size - ivec2(1);
	ivec2 sp = p * 2;
	ivec2 sp0 = min(sp, max_c);
	ivec2 sp1 = min(sp + ivec2(1), max_c);

	// Reversed-Z conservative reduction: keep the minimum (farthest) depth across the entire footprint.
	float d = texelFetch(src_tex, ivec2(sp0.x, sp0.y), 0).r;
	d = min(d, texelFetch(src_tex, ivec2(sp1.x, sp0.y), 0).r);
	d = min(d, texelFetch(src_tex, ivec2(sp0.x, sp1.y), 0).r);
	d = min(d, texelFetch(src_tex, ivec2(sp1.x, sp1.y), 0).r);

	// Non-power-of-two conservative border taps when src_size == 2 * dst_size + 1.
	bool odd_x = params.src_size.x > params.dst_size.x * 2;
	bool odd_y = params.src_size.y > params.dst_size.y * 2;
	if (odd_x) {
		int x2 = min(sp.x + 2, max_c.x);
		d = min(d, texelFetch(src_tex, ivec2(x2, sp0.y), 0).r);
		d = min(d, texelFetch(src_tex, ivec2(x2, sp1.y), 0).r);
	}
	if (odd_y) {
		int y2 = min(sp.y + 2, max_c.y);
		d = min(d, texelFetch(src_tex, ivec2(sp0.x, y2), 0).r);
		d = min(d, texelFetch(src_tex, ivec2(sp1.x, y2), 0).r);
	}
	if (odd_x && odd_y) {
		int x2 = min(sp.x + 2, max_c.x);
		int y2 = min(sp.y + 2, max_c.y);
		d = min(d, texelFetch(src_tex, ivec2(x2, y2), 0).r);
	}

	imageStore(dst_img, p, vec4(d, 0.0, 0.0, 0.0));
}
