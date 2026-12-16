/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Device-independent 2D overlay scene command representation and validator.
 */
#ifndef Z8_DISPLAY_SCENE_H
#define Z8_DISPLAY_SCENE_H

#include "z8_display_types.h"

#define FX_SCENE_ABI            1u
#define FX_SCENE_COMMANDS       4096u
#define FX_SCENE_EXTENT         4096u
#define FX_SCENE_DATA_BYTES     (4u * 1024u * 1024u)
#define FX_SCENE_GLOBAL_PAGE    UINT32_MAX
#define FX_SCENE_KEEP           1u

#define FX_DEMO_COLUMNS         100u
#define FX_DEMO_ROWS            38u
#define FX_DEMO_CELLS           (FX_DEMO_COLUMNS * FX_DEMO_ROWS)
#define FX_DEMO_DRAW_CAPACITY   (FX_DEMO_CELLS + 64u)

enum {
    FX_SCENE_CAP_PAGE     = 1u << 0,
    FX_SCENE_CAP_GLOBAL   = 1u << 1,
    FX_SCENE_CAP_IMAGE    = 1u << 2,
    FX_SCENE_CAP_CAPACITY = 1u << 3,
    FX_SCENE_CAP_KEEP     = 1u << 4
};

enum {
    FX_SCENE_CLEAR = 1u,
    FX_SCENE_GLYPH = 2u,
    FX_SCENE_RECT  = 3u,
    FX_SCENE_IMAGE = 4u
};

enum {
    FX_DEMO_CLEAR = FX_SCENE_CLEAR,
    FX_DEMO_GLYPH = FX_SCENE_GLYPH
};

enum {
    FX_SCENE_RGBA8 = 1u
};

/* Compact 16-byte draw primitive:
 *   CLEAR : x==FX_SCENE_KEEP preserves existing surface pixels (rgb must be 0).
 *   GLYPH : ASCII code in glyph, integer scale in scale, RGB888 in rgb.
 *   RECT  : destination width in glyph, height in scale, RGB888 in rgb.
 *   IMAGE : destination width in glyph, height in scale, byte offset of
 *           FxSceneImage inside scene->data in rgb.
 */
typedef struct {
    uint16_t kind;
    uint16_t x;
    uint16_t y;
    uint16_t glyph;
    uint32_t scale;
    uint32_t rgb;
} FxSceneCommand;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t pixels;
    uint32_t reserved;
} FxSceneImage;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t capacity;
    uint32_t count;
    FxSceneCommand *commands;
    uint8_t *data;
    uint32_t data_bytes;
    uint32_t data_capacity;
} FxScene;

typedef FxSceneCommand FxDemoDraw;
typedef FxScene FxDemoScene;

_Static_assert(sizeof(FxSceneCommand) == 16u, "FxSceneCommand ABI size");
_Static_assert(sizeof(FxSceneImage) == 24u, "FxSceneImage ABI size");

FxResult fx_scene_validate(const FxScene *scene);
uint8_t fx_glyph(char ch, uint32_t row);

#endif /* Z8_DISPLAY_SCENE_H */
