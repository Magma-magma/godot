#[compute]

#version 450

#VERSION_DEFINES

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D source_color;
layout(rgba16f, set = 0, binding = 1) uniform restrict writeonly image2D output_color;

void main() {
	ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
	ivec2 size = imageSize(output_color);
	if (all(lessThan(pos, size))) {
		vec2 uv = (vec2(pos) + 0.5) / vec2(size);
		imageStore(output_color, pos, textureLod(source_color, uv, 0.0));
	}
}
