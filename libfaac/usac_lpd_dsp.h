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
#ifndef USAC_LPD_DSP_H
#define USAC_LPD_DSP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* The loops that take the time of speech frames. */

/* Filter order, subframe, and the block that loops go through at once. */
enum { ORDER = 16, SUB = 64, BLOCK = 16 };

/* 1/A in place for some filters at once; each y is 16 samples of memory and then
 * len, a multiple of 4. */
void SpeechAllPole(const float *a, float *y, int len, int filters);

/* out[j] = sum of f[i] x[i + j] over count terms, for one block. */
void SpeechSlide(const float *f, const float *x, int count, float *out);

/* A applied to x, which reaches back 16 more samples. Writes whole blocks. */
void SpeechAllZero(const float *a, const float *x, float *y, int len);

float SpeechDot(const float *a, const float *b, int len);

/* One of the largest; count is a multiple of 16. */
int SpeechHighest(const float *v, int count);

/* Pulses per track by codebook mode. */
enum { PULSE_MODES = 6, MAX_PULSES = 16 };
extern const uint8_t usac_track_pulses[PULSE_MODES][4];

/* Two rounds of placing one pulse at a time where the match with the target
 * gets best. h: impulse response with sharpening, d: correlation with the target. */
int SpeechSearchPulses(int mode, const float *h, const float *d, int *pos, int *sign, float *work);

/* h applied to v, which has few values other than 0. */
void SpeechRespondSparse(const float *v, const float *h, float *y);

/* Weighted distances of the first-stage filters. */
void SpeechFilterDistances(const float *want, const float *weight, float *dist);

/* What each entry of the gain codebook takes off the error: x target, y pitch
 * and c code vector after the filter. */
void SpeechGainDrops(float unit, float xy, float yy, float xc, float cc, float ycross, float *drop);

#define EMPHASIS 0.68f

/* x[-1] is the sample before. */
void SpeechPreEmphasis(const float *x, int len, float *y);

/* The same under a symmetric window. */
void SpeechWindow(const float *x, const float *half, int len, float *y);

/* Cosine of the multiples of pi / 2048 up to a right angle. */
enum { TURN = USAC_SPEECH_TURN };

/* A cosine transform of type 4 in place; len is 128, 256 or 512. */
void SpeechTransform(const float *turn, float *x, int len);

/* Power in bands of two overlapping stretches of 256 samples, 128 apart. */
enum { BANDS = 24, STRETCH = 256 };
void SpeechLoudness(const float *turn, const float *x, float level[2][BANDS]);

/* Adds to sum how unlike two such spectra are, in octaves of power in each band. */
float SpeechUnlike(const float *x, const float *y, int count, float sum);

/* The step, in octaves from low up, that lines take about want bits with, by the
 * energy of each four. The search begins at step. */
float SpeechStep(const float *energy, int count, float want, float low, float step);

/* Rounds lines, a little down; returns whether q changes. used: lines not 0. */
bool SpeechRound(const float *line, float scale, int len, int *q, int *used);

/* 1 / |A| in the middle of each band. */
enum { SHAPES = 64 };
void SpeechFilterGains(const float *turn, const float *a, float *gain);

/* Applies the weighting filter to lines, or takes it off again and scales them;
 * its gains go from g0 to g1 over the block. */
void SpeechShape(float *line, const float *g0, const float *g1, int len);
void SpeechUnshape(float *line, const float *g0, const float *g1, float gain, int len);

/* A filter from the cosines of its line spectral frequencies. */
void SpeechFilterFromCosines(const float *cosine, float *a);

/* How well want matches what is lag, lag + 1, ... samples before e + lag; writes
 * whole blocks, 0 beyond count. */
void SpeechLagScores(const float *want, const float *past, int count, float *score);

/* A symmetric polynomial of degree 2 terms at the angles with these cosines. */
void SpeechLineSpectrum(const double *half, int terms, const float *cosine, int count, float *value);

/* The nearest of the lattice points that are all even or all odd. */
void SpeechNearestPoint(const float *x, int *y);

/* Energy of each four lines; returns the largest magnitude, or 1. */
float SpeechFours(const float *line, int len, float *energy);

/* A sine slope that rises over 2 SLOPE samples around 0. */
enum { SLOPE = 128 };
static inline float SpeechSlope(const float *turn, int t) { return turn[TURN / 2 - 2 - 4 * t]; }

/* What a block after x[0] without any error adds at -1 - t. */
void SpeechPerfectRise(const float *turn, const float *x, float *rise);

#endif /* USAC_LPD_DSP_H */
