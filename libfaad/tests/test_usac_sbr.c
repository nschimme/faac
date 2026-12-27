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

/* USAC with SBR and parametric stereo through the public interface: one tone in the
 * core, noise of a known level above it, and one level difference between the
 * channels, for every ratio and order of the tools. */
#include "sbr.c" /* the writer needs the band tables and the Huffman books */
#include "usac_writer.h"

typedef struct { int code, mode, lines, bands, out; } Ratio;
static const Ratio ratios[] = { { 2, SBR_USAC_8_3, 768, 41, 2048 }, { 3, SBR_USAC_2_1, 1024, 47, 2048 }, { 4, SBR_USAC_4_1, 1024, 43, 4096 } };

typedef struct { const Ratio *ratio; bool pair; int stereo_mode; bool harmonic; } Setup;

#define TONE 20
#define FRAMES 8
static SBRElement layout; /* what the header in the configuration leads to */
static float pcm[2 * 4096], start[3][2 * 4096];

static void find_layout(int mode)
{
    for (int first = 5; first < 16; first++)
        for (int stop = 13; stop >= 0; stop--) {
            memset(&layout, 0, sizeof(layout));
            layout.mode = (uint8_t)mode;
            layout.start_freq = (uint8_t)first; layout.stop_freq = (uint8_t)stop;
            layout.freq_scale = layout.noise_bands = layout.limiter_bands = layout.limiter_gains = 2;
            layout.alter_scale = layout.interpol_freq = layout.smoothing_mode = 1;
            if (sbr_build_tables(&layout, 48000) && layout.M >= 12) return;
        }
    FT_REQUIRE(!"no layout");
}

static void put_setup(const Setup *s)
{
    begin();
    put(31, 5); put(42 - 32, 6); put(7, 4); put(1, 4);
    put(3, 5); put((uint32_t)s->ratio->code, 3); put(s->pair ? 2 : 1, 5);
    put(0, 4); put(s->pair, 2); put(0, 2);
    put(s->harmonic, 1); put(0, 2); put(layout.start_freq, 4); put(layout.stop_freq, 4); put(0, 2);
    if (s->pair) {
        put((uint32_t)s->stereo_mode, 2);
        if (s->stereo_mode) {
            put(1, 3); put(0, 3); put(0, 2); put(0, 2); put(0, 1); put(0, 1); put(0, 1);
            if (s->stereo_mode > 1) { put(5, 5); put(0, 1); }
        }
    }
    put(0, 1);
}

static void put_zero_deltas(int book, int n)
{
    const SBRHuffBook *b = &sbr_books[book];
    uint32_t code = 0;
    int len = 1, at = 0;
    for (; len <= HB_MAX_LEN; len++) {
        for (at = b->first[len]; at < b->first[len + 1] && b->order[at] != b->offset; at++) ;
        if (at < b->first[len + 1]) break;
        code = (code + (uint32_t)(b->first[len + 1] - b->first[len])) << 1;
    }
    FT_REQUIRE(len <= HB_MAX_LEN);
    while (n-- > 0) put(code + (uint32_t)(at - b->first[len]), len);
}

/* One envelope of the same level in every band, all of it noise. */
static void put_sbr(int channels, uint32_t level, bool indep, bool harmonic)
{
    if (indep) { put(0, 1); put(0, 4); put(0, 1); put(1, 1); }
    else put(0, 1);
    if (channels == 2) put(0, 1);
    for (int c = 0; c < channels && harmonic; c++) put(0, 3);
    for (int c = 0; c < channels; c++) { put(0, 2); put(0, 2); put(1, 1); }
    for (int c = 0; c < channels && !indep; c++) put(0, 2);
    for (int c = 0; c < channels; c++) put(0, 2 * layout.n_q);
    for (int c = 0; c < channels; c++) { put(level, 7); put_zero_deltas(HB_F_ENV_15, layout.n_high - 1); }
    for (int c = 0; c < channels; c++) { put(0, 5); put_zero_deltas(HB_F_ENV_30, layout.n_q - 1); }
    put(0, channels);
}

/* Left 10 dB above right, coherent. */
static void put_cues(bool indep)
{
    if (!indep) put(0, 1);
    put(3, 2); put(0, 1); put(0, 1); put(3, 2); put(1, 1); put(5 + 15, 5);
    put(0, 2);
}

static void put_frame(const Setup *s, uint32_t level, bool indep)
{
    int x[1024] = { 0 }, none[1024] = { 0 };
    bool two = s->pair && s->stereo_mode != 1;
    x[TONE] = 8;
    begin();
    put(indep, 1); put(0, two ? 4 : 2);
    put_plain_channel(s->ratio->lines, s->ratio->bands, 0, 140, indep, x);
    if (two) put_plain_channel(s->ratio->lines, s->ratio->bands, 0, 132, indep, s->stereo_mode ? none : x);
    put_sbr(two && s->stereo_mode != 2 ? 2 : 1, level, indep, s->harmonic);
    if (s->stereo_mode) put_cues(indep);
}

/* Energies of the tone and of all else. */
static void measure(int channel, int channels, int n, const Ratio *r, double e[2])
{
    const double pi = 3.14159265358979323846, w = pi * (TONE + 0.5) / r->out;
    double c = 0, s = 0;
    for (int i = 0; i < n; i++) {
        double v = 32768.0 * pcm[i * channels + channel] * (1 - cos(2 * pi * (i + 0.5) / n)) * 2 / n;
        c += v * cos(w * i); s += v * sin(w * i);
    }
    e[0] = (c * c + s * s) / 2;
    e[1] = 0;
    for (int i = 0; i < n; i++) {
        double v = 32768.0 * pcm[i * channels + channel] - c * cos(w * i) - s * sin(w * i);
        e[1] += v * v / n;
    }
}

static double db(double a, double b) { return 10 * log10(a / b); }

static void test_setup(const Setup *s)
{
    static double alone[4][2]; /* of the core tone without stereo, by ratio */
    int channels = s->pair ? 2 : 1, n = s->ratio->out;
    faad_decoder *dec = NULL;
    faad_config cfg;
    double e[2][2] = { { 0 } }, before[2] = { 0 }, first[2][2] = { { 0 } };
    find_layout(s->ratio->mode);
    put_setup(s);
    faad_config_init(&cfg, sizeof(cfg));
    cfg.stream_format = FAAD_STREAM_RAW;
    cfg.output_format = FAAD_OUTPUT_FLOAT;
    FT_REQUIRE(faad_decoder_open(&cfg, out, bytes(), &dec) == FAAD_OK);

    for (int f = 0; f < 2 * FRAMES + 4; f++) {
        faad_stream_info info = { .struct_size = sizeof(info) };
        uint32_t used, size, flags;
        bool lost = f >= 2 * FRAMES && f < 2 * FRAMES + 3;
        put_frame(s, f < FRAMES ? 28 : 36, f == 0 || f == 2 * FRAMES + 3);
        if (lost) written = 24;
        FT_CHECK_INT(faad_decode_frame(dec, out, bytes(), &used, pcm, sizeof(pcm), &size, &flags), FAAD_OK);
        FT_CHECK_INT(flags & (FAAD_FRAME_SBR | FAAD_FRAME_PS | FAAD_FRAME_CONCEALED),
                     FAAD_FRAME_SBR | (s->stereo_mode ? FAAD_FRAME_PS : 0) | (lost ? FAAD_FRAME_CONCEALED : 0));
        FT_REQUIRE(faad_decoder_get_info(dec, &info) == FAAD_OK);
        FT_CHECK_INT(info.object_type, FAAD_OBJ_XHE_AAC);
        FT_CHECK_INT(info.sample_rate, 48000);
        FT_CHECK_INT(info.frame_samples, n);
        FT_CHECK_INT(info.channels, channels);
        FT_CHECK_INT(size, (uint32_t)(n * channels) * sizeof(float));
        if (f == FRAMES - 1 || f == 2 * FRAMES - 1) {
            for (int c = 0; c < channels; c++) measure(c, channels, n, s->ratio, e[c]);
            if (f == FRAMES - 1) for (int c = 0; c < channels; c++) before[c] = e[c][1];
        }
        if (f == 0) for (int c = 0; c < channels; c++) measure(c, channels, n, s->ratio, first[c]);
        for (int i = 0; i < n * channels; i++) FT_REQUIRE(fabsf(pcm[i]) < 4.0f);
        if (f < 3) memcpy(start[f], pcm, size);
    }
    /* a flush leaves nothing of the past */
    FT_CHECK_INT(faad_decoder_flush(dec), FAAD_OK);
    for (int f = 0; f < 3; f++) {
        uint32_t used, size, flags;
        put_frame(s, 28, f == 0);
        FT_CHECK_INT(faad_decode_frame(dec, out, bytes(), &used, pcm, sizeof(pcm), &size, &flags), FAAD_OK);
        FT_CHECK_INT(memcmp(start[f], pcm, size), 0);
    }
    faad_decoder_close(&dec);

    /* the transposer holds the low band back by a frame */
    for (int c = 0; c < channels; c++) FT_CHECK_INT(db(first[c][0], e[c][0]) < -50, s->harmonic);
    /* 8 steps of 1.5 dB */
    for (int c = 0; c < channels; c++) FT_CHECK_NEAR(db(e[c][1], before[c]), 12.04, 0.5);
    if (!s->pair) {
        alone[s->ratio->mode][0] = e[0][0];
        alone[s->ratio->mode][1] = e[0][1];
        return;
    }
    double *ref = alone[s->ratio->mode];
    FT_CHECK_NEAR(db(e[0][0], e[1][0]), s->stereo_mode ? 10 : 12.04, 0.05);
    FT_CHECK_NEAR(db(s->stereo_mode ? e[0][0] + e[1][0] : e[0][0], ref[0]), 0, 0.05);
    /* noise differs by channel only where it is made after stereo */
    FT_CHECK_NEAR(db(e[0][1], e[1][1]), s->stereo_mode == 1 || s->stereo_mode == 2 ? 10 : 0, 0.7);
}

int main(void)
{
    for (size_t r = 0; r < sizeof(ratios) / sizeof(*ratios); r++) {
        for (int harmonic = 0; harmonic < 2; harmonic++) {
            test_setup(&(Setup){ &ratios[r], false, 0, harmonic });
#if MAX_CHANNELS >= 2
            test_setup(&(Setup){ &ratios[r], true, 0, harmonic });
#ifndef FAAD_DISABLE_PS
            for (int mode = 1; mode < 4; mode++) test_setup(&(Setup){ &ratios[r], true, mode, harmonic });
#endif
#endif
        }
    }
    return ft_done();
}
