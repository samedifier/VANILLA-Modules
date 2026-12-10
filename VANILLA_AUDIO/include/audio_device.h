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

#ifndef AUDIO_DEVICE_H
#define AUDIO_DEVICE_H

/*
 * Output device layer. The ONLY place that knows about miniaudio: swapping it for a direct PipeWire / WASAPI
 * backend means rewriting audio_device.c only. The device callback just copies frames out of the ring.
 */

#include <stdbool.h>
#include <stdint.h>
#include "audio_ring.h"

/* Opens and starts the default output device as float32, `channels` channels at `sampleRate` (miniaudio
   converts if the hardware runs at another rate). periodFrames = callback size hint. */
bool audioDeviceOpen(AudioRing* ring, uint32_t sampleRate, uint32_t channels, uint32_t periodFrames);
void audioDeviceClose(void);

/* Blocks until the callback has consumed frames, at most timeoutMs. Returns false on timeout. */
bool audioDeviceWait(uint32_t timeoutMs);

/* Times the callback found the ring short after it had started receiving frames. */
uint64_t audioDeviceUnderruns(void);
const char* audioDeviceBackendName(void);

#endif // AUDIO_DEVICE_H
