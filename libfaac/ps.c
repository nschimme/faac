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
#ifdef FAAC_STATS
#include <stdio.h>
#include "stats.h"
#endif

#include "ps.h"
#include "ps_huff_tables.h"
#include "sbr_internal.h"
#include "sbr_tables.h"
#include "bitstream.h"
#include "blockswitch.h"
#include "util.h"
#include "fft.h"

#if FAAC_ENCODER_PS
/* Energy-weighted coherence-minus-real-ICC above which a frame sends IPD/OPD. */
#define PS_PHASE_GAP 0.15f

#define SBR_PS_BANDS PS_BANDS
#define PHASE_BANDS PS_PHASE_BANDS
#define SBR_PS_ICC_LEVELS 8
#define SBR_PS_ICC_MAX_INDEX 7
#define SBR_EXT_ID_PS 2
#define PS_HUFF_ICC_NSYMS 15
#define PS_HUFF_ICC_OFFSET 7
/* A NULL-buffer stream only counts, so sizing runs the same writer as output. */
static void ps_counter(BitStream *bs)
{
    InitBitStream(bs, NULL, 4096);
}

static int put_huff(BitStream *bs, const PsHuffPackedEntry *table, int nsyms, int offset,
                    int delta)
{
    int sym = clamp_int(delta + offset, 0, nsyms - 1);
    int len = table[sym].byte[0] & 31;
    uint32_t packed = (uint32_t)table[sym].byte[0] | ((uint32_t)table[sym].byte[1] << 8) |
                      ((uint32_t)table[sym].byte[2] << 16);
    PutBit(bs, packed >> 5, len);
    return len;
}

static int ps_param_bits(BitStream *bs, const int8_t *cur, const int8_t *prev, int bands, int wrap,
                         const PsHuffPackedEntry *table, int nsyms, int offset)
{
    int bits = 0, ref = 0;
    for (int b = 0; b < bands; b++) {
        int delta = cur[b] - (prev ? prev[b] : ref);
        if (wrap)
            delta &= 7;
        bits += put_huff(bs, table, nsyms, offset, delta);
        ref = cur[b];
    }
    return bits;
}

/* Use temporal deltas only when they shorten the payload; headers stay self-contained. */
static int write_ps_params(BitStream *bs, const int8_t *cur, const int8_t *prev, int bands, int wrap,
                           const PsHuffPackedEntry *df, const PsHuffPackedEntry *dt, int nsyms,
                           int offset)
{
    BitStream count;
    ps_counter(&count);
    int freq = ps_param_bits(&count, cur, NULL, bands, wrap, df, nsyms, offset);
    int time = freq;
    if (prev) {
        ps_counter(&count);
        time = ps_param_bits(&count, cur, prev, bands, wrap, dt, nsyms, offset);
    }
    bool temporal = prev && time < freq;
    PutBit(bs, temporal, 1);
    return 1 + ps_param_bits(bs, cur, temporal ? prev : NULL, bands, wrap, temporal ? dt : df,
                             nsyms, offset);
}
#endif

/* The low three QMF bands need finer stereo resolution (ISO/IEC 14496-3 8.6.4.3).
 * Six slots of look-ahead center the 13-tap bank. */
static void ps_hybrid_bands(float coef[4][7][2], float in[3][44][2], int n, float out[10][2])
{
    static const float g2[7] = {0, .01899487526049f, 0,  -.07293139167538f,
                                0, .30596630545168f, .5f};
    float t[8][2];
    /* The filters 7 - q are the conjugates of q. */
    for (int q = 0; q < 4; q++) {
        float rr = coef[q][6][0] * in[0][n + 6][0], ri = coef[q][6][0] * in[0][n + 6][1];
        float ir = 0, ii = 0;
        for (int j = 0; j < 6; j++) {
            const float *a = in[0][n + j], *b = in[0][n + 12 - j];
            float fr = coef[q][j][0], fi = coef[q][j][1];
            rr += fr * (a[0] + b[0]);
            ri += fr * (a[1] + b[1]);
            ir += fi * (a[0] - b[0]);
            ii += fi * (a[1] - b[1]);
        }
        t[q][0] = rr - ii;
        t[q][1] = ri + ir;
        t[7 - q][0] = rr + ii;
        t[7 - q][1] = ri - ir;
    }
    for (int i = 0; i < 2; i++) {
        out[0][i] = t[6][i];
        out[1][i] = t[7][i];
        out[2][i] = t[0][i];
        out[3][i] = t[1][i];
        out[4][i] = t[2][i] + t[5][i];
        out[5][i] = t[3][i] + t[4][i];
    }
    for (int k = 1; k < 3; k++) {
        int reverse = k == 1;
        for (int i = 0; i < 2; i++) {
            float c = g2[6] * in[k][n + 6][i], sum = 0;
            for (int j = 1; j < 6; j += 2)
                sum += g2[j] * (in[k][n + j][i] + in[k][n + 12 - j][i]);
            out[6 + 2 * (k - 1) + reverse][i] = c + sum;
            out[6 + 2 * (k - 1) + !reverse][i] = c - sum;
        }
    }
}

void PsHybridAnalyze(PsHybrid *state, float in[2][3][44][2], float energy[2][4][PS_ANALYSIS_BANDS],
                     float cross[4][PS_ANALYSIS_BANDS], float crossImag[4][PS_ANALYSIS_BANDS], int slots)
{
    static const float g8[7] = {.00746082949812f,
                                .02270420949825f,
                                .04546865930473f,
                                .07266113929591f,
                                .09885108575264f,
                                .11793710567217f,
                                .125f};
    static const unsigned char map[10] = {1, 0, 0, 1, 2, 3, 4, 5, 6, 7};
    if (!state->initialized) {
        for (int q = 0; q < 4; q++)
            for (int j = 0; j < 7; j++) {
                double phase = -2.0 * 3.14159265358979323846 * (q + .5) * (j - 6) / 8;
                state->coef[q][j][0] = (float)(g8[j] * cos(phase));
                state->coef[q][j][1] = (float)(g8[j] * sin(phase));
            }
        state->initialized = 1;
    }
    for (int n = 0; n < slots; n += FAAC_SBR_DECIMATION) {
        float out[2][10][2];
        ps_hybrid_bands(state->coef, in[0], n, out[0]);
        ps_hybrid_bands(state->coef, in[1], n, out[1]);
        int e = n * 4 / slots;
        for (int k = 0; k < 10; k++) {
            int b = map[k];
            float lr = out[0][k][0], li = out[0][k][1], rr = out[1][k][0], ri = out[1][k][1];
            energy[0][e][b] += lr * lr + li * li;
            energy[1][e][b] += rr * rr + ri * ri;
            cross[e][b] += lr * rr + li * ri;
            crossImag[e][b] += (k < 2 ? -1 : 1) * (li * rr - lr * ri);
        }
    }
}

#if FAAC_ENCODER_PS
/* Phase deltas wrap in eighths of a turn. */
static int ps_phase(float real, float imag)
{
    return (int)lrintf(atan2f(imag, real) * (4.0f / 3.14159265358979323846f)) & 7;
}

typedef struct {
    int8_t iid[PS_BANDS], icc[PS_BANDS];
    int8_t ipd[PS_PHASE_BANDS], opd[PS_PHASE_BANDS];
    int enable_icc, enable_phase;
} PsFrameParams;

/* Energy-weighted amount by which the coherence magnitude exceeds the real-part ICC over the
 * bands that could carry a phase difference. The extension costs about 10 bits a frame, and the
 * real-part ICC already turns most phase offsets into lower coherence, so it is worth sending
 * only where this gap is large (inter-channel delay, as in spaced-microphone speech). */
static float ps_phase_gap(float energy[2][PS_BANDS], const float crossReal[PS_BANDS],
                          const float crossImag[PS_BANDS], int phases, float l, float r)
{
    float gap = 0;
    for (int b = 0; b < phases; b++) {
        float eL = energy[0][b], eR = energy[1][b];
        if (eL + eR < 1e-6f * (l + r))
            continue;
        float denom = sqrtf(eL * eR) + SBR_ENERGY_FLOOR;
        float coherence = hypotf(crossReal[b], crossImag[b]) / denom;
        int ipd = ps_phase(crossReal[b], crossImag[b]);
        if (coherence < 0.7f || ipd == 0 || ipd == 4)
            continue;
        gap += (eL + eR) * (fminf(coherence, 1.0f) - fmaxf(-1.0f, fminf(crossReal[b] / denom, 1.0f)));
    }
    return gap;
}

static void ps_analyze_frame(float energy[2][PS_BANDS], const float crossReal[PS_BANDS],
                             const float crossImag[PS_BANDS], PsFrameParams *fd, int bands, int phases)
{
    float l = 0, r = 0, cross = 0;
    for (int k = 0; k < PS_BANDS; k++) {
        l += energy[0][k];
        r += energy[1][k];
        cross += crossReal[k];
    }
    float rho = cross / (sqrtf(l * r) + SBR_ENERGY_FLOOR);
    float w = 0.5f + 0.5f * fmaxf(0, fminf(1, -rho));
    fd->enable_phase = 0;
    int keep_phase = ps_phase_gap(energy, crossReal, crossImag, phases, l, r) >=
                     PS_PHASE_GAP * (l + r + SBR_ENERGY_FLOOR);

    for (int b = 0; b < bands; b++) {
        float eL = energy[0][b], eR = energy[1][b];
        float eLR = crossReal[b], eLRi = crossImag[b];

        /* Fine IID levels minimize the dB balance error. */
        float iid_db = 3.01029996f * log2f((eL + SBR_ENERGY_FLOOR) / (eR + SBR_ENERGY_FLOOR));
        int lvl = 0;
        while (lvl < 30 && iid_db >= 0.5f * (ps_iid_db_fine[lvl] + ps_iid_db_fine[lvl + 1]))
            lvl++;
        fd->iid[b] = lvl - 15;

        float denom = sqrtf(eL * eR) + SBR_ENERGY_FLOOR;
        float icc = eLR / denom;
        if (b < phases) {
            fd->ipd[b] = fd->opd[b] = 0;
            if (keep_phase && eL + eR >= 1e-6f * (l + r)) {
                float coherence = hypotf(eLR, eLRi) / denom;
                if (coherence >= 0.7f) {
                    int ipd = ps_phase(eLR, eLRi);
                    if (ipd != 0 && ipd != 4) {
                        fd->ipd[b] = ipd;
                        fd->opd[b] = ps_phase(w * eL + (1 - w) * eLR, (1 - w) * eLRi);
                        fd->enable_phase = 1;
                        icc = coherence;
                    }
                }
            }
        }
        icc = fmaxf(-1.0f, fminf(icc, 1.0f));
        int best_icc = 0;
        float best_err = 2.0f;
        for (int i = 0; i <= SBR_PS_ICC_MAX_INDEX; i++) {
            float err = fabsf(icc - ps_icc_invq[i]);
            if (err < best_err) {
                best_err = err;
                best_icc = i;
            }
        }
        fd->icc[b] = best_icc;
    }

    /* Omit ICC when every band matches the coherent decoder default. */
    fd->enable_icc = 0;
    for (int b = 0; b < bands; b++) {
        if (fd->icc[b] > 0) {
            fd->enable_icc = 1;
            break;
        }
    }
}

/* The last envelope of a frame is what the next frame's temporal deltas reference. */
static void ps_capture_ref(PsRef *cur, const PsFrame *fd)
{
    int e = fd->ps_num_env == 2;
    memcpy(cur->iid, e ? fd->ps_env2.iid : fd->iid, sizeof(cur->iid));
    if (fd->enable_icc)
        memcpy(cur->icc, e ? fd->ps_env2.icc : fd->icc, sizeof(cur->icc));
    else
        memset(cur->icc, 0, sizeof(cur->icc));
    if (fd->enable_phase) {
        memcpy(cur->ipd, e ? fd->ps_env2.ipd : fd->ipd, sizeof(cur->ipd));
        memcpy(cur->opd, e ? fd->ps_env2.opd : fd->opd, sizeof(cur->opd));
    } else {
        memset(cur->ipd, 0, sizeof(cur->ipd));
        memset(cur->opd, 0, sizeof(cur->opd));
    }
    cur->band_mode = fd->ps_band_mode;
    cur->icc_on = fd->enable_icc;
    cur->ext_on = fd->ps_ext;
    cur->valid = 1;
}

/* What the decoder holds from the last header it saw, packed for comparison. */
static uint8_t ps_state_of(const PsRef *ref)
{
    return (uint8_t)(ref->icc_on | ref->ext_on << 1 | ref->band_mode << 2);
}

/* The extension is dropped only after a frame that carried an explicit enable_phase = 0:
 * decoders latch that flag, so they must see it cleared before the extension disappears.
 * Holding longer only wastes bits (corpus sweep over 1-8 frames: one is best). */
#define PS_EXT_HOLD 1

/* A payload is emitted SBR_FRAME_FIFO - 1 ticks after it is analyzed, but the core
 * produces no access unit for the first LOOKAHEAD_DEPTH ticks, so frame k is written
 * as access unit k + 1 and that is the frameCount whose header cadence it sees. */
#define PS_WRITE_LAG (SBR_FRAME_FIFO - 1 - LOOKAHEAD_DEPTH)
static int ps_header_due(const SbrStereo *stereo)
{
    return (stereo->analyzed + PS_WRITE_LAG) % SBR_HEADER_PERIOD == 0;
}

/* A temporal reference is unusable across headers and band-mode changes. */
static const PsRef *ps_usable_ref(const PsRef *ref, int header, const PsFrame *fd)
{
    return (ref->valid && !header && ref->band_mode == fd->ps_band_mode) ? ref : NULL;
}

/* Drain frames skip analysis but are still written and counted. A silent payload carries no
 * header, so it must restate the state the decoder holds -- same grid and band count, ICC and
 * extension as they stand -- with flat parameters and no phase, or the next frame's header-less
 * bits would be read under the wrong layout. */
void PsNoteSilence(SbrStereo *stereo, PsFrame *fd)
{
    const PsRef *held = &stereo->pred;
    if (held->valid) {
        fd->ps_band_mode = held->band_mode;
        fd->enable_icc = held->icc_on;
        fd->ps_ext = held->ext_on;
    }
    fd->enable_phase = 0;
    fd->ps_send_header = 0;
    ps_capture_ref(&stereo->pred, fd);
    stereo->analyzed++;
}

void PsAnalyze(SbrStereo *stereo, PsFrame *fd)
{
    fd->ps_band_mode = stereo->numEnv == 1 ? 0 : 1;
    int bands = fd->ps_band_mode ? PS_BANDS : PS_LOW_BANDS;
    int phases = fd->ps_band_mode ? PS_PHASE_BANDS : PS_LOW_PHASE_BANDS;
    int half = !fd->ps_band_mode;
    /* Save low-rate core bits with one envelope and ten parameter bands. */
    fd->ps_num_env = stereo->numEnv;
    float energy[2][PS_BANDS], crossReal[PS_BANDS], crossImag[PS_BANDS];
    PsFrameParams params = {0};
    fd->enable_icc = fd->enable_phase = 0;
    for (int e = 0; e < fd->ps_num_env; e++) {
        memset(energy, 0, sizeof(energy));
        memset(crossReal, 0, sizeof(crossReal));
        memset(crossImag, 0, sizeof(crossImag));
        for (int p = e * 4 / fd->ps_num_env; p < (e + 1) * 4 / fd->ps_num_env; p++)
            for (int k = 0; k < PS_BANDS; k++) {
                int b = k >> half;
                energy[0][b] += stereo->energy[0][p][k];
                energy[1][b] += stereo->energy[1][p][k];
                crossReal[b] += stereo->cross[p][k];
                crossImag[b] += stereo->crossIm[p][k];
            }
        ps_analyze_frame(energy, crossReal, crossImag, &params, bands, phases);
        fd->enable_icc |= params.enable_icc;
        fd->enable_phase |= params.enable_phase;
        memcpy(e ? fd->ps_env2.iid : fd->iid, params.iid, sizeof(params.iid));
        memcpy(e ? fd->ps_env2.icc : fd->icc, params.icc, sizeof(params.icc));
        memcpy(e ? fd->ps_env2.ipd : fd->ipd, params.ipd, sizeof(params.ipd));
        memcpy(e ? fd->ps_env2.opd : fd->opd, params.opd, sizeof(params.opd));
    }

    /* The first analyzed frame follows the silent priming payloads, not nothing. */
    if (stereo->analyzed == 0 && !stereo->pred.valid)
        stereo->pred.valid = 1; /* the silent priming payload has no ICC and no extension */
    const PsRef held = stereo->pred;
    const PsRef *prev_ref = ps_usable_ref(&stereo->pred, ps_header_due(stereo), fd);

    fd->ps_pred_used = prev_ref != NULL;
    fd->ps_pred_state = ps_state_of(&held);
    /* The first analyzed frame also restates the state, so the chain never depends on the
     * seed matching the priming payloads. */
    int mandatory = ps_header_due(stereo) || stereo->analyzed == 0;

    /* ICC follows the frame outright (holding it on and sending zeros measured no better);
     * the extension lingers one frame so the decoder sees phase cleared first. */
    int icc = fd->enable_icc, want_ext = fd->enable_phase;
    int ext = want_ext || (held.ext_on && stereo->extIdle < PS_EXT_HOLD);
    stereo->extIdle = ext && !want_ext ? stereo->extIdle + 1 : 0;
    fd->ps_ext = ext;
    fd->ps_send_header = mandatory || fd->ps_band_mode != held.band_mode || icc != held.icc_on ||
                         ext != held.ext_on;
    ps_capture_ref(&stereo->pred, fd);
    stereo->analyzed++;
}
#endif

/* Four independent sums vectorize and keep the rounding of single precision small.
 * Many processors have no double precision. n is a multiple of four. */
static float ps_dot(const float *a, const float *b, int n)
{
    float sum[4] = {0};
    for (int i = 0; i < n; i += 4)
        for (int j = 0; j < 4; j++)
            sum[j] += a[i + j] * b[i + j];
    return (sum[0] + sum[1]) + (sum[2] + sum[3]);
}

/* Avoid cancellation in the mono sum while preserving mean stereo energy. */
static void ps_stereo_energy(const float *left, const float *right, int n, double *el,
                             double *er, double *ec)
{
    *el = ps_dot(left, left, n);
    *er = ps_dot(right, right, n);
    *ec = ps_dot(left, right, n);
}

static float ps_downmix_gain(double l, double r, double cross, float *weight)
{
    double rho = cross / (sqrt(l * r) + 1e-20);
    float w = 0.5f + 0.5f * (float)fmax(0.0, -rho);
    double energy = w * w * l + (1 - w) * (1 - w) * r + 2 * w * (1 - w) * cross;
    *weight = w;
    return energy > 1e-20 ? (float)sqrt(0.5 * (l + r) / energy) : 1;
}

void PsDownmix(float *left, const float *right, int n)
{
    double l, r, cross;
    ps_stereo_energy(left, right, n, &l, &r, &cross);
    float w, gain = ps_downmix_gain(l, r, cross, &w);
    for (int i = 0; i < n; i++)
        left[i] = gain * (w * left[i] + (1 - w) * right[i]);
}

/* Per-bin magnitude correction of the carrier spectrum. Squared magnitudes keep the loops free
 * of libm calls and branches so they vectorize; every threshold stays in the normal float range
 * (1e-20 squared would be subnormal, which is slow on x86 without FTZ). Returns 1 when
 * cancellation makes the packed transform unreliable for this bin. */
static inline int ps_carrier_bin(float lr, float li, float rr, float ri, float *__restrict re,
                                 float *__restrict im, int packed)
{
    float real = 0.5f * (lr + rr);
    float imag = 0.5f * (li + ri);
    float target2 = 0.5f * (lr * lr + rr * rr + li * li + ri * ri);
    float mag2 = real * real + imag * imag;
    /* Cancelling channels amplify FFT rounding and can change the phase fallback below. */
    int unreliable = packed & (mag2 < 1e-6f * target2);
    int fallback = mag2 < 1e-10f * target2;
    real = fallback ? lr : real;
    imag = fallback ? li : imag;
    mag2 = fallback ? lr * lr + li * li : mag2;
    float gain = mag2 > 1e-30f ? sqrtf(target2 / mag2) : 0;
    *re = real * gain;
    *im = -imag * gain;
    return unreliable;
}

/* Half of a Hermitian spectrum of 512 bins. */
typedef struct {
    float re[257], im[257];
} PsHalfSpectrum;

/* Returns false, with out undefined, when the packed transform is unreliable; the caller then
 * takes separate transforms. */
static bool ps_carrier_spectrum(const float *__restrict lf, const float *__restrict rf,
                                PsHalfSpectrum *__restrict out, bool packed)
{
    int unreliable = 0;
    if (!packed) {
        for (int k = 0; k <= 256; k++)
            ps_carrier_bin(lf[k], lf[k + 512], rf[k], rf[k + 512], &out->re[k], &out->im[k], 0);
    } else {
        /* Bins 0 and 256 are their own mirrors: purely real and imaginary sums, no pairing. */
        for (int k = 0; k <= 256; k += 256)
            unreliable |= ps_carrier_bin(lf[k], 0.0f, lf[k + 512], 0.0f, &out->re[k], &out->im[k], 1);
        /* The rest pair k with 512 - k. */
        for (int k = 1; k < 256; k++) {
            int m = 512 - k;
            float lr = 0.5f * (lf[k] + lf[m]);
            float li = 0.5f * (lf[k + 512] - lf[m + 512]);
            float rr = 0.5f * (lf[k + 512] + lf[m + 512]);
            float ri = 0.5f * (lf[m] - lf[k]);
            unreliable |= ps_carrier_bin(lr, li, rr, ri, &out->re[k], &out->im[k], 1);
        }
    }
    out->im[0] = out->im[256] = 0.0f;
    return !unreliable;
}

/* The same from separate transforms, for channels that nearly cancel. Inputs hold
 * the previous hop and history the current one. */
static void ps_carrier_apart(const PsCarrier *state, float *const inputs[2], float *lf, float *rf, float *work,
                             PsHalfSpectrum *out)
{
    float *spectra[2] = {lf, rf};
    for (int ch = 0; ch < 2; ch++) {
        for (int i = 0; i < 256; i++) {
            work[i] = inputs[ch][i] * state->window[i];
            work[i + 256] = state->history[ch][i] * state->window[i + 256];
        }
        memset(work + 512, 0, 512 * sizeof(float));
        fft(work, spectra[ch], FFT_LOGM_LONG);
    }
    ps_carrier_spectrum(lf, rf, out, false);
}

/* a + ib in full, whose transform is that of a in the real and that of b in the imaginary part. */
static void ps_pack_spectra(const PsHalfSpectrum *__restrict a, const PsHalfSpectrum *__restrict b,
                            float *__restrict work)
{
    for (int k = 0; k <= 256; k++) {
        work[k] = a->re[k] - b->im[k];
        work[k + 512] = a->im[k] + b->re[k];
    }
    for (int k = 1; k < 256; k++) {
        work[512 - k] = a->re[k] + b->im[k];
        work[1024 - k] = b->re[k] - a->im[k];
    }
}

/* Window the last hop and the new one of a channel, then move both on by a hop. */
static void ps_carrier_input(float * restrict out, float * restrict input, float * restrict history,
                             const float * restrict window)
{
    for (int i = 0; i < 256; i++) {
        float sample = input[i];
        out[i] = history[i] * window[i];
        out[i + 256] = sample * window[i + 256];
        input[i] = history[i];
        history[i] = sample;
    }
}

void PsSpectralDownmix(PsCarrier *state, float *left, float *right, float *carrier, int n, float *scratch)
{
    float *work = state->work, *lf = state->spectrum;
    PsHalfSpectrum *half = (PsHalfSpectrum *)scratch;
    float *rf = (float *)(half + 2);
    _Static_assert(2 * sizeof(PsHalfSpectrum) + 1024 * sizeof(float) <= SHARED_WORK_LEN * sizeof(float),
                   "two half spectra and a transform must fit the shared buffer");
    if (!state->initialized) {
        for (int i = 0; i < 512; i++)
            state->window[i] = 0.5f - 0.5f * cosf(2.0f * 3.14159265358979323846f * i / 512);
        for (int i = 0; i < 256; i++) {
            float w0 = state->window[i], w1 = state->window[i + 256];
            state->invWindowPower[i] = 1.0f / (w0 * w0 + w1 * w1);
        }
        state->initialized = 1;
    }
    /* Two hops at a time share the transform back. */
    for (int offset = 0; offset < n; offset += 512) {
        /* With only the mix in time heard, the last hop has to leave its overlap behind. */
        bool transform = !state->mixing || state->blend > 0 || offset + 512 == n;
        for (int hop = 0; hop < 2; hop++) {
            float *inputs[2] = {left + offset + 256 * hop, right + offset + 256 * hop};
            /* Pack two real channels into one complex transform. Conjugate
             * symmetry separates their spectra without a second forward FFT. */
            for (int ch = 0; ch < 2; ch++)
                ps_carrier_input(work + ch * 512, inputs[ch], state->history[ch], state->window);
            if (!transform)
                continue;
            fft(work, lf, FFT_LOGM_LONG);
            if (!ps_carrier_spectrum(lf, lf, &half[hop], true))
                ps_carrier_apart(state, inputs, lf, rf, work, &half[hop]);
        }
        if (transform) {
            ps_pack_spectra(&half[0], &half[1], work);
            fft(work, lf, FFT_LOGM_LONG);
        }
        for (int hop = 0; hop < 2; hop++) {
            const float *l = left + offset + 256 * hop, *r = right + offset + 256 * hop;
            float *out = lf + 512 * hop;
            for (int i = 0; i < 256; i++) {
                float w0 = state->window[i], w1 = state->window[i + 256];
                out[i] = (state->overlap[i] + out[i] * (w0 / 512)) * state->invWindowPower[i];
                state->overlap[i] = out[i + 256] * (w1 / 512);
            }
            if (state->mixing)
                for (int i = 0; i < 256; i++) {
                    float original = state->gain * (state->weight * l[i] + (1 - state->weight) * r[i]);
                    out[i] = state->blend * out[i] + (1 - state->blend) * original;
                }
            /* Only now, as carrier may be left. */
            memcpy(carrier + offset + 256 * hop, out, 256 * sizeof(float));
        }
    }
}

#if FAAC_ENCODER_PS
static int ps_phase_body(const PsFrame *fd, BitStream *bs, const PsRef *ref)
{
    /* Two reserved zero bits, then the phase enable flag. */
    PutBit(bs, fd->enable_phase, 3);
    int n = 3;
    if (fd->enable_phase) {
        for (int e = 0; e < (fd->ps_num_env ? fd->ps_num_env : 1); e++) {
            const int8_t *params[2] = {e ? fd->ps_env2.ipd : fd->ipd,
                                       e ? fd->ps_env2.opd : fd->opd};
            const int8_t *prev[2] = {e     ? fd->ipd
                                  : ref ? ref->ipd
                                        : NULL,
                                  e     ? fd->opd
                                  : ref ? ref->opd
                                        : NULL};
            const PsHuffPackedEntry *df[2] = {faac_ps_huff_ipd_df_packed,
                                              faac_ps_huff_opd_df_packed};
            const PsHuffPackedEntry *dt[2] = {faac_ps_huff_ipd_dt_packed,
                                              faac_ps_huff_opd_dt_packed};
            for (int p = 0; p < 2; p++)
                n += write_ps_params(bs, params[p], prev[p],
                                     (fd->ps_band_mode ? PS_PHASE_BANDS : PS_LOW_PHASE_BANDS), 1,
                                     df[p], dt[p], 8, 0);
        }
    }
    /* The reserved bit must be zero, and the body pads to a byte boundary. */
    int tail = 1 + ((8 - ((n + 1) & 7)) & 7);
    PutBit(bs, 0, tail);
    return n + tail;
}

/* The byte count precedes the body, so it is sized by a counting pass first. */
static int ps_write_phase(const PsFrame *fd, BitStream *bs, const PsRef *ref)
{
    BitStream count;
    ps_counter(&count);
    int n = ps_phase_body(fd, &count, ref);
    int bytes = n / 8;
    int bits = (bytes >= 15 ? 12 : 4) + n;
    PutBit(bs, bytes >= 15 ? 15 : bytes, 4);
    if (bytes >= 15)
        PutBit(bs, bytes - 15, 8);
    ps_phase_body(fd, bs, ref);
    return bits;
}

/* Where the bits of one PS payload go; filled only when a caller asks (stats). */
typedef struct {
    int header, iid, icc, ext, pad;
} PsBitSplit;

static int ps_write(const PsFrame *fd, BitStream *bs, const PsRef *ref, PsBitSplit *split,
                    int force_header)
{
    /* Index 0 would mean no envelope, i.e. hold the previous image. */
    int n_env = fd->ps_num_env ? fd->ps_num_env : 1;
    /* Fine IID grid: iid_mode 3 (10 bands) or 4 (20 bands). */
    int iid_mode = 3 + fd->ps_band_mode;
    /* Extension ID and header flag; the header restates the held state only when it changed. */
    int send_header = fd->ps_send_header || force_header;
    PutBit(bs, (SBR_EXT_ID_PS << 1) | send_header, 3);
    int n = 3;
    if (send_header) {
        /* IID enable/mode, ICC enable (and mode), then the extension flag. */
        PutBit(bs, (1 << 4) | (iid_mode << 1) | fd->enable_icc, 5);
        n += 5;
        if (fd->enable_icc) {
            PutBit(bs, fd->ps_band_mode, 3);
            n += 3;
        }
        PutBit(bs, fd->ps_ext, 1);
        n += 1;
    }
    /* Fixed frame class and the envelope count. */
    PutBit(bs, n_env == 2 ? 2 : 1, 3);
    n += 3;
    if (split) split->header = n;

    for (int e = 0; e < n_env; e++)
        n += write_ps_params(bs, e ? fd->ps_env2.iid : fd->iid,
                             e     ? fd->iid
                             : ref ? ref->iid
                                       : NULL,
                             (fd->ps_band_mode ? PS_BANDS : PS_LOW_BANDS), 0,
                             faac_ps_huff_iid_df_fine_packed, faac_ps_huff_iid_dt_fine_packed,
                             PS_HUFF_IID_DF_FINE_NSYMS, PS_HUFF_IID_DF_FINE_OFFSET);
    if (split) split->iid = n - split->header;
    if (fd->enable_icc)
        for (int e = 0; e < n_env; e++)
            n += write_ps_params(bs, e ? fd->ps_env2.icc : fd->icc,
                                 e     ? fd->icc
                                 : ref ? ref->icc
                                       : NULL,
                                 (fd->ps_band_mode ? PS_BANDS : PS_LOW_BANDS), 0,
                                 faac_ps_huff_icc_df_packed, faac_ps_huff_icc_dt_packed,
                                 PS_HUFF_ICC_NSYMS, PS_HUFF_ICC_OFFSET);

    if (split) split->icc = n - split->header - split->iid;
    int ext = fd->ps_ext ? ps_write_phase(fd, bs, ref) : 0;
    if (split) split->ext = ext;
    n += ext;

    /* The extension size is byte-based, so pad the payload to a byte boundary. */
    int pad = (8 - (n & 7)) & 7;
    PutBit(bs, 0, pad);
    if (split) split->pad = pad;
    return n + pad;
}

int PsWrite(const PsFrame *fd, BitStream *bs, const PsRef *ref)
{
    return ps_write(fd, bs, ref, NULL, 0);
}
#endif

#if FAAC_PARAMETRIC
/* Configuration and carrier work run once per frame, outside the QMF kernels. */
bool PsConfigure(SBRInfo *sbr, bool active, unsigned long bitrate, int rateLimited)
{
    if (!active)
        return true;
    sbr->stereo = (SbrStereo *)AllocMemory(sizeof(*sbr->stereo));
    if (!sbr->stereo)
        return false;
    memset(sbr->stereo, 0, sizeof(*sbr->stereo));
#if FAAC_ENCODER_PS
    sbr->stereo->numEnv = rateLimited && bitrate <= PS_LOW_RATE_MAX_BITRATE ? 1 : 2;
#else
    (void)bitrate;
    (void)rateLimited;
#endif
    return true;
}

void PsMeasureCarrier(SbrStereo *stereo, float *delayed[])
{
    PsCarrier *state = &stereo->carrier;
    double l, r, cross;
    ps_stereo_energy(delayed[0], delayed[1], 2 * FRAME_LEN, &l, &r, &cross);
    state->smoothL = 0.9 * state->smoothL + l;
    state->smoothR = 0.9 * state->smoothR + r;
    state->smoothCross = 0.9 * state->smoothCross + cross;
    double rho = state->smoothCross / (sqrt(state->smoothL * state->smoothR) + 1e-20);
    state->blend = (float)fmax(0, fmin(1, (0.99 - rho) / 0.005));
    /* The time-domain carrier only matters for nearly identical channels. */
    state->mixing = state->blend < 1;
    if (state->mixing)
        state->gain = ps_downmix_gain(l, r, cross, &state->weight);
}
#endif

#if FAAC_ENCODER_PS
/* Keep dry runs and retries on the preceding access unit's reference. */
void PsWriteExtension(SBRInfo *sbr, const SbrFrameData *frame, BitStream *bs)
{
    SbrStereo *stereo = sbr->stereo;
    const PsFrame *fd = PsFrameOf(frame);
    /* Mirror the SBR envelope reference parity: dry runs and core retries
     * may overwrite the current slot but never the previous access unit. */
    const PsRef *ref = ps_usable_ref(&stereo->ref[~sbr->frameCount & 1], sbr->sendHeaderThisFrame, fd);
    BitStream count;
    ps_counter(&count);
    int psBits = ps_write(fd, &count, ref, NULL, sbr->sendHeaderThisFrame);
    int psBytes = (psBits + 7) / 8;
    PutBit(bs, 1, 1); /* bs_extended_data */
    PutBit(bs, psBytes < 15 ? psBytes : 15, 4);
    if (psBytes >= 15) PutBit(bs, psBytes - 15, 8);
    ps_write(fd, bs, ref, NULL, sbr->sendHeaderThisFrame);
    ps_capture_ref(&stereo->ref[sbr->frameCount & 1], fd);
}
#endif

#if FAAC_ENCODER_PS && defined(FAAC_STATS)
void PsCountFrame(const SBRInfo *sbr, const SbrFrameData *frame, int id_aac)
{
    const SbrStereo *stereo = sbr->stereo;
    const PsFrame *fd = PsFrameOf(frame);
    /* The PS core is a mono SCE, so the element type says nothing about PS here. */
    (void)id_aac;
    if (!PsIsActive(sbr)) return;
    const PsRef *ref = ps_usable_ref(&stereo->ref[~sbr->frameCount & 1], sbr->sendHeaderThisFrame, fd);
    g_faacStats.psFrames++;
    /* Analysis chose its quantizer against the predecessor it assumed; the writer must agree. */
    const PsRef *raw = &stereo->ref[~sbr->frameCount & 1];
    if ((ref != NULL) != fd->ps_pred_used ||
        (!sbr->sendHeaderThisFrame && raw->valid && ps_state_of(raw) != fd->ps_pred_state))
        g_faacStats.psRefMismatchFrames++;
    if (fd->ps_send_header || sbr->sendHeaderThisFrame) g_faacStats.psHeaderFrames++;
    BitStream count;
    ps_counter(&count);
    PsBitSplit split = {0};
    int payload = ps_write(fd, &count, ref, &split, sbr->sendHeaderThisFrame);
    g_faacStats.psPayloadBits += payload;
    g_faacStats.psHdrBits += split.header;
    g_faacStats.psIidBits += split.iid;
    g_faacStats.psIccBits += split.icc;
    g_faacStats.psExtBits += split.ext;
    g_faacStats.psPadBits += split.pad;
    /* bs_extended_data flag, 4-bit count, optional 8-bit escape: the SBR-side wrapper. */
    g_faacStats.psWrapBits += (payload / 8 >= 15) ? 13 : 5;
    if (fd->ps_band_mode == 0) g_faacStats.psLowBandFrames++;
    if (fd->ps_num_env == 1) g_faacStats.psOneEnvelopeFrames++;
    if (fd->enable_icc) g_faacStats.psIccFrames++;
    if (fd->enable_phase) g_faacStats.psPhaseFrames++;
}

void PsStatsPrint(void)
{
    if (g_faacStats.psRefMismatchFrames)
        fprintf(stderr, " PS Reference Skew  : %u of %u frames analyzed against a different predecessor than written\n",
                g_faacStats.psRefMismatchFrames, g_faacStats.psFrames);
    if (g_faacStats.psFrames > 0)
    {
        unsigned int psf = g_faacStats.psFrames;
        fprintf(stderr, " PS Allocation       : Payload = %.1f bits/frame | Low bands = %5.1f%% | 1 env = %5.1f%% | ICC = %5.1f%% | Phase = %5.1f%%\n",
                (double)g_faacStats.psPayloadBits / psf,
                100.0 * g_faacStats.psLowBandFrames / psf,
                100.0 * g_faacStats.psOneEnvelopeFrames / psf,
                100.0 * g_faacStats.psIccFrames / psf,
                100.0 * g_faacStats.psPhaseFrames / psf);
        fprintf(stderr, " PS Bits/frame       : hdr %.1f | iid %.1f | icc %.1f | ext %.1f | pad %.1f | wrapper %.1f | PS headers %5.1f%%\n",
                (double)g_faacStats.psHdrBits / psf, (double)g_faacStats.psIidBits / psf,
                (double)g_faacStats.psIccBits / psf, (double)g_faacStats.psExtBits / psf,
                (double)g_faacStats.psPadBits / psf, (double)g_faacStats.psWrapBits / psf,
                100.0 * g_faacStats.psHeaderFrames / psf);
    }
}
#endif
