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

#include "eld_frame.h"
#include "channels.h"
#include "huff2.h"

/* ELD ics_info carries only max_sfb. The reserved bit, window_sequence,
 * use_kb_window and predictor fields are non-ELD syntax and are absent here;
 * window grouping is always a single group of one. */
static int EldWriteICSInfo(BitStream *bs, CoderInfo *coder)
{
    PutBit(bs, coder->sfbn, LEN_MAX_SFBL);
    return LEN_MAX_SFBL;
}

int EldWriteICS(BitStream *bs, CoderInfo *coder, bool commonWindow)
{
    PutBit(bs, coder->global_gain, LEN_GLOB_GAIN);
    int bits = LEN_GLOB_GAIN;

    if (!commonWindow)
        bits += EldWriteICSInfo(bs, coder);

    bits += writebooks(coder, bs);
    bits += writesf(coder, bs);

    /* No pulse-presence bit: ELD has no pulse tool. */

    TnsInfo *tns = &coder->tnsInfo;
    PutBit(bs, tns->tnsDataPresent, LEN_TNS_PRES);
    bits += LEN_TNS_PRES;

    /* TNS is long-window only, so the long-window field widths apply. */
    if (tns->tnsDataPresent) {
        TnsWindowData *win = &tns->windowData;

        PutBit(bs, win->numFilters, LEN_TNS_NFILTL);
        bits += LEN_TNS_NFILTL;

        if (win->numFilters > 0) {
            PutBit(bs, win->coefResolution - DEF_TNS_RES_OFFSET, LEN_TNS_COEFF_RES);
            bits += LEN_TNS_COEFF_RES;

            for (int f = 0; f < win->numFilters; f++) {
                TnsFilterData *flt = &win->tnsFilter[f];
                PutBit(bs, flt->length, LEN_TNS_LENGTHL);
                PutBit(bs, flt->order, LEN_TNS_ORDERL);
                bits += LEN_TNS_LENGTHL + LEN_TNS_ORDERL;

                if (flt->order > 0) {
                    PutBit(bs, flt->direction, LEN_TNS_DIRECTION);
                    PutBit(bs, flt->coefCompress, LEN_TNS_COMPRESS);
                    bits += LEN_TNS_DIRECTION + LEN_TNS_COMPRESS;

                    int res = win->coefResolution - flt->coefCompress;
                    for (int i = 1; i <= flt->order; i++) {
                        PutBit(bs, flt->index[i] & ((1 << res) - 1), res);
                        bits += res;
                    }
                }
            }
        }
    }

    /* No gain-control presence bit: ELD has no gain control. */

    BitAccumulator acc = {0};
    AccumBegin(&acc, bs);
    for (int i = 0; i < coder->datacnt; i++) {
        int len = coder->s[i] >> 24;
        if (len > 0) {
            AccumPutBits(&acc, coder->s[i] & 0xffffff, len);
            bits += len;
        }
    }
    AccumEnd(&acc);

    return bits;
}

int EldWriteFrame(BitStream *bs, CoderInfo *coder)
{
    /* v1 ELD is mono: a single SCE. Channel elements are concatenated without
     * type/tag headers, and no END marker or fill element is emitted because
     * the config-driven decoder ignores any trailing bits. */
    return EldWriteICS(bs, coder, false);
}