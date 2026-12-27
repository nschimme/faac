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

/* USAC through the public interface, with streams made here. */
#include "usac_lpd.c" /* the encoder below needs the shape of a set of frequencies */
#include "usac_writer.h"
#include <math.h>

/* of the long windows, at 48 kHz */
#define BANDS(lines) ((lines) == 1024 ? 49 : 41)

static const double pi = 3.14159265358979323846;

typedef struct { const char *elements; int layout, lines; bool pre_roll; } StreamConfig;

/* elements: one letter each, s(ingle), p(air), l(fe) or x (extension) */
static void put_config(const StreamConfig *c)
{
    static const char kinds[] = "splx";
    put(3, 5); /* 48 kHz */
    put(c->lines == 1024, 3);
    put((uint32_t)c->layout, 5);
    put_esc((uint32_t)strlen(c->elements) - 1, 4, 8, 16);
    for (const char *e = c->elements; *e; e++) {
        uint32_t type = (uint32_t)(strchr(kinds, *e) - kinds);
        put(type, 2);
        if (type < 2) put(0, 2);
        else if (type == 3) { put_esc(c->pre_roll ? 3 : 9, 4, 8, 16); put(0, 4); put(0, 1); put(0, 1); }
    }
    put(0, 1);
}

static void put_asc(const StreamConfig *c)
{
    begin();
    put(31, 5); put(42 - 32, 6); put(7, 4); put(1, 4); /* the rate and channels here do not count */
    put_config(c);
}

static faad_decoder *open_asc(faad_status want)
{
    faad_decoder *dec = NULL;
    faad_config cfg;
    faad_config_init(&cfg, sizeof(cfg));
    cfg.stream_format = FAAD_STREAM_RAW;
    cfg.output_format = FAAD_OUTPUT_FLOAT;
    FT_CHECK_INT(faad_decoder_open(&cfg, out, bytes(), &dec), want);
    FT_REQUIRE((dec != NULL) == (want == FAAD_OK));
    return dec;
}

static faad_decoder *open_stream(const StreamConfig *c)
{
    put_asc(c);
    return open_asc(FAAD_OK);
}

static float pcm[8 * 2048];
static uint32_t frame_flags;

/* Decodes what has been written and returns the samples per channel. */
static uint32_t decode(faad_decoder *dec)
{
    uint32_t used = 0, size = 0;
    faad_stream_info info = { .struct_size = sizeof(info) };
    FT_CHECK_INT(faad_decode_frame(dec, out, bytes(), &used, pcm, sizeof(pcm), &size, &frame_flags), FAAD_OK);
    FT_CHECK_INT(used, bytes());
    FT_REQUIRE(faad_decoder_get_info(dec, &info) == FAAD_OK);
    FT_CHECK_INT(size, info.channels * info.frame_samples * sizeof(float));
    return info.frame_samples;
}

static double energy(uint32_t ch, uint32_t channels, uint32_t n)
{
    double sum = 0;
    for (uint32_t i = 0; i < n; i++) sum += (double)pcm[i * channels + ch] * pcm[i * channels + ch];
    return sum;
}

/* An element with one line set in each channel. */
static void put_tone(const StreamConfig *c, char type, uint32_t gain, bool indep)
{
    int x[1024] = { 0 };
    x[20] = 8;
    if (type == 'x') { put(0, 1); return; }
    if (type != 'l') put(0, 1);
    if (type == 'p') put(0, 3); /* frequency domain, no TNS, separate windows */
    else if (type == 's') put(0, 1);
    if (type == 's' || type == 'l') { put_plain_channel(c->lines, BANDS(c->lines), 0, gain, indep, x); return; }
    put_plain_channel(c->lines, BANDS(c->lines), 0, gain, indep, x);
    put_plain_channel(c->lines, BANDS(c->lines), 0, gain + 4, indep, x);
}

static void tone_frame(const StreamConfig *c, uint32_t gain, bool indep)
{
    begin();
    put(indep, 1);
    for (const char *e = c->elements; *e; e++) put_tone(c, *e, gain + 8 * (uint32_t)(e - c->elements), indep);
}

/* ---- a signal across all ways into and out of the linear-prediction mode ---- */

static double amplitude;
static double signal_at(double t, int N)
{
    return amplitude * (sin(pi / N * 5.2 * t + 0.3) + 0.2 * sin(pi / N * 60.7 * t));
}

/* The transform of N lines of the signal from t0 on, with sine slopes of the given
 * lengths around the two folding points. */
static void analyze(double t0, int N, int size, int left, int right, double *X)
{
    for (int k = 0; k < N; k++) X[k] = 0;
    for (int n = 0; n < 2 * N; n++) {
        double l = n + 0.5 - (N - left) / 2.0, r = 2 * N - n - 0.5 - (N - right) / 2.0, w = signal_at(t0 + n, size);
        if (l <= 0 || r <= 0) continue;
        if (l < left) w *= sin(pi / 2 * l / left);
        if (r < right) w *= sin(pi / 2 * r / right);
        for (int k = 0; k < N; k++) X[k] += w * cos(pi / N * (n + 0.5 + N / 2.0) * (k + 0.5));
    }
}

/* before, after: slope lengths of the normal frames next to the other mode */
static void put_normal(double t0, int N, int sequence, int before, int after, bool indep)
{
    static double X[1024];
    static int x[1024];
    double peak = 0;
    int gain = 100;
    if (sequence == EIGHT_SHORT_SEQUENCE)
        for (int w = 0; w < 8; w++)
            analyze(t0 + 7 * N / 16 + w * N / 8, N / 8, N, N / 8, N / 8, X + w * N / 8);
    else
        analyze(t0, N, N, before, after, X);
    for (int k = 0; k < N; k++) peak = fmax(peak, fabs(X[k] *= 2)); /* the inverse has 1/N, not 2/N */
    while (pow(peak * pow(2, (100 - gain) / 4.0), 0.75) > 8000) gain++;
    for (int k = 0; k < N; k++)
        x[k] = (int)copysign(pow(fabs(X[k]) * pow(2, (100 - gain) / 4.0), 0.75) + 0.4, X[k]);
    begin();
    put(indep, 1); put(0, 2);
    put_plain_channel(N, BANDS(N), sequence, (uint32_t)gain, indep, x);
}

/* One transform block from t0 on; sets the amplitude to what a gain step can express. */
static void put_block(double t0, int N, int before, int after, bool set_amplitude)
{
    static double X[1024];
    static int x[1024];
    static UsacAcRow row;
    static UsacLpdFrame set40;
    float aw[ORDER + 1];
    Shape shape;
    double sum = 0, peak = 0, index = 0;
    for (int i = 0; i < 16; i++) set40.set[4][i] = USAC_LPD_FREQ_UNIT * (float)usac_lpd_freq[40][i];
    shape_from_set(&shape, set40.set[4]);
    weighted(shape.a, aw);
    if (set_amplitude) amplitude = 5000;
    for (int again = set_amplitude; again >= 0; again--) {
        analyze(t0, N, N, before, after, X);
        sum = 0;
        for (int k = 0; k < N; k++) {
            float angle = (float)(pi * (k / 16 + 0.5) / (N / 16));
            X[k] /= weight_gain(aw, cosf(angle), sinf(angle));
            sum += X[k] * X[k];
            peak = fmax(peak, fabs(X[k]));
        }
        index = 28 * log10(2 * sqrt(sum) / N);
        if (again) amplitude *= pow(10, (round(index) - index) / 28);
    }
    for (int k = 0; k < N; k++) x[k] = (int)lrint(X[k] * 8000 / peak);
    begin();
    put(0, 1); put(1, 1);
    row.lines = 0;
    put_lpd(false, false, N, &row, x, (uint32_t)lrint(index));
}

static void test_transitions(int N, bool brief_before, bool brief_after)
{
    StreamConfig c = { "s", 1, N, false };
    faad_decoder *dec = open_stream(&c);
    int before = brief_before ? N / 8 : N / 4, after = brief_after ? N / 8 : N / 4;
    put_block(2 * N, N, before, after, true);
    for (int f = 0; f < 5; f++) {
        double t0 = f * N, err = 0, sig = 0;
        if (f == 2) put_block(t0, N, before, after, false);
        else if (f == 1) put_normal(t0, N, brief_before ? EIGHT_SHORT_SEQUENCE : LONG_START_SEQUENCE,
                                    brief_before ? 0 : N, before, false);
        else if (f == 3) put_normal(t0, N, brief_after ? EIGHT_SHORT_SEQUENCE : LONG_STOP_SEQUENCE, after, N, false);
        else put_normal(t0, N, f == 0 && brief_before ? LONG_START_SEQUENCE : f == 4 && brief_after ? LONG_STOP_SEQUENCE : 0,
                        f == 4 && brief_after ? N / 8 : N, f == 0 && brief_before ? N / 8 : N, f == 0);
        FT_CHECK_INT(decode(dec), N);
        FT_CHECK_INT(frame_flags & FAAD_FRAME_CONCEALED, 0);
        for (int i = 0; i < N && f; i++) {
            double want = signal_at(t0 + i, N), d = 32768.0 * pcm[i] - want;
            sig += want * want;
            err += d * d;
        }
        if (f && !(err < sig * 1e-5)) {
            fprintf(stderr, "%d lines, short %d %d, frame %d: %.1f dB\n", N, brief_before, brief_after, f, 10 * log10(sig / err));
            ft_failures++;
        }
    }
    faad_decoder_close(&dec);
}

/* Speech cannot be made to measure as easily: in and out of it, twice, with and
 * without what corrects the aliasing. */
static void test_speech(int N)
{
    StreamConfig c = { "s", 1, N, false };
    faad_decoder *dec = open_stream(&c);
    static UsacAcRow row;
    static const char modes[] = "nssnsntsn";
    for (const char *m = modes; *m; m++) {
        bool indep = m == modes, after = m != modes && m[-1] != 'n';
        int x[1024] = { 0 };
        begin();
        put(indep, 1);
        if (*m == 'n') {
            x[20] = 8;
            put(0, 2);
            put_plain_channel(N, BANDS(N), after ? LONG_STOP_SEQUENCE : LONG_START_SEQUENCE, 120, indep, x);
            if (m[1] == 0) { written--; put(1, 1); put(30, 7); put(0, N / 64); }
        } else {
            x[3] = 100;
            put(1, 1);
            put_lpd(indep, after, N, &row, *m == 't' ? x : NULL, 60);
        }
        FT_CHECK_INT(decode(dec), N);
        FT_CHECK_INT(frame_flags & FAAD_FRAME_CONCEALED, 0);
        double e = energy(0, 1, (uint32_t)N);
        FT_CHECK(e > 0 && e < N);
    }
    faad_decoder_close(&dec);
}

/* ---- streams ---- */

static void test_info(void)
{
    static const struct { StreamConfig c; uint32_t channels, mask; } cases[] = {
        { { "s", 1, 1024, false }, 1, 0x4 },
#if MAX_CHANNELS >= 2
        { { "p", 2, 768, false }, 2, 0x3 },
#endif
#if MAX_CHANNELS >= 6
        { { "sppl", 6, 1024, false }, 6, 0x3f }, { { "sppl", 6, 768, false }, 6, 0x3f },
        { { "pspl", 6, 1024, false }, 6, 0 },
        { { "sp", 3, 1024, false }, 3, 0x7 }, { { "sps", 4, 1024, false }, 4, 0x107 },
        { { "spp", 5, 1024, false }, 5, 0x37 },
#endif
#if MAX_CHANNELS >= 8
        { { "sppsl", 11, 1024, false }, 7, 0x13f }, { { "spppl", 12, 1024, false }, 8, 0x63f },
#endif
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        const StreamConfig *c = &cases[i].c;
        faad_decoder *dec = open_stream(c);
        faad_stream_info info = { .struct_size = sizeof(info) };
        for (int f = 0; f < 3; f++) {
            FT_REQUIRE(faad_decoder_get_info(dec, &info) == FAAD_OK);
            FT_CHECK_INT(info.object_type, FAAD_OBJ_XHE_AAC);
            FT_CHECK_INT(info.sample_rate, 48000);
            FT_CHECK_INT(info.frame_samples, c->lines);
            FT_CHECK_INT(info.channels, cases[i].channels);
            FT_CHECK_INT(info.channel_mask, cases[i].mask);
            FT_CHECK(info.max_output_bytes >= info.channels * info.frame_samples * sizeof(float));
            tone_frame(c, 100, f == 0);
            decode(dec);
        }
        /* element k is 12 k dB up, the second channel of a pair another 6 */
        double first = energy(0, info.channels, info.frame_samples);
        for (uint32_t ch = 0; ch < info.channels; ch++) {
            static const int in_wave_order[6] = { 0, 1, -2, 4, 2, 3 };
            int level = cases[i].mask == 0x3f ? in_wave_order[ch] : (int)ch;
            if (cases[i].mask && (cases[i].mask == 0x3f || info.channels < 3))
                FT_CHECK_NEAR(10 * log10(energy(ch, info.channels, info.frame_samples) / first), 6.0206 * level, 0.01);
        }
        faad_decoder_close(&dec);
    }
}

static void test_refusals(void)
{
    static const struct { int bits[8][2]; faad_status want; } bad[] = {
#ifdef FAAD_DISABLE_SBR
        { { { 3, 5 }, { 3, 3 }, { 1, 5 }, { 0, 4 }, { 0, 2 }, { 0, 32 } }, FAAD_ERR_UNSUPPORTED },
#endif
        { { { 3, 5 }, { 1, 3 }, { 1, 5 }, { 0, 4 }, { 1, 2 }, { 0, 3 } }, FAAD_ERR_INVALID_ARGUMENT }, /* a pair for one channel */
        { { { 3, 5 }, { 7, 3 }, { 1, 5 }, { 0, 4 }, { 0, 2 }, { 0, 3 } }, FAAD_ERR_INVALID_ARGUMENT },
        { { { 3, 5 }, { 1, 3 }, { 0, 5 }, { 9, 5 }, { 0, 32 }, { 0, 32 } }, FAAD_ERR_UNSUPPORTED },  /* 9 channels */
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        begin();
        put(31, 5); put(10, 6); put(3, 4); put(2, 4);
        for (int k = 0; k < 8; k++) put((uint32_t)bad[i].bits[k][0], bad[i].bits[k][1]);
        open_asc(bad[i].want);
    }
    put_asc(&(StreamConfig){ "s", 1, 1024, false });
    written = 24;
    open_asc(FAAD_ERR_INVALID_ARGUMENT);
}

static void test_loss(void)
{
    StreamConfig c = { "s", 1, 1024, false };
    faad_decoder *dec = open_stream(&c);
    double level[8];
    /* nothing to start from */
    tone_frame(&c, 120, false);
    decode(dec);
    FT_CHECK(frame_flags & FAAD_FRAME_CONCEALED);
    FT_CHECK(energy(0, 1, 1024) == 0);
    for (int f = 0; f < 8; f++) {
        tone_frame(&c, 120, f == 0 || f == 7);
        if (f == 3) written = 16;
        decode(dec);
        /* frames that build on the lost one are lost as well */
        FT_CHECK_INT(!!(frame_flags & FAAD_FRAME_CONCEALED), f >= 3 && f < 7);
        level[f] = energy(0, 1, 1024);
    }
    FT_CHECK(level[6] > 0 && level[6] < level[4] && level[4] < level[2]);
    faad_decoder_flush(dec);
    tone_frame(&c, 120, false);
    decode(dec);
    FT_CHECK(energy(0, 1, 1024) == 0);
    faad_decoder_close(&dec);
}

/* An independent frame whose first element carries frames and maybe a configuration. */
static void put_pre_roll_frame(const StreamConfig *config, const StreamConfig *c, int frames)
{
    static uint8_t inner[4][4096], whole[8192];
    uint32_t size[4], n;
    for (int f = 0; f < frames; f++) {
        tone_frame(c, 120, f == 0);
        size[f] = bytes();
        FT_REQUIRE(size[f] <= sizeof(inner[f]));
        memcpy(inner[f], out, size[f]);
    }
    begin();
    if (config) {
        begin(); put_config(config); n = bytes(); memcpy(whole, out, n);
        begin(); put_esc(n, 4, 4, 8);
        for (uint32_t i = 0; i < n; i++) put(whole[i], 8);
    } else put(0, 4);
    put(0, 2);
    put_esc((uint32_t)frames, 2, 4, 0);
    for (int f = 0; f < frames; f++) {
        put(size[f], 16);
        for (uint32_t i = 0; i < size[f]; i++) put(inner[f][i], 8);
    }
    n = bytes();
    FT_REQUIRE(n <= sizeof(whole));
    memcpy(whole, out, n);
    begin();
    put(1, 1); put(1, 1); put(0, 1);
    if (n < 255) put(n, 8); else { put(255, 8); put(n - 253, 16); }
    for (uint32_t i = 0; i < n; i++) put(whole[i], 8);
    for (const char *e = c->elements + 1; *e; e++) put_tone(c, *e, 120 + 8 * (uint32_t)(e - c->elements), true);
}

static void test_pre_roll(void)
{
    static float want[1024];
    StreamConfig mono = { "xs", 1, 1024, true }, small = { "xs", 1, 768, true };
    faad_decoder *dec = open_stream(&mono);
    for (int f = 0; f < 4; f++) { tone_frame(&mono, 120, f == 0); decode(dec); }
    memcpy(want, pcm, sizeof(want));

    /* the same samples as in the middle of a stream, right from the start */
    faad_decoder_flush(dec);
    put_pre_roll_frame(NULL, &mono, 2);
    decode(dec);
    FT_CHECK_INT(frame_flags & FAAD_FRAME_CONCEALED, 0);
    FT_CHECK_MEM(pcm, want, sizeof(want));
    faad_decoder_flush(dec);
    put_pre_roll_frame(&mono, &mono, 1);
    decode(dec);
    FT_CHECK_MEM(pcm, want, sizeof(want));
    /* during playback it changes nothing, neither do its frames */
    put_pre_roll_frame(&mono, &mono, 3);
    decode(dec);
    FT_CHECK_MEM(pcm, want, sizeof(want));

    /* another configuration is taken over with the frames that belong to it */
    put_pre_roll_frame(&small, &small, 2);
    FT_CHECK_INT(decode(dec), 768);
    FT_CHECK(frame_flags & FAAD_FRAME_FORMAT_CHANGED);
    memcpy(want, pcm, sizeof(float[768]));
    tone_frame(&small, 120, false);
    decode(dec);
    FT_CHECK_MEM(pcm, want, sizeof(float[768]));

#if MAX_CHANNELS >= 3 && !defined(FAAD_DISABLE_SBR)
    /* the buffer announced for one channel has room for a longer frame as well */
    StreamConfig three = { "xsp", 3, 1024, true };
    put_pre_roll_frame(&three, &three, 1);
    FT_CHECK_INT(decode(dec), 1024);
    FT_CHECK_INT(frame_flags & FAAD_FRAME_CONCEALED, 0);
#endif
    faad_decoder_close(&dec);
}

int main(void)
{
    for (int N = 768; N <= 1024; N += 256) {
        for (int i = 0; i < 4; i++) test_transitions(N, i & 1, i >> 1);
        test_speech(N);
    }
    test_info();
    test_refusals();
    test_loss();
    test_pre_roll();
    return ft_done();
}
