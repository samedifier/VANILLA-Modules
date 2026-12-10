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

// VANILLA WINDOW internal pass: rounded window corners + window border (VANILLA_setWindowCornerRadius,
// VANILLA_setWindowBorder). Last draws on the swapchain image, same shader, two pipelines:
//   border (color.a = 1): border colour over the frame inside a band of `width` px along the rounded edge
//                         (blend src alpha, RGB only)
//   mask   (color.a = 0): (0, 0, 0, coverage) with blend color = dst * srcAlpha, alpha = coverage
//                         -> premultiplied fade at the corners, alpha 1 inside.
// Embedded into the module (include/vanilla_window_corners_spv.h).

layout(push_constant) uniform Push {
    vec2 size;      // swapchain extent in pixels
    float radius;   // corner radius in pixels (0 = square)
    float width;    // border width in pixels
    vec4 color;     // border colour (rgb), a = 1 border pass / 0 mask pass
} push;

layout(location = 0) out vec4 outColor;

void main() {
    const vec2 halfSize = push.size * 0.5;
    const vec2 q = abs(gl_FragCoord.xy - halfSize) - (halfSize - vec2(push.radius));
    const float distance = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - push.radius;   // < 0 inside

    if (push.color.a > 0.5) {
        const float band = clamp(distance + push.width + 0.5, 0.0, 1.0);   // 1 within `width` of the edge
        outColor = vec4(push.color.rgb, band);
    }
    else {
        outColor = vec4(0.0, 0.0, 0.0, clamp(0.5 - distance, 0.0, 1.0));
    }
}
