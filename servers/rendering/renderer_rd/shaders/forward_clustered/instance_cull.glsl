#[compute]

#version 450

#VERSION_DEFINES

layout(local_size_x = 64) in;

// One workgroup per surface. The output for each LOD can hold every instance
// in that batch, so the draw needs no prefix scan or CPU count readback.
struct Job {
	vec4 row_x;
	vec4 row_y;
	vec4 row_z;
	vec4 center_margin;
	vec4 extent; // local half-extents, camera billboard cutoff in meters
	uvec4 source; // first vec4, stride in vec4s, count, optional card data offset
	uvec4 draws; // first instance, first command, level count, first index count
	vec4 lod_distances;
	uvec4 lod_counts;
};

layout(set = 0, binding = 0, std430) readonly restrict buffer Jobs {
	Job data[];
} jobs;
layout(set = 0, binding = 1, std430) readonly restrict buffer Sources {
	vec4 data[];
} sources;
layout(set = 0, binding = 2, std430) writeonly restrict buffer Visible {
	vec4 data[];
} visible;
layout(set = 0, binding = 3, std430) writeonly restrict buffer Commands {
	uint data[];
} commands;

layout(push_constant, std430) uniform Params {
	vec4 planes[6];
	vec4 eye_focal;
	uvec4 range;
} params;

shared uint counts[5];

#if defined(INSTANCE_PREDICT) || defined(INSTANCE_RESOLVE)
// Between frames a hidden instance stores its source address + 3. Within
// a frame 0 means rejected, 1 wrote early depth, 2 needs a current test.
layout(set = 1, binding = 0, std430) restrict buffer History {
	uint state[];
} history;
#endif

#ifdef INSTANCE_RESOLVE
layout(set = 2, binding = 0) uniform sampler2D depth_tiles;
layout(set = 2, binding = 1, std140) uniform InstanceView {
	mat4 view_projection;
	ivec2 size;
	ivec2 offsets;
} view;
layout(set = 2, binding = 2, std430) writeonly restrict buffer LateTransforms {
	vec4 data[];
} late_transforms;
layout(set = 2, binding = 3, std430) writeonly restrict buffer LateCommands {
	uint data[];
} late_commands;
shared uint late_count;

bool fully_occluded(vec3 center, vec3 half_size) {
	vec4 c = view.view_projection * vec4(center, 1.0);
	vec4 x = view.view_projection[0] * half_size.x;
	vec4 y = view.view_projection[1] * half_size.y;
	vec4 z = view.view_projection[2] * half_size.z;
	vec4 radius = abs(x) + abs(y) + abs(z);
	// Reversed Z. Keep the instance when the box touches the near plane.
	if (!(c.w - radius.w > max(1e-4, c.z + radius.z))) {
		return false;
	}
	vec2 lo = vec2(1.0);
	vec2 hi = vec2(-1.0);
	float nearest = 0.0;
	for (int j = 0; j < 8; j++) {
		vec4 p = c + ((j & 1) == 0 ? -x : x) + ((j & 2) == 0 ? -y : y) + ((j & 4) == 0 ? -z : z);
		vec3 q = p.xyz / p.w;
		lo = min(lo, q.xy);
		hi = max(hi, q.xy);
		nearest = max(nearest, q.z);
	}
	if (any(greaterThan(lo, hi))) {
		return false;
	}
	ivec2 first = max(ivec2(floor((lo * 0.5 + 0.5) * vec2(view.size))) - 1, ivec2(0));
	ivec2 last = min(ivec2(ceil((hi * 0.5 + 0.5) * vec2(view.size))) + 1, view.size - 1);
	// Never infer full coverage from just the corners. Bound the work per box.
	int span = max(last.x - first.x, last.y - first.y);
	int shift = span < 24 ? 2 : (span < 96 ? 4 : 6);
	ivec2 a = first >> shift;
	ivec2 b = last >> shift;
	if ((b.x - a.x + 1) * (b.y - a.y + 1) > 64) {
		return false;
	}
	int offset = shift == 2 ? 0 : (shift == 4 ? view.offsets.x : view.offsets.y);
	float limit = nearest * 1.0001 + 1e-7;
	for (int row = a.y; row <= b.y; row++) {
		for (int col = a.x; col <= b.x; col++) {
			if (!(texelFetch(depth_tiles, ivec2(col, row + offset), 0).r > limit)) {
				return false;
			}
		}
	}
	return true;
}
#endif

void main() {
	uint lane = gl_LocalInvocationIndex;
	Job job = jobs.data[params.range.x + gl_WorkGroupID.x];
	if (lane < job.draws.z) {
		counts[lane] = 0u;
	}
#ifdef INSTANCE_RESOLVE
	if (lane == 0u) {
		late_count = 0u;
	}
#endif
	barrier();

	for (uint i = lane; i < job.source.z; i += 64u) {
		uint base = job.source.x + i * job.source.y;
#if defined(INSTANCE_PREDICT) || defined(INSTANCE_RESOLVE)
		// Stride is at least three vec4s. Use disjoint output ranges even
		// for surfaces sharing a source or having different strides.
		uint slot = (job.draws.x * job.source.y) / 3u + i;
		uint prior = history.state[slot];
		history.state[slot] = 0u;
#ifdef INSTANCE_RESOLVE
		if (prior == 0u) {
			continue;
		}
#endif
#endif
		vec4 a = sources.data[base];
		vec4 b = sources.data[base + 1u];
		vec4 c = sources.data[base + 2u];
		mat3 global = transpose(mat3(job.row_x.xyz, job.row_y.xyz, job.row_z.xyz));
		mat3 basis = global * transpose(mat3(a.xyz, b.xyz, c.xyz));
		vec3 root = global * vec3(a.w, b.w, c.w) + vec3(job.row_x.w, job.row_y.w, job.row_z.w);
		vec3 center = basis * job.center_margin.xyz + root;
		vec3 extent = abs(basis[0]) * job.extent.x + abs(basis[1]) * job.extent.y + abs(basis[2]) * job.extent.z;
#ifdef INSTANCE_RESOLVE
		if (fully_occluded(center, extent + vec3(job.center_margin.w))) {
			history.state[slot] = base + 3u;
			continue;
		}
		if (prior == 2u) {
			uint dst_late = (job.draws.x + atomicAdd(late_count, 1u)) * job.source.y;
			for (uint row = 0u; row < job.source.y; row++) {
				late_transforms.data[dst_late + row] = sources.data[base + row];
			}
		}
#else
		bool outside = false;
		for (uint plane = 0u; plane < 6u; plane++) {
			vec4 p = params.planes[plane];
			if (dot(p.xyz, center) - p.w > dot(abs(p.xyz), extent) + job.center_margin.w) {
				outside = true;
				break;
			}
		}
		if (outside) {
			continue;
		}
		if (job.source.w != 0u) {
			vec3 card = sources.data[base + job.source.w].xyz;
			// The optional card limit requires nonnegative start, end and fade values.
			if (all(greaterThanEqual(card, vec3(0.0)))) {
				float end_m = min(min(card.y, job.extent.w), card.x * params.eye_focal.w * (1.0 + card.z));
				if (distance(root, params.eye_focal.xyz) >= end_m + 0.01) {
					continue;
				}
			}
		}

#ifdef INSTANCE_PREDICT
		if (params.range.z != 0u && prior == base + 3u) {
			history.state[slot] = 2u;
			continue;
		}
		history.state[slot] = 1u;
#endif
#endif
		uint level = 0u;
		if (job.draws.z > 1u) {
			vec3 d = max(abs(params.eye_focal.xyz - center) - extent, vec3(0.0));
			float scale = max(length(basis[0]), max(length(basis[1]), length(basis[2])));
			float distance_to_box = length(d);
			while (level + 1u < job.draws.z && distance_to_box >= job.lod_distances[level] * scale) {
				level++;
			}
		}
		uint offset = atomicAdd(counts[level], 1u);
		uint dst = (job.draws.x + level * job.source.z + offset) * job.source.y;
		visible.data[dst] = a;
		visible.data[dst + 1u] = b;
		visible.data[dst + 2u] = c;
		for (uint row = 3u; row < job.source.y; row++) {
			visible.data[dst + row] = sources.data[base + row];
		}
	}
	barrier();
	if (lane < job.draws.z) {
		uint cmd = (job.draws.y + lane) * 5u;
		commands.data[cmd] = lane == 0u ? job.draws.w : job.lod_counts[lane - 1u];
		commands.data[cmd + 1u] = counts[lane];
		commands.data[cmd + 2u] = 0u;
		commands.data[cmd + 3u] = 0u;
		commands.data[cmd + 4u] = 0u;
#ifdef INSTANCE_RESOLVE
		late_commands.data[cmd] = job.draws.w;
		late_commands.data[cmd + 1u] = late_count;
		late_commands.data[cmd + 2u] = 0u;
		late_commands.data[cmd + 3u] = 0u;
		late_commands.data[cmd + 4u] = 0u;
#endif
	}
}
