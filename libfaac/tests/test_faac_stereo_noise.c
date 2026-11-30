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

/* Which noise bands share one noise vector between the channels of a pair. */
#include <stdlib.h>
#include "../coder.h"
#include "../channels.h"
#include "../huff2.h"
#include "../../tests/ftest.h"

enum { SFBN = 8, GROUPS = 2, BANDS = SFBN * GROUPS };

typedef struct {
    CoderInfo coder[2];
    AACElement elem;
} pair;

/* Every band of both channels is noise and coherent unless a case changes it. */
static pair *make_pair(void)
{
    pair *p = (pair *)calloc(1, sizeof(*p));
    FT_REQUIRE(p);
    p->elem.type = ID_CPE;
    p->elem.common_window = true;
    for (int c = 0; c < 2; c++) {
        p->coder[c].sfbn = SFBN;
        p->coder[c].groups.n = GROUPS;
        for (int b = 0; b < BANDS; b++)
            p->coder[c].book[b] = HCB_PNS;
    }
    for (int b = 0; b < BANDS; b++)
        p->elem.msInfo.coherent[b] = 1;
    return p;
}

static int shared(const pair *p, int band)
{
    return SharedNoise(&p->elem, &p->coder[0], &p->coder[1], band);
}

static int shared_bands(const pair *p)
{
    int n = 0;
    for (int b = 0; b < BANDS; b++)
        n += shared(p, b) != 0;
    return n;
}

static void test_coherent_noise_in_both_channels_is_shared(void)
{
    pair *p = make_pair();
    FT_CHECK_INT(shared_bands(p), BANDS);
    /* The second short-window group is indexed in the same layout as ms_used. */
    FT_CHECK(shared(p, SFBN + 3));
    free(p);
}

static void test_bands_that_are_not_coherent_stay_independent(void)
{
    pair *p = make_pair();
    p->elem.msInfo.coherent[2] = 0;
    p->elem.msInfo.coherent[5] = 0;
    FT_CHECK(!shared(p, 2));
    FT_CHECK(!shared(p, 5));
    FT_CHECK_INT(shared_bands(p), BANDS - 2);
    free(p);
}

static void test_only_bands_that_are_noise_in_both_channels(void)
{
    pair *p = make_pair();
    p->coder[1].book[1] = 5;
    p->coder[0].book[4] = HCB_ZERO;
    p->coder[1].book[9] = HCB_INTENSITY;
    FT_CHECK(!shared(p, 1));
    FT_CHECK(!shared(p, 4));
    FT_CHECK(!shared(p, 9));
    FT_CHECK_INT(shared_bands(p), BANDS - 3);
    free(p);
}

static void test_a_retry_that_recodes_a_band_leaves_no_stale_mark(void)
{
    pair *p = make_pair();
    FT_CHECK(shared(p, 3));
    /* The decision follows the books of the pass being written. */
    p->coder[0].book[3] = 4;
    p->coder[1].book[3] = 4;
    FT_CHECK(!shared(p, 3));
    FT_CHECK_INT(shared_bands(p), BANDS - 1);
    free(p);
}

static void test_shared_noise_alone_writes_no_mask(void)
{
    pair *p = make_pair();
    FT_CHECK_INT(shared_bands(p), BANDS);
    /* Every band is a candidate and none uses M/S: no mask is written, so the
     * stream stays the size it was for decoders that ignore the mark. */
    FT_CHECK(!MsMaskPresent(&p->elem, BANDS));
    p->elem.msInfo.ms_used[BANDS - 1] = 1;
    FT_CHECK(MsMaskPresent(&p->elem, BANDS));
    /* The mask covers only the bands the element writes. */
    FT_CHECK(!MsMaskPresent(&p->elem, BANDS - 1));
    free(p);
}

int main(void)
{
    test_coherent_noise_in_both_channels_is_shared();
    test_bands_that_are_not_coherent_stay_independent();
    test_only_bands_that_are_noise_in_both_channels();
    test_a_retry_that_recodes_a_band_leaves_no_stale_mark();
    test_shared_noise_alone_writes_no_mask();
    return ft_failures ? 1 : 0;
}
