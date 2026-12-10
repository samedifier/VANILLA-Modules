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

/* Triangle meshes for static / kinematic bodies (level geometry). A mesh is registered once (createMesh) and shared
   by every body that uses it; bodies scale it (shape.scale). Made at registration:
     - vertices welded by exact position (glTF splits them at UV / normal seams), so neighbours share edges;
     - a static BVH over the triangles (median split, leaves of up to MESH_LEAF triangles), deterministic;
     - per triangle, which edges are "active": an open edge or a convex one with a real bend. Contacts on an
       inactive edge (a flat or concave seam inside a surface) use the face normal, so things slide over seams. */

#ifndef PHYS_MESH_H
#define PHYS_MESH_H

#include <stdbool.h>
#include <stdint.h>
#include "phys_math.h"

#define MESH_LEAF 4

typedef struct {
    Box3 box;
    uint32_t first;    /* leaf: first triangle (triangles are stored in tree order); inner: right child */
    uint32_t count;    /* leaf: triangle count; inner: 0 (left child = this + 1) */
} MeshNode;

typedef struct PMesh {
    V3*       vertices;
    uint32_t  vertexCount;
    uint32_t (*triangles)[3];
    uint8_t*  activeEdges;   /* per triangle: bit k = edge (v[k], v[k+1 mod 3]) is active */
    uint32_t  triangleCount;
    MeshNode* nodes;
    uint32_t  nodeCount;
    Box3      bounds;
    uint32_t  users;         /* bodies using it: destroyMesh refuses while > 0 */
    uint8_t   generation;
    bool      alive;
} PMesh;

/* Registry. Handles: (index << 8) | generation, never 0. */
bool         meshCreate(const float* positions, uint32_t vertexCount, const uint32_t* indices, uint32_t triangleCount, uint32_t* outHandle);
bool         meshDestroy(uint32_t handle);   /* false: unknown handle or still used */
PMesh*       meshFromHandle(uint32_t handle);
void         meshFreeAll(void);

/* Triangles whose box overlaps `box` (mesh space, unscaled). Writes up to max indices, returns how many there are
   (may be more than max). Tree order: deterministic. */
uint32_t     meshQueryBox(const PMesh* m, Box3 box, uint32_t* out, uint32_t max);

/* Closest triangle hit by o + t * d, t in [0, maxT] (mesh space; d need not be unit). Both sides count. Returns the
   triangle's normal facing the ray's origin side. */
bool         meshRaycast(const PMesh* m, V3 o, V3 d, float maxT, float* outT, V3* outNormal, uint32_t* outTriangle);

#endif // PHYS_MESH_H
