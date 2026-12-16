/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Clean-room validator for 2D overlay scene command lists.
 */
#include "z8_display_scene.h"
#include "z8_display_mem.h"

static FxResult check_image_payload(const FxScene *scene, uint32_t offset)
{
    if (!scene->data ||
        scene->data_bytes > scene->data_capacity ||
        scene->data_bytes > FX_SCENE_DATA_BYTES) {
        return FX_BOUNDS;
    }
    if ((offset & 3u) != 0u ||
        offset > scene->data_bytes ||
        sizeof(FxSceneImage) > (size_t)(scene->data_bytes - offset)) {
        return FX_BOUNDS;
    }

    FxSceneImage hdr;
    fx_memcpy(&hdr, scene->data + offset, sizeof(hdr));

    if (hdr.format != FX_SCENE_RGBA8 || hdr.reserved != 0u) {
        return FX_ARGUMENT;
    }
    if (hdr.width == 0u || hdr.height == 0u ||
        hdr.width > FX_SCENE_EXTENT || hdr.height > FX_SCENE_EXTENT) {
        return FX_BOUNDS;
    }
    if ((hdr.pixels & 3u) != 0u || (hdr.stride & 3u) != 0u) {
        return FX_BOUNDS;
    }
    uint32_t row_bytes = hdr.width * 4u;
    if (hdr.stride < row_bytes || hdr.stride > (uint32_t)INT32_MAX) {
        return FX_BOUNDS;
    }
    if (hdr.pixels > scene->data_bytes) {
        return FX_BOUNDS;
    }
    uint64_t required = (uint64_t)(hdr.height - 1u) * (uint64_t)hdr.stride + (uint64_t)row_bytes;
    if (required > (uint64_t)(scene->data_bytes - hdr.pixels)) {
        return FX_BOUNDS;
    }
    return FX_OK;
}

FxResult fx_scene_validate(const FxScene *scene)
{
    if (!scene || !scene->commands) {
        return FX_BOUNDS;
    }
    if (scene->width == 0u || scene->height == 0u ||
        scene->width > FX_SCENE_EXTENT || scene->height > FX_SCENE_EXTENT) {
        return FX_BOUNDS;
    }
    if (scene->count == 0u ||
        scene->count > scene->capacity ||
        scene->capacity > FX_SCENE_COMMANDS) {
        return FX_BOUNDS;
    }
    if (scene->commands[0].kind != FX_SCENE_CLEAR) {
        return FX_INTEGRITY;
    }

    for (uint32_t i = 0u; i < scene->count; ++i) {
        const FxSceneCommand *cmd = &scene->commands[i];

        if (cmd->kind != FX_SCENE_IMAGE && cmd->rgb > 0xFFFFFFu) {
            return FX_BOUNDS;
        }

        if (cmd->kind == FX_SCENE_CLEAR) {
            if (i != 0u || cmd->y != 0u || cmd->glyph != 0u || cmd->scale != 0u) {
                return FX_INTEGRITY;
            }
            if (cmd->x != 0u) {
                if (cmd->x != FX_SCENE_KEEP || cmd->rgb != 0u) {
                    return FX_INTEGRITY;
                }
                if (scene->count > 1u && scene->commands[1].kind != FX_SCENE_RECT) {
                    return FX_INTEGRITY;
                }
            }
            continue;
        }

        uint32_t box_w = 0u;
        uint32_t box_h = 0u;

        switch (cmd->kind) {
        case FX_SCENE_GLYPH:
            if (cmd->glyph < 32u || cmd->glyph > 126u ||
                cmd->scale == 0u || cmd->scale > 32u) {
                return FX_BOUNDS;
            }
            box_w = 5u * cmd->scale;
            box_h = 7u * cmd->scale;
            break;

        case FX_SCENE_RECT:
            box_w = cmd->glyph;
            box_h = cmd->scale;
            if (box_w == 0u || box_h == 0u) {
                return FX_BOUNDS;
            }
            break;

        case FX_SCENE_IMAGE: {
            box_w = cmd->glyph;
            box_h = cmd->scale;
            if (box_w == 0u || box_h == 0u) {
                return FX_BOUNDS;
            }
            FxResult img_rc = check_image_payload(scene, cmd->rgb);
            if (img_rc != FX_OK) {
                return img_rc;
            }
            break;
        }

        default:
            return FX_ARGUMENT;
        }

        if (cmd->x >= scene->width || cmd->y >= scene->height ||
            box_w > scene->width - cmd->x || box_h > scene->height - cmd->y) {
            return FX_BOUNDS;
        }
    }

    return FX_OK;
}
