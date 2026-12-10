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

#ifndef MAIN_H
#define MAIN_H

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

#include "configuration.h"
#include "primitives.h"

typedef struct { uint32_t slot; uint16_t generation; } SoundID;
typedef struct { uint32_t slot; uint16_t generation; } VoiceID;
typedef struct { uint32_t slot; uint16_t generation; } EmitterID;    /* generation 0 = none (a zeroed EmitterID = 2D) */
typedef struct { uint32_t slot; uint16_t generation; } ListenerID;

typedef enum {
    VANILLA_AUDIO_PCM16 = 0,  /* decoded once at import, zero cost while playing */
    VANILLA_AUDIO_OPUS  = 1   /* decoded while playing (one stream decoder per voice) */
} VANILLA_AUDIO_ENCODING;

/* A sound at 48000 Hz, 1 or 2 channels (same layout as a SOUND asset's SNDH / SNDD). Copied. */
typedef struct {
    uint32_t encoding;       /* VANILLA_AUDIO_ENCODING */
    const void* data;        /* PCM16: interleaved int16_t[frameCount * channels]
                                OPUS: packets, each uint16_t byteCount + bytes, VANILLA_AUDIO_OPUS_FRAME frames each */
    uint64_t dataSize;       /* bytes of data */
    uint32_t packetCount;    /* OPUS */
    uint32_t preSkip;        /* OPUS: decoded frames to drop before the sound starts */
    uint64_t frameCount;
    uint32_t channels;
    uint32_t sampleRate;     /* must be VANILLA_AUDIO_SAMPLE_RATE (the importer resamples) */
    uint64_t loopStart;      /* frames; used by looping voices */
    uint64_t loopEnd;        /* frames; 0 = frameCount */
    uint32_t maxInstances;   /* voices of this sound at once, 0 = unlimited; over it the oldest one stops */
    float    minDistance;    /* 3D: full volume up to here (0 = 1) */
    float    maxDistance;    /* 3D: silent from here on (0 = 50) */
} VANILLA_AUDIO_SoundCreateInfo;

/* NULL = defaults (volume 1, pitch 1, no loop, not paused, 2D). */
typedef struct {
    float volume;            /* >= 0 */
    float pitch;             /* 0.01 .. 16, 1 = original speed */
    bool  loop;
    bool  paused;            /* start paused */
    EmitterID emitter;       /* zeroed = 2D (straight to the output); else 3D at this emitter, heard by the listeners */
    float minDistance;       /* 3D, 0 = the sound's */
    float maxDistance;       /* 3D, 0 = the sound's */
    uint32_t flags;          /* VANILLA_AUDIO_PLAY_* (0 = every 3D effect on) */
    uint32_t bus;            /* VANILLA_AUDIO_BUS_* (0 = SFX) */
} VANILLA_AUDIO_PlayDesc;

/* Buses (PlayDesc.bus; 0 = SFX). Each has a volume and can be paused; the master volume scales everything. */
#define VANILLA_AUDIO_BUS_SFX    0   /* default */
#define VANILLA_AUDIO_BUS_MUSIC  1
#define VANILLA_AUDIO_BUS_UI     2   /* e.g. keeps playing while the game's SFX / music buses are paused */
#define VANILLA_AUDIO_BUS_VOICE  3   /* dialogue */
#define VANILLA_AUDIO_BUSES      8   /* 4..7: the game's own */

#define VANILLA_AUDIO_PLAY_NO_DOPPLER (1u << 0)   /* 3D: no pitch bend from movement */
#define VANILLA_AUDIO_PLAY_NO_FILTER  (1u << 1)   /* 3D: no distance / behind muffling */
#define VANILLA_AUDIO_PLAY_NO_HRTF    (1u << 2)   /* 3D: plain pan even for HRTF listeners (cheaper) */
#define VANILLA_AUDIO_PLAY_NO_REVERB  (1u << 3)   /* sends nothing to the reverb (whatever its bus's send is) */

/* The mix has ONE reverb (the space the listener is in). Voices send to it by their bus's send amount; 3D voices
   send more, relative to their dry sound, the farther they are. */
typedef struct {
    float decayTime;         /* seconds for the tail to fall 60 dB (mid frequencies), 0.1 .. 20 */
    float hfDecay;           /* highs' decay time relative to decayTime, 0.1 .. 1 (lower = duller, softer room) */
    float preDelay;          /* seconds before the reverb starts, 0 .. 0.3 */
    float size;              /* 0 small room .. 1 big hall (echo density / spacing) */
    float wet;               /* reverb output level, 0 .. 2 */
} VANILLA_AUDIO_ReverbDesc;

#define VANILLA_AUDIO_REVERB_OFF        0
#define VANILLA_AUDIO_REVERB_SMALL_ROOM 1
#define VANILLA_AUDIO_REVERB_ROOM       2
#define VANILLA_AUDIO_REVERB_BATHROOM   3
#define VANILLA_AUDIO_REVERB_CORRIDOR   4
#define VANILLA_AUDIO_REVERB_HALL       5
#define VANILLA_AUDIO_REVERB_CATHEDRAL  6
#define VANILLA_AUDIO_REVERB_CAVE       7
#define VANILLA_AUDIO_REVERB_ARENA      8
#define VANILLA_AUDIO_REVERB_OUTDOOR    9
#define VANILLA_AUDIO_REVERB_PRESETS    10

#define VANILLA_AUDIO_LISTENER_PAN  0   /* stereo pan + behind / distance filtering (speakers, headphones) */
#define VANILLA_AUDIO_LISTENER_HRTF 1   /* binaural (headphones): KEMAR responses */

typedef enum {
    VANILLA_AUDIO_SUCCESS = 0,

    VANILLA_AUDIO_ERR_NULL_POINTER,
    VANILLA_AUDIO_ERR_ALLOC_FAILED,
    VANILLA_AUDIO_ERR_ALREADY_STARTED,
    VANILLA_AUDIO_ERR_CAPACITY_REACHED,
    VANILLA_AUDIO_ERR_DIDNT_START,
    VANILLA_AUDIO_ERR_INVALID_ARGUMENT,
    VANILLA_AUDIO_ERR_INVALID_HANDLE
} VANILLA_AUDIO_RESULT;

/*
 * Module state, shared by the ANYCORE main thread (start / injectStream / clean / API calls) and the module
 * thread (loop). ANYCORE creates the module thread at loadModule, BEFORE start, and calls clean at shutdown
 * while that thread is still calling loop (it is joined only later in killModule). So:
 *   STOPPED  -> loop sleeps briefly and returns (no busy spin before start / after clean)
 *   RUNNING  -> loop does one mixing pass
 *   CLEANING -> clean waits until loop is out of its pass (inLoop == false), then frees
 */
typedef enum {
    VANILLA_AUDIO_STATE_STOPPED = 0,
    VANILLA_AUDIO_STATE_RUNNING,
    VANILLA_AUDIO_STATE_CLEANING
} VANILLA_AUDIO_STATE;

extern uint32_t ANYCOREBuildID;
extern ANYCORE_Stream* stream;

extern _Atomic int  moduleState;
extern _Atomic bool inLoop;

/* Mixer output format. Sounds are baked to this rate at import, so playback never resamples (except pitch). */
#define VANILLA_AUDIO_SAMPLE_RATE  48000
#define VANILLA_AUDIO_CHANNELS     2
#define VANILLA_AUDIO_BLOCK_FRAMES 240      /* one mixing step = 5 ms */
#define VANILLA_AUDIO_RING_FRAMES  8192     /* power of two, ~170 ms: upper bound for latency */
#define VANILLA_AUDIO_VOICE_MAX    1024     /* setVoiceLimit upper bound */
#define VANILLA_AUDIO_COMMANDS     4096     /* API -> mixer queue, power of two */
#define VANILLA_AUDIO_TAILS        32       /* stopped / stolen voices fading out over one block */
#define VANILLA_AUDIO_OPUS_FRAME   960      /* 20 ms Opus packets */
#define VANILLA_AUDIO_STREAM_MAX   1024
#define VANILLA_AUDIO_EMITTER_MAX  65536
#define VANILLA_AUDIO_HRTF_MAX     1024
#define VANILLA_AUDIO_LISTENERS    8        /* listener slots; slot 0 = the default listener (exists from start) */
#define VANILLA_AUDIO_REVERB_FADE_MAX 10.0f /* setReverb fade upper bound, seconds */

/* All API calls must come from ONE thread (the ANYCORE main thread: behaviours, editor). */
extern uint32_t voiceLimit;
extern uint32_t soundLimit;
extern uint32_t latencyMs;
extern uint32_t streamLimit;
extern uint32_t emitterLimit;
extern uint32_t hrtfLimit;

#endif // MAIN_H
