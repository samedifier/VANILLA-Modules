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

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_PULSEAUDIO   /* PipeWire answers here through pipewire-pulse */
#define MA_ENABLE_ALSA
#define MA_ENABLE_JACK
#include "miniaudio.h"

#include "audio_device.h"
#include <errno.h>
#include <semaphore.h>
#include <stdio.h>
#include <time.h>

static ma_device device;
static bool      deviceOpen = false;
static sem_t     consumed;
static AudioRing* deviceRing = NULL;

static _Atomic uint64_t underruns = 0;
static _Atomic bool     primed    = false;

static void dataCallback(ma_device* dev, void* output, const void* input, ma_uint32 frameCount) {
    (void)input;
    float*   out = (float*)output;
    uint32_t got = audioRingRead(deviceRing, out, frameCount);

    if (got < frameCount) {
        memset(out + (size_t)got * dev->playback.channels, 0, (size_t)(frameCount - got) * dev->playback.channels * sizeof(float));
        if (atomic_load_explicit(&primed, memory_order_relaxed)) { atomic_fetch_add_explicit(&underruns, 1, memory_order_relaxed); }
    } else {
        atomic_store_explicit(&primed, true, memory_order_relaxed);
    }

    sem_post(&consumed);
}

bool audioDeviceOpen(AudioRing* ring, uint32_t sampleRate, uint32_t channels, uint32_t periodFrames) {
    if (deviceOpen || !ring) { return false; }
    deviceRing = ring;
    atomic_store(&underruns, 0);
    atomic_store(&primed, false);
    if (sem_init(&consumed, 0, 0) != 0) { return false; }

    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format    = ma_format_f32;
    config.playback.channels  = channels;
    config.sampleRate         = sampleRate;
    config.periodSizeInFrames = periodFrames;
    config.performanceProfile = ma_performance_profile_low_latency;
    config.noPreSilencedOutputBuffer = MA_TRUE;  /* the callback writes every sample */
    config.noFixedSizedCallback      = MA_TRUE;  /* no extra buffering inside miniaudio */
    config.dataCallback       = dataCallback;

    if (ma_device_init(NULL, &config, &device) != MA_SUCCESS) {
        printf("[VANILLA AUDIO] no output device\n");
        sem_destroy(&consumed);
        return false;
    }
    if (ma_device_start(&device) != MA_SUCCESS) {
        printf("[VANILLA AUDIO] output device did not start\n");
        ma_device_uninit(&device);
        sem_destroy(&consumed);
        return false;
    }

    deviceOpen = true;
    printf("[VANILLA AUDIO] output: %s, %s, %u Hz (hardware %u Hz), %u ch\n",
           audioDeviceBackendName(), device.playback.name, device.sampleRate,
           device.playback.internalSampleRate, device.playback.channels);
    return true;
}

void audioDeviceClose(void) {
    if (!deviceOpen) { return; }
    ma_device_uninit(&device);   /* waits for the callback to return */
    sem_destroy(&consumed);
    deviceOpen = false;
    deviceRing = NULL;
}

bool audioDeviceWait(uint32_t timeoutMs) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)timeoutMs * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += ts.tv_nsec / 1000000000L; ts.tv_nsec %= 1000000000L; }

    while (sem_timedwait(&consumed, &ts) != 0) {
        if (errno == EINTR) { continue; }
        return false;
    }
    /* Several callbacks may have run since the last wait: one pass refills for all of them. */
    while (sem_trywait(&consumed) == 0) {}
    return true;
}

uint64_t audioDeviceUnderruns(void) { return atomic_load(&underruns); }

const char* audioDeviceBackendName(void) {
    return deviceOpen ? ma_get_backend_name(device.pContext->backend) : "none";
}
