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

/* Joints: the solver part (included by vanilla_physics.c before updateSleep). Box2D v3 soft step: every substep
   warm start / solve (soft: pulls position errors back as a damped spring) / relax (no position pull), before the
   contacts, one joint after the other in slot order (scalar, main thread: the same result for any thread count
   and kernel width). Bodies move by the solver bodies' dp / dq since the step began; anchors are rotated by dq.
   Accumulated impulses are per substep (force = impulse / substep), world vectors, kept across steps (warm start). */

#define JOINT_DAMPING 2.0f   /* the joints' soft pull: twice the contact stiffness, this damping ratio (Box2D) */

typedef struct {
    uint32_t type, flags;
    BodyID a, b;                  /* b.slot NO_JOINT_BODY: the world */
    V3 localA, localB;            /* anchors: in A's / B's body frame (the world: world space) */
    V3 axisA, axisB;              /* HINGE axis, in A's / B's frame */
    Q4 rel;                       /* B's rest rotation in A's frame: qB = qA * rel */
    float lower, upper;           /* HINGE: of B relative to A (the API's A-relative-to-B values negated) */
    float motorSpeed, maxMotorTorque;
    float length, hertz, damping;
    float breakForce, breakTorque;
    uint64_t user;
    uint32_t nextA, nextB;        /* the next joint of A's / B's list (by slot); free joints: nextA = next free */
    uint16_t gen;
    bool alive;
    V3 linImpulse, angImpulse;    /* point / angle locks */
    float axialImpulse;           /* HINGE motor; DISTANCE rod or spring */
    float lowerImpulse, upperImpulse;
    float lastForce, lastTorque;  /* the last step's, for getJointState */
} Joint;

/* one joint in this step: its bodies' solver rows and the step-start geometry */
typedef struct {
    uint32_t j;
    uint32_t sa, sb;              /* solver bodies, 0 = the still dummy (static / world) */
    bool dynA, dynB;              /* written to (dynamic) */
    float mA, mB;
    Sym3 iA, iB;
    V3 rA0, rB0;                  /* anchors from the centres, world, step start */
    V3 dc;                        /* centre B - centre A, step start */
    Q4 qA0, qB0;
} JointRun;

typedef struct { float biasRate, massScale, impulseScale; } Soft;

static Joint*    joints;
static uint32_t  jointHigh, jointCapacity, jointLive, jointFreeHead = NO_JOINT;
static JointRun* jointRuns;
static uint32_t  jointRunCount, jointRunCapacity;
static Soft      jointSoft;
static float     jointH, jointInvH;

static VANILLA_PHYSICS_JointEvent* jointEvents;
static VANILLA_PHYSICS_JointEvent* jointEventsOut;
static uint32_t jointEventCount, jointEventCapacity, jointEventOutCapacity;

static inline float clampF(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static Soft makeSoft(float hertz, float zeta, float h) {
    if (hertz <= 0.0f) { return (Soft){ 0.0f, 1.0f, 0.0f }; }
    const float omega = 2.0f * 3.14159265f * hertz;
    const float a1 = 2.0f * zeta + h * omega, a2 = h * omega * a1, a3 = 1.0f / (1.0f + a2);
    return (Soft){ omega / a1, a2 * a3, a3 };
}

/* ---------------------------------------------------------------- small linear algebra */

static inline Sym3 sym3Add(Sym3 a, Sym3 b) { return (Sym3){ a.xx + b.xx, a.yy + b.yy, a.zz + b.zz, a.xy + b.xy, a.xz + b.xz, a.yz + b.yz }; }

/* S I S^T with S v = r x v: what an impulse at offset r turns into at that point */
static Sym3 skewSandwich(const Sym3* I, V3 r) {
    const float m[3][3] = { { I->xx, I->xy, I->xz }, { I->xy, I->yy, I->yz }, { I->xz, I->yz, I->zz } };
    const float s[3][3] = { { 0.0f, -r.z, r.y }, { r.z, 0.0f, -r.x }, { -r.y, r.x, 0.0f } };
    float sm[3][3];
    for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) { sm[i][j] = s[i][0] * m[0][j] + s[i][1] * m[1][j] + s[i][2] * m[2][j]; } }
    float k[3][3];
    for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) { k[i][j] = sm[i][0] * s[j][0] + sm[i][1] * s[j][1] + sm[i][2] * s[j][2]; } }
    return (Sym3){ k[0][0], k[1][1], k[2][2], k[0][1], k[0][2], k[1][2] };
}

/* K x = b; a singular K (e.g. both bodies' rotation frozen on an axis): per axis, what can move */
static V3 sym3Solve(Sym3 k, V3 b) {
    const float c00 = k.yy * k.zz - k.yz * k.yz, c01 = k.xz * k.yz - k.xy * k.zz, c02 = k.xy * k.yz - k.xz * k.yy;
    const float det = k.xx * c00 + k.xy * c01 + k.xz * c02;
    const float scale = maxF(k.xx, maxF(k.yy, k.zz));
    if (!(fabsf(det) > 1e-7f * scale * scale * scale)) {
        return v3(k.xx > 0.0f ? b.x / k.xx : 0.0f, k.yy > 0.0f ? b.y / k.yy : 0.0f, k.zz > 0.0f ? b.z / k.zz : 0.0f);
    }
    const float c11 = k.xx * k.zz - k.xz * k.xz, c12 = k.xy * k.xz - k.xx * k.yz, c22 = k.xx * k.yy - k.xy * k.xy;
    const float inv = 1.0f / det;
    return v3((c00 * b.x + c01 * b.y + c02 * b.z) * inv, (c01 * b.x + c11 * b.y + c12 * b.z) * inv, (c02 * b.x + c12 * b.y + c22 * b.z) * inv);
}

static void jointBasis(V3 n, V3* t1, V3* t2) {
    *t1 = fabsf(n.x) >= 0.57735f ? v3Normalize(v3(n.y, -n.x, 0.0f)) : v3Normalize(v3(0.0f, n.z, -n.y));
    *t2 = v3Cross(n, *t1);
}

/* ---------------------------------------------------------------- bookkeeping */

static inline bool jointWorldB(const Joint* J) { return J->b.slot == NO_JOINT_BODY; }

/* the next joint in `slot`'s list after j */
static inline uint32_t jointNext(const Joint* J, uint32_t slot) { return J->a.slot == slot ? J->nextA : J->nextB; }

static void jointUnlink(uint32_t slot, uint32_t j) {
    uint32_t* link = &sJointHead[slot];
    while (*link != NO_JOINT) {
        Joint* J = &joints[*link];
        if (*link == j) { *link = jointNext(J, slot); return; }
        link = J->a.slot == slot ? &J->nextA : &J->nextB;
    }
}

static void jointFree(uint32_t j) {
    Joint* J = &joints[j];
    jointUnlink(J->a.slot, j);
    if (!jointWorldB(J)) { jointUnlink(J->b.slot, j); }
    J->alive = false;
    J->gen = (uint16_t)(J->gen + 1);
    if (J->gen == 0) { J->gen = 1; }
    J->nextA = jointFreeHead;
    jointFreeHead = j;
    jointLive--;
}

/* a body goes away: its joints too (no event) */
static void jointsRemoveBody(uint32_t slot) {
    while (sJointHead[slot] != NO_JOINT) { jointFree(sJointHead[slot]); }
}

static void jointsReset(void) {
    for (uint32_t j = 0; j < jointHigh; j++) {
        Joint* J = &joints[j];
        if (!J->alive) { continue; }
        J->alive = false;
        J->gen = (uint16_t)(J->gen + 1);
        if (J->gen == 0) { J->gen = 1; }
        J->nextA = jointFreeHead;
        jointFreeHead = j;
    }
    jointLive = 0;
    jointEventCount = 0;
}

/* pairWanted: a joint between them (without JOINT_COLLIDE) keeps them apart from the contact search */
static bool jointBlocksPair(uint32_t slotA, uint32_t slotB) {
    for (uint32_t j = sJointHead[slotA]; j != NO_JOINT; ) {
        const Joint* J = &joints[j];
        if (!(J->flags & VANILLA_PHYSICS_JOINT_COLLIDE) && !jointWorldB(J) && (J->a.slot == slotB || J->b.slot == slotB)) { return true; }
        j = jointNext(J, slotA);
    }
    return false;
}

/* awake: dynamic and not asleep, or kinematic and moving */
static bool jointEndMoves(BodyID id) {
    if (id.slot == NO_JOINT_BODY) { return false; }
    const uint32_t i = slotDense[id.slot];
    if (dType[i] == VANILLA_PHYSICS_BODY_DYNAMIC) { return !dSleeping[i]; }
    return dType[i] == VANILLA_PHYSICS_BODY_KINEMATIC && (v3Len2(dLinVel[i]) > 0.0f || v3Len2(dAngVel[i]) > 0.0f);
}

/* step start: a moving body wakes the sleeping one it is joined to */
static void jointsWake(void) {
    if (jointLive == 0 || sleepingCount == 0) { return; }
    for (uint32_t j = 0; j < jointHigh; j++) {
        const Joint* J = &joints[j];
        if (!J->alive || jointWorldB(J)) { continue; }
        const uint32_t ia = slotDense[J->a.slot], ib = slotDense[J->b.slot];
        if (dSleeping[ib] && jointEndMoves(J->a)) { wakeBody(ib); }
        else if (dSleeping[ia] && jointEndMoves(J->b)) { wakeBody(ia); }
    }
}

/* updateSleep: joined awake dynamic bodies are one island; joined to a moving kinematic one: awake */
static void jointsUnion(void) {
    for (uint32_t j = 0; j < jointHigh; j++) {
        const Joint* J = &joints[j];
        if (!J->alive || jointWorldB(J)) { continue; }
        const uint32_t a = slotDense[J->a.slot], b = slotDense[J->b.slot];
        const bool dynA = dType[a] == VANILLA_PHYSICS_BODY_DYNAMIC && solverOf[a] != 0;
        const bool dynB = dType[b] == VANILLA_PHYSICS_BODY_DYNAMIC && solverOf[b] != 0;
        if (dynA && dynB) {
            const uint32_t ra = ufFind(a), rb = ufFind(b);
            if (ra != rb) { if (ra < rb) { ufParent[rb] = ra; } else { ufParent[ra] = rb; } }
        } else if (dynA && jointEndMoves(J->b)) { dSleepTime[a] = 0.0f; }
        else if (dynB && jointEndMoves(J->a)) { dSleepTime[b] = 0.0f; }
    }
}

/* ---------------------------------------------------------------- per step */

static void jointEnd(BodyID id, V3 local, uint32_t* s, bool* dyn, float* m, Sym3* I, V3* centre, Q4* q, V3* r) {
    if (id.slot == NO_JOINT_BODY) {
        *s = 0; *dyn = false; *m = 0.0f; *I = (Sym3){ 0 };
        *centre = v3(0.0f, 0.0f, 0.0f); *q = q4Identity(); *r = local;
        return;
    }
    const uint32_t i = slotDense[id.slot];
    *s = solverOf[i];
    *dyn = dType[i] == VANILLA_PHYSICS_BODY_DYNAMIC && *s != 0;
    *m = *dyn ? dInvMass[i] : 0.0f;
    *I = *dyn ? dInvIW[i] : (Sym3){ 0 };
    *centre = dPos[i];
    *q = dRot[i];
    *r = q4Rotate(dRot[i], local);
}

/* after buildSolverBodies: the joints with a moving dynamic body */
static void jointsPrepare(float h, float contactHertz) {
    jointRunCount = 0;
    jointH = h;
    jointInvH = 1.0f / h;
    jointSoft = makeSoft(2.0f * contactHertz, JOINT_DAMPING, h);
    if (jointLive == 0) { return; }
    if (!growBytes((void**)&jointRuns, &jointRunCapacity, jointLive, sizeof(JointRun))) { return; }
    for (uint32_t j = 0; j < jointHigh; j++) {
        Joint* J = &joints[j];
        if (!J->alive) { continue; }
        JointRun* r = &jointRuns[jointRunCount];
        V3 cA, cB;
        jointEnd(J->a, J->localA, &r->sa, &r->dynA, &r->mA, &r->iA, &cA, &r->qA0, &r->rA0);
        jointEnd(J->b, J->localB, &r->sb, &r->dynB, &r->mB, &r->iB, &cB, &r->qB0, &r->rB0);
        if (!r->dynA && !r->dynB) { continue; }   /* asleep: it still holds what it held (lastForce) */
        r->j = j;
        r->dc = v3Sub(cB, cA);
        if (J->type == VANILLA_PHYSICS_JOINT_HINGE) {   /* the angle locks act across the axis only */
            const V3 a = q4Rotate(r->qA0, J->axisA);
            J->angImpulse = v3MulAdd(J->angImpulse, a, -v3Dot(a, J->angImpulse));
        }
        if (!(J->flags & VANILLA_PHYSICS_JOINT_MOTOR) && J->type == VANILLA_PHYSICS_JOINT_HINGE) { J->axialImpulse = 0.0f; }
        if (!(J->flags & VANILLA_PHYSICS_JOINT_LIMIT)) { J->lowerImpulse = J->upperImpulse = 0.0f; }
        jointRunCount++;
    }
}

typedef struct {
    SolverBody *A, *B;
    Q4 qA, qB;
    V3 rA, rB;
    V3 d;                         /* anchor B - anchor A now */
} JState;

static void jointState(const JointRun* r, JState* s) {
    s->A = &solverBodies[r->sa];
    s->B = &solverBodies[r->sb];
    s->qA = q4Mul(s->A->dq, r->qA0);
    s->qB = q4Mul(s->B->dq, r->qB0);
    s->rA = q4Rotate(s->A->dq, r->rA0);
    s->rB = q4Rotate(s->B->dq, r->rB0);
    s->d = v3Add(v3Add(v3Sub(s->B->dp, s->A->dp), r->dc), v3Sub(s->rB, s->rA));
}

static void applyLinear(const JointRun* r, JState* s, V3 P) {
    if (r->dynA) { s->A->v = v3MulAdd(s->A->v, P, -r->mA); s->A->w = v3Sub(s->A->w, sym3Mul(&r->iA, v3Cross(s->rA, P))); }
    if (r->dynB) { s->B->v = v3MulAdd(s->B->v, P, r->mB); s->B->w = v3Add(s->B->w, sym3Mul(&r->iB, v3Cross(s->rB, P))); }
}
static void applyAngular(const JointRun* r, JState* s, V3 L) {
    if (r->dynA) { s->A->w = v3Sub(s->A->w, sym3Mul(&r->iA, L)); }
    if (r->dynB) { s->B->w = v3Add(s->B->w, sym3Mul(&r->iB, L)); }
}

static inline V3 jointPointVelocity(const JState* s) {
    return v3Sub(v3Add(s->B->v, v3Cross(s->B->w, s->rB)), v3Add(s->A->v, v3Cross(s->A->w, s->rA)));
}

/* HINGE: B's turn about the axis from the rest pose, (-pi, pi] */
static float hingeAngle(const Joint* J, Q4 qA, Q4 qB) {
    const Q4 qd = q4Mul(q4Conj(J->rel), q4Mul(q4Conj(qA), qB));
    const float s = qd.x * J->axisB.x + qd.y * J->axisB.y + qd.z * J->axisB.z;
    float angle = 2.0f * atan2F(s, qd.w);
    if (angle > 3.14159265f) { angle -= 2.0f * 3.14159265f; }
    if (angle <= -3.14159265f) { angle += 2.0f * 3.14159265f; }
    return angle;
}

/* anchors together (FIXED / HINGE / BALL) */
static void solvePoint(Joint* J, const JointRun* r, JState* s, bool useBias) {
    const V3 cdot = jointPointVelocity(s);
    V3 bias = v3(0.0f, 0.0f, 0.0f);
    float ms = 1.0f, is = 0.0f;
    if (useBias) { bias = v3Mul(s->d, jointSoft.biasRate); ms = jointSoft.massScale; is = jointSoft.impulseScale; }
    Sym3 K = { r->mA + r->mB, r->mA + r->mB, r->mA + r->mB, 0.0f, 0.0f, 0.0f };
    if (r->dynA) { K = sym3Add(K, skewSandwich(&r->iA, s->rA)); }
    if (r->dynB) { K = sym3Add(K, skewSandwich(&r->iB, s->rB)); }
    const V3 P = v3Sub(v3Mul(sym3Solve(K, v3Add(cdot, bias)), -ms), v3Mul(J->linImpulse, is));
    J->linImpulse = v3Add(J->linImpulse, P);
    applyLinear(r, s, P);
}

/* FIXED: the rest rotation, all three axes */
static void solveAngle3(Joint* J, const JointRun* r, JState* s, bool useBias) {
    const V3 cdot = v3Sub(s->B->w, s->A->w);
    V3 bias = v3(0.0f, 0.0f, 0.0f);
    float ms = 1.0f, is = 0.0f;
    if (useBias) {
        Q4 e = q4Mul(s->qB, q4Conj(q4Mul(s->qA, J->rel)));   /* world turn from where B should be */
        if (e.w < 0.0f) { e = (Q4){ -e.x, -e.y, -e.z, -e.w }; }
        bias = v3Mul(v3(e.x, e.y, e.z), 2.0f * jointSoft.biasRate);
        ms = jointSoft.massScale;
        is = jointSoft.impulseScale;
    }
    const V3 L = v3Sub(v3Mul(sym3Solve(sym3Add(r->iA, r->iB), v3Add(cdot, bias)), -ms), v3Mul(J->angImpulse, is));
    J->angImpulse = v3Add(J->angImpulse, L);
    applyAngular(r, s, L);
}

/* HINGE: the two axes across the hinge axis (aA x aB = 0) */
static void solveAngle2(Joint* J, const JointRun* r, JState* s, V3 aA, bool useBias) {
    V3 t1, t2;
    jointBasis(aA, &t1, &t2);
    const V3 dw = v3Sub(s->B->w, s->A->w);
    float c1 = v3Dot(t1, dw), c2 = v3Dot(t2, dw);
    float ms = 1.0f, is = 0.0f;
    if (useBias) {
        const V3 e = v3Cross(aA, q4Rotate(s->qB, J->axisB));
        c1 += v3Dot(t1, e) * jointSoft.biasRate;
        c2 += v3Dot(t2, e) * jointSoft.biasRate;
        ms = jointSoft.massScale;
        is = jointSoft.impulseScale;
    }
    const Sym3 K = sym3Add(r->iA, r->iB);
    const V3 k1 = sym3Mul(&K, t1), k2 = sym3Mul(&K, t2);
    const float k11 = v3Dot(t1, k1), k12 = v3Dot(t1, k2), k22 = v3Dot(t2, k2);
    const float det = k11 * k22 - k12 * k12;
    float x1, x2;
    if (det > 1e-7f * maxF(k11, k22) * maxF(k11, k22)) {
        const float inv = 1.0f / det;
        x1 = (k22 * c1 - k12 * c2) * inv;
        x2 = (k11 * c2 - k12 * c1) * inv;
    } else {
        x1 = k11 > 0.0f ? c1 / k11 : 0.0f;
        x2 = k22 > 0.0f ? c2 / k22 : 0.0f;
    }
    const float l1 = -ms * x1 - is * v3Dot(t1, J->angImpulse);
    const float l2 = -ms * x2 - is * v3Dot(t2, J->angImpulse);
    const V3 L = v3Add(v3Mul(t1, l1), v3Mul(t2, l2));
    J->angImpulse = v3Add(J->angImpulse, L);
    applyAngular(r, s, L);
}

/* one-sided limit along a unit direction (angular: L = dir * impulse; linear: P = dir * impulse at the anchors).
   C = how far inside the limit (>= 0 allowed); a gap is closed no faster than it may be closed in this substep
   (speculative), a violation is pulled back softly. */
static float limitImpulse(float C, float cdot, float mass, float accumulated, bool useBias) {
    float bias = 0.0f, ms = 1.0f, is = 0.0f;
    if (C > 0.0f) { bias = C * jointInvH; }
    else if (useBias) { bias = C * jointSoft.biasRate; ms = jointSoft.massScale; is = jointSoft.impulseScale; }
    const float impulse = -mass * ms * (cdot + bias) - is * accumulated;
    return maxF(accumulated + impulse, 0.0f) - accumulated;
}

static void solveHinge(Joint* J, const JointRun* r, JState* s, bool useBias) {
    const V3 a = q4Rotate(s->qA, J->axisA);
    const Sym3 K = sym3Add(r->iA, r->iB);
    const float ka = v3Dot(a, sym3Mul(&K, a));
    const float axialMass = ka > 0.0f ? 1.0f / ka : 0.0f;
    if (J->flags & VANILLA_PHYSICS_JOINT_MOTOR) {
        const float cdot = v3Dot(a, v3Sub(s->B->w, s->A->w));
        const float maxImpulse = J->maxMotorTorque * jointH;
        const float old = J->axialImpulse;
        J->axialImpulse = clampF(old - axialMass * (cdot - J->motorSpeed), -maxImpulse, maxImpulse);
        applyAngular(r, s, v3Mul(a, J->axialImpulse - old));
    }
    if (J->flags & VANILLA_PHYSICS_JOINT_LIMIT) {
        const float angle = hingeAngle(J, s->qA, s->qB);
        float cdot = v3Dot(a, v3Sub(s->B->w, s->A->w));
        const float lo = limitImpulse(angle - J->lower, cdot, axialMass, J->lowerImpulse, useBias);
        J->lowerImpulse += lo;
        applyAngular(r, s, v3Mul(a, lo));
        cdot = -v3Dot(a, v3Sub(s->B->w, s->A->w));
        const float hi = limitImpulse(J->upper - angle, cdot, axialMass, J->upperImpulse, useBias);
        J->upperImpulse += hi;
        applyAngular(r, s, v3Mul(a, -hi));
    }
    solveAngle2(J, r, s, a, useBias);
    solvePoint(J, r, s, useBias);
}

static void solveDistance(Joint* J, const JointRun* r, JState* s, bool useBias) {
    const float len = v3Len(s->d);
    const V3 n = len > 1e-6f ? v3Mul(s->d, 1.0f / len) : v3(0.0f, 1.0f, 0.0f);
    const V3 crA = v3Cross(s->rA, n), crB = v3Cross(s->rB, n);
    float k = r->mA + r->mB;
    if (r->dynA) { k += v3Dot(crA, sym3Mul(&r->iA, crA)); }
    if (r->dynB) { k += v3Dot(crB, sym3Mul(&r->iB, crB)); }
    const float mass = k > 0.0f ? 1.0f / k : 0.0f;
    const bool spring = (J->flags & VANILLA_PHYSICS_JOINT_SPRING) && J->hertz > 0.0f;
    const bool limit = (J->flags & VANILLA_PHYSICS_JOINT_LIMIT) && J->lower < J->upper;
    if (!spring && !limit) {   /* a rod */
        const float cdot = v3Dot(n, jointPointVelocity(s));
        float bias = 0.0f, ms = 1.0f, is = 0.0f;
        if (useBias) { bias = (len - J->length) * jointSoft.biasRate; ms = jointSoft.massScale; is = jointSoft.impulseScale; }
        const float impulse = -ms * mass * (cdot + bias) - is * J->axialImpulse;
        J->axialImpulse += impulse;
        applyLinear(r, s, v3Mul(n, impulse));
        return;
    }
    if (spring) {   /* a real spring: it acts in the relax too */
        const Soft soft = makeSoft(J->hertz, J->damping, jointH);
        const float cdot = v3Dot(n, jointPointVelocity(s));
        const float impulse = -soft.massScale * mass * (cdot + (len - J->length) * soft.biasRate) - soft.impulseScale * J->axialImpulse;
        J->axialImpulse += impulse;
        applyLinear(r, s, v3Mul(n, impulse));
    }
    if (limit) {
        float cdot = v3Dot(n, jointPointVelocity(s));
        const float lo = limitImpulse(len - J->lower, cdot, mass, J->lowerImpulse, useBias);
        J->lowerImpulse += lo;
        applyLinear(r, s, v3Mul(n, lo));
        cdot = -v3Dot(n, jointPointVelocity(s));
        const float hi = limitImpulse(J->upper - len, cdot, mass, J->upperImpulse, useBias);
        J->upperImpulse += hi;
        applyLinear(r, s, v3Mul(n, -hi));
    }
}

static void jointsWarm(void) {
    for (uint32_t k = 0; k < jointRunCount; k++) {
        const JointRun* r = &jointRuns[k];
        Joint* J = &joints[r->j];
        JState s;
        jointState(r, &s);
        if (J->type == VANILLA_PHYSICS_JOINT_DISTANCE) {
            const float len = v3Len(s.d);
            const V3 n = len > 1e-6f ? v3Mul(s.d, 1.0f / len) : v3(0.0f, 1.0f, 0.0f);
            applyLinear(r, &s, v3Mul(n, J->axialImpulse + J->lowerImpulse - J->upperImpulse));
            continue;
        }
        applyLinear(r, &s, J->linImpulse);
        V3 L = J->angImpulse;
        if (J->type == VANILLA_PHYSICS_JOINT_HINGE) { L = v3MulAdd(L, q4Rotate(s.qA, J->axisA), J->axialImpulse + J->lowerImpulse - J->upperImpulse); }
        applyAngular(r, &s, L);
    }
}

static void jointsSolve(bool useBias) {
    for (uint32_t k = 0; k < jointRunCount; k++) {
        const JointRun* r = &jointRuns[k];
        Joint* J = &joints[r->j];
        JState s;
        jointState(r, &s);
        switch (J->type) {
            case VANILLA_PHYSICS_JOINT_FIXED:    solveAngle3(J, r, &s, useBias); solvePoint(J, r, &s, useBias); break;
            case VANILLA_PHYSICS_JOINT_HINGE:    solveHinge(J, r, &s, useBias); break;
            case VANILLA_PHYSICS_JOINT_BALL:     solvePoint(J, r, &s, useBias); break;
            default:                             solveDistance(J, r, &s, useBias); break;
        }
    }
}

static void pushJointEvent(const Joint* J, uint32_t j) {
    if (jointEventCount == jointEventCapacity) {
        const uint32_t cap = jointEventCapacity ? jointEventCapacity * 2 : 64;
        VANILLA_PHYSICS_JointEvent* e = realloc(jointEvents, (size_t)cap * sizeof(*e));
        if (!e) { return; }
        jointEvents = e;
        jointEventCapacity = cap;
    }
    jointEvents[jointEventCount++] = (VANILLA_PHYSICS_JointEvent){
        .joint = { j, J->gen }, .a = J->a, .b = jointWorldB(J) ? (BodyID){ 0, 0 } : J->b,
        .userData = J->user, .force = J->lastForce, .torque = J->lastTorque };
}

/* after the substeps: what each joint held with; too much -> it breaks */
static void jointsFinish(void) {
    for (uint32_t k = 0; k < jointRunCount; k++) {
        const JointRun* r = &jointRuns[k];
        Joint* J = &joints[r->j];
        float force, torque;
        if (J->type == VANILLA_PHYSICS_JOINT_DISTANCE) {
            force = fabsf(J->axialImpulse + J->lowerImpulse - J->upperImpulse) * jointInvH;
            torque = 0.0f;
        } else {
            force = v3Len(J->linImpulse) * jointInvH;
            V3 L = J->angImpulse;
            if (J->type == VANILLA_PHYSICS_JOINT_HINGE) {
                L = v3MulAdd(L, q4Rotate(q4Mul(solverBodies[r->sa].dq, r->qA0), J->axisA), J->axialImpulse + J->lowerImpulse - J->upperImpulse);
            }
            torque = v3Len(L) * jointInvH;
        }
        J->lastForce = force;
        J->lastTorque = torque;
        if ((J->breakForce > 0.0f && force > J->breakForce) || (J->breakTorque > 0.0f && torque > J->breakTorque)) {
            pushJointEvent(J, r->j);
            jointFree(r->j);
        }
    }
}
