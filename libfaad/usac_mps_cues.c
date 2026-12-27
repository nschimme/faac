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

/* MPS 212 cue parsing: level, coherence and phase indices of one USAC frame. */
#include "usac_mps.h"
#include "usac_mps_codebooks.h"

#ifndef FAAD_DISABLE_PS

enum { CLD, ICC, IPD };
enum { MODE_DEFAULT, MODE_KEEP, MODE_INTERPOLATE, MODE_CODED, MODE_CARRIED };

static const uint8_t stride_width[4] = { 1, 2, 5, 28 };

static const uint8_t plain_bits[3] = { 5, 3, 4 };
static const uint8_t band_count[7] = { 28, 20, 14, 10, 7, 5, 4 };

/* Per band_count entry. Bits 0..27: this band starts a new coded band.
 * Bits 28..31: default phase band count. */
static const uint32_t band_grid[7] = {
    0xafffffff, 0xa2557fff, 0x72552b75, 0x50445555, 0x30442251, 0x20404111, 0x20400841
};

static bool get_flag(BitReader *bs)
{
    return bits_get(bs, 1);
}

/* Reads a stride code; returns the number of groups it makes. */
static int read_groups(BitReader *bs, int bands)
{
    return (bands - 1) / stride_width[bits_get(bs, 2)] + 1;
}

static int read_symbol(BitReader *bs, int book, unsigned alphabet)
{
    uint8_t rank[MPS_ALPHABET_MAX];
    unsigned leaves = 0;
    unsigned skip = 0; /* subtrees to pass over */
    BitReader tree;

    bits_init(&tree, mps_trees, sizeof(mps_trees));
    tree.byte_pos = mps_book_start[book] >> 3;
    tree.bit_pos = mps_book_start[book] & 7;

    for (;;) {
        if (!bits_get(&tree, 1)) {
            if (skip)
                skip++;
            else
                skip = get_flag(bs);
            continue;
        }

        unsigned left = alphabet - leaves;
        unsigned width = 0;
        while (left >> (width + 1))
            width++;
        unsigned n_short = (2u << width) - left;
        unsigned sym = bits_get(&tree, width);
        if (sym >= n_short)
            sym = sym * 2 + bits_get(&tree, 1) - n_short;

        if (!skip) {
            while (leaves--)
                sym += sym >= rank[leaves];
            return (int)sym;
        }
        rank[leaves++] = (uint8_t)sym;
        skip--;
    }
}

/* Stores value - bias at each of the listed places in v. */
static bool read_grouped(BitReader *bs, unsigned levels, const uint8_t *place, int count,
                         int bias, int *v)
{
    int group = levels == 3 ? 5 : levels == 7 ? 6 : levels == 11 ? 2 : levels == 19 ? 4 : 1;

    for (; count > 0; count -= group, place += group) {
        int n = count < group ? count : group;
        uint32_t range = 1;
        unsigned width = 0;
        for (int i = 0; i < n; i++)
            range *= levels;
        while ((range - 1) >> width)
            width++;

        uint32_t code = bits_get(bs, width);
        if (code >= range)
            return false;
        while (n--) {
            v[place[n]] = (int)(code % levels) - bias;
            code /= levels;
        }
    }
    return true;
}

/* v holds three rows of USAC_MPS_BANDS stored values: set A, set B, and the time
 * reference. Reads A and, if paired, B; ref_ok allows use of the reference. */
static bool read_differential(BitReader *bs, int kind, bool paired, int groups, bool ref_ok,
                              int *v)
{
    bool a_time = (paired || ref_ok) && get_flag(bs);
    bool b_time = paired && (!a_time || ref_ok) && get_flag(bs);
    bool pairs = get_flag(bs);
    bool across = pairs && paired && get_flag(bs);
    bool absolute = across && !(a_time && b_time);
    int step = across ? USAC_MPS_BANDS : 1; /* between the two values of a pair */
    int used = across ? 1 : 2;              /* groups per pair */

    for (int run = 0; run <= (paired && !across); run++) {
        int *row = v + run * USAC_MPS_BANDS;
        bool time = run ? b_time : a_time || (across && b_time);
        int g = 0, size = 0;

        if (pairs)
            while (size < 3 && get_flag(bs))
                size++;

        if (across ? absolute : !time) {
            for (int i = 0; i <= across; i++)
                row[i * USAC_MPS_BANDS] = read_symbol(bs, MPS_BOOK_FIRST + kind,
                                                      kind == CLD ? 31 : 8);
            g = 1;
        }

        if (pairs) {
            if (kind == IPD)
                size = (size + 3) & 3;
            int max = 2 * size + (kind == CLD ? 3 : 1);
            int side = max + 1;
            int book = kind * 16 + (across && kind != IPD) * 8 + time * 4 + size;
            uint8_t escaped[2 * USAC_MPS_BANDS];
            int escapes = 0;

            for (; g + used <= groups; g += used) {
                int sym = read_symbol(bs, book, (unsigned)(side * side + 1));
                if (sym == side * side) {
                    escaped[escapes++] = (uint8_t)g;
                    escaped[escapes++] = (uint8_t)(g + step);
                    continue;
                }
                int a = sym / side + sym % side;
                int b = sym / side - sym % side;
                if (a > max) {
                    a = 2 * max + 1 - a;
                    b = -b;
                }
                int swap = a != b;
                if (kind != IPD && a + b && get_flag(bs)) {
                    a = -a;
                    b = -b;
                }
                swap = swap && get_flag(bs) ? step : 0;
                row[g + swap] = a;
                row[g + step - swap] = b;
            }
            if (!read_grouped(bs, (unsigned)(2 * max + 1), escaped, escapes, max, row))
                return false;
        }
        for (; g < groups; g++) {
            int x = read_symbol(bs, MPS_BOOK_SINGLE + kind * 2 + time, kind == CLD ? 31 : 8);
            row[g] = kind != IPD && x && get_flag(bs) ? -x : x;
        }
    }

    bool from_b = a_time && (!ref_ok || (paired && !b_time && get_flag(bs)));

    for (int i = 0; i <= paired; i++) {
        int s = i ^ from_b;
        int *row = v + s * USAC_MPS_BANDS;
        const int *ref = s ? v : v + (from_b ? 1 : 2) * USAC_MPS_BANDS;

        for (int g = 0; g < groups; g++) {
            int base = g ? row[g - 1] : 0;
            if (s ? b_time : a_time) {
                base = g || !absolute ? ref[g] : 0;
                if (!s && from_b && (g || !absolute))
                    row[g] = -row[g]; /* the difference still runs forward in time */
            }
            row[g] += base;
            if (kind == IPD)
                row[g] &= 7;
        }
    }
    return true;
}

/* Reads one cue kind into the first `bands` entries of each set. History is
 * kept as fine indices: coarse ones survive the round trip unchanged. */
static bool read_kind(BitReader *bs, int kind, int bands, UsacMpsCues *cues,
                      bool independent, UsacMpsState *st, int8_t out[][USAC_MPS_BANDS])
{
    int sets = cues->n_sets;
    bool *was_coarse = cues->coarse_phase; /* phases come last, so theirs remain */
    int mode[USAC_MPS_SETS];
    int8_t *hist = st->hist[kind];
    const int8_t *last = st->ref_zero[kind] ? NULL : hist; /* NULL: all zero */

    for (int i = 0; i < sets; i++)
        mode[i] = (int)bits_get(bs, 2);

    for (int i = 0; i < sets; i++) {
        if (mode[i] == MODE_DEFAULT)
            last = NULL;
        if (mode[i] != MODE_CODED)
            continue;

        int v[3 * USAC_MPS_BANDS];
        int target = i;
        bool paired = get_flag(bs);

        if (paired) {
            do {
                if (++target == sets)
                    return false;
            } while (mode[target] != MODE_CODED);
            mode[target] = MODE_CARRIED;
        }
        int coarse = get_flag(bs);
        was_coarse[i] = was_coarse[target] = coarse;
        int groups = read_groups(bs, bands);
        int offset = kind == CLD ? 15 >> coarse : 0;
        bool low_bits = false;

        if (get_flag(bs)) {
            /* No level count here packs more than one value to a code, and the
             * one unused CLD code fails the range check below. */
            for (int g = 0; g < groups; g++)
                for (int s = 0; s <= paired; s++)
                    v[s * USAC_MPS_BANDS + g] =
                        (int)bits_get(bs, plain_bits[kind] - (unsigned)coarse);
        } else {
            low_bits = kind == IPD && !coarse;
            /* Rounding down puts the narrower groups first. */
            for (int g = 0, b = 0; g < groups; b += (bands + g++) / groups)
                v[2 * USAC_MPS_BANDS + g] =
                    (last ? last[b] / (coarse || kind == IPD ? 2 : 1) : 0) + offset;
            if (!read_differential(bs, kind, paired, groups, i || !independent, v))
                return false;
        }

        for (int s = 0; s <= paired; s++) {
            int8_t *dst = out[s ? target : i];
            for (int g = 0; g < groups; g++) {
                int x = v[s * USAC_MPS_BANDS + g] - offset;
                if (low_bits)
                    x = x * 2 + get_flag(bs);
                if (coarse) {
                    x *= 2;
                    if (kind == CLD)
                        x += x / 14;
                }
                if (x > (kind == ICC ? 7 : 15) || x < (kind == CLD ? -15 : 0))
                    return false;
                for (int k = (bands + g) / groups; k > 0; k--)
                    *dst++ = (int8_t)x;
            }
        }
        last = out[target];
    }
    st->ref_zero[kind] = !last;

    const int8_t *y1 = hist;
    int x1 = 0;
    for (int i = 0; i < sets; i++) {
        if (mode[i] == MODE_DEFAULT)
            was_coarse[i] = false;
        if (mode[i] == MODE_KEEP || mode[i] == MODE_INTERPOLATE) {
            was_coarse[i] = i ? was_coarse[i - 1] : st->coarse_phase;
            int k = i;
            while (k < sets && mode[k] == MODE_INTERPOLATE)
                k++;
            /* Only a coded or default set can differ from the earlier anchor. */
            bool moving = k > i && k < sets && mode[k] != MODE_KEEP;
            const int8_t *y2 = moving ? out[k] : y1;
            int num = cues->slot[i] - x1;
            int den = moving ? cues->slot[k] - x1 : 1;

            for (int b = 0; b < bands; b++) {
                int d = y2[b] - y1[b];
                if (kind == IPD)
                    d += d > 8 ? -16 : d < -8 ? 16 : 0;
                d = y1[b] + d * num / den;
                out[i][b] = (int8_t)(kind == IPD ? d & 15 : d);
            }
        }
        if (mode[i] != MODE_INTERPOLATE) {
            y1 = out[i];
            x1 = cues->slot[i];
        }
    }
    memcpy(hist, out[sets - 1], USAC_MPS_BANDS);
    return true;
}

/* Returns a mask of the n transient slots, coded as a combinatorial rank. */
static uint64_t read_transient_slots(BitReader *bs, int slots, unsigned n)
{
    uint64_t choose[USAC_MPS_SLOTS / 2 + 1] = { 1 }; /* C(k, j) for the current k */
    uint64_t rank = 0, mask = 0;

    for (int k = 0; k < slots; k++)
        for (unsigned j = n; j > 0; j--)
            choose[j] += choose[j - 1];
    for (uint64_t top = choose[n] - 1; top; top >>= 1)
        rank = rank << 1 | get_flag(bs);

    for (int k = slots - 1; k >= 0; k--) {
        for (unsigned j = 1; j <= n; j++)
            choose[j] -= choose[j - 1];
        /* C(k, n) is 0 for n > k, which forces the remaining slots. */
        if (n && rank >= choose[n]) {
            rank -= choose[n--];
            mask |= (uint64_t)1 << k;
        }
    }
    return mask;
}

static void read_temporal_shape(BitReader *bs, int type, int slots, UsacMpsCues *out)
{
    out->shape_on = type && get_flag(bs);
    if (!out->shape_on)
        return;
    if (type == 3) {
        uint64_t mask = read_transient_slots(bs, slots, bits_get(bs, slots == 64 ? 5 : 4) + 1);
        for (int k = 0; k < slots; k++)
            if (mask >> k & 1)
                out->transient[k] = (int8_t)bits_get(bs, 3);
        return;
    }
    unsigned flagged = bits_get(bs, 2);
    for (int ch = 0; ch < 2; ch++) {
        if (!(flagged >> (1 - ch) & 1))
            continue;
        out->shape_ch[ch] = true;
        for (int k = 0; type == 2 && k < slots;) {
            int run = read_symbol(bs, MPS_BOOK_RUNS, MPS_RUN_ALPHABET);
            for (int end = k + run % MPS_RUN_LENGTHS; k <= end && k < slots; k++)
                out->env[ch][k] = (uint8_t)(run / MPS_RUN_LENGTHS);
        }
    }
}

static void expand_bands(int8_t set[][USAC_MPS_BANDS], int sets, int bands, uint32_t grid)
{
    while (sets--) {
        int src = bands - 1;
        /* In place: the source is never above the band being written. */
        for (int b = USAC_MPS_BANDS - 1; b >= 0; b--) {
            set[sets][b] = set[sets][src];
            src -= (int)(grid >> b & 1);
        }
    }
}

static void read_smoothing(BitReader *bs, int bands, uint32_t grid, UsacMpsState *st, UsacMpsCues *out)
{
    for (int i = 0; i < out->n_sets; i++) {
        unsigned mode = bits_get(bs, 2);
        if (mode != 1)
            st->smooth_bands = mode ? 0xfffffff : 0;
        if (mode >= 2)
            st->smooth_time = (uint8_t)bits_get(bs, 2);
        if (mode == 3) {
            int8_t on[1][USAC_MPS_BANDS], *at = on[0];
            int groups = read_groups(bs, bands);
            for (int g = 0; g < groups; g++) {
                int8_t flag = get_flag(bs);
                for (int k = (bands + g) / groups; k > 0; k--)
                    *at++ = flag;
            }
            expand_bands(on, 1, bands, grid);
            for (int b = 0; b < USAC_MPS_BANDS; b++)
                st->smooth_bands ^= (uint32_t)!on[0][b] << b;
        }
        out->smooth_time[i] = st->smooth_time;
        out->smooth_bands[i] = st->smooth_bands;
    }
}

bool usac_mps_read_cues(BitReader *bs, const UsacMpsConfig *cfg, UsacMpsState *st,
                        int slots, bool frame_independent, UsacMpsCues *out)
{
    UsacMpsCues cues;
    UsacMpsState next = *st;
    int bands = cfg->bands;
    uint32_t grid = 0;

    for (int i = 0; i < 7; i++)
        if (band_count[i] == bands)
            grid = band_grid[i];
    int phase_bands = cfg->phase_bands ? cfg->phase_bands - 1 : (int)(grid >> 28);
    if (phase_bands < cfg->res_bands)
        phase_bands = cfg->res_bands;
    if (!grid || (slots != 32 && slots != 64) || cfg->temp_shape > 3 ||
        (cfg->phase && phase_bands > bands))
        return false;

    memset(&cues, 0, sizeof(cues));
    memset(cues.transient, -1, sizeof(cues.transient));

    bool explicit_slots = cfg->high_rate && get_flag(bs);
    int sets = cfg->high_rate ? (int)bits_get(bs, 3) + 1 : 1;
    cues.n_sets = (uint8_t)sets;
    for (int i = 0; i < sets; i++) {
        if (explicit_slots) {
            cues.slot[i] = (uint8_t)bits_get(bs, slots == 64 ? 6 : 5);
            if (i && cues.slot[i] <= cues.slot[i - 1])
                return false;
        } else {
            cues.slot[i] = (uint8_t)((slots * (i + 1) + sets - 1) / sets - 1);
        }
    }

    bool independent = frame_independent || get_flag(bs);

    for (int kind = CLD; kind <= IPD; kind++) {
        int8_t (*set)[USAC_MPS_BANDS] = kind == CLD ? cues.cld : kind == ICC ? cues.icc : cues.ipd;
        int coded = bands;

        if (kind == IPD) {
            cues.has_ipd = cfg->phase && get_flag(bs);
            if (!cues.has_ipd) {
                memset(next.hist[IPD], 0, sizeof(next.hist[IPD]));
                memset(cues.coarse_phase, 0, sizeof(cues.coarse_phase));
                break;
            }
            cues.phase_smooth = get_flag(bs);
            coded = phase_bands;
        }
        if (!read_kind(bs, kind, coded, &cues, independent, &next, set))
            return false;
        expand_bands(set, sets, bands, grid);
    }

    if (cfg->high_rate)
        read_smoothing(bs, bands, grid, &next, &cues);
    read_temporal_shape(bs, cfg->temp_shape, slots, &cues);
    if (bs->overread)
        return false;

    next.coarse_phase = cues.coarse_phase[sets - 1];
    *out = cues;
    *st = next;
    return true;
}
#endif
