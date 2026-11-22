#version 460
// SDL_GPU blits on deko3d: from a 2darray texture (SDL's BlitFragmentUniforms).
layout(location = 0) in vec2 v_tex;
layout(location = 0) out vec4 o_color;
layout(std140, binding = 0) uniform BlitUniforms { float left; float top; float width; float height; uint mip_level; float layer_or_depth; };
layout(binding = 0) uniform sampler2DArray u_source;
void main() {
    o_color = textureLod(u_source, vec3(vec2(left, top) + v_tex * vec2(width, height), layer_or_depth), float(mip_level));
}
