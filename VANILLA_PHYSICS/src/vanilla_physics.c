/*
 * VANILLA Modules
 * Copyright (C) 2026 Samed
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2 only,
 * as published by the Free Software Foundation.
 * With the VANILLA linking exception: programs that link or load this module may keep
 * their own license (see the LICENSE file).
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the LICENSE file for the full license text.
 */

#include "vanilla_physics.h"
#include "phys_bvh.h"
#include "phys_shape.h"
#include "phys_mesh.h"
#include "phys_hull.h"
#include "phys_contact.h"
#include "phys_jobs.h"
#include "phys_solve.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

double   stepTime    = VANILLA_PHYSICS_STEP_DEFAULT;
uint32_t maxSubsteps = VANILLA_PHYSICS_SUBSTEPS_DEFAULT;
uint32_t bodyLimit   = VANILLA_PHYSICS_BODY_LIMIT_DEFAULT;
uint32_t threadCount = 0;   /* 0 = auto */

/* Fixed block sizes (never from the thread count: the same blocks -> the same results on every machine) */
#define BODY_GRAIN       4096   /* per-body loops */
#define NARROW_GRAIN     64     /* pairs per narrow-phase block */
#define SOLVE_GRAIN      64     /* manifolds per solver block (one colour) */
#define PAIR_TASK_TARGET 256    /* tree-walk tasks per tree pair */
#define PAIR_TASK_MAX    1024
#define COLORS           24     /* graph colours; contacts that fit none are solved alone, last */

#define PENDING_LINEAR_MAX 64   /* more new moving bodies than this before a query: rebuild instead of a linear scan */

/* ---------------------------------------------------------------- state */

static bool     timeStarted = false;
static double   lastElapsed = 0.0;
static double   accumulator = 0.0;
static uint64_t stepIndex   = 0;
static bool     manualStep  = false;   /* setManualStep: the game steps (VANILLA_PHYSICS_step), loop() does not */
static float    manualAlpha = 1.0f;    /* setAlpha: interpolation in manual mode */

static V3 gravity = { 0.0f, -9.81f, 0.0f };

/* handles: slot -> dense index (generation 0 = never used / free) */
static uint16_t* slotGen;
static uint32_t* slotDense;
static uint32_t* slotLeaf;      /* leaf index in its tree after the last build */
static uint32_t* freeSlots;
static uint32_t  freeCount;
static uint32_t  slotHigh;      /* slots [0, slotHigh) have been handed out at least once */

/* bodies, dense (swap-remove keeps them packed; the order only depends on the API call sequence) */
static uint32_t  count;
static uint32_t  staticCount;
static uint32_t* dSlot;
static uint8_t*  dType;
static uint8_t*  dLayer;
static uint32_t* dFlags;
static PShape*   dShape;
static V3*       dPos;
static Q4*       dRot;
static V3*       dPrevPos;
static Q4*       dPrevRot;
static V3*       dLinVel;
static V3*       dAngVel;
static Box3*     dBox;
static uint64_t* dUser;
static float*    dInvMass;      /* 0: static / kinematic */
static V3*       dInvInertia;   /* body space, diagonal */
static float*    dFriction;
static float*    dRestitution;
static float*    dLinDamp;      /* 1/s */
static float*    dAngDamp;      /* 1/s */
static uint8_t*  dFreeze;       /* VANILLA_PHYSICS_FREEZE_* */

static Sym3*     dInvIW;
static uint8_t*  dSleeping;     /* dynamic bodies only */
static uint8_t*  dReported;     /* asleep and its final pose went out through getTransforms */
static float*    dSleepTime;    /* how long it has been slow */

/* sleeping islands: a list of slots each (slotIslandNext), so waking one body wakes everything that rests with it */
#define NO_ISLAND UINT32_MAX
static uint32_t* slotIsland;
static uint32_t* slotIslandNext;
static uint32_t* islandHead;
static uint32_t* islandFree;
static uint32_t  islandFreeCount, islandHigh;
static uint32_t* ufParent;      /* step scratch: union-find over awake dynamic bodies (dense) */
static float*    ufSleep;
static uint32_t* rootIsland;
static uint32_t  sleepingCount;

/* Forces, per SLOT (so destroyBody's swap-remove need not move them; createBody clears them). Bodies with any force
   are in forceList (slot + generation; a dead entry is dropped when met). */
#define FORCE_LISTED 1u
#define FORCE_CONST  2u
static V3*       sForce;        /* this frame's addForce sum, N */
static V3*       sTorque;       /* this frame's addTorque sum (+ addForce off-centre), N*m */
static V3*       sImpulse;      /* not yet applied: frames' force x time, N*s */
static V3*       sAngImpulse;   /* N*m*s */
static float*    sCover;        /* s: the real time sImpulse stands for, from the simulation's present on (<= accumulator) */
static V3*       sConstForce;
static V3*       sConstTorque;
static uint8_t*  sForceState;   /* FORCE_* */
static uint32_t* forceSlot;
static uint16_t* forceGen;
static uint32_t  forceCount;
static V3*       dStepDv;       /* per dense, this step: velocity change per substep from forces */
static V3*       dStepDw;

/* layer collision matrix: bit b of layerCollide[a] = layers a and b touch (kept symmetric) */
static uint32_t layerCollide[32];

static Bvh  staticTree, movingTree, sleepTree;   /* moving = awake kinematic / dynamic */
static bool staticDirty, sleepDirty;

/* moving bodies created since the last moving-tree build */
static uint32_t* pendingSlot;
static uint16_t* pendingGen;
static uint32_t  pendingCount;

typedef struct { uint32_t a, b; } Pair;   /* slots */
static Pair*    pairs;
static uint32_t pairCount, pairCapacity;

static VANILLA_PHYSICS_BodyTransform* transformsOut;
static uint32_t* transformBlocks;   /* getTransforms: per BODY_GRAIN block, count then start */
static uint32_t  transformBlockCapacity;

/* Contacts: one manifold per touching pair. Two buffers (this step / last step); last step's are found by pair
   (hash) to warm start: the solver starts from the impulses that held the bodies last step. */
typedef struct {
    V3 localA, localB;      /* body space: solver anchors, warm-start matching */
    float separation;       /* at the narrow phase */
    float normalImpulse, tangentImpulse[2];   /* the solver's, kept for warm starting */
} SPoint;

typedef struct {
    uint32_t a, b;          /* dense, this step */
    uint32_t slotA, slotB;  /* slotA < slotB */
    uint16_t genA, genB;
    uint16_t count;         /* points */
    uint8_t  sub;           /* which manifold of the pair (0 = the pair's own slot; a mesh pair has up to CONTACT_MAX_MANIFOLDS) */
    uint8_t  multi;         /* a mesh pair: more manifolds of it may follow */
    V3 normal, tangent1, tangent2;
    float friction, restitution;
    float rolling;          /* rolling resistance: max torque impulse per normal impulse */
    V3 rollingImpulse;
    float approach;         /* contact events only: m/s closing along the normal at the step's start (else 0) */
    SPoint p[CONTACT_MAX_POINTS];
} SManifold;

static SManifold* manifolds[2];
static uint32_t   manifoldCount[2], manifoldCapacity[2];
static int        currentManifolds;
static uint32_t*  oldHash;      /* last step's manifolds by pair, UINT32_MAX = empty */
static uint32_t   oldHashCapacity;
static uint32_t*  active;       /* manifolds the solver works on (an awake dynamic body in it) */
static uint32_t   activeCount, activeCapacity;
static uint32_t*  wakeList;     /* islands touched this step */
static uint32_t   wakeCount, wakeCapacity;

/* A sleeping island keeps its contacts here (linked per island) instead of in the step buffers: sleepers cost
   nothing per step; waking puts them back (warm start: the stack does not jolt). */
typedef struct { SManifold m; uint32_t next; } StoredManifold;
static StoredManifold* store;
static uint32_t        storeHigh, storeCapacity, storeFree;
static uint32_t*       islandManifolds;

static VANILLA_PHYSICS_Stats stats;

/* ---------------------------------------------------------------- memory */

typedef struct { void* p; size_t size; } Reservation;
static Reservation reservations[64];
static uint32_t    reservationCount;

static void* reserve(size_t bytes) {
    if (reservationCount >= sizeof(reservations) / sizeof(reservations[0])) { return NULL; }
    void* p = VANILLA_mmap(bytes);
    if (p == VANILLA_MAP_FAILED) { return NULL; }
    reservations[reservationCount++] = (Reservation){ p, bytes };
    return p;
}

static void releaseAll(void) {
    for (uint32_t i = 0; i < reservationCount; i++) { VANILLA_munmap(reservations[i].p, reservations[i].size); }
    reservationCount = 0;
}

static double nowMs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* ---------------------------------------------------------------- helpers */

static inline bool isStatic(uint32_t dense) { return dType[dense] == VANILLA_PHYSICS_BODY_STATIC; }
static inline bool isTrigger(uint32_t dense) { return (dFlags[dense] & VANILLA_PHYSICS_BODY_TRIGGER) != 0; }
static inline bool reportsContacts(uint32_t dense) { return (dFlags[dense] & VANILLA_PHYSICS_BODY_CONTACT_EVENTS) != 0; }

/* joints (phys_joint.inc): every body slot's list */
#define NO_JOINT      UINT32_MAX
#define NO_JOINT_BODY UINT32_MAX   /* a joint's b.slot: the world */
static uint32_t* sJointHead;
static bool jointBlocksPair(uint32_t slotA, uint32_t slotB);

/* Pairs worth a narrow phase: their layers touch (matrix); contacts need a dynamic body; a trigger needs a moving (non-static) other body;
   trigger - trigger: nothing; joined bodies: only with JOINT_COLLIDE. */
static inline bool pairWanted(uint32_t a, uint32_t b) {
    if (!((layerCollide[dLayer[a]] >> dLayer[b]) & 1u)) { return false; }
    const bool ta = isTrigger(a), tb = isTrigger(b);
    if (ta && tb) { return false; }
    if (ta || tb) { return !isStatic(ta ? b : a); }
    if (dType[a] != VANILLA_PHYSICS_BODY_DYNAMIC && dType[b] != VANILLA_PHYSICS_BODY_DYNAMIC) { return false; }
    const uint32_t sa = dSlot[a], sb = dSlot[b];
    return sJointHead[sa] == NO_JOINT || sJointHead[sb] == NO_JOINT || !jointBlocksPair(sa, sb);
}

static bool resolve(BodyID id, uint32_t* outDense) {
    if (id.slot >= slotHigh || id.generation == 0 || slotGen[id.slot] != id.generation) { return false; }
    *outDense = slotDense[id.slot];
    return true;
}

static inline bool leafAlive(const Bvh* b, uint32_t leaf) {
    const uint32_t slot = b->leafSlot[leaf];
    return slotGen[slot] == b->leafGen[leaf];
}

static void buildStatic(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (!isStatic(i)) { continue; }
        staticTree.inBox[n] = dBox[i];
        staticTree.inSlot[n] = dSlot[i];
        staticTree.inGen[n] = slotGen[dSlot[i]];
        n++;
    }
    bvhBuild(&staticTree, n, slotLeaf);
    staticDirty = false;
}

static void buildSleep(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (!dSleeping[i]) { continue; }
        sleepTree.inBox[n] = dBox[i];
        sleepTree.inSlot[n] = dSlot[i];
        sleepTree.inGen[n] = slotGen[dSlot[i]];
        n++;
    }
    bvhBuild(&sleepTree, n, slotLeaf);
    sleepDirty = false;
}

static void buildMoving(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (isStatic(i) || dSleeping[i]) { continue; }
        movingTree.inBox[n] = dBox[i];
        movingTree.inSlot[n] = dSlot[i];
        movingTree.inGen[n] = slotGen[dSlot[i]];
        n++;
    }
    bvhBuild(&movingTree, n, slotLeaf);
    pendingCount = 0;
}

/* Trees up to date for a query (main thread, between steps). */
static void prepareQueries(void) {
    if (staticDirty) { buildStatic(); }
    if (sleepDirty) { buildSleep(); }
    if (pendingCount > PENDING_LINEAR_MAX) { buildMoving(); }
}

/* ---------------------------------------------------------------- pairs (parallel tree walks) */

/* Each task collects its pairs in its own list; the lists are joined in task order (deterministic). */
typedef struct { Pair* p; uint32_t n, cap; } PairOut;
static BvhPairTask taskList[3][PAIR_TASK_MAX], taskScratch[PAIR_TASK_MAX];
static uint32_t    taskCount[3];
static PairOut     taskOut[3 * PAIR_TASK_MAX];

static bool outPush(PairOut* o, uint32_t a, uint32_t b) {
    if (o->n == o->cap) {
        const uint32_t cap = o->cap ? o->cap * 2 : 256;
        Pair* p = realloc(o->p, (size_t)cap * sizeof(Pair));
        if (!p) { return false; }
        o->p = p;
        o->cap = cap;
    }
    o->p[o->n++] = (Pair){ a, b };
    return true;
}

static bool pairMoving(void* ctx, uint32_t la, uint32_t lb) {
    const uint32_t sa = movingTree.leafSlot[la], sb = movingTree.leafSlot[lb];
    if (!pairWanted(slotDense[sa], slotDense[sb])) { return true; }
    return outPush(ctx, sa, sb);
}

static bool pairStatic(void* ctx, uint32_t la, uint32_t lb) {
    const uint32_t sa = movingTree.leafSlot[la];
    if (!leafAlive(&staticTree, lb) || !pairWanted(slotDense[sa], slotDense[staticTree.leafSlot[lb]])) { return true; }
    return outPush(ctx, sa, staticTree.leafSlot[lb]);
}

/* awake vs asleep: only the pair can wake it (narrow phase decides) */
static bool pairSleep(void* ctx, uint32_t la, uint32_t lb) {
    if (!leafAlive(&sleepTree, lb) || !pairWanted(slotDense[movingTree.leafSlot[la]], slotDense[sleepTree.leafSlot[lb]])) { return true; }
    return outPush(ctx, movingTree.leafSlot[la], sleepTree.leafSlot[lb]);
}

static void jobWalk(void* ctx, uint32_t begin, uint32_t end) {
    (void)ctx;
    static const BvhPairFn fns[3] = { pairMoving, pairStatic, pairSleep };
    const Bvh* others[3] = { &movingTree, &staticTree, &sleepTree };
    for (uint32_t t = begin; t < end; t++) {
        uint32_t kind = 0, index = t;
        while (index >= taskCount[kind]) { index -= taskCount[kind]; kind++; }
        PairOut* out = &taskOut[t];
        out->n = 0;
        bvhWalkTask(&movingTree, others[kind], &taskList[kind][index], fns[kind], out);
    }
}

static void findPairs(void) {
    pairCount = 0;
    taskCount[0] = bvhPairTasks(&movingTree, &movingTree, true, taskList[0], taskScratch, PAIR_TASK_MAX, PAIR_TASK_TARGET);
    taskCount[1] = bvhPairTasks(&movingTree, &staticTree, false, taskList[1], taskScratch, PAIR_TASK_MAX, PAIR_TASK_TARGET);
    taskCount[2] = bvhPairTasks(&movingTree, &sleepTree, false, taskList[2], taskScratch, PAIR_TASK_MAX, PAIR_TASK_TARGET);
    const uint32_t tasks = taskCount[0] + taskCount[1] + taskCount[2];
    jobsFor(tasks, 1, jobWalk, NULL);

    uint64_t total = 0;
    for (uint32_t t = 0; t < tasks; t++) { total += taskOut[t].n; }
    if (total > pairCapacity) {
        uint32_t cap = pairCapacity ? pairCapacity : 4096;
        while (cap < total) { cap *= 2; }
        Pair* p = realloc(pairs, (size_t)cap * sizeof(Pair));
        if (!p) { return; }
        pairs = p;
        pairCapacity = cap;
    }
    for (uint32_t t = 0; t < tasks; t++) {
        if (taskOut[t].n == 0) { continue; }
        memcpy(&pairs[pairCount], taskOut[t].p, (size_t)taskOut[t].n * sizeof(Pair));
        pairCount += taskOut[t].n;
    }
}

/* ---------------------------------------------------------------- islands */

static bool growArray(uint32_t** array, uint32_t* capacity, uint32_t need) {
    if (need <= *capacity) { return true; }
    uint32_t cap = *capacity ? *capacity : 1024;
    while (cap < need) { cap *= 2; }
    uint32_t* a = realloc(*array, (size_t)cap * sizeof(uint32_t));
    if (!a) { return false; }
    *array = a;
    *capacity = cap;
    return true;
}

static void addPending(uint32_t slot) {
    pendingSlot[pendingCount] = slot;
    pendingGen[pendingCount] = slotGen[slot];
    pendingCount++;
}

static bool reserveManifolds(int buffer, uint32_t n);

/* Wakes every body of a sleeping island (queries find them through the pending list until the next build) and
   puts its contacts back into the newest manifold buffer (this step's inside a step, else the one the next step
   warm-starts from). */
static void wakeIsland(uint32_t island) {
    if (island == NO_ISLAND || island >= islandHigh || islandHead[island] == NO_ISLAND) { return; }
    for (uint32_t slot = islandHead[island]; slot != NO_ISLAND; ) {
        const uint32_t next = slotIslandNext[slot];
        const uint32_t i = slotDense[slot];
        dSleeping[i] = 0;
        dSleepTime[i] = 0.0f;
        slotIsland[slot] = NO_ISLAND;
        sleepingCount--;
        addPending(slot);
        slot = next;
    }
    uint32_t n = 0;
    for (uint32_t k = islandManifolds[island]; k != NO_ISLAND; k = store[k].next) { n++; }
    const int cur = currentManifolds;
    const bool room = reserveManifolds(cur, manifoldCount[cur] + n);
    for (uint32_t k = islandManifolds[island]; k != NO_ISLAND; ) {
        const uint32_t next = store[k].next;
        if (room) {
            SManifold* m = &manifolds[cur][manifoldCount[cur]++];
            *m = store[k].m;
            m->a = slotDense[m->slotA];
            m->b = slotDense[m->slotB];
        }
        store[k].next = storeFree;
        storeFree = k;
        k = next;
    }
    islandManifolds[island] = NO_ISLAND;
    islandHead[island] = NO_ISLAND;
    islandFree[islandFreeCount++] = island;
    sleepDirty = true;
}

static uint32_t storeAlloc(void) {
    if (storeFree != NO_ISLAND) { const uint32_t k = storeFree; storeFree = store[k].next; return k; }
    if (storeHigh == storeCapacity) {
        const uint32_t cap = storeCapacity ? storeCapacity * 2 : 1024;
        StoredManifold* st = realloc(store, (size_t)cap * sizeof(StoredManifold));
        if (!st) { return NO_ISLAND; }
        store = st;
        storeCapacity = cap;
    }
    return storeHigh++;
}

static void wakeBody(uint32_t i) { if (dSleeping[i]) { wakeIsland(slotIsland[dSlot[i]]); } }

static void wakeAll(void) {
    for (uint32_t k = 0; k < islandHigh; k++) { if (islandHead[k] != NO_ISLAND) { wakeIsland(k); } }
}

static bool wakeLeaf(void* ctx, const Bvh* b, uint32_t leaf) {
    (void)ctx;
    if (leafAlive(b, leaf)) { wakeBody(slotDense[b->leafSlot[leaf]]); }
    return true;
}

/* Something there moved / went away: whatever sleeps in the box wakes. */
static void wakeInBox(Box3 box) {
    if (sleepingCount == 0) { return; }
    if (sleepDirty) { buildSleep(); }
    const V3 m = v3(0.1f, 0.1f, 0.1f);
    box.min = v3Sub(box.min, m);
    box.max = v3Add(box.max, m);
    bvhQueryBox(&sleepTree, box, wakeLeaf, NULL);
}

static uint32_t ufFind(uint32_t i) {
    while (ufParent[i] != i) { ufParent[i] = ufParent[ufParent[i]]; i = ufParent[i]; }
    return i;
}

/* ---------------------------------------------------------------- mass */

/* Inverse inertia (body space, diagonal) of a solid shape. */
static V3 shapeInvInertia(const PShape* s, float mass) {
    float ix, iy, iz;
    const float r = s->radius;
    if (s->type == VANILLA_PHYSICS_SHAPE_SPHERE) {
        ix = iy = iz = 0.4f * mass * r * r;
    } else if (s->type == VANILLA_PHYSICS_SHAPE_BOX) {
        const float x = 2.0f * s->half.x, y = 2.0f * s->half.y, z = 2.0f * s->half.z;
        ix = mass / 12.0f * (y * y + z * z);
        iy = mass / 12.0f * (x * x + z * z);
        iz = mass / 12.0f * (x * x + y * y);
    } else if (s->type == VANILLA_PHYSICS_SHAPE_CONVEX) {   /* principal moments: the hull is stored in its axes */
        ix = mass * s->hull->inertia.x;
        iy = mass * s->hull->inertia.y;
        iz = mass * s->hull->inertia.z;
    } else {   /* capsule: cylinder + two half spheres, by volume */
        const float h = 2.0f * s->half.y;
        const float vc = 3.14159265f * r * r * h, vs = 4.0f / 3.0f * 3.14159265f * r * r * r;
        const float mc = mass * vc / (vc + vs), ms = mass - mc;
        iy = mc * r * r * 0.5f + ms * 0.4f * r * r;
        ix = iz = mc * (h * h / 12.0f + r * r * 0.25f) + ms * (0.4f * r * r + h * h * 0.25f + 0.375f * h * r);
    }
    return v3(ix > 1e-12f ? 1.0f / ix : 0.0f, iy > 1e-12f ? 1.0f / iy : 0.0f, iz > 1e-12f ? 1.0f / iz : 0.0f);
}

static Sym3 worldInvInertia(Q4 q, V3 inv) {   /* R diag(inv) R^T */
    const V3 c0 = q4Rotate(q, v3(1.0f, 0.0f, 0.0f)), c1 = q4Rotate(q, v3(0.0f, 1.0f, 0.0f)), c2 = q4Rotate(q, v3(0.0f, 0.0f, 1.0f));
    Sym3 m;
    m.xx = c0.x * c0.x * inv.x + c1.x * c1.x * inv.y + c2.x * c2.x * inv.z;
    m.yy = c0.y * c0.y * inv.x + c1.y * c1.y * inv.y + c2.y * c2.y * inv.z;
    m.zz = c0.z * c0.z * inv.x + c1.z * c1.z * inv.y + c2.z * c2.z * inv.z;
    m.xy = c0.x * c0.y * inv.x + c1.x * c1.y * inv.y + c2.x * c2.y * inv.z;
    m.xz = c0.x * c0.z * inv.x + c1.x * c1.z * inv.y + c2.x * c2.z * inv.z;
    m.yz = c0.y * c0.z * inv.x + c1.y * c1.z * inv.y + c2.y * c2.z * inv.z;
    return m;
}

static inline V3 sym3Mul(const Sym3* m, V3 v) {
    return v3(m->xx * v.x + m->xy * v.y + m->xz * v.z, m->xy * v.x + m->yy * v.y + m->yz * v.z, m->xz * v.x + m->yz * v.y + m->zz * v.z);
}

/* A hull body lives in its mass frame (dPos = centre of mass, dRot = principal axes): the solver's inertia stays
   diagonal and its spin is about the centre of mass. The API speaks the object's own pose (the frame the hull's
   points were given in); these two turn one into the other. Other shapes: the same pose. */
/* Frozen rotation axes leave the (world) inverse inertia: no impulse can turn the body about them. */
static Sym3 lockInertia(Sym3 m, uint32_t freeze) {
    if (freeze & VANILLA_PHYSICS_FREEZE_ROT_X) { m.xx = m.xy = m.xz = 0.0f; }
    if (freeze & VANILLA_PHYSICS_FREEZE_ROT_Y) { m.yy = m.xy = m.yz = 0.0f; }
    if (freeze & VANILLA_PHYSICS_FREEZE_ROT_Z) { m.zz = m.xz = m.yz = 0.0f; }
    return m;
}

/* a dynamic body's world inverse inertia, frozen axes removed */
static inline Sym3 bodyInvIW(uint32_t i) {
    const Sym3 m = worldInvInertia(dRot[i], dInvInertia[i]);
    return (dFreeze[i] & VANILLA_PHYSICS_FREEZE_ROTATION) ? lockInertia(m, dFreeze[i]) : m;
}

/* drops the frozen parts of a velocity pair */
static inline void freezeVelocity(uint32_t freeze, V3* v, V3* w) {
    if (freeze & VANILLA_PHYSICS_FREEZE_POS_X) { v->x = 0.0f; }
    if (freeze & VANILLA_PHYSICS_FREEZE_POS_Y) { v->y = 0.0f; }
    if (freeze & VANILLA_PHYSICS_FREEZE_POS_Z) { v->z = 0.0f; }
    if (freeze & VANILLA_PHYSICS_FREEZE_ROT_X) { w->x = 0.0f; }
    if (freeze & VANILLA_PHYSICS_FREEZE_ROT_Y) { w->y = 0.0f; }
    if (freeze & VANILLA_PHYSICS_FREEZE_ROT_Z) { w->z = 0.0f; }
}

static inline void poseToBody(const PShape* s, V3 pos, Q4 rot, V3* outPos, Q4* outRot) {
    if (s->type != VANILLA_PHYSICS_SHAPE_CONVEX) { *outPos = pos; *outRot = rot; return; }
    *outPos = v3Add(pos, q4Rotate(rot, s->hull->center));
    *outRot = q4Normalize(q4Mul(rot, s->hull->rotation));
}

static inline void poseFromBody(const PShape* s, V3 pos, Q4 rot, V3* outPos, Q4* outRot) {
    if (s->type != VANILLA_PHYSICS_SHAPE_CONVEX) { *outPos = pos; *outRot = rot; return; }
    *outRot = q4Normalize(q4Mul(rot, q4Conj(s->hull->rotation)));
    *outPos = v3Sub(pos, q4Rotate(*outRot, s->hull->center));
}

/* Tree box: exact for static bodies; moving ones get a margin + their sweep over one step (speculative contacts). */
static Box3 bodyBounds(uint32_t i) {
    Box3 b = shapeBounds(&dShape[i], dPos[i], dRot[i]);
    if (isStatic(i)) { return b; }
    const V3 m = v3(VANILLA_PHYSICS_AABB_MARGIN, VANILLA_PHYSICS_AABB_MARGIN, VANILLA_PHYSICS_AABB_MARGIN);
    b.min = v3Sub(b.min, m);
    b.max = v3Add(b.max, m);
    const V3 sweep = v3Mul(dLinVel[i], (float)stepTime);
    b.min = v3Add(b.min, v3Min(sweep, v3(0.0f, 0.0f, 0.0f)));
    b.max = v3Add(b.max, v3Max(sweep, v3(0.0f, 0.0f, 0.0f)));
    return b;
}

/* ---------------------------------------------------------------- narrow phase */

static uint32_t hashPair(uint32_t a, uint32_t b) {
    uint64_t k = ((uint64_t)a << 32) | b;
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return (uint32_t)k;
}

static void buildOldHash(const SManifold* old, uint32_t n) {
    uint32_t cap = 1024;
    while (cap < n * 2) { cap <<= 1; }
    if (cap > oldHashCapacity) {
        uint32_t* h = realloc(oldHash, (size_t)cap * sizeof(uint32_t));
        if (!h) { oldHashCapacity = 0; free(oldHash); oldHash = NULL; return; }
        oldHash = h;
        oldHashCapacity = cap;
    }
    memset(oldHash, 0xFF, (size_t)oldHashCapacity * sizeof(uint32_t));
    const uint32_t mask = oldHashCapacity - 1;
    for (uint32_t i = 0; i < n; i++) {
        if (old[i].count == 0) { continue; }   /* a pair that did not touch */
        uint32_t h = hashPair(old[i].slotA, old[i].slotB) & mask;
        while (oldHash[h] != UINT32_MAX) { h = (h + 1) & mask; }
        oldHash[h] = i;
    }
}

/* Last step's manifold of the pair whose normal is closest to `normal` (a mesh pair has several). */
static const SManifold* findOld(const SManifold* old, uint32_t slotA, uint16_t genA, uint32_t slotB, uint16_t genB, V3 normal) {
    if (!oldHash) { return NULL; }
    const uint32_t mask = oldHashCapacity - 1;
    const SManifold* best = NULL;
    float bestDot = -2.0f;
    for (uint32_t h = hashPair(slotA, slotB) & mask; oldHash[h] != UINT32_MAX; h = (h + 1) & mask) {
        const SManifold* m = &old[oldHash[h]];
        if (m->slotA != slotA || m->slotB != slotB) { continue; }
        if (m->genA != genA || m->genB != genB) { return NULL; }
        const float d = v3Dot(m->normal, normal);
        if (d > bestDot) { bestDot = d; best = m; }
        if (m->sub == 0 && !m->multi) { break; }   /* a plain pair: the only one */
    }
    return best;
}

static bool reserveManifolds(int buffer, uint32_t n) {
    if (n <= manifoldCapacity[buffer]) { return true; }
    uint32_t cap = manifoldCapacity[buffer] ? manifoldCapacity[buffer] : 1024;
    while (cap < n) { cap *= 2; }
    SManifold* m = realloc(manifolds[buffer], (size_t)cap * sizeof(SManifold));
    if (!m) { return false; }
    manifolds[buffer] = m;
    manifoldCapacity[buffer] = cap;
    return true;
}

static void tangents(V3 n, V3* t1, V3* t2) {
    *t1 = v3Normalize(fabsf(n.x) < 0.57735f ? v3(0.0f, n.z, -n.y) : v3(n.y, -n.x, 0.0f));
    *t2 = v3Cross(n, *t1);
}

#define WARM_MATCH2 (0.04f * 0.04f)   /* a point within 4 cm of last step's (in either body's space) keeps its impulses */

/* Narrow phase, parallel: manifold k belongs to pair k (count 0 = not touching). Every block also lists its
   solver manifolds, its touching-but-idle ones and the islands it wakes; the lists are joined in block order. */
static uint32_t* candidates;     /* touching, no awake dynamic body (yet) */
static uint32_t  candidateCapacity;
static uint32_t* wakeScratch;
static uint32_t  wakeScratchCapacity;
static uint32_t* blockCounts;    /* per block: active, candidates, wakes, touching, trigger overlaps */
static uint32_t* triggerScratch; /* pairs where a trigger touches a body (joined: [0, triggerHits)) */
static uint32_t  triggerScratchCapacity, triggerHits;
static uint32_t  blockCountCapacity;

typedef struct { const SManifold* old; SManifold* out; float dt; } NarrowCtx;

static inline bool awakeDynamic(uint32_t i) { return dType[i] == VANILLA_PHYSICS_BODY_DYNAMIC && !dSleeping[i]; }

/* A touching manifold from the shapes' contact: material, tangents, last step's impulses (warm start). */
static void fillManifold(const NarrowCtx* c, SManifold* m, const CManifold* cm) {
    const uint32_t a = m->a, b = m->b;
    m->count = (uint16_t)cm->count;
    m->normal = cm->normal;
    tangents(cm->normal, &m->tangent1, &m->tangent2);
    m->friction = sqrtf(dFriction[a] * dFriction[b]);
    m->restitution = dRestitution[a] > dRestitution[b] ? dRestitution[a] : dRestitution[b];
    m->rolling = VANILLA_PHYSICS_ROLLING * maxF(dShape[a].radius, dShape[b].radius);
    m->rollingImpulse = v3(0.0f, 0.0f, 0.0f);

    m->approach = 0.0f;
    if (reportsContacts(a) || reportsContacts(b)) {   /* how fast they close, before this step's solve */
        for (uint32_t i = 0; i < cm->count; i++) {
            const V3 va = v3Add(dLinVel[a], v3Cross(dAngVel[a], v3Sub(cm->p[i].point, dPos[a])));
            const V3 vb = v3Add(dLinVel[b], v3Cross(dAngVel[b], v3Sub(cm->p[i].point, dPos[b])));
            m->approach = maxF(m->approach, -v3Dot(v3Sub(vb, va), cm->normal));
        }
    }

    const SManifold* prev = findOld(c->old, m->slotA, m->genA, m->slotB, m->genB, m->normal);
    if (prev && v3Dot(prev->normal, m->normal) < 0.95f) { prev = NULL; }   /* turned: start over */
    if (prev) { m->rollingImpulse = prev->rollingImpulse; }
    for (uint32_t i = 0; i < cm->count; i++) {
        SPoint* p = &m->p[i];
        memset(p, 0, sizeof(*p));
        p->localA = q4RotateInv(dRot[a], v3Sub(cm->p[i].point, dPos[a]));
        p->localB = q4RotateInv(dRot[b], v3Sub(cm->p[i].point, dPos[b]));
        p->separation = cm->p[i].separation;
        if (!prev) { continue; }
        /* the NEAREST old point within reach (a small face's points are closer than WARM_MATCH apart: the first
           one in reach could be a neighbour's, and the impulses would swap between points every step) */
        const bool single = prev->count == 1 && cm->count == 1;
        int best = single ? 0 : -1;
        float bestD = WARM_MATCH2;
        for (uint32_t j = 0; j < prev->count && !single; j++) {
            const SPoint* q = &prev->p[j];
            const float d = minF(v3Len2(v3Sub(q->localA, p->localA)), v3Len2(v3Sub(q->localB, p->localB)));
            if (d < bestD) { bestD = d; best = (int)j; }
        }
        if (best >= 0) {
            const SPoint* q = &prev->p[best];
            p->normalImpulse = q->normalImpulse;
            p->tangentImpulse[0] = q->tangentImpulse[0];
            p->tangentImpulse[1] = q->tangentImpulse[1];
        }
    }
}

/* Per narrow-phase block: a mesh pair's 2nd..4th manifolds (joined after the pairs' own, in block order). */
typedef struct { SManifold* p; uint32_t count, capacity; } ExtraOut;
static ExtraOut* extraOut;
static uint32_t  extraOutCapacity;

static void collidePair(const NarrowCtx* c, uint32_t k, SManifold* m) {
    uint32_t sa = pairs[k].a, sb = pairs[k].b;
    if (sa > sb) { const uint32_t t = sa; sa = sb; sb = t; }   /* one orientation per pair, every step */
    const uint32_t a = slotDense[sa], b = slotDense[sb];
    m->a = a; m->b = b;
    m->slotA = sa; m->slotB = sb;
    m->genA = slotGen[sa]; m->genB = slotGen[sb];
    m->sub = 0;
    m->multi = 0;
    if (isTrigger(a) || isTrigger(b)) {   /* no contact: only whether they touch (jobNarrow lists it) */
        const PProxy pa = { &dShape[a], dPos[a], dRot[a] }, pb = { &dShape[b], dPos[b], dRot[b] };
        m->count = 0;
        m->restitution = shapeOverlap(&pa, &pb) ? 1.0f : 0.0f;   /* reused as the overlap flag */
        return;
    }
    const float approach = v3Len(v3Sub(dLinVel[b], dLinVel[a])) * c->dt;
    const float margin = VANILLA_PHYSICS_SPECULATIVE + (approach < 4.0f ? approach : 4.0f);
    const bool meshA = dShape[a].type == VANILLA_PHYSICS_SHAPE_MESH, meshB = dShape[b].type == VANILLA_PHYSICS_SHAPE_MESH;
    if (meshA || meshB) {
        m->count = 0;
        m->restitution = 0.0f;
        if (meshA && meshB) { return; }
        CManifold cms[CONTACT_MAX_MANIFOLDS];
        const uint32_t n = meshB ? collideMesh(&dShape[a], dPos[a], dRot[a], &dShape[b], dPos[b], dRot[b], margin, cms)
                                 : collideMesh(&dShape[b], dPos[b], dRot[b], &dShape[a], dPos[a], dRot[a], margin, cms);
        if (n == 0) { return; }
        if (meshA) { for (uint32_t i = 0; i < n; i++) { cms[i].normal = v3Neg(cms[i].normal); } }   /* from A to B */
        m->multi = 1;
        fillManifold(c, m, &cms[0]);
        ExtraOut* x = &extraOut[k / NARROW_GRAIN];
        for (uint32_t i = 1; i < n; i++) {
            if (x->count == x->capacity) {
                const uint32_t cap = x->capacity ? x->capacity * 2 : 16;
                SManifold* grown = realloc(x->p, (size_t)cap * sizeof(SManifold));
                if (!grown) { break; }
                x->p = grown;
                x->capacity = cap;
            }
            SManifold* e = &x->p[x->count++];
            *e = *m;
            e->sub = (uint8_t)i;
            fillManifold(c, e, &cms[i]);
        }
        return;
    }
    CManifold cm;
    m->count = (uint16_t)collideShapes(&dShape[a], dPos[a], dRot[a], &dShape[b], dPos[b], dRot[b], margin, &cm);
    if (m->count == 0) { return; }
    fillManifold(c, m, &cm);
}

static void jobNarrow(void* ctx, uint32_t begin, uint32_t end) {
    const NarrowCtx* c = ctx;
    uint32_t nActive = 0, nCand = 0, nWake = 0, nTouch = 0, nTrig = 0;
    for (uint32_t k = begin; k < end; k++) {
        SManifold* m = &c->out[k];
        collidePair(c, k, m);
        if (m->count == 0) {
            if ((isTrigger(m->a) || isTrigger(m->b)) && m->restitution == 1.0f) { triggerScratch[begin + nTrig++] = k; }   /* set only for triggers */
            continue;
        }
        nTouch++;
        const uint32_t a = m->a, b = m->b;
        /* an awake dynamic body / a moving kinematic one touching a sleeper wakes its island */
        if (dSleeping[a] || dSleeping[b]) {
            const uint32_t sleeper = dSleeping[a] ? a : b, other = dSleeping[a] ? b : a;
            if (dType[other] == VANILLA_PHYSICS_BODY_DYNAMIC || v3Len2(dLinVel[other]) > 0.0f || v3Len2(dAngVel[other]) > 0.0f) {
                wakeScratch[begin + nWake++] = slotIsland[dSlot[sleeper]];
            }
        }
        if (awakeDynamic(a) || awakeDynamic(b)) { active[begin + nActive++] = k; }
        else { candidates[begin + nCand++] = k; }
    }
    uint32_t* counts = &blockCounts[(size_t)(begin / NARROW_GRAIN) * 5];
    counts[0] = nActive; counts[1] = nCand; counts[2] = nWake; counts[3] = nTouch; counts[4] = nTrig;
}

static uint32_t touchingCount;

static void narrowPhase(float dt) {
    const int oldBuffer = currentManifolds;
    currentManifolds ^= 1;
    const SManifold* old = manifolds[oldBuffer];
    buildOldHash(old, manifoldCount[oldBuffer]);

    const int cur = currentManifolds;
    manifoldCount[cur] = 0;
    activeCount = 0;
    wakeCount = 0;
    touchingCount = 0;
    const uint32_t blocks = jobsBlocks(pairCount, NARROW_GRAIN);
    if (!reserveManifolds(cur, pairCount) || !growArray(&active, &activeCapacity, pairCount) ||
        !growArray(&candidates, &candidateCapacity, pairCount) || !growArray(&wakeScratch, &wakeScratchCapacity, pairCount) ||
        !growArray(&triggerScratch, &triggerScratchCapacity, pairCount) ||
        !growArray(&blockCounts, &blockCountCapacity, blocks * 5)) { return; }
    if (blocks > extraOutCapacity) {
        ExtraOut* grown = realloc(extraOut, (size_t)blocks * sizeof(ExtraOut));
        if (!grown) { return; }
        memset(&grown[extraOutCapacity], 0, (size_t)(blocks - extraOutCapacity) * sizeof(ExtraOut));
        extraOut = grown;
        extraOutCapacity = blocks;
    }
    for (uint32_t bl = 0; bl < blocks; bl++) { extraOut[bl].count = 0; }

    NarrowCtx c = { old, manifolds[cur], dt };
    jobsFor(pairCount, NARROW_GRAIN, jobNarrow, &c);
    manifoldCount[cur] = pairCount;

    /* join the blocks' lists in block order (each list only moves towards the front: memmove is safe) */
    uint32_t nCand = 0;
    triggerHits = 0;
    for (uint32_t bl = 0; bl < blocks; bl++) {
        const uint32_t* counts = &blockCounts[(size_t)bl * 5];
        memmove(&triggerScratch[triggerHits], &triggerScratch[bl * NARROW_GRAIN], (size_t)counts[4] * sizeof(uint32_t));
        triggerHits += counts[4];
        const uint32_t begin = bl * NARROW_GRAIN;
        memmove(&active[activeCount], &active[begin], (size_t)counts[0] * sizeof(uint32_t));
        memmove(&candidates[nCand], &candidates[begin], (size_t)counts[1] * sizeof(uint32_t));
        if (counts[2] > 0 && growArray(&wakeList, &wakeCapacity, wakeCount + counts[2])) {
            memcpy(&wakeList[wakeCount], &wakeScratch[begin], (size_t)counts[2] * sizeof(uint32_t));
            wakeCount += counts[2];
        }
        activeCount += counts[0];
        nCand += counts[1];
        touchingCount += counts[3];
    }

    /* mesh pairs' further manifolds, after the pairs' own (block order: the same for any thread count) */
    uint32_t extras = 0;
    for (uint32_t bl = 0; bl < blocks; bl++) { extras += extraOut[bl].count; }
    if (extras > 0 && reserveManifolds(cur, pairCount + extras) && growArray(&active, &activeCapacity, activeCount + extras) &&
        growArray(&candidates, &candidateCapacity, nCand + extras)) {
        SManifold* dst = manifolds[cur];
        for (uint32_t bl = 0; bl < blocks; bl++) {
            for (uint32_t e = 0; e < extraOut[bl].count; e++) {
                const uint32_t k = manifoldCount[cur]++;
                dst[k] = extraOut[bl].p[e];
                touchingCount++;
                if (awakeDynamic(dst[k].a) || awakeDynamic(dst[k].b)) { active[activeCount++] = k; }
                else { candidates[nCand++] = k; }
            }
        }
    }
    const uint32_t restoredBegin = manifoldCount[cur];

    for (uint32_t k = 0; k < wakeCount; k++) { wakeIsland(wakeList[k]); }   /* their stored contacts join this step */
    SManifold* out = manifolds[cur];
    if (!growArray(&active, &activeCapacity, manifoldCount[cur])) { return; }
    if (wakeCount > 0) {
        for (uint32_t k = 0; k < nCand; k++) {   /* e.g. a resting kinematic touching a body that just woke */
            const SManifold* m = &out[candidates[k]];
            if (awakeDynamic(m->a) || awakeDynamic(m->b)) { active[activeCount++] = candidates[k]; }
        }
        for (uint32_t k = restoredBegin; k < manifoldCount[cur]; k++) {   /* restored from the woken islands */
            if (awakeDynamic(out[k].a) || awakeDynamic(out[k].b)) { active[activeCount++] = k; touchingCount++; }
        }
    }
}

/* ---------------------------------------------------------------- triggers */

/* Overlaps now, sorted by (trigger slot, other slot); last step's list -> BEGIN / END events. */
typedef struct {
    uint64_t key;
    BodyID trigger, other;
    uint64_t triggerUser, otherUser;
} Overlap;
static Overlap* overlaps[2];
static uint32_t overlapCount[2], overlapCapacity[2];
static int      currentOverlaps;
static VANILLA_PHYSICS_TriggerEvent* events;      /* since the last getTriggerEvents */
static uint32_t eventCount, eventCapacity;
static VANILLA_PHYSICS_TriggerEvent* eventsOut;   /* handed out by the last getTriggerEvents */
static uint32_t eventsOutCapacity;

static bool growBytes(void** array, uint32_t* capacity, uint32_t need, size_t size) {
    if (need <= *capacity) { return true; }
    uint32_t cap = *capacity ? *capacity : 256;
    while (cap < need) { cap *= 2; }
    void* a = realloc(*array, (size_t)cap * size);
    if (!a) { return false; }
    *array = a;
    *capacity = cap;
    return true;
}

#define EVENT_LIMIT (1u << 20)   /* nobody reads them (no game code asks): stop collecting */

static Overlap* overlapNow;       /* this step's, before the merge */
static uint32_t overlapNowCapacity;

static void pushEvent(const Overlap* o, uint32_t type) {
    if (eventCount >= EVENT_LIMIT || !growBytes((void**)&events, &eventCapacity, eventCount + 1, sizeof(*events))) { return; }
    events[eventCount++] = (VANILLA_PHYSICS_TriggerEvent){ o->trigger, o->other, o->triggerUser, o->otherUser, type };
}

static int overlapOrder(const void* x, const void* y) {
    const uint64_t a = ((const Overlap*)x)->key, b = ((const Overlap*)y)->key;
    return a < b ? -1 : a > b;
}

static inline bool bodyAlive(BodyID id) { return id.slot < slotHigh && slotGen[id.slot] == id.generation; }

static void updateTriggers(void) {
    const int oldList = currentOverlaps, cur = currentOverlaps ^ 1;
    const Overlap* old = overlaps[oldList];
    const uint32_t oldCount = overlapCount[oldList];
    if (triggerHits == 0 && oldCount == 0) { return; }

    /* this step's overlaps, sorted */
    if (!growBytes((void**)&overlapNow, &overlapNowCapacity, triggerHits, sizeof(Overlap))) { return; }
    Overlap* now = overlapNow;
    const SManifold* ms = manifolds[currentManifolds];
    for (uint32_t k = 0; k < triggerHits; k++) {
        const SManifold* m = &ms[triggerScratch[k]];
        const bool ta = isTrigger(m->a);
        const uint32_t t = ta ? m->a : m->b, o = ta ? m->b : m->a;
        Overlap* e = &now[k];
        e->trigger = (BodyID){ dSlot[t], slotGen[dSlot[t]] };
        e->other = (BodyID){ dSlot[o], slotGen[dSlot[o]] };
        e->key = ((uint64_t)e->trigger.slot << 32) | e->other.slot;
        e->triggerUser = dUser[t];
        e->otherUser = dUser[o];
    }
    if (triggerHits > 1) { qsort(now, triggerHits, sizeof(Overlap), overlapOrder); }   /* keys are unique */

    /* merge with last step's */
    if (!growBytes((void**)&overlaps[cur], &overlapCapacity[cur], triggerHits + oldCount, sizeof(Overlap))) { return; }
    Overlap* out = overlaps[cur];
    uint32_t n = 0, i = 0, j = 0;
    while (i < oldCount || j < triggerHits) {
        if (j >= triggerHits || (i < oldCount && old[i].key < now[j].key)) {
            const Overlap* o = &old[i++];
            /* not seen this step: a body asleep in a static trigger was never paired (static and sleeping trees
               are not walked against each other): still inside */
            const bool kept = bodyAlive(o->trigger) && bodyAlive(o->other) && isStatic(slotDense[o->trigger.slot]) && dSleeping[slotDense[o->other.slot]];
            if (kept) { out[n++] = *o; }
            else { pushEvent(o, VANILLA_PHYSICS_TRIGGER_END); }
        } else if (i >= oldCount || now[j].key < old[i].key) {
            pushEvent(&now[j], VANILLA_PHYSICS_TRIGGER_BEGIN);
            out[n++] = now[j++];
        } else {   /* same slots: the same bodies, unless a slot was reused */
            const Overlap* o = &old[i++];
            const Overlap* e = &now[j++];
            if (o->trigger.generation != e->trigger.generation || o->other.generation != e->other.generation) {
                pushEvent(o, VANILLA_PHYSICS_TRIGGER_END);
                pushEvent(e, VANILLA_PHYSICS_TRIGGER_BEGIN);
            }
            out[n++] = *e;
        }
    }
    overlapCount[cur] = n;
    currentOverlaps = cur;
}

/* ---------------------------------------------------------------- graph colouring */

/* Contacts of one colour share no dynamic body: a colour is solved in parallel, colours one after another.
   Colours are given in the active list's order (first colour free for both bodies): deterministic.
   Per dynamic body a mask of the colours it already has: the free colour is one bit search. */
_Static_assert(COLORS <= 32, "colour masks are 32 bits");
static uint32_t* colorMask;       /* per dense body, zero between steps */
static uint32_t* colorList;       /* active manifolds grouped by colour */
static uint32_t  colorListCapacity;
static uint8_t*  colorOf;         /* per active entry */
static uint32_t  colorOfCapacity;
static uint32_t* colorBodies;     /* per active entry: its two bodies if dynamic, else UINT32_MAX (the clear pass) */
static uint32_t  colorBodiesCapacity;
static uint32_t  colorStart[COLORS + 2];
/* Inside a colour the contacts are grouped by point count (group = colour * CONTACT_MAX_POINTS + count - 1): a
   bundle holds one count only, so the kernel touches no unused point (and every width solves each contact with
   exactly its own points: the same results). */
#define GROUPS ((COLORS + 1) * CONTACT_MAX_POINTS)
_Static_assert(GROUPS <= 256, "groups fit colorOf");
static uint32_t  groupStart[GROUPS + 1];

static void colorContacts(void) {
    const SManifold* ms = manifolds[currentManifolds];
    if (!growArray(&colorList, &colorListCapacity, activeCount) || !growArray(&colorBodies, &colorBodiesCapacity, 2 * activeCount)) { activeCount = 0; }
    if (activeCount > colorOfCapacity) {
        uint8_t* c = realloc(colorOf, activeCount);
        if (!c) { activeCount = 0; }
        else { colorOf = c; colorOfCapacity = activeCount; }
    }
    const uint32_t all = COLORS == 32 ? 0xFFFFFFFFu : (1u << COLORS) - 1u;
    uint32_t counts[GROUPS];
    memset(counts, 0, sizeof(counts));
    for (uint32_t k = 0; k < activeCount; k++) {
        const SManifold* m = &ms[active[k]];
        const uint32_t a = m->a, b = m->b;
        const bool da = dType[a] == VANILLA_PHYSICS_BODY_DYNAMIC, db = dType[b] == VANILLA_PHYSICS_BODY_DYNAMIC;
        const uint32_t used = (da ? colorMask[a] : 0u) | (db ? colorMask[b] : 0u);
        const uint32_t free = ~used & all;
        uint32_t c = COLORS;   /* overflow */
        if (free) {
            c = (uint32_t)__builtin_ctz(free);
            if (da) { colorMask[a] |= 1u << c; }
            if (db) { colorMask[b] |= 1u << c; }
        }
        const uint32_t points = m->count < 1 ? 1 : m->count > CONTACT_MAX_POINTS ? CONTACT_MAX_POINTS : m->count;
        const uint32_t g = c * CONTACT_MAX_POINTS + points - 1;
        colorOf[k] = (uint8_t)g;
        counts[g]++;
        colorBodies[2 * k] = da ? a : UINT32_MAX;
        colorBodies[2 * k + 1] = db ? b : UINT32_MAX;
    }
    groupStart[0] = 0;
    for (uint32_t g = 0; g < GROUPS; g++) { groupStart[g + 1] = groupStart[g] + counts[g]; }
    for (uint32_t c = 0; c <= COLORS + 1; c++) { colorStart[c] = groupStart[c * CONTACT_MAX_POINTS]; }
    uint32_t fill[GROUPS];
    memcpy(fill, groupStart, sizeof(fill));
    for (uint32_t k = 0; k < activeCount; k++) {
        colorList[fill[colorOf[k]]++] = active[k];
        const uint32_t a = colorBodies[2 * k], b = colorBodies[2 * k + 1];   /* clear for the next step */
        if (a != UINT32_MAX) { colorMask[a] = 0; }
        if (b != UINT32_MAX) { colorMask[b] = 0; }
    }
}

/* ---------------------------------------------------------------- solver */

/* The solver works on compact copies built every step after the narrow phase:
   - solver bodies (phys_solve.h): the bodies that move this step; index 0 is the still dummy of every static body.
     The substeps never touch the dense arrays, the poses go back once at the end.
   - bundles: the active contacts in colour order, W per bundle (the kernel's lanes; a colour's last bundle is
     padded, the overflow colour gets one contact per bundle). The kernel is chosen at start from what the CPU
     supports (AVX2: 8, SSE2: 4, else 1): every width gives the same results. */
#define SB_DYNAMIC 1u
#define SB_GRAVITY 2u
#define SB_FORCE   4u      /* dStepDv / dStepDw this step */
#define SB_CONST   8u      /* has a constant force: never sleeps */
#define SB_FREEZE_SHIFT 8  /* bits 8..13: VANILLA_PHYSICS_FREEZE_* */

static SolverBody* solverBodies;   /* [0] dummy, [1, solverCount] */
static uint32_t    solverCount;
static uint32_t*   solverOf;       /* per dense body: its solver body this step, 0 = none (static / asleep) */
static uint32_t*   solverBlocks;   /* per BODY_GRAIN block: how many, then where they start */
static uint32_t    solverBlockCapacity;

static const SolveKernel* kernel;
static uint32_t  simdWidth = 0;    /* setting: 0 = best the CPU has */
static void*     bundles;          /* aligned to 64 */
static size_t    bundleBytes;
static uint32_t* slotManifold;     /* per bundle slot: its manifold, UINT32_MAX = padding */
static uint32_t  slotCapacity;
static uint32_t  bundleStart[COLORS + 2];
static uint32_t  bundleCount;

static inline bool movesThisStep(uint32_t i) { return !isStatic(i) && !dSleeping[i]; }

static void jobSolverCount(void* ctx, uint32_t begin, uint32_t end) {
    (void)ctx;
    uint32_t n = 0;
    for (uint32_t i = begin; i < end; i++) { n += movesThisStep(i); }
    solverBlocks[begin / BODY_GRAIN] = n;
}

/* previous pose (interpolation), world inverse inertia, the solver body */
static void jobSolverFill(void* ctx, uint32_t begin, uint32_t end) {
    (void)ctx;
    uint32_t s = solverBlocks[begin / BODY_GRAIN];
    for (uint32_t i = begin; i < end; i++) {
        if (!movesThisStep(i)) { solverOf[i] = 0; continue; }
        dPrevPos[i] = dPos[i];
        dPrevRot[i] = dRot[i];
        const bool dynamic = dType[i] == VANILLA_PHYSICS_BODY_DYNAMIC;
        if (dynamic) { dInvIW[i] = bodyInvIW(i); }
        SolverBody* b = &solverBodies[s];
        b->v = dLinVel[i];
        b->invMass = dInvMass[i];
        b->w = dAngVel[i];
        b->flags = dynamic ? (SB_DYNAMIC | ((dFlags[i] & VANILLA_PHYSICS_BODY_NO_GRAVITY) ? 0u : SB_GRAVITY) | ((uint32_t)dFreeze[i] << SB_FREEZE_SHIFT)) : 0u;
        b->dp = v3(0.0f, 0.0f, 0.0f);
        b->dense = i;
        b->dq = q4Identity();
        solverOf[i] = s++;
    }
}

/* Block counts -> starts in block order: the same numbering for any thread count. */
static bool buildSolverBodies(void) {
    const uint32_t blocks = jobsBlocks(count, BODY_GRAIN);
    if (!growArray(&solverBlocks, &solverBlockCapacity, blocks)) { solverCount = 0; return false; }
    jobsFor(count, BODY_GRAIN, jobSolverCount, NULL);
    uint32_t start = 1;
    for (uint32_t b = 0; b < blocks; b++) {
        const uint32_t n = solverBlocks[b];
        solverBlocks[b] = start;
        start += n;
    }
    solverCount = start - 1;
    jobsFor(count, BODY_GRAIN, jobSolverFill, NULL);
    return true;
}

static void prepareOne(SolverContact* c, const SManifold* m) {
    const uint32_t a = m->a, b = m->b;
    c->a = solverOf[a];
    c->b = solverOf[b];
    c->invMassA = dInvMass[a];
    c->invMassB = dInvMass[b];
    c->invIA = dInvIW[a];
    c->invIB = dInvIW[b];
    c->normal = m->normal;
    c->tangent1 = m->tangent1;
    c->tangent2 = m->tangent2;
    c->friction = m->friction;
    c->restitution = m->restitution;
    c->rolling = m->rolling;
    c->rollingImpulse = m->rollingImpulse;
    c->count = m->count;

    const SolverBody* A = &solverBodies[c->a];
    const SolverBody* B = &solverBodies[c->b];
    const float mA = c->invMassA, mB = c->invMassB;
    const Sym3* iA = &c->invIA;
    const Sym3* iB = &c->invIB;
    const V3 axes[3] = { m->normal, m->tangent1, m->tangent2 };
    for (uint32_t i = 0; i < m->count; i++) {
        SolverPoint* p = &c->p[i];
        const SPoint* q = &m->p[i];
        p->rA = q4Rotate(dRot[a], q->localA);
        p->rB = q4Rotate(dRot[b], q->localB);
        p->baseSeparation = q->separation - v3Dot(v3Sub(p->rB, p->rA), m->normal);
        p->normalImpulse = q->normalImpulse;
        p->tangentImpulse[0] = q->tangentImpulse[0];
        p->tangentImpulse[1] = q->tangentImpulse[1];
        p->maxNormalImpulse = 0.0f;
        float mass[3];
        for (int x = 0; x < 3; x++) {
            const V3 ra = v3Cross(p->rA, axes[x]), rb = v3Cross(p->rB, axes[x]);
            const float kk = mA + mB + v3Dot(ra, sym3Mul(iA, ra)) + v3Dot(rb, sym3Mul(iB, rb));
            mass[x] = kk > 0.0f ? 1.0f / kk : 0.0f;
        }
        p->normalMass = mass[0];
        p->tangentMass[0] = mass[1];
        p->tangentMass[1] = mass[2];
        const V3 dv = v3Sub(v3Add(B->v, v3Cross(B->w, p->rB)), v3Add(A->v, v3Cross(A->w, p->rA)));
        p->relativeVelocity = v3Dot(m->normal, dv);
    }
    const float kr = (iA->xx + iA->yy + iA->zz + iB->xx + iB->yy + iB->zz) / 3.0f;   /* isotropic estimate */
    c->rollingMass = kr > 0.0f ? 1.0f / kr : 0.0f;
}

/* Colour order -> bundles: colour c owns bundles [bundleStart[c], bundleStart[c + 1]). */
static bool layoutBundles(void) {
    const uint32_t W = kernel->width;
    bundleCount = 0;
    for (uint32_t c = 0; c <= COLORS; c++) {
        bundleStart[c] = bundleCount;
        for (uint32_t g = c * CONTACT_MAX_POINTS; g < (c + 1) * CONTACT_MAX_POINTS; g++) {
            const uint32_t n = groupStart[g + 1] - groupStart[g];
            bundleCount += c < COLORS ? (n + W - 1) / W : n;   /* overflow contacts share bodies: one per bundle */
        }
    }
    bundleStart[COLORS + 1] = bundleCount;
    const size_t bytes = (size_t)bundleCount * kernel->bundleSize;
    if (bytes > bundleBytes) {
        size_t cap = bundleBytes ? bundleBytes : (size_t)64 * 1024;
        while (cap < bytes) { cap *= 2; }
        void* b = aligned_alloc(64, cap);
        if (!b) { return false; }
        free(bundles);
        bundles = b;
        bundleBytes = cap;
    }
    if (!growArray(&slotManifold, &slotCapacity, bundleCount * W)) { return false; }
    for (uint32_t s = 0; s < bundleCount * W; s++) { slotManifold[s] = UINT32_MAX; }
    for (uint32_t c = 0; c <= COLORS; c++) {
        uint32_t base = bundleStart[c] * W;
        for (uint32_t g = c * CONTACT_MAX_POINTS; g < (c + 1) * CONTACT_MAX_POINTS; g++) {
            const uint32_t first = groupStart[g], n = groupStart[g + 1] - first;
            for (uint32_t k = 0; k < n; k++) { slotManifold[base + (c < COLORS ? k : k * W)] = colorList[first + k]; }
            base += (c < COLORS ? (n + W - 1) / W : n) * W;
        }
    }
    return true;
}

static void jobPrepare(void* ctx, uint32_t begin, uint32_t end) {   /* bundles [begin, end) */
    (void)ctx;
    const SManifold* ms = manifolds[currentManifolds];
    const uint32_t W = kernel->width;
    SolverContact c;
    for (uint32_t s = begin * W; s < end * W; s++) {
        const uint32_t m = slotManifold[s];
        if (m == UINT32_MAX) { kernel->pack(bundles, s, NULL); continue; }
        prepareOne(&c, &ms[m]);
        kernel->pack(bundles, s, &c);
    }
}

typedef struct { uint32_t first; SolveParams params; } SolveCtx;

static void jobSolve(void* ctx, uint32_t begin, uint32_t end) {
    const SolveCtx* c = ctx;
    kernel->solve(bundles, c->first + begin, c->first + end, &c->params, solverBodies);
}

/* One Gauss-Seidel sweep: colour by colour (each in parallel), the overflow colour alone, in order. */
static void solveStage(SolveParams params) {
    const uint32_t grain = SOLVE_GRAIN / kernel->width > 0 ? SOLVE_GRAIN / kernel->width : 1;
    for (uint32_t c = 0; c <= COLORS; c++) {
        const uint32_t n = bundleStart[c + 1] - bundleStart[c];
        if (n == 0) { continue; }
        SolveCtx ctx = { bundleStart[c], params };
        jobsFor(n, c < COLORS ? grain : n, jobSolve, &ctx);
    }
}

static void jobStoreImpulses(void* ctx, uint32_t begin, uint32_t end) {   /* for the next step's warm start */
    (void)ctx;
    SManifold* ms = manifolds[currentManifolds];
    const uint32_t W = kernel->width;
    SolverContact c;
    for (uint32_t s = begin * W; s < end * W; s++) {
        if (slotManifold[s] == UINT32_MAX) { continue; }
        SManifold* m = &ms[slotManifold[s]];
        kernel->unpack(bundles, s, &c);
        for (uint32_t i = 0; i < m->count; i++) {
            m->p[i].normalImpulse = c.p[i].normalImpulse;
            m->p[i].tangentImpulse[0] = c.p[i].tangentImpulse[0];
            m->p[i].tangentImpulse[1] = c.p[i].tangentImpulse[1];
        }
        m->rollingImpulse = c.rollingImpulse;
    }
}

/* ---------------------------------------------------------------- contact events */

/* Touching pairs where a body reports contacts, sorted by (slotA, slotB); last step's list -> BEGIN / END. */
typedef struct {
    uint64_t key;
    BodyID a, b;
    uint64_t userA, userB;
    V3 point, normal;
    float approach, impulse;
    uint32_t sub;            /* which manifold of a mesh pair (sorting only) */
    bool start;              /* touching by the strict rule (may BEGIN); else only close enough to stay touching */
} Touch;

static Touch*   touches[2];
static uint32_t touchCount[2], touchCapacity[2];
static int      currentTouches;
static Touch*   touchNow;
static uint32_t touchNowCapacity;
static VANILLA_PHYSICS_ContactEvent* contactEvents;      /* since the last getContactEvents */
static uint32_t contactEventCount, contactEventCapacity;
static VANILLA_PHYSICS_ContactEvent* contactEventsOut;   /* handed out by the last getContactEvents */
static uint32_t contactEventsOutCapacity;
static uint32_t eventBodyCount;   /* bodies with CONTACT_EVENTS: none -> the step skips all of this */
static uint32_t bulletCount;      /* bodies with BULLET: none -> continuous pass 2 is skipped */

static void pushContactEvent(const Touch* t, uint32_t type) {
    if (contactEventCount >= EVENT_LIMIT || !growBytes((void**)&contactEvents, &contactEventCapacity, contactEventCount + 1, sizeof(*contactEvents))) { return; }
    VANILLA_PHYSICS_ContactEvent* e = &contactEvents[contactEventCount++];
    e->a = t->a;
    e->b = t->b;
    e->userDataA = t->userA;
    e->userDataB = t->userB;
    e->type = type;
    v3ToArray(t->point, e->point);
    v3ToArray(t->normal, e->normal);
    e->approachSpeed = type == VANILLA_PHYSICS_CONTACT_BEGIN ? t->approach : 0.0f;
    e->impulse = type == VANILLA_PHYSICS_CONTACT_BEGIN ? t->impulse : 0.0f;
}

static int touchOrder(const void* x, const void* y) {
    const Touch* a = x;
    const Touch* b = y;
    if (a->key != b->key) { return a->key < b->key ? -1 : 1; }
    return a->sub < b->sub ? -1 : a->sub > b->sub;
}

/* asleep or static: a pair of such bodies is not paired any more, yet still touches */
static inline bool restsUnpaired(uint32_t i) { return dSleeping[i] || isStatic(i); }

/* After the solve (impulses known) and the sleep update. Serial, manifold order: deterministic. */
static void updateContacts(void) {
    const int oldList = currentTouches, cur = currentTouches ^ 1;
    const Touch* old = touches[oldList];
    const uint32_t oldCount = touchCount[oldList];
    if (eventBodyCount == 0 && oldCount == 0) { return; }

    uint32_t n = 0;
    const SManifold* ms = manifolds[currentManifolds];
    const uint32_t mc = manifoldCount[currentManifolds];
    if (eventBodyCount > 0 && growBytes((void**)&touchNow, &touchNowCapacity, mc, sizeof(Touch))) {
        for (uint32_t k = 0; k < mc; k++) {
            const SManifold* m = &ms[k];
            if (m->count == 0 || (!reportsContacts(m->a) && !reportsContacts(m->b))) { continue; }
            float strongest = -1.0f;
            uint32_t best = 0;
            bool start = false, hold = false;   /* hysteresis: BEGIN needs a push or < SLOP, staying needs < HOLD */
            for (uint32_t i = 0; i < m->count; i++) {
                const SPoint* q = &m->p[i];
                if (q->normalImpulse > 0.0f || q->separation < VANILLA_PHYSICS_CONTACT_SLOP) { start = true; }
                if (q->separation < VANILLA_PHYSICS_CONTACT_HOLD) { hold = true; }
                if (q->normalImpulse > strongest) { strongest = q->normalImpulse; best = i; }
            }
            if (!start && !hold) { continue; }
            Touch* t = &touchNow[n++];
            t->key = ((uint64_t)m->slotA << 32) | m->slotB;
            t->sub = m->sub;
            t->a = (BodyID){ m->slotA, m->genA };
            t->b = (BodyID){ m->slotB, m->genB };
            t->userA = dUser[m->a];
            t->userB = dUser[m->b];
            t->point = v3Add(dPos[m->a], q4Rotate(dRot[m->a], m->p[best].localA));
            t->normal = m->normal;
            t->approach = m->approach;
            /* impact impulse = what stops the approach (inelastic): approach x the pair's reduced mass. The solver's
               stored impulses are what is left per substep at the end of the step, not the impact. */
            const float invMass = dInvMass[m->a] + dInvMass[m->b];
            t->impulse = invMass > 0.0f ? m->approach / invMass : 0.0f;
            t->start = start;
        }
        if (n > 1) { qsort(touchNow, n, sizeof(Touch), touchOrder); }
        uint32_t w = 0;   /* a mesh pair's manifolds -> one: the strongest, fastest approach of any */
        for (uint32_t r = 0; r < n; r++) {
            if (w > 0 && touchNow[w - 1].key == touchNow[r].key) {
                Touch* kept = &touchNow[w - 1];
                const float approach = maxF(kept->approach, touchNow[r].approach);
                const bool start = kept->start || touchNow[r].start;
                if (touchNow[r].impulse > kept->impulse) { *kept = touchNow[r]; }
                kept->approach = approach;
                kept->start = start;
                continue;
            }
            touchNow[w++] = touchNow[r];
        }
        n = w;
    }

    if (!growBytes((void**)&touches[cur], &touchCapacity[cur], n + oldCount, sizeof(Touch))) { return; }
    Touch* out = touches[cur];
    uint32_t o = 0, i = 0, j = 0;
    while (i < oldCount || j < n) {
        if (j >= n || (i < oldCount && old[i].key < touchNow[j].key)) {
            const Touch* t = &old[i++];
            bool kept = bodyAlive(t->a) && bodyAlive(t->b);
            if (kept) {
                const uint32_t a = slotDense[t->a.slot], b = slotDense[t->b.slot];
                kept = (reportsContacts(a) || reportsContacts(b)) && restsUnpaired(a) && restsUnpaired(b);
            }
            if (kept) { out[o++] = *t; }
            else { pushContactEvent(t, VANILLA_PHYSICS_CONTACT_END); }
        } else if (i >= oldCount || touchNow[j].key < old[i].key) {
            if (!touchNow[j].start) { j++; continue; }   /* only near: not a touch yet */
            pushContactEvent(&touchNow[j], VANILLA_PHYSICS_CONTACT_BEGIN);
            out[o++] = touchNow[j++];
        } else {   /* same slots: the same bodies, unless a slot was reused */
            const Touch* t = &old[i++];
            const Touch* e = &touchNow[j++];
            if (t->a.generation != e->a.generation || t->b.generation != e->b.generation) {
                pushContactEvent(t, VANILLA_PHYSICS_CONTACT_END);
                if (!e->start) { continue; }
                pushContactEvent(e, VANILLA_PHYSICS_CONTACT_BEGIN);
            }
            out[o++] = *e;
        }
    }
    touchCount[cur] = o;
    currentTouches = cur;
}

/* ---------------------------------------------------------------- per-body loops (solver bodies) */

typedef struct { float h; } BodyCtx;

static void jobVelocities(void* ctx, uint32_t begin, uint32_t end) {
    const float h = ((const BodyCtx*)ctx)->h;
    const V3 g = v3Mul(gravity, h);
    SolverBody* sb = solverBodies + 1;
    for (uint32_t k = begin; k < end; k++) {
        SolverBody* b = &sb[k];
        if (!(b->flags & SB_DYNAMIC)) { continue; }
        const uint32_t i = b->dense;
        if (b->flags & SB_GRAVITY) { b->v = v3Add(b->v, g); }
        if (b->flags & SB_FORCE) { b->v = v3Add(b->v, dStepDv[i]); b->w = v3Add(b->w, dStepDw[i]); }
        if (dLinDamp[i] != 0.0f) { b->v = v3Mul(b->v, 1.0f / (1.0f + h * dLinDamp[i])); }
        b->w = v3Mul(b->w, 1.0f / (1.0f + h * dAngDamp[i]));
        if (b->flags >> SB_FREEZE_SHIFT) { freezeVelocity(b->flags >> SB_FREEZE_SHIFT, &b->v, &b->w); }
    }
}

static void jobPositions(void* ctx, uint32_t begin, uint32_t end) {
    const float h = ((const BodyCtx*)ctx)->h;
    const float maxTurn = 0.25f * 3.14159265f;   /* per substep: faster spins are clamped (stability) */
    SolverBody* sb = solverBodies + 1;
    for (uint32_t k = begin; k < end; k++) {
        SolverBody* b = &sb[k];
        if (b->flags >> SB_FREEZE_SHIFT) { freezeVelocity(b->flags >> SB_FREEZE_SHIFT, &b->v, &b->w); }   /* contacts pushed along a frozen axis */
        V3 w = b->w;
        const float w2 = v3Len2(w);
        if (w2 * h * h > maxTurn * maxTurn) { w = v3Mul(w, maxTurn / (sqrtf(w2) * h)); b->w = w; }
        b->dp = v3MulAdd(b->dp, b->v, h);
        if (w2 != 0.0f) { b->dq = q4Integrate(b->dq, w, h); }
    }
}

/* the step's motion back into the dense arrays, new bounds */
static void jobFinish(void* ctx, uint32_t begin, uint32_t end) {
    (void)ctx;
    const SolverBody* sb = solverBodies + 1;
    for (uint32_t k = begin; k < end; k++) {
        const SolverBody* b = &sb[k];
        const uint32_t i = b->dense;
        dPos[i] = v3Add(dPos[i], b->dp);
        if (b->dq.x != 0.0f || b->dq.y != 0.0f || b->dq.z != 0.0f || b->dq.w != 1.0f) { dRot[i] = q4Normalize(q4Mul(b->dq, dRot[i])); }
        dLinVel[i] = b->v;
        dAngVel[i] = b->w;
        if (b->flags >> SB_FREEZE_SHIFT) { freezeVelocity(b->flags >> SB_FREEZE_SHIFT, &dLinVel[i], &dAngVel[i]); }   /* restitution */
        dBox[i] = bodyBounds(i);
    }
}

/* This step's share of the forces (serial, forceList order). The pending impulse stands for sCover seconds of real
   time from the simulation's present on; a step takes the part of its dt (all of it when sCover <= dt), so a force
   given every frame acts exactly force x dt per step, whatever the frame rate. A constant force acts for the whole
   step. Velocity change per substep -> dStepDv / dStepDw. */
static void prepareForces(float dt) {
    const float perSub = 1.0f / (float)VANILLA_PHYSICS_SOLVER_SUBSTEPS;
    for (uint32_t f = 0; f < forceCount; f++) {
        const uint32_t slot = forceSlot[f];
        if (slotGen[slot] != forceGen[f]) { continue; }
        const uint32_t i = slotDense[slot];
        const uint32_t k = solverOf[i];
        if (k == 0 || !(solverBodies[k].flags & SB_DYNAMIC)) { continue; }   /* asleep: woken by the API, so none */
        V3 j = v3(0.0f, 0.0f, 0.0f), ja = j;
        if (sCover[slot] > 0.0f) {
            if (sCover[slot] <= dt) {
                j = sImpulse[slot]; ja = sAngImpulse[slot];
                sImpulse[slot] = sAngImpulse[slot] = v3(0.0f, 0.0f, 0.0f);
                sCover[slot] = 0.0f;
            } else {
                const float share = dt / sCover[slot];
                j = v3Mul(sImpulse[slot], share); ja = v3Mul(sAngImpulse[slot], share);
                sImpulse[slot] = v3Sub(sImpulse[slot], j);
                sAngImpulse[slot] = v3Sub(sAngImpulse[slot], ja);
                sCover[slot] -= dt;
            }
        }
        V3 lin = j, ang = ja;
        if (sForceState[slot] & FORCE_CONST) {
            lin = v3MulAdd(lin, sConstForce[slot], dt);
            ang = v3MulAdd(ang, sConstTorque[slot], dt);
            solverBodies[k].flags |= SB_CONST;
        }
        dStepDv[i] = v3Mul(lin, dInvMass[i] * perSub);
        dStepDw[i] = v3Mul(sym3Mul(&dInvIW[i], ang), perSub);
        solverBodies[k].flags |= SB_FORCE;
    }
}

/* Islands of touching awake dynamic bodies; an island whose bodies were all slow for TIME_TO_SLEEP sleeps. */
#include "phys_joint.inc"

static void updateSleep(float dt) {
    const float lin2 = VANILLA_PHYSICS_SLEEP_LINEAR * VANILLA_PHYSICS_SLEEP_LINEAR;
    const float ang2 = VANILLA_PHYSICS_SLEEP_ANGULAR * VANILLA_PHYSICS_SLEEP_ANGULAR;
    bool any = false;
    for (uint32_t k = 1; k <= solverCount; k++) {   /* the bodies that moved this step, dense order */
        const uint32_t i = solverBodies[k].dense;
        if (!(solverBodies[k].flags & SB_DYNAMIC)) { continue; }
        ufParent[i] = i;
        dSleepTime[i] = (isTrigger(i) || (solverBodies[k].flags & SB_CONST) || v3Len2(dLinVel[i]) > lin2 || v3Len2(dAngVel[i]) > ang2) ? 0.0f : dSleepTime[i] + dt;
        if (dSleepTime[i] >= VANILLA_PHYSICS_TIME_TO_SLEEP) { any = true; }
    }
    if (!any) { return; }

    const SManifold* ms = manifolds[currentManifolds];
    for (uint32_t k = 0; k < activeCount; k++) {
        const SManifold* m = &ms[active[k]];
        const uint32_t a = m->a, b = m->b;
        const bool dynA = dType[a] == VANILLA_PHYSICS_BODY_DYNAMIC, dynB = dType[b] == VANILLA_PHYSICS_BODY_DYNAMIC;
        if (dynA && dynB) {
            const uint32_t ra = ufFind(a), rb = ufFind(b);
            if (ra != rb) { if (ra < rb) { ufParent[rb] = ra; } else { ufParent[ra] = rb; } }
        } else {   /* on a moving kinematic body: stays awake */
            const uint32_t k2 = dynA ? b : a, d = dynA ? a : b;
            if (dType[k2] == VANILLA_PHYSICS_BODY_KINEMATIC && (v3Len2(dLinVel[k2]) > 0.0f || v3Len2(dAngVel[k2]) > 0.0f)) { dSleepTime[d] = 0.0f; }
        }
    }
    if (jointLive > 0) { jointsUnion(); }
    for (uint32_t k = 1; k <= solverCount; k++) {   /* the bodies that moved this step, dense order */
        const uint32_t i = solverBodies[k].dense;
        if (!(solverBodies[k].flags & SB_DYNAMIC)) { continue; }
        ufSleep[i] = INFINITY;
        rootIsland[i] = NO_ISLAND;
    }
    for (uint32_t k = 1; k <= solverCount; k++) {   /* the bodies that moved this step, dense order */
        const uint32_t i = solverBodies[k].dense;
        if (!(solverBodies[k].flags & SB_DYNAMIC)) { continue; }
        const uint32_t r = ufFind(i);
        if (dSleepTime[i] < ufSleep[r]) { ufSleep[r] = dSleepTime[i]; }
    }
    for (uint32_t k = 1; k <= solverCount; k++) {   /* the bodies that moved this step, dense order */
        const uint32_t i = solverBodies[k].dense;
        if (!(solverBodies[k].flags & SB_DYNAMIC)) { continue; }
        const uint32_t r = ufFind(i);
        if (ufSleep[r] < VANILLA_PHYSICS_TIME_TO_SLEEP) { continue; }
        if (rootIsland[r] == NO_ISLAND) {
            const uint32_t id = islandFreeCount > 0 ? islandFree[--islandFreeCount] : islandHigh++;
            islandHead[id] = NO_ISLAND;
            islandManifolds[id] = NO_ISLAND;
            rootIsland[r] = id;
        }
        const uint32_t id = rootIsland[r], slot = dSlot[i];
        slotIsland[slot] = id;
        slotIslandNext[slot] = islandHead[id];
        islandHead[id] = slot;
        dSleeping[i] = 1;
        dReported[i] = 0;
        dLinVel[i] = v3(0.0f, 0.0f, 0.0f);
        dAngVel[i] = v3(0.0f, 0.0f, 0.0f);
        dPrevPos[i] = dPos[i];   /* drawn exactly where it sleeps */
        dPrevRot[i] = dRot[i];
        dBox[i] = bodyBounds(i);
        sleepingCount++;
        sleepDirty = true;
    }

    /* the new sleepers' contacts go to their island (kinematic ones are remade by the pair search every step) */
    for (uint32_t k = 0; k < activeCount; k++) {
        const SManifold* m = &ms[active[k]];
        const uint32_t a = m->a, b = m->b;
        if (dType[a] == VANILLA_PHYSICS_BODY_KINEMATIC || dType[b] == VANILLA_PHYSICS_BODY_KINEMATIC) { continue; }
        const uint32_t d = dType[a] == VANILLA_PHYSICS_BODY_DYNAMIC ? a : b;
        if (!dSleeping[d]) { continue; }
        const uint32_t node = storeAlloc();
        if (node == NO_ISLAND) { continue; }   /* out of memory: it is just remade on waking */
        const uint32_t id = slotIsland[dSlot[d]];
        store[node].m = *m;
        store[node].next = islandManifolds[id];
        islandManifolds[id] = node;
    }
}

static void continuousStep(void);

static void step(void) {
    const double t0 = nowMs();
    const float dt = (float)stepTime;
    const int substeps = VANILLA_PHYSICS_SOLVER_SUBSTEPS;
    const float h = dt / (float)substeps, invH = 1.0f / h;
    const BodyCtx bc = { h };

    jointsWake();   /* before the trees: what wakes is moving this step */
    if (staticDirty) { buildStatic(); }
    if (sleepDirty) { buildSleep(); }
    buildMoving();
    findPairs();
    const double t1 = nowMs();
    narrowPhase(dt);
    updateTriggers();
    const double t2 = nowMs();

    /* the bodies that move this step (the narrow phase has woken what it touches), contacts in colour order */
    if (!buildSolverBodies()) { activeCount = 0; }
    prepareForces(dt);
    colorContacts();
    if (!layoutBundles()) { bundleCount = 0; memset(bundleStart, 0, sizeof(bundleStart)); }
    const uint32_t bundleGrain = SOLVE_GRAIN / kernel->width > 0 ? SOLVE_GRAIN / kernel->width : 1;
    jobsFor(bundleCount, bundleGrain, jobPrepare, NULL);

    /* soft contact: a damped spring of CONTACT_HERTZ, as stiff as the substep allows */
    const float hertz = minF(VANILLA_PHYSICS_CONTACT_HERTZ, 0.25f * (float)substeps / dt);
    const float omega = 2.0f * 3.14159265f * hertz, zeta = VANILLA_PHYSICS_CONTACT_DAMPING;
    const float a1 = 2.0f * zeta + h * omega, a2 = h * omega * a1, a3 = 1.0f / (1.0f + a2);
    SolveParams sp = { SOLVE_WARM, invH, omega / a1, a2 * a3, a3 };
    jointsPrepare(h, hertz);

    for (int sub = 0; sub < substeps; sub++) {   /* joints first in every stage (one thread, slot order) */
        jobsFor(solverCount, BODY_GRAIN, jobVelocities, (void*)&bc);
        jointsWarm();
        sp.stage = SOLVE_WARM;  solveStage(sp);
        jointsSolve(true);
        sp.stage = SOLVE_SOLVE; solveStage(sp);
        jobsFor(solverCount, BODY_GRAIN, jobPositions, (void*)&bc);
        jointsSolve(false);
        sp.stage = SOLVE_RELAX; solveStage(sp);   /* relax: remove the push-out velocity */
    }
    sp.stage = SOLVE_RESTITUTION;
    solveStage(sp);
    jointsFinish();   /* forces held; too much: broken */

    jobsFor(bundleCount, bundleGrain, jobStoreImpulses, NULL);
    jobsFor(solverCount, BODY_GRAIN, jobFinish, NULL);
    continuousStep();   /* fast bodies that ended inside thin geometry go back to where they touched it */
    updateSleep(dt);
    updateContacts();
    const double t3 = nowMs();

    stepIndex++;
    stats.pairCount = pairCount;
    stats.contactCount = touchingCount;
    stats.broadphaseMs = t1 - t0;
    stats.narrowphaseMs = t2 - t1;
    stats.solveMs = t3 - t2;
    stats.sleepingCount = sleepingCount;
    stats.threadCount = jobsThreads();
    stats.stepMs = t3 - t0;
}

/* ---------------------------------------------------------------- module */

/* Widest kernel the CPU runs (asked once, at start); a set width the CPU lacks falls back to the widest it has. */
static bool cpuHasAvx2(void) {
#if defined(__x86_64__)
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2");
#else
    return false;
#endif
}

static const SolveKernel* pickKernel(uint32_t width) {
#if defined(__x86_64__)
    if (width == 1) { return &solveKernel1; }
    if (width == 4 || !cpuHasAvx2()) { return &solveKernel4; }
    return &solveKernel8;
#else
    (void)width;
    return &solveKernel1;
#endif
}

int VANILLA_PHYSICS_init(void) {
    timeStarted = false;
    lastElapsed = 0.0;
    accumulator = 0.0;
    stepIndex   = 0;
    count = staticCount = freeCount = slotHigh = pendingCount = pairCount = 0;
    forceCount = 0;
    for (uint32_t l = 0; l < 32; l++) { layerCollide[l] = 0xFFFFFFFFu; }
    manifoldCount[0] = manifoldCount[1] = 0;
    currentManifolds = 0;
    overlapCount[0] = overlapCount[1] = 0;
    currentOverlaps = 0;
    eventCount = 0;
    touchCount[0] = touchCount[1] = 0;
    currentTouches = 0;
    contactEventCount = 0;
    eventBodyCount = 0;
    bulletCount = 0;
    jointHigh = jointLive = jointEventCount = jointRunCount = 0;
    jointFreeHead = NO_JOINT;
    activeCount = wakeCount = 0;
    islandFreeCount = islandHigh = sleepingCount = 0;
    storeHigh = 0;
    storeFree = NO_ISLAND;   /* nodes free; the array stays allocated */
    sleepDirty = false;
    staticDirty = false;
    memset(&stats, 0, sizeof(stats));

    const size_t n = bodyLimit;
    slotGen       = reserve(n * sizeof(uint16_t));
    slotDense     = reserve(n * sizeof(uint32_t));
    slotLeaf      = reserve(n * sizeof(uint32_t));
    freeSlots     = reserve(n * sizeof(uint32_t));
    dSlot         = reserve(n * sizeof(uint32_t));
    dType         = reserve(n);
    dLayer        = reserve(n);
    dFlags        = reserve(n * sizeof(uint32_t));
    dShape        = reserve(n * sizeof(PShape));
    dPos          = reserve(n * sizeof(V3));
    dRot          = reserve(n * sizeof(Q4));
    dPrevPos      = reserve(n * sizeof(V3));
    dPrevRot      = reserve(n * sizeof(Q4));
    dLinVel       = reserve(n * sizeof(V3));
    dAngVel       = reserve(n * sizeof(V3));
    dBox          = reserve(n * sizeof(Box3));
    dUser         = reserve(n * sizeof(uint64_t));
    dInvMass      = reserve(n * sizeof(float));
    dInvInertia   = reserve(n * sizeof(V3));
    dFriction     = reserve(n * sizeof(float));
    dRestitution  = reserve(n * sizeof(float));
    dLinDamp      = reserve(n * sizeof(float));
    dAngDamp      = reserve(n * sizeof(float));
    dFreeze       = reserve(n);
    sForce        = reserve(n * sizeof(V3));
    sTorque       = reserve(n * sizeof(V3));
    sImpulse      = reserve(n * sizeof(V3));
    sCover        = reserve(n * sizeof(float));
    sAngImpulse   = reserve(n * sizeof(V3));
    sConstForce   = reserve(n * sizeof(V3));
    sConstTorque  = reserve(n * sizeof(V3));
    sForceState   = reserve(n);
    forceSlot     = reserve(n * sizeof(uint32_t));
    forceGen      = reserve(n * sizeof(uint16_t));
    dStepDv       = reserve(n * sizeof(V3));
    dStepDw       = reserve(n * sizeof(V3));
    dInvIW        = reserve(n * sizeof(Sym3));
    dSleeping     = reserve(n);
    dReported     = reserve(n);
    dSleepTime    = reserve(n * sizeof(float));
    slotIsland    = reserve(n * sizeof(uint32_t));
    slotIslandNext = reserve(n * sizeof(uint32_t));
    islandHead    = reserve(n * sizeof(uint32_t));
    islandFree    = reserve(n * sizeof(uint32_t));
    ufParent      = reserve(n * sizeof(uint32_t));
    ufSleep       = reserve(n * sizeof(float));
    rootIsland    = reserve(n * sizeof(uint32_t));
    islandManifolds = reserve(n * sizeof(uint32_t));
    colorMask     = reserve(n * sizeof(uint32_t));
    sJointHead    = reserve(n * sizeof(uint32_t));
    pendingSlot   = reserve(n * sizeof(uint32_t));
    pendingGen    = reserve(n * sizeof(uint16_t));
    transformsOut = reserve(n * sizeof(VANILLA_PHYSICS_BodyTransform));
    solverBodies  = reserve((n + 1) * sizeof(SolverBody));
    solverOf      = reserve(n * sizeof(uint32_t));
    if (!slotGen || !slotDense || !slotLeaf || !freeSlots || !dSlot || !dType || !dLayer || !dFlags ||
        !dShape || !dPos || !dRot || !dPrevPos || !dPrevRot || !dLinVel || !dAngVel || !dBox || !dUser ||
        !pendingSlot || !pendingGen || !transformsOut || !dInvMass || !dInvInertia || !dFriction || !dRestitution || !dInvIW ||
        !dLinDamp || !dAngDamp || !dFreeze || !sForce || !sTorque || !sImpulse || !sCover || !sAngImpulse || !sConstForce ||
        !sConstTorque || !sForceState || !forceSlot || !forceGen || !dStepDv || !dStepDw ||
        !solverBodies || !solverOf || !dSleeping || !dReported || !dSleepTime || !slotIsland || !slotIslandNext || !islandHead || !islandFree || !ufParent || !ufSleep || !rootIsland || !islandManifolds || !colorMask || !sJointHead) {
        releaseAll();
        return -1;
    }
    solverBodies[0] = (SolverBody){ .dq = q4Identity() };   /* the still dummy: every static body */
    kernel = pickKernel(simdWidth);
    solverCount = 0;
    uint32_t threads = threadCount;
    if (threads == 0) {   /* auto: half the logical CPUs (the game's other modules run alongside), at most 8 */
        const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        threads = cpus > 1 ? (uint32_t)(cpus / 2) : 1;
        if (threads > 8) { threads = 8; }
    }
    jobsStart(threads);
    if (!bvhInit(&staticTree, bodyLimit) || !bvhInit(&movingTree, bodyLimit) || !bvhInit(&sleepTree, bodyLimit)) {
        jobsStop();
        bvhFree(&staticTree);
        bvhFree(&movingTree);
        bvhFree(&sleepTree);
        releaseAll();
        return -1;
    }
    return 0;
}

void VANILLA_PHYSICS_clean(void) {
    jobsStop();
    meshFreeAll();
    hullFreeAll();
    for (uint32_t t = 0; t < 3 * PAIR_TASK_MAX; t++) { free(taskOut[t].p); taskOut[t] = (PairOut){ NULL, 0, 0 }; }
    free(candidates); candidates = NULL; candidateCapacity = 0;
    free(wakeScratch); wakeScratch = NULL; wakeScratchCapacity = 0;
    free(blockCounts); blockCounts = NULL; blockCountCapacity = 0;
    for (uint32_t bl = 0; bl < extraOutCapacity; bl++) { free(extraOut[bl].p); }
    free(extraOut); extraOut = NULL; extraOutCapacity = 0;
    free(triggerScratch); triggerScratch = NULL; triggerScratchCapacity = 0;
    for (int k = 0; k < 2; k++) { free(overlaps[k]); overlaps[k] = NULL; overlapCount[k] = overlapCapacity[k] = 0; }
    free(events); events = NULL; eventCount = eventCapacity = 0;
    free(overlapNow); overlapNow = NULL; overlapNowCapacity = 0;
    free(eventsOut); eventsOut = NULL; eventsOutCapacity = 0;
    for (int k = 0; k < 2; k++) { free(touches[k]); touches[k] = NULL; touchCount[k] = touchCapacity[k] = 0; }
    free(touchNow); touchNow = NULL; touchNowCapacity = 0;
    free(contactEvents); contactEvents = NULL; contactEventCount = contactEventCapacity = 0;
    free(contactEventsOut); contactEventsOut = NULL; contactEventsOutCapacity = 0;
    free(joints); joints = NULL; jointHigh = jointCapacity = jointLive = 0; jointFreeHead = NO_JOINT;
    free(jointRuns); jointRuns = NULL; jointRunCount = jointRunCapacity = 0;
    free(jointEvents); jointEvents = NULL; jointEventCount = jointEventCapacity = 0;
    free(jointEventsOut); jointEventsOut = NULL; jointEventOutCapacity = 0;
    free(colorList); colorList = NULL; colorListCapacity = 0;
    free(colorOf); colorOf = NULL; colorOfCapacity = 0;
    free(colorBodies); colorBodies = NULL; colorBodiesCapacity = 0;
    free(transformBlocks); transformBlocks = NULL; transformBlockCapacity = 0;
    free(bundles); bundles = NULL; bundleBytes = 0;
    free(slotManifold); slotManifold = NULL; slotCapacity = 0;
    free(solverBlocks); solverBlocks = NULL; solverBlockCapacity = 0;
    bvhReleaseScratch();
    bvhFree(&staticTree);
    bvhFree(&movingTree);
    bvhFree(&sleepTree);
    free(active);
    active = NULL;
    activeCount = activeCapacity = 0;
    free(wakeList);
    wakeList = NULL;
    wakeCount = wakeCapacity = 0;
    free(store);
    store = NULL;
    storeHigh = storeCapacity = 0;
    storeFree = NO_ISLAND;
    releaseAll();
    free(pairs);
    pairs = NULL;
    pairCount = pairCapacity = 0;
    for (int k = 0; k < 2; k++) { free(manifolds[k]); manifolds[k] = NULL; manifoldCount[k] = manifoldCapacity[k] = 0; }
    free(oldHash);
    oldHash = NULL;
    oldHashCapacity = 0;
    count = 0;
}

/* This frame's addForce / addTorque -> pending impulse. A force acts over the real time the simulation has not
   covered yet and no earlier force stands for: from the end of the pending cover to now (the whole accumulator for a
   new force). Given every frame that is the frame's own time, so the result is force x step per step at any frame
   rate; given once it is about force x one step (like a FixedUpdate AddForce). */
static void foldFrameForces(float accumulated) {
    for (uint32_t f = 0; f < forceCount; f++) {
        const uint32_t slot = forceSlot[f];
        if (slotGen[slot] != forceGen[f]) { continue; }
        if (v3Len2(sForce[slot]) == 0.0f && v3Len2(sTorque[slot]) == 0.0f) { continue; }
        const float t = accumulated - sCover[slot];
        if (t > 0.0f) {
            sImpulse[slot] = v3MulAdd(sImpulse[slot], sForce[slot], t);
            sAngImpulse[slot] = v3MulAdd(sAngImpulse[slot], sTorque[slot], t);
            sCover[slot] = accumulated;
        }
        sForce[slot] = sTorque[slot] = v3(0.0f, 0.0f, 0.0f);
    }
}

/* A hitch dropped simulation time: the impulses keep the part that stands for what is left. Then the spent bodies
   leave the list (constant forces stay). */
static void dropSpentForces(float keptCover) {
    uint32_t n = 0;
    for (uint32_t f = 0; f < forceCount; f++) {
        const uint32_t slot = forceSlot[f];
        if (slotGen[slot] != forceGen[f]) { continue; }
        if (sCover[slot] > keptCover) {
            const float keep = keptCover / sCover[slot];
            sImpulse[slot] = v3Mul(sImpulse[slot], keep);
            sAngImpulse[slot] = v3Mul(sAngImpulse[slot], keep);
            sCover[slot] = keptCover;
        }
        const bool pending = sCover[slot] > 0.0f || v3Len2(sForce[slot]) > 0.0f || v3Len2(sTorque[slot]) > 0.0f;
        if (!(sForceState[slot] & FORCE_CONST) && !pending) {
            sForceState[slot] = 0;
            sImpulse[slot] = sAngImpulse[slot] = v3(0.0f, 0.0f, 0.0f);
            continue;
        }
        forceSlot[n] = slot;
        forceGen[n] = forceGen[f];
        n++;
    }
    forceCount = n;
}

static double tickMs = 0.0;   /* profiling: the last turn (or manual step), whole */

static void tickSteps(double elapsed);

void VANILLA_PHYSICS_tick(double elapsed) {
    if (manualStep) { lastElapsed = elapsed; timeStarted = true; return; }   /* the game steps (lockstep / replay) */
    const double t0 = nowMs();
    tickSteps(elapsed);
    tickMs = nowMs() - t0;
}

static void tickSteps(double elapsed) {
    stats.stepsLastTick = 0;
    if (!timeStarted) { lastElapsed = elapsed; timeStarted = true; return; }

    double dt = elapsed - lastElapsed;
    lastElapsed = elapsed;
    if (dt <= 0.0) { return; }

    accumulator += dt;
    foldFrameForces((float)accumulator);
    uint32_t n = 0;
    while (accumulator >= stepTime && n < maxSubsteps) {
        step();
        accumulator -= stepTime;
        n++;
    }
    if (accumulator >= stepTime) { accumulator = fmod(accumulator, stepTime); } /* hitch: drop, don't spiral */
    if (forceCount > 0) { dropSpentForces((float)accumulator); }
    stats.stepsLastTick = n;
}

/* ================================================================ API (main thread, between module runs) */

#define REQUIRE_STARTED() do { if (!didstart) { return VANILLA_PHYSICS_ERR_DIDNT_START; } } while (0)

static bool finite3(const float v[3]) { return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]); }

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_createMesh(const float* positions, uint32_t vertexCount, const uint32_t* indices, uint32_t triangleCount, uint32_t* outMesh) {
    REQUIRE_STARTED();
    if (!positions || !indices || !outMesh) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outMesh = 0;
    return meshCreate(positions, vertexCount, indices, triangleCount, outMesh) ? VANILLA_PHYSICS_SUCCESS : VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_destroyMesh(uint32_t mesh) {
    REQUIRE_STARTED();
    return meshDestroy(mesh) ? VANILLA_PHYSICS_SUCCESS : VANILLA_PHYSICS_ERR_INVALID_HANDLE;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_createConvex(const float* positions, uint32_t pointCount, uint32_t* outConvex) {
    REQUIRE_STARTED();
    if (!positions || !outConvex) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outConvex = 0;
    return hullCreate(positions, pointCount, outConvex) ? VANILLA_PHYSICS_SUCCESS : VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_destroyConvex(uint32_t convex) {
    REQUIRE_STARTED();
    return hullDestroy(convex) ? VANILLA_PHYSICS_SUCCESS : VANILLA_PHYSICS_ERR_INVALID_HANDLE;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_createBody(const VANILLA_PHYSICS_BodyDesc* desc, BodyID* outBody) {
    REQUIRE_STARTED();
    if (!desc || !outBody) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outBody = (BodyID){ 0, 0 };
    if (desc->type > VANILLA_PHYSICS_BODY_DYNAMIC || desc->layer > 31) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (!finite3(desc->position) || !finite3(desc->rotation) || !finite3(desc->linearVelocity) || !finite3(desc->angularVelocity)) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
    }
    if (!isfinite(desc->mass) || desc->mass < 0.0f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if ((desc->flags & VANILLA_PHYSICS_BODY_MATERIAL) && (!(desc->friction >= 0.0f && desc->friction < 1e6f) || !(desc->restitution >= 0.0f && desc->restitution <= 1.0f))) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
    }
    if ((desc->flags & VANILLA_PHYSICS_BODY_DAMPING) && (!(desc->linearDamping >= 0.0f && desc->linearDamping < 1e6f) || !(desc->angularDamping >= 0.0f && desc->angularDamping < 1e6f))) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
    }
    if (desc->freeze & ~(uint32_t)(VANILLA_PHYSICS_FREEZE_POSITION | VANILLA_PHYSICS_FREEZE_ROTATION)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    PShape shape;
    if (!shapeFromDesc(&desc->shape, &shape)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (shape.type == VANILLA_PHYSICS_SHAPE_MESH && (desc->type == VANILLA_PHYSICS_BODY_DYNAMIC || (desc->flags & VANILLA_PHYSICS_BODY_TRIGGER))) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;   /* a mesh has no volume: it cannot be weighed or be inside */
    }
    if (count >= bodyLimit) { return VANILLA_PHYSICS_ERR_CAPACITY_REACHED; }
    if (shape.mesh != NULL) { ((PMesh*)shape.mesh)->users++; }
    if (shape.hull != NULL) { ((PHull*)shape.hull)->users++; }
    if (desc->flags & VANILLA_PHYSICS_BODY_CONTACT_EVENTS) { eventBodyCount++; }
    if (desc->flags & VANILLA_PHYSICS_BODY_BULLET) { bulletCount++; }

    uint32_t slot;
    if (freeCount > 0) { slot = freeSlots[--freeCount]; }
    else { slot = slotHigh++; slotGen[slot] = 0; }
    uint16_t gen = (uint16_t)(slotGen[slot] + 1);
    if (gen == 0) { gen = 1; }
    slotGen[slot] = gen;
    slotLeaf[slot] = BVH_INVALID;

    const uint32_t i = count++;
    slotDense[slot] = i;
    dSlot[i]      = slot;
    dType[i]      = (uint8_t)desc->type;
    dLayer[i]     = (uint8_t)desc->layer;
    dFlags[i]     = desc->flags;
    dShape[i]     = shape;
    poseToBody(&shape, v3FromArray(desc->position), q4FromEuler(desc->rotation), &dPos[i], &dRot[i]);
    dPrevPos[i]   = dPos[i];
    dPrevRot[i]   = dRot[i];
    dLinVel[i]    = desc->type == VANILLA_PHYSICS_BODY_STATIC ? v3(0.0f, 0.0f, 0.0f) : v3FromArray(desc->linearVelocity);
    dAngVel[i]    = desc->type == VANILLA_PHYSICS_BODY_STATIC ? v3(0.0f, 0.0f, 0.0f) : v3FromArray(desc->angularVelocity);
    dUser[i]      = desc->userData;
    const bool dynamic = desc->type == VANILLA_PHYSICS_BODY_DYNAMIC;
    const float mass = desc->mass > 0.0f ? desc->mass : 1.0f;
    dInvMass[i]     = dynamic ? 1.0f / mass : 0.0f;
    dInvInertia[i]  = dynamic ? shapeInvInertia(&shape, mass) : v3(0.0f, 0.0f, 0.0f);
    dFreeze[i]      = dynamic ? (uint8_t)desc->freeze : 0;
    dLinDamp[i]     = (desc->flags & VANILLA_PHYSICS_BODY_DAMPING) ? desc->linearDamping : 0.0f;
    dAngDamp[i]     = (desc->flags & VANILLA_PHYSICS_BODY_DAMPING) ? desc->angularDamping : VANILLA_PHYSICS_ANGULAR_DAMPING;
    dInvIW[i]       = dynamic ? bodyInvIW(i) : (Sym3){ 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    if (dynamic && dFreeze[i]) { freezeVelocity(dFreeze[i], &dLinVel[i], &dAngVel[i]); }
    sForce[slot] = sTorque[slot] = sImpulse[slot] = sAngImpulse[slot] = v3(0.0f, 0.0f, 0.0f);
    sCover[slot] = 0.0f;
    sConstForce[slot] = sConstTorque[slot] = v3(0.0f, 0.0f, 0.0f);
    sForceState[slot] = 0;
    dFriction[i]    = (desc->flags & VANILLA_PHYSICS_BODY_MATERIAL) ? desc->friction : 0.6f;
    dRestitution[i] = (desc->flags & VANILLA_PHYSICS_BODY_MATERIAL) ? desc->restitution : 0.0f;
    dSleeping[i]    = 0;
    dReported[i]    = 0;
    dSleepTime[i]   = 0.0f;
    slotIsland[slot] = NO_ISLAND;
    sJointHead[slot] = NO_JOINT;
    dBox[i]         = bodyBounds(i);

    if (desc->type == VANILLA_PHYSICS_BODY_STATIC) {
        staticCount++;
        staticDirty = true;
    } else {
        pendingSlot[pendingCount] = slot;
        pendingGen[pendingCount] = gen;
        pendingCount++;
    }

    *outBody = (BodyID){ slot, gen };
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_destroyBody(BodyID body) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    wakeBody(i);          /* its island loses a body: the rest may fall */
    wakeInBox(dBox[i]);   /* and whatever slept on it */

    if (isStatic(i)) { staticCount--; staticDirty = true; }   /* moving leaves just go stale until the next step */
    if (dShape[i].mesh != NULL) { ((PMesh*)dShape[i].mesh)->users--; }
    if (dShape[i].hull != NULL) { ((PHull*)dShape[i].hull)->users--; }
    if (reportsContacts(i)) { eventBodyCount--; }   /* its contacts end at the next step (the body is no longer alive) */
    if (dFlags[i] & VANILLA_PHYSICS_BODY_BULLET) { bulletCount--; }
    jointsRemoveBody(body.slot);   /* its joints go with it (no event) */

    const uint32_t last = --count;
    if (i != last) {
        dSlot[i] = dSlot[last]; dType[i] = dType[last]; dLayer[i] = dLayer[last];
        dFlags[i] = dFlags[last]; dShape[i] = dShape[last]; dPos[i] = dPos[last]; dRot[i] = dRot[last];
        dPrevPos[i] = dPrevPos[last]; dPrevRot[i] = dPrevRot[last]; dLinVel[i] = dLinVel[last];
        dAngVel[i] = dAngVel[last]; dBox[i] = dBox[last]; dUser[i] = dUser[last];
        dInvMass[i] = dInvMass[last]; dInvInertia[i] = dInvInertia[last]; dInvIW[i] = dInvIW[last];
        dFriction[i] = dFriction[last]; dRestitution[i] = dRestitution[last];
        dLinDamp[i] = dLinDamp[last]; dAngDamp[i] = dAngDamp[last]; dFreeze[i] = dFreeze[last];
        dSleeping[i] = dSleeping[last]; dReported[i] = dReported[last]; dSleepTime[i] = dSleepTime[last];
        slotDense[dSlot[i]] = i;
    }
    slotGen[body.slot] = (uint16_t)(slotGen[body.slot] + 1);   /* stale handles / leaves no longer match */
    if (slotGen[body.slot] == 0) { slotGen[body.slot] = 1; }
    freeSlots[freeCount++] = body.slot;
    /* generation was bumped: the next create on this slot bumps again, so a slot's live generation is never
       the one a stale leaf / pending entry holds */
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_destroyAllBodies(void) {
    REQUIRE_STARTED();
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t slot = dSlot[i];
        if (dShape[i].mesh != NULL) { ((PMesh*)dShape[i].mesh)->users--; }
        if (dShape[i].hull != NULL) { ((PHull*)dShape[i].hull)->users--; }
        slotGen[slot] = (uint16_t)(slotGen[slot] + 1);
        if (slotGen[slot] == 0) { slotGen[slot] = 1; }
        freeSlots[freeCount++] = slot;
    }
    count = staticCount = pendingCount = pairCount = 0;
    forceCount = 0;   /* createBody clears a slot's forces */
    manifoldCount[0] = manifoldCount[1] = 0;
    overlapCount[0] = overlapCount[1] = 0;   /* a scene switch: no END events for everything */
    eventCount = 0;
    touchCount[0] = touchCount[1] = 0;
    contactEventCount = 0;
    eventBodyCount = 0;
    bulletCount = 0;
    jointsReset();
    activeCount = 0;
    islandFreeCount = islandHigh = sleepingCount = 0;
    storeHigh = 0;
    storeFree = NO_ISLAND;   /* nodes free; the array stays allocated */
    sleepDirty = false;
    bvhBuild(&sleepTree, 0, NULL);
    bvhBuild(&staticTree, 0, NULL);
    bvhBuild(&movingTree, 0, NULL);
    staticDirty = false;
    return VANILLA_PHYSICS_SUCCESS;
}

/* Teleport: no interpolation from the old pose. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setBodyTransform(BodyID body, const float position[3], const float rotation[3]) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if ((position && !finite3(position)) || (rotation && !finite3(rotation))) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    wakeBody(i);
    const Box3 before = dBox[i];
    V3 pos;
    Q4 rot;
    poseFromBody(&dShape[i], dPos[i], dRot[i], &pos, &rot);   /* the part not given stays */
    if (position) { pos = v3FromArray(position); }
    if (rotation) { rot = q4FromEuler(rotation); }
    poseToBody(&dShape[i], pos, rot, &dPos[i], &dRot[i]);
    dPrevPos[i] = dPos[i];
    dPrevRot[i] = dRot[i];
    if (dType[i] == VANILLA_PHYSICS_BODY_DYNAMIC) { dInvIW[i] = bodyInvIW(i); }
    dBox[i] = bodyBounds(i);

    Bvh* tree = isStatic(i) ? &staticTree : &movingTree;
    const uint32_t leaf = slotLeaf[body.slot];
    if (leaf < tree->count && tree->leafSlot[leaf] == body.slot && tree->leafGen[leaf] == body.generation) {
        bvhRefitLeaf(tree, leaf, dBox[i]);
    }
    wakeInBox(box3Union(before, dBox[i]));   /* what slept on it / where it went */
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getBodyTransform(BodyID body, float position[3], float rotation[3]) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    V3 pos;
    Q4 rot;
    poseFromBody(&dShape[i], dPos[i], dRot[i], &pos, &rot);
    if (position) { v3ToArray(pos, position); }
    if (rotation) { q4ToEuler(rot, rotation); }
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setBodyVelocity(BodyID body, const float linear[3], const float angular[3]) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (isStatic(i)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if ((linear && !finite3(linear)) || (angular && !finite3(angular))) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    wakeBody(i);
    if (linear) { dLinVel[i] = v3FromArray(linear); }
    if (angular) { dAngVel[i] = v3FromArray(angular); }
    if (dFreeze[i]) { freezeVelocity(dFreeze[i], &dLinVel[i], &dAngVel[i]); }
    return VANILLA_PHYSICS_SUCCESS;
}

/* Instant push (N*s) on a dynamic body, at a world point (NULL = its centre: no spin). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_applyImpulse(BodyID body, const float impulse[3], const float point[3]) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!impulse) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (dType[i] != VANILLA_PHYSICS_BODY_DYNAMIC) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (!finite3(impulse) || (point && !finite3(point))) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    wakeBody(i);
    const V3 j = v3FromArray(impulse);
    dLinVel[i] = v3MulAdd(dLinVel[i], j, dInvMass[i]);
    if (point) {
        const Sym3 inv = bodyInvIW(i);
        dAngVel[i] = v3Add(dAngVel[i], sym3Mul(&inv, v3Cross(v3Sub(v3FromArray(point), dPos[i]), j)));
    }
    if (dFreeze[i]) { freezeVelocity(dFreeze[i], &dLinVel[i], &dAngVel[i]); }
    return VANILLA_PHYSICS_SUCCESS;
}

/* a dynamic body into forceList (once) */
static bool listForce(uint32_t i) {
    const uint32_t slot = dSlot[i];
    if (sForceState[slot] & FORCE_LISTED) { return true; }
    if (forceCount >= bodyLimit) { return false; }   /* dead entries not dropped yet: cannot happen past bodyLimit live */
    forceSlot[forceCount] = slot;
    forceGen[forceCount] = slotGen[slot];
    forceCount++;
    sForceState[slot] |= FORCE_LISTED;
    return true;
}

/* Force (N) for this frame, at a world point (NULL = its centre of mass: no spin). See main.h "Forces". */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_addForce(BodyID body, const float force[3], const float point[3]) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!force) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (dType[i] != VANILLA_PHYSICS_BODY_DYNAMIC) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (!finite3(force) || (point && !finite3(point))) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (!listForce(i)) { return VANILLA_PHYSICS_ERR_CAPACITY_REACHED; }
    wakeBody(i);
    const uint32_t slot = dSlot[i];
    const V3 f = v3FromArray(force);
    sForce[slot] = v3Add(sForce[slot], f);
    if (point) { sTorque[slot] = v3Add(sTorque[slot], v3Cross(v3Sub(v3FromArray(point), dPos[i]), f)); }
    return VANILLA_PHYSICS_SUCCESS;
}

/* Torque (N*m, world axes) for this frame. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_addTorque(BodyID body, const float torque[3]) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!torque) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (dType[i] != VANILLA_PHYSICS_BODY_DYNAMIC || !finite3(torque)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (!listForce(i)) { return VANILLA_PHYSICS_ERR_CAPACITY_REACHED; }
    wakeBody(i);
    const uint32_t slot = dSlot[i];
    sTorque[slot] = v3Add(sTorque[slot], v3FromArray(torque));
    return VANILLA_PHYSICS_SUCCESS;
}

/* Force (at the centre of mass) + torque applied every step until changed; NULL = zero, both zero = off. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setConstantForce(BodyID body, const float force[3], const float torque[3]) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (dType[i] != VANILLA_PHYSICS_BODY_DYNAMIC) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if ((force && !finite3(force)) || (torque && !finite3(torque))) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    const uint32_t slot = dSlot[i];
    const V3 f = force ? v3FromArray(force) : v3(0.0f, 0.0f, 0.0f);
    const V3 t = torque ? v3FromArray(torque) : v3(0.0f, 0.0f, 0.0f);
    const bool on = v3Len2(f) > 0.0f || v3Len2(t) > 0.0f;
    if (on && !listForce(i)) { return VANILLA_PHYSICS_ERR_CAPACITY_REACHED; }
    sConstForce[slot] = f;
    sConstTorque[slot] = t;
    if (on) { sForceState[slot] |= FORCE_CONST; wakeBody(i); }
    else { sForceState[slot] &= (uint8_t)~FORCE_CONST; }   /* leaves the list after the next tick that steps */
    return VANILLA_PHYSICS_SUCCESS;
}

/* Drag (Unity's Drag / Angular Drag), 1/s, >= 0: each substep v *= 1 / (1 + h * damping). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setBodyDamping(BodyID body, float linear, float angular) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (!(linear >= 0.0f && linear < 1e6f) || !(angular >= 0.0f && angular < 1e6f)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    dLinDamp[i] = linear;
    dAngDamp[i] = angular;
    return VANILLA_PHYSICS_SUCCESS;
}

/* VANILLA_PHYSICS_FREEZE_* of a dynamic body (0 = free). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setBodyFreeze(BodyID body, uint32_t freeze) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (dType[i] != VANILLA_PHYSICS_BODY_DYNAMIC || (freeze & ~(uint32_t)(VANILLA_PHYSICS_FREEZE_POSITION | VANILLA_PHYSICS_FREEZE_ROTATION))) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
    }
    wakeBody(i);
    dFreeze[i] = (uint8_t)freeze;
    dInvIW[i] = bodyInvIW(i);
    if (freeze) { freezeVelocity(freeze, &dLinVel[i], &dAngVel[i]); }
    return VANILLA_PHYSICS_SUCCESS;
}

/* Layers a and b (0..31) touch or not (symmetric). Sleeping bodies wake: what rested on a layer now passed through falls. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setLayerCollision(uint32_t a, uint32_t b, bool collide) {
    REQUIRE_STARTED();
    if (a > 31 || b > 31) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    const bool now = (layerCollide[a] >> b) & 1u;
    if (now == collide) { return VANILLA_PHYSICS_SUCCESS; }
    if (collide) { layerCollide[a] |= 1u << b; layerCollide[b] |= 1u << a; }
    else { layerCollide[a] &= ~(1u << b); layerCollide[b] &= ~(1u << a); }
    wakeAll();
    return VANILLA_PHYSICS_SUCCESS;
}

/* bit b = layer `layer` touches layer b (0 for a layer > 31) */
VANILLA_EXPORT uint32_t VANILLA_PHYSICS_getLayerCollision(uint32_t layer) { return layer < 32 ? layerCollide[layer] : 0u; }

/* Trigger events since the last call; the array is valid until the next call. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getTriggerEvents(const VANILLA_PHYSICS_TriggerEvent** outEvents, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!outEvents || !outCount) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    VANILLA_PHYSICS_TriggerEvent* t = eventsOut; eventsOut = events; events = t;
    const uint32_t c = eventsOutCapacity; eventsOutCapacity = eventCapacity; eventCapacity = c;
    *outEvents = eventsOut;
    *outCount = eventCount;
    eventCount = 0;
    return VANILLA_PHYSICS_SUCCESS;
}

/* Bodies inside a trigger now. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getTriggerOverlaps(BodyID trigger, BodyID* outBodies, uint32_t capacity, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!outCount || (capacity && !outBodies)) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outCount = 0;
    uint32_t i;
    if (!resolve(trigger, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    const Overlap* list = overlaps[currentOverlaps];
    uint32_t lo = 0, hi = overlapCount[currentOverlaps];
    const uint64_t first = (uint64_t)trigger.slot << 32;
    while (lo < hi) { const uint32_t mid = (lo + hi) / 2; if (list[mid].key < first) { lo = mid + 1; } else { hi = mid; } }
    uint32_t n = 0;
    for (uint32_t k = lo; k < overlapCount[currentOverlaps] && (list[k].key >> 32) == trigger.slot; k++) {
        if (list[k].trigger.generation != trigger.generation || !bodyAlive(list[k].other)) { continue; }
        if (n < capacity) { outBodies[n] = list[k].other; }
        n++;
    }
    *outCount = n;
    return VANILLA_PHYSICS_SUCCESS;
}

/* Contact events since the last call (every step in between, in order); the array is valid until the next call. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getContactEvents(const VANILLA_PHYSICS_ContactEvent** outEvents, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!outEvents || !outCount) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    VANILLA_PHYSICS_ContactEvent* t = contactEventsOut; contactEventsOut = contactEvents; contactEvents = t;
    const uint32_t c = contactEventsOutCapacity; contactEventsOutCapacity = contactEventCapacity; contactEventCapacity = c;
    *outEvents = contactEventsOut;
    *outCount = contactEventCount;
    contactEventCount = 0;
    return VANILLA_PHYSICS_SUCCESS;
}

/* Bodies touching `body` now (up to capacity; outCount = all of them). Only pairs where a body reports contacts. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getBodyContacts(BodyID body, BodyID* outBodies, uint32_t capacity, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!outCount || (capacity && !outBodies)) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outCount = 0;
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    const Touch* list = touches[currentTouches];
    uint32_t n = 0;
    for (uint32_t k = 0; k < touchCount[currentTouches]; k++) {
        const Touch* t = &list[k];
        BodyID other;
        if (t->a.slot == body.slot && t->a.generation == body.generation) { other = t->b; }
        else if (t->b.slot == body.slot && t->b.generation == body.generation) { other = t->a; }
        else { continue; }
        if (!bodyAlive(other)) { continue; }
        if (n < capacity) { outBodies[n] = other; }
        n++;
    }
    *outCount = n;
    return VANILLA_PHYSICS_SUCCESS;
}

/* Turns a body's contact reports on / off (VANILLA_PHYSICS_BODY_CONTACT_EVENTS); off: its contacts END next step
   (unless the other body reports). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setBodyContactEvents(BodyID body, bool on) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (on == reportsContacts(i)) { return VANILLA_PHYSICS_SUCCESS; }
    if (on) { dFlags[i] |= VANILLA_PHYSICS_BODY_CONTACT_EVENTS; eventBodyCount++; }
    else { dFlags[i] &= ~VANILLA_PHYSICS_BODY_CONTACT_EVENTS; eventBodyCount--; }
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getBodyVelocity(BodyID body, float linear[3], float angular[3]) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (linear) { v3ToArray(dLinVel[i], linear); }
    if (angular) { v3ToArray(dAngVel[i], angular); }
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getBodyUserData(BodyID body, uint64_t* outUserData) {
    REQUIRE_STARTED();
    uint32_t i;
    if (!outUserData) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    if (!resolve(body, &i)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    *outUserData = dUser[i];
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setGravity(const float g[3]) {
    if (!g) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    if (!finite3(g)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    gravity = v3FromArray(g);
    if (didstart) { wakeAll(); }
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT void VANILLA_PHYSICS_getGravity(float g[3]) { if (g) { v3ToArray(gravity, g); } }

/* ---------------------------------------------------------------- raycast */

typedef struct {
    V3 origin, dir;
    uint32_t mask;
    bool hit;
    uint32_t dense;
    float distance;
    V3 normal;
} RayCtx;

static void rayTest(RayCtx* c, uint32_t i, float* maxT) {
    if (!(c->mask & (1u << dLayer[i])) || isTrigger(i)) { return; }
    float t;
    V3 n;
    if (shapeRaycast(&dShape[i], dPos[i], dRot[i], c->origin, c->dir, *maxT, &t, &n)) {
        c->hit = true;
        c->dense = i;
        c->distance = t;
        c->normal = n;
        *maxT = t;
    }
}

/* A body counts in one place: static tree / moving tree (awake) / sleep tree (asleep) / pending (woken, new). */
static inline bool leafCounts(const Bvh* b, uint32_t leaf) {
    if (!leafAlive(b, leaf)) { return false; }
    const uint32_t i = slotDense[b->leafSlot[leaf]];
    return b == &staticTree || (dSleeping[i] != 0) == (b == &sleepTree);
}

static bool rayLeaf(void* ctx, const Bvh* b, uint32_t leaf, float* maxT) {
    if (leafCounts(b, leaf)) { rayTest(ctx, slotDense[b->leafSlot[leaf]], maxT); }
    return true;
}

VANILLA_EXPORT bool VANILLA_PHYSICS_raycast(const float origin[3], const float direction[3], float maxDistance, uint32_t layerMask, VANILLA_PHYSICS_RayHit* outHit) {
    if (!didstart || !origin || !direction || !finite3(origin) || !finite3(direction) || !(maxDistance >= 0.0f)) { return false; }
    const V3 dir = v3Normalize(v3FromArray(direction));
    if (v3Len2(dir) == 0.0f) { return false; }
    prepareQueries();

    RayCtx c = { v3FromArray(origin), dir, layerMask, false, 0, 0.0f, { 0.0f, 0.0f, 0.0f } };
    float maxT = maxDistance;
    bvhRaycast(&staticTree, c.origin, dir, maxT, rayLeaf, &c);
    if (c.hit) { maxT = c.distance; }
    bvhRaycast(&movingTree, c.origin, dir, maxT, rayLeaf, &c);
    if (c.hit) { maxT = c.distance; }
    bvhRaycast(&sleepTree, c.origin, dir, maxT, rayLeaf, &c);
    if (c.hit) { maxT = c.distance; }
    for (uint32_t k = 0; k < pendingCount; k++) {
        if (slotGen[pendingSlot[k]] != pendingGen[k] || dSleeping[slotDense[pendingSlot[k]]]) { continue; }
        rayTest(&c, slotDense[pendingSlot[k]], &maxT);
    }
    if (!c.hit) { return false; }
    if (outHit) {
        const uint32_t slot = dSlot[c.dense];
        outHit->body = (BodyID){ slot, slotGen[slot] };
        outHit->userData = dUser[c.dense];
        v3ToArray(v3MulAdd(c.origin, dir, c.distance), outHit->point);
        v3ToArray(c.normal, outHit->normal);
        outHit->distance = c.distance;
    }
    return true;
}

/* ---------------------------------------------------------------- overlap */

typedef struct {
    PProxy query;
    Box3 box;
    uint32_t mask;
    BodyID* out;
    uint32_t capacity;
    uint32_t found;
} OverlapCtx;

static void overlapTest(OverlapCtx* c, uint32_t i) {
    if (!(c->mask & (1u << dLayer[i])) || isTrigger(i) || !box3Overlap(c->box, dBox[i])) { return; }
    const PProxy body = { &dShape[i], dPos[i], dRot[i] };
    if (!shapeOverlap(&c->query, &body)) { return; }
    if (c->found < c->capacity) { c->out[c->found] = (BodyID){ dSlot[i], slotGen[dSlot[i]] }; }
    c->found++;
}

static bool overlapLeaf(void* ctx, const Bvh* b, uint32_t leaf) {
    if (leafCounts(b, leaf)) { overlapTest(ctx, slotDense[b->leafSlot[leaf]]); }
    return true;
}

/* Bodies touching a shape. Fills up to capacity; outCount = every one found (may be more than capacity). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_overlap(const VANILLA_PHYSICS_Shape* shape, const float position[3], const float rotation[3], uint32_t layerMask, BodyID* outBodies, uint32_t capacity, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!shape || !position || !outCount || (capacity && !outBodies)) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outCount = 0;
    if (!finite3(position) || (rotation && !finite3(rotation))) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    PShape s;
    if (!shapeFromDesc(shape, &s) || s.type == VANILLA_PHYSICS_SHAPE_MESH) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    prepareQueries();

    OverlapCtx c;
    c.query.shape = &s;
    poseToBody(&s, v3FromArray(position), rotation ? q4FromEuler(rotation) : q4Identity(), &c.query.position, &c.query.rotation);
    c.box = shapeBounds(&s, c.query.position, c.query.rotation);
    c.mask = layerMask;
    c.out = outBodies;
    c.capacity = capacity;
    c.found = 0;
    bvhQueryBox(&staticTree, c.box, overlapLeaf, &c);
    bvhQueryBox(&movingTree, c.box, overlapLeaf, &c);
    bvhQueryBox(&sleepTree, c.box, overlapLeaf, &c);
    for (uint32_t k = 0; k < pendingCount; k++) {
        if (slotGen[pendingSlot[k]] != pendingGen[k] || dSleeping[slotDense[pendingSlot[k]]]) { continue; }
        overlapTest(&c, slotDense[pendingSlot[k]]);
    }
    *outCount = c.found;
    return VANILLA_PHYSICS_SUCCESS;
}

#include "phys_cast.inc"
#include "phys_ccd.inc"
#include "phys_character.inc"
#include "phys_joint_api.inc"

/* ---------------------------------------------------------------- results */

/* Poses of every non-static body, interpolated between the last two steps. The array is the module's and stays
   valid until the next API call. */
/* In parallel (the pool is idle between steps), blocks fill the output in order: the same list as a serial loop. */
static inline bool reportsTransform(uint32_t i) { return !isStatic(i) && !(dSleeping[i] && dReported[i]); }   /* a sleeper goes out once, where it sleeps */

static void jobTransformCount(void* ctx, uint32_t begin, uint32_t end) {
    (void)ctx;
    uint32_t n = 0;
    for (uint32_t i = begin; i < end; i++) { n += reportsTransform(i); }
    transformBlocks[begin / BODY_GRAIN] = n;
}

static void jobTransformFill(void* ctx, uint32_t begin, uint32_t end) {
    const float alpha = *(const float*)ctx;
    uint32_t n = transformBlocks[begin / BODY_GRAIN];
    for (uint32_t i = begin; i < end; i++) {
        if (!reportsTransform(i)) { continue; }
        dReported[i] = dSleeping[i];
        VANILLA_PHYSICS_BodyTransform* t = &transformsOut[n++];
        t->body = (BodyID){ dSlot[i], slotGen[dSlot[i]] };
        t->userData = dUser[i];
        V3 pos;
        Q4 rot;
        poseFromBody(&dShape[i], v3Lerp(dPrevPos[i], dPos[i], alpha), q4Nlerp(dPrevRot[i], dRot[i], alpha), &pos, &rot);
        v3ToArray(pos, t->position);
        q4ToEuler(rot, t->rotation);
    }
}

static float currentAlpha(void) {
    float alpha = manualStep ? manualAlpha : (float)(accumulator / stepTime);
    return alpha > 1.0f ? 1.0f : (alpha < 0.0f ? 0.0f : alpha);
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getTransforms(const VANILLA_PHYSICS_BodyTransform** outTransforms, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!outTransforms || !outCount) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    float alpha = currentAlpha();
    const uint32_t blocks = jobsBlocks(count, BODY_GRAIN);
    if (!growArray(&transformBlocks, &transformBlockCapacity, blocks)) { return VANILLA_PHYSICS_ERR_ALLOC_FAILED; }
    jobsFor(count, BODY_GRAIN, jobTransformCount, NULL);
    uint32_t n = 0;
    for (uint32_t b = 0; b < blocks; b++) {
        const uint32_t k = transformBlocks[b];
        transformBlocks[b] = n;
        n += k;
    }
    jobsFor(count, BODY_GRAIN, jobTransformFill, &alpha);
    *outTransforms = transformsOut;
    *outCount = n;
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT void VANILLA_PHYSICS_getStats(VANILLA_PHYSICS_Stats* out) {
    if (!out) { return; }
    *out = stats;
    out->bodyCount = count;
    out->staticCount = staticCount;
}

VANILLA_EXPORT uint64_t VANILLA_PHYSICS_getStepIndex(void) { return stepIndex; }

static const char* const profileNames[VANILLA_PHYSICS_PROFILE_COUNT] = {
    [VANILLA_PHYSICS_PROFILE_TICK_MS]         = "Physics turn (ms)",
    [VANILLA_PHYSICS_PROFILE_STEPS]           = "Physics steps",
    [VANILLA_PHYSICS_PROFILE_STEP_MS]         = "Physics step (ms)",
    [VANILLA_PHYSICS_PROFILE_BROADPHASE_MS]   = "Physics broadphase (ms)",
    [VANILLA_PHYSICS_PROFILE_NARROWPHASE_MS]  = "Physics narrowphase (ms)",
    [VANILLA_PHYSICS_PROFILE_SOLVE_MS]        = "Physics solve (ms)",
    [VANILLA_PHYSICS_PROFILE_BODIES]          = "Bodies",
    [VANILLA_PHYSICS_PROFILE_STATIC_BODIES]   = "Static bodies",
    [VANILLA_PHYSICS_PROFILE_AWAKE_BODIES]    = "Awake bodies",
    [VANILLA_PHYSICS_PROFILE_SLEEPING_BODIES] = "Sleeping bodies",
    [VANILLA_PHYSICS_PROFILE_PAIRS]           = "Broadphase pairs",
    [VANILLA_PHYSICS_PROFILE_CONTACTS]        = "Contacts",
    [VANILLA_PHYSICS_PROFILE_THREADS]         = "Physics threads",
    [VANILLA_PHYSICS_PROFILE_STEP_INDEX]      = "Physics step index",
};

VANILLA_EXPORT double VANILLA_PHYSICS_getProfileValue(uint32_t value) {
    switch (value) {
        case VANILLA_PHYSICS_PROFILE_TICK_MS:         return tickMs;
        case VANILLA_PHYSICS_PROFILE_STEPS:           return (double)stats.stepsLastTick;
        case VANILLA_PHYSICS_PROFILE_STEP_MS:         return stats.stepMs;
        case VANILLA_PHYSICS_PROFILE_BROADPHASE_MS:   return stats.broadphaseMs;
        case VANILLA_PHYSICS_PROFILE_NARROWPHASE_MS:  return stats.narrowphaseMs;
        case VANILLA_PHYSICS_PROFILE_SOLVE_MS:        return stats.solveMs;
        case VANILLA_PHYSICS_PROFILE_BODIES:          return (double)count;
        case VANILLA_PHYSICS_PROFILE_STATIC_BODIES:   return (double)staticCount;
        case VANILLA_PHYSICS_PROFILE_AWAKE_BODIES:    return count > staticCount + sleepingCount ? (double)(count - staticCount - sleepingCount) : 0.0;
        case VANILLA_PHYSICS_PROFILE_SLEEPING_BODIES: return (double)sleepingCount;
        case VANILLA_PHYSICS_PROFILE_PAIRS:           return (double)stats.pairCount;
        case VANILLA_PHYSICS_PROFILE_CONTACTS:        return (double)stats.contactCount;
        case VANILLA_PHYSICS_PROFILE_THREADS:         return (double)stats.threadCount;
        case VANILLA_PHYSICS_PROFILE_STEP_INDEX:      return (double)stepIndex;
        default:                                      return 0.0;
    }
}

VANILLA_EXPORT const char* VANILLA_PHYSICS_getProfileName(uint32_t value) {
    return value < VANILLA_PHYSICS_PROFILE_COUNT ? profileNames[value] : "";
}

VANILLA_EXPORT uint32_t VANILLA_PHYSICS_getProfileValueCount(void) { return VANILLA_PHYSICS_PROFILE_COUNT; }

/* 0..1 between the last two steps (getTransforms already uses it). */
VANILLA_EXPORT float VANILLA_PHYSICS_getAlpha(void) { return currentAlpha(); }

/* ---------------------------------------------------------------- manual stepping (lockstep, replays) */

/* on: loop() stops stepping; the game calls VANILLA_PHYSICS_step() once per simulation tick (main thread, e.g. once
   per VANILLA_NETWORK tick that every player's inputs arrived for) and setAlpha() for drawing between steps. The
   forces of addForce / addTorque given before a step act on exactly that step (force x stepTime). Switching drops
   what the accumulator held. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setManualStep(uint32_t on) {
    REQUIRE_STARTED();
    manualStep = on != 0;
    accumulator = 0.0;
    manualAlpha = 1.0f;
    stats.stepsLastTick = 0;
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT uint32_t VANILLA_PHYSICS_getManualStep(void) { return manualStep ? 1u : 0u; }

/* Manual mode: one fixed step of stepTime now. Same results as the steps loop() runs. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_step(void) {
    REQUIRE_STARTED();
    if (!manualStep) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    const double t0 = nowMs();
    foldFrameForces((float)stepTime);
    step();
    if (forceCount > 0) { dropSpentForces(0.0f); }
    tickMs = nowMs() - t0;
    stats.stepsLastTick = 1;
    manualAlpha = 0.0f;
    return VANILLA_PHYSICS_SUCCESS;
}

/* Manual mode: where between the last two steps to draw (0 = the previous step, 1 = the last one). */
VANILLA_EXPORT void VANILLA_PHYSICS_setAlpha(float alpha) {
    manualAlpha = alpha > 1.0f ? 1.0f : (alpha < 0.0f ? 0.0f : alpha);
}

/* A 64-bit fingerprint of the simulation: step index, gravity and every body's handle, pose, velocity and sleep
   state, bit for bit, in body order (which only depends on the API call sequence). Two runs that got the same
   calls in the same order give the same hash on any machine / thread count / SIMD width; the first step where
   they differ is where a desync started. About 1 ms per 100k bodies. */
static inline uint64_t hashWord(uint64_t h, uint32_t w) {
    h ^= w;
    h *= 0x100000001B3ull;
    return h ^ (h >> 29);
}
static inline uint64_t hashFloat(uint64_t h, float f) {
    uint32_t w;
    memcpy(&w, &f, 4);
    return hashWord(h, w);
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getStateHash(uint64_t* outHash) {
    REQUIRE_STARTED();
    if (!outHash) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    uint64_t h = 0xCBF29CE484222325ull;
    h = hashWord(h, (uint32_t)stepIndex);
    h = hashWord(h, (uint32_t)(stepIndex >> 32));
    h = hashFloat(h, gravity.x); h = hashFloat(h, gravity.y); h = hashFloat(h, gravity.z);
    h = hashWord(h, count);
    for (uint32_t i = 0; i < count; i++) {
        h = hashWord(h, dSlot[i]);
        h = hashWord(h, slotGen[dSlot[i]] | ((uint32_t)dType[i] << 16) | ((uint32_t)dSleeping[i] << 24));
        if (dType[i] == VANILLA_PHYSICS_BODY_STATIC) { continue; }
        h = hashFloat(h, dPos[i].x); h = hashFloat(h, dPos[i].y); h = hashFloat(h, dPos[i].z);
        h = hashFloat(h, dRot[i].x); h = hashFloat(h, dRot[i].y); h = hashFloat(h, dRot[i].z); h = hashFloat(h, dRot[i].w);
        h = hashFloat(h, dLinVel[i].x); h = hashFloat(h, dLinVel[i].y); h = hashFloat(h, dLinVel[i].z);
        h = hashFloat(h, dAngVel[i].x); h = hashFloat(h, dAngVel[i].y); h = hashFloat(h, dAngVel[i].z);
    }
    *outHash = h;
    return VANILLA_PHYSICS_SUCCESS;
}

/* ---------------------------------------------------------------- settings */

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_setStepTime(double seconds) {
    if (didstart) { return VANILLA_PHYSICS_ERR_ALREADY_STARTED; }
    if (!(seconds >= 1.0 / 1000.0 && seconds <= 1.0 / 10.0)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    stepTime = seconds;
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_setMaxSubsteps(uint32_t substeps) {
    if (substeps == 0 || substeps > 64) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    maxSubsteps = substeps;
    return VANILLA_PHYSICS_SUCCESS;
}

/* Threads for the step, the caller included (0 = auto: half the CPUs, at most 8; 1 = single-threaded). Results
   are the same for any count. Before ANYCORE starts the module. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_setThreadCount(uint32_t threads) {
    if (didstart) { return VANILLA_PHYSICS_ERR_ALREADY_STARTED; }
    if (threads > JOBS_MAX_THREADS) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    threadCount = threads;
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_setSimdWidth(uint32_t width) {
    if (didstart) { return VANILLA_PHYSICS_ERR_ALREADY_STARTED; }
    if (width != 0 && width != 1 && width != 4 && width != 8) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    simdWidth = width;
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT uint32_t VANILLA_getSimdWidth(void) { return kernel ? kernel->width : pickKernel(simdWidth)->width; }

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_setBodyLimit(uint32_t limit) {
    if (didstart) { return VANILLA_PHYSICS_ERR_ALREADY_STARTED; }
    if (limit == 0 || limit > VANILLA_PHYSICS_BODY_LIMIT_MAX) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    bodyLimit = limit;
    return VANILLA_PHYSICS_SUCCESS;
}
