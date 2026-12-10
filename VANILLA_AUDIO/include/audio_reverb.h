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

#ifndef AUDIO_REVERB_H
#define AUDIO_REVERB_H

#include "main.h"

/*
 * The one reverb of the mix (mixer thread only). Voices send a mono signal in; the reverb adds its stereo output.
 * Two FDN instances: a new setting starts on the free one and the input crossfades to it, while the old one rings
 * out by itself (leaving a hall, its tail decays naturally instead of being cut).
 */

void reverbReset(void);

/* desc NULL / wet 0 = off. fadeFrames: input crossfade length. */
void reverbSet(const VANILLA_AUDIO_ReverbDesc* desc, uint32_t fadeFrames);

/* Something to process (input on, or a tail still ringing)? When false the mixer may skip the send entirely. */
bool reverbActive(void);

/* in: mono send of this block; out: interleaved stereo, the reverb is ADDED. */
void reverbProcess(const float* in, float* out, uint32_t frameCount);

/* Preset table (VANILLA_AUDIO_REVERB_*); false for an unknown preset. */
bool reverbPreset(uint32_t preset, VANILLA_AUDIO_ReverbDesc* out);

#endif // AUDIO_REVERB_H
