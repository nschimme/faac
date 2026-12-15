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

/* Encoder-only ELD analysis filterbank. Kept in libfaac/ because libfaad never
 * decodes ELD, so nothing outside the encoder references it. */

#ifndef ELD_FILTERBANK_H
#define ELD_FILTERBANK_H

#ifdef __cplusplus
extern "C" {
#endif

/* v1 handles the 512-sample frame; the 480-sample frame is opt-in behind
 * FAAC_ENCODER_ELD_480 (-Dencoder-eld-480). The analysis MDCT length is twice
 * the frame length (the paper's N); the analysis window is twice that again,
 * its trailing frame_len/4 samples being the future-access zeros. */
#define ELD_FRAME_LEN     512
#define ELD_ANALYSIS_LEN  (2 * ELD_FRAME_LEN)
#define ELD_WINDOW_LEN    (2 * ELD_ANALYSIS_LEN)

#if FAAC_ENCODER_ELD_480
#define ELD480_FRAME_LEN     480
#define ELD480_ANALYSIS_LEN  (2 * ELD480_FRAME_LEN)
#define ELD480_WINDOW_LEN    (2 * ELD480_ANALYSIS_LEN)
#define ELD480_WINDOW_ACTIVE (ELD480_WINDOW_LEN - ELD480_FRAME_LEN / 4)
#endif

/* Builds the ELD MDCT cosine table. Call once per process before the first
 * EldAnalysisFrame, mirroring FilterBankTablesInit for the AAC-LC filterbank. */
void EldFilterBankTablesInit(void);

/* One ELD analysis frame: ELD_WINDOW_LEN input samples -> ELD_FRAME_LEN
 * spectral coefficients. Applies the analysis window, the pre-emphasis
 * difference z(n) - z(n - ELD_ANALYSIS_LEN) with even-index negation, the ELD
 * MDCT (normalization -2, PR-verified against the reference synthesis), output
 * reversal, and odd-index negation. */
void EldAnalysisFrame(const float *restrict in, float *restrict coef);

#if FAAC_ENCODER_ELD_480
/* One 480-sample ELD analysis frame: ELD480_WINDOW_LEN input samples ->
 * ELD480_FRAME_LEN spectral coefficients. Same pipeline as EldAnalysisFrame
 * at the 960-point analysis length; carries its own window table and the
 * 15x32 prime-factor transform, hence opt-in for footprint. */
void EldAnalysisFrame480(const float *restrict in, float *restrict coef);
#endif

#ifdef __cplusplus
}
#endif

#endif /* ELD_FILTERBANK_H */