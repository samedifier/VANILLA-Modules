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

#include "main.h"
#include "vanilla_window_threading.h"
#include "vanilla_analyzer.h"

#include "vanilla_platform.h"
#include <stdint.h>
#include <stddef.h>

VANILLA_Thread* VANILLA_workers = NULL;
uint16_t* VANILLA_workerIndices = NULL;
uint16_t VANILLA_workerCount = 1;

static bool* VANILLA_workerReady = NULL;
static uint16_t VANILLA_createdWorkerCount = 0;

static bool didconfigthreading = false;
static bool VANILLA_threadingRunning = false;

static uint16_t VANILLA_activeWorkerCount = 0;
static uint16_t VANILLA_completedWorkerCount = 0;

static VANILLA_Mutex VANILLA_threadMutex = VANILLA_MUTEX_INITIALIZER;
static VANILLA_Cond  VANILLA_workCond   = VANILLA_COND_INITIALIZER;
static VANILLA_Cond  VANILLA_doneCond   = VANILLA_COND_INITIALIZER;

static VANILLA_THREAD_FN(VANILLA_workerMain) {
    uint16_t workerIndex = *(uint16_t*)arg;
    VANILLA_mutexLock(&VANILLA_threadMutex);

    while (VANILLA_threadingRunning) {
        while (!VANILLA_workerReady[workerIndex] && VANILLA_threadingRunning) {
            VANILLA_condWait(&VANILLA_workCond, &VANILLA_threadMutex);
        }

        if (!VANILLA_threadingRunning) { break; }

        VANILLA_workerReady[workerIndex] = false;
        uint16_t activeWorkers = VANILLA_activeWorkerCount;

        VANILLA_mutexUnlock(&VANILLA_threadMutex);

        VANILLA_analyzeTransformWorker(workerIndex, activeWorkers);

        VANILLA_mutexLock(&VANILLA_threadMutex);

        VANILLA_completedWorkerCount++;

        if (VANILLA_completedWorkerCount >= VANILLA_activeWorkerCount) {
            VANILLA_condSignal(&VANILLA_doneCond);
        }
    }

    VANILLA_mutexUnlock(&VANILLA_threadMutex);
    return VANILLA_THREAD_RETURN;
}

int VANILLA_ThreadingInit(void) {
    size_t workerBytes = (size_t)VANILLA_workerCount * sizeof(VANILLA_Thread);
    size_t indexBytes = (size_t)VANILLA_workerCount * sizeof(uint16_t);
    size_t readyBytes  = (size_t)VANILLA_workerCount * sizeof(bool);

    VANILLA_workers = VANILLA_mmap(workerBytes);
    VANILLA_workerIndices = VANILLA_mmap(indexBytes);
    VANILLA_workerReady = VANILLA_mmap(readyBytes);
    
    if (VANILLA_workers == NULL || VANILLA_workerReady == NULL || VANILLA_workerIndices == NULL) {
        if (VANILLA_workers != NULL) {
            VANILLA_munmap(VANILLA_workers, workerBytes);
            VANILLA_workers = NULL;
        }
        if (VANILLA_workerIndices != NULL) {
            VANILLA_munmap(VANILLA_workerIndices, indexBytes);
            VANILLA_workerIndices = NULL;
        }
        if (VANILLA_workerReady != NULL) {
            VANILLA_munmap(VANILLA_workerReady, readyBytes);
            VANILLA_workerReady = NULL;
        }        

        return 1;
    }

    for (uint16_t i = 0; i < VANILLA_workerCount; i++) { VANILLA_workerReady[i] = false; VANILLA_workerIndices[i] = i; }

    VANILLA_threadingRunning = true;
    for (uint16_t i = 0; i < VANILLA_workerCount; i++) {
        if (!VANILLA_threadCreate(&VANILLA_workers[i], VANILLA_workerMain, &VANILLA_workerIndices[i])) {
            VANILLA_mutexLock(&VANILLA_threadMutex);
            VANILLA_threadingRunning = false;
            VANILLA_condBroadcast(&VANILLA_workCond);
            VANILLA_mutexUnlock(&VANILLA_threadMutex);

            for (uint16_t j = 0; j < VANILLA_createdWorkerCount; j++) { VANILLA_threadJoin(VANILLA_workers[j]); }
            VANILLA_createdWorkerCount = 0;

            VANILLA_munmap(VANILLA_workers, workerBytes);
            VANILLA_munmap(VANILLA_workerReady, readyBytes);

            VANILLA_workers = NULL;
            VANILLA_workerReady = NULL;

            return 1;
        }
        VANILLA_createdWorkerCount++;
    }

    return 0;
}

void VANILLA_ThreadingStartTransforms(uint32_t dirtyChunkCount) {
    uint16_t activeWorkers = VANILLA_workerCount;
    if (dirtyChunkCount < activeWorkers) { activeWorkers = (uint16_t)dirtyChunkCount; }

    if (activeWorkers == 0) {
        VANILLA_activeWorkerCount = 0;
        return;
    }

    VANILLA_mutexLock(&VANILLA_threadMutex);

    VANILLA_activeWorkerCount = activeWorkers;
    VANILLA_completedWorkerCount = 0;

    for (uint16_t i = 0; i < activeWorkers; i++) { VANILLA_workerReady[i] = true; }
    VANILLA_condBroadcast(&VANILLA_workCond);

    VANILLA_mutexUnlock(&VANILLA_threadMutex);
}

void VANILLA_ThreadingWaitTransforms(void) {
    VANILLA_mutexLock(&VANILLA_threadMutex);

    while (VANILLA_completedWorkerCount < VANILLA_activeWorkerCount) {
        VANILLA_condWait(&VANILLA_doneCond, &VANILLA_threadMutex);
    }
    VANILLA_activeWorkerCount = 0;

    VANILLA_mutexUnlock(&VANILLA_threadMutex);
}

void VANILLA_ThreadingShutdown(void) {
    VANILLA_mutexLock(&VANILLA_threadMutex);

    VANILLA_threadingRunning = false;
    VANILLA_condBroadcast(&VANILLA_workCond);

    VANILLA_mutexUnlock(&VANILLA_threadMutex);

    for (uint16_t i = 0; i < VANILLA_createdWorkerCount; i++) { VANILLA_threadJoin(VANILLA_workers[i]); }
    VANILLA_createdWorkerCount = 0;

    if (VANILLA_workers != NULL) {
        VANILLA_munmap(VANILLA_workers, (size_t)VANILLA_workerCount * sizeof(VANILLA_Thread));
        VANILLA_workers = NULL;
    }
    if (VANILLA_workerIndices != NULL) {
        VANILLA_munmap(VANILLA_workerIndices, (size_t)VANILLA_workerCount * sizeof(uint16_t));
        VANILLA_workerIndices = NULL;
    }
    if (VANILLA_workerReady != NULL) {
        VANILLA_munmap(VANILLA_workerReady, (size_t)VANILLA_workerCount * sizeof(bool));
        VANILLA_workerReady = NULL;
    }    
}

VANILLA_EXPORT void VANILLA_setWorkerCount(uint16_t workerCount) {
    if (didconfigthreading == true) { return; }

    if (workerCount == 0) { workerCount = 1; }
    VANILLA_workerCount = workerCount;

    didconfigthreading = true;
}
