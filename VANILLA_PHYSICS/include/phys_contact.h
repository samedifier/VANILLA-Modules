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

#ifndef PHYS_CONTACT_H
#define PHYS_CONTACT_H

/*
 * Narrow phase: contact manifolds between two shapes.
 *   normal     unit, from A to B (B is pushed along +normal, A along -normal)
 *   point      world, halfway between the two surfaces
 *   separation surface distance along the normal: < 0 = penetrating, > 0 = a speculative point (still apart)
 * Points are made only while separation <= margin. At most 4 (a box resting on a face: its 4 corners).
 */

#include <stdint.h>
#include "phys_shape.h"

#define CONTACT_MAX_POINTS 4

typedef struct {
    V3 point;
    float separation;
} CPoint;

typedef struct {
    V3 normal;
    uint32_t count;
    CPoint p[CONTACT_MAX_POINTS];
} CManifold;

/* Returns out->count (0 = apart by more than margin). Not for meshes (0). */
uint32_t collideShapes(const PShape* sa, V3 pa, Q4 qa, const PShape* sb, V3 pb, Q4 qb, float margin, CManifold* out);

/* A convex shape (A) against a triangle mesh (B): one manifold per surface direction (a box in a corner touches the
 * floor and the wall: 2 manifolds), deepest first. Triangles are one-sided: a shape whose centre is behind one
 * does not touch it. Returns the manifold count (0..CONTACT_MAX_MANIFOLDS); normals from the convex to the mesh. */
#define CONTACT_MAX_MANIFOLDS 4
uint32_t collideMesh(const PShape* convex, V3 pc, Q4 qc, const PShape* mesh, V3 pm, Q4 qm, float margin,
                     CManifold out[CONTACT_MAX_MANIFOLDS]);

/* Does a convex shape touch any triangle of the mesh (both sides count: a trigger around a piece of the level)? */
bool meshOverlap(const PShape* convex, V3 pc, Q4 qc, const PShape* mesh, V3 pm, Q4 qm);

#endif // PHYS_CONTACT_H
