/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include "z8_ai_ui_abi.h"

/* One atomic GUI -> worker publication. Low word is the saved manual scene.
 * High word holds temporary edits for the current linked scene only. */
#define AF_LINK (1u << 18)
#define AF_GLOBAL (AF_LINK | 1u | Z8_AF_STRATEGY_MASK)
#define AF_VALID (1u << 19)
#define AF_REST (1u << 20) /* applied word only: Birds keep the original AF logic */
static inline uint32_t af_pack(uint32_t master, uint32_t preset, uint32_t pol,
                               uint32_t b1, uint32_t wave) {
    return AF_VALID | !!master | (preset << 1) | (!!wave << 4) |
           ((pol & 255u) << 5) | ((b1 & 31u) << 13) |
           (b1 & (Z8_AF_DEPTH_VETO | Z8_AF_STRATEGY_MASK));
}
static inline uint32_t af_scene(uint32_t v) { return (v >> 1) & 7u; }
static inline uint32_t af_pol(uint32_t v) { return (v >> 5) & 255u; }
static inline uint32_t af_b1(uint32_t v) {
    return ((v >> 13) & 31u) | (v & (Z8_AF_DEPTH_VETO | Z8_AF_STRATEGY_MASK));
}
static inline uint32_t af_wave(uint32_t v) { return (v >> 4) & 1u; }

static inline uint32_t af_link_scene(uint32_t mode) {
    switch (mode) {
    case 2: return Z8_AF_PRESET_PORTRAIT;
    case 3: return Z8_AF_PRESET_BIRD;
    case 4: case 6: return Z8_AF_PRESET_VEHICLE;
    default: return Z8_AF_PRESET_COUNT; /* Off, Auto, Birds or unknown */
    }
}

static inline uint32_t af_resolve(uint64_t state, uint32_t mode) {
    uint32_t manual = (uint32_t)state, edit = state >> 32;
    if (!(manual & AF_LINK)) return manual;
    if (edit && ((edit >> 20) & 15u) == mode)
        return (manual & AF_GLOBAL) | (edit & ~AF_GLOBAL & ~(15u << 20));
    uint32_t scene = af_link_scene(mode);
    if (scene == Z8_AF_PRESET_COUNT) return manual;
    uint32_t pol, b1;
    uint8_t wave;
    z8_af_preset_params(scene, NULL, &pol, &b1, &wave);
    return (manual & AF_GLOBAL) | af_pack(0, scene, pol, b1, wave);
}

static inline uint64_t af_edit(uint64_t state, uint32_t mode, uint32_t value) {
    if (!(state & AF_LINK)) return value;
    uint32_t manual = ((uint32_t)state & ~AF_GLOBAL) | AF_LINK | (value & AF_GLOBAL);
    return manual | ((uint64_t)(value | (mode << 20)) << 32);
}
