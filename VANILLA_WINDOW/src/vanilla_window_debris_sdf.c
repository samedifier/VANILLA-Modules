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

/* Debris world SDF bake (vanilla_window_debris_sdf.h). */

#include "vanilla_window_debris_sdf.h"
#include "vanilla_platform.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct { float x, y, z; } S3;

static inline S3 s3(float x, float y, float z) { return (S3){ x, y, z }; }
static inline S3 sub(S3 a, S3 b) { return s3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline S3 add(S3 a, S3 b) { return s3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline S3 mul(S3 a, float s) { return s3(a.x * s, a.y * s, a.z * s); }
static inline float dot(S3 a, S3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline S3 cross(S3 a, S3 b) { return s3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static S3 rotate(const float q[4], S3 v) {
    const S3 u = s3(q[0], q[1], q[2]);
    const S3 t = mul(cross(u, v), 2.0f);
    return add(add(v, mul(t, q[3])), cross(u, t));
}
static S3 rotateInv(const float q[4], S3 v) {
    const float c[4] = { -q[0], -q[1], -q[2], q[3] };
    return rotate(c, v);
}

/* Closest point of triangle abc to p (Ericson, Real-Time Collision Detection 5.1.5). */
static S3 closestOnTriangle(S3 p, S3 a, S3 b, S3 c) {
    const S3 ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
    const float d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) { return a; }
    const S3 bp = sub(p, b);
    const float d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) { return b; }
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) { return add(a, mul(ab, d1 / (d1 - d3))); }
    const S3 cp = sub(p, c);
    const float d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) { return c; }
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) { return add(a, mul(ac, d2 / (d2 - d6))); }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) { return add(b, mul(sub(c, b), (d4 - d3) / ((d4 - d3) + (d5 - d6)))); }
    const float denom = 1.0f / (va + vb + vc);
    return add(a, add(mul(ab, vb * denom), mul(ac, vc * denom)));
}

static float primitiveDistance(const VANILLA_SdfPrimitive* s, S3 p) {
    const S3 c = s3(s->position[0], s->position[1], s->position[2]);
    if (s->type == 1u) { return sqrtf(dot(sub(p, c), sub(p, c))) - s->size[0]; }
    const S3 l = rotateInv(s->rotation, sub(p, c));
    if (s->type == 3u) {
        const S3 q = s3(l.x, l.y - clampf(l.y, -s->size[1], s->size[1]), l.z);
        return sqrtf(dot(q, q)) - s->size[0];
    }
    const S3 d = s3(fabsf(l.x) - s->size[0], fabsf(l.y) - s->size[1], fabsf(l.z) - s->size[2]);   /* box */
    const S3 o = s3(fmaxf(d.x, 0.0f), fmaxf(d.y, 0.0f), fmaxf(d.z, 0.0f));
    return sqrtf(dot(o, o)) + fminf(fmaxf(d.x, fmaxf(d.y, d.z)), 0.0f);
}

static void primitiveBounds(const VANILLA_SdfPrimitive* s, S3* lo, S3* hi) {
    S3 e;
    if (s->type == 1u) {
        e = s3(s->size[0], s->size[0], s->size[0]);
    } else {
        const S3 h = s->type == 3u ? s3(s->size[0], s->size[1] + s->size[0], s->size[0]) : s3(s->size[0], s->size[1], s->size[2]);
        const S3 ax = rotate(s->rotation, s3(1, 0, 0)), ay = rotate(s->rotation, s3(0, 1, 0)), az = rotate(s->rotation, s3(0, 0, 1));
        e = s3(fabsf(ax.x) * h.x + fabsf(ay.x) * h.y + fabsf(az.x) * h.z,
               fabsf(ax.y) * h.x + fabsf(ay.y) * h.y + fabsf(az.y) * h.z,
               fabsf(ax.z) * h.x + fabsf(ay.z) * h.y + fabsf(az.z) * h.z);
    }
    const S3 c = s3(s->position[0], s->position[1], s->position[2]);
    *lo = sub(c, e);
    *hi = add(c, e);
}

typedef struct {
    const float* triangles;
    uint32_t triangleCount;
    const VANILLA_SdfPrimitive* primitives;
    uint32_t primitiveCount;
    VANILLA_Sdf* sdf;
    float* distance;   /* signed, +band = free */
    uint32_t zBegin, zEnd;
} BakeJob;

/* Voxel range [*i0, *i1) on one axis covering [lo, hi] (+ band), clipped to the grid / slab. */
static bool voxelRange(float lo, float hi, float origin, float voxel, float band, uint32_t begin, uint32_t end, uint32_t* i0, uint32_t* i1) {
    const float a = floorf((lo - band - origin) / voxel - 0.5f), b = ceilf((hi + band - origin) / voxel - 0.5f) + 1.0f;
    const float from = fmaxf(a, (float)begin), to = fminf(b, (float)end);
    if (!(from < to)) { return false; }
    *i0 = (uint32_t)from;
    *i1 = (uint32_t)to;
    return true;
}

static VANILLA_THREAD_FN(bakeSlab) {
    BakeJob* j = arg;
    VANILLA_Sdf* s = j->sdf;
    const float h = s->voxel, B = s->band;
    const uint32_t nx = s->dims[0], ny = s->dims[1];

    for (uint32_t t = 0; t < j->triangleCount; t++) {   /* nearest triangle wins; a tie goes to the outside */
        const float* v = j->triangles + (size_t)t * 9;
        const S3 a = s3(v[0], v[1], v[2]), b = s3(v[3], v[4], v[5]), c = s3(v[6], v[7], v[8]);
        const S3 n = cross(sub(b, a), sub(c, a));
        const float n2 = dot(n, n);
        if (n2 < 1e-20f) { continue; }
        const S3 unit = mul(n, 1.0f / sqrtf(n2));
        const float planeOffset = dot(unit, a);
        uint32_t x0, x1, y0, y1, z0, z1;
        if (!voxelRange(fminf(a.z, fminf(b.z, c.z)), fmaxf(a.z, fmaxf(b.z, c.z)), s->origin[2], h, B, j->zBegin, j->zEnd, &z0, &z1)) { continue; }
        if (!voxelRange(fminf(a.y, fminf(b.y, c.y)), fmaxf(a.y, fmaxf(b.y, c.y)), s->origin[1], h, B, 0, ny, &y0, &y1)) { continue; }
        if (!voxelRange(fminf(a.x, fminf(b.x, c.x)), fmaxf(a.x, fmaxf(b.x, c.x)), s->origin[0], h, B, 0, nx, &x0, &x1)) { continue; }
        for (uint32_t z = z0; z < z1; z++) {
            for (uint32_t y = y0; y < y1; y++) {
                for (uint32_t x = x0; x < x1; x++) {
                    const S3 p = s3(s->origin[0] + ((float)x + 0.5f) * h, s->origin[1] + ((float)y + 0.5f) * h, s->origin[2] + ((float)z + 0.5f) * h);
                    float* cur = &j->distance[((size_t)z * ny + y) * nx + x];
                    const float old = fabsf(*cur);
                    const float plane = dot(unit, p) - planeOffset;   /* never more than the distance: a cheap skip */
                    if (fabsf(plane) > old + 1e-6f * h) { continue; }
                    const S3 d = sub(p, closestOnTriangle(p, a, b, c));
                    const float dist = sqrtf(dot(d, d));
                    if (dist >= B) { continue; }
                    const float signedDist = plane >= 0.0f ? dist : -dist;
                    if (dist < old - 1e-6f * h || (dist <= old + 1e-6f * h && signedDist > *cur)) { *cur = signedDist; }
                }
            }
        }
    }

    for (uint32_t k = 0; k < j->primitiveCount; k++) {   /* solids: union (the lower value) */
        const VANILLA_SdfPrimitive* pr = &j->primitives[k];
        S3 lo, hi;
        primitiveBounds(pr, &lo, &hi);
        uint32_t x0, x1, y0, y1, z0, z1;
        if (!voxelRange(lo.z, hi.z, s->origin[2], h, B, j->zBegin, j->zEnd, &z0, &z1)) { continue; }
        if (!voxelRange(lo.y, hi.y, s->origin[1], h, B, 0, ny, &y0, &y1)) { continue; }
        if (!voxelRange(lo.x, hi.x, s->origin[0], h, B, 0, nx, &x0, &x1)) { continue; }
        for (uint32_t z = z0; z < z1; z++) {
            for (uint32_t y = y0; y < y1; y++) {
                for (uint32_t x = x0; x < x1; x++) {
                    const S3 p = s3(s->origin[0] + ((float)x + 0.5f) * h, s->origin[1] + ((float)y + 0.5f) * h, s->origin[2] + ((float)z + 0.5f) * h);
                    const float d = primitiveDistance(pr, p);
                    float* cur = &j->distance[((size_t)z * ny + y) * nx + x];
                    if (d < *cur) { *cur = d; }
                }
            }
        }
    }
    return VANILLA_THREAD_RETURN;
}

void VANILLA_sdfFree(VANILLA_Sdf* sdf) {
    free(sdf->values);
    memset(sdf, 0, sizeof(*sdf));
}

bool VANILLA_sdfBake(const float* triangles, uint32_t triangleCount, const VANILLA_SdfPrimitive* primitives,
                     uint32_t primitiveCount, uint64_t maxBytes, uint32_t threads, VANILLA_Sdf* out) {
    memset(out, 0, sizeof(*out));
    S3 lo = s3(1e30f, 1e30f, 1e30f), hi = s3(-1e30f, -1e30f, -1e30f);
    for (uint64_t i = 0; i < (uint64_t)triangleCount * 3; i++) {
        const float* v = triangles + i * 3;
        lo = s3(fminf(lo.x, v[0]), fminf(lo.y, v[1]), fminf(lo.z, v[2]));
        hi = s3(fmaxf(hi.x, v[0]), fmaxf(hi.y, v[1]), fmaxf(hi.z, v[2]));
    }
    for (uint32_t k = 0; k < primitiveCount; k++) {
        S3 a, b;
        primitiveBounds(&primitives[k], &a, &b);
        lo = s3(fminf(lo.x, a.x), fminf(lo.y, a.y), fminf(lo.z, a.z));
        hi = s3(fmaxf(hi.x, b.x), fmaxf(hi.y, b.y), fmaxf(hi.z, b.z));
    }
    if (!(lo.x <= hi.x) || !(lo.y <= hi.y) || !(lo.z <= hi.z)) { return false; }
    if (!(hi.x - lo.x < 1e6f) || !(hi.y - lo.y < 1e6f) || !(hi.z - lo.z < 1e6f)) { return false; }   /* NaN / absurd */

    /* The finest voxel that fits the budget (the band around the bounds included). */
    const uint64_t maxVoxels = maxBytes / sizeof(int16_t);
    float h = VANILLA_SDF_TARGET_CELL;
    uint32_t dims[3];
    for (;;) {
        const float pad = (VANILLA_SDF_BAND + 1.0f) * h;
        const float e[3] = { hi.x - lo.x + 2.0f * pad, hi.y - lo.y + 2.0f * pad, hi.z - lo.z + 2.0f * pad };
        uint64_t total = 1;
        bool fits = true;
        for (int a = 0; a < 3; a++) {
            dims[a] = (uint32_t)ceilf(e[a] / h);
            if (dims[a] < 2) { dims[a] = 2; }
            fits = fits && dims[a] <= VANILLA_SDF_MAX_AXIS;
            total *= dims[a];
        }
        if (fits && total <= maxVoxels) { break; }
        h *= 1.1f;
    }
    const float pad = (VANILLA_SDF_BAND + 1.0f) * h;
    out->origin[0] = lo.x - pad;
    out->origin[1] = lo.y - pad;
    out->origin[2] = lo.z - pad;
    out->voxel = h;
    out->band = VANILLA_SDF_BAND * h;
    memcpy(out->dims, dims, sizeof(dims));

    const size_t count = (size_t)dims[0] * dims[1] * dims[2];
    float* distance = malloc(count * sizeof(float));
    out->values = malloc(count * sizeof(int16_t));
    if (distance == NULL || out->values == NULL) { free(distance); VANILLA_sdfFree(out); return false; }
    for (size_t i = 0; i < count; i++) { distance[i] = out->band; }

    if (threads < 1) { threads = 1; }
    if (threads > 64) { threads = 64; }
    if (threads > dims[2]) { threads = dims[2]; }
    BakeJob jobs[64];
    VANILLA_Thread ids[64];
    bool started[64] = { false };
    for (uint32_t t = 0; t < threads; t++) {
        jobs[t] = (BakeJob){ triangles, triangleCount, primitives, primitiveCount, out, distance,
                             (uint32_t)((uint64_t)dims[2] * t / threads), (uint32_t)((uint64_t)dims[2] * (t + 1) / threads) };
        started[t] = t > 0 && VANILLA_threadCreate(&ids[t], bakeSlab, &jobs[t]);
        if (t > 0 && !started[t]) { bakeSlab(&jobs[t]); }   /* no thread: done here */
    }
    bakeSlab(&jobs[0]);
    for (uint32_t t = 1; t < threads; t++) { if (started[t]) { VANILLA_threadJoin(ids[t]); } }

    const float scale = 32767.0f / out->band;
    for (size_t i = 0; i < count; i++) {
        const float d = clampf(distance[i], -out->band, out->band);
        out->values[i] = (int16_t)lrintf(d * scale);
    }
    free(distance);
    return true;
}

float VANILLA_sdfSample(const VANILLA_Sdf* sdf, const float p[3]) {
    float g[3];
    int32_t i0[3];
    for (int a = 0; a < 3; a++) {
        g[a] = (p[a] - sdf->origin[a]) / sdf->voxel - 0.5f;
        i0[a] = (int32_t)floorf(g[a]);
        if (i0[a] < 0 || i0[a] + 1 >= (int32_t)sdf->dims[a]) { return sdf->band; }
        g[a] -= (float)i0[a];
    }
    float r = 0.0f;
    for (int c = 0; c < 8; c++) {
        const int32_t x = i0[0] + (c & 1), y = i0[1] + ((c >> 1) & 1), z = i0[2] + ((c >> 2) & 1);
        const float w = ((c & 1) ? g[0] : 1.0f - g[0]) * (((c >> 1) & 1) ? g[1] : 1.0f - g[1]) * (((c >> 2) & 1) ? g[2] : 1.0f - g[2]);
        r += w * (float)sdf->values[((size_t)z * sdf->dims[1] + (size_t)y) * sdf->dims[0] + (size_t)x];
    }
    return r / 32767.0f * sdf->band;
}
