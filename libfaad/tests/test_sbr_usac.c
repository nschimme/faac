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

/* USAC enhanced SBR: a bit writer with its own model of the syntax against the
 * parser, band tables, filterbank gain and delay, envelope energies, and the
 * steps of the parametric stereo orders. "fuzz <runs> <seed>" feeds noise. */
#include "sbr.c"
#include "usac_predict.c" /* its tables */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#ifndef FAAD_DISABLE_USAC

static uint32_t seed = 1;
static uint32_t rnd(uint32_t n)
{
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
    return (seed >> 4) % n;
}
static float noise(void) { return ((float)rnd(65536) - 32768.0f) / 4.0f; }

static const char *const mode_name[4] = { "", "2:1", "8:3", "4:1" };
static const int core_len[4] = { 0, 1024, 768, 1024 };

/* One element with everything a caller provides. The buffers that depend on the
 * ratio are separate allocations of the documented size, for sanitizers. */
typedef struct {
    SBRElement el;
    SBRChannel ch[2];
    SBRUsac u;
    SBRPredict predict;
    SBRTransposer *transposer;
    float *pcm[2];
} Rig;

/* The state a caller owes the tools of a configuration, not that of one channel for a pair */
static void rig_tools(Rig *r, SBRUsacConfig *cfg, int nch)
{
    if (cfg->harmonic && !r->transposer) r->transposer = calloc(2, sizeof(*r->transposer));
    r->u.predict = cfg->predict = cfg->predictive && nch == 1 ? &r->predict : NULL;
    r->u.transposer = cfg->transposer = cfg->harmonic ? r->transposer : NULL;
}

static Rig *rig_open(int mode, bool stereo_first)
{
    Rig *r = calloc(1, sizeof(*r));
    assert(r);
    r->el.mode = (uint8_t)mode;
    r->u.el = &r->el;
    r->u.ch = r->ch;
    r->u.work = malloc(sizeof(float[2]) * SBR_USAC_WORK(mode));
    r->u.low_head = malloc(sizeof(float[2]) * SBR_USAC_LOW_HEAD);
    /* tails need no initialization: NaN would show up in the output */
    r->u.tail = malloc(sizeof(float[2]) * 2 * SBR_USAC_TAIL(mode) + 1);
    if (SBR_USAC_TAIL(mode)) memset(r->u.tail, 0xff, sizeof(float[2]) * 2 * SBR_USAC_TAIL(mode));
    r->u.delay = stereo_first ? calloc(2 * SBR_USAC_DELAY(mode), sizeof(float[2])) : NULL;
    for (int c = 0; c < 2; c++) r->pcm[c] = calloc(64 * SBR_USAC_SLOTS(mode), sizeof(float));
    return r;
}

static void rig_close(Rig *r)
{
    free(r->transposer);
    free(r->u.work); free(r->u.low_head); free(r->u.tail); free(r->u.delay);
    free(r->pcm[0]); free(r->pcm[1]); free(r);
}

/* ---- bit writer and syntax model ---- */

static uint8_t out[8192];
static unsigned pos;

static void put(unsigned value, unsigned count)
{
    assert(count == 32 || value < 1u << count);
    for (unsigned i = 0; i < count; i++, pos++) {
        unsigned bit = (value >> (count - 1 - i)) & 1u;
        out[pos >> 3] = (uint8_t)((out[pos >> 3] & ~(0x80u >> (pos & 7))) | bit << (7 - (pos & 7)));
    }
}

static void put_huff(int id, int value)
{
    const SBRHuffBook *b = &sbr_books[id];
    unsigned first_code = 0;
    for (int len = 1; len <= HB_MAX_LEN; len++) {
        for (int i = b->first[len]; i < b->first[len + 1]; i++)
            if (b->order[i] - b->offset == value) { put(first_code + (unsigned)(i - b->first[len]), (unsigned)len); return; }
        first_code = (first_code + b->first[len + 1] - b->first[len]) << 1;
    }
    assert(!"value not in book");
}

typedef struct {
    int cls, L_E, pointer, t[6], res[5], dir_env[5], dir_noise[2], n_noise, invf[5];
    int E[5][64], Q[2][5], tes[5], sines, sine[64], fine;
    int E_last[64], res_last, Q_last[5];
    int harmonic, pitch, id[16], brief, id_last, sine_start, end_last;
} ModelChannel;

static int ceil_log2(int n) { int b = 0; while (1 << b < n) b++; return b; }

static void write_grid(ModelChannel *m, int cls)
{
    m->cls = cls;
    put((unsigned)cls, 2);
    if (cls == 0) {
        int e = (int)rnd(3), res = (int)rnd(2);
        m->L_E = 1 << e;
        put((unsigned)e, 2);
        put((unsigned)res, 1);
        for (int i = 0; i <= m->L_E; i++) m->t[i] = 16 * i / m->L_E;
        for (int i = 0; i < m->L_E; i++) m->res[i] = res;
        m->pointer = 0;
        m->n_noise = m->L_E > 1 ? 2 : 1;
        return;
    }
    for (;;) {
        int start = cls == 1 ? 0 : (int)rnd(4), end = cls == 2 ? 16 : 16 + (int)rnd(4);
        int left = cls == 1 ? 0 : (int)rnd(4), right = cls == 2 ? 0 : (int)rnd(4);
        int rl[3], rr[3];
        if (left + right + 1 > 5) continue;
        m->L_E = left + right + 1;
        m->t[0] = start;
        m->t[m->L_E] = end;
        for (int i = 0; i < left; i++) m->t[i + 1] = m->t[i] + 2 * (rl[i] = (int)rnd(4)) + 2;
        for (int i = 0; i < right; i++) m->t[m->L_E - 1 - i] = m->t[m->L_E - i] - 2 * (rr[i] = (int)rnd(4)) - 2;
        bool rising = true;
        for (int i = 0; i < m->L_E; i++) rising &= m->t[i + 1] > m->t[i];
        if (!rising) continue;
        if (cls != 1) put((unsigned)start, 2);
        if (cls != 2) put((unsigned)end - 16, 2);
        if (cls != 1) put((unsigned)left, 2);
        if (cls != 2) put((unsigned)right, 2);
        for (int i = 0; i < left; i++) put((unsigned)rl[i], 2);
        for (int i = 0; i < right; i++) put((unsigned)rr[i], 2);
        break;
    }
    m->pointer = (int)rnd((uint32_t)m->L_E + 1);
    put((unsigned)m->pointer, (unsigned)ceil_log2(m->L_E + 1));
    for (int i = 0; i < m->L_E; i++) {
        int e = cls == 1 ? m->L_E - 1 - i : i; /* FIXVAR sends the last envelope first */
        put((unsigned)(m->res[e] = (int)rnd(2)), 1);
    }
    m->n_noise = m->L_E > 1 ? 2 : 1;
}

/* A step from ref that keeps the value coded so far inside [0, top] */
static int pick_delta(int id, int ref, int scale, int top)
{
    const SBRHuffBook *b = &sbr_books[id];
    int n = b->first[HB_MAX_LEN + 1];
    for (;;) {
        int d = (int)rnd((uint32_t)n) - b->offset;
        if (rnd(4)) d /= 8;
        if (ref + scale * d >= 0 && ref + scale * d <= top) return d;
    }
}

static void write_envelopes(ModelChannel *m, const SBRElement *el, bool balance, bool inter_tes)
{
    int scale = balance ? 2 : 1, top = balance ? 48 : m->fine ? 100 : 50;
    int f = m->fine ? (balance ? HB_F_ENV_BAL_15 : HB_F_ENV_15) : (balance ? HB_F_ENV_BAL_30 : HB_F_ENV_30);
    int t = m->fine ? (balance ? HB_T_ENV_BAL_15 : HB_T_ENV_15) : (balance ? HB_T_ENV_BAL_30 : HB_T_ENV_30);
    if (balance && !m->fine) top = 24;
    for (int l = 0; l < m->L_E; l++) {
        const uint8_t *tab = m->res[l] ? el->f_high : el->f_low;
        int nb = m->res[l] ? el->n_high : el->n_low;
        const int *prev = l ? m->E[l - 1] : m->E_last;
        int prev_res = l ? m->res[l - 1] : m->res_last;
        const uint8_t *prev_tab = prev_res ? el->f_high : el->f_low;
        for (int k = 0; k < nb; k++) {
            int ref, d;
            if (m->dir_env[l]) {
                /* the band of the previous envelope that holds this lower border */
                int p = 0;
                while (prev_tab[p + 1] <= tab[k]) p++;
                ref = prev[p];
            } else if (k == 0) {
                int v = (int)rnd((uint32_t)top / (uint32_t)scale + 1);
                put((unsigned)v, (unsigned)((m->fine ? 7 : 6) - (balance ? 1 : 0)));
                m->E[l][0] = scale * v;
                continue;
            } else ref = m->E[l][k - 1];
            d = pick_delta(m->dir_env[l] ? t : f, ref, scale, ref > top ? ref : top);
            put_huff(m->dir_env[l] ? t : f, d);
            m->E[l][k] = ref + scale * d;
        }
        m->tes[l] = 0;
        if (inter_tes) {
            int on = (int)rnd(2);
            put((unsigned)on, 1);
            if (on) put((unsigned)(m->tes[l] = (int)rnd(4)), 2);
        }
    }
}

static void write_noise(ModelChannel *m, const SBRElement *el, bool balance)
{
    int scale = balance ? 2 : 1, top = balance ? 24 : 30;
    int f = balance ? HB_F_ENV_BAL_30 : HB_F_ENV_30, t = balance ? HB_T_NOISE_BAL_30 : HB_T_NOISE_30;
    for (int l = 0; l < m->n_noise; l++)
        for (int k = 0; k < el->n_q; k++) {
            int ref = m->dir_noise[l] ? (l ? m->Q[l - 1][k] : m->Q_last[k]) : k ? m->Q[l][k - 1] : 0;
            if (!m->dir_noise[l] && k == 0) {
                int v = (int)rnd((uint32_t)top / (uint32_t)scale + 1);
                put((unsigned)v, 5);
                m->Q[l][0] = scale * v;
                continue;
            }
            int d = pick_delta(m->dir_noise[l] ? t : f, ref, scale, top);
            put_huff(m->dir_noise[l] ? t : f, d);
            m->Q[l][k] = ref + scale * d;
        }
}

static void put_transposer(ModelChannel *m)
{
    m->harmonic = (int)rnd(2);
    m->pitch = 0;
    put(!m->harmonic, 1);
    if (!m->harmonic) return;
    put(rnd(2), 1);
    int pitch = (int)rnd(2);
    put((unsigned)pitch, 1);
    if (pitch) put((unsigned)(m->pitch = (int)rnd(128)), 7);
}

static void write_predictive_grid(ModelChannel *m)
{
    int position = (int)rnd(16), more = rnd(2) ? (int)rnd(3) + 1 : 0;
    m->cls = 1;
    m->pointer = 0;
    m->L_E = m->n_noise = position ? 2 : 1;
    m->res[0] = m->res[1] = 0;
    m->t[0] = m->end_last > 16 ? m->end_last - 16 : 0;
    m->t[1] = position;
    m->t[m->L_E] = 16 + more;
    put((unsigned)position, 4);
    put(more > 0, 1);
    if (more) put((unsigned)more - 1, 2);
}

static void write_ids(ModelChannel *m, bool indep)
{
    int changes = (int)rnd(8), at = 0, id = m->id_last;
    put((unsigned)changes, 3);
    put((unsigned)(m->brief = (int)rnd(2)), 1);
    if (changes > 3) {
        for (int s = 0; s < 16; s++) {
            if (s % (1 << (7 - changes)) == 0) {
                bool sent = (indep && s == 0) || rnd(2);
                if (!(indep && s == 0)) put(sent, 1);
                if (sent) put((unsigned)(id = (int)rnd(128)), 7);
            }
            m->id[s] = id;
        }
        return;
    }
    bool keep = !indep && rnd(2);
    if (!indep) put(keep, 1);
    if (!keep) put((unsigned)(id = (int)rnd(128)), 7);
    for (int left = changes; left--; ) {
        int bits = at < 7 ? 4 : at < 11 ? 3 : at < 13 ? 2 : 1, room = 15 - left - at;
        int len = 1 + (int)rnd((uint32_t)(room < 1 << bits ? room : 1 << bits));
        put((unsigned)len - 1, (unsigned)bits);
        for (int s = at; s < at + len; s++) m->id[s] = id;
        at += len;
        put((unsigned)(id = (int)rnd(128)), 7);
    }
    for (; at < 16; at++) m->id[at] = id;
}

typedef struct {
    int harmonic[2], predictive[3], n_classes[4], coupled, tes[4], info_only, defaults, extras[4], absent, time_dir, resets;
} Coverage;
static Coverage seen;

/* Header fields the model expects in the element */
typedef struct {
    int amp_res, xover, flat, predictive, start, stop, scale, alter, noise, lb, lg, inter, smooth;
} ModelHeader;

static void header_to_element(const ModelHeader *h, SBRElement *el)
{
    el->amp_res = h->amp_res; el->xover_band = (uint8_t)h->xover; el->preflatten = h->flat;
    el->start_freq = (uint8_t)h->start; el->stop_freq = (uint8_t)h->stop;
    el->freq_scale = (uint8_t)h->scale; el->alter_scale = (uint8_t)h->alter; el->noise_bands = (uint8_t)h->noise;
    el->limiter_bands = (uint8_t)h->lb; el->limiter_gains = (uint8_t)h->lg;
    el->interpol_freq = (uint8_t)h->inter; el->smoothing_mode = (uint8_t)h->smooth;
}

static bool header_valid(const ModelHeader *h, int mode, uint32_t rate, SBRElement *el)
{
    memset(el, 0, sizeof(*el));
    el->mode = (uint8_t)mode;
    header_to_element(h, el);
    return sbr_build_tables(el, rate);
}

static SBRUsacConfig make_config(int mode, uint32_t rate)
{
    SBRUsacConfig cfg = { .mode = (uint8_t)mode, .sample_rate = rate };
    SBRElement el;
    ModelHeader h = { 0 };
    do { /* fields that need no state here */
        h.start = (int)rnd(16); h.stop = (int)rnd(16); h.scale = (int)rnd(4); h.alter = (int)rnd(2);
        h.noise = (int)rnd(4); h.lb = (int)rnd(4); h.lg = (int)rnd(4); h.inter = (int)rnd(2); h.smooth = (int)rnd(2);
    } while (!header_valid(&h, mode, rate, &el));
    cfg.harmonic = rnd(2); cfg.inter_tes = rnd(2); cfg.predictive = rnd(2);
    cfg.start_freq = (uint8_t)h.start; cfg.stop_freq = (uint8_t)h.stop; cfg.freq_scale = (uint8_t)h.scale;
    cfg.alter_scale = (uint8_t)h.alter; cfg.noise_bands = (uint8_t)h.noise; cfg.limiter_bands = (uint8_t)h.lb;
    cfg.limiter_gains = (uint8_t)h.lg; cfg.interpol_freq = (uint8_t)h.inter; cfg.smoothing_mode = (uint8_t)h.smooth;
    return cfg;
}

static void check_syntax(int mode, uint32_t rate, int nch)
{
    Rig *r = rig_open(mode, false);
    SBRUsacConfig cfg = make_config(mode, rate);
    ModelHeader h = { 0 };
    ModelChannel m[2];
    SBRElement want = { 0 };
    memset(m, 0, sizeof(m));
    unsigned lead = rnd(8);
    rig_tools(r, &cfg, nch);
    for (int frame = 0; frame < 12; frame++) {
        bool indep = frame == 0 || !rnd(5);
        ModelHeader next;
        bool info, header, defaults;
        int extras;
        SBRElement tables;
        do {
            next = h;
            info = indep || rnd(2);
            header = indep || (info && rnd(2));
            defaults = header && rnd(2);
            extras = (int)rnd(4);
            if (info) { next.amp_res = (int)rnd(2); next.xover = rnd(2) ? h.xover : (int)rnd(16); next.flat = (int)rnd(2);
                next.predictive = cfg.predictive ? (int)rnd(3) : 0; }
            if (defaults) {
                next.start = cfg.start_freq; next.stop = cfg.stop_freq; next.scale = cfg.freq_scale;
                next.alter = cfg.alter_scale; next.noise = cfg.noise_bands; next.lb = cfg.limiter_bands;
                next.lg = cfg.limiter_gains; next.inter = cfg.interpol_freq; next.smooth = cfg.smoothing_mode;
            } else if (header) {
                if (rnd(2)) { next.start = (int)rnd(16); next.stop = (int)rnd(16); }
                next.scale = extras & 1 ? (int)rnd(4) : 2; next.alter = extras & 1 ? (int)rnd(2) : 1;
                next.noise = extras & 1 ? (int)rnd(4) : 2;
                next.lb = extras & 2 ? (int)rnd(4) : 2; next.lg = extras & 2 ? (int)rnd(4) : 2;
                next.inter = extras & 2 ? (int)rnd(2) : 1; next.smooth = extras & 2 ? (int)rnd(2) : 1;
            }
        } while (!header_valid(&next, mode, rate, &tables));
        bool reset = frame == 0 || next.start != h.start || next.stop != h.stop || next.xover != h.xover
                     || next.scale != h.scale || next.alter != h.alter || next.noise != h.noise;
        h = next;
        want = tables;
        seen.info_only += info && !header; seen.defaults += defaults; seen.absent += !info;
        if (header && !defaults) seen.extras[extras]++;
        seen.resets += reset;
        if (frame == 0) { /* time deltas go on across new tables */
            for (int c = 0; c < 2; c++) {
                memset(m[c].E_last, 0, sizeof(m[c].E_last));
                memset(m[c].Q_last, 0, sizeof(m[c].Q_last));
                m[c].res_last = 1;
            }
        }

        memset(out, 0xff, sizeof(out));
        pos = lead;
        if (!indep) { put(info, 1); if (info) put(header, 1); }
        if (info) {
            put((unsigned)h.amp_res, 1); put((unsigned)h.xover, 4); put((unsigned)h.flat, 1);
            if (cfg.predictive) put((unsigned)h.predictive, 2);
        }
        if (header) {
            put(defaults, 1);
            if (!defaults) {
                put((unsigned)h.start, 4); put((unsigned)h.stop, 4);
                put(extras & 1, 1); put((unsigned)extras >> 1, 1);
                if (extras & 1) { put((unsigned)h.scale, 2); put((unsigned)h.alter, 1); put((unsigned)h.noise, 2); }
                if (extras & 2) { put((unsigned)h.lb, 2); put((unsigned)h.lg, 2); put((unsigned)h.inter, 1); put((unsigned)h.smooth, 1); }
            }
        }

        bool coupled = nch == 2 && rnd(2);
        int own = coupled ? 1 : nch;
        if (nch == 2) put(coupled, 1);
        seen.coupled += coupled;
        bool predictive = nch == 1 && h.predictive;
        seen.predictive[predictive ? h.predictive : 0]++;
        for (int c = 0; cfg.harmonic && c < own; c++) {
            put_transposer(&m[c]);
            seen.harmonic[m[c].harmonic]++;
        }
        if (predictive) write_predictive_grid(&m[0]);
        for (int c = 0; !predictive && c < own; c++) {
            int cls = (int)rnd(4);
            seen.n_classes[cls]++;
            write_grid(&m[c], cls);
        }
        if (coupled) {
            ModelChannel a = m[0];
            memcpy(a.E_last, m[1].E_last, sizeof(a.E_last));
            memcpy(a.Q_last, m[1].Q_last, sizeof(a.Q_last));
            a.res_last = m[1].res_last;
            m[1] = a;
        }
        for (int c = 0; c < nch; c++) {
            m[c].fine = !h.amp_res || (m[c].cls == 0 && m[c].L_E == 1);
            for (int l = 0; l < m[c].L_E && predictive; l++) m[c].dir_env[l] = m[c].tes[l] = 0;
            /* The writer keeps values in the range of the current resolution, so
             * stay with frequency deltas after a change of scale or coupling. */
            for (int l = 0; l < m[c].L_E && !predictive; l++) {
                m[c].dir_env[l] = (indep && l == 0) ? 0 : l ? (int)rnd(2) : 0;
                if (l == 0 && !indep && c == 0 && rnd(2)) {
                    int worst = 0;
                    for (int k = 0; k < 64; k++) if (m[c].E_last[k] > worst) worst = m[c].E_last[k];
                    m[c].dir_env[0] = worst <= (m[c].fine ? 100 : 50);
                }
                seen.time_dir += l == 0 && m[c].dir_env[0];
                if (!(indep && l == 0)) put((unsigned)m[c].dir_env[l], 1);
            }
            for (int l = 0; l < m[c].n_noise; l++) {
                m[c].dir_noise[l] = (indep && l == 0) ? 0 : l || c == 0 ? (int)rnd(2) : 0;
                if (!(indep && l == 0)) put((unsigned)m[c].dir_noise[l], 1);
            }
        }
        for (int c = 0; c < own; c++)
            for (int k = 0; k < want.n_q; k++) put((unsigned)(m[c].invf[k] = (int)rnd(4)), 2);
        if (predictive) {
            write_ids(&m[0], indep);
            memset(m[0].E, 0, sizeof(m[0].E)); /* later deltas start from nothing */
            write_noise(&m[0], &want, false);
        } else if (coupled) {
            memcpy(m[1].invf, m[0].invf, sizeof(m[0].invf));
            write_envelopes(&m[0], &want, false, cfg.inter_tes);
            write_noise(&m[0], &want, false);
            write_envelopes(&m[1], &want, true, cfg.inter_tes);
            write_noise(&m[1], &want, true);
        } else {
            for (int c = 0; c < nch; c++) write_envelopes(&m[c], &want, false, cfg.inter_tes);
            for (int c = 0; c < nch; c++) write_noise(&m[c], &want, false);
        }
        for (int c = 0; c < nch; c++) {
            put((unsigned)(m[c].sines = (int)rnd(2)), 1);
            for (int k = 0; k < want.n_high; k++) {
                m[c].sine[k] = m[c].sines ? (int)rnd(2) : 0;
                if (m[c].sines) put((unsigned)m[c].sine[k], 1);
            }
            m[c].sine_start = 31;
            if (m[c].sines && predictive) {
                int position = (int)rnd(2);
                put((unsigned)position, 1);
                if (position) put((unsigned)(m[c].sine_start = (int)rnd(32)), 5);
            }
        }

        BitReader bs;
        bits_init(&bs, out, (pos + 7) / 8);
        bits_skip(&bs, lead);
        /* what a frame passes to the next one, across new tables too */
        for (int c = 0; c < nch; c++) { r->ch[c].l_A_prev = 2; r->ch[c].L_E_prev = 2; r->ch[c].index_sine = 3; }
        assert(sbr_usac_parse(&r->el, r->ch, &bs, &cfg, nch, indep) == FAAD_OK);
        assert(bits_get_consumed(&bs) == pos && !bs.overread);
        for (int c = 0; c < nch; c++)
            assert(r->ch[c].l_A_prev == 2 && r->ch[c].L_E_prev == 2 && r->ch[c].index_sine == 3);

        assert(r->el.coupling == coupled && r->el.nch == nch && r->el.amp_res == h.amp_res && r->el.preflatten == h.flat);
        assert(r->el.limiter_bands == h.lb && r->el.limiter_gains == h.lg);
        assert(r->el.interpol_freq == h.inter && r->el.smoothing_mode == h.smooth);
        assert(r->el.start_freq == h.start && r->el.stop_freq == h.stop && r->el.xover_band == h.xover);
        assert(r->el.freq_scale == h.scale && r->el.alter_scale == h.alter && r->el.noise_bands == h.noise);
        assert(r->el.kx == want.kx && r->el.M == want.M && r->el.n_q == want.n_q && (r->el.stretched || r->el.n_lim == want.n_lim));
        assert(!memcmp(r->el.f_high, want.f_high, want.n_high + 1u) && !memcmp(r->el.f_low, want.f_low, want.n_low + 1u));
        for (int c = 0; c < nch; c++) {
            const SBRChannel *ch = &r->ch[c];
            assert(ch->have_frame && ch->primed == (!reset && frame > 0));
            assert(ch->harmonic == m[c].harmonic && ch->pitch == m[c].pitch);
            assert(ch->frame_class == m[c].cls && ch->L_E == m[c].L_E && ch->L_Q == m[c].n_noise);
            assert(ch->bs_pointer == m[c].pointer && ch->amp_res == !m[c].fine);
            for (int l = 0; l <= m[c].L_E; l++) assert(ch->t_E[l] == m[c].t[l]);
            assert(ch->t_Q[0] == m[c].t[0] && ch->t_Q[m[c].n_noise] == m[c].t[m[c].L_E]);
            for (int l = 0; l < m[c].L_E; l++) {
                assert(ch->freq_res[l] == m[c].res[l] && (predictive || ch->df_env[l] == m[c].dir_env[l]) && (ch->tes_modes >> 2 * l & 3) == m[c].tes[l]);
                seen.tes[m[c].tes[l]]++;
                for (int k = 0; k < (m[c].res[l] ? want.n_high : want.n_low); k++) assert(ch->E[l][k] == m[c].E[l][k]);
            }
            for (int l = 0; l < m[c].n_noise; l++) {
                assert(ch->df_noise[l] == m[c].dir_noise[l]);
                for (int k = 0; k < want.n_q; k++) assert(ch->Q[l][k] == m[c].Q[l][k]);
            }
            for (int k = 0; k < want.n_q; k++) assert(ch->invf_mode[k] == m[c].invf[k]);
            assert(ch->add_harmonic_flag == m[c].sines);
            for (int k = 0; k < want.n_high; k++) assert(ch->add_harmonic[k] == m[c].sine[k]);

            int last = m[c].L_E - 1;
            m[c].end_last = m[c].t[m[c].L_E];
            if (predictive) {
                for (int s = 0; s < 16; s++) assert(r->predict.id[s] == m[c].id[s]);
                assert(r->predict.brief == m[c].brief && r->predict.sine_start == m[c].sine_start);
                m[c].id_last = m[c].id[15];
            }
            memcpy(m[c].E_last, m[c].E[last], sizeof(m[c].E_last));
            m[c].res_last = m[c].res[last];
            memcpy(m[c].Q_last, m[c].Q[m[c].n_noise - 1], sizeof(m[c].Q_last));
        }

        /* every shorter payload is refused and leaves no trace in the parser */
        if (frame == 5) {
            Rig *before = malloc(sizeof(*before));
            assert(before);
            *before = *r;
            bits_init(&bs, out, (pos - 1) / 8);
            bits_skip(&bs, lead);
            assert(sbr_usac_parse(&r->el, r->ch, &bs, &cfg, nch, indep) == FAAD_ERR_DECODE_FAILED);
            assert(!memcmp(&r->el, &before->el, sizeof(r->el)) && !r->ch[0].have_frame);
            memcpy(r->ch, before->ch, sizeof(r->ch));
            free(before);
        }

        /* applying the frame commits what the next one's deltas refer to */
        for (int c = 0; c < nch; c++) for (int i = 0; i < core_len[mode]; i++) r->pcm[c][i] = noise();
        memset(r->u.work, 0xff, sizeof(float[2]) * SBR_USAC_WORK(mode));
        memset(r->u.low_head, 0xff, sizeof(float[2]) * SBR_USAC_LOW_HEAD);
        sbr_usac_apply(&r->u, nch, r->pcm, false);
        for (int c = 0; c < nch; c++) for (int i = 0; i < 64 * SBR_USAC_SLOTS(mode); i++) assert(isfinite(r->pcm[c][i]));
    }
    rig_close(r);
}

static void check_header_edges(void)
{
    Rig *r = rig_open(SBR_USAC_2_1, false);
    SBRUsacConfig cfg = make_config(SBR_USAC_2_1, 48000);
    cfg.predictive = true;
    cfg.predict = NULL;
    BitReader bs;
    /* before a header: nothing parsed, nothing to apply */
    memset(out, 0, sizeof(out));
    bits_init(&bs, out, 16);
    assert(sbr_usac_parse(&r->el, r->ch, &bs, &cfg, 1, false) == FAAD_OK);
    assert(!r->el.header_present && !r->ch[0].have_frame);
    /* without the state for it, predictive mode is refused as such, whatever follows */
    pos = 0;
    put(0, 1); put(0, 4); put(0, 1); put(2, 2);
    bits_init(&bs, out, 16);
    assert(sbr_usac_parse(&r->el, r->ch, &bs, &cfg, 1, true) == FAAD_ERR_UNSUPPORTED);
    assert(!r->el.header_present);
    rig_close(r);
}

/* ---- tables ---- */

static void check_tables(void)
{
    static const uint32_t rates[] = { 32000, 38400, 44100, 48000, 51200, 64000, 88200, 96000 };
    for (int mode = SBR_USAC_2_1; mode <= SBR_USAC_4_1; mode++) {
        unsigned valid = 0, all = 0;
        for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
            unsigned here = 0;
            double fs = rates[i], fb = mode == SBR_USAC_4_1 ? fs / 2 : fs, half = mode == SBR_USAC_4_1 ? 32 : 64;
            int f = fb < 32000 ? 3000 : fb < 64000 ? 4000 : 5000;
            int start_min = (int)floor(f * 2 * half / fb + 0.5);
            for (int code = 0; code < 1 << 11; code++)
            for (int xover = 0; xover < 16; xover++) {
                ModelHeader h = { .start = code & 15, .stop = code >> 4 & 15, .scale = code >> 8 & 3, .alter = code >> 10,
                                  .noise = 2, .lb = 2, .xover = xover };
                SBRElement el;
                all++;
                if (!header_valid(&h, mode, rates[i], &el)) continue;
                valid++; here++;
                if (fb >= 35777 && fb < 42000) {
                    static const int offs[16] = { -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 13, 15, 17, 19 };
                    assert(el.k0 == start_min + offs[h.start]);
                }
                assert(el.f_master[0] == el.k0 && el.f_master[el.n_master] == el.k2 && el.k2 <= 64);
                int widest = 0;
                for (int b = 0; b < el.n_master; b++) {
                    int w = el.f_master[b + 1] - el.f_master[b];
                    assert(w > 0);
                    if (b < el.n_master - 1 && w > widest) widest = w;
                }
                int limit = mode == SBR_USAC_4_1 ? 56 : fs >= 48000 ? 32 : fs == 44100 ? 35 : 48;
                assert(el.k2 - el.k0 <= limit);
                if (mode == SBR_USAC_4_1) assert(el.kx <= 16 && widest <= el.k0 - 2);
                assert(el.kx <= 32 && el.kx + el.M <= 64 && el.num_patches >= 1 && el.num_patches <= SBR_MAX_PATCHES);
                int top = el.kx;
                for (int p = 0; p < el.num_patches; p++) {
                    assert(el.patch_start[p] >= 1 && el.patch_start[p] + el.patch_num[p] <= el.k0);
                    top += el.patch_num[p];
                }
                assert(top <= el.kx + el.M);
                assert(el.n_q >= 1 && el.n_q <= SBR_MAX_NQ && el.n_lim >= 1 && el.n_lim <= SBR_MAX_LIM);
            }
            assert(here > 0);
        }
        printf("tables %s: %u of %u combinations valid\n", mode_name[mode], valid, all);
    }
}

/* ---- signals ---- */

/* Drive one channel without SBR data and compare the output with the ideal
 * upsampled sinusoid. Returns the gain in dB; the delay in output samples
 * comes from the phase, relative to 'delay'. */
static double sine_gain(int mode, double f, double delay, double *delay_error, double *other_db)
{
    Rig *r = rig_open(mode, false);
    int na = SBR_USAC_BANDS(mode), slots = SBR_USAC_SLOTS(mode), len = 64 * slots;
    double w_core = M_PI * f, w = w_core * na / 64.0, re = 0, im = 0, power = 0;
    int count = 0;
    for (int frame = 0; frame < 4; frame++) {
        for (int i = 0; i < core_len[mode]; i++)
            r->pcm[0][i] = (float)(8192.0 * cos(w_core * (frame * core_len[mode] + i)));
        sbr_usac_apply(&r->u, 1, r->pcm, false);
        for (int i = 0; frame >= 2 && i < len; i++) {
            double win = 1.0 - cos(2 * M_PI * (((frame - 2) * len + i) + 0.5) / (2.0 * len)), t = w * (frame * len + i - delay);
            re += win * r->pcm[0][i] * cos(t); im -= win * r->pcm[0][i] * sin(t);
            power += win * r->pcm[0][i] * r->pcm[0][i];
            count++;
        }
    }
    rig_close(r);
    re *= 2.0 / count; im *= 2.0 / count;
    double amp2 = re * re + im * im;
    *delay_error = -atan2(im, re) / w;
    *other_db = 10 * log10((fabs(power / count - amp2 / 2) + 1e-9) / (amp2 / 2));
    return 10 * log10(amp2 / (8192.0 * 8192.0));
}

/* The start of every patch and both ends of the high band bound limiter bands. Where a
 * dropped patch would have begun is no border, however narrow the bands around it. */
static void check_limiter(void)
{
    static const uint32_t rates[] = { 32000, 44100, 48000, 96000 };
    static const double per_octave[4] = { 0, 1.2, 2.0, 3.0 };
    for (int mode = SBR_HE_AAC; mode <= SBR_USAC_4_1; mode++) {
        unsigned dropped = 0, narrow = 0;
        for (int r = 0; r < 4; r++)
        for (int code = 0; code < 1 << 11; code++)
        for (int xover = 0; xover < 16; xover++)
        for (int lb = 1; lb < 4; lb++) {
            ModelHeader h = { .start = code & 15, .stop = code >> 4 & 15, .scale = code >> 8 & 3, .alter = code >> 10,
                              .noise = 2, .lb = lb, .xover = xover };
            SBRElement el;
            bool lim[65] = { false }, low[65] = { false };
            if (!header_valid(&h, mode, rates[r], &el)) break;
            int at = el.kx, top = el.kx + el.M;
            for (int i = 0; i <= el.n_lim; i++) lim[el.f_lim[i]] = true;
            for (int i = 0; i <= el.n_low; i++) low[el.f_low[i]] = true;
            assert(el.f_lim[0] == el.kx && el.f_lim[el.n_lim] == top);
            for (int p = 0; p < el.num_patches; p++) {
                assert(lim[at]);
                at += el.patch_num[p];
            }
            if (at == top) continue;
            dropped++;
            narrow += log2((double)top / el.f_low[el.n_low - 1]) * per_octave[lb] < 0.49;
            assert(!lim[at] || low[at]);
        }
        printf("limiter %s: %u tables without their last patch, %u of them with a narrow top\n",
               mode ? mode_name[mode] : "HE-AAC", dropped, narrow);
        assert(dropped && narrow);
    }
}

static void check_filterbank(void)
{
    for (int mode = SBR_USAC_2_1; mode <= SBR_USAC_4_1; mode++) {
        int overlap = 64 * 3 * (mode == SBR_USAC_4_1 ? 4 : 2);
        /* The newest core sample of a slot meets tap 0 at every ratio, and lies one
         * core sample period before the end of the slot. */
        double within_slot = 64.0 / SBR_USAC_BANDS(mode) - 2.0;
        double low = 1e9, high = -1e9, spurs = -1e9, late0 = 1e9, late1 = -1e9, level0 = 1e9, level1 = -1e9;
        /* the bank alone delays by 578 samples, twice FAAD_SBR_CORE_DELAY less the
         * six slots of SBR overlap */
        for (double f = 0.02; f < 0.97; f += 0.0137) {
            double err, other, g = sine_gain(mode, f, 578.0 + overlap, &err, &other);
            if (g < low) low = g;
            if (g > high) high = g;
            if (err < late0) late0 = err;
            if (err > late1) late1 = err;
            if (other > spurs) spurs = other;
        }
        /* subband magnitude of the same sinusoid at the centers of 64-band bands */
        for (int band = 1; band < SBR_USAC_BANDS(mode) - 1; band++) {
            Rig *r = rig_open(mode, true);
            float X[32][2], ahead[3][2];
            int na = SBR_USAC_BANDS(mode);
            for (int i = 0; i < core_len[mode]; i++) r->pcm[0][i] = (float)cos(M_PI * (band + 0.5) / na * i);
            for (int n = 0; n < 32; n++) sbr_usac_analyze(&r->u, 0, r->pcm[0], n, X, ahead);
            double level = 20 * log10(hypot(X[band][0], X[band][1]));
            if (level < level0) level0 = level;
            if (level > level1) level1 = level;
            rig_close(r);
        }
        printf("bank %s: gain %+.4f..%+.4f dB, rest below %.1f dB, delay 578%+.3f..%+.3f samples + %d slots, band level %.3f..%.3f dB\n",
               mode_name[mode], low, high, spurs, late0, late1, overlap / 64, level0, level1);
        fflush(stdout);
        assert(low > -0.05 && high < 0.05 && spurs < -50);
        assert(fabs(late0 - within_slot) < 0.01 && fabs(late1 - within_slot) < 0.01);
        assert(level1 - level0 < 0.05);
    }
}

/* A header with a known-good band layout */
static void plain_header(SBRUsacConfig *cfg, SBRElement *el, int mode, uint32_t rate)
{
    ModelHeader h = { .scale = 2, .alter = 1, .noise = 2, .lb = 2, .lg = 3, .inter = 1, .smooth = 1 };
    for (h.start = 5; h.start < 16; h.start++)
        for (h.stop = 13; h.stop >= 0; h.stop--)
            if (header_valid(&h, mode, rate, el) && el->M >= 16) goto found;
    assert(!"no layout");
found:
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = (uint8_t)mode;
    cfg->sample_rate = rate;
}

/* Install one frame directly, as if parsed: L_E equal envelopes */
static void set_frame(SBRChannel *ch, const SBRElement *el, int L_E, const int level[5], int q)
{
    ch->frame_class = 0; ch->L_E = (uint8_t)L_E; ch->l_A = -1; ch->L_Q = L_E > 1 ? 2 : 1;
    ch->have_frame = true; ch->tes_modes = 0; ch->amp_res = false; ch->add_harmonic_flag = false;
    for (int l = 0; l <= L_E; l++) ch->t_E[l] = (uint8_t)(16 * l / L_E);
    ch->t_Q[0] = 0; ch->t_Q[1] = L_E > 1 ? 8 : 16; ch->t_Q[2] = 16;
    for (int l = 0; l < L_E; l++) {
        ch->freq_res[l] = 1;
        for (int k = 0; k < el->n_high; k++) ch->E[l][k] = (int16_t)level[l];
    }
    for (int l = 0; l < 2; l++) for (int k = 0; k < el->n_q; k++) ch->Q[l][k] = (int16_t)q;
}

static void check_energy(int mode, uint32_t rate)
{
    SBRUsacConfig cfg;
    Rig *r = rig_open(mode, false);
    plain_header(&cfg, &r->el, mode, rate);
    r->el.header_present = true;
    r->el.nch = 1;
    static const int level[5] = { 20, 28, 24, 16 };
    int slots = SBR_USAC_SLOTS(mode);
    double worst = 0;
    for (int noisy = 0; noisy < 2; noisy++)
    for (int frame = 0; frame < 6; frame++) {
        for (int i = 0; i < core_len[mode]; i++) r->pcm[0][i] = noise();
        set_frame(&r->ch[0], &r->el, 4, level, noisy ? 6 : 30);
        sbr_usac_begin(&r->u, 0, r->pcm[0], false);
        for (int l = 0; l < 4 && frame > 1; l++) {
            double e = 0;
            for (int n = slots * l / 4; n < slots * (l + 1) / 4; n++) {
                float X[64][2];
                sbr_usac_slot(&r->u, 0, n, X);
                for (int k = r->el.kx; k < r->el.kx + r->el.M; k++) e += X[k][0] * X[k][0] + X[k][1] * X[k][1];
                for (int k = r->el.kx + r->el.M; k < 64; k++) assert(X[k][0] == 0.0f && X[k][1] == 0.0f);
            }
            double db = 10 * log10(e / (slots / 4 * r->el.M) / (64.0 * pow(2, level[l] / 2.0)));
            if (!noisy && fabs(db) > fabs(worst)) worst = db;
            assert(fabs(db) < (noisy ? 1.0 : 0.05));
        }
        sbr_usac_end(&r->u, 0);
    }
    printf("envelope %s at %u Hz: bands %d..%d from %d, energy off by %.4f dB at most\n",
           mode_name[mode], (unsigned)rate, r->el.kx, r->el.kx + r->el.M, r->el.k0, worst);
    rig_close(r);
}

/* Two runs that differ in one tool, against the tool's formula */
static void check_tools(int mode, uint32_t rate)
{
    SBRUsacConfig cfg;
    Rig *a = rig_open(mode, false), *b = rig_open(mode, false);
    int slots = SBR_USAC_SLOTS(mode), T = slots / 4;
    plain_header(&cfg, &a->el, mode, rate);
    a->el.header_present = true;
    a->el.nch = 1;
    static const int first[5] = { 20, 20, 20, 20 }, second[5] = { 30, 24, 26, 14 };
    static float A[64][64][2], B[64][64][2];
    double tes_error = 0, smooth_error = 0;
    for (int tool = 0; tool < 4; tool++) { /* 0 smoothing, else inter-TES mode */
        b->el = a->el;
        memset(a->ch, 0, sizeof(a->ch));
        memset(b->ch, 0, sizeof(b->ch));
        b->el.smoothing_mode = tool ? 1 : 0;
        float hist[SBR_MAX_BANDS] = { 0 };
        for (int frame = 0; frame < 3; frame++) {
            for (int i = 0; i < core_len[mode]; i++)
                a->pcm[0][i] = b->pcm[0][i] = noise() * (float)(1 + (i / 100) % 4);
            Rig *both[2] = { a, b };
            for (int s = 0; s < 2; s++) {
                Rig *r = both[s];
                set_frame(&r->ch[0], &r->el, 4, frame == 2 ? second : first, 30);
                if (s && tool) for (int l = 0; l < 4; l++) r->ch[0].tes_modes |= (uint16_t)(tool << 2 * l);
                if (frame == 2 && !s) memcpy(hist, r->ch[0].g_hist[(r->ch[0].hist_pos + 3) & 3], sizeof(hist));
                sbr_usac_begin(&r->u, 0, r->pcm[0], false);
                for (int n = 0; n < slots; n++) sbr_usac_slot(&r->u, 0, n, s ? B[n] : A[n]);
                sbr_usac_end(&r->u, 0);
            }
        }
        int kx = a->el.kx, top = kx + a->el.M;
        for (int l = 0; l < 4 && tool; l++) {
            double pl[16], ph[16], g[16], sl = 0, sh = 0, sg = 0;
            for (int n = 0; n < T; n++) {
                float (*X)[2] = A[l * T + n];
                pl[n] = ph[n] = 0;
                for (int k = 0; k < top; k++) *(k < kx ? &pl[n] : &ph[n]) += (double)X[k][0] * X[k][0] + (double)X[k][1] * X[k][1];
                sl += pl[n]; sh += ph[n];
            }
            for (int n = 0; n < T; n++) {
                g[n] = fmax(0.2, 1 + (1 << (tool - 1)) * (sqrt(pl[n] * T / (sl + 1e-6)) - 1));
                sg += ph[n] * g[n] * g[n];
            }
            for (int n = 0; n < T; n++)
                for (int k = 0; k < top; k++) {
                    double want = A[l * T + n][k][0] * (k < kx ? 1.0 : g[n] * sqrt(sh / (1e-6 + sg)));
                    double e = fabs(B[l * T + n][k][0] - want) / (1 + fabs(want));
                    if (e > tes_error) tes_error = e;
                }
        }
        if (!tool) {
            /* the first envelope settles over four slots from the last gains */
            static const double own[5] = { 0.33333333, 0.63483617, 0.85300567, 0.96816950, 1.0 };
            for (int n = 0; n < T; n++)
                for (int k = kx; k < top; k++) {
                    /* this frame's gain from the energies, its limiter being off */
                    double cur = 0;
                    for (int i = 0; i < T; i++) cur += (double)A[i][k][0] * A[i][k][0] + (double)A[i][k][1] * A[i][k][1];
                    if (cur == 0 || A[n][k][0] == 0.0f) continue;
                    /* 5 dB steps: gain ratio old/new per band from the histories is not
                     * observable from outside, so derive it from slot 0 and test 1..3 */
                    double r0 = B[0][k][0] / A[0][k][0], old = (r0 - own[0]) / (1 - own[0]);
                    double w = own[n < 4 ? n : 4], e = fabs(B[n][k][0] / A[n][k][0] - (w + (1 - w) * old));
                    if (fabsf(A[n][k][0]) > 100 && fabsf(A[0][k][0]) > 100 && e > smooth_error) smooth_error = e;
                }
        }
    }
    printf("tools %s: inter-TES off by %.1e, smoothing by %.1e\n", mode_name[mode], tes_error, smooth_error);
    assert(tes_error < 1e-3 && smooth_error < 1e-2);
    rig_close(a);
    rig_close(b);
}

/* Predicted energies: from a steady low band, whose level the smoothing leaves alone,
 * against the plain formula, and through the adjuster into the output. */
static void check_predictive(int mode, uint32_t rate)
{
    SBRUsacConfig cfg;
    Rig *r = rig_open(mode, false);
    int R = SBR_USAC_SLOTS(mode) / 16;
    double worst = 0, off = 0;
    plain_header(&cfg, &r->el, mode, rate);
    cfg.predictive = true;
    rig_tools(r, &cfg, 1);
    r->el.header_present = true;
    r->el.nch = 1;
    SBRPredict *p = &r->predict;
    for (int kind = 1; kind <= 2; kind++) {
        static float x[1][64 * 78][2];
        double level[3], qc = kind == 1 ? 0.5 : 1.0, qw = kind == 1 ? 1.0 / 256 : 1.0 / 128;
        int H = kind == 1 ? 8 : 6, width = 8 / R, kx = 24, stride = SBR_BUF(&r->el);
        for (int g = 0; g < 3; g++) {
            level[g] = 5 + 20 * g;
            for (int k = kx - (3 - g) * width; k < kx - (2 - g) * width; k++)
                for (int n = 0; n < 16 * R; n++) x[0][k * stride + n][0] = (float)pow(10, level[g] / 20);
        }
        sbr_predict_levels(p, (const float (*)[2])x[0], stride, R, kx, 0, true);
        for (int id = 0; id < 128; id++) {
            float e[SBR_PREDICT_HIGH];
            int z = kind == 1 ? (id < 17 ? 0 : id < 68 ? 1 : 2) : (id < 16 ? 0 : id < 52 ? 1 : 2);
            memset(p->id, id, sizeof(p->id));
            p->brief = id & 1;
            assert(sbr_predict_energies(p, kind, R, id & 15, e) == (kind == 1 ? 8 : 12) / R);
            for (int h = 0; h < H; h++) {
                double E = qc * (kind == 1 ? constant1[id][h] : constant2[id][h]);
                for (int g = 0; g < 3; g++)
                    E += (kind == 1 ? weight1[3 * z + g][h] : weight2[3 * z + g][h]) * qw * (g == 2 ? 2 : 1) * level[g];
                double d = fabs(10 * log10(e[h]) - E);
                if (d > worst) worst = d;
            }
        }
        /* silence, and groups that begin below band 0, are at the floor */
        memset(x, 0, sizeof(x));
        sbr_predict_levels(p, (const float (*)[2])x[0], stride, R, 2 * width, 0, true);
        assert(p->low[SBR_PREDICT_PAST][0] == -10.0f && p->low[SBR_PREDICT_PAST][1] == -10.0f);

        memset(r->ch, 0, sizeof(r->ch));
        memset(p, 0, sizeof(*p));
        r->el.predictive = (uint8_t)kind;
        for (int frame = 0; frame < 8; frame++) {
            static const int none[5] = { 0 };
            set_frame(&r->ch[0], &r->el, 1, none, 30);
            /* every other frame describes three slots of the next one */
            r->ch[0].t_E[0] = r->ch[0].t_Q[0] = (frame & 1) ? 3 : 0;
            r->ch[0].t_E[1] = r->ch[0].t_Q[1] = (frame & 1) ? 16 : 19;
            for (int s = 0; s < 16; s++) p->id[s] = (uint8_t)rnd(128);
            p->sine_start = 31;
            for (int i = 0; i < core_len[mode]; i++) r->pcm[0][i] = noise();
            sbr_usac_begin(&r->u, 0, r->pcm[0], false);
            for (int s = 0; s < 16; s++) {
                float X[8][64][2], e[SBR_PREDICT_HIGH];
                for (int n = 0; n < R; n++) sbr_usac_slot(&r->u, 0, s * R + n, X[n]);
                if (frame < 2) continue;
                int span = sbr_predict_energies(p, kind, R, s, e);
                for (int k = 0; k < r->el.M; k++) {
                    double sum = 0;
                    for (int n = 0; n < R; n++) sum += X[n][r->el.kx + k][0] * X[n][r->el.kx + k][0] + X[n][r->el.kx + k][1] * X[n][r->el.kx + k][1];
                    /* the gain counts one unit into the energy it finds */
                    double d = fabs(10 * log10(sum / R / e[k / span < H ? k / span : H - 1]));
                    if (d > off) off = d;
                }
            }
            sbr_usac_end(&r->u, 0);
        }
    }
    printf("prediction %s: energies off by %.1e dB, output by %.1e dB\n", mode_name[mode], worst, off);
    assert(worst < 2e-3 && off < 0.05);
    rig_close(r);
}

/* A tone comes out of the transposer at the multiples of its frequency, behind the
 * low band of the frame before, whatever the frames before it were and with the
 * tables it was set up for just now. */
static void check_transposer(int mode, uint32_t rate)
{
    SBRUsacConfig cfg;
    Rig *r[3];
    static float X[3][64][64][2];
    static const int level[5] = { 30 };
    int slots = SBR_USAC_SLOTS(mode), na = SBR_USAC_BANDS(mode);
    double leak = 0, apart[2] = { 0 };
    for (int i = 0; i < 3; i++) {
        r[i] = rig_open(mode, false);
        plain_header(&cfg, &r[i]->el, mode, rate);
        cfg.harmonic = true;
        rig_tools(r[i], &cfg, 1);
        r[i]->el.header_present = true;
        r[i]->el.nch = 1;
    }
    int kx = r[0]->el.kx, top = kx + r[0]->el.M;
    double tone = kx * 0.8; /* in bands; 1.6 and 2.4 kx are made of it */
    for (int frame = 0; frame < 9; frame++) {
        for (int i = 0; i < core_len[mode]; i++) {
            double t = frame * core_len[mode] + i;
            for (int k = 0; k < 3; k++) r[k]->pcm[0][i] = (float)(8000 * sin(3.14159265358979 * tone / na * t));
        }
        for (int i = 0; i < 3; i++) {
            SBRChannel *ch = &r[i]->ch[0];
            set_frame(ch, &r[i]->el, 1, level, 30);
            r[i]->el.limiter_gains = 3;
            ch->harmonic = i != 1 || frame >= 7;
            if (i == 2 && frame == 7) r[i]->transposer[0].m = 0;
            sbr_usac_begin(&r[i]->u, 0, r[i]->pcm[0], false);
            for (int n = 0; n < slots; n++) sbr_usac_slot(&r[i]->u, 0, n, X[i][n]);
            sbr_usac_end(&r[i]->u, 0);
        }
        if (frame < 8) continue;
        for (int n = 0; n < slots; n++)
            for (int k = 0; k < top; k++)
                for (int i = 1; i < 3; i++)
                    for (int c = 0; c < 2; c++) apart[i - 1] = fmax(apart[i - 1], fabs(X[i][n][k][c] - X[0][n][k][c]));
    }
    /* with one envelope level per band, purity shows in the transposer's own output */
    SBRRoots roots = { .band = { -1, -1, -1, -1 } };
    float row[SBR_TRANSPOSE_ROW][2];
    double power[64] = { 0 }, all = 0, near = 0;
    for (int b = kx; b < top; b++) {
        if (r[0]->transposer[0].source[b] != b) continue;
        sbr_transpose_band(&r[0]->transposer[0], b, slots, 6, 0.0f, &roots, row);
        for (int n = 20; n < slots; n++) power[b] += row[n][0] * row[n][0] + row[n][1] * row[n][1];
        all += power[b];
        for (int s = 2; s <= 4; s++)
            if (r[0]->transposer[0].stretch[b] == s && fabs(b + 0.5 - s * tone) < 1.6) near += power[b];
    }
    leak = 10 * log10((all - near) / all);
    printf("transposer %s: a tone leaks %.1f dB, after patching off by %.1e, after new tables by %.1e\n",
           mode_name[mode], leak, apart[0], apart[1]);
    assert(near > 0 && leak < -20 && apart[0] < 1e-2 && apart[1] < 1);
    for (int i = 0; i < 3; i++) rig_close(r[i]);
}

static void check_flatten(void)
{
    /* a reference fit from the normal equations, in double */
    static float buf[SBR_MAX_BANDS][78][2];
    double worst = 0;
    for (int mode = SBR_USAC_2_1; mode <= SBR_USAC_4_1; mode += 2)
    for (int k0 = 1; k0 <= (mode == SBR_USAC_4_1 ? 16 : 32); k0++) {
        SBRElement el = { .mode = (uint8_t)mode, .k0 = (uint8_t)k0 };
        SBRScratch sc = { .x_low = (float (*)[SBR_BUF_SLOTS][2])buf };
        double L[32], A[4][5] = { { 0 } }, mean = 0;
        int n = k0 < 4 ? k0 : 4;
        for (int k = 0; k < k0; k++) {
            double e = 0;
            float (*x)[2] = sbr_row(sc.x_low, SBR_BUF(&el), k);
            for (int i = 2; i < 34; i++) {
                x[i][0] = noise() * powf(10.0f, -(float)k / 8.0f); x[i][1] = noise();
                e += (double)x[i][0] * x[i][0] + (double)x[i][1] * x[i][1];
            }
            L[k] = 10 * log10(e / 32 + 1);
            mean += L[k] / k0;
            double t = (k + 1.0) / k0, p[4] = { 1, t, t * t, t * t * t };
            for (int i = 0; i < n; i++) { for (int j = 0; j < n; j++) A[i][j] += p[i] * p[j]; A[i][4] += p[i] * L[k]; }
        }
        for (int i = 0; i < n; i++)
            for (int j = 0; j < n; j++) {
                if (i == j) continue;
                double f = A[j][i] / A[i][i];
                for (int c = 0; c < 5; c++) A[j][c] -= f * A[i][c];
            }
        float gain[32];
        sbr_flatten_gains(&el, &sc, 2, 34, gain);
        for (int k = 0; k < k0; k++) {
            double t = (k + 1.0) / k0, P = 0;
            for (int i = n - 1; i >= 0; i--) P = P * t + A[i][4] / A[i][i];
            double e = fabs(20 * log10(gain[k]) - (mean - P));
            if (e > worst) worst = e;
        }
    }
    printf("pre-flattening: gain off by %.1e dB\n", worst);
    assert(worst < 1e-2);
}

/* ---- parametric stereo orders ---- */

static void random_frame(Rig *r, int nch)
{
    int level[5];
    for (int c = 0; c < nch; c++) {
        for (int l = 0; l < 5; l++) level[l] = 10 + (int)rnd(20);
        set_frame(&r->ch[c], &r->el, 1 << rnd(3), level, 10);
    }
}

static void check_split(int mode, uint32_t rate)
{
    SBRUsacConfig cfg;
    Rig *a = rig_open(mode, false), *b = rig_open(mode, false), *s = rig_open(mode, true), *p = rig_open(mode, false);
    int slots = SBR_USAC_SLOTS(mode), na = SBR_USAC_BANDS(mode), len = 64 * slots, core = core_len[mode];
    plain_header(&cfg, &a->el, mode, rate);
    a->el.header_present = true;
    a->el.nch = 1;
    b->el = a->el;
    s->el = p->el = a->el;
    s->el.nch = p->el.nch = 2;
    float ahead_low[6][3][2] = { { { 0 } } };
    float *history[2] = { calloc((size_t)core * 9, sizeof(float)), calloc((size_t)core * 9, sizeof(float)) };
    for (int frame = 0; frame < 8; frame++) {
        /* SBR before stereo: the steps equal the whole, a residual with the same
         * samples lines up with the low band, look-ahead is what comes next */
        float *residual = b->pcm[1] + len - core;
        for (int i = 0; i < core; i++) a->pcm[0][i] = b->pcm[0][i] = residual[i] = noise();
        uint32_t keep = seed;
        random_frame(a, 1);
        seed = keep;
        random_frame(b, 1);
        sbr_usac_apply(&a->u, 1, a->pcm, false);
        sbr_usac_begin(&b->u, 0, b->pcm[0], false);
        for (int n = 0; n < slots; n++) {
            float X[64][2], low[5][2], next[5][2], R[32][2], ahead[3][2];
            sbr_usac_slot(&b->u, 0, n, X);
            sbr_usac_low(&b->u, 0, n, low);
            sbr_usac_low(&b->u, 0, n + SBR_USAC_LOOKAHEAD, next);
            sbr_usac_analyze(&b->u, 1, residual, n, R, ahead);
            assert(!memcmp(low, X, sizeof(low)));
            assert(!memcmp(R, X, sizeof(float[2]) * b->el.kx));
            assert(!memcmp(ahead, next, sizeof(ahead)));
            if (n < 6 && frame) assert(!memcmp(ahead_low[n], X, sizeof(ahead_low[n])));
            if (n >= slots - 6) memcpy(ahead_low[n - slots + 6], ahead, sizeof(ahead));
            sbr_usac_synth(&b->ch[0], X, b->pcm[0] + 64 * n);
            sbr_usac_synth(&b->ch[1], X, b->pcm[1] + 64 * n);
        }
        sbr_usac_end(&b->u, 0);
        assert(!memcmp(a->pcm[0], b->pcm[0], sizeof(float) * (size_t)len));
        assert(!memcmp(a->pcm[0], b->pcm[1], sizeof(float) * (size_t)len));

        /* SBR after stereo, in place, with a stage that changes nothing: the same
         * as plain SBR on a core six slots later */
        for (int c = 0; c < 2; c++) {
            float *in = s->pcm[c] + len - core;
            for (int i = 0; i < core; i++) history[c][(frame + 1) * core + i] = in[i] = noise();
            memcpy(p->pcm[c], history[c] + (frame + 1) * core - 6 * na, sizeof(float) * (size_t)core);
        }
        keep = seed;
        random_frame(s, 2);
        seed = keep;
        random_frame(p, 2);
        for (int n = 0; n < slots; n++)
            for (int c = 0; c < 2; c++) {
                float X[32][2], ahead[3][2];
                sbr_usac_analyze(&s->u, c, s->pcm[c] + len - core, n, X, ahead);
                memcpy(s->pcm[c] + 2 * na * n, X, sizeof(float[2]) * (size_t)na);
            }
        sbr_usac_apply(&s->u, 2, s->pcm, true);
        sbr_usac_apply(&p->u, 2, p->pcm, false);
        for (int c = 0; c < 2; c++) assert(!memcmp(s->pcm[c], p->pcm[c], sizeof(float) * (size_t)len));
    }
    free(history[0]); free(history[1]);
    rig_close(a); rig_close(b); rig_close(s); rig_close(p);
}

/* ---- hostile input ---- */

static void fuzz(uint32_t runs, uint32_t first)
{
    static const uint32_t rates[] = { 8000, 16000, 22050, 24000, 32000, 38400, 40000, 44100, 48000, 64000, 88200, 96000, 192000, 7999, 0 };
    unsigned parsed = 0, refused = 0, unsupported = 0, applied = 0;
    for (uint32_t run = 0; run < runs; run++) {
        seed = (first + run) * 2654435761u | 1u;
        for (int i = 0; i < 4; i++) rnd(2);
        int mode = 1 + (int)rnd(3), nch = 1 + (int)rnd(2), order = (int)rnd(3);
        uint32_t rate = rates[rnd(sizeof(rates) / sizeof(rates[0]))];
        Rig *r = rig_open(mode, order == 2);
        SBRUsacConfig cfg = { .mode = (uint8_t)mode, .sample_rate = rate, .harmonic = rnd(2), .inter_tes = rnd(2), .predictive = !rnd(3),
            .start_freq = (uint8_t)rnd(16), .stop_freq = (uint8_t)rnd(16), .freq_scale = (uint8_t)rnd(4), .alter_scale = (uint8_t)rnd(2),
            .noise_bands = (uint8_t)rnd(4), .limiter_bands = (uint8_t)rnd(4), .limiter_gains = (uint8_t)rnd(4),
            .interpol_freq = (uint8_t)rnd(2), .smoothing_mode = (uint8_t)rnd(2) };
        int slots = SBR_USAC_SLOTS(mode), na = SBR_USAC_BANDS(mode), len = 64 * slots, core = core_len[mode];
        if (order == 1) nch = 1;
        if (order == 2) nch = 2;
        if (cfg.predictive) nch = 1, order = order == 2 ? 0 : order;
        if (rnd(16)) rig_tools(r, &cfg, nch);
        else cfg.harmonic = false; /* a caller that lacks the predictive state */
        for (int frame = 0; frame < 4; frame++) {
            if (order == 0 && !cfg.predictive && !rnd(8)) nch = 1 + (int)rnd(2);
            unsigned size = rnd(8) ? 300 : rnd(40);
            uint8_t *data = malloc(size + 1u);
            assert(data);
            for (int attempt = 0; attempt < 8; attempt++) {
                for (unsigned i = 0; i < size; i++) data[i] = (uint8_t)rnd(256);
                /* small crossover and settled deltas get past the first checks */
                if (size > 1 && rnd(4)) data[0] &= 0x83;
                BitReader bs;
                bits_init(&bs, data, size);
                faad_status st = sbr_usac_parse(&r->el, r->ch, &bs, &cfg, nch, frame == 0 || !rnd(3));
                parsed += st == FAAD_OK; refused += st == FAAD_ERR_DECODE_FAILED; unsupported += st == FAAD_ERR_UNSUPPORTED;
                assert(st == FAAD_OK || st == FAAD_ERR_DECODE_FAILED || st == FAAD_ERR_UNSUPPORTED);
                if (st == FAAD_OK || !rnd(8)) break;
            }
            free(data);
            for (int c = 0; c < 2; c++)
                for (int i = 0; i < core; i++) r->pcm[c][order ? len - core + i : i] = noise();
            applied += r->ch[0].have_frame;
            if (order == 0) {
                sbr_usac_apply(&r->u, nch, r->pcm, false);
            } else if (order == 1) {
                sbr_usac_begin(&r->u, 0, r->pcm[0] + len - core, false);
                for (int n = 0; n < slots; n++) {
                    float X[64][2], R[32][2], low[5][2], ahead[3][2];
                    sbr_usac_analyze(&r->u, 1, r->pcm[1] + len - core, n, R, ahead);
                    sbr_usac_low(&r->u, 0, n + SBR_USAC_LOOKAHEAD, low);
                    sbr_usac_slot(&r->u, 0, n, X);
                    for (int c = 0; c < 2; c++) sbr_usac_synth(&r->ch[c], X, r->pcm[c] + 64 * n);
                }
                sbr_usac_end(&r->u, 0);
            } else {
                for (int n = 0; n < slots; n++)
                    for (int c = 0; c < 2; c++) {
                        float X[32][2], ahead[3][2];
                        sbr_usac_analyze(&r->u, c, r->pcm[c] + len - core, n, X, ahead);
                        memcpy(r->pcm[c] + 2 * na * n, X, sizeof(float[2]) * (size_t)na);
                    }
                sbr_usac_apply(&r->u, 2, r->pcm, true);
            }
        }
        rig_close(r);
    }
    printf("fuzz: %u parsed, %u refused, %u unsupported, %u frames applied with SBR\n", parsed, refused, unsupported, applied);
}

int main(int argc, char **argv)
{
    init_qmf_twiddles();
    if (argc == 4 && !strcmp(argv[1], "fuzz")) {
        fuzz((uint32_t)strtoul(argv[2], NULL, 10), (uint32_t)strtoul(argv[3], NULL, 10));
        return 0;
    }
    static const uint32_t rates[4][3] = { { 0 }, { 32000, 44100, 48000 }, { 32000, 38400, 44100 }, { 44100, 64000, 96000 } };
    for (int run = 0; run < 300; run++) {
        int mode = 1 + run % 3;
        check_syntax(mode, rates[mode][rnd(3)], 1 + (int)rnd(2));
    }
    for (int i = 0; i < 4; i++) assert(seen.n_classes[i] && seen.tes[i] && seen.extras[i]);
    assert(seen.harmonic[0] && seen.harmonic[1] && seen.predictive[0] && seen.predictive[1] && seen.predictive[2]);
    assert(seen.coupled && seen.info_only && seen.defaults && seen.absent && seen.time_dir && seen.resets);
    printf("syntax: grids %d %d %d %d, coupled %d, info only %d, no info %d, defaults %d, extras %d %d %d %d, inter-TES %d %d %d %d, time deltas %d, resets %d, "
           "harmonic %d of %d, predictive %d and %d of %d\n",
           seen.n_classes[0], seen.n_classes[1], seen.n_classes[2], seen.n_classes[3], seen.coupled, seen.info_only, seen.absent,
           seen.defaults, seen.extras[0], seen.extras[1], seen.extras[2], seen.extras[3], seen.tes[0], seen.tes[1], seen.tes[2],
           seen.tes[3], seen.time_dir, seen.resets, seen.harmonic[1], seen.harmonic[0] + seen.harmonic[1],
           seen.predictive[1], seen.predictive[2], seen.predictive[0] + seen.predictive[1] + seen.predictive[2]);
    check_header_edges();
    check_tables();
    check_limiter();
    check_filterbank();
    check_flatten();
    for (int mode = SBR_USAC_2_1; mode <= SBR_USAC_4_1; mode++) {
        check_energy(mode, rates[mode][1]);
        check_tools(mode, rates[mode][1]);
        check_split(mode, rates[mode][1]);
        check_predictive(mode, rates[mode][1]);
        check_transposer(mode, rates[mode][1]);
    }
    fuzz(200, 1);
    return 0;
}

#else
int main(void) { return 0; }
#endif
