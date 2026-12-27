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

/* Arithmetic decoder for USAC spectra. */
#include "usac_ac.h"

#ifndef FAAD_DISABLE_USAC

/* win holds the spec's value - low in its top 16 bits with the unread
 * bitstream right behind, so a renormalization is one shift of win. */
typedef struct {
    uint64_t win;
    uint32_t low, range;
    int have;               /* bits loaded into win */
    const uint8_t *buf;
    uint32_t len;
    uint64_t next;          /* byte to load next, may run past len */
} Decoder;

/* Leaves at least 32 bits; zeros follow the end of the data. */
static inline void refill(Decoder *d)
{
    if (d->have < 32) {
        uint32_t v = 0;
        if (d->next + 4 <= d->len) {
            v = read_u32_be(d->buf + d->next);
        } else {
            int i;
            for (i = 0; i < 4; i++)
                v = v << 8 | (d->next + (unsigned)i < d->len ? d->buf[d->next + (unsigned)i] : 0u);
        }
        d->win |= (uint64_t)v << (32 - d->have);
        d->have += 32;
        d->next += 4;
    }
}

static inline void seek(Decoder *d, uint64_t bit)
{
    d->next = bit >> 3;
    d->win = 0;
    d->have = 0;
    refill(d);
    d->win <<= bit & 7;
    d->have -= (int)(bit & 7);
    refill(d);
}

static inline uint64_t position(const Decoder *d)
{
    return d->next * 8 - (uint64_t)d->have;
}

/* The spec's division turned around: the symbol is the first one with
 * range * m[s + 1] < (value - low + 1) << 14. Branching on every step beats a
 * branchless search, as the next symbol need not wait for the outcome. */
static inline uint32_t get_symbol(Decoder *d, const uint16_t *m)
{
    uint32_t t = ((uint32_t)(d->win >> 48) + 1) << 14;
    uint32_t hi = d->range << 14, lo, low, s = 0;
    int e, n;

    while ((lo = d->range * (m[s + 1] & 0x3fffu)) >= t) {
        hi = lo;
        s++;
    }
    lo >>= 14;
    hi >>= 14;
    low = d->low + lo;
    n = ac_doublings(low, d->low + hi - 1, &e);
    d->low = low << n & (e ? 0x7fff : 0xffff);
    d->range = (hi - lo) << n;
    d->win = (d->win - ((uint64_t)lo << 48)) << n;
    d->have -= n;
    refill(d);
    return s;
}

int usac_ac_decode(BitReader *bs, UsacAcRow *row, int lg, int N, bool reset, int *x)
{
    Decoder d;
    uint8_t *act = row->act;
    uint32_t prev, c1 = 0, c2 = 0, c3 = 0;
    uint64_t pos, end;
    int i, pairs = lg >> 1, coded;

    if (N < 4 || N > 1024 || (N & 3) || lg < 0 || lg > N || (lg & 3))
        return -1;
    ac_row_begin(row, N, reset);
    if (lg == 0) {
        memset(act, 1, (size_t)(N >> 1));
        memset(x, 0, (size_t)N * sizeof *x);
        return 0;
    }

    end = (uint64_t)bs->len * 8;
    d.buf = bs->buffer;
    d.len = bs->len;
    d.low = 0;
    d.range = 65536;
    seek(&d, (uint64_t)bs->byte_pos * 8 + bs->bit_pos);
    prev = (uint32_t)act[0] << 8;

    for (i = 0; i < pairs; i++) {
        uint32_t ctx, a, b, sum, s;
        int esc = 0;

        prev = prev >> 4 | (uint32_t)act[i + 1] << 8;
        ctx = prev << 4 | c1 | (uint32_t)((i > 3) & (c1 + c2 + c3 < 5)) << 16;
        for (;;) {
            int m = esc ? ac_model_later(ctx, esc) : usac_ac_run[ac_run_first(ctx)] & 63;
            s = get_symbol(&d, usac_ac_cum + 17 * m);
            if (s != 16)
                break;
            /* zeros past the end decode as escapes forever */
            if (position(&d) + 2 > end)
                goto fail;
            esc++;
        }
        a = s & 3;
        b = s >> 2;
        if (esc) {
            if (s == 0)
                break;
            /* 1 << 13 is out of range already */
            if (esc > 12)
                goto fail;
            do {
                s = get_symbol(&d, usac_ac_cum + USAC_AC_REF + 4 * (!a ? 1 : !b ? 0 : 2));
                a = a << 1 | (s & 1);
                b = b << 1 | s >> 1;
            } while (--esc);
            if ((a | b) > 8191)
                goto fail;
        }
        x[2 * i] = (int)a;
        x[2 * i + 1] = (int)b;
        sum = a + b + 1;
        c3 = c2;
        c2 = c1;
        c1 = sum < 15 ? sum : 15;
        act[i] = (uint8_t)c1;
    }
    coded = i;
    memset(act + coded, 1, (size_t)((N >> 1) - coded));
    memset(x + 2 * coded, 0, (size_t)(N - 2 * coded) * sizeof *x);

    /* 14 of the 16 bits in the value are not part of the codeword */
    seek(&d, position(&d) + 2);
    for (i = 0; i < 2 * coded; i++) {
        int coded_line = x[i] != 0, flip = (int)(d.win >> 63) - 1;
        x[i] = (x[i] ^ flip) - flip;
        d.win <<= coded_line;
        d.have -= coded_line;
        if ((i & 31) == 31)
            refill(&d);
    }
    pos = position(&d);
    if (pos <= end) {
        bs->byte_pos = (uint32_t)(pos >> 3);
        bs->bit_pos = (uint32_t)pos & 7;
        return 0;
    }
fail:
    memset(act, 1, (size_t)(N >> 1));
    memset(x, 0, (size_t)N * sizeof *x);
    bs->byte_pos = bs->len;
    bs->bit_pos = 0;
    bs->overread = true;
    return -1;
}
#endif
