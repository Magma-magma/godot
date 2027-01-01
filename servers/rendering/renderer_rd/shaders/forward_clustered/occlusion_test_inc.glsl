// depth_tiles contains the farthest sample in every covered cell of this view.
// Instance, spatial page and rigid tests must use exactly the same tile layout.
bool fully_occluded(vec3 center, vec3 half_size, bool refine_edges) {
	vec4 c = view.view_projection * vec4(center, 1.0);
	vec4 x = view.view_projection[0] * half_size.x;
	vec4 y = view.view_projection[1] * half_size.y;
	vec4 z = view.view_projection[2] * half_size.z;
	vec4 radius = abs(x) + abs(y) + abs(z);
	// Reversed Z. Keep the instance when the box touches the near plane.
	if (!(c.w - radius.w > max(1e-4, c.z + radius.z))) {
		return false;
	}
	vec2 lo = vec2(2.0);
	vec2 hi = vec2(-2.0);
	float nearest = 0.0;
	for (int j = 0; j < 8; j++) {
		vec4 p = c + ((j & 1) == 0 ? -x : x) + ((j & 2) == 0 ? -y : y) + ((j & 4) == 0 ? -z : z);
		vec3 q = p.xyz / p.w;
		lo = min(lo, q.xy);
		hi = max(hi, q.xy);
		nearest = max(nearest, q.z);
	}
	// A split range can be fully outside even when its parent mesh is visible.
	if (any(lessThan(hi, vec2(-1.0))) || any(greaterThan(lo, vec2(1.0)))) {
		return true;
	}
	lo = max(lo, vec2(-1.0));
	hi = min(hi, vec2(1.0));
	ivec2 first = max(ivec2(floor((lo * 0.5 + 0.5) * vec2(view.size))) - 1, ivec2(0));
	ivec2 last = min(ivec2(ceil((hi * 0.5 + 0.5) * vec2(view.size))) + 1, view.size - 1);
	// Never infer full coverage from just the corners. Bound the work per box.
	int span = max(last.x - first.x, last.y - first.y);
	int shift = span < 24 ? 2 : (span < 96 ? 4 : 6);
	ivec2 a = first >> shift;
	ivec2 b = last >> shift;
	int remaining = 64 - (b.x - a.x + 1) * (b.y - a.y + 1);
	if (remaining < 0) {
		return false;
	}
	int offset = shift == 2 ? 0 : (shift == 4 ? view.offsets.x : view.offsets.y);
	float limit = nearest * 1.0001 + 1e-7;
	for (int row = a.y; row <= b.y; row++) {
		for (int col = a.x; col <= b.x; col++) {
			if (texelFetch(depth_tiles, ivec2(col, row + offset), 0).r > limit) {
				continue;
			}
			// A boundary tile can see sky outside the box. Only retry the
			// intersecting children, one level down, within the same fetch cap.
			if (!refine_edges || shift == 2 || (col > a.x && col < b.x && row > a.y && row < b.y)) {
				return false;
			}
			ivec2 origin = ivec2(col, row) * 4;
			ivec2 begin = max(origin, first >> (shift - 2));
			ivec2 end = min(origin + 3, last >> (shift - 2));
			int children = (end.x - begin.x + 1) * (end.y - begin.y + 1);
			if (children == 16 || children > remaining) {
				return false;
			}
			remaining -= children;
			int child_offset = shift == 4 ? 0 : view.offsets.x;
			for (int cy = begin.y; cy <= end.y; ++cy) {
				for (int cx = begin.x; cx <= end.x; ++cx) {
					if (!(texelFetch(depth_tiles, ivec2(cx, cy + child_offset), 0).r > limit)) {
						return false;
					}
				}
			}
		}
	}
	return true;
}
