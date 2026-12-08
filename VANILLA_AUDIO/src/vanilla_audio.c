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
#include "vanilla_audio.h"
#include "audio_device.h"
#include "audio_ring.h"
#include "audio_reverb.h"
#include <math.h>
#include <opus.h>
#include <stdio.h>
#include <time.h>

#include "hrtf_kemar.h"

/*
 * Threads:
 *   API thread (ANYCORE main thread): registers sounds, owns voice slot allocation (VoiceID = slot + generation),
 *     pushes commands. Never touches mixer-side voice data.
 *   Mixer (module thread): owns Voice / tails, takes commands at the start of every 5 ms block.
 * Shared: slotState[] (generation << 1 | busy; API sets busy on play / clears on stop, mixer clears with a CAS
 *   when a voice ends by itself), Sound.state, the command ring (SPSC).
 */

uint32_t voiceLimit = 128;
uint32_t soundLimit = 1024;
uint32_t latencyMs  = 20;
uint32_t streamLimit = 32;
uint32_t emitterLimit = 1024;
uint32_t hrtfLimit = 64;

/* ---------------- sounds ---------------- */

enum { SOUND_FREE = 0, SOUND_ALIVE, SOUND_DYING, SOUND_RELEASED };

typedef struct {
    void*    data;         /* PCM16 samples, or Opus packets */
    size_t   bytes;
    uint32_t* packetOffsets;   /* OPUS: byte offset of each packet's size field (inside the same mapping) */
    uint32_t packetCount;
    uint32_t preSkip;
    uint32_t encoding;
    uint64_t frames;
    uint64_t loopStart, loopEnd;
    uint32_t channels;
    uint32_t maxInstances;
    float    minDistance, maxDistance;
    uint16_t generation;
    _Atomic int state;
} Sound;

/* ---------------- 3D: emitters + listeners ----------------
 * Positions live here, set by the API thread (behaviours copy their entities' positions in); nothing is read from
 * ANYCORE. Floats are relaxed atomics: the mixer may see one value a frame early / late, never torn ones.
 * generation: 0 = free (API thread writes it, the mixer compares it with the voice's). */
typedef struct {
    _Atomic uint32_t generation;
    _Atomic float    x, y, z;
    _Atomic float    velocity[3];   /* m/s, measured on the API side from position updates (doppler) */
} Emitter;

typedef struct {
    _Atomic uint32_t generation;
    _Atomic float    position[3], forward[3], up[3];
    _Atomic float    velocity[3];
    _Atomic float    volume;
    _Atomic int      mode;          /* VANILLA_AUDIO_LISTENER_PAN / _HRTF */
} Listener;

/* API side: last position + time of an emitter / listener -> its velocity. */
typedef struct { float position[3]; float velocity[3]; double time; } Motion;

/* mixer's per-block copy of a listener (unit basis: right = forward x up, up re-orthogonalised) */
typedef struct { float position[3], forward[3], up[3], right[3], velocity[3], volume; int mode; uint32_t generation; } ListenerView;

/* ---------------- voices ---------------- */

typedef struct {
    bool     active;
    bool     loop;
    bool     paused;
    uint8_t  bus;          /* VANILLA_AUDIO_BUS_* */
    uint16_t generation;
    uint32_t sound;
    double   position;     /* frames */
    float    pitch;
    float    volume;       /* requested */
    float    gain;         /* applied at the end of the last block (ramps toward volume / 0) */
    int32_t  stream;       /* OPUS: decoder stream index, -1 = none */

    /* 3D */
    bool     spatial;
    bool     fresh;        /* first block: start at the 3D gains instead of ramping from 0 */
    uint32_t emitter;
    uint32_t emitterGeneration;
    float    at[3];        /* last known emitter position (kept when the emitter is destroyed) */
    float    minDistance, maxDistance;
    float    panL, panR;   /* PAN listeners' gains (summed) applied at the end of the last block */
    uint32_t flags;        /* VANILLA_AUDIO_PLAY_* */
    float    doppler;      /* current doppler pitch factor */
    float    lowpass;      /* one-pole state (distance / behind filter) */
    float    lowpassCoef;  /* last block's coefficient, 1 = open */
    int32_t  hrtf;         /* HRTF state index, -1 = none (PAN only) */
    float    send;         /* reverb send applied at the end of the last block (ramps like gain) */
} Voice;

/* HRTF state of a 3D voice: mono input history + the response each HRTF listener used last block. */
typedef struct {
    bool     used;
    float    history[HRTF_TAPS - 1];
    uint32_t listenerGeneration[VANILLA_AUDIO_LISTENERS];   /* 0 = no response yet for that listener */
    float    gain[VANILLA_AUDIO_LISTENERS];                 /* that listener's gain last block */
    float    response[VANILLA_AUDIO_LISTENERS][2][HRTF_TAPS];
} HRTFState;

/*
 * Opus stream: one decoder + a window of decoded frames (up to 3 packets). Frame indices here are DECODED indices
 * (sound frame + preSkip). Mixer thread only; decoders are allocated at init, never while mixing.
 */
#define STREAM_WINDOW (3 * VANILLA_AUDIO_OPUS_FRAME)
typedef struct {
    bool         used;
    OpusDecoder* decoder;
    uint32_t     channels;
    uint32_t     nextPacket;
    uint64_t     windowStart;
    uint32_t     windowLength;
    float        window[STREAM_WINDOW * 2];
} Stream;

enum { CMD_START = 0, CMD_STOP, CMD_VOLUME, CMD_PITCH, CMD_PAUSE, CMD_RELEASE_SOUND, CMD_STOP_BUS, CMD_REVERB };

typedef struct {
    uint8_t  type;
    uint8_t  flags;        /* START: 1 loop, 2 paused; PAUSE: 1 paused */
    uint16_t generation;
    uint32_t slot;         /* voice slot, or sound slot for RELEASE_SOUND */
    uint32_t sound;
    float    a, b;         /* START: volume, pitch; VOLUME / PITCH: a */
    union {
        struct {
            uint32_t emitter;      /* START: emitter slot, generation (0 = 2D), distances */
            uint32_t emitterGeneration;
            float    minDistance, maxDistance;
            uint32_t playFlags;
        };
        struct {                   /* REVERB: flags 1 = off */
            VANILLA_AUDIO_ReverbDesc reverb;
            uint32_t reverbFade;   /* frames */
        };
    };
    uint8_t  bus;          /* START: the voice's bus, STOP_BUS: which */
} Command;

static Sound*    sounds = NULL;
static size_t    soundsBytes = 0;

/* API side */
static _Atomic uint32_t* slotState = NULL;
static uint32_t* apiSound  = NULL;    /* sound slot per voice slot */
static float*    apiVolume = NULL;
static uint64_t* apiOrder  = NULL;    /* start counter, smaller = older */
static uint64_t  apiOrderNext = 1;
static uint32_t  apiCursor = 0;

/* mixer side */
static Voice*    voices = NULL;
static Voice     tails[VANILLA_AUDIO_TAILS];
static uint32_t* releasing = NULL;    /* sound slots waiting for their tails to fade */
static uint32_t  releasingCount = 0;
static float     limiterGain = 1.0f;

static Emitter*  emitters = NULL;
static size_t    emittersBytes = 0;
static uint32_t* apiEmitterFree = NULL;    /* API side: stack of free emitter slots */
static uint32_t  apiEmitterFreeCount = 0;
static Listener  listeners[VANILLA_AUDIO_LISTENERS];
static ListenerView listenerViews[VANILLA_AUDIO_LISTENERS];
static uint32_t  listenerViewCount = 0;
static Motion*   emitterMotion = NULL;               /* API side, per emitter */
static Motion    listenerMotion[VANILLA_AUDIO_LISTENERS];
static _Atomic float dopplerFactor = 1.0f;
static _Atomic float speedOfSound  = 343.0f;

static HRTFState* hrtfStates = NULL;
static size_t     hrtfBytes = 0;

/* mixer scratch for one block */
static float srcBuffer[VANILLA_AUDIO_BLOCK_FRAMES * 2];
static float monoBuffer[HRTF_TAPS - 1 + VANILLA_AUDIO_BLOCK_FRAMES];   /* history + this block (HRTF input) */
static float hrtfOld[2][VANILLA_AUDIO_BLOCK_FRAMES], hrtfNew[2][VANILLA_AUDIO_BLOCK_FRAMES];
static float responseNow[2][HRTF_TAPS];

static Command   commands[VANILLA_AUDIO_COMMANDS];
static _Atomic uint32_t commandHead = 0;   /* written by API */
static _Atomic uint32_t commandTail = 0;   /* written by mixer */

static size_t    voiceBytes = 0;

static Stream*   streams = NULL;
static size_t    streamsBytes = 0;
static uint8_t*  decoderMemory = NULL;
static size_t    decoderBytes = 0;
static float     scratch[VANILLA_AUDIO_OPUS_FRAME * 2];

/* output */
static AudioRing ring;
static size_t    ringBytes    = 0;
static uint32_t  targetFrames = 0;
static float     block[VANILLA_AUDIO_BLOCK_FRAMES * VANILLA_AUDIO_CHANNELS];

/* buses: API writes, the mixer copies them once per block */
static _Atomic float busVolume[VANILLA_AUDIO_BUSES];
static _Atomic bool  busPaused[VANILLA_AUDIO_BUSES];
static _Atomic float masterVolume = 1.0f;
static float busGain[VANILLA_AUDIO_BUSES];   /* mixer's copy */
static bool  busHalt[VANILLA_AUDIO_BUSES];
static _Atomic float busSend[VANILLA_AUDIO_BUSES];   /* reverb send per bus */
static float busSendGain[VANILLA_AUDIO_BUSES];       /* mixer's copy */
static bool  reverbOn = false;               /* this block: the reverb takes input (else sends are skipped) */
static float reverbIn[VANILLA_AUDIO_BLOCK_FRAMES];
static float masterGain = 1.0f;              /* applied at the end of the last block */

/* paused by itself or by its bus: time stops, gain ramps to 0 */
static inline bool halted(const Voice* v) { return v->paused || busHalt[v->bus]; }
static inline float voiceTarget(const Voice* v) { return halted(v) ? 0.0f : v->volume * busGain[v->bus]; }
static inline float sendAmount(const Voice* v) { return (v->flags & VANILLA_AUDIO_PLAY_NO_REVERB) ? 0.0f : busSendGain[v->bus]; }

static inline bool running(void) { return atomic_load(&moduleState) == VANILLA_AUDIO_STATE_RUNNING; }

/* ---------------- limits ---------------- */

VANILLA_EXPORT void VANILLA_setVoiceLimit(uint32_t limit) {
    if (atomic_load(&moduleState) != VANILLA_AUDIO_STATE_STOPPED || limit == 0) { return; }
    voiceLimit = limit > VANILLA_AUDIO_VOICE_MAX ? VANILLA_AUDIO_VOICE_MAX : limit;
}

VANILLA_EXPORT void VANILLA_setSoundLimit(uint32_t limit) {
    if (atomic_load(&moduleState) != VANILLA_AUDIO_STATE_STOPPED || limit == 0) { return; }
    soundLimit = limit;
}

VANILLA_EXPORT void VANILLA_setStreamLimit(uint32_t limit) {
    if (atomic_load(&moduleState) != VANILLA_AUDIO_STATE_STOPPED) { return; }
    streamLimit = limit > VANILLA_AUDIO_STREAM_MAX ? VANILLA_AUDIO_STREAM_MAX : limit;
}

VANILLA_EXPORT void VANILLA_setLatency(uint32_t milliseconds) {
    if (atomic_load(&moduleState) != VANILLA_AUDIO_STATE_STOPPED) { return; }
    if (milliseconds < 10)  { milliseconds = 10; }
    if (milliseconds > 100) { milliseconds = 100; }
    latencyMs = milliseconds;
}

/* ---------------- command queue (API -> mixer) ---------------- */

static bool pushCommand(const Command* c) {
    uint32_t head = atomic_load_explicit(&commandHead, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&commandTail, memory_order_acquire);
    if (head - tail >= VANILLA_AUDIO_COMMANDS) { return false; }
    commands[head & (VANILLA_AUDIO_COMMANDS - 1)] = *c;
    atomic_store_explicit(&commandHead, head + 1, memory_order_release);
    return true;
}

static inline bool commandRoom(void) {
    return atomic_load_explicit(&commandHead, memory_order_relaxed) -
           atomic_load_explicit(&commandTail, memory_order_acquire) < VANILLA_AUDIO_COMMANDS;
}

/* ---------------- API: sounds ---------------- */

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_registerSound(const VANILLA_AUDIO_SoundCreateInfo* info, SoundID* outSound) {
    if (!running()) { return VANILLA_AUDIO_ERR_DIDNT_START; }
    if (!info || !info->data || !outSound) { return VANILLA_AUDIO_ERR_NULL_POINTER; }
    if (info->frameCount == 0 || (info->channels != 1 && info->channels != 2) ||
        info->sampleRate != VANILLA_AUDIO_SAMPLE_RATE) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    if (info->encoding != VANILLA_AUDIO_PCM16 && info->encoding != VANILLA_AUDIO_OPUS) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }

    uint64_t loopEnd = info->loopEnd ? info->loopEnd : info->frameCount;
    if (loopEnd > info->frameCount || info->loopStart >= loopEnd) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }

    /* Opus: walk the packets once (sizes inside data, count matches, enough audio for frameCount). */
    size_t dataBytes = (size_t)info->frameCount * info->channels * sizeof(int16_t);
    size_t indexBytes = 0;
    if (info->encoding == VANILLA_AUDIO_OPUS) {
        if (info->packetCount == 0 || info->dataSize > UINT32_MAX ||
            (uint64_t)info->packetCount * VANILLA_AUDIO_OPUS_FRAME < info->frameCount + info->preSkip) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
        uint64_t offset = 0;
        for (uint32_t p = 0; p < info->packetCount; p++) {
            uint16_t size;
            if (offset + 2 > info->dataSize) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
            memcpy(&size, (const uint8_t*)info->data + offset, 2);
            offset += 2 + (uint64_t)size;
        }
        if (offset != info->dataSize) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
        dataBytes  = (info->dataSize + 7) & ~(size_t)7;
        indexBytes = (size_t)info->packetCount * sizeof(uint32_t);
    }

    VANILLA_AUDIO_collect();
    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0; i < soundLimit; i++) {
        if (atomic_load(&sounds[i].state) == SOUND_FREE) { slot = i; break; }
    }
    if (slot == UINT32_MAX) { return VANILLA_AUDIO_ERR_CAPACITY_REACHED; }

    Sound* s = &sounds[slot];
    s->bytes = dataBytes + indexBytes;
    s->data  = VANILLA_mmap(s->bytes);
    if (s->data == VANILLA_MAP_FAILED) { s->data = NULL; return VANILLA_AUDIO_ERR_ALLOC_FAILED; }

    s->encoding      = info->encoding;
    s->packetOffsets = NULL;
    s->packetCount   = 0;
    s->preSkip       = 0;
    if (info->encoding == VANILLA_AUDIO_OPUS) {
        memcpy(s->data, info->data, (size_t)info->dataSize);
        s->packetOffsets = (uint32_t*)((uint8_t*)s->data + dataBytes);
        uint32_t offset = 0;
        for (uint32_t p = 0; p < info->packetCount; p++) {
            uint16_t size;
            memcpy(&size, (const uint8_t*)info->data + offset, 2);
            s->packetOffsets[p] = offset;
            offset += 2u + size;
        }
        s->packetCount = info->packetCount;
        s->preSkip     = info->preSkip;
    } else {
        memcpy(s->data, info->data, dataBytes);
    }

    s->frames       = info->frameCount;
    s->channels     = info->channels;
    s->loopStart    = info->loopStart;
    s->loopEnd      = loopEnd;
    s->maxInstances = info->maxInstances;
    s->minDistance  = info->minDistance > 0.0f ? info->minDistance : 1.0f;
    s->maxDistance  = info->maxDistance > 0.0f ? info->maxDistance : 50.0f;
    if (s->maxDistance <= s->minDistance) { s->maxDistance = s->minDistance * 1.001f + 0.001f; }
    atomic_store(&s->state, SOUND_ALIVE);   /* the mixer sees the data through the START command (release) */

    *outSound = (SoundID){ slot, s->generation };
    return VANILLA_AUDIO_SUCCESS;
}

static Sound* liveSound(SoundID id) {
    if (id.slot >= soundLimit) { return NULL; }
    Sound* s = &sounds[id.slot];
    if (atomic_load(&s->state) != SOUND_ALIVE || s->generation != id.generation) { return NULL; }
    return s;
}

static inline bool slotBusy(uint32_t slot) { return atomic_load(&slotState[slot]) & 1u; }

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_unregisterSound(SoundID sound) {
    if (!running()) { return VANILLA_AUDIO_ERR_DIDNT_START; }
    Sound* s = liveSound(sound);
    if (!s) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    if (!commandRoom()) { return VANILLA_AUDIO_ERR_CAPACITY_REACHED; }

    /* Voices of this sound are stopped by the mixer (with a fade); data freed once it lets go (collect). */
    for (uint32_t i = 0; i < voiceLimit; i++) {
        if (apiSound[i] == sound.slot && slotBusy(i)) {
            uint32_t st = atomic_load(&slotState[i]);
            atomic_store(&slotState[i], st & ~1u);
        }
    }
    atomic_store(&s->state, SOUND_DYING);
    s->generation++;
    pushCommand(&(Command){ .type = CMD_RELEASE_SOUND, .slot = sound.slot });
    return VANILLA_AUDIO_SUCCESS;
}

void VANILLA_AUDIO_collect(void) {
    for (uint32_t i = 0; i < soundLimit; i++) {
        Sound* s = &sounds[i];
        if (atomic_load_explicit(&s->state, memory_order_acquire) != SOUND_RELEASED) { continue; }
        VANILLA_munmap(s->data, s->bytes);
        s->data = NULL;
        atomic_store(&s->state, SOUND_FREE);
    }
}

/* ---------------- API: voices ---------------- */

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_playSound(SoundID sound, const VANILLA_AUDIO_PlayDesc* desc, VoiceID* outVoice) {
    if (!running()) { return VANILLA_AUDIO_ERR_DIDNT_START; }
    Sound* s = liveSound(sound);
    if (!s) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    if (!commandRoom()) { return VANILLA_AUDIO_ERR_CAPACITY_REACHED; }

    VANILLA_AUDIO_PlayDesc d = desc ? *desc : (VANILLA_AUDIO_PlayDesc){ .volume = 1.0f, .pitch = 1.0f };
    if (d.emitter.generation != 0) {
        if (d.emitter.slot >= emitterLimit || atomic_load(&emitters[d.emitter.slot].generation) != d.emitter.generation) {
            return VANILLA_AUDIO_ERR_INVALID_HANDLE;
        }
    }
    float minDistance = d.minDistance > 0.0f ? d.minDistance : s->minDistance;
    float maxDistance = d.maxDistance > 0.0f ? d.maxDistance : s->maxDistance;
    if (maxDistance <= minDistance) { maxDistance = minDistance * 1.001f + 0.001f; }
    if (!(d.volume >= 0.0f)) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    if (d.bus >= VANILLA_AUDIO_BUSES) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    if (!(d.pitch > 0.0f))   { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    if (d.pitch < 0.01f) { d.pitch = 0.01f; }
    if (d.pitch > 16.0f) { d.pitch = 16.0f; }

    uint32_t slot = UINT32_MAX;

    /* Per-sound limit: over it, the oldest voice of this sound gives its slot. */
    if (s->maxInstances) {
        uint32_t count = 0, oldest = UINT32_MAX;
        for (uint32_t i = 0; i < voiceLimit; i++) {
            if (apiSound[i] != sound.slot || !slotBusy(i)) { continue; }
            count++;
            if (oldest == UINT32_MAX || apiOrder[i] < apiOrder[oldest]) { oldest = i; }
        }
        if (count >= s->maxInstances) { slot = oldest; }
    }

    /* Free slot, else steal the quietest (oldest on ties). */
    if (slot == UINT32_MAX) {
        for (uint32_t n = 0; n < voiceLimit; n++) {
            uint32_t i = (apiCursor + n) % voiceLimit;
            if (!slotBusy(i)) { slot = i; apiCursor = (i + 1) % voiceLimit; break; }
        }
    }
    if (slot == UINT32_MAX) {
        slot = 0;
        for (uint32_t i = 1; i < voiceLimit; i++) {
            if (apiVolume[i] < apiVolume[slot] || (apiVolume[i] == apiVolume[slot] && apiOrder[i] < apiOrder[slot])) { slot = i; }
        }
    }

    uint16_t generation = (uint16_t)((atomic_load(&slotState[slot]) >> 1) + 1);
    atomic_store(&slotState[slot], ((uint32_t)generation << 1) | 1u);
    apiSound[slot]  = sound.slot;
    apiVolume[slot] = d.volume;
    apiOrder[slot]  = apiOrderNext++;

    pushCommand(&(Command){ .type = CMD_START, .flags = (uint8_t)((d.loop ? 1 : 0) | (d.paused ? 2 : 0)),
                            .generation = generation, .slot = slot, .sound = sound.slot, .a = d.volume, .b = d.pitch,
                            .emitter = d.emitter.slot, .emitterGeneration = d.emitter.generation,
                            .minDistance = minDistance, .maxDistance = maxDistance, .playFlags = d.flags,
                            .bus = (uint8_t)d.bus });

    if (outVoice) { *outVoice = (VoiceID){ slot, generation }; }
    return VANILLA_AUDIO_SUCCESS;
}

VANILLA_EXPORT bool VANILLA_AUDIO_isVoicePlaying(VoiceID voice) {
    if (!running() || voice.slot >= voiceLimit) { return false; }
    return atomic_load(&slotState[voice.slot]) == (((uint32_t)voice.generation << 1) | 1u);
}

static VANILLA_AUDIO_RESULT voiceCommand(VoiceID voice, Command c) {
    if (!running()) { return VANILLA_AUDIO_ERR_DIDNT_START; }
    if (!VANILLA_AUDIO_isVoicePlaying(voice)) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    c.slot = voice.slot;
    c.generation = voice.generation;
    return pushCommand(&c) ? VANILLA_AUDIO_SUCCESS : VANILLA_AUDIO_ERR_CAPACITY_REACHED;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_stopVoice(VoiceID voice) {
    VANILLA_AUDIO_RESULT r = voiceCommand(voice, (Command){ .type = CMD_STOP });
    if (r == VANILLA_AUDIO_SUCCESS) { atomic_store(&slotState[voice.slot], (uint32_t)voice.generation << 1); }
    return r;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setVoiceVolume(VoiceID voice, float volume) {
    if (!(volume >= 0.0f)) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    VANILLA_AUDIO_RESULT r = voiceCommand(voice, (Command){ .type = CMD_VOLUME, .a = volume });
    if (r == VANILLA_AUDIO_SUCCESS) { apiVolume[voice.slot] = volume; }
    return r;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setVoicePitch(VoiceID voice, float pitch) {
    if (!(pitch > 0.0f)) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    if (pitch < 0.01f) { pitch = 0.01f; }
    if (pitch > 16.0f) { pitch = 16.0f; }
    return voiceCommand(voice, (Command){ .type = CMD_PITCH, .a = pitch });
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setVoicePaused(VoiceID voice, bool paused) {
    return voiceCommand(voice, (Command){ .type = CMD_PAUSE, .flags = paused ? 1 : 0 });
}

/* ---------------- API: emitters / listeners ---------------- */

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_createEmitter(EmitterID* outEmitter) {
    if (!running()) { return VANILLA_AUDIO_ERR_DIDNT_START; }
    if (!outEmitter) { return VANILLA_AUDIO_ERR_NULL_POINTER; }
    if (apiEmitterFreeCount == 0) { return VANILLA_AUDIO_ERR_CAPACITY_REACHED; }
    const uint32_t slot = apiEmitterFree[--apiEmitterFreeCount];
    Emitter* e = &emitters[slot];
    atomic_store_explicit(&e->x, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&e->y, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&e->z, 0.0f, memory_order_relaxed);
    /* generations are odd while alive, even while free: a voice of the old emitter never follows the new one */
    const uint32_t generation = (atomic_load(&e->generation) + 1u) | 1u;
    atomic_store(&e->generation, generation & 0xFFFFu ? generation & 0xFFFFu : 1u);
    memset(&emitterMotion[slot], 0, sizeof(Motion));
    for (int i = 0; i < 3; i++) { atomic_store_explicit(&e->velocity[i], 0.0f, memory_order_relaxed); }
    *outEmitter = (EmitterID){ slot, (uint16_t)atomic_load(&e->generation) };
    return VANILLA_AUDIO_SUCCESS;
}

static Emitter* liveEmitter(EmitterID id) {
    if (!running() || id.generation == 0 || id.slot >= emitterLimit) { return NULL; }
    Emitter* e = &emitters[id.slot];
    return atomic_load(&e->generation) == id.generation ? e : NULL;
}

/* Its voices keep playing where the emitter was last. */
VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_destroyEmitter(EmitterID emitter) {
    Emitter* e = liveEmitter(emitter);
    if (!e) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    atomic_store(&e->generation, (emitter.generation + 1u) & 0xFFFEu);   /* even = free */
    apiEmitterFree[apiEmitterFreeCount++] = emitter.slot;
    return VANILLA_AUDIO_SUCCESS;
}

static double nowSeconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* Velocity from the movement since the last update, smoothed. A jump faster than 200 m/s is a teleport (no doppler
   sweep); no update for half a second = standing still. */
static void track(Motion* m, const float p[3], _Atomic float* velocityOut) {
    const double now = nowSeconds();
    const double dt = now - m->time;
    float v[3] = { 0.0f, 0.0f, 0.0f };
    if (m->time > 0.0 && dt > 0.0005 && dt < 0.5) {
        float speed2 = 0.0f;
        for (int i = 0; i < 3; i++) { v[i] = (p[i] - m->position[i]) / (float)dt; speed2 += v[i] * v[i]; }
        if (speed2 > 200.0f * 200.0f) { v[0] = v[1] = v[2] = 0.0f; m->velocity[0] = m->velocity[1] = m->velocity[2] = 0.0f; }
    }
    if (dt > 0.0005 || m->time == 0.0) {
        for (int i = 0; i < 3; i++) {
            m->velocity[i] = m->velocity[i] * 0.5f + v[i] * 0.5f;
            m->position[i] = p[i];
            atomic_store_explicit(&velocityOut[i], m->velocity[i], memory_order_relaxed);
        }
        m->time = now;
    }
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setEmitterPosition(EmitterID emitter, float x, float y, float z) {
    Emitter* e = liveEmitter(emitter);
    if (!e) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    atomic_store_explicit(&e->x, x, memory_order_relaxed);
    atomic_store_explicit(&e->y, y, memory_order_relaxed);
    atomic_store_explicit(&e->z, z, memory_order_relaxed);
    const float p[3] = { x, y, z };
    track(&emitterMotion[emitter.slot], p, e->velocity);
    return VANILLA_AUDIO_SUCCESS;
}

static void setListenerDefaults(Listener* l) {
    for (int i = 0; i < 3; i++) {
        atomic_store(&l->position[i], 0.0f);
        atomic_store(&l->forward[i], i == 2 ? 1.0f : 0.0f);   /* +Z forward, +Y up (right = forward x up, like the camera) */
        atomic_store(&l->up[i], i == 1 ? 1.0f : 0.0f);
        atomic_store(&l->velocity[i], 0.0f);
    }
    atomic_store(&l->volume, 1.0f);
    atomic_store(&l->mode, VANILLA_AUDIO_LISTENER_PAN);
    memset(&listenerMotion[l - listeners], 0, sizeof(Motion));
}

VANILLA_EXPORT ListenerID VANILLA_AUDIO_getDefaultListener(void) {
    return (ListenerID){ 0, (uint16_t)atomic_load(&listeners[0].generation) };
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_createListener(ListenerID* outListener) {
    if (!running()) { return VANILLA_AUDIO_ERR_DIDNT_START; }
    if (!outListener) { return VANILLA_AUDIO_ERR_NULL_POINTER; }
    for (uint32_t i = 0; i < VANILLA_AUDIO_LISTENERS; i++) {
        Listener* l = &listeners[i];
        const uint32_t g = atomic_load(&l->generation);
        if (g & 1u) { continue; }
        setListenerDefaults(l);
        const uint32_t generation = ((g + 1u) & 0xFFFFu) ? (g + 1u) & 0xFFFFu : 1u;
        atomic_store(&l->generation, generation);
        *outListener = (ListenerID){ i, (uint16_t)generation };
        return VANILLA_AUDIO_SUCCESS;
    }
    return VANILLA_AUDIO_ERR_CAPACITY_REACHED;
}

static Listener* liveListener(ListenerID id) {
    if (!running() || id.generation == 0 || id.slot >= VANILLA_AUDIO_LISTENERS) { return NULL; }
    Listener* l = &listeners[id.slot];
    return atomic_load(&l->generation) == id.generation ? l : NULL;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_destroyListener(ListenerID listener) {
    Listener* l = liveListener(listener);
    if (!l) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    atomic_store(&l->generation, (listener.generation + 1u) & 0xFFFEu);
    return VANILLA_AUDIO_SUCCESS;
}

/* forward / up need not be unit length or exactly perpendicular (camera vectors are fine). */
VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setListener(ListenerID listener, const float position[3], const float forward[3], const float up[3]) {
    Listener* l = liveListener(listener);
    if (!l) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    if (!position || !forward || !up) { return VANILLA_AUDIO_ERR_NULL_POINTER; }
    for (int i = 0; i < 3; i++) {
        atomic_store_explicit(&l->position[i], position[i], memory_order_relaxed);
        atomic_store_explicit(&l->forward[i], forward[i], memory_order_relaxed);
        atomic_store_explicit(&l->up[i], up[i], memory_order_relaxed);
    }
    track(&listenerMotion[listener.slot], position, l->velocity);
    return VANILLA_AUDIO_SUCCESS;
}

/* PAN: stereo pan + behind / distance filtering (speakers or headphones). HRTF: binaural (headphones). */
VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setListenerMode(ListenerID listener, int mode) {
    Listener* l = liveListener(listener);
    if (!l) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    if (mode != VANILLA_AUDIO_LISTENER_PAN && mode != VANILLA_AUDIO_LISTENER_HRTF) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    atomic_store_explicit(&l->mode, mode, memory_order_relaxed);
    return VANILLA_AUDIO_SUCCESS;
}

/* Doppler strength (0 = off, 1 = physical) and the speed of sound (m/s, default 343). Any time. */
VANILLA_EXPORT void VANILLA_AUDIO_setDoppler(float factor, float speed) {
    if (factor >= 0.0f) { atomic_store_explicit(&dopplerFactor, factor, memory_order_relaxed); }
    if (speed > 1.0f)   { atomic_store_explicit(&speedOfSound, speed, memory_order_relaxed); }
}

VANILLA_EXPORT void VANILLA_setHRTFLimit(uint32_t limit) {
    if (atomic_load(&moduleState) != VANILLA_AUDIO_STATE_STOPPED) { return; }
    hrtfLimit = limit > VANILLA_AUDIO_HRTF_MAX ? VANILLA_AUDIO_HRTF_MAX : limit;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setListenerVolume(ListenerID listener, float volume) {
    Listener* l = liveListener(listener);
    if (!l) { return VANILLA_AUDIO_ERR_INVALID_HANDLE; }
    if (!(volume >= 0.0f)) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    atomic_store_explicit(&l->volume, volume, memory_order_relaxed);
    return VANILLA_AUDIO_SUCCESS;
}

VANILLA_EXPORT void VANILLA_setEmitterLimit(uint32_t limit) {
    if (atomic_load(&moduleState) != VANILLA_AUDIO_STATE_STOPPED || limit == 0) { return; }
    emitterLimit = limit > VANILLA_AUDIO_EMITTER_MAX ? VANILLA_AUDIO_EMITTER_MAX : limit;
}

/* ---------------- buses ----------------
 * Every voice plays on one bus (PlayDesc.bus, default SFX). A bus has a volume (multiplies its voices', ramped) and
 * can be paused (its voices stop in time and fade out; unpaused they go on where they were). The master volume is
 * applied to the whole mix, before the limiter. */
VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setBusVolume(uint32_t bus, float volume) {
    if (bus >= VANILLA_AUDIO_BUSES || !(volume >= 0.0f)) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    atomic_store_explicit(&busVolume[bus], volume, memory_order_relaxed);
    return VANILLA_AUDIO_SUCCESS;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setBusPaused(uint32_t bus, bool paused) {
    if (bus >= VANILLA_AUDIO_BUSES) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    atomic_store_explicit(&busPaused[bus], paused, memory_order_relaxed);
    return VANILLA_AUDIO_SUCCESS;
}

VANILLA_EXPORT float VANILLA_AUDIO_getBusVolume(uint32_t bus) {
    return bus < VANILLA_AUDIO_BUSES ? atomic_load_explicit(&busVolume[bus], memory_order_relaxed) : 0.0f;
}

/* Every voice of the bus fades out (one block). */
VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_stopBus(uint32_t bus) {
    if (!running()) { return VANILLA_AUDIO_ERR_DIDNT_START; }
    if (bus >= VANILLA_AUDIO_BUSES) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    if (!commandRoom()) { return VANILLA_AUDIO_ERR_CAPACITY_REACHED; }
    pushCommand(&(Command){ .type = CMD_STOP_BUS, .bus = (uint8_t)bus });
    return VANILLA_AUDIO_SUCCESS;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setMasterVolume(float volume) {
    if (!(volume >= 0.0f)) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    atomic_store_explicit(&masterVolume, volume, memory_order_relaxed);
    return VANILLA_AUDIO_SUCCESS;
}

VANILLA_EXPORT float VANILLA_AUDIO_getMasterVolume(void) { return atomic_load_explicit(&masterVolume, memory_order_relaxed); }

VANILLA_EXPORT uint64_t VANILLA_AUDIO_getUnderruns(void) { return audioDeviceUnderruns(); }

/* ---------------- reverb ----------------
 * One reverb for the whole mix = the space the listener is in. The game (runtime reverb zones, behaviours) says
 * which space; the module knows nothing about the scene. A change crossfades the input over fadeSeconds while the
 * old space's tail rings out. */
VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setReverb(const VANILLA_AUDIO_ReverbDesc* desc, float fadeSeconds) {
    if (!running()) { return VANILLA_AUDIO_ERR_DIDNT_START; }
    if (!commandRoom()) { return VANILLA_AUDIO_ERR_CAPACITY_REACHED; }
    if (!(fadeSeconds >= 0.0f)) { fadeSeconds = 0.0f; }
    if (fadeSeconds > VANILLA_AUDIO_REVERB_FADE_MAX) { fadeSeconds = VANILLA_AUDIO_REVERB_FADE_MAX; }
    Command c = { .type = CMD_REVERB, .flags = desc ? 0 : 1, .reverbFade = (uint32_t)(fadeSeconds * VANILLA_AUDIO_SAMPLE_RATE) };
    if (desc) { c.reverb = *desc; }
    pushCommand(&c);
    return VANILLA_AUDIO_SUCCESS;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_getReverbPreset(uint32_t preset, VANILLA_AUDIO_ReverbDesc* outDesc) {
    if (!outDesc) { return VANILLA_AUDIO_ERR_NULL_POINTER; }
    return reverbPreset(preset, outDesc) ? VANILLA_AUDIO_SUCCESS : VANILLA_AUDIO_ERR_INVALID_ARGUMENT;
}

VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setReverbPreset(uint32_t preset, float fadeSeconds) {
    VANILLA_AUDIO_ReverbDesc d;
    if (!reverbPreset(preset, &d)) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    return VANILLA_AUDIO_setReverb(preset == VANILLA_AUDIO_REVERB_OFF ? NULL : &d, fadeSeconds);
}

/* How much of a bus's voices goes to the reverb (0 .. 2, ramped). Defaults: SFX / VOICE / 4..7 = 1, MUSIC / UI = 0. */
VANILLA_EXPORT VANILLA_AUDIO_RESULT VANILLA_AUDIO_setBusReverbSend(uint32_t bus, float amount) {
    if (bus >= VANILLA_AUDIO_BUSES || !(amount >= 0.0f)) { return VANILLA_AUDIO_ERR_INVALID_ARGUMENT; }
    atomic_store_explicit(&busSend[bus], amount > 2.0f ? 2.0f : amount, memory_order_relaxed);
    return VANILLA_AUDIO_SUCCESS;
}

VANILLA_EXPORT float VANILLA_AUDIO_getBusReverbSend(uint32_t bus) {
    return bus < VANILLA_AUDIO_BUSES ? atomic_load_explicit(&busSend[bus], memory_order_relaxed) : 0.0f;
}

/* ---------------- mixer ---------------- */

static void freeStream(Voice* v) {
    if (v->stream >= 0) { streams[v->stream].used = false; v->stream = -1; }
    if (v->hrtf >= 0)   { hrtfStates[v->hrtf].used = false; v->hrtf = -1; }
}

static void toTail(Voice* v) {
    if (!v->active) { return; }
    v->active = false;
    for (uint32_t i = 0; i < VANILLA_AUDIO_TAILS; i++) {
        if (!tails[i].active) { tails[i] = *v; tails[i].active = true; tails[i].volume = 0.0f; v->stream = -1; v->hrtf = -1; return; }
    }
    freeStream(v);   /* no free tail: cut */
}

static int32_t takeHRTF(void) {
    for (uint32_t i = 0; i < hrtfLimit; i++) {
        HRTFState* h = &hrtfStates[i];
        if (h->used) { continue; }
        memset(h, 0, sizeof(*h));
        h->used = true;
        return (int32_t)i;
    }
    return -1;
}

static int32_t takeStream(uint32_t channels) {
    for (uint32_t i = 0; i < streamLimit; i++) {
        Stream* st = &streams[i];
        if (st->used) { continue; }
        if (opus_decoder_init(st->decoder, VANILLA_AUDIO_SAMPLE_RATE, (int)channels) != OPUS_OK) { return -1; }
        st->used = true;
        st->channels = channels;
        st->nextPacket = 0;
        st->windowStart = 0;
        st->windowLength = 0;
        return (int32_t)i;
    }
    return -1;
}

static int decodePacket(const Sound* s, Stream* st, uint32_t packet, float* out) {
    const uint8_t* p = (const uint8_t*)s->data + s->packetOffsets[packet];
    uint16_t size;
    memcpy(&size, p, 2);
    int got = opus_decode_float(st->decoder, p + 2, size, out, VANILLA_AUDIO_OPUS_FRAME, 0);
    if (got < 0) {   /* broken packet: silence of the right length keeps the timeline */
        memset(out, 0, VANILLA_AUDIO_OPUS_FRAME * st->channels * sizeof(float));
        got = VANILLA_AUDIO_OPUS_FRAME;
    }
    return got;
}

/* Restart decoding so the window begins at the packet holding decoded frame f (80 ms pre-roll for convergence). */
static void streamSeek(const Sound* s, Stream* st, uint64_t f) {
    uint32_t packet = (uint32_t)(f / VANILLA_AUDIO_OPUS_FRAME);
    uint32_t first  = packet >= 4 ? packet - 4 : 0;
    opus_decoder_ctl(st->decoder, OPUS_RESET_STATE);
    for (uint32_t p = first; p < packet && p < s->packetCount; p++) { decodePacket(s, st, p, scratch); }
    st->nextPacket   = packet;
    st->windowStart  = (uint64_t)packet * VANILLA_AUDIO_OPUS_FRAME;
    st->windowLength = 0;
}

/* Decoded frame f (decoded index) of a stream, or NULL past the end. */
static const float* streamFrame(const Sound* s, Stream* st, uint64_t f) {
    if (f < st->windowStart || f >= st->windowStart + st->windowLength + 2 * VANILLA_AUDIO_OPUS_FRAME) { streamSeek(s, st, f); }
    while (f >= st->windowStart + st->windowLength) {
        if (st->nextPacket >= s->packetCount) { return NULL; }
        if (st->windowLength + VANILLA_AUDIO_OPUS_FRAME > STREAM_WINDOW) {   /* drop the oldest packet */
            memmove(st->window, st->window + VANILLA_AUDIO_OPUS_FRAME * st->channels,
                    (size_t)(st->windowLength - VANILLA_AUDIO_OPUS_FRAME) * st->channels * sizeof(float));
            st->windowStart  += VANILLA_AUDIO_OPUS_FRAME;
            st->windowLength -= VANILLA_AUDIO_OPUS_FRAME;
        }
        st->windowLength += (uint32_t)decodePacket(s, st, st->nextPacket++, st->window + (size_t)st->windowLength * st->channels);
    }
    return st->window + (size_t)(f - st->windowStart) * st->channels;
}

/* ---------------- 3D mixing ----------------
 * Per block, a 3D voice: source -> mono -> one-pole low-pass (distance "air" + behind-the-head muffling, weighted
 * by how loud each listener hears it) -> every listener: PAN = equal-power gains (all PAN listeners summed into one
 * pair), HRTF = convolution with the KEMAR response for its direction (crossfaded when it changes). Doppler bends the
 * pitch from the loudest listener's point of view. */

typedef struct {
    float gain;          /* distance attenuation x listener volume (0 = not heard) */
    float right, up, front;   /* unit direction in the listener's frame */
    float distance;
    float closeness;     /* 0 at minDistance .. 1 at maxDistance */
    float wet;           /* reverb send: sqrt(attenuation) x listener volume (falls slower than the dry sound) */
} Hearing;

static void hear(const Voice* v, const ListenerView* l, Hearing* out) {
    const float dx = v->at[0] - l->position[0], dy = v->at[1] - l->position[1], dz = v->at[2] - l->position[2];
    const float distance = sqrtf(dx * dx + dy * dy + dz * dz);
    out->distance = distance;
    out->gain = 0.0f;
    out->right = 0.0f; out->up = 0.0f; out->front = 1.0f;
    out->closeness = 0.0f;
    out->wet = 0.0f;
    if (distance >= v->maxDistance) { return; }

    float attenuation = 1.0f;   /* inverse distance from minDistance, faded to exactly 0 at maxDistance */
    if (distance > v->minDistance) {
        const float t = (distance - v->minDistance) / (v->maxDistance - v->minDistance);
        attenuation = (v->minDistance / distance) * (1.0f - t * t);
        out->closeness = t;
    }
    out->gain = attenuation * l->volume;
    out->wet  = sqrtf(attenuation) * l->volume;
    if (distance > 1e-4f) {
        const float inv = 1.0f / distance;
        out->right = (dx * l->right[0] + dy * l->right[1] + dz * l->right[2]) * inv;
        out->up    = (dx * l->up[0]    + dy * l->up[1]    + dz * l->up[2])    * inv;
        out->front = (dx * l->forward[0] + dy * l->forward[1] + dz * l->forward[2]) * inv;
    }
}

/* Response for a direction in the listener's frame: bilinear between the 4 nearest KEMAR measurements. */
static void hrtfResponse(float right, float up, float front, float out[2][HRTF_TAPS]) {
    if (up > 1.0f) { up = 1.0f; }
    if (up < -1.0f) { up = -1.0f; }
    float elevation = asinf(up) * (float)(180.0 / M_PI);
    float azimuth = atan2f(right, front) * (float)(180.0 / M_PI);   /* 0 front, 90 right */
    const bool mirror = azimuth < 0.0f;                             /* left half: right half with the ears swapped */
    if (mirror) { azimuth = -azimuth; }
    if (elevation < -40.0f) { elevation = -40.0f; }
    if (elevation > 90.0f) { elevation = 90.0f; }

    float e = (elevation + 40.0f) / 10.0f;
    int ring0 = (int)e;
    if (ring0 > HRTF_RINGS - 1) { ring0 = HRTF_RINGS - 1; }
    const int ring1 = ring0 + 1 < HRTF_RINGS ? ring0 + 1 : ring0;
    const float te = e - (float)ring0;

    int index[4];
    float weight[4];
    for (int r = 0; r < 2; r++) {
        const HRTFRing* ring = &hrtfRings[r == 0 ? ring0 : ring1];
        int a0 = ring->first, a1 = ring->first;
        float ta = 0.0f;
        for (int k = 0; k + 1 < ring->count; k++) {
            const float lo = hrtfAzimuth[ring->first + k], hi = hrtfAzimuth[ring->first + k + 1];
            if (azimuth <= hi || k + 2 == ring->count) {
                a0 = ring->first + k; a1 = a0 + 1;
                ta = (azimuth - lo) / (hi - lo);
                if (ta < 0.0f) { ta = 0.0f; }
                if (ta > 1.0f) { ta = 1.0f; }
                break;
            }
        }
        const float wr = r == 0 ? 1.0f - te : te;
        index[r * 2 + 0] = a0; weight[r * 2 + 0] = wr * (1.0f - ta);
        index[r * 2 + 1] = a1; weight[r * 2 + 1] = wr * ta;
    }

    for (int ear = 0; ear < 2; ear++) {
        const int source = mirror ? 1 - ear : ear;
        for (int t = 0; t < HRTF_TAPS; t++) {
            out[ear][t] = weight[0] * hrtfData[index[0]][source][t] + weight[1] * hrtfData[index[1]][source][t] +
                          weight[2] * hrtfData[index[2]][source][t] + weight[3] * hrtfData[index[3]][source][t];
        }
    }
}

/* y[n] = sum h[k] x[n - k] over this block; x = monoBuffer (history first). */
static void convolve(const float h[HRTF_TAPS], float* restrict y, uint32_t frameCount) {
    memset(y, 0, frameCount * sizeof(float));
    for (int k = 0; k < HRTF_TAPS; k++) {   /* tap-outer: the inner loop is a plain vector multiply-add */
        const float hk = h[k];
        const float* restrict x = monoBuffer + HRTF_TAPS - 1 - k;
        for (uint32_t n = 0; n < frameCount; n++) { y[n] += hk * x[n]; }
    }
}

/* The source's next frames (interpolated, pitch x doppler) into srcBuffer as stereo. Returns how many frames it
   produced before a non-looping sound ended (= frameCount while it goes on). */
static uint32_t renderSource(Voice* v, uint32_t frameCount) {
    const Sound*   s    = &sounds[v->sound];
    const int16_t* d    = (const int16_t*)s->data;
    Stream*        st   = v->stream >= 0 ? &streams[v->stream] : NULL;
    const bool     opus = s->encoding == VANILLA_AUDIO_OPUS;
    const uint32_t ch   = s->channels;
    const uint64_t end  = v->loop ? s->loopEnd : s->frames;
    const double   step = halted(v) ? 0.0 : (double)v->pitch * (double)v->doppler;
    const float    k    = 1.0f / 32768.0f;
    double pos = v->position;
    if (opus && st == NULL) { return 0; }

    for (uint32_t i = 0; i < frameCount; i++) {
        const uint64_t i0 = (uint64_t)pos;
        uint64_t i1 = i0 + 1;
        const float t = (float)(pos - (double)i0);
        float l, r;
        if (opus) {
            if (i1 >= end) { i1 = i0; }   /* no interpolation across the loop seam (would need a second window) */
            const float* b = streamFrame(s, st, i1 + s->preSkip);
            const float* a = b ? streamFrame(s, st, i0 + s->preSkip) : NULL;
            if (a == NULL) { v->position = pos; memset(srcBuffer + i * 2, 0, (frameCount - i) * 2 * sizeof(float)); return i; }
            if (ch == 1) { l = r = a[0] + (b[0] - a[0]) * t; }
            else         { l = a[0] + (b[0] - a[0]) * t; r = a[1] + (b[1] - a[1]) * t; }
        } else {
            if (i1 >= end) { i1 = v->loop ? s->loopStart : i0; }
            if (ch == 1) {
                const float x0 = d[i0], x1 = d[i1];
                l = r = (x0 + (x1 - x0) * t) * k;
            } else {
                const float l0 = d[i0 * 2], l1 = d[i1 * 2], r0 = d[i0 * 2 + 1], r1 = d[i1 * 2 + 1];
                l = (l0 + (l1 - l0) * t) * k;
                r = (r0 + (r1 - r0) * t) * k;
            }
        }
        srcBuffer[i * 2 + 0] = l;
        srcBuffer[i * 2 + 1] = r;

        pos += step;
        if (pos >= (double)end) {
            if (!v->loop) { v->position = pos; memset(srcBuffer + (i + 1) * 2, 0, (frameCount - i - 1) * 2 * sizeof(float)); return i + 1; }
            pos = (double)s->loopStart + fmod(pos - (double)end, (double)(end - s->loopStart));
        }
    }
    v->position = pos;
    return frameCount;
}

/* Inaudible 3D voice (beyond every listener): time moves on, nothing is mixed. */
static bool advanceVoice(Voice* v, uint32_t frameCount) {
    if (halted(v)) { return true; }
    const Sound* s = &sounds[v->sound];
    const uint64_t end = v->loop ? s->loopEnd : s->frames;
    v->position += (double)v->pitch * (double)v->doppler * frameCount;
    if (v->position >= (double)end) {
        if (!v->loop) { return false; }
        v->position = (double)s->loopStart + fmod(v->position - (double)end, (double)(end - s->loopStart));
    }
    return true;
}

static float lowpassCoefficient(float cutoff) {
    if (cutoff >= 20000.0f) { return 1.0f; }
    return 1.0f - expf(-2.0f * (float)M_PI * cutoff / VANILLA_AUDIO_SAMPLE_RATE);
}

static bool mixSpatial(Voice* v, float* out, uint32_t frameCount) {
    const float target = voiceTarget(v);

    const Emitter* e = &emitters[v->emitter];
    float emitterVelocity[3] = { 0.0f, 0.0f, 0.0f };
    if (atomic_load_explicit(&e->generation, memory_order_relaxed) == v->emitterGeneration) {
        v->at[0] = atomic_load_explicit(&e->x, memory_order_relaxed);
        v->at[1] = atomic_load_explicit(&e->y, memory_order_relaxed);
        v->at[2] = atomic_load_explicit(&e->z, memory_order_relaxed);
        for (int i = 0; i < 3; i++) { emitterVelocity[i] = atomic_load_explicit(&e->velocity[i], memory_order_relaxed); }
    }

    /* every listener: how loud, from where */
    Hearing hearing[VANILLA_AUDIO_LISTENERS];
    float panL = 0.0f, panR = 0.0f, weight = 0.0f, cutoffSum = 0.0f, wet = 0.0f;
    int loudest = -1;
    if (v->hrtf < 0 && !(v->flags & VANILLA_AUDIO_PLAY_NO_HRTF)) {   /* an HRTF listener may hear it: take a state (none free = PAN) */
        for (uint32_t i = 0; i < listenerViewCount; i++) {
            if (listenerViews[i].mode == VANILLA_AUDIO_LISTENER_HRTF) { v->hrtf = takeHRTF(); break; }
        }
    }
    for (uint32_t i = 0; i < listenerViewCount; i++) {
        const ListenerView* l = &listenerViews[i];
        Hearing* h = &hearing[i];
        hear(v, l, h);
        if (h->gain <= 0.0f) { continue; }
        if (loudest < 0 || h->gain > hearing[loudest].gain) { loudest = (int)i; }
        if (h->wet > wet) { wet = h->wet; }   /* one reverb for everyone: the listener hearing it most */

        const bool useHRTF = l->mode == VANILLA_AUDIO_LISTENER_HRTF && v->hrtf >= 0;
        float cutoff = 22000.0f * powf(0.08f, h->closeness);        /* air: ~1.8 kHz at maxDistance */
        if (!useHRTF) {
            const float behind = h->front < 0.0f ? -h->front : 0.0f;   /* HRTF has its own front / back cues */
            cutoff *= 1.0f - 0.7f * behind;
            const float angle = (h->right + 1.0f) * (float)(M_PI / 4.0);
            panL += h->gain * cosf(angle);
            panR += h->gain * sinf(angle);
        }
        cutoffSum += cutoff * h->gain;
        weight += h->gain;
    }

    /* doppler, seen by the loudest listener: f = (c + listener toward source) / (c + source away from listener) */
    float doppler = 1.0f;
    const float factor = atomic_load_explicit(&dopplerFactor, memory_order_relaxed);
    if (loudest >= 0 && factor > 0.0f && !(v->flags & VANILLA_AUDIO_PLAY_NO_DOPPLER) && hearing[loudest].distance > 1e-3f) {
        const ListenerView* l = &listenerViews[loudest];
        const float c = atomic_load_explicit(&speedOfSound, memory_order_relaxed);
        const float inv = 1.0f / hearing[loudest].distance;
        const float u[3] = { (v->at[0] - l->position[0]) * inv, (v->at[1] - l->position[1]) * inv, (v->at[2] - l->position[2]) * inv };
        float sourceAway = emitterVelocity[0] * u[0] + emitterVelocity[1] * u[1] + emitterVelocity[2] * u[2];
        float listenerToward = l->velocity[0] * u[0] + l->velocity[1] * u[1] + l->velocity[2] * u[2];
        if (sourceAway < -0.9f * c) { sourceAway = -0.9f * c; }
        doppler = (c + listenerToward) / (c + sourceAway);
        doppler = 1.0f + (doppler - 1.0f) * factor;
        if (doppler < 0.5f) { doppler = 0.5f; }
        if (doppler > 2.0f) { doppler = 2.0f; }
    }
    if (v->fresh) { v->doppler = doppler; } else { v->doppler += (doppler - v->doppler) * 0.3f; }

    if (weight <= 0.0f && v->panL == 0.0f && v->panR == 0.0f && v->hrtf < 0) {   /* virtual */
        v->gain = target;
        v->send = 0.0f;
        v->fresh = false;
        return advanceVoice(v, frameCount);
    }
    if (weight <= 0.0f && v->panL == 0.0f && v->panR == 0.0f && v->hrtf >= 0) {
        bool heard = false;
        for (uint32_t i = 0; i < VANILLA_AUDIO_LISTENERS && !heard; i++) { heard = hrtfStates[v->hrtf].gain[i] > 0.0f; }
        if (!heard) { v->gain = target; v->send = 0.0f; v->fresh = false; return advanceVoice(v, frameCount); }
    }

    const uint32_t produced = renderSource(v, frameCount);
    const bool ended = produced < frameCount || (sounds[v->sound].encoding == VANILLA_AUDIO_OPUS && v->stream < 0);

    /* mono + low-pass (coefficient ramps over the block) */
    float coef = (v->flags & VANILLA_AUDIO_PLAY_NO_FILTER) || weight <= 0.0f ? 1.0f : lowpassCoefficient(cutoffSum / weight);
    if (v->fresh) { v->lowpassCoef = coef; v->lowpass = 0.0f; }
    float* mono = monoBuffer + HRTF_TAPS - 1;
    float y = v->lowpass, a = v->lowpassCoef;
    const float da = (coef - a) / (float)frameCount;
    for (uint32_t i = 0; i < frameCount; i++) {
        a += da;
        const float x = (srcBuffer[i * 2] + srcBuffer[i * 2 + 1]) * 0.5f;
        y += a * (x - y);
        mono[i] = y;
    }
    v->lowpass = y;
    v->lowpassCoef = coef;

    /* reverb send (mono, after the distance filter) */
    const float sendTarget = reverbOn ? target * sendAmount(v) * wet : 0.0f;
    if (v->fresh) { v->send = sendTarget; }
    if (reverbOn && (v->send != 0.0f || sendTarget != 0.0f)) {
        float g = v->send;
        const float dg = (sendTarget - g) / (float)frameCount;
        for (uint32_t i = 0; i < frameCount; i++) { g += dg; reverbIn[i] += mono[i] * g; }
    }
    v->send = sendTarget;

    /* PAN listeners: one gain pair, ramped (voice gain x pan) */
    if (v->fresh) { v->panL = panL; v->panR = panR; }
    float gL = v->gain * v->panL, gR = v->gain * v->panR;
    const float dgL = (target * panL - gL) / (float)frameCount, dgR = (target * panR - gR) / (float)frameCount;
    if (gL != 0.0f || gR != 0.0f || dgL != 0.0f || dgR != 0.0f) {
        for (uint32_t i = 0; i < frameCount; i++) {
            gL += dgL; gR += dgR;
            out[i * 2 + 0] += mono[i] * gL;
            out[i * 2 + 1] += mono[i] * gR;
        }
    }

    /* HRTF listeners: their own convolution each, old response -> new one crossfaded, gain ramped */
    if (v->hrtf >= 0) {
        HRTFState* hs = &hrtfStates[v->hrtf];
        memcpy(monoBuffer, hs->history, sizeof(hs->history));
        for (uint32_t li = 0; li < listenerViewCount; li++) {
            const ListenerView* l = &listenerViews[li];
            if (l->mode != VANILLA_AUDIO_LISTENER_HRTF) { continue; }
            /* state is kept per listener slot: find it by generation (views are packed, slots are not) */
            uint32_t k = UINT32_MAX;
            for (uint32_t s2 = 0; s2 < VANILLA_AUDIO_LISTENERS; s2++) { if (hs->listenerGeneration[s2] == l->generation) { k = s2; break; } }
            const Hearing* h = &hearing[li];
            const float newGain = h->gain * target;
            if (k == UINT32_MAX) {
                if (newGain <= 0.0f) { continue; }
                for (uint32_t s2 = 0; s2 < VANILLA_AUDIO_LISTENERS; s2++) { if (hs->listenerGeneration[s2] == 0) { k = s2; break; } }
                if (k == UINT32_MAX) { continue; }
                hs->listenerGeneration[k] = l->generation;
                hrtfResponse(h->right, h->up, h->front, hs->response[k]);
                hs->gain[k] = v->fresh ? newGain : 0.0f;
            }
            const float oldGain = hs->gain[k];
            if (oldGain <= 0.0f && newGain <= 0.0f) { continue; }
            if (h->gain > 0.0f) { hrtfResponse(h->right, h->up, h->front, responseNow); }
            else { memcpy(responseNow, hs->response[k], sizeof(responseNow)); }
            const bool changed = memcmp(responseNow, hs->response[k], sizeof(responseNow)) != 0;
            for (int ear = 0; ear < 2; ear++) {
                convolve(hs->response[k][ear], hrtfOld[ear], frameCount);
                if (changed) { convolve(responseNow[ear], hrtfNew[ear], frameCount); }
            }
            const float step = 1.0f / (float)frameCount;
            for (uint32_t i = 0; i < frameCount; i++) {
                const float w = (float)(i + 1) * step;
                const float g0 = oldGain * (1.0f - w), g1 = newGain * w;
                for (int ear = 0; ear < 2; ear++) {
                    const float yOld = hrtfOld[ear][i], yNew = changed ? hrtfNew[ear][i] : yOld;
                    out[i * 2 + ear] += yOld * g0 + yNew * g1;
                }
            }
            memcpy(hs->response[k], responseNow, sizeof(responseNow));
            hs->gain[k] = newGain;
        }
        /* forget listeners that are gone */
        for (uint32_t s2 = 0; s2 < VANILLA_AUDIO_LISTENERS; s2++) {
            if (hs->listenerGeneration[s2] == 0) { continue; }
            bool alive = false;
            for (uint32_t li = 0; li < listenerViewCount && !alive; li++) {
                alive = listenerViews[li].generation == hs->listenerGeneration[s2] && listenerViews[li].mode == VANILLA_AUDIO_LISTENER_HRTF;
            }
            if (!alive) { hs->listenerGeneration[s2] = 0; hs->gain[s2] = 0.0f; }
        }
        memcpy(hs->history, monoBuffer + frameCount, sizeof(hs->history));
    }

    v->gain = target;
    v->panL = panL;
    v->panR = panR;
    v->fresh = false;
    return !ended;
}

/* Mixes one block of a voice. Gains ramp linearly over the block (no clicks on volume changes, pause, stop).
   Returns false when the sound ended (non-looping). */
static bool mixVoice(Voice* v, float* out, uint32_t frameCount) {
    if (halted(v) && v->gain == 0.0f) { return true; }
    if (v->spatial) { return mixSpatial(v, out, frameCount); }

    const float target = voiceTarget(v);
    const uint32_t produced = renderSource(v, frameCount);
    float g = v->gain;
    const float dg = (target - g) / (float)frameCount;
    for (uint32_t i = 0; i < frameCount; i++) {
        g += dg;
        out[i * 2 + 0] += srcBuffer[i * 2 + 0] * g;
        out[i * 2 + 1] += srcBuffer[i * 2 + 1] * g;
    }
    v->gain = target;

    const float sendTarget = reverbOn ? target * sendAmount(v) : 0.0f;
    if (v->fresh) { v->send = sendTarget; v->fresh = false; }
    if (reverbOn && (v->send != 0.0f || sendTarget != 0.0f)) {
        float s = v->send;
        const float ds = (sendTarget - s) / (float)frameCount;
        for (uint32_t i = 0; i < frameCount; i++) { s += ds; reverbIn[i] += (srcBuffer[i * 2] + srcBuffer[i * 2 + 1]) * 0.5f * s; }
    }
    v->send = sendTarget;
    return produced == frameCount;
}

static void voiceEnded(uint32_t slot) {
    Voice* v = &voices[slot];
    v->active = false;
    freeStream(v);
    uint32_t expected = ((uint32_t)v->generation << 1) | 1u;
    atomic_compare_exchange_strong(&slotState[slot], &expected, (uint32_t)v->generation << 1);
}

static void takeCommands(void) {
    uint32_t tail = atomic_load_explicit(&commandTail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&commandHead, memory_order_acquire);

    for (; tail != head; tail++) {
        const Command* c = &commands[tail & (VANILLA_AUDIO_COMMANDS - 1)];

        if (c->type == CMD_RELEASE_SOUND) {
            for (uint32_t i = 0; i < voiceLimit; i++) {
                if (voices[i].active && voices[i].sound == c->slot) { toTail(&voices[i]); }
            }
            releasing[releasingCount++] = c->slot;
            continue;
        }
        if (c->type == CMD_REVERB) {
            reverbSet((c->flags & 1) ? NULL : &c->reverb, c->reverbFade);
            continue;
        }
        if (c->type == CMD_STOP_BUS) {
            for (uint32_t i = 0; i < voiceLimit; i++) {
                if (voices[i].active && voices[i].bus == c->bus) { toTail(&voices[i]); voiceEnded(i); }
            }
            continue;
        }

        Voice* v = &voices[c->slot];
        if (c->type == CMD_START) {
            toTail(v);   /* stolen slot: the old voice fades out */
            *v = (Voice){ .active = true, .loop = c->flags & 1, .paused = (c->flags & 2) != 0, .bus = c->bus, .generation = c->generation,
                          .sound = c->sound, .position = 0.0, .pitch = c->b, .volume = c->a,
                          .gain = (c->flags & 2) || busHalt[c->bus] ? 0.0f : c->a * busGain[c->bus], .stream = -1,
                          .spatial = c->emitterGeneration != 0, .fresh = true, .emitter = c->emitter,
                          .emitterGeneration = c->emitterGeneration, .minDistance = c->minDistance, .maxDistance = c->maxDistance,
                          .flags = c->playFlags, .doppler = 1.0f, .lowpassCoef = 1.0f, .hrtf = -1 };
            if (v->spatial) {   /* starts where the emitter is now */
                const Emitter* e = &emitters[c->emitter];
                v->at[0] = atomic_load_explicit(&e->x, memory_order_relaxed);
                v->at[1] = atomic_load_explicit(&e->y, memory_order_relaxed);
                v->at[2] = atomic_load_explicit(&e->z, memory_order_relaxed);
            }
            if (sounds[c->sound].encoding == VANILLA_AUDIO_OPUS) {
                v->stream = takeStream(sounds[c->sound].channels);
                if (v->stream < 0) { voiceEnded(c->slot); }   /* every stream decoder busy: the voice does not start */
            }
            continue;
        }
        if (!v->active || v->generation != c->generation) { continue; }

        switch (c->type) {
            case CMD_STOP:   toTail(v); break;
            case CMD_VOLUME: v->volume = c->a; break;
            case CMD_PITCH:  v->pitch  = c->a; break;
            case CMD_PAUSE:  v->paused = c->flags & 1; break;
        }
    }
    atomic_store_explicit(&commandTail, tail, memory_order_release);
}

static void finishReleases(void) {
    for (uint32_t r = 0; r < releasingCount; ) {
        uint32_t sound = releasing[r];
        bool used = false;
        for (uint32_t i = 0; i < VANILLA_AUDIO_TAILS && !used; i++) { used = tails[i].active && tails[i].sound == sound; }
        if (used) { r++; continue; }
        atomic_store_explicit(&sounds[sound].state, SOUND_RELEASED, memory_order_release);
        releasing[r] = releasing[--releasingCount];
    }
}

/* Peak limiter on the master: instant attack, ~50 ms release, then a hard clamp. */
static void limit(float* out, uint32_t frameCount) {
    const float release = 1.0f - expf(-1.0f / (0.05f * VANILLA_AUDIO_SAMPLE_RATE));
    float g = limiterGain;
    for (uint32_t i = 0; i < frameCount; i++) {
        float l = out[i * 2], r = out[i * 2 + 1];
        float peak = fmaxf(fabsf(l), fabsf(r));
        if (peak * g > 1.0f) { g = 1.0f / peak; }
        l *= g; r *= g;
        out[i * 2 + 0] = l > 1.0f ? 1.0f : (l < -1.0f ? -1.0f : l);
        out[i * 2 + 1] = r > 1.0f ? 1.0f : (r < -1.0f ? -1.0f : r);
        g += (1.0f - g) * release;
    }
    limiterGain = g;
}

/* Every live listener once per block: position, right = normalize(forward x up), volume. */
static void viewListeners(void) {
    listenerViewCount = 0;
    for (uint32_t i = 0; i < VANILLA_AUDIO_LISTENERS; i++) {
        Listener* l = &listeners[i];
        const uint32_t generation = atomic_load_explicit(&l->generation, memory_order_relaxed);
        if (!(generation & 1u)) { continue; }
        ListenerView* view = &listenerViews[listenerViewCount];
        float f[3], u[3];
        for (int k = 0; k < 3; k++) {
            view->position[k] = atomic_load_explicit(&l->position[k], memory_order_relaxed);
            view->velocity[k] = atomic_load_explicit(&l->velocity[k], memory_order_relaxed);
            f[k] = atomic_load_explicit(&l->forward[k], memory_order_relaxed);
            u[k] = atomic_load_explicit(&l->up[k], memory_order_relaxed);
        }
        float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
        if (fl < 1e-6f) { f[0] = 0.0f; f[1] = 0.0f; f[2] = 1.0f; fl = 1.0f; }
        for (int k = 0; k < 3; k++) { f[k] /= fl; }
        float r[3] = { f[1] * u[2] - f[2] * u[1], f[2] * u[0] - f[0] * u[2], f[0] * u[1] - f[1] * u[0] };
        const float rl = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        if (rl > 1e-6f) { r[0] /= rl; r[1] /= rl; r[2] /= rl; } else { r[0] = r[1] = r[2] = 0.0f; }
        const float up[3] = { r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0] };   /* right x forward */
        memcpy(view->forward, f, sizeof(f));
        memcpy(view->right, r, sizeof(r));
        memcpy(view->up, up, sizeof(up));
        view->volume = atomic_load_explicit(&l->volume, memory_order_relaxed);
        view->mode = atomic_load_explicit(&l->mode, memory_order_relaxed);
        view->generation = (i << 16) | (generation & 0xFFFFu);   /* unique per slot + life (HRTF states key on it) */
        if (view->generation == 0) { view->generation = 1u << 31; }
        listenerViewCount++;
    }
}

static void mixBlock(void) {
    memset(block, 0, sizeof(block));
    for (uint32_t b = 0; b < VANILLA_AUDIO_BUSES; b++) {   /* before the commands: new voices start at the bus gain */
        busGain[b] = atomic_load_explicit(&busVolume[b], memory_order_relaxed);
        busHalt[b] = atomic_load_explicit(&busPaused[b], memory_order_relaxed);
        busSendGain[b] = atomic_load_explicit(&busSend[b], memory_order_relaxed);
    }
    takeCommands();
    viewListeners();
    reverbOn = reverbActive();
    if (reverbOn) { memset(reverbIn, 0, sizeof(reverbIn)); }

    for (uint32_t i = 0; i < voiceLimit; i++) {
        if (voices[i].active && !mixVoice(&voices[i], block, VANILLA_AUDIO_BLOCK_FRAMES)) { voiceEnded(i); }
    }
    for (uint32_t i = 0; i < VANILLA_AUDIO_TAILS; i++) {
        if (!tails[i].active) { continue; }
        tails[i].paused = false;
        mixVoice(&tails[i], block, VANILLA_AUDIO_BLOCK_FRAMES);
        tails[i].active = false;   /* one block = faded to 0 */
        freeStream(&tails[i]);
    }
    if (releasingCount) { finishReleases(); }
    if (reverbOn) { reverbProcess(reverbIn, block, VANILLA_AUDIO_BLOCK_FRAMES); }

    const float master = atomic_load_explicit(&masterVolume, memory_order_relaxed);
    if (master != 1.0f || masterGain != 1.0f) {
        float g = masterGain;
        const float dg = (master - g) / (float)VANILLA_AUDIO_BLOCK_FRAMES;
        for (uint32_t i = 0; i < VANILLA_AUDIO_BLOCK_FRAMES; i++) { g += dg; block[i * 2] *= g; block[i * 2 + 1] *= g; }
        masterGain = master;
    }

    limit(block, VANILLA_AUDIO_BLOCK_FRAMES);
    audioRingWrite(&ring, block, VANILLA_AUDIO_BLOCK_FRAMES);
}

void VANILLA_AUDIO_pass(void) {
    while (audioRingFilled(&ring) + VANILLA_AUDIO_BLOCK_FRAMES <= targetFrames) { mixBlock(); }

    /* Queue is full enough: sleep until the device takes frames (5 ms cap keeps shutdown fast). */
    audioDeviceWait(5);
}

/* ---------------- init / clean ---------------- */

static void* zalloc(size_t bytes) {
    void* p = VANILLA_mmap(bytes);           /* anonymous mmap = zeroed */
    return p == VANILLA_MAP_FAILED ? NULL : p;
}

static size_t voiceArraysBytes(void) {
    return (size_t)voiceLimit * (sizeof(Voice) + sizeof(_Atomic uint32_t) + sizeof(uint32_t) + sizeof(float) + sizeof(uint64_t));
}

int VANILLA_AUDIO_init(void) {
    soundsBytes = (size_t)soundLimit * (sizeof(Sound) + sizeof(uint32_t));
    voiceBytes  = voiceArraysBytes();
    ringBytes   = (size_t)VANILLA_AUDIO_RING_FRAMES * VANILLA_AUDIO_CHANNELS * sizeof(float);

    uint8_t* sb = zalloc(soundsBytes);
    uint8_t* vb = zalloc(voiceBytes);
    ring.data   = zalloc(ringBytes);
    if (!sb || !vb || !ring.data) {
        if (sb) { VANILLA_munmap(sb, soundsBytes); }
        if (vb) { VANILLA_munmap(vb, voiceBytes); }
        if (ring.data) { VANILLA_munmap(ring.data, ringBytes); ring.data = NULL; }
        return -1;
    }

    sounds    = (Sound*)sb;
    releasing = (uint32_t*)(sb + (size_t)soundLimit * sizeof(Sound));

    /* largest alignment first */
    voices    = (Voice*)vb;                                       vb += (size_t)voiceLimit * sizeof(Voice);
    apiOrder  = (uint64_t*)vb;                                    vb += (size_t)voiceLimit * sizeof(uint64_t);
    slotState = (_Atomic uint32_t*)vb;                            vb += (size_t)voiceLimit * sizeof(_Atomic uint32_t);
    apiSound  = (uint32_t*)vb;                                    vb += (size_t)voiceLimit * sizeof(uint32_t);
    apiVolume = (float*)vb;
    for (uint32_t i = 0; i < voiceLimit; i++) { apiSound[i] = UINT32_MAX; }

    for (uint32_t i = 0; i < voiceLimit; i++) { voices[i].stream = -1; voices[i].hrtf = -1; }

    /* Opus stream decoders, all allocated now (the mixer never allocates). */
    if (streamLimit > 0) {
        const size_t one = ((size_t)opus_decoder_get_size(2) + 63) & ~(size_t)63;
        streamsBytes  = (size_t)streamLimit * sizeof(Stream);
        decoderBytes  = (size_t)streamLimit * one;
        streams       = zalloc(streamsBytes);
        decoderMemory = zalloc(decoderBytes);
        if (!streams || !decoderMemory) { VANILLA_AUDIO_clean(); return -1; }
        for (uint32_t i = 0; i < streamLimit; i++) { streams[i].decoder = (OpusDecoder*)(decoderMemory + (size_t)i * one); }
    }

    emittersBytes = (size_t)emitterLimit * (sizeof(Emitter) + sizeof(Motion) + sizeof(uint32_t));
    emitters = zalloc(emittersBytes);
    if (!emitters) { VANILLA_AUDIO_clean(); return -1; }
    emitterMotion  = (Motion*)((uint8_t*)emitters + (size_t)emitterLimit * sizeof(Emitter));
    apiEmitterFree = (uint32_t*)((uint8_t*)emitterMotion + (size_t)emitterLimit * sizeof(Motion));

    if (hrtfLimit > 0) {
        hrtfBytes  = (size_t)hrtfLimit * sizeof(HRTFState);
        hrtfStates = zalloc(hrtfBytes);
        if (!hrtfStates) { VANILLA_AUDIO_clean(); return -1; }
    }
    apiEmitterFreeCount = emitterLimit;
    for (uint32_t i = 0; i < emitterLimit; i++) { apiEmitterFree[i] = emitterLimit - 1 - i; }   /* slot 0 first */

    for (uint32_t i = 0; i < VANILLA_AUDIO_LISTENERS; i++) { atomic_store(&listeners[i].generation, 0); }
    setListenerDefaults(&listeners[0]);
    atomic_store(&listeners[0].generation, 1);   /* the default listener */

    memset(tails, 0, sizeof(tails));
    releasingCount = 0;
    limiterGain    = 1.0f;
    masterGain     = 1.0f;
    atomic_store(&masterVolume, 1.0f);
    for (uint32_t b = 0; b < VANILLA_AUDIO_BUSES; b++) {
        atomic_store(&busVolume[b], 1.0f);
        atomic_store(&busPaused[b], false);
        atomic_store(&busSend[b], b == VANILLA_AUDIO_BUS_MUSIC || b == VANILLA_AUDIO_BUS_UI ? 0.0f : 1.0f);
    }
    reverbReset();
    reverbOn = false;
    apiOrderNext   = 1;
    apiCursor      = 0;
    atomic_store(&commandHead, 0);
    atomic_store(&commandTail, 0);

    ring.channels       = VANILLA_AUDIO_CHANNELS;
    ring.capacityFrames = VANILLA_AUDIO_RING_FRAMES;
    ring.mask           = VANILLA_AUDIO_RING_FRAMES - 1;
    atomic_store(&ring.writePos, 0);
    atomic_store(&ring.readPos,  0);

    targetFrames = VANILLA_AUDIO_SAMPLE_RATE / 1000 * latencyMs;
    if (targetFrames < 2 * VANILLA_AUDIO_BLOCK_FRAMES) { targetFrames = 2 * VANILLA_AUDIO_BLOCK_FRAMES; }

    if (!audioDeviceOpen(&ring, VANILLA_AUDIO_SAMPLE_RATE, VANILLA_AUDIO_CHANNELS, VANILLA_AUDIO_BLOCK_FRAMES)) {
        VANILLA_AUDIO_clean();
        return -1;
    }
    return 0;
}

void VANILLA_AUDIO_clean(void) {
    audioDeviceClose();

    if (sounds) {
        for (uint32_t i = 0; i < soundLimit; i++) {
            if (sounds[i].data) { VANILLA_munmap(sounds[i].data, sounds[i].bytes); }
        }
        VANILLA_munmap(sounds, soundsBytes);
        sounds = NULL; releasing = NULL;
    }
    if (voices) {
        VANILLA_munmap(voices, voiceBytes);
        voices = NULL; apiOrder = NULL; slotState = NULL; apiSound = NULL; apiVolume = NULL;
    }
    if (ring.data) { VANILLA_munmap(ring.data, ringBytes); ring.data = NULL; }
    if (streams) { VANILLA_munmap(streams, streamsBytes); streams = NULL; }
    if (decoderMemory) { VANILLA_munmap(decoderMemory, decoderBytes); decoderMemory = NULL; }
    if (emitters) { VANILLA_munmap(emitters, emittersBytes); emitters = NULL; apiEmitterFree = NULL; emitterMotion = NULL; }
    if (hrtfStates) { VANILLA_munmap(hrtfStates, hrtfBytes); hrtfStates = NULL; }
}
