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

#include "phys_shape.h"
#include "phys_mesh.h"
#include "phys_hull.h"
#include "phys_contact.h"

static bool finitePositive(float v) { return isfinite(v) && v > 0.0f; }

bool shapeFromDesc(const VANILLA_PHYSICS_Shape* in, PShape* out) {
    *out = (PShape){ in->type, 0.0f, { 0.0f, 0.0f, 0.0f }, NULL, NULL };
    switch (in->type) {
        case VANILLA_PHYSICS_SHAPE_SPHERE:
            if (!finitePositive(in->radius)) { return false; }
            out->radius = in->radius;
            return true;
        case VANILLA_PHYSICS_SHAPE_BOX:
            if (!finitePositive(in->halfExtents[0]) || !finitePositive(in->halfExtents[1]) || !finitePositive(in->halfExtents[2])) { return false; }
            out->half = v3FromArray(in->halfExtents);
            return true;
        case VANILLA_PHYSICS_SHAPE_CAPSULE:
            if (!finitePositive(in->radius) || !isfinite(in->halfHeight) || in->halfHeight < 0.0f) { return false; }
            out->radius = in->radius;
            out->half = v3(0.0f, in->halfHeight, 0.0f);
            return true;
        case VANILLA_PHYSICS_SHAPE_MESH: {
            out->mesh = meshFromHandle(in->mesh);
            if (out->mesh == NULL) { return false; }
            V3 sc = v3FromArray(in->scale);
            if (sc.x == 0.0f && sc.y == 0.0f && sc.z == 0.0f) { sc = v3(1.0f, 1.0f, 1.0f); }
            if (!isfinite(sc.x) || !isfinite(sc.y) || !isfinite(sc.z) || fabsf(sc.x) < 1e-6f || fabsf(sc.y) < 1e-6f || fabsf(sc.z) < 1e-6f) { return false; }
            out->half = sc;
            return true;
        }
        case VANILLA_PHYSICS_SHAPE_CONVEX:
            out->hull = hullFromHandle(in->convex);
            return out->hull != NULL;
        default:
            return false;
    }
}

Box3 shapeBounds(const PShape* s, V3 p, Q4 q) {
    V3 e;
    switch (s->type) {
        case VANILLA_PHYSICS_SHAPE_SPHERE:
            e = v3(s->radius, s->radius, s->radius);
            break;
        case VANILLA_PHYSICS_SHAPE_BOX: {
            const V3 ax = v3Abs(q4Rotate(q, v3(s->half.x, 0.0f, 0.0f)));
            const V3 ay = v3Abs(q4Rotate(q, v3(0.0f, s->half.y, 0.0f)));
            const V3 az = v3Abs(q4Rotate(q, v3(0.0f, 0.0f, s->half.z)));
            e = v3Add(v3Add(ax, ay), az);
            break;
        }
        case VANILLA_PHYSICS_SHAPE_CONVEX: {   /* the hull's box (mass frame), turned */
            const Box3 b = s->hull->bounds;
            const V3 c = v3Mul(v3Add(b.min, b.max), 0.5f), h = v3Mul(v3Sub(b.max, b.min), 0.5f);
            const V3 ax = v3Abs(q4Rotate(q, v3(h.x, 0.0f, 0.0f)));
            const V3 ay = v3Abs(q4Rotate(q, v3(0.0f, h.y, 0.0f)));
            const V3 az = v3Abs(q4Rotate(q, v3(0.0f, 0.0f, h.z)));
            e = v3Add(v3Add(ax, ay), az);
            p = v3Add(p, q4Rotate(q, c));
            break;
        }
        case VANILLA_PHYSICS_SHAPE_MESH: {   /* the mesh's scaled box, turned */
            const Box3 b = s->mesh->bounds;
            const V3 c0 = v3Mul(v3Add(b.min, b.max), 0.5f), h0 = v3Mul(v3Sub(b.max, b.min), 0.5f);
            const V3 c = v3(c0.x * s->half.x, c0.y * s->half.y, c0.z * s->half.z);
            const V3 h = v3Abs(v3(h0.x * s->half.x, h0.y * s->half.y, h0.z * s->half.z));
            const V3 ax = v3Abs(q4Rotate(q, v3(h.x, 0.0f, 0.0f)));
            const V3 ay = v3Abs(q4Rotate(q, v3(0.0f, h.y, 0.0f)));
            const V3 az = v3Abs(q4Rotate(q, v3(0.0f, 0.0f, h.z)));
            e = v3Add(v3Add(ax, ay), az);
            p = v3Add(p, q4Rotate(q, c));
            break;
        }
        default: {   /* capsule */
            const V3 a = v3Abs(q4Rotate(q, s->half));
            e = v3Add(a, v3(s->radius, s->radius, s->radius));
            break;
        }
    }
    return (Box3){ v3Sub(p, e), v3Add(p, e) };
}

/* ---------------------------------------------------------------- raycasts (local space) */

/* Ray vs sphere at c; o outside. */
static bool raySphere(V3 o, V3 d, V3 c, float r, float* t) {
    const V3 m = v3Sub(o, c);
    const float b = v3Dot(m, d);
    const float cc = v3Dot(m, m) - r * r;
    if (cc > 0.0f && b > 0.0f) { return false; }
    const float disc = b * b - cc;
    if (disc < 0.0f) { return false; }
    *t = -b - sqrtf(disc);
    return true;
}

static bool rayBox(V3 o, V3 d, V3 h, float maxT, float* outT, V3* outN) {
    if (fabsf(o.x) <= h.x && fabsf(o.y) <= h.y && fabsf(o.z) <= h.z) { return false; }

    const float oa[3] = { o.x, o.y, o.z }, da[3] = { d.x, d.y, d.z }, ha[3] = { h.x, h.y, h.z };
    float tEnter = -INFINITY, tExit = INFINITY;
    int axis = 0;
    float sign = 0.0f;
    for (int i = 0; i < 3; i++) {
        if (fabsf(da[i]) < 1e-12f) {
            if (oa[i] < -ha[i] || oa[i] > ha[i]) { return false; }
            continue;
        }
        const float inv = 1.0f / da[i];
        float t1 = (-ha[i] - oa[i]) * inv, t2 = (ha[i] - oa[i]) * inv;
        float s = -1.0f;              /* entering through the -h face */
        if (t1 > t2) { const float tmp = t1; t1 = t2; t2 = tmp; s = 1.0f; }
        if (t1 > tEnter) { tEnter = t1; axis = i; sign = s; }
        if (t2 < tExit) { tExit = t2; }
        if (tEnter > tExit) { return false; }
    }
    if (tEnter < 0.0f || tEnter > maxT) { return false; }
    float n[3] = { 0.0f, 0.0f, 0.0f };
    n[axis] = sign;
    *outT = tEnter;
    *outN = v3(n[0], n[1], n[2]);
    return true;
}

static bool rayCapsule(V3 o, V3 d, float h, float r, float maxT, float* outT, V3* outN) {
    float cy = o.y;
    if (cy > h) { cy = h; }
    if (cy < -h) { cy = -h; }
    if (v3Len2(v3Sub(o, v3(0.0f, cy, 0.0f))) <= r * r) { return false; }   /* inside */

    float best = INFINITY;
    V3 n = { 0.0f, 0.0f, 0.0f };

    const float a = d.x * d.x + d.z * d.z;
    if (a > 1e-12f) {
        const float b = o.x * d.x + o.z * d.z;
        const float c = o.x * o.x + o.z * o.z - r * r;
        const float disc = b * b - a * c;
        if (disc >= 0.0f) {
            const float t = (-b - sqrtf(disc)) / a;
            const float y = o.y + d.y * t;
            if (t >= 0.0f && y >= -h && y <= h) {
                best = t;
                n = v3Mul(v3(o.x + d.x * t, 0.0f, o.z + d.z * t), 1.0f / r);
            }
        }
    }
    for (int k = 0; k < 2; k++) {
        const V3 c = v3(0.0f, k ? h : -h, 0.0f);
        float t;
        if (raySphere(o, d, c, r, &t) && t >= 0.0f && t < best) {
            best = t;
            n = v3Mul(v3Sub(v3MulAdd(o, d, t), c), 1.0f / r);
        }
    }
    if (best > maxT) { return false; }
    *outT = best;
    *outN = n;
    return true;
}

/* Ray vs convex hull (local space): the face planes clip the ray; origin inside = no hit. */
static bool rayHull(const PHull* h, V3 o, V3 d, float maxT, float* outT, V3* outN) {
    float enter = -INFINITY, leave = maxT;
    V3 n = { 0.0f, 0.0f, 0.0f };
    bool outside = false;
    for (uint32_t f = 0; f < h->faceCount; f++) {
        const HullFace* face = &h->faces[f];
        const float dist = v3Dot(face->normal, o) - face->offset, den = v3Dot(face->normal, d);
        outside |= dist > 0.0f;
        if (den == 0.0f) { if (dist > 0.0f) { return false; } continue; }
        const float t = -dist / den;
        if (den < 0.0f) { if (t > enter) { enter = t; n = face->normal; } }
        else if (t < leave) { leave = t; }
        if (enter > leave) { return false; }
    }
    if (!outside || enter < 0.0f || enter > maxT) { return false; }
    *outT = enter;
    *outN = n;
    return true;
}

bool shapeRaycast(const PShape* s, V3 p, Q4 q, V3 origin, V3 dir, float maxDistance, float* outDistance, V3* outNormal) {
    const V3 o = q4RotateInv(q, v3Sub(origin, p));
    const V3 d = q4RotateInv(q, dir);
    float t = 0.0f;
    V3 n = { 0.0f, 0.0f, 0.0f };
    bool hit = false;

    switch (s->type) {
        case VANILLA_PHYSICS_SHAPE_SPHERE:
            if (v3Len2(o) > s->radius * s->radius && raySphere(o, d, v3(0.0f, 0.0f, 0.0f), s->radius, &t) && t >= 0.0f && t <= maxDistance) {
                n = v3Mul(v3MulAdd(o, d, t), 1.0f / s->radius);
                hit = true;
            }
            break;
        case VANILLA_PHYSICS_SHAPE_BOX:
            hit = rayBox(o, d, s->half, maxDistance, &t, &n);
            break;
        case VANILLA_PHYSICS_SHAPE_CONVEX:
            hit = rayHull(s->hull, o, d, maxDistance, &t, &n);
            break;
        case VANILLA_PHYSICS_SHAPE_MESH: {   /* into unscaled mesh space: t stays the same along d / scale */
            const V3 inv = v3(1.0f / s->half.x, 1.0f / s->half.y, 1.0f / s->half.z);
            const V3 mo = v3(o.x * inv.x, o.y * inv.y, o.z * inv.z), md = v3(d.x * inv.x, d.y * inv.y, d.z * inv.z);
            hit = meshRaycast(s->mesh, mo, md, maxDistance, &t, &n, NULL);
            if (hit) { n = v3Normalize(v3(n.x * inv.x, n.y * inv.y, n.z * inv.z)); }   /* normals: inverse transpose */
            break;
        }
        default:
            hit = rayCapsule(o, d, s->half.y, s->radius, maxDistance, &t, &n);
            break;
    }
    if (!hit) { return false; }
    *outDistance = t;
    *outNormal = v3Normalize(q4Rotate(q, n));
    return true;
}

/* ---------------------------------------------------------------- GJK */

typedef struct { V3 a, b, w; } SVert;   /* w = a - b, a point of the Minkowski difference */

static V3 coreSupportLocal(const PShape* s, V3 d) {
    switch (s->type) {
        case VANILLA_PHYSICS_SHAPE_SPHERE:
            return v3(0.0f, 0.0f, 0.0f);
        case VANILLA_PHYSICS_SHAPE_BOX:
            return v3(d.x >= 0.0f ? s->half.x : -s->half.x, d.y >= 0.0f ? s->half.y : -s->half.y, d.z >= 0.0f ? s->half.z : -s->half.z);
        case VANILLA_PHYSICS_SHAPE_CONVEX:
            return s->hull->vertices[hullSupportIndex(s->hull, d)];
        default:
            return v3(0.0f, d.y >= 0.0f ? s->half.y : -s->half.y, 0.0f);
    }
}

static V3 coreSupport(const PProxy* p, V3 d) {
    return v3Add(p->position, q4Rotate(p->rotation, coreSupportLocal(p->shape, q4RotateInv(p->rotation, d))));
}

static SVert supportPair(const PProxy* A, const PProxy* B, V3 d) {
    SVert v;
    v.a = coreSupport(A, d);
    v.b = coreSupport(B, v3Neg(d));
    v.w = v3Sub(v.a, v.b);
    return v;
}

/* Closest point to the origin on the simplex; the simplex is reduced to the vertices that support it and
   lambda gets their barycentric weights. Returns 4 vertices only when the origin is inside the tetrahedron. */
static V3 solveSegment(SVert* s, int* n, float* l) {
    const V3 a = s[0].w, ab = v3Sub(s[1].w, a);
    const float den = v3Dot(ab, ab);
    const float t = den > 0.0f ? -v3Dot(a, ab) / den : 0.0f;
    if (t <= 0.0f) { *n = 1; l[0] = 1.0f; return a; }
    if (t >= 1.0f) { s[0] = s[1]; *n = 1; l[0] = 1.0f; return s[0].w; }
    *n = 2; l[0] = 1.0f - t; l[1] = t;
    return v3MulAdd(a, ab, t);
}

static V3 solveTriangle(SVert* s, int* n, float* l) {
    const V3 a = s[0].w, b = s[1].w, c = s[2].w;
    const V3 ab = v3Sub(b, a), ac = v3Sub(c, a);

    const float d1 = -v3Dot(ab, a), d2 = -v3Dot(ac, a);
    if (d1 <= 0.0f && d2 <= 0.0f) { *n = 1; l[0] = 1.0f; return a; }

    const float d3 = -v3Dot(ab, b), d4 = -v3Dot(ac, b);
    if (d3 >= 0.0f && d4 <= d3) { s[0] = s[1]; *n = 1; l[0] = 1.0f; return b; }

    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
        const float v = d1 / (d1 - d3);
        *n = 2; l[0] = 1.0f - v; l[1] = v;
        return v3MulAdd(a, ab, v);
    }

    const float d5 = -v3Dot(ab, c), d6 = -v3Dot(ac, c);
    if (d6 >= 0.0f && d5 <= d6) { s[0] = s[2]; *n = 1; l[0] = 1.0f; return c; }

    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
        const float w = d2 / (d2 - d6);
        s[1] = s[2]; *n = 2; l[0] = 1.0f - w; l[1] = w;
        return v3MulAdd(a, ac, w);
    }

    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
        const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        s[0] = s[1]; s[1] = s[2]; *n = 2; l[0] = 1.0f - w; l[1] = w;
        return v3Lerp(b, c, w);
    }

    const float sum = va + vb + vc;
    if (!(sum > 0.0f)) {   /* degenerate (collinear) triangle: best of its edges */
        SVert best[2] = { 0 }; int bn = 0; float bl[2] = { 0 }; V3 bp = { 0 }; float bd = INFINITY;
        const int e[3][2] = { { 0, 1 }, { 0, 2 }, { 1, 2 } };
        for (int i = 0; i < 3; i++) {
            SVert t[2] = { s[e[i][0]], s[e[i][1]] }; int tn = 2; float tl[2] = { 0 };
            const V3 p = solveSegment(t, &tn, tl);
            const float dd = v3Len2(p);
            if (dd < bd) { bd = dd; bp = p; bn = tn; best[0] = t[0]; best[1] = t[1]; bl[0] = tl[0]; bl[1] = tl[1]; }
        }
        s[0] = best[0]; s[1] = best[1]; *n = bn; l[0] = bl[0]; l[1] = bl[1];
        return bp;
    }
    const float inv = 1.0f / sum;
    const float v = vb * inv, w = vc * inv;
    *n = 3; l[0] = 1.0f - v - w; l[1] = v; l[2] = w;
    return v3Add(a, v3Add(v3Mul(ab, v), v3Mul(ac, w)));
}

static V3 solveTetra(SVert* s, int* n, float* l) {
    static const int face[4][4] = { { 0, 1, 2, 3 }, { 0, 2, 3, 1 }, { 0, 3, 1, 2 }, { 1, 3, 2, 0 } };   /* 3 + opposite */

    bool outside[4];
    bool any = false;
    for (int f = 0; f < 4; f++) {
        const V3 a = s[face[f][0]].w, b = s[face[f][1]].w, c = s[face[f][2]].w, d = s[face[f][3]].w;
        const V3 nrm = v3Cross(v3Sub(b, a), v3Sub(c, a));
        const float so = -v3Dot(nrm, a);              /* origin side */
        const float sd = v3Dot(nrm, v3Sub(d, a));     /* opposite vertex side */
        const float scale = v3Len2(nrm) * (v3Len2(v3Sub(d, a)) + 1e-30f);
        if (sd * sd <= 1e-12f * scale) { outside[f] = true; }   /* flat tetrahedron: try every face */
        else { outside[f] = so * sd < 0.0f; }
        any |= outside[f];
    }
    if (!any) { *n = 4; return v3(0.0f, 0.0f, 0.0f); }

    SVert best[3] = { 0 }; int bn = 0; float bl[3] = { 0 }; V3 bp = { 0 }; float bd = INFINITY;
    for (int f = 0; f < 4; f++) {
        if (!outside[f]) { continue; }
        SVert t[3] = { s[face[f][0]], s[face[f][1]], s[face[f][2]] }; int tn = 3; float tl[3] = { 0 };
        const V3 p = solveTriangle(t, &tn, tl);
        const float dd = v3Len2(p);
        if (dd < bd) {
            bd = dd; bp = p; bn = tn;
            for (int i = 0; i < tn; i++) { best[i] = t[i]; bl[i] = tl[i]; }
        }
    }
    for (int i = 0; i < bn; i++) { s[i] = best[i]; l[i] = bl[i]; }
    *n = bn;
    return bp;
}

float gjkDistance(const PProxy* A, const PProxy* B, V3* outA, V3* outB) {
    SVert s[4];
    float l[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    int n = 1;

    V3 d = v3Sub(B->position, A->position);
    if (v3Len2(d) < 1e-20f) { d = v3(1.0f, 0.0f, 0.0f); }
    s[0] = supportPair(A, B, d);

    V3 p = s[0].w;
    bool overlap = false;
    for (int iter = 0; iter < 48; iter++) {
        switch (n) {
            case 1: p = s[0].w; l[0] = 1.0f; break;
            case 2: p = solveSegment(s, &n, l); break;
            case 3: p = solveTriangle(s, &n, l); break;
            default: p = solveTetra(s, &n, l); break;
        }
        if (n == 4) { overlap = true; break; }

        const float dist2 = v3Len2(p);
        if (dist2 < 1e-12f) { overlap = true; break; }

        const SVert v = supportPair(A, B, v3Neg(p));
        if (dist2 - v3Dot(p, v.w) <= 1e-6f * dist2) { break; }   /* no vertex closer: converged */

        bool dup = false;
        for (int i = 0; i < n; i++) {
            if (v3Len2(v3Sub(s[i].w, v.w)) < 1e-14f) { dup = true; break; }
        }
        if (dup) { break; }
        s[n++] = v;
    }

    V3 pa = { 0.0f, 0.0f, 0.0f }, pb = { 0.0f, 0.0f, 0.0f };
    const int m = n < 4 ? n : 4;
    for (int i = 0; i < m; i++) {
        pa = v3MulAdd(pa, s[i].a, l[i]);
        pb = v3MulAdd(pb, s[i].b, l[i]);
    }
    if (outA) { *outA = pa; }
    if (outB) { *outB = pb; }
    return overlap ? 0.0f : sqrtf(v3Len2(p));
}

/* ---------------------------------------------------------------- GJK + EPA (convex hulls; any GjkShape) */

static V3 gjkSupport(const GjkShape* s, V3 d) {
    if (s->proxy != NULL) { return coreSupport(s->proxy, d); }
    uint32_t best = 0;
    float bestDot = v3Dot(s->points[0], d);
    for (uint32_t i = 1; i < s->pointCount; i++) {
        const float dot = v3Dot(s->points[i], d);
        if (dot > bestDot) { bestDot = dot; best = i; }
    }
    return s->points[best];
}

static SVert gjkPair(const GjkShape* A, const GjkShape* B, V3 d) {
    SVert v;
    v.a = gjkSupport(A, d);
    v.b = gjkSupport(B, v3Neg(d));
    v.w = v3Sub(v.a, v.b);
    return v;
}

static V3 gjkCentre(const GjkShape* s) {
    if (s->proxy != NULL) { return s->proxy->position; }
    V3 c = v3(0.0f, 0.0f, 0.0f);
    for (uint32_t i = 0; i < s->pointCount; i++) { c = v3Add(c, s->points[i]); }
    return v3Mul(c, 1.0f / (float)s->pointCount);
}

#define EPA_MAX_VERTICES 64
#define EPA_MAX_FACES    128
#define EPA_MAX_EDGES    96

typedef struct { uint8_t v[3]; bool alive; V3 n; float d; } EpaFace;

static bool epaFace(EpaFace* f, const SVert* v, uint8_t a, uint8_t b, uint8_t c) {
    const V3 n = v3Cross(v3Sub(v[b].w, v[a].w), v3Sub(v[c].w, v[a].w));
    const float len = v3Len(n);
    if (!(len > 1e-20f)) { return false; }
    f->v[0] = a; f->v[1] = b; f->v[2] = c;
    f->alive = true;
    f->n = v3Mul(n, 1.0f / len);
    f->d = v3Dot(f->n, v[a].w);
    return true;
}

/* The simplex grown to a tetrahedron around the origin (GJK stopped on a touching simplex of 1..3 vertices). */
static int epaComplete(const GjkShape* A, const GjkShape* B, SVert* s, int n, float scale) {
    static const V3 axes[6] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
    const float eps = 1e-6f * scale;
    while (n < 4) {
        V3 dirs[6];
        int dirCount = 0;
        if (n == 1) {
            for (int i = 0; i < 6; i++) { dirs[dirCount++] = axes[i]; }
        } else if (n == 2) {
            const V3 u = v3Sub(s[1].w, s[0].w);
            const V3 a = fabsf(u.x) < fabsf(u.y) ? (fabsf(u.x) < fabsf(u.z) ? axes[0] : axes[4]) : (fabsf(u.y) < fabsf(u.z) ? axes[2] : axes[4]);
            const V3 p1 = v3Normalize(v3Cross(u, a)), p2 = v3Normalize(v3Cross(u, p1));
            dirs[dirCount++] = p1; dirs[dirCount++] = v3Neg(p1); dirs[dirCount++] = p2; dirs[dirCount++] = v3Neg(p2);
        } else {
            const V3 nn = v3Normalize(v3Cross(v3Sub(s[1].w, s[0].w), v3Sub(s[2].w, s[0].w)));
            dirs[dirCount++] = nn; dirs[dirCount++] = v3Neg(nn);
        }
        bool grown = false;
        for (int i = 0; i < dirCount && !grown; i++) {
            const SVert v = gjkPair(A, B, dirs[i]);
            float extent;
            if (n == 1) { extent = v3Len(v3Sub(v.w, s[0].w)); }
            else if (n == 2) {
                const V3 u = v3Sub(s[1].w, s[0].w);
                extent = v3Len(v3Cross(u, v3Sub(v.w, s[0].w))) / (v3Len(u) + 1e-30f);
            } else {
                const V3 nn = v3Normalize(v3Cross(v3Sub(s[1].w, s[0].w), v3Sub(s[2].w, s[0].w)));
                extent = fabsf(v3Dot(nn, v3Sub(v.w, s[0].w)));
            }
            if (extent > eps) { s[n++] = v; grown = true; }
        }
        if (!grown) { return n; }
    }
    return n;
}

static float epa(const GjkShape* A, const GjkShape* B, SVert* simplex, int n, float scale, V3* outNormal, V3* outA, V3* outB) {
    SVert v[EPA_MAX_VERTICES];
    EpaFace faces[EPA_MAX_FACES];
    n = epaComplete(A, B, simplex, n, scale);
    if (n < 4) {   /* flat contact the simplex cannot leave: depth 0 along the centres */
        V3 d = v3Sub(gjkCentre(B), gjkCentre(A));
        *outNormal = v3Len2(d) > 1e-20f ? v3Normalize(d) : v3(0.0f, 1.0f, 0.0f);
        *outA = simplex[0].a;
        *outB = simplex[0].b;
        return 0.0f;
    }
    for (int i = 0; i < 4; i++) { v[i] = simplex[i]; }
    int vc = 4, fc = 0;
    static const uint8_t tet[4][3] = { { 0, 1, 2 }, { 0, 3, 1 }, { 0, 2, 3 }, { 1, 3, 2 } };
    const V3 centre = v3Mul(v3Add(v3Add(v[0].w, v[1].w), v3Add(v[2].w, v[3].w)), 0.25f);
    for (int f = 0; f < 4; f++) {
        uint8_t a = tet[f][0], b = tet[f][1], c = tet[f][2];
        if (v3Dot(v3Cross(v3Sub(v[b].w, v[a].w), v3Sub(v[c].w, v[a].w)), v3Sub(centre, v[a].w)) > 0.0f) { const uint8_t x = b; b = c; c = x; }
        if (!epaFace(&faces[fc], v, a, b, c)) { return 0.0f; }
        fc++;
    }
    const float tolerance = 1e-5f * scale;
    int best = 0;
    for (int iter = 0; iter < EPA_MAX_VERTICES; iter++) {
        best = -1;
        for (int f = 0; f < fc; f++) { if (faces[f].alive && (best < 0 || faces[f].d < faces[best].d)) { best = f; } }
        if (best < 0) { return 0.0f; }
        const EpaFace* closest = &faces[best];
        const SVert w = gjkPair(A, B, closest->n);
        if (v3Dot(w.w, closest->n) - closest->d < tolerance || vc == EPA_MAX_VERTICES) { break; }
        /* faces that see w go; their outline (edges used once) gets new faces to w */
        uint8_t edges[EPA_MAX_EDGES][2];
        int ec = 0;
        bool full = false;
        for (int f = 0; f < fc; f++) {
            if (!faces[f].alive || v3Dot(faces[f].n, v3Sub(w.w, v[faces[f].v[0]].w)) <= 0.0f) { continue; }
            faces[f].alive = false;
            for (int k = 0; k < 3; k++) {
                const uint8_t a = faces[f].v[k], b = faces[f].v[(k + 1) % 3];
                int found = -1;
                for (int e = 0; e < ec; e++) { if (edges[e][0] == b && edges[e][1] == a) { found = e; break; } }
                if (found >= 0) { edges[found][0] = edges[--ec][0]; edges[found][1] = edges[ec][1]; continue; }
                if (ec == EPA_MAX_EDGES) { full = true; break; }
                edges[ec][0] = a; edges[ec][1] = b; ec++;
            }
        }
        const uint8_t wi = (uint8_t)vc;
        v[vc++] = w;
        /* compact the dead faces, then add */
        int live = 0;
        for (int f = 0; f < fc; f++) { if (faces[f].alive) { faces[live++] = faces[f]; } }
        fc = live;
        bool bad = full || fc + ec > EPA_MAX_FACES;
        for (int e = 0; e < ec && !bad; e++) {
            bad = !epaFace(&faces[fc], v, edges[e][0], edges[e][1], wi);
            if (!bad) { fc++; }
        }
        if (bad) {   /* numerical trouble: the best face found so far (recomputed from what is left) */
            best = -1;
            for (int f = 0; f < fc; f++) { if (faces[f].alive && (best < 0 || faces[f].d < faces[best].d)) { best = f; } }
            if (best < 0) { return 0.0f; }
            break;
        }
    }
    best = -1;   /* the closest face of what is left (the same one when it converged) */
    for (int f = 0; f < fc; f++) { if (faces[f].alive && (best < 0 || faces[f].d < faces[best].d)) { best = f; } }
    if (best < 0) { return 0.0f; }
    const EpaFace* f = &faces[best];
    /* the origin's projection on the face -> barycentric -> witness points */
    const V3 p = v3Mul(f->n, f->d);
    const V3 a = v[f->v[0]].w, b = v[f->v[1]].w, c = v[f->v[2]].w;
    const float areaA = v3Dot(v3Cross(v3Sub(b, p), v3Sub(c, p)), f->n);
    const float areaB = v3Dot(v3Cross(v3Sub(c, p), v3Sub(a, p)), f->n);
    const float areaC = v3Dot(v3Cross(v3Sub(a, p), v3Sub(b, p)), f->n);
    const float sum = areaA + areaB + areaC;
    float la = 1.0f / 3.0f, lb = 1.0f / 3.0f, lc = 1.0f / 3.0f;
    if (sum > 1e-30f) { la = areaA / sum; lb = areaB / sum; lc = areaC / sum; }
    *outA = v3Add(v3Add(v3Mul(v[f->v[0]].a, la), v3Mul(v[f->v[1]].a, lb)), v3Mul(v[f->v[2]].a, lc));
    *outB = v3Add(v3Add(v3Mul(v[f->v[0]].b, la), v3Mul(v[f->v[1]].b, lb)), v3Mul(v[f->v[2]].b, lc));
    *outNormal = f->n;
    return -maxF(f->d, 0.0f);
}

float gjkPenetration(const GjkShape* A, const GjkShape* B, V3* outNormal, V3* outA, V3* outB) {
    SVert s[4];
    float l[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    int n = 1;
    V3 d = v3Sub(gjkCentre(B), gjkCentre(A));
    if (v3Len2(d) < 1e-20f) { d = v3(1.0f, 0.0f, 0.0f); }
    s[0] = gjkPair(A, B, d);
    float scale = v3Len(s[0].w);

    V3 p = s[0].w;
    bool overlap = false;
    for (int iter = 0; iter < 48; iter++) {
        switch (n) {
            case 1: p = s[0].w; l[0] = 1.0f; break;
            case 2: p = solveSegment(s, &n, l); break;
            case 3: p = solveTriangle(s, &n, l); break;
            default: p = solveTetra(s, &n, l); break;
        }
        if (n == 4) { overlap = true; break; }
        const float dist2 = v3Len2(p);
        if (dist2 < 1e-12f) { overlap = true; break; }
        const SVert v = gjkPair(A, B, v3Neg(p));
        scale = maxF(scale, v3Len(v.w));
        if (dist2 - v3Dot(p, v.w) <= 1e-6f * dist2) { break; }
        bool dup = false;
        for (int i = 0; i < n; i++) { if (v3Len2(v3Sub(s[i].w, v.w)) < 1e-14f) { dup = true; break; } }
        if (dup) { break; }
        s[n++] = v;
    }
    if (overlap) { return epa(A, B, s, n, maxF(scale, 1e-3f), outNormal, outA, outB); }
    V3 pa = { 0.0f, 0.0f, 0.0f }, pb = { 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < n; i++) {
        pa = v3MulAdd(pa, s[i].a, l[i]);
        pb = v3MulAdd(pb, s[i].b, l[i]);
    }
    const float dist = sqrtf(v3Len2(p));
    *outNormal = v3Mul(p, -1.0f / dist);   /* p = pa - pb */
    *outA = pa;
    *outB = pb;
    return dist;
}

bool shapeOverlap(const PProxy* a, const PProxy* b) {
    const bool meshA = a->shape->type == VANILLA_PHYSICS_SHAPE_MESH, meshB = b->shape->type == VANILLA_PHYSICS_SHAPE_MESH;
    if (meshA && meshB) { return false; }
    if (meshA) { return meshOverlap(b->shape, b->position, b->rotation, a->shape, a->position, a->rotation); }
    if (meshB) { return meshOverlap(a->shape, a->position, a->rotation, b->shape, b->position, b->rotation); }
    const float r = a->shape->radius + b->shape->radius;
    return gjkDistance(a, b, NULL, NULL) <= r;
}
