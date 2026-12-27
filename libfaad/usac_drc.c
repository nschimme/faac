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

/* MPEG-D DRC: configuration and loudness data, the choice of sets, gain decoding. */
#include "usac.h"

#ifndef FAAD_DISABLE_UNIDRC

/* Bits of a set's effect field. */
enum {
    EFFECT_NIGHT, EFFECT_NOISY, EFFECT_LIMITED, EFFECT_LOW_LEVEL, EFFECT_DIALOG, EFFECT_GENERAL,
    EFFECT_CLIPPING = 8, EFFECT_FADE, EFFECT_DUCK_OTHER, EFFECT_DUCK_SELF
};
#define BIT(n) (1u << (n))
#define EFFECT_DUCK (BIT(EFFECT_DUCK_OTHER) | BIT(EFFECT_DUCK_SELF))

enum { PROFILE_REGULAR, PROFILE_FADING, PROFILE_CLIPPING, PROFILE_CONSTANT };

#define LOCATION_STREAM 1
#define DOWNMIX_ANY 127
#define SET_ANY 63
#define NONE 0xff
#define MAX_CUSTOM 15
#define MAX_GAIN_SETS 12
#define MAX_LOUDNESS 12
#define MAX_DEVIATION 63.0f     /* dB */
#define SLOPE_ZERO 7

typedef struct {
    uint8_t sequence, bands;
    uint8_t curve[2];           /* 0 none, STANDARD + number, else a custom one's number; left, right */
} GainSet;
#define STANDARD 0x80

/* A gain set's use in an instruction set. */
typedef struct {
    uint8_t gain_set;
    uint8_t target[2];          /* number of a custom characteristic, or 0 */
    uint8_t attenuation, amplification; /* 1/8 */
    int8_t offset;              /* 1/4 dB */
} GainUse;

typedef struct {
    uint8_t id, location, depends;
    bool for_base, for_any, broadcast, dependent, needs_eq, peak_known, ranged;
    uint16_t effect;
    float peak;
    int8_t upper, lower;
    uint8_t n_uses;
    uint8_t use_of[DRC_MAX_CHANNELS], duck[DRC_MAX_CHANNELS]; /* duck: scaling in 1/8 */
    GainUse use[DRC_MAX_GROUPS];
} DrcSet;

typedef struct {
    uint16_t frame;             /* samples, or 0 */
    uint8_t n_sequences;
    GainSet gain_set[MAX_GAIN_SETS];
    DrcSequence seq[DRC_MAX_SEQUENCES];
    DrcCurve custom[2][MAX_CUSTOM];
} Coefficients;

typedef struct {
    uint8_t id, downmix;
    uint8_t loudness, score;    /* score 0: no loudness */
    uint16_t peak[2];           /* true, sample; 0 when absent */
} LoudnessInfo;

typedef struct Setup Setup;
/* Everything the choice of sets depends on; only lives that long. */
struct Setup {
    uint32_t rate;
    uint16_t locations;         /* bit mask of those with coefficients */
    uint8_t base_channels, n_sets, n_info, n_groups, n_queues;
    uint8_t downmix_channels[128];
    uint8_t bands[16][64];      /* by location and gain set, 0 when undefined */
    Coefficients coef[2];       /* those in use, and room for others to be read */
    DrcSet set[DRC_MAX_SETS];
    LoudnessInfo info[MAX_LOUDNESS];
    uint8_t queue_of[DRC_MAX_SEQUENCES];
    DrcGroup group[DRC_MAX_ACTIVE * DRC_MAX_GROUPS];
#ifdef FAAD_STATS
    uint8_t n_chosen, chosen[DRC_MAX_ACTIVE];
#endif
};

/* Prefix codes behind a leading 1, in the order of their values. */
static const uint16_t slope_codes[15] = {
    0x58, 0x142, 0xb2, 0x2a, 0x29, 0x2d, 0x4, 0x3, 0x17, 0x2b, 0x51, 0x287, 0x286, 0xa0, 0xb3
};
static const float slopes[15] = { /* dB per time step */
    -3.0518f, -1.2207f, -0.4883f, -0.1953f, -0.0781f, -0.0312f, -0.005f, 0.0f,
    0.005f, 0.0312f, 0.0781f, 0.1953f, 0.4883f, 1.2207f, 3.0518f
};
static const uint16_t delta_codes[25] = { /* profiles 0 and 1, from -2 dB in steps of 1/8 dB */
    0x10, 0x239, 0x8e2, 0x8e3, 0x470, 0x5ac, 0x5ad, 0x2d5, 0x8f, 0xb4, 0xb6, 0x59,
    0x22, 0x2f, 0x9, 0x7, 0xa, 0x6, 0x58, 0x46, 0xb7, 0x11d, 0x2d7, 0x2d4,
    0x2e
};
static const uint16_t clip_delta_codes[49] = { /* profile 2, from -4 dB */
    0xea, 0x87a, 0x87b, 0x3ad, 0x43c, 0x3ac, 0x3a6, 0x2cd, 0x59e, 0x59f, 0x2ce, 0x3a7,
    0x21f, 0x2cc, 0x1d2, 0x1ab, 0x1aa, 0x14f, 0xd4, 0xe8, 0xa6, 0x86, 0x6b, 0x68,
    0x42, 0x31, 0x2e, 0x1c, 0x19, 0x15, 0x13, 0xf, 0x11, 0x1b, 0x25, 0x24,
    0x28, 0x20, 0x2d, 0x2f, 0x30, 0x3b, 0x52, 0x58, 0x69, 0xb2, 0x14e, 0x1d7,
    0x10e
};

static uint32_t read_code(BitReader *b, const uint16_t *codes, uint32_t n)
{
    uint32_t v = 1, i = n;
    while (i == n && v < 0x800) {
        v = v << 1 | bits_get(b, 1);
        for (i = 0; i < n && codes[i] != v; i++) { }
    }
    return i;
}

/* A field that a flag says is there. */
static uint32_t optional(BitReader *b, uint32_t bits, uint32_t otherwise)
{
    return usac_flag(b) ? bits_get(b, bits) : otherwise;
}

typedef bool Reader(BitReader *b, Setup *s, int version);

/* Reads what must fit in so many bits. */
static bool read_part(BitReader b, uint32_t bits, Reader *read, Setup *s, int version)
{
    const uint32_t end = bits_get_consumed(&b) + bits;
    return read(&b, s, version) && !b.overread && bits_get_consumed(&b) <= end;
}

/* Reads the extensions of one type and skips the others. */
static bool read_extensions(BitReader *b, uint32_t size_bits, uint32_t wanted, Reader *read, Setup *s)
{
    uint32_t type;
    if (!usac_flag(b)) return true;
    while ((type = bits_get(b, 4)) != 0 && !b->overread) {
        uint32_t bits = bits_get(b, bits_get(b, size_bits) + 4) + 1;
        if (type == wanted && !read_part(*b, bits, read, s, 1)) return false;
        bits_skip(b, bits);
    }
    return true;
}

/* ---- configuration ---- */

static void read_downmix(BitReader *b, Setup *s, int version)
{
    uint32_t id = bits_get(b, 7), channels = bits_get(b, 7);
    s->downmix_channels[id] = (uint8_t)channels;
    bits_skip(b, 8);
    if (!usac_flag(b)) return;
    if (version) bits_skip(b, 4);
    bits_skip(b, s->base_channels * channels * (version ? 5 : 4));
}

/* The downmixes a set is for; returns the first. */
static uint32_t read_downmix_list(BitReader *b, DrcSet *set, int version)
{
    uint32_t id = 0, first, more = 0;
    bool given = !version || usac_flag(b), applies = false;
    if (given) {
        id = bits_get(b, 7);
        applies = version ? usac_flag(b) : id != 0;
        more = optional(b, 3, 0);
    }
    first = id;
    for (uint32_t left = more; ; left--) {
        if (id == 0) set->for_base = true;
        if (id == DOWNMIX_ANY) set->for_any = true;
        if (!left) break;
        id = bits_get(b, 7);
    }
    set->broadcast = applies && (more || first == DOWNMIX_ANY);
    return applies ? first : 0;
}

static void read_peak_and_range(BitReader *b, DrcSet *set)
{
    if (!(set->effect & EFFECT_DUCK) && usac_flag(b)) {
        set->peak_known = true;
        set->peak = -0.125f * (float)bits_get(b, 8);
    }
    set->lower = -63;
    if (usac_flag(b)) {
        set->ranged = true;
        set->upper = (int8_t)((int)bits_get(b, 6) - 63);
        set->lower = (int8_t)((int)optional(b, 6, 0) - 63);
    }
}

static void read_curve(BitReader *b, DrcCurve *c, bool right)
{
    if (!usac_flag(b)) {
        c->kind = DRC_CURVE_SIGMOID;
        c->u.sigmoid.limit = (uint8_t)bits_get(b, 6);
        c->u.sigmoid.ratio = (uint8_t)(1 + 3 * bits_get(b, 4));
        uint32_t e = bits_get(b, 4);
        c->u.sigmoid.exponent = (uint8_t)(e == 15 ? 0 : 1 + 2 * e);
        c->u.sigmoid.sign = usac_flag(b) != right ? -1 : 1;
        return;
    }
    c->kind = DRC_CURVE_NODES;
    c->u.nodes.n = (uint8_t)(bits_get(b, 2) + 1);
    for (int i = 0; i < c->u.nodes.n; i++) {
        c->u.nodes.step[i] = (uint8_t)(bits_get(b, 5) + 1);
        c->u.nodes.gain[i] = (int8_t)((int)bits_get(b, 8) - 128);
    }
}

static void read_gain_set(BitReader *b, uint32_t rate, int version, int *sequence,
                          GainSet *g, DrcSequence *seq)
{
    DrcSequence s = { .known = true };
    s.profile = (uint8_t)bits_get(b, 2);
    s.linear = usac_flag(b);
    s.full_frame = usac_flag(b);
    s.aligned = usac_flag(b);
    uint32_t step = optional(b, 11, UINT32_MAX) + 1;
    if (!step)
        for (step = 1; step <= (rate + 1000) / 2000; step *= 2) { }
    s.step = (uint16_t)step;

    uint32_t bands = s.profile == PROFILE_CONSTANT ? 1 : bits_get(b, 4);
    uint32_t border_bits = bands > 1 && usac_flag(b) ? 4 : 10;
    g->bands = (uint8_t)bands;
    for (uint32_t i = 0; i < bands; i++) {
        ++*sequence;
        if (s.profile != PROFILE_CONSTANT) {
            uint32_t left = 0, right = 0;
            if (version) *sequence = (int)optional(b, 6, (uint32_t)*sequence);
            if (!version || usac_flag(b)) {
                if (!version || usac_flag(b)) {
                    left = bits_get(b, 7);
                    right = left |= left ? STANDARD : 0;
                } else {
                    left = bits_get(b, 4);
                    right = bits_get(b, 4);
                }
            }
            if (!i) { g->curve[0] = (uint8_t)left; g->curve[1] = (uint8_t)right; }
        }
        if (!i) g->sequence = (uint8_t)*sequence;
        if (*sequence < DRC_MAX_SEQUENCES && !seq[*sequence].known) seq[*sequence] = s;
    }
    if (bands > 1) bits_skip(b, (bands - 1) * border_bits);
}

static void read_coefficients(BitReader *b, Setup *s, int version)
{
    uint32_t location = bits_get(b, 4);
    bool first = !(s->locations & BIT(location));
    Coefficients *c = &s->coef[!(first && location == LOCATION_STREAM)];
    int sequence = -1;

    memset(c, 0, sizeof(*c));
    s->locations |= (uint16_t)BIT(location);
    c->frame = (uint16_t)(optional(b, 15, UINT32_MAX) + 1);
    if (version) {
        for (int side = 0; side < 2; side++)
            for (uint32_t i = 0, n = optional(b, 4, 0); i < n; i++) read_curve(b, &c->custom[side][i], side);
        for (uint32_t n = 4 * optional(b, 4, 0); n; n--) optional(b, 5, 0);
        c->n_sequences = (uint8_t)bits_get(b, 6);
    }
    uint32_t n = bits_get(b, 6);
    for (uint32_t i = 0; i < n && !b->overread; i++) {
        GainSet g = { 0 };
        read_gain_set(b, s->rate, version, &sequence, &g, c->seq);
        if (first) s->bands[location][i] = g.bands;
        if (i < MAX_GAIN_SETS) c->gain_set[i] = g;
    }
    if (!version) c->n_sequences = (uint8_t)(sequence < 0xff ? sequence + 1 : 0xff);
}

static void read_gain_use(BitReader *b, GainUse *u, int version, uint32_t bands)
{
    if (version)
        for (int side = 0; side < 2; side++) u->target[side] = (uint8_t)optional(b, 4, 0);
    if (usac_flag(b)) {
        u->attenuation = (uint8_t)bits_get(b, 4);
        u->amplification = (uint8_t)bits_get(b, 4);
    }
    if (usac_flag(b)) {
        bool negative = usac_flag(b);
        int size = (int)bits_get(b, 5) + 1;
        u->offset = (int8_t)(negative ? -size : size);
    }
    if (version && bands == 1) optional(b, 4, 0); /* gain shape */
}

static bool read_channels(BitReader *b, DrcSet *set, uint32_t channels)
{
    for (uint32_t c = 0; c < channels; ) {
        uint8_t gain_set = (uint8_t)(bits_get(b, 6) - 1), duck = 8, use = NONE;
        if ((set->effect & EFFECT_DUCK) && usac_flag(b)) {
            uint32_t size = bits_get(b, 3) + 1;
            duck = (uint8_t)(usac_flag(b) ? 8 - size : 8 + size);
        }
        uint32_t end = c + 1 + optional(b, 5, UINT32_MAX) + 1;
        if (b->overread || end > channels) return false;
        if (gain_set != NONE) {
            for (use = 0; use < set->n_uses && set->use[use].gain_set != gain_set; use++) { }
            if (use == DRC_MAX_GROUPS) return false;
            if (use == set->n_uses) set->use[set->n_uses++] = (GainUse){ gain_set, { 0, 0 }, 8, 8, 0 };
        }
        for (; c < end; c++)
            if (c < DRC_MAX_CHANNELS) { set->use_of[c] = use; set->duck[c] = duck; }
    }
    return true;
}

static bool read_set(BitReader *b, Setup *s, int version)
{
    DrcSet set = { 0 };
    set.id = (uint8_t)bits_get(b, 6);
    if (version) bits_skip(b, 4);
    set.location = (uint8_t)bits_get(b, 4);
    uint32_t downmix = read_downmix_list(b, &set, version);
    set.effect = (uint16_t)bits_get(b, 16);
    read_peak_and_range(b, &set);
    set.depends = (uint8_t)optional(b, 6, NONE);
    if (set.depends == NONE) set.dependent = usac_flag(b);
    if (version) set.needs_eq = usac_flag(b);

    uint32_t channels = set.broadcast ? 1 : downmix ? s->downmix_channels[downmix] : s->base_channels;
    if (!channels || !read_channels(b, &set, channels)) return false;
    for (int i = 0; i < set.n_uses && !(set.effect & EFFECT_DUCK); i++) {
        uint32_t bands = version ? s->bands[set.location][set.use[i].gain_set] : 1;
        GainUse other_band;
        if (!bands) return false;
        read_gain_use(b, &set.use[i], version, bands);
        while (--bands) read_gain_use(b, &other_band, version, 0);
    }
    if (s->n_sets < DRC_MAX_SETS) s->set[s->n_sets++] = set;
    return !b->overread;
}

static bool read_version_1(BitReader *b, Setup *s, int version)
{
    if (usac_flag(b))
        for (uint32_t n = bits_get(b, 7); n; n--) read_downmix(b, s, version);
    if (usac_flag(b)) {
        for (uint32_t n = bits_get(b, 3); n; n--) read_coefficients(b, s, version);
        for (uint32_t n = bits_get(b, 6); n; n--)
            if (!read_set(b, s, version)) return false;
    }
    return true;
}

static bool read_config(BitReader *b, Setup *s, int version)
{
    uint32_t basic_coefs = 0, basic_sets = 0;

    if (usac_flag(b)) bits_skip(b, 18); /* sample rate */
    uint32_t downmixes = bits_get(b, 7);
    if (usac_flag(b)) {
        basic_coefs = bits_get(b, 3);
        basic_sets = bits_get(b, 4);
    }
    uint32_t coefs = bits_get(b, 3), sets = bits_get(b, 6);
    if (bits_get(b, 7) != s->base_channels) return false;
    if (usac_flag(b) && !bits_get(b, 8)) bits_skip(b, 7u * s->base_channels);
    for (; downmixes; downmixes--) read_downmix(b, s, version);
    bits_skip(b, 11 * basic_coefs);
    for (; basic_sets; basic_sets--) {
        DrcSet unused = { 0 };
        bits_skip(b, 6 + 4 + 7);
        if (usac_flag(b)) bits_skip(b, 7 * bits_get(b, 3));
        unused.effect = (uint16_t)bits_get(b, 16);
        read_peak_and_range(b, &unused);
    }
    for (; coefs; coefs--) read_coefficients(b, s, version);
    for (; sets; sets--)
        if (!read_set(b, s, version)) return false;
    return read_extensions(b, 4, 2, read_version_1, s);
}

/* ---- loudness ---- */

static bool read_loudness_info(BitReader *b, int version, LoudnessInfo *e)
{
    static const uint8_t value_bits[10] = { 8, 8, 8, 8, 8, 8, 8, 5, 2, 8 };
    static const uint8_t trust[16] = { [5] = 9, [10] = 8, [9] = 7, [8] = 6, [7] = 5, [2] = 4, [11] = 3, [4] = 2 };

    memset(e, 0, sizeof(*e));
    e->id = (uint8_t)bits_get(b, 6);
    bool other_eq = version && bits_get(b, 6);
    e->downmix = (uint8_t)bits_get(b, 7);
    e->peak[1] = (uint16_t)optional(b, 12, 0);
    if (usac_flag(b)) {
        e->peak[0] = (uint16_t)bits_get(b, 12);
        bits_skip(b, 6);
    }
    for (uint32_t n = bits_get(b, 4); n; n--) {
        uint32_t method = bits_get(b, 4);
        if (method >= sizeof(value_bits)) return false;
        uint32_t value = bits_get(b, value_bits[method]), score = trust[bits_get(b, 4)] + 1u;
        bits_skip(b, 2);
        if (method != 1 && method != 2) continue;
        if (method == 2) score += 16; /* anchor before program loudness */
        if (score > e->score) { e->score = (uint8_t)score; e->loudness = (uint8_t)value; }
    }
    if (other_eq) e->id = NONE;
    return !b->overread;
}

static bool read_loudness(BitReader *b, Setup *s, int version)
{
    uint32_t albums = bits_get(b, 6), n = albums + bits_get(b, 6);
    for (uint32_t i = 0; i < n; i++) {
        LoudnessInfo e;
        if (!read_loudness_info(b, version, &e)) return false;
        if (i >= albums && e.id != NONE && s->n_info < MAX_LOUDNESS) s->info[s->n_info++] = e;
    }
    return version || read_extensions(b, 4, 1, read_loudness, s);
}

/* Of the stream after a set, or without one for id 0. */
static bool find_loudness(const Setup *s, uint32_t id, float *lufs)
{
    const uint8_t order[6][2] = { { (uint8_t)id, 0 }, { (uint8_t)id, DOWNMIX_ANY }, { SET_ANY, 0 },
                                  { 0, 0 }, { SET_ANY, DOWNMIX_ANY }, { 0, DOWNMIX_ANY } };
    for (int t = 0; t < 6; t++)
        for (int i = 0; i < s->n_info; i++) {
            const LoudnessInfo *e = &s->info[i];
            if (e->score && e->id == order[t][0] && e->downmix == order[t][1]) {
                *lufs = -57.75f + 0.25f * e->loudness;
                return true;
            }
        }
    return false;
}

static bool find_peak(const Setup *s, const DrcSet *set, float *peak)
{
    const uint8_t id[2] = { set->id, SET_ANY };
    for (int t = 0; t < 4; t++)
        for (int i = 0; i < s->n_info; i++) {
            const LoudnessInfo *e = &s->info[i];
            if (e->peak[t & 1] && e->id == id[t >> 1] && !e->downmix) {
                *peak = 20.0f - e->peak[t & 1] / 32.0f;
                return true;
            }
        }
    *peak = set->peak;
    return set->peak_known;
}

/* ---- choice of sets ---- */

static bool set_works(const Setup *s, const DrcSet *set, uint32_t frame)
{
    const Coefficients *c = &s->coef[0];
    int same_id = 0;
    for (int i = 0; i < s->n_sets; i++) same_id += s->set[i].id == set->id;
    if (same_id != 1 || set->location != LOCATION_STREAM || set->needs_eq || (c->frame && c->frame != frame)
        || c->n_sequences > DRC_MAX_SEQUENCES) return false;
    for (int i = 0; i < c->n_sequences; i++)
        if (!c->seq[i].known) return false;
    for (int i = 0; i < set->n_uses; i++) {
        uint32_t g = set->use[i].gain_set;
        if (g >= MAX_GAIN_SETS || s->bands[LOCATION_STREAM][g] != 1
            || c->gain_set[g].sequence >= c->n_sequences) return false;
    }
    return true;
}

static void drop_unusable(Setup *s, uint32_t frame)
{
    uint32_t good = 0;
    int kept = 0;
    for (int i = 0; i < s->n_sets; i++) good |= (uint32_t)set_works(s, &s->set[i], frame) << i;
    for (int i = 0; i < s->n_sets; i++)
        if (good & BIT(i)) s->set[kept++] = s->set[i];
    s->n_sets = (uint8_t)kept;
}

static const DrcSet *find_set(const Setup *s, uint32_t id)
{
    for (int i = 0; i < s->n_sets; i++)
        if (s->set[i].id == id) return &s->set[i];
    return NULL;
}

typedef struct {
    float target;               /* LUFS, 0 for no normalization */
    float cut, boost;           /* 0..1 */
    float max_peak;             /* dB */
    uint8_t effect;
} Wish;

static bool in_range(const DrcSet *set, float target)
{
    return target == 0.0f || (set->lower < target && target <= set->upper);
}

/* Those of a bit mask with the smallest value times sign. */
static uint32_t smallest(uint32_t mask, const float *value, float sign, float tolerance)
{
    float best = FLT_MAX;
    uint32_t kept = 0;
    for (int i = 0; i <= DRC_MAX_SETS; i++)
        if (mask & BIT(i)) best = fminf(best, sign * value[i]);
    for (int i = 0; i <= DRC_MAX_SETS; i++)
        if (mask & BIT(i) && sign * value[i] <= best + tolerance) kept |= BIT(i);
    return kept;
}

static uint32_t prefer(uint32_t mask, uint32_t some)
{
    return mask & some ? mask & some : mask;
}

/* Candidates are the sets by their index and, behind them, no compression. Returns the
 * chosen set or NULL, and its normalization gain in dB. */
static const DrcSet *choose_set(const Setup *s, const Wish *w, float *norm)
{
    /* What stands in for the wanted effect, in this order. */
    static const uint8_t effects[6][6] = {
        [EFFECT_NIGHT]     = { EFFECT_NIGHT, EFFECT_GENERAL, EFFECT_NOISY, EFFECT_LIMITED, EFFECT_LOW_LEVEL, EFFECT_DIALOG },
        [EFFECT_NOISY]     = { EFFECT_NOISY, EFFECT_GENERAL, EFFECT_NIGHT, EFFECT_LIMITED, EFFECT_LOW_LEVEL, EFFECT_DIALOG },
        [EFFECT_LIMITED]   = { EFFECT_LIMITED, EFFECT_GENERAL, EFFECT_NIGHT, EFFECT_NOISY, EFFECT_LOW_LEVEL, EFFECT_DIALOG },
        [EFFECT_LOW_LEVEL] = { EFFECT_LOW_LEVEL, EFFECT_GENERAL, EFFECT_NOISY, EFFECT_NIGHT, EFFECT_LIMITED, EFFECT_DIALOG },
        [EFFECT_DIALOG]    = { EFFECT_DIALOG, EFFECT_GENERAL, EFFECT_NIGHT, EFFECT_NOISY, EFFECT_LIMITED, EFFECT_LOW_LEVEL },
        [EFFECT_GENERAL]   = { EFFECT_GENERAL, EFFECT_NIGHT, EFFECT_NOISY, EFFECT_LIMITED, EFFECT_LOW_LEVEL, EFFECT_DIALOG }
    };
    const DrcSet no_set = { .depends = NONE, .for_base = true };
    const int none = s->n_sets;
    float gain[DRC_MAX_SETS + 1], peak[DRC_MAX_SETS + 1], bits[DRC_MAX_SETS + 1], upper[DRC_MAX_SETS + 1];
    float id[DRC_MAX_SETS + 1];
    uint32_t effect[DRC_MAX_SETS + 1];
    uint32_t by_peak = 0, by_range = 0, chosen = 0, base = 0, fitting = 0, good = 0;

    for (int i = w->cut + w->boost > 0.0f ? 0 : none; i <= none; i++) {
        const DrcSet *set = i < none ? &s->set[i] : &no_set, *needed = find_set(s, set->depends);
        const uint32_t e = set->effect;
        float lufs;
        if (i < none && (!e || e == BIT(EFFECT_FADE) || e == BIT(EFFECT_DUCK_OTHER) || e == BIT(EFFECT_DUCK_SELF)
                         || set->dependent || !(set->for_base || set->for_any)
                         || (set->depends != NONE && !needed))) continue;
        effect[i] = e | (needed ? needed->effect : 0u);
        id[i] = set->id;
        upper[i] = set->upper;
        bits[i] = (float)faac_popcount32(e & ~BIT(EFFECT_GENERAL));
        gain[i] = w->target != 0.0f && find_loudness(s, set->id, &lufs) ? w->target - lufs : 0.0f;
        bool known = find_peak(s, set, &peak[i]);
        peak[i] += gain[i];
        if (set->for_base) base |= BIT(i);
        if (set->ranged && in_range(set, w->target)) fitting |= BIT(i);
        if (known || !set->ranged) {
            by_peak |= BIT(i);
            if (peak[i] <= w->max_peak) chosen |= BIT(i);
        } else if (fitting & BIT(i)) {
            by_range |= BIT(i);
            peak[i] = w->target != 0.0f ? w->target - set->upper : 0.0f;
        }
    }
    chosen |= by_range;
    if (!chosen) chosen = by_peak & fitting;
    if (!chosen) {
        chosen = smallest(by_peak, peak, 1.0f, 1.0f);
        for (int i = 0; i <= none; i++) {
            if (!(chosen & BIT(i))) continue;
            float less = fminf(peak[i] - w->max_peak, MAX_DEVIATION);
            gain[i] -= less;
            peak[i] -= less;
        }
    }

    for (int k = 0; k < 6 && !good; k++)
        for (int i = 0; i <= none; i++)
            if (chosen & BIT(i) && effect[i] & BIT(effects[w->effect][k])) good |= BIT(i);
    chosen = prefer(chosen, good);

    if (chosen & (chosen - 1)) {
        for (int i = 0; i <= none; i++)
            if (chosen & BIT(i) && peak[i] > 0.0f) chosen &= ~BIT(i);
        chosen = smallest(prefer(chosen, base), bits, 1.0f, 0.0f);
        chosen = smallest(prefer(prefer(chosen, by_peak), fitting), upper, 1.0f, 0.0f);
        chosen = smallest(chosen, peak, -1.0f, 0.0f);
        chosen = smallest(chosen, id, -1.0f, 0.0f);
    }
    for (int i = 0; i < none; i++)
        if (chosen & BIT(i)) { *norm = gain[i]; return &s->set[i]; }
    *norm = gain[none] - fminf(fmaxf(peak[none] - w->max_peak, 0.0f), MAX_DEVIATION);
    return NULL;
}

/* ---- characteristics ---- */

static bool find_curve(const Coefficients *c, uint32_t number, int right, DrcCurve *curve)
{
    static const uint8_t sigmoid[6][3] = { /* ratio, exponents */
        { 0, 9, 12 }, { 4, 9, 12 }, { 8, 9, 12 }, { 12, 9, 10 }, { 16, 6, 8 }, { 20, 5, 6 }
    };
    static const struct { uint8_t n, step[4]; int8_t gain[4]; } nodes[8] = {
        { 2, { 10, 12 }, { 0, 12 } }, { 1, { 12 }, { 12 } }, { 2, { 10, 24 }, { 0, 24 } },
        { 1, { 24 }, { 24 } }, { 1, { 19 }, { 30 } },
        { 4, { 10, 10, 20, 10 }, { 0, -10, -48, -68 } }, { 4, { 5, 10, 20, 10 }, { 0, -10, -48, -68 } },
        { 3, { 10, 30, 20 }, { 0, -30, -70 } }
    };
    if (!(number & STANDARD)) {
        if (!number) return false;
        *curve = c->custom[right][number - 1];
        return curve->kind != DRC_CURVE_NONE;
    }
    number -= STANDARD + 1;
    if (number < 6) {
        curve->kind = DRC_CURVE_SIGMOID;
        curve->u.sigmoid.limit = 32;
        curve->u.sigmoid.ratio = sigmoid[number][0];
        curve->u.sigmoid.exponent = sigmoid[number][1 + right];
        curve->u.sigmoid.sign = right ? -1 : 1;
        return true;
    }
    number -= 6;
    if (number > 4) return false;
    if (right) number = number == 0 ? 5 : number == 2 ? 7 : 6;
    curve->kind = DRC_CURVE_NODES;
    memcpy(&curve->u.nodes, &nodes[number], sizeof(curve->u.nodes));
    return true;
}

/* The sign of the gains, 0 when the curve is flat. */
static int curve_sign(const DrcCurve *c)
{
    if (c->kind == DRC_CURVE_SIGMOID) return c->u.sigmoid.limit ? (c->u.sigmoid.ratio ? c->u.sigmoid.sign : 0) : 0;
    int last = c->kind == DRC_CURVE_NODES ? c->u.nodes.gain[c->u.nodes.n - 1] : 0;
    return (last > 0) - (last < 0);
}

/* A sigmoid is x / (1 + (x / limit)^e)^(1/e), x being the distance times the ratio. */
static float curve_gain(const DrcCurve *c, float distance)
{
    if (c->kind == DRC_CURVE_SIGMOID) {
        float x = 0.05f * c->u.sigmoid.ratio * distance, limit = c->u.sigmoid.limit;
        float low = fminf(x, limit), high = fmaxf(x, limit), e = c->u.sigmoid.exponent;
        if (c->u.sigmoid.exponent) low = high > 0.0f ? low * powf(1.0f + powf(low / high, e), -1.0f / e) : 0.0f;
        else low = x;
        return c->u.sigmoid.sign * low;
    }
    float before = 0.0f;
    for (int i = 0; i < c->u.nodes.n; i++) {
        float step = c->u.nodes.step[i], after = 0.5f * c->u.nodes.gain[i];
        if (distance <= step) return before + (after - before) * distance / step;
        distance -= step;
        before = after;
    }
    return before;
}

static float curve_distance(const DrcCurve *c, float gain)
{
    if (c->kind == DRC_CURVE_SIGMOID) {
        float x = fabsf(gain), e = c->u.sigmoid.exponent;
        if (c->u.sigmoid.exponent)
            x *= powf(fmaxf(1.0f - powf(fminf(x / c->u.sigmoid.limit, 1.0f), e), 1e-6f), -1.0f / e);
        return x / (0.05f * c->u.sigmoid.ratio);
    }
    float distance = 0.0f, before = 0.0f;
    for (int i = 0; i < c->u.nodes.n; i++) {
        float step = c->u.nodes.step[i], after = 0.5f * c->u.nodes.gain[i];
        if (before != after && (gain - before) * (gain - after) <= 0.0f)
            return distance + step * (gain - before) / (after - before);
        distance += step;
        before = after;
    }
    return distance;
}

/* ---- setup ---- */

static void set_curves(const Coefficients *c, const GainSet *g, const GainUse *use, DrcGroup *group)
{
    DrcCurve from[2] = { { .kind = DRC_CURVE_NONE }, { .kind = DRC_CURVE_NONE } };
    int falls[2];
    for (int side = 0; side < 2; side++) {
        find_curve(c, g->curve[side], side, &from[side]);
        falls[side] = side ? -curve_sign(&from[side]) : curve_sign(&from[side]);
    }
    if (falls[0] * falls[1] < 0) return;
    for (int side = 0; side < 2; side++) {
        int negative = falls[side] < 0 ? !side : side;
        if (!falls[side] || !find_curve(c, use->target[side], side, &group->to[negative])) continue;
        group->from[negative] = from[side];
    }
}

static void use_set(Setup *s, const DrcSet *set, const Wish *w, float norm)
{
    const Coefficients *c = &s->coef[0];
    const uint32_t e = set->effect;
    const bool user = !(e & EFFECT_DUCK) && e != BIT(EFFECT_FADE) && e != BIT(EFFECT_CLIPPING);
    DrcGroup *group_of[DRC_MAX_CHANNELS];

#ifdef FAAD_STATS
    s->chosen[s->n_chosen++] = set->id;
#endif
    for (int ch = 0; ch < (set->broadcast ? 1 : s->base_channels); ch++) {
        if (set->use_of[ch] == NONE) continue;
        int same = 0;
        while (set->use_of[same] != set->use_of[ch] || set->duck[same] != set->duck[ch]) same++;
        if (same == ch) {
            const GainUse *use = &set->use[set->use_of[ch]];
            const GainSet *g = &c->gain_set[use->gain_set];
            DrcGroup *new = group_of[ch] = &s->group[s->n_groups++];
            uint8_t *queue = &s->queue_of[g->sequence];
            if (*queue == NONE) *queue = s->n_queues++;
            new->queue = *queue;
            new->step = c->seq[g->sequence].step;
            new->linear = c->seq[g->sequence].linear;
            new->scale[0] = (user ? w->boost : 1.0f) * use->amplification * set->duck[ch] / 64.0f;
            new->scale[1] = (user ? w->cut : 1.0f) * use->attenuation * set->duck[ch] / 64.0f;
            new->offset = use->offset / 24.0f;
            if (e == BIT(EFFECT_CLIPPING) && set->peak_known) {
                new->ceiling = true;
                new->offset += fmaxf(0.0f, -set->peak - norm) / 6.0f;
            }
            new->offset = exp2f(new->offset);
            if (user) set_curves(c, g, use, new);
        }
        group_of[same]->channels |= (uint8_t)(set->broadcast ? 0xff : BIT(ch));
    }
}

static void choose_sets(Setup *s, const Wish *w, float *norm)
{
    const DrcSet *chosen = choose_set(s, w, norm), *outer = NULL;
    for (int i = 0; i < s->n_sets; i++) {
        const DrcSet *set = &s->set[i];
        if ((set->effect & EFFECT_DUCK && set->for_base)
            || (!outer && set->effect == BIT(EFFECT_FADE) && set->for_any)) outer = set;
    }
    if (outer && outer != chosen) use_set(s, outer, w, *norm);
    if (!chosen) return;
    if (chosen->depends != NONE) use_set(s, find_set(s, chosen->depends), w, *norm);
    use_set(s, chosen, w, *norm);
}

static bool read_payload(Setup *s, BitReader b, uint32_t offset, uint32_t bits, Reader *read)
{
    const uint32_t position = bits_get_consumed(&b) - offset;
    b.byte_pos = b.bit_pos = 0;
    bits_skip(&b, position);
    return !bits || read_part(b, bits, read, s, 0);
}

faad_status usac_drc_open(faad_decoder *dec, const UsacConfig *cfg, const BitReader *end,
                          float norm_before, UsacDrc **out)
{
    static const uint8_t effects[FAAD_DRC_EFFECT_DIALOG + 1] = {
        [FAAD_DRC_EFFECT_GENERAL] = EFFECT_GENERAL, [FAAD_DRC_EFFECT_NIGHT] = EFFECT_NIGHT,
        [FAAD_DRC_EFFECT_NOISY] = EFFECT_NOISY, [FAAD_DRC_EFFECT_LIMITED] = EFFECT_LIMITED,
        [FAAD_DRC_EFFECT_LOW_LEVEL] = EFFECT_LOW_LEVEL, [FAAD_DRC_EFFECT_DIALOG] = EFFECT_DIALOG
    };
    Setup *s = NULL;
    UsacDrc *d = NULL;
    float norm = 0.0f;
    const Wish wish = {
        .target = dec->config.drc_target_level, .cut = dec->config.drc_cut / 127.0f,
        .boost = dec->config.drc_boost / 127.0f, .effect = effects[dec->config.drc_effect],
        .max_peak = dec->config.output_format == FAAD_OUTPUT_FLOAT ? 0.0f : 6.0f
    };

    if (!cfg->drc_bits && !cfg->loudness_bits && (norm_before == 0.0f || norm_before == 1.0f)) return FAAD_OK;
    if (faad_alloc_optional(dec, (void **)&s, sizeof(*s)) != FAAD_OK) return FAAD_ERR_NO_MEMORY;
    s->rate = cfg->output_rate;
    s->base_channels = cfg->channels;
    memset(s->queue_of, NONE, sizeof(s->queue_of));
    if (!read_payload(s, *end, cfg->drc_offset, cfg->drc_bits, read_config)) s->n_sets = 0;
    if (!read_payload(s, *end, cfg->loudness_offset, cfg->loudness_bits, read_loudness)) s->n_info = 0;
    drop_unusable(s, cfg->output_lines);
    if (wish.target != 0.0f || wish.cut + wish.boost > 0.0f) choose_sets(s, &wish, &norm);

    const uint32_t delay = cfg->output_lines != cfg->core_lines ? DRC_SBR_DELAY : 0;
    size_t groups = s->n_groups * sizeof(DrcGroup), size = offsetof(UsacDrc, group) + groups;
    uint16_t room[DRC_MAX_SEQUENCES] = { 0 };
    for (int i = 0; i < DRC_MAX_SEQUENCES; i++) {
        if (s->queue_of[i] == NONE) continue;
        /* Two frames and the delay, a few off the grid of time steps, the last one before. */
        uint32_t n = (2u * cfg->output_lines + delay) / s->coef[0].seq[i].step + 8;
        room[s->queue_of[i]] = (uint16_t)(n < 4 * DRC_MAX_NODES ? n : 4 * DRC_MAX_NODES);
        size += room[s->queue_of[i]] * sizeof(DrcNode);
    }
    if (faad_alloc_optional(dec, (void **)&d, size) == FAAD_OK) {
        d->size = size;
        d->frame = cfg->output_lines;
        d->delay = (uint16_t)delay;
        d->n_sequences = s->coef[0].n_sequences;
        d->n_queues = s->n_queues;
        d->n_groups = s->n_groups;
        d->loudness_known = find_loudness(s, 0, &d->loudness);
#ifdef FAAD_STATS
        d->n_sets = s->n_sets;
        d->n_chosen = s->n_chosen;
        memcpy(d->chosen, s->chosen, sizeof(d->chosen));
#endif
        d->norm = powf(10.0f, norm / 20.0f);
        d->norm_before = norm_before != 0.0f ? norm_before : d->norm;
        memcpy(d->seq, s->coef[0].seq, sizeof(d->seq));
        memcpy(d->queue_of, s->queue_of, sizeof(d->queue_of));
        memcpy(d->group, s->group, groups);
        DrcNode *node = (DrcNode *)(d->group + s->n_groups);
        for (int i = 0; i < s->n_queues; node += room[i++]) {
            d->queue[i].node = node;
            d->queue[i].room = room[i];
        }
        usac_drc_flush(d);
        *out = d;
    }
    FreeMemory(s);
    dec->allocated_bytes -= sizeof(*s);
    return d ? FAAD_OK : FAAD_ERR_NO_MEMORY;
}

void usac_drc_close(faad_decoder *dec, UsacDrc *d)
{
    if (!d) return;
    dec->allocated_bytes -= d->size;
    FreeMemory(d);
}

/* 0 dB up to the last sample before the first frame. */
void usac_drc_flush(UsacDrc *d)
{
    for (int i = 0; i < d->n_queues; i++) {
        d->queue[i].n = 2;
        d->queue[i].node[0] = (DrcNode){ 0, (int16_t)(-2 * d->frame), SLOPE_ZERO };
        d->queue[i].node[1] = (DrcNode){ 0, (int16_t)(d->frame - 1), SLOPE_ZERO };
    }
}

/* ---- gains ---- */

/* Frame-relative times count from here. */
static int time_origin(const DrcSequence *s)
{
    return s->aligned ? -s->step + (s->step - 1) / 2 : -1;
}

/* In the bit stream gains are multiples of 1/8 dB. */
#define GAIN_CODE 32

static int read_first_gain(BitReader *b, uint32_t profile)
{
    if (profile == PROFILE_REGULAR) {
        int sign = usac_flag(b) ? -GAIN_CODE : GAIN_CODE;
        return sign * (int)bits_get(b, 8);
    }
    return usac_flag(b) ? -GAIN_CODE * ((int)bits_get(b, profile == PROFILE_FADING ? 10 : 8) + 1) : 0;
}

/* Reads a sequence's nodes in the order of their times. Returns how many there are, 0
 * for invalid data. */
static int read_nodes(BitReader *b, const DrcSequence *s, int frame, DrcNode node[DRC_MAX_NODES])
{
    const int origin = time_origin(s);
    int16_t time[DRC_MAX_NODES];
    int n = 1, placed = 0, t = origin;

    node[0] = (DrcNode){ 0, (int16_t)(frame + origin), SLOPE_ZERO };
    if (s->profile == PROFILE_CONSTANT) return 1;
    if (!usac_flag(b)) {
        node[0].gain = (int16_t)read_first_gain(b, s->profile);
        return 1;
    }
    while (!usac_flag(b))
        if (++n > DRC_MAX_NODES) return 0;
    for (int i = 0; i < n; i++)
        node[i].slope = (uint8_t)(s->linear ? SLOPE_ZERO : read_code(b, slope_codes, 15));

    bool frame_end = s->full_frame || usac_flag(b);
    uint32_t wide = 0;
    while (((uint32_t)s->step << wide) < 2u * (uint32_t)frame) wide++;
    for (int i = frame_end; i < n; i++) {
        uint32_t size = bits_get(b, 2);
        uint32_t steps = size == 0 ? 1 : size == 1 ? 2 + bits_get(b, 2)
            : size == 2 ? 6 + bits_get(b, 3) : 14 + bits_get(b, wide);
        t += (int)(steps * s->step);
        if (t >= 2 * frame) return 0;
        if (frame_end && t > frame + origin) {
            time[placed++] = (int16_t)(frame + origin);
            frame_end = false;
        }
        time[placed++] = (int16_t)t;
    }
    if (frame_end) time[placed] = (int16_t)(frame + origin);

    /* Nodes past the frame belong to the one before, and come first. */
    for (int late = 1, k = 0; late >= 0; late--)
        for (int i = 0; i < n; i++)
            if ((time[i] >= frame) == late) node[k++].time = (int16_t)(time[i] - 2 * frame * late);

    bool clipping = s->profile == PROFILE_CLIPPING;
    int gain = read_first_gain(b, s->profile);
    node[0].gain = (int16_t)gain;
    for (int i = 1; i < n; i++) {
        gain += GAIN_CODE * (clipping ? (int)read_code(b, clip_delta_codes, 49) - 32 : (int)read_code(b, delta_codes, 25) - 16);
        gain = gain < INT16_MIN ? INT16_MIN : gain > INT16_MAX ? INT16_MAX : gain;
        node[i].gain = (int16_t)gain;
    }
    return n;
}

static void append(DrcQueue *q, const DrcNode *node)
{
    if (q->n < q->room && node->time > q->node[q->n - 1].time) q->node[q->n++] = *node;
}

static bool read_gains(UsacDrc *d, BitReader b, uint32_t payload_bits)
{
    const uint32_t end = bits_get_consumed(&b) + payload_bits;
    for (int i = 0; i < d->n_sequences; i++) {
        DrcNode node[DRC_MAX_NODES];
        int n = read_nodes(&b, &d->seq[i], d->frame, node);
        if (!n || b.overread) return false;
        for (int k = 0; k < n && d->queue_of[i] != DRC_UNUSED; k++) append(&d->queue[d->queue_of[i]], &node[k]);
    }
    return read_extensions(&b, 3, 0, NULL, NULL) && !b.overread && bits_get_consumed(&b) <= end;
}

void usac_drc_frame(UsacDrc *d, const BitReader *payload, uint32_t bits)
{
    const int from = -d->frame - d->delay;

    d->present = bits != 0;
    if (!d->n_queues) return;
    for (int i = 0; i < d->n_queues; i++) {
        DrcQueue *q = &d->queue[i];
        int passed = 0;
        for (int k = 0; k < q->n; k++) {
            int time = q->node[k].time - d->frame;
            q->node[k].time = (int16_t)(time < 2 * from ? 2 * from : time);
            if (time < from) passed = k;
        }
        q->n = q->kept = (uint16_t)(q->n - passed);
        memmove(q->node, q->node + passed, q->n * sizeof(q->node[0]));
    }
    if (bits && read_gains(d, *payload, bits)) return;
    for (int i = 0; i < d->n_sequences; i++) {
        if (d->queue_of[i] == DRC_UNUSED) continue;
        DrcQueue *q = &d->queue[d->queue_of[i]];
        q->n = q->kept;
        int gain = q->node[q->n - 1].gain;
        append(q, &(DrcNode){ (int16_t)(gain * (gain > 0 ? 90 : 98) / 100),
                              (int16_t)(d->frame + time_origin(&d->seq[i])), SLOPE_ZERO });
    }
}

typedef struct {
    float gain, slope;          /* linear, per sample */
} Point;

static Point convert(const DrcGroup *g, const DrcNode *node)
{
    const float gain = DRC_GAIN_UNIT * node->gain;
    const bool negative = gain < 0.0f;
    float ratio = g->scale[negative];
    if (g->to[negative].kind != DRC_CURVE_NONE && gain != 0.0f)
        ratio *= curve_gain(&g->to[negative], curve_distance(&g->from[negative], gain)) / gain;
    Point p;
    p.gain = exp2f(fminf(ratio * gain, 96.0f) / 6.0f);
    p.slope = p.gain * ratio * slopes[node->slope] * 0.115524530f / g->step; /* ln 2 / 6 */
    p.gain *= g->offset;
    if (g->ceiling && p.gain >= 1.0f) p = (Point){ 1.0f, 0.0f };
    return p;
}

/* Multiplies the samples from x on by a polynomial of x that must not go below 0. */
static void multiply(float * restrict pcm, int n, int x, const float c[4])
{
    const float c0 = c[0], c1 = c[1], c2 = c[2], c3 = c[3];
    for (int i = 0; i < n; i++) {
        float t = (float)(x + i), gain = c0 + t * (c1 + t * (c2 + t * c3));
        pcm[i] *= gain > 0.0f ? gain : 0.0f;
    }
}

typedef struct {
    float *pcm;                 /* the frame's channels, one after the other */
    int frame, channels;
    uint32_t mask;
} Target;

static void multiply_channels(const Target *t, int from, int to, int x, const float c[4])
{
    for (int ch = 0; ch < t->channels && from < to; ch++)
        if (t->mask & BIT(ch)) multiply(t->pcm + ch * t->frame + from, to - from, x, c);
}

/* Applies the part from sample pos up to end of a segment that goes from a at sample
 * at to b, d samples later. */
static void apply_segment(const Target *t, int pos, int end, int at, Point a, Point b, int d, bool linear)
{
    const float rise = b.gain - a.gain, len = (float)d;
    float first[4] = { a.gain, a.slope }, second[4] = { b.gain, b.slope };
    int split = d; /* first counts from a, second from b */

    if (linear) first[1] = rise / len;
    else {
        /* What is left of the rise after a line of the flatter slope. */
        const bool parabola_first = fabsf(a.slope) > fabsf(b.slope);
        float curved = -1.0f, turn = b.slope - a.slope;
        if (fabsf(a.slope) != fabsf(b.slope))
            curved = parabola_first ? 2.0f * (b.slope * len - rise) / turn : 2.0f * (rise - a.slope * len) / turn;
        if (curved > -0.5f && curved < len - 0.5f) {
            int samples = (int)lrintf(curved);
            split = parabola_first ? samples : d - samples;
            if (samples) (parabola_first ? first : second)[2] = 0.5f * turn / curved;
        } else {
            first[2] = (3.0f * rise / len - 2.0f * a.slope - b.slope) / len;
            first[3] = (a.slope + b.slope - 2.0f * rise / len) / (len * len);
        }
    }
    split = split == d || at + split > end ? end : at + split < pos ? pos : at + split;
    multiply_channels(t, pos, split, pos - at, first);
    multiply_channels(t, split, end, split - at - d, second);
}

#ifdef FAAD_STATS
static void count_gain(float gain)
{
    if (g_faadStats.drcMax == 0.0f) g_faadStats.drcMin = g_faadStats.drcMax = gain;
    g_faadStats.drcMin = fminf(g_faadStats.drcMin, gain);
    g_faadStats.drcMax = fmaxf(g_faadStats.drcMax, gain);
}
#endif

/* Tells whether some gains are above 1. */
static bool apply_group(const DrcGroup *g, const DrcQueue *q, const Target *t, int start)
{
    Point a = convert(g, &q->node[0]);
    bool above = a.gain > 1.0f;
    for (int i = 1, pos = 0; pos < t->frame; i++) {
        int at = q->node[i - 1].time - start, next = t->frame;
        Point b = { a.gain, 0.0f };
        if (i < q->n) {
            next = q->node[i].time - start;
            b = convert(g, &q->node[i]);
        } else a.slope = 0.0f;
        above |= b.gain > 1.0f;
#ifdef FAAD_STATS
        count_gain(a.gain);
        count_gain(b.gain);
#endif
        int end = next < t->frame ? next + 1 : t->frame;
        apply_segment(t, pos, end, at, a, b, next - at, g->linear);
        pos = end;
        a = b;
    }
    return above;
}

void usac_drc_apply(faad_decoder *dec)
{
    UsacDrc *d = dec->usac->drc;
    Target t = { dec->pcm, d->frame, dec->usac->cfg.channels, 0 };
    const bool level = d->norm != 1.0f || d->norm_before != 1.0f;

    d->applied = d->n_groups || level;
    d->limit = d->norm > 1.0f || d->norm_before > 1.0f;
    for (int i = 0; i < d->n_groups; i++) {
        t.mask = d->group[i].channels;
        d->limit |= apply_group(&d->group[i], &d->queue[d->group[i].queue], &t, -d->frame - d->delay);
    }
    if (level) {
        const float ramp[4] = { d->norm_before, (d->norm - d->norm_before) / (float)d->frame };
        t.mask = 0xff;
        multiply_channels(&t, 0, d->frame, 1, ramp);
        d->norm_before = d->norm;
    }
}
#endif
