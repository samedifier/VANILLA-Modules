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

/*
 * The place where a VANILLA module talks to the operating system (besides VANILLA_mmap in configuration.h):
 * threads, mutexes, condition variables, semaphores, the monotonic clock, sleeping, CPU count and aligned memory.
 * The same file is shared by every module (copied, like primitives.h).
 * Linux / POSIX: pthread + clock_gettime. Windows: Win32 (SRWLOCK, CONDITION_VARIABLE, QPC, waitable timers).
 * Thread / mutex / cond types come from primitives.h (ANYCORE_Thread, ANYCORE_Mutex, ANYCORE_Cond).
 */

#ifndef VANILLA_PLATFORM_H
#define VANILLA_PLATFORM_H

#include "configuration.h"
#include "primitives.h"

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

typedef ANYCORE_Thread VANILLA_Thread;
typedef ANYCORE_Mutex  VANILLA_Mutex;
typedef ANYCORE_Cond   VANILLA_Cond;

#if defined(_WIN32)

#include <malloc.h>

/* Thread entry point: declare with VANILLA_THREAD_FN(name) and end with return VANILLA_THREAD_RETURN. */
#define VANILLA_THREAD_FN(name) DWORD WINAPI name(void* arg)
#define VANILLA_THREAD_RETURN 0
typedef DWORD (WINAPI *VANILLA_ThreadFn)(void*);

/* Static initializers (SRWLOCK_INIT / CONDITION_VARIABLE_INIT are all zero). */
#define VANILLA_MUTEX_INITIALIZER { 0 }
#define VANILLA_COND_INITIALIZER  { 0 }

static inline bool VANILLA_threadCreate(VANILLA_Thread* t, VANILLA_ThreadFn fn, void* arg) {
    *t = CreateThread(NULL, 0, fn, arg, 0, NULL);
    return *t != NULL;
}
static inline void VANILLA_threadJoin(VANILLA_Thread t) { WaitForSingleObject((HANDLE)t, INFINITE); CloseHandle((HANDLE)t); }

static inline void VANILLA_mutexInit(VANILLA_Mutex* m)    { InitializeSRWLock((PSRWLOCK)m); }
static inline void VANILLA_mutexDestroy(VANILLA_Mutex* m) { (void)m; }
static inline void VANILLA_mutexLock(VANILLA_Mutex* m)    { AcquireSRWLockExclusive((PSRWLOCK)m); }
static inline void VANILLA_mutexUnlock(VANILLA_Mutex* m)  { ReleaseSRWLockExclusive((PSRWLOCK)m); }

static inline void VANILLA_condInit(VANILLA_Cond* c)      { InitializeConditionVariable((PCONDITION_VARIABLE)c); }
static inline void VANILLA_condDestroy(VANILLA_Cond* c)   { (void)c; }
static inline void VANILLA_condWait(VANILLA_Cond* c, VANILLA_Mutex* m) {
    SleepConditionVariableSRW((PCONDITION_VARIABLE)c, (PSRWLOCK)m, INFINITE, 0);
}
static inline void VANILLA_condSignal(VANILLA_Cond* c)    { WakeConditionVariable((PCONDITION_VARIABLE)c); }
static inline void VANILLA_condBroadcast(VANILLA_Cond* c) { WakeAllConditionVariable((PCONDITION_VARIABLE)c); }

/* Counting semaphore. */
typedef HANDLE VANILLA_Semaphore;
static inline bool VANILLA_semInit(VANILLA_Semaphore* s)    { *s = CreateSemaphoreA(NULL, 0, 0x7FFFFFFF, NULL); return *s != NULL; }
static inline void VANILLA_semDestroy(VANILLA_Semaphore* s) { if (*s) { CloseHandle(*s); *s = NULL; } }
static inline void VANILLA_semPost(VANILLA_Semaphore* s)    { ReleaseSemaphore(*s, 1, NULL); }
static inline bool VANILLA_semTryWait(VANILLA_Semaphore* s) { return WaitForSingleObject(*s, 0) == WAIT_OBJECT_0; }
/* Waits up to timeoutNs; true = taken, false = timed out. */
static inline bool VANILLA_semTimedWait(VANILLA_Semaphore* s, uint64_t timeoutNs) {
    DWORD ms = (DWORD)((timeoutNs + 999999ULL) / 1000000ULL);
    return WaitForSingleObject(*s, ms) == WAIT_OBJECT_0;
}

/* Monotonic clock in nanoseconds. */
static inline uint64_t VANILLA_nowNs(void) {
    static LARGE_INTEGER freq;
    if (freq.QuadPart == 0) { QueryPerformanceFrequency(&freq); }
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    uint64_t f = (uint64_t)freq.QuadPart, v = (uint64_t)c.QuadPart;
    return (v / f) * 1000000000ULL + (v % f) * 1000000000ULL / f;
}

/* Sleeps about ns nanoseconds. Uses a high resolution waitable timer (Windows 10 1803+), so short sleeps are
   not rounded up to the 15.6 ms scheduler tick; falls back to Sleep(). One timer per thread. */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    #define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static inline void VANILLA_sleepNs(uint64_t ns) {
    static __thread HANDLE timer;
    static __thread bool   tried;
    if (!tried) {
        tried = true;
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    if (timer) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(ns / 100ULL);   /* relative, 100 ns units */
        if (due.QuadPart == 0) { due.QuadPart = -1; }
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) { WaitForSingleObject(timer, INFINITE); return; }
    }
    Sleep((DWORD)((ns + 999999ULL) / 1000000ULL));
}

static inline uint32_t VANILLA_cpuCount(void) {
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n > 0 ? (uint32_t)n : 1;
}

/* Aligned heap memory (free only with VANILLA_alignedFree). */
static inline void* VANILLA_alignedAlloc(size_t alignment, size_t size) { return _aligned_malloc(size, alignment); }
static inline void  VANILLA_alignedFree(void* p)                        { _aligned_free(p); }

#else

#include <pthread.h>
#include <semaphore.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>

#define VANILLA_THREAD_FN(name) void* name(void* arg)
#define VANILLA_THREAD_RETURN NULL
typedef void* (*VANILLA_ThreadFn)(void*);

#define VANILLA_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#define VANILLA_COND_INITIALIZER  PTHREAD_COND_INITIALIZER

static inline bool VANILLA_threadCreate(VANILLA_Thread* t, VANILLA_ThreadFn fn, void* arg) {
    return pthread_create(t, NULL, fn, arg) == 0;
}
static inline void VANILLA_threadJoin(VANILLA_Thread t) { pthread_join(t, NULL); }

static inline void VANILLA_mutexInit(VANILLA_Mutex* m)    { pthread_mutex_init(m, NULL); }
static inline void VANILLA_mutexDestroy(VANILLA_Mutex* m) { pthread_mutex_destroy(m); }
static inline void VANILLA_mutexLock(VANILLA_Mutex* m)    { pthread_mutex_lock(m); }
static inline void VANILLA_mutexUnlock(VANILLA_Mutex* m)  { pthread_mutex_unlock(m); }

static inline void VANILLA_condInit(VANILLA_Cond* c)      { pthread_cond_init(c, NULL); }
static inline void VANILLA_condDestroy(VANILLA_Cond* c)   { pthread_cond_destroy(c); }
static inline void VANILLA_condWait(VANILLA_Cond* c, VANILLA_Mutex* m) { pthread_cond_wait(c, m); }
static inline void VANILLA_condSignal(VANILLA_Cond* c)    { pthread_cond_signal(c); }
static inline void VANILLA_condBroadcast(VANILLA_Cond* c) { pthread_cond_broadcast(c); }

typedef sem_t VANILLA_Semaphore;
static inline bool VANILLA_semInit(VANILLA_Semaphore* s)    { return sem_init(s, 0, 0) == 0; }
static inline void VANILLA_semDestroy(VANILLA_Semaphore* s) { sem_destroy(s); }
static inline void VANILLA_semPost(VANILLA_Semaphore* s)    { sem_post(s); }
static inline bool VANILLA_semTryWait(VANILLA_Semaphore* s) { return sem_trywait(s) == 0; }
static inline bool VANILLA_semTimedWait(VANILLA_Semaphore* s, uint64_t timeoutNs) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + timeoutNs;
    ts.tv_sec  += (time_t)(ns / 1000000000ULL);
    ts.tv_nsec  = (long)(ns % 1000000000ULL);
    while (sem_timedwait(s, &ts) != 0) {
        if (errno != EINTR) { return false; }
    }
    return true;
}

static inline uint64_t VANILLA_nowNs(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static inline void VANILLA_sleepNs(uint64_t ns) {
    struct timespec t = { (time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL) };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

static inline uint32_t VANILLA_cpuCount(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint32_t)n : 1;
}

static inline void* VANILLA_alignedAlloc(size_t alignment, size_t size) { return aligned_alloc(alignment, size); }
static inline void  VANILLA_alignedFree(void* p)                        { free(p); }

#endif

#endif // VANILLA_PLATFORM_H
