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

#include "eld_encode.h"

#include <string.h>

#include "asc_codec.h"
#include "bitstream.h"
#include "eld_asc.h"
#include "eld_frame.h"
#include "eld_tables.h"

int EldEncodeInit(EldEncodeState *st, unsigned long sampleRate, unsigned long bitratePerCh,
                  unsigned int frameLen)
{
    if (!st)
        return 0;
    if (frameLen != ELD_FRAME_LEN && frameLen != ELD_FRAME_LEN_480)
        return 0;
#if !FAAC_ENCODER_ELD_480
    if (frameLen == ELD_FRAME_LEN_480)
        return 0;
#endif

    /* The ASC and the band tables must agree on the samplingFrequencyIndex, so
     * resolve the rate through the same helper eld_asc_write uses. */
    int srIdx = asc_codec_sr_idx((uint32_t)sampleRate);
    const EldSfbLayout *layout = eld_sfb_layout(frameLen, srIdx);
    if (!layout)
        return 0;

    /* Process-wide tables: the ELD MDCT cosine table and the quantizer's
     * codebook/level tables. Both are idempotent refills, so opening several
     * handles is safe; the encode-path integration may hoist these to the
     * shared one-shot init alongside FilterBankTablesInit and QuantizeInit. */
    EldFilterBankTablesInit();
    QuantizeInit();

    memset(st, 0, sizeof(*st));
    eld_sfb_offsets_int(layout, st->sfbOffset);

    /* A long block is one group of one window (frame.c does the same for the
     * AAC-LC long path); ELD v1 never uses short windows. */
    CoderInfo *c = &st->coder;
    c->block_type = ONLY_LONG_WINDOW;
    c->sfb_offset = st->sfbOffset;
    c->sfbn = layout->num_sfb;
    c->groups.n = 1;
    c->groups.len[0] = 1;
    ResetCoderSections(c);

    /* Mono stays on the default masking profile; ELD v1 codes no noise
     * substitution, so pnslevel is pinned to 0. Quality starts at DEFQUAL and
     * the ABR account below steers it frame to frame; bitratePerCh 0 (VBR)
     * leaves it flat. */
    QuantizeConfigureMask(&st->cfg, (unsigned)sampleRate, bitratePerCh, 1, 0);
    st->cfg.quality = DEFQUAL;
    st->cfg.pnslevel = 0;
    st->bitratePerCh = bitratePerCh;
    st->frameLen = frameLen;

    /* ELD v1 has no SBR and no fill syntax, so only the account half of rate
     * control runs: no reservoir, no CBR stuffing floor, per-frame budget
     * re-derived for the frame-length-sized frame. */
    RateControlReset(&st->rc, 1, bitratePerCh, sampleRate, frameLen, 0);
    return 1;
}

int EldEncodeFrame(EldEncodeState *st, const float *window, uint8_t *out, unsigned int outSize)
{
    if (!st || !window || !out)
        return -1;

#if FAAC_ENCODER_ELD_480
    if (st->frameLen == ELD_FRAME_LEN_480)
        EldAnalysisFrame480(window, st->coef);
    else
#endif
        EldAnalysisFrame(window, st->coef);

    /* BlocQuant accumulates into sf[]/book[] from the reset state, so every
     * frame restarts from identical section state. */
    CoderInfo *c = &st->coder;
    ResetCoderSections(c);
    BlocQuant(c, st->coef, &st->cfg);

    BitStream bs;
    InitBitStream(&bs, out, outSize);
    int bits = EldWriteFrame(&bs, c);

    /* Settle this frame's payload against the account and hand the next frame
     * a steered quality, mirroring the LC core (frame.c does the same after
     * each frame). VBR leaves quality at its initial value. */
    if (st->bitratePerCh)
        st->cfg.quality = RateControlUpdate(&st->rc, bits, st->cfg.quality, MAXQUAL);
    return (bits + 7) >> 3;
}

int EldStreamInit(EldStreamState *st, unsigned long sampleRate, unsigned long bitratePerCh,
                  unsigned int frameLen)
{
    if (!st)
        return 0;
    if (!EldEncodeInit(&st->enc, sampleRate, bitratePerCh, frameLen))
        return 0;
    memset(st->delay, 0, sizeof(st->delay));
    st->fed = 0;
    st->realFed = 0;
    return 1;
}

int EldStreamFeed(EldStreamState *st, const float *chunk, unsigned int realLen,
                  uint8_t *out, unsigned int outSize)
{
    if (!st || !chunk)
        return -1;
    unsigned int fl = st->enc.frameLen;
    if (realLen > fl)
        return -1;

    /* Slide the delay line: drop the oldest hop and append the new one. The
     * frame emitted at this hop analyzes the line's oldest ELD_WINDOW_LEN
     * samples (1920 for 480 frames): frame k's window starts 3.5 frame
     * lengths before its output slot, which trails the newest delayed sample
     * by half a hop. */
    unsigned int dlen = ELD_WINDOW_LEN + fl / 2;
#if FAAC_ENCODER_ELD_480
    if (fl == ELD_FRAME_LEN_480)
        dlen = ELD480_WINDOW_LEN + fl / 2;
#endif
    memmove(st->delay, st->delay + fl,
            (dlen - fl) * sizeof(float));
    memcpy(st->delay + (dlen - fl), chunk,
           fl * sizeof(float));
    st->fed += fl;
    st->realFed += realLen;

    /* One hop of priming: the first frame's window reaches half a frame past
     * the first hop, so the first hop already completes it. The decoded
     * stream's first ELD_DECODER_DELAY samples are zero preroll -- the
     * gapless priming faacEncoderDelay reports. */
    if (st->fed < fl)
        return 0;
    if (outSize < ELD_ENCODE_MAX_FRAME_BYTES)
        return -1;
    return EldEncodeFrame(&st->enc, st->delay, out, outSize);
}

int EldStreamFlush(EldStreamState *st, uint8_t *out, unsigned int outSize)
{
    float zeros[ELD_FRAME_LEN];   /* longest frame length */

    if (!st)
        return -1;
    /* Frame k's reconstructed slice covers input[k*F - 1.25F .. k*F - 0.25F),
     * so tail frames still overlap real input while k*F < realFed +
     * ELD_DECODER_DELAY. Emit one zero-padded frame per call: ELD frames carry
     * no intra-stream framing, so a caller that muxes access units must get
     * exactly one per encode call and loop the flush until this returns 0. */
    unsigned int delay = ELD_DECODER_DELAY;
#if FAAC_ENCODER_ELD_480
    if (st->enc.frameLen == ELD_FRAME_LEN_480)
        delay = ELD_DECODER_DELAY_480;
#endif
    if ((uint64_t)st->fed >= (uint64_t)st->realFed + delay)
        return 0;
    memset(zeros, 0, sizeof(zeros));
    return EldStreamFeed(st, zeros, 0, out, outSize);
}