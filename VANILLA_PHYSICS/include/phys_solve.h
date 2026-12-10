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

/* Contact solver kernels. The solver core (phys_solve.inc) is written once on "wide floats" and compiled for
   W = 1 (plain C), 4 (SSE2) and 8 (AVX2, own file built with -mavx2 -mno-fma); the module picks one at start by
   what the CPU supports. W contacts of one colour are solved side by side, one per lane. Every lane does the same
   operations in the same order as W = 1 does (no FMA, no approximations, padding lanes / points are zeros that
   are never written back): all three give bit-identical results. */

#ifndef PHYS_SOLVE_H
#define PHYS_SOLVE_H

#include "main.h"
#include "phys_math.h"
#include "phys_contact.h"

#include <stddef.h>

typedef struct { float xx, yy, zz, xy, xz, yz; } Sym3;   /* symmetric 3x3: world inverse inertia */

/* The bodies that move this step (awake dynamic + kinematic); [0] is a still dummy every static body maps to.
   16-byte rows: the wide kernels load / transpose them as they are. */
typedef struct {
    V3 v; float invMass;      /* invMass 0: kinematic / dummy (a contact never writes it) */
    V3 w; uint32_t flags;
    V3 dp; uint32_t dense;    /* position change since the step began */
    Q4 dq;                    /* rotation since the step began (world, applied left of the old one) */
} SolverBody;
_Static_assert(sizeof(SolverBody) == 64, "a solver body is one cache line");

/* One contact, as the scalar prepare makes it (points past count are zeros). */
typedef struct {
    V3 rA, rB;                /* anchors from the centres, world, at the step's start */
    float baseSeparation;     /* separation - dot(rB - rA, n); + dot(anchor B - anchor A, n) = separation now */
    float normalImpulse, tangentImpulse[2], maxNormalImpulse;
    float normalMass, tangentMass[2];
    float relativeVelocity;   /* normal, before solving (restitution) */
} SolverPoint;

typedef struct {
    uint32_t a, b;            /* solver bodies */
    float invMassA, invMassB;
    Sym3 invIA, invIB;        /* zero: static / kinematic */
    V3 normal, tangent1, tangent2;
    float friction, restitution, rolling, rollingMass;
    V3 rollingImpulse;
    uint32_t count;
    SolverPoint p[CONTACT_MAX_POINTS];
} SolverContact;

enum { SOLVE_WARM, SOLVE_SOLVE, SOLVE_RELAX, SOLVE_RESTITUTION };

typedef struct {
    int stage;                /* SOLVE_* */
    float invH;               /* 1 / substep */
    float biasRate, massScale, impulseScale;   /* soft contact */
} SolveParams;

/* Bundles: W contacts each (slot = bundle * W + lane). */
typedef struct {
    uint32_t width;
    size_t   bundleSize;      /* bytes, a multiple of 64 */
    void (*pack)   (void* bundles, uint32_t slot, const SolverContact* c);   /* NULL c: padding */
    void (*unpack) (const void* bundles, uint32_t slot, SolverContact* c);   /* impulses only */
    void (*solve)  (void* bundles, uint32_t begin, uint32_t end, const SolveParams* p, SolverBody* bodies);
} SolveKernel;

extern const SolveKernel solveKernel1;
#if defined(__x86_64__)
extern const SolveKernel solveKernel4;
extern const SolveKernel solveKernel8;
#endif

#endif // PHYS_SOLVE_H
