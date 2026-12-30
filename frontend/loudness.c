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

#include <math.h>
#include <stdlib.h>
#include "input.h"
#include "k_weighting.h"
#include "loudness.h"

/* A block is 400 ms and starts every 100 ms. Blocks are counted in bins of
   0.1 LU instead of being kept for the relative gate. */
enum { STEPS = 4, BINS_PER_LU = 10, GATE = -70, BINS = 90 * BINS_PER_LU };

struct loudness_meter {
    uint16_t channels;
    uint32_t step_samples, step_pos;
    uint64_t steps;
    float step[STEPS];
    KWeighting weighting;
    struct { float weight; KWeightingState k; } ch[WAV_MAX_LAYOUT_CHANNELS];
    float peak;
    uint32_t count[BINS];
    float energy[BINS];
};

static float to_lufs(float energy) { return -0.691f + 10.0f * log10f(energy); }

/* The surrounds count 1.5 dB more and the LFE not at all. Back speakers are
   the surrounds only where there are none at the sides. */
static float speaker_weight(uint32_t speaker, uint32_t mask)
{
    const uint32_t lfe = 0x8, back = 0x30, side = 0x600;
    if (speaker == lfe) return 0.0f;
    if (speaker & (mask & side ? side : back)) return 1.41f;
    return 1.0f;
}

loudness_meter *loudness_open(uint32_t sample_rate, uint16_t channels, uint32_t mask)
{
    if (!channels || channels > WAV_MAX_LAYOUT_CHANNELS || sample_rate < 10) return NULL;
    loudness_meter *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->channels = channels;
    m->step_samples = (sample_rate + 5) / 10;
    k_weighting_design((float)sample_rate, &m->weighting);
    uint32_t left = mask;
    for (uint16_t c = 0; c < channels; c++) {
        uint32_t speaker = left & (~left + 1);
        left &= left - 1;
        m->ch[c].weight = speaker_weight(speaker, mask);
    }
    return m;
}

void loudness_close(loudness_meter *m) { free(m); }

static void end_step(loudness_meter *m)
{
    m->step_pos = 0;
    if (++m->steps >= STEPS) {
        float energy = (m->step[0] + m->step[1] + m->step[2] + m->step[3]) / ((float)STEPS * (float)m->step_samples);
        float above = energy > 0.0f ? (to_lufs(energy) - GATE) * BINS_PER_LU : 0.0f;
        if (above > 0.0f) {
            unsigned bin = above < BINS ? (unsigned)above : BINS - 1;
            m->count[bin]++;
            m->energy[bin] += energy;
        }
    }
    m->step[m->steps % STEPS] = 0.0f;
}

void loudness_add(loudness_meter *m, const float *pcm, size_t num)
{
    const KWeighting weighting = m->weighting;
    size_t frames = num / m->channels;
    while (frames) {
        uint32_t n = m->step_samples - m->step_pos;
        if (n > frames) n = (uint32_t)frames;
        for (uint16_t c = 0; c < m->channels; c++) {
            KWeightingState k = m->ch[c].k;
            float peak = m->peak, sum = 0.0f;
            for (uint32_t i = 0; i < n; i++) {
                float v = pcm[(size_t)i * m->channels + c];
                float magnitude = fabsf(v);
                /* False for a NaN, which must not spoil the rest. */
                if (!(magnitude <= 1e6f)) { v = 0.0f; magnitude = 0.0f; }
                if (magnitude > peak) peak = magnitude;
                float y = k_weighting_filter(&weighting, &k, v);
                sum += y * y;
            }
            m->peak = peak;
            m->ch[c].k = k;
            m->step[m->steps % STEPS] += m->ch[c].weight * sum;
        }
        pcm += (size_t)n * m->channels;
        frames -= n;
        m->step_pos += n;
        if (m->step_pos == m->step_samples) end_step(m);
    }
}

static float mean_above(const loudness_meter *m, unsigned bin)
{
    uint64_t count = 0;
    float energy = 0.0f;
    for (; bin < BINS; bin++) { count += m->count[bin]; energy += m->energy[bin]; }
    return count ? energy / (float)count : 0.0f;
}

bool loudness_result(const loudness_meter *m, float *lufs, float *peak_dbfs)
{
    float mean = mean_above(m, 0);
    if (mean <= 0.0f) return false;
    float gate = (to_lufs(mean) - 10.0f - GATE) * BINS_PER_LU;
    mean = mean_above(m, gate > 0.0f ? (unsigned)(gate + 0.5f) : 0);
    *lufs = to_lufs(mean);
    *peak_dbfs = 20.0f * log10f(m->peak);
    return true;
}
