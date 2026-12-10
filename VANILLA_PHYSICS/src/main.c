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
#include "vanilla_physics.h"
#include <stdio.h>

uint32_t ANYCOREBuildID = 0;
ANYCORE_Stream* stream  = NULL;
bool didstart = false;

VANILLA_EXPORT void injectStream(ANYCORE_Stream* s) { stream = s; }

VANILLA_EXPORT void start(uint32_t buildid) {
    ANYCOREBuildID = buildid;
    if (GET_VERSION(buildid) != 1) {
        printf("[VANILLA PHYSICS] invalid ANYCORE version\n");
        return;
    }

    if (VANILLA_PHYSICS_init() != 0) {
        printf("[VANILLA PHYSICS] failed to start\n");
        return;
    }

    didstart = true;
}

VANILLA_EXPORT void loop() {
    if (didstart == false) { return; }
    VANILLA_PHYSICS_tick(stream->elapsed);
}

VANILLA_EXPORT void clean() {
    if (didstart == false) { return; }
    VANILLA_PHYSICS_clean();
    didstart = false;
}

VANILLA_EXPORT uint32_t VANILLA_getVersion() { return VANILLA_VERSION; }
