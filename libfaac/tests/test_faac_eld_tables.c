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

/* The ELD scalefactor-band tables must be internally consistent for every
 * (frame length, sampling index) they serve: offsets start at 0, end exactly at
 * the frame length, rise strictly in multiples of four (the quantizer sums band
 * energy over groups of four spectral lines), and the TNS ceiling never exceeds
 * the band count. Indices outside 3..7 and frame lengths other than 480/512 have
 * no table. A few values are pinned to the ISO/IEC 14496-3 ELD layout. */
#include "eld_tables.h"
#include "eld_asc.h"
#include "../../tests/ftest.h"

static void check_layout(int frame_len, int idx)
{
    const EldSfbLayout *l = eld_sfb_layout(frame_len, idx);
    FT_REQUIRE(l != NULL);
    FT_CHECK_INT(l->offsets[0], 0);
    FT_CHECK_INT(l->offsets[l->num_sfb], frame_len);
    FT_CHECK(l->tns_max_bands <= l->num_sfb);
    for (int i = 1; i <= l->num_sfb; i++) {
        FT_CHECK(l->offsets[i] > l->offsets[i - 1]);
        FT_CHECK_INT((l->offsets[i] - l->offsets[i - 1]) % 4, 0);
    }
}

static void test_valid_layouts(void)
{
    int lens[2] = { ELD_FRAME_LEN_480, ELD_FRAME_LEN_512 };
    for (int li = 0; li < 2; li++)
        for (int idx = 3; idx <= 7; idx++)
            check_layout(lens[li], idx);
}

static void test_invalid(void)
{
    FT_CHECK(eld_sfb_layout(ELD_FRAME_LEN_480, 0) == NULL);
    FT_CHECK(eld_sfb_layout(ELD_FRAME_LEN_480, 2) == NULL);
    FT_CHECK(eld_sfb_layout(ELD_FRAME_LEN_480, 8) == NULL);
    FT_CHECK(eld_sfb_layout(ELD_FRAME_LEN_480, 12) == NULL);
    FT_CHECK(eld_sfb_layout(ELD_FRAME_LEN_512, 8) == NULL);
    FT_CHECK(eld_sfb_layout(1024, 4) == NULL);   /* not an ELD frame length */
    FT_CHECK(eld_sfb_layout(0, 4) == NULL);
}

static void test_known_values(void)
{
    const EldSfbLayout *l512_48 = eld_sfb_layout(ELD_FRAME_LEN_512, 3);
    FT_REQUIRE(l512_48 != NULL);
    FT_CHECK_INT(l512_48->num_sfb, 36);
    FT_CHECK_INT(l512_48->offsets[1], 4);
    FT_CHECK_INT(l512_48->offsets[l512_48->num_sfb], 512);
    FT_CHECK_INT(l512_48->tns_max_bands, 31);
    /* 44.1 kHz shares the 48 kHz band structure; 480-sample frames one fewer. */
    FT_CHECK_INT(eld_sfb_layout(ELD_FRAME_LEN_480, 4)->num_sfb, 35);
    FT_CHECK_INT(eld_sfb_layout(ELD_FRAME_LEN_512, 4)->tns_max_bands, 32);
    /* 32 kHz has its own, wider-band layout. */
    FT_CHECK_INT(eld_sfb_layout(ELD_FRAME_LEN_512, 5)->num_sfb, 37);
    FT_CHECK_INT(eld_sfb_layout(ELD_FRAME_LEN_480, 5)->num_sfb, 37);
    /* 24 kHz and 22.05 kHz share the narrow-band layout. */
    FT_CHECK_INT(eld_sfb_layout(ELD_FRAME_LEN_512, 6)->num_sfb, 31);
    FT_CHECK_INT(eld_sfb_layout(ELD_FRAME_LEN_512, 7)->num_sfb, 31);
    FT_CHECK_INT(eld_sfb_layout(ELD_FRAME_LEN_480, 6)->num_sfb, 30);
}

static void test_offsets_to_int(void)
{
    int lens[2] = { ELD_FRAME_LEN_480, ELD_FRAME_LEN_512 };
    int out[64];
    for (int li = 0; li < 2; li++)
        for (int idx = 3; idx <= 7; idx++) {
            const EldSfbLayout *l = eld_sfb_layout(lens[li], idx);
            FT_REQUIRE(l != NULL);
            eld_sfb_offsets_int(l, out);
            for (int i = 0; i <= l->num_sfb; i++)
                FT_CHECK_INT(out[i], l->offsets[i]);
        }
}

int main(void)
{
    test_valid_layouts();
    test_invalid();
    test_known_values();
    test_offsets_to_int();
    return ft_done();
}