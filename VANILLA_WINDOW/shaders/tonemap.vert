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

// VANILLA WINDOW internal tone mapping pass: fullscreen triangle.
// Embedded into the module (include/vanilla_window_tonemap_spv.h). Same UV convention as pp1.vert.

layout(location = 0) out vec2 uv;

void main() {
    const vec2 positions[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    const vec2 texCoords[3] = vec2[](vec2(0.0, 0.0),   vec2(2.0, 0.0),  vec2(0.0, 2.0));

    gl_Position = vec4(positions[gl_VertexIndex], 0.0, 1.0);
    uv = texCoords[gl_VertexIndex];
}
