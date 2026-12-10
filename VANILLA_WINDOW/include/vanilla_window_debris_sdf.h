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

/*
 * Debris world SDF (CPU bake, no Vulkan): the static world (triangles + boxes / spheres / capsules) as a signed
 * distance grid for GPU debris. Only a band of VANILLA_SDF_BAND voxels around the surfaces is exact; farther out it
 * reads +band (free). Triangles are one-sided: their front (counter-clockwise) is outside, as physics meshes; a
 * primitive's whole inside is negative (clamped to -band). Voxel i's centre = origin + (i + 0.5) * voxel.
 * Values: int16, distance = value / 32767 * band. Baked in z slabs, one per thread: the result does not depend on
 * the thread count.
 */

#ifndef VANILLA_WINDOW_DEBRIS_SDF_H
#define VANILLA_WINDOW_DEBRIS_SDF_H

#include <stdint.h>
#include <stdbool.h>

#define VANILLA_SDF_BAND        3.0f     /* voxels */
#define VANILLA_SDF_TARGET_CELL 0.1f     /* m: the finest voxel used */
#define VANILLA_SDF_MAX_AXIS    2048u

typedef struct {
    uint32_t type;           /* 1 sphere, 2 box, 3 capsule (local Y) */
    float    position[3];
    float    rotation[4];    /* quaternion x y z w */
    float    size[3];        /* box: half extents; sphere: [0] radius; capsule: [0] radius, [1] half height */
} VANILLA_SdfPrimitive;

typedef struct {
    float    origin[3];
    float    voxel;          /* m */
    float    band;           /* m: VANILLA_SDF_BAND * voxel */
    uint32_t dims[3];
    int16_t* values;         /* dims[0] * dims[1] * dims[2], x fastest (free with VANILLA_sdfFree) */
} VANILLA_Sdf;

/* triangles: world space, 9 floats each. maxBytes: values budget (2 bytes a voxel). false: nothing to bake /
   out of memory (out cleared). */
bool  VANILLA_sdfBake(const float* triangles, uint32_t triangleCount, const VANILLA_SdfPrimitive* primitives,
                      uint32_t primitiveCount, uint64_t maxBytes, uint32_t threads, VANILLA_Sdf* out);
void  VANILLA_sdfFree(VANILLA_Sdf* sdf);
float VANILLA_sdfSample(const VANILLA_Sdf* sdf, const float p[3]);   /* trilinear; +band outside the grid (tests) */

#endif
