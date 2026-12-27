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

/* Arithmetic coder of USAC spectra. */

#include <stdlib.h>
#include <string.h>

#include "coder.h"
#include "usac_ac.h"
#include "util.h"

#if FAAC_ENCODER_USAC

/* Symbols wait here as offsets into usac_ac_cum: the coder's serial arithmetic
 * then runs in a loop of its own, free of the mispredictions of the pairs. */
enum {
    QUEUE_FLUSH = 512,      /* a flushed queue takes the zero tail of a window */
    PAIR_MAX = 64           /* |x| < 2^31 takes 29 escapes and refinements */
};

typedef struct {
    BitAccumulator *bits;
    uint64_t acc;   /* bits not yet settled, and below them 16 bits of low */
    uint64_t range; /* of the interval, times 65536 */
    int pending;    /* unsettled bits */
    uint32_t held;  /* ones behind the first of them, which a carry would turn */
} Coder;

static void emit(BitAccumulator *bits, uint32_t value, int n)
{
    AccumPutBits(bits, value, n);
}

/* Moves settled bits out, leaving at most 31 pending. */
static void drain(Coder *c)
{
    /* A carry changes all up to the lowest zero; without one the codeword has
     * only had ones so far and there is no carry to come. */
    uint32_t zeros = ~(uint32_t)(c->acc >> 16);
    int open = zeros ? 32 - faac_clz32(zeros & (0u - zeros)) : 33, n;
    while (open > 32 && c->acc >> (15 + open) & 1)
        open++;
    n = open > c->pending ? c->pending : c->pending - open;
    n = n > 32 ? 32 : n;
    if (n > 0) {
        uint32_t bits = (uint32_t)(c->acc >> (16 + c->pending - n));
        c->pending -= n;
        if (c->held) {
            /* the held ones went in behind what is now the first bit */
            uint32_t first = bits >> --n & 1;
            emit(c->bits, first, 1);
            for (; c->held; c->held--)
                emit(c->bits, !first, 1);
        }
        emit(c->bits, bits, n);
    }
    if (c->pending > 31) {
        c->held += (uint32_t)c->pending - 8;
        c->pending = 8;
        c->acc = (c->acc & 0xffff) | 0x7f0000;
    }
    c->acc &= ((uint64_t)1 << (16 + c->pending)) - 1;
}

/* Narrows to the symbol at m and rescales; returns the number of doublings.
 *
 * The spec doubles while the interval fits a half or the middle half, that is
 * two neighboring quarters. This doubles range to more than a half and takes
 * the last step back if the interval did not fit before it; whole halves in
 * low, and with them the bits already out, make no difference.
 *
 * Each symbol waits for the range of the one before, so what leads there is
 * kept short: range is scaled by 65536, which spares it two shifts, and the
 * fit is tested on multiples of 1 << n, where range - 1 may round down. */
static inline int narrow(Coder *c, uint32_t symbol)
{
    const uint16_t *m = usac_ac_cum + symbol;
    uint32_t next = (uint32_t)((c->range * (m[1] & 0x3fffu) + (1u << 30)) >> 30); /* low + 1 */
    uint32_t less = (uint32_t)(c->range * m[0] >> 30) - next; /* range - 1 */
    int n = less ? faac_clz32(less) : 32;
    uint64_t low = c->acc + next - 1;
    uint32_t inHalf = (uint32_t)(low << 1) << (n & 31);
    int back = (int)((inHalf + ((uint64_t)(less << 1) << n)) >> 33);

    c->range = (uint64_t)(less + 1) << n >> back;
    n -= 16 + back;
    c->acc = low << n;
    return n;
}

static void code(Coder *coder, const uint16_t *queue, int count)
{
    Coder c = *coder;

    for (int i = 0; i < count; i++) {
        c.pending += narrow(&c, queue[i]);
        if (c.pending >= 32) {
            *coder = c;
            drain(coder);
            c = *coder;
        }
    }
    *coder = c;
}

/* Bits the symbol adds to the finished codeword, held ones included. */
static int cost(Coder *c, uint32_t symbol)
{
    return narrow(c, symbol);
}

static uint32_t model_later(uint32_t ctx, int j)
{
    return (uint32_t)ac_model_later(ctx, j) * 17u;
}

/* Models of the contexts without an activity above 3, nearly all in quiet
 * windows: two bits of each activity, then bit 16. */
static const uint8_t quiet[512] = {
    1, 4, 52, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58,
    58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58,
    58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 58, 3, 5, 6, 26, 26, 27, 29, 43, 48, 27, 29,
    51, 51, 51, 51, 51, 2, 44, 45, 37, 63, 42, 45, 44, 44, 45, 30, 56, 56, 56, 56, 56, 42, 45, 30, 41, 45, 30, 60, 45, 45, 30, 54,
    31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 49, 48, 48, 48, 48, 48, 44, 45, 63, 63, 42, 45, 42, 42, 42, 30,
    4, 63, 63, 63, 63, 63, 42, 30, 42, 42, 45, 30, 42, 42, 30, 60, 33, 33, 33, 33, 33, 45, 30, 60, 37, 45, 30, 60, 31, 45, 60, 8,
    43, 43, 43, 43, 43, 43, 43, 43, 43, 43, 43, 43, 43, 43, 43, 43, 48, 2, 2, 2, 2, 2, 42, 30, 31, 44, 45, 30, 18, 42, 30, 60,
    7, 42, 42, 42, 42, 42, 45, 60, 34, 45, 30, 60, 31, 45, 60, 60, 57, 57, 57, 57, 57, 7, 60, 8, 19, 30, 60, 8, 31, 30, 60, 8,
    49, 49, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 62, 58, 58, 58, 3, 58, 58, 58, 26, 5, 5,
    5, 5, 5, 5, 5, 26, 5, 5, 5, 48, 27, 27, 27, 48, 29, 29, 51, 51, 51, 51, 51, 2, 6, 6, 6, 2, 53, 53, 53, 2, 53, 53,
    36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 36, 3, 5, 5, 5, 26, 27, 27, 27, 48, 44, 44,
    44, 44, 44, 44, 44, 48, 44, 44, 44, 48, 44, 44, 44, 2, 6, 6, 6, 6, 6, 6, 6, 4, 52, 52, 52, 4, 30, 30, 30, 4, 52, 52,
    28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 26, 44, 44, 44, 48, 44, 2, 2, 2, 42, 2,
    2, 2, 2, 2, 2, 2, 42, 2, 2, 2, 45, 63, 63, 63, 45, 4, 4, 4, 4, 4, 4, 4, 7, 4, 4, 4, 52, 4, 4, 4, 52, 52,
};

/* Spectra are noise to a branch predictor, so this takes a fixed number of
 * steps. A page has up to 46 runs, and begins in the last one before them. */
static inline uint32_t model_first(uint32_t ctx)
{
    int at = ac_page(ctx >> 8) - 1, last = ac_page((ctx >> 8) + 1) - 1;
    uint32_t key = (ctx & 255) << 8 | 255;

    if (!(ctx & 0xcccc)) {
        uint32_t near = ctx | ctx >> 2;
        return quiet[(near & 15) | (near >> 4 & 0xf0) | ctx >> 16 << 8] * 17u;
    }
    for (int step = 32; step; step >>= 1)
        at += step & -((at + step <= last) & (usac_ac_run[at + step] <= key));
    return (usac_ac_run[at] & 63) * 17u;
}

/* Context state while walking the pairs of a window. */
typedef struct {
    uint8_t *act;           /* previous row from the current pair on, new row behind */
    uint32_t prev;          /* previous row: i - 1, i, i + 1 from the low nibble up */
    uint32_t c1, c2, c3;    /* new row: i - 1, i - 2, i - 3 */
} Walk;

static inline uint32_t context(Walk *k, int i)
{
    k->prev = k->prev >> 4 | (uint32_t)k->act[i + 1] << 8;
    return k->prev << 4 | k->c1 | (uint32_t)((i > 3) & (k->c1 + k->c2 + k->c3 < 5)) << 16;
}

static inline void walked(Walk *k, int i, uint32_t activity)
{
    k->act[i] = (uint8_t)activity;
    k->c3 = k->c2;
    k->c2 = k->c1;
    k->c1 = activity;
}

/* Queues what codes the zero pairs i .. pairs - 1: the zeros themselves, or the
 * early end if that takes no more bits. */
static int zero_tail(const Coder *coder, Walk *k, int i, int pairs, uint16_t *queue)
{
    uint32_t ctx = context(k, i), first = model_first(ctx), stop = model_later(ctx, 1), m = first;
    Coder c = *coder;
    int n = 0, spare = cost(&c, first + 16);

    spare += cost(&c, stop);
    c = *coder;
    while ((spare -= cost(&c, m)) > 0) {
        queue[n++] = (uint16_t)m;
        walked(k, i, 1);
        if (++i == pairs)
            return n;
        m = model_first(context(k, i));
    }
    queue[0] = (uint16_t)(first + 16);
    queue[1] = (uint16_t)stop;
    return 2;
}

int UsacCodeMagnitudes(BitStream *bs, UsacAcRow *row, const int *x, int lg, int N, bool reset)
{
    uint16_t queue[QUEUE_FLUSH + PAIR_MAX];
    int pairs = lg >> 1, coded = pairs, count = 0;
    BitAccumulator bits;
    Coder c = {&bits, 0, (uint64_t)1 << 32, 0, 0};
    Walk k = {row->act, 0, 0, 0, 0};

    ac_row_begin(row, N, reset);
    if (lg == 0) {
        memset(row->act, 1, (size_t)(N >> 1));
        return 0;
    }
    AccumBegin(&bits, bs);
    k.prev = (uint32_t)k.act[0] << 8;
    while (coded > 0 && !(x[2 * coded - 2] | x[2 * coded - 1]))
        coded--;

    for (int i = 0; i < coded; i++) {
        uint32_t a = (uint32_t)abs(x[2 * i]), b = (uint32_t)abs(x[2 * i + 1]), ctx = context(&k, i);
        uint32_t m = model_first(ctx);
        int esc = 0;

        while ((a | b) >> esc > 3) {
            queue[count++] = (uint16_t)(m + 16);
            m = model_later(ctx, ++esc);
        }
        queue[count++] = (uint16_t)(m + (a >> esc | b >> esc << 2));
        /* refinements run from the high bit down */
        while (esc--)
            queue[count++] = (uint16_t)(USAC_AC_REF + 4 * (!(a >> (esc + 1)) ? 1 : !(b >> (esc + 1)) ? 0 : 2)
                                        + ((a >> esc & 1) | (b >> esc & 1) << 1));
        if (count >= QUEUE_FLUSH) {
            code(&c, queue, count);
            count = 0;
        }
        walked(&k, i, min(a + b + 1, 15u));
    }
    /* Filled up to count, which the checker does not follow. */
    // cppcheck-suppress uninitvar
    code(&c, queue, count);
    if (coded < pairs)
        code(&c, queue, zero_tail(&c, &k, coded, pairs, queue));
    memset(row->act + coded, 1, (size_t)((N >> 1) - coded));

    /* the spec's closing bits, 01 or 10 at the top of low, and a zero that
     * settles them */
    c.acc = (c.acc + 0x4000) >> 14 << 17;
    c.pending += 3;
    while (c.pending > 1)
        drain(&c);
    AccumEnd(&bits);
    return 2 * coded;
}

void UsacCodeSigns(BitStream *bs, const int *x, int lg)
{
    BitAccumulator bits;

    AccumBegin(&bits, bs);
    for (int i = 0; i < lg;) {
        uint32_t signs = 0;
        int n = 0;
        for (int stop = min(i + 32, lg); i < stop; i += 2) {
            int next = x[i + 1] != 0, both = (x[i] != 0) + next;
            signs = signs << both | (uint32_t)(x[i] > 0) << next | (x[i + 1] > 0);
            n += both;
        }
        emit(&bits, signs, n);
    }
    AccumEnd(&bits);
}

void UsacCodeSpectrum(BitStream *bs, UsacAcRow *row, const int *x, int lg, int N, bool reset)
{
    UsacCodeSigns(bs, x, UsacCodeMagnitudes(bs, row, x, lg, N, reset));
}

#endif
