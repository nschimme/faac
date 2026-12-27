/*
 * FAAD - Freeware Advanced Audio Decoder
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

/* USAC parametric stereo (MPS 212): cue parsing and reconstruction in the QMF domain. */
#ifndef USAC_MPS_H
#define USAC_MPS_H
#include "faad_internal.h"

#define USAC_MPS_BANDS 28
#define USAC_MPS_SETS  8
#define USAC_MPS_SLOTS 64

typedef struct {
    uint8_t bands;        /* B */
    uint8_t phase_bands;  /* explicit phase band count plus 1, 0 if not configured */
    uint8_t res_bands;    /* residual band count, 0 outside residual modes */
    uint8_t temp_shape;   /* temporal-shape type 0..3 */
    bool high_rate;
    bool phase;
} UsacMpsConfig;

typedef struct {
    uint8_t n_sets;
    uint8_t slot[USAC_MPS_SETS];                /* last slot each set applies to */
    int8_t cld[USAC_MPS_SETS][USAC_MPS_BANDS];  /* fine indices, 28-band grid */
    int8_t icc[USAC_MPS_SETS][USAC_MPS_BANDS];
    int8_t ipd[USAC_MPS_SETS][USAC_MPS_BANDS];
    bool has_ipd;
    bool phase_smooth;
    /* temporal shaping of this frame, for the configured temp_shape type */
    bool shape_on;                              /* types 1, 2: channel flags valid; type 3: transients */
    bool shape_ch[2];                           /* types 1 and 2: channel flagged */
    uint8_t env[2][USAC_MPS_SLOTS];             /* type 2: envelope value per slot */
    int8_t transient[USAC_MPS_SLOTS];           /* type 3: phase code 0..7, or -1 */
    bool coarse_phase[USAC_MPS_SETS];           /* phases of this set were sent coarsely quantized */
    uint8_t smooth_time[USAC_MPS_SETS];         /* matrix smoothing: over 64 << n slots .. */
    uint32_t smooth_bands[USAC_MPS_SETS];       /* .. in the bands whose bits are set */
} UsacMpsCues;

typedef struct UsacMpsState {
    int8_t hist[3][USAC_MPS_BANDS]; /* last set per kind, fine indices, coded bands */
    bool ref_zero[3];               /* the time reference is zero, not hist */
    bool coarse_phase;              /* that of the last set, */
    uint8_t smooth_time;            /* as are these */
    uint32_t smooth_bands;
} UsacMpsState;

/* Reads one frame of cues. Returns false on invalid data or overread; *out and
 * *st are then left as they were. Must be safe on arbitrary input. */
bool usac_mps_read_cues(BitReader *bs, const UsacMpsConfig *cfg, UsacMpsState *st,
                        int slots, bool frame_independent, UsacMpsCues *out);

typedef struct {
    uint8_t stereo_mode;    /* 1: no residual, 2 and 3: residual */
    uint8_t bands;          /* coded parameter bands B */
    uint8_t res_bands;      /* residual bands, in coded bands */
    uint8_t decorr;         /* decorrelator type 0..2 */
    uint8_t gain_code;      /* fixed downmix gain 0..7 */
    uint8_t temp_shape;     /* temporal shape type 0..3 */
    uint8_t env_quant;      /* envelope quantization mode 0..1 */
} UsacMpsSynthConfig;

/* Groups of four hybrid bands times ring length, for decorrelator type 1,
 * which needs the most: 2 * 21 + 12 * 18 + 4 * 8. */
#define USAC_MPS_HISTORY (290 * 8)

typedef struct {
    float band[9], total, mean;
} UsacMpsLevel;

/* Kept between slots and frames. All zero must be a valid fresh state. */
typedef struct {
    UsacMpsSynthConfig cfg;

    /* Cues of the frame. A packed cue is never 0, so 0 marks "none". */
    uint8_t n_sets;
    uint8_t set_end[USAC_MPS_SETS];
    bool coarse[USAC_MPS_SETS];
    uint8_t smooth_time[USAC_MPS_SETS];
    bool smooth;                      /* the phases */
    bool shape_ch[2];
    bool transients;
    uint16_t cue[USAC_MPS_SETS][USAC_MPS_BANDS];
    union {
        uint8_t env[2][USAC_MPS_SLOTS];
        int8_t transient[USAC_MPS_SLOTS];
    } shape;

    /* Matrix interpolation, one row of 28 bands per entry: m11 m12 m21 m22,
     * then in mode 1 the L and R phasors (re, im, re, im), in the residual
     * modes the imaginary parts of m11 and m21. */
    float coef[8 * USAC_MPS_BANDS];
    float step[8 * USAC_MPS_BANDS];
    float angle[2][USAC_MPS_BANDS];   /* thL, thR or imaginary parts at the last set */
    uint16_t last_cue[USAC_MPS_BANDS];
    float gain;                       /* fixed downmix gain */
    uint8_t slots;
    uint8_t next_set;
    uint8_t set_begin;                /* slot after the previous set */
    uint8_t slots_left;               /* until the next set starts */
    bool ramp;                        /* step is not neutral */
    bool phase;                       /* the matrix is complex */

    /* Decorrelator */
    uint8_t res28;                    /* residual bands in the 28-band grid */
    uint8_t live;                     /* hybrid bands whose history is valid */
    uint8_t ring[4];
    float energy_in[USAC_MPS_BANDS];
    float energy_out[USAC_MPS_BANDS];

    bool shape_started;
    uint8_t shape_slot;
    union {
        struct {
            float avg[4], ref[4];     /* direct sum (twice), decorrelated L, R */
            float sigma[2];
        } type1;
        UsacMpsLevel type2[3];        /* L, R, downmix */
    } track;

    /* Last, because types 0 and 2 leave the end of it untouched. */
    float history[USAC_MPS_HISTORY];
} UsacMpsSynth;

/* Bytes of a UsacMpsSynth that decorrelator type decorr uses. */
size_t usac_mps_synth_size(int decorr);

/* Call before the first slot of each frame. slots is 32 or 64. */
void usac_mps_synth_frame(UsacMpsSynth *st, const UsacMpsSynthConfig *cfg,
                          const UsacMpsCues *cues, int slots);

/* One slot n, 0..slots-1 in order.
 * low[q][0..12]: QMF bands 0..2 over the 13 slots n-6 .. n+6 (the host keeps
 *   the history, so there is no added delay and no copy in here);
 * dmx[q]: QMF bands 3..top-1 at slot n (entries 0..2 are ignored);
 * res_low, res: the same for the residual, NULL in mode 1;
 * top: number of QMF bands in use, 3..64. Bands from top up are output as 0.
 * left and right must not overlap the inputs. */
void usac_mps_synth_slot(UsacMpsSynth *st, int n,
                         const float (*const low[3])[2], const float (*dmx)[2],
                         const float (*const res_low[3])[2], const float (*res)[2],
                         int top, float (*left)[2], float (*right)[2]);
#endif
