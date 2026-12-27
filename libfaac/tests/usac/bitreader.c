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

#include "bitreader.h"
void bits_init(BitReader *bs, const uint8_t *buffer, uint32_t len)
{
    bs->buffer = buffer; bs->len = len; bs->byte_pos = 0; bs->bit_pos = 0; bs->overread = false;
}
uint32_t bits_get(BitReader *bs, uint32_t nbits)
{
    uint32_t v = 0;
    while (nbits--) {
        uint32_t bit = 0;
        if (bs->byte_pos < bs->len) {
            bit = (bs->buffer[bs->byte_pos] >> (7 - bs->bit_pos)) & 1u;
            if (++bs->bit_pos == 8) { bs->bit_pos = 0; bs->byte_pos++; }
        } else {
            bs->overread = true;
        }
        v = (v << 1) | bit;
    }
    return v;
}
void bits_skip(BitReader *bs, uint32_t nbits) { while (nbits--) bits_get(bs, 1); }
uint32_t bits_get_consumed(BitReader *bs) { return bs->byte_pos * 8 + bs->bit_pos; }
