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

#ifndef PHYS_JOBS_H
#define PHYS_JOBS_H

/*
 * Worker pool for the step (and main-thread API calls: never both at once, ANYCORE runs them in turn).
 *
 * jobsFor splits [0, count) into FIXED blocks of `grain` (block b = [b * grain, min(count, (b + 1) * grain))):
 * which thread runs a block changes from run to run, the blocks never do. A job writes only its own block's
 * outputs (or per-block slots, merged in block order afterwards), so results are bit for bit the same for any
 * thread count, 1 included. The calling thread works too; jobsFor returns when every block is done.
 *
 * Idle workers spin briefly (the step dispatches many small jobs back to back), then sleep.
 */

#include <stdbool.h>
#include <stdint.h>

#define JOBS_MAX_THREADS 32

typedef void (*JobFn)(void* ctx, uint32_t begin, uint32_t end);

bool     jobsStart(uint32_t threads);   /* threads in all, the caller included (1 = no workers) */
void     jobsStop(void);
uint32_t jobsThreads(void);
void     jobsFor(uint32_t count, uint32_t grain, JobFn fn, void* ctx);

static inline uint32_t jobsBlocks(uint32_t count, uint32_t grain) { return (count + grain - 1) / grain; }

#endif // PHYS_JOBS_H
