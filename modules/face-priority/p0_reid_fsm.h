/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r2 -> P0 ReID FSM) Pure-C EL1 State Machine Header
 *
 * Bare-metal build contract (Nikon Z8 Cortex-A53 EL1):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Hard EL1 invariants:
 *   - ZERO floating-point types or instructions (pure fixed-point Q15 / integer geometry)
 *   - ZERO SIMD / NEON instructions
 *   - ZERO writable .data / .bss globals (all state lives in caller/heap p0_reid_fsm_ctx_t)
 *   - ZERO LL/SC instructions
 *   - Strict natural alignment on every struct field
 */
#ifndef P0_REID_FSM_H
#define P0_REID_FSM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Capacity & Fixed-Point Constants
 * ============================================================================ */

#define P0_REID_MAX_SLOTS            6u    /* Matches Z8 cand_cache[6] / FPST slots */
#define P0_REID_RING_CAP             3u    /* 1..3 valid-frame circular sliding avg */
#define P0_REID_MAX_GROUPS           26u   /* Matches Z8_MAX_GROUPS */
#define P0_REID_SIM_INVALID          (-32768)
#define P0_REID_RANK_NONE            255u

/* Default Q15 thresholds (32768 = 1.0) */
#define P0_DEF_T_LOCK_Q15            15073 /* 0.460 initial cold lock threshold */
#define P0_DEF_T_TRACK_Q15           11796 /* 0.360 continuous tracking floor (< t_lock) */
#define P0_DEF_DELTA_SWAP_Q15        3277  /* 0.100 cross-face swap hysteresis */
#define P0_DEF_T_REACQ_Q15           13762 /* 0.420 post-occlusion / crossing reacquisition */
#define P0_DEF_MARGIN_Q15            2621  /* 0.080 top1 - top2 & conflict margin */
#define P0_DEF_FAST_LOCK_BONUS_Q15   3277  /* +0.100 bonus for Tier-2 1-frame cold lock */
#define P0_DEF_CROSS_FLUSH_JUMP_Q15  6554  /* 0.200 post-crossing jump to flush pre-cross ring */

/* Default temporal, spatial, and Z8 Layer-0 (1024-normalized) size thresholds */
#define P0_DEF_MAX_AGE_MS            800u
#define P0_DEF_CROSS_WINDOW_MS       1000u
#define P0_DEF_AVG_WINDOW            3u
#define P0_DEF_SWAP_CONFIRM_FRAMES   2u
#define P0_DEF_COLD_CONFIRM_FRAMES   2u
#define P0_DEF_REVOKE_REJ_STREAK     3u
#define P0_DEF_DIST_MULT_Q4          40u   /* 2.5x face width in Q4 (40 / 16 = 2.5) */
#define P0_DEF_MAX_COAST_FRAMES      32u
#define P0_DEF_COLD_SWEEP_CAP        4u
#define P0_DEF_MIN_LV_PX             20u   /* Tier 0/1 boundary: < 20 LV px blocked */
#define P0_DEF_SMALL_LV_PX           68u   /* Tier 1/2 boundary: [20, 68) LV px small-face */
#define P0_DEF_MIN_IOD_PX            6u    /* Tier 0/1 IOD boundary: < 6 LV px blocked */
#define P0_DEF_SMALL_IOD_PX          26u   /* Tier 1/2 IOD boundary: < 26 LV px small-face */
#define P0_DEF_CROSS_PROX_Q4         24u   /* 1.5x avg box size proximity trigger */
#define P0_DEF_CONFLICT_PAUSE_MAX_MS 1500u

/* Gyro states (matches Z8_GYRO_STATE_*) */
#define P0_GYRO_STATIC               0u
#define P0_GYRO_PAN                  1u

/* ============================================================================
 * 2. Enums & Output Flags
 * ============================================================================ */

typedef enum p0_reid_state {
    P0_STATE_UNLOCKED       = 0u, /* No active VIP lock; cold acquisition */
    P0_STATE_LOCKED         = 1u, /* Active VIP locked; blue box authorized */
    P0_STATE_CONFLICT_PAUSE = 2u, /* Ambiguity pause: blue box paused, identity & shadow kept */
    P0_STATE_COASTING       = 3u  /* Target vanished: velocity-predicted shadow_coast active */
} p0_reid_state_t;

typedef enum p0_face_size_tier {
    P0_TIER_0_DEGENERATE    = 0u, /* < min_lv_px or IOD < min_iod_px: block cold lock & swap */
    P0_TIER_1_SMALL         = 1u, /* [min_lv_px, small_lv_px): >= 2 valid frames & confirm >= 2 */
    P0_TIER_2_NORMAL        = 2u  /* >= small_lv_px & IOD ok: allow 1-frame fast cold lock */
} p0_face_size_tier_t;

typedef enum p0_vip_policy {
    P0_VIP_POLICY_RANK      = 0u, /* Strict priority_rank ascending (Rank 0 > Rank 1) */
    P0_VIP_POLICY_BEST      = 1u  /* Highest similarity first */
} p0_vip_policy_t;

#define P0_OUT_FLAG_CROSS_WINDOW     (1u << 0)
#define P0_OUT_FLAG_SCHED_BOOST      (1u << 1)
#define P0_OUT_FLAG_CONFLICT_PAUSE   (1u << 2)
#define P0_OUT_FLAG_COASTING         (1u << 3)
#define P0_OUT_FLAG_COLD_SWEEP_HOLD  (1u << 4)
#define P0_OUT_FLAG_SWAPPED          (1u << 5)
#define P0_OUT_FLAG_REACQUIRED       (1u << 6)
#define P0_OUT_FLAG_PAN_RESET        (1u << 7)
#define P0_OUT_FLAG_GEN_RECYCLED     (1u << 8)
#define P0_OUT_FLAG_TELEPORT_REJ     (1u << 9)
#define P0_OUT_FLAG_REVOKED          (1u << 10)
#define P0_OUT_FLAG_FAST_LOCK        (1u << 11)
#define P0_OUT_FLAG_TIER0_BLOCKED    (1u << 12)
#define P0_OUT_FLAG_A1A_VETO_SEEN    (1u << 13)

/* ============================================================================
 * 3. Configuration, Input Observation, Output Decision & Heap Context
 * ============================================================================ */

typedef struct p0_reid_cfg {
    /* Four independent thresholds (Q15) */
    int16_t  t_lock_q15;
    int16_t  t_track_q15;
    int16_t  delta_swap_q15;
    int16_t  t_reacq_q15;

    /* Margin & fast-lock parameters (Q15) */
    int16_t  margin_q15;
    int16_t  fast_lock_bonus_q15;
    int16_t  small_face_extra_q15;
    int16_t  cross_flush_jump_q15;

    /* Temporal & sliding-average controls */
    uint16_t max_age_ms;
    uint16_t cross_window_ms;
    uint8_t  avg_window;          /* Clamped to 1..P0_REID_RING_CAP (1..3) */
    uint8_t  swap_confirm_frames; /* Clamped to 1..3 */
    uint8_t  cold_confirm_frames; /* Default 2 */
    uint8_t  revoke_rej_streak;   /* Default 3 */

    /* Spatial gate & shadow_coast controls */
    uint8_t  dist_mult_q4;        /* Q4 multiplier of face width (24=1.5x..48=3.0x) */
    uint8_t  max_coast_frames;    /* Default 32 */
    uint8_t  cold_sweep_cap;      /* Default 4 */
    uint8_t  vip_policy;          /* p0_vip_policy_t */

    /* Tiered small-face & inter-eye distance thresholds (1024-wide LV normalized) */
    uint16_t min_lv_px;
    uint16_t small_lv_px;
    uint16_t min_iod_px;
    uint16_t small_iod_px;

    /* Crossing geometry & conflict pause limit */
    uint16_t cross_prox_q4;       /* Q4 multiplier of avg box size (24 = 1.5x) */
    uint16_t conflict_pause_max_ms;
    uint8_t  allow_kin_reassoc;   /* 1 = allow unprobed spatial coast reassoc in tight gate */
    uint8_t  _pad[3];
} p0_reid_cfg_t;

_Static_assert(sizeof(p0_reid_cfg_t) == 44u, "p0_reid_cfg_t must be 44 B");

typedef struct p0_face_obs {
    int32_t  gid;             /* SubjectGroup.group_id (0..25) */
    uint32_t probe_fid;       /* SubjectDb frame_id when neural probe was captured */
    uint64_t probe_ts_us;     /* Probe timestamp (us); 0 -> uses tick now_us */
    uint16_t gen16;           /* Low 16 bits of SubjectGroup.generation_id */
    int16_t  cv_cx;           /* Face center X in CV coords (384x256 / 384x216) */
    int16_t  cv_cy;           /* Face center Y in CV coords */
    int16_t  cv_w;            /* Face width in CV coords */
    int16_t  cv_h;            /* Face height in CV coords */
    uint16_t lv_w;            /* Layer 0 LV width (0 -> derived from cv_w) */
    uint16_t lv_h;            /* Layer 0 LV height (0 -> derived from cv_h) */
    uint16_t iod_lv_px;       /* Inter-eye distance in LV px (0 if unavailable) */
    int16_t  fused_sim_q15;   /* Primary fused similarity Q15 (-32768 if invalid) */
    int16_t  second_sim_q15;  /* Runner-up gallery person Q15 (-32768 if single-person) */
    int16_t  fn_sim_q15;      /* FACENP V3 score Q15 (-32768 if not run) */
    int16_t  a1a_sim_q15;     /* A1A score Q15 (-32768 if not run) */
    int8_t   top_person;      /* Best gallery person idx (0..15), or -1 */
    uint8_t  prio_rank;       /* Priority rank of top_person (0 = highest, 255 = none) */
    uint8_t  has_probe;       /* 1 = neural probe ran on this face; 0 = geometry-only */
    uint8_t  tear_flag;       /* 1 = DMA tear detected (ignore for ring & streak!) */
    uint8_t  a1a_checked;     /* 1 = A1A cross-verify executed */
    uint8_t  a1a_vetoed;      /* 1 = A1A cross-verify vetoed FACENP match (fail-closed) */
    uint8_t  has_5pt_align;   /* 1 = 5-pt alignment input used */
    uint8_t  _pad;
} p0_face_obs_t;

_Static_assert(sizeof(p0_face_obs_t) == 48u, "p0_face_obs_t must be 48 B");

typedef struct p0_tick_in {
    uint64_t             now_us;
    uint32_t             frame_id;
    uint16_t             lv_frame_w; /* 1024 LCD / 1280 EVF (0 -> 1024) */
    uint16_t             cv_frame_w; /* 384 (0 -> 384) */
    uint8_t              gyro_state; /* P0_GYRO_STATIC or P0_GYRO_PAN */
    uint8_t              face_count; /* 0..P0_REID_MAX_SLOTS */
    uint8_t              _pad[2];
    const p0_face_obs_t *faces;
} p0_tick_in_t;

typedef struct p0_tick_out {
    int32_t  active_gid;
    int32_t  active_person;
    int32_t  boost_gids[2];
    int16_t  active_avg_sim_q15;
    int16_t  challenger_avg_q15;
    int16_t  pred_cx;
    int16_t  pred_cy;
    uint32_t out_flags;
    uint8_t  state;
    uint8_t  blue_box_authorized;
    uint8_t  active_prio_rank;
    uint8_t  active_size_tier;
} p0_tick_out_t;

_Static_assert(sizeof(p0_tick_out_t) == 32u, "p0_tick_out_t must be 32 B");

/* Internal per-probe ring sample (24 B) */
typedef struct p0_ring_sample {
    uint64_t ts_us;
    uint32_t probe_fid;
    int16_t  fused_sim_q15;
    int16_t  second_sim_q15;
    int16_t  fn_sim_q15;
    int16_t  a1a_sim_q15;
    int8_t   top_person;
    uint8_t  prio_rank;
    uint8_t  a1a_checked;
    uint8_t  a1a_vetoed;
} p0_ring_sample_t;

_Static_assert(sizeof(p0_ring_sample_t) == 24u, "p0_ring_sample_t must be 24 B");

/* Internal per-face sliding-average slot (112 B, 8B-aligned) */
typedef struct p0_face_slot {
    p0_ring_sample_t ring[P0_REID_RING_CAP];
    uint64_t         last_seen_ts_us;
    uint32_t         last_probe_fid;
    int32_t          gid;
    uint16_t         gen16;
    uint16_t         total_valid_probes;
    int16_t          cv_cx;
    int16_t          cv_cy;
    int16_t          cv_w;
    int16_t          cv_h;
    uint8_t          ring_head;
    uint8_t          ring_count;
    uint8_t          valid;
    uint8_t          size_tier;
    uint8_t          last_torn;
    uint8_t          last_a1a_vetoed;
    uint8_t          veto_streak;
    uint8_t          probed_this_tick;
} p0_face_slot_t;

_Static_assert(sizeof(p0_face_slot_t) == 112u, "p0_face_slot_t must be 112 B");

/* Spatio-temporal shadow_coast + bystander quarantine state (72 B) */
typedef struct p0_shadow_state {
    uint32_t bystander_mask;
    uint32_t quar_valid_mask;
    uint16_t quar_gen16[P0_REID_MAX_GROUPS];
    int16_t  cx_q2;
    int16_t  cy_q2;
    int16_t  ref_w;
    int16_t  ref_h;
    int8_t   vx_q2;
    int8_t   vy_q2;
    uint8_t  coast_age;
    uint8_t  valid;
} p0_shadow_state_t;

_Static_assert(sizeof(p0_shadow_state_t) == 72u, "p0_shadow_state_t must be 72 B");

/* Master heap-allocated worker FSM context (zero static globals in ROM!) */
typedef struct p0_reid_fsm_ctx {
    p0_reid_cfg_t    cfg;
    uint32_t         last_frame_id;
    p0_face_slot_t   slots[P0_REID_MAX_SLOTS];
    p0_shadow_state_t shadow;

    /* Active VIP & hysteresis state */
    uint64_t         cross_start_ts_us;
    uint64_t         cross_last_touch_ts_us;
    uint64_t         conflict_start_ts_us;
    int32_t          active_gid;
    int32_t          last_vip_gid;
    int32_t          active_person;
    int32_t          cross_peer_gid;
    uint32_t         cross_peer_mask;
    int32_t          pend_gid;
    int32_t          pend_person;
    int16_t          last_active_avg_q15;
    uint16_t         active_gen16;
    uint8_t          state;
    uint8_t          active_prio_rank;
    uint8_t          active_gen_valid;
    uint8_t          active_rej_streak;
    uint8_t          pend_streak;
    uint8_t          pend_miss;
    uint8_t          pend_prio_rank;
    uint8_t          cross_window_active;
    uint8_t          conflict_miss_streak;
    uint8_t          inited;
    uint8_t          active_deep_rej_streak;
    uint8_t          _pad_state;

    /* Compact telemetry counters */
    uint32_t         telem_swaps;
    uint32_t         telem_conflict_pauses;
    uint32_t         telem_revokes;
    uint32_t         telem_cross_events;
    uint32_t         telem_reacqs;
    uint32_t         telem_tear_skips;
    uint32_t         telem_dup_skips;
    uint32_t         telem_pan_resets;
    uint32_t         telem_gen_recycles;
    uint32_t         telem_teleports;
} p0_reid_fsm_ctx_t;

_Static_assert((sizeof(p0_reid_fsm_ctx_t) & 7u) == 0u, "p0_reid_fsm_ctx_t must be 8B aligned");

/* ============================================================================
 * 4. Pure-C EL1 Public API
 * ============================================================================ */

void p0_reid_cfg_default(p0_reid_cfg_t *cfg);

void p0_reid_fsm_init(p0_reid_fsm_ctx_t *ctx, const p0_reid_cfg_t *cfg);

void p0_reid_fsm_reset(p0_reid_fsm_ctx_t *ctx);

uint8_t p0_reid_classify_face_tier(
    const p0_reid_cfg_t *cfg,
    uint16_t             lv_w,
    uint16_t             lv_h,
    uint16_t             iod_lv_px,
    uint16_t             lv_frame_w
);

void p0_reid_fsm_step(
    p0_reid_fsm_ctx_t  *ctx,
    const p0_tick_in_t *in,
    p0_tick_out_t      *out
);

#ifdef __cplusplus
}
#endif

#endif /* P0_REID_FSM_H */
