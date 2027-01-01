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


/* USAC access units read back field by field: every value must be the one the
 * encoder holds, and the parse must end within a byte of the frame's end. */
#include <math.h>
#include "faac.h"
#include "frame.h"
#include "huffdata.h"
#include "quantize.h"
#include "sbr_huff_tables.h"
#include "sbr_internal.h"
#include "usac_ac_tables.h"
#include "usac_lpd.h"
#include "usac_lpd_tables.h"
#include "util.h"
#include "test_faac_pcm.h"
#include "usac/bitreader.h"
#include "usac/cues.h"

enum { FRAME_BYTES = 8192 };

typedef struct {
    int channels, sbr, ps, cbr, drc;
    int peak;       /* as written */
    int gain;       /* the last one sent */
    UsacAcRow row[MAX_CHANNELS];
    int alpha[USAC_MAX_PAIRS];
    uint32_t codeEnd; /* of the last arithmetic code */
#if FAAC_ENCODER_SBR
    int env[MAX_CHANNELS][SBR_MAX_BANDS];
    int defaults[2], layout[2]; /* start and stop frequency */
#endif
    TestCues cues;
} Parser;

static int get(BitReader *br, int n) { return n ? (int)bits_get(br, (uint32_t)n) : 0; }

static int get_escaped(BitReader *br, int n1, int n2, int n3)
{
    int v = get(br, n1), w;
    if (v < (1 << n1) - 1)
        return v;
    w = get(br, n2);
    return w < (1 << n2) - 1 || !n3 ? v + w : v + w + get(br, n3);
}

/* A difference from the scalefactor book. */
static int get_step(BitReader *br)
{
    uint32_t code = 0;
    for (int len = 1; len <= 19; len++) {
        code = code << 1 | (uint32_t)get(br, 1);
        for (int i = 0; i < 121; i++)
            if (book12[i].len == len && book12[i].data == code)
                return i - 60;
    }
    FT_REQUIRE(!"scalefactor code");
    return 0;
}

/* One regular spline gain curve for all channels, offered for any target loudness. */
static void check_drc_config(BitReader *br, const Parser *p)
{
    FT_CHECK_INT(get(br, 2), 3);
    FT_CHECK_INT(get_escaped(br, 4, 8, 16), 4);
    int bytes = get_escaped(br, 4, 8, 16);
    FT_CHECK_INT(get(br, 1), 1);
    FT_CHECK_INT(get_escaped(br, 8, 16, 0) + 1, 2);
    FT_CHECK_INT(get(br, 1), 0);
    uint32_t end = bits_get_consumed(br) + (uint32_t)bytes * 8;
    /* sample rate, downmixes, basic parts; coefficients, instructions; layout */
    FT_CHECK_INT(get(br, 9), 0);
    FT_CHECK_INT(get(br, 3), 1);
    FT_CHECK_INT(get(br, 6), 1);
    FT_CHECK_INT(get(br, 7), p->channels);
    FT_CHECK_INT(get(br, 1), 0);
    /* location, frame size, gain sets; its kind, bands, characteristic */
    FT_CHECK_INT(get(br, 4), 1);
    FT_CHECK_INT(get(br, 1), 0);
    FT_CHECK_INT(get(br, 6), 1);
    FT_CHECK_INT(get(br, 6), 0);
    FT_CHECK_INT(get(br, 4), 1);
    FT_CHECK_INT(get(br, 7), 0);
    /* set, location, downmixes, effects, peak, target range, dependence */
    FT_CHECK_INT(get(br, 6), 1);
    FT_CHECK_INT(get(br, 4), 1);
    FT_CHECK_INT(get(br, 8), 0);
    FT_CHECK_INT(get(br, 16), 0x2f);
    FT_CHECK_INT(get(br, 1), 0);
    FT_CHECK_INT(get(br, 1), 1);
    FT_CHECK_INT(get(br, 6), 63);
    FT_CHECK_INT(get(br, 1), 0);
    FT_CHECK_INT(get(br, 2), 0);
    /* channels; modifications, extensions */
    FT_CHECK_INT(get(br, 6), 1);
    FT_CHECK_INT(get(br, 1), p->channels > 1);
    if (p->channels > 1)
        FT_CHECK_INT(get(br, 5), p->channels - 2);
    FT_CHECK_INT(get(br, 3), 0);
    /* mono needs one byte less */
    FT_CHECK(end - bits_get_consumed(br) < 16);
    FT_CHECK_INT(get(br, (int)(end - bits_get_consumed(br))), 0);
}

static void check_config(BitReader *br, Parser *p, int rate, int loudness)
{
    FT_CHECK_INT(srInfo[get(br, 5)].sampling_rate, rate);
    FT_CHECK_INT(get(br, 3), p->sbr ? 3 : 1);
    FT_CHECK_INT(get(br, 5), p->channels);
    int elements = get_escaped(br, 4, 8, 16) + 1;
    /* fill comes last, but before audio that ends with SBR data */
    int audio = p->sbr && p->cbr ? 2 : 1;
    FT_CHECK_INT(elements, (p->sbr && !p->cbr ? 2 : 3) + p->drc);
    for (int e = 0; e < elements - p->drc; e++) {
        if (e == 1 && p->drc)
            check_drc_config(br, p);
        if (e < audio || e > audio) {
            FT_CHECK_INT(get(br, 2), 3);
            FT_CHECK_INT(get_escaped(br, 4, 8, 16), e ? 0 : 3);
            FT_CHECK_INT(get_escaped(br, 4, 8, 16), 0);
            FT_CHECK_INT(get(br, 2), 0);
            continue;
        }
        int kind = get(br, 2);
        FT_CHECK_INT(kind, p->channels - 1);
        FT_CHECK_INT(get(br, 2), 1);
        if (!p->sbr)
            continue;
        FT_CHECK_INT(get(br, 3), 0);
#if FAAC_ENCODER_SBR
        p->defaults[0] = get(br, 4);
        p->defaults[1] = get(br, 4);
#endif
        int extra1 = get(br, 1), extra2 = get(br, 1);
        get(br, 5 * extra1 + 6 * extra2);
        if (kind == 1)
            FT_CHECK_INT(get(br, 2), p->ps);
        if (p->ps) {
            FT_CHECK_INT(get(br, 3), 1);
            FT_CHECK_INT(get(br, 8), 0);
            FT_CHECK_INT(get(br, 2), 3);
            FT_CHECK_INT(get(br, 5), 2 * USAC_PHASE_GROUPS);
        }
    }
    FT_CHECK_INT(get(br, 1), 1);
    FT_CHECK_INT(get_escaped(br, 2, 4, 8), 0);
    FT_CHECK_INT(get_escaped(br, 4, 8, 16), 2);
    FT_CHECK_INT(get_escaped(br, 4, 8, 16), loudness >= 0 ? 8 : 2);
    if (loudness >= 0) {
        FT_CHECK_INT(get(br, 12), 1);
        FT_CHECK_INT(get(br, 13), 0);
        int peak = get(br, 1);
        FT_CHECK_INT(peak ? get(br, 12) : 0, p->peak);
        FT_CHECK_INT(get(br, 1), 0);
        FT_CHECK_INT(get(br, 8), 0x11);
        FT_CHECK_INT(get(br, 8), loudness);
        FT_CHECK_INT(get(br, 6), 2 << 2 | 1);
        FT_CHECK_INT(get(br, peak ? 3 : 15), 0);
    } else {
        FT_CHECK_INT(get(br, 16), 0);
    }
    FT_CHECK(!br->overread);
}

/* The arithmetic decoder in its plainest form, bit by bit. */
typedef struct { BitReader *br; uint32_t low, high, value; } AcDecoder;

static int ac_symbol(AcDecoder *d, const uint16_t *model)
{
    uint32_t range = d->high - d->low + 1, at = ((d->value - d->low + 1) * 16384 - 1) / range, low = d->low;
    int s = 0;
    while ((uint32_t)(model[s + 1] & 0x3fff) > at)
        s++;
    d->high = low + (range * model[s] >> 14) - 1;
    d->low = low + (range * (model[s + 1] & 0x3fffu) >> 14);
    for (;;) {
        uint32_t off;
        if (d->high < 32768) off = 0;
        else if (d->low >= 32768) off = 32768;
        else if (d->low >= 16384 && d->high < 49152) off = 16384;
        else return s;
        d->low = (d->low - off) * 2;
        d->high = (d->high - off) * 2 + 1;
        d->value = (d->value - off) * 2 + (uint32_t)get(d->br, 1);
    }
}

static int activity(const uint8_t *act, int i, int n) { return i < 0 || i >= n / 2 ? 0 : act[i]; }

/* Returns where the arithmetic code ends. */
static uint32_t read_spectrum(BitReader *br, UsacAcRow *row, int lg, int n, bool reset, int *x)
{
    uint8_t prev[512] = {0}, cur[512];
    AcDecoder d = { br, 0, 65535, 0 };

    memset(x, 0, (size_t)n * sizeof(*x));
    for (int i = 0; i < n / 2; i++) {
        prev[i] = reset || !row->lines ? 0 : row->act[i * row->lines / n];
        cur[i] = 1;
    }
    if (lg)
        d.value = (uint32_t)get(br, 16);
    for (int i = 0; i < lg / 2; i++) {
        int c1 = activity(cur, i - 1, n), c2 = activity(cur, i - 2, n), c3 = activity(cur, i - 3, n), j = 0, s;
        uint32_t ctx = (uint32_t)(activity(prev, i - 1, n) * 16 + activity(prev, i, n) * 256
                                  + activity(prev, i + 1, n) * 4096 + c1 + (i > 3 && c1 + c2 + c3 < 5) * 65536);
        while ((s = ac_symbol(&d, usac_ac_cum + 17 * (j ? ac_model_later(ctx, j) : usac_ac_run[ac_run_first(ctx)] & 63))) == 16)
            FT_REQUIRE(++j < 20);
        if (j && !s)
            break;
        int a = s & 3, b = s >> 2;
        while (j--) {
            s = ac_symbol(&d, usac_ac_cum + USAC_AC_REF + 4 * (!a ? 1 : !b ? 0 : 2));
            a = 2 * a + (s & 1);
            b = 2 * b + (s >> 1);
        }
        x[2 * i] = a;
        x[2 * i + 1] = b;
        cur[i] = (uint8_t)min(a + b + 1, 15);
    }
    row->lines = (uint16_t)n;
    memcpy(row->act, cur, (size_t)(n / 2));
    if (!lg)
        return bits_get_consumed(br);
    /* the coder has read 14 bits ahead */
    uint32_t at = bits_get_consumed(br) - 14;
    FT_CHECK(!br->overread);
    br->byte_pos = at >> 3;
    br->bit_pos = at & 7;
    for (int i = 0; i < lg; i++)
        if (x[i] && !get(br, 1))
            x[i] = -x[i];
    return at;
}

static void check_window(BitReader *br, const CoderInfo *ci, int maxSfb)
{
    FT_CHECK_INT(get(br, 2), ci->block_type);
    FT_CHECK_INT(get(br, 1), ci->window_shape);
    if (ci->block_type != ONLY_SHORT_WINDOW) {
        FT_CHECK_INT(get(br, 6), maxSfb);
        return;
    }
    FT_CHECK_INT(get(br, 4), maxSfb);
    int groups = 1, len = 1;
    for (int w = 1; w < 8; w++) {
        if (get(br, 1)) {
            len++;
            continue;
        }
        FT_CHECK_INT(ci->groups.len[groups - 1], len);
        groups++;
        len = 1;
    }
    FT_CHECK_INT(ci->groups.len[groups - 1], len);
    FT_CHECK_INT(ci->groups.n, groups);
}

static void check_tns(BitReader *br, const TnsInfo *tns)
{
    const TnsWindowData *w = &tns->windowData;
    const TnsFilterData *f = &w->tnsFilter[0];
    FT_CHECK_INT(get(br, 2), 1);
    FT_CHECK_INT(get(br, 1) + 3, w->coefResolution);
    FT_CHECK_INT(get(br, 6), f->length);
    FT_CHECK_INT(get(br, 4), f->order);
    FT_CHECK_INT(get(br, 1), f->direction);
    FT_CHECK_INT(get(br, 1), f->coefCompress);
    int bits = w->coefResolution - f->coefCompress;
    for (int i = 1; i <= f->order; i++) {
        int v = get(br, bits);
        FT_CHECK_INT(v >= 1 << (bits - 1) ? v - (1 << bits) : v, f->index[i]);
    }
}

static int plain_frames;

static void check_bits(BitReader *br, const uint8_t *want, int count)
{
    for (int i = 0; i < count; i++)
        FT_CHECK_INT(get(br, 1), want[i / 8] >> (7 - i % 8) & 1);
}

static void check_channel(Parser *p, BitReader *br, const faacEncStruct *h, int ch, bool common, bool independent)
{
    const UsacEncoder *u = h->usac;
    const CoderInfo *ci = &h->coderInfo[ch];
    int sf = get(br, 8), top = u->maxSfb[ch], x[FRAME_LEN];

    FT_CHECK_INT(get(br, 3), u->noiseLevel[ch]);
    FT_CHECK_INT(get(br, 5), u->noiseOffset[ch]);
    if (!common)
        check_window(br, ci, top);
    for (int g = 0; g < ci->groups.n; g++)
        for (int b = 0; b < top; b++) {
            if (g | b)
                sf += get_step(br);
            FT_CHECK_INT(sf, ci->sf[g * ci->sfbn + b]);
        }
    if (ci->tnsInfo.tnsDataPresent)
        check_tns(br, &ci->tnsInfo);
    bool after = u->speech && u->speech->before, fresh = independent || after;
    if (!independent)
        FT_CHECK_INT(get(br, 1), after);
    int windows = ci->block_type == ONLY_SHORT_WINDOW ? 8 : 1, n = FRAME_LEN / windows;
    for (int w = 0; w < windows; w++)
        p->codeEnd = read_spectrum(br, &p->row[ch], ci->sfb_offset[top], n, fresh && !w, x + w * n);
    /* the encoder leaves lines above the last band undefined */
    for (int w = 0; w < windows; w++)
        FT_CHECK_MEM(x + w * n, ci->s + w * n, (size_t)ci->sfb_offset[top] * sizeof(*x));
    bool corrected = after && !u->speech->plain;
    FT_CHECK_INT(get(br, 1), corrected);
    if (corrected)
        check_bits(br, u->speech->alias, u->speech->aliasBits);
}

static void check_pair_info(Parser *p, BitReader *br, const faacEncStruct *h, const AACElement *el, bool independent)
{
    const UsacPair *u = &h->usac->pair;
    const uint8_t *top = &h->usac->maxSfb[el->channels[0]];
    const CoderInfo *l = &h->coderInfo[el->channels[0]], *r = &h->coderInfo[el->channels[1]];
    int *alpha = p->alpha;
    int bands = max(top[0], top[1]), stride = (l->sfbn + 1) / 2, mode = 0;
    int tns = get(br, 1);

    FT_CHECK_INT(tns, l->tnsInfo.tnsDataPresent | r->tnsInfo.tnsDataPresent);
    FT_CHECK_INT(get(br, 1), el->common_window);
    if (el->common_window) {
        check_window(br, l, top[0]);
        FT_CHECK_INT(get(br, 1) ? top[0] : get(br, l->block_type == ONLY_SHORT_WINDOW ? 4 : 6), top[1]);
        mode = get(br, 2);
        bool plain = u->msMode == USAC_MS_PREDICT;
        for (int g = 0; g < l->groups.n; g++)
            for (int b = 0; b < (bands + 1) / 2; b++)
                plain = plain && !u->alpha[g * stride + b];
        FT_CHECK_INT(mode, plain ? USAC_MS_ALL : u->msMode);
        plain_frames += plain;
    }
    if (mode == 3) {
        int used[MAX_SHORT_WINDOWS * USAC_MAX_PAIRS] = {0}, pairs = (bands + 1) / 2, all = get(br, 1);
        for (int i = 0; i < l->groups.n * pairs; i++)
            used[i] = all ? 1 : get(br, 1);
        FT_CHECK_INT(get(br, 2), 0);
        int time = independent ? 0 : get(br, 1);
        for (int g = 0; g < l->groups.n; g++)
            for (int b = 0, below = 0; b < pairs; b++) {
                int want = u->alpha[g * stride + b], v = 0;
                FT_CHECK_INT(used[g * pairs + b], want != USAC_ALPHA_UNUSED);
                /* the stream carries the predictor negated */
                if (used[g * pairs + b]) {
                    v = (time ? alpha[b] : below) - get_step(br);
                    FT_CHECK_INT(-v, want);
                }
                below = alpha[b] = v;
            }
        for (int b = pairs; b < USAC_MAX_PAIRS; b++)
            alpha[b] = 0;
    } else {
        memset(alpha, 0, sizeof(p->alpha));
    }
    if (!tns)
        return;
    if (el->common_window)
        FT_CHECK_INT(get(br, 1), 0);
    FT_CHECK_INT(get(br, 1), 1);
    int both = get(br, 1), second = both ? 1 : get(br, 1);
    FT_CHECK_INT(l->tnsInfo.tnsDataPresent, both || !second);
    FT_CHECK_INT(r->tnsInfo.tnsDataPresent, second);
}

#if FAAC_ENCODER_SBR
static int get_delta(BitReader *br, int balance, int amp, int time)
{
    static const int offset[2][2] = {{0, 134}, {210, 272}}, lav[2][2] = {{60, 31}, {24, 12}};
    int range = time ? 6 : lav[balance][amp];
    const uint16_t *tab = sbr_env_codes + offset[balance][amp] + time * (2 * lav[balance][amp] + 1);
    uint32_t code = 0;
    for (int len = 1; len <= 20; len++) {
        code = code << 1 | (uint32_t)get(br, 1);
        for (int i = 0; i <= 2 * range; i++)
            if ((tab[i] & 31) == len && (((tab[i] >> 5) | ~63u) & ((1u << len) - 1)) == code)
                return i - range;
    }
    FT_REQUIRE(!"envelope code");
    return 0;
}

/* A starved pair changes its crossover, and changes back. */
static int layouts;

static void check_sbr(Parser *p, BitReader *br, const faacEncStruct *h, int ch0, int channels, bool independent)
{
    const SBRContext *ctx = h->sbrContext;
    const SBRInfo *sbr = ctx->sbrInfo;
    const SbrFrameData *fd = ctx->frameFIFO[(ctx->frameHead + 1) % SBR_FRAME_FIFO];
    int amp = fd->eff_amp_res, coupled = 0, dir[2][SBR_MAX_ENVELOPES], noise[2][2];
    int envelopes = fd->numEnvelopes, floors = envelopes > 1 ? 2 : 1;
    static const int start_bits[2][2] = {{7, 6}, {6, 5}};

    if (!independent) {
        FT_CHECK_INT(get(br, 1), 0);
    } else {
        FT_CHECK_INT(get(br, 1), SBR_AMP_RES);
        FT_CHECK_INT(get(br, 4), SBR_XOVER_BAND);
        FT_CHECK_INT(get(br, 1), 0);
        int before = p->layout[0], usual = get(br, 1);
        FT_CHECK_INT(usual, !fd->startFreq);
        p->layout[0] = usual ? p->defaults[0] : get(br, 4);
        p->layout[1] = usual ? p->defaults[1] : get(br, 4);
        if (!usual) {
            FT_CHECK_INT(p->layout[0], fd->startFreq);
            FT_CHECK_INT(get(br, 2), 3);
            FT_CHECK_INT(get(br, 2), sbr->bs_freq_scale);
            FT_CHECK_INT(get(br, 3), sbr->bs_alter_scale << 2);
            FT_CHECK_INT(get(br, 6), 0x2f);
        }
        FT_CHECK_INT(p->layout[1], fd->stopFreq);
        layouts += h->usac->frame > 1 && before != p->layout[0];
    }
    /* The core reaches up to where the frame's envelopes start. */
    FT_CHECK(h->aacquantCfg.max_l >= 32 * fd->kx || h->usac->frame % USAC_INDEPENDENT_PERIOD == 0);
    if (channels == 2)
        coupled = get(br, 1);
    for (int ch = 0; ch < channels >> coupled; ch++) {
        int kind = get(br, 2);
        FT_CHECK_INT(kind, fd->frameClass);
        if (kind == SBR_FRAME_CLASS_VARFIX) {
            FT_CHECK_INT(get(br, 2), fd->tEnv[0]);
            FT_CHECK_INT(get(br, 2) + 1, envelopes);
            for (int e = 0; e + 1 < envelopes; e++)
                FT_CHECK_INT(2 * get(br, 2) + 2, fd->tEnv[e + 1] - fd->tEnv[e]);
            get(br, envelopes > 3 ? 3 : 2);
            for (int e = 0; e < envelopes; e++)
                FT_CHECK_INT(get(br, 1), SBR_FREQ_RES_HIGH);
        } else {
            FT_CHECK_INT(1 << get(br, 2), envelopes);
            FT_CHECK_INT(get(br, 1), SBR_FREQ_RES_HIGH);
        }
    }
    for (int ch = 0; ch < channels; ch++) {
        for (int e = 0; e < envelopes; e++)
            dir[ch][e] = independent && !e ? 0 : get(br, 1);
        for (int e = 0; e < floors; e++)
            noise[ch][e] = independent && !e ? 0 : get(br, 1);
    }
    for (int ch = 0; ch < channels >> coupled; ch++)
        FT_CHECK_INT(get(br, 2), SBR_INVF_MODE_RICH);
    for (int k = 0; k < 2 * channels; k++) {
        int ch = coupled ? k >> 1 : channels == 2 ? k & 1 : 0;
        int is_noise = coupled ? k & 1 : k >> (channels - 1), balance = coupled & ch;
        const SbrEnvData *want = coupled ? &sbr->cpl[ch] : &fd->ch[ch0 + ch];
        /* of several pairs only the last leaves its joint levels */
        bool known = !coupled || p->channels <= 4;
        if (is_noise) {
            for (int e = 0; e < floors; e++)
                FT_CHECK_INT(noise[ch][e] ? get(br, 1) : get(br, 5), noise[ch][e] ? 0 : balance ? 6 : SBR_NOISE_LEVEL_DEFAULT);
            continue;
        }
        int before[SBR_MAX_BANDS];
        for (int e = 0; e < envelopes; e++)
            for (int b = 0; b < fd->numBands; b++) {
                int *v = p->env[ch0 + ch];
                if (dir[ch][e])
                    v[b] += get_delta(br, balance, amp, 1);
                else
                    v[b] = b ? v[b - 1] + get_delta(br, balance, amp, 0) : get(br, start_bits[balance][amp]);
                FT_CHECK(!known || v[b] == want->envData[e][b]);
                if (balance) {
                    int pan = amp ? 12 : 24, d = fd->ch[ch0].envData[e][b] - fd->ch[ch0 + 1].envData[e][b];
                    d = clamp_int(pan + d, 0, 2 * pan);
                    FT_CHECK(abs(2 * v[b] - d) <= 1);
                    /* of two balances as close, the one from before */
                    if ((d & 1) && e)
                        FT_CHECK(v[b] == d >> 1 || before[b] != d >> 1);
                    before[b] = v[b];
                }
            }
    }
    FT_CHECK_INT(get(br, channels), 0);
#if FAAC_PARAMETRIC
    if (p->ps) {
        const UsacCues *given = UsacCuesOf(fd);
        TestCues *cues = &p->cues;
        int any = 0;
        uint32_t bits = test_read_cues(cues, br->buffer, br->len, bits_get_consumed(br), 2 * USAC_PHASE_GROUPS, independent);
        FT_REQUIRE(bits);
        bits_skip(br, bits);
        for (int b = 0; b < 28; b++) {
            int phase = b < 2 * USAC_PHASE_GROUPS ? given->phase[b / 2] : 0;
            any |= phase;
            FT_CHECK_INT(cues->cld[b], given->cld[b / 2]);
            FT_CHECK_INT(cues->icc[b], given->coherence[b / 2]);
            FT_CHECK_INT(cues->ipd[b], 2 * phase);
        }
        FT_CHECK_INT(cues->has_ipd, any != 0);
    }
#endif
}
#endif

static void check_fill(BitReader *br)
{
    if (!get(br, 1))
        return;
    FT_CHECK_INT(get(br, 1), 0);
    int bytes = get(br, 8);
    if (bytes == 255)
        bytes += get(br, 16) - 2;
    for (int i = 0; i < bytes; i++)
        FT_CHECK_INT(get(br, 8), 0);
}

/* The analyzer's gain, in two bytes behind flags; without one the last gain fades out. */
static void check_gain(Parser *p, BitReader *br, const faacEncStruct *h, bool independent)
{
#if FAAC_ENCODER_UNIDRC
    int gain = p->sbr ? h->drcInfo.gain_code : h->drcInfo.next_code, last = p->gain;

    p->gain = gain;
    FT_CHECK_INT(get(br, 1), gain || last || independent);
    if (!(gain || last || independent))
        return;
    FT_CHECK_INT(get(br, 1), 1);
    FT_CHECK_INT(get(br, 1), 0);
    FT_CHECK_INT(get(br, 1), gain < 0);
    FT_CHECK_INT(get(br, 8), 2 * abs(gain));
    FT_CHECK_INT(get(br, 6), 0);
#else
    (void)p, (void)br, (void)h, (void)independent;
#endif
}

static void check_frame(Parser *p, const faacEncStruct *h, const uint8_t *data, uint32_t len)
{
    const UsacEncoder *u = h->usac;
    bool independent = (u->frame - 1) % 32 == 0;
    BitReader br;

    bits_init(&br, data, len);
    FT_CHECK_INT(get(&br, 1), independent);
    int preroll = get(&br, 1);
    FT_CHECK_INT(preroll, (u->frame - 1) % USAC_CONFIG_PERIOD == 0);
    if (preroll) {
        FT_CHECK_INT(get(&br, 1), 0);
        int bytes = get(&br, 8);
        uint32_t end = bits_get_consumed(&br) + (uint32_t)bytes * 8;
        FT_CHECK_INT(get_escaped(&br, 4, 4, 8), (u->configBits + 7) / 8);
        for (int i = 0; i < (u->configBits + 7) / 8; i++)
            FT_CHECK_INT(get(&br, 8), u->config[i]);
        FT_CHECK_INT(get(&br, 4), 0);
        FT_CHECK(end - bits_get_consumed(&br) < 8);
        FT_CHECK_INT(get(&br, (int)(end - bits_get_consumed(&br))), 0);
    }
    if (p->drc)
        check_gain(p, &br, h, independent);
    if (p->sbr && p->cbr)
        check_fill(&br);
    bool speech = u->speech && u->speech->now;
    if (speech) {
        FT_CHECK_INT(get(&br, 1), 1);
        check_bits(&br, u->speech->data[u->speech->slot], u->speech->bits);
    }
    else {
        const AACElement *el = &h->elements[0];
        int count = el->type == ID_CPE ? 2 : 1;

        FT_CHECK_INT(get(&br, count), 0);
        if (count == 2)
            check_pair_info(p, &br, h, el, independent);
        else
            FT_CHECK_INT(get(&br, 1), h->coderInfo[0].tnsInfo.tnsDataPresent);
        for (int ch = 0; ch < count; ch++)
            check_channel(p, &br, h, ch, count == 2 && el->common_window, independent);
#if FAAC_ENCODER_SBR
        if (p->sbr)
            check_sbr(p, &br, h, 0, count, independent);
#endif
    }
    /* Some decoders read on, and refuse a frame that ends too soon. */
    if (!p->sbr && !speech)
        FT_CHECK(len * 8 - p->codeEnd >= 24);
    if (!p->sbr)
        check_fill(&br);
    FT_CHECK(!br.overread);
    uint32_t used = bits_get_consumed(&br);
    FT_CHECK_INT((used + 7) / 8, len);
    if (used < len * 8)
        FT_CHECK_INT(get(&br, (int)(len * 8 - used)), 0);
}

/* Writes the sent frame once more, after one at another quality. */
static int rewrites;
static void check_rewrite(faacEncStruct *h, const RateControl *rc, float quality, int gain, const uint8_t *sent, uint32_t len)
{
    static uint8_t again[FRAME_BYTES];
    RateControl after = h->rc;
    float next = h->aacquantCfg.quality;
    int channels = IsPS(h->config.aacObjectType) ? 1 : (int)h->numChannels;
    BitStream bs;

    h->usac->frame--;
#if FAAC_ENCODER_UNIDRC
    h->usac->gain = (int8_t)gain;
#else
    (void)gain;
#endif
    for (int pass = 0; pass < 2; pass++) {
        h->rc = *rc;
        h->rc.resMinBits = after.resMinBits;
        h->aacquantCfg.quality = pass ? quality : 3.0f * quality;
        h->usac->rewrite = false;
        /* as the retry loop of the encoder leaves them */
        for (int ch = 0; ch < channels; ch++)
            memset(h->coderInfo[ch].sf, 0, sizeof(h->coderInfo[ch].sf));
        InitBitStream(&bs, again, sizeof(again));
        int bytes = UsacEncodePass(h, h->coderInfo, channels, &bs);
        FT_CHECK(bytes > 0);
        /* one above the limit was sent at a lower quality */
        if (pass && bytes <= channels * AAC_MAX_BITS_PER_CH / 8) {
            rewrites++;
            FT_CHECK_INT(bytes, len);
            FT_CHECK_MEM(again, sent, len);
        }
    }
    UsacCommit(h);
    h->rc = after;
    h->aacquantCfg.quality = next;
}

typedef struct {
    int rate, channels, kbps;
    enum faac_rate_control rc;
    int peak;
    enum faac_drc_profile drc;
    float loudness, sample_peak;    /* 0: the default */
} Mode;

static int encode_checked(const Mode *m, const int16_t *pcm, uint32_t frames, bool rewrite)
{
    if (m->channels > MAX_CHANNELS)
        return 0;
    int speech_frames = 0;
    static uint8_t out[FRAME_BYTES * 2];
    faac_params par;
    faac_encoder *enc = NULL;
    faac_encoder_info info = { .struct_size = sizeof(info) };
    const uint8_t *asc = NULL;
    uint32_t asc_len = 0;
    Parser p = {0};

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = (uint32_t)m->rate;
    par.channels = (uint32_t)m->channels;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.rate_control = m->rc;
    if (m->rc == FAAC_RC_VBR)
        par.quality = (uint32_t)m->kbps;    /* takes the place of a rate */
    else
        par.bit_rate = (uint32_t)m->kbps * 1000;
    par.peak_bit_rate = (uint32_t)m->peak * 1000;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_16BIT;
    par.drc_profile = m->drc;
    if (m->loudness != 0.0f) {
        par.drc_ref_level = m->loudness;
        par.sample_peak = m->sample_peak;
    }
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
    FT_CHECK_INT(info.object_type, FAAC_OBJ_XHE_AAC);
    faacEncStruct *h = (faacEncStruct *)enc;
    p.channels = m->channels;
    p.sbr = IsSBR(h->config.aacObjectType);
    p.ps = IsPS(h->config.aacObjectType);
    p.cbr = m->rc == FAAC_RC_CBR;
    p.drc = info.drc_profile != FAAC_DRC_OFF;

    FT_REQUIRE(faac_encoder_asc(enc, &asc, &asc_len) == FAAC_OK);
    BitReader br;
    bits_init(&br, asc, asc_len);
    FT_CHECK_INT(get(&br, 11), 31 << 6 | (42 - 32));
    FT_CHECK_INT(srInfo[get(&br, 4)].sampling_rate, m->rate);
    FT_CHECK_INT(get(&br, 4), m->channels);
    int loudness = p.drc ? (int)lrintf(4.0f * (par.drc_ref_level + 57.75f)) : -1;
    p.peak = m->sample_peak != 0.0f ? (int)floorf(32.0f * (20.0f - m->sample_peak)) : 0;
    FT_CHECK_INT(info.drc_profile, FAAC_ENCODER_UNIDRC ? m->drc : FAAC_DRC_OFF);
    check_config(&br, &p, m->rate, loudness);
    FT_CHECK_INT((bits_get_consumed(&br) + 7) / 8, asc_len);
    FT_CHECK_INT(info.asc_size, asc_len <= sizeof(info.asc) ? asc_len : 0);

    /* SBR starts with a sample of its own. Leaving nothing over keeps the spectrum
     * for check_rewrite, where the next input would go. */
    uint32_t n = info.frame_samples - p.sbr;
    for (uint32_t done = 0, got = 0; ; done += n, n = info.frame_samples) {
        n = done >= frames ? 0 : min(frames - done, n);
        RateControl rc = h->rc;
        float quality = h->aacquantCfg.quality;
        FT_REQUIRE(faac_encoder_encode(enc, n ? pcm + (size_t)done * (size_t)m->channels : NULL, n * (uint32_t)m->channels,
                                       out, sizeof(out), &got) == FAAC_OK);
        if (!got && !n)
            break;
        if (!got)
            continue;
        int last = p.gain;
        check_frame(&p, h, out, got);
        if (h->usac->speech && h->usac->speech->now)
            speech_frames++;
        /* a reservoir makes the encoder itself write some again, smaller */
        if (rewrite && m->rc != FAAC_RC_CBR && h->usac->frame % 7 < 2)
            check_rewrite(h, &rc, quality, last, out, got);
        if (ft_failures)
            break;
    }
    if (ft_failures)
        fprintf(stderr, "%d Hz, %d channels, %d kbit/s, frame %u\n", m->rate, m->channels, m->kbps, h->usac->frame - 1);
    FT_REQUIRE(!ft_failures);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    return speech_frames;
}

/* Bytes for 40 frames of noise, once the encoder has settled. */
static uint32_t noise_bytes(int steps)
{
    static uint8_t out[FRAME_BYTES * 2];
    faac_params par;
    faac_encoder *enc = NULL;
    faac_encoder_info info = { .struct_size = sizeof(info) };
    int16_t pcm[FRAME_LEN * 2];
    uint32_t rng = 3, bytes = 0, got = 0;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 48000;
    par.channels = 1;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.rate_control = FAAC_RC_VBR;
    par.quality = 100;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_16BIT;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
    FT_REQUIRE(info.frame_samples <= FRAME_LEN * 2);
    for (int frame = 0; frame < 50; frame++) {
        for (uint32_t k = 0; k < info.frame_samples; k++)
            pcm[k] = (int16_t)(steps * ((int)(ft_rand(&rng) % 8 == 0) - (int)(ft_rand(&rng) % 8 == 0)));
        // cppcheck-suppress uninitvar
        FT_REQUIRE(faac_encoder_encode(enc, pcm, info.frame_samples, out, sizeof(out), &got) == FAAC_OK);
        if (frame >= 10)
            bytes += got;
    }
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    return bytes;
}

/* The dither of a silent recording is left to the decoder's noise; sound a little
 * above it is not. */
static void test_dither(void)
{
    uint32_t dither = noise_bytes(1), quiet = noise_bytes(4);

    FT_CHECK(quiet > 4 * dither);
}

#if FAAC_ENCODER_SBR
/* The slot of the stream where the first short envelope starts, or -1. A burst
 * starts at sample start, or never. */
static int attack_slot(int start)
{
    static uint8_t out[FRAME_BYTES * 2];
    faac_params par;
    faac_encoder *enc = NULL;
    faac_encoder_info info = { .struct_size = sizeof(info) };
    static int16_t pcm[FRAME_LEN * 2];
    uint32_t rng = 5, got = 0;
    int slot = -1, seen = 0;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 48000;
    par.channels = 1;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.rate_control = FAAC_RC_CBR;
    par.bit_rate = 24000;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_16BIT;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
    FT_REQUIRE(info.frame_samples == FRAME_LEN * 2);
    const SBRContext *sbr = ((faacEncStruct *)enc)->sbrContext;
    for (int frame = 0; frame < 16; frame++) {
        for (int k = 0; k < FRAME_LEN * 2; k++) {
            int at = frame * FRAME_LEN * 2 + k;
            int level = start && at >= start && at < start + 600 ? 12000 : 100;
            pcm[k] = (int16_t)((int)(ft_rand(&rng) % (uint32_t)(2 * level + 1)) - level);
        }
        FT_REQUIRE(faac_encoder_encode(enc, pcm, info.frame_samples, out, sizeof(out), &got) == FAAC_OK);
        const SbrFrameData *fd = sbr->frameFIFO[sbr->frameHead];
        if (frame < 4 || fd->frameClass != SBR_FRAME_CLASS_VARFIX)
            continue;
        seen++;
        /* the first border may only bridge the way to a late attack */
        for (int e = 1; e <= 2; e++)
            if (fd->tEnv[e + 1] - fd->tEnv[e] == 2)
                slot = frame * SBR_NUM_TIME_SLOTS + fd->tEnv[e];
    }
    FT_CHECK(seen <= 1);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    return slot;
}

/* Envelopes start with an attack wherever it falls, and stay even without one. */
static void test_attack_grid(void)
{
    enum { SLOT = FRAME_LEN * 2 / SBR_NUM_TIME_SLOTS, FIRST = 8 * FRAME_LEN * 2 };
    int delay = attack_slot(FIRST + 8 * SLOT) - (FIRST / SLOT + 8);

    FT_CHECK_INT(attack_slot(0), -1);
    for (int at = 0; at < SBR_NUM_TIME_SLOTS; at += 2) {
        int slot = attack_slot(FIRST + at * SLOT);
        /* one at the start of a frame needs no border of its own */
        if (slot >= 0 || (FIRST / SLOT + at + delay) % SBR_NUM_TIME_SLOTS)
            FT_CHECK_INT(slot, FIRST / SLOT + at + delay);
    }
}
#endif

/* Speech frames use pulses where a burst starts, wherever that is in them. */
static void test_speech_attack(void)
{
    enum { FRAMES = 160, PERIOD = 9 * FRAME_LEN + 192, LOUD = 5 * FRAME_LEN, QUARTER = FRAME_LEN / 4, SUB = 64 };
    static uint8_t out[FRAME_BYTES];
    static int16_t pcm[FRAME_LEN];
    faac_params par;
    faac_encoder *enc = NULL;
    uint32_t got = 0;
    double phase = 0.0, y = 0.0;
    int starts = 0;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 24000;
    par.channels = 1;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.bit_rate = 28000;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_16BIT;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    const UsacEncoder *u = ((faacEncStruct *)enc)->usac;
    for (int frame = 0; frame < FRAMES; frame++) {
        for (int k = 0; k < FRAME_LEN; k++) {
            int pos = (frame * FRAME_LEN + k) % PERIOD;
            double t = (double)(frame * FRAME_LEN + k) / 24000.0;
            double pulse = pos == 0 ? 1.0 : 0.0;
            phase += (130.0 + 30.0 * sin(2.0 * 3.14159265 * 0.8 * t)) / 24000.0;
            if (phase >= 1.0) {
                phase -= 1.0;
                pulse = 1.0;
            }
            y = 0.65 * y + pulse;
            float amp = pos < LOUD ? (pos < FRAME_LEN || (pos / FRAME_LEN) % 2 == 0 ? 8000.0f : 1200.0f) : 10.0f;
            pcm[k] = (int16_t)lrintf(amp * (float)y);
        }
        FT_REQUIRE(faac_encoder_encode(enc, pcm, FRAME_LEN, out, sizeof(out), &got) == FAAC_OK);
        if (!got || !u->speech->now)
            continue;
        /* the frame starts at from; the burst in it at: */
        int from = (int)(u->frame - 1) * FRAME_LEN - FRAME_LEN / 2, at = PERIOD - 1 - (from + PERIOD - 1) % PERIOD;
        if (at < SUB || at >= FRAME_LEN)
            continue;
        int kinds = u->speech->data[u->speech->slot][0] & 31, q = at / QUARTER;
        int is_block = kinds < 16 ? (kinds >> q & 1)
            : kinds < 20 ? (q < 2 ? 1 : (kinds - 16) >> (q - 2) & 1)
            : kinds < 24 ? (q < 2 ? (kinds - 20) >> q & 1 : 1) : 1;
        FT_CHECK(!is_block);
        starts++;
    }
    FT_CHECK(starts > 5);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
}

static void fill_voiced_speech(int16_t *pcm, int frames)
{
    double phase = 0.0, y = 0.0;
    for (int frame = 0; frame < frames; frame++) {
        int active = (frame % 8) < 5;
        for (int k = 0; k < FRAME_LEN; k++) {
            double t = (double)(frame * FRAME_LEN + k) / 24000.0;
            double pulse = 0.0;
            phase += (130.0 + 30.0 * sin(2.0 * 3.14159265 * 0.8 * t)) / 24000.0;
            if (phase >= 1.0) {
                phase -= 1.0;
                pulse = 1.0;
            }
            y = 0.65 * y + pulse;
            float env = 0.15f + 0.85f * fabsf(sinf(3.14159265f * (float)t / 0.22f));
            pcm[frame * FRAME_LEN + k] = active ? (int16_t)lrintf(8000.0f * env * (float)y) : 0;
        }
    }
}

/* Wide-ranging tonal music with pauses does not trigger speech frames, while a
 * moving-pitch voiced pulse train with pauses does. */
static void test_speech_music_guard(void)
{
    enum { FRAMES = 160 };
    static uint8_t out[FRAME_BYTES];
    static int16_t pcm[FRAME_LEN];
    faac_params par;
    faac_encoder *enc = NULL;
    uint32_t got = 0;
    int speech_frames = 0;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 24000;
    par.channels = 1;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.bit_rate = 28000;
    par.rate_control = FAAC_RC_CBR;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_16BIT;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    const UsacEncoder *u = ((faacEncStruct *)enc)->usac;
    for (int frame = 0; frame < FRAMES; frame++) {
        int active = (frame % 8) < 5;
        float freq = (frame / 8) & 1 ? 110.0f : 440.0f;
        for (int k = 0; k < FRAME_LEN; k++) {
            float t = (float)(frame * FRAME_LEN + k) / 24000.0f;
            pcm[k] = active ? (int16_t)lrintf(12000.0f * sinf(2.0f * 3.14159265f * freq * t)) : 0;
        }
        FT_REQUIRE(faac_encoder_encode(enc, pcm, FRAME_LEN, out, sizeof(out), &got) == FAAC_OK);
        if (got && u->speech->now)
            speech_frames++;
    }
    FT_CHECK_INT(speech_frames, 0);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);

    speech_frames = 0;
    int16_t *voiced = calloc(FRAMES * FRAME_LEN, sizeof(*voiced));
    FT_REQUIRE(voiced);
    fill_voiced_speech(voiced, FRAMES);
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    u = ((faacEncStruct *)enc)->usac;
    for (int frame = 0; frame < FRAMES; frame++) {
        FT_REQUIRE(faac_encoder_encode(enc, voiced + frame * FRAME_LEN, FRAME_LEN, out, sizeof(out), &got) == FAAC_OK);
        if (got && u->speech->now)
            speech_frames++;
    }
    free(voiced);
    FT_CHECK(speech_frames > 10);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
}

/* Speech that sets in right where a frame starts does not start speech frames. */
static void test_speech_onset(void)
{
    enum { FRAMES = 120, PERIOD = 6 * FRAME_LEN, LOUD = 4 * FRAME_LEN, AT = 20 };
    static uint8_t out[FRAME_BYTES];
    static int16_t pcm[FRAME_LEN];
    faac_params par;
    faac_encoder *enc = NULL;
    uint32_t got = 0;
    int onsets = 0;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 16000;
    par.channels = 1;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.bit_rate = 16000;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_16BIT;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    const UsacEncoder *u = ((faacEncStruct *)enc)->usac;
    for (int frame = 0; frame < FRAMES; frame++) {
        for (int k = 0; k < FRAME_LEN; k++) {
            int since = (frame * FRAME_LEN + k + FRAME_LEN / 2 - AT) % PERIOD;
            float level = since < LOUD ? 12000.0f * expf(-(float)since / 1200.0f) : 0.0f;
            pcm[k] = (int16_t)lrintf(level * sinf(0.2f * (float)since));
        }
        FT_REQUIRE(faac_encoder_encode(enc, pcm, FRAME_LEN, out, sizeof(out), &got) == FAAC_OK);
        int from = (int)(u->frame - 1) * FRAME_LEN - FRAME_LEN / 2;
        if (got && frame > FRAMES / 2 && u->speech->now && (from + FRAME_LEN / 2) % PERIOD == 0) {
            FT_CHECK(u->speech->before);
            onsets++;
        }
    }
    FT_CHECK(onsets > 5);
    FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
}

static const Mode modes[] = {
    {48000, 2, 12, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},  {48000, 2, 16, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
    {48000, 2, 24, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},  {44100, 2, 32, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
    {48000, 2, 48, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},  {48000, 2, 128, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
    {48000, 2, 160, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0}, {48000, 1, 12, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
    {44100, 1, 32, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},  {48000, 1, 96, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
    {16000, 1, 16, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},  {8000, 1, 12, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
    {96000, 2, 128, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0}, {48000, 2, 128, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0},
    {48000, 2, 32, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0},  {48000, 2, 16, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0},
    {16000, 1, 16, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0},  {16000, 1, 28, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0},
    {32000, 2, 80, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0},  {24000, 2, 32, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
    {24000, 1, 6, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},   {22050, 1, 8, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0},
    {24000, 2, 12, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},  {22050, 2, 16, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0},
    {48000, 1, 6, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
};

static void test_signal(const int16_t *pcm, uint32_t frames)
{
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        int16_t *own = NULL;
        if (modes[i].channels == 1) {
            FT_REQUIRE((own = malloc((frames + 1) * sizeof(*own))) != NULL);
            for (uint32_t k = 0; k < frames; k++)
                own[k] = pcm[2 * k];
        }
        encode_checked(&modes[i], own ? own : pcm, frames, false);
        free(own);
    }
}

/* The encoder's compact filter codebook against the one decoders use. */
static void check_filter_codebook(void)
{
    for (int k = 0; k < 256; k++)
        for (int i = 0, at = 0; i < 16; i++) {
            at += usac_lpd_steps[i][k];
            FT_CHECK(fabsf(USAC_LPD_STEP * (float)at - USAC_LPD_FREQ_UNIT * (float)usac_lpd_freq[k][i]) <= 0.5f * USAC_LPD_STEP + 1e-3f);
        }
}

#if MAX_CHANNELS >= 2
/* Channels that differ in level, phase and a short delay become one signal, at
 * their levels; a wide frame does not, and wide sound ends it for a while.
 * Opposite channels, high rates and plain stereo are left alone. */
static void test_merged(void)
{
    enum { WIDE_FRAME = 40, WIDE_FROM = 50, WIDE_TO = 60, FRAMES = 200 };
    static const float level[3] = { 1.0f, 0.4f, 1.7f };
    enum { SILENT_LINES = 40 };     /* of the right channel, where it is the louder one */
    faac_params par;
    faac_encoder *enc = NULL;
    uint32_t rng = 7;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 44100;
    par.channels = 2;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.stream_format = FAAC_STREAM_RAW;
    for (int kind = 0; kind < 9; kind++) {
        bool isShort = kind & 1, off = kind >= 6;
        float phase = kind == 8 ? (float)M_PI : 0.7f, slope = kind == 8 ? 0.0f : 0.01f;
        par.bit_rate = kind == 6 ? 48000 : 32000;
        par.stereo_mode = kind == 7 ? FAAC_STEREO_LR : FAAC_STEREO_AUTO;
        FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
        faacEncStruct *h = (faacEncStruct *)enc;
        CoderInfo *left = &h->coderInfo[0], *right = &h->coderInfo[1];
        float *l = h->freqBuff[0], *r = h->freqBuff[1];
        int first = -1, back = -1, last = -2;
        bool side = false;

        for (int ch = 0; ch < 2; ch++) {
            CoderInfo *c = &h->coderInfo[ch];
            c->block_type = isShort ? ONLY_SHORT_WINDOW : ONLY_LONG_WINDOW;
            c->sfbn = isShort ? h->aacquantCfg.max_cbs : h->aacquantCfg.max_cbl;
            c->sfb_offset = isShort ? h->sfbOffsetShort : h->sfbOffsetLong;
            c->groups.n = isShort ? 2 : 1;
            c->groups.len[0] = isShort ? 3 : 1;
            c->groups.len[1] = 5;
        }
        int used = left->sfb_offset[left->sfbn], stride = (left->sfbn + 1) / 2;
        for (int frame = 0; frame < FRAMES; frame++) {
            bool wide = frame == WIDE_FRAME || (frame >= WIDE_FROM && frame < WIDE_TO);
            float g = level[kind / 2 % 3], el = 0.0f, er = 0.0f, dl = 0.0f, dr = 0.0f;
            if (!UsacLooksAtPair(h)) {
                FT_CHECK(off || !left[1].empty);
                UsacMergePair(h, h->coderInfo);
                continue;
            }
            for (int w = 0; w < (isShort ? 8 : 1); w++)
                for (int k = 0; k < used; k++) {
                    int i = w * BLOCK_LEN_SHORT + k;
                    float turn = phase + slope * (float)k * (isShort ? 8.0f : 1.0f);
                    float a = (float)(ft_rand(&rng) % 2001) - 1000.0f, b = (float)(ft_rand(&rng) % 2001) - 1000.0f;
                    l[i] = a;
                    l[i + FRAME_LEN] = b;
                    if (g > 1.0f && k * (isShort ? 8 : 1) < SILENT_LINES)
                        g = 0.0f;
                    else
                        g = level[kind / 2 % 3];
                    r[i] = g * (a * cosf(turn) - b * sinf(turn));
                    r[i + FRAME_LEN] = g * (b * cosf(turn) + a * sinf(turn));
                    if (wide) {
                        r[i] = (float)(ft_rand(&rng) % 2001) - 1000.0f;
                        r[i + FRAME_LEN] = (float)(ft_rand(&rng) % 2001) - 1000.0f;
                    }
                    el += l[i] * l[i];
                    er += r[i] * r[i];
                }
            UsacMergePair(h, h->coderInfo);
            if (!right->empty) {
                FT_CHECK(er > 0.0f);
                continue;
            }
            FT_CHECK(!wide);
            if (first < 0)
                first = frame;
            if (frame >= WIDE_TO && back < 0)
                back = frame;
            UsacStereo(h, h->coderInfo);
            for (int grp = 0, w = 0; grp < left->groups.n; grp++)
                for (int end = w + left->groups.len[grp]; w < end; w++)
                    for (int b = 0; b < left->sfbn; b++)
                        for (int k = left->sfb_offset[b]; k < left->sfb_offset[b + 1]; k++) {
                            float m = l[w * BLOCK_LEN_SHORT + k], a = 0.1f * (float)h->usac->pair.alpha[grp * stride + b / 2];
                            FT_CHECK(r[w * BLOCK_LEN_SHORT + k] == 0.0f);
                            dl += (1.0f + a) * (1.0f + a) * m * m;
                            dr += (1.0f - a) * (1.0f - a) * m * m;
                        }
            /* the louder side, or of two equal ones always the same */
            if (kind / 2 % 3)
                FT_CHECK(h->usac->pair.right == (level[kind / 2 % 3] > 1.0f));
            else
                FT_CHECK(last != frame - 1 || h->usac->pair.right == side);
            last = frame;
            side = h->usac->pair.right;
            FT_CHECK(fabsf(log10f(dl / el)) < 0.1f && fabsf(log10f(dr / er)) < 0.1f);
        }
        if (off) {
            FT_CHECK_INT(first, -1);
        } else {
            FT_CHECK(first > 10 && first < 30);
            FT_CHECK(back > WIDE_TO + 20 && back < WIDE_TO + 100);
        }
        faac_encoder_close(&enc);
    }
}

/* What two channels share survives where a decoder may put noise, except at low
 * rates; lower down, and for channels that share nothing, only bits count. */
static void test_shared_noise(void)
{
    faac_params par;
    faac_encoder *enc = NULL;
    uint32_t rng = 9;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 44100;
    par.channels = 2;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.stream_format = FAAC_STREAM_RAW;
    for (int kind = 0; kind < 6; kind++) {
        bool isShort = kind & 1, low = kind / 2 == 1, apart = kind / 2 == 2;
        par.bit_rate = low ? 32000 : 48000;
        FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
        faacEncStruct *h = (faacEncStruct *)enc;
        CoderInfo *left = &h->coderInfo[0];

        for (int ch = 0; ch < 2; ch++) {
            CoderInfo *c = &h->coderInfo[ch];
            c->block_type = isShort ? ONLY_SHORT_WINDOW : ONLY_LONG_WINDOW;
            c->sfbn = isShort ? h->aacquantCfg.max_cbs : h->aacquantCfg.max_cbl;
            c->sfb_offset = isShort ? h->sfbOffsetShort : h->sfbOffsetLong;
            c->groups.n = 1;
            c->groups.len[0] = isShort ? 8 : 1;
        }
        for (int k = 0; k < FRAME_LEN; k++) {
            float both = apart ? 0.0f : (float)(ft_rand(&rng) % 2001) - 1000.0f;
            for (int ch = 0; ch < 2; ch++)
                h->freqBuff[ch][k] = both + 1.2f * ((float)(ft_rand(&rng) % 2001) - 1000.0f);
        }
        UsacStereo(h, h->coderInfo);
        int kept = 0, bands = 0, below = 0;
        for (int p = 0; p < (left->sfbn + 1) / 2; p++) {
            bool used = h->usac->pair.msMode == USAC_MS_PREDICT && h->usac->pair.alpha[p] != USAC_ALPHA_UNUSED;
            if (left->sfb_offset[2 * p] >= UsacNoiseStart(left)) {
                bands++;
                kept += used;
            } else {
                below += used;
            }
        }
        FT_CHECK(bands > 2);
        if (low || apart)
            FT_CHECK(2 * kept < bands);
        else
            FT_CHECK_INT(kept, bands);
        FT_CHECK(2 * below < left->sfbn / 2);
        faac_encoder_close(&enc);
    }
}

/* Nearly mono sound sheds small leftovers of its side after a while, and
 * keeps them as soon as some of the bands are wide. */
static void test_leftovers(void)
{
    enum { WIDE_FROM = 60, WIDE_TO = 62, FRAMES = 140 };
    faac_params par;
    faac_encoder *enc = NULL;
    uint32_t rng = 5;

    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 48000;
    par.channels = 2;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.bit_rate = 128000;
    par.stream_format = FAAC_STREAM_RAW;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    faacEncStruct *h = (faacEncStruct *)enc;
    CoderInfo *left = &h->coderInfo[0];

    for (int kind = 0; kind < 2; kind++) {
        int bands = kind ? NSFB_SHORT : NSFB_LONG, dropped = 0;
        h->usac->pair.alike = 0.0f;
        for (int ch = 0; ch < 2; ch++) {
            CoderInfo *c = &h->coderInfo[ch];
            c->block_type = kind ? ONLY_SHORT_WINDOW : ONLY_LONG_WINDOW;
            c->sfbn = kind ? h->aacquantCfg.max_cbs : h->aacquantCfg.max_cbl;
            c->sfb_offset = kind ? h->sfbOffsetShort : h->sfbOffsetLong;
            c->groups.n = kind ? 2 : 1;
            c->groups.len[0] = kind ? 3 : 1;
            c->groups.len[1] = 5;
        }
        FT_REQUIRE(left->sfbn <= bands);
        int used = left->sfb_offset[left->sfbn];
        for (int frame = 0; frame < FRAMES; frame++) {
            bool wide = frame >= WIDE_FROM && frame < WIDE_TO;
            for (int w = 0; w < (kind ? 8 : 1); w++)
                for (int k = 0; k < used; k++) {
                    float a = (float)(ft_rand(&rng) % 2001) - 1000.0f, b = (float)(ft_rand(&rng) % 2001) - 1000.0f;
                    h->freqBuff[0][w * BLOCK_LEN_SHORT + k] = a;
                    h->freqBuff[1][w * BLOCK_LEN_SHORT + k] = wide && k > used / 2 ? b : 0.5f * a + 0.1f * b;
                }
            UsacStereo(h, h->coderInfo);
            int rest = 0;
            for (int w = 0; w < (kind ? 8 : 1); w++)
                for (int k = 0; k < used; k++)
                    rest += h->freqBuff[1][w * BLOCK_LEN_SHORT + k] != 0.0f;
            FT_CHECK((rest == 0) == (h->usac->pair.alike > 0.96f));
            FT_CHECK(!wide || rest);
            if (frame < 10 || (frame >= WIDE_TO && frame < WIDE_TO + 5))
                FT_CHECK(rest);
            dropped += !rest;
            if (frame == WIDE_FROM - 1 || frame == FRAMES - 1)
                FT_CHECK_INT(rest, 0);
        }
        FT_CHECK(dropped > 20);
    }
    faac_encoder_close(&enc);
}

/* The encoder takes a tone in each channel, or in the right one alone, for
 * nearly mono sound. The right tone stays, and no line passes the largest value
 * a stream can hold, however quiet the other channel is around a tone. */
static void test_one_sided(void)
{
    enum { SAMPLES = 3 * 48000, CODED = 2 /* usac.c's BAND_CODED: lines, not noise */ };
    static const struct { float left, right, leftStep, rightStep; int dither; } sound[] = {
        { 0.0f, 5000.0f, 0.0f, 0.06f, 0 },
        { 0.0f, 5000.0f, 0.0f, 0.06f, 1 },
        { 1100.0f, 32000.0f, 0.2f, 0.02f, 0 },
    };
    static const int kbps[] = { 64, 96, 160 };
    static uint8_t out[FRAME_BYTES * 2];
    int16_t *pcm = calloc(SAMPLES, 2 * sizeof(*pcm));

    FT_REQUIRE(pcm);
    for (int kind = 0; kind < 9; kind++) {
        faac_params par;
        faac_encoder *enc = NULL;
        faac_encoder_info info = { .struct_size = sizeof(info) };
        uint32_t got = 0, rng = 7;
        int at = kind % 3, coded = 0, frames = 0, largest = 0;

        for (int k = 0; k < SAMPLES; k++) {
            int noise = sound[at].dither ? (int)(ft_rand(&rng) % 3) - 1 : 0;
            pcm[2 * k] = (int16_t)((int)(sound[at].left * sinf(sound[at].leftStep * (float)k)) + noise);
            pcm[2 * k + 1] = (int16_t)(sound[at].right * sinf(sound[at].rightStep * (float)k));
        }
        FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
        par.sample_rate = 48000;
        par.channels = 2;
        par.object_type = FAAC_OBJ_XHE_AAC;
        par.bit_rate = 1000u * (uint32_t)kbps[kind / 3];
        par.stream_format = FAAC_STREAM_RAW;
        par.input_format = FAAC_INPUT_16BIT;
        FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
        FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
        const faacEncStruct *h = (const faacEncStruct *)enc;
        const CoderInfo *c = h->coderInfo;
        /* the line of the right tone, at the core's rate */
        int line = (int)(sound[at].rightStep / 3.14159265f * (float)info.frame_samples);
        for (uint32_t pos = 0; pos + info.frame_samples <= SAMPLES; pos += info.frame_samples) {
            FT_REQUIRE(faac_encoder_encode(enc, pcm + 2 * pos, 2 * info.frame_samples, out, sizeof(out), &got) == FAAC_OK);
            if (!got || h->usac->frame < 10 || c->block_type == ONLY_SHORT_WINDOW)
                continue;
            for (int ch = 0; ch < 2; ch++)
                for (int b = 0; b < c[ch].sfbn; b++)
                    for (int i = c[ch].sfb_offset[b]; c[ch].book[b] == CODED && i < c[ch].sfb_offset[b + 1]; i++)
                        largest = max(largest, abs(((const int *)c[ch].s)[i]));
            int b = 0;
            while (c->sfb_offset[b + 1] <= line)
                b++;
            frames++;
            /* a joint band has it in the mid */
            bool joint = h->usac->pair.msMode == USAC_MS_PREDICT && h->usac->pair.alpha[b / 2] != USAC_ALPHA_UNUSED;
            coded += c[joint ? 0 : 1].book[b] == CODED;
        }
        FT_CHECK(frames > 45);
        FT_CHECK_INT(coded, frames);
        FT_CHECK(largest > 0 && largest <= MAX_HUFF_ESC_VAL);
        FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    }
    free(pcm);
}
#endif

int main(void)
{
    enum { FRAMES = 48000 };
    int16_t *pcm = pcm_make(48000, 2, 2 * FRAMES), *edge = calloc(2 * FRAMES, sizeof(*edge));
    FT_REQUIRE(edge);
    check_filter_codebook();
    test_dither();
    test_speech_attack();
    test_speech_onset();
    test_speech_music_guard();
#if FAAC_ENCODER_SBR
    test_attack_grid();
#endif
#if MAX_CHANNELS >= 2
    test_merged();
    test_shared_noise();
    test_leftovers();
    test_one_sided();
#endif

    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        if (modes[i].channels == 2)
            encode_checked(&modes[i], pcm, 2 * FRAMES, true);
        else
            encode_checked(&modes[i], pcm, 4 * FRAMES, true);
    }
    /* a peak limit forces frames to be written again */
    encode_checked(&(Mode){48000, 2, 64, FAAC_RC_ABR, 70, FAAC_DRC_OFF, 0, 0}, pcm, 2 * FRAMES, false);
    encode_checked(&(Mode){48000, 2, 24, FAAC_RC_ABR, 26, FAAC_DRC_OFF, 0, 0}, pcm, 2 * FRAMES, false);
    encode_checked(&(Mode){48000, 2, 50, FAAC_RC_VBR, 0, FAAC_DRC_OFF, 0, 0}, pcm, 2 * FRAMES, true);
    encode_checked(&(Mode){48000, 2, 100, FAAC_RC_VBR, 0, FAAC_DRC_OFF, 0, 0}, pcm, 2 * FRAMES, true);
    static const Mode compressed[] = {
        {48000, 2, 128, FAAC_RC_ABR, 0, FAAC_DRC_MUSIC, 0, 0},     {48000, 2, 16, FAAC_RC_ABR, 0, FAAC_DRC_SPEECH, 0, 0},
        {48000, 2, 16, FAAC_RC_CBR, 0, FAAC_DRC_SPEECH, -14.1f, -1.3f}, /* the largest configuration */
        {48000, 1, 24, FAAC_RC_CBR, 0, FAAC_DRC_FILM_LIGHT, 0, 0}, {48000, 2, 128, FAAC_RC_CBR, 0, FAAC_DRC_FILM, 0, 0},
        {16000, 1, 16, FAAC_RC_CBR, 0, FAAC_DRC_SPEECH, 0, 0},     {32000, 1, 64, FAAC_RC_ABR, 0, FAAC_DRC_MUSIC_LIGHT, 0, 0},
        {48000, 2, 64, FAAC_RC_ABR, 70, FAAC_DRC_FILM, 0, 0},
        /* the limits, and no gains, which leaves the loudness out as well */
        {48000, 2, 16, FAAC_RC_CBR, 0, FAAC_DRC_MUSIC, 6.0f, 19.0f}, {48000, 1, 96, FAAC_RC_ABR, 0, FAAC_DRC_MUSIC, -57.75f, -100.0f},
        {48000, 2, 64, FAAC_RC_ABR, 0, FAAC_DRC_OFF, -20.0f, -3.0f},
    };
    for (size_t i = 0; i < sizeof(compressed) / sizeof(compressed[0]); i++)
        encode_checked(&compressed[i], pcm, FRAMES, !compressed[i].peak);

    test_signal(edge, FRAMES);                      /* silence */
    encode_checked(&(Mode){48000, 2, 128, FAAC_RC_ABR, 0, FAAC_DRC_FILM, 0, 0}, edge, FRAMES, true);
    edge[FRAMES] = edge[FRAMES + 1] = 32767;
    test_signal(edge, FRAMES);                      /* a click */
    for (uint32_t k = 0; k < FRAMES; k++) {
        edge[2 * k] = pcm[2 * k];
        edge[2 * k + 1] = 0;
    }
    test_signal(edge, FRAMES);                      /* one silent channel */
    for (uint32_t k = 0; k < FRAMES; k++)
        edge[2 * k + 1] = (int16_t)-edge[2 * k];
    test_signal(edge, FRAMES);                      /* inverted channels */
    test_signal(edge, 1);
    test_signal(edge, 100);
    test_signal(edge, 1025);
    int16_t *noise = pcm_make_noise(2, FRAMES);
    test_signal(noise, FRAMES);                     /* full-scale noise */

    /* A tone that swells keeps the reservoir full: frames want a few bits of padding. */
    for (uint32_t k = 0; k < FRAMES; k++)
        edge[k] = (int16_t)lrintf((2000.0f + 0.2f * (float)k) * sinf(0.05f * (float)k));
    for (int kbps = 90; kbps <= 99; kbps++)
        encode_checked(&(Mode){48000, 1, kbps, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0}, edge, FRAMES, false);

#if FAAC_ENCODER_SBR && MAX_CHANNELS >= 2
    /* Bursts, more than the rate can carry, for 8 s, then next to nothing. */
    int16_t *swing = calloc(20 * FRAMES, 2 * sizeof(*swing));
    FT_REQUIRE(swing);
    for (uint32_t k = 0; k < 2 * 8 * FRAMES; k++)
        swing[k] = k % 1024 < 128 ? noise[k % (2 * FRAMES)] : 0;
    for (uint32_t k = 8 * FRAMES; k < 20 * FRAMES; k++)
        swing[2 * k] = swing[2 * k + 1] = (int16_t)lrintf(8000.0f * sinf(0.05f * (float)(k % FRAMES)));
    static const Mode swinging[] = {
        {48000, 2, 24, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0}, {44100, 2, 32, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0}, {32000, 2, 24, FAAC_RC_ABR, 0, FAAC_DRC_OFF, 0, 0},
    };
    for (size_t i = 0; i < sizeof(swinging) / sizeof(swinging[0]); i++) {
        layouts = 0;
        encode_checked(&swinging[i], swing, 20 * FRAMES, true);
        FT_CHECK_INT(layouts, 2);
    }
    free(swing);
#endif
    free(noise);
    free(edge);
    free(pcm);

    /* SBR gives way at so many bits per sample. */
    static const struct { int rate, channels, below, above; } limits[] = {
        {48000, 2, 100, 102}, {44100, 2, 92, 93}, {32000, 2, 60, 62}, {48000, 1, 52, 54}, {32000, 1, 30, 31}, {96000, 2, 100, 102},
        {44100, 1, 48, 49},
    };
    for (size_t i = 0; i < 2 * sizeof(limits) / sizeof(limits[0]); i++) {
        faac_params par;
        faac_encoder *enc = NULL;
        if (limits[i / 2].channels > MAX_CHANNELS)
            continue;
        FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
        par.sample_rate = (uint32_t)limits[i / 2].rate;
        par.channels = (uint32_t)limits[i / 2].channels;
        par.object_type = FAAC_OBJ_XHE_AAC;
        par.bit_rate = 1000u * (uint32_t)(i & 1 ? limits[i / 2].above : limits[i / 2].below);
        par.stream_format = FAAC_STREAM_RAW;
        par.input_format = FAAC_INPUT_16BIT;
        FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
        FT_CHECK_INT(IsSBR(((faacEncStruct *)enc)->config.aacObjectType), FAAC_ENCODER_SBR && !(i & 1));
        FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    }

    /* Speech frames stop at 32 kbit/s, except mixed CBR up to 40 kbit/s. */
    static const struct { int rate, channels, kbps; enum faac_rate_control rc; int quality; bool want; } speech_limits[] = {
        {16000, 1, 32, FAAC_RC_ABR, 0, true},  {16000, 1, 32, FAAC_RC_CBR, 0, true},
        {16000, 1, 34, FAAC_RC_CBR, 0, false},
        {22050, 1, 32, FAAC_RC_ABR, 0, true},  {22050, 1, 34, FAAC_RC_ABR, 0, false},
        {22050, 1, 40, FAAC_RC_CBR, 0, true},  {22050, 1, 42, FAAC_RC_CBR, 0, false},
        {24000, 1, 32, FAAC_RC_ABR, 0, true},  {24000, 1, 34, FAAC_RC_ABR, 0, false},
        {24000, 1, 40, FAAC_RC_CBR, 0, true},  {24000, 1, 42, FAAC_RC_CBR, 0, false},
        {32000, 1, 32, FAAC_RC_CBR, 0, false}, {24000, 2, 32, FAAC_RC_CBR, 0, false},
        {24000, 1, 0, FAAC_RC_VBR, 60, false},
    };
    for (size_t i = 0; i < sizeof(speech_limits) / sizeof(speech_limits[0]); i++) {
        faac_params par;
        faac_encoder *enc = NULL;
        if (speech_limits[i].channels > MAX_CHANNELS)
            continue;
        FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
        par.sample_rate = (uint32_t)speech_limits[i].rate;
        par.channels = (uint32_t)speech_limits[i].channels;
        par.object_type = FAAC_OBJ_XHE_AAC;
        par.rate_control = speech_limits[i].rc;
        if (speech_limits[i].rc == FAAC_RC_VBR)
            par.quality = (uint32_t)speech_limits[i].quality;
        else
            par.bit_rate = 1000u * (uint32_t)speech_limits[i].kbps;
        par.stream_format = FAAC_STREAM_RAW;
        par.input_format = FAAC_INPUT_16BIT;
        FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
        FT_CHECK_INT(((faacEncStruct *)enc)->usac->speech != NULL, speech_limits[i].want);
        FT_REQUIRE(faac_encoder_close(&enc) == FAAC_OK);
    }
    {
        enum { SPEECH_FRAMES = 96 * FRAME_LEN };
        int16_t *speech = calloc(SPEECH_FRAMES, sizeof(*speech));
        FT_REQUIRE(speech);
        fill_voiced_speech(speech, 96);
        FT_CHECK(encode_checked(&(Mode){24000, 1, 40, FAAC_RC_CBR, 0, FAAC_DRC_OFF, 0, 0}, speech, SPEECH_FRAMES, false) > 10);
        free(speech);
    }

    /* What the format has no room for is refused, and more than stereo, which players refuse. */
    static const struct { int rate, channels; enum faac_stream_format format; } refused[] = {
        {7350, 1, FAAC_STREAM_RAW}, {47999, 2, FAAC_STREAM_RAW}, {48000, 2, FAAC_STREAM_ADTS},
        {48000, 3, FAAC_STREAM_RAW}, {48000, 6, FAAC_STREAM_RAW}, {48000, 8, FAAC_STREAM_RAW},
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        faac_params par;
        faac_encoder *enc = NULL;
        FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
        par.sample_rate = (uint32_t)refused[i].rate;
        par.channels = (uint32_t)refused[i].channels;
        par.object_type = FAAC_OBJ_XHE_AAC;
        par.bit_rate = 64000;
        par.stream_format = refused[i].format;
        par.input_format = FAAC_INPUT_16BIT;
        FT_CHECK(faac_encoder_open(&par, &enc) != FAAC_OK);
        FT_CHECK(!enc);
    }
    FT_CHECK(rewrites > 100 || MAX_CHANNELS < 2);
    FT_CHECK(plain_frames > 10 || MAX_CHANNELS < 2);
    return ft_done();
}
