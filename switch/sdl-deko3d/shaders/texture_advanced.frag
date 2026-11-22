#version 460
// Ported from SDL's src/render/gpu/shaders/texture_advanced.frag.hlsl (Simple DirectMedia Layer,
// Copyright (C) 1997-2025 Sam Lantinga <slouken@libsdl.org>), under the zlib license:
//   This software is provided 'as-is', without any express or implied warranty. In no event will the authors be held
//   liable for any damages arising from the use of this software. Permission is granted to anyone to use this software
//   for any purpose, including commercial applications, and to alter it and redistribute it freely, subject to the
//   following restrictions: 1. The origin of this software must not be misrepresented; you must not claim that you
//   wrote the original software. If you use this software in a product, an acknowledgment in the product
//   documentation would be appreciated but is not required. 2. Altered source versions must be plainly marked as such,
//   and must not be misrepresented as being the original software. 3. This notice may not be removed or altered from
//   any source distribution.
// Altered: rewritten in GLSL for deko3d (uam), as below.
//
// SDL's GPU 2D renderer, deko3d: the "advanced" texture shader, reduced to what an SDR Switch screen needs:
// RGB/RGBA (also pixel art: sampled plainly), 8-bit palettes, YUV (IYUV/YV12 planes) and NV12/NV21. HDR tone
// mapping and scRGB output are not ported (SDL only asks for them on HDR outputs). Mirrors
// texture_advanced.frag.hlsl's constants block layout exactly.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(std140, binding = 0) uniform Constants {
    float scRGB_output;
    float texture_type;
    float input_type;
    float color_scale;
    vec4 texel_size;
    float tonemap_method;
    float tonemap_factor1;
    float tonemap_factor2;
    float sdr_white_point;
    vec4 Yoffset;
    vec4 Rcoeff;
    vec4 Gcoeff;
    vec4 Bcoeff;
};
layout(binding = 0) uniform sampler2D texture0;
layout(binding = 1) uniform sampler2D texture1;
layout(binding = 2) uniform sampler2D texture2;

vec4 palette(vec2 uv) {
    float index = texture(texture0, uv).r * 255.0;
    return texture(texture1, vec2((index + 0.5) / 256.0, 0.5));
}

vec3 yuv_to_rgb(vec3 yuv) {
    yuv += Yoffset.xyz;
    return vec3(dot(yuv, Rcoeff.xyz), dot(yuv, Gcoeff.xyz), dot(yuv, Bcoeff.xyz));
}

void main() {
    int type = int(texture_type + 0.5);
    vec4 rgba;
    if (type == 0) {
        rgba = vec4(1.0);
    } else if (type == 3 || type == 4) {
        rgba = texture(texture0, v_uv);
    } else if (type == 1 || type == 2) {
        rgba = vec4(texture(texture0, v_uv).rgb, 1.0);
    } else if (type >= 5 && type <= 7) {
        rgba = palette(v_uv);
    } else if (type == 8) {
        rgba = vec4(yuv_to_rgb(vec3(texture(texture0, v_uv).r, texture(texture1, v_uv).rg)), 1.0);
    } else if (type == 9) {
        rgba = vec4(yuv_to_rgb(vec3(texture(texture0, v_uv).r, texture(texture1, v_uv).gr)), 1.0);
    } else if (type == 10) {
        rgba = vec4(yuv_to_rgb(vec3(texture(texture0, v_uv).r, texture(texture1, v_uv).r, texture(texture2, v_uv).r)), 1.0);
    } else {
        rgba = vec4(1.0, 0.0, 1.0, 1.0);
    }
    o_color = vec4(rgba.rgb * color_scale, rgba.a) * v_color;
}
