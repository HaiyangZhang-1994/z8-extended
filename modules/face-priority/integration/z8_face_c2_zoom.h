/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c15) Track H — People-Mode Core 2 Slot 36 (FACE_C2_384.BIN)
 * HD Local-Zoom Coordinator, Pure-Integer BC2U 2-Head Decoder & 30 Hz Budget Scheduler.
 *
 * Strictly freestanding scalar ARM64 C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - ZERO FP / ZERO SIMD / ZERO LL-SC / ZERO .data / ZERO .bss / ZERO libc / ZERO heap
 *   - Activates ONLY in Photo LiveView (pv == 0) + People mode (subj_mode == 2)
 *     when FACE_C2_384.BIN ('BC2U' 5-reg 384x256 2-head bundle) is loaded in Slot 31+32 (3.56 MiB)
 *   - Enforces Mode 3 CDNN arena overlay -> GUARANTEED 0 B Slot 3 collision with
 *     BODYMDL_V1_COMPACT89K.BIN (+0x031000) and FACENP_V3_PCS16.BIN (+0x050000)!
 *   - Enforces automatic lossless Scheme A Slot 29 restore on exiting People mode!
 *   - Feeds refined Face + L/R Eye boxes (in native Layer 0 AND CV384 coords) into:
 *       LAND5MDL + NEON FACENP V3 (~12 ms) + FACEMDL_A1A + Hook B1 + p0_reid_body_fsm (min_body_lv_h=64)!
 */
#ifndef Z8_FACE_C2_ZOOM_H
#define Z8_FACE_C2_ZOOM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Static DRAM Mailbox & Mode 3 Coexistence Constants
 *    'FC2Z' @ 0x0A11722700 (512 B) sits strictly inside verified clean static DRAM gap:
 *      after FHB1 (0x0A11721300..0x0A1172263F), before HIL1 (0x0A11724400) & Heap1 (0x0A1172B000).
 * ============================================================================ */

#define Z8_FC2Z_STATE_VA            UINT64_C(0x0A11722700)
#define Z8_FC2Z_MAGIC               0x5A324346u /* 'FC2Z' little-endian */
#define Z8_FC2Z_VERSION             1u

#define Z8_FC2Z_SUBJ_PEOPLE         2u          /* Nikon SettingDB subj_mode == 2 (People) */
#define Z8_FC2Z_BC2U_MAGIC          0x55324342u /* 'BC2U' Slot 36 5-reg 2-head bundle */
#define Z8_FC2Z_IN_W                384u
#define Z8_FC2Z_IN_H                256u
#define Z8_FC2Z_IMG_BYTES           (3u * Z8_FC2Z_IN_W * Z8_FC2Z_IN_H) /* 294,912 B */
#define Z8_FC2Z_CDNN_ARENA_LIMIT    3335872u    /* Safe g_pPrivate usable span (3.18 MiB) */

/* FACE_C2_384.BIN BC2U 2-head class IDs */
#define Z8_FC2Z_CLS_BODY            0u
#define Z8_FC2Z_CLS_FACE            1u
#define Z8_FC2Z_CLS_REYE            2u
#define Z8_FC2Z_CLS_LEYE            3u
#define Z8_FC2Z_CLS_FULLBODY        4u
#define Z8_FC2Z_CLS_HEAD            5u

/* Trigger reasons for Body-Guided Layer 0 Local Zoom (2.0x .. 3.33x) */
#define Z8_FC2Z_TRIG_NONE           0u /* Close/large IPU0 faces (>32 cv px, no RC1/crossing): 0 ms idle */
#define Z8_FC2Z_TRIG_RC1            1u /* Body-only RC1 (BodyInd present, FaceInd or EyeInd missing) */
#define Z8_FC2Z_TRIG_TINY_FACE      2u /* Tiny/quantized face (<= 32 cv384 px) */
#define Z8_FC2Z_TRIG_DUAL_CROSSING  3u /* Close dual-person crossing proximity */

/* Mode / lifecycle action returned by z8_fc2z_eval_lifecycle() */
#define Z8_FC2Z_ACT_IDLE            0u /* Dormant / no-op */
#define Z8_FC2Z_ACT_RUN             1u /* Active in Photo + People mode (Mode 3 safe) */
#define Z8_FC2Z_ACT_RESTORE_SLOT29  2u /* Exited People mode / disarmed -> run Scheme A Slot 29 restore */

/* Error codes */
#define Z8_FC2Z_OK                  0
#define Z8_FC2Z_ERR_BAD_ARG         (-1)
#define Z8_FC2Z_ERR_NOT_PEOPLE      (-2)
#define Z8_FC2Z_ERR_BAD_BUNDLE      (-3)
#define Z8_FC2Z_ERR_MODE3_UNAVAIL   (-4) /* Fail-closed: NEVER fall back to Slot 3 in People mode! */

/* 30 Hz Same-Frame Scheduler Budgets (microseconds) */
#define Z8_FC2Z_BUDGET_30HZ_US      33333u
#define Z8_FC2Z_SAFE_BUDGET_US      31500u /* Leaves >= 1.8 ms RTOS margin inside 33.33 ms */
#define Z8_FC2Z_DEF_S36_US          15540u /* Real-silicon P50 Slot 36 Core 2 duration */
#define Z8_FC2Z_DEF_CROP_DEC_US      7990u /* Real-silicon P50 crop (3.83) + dec (4.16) ms */
#define Z8_FC2Z_DEF_FACENP_NEON_US  12000u /* Post-NEON FACENP V3 e2e (~6 ms stem + ~6 ms C2) */
#define Z8_FC2Z_DEF_BODYNP_US        7460u /* Real-silicon P50 BODYNP V1 (crop+NEON+hist) */

/* Person record flags */
#define Z8_FC2Z_PFL_HAS_FACE        (1u << 0)
#define Z8_FC2Z_PFL_HAS_HEAD        (1u << 1)
#define Z8_FC2Z_PFL_HAS_LEYE        (1u << 2)
#define Z8_FC2Z_PFL_HAS_REYE        (1u << 3)
#define Z8_FC2Z_PFL_RC1_RESCUED     (1u << 4)
#define Z8_FC2Z_PFL_FROM_C2_ZOOM    (1u << 5)

/* ============================================================================
 * 2. Pure-Integer Data Structures (Exact Alignment & Size Locked)
 * ============================================================================ */

/* Compact decoded box in either 384x256 crop space or full-frame CV/L0 space */
typedef struct z8_fc2z_det {
    int16_t  cx;
    int16_t  cy;
    int16_t  w;
    int16_t  h;
    uint16_t score;  /* 0..1000 calibrated Q15 -> permille */
    uint8_t  cls_id; /* Z8_FC2Z_CLS_* */
    uint8_t  stage;  /* 0=fine (s16), 1=coarse (s32) */
} z8_fc2z_det_t;

_Static_assert(sizeof(z8_fc2z_det_t) == 12u, "z8_fc2z_det_t must be 12 B");

/* Live IPU0 PCNNP700 subject summary passed into Body-Guided ROI selector */
typedef struct z8_fc2z_ipu_person {
    int32_t  gid;
    int16_t  body_cx, body_cy, body_w, body_h; /* 384x256 CV coords */
    int16_t  face_cx, face_cy, face_w, face_h; /* 384x256 CV coords */
    uint8_t  has_body;
    uint8_t  has_face;
    uint8_t  has_eye;
    uint8_t  is_vip;
} z8_fc2z_ipu_person_t;

_Static_assert(sizeof(z8_fc2z_ipu_person_t) == 24u, "z8_fc2z_ipu_person_t must be 24 B");

/* Selected Body-Guided Layer 0 Local Crop ROI (both CV384 and Layer 0 pixel coords) */
typedef struct z8_fc2z_crop_roi {
    uint8_t  active;      /* 1 = run Slot 36 on this crop; 0 = idle skip (0 ms) */
    uint8_t  trigger;     /* Z8_FC2Z_TRIG_* */
    uint16_t zoom_q8;     /* Q8 linear zoom: 512=2.0x, 683=2.67x, 853=3.33x */
    int32_t  target_gid;  /* Primary BodyInd / VIP gid that triggered crop (-1 if multi) */
    int16_t  cv_x0, cv_y0, cv_w, cv_h;     /* Crop window in 384x256 CV space */
    int16_t  l0_x0, l0_y0, l0_w, l0_h;     /* Even-aligned crop window in Layer 0 space (e.g. 1024x682) */
} z8_fc2z_crop_roi_t;

/* Refined Face + L/R Eye + Head output mapped back to BOTH Layer 0 & CV384 coords */
typedef struct z8_fc2z_person_out {
    int32_t  matched_gid;
    uint16_t flags;       /* Z8_FC2Z_PFL_* */
    uint16_t face_score;  /* 0..1000 */
    uint16_t eye_score;   /* max(leye, reye) 0..1000 */
    uint16_t head_score;  /* 0..1000 */
    /* Native Layer 0 bounding box [x0, y0, x1, y1] -> feeds LAND5MDL + NEON FACENP V3 + A1A! */
    int16_t  face_l0_x0, face_l0_y0, face_l0_x1, face_l0_y1;
    int16_t  leye_l0_cx, leye_l0_cy, reye_l0_cx, reye_l0_cy;
    /* Full-frame 384x256 CV coordinates -> feeds Hook B1 & p0_reid_body_fsm! */
    int16_t  face_cv_cx, face_cv_cy, face_cv_w, face_cv_h;
    int16_t  leye_cv_cx, leye_cv_cy, leye_cv_w, leye_cv_h;
    int16_t  reye_cv_cx, reye_cv_cy, reye_cv_w, reye_cv_h;
    int16_t  head_cv_cx, head_cv_cy, head_cv_w, head_cv_h;
} z8_fc2z_person_out_t;

_Static_assert(sizeof(z8_fc2z_person_out_t) == 60u, "z8_fc2z_person_out_t must be 60 B");

/* 30 Hz Same-Frame Scheduler Decision */
typedef struct z8_fc2z_budget_plan {
    uint8_t  run_slot36;          /* 1 = dispatch FACE_C2_384.BIN on Core 2 Slot 36 this tick */
    uint8_t  run_facenp;          /* 1 = run NEON FACENP V3 + LAND5 + A1A this tick */
    uint8_t  run_bodynp;          /* 1 = run Cortex-A53 NEON BODYNP V1 this tick */
    uint8_t  hd_zoom_fsm_flag;    /* Pass P0_TICK_FLAG_HD_ZOOM_ACTIVE to p0_reid_body_fsm! */
    uint8_t  same_frame_s36_fnp;  /* 1 = Slot 36 + NEON FACENP fit inside same 33.3 ms frame */
    uint8_t  _pad[3];
    uint32_t est_tick_us;         /* Estimated total CPU1+Core2 serial time (us) */
} z8_fc2z_budget_plan_t;

/* Zero-LL/SC Seqlock Published Result Mailbox (144 B, CPU1 writer -> Hook B1 / Worker reader) */
typedef struct z8_fc2z_mbox {
    uint32_t             seq;          /* +0x00: even=consistent, odd=writing */
    uint32_t             frame_id;     /* +0x04 */
    uint8_t              active;       /* +0x08 */
    uint8_t              trigger;      /* +0x09: Z8_FC2Z_TRIG_* */
    uint8_t              person_count; /* +0x0A: 0..2 */
    uint8_t              hd_zoom_flag; /* +0x0B: 1 -> p0_reid_body_fsm min_body_lv_h=64 */
    uint16_t             zoom_q8;      /* +0x0C */
    uint16_t             _pad0;        /* +0x0E */
    int16_t              crop_cv_x0, crop_cv_y0, crop_cv_w, crop_cv_h; /* +0x10..+0x17 */
    z8_fc2z_person_out_t persons[2];   /* +0x18..+0x8F (120 B) */
} z8_fc2z_mbox_t;

_Static_assert(sizeof(z8_fc2z_mbox_t) == 144u, "z8_fc2z_mbox_t must be exact 144 B");

/* Persistent 512-byte 'FC2Z' State Block @ 0x0A11722700 (0 ROM globals!) */
typedef struct z8_fc2z_state {
    /* +0x000..+0x07F (128 B): Control, Mode 3 Overlay & Deadband Anchor */
    uint32_t magic;                /* +0x00: 'FC2Z' */
    uint32_t version;              /* +0x04: 1 */
    uint32_t enabled;              /* +0x08: 1 when FACE_C2_384.BIN armed in People mode */
    uint32_t active;               /* +0x0C: 1 when actively running in Photo+People */
    uint32_t bundle_ready;         /* +0x10: 1 when verified 'BC2U' in Slot 31+32 */
    uint32_t qdata_clobbered;      /* +0x14: 1 when Slot 31+32 holds FACE_C2_384.BIN */
    uint32_t restore_requested;    /* +0x18: 1 when mode-exit Scheme A Slot 29 restore needed */
    uint32_t restore_completed;    /* +0x1C: count of completed lossless Slot 29 restores */
    uint32_t img_buf_mode;         /* +0x20: MUST be 3 (CDNN arena overlay -> 0 B Slot 3 touch!) */
    uint32_t mode3_ovl_off;        /* +0x24: verified offset inside g_pPrivate arena */
    uint32_t fine_scale_q24;       /* +0x28 */
    uint32_t coarse_scale_q24;     /* +0x2C */
    uint32_t ewma_s36_us;          /* +0x30: EWMA Core 2 Slot 36 duration (us) */
    uint32_t ewma_crop_dec_us;     /* +0x34: EWMA Layer 0 crop + ARM64 decode (us) */
    uint32_t ewma_facenp_us;       /* +0x38: EWMA FACENP V3 duration (us; ~12 ms post-NEON) */
    uint32_t ewma_bodynp_us;       /* +0x3C: EWMA BODYNP V1 duration (us; ~7.5 ms) */
    uint32_t tick_seq;             /* +0x40 */
    uint32_t s36_runs;             /* +0x44 */
    uint32_t rc1_rescues;          /* +0x48 */
    uint32_t tiny_face_refines;    /* +0x4C */
    uint32_t crossing_zooms;       /* +0x50 */
    uint32_t idle_skips;           /* +0x54 */
    uint32_t facenp_same_frame_ok; /* +0x58: ticks where Slot 36 + NEON FACENP ran same frame */
    uint32_t last_err;             /* +0x5C */
    int16_t  anchor_cx;            /* +0x60: 12-px deadband crop anchor in CV384 */
    int16_t  anchor_cy;            /* +0x62 */
    uint8_t  has_anchor;           /* +0x64 */
    uint8_t  rc1_miss_streak;      /* +0x65: 0 -> 2.67x, >=1 -> escalate to 3.33x */
    uint8_t  facenp_neon_enabled;  /* +0x66: 1 when NEON stem active (~12 ms) */
    uint8_t  stagger_phase;        /* +0x67: alternating cadence phase when over budget */
    uint16_t min_face_score;       /* +0x68: default 250 (0..1000) */
    uint16_t min_eye_score;        /* +0x6A: default 200 (0..1000) */
    uint32_t _ctrl_res[5];         /* +0x6C..+0x7F */

    /* +0x080..+0x10F (144 B): Zero-LL/SC Seqlock Published Result Mailbox */
    z8_fc2z_mbox_t mbox;

    /* +0x110..+0x1FF (240 B): Reserved for future multi-face / 30 Hz telemetry expansion */
    uint32_t reserved_tail[60];
} z8_fc2z_state_t;

_Static_assert(offsetof(z8_fc2z_state_t, mbox) == 0x080u, "mbox must be at +0x80");
_Static_assert(sizeof(z8_fc2z_state_t) == 512u, "z8_fc2z_state_t must be exact 512 B");
_Static_assert((Z8_FC2Z_STATE_VA + sizeof(z8_fc2z_state_t)) <= UINT64_C(0x0A11724400),
               "FC2Z must sit strictly before HIL1 @ 0x0A11724400");

/* ============================================================================
 * 3. Public Pure-Integer APIs (Testable on Host ASan/UBSan/TSan & Bare-Metal EL1)
 * ============================================================================ */

void z8_fc2z_init(z8_fc2z_state_t *st, uint8_t facenp_neon_enabled);

/* Evaluate Photo+People activation & automatic Scheme A Slot 29 restore on mode exit.
 * Returns Z8_FC2Z_ACT_IDLE, Z8_FC2Z_ACT_RUN, or Z8_FC2Z_ACT_RESTORE_SLOT29. */
uint32_t z8_fc2z_eval_lifecycle(
    z8_fc2z_state_t *st,
    uint32_t         photo_video_sw,
    uint32_t         subj_mode,
    uint32_t         safe_bypass,
    uint32_t         disarm_req
);

/* Notify coordinator that Scheme A Slot 29 restore completed cleanly */
void z8_fc2z_on_slot29_restored(z8_fc2z_state_t *st);

/* Validate Mode 3 CDNN arena overlay buffer (GUARANTEES 0 B Slot 3 overlap!).
 * Never falls back to Slot 3 in People mode (fail-closed -> Z8_FC2Z_ERR_MODE3_UNAVAIL). */
int z8_fc2z_compute_mode3_img_buf(
    z8_fc2z_state_t *st,
    uint64_t         arena_va,
    uint32_t         in_w,
    uint32_t         in_h,
    uint64_t        *out_img_arm_va,
    uint32_t        *out_ovl_off
);

/* Body-Guided Layer 0 Local Crop ROI Selector (2.0x .. 3.33x):
 * Triggers on (1) Body-only RC1, (2) Close Dual-Person Crossing, or (3) Tiny face <= 32 cv384 px. */
void z8_fc2z_select_crop_roi(
    z8_fc2z_state_t            *st,
    const z8_fc2z_ipu_person_t *ipu_people,
    uint32_t                    n_people,
    uint32_t                    l0_w,
    uint32_t                    l0_h,
    uint8_t                     fsm_cross_window_active,
    z8_fc2z_crop_roi_t         *out_roi
);

/* Pure-Integer BC2U 2-Head Decoder for FACE_C2_384.BIN (384x256):
 * Decodes fine [22,16,24] (cls 2=REye, 3=LEye, 1=Face, 5=Head) +
 * coarse [33,8,12] (cls 0=Body, 4=FullBody, 1=Face, 5=Head) with center-distance NMS. */
uint32_t z8_fc2z_decode_bc2u_2head_int(
    const int16_t *fine_i16,
    const int16_t *coarse_i16,
    uint32_t       fine_scale_q24,
    uint32_t       coarse_scale_q24,
    uint16_t       min_face_score,
    uint16_t       min_eye_score,
    z8_fc2z_det_t *out_dets,
    uint32_t       max_out
);

/* Map crop-space FACE_C2_384.BIN detections back to native Layer 0 & CV384 coordinates,
 * associate L/R eyes geometrically to parent Face/Head, and build up to 2 refined people. */
uint32_t z8_fc2z_associate_and_map(
    z8_fc2z_state_t            *st,
    const z8_fc2z_det_t        *crop_dets,
    uint32_t                    n_dets,
    const z8_fc2z_crop_roi_t   *roi,
    const z8_fc2z_ipu_person_t *ipu_people,
    uint32_t                    n_ipu,
    uint32_t                    l0_w,
    uint32_t                    l0_h,
    z8_fc2z_person_out_t        out_people[2]
);

/* Same-Frame 30 Hz Budget Enforcer (<= 33.33 ms):
 * Enforces Slot 36 (~15.5 ms) + NEON FACENP (~12 ms) = ~27.5 ms < 33.3 ms same-frame cadence,
 * and gracefully staggers BODYNP (7.5 ms) / scalar fallback so 30 Hz AFT1/L2T1 has 0 drops! */
void z8_fc2z_plan_frame_budget(
    z8_fc2z_state_t          *st,
    const z8_fc2z_crop_roi_t *roi,
    uint8_t                   need_reid_verify,
    uint8_t                   need_body_probe,
    z8_fc2z_budget_plan_t    *out_plan
);

/* Update EWMA latency telemetry from real hardware microsecond counters */
void z8_fc2z_record_timings(
    z8_fc2z_state_t *st,
    uint32_t         s36_us,
    uint32_t         crop_dec_us,
    uint32_t         facenp_us,
    uint32_t         bodynp_us
);

/* Zero-LL/SC Seqlock Publish & Lock-Free Reader Snapshot */
void z8_fc2z_mbox_publish(
    z8_fc2z_state_t            *st,
    uint32_t                    frame_id,
    const z8_fc2z_crop_roi_t   *roi,
    const z8_fc2z_person_out_t *people,
    uint32_t                    n_people
);

int z8_fc2z_mbox_read_snapshot(
    const z8_fc2z_state_t *st,
    z8_fc2z_mbox_t        *out_snap
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACE_C2_ZOOM_H */
