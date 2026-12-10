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

#ifndef PHYS_MATH_H
#define PHYS_MATH_H

#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/*
 * Float math. Determinism comes from the build (-ffp-contract=off, no fast-math): every operation below is
 * plain IEEE float, so the same inputs in the same order give the same bits on every x86-64 machine.
 */

typedef struct { float x, y, z; } V3;
typedef struct { float x, y, z, w; } Q4;     /* unit quaternion */
typedef struct { V3 min, max; } Box3;

static inline V3 v3(float x, float y, float z) { return (V3){ x, y, z }; }
static inline V3 v3Add(V3 a, V3 b) { return (V3){ a.x + b.x, a.y + b.y, a.z + b.z }; }
static inline V3 v3Sub(V3 a, V3 b) { return (V3){ a.x - b.x, a.y - b.y, a.z - b.z }; }
static inline V3 v3Mul(V3 a, float s) { return (V3){ a.x * s, a.y * s, a.z * s }; }
static inline V3 v3Neg(V3 a) { return (V3){ -a.x, -a.y, -a.z }; }
static inline V3 v3MulAdd(V3 a, V3 b, float s) { return (V3){ a.x + b.x * s, a.y + b.y * s, a.z + b.z * s }; }
static inline float v3Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline V3 v3Cross(V3 a, V3 b) { return (V3){ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static inline float v3Len2(V3 a) { return v3Dot(a, a); }
static inline float v3Len(V3 a) { return sqrtf(v3Dot(a, a)); }
static inline V3 v3Abs(V3 a) { return (V3){ fabsf(a.x), fabsf(a.y), fabsf(a.z) }; }
/* minF / maxF: one instruction (minss / maxss). fminf / fmaxf are libm calls without fast-math (their NaN rules);
   use these where no NaN can come in (bounds, solver), keep fminf / fmaxf where a NaN must be dropped (ray slabs). */
static inline float minF(float a, float b) { return b < a ? b : a; }
static inline float maxF(float a, float b) { return b > a ? b : a; }
static inline V3 v3Min(V3 a, V3 b) { return (V3){ minF(a.x, b.x), minF(a.y, b.y), minF(a.z, b.z) }; }
static inline V3 v3Max(V3 a, V3 b) { return (V3){ maxF(a.x, b.x), maxF(a.y, b.y), maxF(a.z, b.z) }; }
static inline V3 v3Lerp(V3 a, V3 b, float t) { return (V3){ a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t }; }
static inline V3 v3Normalize(V3 a) {
    const float l = v3Len(a);
    return l > 1e-30f ? v3Mul(a, 1.0f / l) : v3(0.0f, 0.0f, 0.0f);
}
static inline V3 v3FromArray(const float a[3]) { return (V3){ a[0], a[1], a[2] }; }
static inline void v3ToArray(V3 v, float a[3]) { a[0] = v.x; a[1] = v.y; a[2] = v.z; }

static inline Q4 q4Identity(void) { return (Q4){ 0.0f, 0.0f, 0.0f, 1.0f }; }
static inline Q4 q4Mul(Q4 a, Q4 b) {   /* a * b: b first, then a */
    return (Q4){
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}
static inline Q4 q4Conj(Q4 q) { return (Q4){ -q.x, -q.y, -q.z, q.w }; }
static inline Q4 q4Normalize(Q4 q) {
    const float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (l < 1e-30f) { return q4Identity(); }
    const float i = 1.0f / l;
    return (Q4){ q.x * i, q.y * i, q.z * i, q.w * i };
}
static inline V3 q4Rotate(Q4 q, V3 v) {
    const V3 u = { q.x, q.y, q.z };
    const V3 t = v3Mul(v3Cross(u, v), 2.0f);
    return v3Add(v3Add(v, v3Mul(t, q.w)), v3Cross(u, t));
}
static inline V3 q4RotateInv(Q4 q, V3 v) { return q4Rotate(q4Conj(q), v); }

/* Shortest-path normalized lerp (interpolation between two steps: tiny angles, nlerp is enough). */
static inline Q4 q4Nlerp(Q4 a, Q4 b, float t) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f) { b = (Q4){ -b.x, -b.y, -b.z, -b.w }; }
    return q4Normalize((Q4){ a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t });
}

/* q += 0.5 * (w, 0) * q * dt, world angular velocity. */
static inline Q4 q4Integrate(Q4 q, V3 w, float dt) {
    const Q4 dq = q4Mul((Q4){ w.x, w.y, w.z, 0.0f }, q);
    const float h = 0.5f * dt;
    return q4Normalize((Q4){ q.x + dq.x * h, q.y + dq.y * h, q.z + dq.z * h, q.w + dq.w * h });
}

/* Own sin / cos / asin / atan2: range reduction + minimax polynomials, only + - * / sqrt rint and sign bits:
   bit-identical on every IEEE machine (libm results differ between versions / platforms). No branches on the
   value (random angles would mispredict): both sides are computed, then selected. Error ~1e-7 rad. */
#define P_PI     3.14159265358979f
#define P_PI_2   1.57079632679490f

static inline uint32_t floatBits(float f) { uint32_t u; memcpy(&u, &f, sizeof(u)); return u; }
static inline float bitsFloat(uint32_t u) { float f; memcpy(&f, &u, sizeof(f)); return f; }
static inline float selectF(uint32_t mask, float a, float b) { return bitsFloat((floatBits(a) & mask) | (floatBits(b) & ~mask)); }   /* mask ~0: a */

static inline void sinCosF(float x, float* outSin, float* outCos) {
    if (!(fabsf(x) < 8192.0f)) { x = isfinite(x) ? fmodf(x, 6.28318530717959f) : 0.0f; }   /* rare; fmod is exact */
    const float k = rintf(x * 0.63661977236758f);   /* nearest multiple of pi / 2 */
    /* x - k * pi / 2 in three parts (the first two products are exact) */
    const float y = ((x - k * 1.5703125f) - k * 4.837512969970703125e-4f) - k * 7.54978995489188216e-8f;
    const float z = y * y;
    const float s = ((-1.9515295891e-4f * z + 8.3321608736e-3f) * z - 1.6666654611e-1f) * z * y + y;
    const float c = (((2.443315711809948e-5f * z - 1.388731625493765e-3f) * z + 4.166664568298827e-2f) * z * z) - 0.5f * z + 1.0f;
    const uint32_t q = (uint32_t)(int32_t)k;
    const uint32_t odd = 0u - (q & 1u);   /* quadrants 1, 3: sin and cos swap */
    *outSin = bitsFloat(floatBits(selectF(odd, c, s)) ^ ((q & 2u) << 30));
    *outCos = bitsFloat(floatBits(selectF(odd, s, c)) ^ (((q + 1u) & 2u) << 30));
}
static inline float cosF(float x) { float s, c; sinCosF(x, &s, &c); return c; }

static inline float atan2F(float y, float x) {
    const float ax = fabsf(x), ay = fabsf(y);
    const float hi = maxF(ax, ay), lo = minF(ax, ay);
    const float t = lo / (hi > 0.0f ? hi : 1.0f);   /* [0, 1] */
    const float z = t * t;
    const float p = (((((-4.355402998e-3f * z + 2.304012589e-2f) * z - 5.777357555e-2f) * z + 9.794233556e-2f) * z
                    - 1.397658176e-1f) * z + 1.996270392e-1f) * z - 3.333165903e-1f;
    float r = t * z * p + t;
    r = ay > ax ? P_PI_2 - r : r;
    r = x < 0.0f ? P_PI - r : r;
    return copysignf(r, y);
}

static inline float asinF(float x) {   /* x in [-1, 1] */
    const float a = fabsf(x);
    const bool big = a > 0.5f;
    const float z = big ? 0.5f * (1.0f - a) : a * a;
    const float s = big ? sqrtf(z) : a;
    const float p = ((((4.2163199048e-2f * z + 2.4181311049e-2f) * z + 4.5470025998e-2f) * z + 7.4953002686e-2f) * z + 1.6666752422e-1f) * z * s + s;
    return copysignf(big ? P_PI_2 - 2.0f * p : p, x);
}

/* Euler (radians, R = Rx * Ry * Rz) <-> quaternion. */
static inline Q4 q4FromEuler(const float r[3]) {
    const float hx = 0.5f * r[0], hy = 0.5f * r[1], hz = 0.5f * r[2];
    float sx, cx, sy, cy, sz, cz;
    sinCosF(hx, &sx, &cx);
    sinCosF(hy, &sy, &cy);
    sinCosF(hz, &sz, &cz);
    const Q4 qx = { sx, 0.0f, 0.0f, cx };
    const Q4 qy = { 0.0f, sy, 0.0f, cy };
    const Q4 qz = { 0.0f, 0.0f, sz, cz };
    return q4Normalize(q4Mul(q4Mul(qx, qy), qz));
}

static inline void q4ToEuler(Q4 q, float r[3]) {
    /* rotation matrix entries used by the decomposition (row, column) */
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    const float m00 = 1.0f - 2.0f * (yy + zz);
    const float m01 = 2.0f * (xy - wz);
    const float m02 = 2.0f * (xz + wy);
    const float m11 = 1.0f - 2.0f * (xx + zz);
    const float m21 = 2.0f * (yz + wx);
    const float m12 = 2.0f * (yz - wx);
    const float m22 = 1.0f - 2.0f * (xx + yy);

    float sy = m02;
    if (sy > 1.0f) { sy = 1.0f; }
    if (sy < -1.0f) { sy = -1.0f; }
    r[1] = asinF(sy);
    if (fabsf(sy) < 0.9999f) {
        r[0] = atan2F(-m12, m22);
        r[2] = atan2F(-m01, m00);
    } else {
        r[2] = 0.0f;
        r[0] = atan2F(m21, m11);   /* gimbal lock (cos y = 0): z folded into x */
    }
}

static inline Box3 box3Union(Box3 a, Box3 b) { return (Box3){ v3Min(a.min, b.min), v3Max(a.max, b.max) }; }
static inline int box3Overlap(Box3 a, Box3 b) {
    return a.min.x <= b.max.x && a.max.x >= b.min.x && a.min.y <= b.max.y && a.max.y >= b.min.y &&
           a.min.z <= b.max.z && a.max.z >= b.min.z;
}

#endif // PHYS_MATH_H
