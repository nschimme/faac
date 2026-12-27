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
#include <string.h>

#include "coder.h"
#include "filtbank.h"
#include "filtbank_tables.h"
#include "frame.h"
#include "fft.h"
#include "util.h"

void FilterBankTablesInit(void)
{
    build_filtbank_tables();
}

/* SBR analysis looks back beyond the frame of input. */
static unsigned int inputHistory(const faacEncStruct *hEncoder)
{
    if (!IsSBR(hEncoder->config.aacObjectType))
        return 0;
    return SBR_QMF_HIST_LEN + (IsPS(hEncoder->config.aacObjectType) ? PS_CARRIER_DELAY : 0);
}

int FilterBankInit(faacEncStruct* hEncoder)
{
    unsigned int channel, history = inputHistory(hEncoder);

    /* Each holds in turn a frame of input and the windowed block, both at most
     * 2*FRAME_LEN, then the spectrum with up to DATASIZE codewords behind it. */
    for (channel = 0; channel < hEncoder->numChannels; channel++) {
        float *block = (float *)AllocMemory((history + FRAME_LEN + DATASIZE) * sizeof(float));
        if (!block) return 0;
        memset(block, 0, history * sizeof(float));
        hEncoder->freqBuff[channel] = block + history;
        hEncoder->coderInfo[channel].s = (uint32_t *)(block + history + FRAME_LEN);
    }

    hEncoder->gpsyInfo.sharedWorkBuffLong = (float*)AllocMemory(SHARED_WORK_LEN * sizeof(float));
    return hEncoder->gpsyInfo.sharedWorkBuffLong != NULL;
}

void FilterBankEnd(faacEncStruct* hEncoder)
{
    unsigned int channel;

    for (channel = 0; channel < hEncoder->numChannels; channel++) {
        if (hEncoder->freqBuff[channel]) FreeMemory(hEncoder->freqBuff[channel] - inputHistory(hEncoder));
    }

    if (hEncoder->gpsyInfo.sharedWorkBuffLong) FreeMemory(hEncoder->gpsyInfo.sharedWorkBuffLong);
}

/* Four ICS window sequences, ISO/IEC 13818-7 4.3.2.4.
 * Applying sine windowing directly in vectorizable loops without indirect struct dispatch. */

static inline void ApplyWindowDirect(float * restrict dst,
                                     const float * restrict src,
                                     const float * restrict win,
                                     int len)
{
    int i;
    for (i = 0; i < len; i++) {
        dst[i] = src[i] * win[i];
    }
}

static inline void ApplyWindowReverse(float * restrict dst,
                                      const float * restrict src,
                                      const float * restrict win,
                                      int len)
{
    int i;
    for (i = 0; i < len; i++) {
        dst[i] = src[i] * win[len - 1 - i];
    }
}

static inline void CopyFlat(float * restrict dst, const float * restrict src, int len)
{
    memcpy(dst, src, len * sizeof(float));
}

static inline void ZeroFlat(float * restrict dst, int len)
{
    memset(dst, 0, len * sizeof(float));
}

/* Per-window onset gains for the quantizer's band targets: a window whose
 * first quarter is much quieter than its average starts at an attack, so its
 * group is coded finer to keep the noise from spreading ahead of the attack.
 * Energies use the first difference, so the measure follows the high-frequency
 * content where pre-echo is audible. Steady windows get 1.
 * Windows hop by half their length, so each 32-sample block's energy is
 * measured once and shared by the windows that cover it. */
static void OnsetGains(const float * restrict src, float * restrict gain)
{
    enum {
        SEG_LEN = BLOCK_LEN_SHORT / 4,
        SEGMENTS = BLOCK_LEN_SHORT * 2 / SEG_LEN,
        QUIET_SEGMENTS = 2,
        BLOCKS = (MAX_SHORT_WINDOWS + 1) * BLOCK_LEN_SHORT / SEG_LEN
    };
    /* The floor bounds the ratio at 101 and so the gain at ~10.05. */
    const float floor_ratio = 0.01f;
    /* Windows with almost no high-frequency energy have no attack to protect. */
    const float min_diff_ratio = 6.3e-4f;
    float diff_energy[BLOCKS], raw_energy[BLOCKS];
    int b, i, k;

    for (b = 0; b < BLOCKS; b++) {
        float d = 0.0f, r = 0.0f;
        for (i = b * SEG_LEN; i < (b + 1) * SEG_LEN; i++) {
            float diff = src[i] - src[i - 1];
            d += diff * diff;
            r += src[i] * src[i];
        }
        diff_energy[b] = d;
        raw_energy[b] = r;
    }

    for (k = 0; k < MAX_SHORT_WINDOWS; k++) {
        const int first = k * BLOCK_LEN_SHORT / SEG_LEN;
        float total = 0.0f, prior = 0.0f, raw = 0.0f;
        float avg, floor;

        for (b = first; b < first + SEGMENTS; b++) {
            total += diff_energy[b];
            raw += raw_energy[b];
            if (b < first + QUIET_SEGMENTS)
                prior += diff_energy[b];
        }
        avg = total / (float)SEGMENTS;
        floor = avg * floor_ratio;
        prior /= (float)QUIET_SEGMENTS;
        gain[k] = (total > 0.0f && total >= min_diff_ratio * raw && prior < avg)
            ? sqrtf((avg + floor) / (prior + floor)) : 1.0f;
    }
}

/* With quadrature, the MDST instead: the MDCT of the block played backwards,
 * with every other line negated. */
static void Transform(float *restrict data, int N, float *restrict work, bool quadrature)
{
#if FAAC_ENCODER_USAC
    if (quadrature)
        for (int i = 0; i < N / 2; i++) {
            float t = data[i];
            data[i] = data[N - 1 - i];
            data[N - 1 - i] = t;
        }
#else
    (void)quadrature;
#endif
    MDCT(data, N, work);
#if FAAC_ENCODER_USAC
    if (quadrature)
        for (int i = 0; i < N / 2; i += 2)
            data[i] = -data[i];
#endif
}

/* Left long half is windowed with the previous frame's shape and the right
 * with this frame's, as the decoder does; short slopes are always sine. */
static void WindowAndMdct(faacEncStruct* hEncoder, CoderInfo *coderInfo, int block_type, int lshape, int rshape, bool quadrature,
                          const float * restrict p_prev_data,
                          const float * restrict p_in_data,
                          float * restrict p_out_mdct)
{
    float * restrict overlapBuf = hEncoder->gpsyInfo.sharedWorkBuffLong;
    const float *winL = window_long[lshape];
    const float *winR = window_long[rshape];
    int k;

    /* Assemble the 2048-sample overlap window from the previous and
       current frame's time-domain samples. */
    memcpy(overlapBuf, p_prev_data, BLOCK_LEN_LONG*sizeof(float));
    memcpy(overlapBuf+BLOCK_LEN_LONG, p_in_data, BLOCK_LEN_LONG*sizeof(float));

    switch (block_type) {
    case ONLY_LONG_WINDOW: {
        ApplyWindowDirect(p_out_mdct, overlapBuf, winL, BLOCK_LEN_LONG);
        ApplyWindowReverse(p_out_mdct+BLOCK_LEN_LONG, overlapBuf+BLOCK_LEN_LONG, winR, BLOCK_LEN_LONG);
        Transform(p_out_mdct, 2*BLOCK_LEN_LONG, hEncoder->gpsyInfo.sharedWorkBuffLong, quadrature);
        break;
    }

    case LONG_SHORT_WINDOW: {
        ApplyWindowDirect(p_out_mdct, overlapBuf, winL, BLOCK_LEN_LONG);
        CopyFlat(p_out_mdct+BLOCK_LEN_LONG, overlapBuf+BLOCK_LEN_LONG, NFLAT_LS);
        ApplyWindowReverse(p_out_mdct+BLOCK_LEN_LONG+NFLAT_LS, overlapBuf+BLOCK_LEN_LONG+NFLAT_LS, sin_window_short, BLOCK_LEN_SHORT);
        ZeroFlat(p_out_mdct+BLOCK_LEN_LONG+NFLAT_LS+BLOCK_LEN_SHORT, NFLAT_LS);
        Transform(p_out_mdct, 2*BLOCK_LEN_LONG, hEncoder->gpsyInfo.sharedWorkBuffLong, quadrature);
        break;
    }

    case SHORT_LONG_WINDOW: {
        ZeroFlat(p_out_mdct, NFLAT_LS);
        ApplyWindowDirect(p_out_mdct+NFLAT_LS, overlapBuf+NFLAT_LS, sin_window_short, BLOCK_LEN_SHORT);
        CopyFlat(p_out_mdct+NFLAT_LS+BLOCK_LEN_SHORT, overlapBuf+NFLAT_LS+BLOCK_LEN_SHORT, NFLAT_LS);
        ApplyWindowReverse(p_out_mdct+BLOCK_LEN_LONG, overlapBuf+BLOCK_LEN_LONG, winR, BLOCK_LEN_LONG);
        Transform(p_out_mdct, 2*BLOCK_LEN_LONG, hEncoder->gpsyInfo.sharedWorkBuffLong, quadrature);
        break;
    }

    case ONLY_SHORT_WINDOW: {
        const float * restrict win = sin_window_short;
        float * restrict src = overlapBuf + NFLAT_LS;
        float * restrict dst = p_out_mdct;

        OnsetGains(src, coderInfo->temporal_gain);

        for (k = 0; k < MAX_SHORT_WINDOWS; k++) {
            ApplyWindowDirect(dst, src, win, BLOCK_LEN_SHORT);
            ApplyWindowReverse(dst+BLOCK_LEN_SHORT, src+BLOCK_LEN_SHORT, win, BLOCK_LEN_SHORT);
            Transform(dst, 2*BLOCK_LEN_SHORT, hEncoder->gpsyInfo.sharedWorkBuffLong, quadrature);

            dst += BLOCK_LEN_SHORT;
            src += BLOCK_LEN_SHORT;
        }
        break;
    }
    }
}

#if FAAC_ENCODER_USAC
/* A rising slope around the middle of a frame's half; what falls is its mirror. */
static float SpeechSlope(int i, int len)
{
    int at = i - (BLOCK_LEN_LONG - len) / 2;
    return at < 0 ? 0.0f : at >= len ? 1.0f : sinf((float)M_PI / (float)(2 * len) * ((float)at + 0.5f));
}

/* A long frame next to speech: 0 for the slope of the long window. */
static void SpeechNeighbor(faacEncStruct *hEncoder, int ch, int left, int right, int lshape, int rshape)
{
    float *out = hEncoder->freqBuff[ch];

    memcpy(out, hEncoder->audioFIFO[ch][FIFO_PAST], BLOCK_LEN_LONG * sizeof(float));
    memcpy(out + BLOCK_LEN_LONG, hEncoder->audioFIFO[ch][FIFO_CURR], BLOCK_LEN_LONG * sizeof(float));
    for (int i = 0; i < BLOCK_LEN_LONG; i++) {
        out[i] *= left ? SpeechSlope(i, left) : window_long[lshape][i];
        out[2 * BLOCK_LEN_LONG - 1 - i] *= right ? SpeechSlope(i, right) : window_long[rshape][i];
    }
    MDCT(out, 2 * BLOCK_LEN_LONG, hEncoder->gpsyInfo.sharedWorkBuffLong);
}
#endif

/* The LC core's long windows are Kaiser-Bessel-derived. A sine window's
 * sidelobes spread a loud, stationary low-frequency tone across the whole
 * spectrum as a smooth skirt. A clean source's own floor is far below it, so
 * the skirt is the loudest thing above the bass, and it can only be coded or
 * discarded: discarded, it comes back as broadband haze (and a smooth skirt is
 * what TNS fits at absurd gain). A KBD window falls off far faster, so the skirt
 * is not there. Elsewhere the two shapes trade resolution against leakage about
 * evenly, so no content test is made. The HE core keeps sine long windows: KBD
 * there costs more above 10 kHz than it saves below.
 *
 * Every channel's spectrum ends up in freqBuff. Both channels of an element
 * share one shape (common_window carries a single ics_info). Shapes follow the
 * decoder's rule: the left long half uses the previous frame's shape, the right
 * half this frame's. A frame that ends in a short slope stays sine, since short
 * windows are always sine here. */
void FilterBankElement(faacEncStruct* hEncoder, CoderInfo *coderInfo, const AACElement *el)
{
    int nch = (el->type == ID_CPE) ? 2 : 1;
    int bt = coderInfo[el->channels[0]].block_type;
    int prev = coderInfo[el->channels[0]].window_shape;
#if MAX_CHANNELS >= 6
    int shape = (el->type != ID_LFE) && !IsSBR(hEncoder->config.aacObjectType) &&
#else
    int shape = !IsSBR(hEncoder->config.aacObjectType) &&
#endif
                (bt == ONLY_LONG_WINDOW || bt == SHORT_LONG_WINDOW) ? KBD_WINDOW : SINE_WINDOW;
    int c;

#if FAAC_ENCODER_USAC
    /* only mono has a speech mode */
    const UsacSpeech *speech = hEncoder->usac ? hEncoder->usac->speech : NULL;
    if (speech && bt != ONLY_SHORT_WINDOW && (speech->before || speech->next)) {
        int ch = el->channels[0];
        SpeechNeighbor(hEncoder, ch, speech->before ? USAC_SPEECH_SLOPE : bt == SHORT_LONG_WINDOW ? BLOCK_LEN_SHORT : 0,
                       speech->next ? USAC_SPEECH_SLOPE : bt == LONG_SHORT_WINDOW ? BLOCK_LEN_SHORT : 0, prev, shape);
        /* As the format names a window with short slopes there. */
        if (speech->next)
            coderInfo[ch].block_type = LONG_SHORT_WINDOW;
        coderInfo[ch].window_shape = speech->next ? SINE_WINDOW : shape;
        return;
    }
#endif
    for (c = 0; c < nch; c++) {
        int ch = el->channels[c];

        WindowAndMdct(hEncoder, &coderInfo[ch], coderInfo[ch].block_type, prev, shape, false,
                      hEncoder->audioFIFO[ch][FIFO_PAST],
                      hEncoder->audioFIFO[ch][FIFO_CURR], hEncoder->freqBuff[ch]);
        coderInfo[ch].window_shape = shape;
    }
#if FAAC_ENCODER_USAC && MAX_CHANNELS >= 2
    if (nch == 2 && UsacLooksAtPair(hEncoder)) {
        bool phase = UsacNeedsPhase(hEncoder->freqBuff[el->channels[0]], hEncoder->freqBuff[el->channels[1]]);
        /* The windowed block fills a buffer but for its end, so half of the
         * spectrum waits at the end of each channel's. */
        enum { HALF = FRAME_LEN / 2 };
        _Static_assert(DATASIZE >= FRAME_LEN + HALF, "a buffer must hold a windowed block and half a spectrum");
        float *wait[2] = { hEncoder->freqBuff[el->channels[0]] + 2 * FRAME_LEN,
                           hEncoder->freqBuff[el->channels[1]] + 2 * FRAME_LEN };
        for (c = 0; c < nch; c++) {
            int ch = el->channels[c];
            float *mdct = hEncoder->freqBuff[ch], *mdst = mdct + FRAME_LEN;
            if (!phase) {
                memset(mdst, 0, FRAME_LEN * sizeof(float));
                continue;
            }
            for (int i = 0; i < 2; i++)
                memcpy(wait[i], mdct + i * HALF, HALF * sizeof(float));
            WindowAndMdct(hEncoder, &coderInfo[ch], coderInfo[ch].block_type, prev, shape, true,
                          hEncoder->audioFIFO[ch][FIFO_PAST], hEncoder->audioFIFO[ch][FIFO_CURR], mdct);
            memcpy(mdst, mdct, FRAME_LEN * sizeof(float));
            for (int i = 0; i < 2; i++)
                memcpy(mdct + i * HALF, wait[i], HALF * sizeof(float));
        }
    }
#endif
}

void MDCT( float * restrict data, int N, float * restrict work )
{
    const int N2 = N >> 1;
    const int N4 = N >> 2;
    const int N8 = N >> 3;
    const int logm = (N == 2 * BLOCK_LEN_LONG) ? FFT_LOGM_LONG : FFT_LOGM_SHORT;

    const fftfloat * restrict cosT = mdct_cos + FFT_TBL_OFFSET(logm);
    const fftfloat * restrict sinT = mdct_sin + FFT_TBL_OFFSET(logm);

    /* work holds N floats: the fold's complex input in the first half, the
       FFT's natural-order output in the second. */
    float * restrict xr = work;
    float * restrict xi = work + N4;
    const float * restrict yr = work + N2;
    const float * restrict yi = work + N2 + N4;

    int i;

    /* Sign pattern flips at N/8 - the real input's symmetry folds
       differently on either side of that midpoint. */
    for (i = 0; i < N8; i++) {
        int n1 = N2 - 1 - 2*i;
        int n2 = 2*i;
        float foldedRe = data[N4 + n1] + data[N + N4 - 1 - n1];
        float foldedIm = data[N4 + n2] - data[N4 - 1 - n2];

        xr[i] = foldedRe * cosT[i] + foldedIm * sinT[i];
        xi[i] = foldedIm * cosT[i] - foldedRe * sinT[i];
    }
    for (; i < N4; i++) {
        int n1 = N2 - 1 - 2*i;
        int n2 = 2*i;
        float foldedRe = data[N4 + n1] - data[N4 - 1 - n1];
        float foldedIm = data[N4 + n2] + data[N + N4 - 1 - n2];

        xr[i] = foldedRe * cosT[i] + foldedIm * sinT[i];
        xi[i] = foldedIm * cosT[i] - foldedRe * sinT[i];
    }

    fft(work, work + N2, logm);

    /* Unfold N/4 complex FFT outputs into N real coefficients, one write
       per output quarter. */
    for (i = 0; i < N4; i++) {
        int n2 = 2*i;
        float unfoldRe = 2.0f * (yr[i] * cosT[i] + yi[i] * sinT[i]);
        float unfoldIm = 2.0f * (yi[i] * cosT[i] - yr[i] * sinT[i]);

        data[n2]             = -unfoldRe;
        data[N2 - 1 - n2]    =  unfoldIm;
        data[N2 + n2]        = -unfoldIm;
        data[N - 1 - n2]     =  unfoldRe;
    }
}
