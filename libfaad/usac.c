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

/* USAC access units: element order, random access, and what turns the spectra and
 * speech frames of the channels into samples. */
#include "usac.h"

#ifndef FAAD_DISABLE_USAC

static void free_state(faad_decoder *dec, UsacDecoder *u)
{
    if (!u) return;
    for (int c = 0; c < u->cfg.channels; c++)
        if (u->lpd[c]) {
            FreeMemory(u->lpd[c]);
            dec->allocated_bytes -= sizeof(*u->lpd[c]);
        }
#ifndef FAAD_DISABLE_SBR
    for (int c = 0; c < u->cfg.channels; c++) usac_sbr_close(dec, u->sbr[c]);
#endif
#ifndef FAAD_DISABLE_UNIDRC
    usac_drc_close(dec, u->drc);
#endif
#ifndef FAAC_CONST_TABLES
    if (u->kbd) {
        FreeMemory((void *)u->kbd);
        dec->allocated_bytes -= sizeof(float[USAC_KBD_768]);
    }
#endif
    dec->allocated_bytes -= sizeof(*u) + u->cfg.n_elements * sizeof(u->elem[0]);
    FreeMemory(u);
}

void usac_close(faad_decoder *dec)
{
    free_state(dec, dec->usac);
    dec->usac = NULL;
}

/* What only some configurations need. */
static faad_status open_tools(faad_decoder *dec, UsacDecoder *u, const UsacConfig *cfg)
{
    size_t samples = (size_t)cfg->channels * cfg->output_lines;

    if (cfg->core_lines == 768) {
#ifdef FAAC_CONST_TABLES
        u->kbd = imdct_kbd_768();
#else
        float *kbd = NULL;
        if (faad_alloc_optional(dec, (void **)&kbd, sizeof(float[USAC_KBD_768])) != FAAD_OK)
            return FAAD_ERR_NO_MEMORY;
        imdct_kbd_768(kbd);
        u->kbd = kbd;
#endif
    }
#ifndef FAAD_DISABLE_SBR
    if (cfg->output_lines != cfg->core_lines) {
        uint32_t ch = 0;
        for (int i = 0; i < cfg->n_elements; i++) {
            if (cfg->elem[i].type == USAC_ELEM_EXT) continue;
            faad_status st = usac_sbr_open(dec, cfg, &cfg->elem[i], &u->sbr[ch]);
            if (st != FAAD_OK) return st;
            ch += cfg->elem[i].type == USAC_ELEM_PAIR ? 2 : 1;
        }
        samples += usac_sbr_work(cfg);
    }
#endif
    return faad_grow_pcm(dec, samples);
}

/* Starts over with a configuration, bs being behind it. On an error the one in force stays. */
static faad_status configure(faad_decoder *dec, const UsacConfig *cfg, BitReader *bs)
{
    static const uint8_t kinds[3] = { ID_SCE, ID_CPE, ID_LFE };
    UsacDecoder *u = NULL, *old = dec->usac;
    uint32_t channels = 0, seq = 1;

    if (cfg->channels > MAX_CHANNELS) return FAAD_ERR_UNSUPPORTED;
#ifdef FAAD_DISABLE_SBR
    if (cfg->output_lines != cfg->core_lines) return FAAD_ERR_UNSUPPORTED;
#endif
    for (int i = 0; i < cfg->n_elements; i++) {
        uint32_t type = cfg->elem[i].type;
        if (type == USAC_ELEM_EXT) continue;
        channels += type == USAC_ELEM_PAIR ? 2 : 1;
        seq = seq << 2 | kinds[type];
    }
    if (channels != cfg->channels) return FAAD_ERR_INVALID_ARGUMENT;

    if (faad_alloc_optional(dec, (void **)&u, sizeof(*u) + cfg->n_elements * sizeof(u->elem[0])) != FAAD_OK)
        return FAAD_ERR_NO_MEMORY;
    memcpy(&u->cfg, cfg, sizeof(*cfg));
    faad_status st = open_tools(dec, u, cfg);
#ifndef FAAD_DISABLE_UNIDRC
    if (st == FAAD_OK) st = usac_drc_open(dec, cfg, bs, !old ? 0.0f : old->drc ? old->drc->norm : 1.0f, &u->drc);
#else
    (void)bs;
#endif
    if (st != FAAD_OK) {
        free_state(dec, u);
        return st;
    }
    free_state(dec, old);
    dec->usac = u;

    /* The PCE's channel count stands for layouts without a configuration of AAC's. */
    dec->asc.num_channels = faad_layout_is(cfg->layout, seq) ? cfg->layout : 0;
    dec->asc.pce.channels = cfg->channels;
    dec->num_channels = dec->core_channels = cfg->channels;
    dec->sample_rate = cfg->output_rate;
    dec->core_sample_rate = cfg->core_rate;
    dec->frame_samples = cfg->output_lines;
    faad_layout_update(dec);
    usac_flush(dec);
    return FAAD_OK;
}

static faad_status read_config(BitReader *bs, UsacConfig *cfg)
{
    UsacStatus st = usac_config_parse(bs, cfg);
    return st == USAC_OK ? FAAD_OK
        : st == USAC_ERR_UNSUPPORTED ? FAAD_ERR_UNSUPPORTED : FAAD_ERR_INVALID_ARGUMENT;
}

faad_status usac_open(faad_decoder *dec, BitReader *bs)
{
    UsacConfig cfg;
    faad_status st = read_config(bs, &cfg);
    return st == FAAD_OK ? configure(dec, &cfg, bs) : st;
}

void usac_flush(faad_decoder *dec)
{
    UsacDecoder *u = dec->usac;
    memset(u->elem, 0, u->cfg.n_elements * sizeof(u->elem[0]));
    for (int c = 0; c < u->cfg.channels; c++) {
        if (u->lpd[c]) usac_lpd_init(u->lpd[c], u->cfg.core_lines, u->cfg.core_rate);
        memset(dec->overlap[c], 0, sizeof(dec->overlap[c]));
        memset(dec->prev_spec[c], 0, sizeof(dec->prev_spec[c]));
        dec->prev_window_seq[c] = dec->prev_window_shape[c] = 0;
#ifndef FAAD_DISABLE_SBR
        if (u->sbr[c]) usac_sbr_flush(u->sbr[c]);
#endif
    }
    for (int i = 0, c = 0; i < u->cfg.n_elements; i++) {
        if (u->cfg.elem[i].type == USAC_ELEM_EXT) continue;
        u->seed[c++] = 12345;
        if (u->cfg.elem[i].type == USAC_ELEM_PAIR) u->seed[c++] = 67890;
    }
#ifndef FAAD_DISABLE_UNIDRC
    if (u->drc) usac_drc_flush(u->drc);
#endif
    u->started = false;
}

static float fade(uint32_t errors)
{
    return errors > 5 ? 0.0f : powf(0.8f, (float)errors);
}

static bool in_speech(const UsacDecoder *u, uint32_t ch)
{
    return u->lpd[ch] && u->lpd[ch]->last;
}

/* Core frames bound for SBR are packed: the frame's scratch memory is behind them. */
static uint32_t core_stride(const faad_decoder *dec)
{
    return dec->usac->cfg.output_lines == 768 ? 768 : FRAME_LEN_LONG;
}

/* Turns spec[ch] into the core's output samples. */
static void synthesize_core(faad_decoder *dec, uint32_t ch, const UsacWindow *win, uint32_t prior_errors)
{
    UsacDecoder *u = dec->usac;
    UsacLpdState *lpd = u->lpd[ch];
    const int lines = u->cfg.core_lines;
    float *overlap = dec->overlap[ch], *work = dec->scratch->work;
    float *out = dec->pcm + ch * core_stride(dec);
    bool speech_before = in_speech(u, ch), brief = win->sequence == EIGHT_SHORT_SEQUENCE;

    if (win->linear_prediction) {
        if (!speech_before) {
            /* The previous frame windowed its last slope for a normal successor. */
            imdct_usac(lines, u->kbd, dec->prev_window_seq[ch], dec->prev_window_shape[ch], 0, false,
                       dec->prev_spec[ch], work, overlap, NULL);
            if (prior_errors)
                for (int i = 0; i < lines; i++) overlap[i] *= fade(prior_errors);
        }
        usac_lpd_decode(lpd, (UsacLpdFrame *)dec->spec[ch], speech_before ? NULL : overlap,
                        dec->prev_window_seq[ch] == EIGHT_SHORT_SEQUENCE, &u->seed[ch], work, out);
    } else {
        imdct_usac(lines, u->kbd, win->sequence, win->shape, dec->prev_window_shape[ch], speech_before,
                   dec->spec[ch], work, overlap, out);
        if (speech_before) usac_lpd_leave(lpd, brief, win->aliasing_data, out);
    }
    dec->prev_window_seq[ch] = win->sequence;
    dec->prev_window_shape[ch] = win->shape;
}

static faad_status decode_unit(faad_decoder *dec, BitReader *bs, bool nested);

/* Makes a frame inside another one readable: neither starts on a byte. */
static BitReader part(const BitReader *bs, uint32_t bits)
{
    BitReader in = *bs;
    uint64_t end = ((uint64_t)in.byte_pos * 8 + in.bit_pos + bits + 7) / 8;
    if (end < in.len) in.len = (uint32_t)end;
    return in;
}

/* The configuration and frames that make the frame carrying them a random access
 * point. They only matter where the state does not come from the frames before. */
static faad_status pre_roll(faad_decoder *dec, BitReader bs)
{
    uint32_t bits = 8 * usac_escaped(&bs, 4, 4, 8);

    if (bits) {
        BitReader in = part(&bs, bits);
        UsacConfig cfg;
        faad_status st = read_config(&in, &cfg);
        if (st == FAAD_OK && memcmp(&cfg, &dec->usac->cfg, sizeof(cfg))) st = configure(dec, &cfg, &in);
        if (st != FAAD_OK) return st == FAAD_ERR_INVALID_ARGUMENT ? FAAD_ERR_DECODE_FAILED : st;
        bits_skip(&bs, bits);
    }
    if (dec->usac->started) return FAAD_OK;
    bits_skip(&bs, 2); /* the output is not cross-faded, which is all the first one asks for */
    for (uint32_t n = usac_escaped(&bs, 2, 4, 0); n; n--) {
        uint32_t len = bits_get(&bs, 16);
        if (len == 65535) len += bits_get(&bs, 16);
        BitReader in = part(&bs, 8 * len);
#ifdef FAAD_STATS
        faadUsacCounts keep = g_faadStats.unit; /* pre-roll frames are not output */
#endif
        if (decode_unit(dec, &in, true) == FAAD_ERR_NO_MEMORY) return FAAD_ERR_NO_MEMORY;
#ifdef FAAD_STATS
        g_faadStats.unit = keep;
#endif
        bits_skip(&bs, 8 * len);
    }
    return bs.overread ? FAAD_ERR_DECODE_FAILED : FAAD_OK;
}

#ifdef FAAD_STATS
static void count_extension(const UsacElement *el, uint32_t payload, uint32_t bits)
{
    faadUsacCounts *n = &g_faadStats.unit;
    n->ext_bits += bits;
    if (!payload) return;
    n->ext++;
    n->fill += el->ext_type == 0;
    n->preroll += el->ext_type == USAC_EXT_PRE_ROLL;
    n->drc += el->ext_type == USAC_EXT_DRC;
}

/* Adds a good access unit to the totals. */
static void count_unit(uint32_t bytes)
{
    faadUsacCounts *unit = &g_faadStats.unit;
    uint64_t *to = (uint64_t *)&g_faadStats.usac;
    const uint64_t *from = (const uint64_t *)unit;
    unit->bits = 8ull * bytes;
    for (size_t i = 0; i < sizeof(*unit) / sizeof(*to); i++) to[i] += from[i];
    FILE *df = faad_dump_file();
    if (df) fprintf(df, "UB %u %llu %llu %llu %llu %llu\n", g_faadStats.totalFrames,
                    (unsigned long long)unit->bits, (unsigned long long)unit->core_bits,
                    (unsigned long long)unit->sbr_bits, (unsigned long long)unit->cue_bits,
                    (unsigned long long)unit->ext_bits);
}
#endif

/* Damaged scalefactors and TNS filters can blow a frame up beyond the range of
 * float, and the recursive filters of parametric stereo never forget a NaN.
 * Full scale is below 1e9. */
static bool plausible(const float *x, int n)
{
    const union { float value; uint32_t bits; } limit = { 1e12f };
    uint32_t top = 0;

    for (int i = 0; i < n; i++) {
        union { float value; uint32_t bits; } v = { x[i] };
        v.bits &= 0x7fffffffu; /* as an integer NaN is large as well */
        top = v.bits > top ? v.bits : top;
    }
    return top < limit.bits;
}

static faad_status decode_unit(faad_decoder *dec, BitReader *bs, bool nested)
{
    UsacDecoder *u = dec->usac;
    bool independent = usac_flag(bs);
    const UsacWindow *win[MAX_CHANNELS] = { NULL };
    uint32_t ch = 0;
#ifndef FAAD_DISABLE_UNIDRC
    BitReader gains = *bs;
    uint32_t gain_bits = 0;
#endif

    if (!independent && !u->started) return FAAD_ERR_DECODE_FAILED;
    for (int i = 0; i < u->cfg.n_elements; i++) {
        const UsacElement *el = &u->cfg.elem[i];
        UsacCoreState *st = &u->elem[i];
        if (el->type == USAC_ELEM_EXT) {
            bool whole;
#ifdef FAAD_STATS
            uint32_t mark = bits_get_consumed(bs);
#endif
            uint32_t bits = usac_extension_bits(bs, el, &whole);
            if (i == 0 && el->ext_type == USAC_EXT_PRE_ROLL && bits && whole && independent && !nested) {
                faad_status status = pre_roll(dec, part(bs, bits));
                if (status != FAAD_OK) return status;
                u = dec->usac;
                el = &u->cfg.elem[0];
                if (el->type != USAC_ELEM_EXT) return FAAD_ERR_DECODE_FAILED;
            }
#ifndef FAAD_DISABLE_UNIDRC
            else if (u->drc && el->ext_type == USAC_EXT_DRC && whole) {
                gains = *bs;
                gain_bits = bits;
            }
#endif
            bits_skip(bs, bits);
#ifdef FAAD_STATS
            count_extension(el, bits, bits_get_consumed(bs) - mark);
#endif
            continue;
        }
        u->started = false; /* until the frame is complete */
#ifdef FAAD_STATS
        g_faadStats.unit.single += el->type == USAC_ELEM_SINGLE;
        g_faadStats.unit.pair += el->type == USAC_ELEM_PAIR;
        g_faadStats.unit.lfe += el->type == USAC_ELEM_LFE;
        uint32_t mark = bits_get_consumed(bs);
#endif
        if (usac_core_element(bs, &u->cfg, el, st, independent, &u->seed[ch], &dec->spec[ch],
                              &dec->prev_spec[ch], (UsacCoreScratch *)dec->scratch, &u->lpd[ch]) != USAC_OK)
            return FAAD_ERR_DECODE_FAILED;
        for (int c = 0; c < (el->type == USAC_ELEM_PAIR && el->stereo_mode != 1 ? 2 : 1); c++)
            if (!st->prev[c].linear_prediction && !plausible(dec->spec[ch + c], u->cfg.core_lines))
                return FAAD_ERR_DECODE_FAILED;
#ifdef FAAD_STATS
        g_faadStats.unit.core_bits += bits_get_consumed(bs) - mark;
        mark = bits_get_consumed(bs);
        uint64_t cued = g_faadStats.unit.cue_bits;
#endif
#ifndef FAAD_DISABLE_SBR
        if (u->sbr[ch] && el->type != USAC_ELEM_LFE) {
            faad_status status = usac_sbr_read(bs, &u->cfg, el, u->sbr[ch], independent);
            if (status != FAAD_OK) return status;
        }
#endif
#ifdef FAAD_STATS
        g_faadStats.unit.sbr_bits += bits_get_consumed(bs) - mark - (g_faadStats.unit.cue_bits - cued);
#endif
        win[ch++] = &st->prev[0];
        if (el->type == USAC_ELEM_PAIR) win[ch++] = el->stereo_mode == 1 ? NULL : &st->prev[1];
    }
    if (bs->overread) return FAAD_ERR_DECODE_FAILED;

    for (uint32_t c = 0; c < ch; c++)
        if (win[c] && win[c]->linear_prediction && !u->lpd[c]) {
            if (faad_alloc_optional(dec, (void **)&u->lpd[c], sizeof(*u->lpd[c])) != FAAD_OK)
                return FAAD_ERR_NO_MEMORY;
            usac_lpd_init(u->lpd[c], u->cfg.core_lines, u->cfg.core_rate);
        }
    for (uint32_t c = 0; c < ch; c++)
        if (win[c]) synthesize_core(dec, c, win[c], dec->consecutive_errors);

    float (*spec)[FRAME_LEN_LONG] = dec->prev_spec;
    dec->prev_spec = dec->spec;
    dec->spec = spec;
#ifndef FAAD_DISABLE_SBR
    if (u->sbr[0]) usac_sbr_synthesize(dec);
#endif
#ifndef FAAD_DISABLE_UNIDRC
    if (u->drc) usac_drc_frame(u->drc, &gains, gain_bits);
#endif
    dec->consecutive_errors = 0;
    u->started = true;
    return FAAD_OK;
}

/* Fades out what the last good frame had; speech just rings out. */
static void conceal(faad_decoder *dec)
{
    static const uint8_t next_seq[5] = { ONLY_LONG_SEQUENCE, LONG_STOP_SEQUENCE, EIGHT_SHORT_SEQUENCE,
                                         ONLY_LONG_SEQUENCE, LONG_STOP_SEQUENCE };
    const float gain = fade(++dec->consecutive_errors);

    dec->usac->started = false;
    for (uint32_t c = 0; c < dec->num_channels; c++) {
        /* A channel made from cues alone has nothing here, and stays silent. */
        UsacWindow win = { next_seq[dec->prev_window_seq[c]], dec->prev_window_shape[c], false, false };
        if (in_speech(dec->usac, c)) {
            memset(dec->prev_spec[c], 0, sizeof(dec->prev_spec[c]));
            win.sequence = ONLY_LONG_SEQUENCE;
        }
        for (int i = 0; i < FRAME_LEN_LONG; i++) dec->spec[c][i] = dec->prev_spec[c][i] * gain;
        synthesize_core(dec, c, &win, 0);
    }
#ifndef FAAD_DISABLE_SBR
    const UsacConfig *cfg = &dec->usac->cfg;
    for (int i = 0, c = 0; dec->usac->sbr[0] && i < cfg->n_elements; i++) {
        if (cfg->elem[i].type == USAC_ELEM_EXT) continue;
        usac_sbr_conceal(&cfg->elem[i], dec->usac->sbr[c], gain == 0.0f);
        c += cfg->elem[i].type == USAC_ELEM_PAIR ? 2 : 1;
    }
    if (dec->usac->sbr[0]) usac_sbr_synthesize(dec);
#endif
#ifndef FAAD_DISABLE_UNIDRC
    if (dec->usac->drc) usac_drc_frame(dec->usac->drc, NULL, 0);
#endif
}

/* A pre-roll can bring another configuration, as streams of adaptive bitrate do
 * where SBR sets in. The buffer is only announced once. */
uint32_t usac_longest_frame(const faad_decoder *dec)
{
    const UsacConfig *cfg = &dec->usac->cfg;
    if (cfg->elem[0].type != USAC_ELEM_EXT || cfg->elem[0].ext_type != USAC_EXT_PRE_ROLL) return cfg->output_lines;
#ifdef FAAD_DISABLE_SBR
    return FRAME_LEN_LONG;
#else
    return 4 * FRAME_LEN_LONG;
#endif
}

uint32_t usac_flags(const faad_decoder *dec)
{
    const UsacConfig *cfg = &dec->usac->cfg;
    uint32_t flags = cfg->output_lines != cfg->core_lines ? FAAD_FRAME_SBR : 0;
    for (int i = 0; i < cfg->n_elements; i++)
        if (cfg->elem[i].stereo_mode) flags |= FAAD_FRAME_PS;
#ifndef FAAD_DISABLE_UNIDRC
    if (dec->usac->drc && dec->usac->drc->applied) flags |= FAAD_FRAME_DRC;
    if (dec->usac->drc && dec->usac->drc->present) flags |= FAAD_FRAME_DRC_INFO;
#endif
    return flags;
}

faad_status usac_decode(faad_decoder *dec, BitReader *bs, bool *lost)
{
#ifdef FAAD_STATS
    memset(&g_faadStats.unit, 0, sizeof(g_faadStats.unit));
#endif
    faad_status st = decode_unit(dec, bs, false);
#ifdef FAAD_STATS
    if (st == FAAD_OK) count_unit(bs->len);
#endif
    *lost = st == FAAD_ERR_DECODE_FAILED;
    if (*lost) conceal(dec);
    else if (st != FAAD_OK) {
        dec->usac->started = false;
        return st;
    }
#ifndef FAAD_DISABLE_UNIDRC
    if (dec->usac->drc) usac_drc_apply(dec);
#endif
    return FAAD_OK;
}
#endif
