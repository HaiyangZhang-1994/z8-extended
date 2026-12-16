/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Freestanding memory primitives exported by z8_display_lib (0x401A0000).
 */
#ifndef Z8_DISPLAY_MEM_H
#define Z8_DISPLAY_MEM_H

#include <stddef.h>

void *fx_memset(void *dst, int byte_val, size_t len);
void *fx_memcpy(void *dst, const void *src, size_t len);
void *fx_memmove(void *dst, const void *src, size_t len);
int fx_memcmp(const void *lhs, const void *rhs, size_t len);

/* Word-accelerated helpers restricted to normal cacheable DRAM buffers. */
void *fx_ram_copy(void *dst, const void *src, size_t len);
void fx_ram_zero(void *dst, size_t len);
int fx_ram_equal(const void *lhs, const void *rhs, size_t len);

#define memset fx_memset
#define memcpy fx_memcpy
#define memmove fx_memmove
#define memcmp fx_memcmp

#endif /* Z8_DISPLAY_MEM_H */
