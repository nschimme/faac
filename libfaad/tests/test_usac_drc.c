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

/* MPEG-D DRC: its parts on their own, then through the public interface with streams made here. */
#include "usac_drc.c"
#include "usac_writer.h"

static BitReader reader(void)
{
    BitReader b;
    bits_init(&b, out, bytes());
    return b;
}

static void put_zeros(int n)
{
    while (n--) put(0, 1);
}

static void put_code(const uint16_t *codes, int i)
{
    int len = 0;
    while (codes[i] >> (len + 1)) len++;
    put(codes[i] & (BIT(len) - 1), len);
}

/* ---- code tables ---- */

static void test_codes(void)
{
    static const struct { const uint16_t *codes; int n; } books[3] = { { slope_codes, 15 }, { delta_codes, 25 }, { clip_delta_codes, 49 } };
    for (int t = 0; t < 3; t++) {
        uint32_t space = 0;
        begin();
        for (int i = 0; i < books[t].n; i++) {
            int len = 0;
            while (books[t].codes[i] >> (len + 1)) len++;
            FT_CHECK(len >= 1 && len <= 11);
            space += BIT(11 - len);
            put_code(books[t].codes, i);
        }
        FT_CHECK_INT(space, BIT(11)); /* complete */
        BitReader b = reader();
        for (int i = 0; i < books[t].n; i++) FT_CHECK_INT(read_code(&b, books[t].codes, (uint32_t)books[t].n), i);
        FT_CHECK_INT(bits_get_consumed(&b), written);
    }
    /* one of each from the standard's tables */
    static const struct { int book; uint32_t bits; int len; float value; } known[] = {
        { 0, 0x18, 6, -3.0518f }, { 0, 1, 1, 0.0f }, { 0, 0x87, 9, 0.1953f }, { 0, 0x33, 7, 3.0518f },
        { 1, 0, 4, -2.0f }, { 1, 0xe2, 11, -1.75f }, { 1, 2, 3, 0.0f }, { 1, 0xe, 5, 1.0f },
        { 2, 0x6a, 7, -4.0f }, { 2, 1, 4, 0.0f }, { 2, 0xe, 8, 2.0f }
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(*known); i++) {
        begin();
        put(known[i].bits, known[i].len);
        BitReader b = reader();
        uint32_t code = read_code(&b, books[known[i].book].codes, (uint32_t)books[known[i].book].n);
        float value = known[i].book ? 0.125f * (float)code - (known[i].book == 1 ? 2.0f : 4.0f) : slopes[code];
        FT_CHECK_NEAR(value, known[i].value, 1e-6);
    }
}

/* ---- nodes ---- */

static void put_step(uint32_t steps, int wide)
{
    if (steps == 1) put(0, 2);
    else if (steps < 6) { put(1, 2); put(steps - 2, 2); }
    else if (steps < 14) { put(2, 2); put(steps - 6, 3); }
    else { put(3, 2); put(steps - 14, wide); }
}

/* A linear sequence of n nodes; gain in 1/8 dB, delta to every further node. */
static void put_nodes(int n, int frame_end, const uint32_t *steps, int wide, int gain, int delta)
{
    put(1, 1);
    put_zeros(n - 1); put(1, 1);
    put((uint32_t)frame_end, 1);
    for (int i = 0; i < n - frame_end; i++) put_step(steps[i], wide);
    put(gain < 0, 1); put((uint32_t)abs(gain), 8);
    for (int i = 1; i < n; i++) put_code(delta_codes, delta + 16);
}

static void check_nodes(const DrcSequence *s, int frame, int n, const int *time, const int *gain)
{
    DrcNode node[DRC_MAX_NODES];
    BitReader b = reader();
    FT_CHECK_INT(read_nodes(&b, s, frame, node), n);
    FT_CHECK_INT(bits_get_consumed(&b), written);
    for (int i = 0; i < n; i++) {
        FT_CHECK_INT(node[i].time, time[i]);
        FT_CHECK_INT(node[i].gain, gain[i] * GAIN_CODE);
        FT_CHECK_INT(node[i].slope, SLOPE_ZERO);
    }
}

static void test_nodes(void)
{
    DrcSequence s = { .step = 32, .known = true, .linear = true };
    DrcNode node[DRC_MAX_NODES];

    begin(); put(0, 1); put(1, 1); put(20, 8);
    check_nodes(&s, 1024, 1, (int[]){ 1023 }, (int[]){ -20 });
    begin(); put_nodes(1, 1, NULL, 6, 7, 0);
    check_nodes(&s, 1024, 1, (int[]){ 1023 }, (int[]){ 7 });
    /* one of each kind of step, and the last node at the end of the frame */
    begin(); put_nodes(5, 1, (uint32_t[]){ 1, 3, 9, 15 }, 6, 10, -2);
    check_nodes(&s, 1024, 5, (int[]){ 31, 127, 415, 895, 1023 }, (int[]){ 10, 8, 6, 4, 2 });
    begin(); put_nodes(2, 0, (uint32_t[]){ 1, 1 }, 6, 10, 1);
    check_nodes(&s, 1024, 2, (int[]){ 31, 63 }, (int[]){ 10, 11 });

    /* Late nodes: grid points 40 and 42 of 32 are the previous frame's 8 and 10. The gains
     * are coded in the order of time, so the first ones are theirs. */
    begin(); put_nodes(4, 1, (uint32_t[]){ 4, 36, 2 }, 6, 0, 1);
    check_nodes(&s, 1024, 4, (int[]){ 40 * 32 - 1 - 2048, 42 * 32 - 1 - 2048, 127, 1023 }, (int[]){ 0, 1, 2, 3 });
    begin(); put_nodes(3, 0, (uint32_t[]){ 4, 36, 2 }, 6, 0, 1);
    check_nodes(&s, 1024, 3, (int[]){ 40 * 32 - 1 - 2048, 42 * 32 - 1 - 2048, 127 }, (int[]){ 0, 1, 2 });
    /* a node beyond the next frame does not exist */
    begin(); put_nodes(2, 1, (uint32_t[]){ 65 }, 6, 0, 1);
    BitReader b = reader();
    FT_CHECK_INT(read_nodes(&b, &s, 1024, node), 0);

    /* nodes in the middle of the time steps */
    DrcSequence aligned = s;
    aligned.aligned = true;
    begin(); put_nodes(2, 1, (uint32_t[]){ 1 }, 6, 0, 1);
    check_nodes(&aligned, 1024, 2, (int[]){ 15, 1007 }, (int[]){ 0, 1 });
    DrcSequence full = s;
    full.full_frame = true;
    begin();
    put(1, 1); put(1, 2); put(0, 2); put(0, 9); put_code(delta_codes, 0);
    check_nodes(&full, 1024, 2, (int[]){ 31, 1023 }, (int[]){ 0, -16 });

    /* as many nodes as there may be, and one more */
    for (int n = DRC_MAX_NODES; n <= DRC_MAX_NODES + 1; n++) {
        DrcSequence fine = s;
        fine.step = 8;
        begin(); put(1, 1); put_zeros(n - 1); put(1, 1); put(1, 1);
        put_zeros(2 * (n - 1) + 9);
        for (int i = 1; i < n; i++) put_code(delta_codes, 16);
        b = reader();
        FT_CHECK_INT(read_nodes(&b, &fine, 1024, node), n > DRC_MAX_NODES ? 0 : n);
    }

    /* the other profiles */
    DrcSequence clip = s, fade = s, constant = s;
    clip.profile = PROFILE_CLIPPING; fade.profile = PROFILE_FADING; constant.profile = PROFILE_CONSTANT;
    begin(); put(0, 1); put(1, 1); put(255, 8);
    check_nodes(&clip, 1024, 1, (int[]){ 1023 }, (int[]){ -256 });
    begin(); put(0, 1); put(1, 1); put(1023, 10);
    check_nodes(&fade, 1024, 1, (int[]){ 1023 }, (int[]){ -1024 });
    begin();
    check_nodes(&constant, 1024, 1, (int[]){ 1023 }, (int[]){ 0 });
    begin(); put(1, 1); put(1, 2); put(1, 1); put(0, 2); put(1, 1); put(3, 8); put_code(clip_delta_codes, 48);
    check_nodes(&clip, 1024, 2, (int[]){ 31, 1023 }, (int[]){ -4, 12 });

    /* spline nodes have a slope code each, before the times */
    DrcSequence spline = s;
    spline.linear = false;
    begin(); put(1, 1); put(1, 2); put_code(slope_codes, 14); put_code(slope_codes, 0); put(1, 1); put(0, 2); put(0, 9);
    put_code(delta_codes, 16);
    b = reader();
    FT_CHECK_INT(read_nodes(&b, &spline, 1024, node), 2);
    FT_CHECK(node[0].slope == 14 && node[1].slope == 0);
}

/* ---- curves between nodes ---- */

static double model(double n, double g0, double s0, double g1, double s1, double d, bool linear)
{
    if (linear) return g0 + (g1 - g0) * n / d;
    if (fabs(s0) > fabs(s1)) {
        double m = 2 * (g1 - g0 - s1 * d) / (s0 - s1);
        if (round(m) >= 0 && round(m) < d)
            return n < m ? g0 + s0 * n + (s1 - s0) * n * n / (2 * m) : g1 - s1 * (d - n);
    } else if (fabs(s0) < fabs(s1)) {
        double m = 2 * (g0 - g1 + s0 * d) / (s0 - s1);
        if (round(m) >= 0 && round(m) < d)
            return n > d - m ? g1 - s1 * (d - n) + (s1 - s0) * (d - n) * (d - n) / (2 * m) : g0 + s0 * n;
    }
    double u = n / d, u2 = u * u, u3 = u2 * u;
    return fmax(0, g0 * (2 * u3 - 3 * u2 + 1) + s0 * d * (u3 - 2 * u2 + u) + g1 * (3 * u2 - 2 * u3) + s1 * d * (u3 - u2));
}

static void test_segments(void)
{
    static const float cases[][4] = { /* gains and slopes per sample */
        { 1, 0, 0.25f, 0 }, { 1, 0, 1, 0 }, { 1, 0.01f, 0.5f, -0.01f }, { 0.01f, -0.02f, 0.01f, 0.02f },
        { 1, -0.02f, 0.5f, 0 }, { 0.5f, 0, 1.2f, 0.02f }, { 1, -0.01f, 0.5f, -0.002f }, { 0.4f, 0.001f, 0.9f, 0.012f },
        { 1, 0.01f, 0.2f, 0.001f }, { 1, 0.001f, 0.2f, -0.03f }
    };
    enum { D = 96, FRAME = 128 };
    int kinds = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++)
        for (int linear = 0; linear < 2; linear++) {
            const float *c = cases[i];
            float pcm[2 * FRAME];
            for (int k = 0; k < 2 * FRAME; k++) pcm[k] = 1;
            const Target t = { pcm, FRAME, 2, 2 };
            const Point a = { c[0], c[1] }, b = { c[2], c[3] };
            /* in two parts, as at the border of a frame */
            for (int k = 0; k < 2; k++) apply_segment(&t, k ? 40 : 10, k ? 10 + D : 40, 9, a, b, D, linear);
            for (int n = 1; n <= D; n++)
                FT_CHECK_NEAR(pcm[FRAME + 9 + n], model(n, c[0], c[1], c[2], c[3], D, linear), 1e-3);
            FT_CHECK(pcm[FRAME + 9] == 1 && pcm[FRAME + 10 + D] == 1 && pcm[20] == 1);
            FT_CHECK_NEAR(pcm[FRAME + 9 + D], c[2], 1e-6);
            if (!linear && fabsf(c[1]) != fabsf(c[3])) kinds |= fabsf(c[1]) > fabsf(c[3]) ? 1 : 2;
        }
    FT_CHECK_INT(kinds, 3);
}

static void test_conversion(void)
{
    DrcGroup g = { .step = 32, .scale = { 1, 1 }, .offset = 1 };
    Point p = convert(&g, &(DrcNode){ -12 * 256, 0, 14 });
    FT_CHECK_NEAR(p.gain, 0.25, 1e-6);
    FT_CHECK_NEAR(p.slope, 0.25 * 3.0518 * log(2) / 6 / 32, 1e-6);
    g.scale[0] = 0.5f; g.scale[1] = 0.25f; g.offset = 2;
    FT_CHECK_NEAR(convert(&g, &(DrcNode){ -12 * 256, 0, 7 }).gain, 2 * exp2(-0.5), 1e-5);
    FT_CHECK_NEAR(convert(&g, &(DrcNode){ 12 * 256, 0, 7 }).gain, 2 * exp2(1), 1e-5);
    g.ceiling = true;
    p = convert(&g, &(DrcNode){ -3 * 256, 0, 14 });
    FT_CHECK(p.gain == 1 && p.slope == 0);
}

/* ---- characteristics ---- */

static void test_characteristics(void)
{
    static Coefficients c;
    DrcCurve curve;
    for (int right = 0; right < 2; right++)
        for (uint32_t n = 2; n <= 11; n++) {
            FT_REQUIRE(find_curve(&c, STANDARD | n, right, &curve));
            FT_CHECK_INT(curve_sign(&curve), right ? -1 : 1);
            for (int d = 12; d < 45; d += 4) {
                float gain = curve_gain(&curve, (float)d);
                FT_CHECK(right ? gain <= 0 : gain >= 0);
                if (gain != 0 && fabsf(gain) < 14) FT_CHECK_NEAR(curve_gain(&curve, curve_distance(&curve, gain)), gain, 1e-3);
            }
        }
    FT_REQUIRE(find_curve(&c, STANDARD | 1, 0, &curve));
    FT_CHECK_INT(curve_sign(&curve), 0);
    FT_CHECK(!find_curve(&c, STANDARD | 12, 0, &curve) && !find_curve(&c, 0, 0, &curve) && !find_curve(&c, 3, 0, &curve));

    FT_REQUIRE(find_curve(&c, STANDARD | 7, 1, &curve));
    FT_CHECK_NEAR(curve_gain(&curve, 5), 0, 1e-6);
    FT_CHECK_NEAR(curve_gain(&curve, 20), -5, 1e-6);
    FT_CHECK_NEAR(curve_gain(&curve, 30), -14.5, 1e-5);
    FT_CHECK_NEAR(curve_gain(&curve, 99), -34, 1e-6);
    FT_CHECK_NEAR(curve_distance(&curve, -14.5f), 30, 1e-5);
    FT_CHECK_NEAR(curve_distance(&curve, -50), 50, 1e-5);
    FT_REQUIRE(find_curve(&c, STANDARD | 6, 0, &curve));
    FT_CHECK_NEAR(curve_gain(&curve, 32), 32 * pow(2, -0.2), 1e-4);
    FT_CHECK(curve_gain(&curve, 1e6f) <= 32);

    /* from ratio 0.8 to a custom one of twice the gain that never bends */
    c.custom[0][1] = c.custom[1][1] = (DrcCurve){ DRC_CURVE_SIGMOID, { .sigmoid = { 63, 32, 0, 1 } } };
    c.custom[1][1].u.sigmoid.sign = -1;
    DrcGroup g = { .step = 32, .scale = { 1, 1 }, .offset = 1 };
    set_curves(&c, &(GainSet){ .curve = { STANDARD | 5, STANDARD | 5 } }, &(GainUse){ .target = { 2, 2 } }, &g);
    FT_CHECK_NEAR(6 * log2(convert(&g, &(DrcNode){ -3 * 256, 0, 7 }).gain), -6, 1e-2);
    FT_CHECK_NEAR(6 * log2(convert(&g, &(DrcNode){ 3 * 256, 0, 7 }).gain), 6, 1e-2);
    /* two sides that do not go the same way cannot be inverted */
    c.custom[1][2] = c.custom[0][1];
    g.to[0].kind = g.to[1].kind = DRC_CURVE_NONE;
    set_curves(&c, &(GainSet){ .curve = { 2, 3 } }, &(GainUse){ .target = { 2, 2 } }, &g);
    FT_CHECK(g.to[0].kind == DRC_CURVE_NONE && g.to[1].kind == DRC_CURVE_NONE);
}

/* ---- loudness ---- */

static void put_info(int version, int id, int downmix, int sample_peak, int true_peak, int n, const int (*m)[3])
{
    put((uint32_t)id, 6);
    if (version) put(0, 6);
    put((uint32_t)downmix, 7);
    put(sample_peak != 0, 1); if (sample_peak) put((uint32_t)sample_peak, 12);
    put(true_peak != 0, 1); if (true_peak) { put((uint32_t)true_peak, 12); put(1, 4); put(3, 2); }
    put((uint32_t)n, 4);
    for (int i = 0; i < n; i++) { put((uint32_t)m[i][0], 4); put((uint32_t)m[i][1], 8); put((uint32_t)m[i][2], 4); put(3, 2); }
}

#define LUFS(x) ((int)(4 * ((x) + 57.75)))

static bool parse(Setup *s, Reader *read)
{
    memset(s, 0, sizeof(*s));
    s->rate = 48000;
    s->base_channels = 2;
    memset(s->queue_of, NONE, sizeof(s->queue_of));
    return read_part(reader(), written, read, s, 0);
}

static void test_loudness(void)
{
    static Setup s;
    float lufs;
    begin();
    put(1, 6); put(3, 6);
    put_info(0, 0, 0, 0, 0, 1, (const int[][3]){ { 1, LUFS(-5), 5 } }); /* an album's */
    /* program and anchor loudness; the anchor, by the more trusted system */
    put_info(0, 0, 0, 640, 704, 4, (const int[][3]){ { 1, LUFS(-20), 5 }, { 2, LUFS(-24), 4 }, { 2, LUFS(-26), 10 }, { 2, LUFS(-25), 1 } });
    put_info(0, 7, 127, 0, 0, 2, (const int[][3]){ { 3, 9, 5 }, { 1, LUFS(-18), 2 } });
    put_info(0, 63, 0, 0, 0, 1, (const int[][3]){ { 4, LUFS(-1), 5 } }); /* has no loudness that counts */
    put(1, 1);
    uint32_t at = written;
    put(3, 4); put(0, 4); put(4, 4); put(0, 5); /* unknown, 5 bits */
    put(1, 4); put(2, 4); put(6 + 6 + 6 + 6 + 7 + 2 + 4 + 18 - 1, 6);
    put(0, 6); put(1, 6);
    put_info(1, 9, 0, 0, 0, 1, (const int[][3]){ { 1, LUFS(-30), 0 } });
    put(0, 4);
    FT_REQUIRE(parse(&s, read_loudness));
    FT_CHECK_INT(s.n_info, 4);
    FT_CHECK(find_loudness(&s, 0, &lufs) && lufs == -26);
    FT_CHECK(find_loudness(&s, 7, &lufs) && lufs == -18);
    FT_CHECK(find_loudness(&s, 9, &lufs) && lufs == -30);
    FT_CHECK(find_loudness(&s, 12, &lufs) && lufs == -26); /* that of the stream */
    s.info[3].id = SET_ANY;
    FT_CHECK(find_loudness(&s, 12, &lufs) && lufs == -30);

    float peak;
    DrcSet set = { .id = 0 };
    FT_CHECK(find_peak(&s, &set, &peak) && peak == -2); /* the true peak */
    set = (DrcSet){ .id = 5, .peak_known = true, .peak = -3 };
    FT_CHECK(find_peak(&s, &set, &peak) && peak == -3);
    set.peak_known = false; set.peak = 0;
    FT_CHECK(!find_peak(&s, &set, &peak) && peak == 0);

    /* any shorter payload is invalid */
    uint32_t all = written;
    for (written = 0; written < all; written++) FT_CHECK(!parse(&s, read_loudness));
    /* so is a method that does not exist, and an extension that is longer than it says */
    written = at + 4 + 4 + 4 + 5 + 4 + 4;
    out[written >> 3] &= (uint8_t)~(0xffu >> (written & 7)); out[(written >> 3) + 1] &= 3;
    put(20, 6);
    written = all;
    FT_CHECK(!parse(&s, read_loudness));
    begin();
    put(0, 6); put(1, 6); put_info(0, 0, 0, 0, 0, 1, (const int[][3]){ { 10, 0, 0 } }); put(0, 1);
    FT_CHECK(!parse(&s, read_loudness));
}

/* ---- choice of sets ---- */

static const DrcSet *choose(Setup *s, Wish w, float *norm)
{
    float gain;
    return choose_set(s, &w, norm ? norm : &gain);
}

static int chosen_id(Setup *s, Wish w)
{
    const DrcSet *set = choose(s, w, NULL);
    return set ? set->id : 0;
}

/* The first one, 1, starts over. */
static DrcSet *add_set(Setup *s, uint8_t id, uint32_t effect)
{
    if (id == 1) s->n_sets = 0;
    DrcSet *set = &s->set[s->n_sets++];
    *set = (DrcSet){ .id = id, .location = 1, .depends = NONE, .for_base = true, .effect = (uint16_t)effect, .lower = -63 };
    return set;
}

static void add_range(Setup *s, uint8_t id, int8_t lower, int8_t upper)
{
    DrcSet *set = add_set(s, id, BIT(EFFECT_GENERAL));
    set->ranged = true;
    set->lower = lower;
    set->upper = upper;
}

static void add_peak(Setup *s, uint8_t id, float peak)
{
    DrcSet *set = add_set(s, id, BIT(EFFECT_GENERAL));
    set->peak_known = true;
    set->peak = peak;
}

static void test_choice(void)
{
    static Setup s;
    const Wish general = { .cut = 1, .boost = 1, .max_peak = 6, .effect = EFFECT_GENERAL };
    Wish w = general;
    float norm;

    /* effects and what stands in for them */
    add_set(&s, 1, BIT(EFFECT_NIGHT));
    add_set(&s, 2, BIT(EFFECT_GENERAL));
    add_set(&s, 3, BIT(EFFECT_NOISY));
    add_set(&s, 4, BIT(EFFECT_FADE));
    add_set(&s, 5, BIT(EFFECT_DUCK_OTHER));
    FT_CHECK_INT(chosen_id(&s, w), 2);
    w.effect = EFFECT_NIGHT; FT_CHECK_INT(chosen_id(&s, w), 1);
    w.effect = EFFECT_DIALOG; FT_CHECK_INT(chosen_id(&s, w), 2);
    s.set[1].effect = BIT(EFFECT_CLIPPING);
    FT_CHECK_INT(chosen_id(&s, w), 1);
    w.effect = EFFECT_LOW_LEVEL; FT_CHECK_INT(chosen_id(&s, w), 3);
    w.cut = w.boost = 0; FT_CHECK_INT(chosen_id(&s, w), 0);
    w = general;
    /* fewest effects, then the highest id */
    add_set(&s, 1, 0x23);
    add_set(&s, 2, 0x21);
    add_set(&s, 3, 0x21);
    add_set(&s, 4, 0x27);
    FT_CHECK_INT(chosen_id(&s, w), 3);
    /* not alone, and the effect of a set that is needed */
    add_set(&s, 1, BIT(EFFECT_GENERAL))->dependent = true;
    add_set(&s, 2, BIT(EFFECT_CLIPPING))->depends = 1;
    add_set(&s, 3, BIT(EFFECT_NIGHT));
    add_set(&s, 4, BIT(EFFECT_GENERAL))->depends = 9;
    FT_CHECK_INT(chosen_id(&s, w), 2);
    /* a set for other downmixes, one for any, one for this layout */
    add_set(&s, 1, 0x20);
    add_set(&s, 2, 0x20)->for_base = false;
    s.set[1].for_any = true;
    add_set(&s, 3, 0x20)->for_base = false;
    FT_CHECK_INT(chosen_id(&s, w), 1);
    s.set[0].for_base = false;
    FT_CHECK_INT(chosen_id(&s, w), 2);

    /* target ranges */
    s.n_info = 1;
    s.info[0] = (LoudnessInfo){ .loudness = LUFS(-20), .score = 1 };
    add_range(&s, 1, -30, -20);
    add_range(&s, 2, -20, -10);
    add_range(&s, 3, -63, -8);
    w.target = -23;
    FT_CHECK(choose(&s, w, &norm) == &s.set[0] && norm == -3);
    w.target = -16;
    FT_CHECK(choose(&s, w, &norm) == &s.set[1] && norm == 4);
    w.target = -9;
    FT_CHECK_INT(chosen_id(&s, w), 3);

    /* the peak that a set leaves decides whether it can be used */
    add_peak(&s, 1, -8);
    add_peak(&s, 2, 0);
    w.target = -12;
    w.max_peak = 0;
    FT_CHECK(choose(&s, w, &norm) == &s.set[0] && norm == 8);
    /* when none can, the level gives way, by no more than needed */
    w.target = -10;
    FT_CHECK(choose(&s, w, &norm) == &s.set[0] && norm == 8);
    s.info[0].peak[0] = 640;
    w.cut = w.boost = 0;
    FT_CHECK(!choose(&s, w, &norm) && norm == 0);
    w.max_peak = 6;
    FT_CHECK(!choose(&s, w, &norm) && norm == 6);
    w.target = 0;
    FT_CHECK(!choose(&s, w, &norm) && norm == 0);
    /* sets that would all go above full scale are left out, the level stays */
    w = general;
    w.target = -16;
    add_peak(&s, 1, 0);
    add_peak(&s, 2, 0);
    FT_CHECK(!choose(&s, w, &norm) && norm == 4);
}

/* ---- configurations ---- */

static void put_gain_set(int version, int profile, bool linear, int bands, int sequence)
{
    put((uint32_t)profile, 2); put(linear, 1); put(0, 2); put(0, 1);
    if (profile == 3) return;
    put((uint32_t)bands, 4);
    if (bands > 1) put(1, 1);
    for (int i = 0; i < bands; i++) {
        if (version) { put(1, 1); put((uint32_t)(sequence + i), 6); put(1, 1); put(0, 1); put(1, 4); put(1, 4); }
        else put(5, 7);
    }
    for (int i = 1; i < bands; i++) put(3, 4);
}

/* channels takes the gain set of each channel, -1 for none */
static void put_set(int version, int id, int downmix, int effect, const int *channels, int n)
{
    put((uint32_t)id, 6); if (version) put(0, 4);
    put(1, 4);
    if (version) put(1, 1);
    put((uint32_t)downmix, 7); if (version) put(0, 1);
    put(0, 1);
    put((uint32_t)effect, 16);
    if (!(effect & 0xc00)) { put(1, 1); put(24, 8); }
    put(1, 1); put(63 - 10, 6); put(1, 1); put(63 - 30, 6);
    put(0, 1); put(0, 1);
    if (version) put(0, 1);
    for (int i = 0; i < n; i++) {
        put((uint32_t)(channels[i] + 1), 6);
        if (effect & 0xc00) { put(1, 1); put((uint32_t)i, 3); put(1, 1); }
        put(0, 1);
    }
}

static void put_use(int version, int bands)
{
    for (int i = 0; i < bands; i++) {
        if (version) { put(1, 1); put(2, 4); put(1, 1); put(2, 4); }
        put(1, 1); put(4, 4); put(12, 4);
        put(1, 1); put(1, 1); put(7, 5);
    }
    if (version && bands == 1) put(0, 1);
}

static void put_full_config(void)
{
    begin();
    put(1, 1); put(48000 - 1000, 18);
    put(2, 7);                                  /* downmixes */
    put(1, 1); put(1, 3); put(1, 4);
    put(2, 3); put(3, 6);
    put(2, 7); put(1, 1); put(0, 8); put(0, 14); /* two channels at given positions */
    put(4, 7); put(1, 7); put(1, 8); put(1, 1); put(0x33, 8);
    put(5, 7); put(2, 7); put(2, 8); put(0, 1);
    put(1, 4); put(3, 7);
    put(1, 6); put(1, 4); put(0, 7); put(1, 1); put(1, 3); put(4, 7); put(1, 16); put(0, 1); put(1, 1); put(9, 6); put(0, 1);
    put(2, 4); put(0, 1); put(1, 6); put_gain_set(0, 0, true, 1, 0);
    put(1, 4); put(1, 1); put(1023, 15); put(3, 6);
    put_gain_set(0, 0, true, 1, 0); put_gain_set(0, 2, false, 3, 0); put_gain_set(0, 3, true, 1, 0);
    put_set(0, 1, 0, 0x20, (const int[]){ 0, 2 }, 2); put_use(0, 1); put_use(0, 1);
    put_set(0, 2, 0, 0x400, (const int[]){ 0, 0 }, 2);
    put_set(0, 3, 0, 0x01, (const int[]){ 1, 1 }, 2); put_use(0, 1);
}

static uint32_t config_extension;

static void put_extension(void)
{
    /* version 1: a downmix, coefficients at another place, a set for them and one for the others */
    static uint8_t rest[4096];
    uint32_t before = bytes(), start = written;
    uint8_t head[256];
    FT_REQUIRE(before <= sizeof(head));
    memcpy(head, out, before);
    begin();
    put(1, 1); put(1, 7); put(6, 7); put(1, 7); put(1, 8); put(1, 1); put(9, 4); put(3, 10);
    put(1, 1); put(1, 3);
    put(3, 4); put(0, 1);
    for (int side = 0; side < 2; side++) {
        put(1, 1); put(2, 4);
        put(0, 1); put(30, 6); put(2, 4); put(15, 4); put(0, 1);
        put(1, 1); put(1, 2); put(4, 5); put(148, 8); put(9, 5); put(150, 8);
    }
    put(1, 1); put(1, 4); put(1, 1); put(3, 5); put(0, 3);
    put(4, 6); put(1, 6); put_gain_set(1, 0, true, 2, 2);
    put(1, 6);
    put_set(1, 4, 0, 0x20, (const int[]){ 0, -1 }, 2);
    put_use(1, 2);
    put(0, 2);
    uint32_t n = written;
    memcpy(rest, out, bytes());
    begin();
    for (uint32_t i = 0; i < start; i++) put(head[i >> 3] >> (7 - (i & 7)) & 1, 1);
    put(1, 1); put(9, 4); put(0, 4); put(2, 4); put(7, 3);
    config_extension = written;
    put(2, 4); put(8, 4); put(n - 1, 12);
    for (uint32_t i = 0; i < n; i++) put(rest[i >> 3] >> (7 - (i & 7)) & 1, 1);
    put(0, 4);
}

static void test_config(void)
{
    static Setup s;
    put_full_config();
    put(0, 1);
    FT_REQUIRE(parse(&s, read_config));
    FT_CHECK_INT(s.n_sets, 3);
    const Coefficients *c = &s.coef[0];
    FT_CHECK(s.locations == 6 && c->frame == 1024 && c->n_sequences == 5);
    for (int i = 0; i < 5; i++) {
        FT_CHECK(c->seq[i].known && c->seq[i].step == 32);
        FT_CHECK_INT(c->seq[i].profile, i == 0 ? 0 : i == 4 ? 3 : 2);
    }
    FT_CHECK(c->gain_set[1].sequence == 1 && c->gain_set[1].bands == 3 && c->gain_set[2].sequence == 4);
    FT_CHECK(c->gain_set[0].curve[0] == (STANDARD | 5) && c->gain_set[0].curve[1] == (STANDARD | 5));
    const DrcSet *set = &s.set[0];
    FT_CHECK(set->id == 1 && set->effect == 0x20 && set->peak_known && set->peak == -3 && set->upper == -10 && set->lower == -30);
    FT_CHECK(set->n_uses == 2 && set->use_of[0] == 0 && set->use_of[1] == 1 && set->use[1].gain_set == 2);
    FT_CHECK(set->use[0].attenuation == 4 && set->use[0].amplification == 12 && set->use[0].offset == -8);
    FT_CHECK(s.set[1].n_uses == 1 && s.set[1].duck[0] == 7 && s.set[1].duck[1] == 6);

    /* bands are not supported, and the frames must be of the size stated */
    drop_unusable(&s, 1024);
    FT_CHECK(s.n_sets == 2 && s.set[1].id == 2);
    /* ducking gets a group per scaling, the same sequence and none of the user's settings */
    use_set(&s, &s.set[1], &(Wish){ .cut = 0.5f }, 0);
    use_set(&s, &s.set[0], &(Wish){ .cut = 0.5f, .boost = 1 }, 0);
    FT_CHECK(s.n_groups == 4 && s.n_queues == 2 && s.group[0].channels == 1 && s.group[1].channels == 2);
    FT_CHECK(s.group[0].scale[1] == 0.875f && s.group[1].scale[1] == 0.75f && s.group[1].queue == 0);
    FT_CHECK(s.group[2].scale[0] == 1.5f && s.group[2].scale[1] == 0.25f && s.group[3].queue == 1);
    FT_CHECK_NEAR(s.group[2].offset, exp2(-2 / 6.0), 1e-6);
    drop_unusable(&s, 2048);
    FT_CHECK_INT(s.n_sets, 0);

    put_full_config();
    put_extension();
    FT_REQUIRE(parse(&s, read_config));
    FT_CHECK(s.n_sets == 4 && s.set[3].id == 4 && s.set[3].use_of[1] == NONE && s.set[3].use[0].target[1] == 2);
    c = &s.coef[1];
    FT_CHECK(c->n_sequences == 4 && c->seq[2].known && c->seq[3].known && !c->seq[1].known);
    FT_CHECK(c->custom[0][0].u.sigmoid.ratio == 7 && !c->custom[0][0].u.sigmoid.exponent && c->custom[1][0].u.sigmoid.sign == -1);
    FT_CHECK(c->custom[1][1].u.nodes.n == 2 && c->custom[1][1].u.nodes.step[1] == 10 && c->custom[1][1].u.nodes.gain[0] == 20);
    FT_CHECK_INT(c->gain_set[0].curve[0], 1);

    uint32_t all = written;
    for (written = 0; written < all; written++) FT_CHECK(!parse(&s, read_config));
    written = config_extension + 8; /* an extension of a few bits */
    for (uint32_t i = 0; i < 12; i++) out[(written + i) >> 3] &= (uint8_t)~(0x80u >> ((written + i) & 7));
    written = all;
    FT_CHECK(!parse(&s, read_config));

    /* another channel count, and two sets of one id */
    put_full_config();
    put(0, 1);
    s.base_channels = 1;
    FT_CHECK(!read_part(reader(), written, read_config, &s, 0));
    FT_REQUIRE(parse(&s, read_config));
    s.set[1].id = 1;
    drop_unusable(&s, 1024);
    FT_CHECK_INT(s.n_sets, 0);
}

/* ---- streams ---- */

enum { EFFECT_BITS = 0x20, FRAME = 1024 };

static uint8_t drc_config[64], loudness_info[64];
static uint32_t drc_size, loudness_size;

/* One channel, a set of a linear sequence, and a loudness of -20 LUFS. */
static void make_metadata(int effect, double lufs)
{
    begin();
    put(0, 1); put(0, 7); put(0, 1); put(1, 3); put(1, 6);
    put(1, 7); put(0, 1);
    put(1, 4); put(0, 1); put(1, 6); put_gain_set(0, 0, true, 1, 0);
    put(1, 6); put(1, 4); put(0, 7); put(0, 1); put((uint32_t)effect, 16); put(0, 1); put(0, 1); put(0, 2);
    put(1, 6); put(0, 1); put(0, 1); put(0, 1);
    put(0, 1);
    drc_size = bytes();
    memcpy(drc_config, out, drc_size);
    begin();
    put(0, 6); put(1, 6); put_info(0, 0, 0, 0, 0, 1, (const int[][3]){ { 1, LUFS(lufs), 5 } }); put(0, 1);
    loudness_size = bytes();
    memcpy(loudness_info, out, loudness_size);
}

static void put_bytes(const uint8_t *p, uint32_t n)
{
    while (n--) put(*p++, 8);
}

/* An extension element for earlier frames, one for DRC, and a channel. */
static void put_usac_config(void)
{
    put(3, 5); put(1, 3); put(1, 5);
    put(2, 4);
    put(3, 2); put(3, 4); put(0, 4); put(0, 2);
    put(3, 2); put(4, 4); put_esc(drc_size, 4, 8, 16); put(0, 2); put_bytes(drc_config, drc_size);
    put(0, 2); put(0, 2);
    put(1, 1); put(0, 2); put(2, 4); put_esc(loudness_size, 4, 8, 16); put_bytes(loudness_info, loudness_size);
}

static faad_decoder *open_stream(const faad_config *cfg)
{
    faad_decoder *dec = NULL;
    begin();
    put(31, 5); put(10, 6); put(3, 4); put(1, 4);
    put_usac_config();
    FT_CHECK_INT(faad_decoder_open(cfg, out, bytes(), &dec), FAAD_OK);
    FT_REQUIRE(dec);
    return dec;
}

static float pcm[8 * FRAME];
static uint32_t frame_flags;

static void put_payload(const uint8_t *p, uint32_t n)
{
    put(n != 0, 1);
    if (n) { put(0, 1); put(n, 8); put_bytes(p, n); }
}

/* A frame of noise at a constant level, with a DRC payload that takes the gain to so
 * many 1/8 dB, or one without if that is NONE. */
static void decode(faad_decoder *dec, int gain, bool new_config)
{
    uint8_t drc[4], roll[200];
    uint32_t n = 0, r = 0, used, size;
    if (gain != NONE) {
        begin(); put(0, 1); put(gain < 0, 1); put((uint32_t)abs(gain), 8); put(0, 1);
        n = bytes();
        memcpy(drc, out, n);
    }
    if (new_config) {
        begin(); put_usac_config();
        uint8_t config[180];
        uint32_t c = bytes();
        FT_REQUIRE(c <= sizeof(config));
        memcpy(config, out, c);
        begin(); put_esc(c, 4, 4, 8); put_bytes(config, c); put(0, 4);
        r = bytes();
        memcpy(roll, out, r);
    }
    int x[FRAME] = { 0 };
    x[20] = 8; x[200] = 5;
    begin();
    put(1, 1);
    put_payload(roll, r); put_payload(drc, n);
    put(0, 2);
    put_plain_channel(FRAME, 49, 0, 180, true, x);
    FT_CHECK_INT(faad_decode_frame(dec, out, bytes(), &used, pcm, sizeof(pcm), &size, &frame_flags), FAAD_OK);
    FT_CHECK_INT(frame_flags & FAAD_FRAME_CONCEALED, 0);
}

static faad_config settings(int strength, float target, enum faad_output_format format)
{
    faad_config cfg;
    faad_config_init(&cfg, sizeof(cfg));
    cfg.stream_format = FAAD_STREAM_RAW;
    cfg.output_format = format;
    cfg.drc_cut = cfg.drc_boost = (uint8_t)strength;
    cfg.drc_target_level = target;
    return cfg;
}

static void test_streams(void)
{
    static float plain[8][FRAME];
    faad_config cfg = settings(0, 0, FAAD_OUTPUT_FLOAT);
    static const int gains[8] = { -48, -96, -96, NONE, -48, 0, 0, 0 };
    /* at the end of each frame's output, one frame after the payload */
    static const double at_end[8] = { 0, -6, -12, -12, -12 * 0.98, -6, 0, 0 };

    make_metadata(EFFECT_BITS, -20);
    faad_decoder *dec = open_stream(&cfg);
    faad_stream_info info = { .struct_size = sizeof(info) };
    FT_REQUIRE(faad_decoder_get_info(dec, &info) == FAAD_OK);
    FT_CHECK((info.flags & FAAD_STREAM_DRC_REF_LEVEL) && info.drc_ref_level == -20.0f);
    for (int f = 0; f < 8; f++) {
        decode(dec, gains[f], false);
        memcpy(plain[f], pcm, sizeof(plain[f]));
        FT_CHECK_INT(!!(frame_flags & FAAD_FRAME_DRC_INFO), gains[f] != NONE);
        FT_CHECK(!(frame_flags & FAAD_FRAME_DRC));
    }
    faad_decoder_close(&dec);

    for (int normalize = 0; normalize < 2; normalize++) {
        cfg = settings(127, normalize ? -26.0f : 0.0f, FAAD_OUTPUT_FLOAT);
        const double level = normalize ? pow(10, -6 / 20.0) : 1;
        dec = open_stream(&cfg);
        for (int again = 0; again < 2; again++) {
            for (int f = 0; f < 8; f++) {
                double from = f ? exp2(at_end[f - 1] / 6) : 1, to = exp2(at_end[f] / 6);
                decode(dec, gains[f], false);
                FT_CHECK(frame_flags & FAAD_FRAME_DRC);
                if (!f && again) continue; /* overlap */
                for (int i = 0; i < FRAME; i++) {
                    double want = plain[f][i] * level * (from + (to - from) * (i + 1) / FRAME);
                    if (!(fabs(pcm[i] - want) < 1e-4)) { FT_CHECK_NEAR(pcm[i], want, 1e-4); break; }
                }
            }
            faad_decoder_flush(dec);
        }
        faad_decoder_close(&dec);
    }

    /* half of the cut */
    cfg = settings(0, 0, FAAD_OUTPUT_FLOAT);
    cfg.drc_cut = 64;
    dec = open_stream(&cfg);
    for (int f = 0; f < 3; f++) decode(dec, -96, false);
    FT_CHECK_NEAR(pcm[500] / plain[2][500], exp2(-2 * 64 / 127.0), 1e-4);
    faad_decoder_close(&dec);

    /* another loudness: the level moves over the first frame that has it */
    cfg = settings(0, -26, FAAD_OUTPUT_FLOAT);
    dec = open_stream(&cfg);
    for (int f = 0; f < 3; f++) decode(dec, 0, false);
    decode(dec, 0, true); /* the same configuration changes nothing */
    FT_CHECK_NEAR(pcm[0] / plain[3][0], pow(10, -6 / 20.0), 1e-4);
    make_metadata(EFFECT_BITS, -16);
    const double before = pow(10, -6 / 20.0), after = pow(10, -10 / 20.0);
    static float moving[FRAME];
    decode(dec, 0, true);
    memcpy(moving, pcm, sizeof(moving));
    faad_decoder_flush(dec);
    decode(dec, 0, false);
    for (int i = 0; i < FRAME; i += 50)
        FT_CHECK_NEAR(moving[i], pcm[i] / after * (before + (after - before) * (i + 1) / FRAME), 1e-5);
    faad_decoder_close(&dec);

    /* integers stay below full scale by the soft limit, floats by the level */
    make_metadata(EFFECT_BITS, -32);
    cfg = settings(127, -10, FAAD_OUTPUT_16BIT);
    dec = open_stream(&cfg);
    for (int f = 0; f < 4; f++) decode(dec, 240, false);
    double largest = 0;
    for (int i = 0; i < FRAME; i++) largest = fmax(largest, abs(((int16_t *)pcm)[i]));
    FT_CHECK(largest > 30000 && largest < 32767);
    faad_decoder_close(&dec);
}

static void test_settings(void)
{
    faad_library_info library = { .struct_size = sizeof(library) };
    FT_REQUIRE(faad_get_library_info(&library) == FAAD_OK);
    FT_CHECK(library.flags & FAAD_LIB_UNIDRC);
    make_metadata(BIT(EFFECT_NIGHT), -20);
    faad_config cfg = settings(127, 0, FAAD_OUTPUT_FLOAT);
    faad_decoder *dec = NULL;
    cfg.drc_effect = (enum faad_drc_effect)(FAAD_DRC_EFFECT_DIALOG + 1);
    FT_CHECK_INT(faad_decoder_open(&cfg, out, bytes(), &dec), FAAD_ERR_INVALID_ARGUMENT);
    cfg.drc_effect = FAAD_DRC_EFFECT_NIGHT;
    dec = open_stream(&cfg);
    FT_CHECK_INT(dec->usac->drc->n_groups, 1);
    faad_decoder_close(&dec);
}

/* Damaged payloads must neither read nor write out of bounds, which is for the
 * sanitizers to see, and leave what the frame needs in order. */
static void test_damage(void)
{
    static Setup s;
    uint32_t seed = 1;
    for (int round = 0; round < 20000; round++) {
        put_full_config();
        put_extension();
        uint32_t flips = 1 + ft_rand(&seed) % 6;
        while (flips--) out[ft_rand(&seed) % bytes()] ^= (uint8_t)BIT(ft_rand(&seed) % 8);
        if (!parse(&s, read_config)) continue;
        s.n_info = 1;
        s.info[0] = (LoudnessInfo){ .loudness = 100, .score = 1 };
        float norm;
        drop_unusable(&s, 1024);
        choose_sets(&s, &(Wish){ .target = -16, .cut = 1, .boost = 1, .effect = round % 6 }, &norm);
        FT_CHECK(s.n_groups <= DRC_MAX_ACTIVE * DRC_MAX_GROUPS && s.n_queues <= DRC_MAX_SEQUENCES);
    }
    static const uint16_t steps[4] = { 32, 1, 7, 2048 };
    static DrcNode nodes[2 * 520];
    for (int round = 0; round < 20000; round++) {
        union { UsacDrc d; char room[sizeof(UsacDrc) + sizeof(DrcGroup)]; } u;
        UsacDrc *d = &u.d;
        memset(&u, 0, sizeof(u));
        d->frame = round & 1 ? 4096 : 768;
        d->delay = round & 1 ? DRC_SBR_DELAY : 0;
        d->n_sequences = 3; d->n_queues = 2;
        d->queue_of[0] = 1; d->queue_of[1] = DRC_UNUSED; d->queue_of[2] = 0;
        for (int i = 0; i < 3; i++)
            d->seq[i] = (DrcSequence){ steps[ft_rand(&seed) & 3], (uint8_t)(ft_rand(&seed) & 3), true, ft_rand(&seed) & 1,
                                       ft_rand(&seed) & 1, ft_rand(&seed) & 1 };
        for (int i = 0; i < 2; i++) { d->queue[i].node = nodes + 520 * i; d->queue[i].room = 40; }
        usac_drc_flush(d);
        const DrcGroup g = { .step = d->seq[2].step, .linear = d->seq[2].linear, .scale = { 1.875f, 1 }, .offset = 1 };
        for (int f = 0; f < 6; f++) {
            static float samples[4096];
            begin();
            for (int i = 0; i < 16; i++) put(ft_rand(&seed) & (i < 2 && round & 2 ? 0x80000001u : UINT32_MAX), 32);
            BitReader b = reader();
            usac_drc_frame(d, &b, ft_rand(&seed) % (written + 1));
            for (int i = 0; i < 2; i++) {
                const DrcQueue *q = &d->queue[i];
                FT_REQUIRE(q->n >= 1 && q->n <= q->room);
                FT_REQUIRE(q->node[0].time < -d->frame - d->delay && q->node[q->n - 1].time >= -d->frame);
                for (int k = 1; k < q->n; k++) FT_REQUIRE(q->node[k].time > q->node[k - 1].time);
            }
            for (int i = 0; i < d->frame; i++) samples[i] = 1;
            apply_group(&g, &d->queue[0], &(Target){ samples, d->frame, 1, 1 }, -d->frame - d->delay);
            for (int i = 0; i < d->frame; i++) FT_REQUIRE(samples[i] >= 0 && samples[i] < 1e9f);
        }
    }
}

int main(void)
{
    test_codes();
    test_nodes();
    test_segments();
    test_conversion();
    test_characteristics();
    test_loudness();
    test_choice();
    test_config();
    test_streams();
    test_settings();
    test_damage();
    return ft_done();
}
