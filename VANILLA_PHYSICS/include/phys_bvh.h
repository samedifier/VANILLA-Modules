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

#ifndef PHYS_BVH_H
#define PHYS_BVH_H

#include <stdbool.h>
#include "phys_math.h"

/*
 * Linear BVH (Karras 2012): leaf centers -> 30-bit Morton codes -> stable radix sort -> each internal node
 * found independently from the sorted codes (no recursion, parallel later), bounds filled bottom-up.
 * Built from scratch each step for moving bodies (no fat bounds, no tree rotations: always tight), lazily for
 * static ones. Deterministic: same input order -> same tree, bit for bit.
 *
 * Leaves keep the body's slot + generation: a destroyed body's leaf stays until the next build and is skipped
 * (generation mismatch). A teleported body's leaf is refit in place (bvhRefitLeaf).
 */

#define BVH_LEAF    0x80000000u
#define BVH_INVALID 0xFFFFFFFFu

/* One cache line: the children's bounds live in the parent, so a traversal tests both children without
   touching them. */
typedef struct {
    Box3 childBox[2];
    uint32_t child[2];      /* BVH_LEAF | leaf index, or internal node index */
    uint32_t pad[2];
} BvhNode;

typedef struct {
    uint32_t capacity;
    uint32_t count;         /* leaves */
    uint32_t root;          /* encoded like a child; BVH_INVALID when empty */
    Box3     rootBox;

    BvhNode*  nodes;        /* count - 1 internal nodes */
    uint32_t* nodeParent;
    Box3*     leafBox;      /* leaves in Morton order */
    uint32_t* leafSlot;
    uint16_t* leafGen;
    uint32_t* leafParent;

    /* build input: fill inBox / inSlot / inGen [0, count) then call bvhBuild */
    Box3*     inBox;
    uint32_t* inSlot;
    uint16_t* inGen;

    /* scratch */
    uint32_t* keys;
    uint32_t* keysTmp;
    uint32_t* order;
    uint32_t* orderTmp;
    uint8_t*  visits;
} Bvh;

bool bvhInit(Bvh* b, uint32_t capacity);
void bvhFree(Bvh* b);
void bvhReleaseScratch(void);   /* the build's shared per-block scratch (module clean) */

/* leafOf[slot] = leaf index of every built leaf (shared slot table). */
void bvhBuild(Bvh* b, uint32_t count, uint32_t* leafOf);

/* New bounds for one leaf, parents recomputed up to the root. */
void bvhRefitLeaf(Bvh* b, uint32_t leaf, Box3 box);

/* Calls hit for every leaf whose bounds overlap box. hit returns false to stop. */
typedef bool (*BvhHitFn)(void* ctx, const Bvh* b, uint32_t leaf);
void bvhQueryBox(const Bvh* b, Box3 box, BvhHitFn hit, void* ctx);

/* Every overlapping leaf pair, by walking the tree(s) against each other (far fewer node tests than one query
   per leaf). Self: each pair once. fn returns false to stop. */
typedef bool (*BvhPairFn)(void* ctx, uint32_t leafA, uint32_t leafB);
void bvhSelfPairs(const Bvh* b, BvhPairFn fn, void* ctx);
void bvhTreePairs(const Bvh* a, const Bvh* b, BvhPairFn fn, void* ctx);   /* leafA in a, leafB in b */

/* The same walks split into independent tasks (parallel): rounds of splitting every task once, in order, until
   there are >= target (or nothing splits). Walking every task, in order, gives the walk's pairs. out / scratch
   hold max tasks each. */
typedef struct { Box3 bx, by; uint32_t x, y, self; } BvhPairTask;   /* x in a, y in b (self: x's subtree) */
uint32_t bvhPairTasks(const Bvh* a, const Bvh* b, bool self, BvhPairTask* out, BvhPairTask* scratch, uint32_t max, uint32_t target);
void     bvhWalkTask(const Bvh* a, const Bvh* b, const BvhPairTask* task, BvhPairFn fn, void* ctx);

/* Near-first traversal; hit may shrink *maxT (closest hit search). */
typedef bool (*BvhRayFn)(void* ctx, const Bvh* b, uint32_t leaf, float* maxT);
void bvhRaycast(const Bvh* b, V3 origin, V3 dir, float maxT, BvhRayFn hit, void* ctx);

#endif // PHYS_BVH_H
