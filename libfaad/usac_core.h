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

/* USAC configuration and frequency-domain core decoding. */
#ifndef USAC_CORE_H
#define USAC_CORE_H
#include "faad_internal.h"
#include "usac_ac.h"
#include "usac_lpd.h"

#define USAC_MAX_ELEMENTS 16
#define USAC_EXT_PRE_ROLL 3
#define USAC_EXT_DRC 4

typedef enum { USAC_ELEM_SINGLE, USAC_ELEM_PAIR, USAC_ELEM_LFE, USAC_ELEM_EXT } UsacElemType;

typedef struct {
    uint8_t type;           /* UsacElemType */
    bool noise_fill;
    uint8_t stereo_mode;    /* 0..3 */
    /* SBR configuration */
    bool sbr_harmonic, sbr_inter_tes, sbr_pvc;
    uint8_t sbr_start, sbr_stop, sbr_scale, sbr_alter, sbr_noise;
    uint8_t sbr_lim_bands, sbr_lim_gains, sbr_interpol, sbr_smooth;
    /* parametric stereo configuration */
    uint8_t mps_bands, mps_gain, mps_temp_shape, mps_decorr;
    uint8_t mps_phase_bands, mps_res_bands;     /* phase bands plus 1, 0 for the default */
    bool mps_high_rate, mps_phase, mps_pseudo_lr, mps_env_quant;
    /* extension */
    uint32_t ext_type;
    uint32_t ext_default_len;
    bool ext_fragmented;
} UsacElement;

typedef struct {
    uint32_t output_rate, core_rate;
    uint16_t core_lines;    /* 768 or 1024 */
    uint16_t output_lines;  /* 768, 1024, 2048 or 4096 */
    uint8_t layout;         /* channel configuration, 0 = explicit positions */
    uint8_t channels;       /* output channels */
    uint8_t n_elements;
    uint8_t rate_index;     /* AAC rate index 0..11 of the band tables */
    UsacElement elem[USAC_MAX_ELEMENTS];
#ifndef FAAD_DISABLE_UNIDRC
    /* The payloads of the DRC element and of the loudness extension: how many bits before
     * the end of the configuration they start, and their size. The check value tells
     * configurations apart that differ in them. */
    uint32_t drc_offset, drc_bits, loudness_offset, loudness_bits, metadata_check;
#endif
} UsacConfig;

typedef enum { USAC_OK = 0, USAC_ERR_DATA = -1, USAC_ERR_UNSUPPORTED = -2 } UsacStatus;

bool usac_flag(BitReader *bs);

/* An escaped value: n1 bits, all ones adding n2 more, and those n3 more. */
uint32_t usac_escaped(BitReader *bs, uint32_t n1, uint32_t n2, uint32_t n3);

/* Parses one stream configuration. More than USAC_MAX_ELEMENTS elements is
 * USAC_ERR_UNSUPPORTED. */
UsacStatus usac_config_parse(BitReader *bs, UsacConfig *cfg);

/* Reads the head of a frame's extension element and returns how many payload bits
 * follow; whole tells a complete payload from a fragment. */
uint32_t usac_extension_bits(BitReader *bs, const UsacElement *el, bool *whole);

typedef struct {
    uint8_t sequence;       /* as in AAC, or STOP_START_SEQUENCE */
    uint8_t shape;
    bool linear_prediction; /* spec holds a UsacLpdFrame instead of a spectrum */
    bool aliasing_data;
} UsacWindow;

/* Per element, kept between frames. All zero is the state of a new stream. */
typedef struct {
    UsacAcRow row[2];
    UsacWindow prev[2];
    uint16_t prev_lines;    /* window length of a usable previous pair of spectra, or 0 */
    int16_t pred[52];       /* last group's prediction values: real, imaginary, ... */
} UsacCoreState;

/* The spectrum's quantized lines are dead by the time stereo needs the rest. */
typedef struct {
    union {
        int q[1024];
        float mix[1024];
    } u;
    float est[1024];
} UsacCoreScratch;
_Static_assert(sizeof(UsacCoreScratch) <= sizeof(FrameScratch), "core scratch must fit the frame's");
_Static_assert(sizeof(UsacLpdFrame) <= sizeof(float[FRAME_LEN_LONG]), "a parsed speech frame takes a spectrum's place");

/* Decodes one single, pair or LFE element (not extensions) of a frame into
 * spec[ch][0..core_lines-1], short windows one after the other, ready for the
 * inverse transform. st->prev receives the windows. prev_spec is spec as the
 * previous frame left it; seed[ch] is the noise generator; lpd[ch] is NULL or takes aliasing correction data.
 * On an error the state may be changed but stays valid for later calls. */
UsacStatus usac_core_element(BitReader *bs, const UsacConfig *cfg, const UsacElement *el,
                             UsacCoreState *st, bool independent, uint32_t *seed,
                             float (*spec)[FRAME_LEN_LONG], float (*prev_spec)[FRAME_LEN_LONG],
                             UsacCoreScratch *tmp, UsacLpdState *const *lpd);
#endif
