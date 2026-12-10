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

#include "audio_reverb.h"
#include <math.h>
#include <string.h>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif

/*
 * Feedback delay network (Jot): pre-delay -> 4 series allpasses (diffusion) -> 8 delay lines fed back through a
 * Householder matrix. Every line has a gain for the mid decay time and a one-pole low-pass so the highs die
 * faster (hfDecay). Two orthogonal sign patterns over the lines give a decorrelated stereo output.
 */

#define LINES     8
#define LINE_MAX  4608                       /* longest line at size 1 (base 4507) */
#define PRE_MAX   (VANILLA_AUDIO_SAMPLE_RATE * 3 / 10 + 1)
#define AP_COUNT  4
#define AP_MAX    400
#define AP_GAIN   0.62f

static const uint32_t lineBase[LINES] = { 2053, 2399, 2741, 3109, 3457, 3803, 4153, 4507 };   /* ~43..94 ms */
static const uint32_t apBase[AP_COUNT] = { 149, 211, 293, 397 };
static const float signIn[LINES] = { 1, -1, -1, 1, 1, -1, -1, 1 };
static const float signL[LINES]  = { 1, 1, -1, -1, 1, 1, -1, -1 };
static const float signR[LINES]  = { 1, -1, 1, -1, 1, -1, 1, -1 };

typedef struct {
    bool     on;             /* processing (input on or tail ringing) */
    bool     kill;           /* fade the output out over this block, then stop (a new setting needs this one) */
    VANILLA_AUDIO_ReverbDesc desc;
    float    in, inTarget, inStep;   /* input weight, ramped per frame */
    uint32_t silent;         /* frames of silent input in a row */
    uint32_t ringFrames;     /* tail length: after this many silent frames the output is below -90 dB */

    uint32_t len[LINES], pos[LINES];
    float    g[LINES], damp[LINES], lp[LINES];
    uint32_t preLen, prePos;
    uint32_t apLen[AP_COUNT], apPos[AP_COUNT];

    float    line[LINES][LINE_MAX];
    float    pre[PRE_MAX];
    float    ap[AP_COUNT][AP_MAX];
} Instance;

static Instance inst[2];
static int      live = -1;            /* instance receiving input (-1 = reverb off) */
static bool     pending = false;      /* a setting waiting for a killed instance to be free */
static VANILLA_AUDIO_ReverbDesc pendingDesc;
static uint32_t pendingFade = 0;

/* ---------------- presets ---------------- */

static const VANILLA_AUDIO_ReverbDesc presets[VANILLA_AUDIO_REVERB_PRESETS] = {
    /* wet: steady wet / dry with noise in ~ small room -16 dB, room -13, bathroom -8, corridor -11, hall -9,
       cathedral -6, cave -7, arena -10, outdoor -20 (starting points, tune by ear)
                                      decay  hf    pre     size  wet */
    [VANILLA_AUDIO_REVERB_OFF]        = { 1.0f, 1.0f, 0.0f,   0.5f, 0.0f },
    [VANILLA_AUDIO_REVERB_SMALL_ROOM] = { 0.4f, 0.8f, 0.003f, 0.15f, 0.32f },
    [VANILLA_AUDIO_REVERB_ROOM]       = { 0.8f, 0.7f, 0.007f, 0.35f, 0.43f },
    [VANILLA_AUDIO_REVERB_BATHROOM]   = { 1.5f, 0.9f, 0.005f, 0.2f,  0.50f },
    [VANILLA_AUDIO_REVERB_CORRIDOR]   = { 1.2f, 0.6f, 0.010f, 0.4f,  0.50f },
    [VANILLA_AUDIO_REVERB_HALL]       = { 2.2f, 0.6f, 0.020f, 0.8f,  0.62f },
    [VANILLA_AUDIO_REVERB_CATHEDRAL]  = { 5.5f, 0.5f, 0.035f, 1.0f,  0.67f },
    [VANILLA_AUDIO_REVERB_CAVE]       = { 3.0f, 0.9f, 0.025f, 0.7f,  0.60f },
    [VANILLA_AUDIO_REVERB_ARENA]      = { 4.0f, 0.4f, 0.060f, 1.0f,  0.51f },
    [VANILLA_AUDIO_REVERB_OUTDOOR]    = { 0.6f, 0.3f, 0.040f, 0.6f,  0.26f },
};

bool reverbPreset(uint32_t preset, VANILLA_AUDIO_ReverbDesc* out) {
    if (preset >= VANILLA_AUDIO_REVERB_PRESETS || !out) { return false; }
    *out = presets[preset];
    return true;
}

/* ---------------- instances ---------------- */

static float clampf(float v, float lo, float hi) { return !(v >= lo) ? lo : (v > hi ? hi : v); }

static VANILLA_AUDIO_ReverbDesc sanitize(const VANILLA_AUDIO_ReverbDesc* d) {
    return (VANILLA_AUDIO_ReverbDesc){
        .decayTime = clampf(d->decayTime, 0.1f, 20.0f),
        .hfDecay   = clampf(d->hfDecay, 0.1f, 1.0f),
        .preDelay  = clampf(d->preDelay, 0.0f, 0.3f),
        .size      = clampf(d->size, 0.0f, 1.0f),
        .wet       = clampf(d->wet, 0.0f, 2.0f),
    };
}

static bool sameDesc(const VANILLA_AUDIO_ReverbDesc* a, const VANILLA_AUDIO_ReverbDesc* b) {
    return a->decayTime == b->decayTime && a->hfDecay == b->hfDecay && a->preDelay == b->preDelay &&
           a->size == b->size && a->wet == b->wet;
}

static void startInstance(Instance* r, const VANILLA_AUDIO_ReverbDesc* d) {
    const float fs = (float)VANILLA_AUDIO_SAMPLE_RATE;
    r->desc = *d;
    const float scale = 0.12f + 0.88f * d->size;
    for (int k = 0; k < LINES; k++) {
        uint32_t len = (uint32_t)((float)lineBase[k] * scale) | 1u;
        if (len < 65) { len = 65 + 2 * (uint32_t)k; }
        r->len[k] = len;
        r->pos[k] = 0;
        r->lp[k] = 0.0f;
        r->g[k] = powf(10.0f, -3.0f * (float)len / (fs * d->decayTime));
        const float gh = powf(10.0f, -3.0f * (float)len / (fs * d->decayTime * d->hfDecay));
        const float ratio = gh / r->g[k];                       /* Nyquist gain of the low-pass */
        r->damp[k] = (1.0f - ratio) / (1.0f + ratio);
        memset(r->line[k], 0, len * sizeof(float));
    }
    const float apScale = 0.4f + 0.6f * d->size;
    for (int k = 0; k < AP_COUNT; k++) {
        r->apLen[k] = (uint32_t)((float)apBase[k] * apScale) | 1u;
        r->apPos[k] = 0;
        memset(r->ap[k], 0, r->apLen[k] * sizeof(float));
    }
    r->preLen = (uint32_t)(d->preDelay * fs);
    r->prePos = 0;
    if (r->preLen) { memset(r->pre, 0, r->preLen * sizeof(float)); }
    r->ringFrames = (uint32_t)((d->decayTime * 1.5f + d->preDelay) * fs) + VANILLA_AUDIO_BLOCK_FRAMES;
    r->silent = 0;
    r->kill = false;
    r->on = true;
}

static void fadeInput(Instance* r, float target, uint32_t fadeFrames) {
    r->inTarget = target;
    r->inStep = (target - r->in) / (float)fadeFrames;
}

void reverbReset(void) {
    inst[0].on = false; inst[0].kill = false;
    inst[1].on = false; inst[1].kill = false;
    live = -1;
    pending = false;
}

bool reverbActive(void) { return inst[0].on || inst[1].on; }

void reverbSet(const VANILLA_AUDIO_ReverbDesc* desc, uint32_t fadeFrames) {
    if (fadeFrames < VANILLA_AUDIO_BLOCK_FRAMES) { fadeFrames = VANILLA_AUDIO_BLOCK_FRAMES; }
    pending = false;

    if (!desc || !(desc->wet > 0.0f)) {                    /* off: the live one stops taking input and rings out */
        if (live >= 0) { fadeInput(&inst[live], 0.0f, fadeFrames); }
        live = -1;
        return;
    }
    const VANILLA_AUDIO_ReverbDesc d = sanitize(desc);
    if (live >= 0 && sameDesc(&inst[live].desc, &d)) { fadeInput(&inst[live], 1.0f, fadeFrames); return; }

    int other;
    if (live >= 0) { other = 1 - live; }
    else if (!inst[0].on || !inst[1].on) { other = inst[0].on ? 1 : 0; }
    else { other = inst[0].in <= inst[1].in ? 0 : 1; }
    Instance* r = &inst[other];

    if (r->on && !r->kill && sameDesc(&r->desc, &d)) {     /* going back to the space we just left: no restart */
        fadeInput(r, 1.0f, fadeFrames);
        if (live >= 0) { fadeInput(&inst[live], 0.0f, fadeFrames); }
        live = other;
        return;
    }
    if (r->on) {                                           /* still ringing with another setting: cut it first */
        r->kill = true;
        pending = true;
        pendingDesc = d;
        pendingFade = fadeFrames;
        return;
    }
    startInstance(r, &d);
    r->in = 0.0f;
    fadeInput(r, 1.0f, fadeFrames);
    if (live >= 0) { fadeInput(&inst[live], 0.0f, fadeFrames); }
    live = other;
}

static void processInstance(Instance* r, const float* in, bool inputSilent, float* out, uint32_t frameCount) {
    /* nothing coming in and the tail has died away: skip (and stop when no more input will come) */
    if (inputSilent || (r->in == 0.0f && r->inTarget == 0.0f)) { r->silent += frameCount; } else { r->silent = 0; }
    if (r->silent > r->ringFrames && !r->kill) {
        if (r->inTarget == 0.0f && r->in == 0.0f) { r->on = false; }
        return;
    }

    const float outScale = r->desc.wet * 0.35355339f;      /* 1 / sqrt(8) */
    float outGain = outScale;
    const float outStep = r->kill ? -outScale / (float)frameCount : 0.0f;
    const float inScale = 0.35355339f;

    for (uint32_t i = 0; i < frameCount; i++) {
        /* input weight ramp */
        if (r->in != r->inTarget) {
            r->in += r->inStep;
            if ((r->inStep > 0.0f && r->in > r->inTarget) || (r->inStep < 0.0f && r->in < r->inTarget)) { r->in = r->inTarget; }
        }
        float x = r->kill ? 0.0f : in[i] * r->in;

        if (r->preLen) {
            const float delayed = r->pre[r->prePos];
            r->pre[r->prePos] = x;
            if (++r->prePos == r->preLen) { r->prePos = 0; }
            x = delayed;
        }
        for (int k = 0; k < AP_COUNT; k++) {               /* allpass: (g + z^-N) / (1 + g z^-N) */
            float* buf = r->ap[k];
            const float dly = buf[r->apPos[k]];
            const float v = x - AP_GAIN * dly;
            buf[r->apPos[k]] = v;
            x = dly + AP_GAIN * v;
            if (++r->apPos[k] == r->apLen[k]) { r->apPos[k] = 0; }
        }

        float d[LINES], s[LINES], sum = 0.0f, L = 0.0f, R = 0.0f;
        for (int k = 0; k < LINES; k++) {
            d[k] = r->line[k][r->pos[k]];
            r->lp[k] = d[k] * (1.0f - r->damp[k]) + r->lp[k] * r->damp[k];
            s[k] = r->lp[k] * r->g[k];
            sum += s[k];
            L += signL[k] * d[k];
            R += signR[k] * d[k];
        }
        sum *= 2.0f / LINES;                               /* Householder: I - 2/N * ones */
        x *= inScale;
        for (int k = 0; k < LINES; k++) {
            r->line[k][r->pos[k]] = s[k] - sum + signIn[k] * x;
            if (++r->pos[k] == r->len[k]) { r->pos[k] = 0; }
        }
        out[i * 2 + 0] += L * outGain;
        out[i * 2 + 1] += R * outGain;
        outGain += outStep;
    }
    if (r->kill) { r->on = false; r->kill = false; }
}

void reverbProcess(const float* in, float* out, uint32_t frameCount) {
#if defined(__SSE__)
    _mm_setcsr(_mm_getcsr() | 0x8040);                     /* flush denormals to zero (decaying tails) */
#endif
    bool silent = true;
    for (uint32_t i = 0; i < frameCount && silent; i++) { silent = in[i] == 0.0f; }

    for (int k = 0; k < 2; k++) {
        if (inst[k].on) { processInstance(&inst[k], in, silent, out, frameCount); }
    }
    if (pending) {                                         /* the killed instance is free now */
        pending = false;
        const VANILLA_AUDIO_ReverbDesc d = pendingDesc;
        reverbSet(&d, pendingFade);
    }
}
