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

/* USAC through both libraries: speech frames come back as what was coded, and a
 * CBR stream keeps to the decoder's buffer. With "drc" the stream has compression
 * gains, and the decoder must apply the wanted ones where the level changes. */
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "faac.h"
#include "faad3.h"
#include "ftest.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum { SECONDS = 6, MAX_UNITS = 800, UNIT_BYTES = 6144, OUT_SAMPLES = 2 * 4096 };

typedef struct {
    int units, frame_samples, delay;
    uint32_t bytes[MAX_UNITS];
    bool speech[MAX_UNITS];
    float *pcm;             /* first channel */
    size_t samples;
} Result;

/* Words of voiced sounds, a pulse train through two moving resonances, and of
 * hiss, with pauses in between. */
static float *make_speech(int rate, int channels)
{
    size_t n = (size_t)rate * SECONDS;
    float *pcm = calloc(n * (size_t)channels, sizeof(*pcm));
    uint32_t rng = 5;
    double y[2][2] = {{0}}, phase = 0;

    FT_REQUIRE(pcm);
    for (size_t i = 0; i < n; i++) {
        double t = (double)i / rate, syllable = fmod(t, 0.22) / 0.22, word = fmod(t, 1.7);
        double gate = word < 1.1 ? sin(3.14159265 * syllable) : 0.0, x = 0.0, v = 0.0;
        bool hiss = fmod(t, 0.66) > 0.55;
        phase += (110.0 + 30.0 * sin(5.0 * t)) / rate;
        if (phase >= 1.0) {
            phase -= 1.0;
            x = 1.0;
        }
        if (hiss)
            x = ((double)(ft_rand(&rng) % 2001) - 1000.0) / 9000.0;
        for (int k = 0; k < 2; k++) {
            double f = hiss ? 3000.0 + 1500.0 * k : k ? 1500.0 + 600.0 * sin(7.0 * t) : 500.0 + 200.0 * sin(9.0 * t);
            double r = 0.97, w = 2.0 * 3.14159265 * f / rate, out = x + 2.0 * r * cos(w) * y[k][0] - r * r * y[k][1];
            y[k][1] = y[k][0];
            y[k][0] = out;
            v += out;
        }
        for (int c = 0; c < channels; c++)
            pcm[i * (size_t)channels + (size_t)c] = (float)(0.12 * gate * v * (c ? 0.6 : 1.0));
    }
    return pcm;
}

static uint32_t peak_rate;  /* of the encoder; 0: no limit */
static int damage_from;     /* the units from here that arrive cut in half; 0: none */
enum { DAMAGED = 3 };

/* Returns false if the decoder is built without a tool the stream needs. */
static bool run(const float *pcm, int rate, int channels, enum faac_rate_control control, uint32_t bits, enum faac_drc_profile drc, bool compress, Result *r)
{
    static uint8_t unit[UNIT_BYTES * 2];
    static float out[OUT_SAMPLES];
    faac_params par;
    faac_encoder *enc = NULL;
    faac_encoder_info info = { .struct_size = sizeof(info) };
    faad_config cfg;
    faad_decoder *dec = NULL;
    const uint8_t *asc;
    uint32_t asc_len;
    size_t total = (size_t)rate * SECONDS;

    memset(r, 0, sizeof(*r));
    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = (uint32_t)rate;
    par.channels = (uint32_t)channels;
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.rate_control = control;
    par.bit_rate = bits;
    par.peak_bit_rate = peak_rate;
    par.stream_format = FAAC_STREAM_RAW;
    par.input_format = FAAC_INPUT_FLOAT;
    par.drc_profile = drc;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
    FT_REQUIRE(faac_encoder_asc(enc, &asc, &asc_len) == FAAC_OK);
    FT_REQUIRE(faad_config_init(&cfg, sizeof(cfg)) == FAAD_OK);
    cfg.stream_format = FAAD_STREAM_RAW;
    cfg.output_format = FAAD_OUTPUT_FLOAT;
    if (compress)
        cfg.drc_cut = cfg.drc_boost = 127;
    faad_status opened = faad_decoder_open(&cfg, asc, asc_len, &dec);
    if (opened == FAAD_ERR_UNSUPPORTED) {
        faad_library_info lib = { .struct_size = sizeof(lib) };
        FT_REQUIRE(faad_get_library_info(&lib) == FAAD_OK);
        /* SBR doubles the frame; parametric stereo comes with it */
        FT_REQUIRE(info.frame_samples > 1024 && (!(lib.flags & FAAD_LIB_SBR) || (channels == 2 && !(lib.flags & FAAD_LIB_PS))));
        FT_CHECK(faac_encoder_close(&enc) == FAAC_OK);
        return false;
    }
    FT_REQUIRE(opened == FAAD_OK);
    r->frame_samples = (int)info.frame_samples;
    r->delay = (int)info.encoder_delay;
    r->pcm = calloc(total + 16384, sizeof(*r->pcm));
    FT_REQUIRE(r->pcm);

    for (size_t done = 0;;) {
        uint32_t n = (uint32_t)(total - done < info.frame_samples ? total - done : info.frame_samples), got = 0, used = 0, written = 0, flags = 0;
        FT_REQUIRE(faac_encoder_encode(enc, n ? pcm + done * (size_t)channels : NULL, n * (uint32_t)channels, unit, sizeof(unit), &got) == FAAC_OK);
        done += n;
        if (!got && !n)
            break;
        if (!got)
            continue;
        FT_REQUIRE(r->units < MAX_UNITS);
        /* independent, pre-roll, speech; the first unit has a pre-roll in between */
        r->speech[r->units] = r->units && channels == 1 && unit[0] >> 5 & 1;
        r->bytes[r->units++] = got;
        bool damaged = damage_from && r->units > damage_from && r->units <= damage_from + DAMAGED;
        FT_REQUIRE(faad_decode_frame(dec, unit, damaged ? got / 2 : got, &used, out, sizeof(out), &written, &flags) == FAAD_OK);
        if (damaged)
            FT_CHECK(flags & FAAD_FRAME_CONCEALED);
        else if (!damage_from)
            FT_CHECK(!(flags & (FAAD_FRAME_CONCEALED | FAAD_FRAME_DEGRADED)));
        for (uint32_t i = 0; i < written / sizeof(*out); i += (uint32_t)channels)
            if (r->samples < total + 16384)
                r->pcm[r->samples++] = out[i];
    }
    FT_CHECK(faac_encoder_close(&enc) == FAAC_OK);
    FT_CHECK(faad_decoder_close(&dec) == FAAD_OK);
    return true;
}

/* The buffer holds 6144 bits per channel, so the sum of bits sent less bits nominal
 * must stay in a window of that less one frame. Where it starts is the encoder's choice. */
static void check_buffer(const Result *r, int rate, int channels, uint32_t bits)
{
    double nominal = (double)bits * r->frame_samples / rate, room = 6144.0 * channels - nominal;
    double ahead = 0.0, high = 0.0, low = 0.0;

    for (int i = 0; i < r->units; i++) {
        ahead += 8.0 * r->bytes[i] - nominal;
        high = fmax(high, ahead);
        low = fmin(low, ahead);
    }
    room += 1e-6; /* rounding adds up */
    if (high - low > room)
        fprintf(stderr, "%d Hz, %d channels, %u bit/s: strayed %.3f bits, room for %.3f\n", rate, channels, bits, high - low, room);
    FT_CHECK(high - low <= room);
}

/* The decoder's gain in dB over the samples before a point of the input. */
static double gain_before(const Result *on, const Result *off, int at)
{
    enum { SPAN = 128 };
    double a = 1e-20, b = 1e-20;

    FT_REQUIRE(at + off->delay >= SPAN && (size_t)(at + off->delay) <= off->samples && off->samples == on->samples);
    for (int i = at + off->delay - SPAN; i < at + off->delay; i++) {
        a += on->pcm[i] * on->pcm[i];
        b += off->pcm[i] * off->pcm[i];
    }
    return 10.0 * log10(a / b);
}

/* A tone 10 dB above the reference level, 30 dB below it and back. */
static void check_gains(int rate, int channels, uint32_t bits, bool applied)
{
    int total = rate * SECONDS, drop = rate * 2, rise = rate * 9 / 2 / 2048 * 2048;
    float *pcm = malloc((size_t)total * (size_t)channels * sizeof(*pcm));
    Result on, off;

    FT_REQUIRE(pcm);
    for (int i = 0; i < total * channels; i++) {
        int t = i / channels;
        double level = t >= drop && t < rise ? -50.0 : -10.0;
        /* loudness adds up the channels */
        pcm[i] = (float)(pow(10.0, (level - 10.0 * log10(channels)) / 20.0) * sin(2.0 * 3.14159265 * 997.0 * t / rate));
    }
    if (!run(pcm, rate, channels, FAAC_RC_CBR, bits, FAAC_DRC_SPEECH, true, &on)) {
        free(pcm);
        return;
    }
    run(pcm, rate, channels, FAAC_RC_CBR, bits, FAAC_DRC_SPEECH, false, &off);
    check_buffer(&on, rate, channels, bits);
    if (applied) {
        /* The gain falls over one frame, which ends a frame ahead of the onset, or
         * 736 to 992 samples ahead with SBR. A frame early or late misses one of these. */
        double cut = gain_before(&on, &off, drop - 3 * on.frame_samples);
        double boost = gain_before(&on, &off, rise - (on.frame_samples > 1024 ? 3200 : 2304));
        double onset = gain_before(&on, &off, rise), end = gain_before(&on, &off, total - 2048);
        fprintf(stderr, "%d Hz, %d channels, %u bit/s: %.2f %.2f %.2f %.2f dB\n", rate, channels, bits, cut, boost, onset, end);
        FT_CHECK_NEAR(cut, -4.25, 0.3);
        FT_CHECK_NEAR(end, -4.25, 0.3);
        FT_CHECK_NEAR(boost, 14.0, 1.2);
        FT_CHECK(onset < 8.0);
    }
    free(on.pcm);
    free(off.pcm);
    free(pcm);
}

typedef struct { int rate, channels; uint32_t bits; } Mode;

static int check_drc(const Mode *modes, size_t count, uint32_t max_channels)
{
    static const Mode extremes[] = {
        {48000, 1, 13000}, {48000, 2, 13000}, {8000, 1, 40000}, {48000, 1, 280000}, {48000, 2, 320000},
    };
    faac_params par;
    faac_encoder *enc = NULL;
    faac_encoder_info info = { .struct_size = sizeof(info) };
    faac_library_info lib = { .struct_size = sizeof(lib) };
    faad_library_info dec_lib = { .struct_size = sizeof(dec_lib) };

    FT_REQUIRE(faac_get_library_info(&lib) == FAAC_OK);
    FT_REQUIRE(faad_get_library_info(&dec_lib) == FAAD_OK);
    FT_REQUIRE(faac_params_init(&par, sizeof(par)) == FAAC_OK);
    par.sample_rate = 48000;
    par.channels = 1;
    par.drc_profile = FAAC_DRC_FILM;
    /* gains for one kind of stream do not promise them for the other */
    FT_CHECK_INT(faac_encoder_open(&par, &enc), lib.flags & FAAC_LIB_DRC ? FAAC_OK : FAAC_ERR_UNSUPPORTED);
    faac_encoder_close(&enc);
    par.object_type = FAAC_OBJ_XHE_AAC;
    par.stream_format = FAAC_STREAM_RAW;
    FT_REQUIRE(faac_encoder_open(&par, &enc) == FAAC_OK);
    FT_REQUIRE(faac_encoder_get_info(enc, &info) == FAAC_OK);
    faac_encoder_close(&enc);
    if (info.drc_profile == FAAC_DRC_OFF)
        return ft_failures ? 1 : 77;

    for (size_t m = 0; m < count + sizeof(extremes) / sizeof(extremes[0]); m++) {
        Mode mode = m < count ? modes[m] : extremes[m - count];
        Result r;
        if (mode.channels > (int)max_channels)
            continue;
        float *pcm = make_speech(mode.rate, mode.channels);
        bool decoded = run(pcm, mode.rate, mode.channels, FAAC_RC_CBR, mode.bits, FAAC_DRC_MUSIC, true, &r);
        if (decoded)
            check_buffer(&r, mode.rate, mode.channels, mode.bits);
        free(r.pcm);
        free(pcm);
        if (decoded && m < count)
            check_gains(mode.rate, mode.channels, mode.bits, dec_lib.flags & FAAD_LIB_UNIDRC);
    }
    return dec_lib.flags & FAAD_LIB_UNIDRC || ft_failures ? ft_done() : 77;
}

/* A voiced pulse train with moving pitch and pauses jumping up by 46 dB:
 * what comes before must not get much louder (measured after warmup). */
static void check_attacks(int rate, uint32_t bits)
{
    size_t n = (size_t)rate * SECONDS, period = (size_t)rate / 3 + 37, ms = (size_t)rate / 1000, at = 0;
    float *pcm = calloc(n, sizeof(*pcm));
    double phase = 0.0, y[2][2] = {{0}}, best = 0.0, before = 1e-9, source = 1e-9;
    Result r;

    FT_REQUIRE(pcm);
    for (size_t i = 0; i < n; i++) {
        size_t pos = i % period;
        double t = (double)i / rate, x = 0.0, v = 0.0;
        phase += (110.0 + 30.0 * sin(5.0 * t)) / rate;
        if (phase >= 1.0) {
            phase -= 1.0;
            x = 1.0;
        }
        for (int k = 0; k < 2; k++) {
            double f = k ? 1500.0 + 600.0 * sin(7.0 * t) : 500.0 + 200.0 * sin(9.0 * t);
            double rp = 0.97, w = 2.0 * M_PI * f / rate;
            double out = x + 2.0 * rp * cos(w) * y[k][0] - rp * rp * y[k][1];
            y[k][1] = y[k][0];
            y[k][0] = out;
            v += out;
        }
        pcm[i] = (float)(0.08 * v * (pos < period / 2 ? 0.005 : 1.0));
    }
    FT_REQUIRE(run(pcm, rate, 1, FAAC_RC_CBR, bits, FAAC_DRC_OFF, false, &r));
    for (size_t delay = 0; delay <= 4096; delay += 64) {
        double c = 0.0;
        for (size_t i = 0; i < n && i + delay < r.samples; i++)
            c += r.pcm[i + delay] * pcm[i];
        if (c > best) {
            best = c;
            at = delay;
        }
    }
    for (size_t jump = period / 2; jump + at < r.samples && jump < n; jump += period) {
        if (jump < (size_t)rate)
            continue;
        for (size_t i = jump - 6 * ms; i < jump - ms; i++) {
            before += r.pcm[i + at] * r.pcm[i + at];
            source += pcm[i] * pcm[i];
        }
    }
    fprintf(stderr, "%.1f dB too loud before attacks\n", 10.0 * log10(before / source));
    FT_CHECK(before < 20.0 * source);
    free(r.pcm);
    free(pcm);
}

/* Units lost amid speech: the output keeps its length, does not get loud, and is
 * back two units after the next independent one. Only made-up noise may differ. */
static void check_loss(int rate, uint32_t bits)
{
    enum { RECOVERY = 32 + 2 };
    float *pcm = make_speech(rate, 1), top = 0.0f, high = 0.0f;
    double off = 0.0, sum = 1e-9;
    Result whole, r;

    FT_REQUIRE(run(pcm, rate, 1, FAAC_RC_CBR, bits, FAAC_DRC_OFF, false, &whole));
    for (damage_from = whole.units / 4; damage_from < whole.units && !whole.speech[damage_from - 1]; damage_from++)
        ;
    FT_REQUIRE(damage_from + DAMAGED + RECOVERY < whole.units);
    FT_REQUIRE(run(pcm, rate, 1, FAAC_RC_CBR, bits, FAAC_DRC_OFF, false, &r));
    FT_CHECK(r.samples == whole.samples);
    for (size_t i = 0; i < r.samples && i < whole.samples; i++) {
        FT_REQUIRE(isfinite(r.pcm[i]));
        top = fmaxf(top, fabsf(whole.pcm[i]));
        high = fmaxf(high, fabsf(r.pcm[i]));
        if (i < (size_t)(damage_from + DAMAGED + RECOVERY) * (size_t)r.frame_samples)
            continue;
        sum += whole.pcm[i] * whole.pcm[i];
        off += (r.pcm[i] - whole.pcm[i]) * (r.pcm[i] - whole.pcm[i]);
    }
    fprintf(stderr, "units %d on lost at %d Hz: peak %.3f, %.3f without; %.1f dB off after\n", damage_from, rate, high, top, 10.0 * log10(off / sum + 1e-12));
    FT_CHECK(high < 2.0f * top);
    FT_CHECK(off < 0.01 * sum);
    damage_from = 0;
    free(r.pcm);
    free(whole.pcm);
    free(pcm);
}

/* No unit may take more than the peak rate allows. */
static void check_peak(int rate, uint32_t bits, uint32_t peak)
{
    float *pcm = make_speech(rate, 1);
    int speech = 0;
    Result r;

    peak_rate = peak;
    FT_REQUIRE(run(pcm, rate, 1, FAAC_RC_ABR, bits, FAAC_DRC_OFF, false, &r));
    peak_rate = 0;
    for (int i = 0; i < r.units; i++) {
        speech += r.speech[i];
        if (8.0 * r.bytes[i] * rate > (double)peak * r.frame_samples + 8.0 * rate)
            fprintf(stderr, "unit %d of %d Hz: %u bytes\n", i, rate, r.bytes[i]);
        FT_CHECK(8.0 * r.bytes[i] * rate <= (double)peak * r.frame_samples + 8.0 * rate);
    }
    FT_CHECK(speech > 0);
    free(r.pcm);
    free(pcm);
}

/* A steady tone on one side and clicks on the other, which want different blocks. */
static void check_unlike_channels(int rate, uint32_t bits)
{
    size_t n = (size_t)rate * SECONDS;
    float *pcm = malloc(2 * n * sizeof(*pcm));
    Result r;

    FT_REQUIRE(pcm);
    for (size_t i = 0; i < n; i++) {
        pcm[2 * i] = (float)(0.3 * sin(2.0 * M_PI * 440.0 * (double)i / rate));
        pcm[2 * i + 1] = i % 5003 < 20 ? 0.8f : 0.0f;
    }
    if (run(pcm, rate, 2, FAAC_RC_CBR, bits, FAAC_DRC_OFF, false, &r))
        check_buffer(&r, rate, 2, bits);
    free(r.pcm);
    free(pcm);
}

/* Struck tones, one where SBR usually is: the encoder must notice and code it. */
static void check_bells(int rate)
{
    static const double hz[] = {1210.0, 3370.0, 8930.0};
    size_t n = (size_t)rate * SECONDS, period = (size_t)rate / 3 + 37;
    float *pcm = calloc(2 * n, sizeof(*pcm));
    double best = -100.0;
    Result r;

    FT_REQUIRE(pcm);
    for (size_t i = 0; i < n; i++) {
        double t = (double)(i % period) / rate, x = 0.0;
        for (int k = 0; k < 3; k++)
            x += 0.15 * exp(-6.0 * t) * sin(2.0 * M_PI * hz[k] * t);
        pcm[2 * i] = pcm[2 * i + 1] = (float)x;
    }
    if (!run(pcm, rate, 2, FAAC_RC_ABR, 48000, FAAC_DRC_OFF, false, &r)) {
        free(pcm);
        return;
    }
    for (size_t delay = 0; delay <= 8192; delay++) {
        double e = 0.0, s = 1e-9;
        for (size_t i = n / 2; i < n / 2 + (size_t)rate / 2 && i + delay < r.samples; i++) {
            double d = r.pcm[i + delay] - pcm[2 * i];
            e += d * d;
            s += pcm[2 * i] * pcm[2 * i];
        }
        best = fmax(best, 10.0 * log10(s / (e + 1e-9)));
    }
    fprintf(stderr, "bells at %d Hz: %.1f dB\n", rate, best);
    FT_CHECK(best > 10.0);
    free(r.pcm);
    free(pcm);
}

int main(int argc, char **argv)
{
    static const Mode modes[] = {
        {16000, 1, 12000}, {16000, 1, 16000}, {16000, 1, 24000}, {24000, 1, 16000}, {24000, 1, 32000}, {48000, 1, 24000},
        {48000, 2, 16000}, {48000, 2, 24000}, {44100, 2, 32000}, {48000, 2, 48000}, {32000, 2, 128000},
    };
    faac_library_info lib = { .struct_size = sizeof(lib) };
    FT_REQUIRE(faac_get_library_info(&lib) == FAAC_OK);
    if (argc > 1 && !strcmp(argv[1], "drc"))
        return check_drc(modes, sizeof(modes) / sizeof(modes[0]), lib.max_channels);

    check_attacks(24000, 24000);
    check_loss(16000, 16000);
    check_loss(24000, 24000);
    check_peak(16000, 16000, 20000);
    check_peak(24000, 24000, 32000);
    if (lib.max_channels >= 2) {
        check_unlike_channels(48000, 32000);
        check_unlike_channels(44100, 96000);
        check_bells(44100);
        check_bells(48000);
    }

    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        int rate = modes[m].rate, channels = modes[m].channels, speech = 0;
        Result r;
        if (channels > (int)lib.max_channels)
            continue;
        float *pcm = make_speech(rate, channels);
        if (!run(pcm, rate, channels, FAAC_RC_CBR, modes[m].bits, FAAC_DRC_OFF, false, &r)) {
            free(pcm);
            continue;
        }
        check_buffer(&r, rate, channels, modes[m].bits);
        for (int i = 0; i < r.units; i++)
            speech += r.speech[i];
        /* two thirds of the signal are words, and more than half of those must be found */
        if (rate <= 24000)
            FT_CHECK(speech > r.units / 3 && speech < r.units * 4 / 5);
        if (rate <= 24000) {
            double best = 0.0;
            size_t n = (size_t)rate * SECONDS;
            for (size_t delay = 0; delay <= 4096; delay += 512) {
                double e = 0.0, s = 1e-9;
                for (size_t i = 0; i < n && i + delay < r.samples; i++) {
                    double d = r.pcm[i + delay] - pcm[i];
                    e += d * d;
                    s += pcm[i] * pcm[i];
                }
                best = fmax(best, s / (e + 1e-9));
            }
            fprintf(stderr, "%u bit/s: %d of %d units speech, SNR %.1f dB\n", modes[m].bits, speech, r.units, 10.0 * log10(best));
            FT_CHECK(best > 4.0);
        }
        free(r.pcm);
        free(pcm);
    }
    /* Extremes that hold for speech by their changing level. */
    for (int kind = 0; kind < 10; kind++) {
        int rate = kind < 5 ? 16000 : 24000;
        size_t n = (size_t)rate * SECONDS;
        float *pcm = malloc(n * sizeof(*pcm));
        uint32_t rng = 3;
        Result r;
        FT_REQUIRE(pcm);
        for (size_t i = 0; i < n; i++) {
            bool loud = i / 900 % 3 != 0;
            double v = kind % 5 == 0 ? 256.0 * sin(0.3 * (double)i) : kind % 5 == 1 ? (i % 90 ? 0.0 : 200.0)
                     : kind % 5 == 2 ? 256.0 * ((double)(ft_rand(&rng) % 2001) / 1000.0 - 1.0) : kind % 5 == 3 ? 1e-7 : (i & 1 ? 1.0 : -1.0);
            pcm[i] = (float)(loud ? v : 0.0);
        }
        run(pcm, rate, 1, FAAC_RC_CBR, 16000, FAAC_DRC_OFF, false, &r);
        check_buffer(&r, rate, 1, 16000);
        for (size_t i = 0; i < r.samples; i++)
            FT_REQUIRE(isfinite(r.pcm[i]));
        free(r.pcm);
        free(pcm);
    }
    /* Words after a long pause, for which an average bitrate has saved up. */
    {
        enum { RATE = 24000 };
        float *pcm = make_speech(RATE, 1);
        Result r;
        memset(pcm, 0, 4 * RATE * sizeof(*pcm));
        run(pcm, RATE, 1, FAAC_RC_ABR, 32000, FAAC_DRC_OFF, false, &r);
        FT_CHECK(r.units > 0);
        free(r.pcm);
        free(pcm);
    }
    return ft_done();
}
