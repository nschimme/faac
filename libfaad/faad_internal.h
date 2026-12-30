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

#include "faad_symbols.h"

#ifndef FAAD_INTERNAL_H
#define FAAD_INTERNAL_H

#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "build_defaults.h"
#include <math.h>
#include "bits.h"
#include <float.h>
#include "faac_endian.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Memory management macros (overridable, e.g. for embedded PSRAM) */
#ifndef AllocMemory
#define AllocMemory(size) malloc(size)
#endif
#ifndef FreeMemory
#define FreeMemory(block) free(block)
#endif

#include "faad3.h"
#include "asc_codec.h"
_Static_assert(sizeof(bool) == 1, "public ABI requires one-byte flags");
_Static_assert(sizeof(float) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24,
               "PCM requires IEEE binary32 floats");
#include "faad_stats.h"
#include "sbr_tables.h"
typedef struct {
    uint32_t code : 24;
    uint32_t len : 8;
} SBRHuffEntry;

extern const float sbr_noise_table[512][2];

/* Parametric stereo codebooks (ISO/IEC 14496-3 §8.6). */
#define PS_HUFF_IID_DF_FINE_OFFSET 30
#define PS_HUFF_IID_DF_FINE_NSYMS  61
extern const SBRHuffEntry ps_huff_iid_df_fine[PS_HUFF_IID_DF_FINE_NSYMS];
#define PS_HUFF_IID_DT_FINE_OFFSET 30
#define PS_HUFF_IID_DT_FINE_NSYMS  61
extern const SBRHuffEntry ps_huff_iid_dt_fine[PS_HUFF_IID_DT_FINE_NSYMS];
#define PS_HUFF_IID_DF_OFFSET 14
#define PS_HUFF_IID_DF_NSYMS  29
extern const SBRHuffEntry ps_huff_iid_df[PS_HUFF_IID_DF_NSYMS];
#define PS_HUFF_IID_DT_OFFSET 14
#define PS_HUFF_IID_DT_NSYMS  29
extern const SBRHuffEntry ps_huff_iid_dt[PS_HUFF_IID_DT_NSYMS];
#define PS_HUFF_ICC_DF_OFFSET 7
#define PS_HUFF_ICC_DF_NSYMS  15
extern const SBRHuffEntry ps_huff_icc_df[PS_HUFF_ICC_DF_NSYMS];
#define PS_HUFF_ICC_DT_OFFSET 7
#define PS_HUFF_ICC_DT_NSYMS  15
extern const SBRHuffEntry ps_huff_icc_dt[PS_HUFF_ICC_DT_NSYMS];
#define PS_HUFF_IPD_DF_OFFSET 0
#define PS_HUFF_IPD_DF_NSYMS  8
extern const SBRHuffEntry ps_huff_ipd_df[PS_HUFF_IPD_DF_NSYMS];
#define PS_HUFF_IPD_DT_OFFSET 0
#define PS_HUFF_IPD_DT_NSYMS  8
extern const SBRHuffEntry ps_huff_ipd_dt[PS_HUFF_IPD_DT_NSYMS];
#define PS_HUFF_OPD_DF_OFFSET 0
#define PS_HUFF_OPD_DF_NSYMS  8
extern const SBRHuffEntry ps_huff_opd_df[PS_HUFF_OPD_DF_NSYMS];
#define PS_HUFF_OPD_DT_OFFSET 0
#define PS_HUFF_OPD_DT_NSYMS  8
extern const SBRHuffEntry ps_huff_opd_dt[PS_HUFF_OPD_DT_NSYMS];

/* The most channels a layout names. A build for fewer still plays such a stream
 * if it is mixed down to what the build holds, see fold_channels(). */
#define STREAM_CHANNELS 8
#ifdef FAAD_DISABLE_DOWNMIX
#define FAAD_FOLDS 0
#define DOWNMIX_MODE(dec) ((void)(dec), FAAD_DOWNMIX_NONE)
#else
#define FAAD_FOLDS (MAX_CHANNELS < STREAM_CHANNELS)
#define DOWNMIX_MODE(dec) ((dec)->config.downmix_mode)
#endif
/* Mono and stereo have one speaker order, so only surround needs a layout. */
#define FAAD_LAYOUTS (MAX_CHANNELS >= 3 || FAAD_FOLDS)

/* Channel capacity: the build's -Dmax-channels (config.h) when present. Every
 * per-channel buffer, including the SBR and PS state, scales with it. */
#if (MAX_CHANNELS < 2 || defined(FAAD_DISABLE_SBR)) && !defined(FAAD_DISABLE_PS)
#define FAAD_DISABLE_PS /* parametric stereo needs SBR's QMF domain and two output channels */
#endif
#if defined(FAAD_DISABLE_USAC) && !defined(FAAD_DISABLE_UNIDRC)
#define FAAD_DISABLE_UNIDRC /* only USAC streams carry it */
#endif
#define FRAME_LEN_LONG 1024
#ifdef FAAD_DISABLE_SBR
#define FRAME_SAMPLES_MAX 1024 /* no SBR doubling of the output rate */
#else
#define FRAME_SAMPLES_MAX 2048
#endif
#define FRAME_LEN_SHORT 128
#define NUM_WINDOWS 8

/* Index into the SFB tables for a sample rate (asc.c). */
int get_sr_index(uint32_t sample_rate);

#define ID_SCE 0x0
#define ID_CPE 0x1
#define ID_CCE 0x2
#define ID_LFE 0x3
#define ID_DSE 0x4
#define ID_PCE 0x5
#define ID_FIL 0x6
#define ID_END 0x7

#define ONLY_LONG_SEQUENCE 0
#define LONG_START_SEQUENCE 1
#define EIGHT_SHORT_SEQUENCE 2
#define LONG_STOP_SEQUENCE 3
#define STOP_START_SEQUENCE 4 /* USAC only: short slopes on both sides */

#define SINE_WINDOW 0
#define KBD_WINDOW  1

#define SBR_EXTENSION_DATA 13
#define SBR_EXTENSION_DATA_CRC 14
#define PS_EXTENSION_DATA 2

#define SBR_PS_BANDS 20
#define SBR_PS_IID_LEVELS 15
#define SBR_PS_ICC_LEVELS 8

typedef struct {
    const uint8_t *buffer;
    uint32_t len;
    uint32_t byte_pos;
    uint32_t bit_pos;    /* 0..7 within the byte, MSB first */
    bool overread;
} BitReader;

void bits_init(BitReader *bs, const uint8_t *buffer, uint32_t len);

uint32_t bits_get(BitReader *bs, uint32_t nbits);
uint32_t bits_show(BitReader *bs, uint32_t nbits);

static inline uint32_t bits_get_1(BitReader *bs)
{
    if (bs->byte_pos < bs->len) {
        uint32_t bit = (bs->buffer[bs->byte_pos] >> (7 - bs->bit_pos)) & 1U;
        uint32_t next_bit = bs->bit_pos + 1;
        bs->byte_pos += next_bit >> 3;
        bs->bit_pos = next_bit & 7;
        return bit;
    }
    bs->overread = true;
    return 0;
}

static inline uint32_t bits_get_fast(BitReader *bs, uint32_t nbits)
{
    if (nbits <= 24 && bs->byte_pos + 4 <= bs->len) {
        const uint8_t *ptr = bs->buffer + bs->byte_pos;
        uint32_t word = read_u32_be(ptr);
        uint32_t val = (word >> (32 - bs->bit_pos - nbits)) & ((1U << nbits) - 1U);
        uint32_t total_bits = bs->bit_pos + nbits;
        bs->byte_pos += total_bits >> 3;
        bs->bit_pos = total_bits & 7;
        return val;
    }
    return bits_get(bs, nbits);
}

static inline uint32_t bits_show_fast(BitReader *bs, uint32_t nbits)
{
    if (nbits > 0 && nbits <= 24 && bs->byte_pos + 4 <= bs->len) {
        const uint8_t *ptr = bs->buffer + bs->byte_pos;
        uint32_t word = read_u32_be(ptr);
        return (word << bs->bit_pos) >> (32 - nbits);
    }
    return bits_show(bs, nbits);
}
void bits_skip(BitReader *bs, uint32_t nbits);
void bits_byte_align(BitReader *bs);
uint32_t bits_get_consumed(BitReader *bs);

typedef struct {
    enum faad_object_type object_type;
    uint32_t sample_rate;
    uint32_t num_channels;
    AscPce pce;
    bool is_sbr;
    bool is_ps;
    bool sbr_downsampled; /* output at the core rate all the same */
    bool frame_length_flag; /* false = 1024, true = 960 */
} AudioSpecificConfig;

faad_status asc_decode(BitReader *bs, AudioSpecificConfig *asc);
faad_status adts_decode_header(BitReader *bs, AudioSpecificConfig *asc, uint32_t *frame_length);

#define MAX_SFB       52 /* long blocks reach 51 bands, short ones 8 x 15 */
#define TNS_MAX_ORDER 12 /* AAC-LC: 12 for long blocks, 7 for short */
#define TNS_ORDER_LIMIT 15 /* what tns_filter() takes: USAC goes this far */

typedef struct {
    uint16_t frame_len_long; /* 1024 or 960 */
    uint8_t window_sequence;
    uint8_t window_shape;
    uint8_t max_sfb;
    uint8_t num_window_groups;
    uint8_t window_group_length[NUM_WINDOWS];
    uint8_t num_windows;
    uint16_t sfb_offsets[68];
    uint8_t num_sfbs;
    int8_t sample_rate_index; /* core rate index, for TNS_MAX_BANDS */
    /* per window group and scalefactor band: the codebook (0 zero, 13 noise,
     * 14/15 intensity) and the scalefactor, noise energy or intensity position */
    uint8_t sfb_cb[8][MAX_SFB];
    int16_t scalefactors[8][MAX_SFB];
    uint8_t global_gain;

    /* Pulse data: up to four spectral lines of a long window whose
     * quantized magnitude is raised by pulse_amp */
    bool pulse_data_present;
    uint8_t pulse_count;
    uint8_t pulse_amp[4];
    uint16_t pulse_pos[4];

    bool tns_data_present;
    uint8_t tns_n_filt[8];
    uint8_t tns_length[8][4];
    uint8_t tns_order[8][4];
    uint8_t tns_direction[8][4];
    uint8_t tns_coef_res[8];
    int8_t  tns_coef[8][4][TNS_MAX_ORDER];

    bool gain_control_present;
} ICSInfo;

typedef enum {
    MS_MASK_NONE = 0,
    MS_MASK_EXPLICIT = 1,
    MS_MASK_ALL = 2,
    MS_MASK_RESERVED = 3
} MSMaskMode;

typedef struct {
    bool common_window;
    MSMaskMode ms_mask_present;
    uint8_t ms_used[8][MAX_SFB];
    ICSInfo ics[2];
} CPEInfo;


/* Parametric stereo (ISO/IEC 14496-3 §8.6) */
#define PS_MAX_ENV      5   /* four coded envelopes plus the implicit trailing one */
#define PS_NR_PAR       34
#define PS_NR_BANDS     91  /* hybrid sub-bands in the 34-parameter layout */
/* Without DAB+ support the frame length is a constant, so the 1024-sample
 * paths fold at compile time instead of branching on the stream. */
#ifdef FAAD_DISABLE_DAB
#define FRAME_IS_960(dec) 0
#define ICS_IS_960(ics) 0
#else
#define FRAME_IS_960(dec) ((dec)->asc.frame_length_flag)
#define ICS_IS_960(ics) ((ics)->frame_len_long == 960)
#endif
#define PS_QMF_SLOTS    32
#define PS_IN_SLOTS     38  /* QMF slots handed to the hybrid bank: 32 plus 6 of look-ahead */
#define PS_MAX_DELAY    14
#define PS_NR_ALLPASS   50  /* all-pass bands in the 34-parameter layout (30 in the 20) */
#define PS_AP_STATE     12  /* link delays 3 + 4 + 5 */

typedef struct {
    bool    start;          /* a header has been seen */
    bool    enable_iid, enable_icc, enable_ext, enable_ipdopd;
    bool    iid_quant;      /* fine (31-step) IID quantization */
    uint8_t icc_mode;
    uint8_t nr_iid_par, nr_icc_par, nr_ipdopd_par;
    uint8_t frame_class, num_env, num_env_old;
    int8_t  border[PS_MAX_ENV + 1];
    int8_t  iid_par[PS_MAX_ENV][PS_NR_PAR];
    int8_t  icc_par[PS_MAX_ENV][PS_NR_PAR];
    int8_t  ipd_par[PS_MAX_ENV][PS_NR_PAR];
    int8_t  opd_par[PS_MAX_ENV][PS_NR_PAR];
    bool    is34, is34_old;
    uint8_t phase_mix;      /* 2: the frame has phase, 1: it fades out the last one, 0: none */

    float   in_buf[5][PS_IN_SLOTS + 6][2];                  /* hybrid analysis history */
    /* Decorrelator history, only what a frame leaves for the next: the
     * two-slot input delay and the 3+4+5 link states of each all-pass
     * band, the 14-slot line of each delay band (indexed from the first
     * delay band). */
    float   dc_in[PS_NR_ALLPASS][2][2];
    float   dc_ap[PS_NR_ALLPASS][PS_AP_STATE][2];
    float   dc_delay[PS_NR_BANDS - 30][PS_MAX_DELAY][2];
    uint8_t ap_pos[3];        /* ring positions of the three link states */
    uint8_t dl_pos;           /* ring position of the delay lines */
    float   peak_decay_nrg[PS_NR_PAR], power_smooth[PS_NR_PAR], peak_decay_diff_smooth[PS_NR_PAR];
    float   H[4][2][PS_MAX_ENV + 1][PS_NR_PAR];             /* mixing matrix per envelope border */
    int8_t  ipd_hist[17], opd_hist[17];                     /* two previous indices, packed */
} PSState;

/* Canonical SBR books need only symbol order and length boundaries; PS
 * books retain explicit codewords because some are not canonical. */
enum {
    HB_T_ENV_15, HB_F_ENV_15, HB_T_ENV_BAL_15, HB_F_ENV_BAL_15,
    HB_T_ENV_30, HB_F_ENV_30, HB_T_ENV_BAL_30, HB_F_ENV_BAL_30,
    HB_T_NOISE_30, HB_T_NOISE_BAL_30,
#ifndef FAAD_DISABLE_PS
    HB_PS_IID_DF_FINE, HB_PS_IID_DT_FINE, HB_PS_IID_DF, HB_PS_IID_DT,
    HB_PS_ICC_DF, HB_PS_ICC_DT, HB_PS_IPD_DF, HB_PS_IPD_DT, HB_PS_OPD_DF, HB_PS_OPD_DT,
#endif
    HB_COUNT
};
#define HB_MAX_LEN 20
typedef struct {
    const SBRHuffEntry *tab; /* NULL for canonical codebooks */
    const uint8_t *order;
    int8_t offset;
    uint8_t first[HB_MAX_LEN + 2];
} SBRHuffBook;
extern const SBRHuffBook sbr_books[HB_COUNT];
int  sbr_huff_decode(BitReader *bs, const SBRHuffBook *book);

/* SBR (ISO/IEC 14496-3 §4.6.18) */
#define SBR_SLOTS        32  /* QMF time slots per frame: numTimeSlots (16) * RATE (2) */
#define SBR_T_HFGEN      8   /* slots of the previous frame kept for the covariance and X_low */
#define SBR_T_HFADJ      2   /* offset of the envelope-adjusted region within the buffer */
#define SBR_HF_TAIL_SLOTS (SBR_T_HFGEN - SBR_T_HFADJ)
#define SBR_BUF_SLOTS    (SBR_SLOTS + SBR_T_HFGEN)
#define SBR_MAX_BANDS    64
#ifdef FAAD_DISABLE_USAC
#define SBR_MAX_ENV      5
#else
#define SBR_MAX_ENV      8 /* HE-AAC: 5 */
#endif
#define SBR_MAX_NQ       5
#define SBR_MAX_PATCHES  6
#define SBR_MAX_LIM      (SBR_MAX_BANDS + SBR_MAX_PATCHES + 2)

/* What an element decodes. The USAC modes name the ratio of output to core rate. */
enum { SBR_HE_AAC, SBR_USAC_2_1, SBR_USAC_8_3, SBR_USAC_4_1 };

/* QMF slots per time slot (RATE), and what follows from it: the slots one
 * channel's buffer holds, and those kept from the previous frame. A build
 * without USAC folds them to the HE-AAC constants. */
#ifdef FAAD_DISABLE_USAC
#define SBR_WIDE 0 /* no 4:1 */
#define SBR_MODE(el) ((void)(el), SBR_HE_AAC)
#define SBR_PREDICTIVE(el) ((void)(el), 0)
#else
#define SBR_WIDE 1
#define SBR_MODE(el) ((el)->mode)
#define SBR_PREDICTIVE(el) ((el)->predictive)
#endif
#define SBR_RATE(el)      (SBR_MODE(el) == SBR_USAC_4_1 ? 4 : 2)
#define SBR_HFGEN(el)     (SBR_T_HFADJ + 3 * SBR_RATE(el))
#define SBR_BUF(el)       (SBR_T_HFADJ + 19 * SBR_RATE(el))
#define SBR_LOW_BANDS(el) (SBR_MODE(el) == SBR_USAC_4_1 ? 16 : 32)

typedef struct {
    uint8_t frame_class, L_E, L_Q, bs_pointer;
    int8_t  l_A;
    uint8_t t_E[SBR_MAX_ENV + 1], t_Q[3], freq_res[SBR_MAX_ENV];
    uint8_t df_env[SBR_MAX_ENV], df_noise[2];
    uint8_t invf_mode[SBR_MAX_NQ], invf_mode_prev[SBR_MAX_NQ];
    bool    add_harmonic_flag;
    uint8_t add_harmonic[SBR_MAX_BANDS];
    int16_t E[SBR_MAX_ENV][SBR_MAX_BANDS];
    int16_t Q[2][SBR_MAX_NQ];
    bool    amp_res; /* this frame's resolution (a single FIXFIX envelope forces 1.5 dB) */

    int16_t E_prev[SBR_MAX_BANDS];
    int16_t Q_prev[SBR_MAX_NQ];
    uint8_t freq_res_prev;
    bool    lost;    /* a payload is missing since: E_prev is not what time deltas refer to */
    /* Synthesis history is committed only after a complete fill. */
    float   bw_array[SBR_MAX_NQ];
    float   unit_energy; /* the spec's unit energy, scaled with the envelope when DRC is applied */
    /* Gains of this envelope and the two before, a ring. An envelope has at
     * least two slots, so these cover the four slots smoothing looks back. */
    float   g_hist[3][SBR_MAX_BANDS];
    float   q_hist[3][SBR_MAX_BANDS];
    uint8_t hist_pos;                 /* this envelope's entry */
    uint8_t hist_slot[4];             /* entries of the four slots before, newest first */
    uint8_t s_index_prev[SBR_MAX_BANDS];
    int8_t  l_A_prev;
    uint8_t L_E_prev;
    uint8_t t_E_end_prev; /* RATE * t_E(L_E) of the previous frame */
    uint8_t kx_prev, M_prev;
    uint16_t index_noise;
    uint8_t  index_sine;
    bool    have_frame;   /* a payload has been decoded since the last reset */
    uint8_t el_ch;        /* first channel of the element that filled it last */
    bool    primed;       /* smoothing history holds real gains */
    float   x_low_tail[32][SBR_T_HFGEN][2];
    float   y_tail[SBR_MAX_BANDS][SBR_HF_TAIL_SLOTS][2];
    float   qmf_x[320];  /* analysis delay line, newest sample first, ring of 32-, 24- or 16-sample blocks */
    uint16_t qmf_x_pos;  /* start of the newest block in qmf_x */
    uint16_t tes_modes;  /* USAC: this frame's inter-TES shaping, two bits per envelope from
                          * the lowest. Not rolled back: a refused frame is not applied. */
    float   qmf_v[1280]; /* synthesis delay line, ring of 128-sample blocks */
    uint16_t qmf_v_pos;  /* start of the newest block in qmf_v */
    /* USAC, and like tes_modes not rolled back */
    bool    harmonic;    /* the high band comes from the transposer .. */
    uint8_t pitch;       /* .. with cross products, unless 0 */
} SBRChannel;

/* Header and frequency tables, shared by the channels of one element and
 * stored at the element's first channel. */
typedef struct {
    bool header_present;
    bool coupling;
    uint8_t mode;     /* SBR_HE_AAC or SBR_USAC_* */
    bool preflatten;  /* USAC only */
    uint8_t predictive; /* USAC only: how the envelopes are predicted, 0 when they are sent */
    bool stretched;     /* USAC only: f_lim has the borders of the transposer */
    uint8_t nch;
    bool amp_res;
    uint8_t start_freq, stop_freq, xover_band, freq_scale, alter_scale, noise_bands;
    uint8_t limiter_bands, limiter_gains, interpol_freq, smoothing_mode;
    uint8_t k0, k2, kx, M;
    uint8_t n_master, n_high, n_low, n_q, n_lim, num_patches;
    uint8_t f_master[SBR_MAX_BANDS + 1], f_high[SBR_MAX_BANDS + 1], f_low[SBR_MAX_BANDS + 1];
    uint8_t f_noise[SBR_MAX_NQ + 1], f_lim[SBR_MAX_LIM + 1];
    uint8_t patch_start[SBR_MAX_PATCHES], patch_num[SBR_MAX_PATCHES];
} SBRElement;

/* Per-frame working buffers, one channel at a time. */
typedef struct {
    float (*x_low)[SBR_BUF_SLOTS][2]; /* low bands of the shared QMF workspace */
    float (*y)[SBR_BUF_SLOTS][2]; /* shared QMF workspace: generated HF replaces unused low bands */
    bool downsampled; /* only the lower half of the bands is heard */
    float (*tail)[2]; /* USAC 4:1: the channel's part of SBRUsac.tail */
    struct SBRPredict *predict; /* as in SBRUsac */
    struct SBRTransposer *transposer; /* the channel's */
} SBRScratch;

#if !defined(FAAD_DISABLE_SBR) && !defined(FAAD_DISABLE_USAC)
/* USAC enhanced SBR (ISO/IEC 23003-3).
 *
 * One element with its channels, at any ratio:
 *   no stereo tool:     sbr_usac_apply
 *   SBR before stereo:  sbr_usac_begin on channel 0, then for every slot
 *                       sbr_usac_low / sbr_usac_slot, sbr_usac_analyze for a
 *                       residual, the stereo stage and two sbr_usac_synth;
 *                       sbr_usac_end last
 *   SBR after stereo:   for every slot sbr_usac_analyze on both channels and
 *                       the stereo stage; then sbr_usac_apply on its output
 * At the start and on a configuration change the caller clears el and all
 * channels and sets el->mode, so that a frame whose core data is lost can be
 * synthesized before anything has been parsed. */
#define SBR_TIME_SLOTS   16
#define SBR_PREDICT_PAST 15 /* time slots that smoothing reaches back */
#define SBR_PREDICT_LOW  3  /* groups of bands: predicted from, and at most predicted */
#define SBR_PREDICT_HIGH 8

/* Predictive envelopes of one channel. */
typedef struct SBRPredict {
    uint8_t id[SBR_TIME_SLOTS], last_id;
    bool    brief;                          /* smooth over few slots */
    uint8_t sine_start, sine_start_prev;    /* time slot where added sines begin */
    bool    running;                        /* the previous frame was predictive too */
    uint8_t sines_prev[SBR_MAX_BANDS];      /* the previous frame's, by band from kx */
    float   low[SBR_PREDICT_PAST + SBR_TIME_SLOTS][SBR_PREDICT_LOW]; /* levels in dB */
} SBRPredict;

/* The identifiers of a frame. False if they do not fit it. */
bool sbr_predict_read(BitReader *bs, SBRPredict *p, bool indep);
/* Take the levels of time slots first and up from x, rows of stride slots by band.
 * With fresh set there is nothing before them. */
void sbr_predict_levels(SBRPredict *p, const float (*x)[2], int stride, int rate, int kx, int first, bool fresh);
/* Reference energies of a time slot, one for each of the bands returned; the last
 * one holds for all bands above. */
int sbr_predict_energies(const SBRPredict *p, int mode, int rate, int t, float e[SBR_PREDICT_HIGH]);

/* The harmonic transposer reaches up to 32 slots past those it writes. What an
 * element that may use it puts out is therefore the low band of the frame before,
 * with the high band this frame describes. The timing of the streams counts on it. */
#define SBR_MAX_STRETCH            6
#define SBR_TRANSPOSE_BANDS        20 /* at most, of its synthesis bank; twice that of analysis */
#define SBR_TRANSPOSE_HIGH         48 /* bands made at most */
#define SBR_TRANSPOSE_PAST(slots)  ((slots) / 2 - 4)         /* columns kept from the frame before */
#define SBR_TRANSPOSE_OVER(slots)  ((slots) == 64 ? 23 : 17) /* output slots passed on */
#define SBR_TRANSPOSE_COLUMNS      60
#define SBR_TRANSPOSE_ROW          (64 + 23)

typedef struct SBRTransposer {         /* one channel */
    uint8_t m, ks, kx, stretches;      /* bands of the bank (0: not set up), its first one,
                                        * first high band */
    uint8_t v_pos, newest;
    uint8_t pitch;                     /* the previous frame's */
    bool    stale;                     /* the previous frame did not make tail */
    uint8_t source[SBR_MAX_BANDS];     /* the band repeated in this one or itself, 0: none */
    uint8_t stretch[SBR_MAX_BANDS];
    float   turn[SBR_TRANSPOSE_BANDS][2];
#ifdef FAAC_CONST_TABLES
    const float *cosine, *window;
#else
    float   cosine[2 * SBR_TRANSPOSE_BANDS * SBR_TRANSPOSE_BANDS];
    float   window[20 * SBR_TRANSPOSE_BANDS];
#endif
    float   v[20 * SBR_TRANSPOSE_BANDS], x[22 * SBR_TRANSPOSE_BANDS];
    float   y[24 * SBR_TRANSPOSE_COLUMNS][2]; /* half bands by column */
    float   tail[SBR_TRANSPOSE_HIGH * 23][2];
    float   low[3][32 * 32][2];        /* low bands of the last three frames */
} SBRTransposer;

/* Scratch of a frame: roots of half bands, reused from band to band. */
typedef struct {
    int   band[4];                     /* -1 at the start of a frame */
    float root[4][2 * SBR_TRANSPOSE_COLUMNS][2];
} SBRRoots;

float sbr_qmf_tap(int n);
/* Where one stretch ends and the next begins, from kx. Returns how many. */
int sbr_stretch_borders(const SBRElement *el, uint8_t border[SBR_MAX_STRETCH]);
void sbr_transpose_reset(SBRTransposer *t, const SBRElement *el);
/* Take a frame of float[slots][bands][2]. */
void sbr_transpose_input(SBRTransposer *t, const float (*in)[2], int slots, int bands);
/* Make high band b, which has itself as its source, from column first on. row
 * receives the slots from SBR_HFGEN before the previous frame's first one. */
void sbr_transpose_band(SBRTransposer *t, int b, int slots, int first, float pitch,
                        SBRRoots *r, float (*row)[2]);

typedef struct {
    uint8_t  mode;                               /* SBR_USAC_* */
    uint32_t sample_rate;                        /* output rate */
    bool     harmonic, inter_tes, predictive;    /* tools the stream may signal */
    /* header defaults, with absent extra fields already resolved */
    uint8_t  start_freq, stop_freq, freq_scale, alter_scale, noise_bands;
    uint8_t  limiter_bands, limiter_gains, interpol_freq, smoothing_mode;
    SBRPredict *predict;                         /* needed for one channel if predictive is set */
    SBRTransposer *transposer;                   /* needed for each channel if harmonic is set */
} SBRUsacConfig;

#define SBR_USAC_SLOTS(mode)    ((mode) == SBR_USAC_4_1 ? 64 : 32)
#define SBR_USAC_BANDS(mode)    ((mode) == SBR_USAC_4_1 ? 16 : (mode) == SBR_USAC_8_3 ? 24 : 32)
/* sizes in complex values (float[2]) */
#define SBR_USAC_WORK(mode)     (SBR_MAX_BANDS * ((mode) == SBR_USAC_4_1 ? 78 : SBR_BUF_SLOTS))
#define SBR_USAC_TAIL(mode)     ((mode) == SBR_USAC_4_1 ? 32 * 12 : 0) /* per SBR channel */
#define SBR_USAC_DELAY(mode)    (8 * SBR_USAC_BANDS(mode))             /* per channel */
#define SBR_USAC_LOW_HEAD       (32 * SBR_T_HFGEN)
#define SBR_USAC_LOOKAHEAD      6

typedef struct {
    SBRElement *el;
    SBRChannel *ch;       /* consecutive; two whenever two channels come out */
    float (*work)[2];     /* scratch between begin and end, SBR_USAC_WORK */
    float (*low_head)[2]; /* the same, SBR_USAC_LOW_HEAD */
    float (*tail)[2];     /* kept across frames, SBR_USAC_TAIL for each SBR channel */
    float (*delay)[2];    /* kept across frames, SBR_USAC_DELAY for each channel;
                           * SBR after stereo only, NULL otherwise */
    SBRPredict *predict;  /* kept across frames, NULL unless the stream may need it */
    SBRTransposer *transposer; /* the same, one for each SBR channel */
} SBRUsac;

/* Parse the SBR data of nch (1 or 2) channels. A failure leaves the element as
 * it was, and its next frame is the upsampled core. FAAD_OK with el->header_present false: no header has been
 * seen, so the data was not read and what follows it cannot be located. */
faad_status sbr_usac_parse(SBRElement *el, SBRChannel *ch, BitReader *bs,
                           const SBRUsacConfig *cfg, int nch, bool indep);

/* SBR and synthesis for nch channels, in place: pcm[c] holds one core frame, or
 * with subbands set float[slots][bands][2] from the stereo stage, and
 * receives the output frame. */
void sbr_usac_apply(const SBRUsac *u, int nch, float *const pcm[2], bool subbands);

/* The same for one channel in steps. */
void sbr_usac_begin(const SBRUsac *u, int c, const float *in, bool subbands);
/* Bands 0..4 of output slot n, 0 <= n < slots + SBR_USAC_LOOKAHEAD. */
void sbr_usac_low(const SBRUsac *u, int c, int n, float X[5][2]);
void sbr_usac_slot(const SBRUsac *u, int c, int n, float X[64][2]);
void sbr_usac_end(const SBRUsac *u, int c);
void sbr_usac_synth(SBRChannel *ch, float X[64][2], float out[64]);

/* Analysis alone, for slots n = 0, 1, .. in order. X receives the bands of the
 * slot that belongs with output slot n of an element running SBR first, or
 * with u->delay set the slot SBR_USAC_LOOKAHEAD back; ahead receives bands 0..2
 * SBR_USAC_LOOKAHEAD slots later than X. core may sit at the end of the
 * channel's output buffer while the slots before n are written there. */
void sbr_usac_analyze(const SBRUsac *u, int c, const float *core, int n,
                      float X[32][2], float ahead[3][2]);
#endif

#if MAX_CHANNELS >= 3
/* CCE state is allocated by tag only when a stream uses coupling. Gains
 * follow the CCE's window groups, at most 8 * 15 short-window bands. */
typedef struct CouplingChannel {
    struct CouplingChannel *next;
    uint8_t tag, point, targets;
    bool present;
    struct { uint8_t tag, pair, select, gain, ch; } target[8];
    ICSInfo ics;
    float gain[16][128];
    float spec[FRAME_LEN_LONG];
    float *overlap;
    uint8_t prev_shape;
} CouplingChannel;

typedef struct {
    BitReader bits;
    uint32_t seed;
    uint8_t type, tag, ch;
} CouplingTarget;

#endif

/* Working memory of one frame's decode phases, which never overlap: the
 * element being parsed, the IMDCT
 * temporaries, then the SBR/PS buffers. */
typedef union {
    CPEInfo cpe;
    float work[2 * FRAME_LEN_LONG];
} FrameScratch;
#if !defined(FAAD_DISABLE_SBR) && MAX_CHANNELS >= 2
_Static_assert(sizeof(FrameScratch) <= sizeof(float[MAX_CHANNELS * FRAME_LEN_LONG]),
               "core scratch must fit in the second half of PCM storage");
#endif

/* Where the channels of a stream sit: built from the channel configuration,
 * from a PCE seen before the first PCM, or from the element sequence of a
 * stream that has neither. The output is ordered by WAVE speaker position. */
struct faad_layout {
    uint16_t mask;              /* speaker mask, 0 while the positions are unknown */
    uint8_t cfg, n, lfe;        /* configuration built for, channels, native LFE (0xff none) */
    uint8_t n_el;               /* PCE only: elements bound to slots by tag */
    uint8_t frozen;             /* PCM has been emitted in this layout; a PCE no longer changes it */
    uint8_t el_key[8], el_slot[8];
    uint8_t map[STREAM_CHANNELS]; /* native index of each output channel */
};

#if FAAD_FOLDS
/* What mixing a stream element by element needs beyond the usual buffers. */
struct faad_fold {
    bool active;
    uint8_t window; /* of the spectra in the sums, or FOLD_* */
    uint8_t prev_shape[STREAM_CHANNELS];
#if MAX_CHANNELS < 2
    float spec[2][FRAME_LEN_LONG];
#endif
    float pcm[2 * FRAME_LEN_LONG]; /* one channel: IMDCT output and overlap, or SBR output */
    bool sbr, mute;
    uint8_t ch, nch, seq[2], shape[2]; /* the element whose SBR data may still follow */
    uint32_t done; /* channels whose histories this frame advanced */
    float gain; /* DRC gain at the end of the last frame with SBR */
};
#endif

struct faad_decoder {
#ifndef FAAD_DISABLE_DRC
    struct {
        bool present, ref_present, applied, boost;
        uint8_t ref, bands, top[16], ctl[16], sign[16];
        uint8_t excluded; /* a bit per channel */
        float previous_norm, sbr_gain[MAX_CHANNELS];
    } drc;
#endif
    faad_config config;
    AudioSpecificConfig asc;
    bool asc_parsed;
    size_t allocated_bytes, largest_allocation;
    bool format_known;
    bool pcm_emitted;
#if FAAD_LAYOUTS
    struct faad_layout layout;
#endif
#if FAAD_FOLDS
    struct faad_fold *fold; /* allocated by the first stream that needs it */
#endif
    /* Parsing and synthesis may advance on rejected packets; only emitted PCM
     * may replace the output format that callers use. */
    struct {
        uint32_t sample_rate, channels, frame_samples, channel_mask, decoder_delay;
    } emitted_format;
    bool ps_seen;
    bool spectral_downmix_active;
    uint32_t spectral_downmix_channels;
    uint32_t spectral_downmix_layout;
    uint32_t core_channels;
    uint32_t max_output_bytes;

    uint32_t frame_samples; /* 1024 or 2048 */
    uint32_t num_channels;
    uint32_t sample_rate;      /* nominal (post-SBR) rate, for reporting */
    uint32_t core_sample_rate; /* window/sfb layout rate: half of sample_rate with SBR */

    float (*spec)[FRAME_LEN_LONG];
    float (*overlap)[FRAME_LEN_LONG];
    uint8_t prev_window_shape[MAX_CHANNELS]; /* the left window half follows the previous block's shape */
    uint8_t prev_window_seq[MAX_CHANNELS];   /* what a concealed frame continues from */

#ifndef FAAD_DISABLE_SBR
    SBRChannel *sbr;
    SBRElement *sbr_el;
#if FAAD_FOLDS
    uint32_t sbr_channels; /* that sbr, sbr_el and fold_overlap hold */
    float (*fold_overlap)[FRAME_LEN_LONG]; /* of each channel that SBR extends before the mix */
#endif
#endif
    bool sbr_present;
    bool sbr_seen; /* an SBR payload has appeared: frames without one still run at the SBR rate */

#ifndef FAAD_DISABLE_PS
    PSState *ps;
#endif
    bool ps_present;

    uint32_t pns_seed;
    uint32_t consecutive_errors;
    float (*prev_spec)[FRAME_LEN_LONG];

#if MAX_CHANNELS >= 3
    CouplingChannel *coupling;
#endif
#ifndef FAAD_DISABLE_USAC
    struct UsacDecoder *usac; /* NULL for other streams */
    size_t pcm_samples;       /* room in pcm */
#endif
    FrameScratch *scratch;
#ifndef FAAD_DISABLE_SBR
    SBRScratch sbr_scratch;
#endif
    uint8_t win_seq[MAX_CHANNELS];   /* this frame's window of each decoded channel, for the IMDCT */
    uint8_t win_shape[MAX_CHANNELS];
#ifndef FAAD_DISABLE_SBR
    /* The element layout of the last frame decoded without error: the
     * channel count of the element starting at each channel, 0 elsewhere. */
    uint8_t elem_nch[MAX_CHANNELS];
#endif

    float *pcm; /* core output, then SBR output in place */
};

/* Channels out of a downmix to mode, from channels in. */
static inline uint32_t downmix_out_chs(enum faad_downmix_mode mode, uint32_t channels)
{
    uint32_t n = faac_popcount32((uint32_t)mode);
    return mode != FAAD_DOWNMIX_NONE && channels > n ? n : channels;
}

/* True if this build can play a stream of that many channels. */
static inline bool faad_stream_fits(const struct faad_decoder *dec, uint32_t channels)
{
    return channels <= MAX_CHANNELS
        || (channels <= STREAM_CHANNELS && downmix_out_chs(DOWNMIX_MODE(dec), channels) <= MAX_CHANNELS);
}

#if FAAD_LAYOUTS
void faad_layout_update(struct faad_decoder *dec);
void faad_layout_infer(struct faad_decoder *dec, uint32_t seq);
static inline void faad_layout_freeze(struct faad_decoder *dec) { dec->layout.frozen = 1; }
static inline bool faad_layout_frozen(const struct faad_decoder *dec) { return dec->layout.frozen; }
/* NULL keeps the element order. */
static inline const uint8_t *faad_layout_map(const struct faad_decoder *dec, uint32_t num_chs)
{
    return dec->layout.mask && dec->layout.n == num_chs ? dec->layout.map : NULL;
}
static inline uint32_t faad_layout_mask(const struct faad_decoder *dec, uint32_t num_chs)
{
    return dec->layout.n == num_chs ? dec->layout.mask : 0;
}
#else
static inline void faad_layout_update(struct faad_decoder *dec) { (void)dec; }
static inline void faad_layout_infer(struct faad_decoder *dec, uint32_t seq) { (void)dec; (void)seq; }
static inline void faad_layout_freeze(struct faad_decoder *dec) { (void)dec; }
static inline bool faad_layout_frozen(const struct faad_decoder *dec) { (void)dec; return true; }
static inline const uint8_t *faad_layout_map(const struct faad_decoder *dec, uint32_t n) { (void)dec; (void)n; return NULL; }
static inline uint32_t faad_layout_mask(const struct faad_decoder *dec, uint32_t n) { (void)dec; (void)n; return 0; }
#endif

/* Zeroed state that only some streams need; keeps what *ptr has already. */
faad_status faad_alloc_optional(struct faad_decoder *dec, void **ptr, size_t size);
/* Gives pcm room for at least samples floats; what it holds is lost if it grows. */
faad_status faad_grow_pcm(struct faad_decoder *dec, size_t samples);
#if FAAD_LAYOUTS
/* Whether seq, element types behind a leading 1 as faad_layout_infer() takes them, is
 * what channel configuration cfg consists of. */
bool faad_layout_is(uint32_t cfg, uint32_t seq);
#else
static inline bool faad_layout_is(uint32_t cfg, uint32_t seq) { (void)seq; return cfg == 1 || cfg == 2; }
#endif

static inline uint32_t faad_downmix_lfe_channel(const struct faad_decoder *dec, uint32_t num_chs)
{
    if (dec->config.stream_format != FAAD_STREAM_RAW || !dec->asc_parsed
        || DOWNMIX_MODE(dec) == FAAD_DOWNMIX_NONE
        || (DOWNMIX_MODE(dec) & 8u) /* the target keeps the LFE */
        || faac_popcount32((uint32_t)DOWNMIX_MODE(dec)) >= num_chs) /* nothing is mixed */
        return UINT32_MAX;
#if FAAD_LAYOUTS
    if (dec->layout.n == num_chs && dec->layout.lfe != 0xff) return dec->layout.lfe;
#endif
    return UINT32_MAX;
}

/* True if the stream is mixed down element by element. */
bool faad_folded(const struct faad_decoder *dec);
#if FAAD_FOLDS
#define SBR_CHANNELS(dec) ((dec)->sbr_channels)
#else
#define SBR_CHANNELS(dec) ((uint32_t)MAX_CHANNELS)
#endif

/* Core-rate QMF delay; public metadata converts it to output samples. */
#define FAAD_SBR_CORE_DELAY 481u
void setup_sfb_offsets(ICSInfo *ics, uint32_t sample_rate);
float intensity_scale(int position); /* 2^(-position/4) */
faad_status decode_scale_factor_data(BitReader *bs, ICSInfo *ics, uint32_t sample_rate);
/* A scalefactor codeword as the difference it stands for, -60..60. */
int decode_sf_delta(BitReader *bs);
#define POW_4_3_LUT_SIZE 128
const float *pow_4_3_table(void); /* i^(4/3) */
faad_status decode_spectral_data(BitReader *bs, ICSInfo *ics, float *spec);
void apply_pns(ICSInfo *ics, float *spec, uint32_t *pns_seed);
void apply_ms_stereo(CPEInfo *cpe, float *spec_l, float *spec_r);
void apply_is_stereo(CPEInfo *cpe, float *spec_l, float *spec_r);
void apply_tns(ICSInfo *ics, float *spec);
/* One TNS filter over num_lines lines; coef holds the sign-extended transmitted
 * values, res_idx is 1 for the 4-bit resolution. */
void tns_filter(float *spec, int num_lines, int dir, const int8_t *coef, int order, int res_idx);
void imdct_and_window(struct faad_decoder *dec, uint32_t ch, uint8_t window_sequence, uint8_t window_shape, float *spec, float *out_pcm);

faad_status decode_pce(BitReader *bs, struct faad_decoder *dec, bool keep_layout);
/* A PCE with the speaker heights of its comment applied to its elements. */
bool parse_pce(asc_bitreader *br, AscPce *pce);
#if MAX_CHANNELS >= 3
faad_status decode_cce(BitReader *bs, struct faad_decoder *dec);
faad_status coupling_spectrum(struct faad_decoder *dec, CouplingTarget *targets, unsigned count);
void coupling_pcm(struct faad_decoder *dec);
#endif
void imdct_window(struct faad_decoder *dec, uint8_t sequence, uint8_t shape,
                  uint8_t previous_shape, float *overlap, float *spec, float *pcm);
faad_status decode_dse(BitReader *bs);
faad_status decode_ics(BitReader *bs, struct faad_decoder *dec, ICSInfo *ics, float *spec, bool common_window);
faad_status decode_cpe(BitReader *bs, struct faad_decoder *dec, CPEInfo *cpe, float (*spec)[FRAME_LEN_LONG]);
faad_status decode_sce(BitReader *bs, struct faad_decoder *dec, ICSInfo *ics, float *spec);

void faad_init_global_tables(void);
void sbr_init_tables(void);
faad_status sbr_decode_extension(struct faad_decoder *dec, BitReader *bs, uint32_t ch0, uint32_t syntax_id, bool crc);
void ps_read_data(struct faad_decoder *dec, BitReader *bs, uint32_t bits_left);
void ps_frame_input(struct faad_decoder *dec, int n, float X[64][2]);
void ps_frame_begin(struct faad_decoder *dec, int top);
void ps_slot(struct faad_decoder *dec, int n, float X[64][2], float L[64][2], float R[64][2]);
/* Slot n of QMF bands 0 to 2 as ten hybrid bands; low[q] is band q from slot n - 6 to n + 6. */
void ps_split_low(float out[10][2], const float (*const low[3])[2]);
void init_ps_tables(void);
void sbr_apply(struct faad_decoder *dec, uint32_t num_ch, float *pcm);
/* Channel i of the element at SBR slot ch, in place in pcm. A muted channel plays out its history. */
void sbr_apply_channel(struct faad_decoder *dec, uint32_t ch, uint32_t nch, uint32_t i, bool mute, float *pcm);
#ifndef FAAD_DISABLE_SBR
faad_status faad_ensure_sbr(struct faad_decoder *dec);
#ifndef FAAD_DISABLE_PS
faad_status faad_ensure_ps(struct faad_decoder *dec);
#endif
#endif
#ifdef FAAD_STATS
FILE *faad_dump_file(void);
#endif

#endif /* FAAD_INTERNAL_H */
