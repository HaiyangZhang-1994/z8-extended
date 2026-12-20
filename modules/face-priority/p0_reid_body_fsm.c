/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 BODYNP V1 + P0 Re-ID 5-Regime Multimodal State Machine Implementation
 *
 * Pure freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align).
 * Zero FP, zero SIMD, zero writable .data/.bss globals, zero LL/SC, zero libc.
 *
 * Exact backward compatibility:
 *   When in->bodies == NULL or in->body_count == 0 or !ctx->body_cfg.enable,
 *   every transition is bit-for-bit identical to phase2_merge/work/faceprio/p0_reid_fsm.c!
 */

#include "p0_reid_body_fsm.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BODYNP_HOST_TEST)
#define P0_BODY_SEC(nm) __attribute__((section(".face_reid_p0.text." #nm)))
#define P0_BODY_B32(nm) __attribute__((section(".face_c2_zoom.text." #nm)))
#else
#define P0_BODY_SEC(nm)
#define P0_BODY_B32(nm)
#endif

/* ============================================================================
 * 1. Pure-Integer Utility Helpers (Zero Libc, Zero FP, Zero Globals)
 * ============================================================================ */

static P0_BODY_SEC(p0b_zero_mem) void p0b_zero_mem(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static P0_BODY_SEC(p0b_copy_mem) void p0b_copy_mem(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t    *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

static inline int32_t p0b_abs32(int32_t v) { return (v < 0) ? -v : v; }
static inline int32_t p0b_min32(int32_t a, int32_t b) { return (a < b) ? a : b; }
static inline int32_t p0b_max32(int32_t a, int32_t b) { return (a > b) ? a : b; }
static inline int32_t p0b_clamp32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
static inline uint8_t p0b_clamp_u8(uint8_t v, uint8_t lo, uint8_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* ============================================================================
 * 2. Configuration & Context Lifecycle
 * ============================================================================ */

P0_BODY_SEC(p0_reid_cfg_default) void p0_reid_cfg_default(p0_reid_cfg_t *cfg) {
    if (!cfg) return;
    p0b_zero_mem(cfg, sizeof(*cfg));
    cfg->t_lock_q15            = P0_DEF_T_LOCK_Q15;
    cfg->t_track_q15           = P0_DEF_T_TRACK_Q15;
    cfg->delta_swap_q15        = P0_DEF_DELTA_SWAP_Q15;
    cfg->t_reacq_q15           = P0_DEF_T_REACQ_Q15;
    cfg->margin_q15            = P0_DEF_MARGIN_Q15;
    cfg->fast_lock_bonus_q15   = P0_DEF_FAST_LOCK_BONUS_Q15;
    cfg->small_face_extra_q15  = 0;
    cfg->cross_flush_jump_q15  = P0_DEF_CROSS_FLUSH_JUMP_Q15;
    cfg->max_age_ms            = P0_DEF_MAX_AGE_MS;
    cfg->cross_window_ms       = P0_DEF_CROSS_WINDOW_MS;
    cfg->avg_window            = P0_DEF_AVG_WINDOW;
    cfg->swap_confirm_frames   = P0_DEF_SWAP_CONFIRM_FRAMES;
    cfg->cold_confirm_frames   = P0_DEF_COLD_CONFIRM_FRAMES;
    cfg->revoke_rej_streak     = P0_DEF_REVOKE_REJ_STREAK;
    cfg->dist_mult_q4          = P0_DEF_DIST_MULT_Q4;
    cfg->max_coast_frames      = P0_DEF_MAX_COAST_FRAMES;
    cfg->cold_sweep_cap        = P0_DEF_COLD_SWEEP_CAP;
    cfg->vip_policy            = (uint8_t)P0_VIP_POLICY_RANK;
    cfg->min_lv_px             = P0_DEF_MIN_LV_PX;
    cfg->small_lv_px           = P0_DEF_SMALL_LV_PX;
    cfg->min_iod_px            = P0_DEF_MIN_IOD_PX;
    cfg->small_iod_px          = P0_DEF_SMALL_IOD_PX;
    cfg->cross_prox_q4         = P0_DEF_CROSS_PROX_Q4;
    cfg->conflict_pause_max_ms = P0_DEF_CONFLICT_PAUSE_MAX_MS;
    cfg->allow_kin_reassoc     = 1u;
}

P0_BODY_B32(p0_body_cfg_default) void p0_body_cfg_default(p0_body_cfg_t *bcfg) {
    if (!bcfg) return;
    p0b_zero_mem(bcfg, sizeof(*bcfg));
    bcfg->t_body_keep_q15   = Z8_BODY_DEF_T_KEEP_Q15;       /* 0.520 */
    bcfg->t_body_reacq_q15  = Z8_BODY_DEF_T_REACQ_Q15;      /* 0.580 */
    bcfg->t_cloth_hist_q15  = Z8_BODY_DEF_T_CLOTH_HIST_Q15; /* 0.500 */
    bcfg->t_cloth_emb_q15   = Z8_BODY_DEF_T_CLOTH_EMB_Q15;  /* 0.520 */
    bcfg->margin_body_q15   = Z8_BODY_DEF_MARGIN_Q15;       /* 0.100 */
    bcfg->t_face_lost_q15   = 7209;                         /* 0.220 */
    bcfg->tpl_min_fn_q15    = 21299;                        /* 0.650 */
    bcfg->tpl_min_a1a_q15   = 25559;                        /* 0.780 */
    bcfg->max_back_hold_ms      = Z8_BODY_DEF_MAX_BACK_HOLD_MS; /* 2500 ms */
    bcfg->min_body_lv_h         = Z8_BODY_DEF_MIN_LV_H;         /* 96 px (full-frame) */
    bcfg->body_dist_mult_q4     = 48u;                          /* 3.0x */
    bcfg->enable                = 1u;
    bcfg->face_veto_streak      = 2u;
    bcfg->min_body_lv_h_hd_zoom = Z8_BODY_DEF_MIN_LV_H_HD_ZOOM; /* 64 px (HD Local-Zoom active!) */
}

P0_BODY_B32(p0_body_cfg_compact89k_prod) void p0_body_cfg_compact89k_prod(p0_body_cfg_t *bcfg) {
    if (!bcfg) return;
    p0_body_cfg_default(bcfg);
    bcfg->t_body_keep_q15       = Z8_BODY_PROD_T_KEEP_Q15;       /* 0.680 */
    bcfg->t_body_reacq_q15      = Z8_BODY_PROD_T_REACQ_Q15;      /* 0.740 */
    bcfg->t_cloth_hist_q15      = Z8_BODY_PROD_T_CLOTH_HIST_Q15; /* 0.680 */
    bcfg->t_cloth_emb_q15       = Z8_BODY_PROD_T_CLOTH_EMB_Q15;  /* 0.680 */
    bcfg->margin_body_q15       = Z8_BODY_PROD_MARGIN_Q15;       /* 0.150 */
    bcfg->min_body_lv_h         = Z8_BODY_DEF_MIN_LV_H;          /* 96 px */
    bcfg->min_body_lv_h_hd_zoom = Z8_BODY_DEF_MIN_LV_H_HD_ZOOM;  /* 64 px */
}

static P0_BODY_SEC(p0b_shadow_clear) void p0b_shadow_clear(p0_shadow_state_t *sh) {
    p0b_zero_mem(sh, sizeof(*sh));
    sh->coast_age = 0xFFu;
}

static P0_BODY_SEC(p0b_slot_clear) void p0b_slot_clear(p0_face_slot_t *s) {
    p0b_zero_mem(s, sizeof(*s));
    s->gid = -1;
}

static P0_BODY_SEC(p0b_clear_pending) void p0b_clear_pending(p0_reid_body_ctx_t *ctx) {
    ctx->pend_gid       = -1;
    ctx->pend_person    = -1;
    ctx->pend_streak    = 0u;
    ctx->pend_miss      = 0u;
    ctx->pend_prio_rank = P0_REID_RANK_NONE;
}

static P0_BODY_SEC(p0b_clear_crossing) void p0b_clear_crossing(p0_reid_body_ctx_t *ctx) {
    ctx->cross_window_active    = 0u;
    ctx->cross_start_ts_us      = 0ULL;
    ctx->cross_last_touch_ts_us = 0ULL;
    ctx->cross_peer_gid         = -1;
    ctx->cross_peer_mask        = 0u;
}

static P0_BODY_SEC(p0b_clear_body_hold) void p0b_clear_body_hold(p0_reid_body_ctx_t *ctx) {
    ctx->back_hold_active        = 0u;
    ctx->back_hold_start_ts_us   = 0ULL;
    ctx->body_assist_active      = 0u;
    ctx->body_face_reject_streak = 0u;
}

static P0_BODY_SEC(p0b_drop_to_unlocked) void p0b_drop_to_unlocked(p0_reid_body_ctx_t *ctx, int clear_shadow) {
    ctx->state                  = (uint8_t)P0_STATE_UNLOCKED;
    ctx->active_gid             = -1;
    ctx->last_vip_gid           = -1;
    ctx->active_person          = -1;
    ctx->active_prio_rank       = P0_REID_RANK_NONE;
    ctx->active_gen_valid       = 0u;
    ctx->active_rej_streak      = 0u;
    ctx->active_deep_rej_streak = 0u;
    ctx->kin_unverified         = 0u;
    ctx->conflict_miss_streak   = 0u;
    ctx->last_active_avg_q15    = P0_REID_SIM_INVALID;
    p0b_clear_pending(ctx);
    p0b_clear_crossing(ctx);
    p0b_clear_body_hold(ctx);
    if (clear_shadow) {
        p0b_shadow_clear(&ctx->shadow);
    }
}

P0_BODY_SEC(p0_reid_body_fsm_reset) void p0_reid_body_fsm_reset(p0_reid_body_ctx_t *ctx) {
    if (!ctx) return;
    p0_reid_cfg_t saved_cfg;
    p0_body_cfg_t saved_bcfg;
    p0b_copy_mem(&saved_cfg, &ctx->cfg, sizeof(saved_cfg));
    p0b_copy_mem(&saved_bcfg, &ctx->body_cfg, sizeof(saved_bcfg));
    p0b_zero_mem(ctx, sizeof(*ctx));
    p0b_copy_mem(&ctx->cfg, &saved_cfg, sizeof(saved_cfg));
    p0b_copy_mem(&ctx->body_cfg, &saved_bcfg, sizeof(saved_bcfg));
    ctx->last_frame_id = 0xFFFFFFFFu;
    ctx->inited        = 1u;
    z8_bodynp_tpl_clear(&ctx->vip_tpl);
    p0b_drop_to_unlocked(ctx, 1);
    for (uint32_t i = 0u; i < P0_REID_MAX_SLOTS; ++i) {
        p0b_slot_clear(&ctx->slots[i]);
    }
}

P0_BODY_SEC(p0_reid_body_fsm_init) void p0_reid_body_fsm_init(
    p0_reid_body_ctx_t  *ctx,
    const p0_reid_cfg_t *cfg,
    const p0_body_cfg_t *bcfg
) {
    if (!ctx) return;
    if (cfg) p0b_copy_mem(&ctx->cfg, cfg, sizeof(ctx->cfg));
    else     p0_reid_cfg_default(&ctx->cfg);

    if (bcfg) p0b_copy_mem(&ctx->body_cfg, bcfg, sizeof(ctx->body_cfg));
    else      p0_body_cfg_default(&ctx->body_cfg);

    ctx->cfg.avg_window          = p0b_clamp_u8(ctx->cfg.avg_window, 1u, (uint8_t)P0_REID_RING_CAP);
    ctx->cfg.swap_confirm_frames = p0b_clamp_u8(ctx->cfg.swap_confirm_frames, 1u, 3u);
    if (ctx->cfg.cold_confirm_frames == 0u) ctx->cfg.cold_confirm_frames = 1u;
    if (ctx->cfg.revoke_rej_streak == 0u)   ctx->cfg.revoke_rej_streak   = 1u;
    if (ctx->cfg.max_age_ms == 0u)          ctx->cfg.max_age_ms          = P0_DEF_MAX_AGE_MS;
    if (ctx->cfg.dist_mult_q4 == 0u)        ctx->cfg.dist_mult_q4        = P0_DEF_DIST_MULT_Q4;
    if (ctx->cfg.cross_prox_q4 == 0u)       ctx->cfg.cross_prox_q4       = P0_DEF_CROSS_PROX_Q4;
    if (ctx->cfg.cold_sweep_cap == 0u)      ctx->cfg.cold_sweep_cap      = P0_DEF_COLD_SWEEP_CAP;
    if (ctx->body_cfg.max_back_hold_ms == 0u) ctx->body_cfg.max_back_hold_ms = Z8_BODY_DEF_MAX_BACK_HOLD_MS;
    if (ctx->body_cfg.face_veto_streak == 0u) ctx->body_cfg.face_veto_streak = 2u;
    if (ctx->body_cfg.body_dist_mult_q4 == 0u) ctx->body_cfg.body_dist_mult_q4 = 48u;
    p0_reid_body_fsm_reset(ctx);
}

/* ============================================================================
 * 3. Tiered Small-Face Filter & Base Face Helpers (100% Parity)
 * ============================================================================ */

P0_BODY_SEC(p0_reid_classify_face_tier) uint8_t p0_reid_classify_face_tier(
    const p0_reid_cfg_t *cfg,
    uint16_t             lv_w,
    uint16_t             lv_h,
    uint16_t             iod_lv_px,
    uint16_t             lv_frame_w
) {
    if (!cfg) return (uint8_t)P0_TIER_0_DEGENERATE;
    uint32_t fw      = (lv_frame_w > 0u) ? (uint32_t)lv_frame_w : 1024u;
    uint32_t min_dim = (lv_w < lv_h) ? (uint32_t)lv_w : (uint32_t)lv_h;
    uint32_t norm_lv = (min_dim * 1024u + (fw >> 1u)) / fw;
    int      has_iod = (iod_lv_px > 0u) ? 1 : 0;
    uint32_t norm_iod = has_iod ? (((uint32_t)iod_lv_px * 1024u + (fw >> 1u)) / fw) : 0u;

    if (norm_lv < (uint32_t)cfg->min_lv_px || (has_iod && norm_iod < (uint32_t)cfg->min_iod_px)) {
        return (uint8_t)P0_TIER_0_DEGENERATE;
    }
    if (norm_lv < (uint32_t)cfg->small_lv_px || (has_iod && norm_iod < (uint32_t)cfg->small_iod_px)) {
        return (uint8_t)P0_TIER_1_SMALL;
    }
    return (uint8_t)P0_TIER_2_NORMAL;
}

typedef struct p0_slot_eval {
    int32_t  slot_idx;
    int32_t  obs_idx;
    int32_t  gid;
    int32_t  person;
    int16_t  avg_sim_q15;
    int16_t  avg_sec_q15;
    int16_t  avg_a1a_q15;
    uint16_t gen16;
    uint8_t  prio_rank;
    uint8_t  fresh_n;
    uint8_t  a1a_fresh_n;
    uint8_t  size_tier;
    uint8_t  vetoed;
    uint8_t  margin_ok;
    uint8_t  probed_now;
    uint8_t  conflicted;
} p0_slot_eval_t;

static P0_BODY_SEC(p0b_find_obs_by_gid) int32_t p0b_find_obs_by_gid(const p0_face_obs_t *faces, uint32_t n, int32_t gid) {
    if (!faces || gid < 0) return -1;
    for (uint32_t i = 0u; i < n; ++i) {
        if (faces[i].gid == gid) return (int32_t)i;
    }
    return -1;
}

static P0_BODY_SEC(p0b_find_body_by_gid) int32_t p0b_find_body_by_gid(const p0_body_obs_t *bodies, uint32_t nb, int32_t gid) {
    if (!bodies || gid < 0) return -1;
    for (uint32_t i = 0u; i < nb; ++i) {
        if (bodies[i].gid == gid) return (int32_t)i;
    }
    return -1;
}

static P0_BODY_SEC(p0b_find_slot_by_gid) int32_t p0b_find_slot_by_gid(const p0_reid_body_ctx_t *ctx, int32_t gid) {
    if (gid < 0) return -1;
    for (uint32_t i = 0u; i < P0_REID_MAX_SLOTS; ++i) {
        if (ctx->slots[i].valid && ctx->slots[i].gid == gid) return (int32_t)i;
    }
    return -1;
}

static P0_BODY_SEC(p0b_alloc_slot) p0_face_slot_t *p0b_alloc_slot(p0_reid_body_ctx_t *ctx, int32_t gid) {
    int32_t existing = p0b_find_slot_by_gid(ctx, gid);
    if (existing >= 0) return &ctx->slots[existing];
    uint32_t oldest_i = 0u;
    uint64_t oldest_ts = UINT64_MAX;
    for (uint32_t i = 0u; i < P0_REID_MAX_SLOTS; ++i) {
        if (!ctx->slots[i].valid) {
            p0b_slot_clear(&ctx->slots[i]);
            return &ctx->slots[i];
        }
        if (ctx->slots[i].last_seen_ts_us < oldest_ts) {
            oldest_ts = ctx->slots[i].last_seen_ts_us;
            oldest_i = i;
        }
    }
    p0b_slot_clear(&ctx->slots[oldest_i]);
    return &ctx->slots[oldest_i];
}

static P0_BODY_SEC(p0b_eval_slot_avg) void p0b_eval_slot_avg(
    const p0_reid_body_ctx_t *ctx,
    const p0_face_slot_t     *s,
    int32_t                   slot_idx,
    int32_t                   obs_idx,
    uint64_t                  now_us,
    p0_slot_eval_t           *ev
) {
    p0b_zero_mem(ev, sizeof(*ev));
    ev->slot_idx    = slot_idx;
    ev->obs_idx     = obs_idx;
    ev->gid         = s->gid;
    ev->gen16       = s->gen16;
    ev->person      = -1;
    ev->prio_rank   = P0_REID_RANK_NONE;
    ev->avg_sim_q15 = P0_REID_SIM_INVALID;
    ev->avg_sec_q15 = P0_REID_SIM_INVALID;
    ev->avg_a1a_q15 = P0_REID_SIM_INVALID;
    ev->size_tier   = s->size_tier;
    ev->vetoed      = s->last_a1a_vetoed;
    ev->probed_now  = s->probed_this_tick;

    uint32_t max_n = (uint32_t)ctx->cfg.avg_window;
    if (max_n > (uint32_t)s->ring_count) max_n = (uint32_t)s->ring_count;
    if (max_n == 0u) return;

    uint64_t max_age_us = (uint64_t)ctx->cfg.max_age_ms * UINT64_C(1000);
    int32_t sum_sim = 0, sum_sec = 0, sum_a1a = 0;
    uint32_t cnt_sim = 0u, cnt_sec = 0u, cnt_a1a = 0u;
    int8_t  vote_p[P0_REID_RING_CAP];
    uint8_t vote_r[P0_REID_RING_CAP];
    uint32_t vote_n = 0u;

    for (uint32_t k = 0u; k < max_n; ++k) {
        uint32_t idx = ((uint32_t)s->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
        const p0_ring_sample_t *smp = &s->ring[idx];
        if (now_us < smp->ts_us || (now_us - smp->ts_us) > max_age_us) continue;
        if (smp->fused_sim_q15 == P0_REID_SIM_INVALID) continue;
        sum_sim += (int32_t)smp->fused_sim_q15;
        cnt_sim++;
        if (smp->second_sim_q15 > P0_REID_SIM_INVALID) {
            sum_sec += (int32_t)smp->second_sim_q15;
            cnt_sec++;
        }
        if (smp->a1a_checked && smp->a1a_sim_q15 > P0_REID_SIM_INVALID) {
            sum_a1a += (int32_t)smp->a1a_sim_q15;
            cnt_a1a++;
        }
        if (!smp->a1a_vetoed && smp->top_person >= 0 && vote_n < P0_REID_RING_CAP) {
            vote_p[vote_n] = smp->top_person;
            vote_r[vote_n] = smp->prio_rank;
            vote_n++;
        }
    }
    if (cnt_sim == 0u) return;

    ev->avg_sim_q15 = (int16_t)(sum_sim / (int32_t)cnt_sim);
    ev->fresh_n     = (uint8_t)cnt_sim;
    if (cnt_sec > 0u) ev->avg_sec_q15 = (int16_t)(sum_sec / (int32_t)cnt_sec);
    if (cnt_a1a > 0u) {
        ev->avg_a1a_q15 = (int16_t)(sum_a1a / (int32_t)cnt_a1a);
        ev->a1a_fresh_n = (uint8_t)cnt_a1a;
    }
    if (!ev->vetoed && vote_n > 0u) {
        int8_t  best_p = vote_p[0];
        uint8_t best_r = vote_r[0];
        uint32_t best_c = 0u;
        for (uint32_t i = 0u; i < vote_n; ++i) {
            uint32_t c = 0u;
            for (uint32_t j = 0u; j < vote_n; ++j) {
                if (vote_p[j] == vote_p[i]) c++;
            }
            if (c > best_c) { best_c = c; best_p = vote_p[i]; best_r = vote_r[i]; }
        }
        ev->person    = (int32_t)best_p;
        ev->prio_rank = best_r;
    }
    ev->margin_ok = (ev->avg_sec_q15 == P0_REID_SIM_INVALID)
                  ? 1u
                  : ((((int32_t)ev->avg_sim_q15 - (int32_t)ev->avg_sec_q15) >= (int32_t)ctx->cfg.margin_q15) ? 1u : 0u);
}

static P0_BODY_SEC(p0b_shadow_record_bystanders) void p0b_shadow_record_bystanders(
    p0_shadow_state_t *sh, const p0_face_obs_t *faces, uint32_t n,
    int32_t vip_gid, uint32_t exclude_mask, int replace
) {
    if (replace) {
        sh->bystander_mask  = 0u;
        sh->quar_valid_mask = 0u;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        int32_t g = faces[i].gid;
        if (g < 0 || (uint32_t)g >= P0_REID_MAX_GROUPS || g == vip_gid) continue;
        uint32_t bit = (1u << (uint32_t)g);
        if ((exclude_mask & bit) != 0u) continue;
        sh->bystander_mask |= bit;
        if (replace || (sh->quar_valid_mask & bit) == 0u) {
            sh->quar_gen16[g]    = faces[i].gen16;
            sh->quar_valid_mask |= bit;
        }
    }
}

static P0_BODY_SEC(p0b_shadow_is_quarantined) int p0b_shadow_is_quarantined(const p0_shadow_state_t *sh, int32_t gid, uint16_t gen16) {
    if (gid < 0 || (uint32_t)gid >= P0_REID_MAX_GROUPS) return 0;
    uint32_t bit = (1u << (uint32_t)gid);
    if ((sh->bystander_mask & bit) == 0u) return 0;
    if ((sh->quar_valid_mask & bit) == 0u) return 1;
    return (sh->quar_gen16[gid] == gen16) ? 1 : 0;
}

static P0_BODY_B32(p0b_shadow_anchor_xy) void p0b_shadow_anchor_xy(
    p0_shadow_state_t *sh,
    int16_t cv_cx, int16_t cv_cy, int16_t cv_w, int16_t cv_h,
    int32_t vip_gid,
    const p0_face_obs_t *faces, uint32_t n,
    uint32_t cross_exclude_mask, int is_same_track, int is_new_fid
) {
    int32_t cur_cx_q2 = (int32_t)cv_cx * 4;
    int32_t cur_cy_q2 = (int32_t)cv_cy * 4;
    if (is_same_track && sh->valid && sh->coast_age == 0u) {
        if (is_new_fid) {
            int32_t dvx = p0b_clamp32(cur_cx_q2 - (int32_t)sh->cx_q2, -124, 124);
            int32_t dvy = p0b_clamp32(cur_cy_q2 - (int32_t)sh->cy_q2, -124, 124);
            sh->vx_q2 = (int8_t)(((int32_t)sh->vx_q2 * 3 + dvx) / 4);
            sh->vy_q2 = (int8_t)(((int32_t)sh->vy_q2 * 3 + dvy) / 4);
            sh->cx_q2 = (int16_t)p0b_clamp32(cur_cx_q2, 0, 2048 * 4);
            sh->cy_q2 = (int16_t)p0b_clamp32(cur_cy_q2, 0, 2048 * 4);
        }
    } else {
        sh->cx_q2 = (int16_t)p0b_clamp32(cur_cx_q2, 0, 2048 * 4);
        sh->cy_q2 = (int16_t)p0b_clamp32(cur_cy_q2, 0, 2048 * 4);
        sh->vx_q2 = 0;
        sh->vy_q2 = 0;
    }
    sh->ref_w     = (cv_w > 0) ? cv_w : 24;
    sh->ref_h     = (cv_h > 0) ? cv_h : 24;
    sh->coast_age = 0u;
    sh->valid     = 1u;
    p0b_shadow_record_bystanders(sh, faces, n, vip_gid, cross_exclude_mask, 1);
}

static P0_BODY_SEC(p0b_shadow_predict_step) void p0b_shadow_predict_step(p0_shadow_state_t *sh) {
    if (!sh->valid) return;
    int32_t ncx = (int32_t)sh->cx_q2 + (int32_t)sh->vx_q2;
    int32_t ncy = (int32_t)sh->cy_q2 + (int32_t)sh->vy_q2;
    sh->cx_q2 = (int16_t)p0b_clamp32(ncx, 0, 2048 * 4);
    sh->cy_q2 = (int16_t)p0b_clamp32(ncy, 0, 2048 * 4);
    sh->vx_q2 = (int8_t)(((int32_t)sh->vx_q2 * 15) / 16);
    sh->vy_q2 = (int8_t)(((int32_t)sh->vy_q2 * 15) / 16);
}

/* ============================================================================
 * 4. BODYNP V1 Helper Predicates (Pure Integer, Zero FP)
 * ============================================================================ */

static P0_BODY_SEC(p0b_eff_min_body_lv_h) uint16_t p0b_eff_min_body_lv_h(
    const p0_reid_body_ctx_t *ctx,
    uint8_t                   tick_flags
) {
    if ((tick_flags & P0_TICK_FLAG_HD_ZOOM_ACTIVE) != 0u &&
        ctx->body_cfg.min_body_lv_h_hd_zoom > 0u) {
        return ctx->body_cfg.min_body_lv_h_hd_zoom;
    }
    return ctx->body_cfg.min_body_lv_h;
}

static P0_BODY_SEC(p0b_get_body_sim) int16_t p0b_get_body_sim(
    const p0_reid_body_ctx_t *ctx,
    const p0_body_obs_t      *bo,
    uint8_t                   tick_flags
) {
    if (!bo || !bo->has_body_probe) return P0_REID_SIM_INVALID;
    if (bo->body_lv_h < p0b_eff_min_body_lv_h(ctx, tick_flags)) return P0_REID_SIM_INVALID;
    if (bo->body_sim_q15 > P0_REID_SIM_INVALID) return bo->body_sim_q15;
    if (bo->emb_q7 && ctx->vip_tpl.tpl_valid && ctx->vip_tpl.tpl_person == ctx->active_person) {
        return (int16_t)z8_bodynp_cosine_q7_to_q15_scalar(bo->emb_q7, ctx->vip_tpl.vip_body_q7);
    }
    return P0_REID_SIM_INVALID;
}

/* Iron Law: Face Veto ALWAYS overrides BODYNP!
 * Returns 1 if face evidence unambiguously proves this candidate is NOT the VIP. */
static P0_BODY_SEC(p0b_cand_face_hard_reject) int p0b_cand_face_hard_reject(
    const p0_reid_body_ctx_t *ctx,
    const p0_face_obs_t      *fo,
    uint8_t                   size_tier
) {
    if (!fo || !fo->has_probe || fo->tear_flag != 0u) return 0;
    if (fo->a1a_vetoed != 0u) return 1;
    if (fo->a1a_checked != 0u && fo->a1a_sim_q15 > P0_REID_SIM_INVALID && fo->a1a_sim_q15 < 8192) {
        return 1; /* A1A explicitly < 0.25 -> confirmed bystander */
    }
    if (fo->top_person >= 0 && ctx->active_person >= 0 && fo->top_person != ctx->active_person &&
        fo->fused_sim_q15 >= ctx->cfg.t_lock_q15) {
        return 1; /* Positively matched to a DIFFERENT enrolled person! */
    }
    /* Clear frontal aligned face strongly rejected (< 0.25) when NOT in a crossing occlusion */
    if (!ctx->cross_window_active && fo->has_5pt_align && size_tier >= (uint8_t)P0_TIER_1_SMALL &&
        fo->fn_sim_q15 > P0_REID_SIM_INVALID && fo->fn_sim_q15 < 8192 &&
        (fo->a1a_checked != 0u || fo->fn_sim_q15 < 4915)) {
        return 1;
    }
    return 0;
}

/* Dual-signal clothing similarity gate across all visible body candidates */
static P0_BODY_SEC(p0b_eval_cloth_ambig) int p0b_eval_cloth_ambig(
    const p0_reid_body_ctx_t *ctx,
    const p0_body_obs_t      *bodies,
    uint32_t                  nb,
    uint8_t                   tick_flags,
    int32_t                  *out_best_idx,
    int16_t                  *out_best_sim,
    int16_t                  *out_second_sim
) {
    int ambig = 0;
    int32_t b1 = -1;
    int16_t s1 = P0_REID_SIM_INVALID;
    int16_t s2 = P0_REID_SIM_INVALID;

    for (uint32_t i = 0u; i < nb; ++i) {
        const p0_body_obs_t *bo = &bodies[i];
        if (bo->cloth_ambig_flag != 0u) ambig = 1;
        if (bo->peer_hist_max_q15 > ctx->body_cfg.t_cloth_hist_q15) ambig = 1;
        if (bo->peer_emb_max_q15  > ctx->body_cfg.t_cloth_emb_q15)  ambig = 1;

        int16_t bs = p0b_get_body_sim(ctx, bo, tick_flags);
        if (bs > P0_REID_SIM_INVALID) {
            if (b1 < 0 || bs > s1) {
                s2 = s1;
                s1 = bs;
                b1 = (int32_t)i;
            } else if (bs > s2) {
                s2 = bs;
            }
        }
    }
    if (b1 >= 0 && s2 > P0_REID_SIM_INVALID &&
        ((int32_t)s1 - (int32_t)s2) < (int32_t)ctx->body_cfg.margin_body_q15) {
        ambig = 1;
    }
    if (out_best_idx)   *out_best_idx   = b1;
    if (out_best_sim)   *out_best_sim   = s1;
    if (out_second_sim) *out_second_sim = s2;
    return ambig;
}

static P0_BODY_B32(p0b_try_update_vip_tpl) void p0b_try_update_vip_tpl(
    p0_reid_body_ctx_t  *ctx,
    const p0_face_obs_t *ao,
    const p0_tick_in_t  *in,
    int                  cloth_ambig,
    p0_tick_out_t       *out
) {
    if (!ctx->body_cfg.enable || !in->bodies || in->body_count == 0u) return;
    if (ctx->kin_unverified) return;
    if (ctx->cross_window_active || cloth_ambig) return;
    if (!ao || !ao->has_probe || ao->tear_flag || ao->a1a_vetoed) return;
    if (ctx->active_person < 0) return;

    int fn_ok  = (ao->fn_sim_q15 >= ctx->body_cfg.tpl_min_fn_q15) ? 1 : 0;
    int a1a_ok = (ao->a1a_checked && ao->a1a_sim_q15 >= ctx->body_cfg.tpl_min_a1a_q15) ? 1 : 0;
    /* Track F/H distant HD-Zoom enhancement: when HD Local-Zoom is active on a distant face
     * (< small_lv_px) that is ALREADY dual-verified locked (fused >= t_lock, fn >= 0.40,
     * a1a >= 0.45, !veto, !cloth_ambig, !crossing), allow session torso template seeding so
     * distant 180px crossings unlock BODYNP handoff (0% bystander false locks preserved!). */
    if ((!fn_ok || !a1a_ok) && (in->tick_flags & P0_TICK_FLAG_HD_ZOOM_ACTIVE) != 0u &&
        ao->lv_w < ctx->cfg.small_lv_px &&
        ao->fused_sim_q15 >= ctx->cfg.t_lock_q15 &&
        ao->fn_sim_q15 >= 13107 &&
        ao->a1a_checked && ao->a1a_sim_q15 >= 14746) {
        fn_ok  = 1;
        a1a_ok = 1;
    }
    if (!fn_ok || !a1a_ok) return;

    int32_t bi = p0b_find_body_by_gid(in->bodies, (uint32_t)in->body_count, ao->gid);
    if (bi < 0) return;
    const p0_body_obs_t *bo = &in->bodies[bi];
    if (!bo->has_body_probe || bo->body_lv_h < p0b_eff_min_body_lv_h(ctx, in->tick_flags) || !bo->emb_q7) return;

    z8_bodynp_tpl_update_ema(&ctx->vip_tpl, ctx->active_person, in->now_us, bo->emb_q7, bo->cloth_sig);
    ctx->telem_body_tpl_updates++;
    out->out_flags |= P0_OUT_FLAG_BODY_TPL_UPDATED;
}

static P0_BODY_B32(p0b_commit_lock) void p0b_commit_lock(
    p0_reid_body_ctx_t   *ctx,
    const p0_slot_eval_t *we,
    const p0_face_obs_t  *faces,
    uint32_t              n,
    int                   keep_person_rank,
    int                   same_track,
    int                   is_new_fid,
    uint32_t              extra_flags,
    p0_tick_out_t        *out
) {
    const p0_face_obs_t *wo = &faces[we->obs_idx];
    int was_body_mode = (ctx->back_hold_active || ctx->body_assist_active) ? 1 : 0;
    int kin_unv = ((extra_flags & P0_OUT_FLAG_KIN_UNVERIFIED) != 0u) ? 1 : 0;

    ctx->state                  = (uint8_t)P0_STATE_LOCKED;
    ctx->active_gid             = we->gid;
    ctx->last_vip_gid           = we->gid;
    ctx->active_gen16           = we->gen16;
    ctx->active_gen_valid       = 1u;
    ctx->active_rej_streak      = 0u;
    ctx->active_deep_rej_streak = 0u;
    ctx->kin_unverified         = (uint8_t)(kin_unv ? 1u : 0u);
    ctx->conflict_miss_streak   = 0u;
    if (!keep_person_rank) {
        ctx->active_person    = we->person;
        ctx->active_prio_rank = we->prio_rank;
    }
    if (we->fresh_n > 0u) {
        ctx->last_active_avg_q15 = we->avg_sim_q15;
    }
    p0b_clear_pending(ctx);
    p0b_clear_body_hold(ctx);
    p0b_shadow_anchor_xy(&ctx->shadow, wo->cv_cx, wo->cv_cy, wo->cv_w, wo->cv_h,
                         wo->gid, faces, n, ctx->cross_peer_mask, same_track, is_new_fid);

    out->state               = ctx->state;
    out->active_gid          = ctx->active_gid;
    out->active_person       = ctx->active_person;
    out->active_prio_rank    = ctx->active_prio_rank;
    out->active_avg_sim_q15  = (we->fresh_n > 0u) ? we->avg_sim_q15 : ctx->last_active_avg_q15;
    out->active_size_tier    = we->size_tier;
    if (kin_unv) {
        /* Track 5 Tier-1 (Motion-only anti-spoof): keep tracking active_gid and
         * 100% boost HD verification, but strictly withhold blue_box_authorized! */
        out->blue_box_authorized = 0u;
        out->out_flags          |= extra_flags | P0_OUT_FLAG_SCHED_BOOST | P0_OUT_FLAG_KIN_UNVERIFIED;
        out->boost_gids[0]       = ctx->active_gid;
        out->modality_regime     = (uint8_t)P0_MOD_FACE_PRIMARY;
    } else {
        out->blue_box_authorized = 1u;
        out->out_flags          |= extra_flags;
        if (was_body_mode && we->fresh_n > 0u && !we->vetoed && we->avg_sim_q15 >= ctx->cfg.t_reacq_q15) {
            ctx->telem_body_face_reconfirms++;
            out->out_flags      |= P0_OUT_FLAG_FACE_RECONFIRMED;
            out->modality_regime = (uint8_t)P0_MOD_FACE_RECONFIRM;
        } else {
            out->modality_regime = (uint8_t)P0_MOD_FACE_PRIMARY;
        }
    }
    ctx->last_regime = out->modality_regime;
    if (ctx->cross_window_active) out->out_flags |= P0_OUT_FLAG_CROSS_WINDOW;
}

static P0_BODY_B32(p0b_enter_conflict_pause) void p0b_enter_conflict_pause(
    p0_reid_body_ctx_t   *ctx,
    const p0_slot_eval_t *ae,
    const p0_slot_eval_t *ce,
    uint64_t              now_us,
    int                   cloth_ambig,
    p0_tick_out_t        *out
) {
    ctx->state                = (uint8_t)P0_STATE_CONFLICT_PAUSE;
    ctx->last_vip_gid         = ctx->active_gid;
    ctx->active_gid           = -1;
    ctx->conflict_start_ts_us = now_us;
    ctx->conflict_miss_streak = 0u;
    ctx->kin_unverified       = 0u;
    p0b_clear_pending(ctx);
    p0b_clear_body_hold(ctx);
    ctx->telem_conflict_pauses++;

    out->state               = ctx->state;
    out->active_gid          = -1;
    out->active_person       = ctx->active_person;
    out->active_prio_rank    = ctx->active_prio_rank;
    out->active_avg_sim_q15  = ae->avg_sim_q15;
    out->challenger_avg_q15  = ce->avg_sim_q15;
    out->pred_cx             = (int16_t)(((int32_t)ctx->shadow.cx_q2 + 2) >> 2);
    out->pred_cy             = (int16_t)(((int32_t)ctx->shadow.cy_q2 + 2) >> 2);
    out->blue_box_authorized = 0u;
    out->out_flags          |= P0_OUT_FLAG_CONFLICT_PAUSE | P0_OUT_FLAG_SCHED_BOOST;
    if (cloth_ambig) {
        out->out_flags         |= P0_OUT_FLAG_BODY_CLOTH_AMBIG;
        out->cloth_ambig_active = 1u;
        out->modality_regime    = (uint8_t)P0_MOD_CLOTH_AMBIG;
        ctx->telem_body_cloth_ambigs++;
    }
    if (ctx->cross_window_active) out->out_flags |= P0_OUT_FLAG_CROSS_WINDOW;
    out->boost_gids[0] = ctx->last_vip_gid;
    out->boost_gids[1] = ce->gid;
}

static P0_BODY_SEC(p0b_tier_samples_ok) int p0b_tier_samples_ok(const p0_reid_body_ctx_t *ctx, const p0_slot_eval_t *ev) {
    if (ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE) return 0;
    if (ev->size_tier == (uint8_t)P0_TIER_1_SMALL) {
        uint8_t need_fresh = (ctx->cfg.avg_window >= 2u) ? 2u : 1u;
        if (ev->fresh_n < need_fresh) return 0;
        if (ctx->slots[ev->slot_idx].total_valid_probes < 2u) return 0;
    }
    return (ev->fresh_n >= 1u) ? 1 : 0;
}

static P0_BODY_SEC(p0b_dual_strong_ok) int p0b_dual_strong_ok(const p0_reid_cfg_t *cfg, const p0_slot_eval_t *ev) {
    if (ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE || ev->vetoed || !ev->margin_ok) return 0;
    if (ev->fresh_n == 0u || ev->a1a_fresh_n == 0u) return 0;
    int32_t a1a_thr = (int32_t)cfg->t_lock_q15 + ((ev->size_tier == (uint8_t)P0_TIER_1_SMALL) ? 1638 : 0);
    if ((int32_t)ev->avg_a1a_q15 < a1a_thr) return 0;
    int32_t fused_thr = (int32_t)cfg->t_lock_q15 + (int32_t)cfg->fast_lock_bonus_q15 +
                        ((ev->size_tier == (uint8_t)P0_TIER_1_SMALL) ? (int32_t)cfg->small_face_extra_q15 : 0);
    if ((int32_t)ev->avg_sim_q15 < fused_thr) return 0;
    if (ev->avg_sec_q15 != P0_REID_SIM_INVALID &&
        ((int32_t)ev->avg_sim_q15 - (int32_t)ev->avg_sec_q15) < ((int32_t)cfg->margin_q15 * 2)) {
        return 0;
    }
    return 1;
}

static P0_BODY_SEC(p0b_obs_is_graded_deep_neg) int p0b_obs_is_graded_deep_neg(const p0_reid_cfg_t *cfg, const p0_face_obs_t *obs) {
    if (!obs || !obs->has_probe || obs->tear_flag != 0u) return 0;
    if (obs->a1a_vetoed != 0u) return 1;
    if (obs->a1a_checked != 0u && obs->a1a_sim_q15 >= cfg->t_track_q15) return 0;
    if (obs->fn_sim_q15 >= cfg->t_track_q15) return 0;
    int32_t deep_floor = (int32_t)cfg->t_track_q15 - 2621;
    if (obs->a1a_checked != 0u) {
        int fn_low  = (obs->fn_sim_q15 == P0_REID_SIM_INVALID) || ((int32_t)obs->fn_sim_q15 < deep_floor);
        int a1a_low = (obs->a1a_sim_q15 == P0_REID_SIM_INVALID) || ((int32_t)obs->a1a_sim_q15 < deep_floor);
        return (fn_low && a1a_low) ? 1 : 0;
    }
    int32_t hard_floor = 4915;
    int fn_hard = (obs->fn_sim_q15 == P0_REID_SIM_INVALID) || ((int32_t)obs->fn_sim_q15 < hard_floor);
    int fu_hard = (obs->fused_sim_q15 > P0_REID_SIM_INVALID) && ((int32_t)obs->fused_sim_q15 < hard_floor);
    return (fn_hard && fu_hard) ? 1 : 0;
}

static P0_BODY_SEC(p0b_a1a_separates) int p0b_a1a_separates(const p0_reid_cfg_t *cfg, const p0_slot_eval_t *a, const p0_slot_eval_t *b) {
    if (a->a1a_fresh_n == 0u || b->a1a_fresh_n == 0u) return 0;
    return (p0b_abs32((int32_t)a->avg_a1a_q15 - (int32_t)b->avg_a1a_q15) >= (int32_t)cfg->margin_q15) ? 1 : 0;
}

static P0_BODY_SEC(p0b_better_cand) int p0b_better_cand(const p0_reid_cfg_t *cfg, const p0_slot_eval_t *a, const p0_slot_eval_t *b) {
    if (cfg->vip_policy == (uint8_t)P0_VIP_POLICY_BEST) {
        if (a->avg_sim_q15 != b->avg_sim_q15) return (a->avg_sim_q15 > b->avg_sim_q15) ? 1 : 0;
        return (a->prio_rank < b->prio_rank) ? 1 : 0;
    }
    if (a->prio_rank != b->prio_rank) return (a->prio_rank < b->prio_rank) ? 1 : 0;
    return (a->avg_sim_q15 > b->avg_sim_q15) ? 1 : 0;
}

/* Attempt BODYNP Side-Fused Reacquisition or Timed Back-Turned Body Hold
 * Returns 1 if BODYNP authorized lock on this tick (out populated), 0 otherwise. */
static P0_BODY_B32(p0b_try_body_assist_or_hold) int p0b_try_body_assist_or_hold(
    p0_reid_body_ctx_t   *ctx,
    const p0_tick_in_t   *in,
    const p0_slot_eval_t *evals,
    uint32_t              eval_n,
    int                   is_new_fid,
    int                   cloth_ambig,
    int                   allow_back_hold,
    p0_tick_out_t        *out
) {
    if (!ctx->body_cfg.enable || !in->bodies || in->body_count == 0u) return 0;
    if (ctx->active_person < 0) return 0;
    if (!ctx->vip_tpl.tpl_valid || ctx->vip_tpl.tpl_person != ctx->active_person) return 0;
    if (in->gyro_state == P0_GYRO_PAN) return 0;

    uint32_t nb = (uint32_t)in->body_count;
    if (nb > P0_REID_MAX_SLOTS) nb = P0_REID_MAX_SLOTS;

    if (cloth_ambig) {
        out->out_flags         |= P0_OUT_FLAG_BODY_CLOTH_AMBIG;
        out->cloth_ambig_active = 1u;
        out->modality_regime    = (uint8_t)P0_MOD_CLOTH_AMBIG;
        ctx->telem_body_cloth_ambigs++;
        return 0;
    }

    int32_t pred_cx = ctx->shadow.valid ? (((int32_t)ctx->shadow.cx_q2 + 2) >> 2) : 0;
    int32_t pred_cy = ctx->shadow.valid ? (((int32_t)ctx->shadow.cy_q2 + 2) >> 2) : 0;
    int32_t ref_w   = p0b_max32(ctx->shadow.valid ? (int32_t)ctx->shadow.ref_w : 32, 16);
    int32_t bmax_d  = (ref_w * (int32_t)ctx->body_cfg.body_dist_mult_q4 + 8) >> 4;
    if (bmax_d < 24) bmax_d = 24;
    int64_t bmax_d2 = (int64_t)bmax_d * (int64_t)bmax_d;

    /* Find top-2 body candidates by body_sim_q15 */
    int32_t best_bi = -1;
    int16_t best_bs = P0_REID_SIM_INVALID;
    int16_t sec_bs  = P0_REID_SIM_INVALID;
    for (uint32_t i = 0u; i < nb; ++i) {
        int16_t bs = p0b_get_body_sim(ctx, &in->bodies[i], in->tick_flags);
        if (bs <= P0_REID_SIM_INVALID) continue;
        if (best_bi < 0 || bs > best_bs) {
            sec_bs  = best_bs;
            best_bs = bs;
            best_bi = (int32_t)i;
        } else if (bs > sec_bs) {
            sec_bs = bs;
        }
    }
    if (best_bi < 0 || best_bs < ctx->body_cfg.t_body_keep_q15) return 0;
    if (sec_bs > P0_REID_SIM_INVALID &&
        ((int32_t)best_bs - (int32_t)sec_bs) < (int32_t)ctx->body_cfg.margin_body_q15) {
        out->out_flags         |= P0_OUT_FLAG_BODY_CLOTH_AMBIG;
        out->cloth_ambig_active = 1u;
        out->modality_regime    = (uint8_t)P0_MOD_CLOTH_AMBIG;
        ctx->telem_body_cloth_ambigs++;
        return 0;
    }

    const p0_body_obs_t *bo = &in->bodies[best_bi];
    /* Find matching face observation (if any) */
    uint32_t n_faces = (in->faces != (const p0_face_obs_t *)0) ? (uint32_t)in->face_count : 0u;
    if (n_faces > P0_REID_MAX_SLOTS) n_faces = P0_REID_MAX_SLOTS;
    int32_t foi = p0b_find_obs_by_gid(in->faces, n_faces, bo->gid);
    const p0_face_obs_t *fo = (foi >= 0) ? &in->faces[foi] : (const p0_face_obs_t *)0;

    int32_t fei = -1;
    for (uint32_t i = 0u; i < eval_n; ++i) {
        if (evals[i].gid == bo->gid) { fei = (int32_t)i; break; }
    }
    uint8_t tier = (fei >= 0) ? evals[fei].size_tier : (uint8_t)P0_TIER_1_SMALL;

    /* Iron Law: Face Veto ALWAYS overrides BODYNP! */
    if (fo && p0b_cand_face_hard_reject(ctx, fo, tier)) {
        if (ctx->back_hold_active || ctx->body_assist_active) {
            if (fo->a1a_vetoed || ++ctx->body_face_reject_streak >= ctx->body_cfg.face_veto_streak) {
                p0b_drop_to_unlocked(ctx, 1);
                ctx->telem_body_face_veto_revokes++;
                out->out_flags |= P0_OUT_FLAG_FACE_VETO_REVOKE | P0_OUT_FLAG_REVOKED;
            }
        }
        return 0;
    }
    ctx->body_face_reject_streak = 0u;

    /* Spatial plausibility gate against shadow prediction */
    int16_t cx = fo ? fo->cv_cx : bo->cv_cx;
    int16_t cy = fo ? fo->cv_cy : bo->cv_cy;
    int16_t cw = fo ? fo->cv_w  : (bo->cv_w > 0 ? bo->cv_w : ctx->shadow.ref_w);
    int16_t ch = fo ? fo->cv_h  : (bo->cv_h > 0 ? bo->cv_h : ctx->shadow.ref_h);
    if (ctx->shadow.valid && bo->gid != ctx->active_gid) {
        int64_t dx = (int64_t)cx - (int64_t)pred_cx;
        int64_t dy = (int64_t)cy - (int64_t)pred_cy;
        /* Allow high-confidence body reacq (>= t_body_reacq + margin) even if slightly past 3x */
        int strong_body = ((int32_t)best_bs >= ((int32_t)ctx->body_cfg.t_body_reacq_q15 + (int32_t)ctx->body_cfg.margin_body_q15)) ? 1 : 0;
        if (!strong_body && (dx * dx + dy * dy) > bmax_d2) {
            return 0;
        }
    }

    /* Classify SIDE_FUSED vs BACK_BODY_HOLD:
     *   - Face absent OR fn < t_face_lost_q15 (0.22) -> BACK_BODY_HOLD (strictly timed <= 2.5 s)
     *   - Face present with degraded score [0.22..t_lock) or unprobed emerging face -> SIDE_FUSED */
    int face_absent_or_lost = (!fo || (fo->has_probe && !fo->tear_flag && fo->fn_sim_q15 > P0_REID_SIM_INVALID &&
                                       fo->fn_sim_q15 < ctx->body_cfg.t_face_lost_q15)) ? 1 : 0;

    if (face_absent_or_lost) {
        if (!allow_back_hold) return 0;
        if (!ctx->back_hold_active) {
            ctx->back_hold_active      = 1u;
            ctx->back_hold_start_ts_us = in->now_us;
        }
        uint64_t elapsed_us = (in->now_us >= ctx->back_hold_start_ts_us)
                            ? (in->now_us - ctx->back_hold_start_ts_us) : 0ULL;
        uint32_t elapsed_ms = (uint32_t)(elapsed_us / UINT64_C(1000));
        if (elapsed_ms > (uint32_t)ctx->body_cfg.max_back_hold_ms) {
            /* Hard timeout reached -> release back-hold safely! */
            p0b_clear_body_hold(ctx);
            ctx->telem_body_hold_timeouts++;
            out->out_flags            |= P0_OUT_FLAG_BODY_HOLD_TIMEOUT;
            out->back_hold_elapsed_ms  = elapsed_ms;
            return 0;
        }

        ctx->state            = (uint8_t)P0_STATE_LOCKED;
        ctx->active_gid       = bo->gid;
        ctx->last_vip_gid     = bo->gid;
        ctx->active_gen16     = bo->gen16;
        ctx->active_gen_valid = 1u;
        p0b_shadow_anchor_xy(&ctx->shadow, cx, cy, cw, ch, bo->gid,
                             in->faces, n_faces, ctx->cross_peer_mask, 1, is_new_fid);

        ctx->telem_body_back_holds++;
        out->state                = ctx->state;
        out->active_gid           = ctx->active_gid;
        out->active_person        = ctx->active_person;
        out->active_prio_rank     = ctx->active_prio_rank;
        out->active_avg_sim_q15   = (fei >= 0 && evals[fei].fresh_n > 0u) ? evals[fei].avg_sim_q15 : best_bs;
        out->active_body_sim_q15  = best_bs;
        out->active_size_tier     = tier;
        out->blue_box_authorized  = 1u;
        out->modality_regime      = (uint8_t)P0_MOD_BACK_BODY_HOLD;
        out->back_hold_elapsed_ms = elapsed_ms;
        out->out_flags           |= P0_OUT_FLAG_BODY_HOLD;
        if (ctx->cross_window_active) out->out_flags |= P0_OUT_FLAG_CROSS_WINDOW;
        ctx->last_regime = out->modality_regime;
        return 1;
    }

    /* SIDE_FUSED regime: face present in degraded/emerging band */
    int32_t fused_mm;
    if (fo->has_probe && !fo->tear_flag && fo->fused_sim_q15 > P0_REID_SIM_INVALID) {
        /* 0.45 * face + 0.55 * body in pure Q15 integer */
        fused_mm = ((int32_t)fo->fused_sim_q15 * 14746 + (int32_t)best_bs * 18022) >> 15;
    } else {
        /* Emerging unprobed face (Cat-A a1 / post-separation): require t_body_reacq_q15 */
        if (best_bs < ctx->body_cfg.t_body_reacq_q15) return 0;
        fused_mm = (int32_t)best_bs;
    }
    if (fused_mm < (int32_t)ctx->cfg.t_reacq_q15) return 0;

    int same_gid = (bo->gid == ctx->active_gid || bo->gid == ctx->last_vip_gid) ? 1 : 0;
    ctx->state               = (uint8_t)P0_STATE_LOCKED;
    ctx->active_gid          = bo->gid;
    ctx->last_vip_gid        = bo->gid;
    ctx->active_gen16        = bo->gen16;
    ctx->active_gen_valid    = 1u;
    ctx->active_rej_streak   = 0u;
    ctx->body_assist_active  = 1u;
    ctx->back_hold_active    = 0u;
    ctx->back_hold_start_ts_us = 0ULL;
    p0b_shadow_anchor_xy(&ctx->shadow, cx, cy, cw, ch, bo->gid,
                         in->faces, n_faces, ctx->cross_peer_mask, same_gid, is_new_fid);

    ctx->telem_body_side_fuses++;
    out->state               = ctx->state;
    out->active_gid          = ctx->active_gid;
    out->active_person       = ctx->active_person;
    out->active_prio_rank    = ctx->active_prio_rank;
    out->active_avg_sim_q15  = (int16_t)p0b_clamp32(fused_mm, -32767, 32767);
    out->active_body_sim_q15 = best_bs;
    out->active_size_tier    = tier;
    out->blue_box_authorized = 1u;
    out->modality_regime     = (uint8_t)P0_MOD_SIDE_FUSED;
    out->out_flags          |= P0_OUT_FLAG_BODY_ASSIST | (same_gid ? 0u : P0_OUT_FLAG_REACQUIRED);
    if (ctx->cross_window_active) out->out_flags |= P0_OUT_FLAG_CROSS_WINDOW;
    ctx->last_regime = out->modality_regime;
    return 1;
}

/* ============================================================================
 * 5. Observation Ingestion (Identical to phase2_merge p0_reid_fsm.c)
 * ============================================================================ */

static P0_BODY_SEC(p0b_ingest_observations) void p0b_ingest_observations(
    p0_reid_body_ctx_t *ctx,
    const p0_tick_in_t *in,
    uint32_t            n,
    uint16_t            lv_fw,
    uint16_t            cv_fw,
    p0_tick_out_t      *out
) {
    const p0_reid_cfg_t *cfg = &ctx->cfg;
    for (uint32_t s = 0u; s < P0_REID_MAX_SLOTS; ++s) {
        if (!ctx->slots[s].valid) continue;
        ctx->slots[s].probed_this_tick = 0u;
        if (p0b_find_obs_by_gid(in->faces, n, ctx->slots[s].gid) < 0) {
            p0b_slot_clear(&ctx->slots[s]);
        }
    }

    for (uint32_t i = 0u; i < n; ++i) {
        const p0_face_obs_t *obs = &in->faces[i];
        if (obs->gid < 0) continue;

        p0_face_slot_t *s = p0b_alloc_slot(ctx, obs->gid);
        if (!s->valid || s->gid != obs->gid || s->gen16 != obs->gen16) {
            p0b_slot_clear(s);
            s->gid   = obs->gid;
            s->gen16 = obs->gen16;
            s->valid = 1u;
        }
        s->last_seen_ts_us = in->now_us;
        s->cv_cx           = obs->cv_cx;
        s->cv_cy           = obs->cv_cy;
        s->cv_w            = obs->cv_w;
        s->cv_h            = obs->cv_h;

        uint16_t lw = obs->lv_w;
        uint16_t lh = obs->lv_h;
        if (lw == 0u && obs->cv_w > 0) {
            lw = (uint16_t)(((uint32_t)(uint16_t)obs->cv_w * (uint32_t)lv_fw + ((uint32_t)cv_fw >> 1u)) / (uint32_t)cv_fw);
        }
        if (lh == 0u && obs->cv_h > 0) {
            lh = (uint16_t)(((uint32_t)(uint16_t)obs->cv_h * (uint32_t)lv_fw + ((uint32_t)cv_fw >> 1u)) / (uint32_t)cv_fw);
        }
        s->size_tier = p0_reid_classify_face_tier(cfg, lw, lh, obs->iod_lv_px, lv_fw);
        if (s->size_tier == (uint8_t)P0_TIER_0_DEGENERATE) {
            out->out_flags |= P0_OUT_FLAG_TIER0_BLOCKED;
        }

        if (!obs->has_probe) continue;
        if (obs->tear_flag != 0u) {
            s->last_torn = 1u;
            ctx->telem_tear_skips++;
            continue;
        }
        if (s->ring_count > 0u && obs->probe_fid == s->last_probe_fid) {
            ctx->telem_dup_skips++;
            continue;
        }
        uint64_t pts = (obs->probe_ts_us != 0ULL) ? obs->probe_ts_us : in->now_us;

        int in_cross_pair = (ctx->cross_window_active &&
                             (obs->gid == ctx->active_gid ||
                              obs->gid == ctx->last_vip_gid ||
                              ((uint32_t)obs->gid < P0_REID_MAX_GROUPS &&
                               (ctx->cross_peer_mask & (1u << (uint32_t)obs->gid)) != 0u)))
                            ? 1 : 0;
        if (in_cross_pair && s->ring_count > 0u && pts >= ctx->cross_last_touch_ts_us) {
            int32_t pre_sum = 0; uint32_t pre_cnt = 0u; int all_pre = 1;
            for (uint32_t k = 0u; k < (uint32_t)s->ring_count; ++k) {
                uint32_t ridx = ((uint32_t)s->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
                if (s->ring[ridx].ts_us > ctx->cross_last_touch_ts_us) { all_pre = 0; break; }
                if (s->ring[ridx].fused_sim_q15 > P0_REID_SIM_INVALID) {
                    pre_sum += (int32_t)s->ring[ridx].fused_sim_q15; pre_cnt++;
                }
            }
            if (all_pre && pre_cnt > 0u) {
                int32_t pre_avg = pre_sum / (int32_t)pre_cnt;
                int32_t new_s   = obs->a1a_vetoed
                                ? ((obs->a1a_sim_q15 > P0_REID_SIM_INVALID) ? (int32_t)obs->a1a_sim_q15 : 0)
                                : (int32_t)obs->fused_sim_q15;
                int crossed_band = ((pre_avg >= (int32_t)cfg->t_reacq_q15 && new_s < (int32_t)cfg->t_track_q15) ||
                                    (pre_avg <  (int32_t)cfg->t_track_q15 && new_s >= (int32_t)cfg->t_reacq_q15))
                                   ? 1 : 0;
                if (crossed_band && p0b_abs32(new_s - pre_avg) >= (int32_t)cfg->cross_flush_jump_q15) {
                    s->ring_count = 0u; s->ring_head = 0u;
                }
            }
        }

        if (s->ring_count > 0u && !obs->a1a_vetoed && obs->a1a_checked && obs->top_person >= 0 &&
            obs->a1a_sim_q15 >= cfg->t_lock_q15 &&
            (int32_t)obs->fused_sim_q15 >= ((int32_t)cfg->t_lock_q15 + (int32_t)cfg->fast_lock_bonus_q15)) {
            int32_t prev_sum = 0; uint32_t prev_cnt = 0u;
            for (uint32_t k = 0u; k < (uint32_t)s->ring_count; ++k) {
                uint32_t ridx = ((uint32_t)s->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
                if (s->ring[ridx].fused_sim_q15 > P0_REID_SIM_INVALID) {
                    prev_sum += (int32_t)s->ring[ridx].fused_sim_q15; prev_cnt++;
                }
            }
            if (prev_cnt > 0u && (prev_sum / (int32_t)prev_cnt) < (int32_t)cfg->t_track_q15) {
                s->ring_count = 0u; s->ring_head = 0u;
            }
        }

        if (s->ring_count > 0u && p0b_obs_is_graded_deep_neg(cfg, obs)) {
            int32_t prev_sum = 0; uint32_t prev_cnt = 0u;
            for (uint32_t k = 0u; k < (uint32_t)s->ring_count; ++k) {
                uint32_t ridx = ((uint32_t)s->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
                if (s->ring[ridx].fused_sim_q15 > P0_REID_SIM_INVALID) {
                    prev_sum += (int32_t)s->ring[ridx].fused_sim_q15; prev_cnt++;
                }
            }
            if (prev_cnt > 0u && (prev_sum / (int32_t)prev_cnt) >= (int32_t)cfg->t_track_q15) {
                s->ring_count = 0u; s->ring_head = 0u;
            }
        }

        uint8_t next_idx = (s->ring_count == 0u) ? 0u : (uint8_t)(((uint32_t)s->ring_head + 1u) % P0_REID_RING_CAP);
        p0_ring_sample_t *dst = &s->ring[next_idx];
        dst->ts_us          = pts;
        dst->probe_fid      = obs->probe_fid;
        dst->fused_sim_q15  = obs->a1a_vetoed
                            ? ((obs->a1a_sim_q15 > P0_REID_SIM_INVALID) ? obs->a1a_sim_q15 : (int16_t)0)
                            : obs->fused_sim_q15;
        dst->second_sim_q15 = obs->second_sim_q15;
        dst->fn_sim_q15     = obs->fn_sim_q15;
        dst->a1a_sim_q15    = obs->a1a_sim_q15;
        dst->top_person     = obs->a1a_vetoed ? (int8_t)-1 : obs->top_person;
        dst->prio_rank      = obs->a1a_vetoed ? P0_REID_RANK_NONE : obs->prio_rank;
        dst->a1a_checked    = obs->a1a_checked;
        dst->a1a_vetoed     = obs->a1a_vetoed;

        s->ring_head = next_idx;
        if (s->ring_count < (uint8_t)P0_REID_RING_CAP) s->ring_count++;
        if (s->total_valid_probes < 65535u) s->total_valid_probes++;
        s->last_probe_fid   = obs->probe_fid;
        s->last_torn        = 0u;
        s->last_a1a_vetoed  = obs->a1a_vetoed;
        s->probed_this_tick = 1u;
        if (obs->a1a_vetoed) {
            if (s->veto_streak < 255u) s->veto_streak++;
            out->out_flags |= P0_OUT_FLAG_A1A_VETO_SEEN;
        } else {
            s->veto_streak = 0u;
        }
    }
}

/* ============================================================================
 * 6. Master 5-Regime Multimodal Step Function
 * ============================================================================ */

P0_BODY_SEC(p0_reid_body_fsm_step) void p0_reid_body_fsm_step(
    p0_reid_body_ctx_t *ctx,
    const p0_tick_in_t *in,
    p0_tick_out_t      *out
) {
    if (!ctx || !in || !out) return;
    if (!ctx->inited) {
        p0_reid_body_fsm_init(ctx, (const p0_reid_cfg_t *)0, (const p0_body_cfg_t *)0);
    }

    p0b_zero_mem(out, sizeof(*out));
    out->active_gid          = -1;
    out->active_person       = -1;
    out->boost_gids[0]       = -1;
    out->boost_gids[1]       = -1;
    out->active_avg_sim_q15  = P0_REID_SIM_INVALID;
    out->challenger_avg_q15  = P0_REID_SIM_INVALID;
    out->active_body_sim_q15 = P0_REID_SIM_INVALID;
    out->active_prio_rank    = P0_REID_RANK_NONE;
    out->state               = ctx->state;
    out->modality_regime     = (uint8_t)P0_MOD_FACE_PRIMARY;

    const p0_reid_cfg_t *cfg = &ctx->cfg;
    uint32_t n = (in->faces != (const p0_face_obs_t *)0) ? (uint32_t)in->face_count : 0u;
    if (n > P0_REID_MAX_SLOTS) n = P0_REID_MAX_SLOTS;

    uint32_t nb = (ctx->body_cfg.enable && in->bodies != (const p0_body_obs_t *)0)
                ? (uint32_t)in->body_count : 0u;
    if (nb > P0_REID_MAX_SLOTS) nb = P0_REID_MAX_SLOTS;

    int cloth_ambig = 0;
    if (nb > 0u) {
        if ((in->tick_flags & P0_TICK_FLAG_HD_ZOOM_ACTIVE) != 0u &&
            ctx->body_cfg.min_body_lv_h_hd_zoom > 0u) {
            out->out_flags |= P0_OUT_FLAG_BODY_HD_ZOOM_GATE;
        }
        cloth_ambig = p0b_eval_cloth_ambig(ctx, in->bodies, nb, in->tick_flags, (int32_t *)0, (int16_t *)0, (int16_t *)0);
    }

    uint16_t lv_fw = (in->lv_frame_w > 0u) ? in->lv_frame_w : 1024u;
    uint16_t cv_fw = (in->cv_frame_w > 0u) ? in->cv_frame_w : 384u;
    int is_new_fid = (in->frame_id != ctx->last_frame_id) ? 1 : 0;
    ctx->last_frame_id = in->frame_id;

    /* Phase 1: Active GID generation_id recycling & 1-frame teleport guard */
    if (ctx->state == (uint8_t)P0_STATE_LOCKED && ctx->active_gid >= 0) {
        int32_t oi = p0b_find_obs_by_gid(in->faces, n, ctx->active_gid);
        if (oi >= 0) {
            const p0_face_obs_t *ao = &in->faces[oi];
            if (ctx->active_gen_valid && ao->gen16 != ctx->active_gen16) {
                int32_t si = p0b_find_slot_by_gid(ctx, ctx->active_gid);
                if (si >= 0) p0b_slot_clear(&ctx->slots[si]);
                p0b_drop_to_unlocked(ctx, 1);
                ctx->telem_gen_recycles++;
                out->out_flags |= P0_OUT_FLAG_GEN_RECYCLED;
            } else if (ctx->shadow.valid && ctx->shadow.coast_age == 0u) {
                int fresh_self_ok = (ao->has_probe && !ao->tear_flag && !ao->a1a_vetoed &&
                                     ao->top_person == ctx->active_person &&
                                     ao->fused_sim_q15 >= cfg->t_lock_q15) ? 1 : 0;
                if (!fresh_self_ok) {
                    int32_t last_cx = ((int32_t)ctx->shadow.cx_q2 + 2) >> 2;
                    int32_t last_cy = ((int32_t)ctx->shadow.cy_q2 + 2) >> 2;
                    int32_t max_wh  = p0b_max32((int32_t)ctx->shadow.ref_w, (int32_t)ctx->shadow.ref_h);
                    int32_t tp_lim  = p0b_max32(3 * max_wh, 115);
                    int32_t jump    = p0b_abs32((int32_t)ao->cv_cx - last_cx) +
                                      p0b_abs32((int32_t)ao->cv_cy - last_cy);
                    if (jump > tp_lim) {
                        int32_t si = p0b_find_slot_by_gid(ctx, ctx->active_gid);
                        if (si >= 0) p0b_slot_clear(&ctx->slots[si]);
                        p0b_drop_to_unlocked(ctx, 1);
                        ctx->telem_teleports++;
                        out->out_flags |= P0_OUT_FLAG_TELEPORT_REJ;
                    }
                }
            }
        }
    }

    /* Phase 2: Crossing proximity detection & correction window update */
    if (ctx->state == (uint8_t)P0_STATE_LOCKED || ctx->state == (uint8_t)P0_STATE_CONFLICT_PAUSE) {
        int32_t ref_gid = (ctx->active_gid >= 0) ? ctx->active_gid : ctx->last_vip_gid;
        int32_t v_cx = 0, v_cy = 0, v_w = 0, v_h = 0;
        int have_ref = 0;
        int32_t voi = p0b_find_obs_by_gid(in->faces, n, ref_gid);
        if (voi >= 0) {
            v_cx = (int32_t)in->faces[voi].cv_cx;
            v_cy = (int32_t)in->faces[voi].cv_cy;
            v_w  = p0b_max32((int32_t)in->faces[voi].cv_w, 16);
            v_h  = p0b_max32((int32_t)in->faces[voi].cv_h, 16);
            have_ref = 1;
        } else if (ctx->shadow.valid) {
            v_cx = ((int32_t)ctx->shadow.cx_q2 + 2) >> 2;
            v_cy = ((int32_t)ctx->shadow.cy_q2 + 2) >> 2;
            v_w  = p0b_max32((int32_t)ctx->shadow.ref_w, 16);
            v_h  = p0b_max32((int32_t)ctx->shadow.ref_h, 16);
            have_ref = 1;
        }
        if (have_ref) {
            for (uint32_t i = 0u; i < n; ++i) {
                int32_t og = in->faces[i].gid;
                if (og < 0 || og == ref_gid) continue;
                int32_t ow = p0b_max32((int32_t)in->faces[i].cv_w, 16);
                int32_t oh = p0b_max32((int32_t)in->faces[i].cv_h, 16);
                int32_t avg_w = (v_w + ow) >> 1;
                int32_t avg_h = (v_h + oh) >> 1;
                int32_t dx = p0b_abs32((int32_t)in->faces[i].cv_cx - v_cx);
                int32_t dy = p0b_abs32((int32_t)in->faces[i].cv_cy - v_cy);
                if (dx * 16 <= avg_w * (int32_t)cfg->cross_prox_q4 &&
                    dy * 16 <= avg_h * (int32_t)cfg->cross_prox_q4) {
                    if (!ctx->cross_window_active) {
                        ctx->cross_start_ts_us = in->now_us;
                        ctx->telem_cross_events++;
                    }
                    ctx->cross_window_active    = 1u;
                    ctx->cross_last_touch_ts_us = in->now_us;
                    ctx->cross_peer_gid         = og;
                    if ((uint32_t)og < P0_REID_MAX_GROUPS) {
                        ctx->cross_peer_mask |= (1u << (uint32_t)og);
                    }
                }
            }
        }
        if (ctx->cross_window_active) {
            uint64_t win_us = (uint64_t)cfg->cross_window_ms * UINT64_C(1000);
            if (in->now_us < ctx->cross_last_touch_ts_us ||
                (in->now_us - ctx->cross_last_touch_ts_us) > win_us) {
                p0b_clear_crossing(ctx);
            }
        }
    } else if (ctx->state == (uint8_t)P0_STATE_UNLOCKED) {
        p0b_clear_crossing(ctx);
    }

    /* Phase 3 & 4: Ingest observations & compute per-slot sliding averages */
    p0b_ingest_observations(ctx, in, n, lv_fw, cv_fw, out);

    p0_slot_eval_t evals[P0_REID_MAX_SLOTS];
    uint32_t eval_n = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        int32_t si = p0b_find_slot_by_gid(ctx, in->faces[i].gid);
        if (si < 0) continue;
        p0b_eval_slot_avg(ctx, &ctx->slots[si], si, (int32_t)i, in->now_us, &evals[eval_n]);
        eval_n++;
    }

    /* Phase 5: Camera PAN invalidation during shadow_coast / conflict_pause / back_hold */
    if (in->gyro_state == P0_GYRO_PAN) {
        if (ctx->state == (uint8_t)P0_STATE_COASTING || ctx->back_hold_active) {
            p0b_drop_to_unlocked(ctx, 1);
            ctx->telem_pan_resets++;
            out->out_flags |= P0_OUT_FLAG_PAN_RESET;
        } else if (ctx->state == (uint8_t)P0_STATE_CONFLICT_PAUSE) {
            p0b_shadow_clear(&ctx->shadow);
            ctx->telem_pan_resets++;
            out->out_flags |= P0_OUT_FLAG_PAN_RESET;
        }
    }

    /* Phase 6A: COASTING (face reacq first -> BODYNP side/back assist -> kinematic -> coast) */
    if (ctx->state == (uint8_t)P0_STATE_COASTING) {
        if (is_new_fid) p0b_shadow_predict_step(&ctx->shadow);
        int32_t pred_cx  = ((int32_t)ctx->shadow.cx_q2 + 2) >> 2;
        int32_t pred_cy  = ((int32_t)ctx->shadow.cy_q2 + 2) >> 2;
        int32_t ref_w    = p0b_max32((int32_t)ctx->shadow.ref_w, 16);
        int32_t ref_h    = p0b_max32((int32_t)ctx->shadow.ref_h, 16);
        int32_t max_dist = (ref_w * (int32_t)cfg->dist_mult_q4 + 8) >> 4;
        if (max_dist < 16) max_dist = 16;
        int64_t max_d2   = (int64_t)max_dist * (int64_t)max_dist;
        out->pred_cx     = (int16_t)pred_cx;
        out->pred_cy     = (int16_t)pred_cy;

        int32_t best_re = -1;
        int64_t best_re_d2 = INT64_MAX;
        for (uint32_t i = 0u; i < eval_n; ++i) {
            const p0_slot_eval_t *ev = &evals[i];
            const p0_face_obs_t  *fo = &in->faces[ev->obs_idx];
            int dual_high_conf = p0b_dual_strong_ok(cfg, ev);
            if (ev->vetoed || !ev->margin_ok || (!p0b_tier_samples_ok(ctx, ev) && !dual_high_conf)) continue;
            if (ev->person != ctx->active_person || ev->avg_sim_q15 < cfg->t_reacq_q15) continue;
            if (!dual_high_conf && p0b_shadow_is_quarantined(&ctx->shadow, ev->gid, ev->gen16)) continue;

            int64_t dx = (int64_t)fo->cv_cx - (int64_t)pred_cx;
            int64_t dy = (int64_t)fo->cv_cy - (int64_t)pred_cy;
            int64_t d2 = dx * dx + dy * dy;
            if ((dual_high_conf || d2 <= max_d2) &&
                (best_re < 0 || ev->avg_sim_q15 > evals[best_re].avg_sim_q15 ||
                 (ev->avg_sim_q15 == evals[best_re].avg_sim_q15 && d2 < best_re_d2))) {
                best_re    = (int32_t)i;
                best_re_d2 = d2;
            }
        }

        if (best_re >= 0) {
            ctx->telem_reacqs++;
            p0b_commit_lock(ctx, &evals[best_re], in->faces, n, 1, 0, is_new_fid, P0_OUT_FLAG_REACQUIRED, out);
            p0b_try_update_vip_tpl(ctx, &in->faces[evals[best_re].obs_idx], in, cloth_ambig, out);
            return;
        }

        /* BODYNP Multimodal Reacquisition / Back-Turned Hold while COASTING */
        if (nb > 0u && p0b_try_body_assist_or_hold(ctx, in, evals, eval_n, is_new_fid, cloth_ambig, 1, out)) {
            return;
        }

        if (cfg->allow_kin_reassoc && ctx->shadow.valid && ctx->shadow.coast_age <= 12u) {
            int32_t kin_gate = p0b_clamp32(((ref_w * 3) >> 2) + (int32_t)ctx->shadow.coast_age + 8, 20, 56);
            int32_t eff_kin  = p0b_min32(kin_gate, max_dist);
            int64_t kin_d2   = (int64_t)eff_kin * (int64_t)eff_kin;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                const p0_slot_eval_t *ev = &evals[i];
                const p0_face_obs_t  *fo = &in->faces[ev->obs_idx];
                if (ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE || ev->vetoed) continue;
                if (ev->fresh_n > 0u &&
                    (ev->person != ctx->active_person || ev->avg_sim_q15 < cfg->t_track_q15)) continue;
                if (p0b_shadow_is_quarantined(&ctx->shadow, ev->gid, ev->gen16)) continue;

                int scale_ok = ((int32_t)fo->cv_w * 3 >= ref_w * 2 - 4 &&
                                (int32_t)fo->cv_w * 2 <= ref_w * 3 + 6 &&
                                (int32_t)fo->cv_h * 3 >= ref_h * 2 - 4 &&
                                (int32_t)fo->cv_h * 2 <= ref_h * 3 + 6) ? 1 : 0;
                if (!scale_ok) continue;

                int64_t dx = (int64_t)fo->cv_cx - (int64_t)pred_cx;
                int64_t dy = (int64_t)fo->cv_cy - (int64_t)pred_cy;
                int64_t d2 = dx * dx + dy * dy;
                if (d2 <= kin_d2 && d2 < best_re_d2) {
                    best_re    = (int32_t)i;
                    best_re_d2 = d2;
                }
            }
            if (best_re >= 0) {
                ctx->telem_reacqs++;
                p0b_commit_lock(ctx, &evals[best_re], in->faces, n, 1, 0, is_new_fid,
                                P0_OUT_FLAG_REACQUIRED | P0_OUT_FLAG_KIN_UNVERIFIED, out);
                return;
            }
        }

        for (uint32_t i = 0u; i < eval_n; ++i) {
            const p0_slot_eval_t *ev = &evals[i];
            const p0_face_obs_t  *fo = &in->faces[ev->obs_idx];
            int64_t dx = (int64_t)fo->cv_cx - (int64_t)pred_cx;
            int64_t dy = (int64_t)fo->cv_cy - (int64_t)pred_cy;
            if (dx * dx + dy * dy > max_d2 && fo->gid >= 0 && (uint32_t)fo->gid < P0_REID_MAX_GROUPS) {
                int dual_pos_vip = (ev->person == ctx->active_person && p0b_dual_strong_ok(cfg, ev)) ? 1 : 0;
                if (!dual_pos_vip) {
                    uint32_t bit = (1u << (uint32_t)fo->gid);
                    ctx->shadow.bystander_mask     |= bit;
                    ctx->shadow.quar_gen16[fo->gid] = fo->gen16;
                    ctx->shadow.quar_valid_mask    |= bit;
                }
            }
        }

        if (is_new_fid) {
            if (ctx->shadow.coast_age < cfg->max_coast_frames) ctx->shadow.coast_age++;
            else p0b_drop_to_unlocked(ctx, 1);
        }
        if (ctx->state == (uint8_t)P0_STATE_COASTING) {
            out->state            = ctx->state;
            out->active_person    = ctx->active_person;
            out->active_prio_rank = ctx->active_prio_rank;
            out->out_flags       |= P0_OUT_FLAG_COASTING;
            return;
        }
    }

    /* Phase 6B: CONFLICT_PAUSE (Module A hardened: gen16 check, pre-filter quarantine, near_pred/2-probe gate) */
    if (ctx->state == (uint8_t)P0_STATE_CONFLICT_PAUSE) {
        int32_t orig_obs = p0b_find_obs_by_gid(in->faces, n, ctx->last_vip_gid);
        int orig_obs_valid = (orig_obs >= 0 &&
                              (!ctx->active_gen_valid ||
                               in->faces[orig_obs].gen16 == ctx->active_gen16)) ? 1 : 0;
        if (is_new_fid && ctx->shadow.valid) {
            if (orig_obs_valid) {
                const p0_face_obs_t *lo = &in->faces[orig_obs];
                p0b_shadow_anchor_xy(&ctx->shadow, lo->cv_cx, lo->cv_cy, lo->cv_w, lo->cv_h,
                                     lo->gid, in->faces, n, ctx->cross_peer_mask, 1, 1);
            } else {
                p0b_shadow_predict_step(&ctx->shadow);
            }
        }
        int shadow_ok = ctx->shadow.valid ? 1 : 0;
        int32_t pred_cx = 0, pred_cy = 0;
        int64_t max_d2 = 0;
        if (shadow_ok) {
            pred_cx = ((int32_t)ctx->shadow.cx_q2 + 2) >> 2;
            pred_cy = ((int32_t)ctx->shadow.cy_q2 + 2) >> 2;
            int32_t ref_w = p0b_max32((int32_t)ctx->shadow.ref_w, 16);
            int32_t max_dist = (ref_w * (int32_t)cfg->dist_mult_q4 + 8) >> 4;
            if (max_dist < 16) max_dist = 16;
            max_d2 = (int64_t)max_dist * (int64_t)max_dist;
            out->pred_cx = (int16_t)pred_cx;
            out->pred_cy = (int16_t)pred_cy;
        }

        uint64_t pmax_us = (uint64_t)cfg->conflict_pause_max_ms * UINT64_C(1000);
        if (in->now_us < ctx->conflict_start_ts_us || (in->now_us - ctx->conflict_start_ts_us) > pmax_us) {
            p0b_drop_to_unlocked(ctx, 1);
        } else {
            int32_t loi_ev = -1;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                if (evals[i].gid == ctx->last_vip_gid &&
                    (!ctx->active_gen_valid || evals[i].gen16 == ctx->active_gen16)) {
                    loi_ev = (int32_t)i;
                    break;
                }
            }
            int orig_healthy = (loi_ev >= 0 && !evals[loi_ev].vetoed &&
                                evals[loi_ev].fresh_n > 0u &&
                                evals[loi_ev].avg_sim_q15 >= cfg->t_track_q15) ? 1 : 0;

            int32_t c1 = -1, c2 = -1;
            int c1_is_orig = 0, c1_is_quar = 0, c1_near_pred = 0, c1_recycled = 0;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                const p0_slot_eval_t *ev = &evals[i];
                const p0_face_obs_t  *fo = &in->faces[ev->obs_idx];
                if (ev->vetoed || !ev->margin_ok || ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE) continue;
                if (ev->person != ctx->active_person) continue;

                int is_orig = ((int32_t)i == loi_ev) ? 1 : 0;
                int recycled = (!is_orig && ev->gid == ctx->last_vip_gid) ? 1 : 0;
                int is_quar = (!is_orig && p0b_shadow_is_quarantined(&ctx->shadow, ev->gid, ev->gen16)) ? 1 : 0;
                int dual_strong = p0b_dual_strong_ok(cfg, ev);
                int near_pred = 0;
                if (shadow_ok) {
                    int64_t dx = (int64_t)fo->cv_cx - (int64_t)pred_cx;
                    int64_t dy = (int64_t)fo->cv_cy - (int64_t)pred_cy;
                    if (dx * dx + dy * dy <= max_d2) near_pred = 1;
                }

                if (is_orig) {
                    if (ev->avg_sim_q15 < cfg->t_reacq_q15) continue;
                } else if (is_quar) {
                    if (!dual_strong || ev->avg_sim_q15 < cfg->t_lock_q15) continue;
                } else if (near_pred) {
                    if (ev->avg_sim_q15 < cfg->t_reacq_q15) continue;
                } else {
                    if (ev->avg_sim_q15 < cfg->t_lock_q15) continue;
                }

                if (c1 < 0 || ev->avg_sim_q15 > evals[c1].avg_sim_q15) {
                    c2 = c1; c1 = (int32_t)i;
                    c1_is_orig = is_orig; c1_is_quar = is_quar;
                    c1_near_pred = near_pred; c1_recycled = recycled;
                } else if (c2 < 0 || ev->avg_sim_q15 > evals[c2].avg_sim_q15) {
                    c2 = (int32_t)i;
                }
            }
            if (c1 >= 0) {
                ctx->conflict_miss_streak = 0u;
                int still_ambig = (c2 >= 0 &&
                                   ((int32_t)evals[c1].avg_sim_q15 - (int32_t)evals[c2].avg_sim_q15) < (int32_t)cfg->margin_q15 &&
                                   !p0b_a1a_separates(cfg, &evals[c1], &evals[c2])) ? 1 : 0;
                if (!still_ambig && (p0b_tier_samples_ok(ctx, &evals[c1]) || p0b_dual_strong_ok(cfg, &evals[c1]))) {
                    int swapped = c1_is_orig ? 0 : 1;
                    int swap_allowed = 1;
                    if (swapped) {
                        uint8_t req_sw = 1u;
                        if (orig_healthy) {
                            const p0_slot_eval_t *le = &evals[loi_ev];
                            int32_t diff = (int32_t)evals[c1].avg_sim_q15 - (int32_t)le->avg_sim_q15;
                            if (!ctx->cross_window_active || diff <= (int32_t)cfg->delta_swap_q15) {
                                swap_allowed = 0;
                            } else {
                                req_sw = cfg->swap_confirm_frames;
                                if (evals[c1].size_tier == (uint8_t)P0_TIER_1_SMALL && req_sw < 2u) req_sw = 2u;
                            }
                        } else {
                            if (c1_is_quar) {
                                req_sw = (cfg->swap_confirm_frames >= 2u) ? cfg->swap_confirm_frames : 2u;
                            } else if (!c1_near_pred) {
                                req_sw = (cfg->cold_confirm_frames >= 2u) ? cfg->cold_confirm_frames : 2u;
                            } else if (c1_recycled || evals[c1].size_tier == (uint8_t)P0_TIER_1_SMALL) {
                                req_sw = 2u;
                            } else {
                                req_sw = 1u;
                            }
                        }
                        if (swap_allowed) {
                            if (ctx->pend_gid != evals[c1].gid || ctx->pend_person != evals[c1].person) {
                                ctx->pend_gid    = evals[c1].gid;
                                ctx->pend_person = evals[c1].person;
                                ctx->pend_streak = evals[c1].probed_now ? 1u : 0u;
                            } else if (evals[c1].probed_now && ctx->pend_streak < 255u) {
                                ctx->pend_streak++;
                            }
                            if (ctx->pend_streak > evals[c1].fresh_n) {
                                ctx->pend_streak = evals[c1].fresh_n;
                            }
                            if (ctx->pend_streak < req_sw) swap_allowed = 0;
                        }
                    }
                    if (swap_allowed) {
                        uint32_t fl = P0_OUT_FLAG_REACQUIRED | (swapped ? P0_OUT_FLAG_SWAPPED : 0u);
                        ctx->telem_reacqs++;
                        if (swapped) ctx->telem_swaps++;
                        p0b_commit_lock(ctx, &evals[c1], in->faces, n, 1, !swapped, is_new_fid, fl, out);
                        p0b_try_update_vip_tpl(ctx, &in->faces[evals[c1].obs_idx], in, cloth_ambig, out);
                        return;
                    }
                    if (!ctx->cross_window_active && orig_healthy) {
                        ctx->telem_reacqs++;
                        p0b_commit_lock(ctx, &evals[loi_ev], in->faces, n, 1, 1, is_new_fid, P0_OUT_FLAG_REACQUIRED, out);
                        return;
                    }
                }
                /* If face alone is still ambiguous, BODYNP can disambiguate ONLY if !cloth_ambig */
                if (nb > 0u && p0b_try_body_assist_or_hold(ctx, in, evals, eval_n, is_new_fid, cloth_ambig, 0, out)) {
                    return;
                }
                out->state               = ctx->state;
                out->active_person       = ctx->active_person;
                out->active_prio_rank    = ctx->active_prio_rank;
                out->active_avg_sim_q15  = evals[c1].avg_sim_q15;
                out->challenger_avg_q15  = (c2 >= 0) ? evals[c2].avg_sim_q15 : P0_REID_SIM_INVALID;
                out->out_flags          |= P0_OUT_FLAG_CONFLICT_PAUSE | P0_OUT_FLAG_SCHED_BOOST;
                out->boost_gids[0]       = evals[c1].gid;
                out->boost_gids[1]       = (c2 >= 0) ? evals[c2].gid : -1;
                if (ctx->cross_window_active) out->out_flags |= P0_OUT_FLAG_CROSS_WINDOW;
                return;
            }

            /* No face >= t_reacq yet during CONFLICT_PAUSE (Cat-B emerging / overlap):
             * allow BODYNP side-fused assist if clothing is unambiguous! */
            if (nb > 0u && p0b_try_body_assist_or_hold(ctx, in, evals, eval_n, is_new_fid, cloth_ambig, 1, out)) {
                return;
            }

            if (!orig_obs_valid && ctx->shadow.valid) {
                ctx->state            = (uint8_t)P0_STATE_COASTING;
                ctx->shadow.coast_age = 1u;
                out->state            = ctx->state;
                out->active_person    = ctx->active_person;
                out->active_prio_rank = ctx->active_prio_rank;
                out->out_flags       |= P0_OUT_FLAG_COASTING;
                return;
            }
            if (is_new_fid) ctx->conflict_miss_streak++;
            if (ctx->conflict_miss_streak >= cfg->revoke_rej_streak) {
                p0b_drop_to_unlocked(ctx, 1);
            } else {
                out->state            = ctx->state;
                out->active_person    = ctx->active_person;
                out->active_prio_rank = ctx->active_prio_rank;
                out->out_flags       |= P0_OUT_FLAG_CONFLICT_PAUSE;
                return;
            }
        }
    }

    /* Phase 6C: LOCKED (includes Face Primary, Face Re-Confirmation from Body Hold, & Back-Turned Hold) */
    if (ctx->state == (uint8_t)P0_STATE_LOCKED) {
        int32_t act_ei = -1;
        for (uint32_t i = 0u; i < eval_n; ++i) {
            if (evals[i].gid == ctx->active_gid) { act_ei = (int32_t)i; break; }
        }
        if (act_ei < 0) {
            /* VIP face vanished! Try short-term BODYNP back-turned hold (<= 2.5 s) before COASTING! */
            if (nb > 0u && p0b_try_body_assist_or_hold(ctx, in, evals, eval_n, is_new_fid, cloth_ambig, 1, out)) {
                return;
            }
            ctx->active_gid       = -1;
            ctx->active_gen_valid = 0u;
            ctx->kin_unverified   = 0u;
            p0b_clear_pending(ctx);
            p0b_clear_body_hold(ctx);
            if (ctx->shadow.valid) {
                ctx->state            = (uint8_t)P0_STATE_COASTING;
                ctx->shadow.coast_age = 1u;
                p0b_shadow_record_bystanders(&ctx->shadow, in->faces, n, ctx->last_vip_gid,
                                             ctx->cross_peer_mask, 0);
                if (is_new_fid) p0b_shadow_predict_step(&ctx->shadow);
                out->pred_cx          = (int16_t)(((int32_t)ctx->shadow.cx_q2 + 2) >> 2);
                out->pred_cy          = (int16_t)(((int32_t)ctx->shadow.cy_q2 + 2) >> 2);
                out->state            = ctx->state;
                out->active_person    = ctx->active_person;
                out->active_prio_rank = ctx->active_prio_rank;
                out->out_flags       |= P0_OUT_FLAG_COASTING;
                return;
            }
            p0b_drop_to_unlocked(ctx, 1);
        } else {
            const p0_slot_eval_t *ae = &evals[act_ei];
            const p0_face_obs_t  *ao = &in->faces[ae->obs_idx];
            int16_t act_avg = (ae->fresh_n > 0u) ? ae->avg_sim_q15 : ctx->last_active_avg_q15;
            if (ae->fresh_n > 0u) ctx->last_active_avg_q15 = ae->avg_sim_q15;

            /* Track 5 Tier-1 / Tier-2 Gate while locked via motion-only kinematic reassoc:
             *   - Tier 1: Keep tracking active_gid, withhold blue_box_authorized = 0,
             *             0 gallery/torso updates, and 100% emit SCHED_BOOST (boost_gids[0] = active_gid).
             *   - Tier 2: Recover blue_box_authorized = 1 within 1 valid dual-model probe cycle.
             *   - Impostor probe: immediately revoke (0 false blue boxes). */
            if (ctx->kin_unverified != 0u) {
                if (ae->probed_now) {
                    int dual_ok = (!ae->vetoed && !ao->a1a_vetoed && ae->margin_ok &&
                                   ae->size_tier != (uint8_t)P0_TIER_0_DEGENERATE &&
                                   ae->person == ctx->active_person &&
                                   ao->a1a_checked != 0u &&
                                   ao->fn_sim_q15 >= cfg->t_reacq_q15 &&
                                   ao->a1a_sim_q15 >= cfg->t_reacq_q15 &&
                                   ae->avg_sim_q15 >= cfg->t_reacq_q15) ? 1 : 0;
                    if (dual_ok) {
                        ctx->kin_unverified         = 0u;
                        ctx->active_rej_streak      = 0u;
                        ctx->active_deep_rej_streak = 0u;
                        p0b_shadow_anchor_xy(&ctx->shadow, ao->cv_cx, ao->cv_cy, ao->cv_w, ao->cv_h,
                                             ao->gid, in->faces, n, ctx->cross_peer_mask, 1, is_new_fid);
                        out->state               = ctx->state;
                        out->active_gid          = ctx->active_gid;
                        out->active_person       = ctx->active_person;
                        out->active_prio_rank    = ctx->active_prio_rank;
                        out->active_avg_sim_q15  = ae->avg_sim_q15;
                        out->active_size_tier    = ae->size_tier;
                        out->blue_box_authorized = 1u;
                        out->modality_regime     = (uint8_t)P0_MOD_FACE_PRIMARY;
                        out->out_flags          |= P0_OUT_FLAG_REACQUIRED;
                        ctx->last_regime         = out->modality_regime;
                        p0b_try_update_vip_tpl(ctx, ao, in, cloth_ambig, out);
                        if (ctx->cross_window_active) {
                            out->out_flags    |= P0_OUT_FLAG_CROSS_WINDOW | P0_OUT_FLAG_SCHED_BOOST;
                            out->boost_gids[0] = ctx->active_gid;
                            out->boost_gids[1] = ctx->cross_peer_gid;
                        }
                        return;
                    }
                    int kin_rej = (ao->a1a_vetoed != 0u ||
                                   p0b_obs_is_graded_deep_neg(cfg, ao) ||
                                   (ao->top_person >= 0 && ao->top_person != ctx->active_person &&
                                    ao->fused_sim_q15 >= cfg->t_track_q15) ||
                                   (ao->a1a_checked != 0u &&
                                    (ao->fn_sim_q15 < cfg->t_track_q15 ||
                                     ao->a1a_sim_q15 < cfg->t_track_q15))) ? 1 : 0;
                    if (kin_rej) {
                        p0b_slot_clear(&ctx->slots[ae->slot_idx]);
                        p0b_drop_to_unlocked(ctx, 1);
                        ctx->telem_revokes++;
                        out->state               = ctx->state;
                        out->active_gid          = -1;
                        out->active_person       = -1;
                        out->active_prio_rank    = P0_REID_RANK_NONE;
                        out->blue_box_authorized = 0u;
                        out->out_flags          |= P0_OUT_FLAG_REVOKED;
                        return;
                    }
                }
                p0b_shadow_anchor_xy(&ctx->shadow, ao->cv_cx, ao->cv_cy, ao->cv_w, ao->cv_h,
                                     ao->gid, in->faces, n, ctx->cross_peer_mask, 1, is_new_fid);
                out->state               = ctx->state;
                out->active_gid          = ctx->active_gid;
                out->active_person       = ctx->active_person;
                out->active_prio_rank    = ctx->active_prio_rank;
                out->active_avg_sim_q15  = act_avg;
                out->active_size_tier    = ae->size_tier;
                out->blue_box_authorized = 0u;
                out->modality_regime     = (uint8_t)P0_MOD_FACE_PRIMARY;
                out->out_flags          |= P0_OUT_FLAG_SCHED_BOOST | P0_OUT_FLAG_KIN_UNVERIFIED;
                out->boost_gids[0]       = ctx->active_gid;
                ctx->last_regime         = out->modality_regime;
                if (ctx->cross_window_active) {
                    out->out_flags    |= P0_OUT_FLAG_CROSS_WINDOW;
                    out->boost_gids[1] = ctx->cross_peer_gid;
                }
                return;
            }

            /* Re-confirmation check if we were in BACK_BODY_HOLD or SIDE_FUSED */
            if (ctx->back_hold_active || ctx->body_assist_active) {
                if (ae->probed_now && !ae->vetoed && ae->person == ctx->active_person &&
                    ae->avg_sim_q15 >= cfg->t_reacq_q15) {
                    /* Face re-confirmed VIP! Seamlessly return to FACE_PRIMARY */
                    p0b_commit_lock(ctx, ae, in->faces, n, 1, 1, is_new_fid, 0u, out);
                    p0b_try_update_vip_tpl(ctx, ao, in, cloth_ambig, out);
                    return;
                }
                if (ae->probed_now && p0b_cand_face_hard_reject(ctx, ao, ae->size_tier)) {
                    if (ao->a1a_vetoed || ++ctx->body_face_reject_streak >= ctx->body_cfg.face_veto_streak) {
                        p0b_slot_clear(&ctx->slots[ae->slot_idx]);
                        p0b_drop_to_unlocked(ctx, 1);
                        ctx->telem_revokes++;
                        ctx->telem_body_face_veto_revokes++;
                        out->out_flags |= P0_OUT_FLAG_FACE_VETO_REVOKE | P0_OUT_FLAG_REVOKED;
                        goto phase_unlocked;
                    }
                }
            }

            if (ae->probed_now) {
                int switched_other = (ao->top_person >= 0 && ao->top_person != ctx->active_person &&
                                      !ao->a1a_vetoed && ao->fused_sim_q15 >= cfg->t_lock_q15) ? 1 : 0;
                int a1a_confirmed = (ao->a1a_checked != 0u && !ao->a1a_vetoed &&
                                     ao->a1a_sim_q15 >= cfg->t_track_q15) ? 1 : 0;
                int fn_confirmed  = (!ao->a1a_vetoed && ao->top_person == ctx->active_person &&
                                     ao->fn_sim_q15 >= cfg->t_track_q15) ? 1 : 0;
                int single_model_supports = (a1a_confirmed || fn_confirmed) ? 1 : 0;
                int probe_id_ok   = ((ao->top_person == ctx->active_person && ae->margin_ok) ||
                                     a1a_confirmed) ? 1 : 0;
                int32_t raw_s = ao->a1a_vetoed
                              ? ((ao->a1a_sim_q15 > P0_REID_SIM_INVALID) ? (int32_t)ao->a1a_sim_q15 : 0)
                              : (int32_t)ao->fused_sim_q15;
                int32_t deep_floor = (int32_t)cfg->t_track_q15 - 2621;
                int is_deep_neg = (!single_model_supports &&
                                   (p0b_obs_is_graded_deep_neg(cfg, ao) || raw_s < deep_floor || switched_other)) ? 1 : 0;
                if (is_deep_neg) {
                    if (ctx->active_deep_rej_streak < 255u) ctx->active_deep_rej_streak++;
                } else {
                    ctx->active_deep_rej_streak = 0u;
                }
                if (ctx->active_deep_rej_streak >= 2u) {
                    ctx->active_rej_streak = cfg->revoke_rej_streak;
                } else if (!ae->vetoed && !switched_other && probe_id_ok && act_avg >= cfg->t_track_q15) {
                    ctx->active_rej_streak = 0u;
                } else if (ctx->active_rej_streak < 255u) {
                    ctx->active_rej_streak++;
                }
            }

            /* 1) Strictly higher-priority VIP preemption */
            int32_t best_hp = -1;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                if ((int32_t)i == act_ei) continue;
                const p0_slot_eval_t *ev = &evals[i];
                if (ev->vetoed || !ev->margin_ok || !p0b_tier_samples_ok(ctx, ev)) continue;
                if (ev->person < 0 || ev->prio_rank >= ctx->active_prio_rank) continue;
                int16_t thr = (int16_t)(cfg->t_lock_q15 +
                    ((ev->size_tier == (uint8_t)P0_TIER_1_SMALL) ? cfg->small_face_extra_q15 : 0));
                if (ev->avg_sim_q15 < thr) continue;
                if (best_hp < 0 || p0b_better_cand(cfg, ev, &evals[best_hp])) best_hp = (int32_t)i;
            }
            if (best_hp >= 0) {
                const p0_slot_eval_t *he = &evals[best_hp];
                if (he->probed_now || ctx->pend_gid != he->gid) {
                    if (ctx->pend_gid == he->gid && ctx->pend_person == he->person) {
                        if (he->probed_now && ctx->pend_streak < 255u) ctx->pend_streak++;
                    } else {
                        ctx->pend_gid       = he->gid;
                        ctx->pend_person    = he->person;
                        ctx->pend_prio_rank = he->prio_rank;
                        ctx->pend_streak    = 1u;
                    }
                    ctx->pend_miss = 0u;
                }
                uint8_t req_hp = cfg->swap_confirm_frames;
                if (he->size_tier == (uint8_t)P0_TIER_1_SMALL && req_hp < 2u) req_hp = 2u;
                if (ctx->pend_gid == he->gid && ctx->pend_streak >= req_hp) {
                    p0b_clear_crossing(ctx);
                    ctx->telem_swaps++;
                    p0b_commit_lock(ctx, he, in->faces, n, 0, 0, is_new_fid, P0_OUT_FLAG_SWAPPED, out);
                    p0b_try_update_vip_tpl(ctx, &in->faces[he->obs_idx], in, cloth_ambig, out);
                    return;
                }
            }

            /* 2) Same-identity challenger */
            int32_t best_ch = -1;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                if ((int32_t)i == act_ei) continue;
                const p0_slot_eval_t *ev = &evals[i];
                if (ev->vetoed || !ev->margin_ok || ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE) continue;
                if (ev->person != ctx->active_person || ev->fresh_n == 0u) continue;
                if (best_ch < 0 || ev->avg_sim_q15 > evals[best_ch].avg_sim_q15) best_ch = (int32_t)i;
            }
            if (best_ch >= 0) {
                const p0_slot_eval_t *ce = &evals[best_ch];
                out->challenger_avg_q15  = ce->avg_sim_q15;
                int32_t ch_avg = (int32_t)ce->avg_sim_q15;
                int32_t a_avg  = (int32_t)act_avg;

                if (ctx->cross_window_active) {
                    const p0_face_slot_t *cs = &ctx->slots[ce->slot_idx];
                    int ch_post_cross = (cs->ring_count > 0u &&
                                         cs->ring[cs->ring_head].ts_us >= ctx->cross_start_ts_us) ? 1 : 0;
                    int32_t floor_q15 = (int32_t)cfg->t_reacq_q15 +
                        ((ce->size_tier == (uint8_t)P0_TIER_1_SMALL) ? (int32_t)cfg->small_face_extra_q15 : 0);
                    int swap_cond = (ch_post_cross && p0b_tier_samples_ok(ctx, ce) &&
                                     ch_avg > floor_q15 &&
                                     (ae->vetoed || ch_avg > a_avg + (int32_t)cfg->delta_swap_q15)) ? 1 : 0;
                    if (swap_cond) {
                        if (ctx->pend_gid != ce->gid || ctx->pend_person != ce->person) {
                            ctx->pend_gid = ce->gid; ctx->pend_person = ce->person;
                            ctx->pend_prio_rank = ce->prio_rank; ctx->pend_streak = 1u; ctx->pend_miss = 0u;
                        } else if (ce->probed_now && ctx->pend_streak < 255u) {
                            ctx->pend_streak++; ctx->pend_miss = 0u;
                        }
                        uint8_t req_sw = cfg->swap_confirm_frames;
                        if (ce->size_tier == (uint8_t)P0_TIER_1_SMALL && req_sw < 2u) req_sw = 2u;
                        if (ctx->pend_gid == ce->gid && ctx->pend_streak >= req_sw) {
                            ctx->telem_swaps++;
                            p0b_commit_lock(ctx, ce, in->faces, n, 1, 0, is_new_fid, P0_OUT_FLAG_SWAPPED, out);
                            return;
                        }
                    } else if (ch_post_cross &&
                               ch_avg >= (int32_t)cfg->t_reacq_q15 && a_avg >= (int32_t)cfg->t_reacq_q15 &&
                               p0b_abs32(ch_avg - a_avg) < (int32_t)cfg->margin_q15 &&
                               !p0b_a1a_separates(cfg, ae, ce)) {
                        p0b_enter_conflict_pause(ctx, ae, ce, in->now_us, cloth_ambig, out);
                        return;
                    } else if (ce->probed_now && ctx->pend_gid == ce->gid) {
                        p0b_clear_pending(ctx);
                    }
                } else {
                    uint8_t sust_n = (cfg->avg_window >= 2u) ? 2u : 1u;
                    int act_healthy = (!ae->vetoed && a_avg >= (int32_t)cfg->t_track_q15) ? 1 : 0;
                    int32_t nc_delta = (int32_t)cfg->delta_swap_q15 + (act_healthy ? 1638 : 0);
                    int32_t nc_floor = (int32_t)cfg->t_lock_q15 +
                        ((ce->size_tier == (uint8_t)P0_TIER_1_SMALL) ? (int32_t)cfg->small_face_extra_q15 : 0);
                    int nc_swap_cond = (p0b_tier_samples_ok(ctx, ce) && ce->fresh_n >= sust_n &&
                                        ch_avg > nc_floor &&
                                        (ae->vetoed || ch_avg > a_avg + nc_delta)) ? 1 : 0;
                    if (nc_swap_cond) {
                        if (ctx->pend_gid != ce->gid || ctx->pend_person != ce->person) {
                            ctx->pend_gid = ce->gid; ctx->pend_person = ce->person;
                            ctx->pend_prio_rank = ce->prio_rank; ctx->pend_streak = 1u; ctx->pend_miss = 0u;
                        } else if (ce->probed_now && ctx->pend_streak < 255u) {
                            ctx->pend_streak++; ctx->pend_miss = 0u;
                        }
                        uint8_t req_sw = cfg->swap_confirm_frames;
                        if (ce->size_tier == (uint8_t)P0_TIER_1_SMALL && req_sw < 2u) req_sw = 2u;
                        if (ctx->pend_gid == ce->gid && ctx->pend_streak >= req_sw) {
                            ctx->telem_swaps++;
                            p0b_commit_lock(ctx, ce, in->faces, n, 1, 0, is_new_fid, P0_OUT_FLAG_SWAPPED, out);
                            return;
                        }
                    } else if (ae->fresh_n >= sust_n && ce->fresh_n >= sust_n &&
                               ctx->slots[ce->slot_idx].total_valid_probes >= 2u &&
                               ch_avg >= (int32_t)cfg->t_lock_q15 && a_avg >= (int32_t)cfg->t_lock_q15 &&
                               p0b_abs32(ch_avg - a_avg) < (int32_t)cfg->margin_q15 &&
                               !p0b_a1a_separates(cfg, ae, ce)) {
                        p0b_enter_conflict_pause(ctx, ae, ce, in->now_us, cloth_ambig, out);
                        return;
                    } else if (ce->probed_now && ctx->pend_gid == ce->gid) {
                        p0b_clear_pending(ctx);
                    }
                }
            }

            /* 3) Graded immediate auth pause on active GID deep-negative */
            int strong_ch_ready   = (best_ch >= 0 && evals[best_ch].avg_sim_q15 >= cfg->t_lock_q15) ? 1 : 0;
            int hard_multi_plunge = (n >= 2u && p0b_obs_is_graded_deep_neg(cfg, ao) && act_avg < 4915) ? 1 : 0;
            if (ae->probed_now && ctx->active_deep_rej_streak >= 1u && act_avg < cfg->t_track_q15 &&
                (ctx->cross_window_active || strong_ch_ready || hard_multi_plunge)) {
                /* Before pausing during crossing face collapse (Cat-B), check if BODYNP cleanly confirms VIP
                 * (e.g. head turned away / occluded face while torso is unmistakably VIP & !cloth_ambig)! */
                if (nb > 0u && !ao->a1a_vetoed &&
                    p0b_try_body_assist_or_hold(ctx, in, evals, eval_n, is_new_fid, cloth_ambig, 1, out)) {
                    return;
                }
                p0_slot_eval_t dummy_ce;
                p0b_zero_mem(&dummy_ce, sizeof(dummy_ce));
                dummy_ce.gid         = (best_ch >= 0) ? evals[best_ch].gid : ctx->cross_peer_gid;
                dummy_ce.avg_sim_q15 = (best_ch >= 0) ? evals[best_ch].avg_sim_q15 : P0_REID_SIM_INVALID;
                p0b_enter_conflict_pause(ctx, ae, &dummy_ce, in->now_us, cloth_ambig, out);
                return;
            }

            /* 4) Revoke active VIP after revoke_rej_streak consecutive failures */
            if (ctx->active_rej_streak >= cfg->revoke_rej_streak) {
                /* If face merely dipped due to back-turn (not A1A-vetoed!), try timed BODYNP hold first */
                if (nb > 0u && !ao->a1a_vetoed &&
                    p0b_try_body_assist_or_hold(ctx, in, evals, eval_n, is_new_fid, cloth_ambig, 1, out)) {
                    return;
                }
                p0b_slot_clear(&ctx->slots[ae->slot_idx]);
                p0b_drop_to_unlocked(ctx, 1);
                ctx->telem_revokes++;
                out->out_flags |= P0_OUT_FLAG_REVOKED;
            } else {
                p0b_shadow_anchor_xy(&ctx->shadow, ao->cv_cx, ao->cv_cy, ao->cv_w, ao->cv_h,
                                     ao->gid, in->faces, n, ctx->cross_peer_mask, 1, is_new_fid);
                out->state               = ctx->state;
                out->active_gid          = ctx->active_gid;
                out->active_person       = ctx->active_person;
                out->active_prio_rank    = ctx->active_prio_rank;
                out->active_avg_sim_q15  = act_avg;
                out->active_size_tier    = ae->size_tier;
                out->blue_box_authorized = 1u;
                out->modality_regime     = (uint8_t)P0_MOD_FACE_PRIMARY;
                p0b_try_update_vip_tpl(ctx, ao, in, cloth_ambig, out);
                if (ctx->cross_window_active) {
                    out->out_flags    |= P0_OUT_FLAG_CROSS_WINDOW | P0_OUT_FLAG_SCHED_BOOST;
                    out->boost_gids[0] = ctx->active_gid;
                    out->boost_gids[1] = ctx->cross_peer_gid;
                }
                return;
            }
        }
    }

phase_unlocked:
    /* Phase 6D: UNLOCKED (Cold lock strictly requires face — BODYNP never cold-locks!) */
    if (ctx->state == (uint8_t)P0_STATE_UNLOCKED) {
        uint32_t elig_vis = 0u, fresh_vis = 0u, uncached_n = 0u;
        int32_t uncached[2] = { -1, -1 };
        for (uint32_t i = 0u; i < eval_n; ++i) {
            if (evals[i].size_tier == (uint8_t)P0_TIER_0_DEGENERATE) continue;
            elig_vis++;
            if (evals[i].fresh_n > 0u) fresh_vis++;
            else if (uncached_n < 2u) uncached[uncached_n++] = evals[i].gid;
        }
        uint32_t need_cold = (elig_vis < (uint32_t)cfg->cold_sweep_cap) ? elig_vis : (uint32_t)cfg->cold_sweep_cap;
        if (elig_vis >= 2u && fresh_vis < need_cold) {
            out->state         = ctx->state;
            out->out_flags    |= P0_OUT_FLAG_COLD_SWEEP_HOLD | P0_OUT_FLAG_SCHED_BOOST;
            out->boost_gids[0] = uncached[0];
            out->boost_gids[1] = uncached[1];
            return;
        }

        int any_conflict = 0;
        int32_t conf_g0 = -1, conf_g1 = -1;
        for (uint32_t i = 0u; i < eval_n; ++i) {
            if (evals[i].vetoed || !evals[i].margin_ok || evals[i].person < 0) continue;
            if (evals[i].size_tier == (uint8_t)P0_TIER_0_DEGENERATE) continue;
            int16_t thr_i = (int16_t)(cfg->t_lock_q15 +
                ((evals[i].size_tier == (uint8_t)P0_TIER_1_SMALL) ? cfg->small_face_extra_q15 : 0));
            if (evals[i].avg_sim_q15 < thr_i) continue;

            int32_t p = evals[i].person, c1 = -1, c2 = -1;
            for (uint32_t j = 0u; j < eval_n; ++j) {
                if (evals[j].vetoed || !evals[j].margin_ok || evals[j].person != p) continue;
                if (evals[j].size_tier == (uint8_t)P0_TIER_0_DEGENERATE) continue;
                int16_t thr_j = (int16_t)(cfg->t_lock_q15 +
                    ((evals[j].size_tier == (uint8_t)P0_TIER_1_SMALL) ? cfg->small_face_extra_q15 : 0));
                if (evals[j].avg_sim_q15 < thr_j) continue;
                if (c1 < 0 || evals[j].avg_sim_q15 > evals[c1].avg_sim_q15) { c2 = c1; c1 = (int32_t)j; }
                else if (c2 < 0 || evals[j].avg_sim_q15 > evals[c2].avg_sim_q15) { c2 = (int32_t)j; }
            }
            if (c1 >= 0 && c2 >= 0) {
                int32_t df = (int32_t)evals[c1].avg_sim_q15 - (int32_t)evals[c2].avg_sim_q15;
                if (df < (int32_t)cfg->margin_q15 && !p0b_a1a_separates(cfg, &evals[c1], &evals[c2])) {
                    for (uint32_t j = 0u; j < eval_n; ++j) {
                        if (evals[j].person == p) evals[j].conflicted = 1u;
                    }
                    any_conflict = 1; conf_g0 = evals[c1].gid; conf_g1 = evals[c2].gid;
                } else {
                    for (uint32_t j = 0u; j < eval_n; ++j) {
                        if (evals[j].person == p && (int32_t)j != c1) evals[j].conflicted = 1u;
                    }
                }
            }
        }

        int32_t best = -1;
        for (uint32_t i = 0u; i < eval_n; ++i) {
            const p0_slot_eval_t *ev = &evals[i];
            if (ev->conflicted || ev->vetoed || !ev->margin_ok || ev->person < 0) continue;
            if (!p0b_tier_samples_ok(ctx, ev) && !p0b_dual_strong_ok(cfg, ev)) continue;
            int16_t thr = (int16_t)(cfg->t_lock_q15 +
                ((ev->size_tier == (uint8_t)P0_TIER_1_SMALL) ? cfg->small_face_extra_q15 : 0));
            if (ev->avg_sim_q15 < thr) continue;
            if (best < 0 || p0b_better_cand(cfg, ev, &evals[best])) best = (int32_t)i;
        }

        if (best >= 0) {
            const p0_slot_eval_t *we = &evals[best];
            int strong_margin = (we->avg_sec_q15 == P0_REID_SIM_INVALID) ||
                                (((int32_t)we->avg_sim_q15 - (int32_t)we->avg_sec_q15) >= ((int32_t)cfg->margin_q15 * 2));
            int no_other_contender = 1;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                if ((int32_t)i == best) continue;
                if (evals[i].size_tier == (uint8_t)P0_TIER_0_DEGENERATE) continue;
                if (evals[i].fresh_n == 0u || evals[i].avg_sim_q15 >= cfg->t_track_q15) {
                    no_other_contender = 0; break;
                }
            }
            int tier2_fast = (we->size_tier == (uint8_t)P0_TIER_2_NORMAL &&
                              (elig_vis == 1u || (no_other_contender && we->a1a_fresh_n > 0u)) &&
                              (int32_t)we->avg_sim_q15 >= ((int32_t)cfg->t_lock_q15 + (int32_t)cfg->fast_lock_bonus_q15) &&
                              strong_margin) ? 1 : 0;
            int tier1_fast = (we->size_tier == (uint8_t)P0_TIER_1_SMALL &&
                              (elig_vis == 1u || no_other_contender) &&
                              p0b_dual_strong_ok(cfg, we)) ? 1 : 0;
            int is_fast_lock = (tier2_fast || tier1_fast) ? 1 : 0;
            uint8_t req_conf = is_fast_lock ? 1u : cfg->cold_confirm_frames;
            if (!is_fast_lock && we->size_tier == (uint8_t)P0_TIER_1_SMALL && req_conf < 2u) req_conf = 2u;

            if (is_fast_lock) {
                ctx->pend_gid = we->gid; ctx->pend_person = we->person; ctx->pend_streak = req_conf;
            } else if (ctx->pend_gid != we->gid || ctx->pend_person != we->person) {
                ctx->pend_gid = we->gid; ctx->pend_person = we->person;
                ctx->pend_prio_rank = we->prio_rank; ctx->pend_streak = 1u; ctx->pend_miss = 0u;
            } else if (we->probed_now && ctx->pend_streak < 255u) {
                ctx->pend_streak++; ctx->pend_miss = 0u;
            }

            if (ctx->pend_gid == we->gid && ctx->pend_streak >= req_conf) {
                p0b_commit_lock(ctx, we, in->faces, n, 0, 0, is_new_fid,
                                is_fast_lock ? P0_OUT_FLAG_FAST_LOCK : 0u, out);
                p0b_try_update_vip_tpl(ctx, &in->faces[we->obs_idx], in, cloth_ambig, out);
                return;
            }
            out->out_flags    |= P0_OUT_FLAG_SCHED_BOOST;
            out->boost_gids[0] = we->gid;
        } else {
            if (ctx->pend_gid >= 0) {
                int32_t psi = p0b_find_slot_by_gid(ctx, ctx->pend_gid);
                if (psi < 0 || ctx->slots[psi].probed_this_tick) p0b_clear_pending(ctx);
            }
            if (any_conflict) {
                out->out_flags    |= P0_OUT_FLAG_CONFLICT_PAUSE | P0_OUT_FLAG_SCHED_BOOST;
                out->boost_gids[0] = conf_g0;
                out->boost_gids[1] = conf_g1;
            }
        }
        out->state = ctx->state;
    }
}
