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

/* MPS 212 stereo reconstruction in the QMF domain. */

#include <stddef.h>
#include "usac_mps.h"

#ifndef FAAD_DISABLE_PS

typedef float Cplx[2];

#define NB USAC_MPS_BANDS
#define PI_F 3.14159265358979f

/* An energy of 1 at full scale, in the host's 16-bit units. */
#define FULL_SCALE (32768.0f * 32768.0f)
#define EPS (1e-9f * FULL_SCALE)

/* Far below audibility, yet its square is still a normal float: keeps the
 * recursions out of the denormal range during silence. */
#define TINY 1e-15f

/* Caps for energies, so that absurd input cannot turn gains into NaN. */
#define ENERGY_CAP 1e30f
#define SHAPE_CAP 1e18f

/* QMF bands 0..2 make 10 hybrid bands; hybrid band k above is QMF k - 7. */
#define LOW_HYB 10
#define HYB_OFFSET 7
#define HYBRIDS 71

/* A run is a range of hybrid bands sharing one parameter band. Runs 0..3 are
 * hybrid bands 0..3 with parameter bands 1 0 0 1, run i >= 4 is band i - 2. */
#define RUNS 30
static const uint8_t run_start[RUNS + 1] = {
    0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 21, 23, 25, 27, 30, 33, 37, 42, 48, 55, HYBRIDS
};

static inline int run_band(int i)
{
    return i >= 4 ? i - 2 : (i == 0 || i == 3);
}

/* First hybrid band of each decorrelator region, per type. */
static const uint8_t region_start[3][5] = {
    { 0, 8, 21, 30, HYBRIDS },
    { 0, 8, 56, HYBRIDS, HYBRIDS },
    { 0, 0, 21, HYBRIDS, HYBRIDS },
};
static const uint8_t region_delay[4] = { 11, 10, 5, 2 };
static const uint8_t region_order[4] = { 10, 8, 3, 2 };
static const float region_coef[4][10] = {
    { -0.314818f, -0.256828f, -0.173641f, -0.115077f, 0.000599f,
      0.033343f, 0.122672f, -0.356362f, 0.128058f, 0.089800f },
    { -0.287137f, -0.088940f, 0.123204f, -0.126111f, 0.064218f,
      0.045768f, -0.016264f, -0.122100f },
    { 0.129403f, -0.032633f, 0.035700f },
    { 0.034742f, -0.013000f },
};

size_t usac_mps_synth_size(int decorr)
{
    const uint8_t *start = region_start[decorr];
    size_t rows = 0;

    for (int r = 0; r < 4; r++)
        rows += (size_t)((start[r + 1] - start[r] + 3) / 4 * (region_delay[r] + region_order[r]));
    return offsetof(UsacMpsSynth, history) + rows * sizeof(float[8]);
}

/* Room for groups of four that end past the last band. */
#define PADDED (HYBRIDS + 3)

typedef struct {
    Cplx low[LOW_HYB];
    const Cplx *high;       /* QMF bands, valid from 3 */
} Hybrid;

typedef struct {
    const Hybrid *dmx;
    const float (*const *res_low)[2]; /* residual, still in QMF bands */
    const Cplx *res;
    Cplx *dec;              /* decorrelated signal, before dec_gain */
    float *dec_gain;        /* per parameter band, 1 in residual bands */
    int end;                /* hybrid bands in use */
} Signals;

/* Gains of the shaping tools per output and parameter band, for the parts from
 * the downmix and from the second signal. */
typedef struct {
    float direct[2][NB], second[2][NB];
} Shaping;

static inline float cap(float v, float limit)
{
    return v < limit ? v : limit; /* false for NaN */
}

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : cap(v, hi);
}

static inline int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static inline const Cplx *hybrid_at(const Hybrid *h, int k)
{
    return k < LOW_HYB ? h->low + k : h->high + (k - HYB_OFFSET);
}

/* ---- Matrices --------------------------------------------------------- */

/* cos(i * pi / 8), exact zeros included: atan2f depends on them. */
static float cos_pi8(int i)
{
    static const float quarter[5] = { 1.0f, 0.92387953f, 0.70710678f, 0.38268343f, 0.0f };

    i &= 15;
    if (i > 8)
        i = 16 - i;
    return i > 4 ? -quarter[8 - i] : quarter[i];
}

/* To [0, 2 * pi). Many phases are multiples of pi / 16, so the tolerances here
 * and in turn() keep rounding from deciding the exact cases. */
static float wrap_angle(float a)
{
    return fmaxf(a - 2.0f * PI_F * floorf(a * (0.5f / PI_F) + 1e-6f), 0.0f);
}

/* The short way for a change by a, |a| < 2 * pi. Exactly half a turn is kept. */
static float turn(float a)
{
    return fabsf(a) > PI_F + 1e-5f ? a - copysignf(2.0f * PI_F, a) : a;
}

/* A cue as 5 bits level, 3 bits coherence, 4 bits phase, a bit for matrix smoothing
 * and a "set" bit. */
#define CUE_SMOOTH 0x1000
static uint16_t pack_cue(int cld, int icc, int ipd)
{
    return (uint16_t)(0x8000 | (clampi(cld, -15, 15) + 15) | clampi(icc, 0, 7) << 5 |
                      (ipd & 15) << 8);
}

/* Entries as in UsacMpsSynth.coef; mode 1 gives thL, thR in m[4], m[5]. */
static void cue_matrix(const UsacMpsSynth *st, int band, unsigned cue, float m[6])
{
    static const uint8_t level_db[16] = { 0,  2,  4,  6,  8,  10, 13, 16,
                                          19, 22, 25, 30, 35, 40, 45, 150 };
    static const float coherence[8] = { 1.0f,     0.937f, 0.84118f, 0.60092f,
                                        0.36764f, 0.0f,   -0.589f,  -0.99f };
    int level = (int)(cue & 31) - 15;
    int ipd = (cue >> 8) & 15;
    float rho = coherence[(cue >> 5) & 7];
    float cs = cos_pi8(ipd), sn = cos_pi8(ipd - 4);
    float p = expf(0.23025851f * (float)level_db[level < 0 ? -level : level]);
    float major = p / (1.0f + p), minor = 1.0f / (1.0f + p);
    float pow1 = level < 0 ? minor : major, pow2 = level < 0 ? major : minor;
    float cross = sqrtf(major * minor); /* c1 * c2, exactly 0.5 at 0 dB */
    float d = 1.0f + 2.0f * cross * rho * cs;

    if (st->cfg.stereo_mode == 1) {
        /* tan(alpha) and tan(beta) are known, so no angle is needed. */
        float c1 = sqrtf(pow1), c2 = sqrtf(pow2);
        float ca = sqrtf(0.5f * (1.0f + rho)), sa = sqrtf(0.5f * (1.0f - rho));
        float cb = ca * (c2 + c1), sb = sa * (c2 - c1);
        float norm = 1.0f / sqrtf(cb * cb + sb * sb);

        cb *= norm;
        sb *= norm;
        m[0] = st->gain * c1 * (ca * cb - sa * sb);
        m[1] = st->gain * c1 * (sa * cb + ca * sb);
        m[2] = st->gain * c2 * (ca * cb + sa * sb);
        m[3] = st->gain * c2 * (ca * sb - sa * cb);
        m[4] = m[5] = 0.0f;
        if (ipd) {
            float w2 = sqrtf(sqrtf(fmaxf(d, 0.0f) / (1.0f + 2.0f * cross * rho)));
            m[4] = wrap_angle(atan2f(w2 * c2 * sn, (2.0f - w2) * c1 + w2 * c2 * cs));
            if (ipd == 8 && m[4] != 0.0f)
                m[4] += 3e-5f; /* so that turn() takes the way through -pi / 2 */
            m[5] = wrap_angle(m[4] - (float)ipd * (PI_F / 8.0f));
        }
    } else {
        bool coded = band < st->res28;
        float g = st->gain / 2.4f, tilt = 0.0f, dec = 0.0f, im = 0.0f;
        float sign = coded ? 1.0f : -1.0f;

        if (d > 1e-4f) { /* the smallest value that is not 0 is 0.026 */
            float k;
            g = 0.5f * st->gain * fmaxf(sqrtf(d), 1.0f / 1.2f);
            k = g / d;
            tilt = k * (pow2 - pow1);
            im = 2.0f * k * cross * rho * sn;
            dec = 2.0f * k * cross * sqrtf(1.0f - rho * rho);
            sign = 1.0f;
        }
        m[0] = g - tilt;
        m[1] = coded ? g : dec;
        m[2] = sign * g + tilt;
        m[3] = -m[1];
        m[4] = im;
        m[5] = -im;
    }
}

/* Turns the phases of one band toward their targets in m[4], m[5]. */
static void start_phase(UsacMpsSynth *st, int band, const float *m, int len, bool coarse)
{
    float max_lag = (coarse ? 50.0f : 25.0f) * (PI_F / 180.0f);
    float keep = st->smooth ? 1.0f - (float)len / 128.0f : 0.0f;
    float delta[2];
    bool arrive;
    int ch;

    for (ch = 0; ch < 2; ch++)
        delta[ch] = turn(m[4 + ch] - st->angle[ch][band]);
    arrive = fabsf(delta[0]) + fabsf(delta[1]) < 1e-5f || !st->smooth ||
             fabsf(turn(keep * (delta[0] - delta[1]))) > max_lag;
    if (!arrive)
        st->last_cue[band] = 0; /* still moving: come back next time */

    for (ch = 0; ch < 2; ch++) {
        int row = (4 + 2 * ch) * NB + band;
        float from = st->angle[ch][band];
        float move = arrive ? delta[ch] : delta[ch] * (1.0f - keep);

        st->coef[row] = cosf(from);
        st->coef[row + NB] = sinf(from);
        st->step[row] = cosf(move / (float)len);
        st->step[row + NB] = sinf(move / (float)len);
        st->angle[ch][band] = wrap_angle(arrive ? m[4 + ch] : from + move);
    }
}

/* Prepares the ramp to the next parameter set, or holds after the last. */
static void start_set(UsacMpsSynth *st)
{
    bool polar = st->cfg.stereo_mode == 1;
    int s = st->next_set, end, len, b, i;

    st->ramp = false;
    st->slots_left = UINT8_MAX;
    end = s < st->n_sets ? st->set_end[s] + 1 : st->slots;
    len = end - st->set_begin;
    if (!len || !st->n_sets)
        return;
    if (s == st->n_sets)
        s--; /* The last set counts once more at the frame's end, for phases still moving. */
    st->set_begin = (uint8_t)end;
    st->slots_left = (uint8_t)len;
    st->next_set++;
    st->phase = false;
    memset(st->step, 0, sizeof(st->step));

    for (b = 0; b < NB; b++) {
        float *angle = &st->angle[0][b];
        bool turned = angle[0] != 0.0f || angle[NB] != 0.0f;
        float m[6];

        if (polar)
            st->step[4 * NB + b] = st->step[6 * NB + b] = 1.0f;
        if (st->cue[s][b] != st->last_cue[b]) {
            int reach = len;
            st->ramp = true;
            st->last_cue[b] = st->cue[s][b];
            cue_matrix(st, b, st->cue[s][b], m);
            if (st->cue[s][b] & CUE_SMOOTH && b >= st->res28) {
                reach = 64 << st->smooth_time[s];
                st->last_cue[b] = 0; /* it only gets nearer */
            }
            for (i = 0; i < (polar ? 4 : 6); i++)
                st->step[i * NB + b] = (m[i] - st->coef[i * NB + b]) / (float)reach;
            turned |= m[4] != 0.0f || m[5] != 0.0f;
            if (!polar) {
                angle[0] = m[4];
                angle[NB] = m[5];
                if (reach != len) { /* what was there fades slowly */
                    angle[0] = st->coef[4 * NB + b] + st->step[4 * NB + b] * (float)len;
                    angle[NB] = -angle[0];
                }
            } else if (turned) {
                start_phase(st, b, m, len, st->coarse[s]);
            }
        }
        st->phase |= turned;
    }
}

/* Brings the matrix to the next slot. */
static void advance_matrix(UsacMpsSynth *st)
{
    float *restrict now = st->coef;
    const float *restrict inc = st->step;
    int linear = (st->cfg.stereo_mode == 1 ? 4 : 6) * NB;
    int i, ch;

    if (st->slots_left == 0)
        start_set(st);
    st->slots_left--;
    if (!st->ramp)
        return;

    for (i = 0; i < linear; i++)
        now[i] += inc[i];
    if (st->cfg.stereo_mode != 1 || !st->phase)
        return;
    for (ch = 4; ch < 8; ch += 2) {
        float *restrict re = st->coef + ch * NB, *restrict im = re + NB;
        const float *restrict cs = st->step + ch * NB, *restrict sn = cs + NB;
        for (i = 0; i < NB; i++) {
            float t = re[i] * cs[i] - im[i] * sn[i];
            im[i] = re[i] * sn[i] + im[i] * cs[i];
            re[i] = t;
        }
    }
}

/* ---- Decorrelator ----------------------------------------------------- */

/* Delay and all-pass share one ring of delay + order slots: the input leaving
 * the delay is replaced in place by the filter state, and the oldest state by
 * the new input. The ring of each group of four bands is contiguous. */
static void run_allpass(UsacMpsSynth *st, const float *in, float *out, int first,
                        int end)
{
    const uint8_t *start = region_start[st->cfg.decorr];
    float *hist = st->history;
    int r;

    for (r = 0; r < 4 && start[r] < end; r++) {
        const float *a = region_coef[r];
        int order = region_order[r], ring = region_delay[r] + order;
        int now = st->ring[r], tap[10], k, j, m;

        for (m = 0; m < order; m++) {
            int t = now - 1 - m;
            tap[m] = 8 * (t < 0 ? t + ring : t);
        }
        st->ring[r] = (uint8_t)(now + 1 == ring ? 0 : now + 1);

        for (k = start[r]; k < start[r + 1]; k += 4, hist += 8 * ring) {
            if (k >= end || k + 4 <= first)
                continue;
            if (k >= st->live)
                memset(hist, 0, sizeof(float) * 8 * (size_t)ring);

            for (j = 0; j < 8; j++) {
                float *w = hist + j;
                float old = w[tap[order - 1]];
                float s = w[8 * now] + TINY - a[order - 1] * old;
                float y = old;

                for (m = 0; m < order - 1; m++) {
                    float v = w[tap[m]];
                    s -= a[m] * v;
                    y += a[order - 2 - m] * v;
                }
                out[2 * k + j] = y + a[order - 1] * s;
                w[8 * now] = s;
                w[tap[order - 1]] = in[2 * k + j];
            }
        }
    }
}

static inline float energy(const Cplx *x, int n)
{
    float sum = 0.0f;
    for (; n > 0; n--, x++)
        sum += x[0][0] * x[0][0] + x[0][1] * x[0][1];
    return sum;
}

static float capped_energy(const Cplx *x, int n)
{
    return cap(energy(x, n), SHAPE_CAP);
}

/* Fills sig->dec and sig->dec_gain. Input from hybrid band "valid" up is
 * taken as zero. */
static void decorrelate(UsacMpsSynth *st, const Signals *sig, int valid)
{
    Cplx in[PADDED];
    /* The energies here lack the fixed gain, which is part of the matrix. */
    float eps = EPS / (st->gain * st->gain);
    int res = st->res28, i, b;

    memcpy(in, sig->dmx->low, sizeof(sig->dmx->low));
    if (valid > LOW_HYB)
        memcpy(in + LOW_HYB, sig->dmx->high + 3, sizeof(Cplx) * (size_t)(valid - LOW_HYB));
    memset(in + valid, 0, sizeof(Cplx) * (size_t)(PADDED - valid));

    run_allpass(st, in[0], sig->dec[0], res < 2 ? 0 : run_start[res + 2], sig->end);
    memset(sig->dec + sig->end, 0, sizeof(Cplx) * (size_t)(PADDED - sig->end));

    for (b = 0; b < NB; b++) {
        st->energy_in[b] = 0.8f * st->energy_in[b] + TINY * TINY;
        st->energy_out[b] = 0.8f * st->energy_out[b] + TINY * TINY;
    }
    for (i = 0; i < RUNS && run_start[i] < sig->end; i++) {
        int k = run_start[i], n = run_start[i + 1] - k;
        b = run_band(i);
        if (b < res)
            continue;
        if (i > 3 && k >= st->live)
            st->energy_in[b] = st->energy_out[b] = 0.0f;
        st->energy_in[b] += 0.2f * energy((const Cplx *)in + k, n);
        st->energy_out[b] += 0.2f * energy((const Cplx *)sig->dec + k, n);
    }
    st->live = (uint8_t)sig->end;

    for (b = res; b < NB; b++) {
        float si = cap(st->energy_in[b], ENERGY_CAP), so = cap(st->energy_out[b], ENERGY_CAP);
        float num = 1.0f, den = 1.0f;

        st->energy_in[b] = si;
        st->energy_out[b] = so;
        if (si > 1.5f * so) {
            num = si;
            den = 1.5f * so + eps;
        }
        if (so > 1.5f * si) {
            num = 1.5f * si;
            den = so + eps;
        }
        if (num != den)
            sig->dec_gain[b] = cap(sqrtf(num / den), 2.0f);
    }
}

/* ---- Matrixing -------------------------------------------------------- */

/* Matrixing of a contiguous part of the spectrum, a range of runs. All
 * pointers are to its first hybrid band. shape may be NULL. */
static void mix_runs(const UsacMpsSynth *st, const Signals *sig, const Shaping *shape, int i,
                     int last, const Cplx *dmx, const Cplx *dec, const Cplx *res, Cplx *left,
                     Cplx *right)
{
    bool phase = st->phase, polar = st->cfg.stereo_mode == 1;
    int base = run_start[i];

    for (; i < last && run_start[i] < sig->end; i++) {
        int k = run_start[i], stop = run_start[i + 1], b = run_band(i);
        int n = (stop < sig->end ? stop : sig->end) - k;
        const float *d = dmx[k - base], *u = (b < st->res28 ? res : dec)[k - base];
        const float *m = st->coef + b;
        float *l = left[k - base], *r = right[k - base];
        float ld = m[0], lu = m[NB] * sig->dec_gain[b];
        float rd = m[2 * NB], ru = m[3 * NB] * sig->dec_gain[b];
        float lc = 1.0f, ls = 0.0f, rc = 1.0f, rs = 0.0f;

        if (phase) {
            ls = m[(polar ? 5 : 4) * NB];
            rs = m[(polar ? 7 : 5) * NB];
            if (polar) {
                lc = m[4 * NB];
                rc = m[6 * NB];
            }
            if (i < 2) { /* reversed frequency order */
                ls = -ls;
                rs = -rs;
            }
        }
        if (shape) {
            ld *= shape->direct[0][b];
            rd *= shape->direct[1][b];
            lu *= shape->second[0][b];
            ru *= shape->second[1][b];
            if (!polar) {
                ls *= shape->direct[0][b];
                rs *= shape->direct[1][b];
            }
        }

        /* The imaginary unit is applied to the mixed signal in mode 1, to the
         * downmix in the residual modes. */
        for (; n > 0; n--, d += 2, u += 2, l += 2, r += 2) {
            float l0 = ld * d[0] + lu * u[0], l1 = ld * d[1] + lu * u[1];
            float r0 = rd * d[0] + ru * u[0], r1 = rd * d[1] + ru * u[1];
            l[0] = l0;
            l[1] = l1;
            r[0] = r0;
            r[1] = r1;
            if (phase) {
                l[0] = lc * l0 - ls * (polar ? l1 : d[1]);
                l[1] = lc * l1 + ls * (polar ? l0 : d[0]);
                r[0] = rc * r0 - rs * (polar ? r1 : d[1]);
                r[1] = rc * r1 + rs * (polar ? r0 : d[0]);
            }
        }
    }
}

/* Mixes one slot into QMF bands 0..end-8 of both outputs. shape may be NULL;
 * if not, power gets the energy of each output from hybrid band 6 up. */
static void mix(const UsacMpsSynth *st, const Signals *sig, const Shaping *shape,
                float *power, float (*const out[2])[2])
{
    static const uint8_t split[3] = { 0, 10, RUNS };
    const Cplx *dec = (const Cplx *)sig->dec;
    const Cplx *res = dec; /* not used without residual bands, but not NULL */
    Cplx res_low[LOW_HYB], low[2][LOW_HYB];
    int p, ch, c;

    if (st->res28 > 0) {
        ps_split_low(res_low, sig->res_low);
        res = sig->res;
    }
    for (p = 0; p < 2; p++)
        mix_runs(st, sig, shape, split[p], split[p + 1],
                 p ? sig->dmx->high + 3 : sig->dmx->low, p ? dec + LOW_HYB : dec,
                 p ? res + 3 : (const Cplx *)res_low, p ? out[0] + 3 : low[0],
                 p ? out[1] + 3 : low[1]);

    for (ch = 0; ch < 2; ch++) {
        const Cplx *v = (const Cplx *)low[ch];
        if (shape)
            power[ch] = capped_energy(v + 6, 4) +
                        capped_energy((const Cplx *)out[ch] + 3, sig->end - LOW_HYB);
        for (c = 0; c < 2; c++) {
            out[ch][0][c] = v[0][c] + v[1][c] + v[2][c] + v[3][c] + v[4][c] + v[5][c];
            out[ch][1][c] = v[6][c] + v[7][c];
            out[ch][2][c] = v[8][c] + v[9][c];
        }
    }
}

/* ---- Temporal shaping ------------------------------------------------- */

/* Gains for one output, neutral below parameter band "from". The residual is
 * a part of the direct signal. */
static void set_shaping(Shaping *s, int ch, int from, int res28, float direct, float dec)
{
    int b;

    for (b = 0; b < NB; b++) {
        s->direct[ch][b] = b < from ? 1.0f : direct;
        s->second[ch][b] = b < from ? 1.0f : b < res28 ? direct : dec;
    }
}

/* Type 1: gains of the decorrelated parts, which make their envelopes follow
 * that of the direct part. e holds the energies of the direct sum, twice, and
 * of the two decorrelated parts. */
static void envelope_match(UsacMpsSynth *st, float e[4])
{
    int i;

    for (i = 0; i < 4; i++) {
        float *avg = &st->track.type1.avg[i], *ref = &st->track.type1.ref[i];
        if (!st->shape_started) {
            *avg = EPS;
            st->track.type1.sigma[i & 1] = 1.0f;
        }
        if (st->shape_slot == 0)
            *ref = *avg;
        *avg = 0.95f * *avg + 0.05f * e[i] + TINY * TINY;
        e[i] /= *ref + EPS;
    }
    st->shape_slot = (st->shape_slot + 1) & 31;

    for (i = 0; i < 2; i++) {
        float s = 0.1f + 0.9f * sqrtf(e[i] / (e[2 + i] + 1e-9f));
        st->track.type1.sigma[i] =
            0.45f * clampf(s, 1.0f / 2.82f, 2.82f) + 0.55f * st->track.type1.sigma[i];
    }
}

/* Type 2: level of this slot relative to the long-term one, each band whitened
 * by its own long-term level. s holds QMF bands. */
static float relative_level(UsacMpsSynth *st, int which, const Cplx *s, int top,
                            float scale)
{
    UsacMpsLevel *w = &st->track.type2[which];
    static const uint8_t edge[10] = { 5, 6, 7, 8, 9, 11, 14, 18, 23, 35 };
    const float slow = 0.00362136f, fast = 0.0356309f;
    float white = 0.0f, sum = 0.0f;
    int b;

    if (!st->shape_started)
        w->mean = FULL_SCALE;

    for (b = 0; b < 9; b++) {
        int end = edge[b + 1] < top ? edge[b + 1] : top;
        float e = cap(scale * capped_energy(s + edge[b], end - edge[b]), SHAPE_CAP);
        w->band[b] = (1.0f - slow) * w->band[b] + slow * e + TINY * TINY;
        white += e / (w->band[b] + EPS);
        sum += e;
    }
    w->total = (1.0f - slow) * w->total + slow * (sum / 9.0f) + TINY * TINY;
    white *= w->total;
    w->mean = (1.0f - fast) * w->mean + fast * white + TINY * TINY;
    return sqrtf(white / (w->mean + EPS));
}

/* Shaping needs the levels of the direct and the decorrelated part of each
 * output, and of their sum. It gets them by mixing each alone, which reuses
 * the code of the normal path at the cost of time in these rare modes. */
static void mix_shaped(UsacMpsSynth *st, const Signals *sig, int n,
                       float (*const out[2])[2])
{
    static const float spectral_weight[19] = { /* QMF bands 6..24 */
        9.5863681e-17f, 6.5518178e-13f, 1.3032100e-11f, 7.0728100e-11f, 2.5600000e-10f,
        7.3116160e-10f, 1.5749811e-09f, 3.1539456e-09f, 5.3698951e-09f, 8.9249284e-09f,
        1.2165559e-08f, 1.4516485e-08f, 1.4837892e-08f, 1.3238591e-08f, 1.1805047e-08f,
        1.0554282e-08f, 9.8936348e-09f, 9.6311793e-09f, 9.8494106e-09f
    };
    static const float fade_in[3] = { 0.7392f, 0.9791f, 0.9993f };
    bool by_env = st->cfg.temp_shape == 2;
    int top = sig->end - HYB_OFFSET, part, ch, q;
    float power[4]; /* direct L, R, decorrelated L, R */
    float level[2] = { 0 }, in = 0.0f, unused[2];
    Shaping shape;

    if (by_env)
        in = relative_level(st, 2, sig->dmx->high, top, st->gain * st->gain);

    for (part = 0; part < (by_env ? 3 : 2); part++) {
        for (ch = 0; ch < 2; ch++)
            set_shaping(&shape, ch, 0, st->res28, part != 1, part != 0);
        mix(st, sig, &shape, part < 2 ? power + 2 * part : unused, out);
        for (ch = 0; ch < 2; ch++) {
            const Cplx *own = (const Cplx *)out[ch];

            if (part == 2)
                level[ch] = relative_level(st, ch, own, top, 1.0f);
            if (by_env)
                continue;
            power[2 * part + ch] = 0.0f;
            for (q = 6; q < 25 && q < top; q++) {
                Cplx v = { own[q][0], own[q][1] };
                if (part == 0) {
                    v[0] += out[1 - ch][q][0];
                    v[1] += out[1 - ch][q][1];
                }
                power[2 * part + ch] += spectral_weight[q - 6] * capped_energy((const Cplx *)&v, 1);
            }
        }
    }

    if (!by_env)
        envelope_match(st, power);
    for (ch = 0; ch < 2; ch++) {
        bool on = st->shape_ch[ch];
        if (by_env) {
            float target = exp2f(cap((float)st->shape.env[ch][n] /
                                     (float)(st->cfg.env_quant + 2) - 1.0f, 30.0f));
            float g = target * in / (level[ch] + 1e-9f);
            g += sqrtf(power[2 + ch] / (power[ch] + EPS)) * (g - 1.0f);
            set_shaping(&shape, ch, 4, st->res28, on ? clampf(g, 0.25f, 4.0f) : 1.0f, 1.0f);
        } else {
            set_shaping(&shape, ch, 10, st->res28, 1.0f, on ? st->track.type1.sigma[ch] : 1.0f);
            for (q = 10; q < 13; q++)
                if (on && q >= st->res28)
                    shape.second[ch][q] *= fade_in[q - 10];
        }
    }
    mix(st, sig, &shape, unused, out);
}

/* ---- Interface -------------------------------------------------------- */

/* The number of the 28 bands covered by the first res of "bands" coded ones. */
static int residual_bands(int bands, int res)
{
    /* Bit b is set where band b takes another coded band than b - 1. */
    static const struct {
        uint32_t bands, change;
    } grid[6] = { { 4, 0x400840 },   { 5, 0x404110 },   { 7, 0x442250 },
                  { 10, 0x445554 },  { 14, 0x2552b74 }, { 20, 0x2557ffe } };
    uint32_t change = 0xffffffe;
    int i, b;

    for (i = 0; i < 6; i++)
        if (grid[i].bands == (uint32_t)bands)
            change = grid[i].change;
    for (b = 0; b < NB; b++) {
        res -= (change >> b) & 1;
        if (res <= 0)
            break;
    }
    return b;
}

void usac_mps_synth_frame(UsacMpsSynth *st, const UsacMpsSynthConfig *cfg,
                          const UsacMpsCues *cues, int slots)
{
    int s, b, end = -1;

    if (memcmp(&st->cfg, cfg, sizeof(*cfg)) != 0 || st->gain == 0.0f) {
        /* A new stream. The history is cleared when first used. */
        memset(st, 0, offsetof(UsacMpsSynth, history));
        st->cfg = *cfg;
        st->gain = cfg->gain_code < 7 ? exp2f(0.25f * (float)cfg->gain_code) : 4.0f;
        for (b = 0; b < NB && cfg->stereo_mode == 1; b++)
            st->coef[4 * NB + b] = st->coef[6 * NB + b] = 1.0f;
        if (cfg->stereo_mode != 1)
            st->res28 = (uint8_t)residual_bands(cfg->bands, cfg->res_bands);
    }

    slots = clampi(slots, 1, USAC_MPS_SLOTS);
    st->slots = (uint8_t)slots;
    st->n_sets = 0;
    for (s = 0; s < cues->n_sets && s < USAC_MPS_SETS && end < slots - 1; s++) {
        /* Positions out of order are moved to the next free slot. */
        end = clampi(cues->slot[s], end + 1, slots - 1);
        st->set_end[s] = (uint8_t)end;
        for (b = 0; b < NB; b++)
            st->cue[s][b] = pack_cue(cues->cld[s][b], cues->icc[s][b],
                                     cues->has_ipd ? cues->ipd[s][b] : 0) |
                            (cues->smooth_bands[s] >> b & 1 ? CUE_SMOOTH : 0);
        st->smooth_time[s] = cues->smooth_time[s] & 3;
        st->coarse[s] = cues->coarse_phase[s];
        st->n_sets++;
    }
    st->next_set = st->set_begin = st->slots_left = 0;
    st->smooth = cues->phase_smooth;

    for (b = 0; b < 2; b++)
        st->shape_ch[b] = cues->shape_on && cues->shape_ch[b];
    st->transients = st->cfg.temp_shape == 3 && cues->shape_on;
    if (st->cfg.temp_shape == 2)
        memcpy(st->shape.env, cues->env, sizeof(st->shape.env));
    else
        memcpy(st->shape.transient, cues->transient, sizeof(st->shape.transient));
}

/* Transient slots: the downmix itself, rotated, joins the corrected signal. */
static void add_transient(const Signals *sig, int code)
{
    float cs = cos_pi8(2 * code), sn = cos_pi8(2 * code - 4);
    int i, k;

    for (i = 7; i < RUNS; i++) { /* parameter band 5 and hybrid band 7 up */
        float *gain = &sig->dec_gain[run_band(i)];
        for (k = run_start[i]; k < run_start[i + 1] && k < sig->end; k++) {
            const float *x = *hybrid_at(sig->dmx, k);
            float *y = sig->dec[k];
            y[0] = *gain * y[0] + cs * x[0] - sn * x[1];
            y[1] = *gain * y[1] + cs * x[1] + sn * x[0];
        }
        *gain = 1.0f;
    }
}

void usac_mps_synth_slot(UsacMpsSynth *st, int n,
                         const float (*const low[3])[2], const float (*dmx)[2],
                         const float (*const res_low[3])[2], const float (*res)[2],
                         int top, float (*left)[2], float (*right)[2])
{
    float (*const out[2])[2] = { left, right };
    int code = -1, i;
    Hybrid down;
    Cplx dec[PADDED];
    float dec_gain[NB];
    Signals sig = { &down, res_low, res, dec, dec_gain, 0 };

    top = clampi(top, 3, 64);
    n &= USAC_MPS_SLOTS - 1;
    sig.end = top + HYB_OFFSET;

    advance_matrix(st);

    ps_split_low(down.low, low);
    down.high = dmx;
    for (i = 0; i < NB; i++)
        dec_gain[i] = 1.0f;
    if (st->res28 < NB) {
        if (st->transients)
            code = st->shape.transient[n];
        decorrelate(st, &sig, code >= 0 ? 7 : sig.end);
        if (code >= 0)
            add_transient(&sig, code);
    }

    if (st->cfg.temp_shape == 1 || st->cfg.temp_shape == 2)
        mix_shaped(st, &sig, n, out);
    else
        mix(st, &sig, NULL, NULL, out);
    st->shape_started = true;

    memset(left + top, 0, sizeof(Cplx) * (size_t)(64 - top));
    memset(right + top, 0, sizeof(Cplx) * (size_t)(64 - top));
}
#endif
