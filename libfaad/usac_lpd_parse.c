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

/* Bitstream side of the linear-prediction mode of USAC. */
#include "usac_lpd.h"
#include "usac_lpd_tables.h"

#ifndef FAAD_DISABLE_USAC

#define MAX_BOOK 36
#define HALF_RATE 6400.0f
#define MIN_GAP 50.0f

static int unary(BitReader *bs)
{
    int n = 0;
    while (n <= MAX_BOOK && bits_get(bs, 1))
        n++;
    return n;
}

/* Distinct arrangements of a vector with these run lengths. */
static int arrangements(const uint8_t *count, int runs)
{
    static const uint16_t fact[9] = { 1, 1, 2, 6, 24, 120, 720, 5040, 40320 };
    int i, left = 0, div = 1;
    for (i = 0; i < runs; i++) {
        left += count[i];
        div *= fact[count[i]];
    }
    return fact[left] / div;
}

/* The leader's equal magnitudes form at most 4 runs. Within one only the number
 * of negatives is free, so the sign patterns in ascending order are those
 * numbers counting up, the last run fastest. */
static void base_vector(int book, int index, int *y)
{
    const uint16_t *first = usac_lpd_leader_first;
    const uint8_t *lead;
    uint8_t size[4], count[8] = { 0 };
    int8_t value[8];
    int at = 0, end = USAC_LPD_LEADERS3, runs = 0, i, k, ways;

    if (book == 4) {
        at = end;
        end += USAC_LPD_LEADERS4;
    }
    while (at + 1 < end && first[at + 1] <= index)
        at++;
    index -= first[at];
    lead = usac_lpd_leader[at];

    for (i = 0; i < 8; i = k) {
        for (k = i; k < 8 && lead[k] == lead[i]; k++)
            ;
        value[2 * runs] = (int8_t)lead[i];
        value[2 * runs + 1] = (int8_t)-lead[i];
        size[runs] = count[2 * runs] = (uint8_t)(k - i);
        runs++;
    }
    for (;;) {
        int sum = 0;
        for (i = 0; i < 2 * runs; i++)
            sum += value[i] * count[i];
        ways = arrangements(count, 2 * runs);
        if (!(sum & 3)) {
            if (index < ways)
                break;
            index -= ways;
        }
        for (i = runs - 1; i > 0 && (value[2 * i] == 0 || count[2 * i] == 0); i--) {
            count[2 * i] = size[i];
            count[2 * i + 1] = 0;
        }
        if (count[2 * i] == 0)
            break;
        count[2 * i]--;
        count[2 * i + 1]++;
    }
    for (i = 0; i < 8; i++) {
        for (k = 0; k < 2 * runs - 1; k++) {
            int own = ways * count[k] / (8 - i);
            if (index < own)
                break;
            index -= own;
        }
        y[i] = value[k];
        ways = ways * count[k] / (8 - i);
        if (count[k])
            count[k]--;
    }
}

/* Point of 2^r times the lattice's even half nearest to w; returns the squared
 * distance. */
static int64_t nearest_even(const int *w, int r, int *v)
{
    int i, worst = 0, sum = 0, m = 1 << r;
    int64_t dist = 0, off[8];

    for (i = 0; i < 8; i++) {
        int a = (((w[i] < 0 ? -w[i] : w[i]) + m) >> (r + 1)) * 2 * m;
        v[i] = w[i] < 0 ? -a : a;
        off[i] = w[i] - v[i];
        sum += v[i] / m;
        if ((off[i] < 0 ? -off[i] : off[i]) > (off[worst] < 0 ? -off[worst] : off[worst]))
            worst = i;
    }
    if (sum & 3) {
        int step = off[worst] >= 0 ? 2 * m : -2 * m;
        v[worst] += step;
        off[worst] -= step;
    }
    for (i = 0; i < 8; i++)
        dist += off[i] * off[i];
    return dist;
}

static void lattice_vector(BitReader *bs, int book, int16_t *out)
{
    int y[8], w[8], even[8], odd[8], k[8], i, r = 0;
    int64_t dist;
    bool pick_even;

    if (book == 0) {
        memset(out, 0, 8 * sizeof *out);
        return;
    }
    if (book > 4) {
        r = (book - 3) >> 1;
        book -= 2 * r;
    }
    base_vector(book, (int)bits_get(bs, 4 * (uint32_t)book), y);
    if (r) {
        int m = 1 << r;
        for (i = 0; i < 8; i++)
            k[i] = (int)bits_get(bs, (uint32_t)r);
        w[0] = k[7] + 4 * k[0];
        for (i = 1; i < 7; i++) {
            w[i] = k[7] + 2 * k[i];
            w[0] += 2 * k[i];
        }
        w[7] = k[7];
        for (i = 0; i < 8; i++)
            y[i] = y[i] * m + w[i];
        w[0] -= 2;
        dist = nearest_even(w, r, even);
        for (i = 0; i < 8; i++)
            w[i] -= m;
        pick_even = dist < nearest_even(w, r, odd);
        for (i = 0; i < 8; i++)
            y[i] -= pick_even ? even[i] : odd[i] + m;
    }
    for (i = 0; i < 8; i++)
        out[i] = (int16_t)(y[i] > INT16_MAX ? INT16_MAX : y[i] < INT16_MIN ? INT16_MIN : y[i]);
}

static int alias_lines(BitReader *bs, int count, int16_t *line)
{
    int i;
    for (i = 0; i < count; i += 8) {
        int u = unary(bs);
        if (u >= MAX_BOOK)
            return -1;
        lattice_vector(bs, u ? u + 1 : 0, line + i);
    }
    return bs->overread ? -1 : 0;
}

int usac_lpd_parse_alias(BitReader *bs, int n, bool brief, UsacLpdAlias *a)
{
    a->gain = (uint8_t)bits_get(bs, 7);
    return alias_lines(bs, brief ? n / 16 : n / 8, a->line);
}

enum { CODE_A, CODE_B, CODE_C };

/* Reads one set relative to base, or absolute if base is NULL. */
static int freq_set(BitReader *bs, const float *base, float weight, int code, float *set)
{
    int book[2], i;
    int16_t res[16];
    float below = 0, gap, prev_gap;

    if (!base) {
        const uint16_t *row = usac_lpd_freq[bits_get(bs, 8)];
        for (i = 0; i < 16; i++)
            set[i] = USAC_LPD_FREQ_UNIT * (float)row[i];
    } else {
        memmove(set, base, 16 * sizeof *set);
    }

    if (code == CODE_C) {
        for (i = 0; i < 2; i++) {
            int u = unary(bs);
            book[i] = u ? u + 1 : 0;
        }
    } else {
        book[0] = (int)bits_get(bs, 2) + 2;
        book[1] = (int)bits_get(bs, 2) + 2;
        for (i = 0; i < 2; i++)
            if (book[i] == 5) {
                int u = unary(bs);
                if (code == CODE_A && u < 3)
                    book[i] = u == 2 ? 0 : 5 + u;
                else
                    book[i] = u ? u + 4 : 0;
            }
    }
    for (i = 0; i < 2; i++) {
        if (book[i] > MAX_BOOK)
            return -1;
        lattice_vector(bs, book[i], res + 8 * i);
    }

    prev_gap = set[0];
    for (i = 0; i < 16; i++) {
        float at = set[i];
        gap = (i < 15 ? set[i + 1] : HALF_RATE) - at;
        /* a base pushed past the end by spacing would give a negative last gap */
        at += weight / 400 * sqrtf(prev_gap * (gap > 0 ? gap : 0)) * (float)res[i];
        prev_gap = gap;
        below += MIN_GAP;
        if (at > below)
            below = at;
        set[i] = below;
    }
    if (!base) {
        float above = HALF_RATE;
        for (i = 15; i >= 0; i--) {
            above -= MIN_GAP;
            if (set[i] < above)
                above = set[i];
            set[i] = above;
        }
    }
    return 0;
}

static int all_sets(BitReader *bs, UsacLpdFrame *f)
{
    float (*set)[16] = f->set;
    float mean[16];
    int i;

    if (freq_set(bs, NULL, 60, CODE_A, set[4]))
        return -1;
    f->has_start_set = !f->continues;
    if (f->has_start_set) {
        bool rel = bits_get(bs, 1);
        if (freq_set(bs, rel ? set[4] : NULL, rel ? 63 : 60, CODE_A, set[0]))
            return -1;
    }
    if (f->span[0] < 4) {
        bool rel = bits_get(bs, 1);
        if (freq_set(bs, rel ? set[4] : NULL, rel ? 63 : 60, CODE_A, set[2]))
            return -1;
    }
    f->mean_set1 = false;
    if (f->span[0] < 2) {
        int bad = 0;
        if (!bits_get(bs, 1))
            bad = freq_set(bs, set[2], 64, CODE_B, set[1]);
        else if (!bits_get(bs, 1))
            bad = freq_set(bs, NULL, 60, CODE_A, set[1]);
        else
            f->mean_set1 = true;
        if (bad)
            return -1;
    }
    if (f->span[0] < 4 && f->span[2] < 2) {
        if (!bits_get(bs, 1)) {
            for (i = 0; i < 16; i++)
                mean[i] = 0.5f * (set[2][i] + set[4][i]);
            return freq_set(bs, mean, 65, CODE_C, set[3]);
        }
        if (!bits_get(bs, 1))
            return freq_set(bs, NULL, 60, CODE_A, set[3]);
        return freq_set(bs, set[bits_get(bs, 1) ? 4 : 2], 64, CODE_B, set[3]);
    }
    return 0;
}

static void speech_data(BitReader *bs, UsacLpdFrame *f, int q, int subframes)
{
    static const uint8_t width[8][8] = {
        { 5, 5, 5, 5 }, { 9, 9, 5, 5 }, { 9, 9, 9, 9 }, { 13, 13, 9, 9 }, { 13, 13, 13, 13 },
        { 2, 2, 2, 2, 14, 14, 14, 14 }, { 1, 5, 1, 5 }, { 1, 5, 5, 5 },
    };
    int i, k;

    f->energy[q] = (uint8_t)bits_get(bs, 2);
    for (i = 0; i < subframes; i++) {
        UsacLpdSubframe *sf = &f->sub[q][i];
        sf->lag = (uint16_t)bits_get(bs, i == 0 || (i == 2 && subframes == 4) ? 9 : 6);
        sf->smooth = !bits_get(bs, 1);
        memset(sf->pulses, 0, sizeof sf->pulses);
        for (k = 0; k < 8; k++) {
            uint32_t w = width[f->pulse_mode][k];
            sf->pulses[k & 3] = (uint16_t)((uint32_t)sf->pulses[k & 3] << w | bits_get(bs, w));
        }
        sf->gain = (uint8_t)bits_get(bs, 7);
    }
}

int usac_lpd_parse(BitReader *bs, int n, bool independent, UsacAcRow *row, int *lines, UsacLpdFrame *f)
{
    int v, q, used = 0, i;
    bool has_alias, first_block = true, was_block = false;

    f->pulse_mode = (uint8_t)bits_get(bs, 3);
    v = (int)bits_get(bs, 5);
    if (v > 25)
        return -1;
    memset(f->span, 0, sizeof f->span);
    if (v < 16) {
        for (q = 0; q < 4; q++)
            f->span[q] = v >> q & 1;
    } else if (v < 24) {
        int pair = v < 20 ? 0 : 2; /* where the two-quarter block is */
        f->span[pair] = 2;
        f->span[2 - pair] = v & 1;
        f->span[3 - pair] = v >> 1 & 1;
    } else {
        f->span[0] = v == 24 ? 2 : 4;
        f->span[2] = v == 24 ? 2 : 0;
    }
    f->post_filter = bits_get(bs, 1);
    f->continues = bits_get(bs, 1);
    has_alias = bits_get(bs, 1);
    f->start_brief = false;
    f->start_gain = 0;

    for (q = 0; q < 4; q += f->span[q] ? f->span[q] : 1) {
        bool block = f->span[q] != 0;
        f->alias[q] = -1;
        if (q ? block != was_block : f->continues && has_alias) {
            f->alias[q] = (int16_t)used;
            if (alias_lines(bs, n / 8, f->line + used))
                return -1;
            used += n / 8;
        }
        was_block = block;
        if (!block) {
            speech_data(bs, f, q, n / 256);
        } else {
            int m = f->span[q] * (n / 4);
            bool reset = false;

            f->noise[q] = (uint8_t)bits_get(bs, 3);
            f->gain[q] = (uint8_t)bits_get(bs, 7);
            if (first_block)
                reset = independent || bits_get(bs, 1);
            first_block = false;
            if (usac_ac_decode(bs, row, m, m, reset, lines))
                return -1;
            f->lines[q] = (int16_t)used;
            for (i = 0; i < m; i++)
                f->line[used + i] = (int16_t)lines[i];
            used += m;
        }
        if (bs->overread)
            return -1;
    }

    if (all_sets(bs, f))
        return -1;
    if (!f->continues && has_alias) {
        f->start_brief = bits_get(bs, 1);
        f->start_gain = (uint8_t)bits_get(bs, 7);
        f->alias[0] = (int16_t)used;
        if (alias_lines(bs, f->start_brief ? n / 16 : n / 8, f->line + used))
            return -1;
    }
    return bs->overread ? -1 : 0;
}
#endif
