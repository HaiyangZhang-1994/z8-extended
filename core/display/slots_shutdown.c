/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Pure-EL1 C64 Picture Control shutdown restore.
 * Ensures extended Picture Control selectors (>= 0x1000) never leak into
 * persistent Nikon settings on standby/power-off (ev=7).
 */
#include <stdint.h>

#define SLOTS_LIMIT_WORD   UINT64_C(0xa116d3400)
#define SLOTS_PROXY_WORDS  (SLOTS_LIMIT_WORD + 0x10u)
#define SLOTS_SELECTORS    UINT64_C(0xa02983cf8)
#define SLOTS_NATIVE_SEL   UINT64_C(0x403f96a8)
#define SLOTS_NATIVE_SET   UINT64_C(0x41015d6c)
#define SLOTS_INHERIT_KEY  0x0300122cu
#define SLOTS_MOVIE_KEY    0x0700122bu

static int nf_slots_photo_legal(uint32_t v)
{
    return v < 0x28u || (v >= 0x258u && v <= 0x25au);
}

static int nf_slots_movie_legal(uint32_t v)
{
    return v >= 50u && v <= 89u;
}

void fx_slots_shutdown(void)
{
    volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)SLOTS_PROXY_WORDS;
    const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS;
    uint32_t (*select_fn)(uint32_t) = (uint32_t (*)(uint32_t))(uintptr_t)SLOTS_NATIVE_SEL;
    uint32_t result = 0u, photo = sel[0], movie = sel[1];
    if (photo >= 0x1000u) {
        uint32_t known = w[0] >> 31, target = w[0] & 0xfffu;
        if (!known || !nf_slots_photo_legal(target)) {
            target = 0x258u;
        }
        result |= select_fn(target) == 1u ? 1u : 0x10u;
    }
    if (movie >= 0x1000u) {
        uint32_t target = w[1] & 0xfffu;
        if ((w[1] >> 31) && nf_slots_movie_legal(target)) {
            result |= select_fn(target) == 1u ? 2u : 0x20u;
        } else {
            uint32_t scratch[4] = { 0u, 0u, 0u, 0u };
            uint32_t (*set_fn)(uint32_t, uint32_t, void *) =
                (uint32_t (*)(uint32_t, uint32_t, void *))(uintptr_t)SLOTS_NATIVE_SET;
            result |= (set_fn(SLOTS_INHERIT_KEY, 1u, scratch) & 1u) ? 4u : 0x40u;
            result |= (set_fn(SLOTS_MOVIE_KEY, 0u, scratch) & 1u) ? 8u : 0x80u;
        }
    }
    w[2] = w[2] + 1u;
    w[3] = result;
}
