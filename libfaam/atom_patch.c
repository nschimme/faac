/*
 * FAAM - Freeware Advanced Audio Muxer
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
 * Shared in-place MP4 atom resize logic for libfaam's stream-based tag/chapter
 * rewriters (tag.c, chapter.c).
 *
 * The tricky part isn't finding an atom -- it's growing one safely. Writing a
 * bigger payload at the same file offset silently overwrites whatever follows
 * it (more moov content, or mdat sample data). Fixing that requires shifting
 * every trailing byte forward, and, if moov precedes mdat in the file
 * (faststart layout), correcting every stco/co64 chunk offset since those are
 * absolute file positions that just moved.
 */

#include "faac_endian.h"
#include "libfaam_internal.h"

#define FAAM_ATOM_TAIL_CHUNK 65536

/* 1: header read, 0: no complete header here (EOF or failed seek), -1: the read callback failed.
 * *wide is set for a 64-bit size header, whose size field is 16 bytes into the atom's start
 * rather than 8, so none of the in-place size arithmetic below applies to it. */
static int read_atom_hdr(const faam_io *io, uint64_t offset, char type[4], uint64_t *size, bool *wide) {
    uint8_t hdr[8];
    int32_t got = faam_io_read_at(io, offset, hdr, 8);
    if (got != 8) return got < 0 ? -1 : 0;
    memcpy(type, hdr + 4, 4);
    uint32_t sz32 = read_u32_be(hdr);
    *wide = sz32 == 1;
    if (sz32 == 1) {
        uint8_t ext[8];
        got = faam_io_read_full(io, ext, 8);
        if (got != 8) return got < 0 ? -1 : 0;
        *size = read_u64_be(ext);
    } else {
        *size = sz32;
    }
    return 1;
}

faam_status faam_atom_scan_top(const faam_io *io, faam_atom_ref *moov, faam_atom_ref *mdat, uint64_t *file_size) {
    moov->offset = moov->size = 0;
    mdat->offset = mdat->size = 0;
    uint64_t pos = 0;
    for (;;) {
        char type[4];
        uint64_t size;
        bool wide;
        int r = read_atom_hdr(io, pos, type, &size, &wide);
        if (r < 0) return FAAM_ERR_IO_READ;
        if (r && !size && !wide && memcmp(type, "mdat", 4) == 0) {
            /* Size 0: the media data runs to the end of the file and has to move with the rest. */
            uint64_t end = pos + 8;
            faam_status st = faam_io_find_end(io, &end);
            if (st != FAAM_OK) return st;
            size = end - pos;
        }
        if (!r || size < 8) break;
        if (size < (wide ? 16u : 8u) || size > UINT64_MAX - pos) return FAAM_ERR_BAD_CONTAINER;
        /* Readers parse the first moov and ignore later ones, so an edit must land in the first
         * too; the scan still runs to the end for file_size. */
        if (memcmp(type, "moov", 4) == 0 && moov->size == 0) {
            /* Growing moov rewrites its 32-bit size field, which a wide header does not have. */
            if (wide) return FAAM_ERR_UNSUPPORTED;
            moov->offset = pos; moov->size = size;
        }
        else if (memcmp(type, "mdat", 4) == 0) { mdat->offset = pos; mdat->size = size; }
        pos += size;
    }
    *file_size = pos;
    /* A moov cut short would be edited past the end of the file, leaving a gap inside it. */
    if (moov->size) {
        uint8_t last;
        int32_t got = faam_io_read_at(io, moov->offset + moov->size - 1, &last, 1);
        if (got != 1) return got < 0 ? FAAM_ERR_IO_READ : FAAM_ERR_BAD_CONTAINER;
    }
    return FAAM_OK;
}

int faam_atom_child_at(const faam_io *io, uint64_t pos, uint64_t end, char type[4], faam_atom_ref *out) {
    if (pos > end || end - pos < 8) return 0;
    uint64_t size;
    bool wide;
    int r = read_atom_hdr(io, pos, type, &size, &wide);
    if (r <= 0) return r;
    if (size < 8 || size > end - pos) return 0;
    if (wide) return -2;
    out->offset = pos;
    out->size = size;
    return 1;
}

int faam_atom_find_child(const faam_io *io, uint64_t range_start, uint64_t range_end, const char name[4], faam_atom_ref *out) {
    uint64_t pos = range_start;
    while (pos <= range_end && range_end - pos >= 8) {
        char type[4];
        uint64_t size;
        bool wide;
        int r = read_atom_hdr(io, pos, type, &size, &wide);
        if (r < 0) return -1;
        if (!r || size < 8 || size > range_end - pos) break;
        if (memcmp(type, name, 4) == 0) {
            if (wide) return -2;
            out->offset = pos;
            out->size = size;
            return 1;
        }
        pos += size;
    }
    return 0;
}

/* trak/mdia/minf/stbl are the only containers on the path down to stco/co64;
 * recursing into everything (e.g. stsd's opaque sample entries) risks
 * misparsing atom-shaped garbage in a leaf box's payload. */
static bool is_offset_table_container(const char type[4]) {
    static const char *const containers[] = { "trak", "mdia", "minf", "stbl" };
    for (size_t i = 0; i < sizeof(containers) / sizeof(containers[0]); i++) {
        if (memcmp(type, containers[i], 4) == 0) return true;
    }
    return false;
}

/* The walkers below run twice. With `highest` they write nothing: they check that every table can
 * be followed, and raise *highest to the largest 32-bit offset that would move. With NULL they
 * move the offsets by delta. */
static bool shift_chunk_offsets(const faam_io *io, uint64_t box_offset, uint64_t box_size,
                               uint32_t header_size, uint32_t entry_size, int64_t delta,
                               uint64_t from, uint32_t *highest) {
    if (box_size < header_size + 8) return false;
    uint8_t hdr[8];
    if (faam_io_read_at(io, box_offset + header_size, hdr, 8) != 8) return false;
    uint32_t count = read_u32_be(hdr + 4);
    if (count > (box_size - header_size - 8) / entry_size) return false;
    uint64_t entries_off = box_offset + header_size + 8;

    for (uint32_t i = 0; i < count; i++) {
        uint8_t buf[8];
        uint64_t off = entries_off + (uint64_t)i * entry_size;
        if (faam_io_read_at(io, off, buf, entry_size) != (int32_t)entry_size) return false;
        uint64_t val = (entry_size == 8) ? read_u64_be(buf) : read_u32_be(buf);
        /* Only data behind the insertion moved; an mdat ahead of it (moov last) stays put. */
        if (val < from) continue;
        if (highest) {
            if (entry_size == 4 && val > *highest) *highest = (uint32_t)val;
            continue;
        }
        /* Chunk offsets wrap modulo 2^64 like the rest of the file arithmetic; a signed add
         * on a corrupt offset would be undefined behavior. */
        val += (uint64_t)delta;
        if (entry_size == 8) write_u64_be(buf, val); else write_u32_be(buf, (uint32_t)val);
        if (!faam_io_write_at(io, off, buf, entry_size)) return false;
    }
    return true;
}

/* stco/co64 sit in stbl, four containers below moov (trak > mdia > minf > stbl). The walk
 * refuses deeper nests instead of skipping them: a skipped subtree could hold an stco that then
 * stays unshifted. Iterating over a fixed stack keeps a crafted nest from exhausting the C stack.
 * Depth counts from moov's children as 0, unlike the demuxer's MAX_BOX_DEPTH.
 * The trak at `skip` (0 for none) is about to be replaced, so its offsets do not count for *highest. */
#define MAX_PATCH_DEPTH 8
static bool fixup_chunk_offsets(const faam_io *io, uint64_t start, uint64_t end,
                                int64_t delta, uint64_t from, uint64_t skip, uint32_t *highest) {
    uint64_t limit[MAX_PATCH_DEPTH], skip_end = 0;
    uint32_t ignored = 0;
    unsigned depth = 0;
    uint64_t pos = start;
    for (;;) {
        if (pos > end || end - pos < 8) {
            if (depth == 0) return true;
            /* A child ends exactly where its parent resumes. */
            pos = end;
            end = limit[--depth];
            continue;
        }
        char type[4];
        uint64_t size;
        bool wide;
        if (read_atom_hdr(io, pos, type, &size, &wide) != 1 ||
            size < (wide ? 16u : 8u) || size > end - pos) return false;
        uint32_t header_size = wide ? 16u : 8u;

        if (pos == skip) skip_end = pos + size;

        if (memcmp(type, "stco", 4) == 0) {
            if (!shift_chunk_offsets(io, pos, size, header_size, 4, delta, from,
                                     highest && pos < skip_end ? &ignored : highest)) return false;
        } else if (memcmp(type, "co64", 4) == 0) {
            if (!shift_chunk_offsets(io, pos, size, header_size, 8, delta, from, highest)) return false;
        } else if (is_offset_table_container(type)) {
            if (depth == MAX_PATCH_DEPTH) return false;
            limit[depth++] = end;
            end = pos + size;
            pos += header_size;
            continue;
        }
        pos += size;
    }
}

/* Fragments name their data by absolute file position when tfhd carries a base_data_offset
 * (ffmpeg's default) and mfra indexes every moof the same way. Growing moov moves all of
 * them, so each is moved with it; libfaam's own files use default-base-is-moof and need none.
 * The first pass only validates, so a layout it cannot follow is refused before anything is
 * written. */
static bool shift_fragment_offsets(const faam_io *io, uint64_t start, uint64_t file_size, int64_t delta,
                                   uint32_t *highest)
{
    uint64_t pos = start;
    while (file_size - pos >= 8) {
        char type[4];
        uint64_t size;
        bool wide;
        if (read_atom_hdr(io, pos, type, &size, &wide) != 1 || size < (wide ? 16u : 8u) || size > file_size - pos)
            return true; /* only moof and mfra matter; what follows an unreadable box is not ours to judge */
        uint32_t header = wide ? 16u : 8u;
        if (memcmp(type, "moof", 4) == 0) {
            for (uint64_t t = pos + header; file_size - t >= 8 && t < pos + size;) {
                char tt[4];
                uint64_t tsz;
                bool tw;
                if (read_atom_hdr(io, t, tt, &tsz, &tw) != 1 || tsz < 8 || tsz > pos + size - t) return false;
                char ft[4];
                uint64_t fsz;
                uint8_t b[12];
                if (memcmp(tt, "traf", 4) == 0 && read_atom_hdr(io, t + 8, ft, &fsz, &tw) == 1 && memcmp(ft, "tfhd", 4) == 0) {
                    if (fsz < 16 || faam_io_read_at(io, t + 8 + 8, b, 4) != 4) return false;
                    if (b[3] & 1) {
                        uint64_t at = t + 8 + 16;
                        if (fsz < 24 || faam_io_read_at(io, at, b, 8) != 8) return false;
                        write_u64_be(b, read_u64_be(b) + (uint64_t)delta);
                        if (!highest && !faam_io_write_at(io, at, b, 8)) return false;
                    }
                }
                t += tsz;
            }
        } else if (memcmp(type, "mfra", 4) == 0) {
            for (uint64_t t = pos + header; file_size - t >= 8 && t < pos + size;) {
                char tt[4];
                uint64_t tsz;
                bool tw;
                if (read_atom_hdr(io, t, tt, &tsz, &tw) != 1 || tsz < 8 || tsz > pos + size - t) return false;
                if (memcmp(tt, "tfra", 4) == 0) {
                    uint8_t h[16];
                    if (tsz < 24 || faam_io_read_at(io, t + 8, h, 16) != 16) return false;
                    uint32_t wide_times = h[0] == 1, lens = read_u32_be(h + 8), n = read_u32_be(h + 12);
                    uint32_t step = (wide_times ? 16 : 8) + ((lens >> 4 & 3) + 1) + ((lens >> 2 & 3) + 1) + ((lens & 3) + 1);
                    if (n > (tsz - 24) / step) return false;
                    for (uint32_t i = 0; i < n; i++) {
                        uint64_t at = t + 24 + (uint64_t)i * step + (wide_times ? 8 : 4);
                        uint8_t v[8];
                        uint32_t w = wide_times ? 8 : 4;
                        if (faam_io_read_at(io, at, v, w) != (int32_t)w) return false;
                        if (wide_times) write_u64_be(v, read_u64_be(v) + (uint64_t)delta);
                        else {
                            uint32_t moof = read_u32_be(v);
                            if (highest && moof > *highest) *highest = moof;
                            write_u32_be(v, moof + (uint32_t)delta);
                        }
                        if (!highest && !faam_io_write_at(io, at, v, w)) return false;
                    }
                }
                t += tsz;
            }
        }
        pos += size;
    }
    return true;
}

/* Moves [start, start+len) forward by delta through buf, from the end backward so a destination
 * that overlaps its source is only written after that source has been read. */
faam_status faam_io_move_forward(const faam_io *io, uint8_t *buf, uint32_t cap,
                                 uint64_t start, uint64_t len, uint64_t delta)
{
    for (uint64_t remaining = len; remaining;) {
        uint32_t chunk = (uint32_t)(remaining < cap ? remaining : cap);
        uint64_t src = start + (remaining - chunk);
        if (faam_io_read_at(io, src, buf, chunk) != (int32_t)chunk)
            return FAAM_ERR_IO_READ;
        if (!faam_io_write_at(io, src + delta, buf, chunk))
            return FAAM_ERR_IO_WRITE;
        remaining -= chunk;
    }
    return FAAM_OK;
}

faam_status faam_atom_offsets_check(const faam_io *io, const faam_atom_ref *moov, bool offsets_move,
                                    uint64_t file_size, uint64_t from, uint64_t skip, uint32_t grow)
{
    uint32_t highest = 0;
    if (!moov || moov->size == 0) return FAAM_OK;
    if (offsets_move &&
        !fixup_chunk_offsets(io, moov->offset + 8, moov->offset + moov->size, 0, from, skip, &highest))
        return FAAM_ERR_BAD_CONTAINER;
    if (!shift_fragment_offsets(io, moov->offset + moov->size, file_size, 0, &highest)) return FAAM_ERR_BAD_CONTAINER;
    return grow > UINT32_MAX - highest ? FAAM_ERR_UNSUPPORTED : FAAM_OK;
}

faam_status faam_atom_resize(const faam_io *io,
                              uint64_t atom_offset, uint64_t old_size,
                              const uint8_t *new_atom, uint32_t new_size,
                              const uint64_t *ancestor_offsets, int num_ancestors,
                              const faam_atom_ref *moov, const faam_atom_ref *mdat,
                              uint64_t file_size)
{
    if (new_size > INT32_MAX) return FAAM_ERR_INVALID_ARGUMENT; /* one write of it must fit the callback's int32_t */
    if (new_size <= old_size) {
        uint64_t diff = old_size - new_size;
        if (!io->seek(io->user_data, atom_offset)) return FAAM_ERR_IO_WRITE;
        if (io->write(io->user_data, new_atom, new_size) != (int32_t)new_size) return FAAM_ERR_IO_WRITE;

        if (diff >= 8) {
            uint8_t free_box[8];
            write_u32_be(free_box, (uint32_t)diff);
            memcpy(free_box + 4, "free", 4);
            if (io->write(io->user_data, free_box, 8) != 8) return FAAM_ERR_IO_WRITE;
        } else if (diff > 0) {
            /* Too little slack for a free atom; fold it into this atom's own
             * declared size instead (parsers skip the leftover trailing bytes). */
            uint8_t szbuf[4];
            write_u32_be(szbuf, (uint32_t)old_size);
            if (!faam_io_write_at(io, atom_offset, szbuf, 4)) return FAAM_ERR_IO_WRITE;
        }
        return FAAM_OK;
    }

    uint64_t delta = new_size - old_size;
    uint64_t tail_start = atom_offset + old_size;

    /* The last box of a file that was cut short claims more than there is to move. Finding
     * that out after the offsets were shifted would leave them wrong. */
    uint8_t last;
    faam_status st;
    if (file_size > tail_start && faam_io_read_at(io, file_size - 1, &last, 1) != 1) {
        file_size = tail_start;
        st = faam_io_find_end(io, &file_size);
        if (st != FAAM_OK) return st;
    }

    /* mdat only moves if it starts at/after the atom being grown. When mdat
     * comes first (the common non-faststart layout this project's own muxer
     * produces), nothing in moov's sample tables is affected. A file can hold
     * data on both sides (chapter samples trail moov), so offsets are shifted
     * one by one against the insertion point. */
    bool chunks_move = mdat && mdat->size > 0 && mdat->offset >= atom_offset && moov && moov->size > 0;
    uint64_t skip = old_size ? atom_offset : 0;

    /* Validate every table and box before writing any offset, so a later bad
     * layout cannot leave earlier offsets partially adjusted. */
    st = faam_atom_offsets_check(io, moov, chunks_move, file_size, tail_start, skip, (uint32_t)delta);
    if (st != FAAM_OK) return st;
    if (chunks_move && !fixup_chunk_offsets(io, moov->offset + 8, moov->offset + moov->size,
                                            (int64_t)delta, tail_start, skip, NULL))
        return FAAM_ERR_IO_WRITE;
    if (moov && moov->size > 0 && atom_offset >= moov->offset && atom_offset <= moov->offset + moov->size &&
        !shift_fragment_offsets(io, moov->offset + moov->size, file_size, (int64_t)delta, NULL))
        return FAAM_ERR_IO_WRITE;

    uint64_t tail_len = (file_size > tail_start) ? (file_size - tail_start) : 0;
    if (tail_len > 0) {
        uint8_t *buf = (uint8_t *)AllocMemory(FAAM_ATOM_TAIL_CHUNK);
        if (!buf) return FAAM_ERR_NO_MEMORY;
        st = faam_io_move_forward(io, buf, FAAM_ATOM_TAIL_CHUNK, tail_start, tail_len, delta);
        FreeMemory(buf);
        if (st != FAAM_OK) return st;
    }

    /* Safe now: the tail has already been relocated past atom_offset+new_size. */
    if (!faam_io_write_at(io, atom_offset, new_atom, new_size))
        return FAAM_ERR_IO_WRITE;

    for (int i = 0; i < num_ancestors; i++) {
        uint8_t hdr[4];
        if (faam_io_read_at(io, ancestor_offsets[i], hdr, 4) != 4)
            return FAAM_ERR_IO_READ;
        write_u32_be(hdr, read_u32_be(hdr) + (uint32_t)delta);
        if (!faam_io_write_at(io, ancestor_offsets[i], hdr, 4))
            return FAAM_ERR_IO_WRITE;
    }

    return FAAM_OK;
}

faam_status faam_atom_insert(const faam_io *io, uint64_t at, const uint8_t *atom, uint32_t size,
                             const uint64_t *ancestor_offsets, int num_ancestors,
                             const faam_atom_ref *moov, const faam_atom_ref *mdat, uint64_t file_size)
{
    return faam_atom_resize(io, at, 0, atom, size, ancestor_offsets, num_ancestors, moov, mdat, file_size);
}

/* A new child goes at the end of its container, so the children already there must end
 * exactly where the container does; one that overruns would take the insertion into
 * its own content. */
bool faam_atom_children_fill(const faam_io *io, uint64_t pos, uint64_t end)
{
    while (pos < end) {
        uint8_t hdr[8];
        if (end - pos < 8 || faam_io_read_at(io, pos, hdr, 8) != 8) return false;
        uint32_t size = read_u32_be(hdr);
        /* A size of 0 ("to the end") leaves nowhere after it to append. */
        if (size < 8 || size > end - pos) return false;
        pos += size;
    }
    return pos == end;
}

faam_status faam_atom_append_udta_child(const faam_io *io, const faam_atom_ref *udta,
                                        const faam_atom_ref *moov, const faam_atom_ref *mdat,
                                        uint64_t file_size, const uint8_t *child, uint32_t child_len)
{
    const faam_atom_ref *parent = udta->size >= 8 ? udta : moov;
    if (!faam_atom_children_fill(io, parent->offset + 8, parent->offset + parent->size))
        return FAAM_ERR_BAD_CONTAINER;
    if (udta->size >= 8) {
        uint64_t ancestors[2] = { udta->offset, moov->offset };
        return faam_atom_insert(io, udta->offset + udta->size, child, child_len,
                                ancestors, 2, moov, mdat, file_size);
    }
    /* Other muxers omit udta when there is nothing to put in it. */
    if (child_len > UINT32_MAX - 8) return FAAM_ERR_UNSUPPORTED;
    uint32_t wrap_len = 8 + child_len;
    uint8_t *wrap = (uint8_t *)AllocMemory(wrap_len);
    if (!wrap) return FAAM_ERR_NO_MEMORY;
    write_u32_be(wrap, wrap_len);
    memcpy(wrap + 4, "udta", 4);
    memcpy(wrap + 8, child, child_len);
    uint64_t ancestors[1] = { moov->offset };
    faam_status rc = faam_atom_insert(io, moov->offset + moov->size, wrap, wrap_len,
                                      ancestors, 1, moov, mdat, file_size);
    FreeMemory(wrap);
    return rc;
}
