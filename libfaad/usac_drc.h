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

/* MPEG-D dynamic range control (ISO/IEC 23003-4) of USAC streams: loudness
 * normalization and the gain curves of the sets that fit the listener's settings. */
#ifndef USAC_DRC_H
#define USAC_DRC_H
#include "usac_core.h"

#ifndef FAAD_DISABLE_UNIDRC
/* How much later the gains start than the samples of an SBR decoder's output. */
#define DRC_SBR_DELAY 257
#define DRC_MAX_CHANNELS 8
#define DRC_MAX_SEQUENCES 12
#define DRC_MAX_SETS 12
#define DRC_MAX_GROUPS 8        /* of channels with the same gain, per set */
#define DRC_MAX_NODES 128       /* per sequence and frame */
#define DRC_MAX_ACTIVE 3        /* sets in use: fade or ducking, a set another one needs, that one */

typedef struct {
    int16_t gain;               /* DRC_GAIN_UNIT */
    int16_t time;               /* the sample that has this gain, relative to the payload's frame */
    uint8_t slope;              /* index into the table of slopes */
} DrcNode;
#define DRC_GAIN_UNIT 0.00390625f /* dB */

typedef struct {
    uint16_t step;              /* time unit in samples */
    uint8_t profile;
    bool known, linear, full_frame, aligned;
} DrcSequence;

enum { DRC_CURVE_NONE, DRC_CURVE_SIGMOID, DRC_CURVE_NODES };

/* One side of a compressor characteristic: gain over the distance of the level from
 * -31 dB, where it is 0. The sigmoid has a slope and a limit it approaches. */
typedef struct {
    uint8_t kind;
    union {
        struct {
            uint8_t limit;      /* dB */
            uint8_t ratio;      /* 0.05 */
            uint8_t exponent;   /* 0 stands for infinity */
            int8_t sign;
        } sigmoid;
        struct {
            uint8_t n, step[4]; /* dB */
            int8_t gain[4];     /* 0.5 dB */
        } nodes;
    } u;
} DrcCurve;

/* Channels that get the same gain from a set; index 1 is for gains below 0 dB. */
typedef struct {
    uint8_t queue, channels;    /* channels is a bit mask */
    bool linear, ceiling;       /* ceiling: never above 1 */
    uint16_t step;
    float scale[2], offset;     /* on the gain in dB, and on the linear one */
    DrcCurve from[2], to[2];    /* both present when the characteristic is replaced */
} DrcGroup;

typedef struct {
    uint16_t n, kept, room;     /* kept: nodes from before the current payload */
    DrcNode *node;
} DrcQueue;

/* What is left of a configuration once the sets are chosen, and the gains to come. */
typedef struct UsacDrc {
    size_t size;
    uint16_t frame, delay;      /* samples */
    uint8_t n_sequences, n_queues, n_groups;
    bool present, applied, limit; /* in this frame: data, a changed level, maybe above full scale */
    bool loudness_known;
    float loudness;             /* LUFS, of the program without compression */
    float norm, norm_before;
    DrcSequence seq[DRC_MAX_SEQUENCES];
    uint8_t queue_of[DRC_MAX_SEQUENCES]; /* DRC_UNUSED or an index into queue */
    DrcQueue queue[DRC_MAX_SEQUENCES];
#ifdef FAAD_STATS
    uint8_t n_sets, n_chosen, chosen[DRC_MAX_ACTIVE]; /* instruction sets usable and in use */
#endif
    DrcGroup group[]; /* the nodes are behind them */
} UsacDrc;
#define DRC_UNUSED 0xff

/* Reads what cfg refers to in the configuration that ends at end. *out stays NULL
 * when there is neither DRC nor loudness data. norm_before is the normalization gain
 * in force, 0 for a new stream. */
faad_status usac_drc_open(struct faad_decoder *dec, const UsacConfig *cfg, const BitReader *end,
                          float norm_before, UsacDrc **out);
void usac_drc_close(struct faad_decoder *dec, UsacDrc *d);
void usac_drc_flush(UsacDrc *d);
/* Advances by a frame with the payload of so many bits, 0 when it has none. */
void usac_drc_frame(UsacDrc *d, const BitReader *payload, uint32_t bits);
/* Applies the gains to the frame in dec->pcm. */
void usac_drc_apply(struct faad_decoder *dec);
#endif
#endif
