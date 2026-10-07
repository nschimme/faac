/*
 * FAAM - Freeware Advanced Audio/Video Muxer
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

/*
 * Stream-based Tagging utilities for libfaam (iTunes ilst metadata atom writer)
 */

#include "libfaam_internal.h"

/* meta header, version/flags and the 33-byte mdir handler that precedes ilst. */
#define MFULL_PREFIX 45

typedef struct {
    uint8_t *data;
    uint32_t pos;
} ilst_buffer;
static faam_status append_ilst(void *user, const void *data, uint32_t bytes) {
    ilst_buffer *buffer = (ilst_buffer *)user;
    memcpy(buffer->data + buffer->pos, data, bytes);
    buffer->pos += bytes;
    return FAAM_OK;
}

faam_status faam_update_tags_stream(const faam_io *io, const faam_metadata *meta)
{
    if (!io || !meta) return FAAM_ERR_INVALID_ARG;
    if (!io->read || !io->write || !io->seek || !io->tell) return FAAM_ERR_UNSUPPORTED;

    faam_atom_ref moov, mdat;
    uint64_t file_size = 0;
    faam_status scan = faam_atom_scan_top(io, &moov, &mdat, &file_size);
    if (scan != FAAM_OK) return scan;
    if (moov.size < 8) return FAAM_ERR_BAD_CONTAINER;

    faam_atom_ref udta = { 0, 0 }, meta_atom = { 0, 0 }, ilst = { 0, 0 };
    int found = faam_atom_find_child(io, moov.offset + 8, moov.offset + moov.size, "udta", &udta);
    if (found > 0)
        found = faam_atom_find_child(io, udta.offset + 8, udta.offset + udta.size, "meta", &meta_atom);
    if (found > 0)
        found = faam_atom_find_child(io, meta_atom.offset + 12, meta_atom.offset + meta_atom.size, "ilst", &ilst);
    if (found == -2) return FAAM_ERR_UNSUPPORTED;
    if (found < 0) return FAAM_ERR_IO_READ;

    uint8_t *smpb = NULL;
    uint32_t smpb_len = 0;
    for (uint64_t pos = ilst.offset + 8; ilst.size >= 8 && pos + 8 <= ilst.offset + ilst.size;) {
        uint8_t hdr[8];
        if (!io->seek(io->user_data, pos) || faam_io_read_full(io, hdr, 8) != 8)
            return FAAM_ERR_IO_READ;
        uint32_t size = read_u32_be(hdr);
        if (size < 8 || size > ilst.offset + ilst.size - pos) break;
        if (!memcmp(hdr + 4, "----", 4)) {
            uint8_t *atom = (uint8_t *)AllocMemory(size);
            if (!atom) return FAAM_ERR_INSUFFICIENT_MEM;
            if (!io->seek(io->user_data, pos) || faam_io_read_full(io, atom, size) != (int32_t)size) {
                FreeMemory(atom); return FAAM_ERR_IO_READ;
            }
            bool apple = false, name = false;
            for (uint32_t off = 8; off + 12 <= size;) {
                uint32_t sub = read_u32_be(atom + off);
                if (sub < 12 || sub > size - off) break;
                if (!memcmp(atom + off + 4, "mean", 4) && sub == 28 &&
                    !memcmp(atom + off + 12, "com.apple.iTunes", 16)) apple = true;
                if (!memcmp(atom + off + 4, "name", 4) && sub == 20 &&
                    !memcmp(atom + off + 12, "iTunSMPB", 8)) name = true;
                off += sub;
            }
            if (apple && name) { smpb = atom; smpb_len = size; break; }
            FreeMemory(atom);
        }
        pos += size;
    }
    uint32_t ilst_len;
    faam_status build = faam_write_ilst(meta, NULL, smpb, smpb_len, NULL, NULL, &ilst_len);
    if (build != FAAM_OK) { FreeMemory(smpb); return build; }
    if (ilst_len > UINT32_MAX - MFULL_PREFIX) { FreeMemory(smpb); return FAAM_ERR_UNSUPPORTED; }
    /* A new meta needs its version/flags and handler ahead of the ilst; an existing
     * meta already has them, so the same buffer serves both by offset. */
    uint8_t *buf = (uint8_t *)AllocMemory(MFULL_PREFIX + ilst_len);
    if (!buf) { FreeMemory(smpb); return FAAM_ERR_INSUFFICIENT_MEM; }
    uint8_t *ilst_buf = buf + MFULL_PREFIX;
    ilst_buffer buffer = {ilst_buf, 0};
    build = faam_write_ilst(meta, NULL, smpb, smpb_len, append_ilst, &buffer, &ilst_len);
    FreeMemory(smpb);
    if (build != FAAM_OK) { FreeMemory(buf); return build; }

    uint64_t ancestors[3];
    faam_status rc;

    if (ilst.size >= 8) {
        ancestors[0] = meta_atom.offset;
        ancestors[1] = udta.offset;
        ancestors[2] = moov.offset;
        rc = faam_atom_resize(io, ilst.offset, ilst.size, ilst_buf, ilst_len,
                               ancestors, 3, &moov, &mdat, file_size);
    } else if (meta_atom.size >= 12) {
        /* No existing ilst: insert it as a new child at the end of meta's
         * current content instead of at meta_offset+12, so an existing hdlr
         * (or anything else already inside meta) isn't clobbered. */
        ancestors[0] = meta_atom.offset;
        ancestors[1] = udta.offset;
        ancestors[2] = moov.offset;
        rc = faam_atom_resize(io, meta_atom.offset + meta_atom.size, 0, ilst_buf, ilst_len,
                               ancestors, 3, &moov, &mdat, file_size);
    } else {
        write_u32_be(buf, MFULL_PREFIX + ilst_len);
        memcpy(buf + 4, "meta", 4);
        write_u32_be(buf + 8, 0); /* version/flags */
        write_u32_be(buf + 12, 33);
        memcpy(buf + 16, "hdlr", 4);
        memset(buf + 20, 0, 8);
        memcpy(buf + 28, "mdirappl", 8);
        memset(buf + 36, 0, 9);
        rc = faam_atom_append_udta_child(io, &udta, &moov, &mdat, file_size, buf, MFULL_PREFIX + ilst_len);
    }

    FreeMemory(buf);
    return rc;
}
