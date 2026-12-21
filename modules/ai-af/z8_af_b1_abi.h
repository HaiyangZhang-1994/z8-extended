/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / Pure-EL1)
 * Hook B1 AF-ROI Optimizer, 37x25 PDAF Depth Shrink, DET<->TRK Bias Canceller,
 * L4 500ms Coast Coordinator, Wave 2 Seqlock Mailbox & Read-Only 'AFT1' Tracer ABI.
 *
 * All addresses & offsets disassembly-verified on z8-c311-main.bin (ROM_BASE = 0x40160000).
 * See HOOK_B1_AND_DEPTH_RING_SPEC.md for instruction-level proofs.
 *
 * Hard Pure-EL1 Invariants:
 *   - ZERO writable .data / .bss in ROM
 *   - ZERO FP, ZERO SIMD, ZERO Q-spills, ZERO ARMv8.2+, ZERO Split LL/SC
 *   - 100% AF-OSD decoupled (mutates 0x04150002 at 0x410EDCDC; OSD 0x04150003 @ 0x410EDD38 untouched)
 *   - 100% opt-in (enabled==0 or SAFE.FLAG == instant passthrough; shadow_only==1 == zero mutation)
 *   - ZERO collision with AIH1 (0x0A11724C00), ZSP1 (5000), ZRB1 (5180), L2T1 (5200), AIE1 (AF00)
 */
#ifndef Z8_AF_B1_ABI_H
#define Z8_AF_B1_ABI_H

#include <stddef.h>
#include <stdint.h>

#include "z8_subject_select_abi.h"
#include "z8_faceprio_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Disassembly-Verified Nikon Z8 C3.11 Hook B1, Depth Ring, AF ROI & cal1 VAs
 * ============================================================================ */

/* Hook Site B1: SubjectSelectService 0x04150002 dispatch BEFORE independent OSD 0x410EDD38 */
#define Z8_HOOK_B1_VA                     0x410EDCDCULL /* bl #0x41108684 (X0 = z8_af_subject_packet_t*) */
#define Z8_HOOK_B1_ORIG_INSN              0x94006A6Au   /* Exact raw 32-bit word in z8-c311-main.bin     */
#define Z8_FN_SS_AF_PKT_ENQUEUE_VA        0x41108684ULL /* Original target of 0x410EDCDC                 */
#define Z8_FN_SS_OSD_PACK_CALL_VA         0x410EDD38ULL /* Independent 0x04150003 OSD pack (untouched!)  */

/* 37x25 PDAF Depth Ring (verified from 0x410FE604..688 & 0x41104570..4AB8) */
#define Z8_DRAM_PDAF_DEPTH_RING_PTR_VA    0x0A0495C5E8ULL /* void*: 10-slot ring, stride 0x1D34 B        */
#define Z8_DRAM_PDAF_DEPTH_RING_CNT_VA    0x0A0495C5F0ULL /* uint32_t: ring slot count (10)              */
#define Z8_DRAM_PDAF_ACTIVE_GRID_PTR_VA   0x0A04964028ULL /* uint8_t*: active slot + 0x0008 (37x25 grid) */
#define Z8_PDAF_RING_SLOT_STRIDE          0x1D34u         /* 7,476 B per depth ring slot                 */
#define Z8_PDAF_RING_GRID_OFFSET          0x0008u         /* Grid starts at slot + 0x0008                */
#define Z8_PDAF_GRID_COLS                 37u             /* 0x25 columns (0..36)                        */
#define Z8_PDAF_GRID_ROWS                 25u             /* 0x19 rows    (0..24)                        */
#define Z8_PDAF_GRID_CELLS                925u            /* 37 * 25 = 925 cells                         */
#define Z8_PDAF_DEPTH_INVALID_I16         0x7FFF          /* Invalid sentinel in depth_val (+0x004)      */
#define Z8_PDAF_BIN_COUNT                 30u             /* Valid depth bins: 0..29 (lower = nearer!)   */
#define Z8_PDAF_BIN_INVALID               30u             /* 0x1E = invalid / missing depth              */

/* Real User AF Focus-Point & Custom Wide-Area Center (verified 0x410F1DFC/2FAC/EDE28) */
#define Z8_DRAM_SS_AF_AREA_MODE_VA        (Z8_DRAM_SS_STATE + 0x1B44ULL) /* uint32_t: 3=Wide/Custom      */
#define Z8_DRAM_SS_AF_AREA_Q12_RECT_VA    (Z8_DRAM_SS_STATE + 0x1BC0ULL) /* i16[4]: cx,cy,w,h in Q12!    */
#define Z8_DRAM_SS_AF_SUB_Q12_RECT_VA     (Z8_DRAM_SS_STATE + 0x1B5CULL) /* i16[4]: alt Q12 AF box       */
#define Z8_DRAM_SS_AF_GRID_XY_VA          (Z8_DRAM_SS_STATE + 0x8830ULL) /* i16[2]: user grid x,y (-1)   */

/* Live L4 AF In-Focus Latch & cal1 Calibration Block (verified 0x40E11810/A68 & 0x40DB2A04/1C) */
#define Z8_DRAM_L4_AF_IN_FOCUS_VA         0x0A037DBED0ULL /* uint8_t: 1=green-box IN_FOCUS, 0=unlocked   */
#define Z8_DRAM_CAL1_PTR_VA               0x0A03751398ULL /* uint64_t*: base of 0x2D00 B cal1 block      */
#define Z8_CAL1_TOTAL_BYTES               0x2D00u         /* 11,520 B                                    */
#define Z8_CAL1_AF_SUB_OFFSET             0x0C04u         /* 0x40DB2A1C returns cal1_base + 0xC04        */

/* L4 0x40DFF63C, 0x40DFF990 & 0x40E094F8 Verified Constants */
#define Z8_L4_EXPIRE_US                   500000u         /* 0x7A11F = 499,999 us                        */
#define Z8_L4_EYE_MIN_L4_DIM              0x00C0u         /* 192 in L4 scaled coords (0x40E094F8)        */
#define Z8_B1_COAST_HARD_CAP_US           1000000u        /* Hard 1.0 s safety cap (NEVER freezes AF!)   */
#define Z8_HOOK_L4_COPY_VA                0x40DFF990ULL   /* bl #0x4127A900 memcpy(L4_HDR,STAGING,0x2B68)*/
#define Z8_HOOK_L4_COPY_ORIG_INSN         0x9411EBDCu     /* Exact raw 32-bit word in z8-c311-main.bin   */
#define Z8_DRAM_L4_HDR_VA                 0x0A037D3D50ULL /* 0x2B68 B L4 buffer (+0x10 = primary REC)    */
#define Z8_DRAM_L4_REC_VA                 0x0A037D3D60ULL /* Primary 0x100 B L4 record                   */
#define Z8_DRAM_L4_GRID_RECT_VA           0x0A037D9448ULL /* u16[4]: gx0, gy0, gx1, gy1 in sensor px     */

/* Lock-Free Post-B1 -> L4 Seqlock Sync Mailbox ('B1L4', 32 B @ 0x0A11723700) + Telemetry (16 B @ +0x20)
 * Placed immediately after 'L5HY' (0x0A117236E0..36FF) in verified zeroed free static DRAM. */
#define Z8_B1_L4_SYNC_VA                  0x0A11723700ULL
#define Z8_B1_L4_TELEM_VA                 0x0A11723720ULL
#define Z8_B1_L4_SYNC_MAGIC               0x344C3142u     /* 'B1L4'                                      */
#define Z8_B1_L4_FL_VALID                 (1u << 0)
#define Z8_B1_L4_FL_MUTATED               (1u << 1)
#define Z8_B1_L4_FL_VETOED                (1u << 2)
#define Z8_B1_L4_FL_SAME_GRP              (1u << 3)
#define Z8_B1_L4_ORIG_SLOT_SHIFT          4u
#define Z8_B1_L4_ORIG_SLOT_NONE           7u

typedef struct z8_b1_l4_sync_mbox {
    uint32_t seq;          /* +0x00: seqlock (even = stable, odd = writing) */
    uint32_t magic;        /* +0x04: 'B1L4' (0x344C3142)                    */
    uint32_t frame_id;     /* +0x08: pkt->frame_id                          */
    uint8_t  flags;        /* +0x0C: Z8_B1_L4_FL_* | (orig_slot << 4)       */
    uint8_t  subj_type;    /* +0x0D: stock ROM subject_type (0..3)          */
    uint8_t  aux_code;     /* +0x0E: stock ROM aux_code (0..7)              */
    int8_t   final_slot;   /* +0x0F: -1 or 0..5                             */
    int16_t  post_cx;      /* +0x10: post-B1 active part cx (CV fw x fh)    */
    int16_t  post_cy;      /* +0x12: post-B1 active part cy                 */
    int16_t  post_w;       /* +0x14: post-B1 active part w                  */
    int16_t  post_h;       /* +0x16: post-B1 active part h                  */
    int16_t  pre_cx;       /* +0x18: pre-B1 orig_slot cx                    */
    int16_t  pre_cy;       /* +0x1A: pre-B1 orig_slot cy                    */
    int16_t  cv_w;         /* +0x1C: CV width (384)                         */
    int16_t  cv_h;         /* +0x1E: CV height (256 / 216)                  */
} z8_b1_l4_sync_mbox_t;

_Static_assert(sizeof(z8_b1_l4_sync_mbox_t) == 32u, "z8_b1_l4_sync_mbox_t must be 32 B");

typedef struct z8_b1_l4_sync_telem {
    uint32_t l4_hook_calls;      /* +0x00: total calls at 0x40DFF990           */
    uint32_t l4_sync_hits;       /* +0x04: total L4 records updated            */
    uint32_t l4_eye_floor_hits;  /* +0x08: L4 eye records synced (>=14x14 CV)  */
    uint32_t l4_last_sens_wh;    /* +0x0C: low16=sw, high16=sh written to L4   */
} z8_b1_l4_sync_telem_t;

_Static_assert(sizeof(z8_b1_l4_sync_telem_t) == 16u, "z8_b1_l4_sync_telem_t must be 16 B");

/* Fixed Zero-Collision DRAM Placement for Z8AfB1State ('AFB1', exact 256 B)
 * Lives cleanly at 0x0A1171CE00..0x0A1171CEFF right after Z8FaceGallery (0xBC00..0xCD7F),
 * with 32,000 B free before AIH1 (0x24C00): ZERO overlap with ZSQ1/ZFP1/ZAU1/AIH1/ZSP1! */
#define Z8_AF_B1_STATE_VA                 0x0A1171CE00ULL /* Exact 256 B (0x0A1171CE00..0x0A1171CEFF)    */
#define Z8_AF_B1_MAGIC                    0x31424641u     /* 'AFB1'                                      */
#define Z8_AF_B1_VERSION                  1u
#ifndef Z8_NF_MOD_AF_B1
#define Z8_NF_MOD_AF_B1                   (1u << 8)       /* Free bit 8 in Z8NfControlState.enabled_mask */
#endif

/* ============================================================================
 * 2. Exact 37x25 PDAF Depth Grid Layout (*0x0A04964028)
 * ============================================================================ */

typedef struct z8_pdaf_depth_grid {
    uint32_t header;                                            /* +0x0000                     */
    int16_t  depth_val[Z8_PDAF_GRID_ROWS][Z8_PDAF_GRID_COLS];   /* +0x0004..+0x073D (1,850 B)  */
    uint8_t  depth_bin[Z8_PDAF_GRID_ROWS][Z8_PDAF_GRID_COLS];   /* +0x073E..+0x0ADA (  925 B)  */
    uint8_t  invalid_flag[Z8_PDAF_GRID_ROWS][Z8_PDAF_GRID_COLS];/* +0x0ADB..+0x0E77 (  925 B)  */
    int16_t  geom_pad0;                                         /* +0x0E78                     */
    int16_t  geom_pad1;                                         /* +0x0E7A                     */
    int16_t  origin_x;                                          /* +0x0E7C                     */
    int16_t  origin_y;                                          /* +0x0E7E                     */
    int16_t  cell_w;                                            /* +0x0E80                     */
    int16_t  cell_h;                                            /* +0x0E82                     */
} z8_pdaf_depth_grid_t;

_Static_assert(offsetof(z8_pdaf_depth_grid_t, depth_val)    == 0x0004u, "depth_val +0x004");
_Static_assert(offsetof(z8_pdaf_depth_grid_t, depth_bin)    == 0x073Eu, "depth_bin +0x73E");
_Static_assert(offsetof(z8_pdaf_depth_grid_t, invalid_flag) == 0x0ADBu, "invalid_flag +0xADB");
_Static_assert(offsetof(z8_pdaf_depth_grid_t, origin_x)     == 0x0E7Cu, "origin_x +0xE7C");
_Static_assert(offsetof(z8_pdaf_depth_grid_t, cell_w)       == 0x0E80u, "cell_w +0xE80");
_Static_assert(offsetof(z8_pdaf_depth_grid_t, cell_h)       == 0x0E82u, "cell_h +0xE82");

/* ============================================================================
 * 3. Feature Flags & Wave 2 Core 2 Lock-Free Seqlock Mailbox (Exact 32 B)
 * ============================================================================ */

/* Feature toggles in Z8AfB1State.feature_mask */
#define Z8_B1_FEAT_PART_TIGHTEN           (1u << 0) /* AF-OSD decoupled Body/Head/Face ROI tighten */
#define Z8_B1_FEAT_DEPTH_SHRINK           (1u << 1) /* 37x25 PDAF bimodal foreground cluster shrink*/
#define Z8_B1_FEAT_BIAS_CANCEL            (1u << 2) /* 53/s DET<->TRK Q8 bias + alpha-beta damper  */
#define Z8_B1_FEAT_COAST_REFRESH          (1u << 3) /* L4 0x40DFF63C P2 coast refresh (<= 1.0 s)   */
#define Z8_B1_FEAT_WAVE2_MBOX             (1u << 4) /* Core 2 BIRDNP/FACENP_V2 eye/twig consumer   */
#define Z8_B1_FEAT_ALL                    (Z8_B1_FEAT_PART_TIGHTEN | Z8_B1_FEAT_DEPTH_SHRINK | \
                                           Z8_B1_FEAT_BIAS_CANCEL  | Z8_B1_FEAT_COAST_REFRESH | \
                                           Z8_B1_FEAT_WAVE2_MBOX)

/* Behavioral flags in Z8AfB1State.flags */
#define Z8_B1_FLAG_STANDALONE_NO_NF       (1u << 0) /* Bypass Z8NfControlState gate (tests/PoC)    */
#define Z8_B1_FLAG_SHADOW_ONLY            (1u << 1) /* Read-only AFT1 capture; ZERO pkt mutation!  */
#define Z8_B1_FLAG_RESPECT_MANUAL         (1u << 2) /* 100% instant yield on manual L/R override   */
#define Z8_B1_FLAG_DEFAULT_MASK           (Z8_B1_FLAG_RESPECT_MANUAL)

/* Wave 2 Core 2 Mailbox flags (z8_b1_wave2_mbox_t.flags) */
#define Z8_B1_W2_FLAG_EYE_VALID           (1u << 0) /* High-res 96x64 refined eye box present      */
#define Z8_B1_W2_FLAG_TWIG_VETO           (1u << 1) /* Hard-negative twig/branch veto on PRIMARY   */
#define Z8_B1_W2_FLAG_RIGHT_EYE           (1u << 2) /* Target eye_right slot instead of eye_left   */

/* 32-byte lock-free seqlock mailbox for Wave 2 Core 2 BIRDNP.BIN / FACENP_V2
 * Writer protocol: seq++ (odd) -> dmb ishst -> write payload -> dmb ishst -> seq++ (even). */
typedef struct z8_b1_wave2_mbox {
    uint32_t seq;             /* +0x00: seqlock (even = stable snapshot, odd = writing) */
    uint32_t frame_id;        /* +0x04: CV frame_id when Core 2 computed this result    */
    int32_t  group_id;        /* +0x08: target SubjectGroup.group_id (-1 = none)        */
    uint32_t flags;           /* +0x0C: Z8_B1_W2_FLAG_* bitmask                         */
    int16_t  eye_cx;          /* +0x10: refined eye center X (CV pixel coords)          */
    int16_t  eye_cy;          /* +0x12: refined eye center Y (CV pixel coords)          */
    int16_t  eye_w;           /* +0x14: refined eye width  (CV pixel coords)            */
    int16_t  eye_h;           /* +0x16: refined eye height (CV pixel coords)            */
    int16_t  eye_conf_q15;    /* +0x18: refined eye confidence [0..32767]               */
    int16_t  twig_score_q15;  /* +0x1A: twig/background false-positive score [0..32767] */
    uint32_t model_tag;       /* +0x1C: 'BN96' / 'FN96' producer tag                    */
} z8_b1_wave2_mbox_t;

_Static_assert(sizeof(z8_b1_wave2_mbox_t) == 32u, "z8_b1_wave2_mbox_t must be 32 B");

/* ============================================================================
 * 4. Compact Fixed DRAM State: Z8AfB1State ('AFB1', Exact 256 B <= 256 B!)
 * ============================================================================ */

/* Compact cached PRIMARY entry snapshot for L4 500ms occlusion coast handoff (32 B) */
typedef struct z8_b1_coast_cache {
    int32_t  group_id;        /* +0x00: cached primary group_id (-1 = invalid)          */
    uint32_t subject_type;    /* +0x04: cached entries[0].subject_type                  */
    uint32_t aux_code;        /* +0x08: cached entries[0].aux_code                      */
    uint32_t active_slot;     /* +0x0C: 0=face,1=head,2=eyeL,3=eyeR,4=bodyA,5=body      */
    int16_t  cx;              /* +0x10: last valid tightened center X                   */
    int16_t  cy;              /* +0x12: last valid tightened center Y                   */
    int16_t  w;               /* +0x14: last valid tightened width                      */
    int16_t  h;               /* +0x16: last valid tightened height                     */
    int32_t  conf;            /* +0x18: last valid confidence                           */
    uint32_t valid;           /* +0x1C: 1 = cache populated                             */
} z8_b1_coast_cache_t;

_Static_assert(sizeof(z8_b1_coast_cache_t) == 32u, "z8_b1_coast_cache_t must be 32 B");

typedef struct z8_af_b1_state {
    /* 0x00..0x2F (48 B): Identity, Opt-In Controls & Tuning */
    uint32_t magic;                 /* +0x00: 'AFB1' (0x31424641)                       */
    uint32_t version;               /* +0x04: 1                                         */
    uint32_t enabled;               /* +0x08: 0=passthrough, 1=active                   */
    uint32_t feature_mask;          /* +0x0C: Z8_B1_FEAT_* bitmask                      */
    uint32_t flags;                 /* +0x10: Z8_B1_FLAG_* (bit1 = shadow_only!)        */
    uint16_t body_shrink_pct;       /* +0x14: Body ROI scale % (default 68, range 55..100) */
    uint16_t head_shrink_pct;       /* +0x16: Head/Face scale % (default 78, range 65..100)*/
    uint16_t depth_gap_bins;        /* +0x18: Bimodal gap threshold in bins (default 3) */
    uint16_t min_roi_px;            /* +0x1A: Safe min shrunk ROI dim in CV px (def 12) */
    uint32_t coast_cap_us;          /* +0x1C: Hard P2 coast cap (<= 1,000,000 us)       */
    uint32_t trace_armed;           /* +0x20: 0=disarmed fast-path, 1=AFT1 trace armed  */
    uint32_t trace_buf_bytes;       /* +0x24: capacity of trace_buf_va                  */
    uint64_t trace_buf_va;          /* +0x28: opt-in AFT1 ring buffer VA (0 when off)   */

    /* 0x30..0x5F (48 B): DET<->TRK Bias Canceller + Policy v2 Coast Handoff */
    int32_t  bias_gid;              /* +0x30: active group_id for bias/filter (-1)      */
    int32_t  bias_x_q8;             /* +0x34: Q8 EMA(det_cx - trk_cx)                   */
    int32_t  bias_y_q8;             /* +0x38: Q8 EMA(det_cy - trk_cy)                   */
    int32_t  filt_x_q8;             /* +0x3C: Q8 filtered center X                      */
    int32_t  filt_y_q8;             /* +0x40: Q8 filtered center Y                      */
    int16_t  vel_x_q8;              /* +0x44: Q8 velocity X (clamped)                   */
    int16_t  vel_y_q8;              /* +0x46: Q8 velocity Y (clamped)                   */
    uint8_t  bias_inited;           /* +0x48: 1 once bias EMA initialized               */
    uint8_t  filt_inited;           /* +0x49: 1 once alpha-beta filter initialized      */
    uint8_t  pol_coast_active;      /* +0x4A: written by SubjectPolicy v2 during coast  */
    uint8_t  pol_pan_active;        /* +0x4B: written by SubjectPolicy v2 during pan    */
    int16_t  pol_pred_cx_q12;       /* +0x4C: SubjectPolicy v2 coast predicted X (Q12)  */
    int16_t  pol_pred_cy_q12;       /* +0x4E: SubjectPolicy v2 coast predicted Y (Q12)  */
    uint64_t coast_start_us;        /* +0x50: monotonic us when L4 coast started        */
    int32_t  pol_coast_gid;         /* +0x58: coasting group_id from SubjectPolicy v2   */
    uint32_t last_frame_id;         /* +0x5C: last AF packet frame_id seen              */

    /* 0x60..0x7F (32 B): Cached Primary Foreground ROI for L4 500ms Coast */
    z8_b1_coast_cache_t coast_cache;/* +0x60..+0x7F (32 B)                              */

    /* 0x80..0x9F (32 B): Wave 2 Core 2 Seqlock Mailbox (BIRDNP.BIN / FACENP_V2) */
    z8_b1_wave2_mbox_t wave2_mbox;  /* +0x80..+0x9F (32 B)                              */

    /* 0xA0..0xFF (96 B): Live Telemetry Counters (Inspectable via USB peek) */
    uint32_t hook_calls;            /* +0xA0: total calls at 0x410EDCDC                 */
    uint32_t bypass_disabled;       /* +0xA4: disarmed / SAFE.FLAG passthroughs         */
    uint32_t bypass_manual;         /* +0xA8: instant manual L/R yields                 */
    uint32_t shadow_only_calls;     /* +0xAC: read-only trace calls (0 pkt mutations)   */
    uint32_t part_tighten_hits;     /* +0xB0: Body/Head/Face ROI tighten mutations      */
    uint32_t depth_shrink_hits;     /* +0xB4: 37x25 bimodal foreground cluster shrinks  */
    uint32_t bias_cancel_hits;      /* +0xB8: DET<->TRK ping-pong corrections applied   */
    uint32_t coast_refresh_hits;    /* +0xBC: L4 500ms coast refreshes injected         */
    uint32_t coast_cap_releases;    /* +0xC0: hard <= 1.0s safety cap releases          */
    uint32_t wave2_eye_hits;        /* +0xC4: Wave 2 refined eye injections             */
    uint32_t wave2_twig_vetoes;     /* +0xC8: Wave 2 twig false-positive vetoes         */
    uint32_t eye_floor_guards;      /* +0xCC: prevented eye box shrinking below floor   */
    uint32_t trace_frames_written;  /* +0xD0: AFT1 frames written                       */
    int16_t  last_near_bin;         /* +0xD4: last foreground depth bin (0..29, -1=none)*/
    int16_t  last_far_bin;          /* +0xD6: last background depth bin (0..29, -1=none)*/
    int16_t  last_pre_w;            /* +0xD8: last pre-B1 primary width                 */
    int16_t  last_post_w;           /* +0xDA: last post-B1 primary width                */
    uint32_t last_af_in_focus;      /* +0xDC: last sampled 0x0A037DBED0                 */
    uint32_t reserved[8];           /* +0xE0..+0xFF (32 B)                              */
} Z8AfB1State;

_Static_assert(sizeof(Z8AfB1State) == 256u, "Z8AfB1State must be exact 256 B (<= 256 B)");
_Static_assert(offsetof(Z8AfB1State, trace_buf_va) == 0x28u, "trace_buf_va +0x28");
_Static_assert(offsetof(Z8AfB1State, bias_gid)     == 0x30u, "bias_gid +0x30");
_Static_assert(offsetof(Z8AfB1State, coast_cache)  == 0x60u, "coast_cache +0x60");
_Static_assert(offsetof(Z8AfB1State, wave2_mbox)   == 0x80u, "wave2_mbox +0x80");
_Static_assert(offsetof(Z8AfB1State, hook_calls)   == 0xA0u, "hook_calls +0xA0");

/* ============================================================================
 * 5. Opt-In Read-Only 'AFT1' Ring Buffer ABI (AFTRACE.REQ, Exact 16,640 B)
 * ============================================================================ */

#define Z8_AFT1_MAGIC                     0x31544641u     /* 'AFT1'                                */
#define Z8_AFT1_VERSION                   1u
#define Z8_AFT1_MAX_FRAMES                128u            /* 128 x 128 B = 16,384 B                */
#define Z8_AFT1_HDR_BYTES                 256u
#define Z8_AFT1_FRAME_BYTES               128u
#define Z8_AFT1_TOTAL_BYTES               (Z8_AFT1_HDR_BYTES + Z8_AFT1_MAX_FRAMES * Z8_AFT1_FRAME_BYTES)

typedef enum z8_aft1_state {
    Z8_AFT1_DISARMED  = 0u,
    Z8_AFT1_ARMED     = 1u,
    Z8_AFT1_RECORDING = 2u,
    Z8_AFT1_DONE      = 3u,
    Z8_AFT1_STOPPED   = 4u
} z8_aft1_state_t;

/* Per-frame AFT1 trace flags */
#define Z8_AFT1_FFLAG_SHADOW_ONLY         (1u << 0)
#define Z8_AFT1_FFLAG_PART_TIGHTENED      (1u << 1)
#define Z8_AFT1_FFLAG_DEPTH_SHRUNK        (1u << 2)
#define Z8_AFT1_FFLAG_BIAS_CANCELLED      (1u << 3)
#define Z8_AFT1_FFLAG_COAST_REFRESHED     (1u << 4)
#define Z8_AFT1_FFLAG_WAVE2_APPLIED       (1u << 5)
#define Z8_AFT1_FFLAG_BIMODAL_SCENE       (1u << 6)
#define Z8_AFT1_FFLAG_AF_IN_FOCUS         (1u << 7)

typedef struct z8_aft1_frame {
    /* 0x00..0x1F (32 B): Synchronization & System Telemetry */
    uint32_t frame_id;          /* +0x00: 0x04150002 pkt->frame_id                  */
    uint32_t ts_rel_us;         /* +0x04: elapsed us from trace start_ts_us         */
    uint32_t gyro_state;        /* +0x08: 0x0A03BD4D08 (3=STATIC,2=SLOW,1=PAN,0=OFF)*/
    uint32_t pkt_status_flags;  /* +0x0C: pkt->status_flags                         */
    int32_t  pri_gid;           /* +0x10: entries[0].group_id (-1 if empty)         */
    uint8_t  entry_count;       /* +0x14: pkt->entry_count                          */
    uint8_t  pri_prio_inv;      /* +0x15: entries[0].priority_inv (0=PRIMARY)       */
    uint8_t  active_part_slot;  /* +0x16: 0=face,1=head,2=eyeL,3=eyeR,4=bAlt,5=body */
    uint8_t  detect_status;     /* +0x17: active part detect_status (0..8)          */
    uint8_t  pos_src_mode;      /* +0x18: SubjectDb pos_src_mode (0=TRK,1=DET,2=PRD)*/
    uint8_t  af_in_focus;       /* +0x19: 0x0A037DBED0 (1=green-box locked)         */
    uint8_t  b1_flags;          /* +0x1A: Z8_AFT1_FFLAG_* bitmask                   */
    uint8_t  manual_active;     /* +0x1B: 0x0A04851DA0                              */
    int16_t  af_roi_cx_q12;     /* +0x1C: real user AF ROI center X (Q12)           */
    int16_t  af_roi_cy_q12;     /* +0x1E: real user AF ROI center Y (Q12)           */

    /* 0x20..0x3F (32 B): Pre-B1 & Post-B1 Primary Box + Packet ROI */
    int16_t  pre_cx;            /* +0x20 */
    int16_t  pre_cy;            /* +0x22 */
    int16_t  pre_w;             /* +0x24 */
    int16_t  pre_h;             /* +0x26 */
    int16_t  post_cx;           /* +0x28 */
    int16_t  post_cy;           /* +0x2A */
    int16_t  post_w;            /* +0x2C */
    int16_t  post_h;            /* +0x2E */
    int16_t  pkt_roi_x;         /* +0x30: pkt->roi_x (+0x1D20)                      */
    int16_t  pkt_roi_y;         /* +0x32: pkt->roi_y (+0x1D22)                      */
    int16_t  pkt_roi_w;         /* +0x34: pkt->roi_w (+0x1D24)                      */
    int16_t  pkt_roi_h;         /* +0x36: pkt->roi_h (+0x1D26)                      */
    int16_t  bias_x_q8;         /* +0x38: clamped Q8 DET-TRK bias X                 */
    int16_t  bias_y_q8;         /* +0x3A: clamped Q8 DET-TRK bias Y                 */
    int32_t  pri_conf;          /* +0x3C: active part confidence                    */

    /* 0x40..0x7F (64 B): Synchronized 37x25 PDAF Depth Bimodal Telemetry */
    int8_t   near_bin;          /* +0x40: foreground cluster bin (0..29, -1=none)   */
    int8_t   far_bin;           /* +0x41: background peak bin    (0..29, -1=none)   */
    uint8_t  bin_gap;           /* +0x42: far_bin - near_bin (0 if not bimodal)     */
    uint8_t  grid_col0;         /* +0x43: sampled grid col start (0..36)            */
    uint8_t  grid_col1;         /* +0x44: sampled grid col end   (0..36)            */
    uint8_t  grid_row0;         /* +0x45: sampled grid row start (0..24)            */
    uint8_t  grid_row1;         /* +0x46: sampled grid row end   (0..24)            */
    uint8_t  coast_active;      /* +0x47: Policy v2 coast_active                    */
    uint16_t depth_valid_cnt;   /* +0x48: valid PDAF cells inside pre-B1 box        */
    uint16_t depth_near_cnt;    /* +0x4A: cells in [near_bin, near_bin+1]           */
    uint16_t depth_far_cnt;     /* +0x4C: cells in [near_bin+gap .. 29]             */
    int16_t  min_depth_i16;     /* +0x4E: minimum raw int16_t depth in box          */
    int16_t  max_depth_i16;     /* +0x50: maximum raw int16_t depth in box          */
    uint16_t post_near_cnt;     /* +0x52: foreground cells inside post-B1 box       */
    uint16_t post_far_cnt;      /* +0x54: background cells remaining in post-B1 box */
    uint16_t reserved_u16;      /* +0x56                                            */
    uint8_t  hist_15[15];       /* +0x58..+0x66: 15 coarse depth bins (pairs 2*k..2*k+1) */
    uint8_t  _pad67;            /* +0x67                                            */
    uint32_t reserved[6];       /* +0x68..+0x7F (24 B)                              */
} z8_aft1_frame_t;

_Static_assert(sizeof(z8_aft1_frame_t) == 128u, "z8_aft1_frame_t must be exact 128 B");
_Static_assert(offsetof(z8_aft1_frame_t, pre_cx)   == 0x20u, "pre_cx +0x20");
_Static_assert(offsetof(z8_aft1_frame_t, near_bin) == 0x40u, "near_bin +0x40");

typedef struct z8_aft1_hdr {
    uint32_t magic;             /* +0x00: 'AFT1' (0x31544641)                       */
    uint32_t version;           /* +0x04: 1                                         */
    uint32_t armed;             /* +0x08: 0=disarmed, 1=armed                       */
    uint32_t state;             /* +0x0C: z8_aft1_state_t                           */
    uint32_t mode;              /* +0x10: 0=oneshot freeze, 1=rolling ring          */
    uint32_t stride;            /* +0x14: record every Nth unique frame (1..8)      */
    uint32_t max_frames;        /* +0x18: 1..128 (default 128)                      */
    uint32_t frames_written;    /* +0x1C: total frames written (capped mode 0)      */
    uint32_t write_idx;         /* +0x20: next write slot (0..max_frames-1)         */
    uint32_t total_callbacks;   /* +0x24: total B1 callbacks while armed            */
    uint32_t last_frame_id;     /* +0x28: last frame_id recorded                    */
    int16_t  cv_w;              /* +0x2C: CV frame width (384)                      */
    int16_t  cv_h;              /* +0x2E: CV frame height (256 photo / 216 video)   */
    uint64_t start_ts_us;       /* +0x30: timestamp of first frame                  */
    uint64_t end_ts_us;         /* +0x38: timestamp of latest frame                 */
    uint32_t crc_ready;         /* +0x40: 1 once finalized                          */
    uint32_t frames_crc32;      /* +0x44: IEEE CRC32 over written frame slots       */
    uint32_t header_crc32;      /* +0x48: IEEE CRC32 over hdr [0x00..0x47]          */
    uint32_t reserved[45];      /* +0x4C..+0xFF (180 B)                             */
} z8_aft1_hdr_t;

_Static_assert(sizeof(z8_aft1_hdr_t) == 256u, "z8_aft1_hdr_t must be exact 256 B");
_Static_assert(offsetof(z8_aft1_hdr_t, header_crc32) == 0x48u, "header_crc32 +0x48");

typedef struct z8_aft1_ring {
    z8_aft1_hdr_t   hdr;
    z8_aft1_frame_t frames[Z8_AFT1_MAX_FRAMES];
} z8_aft1_ring_t;

_Static_assert(sizeof(z8_aft1_ring_t) == Z8_AFT1_TOTAL_BYTES, "z8_aft1_ring_t must be 16,640 B");

/* ============================================================================
 * 6. Public Entry Points & Host Test Harness Environment
 * ============================================================================ */

void z8_af_b1_init_defaults(volatile Z8AfB1State *st);

/* Inline trace arm/disarm helpers (called by SD-card loader & host tests; 0 B ROM cost in B1) */
static inline void z8_af_b1_arm_trace(
    volatile Z8AfB1State *st, volatile z8_aft1_ring_t *ring,
    uint32_t mode, uint32_t stride, uint32_t max_frames
) {
    if (!st || !ring) return;
    volatile uint32_t *hw = (volatile uint32_t *)&ring->hdr;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(z8_aft1_hdr_t) / 4u); ++i) hw[i] = 0u;
    ring->hdr.version    = Z8_AFT1_VERSION;
    ring->hdr.mode       = (mode != 0u) ? 1u : 0u;
    ring->hdr.stride     = (stride < 1u) ? 1u : ((stride > 8u) ? 8u : stride);
    ring->hdr.max_frames = (max_frames == 0u || max_frames > Z8_AFT1_MAX_FRAMES) ? Z8_AFT1_MAX_FRAMES : max_frames;
    ring->hdr.state      = (uint32_t)Z8_AFT1_ARMED;
    ring->hdr.magic      = Z8_AFT1_MAGIC;
    st->trace_buf_va     = (uint64_t)(uintptr_t)ring;
    st->trace_buf_bytes  = (uint32_t)sizeof(z8_aft1_ring_t);
    __atomic_store_n(&ring->hdr.armed, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&st->trace_armed, 1u, __ATOMIC_RELEASE);
}

static inline void z8_af_b1_disarm_trace(volatile Z8AfB1State *st) {
    if (!st) return;
    __atomic_store_n(&st->trace_armed, 0u, __ATOMIC_RELEASE);
    uint64_t va = st->trace_buf_va;
    if (va != 0ULL) {
        volatile z8_aft1_ring_t *ring = (volatile z8_aft1_ring_t *)(uintptr_t)va;
        if (ring->hdr.magic == Z8_AFT1_MAGIC) {
            __atomic_store_n(&ring->hdr.armed, 0u, __ATOMIC_RELEASE);
            if (ring->hdr.state != (uint32_t)Z8_AFT1_DONE) ring->hdr.state = (uint32_t)Z8_AFT1_STOPPED;
        }
    }
}

/* Hook Site B1 (0x410EDCDC) Entrypoint: mutates 0x04150002 pkt in-place (or shadow-only trace) */
void z8_hook_b1_on_af_packet(z8_af_subject_packet_t *pkt);

/* Post-memcpy L4 (0x40DFF990 -> 0x0A037D3D50) Sync Entrypoint */
void z8_l4_post_copy_sync(void);

/* Pure helper: sample 37x25 PDAF depth grid inside CV box [cx,cy,w,h] (returns 1 if valid cells found).
 * Exact 40-byte layout mirrors z8_aft1_frame_t[+0x40..+0x67] for zero-overhead 10-word copy! */
typedef struct z8_b1_depth_stats {
    _Alignas(4) int8_t near_bin; /* +0x00: Nearest foreground bin (0..29, -1 if none) */
    int8_t   far_bin;          /* +0x01: Farthest background bin (0..29, -1 if none)*/
    uint8_t  gap_bins;         /* +0x02: far_bin - near_bin                         */
    uint8_t  col0;             /* +0x03: Box grid col start                         */
    uint8_t  col1;             /* +0x04: Box grid col end                           */
    uint8_t  row0;             /* +0x05: Box grid row start                         */
    uint8_t  row1;             /* +0x06: Box grid row end                           */
    uint8_t  bimodal;          /* +0x07: 1 if gap_bins >= thresh && near/far valid  */
    uint16_t valid_cnt;        /* +0x08: Valid cells in box                         */
    uint16_t near_cnt;         /* +0x0A: Foreground cells in [near_bin..near_bin+1] */
    uint16_t far_cnt;          /* +0x0C: Background cells >= near_bin + gap_thresh  */
    int16_t  min_depth_i16;    /* +0x0E: Min raw int16_t depth                      */
    int16_t  max_depth_i16;    /* +0x10: Max raw int16_t depth                      */
    uint8_t  fg_col0, fg_col1; /* +0x12: Foreground cluster [near..near+1] cols     */
    uint8_t  fg_row0, fg_row1; /* +0x14: Foreground cluster [near..near+1] rows     */
    uint16_t _pad16;           /* +0x16                                             */
    uint8_t  hist_15[15];      /* +0x18..+0x26: Coarse 15-bin histogram             */
    uint8_t  _pad27;           /* +0x27                                             */
} z8_b1_depth_stats_t;

_Static_assert(sizeof(z8_b1_depth_stats_t) == 40u, "z8_b1_depth_stats_t exact 40 B");
_Static_assert(offsetof(z8_b1_depth_stats_t, hist_15) == 0x18u, "hist_15 mirrors aft1 +0x58");

int z8_af_b1_analyze_depth_box(
    const z8_pdaf_depth_grid_t *grid,
    int32_t cx, int32_t cy, int32_t w, int32_t h,
    int32_t frame_w, int32_t frame_h,
    uint32_t gap_thresh,
    z8_b1_depth_stats_t *out
);

/* Pure helper: read real user AF focus-point / wide-area center in Q12 [0..4096] */
#ifdef Z8_AF_B1_HOST_TEST
void z8_af_b1_read_user_af_center_q12(int32_t *out_cx_q12, int32_t *out_cy_q12);
#else
static inline void z8_af_b1_read_user_af_center_q12(int32_t *out_cx_q12, int32_t *out_cy_q12) {
    int32_t cx = 2048, cy = 2048;
    const volatile int16_t *qr = (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_AF_AREA_Q12_RECT_VA;
    if (qr[2] > 0 && qr[3] > 0 && (uint32_t)(qr[0] - 1) < 4095u && (uint32_t)(qr[1] - 1) < 4095u) {
        cx = qr[0]; cy = qr[1];
    } else {
        const volatile int16_t *gxy = (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_AF_GRID_XY_VA;
        if ((uint32_t)gxy[0] < Z8_PDAF_GRID_COLS && (uint32_t)gxy[1] < Z8_PDAF_GRID_ROWS) {
            cx = ((gxy[0] * 2 + 1) * 2048) / (int32_t)Z8_PDAF_GRID_COLS;
            cy = ((gxy[1] * 2 + 1) * 2048) / (int32_t)Z8_PDAF_GRID_ROWS;
        }
    }
    *out_cx_q12 = cx; *out_cy_q12 = cy;
}
#endif

#ifdef Z8_AF_B1_HOST_TEST
struct z8_ai_hub_state;
typedef struct z8_af_b1_host_env {
    z8_nf_ctrl_view_t          *nf_ctrl;
    Z8AfB1State                *b1_state;
    const z8_subject_db_t      *subject_db;
    const z8_pdaf_depth_grid_t *depth_grid;
    uint8_t                    *ss_manual_switch_active;
    uint32_t                   *ss_manual_override_state;
    uint32_t                   *ss_switch_cmd;
    int16_t                    *ss_frame_rect;      /* 4 x int16_t: x0,y0,w,h  */
    int16_t                    *ss_af_area_q12_rect;/* 4 x int16_t: cx,cy,w,h  */
    int16_t                    *ss_af_grid_xy;      /* 2 x int16_t: gx,gy      */
    uint32_t                   *cv_gyro_state;
    uint8_t                    *l4_af_in_focus;
    uint64_t                  (*now_us_fn)(void);
    const uint32_t             *photo_af_area_mode;  /* Optional 0x0A03D484A0 SettingDB mode */
    struct z8_ai_hub_state     *ai_hub;              /* Optional AIH1 hub for Wave2 epoch check */
} z8_af_b1_host_env_t;

void z8_af_b1_set_host_env(const z8_af_b1_host_env_t *env);
void z8_af_b1_set_host_l4_buffers(
    uint8_t *l4_hdr_buf,
    const uint16_t *l4_grid_rect4,
    z8_b1_l4_sync_mbox_t *sync_mbox,
    z8_b1_l4_sync_telem_t *sync_telem
);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_AF_B1_ABI_H */
