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

#ifndef LOUDNESS_H
#define LOUDNESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Integrated loudness of a whole program (ITU-R BS.1770-4) and its largest
   sample, in fixed memory. */
typedef struct loudness_meter loudness_meter;

/* mask: the WAVE speakers of the channels, in order. NULL without memory. */
loudness_meter *loudness_open(uint32_t sample_rate, uint16_t channels, uint32_t mask);
void loudness_close(loudness_meter *m);

/* Interleaved samples, full scale at 1.0; num counts all channels. */
void loudness_add(loudness_meter *m, const float *pcm, size_t num);

/* False when the program is too short or too quiet to have a loudness. */
bool loudness_result(const loudness_meter *m, float *lufs, float *peak_dbfs);

#ifdef __cplusplus
}
#endif
#endif
