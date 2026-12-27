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
#include <math.h>
#include <stdbool.h>

#include "blockswitch.h"
#include "fft.h"
#include "usac.h"
#include "usac_lpd.h"
#include "usac_lpd_dsp.h"
#include "usac_lpd_tables.h"
#include "util.h"

#if FAAC_ENCODER_USAC

const uint8_t usac_track_pulses[PULSE_MODES][4] = {
    { 1, 1, 1, 1 }, { 2, 2, 1, 1 }, { 2, 2, 2, 2 }, { 3, 3, 2, 2 }, { 3, 3, 3, 3 }, { 4, 4, 4, 4 },
};

/* Each step waits for the one before, so filters take turns. */
void SpeechAllPole(const float *filter, float *memory, int len, int filters)
{
    for (int n = 0; n < len; n += 4)
        for (int f = 0; f < filters; f++) {
            const float *a = filter + f * (ORDER + 1);
            float *y = memory + f * (ORDER + len) + ORDER, v[4];
            /* response of the first samples of a block to those before them */
            float h1 = -a[1], h2 = -a[2] + a[1] * a[1], h3 = -a[3] + 2.0f * a[1] * a[2] - a[1] * a[1] * a[1];

            for (int j = 0; j < 4; j++) {
                v[j] = y[n + j];
                for (int i = 4; i <= ORDER; i++)
                    v[j] -= a[i] * y[n + j - i];
            }
            for (int i = 1; i < 4; i++)
                for (int j = 0; j < i; j++)
                    v[j] -= a[i] * y[n + j - i];
            float out[4] = {
                v[0], v[1] + h1 * v[0], v[2] + h1 * v[1] + h2 * v[0], v[3] + h1 * v[2] + h2 * v[1] + h3 * v[0],
            };
            memcpy(y + n, out, sizeof(out));
        }
}

void SpeechSlide(const float *f, const float *x, int count, float *out)
{
    /* Four outputs at a time stay in registers. */
    for (int j = 0; j < BLOCK; j += 4) {
        const float *p = x + j;
        float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f, x0 = p[0], x1 = p[1], x2 = p[2], x3;
        int i = 0;

        for (; i + 4 <= count; i += 4) {
            float t = f[i];
            x3 = p[i + 3];
            s0 += t * x0; s1 += t * x1; s2 += t * x2; s3 += t * x3;
            t = f[i + 1];
            x0 = p[i + 4];
            s0 += t * x1; s1 += t * x2; s2 += t * x3; s3 += t * x0;
            t = f[i + 2];
            x1 = p[i + 5];
            s0 += t * x2; s1 += t * x3; s2 += t * x0; s3 += t * x1;
            t = f[i + 3];
            x2 = p[i + 6];
            s0 += t * x3; s1 += t * x0; s2 += t * x1; s3 += t * x2;
        }
        for (; i < count; i++) {
            float t = f[i];
            s0 += t * p[i]; s1 += t * p[i + 1]; s2 += t * p[i + 2]; s3 += t * p[i + 3];
        }
        out[j] = s0; out[j + 1] = s1; out[j + 2] = s2; out[j + 3] = s3;
    }
}

void SpeechAllZero(const float *a, const float *x, float *y, int len)
{
    float back[ORDER + 1];
    for (int i = 0; i <= ORDER; i++)
        back[i] = a[ORDER - i];
    for (int n = 0; n < len; n += BLOCK)
        SpeechSlide(back, x + n - ORDER, ORDER + 1, y + n);
}

float SpeechDot(const float *a, const float *b, int len)
{
    float v[BLOCK] = {0}, sum = 0.0f;
    int i = 0;
    for (; i + BLOCK <= len; i += BLOCK)
        for (int j = 0; j < BLOCK; j++)
            v[j] += a[i + j] * b[i + j];
    for (; i < len; i++)
        sum += a[i] * b[i];
    for (int j = 0; j < BLOCK; j++)
        sum += v[j];
    return sum;
}

int SpeechHighest(const float *v, int count)
{
    int best = 0;
    for (int i = 1; i < count; i++)
        best = v[i] > v[best] ? i : best;
    return best;
}

/* The match of all pairs of places is symmetric: row n holds those from n on, and a 0. */
enum { PAIRS = (SUB + 1) * (SUB + 2) / 2 };
static inline int pair_row(int n) { return n * (2 * SUB + 1 - n) / 2; } /* less the row's first n */

static void all_pairs(const float *phi, int n, float *row)
{
    const float *p = phi + pair_row(0) + n;

    for (int k = 0; k < n; p += SUB - k, k++)
        row[k] = *p;
    memcpy(row + n, phi + pair_row(n) + n, (size_t)(SUB - n) * sizeof(*row));
}

int SpeechSearchPulses(int mode, const float *h, const float *d, int *pos, int *sign, float *work)
{
    enum { PLACES = SUB / 4 };
    _Static_assert(PAIRS <= SHARED_WORK_LEN, "all pairs must fit the shared buffer");
    float *phi = work, rows[2][SUB] = {{0}}, turned[SUB], energy = 1e-9f, match = 0.0f;
    /* by track, then place: energy, sign and match of a pulse there */
    float c[SUB] = {0}, own[4][PLACES], way[4][PLACES], gain[4][PLACES];
    int track[MAX_PULSES], total = 0;

    phi[pair_row(SUB) + SUB] = 0.0f;
    for (int n = 0; n < SUB; n++)
        turned[n] = h[SUB - 1 - n];
    for (int n = SUB - 1; n >= 0; n--) {
        int t = n & 3, q = n >> 2;
        float *row = phi + pair_row(n), *next = phi + pair_row(n + 1);
        row[SUB] = 0.0f;
        for (int k = n; k < SUB; k++)
            row[k] = next[k + 1] + turned[n] * turned[k];
        own[t][q] = row[n];
        way[t][q] = d[n] >= 0.0f ? 1.0f : -1.0f;
        gain[t][q] = fabsf(d[n]);
    }
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < usac_track_pulses[mode][j]; i++)
            track[total++] = j;

    for (int step = 0; step < 2 * total; step++) {
        int i = step % total, t = track[i], best = 0;
        bool again = step >= total;
        float m[PLACES], e[PLACES];
        /* once all are placed, a pulse is taken out first */
        float *old = rows[0], *row = rows[1];
        float was = again ? (float)sign[i] : 0.0f;

        if (again) {
            all_pairs(phi, pos[i], old);
            match -= gain[t][pos[i] >> 2];
            energy -= 2.0f * was * c[pos[i]] - old[pos[i]];
        }
        /* pulses in one place share their sign, which is that of d */
        for (int q = 0; q < PLACES; q++) {
            float fit = match + gain[t][q], near = c[4 * q + t] - was * old[4 * q + t];
            e[q] = energy + 2.0f * way[t][q] * near + own[t][q];
            m[q] = fit * fit / e[q];
        }
        best = SpeechHighest(m, PLACES);
        match += gain[t][best];
        energy = e[best];

        int n = 4 * best + t;
        if (again && n == pos[i])
            continue;
        float s = way[t][best];
        pos[i] = n;
        sign[i] = (int)s;
        all_pairs(phi, n, row);
        for (int q = 0; q < SUB; q++)
            c[q] += s * row[q] - was * old[q];
    }
    return total;
}

void SpeechRespondSparse(const float *v, const float *h, float *y)
{
    float sum[4][SUB] = {{0}};
    for (int i = SUB - 1; i >= 0; i--) {
        float *to = sum[(SUB - 1 - i) & 3] + i;
        if (v[i] != 0.0f)
            for (int n = 0; n < SUB - i; n++)
                to[n] += v[i] * h[n];
    }
    for (int n = 0; n < SUB; n++)
        y[n] = (sum[0][n] + sum[1][n]) + (sum[2][n] + sum[3][n]);
}

void SpeechFilterDistances(const float *want, const float *weight, float *dist)
{
    int16_t at[256] = {0};

    memset(dist, 0, 256 * sizeof(*dist));
    for (int i = 0; i < ORDER; i++) {
        float target = want[i], scale = weight[i];
        for (int k = 0; k < 256; k++) {
            at[k] = (int16_t)(at[k] + usac_lpd_steps[i][k]);
            float off = target - USAC_LPD_STEP * (float)at[k];
            dist[k] += off * off * scale;
        }
    }
}

void SpeechGainDrops(float unit, float xy, float yy, float xc, float cc, float ycross, float *drop)
{
    for (int k = 0; k < 128; k++) {
        float a = (1.0f / 32768) * (float)usac_lpd_pitch_gain[k], b = unit * usac_lpd_code_gain[k];
        drop[k] = a * (2.0f * xy - a * yy) + b * (2.0f * xc - b * cc - 2.0f * a * ycross);
    }
}

void SpeechPreEmphasis(const float *x, int len, float *y)
{
    for (int i = 0; i < len; i++)
        y[i] = x[i] - EMPHASIS * x[i - 1];
}

void SpeechWindow(const float *x, const float *half, int len, float *y)
{
    SpeechPreEmphasis(x, len, y);
    for (int i = 0; i < len / 2; i++)
        y[i] *= half[i];
    for (int i = 0; i < len / 2; i++)
        y[len / 2 + i] *= half[len / 2 - 1 - i];
}

/* The common transform has no such size. x is used as scratch. */
static void fft256(const float *turn, float *x, float *y)
{
    enum { HALF = 128 };
    float a[2 * HALF], b[2 * HALF], t[2 * HALF];

    for (int n = 0; n < HALF; n++) {
        float c = n < HALF / 2 ? turn[16 * n] : -turn[2 * TURN - 16 * n], s = turn[abs(TURN - 16 * n)];
        float re = x[n] - x[HALF + n], im = x[2 * HALF + n] - x[3 * HALF + n];
        a[n] = x[n] + x[HALF + n];
        a[HALF + n] = x[2 * HALF + n] + x[3 * HALF + n];
        b[n] = re * c + im * s;
        b[HALF + n] = im * c - re * s;
    }
    fft_any(a, t, 7);
    fft_any(b, x, 7);
    for (int k = 0; k < HALF; k++) {
        y[2 * k] = t[k];
        y[2 * k + 1] = x[k];
        y[2 * HALF + 2 * k] = t[HALF + k];
        y[2 * HALF + 2 * k + 1] = x[HALF + k];
    }
}

/* A cosine transform of type 4, in place. */
void SpeechTransform(const float *turn, float *x, int len)
{
    float in[STRETCH * 2], out[STRETCH * 2];
    int half = len / 2, step = 512 / len;

    for (int n = 0; n < half; n++) {
        int at = 4 * n * step;
        float c = turn[at], s = turn[TURN - at], re = x[2 * n], im = x[len - 1 - 2 * n];
        in[n] = re * c + im * s;
        in[half + n] = im * c - re * s;
    }
    if (len == 512)
        fft256(turn, in, out);
    else
        fft_any(in, out, len == 256 ? 7 : 6);
    for (int k = 0; k < half; k++) {
        int at = (4 * k + 1) * step;
        float c = turn[at], s = turn[TURN - at], re = out[k], im = out[half + k];
        x[2 * k] = re * c + im * s;
        x[len - 1 - 2 * k] = re * s - im * c;
    }
}

void SpeechLoudness(const float *turn, const float *x, float level[2][BANDS])
{
    static const uint8_t edge[BANDS + 1] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 14, 16, 19, 22, 26, 31, 37, 44, 52, 62, 74, 88, 106, 127
    };
    float in[2 * STRETCH], z[2 * STRETCH];

    for (int i = 0; i < STRETCH; i++) {
        float w = turn[abs(TURN - 4 - 8 * i)];
        in[i] = w * w * x[i];
        in[STRETCH + i] = w * w * x[STRETCH / 2 + i];
    }
    /* two real spectra out of a complex one */
    fft256(turn, in, z);
    for (int b = 0; b < BANDS; b++) {
        float sum[2] = {0};
        for (int k = edge[b]; k < edge[b + 1]; k++) {
            float ar = z[k] + z[STRETCH - k], ai = z[STRETCH + k] - z[2 * STRETCH - k];
            float br = z[STRETCH + k] + z[2 * STRETCH - k], bi = z[STRETCH - k] - z[k];
            sum[0] += ar * ar + ai * ai;
            sum[1] += br * br + bi * bi;
        }
        level[0][b] = 0.25f * sum[0];
        level[1][b] = 0.25f * sum[1];
    }
}

float SpeechUnlike(const float *x, const float *y, int count, float sum)
{
    /* what is far below the peak is not heard */
    float base = 3.2e-5f * x[SpeechHighest(x, count)] + 1e4f;
    for (int b = 0; b < count; b++)
        sum += fminf(fabsf(fast_log2((x[b] + base) / (y[b] + base))), 4.0f);
    return sum;
}

float SpeechStep(const float *energy, int count, float want, float low, float step)
{
    /* The bits are convex in the step, so Newton's method gets there from any side. */
    for (int i = 0; i < 8; i++) {
        float scale = exp2f(-2.0f * step), logs[4] = {0}, rests[4] = {0}, bits = -want, slope = 1e-3f, last = step;
        for (int j = 0; j < count; j += 4)
            for (int l = 0; l < 4; l++) {
                float x = 1.0f + scale * energy[j + l];
                logs[l] += fast_log2(x);
                rests[l] += 1.0f / x;
            }
        for (int l = 0; l < 4; l++) {
            bits += 4.0f * logs[l];
            slope += 8.0f * ((float)(count / 4) - rests[l]);
        }
        step = fminf(fmaxf(step + bits / slope, low), low + 24.0f);
        if (fabsf(step - last) < 0.01f)
            break;
    }
    return step;
}

bool SpeechRound(const float *line, float scale, int len, int *q, int *used)
{
    int changed = 0, count = 0;
    for (int i = 0; i < len; i++) {
        int v = (int)(fabsf(line[i]) * scale + 0.4f);
        v = line[i] < 0.0f ? -v : v;
        changed |= v ^ q[i];
        count += v != 0;
        q[i] = v;
    }
    *used = count;
    return changed != 0;
}

void SpeechFilterGains(const float *turn, const float *a, float *gain)
{
    /* cosines of a full turn, and those a quarter before them */
    enum { FULL = 4 * SHAPES, GRAIN = 4 * TURN / FULL };
    float circle[FULL];

    for (int k = 0; k <= FULL / 2; k++)
        circle[k] = circle[-k & (FULL - 1)] = k > FULL / 4 ? -turn[2 * TURN - GRAIN * k] : turn[GRAIN * k];
    for (int b = 0; b < SHAPES; b++) {
        float re = 0.0f, im = 0.0f;
        for (int i = 0; i <= ORDER; i++) {
            int at = (2 * b + 1) * i;
            re += a[i] * circle[at & (FULL - 1)];
            im += a[i] * circle[(at - FULL / 4) & (FULL - 1)];
        }
        gain[b] = 1.0f / sqrtf(re * re + im * im);
    }
}

void SpeechShape(float *line, const float *g0, const float *g1, int len)
{
    int wide = len / SHAPES;
    float old[1 + 2 * STRETCH] = {0};

    memcpy(old + 1, line, (size_t)len * sizeof(*line));
    for (int b = 0; b < SHAPES; b++) {
        float sum = g0[b] + g1[b], rise = g1[b] - g0[b], under = 2.0f * g0[b] * g1[b];
        const float *restrict x = old + 1 + b * wide;
        float *restrict y = line + b * wide;
        for (int k = 0; k < wide; k += 4)
            for (int l = 0; l < 4; l++) {
                float before = rise * x[k + l - 1];
                y[k + l] = (sum * x[k + l] - before) / under;
            }
    }
}

void SpeechUnshape(float *line, const float *g0, const float *g1, float gain, int len)
{
    int wide = len / SHAPES;
    float last = 0.0f;

    for (int b = 0; b < SHAPES; b++) {
        float sum = g0[b] + g1[b], rise = g1[b] - g0[b], over = 2.0f * g0[b] * g1[b] * gain / sum;
        float r1 = rise / sum, r2 = r1 * r1, r3 = r2 * r1, r4 = r2 * r2;
        /* so that only one line in four waits for the one before */
        for (float *x = line + b * wide, *end = x + wide; x < end; x += 4) {
            float s0 = over * x[0], s1 = over * x[1] + r1 * s0, s2 = over * x[2] + r1 * s1, s3 = over * x[3] + r1 * s2;
            x[0] = s0 + r1 * last;
            x[1] = s1 + r2 * last;
            x[2] = s2 + r3 * last;
            x[3] = last = s3 + r4 * last;
        }
    }
}

void SpeechFilterFromCosines(const float *cosine, float *a)
{
    /* two polynomials side by side; zeros in front spare the bounds checks */
    double poly[ORDER + 4][2] = {{0}}, (*p)[2] = poly + 2;

    p[0][0] = p[0][1] = 1.0;
    for (int i = 0; i < ORDER / 2; i++)
        for (int j = 2 * i + 2; j > 0; j--)
            for (int h = 0; h < 2; h++)
                p[j][h] += p[j - 2][h] - 2.0 * cosine[2 * i + h] * p[j - 1][h];
    for (int j = 0; j <= ORDER; j++)
        a[j] = (float)(0.5 * (p[j][0] + p[j - 1][0] + p[j][1] - p[j - 1][1]));
}

void SpeechLagScores(const float *want, const float *past, int count, float *score)
{
    float sum = SpeechDot(past, past, SUB) + 1.0f;

    for (int k = 0; k < count; k += BLOCK) {
        float c[BLOCK], power[BLOCK], match[BLOCK];
        SpeechSlide(want, past - k - (BLOCK - 1), SUB, c);
        for (int j = 0; j < BLOCK; j++) {
            float in = past[-k - j - 1], out = past[SUB - 1 - k - j];
            power[j] = fmaxf(sum, 1.0f);
            sum += in * in - out * out;
            match[j] = fabsf(c[BLOCK - 1 - j]) + c[BLOCK - 1 - j];
        }
        for (int j = 0; j < BLOCK; j++)
            score[k + j] = match[j] * match[j] / power[j];
    }
    for (int k = count; k & (BLOCK - 1); k++)
        score[k] = 0.0f;
}

void SpeechLineSpectrum(const double *half, int terms, const float *cosine, int count, float *value)
{
    /* a chain of steps, so some at once */
    enum { AT_ONCE = 4 };
    for (int k = 0; k < count; k += AT_ONCE) {
        float b1[AT_ONCE] = {0}, b2[AT_ONCE] = {0};
        for (int i = 0; i < terms; i++)
            for (int j = 0; j < AT_ONCE; j++) {
                float b = 2.0f * cosine[k + j] * b1[j] - b2[j] + 2.0f * (float)half[i];
                b2[j] = b1[j];
                b1[j] = b;
            }
        for (int j = 0; j < AT_ONCE; j++)
            value[k + j] = cosine[k + j] * b1[j] - b2[j] + (float)half[terms];
    }
}

/* Returns the squared distance. */
static inline float nearest_half(const float *x, int odd, int *y)
{
    float off[8], size[8], dist = 0.0f;
    int sum = 0, worst = 0;

    for (int i = 0; i < 8; i++) {
        y[i] = 2 * (int)lrintf(0.5f * (x[i] - (float)odd)) + odd;
        off[i] = x[i] - (float)y[i];
        size[i] = fabsf(off[i]);
        sum += y[i];
    }
    if (sum & 3) {
        for (int i = 1; i < 8; i++)
            worst = size[i] > size[worst] ? i : worst;
        int step = off[worst] >= 0.0f ? 2 : -2;
        y[worst] += step;
        off[worst] -= (float)step;
    }
    for (int i = 0; i < 8; i++)
        dist += off[i] * off[i];
    return dist;
}

void SpeechNearestPoint(const float *x, int *y)
{
    /* Points are at least sqrt(8) apart, so one within half of that is the nearest. */
    const float sure = 1.99f;
    int odd[8];

    memset(y, 0, 8 * sizeof(*y));
    if (SpeechDot(x, x, 8) < sure)
        return;
    float dist = nearest_half(x, 0, y);
    if (dist >= sure && dist > nearest_half(x, 1, odd))
        memcpy(y, odd, sizeof(odd));
}

float SpeechFours(const float *line, int len, float *energy)
{
    float peak[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

    for (int i = 0; i < len; i += 4) {
        energy[i / 4] = SpeechDot(line + i, line + i, 4);
        for (int k = 0; k < 4; k++)
            peak[k] = fmaxf(peak[k], fabsf(line[i + k]));
    }
    return fmaxf(fmaxf(peak[0], peak[1]), fmaxf(peak[2], peak[3]));
}

void SpeechPerfectRise(const float *turn, const float *x, float *rise)
{
    for (int t = 0; t < SLOPE; t++) {
        float up = SpeechSlope(turn, t), down = SpeechSlope(turn, -1 - t);
        rise[t] = down * (down * x[-1 - t] - up * x[t]);
    }
}

#endif
