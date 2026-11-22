#version 460
// SDL_GPU blits on deko3d: from a 2d texture (SDL's BlitFragmentUniforms).
layout(location = 0) in vec2 v_tex;
layout(location = 0) out vec4 o_color;
layout(std140, binding = 0) uniform BlitUniforms { float left; float top; float width; float height; uint mip_level; float layer_or_depth; };
layout(binding = 0) uniform sampler2D u_source;
void main() {
    o_color = textureLod(u_source, vec2(left, top) + v_tex * vec2(width, height), float(mip_level));
}
