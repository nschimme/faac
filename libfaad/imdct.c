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

#include "faad_internal.h"
#include "fft.h"
#include "usac_common.h"
#include "imdct_tables.h"

void init_windows(void)
{
    fft_init();
    build_imdct_tables();
}

/* DCT-IV of length M through an M/2-point complex FFT: pack even-index
 * inputs against reversed odd-index inputs, rotate, transform, rotate again
 * and unzip. buf holds 2*M floats: z, which the result u then overwrites
 * (the FFT is done with it by then), and w. The result is buf[0..M). */
static void dct4(const float * restrict in, float * restrict buf, int M)
{
    int K = M / 2;
#ifndef FAAD_DISABLE_DAB
    const float *cs = (M == 1024) ? dct4_cos_1024 : ((M == 960) ? dct4_cos_960 : ((M == 128) ? dct4_cos_128 : dct4_cos_120));
    const float *sn = (M == 1024) ? dct4_sin_1024 : ((M == 960) ? dct4_sin_960 : ((M == 128) ? dct4_sin_128 : dct4_sin_120));
#else
    const float *cs = (M == 1024) ? dct4_cos_1024 : dct4_cos_128;
    const float *sn = (M == 1024) ? dct4_sin_1024 : dct4_sin_128;
#endif
    float *z = buf, *w = buf + M, *u = buf;
    float *zr = z, *zi = z + K;

    for (int n = 0; n < K; n++) {
        float a = in[2 * n], b = in[M - 1 - 2 * n];
        zr[n] = a * cs[n] - b * sn[n];
        zi[n] = a * sn[n] + b * cs[n];
    }
#ifndef FAAD_DISABLE_DAB
    if (M == 1024) fft(z, w, 9);
    else if (M == 960) fft480(z, w);
    else if (M == 128) fft(z, w, 6);
    else fft60(z, w);
#else
    fft(z, w, (M == 1024) ? 9 : 6);
#endif

    const float *wr = w, *wi = w + K;
    for (int k = 0; k < K; k++) {
        u[2 * k]         =  wr[k] * cs[k] - wi[k] * sn[k];
        u[M - 1 - 2 * k] = -(wr[k] * sn[k] + wi[k] * cs[k]);
    }
}

/* IMDCT (ISO/IEC 14496-3 §4.6.11.3.1): n0 = N/4 + 1/2 makes the transform a
 * DCT-IV of the coefficients, folded out with its odd/even symmetries. */
static void fast_imdct(const float * restrict in, float * restrict out, int n, float * restrict tmp)
{
    int M = n / 2, H = M / 2;
    float *u = tmp; /* 2*M floats of work */
    float scale = 2.0f / (float)n;

    dct4(in, tmp, M);
    for (int i = 0; i < H; i++) {
        out[i]             =  u[H + i] * scale;
        out[M + H + i]     = -u[i] * scale;
    }
    for (int i = H; i < M + H; i++)
        out[i] = -u[M + H - 1 - i] * scale;
}

/* The 2048-sample IMDCT output, folded out of the 1024-point DCT-IV u (see
 * fast_imdct), sample i, scaled. */
static inline float imdct_sample(const float *u, int i, float scale, int frame_len_long)
{
    if (frame_len_long == 960) {
        if (i < 480) return u[480 + i] * scale;
        if (i < 1440) return -u[1439 - i] * scale;
        return -u[i - 1440] * scale;
    }
    if (i < 512) return u[512 + i] * scale;
    if (i < 1536) return -u[1535 - i] * scale;
    return -u[i - 1536] * scale;
}

/* Left half: window, add the previous frame's overlap, emit. Right half:
 * window into the overlap for the next frame. */
static inline void imdct_emit(float * restrict out_pcm, float * restrict overlap, const float *u, float scale,
                              int i0, int i1, const float * restrict wl, int wl_dir, float wflat, int frame_len_long)
{
    /* window sample i is wl[i - i0] (wl_dir > 0), wl[i1 - 1 - i] (< 0) or wflat (wl == NULL) */
    for (int i = i0; i < i1; i++) {
        float w = wl ? (wl_dir > 0 ? wl[i - i0] : wl[i1 - 1 - i]) : wflat;
        float x = imdct_sample(u, i, scale, frame_len_long) * w;
        if (i < frame_len_long) out_pcm[i] = x + overlap[i];
        else overlap[i - frame_len_long] = x;
    }
}

/* imdct_emit() for the common long-long block, cut where the fold and the
 * emit/overlap split change so each piece is a straight, vectorisable loop. */
static void imdct_emit_long(float * restrict out_pcm, float * restrict overlap, const float * restrict u, float scale,
                            const float * restrict wl, const float * restrict wr)
{
    for (int i = 0; i < 512; i++)      out_pcm[i] = u[512 + i] * scale * wl[i] + overlap[i];
    for (int i = 512; i < 1024; i++)   out_pcm[i] = -u[1535 - i] * scale * wl[i] + overlap[i];
    for (int i = 1024; i < 1536; i++)  overlap[i - 1024] = -u[1535 - i] * scale * wr[2047 - i];
    for (int i = 1536; i < 2048; i++)  overlap[i - 1024] = -u[i - 1536] * scale * wr[2047 - i];
}

void imdct_and_window(struct faad_decoder *dec, uint32_t ch, uint8_t sequence, uint8_t shape,
                      float * restrict spec, float * restrict pcm)
{
    imdct_window(dec, sequence, shape, dec->prev_window_shape[ch], dec->overlap[ch], spec, pcm);
    dec->prev_window_shape[ch] = shape;
    dec->prev_window_seq[ch] = sequence;
}

#define IMDCT_FRAME_LEN 1024
#define IMDCT_WINDOW_FN imdct_window_1024
#include "imdct_window.inc"
#undef IMDCT_FRAME_LEN
#undef IMDCT_WINDOW_FN

#ifndef FAAD_DISABLE_DAB
#define IMDCT_FRAME_LEN 960
#define IMDCT_WINDOW_FN imdct_window_960
#include "imdct_window.inc"
#undef IMDCT_FRAME_LEN
#undef IMDCT_WINDOW_FN
#endif

void imdct_window(struct faad_decoder *dec, uint8_t window_sequence, uint8_t window_shape,
                  uint8_t prev_shape, float * restrict overlap,
                  float * restrict spec, float * restrict out_pcm)
{
#ifndef FAAD_DISABLE_DAB
    if (FRAME_IS_960(dec)) {
        imdct_window_960(dec, window_sequence, window_shape, prev_shape, overlap, spec, out_pcm);
        return;
    }
#endif
    imdct_window_1024(dec, window_sequence, window_shape, prev_shape, overlap, spec, out_pcm);
}

#ifndef FAAD_DISABLE_USAC
UsacRotor usac_rotor(float angle, float step)
{
    float h = sinf(0.5f * step);
    UsacRotor r = { cosf(angle), sinf(angle), -2 * h * h, sinf(step) };
    return r;
}

void imdct_cosine(const float * restrict in, float * restrict buf, int M)
{
    if (M == 1024 || M == 128) {
        dct4(in, buf, M);
        return;
    }
    int K = M / 2, runs = M % 3 ? 1 : 3, m = K / runs, logm = 3;
    while (1 << logm < m) logm++;

    float *w = buf + 2 * runs * m;
    const UsacRotor first = usac_rotor(-0.125f * (float)M_PI / (float)M, -(float)M_PI / (float)M);
    UsacRotor r = first;
    for (int n = 0; n < K; n++) {
        /* Good-Thomas order: n = m * run + 3 * i modulo K, and 171 * 3 is 1 modulo m */
        float *z = buf + (runs == 3 ? 2 * m * (n * m % 3) + (n * 171 & (m - 1)) : n);
        float a = in[2 * n], b = in[M - 1 - 2 * n];
        z[0] = a * r.c - b * r.s;
        z[m] = a * r.s + b * r.c;
        usac_rotate(&r);
    }
    for (int i = 0; i < runs; i++)
        fft_any(buf + 2 * m * i, w + 2 * m * i, logm);

    r = first;
    for (int k = 0; k < K; k++) {
        const float *p = w + (k & (m - 1));
        float re = p[0], im = p[m];
        if (runs == 3) {
            const float *q = p + 2 * m, *t = q + 2 * m;
            float sum_re = q[0] + t[0], sum_im = q[m] + t[m];
            if (k % 3 == 0) {
                re += sum_re;
                im += sum_im;
            } else {
                float h = k % 3 == 1 ? 0.866025404f : -0.866025404f;
                re += h * (q[m] - t[m]) - 0.5f * sum_re;
                im += h * (t[0] - q[0]) - 0.5f * sum_im;
            }
        }
        buf[2 * k] = re * r.c - im * r.s;
        buf[M - 1 - 2 * k] = -(re * r.s + im * r.c);
        usac_rotate(&r);
    }
}

#ifdef FAAC_CONST_TABLES
const float *imdct_kbd_768(void) { return kbd_window_768; }
#else
void imdct_kbd_768(float *kbd)
{
    kbd_window(kbd, 768, 4.0);
    kbd_window(kbd + 768, 96, 6.0);
}
#endif

/* The rising (left) or falling half of an inverse transform of N lines, from its
 * cosine transform u. The slope of len samples in its middle is windowed unless raw. */
static void usac_half(const float * restrict u, float * restrict x, int N, bool rising,
                      bool raw, int shape, int len, const float *kbd)
{
    const float scale = 1.0f / (float)N;
    int H = N / 2, flat = (N - len) / 2;

    if (rising) {
        for (int i = 0; i < H; i++) x[i] = u[H + i] * scale;
        for (int i = 0; i < H; i++) x[H + i] = -u[N - 1 - i] * scale;
    } else {
        for (int i = 0; i < H; i++) x[i] = -u[H - 1 - i] * scale;
        for (int i = 0; i < H; i++) x[H + i] = -u[i] * scale;
    }
    if (raw) return;

    const float * restrict w = shape != KBD_WINDOW
        ? (len == 1024 ? sine_window_2048 : len == 128 ? sine_window_256 : NULL)
        : (len == 1024 ? kbd_window_2048 : len == 128 ? kbd_window_256 : len == 768 ? kbd : kbd + 768);
    memset(rising ? x : x + flat + len, 0, (size_t)flat * sizeof(*x));
    x += flat;
    if (!w) {
        UsacRotor r = usac_rotor((float)M_PI / (float)(4 * len), (float)M_PI / (float)(2 * len));
        for (int i = 0; i < len; i++, usac_rotate(&r)) x[i] *= rising ? r.s : r.c;
    } else if (rising) {
        for (int i = 0; i < len; i++) x[i] *= w[i];
    } else {
        for (int i = 0; i < len; i++) x[i] *= w[len - 1 - i];
    }
}

static void add_to(float * restrict sum, const float * restrict x, int n)
{
    for (int i = 0; i < n; i++) sum[i] += x[i];
}

void imdct_usac(int N, const float *kbd, int sequence, int shape, int prev_shape, bool enter,
                const float *spec, float *work, float *overlap, float *out)
{
    int S = N / 8, flat = (N - S) / 2;
    bool brief = sequence == EIGHT_SHORT_SEQUENCE, raw = !out;

    if (brief) {
        /* work: the 9 S samples that are not flat, a rising half, a cosine transform */
        float *acc = work, *half = work + 9 * S, *u = half + S;
        memset(acc, 0, (size_t)S * sizeof(*acc));
        for (int w = 0; w < 8; w++, acc += S, spec += S) {
            imdct_cosine(spec, u, S);
            usac_half(u, half, S, true, w == 0 && enter, w ? shape : prev_shape, S, kbd);
            add_to(acc, half, S);
            usac_half(u, acc + S, S, false, w == 7 && raw, shape, S, kbd);
        }
        if (out) {
            memset(out, 0, (size_t)flat * sizeof(*out));
            memcpy(out + flat, work, (size_t)(N - flat) * sizeof(*out));
        }
    } else {
        imdct_cosine(spec, work, N);
        if (out)
            usac_half(work, out, N, true, enter, prev_shape,
                      sequence == LONG_STOP_SEQUENCE || sequence == STOP_START_SEQUENCE ? S : N, kbd);
    }
    if (out && !enter) add_to(out, overlap, N);
    if (brief) {
        memcpy(overlap, work + N - flat, (size_t)(N - flat) * sizeof(*overlap));
        memset(overlap + N - flat, 0, (size_t)flat * sizeof(*overlap));
    } else {
        usac_half(work, overlap, N, false, raw, shape,
                  sequence == LONG_START_SEQUENCE || sequence == STOP_START_SEQUENCE ? S : N, kbd);
    }
}
#endif
