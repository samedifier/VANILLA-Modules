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

#ifndef AUDIO_RING_H
#define AUDIO_RING_H

/*
 * Single producer (module thread: mixer) / single consumer (device callback) ring of interleaved float frames.
 * capacityFrames is a power of two. Positions only grow; index = position & mask.
 */

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    float*   data;
    uint32_t channels;
    uint32_t capacityFrames;
    uint32_t mask;
    _Atomic uint64_t writePos;
    _Atomic uint64_t readPos;
} AudioRing;

static inline uint32_t audioRingFilled(AudioRing* r) {
    return (uint32_t)(atomic_load_explicit(&r->writePos, memory_order_acquire) -
                      atomic_load_explicit(&r->readPos,  memory_order_acquire));
}

/* Producer: copies frameCount frames (caller checks free space). */
static inline void audioRingWrite(AudioRing* r, const float* frames, uint32_t frameCount) {
    uint64_t w     = atomic_load_explicit(&r->writePos, memory_order_relaxed);
    uint32_t start = (uint32_t)(w & r->mask);
    uint32_t first = r->capacityFrames - start;
    if (first > frameCount) { first = frameCount; }

    memcpy(r->data + (size_t)start * r->channels, frames, (size_t)first * r->channels * sizeof(float));
    if (frameCount > first) {
        memcpy(r->data, frames + (size_t)first * r->channels, (size_t)(frameCount - first) * r->channels * sizeof(float));
    }
    atomic_store_explicit(&r->writePos, w + frameCount, memory_order_release);
}

/* Consumer: copies up to frameCount frames, returns how many it got. */
static inline uint32_t audioRingRead(AudioRing* r, float* out, uint32_t frameCount) {
    uint64_t rp    = atomic_load_explicit(&r->readPos,  memory_order_relaxed);
    uint64_t wp    = atomic_load_explicit(&r->writePos, memory_order_acquire);
    uint32_t avail = (uint32_t)(wp - rp);
    if (frameCount > avail) { frameCount = avail; }

    uint32_t start = (uint32_t)(rp & r->mask);
    uint32_t first = r->capacityFrames - start;
    if (first > frameCount) { first = frameCount; }

    memcpy(out, r->data + (size_t)start * r->channels, (size_t)first * r->channels * sizeof(float));
    if (frameCount > first) {
        memcpy(out + (size_t)first * r->channels, r->data, (size_t)(frameCount - first) * r->channels * sizeof(float));
    }
    atomic_store_explicit(&r->readPos, rp + frameCount, memory_order_release);
    return frameCount;
}

#endif // AUDIO_RING_H
