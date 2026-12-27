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

/* Included once with and once without FAAC_CONST_TABLES. */
#ifndef FAAC_TABLE_LIST_H
#define FAAC_TABLE_LIST_H

#include "table_compare.h"
#include "fft_tables.h"
#include "filtbank_tables.h"
#include "quantize_tables.h"
#if FAAC_ENCODER_USAC
#include "speech_tables.h"
#ifndef FAAC_CONST_TABLES
static UsacSpeechTables speech_tables; /* libfaac computes these per encoder */
#endif
#endif

static const TableRef table_list[] = {
    TABLE_TRIG(twiddles), TABLE_FLOAT(window_long), TABLE_FLOAT(sin_window_short),
    TABLE_TRIG(mdct_cos), TABLE_TRIG(mdct_sin), TABLE_FLOAT(gain_lut), TABLE_FLOAT(log10_width_sf_lut),
#if FAAC_ENCODER_USAC
    /* another libm's cosf() may round differently, which shows most near zero */
    { "speech_tables", &speech_tables, sizeof(speech_tables), 1.5e-7f },
#endif
    { NULL, NULL, 0, 0 }
};

static void build_tables(void)
{
    build_twiddles();
    build_filtbank_tables();
    build_quantize_tables();
#if FAAC_ENCODER_USAC && !defined(FAAC_CONST_TABLES)
    build_speech_tables(&speech_tables);
#endif
}

#endif
