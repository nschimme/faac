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

/* Opening an encoder survives the failure of any of its allocations, state for
 * parametric stereo is only there when the stream uses it, and encoding allocates
 * nothing whatever the caller passes at a time. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "faac.h"
#include "test_alloc.h"

static int calls, fail_at = -1, blocks;
static size_t live, peak;

/* Keeps the size in front of a block, as far as any type needs to be aligned. */
enum { FRONT = 32 };

void *test_alloc(size_t size)
{
    if (calls++ == fail_at)
        return NULL;
    char *p = (char *)malloc(FRONT + size);
    assert(p);
    memcpy(p, &size, sizeof(size));
    memset(p + FRONT, 0xa5, size); /* nothing may count on zeros */
    live += size;
    peak = live > peak ? live : peak;
    blocks++;
    return p + FRONT;
}

void test_free(void *block)
{
    if (!block)
        return;
    char *p = (char *)block - FRONT;
    size_t size;
    memcpy(&size, p, sizeof(size));
    live -= size;
    blocks--;
    free(p);
}

static faac_status run(enum faac_object_type object, uint32_t channels, uint32_t rate)
{
    static uint8_t out[8192];
    static int16_t pcm[2 * 2048];
    faac_encoder_info info = { .struct_size = sizeof(info) };
    faac_encoder *enc = NULL;
    faac_params p;

    calls = blocks = 0;
    live = peak = 0;
    assert(faac_params_init(&p, sizeof(p)) == FAAC_OK);
    p.sample_rate = 48000;
    p.channels = channels;
    p.object_type = object;
    p.stream_format = FAAC_STREAM_RAW;
    p.bit_rate = rate;
    faac_status status = faac_encoder_open(&p, &enc);
    if (status == FAAC_OK) {
        assert(faac_encoder_get_info(enc, &info) == FAAC_OK);
        int opened = calls;
        const uint32_t sizes[] = { info.frame_samples, info.frame_samples / 3, info.frame_samples, 1 };
        uint32_t bytes;
        for (int f = 0; f < 12; f++) {
            uint32_t samples = sizes[f % 4] * channels;
            for (uint32_t i = 0; i < samples; i++)
                pcm[i] = (int16_t)(rand() % 20000 - 10000);
            assert(faac_encoder_encode(enc, pcm, samples, out, sizeof(out), &bytes) == FAAC_OK);
        }
        do {
            assert(faac_encoder_encode(enc, NULL, 0, out, sizeof(out), &bytes) == FAAC_OK);
        } while (bytes);
        /* A drained encoder takes no more frames, and refuses input at some point. */
        faac_status status = FAAC_OK;
        for (int f = 0; f < 4 && status == FAAC_OK; f++)
            status = faac_encoder_encode(enc, pcm, info.frame_samples * channels, out, sizeof(out), &bytes);
        assert(status != FAAC_OK && bytes == 0);
        assert(calls == opened);
        faac_encoder_close(&enc);
    }
    assert(!enc && !blocks && !live);
    return status;
}

/* Returns the heap an encoder takes, 0 if this build does not have it. */
static size_t check(enum faac_object_type object, uint32_t channels, uint32_t rate)
{
    fail_at = -1;
    faac_status status = run(object, channels, rate);
    if (status != FAAC_OK) {
        assert(status == FAAC_ERR_UNSUPPORTED || channels > MAX_CHANNELS);
        return 0;
    }
    int all = calls;
    size_t need = peak;
    for (fail_at = 0; fail_at < all; fail_at++)
        assert(run(object, channels, rate) == FAAC_ERR_NO_MEMORY);
    printf("object %d, %u channels, %u bit/s: %zu bytes in %d blocks\n",
           (int)object, (unsigned)channels, (unsigned)rate, need, all);
    return need;
}

int main(void)
{
    /* With some room for other settings of the compiler and the library. */
    enum { LC_STEREO_LIMIT = 80000, HE_STEREO_LIMIT = 100000, USAC_STEREO_LIMIT = 100000 };
    assert(check(FAAC_OBJ_LC, 1, 64000));
    assert(check(FAAC_OBJ_LC, 2, 128000) < LC_STEREO_LIMIT);
    assert(check(FAAC_OBJ_HE_AAC_V1, 2, 48000) < HE_STEREO_LIMIT);
    assert(check(FAAC_OBJ_HE_AAC_V2, 2, 24000) < HE_STEREO_LIMIT);
    check(FAAC_OBJ_XHE_AAC, 1, 24000);
    assert(check(FAAC_OBJ_XHE_AAC, 2, 24000) < USAC_STEREO_LIMIT);
    assert(check(FAAC_OBJ_XHE_AAC, 2, 16000) < USAC_STEREO_LIMIT);
    assert(check(FAAC_OBJ_XHE_AAC, 2, 128000) < USAC_STEREO_LIMIT);
    return 0;
}
