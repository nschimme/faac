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

/* USAC decoding as the host sees it. */
#ifndef USAC_H
#define USAC_H
#include "usac_core.h"
#include "usac_lpd.h"
#include "usac_mps.h"
#include "usac_drc.h"

/* SBR and stereo state of an element. */
typedef struct UsacSbr UsacSbr;

typedef struct UsacDecoder {
    UsacConfig cfg;
    bool started;       /* the state is good for a frame that depends on it */
    uint32_t seed[MAX_CHANNELS]; /* noise generators */
    const float *kbd;   /* window slopes, 768-line cores only */
    UsacLpdState *lpd[MAX_CHANNELS]; /* from a channel's first speech frame on */
#ifndef FAAD_DISABLE_SBR
    UsacSbr *sbr[MAX_CHANNELS];      /* by an element's first channel, when the output rate is higher */
#endif
#ifndef FAAD_DISABLE_UNIDRC
    UsacDrc *drc;                    /* NULL without DRC and loudness data */
#endif
    UsacCoreState elem[];   /* of the elements that are not extensions */
} UsacDecoder;

#ifndef FAAD_DISABLE_SBR
faad_status usac_sbr_open(struct faad_decoder *dec, const UsacConfig *cfg, const UsacElement *el, UsacSbr **out);
void usac_sbr_close(struct faad_decoder *dec, UsacSbr *s);
void usac_sbr_flush(UsacSbr *s);
/* Floats of working memory behind the output channels in dec->pcm. */
size_t usac_sbr_work(const UsacConfig *cfg);
/* Reads what follows an element's core data. */
faad_status usac_sbr_read(BitReader *bs, const UsacConfig *cfg, const UsacElement *el, UsacSbr *s, bool independent);
/* Prepares for a frame without data; silent once the core has faded out. */
void usac_sbr_conceal(const UsacElement *el, UsacSbr *s, bool silent);
/* Turns the core frames in dec->pcm, FRAME_LEN_LONG apart, into output frames that adjoin. */
void usac_sbr_synthesize(struct faad_decoder *dec);
#endif

/* Sets the decoder up from a USAC configuration at bs. */
faad_status usac_open(struct faad_decoder *dec, BitReader *bs);
void usac_close(struct faad_decoder *dec);
void usac_flush(struct faad_decoder *dec);

/* What frame_flags tell about the stream. */
uint32_t usac_flags(const struct faad_decoder *dec);
uint32_t usac_longest_frame(const struct faad_decoder *dec);

/* Decodes an access unit into dec->pcm. lost tells that it is concealed. On an
 * error status there is no output. */
faad_status usac_decode(struct faad_decoder *dec, BitReader *bs, bool *lost);
#endif
