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

/* Writes USAC bitstreams for the tests: bits, escaped values, arithmetic-coded
 * spectra, and small streams of whole frames. */
#ifndef USAC_WRITER_H
#define USAC_WRITER_H
#include "usac_ac_tables.h"
#include "huffdata.h"
#include "../../tests/ftest.h"

static uint8_t out[1 << 18];
static uint32_t written;

static void begin(void) { memset(out, 0, sizeof(out)); written = 0; }

static void put(uint32_t v, int n)
{
    while (n-- > 0) {
        FT_REQUIRE(written < 8 * sizeof(out));
        out[written >> 3] |= (uint8_t)((v >> n & 1) << (7 - (written & 7)));
        written++;
    }
}

static uint32_t bytes(void) { return (written + 7) / 8; }

static inline void put_esc(uint32_t v, int a, int b, int c)
{
    uint32_t A = (1u << a) - 1, B = (1u << b) - 1;
    if (v < A) { put(v, a); return; }
    put(A, a); v -= A;
    if (v < B || !c) { put(v, b); return; }
    put(B, b); put(v - B, c);
}

/* A difference of -60..60 in the scalefactor codebook. */
static inline void put_delta(int d)
{
    FT_REQUIRE(d >= -60 && d <= 60);
    put(book12[d + 60].data, book12[d + 60].len);
}

typedef struct { uint32_t low, high; int outstanding; } ArithCoder;

static void put_settled(ArithCoder *c, uint32_t bit)
{
    put(bit, 1);
    for (; c->outstanding; c->outstanding--) put(!bit, 1);
}

static void put_symbol(ArithCoder *c, const uint16_t *m)
{
    uint32_t range = c->high - c->low + 1;
    c->high = c->low + (range * m[0] >> 14) - 1;
    c->low += range * (m[1] & 0x3fffu) >> 14;
    for (;;) {
        if (c->high < 0x8000) put_settled(c, 0);
        else if (c->low >= 0x8000) { put_settled(c, 1); c->low -= 0x8000; c->high -= 0x8000; }
        else if (c->low >= 0x4000 && c->high < 0xc000) { c->outstanding++; c->low -= 0x4000; c->high -= 0x4000; }
        else break;
        c->low *= 2;
        c->high = 2 * c->high + 1;
    }
}

/* One window of lg coded lines, N in all; with early_end the zeros at the end are left out. */
static inline void put_spectrum(UsacAcRow *row, const int *x, int lg, int N, bool reset, bool early_end)
{
    ArithCoder c = { 0, 0xffff, 0 };
    uint32_t c1 = 0, c2 = 0, c3 = 0, prev;
    int pairs = lg / 2, coded = pairs;
    ac_row_begin(row, N, reset);
    prev = (uint32_t)row->act[0] << 8;
    while (early_end && coded > 0 && !x[2 * coded - 2] && !x[2 * coded - 1]) coded--;
    for (int i = 0; i < pairs; i++) {
        uint32_t a = i < coded ? (uint32_t)abs(x[2 * i]) : 0, b = i < coded ? (uint32_t)abs(x[2 * i + 1]) : 0;
        prev = prev >> 4 | (uint32_t)row->act[i + 1] << 8;
        uint32_t ctx = prev << 4 | c1 | (uint32_t)(i > 3 && c1 + c2 + c3 < 5) << 16;
        const uint16_t *m = usac_ac_cum + 17 * (usac_ac_run[ac_run_first(ctx)] & 63);
        int esc = 0;
        while (((a | b) >> esc) > 3 || (i == coded && !esc)) {
            put_symbol(&c, m + 16);
            m = usac_ac_cum + 17 * ac_model_later(ctx, ++esc);
        }
        put_symbol(&c, m + (a >> esc | b >> esc << 2));
        if (i == coded) break;
        while (esc--) {
            uint32_t ah = a >> (esc + 1), bh = b >> (esc + 1);
            put_symbol(&c, usac_ac_cum + USAC_AC_REF + 4 * (!ah ? 1 : !bh ? 0 : 2)
                           + ((a >> esc & 1) | (b >> esc & 1) << 1));
        }
        uint32_t sum = a + b + 1;
        c3 = c2; c2 = c1; c1 = sum < 15 ? sum : 15;
        row->act[i] = (uint8_t)c1;
    }
    memset(row->act + coded, 1, (size_t)(N / 2 - coded));
    if (!lg) return;
    c.outstanding++;
    put_settled(&c, c.low >= 0x4000);
    for (int i = 0; i < 2 * coded; i++)
        if (x[i]) put(x[i] > 0, 1);
}

/* A frame in the linear-prediction mode: four speech quarters with the given gain
 * index, or one transform block over all of them, x its quantized lines. */
static inline void put_lpd(bool independent, bool after_lpd, int lines, UsacAcRow *row, const int *x, uint32_t gain)
{
    put(0, 3); put(x ? 25 : 0, 5); put(0, 1); put(after_lpd, 1); put(0, 1);
    if (x) {
        put(0, 3); put(gain, 7);
        if (!independent) put(1, 1);
        put_spectrum(row, x, lines, lines, true, true);
    }
    for (int q = 0; q < (x ? 0 : 4); q++) {
        put(0, 2);
        for (int s = 0; s < lines / 256; s++) {
            put(q * 7u, s == 0 || (s == 2 && lines == 1024) ? 9 : 6);
            put(0, 1);
            for (int t = 0; t < 4; t++) put(t * 3u + 1, 5);
            put(gain, 7);
        }
    }
    /* the last set, absolute, then the first and the middle ones the same */
    put(40, 8); put(15, 4); put(0x36, 6);
    if (!after_lpd) { put(1, 1); put(15, 4); put(0x36, 6); }
    if (!x) {
        put(1, 1); put(15, 4); put(0x36, 6);
        put(3, 2);
        put(7, 3); put(15, 4); put(0, 2);
    }
}

/* A channel of a normal frame without scalefactors or tools: one value per band, all
 * bands. indep as in the frame, x the quantized lines. */
static inline void put_plain_channel(int lines, int long_bands, int sequence, uint32_t gain, bool indep, const int *x)
{
    static UsacAcRow row; /* every window starts over */
    bool brief = sequence == EIGHT_SHORT_SEQUENCE;
    int n = brief ? lines / 8 : lines, bands = brief ? (lines == 1024 ? 14 : 12) : long_bands;
    put(gain, 8);
    put((uint32_t)sequence, 2); put(0, 1);
    put((uint32_t)bands, brief ? 4 : 6);
    if (brief) put(0x7f, 7);
    for (int b = 1; b < bands; b++) put_delta(0);
    if (!indep) put(1, 1);
    for (int w = 0; w < lines; w += n) put_spectrum(&row, x + w, n, n, !w, true);
    put(0, 1);
}
#endif
