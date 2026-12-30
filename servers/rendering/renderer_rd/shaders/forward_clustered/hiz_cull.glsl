#[compute]

#version 450

#VERSION_DEFINES

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

#ifndef MODE_PREPARE_REFRESH

struct HizDrawInput {
	vec3 aabb_min;
	uint count;
	vec3 aabb_max;
	uint instance_count;
	uint flags;
	uint pad0;
	uint pad1;
	uint pad2;
};

layout(set = 0, binding = 0) uniform sampler2D hiz_tex;

layout(set = 0, binding = 1, std430) readonly buffer DrawInputs {
	HizDrawInput data[];
}
draw_inputs;

layout(set = 0, binding = 2, std430) buffer VisState {
	uint data[];
}
vis_state;

layout(set = 0, binding = 3, std430) writeonly buffer IndirectDraw {
	uint data[];
}
indirect_draw;

#ifdef MODE_PASS2
layout(set = 0, binding = 4, std430) writeonly buffer IndirectColor {
	uint data[];
}
indirect_color;

layout(set = 0, binding = 5, std430) buffer Counters {
	uint phase2_visible;
	uint pad0;
	uint pad1;
	uint pad2;
	uvec4 refresh_dispatch[16];
}
counters;
#else
layout(set = 0, binding = 4, std430) buffer Counters {
	uint phase2_visible;
	uint pad0;
	uint pad1;
	uint pad2;
	uvec4 refresh_dispatch[16];
}
counters;
#endif

#else

layout(set = 0, binding = 0, std430) buffer Counters {
	uint phase2_visible;
	uint pad0;
	uint pad1;
	uint pad2;
	uvec4 refresh_dispatch[16];
}
counters;

#endif

layout(push_constant, std430) uniform Params {
	mat4 view_proj;
	uint draw_count;
	uint hiz_width;
	uint hiz_height;
	uint max_mip;
	uint prev_hiz_valid;
	uint pad0;
	uint pad1;
	uint pad2;
}
params;

#ifndef MODE_PREPARE_REFRESH

void write_draw_cmd(uint idx, uint count, uint inst_count) {
	uint base = idx * 5u;
	indirect_draw.data[base + 0u] = count;
	indirect_draw.data[base + 1u] = inst_count;
	indirect_draw.data[base + 2u] = 0u;
	indirect_draw.data[base + 3u] = 0u;
	indirect_draw.data[base + 4u] = 0u;
}

#ifdef MODE_PASS2
void write_color_cmd(uint idx, uint count, uint inst_count) {
	uint base = idx * 5u;
	indirect_color.data[base + 0u] = count;
	indirect_color.data[base + 1u] = inst_count;
	indirect_color.data[base + 2u] = 0u;
	indirect_color.data[base + 3u] = 0u;
	indirect_color.data[base + 4u] = 0u;
}
#endif

bool test_aabb_visible(vec3 bmin, vec3 bmax, bool conservative_offscreen) {
	vec2 uv_min = vec2(1e9);
	vec2 uv_max = vec2(-1e9);
	float max_z = 0.0;

	for (uint c = 0u; c < 8u; c++) {
		vec3 corner = vec3(
				((c & 1u) != 0u) ? bmax.x : bmin.x,
				((c & 2u) != 0u) ? bmax.y : bmin.y,
				((c & 4u) != 0u) ? bmax.z : bmin.z);
		vec4 clip = params.view_proj * vec4(corner, 1.0);
		if (clip.w <= 1e-4) {
			return true;
		}
		vec3 ndc = clip.xyz / clip.w;
		vec2 uv = ndc.xy * 0.5 + 0.5;
		uv_min = min(uv_min, uv);
		uv_max = max(uv_max, uv);
		max_z = max(max_z, ndc.z);
	}

	if (uv_max.x < 0.0 || uv_min.x > 1.0 || uv_max.y < 0.0 || uv_min.y > 1.0) {
		// Completely outside the tested frustum: in Pass 1 (prev_view_proj) mark visible so newly
		// rotated-in geometry draws in Phase 1; in Pass 2 (curr_view_proj) stay culled.
		return conservative_offscreen;
	}

	if (max_z >= 1.0) {
		return true;
	}

	vec2 hiz_dim = vec2(float(params.hiz_width), float(params.hiz_height));
	vec2 pad = vec2(0.5) / hiz_dim;
	uv_min = clamp(uv_min - pad, vec2(0.0), vec2(1.0));
	uv_max = clamp(uv_max + pad, vec2(0.0), vec2(1.0));

	vec2 rect_px = (uv_max - uv_min) * hiz_dim;
	float max_dim = max(rect_px.x, rect_px.y);
	int mip = clamp(int(ceil(log2(max(max_dim, 1.0)))), 0, int(params.max_mip));
	ivec2 mip_size = max(ivec2(1), ivec2(params.hiz_width >> mip, params.hiz_height >> mip));
	ivec2 c0 = clamp(ivec2(floor(uv_min * vec2(mip_size))), ivec2(0), mip_size - ivec2(1));
	ivec2 c1 = clamp(ivec2(floor(uv_max * vec2(mip_size))), ivec2(0), mip_size - ivec2(1));
	if ((c1.x - c0.x) > 1 || (c1.y - c0.y) > 1) {
		mip = min(mip + 1, int(params.max_mip));
		mip_size = max(ivec2(1), ivec2(params.hiz_width >> mip, params.hiz_height >> mip));
		c0 = clamp(ivec2(floor(uv_min * vec2(mip_size))), ivec2(0), mip_size - ivec2(1));
		c1 = clamp(ivec2(floor(uv_max * vec2(mip_size))), ivec2(0), mip_size - ivec2(1));
	}

	float d00 = texelFetch(hiz_tex, ivec2(c0.x, c0.y), mip).r;
	float d10 = texelFetch(hiz_tex, ivec2(c1.x, c0.y), mip).r;
	float d01 = texelFetch(hiz_tex, ivec2(c0.x, c1.y), mip).r;
	float d11 = texelFetch(hiz_tex, ivec2(c1.x, c1.y), mip).r;
	float hiz_min = min(min(d00, d10), min(d01, d11));

	// Reversed-Z: larger Z is closer. Occluded only if nearest AABB corner is strictly farther than farthest occluder pixel.
	return (max_z * 1.0001 + 1e-7) >= hiz_min;
}

#endif

void main() {
	uint id = gl_GlobalInvocationID.x;

#ifdef MODE_PREPARE_REFRESH
	if (id > params.max_mip || id >= 16u) {
		return;
	}
	if (counters.phase2_visible > 0u) {
		uint mw = max(1u, params.hiz_width >> id);
		uint mh = max(1u, params.hiz_height >> id);
		counters.refresh_dispatch[id] = uvec4((mw + 7u) / 8u, (mh + 7u) / 8u, 1u, 0u);
	} else {
		counters.refresh_dispatch[id] = uvec4(0u, 0u, 0u, 0u);
	}
	return;
#endif

#ifdef MODE_PASS1
	if (id == 0u) {
		counters.phase2_visible = 0u;
	}
	if (id >= params.draw_count) {
		return;
	}
	HizDrawInput inp = draw_inputs.data[id];
	bool visible = (params.prev_hiz_valid == 0u) || ((inp.flags & 1u) != 0u) || test_aabb_visible(inp.aabb_min, inp.aabb_max, true);
	vis_state.data[id] = visible ? 1u : 0u;
	write_draw_cmd(id, inp.count, visible ? inp.instance_count : 0u);
	return;
#endif

#ifdef MODE_PASS2
	if (id >= params.draw_count) {
		return;
	}
	HizDrawInput inp = draw_inputs.data[id];
	uint was_vis = vis_state.data[id];
	if (was_vis != 0u) {
		write_draw_cmd(id, inp.count, 0u);
		write_color_cmd(id, inp.count, inp.instance_count);
	} else {
		bool now_vis = test_aabb_visible(inp.aabb_min, inp.aabb_max, false);
		if (now_vis) {
			atomicAdd(counters.phase2_visible, 1u);
		}
		write_draw_cmd(id, inp.count, now_vis ? inp.instance_count : 0u);
		write_color_cmd(id, inp.count, now_vis ? inp.instance_count : 0u);
	}
	return;
#endif
}
