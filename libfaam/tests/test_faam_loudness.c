/*
 * FAAM - Freeware Advanced Audio Muxer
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

/* The 'ludt' box: what the muxer writes, late and at open, and what the demuxer
 * takes from other writers' boxes, damaged ones included. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "faam.h"
#include "mem_io.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

enum { ALL = FAAM_LOUDNESS_PROGRAM | FAAM_LOUDNESS_SAMPLE_PEAK };

static const uint8_t asc[] = { 0x12, 0x10 };

static faam_status mux(mem_file *f, faam_loudness_info *at_open, const faam_loudness_info *late, uint32_t fragment_ms)
{
    faam_io io = mem_file_io(f);
    faam_muxer_config cfg;
    faam_muxer_config_init(&cfg, sizeof(cfg));
    faam_track_config track;
    faam_track_config_init(&track, sizeof(track));
    track.track_type = FAAM_TRACK_AUDIO; track.codec_id = FAAM_CODEC_AAC;
    track.timescale = track.sample_rate = 44100; track.channels = 2;
    track.codec_data = asc; track.codec_data_len = sizeof(asc);
    track.loudness = at_open;
    cfg.tracks = &track; cfg.num_tracks = 1; cfg.fragment_ms = fragment_ms;
    faam_muxer *m;
    faam_status st = faam_muxer_open(&cfg, &io, &m);
    if (st != FAAM_OK) return st;
    const uint8_t frame[10] = {0};
    for (int i = 0; i < 4 && st == FAAM_OK; i++)
        st = faam_muxer_write_frame(m, 1, frame, sizeof(frame), 1024, 0, FAAM_FRAME_KEYFRAME);
    if (late && st == FAAM_OK)
        *at_open = *late;
    faam_status end = faam_muxer_finalize(m);
    faam_muxer_close(&m);
    return st != FAAM_OK ? st : end;
}

static faam_track_info demux(mem_file *f)
{
    faam_io io = mem_file_io(f);
    faam_demuxer *d;
    faam_track_info ti = { .struct_size = sizeof(ti), .flags = 0x80 };
    f->pos = 0;
    if (faam_demuxer_open(NULL, &io, &d) == FAAM_OK) {
        if (faam_demuxer_get_track_info(d, 0, &ti) != FAAM_OK) ti.flags = 0x80;
        faam_demuxer_close(&d);
    }
    free(f->buf);
    memset(f, 0, sizeof(*f));
    return ti;
}

static size_t find(const mem_file *f, const char *box)
{
    for (size_t i = 4; i + 4 <= f->len; i++) if (!memcmp(f->buf + i, box, 4)) return i - 4;
    return 0;
}

/* The box of a file made of one track, with this payload. */
static faam_track_info read_box(const uint8_t *payload, size_t n)
{
    mem_file f = {0};
    size_t moov = mem_box_begin(&f, "moov"), trak = mem_box_begin(&f, "trak"), udta = mem_box_begin(&f, "udta");
    size_t ludt = mem_box_begin(&f, "ludt"), tlou = mem_box_begin(&f, "tlou");
    mem_put(&f, payload, n);
    mem_box_end(&f, tlou); mem_box_end(&f, ludt); mem_box_end(&f, udta); mem_box_end(&f, trak); mem_box_end(&f, moov);
    return demux(&f);
}

int main(void)
{
    enum { BOTH = FAAM_TRACK_INFO_LOUDNESS | FAAM_TRACK_INFO_SAMPLE_PEAK };
    mem_file f = {0};
    const faam_loudness_info in = { sizeof(in), ALL, -7.5f, -0.03125f }, none = { .struct_size = sizeof(none) };
    faam_loudness_info l = none;
    faam_track_info out;

    /* late, as an encoder learns it; to the bit */
    CHECK(mux(&f, &l, &in, 0) == FAAM_OK);
    static const uint8_t box[] = { 0, 0, 0, 38, 'u', 'd', 't', 'a', 0, 0, 0, 30, 'l', 'u', 'd', 't',
        0, 0, 0, 22, 't', 'l', 'o', 'u', 0, 0, 0, 0, 0, 0, 0x28, 0x10, 0, 0, 1, 1, 0xc9, 0x23 };
    size_t at = find(&f, "udta");
    CHECK(at && !memcmp(f.buf + at, box, sizeof(box)));
    out = demux(&f);
    CHECK(out.flags == BOTH && out.loudness == -7.5f && out.sample_peak == -0.03125f);

    /* a value out of range is stored as the nearest one */
    static const struct { float in, loudness, peak; } limits[] = {
        { 99.0f, 6.0f, 19.96875f }, { -199.0f, -57.75f, -107.96875f }, { NAN, -57.75f, 19.96875f },
    };
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        l = (faam_loudness_info){ sizeof(l), ALL, limits[i].in, limits[i].in };
        CHECK(mux(&f, &l, NULL, 0) == FAAM_OK);
        out = demux(&f);
        CHECK(out.flags == BOTH && out.loudness == limits[i].loudness && out.sample_peak == limits[i].peak);
    }
    l = in; l.flags = FAAM_LOUDNESS_PROGRAM;
    CHECK(mux(&f, &l, NULL, 0) == FAAM_OK);
    CHECK(demux(&f).flags == FAAM_TRACK_INFO_LOUDNESS);

    /* a fragmented file has its moov already */
    faam_library_info lib = { .struct_size = sizeof(lib) };
    CHECK(faam_get_library_info(&lib) == FAAM_OK);
    if (lib.flags & FAAM_LIB_FRAGMENTED) {
        l = in;
        CHECK(mux(&f, &l, NULL, 1000) == FAAM_OK);
        CHECK(demux(&f).loudness == -7.5f);
    }

    /* nothing known, nothing written */
    l = none;
    CHECK(mux(&f, &l, NULL, 0) == FAAM_OK);
    CHECK(!find(&f, "ludt"));
    CHECK(demux(&f).flags == 0);
    CHECK(mux(&f, NULL, NULL, 0) == FAAM_OK);
    CHECK(demux(&f).flags == 0);
    l.struct_size = FAAM_LOUDNESS_INFO_BASELINE - 4;
    CHECK(mux(&f, &l, NULL, 0) == FAAM_ERR_INVALID_ARGUMENT);

    /* version 1 with the loudness of a DRC set and of a downmix in front, and other methods */
    static const uint8_t many[] = { 1, 0, 0, 0, 3,
        0, 0, 1, 0x11, 0x11, 0x11, 0x23, 1, 1, 10, 0x23,
        0, 0, 0x40, 0x11, 0x11, 0x11, 0x23, 0,
        0, 0, 0, 0x28, 0x10, 0, 0x23, 3, 2, 50, 0x23, 1, 151, 0x23, 1, 60, 0x23 };
    out = read_box(many, sizeof(many));
    CHECK(out.flags == BOTH);
    CHECK(out.loudness == -20.0f && out.sample_peak == -0.03125f);
    /* cut short anywhere, it must not read past its end */
    for (size_t n = 0; n < sizeof(many); n++) CHECK(read_box(many, n).flags == 0);
    return 0;
}
