/* SPDX-License-Identifier: GPL-3.0-only
 * z8_bird_adaptive_fsm.h — Freestanding Pure-Integer C11 EL1 Asymmetric Dual-NPU Bird AF FSM
 *
 * Strictly zero floating-point, zero SIMD, zero LL-SC, zero writable .data/.bss, zero malloc.
 * Target: Nikon Z8 (EXPEED 7 ARM64 Cortex-A53 EL1, C 4.71r6c15) + Host ASan/UBSan/TSan.
 *
 * Series 41 Track 4 Rehabilitation — Asymmetric Dual-NPU Regime & Gate:
 *   1. Strict 128-byte persistent ABI: _Static_assert(sizeof(z8_bafsm_state_t) == 128u) unchanged,
 *      with byte-identical field offsets +0x00..+0x65 for live BHAF @ +0x180 probe compatibility.
 *   2. Asymmetric Dual-Regime Behavior:
 *        - Idle (Silent Pre-Warm):
 *            IPU0 weak cues (>=430) and Whole5 (cls=5, >400) silently steer next_crop HD zoom
 *            pre-warming (Z8_BAFSM_FLAG_IDLE_SILENT_PREWARM) with ZERO unconfirmed box flicker
 *            before Core 2 confirms. Idle locks only upon Core 2 confirmation.
 *        - AF-ON (Frame-1 Fast-Lock):
 *            Accepts Core 2 HD primary (source != 0: HEAD >800, Body >=650, or IPU0-corroborated)
 *            AND strong IPU0 primary (HEAD >800, Body >=701, or structurally supported Body >600)
 *            for immediate frame-1 acquisition (fixes j7/j8 strong_acq ignoring c2_raw).
 *            Includes structurally supported soft-Head fallback (>600) only when Tier-1 is empty,
 *            and clean 2-frame ACQUIRE confirmation for borderline candidates.
 *   3. Fixed Eye-Veto v2 + Dual-Source XED Validation:
 *        - Removes the broken (c2_has_head && max_c2_eye_raw < 340u) clause that falsely vetoed
 *          real IPU0/merged eyes inside Core-2-confirmed bird heads.
 *        - Checks BOTH IPU0 primary_raw AND Core 2 aux_pool_raw for soft heads (>=420) in XED.
 *   4. Preserves all 7-State Adaptive-Zoom FSM features:
 *        SEARCH -> ACQUIRE -> TRACK_BODY -> TRACK_HEAD -> TRACK_EYE + OCCL_HOLD + LOCAL_RESEARCH,
 *        Q8 adaptive crop zoom (256=1.0x..1024=4.0x), Panasonic S5 AF zone + 14x14 tiny-eye floor.
 */
#ifndef Z8_BIRD_ADAPTIVE_FSM_H
#define Z8_BIRD_ADAPTIVE_FSM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_BAFSM_W_NET     384
#define Z8_BAFSM_H_NET     256
#define Z8_BAFSM_MAX_DETS  32u

/* Canonical Nikon 744 Bird Class IDs */
#define Z8_BCLS_BODY       0u
#define Z8_BCLS_HEAD       1u
#define Z8_BCLS_REYE       2u
#define Z8_BCLS_LEYE       3u
#define Z8_BCLS_FULLBODY   4u
#define Z8_BCLS_BODYAUX    5u  /* Whole5 cue class */

/* Expanded 7-State Tracking FSM */
#define Z8_BAFSM_SEARCH          0u
#define Z8_BAFSM_ACQUIRE         1u
#define Z8_BAFSM_TRACK_BODY      2u
#define Z8_BAFSM_TRACK_HEAD      3u
#define Z8_BAFSM_TRACK_EYE       4u
#define Z8_BAFSM_OCCL_HOLD       5u
#define Z8_BAFSM_LOCAL_RESEARCH  6u

/* Active Part Output */
#define Z8_BAFSM_PART_NONE       0u
#define Z8_BAFSM_PART_BODY       1u
#define Z8_BAFSM_PART_HEAD       2u
#define Z8_BAFSM_PART_EYE        3u
#define Z8_BAFSM_PART_HOLD_BODY  4u

/* Q8 Fixed-Point Zoom Constants (256 = 1.00x) */
#define Z8_BAFSM_ZOOM_1X         256u
#define Z8_BAFSM_ZOOM_1P5X       384u
#define Z8_BAFSM_ZOOM_2X         512u
#define Z8_BAFSM_ZOOM_LCD_CAP    683u  /* 2.67x LCD Layer 0 (1024/384) native ceiling */
#define Z8_BAFSM_ZOOM_EVF_CAP    853u  /* 3.33x EVF Layer 0 (1280/384) native ceiling */
#define Z8_BAFSM_ZOOM_HD_CAP    1024u  /* 4.00x HD ceiling (body_w < 40 on 384x256)   */

/* Crop Zoom Operating Modes */
#define Z8_BAFSM_CROP_ADAPTIVE_FULL      0u /* Size + Velocity + Reversal + Post-Occl ramp */
#define Z8_BAFSM_CROP_ADAPTIVE_SIZE_ONLY 1u /* Size-driven curve only                      */
#define Z8_BAFSM_CROP_FIXED_ZOOM         2u /* Fixed zoom = fixed_zoom_q8 (256 / 512 / ...)*/

/* Output & AF-Zone Flags */
#define Z8_BAFSM_FLAG_HAS_PRIMARY            (1u << 0)
#define Z8_BAFSM_FLAG_HAS_HEAD               (1u << 1)
#define Z8_BAFSM_FLAG_HAS_EYE                (1u << 2)
#define Z8_BAFSM_FLAG_RIGHT_EYE              (1u << 3)
#define Z8_BAFSM_FLAG_HOLD_ONLY              (1u << 4)
#define Z8_BAFSM_FLAG_LOCAL_RESEARCH         (1u << 5)
#define Z8_BAFSM_FLAG_REVERSAL_WIDEN         (1u << 6)
#define Z8_BAFSM_FLAG_POST_OCCL_RAMP         (1u << 7)
#define Z8_BAFSM_FLAG_SKIP_DOWNSTREAM_SHRINK (1u << 8) /* Protect 14x14 tiny-eye PDAF floor in Hook B1 */
#define Z8_BAFSM_FLAG_DEPTH_FREEZE           (1u << 9)
#define Z8_BAFSM_FLAG_EYE_TO_HEAD_FALLBACK   (1u << 10)
#define Z8_BAFSM_FLAG_MAMMAL_VETOED          (1u << 11)
#define Z8_BAFSM_FLAG_IDLE_SILENT_PREWARM    (1u << 12) /* Idle weak/Whole5 cue steered next_crop, 0 flicker */
#define Z8_BAFSM_FLAG_C2_FAST_LOCK           (1u << 13) /* AF-ON frame-1 fast-lock via Core 2 HD primary */
#define Z8_BAFSM_FLAG_ASYM_DUAL_ACTIVE       (1u << 14) /* Asymmetric dual-regime arbitration active */

/* Detection Record (canonical 384x256 CV space, exact 12 B) */
typedef struct z8_bafsm_det {
    int16_t  cx;
    int16_t  cy;
    int16_t  w;
    int16_t  h;
    int16_t  score;   /* 0..1000 */
    uint8_t  cls;     /* Z8_BCLS_* */
    uint8_t  source;  /* 0=primary IPU0, 1=core2_full, 2=core2_crop */
} z8_bafsm_det_t;

_Static_assert(sizeof(z8_bafsm_det_t) == 12u, "z8_bafsm_det_t must be 12 B");

typedef struct z8_bafsm_bnp2 {
    int16_t  bird_logit_q8;  /* BIRDNP_V2 logit[0] * 256 */
    uint8_t  valid;          /* 1 if BIRDNP_V2 score available */
    uint8_t  crop_luma;      /* 0..255 */
    uint8_t  crop_luma_std;  /* 0..255 */
    uint8_t  frame_luma;     /* 0..255 (<58 bypasses daylight veto) */
} z8_bafsm_bnp2_t;

/* Crop window in 384x256 CV coordinates (strictly clamped, 3:2 aspect locked) */
typedef struct z8_bafsm_crop {
    int16_t  x0;
    int16_t  y0;
    int16_t  w;
    int16_t  h;
    uint16_t zoom_q8;        /* Active crop zoom in Q8 (256=1.0x .. 1024=4.0x) */
    uint16_t target_zoom_q8; /* Instantaneous desired zoom before filter */
    uint8_t  patrol_tile;    /* 0..4 during SEARCH (0=Center2x, 1..4=Quad60) */
    uint8_t  is_patrol;      /* 1 if SEARCH patrol tile, 0 if target-centered */
    uint16_t _pad;
} z8_bafsm_crop_t;

typedef struct z8_bafsm_cfg {
    uint8_t  af_on;                  /* 0=Idle (800/801 silent pre-warm), 1=AF-ON (600/400 fast-lock) */
    uint8_t  verify_borderline_n;    /* default 2 distinct infer_seq frames */
    uint8_t  body_ttl;               /* default 3 OCCL_HOLD frames */
    uint8_t  head_ttl;               /* default 2 frames */
    uint8_t  eye_ttl;                /* default 1 frame */
    uint8_t  local_research_ttl;     /* default 4 LOCAL_RESEARCH frames */
    uint8_t  enable_hysteresis;      /* default 1 */
    uint8_t  enable_dyn_bnp2;        /* default 1 */
    uint8_t  enable_xed_invalid;     /* default 1 */
    uint8_t  crop_mode;              /* Z8_BAFSM_CROP_* */
    uint8_t  reacq_hold_frames;      /* default 2 frames capped at <=1.5x after occl/rev */
    uint8_t  pred_lead_q4;           /* default 16 (=1.0 frame predictive lead) */
    uint16_t max_zoom_q8;            /* Dynamic source cap (LCD/EVF/HD & bundle in_w) */
    uint16_t fixed_zoom_q8;          /* Used only when crop_mode == FIXED_ZOOM */
    uint16_t zoom_deadband_q8;       /* default 28 (~0.11x hysteresis) */
    uint16_t zoom_in_max_step_q8;    /* default 32 (~0.125x max zoom-in/frame) */
    uint16_t occl_widen_zoom_q8;     /* default 384 (1.50x widen cap) */
    uint8_t  enable_asym_dual;       /* default 1: Series 41 asymmetric dual-regime FSM */
    uint8_t  is_zoom_1x;             /* 1 if Core 2 ROI is unzoomed full-frame (~1.0x), 0 if HD zoom */
} z8_bafsm_cfg_t;

/* Compact 128-byte persistent 7-state FSM context (embeds directly inside BHAF @ +0x180!) */
typedef struct z8_bafsm_state {
    uint32_t       last_infer_seq;     /* +0x00 */
    uint32_t       cand_last_seq;      /* +0x04 */
    z8_bafsm_det_t cand_box;           /* +0x08..+0x13 */
    z8_bafsm_det_t body_box;           /* +0x14..+0x1F */
    z8_bafsm_det_t head_box;           /* +0x20..+0x2B */
    z8_bafsm_det_t eye_box;            /* +0x2C..+0x37 */
    int16_t        vel_x_q4;           /* +0x38 */
    int16_t        vel_y_q4;           /* +0x3A */
    int16_t        anchor_cx;          /* +0x3C */
    int16_t        anchor_cy;          /* +0x3E */
    int16_t        pred_cx;            /* +0x40 */
    int16_t        pred_cy;            /* +0x42 */
    int16_t        next_crop_x0;       /* +0x44: cached next crop window for select_hd_crop */
    int16_t        next_crop_y0;       /* +0x46 */
    int16_t        next_crop_w;        /* +0x48 */
    int16_t        next_crop_h;        /* +0x4A */
    uint16_t       cur_zoom_q8;        /* +0x4C: current smoothed crop zoom (256..1024) */
    uint16_t       last_target_zoom_q8;/* +0x4E */
    uint8_t        state;              /* +0x50: Z8_BAFSM_* (0..6) */
    uint8_t        has_last_seq;       /* +0x51 */
    uint8_t        has_cand;           /* +0x52 */
    uint8_t        cand_confirm_cnt;   /* +0x53 */
    uint8_t        has_body;           /* +0x54 */
    uint8_t        has_head;           /* +0x55 */
    uint8_t        has_eye;            /* +0x56 */
    uint8_t        has_anchor;         /* +0x57 */
    uint8_t        eye_side;           /* +0x58: 2=REye, 3=LEye, 0=none */
    uint8_t        eye_switch_cnt;     /* +0x59 */
    uint8_t        body_miss;          /* +0x5A */
    uint8_t        head_miss;          /* +0x5B */
    uint8_t        eye_miss;           /* +0x5C */
    uint8_t        local_research_cnt; /* +0x5D */
    uint8_t        patrol_idx;         /* +0x5E: 0..4 XhdXySearch 5-tile patrol */
    uint8_t        stable_frames;      /* +0x5F */
    uint8_t        reacq_cooldown;     /* +0x60 */
    uint8_t        allow_hys_latched;  /* +0x61 */
    uint8_t        prev_had_eye;       /* +0x62 */
    uint8_t        next_crop_valid;    /* +0x63: 1 once FSM computed next_crop_* */
    uint8_t        next_patrol_tile;   /* +0x64 */
    uint8_t        next_is_patrol;     /* +0x65 */
    uint8_t        idle_prewarm_active;/* +0x66: 1 if Idle silent pre-warm cue steered next_crop */
    uint8_t        idle_prewarm_cls;   /* +0x67: source cls of silent pre-warm cue */
    int16_t        idle_prewarm_cx;    /* +0x68: silent pre-warm cue center X */
    int16_t        idle_prewarm_cy;    /* +0x6A: silent pre-warm cue center Y */
    uint8_t        _pad[20];           /* +0x6C..+0x7F -> exact 128 B */
} z8_bafsm_state_t;

_Static_assert(sizeof(z8_bafsm_state_t) == 128u, "z8_bafsm_state_t must be exact 128 B");

typedef struct z8_bafsm_out {
    z8_bafsm_det_t  real_nn_primary;
    z8_bafsm_det_t  active_target;
    z8_bafsm_crop_t next_crop;
    uint32_t        flags;
    uint8_t         fsm_state;
    uint8_t         active_part;
    uint8_t         has_real_nn;
    uint8_t         has_active_target;
    uint8_t         is_hold;
    uint8_t         eye_emitted;
    uint8_t         target_switch;
    uint8_t         reversal_detected;
    uint16_t        speed_q4;
    uint16_t        _pad;
} z8_bafsm_out_t;

typedef struct z8_bafsm_af_sensor {
    int16_t  pdaf_valid_pts;
    int16_t  depth_delta_dof;
    uint8_t  tight_af_mode;
    uint8_t  branch_occluded;
    uint8_t  defocus_hunting;
    uint8_t  _pad;
} z8_bafsm_af_sensor_t;

typedef struct z8_bafsm_af_zone {
    int16_t  cx;
    int16_t  cy;
    int16_t  w;
    int16_t  h;
    uint32_t flags;
    uint8_t  zone_mode;
    uint8_t  depth_freeze;
    uint8_t  skip_downstream_shrink;
    uint8_t  _pad;
} z8_bafsm_af_zone_t;

/* Asymmetric Dual-NPU Pre-FSM Arbitration Output (stack-only, 0 globals) */
typedef struct z8_bafsm_asym_pool {
    z8_bafsm_det_t acq_pool[Z8_BAFSM_MAX_DETS];
    uint32_t       n_acq;
    uint32_t       eye_veto_v2_cnt;
    uint32_t       cc_eye_nms_cnt;
    uint8_t        ipu_eye_vetoed_v2;
    uint8_t        has_idle_prewarm_cue;
    uint8_t        idle_prewarm_cls;
    uint8_t        _pad0;
    int16_t        idle_prewarm_cx;
    int16_t        idle_prewarm_cy;
    int16_t        idle_prewarm_w;
    int16_t        idle_prewarm_h;
} z8_bafsm_asym_pool_t;

/* Lifecycle & Configuration */
void     z8_bafsm_init(z8_bafsm_state_t *st);
void     z8_bafsm_default_cfg(z8_bafsm_cfg_t *cfg, uint8_t af_on, uint16_t max_zoom_q8);

/* Pure-Integer Adaptive Zoom Curves */
uint16_t z8_bafsm_size_zoom_q8(int32_t body_w);
uint16_t z8_bafsm_vel_zoom_cap_q8(int32_t speed_q4);
uint16_t z8_bafsm_oct_speed_q4(int32_t vx_q4, int32_t vy_q4);

/* Dual-Source Sony XedResultInvalidater (checks both IPU0 and Core 2 raw heads) */
uint32_t z8_bafsm_xed_validate_eyes_dual(
    z8_bafsm_det_t       *dets,
    uint32_t              n_dets,
    const z8_bafsm_det_t *primary_raw,
    uint32_t              n_primary_raw,
    const z8_bafsm_det_t *aux_raw,
    uint32_t              n_aux_raw
);

/* Legacy ABI wrapper */
uint32_t z8_bafsm_xed_validate_eyes(
    z8_bafsm_det_t       *dets,
    uint32_t              n_dets,
    const z8_bafsm_det_t *primary_raw,
    uint32_t              n_primary_raw
);

/* Asymmetric Dual-NPU Pool Builder + Fixed Eye-Veto v2 + Cross-Core Eye NMS + Idle Silent Pre-Warm */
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
);

/* 7-State Adaptive-Zoom Tracking FSM Step */
void z8_bafsm_step(
    z8_bafsm_state_t       *st,
    const z8_bafsm_cfg_t   *cfg,
    uint32_t                infer_seq,
    const z8_bafsm_det_t   *acq_dets_in,
    uint32_t                n_acq_in,
    const z8_bafsm_det_t   *primary_raw,
    uint32_t                n_primary_raw,
    const z8_bafsm_det_t   *aux_pool_raw,
    uint32_t                n_aux_pool_raw,
    const z8_bafsm_bnp2_t  *bnp,
    z8_bafsm_out_t         *out
);

/* Full Asymmetric Dual-NPU Frame Step (Arbitrate + 7-State FSM + Idle Silent Pre-Warm Crop) */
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
);

/* Panasonic S5 Fixed-Point Adaptive AF Zone + 14x14 Tiny-Eye Floor Flag */
void z8_bafsm_compute_adaptive_af_zone(
    const z8_bafsm_state_t     *st,
    z8_bafsm_out_t             *fsm_out,
    const z8_bafsm_af_sensor_t *sensor,
    z8_bafsm_af_zone_t         *zone_out
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_BIRD_ADAPTIVE_FSM_H */
