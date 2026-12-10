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

/* Convex hulls: the shape a DYNAMIC body can have when a box / sphere / capsule does not fit (rocks, helmets, barrels).
   Registered once (createConvex) from any point cloud (a model's vertices, already scaled) and shared by every body
   that uses it. Made at registration, deterministically:
     - points welded; more than HULL_MAX_VERTICES -> the support points along a fixed set of directions are taken
       (farthest-point order), so the hull keeps its outline with at most HULL_MAX_VERTICES corners;
     - hull built incrementally, coplanar triangles merged into polygon faces (a box is 6 faces, 12 edges);
     - mass properties of the solid (uniform density): volume, centre of mass, inertia tensor -> principal axes.
   The hull is STORED in its mass frame (origin = centre of mass, axes = principal axes, so the inertia is diagonal
   like every other shape's); `center` + `rotation` say where that frame is in the input's space. */

#ifndef PHYS_HULL_H
#define PHYS_HULL_H

#include <stdbool.h>
#include <stdint.h>
#include "phys_math.h"

#define HULL_MAX_VERTICES 64
#define HULL_MAX_FACES    (2 * HULL_MAX_VERTICES - 4)
#define HULL_MAX_EDGES    (3 * HULL_MAX_VERTICES - 6)

typedef struct {
    V3       normal;     /* outward, unit */
    float    offset;     /* plane: dot(normal, x) = offset (hull space) */
    uint16_t first;      /* into faceVertices; counter-clockwise seen from outside */
    uint16_t count;
} HullFace;

typedef struct {
    uint8_t a, b;            /* vertices */
    uint8_t faceA, faceB;    /* faceA walks a -> b, faceB walks b -> a */
} HullEdge;

typedef struct PHull {
    V3*       vertices;      /* hull (mass) space */
    uint32_t  vertexCount;
    HullFace* faces;
    uint32_t  faceCount;
    uint8_t*  faceVertices;
    uint32_t  faceVertexCount;
    HullEdge* edges;
    uint32_t  edgeCount;
    Box3      bounds;        /* hull space */
    float     volume;
    V3        inertia;       /* principal moments per kg (diagonal in hull space): body inertia = mass * inertia */
    V3        center;        /* the mass frame in the input's space: input = center + rotate(rotation, hull) */
    Q4        rotation;
    uint32_t  users;         /* bodies using it: destroy refuses while > 0 */
    uint8_t   generation;
    bool      alive;
} PHull;

/* Registry. Handles: (index << 8) | generation, never 0. False: fewer than 4 usable points, flat / degenerate cloud,
   bad numbers. */
bool   hullCreate(const float* positions, uint32_t pointCount, uint32_t* outHandle);
bool   hullDestroy(uint32_t handle);   /* false: unknown handle or still used */
PHull* hullFromHandle(uint32_t handle);
void   hullFreeAll(void);

/* The vertex farthest along d (hull space); ties: the lower index (deterministic). */
static inline uint32_t hullSupportIndex(const PHull* h, V3 d) {
    uint32_t best = 0;
    float bestDot = v3Dot(h->vertices[0], d);
    for (uint32_t i = 1; i < h->vertexCount; i++) {
        const float dot = v3Dot(h->vertices[i], d);
        if (dot > bestDot) { bestDot = dot; best = i; }
    }
    return best;
}

#endif // PHYS_HULL_H
