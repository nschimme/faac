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

/* USAC configuration and frequency-domain core: a bitstream writer next to a plain
 * double precision model of the decoder, cases computed by hand, and a fuzzer. */
#include "usac_core.h"
#include "sfb_tables.h"
#include "usac_writer.h"
#include <math.h>

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); exit(1); } } while (0)

static uint64_t rng = 12345;
static uint32_t rnd(uint32_t n)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (uint32_t)((rng * 0x2545F4914F6CDD1DULL) >> 32) % n;
}
static int range(int lo, int hi) { return lo + (int)rnd((uint32_t)(hi - lo + 1)); }
static bool chance(int percent) { return (int)rnd(100) < percent; }

static uint32_t put_rnd(int n) { uint32_t v = rnd(1u << n); put(v, n); return v; }

/* ---- tables from the spec, spelled out ---- */
static const uint16_t L768[6][44] = {
{4,8,12,16,20,24,28,32,36,40,44,48,52,56,64,72,80,88,96,108,120,132,144,156,172,188,212,240,276,320,384,448,512,576,640,704,768},
{4,8,12,16,20,24,28,32,36,40,44,48,52,56,64,72,80,88,100,112,124,140,156,172,192,216,240,268,304,344,384,424,464,504,544,584,624,664,704,744,768},
{4,8,12,16,20,24,28,32,36,40,48,56,64,72,80,88,96,108,120,132,144,160,176,196,216,240,264,292,320,352,384,416,448,480,512,544,576,608,640,672,704,736,768},
{4,8,12,16,20,24,28,32,36,40,44,52,60,68,76,84,92,100,108,116,124,136,148,160,172,188,204,220,240,260,284,308,336,364,396,432,468,508,552,600,652,704,768},
{8,16,24,32,40,48,56,64,72,80,88,100,112,124,136,148,160,172,184,196,212,228,244,260,280,300,320,344,368,396,424,456,492,532,572,616,664,716,768},
{12,24,36,48,60,72,84,96,108,120,132,144,156,172,188,204,220,236,252,268,288,308,328,348,372,396,420,448,476,508,544,580,620,664,712,764,768}};
static const uint16_t S768[6][15] = {
{4,8,12,16,20,24,32,40,48,64,92,96}, {4,8,12,16,20,24,32,40,48,64,92,96},
{4,8,12,16,20,28,36,44,56,68,80,96}, {4,8,12,16,20,24,28,36,44,52,64,76,92,96},
{4,8,12,16,20,24,28,32,40,48,60,72,88,96}, {4,8,12,16,20,24,28,36,44,52,60,72,88,96}};
static const int family[12] = {0,0,1,2,2,2,3,3,4,4,4,5};
static const int tns_max[12][2] = {{31,9},{31,9},{34,10},{40,14},{42,14},{51,14},{47,15},{47,15},
                                   {43,15},{43,15},{43,15},{40,15}};
static int bands_of(int rate, int lines, bool sh, int *e)
{
    int n = 0;
    e[0] = 0;
    if (lines == 768) {
        const uint16_t *t = sh ? S768[family[rate]] : L768[family[rate]];
        while (e[n] < (sh ? 96 : 768)) { e[n + 1] = t[n]; n++; }
    } else {
        const uint16_t *t = sh ? sfb_offsets_128[rate] : sfb_offsets_1024[rate];
        n = sh ? num_sfbs_128[rate] : num_sfbs_1024[rate];
        for (int i = 0; i <= n; i++) e[i] = t[i];
    }
    return n;
}

/* ---- configuration ---- */
static const uint32_t rate_list[32] = {96000,88200,64000,48000,44100,32000,24000,22050,16000,12000,
    11025,8000,7350,0,0,57600,51200,40000,38400,34150,28800,25600,20000,19200,17075,14400,12800,9600};

static int table_rate(double core, bool is768)
{
    static const double lo[11] = {92017,75132,55426,46009,37566,27713,23004,18783,13856,11502,9391};
    if (is768) core = core * 4 / 3;
    for (int i = 0; i < 11; i++) if (core >= lo[i]) return i;
    return 11;
}

/* Writes a random configuration and the parse expected of it. */
static void write_config(UsacConfig *c, int layout)
{
    static const int counts[14] = {0,1,2,3,4,5,6,8,2,3,4,7,8,24};
    static const int bandcode[8] = {0,28,20,14,10,7,5,4};
    memset(c, 0, sizeof *c);
    int idx = chance(70) ? range(0, 12) : chance(70) ? range(15, 27) : 31;
    put((uint32_t)idx, 5);
    c->output_rate = rate_list[idx];
    if (idx == 31) { c->output_rate = rnd(4) ? 4000 + rnd(200000) : 1000 + rnd(1 << 23); put(c->output_rate, 24); }
    put((uint32_t)layout, 3);
    c->core_lines = (layout == 0 || layout == 2) ? 768 : 1024;
    c->output_lines = (uint16_t[]){768, 1024, 2048, 2048, 4096}[layout];
    c->core_rate = layout < 2 ? c->output_rate : layout == 2 ? (uint32_t)(c->output_rate * 0.375)
                 : c->output_rate / (layout == 3 ? 2 : 4);
    c->rate_index = (uint8_t)table_rate(c->core_rate, c->core_lines == 768);
    int cc = range(0, 13);
    put((uint32_t)cc, 5);
    c->channels = (uint8_t)counts[cc];
    if (cc == 0) {
        c->channels = (uint8_t)range(1, 255);
        put_esc(c->channels, 5, 8, 16);
        for (int i = 0; i < c->channels; i++) put_rnd(5);
    }
    c->n_elements = (uint8_t)range(1, 16);
    put_esc(c->n_elements - 1u, 4, 8, 16);
    for (int i = 0; i < c->n_elements; i++) {
        UsacElement *e = &c->elem[i];
        e->type = (uint8_t)rnd(4);
        put(e->type, 2);
        if (e->type == 3) {
            e->ext_type = chance(80) ? rnd(16) : rnd(65806);
            put_esc(e->ext_type, 4, 8, 16);
            uint32_t len = chance(80) ? rnd(5) : rnd(500);
            put_esc(len, 4, 8, 16);
            bool d = chance(50);
            put(d, 1);
            if (d) { e->ext_default_len = 1 + (chance(50) ? rnd(20) : rnd(65791)); put_esc(e->ext_default_len - 1u, 8, 16, 0); }
            put(e->ext_fragmented = chance(50), 1);
            while (len--) put_rnd(8);
        } else if (e->type != 2) {
            put(0, 1);
            put(e->noise_fill = chance(50), 1);
            if (layout < 2) continue;
            e->sbr_harmonic = put_rnd(1); e->sbr_inter_tes = put_rnd(1); e->sbr_pvc = put_rnd(1);
            e->sbr_start = (uint8_t)put_rnd(4); e->sbr_stop = (uint8_t)put_rnd(4);
            bool x1 = put_rnd(1), x2 = put_rnd(1);
            e->sbr_scale = 2; e->sbr_alter = 1; e->sbr_noise = 2;
            e->sbr_lim_bands = 2; e->sbr_lim_gains = 2; e->sbr_interpol = 1; e->sbr_smooth = 1;
            if (x1) { e->sbr_scale = (uint8_t)put_rnd(2); e->sbr_alter = (uint8_t)put_rnd(1); e->sbr_noise = (uint8_t)put_rnd(2); }
            if (x2) { e->sbr_lim_bands = (uint8_t)put_rnd(2); e->sbr_lim_gains = (uint8_t)put_rnd(2);
                      e->sbr_interpol = (uint8_t)put_rnd(1); e->sbr_smooth = (uint8_t)put_rnd(1); }
            if (e->type != 1) continue;
            e->stereo_mode = (uint8_t)put_rnd(2);
            if (!e->stereo_mode) continue;
            uint32_t code = 1 + rnd(7);
            put(code, 3); e->mps_bands = (uint8_t)bandcode[code];
            e->mps_gain = (uint8_t)put_rnd(3); e->mps_temp_shape = (uint8_t)put_rnd(2);
            e->mps_decorr = (uint8_t)rnd(3); put(e->mps_decorr, 2); e->mps_high_rate = put_rnd(1); e->mps_phase = put_rnd(1);
            if (put_rnd(1)) e->mps_phase_bands = (uint8_t)(1 + put_rnd(5));
            if (e->stereo_mode >= 2) { e->mps_res_bands = (uint8_t)put_rnd(5); e->mps_pseudo_lr = put_rnd(1); }
            if (e->mps_temp_shape == 2) e->mps_env_quant = put_rnd(1);
        }
    }
    bool x = chance(40);
    put(x, 1);
    if (x) {
        int n = range(1, 30);
        put_esc((uint32_t)n - 1, 2, 4, 8);
        while (n--) { uint32_t len = rnd(40); put_esc(rnd(300), 4, 8, 16); put_esc(len, 4, 8, 16); while (len--) put_rnd(8); }
    }
}

static bool same_config(const UsacConfig *a, const UsacConfig *b)
{
#define F(f) if (a->f != b->f) { printf("field " #f " %u %u\n", (unsigned)a->f, (unsigned)b->f); return false; }
    F(output_rate) F(core_rate) F(core_lines) F(output_lines) F(channels) F(n_elements) F(rate_index)
    for (int i = 0; i < a->n_elements; i++) {
#define E(f) F(elem[i].f)
        E(type) E(noise_fill) E(stereo_mode) E(sbr_harmonic) E(sbr_inter_tes) E(sbr_pvc) E(sbr_start)
        E(sbr_stop) E(sbr_scale) E(sbr_alter) E(sbr_noise) E(sbr_lim_bands) E(sbr_lim_gains)
        E(sbr_interpol) E(sbr_smooth) E(mps_bands) E(mps_gain) E(mps_temp_shape) E(mps_decorr)
        E(mps_phase_bands) E(mps_res_bands) E(mps_high_rate) E(mps_phase) E(mps_pseudo_lr)
        E(mps_env_quant) E(ext_type) E(ext_default_len) E(ext_fragmented)
    }
    return true;
}

static int test_config(int n)
{
    UsacConfig want, got;
    BitReader bs;
    for (int i = 0; i < n; i++) {
        begin();
        write_config(&want, i % 5);
        uint32_t bits = written;
        put_rnd(24);
        bits_init(&bs, out, bytes());
        UsacStatus r = usac_config_parse(&bs, &got);
        CHECK(r == USAC_OK, "config %d status %d", i, r);
        CHECK(same_config(&want, &got), "config %d", i);
        CHECK(bits_get_consumed(&bs) == bits, "config %d bits", i);
        bits_init(&bs, out, bits / 8 ? rnd(bits / 8) : 0);
        CHECK(usac_config_parse(&bs, &got) != USAC_OK, "truncated config accepted");
    }
    /* 48 kHz, 1024 lines, stereo, 1 element: pair, no warp, noise filling, no extensions */
    static const uint8_t lit[3] = {0x19, 0x10, 0x28};
    bits_init(&bs, lit, 3);
    CHECK(usac_config_parse(&bs, &got) == USAC_OK, "literal");
    CHECK(got.output_rate == 48000 && got.core_lines == 1024 && got.channels == 2 && got.n_elements == 1
          && got.elem[0].type == USAC_ELEM_PAIR && got.elem[0].noise_fill && got.rate_index == 3
          && bits_get_consumed(&bs) == 22, "literal fields");
    /* rejections: rate 13, layout 5, channels 14, 17 elements, warping, rate 0 */
    static const struct { int v[12][2]; UsacStatus want; } bad[] = {
        {{{13,5},{1,3},{1,5}}, USAC_ERR_DATA}, {{{3,5},{5,3},{1,5}}, USAC_ERR_DATA},
        {{{3,5},{1,3},{14,5}}, USAC_ERR_DATA}, {{{3,5},{1,3},{1,5},{15,4},{1,8}}, USAC_ERR_UNSUPPORTED},
        {{{3,5},{1,3},{1,5},{0,4},{0,2},{1,1}}, USAC_ERR_UNSUPPORTED},
        {{{31,5},{0,24},{1,3},{1,5}}, USAC_ERR_DATA}};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        begin();
        for (int k = 0; k < 12; k++) put((uint32_t)bad[i].v[k][0], bad[i].v[k][1]);
        put(0, 32); put(0, 32);
        bits_init(&bs, out, bytes());
        CHECK(usac_config_parse(&bs, &got) == bad[i].want, "rejection %zu", i);
    }
    /* frame extensions */
    for (int i = 0; i < 400; i++) {
        UsacElement e = {.type = USAC_ELEM_EXT, .ext_default_len = (uint16_t)rnd(20), .ext_fragmented = chance(50)};
        uint32_t len = chance(70) ? rnd(255) : 253 + rnd(1000);
        begin();
        bool present = chance(80), def = chance(40);
        uint32_t kind = 3;
        put(present, 1);
        if (present) {
            put(def, 1);
            if (def) len = e.ext_default_len;
            else if (len < 255) put(len, 8);
            else { put(255, 8); put(len - 253, 16); }
            if (len && e.ext_fragmented) kind = put_rnd(2);
            while (len--) put_rnd(8);
        }
        uint32_t bits = written;
        put_rnd(16);
        bits_init(&bs, out, bytes());
        bool whole;
        bits_skip(&bs, usac_extension_bits(&bs, &e, &whole));
        CHECK(bits_get_consumed(&bs) == bits && whole == (kind == 3), "extension %d", i);
    }
    return n;
}

/* ---- reference model of frames ---- */
typedef struct { int seq, shape, lines, nwin, nb, limit, ng, glen[8], e[70]; } RWin;
typedef struct { int n[8], res[8], len[8][3], order[8][3], dir[8][3], comp[8][3], c[8][3][15]; } RTns;
typedef struct {
    int prev_seq[2], prev_shape[2];
    bool prev_lpd[2];
    int prev_lines;                     /* 0 when not usable */
    double prev_spec[2][1024];
    int pred[32][2];
    UsacAcRow row[2];
} RState;

static double ref[2][1024];
static UsacWindow refwin[2];
static uint32_t rseed[2];
static double biggest, biggest_before;   /* intermediate value of the frame, the scale of rounding errors */
static double noted(double v) { if (fabs(v) > biggest) biggest = fabs(v); return v; }
static long n_lines, n_frames, seen[5], cover[24];

static void random_window(const UsacConfig *c, RWin *w, const RState *st, int ch, int coded)
{
    memset(w, 0, sizeof *w);
    w->seq = coded; w->shape = (int)rnd(2);
    bool sh = coded == 2;
    int p = st->prev_seq[ch];
    if (coded == 1 && (p == 1 || p == 2 || p == 4)) w->seq = 4;
    w->nwin = sh ? 8 : 1;
    w->lines = c->core_lines / w->nwin;
    w->nb = bands_of(c->rate_index, c->core_lines, sh, w->e);
    w->limit = chance(5) ? 0 : chance(20) ? w->nb : range(1, w->nb);
}
static void put_window(RWin *w)
{
    put(w->seq == 4 ? 1u : (uint32_t)w->seq, 2);
    put((uint32_t)w->shape, 1);
    put((uint32_t)w->limit, w->nwin == 8 ? 4 : 6);
    w->ng = 1; w->glen[0] = 1;
    int bias = range(0, 100);
    for (int i = 1; i < w->nwin; i++) {
        bool join = chance(bias);
        put(join, 1);
        if (join) w->glen[w->ng - 1]++; else w->glen[w->ng++] = 1;
    }
}
static void put_tns(const RWin *w, RTns *t)
{
    bool sh = w->nwin == 8;
    memset(t, 0, sizeof *t);
    for (int i = 0; i < w->nwin; i++) {
        t->n[i] = (int)rnd(sh ? 2 : 4);
        put((uint32_t)t->n[i], sh ? 1 : 2);
        if (!t->n[i]) continue;
        t->res[i] = (int)put_rnd(1);
        for (int f = 0; f < t->n[i]; f++) {
            t->len[i][f] = chance(20) ? (int)rnd(sh ? 16 : 64) : (int)rnd(sh ? 10 : 25);
            put((uint32_t)t->len[i][f], sh ? 4 : 6);
            t->order[i][f] = chance(15) ? 0 : (int)rnd(sh ? 8 : 16);
            put((uint32_t)t->order[i][f], sh ? 3 : 4);
            if (!t->order[i][f]) continue;
            t->dir[i][f] = (int)put_rnd(1);
            t->comp[i][f] = (int)put_rnd(1);
            int bits = 3 + t->res[i] - t->comp[i][f], m = 1 << (bits - 1);
            for (int k = 0; k < t->order[i][f]; k++) {
                /* moderate: near-unit reflection makes float and double diverge */
                int cap = t->res[i] ? 3 : 1, v = range(-m, m - 1);
                if (k > 3 || v > cap || v < -cap) v = range(m > 2 ? -1 : 0, 1);
                if (chance(2)) v = range(-m, m - 1);
                t->c[i][f][k] = v;
                put((uint32_t)v & ((1u << bits) - 1), bits);
            }
        }
    }
}
static void ref_tns(const UsacConfig *c, const RWin *w, const RTns *t, double *x)
{
    int mb = tns_max[c->rate_index][w->nwin == 8];
    if (mb > w->limit) mb = w->limit;
    for (int i = 0; i < w->nwin; i++, x += w->lines) {
        int top = w->nb;
        for (int f = 0; f < t->n[i]; f++) {
            int bot = top - t->len[i][f] > 0 ? top - t->len[i][f] : 0, ord = t->order[i][f];
            int lo = w->e[bot < mb ? bot : mb], hi = w->e[top < mb ? top : mb];
            double a[16] = {1}, b[16];
            top = bot;
            for (int m = 1; m <= ord; m++) {
                int v = t->c[i][f][m - 1];
                double q = ((t->res[i] ? 8 : 4) + (v >= 0 ? -0.5 : 0.5)) / (acos(-1) / 2), k = sin(v / q);
                for (int j = 1; j < m; j++) b[j] = a[j] + k * a[m - j];
                for (int j = 1; j < m; j++) a[j] = b[j];
                a[m] = k;
            }
            int step = t->dir[i][f] ? -1 : 1, at = t->dir[i][f] ? hi - 1 : lo;
            for (int n = 0; n < hi - lo; n++, at += step)
                for (int j = 1; j <= ord && j <= n; j++) x[at] -= noted(a[j] * x[at - step * j]);
        }
    }
}

static void put_channel(const UsacConfig *c, const UsacElement *el, RState *st, int ch, RWin *w,
                        bool common, RTns *own, bool indep, double *x)
{
    int sf[8][64], gg = chance(3) ? range(0, 255) : range(70, 140), prev, level = 0, off = 0;
    static int q[1024];
    put((uint32_t)gg, 8);
    if (el->noise_fill) { level = (int)put_rnd(3); off = (int)put_rnd(5); }
    if (!common) {
        random_window(c, w, st, ch, (int)rnd(4));
        put_window(w);
    }
    prev = gg;
    for (int g = 0; g < w->ng; g++)
        for (int b = 0; b < w->limit; b++) {
            int v = chance(1) ? range(0, 255) : range(80, 130);
            if (v > prev + 60) v = prev + 60;
            if (v < prev - 60) v = prev - 60;
            if (!g && !b) v = gg; else put_delta(v - prev);
            sf[g][b] = prev = v;
        }
    if (own) put_tns(w, own);
    bool reset = indep || chance(30);
    if (!indep) put(reset, 1);
    cover[reset]++;
    int peak = chance(10) ? 8191 : chance(50) ? 2 : 40, density = range(1, 100), hot = range(0, 20);
    memset(q, 0, sizeof q);
    for (int i = 0; i < w->nwin; i++)
        for (int k = 0; k < w->e[w->limit]; k++) {
            int b = 0;
            while (w->e[b + 1] <= k) b++;
            /* whole bands of zeros in every window of a group */
            bool dead = (b * 7 + hot) % 5 < 2;
            if (!dead && chance(density)) q[i * w->lines + k] = chance(10) ? range(-peak, peak) : range(-2, 2);
        }
    for (int i = 0; i < w->nwin; i++)
        put_spectrum(&st->row[ch], q + i * w->lines, w->e[w->limit], w->lines, reset && !i, chance(70));

    int start = c->core_lines == 768 ? (w->nwin == 8 ? 15 : 120) : (w->nwin == 8 ? 20 : 160), first = 0;
    memset(x, 0, 1024 * sizeof *x);
    for (int g = 0; g < w->ng; first += w->glen[g++])
        for (int b = 0; b < w->limit; b++)
            for (int i = first; i < first + w->glen[g]; i++) {
                bool any = false;
                int s = sf[g][b];
                for (int j = first; j < first + w->glen[g]; j++)
                    for (int k = w->e[b]; k < w->e[b + 1]; k++) any |= q[j * w->lines + k] != 0;
                if (el->noise_fill && !any) s += off - 16;
                for (int k = w->e[b]; k < w->e[b + 1]; k++) {
                    int v = q[i * w->lines + k];
                    double y = pow(abs(v), 4 / 3.) * (v < 0 ? -1 : 1);
                    if (el->noise_fill && w->e[b] >= start && !v) {
                        rseed[ch] = rseed[ch] * 69069 + 5;
                        if (level) { y = pow(2, (level - 14) / 3.) * (rseed[ch] >> 16 & 1 ? -1 : 1); cover[2]++; }
                    }
                    x[i * w->lines + k] = noted(y * pow(2, (s - 100) / 4.));
                }
            }
}

static const int Ctab[4][4][3] = {
    {{0,0,-16384},{-1499,-1876,-17718},{-1499,1876,-17718},{-2998,0,-19052}},
    {{-3364,-3401,-18584},{-3433,-3447,-18608},{-4863,-1525,-19918},{-4932,-1572,-19942}},
    {{-3364,3401,-18584},{-4863,1525,-19918},{-3433,3447,-18608},{-4932,1572,-19942}},
    {{-6728,0,-20785},{-6797,-46,-20808},{-6797,46,-20808},{-6866,0,-20831}}};
static const int Ptab[4][4] = {{0,3477,8192,10430},{1950,4054,6114,6982},{1262,1285,1299,1304},{857,866,871,873}};
static double mirrored(const double *x, int i, int n) { return x[i < 0 ? -1 - i : i >= n ? 2 * n - 1 - i : i]; }

typedef struct { int mode, d, cplx, use_prev, S; bool used[8][64]; int v[8][32][2]; } RStereo;

static void put_stereo(const RWin *w, RState *st, bool indep, RStereo *s, int S)
{
    memset(s, 0, sizeof *s);
    s->S = S; s->mode = (int)put_rnd(2);
    cover[4 + s->mode]++;
    int pairs = (S + 1) / 2, dens = range(0, 100);
    if (s->mode == 1 || s->mode == 2)
        for (int g = 0; g < w->ng; g++)
            for (int b = 0; b < S; b++) {
                s->used[g][b] = s->mode == 2 || chance(dens);
                if (s->mode == 1) put(s->used[g][b], 1);
            }
    if (s->mode != 3 || (st->prev_seq[0] == 2) != (w->nwin == 8)) memset(st->pred, 0, sizeof st->pred);
    if (s->mode != 3) return;
    bool all = put_rnd(1), pu[8][32], along = false;
    for (int g = 0; g < w->ng; g++)
        for (int p = 0; p < pairs; p++) {
            pu[g][p] = all || chance(dens);
            if (!all) put(pu[g][p], 1);
            for (int b = 2 * p; b < 2 * p + 2 && b < S; b++) s->used[g][b] = pu[g][p];
        }
    s->d = (int)put_rnd(1); s->cplx = (int)put_rnd(1);
    if (s->cplx && !indep) s->use_prev = (int)put_rnd(1);
    if (!indep) along = put_rnd(1);
    cover[8 + s->d * 8 + s->cplx * 4 + s->use_prev * 2 + along]++;
    int last[32][2];
    memcpy(last, st->pred, sizeof last);
    for (int g = 0; g < w->ng; g++) {
        for (int p = 0; p < pairs; p++)
            for (int k = 0; k < (s->cplx ? 2 : 1); k++)
                if (pu[g][p]) {
                    int r = along ? last[p][k] : p ? s->v[g][p - 1][k] : 0;
                    s->v[g][p][k] = range(-30, 30);
                    put_delta(r - s->v[g][p][k]);
                }
        memcpy(last, s->v[g], sizeof last);
    }
    memcpy(st->pred, last, sizeof last);
}

static void ref_stereo(const RWin *w, const RState *st, const RStereo *s)
{
    static double D[1024], P[1024], E[1024];
    int N = w->lines, win = 0, sg = s->d ? -1 : 1;
    bool have = s->use_prev && st->prev_lines == N;
    static const int cls[5] = {0, 1, 0, 2, 3};
    const int *c3 = Ctab[cls[w->seq]][st->prev_shape[0] * 2 + w->shape];
    const int *p4 = Ptab[(w->seq >= 3 ? 2 : 0) + st->prev_shape[0]];
    double c[7] = {c3[0], c3[1], c3[2], 0, -c3[2], -c3[1], -c3[0]};
    double p[7] = {p4[0], p4[1], p4[2], p4[3], p4[2], p4[1], p4[0]};
    if (have) noted(biggest_before);
    if (have) for (int i = 0; i < N; i++) P[i] = (st->prev_spec[0][i] + sg * st->prev_spec[1][i]) / 2;
    for (int g = 0; g < w->ng; g++)
        for (int j = 0; j < w->glen[g]; j++, win++) {
            double *a = ref[0] + win * N, *b = ref[1] + win * N;
            for (int i = 0; i < N; i++) {
                int band = 0;
                while (w->e[band + 1] <= i) band++;
                bool u = band < s->S && s->used[g][band];
                if (s->mode < 3) {
                    double l = a[i], r = b[i];
                    if (u) { a[i] = l + r; b[i] = l - r; }
                    continue;
                }
                D[i] = u ? a[i] : (a[i] + sg * b[i]) / 2;
            }
            if (s->mode < 3) continue;
            for (int i = 0; i < N; i++) {
                double x = 0, y = 0;
                for (int k = 0; k < 7; k++) {
                    x += c[k] * mirrored(D, i + k - 3, N);
                    if (have) y += p[k] * mirrored(P, i + k - 3, N);
                }
                E[i] = (x + (i % 2 ? y : -y)) / 32768;
            }
            for (int i = 0; i < w->e[s->S]; i++) {
                int band = 0;
                while (w->e[band + 1] <= i) band++;
                if (!s->used[g][band]) continue;
                double side = b[i] - noted(.1 * s->v[g][band / 2][0] * D[i]) - .1 * s->v[g][band / 2][1] * noted(E[i]);
                a[i] = D[i] + side;
                b[i] = sg * (D[i] - side);
            }
            memcpy(P, D, sizeof P);
            have = true;
        }
}

/* Writes one random frame of an element and computes ref[] and refwin[]. */
static void write_frame(const UsacConfig *c, const UsacElement *el, RState *st, bool indep, bool plain)
{
    int nch = el->type == USAC_ELEM_PAIR && el->stereo_mode != 1 ? 2 : 1;
    bool lfe = el->type == USAC_ELEM_LFE, lp[2] = {0}, tns_on[2] = {0}, after = false, common = false;
    bool joint, stereo = false, mine[2] = {0};
    static RWin w[2]; static RTns t[2]; static RStereo s;
    int S = 0;
    for (int i = 0; i < nch && !lfe; i++) put(lp[i] = !plain && chance(4), 1);
    joint = nch == 2 && !lp[0] && !lp[1];
    if (joint) {
        bool active = !plain && chance(60);
        put(active, 1);
        common = plain ? false : chance(75);
        put(common, 1);
        if (common) {
            random_window(c, &w[0], st, 0, (int)rnd(4));
            put_window(&w[0]);
            w[1] = w[0];
            if (w[0].seq == 1 || w[0].seq == 4) {
                int p = st->prev_seq[1];
                w[1].seq = p == 1 || p == 2 || p == 4 ? 4 : 1;
            }
            bool same = chance(50);
            put(same, 1);
            if (!same) { w[1].limit = range(0, w[1].nb); put((uint32_t)w[1].limit, w[1].nwin == 8 ? 4 : 6); }
            S = w[0].limit > w[1].limit ? w[0].limit : w[1].limit;
            put_stereo(&w[0], st, indep, &s, S);
            stereo = true;
        }
        if (active) {
            bool ct = false;
            if (common) put(ct = chance(40), 1);
            after = put_rnd(1);
            if (ct) { put_tns(&w[0], &t[0]); t[1] = t[0]; tns_on[0] = tns_on[1] = true; cover[3]++; }
            else {
                int which = (int)rnd(3);
                put(which == 2, 1);
                if (which < 2) put((uint32_t)which, 1);
                mine[0] = which != 1; mine[1] = which != 0;
            }
        }
    }
    if (!common) memset(st->pred, 0, sizeof st->pred);
    memset(refwin, 0, sizeof refwin);
    for (int i = 0; i < nch; i++) {
        if (lp[i]) {
            put_lpd(indep, st->prev_lpd[i], c->core_lines, &st->row[i], NULL, 0);
            refwin[i] = (UsacWindow){2, 0, true, false};
            continue;
        }
        if (!joint && !lfe) put(mine[i] = !plain && chance(50), 1);
        put_channel(c, el, st, i, &w[i], common, mine[i] ? &t[i] : NULL, indep, ref[i]);
        tns_on[i] |= mine[i];
        refwin[i] = (UsacWindow){(uint8_t)w[i].seq, (uint8_t)w[i].shape, false, false};
        seen[w[i].seq]++;
        bool al = !plain && chance(5);
        put(al, 1);
        if (al) {
            put(40u + (uint32_t)i, 7);
            put(0, c->core_lines / (w[i].nwin == 8 ? 128 : 64)); /* vectors of 8 zeros */
            refwin[i].aliasing_data = true;
        }
    }
    if (stereo && after) ref_stereo(&w[0], st, &s);
    for (int i = 0; i < nch; i++) if (tns_on[i]) ref_tns(c, &w[i], &t[i], ref[i]);
    if (stereo && !after) ref_stereo(&w[0], st, &s);

    st->prev_lines = 0;
    if (joint && w[0].lines == w[1].lines) {
        st->prev_lines = w[0].lines;
        for (int i = 0; i < 2; i++)
            memcpy(st->prev_spec[i], ref[i] + (w[i].nwin - 1) * w[i].lines, (size_t)w[i].lines * sizeof(double));
    }
    for (int i = 0; i < nch; i++) {
        st->prev_seq[i] = refwin[i].sequence; st->prev_shape[i] = refwin[i].shape; st->prev_lpd[i] = lp[i];
    }
}

static float specs[2][1024], keep[2][1024];
static UsacLpdState *no_lpd[2];
static UsacCoreScratch scratch;

static void random_setup(UsacConfig *c, UsacElement *el, int i)
{
    memset(c, 0, sizeof *c); memset(el, 0, sizeof *el);
    c->rate_index = (uint8_t)(i % 12);
    c->core_lines = i / 12 % 2 ? 768 : 1024;
    el->type = (uint8_t)(chance(60) ? USAC_ELEM_PAIR : rnd(3));
    el->noise_fill = el->type != USAC_ELEM_LFE && chance(50);
    el->stereo_mode = el->type == USAC_ELEM_PAIR && chance(30) ? (uint8_t)rnd(4) : 0;
}

static void test_frames(int streams)
{
    double worst = 0;
    for (int i = 0; i < streams; i++) {
        UsacConfig c; UsacElement el; RState rs; UsacCoreState st;
        bool plain = i % 8 == 7;
        random_setup(&c, &el, i);
        memset(&rs, 0, sizeof rs); memset(&st, 0, sizeof st);
        uint32_t seed[2];
        for (int ch = 0; ch < 2; ch++) seed[ch] = rseed[ch] = rnd(1u << 31);
        bool same_seed = !plain;
        if (plain) seed[0] ^= 0x5a5a5a5a;
        for (int f = 0; f < 8; f++) {
            bool indep = f == 0 || chance(20);
            begin();
            put_rnd(range(0, 7));
            uint32_t skip = written;
            biggest_before = biggest;
            biggest = 1e-30;
            write_frame(&c, &el, &rs, indep, plain);
            uint32_t bits = written;
            put_rnd(17);
            BitReader bs; const UsacWindow *win = st.prev;
            bits_init(&bs, out, bytes());
            bits_skip(&bs, skip);
            memset(&scratch, 0xff, sizeof scratch); memset(specs, 0xff, sizeof specs);
            UsacStatus r = usac_core_element(&bs, &c, &el, &st, indep, seed, specs, keep, &scratch, no_lpd);
            CHECK(r == USAC_OK, "stream %d frame %d status %d", i, f, r);
            CHECK(bits_get_consumed(&bs) == bits, "stream %d frame %d: %u bits, want %u", i, f, bits_get_consumed(&bs), bits);
            if (same_seed) CHECK(!memcmp(seed, rseed, sizeof seed), "stream %d frame %d noise count", i, f);
            int nch = el.type == USAC_ELEM_PAIR && el.stereo_mode != 1 ? 2 : 1;
            double peak = biggest;
            for (int ch = 0; ch < nch; ch++) {
                CHECK(win[ch].sequence == refwin[ch].sequence && win[ch].shape == refwin[ch].shape
                      && win[ch].linear_prediction == refwin[ch].linear_prediction
                      && win[ch].aliasing_data == refwin[ch].aliasing_data, "stream %d frame %d window", i, f);
                if (refwin[ch].linear_prediction) continue;
                for (int k = 0; k < c.core_lines; k++) {
                    double got = specs[ch][k], want = ref[ch][k], err;
                    if (plain) { got = fabs(got); want = fabs(want); }
                    err = fabs(got - want) / (plain ? fmax(want, 1e-30) : peak);
                    CHECK(err < 3e-5, "stream %d frame %d ch %d line %d: %g want %g peak %g", i, f, ch, k, got, want, peak);
                    if (err > worst) worst = err;
                    n_lines++;
                }
            }
            memcpy(keep, specs, sizeof keep);
            n_frames++;
        }
    }
    printf("frames %ld, lines %ld, worst error / peak %.2g\n", n_frames, n_lines, worst);
    printf("windows long %ld start %ld short %ld stop %ld stop-start %ld\n", seen[0], seen[1], seen[2], seen[3], seen[4]);
    printf("reset off %ld on %ld, noise lines %ld, common TNS %ld, masks %ld %ld %ld %ld\nprediction:",
           cover[0], cover[1], cover[2], cover[3], cover[4], cover[5], cover[6], cover[7]);
    for (int i = 8; i < 24; i++) printf(" %ld", cover[i]);
    printf("\n");
}

/* ---- by hand ---- */
typedef struct { int q[4]; } Four;
static void put_simple(int gg, const int *noise, const int *q, int lg, const int *deltas, int nd)
{
    static UsacAcRow row;
    int x[1024] = {0};
    memcpy(x, q, 4 * sizeof *q);
    put((uint32_t)gg, 8);
    if (noise) { put((uint32_t)noise[0], 3); put((uint32_t)noise[1], 5); }
    if (lg < 0) { lg = -lg; put(0, 2); put(0, 1); put((uint32_t)lg / 4, 6); }
    for (int i = 0; i < nd; i++) put_delta(deltas[i]);
    put_spectrum(&row, x, lg, 1024, true, true);
    put(0, 1);
}
static void run_hand(int type, bool nf, UsacCoreState *st, const char *name)
{
    UsacConfig c = {.core_lines = 1024, .rate_index = 3};
    UsacElement el = {.type = (uint8_t)type, .noise_fill = nf};
    BitReader bs; uint32_t seed[2] = {0}, bits = written;

    bits_init(&bs, out, bytes());
    CHECK(usac_core_element(&bs, &c, &el, st, true, seed, specs, keep, &scratch, no_lpd) == USAC_OK, "%s", name);
    CHECK(bits_get_consumed(&bs) == bits, "%s bits", name);
}
static void near(float got, double want) { CHECK(fabs(got - want) < 2e-6 * (1 + fabs(want)), "%g want %g", got, want); }

static int test_by_hand(void)
{
    static const int q1[4] = {1, -1, 8, 0}, a[4] = {8, 1, 0, 0}, b[4] = {1, 0, 0, 0}, z[4] = {0}, d0[60] = {0};
    UsacCoreState st;

    /* LFE: gain 104 doubles; 8^(4/3) = 16 */
    memset(&st, 0, sizeof st); begin();
    put_simple(104, NULL, q1, -4, d0, 0);
    run_hand(USAC_ELEM_LFE, false, &st, "lfe");
    near(specs[0][0], 2); near(specs[0][1], -2); near(specs[0][2], 32); near(specs[0][3], 0); near(specs[0][4], 0);

    /* sum and difference */
    begin(); put(0, 2); put(0, 1); put(1, 1); /* frequency domain, no TNS, common window */
    put(0, 2); put(0, 1); put(1, 6); put(1, 1); put(2, 2);
    put_simple(100, NULL, a, 4, d0, 0); put_simple(100, NULL, b, 4, d0, 0);
    run_hand(USAC_ELEM_PAIR, false, &st, "ms");
    near(specs[0][0], 17); near(specs[1][0], 15); near(specs[0][1], 1); near(specs[1][1], 1);

    /* prediction by 0.5 (index 55): side = 1 - 8, L = 16 - 7, R = -(16 + 7) */
    begin(); put(0, 2); put(0, 1); put(1, 1);
    put(0, 2); put(0, 1); put(1, 6); put(1, 1); put(3, 2);
    put(1, 1); put(1, 1); put(0, 1); put_delta(-5);
    put_simple(100, NULL, a, 4, d0, 0); put_simple(100, NULL, b, 4, d0, 0);
    run_hand(USAC_ELEM_PAIR, false, &st, "prediction");
    near(specs[0][0], 9); near(specs[1][0], -23);
    CHECK(st.pred[0] == 5, "prediction value");

    /* imaginary 1.0 (index 50), sine, long, independent: E = (D[i+1] - D[i-1]) / 2,
     * E[0] = (1 - 16) / 2, so side = 1 + 7.5; E[1] = -8: side = 8 */
    memset(&st, 0, sizeof st); begin(); put(0, 2); put(0, 1); put(1, 1);
    put(0, 2); put(0, 1); put(1, 6); put(1, 1); put(3, 2);
    put(1, 1); put(0, 1); put(1, 1); put_delta(0); put_delta(-10);
    put_simple(100, NULL, a, 4, d0, 0); put_simple(100, NULL, b, 4, d0, 0);
    run_hand(USAC_ELEM_PAIR, false, &st, "complex prediction");
    near(specs[0][0], 24.5); near(specs[1][0], 7.5); near(specs[0][1], 9); near(specs[1][1], -7);

    /* 48 kHz: line 160 begins band 22. Level 5 is 1/8, gain 104 is 2, and offset
     * 20 on an empty band another 2 */
    begin(); put(0, 2);
    static const int noise[2] = {5, 20};
    put_simple(104, noise, z, -4 * 23, d0, 22);
    (void)z;
    {
        /* band limit 23 ends at line 176, which put_simple cannot know */
        static UsacAcRow row; int x[1024] = {0};
        begin(); put(0, 2); put(104, 8); put(5, 3); put(20, 5); put(0, 3); put(23, 6);
        for (int i = 0; i < 22; i++) put_delta(0);
        x[150] = 1;
        put_spectrum(&row, x, 176, 1024, true, true); put(0, 1);
    }
    run_hand(USAC_ELEM_SINGLE, true, &st, "noise");
    near(specs[0][150], 2); near(specs[0][151], 0); near(specs[0][159], 0); near(specs[0][176], 0);
    int plus = 0;
    for (int i = 160; i < 176; i++) { near(fabsf(specs[0][i]), .5); plus += specs[0][i] > 0; }
    CHECK(plus > 1 && plus < 15, "noise signs");
    return 5;
}

/* ---- fuzzing ---- */

static void test_fuzz(int iterations)
{
    long status[3] = {0}, configs = 0;
    float (*prev)[1024] = calloc(2, sizeof *prev), (*x)[1024] = calloc(2, sizeof *x);
    UsacLpdState *lpd = malloc(sizeof *lpd);
    UsacCoreScratch *tmp = malloc(sizeof *tmp);
    for (int i = 0; i < iterations; i++) {
        UsacConfig c; UsacElement el; RState rs; UsacCoreState st; BitReader bs;
        random_setup(&c, &el, (int)rnd(24));
        memset(&rs, 0, sizeof rs); memset(&st, 0, sizeof st);
        UsacLpdState *const has_lpd[2] = {chance(50) ? lpd : NULL, NULL};
        uint32_t seed[2] = {rnd(1u << 31), 1};

        /* configurations: random bits or a damaged valid one */
        begin();
        if (chance(50)) { write_config(&c, (int)rnd(5)); } else for (int k = range(1, 60); k--;) put_rnd(8);

        uint32_t len = bytes();
        for (int k = range(0, 4); k--;) out[rnd(len)] ^= (uint8_t)(1u << rnd(8));
        if (chance(30)) len = rnd(len + 1);
        uint8_t *mem = malloc(len ? len : 1);
        memcpy(mem, out, len);
        bits_init(&bs, mem, len);
        UsacConfig parsed;
        if (usac_config_parse(&bs, &parsed) == USAC_OK) {
            configs++;
            for (int k = 0; k < parsed.n_elements; k++)
                if (parsed.elem[k].type == USAC_ELEM_EXT) {
                    bool whole;
                    bits_skip(&bs, usac_extension_bits(&bs, &parsed.elem[k], &whole));
                }
                else if (chance(50)) { c = parsed; el = parsed.elem[k]; }
        }
        free(mem);
        if (c.core_lines == 0) { random_setup(&c, &el, (int)rnd(24)); }

        for (int f = 0; f < 6; f++) {
            bool indep = chance(30);
            begin();
            if (chance(25)) for (int k = range(0, 600); k--;) put_rnd(8);
            else {
                write_frame(&c, &el, &rs, indep, false);
            }

            len = bytes();
            if (len && chance(70)) for (int k = range(0, 6); k--;) out[rnd(chance(50) && len > 20 ? 20 : len)] ^= (uint8_t)(1u << rnd(8));
            if (chance(25)) len = rnd(len + 1);
            mem = malloc(len ? len : 1);
            memcpy(mem, out, len);
            bits_init(&bs, mem, len);
            UsacStatus r = usac_core_element(&bs, &c, &el, &st, indep, seed, x, prev, tmp, has_lpd);
            status[-r]++;
            CHECK(st.prev[0].sequence <= 4 && st.prev[1].sequence <= 4 && st.prev[0].shape <= 1 && st.prev[1].shape <= 1, "state");
            CHECK(!(bs.overread && r == USAC_OK), "overread accepted");
            free(mem);
        }
    }
    free(prev); free(x); free(lpd); free(tmp);
    printf("fuzz: %d streams, configs accepted %ld, frames ok %ld, bad data %ld, unsupported %ld\n",
           iterations, configs, status[0], status[1], status[2]);
}

int main(void)
{
    faad_init_global_tables();
    test_config(1000);
    test_by_hand();
    test_frames(1200);
    test_fuzz(1500);
    return 0;
}
