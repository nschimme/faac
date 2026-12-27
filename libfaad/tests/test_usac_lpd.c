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

/* The parts of the linear-prediction mode that have a closed form, against it. */
#include "usac_lpd_parse.c"
#include "usac_lpd.c"
#include "usac_writer.h"
#include "usac_lpd_vectors.h"
#include <math.h>

void faad_init_global_tables(void);

static UsacLpdFrame frame;
static uint32_t rnd_state = 1;
static uint32_t rnd(uint32_t n) { return ft_rand(&rnd_state) % n; }

static int in_lattice(const int *v)
{
    int i, sum = 0;
    for (i = 0; i < 8; i++) {
        sum += v[i];
        if ((v[i] ^ v[0]) & 1)
            return 0;
    }
    return !(sum & 3);
}

static int by_value(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void test_lattice(void)
{
    static uint64_t key[65536];
    static const int pair[2][8] = { { 2, -2 }, { 0, 0, 0, 0, 0, 0, -2, -2 } };
    int book, i, j, v[8];

    /* every index a different point of the lattice */
    for (book = 3; book <= 4; book++) {
        int n = book == 3 ? 4096 : 65536, same = 0;
        for (i = 0; i < n; i++) {
            base_vector(book, i, v);
            FT_CHECK(in_lattice(v));
            key[i] = 0;
            for (j = 0; j < 8; j++)
                key[i] = key[i] << 6 | (uint64_t)(v[j] + 32);
        }
        qsort(key, (size_t)n, sizeof *key, by_value);
        for (i = 1; i < n; i++)
            same += key[i] == key[i - 1];
        FT_CHECK(same == 0);
    }
    /* leader 2 2 0..: 28 arrangements of ++, 56 of +-, 28 of -- */
    base_vector(3, 128 + 28, v);
    FT_CHECK(!memcmp(v, pair[0], sizeof v));
    base_vector(3, 239, v);
    FT_CHECK(!memcmp(v, pair[1], sizeof v));

    /* extension: 2^r base - result is y minus the nearest point */
    for (i = 0; i < 20000; i++) {
        uint8_t buf[32];
        BitReader bs;
        int16_t got[8];
        int n = 5 + (int)rnd(20), r = (n - 3) / 2, n0 = n - 2 * r, k[8], y[8], base[8], c[8], t, best = 0;
        for (j = 0; j < 32; j++)
            buf[j] = (uint8_t)rnd(256);
        bits_init(&bs, buf, 32);
        lattice_vector(&bs, n, got);
        FT_CHECK(bits_get_consumed(&bs) == (uint32_t)(4 * n));
        bits_init(&bs, buf, 32);
        base_vector(n0, (int)bits_get(&bs, 4 * (uint32_t)n0), base);
        for (j = 0; j < 8; j++)
            k[j] = (int)bits_get(&bs, (uint32_t)r);
        y[7] = k[7];
        y[0] = k[7] + 4 * k[0];
        for (j = 1; j < 7; j++) {
            y[j] = k[7] + 2 * k[j];
            y[0] += 2 * k[j];
        }
        for (j = 0; j < 8; j++) {
            v[j] = got[j];
            c[j] = v[j] - base[j] * (1 << r); /* = y - m nearest */
            FT_CHECK((y[j] - c[j]) % (1 << r) == 0);
            y[j] = (y[j] - c[j]) / (1 << r);
        }
        FT_CHECK(in_lattice(v));
        FT_CHECK(in_lattice(y));
        c[0] -= 2;
        for (j = 0; j < 8; j++)
            best += c[j] * c[j];
        for (t = 0; t < 240; t++) { /* against all neighbors in the lattice */
            int d = 0;
            base_vector(3, t, v);
            for (j = 0; j < 8; j++)
                d += (c[j] - v[j] * (1 << r)) * (c[j] - v[j] * (1 << r));
            FT_CHECK(d >= best);
        }
    }
}

static void expect_pulses(int mode, int f0, int f1, int f2, int f3, int count, const int *at)
{
    uint16_t field[4];
    float c[64], want[64] = { 0 };
    int i;
    field[0] = (uint16_t)f0; field[1] = (uint16_t)f1; field[2] = (uint16_t)f2; field[3] = (uint16_t)f3;
    for (i = 0; i < count; i++) /* position + 1, negative for a negative pulse */
        want[(at[i] < 0 ? -at[i] : at[i]) - 1] += at[i] < 0 ? -1.0f : 1.0f;
    pulse_vector(mode, field, c);
    FT_CHECK(!memcmp(c, want, sizeof c));
}
#define PULSES(mode, a, b, c, d, ...) do { static const int at_[] = { __VA_ARGS__ }; \
    expect_pulses(mode, a, b, c, d, (int)(sizeof at_ / sizeof *at_), at_); } while (0)
#define ON(track, p) (4 * (p) + (track) + 1)

static void test_pulses(void)
{
    static const int total[8] = { 4, 6, 8, 10, 12, 16, 2, 3 };
    int mode, i, code;

    PULSES(0, 3, 16 | 15, 0, 16, ON(0, 3), -ON(1, 15), ON(2, 0), -ON(3, 0));
    /* pairs: B >= A same sign, else opposite */
    PULSES(1, 2 << 4 | 9, 256 | 9 << 4 | 2, 0, 0, ON(0, 2), ON(0, 9), -ON(1, 9), ON(1, 2), ON(2, 0), ON(3, 0));
    /* the same position twice adds up */
    PULSES(2, 256 | 5 << 4 | 5, 0, 0, 0, -ON(0, 5), -ON(0, 5), ON(1, 0), ON(1, 0), ON(2, 0), ON(2, 0), ON(3, 0), ON(3, 0));
    /* three: a pair in the upper half, 1 and 6 after 8, then a negative at 12 */
    PULSES(3, (16 | 12) << 8 | 1 << 7 | 1 << 3 | 6, 0, 0, 0, ON(0, 9), ON(0, 14), -ON(0, 12),
           ON(1, 0), ON(1, 0), ON(1, 0), ON(2, 0), ON(2, 0), ON(3, 0), ON(3, 0));
    PULSES(4, 0, 0, 0, 1 << 12, ON(0, 0), ON(0, 0), ON(0, 0), ON(1, 0), ON(1, 0), ON(1, 0),
           ON(2, 0), ON(2, 0), ON(2, 0), ON(3, 0), ON(3, 0), -ON(3, 0));
    /* four: all high; one low; two and two; three low */
    PULSES(5, 1 << 13 | (1 << 3 | 7) << 6 | 1 << 5 | (0 << 2 | 3), 1 << 14 | (8 | 5) << 10 | (4 << 6 | 1 << 5 | 1 << 2 | 2),
           2 << 14 | (64 | 6 << 3 | 1) << 7 | (2 << 3 | 3), 3 << 14 | (2 << 6 | 0 << 5 | 0 << 2 | 1) << 4 | (8 | 7),
           ON(0, 9), ON(0, 15), ON(0, 12), ON(0, 15), -ON(1, 5), ON(1, 13), ON(1, 14), ON(1, 12),
           -ON(2, 6), ON(2, 1), ON(2, 10), ON(2, 11), ON(3, 0), ON(3, 1), ON(3, 2), -ON(3, 15));
    PULSES(6, 0, 4, 1, 16 | 7, ON(0, 4), -ON(3, 7));
    PULSES(6, 1, 4, 0, 7, ON(2, 4), ON(1, 7));
    PULSES(7, 0, 1, 2, 16 | 3, ON(0, 1), ON(2, 2), -ON(3, 3));
    PULSES(7, 1, 1, 2, 16 | 3, ON(0, 1), ON(1, 2), -ON(2, 3));

    /* any code: the right number of unit pulses, less what cancels in pairs */
    for (mode = 0; mode < 8; mode++)
        for (code = 0; code < 65536; code += mode < 5 ? 7 : 1) {
            uint16_t field[4];
            float c[64], sum = 0;
            for (i = 0; i < 4; i++)
                field[i] = (uint16_t)(mode < 5 ? code >> 3 : code);
            if (mode == 6) { field[0] = field[2] = code & 1; field[1] = field[3] = code >> 1 & 31; }
            if (mode == 7) field[0] = code & 1;
            pulse_vector(mode, field, c);
            for (i = 0; i < 64; i++)
                sum += fabsf(c[i]);
            FT_CHECK(sum <= (float)total[mode] && ((int)sum ^ total[mode]) % 2 == 0);
        }
}

static void test_lags(void)
{
    static const int rate[] = { 8000, 12000, 12800, 18000, 24000, 30400 };
    int i, x, low;
    for (i = 0; i < 6; i++) {
        int o = (34 * rate[i] + 6400) / 12800 - 34, prev = 0;
        int t_min = 34 + o, t2 = 128 - o, t_max = 231 + 6 * o;
        for (x = 0; x < 512; x++) {
            double lag, value;
            int edge = 4 * (t2 - t_min), l;
            if (x < edge) lag = t_min + x / 4.0;
            else if (x - edge < 2 * (160 - t2)) lag = t2 + (x - edge) / 2.0;
            else lag = 160 + (x - edge) - 2 * (160 - t2);
            l = lag_from_index(x, true, o, &low);
            value = l / 4.0;
            FT_CHECK(value == lag);
            FT_CHECK(l > prev);
            prev = l;
            l = (int)lag - 8;
            if (l < t_min) l = t_min;
            if (l + 15 > t_max) l = t_max - 15;
            FT_CHECK(low == l);
            FT_CHECK(lag_from_index(37, false, o, &low) == 4 * l + 37);
        }
        if (rate[i] >= 12000)
            FT_CHECK(prev == 4 * t_max);
    }
}

/* What follows for one set in the stream, with a residual of 0 */
static void put_zero_books(int code)
{
    if (code == CODE_C) { put(0, 2); return; }
    put(15, 4);
    if (code == CODE_A) put(0x36, 6); /* 110 110 */
    else put(0, 2);
}

static void test_sets(void)
{
    int m0, m2, m1, m3, i, j;
    for (m0 = 0; m0 < 3; m0++) /* 2: not sent */
    for (m2 = 0; m2 < 2; m2++)
    for (m1 = 0; m1 < 3; m1++)
    for (m3 = 0; m3 < 4; m3++) {
        static const int len3[4] = { 1, 2, 3, 3 }, val3[4] = { 0, 2, 6, 7 };
        float want[5][16];
        BitReader bs;
        UsacAcRow row;
        uint32_t bits;
        memset(&row, 0, sizeof row);
        begin();
        put(0, 3); put(0, 5); put(0, 1); put(m0 == 2, 1); put(0, 1);
        bits = 11;
        for (i = 0; i < 4; i++) { /* speech quarters of zeros */
            int size = 2 + 9 + 6 + 9 + 6 + 4 * (1 + 20 + 7);
            for (j = 0; j < size; j++) put(0, 1);
            bits += (uint32_t)size;
        }
        put(40, 8); put_zero_books(CODE_A); bits += 18;
        if (m0 < 2) { put((uint32_t)m0, 1); bits += 1; if (!m0) { put(100, 8); bits += 8; } put_zero_books(CODE_A); bits += 10; }
        put((uint32_t)m2, 1); bits += 1; if (!m2) { put(200, 8); bits += 8; } put_zero_books(CODE_A); bits += 10;
        if (m1 == 0) { put(0, 1); put_zero_books(CODE_B); bits += 7; }
        if (m1 == 1) { put(2, 2); put(7, 8); put_zero_books(CODE_A); bits += 20; }
        if (m1 == 2) { put(3, 2); bits += 2; }
        put((uint32_t)val3[m3], len3[m3]); bits += (uint32_t)len3[m3];
        if (m3 == 0) { put_zero_books(CODE_C); bits += 2; }
        if (m3 == 1) { put(9, 8); put_zero_books(CODE_A); bits += 18; }
        if (m3 >= 2) { put_zero_books(CODE_B); bits += 6; }
        bits_init(&bs, out, bytes());
        FT_CHECK(usac_lpd_parse(&bs, 1024, false, &row, NULL, &frame) == 0);
        FT_CHECK(bits_get_consumed(&bs) == bits);
        for (i = 0; i < 16; i++) {
#define ROW(k) (0.1f * (float)usac_lpd_freq[k][i])
            want[4][i] = ROW(40);
            want[0][i] = m0 ? want[4][i] : ROW(100);
            want[2][i] = m2 ? want[4][i] : ROW(200);
            want[1][i] = m1 == 1 ? ROW(7) : want[2][i];
            want[3][i] = m3 == 0 ? 0.5f * (want[2][i] + want[4][i]) : m3 == 1 ? ROW(9) : m3 == 2 ? want[2][i] : want[4][i];
            for (j = m0 == 2; j < 5; j++)
                if (j != 1 || m1 != 2)
                    FT_CHECK(fabsf(frame.set[j][i] - want[j][i]) < 0.001f);
        }
        FT_CHECK(frame.mean_set1 == (m1 == 2));
        FT_CHECK(frame.has_start_set == (m0 < 2));
    }
    { /* a residual, by the formula: books 2 and 0, +1 everywhere, relative to row 40 */
        BitReader bs;
        float base[16], set[16];
        begin();
        put(3, 4); /* 00 11 */
        put(0, 1);
        bits_init(&bs, out, 8);
        for (i = 0; i < 16; i++) base[i] = ROW(40);
        FT_CHECK(freq_set(&bs, base, 64, CODE_B, set) == 0);
        FT_CHECK(bits_get_consumed(&bs) == 13);
        for (i = 0; i < 16; i++) {
            float below = i ? base[i] - base[i - 1] : base[0];
            float w = 64 * sqrtf(below * (base[i < 15 ? i + 1 : i] - base[i])) / 400;
            FT_CHECK(fabsf(set[i] - base[i] - (i < 8 ? w : 0)) < 0.01f);
        }
    }
}

/* Frames of real speech with what a fixed-point decoder made of them. */
static void test_recorded(void)
{
    const uint8_t *bits = recorded_bits;
    const int *want = recorded_out, *before = recorded_tail;
    size_t f = 0;
    for (size_t r = 0; r < sizeof(runs) / sizeof(*runs); r++) {
        static UsacLpdState st;
        static float tail[1024], pcm[1024], work[2048];
        static int q[1024];
        UsacAcRow row = { .lines = (uint16_t)runs[r].n };
        int n = runs[r].n;
        double sig = 0, err = 0;
        usac_lpd_init(&st, n, (uint32_t)runs[r].rate);
        for (int i = 0; i < n; i++) tail[i] = (float)*before++ / (float)runs[r].scale;
        for (int k = 0; k < runs[r].frames; k++, f++) {
            BitReader bs;
            uint32_t seed = recorded[f].seed;
            bits_init(&bs, bits, (uint32_t)recorded[f].bytes);
            FT_REQUIRE(usac_lpd_parse(&bs, n, recorded[f].independent, &row, q, &frame) == 0);
            FT_CHECK_INT(bits_get_consumed(&bs), recorded[f].bits);
            bits += recorded[f].bytes;
            usac_lpd_decode(&st, &frame, k ? NULL : tail, false, &seed, work, pcm);
            for (int i = 0; i < n; i += EVERY) {
                double w = (double)*want++ / runs[r].scale, d = pcm[i] - w;
                sig += w * w;
                err += d * d;
            }
        }
        FT_CHECK(err < sig * 1e-6);
    }
}

int main(void)
{
    faad_init_global_tables();
    test_recorded();
    test_lattice();
    test_pulses();
    test_lags();
    test_sets();
    return ft_done();
}
