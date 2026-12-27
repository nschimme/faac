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

/* The harmonic transposer of USAC's SBR. The top of the low band is resampled to
 * bands of half the width and one column per two slots; powers of those columns,
 * laid out at half their distance or less, make harmonics of what they hold. */
#if !defined(FAAD_DISABLE_SBR) && !defined(FAAD_DISABLE_USAC)

#include "faad_internal.h"
#include "sbr_tables.h"
#include "transpose_tables.h"

typedef float Cplx[2];

int sbr_stretch_borders(const SBRElement *el, uint8_t border[SBR_MAX_STRETCH])
{
    int top = el->kx + el->M, n = SBR_MODE(el) == SBR_USAC_4_1 ? 6 : 4;
    for (int p = 1; p <= n; p++) {
        int want = p * el->kx, low = 0, high = 0;
        if (want >= top) {
            border[p - 1] = (uint8_t)top;
            return p;
        }
        while (low < el->n_low && el->f_low[low + 1] <= want) low++;
        while (high < el->n_high && el->f_high[high + 1] <= want) high++;
        border[p - 1] = want - el->f_low[low] > 3 ? el->f_high[high] : el->f_low[low];
    }
    return n;
}

/* The bands above the last stretch repeat those below it, at 4:1 only. */
static void find_sources(SBRTransposer *t, const SBRElement *el, const uint8_t *border, int n)
{
    int from = border[t->stretches - 1], width = from - border[t->stretches - 2];
    memset(t->source, 0, sizeof(t->source));
    for (int s = 2; s <= t->stretches; s++)
        for (int b = border[s - 2]; b < border[s - 1]; b++) {
            t->source[b] = (uint8_t)b;
            t->stretch[b] = (uint8_t)s;
        }
    if (SBR_MODE(el) != SBR_USAC_4_1) return;
    for (int p = t->stretches; p < n; p++)
        for (int pos = border[p - 1], end = border[p]; pos < end; ) {
            int len = width < end - pos ? width : end - pos, top = from - 1;
            if ((pos + len - 1 - top) & 1) {
                if (len == width) len--;
                else top--;
            }
            if (len <= 0) break;
            for (int i = 0; i < len; i++) t->source[pos + i] = (uint8_t)(top - len + 1 + i);
            pos += len;
        }
}

static void set_up(SBRTransposer *t, const SBRElement *el)
{
    static const uint8_t first[7][2] = { { 26, 12 }, { 23, 10 }, { 18, 8 }, { 15, 6 }, { 10, 4 }, { 7, 2 }, { 0, 0 } };
    uint8_t border[SBR_MAX_STRETCH];
    int m = 4 * ((el->kx + 4) / 8 + 1), i = 0;
    int limit = (SBR_MODE(el) == SBR_USAC_4_1 ? 16 : SBR_MODE(el) == SBR_USAC_8_3 ? 24 : 32) - m;
    int n = sbr_stretch_borders(el, border);

    while (el->kx < first[i][0]) i++;
    t->m = (uint8_t)m;
    t->ks = (uint8_t)(first[i][1] < limit ? first[i][1] : limit);
    t->kx = el->kx;
    t->stretches = (uint8_t)(n < 4 ? n : 4);
    find_sources(t, el, border, n);
    for (int k = 0; k < m; k++) {
        double a = M_PI * (0.75 - (t->ks + k + 0.5) / 128.0 - 0.5 * k);
        t->turn[k][0] = (float)(cos(a) / m);
        t->turn[k][1] = (float)(sin(a) / m);
    }
#ifdef FAAC_CONST_TABLES
    t->cosine = transpose_cosine + TRANSPOSE_COSINES(m - 4);
    t->window = transpose_window + TRANSPOSE_TAPS(m - 4);
#else
    build_transpose_tables(t->cosine, t->window, m);
#endif
}

void sbr_transpose_reset(SBRTransposer *t, const SBRElement *el)
{
    set_up(t, el);
    memset(t->v, 0, sizeof(t->v));
    memset(t->x, 0, sizeof(t->x));
    memset(t->y, 0, sizeof(t->y));
    memset(t->tail, 0, sizeof(t->tail));
}

/* sum[k] += a[k] * b[k * step] for a multiple of four terms. The lanes are spelled
 * out, as compilers make far too much of a loop of unknown length. */
static inline void add_products(float *restrict sum, const float *restrict a, const float *restrict b, int step, int n)
{
    for (int k = 0; k < n; k += 4)
        for (int i = 0; i < 4; i++) sum[k + i] += a[k + i] * b[(k + i) * step];
}

/* The cosines are symmetric about the middle of the memory's block. */
static void unfold(float *v, const float *c, int m)
{
    for (int l = 0; l < 2 * m; l++) v[l] = l <= m / 2 ? c[m / 2 - l] : l <= m + m / 2 ? c[l - m / 2] : -c[2 * m + m / 2 - l];
}

/* One slot through the small synthesis bank. out is filled backwards. */
static void synthesize(SBRTransposer *t, const Cplx *in, float *out)
{
    const int m = t->m;
    float r[SBR_TRANSPOSE_BANDS], c[SBR_TRANSPOSE_BANDS + 1], sum[SBR_TRANSPOSE_BANDS] = { 0 };

    in += t->ks;
    for (int k = 0; k < m; k += 4)
        for (int i = k; i < k + 4; i++) r[i] = in[i][0] * t->turn[i][0] + in[i][1] * t->turn[i][1];
    for (int l = 0; l < m; l++) {
        float part[4] = { 0 };
        const float *w = t->cosine + 2 * l * m;
        for (int k = 0; k < m; k += 4)
            for (int i = 0; i < 4; i++) part[i] += r[k + i] * w[k + i];
        c[l] = part[0] + part[1] + (part[2] + part[3]);
    }
    c[m] = 0.0f;

    t->v_pos = (uint8_t)(t->v_pos ? t->v_pos - 1 : 9);
    unfold(t->v + t->v_pos * 2 * m, c, m);
    for (int i = 0; i < 10; i++)
        add_products(sum, t->v + (t->v_pos + i) % 10 * 2 * m + (i & 1) * m, t->window + 2 * i * m, 2, m);
    for (int n = 0; n < m; n++) out[m - 1 - n] = sum[n];
}

/* The newest time samples, latest first, to one column of half bands. Both sums
 * fold about the middle of the window, and the upper half of the bands differs
 * from the lower one in the sign of every other term. */
static void analyze(SBRTransposer *t, const float *x, Cplx *y, int stride)
{
    const int m = t->m, n = 2 * m;
    float u[4 * SBR_TRANSPOSE_BANDS] = { 0 };
    float part[2][2][SBR_TRANSPOSE_BANDS] = { { { 0 } } };

    for (int q = 0; q < 5; q++) add_products(u, x + 2 * n * q, t->window + 2 * n * q, 1, 2 * n);
    for (int i = 0; i < n; i++) {
        const float *w = t->cosine + i * m;
        float re = i ? u[i] - u[2 * n - i] : u[0], im = i ? u[n - i] + u[n + i] : u[n];
        float *a = part[0][i & 1], *b = part[1][i & 1];
        for (int k = 0; k < m; k += 4) {
            for (int j = k; j < k + 4; j++) a[j] += re * w[j];
            for (int j = k; j < k + 4; j++) b[j] += im * w[j];
        }
    }
    for (int k = 0; k < m; k++) {
        float sign = k & 1 ? -1.0f : 1.0f;
        Cplx *lower = y + k * stride, *upper = y + (n - 1 - k) * stride;
        lower[0][0] = part[1][0][k] + part[1][1][k];
        lower[0][1] = -sign * (part[0][0][k] + part[0][1][k]);
        upper[0][0] = part[1][0][k] - part[1][1][k];
        upper[0][1] = sign * (part[0][0][k] - part[0][1][k]);
    }
}

void sbr_transpose_input(SBRTransposer *t, const float (*in)[2], int slots, int bands)
{
    const int m = t->m, past = SBR_TRANSPOSE_PAST(slots), stride = past + slots / 2;

    for (int b = 0; b < 2 * m; b++)
        memcpy(t->y + b * stride, t->y + b * stride + slots / 2, sizeof(Cplx) * (size_t)past);
    for (int c = 0; c < slots / 2; c++, in += 2 * bands) {
        /* in parts that do not overlap: the ESP32's memmove goes byte by byte */
        for (int i = 20 * m; i > 0; i -= 2 * m) memcpy(t->x + i, t->x + i - 2 * m, sizeof(float) * (size_t)(2 * m));
        synthesize(t, in, t->x + m);
        synthesize(t, in + bands, t->x);
        /* the newest sample a column sees is the first one of its second slot */
        analyze(t, t->x + m - 1, t->y + past + c, stride);
    }
}

/* The magnitude of z to the power 1 / s, its phase kept. */
static inline void take_root(const Cplx z, int s, Cplx out)
{
    float e = z[0] * z[0] + z[1] * z[1], g = 0.0f;
    if (e > 1e-24f) {
        if (s == 3) {
            union { float f; uint32_t u; } v = { e };
            v.u = 0x54a2fa8cu - v.u / 3;
            g = v.f;
            for (int i = 0; i < 3; i++) g *= (4.0f / 3.0f) - (1.0f / 3.0f) * e * g * g * g;
        } else {
            float a = sqrtf(e), r = sqrtf(a);
            g = 1.0f / (s == 2 ? r : r * sqrtf(r));
        }
    }
    out[0] = z[0] * g;
    out[1] = z[1] * g;
}

static inline void multiply(Cplx a, const Cplx b)
{
    float re = a[0] * b[0] - a[1] * b[1];
    a[1] = a[0] * b[1] + a[1] * b[0];
    a[0] = re;
}

/* z raised to the power p, times g */
static inline void raise(const Cplx z, int p, float g, Cplx out)
{
    out[0] = z[0] * g;
    out[1] = z[1] * g;
    while (--p) multiply(out, z);
}

/* The value halfway between a column and the next, for stretch 3. */
static inline void halfway(const Cplx *y, int band, Cplx out)
{
    float c = (band + 1) & 2 ? -0.3984033437f : 0.3984033437f, s = band & 2 ? -0.3984033437f : 0.3984033437f;
    out[0] = c * (y[0][0] + y[1][0]) - s * (y[0][1] - y[1][1]);
    out[1] = c * (y[0][1] + y[1][1]) + s * (y[0][0] - y[1][0]);
}

static const Cplx *half_band(const SBRTransposer *t, int band, int stride)
{
    band -= 2 * t->ks;
    return band >= 0 && band < 2 * t->m ? (const Cplx *)t->y + band * stride : NULL;
}

/* The roots of a half band by column, and for s = 3 those halfway between columns in
 * between. Neighbors share most of what they need, so four are kept. */
static const Cplx *roots(const SBRTransposer *t, SBRRoots *r, int band, int s, int stride)
{
    Cplx *u = r->root[band & 3];
    const Cplx *y = half_band(t, band, stride);
    if (r->band[band & 3] == 8 * band + s) return (const Cplx *)u;
    r->band[band & 3] = 8 * band + s;
    if (!y) memset(u, 0, sizeof(r->root[0]));
    for (int c = 0; y && c < stride; c++) {
        if (s != 3) {
            take_root(y[c], s, u[c]);
            continue;
        }
        Cplx h = { 0 };
        take_root(y[c], 3, u[2 * c]);
        if (c + 1 < stride) halfway(y + c, band, h);
        take_root(h, 3, u[2 * c + 1]);
    }
    return (const Cplx *)u;
}

/* o[i] += a * u[i * step] */
static inline void add_scaled(Cplx *o, const Cplx a, const Cplx *u, int step, int n)
{
    for (int i = 0; i < n; i++, u += step) {
        o[i][0] += a[0] * u[0][0] - a[1] * u[0][1];
        o[i][1] += a[0] * u[0][1] + a[1] * u[0][0];
    }
}

static inline float energy(const Cplx *y, int c)
{
    return y ? y[c][0] * y[c][0] + y[c][1] * y[c][1] : 0.0f;
}

/* Products of two half bands a pitch apart that meet in band b, for column c.
 * o is the first of two slots. */
static void add_cross(const SBRTransposer *t, int b, int s, int stride, int c, float pitch, Cplx *o)
{
    const Cplx *own = half_band(t, s == 2 ? b : s == 3 ? 2 * b / 3 : b / 2, stride);
    float best = energy(own, c);
    int r = 0, n[2] = { 0 };

    for (int i = 1; i < s; i++) {
        float low = ((float)(2 * b + 1) - (float)i * pitch) / (float)s;
        int n1 = (int)low, n2 = (int)(low + pitch);
        if (n1 < 0 || n2 > 63) continue;
        float e1 = energy(half_band(t, n1, stride), c), e2 = energy(half_band(t, n2, stride), c);
        if (e2 < e1) e1 = e2;
        if (e1 <= best) continue;
        best = e1;
        r = i;
        n[0] = n1;
        n[1] = n2;
    }
    if (!r) return;

    /* The band raised to the higher power stays at the column. */
    int swap = r == s - 1 && s > 2, high = s - r > r ? s - r : r, lowp = s - high;
    int still = n[swap], moving = n[!swap];
    static const float gain[3] = { 5.0f / 3.0f, 1.8856181f, 2.0f };
    const Cplx *y = half_band(t, still, stride);
    Cplx a, d, u;
    take_root(y[c], s, u);
    raise(u, high, gain[s - 2], a);
    y = half_band(t, moving, stride);
    float turn = (float)M_PI * 0.5f * pitch * (float)(s == 4 && r == 2 ? 4 : (s - 1) * (swap ? -1 : 1));
    for (int i = 0; i < 2; i++) {
        int back = !i;
        if (s == 3 && back) halfway(y + c - 2, moving, d);
        else memcpy(d, y[c - back * (s == 4 && lowp == 1 ? 2 : 1)], sizeof(d));
        take_root(d, s, u);
        raise(u, lowp, 1.0f, d);
        multiply(d, a);
        if (back) {
            Cplx e = { cosf(turn), sinf(turn) };
            multiply(d, e);
        }
        o[i][0] += d[0];
        o[i][1] += d[1];
    }
}

void sbr_transpose_band(SBRTransposer *t, int b, int slots, int first, float pitch, SBRRoots *r, float (*row)[2])
{
    const int past = SBR_TRANSPOSE_PAST(slots), stride = past + slots / 2, s = t->stretch[b];
    const int over = SBR_TRANSPOSE_OVER(slots), n = slots + over;
    Cplx *tail = t->tail + (b - t->kx) * over;
    /* By stretch: the slots before the center that a column reaches, how many it
     * reaches, and where the factors of those are, as steps along the roots. */
    static const struct { uint8_t before, count, step, back; float gain; } shape[3] = {
        { 5, 10, 1, 5, 1.0f / 3.0f }, { 4, 8, 3, 12, 0.47140452f }, { 3, 6, 2, 6, 2.0f / 3.0f }
    };
    const int before = shape[s - 2].before, count = shape[s - 2].count, step = shape[s - 2].step;
    int still = s == 2 ? b : s == 3 ? 2 * b / 3 : b / 2, moving = still, passes = 1;
    float gain = shape[s - 2].gain;

    if (s == 4) moving += b & 1 ? 1 : -1;
    if (s == 3 && 2 * b - 3 * still == 2) {
        /* between two half bands: each takes both parts */
        moving++;
        passes = 2;
        gain *= 0.5f;
    }
    memcpy(row, tail, sizeof(Cplx) * (size_t)over);
    memset(row + over, 0, sizeof(Cplx) * (size_t)slots);
    /* the slot that column 0 is centered on */
    Cplx *center = row + n - 5 - 2 * (past + 9);
    while (passes--) {
        const Cplx *u = roots(t, r, still, s, stride), *v = roots(t, r, moving, s, stride);
        for (int c = first; c < past + 10; c++) {
            int at = s == 3 ? 2 * c : c;
            Cplx a;
            raise(u[at], s - 1, gain, a);
            add_scaled(center + 2 * c - before, a, v + at - shape[s - 2].back, step, count);
        }
        int swap = still;
        still = moving;
        moving = swap;
    }
    for (int c = first; pitch >= 1.0f && c < past + 10; c++) add_cross(t, b, s, stride, c, pitch, center + 2 * c - 1);
    memcpy(tail, row + slots, sizeof(Cplx) * (size_t)over);

    float turn = (float)M_PI * (0.5f - (float)(b & 1) - ((float)b + 0.5f) * (1.0f / 128.0f));
    Cplx e = { cosf(turn), sinf(turn) };
    for (int i = 0; i < n; i++) multiply(row[i], e);
}
#endif
