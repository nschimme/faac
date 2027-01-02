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
#include "usac_lpd_dsp.h"

struct faacEncStruct;
struct UsacSpeech;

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

/* Analysis window of the filters. */
enum { USAC_SPEECH_WINDOW = 640 };

enum { USAC_SPEECH_TURN = 1024 };
_Static_assert((int)TURN == (int)USAC_SPEECH_TURN, "the speech turn is the cosine table's");

/* Subframes per quarter, quarters per frame, and a quarter's samples. */
enum { SUBFRAMES = 4, QUARTERS = 4, QUARTER = SUB * SUBFRAMES };

typedef struct {
    float window[USAC_SPEECH_WINDOW / 2];
    float turn[USAC_SPEECH_TURN + 1];   /* a quarter turn of a cosine */
} UsacSpeechTables;

typedef struct {
    float cosine[ORDER];
    float a[ORDER + 1];
} Shape;

enum { SUBS = QUARTERS * SUBFRAMES };

/* What all parts of a frame are coded from. */
typedef struct {
    struct UsacSpeech *sp;
    const float *x;                     /* the source */
    Shape shape[QUARTERS + 1];
    float gain[QUARTERS + 1][SHAPES];   /* of the decoder's weighting */
    /* how the source sounds: its spectra, the filters that weight errors and what they leave of it */
    float loudness[2 * QUARTERS][BANDS], weight[SUBS][ORDER + 1], energy[SUBS];
    int left;                           /* half length of the frame's first slope */
    int mode;                           /* of the pulses */
    bool start;
} Frame;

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
enum { USAC_SPEECH_HALF_BYTES = 336 };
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
    bool wide;                          /* speech frames are taken by default at this rate */
    float zc1, zc2;                     /* means of zero crossings and their squares */
    float lv1, lv2;                     /* means of levels and their squares */
    float sn1, sn2;                     /* means of trial snrs and their squares */
    float mscore;                       /* smoothed share of frames that look like music */
    bool musical;                       /* the last seconds read as music */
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
    float *work;                        /* the encoder's shared buffer, enlarged by the speech gate */
    float *idle;                        /* freqBuff */
} UsacSpeech;

/* The speech chain's buffers, in floats. What holds pointers starts at an even
 * index, 8-aligned. In the shared work buffer, which the speech gate enlarges: */
enum {
    S_PULSE = (SUB + 1) * (SUB + 2) / 2 + 1, /* the search for pulses, behind its pair matrix */
    S_PULSE_LEN = sizeof(SpeechPulseSearch) / sizeof(float),
    S_ROOM = S_PULSE + S_PULSE_LEN,     /* the end of the output an attempt works on */
    SPEECH_SHARED_LEN = S_ROOM + USAC_SPEECH_OUT + QUARTER,
    /* only where blocks mix with pulses */
    S_DATA = SPEECH_SHARED_LEN + QUARTER + 1, /* the first half's bits */
    S_FRAME = S_DATA + USAC_SPEECH_HALF_BYTES / 4,
    SPEECH_MIXED_SHARED_LEN = S_FRAME + (int)((sizeof(Frame) + sizeof(float) - 1) / sizeof(float))
};
/* In freqBuff, which is idle between the input and the spectrum: */
enum {
    Q_QUARTER = 0,                      /* a quarter's buffers, or those of a block's joins and lines */
    Q_QUARTER_LEN = 7 * STRETCH,
    Q_SUB = Q_QUARTER + Q_QUARTER_LEN,  /* more of a quarter's, or a join and a block's bits */
    Q_SUB_LEN = FRAME_LEN + DATASIZE - Q_SUB
};

void UsacSpeechInit(UsacSpeech *sp);

/* Decides on the next frame; adapts the current frame's block type. */
void UsacSpeechPlan(struct faacEncStruct *hEncoder, CoderInfo *ci);

/* First-stage filters: steps between frequencies, in Hz times USAC_LPD_STEP. */
#define USAC_LPD_STEP 4.8f
extern const uint8_t usac_lpd_steps[16][256];

#endif /* USAC_LPD_H */
