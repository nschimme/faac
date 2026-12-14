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

/* ISO/IEC 14496-3 (ELD amendment) scalefactor-band facts for ER AAC ELD, the
 * encoder-only counterpart of common/sfb_tables.c. Kept in libfaac/ because
 * libfaad never decodes ELD, so nothing outside the encoder references them. */

#ifndef ELD_TABLES_H
#define ELD_TABLES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Scalefactor-band layout of one ELD frame: the band-boundary offsets in
 * spectral lines (num_sfb + 1 entries, first 0, last the frame length), the
 * band count, and the ceiling on the number of bands TNS may shape. */
typedef struct {
    const uint16_t *offsets;
    uint8_t         num_sfb;
    uint8_t         tns_max_bands;
} EldSfbLayout;

/* Layout for a frame length (ELD_FRAME_LEN_480 or ELD_FRAME_LEN_512) and a
 * samplingFrequencyIndex. Returns NULL when the index has no ELD table: the
 * tables cover index 3..7 (22.05-48 kHz) only. 48 kHz and 44.1 kHz share one
 * layout, 24 kHz and 22.05 kHz share another, 32 kHz has its own. */
const EldSfbLayout *eld_sfb_layout(int frame_len, int sampling_index);

/* Copy the band-boundary offsets of a layout into a caller-provided int array
 * of at least num_sfb + 1 entries. CoderInfo.sfb_offset is a const int *, but
 * the tables are stored as uint16_t, so the quantizer needs this bridge. */
void eld_sfb_offsets_int(const EldSfbLayout *layout, int *out);

#ifdef __cplusplus
}
#endif

#endif /* ELD_TABLES_H */