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

/* USAC (xHE-AAC) framing around the AAC core: configuration, scalefactor and
 * noise filling plan, arithmetic-coded spectra, stereo prediction. */

#ifndef USAC_H
#define USAC_H

#include <stdint.h>
#include "bitstream.h"
#include "coder.h"
#include "faac_internal.h"

/* The largest configuration, Parametric Stereo at CBR, takes 116 bits. A loudness
 * with a peak adds 48 and gains 148. The audio-specific header has 19. */
enum { USAC_CONFIG_BYTES = FAAC_ENCODER_UNIDRC ? 39 : 15, USAC_ASC_BYTES = USAC_CONFIG_BYTES + 3 };

struct faacEncStruct;
struct SBRInfo;
struct SbrFrameData;
struct SbrStereo;

/* Coded values per stereo cue. */
#define USAC_CUE_GROUPS 14
/* Phase differences go up to about 15 kHz. */
#define USAC_PHASE_GROUPS 13

/* A frame's level differences, coherences and phases in eighths of a turn. */
typedef struct {
    int8_t cld[USAC_CUE_GROUPS], coherence[USAC_CUE_GROUPS], phase[USAC_CUE_GROUPS];
} UsacCues;

#if FAAC_ENCODER_USAC
#include "usac_ac.h"
#include "usac_lpd.h"

/* Energy step that calls for short windows in a core below SBR. */
#define USAC_SBR_ATTACK_RATIO 2.0f

/* Below this rate per channel a pair cannot afford four SBR envelopes each. */
#define USAC_FOUR_ENVELOPES_BITRATE 12000

enum { USAC_MAX_PAIRS = (NSFB_LONG + 1) / 2 };

/* A decoder fills zeroed lines from this one up. */
static inline int UsacNoiseStart(const CoderInfo *ci)
{
    return ci->block_type == ONLY_SHORT_WINDOW ? 20 : 160;
}

/* ms_mask values of the stereo data. */
enum { USAC_MS_NONE = 0, USAC_MS_ALL = 2, USAC_MS_PREDICT = 3 };

/* What a frame leaves behind for the next one to code against. */
typedef struct {
    int8_t alpha[USAC_MAX_PAIRS];   /* prediction coefficients of the last group */
    bool wasShort;                  /* the window kind they belong to */
#if FAAC_PARAMETRIC
    int8_t cues[3][USAC_CUE_GROUPS];
#endif
} UsacHistory;

/* What belongs to the two channels of a stereo stream. */
typedef struct {
    /* Rate control writes a frame several times: each write starts from
     * history[frame & 1] and leaves its result in the other slot, which
     * becomes current when the frame is committed. */
    UsacHistory history[2];
    int msMode;
    /* How unlike the channels are, as a sum of weighted shares: over about 3 s,
     * and over the last few frames. */
    struct { float unlike, weight; } slow, fast;
    float peak;                     /* most energy in a frame before */
    int heard, pause;               /* frames that counted at first; to let pass */
    float loudL, loudR;             /* energies, smoothed */
    bool right;                     /* the one signal is the right channel */
    bool merging;                   /* one signal for both channels, unless the frame is wide */
#ifdef FAAC_STATS
    bool sideOut[MAX_SCFAC_BANDS / 2]; /* per group and pair of bands */
#endif
    float alike;                    /* share of the sound level cues explain, smoothed */
    /* Per group and pair of bands, as MAX_SCFAC_BANDS / 2 covers both layouts. */
    int8_t alpha[MAX_SHORT_WINDOWS * (NSFB_SHORT + 1) / 2];
} UsacPair;
#define USAC_ALPHA_UNUSED INT8_MIN

enum { USAC_CHANNELS = MAX_CHANNELS < 2 ? MAX_CHANNELS : 2 };

typedef struct UsacEncoder {
    unsigned int frame;             /* access units committed so far */
    uint8_t config[USAC_CONFIG_BYTES], asc[USAC_ASC_BYTES];
    int configBits;

    UsacPair pair;

    uint8_t noiseLevel[USAC_CHANNELS], noiseOffset[USAC_CHANNELS];
    uint8_t maxSfb[USAC_CHANNELS];

    bool idle;                      /* the frame codes no spectrum */
    bool rewrite;                   /* the frame was written before, too large */

#if FAAC_ENCODER_UNIDRC
    int8_t gain;                    /* sent last, in 0.25 dB */
#endif

    int padding;                    /* bits of fill to write ahead of the audio */
    int spare;                      /* bits left in the last byte of the last write */

    /* Bits of the last write that rate control should not see. */
    int unratedBits;

    float supply;                   /* log2 of rate control's quality, smoothed */
    float flatness;                 /* log2 of geometric over arithmetic mean, smoothed */
    float low, high;                /* energy where that was taken and above, smoothed */
    uint8_t looks;                  /* frames in these, up to their span */

    UsacSpeech *speech;             /* NULL where the mode is not used */

    UsacAcRow row[][2];             /* per core channel, part of its history */
} UsacEncoder;

/* Replaces the USAC object type by the core layout for the configured rate. */
int UsacInit(struct faacEncStruct *hEncoder);
/* Once the core, SBR and stereo settings are final: tuning and configuration. */
void UsacConfigure(struct faacEncStruct *hEncoder);
int UsacWriteAsc(struct faacEncStruct *hEncoder);
/* Before anything alters the spectra: whether a few clear tones make them up. */
void UsacLookSparse(struct faacEncStruct *hEncoder, const CoderInfo *ci);
/* After the short windows of a channel, or of both (cr may be NULL), were grouped. */
void UsacLimitGroups(const struct faacEncStruct *hEncoder, CoderInfo *ci, const float *xl, CoderInfo *cr, const float *xr);
#if MAX_CHANNELS >= 2
/* Whether the frame may have one signal for both channels. The
 * filter bank then leaves their MDST behind the spectra. */
bool UsacLooksAtPair(const struct faacEncStruct *hEncoder);
/* Whether the spectra differ by more than level, so that telling takes the MDST. */
bool UsacNeedsPhase(const float *l, const float *r);
/* Ahead of TNS: puts that signal in the left channel where the pair allows it. */
void UsacMergePair(struct faacEncStruct *hEncoder, CoderInfo *coder);
#endif
/* Replaces AACstereo: M/S or prediction per band, in place. */
#if MAX_CHANNELS >= 2
void UsacStereo(struct faacEncStruct *hEncoder, CoderInfo *coder);
#else
static inline void UsacStereo(struct faacEncStruct *hEncoder, CoderInfo *coder) { (void)hEncoder; (void)coder; }
#endif
/* Quantizes and writes one frame; returns its bytes or -1. */
int UsacEncodePass(struct faacEncStruct *hEncoder, CoderInfo *coder, int channels, BitStream *bs);
/* The last write is the one that is sent. */
void UsacCommit(struct faacEncStruct *hEncoder);
#ifdef FAAC_STATS
void UsacStatsPrint(const struct faacEncStruct *hEncoder);
#endif

#if FAAC_PARAMETRIC
/* QMF band borders of the 28-band cue grid from band 8 up. */
extern const uint8_t usac_cue_edges[21];
/* Completes the cues of the frame before the analyzed one, unless that is silent. */
void UsacCuesAnalyze(struct SbrStereo *stereo, bool silent, UsacCues *before);
/* Writes the cues that belong to the frame's audio; returns their bits. */
int UsacWriteCues(UsacEncoder *u, const UsacCues *cues, BitStream *bs);
#endif

void UsacCopyBits(BitStream *bs, const uint8_t *src, int count);

/* An independent frame starts afresh; a decoder can join there. */
enum { USAC_INDEPENDENT_PERIOD = 32 };
static inline bool UsacIndependent(const UsacEncoder *u) { return u->frame % USAC_INDEPENDENT_PERIOD == 0; }
#endif

#endif /* USAC_H */
