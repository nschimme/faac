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

/* Forced into every source of the allocation test. */
#ifndef TEST_ALLOC_H
#define TEST_ALLOC_H
#include <stddef.h>
void *test_alloc(size_t size);
void test_free(void *block);
#define AllocMemory(size) test_alloc(size)
#define FreeMemory(block) test_free(block)
#endif
