#version 460
// SDL's GPU 2D renderer, deko3d: textured triangles. Mirrors tri_texture.vert.hlsl.
layout(location = 0) in vec2 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_uv;
layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv;
layout(std140, binding = 0) uniform Context { mat4 mvp; };
void main() {
    gl_Position = mvp * vec4(a_position, 0.0, 1.0);
    v_color = a_color;
    v_uv = a_uv;
}
