/*
 * VANILLA Modules
 * Copyright (C) 2026 Samed
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2 only,
 * as published by the Free Software Foundation.
 * With the ANYCORE/VANILLA linking exception: programs that link or load this library
 * may keep their own license (see the LICENSE file).
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the LICENSE file for the full license text.
 */

#version 450
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require

// VANILLA WINDOW internal shadow shader for alpha-tested (glTF MASK) casters: drops texels below
// alphaCutoff so leaves, fences etc. cast their real shape. Depth only, no color output.

#include "material.glsl"

layout(set = 0, binding = 4, std430) readonly buffer MaterialBuffer {
    Material materials[];
} materialBuffer;

layout(set = 0, binding = 5) uniform texture2D textures[];
layout(set = 0, binding = 6) uniform sampler samplers[];

layout(location = 0) in vec2 inUV;
layout(location = 1) flat in uint inMaterialSlot;
layout(location = 2) in vec2 inUV1;

void main() {
    Material m = materialBuffer.materials[inMaterialSlot];

    float alpha = m.baseColor.a;
    if ((m.flags1 & MATERIAL_USE_ALBEDO) != 0u) {
        vec2 uv = materialTextureUV(m, TEXTURE_ALBEDO, inUV, inUV1);
        alpha *= texture(
            sampler2D(textures[nonuniformEXT(m.albedoSlot)], samplers[nonuniformEXT(m.samplerSlots[TEXTURE_ALBEDO])]),
            uv).a;
    }

    if (alpha < m.alphaCutoff) { discard; }
}
