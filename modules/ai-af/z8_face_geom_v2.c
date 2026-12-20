/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / v2.1) HeadInd/FaceInd 3.8x Dual-Anchor Crop Geometry,
 * Photo (384x256) & Video 16:9 (384x216) Square-Pixel Coordinate Mapping,
 * and Heap-Backed Multi-Pose Z8FaceGalleryV2 (16 Persons x 8 Templates).
 *
 * Bare-metal build flags (strict scalar EL1 contract):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Hard Pure-EL1 invariants:
 *   - 0 writable .data / .bss in ROM; 0 FP; 0 SIMD; 0 Q-spills; 0 Split LL/SC.
 *   - Real-Z8 v2.1 calibrated crop rules:
 *       1) Require active FaceInd (cat 0) -> 100% skips pure back-of-head!
 *       2) Same group_id with active HeadInd (cat 2, 93.3% coverage) -> anchors
 *          vertical center & clamped scale to HeadInd (12.4% vs 46.5% drift = 3.8x!).
 *       3) Missing HeadInd (6.7%) -> FaceInd shifted -16% up (clamped >= active top).
 *       4) Adapts to Photo 3:2 (384x256) AND Video 16:9 (384x216) with square pixels.
 *   - Z8FaceGalleryV2 (17,024 B) is strictly heap-backed (NEVER touches static 0x0A1171B980!).
 */

#include "z8_face_geom_v2.h"
#include "z8_ai_async_loader.h"
#include "z8_ai_ui_abi.h"

/* ============================================================================
 * 1. Pure-Integer Utility Helpers (Zero FP, Zero Libc)
 * ============================================================================ */

static inline int32_t gm_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int32_t gm_min_i32(int32_t a, int32_t b) { return (a < b) ? a : b; }
static inline int32_t gm_max_i32(int32_t a, int32_t b) { return (a > b) ? a : b; }
static inline int32_t gm_abs_i32(int32_t a) { return (a < 0) ? -a : a; }

static void gm_zero_bytes(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

/* ============================================================================
 * 2. Photo (384x256) & Video 16:9 (384x216) Square-Pixel Coordinate Mapping
 * ============================================================================ */

int z8_face_is_video_cv_dims(int32_t cv_w, int32_t cv_h) {
    if (cv_w <= 0 || cv_h <= 0) {
        return 0;
    }
    /* Compare aspect ratio to 16:9 (1.778) vs 3:2 (1.500): midpoint ~1.64 (41/25).
     * 384x216 -> 384*25 = 9600 > 216*41 = 8856 (16:9 Video!)
     * 384x256 -> 384*25 = 9600 < 256*41 = 10496 (3:2 Photo!) */
    return ((int64_t)cv_w * 25LL > (int64_t)cv_h * 41LL) ? 1 : 0;
}

int z8_face_coord_init(
    z8_face_coord_cfg_t *cfg,
    int32_t              cv_w,
    int32_t              cv_h,
    int32_t              lv_w,
    int32_t              lv_h,
    int32_t              explicit_lv_crop_y0,
    int32_t              explicit_lv_crop_h
) {
    if (!cfg || cv_w < 16 || cv_h < 16 || lv_w < 16 || lv_h < 16) {
        return 0;
    }

    cfg->cv_w       = cv_w;
    cfg->cv_h       = cv_h;
    cfg->lv_w       = lv_w;
    cfg->lv_h       = lv_h;
    cfg->cv_crop_y0 = 0;
    cfg->cv_crop_h  = cv_h;
    cfg->lv_crop_y0 = 0;
    cfg->lv_crop_h  = lv_h;
    cfg->rot_mode   = 0u;
    cfg->_pad[0]    = 0u;
    cfg->_pad[1]    = 0u;

    int is_vid = z8_face_is_video_cv_dims(cv_w, cv_h) || z8_face_is_video_cv_dims(lv_w, lv_h);

    if (explicit_lv_crop_h > 0 && explicit_lv_crop_h <= lv_h) {
        int32_t y0 = gm_clamp_i32(explicit_lv_crop_y0, 0, lv_h - explicit_lv_crop_h);
        cfg->lv_crop_y0 = y0;
        cfg->lv_crop_h  = explicit_lv_crop_h;
        if (explicit_lv_crop_h < lv_h - 8) {
            is_vid = 1;
        }
    } else {
        /* Compute expected square-pixel LV height for the CV aspect ratio */
        int32_t expected_lv_h = (int32_t)(((int64_t)lv_w * (int64_t)cv_h + (int64_t)(cv_w / 2)) / (int64_t)cv_w);
        if (expected_lv_h < lv_h - 8 && expected_lv_h >= 16) {
            /* Case: 16:9 CV (e.g. 384x216) mapped onto full 3:2 LV scanout (1024x682 / 1280x852)
             * with centered top/bottom letterbox bars (e.g. y0=53 h=576 or y0=66 h=720). */
            cfg->lv_crop_h  = expected_lv_h;
            cfg->lv_crop_y0 = (lv_h - expected_lv_h) / 2;
            is_vid = 1;
        } else if (expected_lv_h > lv_h + 8) {
            /* Case: 3:2 CV (e.g. 384x256) mapped onto vertically cropped 16:9 LV (1024x576 / 1280x720) */
            int32_t active_cv_h = (int32_t)(((int64_t)cv_w * (int64_t)lv_h + (int64_t)(lv_w / 2)) / (int64_t)lv_w);
            if (active_cv_h >= 16 && active_cv_h < cv_h) {
                cfg->cv_crop_h  = active_cv_h;
                cfg->cv_crop_y0 = (cv_h - active_cv_h) / 2;
                is_vid = 1;
            }
        }
    }

    cfg->is_video_16_9 = is_vid ? 1u : 0u;
    return 1;
}

static inline int32_t gm_map_x(int32_t x_cv, const z8_face_coord_cfg_t *cfg) {
    return (int32_t)(((int64_t)x_cv * (int64_t)cfg->lv_w) / (int64_t)cfg->cv_w);
}

static inline int32_t gm_map_y(int32_t y_cv, const z8_face_coord_cfg_t *cfg) {
    int32_t rel = y_cv - cfg->cv_crop_y0;
    return cfg->lv_crop_y0 + (int32_t)(((int64_t)rel * (int64_t)cfg->lv_crop_h) / (int64_t)cfg->cv_crop_h);
}

void z8_face_map_part_rect(
    const z8_subject_part_t   *part,
    const z8_face_coord_cfg_t *cfg,
    z8_rect_i32_t             *out_lv
) {
    if (!part || !cfg || !out_lv) return;
    z8_rect16_t r = z8_part_get_rect(part);
    int32_t left  = (int32_t)r.x - ((int32_t)r.w / 2);
    int32_t top   = (int32_t)r.y - ((int32_t)r.h / 2);
    int32_t right = left + (int32_t)r.w;
    int32_t bot   = top  + (int32_t)r.h;

    int32_t y_min = cfg->lv_crop_y0;
    int32_t y_max = cfg->lv_crop_y0 + cfg->lv_crop_h;

    out_lv->x0 = gm_clamp_i32(gm_map_x(left,  cfg), 0, cfg->lv_w);
    out_lv->y0 = gm_clamp_i32(gm_map_y(top,   cfg), y_min, y_max);
    out_lv->x1 = gm_clamp_i32(gm_map_x(right, cfg), 0, cfg->lv_w);
    out_lv->y1 = gm_clamp_i32(gm_map_y(bot,   cfg), y_min, y_max);
}

/* Build a square ROI centered at (cx, cy) of target side length, clamped cleanly to active LV window */
static z8_rect_i32_t gm_make_square_roi(
    int32_t                    cx,
    int32_t                    cy,
    int32_t                    side,
    const z8_face_coord_cfg_t *cfg
) {
    int32_t y_min = cfg->lv_crop_y0;
    int32_t y_max = cfg->lv_crop_y0 + cfg->lv_crop_h;
    int32_t max_side = gm_min_i32(cfg->lv_w, cfg->lv_crop_h);
    if (side < 8) side = 8;
    if (side > max_side) side = max_side;

    int32_t half = side / 2;
    int32_t x0 = cx - half;
    int32_t y0 = cy - half;
    int32_t x1 = x0 + side;
    int32_t y1 = y0 + side;

    /* Shift square inside active frame bounds to preserve exact squareness whenever possible */
    if (x0 < 0) {
        x1 -= x0;
        x0 = 0;
    }
    if (x1 > cfg->lv_w) {
        x0 -= (x1 - cfg->lv_w);
        x1 = cfg->lv_w;
    }
    if (y0 < y_min) {
        y1 += (y_min - y0);
        y0 = y_min;
    }
    if (y1 > y_max) {
        y0 -= (y1 - y_max);
        y1 = y_max;
    }

    z8_rect_i32_t out;
    out.x0 = gm_clamp_i32(x0, 0, cfg->lv_w - 4);
    out.y0 = gm_clamp_i32(y0, y_min, y_max - 4);
    out.x1 = gm_clamp_i32(x1, out.x0 + 4, cfg->lv_w);
    out.y1 = gm_clamp_i32(y1, out.y0 + 4, y_max);
    return out;
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
#define Z8_GEOM_AUX_SEC __attribute__((section(".pbf462.geom"), noinline, minsize))
#else
#define Z8_GEOM_AUX_SEC
#endif

/* Unified 1D HeadInd vertical anchor + encompassment guard for any portrait/landscape axis.
 * up_is_pos: 0 when portrait UP is negative coord (-Y for rot=0, -X for rot=1);
 *            1 when portrait UP is positive coord (+X for rot=2). */
Z8_GEOM_AUX_SEC static int32_t gm_head_dual_vert_1d(
    int32_t f0, int32_t f1, int32_t h0, int32_t h1, int32_t roi_half, int up_is_pos
) {
    int32_t hlen = h1 - h0;
    int32_t hc   = (h0 + h1) / 2;
    int32_t c;
    if (!up_is_pos) {
        c = hc + (hlen * 6) / 100;
        if (f0 < c - roi_half) {
            c -= gm_min_i32((c - roi_half) - f0, hlen / 4);
        } else if (f1 > c + roi_half && f1 <= h1 + hlen / 12) {
            c += gm_min_i32(f1 - (c + roi_half), hlen / 6);
        }
    } else {
        c = hc - (hlen * 6) / 100;
        if (f1 > c + roi_half) {
            c += gm_min_i32(f1 - (c + roi_half), hlen / 4);
        } else if (f0 < c - roi_half && f0 >= h0 - hlen / 12) {
            c -= gm_min_i32((c - roi_half) - f0, hlen / 6);
        }
    }
    return c;
}

Z8_GEOM_AUX_SEC static void gm_resolve_oriented_anchor(
    const z8_face_coord_cfg_t *cfg,
    z8_face_geom_result_t     *out,
    int                        use_head_dual,
    uint8_t                    eff_rot,
    int32_t                    face_side,
    volatile Z8AiHubState     *hub
) {
    int32_t fw    = out->face_lv.x1 - out->face_lv.x0;
    int32_t fh    = out->face_lv.y1 - out->face_lv.y0;
    int32_t fcx   = (out->face_lv.x0 + out->face_lv.x1) / 2;
    int32_t fcy   = (out->face_lv.y0 + out->face_lv.y1) / 2;
    int32_t y_min = cfg->lv_crop_y0;
    int32_t y_max = cfg->lv_crop_y0 + cfg->lv_crop_h;

    if (use_head_dual) {
        int32_t hw = out->head_lv.x1 - out->head_lv.x0;
        int32_t hh = out->head_lv.y1 - out->head_lv.y0;
        int32_t head_vert  = (eff_rot != 0u) ? hw : hh;
        int32_t head_scale = (head_vert * 92 + 50) / 100;
        int32_t max_scale  = (face_side * 120 + 50) / 100;
        /* Restore context for small upright and portrait faces. With 25%
         * padding per edge, a 168 px core fits in four 64 px sampling steps
         * even after chroma rounding. Taper to the close-up cap continuously. */
        int32_t wide = (face_side * 165 + 50) / 100;
        max_scale = gm_max_i32(max_scale, gm_min_i32(wide, 168));
        int32_t anchor_side = gm_clamp_i32(head_scale, face_side, max_scale);
        int32_t roi_half = (anchor_side * 60) / 100;
        int32_t anchor_cx, anchor_cy;

        if (eff_rot == 0u) {
            anchor_cx = gm_clamp_i32(fcx, out->head_lv.x0 + hw / 6, out->head_lv.x1 - hw / 6);
            anchor_cy = gm_head_dual_vert_1d(out->face_lv.y0, out->face_lv.y1,
                                             out->head_lv.y0, out->head_lv.y1, roi_half, 0);
        } else {
            anchor_cy = gm_clamp_i32(fcy, out->head_lv.y0 + hh / 6, out->head_lv.y1 - hh / 6);
            anchor_cx = gm_head_dual_vert_1d(out->face_lv.x0, out->face_lv.x1,
                                             out->head_lv.x0, out->head_lv.x1, roi_half, (eff_rot == 2u) ? 1 : 0);
        }

        out->anchor_mode     = Z8_GEOM_ANCHOR_HEAD_DUAL;
        out->align_roi_48    = gm_make_square_roi(anchor_cx, anchor_cy, (anchor_side * 125 + 50) / 100, cfg);
        out->fallback_roi_64 = gm_make_square_roi(anchor_cx, anchor_cy, (anchor_side * 120 + 50) / 100, cfg);
        z8_rect_i32_t core   = gm_make_square_roi(anchor_cx, anchor_cy, anchor_side, cfg);
        out->crop_req.x0 = core.x0; out->crop_req.y0 = core.y0;
        out->crop_req.x1 = core.x1; out->crop_req.y1 = core.y1;
        if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
            hub->geom_head_dual_hits++;
        }
        return;
    }

    int32_t sx0 = out->face_lv.x0, sy0 = out->face_lv.y0;
    int32_t sx1 = out->face_lv.x1, sy1 = out->face_lv.y1;
    if (eff_rot == 0u) {
        int32_t d = gm_min_i32((fh * 16) / 100, gm_max_i32(0, sy0 - y_min));
        sy0 -= d; sy1 = gm_clamp_i32(sy1 - d, sy0 + 4, y_max);
    } else if (eff_rot == 2u) {
        int32_t d = gm_min_i32((fw * 16) / 100, gm_max_i32(0, cfg->lv_w - sx1));
        sx0 += d; sx1 = gm_clamp_i32(sx1 + d, sx0 + 4, cfg->lv_w);
    } else {
        int32_t d = gm_min_i32((fw * 16) / 100, gm_max_i32(0, sx0));
        sx0 -= d; sx1 = gm_clamp_i32(sx1 - d, sx0 + 4, cfg->lv_w);
    }

    int32_t anchor_cx   = (sx0 + sx1) / 2;
    int32_t anchor_cy   = (sy0 + sy1) / 2;
    int32_t anchor_side = gm_max_i32(sx1 - sx0, sy1 - sy0);
    out->anchor_mode     = Z8_GEOM_ANCHOR_FACE_FALLBACK;
    out->align_roi_48    = gm_make_square_roi(anchor_cx, anchor_cy, (anchor_side * 135 + 50) / 100, cfg);
    out->fallback_roi_64 = gm_make_square_roi(anchor_cx, anchor_cy, (anchor_side * 120 + 50) / 100, cfg);
    out->crop_req.x0 = sx0; out->crop_req.y0 = sy0;
    out->crop_req.x1 = sx1; out->crop_req.y1 = sy1;
    if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
        hub->geom_face_fallback_hits++;
    }
}

/* ============================================================================
 * 3. v2.1 HeadInd / FaceInd 3.8x Dual-Anchor Resolver
 * ============================================================================ */

z8_geom_status_t z8_face_geom_resolve_group(
    const z8_subject_db_t     *db,
    uint32_t                   group_idx,
    const z8_face_coord_cfg_t *cfg,
    z8_face_geom_result_t     *out,
    volatile Z8AiHubState     *hub
) {
    if (!db || !cfg || !out || group_idx >= Z8_MAX_GROUPS) {
        return Z8_GEOM_SKIP_INACTIVE;
    }
    gm_zero_bytes(out, (uint32_t)sizeof(*out));
    out->group_id    = -1;
    out->status      = Z8_GEOM_SKIP_INACTIVE;
    out->anchor_mode = Z8_GEOM_ANCHOR_NONE;

    const z8_subject_group_t *grp = &db->groups[group_idx];
    if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) {
        return Z8_GEOM_SKIP_INACTIVE;
    }
    out->group_id = grp->group_id;

    /* Check HeadInd availability first to distinguish pure back-of-head vs non-human group */
    int8_t head_slot = grp->part_slot[Z8_CAT_HEAD_IND];
    const z8_subject_part_t *head = (const z8_subject_part_t *)0;
    if (head_slot >= 0 && head_slot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
        const z8_subject_part_t *cand_h = &db->banks[Z8_CAT_HEAD_IND].parts[(uint32_t)head_slot];
        if (cand_h->state == Z8_SUBJ_STATE_ACTIVE && cand_h->expired_flag == 0u &&
            (cand_h->group_id < 0 || cand_h->group_id == grp->group_id)) {
            head = cand_h;
        }
    }

    /* Rule 1: REQUIRE active FaceInd (cat 0) -> 100% skips pure back-of-head (HeadInd-only)! */
    int8_t face_slot = grp->part_slot[Z8_CAT_FACE_IND];
    const z8_subject_part_t *face = (const z8_subject_part_t *)0;
    if (face_slot >= 0 && face_slot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
        const z8_subject_part_t *cand_f = &db->banks[Z8_CAT_FACE_IND].parts[(uint32_t)face_slot];
        if (cand_f->state == Z8_SUBJ_STATE_ACTIVE && cand_f->expired_flag == 0u) {
            face = cand_f;
        }
    }
    if (!face) {
        if (head) {
            out->status = Z8_GEOM_SKIP_BACK_OF_HEAD;
            if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
                hub->geom_backhead_skips++;
            }
            return Z8_GEOM_SKIP_BACK_OF_HEAD;
        }
        out->status = Z8_GEOM_SKIP_NO_FACE;
        return Z8_GEOM_SKIP_NO_FACE;
    }

    /* Map FaceInd to aspect-preserving LV pixel coordinates */
    z8_face_map_part_rect(face, cfg, &out->face_lv);
    int32_t fw = out->face_lv.x1 - out->face_lv.x0;
    int32_t fh = out->face_lv.y1 - out->face_lv.y0;
    if (fw < 4 || fh < 4) {
        out->status = Z8_GEOM_SKIP_TOO_SMALL;
        return Z8_GEOM_SKIP_TOO_SMALL;
    }

    int32_t face_side = gm_max_i32(fw, fh);

    /* Rule 2: Check whether same group_id ALSO has an active, consistent HeadInd (93.3% coverage) */
    int use_head_dual = 0;
    if (head) {
        z8_face_map_part_rect(head, cfg, &out->head_lv);
        int32_t hw = out->head_lv.x1 - out->head_lv.x0;
        int32_t hh = out->head_lv.y1 - out->head_lv.y0;
        /* A grazing overlap can belong to a neighbouring face. In that case
         * retain FaceInd and let the face-only path position the crop. */
        int32_t cx = (out->face_lv.x0 + out->face_lv.x1) / 2;
        int32_t cy = (out->face_lv.y0 + out->face_lv.y1) / 2;
        int32_t head_side = gm_max_i32(hw, hh);

        if (hw >= 4 && hh >= 4 &&
            cx >= out->head_lv.x0 && cx < out->head_lv.x1 &&
            cy >= out->head_lv.y0 && cy < out->head_lv.y1 &&
            head_side >= (face_side * 75) / 100) {
            use_head_dual = 1;
            out->has_head = 1u;
        }
    }

    /* Single-pass LEyeInd/REyeInd read (used for both landscape-fallback rot_mode & eye output) */
    int eyes_active = 0, eyes_valid_raw = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0, edx = 0, edy = 0;
    int8_t le_slot = grp->part_slot[Z8_CAT_LEYE_IND];
    int8_t re_slot = grp->part_slot[Z8_CAT_REYE_IND];
    if (le_slot >= 0 && le_slot < (int8_t)Z8_MAX_PARTS_PER_CAT &&
        re_slot >= 0 && re_slot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
        const z8_subject_part_t *le = &db->banks[Z8_CAT_LEYE_IND].parts[(uint32_t)le_slot];
        const z8_subject_part_t *re = &db->banks[Z8_CAT_REYE_IND].parts[(uint32_t)re_slot];
        if (le->state == Z8_SUBJ_STATE_ACTIVE && re->state == Z8_SUBJ_STATE_ACTIVE &&
            le->expired_flag == 0u && re->expired_flag == 0u) {
            eyes_active = 1;
            z8_rect16_t lr = z8_part_get_rect(le);
            z8_rect16_t rr = z8_part_get_rect(re);
            if (lr.x > 0 && lr.y > 0 && rr.x > 0 && rr.y > 0 &&
                lr.x < cfg->cv_w && lr.y < cfg->cv_h &&
                rr.x < cfg->cv_w && rr.y < cfg->cv_h) {
                eyes_valid_raw = 1;
                lx = gm_map_x((int32_t)lr.x, cfg);
                ly = gm_map_y((int32_t)lr.y, cfg);
                rx = gm_map_x((int32_t)rr.x, cfg);
                ry = gm_map_y((int32_t)rr.y, cfg);
                edx = gm_abs_i32(rx - lx);
                edy = gm_abs_i32(ry - ly);
            }
        }
    }

    uint8_t eff_rot = z8_face_resolve_rotation(cfg->rot_mode, out, lx, ly, rx, ry);
    out->rot_mode = eff_rot;

    gm_resolve_oriented_anchor(cfg, out, use_head_dual, eff_rot, face_side, hub);

    /* Eye extraction with strict (0,0), bounds & geometric plausibility filtering */
    out->crop_req.has_eyes = 0;
    if (eyes_active) {
        if (eyes_valid_raw) {
            int32_t eye_span = gm_max_i32(edx, edy);
            int in_roi = (lx >= out->align_roi_48.x0 && lx <= out->align_roi_48.x1 &&
                          ly >= out->align_roi_48.y0 && ly <= out->align_roi_48.y1 &&
                          rx >= out->align_roi_48.x0 && rx <= out->align_roi_48.x1 &&
                          ry >= out->align_roi_48.y0 && ry <= out->align_roi_48.y1);
            /* r124: allow arbitrary roll including 90-deg vertical portrait (dy > dx) while still filtering collapsed/OOB eyes! */
            if (in_roi && eye_span >= 4) {
                out->crop_req.leye_x   = lx;
                out->crop_req.leye_y   = ly;
                out->crop_req.reye_x   = rx;
                out->crop_req.reye_y   = ry;
                out->crop_req.has_eyes = 1;
            } else {
                out->eyes_filtered = 1u;
                if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
                    hub->geom_zero_eye_filters++;
                }
            }
        } else {
            out->eyes_filtered = 1u;
            if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
                hub->geom_zero_eye_filters++;
            }
        }
    }

    out->status = Z8_GEOM_OK;
    return Z8_GEOM_OK;
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
#define Z8_GEOM_R124_SECTION __attribute__((section(".hil_ctrl.r124.geom"), noinline))
static inline int gm_r124_multi_lock_enabled(void) {
    const volatile Z8AiUiState *u = (const volatile Z8AiUiState *)(uintptr_t)Z8_AI_UI_STATE_VA;
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) != Z8_AI_UI_STATE_MAGIC) {
        return 1;
    }
    return z8_ai_ui_r124_feat_enabled(u, Z8_ENROLL_R124_FEAT_MULTI_LOCK);
}
#else
#define Z8_GEOM_R124_SECTION
static uint32_t g_gm_host_r124_mask = 0u;
void z8_face_geom_set_host_r124_mask(uint32_t mask) {
    g_gm_host_r124_mask = mask;
}
static inline int gm_r124_multi_lock_enabled(void) {
    return z8_enroll_r124_feat_bit_on(g_gm_host_r124_mask, Z8_ENROLL_R124_FEAT_MULTI_LOCK);
}
#endif

typedef struct gm_cand_meta {
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
    int32_t area;
    int32_t group_id;
    uint8_t group_idx;
    uint8_t tier;
    uint8_t _pad[2];
} gm_cand_meta_t;

Z8_GEOM_R124_SECTION static int gm_extract_ref_box_lv(
    const z8_subject_db_t     *db,
    const z8_subject_group_t  *grp,
    const z8_face_coord_cfg_t *cfg,
    z8_rect_i32_t             *out_lv
) {
    /* Prefer HeadInd (cat 2) for split Head<->Face overlap; fall back to LEye/REye if Head absent */
    for (uint32_t c = 0u; c < 3u; ++c) {
        uint32_t cat = (c == 0u) ? (uint32_t)Z8_CAT_HEAD_IND
                     : (c == 1u) ? (uint32_t)Z8_CAT_LEYE_IND
                                 : (uint32_t)Z8_CAT_REYE_IND;
        int8_t slot = grp->part_slot[cat];
        if (slot < 0 || slot >= (int8_t)Z8_MAX_PARTS_PER_CAT) continue;
        const z8_subject_part_t *p = &db->banks[cat].parts[(uint32_t)slot];
        if (p->state != Z8_SUBJ_STATE_ACTIVE || p->expired_flag != 0u) continue;
        if (p->group_id >= 0 && p->group_id != grp->group_id) continue;
        z8_face_map_part_rect(p, cfg, out_lv);
        int32_t w = out_lv->x1 - out_lv->x0;
        int32_t h = out_lv->y1 - out_lv->y0;
        int32_t min_d = (c == 0u) ? 4 : 1;
        if (w >= min_d && h >= min_d) {
            return 1;
        }
    }
    return 0;
}

Z8_GEOM_R124_SECTION static int32_t gm_find_best_overlap(
    const gm_cand_meta_t *cands,
    uint32_t              cnt,
    const z8_rect_i32_t  *ref
) {
    int32_t rw = ref->x1 - ref->x0;
    int32_t rh = ref->y1 - ref->y0;
    if (rw <= 0 || rh <= 0) return -1;
    int64_t ref_area = (int64_t)rw * (int64_t)rh;
    int32_t best_i = -1;
    int64_t best_score = 0;

    for (uint32_t i = 0u; i < cnt; ++i) {
        int32_t ix0 = gm_max_i32(cands[i].x0, ref->x0);
        int32_t iy0 = gm_max_i32(cands[i].y0, ref->y0);
        int32_t ix1 = gm_min_i32(cands[i].x1, ref->x1);
        int32_t iy1 = gm_min_i32(cands[i].y1, ref->y1);
        if (ix1 <= ix0 || iy1 <= iy0) continue;

        int64_t inter = (int64_t)(ix1 - ix0) * (int64_t)(iy1 - iy0);
        int64_t farea = (int64_t)cands[i].area;
        if (farea <= 0) continue;

        int32_t fcx = (cands[i].x0 + cands[i].x1) / 2;
        int32_t fcy = (cands[i].y0 + cands[i].y1) / 2;
        int center_in = (fcx >= ref->x0 && fcx <= ref->x1 &&
                         fcy >= ref->y0 && fcy <= ref->y1) ? 1 : 0;

        int64_t score = 0;
        if (ref_area * 2LL >= farea) {
            if (!center_in && inter * 4LL < farea) continue;
            int64_t uni = farea + ref_area - inter;
            if (uni <= 0) continue;
            score = (inter * 1024LL) / uni;
            if (center_in) score += 256LL;
        } else {
            if (inter * 2LL < ref_area) continue;
            score = (inter * 1024LL) / ref_area;
        }
        if (score > best_score) {
            best_score = score;
            best_i = (int32_t)i;
        }
    }
    return best_i;
}

Z8_GEOM_R124_SECTION uint32_t z8_face_geom_collect_prioritized(
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *cfg,
    z8_face_geom_result_t     *out_results,
    uint32_t                   max_results,
    int32_t                    manual_lock_gid,
    int32_t                    af_selected_gid,
    uint32_t                  *out_total_faces,
    volatile Z8AiHubState     *hub
) {
    if (out_total_faces) *out_total_faces = 0u;
    if (!db || !cfg) {
        return 0u;
    }
    if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
        if (cfg->is_video_16_9) {
            hub->geom_video_frames++;
        } else {
            hub->geom_photo_frames++;
        }
    }

    gm_cand_meta_t cands[Z8_MAX_GROUPS];
    uint32_t total_faces = 0u;
    int has_man_exact = 0, has_af_exact = 0, has_pri_exact = 0;
    int has_man_ref   = 0, has_af_ref   = 0, has_pri_ref   = 0;
    z8_rect_i32_t man_ref_lv = { 0, 0, 0, 0 };
    z8_rect_i32_t af_ref_lv  = { 0, 0, 0, 0 };
    z8_rect_i32_t pri_ref_lv = { 0, 0, 0, 0 };

    /* Pass 1: scan ALL 26 SubjectDb groups so crowds >6 never drop AF/manual targets or miscount! */
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) {
            continue;
        }

        int8_t face_slot = grp->part_slot[Z8_CAT_FACE_IND];
        const z8_subject_part_t *face = (const z8_subject_part_t *)0;
        if (face_slot >= 0 && face_slot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
            const z8_subject_part_t *cand_f = &db->banks[Z8_CAT_FACE_IND].parts[(uint32_t)face_slot];
            if (cand_f->state == Z8_SUBJ_STATE_ACTIVE && cand_f->expired_flag == 0u) {
                face = cand_f;
            }
        }

        if (!face) {
            int8_t head_slot = grp->part_slot[Z8_CAT_HEAD_IND];
            if (head_slot >= 0 && head_slot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                const z8_subject_part_t *cand_h = &db->banks[Z8_CAT_HEAD_IND].parts[(uint32_t)head_slot];
                if (cand_h->state == Z8_SUBJ_STATE_ACTIVE && cand_h->expired_flag == 0u &&
                    (cand_h->group_id < 0 || cand_h->group_id == grp->group_id)) {
                    if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
                        hub->geom_backhead_skips++;
                    }
                }
            }
            int is_man = (manual_lock_gid >= 0 && grp->group_id == manual_lock_gid);
            int is_af  = (af_selected_gid >= 0 && grp->group_id == af_selected_gid);
            int is_pri = (grp->selection_rank == Z8_RANK_PRIMARY);
            if (is_man || is_af || is_pri) {
                z8_rect_i32_t rbox;
                if (gm_extract_ref_box_lv(db, grp, cfg, &rbox)) {
                    if (is_man && !has_man_ref) { man_ref_lv = rbox; has_man_ref = 1; }
                    if (is_af  && !has_af_ref)  { af_ref_lv  = rbox; has_af_ref  = 1; }
                    if (is_pri && !has_pri_ref) { pri_ref_lv = rbox; has_pri_ref = 1; }
                }
            }
            continue;
        }

        z8_rect_i32_t flv;
        z8_face_map_part_rect(face, cfg, &flv);
        int32_t fw = flv.x1 - flv.x0;
        int32_t fh = flv.y1 - flv.y0;
        if (fw < 4 || fh < 4) {
            continue;
        }

        int64_t area64 = (int64_t)fw * (int64_t)fh;
        int32_t area   = (area64 > INT32_MAX) ? INT32_MAX : (int32_t)area64;

        uint8_t tier = 0u;
        if (manual_lock_gid >= 0 && grp->group_id == manual_lock_gid) {
            has_man_exact = 1;
            tier = 6u;
        }
        if (af_selected_gid >= 0 && grp->group_id == af_selected_gid) {
            has_af_exact = 1;
            if (tier < 4u) tier = 4u;
        }
        if (grp->selection_rank == Z8_RANK_PRIMARY) {
            has_pri_exact = 1;
            if (tier < 2u) tier = 2u;
        }

        gm_cand_meta_t *cm = &cands[total_faces++];
        cm->x0        = flv.x0;
        cm->y0        = flv.y0;
        cm->x1        = flv.x1;
        cm->y1        = flv.y1;
        cm->area      = area;
        cm->group_id  = grp->group_id;
        cm->group_idx = (uint8_t)g;
        cm->tier      = tier;
        cm->_pad[0]   = 0u;
        cm->_pad[1]   = 0u;
    }

    if (out_total_faces) *out_total_faces = total_faces;
    if (total_faces == 0u || !out_results || max_results == 0u) {
        return 0u;
    }

    /* Resolve Nikon split HeadInd/FaceInd targets via spatial overlap when exact gid lacked FaceInd */
    if (!has_man_exact && has_man_ref) {
        int32_t bi = gm_find_best_overlap(cands, total_faces, &man_ref_lv);
        if (bi >= 0 && cands[bi].tier < 5u) cands[bi].tier = 5u;
    }
    if (!has_af_exact && has_af_ref) {
        int32_t bi = gm_find_best_overlap(cands, total_faces, &af_ref_lv);
        if (bi >= 0 && cands[bi].tier < 3u) cands[bi].tier = 3u;
    }
    if (!has_pri_exact && has_pri_ref) {
        int32_t bi = gm_find_best_overlap(cands, total_faces, &pri_ref_lv);
        if (bi >= 0 && cands[bi].tier < 1u) cands[bi].tier = 1u;
    }

    /* Pass 2: partial selection sort for top max_results by (tier DESC, area DESC, group_idx ASC) */
    uint32_t keep = (total_faces < max_results) ? total_faces : max_results;
    for (uint32_t i = 0u; i < keep; ++i) {
        uint32_t best = i;
        for (uint32_t j = i + 1u; j < total_faces; ++j) {
            int better = 0;
            if (cands[j].tier > cands[best].tier) {
                better = 1;
            } else if (cands[j].tier == cands[best].tier) {
                if (cands[j].area > cands[best].area) {
                    better = 1;
                } else if (cands[j].area == cands[best].area &&
                           cands[j].group_idx < cands[best].group_idx) {
                    better = 1;
                }
            }
            if (better) best = j;
        }
        if (best != i) {
            gm_cand_meta_t tmp = cands[i];
            cands[i]    = cands[best];
            cands[best] = tmp;
        }
    }

    uint32_t n = 0u;
    for (uint32_t i = 0u; i < keep; ++i) {
        if (z8_face_geom_resolve_group(db, (uint32_t)cands[i].group_idx, cfg, &out_results[n], hub) == Z8_GEOM_OK) {
            n++;
        }
    }
    return n;
}

Z8_GEOM_R124_SECTION uint32_t z8_face_geom_collect_all(
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *cfg,
    z8_face_geom_result_t     *out_results,
    uint32_t                   max_results,
    volatile Z8AiHubState     *hub
) {
    if (!db || !cfg || !out_results || max_results == 0u) {
        return 0u;
    }
    if (!gm_r124_multi_lock_enabled()) {
        /* Legacy r123 fallback (runtime USB ablation toggle OFF) */
        if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
            if (cfg->is_video_16_9) {
                hub->geom_video_frames++;
            } else {
                hub->geom_photo_frames++;
            }
        }
        uint32_t n = 0u;
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS && n < max_results; ++g) {
            if (z8_face_geom_resolve_group(db, g, cfg, &out_results[n], hub) == Z8_GEOM_OK) {
                n++;
            }
        }
        return n;
    }
    int32_t man_gid = -1;
    int32_t af_gid  = -1;
#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
    if (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_RUN_STATE == 2u) {
        af_gid = *(const volatile int32_t *)(uintptr_t)Z8_DRAM_SS_SELECTED_GROUP_ID;
        uint8_t  man_act = *(const volatile uint8_t  *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_ACTIVE;
        uint32_t man_ovr = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_OVERRIDE_STATE;
        uint32_t man_rsn = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_REASON;
        if (man_act != 0u || (man_ovr == 2u && man_rsn == 2u)) {
            man_gid = *(const volatile int32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_LOCK_GROUP_ID;
        }
    }
#endif
    return z8_face_geom_collect_prioritized(
        db, cfg, out_results, max_results, man_gid, af_gid, (uint32_t *)0, hub
    );
}

/* ============================================================================
 * 4. Heap-Backed Multi-Pose Face Gallery V2 (16 Persons x 8 Templates)
 * ============================================================================ */

void z8_face_gallery_v2_init(Z8FaceGalleryV2 *gal, uint32_t embed_dim, uint32_t model_fp) {
    if (!gal) return;
    gm_zero_bytes(gal, (uint32_t)sizeof(*gal));
    if (embed_dim != 64u && embed_dim != 128u) {
        embed_dim = 64u;
    }
    gal->magic             = Z8_FACE_GALLERY_V2_MAGIC;
    gal->version           = Z8_FACE_GALLERY_V2_VERSION;
    gal->model_fingerprint = model_fp;
    gal->person_count      = 0u;
    gal->embed_dim         = embed_dim;
    gal->max_templates     = Z8_FACE_V2_MAX_TEMPLATES;
    z8_face_gallery_v2_seal_crc(gal);
}

void z8_face_gallery_v2_seal_crc(Z8FaceGalleryV2 *gal) {
    if (!gal) return;
    gal->crc32 = z8_ai_crc32_buf((const uint8_t *)gal->persons, (uint32_t)sizeof(gal->persons));
}

int z8_face_gallery_v2_verify_crc(const Z8FaceGalleryV2 *gal) {
    if (!gal) return 0;
    if (gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        gal->version != Z8_FACE_GALLERY_V2_VERSION ||
        gal->person_count > Z8_FACE_V2_MAX_PERSONS ||
        (gal->embed_dim != 64u && gal->embed_dim != 128u) ||
        gal->max_templates != Z8_FACE_V2_MAX_TEMPLATES) {
        return 0;
    }
    uint32_t calc = z8_ai_crc32_buf((const uint8_t *)gal->persons, (uint32_t)sizeof(gal->persons));
    return (calc == gal->crc32) ? 1 : 0;
}

void z8_face_gallery_v2_stamp_bundle(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    uint32_t         facenp_fp,
    uint32_t         a1a_fp,
    uint32_t         land5_fp
) {
    if (!gal || person_idx >= Z8_FACE_V2_MAX_PERSONS) return;
    uint32_t pbit = (1u << person_idx);
    if (facenp_fp != 0u) {
        if (gal->reserved[0] != facenp_fp) {
            gal->reserved[0] = facenp_fp;
            gal->reserved[1] = 0u;
        }
        gal->reserved[1] |= pbit;
        uint32_t en_mask = 0u;
        uint32_t np = gal->person_count;
        if (np > Z8_FACE_V2_MAX_PERSONS) np = Z8_FACE_V2_MAX_PERSONS;
        for (uint32_t i = 0u; i < np; ++i) {
            if (gal->persons[i].enabled) en_mask |= (1u << i);
        }
        if (en_mask != 0u && (gal->reserved[1] & en_mask) == en_mask) {
            gal->model_fingerprint = facenp_fp;
        }
    }
    if (a1a_fp != 0u || land5_fp != 0u) {
        if (gal->reserved[Z8_FACE_V2_RSV_BUNDLE_MAGIC] != Z8_FACE_V2_BUNDLE_MAGIC) {
            gal->reserved[Z8_FACE_V2_RSV_BUNDLE_MAGIC] = Z8_FACE_V2_BUNDLE_MAGIC;
            gal->reserved[Z8_FACE_V2_RSV_A1A_FP]       = 0u;
            gal->reserved[Z8_FACE_V2_RSV_LAND5_FP]     = 0u;
            gal->reserved[Z8_FACE_V2_RSV_A1A_MASK]     = 0u;
            gal->reserved[Z8_FACE_V2_RSV_LAND5_MASK]   = 0u;
            gal->reserved[Z8_FACE_V2_RSV_BUNDLE_FLAGS] = 0u;
        }
        if (a1a_fp != 0u) {
            if (gal->reserved[Z8_FACE_V2_RSV_A1A_FP] != a1a_fp) {
                gal->reserved[Z8_FACE_V2_RSV_A1A_FP]   = a1a_fp;
                gal->reserved[Z8_FACE_V2_RSV_A1A_MASK] = 0u;
            }
            gal->reserved[Z8_FACE_V2_RSV_A1A_MASK]     |= pbit;
            gal->reserved[Z8_FACE_V2_RSV_BUNDLE_FLAGS] |= Z8_FACE_BFLAG_A1A_BOUND;
        }
        if (land5_fp != 0u) {
            if (gal->reserved[Z8_FACE_V2_RSV_LAND5_FP] != land5_fp) {
                gal->reserved[Z8_FACE_V2_RSV_LAND5_FP]   = land5_fp;
                gal->reserved[Z8_FACE_V2_RSV_LAND5_MASK] = 0u;
            }
            gal->reserved[Z8_FACE_V2_RSV_LAND5_MASK]   |= pbit;
            gal->reserved[Z8_FACE_V2_RSV_BUNDLE_FLAGS] |= Z8_FACE_BFLAG_LAND5_BOUND;
        }
    }
}

void z8_face_gallery_v2_audit_bundle(
    const Z8FaceGalleryV2  *gal,
    uint32_t                person_idx,
    uint32_t                facenp_fp,
    uint32_t                a1a_fp,
    uint32_t                land5_fp,
    z8_face_bundle_audit_t *out
) {
    if (!out) return;
    out->fn_match           = 0u;
    out->a1a_match          = 0u;
    out->land5_match        = 0u;
    out->trusted_for_enroll = 0u;
    out->status_flags       = Z8_FACE_BAUDIT_FN_MISMATCH | Z8_FACE_BAUDIT_A1A_MISMATCH;
    if (!gal || person_idx >= Z8_FACE_V2_MAX_PERSONS || gal->magic != Z8_FACE_GALLERY_V2_MAGIC) {
        return;
    }

    uint32_t pbit = (1u << person_idx);
    uint32_t flags = Z8_FACE_BAUDIT_OK;

    int fn_ok = 0;
    if (facenp_fp != 0u) {
        fn_ok = ((gal->model_fingerprint != 0u && gal->model_fingerprint == facenp_fp) ||
                 (gal->reserved[0] != 0u && gal->reserved[0] == facenp_fp &&
                  (gal->reserved[1] & pbit) != 0u));
    }
    if (!fn_ok) flags |= Z8_FACE_BAUDIT_FN_MISMATCH;

    int has_bundle = (gal->reserved[Z8_FACE_V2_RSV_BUNDLE_MAGIC] == Z8_FACE_V2_BUNDLE_MAGIC);
    int a1a_ok = 1;
    int l5_ok  = 1;

    if (!has_bundle) {
        flags |= Z8_FACE_BAUDIT_LEGACY_UNBOUND;
        /* Legacy gallery only bound FACENP. Keep existing A1A v1 functional with zero regression;
         * if FACENP itself mismatched, also fail-close enrollment trust. */
        a1a_ok = (a1a_fp != 0u) ? 1 : 0;
        l5_ok  = 1;
    } else {
        uint32_t bflags = gal->reserved[Z8_FACE_V2_RSV_BUNDLE_FLAGS];
        if ((bflags & Z8_FACE_BFLAG_A1A_BOUND) != 0u && gal->reserved[Z8_FACE_V2_RSV_A1A_FP] != 0u) {
            a1a_ok = (a1a_fp != 0u &&
                      gal->reserved[Z8_FACE_V2_RSV_A1A_FP] == a1a_fp &&
                      (gal->reserved[Z8_FACE_V2_RSV_A1A_MASK] & pbit) != 0u) ? 1 : 0;
            if (!a1a_ok) flags |= Z8_FACE_BAUDIT_A1A_MISMATCH;
        }
        if ((bflags & Z8_FACE_BFLAG_LAND5_BOUND) != 0u && gal->reserved[Z8_FACE_V2_RSV_LAND5_FP] != 0u) {
            l5_ok = (land5_fp != 0u &&
                     gal->reserved[Z8_FACE_V2_RSV_LAND5_FP] == land5_fp &&
                     (gal->reserved[Z8_FACE_V2_RSV_LAND5_MASK] & pbit) != 0u) ? 1 : 0;
            if (!l5_ok) flags |= Z8_FACE_BAUDIT_LAND5_MISMATCH;
        }
    }

    out->fn_match           = (uint8_t)(fn_ok ? 1u : 0u);
    out->a1a_match          = (uint8_t)(a1a_ok ? 1u : 0u);
    out->land5_match        = (uint8_t)(l5_ok ? 1u : 0u);
    out->trusted_for_enroll = (uint8_t)((fn_ok && a1a_ok && l5_ok) ? 1u : 0u);
    out->status_flags       = flags;
}

int z8_face_gallery_v2_from_v1(const z8_face_gallery_t *v1, Z8FaceGalleryV2 *v2) {
    if (!v1 || !v2) return 0;
    if (v1->magic != Z8_FACE_GALLERY_MAGIC ||
        v1->version != Z8_FACE_GALLERY_VERSION ||
        v1->person_count > Z8_FACE_MAX_PERSONS) {
        return 0;
    }

    z8_face_gallery_v2_init(v2, Z8_FACE_EMBED_DIM, v1->model_fingerprint);
    v2->person_count = v1->person_count;

    for (uint32_t p = 0u; p < v1->person_count; ++p) {
        const z8_face_person_t *src = &v1->persons[p];
        z8_face_person_v2_t    *dst = &v2->persons[p];
        uint32_t tcnt = (src->template_count <= Z8_FACE_MAX_TEMPLATES)
                      ? (uint32_t)src->template_count
                      : Z8_FACE_MAX_TEMPLATES;

        dst->enabled           = src->enabled;
        dst->priority_rank     = src->priority_rank;
        dst->template_count    = (uint8_t)tcnt;
        dst->embed_dim         = (uint8_t)Z8_FACE_EMBED_DIM;
        dst->custom_thresh_q15 = src->custom_thresh_q15;

        for (uint32_t i = 0u; i < 8u; ++i) {
            dst->label[i] = src->label[i];
        }
        for (uint32_t t = 0u; t < tcnt; ++t) {
            dst->pose_tags[t] = (uint8_t)t;
            for (uint32_t d = 0u; d < Z8_FACE_EMBED_DIM; ++d) {
                dst->templates[t][d] = src->templates[t][d];
            }
        }
    }

    z8_face_gallery_v2_seal_crc(v2);
    return 1;
}

int z8_face_gallery_v2_to_v1(const Z8FaceGalleryV2 *v2, z8_face_gallery_t *v1) {
    if (!v2 || !v1 || !z8_face_gallery_v2_verify_crc(v2) || v2->embed_dim != Z8_FACE_EMBED_DIM) {
        return 0;
    }

    gm_zero_bytes(v1, (uint32_t)sizeof(*v1));
    v1->magic             = Z8_FACE_GALLERY_MAGIC;
    v1->version           = Z8_FACE_GALLERY_VERSION;
    v1->model_fingerprint = v2->model_fingerprint;
    v1->person_count      = v2->person_count;

    for (uint32_t p = 0u; p < v2->person_count; ++p) {
        const z8_face_person_v2_t *src = &v2->persons[p];
        z8_face_person_t          *dst = &v1->persons[p];
        uint32_t tcnt = (src->template_count <= Z8_FACE_MAX_TEMPLATES)
                      ? (uint32_t)src->template_count
                      : Z8_FACE_MAX_TEMPLATES;
        dst->enabled           = src->enabled;
        dst->priority_rank     = src->priority_rank;
        dst->template_count    = (uint8_t)tcnt;
        dst->custom_thresh_q15 = src->custom_thresh_q15;
        for (uint32_t i = 0u; i < 8u; ++i) {
            dst->label[i] = src->label[i];
        }
        for (uint32_t t = 0u; t < tcnt; ++t) {
            for (uint32_t d = 0u; d < Z8_FACE_EMBED_DIM; ++d) {
                dst->templates[t][d] = src->templates[t][d];
            }
        }
    }

    v1->crc32 = z8_ai_crc32_buf((const uint8_t *)v1->persons, (uint32_t)sizeof(v1->persons));
    return 1;
}

int z8_face_gallery_v2_add_template(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    const int8_t    *embed,
    uint8_t          pose_tag
) {
    if (!gal || !embed || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        person_idx >= Z8_FACE_V2_MAX_PERSONS) {
        return 0;
    }
    uint32_t dim = gal->embed_dim;
    if (dim != 64u && dim != 128u) {
        return 0;
    }
    z8_face_person_v2_t *p = &gal->persons[person_idx];
    if (p->template_count >= Z8_FACE_V2_MAX_TEMPLATES) {
        return 0;
    }
    uint32_t slot = (uint32_t)p->template_count;
    p->enabled        = 1u;
    p->embed_dim      = (uint8_t)dim;
    p->pose_tags[slot] = pose_tag;
    for (uint32_t d = 0u; d < dim; ++d) {
        p->templates[slot][d] = embed[d];
    }
    p->template_count = (uint8_t)(slot + 1u);
    if (person_idx >= gal->person_count) {
        gal->person_count = person_idx + 1u;
    }
    z8_face_gallery_v2_seal_crc(gal);
    return 1;
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
#define Z8_GEOM_AF116_SECTION __attribute__((section(".af_r113.r116"), noinline))
#else
#define Z8_GEOM_AF116_SECTION
#endif

static inline uint64_t gm_isqrt64(uint64_t n) {
    if (n == 0ULL) return 0ULL;
    uint64_t x = 1ULL << ((64u - (uint32_t)__builtin_clzll((unsigned long long)n) + 1u) >> 1);
    uint64_t y = (x + n / x) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

/* Pure-integer exact 64-bit normalized Q7->Q15 cosine similarity (0 FP, 0 saturation) */
Z8_GEOM_AF116_SECTION static int32_t gm_cosine_q7_to_q15(const int8_t *a, const int8_t *b, uint32_t dim) {
    int64_t  dot = 0;
    uint64_t na  = 0ULL;
    uint64_t nb  = 0ULL;
    for (uint32_t i = 0u; i < dim; ++i) {
        int32_t ai = (int32_t)a[i];
        int32_t bi = (int32_t)b[i];
        dot += (int64_t)ai * (int64_t)bi;
        na  += (uint64_t)(int64_t)(ai * ai);
        nb  += (uint64_t)(int64_t)(bi * bi);
    }
    if (na == 0ULL || nb == 0ULL) {
        return 0;
    }
    uint64_t denom = gm_isqrt64(na * nb);
    if (denom == 0ULL) {
        return 0;
    }
    int64_t num  = dot * 32767LL;
    int64_t half = (int64_t)(denom >> 1);
    int64_t sim  = (num >= 0) ? ((num + half) / (int64_t)denom)
                              : ((num - half) / (int64_t)denom);
    if (sim >  32767LL) sim =  32767LL;
    if (sim < -32768LL) sim = -32768LL;
    return (int32_t)sim;
}

static int gm_is_adaptive_slot_for(const Z8FaceGalleryV2 *gal, uint32_t owner_idx) {
    if (!gal || owner_idx >= Z8_FACE_V2_ADAPT_OFFSET) return 0;
    const z8_face_person_v2_t *ap = &gal->persons[owner_idx + Z8_FACE_V2_ADAPT_OFFSET];
    return (ap->enabled == 0u &&
            ap->priority_rank == (uint8_t)(Z8_FACE_V2_ADAPT_RANK_FLAG | owner_idx) &&
            ap->template_count > 0u) ? 1 : 0;
}

int z8_face_gallery_v2_person_has_backend(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    uint8_t                backend_tag
) {
    if (!gal || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        person_idx >= gal->person_count || person_idx >= Z8_FACE_V2_MAX_PERSONS) {
        return 0;
    }
    uint8_t want_tag = (uint8_t)(backend_tag & 0xC0u);
    const z8_face_person_v2_t *per = &gal->persons[person_idx];
    uint32_t tcnt = (per->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                  ? (uint32_t)per->template_count : Z8_FACE_V2_MAX_TEMPLATES;
    for (uint32_t t = 0u; t < tcnt; ++t) {
        if ((per->pose_tags[t] & 0xC0u) == want_tag) return 1;
    }
    if (gm_is_adaptive_slot_for(gal, person_idx)) {
        const z8_face_person_v2_t *ap = &gal->persons[person_idx + Z8_FACE_V2_ADAPT_OFFSET];
        uint32_t acnt = (ap->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                      ? (uint32_t)ap->template_count : Z8_FACE_V2_MAX_TEMPLATES;
        for (uint32_t t = 0u; t < acnt; ++t) {
            if ((ap->pose_tags[t] & 0xC0u) == want_tag) return 1;
        }
    }
    return 0;
}

static int32_t gm_score_anchor_core(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    const int8_t          *embed,
    uint8_t                backend_flags,
    int32_t               *out_best_tmpl,
    int                   *out_used_legacy
) {
    if (out_best_tmpl) *out_best_tmpl = -1;
    if (out_used_legacy) *out_used_legacy = 0;
    if (!gal || !embed || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        person_idx >= gal->person_count || person_idx >= Z8_FACE_V2_MAX_PERSONS) {
        return -32768;
    }
    uint32_t dim = gal->embed_dim;
    if (dim != 64u && dim != 128u) {
        return -32768;
    }
    const z8_face_person_v2_t *per = &gal->persons[person_idx];
    if (!per->enabled || per->template_count == 0u) {
        return -32768;
    }
    uint32_t tcnt = (per->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                  ? (uint32_t)per->template_count
                  : Z8_FACE_V2_MAX_TEMPLATES;

    uint8_t want_tag = (uint8_t)(backend_flags & 0xC0u);
    uint32_t m_leg = 0u, m_ex = 0u, m_fr = 0u;
    for (uint32_t t = 0u; t < tcnt; ++t) {
        uint8_t  tag = per->pose_tags[t];
        uint8_t  bt  = (uint8_t)(tag & 0xC0u);
        uint32_t bit = 1u << t;
        if (bt == 0u) m_leg |= bit;
        if (want_tag != 0u && bt == want_tag) {
            m_ex |= bit;
            if ((tag & Z8_FACE_TAG_FRONTAL_BIT) != 0u || (tag & 0x03u) == 0u) {
                m_fr |= bit;
            }
        }
    }
    uint32_t mask = ((backend_flags & Z8_FACE_TAG_FRONTAL_BIT) != 0u && m_fr != 0u)
                  ? m_fr : (m_ex != 0u ? m_ex : m_leg);

    int32_t best_sim  = -32768;
    int32_t best_tmpl = -1;
    for (uint32_t t = 0u; t < tcnt; ++t) {
        if ((mask & (1u << t)) == 0u) continue;
        int32_t sim = gm_cosine_q7_to_q15(embed, per->templates[t], dim);
        if (sim > best_sim) {
            best_sim  = sim;
            best_tmpl = (int32_t)t;
        }
    }
    if (out_best_tmpl) *out_best_tmpl = best_tmpl;
    if (out_used_legacy && best_tmpl >= 0 && want_tag != 0u && m_ex == 0u) {
        *out_used_legacy = 1;
    }
    return best_sim;
}

int32_t z8_face_gallery_v2_score_anchor_only(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int32_t               *out_best_tmpl,
    int                   *out_used_legacy
) {
    return gm_score_anchor_core(
        gal, person_idx, embed, (uint8_t)(backend_tag & 0xC0u), out_best_tmpl, out_used_legacy
    );
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
__attribute__((section(".face_vault.r110"), noinline))
#endif
int32_t z8_face_gallery_v2_score_slot0_anchor(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int                   *out_used_legacy
) {
    return gm_score_anchor_core(
        gal, person_idx, embed,
        (uint8_t)((backend_tag & 0xC0u) | Z8_FACE_TAG_FRONTAL_BIT),
        (int32_t *)0, out_used_legacy
    );
}

int32_t z8_face_gallery_v2_score_person_backend(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int32_t               *out_best_tmpl
) {
    int used_legacy = 0;
    int32_t best_tmpl = -1;
    int32_t best_sim = z8_face_gallery_v2_score_anchor_only(
        gal, person_idx, embed, backend_tag, &best_tmpl, &used_legacy
    );

    /* Also score shadow adaptive bank persons[person_idx + 8] (strictly exact backend tag!) */
    uint8_t want_tag = (uint8_t)(backend_tag & 0xC0u);
    if (want_tag != 0u && gal && gal->magic == Z8_FACE_GALLERY_V2_MAGIC &&
        person_idx < gal->person_count && gal->persons[person_idx].enabled &&
        gm_is_adaptive_slot_for(gal, person_idx)) {
        uint32_t dim = gal->embed_dim;
        if (dim == 64u || dim == 128u) {
            const z8_face_person_v2_t *ap = &gal->persons[person_idx + Z8_FACE_V2_ADAPT_OFFSET];
            uint32_t acnt = (ap->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                          ? (uint32_t)ap->template_count : Z8_FACE_V2_MAX_TEMPLATES;
            for (uint32_t t = 0u; t < acnt; ++t) {
                if ((ap->pose_tags[t] & 0xC0u) != want_tag) continue;
                int32_t sim = gm_cosine_q7_to_q15(embed, ap->templates[t], dim);
                if (sim > best_sim) {
                    best_sim = sim;
                    if (best_tmpl < 0) best_tmpl = 0;
                }
            }
        }
    }

    if (out_best_tmpl) *out_best_tmpl = best_tmpl;
    return best_sim;
}

void z8_face_gallery_v2_match_backend(
    const Z8FaceGalleryV2 *gal,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int32_t                global_thresh_q15,
    int32_t                margin_q15,
    z8_face_v2_match_t    *out_match
) {
    if (!out_match) return;
    out_match->person_idx     = -1;
    out_match->best_tmpl_idx  = -1;
    out_match->best_sim_q15   = -32768;
    out_match->second_sim_q15 = -32768;
    out_match->priority_rank  = 255u;
    out_match->best_pose_tag  = 0u;
    out_match->_pad[0] = out_match->_pad[1] = 0u;

    if (!gal || !embed || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        gal->person_count == 0u || gal->person_count > Z8_FACE_V2_MAX_PERSONS) {
        return;
    }

    int32_t top1_sim   = -32768;
    int32_t top2_sim   = -32768;
    int32_t top1_idx   = -1;
    int32_t top1_tmpl  = -1;
    uint8_t top1_prio  = 255u;
    uint8_t top1_pose  = 0u;
    int32_t top1_thr   = global_thresh_q15;
    int     top1_leg   = 0;

    for (uint32_t p = 0u; p < gal->person_count; ++p) {
        const z8_face_person_v2_t *per = &gal->persons[p];
        if (!per->enabled || per->template_count == 0u) continue;
        int32_t p_best_tmpl = -1;
        int p_used_leg = 0;
        int32_t p_anc_sim = z8_face_gallery_v2_score_anchor_only(
            gal, p, embed, backend_tag, &p_best_tmpl, &p_used_leg
        );
        int32_t p_thr = (per->custom_thresh_q15 > 0) ? per->custom_thresh_q15 : global_thresh_q15;
        int32_t p_best_sim = p_anc_sim;
        /* r131 Anti-Poisoning Gate #3: Shadow adaptive bank (@ADAPT) may ONLY boost a VIP
         * whose immutable manual anchor similarity already meets (eff_thresh - 0.04). */
        if (p_anc_sim >= (p_thr - 1311)) {
            int32_t p_full_sim = z8_face_gallery_v2_score_person_backend(
                gal, p, embed, backend_tag, &p_best_tmpl
            );
            if (p_full_sim > p_best_sim) {
                p_best_sim = p_full_sim;
            }
        }
        if (p_best_tmpl < 0) continue;

        int p_is_legacy_only = ((backend_tag & 0xC0u) != 0u &&
                                !z8_face_gallery_v2_person_has_backend(gal, p, backend_tag)) ? 1 : 0;

        if (p_best_sim > top1_sim) {
            top2_sim  = top1_sim;
            top1_sim  = p_best_sim;
            top1_idx  = (int32_t)p;
            top1_tmpl = p_best_tmpl;
            top1_prio = per->priority_rank;
            top1_pose = per->pose_tags[(uint32_t)p_best_tmpl];
            top1_thr  = (per->custom_thresh_q15 > 0) ? per->custom_thresh_q15 : global_thresh_q15;
            top1_leg  = p_is_legacy_only;
        } else if (p_best_sim > top2_sim) {
            top2_sim = p_best_sim;
        }
    }

    out_match->best_sim_q15   = top1_sim;
    out_match->second_sim_q15 = top2_sim;

    /* Untagged legacy 0x00 templates lack dual-backend verification -> apply +0.08 safety floor */
    int32_t eff_thr = top1_thr;
    if (top1_leg) {
        eff_thr += Z8_FACE_V2_LEGACY_BONUS_Q15;
        if (eff_thr > 30000) eff_thr = 30000;
    }

    if (top1_idx >= 0 && top1_sim >= eff_thr) {
        int margin_ok = (top2_sim == -32768) || ((top1_sim - top2_sim) >= margin_q15);
        if (margin_ok) {
            out_match->person_idx    = top1_idx;
            out_match->best_tmpl_idx = top1_tmpl;
            out_match->priority_rank = top1_prio;
            out_match->best_pose_tag = top1_pose;
        }
    }
}

void z8_face_gallery_v2_match_scalar(
    const Z8FaceGalleryV2 *gal,
    const int8_t          *embed,
    int32_t                global_thresh_q15,
    int32_t                margin_q15,
    z8_face_v2_match_t    *out_match
) {
    z8_face_gallery_v2_match_backend(gal, embed, 0u, global_thresh_q15, margin_q15, out_match);
}

static void gm_sync_adaptive_ranks(Z8FaceGalleryV2 *gal) {
    uint32_t lim = (gal->person_count < Z8_FACE_V2_ADAPT_OFFSET)
                 ? gal->person_count : Z8_FACE_V2_ADAPT_OFFSET;
    for (uint32_t i = 0u; i < Z8_FACE_V2_ADAPT_OFFSET; ++i) {
        z8_face_person_v2_t *ap = &gal->persons[i + Z8_FACE_V2_ADAPT_OFFSET];
        if (i < lim) {
            if (ap->enabled == 0u && (ap->priority_rank & Z8_FACE_V2_ADAPT_RANK_FLAG) != 0u) {
                ap->priority_rank = (uint8_t)(Z8_FACE_V2_ADAPT_RANK_FLAG | i);
            }
        } else if (i + Z8_FACE_V2_ADAPT_OFFSET >= gal->person_count) {
            if (ap->enabled == 0u && (ap->priority_rank & Z8_FACE_V2_ADAPT_RANK_FLAG) != 0u) {
                gm_zero_bytes(ap, (uint32_t)sizeof(*ap));
            }
        }
    }
}

void z8_face_gallery_v2_normalize_ranks(Z8FaceGalleryV2 *gal) {
    if (!gal || gal->magic != Z8_FACE_GALLERY_V2_MAGIC) return;
    if (gal->person_count > Z8_FACE_V2_MAX_PERSONS) {
        gal->person_count = Z8_FACE_V2_MAX_PERSONS;
    }
    for (uint32_t i = 0u; i < gal->person_count; ++i) {
        gal->persons[i].priority_rank = (uint8_t)i;
    }
    gm_sync_adaptive_ranks(gal);
    z8_face_gallery_v2_seal_crc(gal);
}

static void gm_swap_persons(z8_face_person_v2_t *a, z8_face_person_v2_t *b) {
    uint32_t *pa = (uint32_t *)a;
    uint32_t *pb = (uint32_t *)b;
    uint32_t n = (uint32_t)(sizeof(z8_face_person_v2_t) / 4u);
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t tmp = pa[i];
        pa[i] = pb[i];
        pb[i] = tmp;
    }
}

static void gm_swap_with_adaptive(Z8FaceGalleryV2 *gal, uint32_t a, uint32_t b) {
    gm_swap_persons(&gal->persons[a], &gal->persons[b]);
    if (a < Z8_FACE_V2_ADAPT_OFFSET && b < Z8_FACE_V2_ADAPT_OFFSET &&
        gal->person_count <= Z8_FACE_V2_ADAPT_OFFSET) {
        gm_swap_persons(&gal->persons[a + Z8_FACE_V2_ADAPT_OFFSET],
                        &gal->persons[b + Z8_FACE_V2_ADAPT_OFFSET]);
    }
}

int z8_face_gallery_v2_apply_op(Z8FaceGalleryV2 *gal, uint32_t op, uint32_t arg) {
    if (!gal || gal->magic != Z8_FACE_GALLERY_V2_MAGIC) return 0;
    if (op == 7u) { /* Z8_GAL_OP_DEL_SAMPLE: arg = (person_slot << 4) | sample_slot */
        return z8_face_gallery_v2_delete_sample(gal, (arg >> 4u) & 0xFu, arg & 0xFu);
    }
    uint32_t n = gal->person_count;
    if (n == 0u || n > Z8_FACE_V2_MAX_PERSONS || arg >= n) return 0;

    if (op == 1u) { /* Z8_GAL_OP_TOGGLE_ENABLE */
        gal->persons[arg].enabled = gal->persons[arg].enabled ? 0u : 1u;
    } else if (op == 2u) { /* Z8_GAL_OP_MOVE_UP */
        if (arg == 0u) return 0;
        gm_swap_with_adaptive(gal, arg, arg - 1u);
    } else if (op == 3u) { /* Z8_GAL_OP_MOVE_DOWN */
        if (arg + 1u >= n) return 0;
        gm_swap_with_adaptive(gal, arg, arg + 1u);
    } else if (op == 4u) { /* Z8_GAL_OP_PIN_TOP */
        if (arg == 0u) return 0;
        for (uint32_t i = arg; i > 0u; --i) {
            gm_swap_with_adaptive(gal, i, i - 1u);
        }
    } else if (op == 5u) { /* Z8_GAL_OP_DELETE */
        for (uint32_t i = arg; i + 1u < n; ++i) {
            uint32_t *dst = (uint32_t *)&gal->persons[i];
            const uint32_t *src = (const uint32_t *)&gal->persons[i + 1u];
            uint32_t nw = (uint32_t)(sizeof(z8_face_person_v2_t) / 4u);
            for (uint32_t k = 0u; k < nw; ++k) dst[k] = src[k];
            if (n <= Z8_FACE_V2_ADAPT_OFFSET && i + 1u < Z8_FACE_V2_ADAPT_OFFSET) {
                uint32_t *adst = (uint32_t *)&gal->persons[i + Z8_FACE_V2_ADAPT_OFFSET];
                const uint32_t *asrc = (const uint32_t *)&gal->persons[i + 1u + Z8_FACE_V2_ADAPT_OFFSET];
                for (uint32_t k = 0u; k < nw; ++k) adst[k] = asrc[k];
            }
        }
        gm_zero_bytes(&gal->persons[n - 1u], (uint32_t)sizeof(z8_face_person_v2_t));
        if (n <= Z8_FACE_V2_ADAPT_OFFSET) {
            gm_zero_bytes(&gal->persons[(n - 1u) + Z8_FACE_V2_ADAPT_OFFSET],
                          (uint32_t)sizeof(z8_face_person_v2_t));
        }
        gal->person_count = n - 1u;
    } else if (op == 6u) { /* Z8_GAL_OP_RESET_ADAPTIVE */
        return z8_face_gallery_v2_reset_adaptive(gal, arg);
    } else {
        return 0;
    }
    z8_face_gallery_v2_normalize_ranks(gal);
    return 1;
}

static void gm_upsert_one_tag(
    z8_face_person_v2_t *p,
    uint32_t             dim,
    const int8_t        *embed,
    uint8_t              tag
) {
    uint32_t tcnt = (p->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                  ? (uint32_t)p->template_count
                  : Z8_FACE_V2_MAX_TEMPLATES;
    int target = -1;
    /* Replace matching (backend | slot) entry in place regardless of frontal bit */
    for (uint32_t t = 0u; t < tcnt; ++t) {
        if ((p->pose_tags[t] & 0xC3u) == (tag & 0xC3u)) {
            target = (int)t;
            break;
        }
    }
    if (target < 0) {
        if (tcnt < Z8_FACE_V2_MAX_TEMPLATES) {
            target = (int)tcnt;
            p->template_count = (uint8_t)(tcnt + 1u);
        } else {
            /* Ring overwrite oldest slot of same backend, or slot 0 */
            uint8_t btag = (uint8_t)(tag & 0xC0u);
            uint32_t pslot = (uint32_t)(tag & 0x03u);
            for (uint32_t t = 0u; t < Z8_FACE_V2_MAX_TEMPLATES; ++t) {
                if ((p->pose_tags[t] & 0xC0u) == btag) {
                    if (pslot == 0u) { target = (int)t; break; }
                    pslot--;
                    target = (int)t;
                }
            }
            if (target < 0) target = (int)(tag & 0x07u);
        }
    }
    p->pose_tags[(uint32_t)target] = tag;
    for (uint32_t d = 0u; d < dim; ++d) {
        p->templates[(uint32_t)target][d] = embed[d];
    }
    for (uint32_t d = dim; d < Z8_FACE_V2_EMBED_MAX_DIM; ++d) {
        p->templates[(uint32_t)target][d] = 0;
    }
}

int z8_face_gallery_v2_upsert_dual(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    const int8_t    *facenp_embed,
    const int8_t    *a1a_embed,
    const int8_t    *legacy_embed,
    uint8_t          pose_idx
) {
    if (!gal || person_idx >= Z8_FACE_V2_MAX_PERSONS) return 0;
    if (!facenp_embed && !a1a_embed && !legacy_embed) return 0;
    if (gal->magic != Z8_FACE_GALLERY_V2_MAGIC) {
        z8_face_gallery_v2_init(gal, Z8_FACE_EMBED_DIM, 0u);
    }
    uint32_t dim = gal->embed_dim;
    if (dim != 64u && dim != 128u) {
        dim = Z8_FACE_EMBED_DIM;
        gal->embed_dim = dim;
    }

    z8_face_person_v2_t *p = &gal->persons[person_idx];
    if (person_idx >= gal->person_count) {
        gm_zero_bytes(p, (uint32_t)sizeof(*p));
        p->enabled       = 1u;
        p->priority_rank = (uint8_t)person_idx;
        p->embed_dim     = (uint8_t)dim;
        p->label[0] = 'V'; p->label[1] = 'I'; p->label[2] = 'P'; p->label[3] = ' ';
        uint32_t num = person_idx + 1u;
        if (num >= 10u) {
            p->label[4] = (char)('0' + (num / 10u));
            p->label[5] = (char)('0' + (num % 10u));
            p->label[6] = '\0';
        } else {
            p->label[4] = (char)('0' + num);
            p->label[5] = '\0';
        }
        gal->person_count = person_idx + 1u;
    } else {
        p->enabled   = 1u;
        p->embed_dim = (uint8_t)dim;
    }

    uint8_t ptag = (uint8_t)((pose_idx & 0x03u) | (pose_idx & Z8_FACE_TAG_FRONTAL_BIT));
    if ((ptag & 0x03u) == 0u) {
        ptag |= Z8_FACE_TAG_FRONTAL_BIT;
    }
    if (facenp_embed) {
        gm_upsert_one_tag(p, dim, facenp_embed, (uint8_t)(0x40u | ptag));
    }
    if (a1a_embed) {
        gm_upsert_one_tag(p, dim, a1a_embed, (uint8_t)(0x80u | ptag));
    }
    if (!facenp_embed && !a1a_embed && legacy_embed) {
        gm_upsert_one_tag(p, dim, legacy_embed, ptag);
    }

    z8_face_gallery_v2_normalize_ranks(gal);
    return 1;
}

int z8_face_gallery_v2_upsert_adaptive(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    const int8_t    *facenp_embed,
    const int8_t    *a1a_embed
) {
    if (!gal || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        person_idx >= gal->person_count || person_idx >= Z8_FACE_V2_ADAPT_OFFSET ||
        gal->person_count > Z8_FACE_V2_ADAPT_OFFSET) {
        return 0;
    }
    if (!facenp_embed && !a1a_embed) return 0;
    uint32_t dim = gal->embed_dim;
    if (dim != 64u && dim != 128u) return 0;

    z8_face_person_v2_t *ap = &gal->persons[person_idx + Z8_FACE_V2_ADAPT_OFFSET];
    if (!gm_is_adaptive_slot_for(gal, person_idx)) {
        gm_zero_bytes(ap, (uint32_t)sizeof(*ap));
        ap->enabled       = 0u;
        ap->priority_rank = (uint8_t)(Z8_FACE_V2_ADAPT_RANK_FLAG | person_idx);
        ap->embed_dim     = (uint8_t)dim;
        ap->label[0] = '@'; ap->label[1] = 'A'; ap->label[2] = 'D';
        ap->label[3] = 'A'; ap->label[4] = 'P'; ap->label[5] = 'T'; ap->label[6] = '\0';
        ap->custom_thresh_q15 = 0; /* Ring cursor 0..3 */
    }
    uint32_t ring = (uint32_t)(ap->custom_thresh_q15 & 3);
    ap->custom_thresh_q15 = (int32_t)((ring + 1u) & 3u);
    uint8_t ptag = (uint8_t)(0x20u | ring); /* bit 5 = Z8_FACE_TAG_ADAPTIVE */
    if (facenp_embed) {
        gm_upsert_one_tag(ap, dim, facenp_embed, (uint8_t)(0x40u | ptag));
    }
    if (a1a_embed) {
        gm_upsert_one_tag(ap, dim, a1a_embed, (uint8_t)(0x80u | ptag));
    }
    z8_face_gallery_v2_seal_crc(gal);
    return (int)(ring + 1u);
}

/* Track 5 Tier-3: Same-Template Dual-Model Co-Support Gate for Z8FaceGalleryV2 */
static void gm_eval_person_same_slot_bank(
    const z8_face_person_v2_t *bank,
    uint32_t                   dim,
    const int8_t              *fn_embed,
    const int8_t              *a1a_embed,
    int32_t                    fn_thresh_q15,
    int32_t                    a1a_thresh_q15,
    uint8_t                    is_adaptive,
    z8_face_v2_same_tmpl_t    *best
) {
    uint32_t tcnt = (bank->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                  ? (uint32_t)bank->template_count : Z8_FACE_V2_MAX_TEMPLATES;
    for (uint32_t slot = 0u; slot < 4u; ++slot) {
        int     has_fn = 0, has_a1a = 0;
        int32_t s_fn = -32768, s_a1a = -32768;
        for (uint32_t t = 0u; t < tcnt; ++t) {
            uint8_t tag = bank->pose_tags[t];
            if ((uint32_t)(tag & 0x03u) != slot) continue;
            uint8_t btag = (uint8_t)(tag & 0xC0u);
            if (btag == Z8_FACE_TAG_BACKEND_FACENP) {
                int32_t s = gm_cosine_q7_to_q15(fn_embed, bank->templates[t], dim);
                if (!has_fn || s > s_fn) { s_fn = s; has_fn = 1; }
            } else if (btag == Z8_FACE_TAG_BACKEND_A1A) {
                int32_t s = gm_cosine_q7_to_q15(a1a_embed, bank->templates[t], dim);
                if (!has_a1a || s > s_a1a) { s_a1a = s; has_a1a = 1; }
            }
        }
        if (has_fn && has_a1a && s_fn >= fn_thresh_q15 && s_a1a >= a1a_thresh_q15) {
            int32_t pmin = (s_fn < s_a1a) ? s_fn : s_a1a;
            if (!best->passed || pmin > best->min_sim_q15) {
                best->matched_slot = (int32_t)slot;
                best->fn_sim_q15   = s_fn;
                best->a1a_sim_q15  = s_a1a;
                best->min_sim_q15  = pmin;
                best->is_adaptive  = is_adaptive;
                best->passed       = 1u;
            }
        }
    }
}

int z8_face_gallery_v2_verify_same_template_dual(
    const Z8FaceGalleryV2  *gal,
    uint32_t                person_idx,
    const int8_t           *fn_embed,
    const int8_t           *a1a_embed,
    int32_t                 fn_thresh_q15,
    int32_t                 a1a_thresh_q15,
    int                     include_adaptive,
    z8_face_v2_same_tmpl_t *out
) {
    z8_face_v2_same_tmpl_t res;
    res.matched_slot = -1;
    res.fn_sim_q15   = -32768;
    res.a1a_sim_q15  = -32768;
    res.min_sim_q15  = -32768;
    res.is_adaptive  = 0u;
    res.passed       = 0u;
    res._pad[0]      = 0u;
    res._pad[1]      = 0u;

    if (!gal || !fn_embed || !a1a_embed || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        person_idx >= gal->person_count || person_idx >= Z8_FACE_V2_MAX_PERSONS) {
        if (out) *out = res;
        return 0;
    }
    uint32_t dim = gal->embed_dim;
    if (dim != 64u && dim != 128u) {
        if (out) *out = res;
        return 0;
    }
    const z8_face_person_v2_t *per = &gal->persons[person_idx];
    if (!per->enabled || per->template_count == 0u) {
        if (out) *out = res;
        return 0;
    }

    gm_eval_person_same_slot_bank(per, dim, fn_embed, a1a_embed,
                                  fn_thresh_q15, a1a_thresh_q15, 0u, &res);

    if (include_adaptive && gm_is_adaptive_slot_for(gal, person_idx)) {
        const z8_face_person_v2_t *ap = &gal->persons[person_idx + Z8_FACE_V2_ADAPT_OFFSET];
        gm_eval_person_same_slot_bank(ap, dim, fn_embed, a1a_embed,
                                      fn_thresh_q15, a1a_thresh_q15, 1u, &res);
    }

    if (out) *out = res;
    return res.passed ? 1 : 0;
}

int32_t z8_face_gallery_v2_match_dual_same_template(
    const Z8FaceGalleryV2  *gal,
    const int8_t           *fn_embed,
    const int8_t           *a1a_embed,
    int32_t                 thresh_q15,
    int32_t                 margin_q15,
    int                     include_adaptive,
    z8_face_v2_same_tmpl_t *out
) {
    z8_face_v2_same_tmpl_t res;
    res.matched_slot = -1;
    res.fn_sim_q15   = -32768;
    res.a1a_sim_q15  = -32768;
    res.min_sim_q15  = -32768;
    res.is_adaptive  = 0u;
    res.passed       = 0u;
    res._pad[0]      = 0u;
    res._pad[1]      = 0u;

    if (!gal || !fn_embed || !a1a_embed || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        gal->person_count > Z8_FACE_V2_MAX_PERSONS) {
        if (out) *out = res;
        return -2;
    }
    if (gal->person_count == 0u) {
        if (out) *out = res;
        return -1;
    }

    int32_t fn_top = -32768, fn_run = -32768, fn_best = -1;
    int32_t a1_top = -32768, a1_run = -32768, a1_best = -1;

    for (uint32_t p = 0u; p < gal->person_count; ++p) {
        if (!gal->persons[p].enabled || gal->persons[p].template_count == 0u) continue;
        int leg_fn = 0, leg_a1 = 0;
        int32_t sf = include_adaptive
                   ? z8_face_gallery_v2_score_person_backend(gal, p, fn_embed, Z8_FACE_TAG_BACKEND_FACENP, (int32_t *)0)
                   : z8_face_gallery_v2_score_anchor_only(gal, p, fn_embed, Z8_FACE_TAG_BACKEND_FACENP, (int32_t *)0, &leg_fn);
        int32_t sa = include_adaptive
                   ? z8_face_gallery_v2_score_person_backend(gal, p, a1a_embed, Z8_FACE_TAG_BACKEND_A1A, (int32_t *)0)
                   : z8_face_gallery_v2_score_anchor_only(gal, p, a1a_embed, Z8_FACE_TAG_BACKEND_A1A, (int32_t *)0, &leg_a1);
        if (!leg_fn && sf > -32768) {
            if (sf > fn_top) { fn_run = fn_top; fn_top = sf; fn_best = (int32_t)p; }
            else if (sf > fn_run) { fn_run = sf; }
        }
        if (!leg_a1 && sa > -32768) {
            if (sa > a1_top) { a1_run = a1_top; a1_top = sa; a1_best = (int32_t)p; }
            else if (sa > a1_run) { a1_run = sa; }
        }
    }

    int32_t pf = (fn_best < 0 || fn_top < thresh_q15) ? -1
               : ((fn_run > -32768 && (fn_top - fn_run) < margin_q15) ? -2 : fn_best);
    int32_t pa = (a1_best < 0 || a1_top < thresh_q15) ? -1
               : ((a1_run > -32768 && (a1_top - a1_run) < margin_q15) ? -2 : a1_best);

    if (pf == -1 && pa == -1) {
        if (out) *out = res;
        return -1;
    }
    if (pf < 0 || pa < 0 || pf != pa) {
        if (out) *out = res;
        return -2;
    }

    /* Tier-3 Same-Template Dual-Model Gate: reject cross-template-split impostors! */
    if (!z8_face_gallery_v2_verify_same_template_dual(
            gal, (uint32_t)pf, fn_embed, a1a_embed, thresh_q15, thresh_q15, include_adaptive, &res)) {
        if (out) *out = res;
        return -2;
    }

    if (out) *out = res;
    return pf;
}

int z8_face_gallery_v2_upsert_adaptive_gated(
    Z8FaceGalleryV2        *gal,
    uint32_t                person_idx,
    const int8_t           *facenp_embed,
    const int8_t           *a1a_embed,
    int32_t                 fn_thresh_q15,
    int32_t                 a1a_thresh_q15,
    int32_t                 margin_q15,
    z8_face_v2_same_tmpl_t *out
) {
    if (!gal || !facenp_embed || !a1a_embed || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        person_idx >= gal->person_count || person_idx >= Z8_FACE_V2_ADAPT_OFFSET ||
        gal->person_count > Z8_FACE_V2_ADAPT_OFFSET) {
        if (out) gm_zero_bytes(out, (uint32_t)sizeof(*out));
        return 0;
    }
    z8_face_v2_same_tmpl_t res;
    /* Must pass same-template dual-model gate against IMMUTABLE manual anchors (include_adaptive = 0)! */
    if (!z8_face_gallery_v2_verify_same_template_dual(
            gal, person_idx, facenp_embed, a1a_embed,
            fn_thresh_q15, a1a_thresh_q15, 0, &res)) {
        if (out) *out = res;
        return 0;
    }
    /* Cross-VIP margin check: neither model may be within margin_q15 of another VIP */
    for (uint32_t other = 0u; other < gal->person_count; ++other) {
        if (other == person_idx || !gal->persons[other].enabled) continue;
        int leg = 0;
        int32_t peer_fn = z8_face_gallery_v2_score_anchor_only(
            gal, other, facenp_embed, Z8_FACE_TAG_BACKEND_FACENP, (int32_t *)0, &leg);
        int32_t peer_a1 = z8_face_gallery_v2_score_anchor_only(
            gal, other, a1a_embed, Z8_FACE_TAG_BACKEND_A1A, (int32_t *)0, &leg);
        if ((peer_fn > -32768 && (res.fn_sim_q15 - peer_fn) < margin_q15) ||
            (peer_a1 > -32768 && (res.a1a_sim_q15 - peer_a1) < margin_q15)) {
            res.passed = 0u;
            if (out) *out = res;
            return 0;
        }
    }
    if (out) *out = res;
    return z8_face_gallery_v2_upsert_adaptive(gal, person_idx, facenp_embed, a1a_embed);
}

int z8_face_gallery_v2_delete_sample(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    uint32_t         sample_slot
) {
    if (!gal || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        person_idx >= gal->person_count || person_idx >= Z8_FACE_V2_ADAPT_OFFSET ||
        sample_slot >= 8u) {
        return 0;
    }
    if (sample_slot >= 4u) {
        /* Delete auto-learned shadow bank ring slot (0..3) */
        if (!gm_is_adaptive_slot_for(gal, person_idx)) return 0;
        z8_face_person_v2_t *ap = &gal->persons[person_idx + Z8_FACE_V2_ADAPT_OFFSET];
        uint32_t ring = sample_slot - 4u;
        uint32_t acnt = (ap->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                      ? (uint32_t)ap->template_count : Z8_FACE_V2_MAX_TEMPLATES;
        uint32_t dst = 0u;
        int removed = 0;
        for (uint32_t t = 0u; t < acnt; ++t) {
            if ((uint32_t)(ap->pose_tags[t] & 3u) == ring) {
                removed = 1;
                continue;
            }
            if (dst != t) {
                ap->pose_tags[dst] = ap->pose_tags[t];
                for (uint32_t d = 0u; d < Z8_FACE_V2_EMBED_MAX_DIM; ++d) {
                    ap->templates[dst][d] = ap->templates[t][d];
                }
            }
            dst++;
        }
        if (!removed) return 0;
        for (uint32_t t = dst; t < Z8_FACE_V2_MAX_TEMPLATES; ++t) {
            ap->pose_tags[t] = 0u;
            gm_zero_bytes(ap->templates[t], Z8_FACE_V2_EMBED_MAX_DIM);
        }
        ap->template_count = (uint8_t)dst;
        z8_face_gallery_v2_seal_crc(gal);
        return 1;
    }

    /* Delete core anchor angle (0..3): refuse if it would leave 0 templates! */
    z8_face_person_v2_t *p = &gal->persons[person_idx];
    uint32_t tcnt = (p->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                  ? (uint32_t)p->template_count : Z8_FACE_V2_MAX_TEMPLATES;
    uint32_t keep = 0u;
    int matched = 0;
    for (uint32_t t = 0u; t < tcnt; ++t) {
        if ((uint32_t)(p->pose_tags[t] & 3u) == sample_slot) {
            matched = 1;
        } else {
            keep++;
        }
    }
    if (!matched || keep == 0u) return 0;

    uint32_t dst = 0u;
    for (uint32_t t = 0u; t < tcnt; ++t) {
        if ((uint32_t)(p->pose_tags[t] & 3u) == sample_slot) continue;
        if (dst != t) {
            p->pose_tags[dst] = p->pose_tags[t];
            for (uint32_t d = 0u; d < Z8_FACE_V2_EMBED_MAX_DIM; ++d) {
                p->templates[dst][d] = p->templates[t][d];
            }
        }
        dst++;
    }
    for (uint32_t t = dst; t < Z8_FACE_V2_MAX_TEMPLATES; ++t) {
        p->pose_tags[t] = 0u;
        gm_zero_bytes(p->templates[t], Z8_FACE_V2_EMBED_MAX_DIM);
    }
    p->template_count = (uint8_t)dst;
    z8_face_gallery_v2_seal_crc(gal);
    return 1;
}

uint32_t z8_face_gallery_v2_adaptive_angle_count(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx
) {
    if (!gal || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        !gm_is_adaptive_slot_for(gal, person_idx)) {
        return 0u;
    }
    const z8_face_person_v2_t *ap = &gal->persons[person_idx + Z8_FACE_V2_ADAPT_OFFSET];
    uint32_t acnt = (ap->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                  ? (uint32_t)ap->template_count : Z8_FACE_V2_MAX_TEMPLATES;
    uint32_t mask = 0u;
    for (uint32_t t = 0u; t < acnt; ++t) {
        mask |= (1u << (ap->pose_tags[t] & 3u));
    }
    uint32_t cnt = 0u;
    for (uint32_t b = 0u; b < 4u; ++b) {
        if (mask & (1u << b)) cnt++;
    }
    return cnt;
}

int z8_face_gallery_v2_reset_adaptive(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx
) {
    if (!gal || gal->magic != Z8_FACE_GALLERY_V2_MAGIC ||
        person_idx >= gal->person_count || person_idx >= Z8_FACE_V2_ADAPT_OFFSET ||
        gal->person_count > Z8_FACE_V2_ADAPT_OFFSET) {
        return 0;
    }
    gm_zero_bytes(&gal->persons[person_idx + Z8_FACE_V2_ADAPT_OFFSET],
                  (uint32_t)sizeof(z8_face_person_v2_t));
    z8_face_gallery_v2_seal_crc(gal);
    return 1;
}

int32_t z8_face_gallery_v2_find_dup(
    const Z8FaceGalleryV2 *gal,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int32_t                exclude_person,
    int32_t                thresh_q15,
    int32_t               *out_best_sim
) {
    if (out_best_sim) *out_best_sim = -32768;
    if (!gal || !embed || gal->magic != Z8_FACE_GALLERY_V2_MAGIC) return -1;
    int32_t best_p   = -1;
    int32_t best_sim = -32768;
    for (uint32_t p = 0u; p < gal->person_count && p < Z8_FACE_V2_MAX_PERSONS; ++p) {
        if ((int32_t)p == exclude_person) continue;
        int32_t tmpl = -1;
        int32_t sim = z8_face_gallery_v2_score_person_backend(gal, p, embed, backend_tag, &tmpl);
        if (tmpl >= 0 && sim > best_sim) {
            best_sim = sim;
            best_p   = (int32_t)p;
        }
    }
    if (out_best_sim) *out_best_sim = best_sim;
    return (best_p >= 0 && best_sim >= thresh_q15) ? best_p : -1;
}

uint32_t z8_face_crop_sharpness_y(
    const uint8_t *y_plane,
    uint32_t       y_stride,
    int32_t        x0,
    int32_t        y0,
    int32_t        x1,
    int32_t        y1
) {
    if (!y_plane || y_stride < 8u || x1 - x0 < 8 || y1 - y0 < 8) return 0u;
    int32_t w = x1 - x0;
    int32_t h = y1 - y0;
    /* Focus on central 60% of face (eyes/nose/mouth) to ignore background edges */
    int32_t ix0 = x0 + (w / 5);
    int32_t ix1 = x1 - (w / 5);
    int32_t iy0 = y0 + (h / 5);
    int32_t iy1 = y1 - (h / 5);
    if (ix1 - ix0 < 4 || iy1 - iy0 < 4) return 0u;

    uint32_t sum_y = 0u;
    uint32_t sum_g = 0u;
    uint32_t cnt   = 0u;
    for (int32_t y = iy0 + 1; y < iy1 - 1; y += 2) {
        const uint8_t *row_m = y_plane + (uint32_t)(y - 1) * y_stride;
        const uint8_t *row_c = y_plane + (uint32_t)y * y_stride;
        const uint8_t *row_p = y_plane + (uint32_t)(y + 1) * y_stride;
        for (int32_t x = ix0 + 1; x < ix1 - 1; x += 2) {
            int32_t c  = (int32_t)row_c[x];
            int32_t gx = (int32_t)row_c[x + 1] - (int32_t)row_c[x - 1];
            int32_t gy = (int32_t)row_p[x] - (int32_t)row_m[x];
            if (gx < 0) gx = -gx;
            if (gy < 0) gy = -gy;
            sum_y += (uint32_t)c;
            sum_g += (uint32_t)(gx + gy);
            cnt++;
        }
    }
    if (cnt == 0u) return 0u;
    uint32_t mean_y = sum_y / cnt;
    /* Reject pitch-black or severely blown-out overexposed crops */
    if (mean_y < 18u || mean_y > 242u) return 0u;
    return (sum_g * 16u) / cnt;
}

uint8_t z8_face_resolve_rotation(
    uint8_t pose, const z8_face_geom_result_t *out,
    int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    if (pose == 1u || pose == 2u) return pose;
    int32_t fcx = (out->face_lv.x0 + out->face_lv.x1) / 2;
    int32_t face_side = gm_max_i32(out->face_lv.x1 - out->face_lv.x0,
                                   out->face_lv.y1 - out->face_lv.y0);
    int32_t edx = gm_abs_i32(rx - lx), edy = gm_abs_i32(ry - ly);
    int use_head_dual = out->has_head;
    uint8_t eff_rot = 0u;
    if (edy >= 4 && edy * 2 > edx * 3) {
        int32_t pad = face_side / 2;
        if (lx >= out->face_lv.x0 - pad && lx <= out->face_lv.x1 + pad &&
            ly >= out->face_lv.y0 - pad && ly <= out->face_lv.y1 + pad &&
            rx >= out->face_lv.x0 - pad && rx <= out->face_lv.x1 + pad &&
            ry >= out->face_lv.y0 - pad && ry <= out->face_lv.y1 + pad) {
            int32_t hcx_d = use_head_dual ? ((out->head_lv.x0 + out->head_lv.x1) / 2 - fcx) : 0;
            if (use_head_dual && gm_abs_i32(hcx_d) >= 2) {
                eff_rot = (hcx_d > 0) ? 2u : 1u;
            } else {
                eff_rot = (((lx + rx) / 2) > fcx) ? 2u : 1u;
            }
        }
    }
    return eff_rot;
}
