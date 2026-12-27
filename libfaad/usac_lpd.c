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

/* Synthesis side of the linear-prediction mode of USAC. */
#include <stddef.h>
#include "usac_lpd.h"
#include "usac_lpd_tables.h"

#ifndef FAAD_DISABLE_USAC

#define PI 3.14159265358979f
#define ORDER 16
#define SUB 64
#define EMPH 0.68f
#define MAX_ALIAS USAC_LPD_MAX_ALIAS
/* Samples before the frame that decoding it may change or filter from. */
#define LEAD (MAX_ALIAS + ORDER + 1)
/* Far above anything valid. Damaged data can make the filters diverge. */
#define LIMIT 1048576.0f
/* The post filter reads half a lag and 96 samples back, with only a lag kept. */
_Static_assert(USAC_LPD_LAG_MAX >= 192, "the core rate limit is too low");

enum { NOTHING, SPEECH, TRANSFORM };

/* Work area of a frame; sample 0 is the start of its signal. */
typedef struct {
    float s[LEAD + 1024];
    uint16_t lag[8 + 16 + 1]; /* post filter parameters from 8 subframes before it */
    float gain[8 + 16 + 1];
} Work;

/* The filter of one set of frequencies. */
typedef struct {
    int32_t cosine[ORDER]; /* times 2^30 */
    float a[ORDER + 1];
} Shape;

static inline float limit(float v)
{
    return v > LIMIT ? LIMIT : v < -LIMIT ? -LIMIT : v;
}

static float power10(float v)
{
    return expf(2.30258509f * v);
}

/* a * q for q in units of 2^-30, |a| < 2^55, in products of 32 bits each */
static inline int64_t scale30(int64_t a, int32_t q)
{
    return (int64_t)(int32_t)(a >> 24) * q / 64 + ((int64_t)(int32_t)(a & 0xffffff) * q >> 30);
}

/* In integers because clusters of low frequencies make the response at 0 a small
 * difference of large coefficients: rounding in the products would show, while
 * rounding the result to float does not. Coefficients stay below 2^14. */
static void shape_from_cosines(Shape *f)
{
    int64_t poly[2][ORDER + 4];
    int h, i, j;

    memset(poly, 0, sizeof poly);
    for (h = 0; h < 2; h++) {
        int64_t *p = poly[h] + 2; /* zeros in front spare the bounds checks */
        p[0] = 1 << 28;
        for (i = 0; i < ORDER / 2; i++)
            for (j = 2 * i + 2; j > 0; j--)
                p[j] += p[j - 2] - 2 * scale30(p[j - 1], f->cosine[2 * i + h]);
    }
    for (j = 0; j <= ORDER; j++)
        f->a[j] = 0x1p-29f * (float)(poly[0][j + 2] + poly[0][j + 1] + poly[1][j + 2] - poly[1][j + 1]);
}

static void shape_from_set(Shape *f, const float *set)
{
    int i;
    for (i = 0; i < ORDER; i++) {
        float s = sinf(0.5f * PI / 6400 * set[i]);
        f->cosine[i] = (int32_t)((1 << 30) - (int64_t)(0x1p31f * s * s));
    }
    shape_from_cosines(f);
}

static void weighted(const float *a, float *aw)
{
    float g = 1;
    int i;
    for (i = 0; i <= ORDER; i++) {
        aw[i] = g * a[i];
        g *= 0.92f;
    }
}

/* 1/A in place; y[-16..-1] is the memory, and len a multiple of four. Four samples
 * share a pass over it, as in a single one every product waits for the last. */
static void all_pole(const float *a, float *y, int len)
{
    float b[ORDER + 4] = { 0 };
    const float *end = y + len;
    int i;
    memcpy(b, a, (ORDER + 1) * sizeof *b);
    for (; y < end; y += 4) {
        float v0 = y[0], v1 = y[1], v2 = y[2], v3 = y[3];
        for (i = ORDER; i > 0; i--) {
            float past = y[-i];
            v0 -= b[i] * past;
            v1 -= b[i + 1] * past;
            v2 -= b[i + 2] * past;
            v3 -= b[i + 3] * past;
        }
        y[0] = v0 = limit(v0);
        y[1] = v1 = limit(v1 - b[1] * v0);
        y[2] = v2 = limit(v2 - b[2] * v0 - b[1] * v1);
        y[3] = limit(v3 - b[3] * v0 - b[2] * v1 - b[1] * v2);
    }
}

/* Excitation behind the output s, which reaches back 17 more samples. */
static void residual(const float *a, const float *s, float *e, int len)
{
    float b[ORDER + 2];
    int n, i;

    b[0] = 1;
    for (i = 1; i <= ORDER; i++)
        b[i] = a[i] - EMPH * a[i - 1];
    b[ORDER + 1] = -EMPH * a[ORDER];
    for (n = 0; n < len; n++) {
        float v = 0;
        for (i = 0; i <= ORDER + 1; i++)
            v += b[i] * s[n - i];
        e[n] = limit(v);
    }
}

/* Zero-input continuation z[0..len-1] of the output before s; z has 16 samples
 * of room in front. */
static void ringing(const float *a, const float *s, float *z, int len)
{
    float last = s[-1];
    int i;
    for (i = -ORDER; i < 0; i++)
        z[i] = s[i] - EMPH * s[i - 1];
    memset(z, 0, (size_t)len * sizeof *z);
    all_pole(a, z, len);
    for (i = 0; i < len; i++)
        z[i] = last = z[i] + EMPH * last;
}

/* Correction signal of 2 len samples from len lines, kept in the 400 values of
 * scratch. gain is the field sent next to a normal frame, or negative for the
 * gains of the last transform block. */
static const float *alias_signal(const UsacLpdState *st, const int16_t *line, int len,
                                 int gain, const float *a, float *scratch)
{
    float aw[ORDER + 1], *r = scratch + MAX_ALIAS + ORDER;
    float g = gain < 0 ? st->alias_gain : power10((float)gain / 28);
    int k;
    for (k = 0; k < len; k++) {
        scratch[k] = g * (float)line[k];
        if (gain < 0 && k < len / 4)
            scratch[k] *= st->emphasis[k * (st->block_len / len) / 8];
    }
    memset(r - ORDER, 0, ORDER * sizeof *r);
    imdct_cosine(scratch, r, len);
    memset(r + len, 0, (size_t)len * sizeof *r);
    weighted(a, aw);
    all_pole(aw, r, 2 * len);
    return r;
}

/* cos and sin of this rise from the middle to the end of a slope of 2 len samples:
 * s is its second half, and c its first half backwards. */
static UsacRotor slope(int len)
{
    float unit = PI / (float)(4 * len);
    return usac_rotor(unit * ((float)len + 0.5f), unit);
}

/* Slopes of length 2 len around s: s[-1 - j] holds what falls and after[j] how it
 * goes on (NULL: as its mirror image, like an inverse MDCT), s[j] what rises and
 * before[-1 - j] how it began (NULL: as the negated mirror image). */
static void cross_fade(float *s, const float *after, const float *before, int len)
{
    UsacRotor w = slope(len);
    int j;
    for (j = 0; j < len; j++) {
        float fall = s[-1 - j], rise = s[j];
        float fall_on = after ? after[j] : fall;
        float rise_from = before ? before[-1 - j] : -rise;
        s[-1 - j] = fall * w.s + rise_from * w.c;
        s[j] = fall_on * w.c + rise * w.s;
        usac_rotate(&w);
    }
}

/* s[0..] rises next to speech that stands: z is the speech's ringing. */
static void fade_from_speech(float *s, const float *z, int len)
{
    UsacRotor w = slope(len);
    int j;
    for (j = 0; j < len; j++) {
        s[j] = s[j] * w.s + z[j] * w.c * w.c + s[-1 - j] * w.c * w.s;
        usac_rotate(&w);
    }
}

static void add(float *a, const float *b, int len)
{
    int i;
    for (i = 0; i < len; i++)
        a[i] += b[i];
}

static float *exc_end(UsacLpdState *st)
{
    return st->exc + USAC_LPD_EXC_PAST;
}

static void exc_advance(UsacLpdState *st, int len)
{
    int keep = USAC_LPD_EXC_PAST + SUB - len, i;
    /* in parts that do not overlap: the ESP32's memmove goes byte by byte */
    for (i = 0; i < keep; i += len)
        memcpy(st->exc + i, st->exc + i + len, (size_t)(keep - i < len ? keep - i : len) * sizeof *st->exc);
}

/* One or two pulses of a track, sent with P position bits, behind the offset. A
 * pair sends one sign, and the other one by its order. */
static void pulse_pair(float *c, int count, int bits, int P, int offset)
{
    int first = bits & ((1 << P) - 1), second = bits >> P & ((1 << P) - 1);
    float sign = bits >> (count * P) & 1 ? -1.0f : 1.0f;

    if (count == 2) {
        c[4 * (offset + second)] += sign;
        if (first < second)
            sign = -sign;
    }
    c[4 * (offset + first)] += sign;
}

static void pulses(float *c, int count, int bits, int P, int offset)
{
    if (count < 3) {
        pulse_pair(c, count, bits, P, offset);
    } else {
        int upper = (bits >> (2 * P - 1) & 1) << (P - 1);
        pulse_pair(c, 2, bits, P - 1, offset + upper);
        pulse_pair(c, 1, bits >> (2 * P), P, offset);
    }
}

/* Four pulses with all positions, by how many are in the lower half; 0 stands for
 * none or all. */
static void four_pulses(float *c, int bits)
{
    int split = bits >> 14 & 3;

    if (split) {
        pulses(c, split, bits >> (13 - 3 * split), 3, 0);
        pulses(c, 4 - split, bits, 3, 8);
    } else {
        int offset = bits >> 10 & 8;
        pulse_pair(c, 2, bits, 2, offset + (bits >> 3 & 4));
        pulse_pair(c, 2, bits >> 6, 3, offset);
    }
}

static void pulse_vector(int mode, const uint16_t *field, float *c)
{
    static const uint8_t count[5][4] = {
        { 1, 1, 1, 1 }, { 2, 2, 1, 1 }, { 2, 2, 2, 2 }, { 3, 3, 2, 2 }, { 3, 3, 3, 3 },
    };
    int i;

    memset(c, 0, SUB * sizeof *c);
    if (mode == 6) {
        for (i = 0; i < 2; i++)
            pulses(c + 2 * field[2 * i] + i, 1, field[2 * i + 1], 4, 0);
    } else if (mode == 7) {
        int empty = field[0] ? 3 : 1;
        for (i = 0; i < 3; i++)
            pulses(c + i + (i >= empty), 1, field[1 + i], 4, 0);
    } else {
        for (i = 0; i < 4; i++)
            if (mode == 5)
                four_pulses(c + i, field[i]);
            else
                pulses(c + i, count[mode][i], field[i], 4, 0);
    }
}

/* Index as sent to a lag in quarter samples. A wide index also sets where the
 * narrow ones after it start. */
static int lag_from_index(int index, bool wide, int shift, int *low)
{
    int shortest = 34 + shift, half_from = 128 - shift, longest = 231 + 6 * shift, lag, quarters;

    if (!wide)
        return 4 * *low + index;
    quarters = 4 * (half_from - shortest);
    if (index < quarters)
        lag = 4 * shortest + index;
    else if (index - quarters < 2 * (160 - half_from))
        lag = 4 * half_from + 2 * (index - quarters);
    else
        lag = 4 * (160 + index - quarters - 2 * (160 - half_from));
    *low = lag / 4 - 8;
    if (*low < shortest)
        *low = shortest;
    if (*low + 15 > longest)
        *low = longest - 15;
    return lag;
}

/* Past excitation at a lag of T + f/4, in place: a short lag repeats itself. */
static void pitch_vector(float *e, int T, int f)
{
    int n, j;
    for (n = 0; n <= SUB; n++) {
        const float *p = e + n - T;
        float v = usac_lpd_interp[f] * p[0];
        for (j = 1; j < 16; j++)
            v += usac_lpd_interp[4 * j + f] * p[j] + usac_lpd_interp[4 * j - f] * p[-j];
        if (f)
            v += usac_lpd_interp[64 - f] * p[-16];
        e[n] = v;
    }
}

static void speech_quarter(UsacLpdState *st, const UsacLpdFrame *f, int q, const Shape *start,
                           const Shape *end, float distance, float *s, uint16_t *lags, float *gains)
{
    int subframes = st->n / 256, longest = 231 + 6 * st->lag_shift, i, n, low = 0;
    float steady = 1.25f - distance / 400000;
    float *e = exc_end(st);
    float c[1 + SUB + 1], p[ORDER + SUB];
    Shape mid;

    steady = steady < 0 ? 0 : steady > 1 ? 1 : steady;
    c[0] = c[SUB + 1] = 0;
    for (n = 0; n < ORDER; n++)
        p[n] = s[n - ORDER] - EMPH * s[n - ORDER - 1];

    for (i = 0; i < subframes; i++, s += SUB) {
        const UsacLpdSubframe *sf = &f->sub[q][i];
        int lag = lag_from_index(sf->lag, i == 0 || (i == 2 && subframes == 4), st->lag_shift, &low);
        int T = lag >> 2, frac = lag & 3, rounded = T + (frac == 3);
        float gp = USAC_LPD_PITCH_UNIT * (float)usac_lpd_pitch_gain[sf->gain];
        float *cc = c + 1;
        float ec = 0.01f, ep = 0, eq, voicing, gc, smooth, blend, k, last;

        pitch_vector(e, T, frac);
        if (sf->smooth) {
            float before = e[-1];
            for (n = 0; n < SUB; n++) {
                float v = 0.18f * (before + e[n + 1]) + 0.64f * e[n];
                before = e[n];
                e[n] = v;
            }
        }

        pulse_vector(f->pulse_mode, sf->pulses, cc);
        for (n = SUB - 1; n > 0; n--)
            cc[n] -= 0.3f * cc[n - 1];
        for (n = rounded; n < SUB; n++)
            cc[n] += 0.85f * cc[n - rounded];

        for (n = 0; n < SUB; n++) {
            ec += cc[n] * cc[n];
            ep += e[n] * e[n];
        }
        gc = usac_lpd_code_gain[sf->gain] * power10((float)(18 + 12 * f->energy[q]) / 20) /
             sqrtf(ec / SUB);
        ep *= gp * gp;
        eq = gc * gc * ec;
        voicing = (ep - eq) / (ep + eq);

        smooth = gc;
        if (smooth < st->smooth_gain) {
            smooth *= 1.19f;
            if (smooth > st->smooth_gain)
                smooth = st->smooth_gain;
        } else {
            smooth /= 1.19f;
            if (smooth < st->smooth_gain)
                smooth = st->smooth_gain;
        }
        st->smooth_gain = smooth;
        blend = steady * 0.5f * (1 - voicing);
        smooth = blend * smooth + (1 - blend) * gc;
        k = 0.125f * (1 + voicing);

        for (n = 0; n < SUB; n++) {
            float v = gp * e[n];
            p[ORDER + n] = v + smooth * (cc[n] - k * (cc[n - 1] + cc[n + 1]));
            e[n] = limit(v + gc * cc[n]);
        }
        for (n = 0; n < ORDER; n++)
            mid.cosine[n] = (int32_t)(((int64_t)start->cosine[n] * (2 * (subframes - i) - 1) +
                                       (int64_t)end->cosine[n] * (2 * i + 1)) / (2 * subframes));
        shape_from_cosines(&mid);
        all_pole(mid.a, p + ORDER, SUB);
        last = s[-1];
        for (n = 0; n < SUB; n++)
            s[n] = last = p[ORDER + n] + EMPH * last;
        memcpy(p, p + SUB, ORDER * sizeof *p);

        exc_advance(st, SUB);
        lags[i] = (uint16_t)(rounded < longest ? rounded : longest);
        gains[i] = gp;
    }
}

/* 1/|Aw| at the angle whose cosine and sine these are. */
static float weight_gain(const float *aw, float c, float s)
{
    float re = aw[ORDER], im = 0, power;
    int i;
    for (i = ORDER - 1; i >= 0; i--) {
        float t = re * c + im * s + aw[i];
        im = im * c - re * s;
        re = t;
    }
    power = re * re + im * im;
    return 1 / sqrtf(power > 1e-8f ? power : 1e-8f);
}

/* A block's samples from its own folding point to the next, not windowed. The
 * rest of the inverse MDCT are their mirror images. work and x are scratch. */
static void transform_block(UsacLpdState *st, const UsacLpdFrame *f, int q,
                            const Shape *start, const Shape *end, uint32_t *seed,
                            float *work, float *x, float *s)
{
    const int16_t *line = f->line + f->lines[q];
    int quarter = st->n / 4, m = f->span[q] * quarter, bands = quarter / 4, width = m / bands;
    int i, k, b, stop;
    float noise = (float)(8 - f->noise[q]) / 16, g, energy = 0, peak, block[32];
    float aw0[ORDER + 1], aw1[ORDER + 1], before = 0;
    UsacRotor w;

    for (k = 0; k < m; k++)
        x[k] = line[k];
    for (i = m / 6; i < m; i += 8) {
        stop = i + 8 < m ? i + 8 : m;
        for (k = i; k < stop && line[k] == 0; k++)
            ;
        if (k == stop)
            for (k = i; k < stop; k++)
                x[k] = usac_noise(seed) ? -noise : noise;
    }

    peak = 0;
    for (b = 0; b < m / 32; b++) {
        block[b] = 0.01f;
        for (k = 8 * b; k < 8 * b + 8; k++)
            block[b] += x[k] * x[k];
        if (block[b] > peak)
            peak = block[b];
    }
    g = 0.1f;
    for (b = 0; b < m / 32; b++) {
        float r = sqrtf(block[b] / peak);
        if (r > g)
            g = r;
        st->emphasis[b] = g;
        for (k = 8 * b; k < 8 * b + 8; k++)
            x[k] *= g;
    }

    for (k = 0; k < m; k++)
        energy += x[k] * x[k];
    g = power10((float)f->gain[q] / 28) / sqrtf(0.01f + energy);
    st->block_len = (uint16_t)m;
    /* (2/F)(G/2) sqrt(F/M) with G = g M/2 */
    st->alias_gain = 0.5f * g * sqrtf((float)m / (float)(st->n / 8));

    weighted(start->a, aw0);
    weighted(end->a, aw1);
    w = usac_rotor(0.5f * PI / (float)bands, PI / (float)bands);
    for (b = 0; b < bands; b++) {
        float g0 = weight_gain(aw0, w.c, w.s), g1 = weight_gain(aw1, w.c, w.s);
        float direct = g * 2 * g0 * g1 / (g0 + g1), feedback = (g1 - g0) / (g0 + g1);
        for (k = b * width; k < (b + 1) * width; k++)
            x[k] = before = direct * x[k] + feedback * before;
        usac_rotate(&w);
    }

    imdct_cosine(x, work, m);
    for (i = 0; i < m; i++)
        s[i] = limit(-work[m - 1 - i]);
}

typedef struct {
    const float *past_end, *s;
} Signal;

static inline float at(const Signal *sig, int t)
{
    return (t < 0 ? sig->past_end : sig->s)[t];
}

static float correlate(const Signal *sig, int t, int u, int len)
{
    float sum = 0;
    int i;
    for (i = 0; i < len; i++)
        sum += at(sig, t + i) * at(sig, u + i);
    return sum;
}

/* Harmonic noise of the subframe at t0. */
static void comb_noise(const Signal *sig, int t0, int known_end, int T, float g, float *q)
{
    int t = t0 - 96, len = SUB + 96, half = T / 2, ahead;
    float x, y;

    if (g <= 0) {
        memset(q, 0, SUB * sizeof *q);
        return;
    }
    g = correlate(sig, t0, t0 - T, SUB) / (1e-6f + correlate(sig, t0 - T, t0 - T, SUB));
    g = g < 0 ? 0 : g > 1 ? 1 : g;

    x = 0.01f + correlate(sig, t, t, len);
    y = 0.01f + correlate(sig, t - half, t - half, len);
    if (0.01f + correlate(sig, t, t - half, len) > 0.95f * sqrtf(x) * sqrtf(y))
        T = half;

    ahead = known_end - T - t0;
    ahead = ahead < 0 ? 0 : ahead > SUB ? SUB : ahead;
    if (ahead > 0) {
        x = 0.01f + correlate(sig, t0, t0, ahead);
        y = 0.01f + correlate(sig, t0 + T, t0 + T, ahead);
        x = sqrtf(x / y);
        if (x < g)
            g = x;
    }
    for (t = 0; t < SUB; t++) {
        float back = at(sig, t0 + t - T);
        float other = t < ahead ? 0.5f * (back + at(sig, t0 + t + T)) : back;
        q[t] = 0.5f * g * (at(sig, t0 + t) - other);
    }
}

/* One side of the symmetric low-pass that the comb goes through. */
static const float lowpass[13] = {
    0.08825f, 0.08641f, 0.081074f, 0.072768f, 0.062294f, 0.050623f, 0.038774f, 0.027692f,
    0.01813f, 0.010578f, 0.005221f, 0.001946f, 0.000385f,
};

/* Writes the output frame, which starts n/2 before the signal frame. */
static void post_filter(UsacLpdState *st, const Work *w, int known_end, float *out)
{
    Signal sig = { st->past + USAC_LPD_PAST, w->s + LEAD };
    float q[12 + 2 * SUB];
    int half = st->n / 2, first = 8 - half / SUB, k, i, j;

    for (k = 0; k < st->n / SUB; k++) {
        int t0 = k * SUB - half, next = first + k + 1;
        memcpy(q, st->comb, sizeof st->comb);
        comb_noise(&sig, t0 + SUB, known_end, w->lag[next], w->gain[next], q + 12 + SUB);
        for (i = 0; i < SUB; i++) {
            const float *c = q + 12 + i;
            float v = lowpass[0] * c[0];
            for (j = 1; j <= 12; j++)
                v += lowpass[j] * (c[j] + c[-j]);
            *out++ = at(&sig, t0 + i) - v;
        }
        memcpy(st->comb, q + SUB, sizeof st->comb);
    }
}

void usac_lpd_init(UsacLpdState *st, int n, uint32_t core_rate)
{
    int i, shift;

    memset(st, 0, sizeof *st);
    st->n = (uint16_t)n;
    /* the ends of the range where the lag table makes sense */
    if (core_rate > USAC_LPD_RATE_MAX)
        core_rate = USAC_LPD_RATE_MAX;
    shift = (int)((34 * core_rate + 6400) / 12800) - 34;
    /* a shorter lag than 16 would read ahead of the interpolation */
    st->lag_shift = (int16_t)(shift < -18 ? -18 : shift);
    for (i = 0; i < ORDER; i++)
        st->set[i] = 375.0f * (float)(i + 1);
    for (i = 0; i < 8; i++)
        st->lag[i] = SUB;
}

/* Forgets the signal but not the set of frequencies. */
static void forget(UsacLpdState *st)
{
    size_t from = offsetof(UsacLpdState, past);
    int i;
    memset((char *)st + from, 0, sizeof *st - from);
    for (i = 0; i < 8; i++)
        st->lag[i] = SUB;
    st->smooth_gain = 0;
    st->last = NOTHING;
}

static void work_begin(const UsacLpdState *st, Work *w)
{
    int i;
    memcpy(w->s, st->past + USAC_LPD_PAST - LEAD, LEAD * sizeof *w->s);
    memcpy(w->lag, st->lag, sizeof st->lag);
    memcpy(w->gain, st->pitch_gain, sizeof st->pitch_gain);
    for (i = 8; i < 25; i++) {
        w->lag[i] = SUB;
        w->gain[i] = 0;
    }
}

void usac_lpd_decode(UsacLpdState *st, const UsacLpdFrame *f, const float *tail,
                     bool tail_brief, uint32_t *seed, float *work, float *out)
{
    Work w;
    Shape shape[2];
    float mean[ORDER];
    const float *set = f->has_start_set ? f->set[0] : st->set, *next;
    float *past_end = st->past + USAC_LPD_PAST, *e = exc_end(st), *pend;
    int n = st->n, half = n / 2, F = n / 8, quarter = n / 4, q, i;

    if (tail) {
        forget(st);
        memcpy(past_end - half, tail, (size_t)half * sizeof *tail);
    }
    work_begin(st, &w);
    shape_from_set(&shape[0], set);
    pend = e - F;

    for (q = 0; q < 4; q += f->span[q] ? f->span[q] : 1) {
        const float *start = shape[0].a;
        const int16_t *line = f->alias[q] >= 0 ? f->line + f->alias[q] : NULL;
        bool joint = q == 0 && tail, was_speech = st->last != TRANSFORM && !joint;
        int len = joint && tail_brief ? F / 2 : F, gain = joint ? f->start_gain : -1;
        int span = f->span[q], sf = 8 + q * (quarter / SUB);
        float *s = w.s + LEAD + q * quarter;

        /* the frame's idea of what it follows may be wrong */
        if (q == 0 && (f->continues == joint || (joint && f->start_brief != tail_brief)))
            line = NULL;
        next = f->set[q + (span ? span : 1)];
        if (q == 0 && f->mean_set1) {
            for (i = 0; i < ORDER; i++)
                mean[i] = 0.5f * (set[i] + f->set[2][i]);
            next = mean;
        }
        shape_from_set(&shape[1], next);

        if (span)
            transform_block(st, f, q, &shape[0], &shape[1], seed, work, out, s);
        else
            memset(s, 0, (size_t)F * sizeof *s);
        if (!was_speech) {
            cross_fade(s, joint ? tail + half : NULL, NULL, len);
            add(s - F, pend, F);
            if (!span && line)
                add(s - len, alias_signal(st, line, len, gain, start, out), len);
            if (joint)
                residual(start, past_end - half, e - half, half - F);
            residual(start, s - F, pend, F);
        } else if (span) {
            ringing(start, s, out + ORDER, F);
            fade_from_speech(s, out + ORDER, F);
        }

        if (!span) {
            float d = 0;
            for (i = 0; i < ORDER; i++)
                d += (next[i] - set[i]) * (next[i] - set[i]);
            speech_quarter(st, f, q, &shape[0], &shape[1], d, s, w.lag + sf, w.gain + sf);
            if (!f->post_filter)
                memset(w.gain + sf, 0, (size_t)(quarter / SUB) * sizeof *w.gain);
            else if (!was_speech)
                for (i = 1; i <= (joint && tail_brief ? 1 : 2); i++) {
                    w.lag[sf - i] = w.lag[sf];
                    w.gain[sf - i] = w.gain[sf];
                }
        } else {
            int m = span * quarter, known = m - F;

            exc_advance(st, m);
            memset(pend, 0, (size_t)F * sizeof *pend);
            if (was_speech && line) {
                const float *r = alias_signal(st, line, F, gain, start, out);
                add(s, r, F);
                /* in the shortest block the rest meets the falling slope */
                add(m == 2 * F ? pend : s + F, r + F, F);
            }
            if (known > USAC_LPD_EXC_PAST - F)
                known = USAC_LPD_EXC_PAST - F;
            residual(shape[1].a, s + m - F - known, pend - known, known);
            if (was_speech && (f->post_filter || q == 0))
                for (i = 0; i < 2; i++) {
                    w.lag[sf + i] = w.lag[sf - 1];
                    w.gain[sf + i] = w.gain[sf - 1];
                }
        }
        st->last = span ? TRANSFORM : SPEECH;
        set = next;
        shape[0] = shape[1];
    }

    memcpy(past_end - F, w.s + LEAD - F, (size_t)F * sizeof *past_end);
    post_filter(st, &w, st->last == TRANSFORM ? n - F : n, out);

    i = half - SUB + USAC_LPD_LAG_MAX;
    memcpy(past_end - i, w.s + LEAD + n - i, (size_t)i * sizeof *past_end);
    memmove(st->set, set, sizeof st->set);
    memcpy(st->lag, w.lag + n / SUB, sizeof st->lag);
    memcpy(st->pitch_gain, w.gain + n / SUB, sizeof st->pitch_gain);
}

void usac_lpd_leave(UsacLpdState *st, bool brief, bool aliasing, float *out)
{
    Work w;
    int n = st->n, half = n / 2, F = n / 8, len = brief ? F / 2 : F, i;
    float *s = w.s + LEAD, *z = NULL;
    Shape shape;

    work_begin(st, &w);
    memcpy(s, out + half, (size_t)half * sizeof *s);
    if (st->last != TRANSFORM) {
        z = out + ORDER;
        shape_from_set(&shape, st->set);
        ringing(shape.a, s, z, len);
        for (i = 0; i < (brief ? 1 : 2); i++) {
            w.lag[8 + i] = w.lag[7];
            w.gain[8 + i] = w.gain[7];
        }
    }
    if (z && aliasing) {
        fade_from_speech(s, z, len);
        add(s, alias_signal(st, st->alias.line, len, st->alias.gain, shape.a, out), 2 * len);
    } else {
        /* the ringing at the start of out does not reach what is read here */
        cross_fade(s, z, out + half, len);
    }
    if (!z)
        add(s - F, exc_end(st) - F, F);
    memcpy(st->past + USAC_LPD_PAST - F, s - F, (size_t)F * sizeof *s);
    post_filter(st, &w, half, out);
    forget(st);
}
#endif
