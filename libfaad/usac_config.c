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

/* USAC stream configuration and extension element headers. */
#include <stddef.h>
#include <string.h>
#include "usac_core.h"

#ifndef FAAD_DISABLE_USAC
#define EXT_LOUDNESS 2 /* configuration extension type */

bool usac_flag(BitReader *bs)
{
    return bits_get(bs, 1) != 0;
}

uint32_t usac_escaped(BitReader *bs, uint32_t n1, uint32_t n2, uint32_t n3)
{
    uint32_t v = bits_get(bs, n1);

    if (v == (1u << n1) - 1) {
        uint32_t more = bits_get(bs, n2);
        v += more;
        if (more == (1u << n2) - 1)
            v += bits_get(bs, n3);
    }
    return v;
}

static uint32_t escaped16(BitReader *bs)
{
    return usac_escaped(bs, 4, 8, 16);
}

static UsacStatus parse_rates(BitReader *bs, UsacConfig *cfg)
{
    /* in units of 25 Hz, which fits all of them in 16 bits */
    static const uint16_t rates[31] = {
        3840, 3528, 2560, 1920, 1764, 1280, 960, 882, 640, 480, 441, 320, 294, 0, 0,
        2304, 2048, 1600, 1536, 1366, 1152, 1024, 800, 768, 683, 576, 512, 384, 0, 0, 0
    };
    /* lowest rate using the band tables of each AAC rate index */
    static const uint32_t lower[11] = {
        92017, 75132, 55426, 46009, 37566, 27713, 23004, 18783, 13856, 11502, 9391
    };
    /* by frame-length index: output lines, core rate in eighths */
    static const uint16_t output_lines[5] = {768, 1024, 2048, 2048, 4096};
    static const uint8_t eighths[5] = {8, 8, 3, 4, 2};
    uint32_t index = bits_get(bs, 5), layout, scaled;

    cfg->output_rate = index == 31 ? bits_get(bs, 24) : rates[index] * 25u;
    layout = bits_get(bs, 3);
    if (layout > 4)
        return USAC_ERR_DATA;
    cfg->output_lines = output_lines[layout];
    cfg->core_lines = layout & 1 || layout == 4 ? 1024 : 768;
    cfg->core_rate = cfg->output_rate * eighths[layout] / 8;
    if (cfg->core_rate == 0)
        return USAC_ERR_DATA;

    /* both sides times 3, so that 4/3 stays exact */
    scaled = cfg->core_rate * (cfg->core_lines == 768 ? 4 : 3);
    while (cfg->rate_index < 11 && scaled < 3 * lower[cfg->rate_index])
        cfg->rate_index++;
    return USAC_OK;
}

static UsacStatus parse_channels(BitReader *bs, UsacConfig *cfg)
{
    static const uint8_t counts[14] = {0, 1, 2, 3, 4, 5, 6, 8, 2, 3, 4, 7, 8, 24};
    uint32_t layout = bits_get(bs, 5), n;

    if (layout > 13)
        return USAC_ERR_DATA;
    n = counts[layout];
    if (layout == 0) {
        n = usac_escaped(bs, 5, 8, 16);
        if (n > 255)
            return USAC_ERR_UNSUPPORTED;
        if (n == 0)
            return USAC_ERR_DATA;
        bits_skip(bs, 5 * n);
    }
    cfg->layout = (uint8_t)layout;
    cfg->channels = (uint8_t)n;
    return USAC_OK;
}

/* A run of fields; values are 0 or 1 for the bool members among them. */
typedef struct {
    uint8_t offset, bits;
} Field;
#define FIELD(member, bits) {offsetof(UsacElement, member), bits}

static void parse_fields(BitReader *bs, UsacElement *el, const Field *f, int n)
{
    for (; n > 0; n--, f++)
        ((uint8_t *)el)[f->offset] = (uint8_t)bits_get(bs, f->bits);
}

static void parse_sbr(BitReader *bs, UsacElement *el)
{
    static const Field fields[] = {
        FIELD(sbr_harmonic, 1), FIELD(sbr_inter_tes, 1), FIELD(sbr_pvc, 1),
        FIELD(sbr_start, 4), FIELD(sbr_stop, 4),
        FIELD(sbr_scale, 2), FIELD(sbr_alter, 1), FIELD(sbr_noise, 2),
        FIELD(sbr_lim_bands, 2), FIELD(sbr_lim_gains, 2), FIELD(sbr_interpol, 1), FIELD(sbr_smooth, 1)
    };
    bool extra1, extra2;

    parse_fields(bs, el, fields, 5);
    extra1 = usac_flag(bs);
    extra2 = usac_flag(bs);
    el->sbr_scale = el->sbr_noise = el->sbr_lim_bands = el->sbr_lim_gains = 2;
    el->sbr_alter = el->sbr_interpol = el->sbr_smooth = 1;
    if (extra1)
        parse_fields(bs, el, fields + 5, 3);
    if (extra2)
        parse_fields(bs, el, fields + 8, 4);
}

static UsacStatus parse_parametric_stereo(BitReader *bs, UsacElement *el)
{
    static const uint8_t bands[8] = {0, 28, 20, 14, 10, 7, 5, 4};
    static const Field fields[] = {
        FIELD(mps_bands, 3), FIELD(mps_gain, 3), FIELD(mps_temp_shape, 2), FIELD(mps_decorr, 2),
        FIELD(mps_high_rate, 1), FIELD(mps_phase, 1), FIELD(mps_phase_bands, 5),
        FIELD(mps_res_bands, 5), FIELD(mps_pseudo_lr, 1)
    };

    parse_fields(bs, el, fields, 6);
    if (usac_flag(bs)) {
        parse_fields(bs, el, fields + 6, 1);
        el->mps_phase_bands++;
    }
    if (el->stereo_mode > 1)
        parse_fields(bs, el, fields + 7, 2);
    if (el->mps_temp_shape == 2)
        el->mps_env_quant = usac_flag(bs);
    el->mps_bands = bands[el->mps_bands];
    return el->mps_bands && el->mps_decorr < 3 ? USAC_OK : USAC_ERR_DATA;
}

#ifndef FAAD_DISABLE_UNIDRC
static void note_payload(BitReader bs, uint32_t bytes, UsacConfig *cfg, uint32_t *offset, uint32_t *bits)
{
    *offset = bits_get_consumed(&bs);
    *bits = 8 * bytes;
    for (; bytes && !bs.overread; bytes--)
        cfg->metadata_check = (cfg->metadata_check ^ bits_get(&bs, 8)) * 16777619u + 1;
}
#endif

static void parse_extension(BitReader *bs, UsacConfig *cfg, UsacElement *el)
{
    uint32_t len;

    el->ext_type = escaped16(bs);
    len = escaped16(bs);
    if (usac_flag(bs))
        el->ext_default_len = usac_escaped(bs, 8, 16, 0) + 1;
    el->ext_fragmented = usac_flag(bs);
#ifndef FAAD_DISABLE_UNIDRC
    if (el->ext_type == USAC_EXT_DRC) note_payload(*bs, len, cfg, &cfg->drc_offset, &cfg->drc_bits);
#else
    (void)cfg;
#endif
    bits_skip(bs, 8 * len);
}

static UsacStatus parse_element(BitReader *bs, UsacConfig *cfg, UsacElement *el)
{
    el->type = (uint8_t)bits_get(bs, 2);
    if (el->type == USAC_ELEM_EXT)
        parse_extension(bs, cfg, el);
    if (el->type >= USAC_ELEM_LFE)
        return USAC_OK;
    if (usac_flag(bs)) /* time warping */
        return USAC_ERR_UNSUPPORTED;
    el->noise_fill = usac_flag(bs);
    if (cfg->output_lines > 1024) {
        parse_sbr(bs, el);
        if (el->type == USAC_ELEM_PAIR) {
            el->stereo_mode = (uint8_t)bits_get(bs, 2);
            if (el->stereo_mode)
                return parse_parametric_stereo(bs, el);
        }
    }
    return USAC_OK;
}

UsacStatus usac_config_parse(BitReader *bs, UsacConfig *cfg)
{
    uint32_t n, i;
    UsacStatus err;

    memset(cfg, 0, sizeof *cfg);
    if ((err = parse_rates(bs, cfg)) != USAC_OK || (err = parse_channels(bs, cfg)) != USAC_OK)
        return err;
    n = escaped16(bs) + 1;
    if (n > USAC_MAX_ELEMENTS)
        return USAC_ERR_UNSUPPORTED;
    cfg->n_elements = (uint8_t)n;
    for (i = 0; i < n; i++)
        if ((err = parse_element(bs, cfg, &cfg->elem[i])) != USAC_OK)
            return err;
    if (usac_flag(bs))
        for (n = usac_escaped(bs, 2, 4, 8) + 1; n && !bs->overread; n--) {
#ifndef FAAD_DISABLE_UNIDRC
            uint32_t type = escaped16(bs), bytes = escaped16(bs);
            if (type == EXT_LOUDNESS)
                note_payload(*bs, bytes, cfg, &cfg->loudness_offset, &cfg->loudness_bits);
            bits_skip(bs, 8 * bytes);
#else
            escaped16(bs);
            bits_skip(bs, 8 * escaped16(bs));
#endif
        }
#ifndef FAAD_DISABLE_UNIDRC
    if (cfg->drc_bits) cfg->drc_offset = bits_get_consumed(bs) - cfg->drc_offset;
    if (cfg->loudness_bits) cfg->loudness_offset = bits_get_consumed(bs) - cfg->loudness_offset;
#endif
    return bs->overread ? USAC_ERR_DATA : USAC_OK;
}

uint32_t usac_extension_bits(BitReader *bs, const UsacElement *el, bool *whole)
{
    uint32_t len = el->ext_default_len;

    *whole = true;
    if (!usac_flag(bs))
        return 0;
    if (!usac_flag(bs)) {
        len = bits_get(bs, 8);
        if (len == 255)
            len += bits_get(bs, 16) - 2;
    }
    if (len && el->ext_fragmented)
        *whole = bits_get(bs, 2) == 3;
    return 8 * len;
}
#endif
