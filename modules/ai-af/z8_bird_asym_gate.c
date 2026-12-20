/* SPDX-License-Identifier: GPL-3.0-only
 * z8_bird_asym_gate.c — Freestanding Pure-Integer C11 Asymmetric Dual-NPU Bird AF FSM & Gate
 *
 * Strictly zero floating-point, zero SIMD, zero LL-SC, zero writable .data/.bss, zero malloc.
 * Compiles cleanly under both:
 *   - AArch64 bare-metal: clang --target=aarch64-none-elf -mgeneral-regs-only -Oz -ffreestanding -c
 *   - Host C11 ASan/UBSan: cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined
 */
#include "z8_bird_adaptive_fsm.h"

/* Read-only 5-tile XhdXySearch patrol table (.rodata only, 0 writable .data/.bss) */
static const int16_t k_patrol_tiles[5][5] = {
    {  96,  64, 192, 128, 512 }, /* 0: Center 2.0x        */
    {   0,   0, 230, 154, 427 }, /* 1: Quad60 TL (~1.67x) */
    { 154,   0, 230, 154, 427 }, /* 2: Quad60 TR (~1.67x) */
    {   0, 102, 230, 154, 427 }, /* 3: Quad60 BL (~1.67x) */
    { 154, 102, 230, 154, 427 }  /* 4: Quad60 BR (~1.67x) */
};

/* Canonical Nikon 744 minimum box extent per class (.rodata) */
static const int16_t k_min_extent[6] = { 8, 16, 1, 1, 8, 8 };

static inline int32_t bh_abs32(int32_t v) { return (v < 0) ? -v : v; }
static inline int32_t bh_min32(int32_t a, int32_t b) { return (a < b) ? a : b; }
static inline int32_t bh_max32(int32_t a, int32_t b) { return (a > b) ? a : b; }
static inline int32_t bh_clamp32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static void bh_zero(void *dst, uint32_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) p[i] = 0u;
}

static void bh_copy_bytes(void *dst, const void *src, uint32_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; ++i) d[i] = s[i];
}

static void bh_copy_bdet(z8_bafsm_det_t *dst, const z8_bafsm_det_t *src) {
    dst->cx     = src->cx;
    dst->cy     = src->cy;
    dst->w      = src->w;
    dst->h      = src->h;
    dst->score  = src->score;
    dst->cls    = src->cls;
    dst->source = src->source;
}

static int16_t bafsm_regime_thr(uint8_t cls, uint8_t af_on) {
    if (cls == Z8_BCLS_REYE || cls == Z8_BCLS_LEYE) return 801;
    if (cls == Z8_BCLS_HEAD) return 800;
    if (!af_on) return 800;
    if (cls == Z8_BCLS_BODYAUX) return 400;
    return 600;
}

static uint8_t bafsm_extent_ok(const z8_bafsm_det_t *d) {
    if (!d || d->w <= 0 || d->h <= 0 || d->cls >= 6u) return 0u;
    return (bh_max32((int32_t)d->w, (int32_t)d->h) >= (int32_t)k_min_extent[d->cls]) ? 1u : 0u;
}

static uint8_t bafsm_is_primary_cls(uint8_t c) {
    return (c == Z8_BCLS_BODY || c == Z8_BCLS_HEAD || c == Z8_BCLS_FULLBODY) ? 1u : 0u;
}

static uint8_t bafsm_is_body_cls(uint8_t c) {
    return (c == Z8_BCLS_BODY || c == Z8_BCLS_FULLBODY) ? 1u : 0u;
}

static uint8_t bafsm_is_eye_cls(uint8_t c) {
    return (c == Z8_BCLS_REYE || c == Z8_BCLS_LEYE) ? 1u : 0u;
}

static uint8_t bafsm_is_cue_cls(uint8_t c) {
    return (c == Z8_BCLS_BODY || c == Z8_BCLS_HEAD ||
            c == Z8_BCLS_FULLBODY || c == Z8_BCLS_BODYAUX) ? 1u : 0u;
}

static uint8_t bafsm_is_tracking(uint8_t s) {
    return (s == Z8_BAFSM_TRACK_BODY || s == Z8_BAFSM_TRACK_HEAD || s == Z8_BAFSM_TRACK_EYE) ? 1u : 0u;
}

static uint8_t bafsm_pt_in_box(int32_t px, int32_t py, const z8_bafsm_det_t *box, int32_t pad_pct) {
    int32_t dx = bh_abs32(px - (int32_t)box->cx);
    int32_t dy = bh_abs32(py - (int32_t)box->cy);
    return (dx * 200 <= (int32_t)box->w * (100 + pad_pct) &&
            dy * 200 <= (int32_t)box->h * (100 + pad_pct)) ? 1u : 0u;
}

static uint8_t bafsm_boxes_corrob(const z8_bafsm_det_t *p, const z8_bafsm_det_t *q) {
    int32_t dx = bh_abs32((int32_t)p->cx - (int32_t)q->cx);
    int32_t dy = bh_abs32((int32_t)p->cy - (int32_t)q->cy);
    int32_t lx = bh_max32(10, (70 * bh_max32((int32_t)p->w, (int32_t)q->w)) / 100);
    int32_t ly = bh_max32(10, (70 * bh_max32((int32_t)p->h, (int32_t)q->h)) / 100);
    return (dx <= lx && dy <= ly) ? 1u : 0u;
}

static uint8_t bafsm_near_support(const z8_bafsm_det_t *p, const z8_bafsm_det_t *q) {
    int32_t dx = bh_abs32((int32_t)p->cx - (int32_t)q->cx);
    int32_t dy = bh_abs32((int32_t)p->cy - (int32_t)q->cy);
    int32_t lx = bh_max32(12, (80 * bh_max32((int32_t)p->w, (int32_t)q->w)) / 100);
    int32_t ly = bh_max32(12, (80 * bh_max32((int32_t)p->h, (int32_t)q->h)) / 100);
    return (dx <= lx && dy <= ly) ? 1u : 0u;
}

static int32_t bafsm_iou_milli(const z8_bafsm_det_t *a, const z8_bafsm_det_t *b) {
    int32_t ax1 = 2 * (int32_t)a->cx - (int32_t)a->w;
    int32_t ay1 = 2 * (int32_t)a->cy - (int32_t)a->h;
    int32_t ax2 = 2 * (int32_t)a->cx + (int32_t)a->w;
    int32_t ay2 = 2 * (int32_t)a->cy + (int32_t)a->h;
    int32_t bx1 = 2 * (int32_t)b->cx - (int32_t)b->w;
    int32_t by1 = 2 * (int32_t)b->cy - (int32_t)b->h;
    int32_t bx2 = 2 * (int32_t)b->cx + (int32_t)b->w;
    int32_t by2 = 2 * (int32_t)b->cy + (int32_t)b->h;
    int32_t iw = bh_min32(ax2, bx2) - bh_max32(ax1, bx1);
    int32_t ih = bh_min32(ay2, by2) - bh_max32(ay1, by1);
    if (iw <= 0 || ih <= 0) return 0;
    int64_t inter  = (int64_t)iw * (int64_t)ih;
    int64_t area_a = (int64_t)(ax2 - ax1) * (int64_t)(ay2 - ay1);
    int64_t area_b = (int64_t)(bx2 - bx1) * (int64_t)(by2 - by1);
    int64_t uni = area_a + area_b - inter;
    return (uni <= 0) ? 0 : (int32_t)((inter * 1000) / uni);
}

static uint8_t bafsm_is_assoc(
    const z8_bafsm_det_t *ref, int32_t ref_cx, int32_t ref_cy,
    const z8_bafsm_det_t *cand, int32_t dist_scale_pct
) {
    z8_bafsm_det_t sh;
    bh_copy_bdet(&sh, ref);
    sh.cx = (int16_t)bh_clamp32(ref_cx, 0, Z8_BAFSM_W_NET - 1);
    sh.cy = (int16_t)bh_clamp32(ref_cy, 0, Z8_BAFSM_H_NET - 1);
    if (bafsm_iou_milli(&sh, cand) >= 120) return 1u;

    int32_t dx = (int32_t)cand->cx - ref_cx;
    int32_t dy = (int32_t)cand->cy - ref_cy;
    int64_t dist2 = (int64_t)dx * (int64_t)dx + (int64_t)dy * (int64_t)dy;
    int32_t ref_s = bh_max32(24, bh_max32(bh_max32(ref->w, ref->h), bh_max32(cand->w, cand->h)));
    int64_t lim = ((int64_t)ref_s * (int64_t)dist_scale_pct) / 100;
    if (dist2 > lim * lim) return 0u;

    int32_t ap = bh_max32(1, (int32_t)ref->w * (int32_t)ref->h);
    int32_t ac = bh_max32(1, (int32_t)cand->w * (int32_t)cand->h);
    return (bh_max32(ap, ac) <= bh_min32(ap, ac) * 4) ? 1u : 0u;
}

static uint8_t bafsm_det_has_struct_support(
    const z8_bafsm_det_t *d,
    uint8_t               d_is_c2,
    const z8_bafsm_det_t *ipu_raw,
    uint32_t              n_ipu_raw,
    const z8_bafsm_det_t *c2_raw,
    uint32_t              n_c2_raw
) {
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        const z8_bafsm_det_t *pool = (pass == 0u) ? ipu_raw : c2_raw;
        uint32_t np = (pass == 0u) ? n_ipu_raw : n_c2_raw;
        uint8_t q_is_c2 = (pass == 1u) ? 1u : 0u;
        for (uint32_t i = 0u; i < np; ++i) {
            const z8_bafsm_det_t *q = &pool[i];
            if (q == d) continue;
            if (!bafsm_extent_ok(q)) continue;
            if (q_is_c2 == d_is_c2 && q->cx == d->cx && q->cy == d->cy &&
                q->w == d->w && q->h == d->h && q->cls == d->cls && q->score == d->score) {
                continue;
            }
            if (!bafsm_near_support(d, q)) continue;
            /* k6 Fix 7: Auditing an IPU0 weak box (d_is_c2 == 0) MUST NEVER allow IPU0's own weak
             * 450 Body/Head boxes to self-corroborate! Require cross-core Core 2 support (>=450
             * primary / >=600 eye) OR high-confidence same-core Head (>=800) / Eye (>=801). */
            if (d_is_c2 == 0u && q_is_c2 == 0u) {
                if (d->cls != Z8_BCLS_HEAD && q->cls == Z8_BCLS_HEAD && q->score >= 800) {
                    return 1u;
                }
                if (bafsm_is_eye_cls(q->cls) && q->score >= 801) {
                    return 1u;
                }
                continue;
            }
            if ((q->cls == Z8_BCLS_BODY || q->cls == Z8_BCLS_FULLBODY) && q->score >= 450) {
                return 1u;
            }
            /* Symmetric Body <- Head support (a soft Head >= 450 supports a borderline Body) */
            if (d->cls != Z8_BCLS_HEAD && q->cls == Z8_BCLS_HEAD && q->score >= 450) {
                return 1u;
            }
            /* Eye support >= 600 rejects weak twig eye-like spikes (<600) while keeping real bird eyes */
            if (bafsm_is_eye_cls(q->cls) && q->score >= 600) {
                return 1u;
            }
            if (q_is_c2 != d_is_c2 && bafsm_is_primary_cls(q->cls) && q->score >= 450) {
                return 1u;
            }
        }
    }
    return 0u;
}

static int32_t bafsm_pick_primary_asym(
    const z8_bafsm_det_t *dets,
    uint32_t              n,
    int                   body_only,
    uint8_t               enable_asym,
    uint8_t               is_zoom_1x,
    const z8_bafsm_det_t *primary_raw,
    uint32_t              n_primary_raw
) {
    int32_t best = -1;
    int32_t best_eff = -100000;
    uint8_t best_head = 0u;
    uint8_t best_src = 0u;

    for (uint32_t i = 0u; i < n; ++i) {
        if (dets[i].w <= 0 || dets[i].h <= 0) continue;
        if (body_only ? !bafsm_is_body_cls(dets[i].cls) : !bafsm_is_primary_cls(dets[i].cls)) continue;

        uint8_t ch = (!body_only && dets[i].cls == Z8_BCLS_HEAD) ? 1u : 0u;
        uint8_t is_c2 = (dets[i].source != 0u) ? 1u : 0u;
        int32_t eff = (int32_t)dets[i].score;

        if (enable_asym) {
            if (!is_zoom_1x) {
                /* Zoomed Core 2 HD carries sharper spatial coordinates */
                if (is_c2) eff += 15;
            } else if (is_c2) {
                /* At 1x unzoomed, solo uncorroborated Core 2 should not hijack a cleaner IPU0 primary */
                uint8_t ipu_sup = 0u;
                for (uint32_t j = 0u; j < n_primary_raw; ++j) {
                    if (bafsm_is_cue_cls(primary_raw[j].cls) && primary_raw[j].score >= 500 &&
                        bafsm_boxes_corrob(&dets[i], &primary_raw[j])) {
                        ipu_sup = 1u;
                        break;
                    }
                }
                if (!ipu_sup) eff -= 100;
            }
        }

        if (best < 0 || ch > best_head ||
            (ch == best_head && (eff > best_eff || (eff == best_eff && is_c2 > best_src)))) {
            best = (int32_t)i;
            best_eff = eff;
            best_head = ch;
            best_src = is_c2;
        }
    }
    return best;
}

uint16_t z8_bafsm_oct_speed_q4(int32_t vx_q4, int32_t vy_q4) {
    int32_t ax = bh_abs32(vx_q4), ay = bh_abs32(vy_q4);
    int32_t mag = bh_max32(ax, ay) + ((bh_min32(ax, ay) * 3) >> 3);
    return (uint16_t)((mag > 65535) ? 65535 : mag);
}

uint16_t z8_bafsm_size_zoom_q8(int32_t body_w) {
    if (body_w >= 160) return 256u;
    if (body_w <= 24)  return 1024u;
    if (body_w >= 100) return (uint16_t)(256 + ((160 - body_w) * 128 + 30) / 60);
    if (body_w >= 64)  return (uint16_t)(384 + ((100 - body_w) * 128 + 18) / 36);
    if (body_w >= 40)  return (uint16_t)(512 + ((64  - body_w) * 256 + 12) / 24);
    return (uint16_t)(768 + ((40 - body_w) * 256 + 8) / 16);
}

uint16_t z8_bafsm_vel_zoom_cap_q8(int32_t speed_q4) {
    if (speed_q4 <= 48)  return 1024u;
    if (speed_q4 >= 544) return 352u;
    if (speed_q4 <= 128) return (uint16_t)(1024 - ((speed_q4 - 48)  * 320 + 40) / 80);
    if (speed_q4 <= 240) return (uint16_t)(704  - ((speed_q4 - 128) * 160 + 56) / 112);
    if (speed_q4 <= 416) return (uint16_t)(544  - ((speed_q4 - 240) * 128 + 88) / 176);
    return (uint16_t)(416 - ((speed_q4 - 416) * 64 + 64) / 128);
}

static void bafsm_compute_crop(
    int32_t cx, int32_t cy, uint16_t zoom_q8, int32_t min_fit_h, z8_bafsm_crop_t *crop
) {
    uint16_t z = (uint16_t)bh_clamp32((int32_t)zoom_q8, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)Z8_BAFSM_ZOOM_HD_CAP);
    int32_t cw = bh_clamp32((Z8_BAFSM_W_NET * 256) / (int32_t)z, 96, Z8_BAFSM_W_NET) & ~1;
    int32_t ch = (bh_clamp32((cw * 2) / 3, 64, Z8_BAFSM_H_NET) + 1) & ~1;
    if (min_fit_h > 0 && min_fit_h * 4 > ch * 3) {
        int32_t need_ch = bh_clamp32(((min_fit_h * 4) / 3 + 1) & ~1, 64, Z8_BAFSM_H_NET);
        int32_t need_cw = bh_clamp32(((need_ch * 3) / 2) & ~1, 96, Z8_BAFSM_W_NET);
        if (need_cw > cw) {
            cw = need_cw; ch = need_ch;
            z = (uint16_t)bh_clamp32((Z8_BAFSM_W_NET * 256) / cw, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)Z8_BAFSM_ZOOM_HD_CAP);
        }
    }
    int32_t x0 = bh_clamp32(cx - (cw / 2), 0, Z8_BAFSM_W_NET - cw) & ~1;
    int32_t y0 = bh_clamp32(cy - (ch / 2), 0, Z8_BAFSM_H_NET - ch) & ~1;
    if (x0 + cw > Z8_BAFSM_W_NET) x0 = Z8_BAFSM_W_NET - cw;
    if (y0 + ch > Z8_BAFSM_H_NET) y0 = Z8_BAFSM_H_NET - ch;
    crop->x0 = (int16_t)x0; crop->y0 = (int16_t)y0;
    crop->w  = (int16_t)cw; crop->h  = (int16_t)ch;
    crop->zoom_q8 = z; crop->is_patrol = 0u; crop->patrol_tile = 0u;
}

void z8_bafsm_init(z8_bafsm_state_t *st) {
    if (!st) return;
    bh_zero(st, (uint32_t)sizeof(*st));
    st->state = Z8_BAFSM_SEARCH;
    st->cur_zoom_q8 = Z8_BAFSM_ZOOM_1P5X;
    st->last_target_zoom_q8 = Z8_BAFSM_ZOOM_1P5X;
}

void z8_bafsm_default_cfg(z8_bafsm_cfg_t *cfg, uint8_t af_on, uint16_t max_zoom_q8) {
    if (!cfg) return;
    bh_zero(cfg, (uint32_t)sizeof(*cfg));
    cfg->af_on               = af_on ? 1u : 0u;
    cfg->verify_borderline_n = 2u;
    cfg->body_ttl            = 3u;
    cfg->head_ttl            = 2u;
    cfg->eye_ttl             = 1u;
    cfg->local_research_ttl  = 4u;
    cfg->enable_hysteresis   = 1u;
    cfg->enable_dyn_bnp2     = 1u;
    cfg->enable_xed_invalid  = 1u;
    cfg->crop_mode           = Z8_BAFSM_CROP_ADAPTIVE_FULL;
    cfg->reacq_hold_frames   = 2u;
    cfg->pred_lead_q4        = 16u;
    cfg->max_zoom_q8         = (uint16_t)bh_clamp32((int32_t)max_zoom_q8, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)Z8_BAFSM_ZOOM_HD_CAP);
    cfg->fixed_zoom_q8       = Z8_BAFSM_ZOOM_2X;
    cfg->zoom_deadband_q8    = 28u;
    cfg->zoom_in_max_step_q8 = 32u;
    cfg->occl_widen_zoom_q8  = 384u;
    cfg->enable_asym_dual    = 1u;
    cfg->is_zoom_1x          = 0u;
}

uint32_t z8_bafsm_xed_validate_eyes_dual(
    z8_bafsm_det_t       *dets,
    uint32_t              n_dets,
    const z8_bafsm_det_t *primary_raw,
    uint32_t              n_primary_raw,
    const z8_bafsm_det_t *aux_raw,
    uint32_t              n_aux_raw
) {
    if (!dets || n_dets == 0u) return 0u;
    if (n_dets > Z8_BAFSM_MAX_DETS) n_dets = Z8_BAFSM_MAX_DETS;
    z8_bafsm_det_t kept[Z8_BAFSM_MAX_DETS], eyes[Z8_BAFSM_MAX_DETS], valid_eyes[Z8_BAFSM_MAX_DETS];
    uint32_t n_kept = 0u, n_eyes = 0u, n_valid = 0u;

    for (uint32_t i = 0u; i < n_dets; ++i) {
        if (bafsm_is_eye_cls(dets[i].cls)) bh_copy_bdet(&eyes[n_eyes++], &dets[i]);
        else bh_copy_bdet(&kept[n_kept++], &dets[i]);
    }
    if (n_eyes == 0u) return n_dets;

    for (uint32_t i = 1u; i < n_eyes; ++i) {
        z8_bafsm_det_t key;
        bh_copy_bdet(&key, &eyes[i]);
        uint32_t j = i;
        while (j > 0u && eyes[j - 1u].score < key.score) {
            bh_copy_bdet(&eyes[j], &eyes[j - 1u]);
            --j;
        }
        bh_copy_bdet(&eyes[j], &key);
    }

    for (uint32_t i = 0u; i < n_eyes; ++i) {
        const z8_bafsm_det_t *e = &eyes[i];
        if (e->w <= 0 || e->h <= 0) continue;
        int32_t e_long = bh_max32(e->w, e->h), e_short = bh_max32(1, bh_min32(e->w, e->h));
        if (e_long * 10 > e_short * 26) continue;

        uint8_t ok = 0u, in_any_head = 0u;
        for (uint32_t k = 0u; k < n_kept; ++k) {
            if (kept[k].cls != Z8_BCLS_HEAD) continue;
            if (bafsm_pt_in_box(e->cx, e->cy, &kept[k], 18)) {
                in_any_head = 1u;
                int32_t max_e = bh_max32(6, (bh_max32(kept[k].w, kept[k].h) * 72) / 100);
                if (e_long <= max_e) { ok = 1u; break; }
            }
        }
        if (!ok && !in_any_head) {
            for (uint32_t k = 0u; k < n_kept; ++k) {
                if (!bafsm_is_body_cls(kept[k].cls) || !bafsm_pt_in_box(e->cx, e->cy, &kept[k], 8)) continue;
                uint8_t soft_h = 0u;
                for (uint32_t r = 0u; r < n_primary_raw && !soft_h; ++r) {
                    if (primary_raw[r].cls == Z8_BCLS_HEAD && primary_raw[r].score >= 420 &&
                        bafsm_pt_in_box(e->cx, e->cy, &primary_raw[r], 20)) {
                        soft_h = 1u;
                    }
                }
                for (uint32_t r = 0u; r < n_aux_raw && !soft_h; ++r) {
                    if (aux_raw[r].cls == Z8_BCLS_HEAD && aux_raw[r].score >= 420 &&
                        bafsm_pt_in_box(e->cx, e->cy, &aux_raw[r], 20)) {
                        soft_h = 1u;
                    }
                }
                int32_t b_long = bh_max32(kept[k].w, kept[k].h);
                /* k7 Fix 2: On large close-up birds (>=110 px), NEVER allow headless body-only
                 * eyes (which cause 20.7% feather false-eyes on giant birds!). Require either
                 * a confirmed HEAD (above) or a strong corroborating soft head (>=550, eye>=850). */
                if (b_long >= 110) {
                    uint8_t strong_soft_h = 0u;
                    for (uint32_t r = 0u; r < n_primary_raw && !strong_soft_h; ++r) {
                        if (primary_raw[r].cls == Z8_BCLS_HEAD && primary_raw[r].score >= 550 &&
                            bafsm_pt_in_box(e->cx, e->cy, &primary_raw[r], 18)) {
                            strong_soft_h = 1u;
                        }
                    }
                    for (uint32_t r = 0u; r < n_aux_raw && !strong_soft_h; ++r) {
                        if (aux_raw[r].cls == Z8_BCLS_HEAD && aux_raw[r].score >= 550 &&
                            bafsm_pt_in_box(e->cx, e->cy, &aux_raw[r], 18)) {
                            strong_soft_h = 1u;
                        }
                    }
                    if (strong_soft_h && e->score >= 850) {
                        ok = 1u;
                        break;
                    }
                } else if ((soft_h && e->score >= 835) || (e->score >= 905 && b_long >= 28 && e_long * 100 <= b_long * 45)) {
                    ok = 1u;
                    break;
                }
            }
        }
        if (!ok) continue;

        uint8_t dup = 0u;
        for (uint32_t v = 0u; v < n_valid; ++v) {
            int32_t dx = (int32_t)e->cx - (int32_t)valid_eyes[v].cx;
            int32_t dy = (int32_t)e->cy - (int32_t)valid_eyes[v].cy;
            int32_t ref = bh_max32(10, bh_max32(bh_max32(e->w, e->h), bh_max32(valid_eyes[v].w, valid_eyes[v].h)));
            if ((dx * dx + dy * dy) * 16 < ref * ref) { dup = 1u; break; }
        }
        if (!dup && n_valid < Z8_BAFSM_MAX_DETS) bh_copy_bdet(&valid_eyes[n_valid++], e);
    }

    uint32_t out_n = 0u;
    for (uint32_t k = 0u; k < n_kept  && out_n < Z8_BAFSM_MAX_DETS; ++k) bh_copy_bdet(&dets[out_n++], &kept[k]);
    for (uint32_t v = 0u; v < n_valid && out_n < Z8_BAFSM_MAX_DETS; ++v) bh_copy_bdet(&dets[out_n++], &valid_eyes[v]);
    return out_n;
}

uint32_t z8_bafsm_xed_validate_eyes(
    z8_bafsm_det_t       *dets,
    uint32_t              n_dets,
    const z8_bafsm_det_t *primary_raw,
    uint32_t              n_primary_raw
) {
    return z8_bafsm_xed_validate_eyes_dual(dets, n_dets, primary_raw, n_primary_raw, NULL, 0u);
}

void z8_bafsm_asym_arbitrate(
    const z8_bafsm_det_t *ipu_raw,
    uint32_t              n_ipu_raw,
    const z8_bafsm_det_t *c2_raw,
    uint32_t              n_c2_raw,
    int32_t               crop_x0,
    int32_t               crop_y0,
    int32_t               crop_w,
    int32_t               crop_h,
    uint8_t               af_on,
    uint8_t               enable_eye_veto_v2,
    uint8_t               eff_bnp2_veto,
    z8_bafsm_asym_pool_t *pool_out
) {
    if (!pool_out) return;
    bh_zero(pool_out, (uint32_t)sizeof(*pool_out));

    if (n_ipu_raw > 16u) n_ipu_raw = 16u;
    if (n_c2_raw  > 16u) n_c2_raw  = 16u;
    if (crop_w <= 0) crop_w = 192;
    if (crop_h <= 0) crop_h = 128;
    uint8_t is_zoom_1x = (crop_w >= 364) ? 1u : 0u;

    /* 1. Compute Core 2 raw peaks BEFORE threshold filtering */
    int16_t max_c2_bh_raw = 0, max_c2_eye_raw = 0;
    for (uint32_t i = 0u; i < n_c2_raw; ++i) {
        int16_t sc = c2_raw[i].score;
        uint8_t cl = c2_raw[i].cls;
        if (bafsm_is_primary_cls(cl) && sc > max_c2_bh_raw)  max_c2_bh_raw  = sc;
        if (bafsm_is_eye_cls(cl)     && sc > max_c2_eye_raw) max_c2_eye_raw = sc;
    }
    int16_t max_c2_any_raw = (max_c2_bh_raw > max_c2_eye_raw) ? max_c2_bh_raw : max_c2_eye_raw;

    /* 2. Build threshold-filtered IPU0 & Core 2 pools (canonical Nikon strict '>' regime) */
    z8_bafsm_det_t ipu_prim[16], ipu_eyes[16], c2_prim[16], c2_eyes[16];
    uint32_t nip = 0u, nie = 0u, ncp = 0u, nce = 0u;
    int16_t ipu_max_prim = 0;

    for (uint32_t i = 0u; i < n_ipu_raw; ++i) {
        if (!bafsm_extent_ok(&ipu_raw[i])) continue;
        int16_t thr = bafsm_regime_thr(ipu_raw[i].cls, af_on);
        if (ipu_raw[i].score > thr) {
            z8_bafsm_det_t d;
            bh_copy_bdet(&d, &ipu_raw[i]);
            d.source = 0u;
            if (bafsm_is_primary_cls(d.cls)) {
                bh_copy_bdet(&ipu_prim[nip++], &d);
                if (d.score > ipu_max_prim) ipu_max_prim = d.score;
            } else if (bafsm_is_eye_cls(d.cls)) {
                bh_copy_bdet(&ipu_eyes[nie++], &d);
            }
        }
    }

    for (uint32_t i = 0u; i < n_c2_raw; ++i) {
        if (!bafsm_extent_ok(&c2_raw[i])) continue;
        int16_t thr = bafsm_regime_thr(c2_raw[i].cls, af_on);
        if (c2_raw[i].score > thr) {
            z8_bafsm_det_t d;
            bh_copy_bdet(&d, &c2_raw[i]);
            d.source = is_zoom_1x ? 1u : 2u;
            if (bafsm_is_primary_cls(d.cls)) {
                bh_copy_bdet(&c2_prim[ncp++], &d);
            } else if (bafsm_is_eye_cls(d.cls)) {
                bh_copy_bdet(&c2_eyes[nce++], &d);
            }
        }
    }

    /* 3. Dual-Regime Asymmetric Primary Acceptance */
    uint32_t n_acq = 0u;
    uint32_t n_prim_accepted = 0u;

    if (!af_on) {
        /* IDLE (Silent Pre-Warm):
         * NEVER emit an unconfirmed IPU0 or unconfirmed weak Core 2 box (0 flicker!).
         * Accept ONLY upon Core 2 confirmation:
         *   (a) Both IPU0 Idle-ok (>800) and Core 2 Idle-ok (>800) spatially corroborate, OR
         *   (b) Core 2 HEAD (>800) corroborated by IPU0 weak cue (>=500), OR
         *   (c) Core 2 ultra-high confidence solo (>=920).
         */
        for (uint32_t i = 0u; i < nip && n_acq < Z8_BAFSM_MAX_DETS; ++i) {
            uint8_t corrob = 0u;
            for (uint32_t j = 0u; j < ncp; ++j) {
                if (bafsm_boxes_corrob(&ipu_prim[i], &c2_prim[j])) { corrob = 1u; break; }
            }
            if (corrob) {
                bh_copy_bdet(&pool_out->acq_pool[n_acq++], &ipu_prim[i]);
                n_prim_accepted++;
            }
        }
        if (!eff_bnp2_veto) {
            for (uint32_t j = 0u; j < ncp && n_acq < Z8_BAFSM_MAX_DETS; ++j) {
                uint8_t corrob_ok = 0u, corrob_weak = 0u;
                for (uint32_t i = 0u; i < nip; ++i) {
                    if (bafsm_boxes_corrob(&c2_prim[j], &ipu_prim[i])) { corrob_ok = 1u; break; }
                }
                if (!corrob_ok && c2_prim[j].cls == Z8_BCLS_HEAD) {
                    for (uint32_t i = 0u; i < n_ipu_raw; ++i) {
                        if (bafsm_is_cue_cls(ipu_raw[i].cls) && ipu_raw[i].score >= 500 &&
                            bafsm_boxes_corrob(&c2_prim[j], &ipu_raw[i])) {
                            corrob_weak = 1u;
                            break;
                        }
                    }
                }
                if (corrob_ok || (c2_prim[j].cls == Z8_BCLS_HEAD && corrob_weak) || c2_prim[j].score >= 920) {
                    bh_copy_bdet(&pool_out->acq_pool[n_acq++], &c2_prim[j]);
                    n_prim_accepted++;
                }
            }
        }

        /* Silent Pre-Warm Cue Extraction (when Idle has NO confirmed primary yet):
         * IPU0 weak cues (>=430 Body/Head) and Whole5 (cls=5, >400) silently steer next_crop
         * HD zoom pre-warming without flickering any viewfinder box.
         */
        if (n_prim_accepted == 0u) {
            int32_t best_cue = -1;
            int32_t best_cue_rank = -1;
            for (uint32_t i = 0u; i < n_ipu_raw; ++i) {
                if (!bafsm_extent_ok(&ipu_raw[i])) continue;
                uint8_t cl = ipu_raw[i].cls;
                int16_t sc = ipu_raw[i].score;
                int32_t rank = -1;
                if (cl == Z8_BCLS_HEAD && sc >= 540) rank = 2000 + (int32_t)sc;
                else if ((cl == Z8_BCLS_BODY || cl == Z8_BCLS_FULLBODY) && sc >= 430) rank = 1000 + (int32_t)sc;
                else if (cl == Z8_BCLS_BODYAUX && sc > 400) rank = (int32_t)sc;
                if (rank > best_cue_rank) {
                    best_cue_rank = rank;
                    best_cue = (int32_t)i;
                }
            }
            if (best_cue >= 0) {
                pool_out->has_idle_prewarm_cue = 1u;
                pool_out->idle_prewarm_cls     = ipu_raw[best_cue].cls;
                pool_out->idle_prewarm_cx      = ipu_raw[best_cue].cx;
                pool_out->idle_prewarm_cy      = ipu_raw[best_cue].cy;
                pool_out->idle_prewarm_w       = ipu_raw[best_cue].w;
                pool_out->idle_prewarm_h       = ipu_raw[best_cue].h;
            }
        }
    } else {
        /* AF-ON (k6 Fix 6a/6b/6c — Core-2 Vetted Fast-Lock + 1-Frame HD Verify):
         *   - When covered by Core 2 (including 1x full-frame!):
         *       * If Core 2 spatially corroborates (>=450 primary), accept immediately!
         *       * If !is_zoom_1x (Core 2 was HD-zoomed on this ROI and saw <450): VETO!
         *       * If is_zoom_1x (Core 2 was only at 1x): only extreme-confidence IPU0
         *         (Head >= 880 or Body >= 860) fast-locks; uncorroborated 601..859 steers
         *         next_crop HD zoom for 1-frame Core 2 verification without FP spam!
         *   - When !is_zoom_1x && !covered (outside current zoomed crop):
         *       * High-confidence IPU0 (Head >= 850 or Body >= 840) fast-locks immediately;
         *       * Mid-score 601..839 steers next_crop over for 1-frame HD verify!
         *   - Core 2 primaries (c2_prim > 600):
         *       * At !is_zoom_1x (HD zoomed): preserve HD rescue (strong_acq >=650 / HEAD / ipu_near).
         *       * At is_zoom_1x (1x full-frame): require IPU0 weak cue (>=430) OR HEAD (>800) OR >=820
         *         to prevent 1x OR-gate FP inflation.
         */
        for (uint32_t i = 0u; i < nip && n_acq < Z8_BAFSM_MAX_DETS; ++i) {
            uint8_t covered = is_zoom_1x;
            if (!is_zoom_1x) {
                int32_t px = (int32_t)ipu_prim[i].cx;
                int32_t py = (int32_t)ipu_prim[i].cy;
                covered = (px >= crop_x0 - 12 && px <= crop_x0 + crop_w + 12 &&
                           py >= crop_y0 - 12 && py <= crop_y0 + crop_h + 12) ? 1u : 0u;
            }
            if (covered) {
                uint8_t c2_corrob = 0u;
                for (uint32_t j = 0u; j < n_c2_raw; ++j) {
                    if (bafsm_is_primary_cls(c2_raw[j].cls) && c2_raw[j].score >= 450 &&
                        bafsm_boxes_corrob(&ipu_prim[i], &c2_raw[j])) {
                        c2_corrob = 1u;
                        break;
                    }
                }
                if (c2_corrob) {
                    bh_copy_bdet(&pool_out->acq_pool[n_acq++], &ipu_prim[i]);
                    n_prim_accepted++;
                } else if (is_zoom_1x &&
                           ((ipu_prim[i].cls == Z8_BCLS_HEAD && ipu_prim[i].score >= 880) ||
                            (ipu_prim[i].cls != Z8_BCLS_HEAD && ipu_prim[i].score >= 860))) {
                    bh_copy_bdet(&pool_out->acq_pool[n_acq++], &ipu_prim[i]);
                    n_prim_accepted++;
                }
                continue;
            }
            /* !is_zoom_1x && !covered: high-confidence fast-locks; mid-score guides next_crop! */
            if ((ipu_prim[i].cls == Z8_BCLS_HEAD && ipu_prim[i].score >= 850) ||
                (ipu_prim[i].cls != Z8_BCLS_HEAD && ipu_prim[i].score >= 840)) {
                bh_copy_bdet(&pool_out->acq_pool[n_acq++], &ipu_prim[i]);
                n_prim_accepted++;
            }
        }
        if (!eff_bnp2_veto) {
            for (uint32_t j = 0u; j < ncp && n_acq < Z8_BAFSM_MAX_DETS; ++j) {
                uint8_t ipu_near = 0u;
                for (uint32_t i = 0u; i < n_ipu_raw; ++i) {
                    if (bafsm_is_cue_cls(ipu_raw[i].cls) && ipu_raw[i].score >= 430 &&
                        bafsm_boxes_corrob(&c2_prim[j], &ipu_raw[i])) {
                        ipu_near = 1u;
                        break;
                    }
                }
                if (is_zoom_1x) {
                    if (!ipu_near && c2_prim[j].cls != Z8_BCLS_HEAD && c2_prim[j].score < 820) {
                        continue;
                    }
                } else {
                    /* k7 Fix 4: Blind zoomed Core 2 patrol (!ipu_near && !HEAD) — a >=52 px box
                     * that IPU0 completely missed at 1x is almost always a zoomed twig/branch
                     * hallucination (S4_Twigs med 105 px @ 731..819); require >=820 for >=52 px
                     * and >=750 for tiny (<52 px) blind-patrol birds (IPU0>=430 corroborated
                     * or HEAD>800 still passes at >600!). */
                    int32_t c2_span = bh_max32((int32_t)c2_prim[j].w, (int32_t)c2_prim[j].h);
                    int16_t min_solo = (c2_span >= 52) ? 820 : 750;
                    if (!ipu_near && c2_prim[j].cls != Z8_BCLS_HEAD && c2_prim[j].score < min_solo) {
                        continue;
                    }
                }
                bh_copy_bdet(&pool_out->acq_pool[n_acq++], &c2_prim[j]);
                n_prim_accepted++;
            }
        }

        /* Tier 2 Fallback (ONLY when Tier 1 is empty):
         * Structurally supported IPU0 soft AF-ON Head (score > 600, requiring cross-core Core 2 >= 450
         * when covered by Core 2, or Fix-7 non-self structural support when uncovered). */
        if (n_prim_accepted == 0u) {
            for (uint32_t i = 0u; i < n_ipu_raw && n_acq < Z8_BAFSM_MAX_DETS; ++i) {
                if (ipu_raw[i].cls == Z8_BCLS_HEAD && ipu_raw[i].score > 600 &&
                    bafsm_extent_ok(&ipu_raw[i]) &&
                    bafsm_det_has_struct_support(&ipu_raw[i], 0u, ipu_raw, n_ipu_raw, c2_raw, n_c2_raw)) {
                    uint8_t covered = is_zoom_1x;
                    if (!is_zoom_1x) {
                        int32_t px = (int32_t)ipu_raw[i].cx;
                        int32_t py = (int32_t)ipu_raw[i].cy;
                        covered = (px >= crop_x0 - 12 && px <= crop_x0 + crop_w + 12 &&
                                   py >= crop_y0 - 12 && py <= crop_y0 + crop_h + 12) ? 1u : 0u;
                    }
                    if (covered) {
                        uint8_t c2_corrob = 0u;
                        for (uint32_t j = 0u; j < n_c2_raw; ++j) {
                            if (bafsm_is_primary_cls(c2_raw[j].cls) && c2_raw[j].score >= 450 &&
                                bafsm_boxes_corrob(&ipu_raw[i], &c2_raw[j])) {
                                c2_corrob = 1u;
                                break;
                            }
                        }
                        if (!c2_corrob) continue;
                    }
                    z8_bafsm_det_t d;
                    bh_copy_bdet(&d, &ipu_raw[i]);
                    d.source = 0u;
                    bh_copy_bdet(&pool_out->acq_pool[n_acq++], &d);
                    n_prim_accepted++;
                }
            }
        }

        /* AF-ON 1-Frame HD Verification Cue: when an uncorroborated 1x or out-of-crop IPU0
         * candidate was held back from blind Frame-1 lock, steer next_crop right onto it so
         * Core 2 HD-verifies it on the next frame! */
        if (n_prim_accepted == 0u) {
            int32_t best_cue = -1;
            int32_t best_cue_rank = -1;
            for (uint32_t i = 0u; i < n_ipu_raw; ++i) {
                if (!bafsm_extent_ok(&ipu_raw[i])) continue;
                uint8_t cl = ipu_raw[i].cls;
                int16_t sc = ipu_raw[i].score;
                int32_t rank = -1;
                if (cl == Z8_BCLS_HEAD && sc >= 540) rank = 2000 + (int32_t)sc;
                else if ((cl == Z8_BCLS_BODY || cl == Z8_BCLS_FULLBODY) && sc >= 430) rank = 1000 + (int32_t)sc;
                else if (cl == Z8_BCLS_BODYAUX && sc > 400) rank = (int32_t)sc;
                if (rank > best_cue_rank) {
                    best_cue_rank = rank;
                    best_cue = (int32_t)i;
                }
            }
            if (best_cue >= 0) {
                pool_out->has_idle_prewarm_cue = 1u;
                pool_out->idle_prewarm_cls     = ipu_raw[best_cue].cls;
                pool_out->idle_prewarm_cx      = ipu_raw[best_cue].cx;
                pool_out->idle_prewarm_cy      = ipu_raw[best_cue].cy;
                pool_out->idle_prewarm_w       = ipu_raw[best_cue].w;
                pool_out->idle_prewarm_h       = ipu_raw[best_cue].h;
            }
        }
    }

    /* 4. Fixed Track B Eye-Veto v2 (only runs if there is at least one accepted primary)
     *    CRITICAL FIX vs j8_nfp_hil line 1577:
     *    Removed `(c2_has_head && max_c2_eye_raw < 340u)` which falsely vetoed real eyes
     *    inside Core-2-confirmed bird heads!
     */
    if (n_prim_accepted > 0u) {
        for (uint32_t i = 0u; i < nie && n_acq < Z8_BAFSM_MAX_DETS; ++i) {
            uint8_t veto = 0u;
            if (enable_eye_veto_v2) {
                /* Rule V2-A: Orphan eye or AF-ON weak body (<800) when Core 2 sees no bird (<550) */
                if ((nip == 0u || (af_on && ipu_max_prim < 800)) && max_c2_any_raw < 550) {
                    veto = 1u;
                } else {
                    /* Rule V2-B (FIXED): Only veto IPU0 eye in ROI when Core 2 sees NO bird at all! */
                    int32_t ex = (int32_t)ipu_eyes[i].cx;
                    int32_t ey = (int32_t)ipu_eyes[i].cy;
                    uint8_t in_roi = is_zoom_1x ||
                        (ex >= crop_x0 - 8 && ex <= crop_x0 + crop_w + 8 &&
                         ey >= crop_y0 - 8 && ey <= crop_y0 + crop_h + 8);
                    if (in_roi && max_c2_bh_raw < 620 && max_c2_eye_raw < 460) {
                        veto = 1u;
                    }
                }
            }
            if (veto) {
                pool_out->ipu_eye_vetoed_v2 = 1u;
                pool_out->eye_veto_v2_cnt++;
            } else {
                bh_copy_bdet(&pool_out->acq_pool[n_acq++], &ipu_eyes[i]);
            }
        }

        if (!eff_bnp2_veto) {
            for (uint32_t j = 0u; j < nce; ++j) {
                if (is_zoom_1x) {
                    uint8_t merged = 0u;
                    for (uint32_t k = 0u; k < n_acq; ++k) {
                        if (!bafsm_is_eye_cls(pool_out->acq_pool[k].cls)) continue;
                        if (bafsm_iou_milli(&pool_out->acq_pool[k], &c2_eyes[j]) > 350) {
                            if (c2_eyes[j].score > pool_out->acq_pool[k].score) {
                                bh_copy_bdet(&pool_out->acq_pool[k], &c2_eyes[j]);
                            }
                            pool_out->cc_eye_nms_cnt++;
                            merged = 1u;
                            break;
                        }
                    }
                    if (merged) continue;
                }
                if (n_acq < Z8_BAFSM_MAX_DETS) {
                    bh_copy_bdet(&pool_out->acq_pool[n_acq++], &c2_eyes[j]);
                }
            }
        }
    }

    pool_out->n_acq = n_acq;
}

static uint8_t bafsm_mammal_guard(const z8_bafsm_det_t *box, uint8_t has_head, const z8_bafsm_bnp2_t *bnp) {
    if (!box) return 0u;
    if (bh_max32(box->w, box->h) <= 74 || has_head || !bnp || !bnp->valid || bnp->frame_luma < 58u) return 1u;
    if (bnp->bird_logit_q8 >= (int16_t)(-64)) return 1u;
    return 0u;
}

static void bafsm_enter_lock(
    z8_bafsm_state_t *st, const z8_bafsm_cfg_t *cfg,
    const z8_bafsm_det_t *body, uint8_t has_head, const z8_bafsm_bnp2_t *bnp
) {
    bh_copy_bdet(&st->body_box, body);
    st->has_body = 1u; st->body_miss = 0u; st->local_research_cnt = 0u;
    st->has_cand = 0u; st->cand_confirm_cnt = 0u; st->stable_frames = 1u;
    st->vel_x_q4 = 0;  st->vel_y_q4 = 0;
    st->pred_cx = body->cx;   st->pred_cy = body->cy;
    st->anchor_cx = body->cx; st->anchor_cy = body->cy;
    st->has_anchor = 1u;
    /* k7 Fix 3 & Fix 5: Size-aware initial lock zoom:
     *   - Large close-up bird (>=120 px): start at 1.0x full-frame so Core 2 sees the whole bird!
     *   - Ultra-tiny bird (<=28 px): start at 2.25x (576, floor 2.0x) so Core 2 resolves 12-28 px sky birds!
     *   - Normal bird: 1.5x (384). */
    int32_t bspan = bh_max32((int32_t)body->w, (int32_t)body->h);
    if (bspan >= 120) {
        st->cur_zoom_q8 = Z8_BAFSM_ZOOM_1X;
    } else if (bspan > 0 && bspan <= 28) {
        int32_t tz = bh_min32((int32_t)cfg->max_zoom_q8, 576);
        st->cur_zoom_q8 = (uint16_t)bh_max32((int32_t)Z8_BAFSM_ZOOM_1X, tz);
    } else {
        st->cur_zoom_q8 = (uint16_t)bh_min32((int32_t)cfg->max_zoom_q8, (int32_t)Z8_BAFSM_ZOOM_1P5X);
    }
    st->reacq_cooldown = 0u;
    st->allow_hys_latched = bafsm_mammal_guard(body, has_head, bnp);
    st->idle_prewarm_active = 0u;
}

static void bafsm_fill_patrol(
    z8_bafsm_state_t *st, const z8_bafsm_cfg_t *cfg, uint8_t is_new_seq, z8_bafsm_crop_t *crop
) {
    uint8_t idx = st->patrol_idx % 5u;
    if (cfg->crop_mode == Z8_BAFSM_CROP_FIXED_ZOOM) {
        if (cfg->fixed_zoom_q8 <= Z8_BAFSM_ZOOM_1X) {
            crop->x0 = 0; crop->y0 = 0; crop->w = Z8_BAFSM_W_NET; crop->h = Z8_BAFSM_H_NET;
            crop->zoom_q8 = Z8_BAFSM_ZOOM_1X; crop->target_zoom_q8 = Z8_BAFSM_ZOOM_1X;
            crop->patrol_tile = 0u; crop->is_patrol = 1u;
            return;
        }
        int32_t px = (idx == 0u) ? 192 : (k_patrol_tiles[idx][0] + k_patrol_tiles[idx][2] / 2);
        int32_t py = (idx == 0u) ? 128 : (k_patrol_tiles[idx][1] + k_patrol_tiles[idx][3] / 2);
        bafsm_compute_crop(px, py, cfg->fixed_zoom_q8, 0, crop);
        crop->target_zoom_q8 = cfg->fixed_zoom_q8;
    } else {
        uint16_t pz = (uint16_t)k_patrol_tiles[idx][4];
        if (pz > cfg->max_zoom_q8) {
            int32_t px = k_patrol_tiles[idx][0] + k_patrol_tiles[idx][2] / 2;
            int32_t py = k_patrol_tiles[idx][1] + k_patrol_tiles[idx][3] / 2;
            bafsm_compute_crop(px, py, cfg->max_zoom_q8, 0, crop);
            crop->target_zoom_q8 = cfg->max_zoom_q8;
        } else {
            crop->x0 = k_patrol_tiles[idx][0]; crop->y0 = k_patrol_tiles[idx][1];
            crop->w  = k_patrol_tiles[idx][2]; crop->h  = k_patrol_tiles[idx][3];
            crop->zoom_q8 = pz; crop->target_zoom_q8 = pz;
        }
    }
    crop->patrol_tile = idx;
    crop->is_patrol = 1u;
    if (is_new_seq) st->patrol_idx = (uint8_t)((idx + 1u) % 5u);
}

static void bafsm_update_active_zoom_crop(
    z8_bafsm_state_t *st, const z8_bafsm_cfg_t *cfg,
    uint8_t is_new_seq, uint8_t reversal,
    uint16_t ema_spd, uint16_t eff_spd, z8_bafsm_out_t *out
) {
    uint16_t des_z;
    if (cfg->crop_mode == Z8_BAFSM_CROP_FIXED_ZOOM) {
        des_z = (uint16_t)bh_clamp32((int32_t)cfg->fixed_zoom_q8, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)cfg->max_zoom_q8);
        st->cur_zoom_q8 = des_z;
    } else {
        des_z = z8_bafsm_size_zoom_q8((int32_t)st->body_box.w);
        if (cfg->crop_mode == Z8_BAFSM_CROP_ADAPTIVE_FULL) {
            uint16_t vc = z8_bafsm_vel_zoom_cap_q8((int32_t)eff_spd);
            /* k7 Fix 5: Ultra-tiny fast sky birds (<=28 px) keep >=2.0x velocity floor so Core 2
             * never widens to 1.37x and loses sight of 12-28 px targets during fast BIF passes! */
            int32_t bspan = st->has_body ? bh_max32((int32_t)st->body_box.w, (int32_t)st->body_box.h) : 0;
            if (bspan > 0 && bspan <= 28 && vc < Z8_BAFSM_ZOOM_2X) {
                vc = Z8_BAFSM_ZOOM_2X;
            }
            if (vc < des_z) des_z = vc;
            if (st->reacq_cooldown > 0u) {
                uint16_t occl_cap = (bspan > 0 && bspan <= 28 && cfg->occl_widen_zoom_q8 < Z8_BAFSM_ZOOM_2X)
                    ? Z8_BAFSM_ZOOM_2X : cfg->occl_widen_zoom_q8;
                if (des_z > occl_cap) des_z = occl_cap;
                out->flags |= Z8_BAFSM_FLAG_POST_OCCL_RAMP;
            }
        }
        des_z = (uint16_t)bh_clamp32((int32_t)des_z, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)cfg->max_zoom_q8);
        if (reversal && cfg->crop_mode == Z8_BAFSM_CROP_ADAPTIVE_FULL) {
            uint16_t rcap = (des_z < cfg->occl_widen_zoom_q8) ? des_z : cfg->occl_widen_zoom_q8;
            if (st->cur_zoom_q8 > rcap) st->cur_zoom_q8 = rcap;
        } else if (des_z < st->cur_zoom_q8) {
            int32_t diff = (int32_t)st->cur_zoom_q8 - (int32_t)des_z;
            if (eff_spd >= 144u || diff <= 64) st->cur_zoom_q8 = des_z;
            else st->cur_zoom_q8 = (uint16_t)bh_max32((int32_t)des_z, (int32_t)st->cur_zoom_q8 - bh_max32(64, (diff + 1) / 2));
        } else if (des_z > st->cur_zoom_q8) {
            int32_t diff = (int32_t)des_z - (int32_t)st->cur_zoom_q8;
            if (diff > (int32_t)cfg->zoom_deadband_q8 &&
                (cfg->crop_mode == Z8_BAFSM_CROP_ADAPTIVE_SIZE_ONLY ||
                 (st->reacq_cooldown == 0u && st->stable_frames >= 2u))) {
                int32_t step = bh_clamp32(diff / 5, 1, (int32_t)cfg->zoom_in_max_step_q8);
                st->cur_zoom_q8 = (uint16_t)bh_min32((int32_t)des_z, (int32_t)st->cur_zoom_q8 + step);
            }
        }
        if (is_new_seq && st->reacq_cooldown > 0u) st->reacq_cooldown--;
    }
    st->last_target_zoom_q8 = des_z;

    int32_t bcx = st->has_head ? (((int32_t)st->body_box.cx + (int32_t)st->head_box.cx) / 2) : (int32_t)st->body_box.cx;
    int32_t bcy = st->has_head ? (((int32_t)st->body_box.cy + (int32_t)st->head_box.cy) / 2) : (int32_t)st->body_box.cy;
    int32_t ecw = bh_clamp32((Z8_BAFSM_W_NET * 256) / (int32_t)st->cur_zoom_q8, 96, Z8_BAFSM_W_NET);
    int32_t ech = bh_clamp32((ecw * 2) / 3, 64, Z8_BAFSM_H_NET);
    int32_t lx = 0, ly = 0;
    if (cfg->crop_mode == Z8_BAFSM_CROP_ADAPTIVE_FULL && eff_spd >= 24u) {
        lx = bh_clamp32(((int32_t)st->vel_x_q4 * (int32_t)cfg->pred_lead_q4) / 256, -(ecw / 4), ecw / 4);
        ly = bh_clamp32(((int32_t)st->vel_y_q4 * (int32_t)cfg->pred_lead_q4) / 256, -(ech / 4), ech / 4);
    }
    int32_t wcx = bh_clamp32(bcx + lx, 0, Z8_BAFSM_W_NET - 1);
    int32_t wcy = bh_clamp32(bcy + ly, 0, Z8_BAFSM_H_NET - 1);
    int32_t db_px = bh_clamp32(ecw / 16, 6, 16);
    if (!st->has_anchor || ema_spd >= 48u || eff_spd >= 80u ||
        bh_abs32(wcx - (int32_t)st->anchor_cx) > db_px ||
        bh_abs32(wcy - (int32_t)st->anchor_cy) > db_px) {
        st->anchor_cx = (int16_t)wcx; st->anchor_cy = (int16_t)wcy; st->has_anchor = 1u;
    }
    int32_t fit_h = (cfg->crop_mode == Z8_BAFSM_CROP_FIXED_ZOOM) ? 0 : (int32_t)st->body_box.h;
    bafsm_compute_crop(st->anchor_cx, st->anchor_cy, st->cur_zoom_q8, fit_h, &out->next_crop);
    out->next_crop.target_zoom_q8 = des_z;
}

void z8_bafsm_step(
    z8_bafsm_state_t      *st,
    const z8_bafsm_cfg_t  *cfg,
    uint32_t               infer_seq,
    const z8_bafsm_det_t  *acq_dets_in,
    uint32_t               n_acq_in,
    const z8_bafsm_det_t  *primary_raw,
    uint32_t               n_primary_raw,
    const z8_bafsm_det_t  *aux_pool_raw,
    uint32_t               n_aux_pool_raw,
    const z8_bafsm_bnp2_t *bnp,
    z8_bafsm_out_t        *out
) {
    if (!out) return;
    bh_zero(out, (uint32_t)sizeof(*out));
    if (!st || !cfg) return;

    if (cfg->enable_asym_dual) out->flags |= Z8_BAFSM_FLAG_ASYM_DUAL_ACTIVE;

    uint8_t is_new_seq = (!st->has_last_seq || infer_seq != st->last_infer_seq) ? 1u : 0u;
    st->last_infer_seq = infer_seq;
    st->has_last_seq = 1u;

    z8_bafsm_det_t acq_dets[Z8_BAFSM_MAX_DETS];
    uint32_t n_acq = (n_acq_in > Z8_BAFSM_MAX_DETS) ? Z8_BAFSM_MAX_DETS : n_acq_in;
    for (uint32_t i = 0u; i < n_acq; ++i) bh_copy_bdet(&acq_dets[i], &acq_dets_in[i]);

    if (cfg->enable_dyn_bnp2 && n_acq > 0u && bnp && bnp->valid && bnp->frame_luma >= 58u) {
        int32_t pki = bafsm_pick_primary_asym(
            acq_dets, n_acq, 0, cfg->enable_asym_dual, cfg->is_zoom_1x, primary_raw, n_primary_raw
        );
        int32_t p_best = -1; uint8_t p_head = 0u;
        for (uint32_t i = 0u; i < n_primary_raw; ++i) {
            if (bafsm_is_primary_cls(primary_raw[i].cls) && primary_raw[i].w > 0 && primary_raw[i].h > 0 &&
                primary_raw[i].score > bafsm_regime_thr(primary_raw[i].cls, cfg->af_on)) {
                if (primary_raw[i].cls == Z8_BCLS_HEAD) p_head = 1u;
                if (p_best < 0 || primary_raw[i].score > primary_raw[p_best].score) p_best = (int32_t)i;
            }
        }
        if (pki >= 0 && !(p_best >= 0 && (p_head || primary_raw[p_best].score >= 920))) {
            int32_t lside = bh_max32(acq_dets[pki].w, acq_dets[pki].h);
            int16_t req_q8 = (lside <= 50) ? (int16_t)(-461) : ((p_best < 0) ? (int16_t)(-64) : (int16_t)(-154));
            if (bnp->bird_logit_q8 < req_q8) {
                n_acq = 0u;
                out->flags |= Z8_BAFSM_FLAG_MAMMAL_VETOED;
            }
        }
    }

    if (cfg->enable_xed_invalid && n_acq > 0u) {
        n_acq = z8_bafsm_xed_validate_eyes_dual(
            acq_dets, n_acq, primary_raw, n_primary_raw, aux_pool_raw, n_aux_pool_raw
        );
    }

    int32_t acq_pk_i = (n_acq > 0u)
        ? bafsm_pick_primary_asym(acq_dets, n_acq, 0, cfg->enable_asym_dual, cfg->is_zoom_1x, primary_raw, n_primary_raw)
        : -1;
    int32_t acq_body_i = (n_acq > 0u)
        ? bafsm_pick_primary_asym(acq_dets, n_acq, 1, cfg->enable_asym_dual, cfg->is_zoom_1x, primary_raw, n_primary_raw)
        : -1;
    uint8_t acq_has_head = 0u;
    for (uint32_t i = 0u; i < n_acq; ++i) {
        if (acq_dets[i].cls == Z8_BCLS_HEAD) { acq_has_head = 1u; break; }
    }

    int32_t p_direct_i = -1;
    for (uint32_t i = 0u; i < n_primary_raw; ++i) {
        if (bafsm_is_primary_cls(primary_raw[i].cls) && primary_raw[i].w > 0 && primary_raw[i].h > 0 &&
            primary_raw[i].score > bafsm_regime_thr(primary_raw[i].cls, cfg->af_on)) {
            if (p_direct_i < 0 || primary_raw[i].score > primary_raw[p_direct_i].score) p_direct_i = (int32_t)i;
        }
    }

    /* Fixed Asymmetric strong_acq:
     *   - Idle: requires Core 2 confirmation (0 unconfirmed flicker!).
     *   - AF-ON: accepts Core 2 HD primary (source != 0: HEAD > 800, Body >= 650, or
     *            IPU0-corroborated >= 430) AND strong IPU0 (HEAD > 800, Body >= 701,
     *            or structurally supported Body/soft-Head > 600) for frame-1 fast-lock!
     */
    uint8_t strong_acq = 0u;
    uint8_t c2_fast_lock = 0u;
    if (acq_pk_i >= 0) {
        const z8_bafsm_det_t *pk = &acq_dets[acq_pk_i];
        int16_t sc = pk->score;
        if (!cfg->enable_asym_dual) {
            /* Legacy j7/j8 strong_acq (for direct A/B ablation) */
            if ((p_direct_i >= 0 && (acq_has_head || primary_raw[p_direct_i].score >= (cfg->af_on ? 830 : 890))) ||
                (acq_has_head && sc >= (cfg->af_on ? 780 : 860))) {
                strong_acq = 1u;
            }
        } else if (!cfg->af_on) {
            /* Idle: require Core 2 confirmation before ever locking/showing a box */
            uint8_t c2_confirmed = 0u;
            if (pk->source != 0u) {
                uint8_t ipu_ok_corrob = 0u, ipu_weak_corrob = 0u;
                for (uint32_t i = 0u; i < n_primary_raw; ++i) {
                    if (!bafsm_is_cue_cls(primary_raw[i].cls)) continue;
                    if (!bafsm_boxes_corrob(pk, &primary_raw[i])) continue;
                    if (bafsm_is_primary_cls(primary_raw[i].cls) &&
                        primary_raw[i].score > bafsm_regime_thr(primary_raw[i].cls, 0u)) {
                        ipu_ok_corrob = 1u;
                        break;
                    }
                    if (primary_raw[i].score >= 500) ipu_weak_corrob = 1u;
                }
                if (ipu_ok_corrob || (pk->cls == Z8_BCLS_HEAD && ipu_weak_corrob) || sc >= 920) {
                    c2_confirmed = 1u;
                }
            } else {
                for (uint32_t j = 0u; j < n_aux_pool_raw; ++j) {
                    if (bafsm_is_primary_cls(aux_pool_raw[j].cls) &&
                        aux_pool_raw[j].score > bafsm_regime_thr(aux_pool_raw[j].cls, 0u) &&
                        bafsm_boxes_corrob(pk, &aux_pool_raw[j])) {
                        c2_confirmed = 1u;
                        break;
                    }
                }
            }
            if (c2_confirmed) strong_acq = 1u;
        } else {
            /* AF-ON Frame-1 Fast-Lock (k6 Fix 6a/6b/6c aligned with asym_arbitrate) */
            if (pk->source != 0u) {
                uint8_t ipu_near = 0u;
                for (uint32_t i = 0u; i < n_primary_raw; ++i) {
                    if (bafsm_is_cue_cls(primary_raw[i].cls) && primary_raw[i].score >= 430 &&
                        bafsm_boxes_corrob(pk, &primary_raw[i])) {
                        ipu_near = 1u;
                        break;
                    }
                }
                if (cfg->is_zoom_1x) {
                    if (pk->cls == Z8_BCLS_HEAD || sc >= 820 || ipu_near) {
                        strong_acq = 1u;
                        c2_fast_lock = 1u;
                    }
                } else if (pk->cls == Z8_BCLS_HEAD || ipu_near || sc >= 780) {
                    /* k7 Fix 4: Blind zoomed Core 2 patrol Body (!ipu_near && !HEAD) requires >=780
                     * for Frame-1 fast-lock (601..779 cleanly verifies on Frame 2 via ACQUIRE,
                     * slashing S4_Twigs unilateral Case A FPs without hurting corroborated hits!). */
                    strong_acq = 1u;
                    c2_fast_lock = 1u;
                }
            } else {
                uint8_t c2_near = 0u;
                for (uint32_t j = 0u; j < n_aux_pool_raw; ++j) {
                    if (bafsm_is_primary_cls(aux_pool_raw[j].cls) && aux_pool_raw[j].score >= 450 &&
                        bafsm_boxes_corrob(pk, &aux_pool_raw[j])) {
                        c2_near = 1u;
                        break;
                    }
                }
                if (c2_near) {
                    strong_acq = 1u;
                } else if (cfg->is_zoom_1x) {
                    if ((pk->cls == Z8_BCLS_HEAD && sc >= 880) ||
                        (pk->cls != Z8_BCLS_HEAD && sc >= 860)) {
                        strong_acq = 1u;
                    }
                } else {
                    if ((pk->cls == Z8_BCLS_HEAD && sc >= 850) ||
                        (pk->cls != Z8_BCLS_HEAD && sc >= 840) ||
                        (sc > 600 && bafsm_det_has_struct_support(pk, 0u, primary_raw, n_primary_raw, aux_pool_raw, n_aux_pool_raw))) {
                        strong_acq = 1u;
                    }
                }
            }
        }
    }

    uint8_t in_active = (bafsm_is_tracking(st->state) || st->state == Z8_BAFSM_OCCL_HOLD ||
                         st->state == Z8_BAFSM_LOCAL_RESEARCH) ? 1u : 0u;
    uint8_t allow_hys = st->has_body ? bafsm_mammal_guard(&st->body_box, st->has_head, bnp) : 0u;
    if (st->has_body && st->allow_hys_latched && st->body_miss > 0u && (!bnp || !bnp->valid)) allow_hys = 1u;

    int32_t assoc_cx = st->has_body ? ((st->body_miss > 0u) ? (int32_t)st->pred_cx : (int32_t)st->body_box.cx) : 0;
    int32_t assoc_cy = st->has_body ? ((st->body_miss > 0u) ? (int32_t)st->pred_cy : (int32_t)st->body_box.cy) : 0;
    int32_t assoc_sc = (st->state == Z8_BAFSM_LOCAL_RESEARCH || st->state == Z8_BAFSM_OCCL_HOLD) ? 185 : 135;

    uint8_t has_trk_cand = 0u;
    z8_bafsm_det_t trk_cand;
    bh_zero(&trk_cand, (uint32_t)sizeof(trk_cand));
    if (cfg->enable_hysteresis && allow_hys && in_active && st->has_body) {
        int16_t mb_thr = cfg->af_on ? 460 : 660;
        int16_t mh_thr = cfg->af_on ? 660 : 700;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            const z8_bafsm_det_t *pool = (pass == 0u) ? primary_raw : aux_pool_raw;
            uint32_t np = (pass == 0u) ? n_primary_raw : n_aux_pool_raw;
            for (uint32_t i = 0u; i < np; ++i) {
                if (!bafsm_is_primary_cls(pool[i].cls) || pool[i].w <= 0 || pool[i].h <= 0) continue;
                int16_t thr = (pool[i].cls == Z8_BCLS_HEAD) ? mh_thr : mb_thr;
                if (pool[i].score <= thr) continue;
                if (!bafsm_is_assoc(&st->body_box, assoc_cx, assoc_cy, &pool[i], assoc_sc)) continue;
                if (cfg->enable_dyn_bnp2 && pool[i].cls != Z8_BCLS_HEAD &&
                    bh_max32(pool[i].w, pool[i].h) > 74 && bnp && bnp->valid &&
                    bnp->frame_luma >= 58u && bnp->bird_logit_q8 < (int16_t)(-64)) continue;
                uint8_t ch = (pool[i].cls == Z8_BCLS_HEAD) ? 1u : 0u;
                uint8_t bh = (trk_cand.cls == Z8_BCLS_HEAD) ? 1u : 0u;
                if (!has_trk_cand || ch > bh || (ch == bh && pool[i].score > trk_cand.score)) {
                    bh_copy_bdet(&trk_cand, &pool[i]);
                    has_trk_cand = 1u;
                }
            }
        }
    }

    uint8_t got_nn = 0u, reversal = 0u;
    uint8_t came_occl = (st->state == Z8_BAFSM_OCCL_HOLD || st->state == Z8_BAFSM_LOCAL_RESEARCH) ? 1u : 0u;
    z8_bafsm_det_t chosen_pk, chosen_body;
    bh_zero(&chosen_pk, (uint32_t)sizeof(chosen_pk));
    bh_zero(&chosen_body, (uint32_t)sizeof(chosen_body));
    const z8_bafsm_det_t *active_dets = acq_dets;
    uint32_t n_active_dets = 0u;
    int32_t inst_spd_q4 = 0;

    if (st->state == Z8_BAFSM_SEARCH || st->state == Z8_BAFSM_ACQUIRE) {
        if (acq_pk_i >= 0) {
            /* In asymmetric Idle mode, unconfirmed candidates NEVER lock even if verify_borderline_n <= 1 */
            uint8_t allow_unconfirmed = (cfg->enable_asym_dual && !cfg->af_on) ? 0u : 1u;
            uint8_t do_lock = (strong_acq || (allow_unconfirmed && cfg->verify_borderline_n <= 1u)) ? 1u : 0u;
            if (!do_lock && allow_unconfirmed) {
                if (st->has_cand && bafsm_is_assoc(&st->cand_box, st->cand_box.cx, st->cand_box.cy, &acq_dets[acq_pk_i], 135)) {
                    if (is_new_seq && infer_seq != st->cand_last_seq) {
                        if (st->cand_confirm_cnt < 255u) st->cand_confirm_cnt++;
                        st->cand_last_seq = infer_seq;
                    }
                    bh_copy_bdet(&st->cand_box, &acq_dets[acq_pk_i]);
                } else {
                    bh_copy_bdet(&st->cand_box, &acq_dets[acq_pk_i]);
                    st->has_cand = 1u; st->cand_confirm_cnt = 1u;
                    st->cand_last_seq = infer_seq; st->state = Z8_BAFSM_ACQUIRE;
                }
                if (st->cand_confirm_cnt >= cfg->verify_borderline_n) do_lock = 1u;
            } else if (!do_lock && !allow_unconfirmed) {
                /* Idle unconfirmed candidate: silently pre-warm crop without locking or flickering */
                bh_copy_bdet(&st->cand_box, &acq_dets[acq_pk_i]);
                st->has_cand = 1u; st->cand_confirm_cnt = 1u;
                st->cand_last_seq = infer_seq; st->state = Z8_BAFSM_ACQUIRE;
            }
            if (do_lock) {
                bh_copy_bdet(&chosen_pk, &acq_dets[acq_pk_i]);
                bh_copy_bdet(&chosen_body, (acq_body_i >= 0) ? &acq_dets[acq_body_i] : &chosen_pk);
                bafsm_enter_lock(st, cfg, &chosen_body, acq_has_head, bnp);
                got_nn = 1u;
                n_active_dets = n_acq;
                if (c2_fast_lock) out->flags |= Z8_BAFSM_FLAG_C2_FAST_LOCK;
            }
        } else {
            st->state = Z8_BAFSM_SEARCH;
            st->has_cand = 0u; st->cand_confirm_cnt = 0u;
        }
    } else {
        if (acq_pk_i >= 0 && st->has_body &&
            (bafsm_is_assoc(&st->body_box, assoc_cx, assoc_cy, &acq_dets[acq_pk_i], assoc_sc) ||
             (acq_body_i >= 0 && bafsm_is_assoc(&st->body_box, assoc_cx, assoc_cy, &acq_dets[acq_body_i], assoc_sc)))) {
            bh_copy_bdet(&chosen_pk, &acq_dets[acq_pk_i]);
            bh_copy_bdet(&chosen_body, (acq_body_i >= 0) ? &acq_dets[acq_body_i] : &chosen_pk);
            got_nn = 1u; n_active_dets = n_acq;
        } else if (has_trk_cand) {
            bh_copy_bdet(&chosen_pk, &trk_cand);
            bh_copy_bdet(&chosen_body, &trk_cand);
            got_nn = 1u; active_dets = &trk_cand; n_active_dets = 1u;
        } else if (acq_pk_i >= 0 && (strong_acq || st->body_miss >= 2u || st->state == Z8_BAFSM_LOCAL_RESEARCH)) {
            bh_copy_bdet(&chosen_pk, &acq_dets[acq_pk_i]);
            bh_copy_bdet(&chosen_body, (acq_body_i >= 0) ? &acq_dets[acq_body_i] : &chosen_pk);
            got_nn = 1u; n_active_dets = n_acq;
            out->target_switch = 1u;
            st->stable_frames = 0u; st->vel_x_q4 = 0; st->vel_y_q4 = 0;
            st->has_head = 0u; st->has_eye = 0u; st->eye_side = 0u;
            if (c2_fast_lock) out->flags |= Z8_BAFSM_FLAG_C2_FAST_LOCK;
        }

        if (got_nn) {
            uint8_t same_kind = (bafsm_is_body_cls(chosen_body.cls) == bafsm_is_body_cls(st->body_box.cls)) ? 1u : 0u;
            if (st->has_body && !out->target_switch && is_new_seq && same_kind) {
                int32_t dx_q4 = bh_clamp32(((int32_t)chosen_body.cx - (int32_t)st->body_box.cx) * 16, -4096, 4096);
                int32_t dy_q4 = bh_clamp32(((int32_t)chosen_body.cy - (int32_t)st->body_box.cy) * 16, -4096, 4096);
                inst_spd_q4 = (int32_t)z8_bafsm_oct_speed_q4(dx_q4, dy_q4);
                int32_t ema_s = (int32_t)z8_bafsm_oct_speed_q4(st->vel_x_q4, st->vel_y_q4);
                int64_t dot   = (int64_t)st->vel_x_q4 * (int64_t)dx_q4 + (int64_t)st->vel_y_q4 * (int64_t)dy_q4;
                if (inst_spd_q4 >= 120 && ema_s >= 112 && dot < -(((int64_t)ema_s * (int64_t)inst_spd_q4) / 2)) {
                    reversal = 1u;
                    out->reversal_detected = 1u;
                    out->flags |= Z8_BAFSM_FLAG_REVERSAL_WIDEN;
                    st->vel_x_q4 = (int16_t)dx_q4; st->vel_y_q4 = (int16_t)dy_q4;
                    if (st->reacq_cooldown < cfg->reacq_hold_frames) st->reacq_cooldown = cfg->reacq_hold_frames;
                } else if (!came_occl) {
                    st->vel_x_q4 = (int16_t)(((int32_t)st->vel_x_q4 * 5 + dx_q4 * 3) / 8);
                    st->vel_y_q4 = (int16_t)(((int32_t)st->vel_y_q4 * 5 + dy_q4 * 3) / 8);
                } else {
                    st->vel_x_q4 = (int16_t)(dx_q4 / 2);
                    st->vel_y_q4 = (int16_t)(dy_q4 / 2);
                }
            }
            if (came_occl) {
                if (st->cur_zoom_q8 > cfg->occl_widen_zoom_q8) st->cur_zoom_q8 = cfg->occl_widen_zoom_q8;
                if (st->reacq_cooldown < cfg->reacq_hold_frames) st->reacq_cooldown = cfg->reacq_hold_frames;
                out->flags |= Z8_BAFSM_FLAG_POST_OCCL_RAMP;
            }
            bh_copy_bdet(&st->body_box, &chosen_body);
            st->has_body = 1u; st->body_miss = 0u; st->local_research_cnt = 0u;
            st->pred_cx = chosen_body.cx; st->pred_cy = chosen_body.cy;
            st->allow_hys_latched = bafsm_mammal_guard(&chosen_body, acq_has_head || st->has_head, bnp);
            if (is_new_seq && st->stable_frames < 255u) st->stable_frames++;
        } else {
            if (is_new_seq && st->body_miss < 255u) st->body_miss++;
            uint8_t eff_ttl = allow_hys ? cfg->body_ttl : 0u;
            if (st->body_miss <= eff_ttl && st->has_body) {
                st->state = Z8_BAFSM_OCCL_HOLD;
                st->stable_frames = 0u; st->has_eye = 0u; st->has_head = 0u;
                if (is_new_seq) {
                    st->pred_cx = (int16_t)bh_clamp32((int32_t)st->pred_cx + bh_clamp32((int32_t)st->vel_x_q4 / 16, -24, 24), 0, Z8_BAFSM_W_NET - 1);
                    st->pred_cy = (int16_t)bh_clamp32((int32_t)st->pred_cy + bh_clamp32((int32_t)st->vel_y_q4 / 16, -16, 16), 0, Z8_BAFSM_H_NET - 1);
                    st->vel_x_q4 = (int16_t)((int32_t)st->vel_x_q4 / 2);
                    st->vel_y_q4 = (int16_t)((int32_t)st->vel_y_q4 / 2);
                }
            } else if (allow_hys && cfg->local_research_ttl > 0u && st->has_body &&
                       st->local_research_cnt < cfg->local_research_ttl) {
                if (is_new_seq) st->local_research_cnt++;
                st->state = Z8_BAFSM_LOCAL_RESEARCH;
                st->stable_frames = 0u; st->has_eye = 0u; st->has_head = 0u;
            } else {
                uint8_t next_p = (uint8_t)((st->patrol_idx + 1u) % 5u);
                uint32_t prev_s = st->last_infer_seq;
                z8_bafsm_init(st);
                st->patrol_idx = next_p; st->last_infer_seq = prev_s; st->has_last_seq = 1u;
            }
        }
    }

    uint16_t ema_spd = z8_bafsm_oct_speed_q4(st->vel_x_q4, st->vel_y_q4);
    uint16_t eff_spd = (inst_spd_q4 > 128 && (uint16_t)inst_spd_q4 > ema_spd) ? (uint16_t)inst_spd_q4 : ema_spd;
    out->speed_q4 = eff_spd;

    if (got_nn) {
        out->has_real_nn = 1u;
        bh_copy_bdet(&out->real_nn_primary, &chosen_pk);
        out->flags |= Z8_BAFSM_FLAG_HAS_PRIMARY;

        int32_t best_h = -1, best_e = -1, same_e = -1;
        for (uint32_t i = 0u; i < n_active_dets; ++i) {
            if (active_dets[i].cls == Z8_BCLS_HEAD) {
                if (best_h < 0 || active_dets[i].score > active_dets[best_h].score) best_h = (int32_t)i;
            } else if (bafsm_is_eye_cls(active_dets[i].cls)) {
                /* Pure highest-score valid eye across merged Core 2 + IPU0 pools */
                if (best_e < 0 || active_dets[i].score > active_dets[best_e].score) best_e = (int32_t)i;
                if (st->eye_side != 0u && active_dets[i].cls == st->eye_side) {
                    if (same_e < 0 || active_dets[i].score > active_dets[same_e].score) same_e = (int32_t)i;
                }
            }
        }

        if (best_h >= 0) {
            bh_copy_bdet(&st->head_box, &active_dets[best_h]);
            st->has_head = 1u; st->head_miss = 0u;
        } else {
            if (is_new_seq && st->head_miss < 255u) st->head_miss++;
            if (st->head_miss > cfg->head_ttl) st->has_head = 0u;
        }

        if (best_e >= 0) {
            int32_t use_e = best_e;
            if (st->eye_side != 0u && active_dets[best_e].cls != st->eye_side) {
                if (same_e >= 0 && active_dets[same_e].score + 35 >= active_dets[best_e].score) {
                    use_e = same_e; st->eye_switch_cnt = 0u;
                } else {
                    if (is_new_seq && st->eye_switch_cnt < 255u) st->eye_switch_cnt++;
                    if (st->eye_switch_cnt >= 2u || same_e < 0) { st->eye_side = active_dets[best_e].cls; st->eye_switch_cnt = 0u; }
                    else use_e = same_e;
                }
            } else {
                st->eye_side = active_dets[best_e].cls; st->eye_switch_cnt = 0u;
            }
            bh_copy_bdet(&st->eye_box, &active_dets[use_e]);
            st->has_eye = 1u; st->eye_miss = 0u;
        } else {
            if (is_new_seq && st->eye_miss < 255u) st->eye_miss++;
            if (st->eye_miss > cfg->eye_ttl) { st->has_eye = 0u; st->eye_side = 0u; }
        }

        out->has_active_target = 1u;
        if (st->has_head) out->flags |= Z8_BAFSM_FLAG_HAS_HEAD;
        if (st->has_eye) {
            st->state = Z8_BAFSM_TRACK_EYE;
            out->active_part = Z8_BAFSM_PART_EYE;
            bh_copy_bdet(&out->active_target, &st->eye_box);
            out->eye_emitted = 1u;
            out->flags |= Z8_BAFSM_FLAG_HAS_EYE;
            if (st->eye_box.cls == Z8_BCLS_REYE) out->flags |= Z8_BAFSM_FLAG_RIGHT_EYE;
            st->prev_had_eye = 1u;
        } else if (st->has_head) {
            if (st->prev_had_eye) out->flags |= Z8_BAFSM_FLAG_EYE_TO_HEAD_FALLBACK;
            st->state = Z8_BAFSM_TRACK_HEAD;
            out->active_part = Z8_BAFSM_PART_HEAD;
            bh_copy_bdet(&out->active_target, &st->head_box);
            st->prev_had_eye = 0u;
        } else {
            st->state = Z8_BAFSM_TRACK_BODY;
            out->active_part = Z8_BAFSM_PART_BODY;
            bh_copy_bdet(&out->active_target, &st->body_box);
            st->prev_had_eye = 0u;
        }

        bafsm_update_active_zoom_crop(st, cfg, is_new_seq, reversal, ema_spd, eff_spd, out);
    } else if (st->state == Z8_BAFSM_OCCL_HOLD && st->has_body) {
        z8_bafsm_det_t hb;
        bh_copy_bdet(&hb, &st->body_box);
        hb.cx = st->pred_cx; hb.cy = st->pred_cy;
        out->has_active_target = 1u; out->active_part = Z8_BAFSM_PART_HOLD_BODY;
        bh_copy_bdet(&out->active_target, &hb);
        out->is_hold = 1u;
        out->flags |= (Z8_BAFSM_FLAG_HAS_PRIMARY | Z8_BAFSM_FLAG_HOLD_ONLY);
        st->prev_had_eye = 0u;
        uint16_t hz = (cfg->crop_mode == Z8_BAFSM_CROP_FIXED_ZOOM)
            ? (uint16_t)bh_clamp32((int32_t)cfg->fixed_zoom_q8, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)cfg->max_zoom_q8)
            : (uint16_t)bh_max32((int32_t)Z8_BAFSM_ZOOM_1X, bh_min32((int32_t)st->cur_zoom_q8, (int32_t)cfg->occl_widen_zoom_q8));
        st->cur_zoom_q8 = hz;
        bafsm_compute_crop(st->pred_cx, st->pred_cy, hz, 0, &out->next_crop);
        out->next_crop.target_zoom_q8 = hz;
    } else if (st->state == Z8_BAFSM_LOCAL_RESEARCH && st->has_body) {
        out->flags |= Z8_BAFSM_FLAG_LOCAL_RESEARCH;
        st->prev_had_eye = 0u;
        uint16_t lz = (cfg->crop_mode == Z8_BAFSM_CROP_FIXED_ZOOM)
            ? (uint16_t)bh_clamp32((int32_t)cfg->fixed_zoom_q8, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)cfg->max_zoom_q8)
            : (uint16_t)bh_max32((int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)cfg->occl_widen_zoom_q8 - (int32_t)st->local_research_cnt * 24);
        st->cur_zoom_q8 = lz;
        bafsm_compute_crop(st->pred_cx, st->pred_cy, lz, 0, &out->next_crop);
        out->next_crop.target_zoom_q8 = lz;
    } else if (st->state == Z8_BAFSM_ACQUIRE && st->has_cand) {
        uint16_t az = (cfg->crop_mode == Z8_BAFSM_CROP_FIXED_ZOOM)
            ? (uint16_t)bh_clamp32((int32_t)cfg->fixed_zoom_q8, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)cfg->max_zoom_q8)
            : (uint16_t)bh_min32((int32_t)cfg->max_zoom_q8, (int32_t)Z8_BAFSM_ZOOM_2X);
        bafsm_compute_crop(st->cand_box.cx, st->cand_box.cy, az, 0, &out->next_crop);
        out->next_crop.target_zoom_q8 = az;
    } else {
        st->prev_had_eye = 0u;
        bafsm_fill_patrol(st, cfg, is_new_seq, &out->next_crop);
    }

    st->next_crop_x0     = out->next_crop.x0;
    st->next_crop_y0     = out->next_crop.y0;
    st->next_crop_w      = out->next_crop.w;
    st->next_crop_h      = out->next_crop.h;
    st->next_patrol_tile = out->next_crop.patrol_tile;
    st->next_is_patrol   = out->next_crop.is_patrol;
    st->next_crop_valid  = 1u;
    out->fsm_state       = st->state;
}

void z8_bafsm_asym_frame_step(
    z8_bafsm_state_t       *st,
    const z8_bafsm_cfg_t   *cfg,
    uint32_t                infer_seq,
    const z8_bafsm_det_t   *ipu_raw,
    uint32_t                n_ipu_raw,
    const z8_bafsm_det_t   *c2_raw,
    uint32_t                n_c2_raw,
    int32_t                 crop_x0,
    int32_t                 crop_y0,
    int32_t                 crop_w,
    int32_t                 crop_h,
    uint8_t                 enable_eye_veto_v2,
    const z8_bafsm_bnp2_t  *bnp,
    z8_bafsm_out_t         *out,
    z8_bafsm_asym_pool_t   *pool_diag_opt
) {
    if (!st || !cfg || !out) return;

    z8_bafsm_cfg_t eff_cfg;
    bh_copy_bytes(&eff_cfg, cfg, (uint32_t)sizeof(eff_cfg));
    eff_cfg.is_zoom_1x = (crop_w >= 364) ? 1u : 0u;

    uint8_t eff_bnp2 = (bnp && bnp->valid && bnp->frame_luma >= 58u && bnp->bird_logit_q8 < (int16_t)(-154)) ? 1u : 0u;
    z8_bafsm_asym_pool_t pool;
    z8_bafsm_asym_arbitrate(
        ipu_raw, n_ipu_raw, c2_raw, n_c2_raw,
        crop_x0, crop_y0, crop_w, crop_h,
        eff_cfg.af_on, enable_eye_veto_v2, eff_bnp2, &pool
    );

    z8_bafsm_step(
        st, &eff_cfg, infer_seq,
        pool.acq_pool, pool.n_acq,
        ipu_raw, n_ipu_raw,
        c2_raw, n_c2_raw,
        bnp, out
    );

    /* Silent Pre-Warm / AF-ON 1-Frame HD Verification Cue: aim next_crop onto IPU0 cue without
     * emitting an unverified box when FSM is in SEARCH!
     * k7 Fix 6: NEVER feed a 20 px HEAD width into z8_bafsm_size_zoom_q8(body_w) (which created
     * 3.33x 114x76 postage-stamp crops in SEARCH!). Look up overlapping BODY width if cue is HEAD,
     * use 1.0x full-frame for large birds (>=120 px), and cap unconfirmed SEARCH prewarm at <=2.0x! */
    if (!out->has_active_target && !out->has_real_nn &&
        st->state == Z8_BAFSM_SEARCH && pool.has_idle_prewarm_cue) {
        int32_t cue_cx = (int32_t)pool.idle_prewarm_cx;
        int32_t cue_cy = (int32_t)pool.idle_prewarm_cy;
        int32_t cue_bw = (int32_t)pool.idle_prewarm_w;
        int32_t cue_bh = (int32_t)pool.idle_prewarm_h;
        int32_t is_giant_bird_cue = 0;
        if (pool.idle_prewarm_cls == Z8_BCLS_HEAD) {
            int32_t head_span = bh_max32(cue_bw, cue_bh);
            if (head_span >= 60) {
                is_giant_bird_cue = 1;
            } else if (head_span >= 36) {
                z8_bafsm_det_t hcue;
                bh_zero(&hcue, (uint32_t)sizeof(hcue));
                hcue.cx = pool.idle_prewarm_cx; hcue.cy = pool.idle_prewarm_cy;
                hcue.w  = pool.idle_prewarm_w;  hcue.h  = pool.idle_prewarm_h;
                for (uint32_t i = 0u; i < n_ipu_raw; ++i) {
                    if ((ipu_raw[i].cls == Z8_BCLS_BODY || ipu_raw[i].cls == Z8_BCLS_FULLBODY) &&
                        ipu_raw[i].score >= 700 && bafsm_extent_ok(&ipu_raw[i]) &&
                        (bafsm_pt_in_box(hcue.cx, hcue.cy, &ipu_raw[i], 20) || bafsm_boxes_corrob(&hcue, &ipu_raw[i]))) {
                        int32_t bspan = bh_max32((int32_t)ipu_raw[i].w, (int32_t)ipu_raw[i].h);
                        if (bspan >= 150 && bspan <= head_span * 4) {
                            is_giant_bird_cue = 1;
                            break;
                        }
                    }
                }
            }
        } else if (bh_max32(cue_bw, cue_bh) >= 150) {
            is_giant_bird_cue = 1;
        }
        uint16_t pw_z;
        if (eff_cfg.crop_mode == Z8_BAFSM_CROP_FIXED_ZOOM) {
            pw_z = (uint16_t)bh_clamp32((int32_t)eff_cfg.fixed_zoom_q8, (int32_t)Z8_BAFSM_ZOOM_1X, (int32_t)eff_cfg.max_zoom_q8);
        } else if (is_giant_bird_cue) {
            pw_z = Z8_BAFSM_ZOOM_1X;
        } else {
            pw_z = (uint16_t)bh_clamp32((int32_t)z8_bafsm_size_zoom_q8(cue_bw),
                                        (int32_t)Z8_BAFSM_ZOOM_1X,
                                        (int32_t)eff_cfg.max_zoom_q8);
        }
        bafsm_compute_crop(cue_cx, cue_cy, pw_z, cue_bh, &out->next_crop);
        out->next_crop.target_zoom_q8 = pw_z;
        if (!eff_cfg.af_on) out->flags |= Z8_BAFSM_FLAG_IDLE_SILENT_PREWARM;

        st->next_crop_x0        = out->next_crop.x0;
        st->next_crop_y0        = out->next_crop.y0;
        st->next_crop_w         = out->next_crop.w;
        st->next_crop_h         = out->next_crop.h;
        st->next_patrol_tile    = 0u;
        st->next_is_patrol      = 0u;
        st->next_crop_valid     = 1u;
        st->idle_prewarm_active = 1u;
        st->idle_prewarm_cls    = pool.idle_prewarm_cls;
        st->idle_prewarm_cx     = pool.idle_prewarm_cx;
        st->idle_prewarm_cy     = pool.idle_prewarm_cy;
    } else {
        st->idle_prewarm_active = 0u;
    }

    if (pool_diag_opt) bh_copy_bytes(pool_diag_opt, &pool, (uint32_t)sizeof(pool));
}

void z8_bafsm_compute_adaptive_af_zone(
    const z8_bafsm_state_t     *st,
    z8_bafsm_out_t             *fsm_out,
    const z8_bafsm_af_sensor_t *sensor,
    z8_bafsm_af_zone_t         *zone_out
) {
    if (!zone_out) return;
    bh_zero(zone_out, (uint32_t)sizeof(*zone_out));
    if (!st || !fsm_out || !sensor || !fsm_out->has_active_target) return;

    const int16_t k_tiny_eye = 14, k_min_w = 18, k_min_h = 14;
    if (sensor->branch_occluded || fsm_out->is_hold) {
        const z8_bafsm_det_t *ref = st->has_head ? &st->head_box : &fsm_out->active_target;
        zone_out->cx = ref->cx; zone_out->cy = ref->cy;
        zone_out->w  = (int16_t)bh_max32(k_min_w, ref->w);
        zone_out->h  = (int16_t)bh_max32(k_min_h, ref->h);
        zone_out->zone_mode = 3u; zone_out->depth_freeze = 1u;
        zone_out->flags |= Z8_BAFSM_FLAG_DEPTH_FREEZE;
        fsm_out->flags  |= Z8_BAFSM_FLAG_DEPTH_FREEZE;
        return;
    }
    if (sensor->defocus_hunting) {
        zone_out->cx = st->body_box.cx; zone_out->cy = st->body_box.cy;
        zone_out->w  = (int16_t)bh_min32(Z8_BAFSM_W_NET, bh_max32(k_min_w * 2, ((int32_t)st->body_box.w * 5) / 4));
        zone_out->h  = (int16_t)bh_min32(Z8_BAFSM_H_NET, bh_max32(k_min_h * 2, ((int32_t)st->body_box.h * 5) / 4));
        zone_out->zone_mode = 4u;
        return;
    }
    if (fsm_out->speed_q4 >= 160u) {
        const z8_bafsm_det_t *ref = (st->has_head && st->head_box.w >= 26) ? &st->head_box : &st->body_box;
        zone_out->cx = ref->cx; zone_out->cy = ref->cy;
        zone_out->w  = (int16_t)bh_max32(k_min_w, ref->w);
        zone_out->h  = (int16_t)bh_max32(k_min_h, ref->h);
        zone_out->zone_mode = 3u;
        return;
    }
    if (fsm_out->active_part == Z8_BAFSM_PART_EYE && sensor->pdaf_valid_pts >= 6 &&
        sensor->depth_delta_dof <= 384 && st->stable_frames >= 2u) {
        int32_t ew = (int32_t)fsm_out->active_target.w;
        int32_t eh = (int32_t)fsm_out->active_target.h;
        zone_out->cx = fsm_out->active_target.cx;
        zone_out->cy = fsm_out->active_target.cy;
        if (ew < k_tiny_eye || eh < k_tiny_eye) {
            zone_out->w = (int16_t)bh_max32(k_tiny_eye, ew);
            zone_out->h = (int16_t)bh_max32(k_tiny_eye, eh);
            zone_out->zone_mode = 5u;
            zone_out->skip_downstream_shrink = 1u;
            zone_out->flags |= Z8_BAFSM_FLAG_SKIP_DOWNSTREAM_SHRINK;
            fsm_out->flags  |= Z8_BAFSM_FLAG_SKIP_DOWNSTREAM_SHRINK;
            return;
        }
        int32_t sc = sensor->tight_af_mode ? 50 : 76;
        int32_t rw = st->has_head ? (int32_t)st->head_box.w : (int32_t)st->body_box.w;
        int32_t rh = st->has_head ? (int32_t)st->head_box.h : (int32_t)st->body_box.h;
        zone_out->w = (int16_t)bh_max32(k_min_w, bh_max32((rw * sc) >> 8, ew));
        zone_out->h = (int16_t)bh_max32(k_min_h, bh_max32((rh * sc) >> 8, eh));
        zone_out->zone_mode = 1u;
        return;
    }
    if (st->has_head) {
        int32_t hw = (st->head_box.w >= 28) ? (((int32_t)st->head_box.w * 192 + 128) >> 8) : (int32_t)st->head_box.w;
        int32_t hh = (st->head_box.h >= 28) ? (((int32_t)st->head_box.h * 192 + 128) >> 8) : (int32_t)st->head_box.h;
        zone_out->cx = st->head_box.cx; zone_out->cy = st->head_box.cy;
        zone_out->w  = (int16_t)bh_max32(k_min_w, hw);
        zone_out->h  = (int16_t)bh_max32(k_min_h, hh);
        zone_out->zone_mode = 2u;
        return;
    }
    zone_out->cx = st->body_box.cx; zone_out->cy = st->body_box.cy;
    zone_out->w  = (int16_t)bh_max32(k_min_w, st->body_box.w);
    zone_out->h  = (int16_t)bh_max32(k_min_h, st->body_box.h);
    zone_out->zone_mode = 3u;
}

#ifdef Z8_BAFSM_HOST_REPLAY
/* Optional host batch replay bridge for exact C11 <-> Python offline verification */
void z8_bafsm_replay_batch(
    int                   n,
    const z8_bafsm_det_t *dets,  /* 32 detections per frame: [0..15] IPU0, [16..31] Core 2 */
    const int            *args,  /* 7 ints per frame: n_ipu, n_c2, luma_flags, x0, y0, w, h */
    int                   af_on,
    int                   stream,
    int                   frames_per_sample, /* 1 = 1-frame, 2 = 2-frame confirm test */
    int                  *res    /* 24 ints per frame */
) {
    z8_bafsm_state_t st;
    z8_bafsm_init(&st);
    z8_bafsm_cfg_t cfg;
    z8_bafsm_default_cfg(&cfg, (uint8_t)(af_on ? 1u : 0u), Z8_BAFSM_ZOOM_EVF_CAP);
    cfg.enable_dyn_bnp2 = 0u;
    if (frames_per_sample < 1) frames_per_sample = 1;

    for (int t = 0; t < n; ++t) {
        const z8_bafsm_det_t *ipu = dets + (size_t)t * 32u;
        const z8_bafsm_det_t *c2  = ipu + 16;
        const int *a = args + (size_t)t * 7u;
        uint32_t n_ipu = (a[0] > 0) ? (uint32_t)a[0] : 0u;
        uint32_t n_c2  = (a[1] > 0) ? (uint32_t)a[1] : 0u;
        uint8_t luma   = (uint8_t)(a[2] & 0xFF);
        uint8_t eye_v2 = ((a[2] & (1 << 30)) != 0) ? 0u : 1u;
        int32_t x0 = a[3], y0 = a[4], w = a[5], h = a[6];

        if (!stream || t == 0) z8_bafsm_init(&st);

        z8_bafsm_bnp2_t bnp;
        bh_zero(&bnp, (uint32_t)sizeof(bnp));
        bnp.bird_logit_q8 = 128;
        bnp.frame_luma    = luma;
        bnp.crop_luma     = luma;
        bnp.crop_luma_std = 32u;

        z8_bafsm_out_t fout;
        z8_bafsm_asym_pool_t pdiag;
        int reps = stream ? 1 : frames_per_sample;
        for (int r = 0; r < reps; ++r) {
            uint32_t seq = stream ? (uint32_t)(t + 1) : (uint32_t)(r + 1);
            z8_bafsm_asym_frame_step(
                &st, &cfg, seq,
                ipu, n_ipu, c2, n_c2,
                x0, y0, w, h,
                eye_v2, &bnp, &fout, &pdiag
            );
        }

        int *o = res + (size_t)t * 24u;
        o[0] = (int)fout.has_real_nn;
        o[1] = (int)fout.has_active_target;
        o[2] = (int)fout.eye_emitted;
        o[3] = (int)fout.is_hold;
        o[4] = (int)fout.fsm_state;
        o[5] = (int)pdiag.n_acq;
        o[6] = (int)pdiag.ipu_eye_vetoed_v2;
        o[7] = (int)fout.flags;

        o[8]  = fout.real_nn_primary.cx;
        o[9]  = fout.real_nn_primary.cy;
        o[10] = fout.real_nn_primary.w;
        o[11] = fout.real_nn_primary.h;
        o[12] = fout.real_nn_primary.score;
        o[13] = (int)fout.real_nn_primary.cls;
        o[14] = (int)fout.real_nn_primary.source;
        o[15] = (int)fout.next_crop.x0;

        o[16] = fout.active_target.cx;
        o[17] = fout.active_target.cy;
        o[18] = fout.active_target.w;
        o[19] = fout.active_target.h;
        o[20] = fout.active_target.score;
        o[21] = (int)fout.active_target.cls;
        o[22] = (int)fout.active_target.source;
        o[23] = (int)fout.next_crop.w;
    }
}
#endif /* Z8_BAFSM_HOST_REPLAY */
