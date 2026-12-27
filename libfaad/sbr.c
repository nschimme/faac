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
#include "sbr_tables.h"
#include "fft.h"

#ifndef FAAD_DISABLE_SBR
#include "qmf_tables.h"

#define SBR_NOISE_FLOOR_OFFSET 6

/* Limiter gains (§4.6.18.7.5), amplitude domain: -3 dB, 0 dB, +3 dB, none. */
static const float sbr_lim_gain[4] = { 0.70794578f, 1.0f, 1.41253754f, 1e10f };

/* Gain smoothing window (§4.6.18.7.6). */
static const float sbr_h_smooth[5] = {
    0.33333333333333f, 0.30150283239582f, 0.21816949906249f,
    0.11516383427084f, 0.03183050093751f
};

void init_qmf_twiddles(void)
{
    fft_init();
    build_qmf_tables();
}

#ifndef FAAD_DISABLE_USAC
float sbr_qmf_tap(int n) { return qmf_win[n]; }
#endif

/* QMF banks (§4.6.18.4, §4.6.18.8) */

#if defined(__SSE__) || defined(__ARM_NEON) || defined(_MSC_VER)
#define SBR_SIMD
#endif

/* Copies one subband sample. With SIMD a single move, as vector loads that
 * follow stall on two; without, no memcpy, which is a call where unaligned
 * access is not allowed. */
static inline void sbr_copy_sample(float *dst, const float *src)
{
#ifdef SBR_SIMD
    memcpy(dst, src, sizeof(float[2]));
#else
    dst[0] = src[0];
    dst[1] = src[1];
#endif
}

/* Push one 32-sample block into the analysis delay line and window it:
 * u(n) = sum_j x(n + 64j) c(2(n + 64j)), newest sample first. The line is
 * a ring of ten 32-sample blocks. Resolve tap pointers before accumulation. */
static void qmf_analysis_window(SBRChannel *ch, const float *in, float u[64])
{
    int pos = ch->qmf_x_pos - 32;
    if (pos < 0) pos += 320;
    ch->qmf_x_pos = pos;
    float *x = ch->qmf_x + ch->qmf_x_pos;
    for (int n = 0; n < 32; n++) x[n] = in[31 - n];
    for (int half = 0; half < 2; half++) {
        const float *run[5];
        for (int j = 0; j < 5; j++) {
            int offset = pos + half * 32 + 64 * j;
            if (offset >= 320) offset -= 320;
            run[j] = ch->qmf_x + offset;
        }
        /* Same tap order and zero start as a loop over j, without re-deriving pointers per output. */
        const float *cb = qmf_win + 64 * half;
        const float *r0 = run[0], *r1 = run[1], *r2 = run[2], *r3 = run[3], *r4 = run[4];
        for (int n = 0; n < 32; n++) {
            float acc = 0.0f;
            acc += r0[n] * cb[2 * n];
            acc += r1[n] * cb[2 * n + 128];
            acc += r2[n] * cb[2 * n + 256];
            acc += r3[n] * cb[2 * n + 384];
            acc += r4[n] * cb[2 * n + 512];
            u[half * 32 + n] = acc;
        }
    }
}

/* The bands of two slots from the transform of both, see below */
static inline void qmf_analysis_separate(const float w[128], float (* restrict out0)[2], float (* restrict out1)[2])
{
    const float *re = w, *im = w + 64;
    for (int k = 0; k < 32; k++) {
        /* 2 conj(W0(k)) and 2 conj(W1(k)) from W(k) and W(63 - k) */
        float ar = re[k] + re[63 - k], ai = im[63 - k] - im[k];
        float br = im[k] + im[63 - k], bi = re[k] - re[63 - k];
        out0[k][0] = ar * ana_post_c[k] - ai * ana_post_s[k];
        out0[k][1] = ar * ana_post_s[k] + ai * ana_post_c[k];
        out1[k][0] = br * ana_post_c[k] - bi * ana_post_s[k];
        out1[k][1] = br * ana_post_s[k] + bi * ana_post_c[k];
    }
}

/* Modulate two consecutive windowed slots. The
 * decimated bank is the lower half of the 64-band one, so its phase origin
 * sits a quarter sample in: X(k) = 2 sum_n u(n) exp(j*pi/64*(k+1/2)(2n-1/2)),
 * the conjugate of a 64-point DFT of u(n)*exp(-j*pi*n/64), rotated; the
 * factor 2 restores the passband gain the decimated prototype c(2n)
 * halves. u is real, so that DFT is conjugate-symmetric about bin 63/2 and
 * one transform of u0 + j*u1 carries both slots. */
static void qmf_analysis_dft(const float * restrict u0, const float * restrict u1,
                             float (* restrict out0)[2], float (* restrict out1)[2])
{
    float z[128], w[128];
    for (int n = 0; n < 64; n++) {
        z[n]      = u0[n] * ana_pre_c[n] + u1[n] * ana_pre_s[n];
        z[64 + n] = u1[n] * ana_pre_c[n] - u0[n] * ana_pre_s[n];
    }
    fft(z, w, 6);
    qmf_analysis_separate(w, out0, out1);
}

#ifndef FAAD_DISABLE_USAC
/* The same window for 24 or 16 bands, two slots at once. Tap t of the bank
 * sits at 64 t / na of the prototype; between taps it is interpolated, which
 * never straddles a sign change because those fall on whole taps. The gain
 * makes up for the smaller number of taps relative to 32 bands. The ring has
 * twelve blocks: the oldest one of the first slot must survive the second. */
static void qmf_analysis_window_narrow(SBRChannel *ch, const float *in, float u0[64], float u1[64], int na)
{
    int len = 12 * na, pos = ch->qmf_x_pos - 2 * na;
    if (pos < 0 || pos > len - 2 * na) pos = len - 2 * na;
    ch->qmf_x_pos = (uint16_t)pos;
    for (int n = 0; n < 2 * na; n++) ch->qmf_x[pos + n] = in[2 * na - 1 - n];

    const float *w = qmf_win, *x1 = ch->qmf_x + pos;
    float gain = 32.0f / (float)na, step = gain / (float)na;
    int whole = 64 / na, part = 64 % na, frac = 0;
    memset(u0, 0, sizeof(float) * (size_t)(2 * na));
    memset(u1, 0, sizeof(float) * (size_t)(2 * na));
    for (int j = 0; j < 10; j++) {
        int half = (j & 1) * na;
        const float *x0 = x1 + na == ch->qmf_x + len ? ch->qmf_x : x1 + na;
        float win[32];
        for (int n = 0; n < na; n++) {
            float f = step * (float)frac;
            win[n] = w[0] * (gain - f) + w[1] * f;
            w += whole;
            frac += part;
            if (frac >= na) { frac -= na; w++; }
        }
        /* every bank has a multiple of eight bands; a fixed inner count unrolls */
        for (int n = 0; n < na; n += 8)
            for (int i = n; i < n + 8; i++) {
                u0[half + i] += x0[i] * win[i];
                u1[half + i] += x1[i] * win[i];
            }
        x1 = x0;
    }
}

/* The modulation of every bank is the 32-band one with input n moved to
 * position 32 n / na. For 16 bands that is every second input of the DFT. For
 * 24 it is 4 n / 3, so each residue of n mod 3 takes every fourth input,
 * and its missing thirds are a rotation of the result. With only every
 * second or fourth input, the DFT is a shorter one repeated. */
static void qmf_analysis_narrow(SBRChannel *ch, const float *in, float out0[32][2], float out1[32][2], int na)
{
    float u0[64], u1[64];
    qmf_analysis_window_narrow(ch, in, u0, u1, na);
    int parts = na == 24 ? 3 : 1, spread = na == 24 ? 4 : 2, size = 64 / spread;
    /* Horner's rule over the residues, highest first */
    for (int r = parts - 1; r >= 0; r--) {
        float z[64], w[128], part[2][32][2];
        for (int i = 0; i < size; i++) {
            float a = u0[r + parts * i], b = u1[r + parts * i], c = ana_pre_c[spread * i], d = ana_pre_s[spread * i];
            z[i]        = a * c + b * d;
            z[size + i] = b * c - a * d;
        }
        fft_any(z, w, na == 24 ? 4 : 5);
        for (int i = 128 - size; i > 0; i -= size)
            memcpy(w + i, w + (i < 64 ? 0 : size), sizeof(float) * (size_t)size);
        qmf_analysis_separate(w, part[0], part[1]);
        for (int s = 0; s < 2; s++) {
            float (*out)[2] = s ? out1 : out0;
            for (int k = 0; k < na; k++) {
                float re = 0.0f, im = 0.0f;
                if (r < parts - 1) {
                    re = out[k][0] * ana_third_c[k] - out[k][1] * ana_third_s[k];
                    im = out[k][0] * ana_third_s[k] + out[k][1] * ana_third_c[k];
                }
                out[k][0] = part[s][k][0] + re;
                out[k][1] = part[s][k][1] + im;
            }
        }
    }
}
#endif

/* Two slots of na bands from 2 * na samples */
static void qmf_analysis_pair(SBRChannel *ch, const float *in, float out0[32][2], float out1[32][2], int na)
{
#ifndef FAAD_DISABLE_USAC
    if (na != 32) {
        qmf_analysis_narrow(ch, in, out0, out1, na);
        return;
    }
#endif
    float u0[64], u1[64];
    qmf_analysis_window(ch, in, u0);
    qmf_analysis_window(ch, in + na, u1);
    qmf_analysis_dft(u0, u1, out0, out1);
}

/* One pass with the accumulator in a register, so each output is stored once. restrict sits on
 * parameters because compilers honour it through inlining, keeping the loop vectorisable. */
static inline void synth_window10(float * restrict out,
                                  const float * restrict r0, const float * restrict r1, const float * restrict r2,
                                  const float * restrict r3, const float * restrict r4, const float * restrict r5,
                                  const float * restrict r6, const float * restrict r7, const float * restrict r8,
                                  const float * restrict r9, const float * restrict w)
{
    for (int n = 0; n < 64; n++) {
        float a = r0[n] * w[n];
        a += r1[n] * w[64 + n];
        a += r2[n] * w[128 + n];
        a += r3[n] * w[192 + n];
        a += r4[n] * w[256 + n];
        a += r5[n] * w[320 + n];
        a += r6[n] * w[384 + n];
        a += r7[n] * w[448 + n];
        a += r8[n] * w[512 + n];
        a += r9[n] * w[576 + n];
        out[n] = a;
    }
}

/* 64-band synthesis of one slot: 64 output samples.
 * v(n) = 1/64 sum_k Re{X(k) exp(j*pi/64*(k+1/2)(n-127.5))}, n = 0..127,
 * which is C(n-128) - S(n-128) for C the DCT-IV of Re X and S the DST-IV
 * of Im X; their symmetries give all 128 samples from the 64 of each. The
 * DST-IV is a DCT-IV of the reversed input with alternate signs, and each
 * DCT-IV of 64 is a 32-point complex FFT between two rotations, so both
 * FFTs ride one 64-point transform: the first on the even inputs, the
 * second on the odd, separated by one butterfly. The delay line is a ring
 * of ten 128-sample blocks; the newest block starts at qmf_v_pos. */
static void qmf_synthesis_slot(SBRChannel *ch, float X[64][2], float *out)
{
    float z[128], w[128];
    for (int n = 0; n < 32; n++) {
        float c = syn_rot_c[n], s = syn_rot_s[n];
        float ar = X[2 * n][0], ai = X[63 - 2 * n][0];
        float br = X[63 - 2 * n][1], bi = X[2 * n][1];
        z[2 * n]          = ar * c - ai * s;
        z[64 + 2 * n]     = ar * s + ai * c;
        z[2 * n + 1]      = br * c - bi * s;
        z[64 + 2 * n + 1] = br * s + bi * c;
    }
    fft(z, w, 6);

    int vpos = ch->qmf_v_pos - 128;
    if (vpos < 0) vpos += 1280;
    ch->qmf_v_pos = vpos;
    float *v = ch->qmf_v + ch->qmf_v_pos;
    const float *wr = w, *wi = w + 64;
    for (int k = 0; k < 32; k++) {
        float pr = wr[k] + wr[k + 32], pi = wi[k] + wi[k + 32];
        float mr = wr[k] - wr[k + 32], mi = wi[k] - wi[k + 32];
        float cr = pr * syn_a_c[k] - pi * syn_a_s[k], ci = pr * syn_a_s[k] + pi * syn_a_c[k];
        float dr = mr * syn_b_c[k] - mi * syn_b_s[k], di = mr * syn_b_s[k] + mi * syn_b_c[k];
        v[2 * k]       = dr - cr;
        v[127 - 2 * k] = cr + dr;
        v[63 - 2 * k]  = ci + di;
        v[64 + 2 * k]  = di - ci;
    }

    /* Ten 64-tap runs, each inside one 128-sample block, so no run wraps. */
    const float *run[10];
    for (int i = 0; i < 5; i++) {
        int pos0 = ch->qmf_v_pos + 256 * i;
        pos0 -= (pos0 >= 1280) ? 1280 : 0;
        int pos1 = pos0 + 192;
        pos1 -= (pos1 >= 1280) ? 1280 : 0;
        run[2 * i]     = ch->qmf_v + pos0;
        run[2 * i + 1] = ch->qmf_v + pos1;
    }
    synth_window10(out, run[0], run[1], run[2], run[3], run[4], run[5], run[6], run[7], run[8], run[9], qmf_win);
}


/* Frequency band tables (§4.6.18.3.2) and patches (§4.6.18.6.3) */

static int cmp_u8(const void *a, const void *b) { return (int)*(const uint8_t *)a - (int)*(const uint8_t *)b; }

static int sbr_round(double v) { return (int)floor(v + 0.5); }

/* Bands of the start and stop minimums count half as wide at 4:1, where
 * sr is half the output rate. */
static int sbr_start_band(const SBRElement *el, uint32_t sr)
{
    int start_freq = el->start_freq & 15, narrow = SBR_MODE(el) == SBR_USAC_4_1;
#ifndef FAAD_DISABLE_USAC
    if (SBR_MODE(el) != SBR_HE_AAC) {
        /* the standard rates, and the lowest one that counts as each */
        static const uint32_t rate[10][2] = {
            { 96000, 92017 }, { 88200, 75132 }, { 64000, 55426 }, { 48000, 46009 }, { 44100, 42000 },
            { 40000, 35777 }, { 32000, 27713 }, { 24000, 23004 }, { 22050, 18783 }, { 16000, 0 }
        };
        int i = 0;
        while (sr < rate[i][1]) i++;
        sr = rate[i][0];
    }
#endif
    int row = (sr <= 16000) ? 0 : (sr <= 22050) ? 1 : (sr <= 24000) ? 2 : (sr <= 32000) ? 3 : (sr <= 64000) ? 4 : 5;
    int temp = (sr < 32000) ? 3000 : (sr < 64000) ? 4000 : 5000;
    int start_min = (int)((((uint32_t)temp << (7 - narrow)) + (sr >> 1)) / sr);
    int offset = sbr_offset[row][start_freq];
    if (SBR_MODE(el) != SBR_HE_AAC && sr == 40000)
        offset = start_freq < 11 ? start_freq - 1 : 2 * start_freq - 11;
    int k0 = start_min + offset;
    return k0 < 1 ? 1 : k0 > 63 ? 63 : k0;
}

static int sbr_stop_band(const SBRElement *el, uint32_t sr, int k0)
{
    int stop_freq = el->stop_freq, narrow = SBR_MODE(el) == SBR_USAC_4_1;
    if (stop_freq == 15) return k0 * 3 < 64 ? k0 * 3 : 64;
    if (stop_freq == 14) return k0 * 2 < 64 ? k0 * 2 : 64;
    int temp = (sr < 32000) ? 3000 : (sr < 64000) ? 4000 : 5000;
    int stop_min = (int)((((uint32_t)temp << (8 - narrow)) + (sr >> 1)) / sr);
    uint8_t dk[13];
    int prev = stop_min;
    for (int i = 0; i < 13; i++) {
        int cur = sbr_round(stop_min * pow(64.0 / stop_min, (i + 1) / 13.0));
        dk[i] = (uint8_t)(cur - prev);
        prev = cur;
    }
    qsort(dk, 13, 1, cmp_u8);
    int k2 = stop_min;
    for (int i = 0; i < stop_freq; i++) k2 += dk[i];
    return k2 < 64 ? k2 : 64;
}

/* Widths of n bands in equal ratios from k0 to k1, narrow ones first */
static void sbr_log_widths(uint8_t *width, int n, int k0, int k1)
{
    int edge = k0;
    for (int i = 0; i < n; i++) {
        int next = sbr_round(k0 * pow((double)k1 / k0, (i + 1.0) / n));
        width[i] = (uint8_t)(next - edge);
        edge = next;
    }
    qsort(width, n, 1, cmp_u8);
}

/* Master table for bs_freq_scale > 0: log-spaced bands, two regions above
 * a 2.2449 ratio, the upper one warped by alter_scale. */
static int sbr_master_log(SBRElement *el, int k0, int k2)
{
    int bands = 14 - 2 * el->freq_scale; /* 12, 10, 8 */
    if (SBR_MODE(el) == SBR_USAC_4_1 && k0 < bands) bands = k0 & ~1;
    double warp = el->alter_scale ? 1.3 : 1.0;
    int two_regions = ((double)k2 / k0 > 2.2449);
    int k1 = two_regions ? 2 * k0 : k2;

    int nb0 = 2 * sbr_round(bands * log2((double)k1 / k0) / 2.0);
    if (nb0 < 1 || nb0 > SBR_MAX_BANDS) return -1;
    uint8_t dk0[SBR_MAX_BANDS];
    sbr_log_widths(dk0, nb0, k0, k1);
    if (dk0[0] == 0) return -1;
    el->f_master[0] = (uint8_t)k0;
    for (int i = 0; i < nb0; i++) el->f_master[i + 1] = (uint8_t)(el->f_master[i] + dk0[i]);
    int n = nb0;

    if (two_regions) {
        int nb1 = 2 * sbr_round(bands * log2((double)k2 / k1) / (2.0 * warp));
        if (nb1 < 1 || n + nb1 > SBR_MAX_BANDS) return -1;
        uint8_t dk1[SBR_MAX_BANDS];
        sbr_log_widths(dk1, nb1, k1, k2);
        if (dk1[0] < dk0[nb0 - 1]) {
            int change = dk0[nb0 - 1] - dk1[0];
            int half = (dk1[nb1 - 1] - dk1[0]) / 2;
            if (change > half) change = half;
            dk1[0] = (uint8_t)(dk1[0] + change);
            dk1[nb1 - 1] = (uint8_t)(dk1[nb1 - 1] - change);
        }
        qsort(dk1, nb1, 1, cmp_u8);
        if (dk1[0] == 0) return -1;
        for (int i = 0; i < nb1; i++) el->f_master[n + i + 1] = (uint8_t)(el->f_master[n + i] + dk1[i]);
        n += nb1;
    }
    return n;
}

/* Master table for bs_freq_scale == 0: uniform spacing, the remainder folded
 * into the outermost bands. */
static int sbr_master_linear(SBRElement *el, int k0, int k2)
{
    int dk = el->alter_scale ? 2 : 1;
    int nb = el->alter_scale ? 2 * sbr_round((k2 - k0) / 4.0) : 2 * ((k2 - k0) / 2);
    if (nb < 1 || nb > SBR_MAX_BANDS) return -1;
    int diff = k2 - (k0 + nb * dk);
    uint8_t vdk[SBR_MAX_BANDS];
    for (int i = 0; i < nb; i++) vdk[i] = (uint8_t)dk;
    int k = diff < 0 ? 0 : nb - 1, incr = diff < 0 ? 1 : -1;
    while (diff != 0) {
        vdk[k] = (uint8_t)(vdk[k] - incr);
        k += incr;
        diff += incr;
    }
    el->f_master[0] = (uint8_t)k0;
    for (int i = 0; i < nb; i++) el->f_master[i + 1] = (uint8_t)(el->f_master[i] + vdk[i]);
    return nb;
}

static bool sbr_build_patches(SBRElement *el, uint32_t sr)
{
    int k0 = el->k0, kx = el->kx, M = el->M;
    int msb = k0, usb = kx, np = 0;
    int goal_sb = (int)((2048000 + (sr >> 1)) / sr);
    int k;
    if (goal_sb < kx + M) {
        for (k = 0; k < el->n_master && el->f_master[k] < goal_sb; k++) ;
    } else {
        k = el->n_master;
    }
    int sb;
    /* Passes that add no patch only reset msb, so a malformed table can
     * revisit the same state forever; a valid one needs few passes. */
    for (int pass = 0;; pass++) {
        if (pass >= 4 * SBR_MAX_PATCHES) return false;
        int j = k + 1, odd;
        do {
            j--;
            sb = el->f_master[j];
            odd = (sb - 2 + k0) & 1;
        } while (sb > k0 - 1 + msb - odd && j > 0);

        if (np >= SBR_MAX_PATCHES) return false;
        int num = sb - usb > 0 ? sb - usb : 0;
        el->patch_num[np] = (uint8_t)num;
        el->patch_start[np] = (uint8_t)(k0 - odd - num);
        if (num > 0) {
            usb = sb;
            msb = sb;
            np++;
        } else {
            msb = kx;
        }
        if (el->f_master[k] - sb < 3) k = el->n_master;
        if (sb == kx + M) break;
    }

    if (np > 1 && el->patch_num[np - 1] < 3) np--;
    el->num_patches = (uint8_t)np;
    return np > 0;
}

static bool sbr_build_limiter(SBRElement *el)
{
    if (el->limiter_bands == 0) {
        el->f_lim[0] = el->f_low[0];
        el->f_lim[1] = el->f_low[el->n_low];
        el->n_lim = 1;
        return true;
    }
    static const double lim_bands[3] = { 1.2, 2.0, 3.0 };
    double lb = lim_bands[el->limiter_bands - 1];

    uint8_t borders[SBR_MAX_PATCHES + 1];
    int nb = 0;
#ifndef FAAD_DISABLE_USAC
    if (SBR_MODE(el) != SBR_HE_AAC && el->stretched) nb = sbr_stretch_borders(el, borders);
#endif
    if (!nb) {
        borders[nb++] = el->kx;
        for (int i = 0; i < el->num_patches - 1; i++) borders[nb] = (uint8_t)(borders[nb - 1] + el->patch_num[i]), nb++;
        /* Not the end of the last patch: with a narrow one dropped it falls short of the top. */
        borders[nb++] = (uint8_t)(el->kx + el->M);
    }

    uint8_t lim[SBR_MAX_LIM + 1];
    int n = 0;
    for (int i = 0; i <= el->n_low; i++) lim[n++] = el->f_low[i];
    for (int i = 0; i < nb; i++) lim[n++] = borders[i];
    qsort(lim, n, 1, cmp_u8);

    int k = 1;
    while (k < n) {
        double oct = log2((double)lim[k] / lim[k - 1]);
        if (oct * lb < 0.49) {
            /* Too narrow: drop the border that is not a patch boundary;
             * two adjacent patch boundaries both stay. */
            int rm;
            if (lim[k] == lim[k - 1]) rm = k;
            else {
                bool kb = false, kb1 = false;
                for (int i = 0; i < nb; i++) { kb |= (borders[i] == lim[k]); kb1 |= (borders[i] == lim[k - 1]); }
                rm = !kb ? k : !kb1 ? k - 1 : -1;
            }
            if (rm < 0) { k++; continue; }
            memmove(lim + rm, lim + rm + 1, (size_t)(n - rm - 1));
            n--;
        } else {
            k++;
        }
    }
    el->n_lim = (uint8_t)(n - 1);
    memcpy(el->f_lim, lim, (size_t)n);
    return el->n_lim >= 1;
}

static bool sbr_build_tables(SBRElement *el, uint32_t sr)
{
    /* the band tables divide by sr; an explicit ASC rate can be anything */
    if (sr < 8000 || sr > 192000) return false;
    bool narrow = SBR_MODE(el) == SBR_USAC_4_1;
    uint32_t band_sr = narrow ? sr / 2 : sr;
    int k0 = sbr_start_band(el, band_sr);
    int k2 = sbr_stop_band(el, band_sr, k0);
    int max_span = (sr <= 32000) ? 48 : (sr <= 44100) ? 35 : 32;
    if (SBR_MODE(el) != SBR_HE_AAC) max_span = narrow ? 56 : sr >= 46009 ? 32 : sr >= 42000 ? 35 : 48;
    if (k2 <= k0 || k2 - k0 > max_span) return false;
    el->k0 = (uint8_t)k0;
    el->k2 = (uint8_t)k2;

    int n = el->freq_scale ? sbr_master_log(el, k0, k2) : sbr_master_linear(el, k0, k2);
    if (n < 1 || el->xover_band >= n) return false;
    el->n_master = (uint8_t)n;
    /* a wider band could not be patched from the few bands below k0 */
    for (int i = 0; narrow && i < n - 1; i++)
        if (el->f_master[i + 1] - el->f_master[i] > k0 - 2) return false;

    el->n_high = (uint8_t)(n - el->xover_band);
    for (int i = 0; i <= el->n_high; i++) el->f_high[i] = el->f_master[el->xover_band + i];
    el->kx = el->f_high[0];
    el->M = (uint8_t)(el->f_high[el->n_high] - el->kx);
    if (el->kx > SBR_LOW_BANDS(el) || el->kx + el->M > 64) return false;

    el->n_low = (uint8_t)((el->n_high + 1) / 2);
    int odd = el->n_high & 1;
    el->f_low[0] = el->f_high[0];
    for (int i = 1; i <= el->n_low; i++) el->f_low[i] = el->f_high[2 * i - odd];

    int nq = el->noise_bands ? sbr_round(el->noise_bands * log2((double)k2 / el->kx)) : 1;
    if (nq < 1) nq = 1;
    if (nq > SBR_MAX_NQ) nq = SBR_MAX_NQ;
    el->n_q = (uint8_t)nq;
    el->f_noise[0] = el->f_low[0];
    int idx = 0;
    for (int k = 1; k <= nq; k++) {
        idx += (el->n_low - idx) / (nq + 1 - k);
        el->f_noise[k] = el->f_low[idx];
    }

    if (!sbr_build_patches(el, sr)) return false;
    return sbr_build_limiter(el);
}

/* Forget the high band that reaches into the next frame. */
static void sbr_drop_tail(SBRChannel *ch)
{
    memset(ch->y_tail, 0, sizeof(ch->y_tail));
    ch->t_E_end_prev = 0;
    ch->kx_prev = 0;
    ch->M_prev = 0;
}

static void sbr_reset_synthesis(SBRChannel *ch)
{
    memset(ch->s_index_prev, 0, sizeof(ch->s_index_prev));
    ch->l_A_prev = -1;
    ch->L_E_prev = 0;
    ch->index_noise = 0;
    ch->index_sine = 0;
    ch->have_frame = false;
    ch->primed = false;
}

/* Bitstream: header, grid, envelopes (§4.6.18.3) */

/* Canonical codewords of each length form a contiguous range. */
int sbr_huff_decode(BitReader *bs, const SBRHuffBook *book)
{
    uint32_t code = 0, first_code = 0;
    for (int len = 1; len <= HB_MAX_LEN; len++) {
        code = (code << 1) | bits_get_1(bs);
        int first = book->first[len], end = book->first[len + 1];
        if (!book->tab) {
            uint32_t index = code - first_code;
            if (index < (uint32_t)(end - first))
                return book->order[first + index] - book->offset;
            first_code = (first_code + (uint32_t)(end - first)) << 1;
        } else {
            for (int i = first; i < end; i++) {
                uint32_t c = book->tab[book->order[i]].code;
                if (c == code) return book->order[i] - book->offset;
                if (c > code) break;
            }
        }
    }
    return 0;
}

static const uint8_t sbr_ceil_log2[] = { 0, 1, 2, 2, 3, 3 };

static bool sbr_read_grid(BitReader *bs, SBRChannel *ch, int num_time_slots, int max_even)
{
    ch->frame_class = (uint8_t)bits_get(bs, 2);
    int L_E;
    switch (ch->frame_class) {
    case 0: { /* FIXFIX */
        int v = (int)(bits_get(bs, 2) & 3);
        L_E = 1 << v;
        if (L_E > max_even) return false;
        uint8_t fr = (uint8_t)bits_get(bs, 1);
        ch->t_E[0] = 0;
        /* The spacing is rounded and the last border is the frame end, so 15 slots
         * give 0 8 15 and 0 4 8 12 15; truncating would put them at 7 and 3 7 11. */
        int spacing = (num_time_slots + (L_E >> 1)) / L_E;
        for (int i = 1; i < L_E; i++) ch->t_E[i] = (uint8_t)(i * spacing);
        ch->t_E[L_E] = (uint8_t)num_time_slots;
        for (int i = 0; i < L_E; i++) ch->freq_res[i] = fr;
        ch->bs_pointer = 0;
        break;
    }
    case 1: { /* FIXVAR */
        int end = num_time_slots + (int)(bits_get(bs, 2) & 3);
        L_E = (int)(bits_get(bs, 2) & 3) + 1;
        if (L_E > 4) return false;
        ch->t_E[0] = 0;
        ch->t_E[L_E] = (uint8_t)end;
        for (int i = 0; i < L_E - 1; i++) {
            int rel = 2 * (int)(bits_get(bs, 2) & 3) + 2;
            ch->t_E[L_E - 1 - i] = (uint8_t)(ch->t_E[L_E - i] - rel);
        }
        ch->bs_pointer = (uint8_t)bits_get(bs, sbr_ceil_log2[L_E]);
        for (int i = 0; i < L_E; i++) ch->freq_res[L_E - 1 - i] = (uint8_t)bits_get(bs, 1);
        break;
    }
    case 2: { /* VARFIX */
        int start = (int)(bits_get(bs, 2) & 3);
        L_E = (int)(bits_get(bs, 2) & 3) + 1;
        if (L_E > 4) return false;
        ch->t_E[0] = (uint8_t)start;
        for (int i = 0; i < L_E - 1; i++) {
            int rel = 2 * (int)(bits_get(bs, 2) & 3) + 2;
            ch->t_E[i + 1] = (uint8_t)(ch->t_E[i] + rel);
        }
        ch->t_E[L_E] = (uint8_t)num_time_slots;
        ch->bs_pointer = (uint8_t)bits_get(bs, sbr_ceil_log2[L_E]);
        for (int i = 0; i < L_E; i++) ch->freq_res[i] = (uint8_t)bits_get(bs, 1);
        break;
    }
    default: { /* VARVAR */
        int start = (int)(bits_get(bs, 2) & 3);
        int end = num_time_slots + (int)(bits_get(bs, 2) & 3);
        int rel0 = (int)(bits_get(bs, 2) & 3);
        int rel1 = (int)(bits_get(bs, 2) & 3);
        L_E = rel0 + rel1 + 1;
        if (L_E > 5) return false;
        ch->t_E[0] = (uint8_t)start;
        for (int i = 0; i < rel0; i++) {
            int rel = 2 * (int)(bits_get(bs, 2) & 3) + 2;
            ch->t_E[i + 1] = (uint8_t)(ch->t_E[i] + rel);
        }
        ch->t_E[L_E] = (uint8_t)end;
        for (int i = 0; i < rel1; i++) {
            int rel = 2 * (int)(bits_get(bs, 2) & 3) + 2;
            ch->t_E[L_E - 1 - i] = (uint8_t)(ch->t_E[L_E - i] - rel);
        }
        ch->bs_pointer = (uint8_t)bits_get(bs, sbr_ceil_log2[L_E]);
        for (int i = 0; i < L_E; i++) ch->freq_res[i] = (uint8_t)bits_get(bs, 1);
        break;
    }
    }
    ch->L_E = (uint8_t)L_E;
    for (int i = 0; i < L_E; i++)
        if (ch->t_E[i + 1] <= ch->t_E[i] || ch->t_E[i + 1] > num_time_slots + 3) return false;
    if (ch->bs_pointer > L_E) return false;

    /* Transient envelope l_A and the noise floor borders (§4.6.18.3.3). */
    int p = ch->bs_pointer, mid;
    switch (ch->frame_class) {
    case 0:  ch->l_A = -1; mid = L_E / 2; break;
    case 2:  ch->l_A = (int8_t)(p > 1 ? p - 1 : -1); mid = (p == 0) ? 1 : (p == 1) ? L_E - 1 : p - 1; break;
    default: ch->l_A = (int8_t)(p ? L_E + 1 - p : -1); mid = (p > 1) ? L_E + 1 - p : L_E - 1; break;
    }
    if (mid < 0) mid = 0;
    ch->L_Q = (uint8_t)(L_E > 1 ? 2 : 1);
    ch->t_Q[0] = ch->t_E[0];
    if (ch->L_Q == 1) {
        ch->t_Q[1] = ch->t_E[L_E];
    } else {
        ch->t_Q[1] = ch->t_E[mid];
        ch->t_Q[2] = ch->t_E[L_E];
    }
    return true;
}

/* Highest level in 1.5 dB steps. A full-scale square wave reaches 72. More comes
 * from damage, and squares of it can overflow. */
#define SBR_ENV_MAX 76

static bool sbr_read_envelope(BitReader *bs, const SBRElement *el, SBRChannel *ch, bool balance, bool inter_tes)
{
    /* 3.0 dB resolution: 5-bit start (6 for the balance channel); 1.5 dB: 7 (6). */
    int start_bits = ch->amp_res ? (balance ? 5 : 6) : (balance ? 6 : 7);
    const SBRHuffBook *t_book = &sbr_books[ch->amp_res ? (balance ? HB_T_ENV_BAL_30 : HB_T_ENV_30)
                                                       : (balance ? HB_T_ENV_BAL_15 : HB_T_ENV_15)];
    const SBRHuffBook *f_book = &sbr_books[ch->amp_res ? (balance ? HB_F_ENV_BAL_30 : HB_F_ENV_30)
                                                       : (balance ? HB_F_ENV_BAL_15 : HB_F_ENV_15)];

    /* The balance channel is coded at half resolution: its values count double. */
    int scale = balance ? 2 : 1;
    /* xHE-AAC conceals the whole frame for a bad level, so it gets more room:
     * up to 2^80, far above any level, which still fits a float. */
    bool wide = SBR_MODE(el) != SBR_HE_AAC;
    int lowest = wide ? -128 : -8, highest = (wide ? 160 : SBR_ENV_MAX) >> ch->amp_res;
    ch->tes_modes = 0;
    for (int l = 0; l < ch->L_E; l++) {
        int nb = ch->freq_res[l] ? el->n_high : el->n_low;
        if (ch->df_env[l] == 0) {
            ch->E[l][0] = (int16_t)(scale * (int)bits_get(bs, start_bits));
            for (int k = 1; k < nb; k++) {
                int d = scale * sbr_huff_decode(bs, f_book);
                ch->E[l][k] = (int16_t)(ch->E[l][k - 1] + d);
            }
        } else {
            /* Time deltas against the previous envelope, mapped across a
             * resolution change (§4.6.18.6.2). */
            if (l == 0 && ch->lost) return false;
            const int16_t *prev = (l == 0) ? ch->E_prev : ch->E[l - 1];
            int r_prev = (l == 0) ? ch->freq_res_prev : ch->freq_res[l - 1];
            for (int k = 0; k < nb; k++) {
                int d = scale * sbr_huff_decode(bs, t_book);
                int ref;
                if (r_prev == ch->freq_res[l]) {
                    ref = prev[k];
                } else if (ch->freq_res[l]) {
                    int i = 0;
                    while (i + 1 < el->n_low && el->f_high[k] >= el->f_low[i + 1]) i++;
                    ref = prev[i];
                } else {
                    int i = 0;
                    while (i < el->n_high && el->f_high[i] != el->f_low[k]) i++;
                    ref = prev[i < el->n_high ? i : el->n_high - 1];
                }
                ch->E[l][k] = (int16_t)(ref + d);
            }
        }
        for (int k = 0; k < nb; k++) {
            if (ch->E[l][k] < lowest || ch->E[l][k] > highest) return false;
        }
        if (inter_tes && bits_get(bs, 1)) ch->tes_modes |= (uint16_t)(bits_get(bs, 2) << (2 * l));
    }
    return true;
}

static bool sbr_read_noise(BitReader *bs, const SBRElement *el, SBRChannel *ch, bool balance)
{
    const SBRHuffBook *t_book = &sbr_books[balance ? HB_T_NOISE_BAL_30 : HB_T_NOISE_30];
    const SBRHuffBook *f_book = &sbr_books[balance ? HB_F_ENV_BAL_30 : HB_F_ENV_30];

    int scale = balance ? 2 : 1;
    for (int l = 0; l < ch->L_Q; l++) {
        if (ch->df_noise[l] == 0) {
            ch->Q[l][0] = (int16_t)(scale * (int)bits_get(bs, 5));
            for (int k = 1; k < el->n_q; k++) {
                int d = scale * sbr_huff_decode(bs, f_book);
                ch->Q[l][k] = (int16_t)(ch->Q[l][k - 1] + d);
            }
        } else {
            const int16_t *prev = (l == 0) ? ch->Q_prev : ch->Q[l - 1];
            for (int k = 0; k < el->n_q; k++) {
                int d = scale * sbr_huff_decode(bs, t_book);
                ch->Q[l][k] = (int16_t)(prev[k] + d);
            }
        }
        for (int k = 0; k < el->n_q; k++) {
            if (ch->Q[l][k] < -60 || ch->Q[l][k] > 60) return false;
        }
    }
    return true;
}

/* The optional header fields, in either syntax. Returns which were sent. */
static int sbr_read_extras(BitReader *bs, SBRElement *h)
{
    bool extra1 = bits_get(bs, 1);
    bool extra2 = bits_get(bs, 1);
    h->freq_scale  = extra1 ? (uint8_t)bits_get(bs, 2) : 2;
    h->alter_scale = extra1 ? (uint8_t)bits_get(bs, 1) : 1;
    h->noise_bands = extra1 ? (uint8_t)bits_get(bs, 2) : 2;
    h->limiter_bands  = extra2 ? (uint8_t)bits_get(bs, 2) : 2;
    h->limiter_gains  = extra2 ? (uint8_t)bits_get(bs, 2) : 2;
    h->interpol_freq  = extra2 ? (uint8_t)bits_get(bs, 1) : 1;
    h->smoothing_mode = extra2 ? (uint8_t)bits_get(bs, 1) : 1;
    return extra1 | extra2 << 1;
}

/* Take over a parsed header. A change to anything the tables depend on
 * resets the element. */
static bool sbr_set_header(SBRElement *el, const SBRElement *h, uint32_t sr, bool *reset)
{
    *reset = !el->header_present || h->start_freq != el->start_freq || h->stop_freq != el->stop_freq ||
             h->xover_band != el->xover_band || h->freq_scale != el->freq_scale ||
             h->alter_scale != el->alter_scale || h->noise_bands != el->noise_bands;
    *el = *h;
    el->header_present = !*reset || sbr_build_tables(el, sr);
    return el->header_present;
}

/* Clear what the deltas refer to in channels that do not continue. */
static void sbr_restart_channels(SBRElement *el, SBRChannel *ch, int nch, uint32_t ch0, bool *reset)
{
    /* A channel continues only from this element's previous fill. New tables
     * start it over, and so does a change of element layout: a channel that
     * fill did not include holds another element's deltas and history, and
     * a single channel and a pair share neither. */
    if (el->nch != nch) *reset = true;
    for (int c = 0; c < nch; c++) {
        if (!*reset && ch[c].el_ch == ch0) continue;
        memset(ch[c].E_prev, 0, sizeof(ch[c].E_prev));
        memset(ch[c].Q_prev, 0, sizeof(ch[c].Q_prev));
        ch[c].freq_res_prev = 1;
    }
    el->nch = (uint8_t)nch;
}

/* Everything from the coupling flag to the sinusoid flags. USAC (usac set) adds
 * the transposer fields and inter-TES, and an independent frame leaves out the
 * directions that could only be zero. */
#ifdef FAAD_DISABLE_USAC
typedef void SBRUsacConfig;
#define SBR_CFG(usac, tool) false
#else
#define SBR_CFG(usac, tool) ((usac) && (usac)->tool)
#endif

#ifndef FAAD_DISABLE_USAC
/* A predictive frame has one envelope per time slot, so its grid only places the
 * noise and says where high bands begin and end. */
static void sbr_read_predictive_grid(BitReader *bs, const SBRElement *el, SBRChannel *ch)
{
    int start = ch->t_E_end_prev / SBR_RATE(el) - SBR_TIME_SLOTS;
    uint8_t noise = (uint8_t)bits_get(bs, 4);

    ch->frame_class = 1;
    ch->l_A = -1;
    ch->bs_pointer = 0;
    ch->L_E = ch->L_Q = noise ? 2 : 1;
    ch->freq_res[0] = ch->freq_res[1] = 0;
    ch->t_E[0] = ch->t_Q[0] = (uint8_t)(start > 0 ? start : 0);
    ch->t_E[1] = ch->t_Q[1] = noise;
    uint32_t more = bits_get(bs, 1) ? 1 + bits_get(bs, 2) : 0;
    ch->t_E[ch->L_E] = ch->t_Q[ch->L_Q] = (uint8_t)(SBR_TIME_SLOTS + more);
}
#endif

static bool sbr_read_channels(BitReader *bs, SBRElement *el, SBRChannel *ch, int nch, int num_time_slots,
                              const SBRUsacConfig *usac, bool indep)
{
    el->coupling = (nch == 2) ? bits_get(bs, 1) : false;
    int own = el->coupling ? 1 : nch; /* channels with a grid of their own */
    bool inter_tes = SBR_CFG(usac, inter_tes);
    bool predictive = SBR_PREDICTIVE(el);

#ifndef FAAD_DISABLE_USAC
    for (int c = 0; c < nch && SBR_CFG(usac, harmonic); c++) {
        if (c < own) {
            ch[c].harmonic = !bits_get(bs, 1);
            if (ch[c].harmonic) bits_skip(bs, 1);  /* oversampling makes no difference here */
            ch[c].pitch = ch[c].harmonic && bits_get(bs, 1) ? (uint8_t)bits_get(bs, 7) : 0;
        } else {
            ch[c].harmonic = ch[0].harmonic;
            ch[c].pitch = ch[0].pitch;
        }
    }
    if (predictive) {
        sbr_read_predictive_grid(bs, el, ch);
        if (ch->t_E[ch->L_E] > SBR_TIME_SLOTS + 3) return false;
    }
#endif
    for (int c = 0; !predictive && c < own; c++)
        if (!sbr_read_grid(bs, &ch[c], num_time_slots, usac ? 8 : 4)) return false;
    if (el->coupling) {
        SBRChannel *a = &ch[0], *b = &ch[1];
        b->frame_class = a->frame_class; b->L_E = a->L_E; b->L_Q = a->L_Q;
        b->bs_pointer = a->bs_pointer; b->l_A = a->l_A;
        memcpy(b->t_E, a->t_E, sizeof(b->t_E));
        memcpy(b->t_Q, a->t_Q, sizeof(b->t_Q));
        memcpy(b->freq_res, a->freq_res, sizeof(b->freq_res));
    }
    for (int c = 0; c < nch; c++) {
        /* a single FIXFIX envelope is always coded at 1.5 dB */
        ch[c].amp_res = (ch[c].frame_class == 0 && ch[c].L_E == 1) ? false : el->amp_res;
        for (int l = 0; !predictive && l < ch[c].L_E && l < SBR_MAX_ENV; l++)
            ch[c].df_env[l] = (indep && l == 0) ? 0 : (uint8_t)bits_get(bs, 1);
        for (int l = 0; l < ch[c].L_Q && l < 2; l++)
            ch[c].df_noise[l] = (indep && l == 0) ? 0 : (uint8_t)bits_get(bs, 1);
    }
    for (int c = 0; c < own; c++)
        for (int k = 0; k < el->n_q && k < SBR_MAX_NQ; k++) ch[c].invf_mode[k] = (uint8_t)bits_get(bs, 2);
    if (el->coupling) {
        memcpy(ch[1].invf_mode, ch[0].invf_mode, sizeof(ch[0].invf_mode));
        for (int c = 0; c < 2; c++)
            if (!sbr_read_envelope(bs, el, &ch[c], c, inter_tes) || !sbr_read_noise(bs, el, &ch[c], c)) return false;
    } else {
#ifndef FAAD_DISABLE_USAC
        if (predictive) {
            if (!sbr_predict_read(bs, usac->predict, indep)) return false;
            ch->tes_modes = 0;
            /* what deltas of the next frame refer to */
            memset(ch->E, 0, 2 * sizeof(ch->E[0]));
        }
#endif
        for (int c = 0; !predictive && c < nch; c++)
            if (!sbr_read_envelope(bs, el, &ch[c], false, inter_tes)) return false;
        for (int c = 0; c < nch; c++)
            if (!sbr_read_noise(bs, el, &ch[c], false)) return false;
    }
    for (int c = 0; c < nch; c++) {
        ch[c].add_harmonic_flag = bits_get(bs, 1);
        memset(ch[c].add_harmonic, 0, sizeof(ch[c].add_harmonic));
        if (ch[c].add_harmonic_flag)
            for (int k = 0; k < el->n_high; k++) ch[c].add_harmonic[k] = (uint8_t)bits_get(bs, 1);
    }
#ifndef FAAD_DISABLE_USAC
    if (predictive)
        usac->predict->sine_start = ch->add_harmonic_flag && bits_get(bs, 1) ? (uint8_t)bits_get(bs, 5) : 31;
#endif
    return true;
}

static faad_status sbr_read_extension(struct faad_decoder *dec, BitReader *bs, uint32_t ch0, uint32_t syntax_id, bool crc)
{
    int nch = (syntax_id == ID_CPE) ? 2 : 1;
    SBRElement *el = &dec->sbr_el[ch0];
    bool reset_synthesis = false;
    if (crc) bits_skip(bs, 10); /* bs_sbr_crc_bits, not verified */
    uint32_t sbr_sr = 2 * dec->core_sample_rate;

    if (bits_get(bs, 1)) { /* bs_header_flag */
        SBRElement h = *el;
        h.amp_res    = bits_get(bs, 1);
        h.start_freq = (uint8_t)bits_get(bs, 4);
        h.stop_freq  = (uint8_t)bits_get(bs, 4);
        h.xover_band = (uint8_t)bits_get(bs, 3);
        bits_skip(bs, 2);
        int extras = sbr_read_extras(bs, &h);
        (void)extras;
#ifdef FAAD_STATS
        g_faadStats.sbrHeaderCount++;
#endif
        if (!sbr_set_header(el, &h, sbr_sr, &reset_synthesis)) return FAAD_ERR_DECODE_FAILED;
#ifdef FAAD_STATS
        {
            FILE *df = faad_dump_file();
            if (df) {
                fprintf(df, "H %u %d %d %u %u %u %u %u %u %u %u %u %u %d %u %u %u %u %u %d %d\n",
                        g_faadStats.totalFrames, nch, (int)el->amp_res, el->start_freq, el->stop_freq,
                        el->xover_band, el->freq_scale, el->alter_scale, el->noise_bands,
                        el->limiter_bands, el->limiter_gains, el->interpol_freq, el->smoothing_mode,
                        (int)reset_synthesis, el->kx, el->M, el->n_low, el->n_high, el->n_q,
                        extras & 1, extras >> 1);
            }
        }
#endif
    }
    if (!el->header_present) {
        /* A stream joined between SBR headers has no tables yet, but its output
         * format must not change when the first header arrives: play the core at
         * the SBR rate until then. */
        dec->sbr_present = true;
        return FAAD_OK;
    }

    SBRChannel *chs = &dec->sbr[ch0];
    sbr_restart_channels(el, chs, nch, ch0, &reset_synthesis);
    /* sbr_single_channel_element / sbr_channel_pair_element (§4.6.18.3.4) */
    bool data_extra = bits_get(bs, 1);
    if (data_extra) bits_skip(bs, 4 * (uint32_t)nch); /* bs_reserved, ahead of bs_coupling */
    if (!sbr_read_channels(bs, el, chs, nch, FRAME_IS_960(dec) ? 15 : 16, NULL, false)) return FAAD_ERR_DECODE_FAILED;
#ifdef FAAD_STATS
    g_faadStats.sbrEnvelopeSum += chs[0].L_E;
#endif

    if (bits_get(bs, 1)) { /* bs_extended_data */
        uint32_t cnt = bits_get(bs, 4);
        if (cnt == 15) cnt += bits_get(bs, 8);
        uint32_t end = bits_get_consumed(bs) + cnt * 8;
        while (bits_get_consumed(bs) + 7 < end) {
            uint32_t id = bits_get(bs, 2);
#ifndef FAAD_DISABLE_PS
            if (id == PS_EXTENSION_DATA && !faad_folded(dec)) {
                uint32_t here = bits_get_consumed(bs);
                if (faad_ensure_ps(dec) != FAAD_OK) return FAAD_ERR_NO_MEMORY;
                ps_read_data(dec, bs, end > here ? end - here : 0);
#ifdef FAAD_STATS
                g_faadStats.framePsBits += bits_get_consumed(bs) - here;
#endif
                break;
            }
#endif
            (void)id;
            break;
        }
        uint32_t consumed = bits_get_consumed(bs);
        if (consumed < end) bits_skip(bs, end - consumed);
    }

    if (bs->overread) return FAAD_ERR_DECODE_FAILED;
    /* Synthesis history is not read by the parser. Commit its reset only
     * after a valid fill, keeping it out of the rollback snapshot. */
    for (int c = 0; c < nch; c++) {
        if (reset_synthesis || chs[c].el_ch != ch0) {
            memset(chs[c].x_low_tail, 0, sizeof(chs[c].x_low_tail));
            memset(chs[c].bw_array, 0, sizeof(chs[c].bw_array));
            memset(chs[c].invf_mode_prev, 0, sizeof(chs[c].invf_mode_prev));
            sbr_reset_synthesis(&chs[c]);
            sbr_drop_tail(&chs[c]);
        }
        chs[c].have_frame = true;
        chs[c].lost = false;
        chs[c].el_ch = (uint8_t)ch0;
    }
    dec->sbr_present = true;
    return FAAD_OK;
}

/* Only parsing state needs a transaction; synthesis history is unchanged
 * until the fill succeeds. Failed fills must not replace valid history. */
typedef struct {
    SBRElement el;
    uint8_t ch[2][offsetof(SBRChannel, bw_array)];
} SBRSaved;

static void sbr_save(SBRSaved *saved, const SBRElement *el, const SBRChannel *ch, int nch)
{
    saved->el = *el;
    for (int c = 0; c < nch; c++) memcpy(saved->ch[c], &ch[c], sizeof(saved->ch[c]));
}

static void sbr_restore(const SBRSaved *saved, SBRElement *el, SBRChannel *ch, int nch)
{
    *el = saved->el;
    for (int c = 0; c < nch; c++) memcpy(&ch[c], saved->ch[c], sizeof(saved->ch[c]));
}

faad_status sbr_decode_extension(struct faad_decoder *dec, BitReader *bs, uint32_t ch0, uint32_t syntax_id, bool crc)
{
    uint32_t nch = syntax_id == ID_CPE ? 2 : 1;
    if (faad_ensure_sbr(dec) != FAAD_OK) return FAAD_ERR_NO_MEMORY;
    if (ch0 + nch > SBR_CHANNELS(dec)) return FAAD_ERR_INVALID_ARGUMENT;
    SBRSaved saved;
    sbr_save(&saved, &dec->sbr_el[ch0], &dec->sbr[ch0], (int)nch);
#ifndef FAAD_DISABLE_PS
    uint8_t saved_ps[offsetof(PSState, in_buf)] = {0};
    bool ps_present = dec->ps_present;
    if (dec->ps) memcpy(saved_ps, dec->ps, sizeof(saved_ps));
#endif
    faad_status st = sbr_read_extension(dec, bs, ch0, syntax_id, crc);
    if (bs->overread && st == FAAD_OK) st = FAAD_ERR_DECODE_FAILED;
    if (st != FAAD_OK) {
        sbr_restore(&saved, &dec->sbr_el[ch0], &dec->sbr[ch0], (int)nch);
#ifndef FAAD_DISABLE_PS
        if (dec->ps) memcpy(dec->ps, saved_ps, sizeof(saved_ps));
        dec->ps_present = ps_present;
#endif
    }
    return st;
}

/* One band's slots in a buffer of the workspace. The row length depends on the
 * ratio; callers look it up once, as stores to the rows could alias it. */
static inline float (*sbr_row(float (*buf)[SBR_BUF_SLOTS][2], int stride, int k))[2]
{
    return (float (*)[2])buf + k * stride;
}

/* One band's slots of adjusted HF kept for the next frame. 4:1 keeps twice as
 * many, so bands 32 and up go to the caller's extension. */
static inline float (*sbr_tail_row(const SBRElement *el, const SBRChannel *ch, const SBRScratch *sc, int k))[2]
{
    if (SBR_RATE(el) == 2) return (float (*)[2])ch->y_tail[k];
    return k < 32 ? (float (*)[2])ch->y_tail + 12 * k : sc->tail + 12 * (k - 32);
}

/* Copy the slots of one band that pass between frames: 'usual' of them, and six
 * more at 4:1. Constant sizes keep library calls out of the band loops. */
static inline void sbr_copy(float (*dst)[2], const float (*src)[2], int n, int usual)
{
    memcpy(dst, src, sizeof(float[2]) * (size_t)usual);
    if (SBR_WIDE && n > usual) memcpy(dst + usual, src + usual, sizeof(float[SBR_HF_TAIL_SLOTS][2]));
}

/* HF generation (§4.6.18.6) */

/* Chirp factors from the inverse filtering modes (§4.6.18.6.1). */
static void sbr_chirp(const SBRElement *el, SBRChannel *ch)
{
    static const float new_bw_tab[4] = { 0.0f, 0.75f, 0.9f, 0.98f };
    for (int k = 0; k < el->n_q; k++) {
        /* a switch between OFF and LOW in either direction lands on 0.6 */
        float nb = (ch->invf_mode[k] + ch->invf_mode_prev[k] == 1) ? 0.6f : new_bw_tab[ch->invf_mode[k] & 3];
        float prev = ch->bw_array[k];
        float t = (nb < prev) ? 0.75f * nb + 0.25f * prev : 0.90625f * nb + 0.09375f * prev;
        if (t < 0.015625f) t = 0.0f;
        if (t >= 0.99609375f) t = 0.99609375f;
        ch->bw_array[k] = t;
        ch->invf_mode_prev[k] = ch->invf_mode[k];
    }
}

/* Second-order covariance LPC of one low band over the whole buffer. */
static void sbr_lpc(float (*x)[2], int slots, float a0[2], float a1[2])
{
    float p01r = 0, p01i = 0, p02r = 0, p02i = 0, p11 = 0, p12r = 0, p12i = 0, p22 = 0;
    for (int n = SBR_T_HFADJ; n < slots; n++) {
        float x0r = x[n][0], x0i = x[n][1];
        float x1r = x[n - 1][0], x1i = x[n - 1][1];
        float x2r = x[n - 2][0], x2i = x[n - 2][1];
        /* phi(i,j) = sum x(n-i) conj(x(n-j)) */
        p01r += x0r * x1r + x0i * x1i; p01i += x0i * x1r - x0r * x1i;
        p02r += x0r * x2r + x0i * x2i; p02i += x0i * x2r - x0r * x2i;
        p12r += x1r * x2r + x1i * x2i; p12i += x1i * x2r - x1r * x2i;
        p11 += x1r * x1r + x1i * x1i;
        p22 += x2r * x2r + x2i * x2i;
    }
    float d = p22 * p11 - (p12r * p12r + p12i * p12i) * (1.0f / 1.000001f);
    float a1r = 0, a1i = 0, a0r = 0, a0i = 0;
    if (d != 0.0f) {
        /* alpha1 = (phi01 phi12 - phi02 phi11) / d */
        float inv = 1.0f / d;
        a1r = (p01r * p12r - p01i * p12i - p02r * p11) * inv;
        a1i = (p01r * p12i + p01i * p12r - p02i * p11) * inv;
    }
    if (p11 != 0.0f) {
        /* alpha0 = -(phi01 + alpha1 conj(phi12)) / phi11 */
        float inv = 1.0f / p11;
        a0r = -(p01r + a1r * p12r + a1i * p12i) * inv;
        a0i = -(p01i + a1i * p12r - a1r * p12i) * inv;
    }
    /* so written, NaN from the overflow of damaged input counts as too large */
    if (!(a0r * a0r + a0i * a0i < 16.0f && a1r * a1r + a1i * a1i < 16.0f)) {
        a0r = a0i = a1r = a1i = 0.0f;
    }
    a0[0] = a0r; a0[1] = a0i;
    a1[0] = a1r; a1[1] = a1i;
}

#ifndef FAAD_DISABLE_USAC
/* USAC pre-flattening: gains that take the spectral tilt of the source bands,
 * a cubic fitted to their levels in dB, out of the patches. Polynomials
 * orthogonal over the bands need no equations solved, and fewer than four
 * bands simply end the fit at a lower degree. */
static void sbr_flatten_gains(const SBRElement *el, const SBRScratch *sc, int start, int end, float gain[32])
{
    int stride = SBR_BUF(el);
    int k0 = el->k0;
    float level[32], fit[32] = {0}, p1[32], p2[32] = {0};
    for (int k = 0; k < k0; k++) {
        float (*xl)[2] = sbr_row(sc->x_low, stride, k), e = 0.0f;
        for (int n = start; n < end; n++) e += xl[n][0] * xl[n][0] + xl[n][1] * xl[n][1];
        level[k] = 10.0f * log10f(e / (float)(end - start) + 1.0f);
        p1[k] = 1.0f;
    }
    float norm1 = (float)k0, beta = 0.0f;
    for (int d = 1; d <= 3 && d < k0; d++) {
        float dot = 0.0f, norm = 0.0f;
        for (int k = 0; k < k0; k++) {
            float p = ((float)k - 0.5f * (float)(k0 - 1)) * p1[k] - beta * p2[k];
            p2[k] = p1[k];
            p1[k] = p;
            dot += level[k] * p;
            norm += p * p;
        }
        for (int k = 0; k < k0; k++) fit[k] += dot / norm * p1[k];
        beta = norm / norm1;
        norm1 = norm;
    }
    /* the constant term is the mean level, which the gain leaves in place */
    for (int k = 0; k < k0; k++) gain[k] = powf(10.0f, -fit[k] / 20.0f);
}
#endif

/* A patched band: its source, whitened as far as the chirp factor says. */
static inline void sbr_whiten(float (*xh)[2], const float (*xl)[2], const float a0[2], const float a1[2], float bw, int start, int end)
{
    float bw2 = bw * bw;
    float c0r = a0[0] * bw, c0i = a0[1] * bw;
    float c1r = a1[0] * bw2, c1i = a1[1] * bw2;
    for (int n = start; n < end; n++) {
        xh[n][0] = xl[n][0] + c0r * xl[n - 1][0] - c0i * xl[n - 1][1] + c1r * xl[n - 2][0] - c1i * xl[n - 2][1];
        xh[n][1] = xl[n][1] + c0r * xl[n - 1][1] + c0i * xl[n - 1][0] + c1r * xl[n - 2][1] + c1i * xl[n - 2][0];
    }
}

static void sbr_hf_generate(const SBRElement *el, SBRChannel *ch, SBRScratch *sc)
{
    /* predictor per source band, computed the first time a patch uses it */
    float a0[32][2], a1[32][2];
    bool have_lpc[32] = { false };

    int stride = SBR_BUF(el);
    int start = SBR_RATE(el) * ch->t_E[0] + SBR_T_HFADJ;
    int end = SBR_RATE(el) * ch->t_E[ch->L_E] + SBR_T_HFADJ;
#ifndef FAAD_DISABLE_USAC
    float flat[32];
    bool flatten = SBR_MODE(el) != SBR_HE_AAC && el->preflatten;
    if (flatten) sbr_flatten_gains(el, sc, start, end, flat);
#endif
    int k = el->kx, g = 0;
    for (int i = 0; i < el->num_patches; i++) {
        for (int x = 0; x < el->patch_num[i]; x++, k++) {
            int p = el->patch_start[i] + x;
            float (*xl)[2] = sbr_row(sc->x_low, stride, p);
            float (*xh)[2] = sbr_row(sc->y, stride, k);
            if (!have_lpc[p]) {
                sbr_lpc(xl, SBR_BUF(el), a0[p], a1[p]);
                have_lpc[p] = true;
            }
            while (g < el->n_q && k >= el->f_noise[g + 1]) g++;
            sbr_whiten(xh, (const float (*)[2])xl, a0[p], a1[p], ch->bw_array[g], start, end);
#ifndef FAAD_DISABLE_USAC
            for (int n = start; flatten && n < end; n++) {
                xh[n][0] *= flat[p];
                xh[n][1] *= flat[p];
            }
#endif
        }
    }
}

#ifndef FAAD_DISABLE_USAC
/* The same with the transposer, whose bands are each their own source. Without sc
 * only what reaches into the next frame is made. */
static void sbr_hf_transpose(const SBRElement *el, const SBRChannel *ch, SBRScratch *sc,
                             SBRTransposer *t, uint8_t pitch)
{
    int stride = SBR_BUF(el), slots = SBR_RATE(el) * SBR_TIME_SLOTS;
    int start = SBR_RATE(el) * ch->t_E[0] + SBR_T_HFADJ;
    int end = SBR_RATE(el) * ch->t_E[ch->L_E] + SBR_T_HFADJ;
    int first = sc ? 6 : SBR_TRANSPOSE_PAST(slots) + 9 - SBR_TRANSPOSE_OVER(slots) / 2;
    SBRRoots r = { .band = { -1, -1, -1, -1 } };
    float row[SBR_TRANSPOSE_ROW][2];

    for (int b = el->kx; b < el->kx + el->M; b++) {
        float a0[2], a1[2];
        bool have_lpc = false;
        if (t->source[b] != b) continue;
        sbr_transpose_band(t, b, slots, first, (float)pitch / (slots == 64 ? 24.0f : 12.0f), &r, row);
        for (int k = b, g = 0; sc && k < el->kx + el->M; k++) {
            if (t->source[k] != b) continue;
            float (*xh)[2] = sbr_row(sc->y, stride, k);
            while (g < el->n_q && k >= el->f_noise[g + 1]) g++;
            if (ch->bw_array[g] == 0.0f) {
                memcpy(xh + start, row + start, sizeof(float[2]) * (size_t)(end - start));
                continue;
            }
            if (!have_lpc) sbr_lpc(row, stride, a0, a1);
            have_lpc = true;
            sbr_whiten(xh, (const float (*)[2])row, a0, a1, ch->bw_array[g], start, end);
        }
    }
}

/* Give the transposer the newest frame of low bands. Returns the frame before it,
 * which is the one to put out. */
static const float *sbr_transposer_advance(const SBRUsac *u, int c, const float *in, bool subbands, bool have_hf)
{
    SBRTransposer *t = &u->transposer[c];
    SBRChannel *ch = &u->ch[c];
    const SBRElement *el = u->el;
    int na = SBR_USAC_BANDS(el->mode), slots = SBR_USAC_SLOTS(el->mode);
    float (*low[3])[2];

    t->newest = (uint8_t)((t->newest + 1) % 3);
    for (int i = 0; i < 3; i++) low[i] = t->low[(t->newest + 3 - i) % 3];
    if (subbands) memcpy(low[0], in, sizeof(float[2]) * (size_t)(slots * na));
    for (int n = 0; !subbands && n < slots; n += 2) {
        float slot[2][32][2];
        qmf_analysis_pair(ch, in + n * na, slot[0], slot[1], na);
        for (int s = 0; s < 2; s++) memcpy(low[0] + (n + s) * na, slot[s], sizeof(float[2]) * (size_t)na);
    }
    if (el->header_present) {
        bool harmonic = have_hf && ch->harmonic;
        /* New tables make it start over with the last two frames it had. */
        if (!t->m) {
            sbr_transpose_reset(t, el);
            sbr_transpose_input(t, (const float (*)[2])low[2], slots, na);
            sbr_transpose_input(t, (const float (*)[2])low[1], slots, na);
            t->stale = true;
        }
        if (harmonic && t->stale) sbr_hf_transpose(el, ch, NULL, t, t->pitch);
        sbr_transpose_input(t, (const float (*)[2])low[0], slots, na);
        t->stale = !harmonic;
        t->pitch = have_hf ? ch->pitch : 0;
    }
    return low[1][0];
}
#endif

/* Envelope adjustment (§4.6.18.7) */

/* 2^(n/2) built from the float exponent field; the envelope and noise
 * scalefactors are integers, so no pow() is needed. */
static inline float sbr_pow2_half(int n)
{
    union { uint32_t u; float f; } v;
    int e = n >> 1; /* floor(n/2), also for negative n */
    if (e < -126) return 0.0f;
    if (e > 127) e = 127;
    v.u = (uint32_t)(e + 127) << 23;
    return (n & 1) ? v.f * 1.41421356f : v.f;
}

/* Envelope and noise-floor scalefactors to linear values (§4.6.18.7.1):
 * E = 64 * 2^(E_q / 2) at 1.5 dB steps or 64 * 2^E_q at 3 dB, and
 * Q = 2^(6 - Q_q). A coupled pair sends a level and a balance; the level
 * splits as 2E / (1 + 2^(pan - balance)) and its complement. */
static void sbr_dequant(const SBRElement *el, SBRChannel *c0, SBRChannel *c1,
                        float E0[SBR_MAX_ENV][SBR_MAX_BANDS], float Q0[2][SBR_MAX_NQ],
                        float E1[SBR_MAX_ENV][SBR_MAX_BANDS], float Q1[2][SBR_MAX_NQ])
{
    if (!el->coupling || !c1) {
        SBRChannel *chs[2] = { c0, c1 };
        float (*Es[2])[SBR_MAX_BANDS] = { E0, E1 };
        float (*Qs[2])[SBR_MAX_NQ] = { Q0, Q1 };
        for (int c = 0; c < 2 && chs[c]; c++) {
            SBRChannel *ch = chs[c];
            int step = ch->amp_res ? 2 : 1; /* half-steps per unit */
            for (int l = 0; l < ch->L_E; l++) {
                int nb = ch->freq_res[l] ? el->n_high : el->n_low;
                for (int k = 0; k < nb; k++) Es[c][l][k] = 64.0f * sbr_pow2_half(step * ch->E[l][k]);
            }
            for (int l = 0; l < ch->L_Q; l++)
                for (int k = 0; k < el->n_q; k++) Qs[c][l][k] = sbr_pow2_half(2 * (SBR_NOISE_FLOOR_OFFSET - ch->Q[l][k]));
        }
        return;
    }
    int step = c0->amp_res ? 2 : 1;
    int pan = c0->amp_res ? 12 : 24;
    for (int l = 0; l < c0->L_E; l++) {
        int nb = c0->freq_res[l] ? el->n_high : el->n_low;
        for (int k = 0; k < nb; k++) {
            float e = 64.0f * sbr_pow2_half(step * c0->E[l][k]);
            float b = sbr_pow2_half(step * (pan - c1->E[l][k]));
            E0[l][k] = 2.0f * e / (1.0f + b);
            E1[l][k] = 2.0f * e / (1.0f + 1.0f / b);
        }
    }
    for (int l = 0; l < c0->L_Q; l++) {
        for (int k = 0; k < el->n_q; k++) {
            float q = sbr_pow2_half(2 * (SBR_NOISE_FLOOR_OFFSET - c0->Q[l][k]));
            float b = sbr_pow2_half(2 * (12 - c1->Q[l][k]));
            Q0[l][k] = 2.0f * q / (1.0f + b);
            Q1[l][k] = 2.0f * q / (1.0f + 1.0f / b);
        }
    }
}

#ifndef FAAD_DISABLE_USAC
/* USAC inter-TES: give the high band of one envelope, slots slot0 to slot1 of
 * the buffer, the temporal shape of the low band, keeping its energy. */
static void sbr_inter_tes(const SBRElement *el, const SBRScratch *sc, int slot0, int slot1, int mode)
{
    int stride = SBR_BUF(el);
    float shape[19 * 4] = {0}, high[19 * 4] = {0};
    int slots = slot1 - slot0, top = el->kx + el->M;
    float low_sum = 1e-6f, high_sum = 0.0f, shaped_sum = 1e-6f;
    for (int k = 0; k < top; k++) {
        float (*x)[2] = sbr_row(k < el->kx ? sc->x_low : sc->y, stride, k) + slot0;
        float *energy = k < el->kx ? shape : high;
        for (int n = 0; n < slots; n++) energy[n] += x[n][0] * x[n][0] + x[n][1] * x[n][1];
    }
    for (int n = 0; n < slots; n++) low_sum += shape[n];
    float gamma = (float)(1 << (mode - 1)); /* 1, 2, 4 */
    for (int n = 0; n < slots; n++) {
        float g = 1.0f + gamma * (sqrtf(shape[n] * (float)slots / low_sum) - 1.0f);
        shape[n] = g > 0.2f ? g : 0.2f;
        high_sum += high[n];
        shaped_sum += high[n] * shape[n] * shape[n];
    }
    float norm = sqrtf(high_sum / shaped_sum);
    for (int n = 0; n < slots; n++) shape[n] *= norm;
    for (int k = el->kx; k < top; k++) {
        float (*x)[2] = sbr_row(sc->y, stride, k) + slot0;
        for (int n = 0; n < slots; n++) {
            x[n][0] *= shape[n];
            x[n][1] *= shape[n];
        }
    }
}
#endif

#ifndef FAAD_DISABLE_USAC
/* Start the prediction of a frame. Returns the first time slot to adjust: a frame
 * leaves those behind its end to the next one, if that is predictive too. */
static int sbr_predict_begin(const SBRElement *el, const SBRChannel *ch, const SBRScratch *sc)
{
    int first = sc->predict->running ? 0 : ch->t_E[0];
    sbr_predict_levels(sc->predict, (const float (*)[2])sc->x_low + SBR_T_HFADJ, SBR_BUF(el), SBR_RATE(el),
                       el->kx, first, !sc->predict->running || ch->kx_prev != el->kx);
    return first;
}

/* What the envelope adjustment needs to know about time slot t. */
static void sbr_predict_slot(const SBRElement *el, const SBRChannel *ch, const SBRPredict *p, int t,
                             float Q[2][SBR_MAX_NQ], float *e_orig, float *q_map, uint8_t *s_index)
{
    bool before = t < ch->t_E[0]; /* the previous frame's noise and sines go on */
    int kx = el->kx, width;
    float e[SBR_PREDICT_HIGH];

    width = sbr_predict_energies(p, el->predictive, SBR_RATE(el), t, e);
    int last = el->predictive == 1 ? 7 : 5;
    for (int m = 0; m < el->M; m++) e_orig[m] = e[m / width < last ? m / width : last];
    for (int i = 0; i < el->n_q; i++) {
        float q = before && ch->kx_prev ? sbr_pow2_half(2 * (SBR_NOISE_FLOOR_OFFSET - ch->Q_prev[i]))
                                        : Q[ch->L_Q > 1 && t >= ch->t_Q[1]][i];
        for (int k = el->f_noise[i]; k < el->f_noise[i + 1]; k++) q_map[k - kx] = q;
    }
    for (int i = 0; i < el->n_high; i++) {
        int m = ((el->f_high[i] + el->f_high[i + 1]) >> 1) - kx;
        bool set = before ? p->sines_prev[m] : ch->add_harmonic[i];
        int start = before ? p->sine_start_prev - SBR_TIME_SLOTS : p->sine_start;
        if (set && (ch->s_index_prev[m] || t >= start)) s_index[m] = 1;
    }
}

static void sbr_predict_end(const SBRElement *el, const SBRChannel *ch, SBRPredict *p, bool used)
{
    p->running = used && el->predictive;
    if (!p->running) return;
    p->last_id = p->id[SBR_TIME_SLOTS - 1];
    p->sine_start_prev = p->sine_start;
    memset(p->sines_prev, 0, sizeof(p->sines_prev));
    for (int i = 0; i < el->n_high; i++)
        p->sines_prev[((el->f_high[i] + el->f_high[i + 1]) >> 1) - el->kx] = ch->add_harmonic[i];
}
#endif

/* Not a local: with a loop bound known not to change, GCC compiles the body
 * of sbr_hf_adjust() twice. */
#ifdef FAAD_DISABLE_USAC
#define SBR_ENVELOPES(el, ch, first) ((ch)->L_E)
#else
#define SBR_ENVELOPES(el, ch, first) (SBR_PREDICTIVE(el) ? SBR_TIME_SLOTS - (first) : (ch)->L_E)
#endif

static void sbr_hf_adjust(const SBRElement *el, SBRChannel *ch, SBRScratch *sc,
                          float E[SBR_MAX_ENV][SBR_MAX_BANDS], float Q[2][SBR_MAX_NQ])
{
    int stride = SBR_BUF(el);
    int kx = el->kx, M = el->M;
    float e_orig[SBR_MAX_BANDS], q_map[SBR_MAX_BANDS], e_curr[SBR_MAX_BANDS];
    float gain[SBR_MAX_BANDS], q_m[SBR_MAX_BANDS], s_m[SBR_MAX_BANDS];
    uint8_t s_index[SBR_MAX_BANDS], s_mapped[SBR_MAX_BANDS];
    /* Smoothing history is primed with the first envelope after a reset. */
    bool prime_hist = !ch->primed;
    ch->primed = true;
#ifndef FAAD_DISABLE_USAC
    int first = SBR_PREDICTIVE(el) ? sbr_predict_begin(el, ch, sc) : 0;
#endif

    for (int l = 0; l < SBR_ENVELOPES(el, ch, first); l++) {
        bool predictive = SBR_PREDICTIVE(el);
        bool hi = !predictive && ch->freq_res[l];
        const uint8_t *tab = hi ? el->f_high : el->f_low;
        int nb = hi ? el->n_high : el->n_low;
        int slot0, slot1;
        bool transient = (l == ch->l_A) || (l == 0 && ch->l_A_prev == (int)ch->L_E_prev && ch->L_E_prev > 0);

        /* mapping (§4.6.18.7.2) */
        memset(s_index, 0, (size_t)M);
        memset(s_mapped, 0, (size_t)M);
#ifndef FAAD_DISABLE_USAC
        if (predictive) {
            slot0 = SBR_RATE(el) * (first + l) + SBR_T_HFADJ;
            slot1 = slot0 + SBR_RATE(el);
            sbr_predict_slot(el, ch, sc->predict, first + l, Q, e_orig, q_map, s_index);
        } else
#endif
        {
            int q_env = (ch->L_Q > 1 && ch->t_E[l] >= ch->t_Q[1]) ? 1 : 0;
            slot0 = SBR_RATE(el) * ch->t_E[l] + SBR_T_HFADJ;
            slot1 = SBR_RATE(el) * ch->t_E[l + 1] + SBR_T_HFADJ;
            for (int i = 0; i < nb; i++)
                for (int k = tab[i]; k < tab[i + 1]; k++) e_orig[k - kx] = E[l][i];
            for (int i = 0; i < el->n_q; i++)
                for (int k = el->f_noise[i]; k < el->f_noise[i + 1]; k++) q_map[k - kx] = Q[q_env][i];
        }
        if (!predictive && ch->add_harmonic_flag) {
            for (int i = 0; i < el->n_high; i++) {
                if (!ch->add_harmonic[i]) continue;
                int mid = (el->f_high[i] + el->f_high[i + 1]) >> 1;
                if (l >= ch->l_A || ch->s_index_prev[mid - kx]) s_index[mid - kx] = 1;
            }
        }
        for (int i = 0; i < nb; i++) {
            int any = 0;
            for (int k = tab[i]; k < tab[i + 1]; k++) any |= s_index[k - kx];
            for (int k = tab[i]; k < tab[i + 1]; k++) s_mapped[k - kx] = (uint8_t)any;
        }

        /* E_curr estimation (§4.6.18.7.3) */
        float inv_slots = 1.0f / (float)(slot1 - slot0);
        if (el->interpol_freq) {
            for (int m = 0; m < M; m++) {
                float (*xh)[2] = sbr_row(sc->y, stride, kx + m);
                float acc = 0.0f;
                for (int n = slot0; n < slot1; n++) acc += xh[n][0] * xh[n][0] + xh[n][1] * xh[n][1];
                e_curr[m] = acc * inv_slots;
            }
        } else {
            for (int i = 0; i < nb; i++) {
                float acc = 0.0f;
                for (int k = tab[i]; k < tab[i + 1]; k++) {
                    float (*xh)[2] = sbr_row(sc->y, stride, k);
                    for (int n = slot0; n < slot1; n++) acc += xh[n][0] * xh[n][0] + xh[n][1] * xh[n][1];
                }
                acc *= inv_slots / (float)(tab[i + 1] - tab[i]);
                for (int k = tab[i]; k < tab[i + 1]; k++) e_curr[k - kx] = acc;
            }
        }

        /* gains (§4.6.18.7.5) */
        for (int m = 0; m < M; m++) {
            float eo = e_orig[m], q = q_map[m], ec = e_curr[m];
            q_m[m] = sqrtf(eo * q / (1.0f + q));
            s_m[m] = s_index[m] ? sqrtf(eo / (1.0f + q)) : 0.0f;
            if (!s_mapped[m])
                gain[m] = sqrtf(eo / ((ch->unit_energy + ec) * (1.0f + (transient ? 0.0f : q))));
            else
                gain[m] = sqrtf(eo * q / ((ch->unit_energy + ec) * (1.0f + q)));
        }

        /* limiter and boost per limiter band */
        for (int i = 0; i < el->n_lim; i++) {
            int m0 = el->f_lim[i] - kx, m1 = el->f_lim[i + 1] - kx;
            if (m0 < 0) m0 = 0;
            if (m1 > M) m1 = M;
            if (m1 <= m0) continue;
            float so = 1e-12f, sc_ = 1e-12f;
            for (int m = m0; m < m1; m++) { so += e_orig[m]; sc_ += e_curr[m]; }
            float g_max = sqrtf(so / sc_) * sbr_lim_gain[el->limiter_gains];
            if (g_max > 1e5f) g_max = 1e5f;
            for (int m = m0; m < m1; m++) {
                if (gain[m] > g_max) {
                    q_m[m] *= g_max / gain[m];
                    gain[m] = g_max;
                }
            }
            float den = 1e-12f;
            for (int m = m0; m < m1; m++) {
                den += e_curr[m] * gain[m] * gain[m] + s_m[m] * s_m[m];
                if (!transient && s_m[m] == 0.0f) den += q_m[m] * q_m[m];
            }
            float boost = sqrtf(so / den);
            if (boost > 1.584893192f) boost = 1.584893192f;
            for (int m = m0; m < m1; m++) {
                gain[m] *= boost;
                q_m[m] *= boost;
                s_m[m] *= boost;
            }
        }

        /* smoothing over this slot and the four before it (§4.6.18.7.6) */
        if (prime_hist) memset(ch->hist_slot, ch->hist_pos, sizeof(ch->hist_slot));
        prime_hist = false;
        memcpy(ch->g_hist[ch->hist_pos], gain, sizeof(float) * (size_t)M);
        memcpy(ch->q_hist[ch->hist_pos], q_m, sizeof(float) * (size_t)M);
        int nslots = slot1 - slot0;
        int settle = el->smoothing_mode == 0 && !transient ? 4 : 0;

        /* Y = G X + Q noise, plus the sinusoids. The noise index runs on by
         * one per slot and by M across the bands of a slot, and a band with
         * a sinusoid takes no noise: its Q is zero so one uniform pass
         * covers every band, then the few sinusoid bands get their tone. */
        int noise0 = (ch->index_noise + 1) & 511;
        for (int n = 0, end; n < nslots; n = end) {
            const float *g_slot = gain, *q_slot = q_m;
            float g_smooth[SBR_MAX_BANDS], q_smooth[SBR_MAX_BANDS];
            end = nslots;
            if (n < settle) {
                float w[3] = { 0.0f, 0.0f, 0.0f };
                for (int b = 0; b < 5; b++)
                    w[b > n ? ch->hist_slot[b - n - 1] : ch->hist_pos] += sbr_h_smooth[b];
                for (int m = 0; m < M; m++) {
                    g_smooth[m] = w[0] * ch->g_hist[0][m] + w[1] * ch->g_hist[1][m] + w[2] * ch->g_hist[2][m];
                    q_smooth[m] = w[0] * ch->q_hist[0][m] + w[1] * ch->q_hist[1][m] + w[2] * ch->q_hist[2][m];
                }
                g_slot = g_smooth;
                q_slot = q_smooth;
                end = n + 1;
            }
            for (int m = 0; m < M; m++) {
                float (*yb)[2] = sbr_row(sc->y, stride, kx + m) + slot0;
                float g = g_slot[m], q = q_slot[m];
                if (transient || s_m[m] != 0.0f) q = 0.0f;
                int idx = (noise0 + m + n * M) & 511;
                for (int i = n; i < end; i++) {
                    yb[i][0] = yb[i][0] * g + q * sbr_noise_table[idx][0];
                    yb[i][1] = yb[i][1] * g + q * sbr_noise_table[idx][1];
                    idx = (idx + M) & 511;
                }
            }
        }
#ifndef FAAD_DISABLE_USAC
        int tes_mode = ch->tes_modes >> (2 * l) & 3;
        if (SBR_MODE(el) != SBR_HE_AAC && tes_mode) sbr_inter_tes(el, sc, slot0, slot1, tes_mode);
#endif

        int phase0 = ch->index_sine;
        for (int m = 0; m < M; m++) {
            if (s_m[m] == 0.0f) continue;
            /* exp(j pi/2 idx), the imaginary part alternating in sign
             * from band to band */
            static const float ph_c[4] = { 1.0f, 0.0f, -1.0f, 0.0f };
            static const float ph_s[4] = { 0.0f, 1.0f, 0.0f, -1.0f };
            float (*yb)[2] = sbr_row(sc->y, stride, kx + m) + slot0;
            float sr = s_m[m], si = ((kx + m) & 1) ? -s_m[m] : s_m[m];
            for (int n = 0; n < nslots; n++) {
                int ph = (phase0 + n) & 3;
                yb[n][0] += sr * ph_c[ph];
                yb[n][1] += si * ph_s[ph];
            }
        }
        for (int b = 3; b >= 0; b--)
            ch->hist_slot[b] = b < nslots ? ch->hist_pos : ch->hist_slot[b - nslots];
        ch->hist_pos = (uint8_t)((ch->hist_pos + 1) % 3);
        ch->index_noise = (uint16_t)((ch->index_noise + nslots * M) & 511);
        ch->index_sine = (uint8_t)((ch->index_sine + nslots) & 3);
        if (l == SBR_ENVELOPES(el, ch, first) - 1) memcpy(ch->s_index_prev, s_index, (size_t)M);
    }
    if (sc->downsampled) memset(sc->y + 32, 0, sizeof(sc->y[0]) * (SBR_MAX_BANDS - 32));
}

/* Fill the scratch X_low buffer (previous tail + new slots) from one channel's
 * core PCM through the analysis bank, or from subbands float[slots][bands][2]. */
static void sbr_analyze(const SBRElement *el, SBRChannel *ch, SBRScratch *sc, const float *in, bool subbands, int sbr_slots)
{
    int rows = SBR_LOW_BANDS(el), hfgen = SBR_HFGEN(el), stride = SBR_BUF(el);
    int na = SBR_MODE(el) == SBR_USAC_8_3 ? 24 : rows;
    for (int k = 0; k < rows; k++)
        sbr_copy(sbr_row(sc->x_low, stride, k), (const float (*)[2])ch->x_low_tail + k * hfgen, hfgen, SBR_T_HFGEN);
    float slot[2][32][2];
    for (int t = 0; t < sbr_slots; t += 2) {
        const float (*src0)[2] = (const float (*)[2])slot[0], (*src1)[2] = (const float (*)[2])slot[1];
        if (subbands) {
            src0 = (const float (*)[2])in + t * na;
            src1 = src0 + na;
        } else {
            qmf_analysis_pair(ch, in + t * na, slot[0], slot[1], na);
        }
        float (*x)[2] = (float (*)[2])sc->x_low + hfgen + t;
        /* every bank has a multiple of eight bands; a fixed inner count unrolls */
        for (int k = 0; k < na; k++, x += stride) {
            sbr_copy_sample(x[0], src0[k]);
            sbr_copy_sample(x[1], src1[k]);
        }
    }
    /* 8:3 may cross over above the core's own bands */
    for (int k = na; k < rows; k++)
        memset(sbr_row(sc->x_low, stride, k), 0, sizeof(float[2]) * (size_t)stride);
    for (int k = 0; k < rows; k++)
        sbr_copy((float (*)[2])ch->x_low_tail + k * hfgen, (const float (*)[2])sbr_row(sc->x_low, stride, k) + sbr_slots, hfgen, SBR_T_HFGEN);
}

/* One slot of bands k0 to k1, gathered from a buffer of rows */
static inline void sbr_gather_rows(float (*slot)[2], const float (*x)[2], int stride, int k0, int k1)
{
    x += k0 * stride;
    for (int k = k0; k < k1; k++, x += stride) sbr_copy_sample(slot[k], x[0]);
}

/* The usual stride as a constant: this runs three times per slot. */
static inline void sbr_gather(float (*slot)[2], const float (*x)[2], int stride, int k0, int k1)
{
    if (SBR_WIDE && stride == SBR_BUF_SLOTS) sbr_gather_rows(slot, x, SBR_BUF_SLOTS, k0, k1);
    else sbr_gather_rows(slot, x, stride, k0, k1);
}

/* Assemble X from the low band and the adjusted HF, retaining slots for PS
 * look-ahead or synthesizing each immediately into PCM,
 * honoring the previous frame's band split where its last envelope reaches
 * into this frame (§4.6.18.7.6 / 4.6.18.8.1). */
static inline void sbr_assemble_slot(const SBRElement *el, SBRChannel *ch, SBRScratch *sc, bool have_hf, int i, int i_temp, float (*slot)[2], float (*low_head)[SBR_T_HFGEN][2], int sbr_slots)
{
    int n = i + SBR_T_HFADJ;
    int rows = SBR_LOW_BANDS(el), hfgen = SBR_HFGEN(el), stride = SBR_BUF(el);
    int kx = have_hf ? ((i < i_temp) ? ch->kx_prev : el->kx) : rows;
    int kend = have_hf ? ((i < i_temp) ? ch->kx_prev + ch->M_prev : el->kx + el->M) : rows;
    if (i >= sbr_slots) kend = kx; /* look-ahead slots: low band only */
    int low_end = kx < rows ? kx : rows;
    int shared_end = have_hf && n < hfgen && el->kx < low_end
        ? el->kx : low_end;
    sbr_gather(slot, (const float (*)[2])sc->x_low + n, stride, 0, shared_end);
    sbr_gather(slot, (const float (*)[2])low_head + n, hfgen, shared_end, low_end);
    int high_start = kx;
    if (have_hf && high_start < el->kx) {
        int tail_end = el->kx < kend ? el->kx : kend;
        for (; high_start < tail_end; high_start++) {
            float (*tail)[2] = sbr_tail_row(el, ch, sc, high_start);
            slot[high_start][0] = n < hfgen ? tail[n - SBR_T_HFADJ][0] : 0.0f;
            slot[high_start][1] = n < hfgen ? tail[n - SBR_T_HFADJ][1] : 0.0f;
        }
    }
    sbr_gather(slot, (const float (*)[2])sc->y + n, stride, high_start, kend);
    for (int k = kend; k < 64; k++) slot[k][0] = slot[k][1] = 0.0f;
}

#if !defined(FAAD_DISABLE_PS) || !defined(FAAD_DISABLE_USAC)
/* The lowest five bands of one slot, the only ones a hybrid bank splits */
static void sbr_assemble_hybrid_input(const SBRElement *el, SBRChannel *ch, SBRScratch *sc, bool have_hf, int i, float (*slot)[2], float (*low_head)[SBR_T_HFGEN][2], int sbr_slots)
{
    int n = i + SBR_T_HFADJ;
    bool previous = have_hf && i < (int)ch->t_E_end_prev - sbr_slots;
    int hfgen = SBR_HFGEN(el), stride = SBR_BUF(el);
    int kx = have_hf ? (previous ? ch->kx_prev : el->kx) : 32;
    int kend = have_hf ? (previous ? ch->kx_prev + ch->M_prev : el->kx + el->M) : 32;
    if (i >= sbr_slots) kend = kx;
    for (int k = 0; k < 5; k++) {
        const float *input = NULL;
        if (k < kx && k < 32)
            input = have_hf && k >= el->kx && n < hfgen
                ? ((float (*)[2])low_head)[k * hfgen + n] : sbr_row(sc->x_low, stride, k)[n];
        else if (k >= kx && k < kend) {
            if (have_hf && k < el->kx) {
                if (n < hfgen) input = sbr_tail_row(el, ch, sc, k)[n - SBR_T_HFADJ];
            } else input = sbr_row(sc->y, stride, k)[n];
        }
        slot[k][0] = input ? input[0] : 0.0f;
        slot[k][1] = input ? input[1] : 0.0f;
    }
}

#endif

static void sbr_assemble(const SBRElement *el, SBRChannel *ch, SBRScratch *sc, bool have_hf, int nslots, float *pcm, float (*output_slot)[2], float (*low_head)[SBR_T_HFGEN][2], int sbr_slots)
{
    int i_temp = have_hf ? (int)ch->t_E_end_prev - sbr_slots : 0;
    if (i_temp < 0) i_temp = 0;
    for (int i = 0; i < nslots; i++) {
        float (*slot)[2] = pcm ? output_slot : output_slot + i * 64;
        sbr_assemble_slot(el, ch, sc, have_hf, i, i_temp, slot, low_head, sbr_slots);
        if (pcm) qmf_synthesis_slot(ch, slot, pcm + i * 64);
    }
}

/* Without PS there is one caller, and inlining lets the hot path be optimized in context. */
#ifdef FAAD_DISABLE_PS
#define SBR_CHANNEL_FN static inline
#else
#define SBR_CHANNEL_FN static
#endif
SBR_CHANNEL_FN void sbr_prepare_channel(const SBRElement *el, SBRChannel *ch, SBRScratch *sc, const float *in, bool subbands,
                                        float E[SBR_MAX_ENV][SBR_MAX_BANDS], float Q[2][SBR_MAX_NQ], bool have_hf, float (*low_head)[SBR_T_HFGEN][2], int sbr_slots)
{
    sbr_analyze(el, ch, sc, in, subbands, sbr_slots);

    int rows = SBR_LOW_BANDS(el), hfgen = SBR_HFGEN(el), stride = SBR_BUF(el);
    int tail = hfgen - SBR_T_HFADJ;
    int kx = have_hf ? el->kx : rows;
    /* A previous envelope may still use a higher crossover in the leading
     * slots. Save those low bands before HF replaces them in shared storage. */
    if (have_hf && ch->t_E_end_prev > sbr_slots)
        for (int k = kx; k < ch->kx_prev && k < rows; k++)
            memcpy((float (*)[2])low_head + k * hfgen, sbr_row(sc->x_low, stride, k), sizeof(float[2]) * (size_t)hfgen);
    /* The parser cannot reach the 4:1 extension of the tail to reset it. */
    bool have_tail = SBR_RATE(el) == 2 || ch->t_E_end_prev > sbr_slots;
    memset(sbr_row(sc->y, stride, kx), 0, sizeof(float[2]) * (size_t)(stride * (SBR_MAX_BANDS - kx)));
    /* Synthesis starts at HFADJ; the preceding HF slots are never read. */
    for (int k = kx; have_tail && k < SBR_MAX_BANDS; k++)
        sbr_copy(sbr_row(sc->y, stride, k) + SBR_T_HFADJ, (const float (*)[2])sbr_tail_row(el, ch, sc, k), tail, SBR_HF_TAIL_SLOTS);

    if (have_hf) {
        sbr_chirp(el, ch);
#ifndef FAAD_DISABLE_USAC
        if (sc->transposer && ch->harmonic) sbr_hf_transpose(el, ch, sc, sc->transposer, ch->pitch);
        else
#endif
        sbr_hf_generate(el, ch, sc);
        sbr_hf_adjust(el, ch, sc, E, Q);
    }
}

SBR_CHANNEL_FN void sbr_finish_channel(const SBRElement *el, SBRChannel *ch, SBRScratch *sc, bool have_hf, int sbr_slots)
{
    int tail = SBR_HFGEN(el) - SBR_T_HFADJ, stride = SBR_BUF(el);
    int kx = have_hf ? el->kx : SBR_LOW_BANDS(el);
    /* kx is within the bands whose tails are adjacent at every ratio */
    memset(ch->y_tail, 0, sizeof(float[2]) * (size_t)(kx * tail));
    for (int k = kx; k < SBR_MAX_BANDS; k++)
        sbr_copy(sbr_tail_row(el, ch, sc, k), (const float (*)[2])sbr_row(sc->y, stride, k) + sbr_slots + SBR_T_HFADJ, tail, SBR_HF_TAIL_SLOTS);

#ifndef FAAD_DISABLE_USAC
    if (sc->predict) sbr_predict_end(el, ch, sc->predict, have_hf);
#endif
    if (have_hf) {
        /* remember what the next frame's leading slots and deltas refer to */
        int last = ch->L_E - 1;
        memcpy(ch->E_prev, ch->E[last], sizeof(ch->E_prev));
        ch->freq_res_prev = ch->freq_res[last];
        memcpy(ch->Q_prev, ch->Q[ch->L_Q - 1], sizeof(ch->Q_prev));
        ch->l_A_prev = ch->l_A;
        ch->L_E_prev = ch->L_E;
        ch->t_E_end_prev = (uint8_t)(SBR_RATE(el) * ch->t_E[ch->L_E]);
        ch->kx_prev = el->kx;
        ch->M_prev = el->M;
    } else if (SBR_MODE(el) != SBR_HE_AAC) {
        ch->t_E_end_prev = 0; /* nothing reaches into the next frame */
    }
}

static void sbr_process_channel(const SBRElement *el, SBRChannel *ch, SBRScratch *sc, const float *in, bool subbands,
                                float E[SBR_MAX_ENV][SBR_MAX_BANDS], float Q[2][SBR_MAX_NQ], bool have_hf, int nslots, float *out_pcm, float (*output_slot)[2], float (*low_head)[SBR_T_HFGEN][2], int sbr_slots)
{
    sbr_prepare_channel(el, ch, sc, in, subbands, E, Q, have_hf, low_head, sbr_slots);
    sbr_assemble(el, ch, sc, have_hf, nslots, out_pcm, output_slot, low_head, sbr_slots);
    sbr_finish_channel(el, ch, sc, have_hf, sbr_slots);
}

#if FAAD_FOLDS
void sbr_apply_channel(struct faad_decoder *dec, uint32_t ch, uint32_t nch, uint32_t i, bool mute, float *pcm)
{
    SBRElement *el = &dec->sbr_el[ch];
    SBRChannel *c = &dec->sbr[ch], *last = c + nch - 1;
    float E[2][SBR_MAX_ENV][SBR_MAX_BANDS], Q[2][2][SBR_MAX_NQ];
    float (*spec)[2] = (float (*)[2])dec->spec[0]; /* shared as in sbr_apply() */
    bool have_hf = !mute && el->header_present && el->nch == nch && c->el_ch == ch && last->el_ch == ch
        && c->have_frame && last->have_frame;
    if (have_hf) sbr_dequant(el, c, nch == 2 ? last : NULL, E[0], Q[0], E[1], Q[1]);
    c[i].unit_energy = 1.0f;
    int slots = FRAME_IS_960(dec) ? 30 : 32;
    sbr_process_channel(el, &c[i], &dec->sbr_scratch, pcm, false, E[i], Q[i], have_hf, slots, pcm, spec,
                        (float (*)[SBR_T_HFGEN][2])(spec + 64), slots);
}
#endif
#ifndef FAAD_DISABLE_USAC
/* USAC entry points, described in faad_internal.h */

static faad_status sbr_usac_read(SBRElement *el, SBRChannel *ch, BitReader *bs,
                                 const SBRUsacConfig *cfg, int nch, bool indep)
{
    bool reset = false;
    if (indep || bits_get(bs, 1)) { /* info present */
        SBRElement h = *el;
        bool header = indep || bits_get(bs, 1);
        h.amp_res    = bits_get(bs, 1);
        h.xover_band = (uint8_t)bits_get(bs, 4);
        h.preflatten = bits_get(bs, 1);
        if (cfg->predictive) {
            h.predictive = (uint8_t)bits_get(bs, 2);
            if (h.predictive == 3) return FAAD_ERR_DECODE_FAILED;
            if (nch == 2) h.predictive = 0; /* no effect on a pair */
            if (h.predictive && !cfg->predict) return FAAD_ERR_UNSUPPORTED;
        }
        if (header) {
#ifdef FAAD_STATS
            g_faadStats.unit.headers++;
#endif
            if (bits_get(bs, 1)) { /* use defaults */
                h.start_freq = cfg->start_freq;
                h.stop_freq = cfg->stop_freq;
                h.freq_scale = cfg->freq_scale;
                h.alter_scale = cfg->alter_scale;
                h.noise_bands = cfg->noise_bands;
                h.limiter_bands = cfg->limiter_bands;
                h.limiter_gains = cfg->limiter_gains;
                h.interpol_freq = cfg->interpol_freq;
                h.smoothing_mode = cfg->smoothing_mode;
            } else {
                h.start_freq = (uint8_t)bits_get(bs, 4);
                h.stop_freq  = (uint8_t)bits_get(bs, 4);
                sbr_read_extras(bs, &h);
            }
        }
        if (header || el->header_present) {
            bool limiter = h.limiter_bands != el->limiter_bands;
            if (!sbr_set_header(el, &h, cfg->sample_rate, &reset)) return FAAD_ERR_DECODE_FAILED;
            /* the limiter bands alone change without a reset */
            if (limiter && !reset && !sbr_build_limiter(el)) return FAAD_ERR_DECODE_FAILED;
        }
    }
    if (!el->header_present) {
        for (int c = 0; c < nch; c++) ch[c].have_frame = false;
        return bs->overread ? FAAD_ERR_DECODE_FAILED : FAAD_OK;
    }

    /* Unlike in HE-AAC, time deltas go on from the last values across new tables,
     * even from those of bands that only the new ones have. */
    bool fresh = false;
    sbr_restart_channels(el, ch, nch, 0, &fresh);
    reset |= fresh;
    if (!sbr_read_channels(bs, el, ch, nch, 16, cfg, indep) || bs->overread) return FAAD_ERR_DECODE_FAILED;
    for (int c = 0; c < nch; c++) {
        /* The low band, the chirp factors and what the last envelope left are
         * continuous across a reset. */
        bool restart = reset || ch[c].el_ch != 0;
        if (restart) {
            /* so are an attack at the end of the last frame and the phase of sines */
            const int8_t l_A = ch[c].l_A_prev;
            const uint8_t L_E = ch[c].L_E_prev, sine = ch[c].index_sine;
            sbr_reset_synthesis(&ch[c]);
            if (ch[c].el_ch == 0) {
                ch[c].l_A_prev = l_A;
                ch[c].L_E_prev = L_E;
                ch[c].index_sine = sine;
            }
        }
        if (restart && cfg->transposer) cfg->transposer[c].m = 0;
        /* The end of a predictive frame waits for the next one to be adjusted. */
        if (cfg->predict && cfg->predict->running && (restart || !el->predictive)) {
            sbr_drop_tail(&ch[c]);
            memset(cfg->predict->sines_prev, 0, sizeof(cfg->predict->sines_prev));
        }
        if (ch[c].el_ch != 0) sbr_drop_tail(&ch[c]);
        ch[c].have_frame = true;
        ch[c].el_ch = 0;
    }
    return FAAD_OK;
}

faad_status sbr_usac_parse(SBRElement *el, SBRChannel *ch, BitReader *bs,
                           const SBRUsacConfig *cfg, int nch, bool indep)
{
    if (el->mode != cfg->mode) {
        /* buffers are laid out by ratio */
        memset(el, 0, sizeof(*el));
        memset(ch, 0, sizeof(*ch) * (size_t)nch);
        el->mode = cfg->mode;
    }
    SBRSaved saved;
    sbr_save(&saved, el, ch, nch);
    faad_status st = sbr_usac_read(el, ch, bs, cfg, nch, indep);
    if (st != FAAD_OK) {
        sbr_restore(&saved, el, ch, nch);
        for (int c = 0; c < nch; c++) ch[c].have_frame = false;
    }
    return st;
}

static SBRScratch sbr_usac_scratch(const SBRUsac *u, int c)
{
    SBRScratch sc = { 0 };
    sc.x_low = sc.y = (float (*)[SBR_BUF_SLOTS][2])u->work;
    sc.tail = u->tail ? u->tail + c * SBR_USAC_TAIL(u->el->mode) : NULL;
    sc.predict = u->predict;
    sc.transposer = u->transposer ? &u->transposer[c] : NULL;
    return sc;
}

static bool sbr_usac_have_hf(const SBRUsac *u, int c)
{
    return u->el->header_present && c < u->el->nch && u->ch[c].have_frame;
}

void sbr_usac_begin(const SBRUsac *u, int c, const float *in, bool subbands)
{
    SBRScratch sc = sbr_usac_scratch(u, c);
    float E[2][SBR_MAX_ENV][SBR_MAX_BANDS], Q[2][2][SBR_MAX_NQ];
    bool have_hf = sbr_usac_have_hf(u, c);
    u->ch[c].unit_energy = 1.0f;
    if (have_hf) sbr_dequant(u->el, u->ch, u->el->nch == 2 ? u->ch + 1 : NULL, E[0], Q[0], E[1], Q[1]);
    if (u->transposer) {
        in = sbr_transposer_advance(u, c, in, subbands, have_hf);
        subbands = true;
        if (have_hf && u->el->stretched != u->ch[c].harmonic) {
            u->el->stretched = u->ch[c].harmonic;
            sbr_build_limiter(u->el);
        }
    }
    sbr_prepare_channel(u->el, &u->ch[c], &sc, in, subbands, E[c], Q[c], have_hf,
                        (float (*)[SBR_T_HFGEN][2])u->low_head, SBR_USAC_SLOTS(u->el->mode));
}

void sbr_usac_low(const SBRUsac *u, int c, int n, float X[5][2])
{
    SBRScratch sc = sbr_usac_scratch(u, c);
    sbr_assemble_hybrid_input(u->el, &u->ch[c], &sc, sbr_usac_have_hf(u, c), n, X,
                              (float (*)[SBR_T_HFGEN][2])u->low_head, SBR_USAC_SLOTS(u->el->mode));
}

void sbr_usac_slot(const SBRUsac *u, int c, int n, float X[64][2])
{
    SBRScratch sc = sbr_usac_scratch(u, c);
    int slots = SBR_USAC_SLOTS(u->el->mode);
    sbr_assemble_slot(u->el, &u->ch[c], &sc, sbr_usac_have_hf(u, c), n, u->ch[c].t_E_end_prev - slots, X,
                      (float (*)[SBR_T_HFGEN][2])u->low_head, slots);
}

void sbr_usac_end(const SBRUsac *u, int c)
{
    SBRScratch sc = sbr_usac_scratch(u, c);
    sbr_finish_channel(u->el, &u->ch[c], &sc, sbr_usac_have_hf(u, c), SBR_USAC_SLOTS(u->el->mode));
}

void sbr_usac_synth(SBRChannel *ch, float X[64][2], float out[64])
{
    qmf_synthesis_slot(ch, X, out);
}

void sbr_usac_apply(const SBRUsac *u, int nch, float *const pcm[2], bool subbands)
{
    for (int c = 0; c < nch; c++) {
        sbr_usac_begin(u, c, pcm[c], subbands);
        for (int n = 0; n < SBR_USAC_SLOTS(u->el->mode); n++) {
            float X[64][2];
            sbr_usac_slot(u, c, n, X);
            qmf_synthesis_slot(&u->ch[c], X, pcm[c] + 64 * n);
        }
        sbr_usac_end(u, c);
    }
}

void sbr_usac_analyze(const SBRUsac *u, int c, const float *core, int n, float X[32][2], float ahead[3][2])
{
    /* A ring of slots whose length divides the frame needs no position. A
     * residual channel has no SBR, which leaves its low-band history free. */
    int na = SBR_USAC_BANDS(u->el->mode);
    int delay = u->delay ? SBR_USAC_LOOKAHEAD : SBR_HFGEN(u->el) - SBR_T_HFADJ;
    int wrap = delay > SBR_USAC_LOOKAHEAD ? 15 : 7;
    float (*ring)[2] = u->delay ? u->delay + c * SBR_USAC_DELAY(u->el->mode) : (float (*)[2])u->ch[c].x_low_tail;
    if (!(n & 1)) {
        float slot[2][32][2];
        qmf_analysis_pair(&u->ch[c], core + n * na, slot[0], slot[1], na);
        for (int s = 0; s < 2; s++)
            memcpy(ring + ((n + s) & wrap) * na, slot[s], sizeof(float[2]) * (size_t)na);
    }
    memcpy(X, ring + ((n - delay) & wrap) * na, sizeof(float[2]) * (size_t)na);
    memcpy(ahead, ring + ((n - delay + SBR_USAC_LOOKAHEAD) & wrap) * na, sizeof(float[3][2]));
}
#endif /* FAAD_DISABLE_USAC */

#else /* FAAD_DISABLE_SBR */

faad_status sbr_decode_extension(struct faad_decoder *dec, BitReader *bs, uint32_t ch0, uint32_t syntax_id, bool crc)
{
    (void)dec; (void)bs; (void)ch0; (void)syntax_id; (void)crc;
    return FAAD_OK;
}
#endif /* FAAD_DISABLE_SBR */

#if defined(FAAD_STATS) && !defined(FAAD_DISABLE_SBR)
/* One 'F' record for one SBR channel of one frame: dequantized envelope/
 * noise levels are captured here (post sbr_dequant, pre sbr_hf_adjust), so
 * they are E_orig/Q before any decoder-side limiter or smoothing gain. */
static void sbr_dump_frame(FILE *df, unsigned int frame_idx, uint32_t ch, const SBRElement *el,
                           const SBRChannel *sch, float E[SBR_MAX_ENV][SBR_MAX_BANDS],
                           float Q[2][SBR_MAX_NQ])
{
    char freq_res_s[2 * SBR_MAX_ENV + 1] = {0};
    for (int l = 0; l < sch->L_E; l++) {
        char b[3];
        snprintf(b, sizeof(b), "%s%d", l ? "," : "", sch->freq_res[l]);
        strncat(freq_res_s, b, sizeof(freq_res_s) - strlen(freq_res_s) - 1);
    }
    char invf_s[4 * SBR_MAX_NQ + 1] = {0};
    for (int k = 0; k < el->n_q; k++) {
        char b[5];
        snprintf(b, sizeof(b), "%s%d", k ? "," : "", sch->invf_mode[k]);
        strncat(invf_s, b, sizeof(invf_s) - strlen(invf_s) - 1);
    }
    int nharm = 0;
    if (sch->add_harmonic_flag)
        for (int i = 0; i < el->n_high; i++) if (sch->add_harmonic[i]) nharm++;

    double e_sum = 0.0; int e_n = 0;
    for (int l = 0; l < sch->L_E; l++) {
        int nb = sch->freq_res[l] ? el->n_high : el->n_low;
        for (int k = 0; k < nb; k++) {
            float e = E[l][k];
            e_sum += 10.0 * log10((double)(e > 1e-9f ? e : 1e-9f));
            e_n++;
        }
    }
    double q_sum = 0.0; int q_n = 0;
    for (int l = 0; l < sch->L_Q; l++) {
        for (int k = 0; k < el->n_q; k++) {
            float q = Q[l][k];
            q_sum += 10.0 * log10((double)(q > 1e-9f ? q : 1e-9f));
            q_n++;
        }
    }
    fprintf(df, "F %u %u %u %u %u %s %d %s %d %d %d %d %.2f %.2f\n",
            frame_idx, ch, sch->frame_class, sch->L_E, sch->L_Q, freq_res_s, (int)sch->amp_res,
            invf_s, (int)sch->add_harmonic_flag, nharm, (int)el->coupling, -1,
            e_n > 0 ? e_sum / e_n : 0.0, q_n > 0 ? q_sum / q_n : 0.0);
    fprintf(df, "G %u %u %u %u %u", frame_idx, ch, sch->frame_class, sch->L_E, sch->bs_pointer);
    for (int l = 0; l <= sch->L_E; l++) fprintf(df, " %u", sch->t_E[l]);
    fprintf(df, "\n");
}
#endif

/* In place: channel c's core frame is read from, and its SBR output
 * written to, pcm + c * SBR_OUT_LEN (the PS path writes channel 1 there too). */
#define SBR_OUT_LEN 2048
void sbr_apply(struct faad_decoder *dec, uint32_t num_ch, float *pcm)
{
    float *pcm_in = pcm, *pcm_out = pcm;
#ifndef FAAD_DISABLE_SBR
    SBRScratch *sc = &dec->sbr_scratch;
    /* Channel runs stay 2048 apart whatever the core frame length. */
    uint32_t sbr_out_len = SBR_OUT_LEN;
    int sbr_slots = FRAME_IS_960(dec) ? 30 : 32;

    /* The first 128 spectrum floats hold streaming output; the remaining
     * storage preserves leading low bands across a crossover change. */
    float (*low_head)[SBR_T_HFGEN][2] =
        (float (*)[SBR_T_HFGEN][2])(dec->spec[0] + 128);
    float E0[SBR_MAX_ENV][SBR_MAX_BANDS], E1[SBR_MAX_ENV][SBR_MAX_BANDS];
    float Q0[2][SBR_MAX_NQ], Q1[2][SBR_MAX_NQ];
    /* The omitted LFE element needs no SBR output or per-channel history. */
    uint32_t lfe_channel = faad_downmix_lfe_channel(dec, num_ch);
    for (uint32_t ch = 0; ch < num_ch; ) {
        if (ch == lfe_channel) {
            ch++;
            continue;
        }
        SBRElement *el = &dec->sbr_el[ch];
        /* After a change of element layout, a channel can still hold another
         * element's payload: pair and enhance only the channels this element
         * filled, so a coupled pair always shares one grid. A coupled
         * element whose partner now belongs to another element has no
         * payload of its own to apply. Only a fill moves a channel to another
         * element, so also require this frame's element at ch to have the size
         * it was filled for. */
        bool own = dec->sbr[ch].el_ch == ch && dec->elem_nch[ch] == el->nch;
        bool partner = el->nch == 2 && ch + 1 < num_ch;
        bool pair = el->header_present && partner && own && dec->sbr[ch + 1].el_ch == ch;
        int nch = pair ? 2 : 1;
        bool have_hf = el->header_present && own && dec->sbr[ch].have_frame &&
                       (pair ? dec->sbr[ch + 1].have_frame : !partner);

        dec->sbr[ch].unit_energy = 1.0f;
        if (pair) dec->sbr[ch + 1].unit_energy = 1.0f;
        if (have_hf) sbr_dequant(el, &dec->sbr[ch], pair ? &dec->sbr[ch + 1] : NULL, E0, Q0, E1, Q1);
#ifndef FAAD_DISABLE_DRC
        if (have_hf && dec->drc.applied) {
            float (*energy[2])[SBR_MAX_BANDS] = { E0, E1 };
            for (int c = 0; c < nch; c++) {
                float gain = dec->drc.sbr_gain[ch + c];
                if (gain == 1.0f) continue;
                SBRChannel *channel = &dec->sbr[ch + c];
                channel->unit_energy = gain;
                for (int l = 0; l < channel->L_E; l++) {
                    int nb = channel->freq_res[l] ? el->n_high : el->n_low;
                    for (int k = 0; k < nb; k++) energy[c][l][k] *= gain;
                }
            }
        }
#endif

#ifdef FAAD_STATS
        if (have_hf) {
            FILE *df = faad_dump_file();
            if (df) {
                sbr_dump_frame(df, g_faadStats.totalFrames, ch, el, &dec->sbr[ch], E0, Q0);
                if (pair) sbr_dump_frame(df, g_faadStats.totalFrames, ch + 1, el, &dec->sbr[ch + 1], E1, Q1);
            }
        }
#endif

#ifndef FAAD_DISABLE_PS
        if (dec->ps_seen && num_ch == 1 && DOWNMIX_MODE(dec) != FAAD_DOWNMIX_MONO) {
            SBRChannel *sch = &dec->sbr[0];
            sbr_prepare_channel(el, sch, sc, pcm_in, false, E0, Q0, have_hf, low_head, sbr_slots);
            dec->num_channels = 2;
            float (*slot)[2] = (float (*)[2])dec->spec[0];
            float L[64][2], R[64][2];
            bool ps_active = dec->ps->start;
            if (ps_active) ps_frame_begin(dec, have_hf ? el->kx + el->M : 32);
            if (ps_active) {
                if (!have_hf || (el->kx >= 5 &&
                    (sch->t_E_end_prev <= sbr_slots || sch->kx_prev >= 5))) {
                    /* These bands stay below both crossovers, so their entire
                     * look-ahead lines can be copied without slot assembly. */
                    for (int k = 0; k < 5; k++)
                        memcpy(dec->ps->in_buf[k] + 6, sc->x_low[k] + SBR_T_HFADJ,
                               sizeof(float[PS_IN_SLOTS][2]));
                } else {
                    for (int i = 0; i < PS_IN_SLOTS; i++) {
                        sbr_assemble_hybrid_input(el, sch, sc, have_hf, i, slot, low_head, sbr_slots);
                        ps_frame_input(dec, i, slot);
                    }
                }
            }
            int i_temp = have_hf ? (int)sch->t_E_end_prev - sbr_slots : 0;
            if (i_temp < 0) i_temp = 0;
            for (int i = 0; i < sbr_slots; i++) {
                sbr_assemble_slot(el, sch, sc, have_hf, i, i_temp, slot, low_head, sbr_slots);
                if (ps_active) {
                    ps_slot(dec, i, slot, L, R);
                    qmf_synthesis_slot(&dec->sbr[0], L, pcm_out + i * 64);
                    qmf_synthesis_slot(&dec->sbr[1], R, pcm_out + SBR_OUT_LEN + i * 64);
                } else {
                    qmf_synthesis_slot(sch, slot, pcm_out + i * 64);
                    qmf_synthesis_slot(&dec->sbr[1], slot, pcm_out + SBR_OUT_LEN + i * 64);
                }
            }
            sbr_finish_channel(el, sch, sc, have_hf, sbr_slots);
            return;
        }
#endif
        /* All core IMDCTs have finished; their spectra are dead until the next
         * packet. Concealment history lives in prev_spec, so one QMF output
         * slot can reuse the first spectrum without adding stack or heap RAM. */
        float (*output_slot)[2] = (float (*)[2])dec->spec[0];
        for (int c = 0; c < nch; c++) {
            SBRChannel *sch = &dec->sbr[ch + c];
            uint32_t channel = ch + (uint32_t)c;
            sbr_process_channel(el, sch, sc, pcm_in + channel * sbr_out_len, false, c ? E1 : E0, c ? Q1 : Q0, have_hf, sbr_slots, pcm_out + channel * sbr_out_len, output_slot, low_head, sbr_slots);
        }
        ch += (uint32_t)nch;
    }
#else
    (void)dec;
    (void)pcm_in; (void)pcm_out;
    uint32_t core_len = FRAME_IS_960(dec) ? 960 : 1024;
    uint32_t sbr_out_len = SBR_OUT_LEN;
    /* no SBR decoder: linear 2x upsampling, backwards so it can run in place */
    for (uint32_t ch = 0; ch < num_ch; ch++) {
        float *p = pcm + ch * sbr_out_len;
        for (int i = (int)core_len - 1; i >= 0; i--) {
            float sample = p[i], prev = i ? p[i - 1] : sample;
            p[i * 2 + 1] = sample;
            p[i * 2]     = 0.5f * (prev + sample);
        }
    }
#endif
}
