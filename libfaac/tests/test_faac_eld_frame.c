/*
 * FAAC - Freeware Advanced Audio Coder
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

/* The ELD (AOT 39) ICS omits the AAC-LC ics_info fields (reserved bit,
 * window_sequence, use_kb_window, predictor) and the pulse and gain-control
 * tools, so a frame is global_gain, max_sfb, band_types, scalefactors,
 * tns_present, [TNS], spectrum with no element tag, END marker or fill. These
 * tests parse a synthetic CoderInfo back out of the written bits to lock that
 * layout down. Every band is HCB_ZERO so the scalefactor section stays empty
 * and the parse is unambiguous; the reused band-type/scalefactor/spectrum
 * writers are covered by the AAC-LC tests. */
#include <string.h>
#include "eld_frame.h"
#include "huff2.h"
#include "../../tests/ftest.h"

enum { BUF = 128 };

typedef struct {
    const uint8_t *data;
    int pos;
} BitReader;

static int ReadBits(BitReader *br, int n)
{
    int val = 0;
    for (int i = 0; i < n; i++) {
        int bit = (br->data[br->pos >> 3] >> (7 - (br->pos & 7))) & 1;
        val = (val << 1) | bit;
        br->pos++;
    }
    return val;
}

/* The ICS writer never reads sfb_offset; a dummy keeps the pointer non-NULL. */
static const int dummy_sfb[2] = {0, 40};

static void SetupCoder(CoderInfo *coder, int nbands, int global_gain)
{
    memset(coder, 0, sizeof(*coder));
    coder->block_type = ONLY_LONG_WINDOW;
    coder->global_gain = global_gain;
    coder->sfbn = nbands;
    coder->bandcnt = nbands;
    coder->groups.n = 1;
    coder->groups.len[0] = 1;
    coder->sfb_offset = dummy_sfb;
    for (int i = 0; i < nbands; i++)
        coder->book[i] = HCB_ZERO;
    coder->datacnt = 0;
}

/* global_gain, then max_sfb (the entire ELD ics_info), then the single
 * all-HCB_ZERO band_types run, which escapes at 31 like the AAC-LC sections.
 * Reading global_gain as the very first field also proves no element tag
 * (type/id) prefix precedes it. */
static void ParseZeroHeader(BitReader *br, int gg, int nbands)
{
    FT_CHECK_INT(ReadBits(br, 8), gg);
    FT_CHECK_INT(ReadBits(br, 6), nbands);
    FT_CHECK_INT(ReadBits(br, 4), HCB_ZERO);
    int run = 0, incr;
    do {
        incr = ReadBits(br, 5);
        run += incr;
    } while (incr == 31);
    FT_CHECK_INT(run, nbands);
}

static void test_no_tns(void)
{
    CoderInfo coder;
    SetupCoder(&coder, 40, 100);
    uint8_t buf[BUF];
    BitStream bs;
    InitBitStream(&bs, buf, BUF);

    /* 8 gain + 6 max_sfb + (4 + 5 + 5) band_types + 0 scalefactors + 1 tns. */
    FT_CHECK_INT(EldWriteICS(&bs, &coder, false), 29);
    FT_CHECK_INT(bs.currentBit, 29);

    BitReader br = {buf, 0};
    ParseZeroHeader(&br, 100, 40);
    FT_CHECK_INT(ReadBits(&br, 1), 0);   /* tns_present; no pulse bit precedes it */
    FT_CHECK_INT(br.pos, 29);            /* no gain-control bit follows */
}

static void test_with_tns(void)
{
    CoderInfo coder;
    SetupCoder(&coder, 40, 100);
    coder.tnsInfo.tnsDataPresent = 1;
    coder.tnsInfo.windowData.numFilters = 1;
    coder.tnsInfo.windowData.coefResolution = 4;
    TnsFilterData *f = &coder.tnsInfo.windowData.tnsFilter[0];
    f->length = 10;
    f->order = 2;
    f->direction = 0;
    f->coefCompress = 1;
    f->index[1] = 5;
    f->index[2] = 3;

    uint8_t buf[BUF];
    BitStream bs;
    InitBitStream(&bs, buf, BUF);

    /* 8 + 6 + 14 + 0 + 1 tns_present + TNS(2+1+6+5+1+1+3+3) + 0 spectrum. */
    FT_CHECK_INT(EldWriteICS(&bs, &coder, false), 51);

    BitReader br = {buf, 0};
    ParseZeroHeader(&br, 100, 40);
    FT_CHECK_INT(ReadBits(&br, 1), 1);   /* tns_present=1 in place proves no pulse bit */
    FT_CHECK_INT(ReadBits(&br, 2), 1);   /* numFilters */
    FT_CHECK_INT(ReadBits(&br, 1), 1);   /* coefResolution - DEF_TNS_RES_OFFSET */
    FT_CHECK_INT(ReadBits(&br, 6), 10);  /* length */
    FT_CHECK_INT(ReadBits(&br, 5), 2);   /* order */
    FT_CHECK_INT(ReadBits(&br, 1), 0);   /* direction */
    FT_CHECK_INT(ReadBits(&br, 1), 1);   /* coefCompress */
    FT_CHECK_INT(ReadBits(&br, 3), 5);   /* index[1], res = coefResolution - coefCompress */
    FT_CHECK_INT(ReadBits(&br, 3), 3);   /* index[2] */
    FT_CHECK_INT(br.pos, 51);            /* no gain-control bit after TNS */
}

static void test_spectrum(void)
{
    CoderInfo coder;
    SetupCoder(&coder, 40, 100);
    coder.datacnt = 2;
    coder.s[0] = (4u << 24) | 0xA;   /* (length << 24) | value, as huffbook packs */
    coder.s[1] = (3u << 24) | 0x5;

    uint8_t buf[BUF];
    BitStream bs;
    InitBitStream(&bs, buf, BUF);

    /* 8 + 6 + 14 + 0 + 1 + (4 + 3) spectrum. */
    FT_CHECK_INT(EldWriteICS(&bs, &coder, false), 36);

    BitReader br = {buf, 0};
    ParseZeroHeader(&br, 100, 40);
    FT_CHECK_INT(ReadBits(&br, 1), 0);   /* tns_present */
    FT_CHECK_INT(ReadBits(&br, 4), 0xA);
    FT_CHECK_INT(ReadBits(&br, 3), 0x5);
    FT_CHECK_INT(br.pos, 36);
}

/* The mono frame writer is exactly one standalone SCE ICS. */
static void test_frame_matches_ics(void)
{
    CoderInfo coder;
    SetupCoder(&coder, 40, 100);
    coder.datacnt = 1;
    coder.s[0] = (4u << 24) | 0x3;

    uint8_t frame_buf[BUF], ics_buf[BUF];
    BitStream frame_bs, ics_bs;
    InitBitStream(&frame_bs, frame_buf, BUF);
    InitBitStream(&ics_bs, ics_buf, BUF);

    int frame_bits = EldWriteFrame(&frame_bs, &coder);
    int ics_bits = EldWriteICS(&ics_bs, &coder, false);

    FT_CHECK_INT(frame_bits, ics_bits);
    FT_CHECK_MEM(frame_buf, ics_buf, (ics_bits + 7) / 8);
}

int main(void)
{
    test_no_tns();
    test_with_tns();
    test_spectrum();
    test_frame_matches_ics();
    return ft_done();
}