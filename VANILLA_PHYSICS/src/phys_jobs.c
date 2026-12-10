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

#include "phys_jobs.h"
#include "vanilla_platform.h"

#include <stdatomic.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define CPU_RELAX() _mm_pause()
#else
#define CPU_RELAX() ((void)0)
#endif

#define SPIN_ROUNDS 20000   /* ~0.1-0.5 ms of spinning before a worker sleeps */

static VANILLA_Thread  workers[JOBS_MAX_THREADS];
static uint32_t        workerCount;          /* threads besides the caller */
static VANILLA_Mutex   lock = VANILLA_MUTEX_INITIALIZER;
static VANILLA_Cond    wake = VANILLA_COND_INITIALIZER;
static _Atomic uint32_t generation;          /* +1 per job */
static _Atomic uint32_t sleepers;
static _Atomic uint32_t busy;                /* workers still in the current job */
static _Atomic uint32_t nextBlock;
static _Atomic bool     quit;

static JobFn    jobFn;
static void*    jobCtx;
static uint32_t jobCount, jobGrain, jobBlocks;

static void runBlocks(void) {
    for (;;) {
        const uint32_t b = atomic_fetch_add_explicit(&nextBlock, 1, memory_order_relaxed);
        if (b >= jobBlocks) { return; }
        const uint32_t begin = b * jobGrain;
        const uint32_t end = jobCount - begin < jobGrain ? jobCount : begin + jobGrain;
        jobFn(jobCtx, begin, end);
    }
}

static VANILLA_THREAD_FN(workerMain) {
    uint32_t seen = (uint32_t)(uintptr_t)arg;   /* the generation when it was made: the first job is never missed */
    for (;;) {
        uint32_t spins = 0;
        while (atomic_load(&generation) == seen && !atomic_load(&quit)) {
            if (++spins < SPIN_ROUNDS) { CPU_RELAX(); continue; }
            VANILLA_mutexLock(&lock);
            atomic_fetch_add(&sleepers, 1);
            while (atomic_load(&generation) == seen && !atomic_load(&quit)) { VANILLA_condWait(&wake, &lock); }
            atomic_fetch_sub(&sleepers, 1);
            VANILLA_mutexUnlock(&lock);
        }
        if (atomic_load(&quit)) { return VANILLA_THREAD_RETURN; }
        seen = atomic_load(&generation);
        runBlocks();
        atomic_fetch_sub_explicit(&busy, 1, memory_order_release);
    }
}

bool jobsStart(uint32_t threads) {
    jobsStop();
    if (threads < 1) { threads = 1; }
    if (threads > JOBS_MAX_THREADS) { threads = JOBS_MAX_THREADS; }
    atomic_store(&quit, false);
    for (uint32_t i = 0; i + 1 < threads; i++) {
        void* arg = (void*)(uintptr_t)atomic_load(&generation);
        if (!VANILLA_threadCreate(&workers[workerCount], workerMain, arg)) { break; }   /* fewer workers still work */
        workerCount++;
    }
    return true;
}

void jobsStop(void) {
    if (workerCount == 0) { return; }
    VANILLA_mutexLock(&lock);
    atomic_store(&quit, true);
    VANILLA_condBroadcast(&wake);
    VANILLA_mutexUnlock(&lock);
    for (uint32_t i = 0; i < workerCount; i++) { VANILLA_threadJoin(workers[i]); }
    workerCount = 0;
}

uint32_t jobsThreads(void) { return workerCount + 1; }

void jobsFor(uint32_t count, uint32_t grain, JobFn fn, void* ctx) {
    if (count == 0) { return; }
    if (grain == 0) { grain = 1; }
    if (workerCount == 0 || count <= grain) {   /* one block / no workers: same blocks, in order, here */
        for (uint32_t begin = 0; begin < count; begin += grain) { fn(ctx, begin, count - begin < grain ? count : begin + grain); }
        return;
    }
    jobFn = fn;
    jobCtx = ctx;
    jobCount = count;
    jobGrain = grain;
    jobBlocks = jobsBlocks(count, grain);
    atomic_store(&nextBlock, 0);
    atomic_store(&busy, workerCount);
    atomic_fetch_add(&generation, 1);            /* publishes the job (seq_cst) */
    if (atomic_load(&sleepers) > 0) {
        VANILLA_mutexLock(&lock);
        VANILLA_condBroadcast(&wake);
        VANILLA_mutexUnlock(&lock);
    }
    runBlocks();
    while (atomic_load_explicit(&busy, memory_order_acquire) != 0) { CPU_RELAX(); }
}
