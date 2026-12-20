/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c15 Phase 3) ARM64 EL1 — Dual-NPU Bird Hybrid AF Coordinator
 *   - Active Core 2 Slot 36 BIRD_C2 (384x256 v4/v5, 480x320 v5, 576x384 v5) dispatcher in Birds mode
 *   - Pure-integer 0-FP/0-SIMD MAX_CANDS=128 Q16 head decoder (0 Idle/AF-ON/Eye flips vs libnikon744_hd_decode)
 *   - 7-State Continuous Adaptive-Zoom EL1 FSM (SEARCH->ACQUIRE->TRACK_BODY->TRACK_HEAD->TRACK_EYE->OCCL_HOLD->LOCAL_RESEARCH)
 *   - Dynamic Layer-0 + bundle-resolution native max_zoom_q8 ceiling (LCD 1024 / EVF 1280, 384/480/576)
 *   - Track B Eye-Veto v2 + Cross-Core Eye NMS (IoU > 0.35 @ zoom==1.0) + 480x320 score>=830 Case A 1x Idle gate
 *   - Panasonic S5 Adaptive AF Zone + 14x14 Tiny-Eye PDAF floor (Z8_BHAF_FLAG_SKIP_DOWNSTREAM_SHRINK -> Hook B1)
 *   - Deadline-paced 30 Hz CPU1 worker sleep helper (clamped >= 2 ms cooperative yield)
 *   - Lock-free seqlock mailbox 'BHAF' @ 0x0A11720000 (exact 512 B, strictly free static DRAM, 100% ABI compat)
 *
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - ZERO .data / .bss / FP / SIMD / LL-SC / libc
 *   - Opt-In Default-Off: zero-cost no-op without M1DIAG.REQ stage=4 model=bird|auto
 */
#ifndef Z8_BIRD_C2_HYBRID_H
#define Z8_BIRD_C2_HYBRID_H

#include <stddef.h>
#include <stdint.h>
#include "z8_bird_adaptive_fsm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed Boot-Zeroed Static DRAM Control & Result Mailbox ('BHAF' @ 0x0A11720000)
 *    Strictly inside verified free gap 0x0A11720000..0x0A117243FF (after C2L3 @ FE00, before 0x0A11724400 4400)
 * ============================================================================ */

#include "../../core/include/z8_af_photo_layout.h"
#define Z8_BHAF_STATE_VA Z8_NF_BHAF_STATE_VA
#define Z8_BHAF_MAGIC               0x46414842u /* 'BHAF' */
#define Z8_BHAF_VERSION             1u          /* Kept 1 for 100% probe backwards-compatibility */

/* Phase 3 MAX_CANDS=128 decoder capacity (~1.5 KiB stack, well within CPU1's 32 KiB worker stack) */
#define Z8_BHAF_MAX_CANDS           128u

/* Slot 3 arena temporary [3, 256, 384] BGR planar uint8 input buffer (294,912 B = 0x48000 B)
 * Lives strictly inside +0x001000..+0x048FFF (< +0x050000 BIRDNP.BIN load offset, 0 overlap!) */
#define Z8_BHAF_SLOT3_IMG_OFF       0x001000u
#define Z8_BHAF_SLOT3_IMG_BYTES     (3u * 256u * 384u) /* 294,912 B = 0x48000 */

/* Legacy Slot 36 BIRD_C2 v4 int16 output offsets inside arena_aligned */
#define Z8_BHAF_OFF_COARSE_I16      0x026000u /* [33, 8, 12] int16 = 6,336 B  */
#define Z8_BHAF_OFF_FINE_I16        0x029000u /* [22, 16, 24] int16 = 16,896 B */

/* Class IDs (EXPEED 7 PCNNP744 / BIRD_C2 exact semantics) */
#define Z8_BHAF_CLS_BODY            0u
#define Z8_BHAF_CLS_HEAD            1u
#define Z8_BHAF_CLS_REYE            2u
#define Z8_BHAF_CLS_LEYE            3u
#define Z8_BHAF_CLS_FULLBODY        4u
#define Z8_BHAF_CLS_BODYAUX         5u

/* Mailbox flags (z8_bhaf_mbox_t.flags) */
#define Z8_BHAF_FLAG_HAS_PRIMARY            (1u << 0)  /* Valid primary bird detection present         */
#define Z8_BHAF_FLAG_HAS_HEAD               (1u << 1)  /* Confirmed bird head box present              */
#define Z8_BHAF_FLAG_HAS_EYE                (1u << 2)  /* Xed-validated eye box present                */
#define Z8_BHAF_FLAG_RIGHT_EYE              (1u << 3)  /* Eye is right eye (slot 3) else left (slot 2) */
#define Z8_BHAF_FLAG_C2_RESCUE              (1u << 4)  /* Primary came from Core 2 HD rescue           */
#define Z8_BHAF_FLAG_HOLD_ONLY              (1u << 5)  /* Bounded temporal hold (not fresh NN hit)     */
#define Z8_BHAF_FLAG_XED_VETO_EYE           (1u << 6)  /* Xed / Eye-Veto v2 vetoed IPU0 false eye      */
#define Z8_BHAF_FLAG_HAS_AF_ZONE            (1u << 7)  /* Panasonic S5 fixed-point adaptive AF zone    */
#define Z8_BHAF_FLAG_SKIP_DOWNSTREAM_SHRINK (1u << 8)  /* Exact match to Z8_BAFSM_FLAG_SKIP_DOWNSTREAM_SHRINK */
#define Z8_BHAF_FLAG_LOCAL_RESEARCH         (1u << 9)  /* FSM in widened LOCAL_RESEARCH window         */
#define Z8_BHAF_FLAG_REVERSAL_WIDEN         (1u << 10) /* 180-deg direction-reversal instant widen     */
#define Z8_BHAF_FLAG_POST_OCCL_RAMP         (1u << 11) /* Post-occlusion lower-zoom re-acquire ramp    */
#define Z8_BHAF_FLAG_EYE_TO_HEAD_FALLBACK   (1u << 12) /* Clean TRACK_EYE -> TRACK_HEAD fallback       */
#define Z8_BHAF_FLAG_DEPTH_FREEZE           (1u << 13) /* Freeze depth EMA during hold/occlusion       */
#define Z8_BHAF_FLAG_C2_CONFIRMED_PRIM      (1u << 14) /* Core 2 itself detected/corroborated primary  */

/* Dedicated slot indices inside z8_bhaf_state_t.last_coarse_head_sample[4]:
 *   [0] = Menu sync latch: (mep & 0xFFu) | ((mode & 0xFFu) << 8) | (1u << 16)
 *         (MUST NEVER alias st->_pad_fsm[0..1], which Hook B1 owns for cstk & empty_streak!)
 *   [2] = (crop_x0 & 0xFFFFu) | ((crop_y0 & 0xFFFFu) << 16)
 *   [3] = (crop_w  & 0xFFFFu) | ((crop_h  & 0xFFFFu) << 16)
 * Published inside the mbox seqlock odd-to-even window so Hook B1 reads zero-tear crop ROI. */
#define Z8_BHAF_MENU_SYNC_IDX               0u
#define Z8_BHAF_PUB_CROP_XY_IDX             2u
#define Z8_BHAF_PUB_CROP_WH_IDX             3u

/* Hook B1 z8_bhaf_b1_apply() return bitmask */
#define Z8_BHAF_B1_RET_MUTATED              (1u << 0)
#define Z8_BHAF_B1_RET_EYE_VETOED           (1u << 1)
#define Z8_BHAF_B1_RET_EYE_REFINED          (1u << 2)
#define Z8_BHAF_B1_RET_AFZONE_SHRUNK        (1u << 3)
#define Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK (1u << 4) /* Preserve 14x14 tiny-eye PDAF floor in Hook B1 */

/* 7-State FSM codes (exact match to Z8_BAFSM_*) */
#define Z8_BHAF_FSM_SEARCH          Z8_BAFSM_SEARCH         /* 0 */
#define Z8_BHAF_FSM_ACQUIRE         Z8_BAFSM_ACQUIRE        /* 1 */
#define Z8_BHAF_FSM_TRACK           Z8_BAFSM_TRACK_BODY     /* 2 (legacy alias) */
#define Z8_BHAF_FSM_TRACK_BODY      Z8_BAFSM_TRACK_BODY     /* 2 */
#define Z8_BHAF_FSM_TRACK_HEAD      Z8_BAFSM_TRACK_HEAD     /* 3 */
#define Z8_BHAF_FSM_TRACK_EYE       Z8_BAFSM_TRACK_EYE      /* 4 */
#define Z8_BHAF_FSM_OCCL_HOLD       Z8_BAFSM_OCCL_HOLD      /* 5 */
#define Z8_BHAF_FSM_LOCAL_RESEARCH  Z8_BAFSM_LOCAL_RESEARCH /* 6 */

/* Control bits (z8_bhaf_state_t.ctrl_flags) */
#define Z8_BHAF_CTRL_ARMED          (1u << 0)  /* Armed via M1DIAG.REQ stage=4 model=bird|auto */
#define Z8_BHAF_CTRL_ALLOW_RESCUE   (1u << 1)  /* Allow Hook B1 synthetic rescue when IPU0=0   */
#define Z8_BHAF_CTRL_ALLOW_XED      (1u << 2)  /* Allow Hook B1 Xed eye veto / eye refinement  */
#define Z8_BHAF_CTRL_ALLOW_AF_ZONE  (1u << 3)  /* Allow Panasonic S5 adaptive AF zone shrink   */
#define Z8_BHAF_CTRL_SHADOW_ONLY    (1u << 4)  /* Telemetry-only: run Core 2 + FSM, no B1 edit */
#define Z8_BHAF_CTRL_DISARM_REQ     (1u << 5)  /* Disarm & run Scheme A Slot 29 restore        */
#define Z8_BHAF_CTRL_ADAPTIVE_ZOOM  (1u << 6)  /* 1=Adaptive 1x-4x (zoom=adp), 0=Fixed (fix2)  */
#define Z8_BHAF_CTRL_EYE_VETO_V2    (1u << 7)  /* 1=Track B Eye-Veto v2 active (veto=1, def)   */
#define Z8_BHAF_CTRL_CASE_A_830     (1u << 8)  /* 1=480x320 Case A 1x Idle >=830 rescue gate   */
#define Z8_BHAF_CTRL_FULL_1X        (1u << 9)  /* 1=Fixed 1.0x full-frame crop (zoom=1x)       */
#define Z8_BHAF_CTRL_NO_AUTO_830    (1u << 10) /* 1=Explicit gate830=0 (suppress 480 auto-gate)*/
#define Z8_BHAF_CTRL_PEOPLE_BENCH   (1u << 12) /* C 4.71r6c15: People mode Slot 36 (FACE_C2_384.BIN) */
#define Z8_BHAF_CTRL_RUN_BODYNP     (1u << 13) /* C 4.71r6c15: Enable BODYNP V1 in People serial loop */
#define Z8_BHAF_CTRL_PEOPLE_DEADLINE (1u << 14)/* C 4.71r6c15: Deadline-paced 30 Hz People worker */
#define Z8_BHAF_CTRL_FORCE_ZOOM     (1u << 15)
#define Z8_BHAF_CTRL_ASYNC_SPLIT    (1u << 16) /* Phase 3: Split-frame 30 Hz async scheduler */
#define Z8_BHAF_CTRL_STRICT_EYE     (1u << 17) /* Phase 3: Strict eye confirmation & Eye->Head fallback */
#define Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO (1u << 18) /* j3: Subject-level twig confirmation veto + hysteresis */
#define Z8_BHAF_CTRL_RUN_BIRD       (1u << 19) /* k1: Run BIRD_C2 in Birds mode even when PEOPLE_BENCH set */

/* Compact 12-byte detection record (384x256 CV coordinates) */
typedef struct z8_bhaf_det {
    int16_t  cx;
    int16_t  cy;
    int16_t  w;
    int16_t  h;
    uint16_t score; /* 0..1000 */
    uint8_t  cls_id;
    uint8_t  src;   /* 0=IPU0, 1=Core2_HD */
} z8_bhaf_det_t;

/* 64-byte seqlock result mailbox (CPU1 writer -> Hook B1 lock-free reader) */
typedef struct z8_bhaf_mbox {
    uint32_t seq;          /* +0x00: even=stable, odd=writer in progress             */
    uint32_t frame_id;     /* +0x04: source SubjectDb frame_id                       */
    uint32_t flags;        /* +0x08: Z8_BHAF_FLAG_*                                  */
    uint8_t  fsm_state;    /* +0x0C: Z8_BHAF_FSM_* (0..6)                            */
    uint8_t  part_type;    /* +0x0D: 0=Body, 1=Head, 2=LEye, 3=REye                  */
    uint8_t  frame_luma;   /* +0x0E: whole-frame mean luma 0..255                    */
    uint8_t  tile_idx;     /* +0x0F: XhdXySearch active tile (0=center2x, 1..4=quad) */
    int16_t  body_cx, body_cy, body_w, body_h; /* +0x10..+0x17: 384x256 CV coords    */
    int16_t  head_cx, head_cy, head_w, head_h; /* +0x18..+0x1F: 384x256 CV coords    */
    int16_t  eye_cx,  eye_cy,  eye_w,  eye_h;  /* +0x20..+0x27: 384x256 CV coords    */
    int16_t  af_cx,   af_cy,   af_w,   af_h;   /* +0x28..+0x2F: Panasonic S5 zone    */
    uint16_t body_score;   /* +0x30 */
    uint16_t head_score;   /* +0x32 */
    uint16_t eye_score;    /* +0x34 */
    uint16_t c2_top_score; /* +0x36 */
    uint32_t infer_seq;    /* +0x38: monotonic real Core 2 infer seq                 */
    uint32_t reserved0;    /* +0x3C: [15:0]=crop_zoom_q8, [23:16]=af_mode, [31:24]=skip_shrink */
} z8_bhaf_mbox_t;

_Static_assert(sizeof(z8_bhaf_mbox_t) == 64u, "z8_bhaf_mbox_t must be exact 64 B");

/* Persistent 512-byte 'BHAF' state block @ 0x0A11720000 (0 ROM globals!) */
typedef struct z8_bhaf_state {
    /* +0x000..+0x03F (64 B): Identity & Control */
    uint32_t magic;            /* +0x000: 'BHAF'                                     */
    uint32_t version;          /* +0x004: 1                                          */
    uint32_t ctrl_flags;       /* +0x008: Z8_BHAF_CTRL_*                             */
    uint32_t active;           /* +0x00C: 1 when actively running in Birds mode      */
    uint32_t last_hil_gen;     /* +0x010: last processed req reload epoch               */
    uint32_t model_ready;      /* +0x014: 1 once BIRD_C2.BIN committed & rt_inited   */
    uint32_t last_err;         /* +0x018: 0=OK or negative/loader error code         */
    uint32_t last_subj_mode;   /* +0x01C: last observed CVT1 subj_mode               */
    uint32_t last_af_on;       /* +0x020: 1 if AF-ON (600/400) active else Idle      */
    uint32_t last_frame_luma;  /* +0x024: 0..255 whole-frame mean luma               */
    uint32_t last_crop_x0;     /* +0x028: active HD crop ROI in 384x256 space        */
    uint32_t last_crop_y0;     /* +0x02C */
    uint32_t last_crop_w;      /* +0x030 */
    uint32_t last_crop_h;      /* +0x034 */
    uint32_t fine_scale_q24;   /* +0x038: cached bundle fine_out_scale * 2^24        */
    uint32_t coarse_scale_q24; /* +0x03C: cached bundle coarse_out_scale * 2^24      */

    /* +0x040..+0x07F (64 B): Seqlock Published Result Mailbox */
    z8_bhaf_mbox_t mbox;

    /* +0x080..+0x0BF (64 B): Core 2 Slot 36 & Hook B1 Live Counters */
    uint32_t worker_ticks;     /* +0x080 */
    uint32_t crop_ok;          /* +0x084 */
    uint32_t crop_skips;       /* +0x088 */
    uint32_t c2_submits;       /* +0x08C */
    uint32_t c2_completes;     /* +0x090 */
    uint32_t c2_errors;        /* +0x094 */
    uint32_t c2_last_us;       /* +0x098: Core 2 Slot 36 inference round-trip us     */
    uint32_t dec_last_us;      /* +0x09C: ARM64 pure-integer head decode duration us */
    uint32_t last_ipu_dets;    /* +0x0A0 */
    uint32_t last_c2_dets;     /* +0x0A4 */
    uint32_t b1_rescue_hits;   /* +0x0A8: Hook B1 synthetic rescues applied          */
    uint32_t b1_eye_refines;   /* +0x0AC: Hook B1 Core 2 HD eye refinements          */
    uint32_t b1_xed_vetoes;    /* +0x0B0: Hook B1 Xed/Eye-Veto v2 eye vetoes         */
    uint32_t b1_afzone_hits;   /* +0x0B4: Hook B1 Panasonic S5 zone shrinks/floors   */
    uint32_t restore_ok_cnt;   /* +0x0B8: Active Scheme A Slot 29 restores completed */
    uint32_t last_dsp_st;      /* +0x0BC */

    /* +0x0C0..+0x11F (96 B): Mirrored Legacy Summary + Live Layer 0 / Phase 3 Telemetry */
    uint8_t  fsm_state;        /* +0x0C0 */
    uint8_t  acq_confirm_cnt;  /* +0x0C1 */
    uint8_t  eye_lr_side;      /* +0x0C2: 0=none, 2=REye, 3=LEye */
    uint8_t  eye_lr_streak;    /* +0x0C3 */
    uint8_t  miss_eye;         /* +0x0C4 */
    uint8_t  miss_head;        /* +0x0C5 */
    uint8_t  miss_body;        /* +0x0C6 */
    uint8_t  patrol_idx;       /* +0x0C7: 0..4 rotating XhdXySearch tile index       */
    uint32_t last_infer_seq;   /* +0x0C8: independent NN infer sequence counter      */
    uint32_t last_confirm_seq; /* +0x0CC */
    int16_t  trk_cx, trk_cy, trk_w, trk_h;     /* +0x0D0..+0x0D7 */
    int16_t  head_cx, head_cy, head_w, head_h; /* +0x0D8..+0x0DF */
    int16_t  eye_cx, eye_cy, eye_w, eye_h;     /* +0x0E0..+0x0E7 */
    int16_t  anchor_cx, anchor_cy;             /* +0x0E8..+0x0EB */
    uint16_t trk_score;        /* +0x0EC */
    uint16_t head_score;       /* +0x0EE */
    uint16_t eye_score;        /* +0x0F0 */
    uint8_t  has_head;         /* +0x0F2 */
    uint8_t  has_eye;          /* +0x0F3 */
    uint8_t  has_anchor;       /* +0x0F4 */
    uint8_t  _pad_fsm[3];      /* +0x0F5..+0x0F7 */
    uint32_t xed_total_vetoes; /* +0x0F8 */
    uint32_t bnp2_vetoes;      /* +0x0FC */
    uint32_t last_l0_w;        /* +0x100: live Layer 0 width (1024 LCD / 1280 EVF)   */
    uint32_t last_l0_h;        /* +0x104: live Layer 0 height (682 LCD / 852 EVF)    */
    uint32_t last_case_a_gates;/* +0x108: 480x320 1x Idle >=830 gate drops           */
    uint32_t last_skip_shrinks;/* +0x10C: Hook B1 SKIP_DOWNSTREAM_SHRINK shields     */
    uint32_t last_coarse_head_sample[4]; /* +0x110..+0x11F */

    /* +0x120..+0x17F (96 B): Track E + Phase 3 Runtime Telemetry Indices 0..23 */
    uint32_t reserved_tail[24];

    /* +0x180..+0x1FF (128 B): Embedded Track D 7-State Continuous Adaptive-Zoom FSM */
    z8_bafsm_state_t bafsm;
} z8_bhaf_state_t;

/* Per-frame microsecond benchmark telemetry ring ('BHR1' @ 0x0A11720200, 4,128 B)
 * Strictly inside verified free static DRAM gap 0x0A11720200..0x0A117243FF! */
#define Z8_BHAF_RING_VA             UINT64_C(0x0A11720200)
#define Z8_BHAF_RING_MAGIC          0x31524842u /* 'BHR1' */
#define Z8_BHAF_RING_VERSION        1u
#define Z8_BHAF_RING_CAP            256u

typedef struct z8_bhaf_ring_entry {
    uint32_t seq;               /* +0x00: monotonic frame seq within current bundle load */
    uint32_t c2_us;             /* +0x04: exact Core 2 Slot 36 round-trip us             */
    uint16_t crop_us;           /* +0x08: total NV12->BGR + CIVAC duration us            */
    uint16_t max_strip_hold_us; /* +0x0A: peak POOL_MUTEX hold across all strips us      */
    uint16_t dec_us;            /* +0x0C: ARM64 pure-integer head decode duration us     */
    uint16_t meta;              /* +0x0E: [7:0]=n_dets, [11:8]=strips, [15:12]=img_mode  */
} z8_bhaf_ring_entry_t;

_Static_assert(sizeof(z8_bhaf_ring_entry_t) == 16u, "z8_bhaf_ring_entry_t must be 16 B");

typedef struct z8_bhaf_bench_ring {
    uint32_t magic;             /* +0x00: 'BHR1' */
    uint32_t version;           /* +0x04: 1 */
    uint32_t write_idx;         /* +0x08: monotonic write count */
    uint32_t in_w;              /* +0x0C */
    uint32_t in_h;              /* +0x10 */
    uint32_t n_regs;            /* +0x14 */
    uint32_t bundle_crc32;      /* +0x18 */
    uint32_t zoom_pct;          /* +0x1C */
    z8_bhaf_ring_entry_t entries[Z8_BHAF_RING_CAP];
} z8_bhaf_bench_ring_t;

_Static_assert(sizeof(z8_bhaf_bench_ring_t) == 4128u, "z8_bhaf_bench_ring_t must be 4128 B");
_Static_assert((Z8_BHAF_RING_VA + sizeof(z8_bhaf_bench_ring_t)) <= UINT64_C(0x0A11724400),
               "BHR1 must fit strictly before reserved tail @ 0x0A11724400");

/* Named indices inside z8_bhaf_state_t.reserved_tail[24] (+0x120..+0x17F) */
#define Z8_BHAF_RT_CROP_LAST_US        0u
#define Z8_BHAF_RT_MAX_STRIP_HOLD_US   1u
#define Z8_BHAF_RT_ACTIVE_IN_W         2u
#define Z8_BHAF_RT_ACTIVE_IN_H         3u
#define Z8_BHAF_RT_ACTIVE_N_REGS       4u
#define Z8_BHAF_RT_ACTIVE_STRIPS       5u
#define Z8_BHAF_RT_IMG_BUF_MODE        6u /* 0=slot3_low_384, 2=slot3_full, 3=cdnn_arena_ovl */
#define Z8_BHAF_RT_ZOOM_PCT_OVERRIDE   7u /* 0=FSM/mode crop, 20..100=fixed center zoom sweep */
#define Z8_BHAF_RT_LAST_NEUPRO_RC      8u
#define Z8_BHAF_RT_ACTIVE_FINE_C       9u
#define Z8_BHAF_RT_ACTIVE_COARSE_C     10u
#define Z8_BHAF_RT_ACTIVE_P3_C         11u
#define Z8_BHAF_RT_OFF_COARSE          12u
#define Z8_BHAF_RT_OFF_FINE            13u
#define Z8_BHAF_RT_OFF_P3              14u
#define Z8_BHAF_RT_P3_SCALE_Q24        15u
#define Z8_BHAF_RT_PEAK_ARENA          16u
#define Z8_BHAF_RT_IMG_ARM_LO          17u
#define Z8_BHAF_RT_IMG_DSP_VA          18u
#define Z8_BHAF_RT_PEAK_STRIP_HOLD_US  19u
#define Z8_BHAF_RT_ZOOM_Q8             20u /* Phase 3: current active Q8 zoom (256..1024) */
#define Z8_BHAF_RT_MAX_ZOOM_Q8         21u /* Phase 3: live Layer-0/in_w max_zoom_q8 cap  */
#define Z8_BHAF_RT_EYE_VETO_V2_CNT     22u /* Phase 3: Track B Eye-Veto v2 suppressions   */
#define Z8_BHAF_RT_CC_EYE_NMS_CNT      23u /* Phase 3: Cross-Core Eye NMS dedupes @ 1.0x  */

_Static_assert(sizeof(z8_bhaf_state_t) == 512u, "z8_bhaf_state_t must be exact 512 B");
_Static_assert(offsetof(z8_bhaf_state_t, mbox) == 0x040u, "mbox must be at +0x40");
_Static_assert(offsetof(z8_bhaf_state_t, reserved_tail) == 0x120u, "reserved_tail must be at +0x120");
_Static_assert(offsetof(z8_bhaf_state_t, bafsm) == 0x180u, "bafsm must be at +0x180");
_Static_assert((Z8_BHAF_STATE_VA + sizeof(z8_bhaf_state_t)) <= UINT64_C(0x0A11724400),
               "BHAF must fit strictly before reserved tail @ 0x0A11724400");

/* ============================================================================
 * 2. Pure-Integer Core APIs (Testable on Host ASan/UBSan/TSan & Bare-Metal EL1)
 * ============================================================================ */

uint32_t z8_bhaf_f32_bits_to_q24(uint32_t bits);

/* Dynamic native zoom ceiling from live Layer 0 width (1024 LCD / 1280 EVF) & bundle in_w (384/480/576):
 *   - 384x256: 1024->683 (2.67x LCD), 1280->853 (3.33x EVF), 4.0x (1024) only when 0 < body_w < 40
 *   - 480x320: 1024->546 (2.13x LCD), 1280->683 (2.67x EVF), +25% mild super-res when 0 < body_w < 40
 *   - 576x384: 1024->455 (1.78x LCD), 1280->569 (2.22x EVF), +25% mild super-res (<=3.0x) when 0 < body_w < 40 */
uint16_t z8_bhaf_compute_max_zoom_q8(uint32_t l0_w, uint32_t in_w, int32_t body_w);

/* Parse M1DIAG.REQ Phase 3 tokens (stage=4|0, model=bird|auto, zoom=fix2|adp|1x, veto=0|1, gate830=0|1,
 * shadow=1, zoom_pct=20..100). Returns 1 if armed, -1 if stage=0 disarm, 0 if unrelated. */
int z8_bhaf_parse_req_flags(
    const char *buf,
    uint32_t    len,
    uint32_t   *out_ctrl_flags,
    uint32_t   *out_zoom_pct
);

/* Deadline-paced 30 Hz worker sleep calculator (wrap-around & overrun safe, clamped >= min_yield_ms). */
uint32_t z8_bhaf_deadline_sleep_ms(
    uint64_t start_us,
    uint64_t end_us,
    uint32_t target_period_us,
    uint32_t min_yield_ms
);

/* Parameterized HD + optional P3 head decoder (MAX_CANDS=128, Q16 exact rank thresholds,
 * supports 384x256 / 480x320 / 576x384, raw22/pad24). Outputs in 384x256 CV coordinates. */
uint32_t z8_bhaf_decode_c2_heads_hd_int(
    const int16_t *fine_i16,
    const int16_t *coarse_i16,
    const int16_t *p3_i16,
    uint32_t       in_w,
    uint32_t       in_h,
    uint32_t       fine_scale_q24,
    uint32_t       coarse_scale_q24,
    uint32_t       p3_scale_q24,
    z8_bhaf_det_t *out_dets,
    uint32_t       max_out
);

uint32_t z8_bhaf_decode_c2_heads_int(
    const int16_t *fine_i16,
    const int16_t *coarse_i16,
    uint32_t       fine_scale_q24,
    uint32_t       coarse_scale_q24,
    z8_bhaf_det_t *out_dets,
    uint32_t       max_out
);

/* Remap detections from Core 2 crop ROI [crop_x0, crop_y0, crop_w, crop_h] in 384x256 space
 * back into full-frame 384x256 coordinates. */
void z8_bhaf_remap_crop_dets(
    z8_bhaf_det_t *dets,
    uint32_t       count,
    int32_t        crop_x0,
    int32_t        crop_y0,
    int32_t        crop_w,
    int32_t        crop_h
);

/* Compute next crop box in 384x256 space (Adaptive 1x-4x FSM, Fixed 2x, or Fixed 1x). */
void z8_bhaf_select_hd_crop(
    z8_bhaf_state_t *st,
    int32_t         *out_x0,
    int32_t         *out_y0,
    int32_t         *out_w,
    int32_t         *out_h
);

/* Fuse IPU0 + Core 2 HD detections via Eye-Veto v2, Cross-Core Eye NMS (zoom==1.0),
 * 480x320 Case A 1x Idle >=830 gate, 7-state Adaptive-Zoom FSM, and Panasonic S5 AF zone
 * (with 14x14 tiny-eye SKIP_DOWNSTREAM_SHRINK), publishing lock-free to st->mbox. */
void z8_bhaf_fuse_and_publish(
    z8_bhaf_state_t     *st,
    const z8_bhaf_det_t *ipu_dets,
    uint32_t             n_ipu,
    const z8_bhaf_det_t *c2_dets,
    uint32_t             n_c2,
    uint32_t             frame_id,
    uint32_t             af_on,
    uint8_t              frame_luma,
    int                  has_bnp2_veto
);

/* Lock-free seqlock reader for z8_bhaf_mbox_t (zero LL-SC, TSan clean) */
int z8_bhaf_mbox_read(const volatile z8_bhaf_mbox_t *src, z8_bhaf_mbox_t *dst);

/* Host-testable + bare-metal Hook B1 integration core (returns Z8_BHAF_B1_RET_* bitmask,
 * including Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK to protect 14x14 tiny-eye PDAF floor!) */
uint32_t z8_bhaf_b1_apply_with_state(
    volatile z8_bhaf_state_t *st,
    void                     *pkt_void,
    int32_t                  *io_final_slot,
    int32_t                   fw,
    int32_t                   fh,
    uint32_t                  ref_fid,
    int                       pan_now,
    uint32_t                  gyro_state
);

/* Bare-metal runtime entrypoints (no-op unless armed in Birds mode) */
void z8_bhaf_poll_hil_arm(void);
int  z8_bhaf_is_armed(void);
int  z8_bhaf_worker_tick(void);
int  z8_bhaf_people_serial_active(void);
int  z8_bhaf_people_deadline_active(void);
int  z8_bhaf_people_force_zoom_active(void);
void z8_bhaf_people_active_restore_slot29(void);
int  z8_bhaf_people_slot36_exec_crop(
    int32_t         cv_x0,
    int32_t         cv_y0,
    int32_t         cv_w,
    int32_t         cv_h,
    const int16_t **out_fine_i16,
    const int16_t **out_coarse_i16,
    uint32_t       *out_fine_scale_q24,
    uint32_t       *out_coarse_scale_q24,
    uint32_t       *out_crop_us,
    uint32_t       *out_c2_us,
    uint32_t       *out_ovl_off
);

uint32_t z8_bhaf_b1_apply(
    void    *pkt_void,
    int32_t *io_final_slot,
    int32_t  fw,
    int32_t  fh,
    uint32_t ref_fid,
    int      pan_now,
    uint32_t gyro_state
);

/* j3: Host-testable + bare-metal Hook B1 bridge for People FACE_C2 ('FC2Z' @ 0x0A11722700):
 * Converts FACE_C2 HD face/eye detections into native AF (RC1/blur rescue + existing-person eye refine)
 * with strict inside-face eye geometry guard and 14x14 tiny-eye PDAF floor. */
#define Z8_FC2Z_B1_RET_MUTATED                (1u << 0)
#define Z8_FC2Z_B1_RET_RC1_RESCUED            (1u << 1)
#define Z8_FC2Z_B1_RET_EYE_REFINED            (1u << 2)
#define Z8_FC2Z_B1_RET_SKIP_DOWNSTREAM_SHRINK (1u << 4)

uint32_t z8_fc2z_b1_apply_with_state(
    volatile void *fc2z_state_void,
    void          *pkt_void,
    int32_t       *io_final_slot,
    int32_t        fw,
    int32_t        fh,
    uint32_t       ref_fid,
    int            pan_now
);

uint32_t z8_fc2z_b1_apply(
    void    *pkt_void,
    int32_t *io_final_slot,
    int32_t  fw,
    int32_t  fh,
    uint32_t ref_fid,
    int      pan_now
);

void z8_asy1_bump_b1_funnel(int non_shadow);

#ifdef __cplusplus
}
#endif

#endif /* Z8_BIRD_C2_HYBRID_H */
