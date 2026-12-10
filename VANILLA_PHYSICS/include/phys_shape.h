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

#ifndef PHYS_SHAPE_H
#define PHYS_SHAPE_H

#include <stdbool.h>
#include "main.h"
#include "phys_math.h"

/*
 * Every shape is a convex CORE plus a radius: sphere = point + r, capsule = segment + r, box = box + 0.
 * GJK works on the cores only; the radii are added at the end (exact and cheap for round shapes).
 */
struct PMesh;
struct PHull;

typedef struct {
    uint32_t type;      /* VANILLA_PHYSICS_SHAPE_TYPE */
    float radius;       /* sphere / capsule */
    V3 half;            /* box: half extents; capsule: (0, halfHeight, 0); mesh: scale */
    const struct PMesh* mesh;   /* mesh only (the registry never moves it) */
    const struct PHull* hull;   /* convex only: its pose is the hull's MASS frame (phys_hull.h) */
} PShape;

typedef struct {
    const PShape* shape;
    V3 position;
    Q4 rotation;
} PProxy;

bool  shapeFromDesc(const VANILLA_PHYSICS_Shape* in, PShape* out);   /* false = invalid */
Box3  shapeBounds(const PShape* s, V3 position, Q4 rotation);

/* Ray from outside (origin inside the shape = no hit). dir unit length. */
bool  shapeRaycast(const PShape* s, V3 position, Q4 rotation, V3 origin, V3 dir, float maxDistance,
                   float* outDistance, V3* outNormal);

/* Distance between the two shapes' cores (0 = cores overlap) and the closest core points. */
float gjkDistance(const PProxy* a, const PProxy* b, V3* outPointA, V3* outPointB);

/* A GJK / EPA operand: a proxy's core (its radius is NOT included), or `pointCount` world-space points (proxy NULL;
   their convex hull: a mesh triangle). */
typedef struct {
    const PProxy* proxy;
    const V3* points;
    uint32_t pointCount;
} GjkShape;

/* Signed distance between the two cores: > 0 apart (closest points), <= 0 overlapping (EPA: minus the penetration
   depth). outNormal: unit, from A to B (B moves along it to part them); outA / outB: the witness points on the cores.
   A separate path from gjkDistance (which stays as it is for the older shapes). */
float gjkPenetration(const GjkShape* a, const GjkShape* b, V3* outNormal, V3* outA, V3* outB);

/* Do the two shapes overlap (touching counts)? */
bool  shapeOverlap(const PProxy* a, const PProxy* b);

#endif // PHYS_SHAPE_H
