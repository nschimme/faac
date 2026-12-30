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
/* Speech frames of USAC: linear prediction, then a pitch codebook and pulses, or
 * a transform. */

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "filtbank.h"
#include "frame.h"
#include "speech_tables.h"
#include "usac_lpd.h"
#include "usac_lpd_dsp.h"
#include "usac_lpd_tables.h"
#include "util.h"

#if FAAC_ENCODER_USAC

enum { SUBFRAMES = 4, QUARTERS = 4, QUARTER = SUB * SUBFRAMES };
_Static_assert(SLOPE == USAC_SPEECH_SLOPE / 2, "a slope reaches both ways");
_Static_assert(USAC_SPEECH_PAST % BLOCK == 0, "filters write whole blocks");
/* A speech frame starts and ends halfway between two transform frames. */
enum { BEFORE = FRAME_LEN / 2 };
enum { WINDOW = USAC_SPEECH_WINDOW, GRID = USAC_SPEECH_GRID };

/* Most of this runs for a few streams only and is kept small. What takes the
 * time is in a few loops, in usac_lpd_dsp.c. */

#define DECODER_WEIGHT 0.92f
#define WEIGHT 0.96f /* the encoder's own choice */
#define HALF_RATE 6400.0f
#define MIN_GAP 50.0f

/* ---- lattice vectors ---- */

static int find_leader(const int *y)
{
    uint8_t a[8];
    int k;

    for (int i = 0; i < 8; i++) {
        int v = abs(y[i]);
        for (k = i; k > 0 && a[k - 1] < v; k--)
            a[k] = a[k - 1];
        a[k] = (uint8_t)v;
    }
    for (k = 0; k < USAC_LPD_LEADERS3 + USAC_LPD_LEADERS4; k++)
        if (!memcmp(usac_lpd_leader[k], a, sizeof(a)))
            return k;
    return -1;
}

/* Distinct arrangements of a vector with these counts of equal values. */
static int arrangements(const int *count, int kinds)
{
    static const uint16_t fact[9] = { 1, 1, 2, 6, 24, 120, 720, 5040, 40320 };
    int left = 0, div = 1;
    for (int i = 0; i < kinds; i++) {
        left += count[i];
        div *= fact[count[i]];
    }
    return fact[left] / div;
}

/* Index of a vector that is an arrangement of a leader with signs. Within a run
 * of equal magnitudes only the number of negatives matters, so the sign patterns
 * before it are those numbers counting up, the last run fastest. */
static uint32_t base_index(const int *y, int at)
{
    const uint8_t *lead = usac_lpd_leader[at];
    uint32_t index = usac_lpd_leader_first[at];
    int value[8], count[8] = {0}, own[8] = {0}, size[4], runs = 0;

    for (int i = 0, k; i < 8; i = k) {
        for (k = i; k < 8 && lead[k] == lead[i]; k++)
            ;
        value[2 * runs] = lead[i];
        value[2 * runs + 1] = -(int)lead[i];
        size[runs] = count[2 * runs] = k - i;
        runs++;
    }
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 2 * runs; k++)
            if (y[i] == value[k]) {
                own[k]++;
                break;
            }
    while (memcmp(count, own, (size_t)(2 * runs) * sizeof(*count))) {
        int sum = 0, i;
        for (i = 0; i < 2 * runs; i++)
            sum += value[i] * count[i];
        if (!(sum & 3))
            index += (uint32_t)arrangements(count, 2 * runs);
        for (i = runs - 1; i > 0 && (value[2 * i] == 0 || count[2 * i] == 0); i--) {
            count[2 * i] = size[i];
            count[2 * i + 1] = 0;
        }
        count[2 * i]--;
        count[2 * i + 1]++;
    }
    int ways = arrangements(count, 2 * runs);
    for (int i = 0; i < 8; i++) {
        int k = 0;
        for (; y[i] != value[k] || !count[k]; k++)
            index += (uint32_t)(ways * count[k] / (8 - i));
        ways = ways * count[k] / (8 - i);
        count[k]--;
    }
    return index;
}

typedef struct {
    int number;         /* of the codebook: 0, or 2 to 4 */
    int leader, point[8];
} Lattice;

/* The nearest point in the direction of x that a codebook has. */
static void quantize_lattice(const float *x, Lattice *l)
{
    float scaled[8], scale = 1.0f;

    do {
        l->number = 0;
        for (int i = 0; i < 8; i++)
            scaled[i] = scale * fminf(fmaxf(x[i], -40.0f), 40.0f);
        SpeechNearestPoint(scaled, l->point);
        for (int i = 0; i < 8; i++)
            l->number |= l->point[i];
        if (!l->number)
            return;
        l->leader = find_leader(l->point);
        scale *= 0.85f;
    } while (l->leader < 0);
    l->number = l->leader < 3 ? 2 : l->leader < USAC_LPD_LEADERS3 ? 3 : 4;
}

static void put_unary(BitStream *bs, int ones)
{
    PutBit(bs, (1u << (ones + 1)) - 2, ones + 1);
}

static void put_lattice(BitStream *bs, const Lattice *l)
{
    if (l->number)
        PutBit(bs, base_index(l->point, l->leader), 4 * l->number);
}

/* ---- filters ---- */

typedef struct {
    float cosine[ORDER];
    float a[ORDER + 1];
} Shape;

static void shape_from_cosines(Shape *f) { SpeechFilterFromCosines(f->cosine, f->a); }

static void shape_from_set(Shape *f, const float *set)
{
    for (int i = 0; i < ORDER; i++)
        f->cosine[i] = cosf((float)M_PI / HALF_RATE * set[i]);
    shape_from_cosines(f);
}

static void weighted(const float *a, float gamma, float *aw)
{
    float g = 1.0f;
    for (int i = 0; i <= ORDER; i++) {
        aw[i] = g * a[i];
        g *= gamma;
    }
}

/* ---- line spectral frequencies ---- */

static double line_spectrum(const double *half, double x)
{
    /* Chebyshev recurrence for a symmetric polynomial of degree 16 at cos x */
    double b1 = 0.0, b2 = 0.0;
    for (int i = 0; i < ORDER / 2; i++) {
        double b = 2.0 * x * b1 - b2 + 2.0 * half[i];
        b2 = b1;
        b1 = b;
    }
    return x * b1 - b2 + half[ORDER / 2];
}

void UsacSpeechInit(UsacSpeech *sp)
{
#ifndef FAAC_CONST_TABLES
    build_speech_tables(&sp->tables);
#endif
    /* a 60 Hz lag window */
    for (int i = 0; i <= ORDER; i++) {
        float x = 2.0f * (float)M_PI * 60.0f / 16000.0f * (float)i;
        sp->smooth[i] = expf(-0.5f * x * x);
    }
}

/* Frequencies of the best predictor for the samples around x once pre-emphasized. */
static void analyze(const UsacSpeech *sp, const float *x, float *set)
{
    float w[WINDOW + BLOCK] = {0}, match[ORDER + 1], values[2][GRID];
    double r[ORDER + 1], a[ORDER + 2] = {1.0}, half[2][ORDER / 2 + 1];

    SpeechWindow(x - WINDOW / 2, SPEECH_TABLES(sp)->window, WINDOW, w);
    SpeechSlide(w, w, WINDOW, match);
    match[ORDER] = SpeechDot(w, w + ORDER, WINDOW - ORDER);
    for (int i = 0; i <= ORDER; i++)
        r[i] = (double)(match[i] * sp->smooth[i]);
    r[0] = r[0] * 1.0001 + 100.0;
    double err = r[0];
    for (int i = 1; i <= ORDER; i++) {
        double k = r[i], old[ORDER + 1];
        for (int j = 1; j < i; j++)
            k += a[j] * r[i - j];
        k = -k / err;
        memcpy(old, a, sizeof(old));
        for (int j = 1; j < i; j++)
            a[j] += k * old[i - j];
        a[i] = k;
        err *= 1.0 - k * k;
    }
    /* sum and difference polynomials without their roots at -1 and 1 */
    half[0][0] = half[1][0] = 1.0;
    for (int i = 1; i <= ORDER / 2; i++) {
        half[0][i] = a[i] + a[ORDER + 1 - i] - half[0][i - 1];
        half[1][i] = a[i] - a[ORDER + 1 - i] + half[1][i - 1];
    }
    for (int h = 0; h < 2; h++)
        SpeechLineSpectrum(half[h], ORDER / 2, SPEECH_TABLES(sp)->grid, GRID, values[h]);
    /* Their roots alternate. */
    int found = 0;
    double from = 1.0, value = line_spectrum(half[0], 1.0);
    for (int i = 0; i < GRID && found < ORDER; ) {
        double to = SPEECH_TABLES(sp)->grid[i], next = values[found & 1][i];
        if ((next < 0.0) == (value < 0.0)) {
            from = to;
            value = next;
            i++;
            continue;
        }
        /* false position, twice */
        double hi = to, root = from;
        for (int j = 0; j < 2; j++) {
            root = from + (hi - from) * value / (value - next);
            double v = line_spectrum(half[found & 1], root);
            if ((v < 0.0) == (value < 0.0)) {
                from = root;
                value = v;
            } else {
                hi = root;
                next = v;
            }
        }
        set[found++] = acosf((float)root) * (HALF_RATE / (float)M_PI);
        from = root;
        value = line_spectrum(half[found & 1], from);
    }
    /* Closer pairs than the grid are left out: spread what is missing. */
    for (; found < ORDER; found++)
        set[found] = (found ? set[found - 1] : 0.0f) + (HALF_RATE - (found ? set[found - 1] : 0.0f)) / (float)(ORDER + 1 - found);
}

static float gap_weight(const float *set, int i)
{
    float below = i ? set[i] - set[i - 1] : set[0], above = (i < ORDER - 1 ? set[i + 1] : HALF_RATE) - set[i];
    return sqrtf(below * fmaxf(above, 0.0f)) / 400.0f + 1e-6f;
}

/* How the numbers of a set's two codebooks are written. */
enum { CODE_A, CODE_B, CODE_C };

typedef struct {
    float set[ORDER];
    float cost;
    int row;            /* first-stage entry, or -1 */
    int prefix, prefixBits, code;
    Lattice part[2];
} SetChoice;

static int number_bits(int n, int code)
{
    return code == CODE_C ? max(n, 1) : n ? 2 : code == CODE_A ? 5 : 3;
}

/* Bits per unit of weighted squared frequency error. */
#define SET_WEIGHT 0.5f

/* Codes want relative to base and keeps the result in best if it is cheaper. */
static void try_base(const float *want, const float *weight, const float *base, float scale, SetChoice *best,
                     int row, int prefix, int prefixBits, int code)
{
    SetChoice c;
    float below = 0.0f, above = HALF_RATE, wide[ORDER], err = 0.0f;
    int bits = prefixBits + (row >= 0 ? 8 : 0);

    for (int h = 0; h < 2; h++) {
        float x[8];
        for (int i = 0; i < 8; i++) {
            wide[8 * h + i] = scale * gap_weight(base, 8 * h + i);
            x[i] = (want[8 * h + i] - base[8 * h + i]) / wide[8 * h + i];
        }
        quantize_lattice(x, &c.part[h]);
        bits += 4 * c.part[h].number + number_bits(c.part[h].number, code);
    }
    for (int i = 0; i < ORDER; i++) {
        below += MIN_GAP;
        below = fmaxf(below, base[i] + wide[i] * (float)c.part[i / 8].point[i % 8]);
        c.set[i] = below;
    }
    for (int i = ORDER - 1; i >= 0 && row >= 0; i--) {
        above = fminf(above - MIN_GAP, c.set[i]);
        c.set[i] = above;
    }
    for (int i = 0; i < ORDER; i++)
        err += (want[i] - c.set[i]) * (want[i] - c.set[i]) * weight[i];
    c.cost = (float)bits + SET_WEIGHT * err;
    if (c.cost >= best->cost)
        return;
    c.row = row;
    c.prefix = prefix;
    c.prefixBits = prefixBits;
    c.code = code;
    *best = c;
}

static void begin_set(const float *want, float *weight, SetChoice *best)
{
    best->cost = HUGE_VALF;
    for (int i = 0; i < ORDER; i++) {
        float w = 60.0f * gap_weight(want, i);
        weight[i] = 1.0f / (w * w);
    }
}

static void first_stage(int row, float *set)
{
    int at = 0;
    for (int i = 0; i < ORDER; i++)
        set[i] = USAC_LPD_STEP * (float)(at += usac_lpd_steps[i][row]);
}

static void try_absolute(const float *want, const float *weight, SetChoice *best, int prefix, int prefixBits)
{
    enum { TRIES = 4 };
    float dist[TRIES + 1], base[ORDER], all[256];
    int row[TRIES + 1];

    /* A set that follows well from another is hardly beaten by these. */
    if (best->cost < 45.0f)
        return;
    for (int i = 0; i < TRIES; i++)
        dist[i] = HUGE_VALF;
    SpeechFilterDistances(want, weight, all);
    for (int k = 0; k < 256; k++) {
        float d = all[k];
        int i;
        for (i = TRIES; i > 0 && dist[i - 1] > d; i--) {
            dist[i] = dist[i - 1];
            row[i] = row[i - 1];
        }
        dist[i] = d;
        row[i] = k;
    }
    for (int k = 0; k < TRIES; k++) {
        first_stage(row[k], base);
        try_base(want, weight, base, 60.0f, best, row[k], prefix, prefixBits, CODE_A);
    }
}

static void put_set(BitStream *bs, const SetChoice *c)
{
    PutBit(bs, (uint32_t)c->prefix, c->prefixBits);
    if (c->row >= 0)
        PutBit(bs, (uint32_t)c->row, 8);
    for (int h = 0; h < 2; h++) {
        int n = c->part[h].number;
        if (c->code == CODE_C)
            put_unary(bs, max(n, 1) - 1);
        else
            PutBit(bs, n ? (uint32_t)(n - 2) : 3, 2);
    }
    for (int h = 0; h < 2; h++)
        if (c->code != CODE_C && !c->part[h].number)
            put_unary(bs, c->code == CODE_A ? 2 : 0);
    for (int h = 0; h < 2; h++)
        put_lattice(bs, &c->part[h]);
}

/* Codes the frame's sets; want[0] is only sent at a start, else set[0] is given.
 * end: where the bits of sets 1 to 3 end. */
static void code_sets(BitStream *bs, float want[QUARTERS + 1][ORDER], bool start, float set[QUARTERS + 1][ORDER], int *end)
{
    static const uint8_t half[2] = {0, 2};
    float weight[ORDER], mean[ORDER];
    SetChoice c;

    begin_set(want[4], weight, &c);
    try_absolute(want[4], weight, &c, 0, 0);
    put_set(bs, &c);
    memcpy(set[4], c.set, sizeof(c.set));
    for (int j = start ? 0 : 1; j < 2; j++) {
        const float *target = want[half[j]];
        begin_set(target, weight, &c);
        try_base(target, weight, set[4], 63.0f, &c, -1, 1, 1, CODE_A);
        try_absolute(target, weight, &c, 0, 1);
        put_set(bs, &c);
        memcpy(set[half[j]], c.set, sizeof(c.set));
        end[half[j]] = (int)bs->currentBit;
    }

    begin_set(want[1], weight, &c);
    try_base(want[1], weight, set[2], 64.0f, &c, -1, 0, 1, CODE_B);
    try_absolute(want[1], weight, &c, 2, 2);
    put_set(bs, &c);
    memcpy(set[1], c.set, sizeof(c.set));
    end[1] = (int)bs->currentBit;

    begin_set(want[3], weight, &c);
    for (int i = 0; i < ORDER; i++)
        mean[i] = 0.5f * (set[2][i] + set[4][i]);
    try_base(want[3], weight, mean, 65.0f, &c, -1, 0, 1, CODE_C);
    try_absolute(want[3], weight, &c, 2, 2);
    put_set(bs, &c);
    memcpy(set[3], c.set, sizeof(c.set));
    end[3] = (int)bs->currentBit;
}

/* ---- pulses ---- */

/* Bits per subframe by codebook mode. */
static const uint8_t pulseBits[PULSE_MODES] = { 20, 28, 36, 44, 52, 64 };

typedef struct {
    uint8_t at;         /* within the track */
    bool negative;
} Pulse;

static uint32_t code_one(Pulse a, int bits)
{
    return a.at | (uint32_t)a.negative << bits;
}

/* The order tells whether the signs are equal. */
static uint32_t code_two(Pulse a, Pulse b, int bits)
{
    if ((a.negative == b.negative) == (b.at < a.at)) {
        Pulse t = a;
        a = b;
        b = t;
    }
    return b.at | (uint32_t)a.at << bits | (uint32_t)a.negative << 2 * bits;
}

/* Moves the pulses of one half of the track to the front; returns their number. */
static int split_half(Pulse *p, int count, int half, bool upper)
{
    int n = 0;
    for (int i = 0; i < count; i++)
        if ((p[i].at >= half) == upper) {
            Pulse t = p[i];
            p[i] = p[n];
            p[n++] = t;
        }
    return n;
}

static Pulse lowered(Pulse p, int by)
{
    p.at = (uint8_t)(p.at - by);
    return p;
}

static uint32_t code_three(Pulse *p, int bits)
{
    int half = 1 << (bits - 1);
    bool upper = split_half(p, 3, half, true) >= 2;
    int by = upper ? half : 0;

    split_half(p, 3, half, upper);
    return code_two(lowered(p[0], by), lowered(p[1], by), bits - 1) | (uint32_t)upper << (2 * bits - 1)
         | code_one(p[2], bits) << 2 * bits;
}

static uint32_t code_pulses(Pulse *p, int count, int bits)
{
    return count == 1 ? code_one(p[0], bits) : count == 2 ? code_two(p[0], p[1], bits) : code_three(p, bits);
}

static uint32_t code_four(Pulse *p)
{
    int low = split_half(p, 4, 8, false);
    bool high = low == 0;

    for (int i = high ? 0 : low; i < 4; i++)
        p[i].at = (uint8_t)(p[i].at - 8);
    if (low && low < 4)
        return (uint32_t)low << 14 | code_pulses(p, low, 3) << (13 - 3 * low) | code_pulses(p + low, 4 - low, 3);
    bool upper = split_half(p, 4, 4, true) >= 2;
    int by = upper ? 4 : 0;
    split_half(p, 4, 4, upper);
    return (uint32_t)high << 13 | (uint32_t)upper << 5 | code_two(lowered(p[0], by), lowered(p[1], by), 2)
         | code_two(p[2], p[3], 3) << 6;
}

static void put_pulses(BitStream *bs, int mode, const int *pos, const int *sign)
{
    uint32_t field[4];

    for (int j = 0, k = 0; j < 4; j++) {
        Pulse p[4];
        int n = usac_track_pulses[mode][j];
        for (int i = 0; i < n; i++, k++) {
            p[i].at = (uint8_t)(pos[k] / 4);
            p[i].negative = sign[k] < 0;
        }
        field[j] = n == 4 ? code_four(p) : code_pulses(p, n, 4);
        if (n < 4)
            PutBit(bs, field[j], n == 1 ? 5 : 1 + 4 * n);
    }
    if (mode == PULSE_MODES - 1) {
        for (int j = 0; j < 4; j++)
            PutBit(bs, field[j] >> 14, 2);
        for (int j = 0; j < 4; j++)
            PutBit(bs, field[j] & 0x3fff, 14);
    }
}

/* ---- excitation ---- */

/* The lag an index stands for, in quarter samples. A wide index also sets where
 * the narrow ones after it start. */
static int lag_from_index(int index, bool wide, int shift, int *low)
{
    int shortest = 34 + shift, half = 128 - shift, longest = 231 + 6 * shift, lag, quarters;

    if (!wide)
        return 4 * *low + index;
    quarters = 4 * (half - shortest);
    if (index < quarters)
        lag = 4 * shortest + index;
    else if (index - quarters < 2 * (160 - half))
        lag = 4 * half + 2 * (index - quarters);
    else
        lag = 4 * (160 + index - quarters - 2 * (160 - half));
    *low = clamp_int(lag / 4 - 8, shortest, longest - 15);
    return lag;
}

/* Past excitation at a lag, in place: a short one repeats itself. */
static void pitch_vector(float *e, int lag)
{
    const float *from = e - (lag >> 2) - 16;
    float taps[32];
    int f = lag & 3;

    /* the shortest lag leaves a block's inputs complete */
    for (int j = 0; j < 16; j++) {
        taps[16 + j] = usac_lpd_interp[4 * j + f];
        taps[15 - j] = f || j < 15 ? usac_lpd_interp[4 * (j + 1) - f] : 0.0f;
    }
    for (int n = 0; n < SUB; n += BLOCK)
        SpeechSlide(taps, from + n, 32, e + n);
    e[SUB] = SpeechDot(taps, from + SUB, 32);
}

/* h applied to v, in place if need be; h has a block of zeros in front. */
static void respond(const float *v, const float *h, float *y)
{
    float back[SUB];
    for (int i = 0; i < SUB; i++)
        back[i] = v[SUB - 1 - i];
    for (int n = 0; n < SUB; n += BLOCK)
        SpeechSlide(back + SUB - BLOCK - n, h + 1 - BLOCK, n + BLOCK, y + n);
}

/* 1/A applied to v, by its impulse response; past: the last 16 outputs. out
 * takes those as well. */
static void synthesize(const float *a, const float *pole, const float *past, float *v, float *out)
{
    float ring[2 * ORDER] = {0}, start[ORDER];

    memcpy(ring, past, ORDER * sizeof(*past));
    SpeechAllZero(a, ring + ORDER, start, ORDER);
    for (int n = 0; n < ORDER; n++)
        v[n] -= start[n];
    respond(v, pole, out + ORDER);
    memcpy(out, past, ORDER * sizeof(*past));
}

/* What x gains from a unit pulse at each place; x has SUB zeros behind. */
static void correlate(const float *x, const float *h, float *d)
{
    for (int n = 0; n < SUB; n += BLOCK)
        SpeechSlide(h, x + n, SUB - n, d + n);
}

typedef struct {
    float x[2 * SUB], room[ORDER + SUB]; /* target; zeros and the impulse response */
    float want[SUB];                    /* the target's match with excitation */
    float *exc;
    float v[SUB + 1], y[SUB];           /* past excitation at the best lag; that after the filter */
    bool filtered;                      /* y is there */
} Target;

/* Match of a whole lag; *power is the energy it leaves the filter with. */
static float lag_match(const Target *t, int lag, float *y, float *power)
{
    pitch_vector(t->exc, lag);
    float c = fmaxf(SpeechDot(t->want, t->exc, SUB), 0.0f);
    respond(t->exc, t->room + ORDER, y);
    *power = SpeechDot(y, y, SUB) + 1.0f;
    return c * c / *power;
}

static int index_from_lag(int lag, bool wide, int shift, int low)
{
    int shortest = 34 + shift, half = 128 - shift;
    if (!wide)
        return lag - 4 * low;
    if (lag < 4 * half)
        return lag - 4 * shortest;
    if (lag < 4 * 160)
        return 4 * (half - shortest) + (lag - 4 * half) / 2;
    return 4 * (half - shortest) + 2 * (160 - half) + lag / 4 - 160;
}

/* Picks whole lags by the match with the unfiltered past, then compares a few
 * around the best by what the filter makes of them. */
static int search_lag(Target *t, bool wide, int shift, int low)
{
    enum { MAX_LAGS = 384 };
    int first = wide ? 34 + shift : low, last = wide ? 231 + 6 * shift : low + 15, lag = 4 * first;
    int count = last - first + 1, room = (count + BLOCK - 1) & -BLOCK;
    float *e = t->exc, score[MAX_LAGS], top = -1.0f, energy = 0.0f, best = 0.0f;

    SpeechLagScores(t->want, e - first, count, score);
    /* the best lag, and the best not next to it, each with its true match */
    for (int k = 0; k < 2; k++) {
        int at = SpeechHighest(score, room);
        float y[SUB], all, match;
        if (k && score[at] < 0.5f * best)
            break;
        best = score[at];
        match = lag_match(t, 4 * (first + at), y, &all);
        if (match > top) {
            top = match;
            energy = all;
            memcpy(t->v, e, sizeof(t->v));
            memcpy(t->y, y, sizeof(t->y));
            t->filtered = true;
            lag = 4 * (first + at);
        }
        for (int i = max(at - 3, 0); i <= min(at + 3, count - 1); i++)
            score[i] = 0.0f;
    }
    /* Fractions change that energy little. */
    top = sqrtf(top * energy);
    int least = 4 * first, most = wide ? 4 * last : 4 * last + 3;
    for (int step = 2, grain = !wide || lag < 4 * (128 - shift) ? 1 : lag < 4 * 160 ? 2 : 4; step >= grain; step /= 2) {
        int center = lag;
        for (int k = -1; k <= 1; k += 2) {
            int l = center + k * step;
            if (l < least || l > most)
                continue;
            pitch_vector(e, l);
            float m = SpeechDot(t->want, e, SUB);
            if (m > top) {
                top = m;
                lag = l;
                memcpy(t->v, e, sizeof(t->v));
                t->filtered = false;
            }
        }
    }
    return index_from_lag(lag, wide, shift, low);
}

/* Codes a quarter's subframes. x: its samples; out: where what the
 * decoder makes of it goes, behind what is before. */
static void code_quarter(BitStream *bs, UsacSpeechState *st, const float *x, const Shape *start, const Shape *end,
                         int mode, int shift, float *work, float *out, float *errSum, float *refSum)
{
    float exc[USAC_SPEECH_PAST + QUARTER + 1], *e = exc + USAC_SPEECH_PAST;
    float a[SUBFRAMES][ORDER + 1], poles[SUBFRAMES][ORDER + SUB] = {{0}};
    float pre[ORDER + QUARTER], *p = pre + ORDER;
    int low = 0;
    Shape mid;

    SpeechPreEmphasis(x - ORDER, ORDER + QUARTER, pre);
    for (int n = 0; n < ORDER; n++)
        mid.cosine[n] = 0.5f * (start->cosine[n] + end->cosine[n]);
    shape_from_cosines(&mid);
    /* stands for the excitation that short lags repeat, until it is there */
    SpeechAllZero(mid.a, p, e, QUARTER);
    float level = 10.0f * log10f(SpeechDot(e, e, QUARTER) / (float)QUARTER + 1e-3f) - 3.0f;
    int energyIndex = clamp_int((int)lrintf((level - 18.0f) / 12.0f), 0, 3);
    /* Gains go down to 14 dB below this level: before an attack, that is louder
     * than the source. They go up to 24 dB above it, which leaves room to lower it. */
    float loud = 0.0f, quiet = HUGE_VALF;
    for (int i = 0; i < QUARTER; i += SUB) {
        float energy = SpeechDot(e + i, e + i, SUB) / SUB;
        loud = fmaxf(loud, energy);
        quiet = fminf(quiet, energy);
    }
    loud = 10.0f * log10f(loud + 1e-3f);
    quiet = 10.0f * log10f(quiet + 1e-3f);
    while (energyIndex > 0 && quiet < 4.0f + 12.0f * (float)energyIndex && loud < 33.0f + 12.0f * (float)energyIndex)
        energyIndex--;
    PutBit(bs, (uint32_t)energyIndex, 2);
    float meanEnergy = 18.0f + 12.0f * (float)energyIndex;

    for (int i = 0; i < SUBFRAMES; i++) {
        for (int n = 0; n < ORDER; n++)
            mid.cosine[n] = ((float)(2 * (SUBFRAMES - i) - 1) * start->cosine[n]
                             + (float)(2 * i + 1) * end->cosine[n]) / (2.0f * SUBFRAMES);
        SpeechFilterFromCosines(mid.cosine, a[i]);
        poles[i][ORDER] = 1.0f;
    }
    SpeechAllPole(a[0], poles[0], SUB, SUBFRAMES);

    memcpy(exc, st->exc, sizeof(st->exc));
    for (int i = 0; i < SUBFRAMES; i++, p += SUB, e += SUB) {
        float aw[ORDER + 1], buf[ORDER + SUB] = {0}, *u = buf + ORDER;
        const float *filter = a[i], *pole = poles[i] + ORDER;
        float next = e[SUB]; /* a pitch vector takes its place */
        bool wide = !(i & 1);
        Target t;
        float *h = t.room + ORDER;

        t.exc = e;
        memset(t.x + SUB, 0, SUB * sizeof(*t.x));
        memset(t.room, 0, ORDER * sizeof(*t.room));

        weighted(filter, WEIGHT, aw);
        /* what the past leaves to code */
        SpeechAllZero(filter, p, u, SUB);
        synthesize(filter, pole, st->miss, u, buf);
        SpeechAllZero(aw, u, t.x, SUB);
        float last = st->weightedMiss;
        for (int n = 0; n < SUB; n++)
            t.x[n] = last = t.x[n] + EMPHASIS * last;
        SpeechAllZero(aw, pole, u, SUB);
        last = 0.0f;
        for (int n = 0; n < SUB; n++)
            h[n] = last = u[n] + EMPHASIS * last;
        correlate(t.x, h, t.want);

        int index = search_lag(&t, wide, shift, low);
        int lag = lag_from_index(index, wide, shift, &low);
        int rounded = (lag >> 2) + ((lag & 3) == 3);
        PutBit(bs, (uint32_t)index, wide ? 9 : 6);

        /* the pitch vector, plain and smoothed */
        float v[2][SUB], y[2][SUB], gain[2], err[2];
        memcpy(e, t.v, sizeof(t.v));
        for (int n = 0; n < SUB; n++) {
            v[0][n] = e[n];
            v[1][n] = 0.18f * (e[n - 1] + e[n + 1]) + 0.64f * e[n];
        }
        for (int k = 0; k < 2; k++) {
            if (!k && t.filtered)
                memcpy(y[k], t.y, sizeof(t.y));
            else
                respond(v[k], h, y[k]);
            float c = SpeechDot(t.x, y[k], SUB), yy = SpeechDot(y[k], y[k], SUB);
            gain[k] = fminf(fmaxf(c / (yy + 1.0f), 0.0f), 1.2f);
            err[k] = gain[k] * (gain[k] * yy - 2.0f * c);
        }
        int smooth = err[1] < err[0];
        PutBit(bs, (uint32_t)!smooth, 1);

        /* pulses for the rest */
        float hc[SUB], d[SUB], c[SUB] = {0}, yc[SUB];
        int pos[MAX_PULSES], sign[MAX_PULSES];
        {
            float rest[2 * SUB] = {0};
            for (int n = 0; n < SUB; n++)
                rest[n] = t.x[n] - gain[smooth] * y[smooth][n];
            for (int n = 0; n < SUB; n++)
                hc[n] = h[n] - 0.3f * h[n - 1];
            for (int n = rounded; n < SUB; n++)
                hc[n] += 0.85f * hc[n - rounded];
            correlate(rest, hc, d);
        }
        int pulses = SpeechSearchPulses(mode, hc, d, pos, sign, work);
        put_pulses(bs, mode, pos, sign);
        for (int k = 0; k < pulses; k++)
            c[pos[k]] += (float)sign[k];
        for (int n = SUB - 1; n > 0; n--)
            c[n] -= 0.3f * c[n - 1];
        for (int n = rounded; n < SUB; n++)
            c[n] += 0.85f * c[n - rounded];
        SpeechRespondSparse(c, h, yc);

        /* both gains together */
        float unit = expf(2.30258509f / 20.0f * meanEnergy) / sqrtf((0.01f + SpeechDot(c, c, SUB)) / SUB);
        float xy = SpeechDot(t.x, y[smooth], SUB), yy = SpeechDot(y[smooth], y[smooth], SUB);
        float xc = SpeechDot(t.x, yc, SUB), cc = SpeechDot(yc, yc, SUB), ycross = SpeechDot(y[smooth], yc, SUB);
        float drop[128];
        SpeechGainDrops(unit, xy, yy, xc, cc, ycross, drop);
        int bestGain = SpeechHighest(drop, 128);
        PutBit(bs, (uint32_t)bestGain, 7);

        /* what the decoder will have */
        float gp = (1.0f / 32768) * (float)usac_lpd_pitch_gain[bestGain], gc = unit * usac_lpd_code_gain[bestGain];
        for (int n = 0; n < SUB; n++)
            u[n] = e[n] = gp * v[smooth][n] + gc * c[n];
        e[SUB] = next;
        synthesize(filter, pole, st->pre, u, buf);
        memcpy(st->pre, u + SUB - ORDER, sizeof(st->pre));
        for (int n = 0; n < ORDER; n++)
            st->miss[n] = p[SUB - ORDER + n] - st->pre[n];
        st->weightedMiss = t.x[SUB - 1] - gp * y[smooth][SUB - 1] - gc * yc[SUB - 1];
        float left = SpeechDot(t.x, t.x, SUB) - drop[bestGain];
        *errSum += left;
        last = out[-1];
        for (int n = 0; n < SUB; n++)
            *out++ = last = u[n] + EMPHASIS * last;

        /* the source in the same domain */
        if (!refSum)
            continue;
        SpeechAllZero(aw, p, hc, SUB);
        for (int n = 0; n < SUB; n++) {
            refSum[1] = hc[n] + EMPHASIS * refSum[1];
            refSum[0] += refSum[1] * refSum[1];
        }
    }
    memcpy(st->exc, e - USAC_SPEECH_PAST, sizeof(st->exc));
}

/* ---- aliasing correction ---- */

/* A louder line is cut off by its codebook. */
#define ALIAS_PEAK 24.0f

/* Codes the first len of 2 len samples that a correction should add, the rest
 * being 0. noise: mean square of the weighted error around it. */
static void code_alias(BitStream *bs, const float *want, int len, const float *a, float noise)
{
    float aw[ORDER + 1], pad[ORDER + SLOPE] = {0}, d[SLOPE], line[SLOPE], peak = 0.0f;
    float turn[4 * SLOPE]; /* cosine at the odd multiples of pi / (4 len) */
    Lattice part;
    weighted(a, DECODER_WEIGHT, aw);
    memcpy(pad + ORDER, want, (size_t)len * sizeof(*want));
    SpeechAllZero(aw, pad + ORDER, d, len);
    for (int i = 0; i < 4 * len; i++)
        turn[i] = cosf((float)M_PI / (float)(4 * len) * (float)(2 * i + 1));
    for (int k = 0; k < len; k++) {
        float sum = 0.0f;
        for (int n = 0; n < len; n++)
            sum += d[n] * turn[(2 * k * n + k + n) & (4 * len - 1)];
        line[k] = 2.0f / (float)len * sum;
        peak = fmaxf(peak, fabsf(line[k]));
    }
    float gain = fmaxf(sqrtf(noise * 7.0f / (float)len), peak / ALIAS_PEAK);
    int index = clamp_int((int)lrintf(28.0f * log10f(fmaxf(gain, 1.0f))), 0, 127);
    float unit = 1.0f / powf(10.0f, (float)index / 28.0f);
    PutBit(bs, (uint32_t)index, 7);
    for (int k = 0; k < len; k++)
        line[k] *= unit;
    for (int b = 0; b < len / 8; b++) {
        quantize_lattice(line + 8 * b, &part);
        put_unary(bs, max(part.number, 1) - 1);
        put_lattice(bs, &part);
    }
}

/* What a normal frame lacks before speech starts at x[0]. */
static void alias_before(BitStream *bs, const float *x, int len, const float *a, float noise)
{
    float want[SLOPE];
    for (int j = 0; j < len; j++) {
        float t = (float)M_PI / (float)(4 * len) * ((float)(len + j) + 0.5f), s = sinf(t), c = cosf(t);
        want[len - 1 - j] = c * (c * x[-1 - j] - s * x[j]);
    }
    /* The loop fills len of it, which the checker does not follow. */
    // cppcheck-suppress uninitvar
    code_alias(bs, want, len, a, noise);
}

/* What a normal frame lacks after speech ended at x[0], beyond what the decoder
 * makes up from the speech. */
static void alias_after(BitStream *bs, const UsacSpeechState *st, const float *x, int len)
{
    const float *end = st->out + USAC_SPEECH_OUT;
    float want[SLOPE], ring[ORDER + SLOPE] = {0}, last = end[-1];
    Shape shape;

    shape_from_set(&shape, st->set);
    memcpy(ring, st->pre, sizeof(st->pre));
    SpeechAllPole(shape.a, ring, len, 1);
    for (int j = 0; j < len; j++) {
        float t = (float)M_PI / (float)(4 * len) * ((float)(len + j) + 0.5f), s = sinf(t), c = cosf(t);
        last = ring[ORDER + j] + EMPHASIS * last;
        want[j] = c * (c * (x[j] - last) + s * (x[-1 - j] - end[-1 - j]));
    }
    // cppcheck-suppress uninitvar
    code_alias(bs, want, len, shape.a, st->noise);
}

/* Bits of a frame besides pulses: header, energies, lags, gains and about 85 for
 * the filters. */
enum { FIXED_BITS = 11 + 8 + 4 * 30 + 16 * 8 + 85 };

static int pick_mode(int budget)
{
    int mode = 0;
    while (mode + 1 < PULSE_MODES && FIXED_BITS + 16 * pulseBits[mode + 1] <= budget)
        mode++;
    return mode;
}

/* ---- transform blocks ---- */

enum { LONGEST = 2 * QUARTER, HALF_BYTES = USAC_SPEECH_HALF_BYTES, SUBS = QUARTERS * SUBFRAMES };
/* What an error must exceed to matter, per subframe. */
#define WEIGHTED_FLOOR (30.0f * SUB)
/* How much louder than what is before it an attack is. */
#define ATTACK_RATIO 32.0f

/* What all parts of a frame are coded from. */
typedef struct {
    UsacSpeech *sp;
    const float *x;                     /* the source */
    Shape shape[QUARTERS + 1];
    float gain[QUARTERS + 1][SHAPES];   /* of the decoder's weighting */
    /* how the source sounds: its spectra, the filters that weight errors and what they leave of it */
    float loudness[2 * QUARTERS][BANDS], weight[SUBS][ORDER + 1], energy[SUBS];
    int left;                           /* half length of the frame's first slope */
    int mode;                           /* of the pulses */
    bool start;
} Frame;

typedef UsacSpeechAttempt Attempt;

/* A slope over 2 half samples; half is SLOPE or half that. */
static float first_slope(const float *turn, int t, int half)
{
    _Static_assert(TURN == 8 * SLOPE, "slopes take every fourth value of the table");
    return half == SLOPE ? SpeechSlope(turn, t) : t < -half ? 0.0f : t >= half ? 1.0f : turn[TURN / 2 - 4 - 8 * t];
}

/* Scales and rounds lines to fit the room, and codes them into data[]. row: the
 * context, then what they leave. Returns the lines' step. */
static float fit_lines(uint8_t *data, int *bits, UsacAcRow *row, const float *line, int len, int room, bool reset, int *best, float *excess)
{
    enum { TRIES = 6 };
    float energy[LONGEST / 4], step = 1.0f, want = (float)room / (1.0f + *excess);
    UsacAcRow before = *row;
    BitStream bs;
    int q[LONGEST] = {0}, used = 0, coded = 0, lines = 0;
    /* no line may exceed 2^13 */
    float low = fmaxf(log2f(SpeechFours(line, len, energy)) - 12.9f, -8.0f), octaves = low + 9.0f;

    *bits = -1;
    /* The second try is good enough if it fits. The last resort is no lines at all. */
    for (int k = 0; k < TRIES || *bits < 0; k++) {
        int signs;

        if (k < TRIES)
            octaves = SpeechStep(energy, len / 4, want, low, octaves);
        float scale = k < TRIES ? exp2f(-octaves) : 0.0f;

        if (SpeechRound(line, scale, len, q, &signs) || !k || k == TRIES) {
            uint8_t trial[HALF_BYTES];
            UsacAcRow after = before;
            InitBitStream(&bs, trial, sizeof(trial));
            int filled = UsacCodeMagnitudes(&bs, &after, q, len, len, reset);
            used = (int)bs.currentBit + signs;
            if ((used <= room && used > *bits) || k == TRIES) {
                *bits = used;
                *row = after;
                step = scale > 0.0f ? 1.0f / scale : 1.0f;
                coded = (int)bs.currentBit;
                lines = filled;
                memcpy(best, q, (size_t)len * sizeof(*q));
                memcpy(data, trial, sizeof(trial));
            }
        }
        if (want > 1.0f)
            *excess += 0.25f * (fminf(fmaxf((float)used / want, 0.5f), 2.0f) - 1.0f - *excess);
        if ((used <= room && used >= room - room / 25) || (k && *bits >= 0))
            break;
        want *= 0.985f * (float)room / (float)used;
    }
    bs = (BitStream){ data, HALF_BYTES, (uint32_t)coded };
    UsacCodeSigns(&bs, best, lines);
    return step;
}

/* Lines as a decoder has them before their gain. noise: what it puts in place
 * of eight lines that are 0. gain: of each eight low lines. */
static void decoded_lines(const int *q, int len, float noise, float *out, float *gain)
{
    float energy[LONGEST / 32], top = 0.0f, least = 0.1f;

    for (int k = 0; k < len; k++)
        out[k] = (float)q[k];
    for (int k = len / 6; k < len; k += 8) {
        int stop = min(k + 8, len), any = 0;
        for (int i = k; i < stop; i++)
            any |= q[i];
        for (int i = k; i < stop && !any; i++)
            out[i] = (0x96 >> (i & 7) & 1) ? noise : -noise;
    }
    for (int b = 0; b < len / 32; b++) {
        energy[b] = 0.01f + SpeechDot(out + 8 * b, out + 8 * b, 8);
        top = fmaxf(top, energy[b]);
    }
    for (int b = 0; b < len / 32; b++) {
        gain[b] = least = fmaxf(least, sqrtf(energy[b] / top));
        for (int k = 8 * b; k < 8 * b + 8; k++)
            out[k] *= least;
    }
}

/* Adopts the last len samples of output before end, as x is of the source:
 * replaced ones, or new ones that the excitation has yet to move on for. */
static void settle(UsacSpeechState *st, const float *end, const float *x, int len, bool fresh, const float *a)
{
    float room[ORDER + LONGEST], res[LONGEST], aw[ORDER + 1], *p = room + ORDER;
    int keep = min(len, USAC_SPEECH_PAST);

    SpeechPreEmphasis(end - len - ORDER, len + ORDER, room);
    SpeechAllZero(a, p, res, len);
    if (fresh)
        memmove(st->exc, st->exc + keep, (size_t)(USAC_SPEECH_PAST - keep) * sizeof(*st->exc));
    memcpy(st->exc + USAC_SPEECH_PAST - keep, res + len - keep, (size_t)keep * sizeof(*res));
    memcpy(st->pre, p + len - ORDER, sizeof(st->pre));
    weighted(a, WEIGHT, aw);
    st->weightedMiss = aw[ORDER] * (x[-1 - ORDER] - end[-1 - ORDER]);
    for (int i = 0; i < ORDER; i++) {
        st->miss[i] = x[i - ORDER] - EMPHASIS * x[i - ORDER - 1] - st->pre[i];
        st->weightedMiss += aw[i] * (x[-1 - i] - end[-1 - i]);
    }
}

/* Codes what is wanted where pulses and a block meet; step: of its lines, as the
 * block has it. fix: what the decoder adds, 2 SLOPE samples. */
static void code_join(BitStream *bs, const float *turn, const float *want, const float *a, const float *step, float *fix)
{
    float aw[ORDER + 1], room[ORDER + 2 * SLOPE] = {0}, *y = room + ORDER, line[SLOPE];

    weighted(a, DECODER_WEIGHT, aw);
    memcpy(y, want, SLOPE * sizeof(*want));
    SpeechAllZero(aw, y, line, SLOPE);
    SpeechTransform(turn, line, SLOPE);
    for (int b = 0; b < SLOPE / 8; b++) {
        Lattice part;
        for (int k = 8 * b; k < 8 * b + 8; k++)
            line[k] *= 2.0f / SLOPE / step[min(k, SLOPE / 4)];
        quantize_lattice(line + 8 * b, &part);
        put_unary(bs, max(part.number, 1) - 1);
        put_lattice(bs, &part);
        for (int k = 0; k < 8; k++)
            y[8 * b + k] = (float)part.point[k] * step[min(8 * b + k, SLOPE / 4)];
    }
    SpeechTransform(turn, y, SLOPE);
    memset(room, 0, ORDER * sizeof(*room));
    SpeechAllPole(aw, room, 2 * SLOPE, 1);
    memcpy(fix, y, 2 * SLOPE * sizeof(*fix));
}

/* Codes len samples from quarter q on; out: as above. */
static void code_block(const Frame *f, UsacSpeechState *st, float *out, BitStream *bs, int q, int len, int target)
{
    const float *x = f->x + q * QUARTER, *turn = SPEECH_TABLES(f->sp)->turn, *g0 = f->gain[q], *g1 = f->gain[q + len / QUARTER];
    const float *a = f->shape[q].a;
    bool first = f->start && !q, pulses = !first && !st->block, reset = !st->context;
    int left = first ? f->left : SLOPE;
    float *line = f->sp->work, *sent = line + LONGEST, *coded = sent + LONGEST, low[LONGEST / 32];
    int *lines = (int *)(coded + LONGEST);
    _Static_assert(4 * LONGEST <= SHARED_WORK_LEN, "a block and its variants must fit the shared buffer");

    /* the window's slopes fold back; the transform takes the block reversed */
    for (int t = 0; t < len; t++)
        line[len - 1 - t] = -x[t];
    for (int t = 0; t < SLOPE; t++) {
        line[len - 1 - t] = first_slope(turn, -1 - t, left) * x[-1 - t] - first_slope(turn, t, left) * x[t];
        line[t] = -SpeechSlope(turn, t) * x[len - 1 - t] - SpeechSlope(turn, -1 - t) * x[len + t];
    }
    SpeechTransform(turn, line, len);
    SpeechShape(line, g0, g1, len);

    /* The decoder raises the contrast of the low lines. */
    float energy[LONGEST / 32], top = 0.0f, boost = 10.0f;
    memcpy(sent, line, (size_t)len * sizeof(*sent));
    for (int b = 0; b < len / 32; b++) {
        energy[b] = 0.01f + SpeechDot(line + 8 * b, line + 8 * b, 8);
        top = fmaxf(top, energy[b]);
    }
    for (int b = 0; b < len / 32; b++) {
        boost = fminf(boost, sqrtf(sqrtf(top / energy[b])));
        for (int k = 8 * b; k < 8 * b + 8; k++)
            sent[k] *= boost;
    }

    /* a join takes about 100 bits */
    uint8_t data[HALF_BYTES];
    int bits, zeros = 0, flag = !f->sp->independent && !st->flagged;
    float step = fit_lines(data, &bits, &st->row, sent, len, max(target - 10 - flag - (pulses ? 100 : 0), 0), reset, lines, &f->sp->excess), rest = 0.0f;

    /* the level that the noise replaces, a little lower */
    for (int k = len / 6; k < len; k += 8) {
        int stop = min(k + 8, len), any = 0;
        for (int i = k; i < stop; i++)
            any |= lines[i];
        if (!any) {
            rest += SpeechDot(sent + k, sent + k, stop - k);
            zeros += stop - k;
        }
    }
    int noise = clamp_int(8 - (int)lrintf(0.7f * 16.0f * sqrtf(rest / (float)max(zeros, 1)) / step), 0, 7);
    decoded_lines(lines, len, (float)(8 - noise) / 16.0f, coded, low);

    float power = 0.0f, own = 1e-9f, match = 0.0f;
    for (int k = 0; k < len; k++) {
        /* no branch: which lines are 0 is noise */
        float kept = lines[k] ? coded[k] : 0.0f;
        power += coded[k] * coded[k];
        match += line[k] * kept;
        own += kept * kept;
    }
    float gain = match > 0.0f ? match / own : step, unit = (float)len / (2.0f * sqrtf(0.01f + power));
    int index = clamp_int((int)lrintf(28.0f * log10f(gain / unit + 1e-9f)), 0, 127);
    gain = unit * powf(10.0f, (float)index / 28.0f);
    for (int k = 0; k <= SLOPE / 4; k++)
        st->step[k] = gain / sqrtf((float)(SLOPE * len)) * (k < SLOPE / 4 ? low[k * len / (8 * SLOPE)] : 1.0f);

    SpeechUnshape(coded, g0, g1, gain, len);
    SpeechTransform(turn, coded, len);
    float scale = -2.0f / (float)len, fix[2 * SLOPE] = {0}, before[SLOPE], rise[SLOPE];

    /* what comes from before */
    if (pulses) {
        float ring[ORDER + SLOPE] = {0}, want[SLOPE], z = out[-1];
        memcpy(ring, st->pre, sizeof(st->pre));
        SpeechAllPole(a, ring, SLOPE, 1);
        for (int t = 0; t < SLOPE; t++) {
            float up = SpeechSlope(turn, t), down = SpeechSlope(turn, -1 - t);
            z = ring[ORDER + t] + EMPHASIS * z;
            before[t] = down * (down * z + up * out[-1 - t]);
            want[t] = x[t] - before[t] - up * scale * coded[len - 1 - t];
        }
        code_join(bs, turn, want, a, st->step, fix);
    } else {
        SpeechPerfectRise(turn, x, rise);
        for (int t = 0; t < SLOPE; t++) {
            float up = first_slope(turn, t, left), down = first_slope(turn, -1 - t, left);
            before[t] = down * (first ? up * x[-1 - t] + down * x[t] : st->tail[t]);
            if (!first)
                out[-1 - t] -= down * scale * coded[len - 1 - t] + rise[t];
        }
        if (!first)
            settle(st, out, x, SLOPE, false, a);
    }
    PutBit(bs, (uint32_t)noise, 3);
    PutBit(bs, (uint32_t)index, 7);
    if (flag)
        PutBit(bs, reset, 1);
    UsacCopyBits(bs, data, bits);
    st->context = st->flagged = st->block = true;

    for (int t = 0; t < len; t++)
        out[t] = scale * coded[len - 1 - t];
    SpeechPerfectRise(turn, x + len, rise);
    for (int t = 0; t < SLOPE; t++) {
        st->tail[t] = out[len - 1 - t];
        out[t] = first_slope(turn, t, left) * out[t] + before[t];
        out[len - 1 - t] = SpeechSlope(turn, t) * out[len - 1 - t] + rise[t];
    }
    for (int t = 0; t < 2 * SLOPE; t++)
        out[t] += fix[t];
    settle(st, out + len, x + len, len, true, f->shape[q + len / QUARTER].a);
}

/* Adds the weighted error of len samples from quarter q on and how unlike they
 * sound. A cost that has reached limit already is not completed. */
static void judge(const Frame *f, Attempt *to, const float *out, int q, int len, float limit)
{
    for (int i = 0; i < len / SUB; i++) {
        int sub = q * SUBFRAMES + i;
        float miss[ORDER + SUB], left[SUB];
        for (int t = 0; t < ORDER + SUB; t++)
            miss[t] = f->x[sub * SUB + t - ORDER] - out[i * SUB + t - ORDER];
        SpeechAllZero(f->weight[sub], miss + ORDER, left, SUB);
        float err = SpeechDot(left, left, SUB);
        to->err += err;
        to->cost += 12.8f * fast_log2((err + WEIGHTED_FLOOR) / (f->energy[sub] + WEIGHTED_FLOOR));
    }
    for (int i = 0; i < len / QUARTER && to->cost < limit; i++) {
        float loudness[2][BANDS], unlike = 0.0f;
        SpeechLoudness(SPEECH_TABLES(f->sp)->turn, out - SLOPE + i * QUARTER, loudness);
        for (int k = 0; k < 2; k++)
            unlike = SpeechUnlike(f->loudness[2 * (q + i) + k], loudness[k], BANDS, unlike);
        to->cost += 6.0f * unlike;
    }
}

/* Changes the end of a block before x[0] so that pulses can follow. */
static void end_block(BitStream *bs, const float *turn, UsacSpeechState *st, float *out, const float *x, const float *a)
{
    float want[SLOPE], rise[SLOPE], fix[2 * SLOPE];

    SpeechPerfectRise(turn, x, rise);
    for (int t = 0; t < SLOPE; t++) {
        out[-1 - t] -= rise[t];
        want[SLOPE - 1 - t] = x[-1 - t] - out[-1 - t];
    }
    code_join(bs, turn, want, a, st->step, fix);
    for (int t = 0; t < SLOPE; t++)
        out[t - SLOPE] += fix[t];
    settle(st, out, x, SLOPE, false, a);
}

/* Starts an attempt from another; room gets the end of its output. */
static BitStream resume(const Attempt *from, Attempt *to, float *room)
{
    *to = *from;
    memcpy(room, to->st.out, sizeof(to->st.out));
    return (BitStream){ to->data, sizeof(to->data), (uint32_t)to->bits };
}

/* Accounts for len samples from quarter q on, which end the output in room. */
static void conclude(const Frame *f, Attempt *to, const BitStream *bs, const float *room, int q, int len, float limit)
{
    memcpy(to->st.out, room + len, sizeof(to->st.out));
    to->cost += (float)((int)bs->currentBit - to->bits);
    to->bits = (int)bs->currentBit;
    judge(f, to, room + USAC_SPEECH_OUT, q, len, limit);
}

/* Appends a block of len samples. */
static void extend_block(const Frame *f, const Attempt *from, Attempt *to, int q, int len, int target, float limit)
{
    float room[USAC_SPEECH_OUT + LONGEST];
    BitStream bs = resume(from, to, room);

    code_block(f, &to->st, room + USAC_SPEECH_OUT, &bs, q, len, target);
    conclude(f, to, &bs, room, q, len, limit);
}

/* Appends a quarter with pulses. Apart from blocks, whose buffers would add to the
 * stack that the search for pulses needs. */
static void extend_pulses(const Frame *f, const Attempt *from, Attempt *to, int q)
{
    float room[USAC_SPEECH_OUT + QUARTER], *out = room + USAC_SPEECH_OUT, unused = 0.0f;
    const float *x = f->x + q * QUARTER;
    UsacSpeechState *st = &to->st;
    BitStream bs = resume(from, to, room);

    if (st->block)
        end_block(&bs, SPEECH_TABLES(f->sp)->turn, st, out, x, f->shape[q].a);
    st->block = false;
    code_quarter(&bs, st, x, &f->shape[q], &f->shape[q + 1], f->mode, f->sp->shift, f->sp->work, out, &unused, NULL);
    conclude(f, to, &bs, room, q, QUARTER, HUGE_VALF);
}

/* Codes a frame from what suits each part: pulses or a block for a quarter, or a
 * block for a half. The first attempt has the state before; returns that after. */
static UsacSpeechState *code_mixed(UsacSpeech *sp, const float *x, float set[QUARTERS + 1][ORDER],
                                   const uint8_t *setData, const int *setEnd, bool brief, int budget, BitStream *bs)
{
    enum { HEADER = 3 + 5 + 3, PULSES_COST = 30 };
    Frame f = { .sp = sp, .x = x, .left = brief ? SLOPE / 2 : SLOPE, .mode = pick_mode(budget), .start = !sp->now };
    Attempt *best = &sp->attempt[0], *spare[3] = { &sp->attempt[1], &sp->attempt[2], &sp->attempt[3] };
    uint8_t data[HALF_BYTES];
    int room = budget - HEADER - setEnd[3], kind[QUARTERS], bits[2];
    float err = 0.0f, ref = 0.0f;
    UsacSpeechState *st = &best->st;
    float aw[ORDER + 1];
    bool alias = st->block;

    st->flagged = false;
    st->context = sp->now && st->context && !sp->independent;
    for (int q = 0; q <= QUARTERS; q++) {
        shape_from_set(&f.shape[q], set[q]);
        weighted(f.shape[q].a, DECODER_WEIGHT, aw);
        SpeechFilterGains(SPEECH_TABLES(sp)->turn, aw, f.gain[q]);
    }
    for (int i = 0; i < SUBS; i++) {
        const Shape *from = &f.shape[i / SUBFRAMES];
        Shape mid;
        float part = ((float)(i % SUBFRAMES) + 0.5f) / SUBFRAMES, left[SUB];
        for (int n = 0; n < ORDER; n++)
            mid.cosine[n] = from[0].cosine[n] + part * (from[1].cosine[n] - from[0].cosine[n]);
        shape_from_cosines(&mid);
        weighted(mid.a, WEIGHT, f.weight[i]);
        SpeechAllZero(f.weight[i], x + i * SUB, left, SUB);
        ref += f.energy[i] = SpeechDot(left, left, SUB);
    }
    for (int q = 0; q < QUARTERS; q++)
        SpeechLoudness(SPEECH_TABLES(sp)->turn, x + q * QUARTER - SLOPE, f.loudness + 2 * q);

    /* A block would spread an attack over all its time, and its end overlaps the
     * start of the next quarter. */
    bool attack[QUARTERS] = {0};
    float past = f.energy[0];
    for (int i = 1; i < SUBS; i++) {
        if (f.energy[i] > ATTACK_RATIO * (past + WEIGHTED_FLOOR))
            attack[i / SUBFRAMES] = attack[(i - 1) / SUBFRAMES] = true;
        past = 0.5f * (past + f.energy[i]);
    }

    for (int h = 0; h < 2; h++) {
        /* the filter in the middle of a half is not sent for one block */
        int saved = h ? setEnd[3] - setEnd[1] : setEnd[1] - setEnd[2];

        memset(&best->cost, 0, sizeof(*best) - offsetof(Attempt, cost));
        Attempt *start = best;
        for (int q = 2 * h; q < 2 * h + 2; q++) {
            Attempt *pulses = spare[0], *block = spare[1];
            if (attack[q]) {
                extend_pulses(&f, best, pulses, q);
                kind[q] = 0;
                spare[0] = spare[2];
                spare[2] = best = pulses;
                continue;
            }
            extend_block(&f, best, block, q, QUARTER, (room - best->bits) / (QUARTERS - q), HUGE_VALF);
            /* What pulses would cost more, fitted to speech. They take the most
             * time and win where a block did badly or they won just before. */
            float limit = block->cost - PULSES_COST;
            float margin = 110.0f + (best->st.block ? 80.0f : 0.0f) + 0.3f * sp->margin - (block->cost - best->cost) / 3.0f;
            kind[q] = 1;
            if (margin <= -40.0f) {
                extend_pulses(&f, best, pulses, q);
                kind[q] = pulses->cost >= limit;
                margin = fmaxf(pulses->cost - limit, -200.0f);
            }
            sp->margin = fminf(margin, 200.0f);
            best = spare[kind[q]];
            spare[kind[q]] = spare[2];
            spare[2] = best;
        }
        /* one block for both hardly ever beats pulses twice */
        if (kind[2 * h] + kind[2 * h + 1] && !attack[2 * h] && !attack[2 * h + 1]) {
            Attempt *whole = spare[0];
            extend_block(&f, start, whole, 2 * h, 2 * QUARTER, room / (2 - h) + saved, best->cost + (float)saved);
            if (whole->cost - (float)saved < best->cost) {
                spare[0] = best;
                best = whole;
                kind[2 * h] = kind[2 * h + 1] = 2;
            }
        }
        spare[2] = start;
        err += best->err;
        bits[h] = best->bits;
        room -= best->bits - (kind[2 * h] == 2 ? saved : 0);
        if (!h)
            memcpy(data, best->data, HALF_BYTES);
    }
    alias = sp->now ? alias != (kind[0] > 0) : !kind[0];

    PutBit(bs, (uint32_t)f.mode, 3);
    PutBit(bs, (uint32_t)(kind[0] < 2 ? kind[0] + 2 * kind[1] + (kind[2] < 2 ? 4 * kind[2] + 8 * kind[3] : 20)
                          : kind[2] < 2 ? 16 + kind[2] + 2 * kind[3] : 24), 5);
    PutBit(bs, 0, 1);               /* no post filter */
    PutBit(bs, sp->now, 1);
    PutBit(bs, alias, 1);
    for (int h = 0; h < 2; h++)
        UsacCopyBits(bs, h ? best->data : data, bits[h]);
    /* sets 4, 0, 2, then 1 and 3 if there */
    for (int k = 0; k < setEnd[3]; k++)
        if (k < setEnd[2] || kind[k < setEnd[1] ? 0 : 2] < 2)
            PutBit(bs, setData[k >> 3] >> (7 - (k & 7)) & 1, 1);
    if (!sp->now && alias) {
        PutBit(bs, brief, 1);
        alias_before(bs, x, f.left, f.shape[0].a, err / FRAME_LEN);
    }
    st = &best->st;
    st->noise = err / FRAME_LEN;
    st->source = ref / FRAME_LEN;
    return st;
}

/* ---- frames ---- */

static UsacSpeechState *code_frame(UsacSpeech *sp, UsacSpeechState *st, const float *x, bool brief, int budget, BitStream *bs)
{
    float want[QUARTERS + 1][ORDER], set[QUARTERS + 1][ORDER];
    bool start = !sp->now;
    int setEnd[QUARTERS];
    uint8_t setData[48];
    BitStream setBits;
    Shape from, to;
    float err = 0.0f, ref[2] = {0};
    int mode = pick_mode(budget);

    for (int q = start ? 0 : 1; q <= QUARTERS; q++)
        analyze(sp, x + q * QUARTER, want[q]);
    if (!start)
        memcpy(set[0], st->set, sizeof(st->set));
    InitBitStream(&setBits, setData, sizeof(setData));
    code_sets(&setBits, want, start, set, setEnd);
    memcpy(st->set, set[4], sizeof(st->set));
    shape_from_set(&from, set[0]);
    if (start) {
        /* Taking the normal frame before for perfect spares its decoding. */
        memset(st, 0, sizeof(*st));
        memcpy(st->set, set[4], sizeof(st->set));
        float pre[ORDER + USAC_SPEECH_PAST];
        SpeechPreEmphasis(x - ORDER - USAC_SPEECH_PAST, ORDER + USAC_SPEECH_PAST, pre);
        SpeechAllZero(from.a, pre + ORDER, st->exc, USAC_SPEECH_PAST);
        memcpy(st->pre, pre + USAC_SPEECH_PAST, sizeof(st->pre));
        memcpy(st->out, x - USAC_SPEECH_OUT, sizeof(st->out));
    }

    if (sp->mixed)
        return code_mixed(sp, x, set, setData, setEnd, brief, budget, bs);
    PutBit(bs, (uint32_t)mode, 3);
    PutBit(bs, 0, 5);               /* speech in all quarters */
    PutBit(bs, 0, 1);               /* the decoder's post filter only loses quality here */
    PutBit(bs, !start, 1);
    PutBit(bs, start, 1);           /* aliasing correction present */
    for (int q = 0; q < QUARTERS; q++) {
        float room[USAC_SPEECH_OUT + QUARTER];
        shape_from_set(&to, set[q + 1]);
        memcpy(room, st->out, sizeof(st->out));
        code_quarter(bs, st, x + q * QUARTER, &from, &to, mode, sp->shift, sp->work, room + USAC_SPEECH_OUT, &err, ref);
        memcpy(st->out, room + QUARTER, sizeof(st->out));
        if (start && q == 0)
            st->noise = err / QUARTER;
        from = to;
    }
    UsacCopyBits(bs, setData, (int)setBits.currentBit);
    if (start) {
        PutBit(bs, brief, 1);
        shape_from_set(&from, set[0]);
        alias_before(bs, x, brief ? SLOPE / 2 : SLOPE, from.a, st->noise);
    }
    st->noise = err / FRAME_LEN;
    st->source = ref[0] / FRAME_LEN;
    return st;
}

/* Smooths over about a second. */
static void track(float *mean, float value)
{
    *mean += (value - *mean) * (1.0f / 16);
}

/* Tries the next frame as speech. Music comes out worse for it though its
 * waveform may be matched better, so the choice looks for what is typical of
 * speech: a level that keeps changing and loud parts that are well predicted. */
static void try_speech(faacEncStruct *h, UsacSpeech *sp, bool brief, float energy, int budget, int limit)
{
    float *x = h->freqBuff[0];
    UsacSpeechState *trial = &sp->attempt[0].st;
    BitStream bs;

    *trial = sp->state;
    memcpy(x, h->audioFIFO[0][FIFO_CURR], FRAME_LEN * sizeof(*x));
    memcpy(x + FRAME_LEN, h->audioFIFO[0][FIFO_AHEAD1], FRAME_LEN * sizeof(*x));

    InitBitStream(&bs, sp->data[!sp->slot], sizeof(sp->data[0]));
    trial = code_frame(sp, trial, x + BEFORE, brief, budget, &bs);
    sp->nextBits = (int)bs.currentBit;

    track(&sp->sent, energy);
    track(&sp->lost, energy * fminf(trial->noise / (trial->source + 1.0f), 1.0f));
    float snr = 10.0f * log10f((sp->sent + 1.0f) / (sp->lost + 1.0f));
    sp->talking = sp->mixed || snr > 4.5f + 3.3f * (float)budget / FRAME_LEN - (sp->talking ? 1.0f : 0.0f);
    if (sp->talking && sp->nextBits + USAC_SPEECH_FRAME_BITS(h) <= limit) {
        sp->next = true;
        sp->state = *trial;
    }
}

void UsacSpeechPlan(faacEncStruct *h, CoderInfo *ci)
{
    /* Normal frames make better use of a larger budget than speech frames do. An
     * average bitrate keeps one up on what pauses save; a reservoir only lends. */
    enum { MAX_PULSE_BUDGET = 2000, MAX_MIXED_BUDGET = 2300, MAX_SAVED_BUDGET = 1700 };
    /* a filter that a half does without adds its bits */
    _Static_assert(MAX_MIXED_BUDGET + 8 * 48 <= 8 * USAC_SPEECH_HALF_BYTES, "half frames must fit");
    UsacSpeech *sp = h->usac->speech;
    const float *current = h->audioFIFO[0][FIFO_CURR], *ahead = h->audioFIFO[0][FIFO_AHEAD1];
    RateControl *rc = &h->rc;
    bool brief = ci->block_type == ONLY_SHORT_WINDOW;

    sp->work = h->gpsyInfo.sharedWorkBuffLong;
    sp->before = sp->now;
    sp->now = sp->next;
    sp->bits = sp->nextBits;
    sp->slot = !sp->slot;
    sp->next = sp->plain = false;
    sp->independent = (h->usac->frame + 1) % USAC_INDEPENDENT_PERIOD == 0;

    if (sp->before && !sp->now && sp->state.block) {
        /* The last block's window would have to know of the short ones. */
        if (brief)
            ci->block_type = ONLY_LONG_WINDOW;
        sp->plain = true;
        brief = false;
    } else if (sp->before && !sp->now) {
        BitStream bs;
        InitBitStream(&bs, sp->alias, sizeof(sp->alias));
        alias_after(&bs, &sp->state, h->audioFIFO[0][FIFO_PAST] + BEFORE, brief ? SLOPE / 2 : SLOPE);
        sp->aliasBits = (int)bs.currentBit;
    }

    float energy = SpeechDot(current + BEFORE, current + BEFORE, FRAME_LEN - BEFORE) + SpeechDot(ahead, ahead, BEFORE);
    float level = 10.0f * log10f(energy / FRAME_LEN + 1e-3f);
    sp->loudest = fmaxf(sp->loudest - 0.1f, level);
    sp->quietest = fmaxf(fminf(sp->quietest + 0.15f, level), sp->loudest - 50.0f);

    int limit = AAC_MAX_BITS_PER_CH, budget = rc->frameBudget;
    if (rc->resMean) {
        int fill = sp->now ? RateControlReservoirAfter(rc, sp->bits + USAC_SPEECH_FRAME_BITS(h)) : rc->resFill;
        limit = rc->resMean + fill;
        budget = rc->resMean + (sp->mixed ? fill / 8 - USAC_SPEECH_FRAME_BITS(h) : fill / 16);
    } else {
        budget += rc->balance / rc->amort;
    }
    if (h->config.maxBitRate)
        limit = min(limit, (int)((unsigned long long)h->config.maxBitRate * FRAME_LEN / h->sampleRate));

    /* Pauses cost a normal frame next to nothing. But if speech sets in right
     * after one, the overlap of the two would spread it into the pause. */
    float onset = 10.0f * log10f(SpeechDot(ahead + BEFORE, ahead + BEFORE, SLOPE) / SLOPE + 1e-3f);
    float loud = onset > level + 15.0f ? onset : level;
    if (sp->mixed ? loud > max(0.0f, sp->loudest - 50.0f) : loud > max(20.0f, sp->loudest - 30.0f)) {
        track(&sp->swing, fminf(fabsf(level - sp->level), 15.0f));
        bool likely = sp->swing > (sp->talking ? 4.0f : 4.5f) && budget < MAX_PULSE_BUDGET;
        /* Blocks match music as well as speech, so their error tells nothing.
         * But little music has pauses as deep, and a level that changes as much. */
        if (sp->mixed) {
            sp->talking = sp->swing > (sp->talking ? 3.5f : 5.5f) && sp->loudest - sp->quietest > (sp->talking ? 40.0f : 45.0f);
            likely = sp->talking && budget < (rc->resMean ? MAX_MIXED_BUDGET : MAX_SAVED_BUDGET);
        }
        if (likely)
            try_speech(h, sp, brief, energy, budget, limit);
    }
    sp->level = level;

    if (sp->now) {
        ci->block_type = ONLY_SHORT_WINDOW; /* what the format counts it as */
        ci->window_shape = SINE_WINDOW;
    }
}

#endif
