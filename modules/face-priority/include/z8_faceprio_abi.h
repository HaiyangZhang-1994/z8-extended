/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 (C3.11 / V71.7 Pure-EL1) Face Priority & Re-ID Shared ABI
 *
 * Shared contract between:
 *   - Hook Site A1 @ ROM 0x40FEAEC0 (CvAlgorithmService::selectAndCommit -> 0x40FF8174)
 *   - Layer 0 NV12 Enqueue Tap @ ROM 0x40E9A540 (before layer0_is_dormant_fast)
 *   - CPU1 prio-30 Async Face Re-ID Worker (ARM64 NEON INT8 / future XM6 Core 2 Slot 33)
 *   - ext_cfg.c boot/card-change config loader ({A|B}:\FENESTRA\FACEPRIO.CFG, FACEGAL.BIN)
 *   - Read-Only USB diagnostic probe (z8_nf_probe.py peek 0xA1171B880 ...)
 *
 * Hard Pure-EL1 invariants obeyed:
 *   - ZERO writable .data/.bss in ROM; all mutable state lives in boot-cleared DRAM
 *     0x0A1171B880..0x0A1172B000 (61.875 KiB free after Z8SqRuntimeState @ 0x0A1171B800).
 *   - Natural alignment on every field (SCTLR_EL1.A == 1 strict-alignment safe).
 *   - Pure integer types only (0 FP instructions across all ABI and runtime structs).
 */
#ifndef Z8_FACEPRIO_ABI_H
#define Z8_FACEPRIO_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed Pure-EL1 Control & Boot-Cleared DRAM Allocation (C3.11 / V71.7)
 * ============================================================================ */

#ifndef Z8_NF_CTRL_VA
#define Z8_NF_CTRL_VA                  0x0A1171B090ULL /* Z8NfControlState (112 B)          */
#endif
#ifndef Z8_NF_CTRL_MAGIC
#define Z8_NF_CTRL_MAGIC               0x31464E5Au     /* 'ZNF1'                            */
#endif
#ifndef Z8_NF_MOD_FACEPRIO
#define Z8_NF_MOD_FACEPRIO             (1u << 6)       /* Free bit 6 in enabled_mask (+0x10)*/
#endif
#ifndef Z8_NF_SAVE_FACEPRIO
#define Z8_NF_SAVE_FACEPRIO            (1u << 13)      /* Free bit 13 in save_dirty (+0x34) */
#endif
#define Z8_NF_CTRL_FP_MODE_MIRROR_VA   0x0A1171B0F4ULL /* reserved[0] (+0x64), dumped by USB*/
#define Z8_NF_CTRL_AF_RESET_EPOCH_VA   0x0A1171B0F8ULL /* reserved[1] (+0x68), cross-core reset epoch */
#ifndef Z8_NF_RES_FP_MODE_MIRROR
#define Z8_NF_RES_FP_MODE_MIRROR       0u
#endif
#ifndef Z8_NF_RES_AF_RESET_EPOCH
#define Z8_NF_RES_AF_RESET_EPOCH       1u
#endif

/* Dedicated boot-cleared DRAM region (Unified r103/r116 zero-overlap layout!)
 *   0x0A1171B800..0x0A1171B8CF : C 4.16 Z8SqRuntimeState (208 B, reserved to B8FF)
 *   0x0A1171B900..0x0A1171B9FF : Z8FacePrioState (256 B)
 *   0x0A1171BA00..0x0A1171BBFF : Z8AiUiState     (512 B)
 *   0x0A1171BC00..0x0A1171CD7F : Z8FaceGallery   (4,480 B, legacy FACEGAL.BIN compat)
 *   0x0A1171CD80..0x0A1171CD9F : Z8FpA0bHandoff  (32 B, r123 Hook A0b post-memcpy cmd=6 handoff)
 *   0x0A1171CE00..0x0A1171CEFF : Z8AfB1State     (256 B)
 *   0x0A1171CF00..0x0A1171CF3F : Z8FpA0State     (64 B, Hook A0 handoff & shadow coast)
 *   0x0A1171CF40..0x0A1171CF7F : Z8FpDvMbox      (64 B, r116 Direct-Vision VIP mailbox)
 *   0x0A1171CF80..0x0A1171D07F : Z8FpFaceTelem   (256 B, 'FPST' per-face score telemetry)
 *   0x0A1171E900..0x0A1171F3FF : ZSP1 cands (worker uses heap ctx!) */
#define Z8_FACEPRIO_STATE_VA           0x0A1171B900ULL /* Z8FacePrioState (256 B)           */
#define Z8_FACEPRIO_GALLERY_VA         0x0A1171BC00ULL /* Z8FaceGallery   (4,480 B)         */
#define Z8_FP_A0B_HANDOFF_VA           0x0A1171CD80ULL /* 32 B r123 Hook A0b post-memcpy cmd=6 handoff */
#define Z8_FP_A0B_HANDOFF_MAGIC        0x42304146u     /* 'FA0B'                            */
#define Z8_FACEPRIO_SCRATCH_VA         0x0A1171CF00ULL /* Legacy fallback only (worker uses heap) */
#define Z8_FP_A0_STATE_VA              0x0A1171CF00ULL /* 64 B Hook A0 handoff & shadow coast */
#define Z8_FP_A0_STATE_MAGIC           0x30415046u     /* 'FPA0'                            */
#define Z8_FP_DV_MBOX_VA               0x0A1171CF40ULL /* r116 Direct-Vision VIP mailbox    */
#define Z8_FP_DV_MBOX_MAGIC            0x56445046u     /* 'FPDV'                            */
/* Retain identity for recovery longer than coordinates for AF and drawing. */
#define Z8_FP_DV_COORD_MAX_AGE         2
#define Z8_FP_DV_MAX_FRAME_AGE         48u             /* Max CV frame_id age (~800ms@60Hz) */
#define Z8_FP_L5_EYE_MBOX_VA           0x0A11723640ULL /* 144 B lock-free 4-slot LAND5 eye mailbox ('L5E1') */
#define Z8_FP_L5_EYE_HYST_VA           0x0A117236E0ULL /* 32 B per-group eye suppression hysteresis ('L5HY') */
#define Z8_FP_L5_EYE_MAGIC             0x3145354Cu     /* 'L5E1'                                    */
#define Z8_FP_L5_HYST_MAGIC            0x5948354Cu     /* 'L5HY'                                    */
#define Z8_FP_L5_EYE_MAX_SLOTS         4u
#define Z8_FP_L5_FL_VALID              (1u << 0)       /* Entry populated with valid 5-pt eyes      */
#define Z8_FP_L5_FL_NEAR_RIGHT         (1u << 1)       /* Nose-selected near eye is right eye       */
#define Z8_FP_L5_FL_RESCUE_OK          (1u << 2)       /* High-conf geometry + contrast for B1 AF   */
#define Z8_FP_L5_FL_HAS_FACE_REF       (1u << 3)       /* face_cx/face_cy populated for live dx/dy  */

typedef struct z8_fp_l5_eye_entry {
    int32_t  gid;           /* +0x00: SubjectGroup.group_id (-1 = empty)        */
    uint32_t frame_id;      /* +0x04: per-entry SubjectDb.frame_id              */
    uint16_t gen16;         /* +0x08: low-16 of SubjectGroup.generation_id      */
    uint8_t  flags;         /* +0x0A: Z8_FP_L5_FL_*                             */
    uint8_t  rot_mode;      /* +0x0B: 0=landscape, 1=cw90, 2=ccw90              */
    int16_t  leye_cx;       /* +0x0C: LAND5 left eye X (CV 384x256)             */
    int16_t  leye_cy;       /* +0x0E: LAND5 left eye Y (CV 384x256)             */
    int16_t  reye_cx;       /* +0x10: LAND5 right eye X (CV 384x256)            */
    int16_t  reye_cy;       /* +0x12: LAND5 right eye Y (CV 384x256)            */
    int16_t  near_cx;       /* +0x14: nose-selected near eye X (CV 384x256)     */
    int16_t  near_cy;       /* +0x16: nose-selected near eye Y (CV 384x256)     */
    int16_t  face_cx;       /* +0x18: SubjectDb Face cx when computed           */
    int16_t  face_cy;       /* +0x1A: SubjectDb Face cy when computed           */
    int16_t  eye_dim;       /* +0x1C: suggested eye box dim (CV px)             */
    uint16_t iod_px;        /* +0x1E: inter-ocular distance (CV px)             */
} z8_fp_l5_eye_entry_t;

_Static_assert(sizeof(z8_fp_l5_eye_entry_t) == 32u, "z8_fp_l5_eye_entry_t must be 32 B");

typedef struct z8_fp_l5_eye_mbox {
    uint32_t             seq;       /* +0x00: seqlock (even=stable, odd=writing) */
    uint32_t             magic;     /* +0x04: Z8_FP_L5_EYE_MAGIC ('L5E1')        */
    uint32_t             frame_id;  /* +0x08: latest publish SubjectDb.frame_id  */
    uint8_t              count;     /* +0x0C: 0..4 valid entries                 */
    uint8_t              _pad[3];   /* +0x0D..+0x0F                              */
    z8_fp_l5_eye_entry_t entries[Z8_FP_L5_EYE_MAX_SLOTS]; /* +0x10..+0x8F (128 B) */
} z8_fp_l5_eye_mbox_t;

_Static_assert(sizeof(z8_fp_l5_eye_mbox_t) == 144u, "z8_fp_l5_eye_mbox_t must be 144 B");
_Static_assert((Z8_FP_L5_EYE_MBOX_VA + sizeof(z8_fp_l5_eye_mbox_t)) <= Z8_FP_L5_EYE_HYST_VA,
               "L5E1 must fit strictly before L5HY");

typedef struct z8_fp_l5_eye_hyst {
    uint32_t magic;      /* +0x00: Z8_FP_L5_HYST_MAGIC ('L5HY') */
    uint8_t  hold[26];   /* +0x04..+0x1D: remaining suppression hold frames per gid 0..25 */
    uint8_t  _pad[2];    /* +0x1E..+0x1F */
} z8_fp_l5_eye_hyst_t;

_Static_assert(sizeof(z8_fp_l5_eye_hyst_t) == 32u, "z8_fp_l5_eye_hyst_t must be 32 B");
_Static_assert((Z8_FP_L5_EYE_HYST_VA + sizeof(z8_fp_l5_eye_hyst_t)) <= UINT64_C(0x0A11724400),
               "L5HY must fit strictly before HIL1 @ 0x0A11724400");

#define Z8_FP_A0B_HANDOFF_DEFINED      1
typedef struct z8_fp_a0b_handoff {
    uint32_t magic;            /* +0x00: Z8_FP_A0B_HANDOFF_MAGIC ('FA0B')           */
    uint32_t armed;            /* +0x04: 1=armed by A0 wrap, cleared 1-shot by A0b  */
    int32_t  inject_gid;       /* +0x08: target HeadInd group_id to inject as cmd=6 */
    uint32_t saved_cmd;        /* +0x0C: fresh SS+0x8824 copied by 0x40DAF2C4       */
    int32_t  saved_slot;       /* +0x10: fresh SS+0x8828 copied by 0x40DAF2C4       */
    int32_t  saved_arg;        /* +0x14: fresh SS+0x882C copied by 0x40DAF2C4       */
    uint16_t applied;          /* +0x18: 1=A0b wrote cmd=6 & direct_target_gid      */
    uint16_t yielded_manual;   /* +0x1A: 1=A0b saw fresh manual L/R cmd and yielded */
    uint16_t post_sync_hits;   /* +0x1C: telemetry counter of real cmd=6 injections */
    uint16_t post_sync_yields; /* +0x1E: telemetry counter of real-time yields      */
} z8_fp_a0b_handoff_t;

_Static_assert(sizeof(z8_fp_a0b_handoff_t) == 32u, "z8_fp_a0b_handoff_t must be 32 B");

#define Z8_FP_A0_STATE_DEFINED         1
typedef struct z8_fp_a0_state {
    uint32_t magic;
    uint32_t handled_valid;
    uint32_t handled_frame_id;
    uint32_t was_promoted;
    int32_t  orig_primary_gid;
    int32_t  chosen_gid;
    int32_t  chosen_cx;
    int32_t  matched_person;
    uint32_t matched_rank;
    uint32_t lease_until_ms;
    uint8_t  prev_man_active;
    uint8_t  prev_enroll_active;
    uint8_t  shadow_coast_age; /* +0x2A: 0xFF=inactive, 0=live, 1..32=coasting frames */
    uint8_t  shadow_meta;      /* +0x2B: [7:4]=rank_nib(0..15), [3:0]=person_nib(0..15)*/
    uint32_t a0_injections;
    uint32_t lease_clears;
    int16_t  shadow_cx_q2;     /* +0x34: VIP Face/Head center X in Q2 px (1/4 px)      */
    int16_t  shadow_cy_q2;     /* +0x36: VIP Face/Head center Y in Q2 px (1/4 px)      */
    int8_t   shadow_vx_q2;     /* +0x38: Smoothed VIP velocity X in Q2 px/frame        */
    int8_t   shadow_vy_q2;     /* +0x39: Smoothed VIP velocity Y in Q2 px/frame        */
    uint8_t  shadow_w_h2;      /* +0x3A: VIP reference half-width ((w + 1) >> 1)       */
    uint8_t  shadow_h_h2;      /* +0x3B: VIP reference half-height ((h + 1) >> 1)      */
    uint32_t shadow_bystander_mask; /* +0x3C: [25:0]=bystander gids, [30:26]=prev_gid, [31]=is_head */
} z8_fp_a0_state_t;

_Static_assert(sizeof(z8_fp_a0_state_t) == 64u, "z8_fp_a0_state_t must be 64 B");
_Static_assert(offsetof(z8_fp_a0_state_t, a0_injections) == 0x2Cu, "a0_injections +0x2C");
_Static_assert(offsetof(z8_fp_a0_state_t, shadow_cx_q2) == 0x34u, "shadow_cx_q2 +0x34");

/* Single-writer Lock-free Direct-Vision VIP mailbox (exact 64 B @ 0x0A1171CF40):
 * Written ONLY by CPU1 Re-ID worker from Layer 0 NV12 (LAND5 + FACENP_V2 + A1a); invalidated
 * cross-core by incrementing Z8NfControlState.reserved[Z8_NF_RES_AF_RESET_EPOCH]. */
typedef struct z8_fp_dv_mbox {
    uint32_t magic;            /* +0x00: Z8_FP_DV_MBOX_MAGIC ('FPDV')               */
    uint32_t seq;              /* +0x04: seqlock (odd=writing, even=committed)      */
    uint64_t ts_us;            /* +0x08: worker timestamp (us) of last neural match */
    uint32_t frame_id;         /* +0x10: SubjectDb.frame_id at verification         */
    int32_t  person_idx;       /* +0x14: matched gallery person (0..15) or -1       */
    int32_t  sim_q15;          /* +0x18: matched cosine similarity Q15              */
    int16_t  cx;               /* +0x1C: live CV face center X                      */
    int16_t  cy;               /* +0x1E: live CV face center Y                      */
    int16_t  w;                /* +0x20: live CV face width                         */
    int16_t  h;                /* +0x22: live CV face height                        */
    int16_t  eye_cx;           /* +0x24: live CV nearest-eye center X               */
    int16_t  eye_cy;           /* +0x26: live CV nearest-eye center Y               */
    int16_t  eye_w;            /* +0x28: live CV eye width                          */
    int16_t  eye_h;            /* +0x2A: live CV eye height                         */
    int16_t  vx_q2;            /* +0x2C: CV velocity X in Q2 px per worker tick     */
    int16_t  vy_q2;            /* +0x2E: CV velocity Y in Q2 px per worker tick     */
    uint8_t  prio_rank;        /* +0x30: gallery priority_rank (0 = VIP #1)         */
    uint8_t  active;           /* +0x31: 1 = live Direct-Vision VIP lock            */
    uint8_t  has_eye;          /* +0x32: 1 = eye_cx/cy/w/h valid                    */
    uint8_t  miss_streak;      /* +0x33: consecutive non-occluded Re-ID misses      */
    uint32_t dv_hits;          /* +0x34: telemetry: total Direct-Vision locks/holds */
    uint32_t scout_hits;       /* +0x38: telemetry: unreported-VIP scout discoveries*/
    uint32_t birth_epoch;      /* +0x3C: Z8NfControlState.reserved[1] at publish    */
} z8_fp_dv_mbox_t;

_Static_assert(sizeof(z8_fp_dv_mbox_t) == 64u, "z8_fp_dv_mbox_t must be 64 B");

/* Per-Face Re-ID Score Telemetry Block (exact 256 B @ 0x0A1171CF80..0x0A1171D07F, 'FPST') */
#define Z8_FP_FACE_TELEM_VA            0x0A1171CF80ULL
#define Z8_FP_FACE_TELEM_MAGIC         0x54535046u     /* 'FPST' */
#define Z8_FP_FACE_TELEM_VERSION       1u
#define Z8_FP_FACE_TELEM_MAX_SLOTS     6u

#define Z8_FP_FTF_PROBED_NOW           (1u << 0)
#define Z8_FP_FTF_CACHED               (1u << 1)
#define Z8_FP_FTF_TORN                 (1u << 2)
#define Z8_FP_FTF_FN_VALID             (1u << 3)
#define Z8_FP_FTF_FN_MATCH             (1u << 4)
#define Z8_FP_FTF_A1A_CHECKED          (1u << 5)
#define Z8_FP_FTF_A1A_PASS             (1u << 6)
#define Z8_FP_FTF_A1A_VETO             (1u << 7)
#define Z8_FP_FTF_CONFLICT_REJ         (1u << 8)
#define Z8_FP_FTF_WINNER               (1u << 9)
#define Z8_FP_FTF_A1A_PRIMARY          (1u << 10)

#define Z8_FP_PUB_FLAG_CONFLICT        (1u << 0)
#define Z8_FP_PUB_FLAG_HARD_REVOKE     (1u << 1)
#define Z8_FP_PUB_FLAG_COLD_WAIT       (1u << 2)
#define Z8_FP_PUB_FLAG_FN_PCS_BAD      (1u << 3)
#define Z8_FP_PUB_FLAG_A1A_PRIMARY     (1u << 4)

typedef struct z8_fp_face_telem_entry {
    int16_t  gid;
    uint16_t gen16;
    uint16_t flags;
    int8_t   fn_person;
    int8_t   a1a_person;
    int16_t  fn_sim_q15;
    int16_t  fn_sec_q15;
    int16_t  a1a_sim_q15;
    int16_t  a1a_sec_q15;
    int16_t  fused_sim_q15;
    int16_t  cv_cx;
    int16_t  cv_cy;
    int16_t  cv_w;
    int16_t  cv_h;
    uint16_t age_ms;
    uint32_t probe_fid;
} z8_fp_face_telem_entry_t;

typedef struct z8_fp_face_telem {
    uint32_t magic;
    uint32_t seq;
    uint32_t version;
    uint32_t frame_id;
    uint32_t worker_runs;
    uint16_t cand_count;
    uint16_t probed_now_count;
    int16_t  winner_gid;
    int16_t  conflict_delta_q15;
    uint32_t conflict_rejects;
    uint32_t a1a_checks;
    uint32_t a1a_vetoes;
    uint32_t hard_revokes;
    uint32_t sweep_holds;
    uint32_t rr_cursor;
    uint32_t publish_flags;        /* bit0=conflict, bit1=hard_revoke, bit2=cold_wait, bit3=fn_pcs_bad, bit4=a1a_primary_active */
    uint32_t person_fn_valid_mask; /* RAM-only bitmask of persons[0..7] with trusted FACENP templates */
    uint32_t facenp_fp_loaded;     /* loaded FACENP header CRC32 fingerprint */
    z8_fp_face_telem_entry_t slots[Z8_FP_FACE_TELEM_MAX_SLOTS];
} z8_fp_face_telem_t;

_Static_assert(sizeof(z8_fp_face_telem_entry_t) == 32u, "entry must be 32 B");
_Static_assert(sizeof(z8_fp_face_telem_t) == 256u, "z8_fp_face_telem_t must be 256 B");
_Static_assert(offsetof(z8_fp_face_telem_t, slots) == 0x40u, "z8_fp_face_telem_t.slots +0x40");

#ifndef Z8_FP_FACE_TELEM_PTR
#ifndef Z8_FACEPRIO_HOST_TEST
#define Z8_FP_FACE_TELEM_PTR           ((volatile z8_fp_face_telem_t *)(uintptr_t)Z8_FP_FACE_TELEM_VA)
#endif
#endif

/* Recommended ROM home inside .ext_menu free tail (0x401B0000..0x401E2000; 65+ KiB free) */
#define Z8_FACEPRIO_ROM_CAVE_DEFAULT   0x401D4000ULL   /* Direct BL from 0x40FEAEC0 (-14.1MB)*/

/* LiveView Layer 0 stock DRAM / Pool 0 constants (verified in v71r7-nofenestra) */
#define Z8_L0_PANEL_BANK_VA            0x0A02810470ULL /* u32: 0=LCD, 1/2=EVF               */
#define Z8_L0_DISP_STATE_VA            0x0A02E718F8ULL /* u32: 3=Active LiveView            */
#define Z8_L0_LAYER0_ENABLED_VA        0x0A02E70EE0ULL /* u32: !=0 when Layer 0 active      */
#define Z8_L0_DESC_Y_VA                0x0A02E71A20ULL /* u64: active scanout Layer 0 Y raw */
#define Z8_L0_DESC_UV_VA               0x0A02E71A28ULL /* u64: active scanout Layer 0 UV raw*/
#define Z8_L0_POOL0_VA                 0x0A03B6B538ULL /* Pool 0 descriptor                 */
#define Z8_L0_POOL_MUTEX_VA            0x0A03B6B53CULL /* u32: uITRON mutex ID for Pool 0   */
#define Z8_L0_SOURCE_UV_OFFSET         0x0012C000ULL   /* uv_raw == y_raw + 0x12C000        */
#define Z8_L0_FN_TLOC_MTX              0x40D2C698ULL   /* int32_t tloc_mtx(u32 id, u32 ms)  */
#define Z8_L0_FN_UNL_MTX               0x40D2C660ULL   /* int32_t unl_mtx(u32 id)           */

/* Verified Nikon Z8 C3.11 / C4.20 Subject Detection live RAM addresses */
#define Z8_DRAM_PHOTO_VIDEO_SW_VA      0x0A03D7C94CULL /* u32: 0=Photo, 1=Video             */
#define Z8_DRAM_PHOTO_SUBJ_DETECT_VA   0x0A03D48520ULL /* u32: 0=Off,1=Auto,2=People,3..6   */
/* Both movie recording latches must be clear before borrowing an idle DSP. */
#define Z8_FP_MOVIE_LIVE_VA  UINT64_C(0xA03BD062C)
#define Z8_FP_REC_A_VA       UINT64_C(0xA031B6038)
#define Z8_FP_REC_B_VA       UINT64_C(0xA031C1818)
static inline int z8_fp_recording(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_FP_REC_A_VA ||
           *(const volatile uint32_t *)(uintptr_t)Z8_FP_REC_B_VA;
}
#define Z8_DRAM_VIDEO_SUBJ_DETECT_VA   0x0A03D5C25CULL /* u32: 0=Off,1=Auto,2=People,3..6   */

/* Silicon-verified Nikon Z8 C3.11 / C4.37 Photo AF-Area Mode SettingDB (PTP 0xD05D)
 * Verified via 0x943A AF-S/AF-C diff + 0x9203 LiveView box geometry + live DRAM readback:
 *   0x8017 -> 0 (Pinpoint), 0x8010 -> 1 (Single), 0x0002/0x8013/0x8014 -> 2 (Dynamic S/M/L),
 *   0x8018 -> 3 (Wide-S), 0x8019 -> 4 (Wide-L), 0x8012 -> 5 (3D-tracking),
 *   0x8011 -> 6 (Auto-Area AF), 0x801E -> 12 (Wide-C1), 0x801F -> 13 (Wide-C2). */
#define Z8_DRAM_PHOTO_AF_AREA_MODE_VA  0x0A03D484A0ULL /* u32: Photo AF-Area enum           */
#define Z8_DRAM_PHOTO_DYN_AF_SIZE_VA   0x0A03D48524ULL /* u32: 0=Dyn-S, 1=Dyn-M, 2=Dyn-L    */

#define Z8_SETDB_AF_AREA_PINPOINT      0u   /* PTP 0x8017 (AF-S only, LV 2.0% x 3.2%)       */
#define Z8_SETDB_AF_AREA_SINGLE        1u   /* PTP 0x8010 (LV 3.5% x 5.9%)                  */
#define Z8_SETDB_AF_AREA_DYNAMIC       2u   /* PTP 0x0002/0x8013/0x8014 (AF-C only)         */
#define Z8_SETDB_AF_AREA_WIDE_S        3u   /* PTP 0x8018 (LV 9.8% x 16.4% -> Q12 400x674)  */
#define Z8_SETDB_AF_AREA_WIDE_L        4u   /* PTP 0x8019 (LV 28.6% x 27.0% -> Q12 1172x1106) */
#define Z8_SETDB_AF_AREA_3D            5u   /* PTP 0x8012 (LV 5.1% x 7.6% -> Q12 208x312)   */
#define Z8_SETDB_AF_AREA_AUTO          6u   /* PTP 0x8011 (Full-frame Auto-Area AF!)        */
#define Z8_SETDB_AF_AREA_WIDE_C1       12u  /* PTP 0x801E (Custom Wide C1; def Q12 1686x674)*/
#define Z8_SETDB_AF_AREA_WIDE_C2       13u  /* PTP 0x801F (Custom Wide C2; def Q12 658x1540)*/
#define Z8_SETDB_AF_AREA_UNSET         0xFFFFFFFFu /* Video mode or legacy host test        */

/* C1/C2 dimensions are user-defined. SS+0x1bc0 may be empty or retained
 * from 3D. Only native selection can attest to membership in these areas. */
static inline __attribute__((always_inline)) int z8_setdb_af_area_is_custom(uint32_t m) {
    return m == Z8_SETDB_AF_AREA_WIDE_C1 || m == Z8_SETDB_AF_AREA_WIDE_C2;
}

static inline __attribute__((always_inline)) int z8_setdb_af_area_is_valid(uint32_t m) {
    return m <= 6u || z8_setdb_af_area_is_custom(m);
}

static inline __attribute__((always_inline)) int z8_setdb_af_area_is_bounded(uint32_t m) {
    return m <= 5u || z8_setdb_af_area_is_custom(m);
}

static inline __attribute__((always_inline)) int z8_setdb_af_area_is_point_only(uint32_t m) {
    return (m <= Z8_SETDB_AF_AREA_DYNAMIC) ? 1 : 0;
}

static inline __attribute__((always_inline)) int32_t z8_af_iabs32(int32_t v) { return (v < 0) ? -v : v; }

static inline __attribute__((always_inline)) void z8_setdb_af_area_box_q12(
    uint32_t                setdb_mode,
    const volatile int16_t *qr,
    const volatile int16_t *gxy,
    int32_t                *out_cx,
    int32_t                *out_cy,
    int32_t                *out_w,
    int32_t                *out_h
) {
    int32_t cx = 2048, cy = 2048, w = 320, h = 320;
    if ((setdb_mode == Z8_SETDB_AF_AREA_DYNAMIC || setdb_mode == Z8_SETDB_AF_AREA_3D) &&
        qr && qr[2] > 0 && qr[3] > 0 &&
        (uint32_t)(qr[0] - 1) < 4095u && (uint32_t)(qr[1] - 1) < 4095u) {
        *out_cx = (int32_t)qr[0];
        *out_cy = (int32_t)qr[1];
        *out_w  = (int32_t)qr[2];
        *out_h  = (int32_t)qr[3];
        return;
    }
    if (gxy && (uint32_t)gxy[0] < 37u && (uint32_t)gxy[1] < 25u) {
        cx = (((int32_t)gxy[0] * 2 + 1) * 2048) / 37;
        cy = (((int32_t)gxy[1] * 2 + 1) * 2048) / 25;
    }
    if (setdb_mode == Z8_SETDB_AF_AREA_PINPOINT)      { w =  160; h =  180; }
    else if (setdb_mode == Z8_SETDB_AF_AREA_SINGLE)   { w =  240; h =  260; }
    else if (setdb_mode == Z8_SETDB_AF_AREA_WIDE_S || setdb_mode == Z8_SETDB_AF_AREA_DYNAMIC) { w = 400; h = 674; }
    else if (setdb_mode == Z8_SETDB_AF_AREA_WIDE_L)   { w = 1172; h = 1106; }
    else if (setdb_mode == Z8_SETDB_AF_AREA_3D)       { w =  256; h =  320; }
    else if (z8_setdb_af_area_is_custom(setdb_mode)) { w = 0; h = 0; }
    *out_cx = cx; *out_cy = cy; *out_w = w; *out_h = h;
}

static inline __attribute__((always_inline)) int z8_af_box_overlaps_q12(
    int32_t cx_q12, int32_t cy_q12, int32_t w_q12, int32_t h_q12,
    int32_t af_cx,  int32_t af_cy,  int32_t af_w,  int32_t af_h
) {
    if (af_w <= 0 || af_h <= 0) return 0;
    int32_t rx = (af_w >> 1) + (w_q12 >> 1) + 96;
    int32_t ry = (af_h >> 1) + (h_q12 >> 1) + 96;
    return (z8_af_iabs32(cx_q12 - af_cx) <= rx &&
            z8_af_iabs32(cy_q12 - af_cy) <= ry) ? 1 : 0;
}

static inline __attribute__((always_inline)) int z8_af_cv_box_overlaps_q12(
    int32_t cv_cx, int32_t cv_cy, int32_t cv_w, int32_t cv_h,
    int32_t fw,    int32_t fh,
    int32_t af_cx, int32_t af_cy, int32_t af_w, int32_t af_h
) {
    if (fw <= 0) fw = 384;
    if (fh <= 0) fh = 256;
    int32_t cx_q12 = (cv_cx * 4096) / fw;
    int32_t cy_q12 = (cv_cy * 4096) / fh;
    int32_t w_q12  = (cv_w > 0) ? ((cv_w * 4096) / fw) : 0;
    int32_t h_q12  = (cv_h > 0) ? ((cv_h * 4096) / fh) : 0;
    return z8_af_box_overlaps_q12(cx_q12, cy_q12, w_q12, h_q12, af_cx, af_cy, af_w, af_h);
}

#define Z8_FACEPRIO_STATE_MAGIC        0x3150465Au     /* 'ZFP1'                            */
#define Z8_FACEPRIO_STATE_VERSION      1u

/* ============================================================================
 * 2. Operating Modes & Configuration Constants
 * ============================================================================ */

typedef enum z8_faceprio_mode {
    Z8_FP_MODE_OFF       = 0, /* Zero-overhead passthrough to stock 0x40FF8174         */
    Z8_FP_MODE_LEFTMOST  = 1, /* PoC A: Force leftmost active FaceInd to PRIMARY       */
    Z8_FP_MODE_RIGHTMOST = 2, /* PoC A: Force rightmost active FaceInd to PRIMARY      */
    Z8_FP_MODE_REID      = 3  /* Engine B: Promote matched registered person group_id  */
} z8_faceprio_mode_t;

typedef enum z8_faceprio_backend {
    Z8_FP_BACKEND_NONE       = 0,
    Z8_FP_BACKEND_ARM_SCALAR = 1,
    Z8_FP_BACKEND_ARM_NEON   = 2, /* Pure integer ARMv8.0-A Cortex-A53 NEON            */
    Z8_FP_BACKEND_XM6_NEUPRO = 3  /* Phase 2: XM6 Core 2 Slot 33 / NeuPro-S CNNHA      */
} z8_faceprio_backend_t;

/* Default Re-ID hysteresis and acceptance parameters (all fixed-point Q15 / distinct cycles) */
#define Z8_FP_DEFAULT_CONFIRM_FRAMES   2u     /* Consecutive distinct CPU1 cycles to switch */
#define Z8_FP_DEFAULT_HOLD_FRAMES      45u    /* r105: 375ms @120Hz / 750ms @60Hz (zero Yellow flicker) */
#define Z8_FP_DEFAULT_MAX_STALE_FRAMES 45u    /* r105: 375ms @120Hz (> 30-frame 250ms 120Hz cadence!)   */
#define Z8_FP_DEFAULT_SIM_THRESH_Q15   18022  /* 0.55 * 32768 cosine similarity floor  */
#define Z8_FP_R8_DEFAULT_SIM_THRESH_Q15 15073 /* 0.46 * 32768 for FACENP_V2/FACENP/A1a */
#define Z8_FP_DEFAULT_MARGIN_Q15       2621   /* 0.08 * 32768 top1 - top2 margin       */
#define Z8_FP_FAST_ACQ_SIM_Q15         19988  /* 0.61 * 32768 high-certainty cold lock */
#define Z8_FP_FAST_ACQ_MARGIN_Q15      6554   /* 0.20 * 32768 unambiguous cold margin  */
#define Z8_FP_FAST_ACQ_MAX_AGE         16u    /* Max worker lag (frames) for 1-cycle   */

/* ============================================================================
 * 3. Minimal Mirror of Z8NfControlState Prefix (112 B @ 0x0A1171B090)
 * ============================================================================ */

typedef struct z8_nf_ctrl_view {
    uint32_t magic;            /* +0x00: 'ZNF1' (0x31464E5A)                        */
    uint32_t boot_phase;       /* +0x04: 2 = ACTIVE                                 */
    uint32_t safe_bypass;      /* +0x08: 1 = dormant safe bypass                    */
    uint32_t bypass_reason;    /* +0x0C: 0=NONE, 1=NO_CARD, 2=SAFE_FLAG             */
    uint32_t enabled_mask;     /* +0x10: bit 6 = Z8_NF_MOD_FACEPRIO                 */
    uint32_t _rest[19];        /* +0x14..+0x5F                                      */
    uint32_t init_dir_err;     /* +0x60                                             */
    uint32_t reserved[3];      /* +0x64..+0x6F: [0]=faceprio mode, [1]=AF reset epoch*/
} z8_nf_ctrl_view_t;

_Static_assert(sizeof(z8_nf_ctrl_view_t) == 112u, "z8_nf_ctrl_view_t must be 112 B");
_Static_assert(offsetof(z8_nf_ctrl_view_t, enabled_mask) == 0x10u, "enabled_mask +0x10");
_Static_assert(offsetof(z8_nf_ctrl_view_t, reserved) == 0x64u, "reserved +0x64");

/* ============================================================================
 * 4. Runtime State & Telemetry Block (256 B @ 0x0A1171B900, readable via USB!)
 * ============================================================================ */

/*
 * Lock-free Layer 0 NV12 frame descriptor written in ~20 ns at 0x40E9A540
 * using seqlock discipline (seq odd = writing, seq even = committed).
 */
typedef struct z8_l0_tap_slot {
    uint32_t seq;              /* +0x00: even when stable, odd while writer updates */
    uint32_t route;            /* +0x04: 0=LCD (1024x682), 3=EVF (1280x852)         */
    uint64_t y_raw;            /* +0x08: uncached DMA Y plane VA                    */
    uint64_t uv_raw;           /* +0x10: uncached DMA UV plane VA (y_raw+0x12C000)  */
    uint16_t width;            /* +0x18: active width (1024 or 1280)                */
    uint16_t height;           /* +0x1A: active height (682 or 852)                 */
    uint16_t y_stride;         /* +0x1C: bytes per Y row                            */
    uint16_t uv_stride;        /* +0x1E: bytes per UV row                           */
} z8_l0_tap_slot_t;

_Static_assert(sizeof(z8_l0_tap_slot_t) == 32u, "z8_l0_tap_slot_t must be 32 B");

/*
 * Lock-free Re-ID result published by CPU1 worker (or XM6 Core 2) and consumed
 * in O(1) by Hook Site A1 (0x40FEAEC0).
 */
typedef struct z8_reid_publish {
    uint32_t seq;              /* +0x00: seqlock (even = valid snapshot)            */
    uint32_t matched_frame_id; /* +0x04: SubjectDb.frame_id when match was computed */
    int32_t  matched_gid;      /* +0x08: winning SubjectGroup.group_id, or -1       */
    int32_t  matched_person;   /* +0x0C: registered person index (0..15), or -1     */
    int32_t  matched_sim_q15;  /* +0x10: cosine similarity in Q15 [-32768..32767]   */
    int32_t  second_sim_q15;   /* +0x14: runner-up similarity in Q15                */
    uint32_t worker_runs;      /* +0x18: cumulative Re-ID worker cycles             */
    uint32_t worker_last_us;   /* +0x1C: last worker cycle duration in microseconds */
} z8_reid_publish_t;

_Static_assert(sizeof(z8_reid_publish_t) == 32u, "z8_reid_publish_t must be 32 B");

/*
 * Master Face Priority Runtime State (exact size 256 B @ 0x0A1171B900).
 * Zero-initialized on cold boot; first hook call lazily stamps magic/defaults if needed.
 */
typedef struct z8_faceprio_state {
    /* 0x00..0x1F: Identity, Mode & Policy Config */
    uint32_t magic;                /* +0x00: Z8_FACEPRIO_STATE_MAGIC ('ZFP1')       */
    uint32_t version;              /* +0x04: Z8_FACEPRIO_STATE_VERSION (1)          */
    uint32_t mode;                 /* +0x08: z8_faceprio_mode_t (0..3)              */
    uint32_t flags;                /* +0x0C: bit0=ignore_nf_ctrl (standalone PoC)   */
                                   /*        bit1=sync_ss_cache (default 1)         */
                                   /*        bit2=respect_manual (default 1)        */
    uint32_t confirm_frames;       /* +0x10: hysteresis confirm count (default 3)   */
    uint32_t hold_frames;          /* +0x14: hysteresis hold count (default 10)     */
    uint32_t max_stale_frames;     /* +0x18: max frame lag for Re-ID (default 15)   */
    uint32_t active_backend;       /* +0x1C: z8_faceprio_backend_t                  */

    /* 0x20..0x3F: Hysteresis State (Hook A1 Private) */
    int32_t  hyst_pending_gid;     /* +0x20: candidate gid accumulating confirm     */
    uint32_t hyst_confirm_streak;  /* +0x24: consecutive confirm count              */
    int32_t  hyst_active_gid;      /* +0x28: currently promoted gid, or -1          */
    uint32_t hyst_hold_remaining;  /* +0x2C: remaining hold frames on brief miss    */
    int32_t  sim_thresh_q15;       /* +0x30: Re-ID acceptance threshold (Q15)       */
    int32_t  margin_q15;           /* +0x34: top1 - top2 margin (Q15)               */
    uint32_t crops_extracted;      /* +0x38: total NV12 face crops extracted        */
    uint32_t gallery_persons;      /* +0x3C: active registered persons in gallery   */

    /* 0x40..0x7F: Hook A1 Live Telemetry (inspectable via z8_nf_probe.py peek!) */
    uint32_t hook_calls;           /* +0x40: total invocations of 0x40FEAEC0 hook   */
    uint32_t bypass_disabled;      /* +0x44: bypassed due to mode==OFF or safe_byp  */
    uint32_t bypass_single;        /* +0x48: bypassed due to selection count <= 1   */
    uint32_t bypass_manual;        /* +0x4C: bypassed due to user manual L/R lock   */
    uint32_t bypass_no_target;     /* +0x50: no valid candidate / Re-ID miss        */
    uint32_t promotions;           /* +0x54: times rank=2 was reassigned by hook    */
    uint32_t already_primary;      /* +0x58: target was already rank=2              */
    uint32_t invariant_demotes;    /* +0x5C: old primary demoted to CANDIDATE (sec=2)*/
    uint32_t last_frame_id;        /* +0x60: last CV frame_id seen at 0x40FEAEC0    */
    uint32_t last_cand_count;      /* +0x64: last SelectionList.count               */
    int32_t  last_orig_primary_gid;/* +0x68: stock primary group_id before hook     */
    int32_t  last_chosen_gid;      /* +0x6C: chosen target group_id (or -1)         */
    int32_t  last_chosen_cx;       /* +0x70: chosen face center X (CV coords)       */
    int32_t  last_manual_flags;    /* +0x74: packed (cmd<<16)|(ovr<<8)|sw_active    */
    uint32_t tap_frames;           /* +0x78: total Layer 0 enqueue taps recorded    */
    uint32_t tap_drops;            /* +0x7C: pool-mutex busy / invalid ptr skips    */

    /* 0x80..0x9F: Lock-Free Layer 0 NV12 Tap */
    z8_l0_tap_slot_t l0_tap;       /* +0x80..+0x9F (32 B)                           */

    /* 0xA0..0xBF: Lock-Free Re-ID Published Output */
    z8_reid_publish_t reid_out;    /* +0xA0..+0xBF (32 B)                           */

    /* 0xC0..0xFF: Reserved for Phase 2 (XM6 Core 2 Slot 33 stats / future flags) */
    uint32_t reserved[16];         /* +0xC0..+0xFF (64 B)                           */
} z8_faceprio_state_t;

_Static_assert(sizeof(z8_faceprio_state_t) == 256u, "z8_faceprio_state_t must be 256 B");
_Static_assert(offsetof(z8_faceprio_state_t, hook_calls) == 0x40u, "hook_calls +0x40");
_Static_assert(offsetof(z8_faceprio_state_t, l0_tap) == 0x80u, "l0_tap +0x80");
_Static_assert(offsetof(z8_faceprio_state_t, reid_out) == 0xA0u, "reid_out +0xA0");
_Static_assert(offsetof(z8_faceprio_state_t, reserved) == 0xC0u, "reserved +0xC0");
_Static_assert(sizeof(((z8_faceprio_state_t *)0)->reserved) == 64u, "reserved 16 x u32");

/* Shared Z8FacePrioState.reserved[] indices (+0xC0..+0xFF @ 0x0A1171B9C0..0x0A1171B9FF) */
#define Z8_FP_RES_CTX_PTR_LO           0u     /* +0xC0 (0x0A1171B9C0): worker_ctx VA low 32b            */
#define Z8_FP_RES_CTX_PTR_HI           1u     /* +0xC4 (0x0A1171B9C4): worker_ctx VA high 32b           */
#define Z8_FP_RES_ASSET_FLAGS          2u     /* +0xC8 (0x0A1171B9C8): bit0=mdl, bit1=gal, bit2=tsk     */
#define Z8_FP_RES_TASK_ID              3u     /* +0xCC (0x0A1171B9CC): [15:0]=CPU1 tid, [31:16]=err     */
#define Z8_FP_RES_LOCK_HOLD_MAX_US     4u     /* +0xD0 (0x0A1171B9D0): peak POOL_MUTEX hold duration us */
#define Z8_FP_RES_LOCK_SKIPS           5u     /* +0xD4 (0x0A1171B9D4): POOL_MUTEX try-lock busy skips   */
#define Z8_FP_RES_ROI_COPIES           6u     /* +0xD8 (0x0A1171B9D8): cumulative NV12 ROI copies       */
#define Z8_FP_RES_LOCK_HOLD_AVG_US     7u     /* +0xDC (0x0A1171B9DC): exact avg POOL_MUTEX hold us     */
#define Z8_FP_RES_LOCK_BUDGET_ABORTS   8u     /* +0xE0 (0x0A1171B9E0): >=300 us lock-budget aborts      */
#define Z8_FP_RES_PHASE_SKIPS          9u     /* +0xE4 (0x0A1171B9E4): outside post-C0 window skips     */
#define Z8_FP_RES_TICK_COUNT           10u    /* +0xE8 (0x0A1171B9E8): CPU1 worker heartbeat ticks      */
#define Z8_FP_RES_SUBJ_SUSPEND_SKIPS   11u    /* +0xEC (0x0A1171B9EC): Subject Detect != Auto/People    */
#define Z8_FP_RES_EFF_THRESH_Q15       12u    /* +0xF0 (0x0A1171B9F0): eff_thresh for FACENP/A1a, 0=r3  */
#define Z8_FP_RES_MATCHED_PRIO_RANK    13u    /* +0xF4 (0x0A1171B9F4): [7:0]=rank, [23:8]=gen16, [24]=gen_ok, [28:25]=flags */
#define Z8_FP_RES_ACTIVE_PRIO_RANK     14u    /* +0xF8 (0x0A1171B9F8): priority_rank of hyst_active_gid */
#define Z8_FP_RES_ENROLL_ACTIVE_FLAG   15u    /* +0xFC (0x0A1171B9FC): 1 while enrollment needs L0 tap  */

/* High flag bits in Z8FacePrioState.reserved[Z8_FP_RES_MATCHED_PRIO_RANK] (bits [31:25] free) */
#define Z8_FP_MR_FLAG_CONFLICT_REJECT  (1u << 25) /* 0x02000000u: multi-face same-identity conflict */
#define Z8_FP_MR_FLAG_HARD_REVOKE      (1u << 26) /* 0x04000000u: active target revoked; drop lock immediately */
#define Z8_FP_COMPAT_FLAG_FN_PCS_BAD   (1u << 27) /* 0x08000000u: FACENP PCS/compat self-audit bad */
#define Z8_FP_COMPAT_FLAG_A1A_PRIMARY  (1u << 28) /* 0x10000000u: preserved legacy gallery routed to A1A-primary */
#define Z8_FP_MR_FLAG_P0_CONFIRMED     (1u << 29) /* 0x20000000u: P0 ReID FSM authorized lock (0-lag RC3 handoff) */

/* Flag bits for z8_faceprio_state_t.flags */
#define Z8_FP_FLAG_STANDALONE_NO_NF    (1u << 0) /* Skip Z8NfControlState check (for pure PoC) */
#define Z8_FP_FLAG_SYNC_SS_CACHE       (1u << 1) /* Mirror primary into 0x0A04842B00 caches    */
#define Z8_FP_FLAG_RESPECT_MANUAL      (1u << 2) /* Yield immediately on manual L/R override   */
#define Z8_FP_FLAG_BIRDNP_TAP          (1u << 4) /* r10: Layer 0 tap + CPU1 worker for BIRDNP  */
#define Z8_FP_FLAG_FACENP_V2_TAP       (1u << 5) /* r10: Layer 0 tap + CPU1 worker for FN96    */
#define Z8_FP_FLAG_M1_AUTO_HD_TAP      (1u << 6) /* Auto HD M1U480 v5 independent Layer 0 tap  */
#define Z8_FP_FLAG_DEFAULT_MASK        (Z8_FP_FLAG_SYNC_SS_CACHE | Z8_FP_FLAG_RESPECT_MANUAL)

/* ============================================================================
 * 5. Registered People Face Gallery (FACEGAL.BIN, 4,480 B @ 0x0A1171BC00)
 * ============================================================================ */

#define Z8_FACE_GALLERY_MAGIC          0x4746385Au /* 'Z8FG'                        */
#define Z8_FACE_GALLERY_VERSION        1u
#define Z8_FACE_EMBED_DIM              64u         /* 64-D L2-normalized Q7 INT8    */
#define Z8_FACE_MAX_PERSONS            16u         /* Max registered people         */
#define Z8_FACE_MAX_TEMPLATES          4u          /* Multi-angle templates/person  */

/* Per-person entry: 16 B header + 4 * 64 B templates = 272 B */
typedef struct z8_face_person {
    uint8_t  enabled;                              /* +0x00: 1 = active             */
    uint8_t  priority_rank;                        /* +0x01: 0 = highest (1..15)    */
    uint8_t  template_count;                       /* +0x02: 1..4 valid templates   */
    uint8_t  _pad03;                               /* +0x03                         */
    int32_t  custom_thresh_q15;                    /* +0x04: 0 -> use global thresh */
    char     label[8];                             /* +0x08..+0x0F: ASCII tag       */
    int8_t   templates[Z8_FACE_MAX_TEMPLATES][Z8_FACE_EMBED_DIM]; /* +0x10..+0x10F  */
} z8_face_person_t;

_Static_assert(sizeof(z8_face_person_t) == 272u, "z8_face_person_t must be 272 B");

/* Whole gallery: 128 B header + 16 * 272 B = 4,480 B */
typedef struct z8_face_gallery {
    uint32_t         magic;                        /* +0x00: 'Z8FG'                 */
    uint32_t         version;                      /* +0x04: 1                      */
    uint32_t         model_fingerprint;            /* +0x08: matches Z8FM model CRC */
    uint32_t         person_count;                 /* +0x0C: 0..16                  */
    uint32_t         crc32;                        /* +0x10: CRC32 over payload     */
    uint32_t         _reserved[27];                /* +0x14..+0x7F                  */
    z8_face_person_t persons[Z8_FACE_MAX_PERSONS]; /* +0x80..+0x117F                */
} z8_face_gallery_t;

_Static_assert(sizeof(z8_face_gallery_t) == 4480u, "z8_face_gallery_t must be 4,480 B");

#ifdef Z8_FACEPRIO_HOST_TEST
void z8_faceprio_hook_set_host_mailboxes(z8_fp_a0_state_t *a0, z8_fp_dv_mbox_t *dv);
void z8_faceprio_hook_set_host_l5_eye_mbox(z8_fp_l5_eye_mbox_t *l5);
void z8_faceprio_hook_set_host_rot_mode(uint8_t rot_mode);
void z8_faceprio_worker_set_host_dv_mbox(z8_fp_dv_mbox_t *dv);
void z8_faceprio_worker_set_host_face_telem(z8_fp_face_telem_t *ft);
void z8_faceprio_worker_set_host_l5_eye_mbox(z8_fp_l5_eye_mbox_t *l5);
#endif

struct z8_c2_video_state;
struct z8_ai_hub_state;
struct z8_ai_res_guard_state;

typedef struct z8_c2_video_env {
    volatile struct z8_c2_video_state    *c2v;
    const volatile z8_nf_ctrl_view_t     *ctrl;
    const volatile z8_faceprio_state_t   *fp;
    const volatile struct z8_ai_hub_state *hub;
    const volatile struct z8_ai_res_guard_state *rg;
    uint32_t standby_quiesce;
    uint32_t vid_subj;
    uint32_t c2_state;
    uint8_t  fw2;
    uint8_t  fault;
    uint8_t  mb_idle;
    uint8_t  _pad;
} z8_c2_video_env_t;

int z8_c2_video_eval_hook1_with_env(const z8_c2_video_env_t *e);
uint32_t z8_c2_video_eval_hook2_with_env(
    const z8_c2_video_env_t *e,
    uint32_t                 cv_mode,
    volatile uint8_t        *cv_applied,
    uint8_t                  slot29_busy,
    uint32_t                 stock_ret
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACEPRIO_ABI_H */
