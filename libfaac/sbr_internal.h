/*
 * FAAC - Freeware Advanced Audio Coder
 * Copyright (C) 2026 Nils Schimmelmann
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 */

#ifndef SBR_INTERNAL_H
#define SBR_INTERNAL_H

#include "faac_internal.h"
#include "sbr.h"
#include "sbr_analysis.h"
#include "resample.h"
#include "ps.h"
#include "usac.h"

/* A written frame's last envelope and the layout it was coded in: the
 * reference for time-delta coding the next frame's first one. nb 0 = none yet. */
typedef struct {
    int8_t env[SBR_MAX_BANDS];
    int nb;
    int ampRes;
    int coupled;
} SbrEnvRef;

/* Per-channel SBR analysis state. Everything indexed [ch] in SBRInfo lives here. */
typedef struct SBRChannel {
    /* By access-unit parity: a frame reads the previous frame's slot and writes
     * its own, so a frame the rate loop writes again codes against the same
     * reference as the first time. */
    SbrEnvRef ref[2];
} SBRChannel;

/* A channel's quantized envelopes, one level per band. */
typedef struct {
    int8_t envData[SBR_MAX_ENVELOPES][SBR_MAX_BANDS];
} SbrEnvData;

/* One frame's coded SBR payload: every field SbrWrite reads that varies per
 * frame. What it reads that is constant for the stream (bs_* header fields)
 * stays in SBRInfo.
 *
 * Sole home for these values: SbrEncode quantizes into a SBRContext.frameFIFO
 * slot and SbrWrite reads an older one, so the delay costs a ring index. Caching
 * a copy anywhere else reintroduces the skew this ring exists to remove. */
typedef struct SbrFrameData {
    uint8_t numEnvelopes;
    uint8_t eff_amp_res;
    uint8_t frameClass;
    uint8_t tEnv[SBR_MAX_ENVELOPES + 1];
#if FAAC_ENCODER_USAC
    /* The band layout it was analyzed in. */
    uint8_t kx, numBands;
    uint8_t startFreq, stopFreq;    /* start 0: as in the configuration */
#endif
    /* The noise floor and inverse-filter mode are stream constants
     * (SBR_NOISE_LEVEL_DEFAULT, SBR_INVF_MODE), so only the envelope is carried. */
    SbrEnvData ch[];
} SbrFrameData;

#if FAAC_PARAMETRIC
/* Parametric stereo codes one channel, so its parameters use the slot of the
 * other one's envelopes. */
_Static_assert(sizeof(UsacCues) <= sizeof(SbrEnvData), "cues must fit the spare slot");
static inline UsacCues *UsacCuesOf(const SbrFrameData *fd) { return (UsacCues *)(uintptr_t)&fd->ch[1]; }
#if FAAC_ENCODER_PS
_Static_assert(sizeof(PsFrame) <= sizeof(SbrEnvData), "parameters must fit the spare slot");
static inline PsFrame *PsFrameOf(const SbrFrameData *fd) { return (PsFrame *)(uintptr_t)&fd->ch[1]; }
#endif

/* What only parametric stereo needs, in HE-AAC v2 or USAC; absent otherwise. */
typedef struct SbrStereo {
    PsHybrid hybrid;
    PsCarrier carrier;
    /* Energies and cross products per quarter frame and stereo band. */
    float energy[2][4][PS_ANALYSIS_BANDS], cross[4][PS_ANALYSIS_BANDS], crossIm[4][PS_ANALYSIS_BANDS];
#if FAAC_ENCODER_USAC
    /* left, right and complex cross energy from a frame's later part */
    float cueCarry[4][USAC_CUE_GROUPS];
#endif
#if FAAC_ENCODER_PS
    PsRef ref[2];
    /* Analysis-side predecessor: the frame analyzed just before this one. Payloads are
     * written through the frame FIFO several access units later, so ref (updated at
     * write time) is stale by then; the writer emits in analysis order, so this is the
     * reference it will use. analyzed mirrors frameCount for the header cadence. */
    PsRef pred;
    int analyzed;
    /* Frames the held extension went unused, for turn-off hysteresis. */
    int extIdle;
    int numEnv;
#endif
} SbrStereo;
#endif

struct SBRInfo {
#if FAAC_PARAMETRIC
    SbrStereo *stereo;     /* set for one core channel and stereo parameters */
#endif
    /* Coupled rendition of a conventional stereo SBR pair: level, then balance. */
    SbrEnvData cpl[2];
    int frameCount;        /* access units so far; the header repeats every SBR_HEADER_PERIOD */
    int numChannels;
    int sampleRate;        /* full output rate; the dual-rate core runs at sampleRate/2 */

    /* --- frequency band configuration of the frames being analyzed; only a
     * starved or sparse USAC stream changes it --- */
    int kx;
    int k2;
    int numBands;
    int bandEdges[SBR_MAX_BANDS + 1];

    /* --- bitstream header fields --- */
    uint8_t bs_start_freq;
    uint8_t bs_stop_freq;
    uint8_t bs_alter_scale;
    uint8_t bs_freq_scale; /* 1..3: log-spaced master table, 12/10/8 bands per octave */
    uint8_t numEnvFixFix;      /* envelopes in a frame without a transient: 1 or 4 */
#if FAAC_ENCODER_USAC
    bool usac;             /* framed for a USAC stream */
    bool starved;          /* start lower; read by SbrUpdate */
    bool sparse;           /* start higher; likewise */
#endif
    bool rich;             /* core has bits to spare: selects the SBR_*_RICH settings */

    /* --- per-frame state --- */
    /* The header decision is made once per access unit, on the first write
     * request after analysis: the writer runs once per element and again on
     * every CBR retry, and only access units that are actually written count
     * toward the header period. */
    bool headerDecided;
    bool sendHeaderThisFrame;

    /* QMF analysis twiddle factors. */
    float twidCos[SBR_QMF_BANDS_64];
    float twidSin[SBR_QMF_BANDS_64];
    float oddCos [SBR_QMF_BANDS_64];
    float oddSin [SBR_QMF_BANDS_64];

    /* QMF history follows the fixed channel count. */
    SBRChannel ch[];
};

struct SBRContext {
    unsigned long fullSampleRate;
    unsigned int  fullSampleRateIdx;
    SBRInfo      *sbrInfo;
    struct Resampler *resampler;

    /* Shared signal analysis */
    SignalAnalysis *signalAnalysis;
    /* Coded-payload delay ring; see SBR_FRAME_FIFO. frameHead is the newest
       entry, so its successor (frameHead + 1) % SBR_FRAME_FIFO is the oldest --
       the payload the current access unit emits. */
    SbrFrameData *frameFIFO[SBR_FRAME_FIFO];
    int          frameHead;
    /* Channel-sized payload slots share the context allocation. */
    unsigned char frameData[];
};

SBRInfo *SbrInit(int channels, int sampleRate, unsigned long bitRate, bool usac);
/* Recompute the bitrate-dependent band config without reallocating; lets
 * SetConfiguration adjust an existing handle. */
void SbrUpdate(SBRInfo *sbr, unsigned long bitRate);
#if FAAC_ENCODER_USAC
/* The crossover of the frame that the next access unit carries, once its
 * successor was analyzed. */
unsigned int SbrNextXOverBandwidth(const SBRContext *sbrCtx);
#endif
int build_freq_table(SBRInfo *sbr);
void SbrEnd(SBRInfo *sbr);

/* A compile-time false result removes all PS branches in disabled builds. */
static inline bool PsIsActive(const SBRInfo *sbr)
{
#if FAAC_PARAMETRIC
    return sbr->stereo != NULL;
#else
    (void)sbr;
    return false;
#endif
}

static inline bool SbrIsUsac(const SBRInfo *sbr)
{
#if FAAC_ENCODER_USAC
    return sbr->usac;
#else
    (void)sbr;
    return false;
#endif
}

/* Only USAC changes the layout within a stream. */
static inline int sbr_frame_bands(const SBRInfo *sbr, const SbrFrameData *fd)
{
#if FAAC_ENCODER_USAC
    (void)sbr;
    return fd->numBands;
#else
    (void)fd;
    return sbr->numBands;
#endif
}

/* USAC's crossover is as low as a rich core's at every rate. */
static inline int sbr_invf_mode(const SBRInfo *sbr)
{
    return sbr->rich || SbrIsUsac(sbr) ? SBR_INVF_MODE_RICH : SBR_INVF_MODE;
}

#if FAAC_PARAMETRIC
void SbrQmfAnalysisComplex(SBRInfo *, const float *, float *, float *, int, int);
#endif
void SbrQmfAnalysis(SBRInfo *sbr, const float * restrict ovl_pos, float * restrict energy, int kx, int k2);
/* Quantizes this frame's payload directly into *fd (a delay-line slot). */
void SbrEncode(SBRInfo *sbr, float *timeDomain[MAX_CHANNELS], int numChannels, const bool *isLfe, int numSamples, struct SignalAnalysis *sa, SbrFrameData *fd);

#endif
