#version 460
// SDL's GPU 2D renderer, deko3d: an RGB texture. Mirrors texture_rgb.frag.hlsl.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(std140, binding = 0) uniform Constants { float color_scale; };
layout(binding = 0) uniform sampler2D u_texture;
void main() {
    vec4 rgba = vec4(texture(u_texture, v_uv).rgb, 1.0);
    o_color = vec4(rgba.rgb * color_scale, rgba.a) * v_color;
}
