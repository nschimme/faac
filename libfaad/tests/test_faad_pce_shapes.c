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

/* The speaker layout a PCE in an AudioSpecificConfig describes, as the decoder
 * reports it before any frame is decoded. The shape check once failed only in
 * an optimized build with link-time optimization, so this runs through the
 * library the way it is built. A PCE inside a frame can also change how the
 * next elements are placed; no output slot may then be filled twice. */
#include <stdint.h>
#include <string.h>
#include "faad3.h"
#include "../../tests/ftest.h"

typedef struct {
    uint8_t data[128];
    uint32_t bits;
} bitwriter;

static void put(bitwriter *w, uint32_t value, uint32_t n)
{
    while (n--) {
        if (w->bits % 8 == 0) w->data[w->bits / 8] = 0;
        w->data[w->bits / 8] |= (uint8_t)(((value >> n) & 1u) << (7 - w->bits % 8));
        w->bits++;
    }
}

/* One element of a PCE list: is_cpe and its tag. */
typedef struct { uint8_t pair, tag; } element;

typedef struct {
    const char *name;
    uint8_t front, side, back, lfe;
    element elements[4];
    uint8_t lfe_tag;
    uint32_t channels, mask;
} shape;

static const shape shapes[] = {
    { "5.0 back",  2, 0, 1, 0, { {0,0}, {1,0}, {1,1} },          0, 5, 0x037 },
    { "5.1 back",  2, 0, 1, 1, { {0,0}, {1,0}, {1,1} },          0, 6, 0x03f },
    { "5.0 side",  2, 1, 0, 0, { {0,0}, {1,0}, {1,1} },          0, 5, 0x607 },
    { "5.1 side",  2, 1, 0, 1, { {0,0}, {1,0}, {1,1} },          0, 6, 0x60f },
    { "7.0 side and back", 2, 1, 1, 0, { {0,0}, {1,0}, {1,1}, {1,2} }, 0, 7, 0x637 },
    { "7.0 two back",      2, 0, 2, 0, { {0,0}, {1,0}, {1,2}, {1,1} }, 0, 7, 0x637 },
    { "7.1 side and back", 2, 1, 1, 1, { {0,0}, {1,0}, {1,1}, {1,2} }, 0, 8, 0x63f },
    { "7.1 two back",      2, 0, 2, 1, { {0,0}, {1,0}, {1,1}, {1,2} }, 0, 8, 0x63f },
    { "6.1 back",  2, 0, 2, 1, { {0,0}, {1,0}, {1,1}, {0,1} },   0, 7, 0x13f },
    { "6.1 without LFE",  2, 0, 2, 0, { {0,0}, {1,0}, {1,1}, {0,1} }, 0, 6, 0x137 },
    /* Two front pairs are the inner FLC/FRC and the outer FL/FR (7.1 wide without its LFE). */
    { "7.0 wide", 3, 0, 1, 0, { {0,0}, {1,0}, {1,1}, {1,2} }, 0, 7, 0x0f7 },
    /* Shapes without a WAVE layout keep mask 0. */
    { "duplicate pair tags", 2, 0, 2, 1, { {0,0}, {1,0}, {1,1}, {1,1} }, 0, 8, 0 },
    { "three front pairs", 3, 0, 0, 0, { {1,0}, {1,1}, {1,2} }, 0, 6, 0 },
};

static void check_shape(const shape *s)
{
    bitwriter w;
    memset(&w, 0, sizeof(w));
    put(&w, 2, 5);                    /* AAC LC */
    put(&w, 3, 4);                    /* 48 kHz */
    put(&w, 0, 4);                    /* channelConfiguration 0: a PCE follows */
    put(&w, 0, 3);                    /* GASpecificConfig */
    put(&w, 0, 4);                    /* element_instance_tag */
    put(&w, 1, 2);                    /* profile: LC */
    put(&w, 3, 4);                    /* 48 kHz */
    put(&w, s->front, 4);
    put(&w, s->side, 4);
    put(&w, s->back, 4);
    put(&w, s->lfe, 2);
    put(&w, 0, 3);                    /* assoc data */
    put(&w, 0, 4);                    /* coupling channels */
    put(&w, 0, 3);                    /* no mixdown */
    for (uint32_t i = 0; i < (uint32_t)s->front + s->side + s->back; i++) {
        put(&w, s->elements[i].pair, 1);
        put(&w, s->elements[i].tag, 4);
    }
    for (uint32_t i = 0; i < s->lfe; i++) put(&w, s->lfe_tag, 4);
    while (w.bits % 8) put(&w, 0, 1);
    put(&w, 0, 8);                    /* no comment */

    faad_config cfg;
    faad_decoder *dec = NULL;
    faad_stream_info info = { .struct_size = sizeof(info) };
    FT_REQUIRE(faad_config_init(&cfg, sizeof(cfg)) == FAAD_OK);
    cfg.stream_format = FAAD_STREAM_RAW;
    if (faad_decoder_open(&cfg, w.data, w.bits / 8, &dec) != FAAD_OK) {
        FT_CHECK(s->channels > 8 || !s->mask);
        return;
    }
    FT_REQUIRE(faad_decoder_get_info(dec, &info) == FAAD_OK);
    FT_CHECK_INT(info.channels, s->channels);
    if (info.channel_mask != s->mask)
        fprintf(stderr, "%s: mask 0x%x, want 0x%x\n", s->name, info.channel_mask, s->mask);
    FT_CHECK_INT(info.channel_mask, s->mask);
    faad_decoder_close(&dec);
}

static void check_channel_config(uint32_t cfg_val, uint32_t channels, uint32_t mask)
{
    uint8_t asc[2] = {
        (uint8_t)((2 << 3) | ((3 >> 1) & 7)),
        (uint8_t)(((3 & 1) << 7) | ((cfg_val & 0x0f) << 3))
    };
    faad_config cfg;
    faad_decoder *dec = NULL;
    faad_stream_info info = { .struct_size = sizeof(info) };
    FT_REQUIRE(faad_config_init(&cfg, sizeof(cfg)) == FAAD_OK);
    cfg.stream_format = FAAD_STREAM_RAW;
    FT_REQUIRE(faad_decoder_open(&cfg, asc, sizeof(asc), &dec) == FAAD_OK);
    FT_REQUIRE(faad_decoder_get_info(dec, &info) == FAAD_OK);
    FT_CHECK_INT(info.channels, channels);
    FT_CHECK_INT(info.channel_mask, mask);
    faad_decoder_close(&dec);
}

static void put_ics(bitwriter *w)
{
    put(w, 100, 8);                   /* global_gain */
    put(w, 0, 1);                     /* ics_reserved_bit */
    put(w, 0, 2);                     /* long window */
    put(w, 0, 1);                     /* window shape */
    put(w, 0, 6);                     /* max_sfb 0: silence */
    put(w, 0, 1);                     /* no prediction */
    put(w, 0, 3);                     /* no pulse, TNS or gain control */
}

/* A single channel element, or an LFE, which has the same syntax. */
static void put_mono(bitwriter *w, uint32_t id, uint32_t tag)
{
    put(w, id, 3);
    put(w, tag, 4);
    put_ics(w);
}

static void put_pair(bitwriter *w, uint32_t tag)
{
    put(w, 1, 3);
    put(w, tag, 4);
    put(w, 0, 1);                     /* no common window */
    put_ics(w);
    put_ics(w);
}

static void put_pce(bitwriter *w, uint32_t front, uint32_t side, uint32_t back, uint32_t lfe, const element *e)
{
    put(w, 5, 3);                     /* ID_PCE */
    put(w, 0, 4);                     /* element_instance_tag */
    put(w, 1, 2);                     /* profile: LC */
    put(w, 3, 4);                     /* 48 kHz */
    put(w, front, 4);
    put(w, side, 4);
    put(w, back, 4);
    put(w, lfe, 2);
    put(w, 0, 3);                     /* assoc data */
    put(w, 0, 4);                     /* coupling channels */
    put(w, 0, 3);                     /* no mixdown */
    for (uint32_t i = 0; i < front + side + back; i++) {
        put(w, e[i].pair, 1);
        put(w, e[i].tag, 4);
    }
    for (uint32_t i = 0; i < lfe; i++) put(w, 0, 4);
    while (w->bits % 8) put(w, 0, 1);
    put(w, 0, 8);                     /* no comment */
}

/* 7.1 places elements by tag. Two front centres have no layout, so elements
 * that follow such a PCE are placed in order. */
static void put_pce_by_tag(bitwriter *w)
{
    static const element e[] = { {0,0}, {1,0}, {1,1}, {1,2} };
    put_pce(w, 2, 1, 1, 1, e);
}

static void put_pce_in_order(bitwriter *w)
{
    static const element e[] = { {0,0}, {0,1} };
    put_pce(w, 2, 0, 0, 0, e);
}

enum { ID_MONO = 0, ID_SUB = 3 };

static void frame_valid(bitwriter *w)
{
    put_pce_by_tag(w);
    put_mono(w, ID_MONO, 0);
    put_pair(w, 0);
    put_pair(w, 1);
    put_pair(w, 2);
    put_mono(w, ID_SUB, 0);
}

/* Fills slots 5 to 7 twice: eleven channels for eight buffers. */
static void frame_too_many_channels(bitwriter *w)
{
    put_pce_by_tag(w);
    put_pair(w, 1);
    put_pair(w, 2);
    put_mono(w, ID_SUB, 0);
    put_pce_in_order(w);
    for (uint32_t tag = 3; tag < 6; tag++) put_mono(w, ID_MONO, tag);
    put_pce_by_tag(w);
    put_mono(w, ID_MONO, 0);
    put_pair(w, 0);
}

/* A pair placed in order over slots 5 and 6, then the slots still free: ten
 * channels for eight buffers. */
static void frame_pair_on_taken_slot(bitwriter *w)
{
    put_pce_by_tag(w);
    put_pair(w, 1);
    put_pair(w, 2);
    put_mono(w, ID_SUB, 0);
    put_pce_in_order(w);
    put_pair(w, 3);
    put_pce_by_tag(w);
    put_mono(w, ID_MONO, 0);
    put_pair(w, 0);
}

/* Ten elements, for a list of coupling targets that holds eight. */
static void frame_too_many_elements(bitwriter *w)
{
    static const element six[] = { {1,0}, {1,1}, {1,2}, {0,0} };
    static const element two[] = { {0,9}, {0,10} };
    put_pce(w, 1, 1, 2, 1, six);
    put_mono(w, ID_MONO, 0);
    put_mono(w, ID_SUB, 0);
    put_pce_in_order(w);
    for (uint32_t tag = 3; tag < 9; tag++) put_mono(w, ID_MONO, tag);
    put_pce(w, 1, 0, 1, 0, two);
    put_mono(w, ID_MONO, 9);
    put_mono(w, ID_MONO, 10);
    put_pce_in_order(w);
}

static void check_frame(const char *name, void (*body)(bitwriter *), int concealed)
{
    static uint8_t pcm[2048 * 8 * sizeof(int16_t)];  /* room for SBR output */
    bitwriter w;
    memset(&w, 0, sizeof(w));
    put(&w, 0xfff, 12);               /* ADTS sync word */
    put(&w, 1, 4);                    /* MPEG-4, layer 0, no CRC */
    put(&w, 1, 2);                    /* profile: LC */
    put(&w, 3, 4);                    /* 48 kHz */
    put(&w, 0, 1);
    put(&w, 0, 3);                    /* channel_configuration 0: PCE in the frame */
    put(&w, 0, 4);
    put(&w, 0, 13);                   /* aac_frame_length, set below */
    put(&w, 0x7ff, 11);
    put(&w, 0, 2);
    body(&w);
    put(&w, 7, 3);                    /* ID_END */
    while (w.bits % 8) put(&w, 0, 1);
    uint32_t len = w.bits / 8;
    FT_REQUIRE(len + 8 <= sizeof(w.data));
    len += 8;                         /* zero padding for the bit reader */
    w.data[3] |= (uint8_t)(len >> 11);
    w.data[4] = (uint8_t)(len >> 3);
    w.data[5] |= (uint8_t)((len & 7) << 5);

    faad_config cfg;
    faad_decoder *dec = NULL;
    uint32_t used = 0, written = 0, flags = 0;
    FT_REQUIRE(faad_config_init(&cfg, sizeof(cfg)) == FAAD_OK);
    cfg.stream_format = FAAD_STREAM_ADTS;
    cfg.output_format = FAAD_OUTPUT_16BIT;
    FT_REQUIRE(faad_decoder_open(&cfg, NULL, 0, &dec) == FAAD_OK);
    FT_REQUIRE(faad_decode_frame(dec, w.data, len, &used, pcm, sizeof(pcm), &written, &flags) == FAAD_OK);
    if (!!(flags & FAAD_FRAME_CONCEALED) != concealed) fprintf(stderr, "%s\n", name);
    FT_CHECK_INT(!!(flags & FAAD_FRAME_CONCEALED), concealed);
    faad_decoder_close(&dec);
}

int main(void)
{
    faad_library_info lib = { .struct_size = sizeof(lib) };
    FT_REQUIRE(faad_get_library_info(&lib) == FAAD_OK);
    if (lib.max_channels < 8) return 77;
    for (unsigned i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++)
        check_shape(&shapes[i]);
    check_channel_config(11, 7, 0x13f); /* 6.1 */
    check_channel_config(12, 8, 0x63f); /* 7.1 side/back */
    check_channel_config(14, 8, 0x503f); /* 5.1.2 */
    check_frame("valid 7.1", frame_valid, 0);
    check_frame("too many channels", frame_too_many_channels, 1);
    check_frame("pair on a taken slot", frame_pair_on_taken_slot, 1);
    check_frame("too many elements", frame_too_many_elements, 1);
    return ft_done();
}
