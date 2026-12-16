/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Clean-room freestanding memory primitives for EL1 firmware modules.
 * Compiled with -mgeneral-regs-only and zero writable static state.
 */
#include <stddef.h>
#include <stdint.h>

void *fx_memset(void *dst, int byte_val, size_t len)
{
    uint8_t *out = (uint8_t *)dst;
    uint8_t fill = (uint8_t)byte_val;
    for (size_t i = 0u; i < len; ++i) {
        out[i] = fill;
    }
    return dst;
}

void *fx_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *out = (uint8_t *)dst;
    const uint8_t *in = (const uint8_t *)src;
    for (size_t i = 0u; i < len; ++i) {
        out[i] = in[i];
    }
    return dst;
}

void *fx_memmove(void *dst, const void *src, size_t len)
{
    uint8_t *out = (uint8_t *)dst;
    const uint8_t *in = (const uint8_t *)src;
    if (out == in || len == 0u) {
        return dst;
    }
    if ((uintptr_t)out > (uintptr_t)in && (uintptr_t)(out - in) < len) {
        for (size_t i = len; i > 0u; --i) {
            out[i - 1u] = in[i - 1u];
        }
    } else {
        for (size_t i = 0u; i < len; ++i) {
            out[i] = in[i];
        }
    }
    return dst;
}

int fx_memcmp(const void *lhs, const void *rhs, size_t len)
{
    const uint8_t *a = (const uint8_t *)lhs;
    const uint8_t *b = (const uint8_t *)rhs;
    for (size_t i = 0u; i < len; ++i) {
        if (a[i] != b[i]) {
            return (int)a[i] - (int)b[i];
        }
    }
    return 0;
}

#if defined(__clang__) || defined(__GNUC__)
typedef uint64_t z8_alias_u64_t __attribute__((__may_alias__));
#define Z8_USE_WORD_MEM 1
#endif

void *fx_ram_copy(void *dst, const void *src, size_t len)
{
    if (dst == src || len == 0u) {
        return dst;
    }
    uint8_t *out = (uint8_t *)dst;
    const uint8_t *in = (const uint8_t *)src;
#ifdef Z8_USE_WORD_MEM
    if ((((uintptr_t)out | (uintptr_t)in) & 7u) == 0u) {
        z8_alias_u64_t *wd = (z8_alias_u64_t *)out;
        const z8_alias_u64_t *ws = (const z8_alias_u64_t *)in;
        while (len >= 32u) {
            wd[0] = ws[0];
            wd[1] = ws[1];
            wd[2] = ws[2];
            wd[3] = ws[3];
            wd += 4;
            ws += 4;
            len -= 32u;
        }
        while (len >= 8u) {
            *wd++ = *ws++;
            len -= 8u;
        }
        out = (uint8_t *)wd;
        in = (const uint8_t *)ws;
    }
#endif
    while (len-- > 0u) {
        *out++ = *in++;
    }
    return dst;
}

void fx_ram_zero(void *dst, size_t len)
{
    uint8_t *out = (uint8_t *)dst;
#ifdef Z8_USE_WORD_MEM
    while (len > 0u && (((uintptr_t)out & 7u) != 0u)) {
        *out++ = 0u;
        --len;
    }
    z8_alias_u64_t *wd = (z8_alias_u64_t *)out;
    while (len >= 32u) {
        wd[0] = 0u;
        wd[1] = 0u;
        wd[2] = 0u;
        wd[3] = 0u;
        wd += 4;
        len -= 32u;
    }
    while (len >= 8u) {
        *wd++ = 0u;
        len -= 8u;
    }
    out = (uint8_t *)wd;
#endif
    while (len-- > 0u) {
        *out++ = 0u;
    }
}

int fx_ram_equal(const void *lhs, const void *rhs, size_t len)
{
    const uint8_t *a = (const uint8_t *)lhs;
    const uint8_t *b = (const uint8_t *)rhs;
#ifdef Z8_USE_WORD_MEM
    if ((((uintptr_t)a | (uintptr_t)b) & 7u) == 0u) {
        const z8_alias_u64_t *wa = (const z8_alias_u64_t *)a;
        const z8_alias_u64_t *wb = (const z8_alias_u64_t *)b;
        while (len >= 8u) {
            if (*wa++ != *wb++) {
                return 0;
            }
            len -= 8u;
        }
        a = (const uint8_t *)wa;
        b = (const uint8_t *)wb;
    }
#endif
    while (len-- > 0u) {
        if (*a++ != *b++) {
            return 0;
        }
    }
    return 1;
}

#ifdef FX_FREESTANDING
void *memcpy(void *dst, const void *src, size_t len)
{
    return fx_memcpy(dst, src, len);
}

void *memset(void *dst, int byte_val, size_t len)
{
    return fx_memset(dst, byte_val, len);
}

void *memmove(void *dst, const void *src, size_t len)
{
    return fx_memmove(dst, src, len);
}

int memcmp(const void *lhs, const void *rhs, size_t len)
{
    return fx_memcmp(lhs, rhs, len);
}
#endif
