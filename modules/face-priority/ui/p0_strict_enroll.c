/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71r2 — Track C P0 Face Registration & Management UX Prototype
 * Deliverable 2: Strict Single-Face Center Guide & Post-Capture HD Strict Gate
 *
 * Pure freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - 0 writable .data/.bss globals.
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 LL/SC.
 */
#include "p0_strict_enroll.h"
#include "p0_ui_labels.h"
#include "z8_face_vault.h"
#include <string.h>

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && !defined(P0_UX_HOST_TEST)
#pragma clang section text=".face_ux_p0" rodata=".face_ux_p0.rodata"
#endif

/* ============================================================================
 * 1. Pure-Integer Math Helpers
 * ============================================================================ */

static inline int32_t se_abs32(int32_t v) { return (v < 0) ? -v : v; }

static inline int32_t se_clamp32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint32_t se_isqrt_u64(uint64_t x) {
    uint64_t res = 0u;
    uint64_t bit = UINT64_C(1) << 62u;
    while (bit > x) bit >>= 2u;
    while (bit != 0u) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1u) + bit;
        } else {
            res >>= 1u;
        }
        bit >>= 2u;
    }
    return (uint32_t)res;
}

static inline int16_t se_yaw_q8_to_deg(int32_t yaw_q8) {
    int32_t v = yaw_q8 * 115;
    int32_t d = (v >= 0) ? ((v + 128) >> 8) : -((-v + 128) >> 8);
    return (int16_t)se_clamp32(d, -90, 90);
}

/* ============================================================================
 * 2. Canonical Guide Box & Stage 1 Live Guide Tick (Default Silent)
 * ============================================================================ */

P0Rect p0_guide_rect(uint32_t view_w, uint32_t view_h) {
    P0Rect r = { 0, 0, 0, 0 };
    if (view_w < 8u || view_h < 8u) return r;
    uint32_t short_edge = (view_w < view_h) ? view_w : view_h;
    uint32_t side = (short_edge / 2u) & ~1u;
    if (side < 4u) side = 4u;
    r.x = (int32_t)((view_w - side) / 2u);
    r.y = (int32_t)((view_h - side) / 2u);
    r.w = (int32_t)side;
    r.h = (int32_t)side;
    return r;
}

void p0_guide_config_default(P0GuideConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->min_scale_q8       = 102u; /* ~0.40 of guide side */
    cfg->max_scale_q8       = 248u; /* ~0.97 of guide side */
    cfg->center_tol_q8      = 44u;  /* ~0.172 of guide side */
    cfg->max_move_q8        = 16u;  /* ~6.25% of guide side per frame */
    cfg->max_size_delta_q8  = 16u;  /* ~6.25% of guide side per frame */
    cfg->box_overlap_pad_q8 = 26u;  /* ~10% guard ring for multi-face rejection */
    cfg->steady_frames_req  = 3u;   /* 3 distinct fresh frames steady -> green */
    cfg->stale_expire_ticks = 3u;   /* 3 stale ticks without new frame_id -> white */
    cfg->silent_by_default  = 1u;   /* Default silent: no voice / posture / progress clutter */
}

void p0_guide_init(P0GuideState *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->track_gid = -1;
}

void p0_guide_tick(P0GuideState        *st,
                   const P0GuideConfig *cfg_in,
                   const P0GuideFrame  *frame,
                   P0GuideTickOut      *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->voice_clip = P0_VOICE_NONE;

    P0GuideConfig def_cfg;
    const P0GuideConfig *cfg = cfg_in;
    if (!cfg) {
        p0_guide_config_default(&def_cfg);
        cfg = &def_cfg;
    }

    if (!st || !frame || frame->view_w < 64u || frame->view_h < 64u ||
        frame->view_w > 4096u || frame->view_h > 4096u) {
        if (st) {
            st->steady_count = 0u;
            st->is_green     = 0u;
            st->track_gid    = -1;
        }
        return;
    }

    P0Rect g = p0_guide_rect(frame->view_w, frame->view_h);
    out->guide_box = g;
    int32_t g_cx = g.x + (g.w / 2);
    int32_t g_cy = g.y + (g.h / 2);
    uint8_t req = (cfg->steady_frames_req > 0u) ? cfg->steady_frames_req : 3u;
    uint8_t stale_lim = (cfg->stale_expire_ticks > 0u) ? cfg->stale_expire_ticks : 3u;

    /* Freshness guard: duplicate frame_id never advances steady_count and expires green */
    if (st->has_frame && frame->frame_id == st->last_frame_id) {
        if (st->stale_ticks < 255u) st->stale_ticks++;
        if (st->stale_ticks >= stale_lim) {
            st->steady_count = 0u;
            st->is_green     = 0u;
            st->track_gid    = -1;
        }
        out->fresh_frame       = 0u;
        out->steady_count      = st->steady_count;
        out->is_green          = st->is_green;
        out->border_color      = st->is_green ? (uint32_t)P0_GUIDE_COLOR_GREEN
                                              : (uint32_t)P0_GUIDE_COLOR_WHITE;
        out->status            = st->is_green ? (uint32_t)P0_GUIDE_READY_GREEN
                                              : (uint32_t)P0_GUIDE_NO_FACE;
        out->voice_clip        = P0_VOICE_NONE;
        out->show_posture_hud  = 0u;
        out->show_progress_bar = 0u;
        return;
    }

    st->has_frame     = 1u;
    st->last_frame_id = frame->frame_id;
    st->stale_ticks   = 0u;
    out->fresh_frame  = 1u;

    uint32_t nfaces = frame->face_count;
    if (nfaces > P0_GUIDE_MAX_FACES) nfaces = P0_GUIDE_MAX_FACES;

    /* Guard box expanded by box_overlap_pad_q8 to catch edge-intruding 2nd faces */
    int32_t pad = (int32_t)(((int64_t)g.w * (int64_t)cfg->box_overlap_pad_q8) >> 8);
    int32_t gx0 = g.x - pad;
    int32_t gy0 = g.y - pad;
    int32_t gx1 = g.x + g.w + pad;
    int32_t gy1 = g.y + g.h + pad;

    uint32_t in_guide_cnt = 0u;
    uint32_t pass_cnt     = 0u;
    uint32_t single_fail  = (uint32_t)P0_GUIDE_NO_FACE;
    const P0FaceCand *winner = (const P0FaceCand *)0;
    int32_t win_cx = 0, win_cy = 0, win_size = 0;

    for (uint32_t i = 0u; i < nfaces; ++i) {
        const P0FaceCand *f = &frame->faces[i];
        if (!f->valid || f->expired || f->box.w <= 0 || f->box.h <= 0) continue;

        int32_t fx0 = f->box.x;
        int32_t fy0 = f->box.y;
        int32_t fx1 = fx0 + f->box.w;
        int32_t fy1 = fy0 + f->box.h;
        int32_t fcx = fx0 + (f->box.w / 2);
        int32_t fcy = fy0 + (f->box.h / 2);

        /* Does this face intrude into the guide zone?
         * Check center inside guard box OR significant bbox overlap with guide square. */
        int32_t ix0 = (fx0 > g.x) ? fx0 : g.x;
        int32_t iy0 = (fy0 > g.y) ? fy0 : g.y;
        int32_t ix1 = (fx1 < g.x + g.w) ? fx1 : (g.x + g.w);
        int32_t iy1 = (fy1 < g.y + g.h) ? fy1 : (g.y + g.h);
        int overlap_sig = 0;
        if (ix1 > ix0 && iy1 > iy0) {
            int64_t inter = (int64_t)(ix1 - ix0) * (int64_t)(iy1 - iy0);
            int64_t farea = (int64_t)f->box.w * (int64_t)f->box.h;
            if (inter * 4LL >= farea) overlap_sig = 1;
        }
        int center_in_guard = (fcx >= gx0 && fcx <= gx1 && fcy >= gy0 && fcy <= gy1) ? 1 : 0;
        if (!center_in_guard && !overlap_sig) continue;

        in_guide_cnt++;

        /* Strict geometry checks inside guide square (pure integer Q8.8!) */
        int64_t w_q8 = (int64_t)f->box.w * 256LL;
        int64_t h_q8 = (int64_t)f->box.h * 256LL;
        int64_t min_lim = (int64_t)g.w * (int64_t)cfg->min_scale_q8;
        int64_t max_lim = (int64_t)g.w * (int64_t)cfg->max_scale_q8;
        int64_t tol_lim = (int64_t)g.w * (int64_t)cfg->center_tol_q8;

        int32_t dx = se_abs32(fcx - g_cx);
        int32_t dy = se_abs32(fcy - g_cy);

        /* Allow tiny 4% boundary slack on box edges while enforcing strict center & scale */
        int32_t edge_slack = g.w / 25;
        int inside_box = (fx0 >= g.x - edge_slack && fy0 >= g.y - edge_slack &&
                          fx1 <= g.x + g.w + edge_slack && fy1 <= g.y + g.h + edge_slack) ? 1 : 0;

        if (w_q8 < min_lim || h_q8 < min_lim) {
            single_fail = (uint32_t)P0_GUIDE_TOO_SMALL;
            continue;
        }
        if (w_q8 > max_lim || h_q8 > max_lim) {
            single_fail = (uint32_t)P0_GUIDE_TOO_LARGE;
            continue;
        }
        if ((int64_t)dx * 256LL > tol_lim || (int64_t)dy * 256LL > tol_lim || !inside_box) {
            single_fail = (uint32_t)P0_GUIDE_OFF_CENTER;
            continue;
        }
        if (f->group_id < 0 || f->group_id > 255) {
            single_fail = (uint32_t)P0_GUIDE_OFF_CENTER;
            continue;
        }

        pass_cnt++;
        winner   = f;
        win_cx   = fcx;
        win_cy   = fcy;
        win_size = (f->box.w + f->box.h) / 2;
    }

    out->in_guide_count = in_guide_cnt;
    out->pass_count     = pass_cnt;

    /* Strictly require in_guide_count == 1 AND pass_count == 1 */
    if (in_guide_cnt >= 2u) {
        st->steady_count = 0u;
        st->is_green     = 0u;
        st->track_gid    = -1;
        out->status      = (uint32_t)P0_GUIDE_MULTI_IN_BOX;
    } else if (in_guide_cnt == 0u) {
        st->steady_count = 0u;
        st->is_green     = 0u;
        st->track_gid    = -1;
        out->status      = (uint32_t)P0_GUIDE_NO_FACE;
    } else if (pass_cnt != 1u || !winner) {
        st->steady_count = 0u;
        st->is_green     = 0u;
        st->track_gid    = -1;
        out->status      = single_fail;
    } else {
        int32_t max_move = (int32_t)(((int64_t)g.w * (int64_t)cfg->max_move_q8 + 128LL) >> 8);
        int32_t max_dsz  = (int32_t)(((int64_t)g.w * (int64_t)cfg->max_size_delta_q8 + 128LL) >> 8);
        if (max_move < 2) max_move = 2;
        if (max_dsz  < 2) max_dsz  = 2;

        int continuous = (st->steady_count > 0u &&
                          st->track_gid == winner->group_id &&
                          se_abs32(win_cx - st->track_cx) <= max_move &&
                          se_abs32(win_cy - st->track_cy) <= max_move &&
                          se_abs32(win_size - st->track_size) <= max_dsz) ? 1 : 0;

        if (continuous) {
            if (st->steady_count < req) st->steady_count++;
        } else {
            /* Freshly acquired centered single face starts at frame 1 of 3 */
            st->steady_count = 1u;
        }
        st->track_gid  = winner->group_id;
        st->track_cx   = win_cx;
        st->track_cy   = win_cy;
        st->track_size = win_size;
        st->is_green   = (st->steady_count >= req) ? 1u : 0u;
        out->status    = st->is_green ? (uint32_t)P0_GUIDE_READY_GREEN
                                      : (uint32_t)P0_GUIDE_STEADYING;
    }

    out->steady_count      = st->steady_count;
    out->is_green          = st->is_green;
    out->border_color      = st->is_green ? (uint32_t)P0_GUIDE_COLOR_GREEN
                                          : (uint32_t)P0_GUIDE_COLOR_WHITE;
    /* Default silent: NEVER emit voice spam, posture banner, or progress bar */
    out->voice_clip        = P0_VOICE_NONE;
    out->show_posture_hud  = 0u;
    out->show_progress_bar = 0u;
}

/* ============================================================================
 * 3. Stage 2 Post-Capture HD Strict Gate (Fixes photo-enroll n == 0 Fallback!)
 * ============================================================================ */

void p0_hd_gate_config_default(P0HdGateConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->min_face_px       = 48u;
    cfg->min_det_ratio_q8  = 80u;    /* ~0.31 of guide box */
    cfg->max_det_ratio_q8  = 250u;   /* ~0.98 of guide box */
    cfg->max_center_off_q8 = 64u;    /* 0.25 of guide box */
    cfg->lm_box_expand_q8  = 38u;    /* 15% margin around det box for LAND5 */
    cfg->min_iod_ratio_q8  = 56u;    /* IOD / det.w >= 0.22 */
    cfg->max_iod_ratio_q8  = 180u;   /* IOD / det.w <= 0.70 */
    cfg->min_iod_px_q8     = 4096u;  /* >= 16.0 px normalized to 96px */
    cfg->min_sharpness     = 90u;    /* Matches pbf_infer_body */
    cfg->max_roll_q8       = 96u;    /* ~20 deg roll */
    cfg->max_yaw_q8        = 80u;    /* ~36 deg relaxed moderate side */
    cfg->max_mouth_yaw_q8  = 96u;
    cfg->min_eye_detail    = 6u;
    cfg->min_eye_std       = 4u;
    cfg->min_mouth_std     = 4u;
    cfg->max_flip_front_q8 = 48u;
    cfg->max_flip_side_q8  = 64u;
    cfg->allow_zero_det_override = 0u; /* Default STRICT ON! */
}

uint32_t p0_hd_strict_box_precheck(uint32_t              roi_w,
                                   uint32_t              roi_h,
                                   uint32_t              det_count,
                                   const P0Rect         *det_boxes,
                                   const P0HdGateConfig *cfg_in,
                                   P0Rect               *out_box,
                                   uint8_t              *out_sub_reason,
                                   uint8_t              *out_override_used) {
    if (out_box) *out_box = (P0Rect){0, 0, 0, 0};
    if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_OK;
    if (out_override_used) *out_override_used = 0u;

    P0HdGateConfig def_cfg;
    const P0HdGateConfig *cfg = cfg_in ? cfg_in : &def_cfg;
    if (!cfg_in) p0_hd_gate_config_default(&def_cfg);

    if (roi_w < 128u || roi_h < 128u || roi_w > 640u || roi_h > 640u || roi_w != roi_h) {
        if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_BAD_ROI;
        return PBF_SOURCE;
    }
    if (det_count >= 2u) {
        if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_MULTI_DET;
        return PBF_MULTI_FACE;
    }
    P0Rect det;
    if (det_count == 0u) {
        if (!cfg->allow_zero_det_override) {
            if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_ZERO_DET;
            return PBF_NOFACE;
        }
        int32_t side = ((int32_t)roi_w * 3) / 4;
        int32_t off  = ((int32_t)roi_w - side) / 2;
        det = (P0Rect){ off, off, side, side };
        if (out_override_used) *out_override_used = 1u;
        if (out_box) *out_box = det;
        return PBF_OK;
    }
    if (!det_boxes) {
        if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_ZERO_DET;
        return PBF_NOFACE;
    }
    det = det_boxes[0];
    if (det.x < 0 || det.y < 0 || det.w <= 0 || det.h <= 0 ||
        det.x + det.w > (int32_t)roi_w || det.y + det.h > (int32_t)roi_h) {
        if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_DET_BOUNDS;
        return PBF_Q_CROP;
    }
    int32_t gw = (int32_t)roi_w, gh = (int32_t)roi_h;
    int32_t det_cx = det.x + (det.w / 2);
    int32_t det_cy = det.y + (det.h / 2);
    int32_t dx_q8 = (int32_t)(((int64_t)(det_cx - gw / 2) * 256LL) / (int64_t)gw);
    int32_t dy_q8 = (int32_t)(((int64_t)(det_cy - gh / 2) * 256LL) / (int64_t)gh);
    if (det.w < (int32_t)cfg->min_face_px || det.h < (int32_t)cfg->min_face_px ||
        (int64_t)det.w * 256LL < (int64_t)gw * (int64_t)cfg->min_det_ratio_q8 ||
        (int64_t)det.h * 256LL < (int64_t)gh * (int64_t)cfg->min_det_ratio_q8) {
        if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_DET_TOO_SMALL;
        return PBF_Q_SMALL;
    }
    if ((int64_t)det.w * 256LL > (int64_t)gw * (int64_t)cfg->max_det_ratio_q8 ||
        (int64_t)det.h * 256LL > (int64_t)gh * (int64_t)cfg->max_det_ratio_q8) {
        if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_DET_TOO_LARGE;
        return PBF_Q_CROP;
    }
    if (se_abs32(dx_q8) > (int32_t)cfg->max_center_off_q8 ||
        se_abs32(dy_q8) > (int32_t)cfg->max_center_off_q8) {
        if (out_sub_reason) *out_sub_reason = (uint8_t)P0_SUB_DET_OFF_CENTER;
        return PBF_Q_CROP;
    }
    if (out_box) *out_box = det;
    return PBF_OK;
}

uint32_t p0_hd_strict_gate(const P0HdGateInput  *in,
                           const P0HdGateConfig *cfg_in,
                           P0HdGateDiag         *diag) {
    P0HdGateDiag local_diag;
    P0HdGateDiag *dg = diag ? diag : &local_diag;
    memset(dg, 0, sizeof(*dg));

    P0HdGateConfig def_cfg;
    const P0HdGateConfig *cfg = cfg_in ? cfg_in : &def_cfg;
    if (!cfg_in) p0_hd_gate_config_default(&def_cfg);

#define HD_FAIL(code, stg, sub) do { \
    dg->fail_code  = (uint32_t)(code); \
    dg->fail_stage = (uint8_t)(stg); \
    dg->sub_reason = (uint8_t)(sub); \
    dg->accepted_box = (P0Rect){0, 0, 0, 0}; \
    return (uint32_t)(code); \
} while (0)

    /* Stage 0: ROI & Guide box sanity */
    if (!in || in->roi_w < 128u || in->roi_h < 128u || in->roi_w > 640u || in->roi_h > 640u) {
        HD_FAIL(PBF_SOURCE, 0u, P0_SUB_BAD_ROI);
    }
    P0Rect guide = in->guide_box;
    if (guide.w <= 0 || guide.h <= 0) {
        guide.x = 0;
        guide.y = 0;
        guide.w = (int32_t)in->roi_w;
        guide.h = (int32_t)in->roi_h;
    }
    if (guide.x < 0 || guide.y < 0 ||
        guide.x + guide.w > (int32_t)in->roi_w ||
        guide.y + guide.h > (int32_t)in->roi_h ||
        guide.w < 64 || guide.h < 64) {
        HD_FAIL(PBF_SOURCE, 0u, P0_SUB_BAD_ROI);
    }

    dg->det_count = (uint8_t)(in->det_count > 255u ? 255u : in->det_count);
    dg->sharpness = in->sharpness;

    /* Stage 1: STRICT det_count == 1!
     * Explicitly rejects n == 0 with PBF_NOFACE (eliminates photo-enroll's
     * fake centered 3/4 box fallback!) AND rejects n >= 2 with PBF_MULTI_FACE.
     * Optional fallback box is ONLY enabled if cfg->allow_zero_det_override != 0. */
    P0Rect det;
    if (in->det_count >= 2u) {
        HD_FAIL(PBF_MULTI_FACE, 1u, P0_SUB_MULTI_DET);
    }
    if (in->det_count == 0u) {
        if (!cfg->allow_zero_det_override) {
            HD_FAIL(PBF_NOFACE, 1u, P0_SUB_ZERO_DET);
        }
        int32_t side = (guide.w * 3) / 4;
        det = (P0Rect){
            guide.x + (guide.w - side) / 2,
            guide.y + (guide.h - side) / 2,
            side, side
        };
    } else {
        det = in->det_boxes[0];
    }

    /* Validate detected box bounds inside ROI */
    if (det.x < 0 || det.y < 0 || det.w <= 0 || det.h <= 0 ||
        det.x + det.w > (int32_t)in->roi_w ||
        det.y + det.h > (int32_t)in->roi_h) {
        HD_FAIL(PBF_Q_CROP, 1u, P0_SUB_DET_BOUNDS);
    }

    /* Stage 2: Validate detected face center & size against guide box */
    int32_t det_cx   = det.x + (det.w / 2);
    int32_t det_cy   = det.y + (det.h / 2);
    int32_t guide_cx = guide.x + (guide.w / 2);
    int32_t guide_cy = guide.y + (guide.h / 2);
    int32_t det_max  = (det.w > det.h) ? det.w : det.h;

    int32_t dx_q8 = (int32_t)(((int64_t)(det_cx - guide_cx) * 256LL) / (int64_t)guide.w);
    int32_t dy_q8 = (int32_t)(((int64_t)(det_cy - guide_cy) * 256LL) / (int64_t)guide.h);
    int32_t sc_q8 = (int32_t)(((int64_t)det_max * 256LL) / (int64_t)guide.w);
    dg->det_dx_q8    = (int16_t)se_clamp32(dx_q8, -32768, 32767);
    dg->det_dy_q8    = (int16_t)se_clamp32(dy_q8, -32768, 32767);
    dg->det_scale_q8 = (uint16_t)se_clamp32(sc_q8, 0, 65535);

    if (det.w < (int32_t)cfg->min_face_px || det.h < (int32_t)cfg->min_face_px ||
        (int64_t)det.w * 256LL < (int64_t)guide.w * (int64_t)cfg->min_det_ratio_q8 ||
        (int64_t)det.h * 256LL < (int64_t)guide.h * (int64_t)cfg->min_det_ratio_q8) {
        HD_FAIL(PBF_Q_SMALL, 2u, P0_SUB_DET_TOO_SMALL);
    }
    if ((int64_t)det.w * 256LL > (int64_t)guide.w * (int64_t)cfg->max_det_ratio_q8 ||
        (int64_t)det.h * 256LL > (int64_t)guide.h * (int64_t)cfg->max_det_ratio_q8) {
        HD_FAIL(PBF_Q_CROP, 2u, P0_SUB_DET_TOO_LARGE);
    }
    if (se_abs32(dx_q8) > (int32_t)cfg->max_center_off_q8 ||
        se_abs32(dy_q8) > (int32_t)cfg->max_center_off_q8) {
        HD_FAIL(PBF_Q_CROP, 2u, P0_SUB_DET_OFF_CENTER);
    }

    /* Stage 3: Sharpness */
    if (in->sharpness < cfg->min_sharpness) {
        HD_FAIL(PBF_Q_BLUR, 3u, P0_SUB_BLUR);
    }

    /* Stage 4: LAND5 5-point Cross-Check vs Detected Face Box */
    if (!in->has_landmarks) {
        HD_FAIL(PBF_Q_LM, 4u, P0_SUB_LM_MISSING);
    }

    /* 4a. All 5 points strictly inside expanded det box (and within ROI) */
    int32_t exp_x = (int32_t)((int64_t)det.w * (int64_t)cfg->lm_box_expand_q8);
    int32_t exp_y = (int32_t)((int64_t)det.h * (int64_t)cfg->lm_box_expand_q8);
    int32_t bx0_q8 = det.x * 256 - exp_x;
    int32_t by0_q8 = det.y * 256 - exp_y;
    int32_t bx1_q8 = (det.x + det.w) * 256 + exp_x;
    int32_t by1_q8 = (det.y + det.h) * 256 + exp_y;
    int32_t roi_x1_q8 = (int32_t)in->roi_w * 256;
    int32_t roi_y1_q8 = (int32_t)in->roi_h * 256;
    if (bx0_q8 < 0) bx0_q8 = 0;
    if (by0_q8 < 0) by0_q8 = 0;
    if (bx1_q8 > roi_x1_q8) bx1_q8 = roi_x1_q8;
    if (by1_q8 > roi_y1_q8) by1_q8 = roi_y1_q8;

    for (uint32_t k = 0u; k < 5u; ++k) {
        int32_t px = in->lm_q8[2u * k];
        int32_t py = in->lm_q8[2u * k + 1u];
        if (px < bx0_q8 || px > bx1_q8 || py < by0_q8 || py > by1_q8) {
            HD_FAIL(PBF_Q_LM, 4u, P0_SUB_LM_OUTSIDE_BOX);
        }
    }

    /* 4b. Eye-midpoint, nose-y & mouth-y anatomical consistency (roll-decoupled + box-relative) */
    int32_t lx = in->lm_q8[0], ly = in->lm_q8[1];
    int32_t rx = in->lm_q8[2], ry = in->lm_q8[3];
    int32_t nx = in->lm_q8[4], ny = in->lm_q8[5];
    int32_t mlx = in->lm_q8[6], mly = in->lm_q8[7];
    int32_t mrx = in->lm_q8[8], mry = in->lm_q8[9];

    int32_t ex = rx - lx;
    int32_t ey = ry - ly;
    uint64_t esq = (uint64_t)((int64_t)ex * (int64_t)ex + (int64_t)ey * (int64_t)ey);
    uint32_t edist = se_isqrt_u64(esq);
    dg->iod_q8 = (uint16_t)(edist > 65535u ? 65535u : edist);

    if (ex <= 0 || esq == 0ULL || edist == 0u) {
        HD_FAIL(PBF_Q_LM, 4u, P0_SUB_LM_ANATOMY);
    }

    /* 4c. Inter-eye distance vs det-box width ratio */
    uint32_t iod_ratio_q8 = edist / (uint32_t)det.w;
    dg->iod_ratio_q8 = (uint16_t)(iod_ratio_q8 > 65535u ? 65535u : iod_ratio_q8);
    if (iod_ratio_q8 < (uint32_t)cfg->min_iod_ratio_q8) {
        HD_FAIL(PBF_Q_LM, 4u, P0_SUB_LM_IOD_SMALL);
    }
    if (iod_ratio_q8 > (uint32_t)cfg->max_iod_ratio_q8) {
        HD_FAIL(PBF_Q_LM, 4u, P0_SUB_LM_IOD_LARGE);
    }
    /* Normalized to 96px tile scale: require sufficient absolute eye separation */
    uint64_t norm_iod_q8 = ((uint64_t)edist * 96ULL) / (uint64_t)det_max;
    if (norm_iod_q8 < (uint64_t)cfg->min_iod_px_q8) {
        HD_FAIL(PBF_Q_SMALL, 4u, P0_SUB_LM_IOD_SMALL);
    }

    int32_t emx = (lx + rx) >> 1;
    int32_t emy = (ly + ry) >> 1;
    int32_t mmx = (mlx + mrx) >> 1;
    int32_t mmy = (mly + mry) >> 1;

    /* Box-relative eye-midpoint & nose-y placement inside det box */
    int32_t det_x0_q8 = det.x * 256;
    int32_t det_y0_q8 = det.y * 256;
    int32_t em_rel_x_q8 = (emx - det_x0_q8) / det.w; /* expected [38..218] (0.15..0.85) */
    int32_t em_rel_y_q8 = (emy - det_y0_q8) / det.h; /* expected [25..166] (0.10..0.65) */
    int32_t no_rel_y_q8 = (ny  - det_y0_q8) / det.h; /* expected [64..218] (0.25..0.85) */
    if (em_rel_x_q8 < 38 || em_rel_x_q8 > 218 ||
        em_rel_y_q8 < 25 || em_rel_y_q8 > 166 ||
        no_rel_y_q8 < 64 || no_rel_y_q8 > 218 ||
        ny <= emy) {
        HD_FAIL(PBF_Q_LM, 4u, P0_SUB_LM_ANATOMY);
    }

    /* Roll-decoupled eye-axis projections (1:1 identical math to pbf_infer_body) */
    int64_t den = (int64_t)esq;
    int64_t ndx = (int64_t)(nx - emx);
    int64_t ndy = (int64_t)(ny - emy);
    int32_t yaw_q8 = (int32_t)(((ndx * (int64_t)ex + ndy * (int64_t)ey) * 256LL) / den);
    int32_t en_v   = (int32_t)(((ndy * (int64_t)ex - ndx * (int64_t)ey) * 256LL) / den);

    int64_t mdx = (int64_t)(mmx - emx);
    int64_t mdy = (int64_t)(mmy - emy);
    int32_t mouth_yaw_q8 = (int32_t)(((mdx * (int64_t)ex + mdy * (int64_t)ey) * 256LL) / den);
    int32_t em_v         = (int32_t)(((mdy * (int64_t)ex - mdx * (int64_t)ey) * 256LL) / den);

    int64_t mwx = (int64_t)(mrx - mlx);
    int64_t mwy = (int64_t)(mry - mly);
    int32_t mw_u = (int32_t)(((mwx * (int64_t)ex + mwy * (int64_t)ey) * 256LL) / den);

    int32_t nv_q8   = (em_v > 0) ? (int32_t)(((int64_t)en_v * 256LL) / (int64_t)em_v) : 0;
    int32_t roll_q8 = (int32_t)(((int64_t)ey * 256LL) / (int64_t)ex);

    dg->yaw_q8       = (int16_t)se_clamp32(yaw_q8, -32768, 32767);
    dg->roll_q8      = (int16_t)se_clamp32(roll_q8, -32768, 32767);
    dg->mouth_yaw_q8 = (int16_t)se_clamp32(mouth_yaw_q8, -32768, 32767);
    dg->yaw_deg      = se_yaw_q8_to_deg(yaw_q8);
    dg->em_v_q8      = (uint16_t)se_clamp32(em_v, 0, 65535);
    dg->nv_q8        = (uint16_t)se_clamp32(nv_q8, 0, 65535);
    dg->mw_u_q8      = (uint16_t)se_clamp32(mw_u, 0, 65535);

    if (em_v < 105 || em_v > 520 || en_v <= 0 || en_v >= em_v ||
        nv_q8 < 25 || nv_q8 > 240 || mw_u < 65 || mw_u > 420) {
        HD_FAIL(PBF_Q_LM, 4u, P0_SUB_LM_ANATOMY);
    }

    /* Stage 5: Pose (roll / yaw / mouth-yaw) */
    if (se_abs32(roll_q8) > (int32_t)cfg->max_roll_q8) {
        HD_FAIL(PBF_Q_POSE, 5u, P0_SUB_POSE_ROLL);
    }
    if (se_abs32(yaw_q8) > (int32_t)cfg->max_yaw_q8) {
        HD_FAIL(PBF_Q_POSE, 5u, P0_SUB_POSE_YAW);
    }
    if (se_abs32(mouth_yaw_q8) > (int32_t)cfg->max_mouth_yaw_q8) {
        HD_FAIL(PBF_Q_POSE, 5u, P0_SUB_POSE_MOUTH_YAW);
    }

    /* Stage 6: Eye & Mouth Detail / Texture */
    dg->eye_detail  = in->eye_detail;
    dg->flip_err_q8 = in->flip_err_q8;
    if (in->eye_detail < cfg->min_eye_detail ||
        in->eye_std_min < cfg->min_eye_std ||
        in->mouth_std_min < cfg->min_mouth_std) {
        HD_FAIL(PBF_Q_EYE, 6u, P0_SUB_EYE_DETAIL);
    }

    /* Stage 7: Flip Equivariance & Authenticity Verification */
    uint8_t flip_lim = (se_abs32(yaw_q8) > 36) ? cfg->max_flip_side_q8 : cfg->max_flip_front_q8;
    if (in->flip_err_q8 > flip_lim) {
        HD_FAIL(PBF_Q_VERIFY, 7u, P0_SUB_FLIP_ERR);
    }
    if (!in->verify_ok) {
        HD_FAIL(PBF_Q_VERIFY, 7u, P0_SUB_VERIFY_FAIL);
    }

    dg->fail_code    = PBF_OK;
    dg->fail_stage   = 0u;
    dg->sub_reason   = (uint8_t)P0_SUB_OK;
    dg->accepted_box = det; /* Real detected face box — NEVER a synthetic fallback! */
    return PBF_OK;
#undef HD_FAIL
}

/* ============================================================================
 * 4. Default-Silent Center Guide Overlay Renderer (RGBA8888)
 * ============================================================================ */

static void se_fill_rect(uint8_t *rgba, uint32_t w, uint32_t h,
                         int32_t x0, int32_t y0, int32_t rw, int32_t rh,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (rw <= 0 || rh <= 0) return;
    int32_t x1 = x0 + rw, y1 = y0 + rh;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)w) x1 = (int32_t)w;
    if (y1 > (int32_t)h) y1 = (int32_t)h;
    for (int32_t y = y0; y < y1; ++y) {
        uint8_t *p = rgba + ((uint32_t)y * w + (uint32_t)x0) * 4u;
        for (int32_t x = x0; x < x1; ++x) {
            if (a == 255u) {
                p[0] = r; p[1] = g; p[2] = b; p[3] = 255u;
            } else {
                uint32_t inv = 255u - (uint32_t)a;
                p[0] = (uint8_t)(((uint32_t)r * a + (uint32_t)p[0] * inv + 127u) / 255u);
                p[1] = (uint8_t)(((uint32_t)g * a + (uint32_t)p[1] * inv + 127u) / 255u);
                p[2] = (uint8_t)(((uint32_t)b * a + (uint32_t)p[2] * inv + 127u) / 255u);
                p[3] = 255u;
            }
            p += 4u;
        }
    }
}

static void se_stroke_rect(uint8_t *rgba, uint32_t w, uint32_t h,
                           int32_t x0, int32_t y0, int32_t rw, int32_t rh,
                           int32_t thick, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    se_fill_rect(rgba, w, h, x0, y0, rw, thick, r, g, b, a);
    se_fill_rect(rgba, w, h, x0, y0 + rh - thick, rw, thick, r, g, b, a);
    se_fill_rect(rgba, w, h, x0, y0 + thick, thick, rh - thick * 2, r, g, b, a);
    se_fill_rect(rgba, w, h, x0 + rw - thick, y0 + thick, thick, rh - thick * 2, r, g, b, a);
}

static const char *se_toast_text(uint32_t err) {
    switch (err) {
        case PBF_NOFACE:       return P0_F20_ERR_NOFACE;
        case PBF_MULTI_FACE:   return P0_F20_ERR_MULTI;
        case PBF_Q_SMALL:      return P0_F20_ERR_SMALL;
        case PBF_Q_CROP:       return P0_F20_ERR_CROP;
        case PBF_Q_BLUR:       return P0_F20_ERR_BLUR;
        case PBF_Q_POSE:       return P0_F20_ERR_POSE;
        case PBF_Q_EYE:        return P0_F20_ERR_EYE;
        case PBF_Q_LM:         return P0_F20_ERR_LM;
        case PBF_Q_VERIFY:     return P0_F20_ERR_VERIFY;
        case PBF_NO_SLOT:      return P0_F20_ERR_NO_SLOT;
        case PBF_FULL:         return P0_F20_ERR_FULL;
        case PBF_DUP_CONFLICT: return P0_F20_ERR_CONFLICT;
        case PBF_WRONG_VIP:    return P0_F20_ERR_WRONG_VIP;
        case PBF_UNTRUSTED:    return P0_F20_ERR_UNTRUSTED;
        default:               return P0_F20_ERR_GENERIC;
    }
}

void p0_guide_render_overlay_rgba(uint8_t              *rgba,
                                  uint32_t              w,
                                  uint32_t              h,
                                  const P0GuideTickOut *tick,
                                  uint32_t              fail_toast_err) {
    if (!rgba || w < 64u || h < 64u) return;

    P0Rect g = (tick && tick->guide_box.w > 0) ? tick->guide_box : p0_guide_rect(w, h);
    int green = (tick && tick->is_green != 0u) ? 1 : 0;

    /* Crisp white framing box -> vivid Nikon emerald green when 3-frame steady */
    uint8_t cr = green ? 40u  : 255u;
    uint8_t cg = green ? 236u : 255u;
    uint8_t cb = green ? 112u : 255u;

    /* Subtle dark contrast halo so guide remains razor sharp over bright highlights */
    se_stroke_rect(rgba, w, h, g.x - 1, g.y - 1, g.w + 2, g.h + 2, 1, 0u, 0u, 0u, 148u);
    se_stroke_rect(rgba, w, h, g.x + 2, g.y + 2, g.w - 4, g.h - 4, 1, 0u, 0u, 0u, 96u);

    /* Main 2px square outline */
    se_stroke_rect(rgba, w, h, g.x, g.y, g.w, g.h, 2, cr, cg, cb, 255u);

    /* Nikon-style reinforced 4px corner L-brackets for clean optical center framing */
    int32_t clen = g.w / 6;
    if (clen < 14) clen = 14;
    if (clen > 32) clen = 32;
    const int32_t ct = 4;
    /* Top-left */
    se_fill_rect(rgba, w, h, g.x, g.y, clen, ct, cr, cg, cb, 255u);
    se_fill_rect(rgba, w, h, g.x, g.y, ct, clen, cr, cg, cb, 255u);
    /* Top-right */
    se_fill_rect(rgba, w, h, g.x + g.w - clen, g.y, clen, ct, cr, cg, cb, 255u);
    se_fill_rect(rgba, w, h, g.x + g.w - ct, g.y, ct, clen, cr, cg, cb, 255u);
    /* Bottom-left */
    se_fill_rect(rgba, w, h, g.x, g.y + g.h - ct, clen, ct, cr, cg, cb, 255u);
    se_fill_rect(rgba, w, h, g.x, g.y + g.h - clen, ct, clen, cr, cg, cb, 255u);
    /* Bottom-right */
    se_fill_rect(rgba, w, h, g.x + g.w - clen, g.y + g.h - ct, clen, ct, cr, cg, cb, 255u);
    se_fill_rect(rgba, w, h, g.x + g.w - ct, g.y + g.h - clen, ct, clen, cr, cg, cb, 255u);

    /* Default silent: ZERO posture prompts, ZERO progress bar!
     * Optional compact error toast ONLY when post-capture fail_toast_err != 0. */
    if (fail_toast_err != PBF_OK) {
        const char *msg = se_toast_text(fail_toast_err);
        uint32_t mw = z8_font20_measure_utf8(msg, 0);
        int32_t pill_w = (int32_t)mw + 36;
        if (pill_w > (int32_t)w - 24) pill_w = (int32_t)w - 24;
        int32_t pill_x = ((int32_t)w - pill_w) / 2;
        int32_t pill_y = (int32_t)h - 50;
        se_fill_rect(rgba, w, h, pill_x, pill_y, pill_w, 34, 24u, 24u, 24u, 224u);
        se_stroke_rect(rgba, w, h, pill_x, pill_y, pill_w, 34, 2, 251u, 214u, 36u, 255u);
        int32_t tx = pill_x + (pill_w - (int32_t)mw) / 2;
        if (tx < pill_x + 8) tx = pill_x + 8;
        z8_font20_draw_utf8_buf(rgba, w, h, tx, pill_y + 7, pill_x + pill_w - 8,
                                msg, 0, 251u, 214u, 36u);
    }
}
