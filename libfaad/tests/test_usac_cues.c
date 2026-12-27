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

/* The parser of the stereo cues against an independent writer and model. */
#include "usac_mps.h"
#include "usac_writer.h"
#include "usac_mps_books.h"

enum { K_CLD, K_ICC, K_IPD };
static const char *const kind_name[3] = { "CLD", "ICC", "IPD" };

static uint32_t rnd_state = 1;
static uint32_t rnd(uint32_t n) { return ft_rand(&rnd_state) % n; }

/* ---- codebooks, read as text ---- */
typedef struct {
    char name[64];
    int n;
    char sym[128][64];
    char code[128][64];
    long used[128];
} Book;
static Book books[64];
static int n_books;

static void load_books(void)
{
    for (size_t i = 0; i < sizeof(book_text) / sizeof(*book_text); i++) {
        Book *k = &books[n_books++];
        const char *p = book_text[i];
        int len;
        FT_REQUIRE(sscanf(p, "%63s%n", k->name, &len) == 1);
        for (p += len; sscanf(p, "%63s %63s%n", k->sym[k->n], k->code[k->n], &len) == 2; p += len) k->n++;
    }
}

static Book *find_book(const char *name)
{
    for (int i = 0; i < n_books; i++)
        if (!strcmp(books[i].name, name))
            return &books[i];
    fprintf(stderr, "no book %s\n", name);
    exit(1);
}

/* ---- bit writer ---- */
static void put_long(uint64_t v, int n)
{
    if (n > 32) put((uint32_t)(v >> 32), n - 32);
    put((uint32_t)v, n > 32 ? 32 : n);
}

static void put_sym(Book *b, const char *sym)
{
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->sym[i], sym)) {
            for (const char *c = b->code[i]; *c; c++)
                put(*c == '1', 1);
            b->used[i]++;
            return;
        }
    fprintf(stderr, "no symbol %s in %s\n", sym, b->name);
    exit(1);
}

static bool put_flag(bool f)
{
    put(f, 1);
    return f;
}

static void put_grouped(const int *v, int n, int L)
{
    int g = 1;
    switch (L) {
    case 3: g = 5; break;
    case 7: g = 6; break;
    case 11: g = 2; break;
    case 13: case 19: case 51: g = 4; break;
    case 25: g = 3; break;
    }
    for (int i = 0; i < n; i += g) {
        uint64_t code = 0, range = 1;
        int bits = 0;
        for (int j = i; j < i + g && j < n; j++) {
            code = code * (uint64_t)L + (uint64_t)v[j];
            range *= (uint64_t)L;
        }
        while (((uint64_t)1 << bits) < range)
            bits++;
        put_long(code, bits);
    }
}

/* ---- block writer ---- */
static void put_first(int kind, int v)
{
    char name[40], s[16];
    snprintf(name, sizeof(name), "first_%s", kind_name[kind]);
    snprintf(s, sizeof(s), "%d", v);
    put_sym(find_book(name), s);
}

static void put_single(int kind, int dir, int d)
{
    char name[40], s[16];
    snprintf(name, sizeof(name), "single_%s_%s", kind_name[kind], dir ? "time" : "freq");
    snprintf(s, sizeof(s), "%d", abs(d));
    put_sym(find_book(name), s);
    if (kind != K_IPD && d)
        put(d < 0, 1);
}

static bool book_has(const Book *b, const char *sym)
{
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->sym[i], sym))
            return true;
    return false;
}

/* Tries every (p, q) and flag combination in the decoder's terms. */
static bool put_pair(Book *book, int kind, int M, int a, int b)
{
    for (int i = 0; i < book->n; i++) {
        int p, q;
        if (sscanf(book->sym[i], "%d,%d", &p, &q) != 2)
            continue;
        int x = p + q <= M ? p + q : 2 * M + 1 - p - q;
        int y = p + q <= M ? p - q : q - p;
        int signs = kind != K_IPD && x + y ? 2 : 1;
        int swaps = x != y ? 2 : 1;
        for (int s = 0; s < signs; s++)
            for (int t = 0; t < swaps; t++) {
                int u = s ? -x : x, v = s ? -y : y;
                if ((t ? v : u) != a || (t ? u : v) != b)
                    continue;
                put_sym(book, book->sym[i]);
                if (signs == 2)
                    put((uint32_t)s, 1);
                if (swaps == 2)
                    put((uint32_t)t, 1);
                return true;
            }
    }
    return false;
}

static int ipd_wrap(int v, int M)
{
    /* any representative within -M..M, preferring the one books can hold */
    if (v > M)
        return v - 8;
    if (v - 8 >= -M && rnd(8) == 0)
        return v - 8;
    return v;
}

static bool pairs_fit(int kind, int M, const int *d, int n)
{
    for (int i = 0; i < n; i++)
        if (kind == K_IPD ? d[i] > M && 8 - d[i] > M : abs(d[i]) > M)
            return false;
    return true;
}

static int pick_size(int kind, const int *d, int n)
{
    static const int size[3][4] = { { 3, 5, 7, 9 }, { 1, 3, 5, 7 }, { 7, 1, 3, 5 } };
    int ok[4], k = 0;
    for (int i = 0; i < 4; i++)
        if (pairs_fit(kind, size[kind][i], d, n))
            ok[k++] = i;
    return k ? ok[rnd((uint32_t)k)] : -1;
}

static const int size_of[3][4] = { { 3, 5, 7, 9 }, { 1, 3, 5, 7 }, { 7, 1, 3, 5 } };

static void put_size(int i)
{
    put((uint32_t)(i == 0 ? 0 : i == 1 ? 2 : i == 2 ? 6 : 7), i == 0 ? 1 : i == 1 ? 2 : 3);
}

/* d holds n values, taken two at a time */
static void put_pairs(int kind, int dir, bool across, int M, const int *d, int n)
{
    int esc[64], ne = 0;
    char name[48];
    snprintf(name, sizeof(name), "pair_%s_%s_%s_max%d", kind_name[kind], dir ? "time" : "freq",
             across ? "setpair" : "bandpair", M);
    Book *book = find_book(name);
    bool has_esc = book_has(book, "ESC");
    for (int i = 0; i < n; i += 2) {
        int a = d[i], b = d[i + 1];
        if (kind == K_IPD) {
            a = ipd_wrap(a, M);
            b = ipd_wrap(b, M);
        }
        if ((has_esc && rnd(16) == 0) || !put_pair(book, kind, M, a, b)) {
            put_sym(book, "ESC");
            esc[ne++] = a + M;
            esc[ne++] = b + M;
        }
    }
    put_grouped(esc, ne, 2 * M + 1);
}

/* val: stored values. ref: stored history, NULL if not allowed. */
static void put_block(int kind, bool coarse, int sets, int G, const int *ref,
                      int val[2][28])
{
    static const int L[3][2] = { { 31, 15 }, { 8, 4 }, { 16, 8 } };
    int c[2][28], d[2][28] = { { 0 } }; /* without bands the first value is still sent */
    bool fine_ipd = kind == K_IPD && !coarse;

    if (put_flag(rnd(4) == 0)) {
        int seq[56], n = 0;
        for (int g = 0; g < G; g++)
            for (int s = 0; s < sets; s++)
                seq[n++] = val[s][g];
        put_grouped(seq, n, L[kind][coarse]);
        return;
    }

    for (int s = 0; s < sets; s++)
        for (int g = 0; g < G; g++)
            c[s][g] = fine_ipd ? val[s][g] / 2 : val[s][g];

    bool at = false, bt = false;
    if (sets == 2 || ref)
        at = put_flag(rnd(2));
    if (sets == 2 && (!at || ref))
        bt = put_flag(rnd(2));
    bool ab = at && !ref;
    bool ask = sets == 2 && at && !bt && ref;
    if (ask)
        ab = rnd(2);

    bool pair = rnd(4) != 0, across = pair && sets == 2 && rnd(2);
    int sz[2] = { 0, 0 };
retry:
    for (int s = 0; s < sets; s++) {
        bool t = s ? bt : at;
        for (int g = 0; g < G; g++) {
            int base;
            if (t && g == 0 && across && at != bt)
                base = 0;
            else if (t)
                base = s ? c[0][g] : ab ? c[1][g] : ref[g] / (fine_ipd ? 2 : 1);
            else
                base = g ? c[s][g - 1] : 0;
            int diff = c[s][g] - base;
            /* the difference still runs forward in time */
            if (ab && !s && (g || !across || at == bt)) diff = -diff;
            d[s][g] = kind == K_IPD ? (diff + 8) % 8 : diff;
        }
    }
    int lead = across && at != bt;
    if (across && !at && !bt)
        lead = 1;
    int inter[56], ni = 0;
    if (across) {
        for (int g = lead; g < G; g++) {
            inter[ni++] = d[0][g];
            inter[ni++] = d[1][g];
        }
        sz[0] = pick_size(kind, inter, ni);
    } else if (pair) {
        for (int s = 0; s < sets; s++) {
            int f = !(s ? bt : at);
            sz[s] = pick_size(kind, d[s] + f, (G - f) / 2 * 2);
        }
    }
    if (pair && (sz[0] < 0 || sz[1] < 0)) {
        pair = across = false;
        goto retry;
    }

    put_flag(pair);
    if (pair && sets == 2)
        put_flag(across);
    if (across) {
        put_size(sz[0]);
        if (lead) {
            put_first(kind, d[0][0]);
            put_first(kind, d[1][0]);
        }
        put_pairs(kind, at || bt, true, size_of[kind][sz[0]], inter, ni);
    } else {
        for (int s = 0; s < sets; s++) {
            bool t = s ? bt : at;
            int g = 0;
            if (pair)
                put_size(sz[s]);
            if (!t)
                put_first(kind, d[s][g++]);
            if (pair) {
                int n = (G - g) / 2 * 2;
                put_pairs(kind, t, false, size_of[kind][sz[s]], d[s] + g, n);
                g += n;
            } else {
            }
            for (; g < G; g++)
                put_single(kind, t, d[s][g]);
        }
    }
    if (ask)
        put_flag(ab);
    if (fine_ipd)
        for (int s = 0; s < sets; s++)
            for (int g = 0; g < G; g++)
                put((uint32_t)val[s][g] & 1, 1);
}

/* ---- model of one cue kind ---- */
typedef struct {
    int raw[28];
    bool coarse;
    int last[28];
    bool last_coarse;
} Model;

static const int strides[4] = { 1, 2, 5, 28 };

static int group_sizes(int n, int s, int size[28])
{
    int G = (n - 1) / s + 1, e = G * s - n;
    for (int g = 0; g < G; g++)
        size[g] = s;
    for (int g = 0; e > 0; e--, g = (g + 1) % G)
        size[g]--;
    return G;
}

static int refine(int kind, int v)
{
    v *= 2;
    if (kind == K_CLD)
        v = v == 14 ? 15 : v == -14 ? -15 : v;
    return v;
}

static void put_kind(int kind, int n, int sets, const int *slot, bool indep,
                     Model *m, int full[8][28], bool *sent_coarse)
{
    int mode[8];
    bool done[8] = { false }, crs[8] = { false };

    memset(full, 0, sizeof(int) * 8 * 28);
    for (int i = 0; i < sets; i++) {
        mode[i] = rnd(3) ? 3 : (int)rnd(4);
        put((uint32_t)mode[i], 2);
    }
    for (int i = 0; i < sets; i++) {
        if (mode[i] == 0) {
            memset(m->raw, 0, sizeof(m->raw));
            m->coarse = false;
        }
        if (mode[i] != 3 || done[i])
            continue;
        int j = i + 1, val[2][28] = { { 0 } }, size[28], ref[28] = { 0 };
        while (j < sets && mode[j] != 3)
            j++;
        bool paired = j < sets && rnd(2), coarse = rnd(2);
        int code = rnd(3) ? (int)rnd(2) : (int)rnd(4);
        put_flag(paired);
        put_flag(coarse);
        put((uint32_t)code, 2);
        if (m->coarse != coarse) {
            for (int b = 0; b < n; b++)
                m->raw[b] = coarse ? m->raw[b] / 2 : refine(kind, m->raw[b]);
            m->coarse = coarse;
        }
        int G = group_sizes(n, strides[code], size);
        int off = kind == K_CLD ? (coarse ? 7 : 15) : 0;
        int top = kind == K_CLD ? 2 * off : ((kind == K_ICC ? 8 : 16) >> coarse) - 1;
        for (int g = 0, b = 0; g < G; b += size[g++])
            ref[g] = m->raw[b] + off;
        for (int s = 0; s <= paired; s++) {
            int style = (int)rnd(4), spread = 1 + (int)rnd(5);
            int level = (int)rnd((uint32_t)top + 1);
            for (int g = 0; g < G; g++) {
                int v = style == 0 ? (int)rnd((uint32_t)top + 1)
                        : (style == 1 ? ref[g] : style == 2 && s ? val[0][g] : level) +
                              (int)rnd((uint32_t)(2 * spread + 1)) - spread;
                val[s][g] = level = v < 0 ? 0 : v > top ? top : v;
            }
        }
        bool allowed = !(indep && i == 0);
        put_block(kind, coarse, 1 + paired, G, allowed ? ref : NULL, val);
        for (int s = 0; s <= paired; s++) {
            int t = s ? j : i, b = 0;
            for (int g = 0; g < G; g++)
                for (int k = 0; k < size[g]; k++)
                    full[t][b++] = val[s][g] - off;
            done[t] = true;
            crs[t] = coarse;
            for (b = 0; b < n; b++)
                m->raw[b] = full[t][b];
        }
    }
    for (int i = 0; i < sets; i++)
        for (int b = 0; b < n && crs[i]; b++)
            full[i][b] = refine(kind, full[i][b]);

    for (int i = 0; i < sets; i++) {
        int from = i;
        while (from >= 0 && (mode[from] == 1 || mode[from] == 2))
            from--;
        sent_coarse[i] = from < 0 ? m->last_coarse : crs[from];
    }
    m->last_coarse = sent_coarse[sets - 1];

    for (int b = 0; b < n; b++) {
        int x1 = 0, y1 = m->last[b];
        for (int i = 0; i < sets; i++) {
            int k = i + 1;
            if (mode[i] == 1)
                full[i][b] = y1;
            if (mode[i] == 2) {
                while (k < sets && mode[k] == 2)
                    k++;
                full[i][b] = y1;
                if (k < sets && mode[k] != 1) {
                    int diff = full[k][b] - y1;
                    if (kind == K_IPD && abs(diff) > 8)
                        diff += diff < 0 ? 16 : -16;
                    int v = y1 + (slot[i] - x1) * diff / (slot[k] - x1);
                    full[i][b] = kind == K_IPD ? (v + 16) % 16 : v;
                }
            } else {
                x1 = slot[i];
                y1 = full[i][b];
            }
        }
        m->last[b] = full[sets - 1][b];
    }
}

/* ---- whole frame ---- */
static const int band_counts[7] = { 28, 20, 14, 10, 7, 5, 4 };
static const uint8_t grid_map[7][28] = {
    { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27 },
    { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,14,15,15,16,16,17,17,18,18,18,19,19,19 },
    { 0,0,1,1,2,3,4,4,5,6,6,7,7,8,8,8,9,9,10,10,11,11,12,12,12,13,13,13 },
    { 0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,7,7,8,8,8,8,9,9,9,9,9,9 },
    { 0,0,0,0,1,1,2,2,2,3,3,3,3,4,4,4,4,4,5,5,5,5,6,6,6,6,6,6 },
    { 0,0,0,0,1,1,1,1,2,2,2,2,2,2,3,3,3,3,3,3,3,3,4,4,4,4,4,4 },
    { 0,0,0,0,0,0,1,1,1,1,1,2,2,2,2,2,2,2,2,2,2,2,3,3,3,3,3,3 },
};
static const int phase_default[7] = { 10, 10, 7, 5, 3, 2, 2 };

typedef struct {
    UsacMpsConfig cfg;
    int slots, grid, P;
    Model m[3];
    uint32_t smooth;
    uint8_t smooth_time;
} Stream;

static void new_stream(Stream *s)
{
    memset(s, 0, sizeof(*s));
    s->grid = (int)rnd(7);
    s->slots = rnd(2) ? 64 : 32;
    int B = band_counts[s->grid];
    s->cfg.bands = (uint8_t)B;
    s->cfg.high_rate = rnd(4) != 0;
    s->cfg.phase = rnd(3) != 0;
    s->cfg.temp_shape = (uint8_t)rnd(4);
    if (rnd(2))
        s->cfg.phase_bands = (uint8_t)(1 + rnd((uint32_t)B + 1));
    if (rnd(3) == 0)
        s->cfg.res_bands = (uint8_t)(1 + rnd((uint32_t)B));
    s->P = s->cfg.phase_bands ? s->cfg.phase_bands - 1 : phase_default[s->grid];
    if (s->P < s->cfg.res_bands)
        s->P = s->cfg.res_bands;
}

static void put_shape(int type, int slots, UsacMpsCues *want)
{
    if (!type || !put_flag(rnd(2)))
        return;
    want->shape_on = true;
    if (type < 3) {
        bool f[2] = { rnd(2), rnd(2) };
        put_flag(f[0]);
        put_flag(f[1]);
        want->shape_ch[0] = f[0];
        want->shape_ch[1] = f[1];
        for (int c = 0; c < 2 && type == 2; c++) {
            if (!f[c])
                continue;
            for (int left = slots; left > 0;) {
                int r = (int)rnd(left < 8 ? (uint32_t)left : 8);
                int val = (int)rnd(5);
                char sym[32];
                snprintf(sym, sizeof(sym), "%d,%d", val, r);
                memset(&want->env[c][slots - left], val, (size_t)r + 1);
                put_sym(find_book("envelope_runlength"), sym);
                left -= r + 1;
            }
        }
        return;
    }
    static uint64_t C[65][65];
    if (!C[0][0])
        for (int i = 0; i <= 64; i++)
            for (int j = 0; j <= i; j++)
                C[i][j] = !j || j == i ? 1 : C[i - 1][j - 1] + C[i - 1][j];
    int count = 1 + (int)rnd((uint32_t)slots / 2), bits = 0, p = count;
    uint64_t rank = 0;
    put((uint32_t)count - 1, slots == 64 ? 5 : 4);
    for (int k = slots - 1; k >= 0; k--)
        if (p > k || (p && (int)rnd((uint32_t)k + 1) < p)) {
            if (p <= k)
                rank += C[k][p];
            p--;
            want->transient[k] = 0;
        }
    while (bits < 63 && ((uint64_t)1 << bits) < C[slots][count])
        bits++;
    if (rank >= C[slots][count])
        FT_REQUIRE(false);
    put_long(rank, bits);
    for (int k = 0; k < slots; k++)
        if (!want->transient[k]) {
            want->transient[k] = (int8_t)rnd(8);
            put((uint32_t)want->transient[k], 3);
            count--;
        }
    if (count)
        FT_REQUIRE(false);
}

static void put_frame(Stream *s, bool frame_indep, UsacMpsCues *want)
{
    int sets = 1, slot[8], v[8][28], B = s->cfg.bands;
    bool sent_coarse[8];
    bool expl = false;

    begin();
    memset(want, 0, sizeof(*want));
    memset(want->transient, -1, sizeof(want->transient));
    if (s->cfg.high_rate) {
        expl = put_flag(rnd(2));
        sets = 1 + (int)rnd(8);
        put((uint32_t)sets - 1, 3);
    }
    for (int i = 0; i < sets; i++) {
        double x = (double)s->slots * (i + 1) / sets;
        slot[i] = (int)x + (x > (int)x) - 1;
    }
    if (expl) {
        int need = sets, i = 0;
        for (int k = 0; k < s->slots && need; k++)
            if ((int)rnd((uint32_t)(s->slots - k)) < need) {
                slot[i++] = k;
                need--;
            }
        for (i = 0; i < sets; i++)
            put((uint32_t)slot[i], s->slots == 64 ? 6 : 5);
    }
    want->n_sets = (uint8_t)sets;
    for (int i = 0; i < sets && i < USAC_MPS_SETS; i++)
        want->slot[i] = (uint8_t)slot[i];

    bool indep = frame_indep || put_flag(rnd(4) == 0);
    for (int k = 0; k < 3; k++) {
        int8_t(*dst)[28] = k == K_CLD ? want->cld : k == K_ICC ? want->icc : want->ipd;
        if (k == K_IPD) {
            if (!s->cfg.phase || !put_flag(rnd(4) != 0)) {
                memset(&s->m[k], 0, sizeof(s->m[k]));
                continue;
            }
            want->has_ipd = true;
            want->phase_smooth = put_flag(rnd(2));
        }
        put_kind(k, k == K_IPD ? s->P : B, sets, slot, indep, &s->m[k], v, sent_coarse);
        if (k == K_IPD)
            memcpy(want->coarse_phase, sent_coarse, (size_t)sets);
        for (int i = 0; i < sets; i++)
            for (int b = 0; b < 28; b++)
                dst[i][b] = (int8_t)v[i][grid_map[s->grid][b]];
    }
    for (int i = 0; i < sets && s->cfg.high_rate; i++) {
        int mode = (int)rnd(4), size[28];
        put((uint32_t)mode, 2);
        if (mode != 1)
            s->smooth = mode ? 0xfffffff : 0;
        if (mode >= 2)
            put(s->smooth_time = (uint8_t)rnd(4), 2);
        if (mode == 3) {
            int code = (int)rnd(4), G = group_sizes(B, strides[code], size), band = 0;
            uint32_t coded = 0;
            put((uint32_t)code, 2);
            for (int g = 0; g < G; g++) {
                bool on = rnd(2);
                put(on, 1);
                for (int k = 0; k < size[g]; k++) coded |= (uint32_t)on << band++;
            }
            for (int b = 0; b < 28; b++)
                if (!(coded >> grid_map[s->grid][b] & 1)) s->smooth &= ~(1u << b);
        }
        want->smooth_bands[i] = s->smooth;
        want->smooth_time[i] = s->smooth_time;
    }
    put_shape(s->cfg.temp_shape, s->slots, want);
}

static bool same_cues(const UsacMpsCues *a, const UsacMpsCues *b)
{
    return a->n_sets == b->n_sets && !memcmp(a->slot, b->slot, a->n_sets) &&
           !memcmp(a->cld, b->cld, 28u * a->n_sets) && !memcmp(a->icc, b->icc, 28u * a->n_sets) &&
           !memcmp(a->ipd, b->ipd, 28u * a->n_sets) && a->has_ipd == b->has_ipd &&
           a->phase_smooth == b->phase_smooth && a->shape_on == b->shape_on &&
           a->shape_ch[0] == b->shape_ch[0] && a->shape_ch[1] == b->shape_ch[1] &&
           !memcmp(a->env, b->env, sizeof(a->env)) &&
           !memcmp(a->transient, b->transient, sizeof(a->transient)) &&
           !memcmp(a->coarse_phase, b->coarse_phase, sizeof(a->coarse_phase)) &&
           !memcmp(a->smooth_time, b->smooth_time, sizeof(a->smooth_time)) &&
           !memcmp(a->smooth_bands, b->smooth_bands, sizeof(a->smooth_bands));
}

/* ---- hand-computed cases: 4 bands, high rate, 32 slots, CLD only ---- */
/* Each coded set is one whole-range group: 'p' plain, 'P' plain and paired with
 * the next value, 't' a difference along time. Digits are the other modes. */
static void scripted(UsacMpsState *st, bool indep, const char *sets, const int *vals,
                     const int *want)
{
    static const UsacMpsConfig cfg = { 4, 0, 0, 0, true, false };
    UsacMpsCues got;
    BitReader br;
    int n = (int)strlen(sets);
    bool good;

    begin();
    put(0, 1);
    put((uint32_t)n - 1, 3);
    if (!indep)
        put(0, 1);
    for (int i = 0; i < n; i++)
        put(sets[i] < '3' ? (uint32_t)(sets[i] - '0') : 3, 2);
    for (int i = 0; i < n; i++) {
        if (sets[i] <= '3')
            continue; /* '3' is the second set of a pair */
        put(sets[i] == 'P', 1);
        put(0, 1);
        put(3, 2);
        if (sets[i] == 't') {
            put(2, 3); /* not plain, along time, not pair coded */
            put_single(K_CLD, 1, *vals++);
        } else {
            put(1, 1);
            put((uint32_t)(*vals++ + 15), 5);
            if (sets[i] == 'P')
                put((uint32_t)(*vals++ + 15), 5);
        }
    }
    put(0, 2 * n); /* coherence modes */
    put(0, 2 * n); /* smoothing modes */

    bits_init(&br, out, bytes());
    good = usac_mps_read_cues(&br, &cfg, st, 32, indep, &got) &&
           bits_get_consumed(&br) == written && got.n_sets == n;
    for (int i = 0; good && i < n; i++)
        for (int b = 0; b < 28; b++)
            good = good && got.cld[i][b] == want[i];
    if (!good) {
        fprintf(stderr, "scripted cues %s failed\n", sets);
        ft_failures++;
    }
}
#define V(...) (const int[]){ __VA_ARGS__ }

static void scripted_cases(void)
{
    UsacMpsState st, split;

    memset(&st, 0, sizeof(st));
    /* slots 10, 21, 31: 10 + trunc(11 * -10 / 21) */
    scripted(&st, true, "p20", V(10), V(10, 5, 0));
    scripted(&st, true, "p21", V(10), V(10, 10, 10));
    scripted(&st, false, "t", V(-4), V(6));
    /* slots 7, 15, 23, 31 */
    scripted(&st, true, "p21p", V(8, -8), V(8, 8, 8, -8));
    /* slots 7, 15, 23, 31: the second run starts from the keep set */
    scripted(&st, true, "p12p", V(8, -8), V(8, 8, 0, -8));

    scripted(&st, true, "P03", V(4, 9), V(4, 0, 9));
    split = st;
    scripted(&st, false, "t", V(3), V(3));
    st = split;
    scripted(&st, false, "1", V(0), V(9));
    scripted(&st, false, "1", V(0), V(9));
    scripted(&st, false, "t", V(3), V(3));
    scripted(&st, false, "t", V(3), V(6));
    st = split;
    /* slots 15, 31: 9 + trunc(15 * -15 / 31) */
    scripted(&st, false, "2p", V(-6), V(2, -6));
    st = split;
    scripted(&st, false, "1t", V(3), V(9, 3));
    st = split;
    scripted(&st, false, "2t", V(3), V(7, 3)); /* 9 + trunc(15 * -6 / 31) */
    scripted(&st, true, "P03t", V(4, 9, 3), V(4, 0, 9, 3));
    scripted(&st, false, "t", V(1), V(4));
}

int main(void)
{
    Stream s;
    UsacMpsState st;
    int unused = 0;

    load_books();
    scripted_cases();
    for (long f = 0; f < 60000 && !ft_failures; f++) {
        UsacMpsCues want, got;
        BitReader br;
        bool indep = f % 25 == 0 || rnd(8) == 0;
        if (f % 25 == 0) {
            new_stream(&s);
            memset(&st, 0, sizeof(st));
        }
        put_frame(&s, indep, &want);
        uint32_t end = written;
        for (int i = 0; i < 5; i++) put(rnd(256), 8);
        memset(&got, 0x55, sizeof(got));
        bits_init(&br, out, bytes());
        FT_CHECK(usac_mps_read_cues(&br, &s.cfg, &st, s.slots, indep, &got));
        FT_CHECK_INT(bits_get_consumed(&br), end);
        FT_CHECK(same_cues(&want, &got));
    }
    /* so that the whole of every book has been compared */
    for (int i = 0; i < n_books; i++)
        for (int j = 0; j < books[i].n; j++) unused += !books[i].used[j];
    FT_CHECK(unused < 20);
    return ft_done();
}
