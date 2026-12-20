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

#ifndef ELD_FRAME_H
#define ELD_FRAME_H

#include <stdbool.h>
#include "bitstream.h"
#include "coder.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ELD ICS / frame writer (ISO/IEC 14496-3, audioObjectType 39).
 *
 * ELD drops the AAC-LC ics_info fields (reserved bit, window_sequence,
 * use_kb_window, predictor) and the pulse and gain-control tools, so an ELD
 * ICS is: global_gain, max_sfb, band_types, scalefactors, tns_present,
 * [TNS], spectrum. Channel elements are concatenated without type/tag
 * headers; there is no END marker and no fill element.
 */

/* Writes one channel's ELD ICS. commonWindow is false for a standalone SCE;
 * a common-window element writes ics_info once and passes true for each
 * channel. Returns the number of bits written. */
int EldWriteICS(BitStream *bs, CoderInfo *coder, bool commonWindow);

/* Writes a complete ELD frame. v1 is mono: a single SCE with no element
 * type/tag, no END marker and no fill. Returns the number of bits written. */
int EldWriteFrame(BitStream *bs, CoderInfo *coder);

#ifdef __cplusplus
}
#endif

#endif /* ELD_FRAME_H */