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

#ifndef FAAC_PS_H
#define FAAC_PS_H

#include <stdbool.h>
#include <stdint.h>
#include "faac_internal.h"

#define PS_BANDS 20
#define PS_PHASE_BANDS 11
/* Stereo bands of the shared analysis: 20 for HE-AAC v2, 28 for USAC. */
#define PS_ANALYSIS_BANDS 28
#define PS_LOW_BANDS 10
#define PS_LOW_PHASE_BANDS 5
#define PS_LOW_RATE_MAX_BITRATE 16000 /* total bits/s, explicit bitrate only */

struct SBRInfo;
struct SbrStereo;
struct SbrFrameData;
struct BitStream;

/* Preserve the preceding envelope for temporal deltas during rate-control retries. */
typedef struct PsRef {
    int8_t iid[PS_BANDS], icc[PS_BANDS], ipd[PS_PHASE_BANDS], opd[PS_PHASE_BANDS];
    /* The header-carried state the decoder holds after this frame, plus the validity bit. */
    uint8_t valid, band_mode, icc_on, ext_on;
} PsRef;
typedef struct PsHybrid {
    float history[2][3][6][2], coef[4][7][2];
    int initialized;
} PsHybrid;

void PsHybridAnalyze(PsHybrid *, float[2][3][44][2], float[2][4][PS_ANALYSIS_BANDS],
                     float[4][PS_ANALYSIS_BANDS], float[4][PS_ANALYSIS_BANDS], int);

typedef struct PsCarrier {
    float history[2][256], overlap[256], window[512], invWindowPower[256];
    float work[1024], spectrum[1024]; /* scratch, too large for small task stacks */
    int initialized;
    /* how much of the frame is mixed in time instead: see PsMeasureCarrier */
    bool mixing;
    float blend, gain, weight;
    double smoothL, smoothR, smoothCross;
} PsCarrier;

/* Mixes undelayed channels into the carrier, which may take the place of the left. The
 * length is a multiple of 512; both channels are overwritten. */
/* The last argument is SHARED_WORK_LEN of scratch. */
void PsSpectralDownmix(PsCarrier *, float *, float *, float *, int, float *);
void PsDownmix(float *, const float *, int);

#if FAAC_ENCODER_PS
/* One frame's coded parameters. */
typedef struct PsFrame {
    int8_t iid[PS_BANDS];
    int8_t icc[PS_BANDS];
    uint8_t enable_icc;
    int8_t ipd[PS_PHASE_BANDS], opd[PS_PHASE_BANDS];
    uint8_t enable_phase;
    uint8_t ps_num_env;
    uint8_t ps_band_mode;
    /* Predecessor PsAnalyze costed against; PsCountFrame checks the writer agrees. */
    uint8_t ps_pred_used, ps_pred_state;
    /* Decoder-held PS header state (IID grid, ICC data, extension) is restated only when
     * it changes or at a random-access point; ps_send_header says this frame does so.
     * enable_icc and ps_ext are that held state, not whether the frame has anything to say. */
    uint8_t ps_send_header, ps_ext;
    /* Second envelope; the first lives in the arrays above. */
    struct {
        int8_t iid[PS_BANDS], icc[PS_BANDS];
        int8_t ipd[PS_PHASE_BANDS], opd[PS_PHASE_BANDS];
    } ps_env2;
} PsFrame;

/* Pass the preceding envelope for temporal deltas, or NULL when band modes differ. */
int PsWrite(const PsFrame *, struct BitStream *, const PsRef *);
#endif

/* SBR integration hooks. Disabled builds inline these away and omit PS storage.
 * Carrier and extension hooks require the caller to check PsIsActive first. */
#if FAAC_PARAMETRIC
/* Allocates the stereo state if the stream needs it; false without memory. */
bool PsConfigure(struct SBRInfo *, bool, unsigned long, int);
/* Chooses the mix of a frame from its channels, PS_CARRIER_DELAY samples late. */
void PsMeasureCarrier(struct SbrStereo *, float *[]);
#else
static inline bool PsConfigure(struct SBRInfo *sbr, bool active, unsigned long bitrate, int rateLimited)
{
    (void)sbr; (void)active; (void)bitrate; (void)rateLimited;
    return true;
}
#endif
#if FAAC_ENCODER_PS
void PsAnalyze(struct SbrStereo *, PsFrame *);
void PsNoteSilence(struct SbrStereo *, PsFrame *);
void PsWriteExtension(struct SBRInfo *, const struct SbrFrameData *, struct BitStream *);
#else
static inline void PsWriteExtension(struct SBRInfo *sbr, const struct SbrFrameData *fd, struct BitStream *bs)
{
    (void)sbr; (void)fd; (void)bs;
}
#endif

#if FAAC_ENCODER_PS && defined(FAAC_STATS)
void PsCountFrame(const struct SBRInfo *, const struct SbrFrameData *, int);
void PsStatsPrint(void);
#else
static inline void PsCountFrame(const struct SBRInfo *sbr, const struct SbrFrameData *fd, int id_aac)
{
    (void)sbr; (void)fd; (void)id_aac;
}
static inline void PsStatsPrint(void) {}
#endif

#endif /* FAAC_PS_H */
