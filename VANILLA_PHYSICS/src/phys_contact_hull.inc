/*
 * VANILLA Modules
 * Copyright (C) 2026 Samed
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2 only,
 * as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the LICENSE file for the full license text.
 */

/* Included by phys_contact.c. Pairs with a convex hull (against hull / box / sphere / capsule; triangles: hullTri in
 * phys_contact.c). The normal comes from GJK (apart) / EPA (cores overlapping) on the cores; then, like box-box:
 *   polytope - polytope  the two faces most aligned with the normal; the better aligned one is the reference, the
 *                        other is clipped to its side planes -> up to 4 points (edge - edge: one point)
 *   polytope - capsule   a segment lying along the polytope's face: clipped to the face -> 2 points
 *   otherwise            one point (the witness points)
 * A box is a polytope here too (its 6 faces). Fixed operation order everywhere (determinism). */

#include "phys_hull.h"

#define HULL_POLY_MAX     (HULL_MAX_VERTICES + 8)   /* a face's vertices (+ what clipping adds per plane: the face's own count) */
#define HULL_CLIP_MAX     (2 * HULL_MAX_VERTICES + 8)
#define HULL_FACE_COS     0.7f    /* a face this aligned with the normal can carry a face contact */
#define HULL_REF_BIAS     1e-3f   /* B's face is the reference only when clearly better aligned (ties: A) */

static bool isPolytope(const PShape* s) { return s->type == VANILLA_PHYSICS_SHAPE_BOX || s->type == VANILLA_PHYSICS_SHAPE_CONVEX; }

/* The face of a box / hull best aligned with world direction d: its world polygon (counter-clockwise seen from
   outside) and outward unit normal. Returns the vertex count. */
static int supportFace(const PShape* s, V3 p, Q4 q, V3 d, V3* out, V3* outNormal) {
    const V3 l = q4RotateInv(q, d);
    if (s->type == VANILLA_PHYSICS_SHAPE_BOX) {
        int k = 0;
        for (int i = 1; i < 3; i++) { if (fabsf(axisOf(l, i)) > fabsf(axisOf(l, k))) { k = i; } }
        const float sg = axisOf(l, k) >= 0.0f ? 1.0f : -1.0f;
        const int k1 = (k + 1) % 3, k2 = (k + 2) % 3;
        const V3 n = v3Mul(axisVec(k), sg);
        const V3 c = v3Mul(n, axisOf(s->half, k));
        const V3 e1 = v3Mul(axisVec(k1), axisOf(s->half, k1)), e2 = v3Mul(axisVec(k2), axisOf(s->half, k2) * sg);
        const V3 local[4] = { v3Add(v3Add(c, e1), e2), v3Add(v3Sub(c, e1), e2), v3Sub(v3Sub(c, e1), e2), v3Sub(v3Add(c, e1), e2) };
        for (int i = 0; i < 4; i++) { out[i] = v3Add(p, q4Rotate(q, local[i])); }
        *outNormal = q4Rotate(q, n);
        return 4;
    }
    const PHull* h = s->hull;
    uint32_t best = 0;
    float bestDot = v3Dot(h->faces[0].normal, l);
    for (uint32_t f = 1; f < h->faceCount; f++) {
        const float dot = v3Dot(h->faces[f].normal, l);
        if (dot > bestDot) { bestDot = dot; best = f; }
    }
    const HullFace* face = &h->faces[best];
    for (uint32_t k = 0; k < face->count; k++) { out[k] = v3Add(p, q4Rotate(q, h->vertices[h->faceVertices[face->first + k]])); }
    *outNormal = q4Rotate(q, face->normal);
    return (int)face->count;
}

/* The incident polygon clipped to the reference polygon's side planes (outward side normals made from the edges and
   checked against the centroid: the winding does not matter). Returns the count left in out. */
static int clipToFace(const V3* ref, int refCount, V3 refNormal, const V3* incident, int incidentCount, V3* out) {
    V3 bufA[HULL_CLIP_MAX], bufB[HULL_CLIP_MAX];
    V3 centre = v3(0.0f, 0.0f, 0.0f);
    for (int i = 0; i < refCount; i++) { centre = v3Add(centre, ref[i]); }
    centre = v3Mul(centre, 1.0f / (float)refCount);
    int count = incidentCount;
    for (int i = 0; i < count; i++) { bufA[i] = incident[i]; }
    V3* in = bufA;
    V3* tmp = bufB;
    for (int e = 0; e < refCount && count > 0; e++) {
        const V3 a = ref[e], b = ref[(e + 1) % refCount];
        V3 side = v3Cross(v3Sub(b, a), refNormal);
        if (v3Dot(side, v3Sub(centre, a)) > 0.0f) { side = v3Neg(side); }
        if (v3Len2(side) < 1e-24f) { continue; }   /* a zero-length edge */
        if (count + 1 > HULL_CLIP_MAX) { break; }
        count = clipPolygon(in, count, side, v3Dot(a, side), tmp);
        V3* x = in; in = tmp; tmp = x;
    }
    for (int i = 0; i < count; i++) { out[i] = in[i]; }
    return count;
}

#define HULL_FACE_ALIGN 0.95f   /* a reference face within ~18 degrees of the contact normal gives the points */
/* A box's / hull's farthest point along world direction d. */
static V3 polytopeSupport(const PShape* s, V3 p, Q4 q, V3 d) {
    const V3 l = q4RotateInv(q, d);
    V3 v;
    if (s->type == VANILLA_PHYSICS_SHAPE_BOX) { v = v3(l.x >= 0.0f ? s->half.x : -s->half.x, l.y >= 0.0f ? s->half.y : -s->half.y, l.z >= 0.0f ? s->half.z : -s->half.z); }
    else { v = s->hull->vertices[hullSupportIndex(s->hull, l)]; }
    return v3Add(p, q4Rotate(q, v));
}

/* Box / hull against box / hull, normal n from A to B, separation sep (GJK / EPA: the true largest separation over
   all directions), witness points wa / wb. The same choice as boxBox: each side's support face gives the separation
   along its normal; a face is used unless the best axis (sep) beats the better face clearly (sep > 0.95 face +
   0.0025: faces are steadier), B's face only when clearly better than A's. The face only gives the POINTS: the
   normal stays n (a hull with many small faces, e.g. a rock, would make the face normal jump between neighbours),
   and each point's separation is its gap ALONG n. So a face is used only when it faces n (within ~18 degrees);
   else one point, or the solver would push sideways. */
static void polytopeManifold(CManifold* m, const PShape* sa, V3 pa, Q4 qa, const PShape* sb, V3 pb, Q4 qb,
                             V3 n, float sep, V3 wa, V3 wb, float margin) {
    V3 faceA[HULL_POLY_MAX], faceB[HULL_POLY_MAX], nA, nB;
    const int countA = supportFace(sa, pa, qa, n, faceA, &nA);
    const int countB = supportFace(sb, pb, qb, v3Neg(n), faceB, &nB);
    const float sepA = v3Dot(nA, v3Sub(polytopeSupport(sb, pb, qb, v3Neg(nA)), faceA[0]));   /* along A's face normal */
    const float sepB = v3Dot(nB, v3Sub(polytopeSupport(sa, pa, qa, v3Neg(nB)), faceB[0]));   /* along B's */
    const float relTol = 0.95f, absTol = 0.0025f;
    const float faceMax = sepA > sepB ? sepA : sepB;
    if (!(sep > relTol * faceMax + absTol)) {
        const bool refB = sepB > relTol * sepA + absTol;
        const V3 refN = refB ? nB : nA;   /* outward of the reference shape, towards the other */
        const float align = refB ? -v3Dot(refN, n) : v3Dot(refN, n);
        if (align > HULL_FACE_ALIGN) {
            const V3* ref = refB ? faceB : faceA;
            const int refCount = refB ? countB : countA;
            V3 clipped[HULL_CLIP_MAX];
            const int count = clipToFace(ref, refCount, refN, refB ? faceA : faceB, refB ? countA : countB, clipped);
            Candidate cand[HULL_CLIP_MAX];
            int c = 0;
            const float refD = v3Dot(ref[0], refN);
            const float inv = 1.0f / align;
            for (int i = 0; i < count; i++) {
                const float s = v3Dot(clipped[i], refN) - refD;   /* along the face's normal */
                if (s * inv <= margin) { cand[c++] = (Candidate){ v3MulAdd(clipped[i], refN, -0.5f * s), s * inv }; }
            }
            if (c > 0) {
                reduceTo4(m, cand, c, refN);
                m->normal = n;
                return;
            }
        }
    }
    m->normal = n;   /* edge - edge, a corner off the faces (or nothing left after clipping): the closest / deepest point */
    pushPoint(m, v3Lerp(wa, wb, 0.5f), sep);
}

/* Box / hull P against capsule C, normal n from P to C, core distance core (the capsule's radius not taken off yet). */
static void polytopeCapsule(CManifold* m, const PShape* sp, V3 pp, Q4 qp, const PShape* sc, V3 pc, Q4 qc,
                            V3 n, float core, V3 wp, V3 wc, float margin) {
    const float r = sc->radius;
    const float sep = core - r;
    V3 face[HULL_POLY_MAX], nf;
    const int count = supportFace(sp, pp, qp, n, face, &nf);
    V3 c0, c1;
    capsuleEnds(sc, pc, qc, &c0, &c1);
    const V3 u = v3Sub(c1, c0);
    const float ul = v3Len(u);
    if (v3Dot(nf, n) > 0.95f && ul > 1e-6f) {   /* the normal is (nearly) the face's: the segment clipped to it */
        V3 centre = v3(0.0f, 0.0f, 0.0f);
        for (int i = 0; i < count; i++) { centre = v3Add(centre, face[i]); }
        centre = v3Mul(centre, 1.0f / (float)count);
        float lo = 0.0f, hi = 1.0f;
        for (int e = 0; e < count && lo <= hi; e++) {
            const V3 a = face[e], b = face[(e + 1) % count];
            V3 side = v3Cross(v3Sub(b, a), nf);
            if (v3Dot(side, v3Sub(centre, a)) > 0.0f) { side = v3Neg(side); }
            const float d0 = v3Dot(v3Sub(c0, a), side), du = v3Dot(u, side);   /* keep d0 + t du <= 0 */
            if (fabsf(du) < 1e-12f) { if (d0 > 0.0f) { lo = 2.0f; } continue; }
            const float t = -d0 / du;
            if (du > 0.0f) { hi = fminf(hi, t); } else { lo = fmaxf(lo, t); }
        }
        if (lo <= hi) {
            const float ends[2] = { lo, hi };
            const int k = hi - lo > 1e-4f ? 2 : 1;
            const float faceD = v3Dot(face[0], nf);
            for (int i = 0; i < k; i++) {
                const V3 q = v3MulAdd(c0, u, ends[i]);
                const float s = v3Dot(q, nf) - faceD - r;
                if (s <= margin) { pushPoint(m, v3MulAdd(q, nf, -(r + 0.5f * s)), s); }
            }
            if (m->count > 0) { m->normal = n; return; }   /* like capsuleBox: the face gives the points, GJK the normal */
        }
    }
    m->normal = n;
    (void)wc;
    pushPoint(m, v3MulAdd(wp, n, 0.5f * sep), sep);
}

/* Any pair with a hull (the other: hull / box / sphere / capsule). */
static void convexPair(CManifold* m, const PShape* sa, V3 pa, Q4 qa, const PShape* sb, V3 pb, Q4 qb, float margin) {
    const PProxy A = { sa, pa, qa }, B = { sb, pb, qb };
    const GjkShape ga = { &A, NULL, 0 }, gb = { &B, NULL, 0 };
    V3 n, wa, wb;
    const float core = gjkPenetration(&ga, &gb, &n, &wa, &wb);
    const float rA = sa->radius, rB = sb->radius;   /* 0 for boxes and hulls */
    const float sep = core - rA - rB;
    if (sep > margin) { return; }
    if (isPolytope(sa) && isPolytope(sb)) { polytopeManifold(m, sa, pa, qa, sb, pb, qb, n, sep, wa, wb, margin); return; }
    if (isPolytope(sa) && sb->type == VANILLA_PHYSICS_SHAPE_CAPSULE) { polytopeCapsule(m, sa, pa, qa, sb, pb, qb, n, core, wa, wb, margin); return; }
    if (isPolytope(sb) && sa->type == VANILLA_PHYSICS_SHAPE_CAPSULE) {
        polytopeCapsule(m, sb, pb, qb, sa, pa, qa, v3Neg(n), core, wb, wa, margin);
        m->normal = v3Neg(m->normal);   /* points are halfway: the same either way */
        return;
    }
    m->normal = n;   /* a sphere: one point between the surfaces */
    pushPoint(m, v3MulAdd(wa, n, rA + 0.5f * sep), sep);
}
