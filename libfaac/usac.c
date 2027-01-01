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

#include <limits.h>
#include <math.h>
#ifdef FAAC_STATS
#include <stdio.h>
#endif
#include <stdlib.h>
#include <string.h>

#include "frame.h"
#include "bitstream.h"
#include "channels.h"
#include "huff2.h"
#include "huffdata.h"
#include "quantize.h"
#include "sbr_internal.h"
#include "usac.h"
#include "util.h"

#if FAAC_ENCODER_USAC

/* With more bits per sample and channel than this, a core that codes the full
 * band beats SBR. At 32 kHz that is sooner, as SBR's core has frames of 64 ms.
 * Rates above 48 kHz follow the limit of 48 kHz. */
#define USAC_SBR_MAX_BITS_PER_SAMPLE 1.05f
#define USAC_SBR_MAX_BITS_MONO  1.1f
#define USAC_SBR_MAX_BITS_AT_32KHZ 0.95f
#define USAC_SBR_MEASURED_RATE  48000
/* Below 32 kHz SBR only pays at the lowest rates, where it also beats speech
 * frames. Parametric stereo adds nothing to it. */
#define USAC_SBR_MAX_BITS_BELOW_32KHZ 0.375f
#define USAC_SBR_MIN_RATE_LOW   22050
/* Above this rate (bits/s per channel) parametric stereo costs more quality
 * than the bits it frees return. */
#define USAC_PS_MAX_BITRATE     10500
/* Up to this rate short windows form three groups at most. */
#define USAC_FEW_GROUPS_BITRATE 12000
#define USAC_SBR_MAX_QUANTQUAL  75
#define USAC_SBR_MIN_SAMPLE_RATE 32000
/* Above 32 kbit/s speech frames only pay in mixed CBR, up to 40 kbit/s. */
#define USAC_SPEECH_MAX_BITRATE 32000
#define USAC_SPEECH_MIXED_MAX_BITRATE 40000

/* Between these rates a pair whose quality rate control has to press below
 * the first level gets a lower crossover, until it is back above the second.
 * There coding up to the usual crossover takes bits the rest needs more. */
#define USAC_STARVED_MIN_BITRATE 12000
#define USAC_STARVED_MAX_BITRATE 16000
#define USAC_STARVED_LOG2        3.0f
#define USAC_RECOVERED_LOG2      5.0f

/* Above those rates, mallets on bars have a flatness under the first level;
 * everything else measured stays above the second. */
#define USAC_SPARSE_LOG2         -12.6f
#define USAC_DENSE_LOG2          -11.3f
/* Where SBR would be, less than this has nothing worth coding (-38 dB). The
 * first seconds go without: high notes may still come. */
#define USAC_SPARSE_HIGH         1.6e-4f

enum { ELEMENT_SINGLE = 0, ELEMENT_PAIR = 1, ELEMENT_EXTENSION = 3 };
enum { EXTENSION_FILL = 0, EXTENSION_PREROLL = 3, EXTENSION_DRC = 4, CONFIG_EXTENSION_LOUDNESS = 2 };

/* Noise at this scalefactor stays far below one step of 16-bit output; a lower
 * one only costs more bits to reach. */
enum { SF_INAUDIBLE = 70 };

/* What becomes of a band; kept in CoderInfo.book for the pass. */
enum { BAND_SILENT, BAND_FILLED, BAND_CODED };

/* Energy, in silence energies, up to which sound is taken for the dither of a 16-bit
 * recording. Coding that in a pause takes the bits the next attack needs. */
#define DITHER_ENERGY 2.25f

void UsacCopyBits(BitStream *bs, const uint8_t *src, int count)
{
    for (; count > 0; count -= 8, src++)
        PutBit(bs, count < 8 ? *src >> (8 - count) : *src, count < 8 ? count : 8);
}

static bool has_sbr(const faacEncStruct *h) { return IsSBR(h->config.aacObjectType); }

/* Decoders cope with padding after core data, not after SBR data. */
static bool fills_last(const faacEncStruct *h) { return !has_sbr(h); }

static bool fills_first(const faacEncStruct *h)
{
    return !fills_last(h) && h->config.rateControl == RATE_CBR;
}

int UsacInit(faacEncStruct *h)
{
    faacEncConfiguration *cfg = &h->config;
    float bitsPerSample = (float)cfg->bitRate / (float)min(h->sampleRate, USAC_SBR_MEASURED_RATE);
    bool low = h->sampleRate < USAC_SBR_MIN_SAMPLE_RATE;
    float maxBits = low ? USAC_SBR_MAX_BITS_BELOW_32KHZ : h->sampleRate <= 32000 ? USAC_SBR_MAX_BITS_AT_32KHZ
        : h->numChannels == 1 ? USAC_SBR_MAX_BITS_MONO : USAC_SBR_MAX_BITS_PER_SAMPLE;
    bool sbr = FAAC_ENCODER_SBR && (!low || (cfg->bitRate && h->sampleRate >= USAC_SBR_MIN_RATE_LOW))
        && (cfg->bitRate ? bitsPerSample <= maxBits
                         : cfg->quantqual <= USAC_SBR_MAX_QUANTQUAL);
    bool ps = FAAC_PARAMETRIC && sbr && !low && h->numChannels == 2 && cfg->bitRate && cfg->bitRate <= USAC_PS_MAX_BITRATE;

    size_t size = sizeof(*h->usac) + (ps ? 1 : h->numChannels) * sizeof(h->usac->row[0]);
    h->usac = (UsacEncoder *)AllocMemory(size);
    if (!h->usac)
        return -1;
    memset(h->usac, 0, size);
    bool mixed = h->sampleRate > USAC_SPEECH_PULSE_RATE;
    unsigned long speechMax = mixed && cfg->rateControl == RATE_CBR ? USAC_SPEECH_MIXED_MAX_BITRATE : USAC_SPEECH_MAX_BITRATE;
    if (h->numChannels == 1 && !sbr && cfg->bitRate && cfg->bitRate <= speechMax && h->sampleRate >= USAC_SPEECH_MIN_RATE
        && h->sampleRate <= USAC_SPEECH_MAX_RATE) {
        UsacSpeech *speech = h->usac->speech = (UsacSpeech *)AllocMemory(sizeof(UsacSpeech));
        if (!speech)
            return -1;
        memset(speech, 0, sizeof(*speech));
        speech->attempt = (UsacSpeechAttempt *)AllocMemory((mixed ? 4 : 1) * sizeof(UsacSpeechAttempt));
        if (!speech->attempt)
            return -1;
        speech->swing = 6.0f;
        UsacSpeechInit(speech);
        speech->mixed = mixed;
        speech->shift = (int)((34 * h->sampleRate + 6400) / 12800) - 34;
    }

    /* Where rate control settles on average with SBR; the AAC curve starts
     * several times higher and spends the opening overshoot for good. */
    if (sbr && cfg->bitRate && !cfg->quantqual)
        cfg->quantqual = max((unsigned long)(1.2e-3 * (double)(cfg->bitRate * h->numChannels)), 1ul);
    cfg->aacObjectType = ps ? HE_V2 : sbr ? HE_V1 : LOW;
    /* Noise filling replaces noise substitution. */
    cfg->usePns = 0;
    return 0;
}

static void put_extension_config(BitStream *bs, int type)
{
    PutBit(bs, ELEMENT_EXTENSION, 2);
    PutBit(bs, (uint32_t)type, 4);
    PutBit(bs, 0, 4);   /* no configuration bytes */
    PutBit(bs, 0, 1);   /* no default length */
    PutBit(bs, 0, 1);   /* not fragmented */
}

#if FAAC_ENCODER_UNIDRC
static bool has_gains(const faacEncStruct *h) { return h->config.drcProfile != DRC_OFF; }

/* Good at night, in noisy places, for a limited range, at low levels and in general. */
enum { DRC_CONFIG_BYTES = 15, DRC_EFFECTS = 0x2f };

/* One gain curve for all channels. */
static void put_drc_config(BitStream *bs, uint32_t channels)
{
    PutBit(bs, ELEMENT_EXTENSION, 2);
    PutBit(bs, EXTENSION_DRC, 4);
    PutBit(bs, 15, 4);                      /* configuration bytes, escaped */
    PutBit(bs, DRC_CONFIG_BYTES - 15, 8);
    PutBit(bs, 1, 1);                       /* default length */
    PutBit(bs, USAC_GAIN_BYTES - 1, 8);
    PutBit(bs, 0, 1);                       /* not fragmented */

    uint32_t end = bs->currentBit + DRC_CONFIG_BYTES * 8;
    PutBit(bs, 0, 1);           /* sample rate not repeated */
    PutBit(bs, 0, 7);           /* downmixes */
    PutBit(bs, 0, 1);           /* no basic sets */
    PutBit(bs, 1, 3);           /* coefficients */
    PutBit(bs, 1, 6);           /* DRC sets */
    PutBit(bs, channels, 7);
    PutBit(bs, 0, 1);           /* no layout */

    PutBit(bs, 1, 4);           /* coefficients: in the stream */
    PutBit(bs, 0, 1);           /* frame size not repeated */
    PutBit(bs, 1, 6);           /* gain sets */
    PutBit(bs, 0, 2);           /* regular profile */
    PutBit(bs, 0, 1);           /* spline */
    PutBit(bs, 0, 1);           /* nodes at any time */
    PutBit(bs, 0, 1);           /* time alignment */
    PutBit(bs, 0, 1);           /* default time step */
    PutBit(bs, 1, 4);           /* bands */
    PutBit(bs, 0, 7);           /* unknown characteristic */

    PutBit(bs, 1, 6);           /* DRC set: id */
    PutBit(bs, 1, 4);           /* in the stream */
    PutBit(bs, 0, 7);           /* for the original layout */
    PutBit(bs, 0, 1);           /* and no other */
    PutBit(bs, DRC_EFFECTS, 16);
    PutBit(bs, 0, 1);           /* unknown peak */
    PutBit(bs, 1, 1);           /* target loudness: any up to 0 */
    PutBit(bs, 63, 6);
    PutBit(bs, 0, 1);           /* no lower limit */
    PutBit(bs, 0, 1);           /* depends on no other set */
    PutBit(bs, 0, 1);           /* usable alone */
    PutBit(bs, 1, 6);           /* gain set of the first channel */
    PutBit(bs, channels > 1, 1); /* repeated for the second */
    bs->currentBit = end;
}

/* Decoders reach a gain at the end of the frame after the one that brings it.
 * SBR's longer frames make the analyzer's lookahead long enough without that. */
static int frame_gain(const faacEncStruct *h)
{
    return has_sbr(h) ? h->drcInfo.gain_code : h->drcInfo.next_code;
}

static void put_gain(const faacEncStruct *h, BitStream *bs)
{
    int gain = frame_gain(h);
    if (!has_gains(h))
        return;
    /* A gain that is not repeated fades out, and some decoders give up unless
     * the first unit they see has one. */
    if (!(gain | h->usac->gain) && !UsacIndependent(h->usac)) {
        PutBit(bs, 0, 1);
        return;
    }
    PutBit(bs, 1, 1);   /* present */
    PutBit(bs, 1, 1);   /* of the default length */
    PutBit(bs, 0, 1);   /* one node */
    PutBit(bs, gain < 0, 1);
    PutBit(bs, (uint32_t)abs(gain) * 2, 8); /* eighths of a dB */
    PutBit(bs, 0, 1);   /* no extension */
    PutBit(bs, 0, 8 * USAC_GAIN_BYTES - 11);
}
#endif

/* Always present: a common decoder renders stereo SBR wrongly without a
 * configuration extension. */
static void put_loudness(const faacEncStruct *h, BitStream *bs)
{
    PutBit(bs, 1, 1);   /* configuration extensions: */
    PutBit(bs, 0, 2);   /* one */
    PutBit(bs, CONFIG_EXTENSION_LOUDNESS, 4);
#if FAAC_ENCODER_UNIDRC
    if (has_gains(h)) {
        int value = clamp_int((int)lrintf(4.0f * (h->config.drcRefLevel + 57.75f)), 0, 255);
        bool peak = h->config.samplePeak != 0.0f;
        PutBit(bs, 8, 4);       /* bytes */
        PutBit(bs, 0, 6);       /* albums */
        PutBit(bs, 1, 6);       /* programs */
        PutBit(bs, 0, 6);       /* no DRC set */
        PutBit(bs, 0, 7);       /* original layout */
        PutBit(bs, peak, 1);    /* sample peak, rounded up */
        if (peak)
            PutBit(bs, (uint32_t)((20.0f - h->config.samplePeak) * 32.0f), 12);
        PutBit(bs, 0, 1);       /* no true peak */
        PutBit(bs, 1, 4);       /* measurements */
        PutBit(bs, 1, 4);       /* program loudness */
        PutBit(bs, (uint32_t)value, 8);
        PutBit(bs, 2, 4);       /* BS.1770-4 */
        PutBit(bs, 1, 2);       /* unverified */
        PutBit(bs, 0, 1);       /* no extension */
        PutBit(bs, 0, peak ? 2 : 14);
        return;
    }
#else
    (void)h;
#endif
    PutBit(bs, 2, 4);   /* bytes */
    PutBit(bs, 0, 16);  /* nothing measured */
}

void UsacConfigure(faacEncStruct *h)
{
    UsacEncoder *u = h->usac;
    int sbr = has_sbr(h);
    BitStream bs;

    /* From 24 kHz down TNS reaches one band further than in AAC-LC. */
    if (h->sampleRateIdx >= 6)
        for (unsigned int ch = 0; ch < h->numChannels; ch++)
            h->coderInfo[ch].tnsInfo.tnsMaxBandsLong++;
    /* At a set rate even filters that promise little pay, if they leave the low
     * harmonics alone. */
    if (h->numChannels == 1 && h->config.bitRate) {
        h->coderInfo[0].tnsInfo.eager = true;
        h->coderInfo[0].tnsInfo.tnsMinBandNumberLong += 5;
    }
    /* In stereo with SBR as well, and else in all bands where frames are long
     * enough for noise to spread. */
    if (h->numChannels >= 2 && h->config.bitRate && (sbr || h->sampleRate <= 32000))
        for (unsigned int ch = 0; ch < h->numChannels; ch++) {
            h->coderInfo[ch].tnsInfo.eager = true;
            if (sbr)
                h->coderInfo[ch].tnsInfo.tnsMinBandNumberLong += 5;
        }

    QuantizeConfigureMaskUsac(&h->aacquantCfg, h->sampleRate, h->config.bitRate, h->numChannels, sbr);

    InitBitStream(&bs, u->config, sizeof(u->config));
    PutBit(&bs, sbr ? SbrContextGetFullRateIdx(h->sbrContext) : h->sampleRateIdx, 5);
    PutBit(&bs, sbr ? 3 : 1, 3);     /* 1024 lines, with or without 2:1 SBR */
    PutBit(&bs, h->numChannels, 5);
    int elements = fills_last(h) || fills_first(h) ? 3 : 2;
#if FAAC_ENCODER_UNIDRC
    elements += has_gains(h);
#endif
    PutBit(&bs, (uint32_t)elements - 1, 4);
    put_extension_config(&bs, EXTENSION_PREROLL);
#if FAAC_ENCODER_UNIDRC
    if (has_gains(h))
        put_drc_config(&bs, h->numChannels);
#endif
    if (fills_first(h))
        put_extension_config(&bs, EXTENSION_FILL);
#if FAAC_ENCODER_SBR
    if (sbr && CoreChannels(h->config.aacObjectType, h->numChannels) >= 2 && h->config.bitRate
        && h->config.bitRate < USAC_FOUR_ENVELOPES_BITRATE)
        h->sbrContext->sbrInfo->numEnvFixFix = 2;
#endif
    PutBit(&bs, h->numChannels == 2 ? ELEMENT_PAIR : ELEMENT_SINGLE, 2);
    PutBit(&bs, 1, 2);               /* no time warping, noise filling */
#if FAAC_ENCODER_SBR
    if (sbr) {
        SbrWriteUsacConfig(h->sbrContext->sbrInfo, &bs);
        if (IsPS(h->config.aacObjectType)) {
            PutBit(&bs, 1, 2);   /* one coded channel and cues */
            PutBit(&bs, 1, 3);   /* on 28 bands */
            PutBit(&bs, 0, 3);   /* fixed gain */
            PutBit(&bs, 0, 2);   /* temporal shaping */
            PutBit(&bs, 0, 2);   /* decorrelator */
            PutBit(&bs, 0, 1);   /* no high rate */
            PutBit(&bs, 1, 1);   /* phase */
            PutBit(&bs, 1, 1);   /* on a number of bands of its own */
            PutBit(&bs, 2 * USAC_PHASE_GROUPS, 5);
        } else if (h->numChannels == 2) {
            PutBit(&bs, 0, 2);       /* two coded channels */
        }
    }
#endif
    if (fills_last(h))
        put_extension_config(&bs, EXTENSION_FILL);
    put_loudness(h, &bs);
    u->configBits = (int)bs.currentBit;
}

int UsacWriteAsc(faacEncStruct *h)
{
    BitStream bs;
    InitBitStream(&bs, h->usac->asc, sizeof(h->usac->asc));
    PutBit(&bs, 31, 5);          /* object type, escaped */
    PutBit(&bs, USAC - 32, 6);
    PutBit(&bs, has_sbr(h) ? SbrContextGetFullRateIdx(h->sbrContext) : h->sampleRateIdx, 4);
    PutBit(&bs, h->numChannels, 4);
    UsacCopyBits(&bs, h->usac->config, h->usac->configBits);
    return (int)((bs.currentBit + 7) / 8);
}

static float line_energy(const CoderInfo *ci, const float *xr, int gnum, int sfb)
{
    float sum = 0.0f;
    for (int w = 0; w < ci->groups.len[gnum]; w++)
        for (int k = ci->sfb_offset[sfb]; k < ci->sfb_offset[sfb + 1]; k++)
            sum += xr[w * BLOCK_LEN_SHORT + k] * xr[w * BLOCK_LEN_SHORT + k];
    return sum;
}

/* Every group repeats all scalefactors, which a low rate cannot afford: joins
 * the neighbors whose spectra differ least. */
void UsacLimitGroups(const faacEncStruct *h, CoderInfo *ci, const float *xl, CoderInfo *cr, const float *xr)
{
    unsigned long rate = h->config.bitRate;
    int limit = !rate ? MAX_SHORT_WINDOWS : rate <= USAC_FEW_GROUPS_BITRATE ? 3 : 4;
    float energy[MAX_SHORT_WINDOWS][NSFB_SHORT];

    if (ci->groups.n <= limit)
        return;
    for (int g = 0, start = 0; g < ci->groups.n; start += ci->groups.len[g++])
        for (int b = 0; b < ci->sfbn; b++) {
            energy[g][b] = 1.0f + line_energy(ci, xl + start * BLOCK_LEN_SHORT, g, b);
            if (cr)
                energy[g][b] += line_energy(ci, xr + start * BLOCK_LEN_SHORT, g, b);
        }
    while (ci->groups.n > limit) {
        int at = 0;
        float least = HUGE_VALF;
        for (int g = 0; g + 1 < ci->groups.n; g++) {
            float change = 0.0f, lengths = fast_log2((float)ci->groups.len[g + 1] / (float)ci->groups.len[g]);
            for (int b = 0; b < ci->sfbn; b++)
                change += fabsf(fast_log2(energy[g + 1][b] / energy[g][b]) - lengths);
            if (change < least) {
                least = change;
                at = g;
            }
        }
        for (int b = 0; b < ci->sfbn; b++)
            energy[at][b] += energy[at + 1][b];
        ci->groups.len[at] += ci->groups.len[at + 1];
        ci->groups.n--;
        for (int g = at + 1; g < ci->groups.n; g++) {
            ci->groups.len[g] = ci->groups.len[g + 1];
            memcpy(energy[g], energy[g + 1], sizeof(energy[g]));
        }
    }
    if (cr)
        cr->groups = ci->groups;
}

static int limit_step(int sf, int from)
{
    return clamp_int(sf, max(from - SF_DELTA, 0), min(from + SF_DELTA, SF_MAX_ABS));
}

/* What the first planning step leaves for the second. */
typedef struct {
    /* scalefactor at which the noise carries a filled band's energy */
    float noiseSf[MAX_SCFAC_BANDS];
    int level, offset;
    bool filled;
} NoisePlan;

/* Whether peaks above four times the mean leave less than limit of a band's energy. */
static bool tonal_band(const float *xr, int windows, int lo, int width, float energy, float limit)
{
    float cut = 4.0f * energy / (float)width, rest = 0.0f;

    for (int w = 0; w < windows; w++, xr += BLOCK_LEN_SHORT)
        for (int k = lo; k < lo + width; k++)
            rest += fminf(xr[k] * xr[k], cut);
    return rest < limit * (float)windows * energy;
}

/* Decides for the current quality which bands are coded, and quantizes them
 * into s[], one int per line in window order. Returns the band limit. */
static int plan_bands(faacEncStruct *h, CoderInfo *ci, const float *xr, NoisePlan *np)
{
    const AACQuantCfg *cfg = &h->aacquantCfg;
    int *q = (int *)ci->s;
    int n = ci->sfbn, lastSf = SF_CHAIN_UNSET, groupStart = 0;
    int noiseStart = UsacNoiseStart(ci);
    unsigned long rate = h->config.bitRate;
    /* Bands asking for less of the masking target sound better as noise than
     * as a few lines. */
    const float fillBelow = 0.35f;
    /* Below the noise start a dropped band is a hole. */
    float codeFloor = 0.0f;
    if (rate && rate <= 40000 && !h->usac->rewrite) {
        /* A frame written again has to shrink, and a stream deep in debt too. */
        float credit = (float)h->rc.balance / (float)(h->rc.balanceFrames * max(h->rc.frameBudget, 1));
        codeFloor = 0.36f * fminf(fmaxf(2.0f + 2.0f * credit, 0.0f), 1.0f);
    }
    /* Above 48 kbit/s for a pair the lines are worth their bits. */
    const float tonalLimit = rate && !IsPS(h->config.aacObjectType) && (h->numChannels == 1 || rate <= 24000) ? 0.8f : 0.6f;
    const float fillGain = -0.304f; /* 0.9 of the energy, in scalefactor steps */
    int steps = 0, top = 0;
    float stepSum = 0.0f;

    np->level = 2;
    np->filled = false;
    /* Up to the last window's last band. */
    memset(q, 0, (size_t)(ci->sfb_offset[n] + (ci->block_type == ONLY_SHORT_WINDOW ? FRAME_LEN - BLOCK_LEN_SHORT : 0)) * sizeof(*q));
    ci->bandcnt = ci->groups.n * n;
    if (ci->empty)
        memset(ci->book, BAND_SILENT, (size_t)ci->bandcnt);
    for (int g = ci->empty ? ci->groups.n : 0; g < ci->groups.n; g++) {
        int len = ci->groups.len[g], base = g * n;
        const float *gxr = xr + groupStart * BLOCK_LEN_SHORT;
        float target[NSFB_LONG];
        BandEnergy be[NSFB_LONG];
        int want[NSFB_LONG];
        float silence = QuantizeGroupTargets(ci, gxr, g, groupStart, cfg, be, target);

        float onset = 1.0f;
        if (ci->block_type == ONLY_SHORT_WINDOW)
            for (int w = groupStart; w < groupStart + len; w++)
                onset = fmaxf(onset, ci->temporal_gain[w]);
        /* Noise blurs a sharp attack: half the energy does. */
        float quiet = rate && rate <= 16000 && onset >= 2.5f ? 2.0f : 0.0f;
        for (int b = 0; b < n; b++) {
            int lo = ci->sfb_offset[b], width = ci->sfb_offset[b + 1] - lo;
            float energy = be[b].sum / (float)len;
            bool dither = energy < DITHER_ENERGY * silence * (float)width;

            want[b] = INT_MIN;
            ci->book[base + b] = BAND_SILENT;
            if (b >= ci->zeroFrom || target[b] == 0.0f || energy < silence * (float)width)
                continue;
            if (lo >= noiseStart) {
                /* A joint band's sum is its masking reference. */
                float e = ci->msEl[base + b] > 0.0f ? be[b].own / (float)len : energy;
                np->noiseSf[base + b] = (float)SF_OFFSET + fillGain - quiet - (float)(np->level - 14) * (4.0f / 3.0f)
                                      + 2.0f * fast_log2(max(e, 1e-3f) / (float)width);
                ci->book[base + b] = BAND_FILLED;
                /* Tones are missed sooner than noise. */
                if (dither || target[b] < 0.4f * fillBelow
                    || (target[b] < fillBelow && !tonal_band(gxr, len, lo, width, e, tonalLimit)))
                    continue;
            } else if (dither) {
                continue;
            } else if (target[b] < codeFloor) {
                target[b] = codeFloor;
            }
            int sfac = QuantizeWantedGain(target[b], energy, width);
            if (SF_OFFSET - sfac >= SF_MIN)
                want[b] = -sfac;
        }
        QuantizeSettleGains(ci, want, n, base, lastSf, cfg->sf_nudge);
        for (int b = 0; b < n; b++) {
            if (want[b] == INT_MIN)
                continue;
            /* A joint band's peak is scaled down with its sum. Its lines need the
             * real one, or they pass the largest value a stream can hold. */
            float peak = be[b].peak_energy * (be[b].own / be[b].sum);
            if (QuantizeBand(ci, gxr, g, b, want[b], peak, lastSf,
                             q + groupStart * BLOCK_LEN_SHORT, &ci->sf[base + b])) {
                ci->book[base + b] = BAND_CODED;
                lastSf = ci->sf[base + b];
            }
        }
        for (int b = 0; b < n; b++) {
            int k = base + b;
            if (ci->book[k] != BAND_SILENT)
                top = max(top, b + 1);
            if (ci->book[k] == BAND_FILLED)
                np->filled = true;
            /* Steps between coded and filled bands choose the noise offset. */
            if (b && ci->book[k] != ci->book[k - 1] && min(ci->book[k], ci->book[k - 1]) == BAND_FILLED) {
                int f = ci->book[k] == BAND_FILLED ? k : k - 1;
                stepSum += np->noiseSf[f] - (float)ci->sf[2 * k - 1 - f];
                steps++;
            }
        }
        groupStart += len;
    }
    np->offset = steps ? clamp_int((int)lrintf(stepSum / (float)steps), -16, 15) : 0;
    /* Some decoders reject a channel without any band. */
    return max(top, 1);
}

static float step_bits(int step)
{
    return abs(step) <= SF_DELTA ? (float)book12[SF_DELTA + step].len : 1000.0f;
}

/* The candidates for a filled band: one step below what it wants, that, and
 * one above. */
enum { SF_CHOICES = 3 };

static int cheapest(const float *cost)
{
    int at = cost[1] < cost[0];
    return cost[2] < cost[at] ? 2 : at;
}

/* What one pass works with, in the encoder's shared buffer. */
typedef struct {
    NoisePlan noise[2];
    int ahead[MAX_SCFAC_BANDS];         /* the scalefactor that comes next */
    uint8_t from[MAX_SCFAC_BANDS][SF_CHOICES], run[MAX_SCFAC_BANDS];
} PassWork;
_Static_assert(sizeof(PassWork) <= SHARED_WORK_LEN * sizeof(float), "a pass must fit the shared buffer");

/* Picks the scalefactors of filled bands for the best trade of bits against
 * level error, each run of them between two coded bands by itself. */
static void settle_filled(CoderInfo *ci, int top, const NoisePlan *np, PassWork *work)
{
    const float weight = 1.5f;
    uint8_t (*from)[SF_CHOICES] = work->from, *run = work->run;
    float cost[SF_CHOICES] = {0};
    int count = 0, last = SF_CHAIN_UNSET; /* the band before, with its first choice */
    int bands = ci->groups.n * top;

    for (int at = 0, k = 0, b = 0; at <= bands; at++, k++, b++) {
        if (b == top) {
            k += ci->sfbn - top;
            b = 0;
        }
        int kind = at < bands ? ci->book[k] : BAND_CODED;
        if (kind == BAND_SILENT)
            continue;
        if (kind == BAND_CODED) {
            if (at < bands)
                for (int i = 0; i < SF_CHOICES && count; i++)
                    cost[i] += step_bits(ci->sf[k] - last - i);
            for (int state = cheapest(cost); count--; state = from[count][state])
                ci->sf[run[count]] += state;
            count = 0;
            if (at < bands)
                last = ci->sf[k];
            continue;
        }

        float want = np->noiseSf[k] - (float)np->offset, bits[2 * SF_CHOICES - 1];
        int low = (int)lrintf(want) - 1;
        for (int j = 0; j < 2 * SF_CHOICES - 1; j++)
            bits[j] = last == SF_CHAIN_UNSET ? 0.0f : step_bits(low - last + j - (SF_CHOICES - 1));
        float next[SF_CHOICES];
        for (int j = 0; j < SF_CHOICES; j++) {
            float miss = (float)(low + j) - want;
            float reach[SF_CHOICES] = { bits[j + 2], cost[1] + bits[j + 1], cost[2] + bits[j] };
            int i = 0;
            if (count) {
                reach[0] += cost[0];
                i = cheapest(reach);
            }
            next[j] = reach[i] + weight * miss * miss;
            from[count][j] = (uint8_t)i;
        }
        memcpy(cost, next, sizeof(cost));
        ci->sf[k] = last = low;
        run[count++] = (uint8_t)k;
    }
}

/* Gives every band below the limit a scalefactor. */
static void plan_scalefactors(UsacEncoder *u, CoderInfo *ci, int ch, PassWork *work)
{
    const NoisePlan *np = &work->noise[ch];
    int n = ci->sfbn, top = u->maxSfb[ch];
    int next = SF_CHAIN_UNSET, first = SF_CHAIN_UNSET, prev;
    int *ahead = work->ahead;

    u->noiseLevel[ch] = (uint8_t)(np->filled ? np->level : 0);
    u->noiseOffset[ch] = (uint8_t)(np->filled ? np->offset + 16 : 0);

    if (np->filled)
        settle_filled(ci, top, np, work);
    /* Backwards, so that a filled band knows the coded one it must lead to. */
    for (int k = ci->bandcnt - 1; k >= 0; k--) {
        ahead[k] = next;
        if (ci->book[k] == BAND_CODED)
            next = ci->sf[k];
        if (ci->book[k] != BAND_SILENT)
            first = ci->sf[k];
    }
    prev = SF_CHAIN_UNSET;
    for (int g = 0; g < ci->groups.n; g++)
        for (int b = 0; b < top; b++) {
            int k = g * n + b, sf = ci->sf[k];
            if (ci->book[k] == BAND_CODED) {
                prev = sf;
                continue;
            }
            if (ci->book[k] == BAND_SILENT) {
                if (np->filled && ci->sfb_offset[b] >= UsacNoiseStart(ci))
                    sf = SF_INAUDIBLE; /* the decoder fills this one too */
                else
                    sf = prev != SF_CHAIN_UNSET ? prev : first != SF_CHAIN_UNSET ? first : 0;
            }
            if (prev != SF_CHAIN_UNSET) {
                sf = limit_step(sf, prev);
            }
            sf = clamp_int(sf, 0, SF_MAX_ABS);
            if (ahead[k] != SF_CHAIN_UNSET)
                sf = limit_step(sf, ahead[k]);
            ci->sf[k] = prev = sf;
        }
    ci->global_gain = ci->sf[0];
}

static void put_window_info(BitStream *bs, const CoderInfo *ci, int maxSfb)
{
    PutBit(bs, (uint32_t)ci->block_type, LEN_WIN_SEQ);
    PutBit(bs, (uint32_t)ci->window_shape, LEN_WIN_SH);
    if (ci->block_type == ONLY_SHORT_WINDOW) {
        PutBit(bs, (uint32_t)maxSfb, LEN_MAX_SFBS);
        for (int g = 0; g < ci->groups.n; g++)
            for (int w = g == 0; w < ci->groups.len[g]; w++)
                PutBit(bs, w > 0, 1);
    } else {
        PutBit(bs, (uint32_t)maxSfb, LEN_MAX_SFBL);
    }
}

static void put_tns(BitStream *bs, const TnsInfo *tns)
{
    const TnsWindowData *win = &tns->windowData;
    const TnsFilterData *f = &win->tnsFilter[0];
    int res = win->coefResolution - f->coefCompress;

    PutBit(bs, 1, LEN_TNS_NFILTL);
    PutBit(bs, (uint32_t)(win->coefResolution - DEF_TNS_RES_OFFSET), LEN_TNS_COEFF_RES);
    PutBit(bs, f->length, LEN_TNS_LENGTHL);
    PutBit(bs, f->order, 4);
    PutBit(bs, f->direction, LEN_TNS_DIRECTION);
    PutBit(bs, f->coefCompress, LEN_TNS_COMPRESS);
    for (int i = 1; i <= f->order; i++)
        PutBit(bs, (uint32_t)f->index[i] & ((1u << res) - 1), res);
}

static void put_channel(UsacEncoder *u, BitStream *bs, const CoderInfo *ci, int ch, bool commonWindow)
{
    bool independent = UsacIndependent(u);
    UsacAcRow *row = &u->row[ch][~u->frame & 1];
    const int *q = (const int *)ci->s;
    int top = u->maxSfb[ch], windows = 1, lines = FRAME_LEN;

#ifdef FAAC_STATS
    g_faacStats.unit.fd++;
    g_faacStats.unit.tns += ci->tnsInfo.tnsDataPresent != 0;
    if (u->noiseLevel[ch]) {
        g_faacStats.unit.noise++;
        g_faacStats.unit.noise_bands += (unsigned)(ci->groups.n * top);
        for (int g = 0; g < ci->groups.n; g++)
            for (int b = 0; b < top; b++)
                g_faacStats.unit.filled += ci->book[g * ci->sfbn + b] == BAND_FILLED;
    }
#endif

    PutBit(bs, (uint32_t)ci->global_gain, LEN_GLOB_GAIN);
    PutBit(bs, u->noiseLevel[ch], 3);
    PutBit(bs, u->noiseOffset[ch], 5);
    if (!commonWindow)
        put_window_info(bs, ci, top);

    /* Gathered into words: one call per code costs more than the codes. */
    uint32_t word = 0;
    int last = ci->global_gain, held = 0;
    for (int g = 0; g < ci->groups.n; g++)
        for (int b = 0; b < top; b++) {
            int sf = ci->sf[g * ci->sfbn + b];
            const hcode32_t *code = &book12[SF_DELTA + sf - last];
            last = sf;
            if (!(g | b))
                continue;
            if (held + (int)code->len > 32) {
                PutBit(bs, word, held);
                held = 0;
            }
            word = word << code->len | code->data;
            held += (int)code->len;
        }
    PutBit(bs, word, held);
    if (ci->tnsInfo.tnsDataPresent)
        put_tns(bs, &ci->tnsInfo);
    /* After speech, decoders may disagree on what the coder's contexts are. */
    bool fresh = independent || (u->speech && u->speech->before);
    if (!independent)
        PutBit(bs, fresh, 1);

    if (ci->block_type == ONLY_SHORT_WINDOW) {
        windows = MAX_SHORT_WINDOWS;
        lines = BLOCK_LEN_SHORT;
    }
    *row = u->row[ch][u->frame & 1];
    for (int w = 0; w < windows; w++)
        UsacCodeSpectrum(bs, row, q + w * lines, ci->sfb_offset[top], lines, fresh && !w);

    if (u->speech && u->speech->before && !u->speech->plain) {
        PutBit(bs, 1, 1);
        UsacCopyBits(bs, u->speech->alias, u->speech->aliasBits);
    } else {
        PutBit(bs, 0, 1);
    }
}

/* Bits of the frame's last channel after its last arithmetic codeword. */
static int trailing_signs(const UsacEncoder *u, const CoderInfo *ci, int ch)
{
    const int *q = (const int *)ci->s + (ci->block_type == ONLY_SHORT_WINDOW ? FRAME_LEN - BLOCK_LEN_SHORT : 0);
    int signs = 0;
    for (int k = 0; k < ci->sfb_offset[u->maxSfb[ch]]; k++)
        signs += q[k] != 0;
    return signs;
}

/* Writes the alphas as steps from the group before, or else the pair below. */
static void put_alphas(const UsacPair *pair, const int8_t *before, BitStream *bs, const CoderInfo *ci, int pairs, bool time)
{
    int stride = (ci->sfbn + 1) / 2;

    for (int g = 0; g < ci->groups.n; g++) {
        const int8_t *a = pair->alpha + g * stride, *ref = g ? a - stride : before;
        for (int p = 0, below = 0; p < pairs; p++) {
            int v = a[p], from = time ? ref[p] : below;
            below = 0;
            if (v == USAC_ALPHA_UNUSED)
                continue;
            const hcode32_t *code = &book12[SF_DELTA + v - (from == USAC_ALPHA_UNUSED ? 0 : from)];
            PutBit(bs, code->data, code->len);
            below = v;
        }
    }
}

/* The bitstream carries the negated predictor and codes 60 minus the index, so
 * a step of alpha is a step of the index the same way. */
static void put_prediction(const UsacEncoder *u, UsacPair *pair, BitStream *bs, const CoderInfo *ci, int pairs)
{
    const UsacHistory *from = &pair->history[u->frame & 1];
    UsacHistory *to = &pair->history[~u->frame & 1];
    int stride = (ci->sfbn + 1) / 2, unused = 0;
    bool independent = UsacIndependent(u), isShort = ci->block_type == ONLY_SHORT_WINDOW, time;
    BitStream count[2];

    for (int g = 0; g < ci->groups.n; g++)
        for (int p = 0; p < pairs; p++)
            unused |= pair->alpha[g * stride + p] == USAC_ALPHA_UNUSED;
    PutBit(bs, (uint32_t)!unused, 1);
    if (unused)
        for (int g = 0; g < ci->groups.n; g++)
            for (int p = 0; p < pairs; p++)
                PutBit(bs, pair->alpha[g * stride + p] != USAC_ALPHA_UNUSED, 1);
    PutBit(bs, 0, 2); /* side from mid, real-valued */
    for (int i = 0; i < 2; i++) {
        count[i] = (BitStream){ .size = INT_MAX / 8 };
        put_alphas(pair, from->alpha, &count[i], ci, pairs, i);
    }
    /* The reference is 0 where the window kind changes, but not all decoders know. */
    time = !independent && count[1].currentBit < count[0].currentBit && isShort == from->wasShort;
    if (!independent)
        PutBit(bs, time, 1);
    put_alphas(pair, from->alpha, bs, ci, pairs, time);
    to->wasShort = isShort;
    memcpy(to->alpha, pair->alpha + (ci->groups.n - 1) * stride, (size_t)pairs);
}

/* With every pair predicted by 0, a mode of its own says so without data. */
static bool plain_mid_side(const UsacPair *pair, const CoderInfo *ci, int pairs)
{
    int stride = (ci->sfbn + 1) / 2, any = pair->msMode != USAC_MS_PREDICT;

    for (int g = 0; g < ci->groups.n; g++)
        for (int p = 0; p < pairs; p++)
            any |= pair->alpha[g * stride + p];
    return !any;
}

static void put_pair_info(UsacEncoder *u, BitStream *bs, const CoderInfo *coder, const AACElement *el)
{
    const CoderInfo *left = coder, *right = coder + 1;
    const uint8_t *maxSfb = u->maxSfb;
    UsacPair *pair = &u->pair;
    int tnsL = left->tnsInfo.tnsDataPresent, tnsR = right->tnsInfo.tnsDataPresent;

    PutBit(bs, (uint32_t)(tnsL | tnsR), 1);
    PutBit(bs, el->common_window, 1);
    if (el->common_window) {
        /* Joint bands need both channels up to the same edge anyway. */
        int bands = max(maxSfb[0], maxSfb[1]);

        put_window_info(bs, left, maxSfb[0]);
        PutBit(bs, maxSfb[0] == maxSfb[1], 1);
        if (maxSfb[0] != maxSfb[1])
            PutBit(bs, maxSfb[1], left->block_type == ONLY_SHORT_WINDOW ? LEN_MAX_SFBS : LEN_MAX_SFBL);

        int pairs = (bands + 1) / 2;
        bool plain = plain_mid_side(pair, left, pairs);
#ifdef FAAC_STATS
        for (int g = 0, stride = (left->sfbn + 1) / 2; g < left->groups.n; g++)
            for (int b = 0; b < bands; b++) {
                int k = g * stride + b / 2;
                bool joint = pair->msMode == USAC_MS_PREDICT && pair->alpha[k] != USAC_ALPHA_UNUSED;
                g_faacStats.unit.pair_bands++;
                g_faacStats.unit.predicted += joint && !plain;
                g_faacStats.unit.side_out += joint && pair->sideOut[k];
            }
#endif
        PutBit(bs, plain ? USAC_MS_ALL : (uint32_t)pair->msMode, 2);
        if (pair->msMode == USAC_MS_PREDICT && !plain)
            put_prediction(u, pair, bs, left, pairs);
    }
    if (tnsL | tnsR) {
        if (el->common_window)
            PutBit(bs, 0, 1); /* no shared filter */
        PutBit(bs, 1, 1);     /* TNS on left and right, after stereo decoding */
        PutBit(bs, (uint32_t)(tnsL & tnsR), 1);
        if (!(tnsL & tnsR))
            PutBit(bs, (uint32_t)tnsR, 1);
    }
}

/* Repeats the configuration, with no frames to roll. MP4 may list only access units with
 * this as sync samples, which are all that most players seek to. */
static void put_preroll(const UsacEncoder *u, BitStream *bs)
{
    int configBytes = (u->configBits + 7) / 8;
    bool longest = FAAC_ENCODER_UNIDRC && configBytes >= 30;
    int bits = 4 + (configBytes >= 15 ? 4 : 0) + (longest ? 8 : 0) + configBytes * 8 + 4;
    int bytes = (bits + 7) / 8;

    bool present = u->frame % USAC_CONFIG_PERIOD == 0;
    PutBit(bs, present, 1);
    if (!present)
        return;
    PutBit(bs, 0, 1);
    PutBit(bs, (uint32_t)bytes, 8);
    PutBit(bs, (uint32_t)min(configBytes, 15), 4);
    if (configBytes >= 15)
        PutBit(bs, (uint32_t)min(configBytes - 15, 15), 4);
    if (longest)
        PutBit(bs, (uint32_t)(configBytes - 30), 8);
    UsacCopyBits(bs, u->config, configBytes * 8);
    PutBit(bs, 0, 4 + bytes * 8 - bits); /* no crossfade, reserved, no frames */
}

/* A fill extension of at least `bits` bits altogether, more than 9. */
static void put_fill(BitStream *bs, int bits)
{
    int bytes = (bits - 10 + 7) / 8;
    PutBit(bs, 2, 2);
    if (bytes >= 255) {
        bytes = max(bytes - 2, 255);
        PutBit(bs, 255, 8);
        PutBit(bs, (uint32_t)(bytes - 253), 16);
    } else {
        PutBit(bs, (uint32_t)bytes, 8);
    }
    bs->currentBit += (uint32_t)bytes * 8;
}

/* The audio of a frame with its SBR data; returns the bits of that. */
static int put_audio(faacEncStruct *h, const CoderInfo *coder, BitStream *bs)
{
    UsacEncoder *u = h->usac;
    const AACElement *el = h->elements;
    int channels = el->type == ID_CPE ? 2 : 1;

    PutBit(bs, 0, channels); /* no linear prediction */
    if (channels == 2)
        put_pair_info(u, bs, coder, el);
    else
        PutBit(bs, (uint32_t)coder->tnsInfo.tnsDataPresent, 1);
    for (int ch = 0; ch < channels; ch++)
        put_channel(u, bs, &coder[ch], ch, channels == 2 && el->common_window);
    return has_sbr(h) ? SbrWriteUsacFrame(h->sbrContext, bs, channels, 0, UsacIndependent(u)) : 0;
}

static int write_frame(faacEncStruct *h, CoderInfo *coder, int channels, BitStream *bs)
{
    /* What some decoders read past the last arithmetic codeword. */
    enum { LOOKAHEAD_BITS = 24 };
    UsacEncoder *u = h->usac;
    int last = channels - 1;

    UsacHistory *to = &u->pair.history[~u->frame & 1];
    memset(to->alpha, 0, sizeof(to->alpha));
    to->wasShort = false;
#ifdef FAAC_STATS
    memset(&g_faacStats.unit, 0, sizeof(g_faacStats.unit));
#endif
    PutBit(bs, UsacIndependent(u), 1);
    put_preroll(u, bs);
#if FAAC_ENCODER_UNIDRC
    put_gain(h, bs);
#endif
    if (u->padding)
        put_fill(bs, u->padding);
    else if (fills_first(h))
        PutBit(bs, 0, 1);

    bool speech = u->speech && u->speech->now;
    h->rc.sbrBits = h->rc.stuffedBits = 0;
    if (speech) {
        PutBit(bs, 1, 1);
        UsacCopyBits(bs, u->speech->data[u->speech->slot], u->speech->bits);
        u->row[0][~u->frame & 1] = u->row[0][u->frame & 1];
    } else {
        h->rc.sbrBits = put_audio(h, coder, bs);
    }

    u->unratedBits = 0;
#if FAAC_PARAMETRIC
    if (IsPS(h->config.aacObjectType)) {
        const SBRContext *sbr = h->sbrContext;
        h->rc.sbrBits += UsacWriteCues(u, UsacCuesOf(sbr->frameFIFO[(sbr->frameHead + 1) % SBR_FRAME_FIFO]), bs);
    }
#endif
    if (fills_last(h)) {
        int need = h->rc.resMinBits - (int)bs->currentBit;
        int rated = ((int)bs->currentBit + 1 + 7) & ~7;
        int stuff = rated < h->rc.resMinBits;
        int tail = speech ? LOOKAHEAD_BITS : rated - (int)bs->currentBit + 1 + trailing_signs(u, &coder[last], last);

        if (tail < LOOKAHEAD_BITS)
            need = max(need, LOOKAHEAD_BITS);
        if (stuff || tail < LOOKAHEAD_BITS) {
            put_fill(bs, max(need, 10));
            int extra = (((int)bs->currentBit + 7) & ~7) - rated;
            if (stuff)
                h->rc.stuffedBits = extra;
            else
                u->unratedBits = extra;
        } else {
            PutBit(bs, 0, 1);
        }
    }
    u->spare = (int)(-bs->currentBit & 7);
    bs->currentBit += (uint32_t)u->spare;
    return (int)(bs->currentBit >> 3); /* also beyond the buffer, for the caller to retry */
}

int UsacEncodePass(faacEncStruct *h, CoderInfo *coder, int channels, BitStream *bs)
{
    UsacEncoder *u = h->usac;
    PassWork *work = (PassWork *)h->gpsyInfo.sharedWorkBuffLong;

    if (u->speech && u->speech->now) {
        u->idle = false;
        return write_frame(h, coder, channels, bs);
    }
    uint8_t *maxSfb = u->maxSfb;
    for (int ch = 0; ch < channels; ch++)
        maxSfb[ch] = (uint8_t)plan_bands(h, &coder[ch], h->freqBuff[ch], &work->noise[ch]);
    /* A decoder runs TNS on left and right, yet only up to the band limit of
     * the coded channel in the same place, which may be a side near zero. */
    if (channels == 2 && u->pair.msMode != USAC_MS_NONE)
        for (int ch = 0; ch < 2; ch++)
            if (coder[ch].tnsInfo.tnsDataPresent)
                maxSfb[ch] = max(maxSfb[ch], maxSfb[!ch]);
    for (int ch = 0; ch < channels; ch++)
        plan_scalefactors(u, &coder[ch], ch, work);
    u->idle = true;
    for (int ch = 0; ch < channels; ch++)
        for (int k = 0; k < coder[ch].bandcnt; k++)
            if (coder[ch].book[k] == BAND_CODED)
                u->idle = false;
    u->rewrite = true;
    int bytes = write_frame(h, coder, channels, bs);
    if (fills_first(h) && bytes > 0 && bytes * 8 < h->rc.resMinBits) {
        /* takes the place of a bit that says there is none */
        u->padding = max(h->rc.resMinBits - bytes * 8 + u->spare + 1, 10);
        InitBitStream(bs, bs->data, bs->size);
        int padded = write_frame(h, coder, channels, bs);
        u->padding = 0;
        h->rc.stuffedBits = (padded - bytes) * 8;
        bytes = padded;
    }
    return bytes;
}

#if FAAC_ENCODER_SBR
/* About 3 s, so that no single passage decides. */
enum { SMOOTHING_FRAMES = 64 };

static bool may_be_sparse(const faacEncStruct *h)
{
    return h->numChannels == 2 && has_sbr(h) && h->config.bitRate > USAC_STARVED_MAX_BITRATE
        && h->sampleRate * 2 >= SBR_TWO_REGION_MIN_RATE && h->sampleRate * 2 <= SBR_TWO_REGION_MAX_RATE;
}

void UsacLookSparse(faacEncStruct *h, const CoderInfo *ci)
{
    enum { LOW_HZ = 500, HIGH_HZ = 7000, TOP_HZ = 10000, SILENCE = 1000 };
    UsacEncoder *u = h->usac;
    const float *x = h->freqBuff[0];
    int low = (int)(LOW_HZ * 2 * FRAME_LEN / h->sampleRate), high = (int)(HIGH_HZ * 2 * FRAME_LEN / h->sampleRate);
    int top = (int)(TOP_HZ * 2 * FRAME_LEN / h->sampleRate);
    float sum = 0.0f, logs = 0.0f, above = 0.0f, lines = (float)(high - low);

    if (!may_be_sparse(h) || ci->block_type == ONLY_SHORT_WINDOW)
        return;
    for (int i = low; i < high; i++) {
        float energy = x[i] * x[i] + 1.0f;
        sum += energy;
        logs += fast_log2(energy);
    }
    if (sum < SILENCE * lines)
        return;
    for (int i = high; i < top; i++)
        above += x[i] * x[i];
    if (u->looks < SMOOTHING_FRAMES)
        u->looks++;
    u->flatness += (logs / lines - fast_log2(sum / lines) - u->flatness) / (float)u->looks;
    u->low += (sum - u->low) / (float)u->looks;
    u->high += (above - u->high) / (float)u->looks;
}

/* The frames in flight keep their layout; the change takes effect with the
 * next independent frame, where a decoder may restart SBR. */
static void move_crossover(faacEncStruct *h)
{
    UsacEncoder *u = h->usac;
    SBRInfo *sbr = h->sbrContext->sbrInfo;
    bool starved = sbr->starved, sparse = sbr->sparse;

    if (may_be_sparse(h)) {
        sparse = u->looks >= 8 && u->flatness < (sparse ? USAC_DENSE_LOG2 : USAC_SPARSE_LOG2)
            && (u->looks < SMOOTHING_FRAMES || u->high > USAC_SPARSE_HIGH * u->low);
    } else {
        float quality = fast_log2(h->aacquantCfg.quality);
        u->supply += u->frame ? (quality - u->supply) / (float)SMOOTHING_FRAMES : quality;
        starved = u->supply < (starved ? USAC_RECOVERED_LOG2 : USAC_STARVED_LOG2);
    }
    if ((u->frame + SBR_FRAME_FIFO) % USAC_INDEPENDENT_PERIOD == 0 && (starved != sbr->starved || sparse != sbr->sparse)) {
        sbr->starved = starved;
        sbr->sparse = sparse;
        SbrUpdate(sbr, h->config.bitRate * h->numChannels);
    }
    if ((u->frame + 1) % USAC_INDEPENDENT_PERIOD == 0) {
        unsigned int width = SbrNextXOverBandwidth(h->sbrContext);
        CalcBW(&width, (int)h->sampleRate, h->srInfo, &h->aacquantCfg, h->sfbOffsetShort, h->sfbOffsetLong);
    }
}
#endif

#ifdef FAAC_STATS
/* Reads the quarters' kinds off the head of a written speech frame. */
static void count_speech(const uint8_t *data)
{
    faacUsacCounts *n = &g_faacStats.unit;
    int v = data[0] & 31, span[4] = {0};

    if (v < 16) {
        for (int q = 0; q < 4; q++)
            span[q] = v >> q & 1;
    } else if (v < 24) {
        int pair = v < 20 ? 0 : 2;
        span[pair] = 2;
        span[2 - pair] = v & 1;
        span[3 - pair] = v >> 1 & 1;
    } else {
        span[0] = v == 24 ? 2 : 4;
        span[2] = v == 24 ? 2 : 0;
    }
    n->speech = 1;
    for (int q = 0; q < 4; q += span[q] ? span[q] : 1)
        if (span[q])
            n->tcx[span[q] >> 1]++;
        else
            n->acelp++;
}

static void count_unit(faacEncStruct *h)
{
    const UsacSpeech *speech = h->usac->speech;
    uint64_t *to = (uint64_t *)&g_faacStats.usac;
    const uint64_t *from = (const uint64_t *)&g_faacStats.unit;

    if (speech && speech->now)
        count_speech(speech->data[speech->slot]);
    else
        g_faacStats.unit.transform = 1;
    g_faacStats.unit.padding = (uint64_t)h->rc.stuffedBits;
    for (size_t i = 0; i < sizeof(g_faacStats.unit) / sizeof(*to); i++)
        to[i] += from[i];
#if FAAC_ENCODER_UNIDRC
    if (has_gains(h)) {
        int gain = frame_gain(h);
        if (!g_faacStats.drcFrames++)
            g_faacStats.drcMin = g_faacStats.drcMax = gain;
        g_faacStats.drcMin = min(g_faacStats.drcMin, gain);
        g_faacStats.drcMax = max(g_faacStats.drcMax, gain);
    }
#endif
}

#if FAAC_ENCODER_UNIDRC
/* BS.1770's absolute gate, then the one 10 dB under what passed it. */
static double measured_loudness(void)
{
    double gate = 0.0, sum = 0.0;
    unsigned long count = 0;

    for (int pass = 0; pass < 2; pass++) {
        sum = 0.0;
        count = 0;
        for (int i = 0; i < STATS_LOUDNESS_BINS; i++) {
            double power = pow(10.0, (STATS_LOUDNESS_FLOOR + 0.1 * (i + 0.5)) / 10.0);
            if (power > gate) {
                sum += power * g_faacStats.loudness[i];
                count += g_faacStats.loudness[i];
            }
        }
        if (!count)
            return STATS_LOUDNESS_FLOOR;
        gate = 0.1 * sum / (double)count;
    }
    return 10.0 * log10(sum / (double)count);
}
#endif

static double share(uint64_t part, uint64_t whole)
{
    return whole ? 100.0 * (double)part / (double)whole : 0.0;
}

void UsacStatsPrint(const faacEncStruct *h)
{
    const faacUsacCounts *n = &g_faacStats.usac;
    typedef unsigned long long ull;

    fprintf(stderr, " USAC Frames         : %llu transform, %llu speech\n", (ull)n->transform, (ull)n->speech);
    if (n->speech)
        fprintf(stderr, " Speech Mode         : %llu ACELP quarter frames | TCX blocks: %llu quarter, %llu half, %llu whole\n",
                (ull)n->acelp, (ull)n->tcx[0], (ull)n->tcx[1], (ull)n->tcx[2]);
    if (n->pair_bands)
        fprintf(stderr, " Stereo Prediction   : %5.1f%% predicted | %5.1f%% side left out, of %llu bands\n",
                share(n->predicted, n->pair_bands), share(n->side_out, n->pair_bands), (ull)n->pair_bands);
    fprintf(stderr, " Noise Filling       : on in %llu/%llu channel frames | %5.1f%% of their %llu bands noise-filled\n",
            (ull)n->noise, (ull)n->fd, share(n->filled, n->noise_bands), (ull)n->noise_bands);
    fprintf(stderr, " TNS                 : %5.1f%% (%llu/%llu channel frames)\n",
            share(n->tns, n->fd), (ull)n->tns, (ull)n->fd);
    if (g_faacStats.sbrInvfCount)
        fprintf(stderr, " SBR Inverse Filter  : INVF = %.2f\n",
                (double)g_faacStats.sbrInvfSum / (double)g_faacStats.sbrInvfCount);
    if (n->cues)
        fprintf(stderr, " Parametric Stereo   : %llu frames | %llu with phases | %.1f bits/frame\n",
                (ull)n->cues, (ull)n->phases, (double)n->cue_bits / (double)n->cues);
    if (h->config.rateControl == RATE_CBR)
        fprintf(stderr, " CBR Padding         : %llu bits\n", (ull)n->padding);
#if FAAC_ENCODER_UNIDRC
    if (has_gains(h))
        fprintf(stderr, " DRC                 : gain %+.2f to %+.2f dB | loudness %.2f LUFS written, %.2f measured\n",
                0.25 * g_faacStats.drcMin, 0.25 * g_faacStats.drcMax, (double)h->config.drcRefLevel,
                measured_loudness());
#endif
}
#endif

void UsacCommit(faacEncStruct *h)
{
#ifdef FAAC_STATS
    count_unit(h);
#endif
#if FAAC_ENCODER_UNIDRC
    h->usac->gain = (int8_t)frame_gain(h);
#endif
#if FAAC_ENCODER_SBR
    if (may_be_sparse(h) || (h->numChannels == 2 && has_sbr(h) && h->config.bitRate >= USAC_STARVED_MIN_BITRATE
        && h->config.bitRate <= USAC_STARVED_MAX_BITRATE))
        move_crossover(h);
#endif
    h->usac->frame++;
    h->usac->rewrite = false;
}

#endif
