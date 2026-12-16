/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Shared EL1 extension pointer registry bridging live_ui and pb-fix37 via
 * a single atomic slot in DRAM (Z8_NF_REGISTRY_ROOT_VA).
 * Identical copy kept in core/runtime/pb-fix37/ and modules/live-photo/src/ui/.
 */
#ifndef FX_REGISTRY_H
#define FX_REGISTRY_H

#include <stddef.h>
#include <stdint.h>
#include "z8_display_menu.h"

#define FX_REGISTRY_MAGIC       0x47525846u /* 'FXRG' */
#define FX_REGISTRY_ROOT_OFFSET 2528u

typedef struct {
    uint32_t magic;
    uint32_t bytes;
    uintptr_t live_ui;   /* Live Photo shooting UI state */
    uintptr_t playback;  /* Live Photo playback runtime (PbRuntime) */
    uint32_t menu_lock;
    uint32_t reserved;
    uintptr_t spare[4];
} FxRegistry;

static inline int fx_registry_ram(uintptr_t p, size_t n)
{
    return !(p & 7u) && p >= UINT64_C(0xa00000000) && p <= UINT64_C(0xa40000000) - n;
}

static inline FxRegistry *fx_registry(uintptr_t *slot, int create)
{
    if (!slot) {
        return 0;
    }
    uintptr_t v = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!v && create) {
        FxRegistry *r = ((void *(*)(uint32_t, uint32_t))(uintptr_t)UINT64_C(0x40d2c408))(
            (uint32_t)sizeof(FxRegistry), 0u);
        if (!r) {
            return 0;
        }
        uint8_t *b = (uint8_t *)r;
        for (size_t i = 0u; i < sizeof(*r); ++i) {
            b[i] = 0u;
        }
        r->magic = FX_REGISTRY_MAGIC;
        r->bytes = (uint32_t)sizeof(*r);
        uintptr_t z = 0u;
        if (__atomic_compare_exchange_n(slot, &z, (uintptr_t)r, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return r;
        }
        ((void (*)(void *))(uintptr_t)UINT64_C(0x40d2c448))(r);
        v = z;
    }
    if (!fx_registry_ram(v, sizeof(FxRegistry))) {
        return 0;
    }
    FxRegistry *r = (FxRegistry *)v;
    return (r->magic == FX_REGISTRY_MAGIC && r->bytes == sizeof(*r)) ? r : 0;
}

static inline int fx_registry_claim(uintptr_t *field, uintptr_t value)
{
    uintptr_t z = 0u;
    return __atomic_compare_exchange_n(field, &z, value, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

#endif /* FX_REGISTRY_H */
