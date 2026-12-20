/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c15) Track H — People-Mode Core 2 Slot 36 (FACE_C2_384.BIN)
 * HD Local-Zoom Coordinator, Pure-Integer BC2U 2-Head Decoder & 30 Hz Budget Scheduler.
 *
 * Strictly freestanding scalar ARM64 C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - ZERO FP / ZERO SIMD / ZERO LL-SC / ZERO .data / ZERO .bss / ZERO libc
 *   - Lives in clean zero-alias ROM bank (Bank #31 .bodynp_v1 or Bank #32 .face_c2_zoom)
 */

#include "z8_face_c2_zoom.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FC2Z_HOST_TEST)
#define FC2Z_SEC(nm)    __attribute__((section(".face_c2_zoom.text." #nm)))
#define FC2Z_RODATA(nm) __attribute__((section(".face_c2_zoom.rodata." #nm)))
#else
#define FC2Z_SEC(nm)
#define FC2Z_RODATA(nm)
#endif

/* ============================================================================
 * 1. Pure-Integer Math Tables & Helpers (0 FP, 0 SIMD, 0 Libc)
 * ============================================================================ */

/* sigmoid(x) in Q15 for x in [-8.0, +8.0] step 0.25 (65 samples = 130 B .rodata) */
static FC2Z_RODATA(sig_q15) const uint16_t k_fc2z_sig_q15[65] = {
       11,    14,    18,    23,    30,    38,    49,    63,
       81,   104,   134,   172,   220,   283,   363,   465,
      589,   755,   966,  1234,  1554,  1966,  2484,  3128,
     3906,  4858,  6009,  7374,  8813, 10496, 12362, 14346,
    16384, 18422, 20406, 22272, 23955, 25394, 26759, 27910,
    28862, 29640, 30284, 30802, 31214, 31534, 31802, 32013,
    32179, 32303, 32405, 32485, 32548, 32596, 32634, 32664,
    32687, 32705, 32719, 32730, 32738, 32745, 32750, 32754,
    32757
};

/* exp(x) in Q10 for x in [-4.0, +3.0] step 0.125 (57 samples = 114 B .rodata) */
static FC2Z_RODATA(exp_q10) const uint16_t k_fc2z_exp_q10[57] = {
       19,    21,    24,    27,    31,    35,    40,    45,
       51,    58,    65,    74,    84,    95,   108,   122,
      139,   157,   178,   202,   229,   259,   294,   333,
      377,   427,   484,   548,   621,   704,   797,   904,
     1024,  1160,  1315,  1490,  1688,  1913,  2168,  2456,
     2783,  3154,  3574,  4050,  4589,  5200,  5892,  6677,
     7566,  8573,  9715, 11008, 12474, 14135, 16017, 18149,
    20568
};

/* Exact BC2U 5-anchor priors (fine a=0..1, coarse a=2..4) */
static FC2Z_RODATA(anc_w) const uint16_t k_fc2z_anc_w[5] = { 7u, 60u, 80u, 160u, 200u };
static FC2Z_RODATA(anc_h) const uint16_t k_fc2z_anc_h[5] = { 7u, 60u, 80u, 140u, 200u };

static inline int32_t fc2z_abs32(int32_t v) { return (v < 0) ? -v : v; }
static inline int32_t fc2z_max32(int32_t a, int32_t b) { return (a > b) ? a : b; }
static inline int32_t fc2z_clamp32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static FC2Z_SEC(fc2z_zero) void fc2z_zero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static FC2Z_SEC(fc2z_copy) void fc2z_copy(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t    *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

static FC2Z_SEC(fc2z_copy_det) void fc2z_copy_det(z8_fc2z_det_t *dst, const z8_fc2z_det_t *src) {
    dst->cx     = src->cx;
    dst->cy     = src->cy;
    dst->w      = src->w;
    dst->h      = src->h;
    dst->score  = src->score;
    dst->cls_id = src->cls_id;
    dst->stage  = src->stage;
}

static FC2Z_SEC(fc2z_sigmoid_q15) uint32_t fc2z_sigmoid_q15(int32_t x_q12) {
    if (x_q12 <= -32768) return 11u;
    if (x_q12 >=  32767) return 32757u;
    uint32_t u    = (uint32_t)(x_q12 + 32768);
    uint32_t idx  = u >> 10;
    uint32_t frac = u & 1023u;
    uint32_t y0   = k_fc2z_sig_q15[idx];
    uint32_t y1   = k_fc2z_sig_q15[idx + 1u];
    return y0 + (((y1 - y0) * frac) >> 10);
}

static FC2Z_SEC(fc2z_exp_q10) uint32_t fc2z_exp_q10(int32_t x_q12) {
    if (x_q12 <= -16384) return k_fc2z_exp_q10[0];
    if (x_q12 >=  12288) return k_fc2z_exp_q10[56];
    uint32_t u    = (uint32_t)(x_q12 + 16384);
    uint32_t idx  = u >> 9;
    uint32_t frac = u & 511u;
    if (idx >= 56u) return k_fc2z_exp_q10[56];
    uint32_t y0 = k_fc2z_exp_q10[idx];
    uint32_t y1 = k_fc2z_exp_q10[idx + 1u];
    return y0 + (((y1 - y0) * frac) >> 9);
}

/* ============================================================================
 * 2. Lifecycle, Mode 3 CDNN Arena Overlay & Slot 29 Restore Policy
 * ============================================================================ */

FC2Z_SEC(z8_fc2z_init) void z8_fc2z_init(z8_fc2z_state_t *st, uint8_t facenp_neon_enabled) {
    if (!st) return;
    fc2z_zero(st, sizeof(*st));
    st->magic               = Z8_FC2Z_MAGIC;
    st->version             = Z8_FC2Z_VERSION;
    st->img_buf_mode        = 3u;
    st->ewma_s36_us         = Z8_FC2Z_DEF_S36_US;
    st->ewma_crop_dec_us    = Z8_FC2Z_DEF_CROP_DEC_US;
    st->ewma_facenp_us      = facenp_neon_enabled ? Z8_FC2Z_DEF_FACENP_NEON_US : 58000u;
    st->ewma_bodynp_us      = Z8_FC2Z_DEF_BODYNP_US;
    st->facenp_neon_enabled = facenp_neon_enabled ? 1u : 0u;
    st->min_face_score      = 250u;
    st->min_eye_score       = 200u;
}

FC2Z_SEC(z8_fc2z_eval_lifecycle) uint32_t z8_fc2z_eval_lifecycle(
    z8_fc2z_state_t *st,
    uint32_t         photo_video_sw,
    uint32_t         subj_mode,
    uint32_t         safe_bypass,
    uint32_t         disarm_req
) {
    if (!st || st->magic != Z8_FC2Z_MAGIC) return Z8_FC2Z_ACT_IDLE;

    int in_people_mode = ((photo_video_sw == 0u || photo_video_sw == 1u) &&
                          subj_mode == Z8_FC2Z_SUBJ_PEOPLE &&
                          safe_bypass == 0u && disarm_req == 0u) ? 1 : 0;

    if (!in_people_mode || !st->enabled || !st->bundle_ready) {
        st->active          = 0u;
        st->has_anchor      = 0u;
        st->rc1_miss_streak = 0u;
        if (st->qdata_clobbered != 0u) {
            st->restore_requested = 1u;
            return Z8_FC2Z_ACT_RESTORE_SLOT29;
        }
        return Z8_FC2Z_ACT_IDLE;
    }

    st->active            = 1u;
    st->restore_requested = 0u;
    return Z8_FC2Z_ACT_RUN;
}

FC2Z_SEC(z8_fc2z_on_slot29_restored) void z8_fc2z_on_slot29_restored(z8_fc2z_state_t *st) {
    if (!st || st->magic != Z8_FC2Z_MAGIC) return;
    st->qdata_clobbered   = 0u;
    st->bundle_ready      = 0u;
    st->active            = 0u;
    st->restore_requested = 0u;
    st->has_anchor        = 0u;
    st->rc1_miss_streak   = 0u;
    st->restore_completed++;
}

FC2Z_SEC(z8_fc2z_compute_mode3_img_buf) int z8_fc2z_compute_mode3_img_buf(
    z8_fc2z_state_t *st,
    uint64_t         arena_va,
    uint32_t         in_w,
    uint32_t         in_h,
    uint64_t        *out_img_arm_va,
    uint32_t        *out_ovl_off
) {
    if (!st || !out_img_arm_va || !out_ovl_off) return Z8_FC2Z_ERR_BAD_ARG;
    if (arena_va < UINT64_C(0x0A00000000) || arena_va >= UINT64_C(0x0A80000000)) {
        st->last_err = (uint32_t)(-Z8_FC2Z_ERR_MODE3_UNAVAIL);
        return Z8_FC2Z_ERR_MODE3_UNAVAIL;
    }
    if (in_w < 128u || in_w > 640u || (in_w & 31u) != 0u ||
        in_h < 128u || in_h > 480u || (in_h & 31u) != 0u) {
        return Z8_FC2Z_ERR_BAD_BUNDLE;
    }
    /* Strict Mode 3 CDNN arena overlay: placed strictly above NeuPro input staging tensor
     * inside Slot 31+32's g_pPrivate arena -> GUARANTEES 0 B Slot 3 touch (BODYMDL + FACENP safe!). */
    uint32_t img_bytes = 3u * in_w * in_h;
    uint32_t sz_in     = (((3u * in_h * in_w + in_w) * 2u) + 63u) & ~63u;
    uint32_t ovl_off   = ((sz_in + 4095u) & ~4095u) + 0x1000u;
    if ((ovl_off + img_bytes) > (Z8_FC2Z_CDNN_ARENA_LIMIT - 64u)) {
        st->last_err = (uint32_t)(-Z8_FC2Z_ERR_MODE3_UNAVAIL);
        return Z8_FC2Z_ERR_MODE3_UNAVAIL;
    }
    st->img_buf_mode  = 3u;
    st->mode3_ovl_off = ovl_off;
    *out_img_arm_va   = arena_va + (uint64_t)ovl_off;
    *out_ovl_off      = ovl_off;
    return Z8_FC2Z_OK;
}

/* ============================================================================
 * 3. Body-Guided Layer 0 Local Crop ROI Selector (2.0x .. 3.33x)
 * ============================================================================ */

static FC2Z_SEC(fc2z_finalize_roi) void fc2z_finalize_roi(
    int32_t             cx,
    int32_t             cy,
    int32_t             cw,
    int32_t             ch,
    uint32_t            l0_w,
    uint32_t            l0_h,
    z8_fc2z_crop_roi_t *roi
) {
    cw = fc2z_clamp32(cw, 96, 256);
    ch = fc2z_clamp32(ch, 64, 172);
    int32_t x0 = fc2z_clamp32(cx - (cw >> 1), 0, 384 - cw);
    int32_t y0 = fc2z_clamp32(cy - (ch >> 1), 0, 256 - ch);

    roi->cv_x0   = (int16_t)x0;
    roi->cv_y0   = (int16_t)y0;
    roi->cv_w    = (int16_t)cw;
    roi->cv_h    = (int16_t)ch;
    roi->zoom_q8 = (uint16_t)((384u * 256u + (uint32_t)(cw >> 1)) / (uint32_t)cw);

    /* Map to NV12 even-aligned Layer 0 coordinates */
    int32_t lx0 = ((x0 * (int32_t)l0_w) / 384) & ~1;
    int32_t ly0 = ((y0 * (int32_t)l0_h) / 256) & ~1;
    int32_t lcw = ((cw * (int32_t)l0_w + 192) / 384) & ~1;
    int32_t lch = ((ch * (int32_t)l0_h + 128) / 256) & ~1;
    if (lcw < 64) lcw = 64;
    if (lch < 48) lch = 48;
    if (lx0 + lcw > (int32_t)l0_w) lx0 = ((int32_t)l0_w - lcw) & ~1;
    if (ly0 + lch > (int32_t)l0_h) ly0 = ((int32_t)l0_h - lch) & ~1;
    if (lx0 < 0) lx0 = 0;
    if (ly0 < 0) ly0 = 0;
    roi->l0_x0 = (int16_t)lx0;
    roi->l0_y0 = (int16_t)ly0;
    roi->l0_w  = (int16_t)lcw;
    roi->l0_h  = (int16_t)lch;
}

FC2Z_SEC(z8_fc2z_select_crop_roi) void z8_fc2z_select_crop_roi(
    z8_fc2z_state_t            *st,
    const z8_fc2z_ipu_person_t *ipu_people,
    uint32_t                    n_people,
    uint32_t                    l0_w,
    uint32_t                    l0_h,
    uint8_t                     fsm_cross_window_active,
    z8_fc2z_crop_roi_t         *out_roi
) {
    if (!out_roi) return;
    fc2z_zero(out_roi, sizeof(*out_roi));
    out_roi->target_gid = -1;
    if (!st || !ipu_people || n_people == 0u || l0_w < 384u || l0_h < 256u) return;

    /* Priority 1: Body-only RC1 (BodyInd present, missing FaceInd — VIP preferred!) */
    int32_t rc1_idx = -1;
    for (uint32_t i = 0u; i < n_people; ++i) {
        const z8_fc2z_ipu_person_t *p = &ipu_people[i];
        if (p->has_body && !p->has_face && p->body_w >= 8 && p->body_h >= 14) {
            if (rc1_idx < 0 || (p->is_vip && !ipu_people[rc1_idx].is_vip) ||
                (!ipu_people[rc1_idx].is_vip && p->body_h > ipu_people[rc1_idx].body_h)) {
                rc1_idx = (int32_t)i;
            }
        }
    }
    if (rc1_idx >= 0) {
        const z8_fc2z_ipu_person_t *p = &ipu_people[rc1_idx];
        /* Center on upper torso/head: cy = body_cy - 0.30 * body_h */
        int32_t cx = (int32_t)p->body_cx;
        int32_t cy = (int32_t)p->body_cy - ((int32_t)p->body_h * 30) / 100;
        /* Default 2.67x (144x96 CV = native 384x256 L0); escalate to 3.33x (115x77) on miss! */
        int32_t cw = (st->rc1_miss_streak >= 1u) ? 115 : 144;
        int32_t ch = (st->rc1_miss_streak >= 1u) ?  77 :  96;
        out_roi->active     = 1u;
        out_roi->trigger    = Z8_FC2Z_TRIG_RC1;
        out_roi->target_gid = p->gid;
        fc2z_finalize_roi(cx, cy, cw, ch, l0_w, l0_h, out_roi);
        st->rc1_rescues++;
        return;
    }

    /* Priority 2: Close dual-person crossing (proximity <= 1.5x max face/body width, or active crossing FSM) */
    int32_t cross_a = -1, cross_b = -1;
    for (uint32_t i = 0u; i < n_people && cross_a < 0; ++i) {
        for (uint32_t j = i + 1u; j < n_people; ++j) {
            const z8_fc2z_ipu_person_t *a = &ipu_people[i];
            const z8_fc2z_ipu_person_t *b = &ipu_people[j];
            int32_t ax = a->has_face ? (int32_t)a->face_cx : (int32_t)a->body_cx;
            int32_t ay = a->has_face ? (int32_t)a->face_cy : (int32_t)a->body_cy;
            int32_t aw = a->has_face ? (int32_t)a->face_w  : (int32_t)a->body_w;
            int32_t bx = b->has_face ? (int32_t)b->face_cx : (int32_t)b->body_cx;
            int32_t by = b->has_face ? (int32_t)b->face_cy : (int32_t)b->body_cy;
            int32_t bw = b->has_face ? (int32_t)b->face_w  : (int32_t)b->body_w;
            int32_t ref_w = fc2z_max32(fc2z_max32(aw, bw), 16);
            int32_t dx = fc2z_abs32(ax - bx);
            int32_t dy = fc2z_abs32(ay - by);
            int32_t prox = (fsm_cross_window_active != 0u) ? (ref_w * 5) / 2 : (ref_w * 3) / 2;
            if (dx <= prox && dy <= (ref_w * 2)) {
                cross_a = (int32_t)i;
                cross_b = (int32_t)j;
                break;
            }
        }
    }
    if (cross_a >= 0) {
        const z8_fc2z_ipu_person_t *a = &ipu_people[cross_a];
        const z8_fc2z_ipu_person_t *b = &ipu_people[cross_b];
        int32_t ax = a->has_face ? (int32_t)a->face_cx : (int32_t)a->body_cx;
        int32_t ay = a->has_face ? (int32_t)a->face_cy : (int32_t)a->body_cy;
        int32_t bx = b->has_face ? (int32_t)b->face_cx : (int32_t)b->body_cx;
        int32_t by = b->has_face ? (int32_t)b->face_cy : (int32_t)b->body_cy;
        int32_t cx = (ax + bx) >> 1;
        int32_t cy = (ay + by) >> 1;
        int32_t span_x = fc2z_abs32(ax - bx) + 84;
        int32_t cw = fc2z_clamp32(span_x, 144, 192); /* 2.0x .. 2.67x covering both faces */
        int32_t ch = (cw * 2) / 3;
        out_roi->active     = 1u;
        out_roi->trigger    = Z8_FC2Z_TRIG_DUAL_CROSSING;
        out_roi->target_gid = a->is_vip ? a->gid : (b->is_vip ? b->gid : a->gid);
        fc2z_finalize_roi(cx, cy, cw, ch, l0_w, l0_h, out_roi);
        st->crossing_zooms++;
        return;
    }

    /* Priority 3: Tiny / quantized face (<= 32 cv384 px) — VIP preferred */
    int32_t tiny_idx = -1;
    for (uint32_t i = 0u; i < n_people; ++i) {
        const z8_fc2z_ipu_person_t *p = &ipu_people[i];
        if (!p->has_face || p->face_w <= 0 || p->face_h <= 0) continue;
        int32_t fdim = fc2z_max32((int32_t)p->face_w, (int32_t)p->face_h);
        if (fdim <= 32) {
            if (tiny_idx < 0 || (p->is_vip && !ipu_people[tiny_idx].is_vip) ||
                (!ipu_people[tiny_idx].is_vip && fdim < fc2z_max32(ipu_people[tiny_idx].face_w, ipu_people[tiny_idx].face_h))) {
                tiny_idx = (int32_t)i;
            }
        }
    }
    if (tiny_idx >= 0) {
        const z8_fc2z_ipu_person_t *p = &ipu_people[tiny_idx];
        int32_t fdim = fc2z_max32((int32_t)p->face_w, (int32_t)p->face_h);
        /* 12-px anti-jitter deadband anchor prevents crop-grid jitter! */
        int32_t cx = (int32_t)p->face_cx;
        int32_t cy = (int32_t)p->face_cy;
        if (!st->has_anchor || fc2z_abs32(cx - (int32_t)st->anchor_cx) > 12 ||
            fc2z_abs32(cy - (int32_t)st->anchor_cy) > 12) {
            st->anchor_cx  = (int16_t)cx;
            st->anchor_cy  = (int16_t)cy;
            st->has_anchor = 1u;
        }
        int32_t cw, ch;
        if (fdim <= 10)      { cw = 115; ch = 77;  } /* 3.33x */
        else if (fdim <= 21) { cw = 144; ch = 96;  } /* 2.67x (1:1 native L0) */
        else                 { cw = 192; ch = 128; } /* 2.00x */
        out_roi->active     = 1u;
        out_roi->trigger    = Z8_FC2Z_TRIG_TINY_FACE;
        out_roi->target_gid = p->gid;
        fc2z_finalize_roi((int32_t)st->anchor_cx, (int32_t)st->anchor_cy, cw, ch, l0_w, l0_h, out_roi);
        st->tiny_face_refines++;
        return;
    }

    /* All visible faces are large & clean (> 32 cv384 px) -> 0 ms idle skip! */
    st->idle_skips++;
}

/* ============================================================================
 * 4. Pure-Integer BC2U 2-Head People Decoder (cls 2=REye, 3=LEye, 1=Face, 5=Head)
 * ============================================================================ */

FC2Z_SEC(z8_fc2z_decode_bc2u_2head_int) uint32_t z8_fc2z_decode_bc2u_2head_int(
    const int16_t *fine_i16,
    const int16_t *coarse_i16,
    uint32_t       fine_scale_q24,
    uint32_t       coarse_scale_q24,
    uint16_t       min_face_score,
    uint16_t       min_eye_score,
    z8_fc2z_det_t *out_dets,
    uint32_t       max_out
) {
    if (!fine_i16 || !coarse_i16 || !out_dets || max_out == 0u ||
        fine_scale_q24 == 0u || coarse_scale_q24 == 0u) {
        return 0u;
    }

    z8_fc2z_det_t cands[32];
    uint32_t n_cand = 0u;
    uint32_t min_sc_any = (min_eye_score < min_face_score) ? (uint32_t)min_eye_score : (uint32_t)min_face_score;
    if (min_sc_any < 100u) min_sc_any = 100u;

    /* Stage 0 = fine (16x24, stride 16, 2 anc); Stage 1 = coarse (8x12, stride 32, 3 anc) */
    for (uint32_t st = 0u; st < 2u; ++st) {
        const int16_t *base = (st == 0u) ? fine_i16 : coarse_i16;
        uint32_t scale_q24  = (st == 0u) ? fine_scale_q24 : coarse_scale_q24;
        uint32_t gh         = (st == 0u) ? 16u : 8u;
        uint32_t gw         = (st == 0u) ? 24u : 12u;
        uint32_t step_px    = (st == 0u) ? 16u : 32u;
        uint32_t n_anc      = (st == 0u) ? 2u  : 3u;
        uint32_t plane      = gh * gw;
        /* Fast obj pre-filter: sigmoid(-2.21) ~ 0.099 -> skip cells below -9050 Q12 */
        int32_t min_obj_raw = (int32_t)(-((INT64_C(9050) << 12) / (int64_t)scale_q24)) - 1;

        for (uint32_t an = 0u; an < n_anc; ++an) {
            uint32_t a       = (st == 1u) ? (2u + an) : an;
            uint32_t ch_base = an * 11u;
            const int16_t *p_tx  = base + (ch_base + 0u) * plane;
            const int16_t *p_ty  = base + (ch_base + 1u) * plane;
            const int16_t *p_tw  = base + (ch_base + 2u) * plane;
            const int16_t *p_th  = base + (ch_base + 3u) * plane;
            const int16_t *p_obj = base + (ch_base + 4u) * plane;

            /* Active class pairs per anchor (exact BC2U People mapping):
             *   a=0 (fine 7x7):     cls 2=REye, cls 3=LEye
             *   a=1 (fine 60x60):   cls 1=Face, cls 5=Head
             *   a=2 (coarse 80x80): cls 4=FullBody
             *   a=3 (coarse 160x140): cls 0=Body
             *   a=4 (coarse 200x200): cls 1=Face, cls 5=Head */
            uint32_t c_ids[2], n_cls;
            if (a == 0u)      { c_ids[0] = Z8_FC2Z_CLS_REYE; c_ids[1] = Z8_FC2Z_CLS_LEYE; n_cls = 2u; }
            else if (a == 1u) { c_ids[0] = Z8_FC2Z_CLS_FACE; c_ids[1] = Z8_FC2Z_CLS_HEAD; n_cls = 2u; }
            else if (a == 2u) { c_ids[0] = Z8_FC2Z_CLS_FULLBODY; c_ids[1] = 0u; n_cls = 1u; }
            else if (a == 3u) { c_ids[0] = Z8_FC2Z_CLS_BODY;     c_ids[1] = 0u; n_cls = 1u; }
            else              { c_ids[0] = Z8_FC2Z_CLS_FACE; c_ids[1] = Z8_FC2Z_CLS_HEAD; n_cls = 2u; }

            for (uint32_t row = 0u; row < gh; ++row) {
                uint32_t row_off = row * gw;
                for (uint32_t col = 0u; col < gw; ++col) {
                    uint32_t idx = row_off + col;
                    int16_t raw_obj = p_obj[idx];
                    if ((int32_t)raw_obj < min_obj_raw) continue;
                    int32_t obj_q12 = (int32_t)(((int64_t)raw_obj * (int64_t)scale_q24) >> 12);
                    if (obj_q12 < -9050) continue;
                    uint32_t obj_q15 = fc2z_sigmoid_q15(obj_q12);
                    if (obj_q15 < 3277u) continue;

                    for (uint32_t k = 0u; k < n_cls; ++k) {
                        uint32_t cid  = c_ids[k];
                        int16_t  craw = base[(ch_base + 5u + cid) * plane + idx];
                        int32_t  cq12 = (int32_t)(((int64_t)craw * (int64_t)scale_q24) >> 12);
                        uint32_t cp   = fc2z_sigmoid_q15(cq12);
                        uint32_t comb = (obj_q15 * cp) >> 15;
                        uint32_t sc   = (comb * 1000u + 16384u) >> 15;
                        uint32_t thr  = (cid == Z8_FC2Z_CLS_LEYE || cid == Z8_FC2Z_CLS_REYE)
                                      ? (uint32_t)min_eye_score : (uint32_t)min_face_score;
                        if (sc < thr || sc < min_sc_any) continue;
                        if (sc > 1000u) sc = 1000u;

                        int32_t tx_q12 = (int32_t)(((int64_t)p_tx[idx] * (int64_t)scale_q24) >> 12);
                        int32_t ty_q12 = (int32_t)(((int64_t)p_ty[idx] * (int64_t)scale_q24) >> 12);
                        int32_t tw_q12 = (int32_t)(((int64_t)p_tw[idx] * (int64_t)scale_q24) >> 12);
                        int32_t th_q12 = (int32_t)(((int64_t)p_th[idx] * (int64_t)scale_q24) >> 12);

                        int32_t cx = (int32_t)((((uint64_t)fc2z_sigmoid_q15(tx_q12) + ((uint64_t)col << 15)) * step_px + 16384u) >> 15);
                        int32_t cy = (int32_t)((((uint64_t)fc2z_sigmoid_q15(ty_q12) + ((uint64_t)row << 15)) * step_px + 16384u) >> 15);
                        int32_t bw = (int32_t)(((uint64_t)k_fc2z_anc_w[a] * (uint64_t)fc2z_exp_q10(tw_q12) + 512u) >> 10);
                        int32_t bh = (int32_t)(((uint64_t)k_fc2z_anc_h[a] * (uint64_t)fc2z_exp_q10(th_q12) + 512u) >> 10);

                        int32_t l = cx - (bw / 2), t = cy - (bh / 2);
                        int32_t r = l + bw, bot = t + bh;
                        if (r > 383) { bw -= (r - 383); cx = (383 - bw) + (bw / 2); }
                        if (l < 0)   { bw += l; cx = bw / 2; }
                        if (bot > 255) { bh -= (bot - 255); cy = (255 - bh) + (bh / 2); }
                        if (t < 0)   { bh += t; cy = bh / 2; }
                        if (cx < 0 || cx > 383 || cy < 0 || cy > 255 || bw < 2 || bw > 384 || bh < 2 || bh > 256) {
                            continue;
                        }

                        z8_fc2z_det_t d;
                        d.cx     = (int16_t)cx;
                        d.cy     = (int16_t)cy;
                        d.w      = (int16_t)bw;
                        d.h      = (int16_t)bh;
                        d.score  = (uint16_t)sc;
                        d.cls_id = (uint8_t)cid;
                        d.stage  = (uint8_t)st;

                        if (n_cand < 32u) {
                            fc2z_copy_det(&cands[n_cand++], &d);
                        } else {
                            uint32_t min_i = 0u;
                            for (uint32_t m = 1u; m < 32u; ++m) {
                                if (cands[m].score < cands[min_i].score) min_i = m;
                            }
                            if (d.score > cands[min_i].score) fc2z_copy_det(&cands[min_i], &d);
                        }
                    }
                }
            }
        }
    }

    /* Per-class 0.80 center-distance NMS */
    for (uint32_t i = 0u; i < n_cand; ++i) {
        if (cands[i].score == 0u) continue;
        for (uint32_t j = i + 1u; j < n_cand; ++j) {
            if (cands[j].score == 0u || cands[i].cls_id != cands[j].cls_id) continue;
            int32_t dx  = fc2z_abs32((int32_t)cands[i].cx - (int32_t)cands[j].cx);
            int32_t dy  = fc2z_abs32((int32_t)cands[i].cy - (int32_t)cands[j].cy);
            int32_t tx5 = 2 * ((int32_t)cands[i].w + (int32_t)cands[j].w);
            int32_t ty5 = 2 * ((int32_t)cands[i].h + (int32_t)cands[j].h);
            if (!(tx5 > dx * 5 && ty5 > dy * 5)) continue;
            if (cands[j].score > cands[i].score) {
                cands[i].score = 0u;
                break;
            }
            cands[j].score = 0u;
        }
    }

    /* Compact & sort descending by score */
    uint32_t n_out = 0u;
    for (uint32_t i = 0u; i < n_cand; ++i) {
        if (cands[i].score > 0u) {
            if (n_out != i) fc2z_copy_det(&cands[n_out], &cands[i]);
            n_out++;
        }
    }
    for (uint32_t i = 0u; i < n_out; ++i) {
        uint32_t best = i;
        for (uint32_t j = i + 1u; j < n_out; ++j) {
            if (cands[j].score > cands[best].score) best = j;
        }
        if (best != i) {
            z8_fc2z_det_t tmp;
            fc2z_copy_det(&tmp, &cands[i]);
            fc2z_copy_det(&cands[i], &cands[best]);
            fc2z_copy_det(&cands[best], &tmp);
        }
    }
    if (n_out > max_out) n_out = max_out;
    for (uint32_t i = 0u; i < n_out; ++i) fc2z_copy_det(&out_dets[i], &cands[i]);
    return n_out;
}

/* ============================================================================
 * 5. Crop -> Native Layer 0 + CV384 Mapping & Face <-> Eye <-> Head Association
 * ============================================================================ */

static FC2Z_SEC(fc2z_map_box_cv) void fc2z_map_box_cv(
    const z8_fc2z_det_t      *d,
    const z8_fc2z_crop_roi_t *roi,
    int16_t *out_cx, int16_t *out_cy, int16_t *out_w, int16_t *out_h
) {
    int32_t cx = (int32_t)roi->cv_x0 + (((int32_t)d->cx * (int32_t)roi->cv_w + 192) / 384);
    int32_t cy = (int32_t)roi->cv_y0 + (((int32_t)d->cy * (int32_t)roi->cv_h + 128) / 256);
    int32_t bw = ((int32_t)d->w * (int32_t)roi->cv_w + 192) / 384;
    int32_t bh = ((int32_t)d->h * (int32_t)roi->cv_h + 128) / 256;
    *out_cx = (int16_t)fc2z_clamp32(cx, 0, 383);
    *out_cy = (int16_t)fc2z_clamp32(cy, 0, 255);
    *out_w  = (int16_t)fc2z_clamp32(bw, 2, 384);
    *out_h  = (int16_t)fc2z_clamp32(bh, 2, 256);
}

static FC2Z_SEC(fc2z_map_box_l0) void fc2z_map_box_l0(
    const z8_fc2z_det_t      *d,
    const z8_fc2z_crop_roi_t *roi,
    uint32_t l0_w, uint32_t l0_h,
    int16_t *out_x0, int16_t *out_y0, int16_t *out_x1, int16_t *out_y1
) {
    int32_t cx = (int32_t)roi->l0_x0 + (((int32_t)d->cx * (int32_t)roi->l0_w + 192) / 384);
    int32_t cy = (int32_t)roi->l0_y0 + (((int32_t)d->cy * (int32_t)roi->l0_h + 128) / 256);
    int32_t bw = ((int32_t)d->w * (int32_t)roi->l0_w + 192) / 384;
    int32_t bh = ((int32_t)d->h * (int32_t)roi->l0_h + 128) / 256;
    if (bw < 6) bw = 6;
    if (bh < 6) bh = 6;
    int32_t x0 = fc2z_clamp32(cx - (bw >> 1), 0, (int32_t)l0_w - 2);
    int32_t y0 = fc2z_clamp32(cy - (bh >> 1), 0, (int32_t)l0_h - 2);
    int32_t x1 = fc2z_clamp32(x0 + bw, x0 + 2, (int32_t)l0_w - 1);
    int32_t y1 = fc2z_clamp32(y0 + bh, y0 + 2, (int32_t)l0_h - 1);
    *out_x0 = (int16_t)x0;
    *out_y0 = (int16_t)y0;
    *out_x1 = (int16_t)x1;
    *out_y1 = (int16_t)y1;
}

static FC2Z_SEC(fc2z_eye_in_face) int fc2z_eye_in_face(
    const z8_fc2z_det_t *eye, const z8_fc2z_det_t *face
) {
    int32_t pad_x = ((int32_t)face->w * 20) / 100 + 4;
    int32_t pad_y = ((int32_t)face->h * 20) / 100 + 4;
    int32_t dx    = fc2z_abs32((int32_t)eye->cx - (int32_t)face->cx);
    int32_t dy    = fc2z_abs32((int32_t)eye->cy - (int32_t)face->cy);
    int32_t elong = fc2z_max32((int32_t)eye->w, (int32_t)eye->h);
    int32_t flong = fc2z_max32((int32_t)face->w, (int32_t)face->h);
    if (dx > ((int32_t)face->w >> 1) + pad_x) return 0;
    if (dy > ((int32_t)face->h >> 1) + pad_y) return 0;
    if (elong * 100 > flong * 65) return 0;
    return 1;
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FC2Z_HOST_TEST)
static __attribute__((section(".core2_hd_aux.j4"), noinline))
#else
static
#endif
int32_t fc2z_find_priority_anchor(
    const z8_fc2z_det_t        *crop_dets,
    uint32_t                    n_dets,
    const z8_fc2z_crop_roi_t   *roi,
    const z8_fc2z_ipu_person_t *ipu_people,
    uint32_t                    n_ipu
) {
    if (!ipu_people || n_ipu == 0u) return -1;
    int32_t pref_i = -1;
    for (uint32_t i = 0u; i < n_ipu; ++i) {
        if (ipu_people[i].is_vip) { pref_i = (int32_t)i; break; }
        if (pref_i < 0 && roi->target_gid >= 0 && ipu_people[i].gid == roi->target_gid) pref_i = (int32_t)i;
    }
    if (pref_i < 0) return -1;
    const z8_fc2z_ipu_person_t *ip = &ipu_people[pref_i];
    int32_t rx = ip->has_face ? (int32_t)ip->face_cx : (int32_t)ip->body_cx;
    int32_t ry = ip->has_face ? (int32_t)ip->face_cy
                              : ((int32_t)ip->body_cy - ((int32_t)ip->body_h * 30) / 100);
    int32_t best_a = -1, best_d2 = 36 * 36 + 1;
    for (uint32_t i = 0u; i < n_dets; ++i) {
        if (crop_dets[i].cls_id != Z8_FC2Z_CLS_FACE && crop_dets[i].cls_id != Z8_FC2Z_CLS_HEAD) continue;
        int16_t mcx, mcy, mw, mh;
        fc2z_map_box_cv(&crop_dets[i], roi, &mcx, &mcy, &mw, &mh);
        int32_t dx = (int32_t)mcx - rx, dy = (int32_t)mcy - ry;
        int32_t d2 = dx * dx + dy * dy;
        if (d2 < best_d2 && (crop_dets[i].cls_id == Z8_FC2Z_CLS_FACE || best_a < 0)) {
            best_d2 = d2;
            best_a  = (int32_t)i;
        }
    }
    return best_a;
}

FC2Z_SEC(z8_fc2z_associate_and_map) uint32_t z8_fc2z_associate_and_map(
    z8_fc2z_state_t            *st,
    const z8_fc2z_det_t        *crop_dets,
    uint32_t                    n_dets,
    const z8_fc2z_crop_roi_t   *roi,
    const z8_fc2z_ipu_person_t *ipu_people,
    uint32_t                    n_ipu,
    uint32_t                    l0_w,
    uint32_t                    l0_h,
    z8_fc2z_person_out_t        out_people[2]
) {
    if (!out_people || !roi || !roi->active) return 0u;
    fc2z_zero(out_people, sizeof(z8_fc2z_person_out_t) * 2u);

    /* j4: Prioritize VIP / Nikon active e0 target (roi->target_gid) into anchors[0] */
    int32_t anchors[2] = { -1, -1 };
    uint32_t n_out = 0u;
    int32_t pa = fc2z_find_priority_anchor(crop_dets, n_dets, roi, ipu_people, n_ipu);
    if (pa >= 0) anchors[n_out++] = pa;
    /* Fill remaining slots (up to 2) with highest-scoring non-duplicate Face (fallback Head) */
    for (uint32_t pass = 0u; pass < 2u && n_out < 2u; ++pass) {
        uint8_t want_cls = (pass == 0u) ? Z8_FC2Z_CLS_FACE : Z8_FC2Z_CLS_HEAD;
        for (uint32_t i = 0u; i < n_dets && n_out < 2u; ++i) {
            if (crop_dets[i].cls_id != want_cls) continue;
            /* Avoid duplicating an already-added face with its overlapping head */
            int dup = 0;
            for (uint32_t k = 0u; k < n_out; ++k) {
                const z8_fc2z_det_t *prev = &crop_dets[anchors[k]];
                if (fc2z_abs32((int32_t)crop_dets[i].cx - (int32_t)prev->cx) < ((int32_t)prev->w * 3) / 4 &&
                    fc2z_abs32((int32_t)crop_dets[i].cy - (int32_t)prev->cy) < ((int32_t)prev->h * 3) / 4) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) anchors[n_out++] = (int32_t)i;
        }
    }

    if (st) {
        if (roi->trigger == Z8_FC2Z_TRIG_RC1) {
            if (n_out == 0u) {
                if (st->rc1_miss_streak < 255u) st->rc1_miss_streak++;
            } else {
                st->rc1_miss_streak = 0u;
            }
        } else {
            st->rc1_miss_streak = 0u;
        }
    }

    for (uint32_t k = 0u; k < n_out; ++k) {
        const z8_fc2z_det_t *fd = &crop_dets[anchors[k]];
        z8_fc2z_person_out_t *po = &out_people[k];
        po->matched_gid = roi->target_gid;
        po->flags       = Z8_FC2Z_PFL_FROM_C2_ZOOM;
        if (roi->trigger == Z8_FC2Z_TRIG_RC1) po->flags |= Z8_FC2Z_PFL_RC1_RESCUED;

        if (fd->cls_id == Z8_FC2Z_CLS_FACE) {
            po->flags     |= Z8_FC2Z_PFL_HAS_FACE;
            po->face_score = fd->score;
        } else {
            po->flags     |= Z8_FC2Z_PFL_HAS_HEAD;
            po->head_score = fd->score;
        }
        fc2z_map_box_l0(fd, roi, l0_w, l0_h,
                        &po->face_l0_x0, &po->face_l0_y0, &po->face_l0_x1, &po->face_l0_y1);
        fc2z_map_box_cv(fd, roi, &po->face_cv_cx, &po->face_cv_cy, &po->face_cv_w, &po->face_cv_h);

        /* Associate best matching Head, LEye (cls 3), and REye (cls 2) */
        uint16_t best_le = 0u, best_re = 0u, best_hd = po->head_score;
        for (uint32_t i = 0u; i < n_dets; ++i) {
            const z8_fc2z_det_t *d = &crop_dets[i];
            if (d->cls_id == Z8_FC2Z_CLS_LEYE && d->score > best_le && fc2z_eye_in_face(d, fd)) {
                best_le    = d->score;
                po->flags |= Z8_FC2Z_PFL_HAS_LEYE;
                fc2z_map_box_cv(d, roi, &po->leye_cv_cx, &po->leye_cv_cy, &po->leye_cv_w, &po->leye_cv_h);
                int16_t ex0, ey0, ex1, ey1;
                fc2z_map_box_l0(d, roi, l0_w, l0_h, &ex0, &ey0, &ex1, &ey1);
                po->leye_l0_cx = (int16_t)(((int32_t)ex0 + (int32_t)ex1) >> 1);
                po->leye_l0_cy = (int16_t)(((int32_t)ey0 + (int32_t)ey1) >> 1);
            } else if (d->cls_id == Z8_FC2Z_CLS_REYE && d->score > best_re && fc2z_eye_in_face(d, fd)) {
                best_re    = d->score;
                po->flags |= Z8_FC2Z_PFL_HAS_REYE;
                fc2z_map_box_cv(d, roi, &po->reye_cv_cx, &po->reye_cv_cy, &po->reye_cv_w, &po->reye_cv_h);
                int16_t ex0, ey0, ex1, ey1;
                fc2z_map_box_l0(d, roi, l0_w, l0_h, &ex0, &ey0, &ex1, &ey1);
                po->reye_l0_cx = (int16_t)(((int32_t)ex0 + (int32_t)ex1) >> 1);
                po->reye_l0_cy = (int16_t)(((int32_t)ey0 + (int32_t)ey1) >> 1);
            } else if (d->cls_id == Z8_FC2Z_CLS_HEAD && d->score > best_hd &&
                       fc2z_abs32((int32_t)d->cx - (int32_t)fd->cx) <= (int32_t)d->w &&
                       fc2z_abs32((int32_t)d->cy - (int32_t)fd->cy) <= (int32_t)d->h) {
                best_hd        = d->score;
                po->head_score = d->score;
                po->flags     |= Z8_FC2Z_PFL_HAS_HEAD;
                fc2z_map_box_cv(d, roi, &po->head_cv_cx, &po->head_cv_cy, &po->head_cv_w, &po->head_cv_h);
            }
        }
        po->eye_score = (best_le > best_re) ? best_le : best_re;

        /* Associate nearest IPU0 person gid in CV384 space (for multi-person crossings!) */
        if (ipu_people && n_ipu > 0u) {
            int32_t best_d2 = 0x7FFFFFFF;
            int32_t best_gid = po->matched_gid;
            for (uint32_t i = 0u; i < n_ipu; ++i) {
                const z8_fc2z_ipu_person_t *ip = &ipu_people[i];
                int32_t ref_x = ip->has_face ? (int32_t)ip->face_cx : (int32_t)ip->body_cx;
                int32_t ref_y = ip->has_face ? (int32_t)ip->face_cy
                                             : ((int32_t)ip->body_cy - ((int32_t)ip->body_h * 30) / 100);
                int32_t dx = (int32_t)po->face_cv_cx - ref_x;
                int32_t dy = (int32_t)po->face_cv_cy - ref_y;
                int32_t d2 = dx * dx + dy * dy;
                if (d2 < best_d2) {
                    best_d2  = d2;
                    best_gid = ip->gid;
                }
            }
            if (best_d2 <= (36 * 36)) po->matched_gid = best_gid;
            else po->matched_gid = -1;
        }
    }
    return n_out;
}

/* ============================================================================
 * 6. Same-Frame 30 Hz Budget Enforcer & Zero-LL/SC Seqlock Mailbox
 * ============================================================================ */

FC2Z_SEC(z8_fc2z_plan_frame_budget) void z8_fc2z_plan_frame_budget(
    z8_fc2z_state_t          *st,
    const z8_fc2z_crop_roi_t *roi,
    uint8_t                   need_reid_verify,
    uint8_t                   need_body_probe,
    z8_fc2z_budget_plan_t    *out_plan
) {
    if (!out_plan) return;
    fc2z_zero(out_plan, sizeof(*out_plan));
    if (!st) return;

    st->tick_seq++;
    uint32_t s36_core = (st->ewma_s36_us > 0u) ? st->ewma_s36_us : Z8_FC2Z_DEF_S36_US;
    uint32_t crop_dec = (st->ewma_crop_dec_us > 0u) ? st->ewma_crop_dec_us : Z8_FC2Z_DEF_CROP_DEC_US;
    uint32_t fnp_us   = (st->ewma_facenp_us > 0u) ? st->ewma_facenp_us
                      : (st->facenp_neon_enabled ? Z8_FC2Z_DEF_FACENP_NEON_US : 58000u);
    uint32_t bnp_us   = (st->ewma_bodynp_us > 0u) ? st->ewma_bodynp_us : Z8_FC2Z_DEF_BODYNP_US;

    int want_s36 = (st->active && roi && roi->active) ? 1 : 0;
    out_plan->hd_zoom_fsm_flag = want_s36 ? 1u : 0u;

    /* Core 2 Slot 36 (~15.5 ms) + NEON FACENP V3 (~12.0 ms) = ~27.5 ms < 33.33 ms!
     * Check total serial budget (incl. crop+decode) against 33.33 ms 30 Hz frame period: */
    uint32_t s36_full = s36_core + crop_dec;
    uint32_t est = 0u;

    if (want_s36) {
        if ((s36_core + fnp_us) <= Z8_FC2Z_BUDGET_30HZ_US && st->facenp_neon_enabled) {
            out_plan->same_frame_s36_fnp = 1u;
        }
        /* Can Slot 36 + FACENP fit inside one 33.33 ms tick? */
        if (need_reid_verify && (s36_full + fnp_us) <= Z8_FC2Z_BUDGET_30HZ_US) {
            out_plan->run_slot36 = 1u;
            out_plan->run_facenp = 1u;
            est = s36_full + fnp_us;
            st->facenp_same_frame_ok++;
            if (need_body_probe && (est + bnp_us) <= Z8_FC2Z_BUDGET_30HZ_US) {
                out_plan->run_bodynp = 1u;
                est += bnp_us;
            }
        } else if (need_reid_verify && out_plan->same_frame_s36_fnp && (st->stagger_phase & 1u) == 0u) {
            /* Alternate 30 Hz frame: run NEON FACENP (+ BODYNP) cleanly within 19.5 ms < 33.3 ms! */
            out_plan->run_slot36 = (s36_full <= Z8_FC2Z_SAFE_BUDGET_US && !need_body_probe && (s36_core + fnp_us) <= Z8_FC2Z_BUDGET_30HZ_US) ? 1u : 0u;
            out_plan->run_facenp = 1u;
            est = fnp_us + (out_plan->run_slot36 ? s36_core : 0u);
            if (out_plan->run_slot36) st->facenp_same_frame_ok++;
            if (need_body_probe && (est + bnp_us) <= Z8_FC2Z_BUDGET_30HZ_US) {
                out_plan->run_bodynp = 1u;
                est += bnp_us;
            }
        } else {
            /* Standard 30 Hz tick: Slot 36 (23.5 ms) + BODYNP V1 (7.5 ms) = 31.0 ms < 33.3 ms! */
            out_plan->run_slot36 = 1u;
            est = s36_full;
            if (need_body_probe && (est + bnp_us) <= Z8_FC2Z_BUDGET_30HZ_US) {
                out_plan->run_bodynp = 1u;
                est += bnp_us;
            } else if (need_reid_verify && !st->facenp_neon_enabled && (st->tick_seq % 6u) == 0u) {
                /* Legacy scalar FACENP fallback: 5 Hz stagger (matches Track F R2 29.96 Hz 0-gap!) */
                out_plan->run_facenp = 1u;
                est += fnp_us;
            }
        }
        st->stagger_phase++;
    } else {
        /* Idle Slot 36 (0 ms): run NEON FACENP (12 ms) + BODYNP (7.5 ms) = 19.5 ms << 33.3 ms! */
        if (need_reid_verify) {
            out_plan->run_facenp = 1u;
            est += fnp_us;
        }
        if (need_body_probe && (est + bnp_us) <= Z8_FC2Z_BUDGET_30HZ_US) {
            out_plan->run_bodynp = 1u;
            est += bnp_us;
        }
    }
    out_plan->est_tick_us = est;
}

FC2Z_SEC(z8_fc2z_record_timings) void z8_fc2z_record_timings(
    z8_fc2z_state_t *st,
    uint32_t         s36_us,
    uint32_t         crop_dec_us,
    uint32_t         facenp_us,
    uint32_t         bodynp_us
) {
    if (!st) return;
    if (s36_us > 0u)      st->ewma_s36_us      = (st->ewma_s36_us * 3u + s36_us + 2u) >> 2;
    if (crop_dec_us > 0u) st->ewma_crop_dec_us = (st->ewma_crop_dec_us * 3u + crop_dec_us + 2u) >> 2;
    if (facenp_us > 0u)   st->ewma_facenp_us   = (st->ewma_facenp_us * 3u + facenp_us + 2u) >> 2;
    if (bodynp_us > 0u)   st->ewma_bodynp_us   = (st->ewma_bodynp_us * 3u + bodynp_us + 2u) >> 2;
}

FC2Z_SEC(z8_fc2z_mbox_publish) void z8_fc2z_mbox_publish(
    z8_fc2z_state_t            *st,
    uint32_t                    frame_id,
    const z8_fc2z_crop_roi_t   *roi,
    const z8_fc2z_person_out_t *people,
    uint32_t                    n_people
) {
    if (!st) return;
    z8_fc2z_mbox_t tmp;
    fc2z_zero(&tmp, sizeof(tmp));
    tmp.frame_id     = frame_id;
    tmp.active       = (roi && roi->active) ? 1u : 0u;
    tmp.trigger      = roi ? roi->trigger : 0u;
    tmp.person_count = (uint8_t)((n_people > 2u) ? 2u : n_people);
    tmp.hd_zoom_flag = tmp.active;
    tmp.zoom_q8      = roi ? roi->zoom_q8 : 256u;
    tmp.crop_cv_x0   = roi ? roi->cv_x0 : 0;
    tmp.crop_cv_y0   = roi ? roi->cv_y0 : 0;
    tmp.crop_cv_w    = roi ? roi->cv_w  : 384;
    tmp.crop_cv_h    = roi ? roi->cv_h  : 256;
    if (people) {
        for (uint32_t i = 0u; i < tmp.person_count; ++i) {
            fc2z_copy(&tmp.persons[i], &people[i], sizeof(z8_fc2z_person_out_t));
        }
    }

    uint32_t cur = __atomic_load_n(&st->mbox.seq, __ATOMIC_RELAXED);
    uint32_t odd = (cur & ~1u) + 1u;
    __atomic_store_n(&st->mbox.seq, odd, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);

    const uint32_t *src = (const uint32_t *)&tmp;
    uint32_t       *dst = (uint32_t *)&st->mbox;
    for (uint32_t i = 1u; i < (uint32_t)(sizeof(z8_fc2z_mbox_t) / 4u); ++i) {
        __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
    }

    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&st->mbox.seq, odd + 1u, __ATOMIC_RELEASE);
}

FC2Z_SEC(z8_fc2z_mbox_read_snapshot) int z8_fc2z_mbox_read_snapshot(
    const z8_fc2z_state_t *st,
    z8_fc2z_mbox_t        *out_snap
) {
    if (!st || !out_snap) return 0;
    for (uint32_t tries = 0u; tries < 4u; ++tries) {
        uint32_t s1 = __atomic_load_n(&st->mbox.seq, __ATOMIC_ACQUIRE);
        if (s1 == 0u || (s1 & 1u) != 0u) continue;
        const uint32_t *src = (const uint32_t *)&st->mbox;
        uint32_t       *dst = (uint32_t *)out_snap;
        for (uint32_t i = 0u; i < (uint32_t)(sizeof(z8_fc2z_mbox_t) / 4u); ++i) {
            dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&st->mbox.seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) return 1;
    }
    return 0;
}
