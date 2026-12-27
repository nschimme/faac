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

#include <string.h>
#include "usac_mps.h"
#include "cues.h"

uint32_t test_read_cues(TestCues *c, const uint8_t *data, uint32_t len, uint32_t bit, int phase_bands, bool independent)
{
    const UsacMpsConfig cfg = { .bands = TEST_CUE_BANDS, .phase_bands = (uint8_t)(phase_bands + 1), .phase = true };
    UsacMpsState state;
    UsacMpsCues cues;
    BitReader br;

    _Static_assert(sizeof(state) <= sizeof(c->state), "room for the state");
    memcpy(&state, c->state, sizeof(state));
    bits_init(&br, data, len);
    bits_skip(&br, bit);
    if (!usac_mps_read_cues(&br, &cfg, &state, 32, independent, &cues))
        return 0;
    memcpy(c->state, &state, sizeof(state));
    memcpy(c->cld, cues.cld[0], sizeof(c->cld));
    memcpy(c->icc, cues.icc[0], sizeof(c->icc));
    memcpy(c->ipd, cues.ipd[0], sizeof(c->ipd));
    c->has_ipd = cues.has_ipd;
    return bits_get_consumed(&br) - bit;
}
