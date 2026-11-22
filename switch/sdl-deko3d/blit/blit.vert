#version 460
// SDL_GPU blits on deko3d (SDL_GPU_BlitCommon): one triangle covering the target, uv 0..1 over it.
layout(location = 0) out vec2 v_tex;
void main() {
    v_tex = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(v_tex * vec2(2.0, -2.0) + vec2(-1.0, 1.0), 0.0, 1.0);
}
