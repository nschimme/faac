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

/* USAC frequency-domain core decoding. */
#include "usac_core.h"
#include "sfb_tables.h"

#ifndef FAAD_DISABLE_USAC

#define MAX_CELLS 120       /* groups times bands: 8 * 15 short, 51 long */
#define MAX_PAIR_CELLS 64   /* groups times band pairs: 8 * 8 short, 26 long */

typedef struct {
    uint8_t window, bottom, top, order;
    bool downward, res4;
} TnsFilter;

/* A long window has up to 3 filters of 15 coefficients, 8 short ones 1 of 7. */
typedef struct {
    int count;
    TnsFilter filter[8];
    int8_t coef[8 * 7];
} Tns;

/* How a channel's lines divide into windows, groups and bands. */
typedef struct {
    const uint16_t *edge;   /* may pass lines at the last band: use band_edge() */
    int lines;              /* per window */
    uint8_t windows, bands, limit, groups;
    uint8_t group[8];       /* of each window */
} Layout;

typedef struct {
    int bands;
    float sign;
    bool complex_pred, use_prev;
    uint8_t used[MAX_CELLS];
    int16_t value[2 * MAX_PAIR_CELLS];  /* real, imaginary, real ... */
} Stereo;

/* Everything about the element being decoded. */
typedef struct {
    BitReader *bs;
    const UsacConfig *cfg;
    UsacCoreState *st;
    UsacCoreScratch *tmp;
    UsacLpdState *const *lpd;
    uint32_t *seed;
    float (*spec)[FRAME_LEN_LONG], (*prev_spec)[FRAME_LEN_LONG];
    UsacWindow win[2];
    int prev_lines;
    bool independent, noise_fill, common_window;
    Layout lay[2];
    const Tns *use_tns[2];  /* NULL for none; both can share one */
    Tns tns[2];
    Stereo stereo;
} Frame;

/* The 768-line band tables are the 1024-line ones cut off at 768 (96) lines. */
static inline int band_edge(const Layout *lay, int band)
{
    int e = lay->edge[band];
    return e < lay->lines ? e : lay->lines;
}

static bool read_limit(BitReader *bs, Layout *lay)
{
    lay->limit = (uint8_t)bits_get(bs, lay->windows > 1 ? 4 : 6);
    return lay->limit <= lay->bands;
}

static bool read_window(const Frame *f, Layout *lay, UsacWindow *win)
{
    BitReader *bs = f->bs;
    int n, w, groups = 0;
    bool is_short;

    win->sequence = (uint8_t)bits_get(bs, 2);
    win->shape = usac_flag(bs);
    is_short = win->sequence == EIGHT_SHORT_SEQUENCE;
    lay->windows = is_short ? 8 : 1;
    lay->lines = f->cfg->core_lines / lay->windows;
    n = f->cfg->rate_index;
    lay->edge = is_short ? sfb_offsets_128[n] : sfb_offsets_1024[n];
    n = is_short ? num_sfbs_128[n] : num_sfbs_1024[n];
    while (lay->edge[n - 1] >= lay->lines)
        n--;
    lay->bands = (uint8_t)n;
    if (!read_limit(bs, lay))
        return false;
    lay->group[0] = 0;
    for (w = 1; is_short && w < 8; w++) {
        groups += !usac_flag(bs);
        lay->group[w] = (uint8_t)groups;
    }
    lay->groups = (uint8_t)(groups + 1);
    return true;
}

static void read_tns(BitReader *bs, const Layout *lay, Tns *tns)
{
    uint32_t is_short = lay->windows > 1;
    int w;
    int8_t *coef = tns->coef;
    TnsFilter *f = tns->filter;

    for (w = 0; w < lay->windows; w++) {
        int n = (int)bits_get(bs, 2 - is_short), top = lay->bands;
        bool res4 = n && usac_flag(bs);

        for (; n; n--) {
            int len = (int)bits_get(bs, 6 - 2 * is_short), i, half;

            f->window = (uint8_t)w;
            f->top = (uint8_t)top;
            top = top > len ? top - len : 0;
            f->bottom = (uint8_t)top;
            f->order = (uint8_t)bits_get(bs, 4 - is_short);
            if (f->order == 0)
                continue;
            f->res4 = res4;
            f->downward = usac_flag(bs);
            half = (res4 ? 8 : 4) >> usac_flag(bs);
            for (i = f->order; i; i--) {
                int v = (int)bits_get(bs, half == 8 ? 4 : half == 4 ? 3 : 2);
                *coef++ = (int8_t)((v ^ half) - half);
            }
            f++;
        }
    }
    tns->count = (int)(f - tns->filter);
}

static void apply_tns_filters(const Frame *f, int ch)
{
    static const uint8_t max_band[2][12] = {
        {31, 31, 34, 40, 42, 51, 47, 47, 43, 43, 43, 40},
        {9, 9, 10, 14, 14, 14, 15, 15, 15, 15, 15, 15}
    };
    const Layout *lay = &f->lay[ch];
    const Tns *tns = f->use_tns[ch];
    const int8_t *coef;
    const TnsFilter *t;
    int limit, i;

    if (!tns)
        return;
    limit = max_band[lay->windows > 1][f->cfg->rate_index];
    if (limit > lay->limit)
        limit = lay->limit;
    coef = tns->coef;
    for (t = tns->filter, i = tns->count; i; i--, t++) {
        int lo = band_edge(lay, t->bottom < limit ? t->bottom : limit);
        int n = band_edge(lay, t->top < limit ? t->top : limit) - lo;

        if (n > 0)
            tns_filter(f->spec[ch] + t->window * lay->lines + lo, n, t->downward, coef,
                       t->order, t->res4);
        coef += t->order;
    }
}

/* 2^(quarters / 4), held to a range that keeps corrupt streams finite. */
static float exp2_quarter(int quarters)
{
    static const float frac[4] = {1.0f, 1.18920712f, 1.41421356f, 1.68179283f};
    union { uint32_t bits; float value; } pow2;
    uint32_t e;

    if (quarters > 200)
        quarters = 200;
    if (quarters < -400)
        quarters = -400;
    e = (uint32_t)(quarters + 4 * 127);
    pow2.bits = e >> 2 << 23;
    return pow2.value * frac[e & 3];
}

/* Scales n lines of one band; returns whether any is not 0. */
static bool dequantize(float *restrict x, const int *restrict q, int n, float gain)
{
    const float *pow_4_3 = pow_4_3_table();
    int any = 0, i;

    for (i = 0; i < n; i++) {
        int v = q[i], a = v < 0 ? -v : v;
        float m = a < POW_4_3_LUT_SIZE ? pow_4_3[a] : powf((float)a, 4.0f / 3.0f);

        any |= v;
        m *= gain;
        x[i] = v < 0 ? -m : m;
    }
    return any != 0;
}

static uint32_t fill_noise(float *restrict x, const int *restrict q, int n, float level,
                           uint32_t seed)
{
    for (; n > 0; n--, x++)
        if (*q++ == 0)
            *x = usac_noise(&seed) ? -level : level;
    return seed;
}

/* Lines of tmp->q to values. noise is the level. */
static void reconstruct(const Frame *f, int ch, const int16_t *sf, int noise, int noise_offset)
{
    /* 2^((level - 14) / 3) */
    static const float noise_gain[8] = {
        0.0f, 0.0496062823f, 0.0625f, 0.0787450656f, 0.0992125657f, 0.125f, 0.157490131f,
        0.198425131f
    };
    const Layout *lay = &f->lay[ch];
    uint8_t coded[MAX_CELLS] = {0};
    const int *q = f->tmp->u.q;
    float *x = f->spec[ch];
    int N = lay->lines, limit = lay->limit, first, w, b;

    for (w = 0; w < lay->windows; w++) {
        int cell = lay->group[w] * limit, at = w * N, end = at + N, next;

        for (b = 0; b < limit; b++, cell++, at = next) {
            next = w * N + band_edge(lay, b + 1);
            coded[cell] |= dequantize(x + at, q + at, next - at, exp2_quarter(sf[cell] - 100));
        }
        memset(x + at, 0, (size_t)(end - at) * sizeof *x);
    }

    /* the generator runs on when the level is 0 */
    if (f->noise_fill && limit)
        for (first = 0; first < lay->windows; first = w)
            for (b = 0, w = first; b < limit; b++) {
                int cell = lay->group[first] * limit + b, lo = band_edge(lay, b);
                float level = exp2_quarter(sf[cell] - 100 + (coded[cell] ? 0 : noise_offset - 16))
                              * noise_gain[noise];

                for (w = first; w < lay->windows && lay->group[w] == lay->group[first]; w++)
                    if (lo >= N * 5 / 32) /* line 160 of 1024, 20 of 128 */
                        f->seed[ch] = fill_noise(x + w * N + lo, q + w * N + lo,
                                                     band_edge(lay, b + 1) - lo, level, f->seed[ch]);
            }
}

/* Code 1 is a start window or, after a short overlap, a stop-start one. */
static void resolve_sequence(Frame *f, int ch)
{
    int prev = f->st->prev[ch].sequence;

    if (f->win[ch].sequence == LONG_START_SEQUENCE
        && prev != ONLY_LONG_SEQUENCE && prev != LONG_STOP_SEQUENCE)
        f->win[ch].sequence = STOP_START_SEQUENCE;
}

static bool read_channel(Frame *f, int ch, bool own_tns)
{
    BitReader *bs = f->bs;
    Layout *lay = &f->lay[ch];
    int16_t sf[MAX_CELLS];
    int value = (int)bits_get(bs, 8), noise = 0, noise_offset = 0, i;
    bool reset;

    if (f->noise_fill) {
        noise = (int)bits_get(bs, 3);
        noise_offset = (int)bits_get(bs, 5);
    }
    if (!f->common_window) {
        if (!read_window(f, lay, &f->win[ch]))
            return false;
        resolve_sequence(f, ch);
    }
    for (i = 0; i < lay->groups * lay->limit; i++) {
        if (i)
            value += decode_sf_delta(bs);
        sf[i] = (int16_t)value;
    }
    if (own_tns) {
        read_tns(bs, lay, &f->tns[ch]);
        f->use_tns[ch] = &f->tns[ch];
    }

    reset = f->independent || usac_flag(bs);
    for (i = 0; i < f->cfg->core_lines; i += lay->lines, reset = false)
        if (usac_ac_decode(bs, &f->st->row[ch], band_edge(lay, lay->limit), lay->lines, reset,
                           f->tmp->u.q + i))
            return false;

    if (usac_flag(bs)) {
        /* without speech before it there is nothing to correct */
        UsacLpdAlias *alias = f->lpd[ch] ? &f->lpd[ch]->alias : (UsacLpdAlias *)f->tmp->est;
        f->win[ch].aliasing_data = true;
        if (usac_lpd_parse_alias(bs, f->cfg->core_lines, lay->windows > 1, alias))
            return false;
    }
#ifdef FAAD_STATS
    {
        int filters = f->use_tns[ch] ? f->use_tns[ch]->count : 0;
        g_faadStats.unit.fd++;
        g_faadStats.unit.brief += lay->windows > 1;
        g_faadStats.unit.tns += filters > 0;
        g_faadStats.unit.noise += noise > 0;
        FILE *df = faad_dump_file();
        if (df) fprintf(df, "UF %u %d %d %d %d %d %d %d\n", g_faadStats.totalFrames, ch, f->win[ch].sequence,
                        lay->groups, lay->limit, noise, noise_offset, filters);
    }
#endif
    reconstruct(f, ch, sf, noise, noise_offset);
    return true;
}

#ifdef FAAD_STATS
static void count_stereo(const Stereo *s, int groups, int mode)
{
    unsigned used = 0, bands = (unsigned)(s->bands * groups);
    for (unsigned i = 0; i < bands; i++) used += s->used[i];
    faadUsacCounts *n = &g_faadStats.unit;
    n->plain += bands - used;
    *(mode != 3 ? &n->ms : s->complex_pred ? &n->complex_pred : &n->real) += used;
    FILE *df = faad_dump_file();
    if (df) fprintf(df, "US %u %d %d %u %u\n", g_faadStats.totalFrames, mode, s->complex_pred, bands, used);
}
#endif

/* Returns whether there is any stereo processing. */
static bool read_stereo(Frame *f)
{
    BitReader *bs = f->bs;
    Stereo *s = &f->stereo;
    int16_t *pred = f->st->pred, *value = s->value;
    int mode = (int)bits_get(bs, 2), bands = s->bands, values = (bands + 1) & ~1;
    int step, groups = f->lay[0].groups, g, b, i;
    uint8_t *used = s->used;
    bool on = mode >= 2, along_time;

    /* bands per flag, 0 for no flags */
    step = mode == 1 ? 1 : mode == 3 && !usac_flag(bs) ? 2 : 0;
    for (g = 0; g < groups; g++)
        for (b = 0; b < bands; b++) {
            if (step && !(b & (step - 1)))
                on = usac_flag(bs);
            *used++ = on;
        }

    s->sign = 1.0f;
    s->complex_pred = s->use_prev = false;
    memset(s->value, 0, sizeof s->value);
    /* the values of short windows say nothing about a long one, nor the reverse */
    if (mode != 3 || (f->st->prev[0].sequence == EIGHT_SHORT_SEQUENCE) != (f->lay[0].windows > 1))
        memset(pred, 0, sizeof f->st->pred);
#ifdef FAAD_STATS
    if (mode != 3) count_stereo(s, groups, mode);
#endif
    if (mode != 3)
        return mode != 0;
    if (usac_flag(bs))
        s->sign = -1.0f;
    s->complex_pred = usac_flag(bs);
    s->use_prev = s->complex_pred && !f->independent && usac_flag(bs);
    along_time = !f->independent && usac_flag(bs);
    /* pred holds the group before, or the last one of the previous frame, and
     * turns into this group from the bottom up */
    for (used = s->used, g = 0; g < groups; g++, used += bands)
        for (i = 0; i < values; i++) {
            int v = 0;
            if (used[i & ~1] && (s->complex_pred || !(i & 1))) {
                v = along_time ? pred[i] : i > 1 ? pred[i - 2] : 0;
                v -= decode_sf_delta(bs);
            }
            /* wraps in corrupt streams only */
            *value++ = pred[i] = (int16_t)v;
        }
    memset(pred + values, 0, sizeof f->st->pred - (size_t)values * sizeof *pred);
#ifdef FAAD_STATS
    count_stereo(s, groups, mode);
#endif
    return true;
}

/* Adds the 7-tap filter t[0..3], parity * t[2..0], centered on each of the N
 * lines of x, to out; that of an even filter is negated on even lines. */
static void add_filtered(float *restrict out, const float *restrict x, int N,
                         const int16_t *t, float parity)
{
    const float unit = 1.0f / 32768.0f;
    float t0 = unit * t[0], t1 = unit * t[1], t2 = unit * t[2], t3 = unit * t[3];
    /* x[i - 3] .. x[i + 3], mirrored about both ends */
    float a = x[2], b = x[1], c = x[0], d = c, e = b, f = a, g, flip = -parity;
    int i;

    for (i = 0; i < N; i++) {
        g = x[i + 3 < N ? i + 3 : 2 * N - 4 - i];
        out[i] += flip * (t0 * (a + parity * g) + t1 * (b + parity * f) + t2 * (c + parity * e)
                          + t3 * d);
        flip *= -parity;
        a = b; b = c; c = d; d = e; e = f; f = g;
    }
}

static void downmix(float *out, const float *l, const float *r, int n, float sign)
{
    for (; n > 0; n--)
        *out++ = 0.5f * (*l++ + sign * *r++);
}

/* Leaves the MDST estimate of the downmix in tmp->est. */
static void estimate_mdst(const Frame *f)
{
    /* sequence class, previous shape, current shape; times 32768 */
    static const int16_t current[4][2][2][4] = {
        {{{0, 0, -16384, 0}, {-1499, -1876, -17718, 0}},
         {{-1499, 1876, -17718, 0}, {-2998, 0, -19052, 0}}},
        {{{-3364, -3401, -18584, 0}, {-3433, -3447, -18608, 0}},
         {{-4863, -1525, -19918, 0}, {-4932, -1572, -19942, 0}}},
        {{{-3364, 3401, -18584, 0}, {-4863, 1525, -19918, 0}},
         {{-3433, 3447, -18608, 0}, {-4932, 1572, -19942, 0}}},
        {{{-6728, 0, -20785, 0}, {-6797, -46, -20808, 0}},
         {{-6797, 46, -20808, 0}, {-6866, 0, -20831, 0}}}
    };
    static const int16_t preceding[2][2][4] = {
        {{0, 3477, 8192, 10430}, {1950, 4054, 6114, 6982}},
        {{1262, 1285, 1299, 1304}, {857, 866, 871, 873}}
    };
    const Layout *lay = &f->lay[0];
    const Stereo *s = &f->stereo;
    const UsacWindow *win = &f->win[0];
    int N = lay->lines, prev_shape = f->st->prev[0].shape, seq = win->sequence, w, b;
    /* classes: long and short, start, stop, stop-start */
    int class = seq == EIGHT_SHORT_SEQUENCE ? 0 : seq > EIGHT_SHORT_SEQUENCE ? seq - 1 : seq;
    const float *left = f->spec[0], *right = f->spec[1];
    float *mix = f->tmp->u.mix, *est = f->tmp->est;

    memset(est, 0, sizeof f->tmp->est);
    if (s->use_prev && f->prev_lines == N) {
        int last = f->cfg->core_lines - N;
        downmix(mix, f->prev_spec[0] + last, f->prev_spec[1] + last, N, s->sign);
        add_filtered(est, mix, N, preceding[class > 1][prev_shape], 1.0f);
    }
    for (w = 0; w < lay->windows; w++) {
        const uint8_t *used = &s->used[lay->group[w] * s->bands];

        downmix(mix, left, right, N, s->sign);
        for (b = 0; b < s->bands; b++)
            if (used[b]) {
                int lo = band_edge(lay, b);
                memcpy(mix + lo, left + lo, (size_t)(band_edge(lay, b + 1) - lo) * sizeof *mix);
            }
        add_filtered(est, mix, N, current[class][prev_shape][win->shape], -1.0f);
        if (w)
            add_filtered(est, mix - N, N, preceding[class > 1][prev_shape], 1.0f);
        left += N;
        right += N;
        mix += N;
        est += N;
    }
}

static void apply_stereo(const Frame *f)
{
    const Layout *lay = &f->lay[0];
    const Stereo *s = &f->stereo;
    float *restrict l = f->spec[0], *restrict r = f->spec[1];
    const float *restrict est = f->tmp->est;
    int N = lay->lines, w, b, i;

    if (s->complex_pred)
        estimate_mdst(f);
    for (w = 0; w < lay->windows; w++, l += N, r += N, est += N) {
        const uint8_t *used = &s->used[lay->group[w] * s->bands];
        const int16_t *value = &s->value[lay->group[w] * ((s->bands + 1) & ~1)];
        int hi;

        for (i = 0, b = 0; b < s->bands; b++) {
            /* both 0 for sum and difference */
            float re = 0.1f * value[b & ~1], im = 0.1f * value[b | 1], sign = s->sign;

            hi = band_edge(lay, b + 1);
            if (!used[b])
                i = hi;
            else if (im != 0.0f)
                for (int k = i; k < hi; k++)
                    r[k] -= im * est[k];
            for (; i < hi; i++) {
                float mid = l[i], side = r[i] - re * mid;
                l[i] = mid + side;
                r[i] = sign * (mid - side);
            }
        }
    }
}

/* What two channels in the frequency domain have in common. */
static bool read_joint(Frame *f, bool own_tns[2], bool *stereo_on, bool *tns_last)
{
    BitReader *bs = f->bs;
    Layout *lay = f->lay;
    bool tns_active = usac_flag(bs);

    f->common_window = usac_flag(bs);
    if (f->common_window) {
        if (!read_window(f, &lay[0], &f->win[0]))
            return false;
        lay[1] = lay[0];
        f->win[1] = f->win[0];
        /* what came before can still differ */
        resolve_sequence(f, 0);
        resolve_sequence(f, 1);
        if (!usac_flag(bs) && !read_limit(bs, &lay[1]))
            return false;
        f->stereo.bands = lay[0].limit > lay[1].limit ? lay[0].limit : lay[1].limit;
        *stereo_on = read_stereo(f);
    }
    if (tns_active) {
        bool common = f->common_window && usac_flag(bs);
        *tns_last = usac_flag(bs);
        if (common) {
            read_tns(bs, &lay[0], &f->tns[0]);
            f->use_tns[0] = f->use_tns[1] = &f->tns[0];
        } else {
            bool both = usac_flag(bs);
            own_tns[1] = both || usac_flag(bs);
            own_tns[0] = both || !own_tns[1];
        }
    }
    return true;
}

#ifdef FAAD_STATS
static void count_speech(const UsacLpdFrame *lpd, int ch)
{
    faadUsacCounts *n = &g_faadStats.unit;
    n->lpd++;
    for (int q = 0; q < 4; q += lpd->span[q] ? lpd->span[q] : 1)
        if (lpd->span[q]) n->tcx[lpd->span[q] >> 1]++;
        else n->acelp++;
    FILE *df = faad_dump_file();
    if (df) fprintf(df, "UL %u %d %d %d %d %d %d\n", g_faadStats.totalFrames, ch, lpd->pulse_mode,
                    lpd->span[0], lpd->span[1], lpd->span[2], lpd->span[3]);
}
#endif

UsacStatus usac_core_element(BitReader *bs, const UsacConfig *cfg, const UsacElement *el,
                             UsacCoreState *st, bool independent, uint32_t *seed,
                             float (*spec)[FRAME_LEN_LONG], float (*prev_spec)[FRAME_LEN_LONG],
                             UsacCoreScratch *tmp, UsacLpdState *const *lpd)
{
    bool has_flags = el->type != USAC_ELEM_LFE, joint, stereo_on = false, tns_last = false;
    bool own_tns[2] = {false, false};
    int channels = el->type == USAC_ELEM_PAIR && el->stereo_mode != 1 ? 2 : 1, ch;
    Frame f;

    f.bs = bs;
    f.cfg = cfg;
    f.st = st;
    f.seed = seed;
    f.tmp = tmp;
    f.lpd = lpd;
    f.spec = spec;
    f.prev_spec = prev_spec;
    f.prev_lines = st->prev_lines;
    f.independent = independent;
    f.noise_fill = el->noise_fill;
    f.common_window = false;
    f.use_tns[0] = f.use_tns[1] = NULL;
    memset(f.win, 0, sizeof f.win);

    /* until this frame is complete */
    st->prev_lines = 0;
    joint = channels == 2;
    for (ch = 0; ch < channels; ch++)
        if (has_flags && usac_flag(bs)) {
            f.win[ch].linear_prediction = true;
            joint = false;
        }
    if (joint && !read_joint(&f, own_tns, &stereo_on, &tns_last))
        return USAC_ERR_DATA;
    if (!f.common_window)
        memset(st->pred, 0, sizeof st->pred);

    for (ch = 0; ch < channels; ch++) {
        if (f.win[ch].linear_prediction) {
            /* counts as short for the window sequence that follows */
            f.win[ch].sequence = EIGHT_SHORT_SEQUENCE;
            if (usac_lpd_parse(bs, cfg->core_lines, independent, &st->row[ch], tmp->u.q,
                               (UsacLpdFrame *)spec[ch]))
                return USAC_ERR_DATA;
#ifdef FAAD_STATS
            count_speech((const UsacLpdFrame *)spec[ch], ch);
#endif
        } else {
            if (!joint)
                own_tns[ch] = has_flags && usac_flag(bs);
            if (!read_channel(&f, ch, own_tns[ch]))
                return USAC_ERR_DATA;
        }
    }
    if (bs->overread)
        return USAC_ERR_DATA;

    if (stereo_on && tns_last)
        apply_stereo(&f);
    for (ch = 0; ch < channels; ch++)
        apply_tns_filters(&f, ch);
    if (stereo_on && !tns_last)
        apply_stereo(&f);

    if (joint && f.lay[0].lines == f.lay[1].lines)
        st->prev_lines = (uint16_t)f.lay[0].lines;
    memcpy(st->prev, f.win, (size_t)channels * sizeof *f.win);
    return USAC_OK;
}
#endif
