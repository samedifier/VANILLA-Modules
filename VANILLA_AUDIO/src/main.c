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

#include "main.h"
#include "vanilla_audio.h"
#include <stdio.h>
#include <time.h>

uint32_t ANYCOREBuildID = 0;
ANYCORE_Stream* stream  = NULL;

_Atomic int  moduleState = VANILLA_AUDIO_STATE_STOPPED;
_Atomic bool inLoop      = false;

static void idleSleep(void) {
    struct timespec ts = { 0, 1000000 }; /* 1 ms */
    nanosleep(&ts, NULL);
}

VANILLA_EXPORT void injectStream(ANYCORE_Stream* s) {
    stream = s;
    if (atomic_load(&moduleState) == VANILLA_AUDIO_STATE_RUNNING) { VANILLA_AUDIO_collect(); }
}

VANILLA_EXPORT void start(uint32_t buildid) {
    ANYCOREBuildID = buildid;
    if (GET_VERSION(buildid) != 1) {
        printf("[VANILLA AUDIO] invalid ANYCORE version\n");
        return;
    }

    if (VANILLA_AUDIO_init() != 0) {
        printf("[VANILLA AUDIO] failed to start\n");
        return;
    }

    atomic_store(&moduleState, VANILLA_AUDIO_STATE_RUNNING);
}

VANILLA_EXPORT void loop() {
    atomic_store(&inLoop, true);
    if (atomic_load(&moduleState) != VANILLA_AUDIO_STATE_RUNNING) {
        atomic_store(&inLoop, false);
        idleSleep();
        return;
    }

    VANILLA_AUDIO_pass();
    atomic_store(&inLoop, false);
}

VANILLA_EXPORT void clean() {
    if (atomic_load(&moduleState) != VANILLA_AUDIO_STATE_RUNNING) { return; }

    atomic_store(&moduleState, VANILLA_AUDIO_STATE_CLEANING);
    while (atomic_load(&inLoop)) { idleSleep(); }

    VANILLA_AUDIO_clean();
    atomic_store(&moduleState, VANILLA_AUDIO_STATE_STOPPED);
}

VANILLA_EXPORT uint32_t VANILLA_getVersion() { return VANILLA_VERSION; }
