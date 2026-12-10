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

#ifndef VANILLA_AUDIO_WRAPPER_H
#define VANILLA_AUDIO_WRAPPER_H

#include "primitives.h"

#include <stdbool.h>
#include <stdint.h>
#ifndef VANILLA_DLOPEN_RAW
    #if defined(_WIN32)
        #ifndef WIN32_LEAN_AND_MEAN
            #define WIN32_LEAN_AND_MEAN
        #endif
        #include <windows.h>
        #define VANILLA_DLOPEN_RAW(path)    ((void*)LoadLibraryA(path))
        #define VANILLA_DLSYM_RAW(h, name)  ((void*)GetProcAddress((HMODULE)(h), (name)))
        #define VANILLA_DLCLOSE_RAW(h)      FreeLibrary((HMODULE)(h))
        #define VANILLA_LIBRARY_EXTENSION   ".dll"
    #else
        #include <dlfcn.h>
        #define VANILLA_DLOPEN_RAW(path)    VANILLA_DLOPEN_RAW(path)
        #define VANILLA_DLSYM_RAW(h, name)  dlsym((h), (name))
        #define VANILLA_DLCLOSE_RAW(h)      dlclose(h)
        #define VANILLA_LIBRARY_EXTENSION   ".so"
    #endif
#endif

#ifndef __VANILLA_WRAPPER_REDEF
#define __VANILLA_WRAPPER_REDEF
#define VANILLA_DLOPEN(path)          VANILLA_DLOPEN_RAW(path)
#define VANILLA_DLSYM(h, name, field) (*(void**)(&field) = VANILLA_DLSYM_RAW((h), (name)))
#define VANILLA_DLCLOSE(h)            VANILLA_DLCLOSE_RAW(h)
#endif

/* All calls from ONE thread (the ANYCORE main thread). Load with MODULE_INDEPENDENT: g_anycorewrapper.loadModule(core, "./vanilla_audio.so", MODULE_INDEPENDENT, 0.0, &handle); */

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

#define VANILLA_AUDIO_LISTENER_PAN  0   /* default: stereo pan + behind / distance muffling (speakers, headphones) */
#define VANILLA_AUDIO_LISTENER_HRTF 1   /* binaural, for headphones: front / back / up / down (MIT KEMAR data) */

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

typedef struct {
    /* Returns the VANILLA AUDIO version. */
    uint32_t (*getVersion) (void);

    /* Registers a sound (48000 Hz, 1 or 2 channels; PCM16 or Opus packets, see VANILLA_AUDIO_SoundCreateInfo). Copied. */
    VANILLA_AUDIO_RESULT (*registerSound) (const VANILLA_AUDIO_SoundCreateInfo* info, SoundID* outSound);

    /* Stops its voices (short fade) and frees the sound; the memory goes once the mixer lets go. */
    VANILLA_AUDIO_RESULT (*unregisterSound) (SoundID sound);

    /* Starts a voice (desc NULL = volume 1, pitch 1, no loop). Pool full -> the quietest voice (oldest on ties)
       gives its slot; over the sound's maxInstances -> its oldest voice does. outVoice may be NULL. */
    VANILLA_AUDIO_RESULT (*playSound) (SoundID sound, const VANILLA_AUDIO_PlayDesc* desc, VoiceID* outVoice);

    /* Voice controls. Changes ramp over 5 ms (no clicks). A finished / stopped / stolen voice's handle simply
       becomes invalid (ERR_INVALID_HANDLE, harmless). */
    VANILLA_AUDIO_RESULT (*stopVoice) (VoiceID voice);
    VANILLA_AUDIO_RESULT (*setVoiceVolume) (VoiceID voice, float volume);
    VANILLA_AUDIO_RESULT (*setVoicePitch) (VoiceID voice, float pitch);
    VANILLA_AUDIO_RESULT (*setVoicePaused) (VoiceID voice, bool paused);
    bool (*isVoicePlaying) (VoiceID voice);

    /* 3D. Emitters = positions sounds play at (PlayDesc.emitter); listeners = the ears (several: each hears every 3D
       voice by distance + pan, all summed into the output). Positions are the module's own: behaviours copy their
       entities' / camera's positions in every loop. Listener right = forward x up (the camera's basis). Slot 0 is
       the default listener (exists from start, at the origin facing +Z). */
    VANILLA_AUDIO_RESULT (*createEmitter) (EmitterID* outEmitter);
    VANILLA_AUDIO_RESULT (*destroyEmitter) (EmitterID emitter);     /* its voices stay where it was last */
    VANILLA_AUDIO_RESULT (*setEmitterPosition) (EmitterID emitter, float x, float y, float z);
    ListenerID (*getDefaultListener) (void);
    VANILLA_AUDIO_RESULT (*createListener) (ListenerID* outListener);  /* up to 8 listeners in all */
    VANILLA_AUDIO_RESULT (*destroyListener) (ListenerID listener);
    VANILLA_AUDIO_RESULT (*setListener) (ListenerID listener, const float position[3], const float forward[3], const float up[3]);
    VANILLA_AUDIO_RESULT (*setListenerVolume) (ListenerID listener, float volume);
    VANILLA_AUDIO_RESULT (*setListenerMode) (ListenerID listener, int mode);   /* VANILLA_AUDIO_LISTENER_* */

    /* Doppler: factor 0 = off, 1 = physical (default); speed of sound in m/s (default 343, <= 1 = keep). Velocities
       come from position updates by themselves. */
    void (*setDoppler) (float factor, float speedOfSound);

    /* Buses: volume (ramped, >= 0, default 1), pause (voices freeze in time + fade; resume where they were), stop
       all of a bus's voices. Master volume scales the whole mix. */
    VANILLA_AUDIO_RESULT (*setBusVolume) (uint32_t bus, float volume);
    float (*getBusVolume) (uint32_t bus);
    VANILLA_AUDIO_RESULT (*setBusPaused) (uint32_t bus, bool paused);
    VANILLA_AUDIO_RESULT (*stopBus) (uint32_t bus);
    VANILLA_AUDIO_RESULT (*setMasterVolume) (float volume);
    float (*getMasterVolume) (void);

    /* Reverb: ONE for the whole mix (the space the listener is in; runtime reverb zones / behaviours pick it).
       desc NULL = off. A change crossfades over fadeSeconds (0 .. 10) and the old space's tail rings out by itself.
       getReverbPreset fills a preset's values (to tweak and pass to setReverb). */
    VANILLA_AUDIO_RESULT (*setReverb) (const VANILLA_AUDIO_ReverbDesc* desc, float fadeSeconds);
    VANILLA_AUDIO_RESULT (*setReverbPreset) (uint32_t preset, float fadeSeconds);   /* VANILLA_AUDIO_REVERB_* */
    VANILLA_AUDIO_RESULT (*getReverbPreset) (uint32_t preset, VANILLA_AUDIO_ReverbDesc* outDesc);

    /* How much of a bus goes to the reverb, 0 .. 2 (defaults: SFX, VOICE, 4..7 = 1; MUSIC, UI = 0).
       PlayDesc.flags VANILLA_AUDIO_PLAY_NO_REVERB keeps one voice dry. */
    VANILLA_AUDIO_RESULT (*setBusReverbSend) (uint32_t bus, float amount);
    float (*getBusReverbSend) (uint32_t bus);

    /* Times the device found the mixer behind (audible gaps). Should stay 0. */
    uint64_t (*getUnderruns) (void);

    /* Limits, before start (defaults: 128 voices playing at once (max 1024), 1024 loaded sounds, 20 ms latency (10..100)). */
    void (*setVoiceLimit) (uint32_t limit);
    void (*setSoundLimit) (uint32_t limit);
    void (*setLatency) (uint32_t milliseconds);

    /* Opus voices playing at once (one decoder each, ~26 KB), before start. Default 32, max 1024. When all are
       busy a new Opus voice does not start. PCM16 voices do not use them. */
    void (*setStreamLimit) (uint32_t limit);

    /* Emitters, before start. Default 1024, max 65536. */
    void (*setEmitterLimit) (uint32_t limit);

    /* 3D voices an HRTF listener can hear at once (state ~9 KB each), before start. Default 64, max 1024. Beyond it
       new voices are panned. */
    void (*setHRTFLimit) (uint32_t limit);
} VANILLA_AUDIO_Wrapper;

static inline bool VANILLA_AUDIO_Wrapper_init(VANILLA_AUDIO_Wrapper* w, void* libHandle) {
    if (!w || !libHandle) { return false; }

    *w = (VANILLA_AUDIO_Wrapper){0};

    VANILLA_DLSYM(libHandle, "VANILLA_getVersion", w->getVersion);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_registerSound", w->registerSound);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_unregisterSound", w->unregisterSound);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_playSound", w->playSound);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_stopVoice", w->stopVoice);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setVoiceVolume", w->setVoiceVolume);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setVoicePitch", w->setVoicePitch);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setVoicePaused", w->setVoicePaused);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_isVoicePlaying", w->isVoicePlaying);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_createEmitter", w->createEmitter);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_destroyEmitter", w->destroyEmitter);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setEmitterPosition", w->setEmitterPosition);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_getDefaultListener", w->getDefaultListener);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_createListener", w->createListener);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_destroyListener", w->destroyListener);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setListener", w->setListener);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setListenerVolume", w->setListenerVolume);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setBusVolume", w->setBusVolume);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_getBusVolume", w->getBusVolume);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setBusPaused", w->setBusPaused);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_stopBus", w->stopBus);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setMasterVolume", w->setMasterVolume);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_getMasterVolume", w->getMasterVolume);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_getUnderruns", w->getUnderruns);
    VANILLA_DLSYM(libHandle, "VANILLA_setVoiceLimit", w->setVoiceLimit);
    VANILLA_DLSYM(libHandle, "VANILLA_setSoundLimit", w->setSoundLimit);
    VANILLA_DLSYM(libHandle, "VANILLA_setLatency", w->setLatency);
    VANILLA_DLSYM(libHandle, "VANILLA_setStreamLimit", w->setStreamLimit);
    VANILLA_DLSYM(libHandle, "VANILLA_setEmitterLimit", w->setEmitterLimit);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setListenerMode", w->setListenerMode);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setDoppler", w->setDoppler);
    VANILLA_DLSYM(libHandle, "VANILLA_setHRTFLimit", w->setHRTFLimit);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setReverb", w->setReverb);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setReverbPreset", w->setReverbPreset);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_getReverbPreset", w->getReverbPreset);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_setBusReverbSend", w->setBusReverbSend);
    VANILLA_DLSYM(libHandle, "VANILLA_AUDIO_getBusReverbSend", w->getBusReverbSend);

    return
        w->getVersion != NULL &&
        w->registerSound != NULL &&
        w->unregisterSound != NULL &&
        w->playSound != NULL &&
        w->stopVoice != NULL &&
        w->setVoiceVolume != NULL &&
        w->setVoicePitch != NULL &&
        w->setVoicePaused != NULL &&
        w->isVoicePlaying != NULL &&
        w->createEmitter != NULL &&
        w->destroyEmitter != NULL &&
        w->setEmitterPosition != NULL &&
        w->getDefaultListener != NULL &&
        w->createListener != NULL &&
        w->destroyListener != NULL &&
        w->setListener != NULL &&
        w->setListenerVolume != NULL &&
        w->setBusVolume != NULL &&
        w->getBusVolume != NULL &&
        w->setBusPaused != NULL &&
        w->stopBus != NULL &&
        w->setMasterVolume != NULL &&
        w->getMasterVolume != NULL &&
        w->getUnderruns != NULL &&
        w->setVoiceLimit != NULL &&
        w->setSoundLimit != NULL &&
        w->setLatency != NULL &&
        w->setStreamLimit != NULL &&
        w->setEmitterLimit != NULL &&
        w->setListenerMode != NULL &&
        w->setDoppler != NULL &&
        w->setHRTFLimit != NULL &&
        w->setReverb != NULL &&
        w->setReverbPreset != NULL &&
        w->getReverbPreset != NULL &&
        w->setBusReverbSend != NULL &&
        w->getBusReverbSend != NULL;
}

static inline void VANILLA_AUDIO_injectWrapper(VANILLA_AUDIO_Wrapper* w, void* behaviourHandle) {
    if (!w || !behaviourHandle) { return; }
    void (*injectWrapper) (VANILLA_AUDIO_Wrapper*) = NULL;
    VANILLA_DLSYM(behaviourHandle, "injectVANILLAAUDIOWrapper", injectWrapper);
    if (injectWrapper) { injectWrapper(w); }
}

#endif /* VANILLA_AUDIO_WRAPPER_H */
