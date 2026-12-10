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

#include "phys_mesh.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define MESH_HANDLE_INDEX(h) ((h) >> 8)
#define MESH_HANDLE_GEN(h)   ((uint8_t)((h) & 0xFFu))
#define MESH_ACTIVE_COS 0.996f   /* an edge bending less than ~5 degrees is part of the surface */

/* One allocation per mesh: bodies keep PMesh pointers, so a mesh never moves. */
static PMesh**  meshes = NULL;
static uint8_t* meshGenerations = NULL;   /* per index, survives the mesh (a freed handle stays invalid) */
static uint32_t meshCount = 0, meshCapacity = 0;

static void freeMesh(PMesh* m) {
    free(m->vertices);
    free(m->triangles);
    free(m->activeEdges);
    free(m->nodes);
    m->vertices = NULL; m->triangles = NULL; m->activeEdges = NULL; m->nodes = NULL;
    m->vertexCount = m->triangleCount = m->nodeCount = 0;
    m->alive = false;
}

/* ---------------------------------------------------------------- welding */

static const float* sortPositions;
static int comparePosition(const void* pa, const void* pb) {
    const float* a = &sortPositions[*(const uint32_t*)pa * 3];
    const float* b = &sortPositions[*(const uint32_t*)pb * 3];
    for (int k = 0; k < 3; k++) { if (a[k] < b[k]) { return -1; } if (a[k] > b[k]) { return 1; } }
    const uint32_t ia = *(const uint32_t*)pa, ib = *(const uint32_t*)pb;   /* stable: ties by index */
    return ia < ib ? -1 : ia > ib;
}

/* remap[i] = the welded vertex of input vertex i; returns the welded count (vertices written to out). */
static uint32_t weld(const float* positions, uint32_t count, uint32_t* remap, V3* out) {
    uint32_t* order = malloc(sizeof(uint32_t) * (count ? count : 1));
    if (order == NULL) { return 0; }
    for (uint32_t i = 0; i < count; i++) { order[i] = i; }
    sortPositions = positions;
    qsort(order, count, sizeof(uint32_t), comparePosition);
    uint32_t welded = 0;
    for (uint32_t k = 0; k < count; k++) {
        const float* p = &positions[order[k] * 3];
        if (k == 0 || memcmp(p, &positions[order[k - 1] * 3], sizeof(float) * 3) != 0) {
            out[welded++] = v3(p[0], p[1], p[2]);
        }
        remap[order[k]] = welded - 1;
    }
    free(order);
    return welded;
}

/* ---------------------------------------------------------------- active edges */

typedef struct { uint32_t lo, hi, triangle, edge; } EdgeRef;

static int compareEdge(const void* pa, const void* pb) {
    const EdgeRef* a = pa; const EdgeRef* b = pb;
    if (a->lo != b->lo) { return a->lo < b->lo ? -1 : 1; }
    if (a->hi != b->hi) { return a->hi < b->hi ? -1 : 1; }
    if (a->triangle != b->triangle) { return a->triangle < b->triangle ? -1 : 1; }
    return a->edge < b->edge ? -1 : a->edge > b->edge;
}

static V3 triangleNormal(const PMesh* m, uint32_t t) {
    const V3 a = m->vertices[m->triangles[t][0]], b = m->vertices[m->triangles[t][1]], c = m->vertices[m->triangles[t][2]];
    return v3Normalize(v3Cross(v3Sub(b, a), v3Sub(c, a)));
}

/* Open edges and edges shared by more than two triangles stay active; a two-triangle edge is active only when it
   bends outwards (convex) by more than ~5 degrees. */
static bool findActiveEdges(PMesh* m) {
    const uint32_t n = m->triangleCount * 3;
    EdgeRef* edges = malloc(sizeof(EdgeRef) * (n ? n : 1));
    if (edges == NULL) { return false; }
    for (uint32_t t = 0; t < m->triangleCount; t++) {
        m->activeEdges[t] = 7u;
        for (uint32_t k = 0; k < 3; k++) {
            const uint32_t a = m->triangles[t][k], b = m->triangles[t][(k + 1) % 3];
            edges[t * 3 + k] = (EdgeRef){ a < b ? a : b, a < b ? b : a, t, k };
        }
    }
    qsort(edges, n, sizeof(EdgeRef), compareEdge);
    for (uint32_t i = 0; i < n;) {
        uint32_t j = i + 1;
        while (j < n && edges[j].lo == edges[i].lo && edges[j].hi == edges[i].hi) { j++; }
        if (j - i == 2) {
            const EdgeRef* e0 = &edges[i]; const EdgeRef* e1 = &edges[i + 1];
            const V3 n0 = triangleNormal(m, e0->triangle), n1 = triangleNormal(m, e1->triangle);
            /* the other triangle's far vertex above this one's plane = concave (a valley): never sticks out */
            const uint32_t far1 = m->triangles[e1->triangle][(e1->edge + 2) % 3];
            const float side = v3Dot(n0, v3Sub(m->vertices[far1], m->vertices[e0->lo]));
            const bool convex = side < 0.0f;
            const bool flat = v3Dot(n0, n1) > MESH_ACTIVE_COS;
            if (flat || !convex) {
                m->activeEdges[e0->triangle] &= (uint8_t)~(1u << e0->edge);
                m->activeEdges[e1->triangle] &= (uint8_t)~(1u << e1->edge);
            }
        }
        i = j;
    }
    free(edges);
    return true;
}

/* ---------------------------------------------------------------- BVH */

static Box3 triangleBox(const PMesh* m, uint32_t t) {
    const V3 a = m->vertices[m->triangles[t][0]], b = m->vertices[m->triangles[t][1]], c = m->vertices[m->triangles[t][2]];
    return (Box3){ v3Min(a, v3Min(b, c)), v3Max(a, v3Max(b, c)) };
}

static float axisOf(V3 v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

static const float* sortKeys;
static int compareKey(const void* pa, const void* pb) {
    const uint32_t a = *(const uint32_t*)pa, b = *(const uint32_t*)pb;
    if (sortKeys[a] != sortKeys[b]) { return sortKeys[a] < sortKeys[b] ? -1 : 1; }
    return a < b ? -1 : a > b;
}

/* Top-down, depth first (left child = node + 1, `first` of an inner node = its right child): split the triangles'
   centroids at the median of the widest axis. Median splits keep the depth at log2(n). `order` is permuted. */
static uint32_t buildNode(PMesh* m, uint32_t* order, float* keys, uint32_t first, uint32_t count) {
    const uint32_t index = m->nodeCount++;
    Box3 box = triangleBox(m, order[first]);
    V3 cmin = v3Mul(v3Add(box.min, box.max), 0.5f), cmax = cmin;
    for (uint32_t i = 1; i < count; i++) {
        const Box3 b = triangleBox(m, order[first + i]);
        box = box3Union(box, b);
        const V3 c = v3Mul(v3Add(b.min, b.max), 0.5f);
        cmin = v3Min(cmin, c);
        cmax = v3Max(cmax, c);
    }
    m->nodes[index].box = box;
    if (count <= MESH_LEAF) {
        m->nodes[index].first = first;
        m->nodes[index].count = count;
        return index;
    }
    const V3 e = v3Sub(cmax, cmin);
    const int axis = e.x >= e.y && e.x >= e.z ? 0 : e.y >= e.z ? 1 : 2;
    for (uint32_t i = 0; i < count; i++) {
        const Box3 b = triangleBox(m, order[first + i]);
        keys[order[first + i]] = axisOf(b.min, axis) + axisOf(b.max, axis);
    }
    sortKeys = keys;
    qsort(&order[first], count, sizeof(uint32_t), compareKey);
    const uint32_t half = count / 2;
    m->nodes[index].count = 0;
    buildNode(m, order, keys, first, half);                                              /* = index + 1 */
    m->nodes[index].first = buildNode(m, order, keys, first + half, count - half);       /* right */
    return index;
}

/* ---------------------------------------------------------------- registry */

static bool buildMesh(PMesh* m, const float* positions, uint32_t vertexCount, const uint32_t* indices, uint32_t triangleCount) {
    uint32_t* remap = malloc(sizeof(uint32_t) * vertexCount);
    m->vertices = malloc(sizeof(V3) * vertexCount);
    uint32_t (*tris)[3] = malloc(sizeof(uint32_t) * 3 * triangleCount);
    uint32_t* order = malloc(sizeof(uint32_t) * triangleCount);
    float* keys = malloc(sizeof(float) * triangleCount);
    bool ok = remap != NULL && m->vertices != NULL && tris != NULL && order != NULL && keys != NULL;
    if (ok) {
        m->vertexCount = weld(positions, vertexCount, remap, m->vertices);
        ok = m->vertexCount > 0;
    }
    uint32_t kept = 0;
    for (uint32_t t = 0; ok && t < triangleCount; t++) {   /* degenerate (welded to a line / point) triangles go */
        const uint32_t a = remap[indices[t * 3]], b = remap[indices[t * 3 + 1]], c = remap[indices[t * 3 + 2]];
        if (a == b || b == c || a == c) { continue; }
        const V3 n = v3Cross(v3Sub(m->vertices[b], m->vertices[a]), v3Sub(m->vertices[c], m->vertices[a]));
        if (v3Len2(n) < 1e-24f) { continue; }
        tris[kept][0] = a; tris[kept][1] = b; tris[kept][2] = c;
        order[kept] = kept;
        kept++;
    }
    ok = ok && kept > 0;
    if (ok) {
        m->triangles = tris;
        m->triangleCount = kept;
        m->nodes = malloc(sizeof(MeshNode) * (kept * 2));
        ok = m->nodes != NULL;
    }
    if (ok) {
        m->nodeCount = 0;
        buildNode(m, order, keys, 0, kept);
        /* triangles in tree order: leaves address them as ranges */
        uint32_t (*sorted)[3] = malloc(sizeof(uint32_t) * 3 * kept);
        ok = sorted != NULL;
        for (uint32_t i = 0; ok && i < kept; i++) { memcpy(sorted[i], tris[order[i]], sizeof(uint32_t) * 3); }
        if (ok) { free(tris); m->triangles = sorted; tris = NULL; }
    }
    if (ok) {
        m->activeEdges = malloc(kept);
        ok = m->activeEdges != NULL && findActiveEdges(m);
        m->bounds = m->nodes[0].box;
    }
    free(remap); free(order); free(keys);
    if (!ok) {
        if (m->triangles != tris) { free(tris); }
        freeMesh(m);
    }
    return ok;
}

bool meshCreate(const float* positions, uint32_t vertexCount, const uint32_t* indices, uint32_t triangleCount, uint32_t* outHandle) {
    if (positions == NULL || indices == NULL || outHandle == NULL || vertexCount == 0 || triangleCount == 0) { return false; }
    if (vertexCount > (1u << 28) || triangleCount > (1u << 28)) { return false; }
    for (uint32_t i = 0; i < triangleCount * 3; i++) { if (indices[i] >= vertexCount) { return false; } }
    for (uint32_t i = 0; i < vertexCount * 3; i++) { if (!isfinite(positions[i])) { return false; } }

    uint32_t index = 0;
    while (index < meshCount && meshes[index] != NULL) { index++; }
    if (index == meshCount) {
        if (meshCount == meshCapacity) {
            const uint32_t capacity = meshCapacity ? meshCapacity * 2 : 64;
            if (capacity > (1u << 24)) { return false; }
            PMesh** grown = realloc(meshes, sizeof(PMesh*) * capacity);
            if (grown == NULL) { return false; }
            meshes = grown;
            uint8_t* gens = realloc(meshGenerations, capacity);
            if (gens == NULL) { return false; }
            meshGenerations = gens;
            memset(&meshGenerations[meshCapacity], 0, capacity - meshCapacity);
            meshCapacity = capacity;
        }
        meshes[meshCount++] = NULL;
    }
    PMesh* m = calloc(1, sizeof(PMesh));
    if (m == NULL) { return false; }
    if (!buildMesh(m, positions, vertexCount, indices, triangleCount)) { free(m); return false; }
    uint8_t generation = (uint8_t)(meshGenerations[index] + 1u);
    if (generation == 0) { generation = 1; }
    meshGenerations[index] = generation;
    m->generation = generation;
    m->alive = true;
    meshes[index] = m;
    *outHandle = (index << 8) | generation;
    return true;
}

PMesh* meshFromHandle(uint32_t handle) {
    const uint32_t index = MESH_HANDLE_INDEX(handle);
    if (handle == 0 || index >= meshCount || meshes[index] == NULL || meshes[index]->generation != MESH_HANDLE_GEN(handle)) { return NULL; }
    return meshes[index];
}

bool meshDestroy(uint32_t handle) {
    PMesh* m = meshFromHandle(handle);
    if (m == NULL || m->users > 0) { return false; }
    freeMesh(m);
    free(m);
    meshes[MESH_HANDLE_INDEX(handle)] = NULL;
    return true;
}

void meshFreeAll(void) {
    for (uint32_t i = 0; i < meshCount; i++) {
        if (meshes[i] != NULL) { freeMesh(meshes[i]); free(meshes[i]); }
    }
    free(meshes);
    free(meshGenerations);
    meshes = NULL;
    meshGenerations = NULL;
    meshCount = meshCapacity = 0;
}

/* ---------------------------------------------------------------- queries */

uint32_t meshQueryBox(const PMesh* m, Box3 box, uint32_t* out, uint32_t max) {
    uint32_t stack[64];
    int top = 0;
    uint32_t found = 0;
    stack[top++] = 0;
    while (top > 0) {
        const MeshNode* node = &m->nodes[stack[--top]];
        if (!box3Overlap(node->box, box)) { continue; }
        if (node->count > 0) {
            for (uint32_t i = 0; i < node->count; i++) {
                const uint32_t t = node->first + i;
                const Box3 tb = triangleBox(m, t);
                if (!box3Overlap(tb, box)) { continue; }
                if (found < max) { out[found] = t; }
                found++;
            }
            continue;
        }
        const uint32_t self = (uint32_t)(node - m->nodes);
        stack[top++] = node->first;   /* right popped after left: tree order */
        stack[top++] = self + 1;
    }
    return found;
}

/* Möller-Trumbore, both sides. */
static bool rayTriangle(V3 o, V3 d, V3 a, V3 b, V3 c, float maxT, float* outT) {
    const V3 e1 = v3Sub(b, a), e2 = v3Sub(c, a);
    const V3 p = v3Cross(d, e2);
    const float det = v3Dot(e1, p);
    if (fabsf(det) < 1e-12f) { return false; }
    const float inv = 1.0f / det;
    const V3 s = v3Sub(o, a);
    const float u = v3Dot(s, p) * inv;
    if (u < 0.0f || u > 1.0f) { return false; }
    const V3 q = v3Cross(s, e1);
    const float v = v3Dot(d, q) * inv;
    if (v < 0.0f || u + v > 1.0f) { return false; }
    const float t = v3Dot(e2, q) * inv;
    if (t < 0.0f || t > maxT) { return false; }
    *outT = t;
    return true;
}

/* Slab test: entry distance of the ray into the box, or false. */
static bool rayBox3(V3 o, V3 inv, Box3 b, float maxT, float* tEnter) {
    float t0 = 0.0f, t1 = maxT;
    const float oa[3] = { o.x, o.y, o.z }, ia[3] = { inv.x, inv.y, inv.z };
    const float lo[3] = { b.min.x, b.min.y, b.min.z }, hi[3] = { b.max.x, b.max.y, b.max.z };
    for (int k = 0; k < 3; k++) {
        float n = (lo[k] - oa[k]) * ia[k], f = (hi[k] - oa[k]) * ia[k];
        if (n > f) { const float t = n; n = f; f = t; }
        if (n > t0) { t0 = n; }
        if (f < t1) { t1 = f; }
        if (t0 > t1) { return false; }   /* NaN (0 * inf on a slab edge) fails the compares: counts as a hit, safe */
    }
    *tEnter = t0;
    return true;
}

bool meshRaycast(const PMesh* m, V3 o, V3 d, float maxT, float* outT, V3* outNormal, uint32_t* outTriangle) {
    const V3 inv = v3(1.0f / d.x, 1.0f / d.y, 1.0f / d.z);
    uint32_t stack[64];
    int top = 0;
    float best = maxT;
    uint32_t bestTriangle = UINT32_MAX;
    float enter;
    if (!rayBox3(o, inv, m->nodes[0].box, best, &enter)) { return false; }
    stack[top++] = 0;
    while (top > 0) {
        const uint32_t self = stack[--top];
        const MeshNode* node = &m->nodes[self];
        if (!rayBox3(o, inv, node->box, best, &enter)) { continue; }
        if (node->count > 0) {
            for (uint32_t i = 0; i < node->count; i++) {
                const uint32_t t = node->first + i;
                float hit;
                if (rayTriangle(o, d, m->vertices[m->triangles[t][0]], m->vertices[m->triangles[t][1]], m->vertices[m->triangles[t][2]], best, &hit) &&
                    (hit < best || (hit == best && t < bestTriangle))) {
                    best = hit;
                    bestTriangle = t;
                }
            }
            continue;
        }
        /* nearer child last (popped first) */
        const uint32_t left = self + 1, right = node->first;
        float el = 0.0f, er = 0.0f;
        const bool hl = rayBox3(o, inv, m->nodes[left].box, best, &el);
        const bool hr = rayBox3(o, inv, m->nodes[right].box, best, &er);
        if (hl && hr) {
            if (el <= er) { stack[top++] = right; stack[top++] = left; }
            else          { stack[top++] = left;  stack[top++] = right; }
        } else if (hl) { stack[top++] = left; }
        else if (hr)   { stack[top++] = right; }
    }
    if (bestTriangle == UINT32_MAX) { return false; }
    V3 n = triangleNormal(m, bestTriangle);
    if (v3Dot(n, d) > 0.0f) { n = v3Mul(n, -1.0f); }
    *outT = best;
    *outNormal = n;
    if (outTriangle != NULL) { *outTriangle = bestTriangle; }
    return true;
}
