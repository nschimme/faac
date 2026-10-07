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

#ifndef FAAM_STDIO_H
#define FAAM_STDIO_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "faam.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The libfaam stream callbacks over a stdio FILE, with 64-bit file offsets: seek and tell
   go through fseeko/ftello (_fseeki64/_ftelli64 on Windows) because a 32-bit long, as on
   MSVC and 32-bit Linux, cannot address a file past 2 GiB. user_data is the FILE *. */
int32_t faam_stdio_read(void *user_data, void *buf, uint32_t bytes);
int32_t faam_stdio_write(void *user_data, const void *buf, uint32_t bytes);
bool faam_stdio_seek(void *user_data, uint64_t offset);
uint64_t faam_stdio_tell(void *user_data);
bool faam_stdio_flush(void *user_data);

/* All five callbacks bound to f. */
faam_io faam_stdio_io(FILE *f);

/* Length of the file in bytes. The position is left at the start. */
bool faam_stdio_size(FILE *f, uint64_t *size);

#ifdef __cplusplus
}
#endif

#endif /* FAAM_STDIO_H */
