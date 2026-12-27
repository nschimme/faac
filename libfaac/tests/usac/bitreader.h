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

/* Bit reader supplied by the host project (MSB first). Reads past the end
 * return zero bits and set overread. nbits is 0..32. */
#ifndef BITREADER_H
#define BITREADER_H
#include <stdbool.h>
#include <stdint.h>
typedef struct {
    const uint8_t *buffer;
    uint32_t len;
    uint32_t byte_pos;
    uint32_t bit_pos;
    bool overread;
} BitReader;
void bits_init(BitReader *bs, const uint8_t *buffer, uint32_t len);
uint32_t bits_get(BitReader *bs, uint32_t nbits);
void bits_skip(BitReader *bs, uint32_t nbits);
uint32_t bits_get_consumed(BitReader *bs);
#endif
