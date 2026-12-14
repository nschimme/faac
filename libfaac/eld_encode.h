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

/* v1 mono ELD encode path: analysis-filterbank framing, quantization and the
 * ICS writer wired into one handle-local unit. Kept in libfaac/ because libfaad
 * never decodes ELD, so nothing outside the encoder references it. */

#ifndef ELD_ENCODE_H
#define ELD_ENCODE_H

#include <stdint.h>
#include "coder.h"
#include "quantize.h"
#include "ratecontrol.h"
#include "eld_filterbank.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Upper bound on one mono ELD frame: 512 coded lines at the escape worst case
 * (two escapes per two lines, 21 bits each) plus the ICS headers. EldWriteFrame
 * does not bounds-check, so a caller must size the output buffer to at least
 * this; the real encode path hands it ADTS_FRAMESIZE. */
#define ELD_ENCODE_MAX_FRAME_BYTES 2048

/* Per-handle state for the v1 mono ELD encode path (long windows only, no TNS,
 * no PNS): one analysis frame, the resolved scalefactor-band layout as the int
 * offsets CoderInfo.sfb_offset needs, the CoderInfo BlocQuant fills, the
 * quantizer config, and the ABR account that steers cfg.quality frame to
 * frame. bitratePerCh is kept because 0 (VBR) leaves quality flat. */
typedef struct {
    float       coef[ELD_FRAME_LEN];
    int         sfbOffset[MAX_SCFAC_BANDS + 1];
    CoderInfo   coder;
    AACQuantCfg cfg;
    RateControl rc;
    unsigned long bitratePerCh;
    unsigned int  frameLen;            /* ELD_FRAME_LEN or ELD_FRAME_LEN_480 */
} EldEncodeState;

/* v1 mono ELD framing: frame k's analysis window starts 3.5 frame lengths
 * before its output slot (2048 samples for the 512-frame, 1920 for the
 * 480-frame), and the decoder's overlap-add reconstructs 2.25 frame lengths
 * into the window, so the decoded stream trails the input by 1.25 frame
 * lengths of zero preroll -- the gapless priming. One hop of priming
 * completes the first window, so output starts after a single hop. The delay
 * line runs half a frame past the analysis window because the window ends
 * half a hop before the newest delayed sample. */
#define ELD_DECODER_DELAY 640
#define ELD_DECODER_DELAY_480 600
/* Delay-line size: the 512-frame case is the longer of the two. */
#define ELD_DELAY_LEN (ELD_WINDOW_LEN + ELD_FRAME_LEN / 2)

/* Stream-level state for the v1 mono ELD path: the per-frame encode unit above
 * plus the delay line that supplies each frame's analysis window. */
typedef struct EldStreamState EldStreamState;

struct EldStreamState {
    EldEncodeState enc;                  /* quantizer + ICS writer state */
    float          delay[ELD_DELAY_LEN]; /* newest samples; the analysis window
                                            for the frame emitted at a hop is
                                            delay[0..ELD_WINDOW_LEN) for 512
                                            frames, delay[0..ELD480_WINDOW_LEN)
                                            for 480 frames */
    uint32_t       fed;                  /* samples shifted into delay, multiples
                                            of the frame length */
    uint32_t       realFed;              /* real (non-padding) samples shifted in */
};

/* Initialize for a mono ELD stream at sampleRate (Hz), a per-channel target
 * rate in bits/s (0 = VBR: no account steering, quality stays flat at DEFQUAL)
 * and a frame length (ELD_FRAME_LEN or ELD_FRAME_LEN_480; the latter only when
 * the build carries -Dencoder-eld-480). Resolves the scalefactor-band layout
 * for the frame length and sampleRate's samplingFrequencyIndex and prepares
 * the CoderInfo for a single long-window group; returns 1 on success, 0 when
 * that rate has no ELD table (outside samplingFrequencyIndex 3..7, i.e. below
 * 22.05 kHz or above 48 kHz) or the frame length is not available.
 * Builds the shared ELD MDCT cosine table and the quantizer lookup tables. */
int EldEncodeInit(EldEncodeState *st, unsigned long sampleRate, unsigned long bitratePerCh,
                  unsigned int frameLen);

/* Analyze one ELD_WINDOW_LEN-sample window, quantize it and write one ELD
 * frame: a single SCE ICS with no element type/tag, no END marker, no fill and
 * no byte alignment (the config-driven decoder skips any trailing bits). out
 * must hold at least ELD_ENCODE_MAX_FRAME_BYTES bytes. Returns the bytes
 * written, or -1 if st, window or out is NULL. */
int EldEncodeFrame(EldEncodeState *st, const float *window, uint8_t *out, unsigned int outSize);

/* Initialize the stream state for a mono ELD stream: resolves the band layout
 * and prepares the encode unit for the given frame length. Returns 1 on
 * success, 0 when sampleRate has no ELD table (outside 22.05-48 kHz, i.e.
 * samplingFrequencyIndex 3..7) or the frame length is not available. */
int EldStreamInit(EldStreamState *st, unsigned long sampleRate, unsigned long bitratePerCh,
                  unsigned int frameLen);

/* Shift one frame-length hop (chunk) into the analysis delay line and encode
 * one ELD frame from the completed window. realLen counts the leading samples
 * of chunk that are real input (the rest, and the all-zero flush hops, are
 * silence); it only feeds the tail-frame bound EldStreamFlush checks. out must
 * hold at least ELD_ENCODE_MAX_FRAME_BYTES bytes. Returns the bytes written for
 * this hop (0 until one hop has arrived), or -1 on a NULL argument, realLen >
 * the stream's frame length, or an output buffer smaller than one frame. */
int EldStreamFeed(EldStreamState *st, const float *chunk, unsigned int realLen,
                  uint8_t *out, unsigned int outSize);

/* After the last real sample, emit the next tail frame whose reconstructed
 * slice still overlaps real input, feeding one all-zero hop. ELD frames carry
 * no intra-stream framing, so callers muxing access units must call this once
 * per encode call and loop until it returns 0. Returns the bytes written
 * (0 when the tail is complete), or -1 on a NULL argument or an output buffer
 * too small for one frame. */
int EldStreamFlush(EldStreamState *st, uint8_t *out, unsigned int outSize);

#ifdef __cplusplus
}
#endif

#endif /* ELD_ENCODE_H */