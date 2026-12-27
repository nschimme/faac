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

/* What follows the USAC core at a higher output rate: SBR, and parametric stereo
 * inside its QMF domain. */
#include "usac.h"

#if !defined(FAAD_DISABLE_SBR) && !defined(FAAD_DISABLE_USAC)

#ifndef FAAD_DISABLE_PS
/* QMF bands 0 to 2 around a slot: what the hybrid bank reaches back and ahead. */
#define LOW_KEPT (2 * SBR_USAC_LOOKAHEAD)

typedef struct {
    UsacMpsState cues;
    float low[2][3][LOW_KEPT][2];
    UsacMpsSynth synth; /* last: its size depends on the configuration */
} UsacStereo;
#endif

struct UsacSbr {
    size_t size;
    SBRElement el;
    uint8_t stereo_mode, channels;
    float (*tail)[2], (*delay)[2]; /* as in SBRUsac */
    SBRPredict *predict;           /* the same */
    SBRTransposer *transposer;
    float *wait;                   /* a frame of what has to keep pace with a transposer */
#ifndef FAAD_DISABLE_PS
    UsacStereo *stereo;
#endif
    SBRChannel ch[];
};

static int ratio_mode(const UsacConfig *cfg)
{
    return cfg->core_lines == 768 ? SBR_USAC_8_3 : cfg->output_lines == 4096 ? SBR_USAC_4_1 : SBR_USAC_2_1;
}

size_t usac_sbr_work(const UsacConfig *cfg)
{
    return 2 * SBR_USAC_WORK(ratio_mode(cfg));
}

faad_status usac_sbr_open(faad_decoder *dec, const UsacConfig *cfg, const UsacElement *el, UsacSbr **out)
{
    int mode = ratio_mode(cfg), channels = el->type == USAC_ELEM_PAIR ? 2 : 1;
    int enhanced = el->stereo_mode == 1 || el->stereo_mode == 2 ? 1 : channels;
    size_t tail = (size_t)(enhanced * SBR_USAC_TAIL(mode));
    size_t delay = el->stereo_mode == 3 ? (size_t)(2 * SBR_USAC_DELAY(mode)) : 0;
    size_t fixed = sizeof(UsacSbr) + (size_t)channels * sizeof(SBRChannel);
    bool predict = el->sbr_pvc && enhanced == 1;
    int wait = el->sbr_harmonic && el->stereo_mode == 2 ? cfg->core_lines : 0;
    for (int i = 0; i < cfg->n_elements && !el->sbr_harmonic; i++)
        if (cfg->elem[i].sbr_harmonic) wait = channels * cfg->output_lines;
    size_t size = fixed + (tail + delay) * sizeof(float[2]) + (predict ? sizeof(SBRPredict) : 0)
                + (el->sbr_harmonic ? (size_t)enhanced * sizeof(SBRTransposer) : 0) + (size_t)wait * sizeof(float);
#ifndef FAAD_DISABLE_PS
    if (el->stereo_mode) size += offsetof(UsacStereo, synth) + usac_mps_synth_size(el->mps_decorr);
#else
    if (el->stereo_mode) return FAAD_ERR_UNSUPPORTED;
#endif
    if (faad_alloc_optional(dec, (void **)out, size) != FAAD_OK) return FAAD_ERR_NO_MEMORY;

    UsacSbr *s = *out;
    float (*rest)[2] = (float (*)[2])((char *)s + fixed);
    s->size = size;
    s->el.mode = (uint8_t)mode;
    s->stereo_mode = el->stereo_mode;
    s->channels = (uint8_t)channels;
    if (tail) s->tail = rest;
    if (delay) s->delay = rest + tail;
    char *end = (char *)(rest + tail + delay);
    if (predict) {
        s->predict = (SBRPredict *)end;
        end += sizeof(SBRPredict);
    }
    if (el->sbr_harmonic) {
        s->transposer = (SBRTransposer *)end;
        end += (size_t)enhanced * sizeof(SBRTransposer);
    }
    if (wait) {
        s->wait = (float *)end;
        end += (size_t)wait * sizeof(float);
    }
#ifndef FAAD_DISABLE_PS
    if (el->stereo_mode) s->stereo = (UsacStereo *)end;
#endif
    return FAAD_OK;
}

void usac_sbr_flush(UsacSbr *s)
{
    uint8_t mode = s->el.mode;
    memset(&s->el, 0, sizeof(s->el));
    s->el.mode = mode;
    memset(s->ch, 0, s->size - offsetof(UsacSbr, ch));
}

void usac_sbr_close(faad_decoder *dec, UsacSbr *s)
{
    if (!s) return;
    dec->allocated_bytes -= s->size;
    FreeMemory(s);
}

#ifndef FAAD_DISABLE_PS
static void start_stereo(const UsacElement *el, UsacStereo *st, const UsacMpsCues *cues, int slots)
{
    const UsacMpsSynthConfig cfg = {
        .stereo_mode = el->stereo_mode, .bands = el->mps_bands, .res_bands = el->mps_res_bands,
        .decorr = el->mps_decorr, .gain_code = el->mps_gain, .temp_shape = el->mps_temp_shape,
        .env_quant = el->mps_env_quant
    };
    usac_mps_synth_frame(&st->synth, &cfg, cues, slots);
}

static faad_status read_stereo(BitReader *bs, const UsacElement *el, UsacStereo *st, int slots, bool independent)
{
    const UsacMpsConfig cfg = {
        .bands = el->mps_bands, .phase_bands = el->mps_phase_bands, .res_bands = el->mps_res_bands,
        .temp_shape = el->mps_temp_shape, .high_rate = el->mps_high_rate, .phase = el->mps_phase
    };
    UsacMpsCues cues;
#ifdef FAAD_STATS
    uint32_t mark = bits_get_consumed(bs);
#endif
    if (!usac_mps_read_cues(bs, &cfg, &st->cues, slots, independent, &cues)) return FAAD_ERR_DECODE_FAILED;
    start_stereo(el, st, &cues, slots);
#ifdef FAAD_STATS
    g_faadStats.unit.cues++;
    g_faadStats.unit.cue_bits += bits_get_consumed(bs) - mark;
#endif
    return FAAD_OK;
}
#endif

#ifdef FAAD_STATS
static void count_sbr(const UsacElement *el, const UsacSbr *s, int nch)
{
    faadUsacCounts *n = &g_faadStats.unit;
    bool predictive = el->sbr_pvc && s->el.predictive;
    n->sbr++;
    for (int c = 0; c < nch; c++) {
        const SBRChannel *ch = &s->ch[c];
        bool harmonic = el->sbr_harmonic && ch->harmonic;
        int envelopes = predictive ? 0 : ch->L_E;
        n->envelopes += (unsigned)envelopes;
        n->harmonic += harmonic;
        n->predictive += predictive;
        for (int l = 0; l < envelopes; l++) n->tes += (ch->tes_modes >> (2 * l) & 3) != 0;
        FILE *df = faad_dump_file();
        if (df) fprintf(df, "UE %u %d %d %d %d %d\n", g_faadStats.totalFrames, c, ch->L_E, harmonic,
                        predictive, predictive ? 0 : ch->tes_modes);
    }
}
#endif

faad_status usac_sbr_read(BitReader *bs, const UsacConfig *cfg, const UsacElement *el, UsacSbr *s, bool independent)
{
    const SBRUsacConfig c = {
        .mode = s->el.mode, .sample_rate = cfg->output_rate,
        .harmonic = el->sbr_harmonic, .inter_tes = el->sbr_inter_tes, .predictive = el->sbr_pvc,
        .start_freq = el->sbr_start, .stop_freq = el->sbr_stop, .freq_scale = el->sbr_scale,
        .alter_scale = el->sbr_alter, .noise_bands = el->sbr_noise,
        .limiter_bands = el->sbr_lim_bands, .limiter_gains = el->sbr_lim_gains,
        .interpol_freq = el->sbr_interpol, .smoothing_mode = el->sbr_smooth,
        .predict = s->predict, .transposer = s->transposer
    };
    int nch = el->stereo_mode == 1 || el->stereo_mode == 2 ? 1 : s->channels;
    faad_status st = sbr_usac_parse(&s->el, s->ch, bs, &c, nch, independent);
    if (st != FAAD_OK) return st;
    if (!s->el.header_present) return FAAD_ERR_DECODE_FAILED;
#ifdef FAAD_STATS
    count_sbr(el, s, nch);
#endif
#ifndef FAAD_DISABLE_PS
    if (s->stereo) return read_stereo(bs, el, s->stereo, SBR_USAC_SLOTS(c.mode), independent);
#endif
    return FAAD_OK;
}

void usac_sbr_conceal(const UsacElement *el, UsacSbr *s, bool silent)
{
    /* The envelope does not fade with the core. */
    for (int c = 0; silent && c < s->channels; c++) s->ch[c].have_frame = false;
#ifndef FAAD_DISABLE_PS
    if (s->stereo) {
        const UsacMpsCues hold = { 0 };
        start_stereo(el, s->stereo, &hold, SBR_USAC_SLOTS(s->el.mode));
    }
#else
    (void)el;
#endif
}

#ifndef FAAD_DISABLE_PS
/* Bands that hold anything in this frame. */
static int bands_used(const UsacSbr *s, int slots)
{
    const SBRChannel *ch = &s->ch[0];
    if (!s->el.header_present || !ch->have_frame) return SBR_LOW_BANDS(&s->el);
    int top = s->el.kx + s->el.M, before = ch->kx_prev + ch->M_prev;
    return ch->t_E_end_prev > slots && before > top ? before : top;
}

/* pcm[1] has its core samples at the end of the output's place, and with SBR after
 * stereo pcm[0] as well: they are read as the output advances over them. */
static void stereo_synthesize(const SBRUsac *u, UsacSbr *s, float (*spec)[FRAME_LEN_LONG], float *const pcm[2],
                              int out_len, int core_len)
{
    typedef struct {
        float in[2][64][2], out[2][64][2];
    } Slot;
    typedef float Lines[2][3][SBR_USAC_LOOKAHEAD + 64 + SBR_USAC_LOOKAHEAD][2];
    _Static_assert(sizeof(float[2 * SBR_USAC_LOW_HEAD]) + sizeof(Slot) <= sizeof(spec[0]), "slot must fit");
    _Static_assert(sizeof(Lines) <= sizeof(spec[1]), "low bands must fit");
    Slot *slot = (Slot *)(spec[0] + 2 * SBR_USAC_LOW_HEAD);
    Lines *line = (Lines *)spec[1];
    int mode = s->el.mode, slots = SBR_USAC_SLOTS(mode), bands = SBR_USAC_BANDS(mode);
    bool after = s->stereo_mode == 3, residual = s->stereo_mode != 1;
    int top = after ? bands : bands_used(s, slots);

    memset(slot, 0, sizeof(*slot));
    for (int c = 0; c < 2; c++)
        for (int q = 0; q < 3; q++) memcpy((*line)[c][q], s->stereo->low[c][q], sizeof(s->stereo->low[c][q]));
    if (!after) {
        sbr_usac_begin(u, 0, pcm[0], false);
        for (int n = 0; n < slots + SBR_USAC_LOOKAHEAD; n++) {
            float X[5][2];
            sbr_usac_low(u, 0, n, X);
            for (int q = 0; q < 3; q++) memcpy((*line)[0][q][SBR_USAC_LOOKAHEAD + n], X[q], sizeof(X[q]));
        }
    }
    for (int n = 0; n < slots; n++) {
        const float (*low[2][3])[2];
        for (int c = after ? 0 : 1; c < 1 + residual; c++) {
            float ahead[3][2];
            sbr_usac_analyze(u, c, pcm[c] + out_len - core_len, n, slot->in[c], ahead);
            for (int q = 0; q < 3; q++) memcpy((*line)[c][q][n + LOW_KEPT], ahead[q], sizeof(ahead[q]));
        }
        if (!after) sbr_usac_slot(u, 0, n, slot->in[0]);
        for (int c = 0; c < 2; c++)
            for (int q = 0; q < 3; q++) low[c][q] = (const float (*)[2])(*line)[c][q] + n;
        usac_mps_synth_slot(&s->stereo->synth, n, low[0], (const float (*)[2])slot->in[0],
                            residual ? low[1] : NULL, residual ? (const float (*)[2])slot->in[1] : NULL,
                            top, slot->out[0], slot->out[1]);
        for (int c = 0; c < 2; c++) {
            if (after) memcpy(pcm[c] + 2 * bands * n, slot->out[c], sizeof(float[2]) * (size_t)bands);
            else sbr_usac_synth(&s->ch[c], slot->out[c], pcm[c] + 64 * n);
        }
    }
    for (int c = 0; c < 2; c++)
        for (int q = 0; q < 3; q++) memcpy(s->stereo->low[c][q], (*line)[c][q] + slots, sizeof(s->stereo->low[c][q]));
    if (after) sbr_usac_apply(u, 2, pcm, true);
    else sbr_usac_end(u, 0);
}

/* Residual modes can code left and right in place of downmix and residual. */
static void to_mid_side(float *a, float *b, int n)
{
    for (int i = 0; i < n; i++) {
        float l = a[i], r = b[i];
        a[i] = 0.70710678f * (l + r);
        b[i] = 0.70710678f * (l - r);
    }
}
#endif

static void swap_samples(float *a, float *b, int n)
{
    for (int i = 0; i < n; i++) {
        float hold = a[i];
        a[i] = b[i];
        b[i] = hold;
    }
}

void usac_sbr_synthesize(faad_decoder *dec)
{
    UsacDecoder *du = dec->usac;
    const UsacConfig *cfg = &du->cfg;
    const int core_len = cfg->core_lines, out_len = cfg->output_lines;

    /* Backwards, so that no core frame is overwritten before it has moved. */
    for (int c = cfg->channels; c-- > 0; ) {
        const UsacSbr *s = du->sbr[c] ? du->sbr[c] : du->sbr[c - 1];
        bool at_end = s->stereo_mode == 3 || (s->stereo_mode == 2 && !du->sbr[c]);
        const float *from = dec->pcm + c * FRAME_LEN_LONG;
        float *to = dec->pcm + c * out_len + (at_end ? out_len - core_len : 0);
        /* a frame's length or more away, if not in place already */
        if (to != from) memcpy(to, from, sizeof(float) * (size_t)core_len);
    }

    for (int i = 0, c = 0; i < cfg->n_elements; i++) {
        if (cfg->elem[i].type == USAC_ELEM_EXT) continue;
        UsacSbr *s = du->sbr[c];
        float *const pcm[2] = { dec->pcm + c * out_len, dec->pcm + (c + 1) * out_len };
        /* The spectra are dead by now. */
        const SBRUsac u = { &s->el, s->ch, (float (*)[2])(dec->pcm + cfg->channels * out_len),
                            (float (*)[2])dec->spec[0], s->tail, s->delay, s->predict, s->transposer };
#ifndef FAAD_DISABLE_PS
        if (s->stereo) {
            if (cfg->elem[i].mps_pseudo_lr)
                to_mid_side(pcm[0] + (s->stereo_mode == 3 ? out_len - core_len : 0), pcm[1] + out_len - core_len, core_len);
            if (s->wait && s->transposer) swap_samples(pcm[1] + out_len - core_len, s->wait, core_len);
            stereo_synthesize(&u, s, dec->spec, pcm, out_len, core_len);
        } else
#endif
        sbr_usac_apply(&u, s->channels, pcm, false);
        for (int k = 0; s->wait && !s->transposer && k < s->channels; k++) swap_samples(pcm[k], s->wait + k * out_len, out_len);
        c += s->channels;
    }
}
#endif
