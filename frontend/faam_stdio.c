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

/* Must precede every system header: it widens off_t for fseeko/ftello on 32-bit POSIX. */
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include <stdio.h>
#ifndef _WIN32
#include <sys/types.h>
#endif

#include "faam_stdio.h"

int32_t faam_stdio_read(void *user_data, void *buf, uint32_t bytes)
{
    FILE *f = (FILE *)user_data;
    size_t got = fread(buf, 1, bytes, f);
    /* A short count is end of data unless the stream failed, which the library needs to hear. */
    if (got < bytes && ferror(f)) return -1;
    return (int32_t)got;
}

int32_t faam_stdio_write(void *user_data, const void *buf, uint32_t bytes)
{
    return fwrite(buf, 1, bytes, (FILE *)user_data) == bytes ? (int32_t)bytes : -1;
}

bool faam_stdio_seek(void *user_data, uint64_t offset)
{
#ifdef _WIN32
    return _fseeki64((FILE *)user_data, (__int64)offset, SEEK_SET) == 0;
#else
    return fseeko((FILE *)user_data, (off_t)offset, SEEK_SET) == 0;
#endif
}

uint64_t faam_stdio_tell(void *user_data)
{
#ifdef _WIN32
    return (uint64_t)_ftelli64((FILE *)user_data);
#else
    return (uint64_t)ftello((FILE *)user_data);
#endif
}

bool faam_stdio_flush(void *user_data)
{
    return fflush((FILE *)user_data) == 0;
}

faam_io faam_stdio_io(FILE *f)
{
    faam_io io = { f, faam_stdio_read, faam_stdio_write, faam_stdio_seek, faam_stdio_tell, faam_stdio_flush };
    return io;
}

bool faam_stdio_size(FILE *f, uint64_t *size)
{
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) != 0) return false;
    __int64 end = _ftelli64(f);
    if (_fseeki64(f, 0, SEEK_SET) != 0) return false;
#else
    if (fseeko(f, 0, SEEK_END) != 0) return false;
    off_t end = ftello(f);
    if (fseeko(f, 0, SEEK_SET) != 0) return false;
#endif
    if (end < 0) return false;
    *size = (uint64_t)end;
    return true;
}
