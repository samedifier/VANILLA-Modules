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

#include "phys_contact.h"

/*
 * Every shape is a core (point / segment / box) + radius, so round pairs reduce to closest points between cores:
 *   sphere-sphere, sphere-capsule, capsule-capsule  closest points (+ 2 points for parallel capsules)
 *   sphere-box                                      closest point on the box (inside: nearest face)
 *   capsule-box                                     GJK on the cores (SAT when they cross), face clipping -> 2 points
 *   box-box                                         SAT (15 axes), reference face clipping -> up to 4 points
 * Fixed operation order everywhere (determinism).
 */

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float axisOf(V3 v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; }
/* Box edge - edge vs face (boxBox, boxTri): the edge axis wins only by a margin of 5% of |face| + 2.5 mm, on BOTH sides
   of zero. Penetrating (face < 0) that is the old 0.95 * face exactly; apart (speculative, face > 0) 1.05 * face:
   0.95 * face there LOWERED the bar, so an edge axis that merely equals a face axis (aligned boxes: A_i x B_j is a
   face normal) won past 5 cm apart, and its support edges are then arbitrary (a whole face is the support): one
   point between e.g. a 100 m ground edge and the box's, 25 m outside the box. The hull code's edge branch uses
   GJK's real closest points: it keeps the old rule (no such bug, and its behaviour is tuned). */
static inline bool boxEdgeWins(float sepEdge, float faceMax) { return sepEdge > (faceMax < 0.0f ? 0.95f : 1.05f) * faceMax + 0.0025f; }

static inline V3 axisVec(int i) { return i == 0 ? v3(1.0f, 0.0f, 0.0f) : i == 1 ? v3(0.0f, 1.0f, 0.0f) : v3(0.0f, 0.0f, 1.0f); }

static void pushPoint(CManifold* m, V3 point, float separation) {
    if (m->count >= CONTACT_MAX_POINTS) { return; }
    m->p[m->count].point = point;
    m->p[m->count].separation = separation;
    m->count++;
}

/* Any unit vector perpendicular to n. */
static V3 perpendicular(V3 n) {
    const V3 t = fabsf(n.x) < 0.57735f ? v3(0.0f, n.z, -n.y) : v3(n.y, -n.x, 0.0f);
    return v3Normalize(t);
}

static float closestOnSegment(V3 p, V3 a, V3 b) {
    const V3 ab = v3Sub(b, a);
    const float den = v3Dot(ab, ab);
    return den > 1e-12f ? clampf(v3Dot(v3Sub(p, a), ab) / den, 0.0f, 1.0f) : 0.0f;
}

/* Ericson 5.1.9: closest points of segments p1q1 / p2q2 (parameters s, t). */
static void closestSegments(V3 p1, V3 q1, V3 p2, V3 q2, float* s, float* t) {
    const V3 d1 = v3Sub(q1, p1), d2 = v3Sub(q2, p2), r = v3Sub(p1, p2);
    const float a = v3Dot(d1, d1), e = v3Dot(d2, d2), f = v3Dot(d2, r);
    if (a <= 1e-12f && e <= 1e-12f) { *s = 0.0f; *t = 0.0f; return; }
    if (a <= 1e-12f) { *s = 0.0f; *t = clampf(f / e, 0.0f, 1.0f); return; }
    const float c = v3Dot(d1, r);
    if (e <= 1e-12f) { *t = 0.0f; *s = clampf(-c / a, 0.0f, 1.0f); return; }
    const float b = v3Dot(d1, d2), den = a * e - b * b;
    float ss = den > 1e-9f * a * e ? clampf((b * f - c * e) / den, 0.0f, 1.0f) : 0.0f;
    float tt = (b * ss + f) / e;
    if (tt < 0.0f) { tt = 0.0f; ss = clampf(-c / a, 0.0f, 1.0f); }
    else if (tt > 1.0f) { tt = 1.0f; ss = clampf((b - c) / a, 0.0f, 1.0f); }
    *s = ss;
    *t = tt;
}

/* Contact between two round cores at closest points cA / cB. */
static void roundContact(CManifold* m, V3 cA, float rA, V3 cB, float rB, V3 fallback, float margin) {
    const V3 d = v3Sub(cB, cA);
    const float dist = v3Len(d);
    const V3 n = dist > 1e-6f ? v3Mul(d, 1.0f / dist) : fallback;
    const float sep = dist - rA - rB;
    if (sep > margin) { return; }
    m->normal = n;
    pushPoint(m, v3MulAdd(cA, n, rA + 0.5f * sep), sep);
}

static void capsuleEnds(const PShape* s, V3 p, Q4 q, V3* a, V3* b) {
    const V3 h = q4Rotate(q, v3(0.0f, s->half.y, 0.0f));
    *a = v3Sub(p, h);
    *b = v3Add(p, h);
}

/* ---------------------------------------------------------------- round pairs */

static void sphereSphere(CManifold* m, const PShape* sa, V3 pa, const PShape* sb, V3 pb, float margin) {
    roundContact(m, pa, sa->radius, pb, sb->radius, v3(0.0f, 1.0f, 0.0f), margin);
}

static void sphereCapsule(CManifold* m, const PShape* sa, V3 pa, const PShape* sb, V3 pb, Q4 qb, float margin) {
    V3 b0, b1;
    capsuleEnds(sb, pb, qb, &b0, &b1);
    const V3 c = v3Lerp(b0, b1, closestOnSegment(pa, b0, b1));
    roundContact(m, pa, sa->radius, c, sb->radius, perpendicular(v3Sub(b1, b0)), margin);
}

static void capsuleCapsule(CManifold* m, const PShape* sa, V3 pa, Q4 qa, const PShape* sb, V3 pb, Q4 qb, float margin) {
    V3 a0, a1, b0, b1;
    capsuleEnds(sa, pa, qa, &a0, &a1);
    capsuleEnds(sb, pb, qb, &b0, &b1);
    float s, t;
    closestSegments(a0, a1, b0, b1, &s, &t);
    const V3 cA = v3Lerp(a0, a1, s), cB = v3Lerp(b0, b1, t);
    const float rA = sa->radius, rB = sb->radius;

    V3 d = v3Sub(cB, cA);
    float dist = v3Len(d);
    V3 n;
    if (dist > 1e-6f) { n = v3Mul(d, 1.0f / dist); }
    else {   /* cores cross: the common perpendicular, towards B */
        n = v3Cross(v3Sub(a1, a0), v3Sub(b1, b0));
        if (v3Len2(n) < 1e-12f) { n = perpendicular(v3Sub(a1, a0)); }
        n = v3Normalize(n);
        if (v3Dot(n, v3Sub(pb, pa)) < 0.0f) { n = v3Neg(n); }
    }
    if (dist - rA - rB > margin) { return; }
    m->normal = n;

    /* nearly parallel: the overlapping part of the two segments gives 2 points (a capsule lying on a capsule) */
    const V3 dA = v3Sub(a1, a0), dB = v3Sub(b1, b0);
    const float lA = v3Len(dA), lB = v3Len(dB);
    if (lA > 1e-4f && lB > 1e-4f && fabsf(v3Dot(dA, dB)) > 0.98f * lA * lB) {
        const V3 uA = v3Mul(dA, 1.0f / lA);
        const float t0 = v3Dot(v3Sub(b0, a0), uA) / lA, t1 = v3Dot(v3Sub(b1, a0), uA) / lA;
        const float lo = fmaxf(0.0f, fminf(t0, t1)), hi = fminf(1.0f, fmaxf(t0, t1));
        if (hi - lo > 0.01f) {
            const float ends[2] = { lo, hi };
            for (int k = 0; k < 2; k++) {
                const V3 qa = v3Lerp(a0, a1, ends[k]);
                const V3 qb = v3Lerp(b0, b1, closestOnSegment(qa, b0, b1));
                const float sep = v3Dot(v3Sub(qb, qa), n) - rA - rB;
                if (sep <= margin) { pushPoint(m, v3MulAdd(qa, n, rA + 0.5f * sep), sep); }
            }
            if (m->count > 0) { return; }
        }
    }
    const float sep = dist - rA - rB;
    pushPoint(m, v3MulAdd(cA, n, rA + 0.5f * sep), sep);
}

/* ---------------------------------------------------------------- sphere / capsule vs box */

static void sphereBox(CManifold* m, const PShape* sa, V3 pa, const PShape* sb, V3 pb, Q4 qb, float margin) {
    const V3 h = sb->half;
    const V3 c = q4RotateInv(qb, v3Sub(pa, pb));   /* sphere centre in the box's space */
    const V3 q = v3(clampf(c.x, -h.x, h.x), clampf(c.y, -h.y, h.y), clampf(c.z, -h.z, h.z));
    const float r = sa->radius;
    V3 nLocal;
    float sep;
    const V3 d = v3Sub(q, c);
    const float dist = v3Len(d);
    if (dist > 1e-6f) {   /* outside */
        nLocal = v3Mul(d, 1.0f / dist);
        sep = dist - r;
    } else {              /* centre inside: out through the nearest face */
        int axis = 0;
        float best = h.x - fabsf(c.x);
        for (int i = 1; i < 3; i++) {
            const float depth = axisOf(h, i) - fabsf(axisOf(c, i));
            if (depth < best) { best = depth; axis = i; }
        }
        nLocal = v3Mul(axisVec(axis), axisOf(c, axis) >= 0.0f ? -1.0f : 1.0f);
        sep = -best - r;
    }
    if (sep > margin) { return; }
    m->normal = q4Rotate(qb, nLocal);
    pushPoint(m, v3MulAdd(pa, m->normal, r + 0.5f * sep), sep);
}

/* Segment s0s1 crossing a box (box space, centred): the axis it leaves by with the least travel.
   Returns the normal from the segment to the box and the depth (> 0). */
static bool segmentBoxSat(V3 s0, V3 s1, V3 h, V3* outNormal, float* outDepth) {
    const V3 u = v3Sub(s1, s0);
    V3 axes[6];
    int axisCount = 0;
    for (int i = 0; i < 3; i++) { axes[axisCount++] = axisVec(i); }
    for (int i = 0; i < 3; i++) {
        const V3 l = v3Cross(u, axisVec(i));
        if (v3Len2(l) > 1e-6f * (v3Len2(u) + 1e-12f)) { axes[axisCount++] = v3Normalize(l); }
    }
    bool found = false;
    for (int k = 0; k < axisCount; k++) {
        const V3 l = axes[k];
        const float a = v3Dot(s0, l), b = v3Dot(s1, l);
        const float lo = fminf(a, b), hi = fmaxf(a, b);
        const float rb = h.x * fabsf(l.x) + h.y * fabsf(l.y) + h.z * fabsf(l.z);
        const float up = rb - lo, down = hi + rb;   /* travel to leave along +l / -l */
        const float depth = up < down ? up : down;
        const V3 n = up < down ? v3Neg(l) : l;      /* the segment moves along -n */
        if (!found || (k < 3 ? depth < *outDepth : depth + 0.005f < *outDepth)) {   /* faces preferred */
            *outDepth = depth;
            *outNormal = n;
            found = true;
        }
    }
    return found;
}

static void capsuleBox(CManifold* m, const PShape* sa, V3 pa, Q4 qa, const PShape* sb, V3 pb, Q4 qb, float margin) {
    const float r = sa->radius;
    const V3 h = sb->half;
    const PProxy A = { sa, pa, qa }, B = { sb, pb, qb };
    V3 cA, cB;
    const float dist = gjkDistance(&A, &B, &cA, &cB);

    V3 a0, a1;
    capsuleEnds(sa, pa, qa, &a0, &a1);
    const V3 s0 = q4RotateInv(qb, v3Sub(a0, pb)), s1 = q4RotateInv(qb, v3Sub(a1, pb));

    V3 nLocal;
    float coreSep;
    if (dist > 1e-5f) {
        if (dist - r > margin) { return; }
        nLocal = q4RotateInv(qb, v3Mul(v3Sub(cB, cA), 1.0f / dist));
        coreSep = dist;
    } else {
        float depth;
        if (!segmentBoxSat(s0, s1, h, &nLocal, &depth)) { return; }
        coreSep = -depth;
    }
    m->normal = q4Rotate(qb, nLocal);

    /* the normal is (nearly) a face normal: clip the segment to that face -> 1 or 2 points */
    int face = 0;
    for (int i = 1; i < 3; i++) { if (fabsf(axisOf(nLocal, i)) > fabsf(axisOf(nLocal, face))) { face = i; } }
    if (fabsf(axisOf(nLocal, face)) > 0.95f) {
        const V3 f = v3Mul(axisVec(face), axisOf(nLocal, face) > 0.0f ? -1.0f : 1.0f);   /* box face towards the capsule */
        const V3 u = v3Sub(s1, s0);
        float lo = 0.0f, hi = 1.0f;
        bool inside = true;
        for (int j = 0; j < 3 && inside; j++) {
            if (j == face) { continue; }
            const float p0 = axisOf(s0, j), du = axisOf(u, j), hj = axisOf(h, j);
            if (fabsf(du) < 1e-9f) { if (p0 < -hj || p0 > hj) { inside = false; } continue; }
            float ta = (-hj - p0) / du, tb = (hj - p0) / du;
            if (ta > tb) { const float x = ta; ta = tb; tb = x; }
            lo = fmaxf(lo, ta);
            hi = fminf(hi, tb);
            if (lo > hi) { inside = false; }
        }
        if (inside) {
            const float ends[2] = { lo, hi };
            const int n = hi - lo > 1e-4f ? 2 : 1;
            const float faceD = axisOf(h, face);
            for (int k = 0; k < n; k++) {
                const V3 q = v3MulAdd(s0, u, ends[k]);
                const float sep = v3Dot(q, f) - faceD - r;
                if (sep > margin) { continue; }
                pushPoint(m, v3Add(pb, q4Rotate(qb, v3MulAdd(q, f, -(r + 0.5f * sep)))), sep);
            }
            if (m->count > 0) { return; }
        }
    }

    /* one point: the closest (apart) / deepest (crossing) point of the segment */
    const float sep = coreSep - r;
    if (sep > margin) { return; }
    V3 core = cA;
    if (dist <= 1e-5f) { core = v3Dot(v3Sub(a1, a0), m->normal) > 0.0f ? a1 : a0; }
    pushPoint(m, v3MulAdd(core, m->normal, r + 0.5f * sep), sep);
}

/* ---------------------------------------------------------------- box vs box */

typedef struct { V3 p; float sep; } Candidate;

/* Keeps the part of the polygon with dot(p, n) <= d. */
static int clipPolygon(const V3* in, int count, V3 n, float d, V3* out) {
    int m = 0;
    for (int i = 0; i < count; i++) {
        const V3 a = in[i], b = in[(i + 1) % count];
        const float da = v3Dot(a, n) - d, db = v3Dot(b, n) - d;
        if (da <= 0.0f) { out[m++] = a; }
        if ((da <= 0.0f) != (db <= 0.0f)) { out[m++] = v3Lerp(a, b, da / (da - db)); }
    }
    return m;
}

#define REDUCE_TOUCHING 0.0025f   /* m: a candidate this close (or overlapping) carries load */
#define REDUCE_SPECULATIVE 0.25f  /* a candidate still apart counts this much (distance / area) */

/* At most 4 of count candidates: the deepest, the farthest from it, the largest area on each side of that line.
   A candidate still apart (speculative) scores REDUCE_SPECULATIVE x its distance / area: a body resting over several
   triangles / faces has more candidates than 4, and a purely geometric pick would now and then swap a load-bearing
   point for a slightly farther one still in the air -> the body sinks there, the point comes back deeper -> a kick
   every few steps (it never sleeps). Only weighted, not ranked first: a touching point that adds no area (on the line
   of the others, e.g. at a floor seam under a rolling wheel) must not push out a speculative one that keeps the
   manifold balanced. */
static void reduceTo4(CManifold* m, const Candidate* c, int count, V3 n) {
    if (count <= 4) {
        for (int i = 0; i < count; i++) { pushPoint(m, c[i].p, c[i].sep); }
        return;
    }
    int i0 = 0;
    for (int i = 1; i < count; i++) { if (c[i].sep < c[i0].sep) { i0 = i; } }
    int i1 = -1;
    float best = -1.0f;
    for (int i = 0; i < count; i++) {
        if (i == i0) { continue; }
        const float d = v3Len2(v3Sub(c[i].p, c[i0].p)) * (c[i].sep > REDUCE_TOUCHING ? REDUCE_SPECULATIVE : 1.0f);
        if (d > best) { best = d; i1 = i; }
    }
    int i2 = -1, i3 = -1;
    float maxArea = 0.0f, minArea = 0.0f;
    const V3 e = v3Sub(c[i1].p, c[i0].p);
    for (int i = 0; i < count; i++) {
        if (i == i0 || i == i1) { continue; }
        const float area = v3Dot(v3Cross(e, v3Sub(c[i].p, c[i0].p)), n) * (c[i].sep > REDUCE_TOUCHING ? REDUCE_SPECULATIVE : 1.0f);
        if (i2 < 0 || area > maxArea) { maxArea = area; i2 = i; }
        if (i3 < 0 || area < minArea) { minArea = area; i3 = i; }
    }
    pushPoint(m, c[i0].p, c[i0].sep);
    pushPoint(m, c[i1].p, c[i1].sep);
    if (i2 >= 0) { pushPoint(m, c[i2].p, c[i2].sep); }
    if (i3 >= 0 && i3 != i2) { pushPoint(m, c[i3].p, c[i3].sep); }
}

/* Reference face (of box R, axis `axis`, normal nRef towards box I) against I's most opposed face. */
static void boxFaceContact(CManifold* m, V3 rp, const V3 rAx[3], V3 rh, int axis, V3 nRef,
                           V3 ip, const V3 iAx[3], V3 ih, float margin) {
    int k = 0;
    float best = -1.0f;
    for (int i = 0; i < 3; i++) {
        const float d = fabsf(v3Dot(iAx[i], nRef));
        if (d > best) { best = d; k = i; }
    }
    const float s = v3Dot(iAx[k], nRef) > 0.0f ? -1.0f : 1.0f;
    const int k1 = (k + 1) % 3, k2 = (k + 2) % 3;
    const V3 fc = v3MulAdd(ip, iAx[k], s * axisOf(ih, k));
    const V3 e1 = v3Mul(iAx[k1], axisOf(ih, k1)), e2 = v3Mul(iAx[k2], axisOf(ih, k2));
    V3 bufA[8], bufB[8];
    bufA[0] = v3Add(v3Add(fc, e1), e2);
    bufA[1] = v3Add(v3Sub(fc, e1), e2);
    bufA[2] = v3Sub(v3Sub(fc, e1), e2);
    bufA[3] = v3Sub(v3Add(fc, e1), e2);
    int count = 4;
    V3* in = bufA;
    V3* out = bufB;
    for (int j = 0; j < 3 && count > 0; j++) {
        if (j == axis) { continue; }
        const float c = v3Dot(rp, rAx[j]), hj = axisOf(rh, j);
        count = clipPolygon(in, count, rAx[j], c + hj, out);
        V3* t = in; in = out; out = t;
        if (count == 0) { break; }
        count = clipPolygon(in, count, v3Neg(rAx[j]), -c + hj, out);
        t = in; in = out; out = t;
    }
    const float faceD = v3Dot(rp, nRef) + axisOf(rh, axis);
    Candidate cand[8];
    int n = 0;
    for (int i = 0; i < count && n < 8; i++) {
        const float sep = v3Dot(in[i], nRef) - faceD;
        if (sep <= margin) { cand[n++] = (Candidate){ v3MulAdd(in[i], nRef, -0.5f * sep), sep }; }
    }
    reduceTo4(m, cand, n, nRef);
}

static void boxAxes(Q4 q, V3 ax[3]) {
    ax[0] = q4Rotate(q, v3(1.0f, 0.0f, 0.0f));
    ax[1] = q4Rotate(q, v3(0.0f, 1.0f, 0.0f));
    ax[2] = q4Rotate(q, v3(0.0f, 0.0f, 1.0f));
}

static void boxBox(CManifold* m, const PShape* sa, V3 pa, Q4 qa, const PShape* sb, V3 pb, Q4 qb, float margin) {
    V3 A[3], B[3];
    boxAxes(qa, A);
    boxAxes(qb, B);
    const V3 ha = sa->half, hb = sb->half;
    const V3 t = v3Sub(pb, pa);
    float absR[3][3];
    for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) { absR[i][j] = fabsf(v3Dot(A[i], B[j])) + 1e-6f; } }

    float sepA = -INFINITY, sepB = -INFINITY, sepE = -INFINITY;
    int axA = 0, axB = 0, edgeI = 0, edgeJ = 0;
    V3 edgeL = { 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < 3; i++) {
        const float s = fabsf(v3Dot(t, A[i])) - (axisOf(ha, i) + hb.x * absR[i][0] + hb.y * absR[i][1] + hb.z * absR[i][2]);
        if (s > margin) { return; }
        if (s > sepA) { sepA = s; axA = i; }
    }
    for (int j = 0; j < 3; j++) {
        const float s = fabsf(v3Dot(t, B[j])) - (ha.x * absR[0][j] + ha.y * absR[1][j] + ha.z * absR[2][j] + axisOf(hb, j));
        if (s > margin) { return; }
        if (s > sepB) { sepB = s; axB = j; }
    }
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            V3 l = v3Cross(A[i], B[j]);
            const float len = v3Len(l);
            if (len < 1e-4f) { continue; }   /* parallel edges: the face axes cover it */
            l = v3Mul(l, 1.0f / len);
            const float pA = ha.x * fabsf(v3Dot(A[0], l)) + ha.y * fabsf(v3Dot(A[1], l)) + ha.z * fabsf(v3Dot(A[2], l));
            const float pB = hb.x * fabsf(v3Dot(B[0], l)) + hb.y * fabsf(v3Dot(B[1], l)) + hb.z * fabsf(v3Dot(B[2], l));
            const float s = fabsf(v3Dot(t, l)) - pA - pB;
            if (s > margin) { return; }
            if (s > sepE) { sepE = s; edgeI = i; edgeJ = j; edgeL = l; }
        }
    }

    const float faceMax = sepA > sepB ? sepA : sepB;
    if (boxEdgeWins(sepE, faceMax)) {
        /* edge - edge: the closest points of the two support edges */
        V3 l = v3Dot(t, edgeL) < 0.0f ? v3Neg(edgeL) : edgeL;
        V3 cA = pa, cB = pb;
        for (int k = 0; k < 3; k++) {
            if (k != edgeI) { cA = v3MulAdd(cA, A[k], v3Dot(A[k], l) > 0.0f ? axisOf(ha, k) : -axisOf(ha, k)); }
            if (k != edgeJ) { cB = v3MulAdd(cB, B[k], v3Dot(B[k], l) > 0.0f ? -axisOf(hb, k) : axisOf(hb, k)); }
        }
        const V3 eA = v3Mul(A[edgeI], axisOf(ha, edgeI)), eB = v3Mul(B[edgeJ], axisOf(hb, edgeJ));
        float s, u;
        closestSegments(v3Sub(cA, eA), v3Add(cA, eA), v3Sub(cB, eB), v3Add(cB, eB), &s, &u);
        const V3 qA = v3Lerp(v3Sub(cA, eA), v3Add(cA, eA), s), qB = v3Lerp(v3Sub(cB, eB), v3Add(cB, eB), u);
        const float sep = v3Dot(v3Sub(qB, qA), l);
        if (sep > margin) { return; }
        m->normal = l;
        pushPoint(m, v3Lerp(qA, qB, 0.5f), sep);
        return;
    }
    if (sepB > 0.95f * sepA + 0.0025f) {   /* B's face is the reference: its normal points to A */
        const V3 nRef = v3Mul(B[axB], v3Dot(t, B[axB]) > 0.0f ? -1.0f : 1.0f);
        boxFaceContact(m, pb, B, hb, axB, nRef, pa, A, ha, margin);
        m->normal = v3Neg(nRef);
    } else {
        const V3 nRef = v3Mul(A[axA], v3Dot(t, A[axA]) > 0.0f ? 1.0f : -1.0f);
        boxFaceContact(m, pa, A, ha, axA, nRef, pb, B, hb, margin);
        m->normal = nRef;
    }
}

/* ---------------------------------------------------------------- convex hulls */

#include "phys_contact_hull.inc"

/* ---------------------------------------------------------------- dispatch */

uint32_t collideShapes(const PShape* sa, V3 pa, Q4 qa, const PShape* sb, V3 pb, Q4 qb, float margin, CManifold* out) {
    out->count = 0;
    out->normal = v3(0.0f, 1.0f, 0.0f);
    enum { S = VANILLA_PHYSICS_SHAPE_SPHERE, B = VANILLA_PHYSICS_SHAPE_BOX, C = VANILLA_PHYSICS_SHAPE_CAPSULE };
    const uint32_t ta = sa->type, tb = sb->type;
    if (ta == VANILLA_PHYSICS_SHAPE_MESH || tb == VANILLA_PHYSICS_SHAPE_MESH) { return 0; }   /* meshes: collideMesh */
    if (ta == VANILLA_PHYSICS_SHAPE_CONVEX || tb == VANILLA_PHYSICS_SHAPE_CONVEX) {           /* GJK / EPA + faces */
        convexPair(out, sa, pa, qa, sb, pb, qb, margin);
        return out->count;
    }
    bool flip = false;
    if      (ta == S && tb == S) { sphereSphere(out, sa, pa, sb, pb, margin); }
    else if (ta == S && tb == C) { sphereCapsule(out, sa, pa, sb, pb, qb, margin); }
    else if (ta == C && tb == S) { sphereCapsule(out, sb, pb, sa, pa, qa, margin); flip = true; }
    else if (ta == S && tb == B) { sphereBox(out, sa, pa, sb, pb, qb, margin); }
    else if (ta == B && tb == S) { sphereBox(out, sb, pb, sa, pa, qa, margin); flip = true; }
    else if (ta == C && tb == C) { capsuleCapsule(out, sa, pa, qa, sb, pb, qb, margin); }
    else if (ta == C && tb == B) { capsuleBox(out, sa, pa, qa, sb, pb, qb, margin); }
    else if (ta == B && tb == C) { capsuleBox(out, sb, pb, qb, sa, pa, qa, margin); flip = true; }
    else                         { boxBox(out, sa, pa, qa, sb, pb, qb, margin); }
    if (flip) { out->normal = v3Neg(out->normal); }   /* points are halfway: the same either way */
    return out->count;
}

/* ---------------------------------------------------------------- convex vs triangle mesh */

#include "phys_mesh.h"

#define MESH_QUERY_MAX   256      /* triangles looked at per pair (tree order; a huge shape on a dense mesh: the rest is skipped) */
#define MESH_POINT_MAX   64       /* contact points gathered per pair before clustering */
#define MESH_CLUSTER_COS 0.966f   /* points whose normals differ by less than ~15 degrees share a manifold */
#define MESH_DUPLICATE2  (0.005f * 0.005f)

typedef struct { V3 v[3]; V3 n; uint8_t active; } Tri;   /* world space, n = front (counter-clockwise);
                                                           active: bit k = edge (v[k], v[k+1]) is a real edge */
typedef struct { V3 p; float sep; V3 n; uint32_t tri; } MPoint;   /* n: from the convex to the triangle */
typedef struct { MPoint pts[MESH_POINT_MAX]; int count; } MPoints;

static void addMPoint(MPoints* s, V3 p, float sep, V3 n, uint32_t tri) {
    const MPoint mp = { p, sep, n, tri };
    if (s->count < MESH_POINT_MAX) { s->pts[s->count++] = mp; return; }
    int w = 0;   /* full: replaces the shallowest if deeper */
    for (int i = 1; i < s->count; i++) { if (s->pts[i].sep > s->pts[w].sep) { w = i; } }
    if (sep < s->pts[w].sep) { s->pts[w] = mp; }
}

/* Ericson 5.1.5 */
static V3 closestOnTriangle(V3 p, const Tri* t) {
    const V3 a = t->v[0], b = t->v[1], c = t->v[2];
    const V3 ab = v3Sub(b, a), ac = v3Sub(c, a), ap = v3Sub(p, a);
    const float d1 = v3Dot(ab, ap), d2 = v3Dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) { return a; }
    const V3 bp = v3Sub(p, b);
    const float d3 = v3Dot(ab, bp), d4 = v3Dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) { return b; }
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) { return v3MulAdd(a, ab, d1 / (d1 - d3)); }
    const V3 cp = v3Sub(p, c);
    const float d5 = v3Dot(ab, cp), d6 = v3Dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) { return c; }
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) { return v3MulAdd(a, ac, d2 / (d2 - d6)); }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
        return v3MulAdd(b, v3Sub(c, b), (d4 - d3) / ((d4 - d3) + (d5 - d6)));
    }
    const float den = 1.0f / (va + vb + vc);
    return v3Add(a, v3Add(v3Mul(ab, vb * den), v3Mul(ac, vc * den)));
}

static void sphereTri(MPoints* s, V3 c, float r, const Tri* t, uint32_t id, float margin) {
    const V3 q = closestOnTriangle(c, t);
    const V3 d = v3Sub(q, c);
    const float dist = v3Len(d);
    const V3 n = dist > 1e-6f ? v3Mul(d, 1.0f / dist) : v3Neg(t->n);
    const float sep = dist - r;
    if (sep > margin) { return; }
    addMPoint(s, v3MulAdd(c, n, r + 0.5f * sep), sep, n, id);
}

/* Closest points of segment a0a1 and the triangle; 0 when the segment goes through it. */
static float segmentTriangle(V3 a0, V3 a1, const Tri* t, V3* outS, V3* outT) {
    const V3 u = v3Sub(a1, a0);
    const float d0 = v3Dot(v3Sub(a0, t->v[0]), t->n), d1 = v3Dot(v3Sub(a1, t->v[0]), t->n);
    if ((d0 <= 0.0f) != (d1 <= 0.0f)) {   /* crosses the plane: inside the triangle? */
        const V3 x = v3MulAdd(a0, u, d0 / (d0 - d1));
        bool inside = true;
        for (int k = 0; k < 3 && inside; k++) {
            const V3 e = v3Sub(t->v[(k + 1) % 3], t->v[k]);
            if (v3Dot(v3Cross(e, t->n), v3Sub(x, t->v[k])) > 0.0f) { inside = false; }
        }
        if (inside) { *outS = x; *outT = x; return 0.0f; }
    }
    V3 bestS = a0, bestT = closestOnTriangle(a0, t);
    float best = v3Len2(v3Sub(bestT, bestS));
    const V3 q1 = closestOnTriangle(a1, t);
    const float l1 = v3Len2(v3Sub(q1, a1));
    if (l1 < best) { best = l1; bestS = a1; bestT = q1; }
    for (int k = 0; k < 3; k++) {
        const V3 e0 = t->v[k], e1 = t->v[(k + 1) % 3];
        float sp, tp;
        closestSegments(a0, a1, e0, e1, &sp, &tp);
        const V3 ps = v3Lerp(a0, a1, sp), pt = v3Lerp(e0, e1, tp);
        const float l = v3Len2(v3Sub(pt, ps));
        if (l < best) { best = l; bestS = ps; bestT = pt; }
    }
    *outS = bestS;
    *outT = bestT;
    return sqrtf(best);
}

static void capsuleTri(MPoints* s, V3 a0, V3 a1, float r, const Tri* t, uint32_t id, float margin) {
    const V3 u = v3Sub(a1, a0);
    const float len = v3Len(u);
    const V3 n = v3Neg(t->n);
    /* lying (nearly) flat on the face: the part of the segment over the triangle -> 2 points */
    if (len > 1e-4f && fabsf(v3Dot(u, t->n)) < 0.1f * len) {
        float lo = 0.0f, hi = 1.0f;
        bool inside = true;
        for (int k = 0; k < 3 && inside; k++) {
            const V3 sn = v3Cross(v3Sub(t->v[(k + 1) % 3], t->v[k]), t->n);   /* outward side */
            const float p0 = v3Dot(v3Sub(a0, t->v[k]), sn), du = v3Dot(u, sn);
            if (fabsf(du) < 1e-12f) { if (p0 > 0.0f) { inside = false; } continue; }
            const float x = -p0 / du;
            if (du > 0.0f) { hi = fminf(hi, x); } else { lo = fmaxf(lo, x); }
            if (lo > hi) { inside = false; }
        }
        if (inside) {
            const float ends[2] = { lo, hi };
            const int count = hi - lo > 1e-4f ? 2 : 1;
            bool any = false;
            for (int k = 0; k < count; k++) {
                const V3 q = v3MulAdd(a0, u, ends[k]);
                const float sep = v3Dot(v3Sub(q, t->v[0]), t->n) - r;
                if (sep > margin) { continue; }
                addMPoint(s, v3MulAdd(q, n, r + 0.5f * sep), sep, n, id);
                any = true;
            }
            if (any) { return; }
        }
    }
    V3 cs, ct;
    const float dist = segmentTriangle(a0, a1, t, &cs, &ct);
    if (dist > 1e-6f) {
        const float sep = dist - r;
        if (sep > margin) { return; }
        const V3 nn = v3Mul(v3Sub(ct, cs), 1.0f / dist);
        addMPoint(s, v3MulAdd(cs, nn, r + 0.5f * sep), sep, nn, id);
        return;
    }
    /* through the triangle: out along the face normal from the deeper end */
    const float s0 = v3Dot(v3Sub(a0, t->v[0]), t->n), s1 = v3Dot(v3Sub(a1, t->v[0]), t->n);
    const V3 core = s0 <= s1 ? a0 : a1;
    const float sep = (s0 <= s1 ? s0 : s1) - r;
    addMPoint(s, v3MulAdd(core, n, r + 0.5f * sep), sep, n, id);
}

static void addReduced(MPoints* s, const Candidate* c, int count, V3 n, uint32_t id) {
    CManifold m;
    m.count = 0;
    reduceTo4(&m, c, count, v3Neg(n));
    for (uint32_t i = 0; i < m.count; i++) { addMPoint(s, m.p[i].point, m.p[i].separation, n, id); }
}

static void boxTri(MPoints* s, V3 pb, const V3 B[3], V3 h, const Tri* t, uint32_t id, float margin) {
    const float hb[3] = { h.x, h.y, h.z };
    /* triangle face (box in front of it) */
    const float rbN = h.x * fabsf(v3Dot(B[0], t->n)) + h.y * fabsf(v3Dot(B[1], t->n)) + h.z * fabsf(v3Dot(B[2], t->n));
    const float sepT = v3Dot(v3Sub(pb, t->v[0]), t->n) - rbN;
    if (sepT > margin) { return; }
    /* box faces */
    float sepB = -INFINITY;
    int axB = 0;
    V3 lB = B[0];
    for (int i = 0; i < 3; i++) {
        float lo = INFINITY, hi = -INFINITY;
        for (int k = 0; k < 3; k++) { const float p = v3Dot(v3Sub(t->v[k], pb), B[i]); lo = fminf(lo, p); hi = fmaxf(hi, p); }
        const float up = lo - hb[i], down = -hb[i] - hi;
        const float sp = up > down ? up : down;
        if (sp > margin) { return; }
        if (sp > sepB) { sepB = sp; axB = i; lB = up > down ? B[i] : v3Neg(B[i]); }
    }
    /* box edge x triangle edge */
    float sepE = -INFINITY;
    int edgeI = 0, edgeJ = 0;
    V3 lE = t->n;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            const V3 e = v3Sub(t->v[(j + 1) % 3], t->v[j]);
            V3 l = v3Cross(B[i], e);
            const float len = v3Len(l);
            if (len < 1e-4f * v3Len(e)) { continue; }
            l = v3Mul(l, 1.0f / len);
            float lo = INFINITY, hi = -INFINITY;
            for (int k = 0; k < 3; k++) { const float p = v3Dot(v3Sub(t->v[k], pb), l); lo = fminf(lo, p); hi = fmaxf(hi, p); }
            const float rb = h.x * fabsf(v3Dot(B[0], l)) + h.y * fabsf(v3Dot(B[1], l)) + h.z * fabsf(v3Dot(B[2], l));
            const float up = lo - rb, down = -rb - hi;
            const float sp = up > down ? up : down;
            if (sp > margin) { return; }
            if (sp > sepE) { sepE = sp; edgeI = i; edgeJ = j; lE = up > down ? l : v3Neg(l); }
        }
    }

    const float faceMax = sepT > sepB ? sepT : sepB;
    if (boxEdgeWins(sepE, faceMax)) {   /* edge - edge: one point */
        V3 c = pb;
        for (int k = 0; k < 3; k++) { if (k != edgeI) { c = v3MulAdd(c, B[k], v3Dot(B[k], lE) > 0.0f ? hb[k] : -hb[k]); } }
        const V3 e = v3Mul(B[edgeI], hb[edgeI]);
        float sp, tp;
        closestSegments(v3Sub(c, e), v3Add(c, e), t->v[edgeJ], t->v[(edgeJ + 1) % 3], &sp, &tp);
        const V3 qa = v3Lerp(v3Sub(c, e), v3Add(c, e), sp), qt = v3Lerp(t->v[edgeJ], t->v[(edgeJ + 1) % 3], tp);
        const float sep = v3Dot(v3Sub(qt, qa), lE);
        if (sep <= margin) { addMPoint(s, v3Lerp(qa, qt, 0.5f), sep, lE, id); }
        return;
    }
    Candidate cand[16];
    int n = 0;
    V3 bufA[16], bufB[16];
    if (sepB > 0.95f * sepT + 0.0025f) {   /* box face is the reference: the triangle clipped to it */
        for (int k = 0; k < 3; k++) { bufA[k] = t->v[k]; }
        int count = 3;
        V3* in = bufA;
        V3* out = bufB;
        for (int j = 0; j < 3 && count > 0; j++) {
            if (j == axB) { continue; }
            const float c = v3Dot(pb, B[j]);
            count = clipPolygon(in, count, B[j], c + hb[j], out);
            V3* x = in; in = out; out = x;
            if (count == 0) { break; }
            count = clipPolygon(in, count, v3Neg(B[j]), -c + hb[j], out);
            x = in; in = out; out = x;
        }
        const float faceD = v3Dot(pb, lB) + hb[axB];
        for (int i = 0; i < count && n < 16; i++) {
            const float sep = v3Dot(in[i], lB) - faceD;
            if (sep <= margin) { cand[n++] = (Candidate){ v3MulAdd(in[i], lB, -0.5f * sep), sep }; }
        }
        addReduced(s, cand, n, lB, id);
        return;
    }
    /* triangle face is the reference: the box face most opposed to it, clipped to the triangle */
    int k = 0;
    float best = -1.0f;
    for (int i = 0; i < 3; i++) { const float d = fabsf(v3Dot(B[i], t->n)); if (d > best) { best = d; k = i; } }
    const float sg = v3Dot(B[k], t->n) > 0.0f ? -1.0f : 1.0f;
    const int k1 = (k + 1) % 3, k2 = (k + 2) % 3;
    const V3 fc = v3MulAdd(pb, B[k], sg * hb[k]);
    const V3 e1 = v3Mul(B[k1], hb[k1]), e2 = v3Mul(B[k2], hb[k2]);
    bufA[0] = v3Add(v3Add(fc, e1), e2);
    bufA[1] = v3Add(v3Sub(fc, e1), e2);
    bufA[2] = v3Sub(v3Sub(fc, e1), e2);
    bufA[3] = v3Sub(v3Add(fc, e1), e2);
    int count = 4;
    V3* in = bufA;
    V3* out = bufB;
    for (int j = 0; j < 3 && count > 0; j++) {
        const V3 sn = v3Cross(v3Sub(t->v[(j + 1) % 3], t->v[j]), t->n);   /* outward side (not unit: fine for clipping) */
        count = clipPolygon(in, count, sn, v3Dot(t->v[j], sn), out);
        V3* x = in; in = out; out = x;
    }
    const V3 nn = v3Neg(t->n);
    for (int i = 0; i < count && n < 16; i++) {
        const float sep = v3Dot(v3Sub(in[i], t->v[0]), t->n);
        if (sep <= margin) { cand[n++] = (Candidate){ v3MulAdd(in[i], t->n, -0.5f * sep), sep }; }
    }
    addReduced(s, cand, n, nn, id);
}

/* Hull (at pc, qc) against a triangle (in front of it): GJK / EPA with the triangle's 3 points for the best axis,
   then the boxTri choice: the triangle's face or the hull's support face unless that axis beats both clearly (an
   edge - edge point). EPA knows only a thin triangle, so for a hull sunk deep it may answer "out sideways over the
   triangle's edge" (a normal not going into the surface): a one-sided surface never pushes that way, so then the
   faces are used. Normals hull -> triangle. */
static void hullTri(MPoints* s, const PShape* hull, V3 pc, Q4 qc, const Tri* t, uint32_t id, float margin) {
    const PProxy P = { hull, pc, qc };
    const GjkShape gh = { &P, NULL, 0 }, gt = { NULL, t->v, 3 };
    V3 n, wh, wt;
    const float sep = gjkPenetration(&gh, &gt, &n, &wh, &wt);
    if (sep > margin) { return; }
    const V3 down = v3Neg(t->n);
    const float sepT = v3Dot(v3Sub(polytopeSupport(hull, pc, qc, down), t->v[0]), t->n);   /* along the triangle's normal */
    if (sepT > margin) { return; }
    V3 face[HULL_POLY_MAX], nh;
    int count = supportFace(hull, pc, qc, n, face, &nh);
    float sepH = INFINITY;   /* along the hull face's normal: the triangle's deepest point */
    for (int k = 0; k < 3; k++) { sepH = fminf(sepH, v3Dot(v3Sub(t->v[k], face[0]), nh)); }
    const float relTol = 0.95f, absTol = 0.0025f;
    const float faceMax = sepT > sepH ? sepT : sepH;
    if (sep > relTol * faceMax + absTol && v3Dot(n, t->n) < 0.0f) {   /* edge - edge: one point (GJK's closest points) */
        addMPoint(s, v3Lerp(wh, wt, 0.5f), sep, n, id);
        return;
    }
    Candidate cand[HULL_CLIP_MAX];
    V3 clipped[HULL_CLIP_MAX];
    int c = 0;
    if (sepH > relTol * sepT + absTol) {   /* the hull's face is the reference: the triangle clipped to it */
        const int k = clipToFace(face, count, nh, t->v, 3, clipped);
        const float faceD = v3Dot(face[0], nh);
        for (int i = 0; i < k; i++) {
            const float sp = v3Dot(clipped[i], nh) - faceD;
            if (sp <= margin) { cand[c++] = (Candidate){ v3MulAdd(clipped[i], nh, -0.5f * sp), sp }; }
        }
        if (c > 0) { addReduced(s, cand, c, nh, id); }
        return;
    }
    /* the triangle is the reference: the hull face most opposed to it, clipped to the triangle */
    count = supportFace(hull, pc, qc, down, face, &nh);
    const int k = clipToFace(t->v, 3, t->n, face, count, clipped);
    for (int i = 0; i < k; i++) {
        const float sp = v3Dot(v3Sub(clipped[i], t->v[0]), t->n);
        if (sp <= margin) { cand[c++] = (Candidate){ v3MulAdd(clipped[i], t->n, -0.5f * sp), sp }; }
    }
    if (c > 0) { addReduced(s, cand, c, down, id); }
}

/* Internal edges: a point of this triangle whose normal is not the face's, on its inside, on an inactive edge (a flat
   or concave seam) or on a vertex whose two edges here are both inactive, gets the face normal: what lies past a seam
   is the neighbour's surface, so a shape sliding over it is not stopped or lifted by the edge. The point is remade
   from the convex's core (sphere centre / capsule axis point; a box is its own core) along the face normal, so a
   rolling ball's point stays under it. It must then be over this face (the convex's point projected onto the plane
   inside the triangle): otherwise the shape only grazes the seam from beyond the face (a capsule above a wall's
   diagonal) and the neighbour triangle gives the real contact, so the point goes; so do points past the margin.
   Active (convex) edges keep their normal (falling off a table's edge). */
#define EDGE_TOLERANCE 0.002f   /* m: a point this close to an edge's line is on it */
#define FACE_COS       0.9998f  /* ~1 degree: already the face's normal */

static void fixInternalEdges(MPoints* s, int first, const Tri* t, float radius, float margin) {
    V3 side[3];   /* unit outward side normals of the edges */
    for (int k = 0; k < 3; k++) { side[k] = v3Normalize(v3Cross(v3Sub(t->v[(k + 1) % 3], t->v[k]), t->n)); }
    const V3 face = v3Neg(t->n);   /* the face's contact normal (convex -> triangle) */
    for (int i = first; i < s->count; ) {
        MPoint* p = &s->pts[i];
        if (v3Dot(p->n, face) >= FACE_COS) { i++; continue; }
        const V3 onTri = v3MulAdd(p->p, p->n, 0.5f * p->sep);   /* the triangle's surface point */
        int near[3], nearCount = 0;
        for (int k = 0; k < 3; k++) { if (v3Dot(v3Sub(onTri, t->v[k]), side[k]) > -EDGE_TOLERANCE) { near[nearCount++] = k; } }
        bool fix;
        if (nearCount == 0)      { fix = true; }                                    /* inside */
        else if (nearCount == 1) { fix = !(t->active & (1u << near[0])); }          /* an edge */
        else                     { fix = !(t->active & (1u << near[0])) && !(t->active & (1u << near[1])); }   /* a vertex */
        if (!fix) { i++; continue; }
        const V3 core = v3MulAdd(p->p, p->n, -(0.5f * p->sep + radius));
        const V3 onConvex = v3MulAdd(core, t->n, -radius);
        const float sep = v3Dot(v3Sub(onConvex, t->v[0]), t->n);
        bool over = true;
        for (int k = 0; k < 3 && over; k++) { over = v3Dot(v3Sub(onConvex, t->v[k]), side[k]) <= EDGE_TOLERANCE; }
        if (sep > margin || !over) { s->pts[i] = s->pts[--s->count]; continue; }   /* order is remade by the sort below */
        p->n = face;
        p->sep = sep;
        p->p = v3MulAdd(onConvex, t->n, -0.5f * sep);
        i++;
    }
}

/* The triangles near the convex (world space). overlapOnly: both sides, no internal-edge fix, stops at the first
   point (returns 1 when touching, else 0); otherwise gathers every point into pts. */
static int meshPoints(const PShape* convex, V3 pc, Q4 qc, const PShape* mesh, V3 pm, Q4 qm, float margin, bool overlapOnly,
                      MPoints* pts) {
    pts->count = 0;
    const PMesh* M = mesh->mesh;
    const V3 sc = mesh->half;
    const bool mirrored = sc.x * sc.y * sc.z < 0.0f;   /* winding flips: so do the fronts */

    /* the convex's box in the mesh's unscaled space */
    const Box3 wb = shapeBounds(convex, pc, qc);
    const V3 wc = v3Mul(v3Add(wb.min, wb.max), 0.5f);
    const V3 we = v3Add(v3Mul(v3Sub(wb.max, wb.min), 0.5f), v3(margin, margin, margin));
    const V3 lc = q4RotateInv(qm, v3Sub(wc, pm));
    const V3 ax = q4RotateInv(qm, v3(1.0f, 0.0f, 0.0f)), ay = q4RotateInv(qm, v3(0.0f, 1.0f, 0.0f)), az = q4RotateInv(qm, v3(0.0f, 0.0f, 1.0f));
    const V3 le = v3Add(v3Add(v3Mul(v3Abs(ax), we.x), v3Mul(v3Abs(ay), we.y)), v3Mul(v3Abs(az), we.z));
    const V3 inv = v3(1.0f / fabsf(sc.x), 1.0f / fabsf(sc.y), 1.0f / fabsf(sc.z));
    const V3 mc = v3(lc.x / sc.x, lc.y / sc.y, lc.z / sc.z), me = v3(le.x * inv.x, le.y * inv.y, le.z * inv.z);
    uint32_t tris[MESH_QUERY_MAX];
    uint32_t found = meshQueryBox(M, (Box3){ v3Sub(mc, me), v3Add(mc, me) }, tris, MESH_QUERY_MAX);
    if (found > MESH_QUERY_MAX) { found = MESH_QUERY_MAX; }
    if (found == 0) { return 0; }

    V3 B[3] = { { 0 } };
    V3 c0 = pc, c1 = pc;
    if (convex->type == VANILLA_PHYSICS_SHAPE_BOX) { boxAxes(qc, B); }
    else if (convex->type == VANILLA_PHYSICS_SHAPE_CAPSULE) { capsuleEnds(convex, pc, qc, &c0, &c1); }

    MPoints local;
    for (uint32_t f = 0; f < found; f++) {
        const uint32_t id = tris[f];
        Tri t;
        for (int k = 0; k < 3; k++) {
            const V3 v = M->vertices[M->triangles[id][mirrored ? (3 - k) % 3 : k]];   /* mirrored: 0, 2, 1 */
            t.v[k] = v3Add(pm, q4Rotate(qm, v3(v.x * sc.x, v.y * sc.y, v.z * sc.z)));
        }
        const V3 cr = v3Cross(v3Sub(t.v[1], t.v[0]), v3Sub(t.v[2], t.v[0]));
        const float l2 = v3Len2(cr);
        if (l2 < 1e-20f) { continue; }
        t.n = v3Mul(cr, 1.0f / sqrtf(l2));
        if (v3Dot(v3Sub(pc, t.v[0]), t.n) < 0.0f) {   /* one-sided: behind it */
            if (!overlapOnly) { continue; }
            const V3 x = t.v[1]; t.v[1] = t.v[2]; t.v[2] = x;   /* overlap: seen from the convex's side */
            t.n = v3Neg(t.n);
        }
        const uint8_t a = M->activeEdges[id];   /* mirrored: world edge k = mesh edge 2 - k */
        t.active = mirrored ? (uint8_t)(((a & 1u) << 2) | (a & 2u) | ((a >> 2) & 1u)) : a;
        local.count = 0;   /* this triangle's points: fixed on their own, then gathered */
        switch (convex->type) {
            case VANILLA_PHYSICS_SHAPE_SPHERE:  sphereTri(&local, pc, convex->radius, &t, id, margin); break;
            case VANILLA_PHYSICS_SHAPE_CAPSULE: capsuleTri(&local, c0, c1, convex->radius, &t, id, margin); break;
            case VANILLA_PHYSICS_SHAPE_BOX:     boxTri(&local, pc, B, convex->half, &t, id, margin); break;
            case VANILLA_PHYSICS_SHAPE_CONVEX:  hullTri(&local, convex, pc, qc, &t, id, margin); break;
            default: return 0;
        }
        if (overlapOnly) { if (local.count > 0) { return 1; } continue; }
        fixInternalEdges(&local, 0, &t, convex->radius, margin);   /* boxes and hulls: 0 */
        for (int i = 0; i < local.count; i++) { addMPoint(pts, local.pts[i].p, local.pts[i].sep, local.pts[i].n, id); }
    }
    return 0;
}

bool meshOverlap(const PShape* convex, V3 pc, Q4 qc, const PShape* mesh, V3 pm, Q4 qm) {
    MPoints pts;
    return meshPoints(convex, pc, qc, mesh, pm, qm, 0.0f, true, &pts) != 0;
}

uint32_t collideMesh(const PShape* convex, V3 pc, Q4 qc, const PShape* mesh, V3 pm, Q4 qm, float margin,
                     CManifold out[CONTACT_MAX_MANIFOLDS]) {
    MPoints s;
    meshPoints(convex, pc, qc, mesh, pm, qm, margin, false, &s);
    MPoints* const pts = &s;
    if (pts->count == 0) { return 0; }

    /* deepest first (ties: triangle, then gathering order): insertion sort, stable */
    for (int i = 1; i < pts->count; i++) {
        const MPoint x = pts->pts[i];
        int j = i - 1;
        while (j >= 0 && (pts->pts[j].sep > x.sep || (pts->pts[j].sep == x.sep && pts->pts[j].tri > x.tri))) { pts->pts[j + 1] = pts->pts[j]; j--; }
        pts->pts[j + 1] = x;
    }
    /* clusters by normal (the deepest point's normal leads) */
    Candidate cand[CONTACT_MAX_MANIFOLDS][MESH_POINT_MAX];
    int candCount[CONTACT_MAX_MANIFOLDS] = { 0 };
    uint32_t clusters = 0;
    for (int i = 0; i < pts->count; i++) {
        const MPoint* p = &pts->pts[i];
        uint32_t c = 0;
        while (c < clusters && v3Dot(out[c].normal, p->n) <= MESH_CLUSTER_COS) { c++; }
        if (c == clusters) {
            if (clusters == CONTACT_MAX_MANIFOLDS) { continue; }
            out[c].normal = p->n;
            out[c].count = 0;
            clusters++;
        }
        bool duplicate = false;
        for (int k = 0; k < candCount[c] && !duplicate; k++) { duplicate = v3Len2(v3Sub(cand[c][k].p, p->p)) < MESH_DUPLICATE2; }
        if (!duplicate) { cand[c][candCount[c]++] = (Candidate){ p->p, p->sep }; }
    }
    for (uint32_t c = 0; c < clusters; c++) { reduceTo4(&out[c], cand[c], candCount[c], out[c].normal); }
    return clusters;
}
