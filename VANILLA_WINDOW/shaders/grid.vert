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

#version 460

// VANILLA WINDOW internal editor grid: one quad on the plane y = height, centered under the camera.
// Embedded into the module (include/vanilla_window_grid_spv.h).

layout(push_constant, std430) uniform GridPush {
    mat4 viewProjection;
    vec4 cameraHeight;   // xyz camera position, w plane height
    vec4 params;         // x cell size, y major every, z fade distance, w quad half extent
    vec4 minorColor;     // rgb linear HDR, a opacity
    vec4 majorColor;
} grid;

layout(location = 0) out vec3 worldPos;

void main() {
    const vec2 corners[6] = vec2[](
        vec2(-1.0, -1.0), vec2( 1.0, -1.0), vec2( 1.0,  1.0),
        vec2( 1.0,  1.0), vec2(-1.0,  1.0), vec2(-1.0, -1.0));

    vec2 xz = grid.cameraHeight.xz + corners[gl_VertexIndex] * grid.params.w;
    worldPos = vec3(xz.x, grid.cameraHeight.w, xz.y);
    gl_Position = grid.viewProjection * vec4(worldPos, 1.0);
}
