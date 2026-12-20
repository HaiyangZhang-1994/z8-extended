/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 BODYNP V1 + P0 Re-ID 5-Regime Multimodal State Machine ABI
 *
 * Pure freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align).
 *
 * Bare-metal Cortex-A53 EL1 contract:
 *   - Pure C11, ZERO FP, ZERO SIMD, ZERO writable .data/.bss globals, ZERO LL/SC, ZERO libc
 *   - When body_in == NULL or body_count == 0, behaves 100% identically to pure-face p0_reid_fsm.c
 *   - 5-Regime Fusion:
 *       0. P0_MOD_FACE_PRIMARY   : Clear frontal face drives lock; safe silent VIP torso EMA refresh
 *       1. P0_MOD_SIDE_FUSED     : Profile/head-down/emerging face + BODYNP + motion fusion
 *       2. P0_MOD_BACK_BODY_HOLD : Back-turned/no-face short-term BODYNP hold (<= 1.5-2.5 s hard cap)
 *       3. P0_MOD_CLOTH_AMBIG    : Dual-signal similar-clothing circuit-breaker -> conservative pause
 *       4. Face Re-Confirmation  : Re-emerging face must confirm VIP; Face Veto ALWAYS overrides BODYNP
 */
#ifndef P0_REID_BODY_FSM_H
#define P0_REID_BODY_FSM_H

#include <stddef.h>
#include <stdint.h>
#include "z8_bodynp_abi.h"
#include "z8_bodynp_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Base P0 ReID FSM Constants (100% Parity with phase2_merge p0_reid_fsm.h)
 * ============================================================================ */

#define P0_REID_MAX_SLOTS            6u
#define P0_REID_RING_CAP             3u
#define P0_REID_MAX_GROUPS           26u
#define P0_REID_SIM_INVALID          (-32768)
#define P0_REID_RANK_NONE            255u

#define P0_DEF_T_LOCK_Q15            15073 /* 0.460 */
#define P0_DEF_T_TRACK_Q15           11796 /* 0.360 */
#define P0_DEF_DELTA_SWAP_Q15        3277  /* 0.100 */
#define P0_DEF_T_REACQ_Q15           13762 /* 0.420 */
#define P0_DEF_MARGIN_Q15            2621  /* 0.080 */
#define P0_DEF_FAST_LOCK_BONUS_Q15   3277  /* +0.100 */
#define P0_DEF_CROSS_FLUSH_JUMP_Q15  6554  /* 0.200 */

#define P0_DEF_MAX_AGE_MS            800u
#define P0_DEF_CROSS_WINDOW_MS       1000u
#define P0_DEF_AVG_WINDOW            3u
#define P0_DEF_SWAP_CONFIRM_FRAMES   2u
#define P0_DEF_COLD_CONFIRM_FRAMES   2u
#define P0_DEF_REVOKE_REJ_STREAK     3u
#define P0_DEF_DIST_MULT_Q4          40u   /* 2.5x */
#define P0_DEF_MAX_COAST_FRAMES      32u
#define P0_DEF_COLD_SWEEP_CAP        4u
#define P0_DEF_MIN_LV_PX             20u
#define P0_DEF_SMALL_LV_PX           68u
#define P0_DEF_MIN_IOD_PX            6u
#define P0_DEF_SMALL_IOD_PX          26u
#define P0_DEF_CROSS_PROX_Q4         24u
#define P0_DEF_CONFLICT_PAUSE_MAX_MS 1500u

#define P0_GYRO_STATIC               0u
#define P0_GYRO_PAN                  1u

/* ============================================================================
 * 2. Enums & Output Flags (Original 14 + BODYNP Multimodal Extension Flags)
 * ============================================================================ */

typedef enum p0_reid_state {
    P0_STATE_UNLOCKED       = 0u,
    P0_STATE_LOCKED         = 1u,
    P0_STATE_CONFLICT_PAUSE = 2u,
    P0_STATE_COASTING       = 3u
} p0_reid_state_t;

typedef enum p0_face_size_tier {
    P0_TIER_0_DEGENERATE    = 0u,
    P0_TIER_1_SMALL         = 1u,
    P0_TIER_2_NORMAL        = 2u
} p0_face_size_tier_t;

typedef enum p0_vip_policy {
    P0_VIP_POLICY_RANK      = 0u,
    P0_VIP_POLICY_BEST      = 1u
} p0_vip_policy_t;

typedef enum p0_modality_regime {
    P0_MOD_FACE_PRIMARY    = 0u, /* Frontal face dominant + safe silent torso EMA refresh */
    P0_MOD_SIDE_FUSED      = 1u, /* Profile/head-down/emerging: face + BODYNP + motion    */
    P0_MOD_BACK_BODY_HOLD  = 2u, /* Back-turned/no-face: timed BODYNP hold (<= 2.5 s)     */
    P0_MOD_CLOTH_AMBIG     = 3u, /* Similar clothing dual-signal gate -> conservative     */
    P0_MOD_FACE_RECONFIRM  = 4u  /* Re-emerging face confirmed VIP, exited body-hold      */
} p0_modality_regime_t;

#define P0_OUT_FLAG_CROSS_WINDOW      (1u << 0)
#define P0_OUT_FLAG_SCHED_BOOST       (1u << 1)
#define P0_OUT_FLAG_CONFLICT_PAUSE    (1u << 2)
#define P0_OUT_FLAG_COASTING          (1u << 3)
#define P0_OUT_FLAG_COLD_SWEEP_HOLD   (1u << 4)
#define P0_OUT_FLAG_SWAPPED           (1u << 5)
#define P0_OUT_FLAG_REACQUIRED        (1u << 6)
#define P0_OUT_FLAG_PAN_RESET         (1u << 7)
#define P0_OUT_FLAG_GEN_RECYCLED      (1u << 8)
#define P0_OUT_FLAG_TELEPORT_REJ      (1u << 9)
#define P0_OUT_FLAG_REVOKED           (1u << 10)
#define P0_OUT_FLAG_FAST_LOCK         (1u << 11)
#define P0_OUT_FLAG_TIER0_BLOCKED     (1u << 12)
#define P0_OUT_FLAG_A1A_VETO_SEEN     (1u << 13)
/* BODYNP V1 Multimodal Extension Flags */
#define P0_OUT_FLAG_BODY_TPL_UPDATED  (1u << 16)
#define P0_OUT_FLAG_BODY_ASSIST       (1u << 17)
#define P0_OUT_FLAG_BODY_HOLD         (1u << 18)
#define P0_OUT_FLAG_BODY_CLOTH_AMBIG  (1u << 19)
#define P0_OUT_FLAG_BODY_HOLD_TIMEOUT (1u << 20)
#define P0_OUT_FLAG_FACE_RECONFIRMED  (1u << 21)
#define P0_OUT_FLAG_FACE_VETO_REVOKE  (1u << 22)
#define P0_OUT_FLAG_BODY_HD_ZOOM_GATE (1u << 23) /* Track F/H: min_body_lv_h=64 active under HD Local-Zoom */
#define P0_OUT_FLAG_KIN_UNVERIFIED    (1u << 24) /* Track 5 Tier-1: motion-only kin reassoc awaiting HD verify */

/* Per-tick input flags (p0_tick_in_t.tick_flags; 0 = legacy default behavior) */
#define P0_TICK_FLAG_HD_ZOOM_ACTIVE   (1u << 0)  /* Active People HD Local-Zoom (lowers min_body_lv_h -> 64 px) */

/* ============================================================================
 * 3. Base Face Structs + BODYNP Fusion Config & Observation Structs
 * ============================================================================ */

typedef struct p0_reid_cfg {
    int16_t  t_lock_q15;
    int16_t  t_track_q15;
    int16_t  delta_swap_q15;
    int16_t  t_reacq_q15;
    int16_t  margin_q15;
    int16_t  fast_lock_bonus_q15;
    int16_t  small_face_extra_q15;
    int16_t  cross_flush_jump_q15;
    uint16_t max_age_ms;
    uint16_t cross_window_ms;
    uint8_t  avg_window;
    uint8_t  swap_confirm_frames;
    uint8_t  cold_confirm_frames;
    uint8_t  revoke_rej_streak;
    uint8_t  dist_mult_q4;
    uint8_t  max_coast_frames;
    uint8_t  cold_sweep_cap;
    uint8_t  vip_policy;
    uint16_t min_lv_px;
    uint16_t small_lv_px;
    uint16_t min_iod_px;
    uint16_t small_iod_px;
    uint16_t cross_prox_q4;
    uint16_t conflict_pause_max_ms;
    uint8_t  allow_kin_reassoc;
    uint8_t  _pad[3];
} p0_reid_cfg_t;

_Static_assert(sizeof(p0_reid_cfg_t) == 44u, "p0_reid_cfg_t must be 44 B");

/* BODYNP V1 multimodal fusion configuration (32 B, pure Q15 / integer) */
typedef struct p0_body_cfg {
    int16_t  t_body_keep_q15;     /* Min BODYNP cos to hold / fuse (default 17039 = 0.52)     */
    int16_t  t_body_reacq_q15;    /* Min BODYNP cos for unprobed reacq (default 19005 = 0.58) */
    int16_t  t_cloth_hist_q15;    /* Dual-signal cloth hist gate (default 16384 = 0.50)       */
    int16_t  t_cloth_emb_q15;     /* Dual-signal pre-cross emb gate (default 17039 = 0.52)    */
    int16_t  margin_body_q15;     /* Min top1 - top2 BODYNP margin (default 3277 = 0.10)      */
    int16_t  t_face_lost_q15;     /* Face below this enters back-hold regime (default 7209=0.22) */
    int16_t  tpl_min_fn_q15;      /* Min FN score to allow silent torso EMA (21299 = 0.65)    */
    int16_t  tpl_min_a1a_q15;     /* Min A1A score to allow silent torso EMA (25559 = 0.78)   */
    uint16_t max_back_hold_ms;    /* Hard cap on back-turned BODYNP hold (default 2500 ms)    */
    uint16_t min_body_lv_h;       /* Min Layer-0 body height px in full-frame (default 96)    */
    uint16_t body_dist_mult_q4;   /* Spatial gate in Q4 of ref_w during body hold (48 = 3.0x) */
    uint8_t  enable;              /* 1 = enable BODYNP fusion, 0 = pure Face P0 FSM           */
    uint8_t  face_veto_streak;    /* Consecutive face_hard_reject frames to force revoke (2)  */
    uint16_t min_body_lv_h_hd_zoom;/* Min Layer-0 body height px under HD Zoom (default 64!)  */
    uint8_t  _pad[6];
} p0_body_cfg_t;

_Static_assert(sizeof(p0_body_cfg_t) == 32u, "p0_body_cfg_t must be 32 B");

typedef struct p0_face_obs {
    int32_t  gid;
    uint32_t probe_fid;
    uint64_t probe_ts_us;
    uint16_t gen16;
    int16_t  cv_cx;
    int16_t  cv_cy;
    int16_t  cv_w;
    int16_t  cv_h;
    uint16_t lv_w;
    uint16_t lv_h;
    uint16_t iod_lv_px;
    int16_t  fused_sim_q15;
    int16_t  second_sim_q15;
    int16_t  fn_sim_q15;
    int16_t  a1a_sim_q15;
    int8_t   top_person;
    uint8_t  prio_rank;
    uint8_t  has_probe;
    uint8_t  tear_flag;
    uint8_t  a1a_checked;
    uint8_t  a1a_vetoed;
    uint8_t  has_5pt_align;
    uint8_t  _pad;
} p0_face_obs_t;

_Static_assert(sizeof(p0_face_obs_t) == 48u, "p0_face_obs_t must be 48 B");

/* Optional read-only BODYNP per-candidate observation (NULL -> 100% pure Face P0 FSM) */
typedef struct p0_body_obs {
    int32_t        gid;               /* SubjectGroup.group_id                              */
    uint16_t       gen16;             /* generation_id low 16 bits                          */
    uint16_t       body_lv_h;         /* Layer-0 body height px (< min_body_lv_h -> ignore) */
    int16_t        cv_cx;             /* Body/head center X in CV coords (for back-turned)  */
    int16_t        cv_cy;             /* Body/head center Y in CV coords                    */
    int16_t        cv_w;              /* Reference head/face-equiv width in CV coords       */
    int16_t        cv_h;              /* Reference height in CV coords                      */
    int16_t        body_sim_q15;      /* Q15 cosine vs VIP session torso tpl (-32768=none)  */
    int16_t        peer_hist_max_q15; /* Max pure-int 3-stripe cloth hist cos vs peer       */
    int16_t        peer_emb_max_q15;  /* Max pre-cross BODYNP emb cos vs peer               */
    uint8_t        has_body_probe;    /* 1 = valid recent BODYNP probe (<= 300 ms)          */
    uint8_t        cloth_ambig_flag;  /* 1 = CPU2 dual-signal cloth gate already flagged    */
    const int8_t  *emb_q7;            /* Optional 64-D Q7 embedding for VIP EMA / cosine    */
    const uint8_t *cloth_sig;         /* Optional 20 B cloth signature for VIP EMA          */
} p0_body_obs_t;

typedef struct p0_tick_in {
    uint64_t             now_us;
    uint32_t             frame_id;
    uint16_t             lv_frame_w;
    uint16_t             cv_frame_w;
    uint8_t              gyro_state;
    uint8_t              face_count;
    uint8_t              body_count; /* 0..P0_REID_MAX_SLOTS (0 -> pure Face P0 FSM) */
    uint8_t              tick_flags; /* P0_TICK_FLAG_* (0 = legacy default behavior) */
    const p0_face_obs_t *faces;
    const p0_body_obs_t *bodies;     /* NULL -> 100% pure Face P0 FSM                */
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
    /* Multimodal telemetry extension */
    uint8_t  modality_regime;        /* p0_modality_regime_t */
    uint8_t  cloth_ambig_active;
    int16_t  active_body_sim_q15;
    uint32_t back_hold_elapsed_ms;
} p0_tick_out_t;

_Static_assert(sizeof(p0_tick_out_t) == 40u, "p0_tick_out_t must be 40 B");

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

/* Master 5-Regime Multimodal FSM Context (Heap/Caller Resident; 0 Static Globals!) */
typedef struct p0_reid_body_ctx {
    p0_reid_cfg_t     cfg;
    uint32_t          last_frame_id;
    p0_face_slot_t    slots[P0_REID_MAX_SLOTS];
    p0_shadow_state_t shadow;

    /* Base Face P0 state */
    uint64_t          cross_start_ts_us;
    uint64_t          cross_last_touch_ts_us;
    uint64_t          conflict_start_ts_us;
    int32_t           active_gid;
    int32_t           last_vip_gid;
    int32_t           active_person;
    int32_t           cross_peer_gid;
    uint32_t          cross_peer_mask;
    int32_t           pend_gid;
    int32_t           pend_person;
    int16_t           last_active_avg_q15;
    uint16_t          active_gen16;
    uint8_t           state;
    uint8_t           active_prio_rank;
    uint8_t           active_gen_valid;
    uint8_t           active_rej_streak;
    uint8_t           pend_streak;
    uint8_t           pend_miss;
    uint8_t           pend_prio_rank;
    uint8_t           cross_window_active;
    uint8_t           conflict_miss_streak;
    uint8_t           inited;
    uint8_t           active_deep_rej_streak;
    uint8_t           kin_unverified; /* 1 = motion-only kin reassoc awaiting dual-model HD verify */

    uint32_t          telem_swaps;
    uint32_t          telem_conflict_pauses;
    uint32_t          telem_revokes;
    uint32_t          telem_cross_events;
    uint32_t          telem_reacqs;
    uint32_t          telem_tear_skips;
    uint32_t          telem_dup_skips;
    uint32_t          telem_pan_resets;
    uint32_t          telem_gen_recycles;
    uint32_t          telem_teleports;

    /* BODYNP V1 Multimodal Extension State (Session-temporary; NEVER in GalleryV2!) */
    p0_body_cfg_t     body_cfg;
    z8_body_mbox_tpl_t vip_tpl;       /* 128 B session-temp VIP torso template */
    uint64_t          back_hold_start_ts_us;
    uint8_t           back_hold_active;
    uint8_t           body_assist_active;
    uint8_t           body_face_reject_streak;
    uint8_t           last_regime;
    uint32_t          telem_body_tpl_updates;
    uint32_t          telem_body_side_fuses;
    uint32_t          telem_body_back_holds;
    uint32_t          telem_body_cloth_ambigs;
    uint32_t          telem_body_hold_timeouts;
    uint32_t          telem_body_face_reconfirms;
    uint32_t          telem_body_face_veto_revokes;
} p0_reid_body_ctx_t;

_Static_assert((sizeof(p0_reid_body_ctx_t) & 7u) == 0u, "p0_reid_body_ctx_t must be 8B aligned");

/* ============================================================================
 * 4. Public API
 * ============================================================================ */

void p0_reid_cfg_default(p0_reid_cfg_t *cfg);
void p0_body_cfg_default(p0_body_cfg_t *bcfg);
void p0_body_cfg_compact89k_prod(p0_body_cfg_t *bcfg);

void p0_reid_body_fsm_init(
    p0_reid_body_ctx_t  *ctx,
    const p0_reid_cfg_t *cfg,
    const p0_body_cfg_t *bcfg
);

void p0_reid_body_fsm_reset(p0_reid_body_ctx_t *ctx);

uint8_t p0_reid_classify_face_tier(
    const p0_reid_cfg_t *cfg,
    uint16_t             lv_w,
    uint16_t             lv_h,
    uint16_t             iod_lv_px,
    uint16_t             lv_frame_w
);

void p0_reid_body_fsm_step(
    p0_reid_body_ctx_t *ctx,
    const p0_tick_in_t *in,
    p0_tick_out_t      *out
);

#ifdef __cplusplus
}
#endif

#endif /* P0_REID_BODY_FSM_H */
