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

/* Included once with and once without FAAC_CONST_TABLES. */
#ifndef FAAD_TABLE_LIST_H
#define FAAD_TABLE_LIST_H

#include "faad_internal.h"
#include "table_compare.h"
#include "dequant_tables.h"
#include "fft_tables.h"
#include "huffman_tables.h"
#include "imdct_tables.h"
#ifndef FAAD_DISABLE_SBR
#include "qmf_tables.h"
#endif
#ifndef FAAD_DISABLE_PS
#include "ps_tables.h"
#endif

#if !defined(FAAC_CONST_TABLES) && !defined(FAAD_DISABLE_USAC)
static float kbd_window_768[USAC_KBD_768]; /* libfaad computes these per decoder */
#endif

#if !defined(FAAD_DISABLE_SBR) && !defined(FAAD_DISABLE_USAC)
#include "transpose_tables.h"
#ifndef FAAC_CONST_TABLES
static float transpose_cosine[TRANSPOSE_COSINES(SBR_TRANSPOSE_BANDS)]; /* per channel in libfaad */
static float transpose_window[TRANSPOSE_TAPS(SBR_TRANSPOSE_BANDS)];
float sbr_qmf_tap(int n) { return qmf_win[n]; }
#endif
#endif

typedef struct {
    const TableRef *tables;
    const HuffEntry (*huff_lut)[1 << HUFF_LUT_BITS];
    const HuffSubtree *huff_subtree;
} ConstTables;
ConstTables const_tables(void);

static const TableRef table_list[] = {
    TABLE_FLOAT(pow_4_3_lut), TABLE_FLOAT(sf_scale_lut), TABLE_TRIG(twiddles),
    TABLE_EXACT(huff_sub),
    TABLE_FLOAT(sine_window_2048), TABLE_FLOAT(kbd_window_2048), TABLE_FLOAT(sine_window_256), TABLE_FLOAT(kbd_window_256),
    TABLE_TRIG(dct4_cos_1024), TABLE_TRIG(dct4_sin_1024), TABLE_TRIG(dct4_cos_128), TABLE_TRIG(dct4_sin_128),
#ifndef FAAD_DISABLE_DAB
    TABLE_FLOAT(sine_window_1920), TABLE_FLOAT(kbd_window_1920), TABLE_FLOAT(sine_window_240), TABLE_FLOAT(kbd_window_240),
    TABLE_TRIG(dct4_cos_960), TABLE_TRIG(dct4_sin_960), TABLE_TRIG(dct4_cos_120), TABLE_TRIG(dct4_sin_120),
#endif
#ifndef FAAD_DISABLE_SBR
    TABLE_FLOAT(qmf_win), TABLE_TRIG(ana_pre_c), TABLE_TRIG(ana_pre_s), TABLE_TRIG(ana_post_c), TABLE_TRIG(ana_post_s),
    TABLE_TRIG(syn_rot_c), TABLE_TRIG(syn_rot_s), TABLE_TRIG(syn_a_c), TABLE_TRIG(syn_a_s), TABLE_TRIG(syn_b_c), TABLE_TRIG(syn_b_s),
#endif
#ifndef FAAD_DISABLE_USAC
    TABLE_FLOAT(kbd_window_768),
#ifndef FAAD_DISABLE_SBR
    TABLE_TRIG(ana_third_c), TABLE_TRIG(ana_third_s),
    TABLE_TRIG(transpose_cosine), TABLE_FLOAT(transpose_window),
#endif
#endif
#ifndef FAAD_DISABLE_PS
    TABLE_TRIG(ps_split8_g0), TABLE_TRIG(ps_split12_g0), TABLE_TRIG(ps_split8_g1), TABLE_TRIG(ps_split4_g2),
    TABLE_TRIG(ps_phi_fract), TABLE_TRIG(ps_q_fract), TABLE_TRIG(ps_HA), TABLE_TRIG(ps_HB),
    TABLE_EXACT(ps_map_34_20), TABLE_EXACT(ps_map_20_34),
#endif
    { NULL, NULL, 0, 0 }
};

static void build_tables(void)
{
    build_dequant_tables();
    build_twiddles();
    build_huffman_luts();
    build_imdct_tables();
#if !defined(FAAC_CONST_TABLES) && !defined(FAAD_DISABLE_USAC)
    kbd_window(kbd_window_768, 768, 4.0);
    kbd_window(kbd_window_768 + 768, 96, 6.0);
#endif
#ifndef FAAD_DISABLE_SBR
    build_qmf_tables();
#if !defined(FAAC_CONST_TABLES) && !defined(FAAD_DISABLE_USAC)
    for (int m = 4; m <= SBR_TRANSPOSE_BANDS; m += 4)
        build_transpose_tables(transpose_cosine + TRANSPOSE_COSINES(m - 4),
                               transpose_window + TRANSPOSE_TAPS(m - 4), m);
#endif
#endif
#ifndef FAAD_DISABLE_PS
    build_ps_tables();
#endif
}

#endif
