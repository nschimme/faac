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

#ifndef USAC_LPD_TABLES_H
#define USAC_LPD_TABLES_H
#include "common_symbols.h"

#include <stdint.h>

#define USAC_LPD_FREQ_UNIT 0.1f
#define USAC_LPD_PITCH_UNIT (1.0f / 32768)
#define USAC_LPD_LEADERS3 9
#define USAC_LPD_LEADERS4 28

extern const uint16_t usac_lpd_freq[256][16];
extern const uint16_t usac_lpd_pitch_gain[128];
extern const float usac_lpd_code_gain[128];
/* pitch interpolation filter by distance in quarter samples */
extern const float usac_lpd_interp[64];
/* codebook 3's leaders, then codebook 4's */
extern const uint16_t usac_lpd_leader_first[USAC_LPD_LEADERS3 + USAC_LPD_LEADERS4];
extern const uint8_t usac_lpd_leader[USAC_LPD_LEADERS3 + USAC_LPD_LEADERS4][8];
#endif
