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

/* The contact solver on wide floats; included by phys_solve_w1.c / _w4.c / _w8.c with PS_W = 1 / 4 / 8.
   Rules that keep every width bit-identical (see phys_solve.h): only + - * / sqrt max compare select, written in
   one order here; a bundle holds contacts of one point count and exactly those points are processed, every lane
   too (padding: dummy body 0, zero masses); a body is written back only when its inverse mass is not zero (dynamic: one lane per body in a
   colour). max(a, b) is a > b ? a : b everywhere (maxps). */

#include "phys_solve.h"

#include <stdbool.h>
#include <string.h>

/* ---------------------------------------------------------------- wide floats */

#if PS_W == 8
#include <immintrin.h>
typedef __m256 F;
typedef __m256 M;
#define F_SET(x)       _mm256_set1_ps(x)
#define F_ADD(a, b)    _mm256_add_ps(a, b)
#define F_SUB(a, b)    _mm256_sub_ps(a, b)
#define F_MUL(a, b)    _mm256_mul_ps(a, b)
#define F_DIV(a, b)    _mm256_div_ps(a, b)
#define F_SQRT(a)      _mm256_sqrt_ps(a)
#define F_MAX(a, b)    _mm256_max_ps(a, b)
#define M_GT(a, b)     _mm256_cmp_ps(a, b, _CMP_GT_OQ)
#define M_LE(a, b)     _mm256_cmp_ps(a, b, _CMP_LE_OQ)
#define M_AND(a, b)    _mm256_and_ps(a, b)
#define F_SEL(m, a, b) _mm256_blendv_ps(b, a, m)   /* m ? a : b */
#define KERNEL_NAME    solveKernel8
#elif PS_W == 4
#include <emmintrin.h>
typedef __m128 F;
typedef __m128 M;
#define F_SET(x)       _mm_set1_ps(x)
#define F_ADD(a, b)    _mm_add_ps(a, b)
#define F_SUB(a, b)    _mm_sub_ps(a, b)
#define F_MUL(a, b)    _mm_mul_ps(a, b)
#define F_DIV(a, b)    _mm_div_ps(a, b)
#define F_SQRT(a)      _mm_sqrt_ps(a)
#define F_MAX(a, b)    _mm_max_ps(a, b)
#define M_GT(a, b)     _mm_cmpgt_ps(a, b)
#define M_LE(a, b)     _mm_cmple_ps(a, b)
#define M_AND(a, b)    _mm_and_ps(a, b)
#define F_SEL(m, a, b) _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b))
#define KERNEL_NAME    solveKernel4
#elif PS_W == 1
typedef float F;
typedef bool  M;
static inline F f1Max(F a, F b) { return a > b ? a : b; }
#define F_SET(x)       ((float)(x))
#define F_ADD(a, b)    ((a) + (b))
#define F_SUB(a, b)    ((a) - (b))
#define F_MUL(a, b)    ((a) * (b))
#define F_DIV(a, b)    ((a) / (b))
#define F_SQRT(a)      sqrtf(a)
#define F_MAX(a, b)    f1Max(a, b)
#define M_GT(a, b)     ((a) > (b))
#define M_LE(a, b)     ((a) <= (b))
#define M_AND(a, b)    ((a) && (b))
#define F_SEL(m, a, b) ((m) ? (a) : (b))
#define KERNEL_NAME    solveKernel1
#else
#error "PS_W must be 1, 4 or 8"
#endif

typedef struct { F x, y, z; } FV3;
typedef struct { F x, y, z, w; } FQ;

static inline FV3 wAdd(FV3 a, FV3 b) { return (FV3){ F_ADD(a.x, b.x), F_ADD(a.y, b.y), F_ADD(a.z, b.z) }; }
static inline FV3 wSub(FV3 a, FV3 b) { return (FV3){ F_SUB(a.x, b.x), F_SUB(a.y, b.y), F_SUB(a.z, b.z) }; }
static inline FV3 wMul(FV3 a, F s)   { return (FV3){ F_MUL(a.x, s), F_MUL(a.y, s), F_MUL(a.z, s) }; }
static inline FV3 wMulAdd(FV3 a, FV3 b, F s) { return (FV3){ F_ADD(a.x, F_MUL(b.x, s)), F_ADD(a.y, F_MUL(b.y, s)), F_ADD(a.z, F_MUL(b.z, s)) }; }
static inline F   wDot(FV3 a, FV3 b) { return F_ADD(F_ADD(F_MUL(a.x, b.x), F_MUL(a.y, b.y)), F_MUL(a.z, b.z)); }
static inline FV3 wCross(FV3 a, FV3 b) {
    return (FV3){ F_SUB(F_MUL(a.y, b.z), F_MUL(a.z, b.y)), F_SUB(F_MUL(a.z, b.x), F_MUL(a.x, b.z)), F_SUB(F_MUL(a.x, b.y), F_MUL(a.y, b.x)) };
}
static inline FV3 wSelect(M m, FV3 a, FV3 b) { return (FV3){ F_SEL(m, a.x, b.x), F_SEL(m, a.y, b.y), F_SEL(m, a.z, b.z) }; }
static inline FV3 wRotate(FQ q, FV3 v) {   /* v + 2w (u x v) + u x (2 u x v) */
    const FV3 u = { q.x, q.y, q.z };
    const FV3 t = wMul(wCross(u, v), F_SET(2.0f));
    return wAdd(wAdd(v, wMul(t, q.w)), wCross(u, t));
}
static inline FV3 wSym3Mul(const F m[6], FV3 v) {   /* xx yy zz xy xz yz */
    return (FV3){ F_ADD(F_ADD(F_MUL(m[0], v.x), F_MUL(m[3], v.y)), F_MUL(m[4], v.z)),
                  F_ADD(F_ADD(F_MUL(m[3], v.x), F_MUL(m[1], v.y)), F_MUL(m[5], v.z)),
                  F_ADD(F_ADD(F_MUL(m[4], v.x), F_MUL(m[5], v.y)), F_MUL(m[2], v.z)) };
}

/* ---------------------------------------------------------------- bundles */

typedef struct {
    FV3 rA, rB;
    F baseSeparation, normalImpulse, tangentImpulse0, tangentImpulse1, maxNormalImpulse;
    F normalMass, tangentMass0, tangentMass1, relativeVelocity;
} WPoint;

typedef struct {
    FV3 normal, tangent1, tangent2;
    F invMassA, invMassB, negInvMassA;
    F invIA[6], invIB[6];
    F friction, restitution, rolling, rollingMass;
    FV3 rollingImpulse;
    WPoint p[CONTACT_MAX_POINTS];
    uint32_t a[PS_W], b[PS_W];
    uint32_t count;           /* points: the same for every lane (the core bundles one count only) */
} Bundle;

#define BUNDLE_SIZE ((sizeof(Bundle) + 63) & ~(size_t)63)

static inline Bundle* bundleAt(void* bundles, uint32_t k) { return (Bundle*)((char*)bundles + (size_t)k * BUNDLE_SIZE); }
static inline float* laneOf(F* f, uint32_t lane) { return (float*)f + lane; }
static inline float laneGet(const F* f, uint32_t lane) { return ((const float*)f)[lane]; }
static inline void setV3(FV3* d, uint32_t l, V3 v) { *laneOf(&d->x, l) = v.x; *laneOf(&d->y, l) = v.y; *laneOf(&d->z, l) = v.z; }

static void pack(void* bundles, uint32_t slot, const SolverContact* c) {
    static const SolverContact none;   /* padding: dummy bodies, all zero */
    static const SolverPoint zeroPoint;
    if (!c) { c = &none; }
    Bundle* B = bundleAt(bundles, slot / PS_W);
    const uint32_t l = slot % PS_W;
    if (c != &none) { B->count = c->count; }   /* lane 0 is always a contact; padding keeps it */
    B->a[l] = c->a;
    B->b[l] = c->b;
    setV3(&B->normal, l, c->normal);
    setV3(&B->tangent1, l, c->tangent1);
    setV3(&B->tangent2, l, c->tangent2);
    *laneOf(&B->invMassA, l) = c->invMassA;
    *laneOf(&B->invMassB, l) = c->invMassB;
    *laneOf(&B->negInvMassA, l) = -c->invMassA;
    const float iA[6] = { c->invIA.xx, c->invIA.yy, c->invIA.zz, c->invIA.xy, c->invIA.xz, c->invIA.yz };
    const float iB[6] = { c->invIB.xx, c->invIB.yy, c->invIB.zz, c->invIB.xy, c->invIB.xz, c->invIB.yz };
    for (int k = 0; k < 6; k++) { *laneOf(&B->invIA[k], l) = iA[k]; *laneOf(&B->invIB[k], l) = iB[k]; }
    *laneOf(&B->friction, l) = c->friction;
    *laneOf(&B->restitution, l) = c->restitution;
    *laneOf(&B->rolling, l) = c->rolling;
    *laneOf(&B->rollingMass, l) = c->rollingMass;
    setV3(&B->rollingImpulse, l, c->rollingImpulse);
    const uint32_t points = c == &none ? CONTACT_MAX_POINTS : c->count;
    for (uint32_t j = 0; j < points; j++) {
        const SolverPoint* p = j < c->count ? &c->p[j] : &zeroPoint;
        WPoint* w = &B->p[j];
        setV3(&w->rA, l, p->rA);
        setV3(&w->rB, l, p->rB);
        *laneOf(&w->baseSeparation, l) = p->baseSeparation;
        *laneOf(&w->normalImpulse, l) = p->normalImpulse;
        *laneOf(&w->tangentImpulse0, l) = p->tangentImpulse[0];
        *laneOf(&w->tangentImpulse1, l) = p->tangentImpulse[1];
        *laneOf(&w->maxNormalImpulse, l) = p->maxNormalImpulse;
        *laneOf(&w->normalMass, l) = p->normalMass;
        *laneOf(&w->tangentMass0, l) = p->tangentMass[0];
        *laneOf(&w->tangentMass1, l) = p->tangentMass[1];
        *laneOf(&w->relativeVelocity, l) = p->relativeVelocity;
    }
}

static void unpack(const void* bundles, uint32_t slot, SolverContact* c) {
    const Bundle* B = bundleAt((void*)bundles, slot / PS_W);
    const uint32_t l = slot % PS_W;
    for (uint32_t j = 0; j < B->count; j++) {
        c->p[j].normalImpulse = laneGet(&B->p[j].normalImpulse, l);
        c->p[j].tangentImpulse[0] = laneGet(&B->p[j].tangentImpulse0, l);
        c->p[j].tangentImpulse[1] = laneGet(&B->p[j].tangentImpulse1, l);
    }
    c->rollingImpulse = v3(laneGet(&B->rollingImpulse.x, l), laneGet(&B->rollingImpulse.y, l), laneGet(&B->rollingImpulse.z, l));
}

/* ---------------------------------------------------------------- body rows: gather / scatter
   A 16-byte row of W bodies (v + invMass, w + flags, dp + dense, dq) -> 4 wide floats (x, y, z, 4th), and back.
   The 4th of a row is carried along untouched (shuffles keep bits) and written back as it was. */

#define ROW_V  0
#define ROW_W  16
#define ROW_DP 32
#define ROW_DQ 48

static inline const float* rowOf(const SolverBody* bodies, uint32_t i, size_t row) { return (const float*)((const char*)&bodies[i] + row); }

#if PS_W == 8
static inline void transpose8(__m256* r0, __m256* r1, __m256* r2, __m256* r3) {   /* 4x4 in each 128-bit half */
    const __m256 t0 = _mm256_shuffle_ps(*r0, *r1, 0x44), t2 = _mm256_shuffle_ps(*r0, *r1, 0xEE);
    const __m256 t1 = _mm256_shuffle_ps(*r2, *r3, 0x44), t3 = _mm256_shuffle_ps(*r2, *r3, 0xEE);
    *r0 = _mm256_shuffle_ps(t0, t1, 0x88);
    *r1 = _mm256_shuffle_ps(t0, t1, 0xDD);
    *r2 = _mm256_shuffle_ps(t2, t3, 0x88);
    *r3 = _mm256_shuffle_ps(t2, t3, 0xDD);
}
static inline __m256 rows2(const SolverBody* bodies, const uint32_t* idx, uint32_t l, size_t row) {   /* lane l | lane l + 4 */
    return _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_load_ps(rowOf(bodies, idx[l], row))), _mm_load_ps(rowOf(bodies, idx[l + 4], row)), 1);
}
static inline void gatherRow(const SolverBody* bodies, const uint32_t* idx, size_t row, F* x, F* y, F* z, F* w) {
    __m256 r0 = rows2(bodies, idx, 0, row), r1 = rows2(bodies, idx, 1, row), r2 = rows2(bodies, idx, 2, row), r3 = rows2(bodies, idx, 3, row);
    transpose8(&r0, &r1, &r2, &r3);
    *x = r0; *y = r1; *z = r2; *w = r3;
}
static inline void scatterRow(SolverBody* bodies, const uint32_t* idx, size_t row, F x, F y, F z, F w, const F* invMass) {
    transpose8(&x, &y, &z, &w);
    const __m256 r[4] = { x, y, z, w };
    for (uint32_t l = 0; l < 4; l++) {
        if (laneGet(invMass, l) > 0.0f)     { _mm_store_ps((float*)rowOf(bodies, idx[l], row), _mm256_castps256_ps128(r[l])); }
        if (laneGet(invMass, l + 4) > 0.0f) { _mm_store_ps((float*)rowOf(bodies, idx[l + 4], row), _mm256_extractf128_ps(r[l], 1)); }
    }
}
#elif PS_W == 4
static inline void gatherRow(const SolverBody* bodies, const uint32_t* idx, size_t row, F* x, F* y, F* z, F* w) {
    __m128 r0 = _mm_load_ps(rowOf(bodies, idx[0], row)), r1 = _mm_load_ps(rowOf(bodies, idx[1], row));
    __m128 r2 = _mm_load_ps(rowOf(bodies, idx[2], row)), r3 = _mm_load_ps(rowOf(bodies, idx[3], row));
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    *x = r0; *y = r1; *z = r2; *w = r3;
}
static inline void scatterRow(SolverBody* bodies, const uint32_t* idx, size_t row, F x, F y, F z, F w, const F* invMass) {
    _MM_TRANSPOSE4_PS(x, y, z, w);
    const __m128 r[4] = { x, y, z, w };
    for (uint32_t l = 0; l < 4; l++) {
        if (laneGet(invMass, l) > 0.0f) { _mm_store_ps((float*)rowOf(bodies, idx[l], row), r[l]); }
    }
}
#else
static inline void gatherRow(const SolverBody* bodies, const uint32_t* idx, size_t row, F* x, F* y, F* z, F* w) {
    const float* r = rowOf(bodies, idx[0], row);
    *x = r[0]; *y = r[1]; *z = r[2]; *w = r[3];
}
static inline void scatterRow(SolverBody* bodies, const uint32_t* idx, size_t row, F x, F y, F z, F w, const F* invMass) {
    if (*invMass > 0.0f) {
        float* r = (float*)rowOf(bodies, idx[0], row);
        r[0] = x; r[1] = y; r[2] = z; r[3] = w;
    }
}
#endif

/* ---------------------------------------------------------------- solving */

typedef struct { FV3 vA, wA, vB, wB; F vA4, wA4, vB4, wB4; } WVel;   /* 4th: invMass / flags, carried */

static inline void loadVel(const Bundle* B, const SolverBody* bodies, WVel* s) {
    gatherRow(bodies, B->a, ROW_V, &s->vA.x, &s->vA.y, &s->vA.z, &s->vA4);
    gatherRow(bodies, B->a, ROW_W, &s->wA.x, &s->wA.y, &s->wA.z, &s->wA4);
    gatherRow(bodies, B->b, ROW_V, &s->vB.x, &s->vB.y, &s->vB.z, &s->vB4);
    gatherRow(bodies, B->b, ROW_W, &s->wB.x, &s->wB.y, &s->wB.z, &s->wB4);
}

static inline void storeVel(const Bundle* B, SolverBody* bodies, const WVel* s) {
    scatterRow(bodies, B->a, ROW_V, s->vA.x, s->vA.y, s->vA.z, s->vA4, &B->invMassA);
    scatterRow(bodies, B->a, ROW_W, s->wA.x, s->wA.y, s->wA.z, s->wA4, &B->invMassA);
    scatterRow(bodies, B->b, ROW_V, s->vB.x, s->vB.y, s->vB.z, s->vB4, &B->invMassB);
    scatterRow(bodies, B->b, ROW_W, s->wB.x, s->wB.y, s->wB.z, s->wB4, &B->invMassB);
}

static inline void applyPair(const Bundle* B, WVel* s, const WPoint* p, FV3 P) {
    s->vA = wMulAdd(s->vA, P, B->negInvMassA);
    s->wA = wSub(s->wA, wSym3Mul(B->invIA, wCross(p->rA, P)));
    s->vB = wMulAdd(s->vB, P, B->invMassB);
    s->wB = wAdd(s->wB, wSym3Mul(B->invIB, wCross(p->rB, P)));
}

static inline void applyAngular(const Bundle* B, WVel* s, FV3 L) {
    s->wA = wSub(s->wA, wSym3Mul(B->invIA, L));
    s->wB = wAdd(s->wB, wSym3Mul(B->invIB, L));
}

static inline FV3 relVel(const WVel* s, const WPoint* p) {
    return wSub(wAdd(s->vB, wCross(s->wB, p->rB)), wAdd(s->vA, wCross(s->wA, p->rA)));
}

static void warmStart(Bundle* B, WVel* s) {
    for (uint32_t j = 0; j < B->count; j++) {
        const WPoint* p = &B->p[j];
        const FV3 P = wAdd(wMul(B->normal, p->normalImpulse), wAdd(wMul(B->tangent1, p->tangentImpulse0), wMul(B->tangent2, p->tangentImpulse1)));
        applyPair(B, s, p, P);
    }
    applyAngular(B, s, B->rollingImpulse);
}

static void solveContacts(Bundle* B, WVel* s, const SolverBody* bodies, const SolveParams* sp, bool useBias) {
    FV3 dpA, dpB;
    FQ qA, qB;
    F unused;
    gatherRow(bodies, B->a, ROW_DP, &dpA.x, &dpA.y, &dpA.z, &unused);
    gatherRow(bodies, B->b, ROW_DP, &dpB.x, &dpB.y, &dpB.z, &unused);
    gatherRow(bodies, B->a, ROW_DQ, &qA.x, &qA.y, &qA.z, &qA.w);
    gatherRow(bodies, B->b, ROW_DQ, &qB.x, &qB.y, &qB.z, &qB.w);
    const FV3 dp = wSub(dpB, dpA);
    const F zero = F_SET(0.0f), one = F_SET(1.0f), invH = F_SET(sp->invH);
    const F biasRate = F_SET(sp->biasRate), softMass = F_SET(sp->massScale), softImpulse = F_SET(sp->impulseScale);
    const F pushOut = F_SET(-VANILLA_PHYSICS_PUSHOUT_MAX);

    for (uint32_t j = 0; j < B->count; j++) {
        WPoint* p = &B->p[j];
        /* separation now: how far the two anchors moved apart along the normal since the narrow phase */
        const FV3 d = wAdd(dp, wSub(wRotate(qB, p->rB), wRotate(qA, p->rA)));
        const F sep = F_ADD(wDot(d, B->normal), p->baseSeparation);
        const M ahead = M_GT(sep, zero);   /* speculative: may close the gap, no more */
        F bias, massScale, impulseScale;
        if (useBias) {
            bias = F_SEL(ahead, F_MUL(sep, invH), F_MAX(F_MUL(biasRate, sep), pushOut));
            massScale = F_SEL(ahead, one, softMass);
            impulseScale = F_SEL(ahead, zero, softImpulse);
        } else {
            bias = F_SEL(ahead, F_MUL(sep, invH), zero);
            massScale = one;
            impulseScale = zero;
        }
        const F vn = wDot(relVel(s, p), B->normal);
        F impulse = F_SUB(F_MUL(F_MUL(F_SUB(zero, p->normalMass), massScale), F_ADD(vn, bias)), F_MUL(impulseScale, p->normalImpulse));
        const F total = F_MAX(F_ADD(p->normalImpulse, impulse), zero);
        impulse = F_SUB(total, p->normalImpulse);
        p->normalImpulse = total;
        p->maxNormalImpulse = F_MAX(impulse, p->maxNormalImpulse);
        applyPair(B, s, p, wMul(B->normal, impulse));
    }
    for (uint32_t j = 0; j < B->count; j++) {   /* friction: inside a circle of friction * normal impulse */
        WPoint* p = &B->p[j];
        const FV3 dv = relVel(s, p);
        const F limit = F_MUL(B->friction, p->normalImpulse);
        const F old0 = p->tangentImpulse0, old1 = p->tangentImpulse1;
        F t0 = F_SUB(old0, F_MUL(p->tangentMass0, wDot(dv, B->tangent1)));
        F t1 = F_SUB(old1, F_MUL(p->tangentMass1, wDot(dv, B->tangent2)));
        const F len2 = F_ADD(F_MUL(t0, t0), F_MUL(t1, t1));
        const M over = M_GT(len2, F_MUL(limit, limit));
        const F scale = F_DIV(limit, F_SQRT(len2));   /* used only where over (len2 > 0 there) */
        t0 = F_SEL(over, F_MUL(t0, scale), t0);
        t1 = F_SEL(over, F_MUL(t1, scale), t1);
        p->tangentImpulse0 = t0;
        p->tangentImpulse1 = t1;
        applyPair(B, s, p, wAdd(wMul(B->tangent1, F_SUB(t0, old0)), wMul(B->tangent2, F_SUB(t1, old1))));
    }
    {   /* rolling resistance: opposes the relative spin, up to rolling * normal impulse (rolling 0: limit 0) */
        F total = zero;
        for (uint32_t j = 0; j < B->count; j++) { total = F_ADD(total, B->p[j].normalImpulse); }
        const F limit = F_MUL(B->rolling, total);
        const FV3 oldR = B->rollingImpulse;
        FV3 r = wMulAdd(oldR, wSub(s->wB, s->wA), F_SUB(zero, B->rollingMass));
        const F len2 = wDot(r, r);
        const M over = M_GT(len2, F_MUL(limit, limit));
        r = wSelect(over, wMul(r, F_DIV(limit, F_SQRT(len2))), r);
        B->rollingImpulse = r;
        applyAngular(B, s, wSub(r, oldR));
    }
}

static void restitution(Bundle* B, WVel* s) {
    const F zero = F_SET(0.0f), slow = F_SET(-VANILLA_PHYSICS_RESTITUTION_SPEED);
    const M bouncy = M_GT(B->restitution, zero);
    for (uint32_t j = 0; j < B->count; j++) {
        WPoint* p = &B->p[j];
        const M apply = M_AND(bouncy, M_AND(M_LE(p->relativeVelocity, slow), M_GT(p->maxNormalImpulse, zero)));
        const F vn = wDot(relVel(s, p), B->normal);
        F impulse = F_MUL(F_SUB(zero, p->normalMass), F_ADD(vn, F_MUL(B->restitution, p->relativeVelocity)));
        const F total = F_MAX(F_ADD(p->normalImpulse, impulse), zero);
        impulse = F_SEL(apply, F_SUB(total, p->normalImpulse), zero);
        p->normalImpulse = F_SEL(apply, total, p->normalImpulse);
        applyPair(B, s, p, wMul(B->normal, impulse));
    }
}

static void solve(void* bundles, uint32_t begin, uint32_t end, const SolveParams* sp, SolverBody* bodies) {
    for (uint32_t k = begin; k < end; k++) {
        Bundle* B = bundleAt(bundles, k);
        WVel s;
        loadVel(B, bodies, &s);
        switch (sp->stage) {
            case SOLVE_WARM:  warmStart(B, &s); break;
            case SOLVE_SOLVE: solveContacts(B, &s, bodies, sp, true); break;
            case SOLVE_RELAX: solveContacts(B, &s, bodies, sp, false); break;
            default:          restitution(B, &s); break;
        }
        storeVel(B, bodies, &s);
    }
}

const SolveKernel KERNEL_NAME = { PS_W, BUNDLE_SIZE, pack, unpack, solve };
