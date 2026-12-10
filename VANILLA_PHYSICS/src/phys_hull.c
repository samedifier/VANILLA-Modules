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

#include "phys_hull.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define HULL_HANDLE_INDEX(h) ((h) >> 8)
#define HULL_HANDLE_GEN(h)   ((uint8_t)((h) & 0xFFu))
#define HULL_DIRECTIONS      512       /* support directions when there are too many points */
#define HULL_MAX_TRIANGLES   8192      /* made while building (dead ones included) */
#define HULL_MERGE_COS       0.99995f  /* neighbour triangles this parallel (~0.6 degrees) ... */
#define HULL_MERGE_DISTANCE  2e-4f     /* ... and this close to the seed plane (x size) are one face */

/* ---------------------------------------------------------------- points */

static int comparePoints(const void* x, const void* y) {
    const V3* a = x;
    const V3* b = y;
    if (a->x != b->x) { return a->x < b->x ? -1 : 1; }
    if (a->y != b->y) { return a->y < b->y ? -1 : 1; }
    if (a->z != b->z) { return a->z < b->z ? -1 : 1; }
    return 0;
}

/* Sorted + unique (exact positions). Returns the new count. */
static uint32_t weldPoints(V3* p, uint32_t count) {
    qsort(p, count, sizeof(V3), comparePoints);
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (n == 0 || comparePoints(&p[n - 1], &p[i]) != 0) { p[n++] = p[i]; }
    }
    return n;
}

/* Too many points: the support points along HULL_DIRECTIONS fixed directions (a Fibonacci sphere), then
   HULL_MAX_VERTICES of them in farthest-point order (each pick is the candidate farthest from every earlier one).
   Every support point is a corner of the full hull, so all picks are corners of the smaller hull too. */
static uint32_t reducePoints(V3* p, uint32_t count) {
    uint8_t* taken = calloc(count, 1);
    uint32_t* candidates = malloc(sizeof(uint32_t) * HULL_DIRECTIONS);
    float* distance = malloc(sizeof(float) * HULL_DIRECTIONS);
    if (taken == NULL || candidates == NULL || distance == NULL) { free(taken); free(candidates); free(distance); return 0; }
    uint32_t candidateCount = 0;
    const float golden = 2.39996323f;   /* pi * (3 - sqrt(5)) */
    for (uint32_t k = 0; k < HULL_DIRECTIONS; k++) {
        const float y = 1.0f - 2.0f * ((float)k + 0.5f) / (float)HULL_DIRECTIONS;
        const float r = sqrtf(maxF(0.0f, 1.0f - y * y));
        float s, c;
        sinCosF(golden * (float)k, &s, &c);
        const V3 d = v3(r * c, y, r * s);
        uint32_t best = 0;
        float bestDot = v3Dot(p[0], d);
        for (uint32_t i = 1; i < count; i++) {
            const float dot = v3Dot(p[i], d);
            if (dot > bestDot) { bestDot = dot; best = i; }
        }
        if (!taken[best]) { taken[best] = 1; candidates[candidateCount++] = best; }
    }
    /* farthest-point order, starting from the first candidate (the lowest direction's support) */
    uint32_t picked = 0;
    V3 chosen[HULL_MAX_VERTICES];
    for (uint32_t i = 0; i < candidateCount; i++) { distance[i] = INFINITY; }
    uint32_t next = 0;
    while (picked < HULL_MAX_VERTICES && picked < candidateCount) {
        const V3 q = p[candidates[next]];
        chosen[picked++] = q;
        distance[next] = -1.0f;   /* used */
        float far = -1.0f;
        for (uint32_t i = 0; i < candidateCount; i++) {
            if (distance[i] < 0.0f) { continue; }
            distance[i] = minF(distance[i], v3Len2(v3Sub(p[candidates[i]], q)));
            if (distance[i] > far) { far = distance[i]; next = i; }
        }
        if (far < 0.0f) { break; }
    }
    memcpy(p, chosen, sizeof(V3) * picked);
    free(taken); free(candidates); free(distance);
    return picked;
}

/* ---------------------------------------------------------------- incremental hull (triangles) */

typedef struct { uint8_t v[3]; bool alive; V3 n; float d; } HTri;

typedef struct {
    const V3* p;
    HTri* tris;
    uint32_t count;
} Builder;

static bool addTri(Builder* b, uint8_t a, uint8_t c, uint8_t e) {
    if (b->count >= HULL_MAX_TRIANGLES) { return false; }
    HTri* t = &b->tris[b->count++];
    t->v[0] = a; t->v[1] = c; t->v[2] = e;
    t->alive = true;
    const V3 n = v3Cross(v3Sub(b->p[c], b->p[a]), v3Sub(b->p[e], b->p[a]));
    const float len = v3Len(n);
    t->n = len > 0.0f ? v3Mul(n, 1.0f / len) : v3(0.0f, 0.0f, 0.0f);
    t->d = v3Dot(t->n, b->p[a]);
    return true;
}

/* The alive triangle with the directed edge a -> b (UINT32_MAX: none). */
static uint32_t triWithEdge(const Builder* b, uint8_t a, uint8_t c) {
    for (uint32_t i = 0; i < b->count; i++) {
        const HTri* t = &b->tris[i];
        if (!t->alive) { continue; }
        for (int k = 0; k < 3; k++) { if (t->v[k] == a && t->v[(k + 1) % 3] == c) { return i; } }
    }
    return UINT32_MAX;
}

/* Closed 2-manifold with V - E + F = 2? (every directed edge once, its reverse once) */
static bool trianglesValid(const Builder* b, uint32_t vertexCount) {
    uint32_t faces = 0;
    for (uint32_t i = 0; i < b->count; i++) {
        const HTri* t = &b->tris[i];
        if (!t->alive) { continue; }
        if (!(v3Len2(t->n) > 0.5f)) { return false; }
        faces++;
        for (int k = 0; k < 3; k++) {
            const uint8_t a = t->v[k], c = t->v[(k + 1) % 3];
            if (triWithEdge(b, c, a) == UINT32_MAX) { return false; }
            uint32_t same = 0;
            for (uint32_t j = 0; j < b->count; j++) {
                const HTri* u = &b->tris[j];
                if (!u->alive) { continue; }
                for (int m = 0; m < 3; m++) { same += u->v[m] == a && u->v[(m + 1) % 3] == c; }
            }
            if (same != 1) { return false; }
        }
    }
    uint8_t used[HULL_MAX_VERTICES] = { 0 };
    uint32_t usedCount = 0;
    for (uint32_t i = 0; i < b->count; i++) {
        if (!b->tris[i].alive) { continue; }
        for (int k = 0; k < 3; k++) { if (!used[b->tris[i].v[k]]) { used[b->tris[i].v[k]] = 1; usedCount++; } }
    }
    (void)vertexCount;
    return faces >= 4 && usedCount + faces == faces * 3 / 2 + 2;   /* V - E + F = 2, E = 3F / 2 */
}

/* Triangles of the hull of p[0..n) (n <= HULL_MAX_VERTICES), points closer than eps to it are left out. */
static bool buildTriangles(Builder* b, const V3* p, uint32_t n, float eps) {
    b->p = p;
    b->count = 0;
    /* first tetrahedron: p[0] (lowest x after the sort), the farthest from it, from their line, from their plane */
    uint32_t i0 = 0, i1 = 0, i2 = 0, i3 = 0;
    float best = 0.0f;
    for (uint32_t i = 1; i < n; i++) { const float d = v3Len2(v3Sub(p[i], p[i0])); if (d > best) { best = d; i1 = i; } }
    if (!(best > eps * eps)) { return false; }
    const V3 line = v3Sub(p[i1], p[i0]);
    best = 0.0f;
    for (uint32_t i = 0; i < n; i++) {
        const float d = v3Len2(v3Cross(v3Sub(p[i], p[i0]), line));
        if (d > best) { best = d; i2 = i; }
    }
    if (!(best > eps * eps * v3Len2(line))) { return false; }
    const V3 normal = v3Normalize(v3Cross(line, v3Sub(p[i2], p[i0])));
    best = 0.0f;
    for (uint32_t i = 0; i < n; i++) {
        const float d = fabsf(v3Dot(v3Sub(p[i], p[i0]), normal));
        if (d > best) { best = d; i3 = i; }
    }
    if (!(best > eps)) { return false; }   /* flat */
    uint8_t a = (uint8_t)i0, c = (uint8_t)i1, e = (uint8_t)i2, f = (uint8_t)i3;
    if (v3Dot(v3Sub(p[f], p[a]), normal) > 0.0f) { const uint8_t s = c; c = e; e = s; }   /* f behind face (a, c, e) */
    if (!addTri(b, a, c, e) || !addTri(b, a, f, c) || !addTri(b, c, f, e) || !addTri(b, e, f, a)) { return false; }

    /* the rest, farthest from the tetrahedron's centre first (big steps first: steadier) */
    const V3 centre = v3Mul(v3Add(v3Add(p[a], p[c]), v3Add(p[e], p[f])), 0.25f);
    uint8_t order[HULL_MAX_VERTICES];
    float far[HULL_MAX_VERTICES];
    uint32_t rest = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (i == a || i == c || i == e || i == f) { continue; }
        const float d = v3Len2(v3Sub(p[i], centre));
        uint32_t k = rest++;
        while (k > 0 && far[k - 1] < d) { order[k] = order[k - 1]; far[k] = far[k - 1]; k--; }   /* stable: ties keep index order */
        order[k] = (uint8_t)i;
        far[k] = d;
    }
    for (uint32_t r = 0; r < rest; r++) {
        const uint8_t q = order[r];
        uint32_t seen = 0;
        uint8_t* mark = calloc(b->count, 1);
        if (mark == NULL) { return false; }
        for (uint32_t t = 0; t < b->count; t++) {
            if (b->tris[t].alive && v3Dot(b->tris[t].n, p[q]) - b->tris[t].d > eps) { mark[t] = 1; seen++; }
        }
        if (seen == 0) { free(mark); continue; }   /* inside (or on) the hull so far */
        /* horizon: edges of visible triangles whose neighbour is not visible */
        uint8_t horizon[HULL_MAX_EDGES * 2][2];
        uint32_t horizonCount = 0;
        bool ok = true;
        const uint32_t before = b->count;
        for (uint32_t t = 0; t < before && ok; t++) {
            if (!mark[t]) { continue; }
            for (int k = 0; k < 3; k++) {
                const uint8_t u = b->tris[t].v[k], w = b->tris[t].v[(k + 1) % 3];
                const uint32_t other = triWithEdge(b, w, u);
                if (other == UINT32_MAX) { ok = false; break; }
                if (!mark[other]) {
                    if (horizonCount >= HULL_MAX_EDGES * 2) { ok = false; break; }
                    horizon[horizonCount][0] = u;
                    horizon[horizonCount][1] = w;
                    horizonCount++;
                }
            }
        }
        for (uint32_t t = 0; t < before; t++) { if (mark[t]) { b->tris[t].alive = false; } }
        free(mark);
        for (uint32_t h = 0; h < horizonCount && ok; h++) { ok = addTri(b, horizon[h][0], horizon[h][1], q); }
        if (!ok) { return false; }
        if (b->count > HULL_MAX_TRIANGLES - 512) {   /* compact the dead ones */
            uint32_t live = 0;
            for (uint32_t t = 0; t < b->count; t++) { if (b->tris[t].alive) { b->tris[live++] = b->tris[t]; } }
            b->count = live;
        }
    }
    return trianglesValid(b, n);
}

/* ---------------------------------------------------------------- faces */

typedef struct {
    V3       points[HULL_MAX_VERTICES];
    uint32_t pointCount;
    HullFace faces[HULL_MAX_FACES];
    uint32_t faceCount;
    uint8_t  faceVertices[HULL_MAX_EDGES * 2];
    uint32_t faceVertexCount;
} Polytope;

/* Coplanar neighbour triangles -> polygon faces (each grown from its lowest triangle, every member close to the
   SEED plane: a slowly curving surface does not melt into one face). Vertices where only two faces meet (on an
   edge) are dropped from both. */
static bool mergeFaces(const Builder* b, const V3* p, uint32_t n, float size, Polytope* out) {
    uint32_t group[HULL_MAX_TRIANGLES];
    uint32_t live[HULL_MAX_FACES * 2];
    uint32_t liveCount = 0;
    for (uint32_t t = 0; t < b->count; t++) {
        if (!b->tris[t].alive) { continue; }
        if (liveCount >= HULL_MAX_FACES * 2) { return false; }
        group[t] = UINT32_MAX;
        live[liveCount++] = t;
    }
    out->faceCount = 0;
    out->faceVertexCount = 0;
    uint32_t stack[HULL_MAX_FACES * 2];
    uint8_t loopNext[HULL_MAX_VERTICES];
    for (uint32_t li = 0; li < liveCount; li++) {
        const uint32_t seed = live[li];
        if (group[seed] != UINT32_MAX) { continue; }
        if (out->faceCount >= HULL_MAX_FACES) { return false; }
        const uint32_t face = out->faceCount;
        const HTri* s = &b->tris[seed];
        group[seed] = face;
        uint32_t top = 0;
        stack[top++] = seed;
        V3 normalSum = v3(0.0f, 0.0f, 0.0f);
        while (top > 0) {
            const uint32_t t = stack[--top];
            const HTri* tri = &b->tris[t];
            const float area = v3Len(v3Cross(v3Sub(p[tri->v[1]], p[tri->v[0]]), v3Sub(p[tri->v[2]], p[tri->v[0]])));
            normalSum = v3MulAdd(normalSum, tri->n, area);
            for (int k = 0; k < 3; k++) {
                const uint32_t other = triWithEdge(b, tri->v[(k + 1) % 3], tri->v[k]);
                if (other == UINT32_MAX || group[other] != UINT32_MAX) { continue; }
                const HTri* o = &b->tris[other];
                bool flat = v3Dot(o->n, s->n) > HULL_MERGE_COS;
                for (int m = 0; m < 3 && flat; m++) { flat = fabsf(v3Dot(s->n, p[o->v[m]]) - s->d) < HULL_MERGE_DISTANCE * size; }
                if (flat) { group[other] = face; stack[top++] = other; }
            }
        }
        /* boundary loop: directed edges of the group whose neighbour is outside it */
        memset(loopNext, 0xFF, sizeof(loopNext));
        uint32_t boundary = 0;
        uint8_t start = 0xFF;
        for (uint32_t lj = 0; lj < liveCount; lj++) {
            const uint32_t t = live[lj];
            if (group[t] != face) { continue; }
            const HTri* tri = &b->tris[t];
            for (int k = 0; k < 3; k++) {
                const uint8_t u = tri->v[k], w = tri->v[(k + 1) % 3];
                const uint32_t other = triWithEdge(b, w, u);
                if (other != UINT32_MAX && group[other] == face) { continue; }
                if (loopNext[u] != 0xFF) { return false; }   /* not a simple loop */
                loopNext[u] = w;
                boundary++;
                if (start == 0xFF || u < start) { start = u; }
            }
        }
        if (boundary < 3) { return false; }
        HullFace* f = &out->faces[face];
        f->first = (uint16_t)out->faceVertexCount;
        uint8_t v = start;
        for (uint32_t k = 0; k < boundary; k++) {
            if (v == 0xFF || out->faceVertexCount >= sizeof(out->faceVertices)) { return false; }
            out->faceVertices[out->faceVertexCount++] = v;
            v = loopNext[v];
        }
        if (v != start) { return false; }   /* several loops */
        f->count = (uint16_t)boundary;
        f->normal = v3Normalize(normalSum);
        out->faceCount++;
    }
    (void)n;
    return true;
}

/* Drop vertices that only two faces share (they lie on an edge), then keep only used vertices. Planes refit. */
static bool cleanFaces(Polytope* poly, const V3* p, uint32_t n) {
    for (int round = 0; round < 4; round++) {
        uint8_t faceCount[HULL_MAX_VERTICES] = { 0 };
        for (uint32_t f = 0; f < poly->faceCount; f++) {
            for (uint32_t k = 0; k < poly->faces[f].count; k++) { faceCount[poly->faceVertices[poly->faces[f].first + k]]++; }
        }
        bool removed = false;
        uint32_t write = 0;
        for (uint32_t f = 0; f < poly->faceCount; f++) {
            HullFace* face = &poly->faces[f];
            const uint32_t first = write;
            for (uint32_t k = 0; k < face->count; k++) {
                const uint8_t v = poly->faceVertices[face->first + k];
                if (faceCount[v] < 3) { removed = true; continue; }
                poly->faceVertices[write++] = v;
            }
            face->first = (uint16_t)first;
            face->count = (uint16_t)(write - first);
            if (face->count < 3) { return false; }
        }
        poly->faceVertexCount = write;
        if (!removed) { break; }
    }
    /* used vertices, in first-use order */
    uint8_t remap[HULL_MAX_VERTICES];
    memset(remap, 0xFF, sizeof(remap));
    poly->pointCount = 0;
    for (uint32_t i = 0; i < poly->faceVertexCount; i++) {
        const uint8_t v = poly->faceVertices[i];
        if (v >= n) { return false; }
        if (remap[v] == 0xFF) { remap[v] = (uint8_t)poly->pointCount; poly->points[poly->pointCount++] = p[v]; }
        poly->faceVertices[i] = remap[v];
    }
    for (uint32_t f = 0; f < poly->faceCount; f++) {   /* offset: the farthest vertex (every vertex inside) */
        HullFace* face = &poly->faces[f];
        float d = -INFINITY;
        for (uint32_t k = 0; k < face->count; k++) { d = maxF(d, v3Dot(face->normal, poly->points[poly->faceVertices[face->first + k]])); }
        face->offset = d;
    }
    return poly->pointCount >= 4;
}

/* Unique edges with their two faces; closed (each edge in exactly two faces, opposite ways), V - E + F = 2. */
static uint32_t buildEdges(const Polytope* poly, HullEdge* edges) {
    uint32_t count = 0;
    for (uint32_t f = 0; f < poly->faceCount; f++) {
        const HullFace* face = &poly->faces[f];
        for (uint32_t k = 0; k < face->count; k++) {
            const uint8_t a = poly->faceVertices[face->first + k];
            const uint8_t b = poly->faceVertices[face->first + (k + 1) % face->count];
            uint32_t found = UINT32_MAX;
            for (uint32_t e = 0; e < count; e++) { if (edges[e].a == b && edges[e].b == a) { found = e; break; } }
            if (found != UINT32_MAX) {
                if (edges[found].faceB != 0xFF) { return 0; }
                edges[found].faceB = (uint8_t)f;
                continue;
            }
            for (uint32_t e = 0; e < count; e++) { if (edges[e].a == a && edges[e].b == b) { return 0; } }
            if (count >= HULL_MAX_EDGES) { return 0; }
            edges[count++] = (HullEdge){ a, b, (uint8_t)f, 0xFF };
        }
    }
    for (uint32_t e = 0; e < count; e++) { if (edges[e].faceB == 0xFF) { return 0; } }
    if (poly->pointCount + poly->faceCount != count + 2) { return 0; }
    return count;
}

/* ---------------------------------------------------------------- mass */

typedef struct { float m[3][3]; } M3;

/* Symmetric 3x3 -> eigenvalues (diagonal) + eigenvectors (columns of v). Cyclic Jacobi, fixed rules: deterministic. */
static void jacobi(M3 a, V3* outValues, M3* outVectors) {
    M3 v = { { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } } };
    for (int sweep = 0; sweep < 32; sweep++) {
        const float off = fabsf(a.m[0][1]) + fabsf(a.m[0][2]) + fabsf(a.m[1][2]);
        const float diag = fabsf(a.m[0][0]) + fabsf(a.m[1][1]) + fabsf(a.m[2][2]);
        if (!(off > diag * 1e-9f)) { break; }
        for (int p = 0; p < 2; p++) {
            for (int q = p + 1; q < 3; q++) {
                if (fabsf(a.m[p][q]) <= diag * 1e-12f) { continue; }
                const float theta = (a.m[q][q] - a.m[p][p]) / (2.0f * a.m[p][q]);
                const float t = (theta >= 0.0f ? 1.0f : -1.0f) / (fabsf(theta) + sqrtf(theta * theta + 1.0f));
                const float c = 1.0f / sqrtf(t * t + 1.0f), s = t * c;
                for (int k = 0; k < 3; k++) {   /* a = J^T a J */
                    const float akp = a.m[k][p], akq = a.m[k][q];
                    a.m[k][p] = c * akp - s * akq;
                    a.m[k][q] = s * akp + c * akq;
                }
                for (int k = 0; k < 3; k++) {
                    const float apk = a.m[p][k], aqk = a.m[q][k];
                    a.m[p][k] = c * apk - s * aqk;
                    a.m[q][k] = s * apk + c * aqk;
                }
                for (int k = 0; k < 3; k++) {
                    const float vkp = v.m[k][p], vkq = v.m[k][q];
                    v.m[k][p] = c * vkp - s * vkq;
                    v.m[k][q] = s * vkp + c * vkq;
                }
            }
        }
    }
    *outValues = v3(a.m[0][0], a.m[1][1], a.m[2][2]);
    *outVectors = v;
}

/* Rotation matrix (columns = rotated axes) -> unit quaternion. */
static Q4 quatFromMatrix(const M3* r) {
    const float m00 = r->m[0][0], m11 = r->m[1][1], m22 = r->m[2][2];
    const float trace = m00 + m11 + m22;
    Q4 q;
    if (trace > 0.0f) {
        const float s = sqrtf(trace + 1.0f) * 2.0f;
        q = (Q4){ (r->m[2][1] - r->m[1][2]) / s, (r->m[0][2] - r->m[2][0]) / s, (r->m[1][0] - r->m[0][1]) / s, 0.25f * s };
    } else if (m00 > m11 && m00 > m22) {
        const float s = sqrtf(1.0f + m00 - m11 - m22) * 2.0f;
        q = (Q4){ 0.25f * s, (r->m[0][1] + r->m[1][0]) / s, (r->m[0][2] + r->m[2][0]) / s, (r->m[2][1] - r->m[1][2]) / s };
    } else if (m11 > m22) {
        const float s = sqrtf(1.0f + m11 - m00 - m22) * 2.0f;
        q = (Q4){ (r->m[0][1] + r->m[1][0]) / s, 0.25f * s, (r->m[1][2] + r->m[2][1]) / s, (r->m[0][2] - r->m[2][0]) / s };
    } else {
        const float s = sqrtf(1.0f + m22 - m00 - m11) * 2.0f;
        q = (Q4){ (r->m[0][2] + r->m[2][0]) / s, (r->m[1][2] + r->m[2][1]) / s, 0.25f * s, (r->m[1][0] - r->m[0][1]) / s };
    }
    return q4Normalize(q);
}

/* Volume, centre of mass and inertia (unit density) of the solid polytope: tetrahedra from the vertex centroid over
   each face's fan. Returns false when the volume is ~0. */
static bool massProperties(const Polytope* poly, float* outVolume, V3* outCenter, M3* outInertia) {
    V3 ref = v3(0.0f, 0.0f, 0.0f);
    for (uint32_t i = 0; i < poly->pointCount; i++) { ref = v3Add(ref, poly->points[i]); }
    ref = v3Mul(ref, 1.0f / (float)poly->pointCount);
    double volume = 0.0, cx = 0.0, cy = 0.0, cz = 0.0;
    double c[3][3] = { { 0 } };   /* second moments about ref */
    for (uint32_t f = 0; f < poly->faceCount; f++) {
        const HullFace* face = &poly->faces[f];
        const V3 a = v3Sub(poly->points[poly->faceVertices[face->first]], ref);
        for (uint32_t k = 1; k + 1 < face->count; k++) {
            const V3 b = v3Sub(poly->points[poly->faceVertices[face->first + k]], ref);
            const V3 d = v3Sub(poly->points[poly->faceVertices[face->first + k + 1]], ref);
            const double det = (double)v3Dot(a, v3Cross(b, d));   /* 6 x tetra volume */
            volume += det / 6.0;
            cx += det / 24.0 * ((double)a.x + b.x + d.x);
            cy += det / 24.0 * ((double)a.y + b.y + d.y);
            cz += det / 24.0 * ((double)a.z + b.z + d.z);
            const double s[3] = { (double)a.x + b.x + d.x, (double)a.y + b.y + d.y, (double)a.z + b.z + d.z };
            const double pa[3] = { a.x, a.y, a.z }, pb[3] = { b.x, b.y, b.z }, pd[3] = { d.x, d.y, d.z };
            for (int i = 0; i < 3; i++) {
                for (int j = 0; j < 3; j++) {   /* det / 120 * (aa + bb + dd + s s^T) */
                    c[i][j] += det / 120.0 * (pa[i] * pa[j] + pb[i] * pb[j] + pd[i] * pd[j] + s[i] * s[j]);
                }
            }
        }
    }
    if (!(volume > 0.0)) { return false; }
    const double com[3] = { cx / volume, cy / volume, cz / volume };
    for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) { c[i][j] -= volume * com[i] * com[j]; } }   /* about the centre */
    const double trace = c[0][0] + c[1][1] + c[2][2];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) { outInertia->m[i][j] = (float)(((i == j) ? trace : 0.0) - c[i][j]); }
    }
    *outVolume = (float)volume;
    *outCenter = v3Add(ref, v3((float)com[0], (float)com[1], (float)com[2]));
    return true;
}

/* ---------------------------------------------------------------- build */

static bool buildHull(PHull* h, const float* positions, uint32_t pointCount) {
    V3* p = malloc(sizeof(V3) * pointCount);
    if (p == NULL) { return false; }
    for (uint32_t i = 0; i < pointCount; i++) { p[i] = v3(positions[i * 3], positions[i * 3 + 1], positions[i * 3 + 2]); }
    uint32_t n = weldPoints(p, pointCount);
    if (n > HULL_MAX_VERTICES) { n = reducePoints(p, n); qsort(p, n, sizeof(V3), comparePoints); }
    if (n < 4) { free(p); return false; }
    Box3 box = { p[0], p[0] };
    for (uint32_t i = 1; i < n; i++) { box.min = v3Min(box.min, p[i]); box.max = v3Max(box.max, p[i]); }
    const V3 span = v3Sub(box.max, box.min);
    const float size = maxF(span.x, maxF(span.y, span.z));
    const V3 far = v3Max(v3Abs(box.min), v3Abs(box.max));
    float eps = 1e-6f * maxF(size, far.x + far.y + far.z);
    if (!(size > 0.0f) || !isfinite(size)) { free(p); return false; }

    HTri* tris = malloc(sizeof(HTri) * HULL_MAX_TRIANGLES);
    Polytope* poly = malloc(sizeof(Polytope));
    HullEdge edges[HULL_MAX_EDGES];
    uint32_t edgeCount = 0;
    bool built = false;
    for (int attempt = 0; tris != NULL && poly != NULL && attempt < 4 && !built; attempt++, eps *= 10.0f) {   /* looser on failure */
        Builder b = { p, tris, 0 };
        built = buildTriangles(&b, p, n, eps) && mergeFaces(&b, p, n, size, poly) && cleanFaces(poly, p, n) &&
                (edgeCount = buildEdges(poly, edges)) > 0;
    }
    free(tris);
    free(p);
    float volume;
    V3 center;
    M3 inertia;
    if (!built || !massProperties(poly, &volume, &center, &inertia)) { free(poly); return false; }

    /* principal axes (a shape already on its axes keeps them: no rotation from rounding noise) */
    V3 moments;
    M3 axes;
    const float offDiagonal = fabsf(inertia.m[0][1]) + fabsf(inertia.m[0][2]) + fabsf(inertia.m[1][2]);
    const float diagonal = inertia.m[0][0] + inertia.m[1][1] + inertia.m[2][2];
    if (offDiagonal <= diagonal * 1e-5f) {
        moments = v3(inertia.m[0][0], inertia.m[1][1], inertia.m[2][2]);
        axes = (M3){ { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } } };
    } else {
        jacobi(inertia, &moments, &axes);
        const V3 c0 = v3(axes.m[0][0], axes.m[1][0], axes.m[2][0]);
        const V3 c1 = v3(axes.m[0][1], axes.m[1][1], axes.m[2][1]);
        const V3 c2 = v3(axes.m[0][2], axes.m[1][2], axes.m[2][2]);
        if (v3Dot(v3Cross(c0, c1), c2) < 0.0f) { for (int k = 0; k < 3; k++) { axes.m[k][2] = -axes.m[k][2]; } }   /* right-handed */
    }
    const Q4 rotation = quatFromMatrix(&axes);

    /* store in the mass frame: hull = R^T (input - center) */
    h->vertexCount = poly->pointCount;
    h->faceCount = poly->faceCount;
    h->faceVertexCount = poly->faceVertexCount;
    h->edgeCount = edgeCount;
    h->vertices = malloc(sizeof(V3) * h->vertexCount);
    h->faces = malloc(sizeof(HullFace) * h->faceCount);
    h->faceVertices = malloc(h->faceVertexCount);
    h->edges = malloc(sizeof(HullEdge) * edgeCount);
    if (h->vertices == NULL || h->faces == NULL || h->faceVertices == NULL || h->edges == NULL) {
        free(h->vertices); free(h->faces); free(h->faceVertices); free(h->edges); free(poly);
        return false;
    }
    h->bounds = (Box3){ v3(INFINITY, INFINITY, INFINITY), v3(-INFINITY, -INFINITY, -INFINITY) };
    for (uint32_t i = 0; i < h->vertexCount; i++) {
        h->vertices[i] = q4RotateInv(rotation, v3Sub(poly->points[i], center));
        h->bounds.min = v3Min(h->bounds.min, h->vertices[i]);
        h->bounds.max = v3Max(h->bounds.max, h->vertices[i]);
    }
    memcpy(h->faceVertices, poly->faceVertices, h->faceVertexCount);
    for (uint32_t f = 0; f < h->faceCount; f++) {
        HullFace face = poly->faces[f];
        face.normal = v3Normalize(q4RotateInv(rotation, face.normal));
        float d = -INFINITY;
        for (uint32_t k = 0; k < face.count; k++) { d = maxF(d, v3Dot(face.normal, h->vertices[h->faceVertices[face.first + k]])); }
        face.offset = d;
        h->faces[f] = face;
    }
    memcpy(h->edges, edges, sizeof(HullEdge) * edgeCount);
    h->volume = volume;
    h->inertia = v3Mul(moments, 1.0f / volume);   /* per kg at uniform density */
    h->center = center;
    h->rotation = rotation;
    free(poly);
    return true;
}

/* ---------------------------------------------------------------- registry */

/* One allocation per hull: bodies keep PHull pointers, so a hull never moves. */
static PHull**  hulls = NULL;
static uint8_t* hullGenerations = NULL;
static uint32_t hullCount = 0, hullCapacity = 0;

static void freeHull(PHull* h) {
    free(h->vertices);
    free(h->faces);
    free(h->faceVertices);
    free(h->edges);
}

bool hullCreate(const float* positions, uint32_t pointCount, uint32_t* outHandle) {
    if (positions == NULL || outHandle == NULL || pointCount < 4 || pointCount > (1u << 26)) { return false; }
    for (uint32_t i = 0; i < pointCount * 3; i++) { if (!isfinite(positions[i])) { return false; } }
    uint32_t index = 0;
    while (index < hullCount && hulls[index] != NULL) { index++; }
    if (index == hullCount) {
        if (hullCount == hullCapacity) {
            const uint32_t capacity = hullCapacity ? hullCapacity * 2 : 64;
            if (capacity > (1u << 24)) { return false; }
            PHull** grown = realloc(hulls, sizeof(PHull*) * capacity);
            if (grown == NULL) { return false; }
            hulls = grown;
            uint8_t* gens = realloc(hullGenerations, capacity);
            if (gens == NULL) { return false; }
            hullGenerations = gens;
            memset(&hullGenerations[hullCapacity], 0, capacity - hullCapacity);
            hullCapacity = capacity;
        }
        hulls[hullCount++] = NULL;
    }
    PHull* h = calloc(1, sizeof(PHull));
    if (h == NULL) { return false; }
    if (!buildHull(h, positions, pointCount)) { free(h); return false; }
    uint8_t generation = (uint8_t)(hullGenerations[index] + 1u);
    if (generation == 0) { generation = 1; }
    hullGenerations[index] = generation;
    h->generation = generation;
    h->alive = true;
    hulls[index] = h;
    *outHandle = (index << 8) | generation;
    return true;
}

PHull* hullFromHandle(uint32_t handle) {
    const uint32_t index = HULL_HANDLE_INDEX(handle);
    if (handle == 0 || index >= hullCount || hulls[index] == NULL || hulls[index]->generation != HULL_HANDLE_GEN(handle)) { return NULL; }
    return hulls[index];
}

bool hullDestroy(uint32_t handle) {
    PHull* h = hullFromHandle(handle);
    if (h == NULL || h->users > 0) { return false; }
    freeHull(h);
    free(h);
    hulls[HULL_HANDLE_INDEX(handle)] = NULL;
    return true;
}

void hullFreeAll(void) {
    for (uint32_t i = 0; i < hullCount; i++) {
        if (hulls[i] != NULL) { freeHull(hulls[i]); free(hulls[i]); }
    }
    free(hulls);
    free(hullGenerations);
    hulls = NULL;
    hullGenerations = NULL;
    hullCount = hullCapacity = 0;
}
