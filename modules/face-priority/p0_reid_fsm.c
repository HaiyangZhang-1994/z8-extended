/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r2 -> P0 ReID FSM) Pure-C EL1 State Machine Implementation
 *
 * Strictly complies with Nikon Z8 bare-metal Cortex-A53 EL1 contract:
 *   - Pure C11, ZERO FP, ZERO SIMD, ZERO writable .data/.bss globals, ZERO LL/SC
 *   - ZERO external libc dependencies (0 memcpy/memset undefined symbols)
 *   - Natural alignment (-mstrict-align), general-purpose registers only (-mgeneral-regs-only)
 *   - Per-face 1..3 valid-frame circular sliding average (signed truncating integer average)
 *   - Four independent Q15 thresholds: t_lock, t_track, delta_swap, t_reacq
 *   - Sony-semantics crossing correction window (unlocks active_in_db stickiness & boosts probe)
 *   - Conflict pause preserving VIP identity & shadow_coast motion history
 *   - Z8-calibrated 3-tier small-face & inter-eye distance filter
 *   - Velocity-predicted shadow_coast with configurable spatial distance gate & PAN invalidation
 */

#define P0_REID_FSM_PURE_FACE_IMPL 1
#include "p0_reid_fsm.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
#define P0_REID_SEC(nm) __attribute__((section(".face_reid_p0.text." #nm)))
#else
#define P0_REID_SEC(nm)
#endif

/* ============================================================================
 * 1. Pure-Integer Utility Helpers (Zero Libc, Zero FP, Zero Globals)
 * ============================================================================ */

static P0_REID_SEC(p0_zero_mem) void p0_zero_mem(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static P0_REID_SEC(p0_copy_mem) void p0_copy_mem(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t    *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static inline int32_t p0_abs32(int32_t v) {
    return (v < 0) ? -v : v;
}

static inline int32_t p0_clamp32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int32_t p0_min32(int32_t a, int32_t b) {
    return (a < b) ? a : b;
}

static inline int32_t p0_max32(int32_t a, int32_t b) {
    return (a > b) ? a : b;
}

static inline uint8_t p0_clamp_u8(uint8_t v, uint8_t lo, uint8_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* ============================================================================
 * 2. Configuration & Context Lifecycle
 * ============================================================================ */

P0_REID_SEC(p0_reid_cfg_default) void p0_reid_cfg_default(p0_reid_cfg_t *cfg) {
    if (!cfg) return;
    p0_zero_mem(cfg, sizeof(*cfg));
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

static P0_REID_SEC(p0_shadow_clear) void p0_shadow_clear(p0_shadow_state_t *sh) {
    p0_zero_mem(sh, sizeof(*sh));
    sh->coast_age = 0xFFu;
}

static P0_REID_SEC(p0_slot_clear) void p0_slot_clear(p0_face_slot_t *s) {
    p0_zero_mem(s, sizeof(*s));
    s->gid = -1;
}

static P0_REID_SEC(p0_clear_pending) void p0_clear_pending(p0_reid_fsm_ctx_t *ctx) {
    ctx->pend_gid       = -1;
    ctx->pend_person    = -1;
    ctx->pend_streak    = 0u;
    ctx->pend_miss      = 0u;
    ctx->pend_prio_rank = P0_REID_RANK_NONE;
}

static P0_REID_SEC(p0_clear_crossing) void p0_clear_crossing(p0_reid_fsm_ctx_t *ctx) {
    ctx->cross_window_active    = 0u;
    ctx->cross_start_ts_us      = 0ULL;
    ctx->cross_last_touch_ts_us = 0ULL;
    ctx->cross_peer_gid         = -1;
    ctx->cross_peer_mask        = 0u;
}

static P0_REID_SEC(p0_drop_to_unlocked) void p0_drop_to_unlocked(p0_reid_fsm_ctx_t *ctx, int clear_shadow) {
    ctx->state                = (uint8_t)P0_STATE_UNLOCKED;
    ctx->active_gid           = -1;
    ctx->last_vip_gid         = -1;
    ctx->active_person        = -1;
    ctx->active_prio_rank     = P0_REID_RANK_NONE;
    ctx->active_gen_valid       = 0u;
    ctx->active_rej_streak      = 0u;
    ctx->active_deep_rej_streak = 0u;
    ctx->kin_unverified         = 0u;
    ctx->conflict_miss_streak   = 0u;
    ctx->last_active_avg_q15  = P0_REID_SIM_INVALID;
    p0_clear_pending(ctx);
    p0_clear_crossing(ctx);
    if (clear_shadow) {
        p0_shadow_clear(&ctx->shadow);
    }
}

P0_REID_SEC(p0_reid_fsm_reset) void p0_reid_fsm_reset(p0_reid_fsm_ctx_t *ctx) {
    if (!ctx) return;
    p0_reid_cfg_t saved_cfg;
    p0_copy_mem(&saved_cfg, &ctx->cfg, sizeof(saved_cfg));
    p0_zero_mem(ctx, sizeof(*ctx));
    p0_copy_mem(&ctx->cfg, &saved_cfg, sizeof(saved_cfg));
    ctx->last_frame_id = 0xFFFFFFFFu;
    ctx->inited        = 1u;
    p0_drop_to_unlocked(ctx, 1);
    for (uint32_t i = 0u; i < P0_REID_MAX_SLOTS; ++i) {
        p0_slot_clear(&ctx->slots[i]);
    }
}

P0_REID_SEC(p0_reid_fsm_init) void p0_reid_fsm_init(p0_reid_fsm_ctx_t *ctx, const p0_reid_cfg_t *cfg) {
    if (!ctx) return;
    if (cfg) {
        p0_copy_mem(&ctx->cfg, cfg, sizeof(ctx->cfg));
    } else {
        p0_reid_cfg_default(&ctx->cfg);
    }
    ctx->cfg.avg_window          = p0_clamp_u8(ctx->cfg.avg_window, 1u, (uint8_t)P0_REID_RING_CAP);
    ctx->cfg.swap_confirm_frames = p0_clamp_u8(ctx->cfg.swap_confirm_frames, 1u, 3u);
    if (ctx->cfg.cold_confirm_frames == 0u) ctx->cfg.cold_confirm_frames = 1u;
    if (ctx->cfg.revoke_rej_streak == 0u)   ctx->cfg.revoke_rej_streak   = 1u;
    if (ctx->cfg.max_age_ms == 0u)          ctx->cfg.max_age_ms          = P0_DEF_MAX_AGE_MS;
    if (ctx->cfg.dist_mult_q4 == 0u)        ctx->cfg.dist_mult_q4        = P0_DEF_DIST_MULT_Q4;
    if (ctx->cfg.cross_prox_q4 == 0u)       ctx->cfg.cross_prox_q4       = P0_DEF_CROSS_PROX_Q4;
    if (ctx->cfg.cold_sweep_cap == 0u)      ctx->cfg.cold_sweep_cap      = P0_DEF_COLD_SWEEP_CAP;
    p0_reid_fsm_reset(ctx);
}

/* ============================================================================
 * 3. Tiered Small-Face & Inter-Eye Distance Filter (Z8 Layer 0 Calibrated)
 * ============================================================================ */

P0_REID_SEC(p0_reid_classify_face_tier) uint8_t p0_reid_classify_face_tier(
    const p0_reid_cfg_t *cfg,
    uint16_t             lv_w,
    uint16_t             lv_h,
    uint16_t             iod_lv_px,
    uint16_t             lv_frame_w
) {
    if (!cfg) return (uint8_t)P0_TIER_0_DEGENERATE;
    uint32_t fw = (lv_frame_w > 0u) ? (uint32_t)lv_frame_w : 1024u;
    uint32_t min_dim = (lv_w < lv_h) ? (uint32_t)lv_w : (uint32_t)lv_h;
    uint32_t norm_lv = (min_dim * 1024u + (fw >> 1u)) / fw;

    int has_iod = (iod_lv_px > 0u) ? 1 : 0;
    uint32_t norm_iod = has_iod ? (((uint32_t)iod_lv_px * 1024u + (fw >> 1u)) / fw) : 0u;

    if (norm_lv < (uint32_t)cfg->min_lv_px ||
        (has_iod && norm_iod < (uint32_t)cfg->min_iod_px)) {
        return (uint8_t)P0_TIER_0_DEGENERATE;
    }
    if (norm_lv < (uint32_t)cfg->small_lv_px ||
        (has_iod && norm_iod < (uint32_t)cfg->small_iod_px)) {
        return (uint8_t)P0_TIER_1_SMALL;
    }
    return (uint8_t)P0_TIER_2_NORMAL;
}

/* ============================================================================
 * 4. Internal Slot Lookup, Ring Buffer & Sliding-Average Evaluation
 * ============================================================================ */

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

static P0_REID_SEC(p0_find_obs_by_gid) int32_t p0_find_obs_by_gid(const p0_face_obs_t *faces, uint32_t n, int32_t gid) {
    if (!faces || gid < 0) return -1;
    for (uint32_t i = 0u; i < n; ++i) {
        if (faces[i].gid == gid) return (int32_t)i;
    }
    return -1;
}

static P0_REID_SEC(p0_find_slot_by_gid) int32_t p0_find_slot_by_gid(const p0_reid_fsm_ctx_t *ctx, int32_t gid) {
    if (gid < 0) return -1;
    for (uint32_t i = 0u; i < P0_REID_MAX_SLOTS; ++i) {
        if (ctx->slots[i].valid && ctx->slots[i].gid == gid) return (int32_t)i;
    }
    return -1;
}

static P0_REID_SEC(p0_alloc_slot) p0_face_slot_t *p0_alloc_slot(p0_reid_fsm_ctx_t *ctx, int32_t gid) {
    int32_t existing = p0_find_slot_by_gid(ctx, gid);
    if (existing >= 0) return &ctx->slots[existing];

    uint32_t oldest_i = 0u;
    uint64_t oldest_ts = UINT64_MAX;
    for (uint32_t i = 0u; i < P0_REID_MAX_SLOTS; ++i) {
        if (!ctx->slots[i].valid) {
            p0_slot_clear(&ctx->slots[i]);
            return &ctx->slots[i];
        }
        if (ctx->slots[i].last_seen_ts_us < oldest_ts) {
            oldest_ts = ctx->slots[i].last_seen_ts_us;
            oldest_i = i;
        }
    }
    p0_slot_clear(&ctx->slots[oldest_i]);
    return &ctx->slots[oldest_i];
}

/* Signed truncating integer sliding average over up to avg_window fresh ring entries */
static P0_REID_SEC(p0_eval_slot_avg) void p0_eval_slot_avg(
    const p0_reid_fsm_ctx_t *ctx,
    const p0_face_slot_t    *s,
    int32_t                  slot_idx,
    int32_t                  obs_idx,
    uint64_t                 now_us,
    p0_slot_eval_t          *ev
) {
    p0_zero_mem(ev, sizeof(*ev));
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
    int32_t sum_sim = 0;
    int32_t sum_sec = 0;
    int32_t sum_a1a = 0;
    uint32_t cnt_sim = 0u;
    uint32_t cnt_sec = 0u;
    uint32_t cnt_a1a = 0u;

    int8_t  vote_p[P0_REID_RING_CAP];
    uint8_t vote_r[P0_REID_RING_CAP];
    uint32_t vote_n = 0u;

    for (uint32_t k = 0u; k < max_n; ++k) {
        uint32_t idx = ((uint32_t)s->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
        const p0_ring_sample_t *smp = &s->ring[idx];
        if (now_us < smp->ts_us || (now_us - smp->ts_us) > max_age_us) {
            continue;
        }
        if (smp->fused_sim_q15 == P0_REID_SIM_INVALID) {
            continue;
        }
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

    /* Exact signed truncating integer division toward zero (matches Sony sdiv) */
    ev->avg_sim_q15 = (int16_t)(sum_sim / (int32_t)cnt_sim);
    ev->fresh_n     = (uint8_t)cnt_sim;
    if (cnt_sec > 0u) {
        ev->avg_sec_q15 = (int16_t)(sum_sec / (int32_t)cnt_sec);
    }
    if (cnt_a1a > 0u) {
        ev->avg_a1a_q15 = (int16_t)(sum_a1a / (int32_t)cnt_a1a);
        ev->a1a_fresh_n = (uint8_t)cnt_a1a;
    }

    /* Majority vote (tie-break: newest valid sample at index 0) */
    if (!ev->vetoed && vote_n > 0u) {
        int8_t  best_p = vote_p[0];
        uint8_t best_r = vote_r[0];
        uint32_t best_c = 0u;
        for (uint32_t i = 0u; i < vote_n; ++i) {
            uint32_t c = 0u;
            for (uint32_t j = 0u; j < vote_n; ++j) {
                if (vote_p[j] == vote_p[i]) c++;
            }
            if (c > best_c) {
                best_c = c;
                best_p = vote_p[i];
                best_r = vote_r[i];
            }
        }
        ev->person    = (int32_t)best_p;
        ev->prio_rank = best_r;
    }

    if (ev->avg_sec_q15 == P0_REID_SIM_INVALID) {
        ev->margin_ok = 1u;
    } else {
        ev->margin_ok = (((int32_t)ev->avg_sim_q15 - (int32_t)ev->avg_sec_q15) >= (int32_t)ctx->cfg.margin_q15)
                        ? 1u : 0u;
    }
}

/* ============================================================================
 * 5. Shadow Coast, Bystander Quarantine & Lock Transition Helpers
 * ============================================================================ */

static P0_REID_SEC(p0_shadow_record_bystanders) void p0_shadow_record_bystanders(
    p0_shadow_state_t   *sh,
    const p0_face_obs_t *faces,
    uint32_t             n,
    int32_t              vip_gid,
    uint32_t             exclude_mask,
    int                  replace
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

static P0_REID_SEC(p0_shadow_is_quarantined) int p0_shadow_is_quarantined(const p0_shadow_state_t *sh, int32_t gid, uint16_t gen16) {
    if (gid < 0 || (uint32_t)gid >= P0_REID_MAX_GROUPS) return 0;
    uint32_t bit = (1u << (uint32_t)gid);
    if ((sh->bystander_mask & bit) == 0u) return 0;
    if ((sh->quar_valid_mask & bit) == 0u) return 1;
    return (sh->quar_gen16[gid] == gen16) ? 1 : 0;
}

static P0_REID_SEC(p0_shadow_anchor) void p0_shadow_anchor(
    p0_shadow_state_t   *sh,
    const p0_face_obs_t *vip,
    const p0_face_obs_t *faces,
    uint32_t             n,
    uint32_t             cross_exclude_mask,
    int                  is_same_track,
    int                  is_new_fid
) {
    int32_t cur_cx_q2 = (int32_t)vip->cv_cx * 4;
    int32_t cur_cy_q2 = (int32_t)vip->cv_cy * 4;
    if (is_same_track && sh->valid && sh->coast_age == 0u) {
        if (is_new_fid) {
            int32_t dvx = p0_clamp32(cur_cx_q2 - (int32_t)sh->cx_q2, -124, 124);
            int32_t dvy = p0_clamp32(cur_cy_q2 - (int32_t)sh->cy_q2, -124, 124);
            sh->vx_q2 = (int8_t)(((int32_t)sh->vx_q2 * 3 + dvx) / 4);
            sh->vy_q2 = (int8_t)(((int32_t)sh->vy_q2 * 3 + dvy) / 4);
            sh->cx_q2 = (int16_t)p0_clamp32(cur_cx_q2, 0, 2048 * 4);
            sh->cy_q2 = (int16_t)p0_clamp32(cur_cy_q2, 0, 2048 * 4);
        }
    } else {
        sh->cx_q2 = (int16_t)p0_clamp32(cur_cx_q2, 0, 2048 * 4);
        sh->cy_q2 = (int16_t)p0_clamp32(cur_cy_q2, 0, 2048 * 4);
        sh->vx_q2 = 0;
        sh->vy_q2 = 0;
    }
    sh->ref_w     = (vip->cv_w > 0) ? vip->cv_w : 24;
    sh->ref_h     = (vip->cv_h > 0) ? vip->cv_h : 24;
    sh->coast_age = 0u;
    sh->valid     = 1u;
    p0_shadow_record_bystanders(sh, faces, n, vip->gid, cross_exclude_mask, 1);
}

static P0_REID_SEC(p0_shadow_predict_step) void p0_shadow_predict_step(p0_shadow_state_t *sh) {
    if (!sh->valid) return;
    int32_t ncx = (int32_t)sh->cx_q2 + (int32_t)sh->vx_q2;
    int32_t ncy = (int32_t)sh->cy_q2 + (int32_t)sh->vy_q2;
    sh->cx_q2 = (int16_t)p0_clamp32(ncx, 0, 2048 * 4);
    sh->cy_q2 = (int16_t)p0_clamp32(ncy, 0, 2048 * 4);
    sh->vx_q2 = (int8_t)(((int32_t)sh->vx_q2 * 15) / 16);
    sh->vy_q2 = (int8_t)(((int32_t)sh->vy_q2 * 15) / 16);
}

static P0_REID_SEC(p0_commit_lock) void p0_commit_lock(
    p0_reid_fsm_ctx_t    *ctx,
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
    int kin_unv = ((extra_flags & P0_OUT_FLAG_KIN_UNVERIFIED) != 0u) ? 1 : 0;
    ctx->state               = (uint8_t)P0_STATE_LOCKED;
    ctx->active_gid          = we->gid;
    ctx->last_vip_gid        = we->gid;
    ctx->active_gen16        = we->gen16;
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
    p0_clear_pending(ctx);
    p0_shadow_anchor(&ctx->shadow, wo, faces, n, ctx->cross_peer_mask, same_track, is_new_fid);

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
    } else {
        out->blue_box_authorized = 1u;
        out->out_flags          |= extra_flags;
    }
    if (ctx->cross_window_active) {
        out->out_flags |= P0_OUT_FLAG_CROSS_WINDOW;
    }
}

static P0_REID_SEC(p0_enter_conflict_pause) void p0_enter_conflict_pause(
    p0_reid_fsm_ctx_t    *ctx,
    const p0_slot_eval_t *ae,
    const p0_slot_eval_t *ce,
    uint64_t              now_us,
    p0_tick_out_t        *out
) {
    ctx->state                = (uint8_t)P0_STATE_CONFLICT_PAUSE;
    ctx->last_vip_gid         = ctx->active_gid;
    ctx->active_gid           = -1;
    ctx->conflict_start_ts_us = now_us;
    ctx->conflict_miss_streak = 0u;
    ctx->kin_unverified       = 0u;
    p0_clear_pending(ctx);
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
    if (ctx->cross_window_active) out->out_flags |= P0_OUT_FLAG_CROSS_WINDOW;
    out->boost_gids[0]       = ctx->last_vip_gid;
    out->boost_gids[1]       = ce->gid;
}

static P0_REID_SEC(p0_tier_samples_ok) int p0_tier_samples_ok(const p0_reid_fsm_ctx_t *ctx, const p0_slot_eval_t *ev) {
    if (ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE) return 0;
    if (ev->size_tier == (uint8_t)P0_TIER_1_SMALL) {
        uint8_t need_fresh = (ctx->cfg.avg_window >= 2u) ? 2u : 1u;
        if (ev->fresh_n < need_fresh) return 0;
        if (ctx->slots[ev->slot_idx].total_valid_probes < 2u) return 0;
    }
    return (ev->fresh_n >= 1u) ? 1 : 0;
}

/* Unified dual-model high-confidence fast-confirm predicate (P0 r3):
 * Used ONLY for unambiguous cold lock and post-occlusion/post-crossing reacquire;
 * NEVER used to relax active-VIP crossing swap or high-priority preemption gates!
 * Requires fresh A1A + strong fused avg + 2x margin; Tier-1 small faces additionally
 * require A1A >= t_lock + 0.050 (1638 Q15) so single-model spikes still need 2 probes. */
static P0_REID_SEC(p0_dual_strong_ok) int p0_dual_strong_ok(
    const p0_reid_cfg_t  *cfg,
    const p0_slot_eval_t *ev
) {
    if (ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE || ev->vetoed || !ev->margin_ok) return 0;
    if (ev->fresh_n == 0u || ev->a1a_fresh_n == 0u) return 0;
    int32_t a1a_thr = (int32_t)cfg->t_lock_q15 +
                      ((ev->size_tier == (uint8_t)P0_TIER_1_SMALL) ? 1638 : 0);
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

/* Graded deep-negative classification (P0 r3):
 *   Returns 1 ONLY when a non-torn probe is unambiguously NOT the VIP:
 *     - A1A vetoed, OR
 *     - Dual-model deep negative (both FN < deep_floor AND A1A < deep_floor), OR
 *     - Unverified hard bystander negative (!a1a_checked, FN < 0.150, fused < 0.150).
 *   Returns 0 if EITHER model still supports VIP (>= t_track) so profile/yaw/blink dips
 *   NEVER falsely flush a valid track's history! */
static P0_REID_SEC(p0_obs_is_graded_deep_neg) int p0_obs_is_graded_deep_neg(
    const p0_reid_cfg_t *cfg,
    const p0_face_obs_t *obs
) {
    if (!obs || !obs->has_probe || obs->tear_flag != 0u) return 0;
    if (obs->a1a_vetoed != 0u) return 1;
    /* Grade 3 protection: if either model still >= t_track, hold & re-confirm without flushing */
    if (obs->a1a_checked != 0u && obs->a1a_sim_q15 >= cfg->t_track_q15) return 0;
    if (obs->fn_sim_q15 >= cfg->t_track_q15) return 0;

    int32_t deep_floor = (int32_t)cfg->t_track_q15 - 2621; /* t_track - 0.080 */
    if (obs->a1a_checked != 0u) {
        int fn_low  = (obs->fn_sim_q15 == P0_REID_SIM_INVALID) || ((int32_t)obs->fn_sim_q15 < deep_floor);
        int a1a_low = (obs->a1a_sim_q15 == P0_REID_SIM_INVALID) || ((int32_t)obs->a1a_sim_q15 < deep_floor);
        return (fn_low && a1a_low) ? 1 : 0;
    }
    /* A1A not invoked (worker skipped A1A because FN plunged well below gate):
     * require hard bystander floor (< 0.150 = 4915 Q15) on both FN & fused! */
    int32_t hard_floor = 4915; /* 0.150 Q15 */
    int fn_hard = (obs->fn_sim_q15 == P0_REID_SIM_INVALID) || ((int32_t)obs->fn_sim_q15 < hard_floor);
    int fu_hard = (obs->fused_sim_q15 > P0_REID_SIM_INVALID) && ((int32_t)obs->fused_sim_q15 < hard_floor);
    return (fn_hard && fu_hard) ? 1 : 0;
}

static P0_REID_SEC(p0_a1a_separates) int p0_a1a_separates(const p0_reid_cfg_t *cfg, const p0_slot_eval_t *a, const p0_slot_eval_t *b) {
    if (a->a1a_fresh_n == 0u || b->a1a_fresh_n == 0u) return 0;
    int32_t da = p0_abs32((int32_t)a->avg_a1a_q15 - (int32_t)b->avg_a1a_q15);
    return (da >= (int32_t)cfg->margin_q15) ? 1 : 0;
}

static P0_REID_SEC(p0_better_cand) int p0_better_cand(const p0_reid_cfg_t *cfg, const p0_slot_eval_t *a, const p0_slot_eval_t *b) {
    if (cfg->vip_policy == (uint8_t)P0_VIP_POLICY_BEST) {
        if (a->avg_sim_q15 != b->avg_sim_q15) return (a->avg_sim_q15 > b->avg_sim_q15) ? 1 : 0;
        return (a->prio_rank < b->prio_rank) ? 1 : 0;
    }
    if (a->prio_rank != b->prio_rank) return (a->prio_rank < b->prio_rank) ? 1 : 0;
    return (a->avg_sim_q15 > b->avg_sim_q15) ? 1 : 0;
}

static P0_REID_SEC(p0_ingest_observations) void p0_ingest_observations(
    p0_reid_fsm_ctx_t  *ctx,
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
        if (p0_find_obs_by_gid(in->faces, n, ctx->slots[s].gid) < 0) {
            p0_slot_clear(&ctx->slots[s]);
        }
    }

    for (uint32_t i = 0u; i < n; ++i) {
        const p0_face_obs_t *obs = &in->faces[i];
        if (obs->gid < 0) continue;

        p0_face_slot_t *s = p0_alloc_slot(ctx, obs->gid);
        if (!s->valid || s->gid != obs->gid || s->gen16 != obs->gen16) {
            p0_slot_clear(s);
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

        /* Crossing-boundary ring flush: if a crossing face jumps across the identity
         * band (>= cross_flush_jump_q15 AND crosses t_track/t_reacq) relative to earlier
         * pre/mid-touch samples, flush stale samples so post-crossing avg locks cleanly! */
        int in_cross_pair = (ctx->cross_window_active &&
                             (obs->gid == ctx->active_gid ||
                              obs->gid == ctx->last_vip_gid ||
                              ((uint32_t)obs->gid < P0_REID_MAX_GROUPS &&
                               (ctx->cross_peer_mask & (1u << (uint32_t)obs->gid)) != 0u)))
                            ? 1 : 0;
        if (in_cross_pair && s->ring_count > 0u && pts >= ctx->cross_last_touch_ts_us) {
            int32_t pre_sum = 0;
            uint32_t pre_cnt = 0u;
            int all_pre = 1;
            for (uint32_t k = 0u; k < (uint32_t)s->ring_count; ++k) {
                uint32_t ridx = ((uint32_t)s->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
                if (s->ring[ridx].ts_us > ctx->cross_last_touch_ts_us) {
                    all_pre = 0;
                    break;
                }
                if (s->ring[ridx].fused_sim_q15 > P0_REID_SIM_INVALID) {
                    pre_sum += (int32_t)s->ring[ridx].fused_sim_q15;
                    pre_cnt++;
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
                if (crossed_band && p0_abs32(new_s - pre_avg) >= (int32_t)cfg->cross_flush_jump_q15) {
                    s->ring_count = 0u;
                    s->ring_head  = 0u;
                }
            }
        }

        /* Flush stale occluded low samples when a face emerges with dual-verified
         * high-confidence evidence (A1A >= t_lock AND fused >= t_lock + fast_lock_bonus)
         * so post-occlusion recovery is not dragged down by pre-emergence occluded frames. */
        if (s->ring_count > 0u && !obs->a1a_vetoed && obs->a1a_checked && obs->top_person >= 0 &&
            obs->a1a_sim_q15 >= cfg->t_lock_q15 &&
            (int32_t)obs->fused_sim_q15 >= ((int32_t)cfg->t_lock_q15 + (int32_t)cfg->fast_lock_bonus_q15)) {
            int32_t prev_sum = 0;
            uint32_t prev_cnt = 0u;
            for (uint32_t k = 0u; k < (uint32_t)s->ring_count; ++k) {
                uint32_t ridx = ((uint32_t)s->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
                if (s->ring[ridx].fused_sim_q15 > P0_REID_SIM_INVALID) {
                    prev_sum += (int32_t)s->ring[ridx].fused_sim_q15;
                    prev_cnt++;
                }
            }
            if (prev_cnt > 0u && (prev_sum / (int32_t)prev_cnt) < (int32_t)cfg->t_track_q15) {
                s->ring_count = 0u;
                s->ring_head  = 0u;
            }
        }

        /* P0 r3 Graded deep-negative ring contamination guard (candidate-local ONLY):
         * If this GID previously held high VIP scores (>= t_track) and suddenly produces a
         * graded deep-negative probe (A1A veto, dual-model deep-neg, or hard bystander < 0.150
         * with zero positive model support), flush ONLY this slot's stale high samples so the
         * sliding average cannot mask a GID hijack or crossing occlusion! Mild yaw/profile dips
         * and single-model disagreements are explicitly preserved. */
        if (s->ring_count > 0u && p0_obs_is_graded_deep_neg(cfg, obs)) {
            int32_t prev_sum = 0;
            uint32_t prev_cnt = 0u;
            for (uint32_t k = 0u; k < (uint32_t)s->ring_count; ++k) {
                uint32_t ridx = ((uint32_t)s->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
                if (s->ring[ridx].fused_sim_q15 > P0_REID_SIM_INVALID) {
                    prev_sum += (int32_t)s->ring[ridx].fused_sim_q15;
                    prev_cnt++;
                }
            }
            if (prev_cnt > 0u && (prev_sum / (int32_t)prev_cnt) >= (int32_t)cfg->t_track_q15) {
                s->ring_count = 0u;
                s->ring_head  = 0u;
            }
        }

        uint8_t next_idx = (s->ring_count == 0u)
                         ? 0u
                         : (uint8_t)(((uint32_t)s->ring_head + 1u) % P0_REID_RING_CAP);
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
 * 6. Master State Machine Step (Pure EL1 Scalar)
 * ============================================================================ */

P0_REID_SEC(p0_reid_fsm_step) void p0_reid_fsm_step(
    p0_reid_fsm_ctx_t  *ctx,
    const p0_tick_in_t *in,
    p0_tick_out_t      *out
) {
    if (!ctx || !in || !out) return;
    if (!ctx->inited) {
        p0_reid_fsm_init(ctx, (const p0_reid_cfg_t *)0);
    }

    p0_zero_mem(out, sizeof(*out));
    out->active_gid         = -1;
    out->active_person      = -1;
    out->boost_gids[0]      = -1;
    out->boost_gids[1]      = -1;
    out->active_avg_sim_q15 = P0_REID_SIM_INVALID;
    out->challenger_avg_q15 = P0_REID_SIM_INVALID;
    out->active_prio_rank   = P0_REID_RANK_NONE;
    out->state              = ctx->state;

    const p0_reid_cfg_t *cfg = &ctx->cfg;
    uint32_t n = (in->faces != (const p0_face_obs_t *)0) ? (uint32_t)in->face_count : 0u;
    if (n > P0_REID_MAX_SLOTS) n = P0_REID_MAX_SLOTS;

    uint16_t lv_fw = (in->lv_frame_w > 0u) ? in->lv_frame_w : 1024u;
    uint16_t cv_fw = (in->cv_frame_w > 0u) ? in->cv_frame_w : 384u;
    int is_new_fid = (in->frame_id != ctx->last_frame_id) ? 1 : 0;
    ctx->last_frame_id = in->frame_id;

    /* Phase 1: Active GID generation_id recycling & 1-frame teleport guard */
    if (ctx->state == (uint8_t)P0_STATE_LOCKED && ctx->active_gid >= 0) {
        int32_t oi = p0_find_obs_by_gid(in->faces, n, ctx->active_gid);
        if (oi >= 0) {
            const p0_face_obs_t *ao = &in->faces[oi];
            if (ctx->active_gen_valid && ao->gen16 != ctx->active_gen16) {
                int32_t si = p0_find_slot_by_gid(ctx, ctx->active_gid);
                if (si >= 0) p0_slot_clear(&ctx->slots[si]);
                p0_drop_to_unlocked(ctx, 1);
                ctx->telem_gen_recycles++;
                out->out_flags |= P0_OUT_FLAG_GEN_RECYCLED;
            } else if (ctx->shadow.valid && ctx->shadow.coast_age == 0u) {
                int fresh_self_ok = (ao->has_probe && !ao->tear_flag && !ao->a1a_vetoed &&
                                     ao->top_person == ctx->active_person &&
                                     ao->fused_sim_q15 >= cfg->t_lock_q15) ? 1 : 0;
                if (!fresh_self_ok) {
                    int32_t last_cx = ((int32_t)ctx->shadow.cx_q2 + 2) >> 2;
                    int32_t last_cy = ((int32_t)ctx->shadow.cy_q2 + 2) >> 2;
                    int32_t max_wh  = p0_max32((int32_t)ctx->shadow.ref_w, (int32_t)ctx->shadow.ref_h);
                    int32_t tp_lim  = p0_max32(3 * max_wh, 115);
                    int32_t jump    = p0_abs32((int32_t)ao->cv_cx - last_cx) +
                                      p0_abs32((int32_t)ao->cv_cy - last_cy);
                    if (jump > tp_lim) {
                        int32_t si = p0_find_slot_by_gid(ctx, ctx->active_gid);
                        if (si >= 0) p0_slot_clear(&ctx->slots[si]);
                        p0_drop_to_unlocked(ctx, 1);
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
        int32_t voi = p0_find_obs_by_gid(in->faces, n, ref_gid);
        if (voi >= 0) {
            v_cx = (int32_t)in->faces[voi].cv_cx;
            v_cy = (int32_t)in->faces[voi].cv_cy;
            v_w  = p0_max32((int32_t)in->faces[voi].cv_w, 16);
            v_h  = p0_max32((int32_t)in->faces[voi].cv_h, 16);
            have_ref = 1;
        } else if (ctx->shadow.valid) {
            v_cx = ((int32_t)ctx->shadow.cx_q2 + 2) >> 2;
            v_cy = ((int32_t)ctx->shadow.cy_q2 + 2) >> 2;
            v_w  = p0_max32((int32_t)ctx->shadow.ref_w, 16);
            v_h  = p0_max32((int32_t)ctx->shadow.ref_h, 16);
            have_ref = 1;
        }
        if (have_ref) {
            for (uint32_t i = 0u; i < n; ++i) {
                int32_t og = in->faces[i].gid;
                if (og < 0 || og == ref_gid) continue;
                int32_t ow = p0_max32((int32_t)in->faces[i].cv_w, 16);
                int32_t oh = p0_max32((int32_t)in->faces[i].cv_h, 16);
                int32_t avg_w = (v_w + ow) >> 1;
                int32_t avg_h = (v_h + oh) >> 1;
                int32_t dx = p0_abs32((int32_t)in->faces[i].cv_cx - v_cx);
                int32_t dy = p0_abs32((int32_t)in->faces[i].cv_cy - v_cy);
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
                p0_clear_crossing(ctx);
            }
        }
    } else if (ctx->state == (uint8_t)P0_STATE_UNLOCKED) {
        p0_clear_crossing(ctx);
    }

    /* Phase 3 & 4: Ingest observations/probes & compute per-slot sliding averages */
    p0_ingest_observations(ctx, in, n, lv_fw, cv_fw, out);

    p0_slot_eval_t evals[P0_REID_MAX_SLOTS];
    uint32_t eval_n = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        int32_t si = p0_find_slot_by_gid(ctx, in->faces[i].gid);
        if (si < 0) continue;
        p0_eval_slot_avg(ctx, &ctx->slots[si], si, (int32_t)i, in->now_us, &evals[eval_n]);
        eval_n++;
    }

    /* Phase 5: Camera PAN invalidation during shadow_coast / conflict pause */
    if (in->gyro_state == P0_GYRO_PAN) {
        if (ctx->state == (uint8_t)P0_STATE_COASTING) {
            p0_drop_to_unlocked(ctx, 1);
            ctx->telem_pan_resets++;
            out->out_flags |= P0_OUT_FLAG_PAN_RESET;
        } else if (ctx->state == (uint8_t)P0_STATE_CONFLICT_PAUSE) {
            p0_shadow_clear(&ctx->shadow);
            ctx->telem_pan_resets++;
            out->out_flags |= P0_OUT_FLAG_PAN_RESET;
        }
    }

    /* Phase 6A: COASTING (velocity-predicted shadow_coast + spatial distance gate) */
    if (ctx->state == (uint8_t)P0_STATE_COASTING) {
        if (is_new_fid) {
            p0_shadow_predict_step(&ctx->shadow);
        }
        int32_t pred_cx  = ((int32_t)ctx->shadow.cx_q2 + 2) >> 2;
        int32_t pred_cy  = ((int32_t)ctx->shadow.cy_q2 + 2) >> 2;
        int32_t ref_w    = p0_max32((int32_t)ctx->shadow.ref_w, 16);
        int32_t ref_h    = p0_max32((int32_t)ctx->shadow.ref_h, 16);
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
            int dual_high_conf = p0_dual_strong_ok(cfg, ev);
            if (ev->vetoed || !ev->margin_ok || (!p0_tier_samples_ok(ctx, ev) && !dual_high_conf)) continue;
            if (ev->person != ctx->active_person || ev->avg_sim_q15 < cfg->t_reacq_q15) continue;

            /* Dual-model high-confidence re-ID (p0_dual_strong_ok) proves genuine VIP identity
             * even after tracker GID swap or rapid cross-frame re-emergence beyond 2.5x ref_w;
             * borderline, single-model, or weak-A1A scores still strictly obey bystander
             * quarantine, Tier-1 2-probe confirm, AND the 2.5x spatial distance gate. */
            if (!dual_high_conf && p0_shadow_is_quarantined(&ctx->shadow, ev->gid, ev->gen16)) continue;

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

        int kin_only_reassoc = 0;
        if (best_re < 0 && cfg->allow_kin_reassoc && ctx->shadow.valid && ctx->shadow.coast_age <= 12u) {
            int32_t kin_gate = p0_clamp32(((ref_w * 3) >> 2) + (int32_t)ctx->shadow.coast_age + 8, 20, 56);
            int32_t eff_kin  = p0_min32(kin_gate, max_dist);
            int64_t kin_d2   = (int64_t)eff_kin * (int64_t)eff_kin;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                const p0_slot_eval_t *ev = &evals[i];
                const p0_face_obs_t  *fo = &in->faces[ev->obs_idx];
                if (ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE || ev->vetoed) continue;
                if (ev->fresh_n > 0u &&
                    (ev->person != ctx->active_person || ev->avg_sim_q15 < cfg->t_track_q15)) continue;
                if (p0_shadow_is_quarantined(&ctx->shadow, ev->gid, ev->gen16)) continue;

                int scale_ok = ((int32_t)fo->cv_w * 3 >= ref_w * 2 - 4 &&
                                (int32_t)fo->cv_w * 2 <= ref_w * 3 + 6 &&
                                (int32_t)fo->cv_h * 3 >= ref_h * 2 - 4 &&
                                (int32_t)fo->cv_h * 2 <= ref_h * 3 + 6) ? 1 : 0;
                if (!scale_ok) continue;

                int64_t dx = (int64_t)fo->cv_cx - (int64_t)pred_cx;
                int64_t dy = (int64_t)fo->cv_cy - (int64_t)pred_cy;
                int64_t d2 = dx * dx + dy * dy;
                if (d2 <= kin_d2 && d2 < best_re_d2) {
                    best_re          = (int32_t)i;
                    best_re_d2       = d2;
                    kin_only_reassoc = 1;
                }
            }
        }

        if (best_re >= 0) {
            ctx->telem_reacqs++;
            uint32_t rflags = P0_OUT_FLAG_REACQUIRED;
            if (kin_only_reassoc) {
                rflags |= P0_OUT_FLAG_KIN_UNVERIFIED;
            }
            p0_commit_lock(ctx, &evals[best_re], in->faces, n, 1, 0, is_new_fid, rflags, out);
            return;
        }

        for (uint32_t i = 0u; i < eval_n; ++i) {
            const p0_slot_eval_t *ev = &evals[i];
            const p0_face_obs_t  *fo = &in->faces[ev->obs_idx];
            int64_t dx = (int64_t)fo->cv_cx - (int64_t)pred_cx;
            int64_t dy = (int64_t)fo->cv_cy - (int64_t)pred_cy;
            if (dx * dx + dy * dy > max_d2 && fo->gid >= 0 && (uint32_t)fo->gid < P0_REID_MAX_GROUPS) {
                /* Never permanently blacklist a dual-model high-confidence active-person
                 * candidate (e.g. Tier-1 small face awaiting its 2nd confirmation probe)
                 * solely because of a distance-gate miss during COASTING. */
                int dual_pos_vip = (ev->person == ctx->active_person && p0_dual_strong_ok(cfg, ev)) ? 1 : 0;
                if (!dual_pos_vip) {
                    uint32_t bit = (1u << (uint32_t)fo->gid);
                    ctx->shadow.bystander_mask      |= bit;
                    ctx->shadow.quar_gen16[fo->gid]  = fo->gen16;
                    ctx->shadow.quar_valid_mask     |= bit;
                }
            }
        }

        if (is_new_fid) {
            if (ctx->shadow.coast_age < cfg->max_coast_frames) {
                ctx->shadow.coast_age++;
            } else {
                p0_drop_to_unlocked(ctx, 1);
            }
        }
        if (ctx->state == (uint8_t)P0_STATE_COASTING) {
            out->state            = ctx->state;
            out->active_person    = ctx->active_person;
            out->active_prio_rank = ctx->active_prio_rank;
            out->out_flags       |= P0_OUT_FLAG_COASTING;
            return;
        }
    }

    /* Phase 6B: CONFLICT_PAUSE (blue-box paused, identity & shadow_coast preserved!) */
    if (ctx->state == (uint8_t)P0_STATE_CONFLICT_PAUSE) {
        int32_t orig_obs = p0_find_obs_by_gid(in->faces, n, ctx->last_vip_gid);
        int orig_obs_valid = (orig_obs >= 0 &&
                              (!ctx->active_gen_valid ||
                               in->faces[orig_obs].gen16 == ctx->active_gen16)) ? 1 : 0;
        if (is_new_fid && ctx->shadow.valid) {
            if (orig_obs_valid) {
                p0_shadow_anchor(&ctx->shadow, &in->faces[orig_obs], in->faces, n, ctx->cross_peer_mask, 1, 1);
            } else {
                p0_shadow_predict_step(&ctx->shadow);
            }
        }
        int shadow_ok = ctx->shadow.valid ? 1 : 0;
        int32_t pred_cx = 0, pred_cy = 0;
        int64_t max_d2 = 0;
        if (shadow_ok) {
            pred_cx = ((int32_t)ctx->shadow.cx_q2 + 2) >> 2;
            pred_cy = ((int32_t)ctx->shadow.cy_q2 + 2) >> 2;
            int32_t ref_w = p0_max32((int32_t)ctx->shadow.ref_w, 16);
            int32_t max_dist = (ref_w * (int32_t)cfg->dist_mult_q4 + 8) >> 4;
            if (max_dist < 16) max_dist = 16;
            max_d2 = (int64_t)max_dist * (int64_t)max_dist;
            out->pred_cx = (int16_t)pred_cx;
            out->pred_cy = (int16_t)pred_cy;
        }

        uint64_t pmax_us = (uint64_t)cfg->conflict_pause_max_ms * UINT64_C(1000);
        if (in->now_us < ctx->conflict_start_ts_us || (in->now_us - ctx->conflict_start_ts_us) > pmax_us) {
            p0_drop_to_unlocked(ctx, 1);
        } else {
            /* Match original VIP by BOTH last_vip_gid AND active_gen16 so a recycled GID
             * is treated as a fresh candidate instead of the original locked VIP. */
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

            /* Pre-filter quarantined / out-of-gate candidates BEFORE c1/c2 ranking so an
             * ineligible bystander can never occupy c1 and block genuine VIP recovery. */
            int32_t c1 = -1, c2 = -1;
            int c1_is_orig = 0, c1_is_quar = 0, c1_near_pred = 0, c1_recycled = 0;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                const p0_slot_eval_t *ev = &evals[i];
                const p0_face_obs_t  *fo = &in->faces[ev->obs_idx];
                if (ev->vetoed || !ev->margin_ok || ev->size_tier == (uint8_t)P0_TIER_0_DEGENERATE) continue;
                if (ev->person != ctx->active_person) continue;

                int is_orig = ((int32_t)i == loi_ev) ? 1 : 0;
                int recycled = (!is_orig && ev->gid == ctx->last_vip_gid) ? 1 : 0;
                int is_quar = (!is_orig && p0_shadow_is_quarantined(&ctx->shadow, ev->gid, ev->gen16)) ? 1 : 0;
                int dual_strong = p0_dual_strong_ok(cfg, ev);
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
                    c2 = c1;
                    c1 = (int32_t)i;
                    c1_is_orig   = is_orig;
                    c1_is_quar   = is_quar;
                    c1_near_pred = near_pred;
                    c1_recycled  = recycled;
                } else if (c2 < 0 || ev->avg_sim_q15 > evals[c2].avg_sim_q15) {
                    c2 = (int32_t)i;
                }
            }
            if (c1 >= 0) {
                ctx->conflict_miss_streak = 0u;
                int still_ambig = (c2 >= 0 &&
                                   ((int32_t)evals[c1].avg_sim_q15 - (int32_t)evals[c2].avg_sim_q15) < (int32_t)cfg->margin_q15 &&
                                   !p0_a1a_separates(cfg, &evals[c1], &evals[c2])) ? 1 : 0;
                if (!still_ambig && (p0_tier_samples_ok(ctx, &evals[c1]) || p0_dual_strong_ok(cfg, &evals[c1]))) {
                    int swapped = c1_is_orig ? 0 : 1;
                    int swap_allowed = 1;
                    if (swapped) {
                        uint8_t req_sw = 1u;
                        if (orig_healthy) {
                            /* Never let CONFLICT_PAUSE act as a backdoor around cross_window & delta_swap
                             * while the original VIP GID is still visible and healthy! */
                            const p0_slot_eval_t *le = &evals[loi_ev];
                            int32_t diff = (int32_t)evals[c1].avg_sim_q15 - (int32_t)le->avg_sim_q15;
                            if (!ctx->cross_window_active || diff <= (int32_t)cfg->delta_swap_q15) {
                                swap_allowed = 0;
                            } else {
                                req_sw = cfg->swap_confirm_frames;
                                if (evals[c1].size_tier == (uint8_t)P0_TIER_1_SMALL && req_sw < 2u) req_sw = 2u;
                            }
                        } else {
                            /* Original VIP vanished, unhealthy, or GID-recycled:
                             *   - Quarantined bystander or distant/no-shadow candidate: >= 2 independent probes
                             *   - Recycled GID or Tier-1 small face near pred: >= 2 independent probes
                             *   - Fresh non-quarantined Tier-2 GID near pred: >= 1 independent probe */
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
                            /* Independent probe confirmation only: cached reads never advance streak! */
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
                        p0_commit_lock(ctx, &evals[c1], in->faces, n, 1, !swapped, is_new_fid, fl, out);
                        return;
                    }
                    /* Swap blocked outside crossing window: if original VIP is still visible & healthy
                     * and no longer ambiguous, resume original VIP cleanly! */
                    if (!ctx->cross_window_active && orig_healthy) {
                        ctx->telem_reacqs++;
                        p0_commit_lock(ctx, &evals[loi_ev], in->faces, n, 1, 1, is_new_fid, P0_OUT_FLAG_REACQUIRED, out);
                        return;
                    }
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
                p0_drop_to_unlocked(ctx, 1);
            } else {
                out->state            = ctx->state;
                out->active_person    = ctx->active_person;
                out->active_prio_rank = ctx->active_prio_rank;
                out->out_flags       |= P0_OUT_FLAG_CONFLICT_PAUSE;
                return;
            }
        }
    }

    /* Phase 6C: LOCKED (t_track floor, crossing correction window, delta_swap) */
    if (ctx->state == (uint8_t)P0_STATE_LOCKED) {
        int32_t act_ei = -1;
        for (uint32_t i = 0u; i < eval_n; ++i) {
            if (evals[i].gid == ctx->active_gid) { act_ei = (int32_t)i; break; }
        }
        if (act_ei < 0) {
            ctx->active_gid       = -1;
            ctx->active_gen_valid = 0u;
            ctx->kin_unverified   = 0u;
            p0_clear_pending(ctx);
            if (ctx->shadow.valid) {
                ctx->state            = (uint8_t)P0_STATE_COASTING;
                ctx->shadow.coast_age = 1u;
                p0_shadow_record_bystanders(&ctx->shadow, in->faces, n, ctx->last_vip_gid,
                                            ctx->cross_peer_mask, 0);
                if (is_new_fid) p0_shadow_predict_step(&ctx->shadow);
                out->pred_cx          = (int16_t)(((int32_t)ctx->shadow.cx_q2 + 2) >> 2);
                out->pred_cy          = (int16_t)(((int32_t)ctx->shadow.cy_q2 + 2) >> 2);
                out->state            = ctx->state;
                out->active_person    = ctx->active_person;
                out->active_prio_rank = ctx->active_prio_rank;
                out->out_flags       |= P0_OUT_FLAG_COASTING;
                return;
            }
            p0_drop_to_unlocked(ctx, 1);
        } else {
            const p0_slot_eval_t *ae = &evals[act_ei];
            const p0_face_obs_t  *ao = &in->faces[ae->obs_idx];
            int16_t act_avg = (ae->fresh_n > 0u) ? ae->avg_sim_q15 : ctx->last_active_avg_q15;
            if (ae->fresh_n > 0u) ctx->last_active_avg_q15 = ae->avg_sim_q15;

            /* Track 5 Tier-1 / Tier-2 Gate while locked via motion-only kinematic reassoc:
             *   - Tier 1: Keep tracking active_gid, withhold blue_box_authorized = 0, and
             *             100% emit P0_OUT_FLAG_SCHED_BOOST (boost_gids[0] = active_gid).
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
                        p0_shadow_anchor(&ctx->shadow, ao, in->faces, n, ctx->cross_peer_mask, 1, is_new_fid);
                        out->state               = ctx->state;
                        out->active_gid          = ctx->active_gid;
                        out->active_person       = ctx->active_person;
                        out->active_prio_rank    = ctx->active_prio_rank;
                        out->active_avg_sim_q15  = ae->avg_sim_q15;
                        out->active_size_tier    = ae->size_tier;
                        out->blue_box_authorized = 1u;
                        out->out_flags          |= P0_OUT_FLAG_REACQUIRED;
                        if (ctx->cross_window_active) {
                            out->out_flags    |= P0_OUT_FLAG_CROSS_WINDOW | P0_OUT_FLAG_SCHED_BOOST;
                            out->boost_gids[0] = ctx->active_gid;
                            out->boost_gids[1] = ctx->cross_peer_gid;
                        }
                        return;
                    }
                    int kin_rej = (ao->a1a_vetoed != 0u ||
                                   p0_obs_is_graded_deep_neg(cfg, ao) ||
                                   (ao->top_person >= 0 && ao->top_person != ctx->active_person &&
                                    ao->fused_sim_q15 >= cfg->t_track_q15) ||
                                   (ao->a1a_checked != 0u &&
                                    (ao->fn_sim_q15 < cfg->t_track_q15 ||
                                     ao->a1a_sim_q15 < cfg->t_track_q15))) ? 1 : 0;
                    if (kin_rej) {
                        p0_slot_clear(&ctx->slots[ae->slot_idx]);
                        p0_drop_to_unlocked(ctx, 1);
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
                p0_shadow_anchor(&ctx->shadow, ao, in->faces, n, ctx->cross_peer_mask, 1, is_new_fid);
                out->state               = ctx->state;
                out->active_gid          = ctx->active_gid;
                out->active_person       = ctx->active_person;
                out->active_prio_rank    = ctx->active_prio_rank;
                out->active_avg_sim_q15  = act_avg;
                out->active_size_tier    = ae->size_tier;
                out->blue_box_authorized = 0u;
                out->out_flags          |= P0_OUT_FLAG_SCHED_BOOST | P0_OUT_FLAG_KIN_UNVERIFIED;
                out->boost_gids[0]       = ctx->active_gid;
                if (ctx->cross_window_active) {
                    out->out_flags    |= P0_OUT_FLAG_CROSS_WINDOW;
                    out->boost_gids[1] = ctx->cross_peer_gid;
                }
                return;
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
                int32_t deep_floor = (int32_t)cfg->t_track_q15 - 2621; /* t_track - 0.080 cos */
                int is_deep_neg = (!single_model_supports &&
                                   (p0_obs_is_graded_deep_neg(cfg, ao) || raw_s < deep_floor || switched_other)) ? 1 : 0;
                if (is_deep_neg) {
                    if (ctx->active_deep_rej_streak < 255u) ctx->active_deep_rej_streak++;
                } else {
                    ctx->active_deep_rej_streak = 0u;
                }
                if (ctx->active_deep_rej_streak >= 2u) {
                    /* 2 consecutive deep-negative probes (< t_track - 0.08): guaranteed scene cut
                     * or GID hijack (never a 1-frame blink or profile dip!) -> rapid revoke. */
                    ctx->active_rej_streak = cfg->revoke_rej_streak;
                } else if (!ae->vetoed && !switched_other && probe_id_ok && act_avg >= cfg->t_track_q15) {
                    ctx->active_rej_streak = 0u;
                } else if (ctx->active_rej_streak < 255u) {
                    ctx->active_rej_streak++;
                }
            }

            /* 1) Strictly higher-priority VIP preemption (Rank 0 preempts Rank 1; never reverse!) */
            int32_t best_hp = -1;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                if ((int32_t)i == act_ei) continue;
                const p0_slot_eval_t *ev = &evals[i];
                if (ev->vetoed || !ev->margin_ok || !p0_tier_samples_ok(ctx, ev)) continue;
                if (ev->person < 0 || ev->prio_rank >= ctx->active_prio_rank) continue;
                int16_t thr = (int16_t)(cfg->t_lock_q15 +
                    ((ev->size_tier == (uint8_t)P0_TIER_1_SMALL) ? cfg->small_face_extra_q15 : 0));
                if (ev->avg_sim_q15 < thr) continue;
                if (best_hp < 0 || p0_better_cand(cfg, ev, &evals[best_hp])) best_hp = (int32_t)i;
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
                    p0_clear_crossing(ctx);
                    ctx->telem_swaps++;
                    p0_commit_lock(ctx, he, in->faces, n, 0, 0, is_new_fid, P0_OUT_FLAG_SWAPPED, out);
                    return;
                }
            }

            /* 2) Same-identity challenger: crossing correction window & conflict pause */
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
                    int swap_cond = (ch_post_cross && p0_tier_samples_ok(ctx, ce) &&
                                     ch_avg > floor_q15 &&
                                     (ae->vetoed || ch_avg > a_avg + (int32_t)cfg->delta_swap_q15)) ? 1 : 0;
                    if (swap_cond) {
                        if (ctx->pend_gid != ce->gid || ctx->pend_person != ce->person) {
                            ctx->pend_gid       = ce->gid;
                            ctx->pend_person    = ce->person;
                            ctx->pend_prio_rank = ce->prio_rank;
                            ctx->pend_streak    = 1u;
                            ctx->pend_miss      = 0u;
                        } else if (ce->probed_now && ctx->pend_streak < 255u) {
                            ctx->pend_streak++;
                            ctx->pend_miss = 0u;
                        }
                        uint8_t req_sw = cfg->swap_confirm_frames;
                        if (ce->size_tier == (uint8_t)P0_TIER_1_SMALL && req_sw < 2u) req_sw = 2u;
                        if (ctx->pend_gid == ce->gid && ctx->pend_streak >= req_sw) {
                            ctx->telem_swaps++;
                            p0_commit_lock(ctx, ce, in->faces, n, 1, 0, is_new_fid, P0_OUT_FLAG_SWAPPED, out);
                            return;
                        }
                    } else if (ch_post_cross &&
                               ch_avg >= (int32_t)cfg->t_reacq_q15 &&
                               a_avg  >= (int32_t)cfg->t_reacq_q15 &&
                               p0_abs32(ch_avg - a_avg) < (int32_t)cfg->margin_q15 &&
                               !p0_a1a_separates(cfg, ae, ce)) {
                        p0_enter_conflict_pause(ctx, ae, ce, in->now_us, out);
                        return;
                    } else if (ce->probed_now && ctx->pend_gid == ce->gid) {
                        p0_clear_pending(ctx);
                    }
                } else {
                    /* Outside crossing window (Sony §4.6 FaceRecord registered-face self-correction):
                     *  - While active VIP is healthy (>= t_track), require BOTH ch_avg > t_lock,
                     *    sustained multi-frame average, swap_confirm_frames, AND extra non-crossing
                     *    stability shield (+0.050 = +1638 Q15 above delta_swap) so 1-frame spikes
                     *    or mild lookalikes NEVER steal lock, yet a genuine cold-lock mistake or
                     *    instantaneous scene flip self-corrects cleanly!
                     *  - If active VIP already fell below t_track or was A1A-vetoed, standard
                     *    delta_swap_q15 + t_lock_q15 allows rapid recovery. */
                    uint8_t sust_n = (cfg->avg_window >= 2u) ? 2u : 1u;
                    int act_healthy = (!ae->vetoed && a_avg >= (int32_t)cfg->t_track_q15) ? 1 : 0;
                    int32_t nc_delta = (int32_t)cfg->delta_swap_q15 + (act_healthy ? 1638 : 0);
                    int32_t nc_floor = (int32_t)cfg->t_lock_q15 +
                        ((ce->size_tier == (uint8_t)P0_TIER_1_SMALL) ? (int32_t)cfg->small_face_extra_q15 : 0);
                    int nc_swap_cond = (p0_tier_samples_ok(ctx, ce) &&
                                        ce->fresh_n >= sust_n &&
                                        ch_avg > nc_floor &&
                                        (ae->vetoed || ch_avg > a_avg + nc_delta)) ? 1 : 0;
                    if (nc_swap_cond) {
                        if (ctx->pend_gid != ce->gid || ctx->pend_person != ce->person) {
                            ctx->pend_gid       = ce->gid;
                            ctx->pend_person    = ce->person;
                            ctx->pend_prio_rank = ce->prio_rank;
                            ctx->pend_streak    = 1u;
                            ctx->pend_miss      = 0u;
                        } else if (ce->probed_now && ctx->pend_streak < 255u) {
                            ctx->pend_streak++;
                            ctx->pend_miss = 0u;
                        }
                        uint8_t req_sw = cfg->swap_confirm_frames;
                        if (ce->size_tier == (uint8_t)P0_TIER_1_SMALL && req_sw < 2u) req_sw = 2u;
                        if (ctx->pend_gid == ce->gid && ctx->pend_streak >= req_sw) {
                            ctx->telem_swaps++;
                            p0_commit_lock(ctx, ce, in->faces, n, 1, 0, is_new_fid, P0_OUT_FLAG_SWAPPED, out);
                            return;
                        }
                    } else if (ae->fresh_n >= sust_n && ce->fresh_n >= sust_n &&
                               ctx->slots[ce->slot_idx].total_valid_probes >= 2u &&
                               ch_avg >= (int32_t)cfg->t_lock_q15 &&
                               a_avg  >= (int32_t)cfg->t_lock_q15 &&
                               p0_abs32(ch_avg - a_avg) < (int32_t)cfg->margin_q15 &&
                               !p0_a1a_separates(cfg, ae, ce)) {
                        p0_enter_conflict_pause(ctx, ae, ce, in->now_us, out);
                        return;
                    } else if (ce->probed_now && ctx->pend_gid == ce->gid) {
                        p0_clear_pending(ctx);
                    }
                }
            }

            /* 3) Graded immediate auth pause on active GID deep-negative (P0 r3):
             *    - Inside an active crossing window: any deep-negative drop below t_track
             *      pauses blue-box auth immediately (preserving active_person & shadow_coast).
             *    - Outside crossing window (multi-face scene): if the active GID plunges to a
             *      graded deep-negative (< t_track after slot flush) AND either a strong same-ID
             *      challenger is already visible (>= t_lock) or another face is present with
             *      hard bystander plunge (< 0.150), immediately pause old auth and boost the
             *      challenger instead of holding a stale lock on Bystander B! */
            int strong_ch_ready = (best_ch >= 0 && evals[best_ch].avg_sim_q15 >= cfg->t_lock_q15) ? 1 : 0;
            int hard_multi_plunge = (n >= 2u && p0_obs_is_graded_deep_neg(cfg, ao) && act_avg < 4915) ? 1 : 0;
            if (ae->probed_now && ctx->active_deep_rej_streak >= 1u &&
                act_avg < cfg->t_track_q15 &&
                (ctx->cross_window_active || strong_ch_ready || hard_multi_plunge)) {
                p0_slot_eval_t dummy_ce;
                p0_zero_mem(&dummy_ce, sizeof(dummy_ce));
                dummy_ce.gid         = (best_ch >= 0) ? evals[best_ch].gid : ctx->cross_peer_gid;
                dummy_ce.avg_sim_q15 = (best_ch >= 0) ? evals[best_ch].avg_sim_q15 : P0_REID_SIM_INVALID;
                p0_enter_conflict_pause(ctx, ae, &dummy_ce, in->now_us, out);
                return;
            }

            /* 4) Revoke active VIP only after revoke_rej_streak consecutive failures */
            if (ctx->active_rej_streak >= cfg->revoke_rej_streak) {
                p0_slot_clear(&ctx->slots[ae->slot_idx]);
                p0_drop_to_unlocked(ctx, 1);
                ctx->telem_revokes++;
                out->out_flags |= P0_OUT_FLAG_REVOKED;
            } else {
                p0_shadow_anchor(&ctx->shadow, ao, in->faces, n, ctx->cross_peer_mask, 1, is_new_fid);
                out->state               = ctx->state;
                out->active_gid          = ctx->active_gid;
                out->active_person       = ctx->active_person;
                out->active_prio_rank    = ctx->active_prio_rank;
                out->active_avg_sim_q15  = act_avg;
                out->active_size_tier    = ae->size_tier;
                out->blue_box_authorized = 1u;
                if (ctx->cross_window_active) {
                    out->out_flags    |= P0_OUT_FLAG_CROSS_WINDOW | P0_OUT_FLAG_SCHED_BOOST;
                    out->boost_gids[0] = ctx->active_gid;
                    out->boost_gids[1] = ctx->cross_peer_gid;
                }
                return;
            }
        }
    }

    /* Phase 6D: UNLOCKED (unbiased multi-face cold sweep & cold lock) */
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
                if (c1 < 0 || evals[j].avg_sim_q15 > evals[c1].avg_sim_q15) {
                    c2 = c1; c1 = (int32_t)j;
                } else if (c2 < 0 || evals[j].avg_sim_q15 > evals[c2].avg_sim_q15) {
                    c2 = (int32_t)j;
                }
            }
            if (c1 >= 0 && c2 >= 0) {
                int32_t df = (int32_t)evals[c1].avg_sim_q15 - (int32_t)evals[c2].avg_sim_q15;
                if (df < (int32_t)cfg->margin_q15 && !p0_a1a_separates(cfg, &evals[c1], &evals[c2])) {
                    for (uint32_t j = 0u; j < eval_n; ++j) {
                        if (evals[j].person == p) evals[j].conflicted = 1u;
                    }
                    any_conflict = 1;
                    conf_g0 = evals[c1].gid;
                    conf_g1 = evals[c2].gid;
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
            if (!p0_tier_samples_ok(ctx, ev) && !p0_dual_strong_ok(cfg, ev)) continue;
            int16_t thr = (int16_t)(cfg->t_lock_q15 +
                ((ev->size_tier == (uint8_t)P0_TIER_1_SMALL) ? cfg->small_face_extra_q15 : 0));
            if (ev->avg_sim_q15 < thr) continue;
            if (best < 0 || p0_better_cand(cfg, ev, &evals[best])) best = (int32_t)i;
        }

        if (best >= 0) {
            const p0_slot_eval_t *we = &evals[best];
            int strong_margin = (we->avg_sec_q15 == P0_REID_SIM_INVALID) ||
                                (((int32_t)we->avg_sim_q15 - (int32_t)we->avg_sec_q15) >= ((int32_t)cfg->margin_q15 * 2));
            /* High-confidence 1-frame fast-lock also applies in multi-face scenes once cold sweep
             * has probed all faces and ZERO other faces approach t_track (unambiguous non-conflict).
             * P0 r3: Unified dual-model fast-lock also covers Tier-1 small faces ONLY when
             * p0_dual_strong_ok() passes with zero other contenders; single-model or borderline
             * small faces still strictly require 2 probes! */
            int no_other_contender = 1;
            for (uint32_t i = 0u; i < eval_n; ++i) {
                if ((int32_t)i == best) continue;
                if (evals[i].size_tier == (uint8_t)P0_TIER_0_DEGENERATE) continue;
                if (evals[i].fresh_n == 0u || evals[i].avg_sim_q15 >= cfg->t_track_q15) {
                    no_other_contender = 0;
                    break;
                }
            }
            int tier2_fast = (we->size_tier == (uint8_t)P0_TIER_2_NORMAL &&
                              (elig_vis == 1u || (no_other_contender && we->a1a_fresh_n > 0u)) &&
                              (int32_t)we->avg_sim_q15 >= ((int32_t)cfg->t_lock_q15 + (int32_t)cfg->fast_lock_bonus_q15) &&
                              strong_margin) ? 1 : 0;
            int tier1_fast = (we->size_tier == (uint8_t)P0_TIER_1_SMALL &&
                              (elig_vis == 1u || no_other_contender) &&
                              p0_dual_strong_ok(cfg, we)) ? 1 : 0;
            int is_fast_lock = (tier2_fast || tier1_fast) ? 1 : 0;
            uint8_t req_conf = is_fast_lock ? 1u : cfg->cold_confirm_frames;
            if (!is_fast_lock && we->size_tier == (uint8_t)P0_TIER_1_SMALL && req_conf < 2u) req_conf = 2u;

            if (is_fast_lock) {
                ctx->pend_gid    = we->gid;
                ctx->pend_person = we->person;
                ctx->pend_streak = req_conf;
            } else if (ctx->pend_gid != we->gid || ctx->pend_person != we->person) {
                ctx->pend_gid       = we->gid;
                ctx->pend_person    = we->person;
                ctx->pend_prio_rank = we->prio_rank;
                ctx->pend_streak    = 1u;
                ctx->pend_miss      = 0u;
            } else if (we->probed_now && ctx->pend_streak < 255u) {
                ctx->pend_streak++;
                ctx->pend_miss = 0u;
            }

            if (ctx->pend_gid == we->gid && ctx->pend_streak >= req_conf) {
                p0_commit_lock(ctx, we, in->faces, n, 0, 0, is_new_fid,
                               is_fast_lock ? P0_OUT_FLAG_FAST_LOCK : 0u, out);
                return;
            }
            out->out_flags    |= P0_OUT_FLAG_SCHED_BOOST;
            out->boost_gids[0] = we->gid;
        } else {
            if (ctx->pend_gid >= 0) {
                int32_t psi = p0_find_slot_by_gid(ctx, ctx->pend_gid);
                if (psi < 0 || ctx->slots[psi].probed_this_tick) {
                    p0_clear_pending(ctx);
                }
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
