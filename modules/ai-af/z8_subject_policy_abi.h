/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 (C3.11 / Pure-EL1) Universal Subject Policy Optimizer ABI
 *
 * Operates cleanly inside Hook Site A1 (ROM 0x40FEAEC0: bl #0x40ff8174),
 * immediately before CvAlgorithmService::commitSubjectSelection(z8_commit_ctx_t *ctx).
 *
 * Hard Pure-EL1 Invariants:
 *   - ZERO writable .data/.bss in ROM (all mutable state in boot-cleared DRAM <= 512 B)
 *   - Pure integer C11 (-mgeneral-regs-only -mstrict-align -Oz): 0 FP, 0 SIMD, 0 Q-spills
 *   - Strict O(1) bounded execution (< 5 us worst case, N <= 32)
 *   - 100% instant manual L/R multi-selector yield
 *   - Face-Priority VIP Re-ID coexistence (VIP match always outranks generic policy)
 *   - Strictly preserves 0x40FF8174 invariants: count(rank==2) <= 1, count(rank==1) <= 2
 */
#ifndef Z8_SUBJECT_POLICY_ABI_H
#define Z8_SUBJECT_POLICY_ABI_H

#include <stddef.h>
#include <stdint.h>

#include "z8_subject_select_abi.h"
#include "z8_faceprio_abi.h"
#include "z8_l2_ring_trace_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed Boot-Cleared DRAM Placement & Control Bits (C3.11 / V71.7)
 * ============================================================================ */

/* Placed immediately after Z8FaceGallery (0x0A1171B980 + 4480 B = 0x0A1171CB00)
 * inside the verified boot-zeroed free DRAM tail (0x0A1171B880..0x0A1172B000). */
#define Z8_SUBJ_POLICY_STATE_VA        0x0A11725000ULL /* Relocated r5: 0x0A11725000..5180 (384 B, 0 collision!) */
#ifndef Z8_NF_MOD_SUBJ_POLICY
#define Z8_NF_MOD_SUBJ_POLICY          (1u << 7)       /* Free bit 7 in enabled_mask   */
#endif

#define Z8_SUBJ_POLICY_MAGIC           0x3150535Au     /* 'ZSP1'                       */
#define Z8_SUBJ_POLICY_VERSION         1u

/* ============================================================================
 * 2. Policy Feature Toggles, Category Profiles & Flags
 * ============================================================================ */

/* Toggleable feature bitmask in z8_subject_policy_state_t.feature_mask */
#define Z8_POL_FEAT_STICKY             (1u << 0) /* P1: Sticky primary & anti-decoy jump */
#define Z8_POL_FEAT_COAST_REACQ        (1u << 1) /* P2: Occlusion coast & cross-gid lock */
#define Z8_POL_FEAT_CAT_PROFILE        (1u << 2) /* P3: Custom subject priority profile  */
#define Z8_POL_FEAT_PART_STAB          (1u << 3) /* P4: Eye/Face/Head/Body anti-flicker  */
#define Z8_POL_FEAT_ALL                (Z8_POL_FEAT_STICKY | Z8_POL_FEAT_COAST_REACQ | \
                                        Z8_POL_FEAT_CAT_PROFILE | Z8_POL_FEAT_PART_STAB)

/* Behavioral flags in z8_subject_policy_state_t.flags */
#define Z8_POL_FLAG_STANDALONE_NO_NF   (1u << 0) /* Bypass Z8NfControlState gate         */
#define Z8_POL_FLAG_SYNC_SS_CACHE      (1u << 1) /* Mirror primary to 0x0A04842B00 cache */
#define Z8_POL_FLAG_RESPECT_MANUAL     (1u << 2) /* 100% instant yield on L/R override   */
#define Z8_POL_FLAG_RESPECT_VIP        (1u << 3) /* Yield to active Face-Priority VIP    */
#define Z8_POL_FLAG_DEFAULT_MASK       (Z8_POL_FLAG_SYNC_SS_CACHE | \
                                        Z8_POL_FLAG_RESPECT_MANUAL | \
                                        Z8_POL_FLAG_RESPECT_VIP)

/* P3: Custom Subject Category Priority Profiles */
typedef enum z8_policy_profile {
    Z8_POL_PROFILE_STOCK          = 0, /* Match stock Nikon tie-break (People>Animal>Veh) */
    Z8_POL_PROFILE_BIRD_ANIMAL    = 1, /* Wildlife / Birding: Animal/Bird > People > Veh  */
    Z8_POL_PROFILE_PEOPLE         = 2, /* Portrait / Event: People > Animal/Bird > Veh    */
    Z8_POL_PROFILE_VEHICLE        = 3, /* Motorsport / Aviation: Vehicle/Plane > People   */
    Z8_POL_PROFILE_FOREGROUND     = 4  /* Closest / Largest foreground regardless of type */
} z8_policy_profile_t;

/* 4 Super-Families mapped from Nikon's 14 part categories (0..13) */
typedef enum z8_policy_family {
    Z8_POL_FAM_PEOPLE  = 0, /* FaceInd(0), BodyInd(1), HeadInd(2), LEye(4), REye(5)     */
    Z8_POL_FAM_ANIMAL  = 1, /* AnimalH(6), AnimalE(7), AnimalL(10), AnimalR(11)         */
    Z8_POL_FAM_VEHICLE = 2, /* VehicleMain(8), VehicleSub(9), PlaneCo(12), RiderHe(13)  */
    Z8_POL_FAM_OTHER   = 3  /* Unknown(3) / unclassified                                */
} z8_policy_family_t;

/* Physical Nikon Z8 silicon CV_GYRO_STATE (0x0A03BD4D08) polarity (Stage 4b verified):
 *   3 = STATIC (tripod / steady handheld -> NEVER pan!)
 *   2 = SLOW   (slow pan -> confirm via coherent scene centroid shift >= pan_shift_thresh_q12)
 *   1 = PAN    (fast / whip pan -> pan active)
 *   0 = OFF    (gyro inactive / uninitialized -> NEVER trigger gyro_pan)
 */
#define Z8_GYRO_STATE_OFF              0u
#define Z8_GYRO_STATE_PAN              1u
#define Z8_GYRO_STATE_SLOW             2u
#define Z8_GYRO_STATE_STATIC           3u

/* Default tuning parameters (all pure integer, calibrated for 30 fps LiveView) */
#define Z8_POL_DEF_HYST_MARGIN_PCT     25u  /* Challenger must beat primary by +25%     */
#define Z8_POL_DEF_NORMAL_CONFIRM      4u   /* 4 frames (~133 ms) foreground switch     */
#define Z8_POL_DEF_DECOY_CONFIRM       10u  /* 10 frames (~333 ms) background decoy     */
#define Z8_POL_DEF_PAN_CONFIRM         2u   /* 2 frames (~33-66 ms) intentional reframe */
#define Z8_POL_DEF_COAST_MAX_FRAMES    38u  /* 38 frames (~1.27 s) occlusion memory     */
#define Z8_POL_DEF_PART_DOWN_FRAMES    4u   /* 4 frames (~133 ms) Eye->Face->Head hold  */
#define Z8_POL_DEF_PAN_SHIFT_Q12       56u  /* Coherent shift >= 1.37% frame/frame      */
#define Z8_POL_DEF_REACQ_BASE_Q12      420u /* ~10.2% frame base re-lock gate radius    */
#define Z8_POL_DEF_REACQ_STEP_Q12      24u  /* +0.59% frame gate expansion per frame    */

#define Z8_POL_MAX_PRE_OCCL_GIDS       8u
#define Z8_POL_MAX_MOTION_SAMPLES      4u

/* ============================================================================
 * 3. Compact Fixed DRAM Policy State (Exact Size = 384 B <= 512 B!)
 * ============================================================================ */

typedef struct z8_pol_pos_sample {
    int32_t gid;      /* +0x00: tracked group_id, or -1 if empty */
    int16_t cx_q12;   /* +0x04: previous frame center X in Q12   */
    int16_t cy_q12;   /* +0x06: previous frame center Y in Q12   */
} z8_pol_pos_sample_t;

_Static_assert(sizeof(z8_pol_pos_sample_t) == 8u, "z8_pol_pos_sample_t must be 8 B");

typedef struct z8_subject_policy_state {
    /* 0x000..0x03F (64 B): Identity & Configurable Policy Parameters */
    uint32_t magic;                  /* +0x000: 'ZSP1' (0x3150535A)                */
    uint32_t version;                /* +0x004: 1                                  */
    uint32_t enabled;                /* +0x008: 0=passthrough, 1=active            */
    uint32_t profile;                /* +0x00C: z8_policy_profile_t (0..4)         */
    uint32_t feature_mask;           /* +0x010: Z8_POL_FEAT_* bitmask              */
    uint32_t flags;                  /* +0x014: Z8_POL_FLAG_* bitmask              */
    uint32_t hyst_margin_pct;        /* +0x018: P1 challenger score margin (%)     */
    uint32_t normal_confirm_frames;  /* +0x01C: P1 confirm frames (foreground)     */
    uint32_t decoy_confirm_frames;   /* +0x020: P1 confirm frames (bg decoy)       */
    uint32_t pan_confirm_frames;     /* +0x024: P1 confirm frames (camera pan)     */
    uint32_t coast_max_frames;       /* +0x028: P2 max occlusion coast frames      */
    uint32_t part_downgrade_frames;  /* +0x02C: P4 Eye->Face->Head->Body hold      */
    uint32_t pan_shift_thresh_q12;   /* +0x030: P1 coherent pan shift threshold    */
    uint32_t reacq_gate_base_q12;    /* +0x034: P2 base re-acquisition radius Q12  */
    uint32_t reacq_gate_step_q12;    /* +0x038: P2 radius growth per coast frame   */
    uint32_t last_frame_id;          /* +0x03C: last CV frame_id processed         */

    /* 0x040..0x07F (64 B): P1 Hysteresis & P2 Constant-Velocity Motion Track */
    int32_t  active_gid;             /* +0x040: locked primary group_id, or -1     */
    uint32_t active_family;          /* +0x044: z8_policy_family_t of active track */
    uint32_t active_seen_frames;     /* +0x048: frames active track was observed   */
    int32_t  pending_gid;            /* +0x04C: challenger group_id under confirm  */
    uint32_t pending_streak;         /* +0x050: consecutive challenger frames      */
    uint32_t coast_active;           /* +0x054: 1 if currently coasting occluded   */
    uint32_t coast_frames;           /* +0x058: elapsed coast frames               */
    uint32_t track_valid;            /* +0x05C: 1 if motion track is initialized   */
    int32_t  track_cx_q8;            /* +0x060: Q8 of Q12 center X (cx_q12 << 8)   */
    int32_t  track_cy_q8;            /* +0x064: Q8 of Q12 center Y (cy_q12 << 8)   */
    int32_t  track_vx_q8;            /* +0x068: smoothed velocity X (Q8 of Q12/f)  */
    int32_t  track_vy_q8;            /* +0x06C: smoothed velocity Y (Q8 of Q12/f)  */
    int32_t  track_w_q12;            /* +0x070: tracked width in Q12               */
    int32_t  track_h_q12;            /* +0x074: tracked height in Q12              */
    int32_t  track_area_q12;         /* +0x078: tracked normalized area in Q12     */
    int32_t  track_last_dist_q12;    /* +0x07C: last center distance of primary    */

    /* 0x080..0x0DF (96 B): P4 Part Stabilization, Pan Buffer & Pre-Occlusion Decoys */
    int32_t  part_active_cat;        /* +0x080: stabilized selected_part_cat (-1)  */
    int32_t  part_pending_cat;       /* +0x084: pending downgrade/lateral cat (-1) */
    uint32_t part_down_streak;       /* +0x088: consecutive downgrade frames       */
    uint32_t part_lat_streak;        /* +0x08C: consecutive L<->R eye switch frames*/
    uint32_t pan_active;             /* +0x090: 1 if camera pan detected this frame*/
    uint32_t prev_sample_count;      /* +0x094: valid entries in prev_samples      */
    uint32_t pre_occl_count;         /* +0x098: valid entries in pre_occl_gids     */
    int32_t  last_chosen_gid;        /* +0x09C: final primary gid committed (or -1)*/
    int32_t  pre_occl_gids[Z8_POL_MAX_PRE_OCCL_GIDS];         /* +0x0A0..+0x0BF (32 B) */
    z8_pol_pos_sample_t prev_samples[Z8_POL_MAX_MOTION_SAMPLES]; /* +0x0C0..+0x0DF (32 B) */

    /* 0x0E0..0x11F (64 B): Live Telemetry Counters (Inspectable via USB peek) */
    uint32_t hook_calls;             /* +0x0E0: total calls at 0x40FEAEC0          */
    uint32_t bypass_disabled;        /* +0x0E4: skipped (disabled / NF safe bypass)*/
    uint32_t bypass_manual;          /* +0x0E8: instant manual L/R yields          */
    uint32_t bypass_vip;             /* +0x0EC: Face-Priority VIP Re-ID yields     */
    uint32_t bypass_empty;           /* +0x0F0: skipped (sl->count <= 0 or > 32)   */
    uint32_t sticky_holds;           /* +0x0F4: P1 retained active primary vs stock*/
    uint32_t decoy_blocks;           /* +0x0F8: P1/P2 blocked background decoys    */
    uint32_t pan_switches;           /* +0x0FC: P1 fast pan/reframe switches       */
    uint32_t coast_holds;            /* +0x100: P2 occlusion coast frames held     */
    uint32_t coast_reacqs;           /* +0x104: P2 cross-gid re-acquisitions       */
    uint32_t profile_overrides;      /* +0x108: P3 category profile overrides      */
    uint32_t part_stabilizations;    /* +0x10C: P4 prevented part flickers         */
    uint32_t promotions;             /* +0x110: total rank=2 reassignments         */
    uint32_t invariant_demotes;      /* +0x114: demoted old primary to CANDIDATE   */
    int32_t  last_orig_primary_gid;  /* +0x118: stock primary gid before policy    */
    int32_t  last_manual_flags;      /* +0x11C: packed (cmd<<16)|(ovr<<8)|active   */

    /* 0x120..0x17F (96 B): Reserved for future tuning / telemetry */
    uint32_t reserved[24];           /* +0x120..+0x17F (96 B)                      */
} z8_subject_policy_state_t;

_Static_assert(sizeof(z8_subject_policy_state_t) == 384u, "z8_subject_policy_state_t must be 384 B");
_Static_assert(sizeof(z8_subject_policy_state_t) <= 512u, "z8_subject_policy_state_t must be <= 512 B");
_Static_assert(offsetof(z8_subject_policy_state_t, active_gid) == 0x040u, "active_gid +0x040");
_Static_assert(offsetof(z8_subject_policy_state_t, part_active_cat) == 0x080u, "part_active_cat +0x080");
_Static_assert(offsetof(z8_subject_policy_state_t, hook_calls) == 0x0E0u, "hook_calls +0x0E0");

/* ============================================================================
 * 4. Public Entry Points (Bare-Metal EL1 & Host Simulation/Test Harness)
 * ============================================================================ */

/* Initialize / reset policy state with clean defaults (pure integer, no memset libc dep) */
void z8_subject_policy_init_defaults(volatile z8_subject_policy_state_t *st);

/* Hook Site A1 (0x40FEAEC0) Pre-Commit Entrypoint: mutates ctx->selection_list in-place */
void z8_subject_policy_on_commit(z8_commit_ctx_t *ctx);

/* Pure helper: classify Nikon's 14 subject categories into 4 policy super-families */
uint32_t z8_subject_policy_cat_to_family(int32_t cat);

/* Pure helper: verify 0x40FF8174 invariants (returns 0 if valid, negative firmware error else) */
int32_t z8_subject_policy_check_invariants(const z8_selection_list_t *sl);

#ifdef Z8_SUBJ_POLICY_HOST_TEST
typedef struct z8_policy_host_env {
    z8_nf_ctrl_view_t         *nf_ctrl;
    z8_subject_policy_state_t *pol_state;
    z8_faceprio_state_t       *fp_state;
    uint8_t                   *ss_manual_switch_active;
    uint32_t                  *ss_manual_override_state;
    uint32_t                  *ss_switch_cmd;
    int32_t                   *ss_selected_group_id;
    z8_selection_entry_t      *ss_primary_entry_cache;
    uint32_t                  *ss_primary_cache_valid;
    int16_t                   *ss_frame_rect;   /* 4 x int16_t: x0, y0, w, h */
    uint32_t                  *cv_gyro_state;
    z8_l2_ring_trace_t        *l2_trace;
    uint32_t                  *dsp_core1_state;
    uint32_t                  *dsp_core2_state;
    uint64_t                 (*now_us_fn)(void);
} z8_policy_host_env_t;

void z8_subject_policy_set_host_env(const z8_policy_host_env_t *env);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_SUBJECT_POLICY_ABI_H */
