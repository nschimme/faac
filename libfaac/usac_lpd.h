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
#ifndef USAC_LPD_H
#define USAC_LPD_H

#include <stdbool.h>
#include <stdint.h>
#include "bitstream.h"
#include "coder.h"
#include "usac_ac.h"

struct faacEncStruct;

enum { USAC_SPEECH_SLOPE = 256 }; /* what a normal frame overlaps speech by */

/* A frame's compression gain, behind two flags. */
enum { USAC_GAIN_BYTES = 2 };

/* What the access unit adds to a speech frame, at most. */
#if FAAC_ENCODER_UNIDRC
#define USAC_SPEECH_FRAME_BITS(h) ((h)->config.drcProfile != DRC_OFF ? 24 + 2 + 8 * USAC_GAIN_BYTES : 24)
#else
#define USAC_SPEECH_FRAME_BITS(h) 24
#endif

/* Above the pulse rate speech frames have transform blocks as well: pulses are too
 * few for all of a wider band. */
enum { USAC_SPEECH_MIN_RATE = 12800, USAC_SPEECH_PULSE_RATE = 16000, USAC_SPEECH_MAX_RATE = 24000 };

/* The longest pitch lag at the highest rate, and how far the filters behind it
 * reach; and what the next part overlaps of the decoder's output, with the
 * samples its filter reaches back. The first is a multiple of 16, as filters
 * write whole blocks. */
enum { USAC_SPEECH_PAST = 411 + 17 + 4, USAC_SPEECH_OUT = USAC_SPEECH_SLOPE / 2 + 17 };

/* Analysis window of the filters, and points the search for frequencies looks at. */
enum { USAC_SPEECH_WINDOW = 640, USAC_SPEECH_GRID = 256 };

enum { USAC_SPEECH_TURN = 1024 };

typedef struct {
    float window[USAC_SPEECH_WINDOW / 2], grid[USAC_SPEECH_GRID];
    float turn[USAC_SPEECH_TURN + 1];   /* a quarter turn of a cosine */
} UsacSpeechTables;

/* Encoder state after a speech frame. */
typedef struct {
    float exc[USAC_SPEECH_PAST];        /* excitation */
    float out[USAC_SPEECH_OUT];         /* end of the decoder's output */
    float pre[16];                      /* the same, pre-emphasized */
    float miss[16];                     /* source less pre[] */
    float weightedMiss;
    float set[16];                      /* frequencies at the end */
    float noise, source;                /* mean squares of the weighted error and source */
    /* of the last transform block */
    bool block;                         /* nothing came after it */
    bool context, flagged;              /* row is valid; this frame has told so */
    float tail[USAC_SPEECH_SLOPE / 2];  /* its end before the window */
    float step[USAC_SPEECH_SLOPE / 8 + 1]; /* of the low lines, and of others, when joined to pulses */
    UsacAcRow row;
} UsacSpeechState;

/* A way to code half a frame. */
enum { USAC_SPEECH_HALF_BYTES = 640 };
typedef struct {
    UsacSpeechState st;                 /* after it */
    float cost, err;                    /* to choose by; the weighted error's energy */
    int bits;
    uint8_t data[USAC_SPEECH_HALF_BYTES];
} UsacSpeechAttempt;

/* Speech frames carry a linear prediction filter and coded excitation. Whether
 * a frame becomes one is settled a frame early: its neighbor's window needs it. */
typedef struct UsacSpeech {
    bool talking;                       /* the last active frame became one */
    bool before, now, next;             /* kinds of the frames around */
    bool mixed;                         /* transform blocks next to pulses */
    int shift;                          /* what the rate adds to the shortest lag */
    float loudest, quietest, level;     /* of the source, in dB */
    float swing;                        /* smoothed change of level between frames */
    float sent, lost;                   /* smoothed energies of source and error */
    UsacSpeechState state;              /* after the last frame decided on */
    bool plain;                         /* nothing corrects this frame after a transform block */
    bool independent;                   /* the next frame has to be */
    int bits, nextBits, aliasBits;
    int slot;                           /* of data[]: this frame's; the other one is the next frame's */
    uint8_t data[2][768];               /* a speech frame, less its first flag */
    uint8_t alias[64];                  /* correction for a normal frame after speech */
#ifndef FAAC_CONST_TABLES
    UsacSpeechTables tables;
#endif
    float smooth[17];
    float margin;                       /* expected cost of pulses less that of a block */
    float excess;                       /* bits that lines take above the estimate, as a share */
    UsacSpeechAttempt *attempt;         /* four if mixed, else one */
    float *work;                        /* the encoder's shared buffer */
} UsacSpeech;

void UsacSpeechInit(UsacSpeech *sp);

/* Decides on the next frame; adapts the current frame's block type. */
void UsacSpeechPlan(struct faacEncStruct *hEncoder, CoderInfo *ci);

/* First-stage filters: steps between frequencies, in Hz times USAC_LPD_STEP. */
#define USAC_LPD_STEP 4.8f
extern const uint8_t usac_lpd_steps[16][256];

#endif /* USAC_LPD_H */
