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

#include "phys_bvh.h"
#include "configuration.h"
#include <string.h>
#include <stdlib.h>
#include "phys_jobs.h"

#define BVH_STACK 128

static void* reserve(size_t bytes) {
    void* p = VANILLA_mmap(bytes);
    return p == VANILLA_MAP_FAILED ? NULL : p;
}

static void release(void* p, size_t bytes) { if (p) { VANILLA_munmap(p, bytes); } }

bool bvhInit(Bvh* b, uint32_t cap) {
    memset(b, 0, sizeof(*b));
    b->capacity = cap;
    b->root = BVH_INVALID;
    const size_t n = cap ? cap : 1;
    b->nodes      = reserve(n * sizeof(BvhNode));
    b->nodeParent = reserve(n * sizeof(uint32_t));
    b->leafBox    = reserve(n * sizeof(Box3));
    b->leafSlot   = reserve(n * sizeof(uint32_t));
    b->leafGen    = reserve(n * sizeof(uint16_t));
    b->leafParent = reserve(n * sizeof(uint32_t));
    b->inBox      = reserve(n * sizeof(Box3));
    b->inSlot     = reserve(n * sizeof(uint32_t));
    b->inGen      = reserve(n * sizeof(uint16_t));
    b->keys       = reserve(n * sizeof(uint32_t));
    b->keysTmp    = reserve(n * sizeof(uint32_t));
    b->order      = reserve(n * sizeof(uint32_t));
    b->orderTmp   = reserve(n * sizeof(uint32_t));
    b->visits     = reserve(n);
    return b->nodes && b->nodeParent && b->leafBox && b->leafSlot && b->leafGen && b->leafParent && b->inBox &&
           b->inSlot && b->inGen && b->keys && b->keysTmp && b->order && b->orderTmp && b->visits;
}

void bvhFree(Bvh* b) {
    const size_t n = b->capacity ? b->capacity : 1;
    release(b->nodes, n * sizeof(BvhNode));
    release(b->nodeParent, n * sizeof(uint32_t));
    release(b->leafBox, n * sizeof(Box3));
    release(b->leafSlot, n * sizeof(uint32_t));
    release(b->leafGen, n * sizeof(uint16_t));
    release(b->leafParent, n * sizeof(uint32_t));
    release(b->inBox, n * sizeof(Box3));
    release(b->inSlot, n * sizeof(uint32_t));
    release(b->inGen, n * sizeof(uint16_t));
    release(b->keys, n * sizeof(uint32_t));
    release(b->keysTmp, n * sizeof(uint32_t));
    release(b->order, n * sizeof(uint32_t));
    release(b->orderTmp, n * sizeof(uint32_t));
    release(b->visits, n);
    memset(b, 0, sizeof(*b));
    b->root = BVH_INVALID;
}

/* ---------------------------------------------------------------- build */

static uint32_t expandBits(uint32_t v) {   /* 10 bits -> every third bit of 30 */
    v = (v * 0x00010001u) & 0xFF0000FFu;
    v = (v * 0x00000101u) & 0x0F00F00Fu;
    v = (v * 0x00000011u) & 0xC30C30C3u;
    v = (v * 0x00000005u) & 0x49249249u;
    return v;
}

static uint32_t quantize(float v, float lo, float scale) {
    float q = (v - lo) * scale;
    if (!(q > 0.0f)) { return 0; }
    if (q > 1023.0f) { return 1023; }
    return (uint32_t)q;
}

/* Common prefix length of sorted keys i and j (ties broken by position, Karras 2012). -1 out of range. */
static inline int delta(const uint32_t* k, int n, int i, int j) {
    if (j < 0 || j >= n) { return -1; }
    const uint32_t x = k[i] ^ k[j];
    if (x) { return __builtin_clz(x); }
    return 32 + __builtin_clz((uint32_t)i ^ (uint32_t)j);
}

/* ---------------------------------------------------------------- build (parallel, fixed blocks) */

#define BUILD_GRAIN 8192

typedef struct {
    Bvh* b;
    uint32_t count;
    uint32_t* leafOf;
    V3 lo;
    float sx, sy, sz;
    uint32_t shift;
    uint32_t *k, *kt, *o, *ot;
} BuildCtx;

static V3*       blockLo;      /* per block: centre bounds */
static V3*       blockHi;
static uint32_t* blockHist;    /* per block: 1024 digit counts -> scatter offsets */
static uint32_t  blockCapacity;

static bool reserveBlocks(uint32_t blocks) {
    if (blocks <= blockCapacity) { return true; }
    V3* lo = realloc(blockLo, (size_t)blocks * sizeof(V3));
    if (lo) { blockLo = lo; }
    V3* hi = realloc(blockHi, (size_t)blocks * sizeof(V3));
    if (hi) { blockHi = hi; }
    uint32_t* h = realloc(blockHist, (size_t)blocks * 1024 * sizeof(uint32_t));
    if (h) { blockHist = h; }
    if (!lo || !hi || !h) { return false; }
    blockCapacity = blocks;
    return true;
}

void bvhReleaseScratch(void) {
    free(blockLo); free(blockHi); free(blockHist);
    blockLo = blockHi = NULL;
    blockHist = NULL;
    blockCapacity = 0;
}

static inline V3 boxCenter(Box3 b) { return v3Mul(v3Add(b.min, b.max), 0.5f); }

static void jobCenters(void* ctx, uint32_t begin, uint32_t end) {
    const BuildCtx* c = ctx;
    V3 lo = boxCenter(c->b->inBox[begin]), hi = lo;
    for (uint32_t i = begin + 1; i < end; i++) {
        const V3 p = boxCenter(c->b->inBox[i]);
        lo = v3Min(lo, p);
        hi = v3Max(hi, p);
    }
    blockLo[begin / BUILD_GRAIN] = lo;
    blockHi[begin / BUILD_GRAIN] = hi;
}

static void jobKeys(void* ctx, uint32_t begin, uint32_t end) {
    const BuildCtx* c = ctx;
    for (uint32_t i = begin; i < end; i++) {
        const V3 p = boxCenter(c->b->inBox[i]);
        c->k[i] = (expandBits(quantize(p.x, c->lo.x, c->sx)) << 2) | (expandBits(quantize(p.y, c->lo.y, c->sy)) << 1) |
                  expandBits(quantize(p.z, c->lo.z, c->sz));
        c->o[i] = i;
    }
}

static void jobHistogram(void* ctx, uint32_t begin, uint32_t end) {
    const BuildCtx* c = ctx;
    uint32_t* hist = &blockHist[(size_t)(begin / BUILD_GRAIN) * 1024];
    memset(hist, 0, 1024 * sizeof(uint32_t));
    for (uint32_t i = begin; i < end; i++) { hist[(c->k[i] >> c->shift) & 1023u]++; }
}

static void jobScatter(void* ctx, uint32_t begin, uint32_t end) {   /* stable: each block writes its own ranges */
    const BuildCtx* c = ctx;
    uint32_t* offset = &blockHist[(size_t)(begin / BUILD_GRAIN) * 1024];
    for (uint32_t i = begin; i < end; i++) {
        const uint32_t dst = offset[(c->k[i] >> c->shift) & 1023u]++;
        c->kt[dst] = c->k[i];
        c->ot[dst] = c->o[i];
    }
}

static void jobLeaves(void* ctx, uint32_t begin, uint32_t end) {
    const BuildCtx* c = ctx;
    Bvh* b = c->b;
    for (uint32_t i = begin; i < end; i++) {
        const uint32_t src = c->o[i];
        b->leafBox[i]  = b->inBox[src];
        b->leafSlot[i] = b->inSlot[src];
        b->leafGen[i]  = b->inGen[src];
        if (c->leafOf) { c->leafOf[b->inSlot[src]] = i; }
    }
}

/* Karras 2012: internal node i from the sorted keys alone. */
static void jobNodes(void* ctx, uint32_t begin, uint32_t end) {
    const BuildCtx* c = ctx;
    Bvh* b = c->b;
    const uint32_t* k = c->k;
    const int n = (int)c->count;
    for (int i = (int)begin; i < (int)end; i++) {
        const int d = (delta(k, n, i, i + 1) - delta(k, n, i, i - 1)) >= 0 ? 1 : -1;
        const int dmin = delta(k, n, i, i - d);

        int lmax = 2;
        while (delta(k, n, i, i + lmax * d) > dmin) { lmax *= 2; }
        int l = 0;
        for (int t = lmax / 2; t >= 1; t /= 2) {
            if (delta(k, n, i, i + (l + t) * d) > dmin) { l += t; }
        }
        const int j = i + l * d;
        const int dnode = delta(k, n, i, j);

        int s = 0;
        for (int div = 2;; div *= 2) {
            const int t = (l + div - 1) / div;
            if (delta(k, n, i, i + (s + t) * d) > dnode) { s += t; }
            if (t <= 1) { break; }
        }
        const int gamma = i + s * d + (d < 0 ? d : 0);
        const int first = i < j ? i : j, last = i < j ? j : i;

        BvhNode* node = &b->nodes[i];
        if (first == gamma) { node->child[0] = BVH_LEAF | (uint32_t)gamma; b->leafParent[gamma] = (uint32_t)i; }
        else                { node->child[0] = (uint32_t)gamma; b->nodeParent[gamma] = (uint32_t)i; }
        if (last == gamma + 1) { node->child[1] = BVH_LEAF | (uint32_t)(gamma + 1); b->leafParent[gamma + 1] = (uint32_t)i; }
        else                   { node->child[1] = (uint32_t)(gamma + 1); b->nodeParent[gamma + 1] = (uint32_t)i; }
    }
}

/* Bounds bottom-up: each child writes its box into its parent; the second to arrive (atomic) goes on up.
   Unions are exact (min / max), so the arrival order never changes a box. */
static void jobBounds(void* ctx, uint32_t begin, uint32_t end) {
    const BuildCtx* c = ctx;
    Bvh* b = c->b;
    for (uint32_t i = begin; i < end; i++) {
        uint32_t ch = BVH_LEAF | i, p = b->leafParent[i];
        Box3 box = b->leafBox[i];
        while (p != BVH_INVALID) {
            BvhNode* node = &b->nodes[p];
            node->childBox[node->child[0] == ch ? 0 : 1] = box;
            if (__atomic_fetch_add(&b->visits[p], 1, __ATOMIC_ACQ_REL) == 0) { break; }
            box = box3Union(node->childBox[0], node->childBox[1]);
            ch = p;
            p = b->nodeParent[p];
        }
        if (p == BVH_INVALID && ch == 0) { b->rootBox = box; }
    }
}

void bvhBuild(Bvh* b, uint32_t count, uint32_t* leafOf) {
    b->count = count;
    if (count == 0) { b->root = BVH_INVALID; return; }
    const uint32_t blocks = jobsBlocks(count, BUILD_GRAIN);
    if (!reserveBlocks(blocks)) { b->count = 0; b->root = BVH_INVALID; return; }

    BuildCtx c = { b, count, leafOf, { 0.0f, 0.0f, 0.0f }, 0.0f, 0.0f, 0.0f, 0, b->keys, b->keysTmp, b->order, b->orderTmp };

    /* Morton keys of the leaf centres, in the bounds of the centres */
    jobsFor(count, BUILD_GRAIN, jobCenters, &c);
    V3 lo = blockLo[0], hi = blockHi[0];
    for (uint32_t i = 1; i < blocks; i++) { lo = v3Min(lo, blockLo[i]); hi = v3Max(hi, blockHi[i]); }
    const V3 ext = v3Sub(hi, lo);
    c.lo = lo;
    c.sx = ext.x > 0.0f ? 1023.0f / ext.x : 0.0f;
    c.sy = ext.y > 0.0f ? 1023.0f / ext.y : 0.0f;
    c.sz = ext.z > 0.0f ? 1023.0f / ext.z : 0.0f;
    jobsFor(count, BUILD_GRAIN, jobKeys, &c);

    /* stable LSD radix sort, 3 passes x 10 bits; offsets digit-major, block-minor (= the serial order) */
    for (c.shift = 0; c.shift < 30; c.shift += 10) {
        jobsFor(count, BUILD_GRAIN, jobHistogram, &c);
        uint32_t sum = 0;
        for (uint32_t d = 0; d < 1024; d++) {
            for (uint32_t bl = 0; bl < blocks; bl++) {
                uint32_t* h = &blockHist[(size_t)bl * 1024 + d];
                const uint32_t v = *h;
                *h = sum;
                sum += v;
            }
        }
        jobsFor(count, BUILD_GRAIN, jobScatter, &c);
        uint32_t* t = c.k; c.k = c.kt; c.kt = t;
        t = c.o; c.o = c.ot; c.ot = t;
    }
    b->keys = c.k; b->keysTmp = c.kt; b->order = c.o; b->orderTmp = c.ot;

    jobsFor(count, BUILD_GRAIN, jobLeaves, &c);

    if (count == 1) {
        b->root = BVH_LEAF | 0u;
        b->rootBox = b->leafBox[0];
        b->leafParent[0] = BVH_INVALID;
        return;
    }
    b->nodeParent[0] = BVH_INVALID;
    jobsFor(count - 1, BUILD_GRAIN, jobNodes, &c);
    b->root = 0;
    memset(b->visits, 0, (size_t)count - 1);
    jobsFor(count, BUILD_GRAIN, jobBounds, &c);
}

void bvhRefitLeaf(Bvh* b, uint32_t leaf, Box3 box) {
    if (leaf >= b->count) { return; }
    b->leafBox[leaf] = box;
    uint32_t c = BVH_LEAF | leaf, p = b->leafParent[leaf];
    while (p != BVH_INVALID) {
        BvhNode* node = &b->nodes[p];
        node->childBox[node->child[0] == c ? 0 : 1] = box;
        box = box3Union(node->childBox[0], node->childBox[1]);
        c = p;
        p = b->nodeParent[p];
    }
    b->rootBox = box;
}

/* ---------------------------------------------------------------- traversal */

void bvhQueryBox(const Bvh* b, Box3 box, BvhHitFn hit, void* ctx) {
    if (b->root == BVH_INVALID || !box3Overlap(box, b->rootBox)) { return; }
    if (b->root & BVH_LEAF) { hit(ctx, b, 0); return; }
    uint32_t stack[BVH_STACK];
    int top = 0;
    stack[top++] = b->root;
    while (top > 0) {
        const BvhNode* node = &b->nodes[stack[--top]];
        for (int k = 1; k >= 0; k--) {
            if (!box3Overlap(box, node->childBox[k])) { continue; }
            const uint32_t c = node->child[k];
            if (c & BVH_LEAF) { if (!hit(ctx, b, c & ~BVH_LEAF)) { return; } }
            else { stack[top++] = c; }
        }
    }
}

static inline float boxArea(Box3 b) {
    const V3 e = v3Sub(b.max, b.min);
    return e.x * e.y + e.y * e.z + e.z * e.x;
}

typedef BvhPairTask PairTask;
#define PAIR_STACK 1024

static void walkPairs(const Bvh* a, const Bvh* b, PairTask first, BvhPairFn fn, void* ctx) {
    PairTask stack[PAIR_STACK];
    int top = 0;
    stack[top++] = first;
    while (top > 0) {
        if (top > PAIR_STACK - 4) { return; }   /* cannot happen with depth <= 64; never overflow */
        const PairTask t = stack[--top];

        if (t.self) {
            const BvhNode* n = &a->nodes[t.x];
            for (int k = 0; k < 2; k++) {
                if (!(n->child[k] & BVH_LEAF)) { stack[top++] = (PairTask){ n->childBox[k], n->childBox[k], n->child[k], n->child[k], 1 }; }
            }
            if (box3Overlap(n->childBox[0], n->childBox[1])) {
                stack[top++] = (PairTask){ n->childBox[0], n->childBox[1], n->child[0], n->child[1], 0 };
            }
            continue;
        }

        const bool lx = (t.x & BVH_LEAF) != 0, ly = (t.y & BVH_LEAF) != 0;
        if (lx && ly) {
            if (!fn(ctx, t.x & ~BVH_LEAF, t.y & ~BVH_LEAF)) { return; }
            continue;
        }
        if (ly || (!lx && boxArea(t.bx) >= boxArea(t.by))) {   /* descend the bigger internal node */
            const BvhNode* n = &a->nodes[t.x];
            for (int k = 1; k >= 0; k--) {
                if (box3Overlap(n->childBox[k], t.by)) { stack[top++] = (PairTask){ n->childBox[k], t.by, n->child[k], t.y, 0 }; }
            }
        } else {
            const BvhNode* n = &b->nodes[t.y];
            for (int k = 1; k >= 0; k--) {
                if (box3Overlap(t.bx, n->childBox[k])) { stack[top++] = (PairTask){ t.bx, n->childBox[k], t.x, n->child[k], 0 }; }
            }
        }
    }
}

/* One step of walkPairs on a task: its subtasks, in the same order the walk would push them. */
static uint32_t expandTask(const Bvh* a, const Bvh* b, const BvhPairTask* t, BvhPairTask* out) {
    uint32_t n = 0;
    if (t->self) {
        const BvhNode* nd = &a->nodes[t->x];
        for (int k = 0; k < 2; k++) {
            if (!(nd->child[k] & BVH_LEAF)) { out[n++] = (BvhPairTask){ nd->childBox[k], nd->childBox[k], nd->child[k], nd->child[k], 1 }; }
        }
        if (box3Overlap(nd->childBox[0], nd->childBox[1])) { out[n++] = (BvhPairTask){ nd->childBox[0], nd->childBox[1], nd->child[0], nd->child[1], 0 }; }
        return n;
    }
    const bool lx = (t->x & BVH_LEAF) != 0, ly = (t->y & BVH_LEAF) != 0;
    if (ly || (!lx && boxArea(t->bx) >= boxArea(t->by))) {
        const BvhNode* nd = &a->nodes[t->x];
        for (int k = 1; k >= 0; k--) {
            if (box3Overlap(nd->childBox[k], t->by)) { out[n++] = (BvhPairTask){ nd->childBox[k], t->by, nd->child[k], t->y, 0 }; }
        }
    } else {
        const BvhNode* nd = &b->nodes[t->y];
        for (int k = 1; k >= 0; k--) {
            if (box3Overlap(t->bx, nd->childBox[k])) { out[n++] = (BvhPairTask){ t->bx, nd->childBox[k], t->x, nd->child[k], 0 }; }
        }
    }
    return n;
}

uint32_t bvhPairTasks(const Bvh* a, const Bvh* b, bool self, BvhPairTask* out, BvhPairTask* scratch, uint32_t max, uint32_t target) {
    if (max < 4) { return 0; }
    uint32_t n = 0;
    if (self) {
        if (a->root == BVH_INVALID || (a->root & BVH_LEAF)) { return 0; }
        out[n++] = (BvhPairTask){ a->rootBox, a->rootBox, a->root, a->root, 1 };
    } else {
        if (a->root == BVH_INVALID || b->root == BVH_INVALID || !box3Overlap(a->rootBox, b->rootBox)) { return 0; }
        out[n++] = (BvhPairTask){ a->rootBox, b->rootBox, a->root, b->root, 0 };
    }
    while (n < target) {   /* rounds: every task of the list split once, in order */
        uint32_t m = 0;
        bool split = false;
        for (uint32_t i = 0; i < n; i++) {
            const BvhPairTask* t = &out[i];
            const bool leaves = !t->self && (t->x & BVH_LEAF) && (t->y & BVH_LEAF);
            if (leaves || m + 3 + (n - i - 1) > max) { scratch[m++] = *t; continue; }
            m += expandTask(a, b, t, &scratch[m]);
            split = true;
        }
        memcpy(out, scratch, (size_t)m * sizeof(BvhPairTask));
        n = m;
        if (!split || n == 0) { break; }
    }
    return n;
}

void bvhWalkTask(const Bvh* a, const Bvh* b, const BvhPairTask* t, BvhPairFn fn, void* ctx) {
    walkPairs(a, b, *t, fn, ctx);
}

void bvhSelfPairs(const Bvh* b, BvhPairFn fn, void* ctx) {
    if (b->root == BVH_INVALID || (b->root & BVH_LEAF)) { return; }
    walkPairs(b, b, (PairTask){ b->rootBox, b->rootBox, b->root, b->root, 1 }, fn, ctx);
}

void bvhTreePairs(const Bvh* a, const Bvh* b, BvhPairFn fn, void* ctx) {
    if (a->root == BVH_INVALID || b->root == BVH_INVALID || !box3Overlap(a->rootBox, b->rootBox)) { return; }
    walkPairs(a, b, (PairTask){ a->rootBox, b->rootBox, a->root, b->root, 0 }, fn, ctx);
}

/* Slab test: entry distance or INFINITY. */
static inline float rayBoxEnter(Box3 bx, V3 o, V3 inv, float maxT) {
    float t1 = (bx.min.x - o.x) * inv.x, t2 = (bx.max.x - o.x) * inv.x;
    float tmin = fminf(t1, t2), tmax = fmaxf(t1, t2);
    t1 = (bx.min.y - o.y) * inv.y; t2 = (bx.max.y - o.y) * inv.y;
    tmin = fmaxf(tmin, fminf(t1, t2)); tmax = fminf(tmax, fmaxf(t1, t2));
    t1 = (bx.min.z - o.z) * inv.z; t2 = (bx.max.z - o.z) * inv.z;
    tmin = fmaxf(tmin, fminf(t1, t2)); tmax = fminf(tmax, fmaxf(t1, t2));
    if (tmax < 0.0f || tmin > tmax || tmin > maxT) { return INFINITY; }
    return tmin > 0.0f ? tmin : 0.0f;
}

static inline float safeInv(float d) {
    if (fabsf(d) < 1e-20f) { return d < 0.0f ? -1e30f : 1e30f; }
    return 1.0f / d;
}

void bvhRaycast(const Bvh* b, V3 o, V3 dir, float maxT, BvhRayFn hit, void* ctx) {
    if (b->root == BVH_INVALID) { return; }
    const V3 inv = { safeInv(dir.x), safeInv(dir.y), safeInv(dir.z) };
    if (rayBoxEnter(b->rootBox, o, inv, maxT) == INFINITY) { return; }
    if (b->root & BVH_LEAF) { hit(ctx, b, 0, &maxT); return; }

    uint32_t stack[BVH_STACK];
    float    enter[BVH_STACK];
    int top = 0;
    stack[top] = b->root; enter[top] = 0.0f; top++;
    while (top > 0) {
        top--;
        if (enter[top] > maxT) { continue; }
        const BvhNode* node = &b->nodes[stack[top]];
        float t[2];
        for (int k = 0; k < 2; k++) { t[k] = rayBoxEnter(node->childBox[k], o, inv, maxT); }
        const int nearK = t[0] <= t[1] ? 0 : 1;
        /* visit the near child first: leaves right away, internal nodes pushed far-then-near */
        for (int pass = 0; pass < 2; pass++) {
            const int k = pass == 0 ? nearK : 1 - nearK;
            if (t[k] == INFINITY || t[k] > maxT) { continue; }
            const uint32_t c = node->child[k];
            if (c & BVH_LEAF) { if (!hit(ctx, b, c & ~BVH_LEAF, &maxT)) { return; } }
        }
        for (int pass = 0; pass < 2; pass++) {
            const int k = pass == 0 ? 1 - nearK : nearK;
            const uint32_t c = node->child[k];
            if (t[k] == INFINITY || (c & BVH_LEAF)) { continue; }
            stack[top] = c; enter[top] = t[k]; top++;
        }
    }
}
