/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / V71.7 Pure-EL1) Face Priority Config Loader
 * & CPU1 prio-30 Async Face Re-ID Worker.
 *
 * Bare-metal build flags (exact v71r7-nofenestra Stage 1 scalar contract):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Hard Pure-EL1 invariants:
 *   - 0 writable .data / .bss in ROM (all state lives in boot-cleared DRAM
 *     0x0A1171B880..0x0A1172B000 + kernel heap Z8FacePrioWorkerCtx anchored in
 *     Z8FacePrioState.reserved[0..1]).
 *   - 0 FP instructions, 0 SIMD instructions, 0 Q-spills, 0 ARMv8.2+, 0 Split LL/SC.
 *   - POOL_MUTEX (0x0A03B6B53C) is acquired ONLY via 0 ms non-blocking try-lock
 *     within the post-C0 safe window, held under a hard 300 us budget for copying
 *     <= 2 (<= 1 at 120 Hz) <= 96x96 NV12 ROIs via cached-alias dc ivac + 64-bit
 *     wide loads, NEVER during neural inference!
 *   - Mode 0 / 1 / 2 allocate ZERO heap and spawn ZERO background tasks.
 */

#include "z8_subject_select_abi.h"
#include "z8_faceprio_abi.h"
#include "p0_reid_fsm.h"
#include "z8_p0_mbox_abi.h"
#include "z8_reid_types.h"
#include "z8_faceprio_worker.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_ai_async_loader.h"
#include "z8_diag_d1.h"
#include "z8_face_geom_v2.h"
#include "z8_land5_int8.h"
#include "z8_a1a_reid.h"
#include "z8_facenp_runtime.h"
#include "z8_birdnp_runtime.h"
#include "z8_af_b1_abi.h"
#include "z8_xm6_c2_probe.h"
#include "z8_ai_ui_abi.h"
#include "z8_nf_shared.h"
#include "z8_enroll_hud_card.h"
#include "z8_voice_prompt.h"
#ifndef Z8_VOICE_CLIP_ADD_SIDE
#define Z8_VOICE_CLIP_ADD_SIDE 8u
#endif
#include "z8_face_vault.h"
#include "p0_vault_auto_migrate.h"
#include "z8_pbface.h"
#include "z8_async_af_telem.h"
#ifndef Z8_FACEPRIO_HOST_TEST
#include "z8_bird_c2_hybrid.h"
#include "z8_m1_u384_arm64.h"
#include "z8_people_async_coord.h"
#include "z8_facenp_v3_stem_neon.h"
#endif

#ifndef Z8_GYRO_STATE_PAN
#define Z8_GYRO_STATE_PAN 1u
#endif
/* 4.63 ROM-verified 0x0A03BD4D08 CV scene-motion enum (replaces miscalibrated PAN==1!) */
#ifndef Z8_CV_MOTION_NO_PRIMARY
#define Z8_CV_MOTION_NO_PRIMARY    0u
#define Z8_CV_MOTION_SINGLE_SUBJ   1u
#define Z8_CV_MOTION_MULTI_MOVING  2u
#define Z8_CV_MOTION_MULTI_STATIC  3u
#endif
#ifndef Z8_ENROLL_BURST_MAX_ATTEMPTS
#define Z8_ENROLL_BURST_MAX_ATTEMPTS 8u
#endif

/* Exported by reid_engine/z8_reid_engine.c */
extern void z8_reid_match_gallery(
    const z8_face_gallery_t *gallery,
    const int8_t             embed[64],
    int32_t                  global_thresh_q15,
    int32_t                  margin_q15,
    int32_t                  use_neon,
    z8_reid_match_t         *out_match
);

extern int z8_reid_worker_step(
    volatile z8_faceprio_state_t *st,
    const z8_subject_db_t        *db,
    const z8_facenet_model_t     *model,
    const z8_face_gallery_t      *gallery,
    const z8_nv12_frame_t        *frame,
    int32_t                       cv_frame_w,
    int32_t                       cv_frame_h,
    int8_t                       *crop_buf_16k,
    int8_t                       *scratch_32k,
    int32_t                       use_neon,
    uint32_t                      elapsed_us
);

/* Exported by work/allinone/z8_face_geom_v2.c (r124 26-group prioritized face collector) */
extern uint32_t z8_face_geom_collect_prioritized(
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *cfg,
    z8_face_geom_result_t     *out_results,
    uint32_t                   max_results,
    int32_t                    manual_lock_gid,
    int32_t                    af_selected_gid,
    uint32_t                  *out_total_faces,
    volatile Z8AiHubState     *hub
);

/* r124 orthogonal USB toggle in zfp1.flags (+0x0C): bit 10 = 0 (DEFAULT ON), 1 = revert to r123 sweep/guard */
#ifndef Z8_FP_FLAG_DIAG_DISABLE_R124_SWEEP
#define Z8_FP_FLAG_DIAG_DISABLE_R124_SWEEP (1u << 10)
#endif

/* ============================================================================
 * 1. Worker Constants & Heap-Allocated Context Layout (Zero ROM Globals)
 * ============================================================================ */

#define Z8_FP_WORKER_CTX_MAGIC      0x3157465Au /* 'ZFW1'                        */
#define Z8_FP_WORKER_STACK_BYTES    32768u      /* 32 KiB 16B-aligned CPU1 stack */
#define Z8_FP_WORKER_PRIORITY       30u         /* Cooperative prio-30 (never 28)*/
#define Z8_FP_WORKER_CPU1_PROC      2u          /* 1-based: 1=CPU0, 2=CPU1, 3=CPU2*/
#define Z8_FP_WORKER_CPU1_AFFIN     2u          /* 1u << (2 - 1)                 */

#define Z8_FP_ROI_MAX_DIM           96u         /* Hard cap: <= 96x96 NV12 ROI   */
#define Z8_FP_ROI_Y_BYTES           (Z8_FP_ROI_MAX_DIM * Z8_FP_ROI_MAX_DIM)        /* 9,216 B */
#define Z8_FP_ROI_UV_BYTES          (Z8_FP_ROI_MAX_DIM * (Z8_FP_ROI_MAX_DIM / 2u)) /* 4,608 B */
#define Z8_FP_MAX_ROIS_PER_TICK     6u          /* Staging pool capacity (rois[5]=enroll best) */
#define Z8_FP_MAX_COPY_NORMAL       2u          /* r104: hard cap <= 2 faces copied/round      */
#define Z8_FP_MAX_COPY_120HZ        1u          /* r104: hard cap <= 1 primary face at 120 Hz  */
#define Z8_FP_FACEIND_UP_SHIFT_PCT  16          /* Calibrated Z8 FaceInd -> MTCNN eye-line shift */
#define Z8_FP_POOL_LOCK_WAIT_MS     0u          /* r104: strictly non-blocking try-lock (0 ms) */
#define Z8_FP_LOCK_BUDGET_US        300u        /* r104: hard 300 us POOL_MUTEX hold budget    */
#define Z8_FP_PHASE_WINDOW_US       10000u      /* r104: <= 10 ms safe window post C0 submit   */
#define Z8_FP_PHASE_WINDOW_120HZ_US 4500u       /* r104: <= 4.5 ms safe window at 120 Hz       */
#define Z8_FP_120HZ_THRESH_US       14000u      /* r104: < 14 ms C0 interval (> 71.4 Hz)       */
#define Z8_FP_120HZ_EXIT_US         16000u      /* r104: >= 16 ms hysteresis exit              */
#define Z8_FP_120HZ_CADENCE_US      250000u     /* r104: 4 Hz steady-state worker cadence at 120 Hz */
#define Z8_FP_120HZ_SWEEP_US        65000u      /* r105: 65 ms 1-face crowd sweep / pending confirm */
#define Z8_FP_BACKOFF_MISS_STREAK   4u          /* r104: >= 4 miss rounds -> 2.67 Hz backoff   */
#define Z8_FP_BACKOFF_CADENCE_US    375000u     /* r104: 375 ms (~2.67 Hz) no-VIP backoff      */
#define Z8_FP_TICK_PHASE_MS         5u          /* r104: short realign sleep after phase skip  */
#define Z8_FP_TICK_ACTIVE_MS        33u         /* ~30 Hz when active & matched                */
#define Z8_FP_TICK_IDLE_MS          50u         /* ~20 Hz idle poll                            */
#define Z8_FP_SAME_PERSON_STICK_Q15 2621        /* r130: +0.080 cos stickiness for same-person multi-face */
#define Z8_FP_SAME_PERSON_HOLD_US   UINT64_C(1200000) /* r130: 1.2s cross-tick stickiness window */
/* Z8_FP_RES_* slot indices and Z8_FP_R8_DEFAULT_SIM_THRESH_Q15 are defined in z8_faceprio_abi.h */

#define Z8_FP_ASSET_MDL_OK          (1u << 0)
#define Z8_FP_ASSET_GAL_OK          (1u << 1)
#define Z8_FP_ASSET_TSK_RUNNING     (1u << 2)
#define Z8_FP_ASSET_TSK_STARTING    (1u << 3)

/* Nikon Z8 C3.11 uITRON task creation ABI (exact match to photo_worker.c:36-49) */
typedef struct z8_fp_rtos_task_rec {
    uint32_t  attributes;
    uint32_t  reserved;
    uintptr_t context;
    uintptr_t entry;
    uint32_t  priority;
    uint32_t  reserved2;
    uint64_t  stack_bytes;
    uintptr_t stack;
    uint32_t  processor;
    uint32_t  affinity;
} z8_fp_rtos_task_rec_t;

_Static_assert(sizeof(z8_fp_rtos_task_rec_t) == 56u, "C3.11 task ABI must be 56 B");
_Static_assert(offsetof(z8_fp_rtos_task_rec_t, processor) == 48u, "processor offset");

/* Snapshot of one candidate face/bird <= 96x96 NV12 ROI copied under POOL_MUTEX */
typedef struct z8_fp_roi_slot {
    int32_t            group_id;
    uint16_t           roi_w;       /* Even, 4..96 */
    uint16_t           roi_h;       /* Even, 4..96 */
    int32_t            roi_rx0;     /* Origin X in Layer 0 NV12 frame */
    int32_t            roi_ry0;     /* Origin Y in Layer 0 NV12 frame */
    int32_t            roi_step;    /* Integer decimation step (>= 1) */
    uint8_t            tear_flag;   /* r108: 1 if l0_tap.seq advanced mid-copy (DMA tear risk!) */
    uint8_t            rot_mode;    /* 0=raw, 1=CW90 upright, 2=CCW90 upright */
    uint8_t            _pad_tear[2];
    z8_face_crop_req_t local_req;   /* Bbox & eyes remapped to [0..roi_w, 0..roi_h] */
    _Alignas(16) uint8_t y_buf[Z8_FP_ROI_Y_BYTES];
    _Alignas(16) uint8_t uv_buf[Z8_FP_ROI_UV_BYTES];
} z8_fp_roi_slot_t;

/* Heap-allocated worker context (64B-aligned; zero static globals in ROM!)
 * CRITICAL: Offsets 0..64+sizeof(model) MUST stay frozen for QEMU/USB compatibility! */
typedef struct {
    uint64_t start,last;
    int32_t x,y,w,h,gid,person;
    uint32_t frame,seq,count,miss_streak;
} en_stable_t;
typedef struct {
    int32_t  prev_cx2;
    int32_t  prev_cy2;
    uint32_t prev_fid;
    uint8_t  valid;
    uint8_t  _pad[3];
} en_stable_kin_t;
typedef struct fp_cand_cache_entry {
    uint64_t ts_us;
    int32_t  gid;
    uint32_t probe_fid;
    uint16_t gen16;
    uint16_t flags;
    int16_t  fn_sim, fn_sec, a1a_sim, a1a_sec;
    int16_t  fused_sim, pub_sec_sim;
    uint16_t eff_thresh;
    int16_t  cv_cx, cv_cy, cv_w, cv_h;
    int16_t  dv_eye_cx, dv_eye_cy, dv_eye_w, dv_eye_h;
    int8_t   fn_person, a1a_person, matched_person;
    uint8_t  prio_rank, a1a_checked, dv_has_eye, valid, _pad;
} fp_cand_cache_entry_t; /* 64 B (exact power-of-2 stride!) */
typedef struct fp_463_tail {
    const void *facenp_audited_ptr;
    uint32_t    facenp_audited_bytes;
    uint32_t    facenp_audited_hdr_crc;
    uint32_t    facenp_fp;
    uint8_t     facenp_pcs_bad;
    uint8_t     facenp_emb_dim;
    uint8_t     person_fn_valid_mask;
    uint8_t     a1a_primary_active;
    uint32_t    gal_audit_crc;
    uint32_t    gal_audit_fp;
    uint8_t     gal_audit_dim;
    uint8_t     gal_audit_pcs_bad;
    uint8_t     active_gid_rej_streak;
    uint8_t     rr_interleave_parity;
    int32_t     active_gid_rej_gid;
    uint32_t    telem_conflict_rejects;
    uint32_t    telem_a1a_checks;
    uint32_t    telem_a1a_vetoes;
    uint32_t    telem_hard_revokes;
    uint32_t    telem_sweep_holds;
    fp_cand_cache_entry_t cand_cache[Z8_FP_MAX_ROIS_PER_TICK];
    en_stable_kin_t aim_kin;
    uint32_t    cand_cache_clear_gen;
    uint32_t    a1a_fp;
    uint32_t    land5_fp;
    uint32_t    gal_audit_a1a_fp;
    uint32_t    gal_audit_land5_fp;
    uint32_t    bundle_mismatch_flags;
    uint8_t     person_a1a_valid_mask;
    uint8_t     person_land5_valid_mask;
    uint8_t     _bundle_pad[2];
} fp_463_tail_t;
typedef struct fp_p0_arb_bridge {
    int32_t  best_gid;
    int32_t  best_person;
    int32_t  best_sim_q15;
    int32_t  best_sec_q15;
    uint32_t best_eff_thresh;
    uint8_t  best_prio;
    uint8_t  p0_confirmed;
    uint8_t  p0_hard_revoke;
    uint8_t  p0_clear_dv;
} fp_p0_arb_bridge_t;

typedef struct z8_fp_worker_ctx {
    uint32_t magic;
    uint32_t last_seen_frame_id;
    void    *self_raw;
    void    *stack_raw;
    void    *stack_aligned;
    int32_t  task_id;
    uint32_t gal_v2_loaded;
    volatile uint32_t ws_busy;
    /* 4.60: CPU1-only inference counters in existing padding (+0x2c..0x37).
     * Never alias loader quiesce, slot epoch or the C2 lease in AIH1. */
    volatile uint32_t facenp_runs, a1a_runs, legacy_runs;

    /* 64B-aligned model buffer for direct ROM_CARD_READ DMA of FACEMDL.BIN (39,152 B) */
    _Alignas(64) z8_facenet_model_t model;

    /* 16B-aligned 64x64x4 RGB0 crop input buffer (16,384 B) */
    _Alignas(64) int8_t crop_buf_16k[Z8_REID_INPUT_W * Z8_REID_INPUT_H * 4u];

    /* Bounded <= 96x96 NV12 ROI staging slots (6 x ~13.8 KiB) */
    z8_fp_roi_slot_t rois[Z8_FP_MAX_ROIS_PER_TICK];

    /* r8-ultimate: Heap-backed A1a / Land5 / NeuPro-XL workspace (66,560 B — NEVER static SRAM!) */
    _Alignas(64) int8_t a1a_ws[Z8_A1A_PIPELINE_WS_BYTES];

    /* r8-ultimate: Heap-backed multi-pose Z8FaceGalleryV2 (17,024 B, 16 persons x 8 poses!) */
    _Alignas(64) Z8FaceGalleryV2 gallery_v2;

    /* r103-unified: Heap-backed 32 KiB r3 scratchpad (frees 32 KiB static DRAM!) */
    _Alignas(64) int8_t scratch_32k[32768];

    /* r103-unified: On-Camera Enrollment burst & duplicate-merge staging */
    uint32_t enroll_best_sharp;
    uint8_t  enroll_pend_mask; /* bit0=fn, bit1=a1a, bit2=r3 */
    uint8_t  enroll_best_af_focused; /* r106: 1 if current best burst frame had AF green-box lock */
    uint8_t  enroll_pad[2];
    int8_t   enroll_pend_fn[64];
    int8_t   enroll_pend_a1a[64];
    int8_t   enroll_pend_r3[64];

    /* r104 tearing-fix cadence, phase, adaptive backoff & lock-hold exact avg state */
    uint64_t c0_prev_seq;
    uint64_t c0_prev_us;
    uint64_t tap_prev_us;
    uint64_t last_reid_run_us;
    uint64_t last_bird_run_us;
    uint64_t last_phase_age_us;
    uint64_t lock_hold_sum_us;
    uint64_t lock_hold_count;
    uint32_t tap_prev_frames;
    uint32_t c0_frame_interval_us;
    uint32_t prev_gid_count;
    int32_t  prev_gids[Z8_FP_MAX_ROIS_PER_TICK];
    uint8_t  is_120hz_halfpress;
    uint8_t  slow_exit_streak;
    uint8_t  reid_miss_streak;
    uint8_t  rr_cand_cursor;
    uint8_t  has_reid_run;
    uint8_t  has_bird_run;
    uint8_t  last_budget_aborted; /* r109: rotate Slot 0 when 300 us budget starved Slot 1 */
    uint8_t  cadence_pad;
    int32_t  last_matched_gid; /* r105: keep just-matched VIP pinned until Hook A1 locks it */

    /* r104 enroll framing LAND5 pose/sharpness 10 Hz cache (zero ROM globals!) */
    uint64_t enroll_pose_ts_us;
    uint32_t enroll_pose_sharp;
    uint8_t  enroll_pose_valid;
    uint8_t  enroll_pose_has_lm;
    uint8_t  enroll_pose_has_vis;
    uint8_t  enroll_pose_vis_occl;
    int32_t  enroll_pose_lm_q8[10];

    /* r105 enrollment visual anti-occlusion & Step-0 identity consistency cache */
    uint8_t  enroll_pose_flip_err;
    uint8_t  enroll_pose_eye_std_min;
    uint8_t  enroll_pose_eye_std_near;
    uint8_t  enroll_pose_mouth_std_min;
    int16_t  enroll_pose_roi_bw;
    int16_t  enroll_pose_roi_bh;
    int32_t  enroll_pose_roi_rx0;
    int32_t  enroll_pose_roi_ry0;
    int32_t  enroll_pose_roi_step;
    int32_t  enroll_pose_gid;   /* r108: track same face across 120 Hz half-press pose cache */
    uint8_t  enroll_step0_mask; /* bit0=fn, bit1=a1a */
    uint8_t  enroll_r105_pad[3];
    int8_t   enroll_step0_fn[64];
    int8_t   enroll_step0_a1a[64];

    /* r105 safe online auto-learning tracker (anchor-verified shadow bank) */
    int32_t  learn_streak_gid;
    int32_t  learn_streak_person;
    uint8_t  learn_streak_cnt;
    uint8_t  learn_save_pending;
    uint8_t  learn_pad[2];
    uint64_t learn_last_save_us;
    uint64_t learn_last_120hz_us;
    uint64_t learn_last_update_us[Z8_ENROLL_MAX_UI_PERSONS];

    /* r105 captured sample quality metadata snapshot (recorded into Z8FaceVault on commit!) */
    uint16_t enroll_cap_face_px;
    int16_t  enroll_cap_yaw_deg;
    int16_t  enroll_cap_anc_sim_q15;
    uint8_t  enroll_cap_hw_eyes;
    uint8_t  enroll_cap_flip_err;
    uint8_t  enroll_cap_eye_std;
    uint8_t  enroll_cap_flags;
    uint8_t  enroll_cap_source;
    uint8_t  enroll_cap_pad;

    /* r116 Direct-Vision unreported-VIP scout, persistence & recycled-GID guard */
    uint64_t dv_last_scout_us;
    uint64_t dv_pending_ts_us;
    int16_t  dv_prop_lv_x0[2];
    int16_t  dv_prop_lv_y0[2];
    int16_t  dv_prop_lv_x1[2];
    int16_t  dv_prop_lv_y1[2];
    int16_t  dv_pending_cx;
    int16_t  dv_pending_cy;
    uint8_t  dv_prop_count;
    uint8_t  dv_prop_cursor;
    uint8_t  dv_active_reject_streak;
    uint8_t  dv_confirm_streak;
    uint8_t  dv_miss_streak;
    uint8_t  dv_scout_alt;
    uint8_t  dv_scout_yielded;
    uint8_t  dv_pad;
    int32_t  dv_active_reject_gid;
    int32_t  dv_pending_person;
    uint32_t last_reset_epoch;

    /* r124 Multi-person enroll target lock, burst failure telemetry & sweep-starvation state (0 ROM globals!) */
    uint64_t enroll_session_begin_us;
    int32_t  enroll_lock_gid;         /* Locked SubjectGroup.group_id (-1 = unlocked) */
    int32_t  enroll_lock_matched_ss;  /* Matched Nikon ss_selected_gid (exact or HeadInd overlap, -1 = none) */
    int16_t  enroll_lock_cx;          /* Last known LV box center X of locked face */
    int16_t  enroll_lock_cy;          /* Last known LV box center Y of locked face */
    int16_t  enroll_lock_w;           /* Last known LV box width of locked face */
    int16_t  enroll_lock_h;           /* Last known LV box height of locked face */
    int16_t  enroll_cap_raw_yaw_q8;   /* Burst-winner raw yaw_q8 for z8_enroll_ux_set_step_pose */
    int16_t  enroll_cap_raw_pitch_q8; /* Burst-winner raw pitch_q8 for z8_enroll_ux_set_step_pose */
    uint8_t  enroll_lock_active;      /* 1 = session or burst target currently locked */
    uint8_t  enroll_lock_user_picked; /* 1 = user explicitly selected via L/R (or post-Step-0 locked) */
    uint8_t  enroll_lock_miss_ticks;  /* Consecutive ticks locked target missing */
    uint8_t  enroll_tgt_pub_seq;      /* Non-zero wrapping pub_seq for Z8_AI_AF_RES_ENROLL_TARGET */
    uint8_t  enroll_burst_pose_fail;  /* Per-reason burst drop counters (replaces hardcoded TOO_SMALL!) */
    uint8_t  enroll_burst_small_fail;
    uint8_t  enroll_burst_blur_fail;
    uint8_t  enroll_burst_occl_fail;
    uint8_t  enroll_burst_id_fail;
    uint8_t  enroll_burst_no_face;
    uint8_t  enroll_burst_last_pose_coach;
    uint8_t  multi_sweep_rem;         /* r124: remaining untested visible faces in partial Re-ID sweep */
    uint8_t  enroll_pose_rot_mode;    /* r124: 0=landscape, 1=CW90->upright, 2=CCW90->upright */
    uint8_t  enroll_cap_rot_mode;     /* r124: rot_mode of winning burst frame in ctx->rois[5] */

    /* r130: Same-person multi-face cross-tick stickiness (appended at end -> 0 ABI break!) */
    uint64_t active_person_ts_us;
    int32_t  active_person_gid;
    int32_t  active_person_id;
    int32_t  active_person_sim_q15;
    int32_t  active_person_pad;

    /* r131: FACENP v3 128-D high-half enrollment buffers (appended at end -> 0 ABI break!) */
    int8_t   enroll_pend_fn_hi[64];
    int8_t   enroll_step0_fn_hi[64];
    uint8_t  enroll_pend_fn_dim;
    uint8_t  enroll_step0_fn_dim;
    uint8_t  enroll_r131_pad[2];
    uint32_t last_cap_frame, last_cap_seq;
    uint64_t en_last_valid_us;
#if defined(Z8_ENROLL_DETAIL)
    _Alignas(16) uint8_t detail_y[192*192], detail_uv[192*96];
    uint32_t detail_backoff;
    struct { int32_t pt[10]; uint32_t valid; } detail_lm[4]; /* winner, two backups, current */
    uint32_t align_index; /* one-based, valid only during registration inference */
#endif
    /* Private tail. Existing offsets remain stable. These two independent ROIs
     * are CPU-owned copies, never aliases of rois[] or the live image. */
    struct {
        uint32_t tap[3], frame[3], sharp[3], next, used;
        int32_t gid;
        uint8_t rotation, valid[2], dim[2];
        uint32_t model_crc[3];
        int8_t fn[2][128], a1[2][64];
        z8_fp_roi_slot_t roi[2];
    } blend;
    en_stable_t aim,learn;
    uint32_t learn_seq,learn_frame;
    /* 4.62: AF-C servo micro-hunt bridge (appended at private tail -> 0 ABI break!) */
    uint64_t af_focus_ok_us;
    int32_t  af_focus_gid;
    uint8_t  af_focus_miss_streak;
    uint8_t  af_focus_pad[3];

    /* 4.63 Private Tail (appended strictly AFTER af_focus_pad -> ZERO offset shift!) */
    fp_463_tail_t t463;
    uint32_t seen_l0_seq, seen_l0_fid;
    uint64_t last_human_us;

    /* P0 Track D ReID FSM (904 B exact, embedded at tail -> 0 extra heap allocs!) */
    _Alignas(8) p0_reid_fsm_ctx_t p0_reid;
    int32_t            p0_boost_gids[2];
    uint32_t           p0_cfg_gen_seen;
    uint32_t           p0_clear_gen_seen;
    uint16_t           p0_probed_iod_lv[Z8_FP_MAX_ROIS_PER_TICK];
    uint8_t            p0_probed_mask;
    uint8_t            p0_probed_5pt_mask;
    uint16_t           p0_pad;
    fp_p0_arb_bridge_t p0_br;
    uint64_t preview_next_xl_us;
    uint8_t was_video;
} z8_fp_worker_ctx_t;
_Static_assert(offsetof(z8_fp_worker_ctx_t, model) == 64u, "fixed worker prefix");

#define Z8_FP_ROI_GID_DV_TRACK (-2)
#define Z8_FP_ROI_GID_DV_SCOUT (-3)

#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
#define FP_EXT_SECTION      __attribute__((section(".face_vault.fp"), noinline))
#define FP_ENROLL_SECTION   __attribute__((section(".face_vault.enroll"), noinline))
#define FP_R116_SECTION     __attribute__((section(".af_r113.r116"), noinline))
#define FP_R118_FS_SECTION  __attribute__((section(".filmsim.r118"), noinline))
#define FP_R124_HIL_SECTION __attribute__((section(".hil_ctrl.r124"), noinline))
#define FP_R124_HIL_FP_SEC  __attribute__((section(".hil_ctrl.r124.fp"), noinline))
#define FP_R124_AIEXT_SEC   __attribute__((section(".ai_ext.r124.fp"), noinline))
#define FP_R131_AIEXT_SEC   __attribute__((section(".ai_ext.r124.fp"), noinline, minsize))
#define FP_R131_HIL_SEC     __attribute__((section(".hil_ctrl.r124.fp"), noinline, minsize))
#define FP_R131_LMENU_SEC   __attribute__((section(".v71r7_lut_menu.r131"), noinline, minsize))
#define FP_R131_LCORE_SEC   __attribute__((section(".v71r7_lut_core.text.r131"), noinline, minsize))
#define FP_R131_FV_SEC      __attribute__((section(".face_vault.r131"), noinline, minsize))
#define FP_R131_R113_SEC    __attribute__((section(".af_r113.r116.text.r131"), noinline, minsize))
#define FP_R131_FS_SEC      __attribute__((section(".filmsim.r131"), noinline, minsize))
#define FP_R131_ENR_SEC     __attribute__((section(".enroll_ux.r111.r131"), noinline, minsize))
#define FP_R131_EXTM_SEC    __attribute__((section(".ext_menu.r131"), noinline, minsize))
#define FP_R131_TEXT_SEC    __attribute__((section(".af_r113.r116.r126"), noinline, minsize))
#define FP_R131_CORE_SEC    __attribute__((noinline, minsize))
#define FP_463_R113         __attribute__((section(".r463_ext"), noinline, minsize))
#define FP_463_PBF          __attribute__((section(".pbf462"), noinline, minsize))
#define FP_463_AIEXT        __attribute__((section(".r463_ext"), noinline, minsize))
#define FP_463_FV           __attribute__((section(".r463_ext"), noinline, minsize))
#define FP_463_PRIM         __attribute__((section(".af_r113.r116.r126"), noinline, minsize))
#define FP_463_ENRU         __attribute__((section(".r463_ext"), noinline, minsize))
#define FP_463_FS           __attribute__((section(".filmsim.r131"), noinline, minsize))
#define FP_463_HIL          __attribute__((section(".hil_ctrl.r124.fp"), noinline, minsize))
#define FP_463_EXTM         __attribute__((section(".ext_menu.r131"), noinline, minsize))
#define FP_463_LC           __attribute__((section(".v71r7_lut_core.text.r131"), noinline, minsize))
#define FP_463_CORE         __attribute__((noinline, minsize))
#define FP_P0_REID_SEC      __attribute__((section(".face_reid_p0.text.adapter"), noinline, minsize))
#else
#define FP_EXT_SECTION
#define FP_ENROLL_SECTION
#define FP_R116_SECTION
#define FP_R118_FS_SECTION
#define FP_R124_HIL_SECTION
#define FP_R124_HIL_FP_SEC
#define FP_R124_AIEXT_SEC
#define FP_R131_AIEXT_SEC
#define FP_R131_HIL_SEC
#define FP_R131_LMENU_SEC
#define FP_R131_LCORE_SEC
#define FP_R131_FV_SEC
#define FP_R131_R113_SEC
#define FP_R131_FS_SEC
#define FP_R131_ENR_SEC
#define FP_R131_EXTM_SEC
#define FP_R131_TEXT_SEC
#define FP_R131_CORE_SEC
#define FP_463_R113
#define FP_463_PBF
#define FP_463_AIEXT
#define FP_463_FV
#define FP_463_PRIM
#define FP_463_ENRU
#define FP_463_FS
#define FP_463_HIL
#define FP_463_EXTM
#define FP_463_LC
#define FP_463_CORE
#define FP_P0_REID_SEC
#endif

/* ============================================================================
 * 2. Platform Bindings (Bare-Metal Z8 C3.11 EL1 vs Host ASan/UBSan Test)
 * ============================================================================ */

#ifdef Z8_FACEPRIO_HOST_TEST

typedef struct z8_fp_worker_host_env {
    z8_nf_ctrl_view_t   *nf_ctrl;
    uint32_t            *standby_quiesce;
    z8_faceprio_state_t *fp_state;
    z8_face_gallery_t   *fp_gallery;
    int8_t              *fp_scratch_32k;
    z8_subject_db_t    **subject_db_ptr;
    int16_t              cv_frame_w;
    int16_t              cv_frame_h;
    void               *(*heap_alloc)(uint32_t bytes, uint32_t flags);
    int                 (*pool_lock_timed)(uint32_t tmout_ms);
    void                (*pool_unlock)(void);
    int                 (*pool_owns_source)(uintptr_t y_raw);
    uint64_t            (*now_us)(void);
    int                 (*spawn_task)(void *ctx, void (*entry)(void *));
    /* r10-ultimate optional extensions (trailing fields keep legacy host tests 100% compat) */
    Z8AiHubState              *hub;
    Z8AfB1State               *afb1;
    void                      *slot3_arena_va;
    uint32_t                   slot3_arena_dsp_va;
    const z8_facenp_dsp_ops_t *dsp_ops;
    int32_t                   *ss_selected_gid;
    Z8AiUiState               *ai_ui;
    /* r104 tearing-fix optional host test extensions (trailing fields keep legacy tests 100% compat) */
    uintptr_t                (*raw_to_cached)(uintptr_t raw, size_t bytes);
    void                     (*dcache_ivac_range)(uintptr_t cached_addr, size_t bytes);
    uint32_t                 (*read_photo_video_mode)(void);
    uint32_t                 (*read_subj_detect_mode)(uint32_t is_video);
    int                      (*read_c0_submit)(uint64_t *out_seq, uint64_t *out_us);
} z8_fp_worker_host_env_t;

static z8_fp_worker_host_env_t g_fp_worker_host_env;
static z8_fp_dv_mbox_t  g_fp_host_dv_fallback;
static z8_fp_dv_mbox_t *g_fp_host_dv_ptr = &g_fp_host_dv_fallback;
#ifdef Z8_FP_FACE_TELEM_VA
static z8_fp_face_telem_t  g_fp_host_telem_fallback;
static z8_fp_face_telem_t *g_fp_host_telem_ptr = &g_fp_host_telem_fallback;
#endif
static Z8FaceP0ReidMbox  g_fp_host_p0_reid_fallback;
static Z8FaceP0ReidMbox *g_fp_host_p0_reid_ptr = &g_fp_host_p0_reid_fallback;
static z8_fp_l5_eye_mbox_t  g_fp_host_l5_eye_fallback;
static z8_fp_l5_eye_mbox_t *g_fp_host_l5_eye_ptr = &g_fp_host_l5_eye_fallback;
uint8_t  g_fp_host_af_in_focus      = 1u; /* Default 1 in host tests; set 0 to test AF lock gate */
uint32_t g_fp_host_gyro_state       = 0u; /* Default 0 (STATIC) in host tests */
uint8_t  g_fp_host_ss_manual_active = 0u; /* r124 host override: 1 = user L/R active */
int32_t  g_fp_host_ss_manual_gid    = -1; /* r124 host override: manual_lock_gid */
uint32_t g_fp_host_ss_manual_reason = 0u; /* r124 host override: 2 = real manual L/R */
uint32_t g_fp_host_af_area_mode     = Z8_SETDB_AF_AREA_AUTO; /* r124 host override: Photo AF-Area mode */
uint8_t  g_fp_host_rot_mode         = 0u; /* 0=landscape, 1=CW90 (EXIF 6), 2=CCW90 (EXIF 8) */
uint8_t  g_fp_host_open_gate_3x2    = 0u; /* 1 = NFP Open Gate 3:2 active (0x0A03D5C02B==1) */

void z8_faceprio_worker_set_host_rot_mode(uint8_t rot_mode) {
    g_fp_host_rot_mode = (rot_mode <= 2u) ? rot_mode : 0u;
}

void z8_faceprio_worker_set_host_open_gate(uint8_t og_on) {
    g_fp_host_open_gate_3x2 = og_on ? 1u : 0u;
}

void z8_faceprio_worker_set_host_env(const z8_fp_worker_host_env_t *env) {
    g_fp_worker_host_env = *env;
    for (uint32_t i = 0u; i < sizeof(g_fp_host_dv_fallback) / 4u; ++i) {
        ((uint32_t *)&g_fp_host_dv_fallback)[i] = 0u;
    }
    g_fp_host_dv_ptr = &g_fp_host_dv_fallback;
#ifdef Z8_FP_FACE_TELEM_VA
    for (uint32_t i = 0u; i < sizeof(g_fp_host_telem_fallback) / 4u; ++i) {
        ((uint32_t *)&g_fp_host_telem_fallback)[i] = 0u;
    }
    g_fp_host_telem_ptr = &g_fp_host_telem_fallback;
#endif
    for (uint32_t i = 0u; i < sizeof(g_fp_host_p0_reid_fallback) / 4u; ++i) {
        ((uint32_t *)&g_fp_host_p0_reid_fallback)[i] = 0u;
    }
    g_fp_host_p0_reid_ptr = &g_fp_host_p0_reid_fallback;
    for (uint32_t i = 0u; i < sizeof(g_fp_host_l5_eye_fallback) / 4u; ++i) {
        ((uint32_t *)&g_fp_host_l5_eye_fallback)[i] = 0u;
    }
    g_fp_host_l5_eye_ptr = &g_fp_host_l5_eye_fallback;
}

void z8_faceprio_worker_set_host_p0_reid_mbox(Z8FaceP0ReidMbox *mb) {
    g_fp_host_p0_reid_ptr = mb ? mb : &g_fp_host_p0_reid_fallback;
}

static inline volatile Z8FaceP0ReidMbox *w_p0_reid_mbox(void) {
    return (volatile Z8FaceP0ReidMbox *)g_fp_host_p0_reid_ptr;
}

void z8_faceprio_worker_set_host_dv_mbox(z8_fp_dv_mbox_t *dv) {
    g_fp_host_dv_ptr = dv ? dv : &g_fp_host_dv_fallback;
}

static inline volatile z8_fp_dv_mbox_t *w_dv_mbox(void) {
    return (volatile z8_fp_dv_mbox_t *)g_fp_host_dv_ptr;
}

void z8_faceprio_worker_set_host_l5_eye_mbox(z8_fp_l5_eye_mbox_t *l5) {
    g_fp_host_l5_eye_ptr = l5 ? l5 : &g_fp_host_l5_eye_fallback;
}

static inline volatile z8_fp_l5_eye_mbox_t *w_l5_eye_mbox(void) {
    return (volatile z8_fp_l5_eye_mbox_t *)g_fp_host_l5_eye_ptr;
}

#ifdef Z8_FP_FACE_TELEM_VA
void z8_faceprio_worker_set_host_face_telem(z8_fp_face_telem_t *ft) {
    g_fp_host_telem_ptr = ft ? ft : &g_fp_host_telem_fallback;
}

static inline volatile z8_fp_face_telem_t *fp_telem_ptr(void) {
    return (volatile z8_fp_face_telem_t *)g_fp_host_telem_ptr;
}
#endif

static inline volatile z8_nf_ctrl_view_t *w_nf_ctrl(void) {
    return (volatile z8_nf_ctrl_view_t *)g_fp_worker_host_env.nf_ctrl;
}
static inline volatile uint32_t *w_mode_mirror(void) {
    return g_fp_worker_host_env.nf_ctrl
        ? (volatile uint32_t *)&g_fp_worker_host_env.nf_ctrl->reserved[0]
        : (volatile uint32_t *)0;
}
static inline int w_standby_quiesced(void) {
    return g_fp_worker_host_env.standby_quiesce
        ? (*g_fp_worker_host_env.standby_quiesce != 0u)
        : 0;
}
static inline volatile z8_faceprio_state_t *w_fp_state(void) {
    return (volatile z8_faceprio_state_t *)g_fp_worker_host_env.fp_state;
}
static inline z8_face_gallery_t *w_fp_gallery(void) {
    return g_fp_worker_host_env.fp_gallery;
}
static inline int8_t *w_fp_scratch_32k(void) {
    return g_fp_worker_host_env.fp_scratch_32k;
}
static inline const z8_subject_db_t *w_subject_db(void) {
    return g_fp_worker_host_env.subject_db_ptr ? *g_fp_worker_host_env.subject_db_ptr : (const z8_subject_db_t *)0;
}
static inline void w_get_cv_dims(int32_t *out_w, int32_t *out_h) {
    *out_w = (int32_t)g_fp_worker_host_env.cv_frame_w;
    *out_h = (int32_t)g_fp_worker_host_env.cv_frame_h;
}
static inline void *w_heap_alloc(uint32_t bytes) {
    return g_fp_worker_host_env.heap_alloc ? g_fp_worker_host_env.heap_alloc(bytes, 0u) : (void *)0;
}
static inline int w_pool_lock_timed(uint32_t ms) {
    return g_fp_worker_host_env.pool_lock_timed ? g_fp_worker_host_env.pool_lock_timed(ms) : 1;
}
static inline void w_pool_unlock(void) {
    if (g_fp_worker_host_env.pool_unlock) g_fp_worker_host_env.pool_unlock();
}
static inline int w_pool_owns_source(uintptr_t y_raw) {
    return g_fp_worker_host_env.pool_owns_source ? g_fp_worker_host_env.pool_owns_source(y_raw) : 1;
}
static inline uint64_t w_now_us(void) {
    return g_fp_worker_host_env.now_us ? g_fp_worker_host_env.now_us() : 0u;
}
static inline void w_dmb_ishst(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static inline void w_dmb_ishld(void) { __atomic_thread_fence(__ATOMIC_ACQUIRE); }
static inline void w_dsb_sy(void)    { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void w_dly_tsk(uint32_t ms) { (void)ms; }
static inline int32_t w_spawn_cpu1(z8_fp_worker_ctx_t *ctx, void (*entry)(void *)) {
    if (g_fp_worker_host_env.spawn_task) {
        return g_fp_worker_host_env.spawn_task(ctx, entry) ? 1 : -1;
    }
    return 1;
}
static inline uintptr_t fp_to_cached_va(uintptr_t va) { return va; }

static inline uintptr_t fp_resolve_cached_plane(uintptr_t raw, size_t bytes) {
    if (bytes == 0u) return 0u;
    if (g_fp_worker_host_env.raw_to_cached) {
        return g_fp_worker_host_env.raw_to_cached(raw, bytes);
    }
    return raw;
}
static inline void fp_dc_ivac_range_nb(uintptr_t addr, size_t bytes) {
    if (bytes != 0u && g_fp_worker_host_env.dcache_ivac_range) {
        g_fp_worker_host_env.dcache_ivac_range(addr, bytes);
    }
}
static inline uint32_t w_read_photo_video_mode(void) {
    return g_fp_worker_host_env.read_photo_video_mode
        ? g_fp_worker_host_env.read_photo_video_mode()
        : 0u; /* Default Photo */
}
static inline uint32_t w_read_subj_detect_mode(uint32_t is_video) {
    return g_fp_worker_host_env.read_subj_detect_mode
        ? g_fp_worker_host_env.read_subj_detect_mode(is_video)
        : 2u; /* Default People */
}
static inline int w_read_c0_submit(uint64_t *out_seq, uint64_t *out_us) {
    if (g_fp_worker_host_env.read_c0_submit) {
        return g_fp_worker_host_env.read_c0_submit(out_seq, out_us);
    }
    return 0;
}
static inline uint32_t w_read_gyro_state(void) {
    return g_fp_host_gyro_state;
}
static inline uint8_t w_read_camera_rot_mode(void) {
    return (g_fp_host_rot_mode <= 2u) ? g_fp_host_rot_mode : 0u;
}
static inline int w_is_open_gate_3x2(void) {
    return g_fp_host_open_gate_3x2 ? 1 : 0;
}

#else /* Bare-metal Nikon Z8 C3.11 EL1 */

extern void *live_ui_engine_get(void);

#define FP_FN(addr, type) ((type)(uintptr_t)UINT64_C(addr))

#define FP_ROM_HEAP_ALLOC   FP_FN(0x40D2C408, void *(*)(uint32_t, uint32_t))
#define FP_ROM_CRE_TSK      FP_FN(0x40185064, int32_t (*)(const void *))
#define FP_ROM_STA_TSK      FP_FN(0x401855E0, int32_t (*)(int32_t))
#define FP_ROM_CHG_PRI      FP_FN(0x401861B0, int32_t (*)(int32_t, int32_t))
#define FP_ROM_DLY_TSK      FP_FN(0x40187B00, int32_t (*)(uint32_t))
#define FP_ROM_TLOC_MTX     FP_FN(0x40D2C698, int (*)(uintptr_t, uint32_t))
#define FP_ROM_UNL_MTX      FP_FN(0x40D2C660, void (*)(uintptr_t))
#define FP_ROM_WS_TO_CPU    FP_FN(0x41186718, uintptr_t (*)(uintptr_t))
#define FP_ROM_WS_CACHEABLE FP_FN(0x41186810, uint32_t (*)(uintptr_t))
#define Z8_FP_POOL_CEIL_PRIO 15

#define FP_CACHED_DELTA     UINT64_C(0x0400000000)

static inline uintptr_t fp_to_cached_va(uintptr_t va) {
    if (va >= UINT64_C(0x0A00000000) && va < UINT64_C(0x0A40000000)) {
        uintptr_t cva = FP_ROM_WS_TO_CPU(va);
        if ((cva >= UINT64_C(0x0A00000000) && cva < UINT64_C(0x0A40000000)) ||
            (cva >= UINT64_C(0x0E00000000) && cva < UINT64_C(0x0E40000000))) {
            return cva;
        }
    }
    return va;
}

#define FP_STANDBY_QUIESCE_VA UINT64_C(0x0A1171B050)
#define FP_POOL0_VA           UINT64_C(0x0A03B6B538)
#define FP_POOL0_MAGIC        UINT64_C(0x410439AC)
#define FP_RAM_START          UINT64_C(0x0A00000000)
#define FP_RAM_END            UINT64_C(0x0A40000000)
#define FP_CACHED_RAM_START   UINT64_C(0x0E00000000)
#define FP_CACHED_RAM_END     UINT64_C(0x0E40000000)
#define FP_SOURCE_BLOCK_BYTES UINT32_C(0x001C2000)
#define FP_POOL_MAX_RECORDS   64u
#define FP_POOL_NODE_BYTES    0x18u

/* Verified Z8 C3.11 struct live_runtime (23,904 B, 'LAR1') C0 IRQ seqlock offsets */
#define FP_LIVE_RT_MAGIC      UINT32_C(0x4C415231)
#define FP_LIVE_RT_SIZE       23904u
#define FP_LIVE_RT_IRQ_SEQ    0x0698u
#define FP_LIVE_RT_IRQ_TS     0x06A0u

/* Verify uncached 0x0A... Pool 0 plane maps to cacheable 0x0E... (+0x400000000) alias */
static uintptr_t fp_resolve_cached_plane(uintptr_t raw, size_t bytes) {
    if (bytes == 0u || raw < (uintptr_t)FP_RAM_START ||
        bytes > (size_t)(FP_RAM_END - FP_RAM_START) ||
        raw > (uintptr_t)(FP_RAM_END - bytes)) {
        return 0u;
    }
    uintptr_t cpu = raw + (uintptr_t)FP_CACHED_DELTA;
    if (cpu < (uintptr_t)FP_CACHED_RAM_START ||
        cpu > (uintptr_t)(FP_CACHED_RAM_END - bytes)) {
        return 0u;
    }
    uintptr_t raw_last = raw + (bytes - 1u);
    uintptr_t cpu_last = cpu + (bytes - 1u);
    if (FP_ROM_WS_TO_CPU(raw) != cpu ||
        FP_ROM_WS_TO_CPU(raw_last) != cpu_last ||
        FP_ROM_WS_CACHEABLE(cpu) == 0u ||
        FP_ROM_WS_CACHEABLE(cpu_last) == 0u) {
        return 0u;
    }
    return cpu;
}

/* Batched non-barrier 64-byte D-cache line invalidate (caller issues single `dsb sy`) */
static inline void fp_dc_ivac_range_nb(uintptr_t addr, size_t bytes) {
    if (bytes == 0u) return;
    uintptr_t p = addr & ~(uintptr_t)63u;
    uintptr_t end_p = (addr + bytes + 63u) & ~(uintptr_t)63u;
    if (p < (uintptr_t)FP_CACHED_RAM_START || end_p > (uintptr_t)FP_CACHED_RAM_END || end_p <= p) {
        return;
    }
    for (; p < end_p; p += 64u) {
        __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
    }
}

static inline uint32_t w_read_photo_video_mode(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
}

static inline uint32_t w_read_subj_detect_mode(uint32_t is_video) {
    uintptr_t va = is_video ? (uintptr_t)Z8_DRAM_VIDEO_SUBJ_DETECT_VA
                            : (uintptr_t)Z8_DRAM_PHOTO_SUBJ_DETECT_VA;
    return *(const volatile uint32_t *)va;
}


static inline uint32_t w_read_gyro_state(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_CV_GYRO_STATE;
}

/* Native Z8 C3.11 raw G-sensor orientation register (0x0A032B7B40, written by
 * 0x403E2E40): identical 0/1/2/3 encoding to 0x0A03228244, NOT frozen by
 * sq_rec_orient_lock_entry during Video REC or zeroed on mode switch:
 *   pose == 1 -> EXIF 8 (Rotate 270 CW) -> CCW90 to upright (rot_mode = 2)
 *   pose == 2 -> EXIF 6 (Rotate 90 CW)  -> CW90  to upright (rot_mode = 1)
 *   else      -> landscape              -> rot_mode = 0 */
static inline uint8_t w_read_camera_rot_mode(void) {
    uint32_t pose = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A032B7B40);
    if (pose == 1u) return 2u;
    if (pose == 2u) return 1u;
    return 0u;
}

/* NFP Open Gate 3:2 flag (0x0A03D5C02B == 1 in 3:2 N-RAW video; always 0 in stock/16:9).
 * When active, L0_TAP is full 3:2 (1024x682 / 1280x852) and IPU0 sees full 3:2,
 * while SS_FRAME_RECT stays 384x216 -> pass explicit_lv_crop_h = tap.height (no 53 px bar!). */
static inline int w_is_open_gate_3x2(void) {
    return (*(const volatile uint8_t *)(uintptr_t)UINT64_C(0x0A03D5C02B) == 1u) ? 1 : 0;
}

/* Lock-free seqlock read of live_runtime->capture.{irq_seq, irq_timestamp} (C0 0x41070030 IRQ) */
static int w_read_c0_submit(uint64_t *out_seq, uint64_t *out_us) {
    uintptr_t a = (uintptr_t)live_ui_engine_get();
    if (!a || (a & 7u) != 0u) {
        return 0;
    }
    if (!((a >= (uintptr_t)FP_RAM_START && a <= (uintptr_t)(FP_RAM_END - FP_LIVE_RT_SIZE)) ||
          (a >= (uintptr_t)FP_CACHED_RAM_START && a <= (uintptr_t)(FP_CACHED_RAM_END - FP_LIVE_RT_SIZE)))) {
        return 0;
    }
    const volatile uint32_t *hdr = (const volatile uint32_t *)a;
    if (hdr[0] != FP_LIVE_RT_MAGIC || hdr[1] != FP_LIVE_RT_SIZE) {
        return 0;
    }
    const volatile uint64_t *seq_p = (const volatile uint64_t *)(a + FP_LIVE_RT_IRQ_SEQ);
    const volatile uint64_t *ts_p  = (const volatile uint64_t *)(a + FP_LIVE_RT_IRQ_TS);
    for (uint32_t tries = 0u; tries < 4u; ++tries) {
        uint64_t s1 = __atomic_load_n(seq_p, __ATOMIC_ACQUIRE);
        if (s1 == 0u || (s1 & 1u) != 0u) {
            continue;
        }
        uint64_t ts = __atomic_load_n(ts_p, __ATOMIC_ACQUIRE);
        uint64_t s2 = __atomic_load_n(seq_p, __ATOMIC_ACQUIRE);
        if (s1 == s2 && ts != 0u) {
            *out_seq = s1 >> 1;
            *out_us  = ts;
            return 1;
        }
    }
    return 0;
}

static inline volatile z8_nf_ctrl_view_t *w_nf_ctrl(void) {
    return (volatile z8_nf_ctrl_view_t *)(uintptr_t)Z8_NF_CTRL_VA;
}
static inline volatile uint32_t *w_mode_mirror(void) {
    return (volatile uint32_t *)(uintptr_t)Z8_NF_CTRL_FP_MODE_MIRROR_VA;
}
static inline int w_standby_quiesced(void) {
    return __atomic_load_n((const volatile uint32_t *)(uintptr_t)FP_STANDBY_QUIESCE_VA,
                           __ATOMIC_ACQUIRE) != 0u;
}
static inline volatile z8_faceprio_state_t *w_fp_state(void) {
    return (volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
}
static inline z8_face_gallery_t *w_fp_gallery(void) {
    return (z8_face_gallery_t *)(uintptr_t)Z8_FACEPRIO_GALLERY_VA;
}
static inline volatile z8_fp_dv_mbox_t *w_dv_mbox(void) {
    return (volatile z8_fp_dv_mbox_t *)(uintptr_t)Z8_FP_DV_MBOX_VA;
}
static inline volatile z8_fp_l5_eye_mbox_t *w_l5_eye_mbox(void) {
    return (volatile z8_fp_l5_eye_mbox_t *)(uintptr_t)Z8_FP_L5_EYE_MBOX_VA;
}
#ifdef Z8_FP_FACE_TELEM_VA
static inline volatile z8_fp_face_telem_t *fp_telem_ptr(void) {
    return (volatile z8_fp_face_telem_t *)(uintptr_t)Z8_FP_FACE_TELEM_VA;
}
#endif
static inline volatile Z8FaceP0ReidMbox *w_p0_reid_mbox(void) {
    return (volatile Z8FaceP0ReidMbox *)(uintptr_t)Z8_P0_REID_MBOX_VA;
}
static inline const z8_subject_db_t *w_subject_db(void) {
    uintptr_t p = *(const volatile uintptr_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
    if ((p & 7u) != 0u) {
        return (const z8_subject_db_t *)0;
    }
    /* Real Z8 allocates SubjectDb in the cacheable +0x400000000 alias (0x0E1A991A00);
     * accept both uncached 0x0A... and cacheable SMP-coherent 0x0E... DRAM aliases! */
    if (p >= (uintptr_t)FP_RAM_START &&
        p <  (uintptr_t)(FP_RAM_END - sizeof(z8_subject_db_t))) {
        return (const z8_subject_db_t *)p;
    }
    if (p >= (uintptr_t)FP_CACHED_RAM_START &&
        p <  (uintptr_t)(FP_CACHED_RAM_END - sizeof(z8_subject_db_t))) {
        return (const z8_subject_db_t *)p;
    }
    return (const z8_subject_db_t *)0;
}
static inline void w_get_cv_dims(int32_t *out_w, int32_t *out_h) {
    /* Primary: SubjectSelectService helper frame rect (+0x20/+0x22) */
    int16_t sw = *(const volatile int16_t *)(uintptr_t)(Z8_DRAM_SS_FRAME_RECT + 4u);
    int16_t sh = *(const volatile int16_t *)(uintptr_t)(Z8_DRAM_SS_FRAME_RECT + 6u);
    if (sw >= 64 && sw <= 4096 && sh >= 64 && sh <= 4096) {
        *out_w = (int32_t)sw;
        *out_h = (int32_t)sh;
        return;
    }
    /* Secondary: CvAlgorithmService coord context (+0x20/+0x22) */
    int16_t cw = *(const volatile int16_t *)(uintptr_t)(Z8_DRAM_CV_COORD_CTX + 0x20u);
    int16_t ch = *(const volatile int16_t *)(uintptr_t)(Z8_DRAM_CV_COORD_CTX + 0x22u);
    if (cw >= 64 && cw <= 4096 && ch >= 64 && ch <= 4096) {
        *out_w = (int32_t)cw;
        *out_h = (int32_t)ch;
        return;
    }
    *out_w = 0;
    *out_h = 0;
}
static inline void *w_heap_alloc(uint32_t bytes) {
    return FP_ROM_HEAP_ALLOC(bytes, 0u);
}
static inline int w_pool_lock_timed(uint32_t ms) {
    /* Verified in layer0_provider.c:518 & 2325: 0x40D2C698((uintptr_t)POOL_MUTEX, ms)
     * returns 1 on acquired, 0 on timeout/contention.
     * r129 (re_03): POOL_MUTEX is TA_INHERIT(2), not TA_CEILING, so uncontended prio-30
     * locks get preempted 2.2..3.3 ms by CPU1 prio 16..29 periodic tasks (PIPELV/AF_AREA/
     * LVSTCALC/FE_CALC/IMGCALC/GRAPHIC/AWB/AESVC). Temporarily elevate TSK_SELF to prio 15
     * (strictly above PIPELV=16, strictly below hard-RT prio 2..14 lens/capture) via ROM
     * chg_pri(0x401861B0) BEFORE tloc_mtx (tcb->p_lastmtx==NULL fast path), and restore
     * prio 30 immediately on failure or unlock! */
    int boosted = (FP_ROM_CHG_PRI(0, Z8_FP_POOL_CEIL_PRIO) == 0);
    if (FP_ROM_TLOC_MTX((uintptr_t)Z8_L0_POOL_MUTEX_VA, ms) == 1) {
        return 1;
    }
    if (boosted) {
        (void)FP_ROM_CHG_PRI(0, (int32_t)Z8_FP_WORKER_PRIORITY);
    }
    return 0;
}
static inline void w_pool_unlock(void) {
    FP_ROM_UNL_MTX((uintptr_t)Z8_L0_POOL_MUTEX_VA);
    (void)FP_ROM_CHG_PRI(0, (int32_t)Z8_FP_WORKER_PRIORITY);
}
static inline void w_dmb_ishst(void) { __asm__ volatile("dmb ishst" ::: "memory"); }
static inline void w_dmb_ishld(void) { __asm__ volatile("dmb ishld" ::: "memory"); }
static inline void w_dsb_sy(void)    { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void w_dly_tsk(uint32_t ms) { (void)FP_ROM_DLY_TSK(ms); }

static uint64_t w_now_us(void) {
    uint64_t t = 0u, f = 0u;
    __asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f) :: "memory");
    if (f == 0u) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}

static inline int w_in_pool_ram(uintptr_t p, uint64_t bytes) {
    return !(p & 7u) && p >= (uintptr_t)FP_RAM_START &&
           bytes <= (FP_RAM_END - FP_RAM_START) && p <= (uintptr_t)(FP_RAM_END - bytes);
}

/* Exact read-only Pool 0 ownership verification (mirrors layer0_provider.c:l0_pool_owns_source).
 * MUST be called while holding POOL_MUTEX! */
static int w_pool_owns_source(uintptr_t y_raw) {
    if ((y_raw & 63u) != 0u || !w_in_pool_ram(y_raw, FP_SOURCE_BLOCK_BYTES)) {
        return 0;
    }
    if (*(const volatile uint32_t *)(uintptr_t)FP_POOL0_VA != 0u ||
        *(const volatile uint64_t *)(uintptr_t)(FP_POOL0_VA + 0x10u) != FP_POOL0_MAGIC) {
        return 0;
    }
    uint32_t a = *(const volatile uint32_t *)(uintptr_t)(FP_POOL0_VA + 0x30u);
    uint32_t b = *(const volatile uint32_t *)(uintptr_t)(FP_POOL0_VA + 0x70u);
    if (a > FP_POOL_MAX_RECORDS || b > (FP_POOL_MAX_RECORDS - a) || (a + b) == 0u) {
        return 0;
    }
    for (uint32_t qoff = 0x20u; qoff <= 0x60u; qoff += 0x40u) {
        uintptr_t q     = (uintptr_t)(FP_POOL0_VA + qoff);
        uintptr_t head  = (uintptr_t)*(const volatile uint64_t *)q;
        uintptr_t tail  = (uintptr_t)*(const volatile uint64_t *)(q + 8u);
        uint32_t  count = (qoff == 0x20u) ? a : b;
        if (count == 0u) {
            if (head || tail) return 0;
            continue;
        }
        uint32_t  cap     = *(const volatile uint32_t *)(q + 0x14u);
        uintptr_t backing = (uintptr_t)*(const volatile uint64_t *)(q + 0x18u);
        uint64_t  extent  = (uint64_t)cap * FP_POOL_NODE_BYTES;
        if (count > cap || !w_in_pool_ram(backing, extent)) {
            return 0;
        }
        uintptr_t node = head;
        uintptr_t prev = tail;
        for (uint32_t i = 0u; i < count; ++i) {
            if ((i != 0u && node == head) || node < backing || (node - backing) >= extent ||
                ((node - backing) % FP_POOL_NODE_BYTES) != 0u ||
                (uintptr_t)*(const volatile uint64_t *)node != prev) {
                return 0;
            }
            uintptr_t rec = (uintptr_t)*(const volatile uint64_t *)(node + 0x10u);
            if (!w_in_pool_ram(rec, 0x28u)) return 0;
            uintptr_t owner = (uintptr_t)*(const volatile uint64_t *)(rec + 8u);
            if (!w_in_pool_ram(owner, 0x10u)) return 0;
            if ((uintptr_t)*(const volatile uint64_t *)owner == y_raw) {
                if ((uintptr_t)*(const volatile uint64_t *)(rec + 0x20u) == y_raw &&
                    *(const volatile uint32_t *)(owner + 8u) >= FP_SOURCE_BLOCK_BYTES) {
                    return 1;
                }
                return 0;
            }
            prev = node;
            node = (uintptr_t)*(const volatile uint64_t *)(node + 8u);
        }
    }
    return 0;
}

static int32_t w_spawn_cpu1(z8_fp_worker_ctx_t *ctx, void (*entry)(void *)) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!ctx->stack_aligned) {
        void *sraw = w_heap_alloc(Z8_FP_WORKER_STACK_BYTES + 16u);
        if (!sraw) {
            st->reserved[Z8_FP_RES_TASK_ID] = 0xFFF00000u;
            return -1;
        }
        ctx->stack_raw     = sraw;
        ctx->stack_aligned = (void *)fp_to_cached_va(((uintptr_t)sraw + 15u) & ~(uintptr_t)15u);
    }

    z8_fp_rtos_task_rec_t rec;
    rec.attributes  = 0u;
    rec.reserved    = 0u;
    rec.context     = (uintptr_t)ctx;
    rec.entry       = (uintptr_t)entry;
    rec.priority    = Z8_FP_WORKER_PRIORITY;
    rec.reserved2   = 0u;
    rec.stack_bytes = Z8_FP_WORKER_STACK_BYTES;
    rec.stack       = (uintptr_t)ctx->stack_aligned;
    rec.processor   = Z8_FP_WORKER_CPU1_PROC;
    rec.affinity    = Z8_FP_WORKER_CPU1_AFFIN;

    int32_t tid = FP_ROM_CRE_TSK(&rec);
    if (tid < 1) {
        st->reserved[Z8_FP_RES_TASK_ID] = (((uint32_t)tid & 0xFFFFu) << 16);
        return -2;
    }
    ctx->task_id = tid;
    int32_t rc = FP_ROM_STA_TSK(tid);
    st->reserved[Z8_FP_RES_TASK_ID] = ((uint32_t)tid & 0xFFFFu) | (((uint32_t)rc & 0xFFFFu) << 16);
    return (rc == 0) ? tid : -3;
}

#endif /* Z8_FACEPRIO_HOST_TEST */

static inline int w_enroll_body_moving(void) {
    return (w_read_gyro_state() == Z8_CV_MOTION_MULTI_MOVING) ? 1 : 0;
}

/* ============================================================================
 * 3. Internal Pure-Scalar Helpers (Zero FP, Zero SIMD, Zero Writable Statics)
 * ============================================================================ */

static void fp_zero_bytes(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void fp_make_fen_path(char out[64], char drv, const char *name) {
    out[0] = (drv == 'B' || drv == 'b') ? 'B' : 'A';
    out[1] = ':';
    out[2] = '\\';
    out[3] = 'F'; out[4] = 'W'; out[5] = 'E'; out[6] = 'X'; out[7] = 'T';
    out[8] = '\\';
    uint32_t at = 9u;
    while (name && *name && at < 63u) {
        out[at++] = *name++;
    }
    out[at] = '\0';
}

static void fp_ensure_state_init(volatile z8_faceprio_state_t *st) {
    if (st->magic == Z8_FACEPRIO_STATE_MAGIC && st->version == Z8_FACEPRIO_STATE_VERSION) {
        return;
    }
    st->version = Z8_FACEPRIO_STATE_VERSION;
    if (st->flags == 0u) {
        st->flags = Z8_FP_FLAG_DEFAULT_MASK;
    }
    if (st->confirm_frames == 0u) {
        st->confirm_frames = Z8_FP_DEFAULT_CONFIRM_FRAMES;
    }
    if (st->hold_frames == 0u) {
        st->hold_frames = Z8_FP_DEFAULT_HOLD_FRAMES;
    }
    if (st->max_stale_frames == 0u) {
        st->max_stale_frames = Z8_FP_DEFAULT_MAX_STALE_FRAMES;
    }
    if (st->sim_thresh_q15 == 0) {
        st->sim_thresh_q15 = Z8_FP_DEFAULT_SIM_THRESH_Q15;
    }
    if (st->margin_q15 == 0 && st->reid_out.seq == 0u) {
        st->margin_q15 = Z8_FP_DEFAULT_MARGIN_Q15;
    }
    st->hyst_pending_gid      = -1;
    st->hyst_active_gid       = -1;
    st->last_orig_primary_gid = -1;
    st->last_chosen_gid       = -1;
    if (st->reid_out.seq == 0u) {
        st->reid_out.matched_gid    = -1;
        st->reid_out.matched_person = -1;
    }
    w_dmb_ishst();
    st->magic = Z8_FACEPRIO_STATE_MAGIC;
}

static FP_463_ENRU z8_fp_worker_ctx_t *fp_worker_ctx_get_ex(int create, z8_ai_ctx_part_t part) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!st) return (z8_fp_worker_ctx_t *)0;

    /* Fast lock-free path (torn-64b-safe: LO is always published strictly before HI on 64-bit,
     * so observing hi32 != 0 guarantees both LO and HI are finalized even when lo32 == 0!) */
    uint32_t hi32 = __atomic_load_n(&st->reserved[Z8_FP_RES_CTX_PTR_HI], __ATOMIC_SEQ_CST);
    if (hi32 != 0u) {
        uint32_t lo32 = __atomic_load_n(&st->reserved[Z8_FP_RES_CTX_PTR_LO], __ATOMIC_SEQ_CST);
        uintptr_t p = (uintptr_t)(((uint64_t)hi32 << 32) | (uint64_t)lo32);
        z8_fp_worker_ctx_t *ctx = (z8_fp_worker_ctx_t *)fp_to_cached_va(p);
        return (__atomic_load_n(&ctx->magic, __ATOMIC_ACQUIRE) == Z8_FP_WORKER_CTX_MAGIC)
             ? ctx : (z8_fp_worker_ctx_t *)0;
    }
    if (!create) {
        return (z8_fp_worker_ctx_t *)0;
    }

    /* Slow path: Zero-LL/SC Bakery serialization prevents double-alloc & torn publication */
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (!z8_ai_rg_ctx_lock(rg, part)) {
        return (z8_fp_worker_ctx_t *)0;
    }
    Z8_CONC_INJECT(Z8_CONC_PT_CTX_INIT_BEFORE_ALLOC, (uint32_t)part, 0u);

    hi32 = __atomic_load_n(&st->reserved[Z8_FP_RES_CTX_PTR_HI], __ATOMIC_SEQ_CST);
    uint32_t lo32 = __atomic_load_n(&st->reserved[Z8_FP_RES_CTX_PTR_LO], __ATOMIC_SEQ_CST);
    uintptr_t p = (uintptr_t)(((uint64_t)hi32 << 32) | (uint64_t)lo32);
    if (p > 1u) {
        z8_fp_worker_ctx_t *existing = (z8_fp_worker_ctx_t *)fp_to_cached_va(p);
        z8_ai_rg_ctx_unlock(rg, part);
        return (__atomic_load_n(&existing->magic, __ATOMIC_ACQUIRE) == Z8_FP_WORKER_CTX_MAGIC)
             ? existing : (z8_fp_worker_ctx_t *)0;
    }
    if (!create) {
        z8_ai_rg_ctx_unlock(rg, part);
        return (z8_fp_worker_ctx_t *)0;
    }

    void *raw = w_heap_alloc((uint32_t)(sizeof(z8_fp_worker_ctx_t) + 64u));
    if (!raw) {
        z8_ai_rg_ctx_unlock(rg, part);
        return (z8_fp_worker_ctx_t *)0;
    }
    uintptr_t aligned = fp_to_cached_va(((uintptr_t)raw + 63u) & ~(uintptr_t)63u);
    z8_fp_worker_ctx_t *ctx = (z8_fp_worker_ctx_t *)aligned;
    fp_zero_bytes(ctx, sizeof(*ctx));
    ctx->self_raw            = raw;
    ctx->last_matched_gid    = -1;
    ctx->learn_streak_gid    = -1;
    ctx->learn_streak_person = -1;
    ctx->dv_active_reject_gid   = -1;
    ctx->dv_pending_person      = -1;
    ctx->enroll_lock_gid        = -1;
    ctx->enroll_lock_matched_ss = -1;
    ctx->active_person_gid      = -1;
    ctx->active_person_id       = -1;
    ctx->active_person_sim_q15  = 0;
    ctx->active_person_ts_us    = 0ULL;
    ctx->af_focus_ok_us         = 0ULL;
    ctx->af_focus_gid           = -1;
    ctx->af_focus_miss_streak   = 0u;
    ctx->t463.active_gid_rej_gid = -1;
    p0_reid_fsm_init(&ctx->p0_reid, (const p0_reid_cfg_t *)0);
    ctx->p0_boost_gids[0]        = -1;
    ctx->p0_boost_gids[1]        = -1;
    ctx->p0_cfg_gen_seen         = 0u;
    ctx->p0_clear_gen_seen       = 0u;
    w_dmb_ishst();
    __atomic_store_n(&ctx->magic, Z8_FP_WORKER_CTX_MAGIC, __ATOMIC_RELEASE);

    uint64_t addr = (uint64_t)(uintptr_t)ctx;
    __atomic_store_n(&st->reserved[Z8_FP_RES_CTX_PTR_LO], (uint32_t)(addr & 0xFFFFFFFFu), __ATOMIC_SEQ_CST);
    w_dmb_ishst();
    __atomic_store_n(&st->reserved[Z8_FP_RES_CTX_PTR_HI], (uint32_t)(addr >> 32), __ATOMIC_SEQ_CST);
    z8_ai_rg_ctx_unlock(rg, part);
    return ctx;
}

static z8_fp_worker_ctx_t *fp_worker_ctx_get(int create) {
    return fp_worker_ctx_get_ex(create, Z8_AI_CTX_PART_INIT);
}

/* Lock-free bounded seqlock snapshot of Layer 0 NV12 tap (max 4 retries, NEVER spins) */
static int fp_snapshot_l0_tap(
    volatile const z8_l0_tap_slot_t *src,
    z8_l0_tap_slot_t *dst
) {
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        uint32_t s1 = src->seq;
        if (s1 == 0u || (s1 & 1u) != 0u) {
            continue;
        }
        w_dmb_ishld();
        dst->seq       = s1;
        dst->route     = src->route;
        dst->y_raw     = src->y_raw;
        dst->uv_raw    = src->uv_raw;
        dst->width     = src->width;
        dst->height    = src->height;
        dst->y_stride  = src->y_stride;
        dst->uv_stride = src->uv_stride;
        w_dmb_ishld();
        if (src->seq == s1) {
            return 1;
        }
    }
    return 0;
}

/* Do not exchange a classified image for a newer same-size image. */
/* Compare to the first frame, not just the previous one: reject slow drift.
 * Two independent histories prevent recognition from priming enrollment.
 * 4.63: Two-timescale focal-length-calibrated stability for live enrollment:
 *   - Gate 1 (fast-pan velocity): step_tol_x=clamp(w/7,16,28), step_tol_y=clamp(h/7,16,26)
 *     scaled 1.0x/1.5x/2.0x for df=1/2/3 -> immediate hard reset & returns -1!
 *   - Gate 2 (drift envelope): drift_tol_x=clamp(w/5,20,48), drift_tol_y=clamp(h/5,20,40), +/-22% scale.
 *   - Gate 3 (graceful miss): max_gap=320ms, up to 3 soft miss ticks tolerated. */
static inline int32_t fp_clamp_i32(int32_t v, int32_t lo, int32_t hi);

static FP_463_PBF int en_stable_ex(en_stable_t *a, en_stable_kin_t *kin,
    const z8_face_geom_result_t *g,
    int person,uint32_t fid,uint32_t seq,uint64_t now,int good,int learning,
    uint8_t *out_progress_q8) {
    if (!a) {
        if (out_progress_q8) *out_progress_q8 = 0u;
        return 0;
    }
    uint64_t max_gap  = learning ? UINT64_C(550000) : UINT64_C(320000);
    uint64_t need_us  = learning ? UINT64_C(800000) : UINT64_C(350000);
    uint32_t need_cnt = learning ? 5u : 4u;

    int geom_ok = (g != (const z8_face_geom_result_t *)0 && g->group_id >= 0 &&
                   fid != 0u && seq != 0u && (seq & 1u) == 0u && now != 0u);
    int x = 0, y = 0, w = 0, h = 0, cx2 = 0, cy2 = 0;
    if (geom_ok) {
        x = g->face_lv.x0; y = g->face_lv.y0;
        w = g->face_lv.x1 - x; h = g->face_lv.y1 - y;
        if ((uint32_t)x > 8192u || (uint32_t)y > 8192u ||
            (uint32_t)(w - 48) > 8144u || (uint32_t)(h - 48) > 8144u) {
            geom_ok = 0;
        } else {
            cx2 = 2 * x + w;
            cy2 = 2 * y + h;
        }
    }

    int update_kin = 0;
    int rc = 0;

    /* Gate 1 (live enrollment): Instant fast-pan step velocity detector */
    if (!learning && geom_ok && kin != (en_stable_kin_t *)0 && kin->valid != 0u &&
        a->count > 0u && a->gid == g->group_id && person == a->person) {
        int32_t df = (int32_t)(fid - kin->prev_fid);
        if ((uint32_t)(df - 1) <= 2u) {
            int32_t sdx2 = cx2 - kin->prev_cx2; if (sdx2 < 0) sdx2 = -sdx2;
            int32_t sdy2 = cy2 - kin->prev_cy2; if (sdy2 < 0) sdy2 = -sdy2;
            if (sdx2 > fp_clamp_i32((int32_t)((uint32_t)w / 7u), 16, 28) * (df + 1) ||
                sdy2 > fp_clamp_i32((int32_t)((uint32_t)h / 7u), 16, 26) * (df + 1)) {
                a->count = 0u; a->miss_streak = 0u;
                kin->prev_cx2 = cx2; kin->prev_cy2 = cy2; kin->prev_fid = fid; kin->valid = 1u;
                if (out_progress_q8) *out_progress_q8 = 0u;
                return -1;
            }
        }
    }

    if (!good || !geom_ok) {
        int subj_chg = (g != (const z8_face_geom_result_t *)0 && g->group_id >= 0 &&
                        a->count > 0u && (a->gid != g->group_id || person != a->person));
        if (learning || subj_chg || !now || !a->count || now < a->last ||
            (now - a->last) > max_gap || ++a->miss_streak > 3u) {
            a->count = 0u; a->miss_streak = 0u;
            if (kin) kin->valid = 0u;
        } else if (geom_ok) {
            update_kin = 1;
        }
    } else {
        int drift_fail = 0;
        if (a->count > 0u) {
            int dx = 2 * (x - a->x) + w - a->w; if (dx < 0) dx = -dx;
            int dy = 2 * (y - a->y) + h - a->h; if (dy < 0) dy = -dy;
            int32_t dlim_x = learning ? a->w : (fp_clamp_i32((int32_t)((uint32_t)a->w / 5u), 20, 48) * 8);
            int32_t dlim_y = learning ? a->h : (fp_clamp_i32((int32_t)((uint32_t)a->h / 5u), 20, 40) * 8);
            int mul = learning ? 5 : 9, lo = learning ? 4 : 7, hi = learning ? 6 : 11;
            drift_fail = (dx * 4 > dlim_x || dy * 4 > dlim_y ||
                          w * mul < a->w * lo || w * mul > a->w * hi ||
                          h * mul < a->h * lo || h * mul > a->h * hi);
        }
        if (!a->count || a->gid != g->group_id || person != a->person ||
            now < a->last || (now - a->last) > max_gap || drift_fail) {
            a->start = now; a->x = x; a->y = y; a->w = w; a->h = h;
            a->gid = g->group_id; a->person = person;
            a->count = 1u; a->miss_streak = 0u;
            a->last = now; a->frame = fid; a->seq = seq;
        } else {
            a->miss_streak = 0u;
            if ((int32_t)(fid - a->frame) > 0 && (int32_t)(seq - a->seq) > 0) {
                if (a->count < 255u) a->count++;
                a->last = now; a->frame = fid; a->seq = seq;
            } else if (learning) {
                if (out_progress_q8) *out_progress_q8 = 0u;
                return 0;
            }
        }
        update_kin = 1;
        rc = (a->count >= need_cnt && now >= a->start && (now - a->start) >= need_us) ? 1 : 0;
    }

    if (update_kin && kin) {
        kin->prev_cx2 = cx2; kin->prev_cy2 = cy2; kin->prev_fid = fid; kin->valid = 1u;
    }
    if (out_progress_q8) {
        uint8_t pr = 0u;
        if (rc > 0) {
            pr = 255u;
        } else if (a->count > 0u) {
            uint64_t el64 = (now >= a->start) ? (now - a->start) : 0ULL;
            uint32_t nu32 = (uint32_t)need_us;
            uint32_t pt = (el64 >= need_us) ? 254u : (((uint32_t)el64 * 255u) / nu32);
            uint32_t pc = (a->count >= need_cnt) ? 254u : ((a->count * 255u) / need_cnt);
            uint32_t pv = (pt < pc) ? pt : pc;
            pr = (uint8_t)fp_clamp_i32((int32_t)pv, 16, 254);
        }
        *out_progress_q8 = pr;
    }
    return rc;
}

static PBF_462 int en_stable(en_stable_t *a,const z8_face_geom_result_t *g,
    int person,uint32_t fid,uint32_t seq,uint64_t now,int good,int learning) {
    return en_stable_ex(a, (en_stable_kin_t *)0, g, person, fid, seq, now, good, learning, (uint8_t *)0);
}

static inline int en_epoch(volatile const z8_faceprio_state_t *st,
        const volatile z8_subject_db_t *db, uint32_t seq, uint32_t fid) {
    w_dmb_ishld();
    uint32_t enq=z8_enroll_shared_state()->tap_db_frame;
    uint32_t live=db ? db->frame_id : 0;
    w_dmb_ishld();
    return fid && seq && !(seq&1u) && enq==fid && live==fid && st->l0_tap.seq==seq;
}

static inline void en_verify(uint64_t now, uint32_t frame, uint32_t seq,
        uint32_t generation, int usable, int person) {
    volatile Z8EnrollSharedBlock *sh=z8_enroll_shared_state();
    if (sh->check_result!=1u) return;
    if (now<sh->check_start_us || now-sh->check_start_us>10000000ULL ||
        sh->check_generation!=generation) {sh->check_result=3u;return;}
    if (!usable || !frame || !seq || (int32_t)(frame-sh->check_frame)<=0 ||
        (int32_t)(seq-sh->check_seq)<=0) return;
    sh->check_seq=seq; sh->check_frame=frame;
    if (person>=0 && (uint32_t)person==sh->check_person) sh->check_hits++;
    if (++sh->check_count==5u) sh->check_result=sh->check_hits>=3u ? 2u : 3u;
}

static inline int32_t fp_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

typedef uint64_t __attribute__((may_alias)) fp_u64_a;
typedef uint32_t __attribute__((may_alias)) fp_u32_a;
typedef uint16_t __attribute__((may_alias)) fp_u16_a;

/*
 * Pure-scalar wide 64-bit aligned-load row copy (SCTLR_EL1.A == 1 strict-align safe,
 * ZERO FP, ZERO SIMD, ZERO memcpy call). Handles arbitrary src/dst byte alignments.
 */
static void fp_copy_row_wide(uint8_t *dst, const uint8_t *src, uint32_t len) {
#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    while (len > 0u && (((uintptr_t)src & 7u) != 0u)) {
        *dst++ = *src++;
        len--;
    }
    if (((uintptr_t)dst & 7u) == 0u) {
        while (len >= 8u) {
            *(fp_u64_a *)(void *)dst = *(const fp_u64_a *)(const void *)src;
            dst += 8u;
            src += 8u;
            len -= 8u;
        }
    } else if (((uintptr_t)dst & 3u) == 0u) {
        while (len >= 8u) {
            uint64_t v = *(const fp_u64_a *)(const void *)src;
            *(fp_u32_a *)(void *)(dst + 0u) = (uint32_t)v;
            *(fp_u32_a *)(void *)(dst + 4u) = (uint32_t)(v >> 32);
            dst += 8u;
            src += 8u;
            len -= 8u;
        }
    } else if (((uintptr_t)dst & 1u) == 0u) {
        while (len >= 8u) {
            uint64_t v = *(const fp_u64_a *)(const void *)src;
            *(fp_u16_a *)(void *)(dst + 0u) = (uint16_t)(v);
            *(fp_u16_a *)(void *)(dst + 2u) = (uint16_t)(v >> 16);
            *(fp_u16_a *)(void *)(dst + 4u) = (uint16_t)(v >> 32);
            *(fp_u16_a *)(void *)(dst + 6u) = (uint16_t)(v >> 48);
            dst += 8u;
            src += 8u;
            len -= 8u;
        }
    } else {
        while (len >= 8u) {
            uint64_t v = *(const fp_u64_a *)(const void *)src;
            dst[0] = (uint8_t)(v);
            dst[1] = (uint8_t)(v >> 8);
            dst[2] = (uint8_t)(v >> 16);
            dst[3] = (uint8_t)(v >> 24);
            dst[4] = (uint8_t)(v >> 32);
            dst[5] = (uint8_t)(v >> 40);
            dst[6] = (uint8_t)(v >> 48);
            dst[7] = (uint8_t)(v >> 56);
            dst += 8u;
            src += 8u;
            len -= 8u;
        }
    }
#endif
    while (len > 0u) {
        *dst++ = *src++;
        len--;
    }
}

static inline int fp_lock_budget_expired(uint64_t lock_t0) {
    uint64_t now = w_now_us();
    return (now >= lock_t0 && (now - lock_t0) >= Z8_FP_LOCK_BUDGET_US) ? 1 : 0;
}

/*
 * Shared cached-alias line-by-line NV12 ROI copy core (used by Face Re-ID, BirdNP,
 * AND On-Camera Enrollment!).
 *   - Converts uncached 0x0A... pool addresses to verified cacheable 0x0E... (+0x400000000).
 *   - Issues batched `dc ivac` ONLY for exact 64B cache lines covering ROI Y & UV rows + 1 `dsb sy`.
 *   - Copies rows using strict-align-safe 64-bit wide loads (`fp_copy_row_wide`) when step==1,
 *     or cached stride loads when step>1, with clean uncached volatile fallback if outside 0x0A...
 *   - Enforces the 300 us POOL_MUTEX hold budget before Y and between Y and UV planes.
 */
static FP_R116_SECTION int en_copy_planes(
    const z8_l0_tap_slot_t *tap,
    int32_t                 rx0,
    int32_t                 ry0,
    int32_t                 out_w,
    int32_t                 out_h,
    int32_t                 step,
    uint64_t                lock_t0,
    int                    *budget_aborted_out,
    z8_fp_roi_slot_t       *out_slot, uint8_t *plane_y, uint8_t *plane_uv
) {
    if (fp_lock_budget_expired(lock_t0)) {
        if (budget_aborted_out) *budget_aborted_out = 1;
        return 0;
    }

    int32_t  fw        = (int32_t)tap->width;
    int32_t  fh        = (int32_t)tap->height;
    uint32_t y_stride  = (uint32_t)tap->y_stride;
    uint32_t uv_stride = (uint32_t)tap->uv_stride;
    int32_t  uv_h      = out_h >> 1;
    int32_t  uv_pairs  = out_w >> 1;
    int32_t  max_uv_y  = (fh >> 1) - 1;
    int32_t  max_uv_x  = (fw >> 1) - 1;

    size_t y_plane_bytes  = (size_t)fh * (size_t)y_stride;
    size_t uv_plane_bytes = (size_t)(fh >> 1) * (size_t)uv_stride;
    uintptr_t y_cpu  = fp_resolve_cached_plane((uintptr_t)tap->y_raw,  y_plane_bytes);
    uintptr_t uv_cpu = fp_resolve_cached_plane((uintptr_t)tap->uv_raw, uv_plane_bytes);
    int use_cached = (y_cpu != 0u && uv_cpu != 0u);

    /* r130 Anti-Aliased Box-Filter Downsampling geometry (step >= 2):
     *   - Horizontal taps inside each pixel's [0..step-1] aperture:
     *       step == 2: 2 taps (0, 1)
     *       step == 3: 3 taps (0, 1, 2)
     *       step >= 4: 4 taps (0, step>>2, step>>1, (3*step)>>2)
     *   - Vertical taps: 2 rows (sy0, sy0 + (step>>1)) for all face/bird ROIs (span <= 384 B);
     *     1 row for whole-frame scout thumbnails (span > 384 B) to protect 300 us POOL_MUTEX budget!
     *   - UV plane (step >= 2): 2 horizontal chroma-pair average (0, step>>1) with 0 extra rows! */
    int32_t x_tap1 = (step == 2) ? 1 : ((step == 3) ? 1 : (step >> 2));
    int32_t x_tap2 = (step == 3) ? 2 : (step >> 1);
    int32_t x_tap3 = (step >= 4) ? ((3 * step) >> 2) : x_tap2;
    int32_t x_max_tap = (step <= 1) ? 0 : ((step == 2) ? 1 : ((step == 3) ? 2 : x_tap3));
    int32_t v_off  = (step >= 2) ? (step >> 1) : 0;
    int32_t uv_tap = (step >= 2) ? (step >> 1) : 0;

    int32_t y_last_sx = rx0 + (out_w - 1) * step + x_max_tap;
    if (y_last_sx >= fw) y_last_sx = fw - 1;
    if (y_last_sx < rx0) y_last_sx = rx0;
    size_t y_row_span = (size_t)(y_last_sx - rx0 + 1);
    int use_2d_box = (step >= 2 && (y_row_span <= 384u || (out_w <= 64 && y_row_span <= 640u))) ? 1 : 0;

    int32_t uv_first_b  = (rx0 >> 1) * 2;
    int32_t uv_last_sux = (rx0 >> 1) + (uv_pairs - 1) * step + uv_tap;
    if (uv_last_sux > max_uv_x) uv_last_sux = max_uv_x;
    if (uv_last_sux < (rx0 >> 1)) uv_last_sux = (rx0 >> 1);
    size_t uv_row_span = (size_t)(uv_last_sux * 2 + 2 - uv_first_b);

    if (use_cached) {
        /* Batched dc ivac covering ONLY the exact ROI Y rows (both sy0 & sy1 for 2D box!),
         * followed by 1 dsb sy. UV dc ivac remains deferred until after Y passes budget check. */
        for (int32_t y = 0; y < out_h; ++y) {
            int32_t sy0 = ry0 + y * step;
            if (sy0 >= fh) sy0 = fh - 1;
            fp_dc_ivac_range_nb(y_cpu + (size_t)sy0 * (size_t)y_stride + (size_t)rx0, y_row_span);
            if (use_2d_box) {
                int32_t sy1 = sy0 + v_off;
                if (sy1 >= fh) sy1 = fh - 1;
                if (sy1 != sy0) {
                    fp_dc_ivac_range_nb(y_cpu + (size_t)sy1 * (size_t)y_stride + (size_t)rx0, y_row_span);
                }
            }
        }
        w_dsb_sy();

        /* Copy / box-downsample Y plane from cached VA */
        const uint8_t *y_src = (const uint8_t *)y_cpu;
        if (step == 1 && (rx0 + out_w) <= fw) {
            for (int32_t y = 0; y < out_h; ++y) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
                if (y + 2 < out_h) {
                    int32_t psy = ry0 + y + 2;
                    if (psy < fh) {
                        const uint8_t *prow = y_src + (size_t)psy * (size_t)y_stride + (size_t)rx0;
                        __asm__ volatile("prfm pldl1strm, [%0]" :: "r"(prow));
                        if (out_w > 64) {
                            __asm__ volatile("prfm pldl1strm, [%0]" :: "r"(prow + 64));
                        }
                    }
                }
#endif
                int32_t sy = ry0 + y;
                if (sy >= fh) sy = fh - 1;
                fp_copy_row_wide(plane_y + (size_t)y * (size_t)out_w,
                                 y_src + (size_t)sy * (size_t)y_stride + (size_t)rx0,
                                 (uint32_t)out_w);
            }
        } else if (step == 1) {
            for (int32_t y = 0; y < out_h; ++y) {
                int32_t sy = ry0 + y;
                if (sy >= fh) sy = fh - 1;
                const uint8_t *srow = y_src + (size_t)sy * (size_t)y_stride;
                uint8_t *drow = plane_y + (size_t)y * (size_t)out_w;
                for (int32_t x = 0; x < out_w; ++x) {
                    int32_t sx = rx0 + x;
                    if (sx >= fw) sx = fw - 1;
                    drow[x] = srow[sx];
                }
            }
        } else {
            int fast_x = (rx0 + (out_w - 1) * step + x_max_tap < fw) ? 1 : 0;
            for (int32_t y = 0; y < out_h; ++y) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
                if (y + 2 < out_h) {
                    int32_t psy = ry0 + (y + 2) * step;
                    if (psy < fh) {
                        const uint8_t *prow = y_src + (size_t)psy * (size_t)y_stride + (size_t)rx0;
                        __asm__ volatile("prfm pldl1strm, [%0]" :: "r"(prow));
                        if (y_row_span > 64u) {
                            __asm__ volatile("prfm pldl1strm, [%0]" :: "r"(prow + 64));
                        }
                        if (y_row_span > 128u) {
                            __asm__ volatile("prfm pldl1strm, [%0]" :: "r"(prow + 128));
                        }
                    }
                }
#endif
                int32_t sy0 = ry0 + y * step;
                if (sy0 >= fh) sy0 = fh - 1;
                int32_t sy1 = use_2d_box ? (sy0 + v_off) : sy0;
                if (sy1 >= fh) sy1 = fh - 1;
                const uint8_t *r0 = y_src + (size_t)sy0 * (size_t)y_stride;
                const uint8_t *r1 = y_src + (size_t)sy1 * (size_t)y_stride;
                uint8_t *drow = plane_y + (size_t)y * (size_t)out_w;
                if (fast_x) {
                    int32_t sx = rx0;
                    if (step == 2) {
                        if (use_2d_box) {
                            for (int32_t x = 0; x < out_w; ++x, sx += 2) {
                                uint32_t s = (uint32_t)r0[sx] + (uint32_t)r0[sx + 1]
                                           + (uint32_t)r1[sx] + (uint32_t)r1[sx + 1];
                                drow[x] = (uint8_t)((s + 2u) >> 2);
                            }
                        } else {
                            for (int32_t x = 0; x < out_w; ++x, sx += 2) {
                                drow[x] = (uint8_t)(((uint32_t)r0[sx] + (uint32_t)r0[sx + 1] + 1u) >> 1);
                            }
                        }
                    } else if (step == 3) {
                        if (use_2d_box) {
                            for (int32_t x = 0; x < out_w; ++x, sx += 3) {
                                uint32_t s = (uint32_t)r0[sx] + (uint32_t)r0[sx + 1] + (uint32_t)r0[sx + 2]
                                           + (uint32_t)r1[sx] + (uint32_t)r1[sx + 1] + (uint32_t)r1[sx + 2];
                                drow[x] = (uint8_t)((s * 10923u + 32768u) >> 16);
                            }
                        } else {
                            for (int32_t x = 0; x < out_w; ++x, sx += 3) {
                                uint32_t s = (uint32_t)r0[sx] + (uint32_t)r0[sx + 1] + (uint32_t)r0[sx + 2];
                                drow[x] = (uint8_t)((s * 21846u + 32768u) >> 16);
                            }
                        }
                    } else {
                        if (use_2d_box) {
                            for (int32_t x = 0; x < out_w; ++x, sx += step) {
                                uint32_t s = (uint32_t)r0[sx] + (uint32_t)r0[sx + x_tap1]
                                           + (uint32_t)r0[sx + x_tap2] + (uint32_t)r0[sx + x_tap3]
                                           + (uint32_t)r1[sx] + (uint32_t)r1[sx + x_tap1]
                                           + (uint32_t)r1[sx + x_tap2] + (uint32_t)r1[sx + x_tap3];
                                drow[x] = (uint8_t)((s + 4u) >> 3);
                            }
                        } else {
                            for (int32_t x = 0; x < out_w; ++x, sx += step) {
                                uint32_t s = (uint32_t)r0[sx] + (uint32_t)r0[sx + x_tap1]
                                           + (uint32_t)r0[sx + x_tap2] + (uint32_t)r0[sx + x_tap3];
                                drow[x] = (uint8_t)((s + 2u) >> 2);
                            }
                        }
                    }
                } else {
                    for (int32_t x = 0; x < out_w; ++x) {
                        int32_t sx0 = rx0 + x * step;
                        int32_t sx1 = sx0 + x_tap1;
                        if (sx0 >= fw) sx0 = fw - 1;
                        if (sx1 >= fw) sx1 = fw - 1;
                        if (step == 2) {
                            if (use_2d_box) {
                                uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1]
                                           + (uint32_t)r1[sx0] + (uint32_t)r1[sx1];
                                drow[x] = (uint8_t)((s + 2u) >> 2);
                            } else {
                                drow[x] = (uint8_t)(((uint32_t)r0[sx0] + (uint32_t)r0[sx1] + 1u) >> 1);
                            }
                        } else if (step == 3) {
                            int32_t sx2 = rx0 + x * step + 2;
                            if (sx2 >= fw) sx2 = fw - 1;
                            if (use_2d_box) {
                                uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r0[sx2]
                                           + (uint32_t)r1[sx0] + (uint32_t)r1[sx1] + (uint32_t)r1[sx2];
                                drow[x] = (uint8_t)((s * 10923u + 32768u) >> 16);
                            } else {
                                uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r0[sx2];
                                drow[x] = (uint8_t)((s * 21846u + 32768u) >> 16);
                            }
                        } else {
                            int32_t sx2 = rx0 + x * step + x_tap2;
                            int32_t sx3 = rx0 + x * step + x_tap3;
                            if (sx2 >= fw) sx2 = fw - 1;
                            if (sx3 >= fw) sx3 = fw - 1;
                            if (use_2d_box) {
                                uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r0[sx2] + (uint32_t)r0[sx3]
                                           + (uint32_t)r1[sx0] + (uint32_t)r1[sx1] + (uint32_t)r1[sx2] + (uint32_t)r1[sx3];
                                drow[x] = (uint8_t)((s + 4u) >> 3);
                            } else {
                                uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r0[sx2] + (uint32_t)r0[sx3];
                                drow[x] = (uint8_t)((s + 2u) >> 2);
                            }
                        }
                    }
                }
            }
        }

        if (fp_lock_budget_expired(lock_t0)) {
            if (budget_aborted_out) *budget_aborted_out = 1;
            return 0;
        }

        /* r129: Batched UV dc ivac deferred until Y passed budget check */
        for (int32_t uy = 0; uy < uv_h; ++uy) {
            int32_t suy = (ry0 >> 1) + uy * step;
            if (suy > max_uv_y) suy = max_uv_y;
            fp_dc_ivac_range_nb(uv_cpu + (size_t)suy * (size_t)uv_stride + (size_t)uv_first_b, uv_row_span);
        }
        w_dsb_sy();

        /* Copy / 2-tap horizontal box-downsample UV plane from cached VA */
        const uint8_t *uv_src = (const uint8_t *)uv_cpu;
        if (step == 1 && ((rx0 >> 1) + uv_pairs) <= (fw >> 1)) {
            for (int32_t uy = 0; uy < uv_h; ++uy) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
                if (uy + 2 < uv_h) {
                    int32_t psuy = (ry0 >> 1) + uy + 2;
                    if (psuy <= max_uv_y) {
                        const uint8_t *prow = uv_src + (size_t)psuy * (size_t)uv_stride + (size_t)uv_first_b;
                        __asm__ volatile("prfm pldl1strm, [%0]" :: "r"(prow));
                    }
                }
#endif
                int32_t suy = (ry0 >> 1) + uy;
                if (suy > max_uv_y) suy = max_uv_y;
                fp_copy_row_wide(plane_uv + (size_t)uy * (size_t)out_w,
                                 uv_src + (size_t)suy * (size_t)uv_stride + (size_t)uv_first_b,
                                 (uint32_t)out_w);
            }
        } else if (step == 1) {
            for (int32_t uy = 0; uy < uv_h; ++uy) {
                int32_t suy = (ry0 >> 1) + uy;
                if (suy > max_uv_y) suy = max_uv_y;
                const uint8_t *srow = uv_src + (size_t)suy * (size_t)uv_stride;
                uint8_t *drow = plane_uv + (size_t)uy * (size_t)out_w;
                for (int32_t ux = 0; ux < uv_pairs; ++ux) {
                    int32_t sux = (rx0 >> 1) + ux;
                    if (sux > max_uv_x) sux = max_uv_x;
                    drow[ux * 2]     = srow[sux * 2];
                    drow[ux * 2 + 1] = srow[sux * 2 + 1];
                }
            }
        } else {
            int fast_ux = ((rx0 >> 1) + (uv_pairs - 1) * step + uv_tap <= max_uv_x) ? 1 : 0;
            for (int32_t uy = 0; uy < uv_h; ++uy) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
                if (uy + 2 < uv_h) {
                    int32_t psuy = (ry0 >> 1) + (uy + 2) * step;
                    if (psuy <= max_uv_y) {
                        const uint8_t *prow = uv_src + (size_t)psuy * (size_t)uv_stride + (size_t)uv_first_b;
                        __asm__ volatile("prfm pldl1strm, [%0]" :: "r"(prow));
                        if (uv_row_span > 64u) {
                            __asm__ volatile("prfm pldl1strm, [%0]" :: "r"(prow + 64));
                        }
                    }
                }
#endif
                int32_t suy = (ry0 >> 1) + uy * step;
                if (suy > max_uv_y) suy = max_uv_y;
                const uint8_t *srow = uv_src + (size_t)suy * (size_t)uv_stride;
                uint8_t *drow = plane_uv + (size_t)uy * (size_t)out_w;
                if (fast_ux) {
                    int32_t sux = (rx0 >> 1);
                    for (int32_t ux = 0; ux < uv_pairs; ++ux, sux += step) {
                        int32_t sux1 = sux + uv_tap;
                        drow[ux * 2]     = (uint8_t)(((uint32_t)srow[sux * 2]     + (uint32_t)srow[sux1 * 2]     + 1u) >> 1);
                        drow[ux * 2 + 1] = (uint8_t)(((uint32_t)srow[sux * 2 + 1] + (uint32_t)srow[sux1 * 2 + 1] + 1u) >> 1);
                    }
                } else {
                    for (int32_t ux = 0; ux < uv_pairs; ++ux) {
                        int32_t sux0 = (rx0 >> 1) + ux * step;
                        int32_t sux1 = sux0 + uv_tap;
                        if (sux0 > max_uv_x) sux0 = max_uv_x;
                        if (sux1 > max_uv_x) sux1 = max_uv_x;
                        drow[ux * 2]     = (uint8_t)(((uint32_t)srow[sux0 * 2]     + (uint32_t)srow[sux1 * 2]     + 1u) >> 1);
                        drow[ux * 2 + 1] = (uint8_t)(((uint32_t)srow[sux0 * 2 + 1] + (uint32_t)srow[sux1 * 2 + 1] + 1u) >> 1);
                    }
                }
            }
        }
    } else {
        /* Safe uncached fallback (bit-identical box-filter math to cached path!) */
        w_dsb_sy();
        const volatile uint8_t *y_src  = (const volatile uint8_t *)(uintptr_t)tap->y_raw;
        const volatile uint8_t *uv_src = (const volatile uint8_t *)(uintptr_t)tap->uv_raw;

        for (int32_t y = 0; y < out_h; ++y) {
            int32_t sy0 = ry0 + y * step;
            if (sy0 >= fh) sy0 = fh - 1;
            int32_t sy1 = use_2d_box ? (sy0 + v_off) : sy0;
            if (sy1 >= fh) sy1 = fh - 1;
            const volatile uint8_t *r0 = y_src + (size_t)sy0 * (size_t)y_stride;
            const volatile uint8_t *r1 = y_src + (size_t)sy1 * (size_t)y_stride;
            uint8_t *drow = plane_y + (size_t)y * (size_t)out_w;
            for (int32_t x = 0; x < out_w; ++x) {
                int32_t sx0 = rx0 + x * step;
                if (sx0 >= fw) sx0 = fw - 1;
                if (step == 1) {
                    drow[x] = r0[sx0];
                } else if (step == 2) {
                    int32_t sx1 = rx0 + x * step + 1;
                    if (sx1 >= fw) sx1 = fw - 1;
                    if (use_2d_box) {
                        uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r1[sx0] + (uint32_t)r1[sx1];
                        drow[x] = (uint8_t)((s + 2u) >> 2);
                    } else {
                        drow[x] = (uint8_t)(((uint32_t)r0[sx0] + (uint32_t)r0[sx1] + 1u) >> 1);
                    }
                } else if (step == 3) {
                    int32_t sx1 = rx0 + x * step + 1; if (sx1 >= fw) sx1 = fw - 1;
                    int32_t sx2 = rx0 + x * step + 2; if (sx2 >= fw) sx2 = fw - 1;
                    if (use_2d_box) {
                        uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r0[sx2]
                                   + (uint32_t)r1[sx0] + (uint32_t)r1[sx1] + (uint32_t)r1[sx2];
                        drow[x] = (uint8_t)((s * 10923u + 32768u) >> 16);
                    } else {
                        uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r0[sx2];
                        drow[x] = (uint8_t)((s * 21846u + 32768u) >> 16);
                    }
                } else {
                    int32_t sx1 = rx0 + x * step + x_tap1; if (sx1 >= fw) sx1 = fw - 1;
                    int32_t sx2 = rx0 + x * step + x_tap2; if (sx2 >= fw) sx2 = fw - 1;
                    int32_t sx3 = rx0 + x * step + x_tap3; if (sx3 >= fw) sx3 = fw - 1;
                    if (use_2d_box) {
                        uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r0[sx2] + (uint32_t)r0[sx3]
                                   + (uint32_t)r1[sx0] + (uint32_t)r1[sx1] + (uint32_t)r1[sx2] + (uint32_t)r1[sx3];
                        drow[x] = (uint8_t)((s + 4u) >> 3);
                    } else {
                        uint32_t s = (uint32_t)r0[sx0] + (uint32_t)r0[sx1] + (uint32_t)r0[sx2] + (uint32_t)r0[sx3];
                        drow[x] = (uint8_t)((s + 2u) >> 2);
                    }
                }
            }
            if ((y & 15) == 15 && fp_lock_budget_expired(lock_t0)) {
                if (budget_aborted_out) *budget_aborted_out = 1;
                return 0;
            }
        }

        if (fp_lock_budget_expired(lock_t0)) {
            if (budget_aborted_out) *budget_aborted_out = 1;
            return 0;
        }

        for (int32_t uy = 0; uy < uv_h; ++uy) {
            int32_t suy = (ry0 >> 1) + uy * step;
            if (suy > max_uv_y) suy = max_uv_y;
            const volatile uint8_t *srow = uv_src + (size_t)suy * (size_t)uv_stride;
            uint8_t *drow = plane_uv + (size_t)uy * (size_t)out_w;
            for (int32_t ux = 0; ux < uv_pairs; ++ux) {
                int32_t sux0 = (rx0 >> 1) + ux * step;
                if (sux0 > max_uv_x) sux0 = max_uv_x;
                if (step == 1) {
                    drow[ux * 2]     = srow[sux0 * 2];
                    drow[ux * 2 + 1] = srow[sux0 * 2 + 1];
                } else {
                    int32_t sux1 = sux0 + uv_tap;
                    if (sux1 > max_uv_x) sux1 = max_uv_x;
                    drow[ux * 2]     = (uint8_t)(((uint32_t)srow[sux0 * 2]     + (uint32_t)srow[sux1 * 2]     + 1u) >> 1);
                    drow[ux * 2 + 1] = (uint8_t)(((uint32_t)srow[sux0 * 2 + 1] + (uint32_t)srow[sux1 * 2 + 1] + 1u) >> 1);
                }
            }
            if ((uy & 15) == 15 && (uy + 1) < uv_h && fp_lock_budget_expired(lock_t0)) {
                if (budget_aborted_out) *budget_aborted_out = 1;
                return 0;
            }
        }
    }

    out_slot->roi_w    = (uint16_t)out_w;
    out_slot->roi_h    = (uint16_t)out_h;
    out_slot->roi_rx0  = rx0;
    out_slot->roi_ry0  = ry0;
    out_slot->roi_step = step;
    out_slot->rot_mode = 0u;
    return 1;
}
static FP_R116_SECTION int fp_copy_nv12_roi_planes_locked(
    const z8_l0_tap_slot_t *tap,
    int32_t                 rx0,
    int32_t                 ry0,
    int32_t                 out_w,
    int32_t                 out_h,
    int32_t                 step,
    uint64_t                lock_t0,
    int                    *budget_aborted_out,
    z8_fp_roi_slot_t       *out_slot
) {
    return en_copy_planes(tap,rx0,ry0,out_w,out_h,step,lock_t0,budget_aborted_out,
                          out_slot,out_slot->y_buf,out_slot->uv_buf);
}
#if defined(Z8_ENROLL_DETAIL)
/* Capture at most 192x192 using the normal pool lock and cache maintenance.
 * Alignment and filtering run on CPU-owned pixels after unlocking. */
static FP_ENROLL_SECTION int en_detail(z8_fp_worker_ctx_t *ctx,const z8_l0_tap_slot_t *tap,
        const z8_face_crop_req_t *box,uint64_t t0,int *aborted,z8_fp_roi_slot_t *out) {
    int w=box->x1-box->x0,h=box->y1-box->y0;
    if (w<16 || h<16 || box->x0<0 || box->y0<0 ||
        box->x1>tap->width || box->y1>tap->height || (tap->width|tap->height)&1) return 0;
    int side=(w>h?w:h);
    int step=side<=128?1:2;
    if (side<68 || side>256 || (side>128 && side<172)) return 0;
    int n=(side*3/2/step+3)&~3;
    if (n>192 || n*step>tap->width || n*step>tap->height) return 0;
    int x=fp_clamp_i32((box->x0+box->x1-n*step)/2,0,tap->width-n*step)&~1;
    int y=fp_clamp_i32((box->y0+box->y1-n*step)/2,0,tap->height-n*step)&~1;
    if (!en_copy_planes(tap,x,y,n,n,step,t0,aborted,out,ctx->detail_y,ctx->detail_uv)) return -1;
    int d=2*step;
    out->roi_w=out->roi_h=(uint16_t)(n/2);out->roi_step=d;
    z8_face_crop_req_t *r=&out->local_req;
    r->x0=(box->x0-x)/d;r->y0=(box->y0-y)/d;
    r->x1=(box->x1-x+d-1)/d;r->y1=(box->y1-y+d-1)/d;
    r->has_eyes=box->has_eyes;
    r->leye_x=r->leye_y=r->reye_x=r->reye_y=0;
    if (box->has_eyes) {
        r->leye_x=(box->leye_x-x)/d;r->leye_y=(box->leye_y-y)/d;
        r->reye_x=(box->reye_x-x)/d;r->reye_y=(box->reye_y-y)/d;
    }
    return n;
}

static FP_ENROLL_SECTION void en_reduce(const uint8_t *src,uint8_t *dst,int n,int ch) {
    int m=n/2;
    for(int y=0;y<m/ch;y++)for(int x=0;x<m;x++){
        const uint8_t *p=src+2*y*n+(x/ch)*2*ch+x%ch;
        dst[y*m+x]=(uint8_t)((p[0]+p[ch]+p[n]+p[n+ch]+2)/4);
    }
}
#endif


/*
 * Copy a bounded <= max_dim NV12 ROI around one face bbox via cached-alias dc ivac + wide loads.
 * r105 optimization: for close-up faces (max_raw > 96, where strided step >= 2 is already active),
 * capping eff_max to 64 slashes strided row count & cache-line invalidations by ~40% so POOL_MUTEX
 * hold time stays well below 100 us (eliminating close-up lock-budget aborts on real Z8!).
 */
/* r130 Unified Enrollment & Recognition ROI resolution curve:
 *   - max_raw <= 96  (face <= 64 px)  : step=1 full native up to 96x96 (zero aliasing!)
 *   - 97..160        (face 65..106 px): eff_max=80 -> step=2, out=50..80 (face 33..53 px!)
 *   - 161..216       (face 107..144px): eff_max=72 -> step=3, out=54..72 (face 36..48 px!)
 *   - > 216          (close portrait) : eff_max=64 -> step>=4, out=44..64 (face 30..43 px!)
 * Eliminates the r125 48px close-up collapse (~25px face!) & matches enrollment 1:1! */
static inline int32_t fp_unified_roi_eff_max(int32_t max_raw, int32_t max_dim) {
    int32_t eff = max_dim;
    if (eff <= 0 || eff > (int32_t)Z8_FP_ROI_MAX_DIM) {
        eff = (int32_t)Z8_FP_ROI_MAX_DIM;
    }
    if (max_raw > 216 && eff > 64) {
        eff = 64;
    } else if (max_raw > 160 && eff > 72) {
        eff = 72;
    } else if (max_raw > 96 && eff > 80) {
        eff = 80;
    }
    return eff;
}

static FP_R116_SECTION int fp_copy_face_roi_nv12_locked_max(
    const z8_l0_tap_slot_t   *tap,
    const z8_face_crop_req_t *full_req,
    int32_t                   max_dim,
    uint64_t                  lock_t0,
    int                      *budget_aborted_out,
    z8_fp_roi_slot_t         *out_slot
) {
    int32_t fw = (int32_t)tap->width;
    int32_t fh = (int32_t)tap->height;
    int32_t bw = full_req->x1 - full_req->x0;
    int32_t bh = full_req->y1 - full_req->y0;
    if (bw < 4 || bh < 4 || fw < 16 || fh < 16) {
        return 0;
    }

    /* Expand face bbox by ~1.5x (margin covers +20% crop + up to 45 deg roll rotation) */
    int32_t side = (bw > bh) ? bw : bh;
    int32_t half = (side * 3 + 3) / 4;
    if (half < 16) half = 16;

    int32_t cx = (full_req->x0 + full_req->x1) / 2;
    int32_t cy = (full_req->y0 + full_req->y1) / 2;

    int32_t rx0 = fp_clamp_i32(cx - half, 0, fw - 4) & ~1;
    int32_t ry0 = fp_clamp_i32(cy - half, 0, fh - 4) & ~1;
    int32_t rx1 = (fp_clamp_i32(cx + half, rx0 + 4, fw) + 1) & ~1;
    int32_t ry1 = (fp_clamp_i32(cy + half, ry0 + 4, fh) + 1) & ~1;
    if (rx1 > fw) rx1 = fw & ~1;
    if (ry1 > fh) ry1 = fh & ~1;

    int32_t raw_w = rx1 - rx0;
    int32_t raw_h = ry1 - ry0;
    if (raw_w < 4 || raw_h < 4) {
        return 0;
    }

    int32_t max_raw = (raw_w > raw_h) ? raw_w : raw_h;
    int32_t eff_max = fp_unified_roi_eff_max(max_raw, max_dim);

    /* Integer decimation step >= 1 so output width & height are strictly <= eff_max and even */
    int32_t step = 1;
    while (((max_raw + step - 1) / step) > eff_max) {
        step++;
    }

    int32_t out_w = (raw_w / step) & ~1;
    int32_t out_h = (raw_h / step) & ~1;
    if (out_w > eff_max) out_w = eff_max;
    if (out_h > eff_max) out_h = eff_max;
    if (out_w < 4 || out_h < 4) {
        return 0;
    }

    if (!fp_copy_nv12_roi_planes_locked(tap, rx0, ry0, out_w, out_h, step,
                                        lock_t0, budget_aborted_out, out_slot)) {
        return 0;
    }

    /* Remap face bbox & optional eyes into ROI-local coordinates [0..out_w, 0..out_h] */
    out_slot->local_req.x0 = fp_clamp_i32((full_req->x0 - rx0) / step, 0, out_w - 1);
    out_slot->local_req.y0 = fp_clamp_i32((full_req->y0 - ry0) / step, 0, out_h - 1);
    out_slot->local_req.x1 = fp_clamp_i32((full_req->x1 - rx0 + step - 1) / step,
                                          out_slot->local_req.x0 + 4, out_w);
    out_slot->local_req.y1 = fp_clamp_i32((full_req->y1 - ry0 + step - 1) / step,
                                          out_slot->local_req.y0 + 4, out_h);
    out_slot->local_req.has_eyes = full_req->has_eyes;
    if (full_req->has_eyes) {
        out_slot->local_req.leye_x = (full_req->leye_x - rx0) / step;
        out_slot->local_req.leye_y = (full_req->leye_y - ry0) / step;
        out_slot->local_req.reye_x = (full_req->reye_x - rx0) / step;
        out_slot->local_req.reye_y = (full_req->reye_y - ry0) / step;
    } else {
        out_slot->local_req.leye_x = 0;
        out_slot->local_req.leye_y = 0;
        out_slot->local_req.reye_x = 0;
        out_slot->local_req.reye_y = 0;
    }
    return 1;
}

static int fp_copy_face_roi_nv12_locked(
    const z8_l0_tap_slot_t   *tap,
    const z8_face_crop_req_t *full_req,
    uint64_t                  lock_t0,
    int                      *budget_aborted_out,
    z8_fp_roi_slot_t         *out_slot
) {
    return fp_copy_face_roi_nv12_locked_max(
        tap, full_req, (int32_t)Z8_FP_ROI_MAX_DIM, lock_t0, budget_aborted_out, out_slot
    );
}

static int fp_copy_bird_roi_nv12_locked_wh(
    const z8_l0_tap_slot_t *tap,
    const z8_rect_i32_t    *bird_lv,
    int32_t                 expand_q8,
    int32_t                 target_w,
    int32_t                 target_h,
    uint64_t                lock_t0,
    int                    *budget_aborted_out,
    z8_fp_roi_slot_t       *out_slot
) {
    int32_t fw = (int32_t)tap->width;
    int32_t fh = (int32_t)tap->height;
    int32_t bw = bird_lv->x1 - bird_lv->x0;
    int32_t bh = bird_lv->y1 - bird_lv->y0;
    if (bw < 2 || bh < 2 || fw < 16 || fh < 16) {
        return 0;
    }
    if (expand_q8 < 256) expand_q8 = 422;
    if (target_w < 16 || target_w > (int32_t)Z8_FP_ROI_MAX_DIM) target_w = (int32_t)Z8_FP_ROI_MAX_DIM;
    if (target_h < 16 || target_h > (int32_t)Z8_FP_ROI_MAX_DIM) target_h = (int32_t)Z8_FP_ROI_MAX_DIM;

    int32_t ch_from_h = (bh * expand_q8 + 255) >> 8;
    int32_t ch_from_w = (int32_t)((((int64_t)bw * (int64_t)expand_q8 * (int64_t)target_h) / (int64_t)target_w + 255LL) >> 8);
    int32_t crop_h    = (ch_from_h > ch_from_w) ? ch_from_h : ch_from_w;
    if (crop_h < 16) crop_h = 16;
    int32_t crop_w    = (int32_t)(((int64_t)crop_h * (int64_t)target_w + (int64_t)(target_h >> 1)) / (int64_t)target_h);

    int32_t cx = (bird_lv->x0 + bird_lv->x1) >> 1;
    int32_t cy = (bird_lv->y0 + bird_lv->y1) >> 1;
    int32_t half_w = (crop_w >> 1) + 4;
    int32_t half_h = (crop_h >> 1) + 4;

    int32_t rx0 = fp_clamp_i32(cx - half_w, 0, fw - 4) & ~1;
    int32_t ry0 = fp_clamp_i32(cy - half_h, 0, fh - 4) & ~1;
    int32_t rx1 = (fp_clamp_i32(cx + half_w, rx0 + 4, fw) + 1) & ~1;
    int32_t ry1 = (fp_clamp_i32(cy + half_h, ry0 + 4, fh) + 1) & ~1;
    if (rx1 > fw) rx1 = fw & ~1;
    if (ry1 > fh) ry1 = fh & ~1;

    int32_t raw_w = rx1 - rx0;
    int32_t raw_h = ry1 - ry0;
    if (raw_w < 4 || raw_h < 4) {
        return 0;
    }

    /* Strictly cap bird ROI copy via r130 unified curve: full native 96x96 for small/distant birds
     * (max_raw <= 96, fast contiguous copy), bounded strided copy (64..80) for close-up birds so
     * POOL_MUTEX hold stays well below 300 us (zero lock-budget aborts!). */
    int32_t max_raw = (raw_w > raw_h) ? raw_w : raw_h;
    int32_t eff_w = fp_unified_roi_eff_max(max_raw, target_w);
    int32_t eff_h = fp_unified_roi_eff_max(max_raw, target_h);

    int32_t step = 1;
    while (((raw_w + step - 1) / step) > eff_w ||
           ((raw_h + step - 1) / step) > eff_h) {
        step++;
    }

    int32_t out_w = (raw_w / step) & ~1;
    int32_t out_h = (raw_h / step) & ~1;
    if (out_w > eff_w) out_w = eff_w;
    if (out_h > eff_h) out_h = eff_h;
    if (out_w < 4 || out_h < 4) {
        return 0;
    }

    if (!fp_copy_nv12_roi_planes_locked(tap, rx0, ry0, out_w, out_h, step,
                                        lock_t0, budget_aborted_out, out_slot)) {
        return 0;
    }

    out_slot->local_req.x0 = fp_clamp_i32((bird_lv->x0 - rx0) / step, 0, out_w - 2);
    out_slot->local_req.y0 = fp_clamp_i32((bird_lv->y0 - ry0) / step, 0, out_h - 2);
    out_slot->local_req.x1 = fp_clamp_i32((bird_lv->x1 - rx0 + step - 1) / step,
                                          out_slot->local_req.x0 + 2, out_w);
    out_slot->local_req.y1 = fp_clamp_i32((bird_lv->y1 - ry0 + step - 1) / step,
                                          out_slot->local_req.y0 + 2, out_h);
    out_slot->local_req.has_eyes = 0;
    out_slot->local_req.leye_x = out_slot->local_req.leye_y = 0;
    out_slot->local_req.reye_x = out_slot->local_req.reye_y = 0;
    return 1;
}

#ifdef Z8_FACEPRIO_HOST_TEST
static int fp_copy_bird_roi_nv12_locked(
    const z8_l0_tap_slot_t *tap,
    const z8_rect_i32_t    *bird_lv,
    int32_t                 expand_q8,
    uint64_t                lock_t0,
    int                    *budget_aborted_out,
    z8_fp_roi_slot_t       *out_slot
) {
    return fp_copy_bird_roi_nv12_locked_wh(
        tap, bird_lv, expand_q8,
        (int32_t)Z8_BIRDNP_IN_W, (int32_t)Z8_BIRDNP_IN_H,
        lock_t0, budget_aborted_out, out_slot
    );
}

int z8_fp_test_copy_face_roi(
    const z8_l0_tap_slot_t   *tap,
    const z8_face_crop_req_t *full_req,
    uint64_t                  lock_t0,
    int                      *budget_aborted_out,
    z8_fp_roi_slot_t         *out_slot
) {
    return fp_copy_face_roi_nv12_locked(tap, full_req, lock_t0, budget_aborted_out, out_slot);
}

int z8_fp_test_copy_bird_roi(
    const z8_l0_tap_slot_t *tap,
    const z8_rect_i32_t    *bird_lv,
    int32_t                 expand_q8,
    uint64_t                lock_t0,
    int                    *budget_aborted_out,
    z8_fp_roi_slot_t       *out_slot
) {
    return fp_copy_bird_roi_nv12_locked(tap, bird_lv, expand_q8, lock_t0, budget_aborted_out, out_slot);
}
#endif

static void fp_record_lock_hold(
    volatile z8_faceprio_state_t *st,
    z8_fp_worker_ctx_t           *ctx,
    uint64_t                      lock_t0,
    uint64_t                      lock_t1,
    int                           budget_aborted
) {
    uint32_t held_us = (lock_t1 >= lock_t0) ? (uint32_t)(lock_t1 - lock_t0) : 0u;
    if (held_us > st->reserved[Z8_FP_RES_LOCK_HOLD_MAX_US]) {
        st->reserved[Z8_FP_RES_LOCK_HOLD_MAX_US] = held_us;
    }
    ctx->lock_hold_sum_us += (uint64_t)held_us;
    ctx->lock_hold_count++;
    st->reserved[Z8_FP_RES_LOCK_HOLD_AVG_US] =
        (uint32_t)(ctx->lock_hold_sum_us / ctx->lock_hold_count);
    if (budget_aborted) {
        st->reserved[Z8_FP_RES_LOCK_BUDGET_ABORTS]++;
    }
}

static inline int fp_subj_detect_allows_face(void) {
    uint32_t is_video = (w_read_photo_video_mode() != 0u) ? 1u : 0u;
    uint32_t sd = w_read_subj_detect_mode(is_video);
    return (sd == 1u /* Auto */ || sd == 2u /* People */) ? 1 : 0;
}

static inline uint32_t w_read_reset_epoch(void) {
    volatile z8_nf_ctrl_view_t *ctrl = w_nf_ctrl();
    if (!ctrl || ctrl->magic != Z8_NF_CTRL_MAGIC) {
        return 0u;
    }
    return __atomic_load_n(&ctrl->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE);
}

static inline int w_fp_nf_enabled(volatile const z8_faceprio_state_t *st, int require_faceprio) {
    if (!st || st->magic != Z8_FACEPRIO_STATE_MAGIC) return 0;
    if (require_faceprio && st->mode != Z8_FP_MODE_REID) return 0;
    if ((st->flags & Z8_FP_FLAG_STANDALONE_NO_NF) != 0u) return 1;
    volatile z8_nf_ctrl_view_t *ctrl = w_nf_ctrl();
    if (!ctrl || ctrl->magic != Z8_NF_CTRL_MAGIC || ctrl->safe_bypass != 0u) return 0;
    uint32_t em = __atomic_load_n(&ctrl->enabled_mask, __ATOMIC_ACQUIRE);
    if (require_faceprio) {
        return ((em & Z8_NF_MOD_FACEPRIO) != 0u) ? 1 : 0;
    }
    return ((em & (Z8_NF_MOD_FACEPRIO | Z8_NF_MOD_AF_B1)) != 0u) ? 1 : 0;
}

static FP_R116_SECTION void fp_clear_dv_mbox(volatile z8_fp_dv_mbox_t *dv) {
    if (!dv) return;
    if (dv->magic == Z8_FP_DV_MBOX_MAGIC || dv->active != 0u) {
        uint32_t ep = w_read_reset_epoch();
        uint32_t s = __atomic_load_n(&dv->seq, __ATOMIC_RELAXED);
        __atomic_store_n(&dv->seq, (s + 1u) | 1u, __ATOMIC_RELEASE);
        w_dmb_ishst();
        dv->active      = 0u;
        dv->person_idx  = -1;
        dv->prio_rank   = 255u;
        dv->miss_streak = 0u;
        dv->vx_q2       = 0;
        dv->vy_q2       = 0;
        dv->birth_epoch = ep;
        w_dmb_ishst();
        __atomic_store_n(&dv->seq, (s + 2u) & ~1u, __ATOMIC_RELEASE);
    }
}

static FP_R116_SECTION void fp_set_dv_miss_streak(
    volatile z8_fp_dv_mbox_t *dv,
    uint8_t                   miss_streak,
    uint32_t                  birth_epoch
) {
    if (!dv) return;
    uint32_t s = __atomic_load_n(&dv->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&dv->seq, (s + 1u) | 1u, __ATOMIC_RELEASE);
    w_dmb_ishst();
    dv->miss_streak = miss_streak;
    dv->birth_epoch = birth_epoch;
    w_dmb_ishst();
    __atomic_store_n(&dv->seq, (s + 2u) & ~1u, __ATOMIC_RELEASE);
}

static FP_463_LC void fp_cand_cache_clear(fp_463_tail_t *t) {
    if (!t) return;
    for (uint32_t i = 0u; i < Z8_FP_MAX_ROIS_PER_TICK; ++i) {
        t->cand_cache[i].valid = 0u;
        t->cand_cache[i].gid   = -1;
    }
    t->cand_cache_clear_gen++;
}

static FP_P0_REID_SEC void fp_p0_reid_clear_mbox(uint32_t tick_epoch) {
    volatile Z8FaceP0ReidMbox *mb = w_p0_reid_mbox();
    if (!mb || z8_p0_ldar_u32(&mb->magic) != Z8_P0_REID_MBOX_MAGIC) return;
    uint32_t s = z8_p0_ldar_u32(&mb->dec_seq);
    z8_p0_stlr_u32(&mb->dec_seq, (s + 1u) | 1u);
    z8_p0_dmb_ishst();
    mb->out.active_gid          = -1;
    mb->out.active_person       = -1;
    mb->out.boost_gids[0]       = -1;
    mb->out.boost_gids[1]       = -1;
    mb->out.active_avg_sim_q15  = P0_REID_SIM_INVALID;
    mb->out.challenger_avg_q15  = P0_REID_SIM_INVALID;
    mb->out.out_flags           = 0u;
    mb->out.state               = (uint8_t)P0_STATE_UNLOCKED;
    mb->out.blue_box_authorized = 0u;
    mb->out.active_prio_rank    = P0_REID_RANK_NONE;
    mb->active_gen_valid        = 0u;
    mb->birth_epoch             = tick_epoch;
    z8_p0_dmb_ishst();
    z8_p0_stlr_u32(&mb->dec_seq, (s + 2u) & ~1u);
}

#ifdef Z8_FACEPRIO_HOST_TEST
static int fp_test_recording;
#endif
static inline int fp_movie_preview(void) {
#ifdef Z8_FACEPRIO_HOST_TEST
    return w_read_photo_video_mode() == 1u && !fp_test_recording;
#else
    return w_read_photo_video_mode() == 1u &&
           *(const volatile uint32_t *)(uintptr_t)Z8_FP_MOVIE_LIVE_VA == 1u &&
           !z8_fp_recording();
#endif
}

static FP_R116_SECTION void fp_sync_worker_reset_epoch(
    z8_fp_worker_ctx_t *ctx,
    uint32_t            tick_epoch
) {
    if (ctx && ctx->last_reset_epoch != tick_epoch) {
        fp_463_tail_t *t = &ctx->t463;
        ctx->last_human_us = 0;
        ctx->dv_last_scout_us        = 0ULL;
        ctx->dv_pending_ts_us        = 0ULL;
        ctx->dv_pending_cx           = 0;
        ctx->dv_pending_cy           = 0;
        ctx->dv_prop_count           = 0u;
        ctx->dv_prop_cursor          = 0u;
        ctx->dv_active_reject_streak = 0u;
        ctx->dv_confirm_streak       = 0u;
        ctx->dv_miss_streak          = 0u;
        ctx->dv_scout_alt            = 0u;
        ctx->dv_scout_yielded        = 0u;
        ctx->dv_active_reject_gid    = -1;
        ctx->dv_pending_person       = -1;
        ctx->reid_miss_streak        = 0u;
        ctx->prev_gid_count          = 0u;
        ctx->last_matched_gid        = -1;
        ctx->active_person_gid       = -1;
        ctx->active_person_id        = -1;
        ctx->active_person_sim_q15   = 0;
        ctx->active_person_ts_us     = 0ULL;
        ctx->learn_streak_cnt        = 0u;
        ctx->multi_sweep_rem         = 0u;
        t->active_gid_rej_streak     = 0u;
        t->active_gid_rej_gid        = -1;
        t->rr_interleave_parity      = 0u;
        ctx->preview_next_xl_us = 0;
        ctx->last_reset_epoch        = tick_epoch;
        fp_cand_cache_clear(t);
        p0_reid_fsm_reset(&ctx->p0_reid);
        ctx->p0_boost_gids[0]        = -1;
        ctx->p0_boost_gids[1]        = -1;
        ctx->p0_clear_gen_seen       = t->cand_cache_clear_gen;
        fp_clear_dv_mbox(w_dv_mbox());
        fp_p0_reid_clear_mbox(tick_epoch);
    }
}

static FP_R116_SECTION int fp_snapshot_dv_mbox(
    volatile const z8_fp_dv_mbox_t *src,
    z8_fp_dv_mbox_t                *dst
) {
    if (!src || !dst) return 0;
    for (uint32_t t = 0u; t < 4u; ++t) {
        uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) continue;
        const uint32_t *sw = (const uint32_t *)(uintptr_t)src;
        uint32_t *dw = (uint32_t *)dst;
        for (uint32_t k = 0u; k < (uint32_t)(sizeof(*dst) / 4u); ++k) {
            dw[k] = sw[k];
        }
        w_dmb_ishld();
        if (s1 == __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE)) {
            return (dst->magic == Z8_FP_DV_MBOX_MAGIC && dst->active != 0u) ? 1 : 0;
        }
    }
    return 0;
}

static FP_R116_SECTION void fp_publish_dv_mbox(
    volatile z8_fp_dv_mbox_t *dv,
    uint64_t                  ts_us,
    uint32_t                  frame_id,
    int32_t                   person_idx,
    uint8_t                   prio_rank,
    int32_t                   sim_q15,
    int16_t                   cx,
    int16_t                   cy,
    int16_t                   w,
    int16_t                   h,
    uint8_t                   has_eye,
    int16_t                   eye_cx,
    int16_t                   eye_cy,
    int16_t                   eye_w,
    int16_t                   eye_h,
    int                       is_scout,
    uint32_t                  birth_epoch
) {
    if (!dv) return;
    int16_t nvx_q2 = 0, nvy_q2 = 0;
    if (dv->magic == Z8_FP_DV_MBOX_MAGIC && dv->active != 0u &&
        dv->birth_epoch == birth_epoch && dv->person_idx == person_idx) {
        int32_t dx_q2 = fp_clamp_i32(((int32_t)cx - (int32_t)dv->cx) * 4, -48, 48);
        int32_t dy_q2 = fp_clamp_i32(((int32_t)cy - (int32_t)dv->cy) * 4, -48, 48);
        nvx_q2 = (int16_t)(((int32_t)dv->vx_q2 + dx_q2) / 2);
        nvy_q2 = (int16_t)(((int32_t)dv->vy_q2 + dy_q2) / 2);
    }
    uint32_t prev_dv_hits    = (dv->magic == Z8_FP_DV_MBOX_MAGIC) ? dv->dv_hits    : 0u;
    uint32_t prev_scout_hits = (dv->magic == Z8_FP_DV_MBOX_MAGIC) ? dv->scout_hits : 0u;
    uint32_t s = __atomic_load_n(&dv->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&dv->seq, (s + 1u) | 1u, __ATOMIC_RELEASE);
    w_dmb_ishst();

    dv->magic       = Z8_FP_DV_MBOX_MAGIC;
    dv->ts_us       = ts_us;
    dv->frame_id    = frame_id;
    dv->person_idx  = person_idx;
    dv->sim_q15     = sim_q15;
    dv->cx          = cx;
    dv->cy          = cy;
    dv->w           = w;
    dv->h           = h;
    dv->eye_cx      = eye_cx;
    dv->eye_cy      = eye_cy;
    dv->eye_w       = eye_w;
    dv->eye_h       = eye_h;
    dv->vx_q2       = nvx_q2;
    dv->vy_q2       = nvy_q2;
    dv->prio_rank   = prio_rank;
    dv->active      = 1u;
    dv->has_eye     = has_eye;
    dv->miss_streak = 0u;
    dv->dv_hits     = prev_dv_hits + 1u;
    dv->scout_hits  = prev_scout_hits + (is_scout ? 1u : 0u);
    dv->birth_epoch = birth_epoch;

    w_dmb_ishst();
    __atomic_store_n(&dv->seq, (s + 2u) & ~1u, __ATOMIC_RELEASE);
}

static void fp_clear_vip_promo_state(
    volatile z8_faceprio_state_t *st,
    volatile Z8AiUiState         *ui
) {
    fp_clear_dv_mbox(w_dv_mbox());
    st->hyst_pending_gid                      = -1;
    st->hyst_confirm_streak                   = 0u;
    st->hyst_active_gid                       = -1;
    st->hyst_hold_remaining                   = 0u;
    st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK]  = 255u;
    st->reserved[Z8_FP_RES_MATCHED_PRIO_RANK] = 255u;
    if (st->reid_out.matched_gid >= 0 || st->reid_out.matched_person >= 0) {
        uint32_t seq = st->reid_out.seq;
        st->reid_out.seq = (seq + 1u) | 1u;
        w_dmb_ishst();
        st->reid_out.matched_gid     = -1;
        st->reid_out.matched_person  = -1;
        st->reid_out.matched_sim_q15 = -32768;
        st->reid_out.second_sim_q15  = -32768;
        w_dmb_ishst();
        st->reid_out.seq = (seq + 2u) & ~1u;
    }
    if (ui) {
        __atomic_store_n(&ui->fp_active_vip_blue, 0u, __ATOMIC_RELEASE);
        ui->fp_active_vip_person = -1;
        ui->fp_active_vip_gid    = -1;
        ui->fp_active_vip_rank   = 255u;
    }
}

static uint32_t fp_active_gallery_count(
    const z8_fp_worker_ctx_t *ctx,
    const z8_face_gallery_t  *gal
) {
    if (ctx && ctx->gal_v2_loaded != 0u && ctx->gallery_v2.magic == Z8_FACE_GALLERY_V2_MAGIC) {
        uint32_t n = ctx->gallery_v2.person_count;
        if (n > Z8_FACE_V2_MAX_PERSONS) n = Z8_FACE_V2_MAX_PERSONS;
        uint32_t active = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            if (ctx->gallery_v2.persons[i].enabled != 0u) active++;
        }
        return active;
    }
    if (gal && gal->magic == Z8_FACE_GALLERY_MAGIC) {
        uint32_t n = gal->person_count;
        if (n > Z8_FACE_MAX_PERSONS) n = Z8_FACE_MAX_PERSONS;
        uint32_t active = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            if (gal->persons[i].enabled != 0u) active++;
        }
        return active;
    }
    return 0u;
}

static FP_EXT_SECTION void fp_sample_c0_cadence(
    volatile const z8_faceprio_state_t *st,
    z8_fp_worker_ctx_t                 *ctx,
    int                                *out_have_c0,
    uint64_t                           *out_c0_us,
    uint64_t                           *out_now_us
) {
    /* Load C0 timestamp BEFORE w_now_us() so concurrent C0 IRQ never produces c0_us > now */
    uint64_t c0_seq = 0u, c0_us = 0u;
    int have_c0 = w_read_c0_submit(&c0_seq, &c0_us);
    uint64_t now = w_now_us();

    uint32_t measured_iv = 0u;
    int c0_fresh = (have_c0 && c0_us != 0u && now >= c0_us && (now - c0_us) <= UINT64_C(200000)) ? 1 : 0;
    if (c0_fresh) {
        if (ctx->c0_prev_us != 0u && c0_seq > ctx->c0_prev_seq && c0_us > ctx->c0_prev_us) {
            uint64_t df = c0_seq - ctx->c0_prev_seq;
            uint64_t dt = c0_us - ctx->c0_prev_us;
            if (dt < UINT64_C(2000000)) {
                measured_iv = (uint32_t)(dt / df);
                ctx->c0_frame_interval_us = measured_iv;
            }
        }
        if (c0_seq != ctx->c0_prev_seq || ctx->c0_prev_us == 0u) {
            ctx->c0_prev_seq = c0_seq;
            ctx->c0_prev_us  = c0_us;
        }
    } else {
        /* Secondary cadence fallback when C0 IRQ timestamp is unavailable or stale (e.g. Video 120p!) */
        uint32_t cur_taps = st->tap_frames;
        if (ctx->tap_prev_us != 0u && cur_taps > ctx->tap_prev_frames && now > ctx->tap_prev_us) {
            uint32_t tdf = cur_taps - ctx->tap_prev_frames;
            uint64_t tdt = now - ctx->tap_prev_us;
            if (tdf >= 4u && tdt >= UINT64_C(50000) && tdt < UINT64_C(2000000)) {
                measured_iv = (uint32_t)(tdt / (uint64_t)tdf);
                ctx->c0_frame_interval_us = measured_iv;
                ctx->tap_prev_frames = cur_taps;
                ctx->tap_prev_us     = now;
            } else if (tdt >= UINT64_C(2000000)) {
                ctx->tap_prev_frames = cur_taps;
                ctx->tap_prev_us     = now;
            }
        } else if (ctx->tap_prev_us == 0u || now < ctx->tap_prev_us || cur_taps < ctx->tap_prev_frames) {
            ctx->tap_prev_frames = cur_taps;
            ctx->tap_prev_us     = now;
        }
    }

    if (measured_iv >= 1000u && measured_iv < Z8_FP_120HZ_THRESH_US) {
        ctx->is_120hz_halfpress = 1u;
        ctx->slow_exit_streak   = 0u;
    } else if (measured_iv >= Z8_FP_120HZ_EXIT_US) {
        if (ctx->is_120hz_halfpress) {
            ctx->slow_exit_streak++;
            if (ctx->slow_exit_streak >= 2u) {
                ctx->is_120hz_halfpress = 0u;
                ctx->slow_exit_streak   = 0u;
            }
        }
    }

    if (out_have_c0) *out_have_c0 = have_c0;
    if (out_c0_us)   *out_c0_us   = c0_us;
    if (out_now_us)  *out_now_us  = now;
}

static int fp_phase_window_open(
    volatile z8_faceprio_state_t *st,
    z8_fp_worker_ctx_t           *ctx,
    int                           have_c0,
    uint64_t                      c0_us,
    uint64_t                      now,
    int                           is_video
) {
    if (!have_c0) {
#ifdef Z8_FACEPRIO_HOST_TEST
        if (!g_fp_worker_host_env.read_c0_submit) {
            ctx->last_phase_age_us = 0u;
            return 1;
        }
#endif
        ctx->last_phase_age_us = UINT64_C(1000000);
        if (is_video) {
            return 1;
        }
        st->reserved[Z8_FP_RES_PHASE_SKIPS]++;
        return 0;
    }
    uint64_t age_us = (now >= c0_us) ? (now - c0_us) : 0u;
    ctx->last_phase_age_us = age_us;
    if (is_video && age_us > UINT64_C(200000)) {
        return 1;
    }
    uint32_t safe_win = ctx->is_120hz_halfpress ? Z8_FP_PHASE_WINDOW_120HZ_US
                                                : Z8_FP_PHASE_WINDOW_US;
    if (age_us > (uint64_t)safe_win) {
        st->reserved[Z8_FP_RES_PHASE_SKIPS]++;
        return 0;
    }
    return 1;
}

static FP_EXT_SECTION int fp_sort_gids_and_check_changed(
    const z8_fp_worker_ctx_t    *ctx,
    const z8_face_geom_result_t *geom_res,
    uint32_t                     cand_count,
    int32_t                      sorted_out[Z8_FP_MAX_ROIS_PER_TICK]
) {
    for (uint32_t i = 0u; i < cand_count; ++i) {
        int32_t g = geom_res[i].group_id;
        uint32_t pos = i;
        while (pos > 0u && sorted_out[pos - 1u] > g) {
            sorted_out[pos] = sorted_out[pos - 1u];
            pos--;
        }
        sorted_out[pos] = g;
    }
    if (cand_count != ctx->prev_gid_count) {
        return 1;
    }
    for (uint32_t i = 0u; i < cand_count; ++i) {
        if (sorted_out[i] != ctx->prev_gids[i]) {
            return 1;
        }
    }
    return 0;
}

static void fp_lv_q12_to_cv(
    const z8_face_coord_cfg_t *cfg,
    int64_t                    lv_x_q12,
    int64_t                    lv_y_q12,
    int32_t                   *out_cv_x,
    int32_t                   *out_cv_y
) {
    int64_t x_den = (int64_t)cfg->lv_w << 12;
    int64_t x_num = lv_x_q12 * (int64_t)cfg->cv_w;
    int32_t cv_x = (int32_t)((x_num >= 0 ? (x_num + (x_den >> 1)) : (x_num - (x_den >> 1))) / x_den);

    int64_t y_den = (int64_t)cfg->lv_crop_h << 12;
    int64_t y_rel = lv_y_q12 - ((int64_t)cfg->lv_crop_y0 << 12);
    int64_t y_num = y_rel * (int64_t)cfg->cv_crop_h;
    int32_t cv_y = cfg->cv_crop_y0 +
                   (int32_t)((y_num >= 0 ? (y_num + (y_den >> 1)) : (y_num - (y_den >> 1))) / y_den);

    *out_cv_x = fp_clamp_i32(cv_x, 0, cfg->cv_w - 1);
    *out_cv_y = fp_clamp_i32(cv_y, 0, cfg->cv_h - 1);
}

static void fp_publish_wave2_mbox(
    volatile Z8AfB1State *afb1,
    uint32_t              frame_id,
    int32_t               group_id,
    uint32_t              flags,
    int16_t               eye_cx,
    int16_t               eye_cy,
    int16_t               eye_w,
    int16_t               eye_h,
    int16_t               eye_conf_q15,
    int16_t               twig_score_q15,
    uint32_t              model_tag
) {
    if (!afb1 || afb1->magic != Z8_AF_B1_MAGIC) {
        return;
    }
    uint32_t s = __atomic_load_n(&afb1->wave2_mbox.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&afb1->wave2_mbox.seq, (s + 1u) | 1u, __ATOMIC_RELEASE);
    w_dmb_ishst();

    afb1->wave2_mbox.frame_id       = frame_id;
    afb1->wave2_mbox.group_id       = group_id;
    afb1->wave2_mbox.flags          = flags;
    afb1->wave2_mbox.eye_cx         = eye_cx;
    afb1->wave2_mbox.eye_cy         = eye_cy;
    afb1->wave2_mbox.eye_w          = eye_w;
    afb1->wave2_mbox.eye_h          = eye_h;
    afb1->wave2_mbox.eye_conf_q15   = eye_conf_q15;
    afb1->wave2_mbox.twig_score_q15 = twig_score_q15;
    afb1->wave2_mbox.model_tag      = model_tag;

    w_dmb_ishst();
    __atomic_store_n(&afb1->wave2_mbox.seq, (s + 2u) & ~1u, __ATOMIC_RELEASE);
}

static FP_463_ENRU int fp_publish_wave2_mbox_epoch(
    volatile Z8AfB1State  *afb1,
    volatile Z8AiHubState *hub,
    uint32_t               start_epoch,
    uint32_t               frame_id,
    int32_t                group_id,
    uint32_t               flags,
    int16_t                eye_cx,
    int16_t                eye_cy,
    int16_t                eye_w,
    int16_t                eye_h,
    int16_t                eye_conf_q15,
    int16_t                twig_score_q15,
    uint32_t               model_tag
) {
    Z8_CONC_INJECT(Z8_CONC_PT_READER_BEFORE_PUBLISH, model_tag, start_epoch);
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (hub && !z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        uint32_t sd = __atomic_load_n(&rg->stale_result_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_store_n(&rg->wave2_pub_epoch, start_epoch, __ATOMIC_RELEASE);
    fp_publish_wave2_mbox(afb1, frame_id, group_id, flags,
                          eye_cx, eye_cy, eye_w, eye_h,
                          eye_conf_q15, twig_score_q15, model_tag);
    return 1;
}

/* ============================================================================
 * 4. CPU1 Background Task Loop (prio 30, processor=2, affinity=2)
 * ============================================================================ */

static inline volatile Z8AiUiState *fp_ai_ui(void);

static PBF_462 int pbf_worker(void);
static FP_EXT_SECTION void fp_publish_active_models(volatile Z8AiUiState *ui);
/* Layer 0 publishes the SubjectDb epoch with the image, but CV and L0
 * advance independently. A fixed 33 ms poll can repeatedly wake in the
 * gap after CV advanced and before the next L0 publication. Re-phase
 * CPU1 only: no producer waits, no pixel access, mutex or lease held.
 * This is a scheduling hint, never authority to consume an image.
 * The next tick takes a fresh seqlock snapshot and checks both epochs
 * again around geometry and the protected copy. Do not postpone input. */
static FP_R131_AIEXT_SEC void en_align_wakeup(
    volatile z8_faceprio_state_t *st, volatile Z8AiUiState *ui) {
    for (unsigned n=0; n<8; ++n) {
        if (w_standby_quiesced() || ui->enroll_cancel_req ||
            ui->enroll_capture_req || ui->enroll_finish_req) break;
        const volatile z8_subject_db_t *db=w_subject_db();
        if (!db) break;
        uint32_t seq=__atomic_load_n(&st->l0_tap.seq,__ATOMIC_ACQUIRE);
        if (en_epoch(st,db,seq,db->frame_id)) break;
        w_dly_tsk(2u);
    }
}

static FP_R118_FS_SECTION void z8_faceprio_cpu1_task_entry(void *arg) {
    (void)arg;
    for (;;) {
        volatile z8_faceprio_state_t *st = w_fp_state();
        if (w_standby_quiesced() || !st ||
            st->magic != Z8_FACEPRIO_STATE_MAGIC) {
            w_dly_tsk(Z8_FP_TICK_IDLE_MS);
            continue;
        }
        fp_publish_active_models(fp_ai_ui());
        if(pbf_worker()){w_dly_tsk(5);continue;}
        (void)z8_faceprio_process_gal_ops();

        /* r105: Lazy SD-card flush for auto-learned shadow bank (at most once per 60 s) */
        {
            z8_fp_worker_ctx_t *lctx = fp_worker_ctx_get(0);
            if (lctx && lctx->learn_save_pending != 0u) {
                uint64_t lnow = w_now_us();
                if (lctx->learn_last_save_us == 0u ||
                    (lnow >= lctx->learn_last_save_us &&
                     (lnow - lctx->learn_last_save_us) >= UINT64_C(60000000))) {
                    lctx->learn_save_pending = 0u;
                    lctx->learn_last_save_us = lnow;
#if !defined(Z8_FACEPRIO_HOST_TEST)
                    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask,
                                      Z8_NF_SAVE_FACEGAL | Z8_NF_SAVE_FACEVAULT, __ATOMIC_RELEASE);
#endif
                }
            }
        }

        volatile Z8AiUiState *ui = fp_ai_ui();
        uint32_t enr_st = ui ? __atomic_load_n(&ui->enroll_state, __ATOMIC_ACQUIRE) : Z8_ENROLL_IDLE;
        if (enr_st != Z8_ENROLL_IDLE) {
            int erc = z8_faceprio_enroll_tick();
            if (enr_st != Z8_ENROLL_SUCCESS) {
                st->reserved[Z8_FP_RES_TICK_COUNT]++;
                if (ui) __atomic_store_n(&ui->worker_alive_ticks, st->reserved[Z8_FP_RES_TICK_COUNT], __ATOMIC_RELAXED);
                z8_fp_worker_ctx_t *ectx = fp_worker_ctx_get(0);
                uint32_t esleep = (erc == -10 && ectx && ectx->last_phase_age_us <= UINT64_C(50000))
                                ? Z8_FP_TICK_PHASE_MS : Z8_FP_TICK_ACTIVE_MS;
                w_dly_tsk(erc == -4 ? Z8_FP_TICK_PHASE_MS : esleep);
                if (enr_st==Z8_ENROLL_ARMED || enr_st==Z8_ENROLL_CAPTURING)
                    en_align_wakeup(st,ui);
                continue;
            }
            /* Post-4/4 Bug #3a fix: on Z8_ENROLL_SUCCESS fall through immediately so
             * Case B VIP recognition runs on Frame 1 during the 1.8s completion toast! */
        }

        uint64_t tick_start_us = w_now_us();
        uint32_t mode = st->mode;
        int geom_only = (mode == Z8_FP_MODE_LEFTMOST || mode == Z8_FP_MODE_RIGHTMOST);
        int do_bird = ((st->flags & Z8_FP_FLAG_BIRDNP_TAP) != 0u);
#ifndef Z8_FACEPRIO_HOST_TEST
        int do_bhaf = z8_bhaf_is_armed();
        /* Track 3 + j10 Coexistence: Active 30 Hz Auto HD 480 runs strictly in Photo mode
         * (never in Video mode where j10 keeps Core 2 online for Slot 35 FACENP V3!). */
        int do_m1_active = (w_read_photo_video_mode() == 0u) ? z8_m1_u384_active_is_armed() : 0;
#else
        int do_bhaf = 0;
        int do_m1_active = 0;
#endif
        int do_face = !geom_only &&
                      ((mode == Z8_FP_MODE_REID) ||
                       ((st->flags & Z8_FP_FLAG_FACENP_V2_TAP) != 0u));
        if (!do_bird && !do_face && !do_bhaf && !do_m1_active) {
            w_dly_tsk(Z8_FP_TICK_IDLE_MS);
            continue;
        }
        int rc = 0;
        int bhaf_ran = 0;
        int m1_ran = 0;
        uint32_t m1_sleep_ms = 0u;
        int ppl_ran = 0;
        uint32_t ppl_sleep_ms = 0u;
#ifndef Z8_FACEPRIO_HOST_TEST
        if (do_bhaf) {
            ppl_ran = z8_fhb1_people_worker_step(
                &rc, do_face ? z8_faceprio_cpu1_worker_tick : (int (*)(void))0, &ppl_sleep_ms
            );
        }
#endif
        if (!ppl_ran) {
            if (do_bird) {
                rc = z8_birdnp_worker_tick();
            }
#ifndef Z8_FACEPRIO_HOST_TEST
            if (do_bhaf) {
                int brc = z8_bhaf_worker_tick();
                if (brc > 0) bhaf_ran = 1;
                if (brc > rc) rc = brc;
            }
            if (!bhaf_ran && do_m1_active) {
                int mrc = z8_m1_u384_active_tick(&m1_sleep_ms);
                if (mrc > 0) m1_ran = 1;
                if (mrc > rc) rc = mrc;
            }
#endif
            if (do_face && ((!do_bird && !do_bhaf && !do_m1_active) || rc <= 0)) {
                int frc = z8_faceprio_cpu1_worker_tick();
                if ((!do_bird && !do_bhaf && !do_m1_active) || frc > rc) {
                    rc = frc;
                }
            }
        }
        st->reserved[Z8_FP_RES_TICK_COUNT]++;
        if (ui) __atomic_store_n(&ui->worker_alive_ticks, st->reserved[Z8_FP_RES_TICK_COUNT], __ATOMIC_RELAXED);
        z8_fp_worker_ctx_t *wctx = fp_worker_ctx_get(0);
        uint32_t sleep_ms = Z8_FP_TICK_IDLE_MS;
        int active_sweep = (wctx && wctx->prev_gid_count >= 2u &&
                            ((wctx->reid_miss_streak >= 1u && wctx->reid_miss_streak < wctx->prev_gid_count) ||
                             st->hyst_pending_gid >= 0));
        int active_dv = (w_dv_mbox()->active != 0u) || (wctx && wctx->dv_prop_count > 0u);
        if (ppl_ran && ppl_sleep_ms > 0u) {
            sleep_ms = ppl_sleep_ms;
        } else if (rc == -10 && wctx && wctx->last_phase_age_us <= UINT64_C(50000)) {
            sleep_ms = Z8_FP_TICK_PHASE_MS;
        } else if (active_sweep || active_dv) {
            sleep_ms = 20u;
        } else if (rc > 0 && !(wctx && wctx->is_120hz_halfpress)) {
            sleep_ms = Z8_FP_TICK_ACTIVE_MS;
        }
#ifndef Z8_FACEPRIO_HOST_TEST
        if (bhaf_ran) {
            sleep_ms = z8_bhaf_deadline_sleep_ms(tick_start_us, w_now_us(), 33333u, 2u);
        } else if (m1_ran && m1_sleep_ms > 0u) {
            sleep_ms = m1_sleep_ms;
        }
#else
        (void)tick_start_us;
        (void)bhaf_ran;
        (void)m1_ran;
        (void)m1_sleep_ms;
        (void)ppl_ran;
        (void)ppl_sleep_ms;
#endif
        w_dly_tsk(sleep_ms);
    }
}

/* ============================================================================
 * 5. Exported Public APIs
 * ============================================================================ */

FP_R118_FS_SECTION int z8_faceprio_worker_start_once(void) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!st) return 0;
    fp_ensure_state_init(st);

    uint32_t flags = st->reserved[Z8_FP_RES_ASSET_FLAGS];
    if ((flags & Z8_FP_ASSET_TSK_RUNNING) != 0u) {
        return 1;
    }
    if ((flags & Z8_FP_ASSET_TSK_STARTING) != 0u) {
        return 0;
    }
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(1);
    if (!ctx) {
        return 0;
    }

    uint32_t prev = __atomic_fetch_or(&st->reserved[Z8_FP_RES_ASSET_FLAGS],
                                      Z8_FP_ASSET_TSK_STARTING, __ATOMIC_ACQ_REL);
    if ((prev & (Z8_FP_ASSET_TSK_RUNNING | Z8_FP_ASSET_TSK_STARTING)) != 0u) {
        return (prev & Z8_FP_ASSET_TSK_RUNNING) != 0u;
    }

    int32_t tid = w_spawn_cpu1(ctx, z8_faceprio_cpu1_task_entry);
    if (tid > 0) {
        __atomic_fetch_or(&st->reserved[Z8_FP_RES_ASSET_FLAGS],
                          Z8_FP_ASSET_TSK_RUNNING, __ATOMIC_RELEASE);
        return 1;
    }
    __atomic_fetch_and(&st->reserved[Z8_FP_RES_ASSET_FLAGS],
                       ~Z8_FP_ASSET_TSK_STARTING, __ATOMIC_RELEASE);
    return 0;
}

FP_R116_SECTION void z8_faceprio_reset_dormant(void) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    volatile uint32_t *mirror = w_mode_mirror();
    volatile z8_nf_ctrl_view_t *ctrl = w_nf_ctrl();
    if (ctrl && ctrl->magic == Z8_NF_CTRL_MAGIC) {
        uint32_t ep = __atomic_load_n(&ctrl->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE);
        __atomic_store_n(&ctrl->reserved[Z8_NF_RES_AF_RESET_EPOCH], ep + 1u, __ATOMIC_RELEASE);
    }
    fp_clear_dv_mbox(w_dv_mbox());
    if (mirror) {
        __atomic_store_n(mirror, Z8_FP_MODE_OFF, __ATOMIC_RELEASE);
    }
    if (st) {
        fp_ensure_state_init(st);
        __atomic_store_n(&st->mode, Z8_FP_MODE_OFF, __ATOMIC_RELEASE);
        st->hyst_pending_gid                      = -1;
        st->hyst_confirm_streak                   = 0u;
        st->hyst_active_gid                       = -1;
        st->hyst_hold_remaining                   = 0u;
        st->reserved[Z8_FP_RES_EFF_THRESH_Q15]    = 0u;
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK]  = 255u;
        st->reserved[Z8_FP_RES_MATCHED_PRIO_RANK] = 255u;
        uint32_t seq = st->reid_out.seq;
        st->reid_out.seq = (seq + 1u) | 1u;
        w_dmb_ishst();
        st->reid_out.matched_gid     = -1;
        st->reid_out.matched_person  = -1;
        st->reid_out.matched_sim_q15 = -32768;
        st->reid_out.second_sim_q15  = -32768;
        w_dmb_ishst();
        st->reid_out.seq = (seq + 2u) & ~1u;
    }
    volatile Z8AiUiState *ui = fp_ai_ui();
    if (ui) {
        __atomic_store_n(&ui->fp_active_vip_blue, 0u, __ATOMIC_RELEASE);
        ui->fp_active_vip_person = -1;
        ui->fp_active_vip_gid    = -1;
        ui->fp_active_vip_rank   = 255u;
    }
#if !defined(Z8_FACEPRIO_HOST_TEST)
    {
        volatile z8_fp_a0_state_t *a0 = (volatile z8_fp_a0_state_t *)(uintptr_t)Z8_FP_A0_STATE_VA;
        if (a0->magic == Z8_FP_A0_STATE_MAGIC) {
            a0->handled_valid         = 0u;
            a0->handled_frame_id      = 0xFFFFFFFFu;
            a0->was_promoted          = 0u;
            a0->chosen_gid            = -1;
            a0->matched_person        = -1;
            a0->matched_rank          = 255u;
            a0->lease_until_ms        = 0u;
            a0->prev_man_active       = 0u;
            a0->prev_enroll_active    = 0u;
            a0->shadow_coast_age      = 0xFFu;
            a0->shadow_meta           = 0xFFu;
            a0->shadow_cx_q2          = 0;
            a0->shadow_cy_q2          = 0;
            a0->shadow_vx_q2          = 0;
            a0->shadow_vy_q2          = 0;
            a0->shadow_w_h2           = 0u;
            a0->shadow_h_h2           = 0u;
            a0->shadow_bystander_mask = (31u << 26u);
        }
    }
#endif
}

static int fp_card_file_exists(char drv, const char *name) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    char path[64];
    fp_make_fen_path(path, drv, name);
    typedef int32_t  (*fp_open_fn_t)(const char *, uint32_t, uint32_t);
    typedef uint32_t (*fp_close_fn_t)(int32_t);
    int32_t fd = ((fp_open_fn_t)(uintptr_t)Z8_ROM_FN_CARD_OPEN_VA)(path, 0u, 0x20u);
    if (fd >= 0 && (uint32_t)fd != 0x7FFF0000u) {
        (void)((fp_close_fn_t)(uintptr_t)Z8_ROM_FN_CARD_CLOSE_VA)(fd);
        return 1;
    }
    return 0;
#else
    (void)drv; (void)name;
    return 0;
#endif
}

static inline volatile Z8AiHubState *fp_ai_hub(void) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    volatile Z8AiHubState *h = (volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
    return (h->magic == Z8_AI_HUB_MAGIC) ? h : (volatile Z8AiHubState *)0;
#else
    volatile Z8AiHubState *h = (volatile Z8AiHubState *)g_fp_worker_host_env.hub;
    return (h && h->magic == Z8_AI_HUB_MAGIC) ? h : (volatile Z8AiHubState *)0;
#endif
}

static inline volatile Z8AfB1State *fp_afb1(void) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    volatile Z8AfB1State *b = (volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
    return (b->magic == Z8_AF_B1_MAGIC) ? b : (volatile Z8AfB1State *)0;
#else
    volatile Z8AfB1State *b = (volatile Z8AfB1State *)g_fp_worker_host_env.afb1;
    return (b && b->magic == Z8_AF_B1_MAGIC) ? b : (volatile Z8AfB1State *)0;
#endif
}

static inline volatile Z8AiUiState *fp_ai_ui(void) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    volatile Z8AiUiState *u = (volatile Z8AiUiState *)(uintptr_t)Z8_AI_UI_STATE_VA;
    return (u->magic == Z8_AI_UI_STATE_MAGIC) ? u : (volatile Z8AiUiState *)0;
#else
    volatile Z8AiUiState *u = (volatile Z8AiUiState *)g_fp_worker_host_env.ai_ui;
    return (u && u->magic == Z8_AI_UI_STATE_MAGIC) ? u : (volatile Z8AiUiState *)0;
#endif
}

/* Single CPU1 publisher. A blank gallery, playback ownership, suspended
 * subject mode and a dropped tap must never freeze the menu at the boot mask.
 * Only inspect the committed shared model header outside a Slot 3 transfer. */
static FP_EXT_SECTION void fp_publish_active_models(volatile Z8AiUiState *ui) {
    if (!ui) return;
    const z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
    volatile Z8AiHubState *hub = fp_ai_hub();
    uint32_t mdl_mask = 0u;
    if (ctx && ctx->model.magic == Z8_FACE_MODEL_MAGIC) mdl_mask |= Z8_AI_MDL_R3;
    if (hub) {
        if (__atomic_load_n(&hub->slots[Z8_AI_SLOT_FACE_A1A].state, __ATOMIC_ACQUIRE) == Z8_AI_SLOT_COMMITTED &&
            hub->slots[Z8_AI_SLOT_FACE_A1A].target_va)
            mdl_mask |= Z8_AI_MDL_A1A;
        if (__atomic_load_n(&hub->slots[Z8_AI_SLOT_FACE_LAND5].state, __ATOMIC_ACQUIRE) == Z8_AI_SLOT_COMMITTED &&
            hub->slots[Z8_AI_SLOT_FACE_LAND5].target_va)
            mdl_mask |= Z8_AI_MDL_LAND5;
        if (__atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE) == Z8_AI_LDR_IDLE ||
            (hub->active_slot != Z8_AI_SLOT_FACENP && hub->active_slot != Z8_AI_SLOT_BIRDNP)) {
            uint32_t s3m = z8_ai_slot3_active_magic(hub);
            if (s3m == Z8_AI_MAGIC_FACENP) mdl_mask |= Z8_AI_MDL_FACENP_V2;
            else if (s3m == Z8_AI_MAGIC_BIRDNP) mdl_mask |= Z8_AI_MDL_BIRDNP;
        }
    }
    if (__atomic_load_n(&ui->active_models_mask, __ATOMIC_RELAXED) != mdl_mask)
        __atomic_store_n(&ui->active_models_mask, mdl_mask, __ATOMIC_RELEASE);
}

static FP_EXT_SECTION void fp_sync_person_mirror(
    const z8_fp_worker_ctx_t *ctx,
    volatile Z8AiUiState     *ui,
    volatile Z8AiHubState    *hub
) {
    if (!ui || ui->magic != Z8_AI_UI_STATE_MAGIC) return;

    (void)hub; /* CPU2 gallery reload does not publish CPU1 model state. */
    if (!ctx || !ctx->gal_v2_loaded || ctx->gallery_v2.magic != Z8_FACE_GALLERY_V2_MAGIC) {
        __atomic_store_n(&ui->person_count, 0u, __ATOMIC_RELEASE);
        for (uint32_t i = 0u; i < Z8_ENROLL_MAX_UI_PERSONS; ++i) {
            ui->persons[i].valid = 0u;
            ui->persons[i].enabled = 0u;
            ui->persons[i].template_count = 0u;
            ui->persons[i].angle_count = 0u;
        }
        __atomic_fetch_add(&ui->person_mirror_seq, 1u, __ATOMIC_RELEASE);
        return;
    }

    const Z8FaceGalleryV2 *g = &ctx->gallery_v2;
    uint32_t n = g->person_count;
    if (n > Z8_FACE_V2_MAX_PERSONS) n = Z8_FACE_V2_MAX_PERSONS;
    __atomic_store_n(&ui->person_count, n, __ATOMIC_RELEASE);

    for (uint32_t i = 0u; i < Z8_ENROLL_MAX_UI_PERSONS; ++i) {
        volatile Z8AiPersonSummary *dst = &ui->persons[i];
        if (i < n) {
            const z8_face_person_v2_t *src = &g->persons[i];
            uint8_t fn_c = 0u, a1_c = 0u, lg_c = 0u;
            uint8_t pose_bits = 0u;
            uint32_t tcnt = (src->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                          ? (uint32_t)src->template_count : Z8_FACE_V2_MAX_TEMPLATES;
            for (uint32_t t = 0u; t < tcnt; ++t) {
                uint8_t tag = src->pose_tags[t];
                uint8_t bt  = (uint8_t)(tag & Z8_FACE_TAG_BACKEND_MASK);
                if (bt == Z8_FACE_TAG_BACKEND_FACENP) fn_c++;
                else if (bt == Z8_FACE_TAG_BACKEND_A1A) a1_c++;
                else lg_c++;
                pose_bits |= (uint8_t)(1u << (tag & 0x07u));
            }
            uint8_t ang = 0u;
            for (uint32_t b = 0u; b < 8u; ++b) {
                if ((pose_bits & (1u << b)) != 0u) ang++;
            }
            if (ang == 0u && tcnt > 0u) ang = 1u;
            if (ang > 4u) ang = 4u;

            dst->enabled        = src->enabled ? 1u : 0u;
            dst->priority_rank  = (uint8_t)i;
            dst->template_count = (uint8_t)tcnt;
            dst->angle_count    = ang;
            dst->facenp_cnt     = fn_c;
            dst->a1a_cnt        = a1_c;
            dst->legacy_cnt     = lg_c;
            dst->valid          = 1u;
            for (uint32_t k = 0u; k < 16u; ++k) dst->label[k] = src->label[k];
            dst->label[15]      = '\0';
            dst->flags          = z8_face_gallery_v2_adaptive_angle_count(g, i) & 0xFFu;
        } else {
            dst->valid          = 0u;
            dst->enabled        = 0u;
            dst->priority_rank  = (uint8_t)i;
            dst->template_count = 0u;
            dst->angle_count    = 0u;
            dst->facenp_cnt     = 0u;
            dst->a1a_cnt        = 0u;
            dst->legacy_cnt     = 0u;
            dst->label[0]       = '\0';
            dst->flags          = 0u;
        }
    }
    w_dmb_ishst();
    __atomic_fetch_add(&ui->person_mirror_seq, 1u, __ATOMIC_RELEASE);
}

static inline int32_t fp_read_ss_selected_gid(void) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    return *(const volatile int32_t *)(uintptr_t)Z8_DRAM_SS_SELECTED_GROUP_ID;
#else
    return g_fp_worker_host_env.ss_selected_gid ? *g_fp_worker_host_env.ss_selected_gid : -1;
#endif
}

/* Face enrollment / shadow learning only, C3.11 AfService.
 * BED0 gates predictive hold, not focus. D6E0 and the RF dot are derived
 * from the convergence verdict. None identifies the face on its own. */
typedef struct {
    int32_t gid;
    uint32_t ss_run, mode, verdict, dot, locked;
    int32_t residual, tolerance;
} fp_af_sample_t;
#ifdef Z8_FACEPRIO_HOST_TEST
/* Optional pair of raw snapshots. Without it, g_fp_host_af_in_focus is
 * an already target-qualified host result, as in the legacy harness. */
const fp_af_sample_t *g_fp_host_af_raw_pair = (const fp_af_sample_t *)0;
#endif

#ifndef PBF_462
#define PBF_462
#endif
static inline int fp_af_gid_matches(int32_t sample_gid, int32_t gid, int32_t alt_gid) {
    if (sample_gid < 0) return 0;
    return (gid >= 0 && sample_gid == gid) || (alt_gid >= 0 && sample_gid == alt_gid);
}

static PBF_462 int fp_af_same_subject_ex(const fp_af_sample_t *a, int32_t gid, int32_t alt_gid) {
    return a && fp_af_gid_matches(a->gid, gid, alt_gid) && a->ss_run == 2u &&
           (a->mode == 1u || a->mode == 2u) && a->locked == 1u && a->dot == 1u &&
           (a->verdict == 1u || a->verdict == 3u) &&
           a->tolerance > 0 && a->tolerance < INT32_MAX &&
           a->residual >= -a->tolerance && a->residual <= a->tolerance;
}

static inline fp_af_sample_t fp_af_read(unsigned pass) {
#ifdef Z8_FACEPRIO_HOST_TEST
    return g_fp_host_af_raw_pair[pass];
#else
    (void)pass;
    fp_af_sample_t a;
    a.ss_run = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_RUN_STATE;
    a.gid = fp_read_ss_selected_gid();
    /* AfService input uses 1/2, not PTP D061 0/1. */
    a.mode = *(const volatile uint32_t *)(uintptr_t)0x0A038FBC58ULL;
    a.locked = *(const volatile uint8_t *)(uintptr_t)0x0A038FD6E0ULL;
    a.verdict = *(const volatile uint32_t *)(uintptr_t)0x0A038FBED8ULL;
    a.dot = *(const volatile uint32_t *)(uintptr_t)0x0A038FBEDCULL;
    /* 40E11CBC..CDC compares these fields in native units. */
    a.residual = *(const volatile int32_t *)(uintptr_t)0x0A037DBED8ULL;
    a.tolerance = *(const volatile int32_t *)(uintptr_t)0x0A037DBCDCULL;
    return a;
#endif
}

static PBF_462 uint8_t fp_af_target_focused_ex(int32_t gid, int32_t alt_gid) {
    if (gid < 0 && alt_gid < 0) return 0u;
#ifdef Z8_FACEPRIO_HOST_TEST
    if (!g_fp_host_af_raw_pair) return g_fp_host_af_in_focus == 1u;
#endif
    fp_af_sample_t a = fp_af_read(0u);
    if (!fp_af_same_subject_ex(&a, gid, alt_gid)) return 0u;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    fp_af_sample_t b = fp_af_read(1u);
    return (uint8_t)(fp_af_same_subject_ex(&b, gid, alt_gid) &&
           b.gid == a.gid &&
           b.mode == a.mode && b.verdict == a.verdict &&
           b.residual == a.residual && b.tolerance == a.tolerance);
}

static PBF_462 uint8_t fp_af_target_focused(int32_t gid) {
    return fp_af_target_focused_ex(gid, -1);
}

static inline int fp_get_slot3_arena(void **out_va, uint32_t *out_dsp) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    return z8_xm6_c2_get_arena_dsp_va(out_va, out_dsp);
#else
    if (!g_fp_worker_host_env.slot3_arena_va) return -1;
    *out_va  = g_fp_worker_host_env.slot3_arena_va;
    *out_dsp = g_fp_worker_host_env.slot3_arena_dsp_va;
    return 0;
#endif
}

static inline const z8_facenp_dsp_ops_t *fp_dsp_ops(void) {
#ifdef Z8_FACEPRIO_HOST_TEST
    return g_fp_worker_host_env.dsp_ops;
#else
    return (const z8_facenp_dsp_ops_t *)0;
#endif
}

static inline int fp_core2_ready_for_birdnp(volatile Z8AiHubState *hub) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    (void)hub;
    uint32_t c2_st = *(const volatile uint32_t *)(uintptr_t)Z8_DSP_CORE2_STATE_VA;
    uint8_t  fw2   = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_CORE2_FW_LOADED_VA;
    uint8_t  fault = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_LOADER_FAULT_VA;
    const volatile uint32_t *mb = (const volatile uint32_t *)(uintptr_t)Z8_DSP_CORE2_MAILBOX_VA;
    int mb_idle = (mb[0] == Z8_DSP_C2_MB_IDLE_W0 && mb[1] == Z8_DSP_C2_MB_IDLE_W1 &&
                   mb[2] == Z8_DSP_C2_MB_IDLE_W2 && mb[3] == Z8_DSP_C2_MB_IDLE_W3);
    return (c2_st == 2u && fw2 == 1u && fault == 0u && mb_idle) ? 1 : 0;
#else
    if (g_fp_worker_host_env.dsp_ops != (const z8_facenp_dsp_ops_t *)0) {
        return (!hub || hub->router_core2_state == 0u || hub->router_core2_state == 2u) ? 1 : 0;
    }
    return (hub && hub->router_core2_state == 2u) ? 1 : 0;
#endif
}

/* j10: Authoritative Video Core 2 liveness check (both bare-metal HW & host test router_core2_state) */
static inline int fp_video_c2_live(volatile Z8AiHubState *hub) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    return fp_core2_ready_for_birdnp(hub);
#else
    return (hub && hub->router_core2_state == 2u) ? 1 : 0;
#endif
}

#if defined(__clang__)
__attribute__((minsize))
#endif
static FP_R116_SECTION uint32_t fp_parse_cfg_buf(
    volatile z8_faceprio_state_t *st,
    const uint8_t                *p
) {
    static const struct {
        uint8_t  c0, c1, klen, off;
        uint16_t lo, hi;
    } ktab[5] = {
        { 'm', 'o', 4u, (uint8_t)offsetof(z8_faceprio_state_t, mode),           0u,    3u     },
        { 't', 'h', 6u, (uint8_t)offsetof(z8_faceprio_state_t, sim_thresh_q15), 6554u, 30000u },
        { 'm', 'a', 6u, (uint8_t)offsetof(z8_faceprio_state_t, margin_q15),     0u,    16384u },
        { 'c', 'o', 7u, (uint8_t)offsetof(z8_faceprio_state_t, confirm_frames), 1u,    15u    },
        { 'h', 'o', 4u, (uint8_t)offsetof(z8_faceprio_state_t, hold_frames),    1u,    60u    },
    };
    uint32_t mode = Z8_FP_MODE_OFF;
    while (*p) {
        while (*p && *p <= (uint8_t)' ') p++;
        if (!*p) break;
        const uint8_t *k0 = p;
        while (*p > (uint8_t)' ' && *p != (uint8_t)'=') p++;
        uint32_t klen = (uint32_t)(p - k0);
        if (*p == (uint8_t)'=') {
            p++;
            uint32_t val = 0u, nd = 0u;
            while (*p >= (uint8_t)'0' && *p <= (uint8_t)'9') {
                if (val < 100000u) val = val * 10u + (uint32_t)(*p - (uint8_t)'0');
                nd = 1u;
                p++;
            }
            if (nd && klen >= 4u) {
                uint8_t c0 = (uint8_t)(k0[0] | 0x20u);
                uint8_t c1 = (uint8_t)(k0[1] | 0x20u);
                for (uint32_t k = 0u; k < 5u; ++k) {
                    if (ktab[k].klen == klen && ktab[k].c0 == c0 && ktab[k].c1 == c1 &&
                        val >= ktab[k].lo && val <= ktab[k].hi) {
                        if (k == 0u) mode = val;
                        else *(volatile uint32_t *)((uintptr_t)st + ktab[k].off) = val;
                        break;
                    }
                }
            }
        } else if (klen == 1u && *k0 >= (uint8_t)'0' && *k0 <= (uint8_t)'3') {
            mode = (uint32_t)(*k0 - (uint8_t)'0');
        }
        while (*p && *p != (uint8_t)'\n') p++;
    }
    return mode;
}

#if defined(__clang__)
__attribute__((minsize))
#endif
FP_R116_SECTION uint32_t z8_faceprio_cfg_load(
    char                     drive_letter,
    z8_fp_read_small_file_fn read_small_file_fn
) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    volatile uint32_t *mirror = w_mode_mirror();
    if (!st) return Z8_FP_MODE_OFF;

    fp_ensure_state_init(st);

    /* Reset tunables cleanly before applying FACEPRIO.CFG so removing a custom key reverts */
    st->sim_thresh_q15                     = Z8_FP_DEFAULT_SIM_THRESH_Q15;
    st->margin_q15                         = Z8_FP_DEFAULT_MARGIN_Q15;
    st->confirm_frames                     = Z8_FP_DEFAULT_CONFIRM_FRAMES;
    st->hold_frames                        = Z8_FP_DEFAULT_HOLD_FRAMES;
    st->reserved[Z8_FP_RES_EFF_THRESH_Q15] = 0u;

    uint32_t mode = Z8_FP_MODE_OFF;
    if (read_small_file_fn) {
        char path[64];
        _Alignas(64) uint8_t cfg_buf[256];
        fp_zero_bytes(cfg_buf, sizeof(cfg_buf));
        uint32_t got = 0u;
        fp_make_fen_path(path, drive_letter, "FACEPRIO.CFG");
        if (read_small_file_fn(path, cfg_buf, (uint32_t)(sizeof(cfg_buf) - 1u), &got) && got > 0u) {
            if (got >= (uint32_t)sizeof(cfg_buf)) got = (uint32_t)(sizeof(cfg_buf) - 1u);
            cfg_buf[got] = 0u;
            mode = fp_parse_cfg_buf(st, cfg_buf);
        }
    }

    __atomic_store_n(&st->mode, mode, __ATOMIC_RELEASE);
    if (mirror) {
        __atomic_store_n(mirror, mode, __ATOMIC_RELEASE);
    }


    /* Mode 0/1/2 need zero neural assets and zero extra heap/tasks unless requested lazily. */
    if (mode != Z8_FP_MODE_REID || !read_small_file_fn) {
        return mode;
    }

    (void)z8_faceprio_ensure_ready(drive_letter, read_small_file_fn);
    return mode;
}

static FP_463_CORE void fp_audit_gallery_facenp_trust(fp_463_tail_t *t, const Z8FaceGalleryV2 *gal, uint32_t gal_loaded, int force);

FP_EXT_SECTION int z8_faceprio_ensure_ready(
    char                     drive_letter,
    z8_fp_read_small_file_fn read_small_file_fn
) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!st || !read_small_file_fn) return 0;
    fp_ensure_state_init(st);

    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(1);
    if (!ctx) {
        return 0;
    }

    char path[64];
    uint32_t got = 0u;
    uint32_t asset_bits = st->reserved[Z8_FP_RES_ASSET_FLAGS] &
                          ~(Z8_FP_ASSET_MDL_OK | Z8_FP_ASSET_GAL_OK);

    /* 1a. Load legacy FACEMDL.BIN (exact 39,152 B 'Z8FM') into 64B-aligned heap ctx->model */
    fp_make_fen_path(path, drive_letter, "FACEMDL.BIN");
    if (read_small_file_fn(path, &ctx->model, (uint32_t)sizeof(ctx->model), &got) &&
        got == (uint32_t)sizeof(ctx->model) &&
        ctx->model.magic == Z8_FACE_MODEL_MAGIC &&
        ctx->model.version == Z8_FACE_MODEL_VERSION &&
        ctx->model.total_bytes == (uint32_t)sizeof(ctx->model)) {
        asset_bits |= Z8_FP_ASSET_MDL_OK;
    } else {
        ctx->model.magic = 0u;
    }

    /* 1b. Also enable CPU1 worker if r8-ultimate A1a / NeuPro-XL models exist on card */
    if ((asset_bits & Z8_FP_ASSET_MDL_OK) == 0u) {
        if (fp_card_file_exists(drive_letter, "FACEMDL_A1A.BIN") ||
            fp_card_file_exists(drive_letter, "FACEA1A.BIN") ||
            fp_card_file_exists(drive_letter, "FACENP.BIN")) {
            asset_bits |= Z8_FP_ASSET_MDL_OK;
        }
    }

    /* 2. Load Gallery: FACEGAL2.BIN -> power-safe backup FACEGAL2.BAK -> legacy FACEGAL.BIN
     *    r110: Preserve in-memory gallery if an unsaved auto-learned sample is pending! */
    z8_face_gallery_t *gal = w_fp_gallery();
    volatile Z8AiHubState *hub = fp_ai_hub();
    if (ctx->gal_v2_loaded && ctx->gallery_v2.magic == Z8_FACE_GALLERY_V2_MAGIC &&
        ctx->learn_save_pending != 0u) {
        asset_bits |= Z8_FP_ASSET_GAL_OK;
        st->gallery_persons = ctx->gallery_v2.person_count;
    } else {
        ctx->gal_v2_loaded = 0u;
    }

    static const char *const k_gal2_names[2] = { "FACEGAL2.BIN", "FACEGAL2.BAK" };
    for (uint32_t k = 0u; k < 2u && !ctx->gal_v2_loaded; ++k) {
        got = 0u;
        fp_make_fen_path(path, drive_letter, k_gal2_names[k]);
        if (read_small_file_fn(path, &ctx->gallery_v2, (uint32_t)sizeof(ctx->gallery_v2), &got) &&
            got == (uint32_t)sizeof(ctx->gallery_v2) &&
            z8_face_gallery_v2_verify_crc(&ctx->gallery_v2)) {
            z8_face_gallery_v2_normalize_ranks(&ctx->gallery_v2);
            ctx->gal_v2_loaded = 1u;
            asset_bits |= Z8_FP_ASSET_GAL_OK;
            st->gallery_persons = ctx->gallery_v2.person_count;
            if (gal) {
                (void)z8_face_gallery_v2_to_v1(&ctx->gallery_v2, gal);
            }
        }
    }
    if (!ctx->gal_v2_loaded && gal) {
        got = 0u;
        fp_make_fen_path(path, drive_letter, "FACEGAL.BIN");
        if (read_small_file_fn(path, gal, (uint32_t)sizeof(*gal), &got) &&
            got == (uint32_t)sizeof(*gal) &&
            gal->magic == Z8_FACE_GALLERY_MAGIC &&
            gal->version == Z8_FACE_GALLERY_VERSION &&
            gal->person_count <= Z8_FACE_MAX_PERSONS) {
            asset_bits |= Z8_FP_ASSET_GAL_OK;
            st->gallery_persons = gal->person_count;
            if (z8_face_gallery_v2_from_v1(gal, &ctx->gallery_v2)) {
                z8_face_gallery_v2_normalize_ranks(&ctx->gallery_v2);
                ctx->gal_v2_loaded = 1u;
            }
        } else {
            gal->magic = 0u;
            st->gallery_persons = 0u;
        }
    }
    /* Always initialize an empty valid GalleryV2 in memory so on-camera enrollment can start cleanly! */
    if (!ctx->gal_v2_loaded) {
        z8_face_gallery_v2_init(&ctx->gallery_v2, Z8_FACE_EMBED_DIM, 0u);
        ctx->gal_v2_loaded = 1u;
        st->gallery_persons = 0u;
    }
    if (hub) {
        hub->gallery_v2_va = (uint64_t)(uintptr_t)&ctx->gallery_v2;
    }
    fp_cand_cache_clear(&ctx->t463);
    fp_audit_gallery_facenp_trust(&ctx->t463, &ctx->gallery_v2, ctx->gal_v2_loaded, 1);
    fp_sync_person_mirror(ctx, fp_ai_ui(), hub);

    w_dmb_ishst();
    st->reserved[Z8_FP_RES_ASSET_FLAGS] = asset_bits;

    /* Start CPU1 worker if ANY Re-ID model exists (even if gallery is currently 0 persons so
     * on-camera registration can capture & enroll the very first VIP without rebooting!). */
    if ((asset_bits & Z8_FP_ASSET_MDL_OK) != 0u) {
        st->active_backend = Z8_FP_BACKEND_ARM_NEON;
        (void)z8_faceprio_worker_start_once();
        return 1;
    }
    return 0;
}

FP_463_FV int z8_faceprio_process_gal_ops(void) {
    volatile Z8AiUiState *ui = fp_ai_ui();
    if (!ui) return 0;
    uint32_t op = __atomic_exchange_n(&ui->pending_gal_op, Z8_GAL_OP_NONE, __ATOMIC_ACQ_REL);
    if (op == Z8_GAL_OP_NONE) return 0;
    uint32_t arg = __atomic_load_n(&ui->pending_gal_arg, __ATOMIC_ACQUIRE);

    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
    if (!ctx || !ctx->gal_v2_loaded) return 0;

    if (z8_face_gallery_v2_apply_op(&ctx->gallery_v2, op, arg)) {
        /* Keep per-person FACENP fingerprint trust mask (reserved[1]) in lockstep with reorder/delete */
        if (ctx->gallery_v2.reserved[0] != 0u && arg < 8u && op >= 2u && op <= 5u) {
            uint32_t m = ctx->gallery_v2.reserved[1] & 0xFFu;
            uint32_t lo = (1u << arg) - 1u;
            if (op == 5u) {
                m = (m & lo) | ((m >> 1u) & ~lo);
            } else if (op == 4u) {
                m = (m & ~(lo | (1u << arg))) | ((m & lo) << 1u) | ((m >> arg) & 1u);
            } else {
                uint32_t j = (op == 2u) ? (arg - 1u) : (arg + 1u);
                if (j < 8u && (((m >> arg) ^ (m >> j)) & 1u)) m ^= (1u << arg) | (1u << j);
            }
            ctx->gallery_v2.reserved[1] = m & 0xFFu;
            z8_face_gallery_v2_seal_crc(&ctx->gallery_v2);
        }
        fp_cand_cache_clear(&ctx->t463);
        fp_audit_gallery_facenp_trust(&ctx->t463, &ctx->gallery_v2, ctx->gal_v2_loaded, 1);
        volatile z8_faceprio_state_t *st = w_fp_state();
        fp_clear_dv_mbox(w_dv_mbox());
        if (st) {
            st->gallery_persons = ctx->gallery_v2.person_count;
            st->hyst_active_gid = -1;
            st->hyst_pending_gid = -1;
            st->hyst_hold_remaining = 0u;
            st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = 255u;
        }
        z8_face_gallery_t *gal = w_fp_gallery();
        if (gal) {
            (void)z8_face_gallery_v2_to_v1(&ctx->gallery_v2, gal);
        }
        /* Lock-step mirror gallery op onto Z8FaceVault thumbnails + BMP dirty flags */
        volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
        if (vc && vc->magic == Z8_FACE_VAULT_CTRL_MAGIC) {
            vc->insp_del_err = 0u;
            Z8FaceVault *v = z8_face_vault_get(0);
            if (v) {
                uint64_t bmask = 0ULL;
                if (z8_face_vault_apply_op(v, op, arg, &bmask)) {
                    vc->bmp_dirty_mask |= bmask;
                    __atomic_store_n(&vc->vault_dirty_gen, vc->vault_dirty_gen + 1u, __ATOMIC_RELEASE);
                }
            }
            __atomic_store_n(&vc->insp_dirty_seq, vc->insp_dirty_seq + 1u, __ATOMIC_RELEASE);
        }
        fp_sync_person_mirror(ctx, ui, fp_ai_hub());
        __atomic_fetch_add(&ui->gal_ops_done, 1u, __ATOMIC_RELAXED);
        z8_enroll_shared_state()->check_result=0u;
        __atomic_fetch_add(&ui->fp_gallery_dirty_gen, 1u, __ATOMIC_RELEASE);
#if !defined(Z8_FACEPRIO_HOST_TEST)
        __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask,
                          Z8_NF_SAVE_FACEGAL | Z8_NF_SAVE_FACEVAULT, __ATOMIC_RELEASE);
#endif
        return 1;
    }
    if (op == Z8_GAL_OP_DEL_SAMPLE) {
        volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
        if (vc && vc->magic == Z8_FACE_VAULT_CTRL_MAGIC) {
            vc->insp_del_err = 1u;
            __atomic_store_n(&vc->insp_dirty_seq, vc->insp_dirty_seq + 1u, __ATOMIC_RELEASE);
        }
    }
    return 0;
}

FP_EXT_SECTION int z8_faceprio_copy_gallery_v2(void *dst_17024b) {
    if (!dst_17024b) return 0;
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
    if (!ctx || !ctx->gal_v2_loaded || !z8_face_gallery_v2_verify_crc(&ctx->gallery_v2)) {
        return 0;
    }
    uint32_t *dst = (uint32_t *)dst_17024b;
    const uint32_t *src = (const uint32_t *)&ctx->gallery_v2;
    uint32_t nw = (uint32_t)(sizeof(Z8FaceGalleryV2) / 4u);
    for (uint32_t i = 0u; i < nw; ++i) dst[i] = src[i];
    ctx->learn_save_pending = 0u;
    return 1;
}

/* 4.63 Anti-Starvation Candidate Picker (leaf function, zero stack spills!):
 *   - Eliminates rank0_steady 1-ROI starvation: when cand_count >= 2 && act_gid >= 0,
 *     interleaves act_gid (even parity) and rotating other faces (odd parity) even when
 *     act_rank == 0 or max_copy == 1 or 300 us lock budget aborts Slot 1.
 *   - Cold acquisition (act_gid < 0 && cand_count >= 2): prioritizes uncached visible faces
 *     so all min(cand_count, 4) faces get fresh cand_cache entries before publishing! */
static FP_463_PBF uint32_t fp_select_top_candidates(
    volatile const z8_faceprio_state_t *st,
    const z8_fp_worker_ctx_t           *ctx,
    const z8_face_geom_result_t        *geom_res,
    uint32_t                            cand_count,
    uint32_t                            max_copy,
    uint32_t                            out_indices[Z8_FP_MAX_COPY_NORMAL]
) {
    if (cand_count == 0u || max_copy == 0u) return 0u;
    if (max_copy > Z8_FP_MAX_COPY_NORMAL) max_copy = Z8_FP_MAX_COPY_NORMAL;

    int32_t pri_gid = fp_read_ss_selected_gid();
    if (pri_gid < 0) pri_gid = st->last_orig_primary_gid;
    if (pri_gid < 0) pri_gid = st->hyst_active_gid;

    int32_t areas[Z8_FP_MAX_ROIS_PER_TICK];
    uint32_t ord[Z8_FP_MAX_ROIS_PER_TICK];
    for (uint32_t i = 0u; i < cand_count; ++i) {
        int32_t w = geom_res[i].face_lv.x1 - geom_res[i].face_lv.x0;
        int32_t h = geom_res[i].face_lv.y1 - geom_res[i].face_lv.y0;
        int32_t a = (pri_gid >= 0 && geom_res[i].group_id == pri_gid)
                  ? 0x7FFFFFFF : (((w > 0) ? w : 1) * ((h > 0) ? h : 1));
        areas[i] = a;
        uint32_t pos = i;
        while (pos > 0u && areas[ord[pos - 1u]] < a) {
            ord[pos] = ord[pos - 1u];
            pos--;
        }
        ord[pos] = i;
    }
    uint32_t idx0 = ord[0];
    if (cand_count == 1u) { out_indices[0] = idx0; return 1u; }

    const fp_463_tail_t *t = &ctx->t463;
    uint32_t rem_cnt = cand_count - 1u;
    int32_t act_gid  = st->hyst_active_gid;
    int32_t pend_gid = st->hyst_pending_gid;
    if (pend_gid < 0 && act_gid < 0 && ctx->last_matched_gid >= 0 && ctx->multi_sweep_rem == 0u) {
        pend_gid = ctx->last_matched_gid;
    }
    uint32_t cur = (uint32_t)ctx->rr_cand_cursor;
    int single_lim = (max_copy == 1u || ctx->last_budget_aborted != 0u);
    uint32_t s0 = idx0, s1 = ord[1u + (cur % rem_cnt)];

    if ((st->flags & Z8_FP_FLAG_DIAG_DISABLE_R124_SWEEP) != 0u) {
        if (act_gid >= 0 && geom_res[idx0].group_id != act_gid) {
            for (uint32_t k = 1u; k < cand_count; ++k) {
                if (geom_res[ord[k]].group_id == act_gid) { s1 = ord[k]; break; }
            }
        }
        goto emit;
    }

    int32_t pi = -1, ai = -1;
    int32_t b0 = -1, b1 = -1;
    for (uint32_t i = 0u; i < cand_count; ++i) {
        if (pend_gid >= 0 && geom_res[i].group_id == pend_gid) pi = (int32_t)i;
        if (act_gid  >= 0 && geom_res[i].group_id == act_gid)  ai = (int32_t)i;
        if (ctx->p0_boost_gids[0] >= 0 && geom_res[i].group_id == ctx->p0_boost_gids[0]) b0 = (int32_t)i;
        if (ctx->p0_boost_gids[1] >= 0 && geom_res[i].group_id == ctx->p0_boost_gids[1]) b1 = (int32_t)i;
    }
    if (b0 >= 0 && (ctx->p0_reid.cross_window_active != 0u ||
                    ctx->p0_reid.state == (uint8_t)P0_STATE_CONFLICT_PAUSE)) {
        if (b1 >= 0 && b1 != b0) {
            int flip_b = single_lim && ((t->rr_interleave_parity & 1u) != 0u);
            s0 = flip_b ? (uint32_t)b1 : (uint32_t)b0;
            s1 = flip_b ? (uint32_t)b0 : (uint32_t)b1;
            goto emit;
        }
        s0 = (uint32_t)b0;
        s1 = ((uint32_t)b0 != idx0) ? idx0 : ord[1];
        goto emit;
    }
    if (pi >= 0) {
        uint32_t u = (uint32_t)pi;
        if (single_lim) { s0 = u; s1 = (u != idx0) ? idx0 : ord[1]; goto emit; }
        if (u != idx0)  { s1 = u; goto emit; }
    }
    if (ai >= 0) {
        uint32_t u = (uint32_t)ai;
        uint32_t want = cur % rem_cnt, alt = (u != idx0) ? idx0 : ord[1];
        for (uint32_t k = 0u, seen = 0u; k < cand_count; ++k) {
            if (ord[k] != u && seen++ == want) { alt = ord[k]; break; }
        }
        int flip = single_lim && ((t->rr_interleave_parity & 1u) != 0u);
        s0 = flip ? alt : u;
        s1 = flip ? u   : alt;
        goto emit;
    }

    int32_t u0 = -1, u1 = -1;
    for (uint32_t k = 0u; k < cand_count; ++k) {
        int32_t g = geom_res[ord[k]].group_id;
        int cached = 0;
        for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
            if (t->cand_cache[c].valid && t->cand_cache[c].gid == g &&
                (t->cand_cache[c].flags & Z8_FP_FTF_TORN) == 0u) {
                cached = 1; break;
            }
        }
        if (!cached) {
            if (u0 < 0) u0 = (int32_t)ord[k];
            else { u1 = (int32_t)ord[k]; break; }
        }
    }
    if (u0 >= 0) {
        s0 = (uint32_t)u0;
        s1 = (u1 >= 0) ? (uint32_t)u1 : (((uint32_t)u0 == idx0) ? ord[1] : idx0);
    } else if (single_lim) {
        s0 = ord[cur % cand_count];
        s1 = ord[(cur + 1u) % cand_count];
    }

emit:
    out_indices[0] = s0;
    if (max_copy == 1u) return 1u;
    out_indices[1] = s1;
    return 2u;
}

static FP_R116_SECTION void fp_cv_to_lv_crop_req(
    const z8_face_coord_cfg_t *cfg,
    int32_t                    cv_cx,
    int32_t                    cv_cy,
    int32_t                    cv_w,
    int32_t                    cv_h,
    z8_face_crop_req_t        *out_req
) {
    int32_t cw = (cfg->cv_w > 0) ? cfg->cv_w : 384;
    int32_t ch = (cfg->cv_crop_h > 0) ? cfg->cv_crop_h : 256;
    int32_t lv_cx = (cv_cx * cfg->lv_w + (cw >> 1)) / cw;
    int32_t lv_cy = cfg->lv_crop_y0 +
                    (((cv_cy - cfg->cv_crop_y0) * cfg->lv_crop_h + (ch >> 1)) / ch);
    int32_t lv_w  = (cv_w * cfg->lv_w + (cw >> 1)) / cw;
    int32_t lv_h  = (cv_h * cfg->lv_crop_h + (ch >> 1)) / ch;
    if (lv_w < 24) lv_w = 24;
    if (lv_h < 24) lv_h = 24;
    int32_t side = (lv_w > lv_h) ? lv_w : lv_h;
    int32_t cx_adj = lv_cx;
    int32_t cy_adj = lv_cy;
    if (cfg->rot_mode == 2u) {
        cx_adj = lv_cx + ((lv_w * Z8_FP_FACEIND_UP_SHIFT_PCT) / 100);
    } else if (cfg->rot_mode == 1u) {
        cx_adj = lv_cx - ((lv_w * Z8_FP_FACEIND_UP_SHIFT_PCT) / 100);
    } else {
        cy_adj = lv_cy - ((lv_h * Z8_FP_FACEIND_UP_SHIFT_PCT) / 100);
    }
    int32_t half = (side + 1) >> 1;
    out_req->x0 = fp_clamp_i32(cx_adj - half, 0, cfg->lv_w - 16);
    out_req->y0 = fp_clamp_i32(cy_adj - half, 0, cfg->lv_h - 16);
    out_req->x1 = fp_clamp_i32(cx_adj + half, out_req->x0 + 16, cfg->lv_w);
    out_req->y1 = fp_clamp_i32(cy_adj + half, out_req->y0 + 16, cfg->lv_h);
    out_req->has_eyes = 0;
    out_req->leye_x = out_req->leye_y = 0;
    out_req->reye_x = out_req->reye_y = 0;
}

static FP_R124_HIL_FP_SEC int fp_enroll_rotate_nv12_slot(
    const z8_fp_roi_slot_t *src,
    z8_fp_roi_slot_t       *dst,
    uint8_t                 rot_mode
);

#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
static __attribute__((section(".r463_ext"), noinline, minsize)) void fp_roi_unrot_q12(
#else
static void fp_roi_unrot_q12(
#endif
    const z8_fp_roi_slot_t *slot,
    int64_t                 u_q12,
    int64_t                 v_q12,
    int64_t                *out_rx_q12,
    int64_t                *out_ry_q12
) {
    if (slot->rot_mode == 1u) {
        *out_rx_q12 = v_q12;
        *out_ry_q12 = (((int64_t)slot->roi_w - 1LL) << 12) - u_q12;
    } else if (slot->rot_mode == 2u) {
        *out_rx_q12 = (((int64_t)slot->roi_h - 1LL) << 12) - v_q12;
        *out_ry_q12 = u_q12;
    } else {
        *out_rx_q12 = u_q12;
        *out_ry_q12 = v_q12;
    }
}

static FP_463_FS void fp_umeyama_pts_to_cv(
    const z8_fp_roi_slot_t    *slot,
    const z8_face_coord_cfg_t *cfg,
    const int16_t             *lm5_v2_q12,
    const z8_sim_xform_q12_t  *xf,
    int64_t                    lm_h,
    uint32_t                   npts,
    int32_t                   *px,
    int32_t                   *py
) {
    for (uint32_t p = 0u; p < npts; ++p) {
        int64_t ox_q12 = (int64_t)lm5_v2_q12[2u * p + 0u] * 96LL;
        int64_t oy_q12 = (int64_t)lm5_v2_q12[2u * p + 1u] * lm_h;
        int64_t u_q12 = (int64_t)xf->tx_q12 +
            (((int64_t)xf->a_q12 * ox_q12 - (int64_t)xf->b_q12 * oy_q12) >> 12);
        int64_t v_q12 = (int64_t)xf->ty_q12 +
            (((int64_t)xf->b_q12 * ox_q12 + (int64_t)xf->a_q12 * oy_q12) >> 12);
        int64_t sx_q12 = u_q12, sy_q12 = v_q12;
        fp_roi_unrot_q12(slot, u_q12, v_q12, &sx_q12, &sy_q12);
        int64_t lv_x_q12 = ((int64_t)slot->roi_rx0 << 12) + sx_q12 * (int64_t)slot->roi_step;
        int64_t lv_y_q12 = ((int64_t)slot->roi_ry0 << 12) + sy_q12 * (int64_t)slot->roi_step;
        fp_lv_q12_to_cv(cfg, lv_x_q12, lv_y_q12, &px[p], &py[p]);
    }
}

static FP_463_ENRU int fp_dv_any_db_face_near(
    const z8_face_geom_result_t *geom_res,
    uint32_t                     cand_count,
    const z8_face_coord_cfg_t   *cfg,
    int32_t                      dv_cx,
    int32_t                      dv_cy,
    int32_t                      tol_x,
    int32_t                      tol_y
) {
    for (uint32_t g = 0u; g < cand_count; ++g) {
        int32_t gcx = 0, gcy = 0;
        int64_t m_lvx = ((int64_t)(geom_res[g].face_lv.x0 + geom_res[g].face_lv.x1) << 11);
        int64_t m_lvy = ((int64_t)(geom_res[g].face_lv.y0 + geom_res[g].face_lv.y1) << 11);
        fp_lv_q12_to_cv(cfg, m_lvx, m_lvy, &gcx, &gcy);
        int32_t dx = gcx - dv_cx; if (dx < 0) dx = -dx;
        int32_t dy = gcy - dv_cy; if (dy < 0) dy = -dy;
        if (dx <= tol_x && dy <= tol_y) return 1;
    }
    return 0;
}

static FP_P0_REID_SEC void fp_collect_l5_eye_entry(
    const z8_subject_db_t     *db,
    const z8_nv12_frame_t     *roi_frame,
    const z8_fp_roi_slot_t    *slot,
    const z8_face_coord_cfg_t *cfg,
    int                        has_fn96_lm,
    const int16_t             *lm5_v2_q12,
    const z8_sim_xform_q12_t  *xf,
    int                        has_l5_lm,
    const int32_t              lm_q8[10],
    z8_fp_l5_eye_entry_t      *out
) {
    if (!out || !slot || !cfg || slot->group_id < 0 || slot->tear_flag != 0u) return;
    if (!has_l5_lm && !(has_fn96_lm && xf && xf->valid != 0)) return;

    int32_t px[5], py[5];
    int32_t l5_px[5], l5_py[5];
    int have_l5_cv = 0, have_fn_cv = 0;

    if (has_l5_lm) {
        for (uint32_t p = 0u; p < 5u; ++p) {
            int64_t u_q12 = (int64_t)lm_q8[2u * p + 0u] << 4;
            int64_t v_q12 = (int64_t)lm_q8[2u * p + 1u] << 4;
            int64_t sx_q12 = u_q12, sy_q12 = v_q12;
            fp_roi_unrot_q12(slot, u_q12, v_q12, &sx_q12, &sy_q12);
            int64_t lv_x_q12 = ((int64_t)slot->roi_rx0 << 12) + sx_q12 * (int64_t)slot->roi_step;
            int64_t lv_y_q12 = ((int64_t)slot->roi_ry0 << 12) + sy_q12 * (int64_t)slot->roi_step;
            fp_lv_q12_to_cv(cfg, lv_x_q12, lv_y_q12, &l5_px[p], &l5_py[p]);
        }
        have_l5_cv = 1;
    }
    if (has_fn96_lm && lm5_v2_q12 && xf && xf->valid != 0) {
        fp_umeyama_pts_to_cv(slot, cfg, lm5_v2_q12, xf, (has_fn96_lm > 1) ? (int64_t)has_fn96_lm : 64LL, 5u, px, py);
        have_fn_cv = 1;
    } else if (have_l5_cv) {
        for (uint32_t p = 0u; p < 5u; ++p) { px[p] = l5_px[p]; py[p] = l5_py[p]; }
    } else {
        return;
    }

    int32_t em_x = (px[0] + px[1]) >> 1;
    int32_t em_y = (py[0] + py[1]) >> 1;
    int32_t mm_x = (px[3] + px[4]) >> 1;
    int32_t mm_y = (py[3] + py[4]) >> 1;
    int32_t dx = px[1] - px[0]; if (dx < 0) dx = -dx;
    int32_t dy = py[1] - py[0]; if (dy < 0) dy = -dy;
    int32_t iod = (dx >= dy) ? (dx + (dy >> 1)) : (dy + (dx >> 1));
    int32_t em_h = (slot->rot_mode == 2u) ? (em_x - mm_x)
                 : (slot->rot_mode == 1u) ? (mm_x - em_x)
                                          : (mm_y - em_y);
    int32_t nose_v = (slot->rot_mode == 2u) ? (em_x - px[2])
                   : (slot->rot_mode == 1u) ? (px[2] - em_x)
                                            : (py[2] - em_y);
    int32_t em_lim = (slot->rot_mode != 0u) ? (cfg->cv_w >> 1) : (cfg->cv_h >> 1);
    if (iod < 4 || em_h < 4 || iod > (cfg->cv_w >> 1) || em_h > em_lim) return;
    if (px[0] < 0 || px[0] >= cfg->cv_w || py[0] < 0 || py[0] >= cfg->cv_h ||
        px[1] < 0 || px[1] >= cfg->cv_w || py[1] < 0 || py[1] >= cfg->cv_h) return;

    int32_t d_le = (slot->rot_mode != 0u) ? (py[2] - py[0]) : (px[2] - px[0]);
    int32_t d_re = (slot->rot_mode != 0u) ? (py[1] - py[2]) : (px[1] - px[2]);
    if (d_le < 0) d_le = -d_le;
    if (d_re < 0) d_re = -d_re;
    uint32_t pick_r = (d_re > d_le) ? 1u : 0u;

    /* High-confidence rescue gate: valid 5-pt proportions + nose between eyes & mouth
     * + optional FACENP<->LAND5 agreement + non-flat near-eye Y contrast (blocks glare). */
    int rescue_ok = (iod >= 8 &&
                     em_h * 10 >= iod * 6 && em_h * 10 <= iod * 22 &&
                     nose_v * 100 >= em_h * 15 && nose_v * 100 <= em_h * 85) ? 1 : 0;
    if (rescue_ok && have_fn_cv && have_l5_cv) {
        int32_t cdx = px[pick_r] - l5_px[pick_r]; if (cdx < 0) cdx = -cdx;
        int32_t cdy = py[pick_r] - l5_py[pick_r]; if (cdy < 0) cdy = -cdy;
        int32_t agree_tol = (iod >> 1) + 4;
        if (cdx + cdy > agree_tol) rescue_ok = 0;
    }
    if (rescue_ok && roi_frame && roi_frame->y_plane && has_l5_lm) {
        int32_t rx = (lm_q8[2u * pick_r + 0u] + 128) >> 8;
        int32_t ry = (lm_q8[2u * pick_r + 1u] + 128) >> 8;
        int32_t rw = (int32_t)roi_frame->width, rh = (int32_t)roi_frame->height;
        if (rx >= 2 && rx < rw - 2 && ry >= 2 && ry < rh - 2) {
            uint32_t sum = 0u, sum2 = 0u;
            for (int32_t oy = -2; oy <= 2; ++oy) {
                const uint8_t *row = roi_frame->y_plane + (uint32_t)(ry + oy) * roi_frame->y_stride;
                for (int32_t ox = -2; ox <= 2; ++ox) {
                    uint32_t v = (uint32_t)row[rx + ox];
                    sum += v; sum2 += v * v;
                }
            }
            /* var * 625 = 25 * sum2 - sum^2; std >= 12 <=> var >= 144 <=> 25*sum2 - sum^2 >= 90000 */
            int64_t var_num = 25LL * (int64_t)sum2 - (int64_t)sum * (int64_t)sum;
            if (var_num < 90000LL) rescue_ok = 0;
        }
    }

    uint16_t gen16 = 0u;
    int16_t  ref_fcx = 0, ref_fcy = 0;
    uint8_t  has_fref = 0u;
    if (db) {
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
            if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE && db->groups[g].group_id == slot->group_id) {
                gen16 = (uint16_t)db->groups[g].generation_id;
                int8_t fsl = db->groups[g].part_slot[Z8_CAT_FACE_IND];
                if (fsl >= 0 && fsl < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                    const z8_subject_part_t *fp = &db->banks[Z8_CAT_FACE_IND].parts[(uint32_t)fsl];
                    if (fp->state == Z8_SUBJ_STATE_ACTIVE && fp->expired_flag == 0u) {
                        z8_rect16_t fr = z8_part_get_rect(fp);
                        if (fr.w >= 8 && fr.h >= 8) {
                            ref_fcx = fr.x; ref_fcy = fr.y; has_fref = 1u;
                        }
                    }
                }
                break;
            }
        }
    }
    int32_t fl_w = (cfg->cv_w * 3 + 63) >> 6;
    if (fl_w < 12) fl_w = 12;
    int32_t ew = fp_clamp_i32(iod >> 1, fl_w, cfg->cv_w >> 2);

    out->gid      = slot->group_id;
    out->frame_id = db ? db->frame_id : 0u;
    out->gen16    = gen16;
    out->flags    = (uint8_t)(Z8_FP_L5_FL_VALID |
                              (pick_r ? Z8_FP_L5_FL_NEAR_RIGHT : 0u) |
                              (rescue_ok ? Z8_FP_L5_FL_RESCUE_OK : 0u) |
                              (has_fref ? Z8_FP_L5_FL_HAS_FACE_REF : 0u));
    out->rot_mode = slot->rot_mode;
    out->leye_cx  = (int16_t)px[0];
    out->leye_cy  = (int16_t)py[0];
    out->reye_cx  = (int16_t)px[1];
    out->reye_cy  = (int16_t)py[1];
    out->near_cx  = (int16_t)px[pick_r];
    out->near_cy  = (int16_t)py[pick_r];
    out->face_cx  = ref_fcx;
    out->face_cy  = ref_fcy;
    out->eye_dim  = (int16_t)ew;
    out->iod_px   = (uint16_t)iod;
}

static FP_P0_REID_SEC void fp_publish_l5_eye_mbox(
    volatile z8_fp_l5_eye_mbox_t *mb,
    uint32_t                      frame_id,
    const z8_fp_l5_eye_entry_t   *cands,
    uint32_t                      cand_n,
    int32_t                       pri_gid
) {
    (void)pri_gid;
    if (!mb || !cands || cand_n == 0u) return;

    /* Check if this tick produced at least one valid entry */
    uint32_t valid_new = 0u;
    for (uint32_t i = 0u; i < cand_n; ++i) {
        if ((cands[i].flags & Z8_FP_L5_FL_VALID) != 0u && cands[i].gid >= 0) valid_new++;
    }
    if (valid_new == 0u) return;

    /* Copy existing valid entries (upsert by gid so round-robin multi-face ticks never wipe g1!) */
    z8_fp_l5_eye_entry_t merged[Z8_FP_L5_EYE_MAX_SLOTS];
    uint32_t m_cnt = 0u;
    if (mb->magic == Z8_FP_L5_EYE_MAGIC && mb->count <= Z8_FP_L5_EYE_MAX_SLOTS) {
        for (uint32_t k = 0u; k < (uint32_t)mb->count; ++k) {
            z8_fp_l5_eye_entry_t ex = mb->entries[k];
            if ((ex.flags & Z8_FP_L5_FL_VALID) == 0u || ex.gid < 0) continue;
            if (frame_id != 0u && ex.frame_id != 0u) {
                int32_t age = (int32_t)(frame_id - ex.frame_id);
                if (age < -4 || age > 90) continue;
            }
            merged[m_cnt++] = ex;
        }
    }

    for (uint32_t i = 0u; i < cand_n; ++i) {
        if ((cands[i].flags & Z8_FP_L5_FL_VALID) == 0u || cands[i].gid < 0) continue;
        z8_fp_l5_eye_entry_t ne = cands[i];
        ne.frame_id = frame_id;
        int found = -1;
        for (uint32_t k = 0u; k < m_cnt; ++k) {
            if (merged[k].gid == ne.gid) { found = (int)k; break; }
        }
        if (found >= 0) {
            merged[found] = ne;
        } else if (m_cnt < Z8_FP_L5_EYE_MAX_SLOTS) {
            merged[m_cnt++] = ne;
        } else {
            /* Evict oldest entry by frame_id */
            uint32_t oldest = 0u;
            for (uint32_t k = 1u; k < m_cnt; ++k) {
                if ((int32_t)(merged[k].frame_id - merged[oldest].frame_id) < 0) oldest = k;
            }
            merged[oldest] = ne;
        }
    }

    uint32_t s = __atomic_load_n(&mb->seq, __ATOMIC_RELAXED);
    if ((s & 1u) != 0u) s++;
    __atomic_store_n(&mb->seq, s + 1u, __ATOMIC_RELEASE);
    w_dmb_ishst();
    mb->magic    = Z8_FP_L5_EYE_MAGIC;
    mb->frame_id = frame_id;
    mb->count    = (uint8_t)m_cnt;
    mb->_pad[0]  = 0u; mb->_pad[1] = 0u; mb->_pad[2] = 0u;
    for (uint32_t k = 0u; k < Z8_FP_L5_EYE_MAX_SLOTS; ++k) {
        if (k < m_cnt) {
            mb->entries[k] = merged[k];
        } else {
            mb->entries[k].gid   = -1;
            mb->entries[k].flags = 0u;
        }
    }
    w_dmb_ishst();
    __atomic_store_n(&mb->seq, s + 2u, __ATOMIC_RELEASE);
}

static FP_R116_SECTION void fp_slot_to_cv_face_eye(
    const z8_fp_roi_slot_t     *slot,
    const z8_face_coord_cfg_t  *cfg,
    int                         has_fn96_lm,
    const int16_t               lm5_v2_q12[10],
    const z8_sim_xform_q12_t   *xf,
    int                         has_l5_lm,
    const int32_t               lm_q8[10],
    int16_t                    *out_cx,
    int16_t                    *out_cy,
    int16_t                    *out_w,
    int16_t                    *out_h,
    uint8_t                    *out_has_eye,
    int16_t                    *out_eye_cx,
    int16_t                    *out_eye_cy,
    int16_t                    *out_eye_w,
    int16_t                    *out_eye_h
) {
    *out_has_eye = 0u;
    *out_eye_cx = *out_eye_cy = *out_eye_w = *out_eye_h = 0;

    int32_t px[5], py[5];
    int have_5pt = 0;
    if (has_fn96_lm && xf && xf->valid != 0) {
        fp_umeyama_pts_to_cv(slot, cfg, lm5_v2_q12, xf, (has_fn96_lm > 1) ? (int64_t)has_fn96_lm : 64LL, 5u, px, py);
        have_5pt = 1;
    } else if (has_l5_lm) {
        for (uint32_t p = 0u; p < 5u; ++p) {
            int64_t u_q12 = (int64_t)lm_q8[2u * p + 0u] << 4;
            int64_t v_q12 = (int64_t)lm_q8[2u * p + 1u] << 4;
            int64_t sx_q12 = u_q12, sy_q12 = v_q12;
            fp_roi_unrot_q12(slot, u_q12, v_q12, &sx_q12, &sy_q12);
            int64_t lv_x_q12 = ((int64_t)slot->roi_rx0 << 12) + sx_q12 * (int64_t)slot->roi_step;
            int64_t lv_y_q12 = ((int64_t)slot->roi_ry0 << 12) + sy_q12 * (int64_t)slot->roi_step;
            fp_lv_q12_to_cv(cfg, lv_x_q12, lv_y_q12, &px[p], &py[p]);
        }
        have_5pt = 1;
    }

    if (have_5pt) {
        int32_t em_x = (px[0] + px[1]) >> 1;
        int32_t em_y = (py[0] + py[1]) >> 1;
        int32_t mm_x = (px[3] + px[4]) >> 1;
        int32_t mm_y = (py[3] + py[4]) >> 1;
        int32_t dx = px[1] - px[0]; if (dx < 0) dx = -dx;
        int32_t dy = py[1] - py[0]; if (dy < 0) dy = -dy;
        int32_t iod = (dx >= dy) ? (dx + (dy >> 1)) : (dy + (dx >> 1));
        int32_t em_h = (slot->rot_mode == 2u) ? (em_x - mm_x)
                     : (slot->rot_mode == 1u) ? (mm_x - em_x)
                                              : (mm_y - em_y);
        int32_t em_lim = (slot->rot_mode != 0u) ? (cfg->cv_w >> 1) : (cfg->cv_h >> 1);
        if (iod >= 3 && em_h >= 2 && iod <= (cfg->cv_w >> 1) && em_h <= em_lim) {
            int32_t s1 = (iod * 23 + 5) / 10;
            int32_t s2 = (em_h * 26 + 5) / 10;
            int32_t side = (s1 > s2) ? s1 : s2;
            side = fp_clamp_i32(side, 16, cfg->cv_h >> 1);
            *out_cx = (int16_t)fp_clamp_i32((em_x + px[2] + mm_x + 1) / 3, 8, cfg->cv_w - 8);
            *out_cy = (int16_t)fp_clamp_i32((em_y + mm_y) >> 1, 8, cfg->cv_h - 8);
            *out_w  = (int16_t)side;
            *out_h  = (int16_t)side;

            int32_t d_le = (slot->rot_mode != 0u) ? (py[2] - py[0]) : (px[2] - px[0]);
            int32_t d_re = (slot->rot_mode != 0u) ? (py[1] - py[2]) : (px[1] - px[2]);
            if (d_le < 0) d_le = -d_le;
            if (d_re < 0) d_re = -d_re;
            uint32_t pick_r = (d_re > d_le) ? 1u : 0u;
            int32_t fl_w = (cfg->cv_w * 3 + 63) >> 6;
            if (fl_w < 12) fl_w = 12;
            int32_t ew = fp_clamp_i32(iod >> 1, fl_w, cfg->cv_w >> 2);
            *out_has_eye = 1u;
            *out_eye_cx  = (int16_t)px[pick_r];
            *out_eye_cy  = (int16_t)py[pick_r];
            *out_eye_w   = (int16_t)ew;
            *out_eye_h   = (int16_t)ew;
            return;
        }
    }

    /* Rectangle endpoints are half-open. Reflect edges at N, pixel centers at N-1. */
    int32_t x0 = slot->local_req.x0, x1 = slot->local_req.x1;
    int32_t y0 = slot->local_req.y0, y1 = slot->local_req.y1;
    if (slot->rot_mode == 1u) {
        x0 = slot->local_req.y0;
        x1 = slot->local_req.y1;
        y0 = (int32_t)slot->roi_w - slot->local_req.x1;
        y1 = (int32_t)slot->roi_w - slot->local_req.x0;
    } else if (slot->rot_mode == 2u) {
        x0 = (int32_t)slot->roi_h - slot->local_req.y1;
        x1 = (int32_t)slot->roi_h - slot->local_req.y0;
        y0 = slot->local_req.x0;
        y1 = slot->local_req.x1;
    }
    int64_t rx0_q12 = (int64_t)x0 * 4096, rx1_q12 = (int64_t)x1 * 4096;
    int64_t ry0_q12 = (int64_t)y0 * 4096, ry1_q12 = (int64_t)y1 * 4096;
    int64_t lvx0_q12 = ((int64_t)slot->roi_rx0 << 12) + rx0_q12 * (int64_t)slot->roi_step;
    int64_t lvy0_q12 = ((int64_t)slot->roi_ry0 << 12) + ry0_q12 * (int64_t)slot->roi_step;
    int64_t lvx1_q12 = ((int64_t)slot->roi_rx0 << 12) + rx1_q12 * (int64_t)slot->roi_step;
    int64_t lvy1_q12 = ((int64_t)slot->roi_ry0 << 12) + ry1_q12 * (int64_t)slot->roi_step;
    int32_t cx0, cy0, cx1, cy1;
    fp_lv_q12_to_cv(cfg, lvx0_q12, lvy0_q12, &cx0, &cy0);
    fp_lv_q12_to_cv(cfg, lvx1_q12, lvy1_q12, &cx1, &cy1);
    int32_t bw = fp_clamp_i32(cx1 - cx0, 16, cfg->cv_w >> 1);
    int32_t bh = fp_clamp_i32(cy1 - cy0, 16, cfg->cv_h >> 1);
    int32_t f_cx = (cx0 + cx1) >> 1;
    int32_t f_cy = (cy0 + cy1) >> 1;
    if (slot->rot_mode == 2u) {
        f_cx -= (bw * 14) / 100;
    } else if (slot->rot_mode == 1u) {
        f_cx += (bw * 14) / 100;
    } else {
        f_cy += (bh * 14) / 100;
    }
    *out_cx = (int16_t)fp_clamp_i32(f_cx, 8, cfg->cv_w - 8);
    *out_cy = (int16_t)fp_clamp_i32(f_cy, 8, cfg->cv_h - 8);
    *out_w  = (int16_t)bw;
    *out_h  = (int16_t)bh;
}

static FP_R116_SECTION int32_t fp_dv_skin_locus_affinity(int32_t ym, int32_t cr, int32_t cb) {
    if (ym < 18 || ym > 235) return 0;
    if (cr < 134 || cr > 178 || cb < 84 || cb > 123) return 0;
    int32_t diff = cr - cb;
    if (ym < 64) {
        /* Low-luma / backlit dark skin (preserves Y=38..46 dark skin while rejecting dark gray bezels) */
        int32_t w_pol = (cr - 128) * 2 + (128 - cb);
        if (cr < 135 || w_pol < 18 || diff < 13) return 0;
        int32_t cr_tgt = 134 + ((ym * 18) >> 8);
        int32_t cb_tgt = 124 - ((ym * 16) >> 8);
        int32_t dcr = cr - cr_tgt; if (dcr < 0) dcr = -dcr;
        int32_t dcb = cb - cb_tgt; if (dcb < 0) dcb = -dcb;
        int32_t aff = 34 - (dcr + dcb);
        return (aff > 0) ? aff : 0;
    }
    /* Real Z8 BT.601 skin locus: rejects warm-gray walls (Cr=131..139, diff=11..28) while scoring
     * both light/warm faces (Cr=152..169, Cb=90..97) and darker skin (Cr=166..175, Cb=87..96). */
    if (cr < 141 || diff < 32) return 0;
    int32_t cr_tgt = 148 + ((ym * 16) >> 8);
    int32_t cb_tgt = 112 - ((ym * 18) >> 8);
    int32_t dcr = cr - cr_tgt; if (dcr < 0) dcr = -dcr;
    int32_t dcb = cb - cb_tgt; if (dcb < 0) dcb = -dcb;
    int32_t over_pen = ((cr > 174)   ? ((cr - 174) * 5)   : 0) +
                       ((cb < 87)    ? ((87 - cb) * 5)    : 0) +
                       ((diff > 84)  ? ((diff - 84) * 4)  : 0);
    int32_t aff = 54 - (dcr + dcb) - over_pen;
    return (aff > 0) ? aff : 0;
}

static FP_R116_SECTION int32_t fp_dv_mono_eye_trough(const uint8_t *y_buf, int32_t ux, int32_t uy) {
    if (ux < 1 || ux >= 47 || uy < 2 || uy >= 29) return 0;
    int32_t x0 = ux * 2;
    int32_t y0 = uy * 2;
    int32_t y_eye = 0, y_f1 = 0, y_c1 = 0, y_f2 = 0, y_c2 = 0;
    for (int32_t dy = 0; dy < 2; ++dy) {
        const uint8_t *re  = y_buf + (uint32_t)(y0 + dy) * 96u + (uint32_t)x0;
        const uint8_t *rf1 = y_buf + (uint32_t)(y0 - 2 + dy) * 96u + (uint32_t)x0;
        const uint8_t *rc1 = y_buf + (uint32_t)(y0 + 2 + dy) * 96u + (uint32_t)x0;
        const uint8_t *rf2 = y_buf + (uint32_t)(y0 - 4 + dy) * 96u + (uint32_t)x0;
        const uint8_t *rc2 = y_buf + (uint32_t)(y0 + 3 + dy) * 96u + (uint32_t)x0;
        for (int32_t dx = 0; dx < 4; ++dx) {
            y_eye += (int32_t)re[dx];
            y_f1  += (int32_t)rf1[dx];
            y_c1  += (int32_t)rc1[dx];
            y_f2  += (int32_t)rf2[dx];
            y_c2  += (int32_t)rc2[dx];
        }
    }
    y_eye >>= 3;
    int32_t t1 = ((y_f1 + y_c1) >> 4) - y_eye;
    int32_t t2 = ((y_f2 + y_c2) >> 4) - y_eye;
    int32_t tr = (t1 > t2) ? t1 : t2;
    return (tr > 0) ? tr : 0;
}

static FP_R116_SECTION void fp_dv_extract_scout_proposals(
    z8_fp_worker_ctx_t          *ctx,
    const z8_fp_roi_slot_t      *sc,
    const z8_face_geom_result_t *geom_res,
    uint32_t                     cand_count,
    const z8_face_coord_cfg_t   *cfg,
    const z8_fp_dv_mbox_t       *dv_active
) {
    ctx->dv_prop_count  = 0u;
    ctx->dv_prop_cursor = 0u;
    if (sc->roi_w != 96u || sc->roi_h != 64u || sc->roi_step < 1) return;

    int32_t s_rx0  = sc->roi_rx0;
    int32_t s_ry0  = sc->roi_ry0;
    int32_t s_step = sc->roi_step;

    int32_t max_chroma = 0;
    for (int32_t uy = 1; uy < 31; ++uy) {
        const uint8_t *uvr = sc->uv_buf + (uint32_t)uy * 96u;
        for (int32_t ux = 1; ux < 47; ++ux) {
            int32_t dcb = (int32_t)uvr[ux * 2] - 128;
            int32_t dcr = (int32_t)uvr[ux * 2 + 1] - 128;
            if (dcb < 0) dcb = -dcb;
            if (dcr < 0) dcr = -dcr;
            int32_t mc = dcr + dcb;
            if (mc > max_chroma) max_chroma = mc;
        }
    }
    int is_mono = (max_chroma <= 5) ? 1 : 0;

    int32_t dv_lv_cx = -1000, dv_lv_cy = -1000, dv_lv_r = 0;
    if (dv_active && dv_active->active != 0u && cfg->cv_w > 0 && cfg->cv_crop_h > 0) {
        dv_lv_cx = ((int32_t)dv_active->cx * cfg->lv_w) / cfg->cv_w;
        dv_lv_cy = cfg->lv_crop_y0 + (((int32_t)dv_active->cy - cfg->cv_crop_y0) * cfg->lv_crop_h) / cfg->cv_crop_h;
        dv_lv_r  = (((int32_t)dv_active->w * cfg->lv_w) / cfg->cv_w) + 20;
    }

    uint64_t pass_rows[32];
    pass_rows[0]  = 0ULL;
    pass_rows[1]  = 0ULL;
    pass_rows[29] = 0ULL;
    pass_rows[30] = 0ULL;
    pass_rows[31] = 0ULL;

    int32_t best_scr0 = 0, best_scr1 = 0;
    int32_t best_ux0 = -1, best_ux1 = -1;
    int32_t best_uy0 = -1, best_uy1 = -1;

    for (int32_t uy = 2; uy < 29; ++uy) {
        uint64_t row_bits = 0ULL;
        const uint8_t *uv0 = sc->uv_buf + (uint32_t)uy * 96u;
        for (int32_t ux = 3; ux < 45; ++ux) {
            int32_t lx = s_rx0 + (ux * 2 + 1) * s_step;
            int32_t ly = s_ry0 + (uy * 2 + 1) * s_step;

            int skip = 0;
            uint8_t sc_rot = cfg ? cfg->rot_mode : 0u;
            for (uint32_t g = 0u; g < cand_count; ++g) {
                int32_t bx0 = geom_res[g].face_lv.x0, by0 = geom_res[g].face_lv.y0;
                int32_t bx1 = geom_res[g].face_lv.x1, by1 = geom_res[g].face_lv.y1;
                int32_t bw  = bx1 - bx0, bh = by1 - by0;
                /* Leave adjacent small faces searchable, keep the detected face+torso excluded along true vertical axis. */
                int32_t side_ref = (sc_rot == 1u || sc_rot == 2u) ? bh : bw;
                int32_t pad_side = (side_ref * 9 < cfg->lv_w) ? (side_ref >> 2) + ((cfg->lv_w >= 768) ? 8 : 4)
                                                              : (side_ref >> 1) + ((cfg->lv_w >= 768) ? 20 : 8);
                int32_t pad_axis = (cfg->lv_w >= 768) ? 16 : 6;
                int in_excl = 0;
                if (sc_rot == 1u) {
                    /* CW90 to upright (gs=2): head at -X, torso at +X */
                    in_excl = (lx >= (bx0 - bw - pad_axis) && lx <= (bx1 + bw * 2 + pad_axis) &&
                               ly >= (by0 - pad_side) && ly <= (by1 + pad_side));
                } else if (sc_rot == 2u) {
                    /* CCW90 to upright (gs=1): head at +X, torso at -X */
                    in_excl = (lx >= (bx0 - bw * 2 - pad_axis) && lx <= (bx1 + bw + pad_axis) &&
                               ly >= (by0 - pad_side) && ly <= (by1 + pad_side));
                } else {
                    in_excl = (lx >= (bx0 - pad_side) && lx <= (bx1 + pad_side) &&
                               ly >= (by0 - bh - pad_axis) && ly <= (by1 + bh * 2 + pad_axis));
                }
                if (in_excl) {
                    skip = 1;
                    break;
                }
            }
            if (skip) continue;
            if (dv_lv_r > 0) {
                int in_dv = 0;
                if (sc_rot == 1u) {
                    in_dv = (lx >= (dv_lv_cx - dv_lv_r) && lx <= (dv_lv_cx + dv_lv_r * 2) &&
                             ly >= (dv_lv_cy - dv_lv_r) && ly <= (dv_lv_cy + dv_lv_r));
                } else if (sc_rot == 2u) {
                    in_dv = (lx >= (dv_lv_cx - dv_lv_r * 2) && lx <= (dv_lv_cx + dv_lv_r) &&
                             ly >= (dv_lv_cy - dv_lv_r) && ly <= (dv_lv_cy + dv_lv_r));
                } else {
                    in_dv = (lx >= (dv_lv_cx - dv_lv_r) && lx <= (dv_lv_cx + dv_lv_r) &&
                             ly >= (dv_lv_cy - dv_lv_r) && ly <= (dv_lv_cy + dv_lv_r * 2));
                }
                if (in_dv) continue;
            }

            int32_t y_sum = 0, yc_sum = 0, y_min = 255, y_max = 0;
            int32_t y_left = 0, y_right = 0;
            for (int32_t dy = -1; dy <= 2; ++dy) {
                const uint8_t *yr = sc->y_buf + (uint32_t)(uy * 2 + dy) * 96u + (uint32_t)(ux * 2 - 1);
                for (int32_t dx = 0; dx < 4; ++dx) {
                    int32_t v = (int32_t)yr[dx];
                    y_sum += v;
                    if (dy >= 0 && dy <= 1 && dx >= 1 && dx <= 2) yc_sum += v;
                    if (dx < 2) y_left += v;
                    else        y_right += v;
                    if (v < y_min) y_min = v;
                    if (v > y_max) y_max = v;
                }
            }
            int32_t ym    = yc_sum >> 2;
            int32_t ydiff = y_max - y_min;
            (void)y_sum;
            if (ym < 18 || ym > 235) continue;

            int32_t scr = 0;
            if (is_mono) {
                if (ydiff < 12) continue;
                int32_t tr_c = fp_dv_mono_eye_trough(sc->y_buf, ux, uy);
                if (tr_c < 5) continue;
                int32_t tr_l = fp_dv_mono_eye_trough(sc->y_buf, (ux >= 4) ? (ux - 4) : 1, uy);
                int32_t tr_r = fp_dv_mono_eye_trough(sc->y_buf, (ux <= 43) ? (ux + 4) : 46, uy);
                int32_t tr_prom = tr_c - ((tr_l + tr_r) >> 1);
                if (tr_prom < 4) continue;

                int32_t sym_diff = (y_left >= y_right) ? ((y_left - y_right) >> 3)
                                                       : ((y_right - y_left) >> 3);
                if (sym_diff > 36) continue;

                int32_t xl = (ux >= 4) ? ((ux - 4) * 2) : 0;
                int32_t xr = (ux <= 43) ? ((ux + 4) * 2 + 2) : 94;
                const uint8_t *y_mid = sc->y_buf + (uint32_t)(uy * 2 + 1) * 96u;
                int32_t bgl = ((int32_t)y_mid[xl] + (int32_t)y_mid[xl + 1]) >> 1;
                int32_t bgr = ((int32_t)y_mid[xr] + (int32_t)y_mid[xr + 1]) >> 1;
                int32_t dl  = (ym >= bgl) ? (ym - bgl) : (bgl - ym);
                int32_t dr  = (ym >= bgr) ? (ym - bgr) : (bgr - ym);
                int32_t bg_grad = (dl + dr) >> 1;

                scr = tr_prom * 10 + tr_c * 4 + fp_clamp_i32(ydiff, 0, 72) * 2 +
                      fp_clamp_i32(bg_grad, 0, 48) * 2 - sym_diff * 2;
                if (scr >= 120) {
                    row_bits |= (UINT64_C(1) << (uint32_t)ux);
                }
                if (scr < 150) continue;
            } else {
                int32_t min_yd = (ym < 56) ? 8 : 12;
                int32_t cb = (int32_t)uv0[ux * 2];
                int32_t cr = (int32_t)uv0[ux * 2 + 1];
                int32_t aff_c = fp_dv_skin_locus_affinity(ym, cr, cb);
                if (aff_c <= 0) continue;

                /* Reject anti-aliased border halos of oversaturated red/orange jerseys */
                int32_t oversat_adj = 0;
                for (int32_t ndy = -1; ndy <= 1; ++ndy) {
                    const uint8_t *uvn = sc->uv_buf + (uint32_t)(uy + ndy) * 96u;
                    for (int32_t ndx = -1; ndx <= 1; ++ndx) {
                        int32_t cbn = (int32_t)uvn[(ux + ndx) * 2];
                        int32_t crn = (int32_t)uvn[(ux + ndx) * 2 + 1];
                        if ((crn >= 174 && cbn <= 86) || (crn - cbn) >= 87) oversat_adj++;
                    }
                }
                if (oversat_adj >= 2) continue;

                if (aff_c >= 8) {
                    row_bits |= (UINT64_C(1) << (uint32_t)ux);
                }
                if (ydiff < min_yd) continue;

                int32_t uxl = (ux >= 4) ? (ux - 4) : 0;
                int32_t uxr = (ux <= 43) ? (ux + 4) : 47;
                const uint8_t *y_mid = sc->y_buf + (uint32_t)(uy * 2 + 1) * 96u;
                int32_t yml = ((int32_t)y_mid[uxl * 2] + (int32_t)y_mid[uxl * 2 + 1]) >> 1;
                int32_t ymr = ((int32_t)y_mid[uxr * 2] + (int32_t)y_mid[uxr * 2 + 1]) >> 1;
                int32_t cbl = (int32_t)uv0[uxl * 2];
                int32_t crl = (int32_t)uv0[uxl * 2 + 1];
                int32_t cbr = (int32_t)uv0[uxr * 2];
                int32_t crr = (int32_t)uv0[uxr * 2 + 1];
                int32_t aff_l = fp_dv_skin_locus_affinity(yml, crl, cbl);
                int32_t aff_r = fp_dv_skin_locus_affinity(ymr, crr, cbr);
                int32_t bg_aff = (aff_l + aff_r) >> 1;
                if (uy >= 3) {
                    int32_t uyu = uy - 3;
                    const uint8_t *uvu = sc->uv_buf + (uint32_t)uyu * 96u;
                    const uint8_t *yu  = sc->y_buf  + (uint32_t)(uyu * 2 + 1) * 96u;
                    int32_t ymu = ((int32_t)yu[ux * 2] + (int32_t)yu[ux * 2 + 1]) >> 1;
                    int32_t aff_u = fp_dv_skin_locus_affinity(
                        ymu, (int32_t)uvu[ux * 2 + 1], (int32_t)uvu[ux * 2]
                    );
                    if (aff_u < bg_aff) bg_aff = (bg_aff + aff_u) >> 1;
                }
                int32_t prom = aff_c - ((bg_aff * 3) >> 2);
                if (prom < 6) continue;

                scr = prom * 6 + aff_c * 4 + fp_clamp_i32(ydiff, 0, 72) * 2;
                if (scr < 150) continue;
            }

            if (best_ux0 >= 0) {
                int32_t d0 = ((ux >= best_ux0) ? (ux - best_ux0) : (best_ux0 - ux)) +
                             ((uy >= best_uy0) ? (uy - best_uy0) : (best_uy0 - uy));
                if (d0 < 5) {
                    if (scr > best_scr0) {
                        best_scr0 = scr; best_ux0 = ux; best_uy0 = uy;
                    }
                    continue;
                }
            }
            if (scr > best_scr0) {
                best_scr1 = best_scr0; best_ux1 = best_ux0; best_uy1 = best_uy0;
                best_scr0 = scr;       best_ux0 = ux;       best_uy0 = uy;
            } else if (scr > best_scr1) {
                best_scr1 = scr;       best_ux1 = ux;       best_uy1 = uy;
            }
        }
        pass_rows[uy] = row_bits;
    }

    int32_t min_lv_side = (cfg->lv_w >= 768) ? 52  : ((52  * cfg->lv_w + 512) >> 10);
    int32_t max_lv_side = (cfg->lv_w >= 768) ? 140 : ((140 * cfg->lv_w + 512) >> 10);
    int32_t alt_lv_s0   = (cfg->lv_w >= 768) ? 64  : ((64  * cfg->lv_w + 512) >> 10);
    int32_t alt_lv_s1   = (cfg->lv_w >= 768) ? 84 : ((84 * cfg->lv_w + 512) >> 10);
    if (min_lv_side < 18) min_lv_side = 18;
    if (alt_lv_s0 < 20)   alt_lv_s0   = 20;
    if (alt_lv_s1 < 28)   alt_lv_s1   = 28;
    if (max_lv_side < alt_lv_s1) max_lv_side = alt_lv_s1;

    uint8_t n_out = 0u;
    for (uint32_t k = 0u; k < 2u; ++k) {
        int32_t pux = (k == 0u) ? best_ux0 : best_ux1;
        int32_t puy = (k == 0u) ? best_uy0 : best_uy1;
        if (pux < 0) break;

        /* Connected passing-cell blob span around peak (pux, puy) — never copies geom_res[0] scale! */
        uint64_t h_band = pass_rows[puy];
        if (puy > 0)  h_band |= pass_rows[puy - 1];
        if (puy < 31) h_band |= pass_rows[puy + 1];
        int32_t span_x = 1;
        for (int32_t d = 1; d <= 8 && (pux - d) >= 0; ++d) {
            if (((h_band >> (uint32_t)(pux - d)) & 1ULL) != 0ULL) span_x++;
            else break;
        }
        for (int32_t d = 1; d <= 8 && (pux + d) < 48; ++d) {
            if (((h_band >> (uint32_t)(pux + d)) & 1ULL) != 0ULL) span_x++;
            else break;
        }
        uint64_t v_col_mask = (UINT64_C(7) << (uint32_t)((pux > 0) ? (pux - 1) : 0));
        int32_t span_y = 1;
        for (int32_t d = 1; d <= 8 && (puy - d) >= 0; ++d) {
            if ((pass_rows[puy - d] & v_col_mask) != 0ULL) span_y++;
            else break;
        }
        for (int32_t d = 1; d <= 8 && (puy + d) < 32; ++d) {
            if ((pass_rows[puy + d] & v_col_mask) != 0ULL) span_y++;
            else break;
        }
        int32_t eff_y = (span_y > span_x + 2) ? (span_x + 2) : span_y;
        int32_t blob_span = (span_x >= eff_y) ? span_x : eff_y;

        int32_t est_side;
        if (blob_span <= 3) {
            uint8_t alt_bit = (uint8_t)((ctx->dv_scout_alt + (uint8_t)k) & 1u);
            est_side = (alt_bit == 0u) ? alt_lv_s0 : alt_lv_s1;
        } else {
            est_side = fp_clamp_i32(blob_span * s_step * 2, min_lv_side, max_lv_side);
        }
        int32_t half = (est_side + 1) >> 1;

        int32_t sum_w = 0, sum_x = 0, sum_y = 0;
        int32_t rad = is_mono ? 1 : ((blob_span >= 3) ? 3 : 2);
        for (int32_t dy = -rad; dy <= rad; ++dy) {
            int32_t cuy = puy + dy;
            if (cuy < 2 || cuy >= 29) continue;
            uint64_t rmask = pass_rows[cuy];
            const uint8_t *uvr = sc->uv_buf + (uint32_t)cuy * 96u;
            const uint8_t *yr  = sc->y_buf  + (uint32_t)(cuy * 2 + 1) * 96u;
            for (int32_t dx = -rad; dx <= rad; ++dx) {
                int32_t cux = pux + dx;
                if (cux < 2 || cux >= 46) continue;
                if (rad > 1 && ((rmask >> (uint32_t)cux) & 1ULL) == 0ULL) continue;
                int32_t wc = 0;
                if (is_mono) {
                    wc = fp_dv_mono_eye_trough(sc->y_buf, cux, cuy);
                } else {
                    int32_t cym = ((int32_t)yr[cux * 2] + (int32_t)yr[cux * 2 + 1]) >> 1;
                    wc = fp_dv_skin_locus_affinity(cym, (int32_t)uvr[cux * 2 + 1], (int32_t)uvr[cux * 2]);
                }
                if (wc > 2) {
                    int32_t clx = s_rx0 + (cux * 2 + 1) * s_step;
                    int32_t cly = s_ry0 + (cuy * 2 + 1) * s_step;
                    sum_w += wc;
                    sum_x += wc * clx;
                    sum_y += wc * cly;
                }
            }
        }
        int32_t clx = (sum_w > 0) ? (sum_x / sum_w) : (s_rx0 + (pux * 2 + 1) * s_step);
        int32_t cly = (sum_w > 0) ? (sum_y / sum_w) : (s_ry0 + (puy * 2 + 1) * s_step);
        if (!is_mono) {
            int32_t shift_head = (est_side * 10) / 100;
            if (cfg && cfg->rot_mode == 1u) {
                clx -= shift_head;
            } else if (cfg && cfg->rot_mode == 2u) {
                clx += shift_head;
            } else {
                cly -= shift_head;
            }
        }

        int32_t x0 = fp_clamp_i32(clx - half, 0, cfg->lv_w - 16);
        int32_t y0 = fp_clamp_i32(cly - half, 0, cfg->lv_h - 16);
        int32_t x1 = fp_clamp_i32(clx + half, x0 + 16, cfg->lv_w);
        int32_t y1 = fp_clamp_i32(cly + half, y0 + 16, cfg->lv_h);
        ctx->dv_prop_lv_x0[n_out] = (int16_t)x0;
        ctx->dv_prop_lv_y0[n_out] = (int16_t)y0;
        ctx->dv_prop_lv_x1[n_out] = (int16_t)x1;
        ctx->dv_prop_lv_y1[n_out] = (int16_t)y1;
        n_out++;
    }
    if (n_out > 0u) {
        ctx->dv_scout_alt ^= 1u;
    }
    ctx->dv_prop_count = n_out;
}

/* Forward declarations for r106 anti-occlusion, mirror-equivariant LAND5, A1a consensus & auto-learn */
static FP_ENROLL_SECTION int fp_eval_hw_face_quality(
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *cfg,
    int32_t                    group_id,
    int                        has_lm,
    const int32_t              lm_q8[10],
    int32_t                    roi_rx0,
    int32_t                    roi_ry0,
    int32_t                    roi_step,
    int32_t                    face_lv_w,
    uint8_t                   *out_occluded,
    uint8_t                   *out_unstable,
    uint8_t                   *out_eye_cnt,
    uint8_t                   *out_eye_align_ok
);
static FP_ENROLL_SECTION int fp_eval_vis_occlusion(
    const z8_land5_model_t *land5_mdl,
    const z8_nv12_frame_t  *pfr,
    int8_t                 *l5_in,
    int8_t                 *l5_scr,
    const z8_land5_roi_t   *l5_box,
    const int32_t           lm_q12[10],
    const int32_t           lm_q8[10],
    int32_t                 out_sym_lm_q12[10],
    uint8_t                *out_flip_err_q8,
    uint8_t                *out_eye_std_min,
    uint8_t                *out_eye_std_near,
    uint8_t                *out_mouth_std_min,
    uint8_t                *out_vis_occluded
);
typedef struct fp_a1a_probe {
    const int32_t *l5_lm_q8;
    int8_t        *a1a_emb128;
    int32_t        dual_floor;
    int32_t        a1a_person;
    int32_t        a1a_sim;
    int32_t        a1a_sec;
    uint8_t        have_l5_lm;
    uint8_t        have_a1a_emb;
    uint8_t        _pad[2];
} fp_a1a_probe_t;
static FP_ENROLL_SECTION int32_t fp_cosine_q7_to_q15_dim(const int8_t *a, const int8_t *b, uint32_t dim);
static FP_463_R113 int fp_a1a_verify_candidate(
    z8_fp_worker_ctx_t     *ctx,
    volatile Z8AiUiState   *ui,
    const z8_land5_model_t *land5_mdl,
    const z8_a1a_model_t   *a1a_mdl,
    const z8_nv12_frame_t  *roi_frame,
    const z8_fp_roi_slot_t *slot,
    int32_t                 cand_person,
    fp_a1a_probe_t         *io
);
static FP_EXT_SECTION void fp_maybe_auto_learn(
    z8_fp_worker_ctx_t          *ctx,
    volatile Z8AiUiState        *ui,
    volatile Z8AiHubState       *hub,
    const z8_subject_db_t       *db,
    const z8_face_coord_cfg_t   *coord_cfg,
    const z8_land5_model_t      *land5_mdl,
    const z8_a1a_model_t        *a1a_mdl,
    const z8_fp_roi_slot_t      *slot,
    const z8_face_geom_result_t *geom,
    int32_t                      best_gid,
    int32_t                      best_person,
    const int8_t                 fn_emb[128],
    uint64_t                     now
);

#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
#define FP_R122_HIL_SECTION __attribute__((section(".hil_ctrl.r122"), noinline))
#else
#define FP_R122_HIL_SECTION
#endif

static FP_R122_HIL_SECTION int fp_db_has_active_human_head(const z8_subject_db_t *db) {
    if (!db) {
        return 0;
    }
    int cnt = 0;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) {
            continue;
        }
        int8_t hs = grp->part_slot[Z8_CAT_HEAD_IND];
        if (hs >= 0 && hs < (int8_t)Z8_MAX_PARTS_PER_CAT) {
            const z8_subject_part_t *hp = &db->banks[Z8_CAT_HEAD_IND].parts[(uint32_t)hs];
            if (hp->state == Z8_SUBJ_STATE_ACTIVE && hp->expired_flag == 0u) {
                cnt++;
            }
        }
    }
    return cnt;
}

/* r124 conservative next-ROI copy duration estimate (us) for pre-ROI #1 / DV-extra yield
 * so multi-face ticks yield cleanly BEFORE crossing the 300 us POOL_MUTEX budget! */
static FP_R124_HIL_FP_SEC uint64_t fp_est_next_roi_copy_us(const z8_face_crop_req_t *req) {
    if (!req) return 210ULL;
    int32_t nw = req->x1 - req->x0;
    int32_t nh = req->y1 - req->y0;
    int32_t nmax = (nw > nh) ? nw : nh;
    if (nmax > 133) return 280ULL; /* raw > 200 px: 2D box-filtered close-up ROI */
    if (nmax > 64)  return 265ULL; /* raw > 96 px: 2D box-filtered 72-80px ROI */
    if (nmax > 40)  return 235ULL; /* raw 62..96 px: full native step==1 ROI */
    return 210ULL;                 /* raw <= 60 px: only start 2nd ROI if ROI #0 finished < 90 us */
}

/* ============================================================================
 * 5b. r131 Ultra-Compact Z8NP v3 Runtime (FACENP_V3_LARGE Candidate B)
 *     96x96 -> Stem(INT16,3->16->32->64) -> Reg A(24x24) -> Bridge(12x12)
 *     -> Reg B(12x12) -> Pyramid(512) -> Packed INT12 FC(128-D Q7) + LM5(10 Q12)
 *     Zero FP, Zero SIMD, Zero .data/.bss, Zero .ai_ext growth!
 * ============================================================================ */

#ifndef Z8_FACENP_V3_STEM_BLOB_DEFINED
#define Z8_FACENP_V3_STEM_BLOB_DEFINED
typedef struct z8_facenp_v3_stem_blob {
    int16_t s0_w[16][9][3];     /*   864 B */
    int32_t s0_bias[16];        /*    64 B */
    int16_t s1_w[32][9][16];    /* 9,216 B */
    int32_t s1_bias[32];        /*   128 B */
    int16_t s2_w[64][32];       /* 4,096 B */
    int32_t s2_bias[64];        /*   256 B */
    uint8_t rshift[4];          /*     4 B: [s0_rs, s1_rs, s2_rs, 0] */
    uint8_t pad[28];            /*    28 B -> exact 14,656 B */
} Z8FaceNpV3StemBlob;
#endif

typedef struct z8_facenp_v3_head_blob {
    uint8_t fc_w_i12[128u * 768u]; /* 98,304 B: packed signed 12-bit [128][512] */
    int32_t fc_bias[128];          /*    512 B -> exact 98,816 B */
} Z8FaceNpV3HeadBlob;

typedef struct z8_facenp_v3_lm5_blob {
    int16_t lm5_w[10][512];     /* 10,240 B */
    int32_t lm5_bias[10];       /*     40 B */
    uint8_t pad[24];            /*     24 B -> exact 10,304 B */
} Z8FaceNpV3Lm5Blob;

_Static_assert(sizeof(Z8FaceNpV3StemBlob) == Z8_FACENP_V3_STEM_BYTES, "V3 stem 14,656 B");
_Static_assert(sizeof(Z8FaceNpV3HeadBlob) == Z8_FACENP_V3_HEAD_BYTES, "V3 head 98,816 B");
_Static_assert(sizeof(Z8FaceNpV3Lm5Blob)  == Z8_FACENP_V3_LM5_BYTES,  "V3 lm5 10,304 B");

static FP_R131_EXTM_SEC uint32_t fp_v3_rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static FP_R131_TEXT_SEC void fp_pack128(int8_t dst[128], const int8_t *lo, const int8_t *hi) {
    for (uint32_t d = 0u; d < 64u; ++d) {
        dst[d]       = lo ? lo[d] : 0;
        dst[64u + d] = hi ? hi[d] : 0;
    }
}

static FP_R131_HIL_SEC int64_t fp_v3_round_rshift_sym64(int64_t x, uint32_t sh) {
    if (sh == 0u) return x;
    if (sh >= 62u) return 0;
    int64_t half = INT64_C(1) << (sh - 1u);
    return (x >= 0) ? ((x + half) >> sh) : -(((-x) + half) >> sh);
}

#ifdef Z8_FACEPRIO_HOST_TEST
static inline int64_t fp_v3_asr3(int64_t v) {
    return (v >= 0) ? (v >> 3) : -(((-v) + 7LL) >> 3);
}
#endif

static FP_R131_TEXT_SEC int fp_v3_hdr_crc_ok(const void *buf, uint32_t want_crc) {
    uint32_t hcopy[64];
    for (uint32_t i = 0u; i < 64u; ++i) hcopy[i] = ((const uint32_t *)buf)[i];
    hcopy[5] = 0u;
    return (z8_ai_crc32_buf((const uint8_t *)hcopy, 256u) == want_crc) ? 1 : 0;
}

FP_R131_CORE_SEC int z8_facenp_v3_validate_header_fast(const void *buf, uint32_t bytes) {
    if (!buf || ((uintptr_t)buf & 3u) != 0u || bytes < 256u || bytes > Z8_FACENP_SLOT3_MAX_PAYLOAD) {
        return Z8_FACENP_ERR_BAD_ARG;
    }
    const uint8_t *raw = (const uint8_t *)buf;
    const Z8FaceNpHeader *hdr = (const Z8FaceNpHeader *)buf;
    if (hdr->magic != Z8_FACENP_MAGIC || hdr->version != Z8_FACENP_V3_VERSION || hdr->total_bytes != bytes) {
        return Z8_FACENP_ERR_BAD_MAGIC;
    }
    if (!fp_v3_hdr_crc_ok(buf, hdr->header_crc32)) return Z8_FACENP_ERR_BAD_HDR_CRC;

    const uint32_t *sec = &hdr->stem_off;
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint32_t o = sec[i * 2u], s = sec[i * 2u + 1u];
        if (s < 0x100u || o < 256u || (o & 63u) != 0u || o > bytes || s > (bytes - o)) {
            return Z8_FACENP_ERR_BAD_LAYOUT;
        }
    }
    if (hdr->stem_bytes != Z8_FACENP_V3_STEM_BYTES || hdr->head_bytes != Z8_FACENP_V3_HEAD_BYTES ||
        hdr->in_w != 96u || hdr->in_h != 96u || hdr->head_rshift > 31u) {
        return Z8_FACENP_ERR_BAD_LAYOUT;
    }
    if (fp_v3_rd_u32_le(raw + hdr->reg1_off + 0x3Cu) != 0x5AA5A55Au ||
        fp_v3_rd_u32_le(raw + hdr->reg2_off + 0x3Cu) != 0x5AA5A55Au) {
        return Z8_FACENP_ERR_BAD_REG_MAGIC;
    }
    return Z8_FACENP_OK;
}

#ifdef Z8_FACEPRIO_HOST_TEST
static FP_R131_AIEXT_SEC void fp_v3_conv3x3_s2(
    int                       is_s1,
    const Z8FaceNpV3StemBlob *st,
    const void               *in_ptr,
    int16_t                  *out_hwc
) {
    int32_t in_hw  = is_s1 ? 48 : 96;
    int32_t out_hw = in_hw >> 1;
    int32_t cin    = is_s1 ? 16 : 3;
    int32_t cout   = is_s1 ? 32 : 16;
    const int16_t *w_o9i = is_s1 ? &st->s1_w[0][0][0] : &st->s0_w[0][0][0];
    const int32_t *bias  = is_s1 ? st->s1_bias        : st->s0_bias;
    uint32_t rshift      = (uint32_t)st->rshift[is_s1 ? 1 : 0];
    int32_t k_stride     = 9 * cin;
    for (int32_t oy = 0; oy < out_hw; ++oy) {
        for (int32_t ox = 0; ox < out_hw; ++ox) {
            for (int32_t oc = 0; oc < cout; ++oc) {
                int64_t acc = (int64_t)bias[oc];
                const int16_t *wo = w_o9i + (size_t)oc * (size_t)k_stride;
                for (int32_t k = 0; k < 9; ++k) {
                    int32_t iy = (oy << 1) - 1 + (k / 3);
                    int32_t ix = (ox << 1) - 1 + (k % 3);
                    if ((uint32_t)iy >= (uint32_t)in_hw || (uint32_t)ix >= (uint32_t)in_hw) continue;
                    size_t pin = ((size_t)iy * (size_t)in_hw + (size_t)ix) * (size_t)cin;
                    const int16_t *wk = wo + (size_t)k * (size_t)cin;
                    for (int32_t ic = 0; ic < cin; ++ic) {
                        int32_t iv = is_s1 ? (int32_t)((const int16_t *)in_ptr)[pin + (size_t)ic]
                                           : (int32_t)((const int8_t  *)in_ptr)[pin + (size_t)ic];
                        acc += (int64_t)iv * (int64_t)wk[ic];
                    }
                }
                int64_t v = fp_v3_round_rshift_sym64(acc, rshift);
                if (v < 0) v = fp_v3_asr3(v);
                *out_hwc++ = (int16_t)fp_clamp_i32((int32_t)v, -32767, 32767);
            }
        }
    }
}

static FP_R131_LCORE_SEC void fp_v3_stem_s2(
    const Z8FaceNpHeader     *hdr,
    const Z8FaceNpV3StemBlob *st,
    const int16_t            *s1_buf,
    int16_t                  *dst
) {
    uint32_t rs = (uint32_t)st->rshift[2];
    int32_t qmin = (int32_t)hdr->stem_out_min;
    int32_t qmax = (int32_t)hdr->stem_out_max;
    for (uint32_t oc = 0u; oc < 64u; ++oc) {
        const int16_t *wr = st->s2_w[oc];
        int64_t b = (int64_t)st->s2_bias[oc];
        int16_t *cd = dst + (size_t)oc * 576u;
        for (uint32_t p = 0u; p < 576u; ++p) {
            const int16_t *px = s1_buf + (size_t)p * 32u;
            int64_t acc = b;
            for (uint32_t ic = 0u; ic < 32u; ++ic) {
                acc += (int64_t)px[ic] * (int64_t)wr[ic];
            }
            int64_t v = fp_v3_round_rshift_sym64(acc, rs);
            if (v < 0) v = fp_v3_asr3(v);
            cd[p] = (int16_t)fp_clamp_i32((int32_t)v, qmin, qmax);
        }
    }
}
#endif /* Z8_FACEPRIO_HOST_TEST */

static FP_R131_FV_SEC void fp_v3_bridge(
    const Z8FaceNpHeader *hdr,
    const int16_t        *reg1_out,
    int16_t              *dst
) {
    int32_t cmin = (int32_t)hdr->bridge_clip_min;
    int32_t cmax = (int32_t)hdr->bridge_clip_max;
    for (uint32_t c = 0u; c < 64u; ++c) {
        const int16_t *sc = reg1_out + (size_t)c * 576u;
        int16_t *dc = dst + (size_t)c * 144u;
        for (uint32_t y = 0u; y < 12u; ++y) {
            const int16_t *r0 = sc + (size_t)(y * 2u) * 24u;
            const int16_t *r1 = r0 + 24u;
            int16_t *od = dc + (size_t)y * 12u;
            for (uint32_t x = 0u; x < 12u; ++x) {
                int32_t p00 = r0[x * 2u], p01 = r0[x * 2u + 1u];
                int32_t p10 = r1[x * 2u], p11 = r1[x * 2u + 1u];
                int32_t v;
                if (c < 32u) {
                    int32_t m0 = (p00 > p01) ? p00 : p01;
                    int32_t m1 = (p10 > p11) ? p10 : p11;
                    v = (m0 > m1) ? m0 : m1;
                } else {
                    int32_t s = p00 + p01 + p10 + p11;
                    v = (s >= 0) ? ((s + 2) >> 2) : -(((-s) + 2) >> 2);
                }
                od[x] = (int16_t)fp_clamp_i32(v, cmin, cmax);
            }
        }
    }
}

static FP_R131_CORE_SEC void fp_v3_pyr_pool(const int16_t *reg2_out, int16_t feat[512]) {
    for (uint32_t c = 0u; c < 64u; ++c) {
        const int16_t *sc = reg2_out + (size_t)c * 144u;
        for (uint32_t gy = 0u; gy < 2u; ++gy) {
            for (uint32_t gx = 0u; gx < 2u; ++gx) {
                int32_t sum36 = 0, max36 = -32768;
                for (uint32_t dy = 0u; dy < 6u; ++dy) {
                    const int16_t *row = sc + (size_t)(gy * 6u + dy) * 12u + (size_t)(gx * 6u);
                    for (uint32_t dx = 0u; dx < 6u; ++dx) {
                        int32_t v = (int32_t)row[dx];
                        sum36 += v;
                        if (v > max36) max36 = v;
                    }
                }
                uint32_t idx = c * 4u + gy * 2u + gx;
                feat[idx]        = (int16_t)((sum36 >= 0) ? ((sum36 + 18) / 36) : -(((-sum36) + 18) / 36));
                feat[256u + idx] = (int16_t)max36;
            }
        }
    }
}

static FP_R131_CORE_SEC void fp_v3_head_lm5(
    const Z8FaceNpV3Lm5Blob *lm5_opt,
    uint32_t                 lsh,
    const int16_t            feat[512],
    int16_t                  out_lm5_q12_opt[10]
) {
    for (uint32_t j = 0u; j < 10u; ++j) {
        int64_t acc = (int64_t)lm5_opt->lm5_bias[j];
        const int16_t *wr = lm5_opt->lm5_w[j];
        for (uint32_t k = 0u; k < Z8_FACENP_V3_HEAD_IN_DIM; ++k) {
            acc += (int64_t)feat[k] * (int64_t)wr[k];
        }
        out_lm5_q12_opt[j] = (int16_t)fp_clamp_i32((int32_t)fp_v3_round_rshift_sym64(acc, lsh), 0, 4096);
    }
}

static FP_R131_HIL_SEC uint64_t fp_v3_isqrt64(uint64_t n) {
    uint64_t x = n;
    if (x > 0u) {
        uint64_t y = (x + 1u) >> 1;
        while (y < x) { x = y; y = (x + n / x) >> 1; }
    }
    return x;
}

static FP_R131_AIEXT_SEC void fp_v3_l2_quantize(
    const int64_t val[Z8_FACENP_V3_EMB_DIM],
    int64_t       denom,
    int8_t        out_emb_q7[Z8_FACENP_V3_EMB_DIM]
) {
    int64_t half = denom >> 1;
    for (uint32_t j = 0u; j < Z8_FACENP_V3_EMB_DIM; ++j) {
        int32_t q = 0;
        if (denom > 0) {
            int64_t num = val[j] * 127LL;
            q = (int32_t)((num >= 0) ? ((num + half) / denom) : ((num - half) / denom));
        }
        out_emb_q7[j] = (int8_t)fp_clamp_i32(q, -127, 127);
    }
}

static FP_R131_ENR_SEC void fp_v3_head_l2norm(
    int64_t val[Z8_FACENP_V3_EMB_DIM],
    int64_t max_abs,
    int8_t  out_emb_q7[Z8_FACENP_V3_EMB_DIM]
) {
    uint32_t pre_sh = 0u;
    while ((max_abs >> pre_sh) > (INT64_C(1) << 28) && pre_sh < 30u) pre_sh++;
    uint64_t norm_sq = 0u;
    for (uint32_t j = 0u; j < Z8_FACENP_V3_EMB_DIM; ++j) {
        int64_t v = val[j] >> pre_sh;
        val[j] = v;
        norm_sq += (uint64_t)(v * v);
    }
    fp_v3_l2_quantize(val, (int64_t)fp_v3_isqrt64(norm_sq), out_emb_q7);
}

static FP_R131_FV_SEC void fp_v3_head_fc_norm(
    const Z8FaceNpHeader     *hdr,
    const Z8FaceNpV3HeadBlob *head,
    const int16_t             feat[512],
    int8_t                    out_emb_q7[Z8_FACENP_V3_EMB_DIM]
) {
    int64_t val[Z8_FACENP_V3_EMB_DIM];
    int64_t max_abs = 0;
    uint32_t rsh = (uint32_t)hdr->head_rshift;
    for (uint32_t j = 0u; j < Z8_FACENP_V3_EMB_DIM; ++j) {
        int64_t acc = (int64_t)head->fc_bias[j];
        const uint8_t *wp = head->fc_w_i12 + (size_t)j * 768u;
        for (uint32_t k = 0u; k < Z8_FACENP_V3_HEAD_IN_DIM; k += 2u, wp += 3u) {
            uint32_t u0 = (uint32_t)wp[0] | (((uint32_t)wp[2] & 0x0Fu) << 8);
            uint32_t u1 = (uint32_t)wp[1] | (((uint32_t)wp[2] & 0xF0u) << 4);
            int32_t  w0 = (u0 >= 2048u) ? ((int32_t)u0 - 4096) : (int32_t)u0;
            int32_t  w1 = (u1 >= 2048u) ? ((int32_t)u1 - 4096) : (int32_t)u1;
            acc += (int64_t)feat[k] * (int64_t)w0 + (int64_t)feat[k + 1u] * (int64_t)w1;
        }
        int64_t v = fp_v3_round_rshift_sym64(acc, rsh);
        val[j] = v;
        if (v < 0) v = -v;
        if (v > max_abs) max_abs = v;
    }
    fp_v3_head_l2norm(val, max_abs, out_emb_q7);
}

static FP_R131_FV_SEC int fp_v3_dispatch_and_sync(
    const Z8FaceNpHeader      *hdr,
    const uint8_t             *base,
    uint8_t                   *arena,
    uint32_t                   facenp_dsp_va,
    uint32_t                   arena_dsp_va,
    const z8_facenp_dsp_ops_t *ops,
    uint32_t                   reg_idx
) {
    int r2 = (reg_idx == 2u);
    uint32_t reg_off = r2 ? hdr->reg2_off   : hdr->reg1_off;
    uint32_t in_off  = r2 ? Z8_FACENP_V3_OFF_REG2_IN  : Z8_FACENP_V3_OFF_REG1_IN;
    uint32_t out_off = r2 ? Z8_FACENP_V3_OFF_REG2_OUT : Z8_FACENP_V3_OFF_REG1_OUT;
    uint32_t t_bytes = r2 ? 18432u : 73728u;
    int16_t *in_arm  = (int16_t *)(void *)(arena + in_off);
    int16_t *out_arm = (int16_t *)(void *)(arena + out_off);

#ifdef Z8_FACEPRIO_HOST_TEST
    if (ops && ops->dcache_civac) {
        ops->dcache_civac(ops->user, in_arm, t_bytes);
        ops->dcache_civac(ops->user, out_arm, t_bytes);
    }
    if (!ops || !ops->run_registry) return Z8_FACENP_ERR_DSP_DISPATCH;
    int rc = ops->run_registry(ops->user, reg_idx, facenp_dsp_va + reg_off,
                               arena_dsp_va + in_off, arena_dsp_va + out_off,
                               base + reg_off, r2 ? hdr->reg2_bytes : hdr->reg1_bytes,
                               in_arm, t_bytes, out_arm, t_bytes);
    if (rc != 0) return Z8_FACENP_ERR_DSP_DISPATCH;
    if (ops->dcache_civac) ops->dcache_civac(ops->user, out_arm, t_bytes);
    return Z8_FACENP_OK;
#else
    (void)base; (void)ops;
    int (*civac)(void *, uint32_t) = (int (*)(void *, uint32_t))(uintptr_t)UINT64_C(0x40D2B9C8);
    (void)civac(in_arm, t_bytes);
    (void)civac(out_arm, t_bytes);
    w_dsb_sy();
    uint32_t sw = r2 ? 12u : 24u, ch = r2 ? 144u : 576u;
    if (z8_xm6_c2_dispatch_neupro_registry(
            facenp_dsp_va + reg_off, arena_dsp_va + in_off, arena_dsp_va + out_off, sw, ch, sw, ch) != 0) {
        return Z8_FACENP_ERR_DSP_DISPATCH;
    }
    (void)civac(out_arm, t_bytes);
    w_dsb_sy();
    return Z8_FACENP_OK;
#endif
}

FP_R131_R113_SEC int z8_facenp_v3_infer_e2e(
    const void                *facenp_base,
    uint32_t                   facenp_bytes,
    uint32_t                   facenp_dsp_va,
    const int8_t              *in_96x96x3,
    int8_t                    *scratch_36864b,
    uint32_t                   scratch_bytes,
    void                      *slot3_arena_va,
    uint32_t                   slot3_arena_dsp_va,
    const z8_facenp_dsp_ops_t *ops,
    int8_t                     out_emb_q7[Z8_FACENP_V3_EMB_DIM],
    int16_t                    out_lm5_q12_opt[10],
    uint8_t                   *out_has_lm5_opt
) {
    if (out_has_lm5_opt) *out_has_lm5_opt = 0u;
    if (!facenp_base || !in_96x96x3 || !scratch_36864b || !slot3_arena_va || !out_emb_q7) {
        return Z8_FACENP_ERR_BAD_ARG;
    }
    if (scratch_bytes < Z8_FACENP_V3_SCRATCH_BYTES) return Z8_FACENP_ERR_SCRATCH_SMALL;
    const uint8_t *base  = (const uint8_t *)fp_to_cached_va((uintptr_t)facenp_base);
    uint8_t       *arena = (uint8_t *)fp_to_cached_va((uintptr_t)slot3_arena_va);
    int rc = z8_facenp_v3_validate_header_fast(base, facenp_bytes);
    if (rc != Z8_FACENP_OK) return rc;

    const Z8FaceNpHeader     *hdr  = (const Z8FaceNpHeader *)base;
    const Z8FaceNpV3StemBlob *stem = (const Z8FaceNpV3StemBlob *)(base + hdr->stem_off);
    const Z8FaceNpV3HeadBlob *head = (const Z8FaceNpV3HeadBlob *)(base + hdr->head_off);

    int16_t *r1_in  = (int16_t *)(void *)(arena + Z8_FACENP_V3_OFF_REG1_IN);
    int16_t *r1_out = (int16_t *)(void *)(arena + Z8_FACENP_V3_OFF_REG1_OUT);
    int16_t *r2_in  = (int16_t *)(void *)(arena + Z8_FACENP_V3_OFF_REG2_IN);
    int16_t *r2_out = (int16_t *)(void *)(arena + Z8_FACENP_V3_OFF_REG2_OUT);

#ifndef Z8_FACEPRIO_HOST_TEST
    /* ARMv8.0-A integer NEON stem (~5.5-7.1 ms vs ~51.4 ms scalar, 0-LSB bit-exact!) */
    z8_facenp_v3_stem_neon(
        (const Z8FaceNpV3StemBlob *)(const void *)stem, in_96x96x3,
        r1_out, (int16_t *)(void *)scratch_36864b, r1_in,
        hdr->stem_out_min, hdr->stem_out_max
    );
#else
    fp_v3_conv3x3_s2(0, stem, in_96x96x3, r1_out);
    fp_v3_conv3x3_s2(1, stem, r1_out, (int16_t *)(void *)scratch_36864b);
    fp_v3_stem_s2(hdr, stem, (const int16_t *)(const void *)scratch_36864b, r1_in);
#endif

    rc = fp_v3_dispatch_and_sync(hdr, base, arena, facenp_dsp_va, slot3_arena_dsp_va, ops, 1u);
    if (rc != Z8_FACENP_OK) return rc;
    fp_v3_bridge(hdr, r1_out, r2_in);
    rc = fp_v3_dispatch_and_sync(hdr, base, arena, facenp_dsp_va, slot3_arena_dsp_va, ops, 2u);
    if (rc != Z8_FACENP_OK) return rc;

    int16_t feat[Z8_FACENP_V3_HEAD_IN_DIM];
    fp_v3_pyr_pool(r2_out, feat);
    fp_v3_head_fc_norm(hdr, head, feat, out_emb_q7);
    if ((hdr->flags & Z8_FACENP_V2_FLAG_HAS_LM5_HEAD) != 0u && out_lm5_q12_opt) {
        fp_v3_head_lm5((const Z8FaceNpV3Lm5Blob *)(base + hdr->lm5_head_off),
                       hdr->lm5_out_rshift, feat, out_lm5_q12_opt);
        if (out_has_lm5_opt) *out_has_lm5_opt = 1u;
    }
    return Z8_FACENP_OK;
}

/* Square 96x96 ArcFace canonical 5-pt template = ARCFACE_DST_112 * (96/112) in Q8 */
static const int32_t k_fp_arcface_dst96x96_q8[10] = {
     8403, 11343, 16136, 11301, 12294, 15741, 9117, 20268, 15521, 20232
};

static FP_R131_FS_SEC int32_t fp_v3_bilerp(
    const z8_nv12_frame_t *f, int ch, int32_t sx8, int32_t sy8
) {
    const uint8_t *plane = (ch == 0) ? f->y_plane : (f->uv_plane + (ch - 1));
    uint32_t stride      = (ch == 0) ? f->y_stride : f->uv_stride;
    int32_t step         = (ch == 0) ? 1 : 2;
    int32_t max_x        = (int32_t)(ch == 0 ? f->width  : (f->width  >> 1)) - 1;
    int32_t max_y        = (int32_t)(ch == 0 ? f->height : (f->height >> 1)) - 1;
    int32_t x8           = (ch == 0) ? sx8 : ((sx8 - 128) >> 1);
    int32_t y8           = (ch == 0) ? sy8 : ((sy8 - 128) >> 1);
    int32_t ix = x8 >> 8, iy = y8 >> 8, fx = x8 & 255, fy = y8 & 255;
    int32_t x0 = fp_clamp_i32(ix, 0, max_x) * step;
    int32_t x1 = fp_clamp_i32(ix + 1, 0, max_x) * step;
    const uint8_t *r0 = plane + (size_t)fp_clamp_i32(iy, 0, max_y) * stride;
    const uint8_t *r1 = plane + (size_t)fp_clamp_i32(iy + 1, 0, max_y) * stride;
    int32_t t = (int32_t)r0[x0] * (256 - fx) + (int32_t)r0[x1] * fx;
    int32_t b = (int32_t)r1[x0] * (256 - fx) + (int32_t)r1[x1] * fx;
    return (t * (256 - fy) + b * fy + 32768) >> 16;
}

static FP_R131_FV_SEC int fp_nv12_sim_align_96x96_rgb(
    const z8_nv12_frame_t *frame,
    const int32_t          src_lm_q8[10],
    int8_t                *out_96x96x3,
    z8_sim_xform_q12_t    *out_xform_opt
) {
    z8_sim_xform_q12_t xf;
#if !defined(Z8_FACEPRIO_HOST_TEST) || defined(Z8_FACENP_V3_USE_REAL_SIM_ALIGN)
    int rc = z8_sim_solve_umeyama_q12(src_lm_q8, k_fp_arcface_dst96x96_q8, &xf);
    if (out_xform_opt) *out_xform_opt = xf;
    if (rc != 0 || !xf.valid) return -2;
#else
    (void)k_fp_arcface_dst96x96_q8;
    if (z8_nv12_sim_align_96x64_rgb(frame, src_lm_q8, out_96x96x3, &xf) != 0 || !xf.valid) return -2;
    xf.tx_q12 += xf.a_q12 * 16;
    xf.ty_q12 += xf.b_q12 * 16;
    xf.a_q12   = (xf.a_q12 * 2 + 1) / 3;
    xf.b_q12   = (xf.b_q12 * 2 + 1) / 3;
    if (out_xform_opt) *out_xform_opt = xf;
#endif

    int32_t a = xf.a_q12, b = xf.b_q12, tx = xf.tx_q12, ty = xf.ty_q12;
    int8_t *dst = out_96x96x3;
    for (int32_t oy = 0; oy < 96; ++oy) {
        int32_t sx13 = (tx * 2) - b * (2 * oy + 1) + a;
        int32_t sy13 = (ty * 2) + a * (2 * oy + 1) + b;
        for (int32_t ox = 0; ox < 96; ++ox, sx13 += a * 2, sy13 += b * 2) {
            int32_t sx8 = ((sx13 + 16) >> 5) - 128;
            int32_t sy8 = ((sy13 + 16) >> 5) - 128;
            int32_t yv = fp_v3_bilerp(frame, 0, sx8, sy8);
            int32_t d  = fp_v3_bilerp(frame, 1, sx8, sy8) - 128;
            int32_t e  = fp_v3_bilerp(frame, 2, sx8, sy8) - 128;
            dst[0] = (int8_t)(fp_clamp_i32(yv + ((359 * e + 128) >> 8), 0, 255) - 128);
            dst[1] = (int8_t)(fp_clamp_i32(yv - ((88 * d + 183 * e + 128) >> 8), 0, 255) - 128);
            dst[2] = (int8_t)(fp_clamp_i32(yv + ((454 * d + 128) >> 8), 0, 255) - 128);
            dst += 3;
        }
    }
    return 0;
}

typedef struct fp_facenp_env {
    const z8_land5_model_t *land5_mdl;
    const void             *facenp_ptr;
    void                   *slot3_arena_va;
    uint32_t                facenp_bytes;
    uint32_t                facenp_dsp_va;
    uint32_t                slot3_arena_dsp;
} fp_facenp_env_t;

#if defined(Z8_ENROLL_DETAIL)
/* Refine at most 1/4 of the way towards the high-detail flip ensemble.
 * All five points must agree within 1/16 of crop width; fallback is unchanged. */
static FP_R124_AIEXT_SEC int en_refine(z8_fp_worker_ctx_t *ctx,
        const z8_fp_roi_slot_t *slot,int32_t lm[10]) {
    unsigned idx=ctx->align_index-1u;
    if (idx>=3 || !ctx->detail_lm[idx].valid ||
        slot!=(idx ? &ctx->blend.roi[idx-1] : &ctx->rois[5])) return 0;
    for(int k=0;k<10;k++){
        int32_t q=ctx->detail_lm[idx].pt[k];
        int32_t lim=(k&1)?slot->roi_h:slot->roi_w;
        if(q<0 || q>=lim*256 || lm[k]<0 || lm[k]>=lim*256 ||
           lm[k]-q>lim*16 || q-lm[k]>lim*16) return 0;
    }
    for(int k=0;k<10;k++)lm[k]=(3*lm[k]+ctx->detail_lm[idx].pt[k]+2)/4;
    return 1;
}
#endif

static FP_R131_CORE_SEC int fp_run_facenp_align(
    z8_fp_worker_ctx_t     *ctx,
    const z8_land5_model_t *land5_mdl,
    const z8_nv12_frame_t  *roi_frame,
    const z8_fp_roi_slot_t *slot,
    int                     is_v3,
    int32_t                 out_l5_lm_q8[10],
    z8_sim_xform_q12_t     *out_xf,
    int                    *out_have_lm
) {
    static const uint8_t k_fb_lm[10] = { 82u, 100u, 174u, 100u, 128u, 148u, 92u, 194u, 164u, 194u };
    int have_lm = 0;
    if (land5_mdl) {
        z8_land5_roi_t l5_box;
        int32_t lm_q12[10];
#ifndef Z8_FACEPRIO_HOST_TEST
        int track_l5 = z8_bhaf_people_serial_active();
        uint64_t tl5_0 = track_l5 ? w_now_us() : 0u;
#endif
        if (z8_nv12_crop_land5_roi_48x48_rgb0(
                roi_frame, slot->local_req.x0, slot->local_req.y0,
                slot->local_req.x1, slot->local_req.y1, 307, &l5_box, ctx->a1a_ws) == 0 &&
            z8_land5_infer_neon(land5_mdl, ctx->a1a_ws, ctx->a1a_ws + Z8_LAND5_INPUT_BYTES,
                                Z8_LAND5_SCRATCH_BYTES, lm_q12) == 0) {
            z8_land5_roi_q12_to_frame_q8(&l5_box, lm_q12, out_l5_lm_q8);
            have_lm = 1;
        }
#ifndef Z8_FACEPRIO_HOST_TEST
        if (track_l5) {
            uint64_t tl5_1 = w_now_us();
            z8_fhb1_on_land5_done((tl5_1 >= tl5_0) ? (uint32_t)(tl5_1 - tl5_0) : 0u, have_lm);
        }
#endif
    }
#if defined(Z8_ENROLL_DETAIL)
    if (have_lm && ctx->align_index) en_refine(ctx,slot,out_l5_lm_q8);
#endif
    *out_have_lm = have_lm;
    int8_t *rgb_buf = is_v3 ? ctx->a1a_ws : (ctx->a1a_ws + Z8_LAND5_INPUT_BYTES);
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 0 && !have_lm) continue;
        if (pass == 1) {
            *out_have_lm=0;
            int32_t bx0 = slot->local_req.x0, by0 = slot->local_req.y0;
            int32_t bw  = slot->local_req.x1 - bx0, bh = slot->local_req.y1 - by0;
            if (bw < 4 || bh < 4) return -1;
            for (uint32_t k = 0u; k < 5u; ++k) {
                out_l5_lm_q8[2u * k]      = (bx0 << 8) + bw * (int32_t)k_fb_lm[2u * k];
                out_l5_lm_q8[2u * k + 1u] = (by0 << 8) + bh * (int32_t)k_fb_lm[2u * k + 1u];
            }
        }
        if ((is_v3 ? fp_nv12_sim_align_96x96_rgb(roi_frame, out_l5_lm_q8, rgb_buf, out_xf)
                   : z8_nv12_sim_align_96x64_rgb(roi_frame, out_l5_lm_q8, rgb_buf, out_xf)) == 0) {
            return 0;
        }
    }
    return -1;
}

/* Shared V1/V2/V3 align + infer helper (eliminates worker_tick & enroll_tick duplication!) */
static FP_R131_LMENU_SEC int fp_run_facenp_v2_or_v3(
    z8_fp_worker_ctx_t     *ctx,
    const fp_facenp_env_t  *fe,
    const z8_nv12_frame_t  *roi_frame,
    const z8_fp_roi_slot_t *slot,
    int8_t                  out_emb128[128],
    int16_t                *out_lm5_opt,
    uint8_t                *out_has_lm5_opt,
    int32_t                 out_l5_lm_q8[10],
    z8_sim_xform_q12_t     *out_xf,
    uint8_t                *out_meta /* bit0=have_l5_lm, bit1=is_v3 */
) {
    const Z8FaceNpHeader *fh = (const Z8FaceNpHeader *)fe->facenp_ptr;
    int is_v3 = (fh && fe->facenp_bytes >= 256u &&
                 fh->magic == Z8_FACENP_MAGIC && fh->version == Z8_FACENP_V3_VERSION);
    int have_lm = 0;
    int arc = fp_run_facenp_align(ctx, fe->land5_mdl, roi_frame, slot, is_v3, out_l5_lm_q8, out_xf, &have_lm);
    if (out_meta) *out_meta = (uint8_t)(have_lm | (is_v3 << 1));
    if (arc != 0) return -1;

    int8_t *rgb_buf  = is_v3 ? ctx->a1a_ws : (ctx->a1a_ws + Z8_LAND5_INPUT_BYTES);
    int8_t *stem_scr = is_v3 ? (ctx->a1a_ws + (96u * 96u * 3u)) : (rgb_buf + (96u * 64u * 3u));
    fp_zero_bytes(out_emb128, 128u);
#ifndef Z8_FACEPRIO_HOST_TEST
    int track_fn = is_v3 ? 1 : z8_bhaf_people_serial_active();
    uint64_t tfn_0 = track_fn ? w_now_us() : 0u;
#endif
    int fn_rc;
    if (is_v3) {
        fn_rc = z8_facenp_v3_infer_e2e(fe->facenp_ptr, fe->facenp_bytes, fe->facenp_dsp_va, rgb_buf,
                                       stem_scr, Z8_FACENP_V3_SCRATCH_BYTES,
                                       fe->slot3_arena_va, fe->slot3_arena_dsp, fp_dsp_ops(),
                                       out_emb128, out_lm5_opt, out_has_lm5_opt);
    } else {
        fn_rc = z8_facenp_infer_e2e_v2(fe->facenp_ptr, fe->facenp_bytes, fe->facenp_dsp_va, rgb_buf,
                                       stem_scr, Z8_FACENP_STEM_SCRATCH_BYTES,
                                       fe->slot3_arena_va, fe->slot3_arena_dsp, fp_dsp_ops(),
                                       out_emb128, out_lm5_opt, out_has_lm5_opt);
    }
#ifndef Z8_FACEPRIO_HOST_TEST
    if (track_fn) {
        uint64_t tfn_1 = w_now_us();
        z8_fhb1_on_facenp_done((tfn_1 >= tfn_0) ? (uint32_t)(tfn_1 - tfn_0) : 0u, fn_rc == Z8_FACENP_OK);
    }
#endif
    return fn_rc;
}

/* ============================================================================
 * 5c. C 4.63 Safety Audits, Dual-Model / A1A-Primary Helpers, cand_cache[6],
 *     Unbiased Multi-Face Conflict Arbitration & 'FPST' Telemetry Publisher
 *     (Placed in .af_r113.r116 and .pbf462 -> 0 B .ai_core growth, 0 FP/SIMD/LLSC!)
 * ============================================================================ */

/* Task 2 (P0-1c): Generic bounds-checked read-only NeuPro-S pcs + extra <= 16 audit
 * for Z8NP v1/v2/v3 payloads. Returns 1 if ANY channel violates pcs + extra > 16 or
 * registry structure is malformed (fail-closed); returns 0 if all channels are safe. */
static FP_463_AIEXT int fp_facenp_audit_neupro_pcs(
    const uint8_t *payload,
    uint32_t       payload_sz,
    uint32_t       ver
) {
    (void)ver;
    if (!payload || payload_sz < 256u || (((uintptr_t)payload) & 3u) != 0u) return 1;
    const uint32_t *hdr32 = (const uint32_t *)(const void *)payload;
    if (hdr32[0] != Z8_FACENP_MAGIC) return 1;

    for (uint32_t r = 0u; r < 2u; ++r) {
        uint32_t ro = hdr32[8u + r * 2u];
        uint32_t rs = hdr32[9u + r * 2u];
        if ((ro & 3u) != 0u || rs < 0x80u || ro > payload_sz || rs > (payload_sz - ro)) return 1;
        const uint8_t  *rb   = payload + ro;
        const uint32_t *rb32 = (const uint32_t *)(const void *)rb;
        if (rb32[15] != 0x5AA5A55Au) return 1;
        uint32_t n_tasks = rb32[2];
        if (n_tasks == 0u || n_tasks > 32u || (0x50u + n_tasks * 0x2Cu) > rs) return 1;

        for (uint32_t ti = 0u; ti < n_tasks; ++ti) {
            const uint32_t *tu = (const uint32_t *)(const void *)(rb + 0x50u + ti * 0x2Cu);
            uint32_t b_off     = tu[1];
            uint32_t clip_off  = tu[2];
            uint32_t pcs_off   = tu[3];
            uint32_t sc_off    = tu[4];
            uint32_t extra_off = tu[7];
            uint32_t desc_off  = tu[8];

            uint32_t span_cout = (sc_off > pcs_off)
                               ? (sc_off - pcs_off)
                               : ((clip_off > b_off) ? ((clip_off - b_off) >> 2u) : 0u);
            uint32_t td_cout   = ((desc_off & 3u) == 0u && desc_off <= rs && (rs - desc_off) >= 24u)
                               ? (((const uint32_t *)(const void *)(rb + desc_off))[5] >> 2u) : 0u;
            uint32_t cout      = (td_cout > 0u && td_cout <= span_cout) ? td_cout : span_cout;
            if (cout == 0u || cout > 2048u || pcs_off > rs || cout > (rs - pcs_off)) return 1;
            if (extra_off != 0u && (extra_off > rs || cout > (rs - extra_off))) return 1;

            for (uint32_t co = 0u; co < cout; ++co) {
                int32_t pcs_c = (int32_t)(uint8_t)rb[pcs_off + co];
                int32_t ext_c = (extra_off != 0u) ? (int32_t)(int8_t)rb[extra_off + co] : 0;
                if (pcs_c + ext_c > 16) return 1;
            }
        }
    }
    return 0;
}

static FP_463_R113 void fp_refresh_facenp_audit(
    fp_463_tail_t         *t,
    volatile Z8AiHubState *hub,
    const void            *facenp_ptr,
    uint32_t               facenp_bytes
) {
    if (!t) return;
    if (!facenp_ptr || facenp_bytes < 256u || (((uintptr_t)facenp_ptr) & 3u) != 0u) {
        if (t->facenp_audited_ptr != (const void *)0 || t->facenp_fp != 0u) {
            t->facenp_audited_ptr = (const void *)0;
            t->facenp_audited_bytes = t->facenp_audited_hdr_crc = t->facenp_fp = 0u;
            t->facenp_pcs_bad = t->facenp_emb_dim = 0u;
            t->gal_audit_fp = 0xFFFFFFFFu;
        }
        return;
    }
    const uint32_t *h32 = (const uint32_t *)facenp_ptr;
    uint32_t magic    = h32[0];
    uint32_t ver      = h32[1];
    uint32_t pay_crc  = h32[4];
    uint32_t slot_crc = hub ? hub->slots[Z8_AI_SLOT_FACENP].computed_crc32 : 0u;
    uint32_t key_crc  = h32[5] ^ pay_crc ^ slot_crc;

    if (t->facenp_audited_ptr == facenp_ptr &&
        t->facenp_audited_bytes == facenp_bytes &&
        t->facenp_audited_hdr_crc == key_crc) {
        return;
    }
    t->facenp_audited_ptr     = facenp_ptr;
    t->facenp_audited_bytes   = facenp_bytes;
    t->facenp_audited_hdr_crc = key_crc;
    t->facenp_emb_dim         = (magic == Z8_FACENP_MAGIC && ver == Z8_FACENP_V3_VERSION)
                              ? (uint8_t)Z8_FACENP_V3_EMB_DIM : (uint8_t)Z8_FACENP_EMB_DIM;
    uint32_t fp = slot_crc ? slot_crc : (z8_ai_crc32_buf((const uint8_t *)facenp_ptr, 256u) ^ pay_crc);
    t->facenp_fp      = fp ? fp : 1u;
    t->facenp_pcs_bad = (uint8_t)(fp_facenp_audit_neupro_pcs((const uint8_t *)facenp_ptr, facenp_bytes, ver) ? 1u : 0u);
    t->gal_audit_fp   = 0xFFFFFFFFu;
}

/* Shared AI Hub model slot resolver (deduplicates worker_tick / enroll_tick / pbf_infer!) */
typedef struct fp_hub_models {
    const void             *facenp_ptr;
    const z8_a1a_model_t   *a1a_mdl;
    const z8_land5_model_t *land5_mdl;
    uint32_t                facenp_bytes;
    uint8_t                 facenp_is_v2;
    uint8_t                 models_loading;
    uint8_t                 _pad[2];
} fp_hub_models_t;

static FP_463_PBF void fp_hub_fetch_models(
    volatile Z8AiHubState *hub,
    int                    allow_other_ldr,
    int                    allow_slot3,
    fp_hub_models_t       *out
) {
    out->facenp_ptr = (const void *)0;
    out->a1a_mdl    = (const z8_a1a_model_t *)0;
    out->land5_mdl  = (const z8_land5_model_t *)0;
    out->facenp_bytes = 0u; out->facenp_is_v2 = 0u; out->models_loading = 0u;
    if (!hub) return;
    uint32_t ls = __atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE);
    uint32_t qm = __atomic_load_n(&hub->snap_reserved[3], __ATOMIC_ACQUIRE);
    uint32_t as = __atomic_load_n(&hub->active_slot, __ATOMIC_ACQUIRE);
    if (ls != Z8_AI_LDR_IDLE || qm != 0u) out->models_loading = 1u;
    int fn_busy = allow_other_ldr
                ? (ls != Z8_AI_LDR_IDLE && (as == Z8_AI_SLOT_FACENP || as == Z8_AI_SLOT_BIRDNP))
                : (ls != Z8_AI_LDR_IDLE);
    if (allow_slot3 && !fn_busy &&
        __atomic_load_n(&hub->slots[Z8_AI_SLOT_FACENP].state, __ATOMIC_ACQUIRE) == Z8_AI_SLOT_COMMITTED &&
        hub->slots[Z8_AI_SLOT_FACENP].target_va != 0ULL &&
        z8_ai_slot3_active_magic(hub) == Z8_AI_MAGIC_FACENP) {
        const void *p = (const void *)fp_to_cached_va((uintptr_t)(
            hub->slots[Z8_AI_SLOT_FACENP].target_va + (uint64_t)hub->slots[Z8_AI_SLOT_FACENP].target_offset));
        uint32_t nb = hub->slots[Z8_AI_SLOT_FACENP].payload_bytes;
        out->facenp_ptr   = p;
        out->facenp_bytes = nb;
        if (nb >= (uint32_t)sizeof(Z8FaceNpHeader)) {
            const Z8FaceNpHeader *fh = (const Z8FaceNpHeader *)p;
            if (fh->magic == Z8_FACENP_MAGIC && fh->version >= Z8_FACENP_V2_VERSION &&
                (fh->flags & Z8_FACENP_V2_FLAG_HAS_LM5_HEAD) != 0u) {
                out->facenp_is_v2 = 1u;
            }
        }
    }
    if (__atomic_load_n(&hub->slots[Z8_AI_SLOT_FACE_A1A].state, __ATOMIC_ACQUIRE) == Z8_AI_SLOT_COMMITTED &&
        hub->slots[Z8_AI_SLOT_FACE_A1A].target_va != 0ULL) {
        const z8_a1a_model_t *cm = (const z8_a1a_model_t *)fp_to_cached_va((uintptr_t)hub->slots[Z8_AI_SLOT_FACE_A1A].target_va);
        if (cm->magic == Z8_A1A_MODEL_MAGIC && cm->version == Z8_A1A_MODEL_VERSION) out->a1a_mdl = cm;
    }
    if (__atomic_load_n(&hub->slots[Z8_AI_SLOT_FACE_LAND5].state, __ATOMIC_ACQUIRE) == Z8_AI_SLOT_COMMITTED &&
        hub->slots[Z8_AI_SLOT_FACE_LAND5].target_va != 0ULL) {
        const z8_land5_model_t *cl = (const z8_land5_model_t *)fp_to_cached_va((uintptr_t)hub->slots[Z8_AI_SLOT_FACE_LAND5].target_va);
        if (cl->magic == Z8_LAND5_MAGIC && cl->version == Z8_LAND5_VERSION) out->land5_mdl = cl;
    }
}

/* Task 3.3: RAM-only per-person FACENP trustworthiness audit (100% leaf, NEVER mutates FACEGAL2.BIN!) */
static FP_463_CORE void fp_audit_gallery_facenp_trust(
    fp_463_tail_t         *t,
    const Z8FaceGalleryV2 *gal,
    uint32_t               gal_loaded,
    int                    force
) {
    if (!t) return;
    if (!gal_loaded || !gal || gal->magic != Z8_FACE_GALLERY_V2_MAGIC) {
        t->person_fn_valid_mask    = 0u;
        t->person_a1a_valid_mask   = 0xFFu;
        t->person_land5_valid_mask = 0xFFu;
        t->bundle_mismatch_flags   = 0u;
        t->a1a_primary_active      = t->facenp_pcs_bad ? 1u : 0u;
        return;
    }
    if (!force &&
        t->gal_audit_crc == gal->crc32 &&
        t->gal_audit_fp == t->facenp_fp &&
        t->gal_audit_a1a_fp == t->a1a_fp &&
        t->gal_audit_land5_fp == t->land5_fp &&
        t->gal_audit_dim == t->facenp_emb_dim &&
        t->gal_audit_pcs_bad == t->facenp_pcs_bad) {
        return;
    }

    uint8_t valid_mask = 0u;
    uint8_t a1a_valid_mask = 0u;
    uint8_t l5_valid_mask = 0u;
    uint32_t bundle_flags = 0u;
    uint8_t a1a_needed = t->facenp_pcs_bad ? 1u : 0u;
    uint32_t np = gal->person_count;
    if (np > Z8_ENROLL_MAX_UI_PERSONS) np = Z8_ENROLL_MAX_UI_PERSONS;
    uint32_t gdim = gal->embed_dim;
    uint32_t ffp  = t->facenp_fp;
    int global_ok = (t->facenp_pcs_bad == 0u && ffp != 0u &&
                     (gdim == 64u || gdim == 128u) && gdim == (uint32_t)t->facenp_emb_dim);

    for (uint32_t p = 0u; p < np; ++p) {
        const z8_face_person_v2_t *per = &gal->persons[p];
        if (!per->enabled || per->template_count == 0u) continue;
        uint32_t tcnt = (per->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                      ? (uint32_t)per->template_count : Z8_FACE_V2_MAX_TEMPLATES;
        z8_face_bundle_audit_t ba;
        z8_face_gallery_v2_audit_bundle(gal, p, ffp, t->a1a_fp, t->land5_fp, &ba);
        bundle_flags |= ba.status_flags;
        if (ba.a1a_match || t->a1a_fp == 0u) a1a_valid_mask |= (uint8_t)(1u << p);
        if (ba.land5_match || t->land5_fp == 0u) l5_valid_mask |= (uint8_t)(1u << p);
        int fp_match = (ba.fn_match != 0u) ? 1 : 0;
        int need_no_a1a = (!fp_match && gal->model_fingerprint == 0u && gal->reserved[0] == 0u);
        int fn_ok = global_ok && (fp_match || need_no_a1a);
        int has_a1a = 0;
        uint32_t fn_cnt = 0u;
        uint32_t fn_n2[Z8_FACE_V2_MAX_TEMPLATES];
        uint8_t  fn_idx[Z8_FACE_V2_MAX_TEMPLATES];
        uint8_t  fn_sl[Z8_FACE_V2_MAX_TEMPLATES];
        for (uint32_t ta = 0u; ta < tcnt; ++ta) {
            uint8_t btag = (uint8_t)(per->pose_tags[ta] & 0xC0u);
            if (btag == Z8_FACE_TAG_BACKEND_A1A) { has_a1a = 1; continue; }
            if (btag != Z8_FACE_TAG_BACKEND_FACENP || !fn_ok) continue;
            uint32_t norm2 = 0u;
            for (uint32_t d = 0u; d < gdim; ++d) {
                int32_t v = (int32_t)per->templates[ta][d];
                norm2 += (uint32_t)(v * v);
            }
            if (norm2 < 8000u || norm2 > 26000u) { fn_ok = 0; continue; }
            uint8_t sa = (uint8_t)(per->pose_tags[ta] & 3u);
            for (uint32_t k = 0u; k < fn_cnt; ++k) {
                if (fn_sl[k] == sa) continue;
                int32_t dot = 0;
                const int8_t *va = per->templates[ta];
                const int8_t *vb = per->templates[fn_idx[k]];
                for (uint32_t d = 0u; d < gdim; ++d) dot += (int32_t)va[d] * (int32_t)vb[d];
                /* Exact squared cosine >= (32702/32767)^2 = 0.998^2 (max 7.26e17 < UINT64_MAX) */
                if (dot > 0 &&
                    (uint64_t)dot * (uint64_t)dot * UINT64_C(1073676289) >=
                    (uint64_t)norm2 * (uint64_t)fn_n2[k] * UINT64_C(1069420804)) {
                    fn_ok = 0; break;
                }
            }
            fn_n2[fn_cnt]  = norm2;
            fn_idx[fn_cnt] = (uint8_t)ta;
            fn_sl[fn_cnt]  = sa;
            fn_cnt++;
        }
        if (need_no_a1a && has_a1a) fn_ok = 0;
        if (fn_ok && fn_cnt > 0u) valid_mask |= (uint8_t)(1u << p);
        else if (has_a1a && (a1a_valid_mask & (1u << p)) != 0u) a1a_needed = 1u;
    }

    t->person_fn_valid_mask    = valid_mask;
    t->person_a1a_valid_mask   = a1a_valid_mask;
    t->person_land5_valid_mask = l5_valid_mask;
    t->bundle_mismatch_flags   = bundle_flags;
    t->a1a_primary_active      = a1a_needed;
    t->gal_audit_crc           = gal->crc32;
    t->gal_audit_fp            = ffp;
    t->gal_audit_a1a_fp        = t->a1a_fp;
    t->gal_audit_land5_fp      = t->land5_fp;
    t->gal_audit_dim           = t->facenp_emb_dim;
    t->gal_audit_pcs_bad       = t->facenp_pcs_bad;
#ifndef Z8_FACEPRIO_HOST_TEST
    {
        volatile z8_async_af_telem_t *asy = z8_asy1_get();
        if (asy) {
            asy->ppl_bundle_mismatch_flags = bundle_flags;
            asy->ppl_valid_masks_packed    = (uint32_t)valid_mask
                                           | ((uint32_t)a1a_valid_mask << 8)
                                           | ((uint32_t)l5_valid_mask << 16);
            asy->ppl_facenp_fp_loaded      = ffp;
            asy->ppl_a1a_fp_loaded         = t->a1a_fp;
            asy->ppl_land5_fp_loaded       = t->land5_fp;
        }
    }
#endif
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST)
#define FP_VAULT_MIG_SEC __attribute__((noinline, section(".face_vault.migrate.worker")))
#else
#define FP_VAULT_MIG_SEC __attribute__((noinline))
#endif

typedef struct fp_vault_mig_cb_ctx {
    z8_fp_worker_ctx_t *ctx;
    fp_facenp_env_t     fe;
} fp_vault_mig_cb_ctx_t;

static FP_VAULT_MIG_SEC int fp_vault_extract_facenp_cb(
    void                   *user_ctx,
    const uint16_t         *thumb_rgb565,
    uint32_t                thumb_w,
    uint32_t                thumb_h,
    const Z8FaceSampleMeta *meta,
    uint32_t                person_idx,
    uint32_t                sample_slot,
    uint32_t                target_facenp_fp,
    uint32_t                target_embed_dim,
    int8_t                 *out_embed
) {
    (void)meta;
    (void)person_idx;
    (void)sample_slot;
    (void)target_facenp_fp;
    fp_vault_mig_cb_ctx_t *mc = (fp_vault_mig_cb_ctx_t *)user_ctx;
    if (!mc || !mc->ctx || !thumb_rgb565 || !out_embed ||
        thumb_w < 32u || thumb_h < 32u ||
        (target_embed_dim != 64u && target_embed_dim != 128u)) {
        return -1;
    }

    z8_fp_worker_ctx_t *ctx = mc->ctx;
    z8_fp_roi_slot_t *slot = &ctx->rois[5];
    uint32_t dw = (thumb_w <= (uint32_t)Z8_FP_ROI_MAX_DIM) ? (thumb_w & ~1u) : ((uint32_t)Z8_FP_ROI_MAX_DIM & ~1u);
    uint32_t dh = (thumb_h <= (uint32_t)Z8_FP_ROI_MAX_DIM) ? (thumb_h & ~1u) : ((uint32_t)Z8_FP_ROI_MAX_DIM & ~1u);
    if (dw < 32u || dh < 32u) return -1;

    fp_zero_bytes(&slot->local_req, sizeof(slot->local_req));
    slot->roi_w     = (int32_t)dw;
    slot->roi_h     = (int32_t)dh;
    slot->roi_step  = 1;
    slot->tear_flag = 0u;
    slot->rot_mode  = 0u;
    /* Invert Z8FaceVault's +30% portrait margin and -4% upward forehead shift */
    slot->local_req.x0 = (int16_t)(((int32_t)dw * 12) / 100);
    slot->local_req.y0 = (int16_t)(((int32_t)dh * 15) / 100);
    slot->local_req.x1 = (int16_t)(((int32_t)dw * 88) / 100);
    slot->local_req.y1 = (int16_t)(((int32_t)dh * 91) / 100);

    for (uint32_t y = 0u; y < dh; ++y) {
        uint32_t sy = (y * thumb_h) / dh;
        const uint16_t *srow = thumb_rgb565 + (size_t)sy * (size_t)thumb_w;
        uint8_t *yrow = slot->y_buf + (size_t)y * (size_t)dw;
        uint8_t *urow = slot->uv_buf + (size_t)(y >> 1u) * (size_t)dw;
        for (uint32_t x = 0u; x < dw; ++x) {
            uint16_t px = srow[(x * thumb_w) / dw];
            int32_t r5 = (int32_t)((px >> 11u) & 0x1Fu);
            int32_t g6 = (int32_t)((px >> 5u)  & 0x3Fu);
            int32_t b5 = (int32_t)(px & 0x1Fu);
            int32_t r8 = (r5 << 3) | (r5 >> 2);
            int32_t g8 = (g6 << 2) | (g6 >> 4);
            int32_t b8 = (b5 << 3) | (b5 >> 2);
            int32_t yv = (77 * r8 + 150 * g8 + 29 * b8 + 128) >> 8;
            yrow[x] = (uint8_t)fp_clamp_i32(yv, 0, 255);
            if (((y & 1u) == 0u) && ((x & 1u) == 0u)) {
                int32_t uv = ((-43 * r8 - 85 * g8 + 128 * b8 + 128) >> 8) + 128;
                int32_t vv = ((128 * r8 - 107 * g8 - 21 * b8 + 128) >> 8) + 128;
                urow[x]      = (uint8_t)fp_clamp_i32(uv, 0, 255);
                urow[x + 1u] = (uint8_t)fp_clamp_i32(vv, 0, 255);
            }
        }
    }

    z8_nv12_frame_t rframe;
    fp_zero_bytes(&rframe, sizeof(rframe));
    rframe.y_plane   = slot->y_buf;
    rframe.uv_plane  = slot->uv_buf;
    rframe.width     = dw;
    rframe.height    = dh;
    rframe.y_stride  = dw;
    rframe.uv_stride = dw;

    int8_t emb128[128];
    int16_t lm5_tmp[10];
    uint8_t has_lm5 = 0u;
    int32_t l5_q8[10];
    z8_sim_xform_q12_t xf;
    uint8_t fmeta = 0u;
    int fn_rc = fp_run_facenp_v2_or_v3(
        ctx, &mc->fe, &rframe, slot, emb128, lm5_tmp, &has_lm5, l5_q8, &xf, &fmeta
    );
    if (fn_rc != Z8_FACENP_OK) return -2;

    for (uint32_t d = 0u; d < target_embed_dim; ++d) {
        out_embed[d] = emb128[d];
    }
    return 0;
}

static FP_VAULT_MIG_SEC void fp_maybe_auto_migrate_vault_0x9(
    z8_fp_worker_ctx_t     *ctx,
    volatile Z8AiHubState  *hub,
    const z8_land5_model_t *land5_mdl,
    const void             *facenp_ptr,
    uint32_t                facenp_bytes
) {
    if (!ctx || !ctx->gal_v2_loaded || !facenp_ptr || facenp_bytes < 256u) return;
    fp_463_tail_t *t = &ctx->t463;
    if (t->facenp_pcs_bad != 0u || t->facenp_fp == 0u) return;
    if ((t->bundle_mismatch_flags & (Z8_FACE_BAUDIT_LEGACY_UNBOUND | Z8_FACE_BAUDIT_FN_MISMATCH)) == 0u) {
        return;
    }

    const Z8FaceVault *v64 = z8_face_vault_get(0);
    if (!v64 || v64->hdr.magic != Z8_FACE_VAULT_MAGIC) return;

    uint32_t sig32 = t->facenp_fp ^ ctx->gallery_v2.crc32 ^ v64->hdr.seq;
    uint8_t  sig8  = (uint8_t)(((sig32 ^ (sig32 >> 8) ^ (sig32 >> 16) ^ (sig32 >> 24)) & 0x7Fu) | 0x80u);
    if (t->_bundle_pad[0] == sig8) return; /* Already attempted on this exact (model, gallery, vault) tuple */

    void    *slot3_va  = (void *)0;
    uint32_t slot3_dsp = 0u;
    uint32_t fn_dsp    = 0u;
    if (hub) {
        int is_vid = (w_read_photo_video_mode() != 0u) ? 1 : 0;
        int vid_ok = (is_vid && fp_video_c2_live(hub)) ? 1 : 0;
        if (is_vid && !vid_ok) return;
        int rmode = vid_ok ? Z8_FACE_VIDEO_PREVIEW : 0;
#ifdef Z8_FACEPRIO_HOST_TEST
        z8_face_backend_choice_t bc = (fp_dsp_ops() != (const z8_facenp_dsp_ops_t *)0)
                                    ? Z8_FACE_BACKEND_NEUPRO_XL
                                    : z8_ai_select_face_backend(hub, (const z8_ai_loader_ops_t *)0, Z8_SUBJ_MODE_PEOPLE, rmode);
#else
        z8_face_backend_choice_t bc = z8_ai_select_face_backend(hub, (const z8_ai_loader_ops_t *)0, Z8_SUBJ_MODE_PEOPLE, rmode);
#endif
        if (bc != Z8_FACE_BACKEND_NEUPRO_XL) return;
        if (fp_get_slot3_arena(&slot3_va, &slot3_dsp) != 0 || !slot3_va) return;
        fn_dsp = slot3_dsp + hub->slots[Z8_AI_SLOT_FACENP].target_offset;
    } else {
        return;
    }

    t->_bundle_pad[0] = sig8;

    fp_vault_mig_cb_ctx_t cb_ctx;
    fp_zero_bytes(&cb_ctx, sizeof(cb_ctx));
    cb_ctx.ctx                = ctx;
    cb_ctx.fe.land5_mdl       = land5_mdl;
    cb_ctx.fe.facenp_ptr      = facenp_ptr;
    cb_ctx.fe.facenp_bytes    = facenp_bytes;
    cb_ctx.fe.facenp_dsp_va   = fn_dsp;
    cb_ctx.fe.slot3_arena_va  = slot3_va;
    cb_ctx.fe.slot3_arena_dsp = slot3_dsp;

    P0VaultReadOnlyView vview;
    p0_vault_view_from_v64(v64, &vview);

    P0VaultMigrateCfg mcfg;
    fp_zero_bytes(&mcfg, sizeof(mcfg));
    mcfg.target_facenp_fp           = t->facenp_fp;
    mcfg.target_a1a_fp              = t->a1a_fp;
    mcfg.target_land5_fp            = t->land5_fp;
    mcfg.target_embed_dim           = (uint32_t)t->facenp_emb_dim;
    mcfg.migrate_shadow_slots       = 1u;
    mcfg.allow_partial_on_vault_crc = 1u;
    mcfg.force_remigrate            = 0u;

    P0VaultMigrateReport mrep;
    int mrc = p0_vault_auto_migrate_run(
        &ctx->gallery_v2, &vview, &mcfg,
        fp_vault_extract_facenp_cb, &cb_ctx,
        &ctx->gallery_v2, &mrep
    );
    if ((mrc == (int)P0_MIG_OK || mrc == (int)P0_MIG_PARTIAL) && mrep.vips_migrated > 0u) {
        fp_cand_cache_clear(t);
        fp_audit_gallery_facenp_trust(t, &ctx->gallery_v2, ctx->gal_v2_loaded, 1);
#ifndef Z8_FACEPRIO_HOST_TEST
        __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_SAVE_FACEGAL, __ATOMIC_RELEASE);
#endif
    }
}

/* Loose cold acquisition needs at least one standard-strength score.
 * Reuse A1A's normal veto and margin checks. Do not tighten tracking,
 * reacquisition, explicit person thresholds or non-default lock levels. */
static FP_P0_REID_SEC int32_t fp_acquire_dual_floor(
    const z8_fp_worker_ctx_t *ctx, int32_t person, int32_t fn_sim,
    int32_t fn_threshold, int32_t dual_floor
) {
    if (dual_floor == 9830 && fn_threshold == 13107 &&
        ctx->p0_reid.state == (uint8_t)P0_STATE_UNLOCKED &&
        ctx->p0_reid.cfg.t_lock_q15 == 13107 &&
        ctx->gallery_v2.persons[person].custom_thresh_q15 <= 0 &&
        fn_sim < Z8_FP_R8_DEFAULT_SIM_THRESH_Q15) {
        return Z8_FP_R8_DEFAULT_SIM_THRESH_Q15;
    }
    return dual_floor;
}

static inline void fp_a1a_thresholds_for_sens(
    volatile Z8AiUiState *ui,
    int32_t              *out_dual_floor,
    int32_t              *out_primary_thr
) {
    uint32_t sens = ui ? __atomic_load_n(&ui->fp_sensitivity, __ATOMIC_ACQUIRE) : Z8_FP_SENS_STANDARD;
    int32_t dual_fl = (sens == Z8_FP_SENS_LOOSE) ? 9830 : (sens == Z8_FP_SENS_STRICT ? 13762 : 11796);
    if (out_dual_floor)  *out_dual_floor  = dual_fl;
    if (out_primary_thr) *out_primary_thr = dual_fl + 1966; /* 11796 / 13762 / 15728 */
}

/* Reuse LAND5 landmarks (l5_lm_q8) when already available to avoid running LAND5 twice (~19% CPU1 win!) */
static FP_463_PRIM int fp_run_a1a_on_roi(
    z8_fp_worker_ctx_t     *ctx,
    const z8_land5_model_t *land5_mdl,
    const z8_a1a_model_t   *a1a_mdl,
    const z8_nv12_frame_t  *roi_frame,
    const z8_fp_roi_slot_t *slot,
    int                     have_l5_lm,
    const int32_t           l5_lm_q8[10],
    int8_t                  out_a1a_emb128[128],
    int32_t                 out_lm_q8_opt[10]
) {
    if (!ctx || !a1a_mdl || !roi_frame || !slot || !out_a1a_emb128) return -1;
    fp_zero_bytes(out_a1a_emb128 + 64u, 64u);
    int rc = -1;
#ifndef Z8_FACEPRIO_HOST_TEST
    int track_a1a = z8_bhaf_people_serial_active();
    uint64_t ta_0 = track_a1a ? w_now_us() : 0u;
#endif
#if !defined(Z8_FACEPRIO_HOST_TEST) || defined(Z8_FACENP_V3_USE_REAL_SIM_ALIGN)
    if (have_l5_lm && l5_lm_q8 != (const int32_t *)0) {
        if (z8_nv12_sim_align_64x64_rgb0(roi_frame, l5_lm_q8, ctx->crop_buf_16k, (z8_sim_xform_q12_t *)0) == 0) {
            rc = z8_a1a_infer_neon(a1a_mdl, ctx->crop_buf_16k, ctx->a1a_ws, Z8_A1A_SCRATCH_BYTES, out_a1a_emb128);
        }
    }
#else
    (void)have_l5_lm; (void)l5_lm_q8;
#endif
    if (rc != 0) {
        if (land5_mdl != (const z8_land5_model_t *)0) {
            rc = z8_a1a_align_and_infer_nv12(
                land5_mdl, a1a_mdl, roi_frame,
                slot->local_req.x0, slot->local_req.y0,
                slot->local_req.x1, slot->local_req.y1,
                1, ctx->a1a_ws, sizeof(ctx->a1a_ws),
                out_a1a_emb128, out_lm_q8_opt
            );
        } else if (z8_nv12_crop_face_64x64_rgb0(roi_frame, &slot->local_req, ctx->crop_buf_16k) == 0) {
            rc = z8_a1a_infer_neon(a1a_mdl, ctx->crop_buf_16k, ctx->a1a_ws, Z8_A1A_SCRATCH_BYTES, out_a1a_emb128);
        }
    }
#ifndef Z8_FACEPRIO_HOST_TEST
    if (track_a1a) {
        uint64_t ta_1 = w_now_us();
        z8_fhb1_on_a1a_done((ta_1 >= ta_0) ? (uint32_t)(ta_1 - ta_0) : 0u, rc == 0);
    }
#endif
    if (rc == 0) {
        ctx->a1a_runs++;
        ctx->t463.telem_a1a_checks++;
    }
    return rc;
}

static FP_463_HIL void fp_match_v1_as_v2(
    const z8_face_gallery_t *gal,
    const int8_t             embed[64],
    int32_t                  thresh_q15,
    int32_t                  margin_q15,
    z8_face_v2_match_t      *out_m2
) {
    z8_reid_match_t m;
    z8_reid_match_gallery(gal, embed, thresh_q15, margin_q15, 1, &m);
    out_m2->person_idx     = m.person_idx;
    out_m2->best_sim_q15   = m.best_sim_q15;
    out_m2->second_sim_q15 = m.second_sim_q15;
    out_m2->priority_rank  = m.priority_rank;
}

/* Unified exact-backend masked matcher for both trusted FACENP (valid_mask=person_fn_valid_mask)
 * and A1A-Primary (valid_mask=0xFFu); relies on z8_face_geom_v2's exact 64-bit isqrt64 cosine. */
static FP_463_CORE void fp_match_v2_masked(
    const Z8FaceGalleryV2 *gal,
    uint8_t                valid_mask,
    const int8_t          *embed,
    uint8_t                btag,
    int32_t                global_thresh_q15,
    int32_t                margin_q15,
    z8_face_v2_match_t    *out_match
) {
    if (!out_match) return;
    out_match->person_idx     = -1;
    out_match->best_tmpl_idx  = -1;
    out_match->best_sim_q15   = -32768;
    out_match->second_sim_q15 = -32768;
    out_match->priority_rank  = 255u;
    out_match->best_pose_tag  = 0u;
    out_match->_pad[0] = out_match->_pad[1] = 0u;

    if (!gal || !embed || valid_mask == 0u ||
        gal->magic != Z8_FACE_GALLERY_V2_MAGIC || gal->person_count == 0u) {
        return;
    }
    uint32_t np = gal->person_count;
    if (np > Z8_ENROLL_MAX_UI_PERSONS) np = Z8_ENROLL_MAX_UI_PERSONS;

    int32_t top1_sim = -32768, top2_sim = -32768;
    int32_t top1_idx = -1, top1_tmpl = -1, top1_thr = global_thresh_q15;
    uint8_t top1_prio = 255u, top1_pose = 0u;

    for (uint32_t p = 0u; p < np; ++p) {
        if ((valid_mask & (1u << p)) == 0u) continue;
        const z8_face_person_v2_t *per = &gal->persons[p];
        if (!per->enabled || per->template_count == 0u) continue;
        int32_t p_tmpl = -1;
        int p_leg = 0;
        int32_t p_anc = z8_face_gallery_v2_score_anchor_only(gal, p, embed, btag, &p_tmpl, &p_leg);
        if (p_leg || p_tmpl < 0) continue;
        int32_t p_thr = (per->custom_thresh_q15 > 0) ? per->custom_thresh_q15 : global_thresh_q15;
        int32_t p_sim = p_anc;
        if (p_anc >= (p_thr - 1311)) {
            int32_t p_full = z8_face_gallery_v2_score_person_backend(gal, p, embed, btag, &p_tmpl);
            if (p_full > p_sim) p_sim = p_full;
        }
        if (p_sim > top1_sim) {
            top2_sim  = top1_sim;
            top1_sim  = p_sim;
            top1_idx  = (int32_t)p;
            top1_tmpl = p_tmpl;
            top1_prio = per->priority_rank;
            top1_pose = per->pose_tags[(uint32_t)p_tmpl];
            top1_thr  = p_thr;
        } else if (p_sim > top2_sim) {
            top2_sim = p_sim;
        }
    }
    out_match->best_sim_q15   = top1_sim;
    out_match->second_sim_q15 = top2_sim;
    if (top1_idx >= 0 && top1_sim >= top1_thr &&
        (top2_sim == -32768 || (top1_sim - top2_sim) >= margin_q15)) {
        out_match->person_idx    = top1_idx;
        out_match->best_tmpl_idx = top1_tmpl;
        out_match->priority_rank = top1_prio;
        out_match->best_pose_tag = top1_pose;
    }
}

static FP_463_AIEXT uint16_t fp_db_lookup_gen16(const z8_subject_db_t *db, int32_t gid) {
    if (!db || gid < 0) return 0u;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE &&
            db->groups[g].group_id == gid) {
            return (uint16_t)(db->groups[g].generation_id & 0xFFFFu);
        }
    }
    return 0u;
}

static FP_463_CORE void fp_cand_cache_prune(
    fp_463_tail_t               *t,
    const z8_subject_db_t       *db,
    const z8_face_geom_result_t *geom_res,
    uint32_t                     cand_count,
    uint64_t                     now
) {
    if (!t) return;
    for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
        fp_cand_cache_entry_t *e = &t->cand_cache[c];
        if (!e->valid) continue;
        int vis = 0;
        for (uint32_t g = 0u; g < cand_count; ++g) {
            if (geom_res[g].group_id == e->gid) { vis = 1; break; }
        }
        if (!vis || fp_db_lookup_gen16(db, e->gid) != e->gen16 ||
            now < e->ts_us || (now - e->ts_us) > UINT64_C(800000)) {
            e->valid = 0u;
            e->gid   = -1;
        } else {
            e->flags = (uint16_t)((e->flags & ~(Z8_FP_FTF_PROBED_NOW | Z8_FP_FTF_WINNER | Z8_FP_FTF_CONFLICT_REJ))
                                  | Z8_FP_FTF_CACHED);
        }
    }
}

static FP_463_FV void fp_cand_cache_store(
    fp_463_tail_t               *t,
    const z8_subject_db_t       *db,
    const fp_cand_cache_entry_t *src,
    uint8_t                      tear_flag
) {
    if (!t || !src || src->gid < 0) return;
    fp_cand_cache_entry_t *ce = (fp_cand_cache_entry_t *)0;
    int32_t empty_i = -1;
    uint32_t oldest_i = 0u;
    uint64_t oldest_ts = UINT64_MAX;
    for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
        fp_cand_cache_entry_t *e = &t->cand_cache[c];
        if (e->valid && e->gid == src->gid) { ce = e; break; }
        if (!e->valid && empty_i < 0) empty_i = (int32_t)c;
        if (e->valid && e->ts_us < oldest_ts) { oldest_ts = e->ts_us; oldest_i = c; }
    }
    if (!ce) ce = &t->cand_cache[(empty_i >= 0) ? (uint32_t)empty_i : oldest_i];
    uint16_t g16 = fp_db_lookup_gen16(db, src->gid);
    if (tear_flag == 0u) {
        *ce = *src;
        ce->gen16 = g16;
        ce->valid = 1u;
    } else if (!ce->valid || ce->gid != src->gid) {
        fp_zero_bytes(ce, sizeof(*ce));
        ce->gid = src->gid; ce->gen16 = g16; ce->ts_us = src->ts_us; ce->probe_fid = src->probe_fid;
        ce->fn_person = ce->a1a_person = ce->matched_person = -1;
        ce->prio_rank = 255u;
        ce->fn_sim = ce->fn_sec = ce->a1a_sim = ce->a1a_sec = ce->fused_sim = ce->pub_sec_sim = -32768;
        ce->valid = 1u;
        ce->flags = (uint16_t)(Z8_FP_FTF_PROBED_NOW | Z8_FP_FTF_TORN);
        ce->cv_cx = src->cv_cx; ce->cv_cy = src->cv_cy; ce->cv_w = src->cv_w; ce->cv_h = src->cv_h;
    }
}

typedef struct fp_arb_out {
    int32_t  win_cache_idx;
    int32_t  conflict_delta_q15;
    int32_t  winner_gid;
    uint32_t pub_flags;
    uint32_t db_frame_id;
    uint16_t probed_now_count;
    uint8_t  rr_cursor;
    uint8_t  conflict_detected;
    uint8_t  conflict_revoke;
    uint8_t  cold_sweep_incomplete;
    uint8_t  fresh_vis_cnt;
    uint8_t  _pad;
} fp_arb_out_t;

/* Task 4.3: Unbiased Same-Identity Multi-Face Conflict Rejection across cand_cache[6] (100% leaf!) */
static FP_463_PBF void fp_arbitrate_cand_cache(
    fp_463_tail_t                      *t,
    int32_t                             active_person_id,
    volatile const z8_faceprio_state_t *st,
    const z8_face_geom_result_t        *geom_res,
    uint32_t                            cand_count,
    uint32_t                            multi_vip_policy,
    fp_arb_out_t                       *out
) {
    uint32_t *ow = (uint32_t *)(void *)out;
    for (uint32_t k = 0u; k < (uint32_t)(sizeof(*out) / 4u); ++k) ow[k] = 0u;
    out->win_cache_idx = -1;
    if (!t || !st) return;

    fp_cand_cache_entry_t *cc = t->cand_cache;
    uint8_t act_mask = 0u;
    for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
        cc[c].flags &= (uint16_t)~(Z8_FP_FTF_WINNER | Z8_FP_FTF_CONFLICT_REJ);
        if (cc[c].valid && (cc[c].flags & Z8_FP_FTF_TORN) == 0u && cc[c].matched_person >= 0) {
            act_mask |= (uint8_t)(1u << c);
        }
    }

    int32_t cm = (st->margin_q15 > 0) ? st->margin_q15 : Z8_FP_DEFAULT_MARGIN_Q15;
    int32_t hyst_act = st->hyst_active_gid;

    for (uint32_t i = 0u; i < Z8_FP_MAX_ROIS_PER_TICK; ++i) {
        if ((act_mask & (1u << i)) == 0u) continue;
        int32_t p = (int32_t)cc[i].matched_person;
        int32_t c1 = -1, c2 = -1;
        int touches_act = (active_person_id == p);
        for (uint32_t c = i; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
            if ((act_mask & (1u << c)) == 0u || (int32_t)cc[c].matched_person != p) continue;
            if (hyst_act >= 0 && cc[c].gid == hyst_act) touches_act = 1;
            int32_t fs = (int32_t)cc[c].fused_sim;
            if (c1 < 0 || fs > (int32_t)cc[c1].fused_sim) { c2 = c1; c1 = (int32_t)c; }
            else if (c2 < 0 || fs > (int32_t)cc[c2].fused_sim) { c2 = (int32_t)c; }
        }
        if (c2 < 0) continue;

        int32_t df = (int32_t)cc[c1].fused_sim - (int32_t)cc[c2].fused_sim;
        int conflict = (df < cm && (!(cc[c1].a1a_checked && cc[c2].a1a_checked) ||
                                    ((int32_t)cc[c1].a1a_sim - (int32_t)cc[c2].a1a_sim) < cm));
        for (uint32_t c = i; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
            if ((act_mask & (1u << c)) == 0u || (int32_t)cc[c].matched_person != p) continue;
            if (conflict) {
                cc[c].flags |= (uint16_t)Z8_FP_FTF_CONFLICT_REJ;
                /* Keep evidence for the next partial sweep. Reject only this vote. */
                act_mask &= (uint8_t)~(1u << c);
            } else if ((int32_t)c != c1) {
                act_mask &= (uint8_t)~(1u << c);
            }
        }
        if (conflict) {
            t->telem_conflict_rejects++;
            out->conflict_detected  = 1u;
            out->conflict_delta_q15 = df;
            if (touches_act) out->conflict_revoke = 1u;
        }
    }

    uint32_t fresh_vis = 0u;
    for (uint32_t g = 0u; g < cand_count; ++g) {
        int32_t gg = geom_res[g].group_id;
        for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
            if (cc[c].valid && cc[c].gid == gg && (cc[c].flags & Z8_FP_FTF_TORN) == 0u) {
                fresh_vis++; break;
            }
        }
    }
    out->fresh_vis_cnt = (uint8_t)fresh_vis;
    uint32_t need_cold = (cand_count < 4u) ? cand_count : 4u;
    if (hyst_act < 0 && cand_count >= 2u && fresh_vis < need_cold) {
        out->cold_sweep_incomplete = 1u;
        t->telem_sweep_holds++;
        return;
    }

    int32_t win = -1;
    for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
        if ((act_mask & (1u << c)) == 0u) continue;
        if (win >= 0) {
            const fp_cand_cache_entry_t *e = &cc[c], *w = &cc[win];
            int better = (multi_vip_policy == Z8_FP_VIP_POLICY_BEST)
                       ? (e->fused_sim > w->fused_sim || (e->fused_sim == w->fused_sim && e->prio_rank < w->prio_rank))
                       : (e->prio_rank < w->prio_rank || (e->prio_rank == w->prio_rank && e->fused_sim > w->fused_sim));
            if (!better) continue;
        }
        win = (int32_t)c;
    }
    if (win >= 0) cc[win].flags |= (uint16_t)Z8_FP_FTF_WINNER;
    out->win_cache_idx = win;
}

/* (fp_cand_cache_store merged above) */

/* Task 4.5: Seqlock-protected 256 B 'FPST' Per-Face Telemetry publisher @ 0x0A1171CF80 (7 register args!) */
static FP_463_AIEXT void fp_publish_face_telem(
    const fp_463_tail_t                *t,
    volatile const z8_faceprio_state_t *st,
    const z8_subject_db_t              *db,
    const z8_face_geom_result_t        *geom_res,
    uint32_t                            cand_count,
    uint64_t                            now,
    const fp_arb_out_t                 *arb
) {
#ifdef Z8_FP_FACE_TELEM_VA
    volatile z8_fp_face_telem_t *ft = fp_telem_ptr();
    if (!ft || !t || !st || !arb) return;

    z8_fp_face_telem_t loc;
    fp_zero_bytes(&loc, sizeof(loc));
    loc.magic                = Z8_FP_FACE_TELEM_MAGIC;
    loc.version              = Z8_FP_FACE_TELEM_VERSION;
    loc.frame_id             = arb->db_frame_id;
    loc.worker_runs          = st->reid_out.worker_runs;
    loc.cand_count           = (uint16_t)cand_count;
    loc.probed_now_count     = arb->probed_now_count;
    loc.winner_gid           = (int16_t)arb->winner_gid;
    loc.conflict_delta_q15   = (int16_t)fp_clamp_i32(arb->conflict_delta_q15, -32768, 32767);
    loc.conflict_rejects     = t->telem_conflict_rejects;
    loc.a1a_checks           = t->telem_a1a_checks;
    loc.a1a_vetoes           = t->telem_a1a_vetoes;
    loc.hard_revokes         = t->telem_hard_revokes;
    loc.sweep_holds          = t->telem_sweep_holds;
    loc.rr_cursor            = (uint32_t)arb->rr_cursor;
    loc.publish_flags        = arb->pub_flags;
    loc.person_fn_valid_mask = (uint32_t)t->person_fn_valid_mask;
    loc.facenp_fp_loaded     = t->facenp_fp;

    uint32_t nslots = (cand_count <= Z8_FP_FACE_TELEM_MAX_SLOTS) ? cand_count : Z8_FP_FACE_TELEM_MAX_SLOTS;
    for (uint32_t i = 0u; i < Z8_FP_FACE_TELEM_MAX_SLOTS; ++i) {
        z8_fp_face_telem_entry_t *dst = &loc.slots[i];
        dst->gid = -1; dst->fn_person = -1; dst->a1a_person = -1;
        dst->fn_sim_q15 = dst->fn_sec_q15 = dst->a1a_sim_q15 = dst->a1a_sec_q15 = dst->fused_sim_q15 = -32768;
        if (i >= nslots) continue;
        int32_t gid = geom_res[i].group_id;
        dst->gid    = (int16_t)gid;
        dst->gen16  = fp_db_lookup_gen16(db, gid);
        dst->age_ms = 65535u;
        for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
            const fp_cand_cache_entry_t *ce = &t->cand_cache[c];
            if (!ce->valid || ce->gid != gid) continue;
            uint32_t age_ms = (now >= ce->ts_us) ? (uint32_t)((now - ce->ts_us) / UINT64_C(1000)) : 0u;
            dst->gen16 = ce->gen16; dst->flags = ce->flags;
            dst->fn_person = ce->fn_person; dst->a1a_person = ce->a1a_person;
            dst->fn_sim_q15 = ce->fn_sim; dst->fn_sec_q15 = ce->fn_sec;
            dst->a1a_sim_q15 = ce->a1a_sim; dst->a1a_sec_q15 = ce->a1a_sec;
            dst->fused_sim_q15 = ce->fused_sim;
            dst->cv_cx = ce->cv_cx; dst->cv_cy = ce->cv_cy; dst->cv_w = ce->cv_w; dst->cv_h = ce->cv_h;
            dst->age_ms = (uint16_t)(age_ms > 65535u ? 65535u : age_ms);
            dst->probe_fid = ce->probe_fid;
            break;
        }
    }

    uint32_t s = __atomic_load_n(&ft->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&ft->seq, (s + 1u) | 1u, __ATOMIC_RELEASE);
    w_dmb_ishst();
    const uint32_t *src32 = (const uint32_t *)(const void *)&loc;
    volatile uint32_t *dst32 = (volatile uint32_t *)(volatile void *)ft;
    dst32[0] = src32[0];
    for (uint32_t k = 2u; k < (uint32_t)(sizeof(z8_fp_face_telem_t) / 4u); ++k) dst32[k] = src32[k];
    w_dmb_ishst();
    __atomic_store_n(&ft->seq, (s + 2u) & ~1u, __ATOMIC_RELEASE);
#else
    (void)t; (void)st; (void)db; (void)geom_res; (void)cand_count; (void)now; (void)arb;
#endif
}

/* ============================================================================
 * P0 Track D ReID FSM Worker Adapter & Zero-LL/SC P0_REID_MBOX Publisher
 * Linked into .face_reid_p0 (0x40B01000..0x40B08000) -> 0 B .ai_core/.ai_ext!
 * ============================================================================ */

typedef struct fp_p0_step_args {
    const z8_subject_db_t       *db;
    const z8_face_geom_result_t *geom_res;
    const z8_face_coord_cfg_t   *ccfg;
    const uint16_t              *probed_iod_lv;
    uint64_t                     now_us;
    uint32_t                     db_frame_id;
    uint32_t                     tick_epoch;
    uint32_t                     cand_count;
    uint8_t                      probed_mask;
    uint8_t                      probed_5pt_mask;
    uint8_t                      gyro_is_pan;
    uint8_t                      _pad;
} fp_p0_step_args_t;

static FP_P0_REID_SEC void fp_p0_reid_sync_cfg(
    z8_fp_worker_ctx_t                 *ctx,
    volatile const z8_faceprio_state_t *st,
    volatile Z8AiUiState               *ui,
    uint32_t                            multi_vip_policy,
    int32_t                             base_thresh,
    int                                 a1a_only
) {
    if (!ctx) return;
    ctx->p0_probed_mask     = 0u;
    ctx->p0_probed_5pt_mask = 0u;
    for (uint32_t k = 0u; k < Z8_FP_MAX_ROIS_PER_TICK; ++k) ctx->p0_probed_iod_lv[k] = 0u;
    fp_zero_bytes(&ctx->p0_br, sizeof(ctx->p0_br));
    ctx->p0_br.best_gid     = -1;
    ctx->p0_br.best_person  = -1;
    ctx->p0_br.best_prio    = 255u;
    ctx->p0_br.best_sim_q15 = -32768;
    ctx->p0_br.best_sec_q15 = -32768;
    if (!ctx->p0_reid.inited) {
        p0_reid_fsm_init(&ctx->p0_reid, (const p0_reid_cfg_t *)0);
        ctx->p0_boost_gids[0] = -1;
        ctx->p0_boost_gids[1] = -1;
    }
    if (ctx->t463.cand_cache_clear_gen != ctx->p0_clear_gen_seen) {
        p0_reid_fsm_reset(&ctx->p0_reid);
        ctx->p0_boost_gids[0] = -1;
        ctx->p0_boost_gids[1] = -1;
        ctx->p0_clear_gen_seen = ctx->t463.cand_cache_clear_gen;
    }

    volatile Z8FaceP0ReidMbox *mb = w_p0_reid_mbox();
    int has_override = 0;
    if (mb) {
        uint32_t mag = z8_p0_ldar_u32(&mb->magic);
        if (mag == Z8_P0_REID_MBOX_MAGIC && z8_p0_ldar_u32(&mb->abi_ver) == Z8_P0_MBOX_ABI_VER) {
            uint32_t cg = z8_p0_ldar_u32(&mb->cfg_gen);
            uint32_t em = z8_p0_ldar_u32(&mb->cfg_enable_mask);
            if ((em & Z8_P0_REID_CFG_EN_OVERRIDE) != 0u) {
                has_override = 1;
            }
            if (cg != ctx->p0_cfg_gen_seen) {
                z8_p0_dmb_ishld();
                if ((em & Z8_P0_REID_CFG_EN_OVERRIDE) != 0u) {
                    p0_reid_cfg_t nc;
                    const volatile uint8_t *src = (const volatile uint8_t *)&mb->cfg;
                    uint8_t *dst = (uint8_t *)&nc;
                    for (size_t k = 0u; k < sizeof(nc); ++k) dst[k] = src[k];
                    if ((em & Z8_P0_REID_CFG_EN_RESET_FSM) != 0u) {
                        p0_reid_fsm_init(&ctx->p0_reid, &nc);
                    } else {
                        ctx->p0_reid.cfg = nc;
                        if (ctx->p0_reid.cfg.avg_window < 1u) ctx->p0_reid.cfg.avg_window = 1u;
                        if (ctx->p0_reid.cfg.avg_window > P0_REID_RING_CAP) ctx->p0_reid.cfg.avg_window = (uint8_t)P0_REID_RING_CAP;
                        if (ctx->p0_reid.cfg.swap_confirm_frames < 1u) ctx->p0_reid.cfg.swap_confirm_frames = 1u;
                        if (ctx->p0_reid.cfg.swap_confirm_frames > 3u) ctx->p0_reid.cfg.swap_confirm_frames = 3u;
                    }
                } else if ((em & Z8_P0_REID_CFG_EN_RESET_FSM) != 0u) {
                    p0_reid_fsm_reset(&ctx->p0_reid);
                }
                ctx->p0_cfg_gen_seen = cg;
            }
        }
    }

    if (!has_override) {
        /* Recompute sensitivity-linked thresholds cleanly; use A1A-calibrated
         * table when pure-A1A runs (Video / Core 2 OFF), keeping Photo FACENP
         * thresholds identical. Indexed [a1a_only][sens: LOOSE=0/STD=1/STRICT=2][lock,track,reacq]. */
        static const int16_t k_p0_thr[2][3][3] = {
            { { 13107, 11796, 13107 }, { P0_DEF_T_LOCK_Q15, P0_DEF_T_TRACK_Q15, P0_DEF_T_REACQ_Q15 }, { 17695, 12780, 15073 } },
            { { 12452, 10486, 11796 }, { 13762,             11141,              12780              }, { 15728, 12452, 14418 } }
        };
        uint32_t sens = ui ? __atomic_load_n(&ui->fp_sensitivity, __ATOMIC_ACQUIRE) : Z8_FP_SENS_STANDARD;
        uint32_t si = (sens < 3u) ? sens : Z8_FP_SENS_STANDARD;
        uint32_t bi = a1a_only ? 1u : 0u;
        int32_t def_lock  = k_p0_thr[bi][si][0];
        int32_t def_track = k_p0_thr[bi][si][1];
        int32_t def_reacq = k_p0_thr[bi][si][2];
        int32_t eff_lock  = def_lock;
        if (base_thresh != Z8_FP_DEFAULT_SIM_THRESH_Q15 &&
            (!a1a_only || base_thresh != (int32_t)k_p0_thr[0][si][0]) &&
            base_thresh >= 6554 && base_thresh <= 30000) {
            eff_lock = base_thresh;
        }
        if (def_reacq > eff_lock)  def_reacq = eff_lock;
        if (def_track > def_reacq) def_track = def_reacq;

        p0_reid_cfg_default(&ctx->p0_reid.cfg);
        ctx->p0_reid.cfg.vip_policy = (multi_vip_policy == Z8_FP_VIP_POLICY_BEST)
                                    ? (uint8_t)P0_VIP_POLICY_BEST
                                    : (uint8_t)P0_VIP_POLICY_RANK;
        ctx->p0_reid.cfg.margin_q15 = (st && st->margin_q15 > 0 && st->margin_q15 <= 16384)
                                    ? (int16_t)st->margin_q15
                                    : (int16_t)P0_DEF_MARGIN_Q15;
        ctx->p0_reid.cfg.t_lock_q15  = (int16_t)eff_lock;
        ctx->p0_reid.cfg.t_track_q15 = (int16_t)def_track;
        ctx->p0_reid.cfg.t_reacq_q15 = (int16_t)def_reacq;
    }
}

static FP_P0_REID_SEC void fp_p0_reid_publish_mbox(
    const z8_fp_worker_ctx_t *ctx,
    uint32_t                  db_frame_id,
    uint64_t                  now_us,
    uint32_t                  tick_epoch,
    uint8_t                   prev_state,
    const p0_tick_out_t      *out
) {
    volatile Z8FaceP0ReidMbox *mb = w_p0_reid_mbox();
    if (!mb || !ctx || !out) return;

    /* One-time boot init of Line 0 header when DRAM is boot-zeroed */
    if (z8_p0_ldar_u32(&mb->magic) != Z8_P0_REID_MBOX_MAGIC) {
        mb->abi_ver = Z8_P0_MBOX_ABI_VER;
        const uint8_t *sc = (const uint8_t *)&ctx->p0_reid.cfg;
        volatile uint8_t *dc = (volatile uint8_t *)&mb->cfg;
        for (size_t k = 0u; k < sizeof(p0_reid_cfg_t); ++k) dc[k] = sc[k];
        z8_p0_dmb_ishst();
        z8_p0_stlr_u32(&mb->magic, Z8_P0_REID_MBOX_MAGIC);
    }

    /* Line 1 (+0x040): Decision seqlock */
    {
        uint32_t s = z8_p0_ldar_u32(&mb->dec_seq);
        z8_p0_stlr_u32(&mb->dec_seq, (s + 1u) | 1u);
        z8_p0_dmb_ishst();
        mb->frame_id                = db_frame_id;
        mb->now_us                  = now_us;
        mb->out.active_gid          = out->active_gid;
        mb->out.active_person       = out->active_person;
        mb->out.boost_gids[0]       = out->boost_gids[0];
        mb->out.boost_gids[1]       = out->boost_gids[1];
        mb->out.active_avg_sim_q15  = out->active_avg_sim_q15;
        mb->out.challenger_avg_q15  = out->challenger_avg_q15;
        mb->out.pred_cx             = out->pred_cx;
        mb->out.pred_cy             = out->pred_cy;
        mb->out.out_flags           = out->out_flags;
        mb->out.state               = out->state;
        mb->out.blue_box_authorized = out->blue_box_authorized;
        mb->out.active_prio_rank    = out->active_prio_rank;
        mb->out.active_size_tier    = out->active_size_tier;
        mb->active_gen16            = ctx->p0_reid.active_gen16;
        mb->active_gen_valid        = ctx->p0_reid.active_gen_valid;
        mb->dec_pad                 = 0u;
        mb->birth_epoch             = tick_epoch;
        z8_p0_dmb_ishst();
        z8_p0_stlr_u32(&mb->dec_seq, (s + 2u) & ~1u);
    }

    /* Line 2 (+0x080): Telemetry counters seqlock (CPU1 single writer ONLY)
     * telem_reserved[0] = last_probe_to_lock_fids, [1] = max_probe_to_lock_fids, [2] = lock_commits */
    {
        uint32_t s = z8_p0_ldar_u32(&mb->telem_seq);
        z8_p0_stlr_u32(&mb->telem_seq, (s + 1u) | 1u);
        z8_p0_dmb_ishst();
        mb->telem_swaps           = ctx->p0_reid.telem_swaps;
        mb->telem_conflict_pauses = ctx->p0_reid.telem_conflict_pauses;
        mb->telem_revokes         = ctx->p0_reid.telem_revokes;
        mb->telem_cross_events    = ctx->p0_reid.telem_cross_events;
        mb->telem_reacqs          = ctx->p0_reid.telem_reacqs;
        mb->telem_tear_skips      = ctx->p0_reid.telem_tear_skips;
        mb->telem_dup_skips       = ctx->p0_reid.telem_dup_skips;
        mb->telem_pan_resets      = ctx->p0_reid.telem_pan_resets;
        mb->telem_gen_recycles    = ctx->p0_reid.telem_gen_recycles;
        mb->telem_teleports       = ctx->p0_reid.telem_teleports;
        if (prev_state != (uint8_t)P0_STATE_LOCKED &&
            out->state == (uint8_t)P0_STATE_LOCKED && out->active_gid >= 0) {
            uint32_t oldest_pfid = db_frame_id;
            for (uint32_t i = 0u; i < P0_REID_MAX_SLOTS; ++i) {
                const p0_face_slot_t *sl = &ctx->p0_reid.slots[i];
                if (!sl->valid || sl->gid != out->active_gid) continue;
                for (uint32_t k = 0u; k < (uint32_t)sl->ring_count; ++k) {
                    uint32_t ridx = ((uint32_t)sl->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
                    uint32_t pf = sl->ring[ridx].probe_fid;
                    if (pf != 0u && (int32_t)(oldest_pfid - pf) > 0) oldest_pfid = pf;
                }
                break;
            }
            uint32_t p2l = (db_frame_id >= oldest_pfid) ? (db_frame_id - oldest_pfid) : 0u;
            if (p2l > 1000u) p2l = 1000u;
            mb->telem_reserved[0] = p2l;
            if (p2l > mb->telem_reserved[1]) mb->telem_reserved[1] = p2l;
            mb->telem_reserved[2]++;
        }
        z8_p0_dmb_ishst();
        z8_p0_stlr_u32(&mb->telem_seq, (s + 2u) & ~1u);
    }

    /* Lines 3..7 (+0x0C0): Per-slot & shadow mirror seqlock */
    {
        uint32_t s = z8_p0_ldar_u32(&mb->slots_seq);
        z8_p0_stlr_u32(&mb->slots_seq, (s + 1u) | 1u);
        z8_p0_dmb_ishst();
        mb->shadow_cx_q2           = ctx->p0_reid.shadow.cx_q2;
        mb->shadow_cy_q2           = ctx->p0_reid.shadow.cy_q2;
        mb->shadow_vx_q2           = ctx->p0_reid.shadow.vx_q2;
        mb->shadow_vy_q2           = ctx->p0_reid.shadow.vy_q2;
        mb->shadow_coast_age       = ctx->p0_reid.shadow.coast_age;
        mb->shadow_valid           = ctx->p0_reid.shadow.valid;
        mb->shadow_bystander_mask  = ctx->p0_reid.shadow.bystander_mask;
        mb->shadow_quar_valid_mask = ctx->p0_reid.shadow.quar_valid_mask;
        mb->shadow_ref_w           = ctx->p0_reid.shadow.ref_w;
        mb->shadow_ref_h           = ctx->p0_reid.shadow.ref_h;
        mb->cross_window_active    = ctx->p0_reid.cross_window_active;
        mb->active_rej_streak      = ctx->p0_reid.active_rej_streak;
        mb->pend_streak            = ctx->p0_reid.pend_streak;
        mb->conflict_miss_streak   = ctx->p0_reid.conflict_miss_streak;
        mb->pend_gid               = ctx->p0_reid.pend_gid;
        mb->pend_person            = ctx->p0_reid.pend_person;
        mb->last_vip_gid           = ctx->p0_reid.last_vip_gid;
        mb->cross_peer_gid         = ctx->p0_reid.cross_peer_gid;

        uint32_t scnt = 0u;
        for (uint32_t i = 0u; i < P0_REID_MAX_SLOTS; ++i) {
            const p0_face_slot_t *sl = &ctx->p0_reid.slots[i];
            volatile z8_p0_reid_slot_snap_t *ds = &mb->slots[i];
            if (!sl->valid) {
                ds->gid   = -1;
                ds->flags = 0u;
                continue;
            }
            scnt++;
            int32_t sum_f = 0, sum_a = 0;
            uint32_t cf = 0u, ca = 0u;
            for (uint32_t k = 0u; k < (uint32_t)sl->ring_count; ++k) {
                uint32_t ridx = ((uint32_t)sl->ring_head + P0_REID_RING_CAP - k) % P0_REID_RING_CAP;
                if (sl->ring[ridx].fused_sim_q15 > P0_REID_SIM_INVALID) {
                    sum_f += (int32_t)sl->ring[ridx].fused_sim_q15;
                    cf++;
                }
                if (sl->ring[ridx].a1a_checked && sl->ring[ridx].a1a_sim_q15 > P0_REID_SIM_INVALID) {
                    sum_a += (int32_t)sl->ring[ridx].a1a_sim_q15;
                    ca++;
                }
            }
            const p0_ring_sample_t *hd = (sl->ring_count > 0u) ? &sl->ring[sl->ring_head] : (const p0_ring_sample_t *)0;
            ds->gid            = sl->gid;
            ds->gen16          = sl->gen16;
            ds->ring_count     = sl->ring_count;
            ds->size_tier      = sl->size_tier;
            ds->avg_fused_q15  = (cf > 0u) ? (int16_t)(sum_f / (int32_t)cf) : (int16_t)P0_REID_SIM_INVALID;
            ds->avg_a1a_q15    = (ca > 0u) ? (int16_t)(sum_a / (int32_t)ca) : (int16_t)P0_REID_SIM_INVALID;
            ds->cv_cx          = sl->cv_cx;
            ds->cv_cy          = sl->cv_cy;
            ds->cv_w           = sl->cv_w;
            ds->cv_h           = sl->cv_h;
            ds->top_person     = hd ? hd->top_person : (int8_t)-1;
            ds->prio_rank      = hd ? hd->prio_rank : (uint8_t)P0_REID_RANK_NONE;
            ds->veto_streak    = sl->veto_streak;
            ds->flags          = (uint8_t)(1u |
                                           (sl->probed_this_tick ? 2u : 0u) |
                                           (sl->last_torn ? 4u : 0u) |
                                           (sl->last_a1a_vetoed ? 8u : 0u));
            ds->last_probe_fid = sl->last_probe_fid;
            ds->total_probes   = sl->total_valid_probes;
            ds->_pad           = 0u;
        }
        mb->slot_count = scnt;
        z8_p0_dmb_ishst();
        z8_p0_stlr_u32(&mb->slots_seq, (s + 2u) & ~1u);
    }
}

static FP_P0_REID_SEC void fp_p0_reid_step_and_publish(
    z8_fp_worker_ctx_t       *ctx,
    const fp_p0_step_args_t  *a,
    p0_tick_out_t            *out
) {
    p0_face_obs_t obs[P0_REID_MAX_SLOTS];
    uint32_t n = a->cand_count;
    if (n > P0_REID_MAX_SLOTS) n = P0_REID_MAX_SLOTS;

    const fp_463_tail_t *t = &ctx->t463;
    int32_t lv_fw = (a->ccfg && a->ccfg->lv_w > 0) ? a->ccfg->lv_w : 1024;
    int32_t lv_fh = (a->ccfg && a->ccfg->lv_crop_h > 0) ? a->ccfg->lv_crop_h : 682;
    int32_t lv_y0 = a->ccfg ? a->ccfg->lv_crop_y0 : 0;
    int32_t cv_fw = (a->ccfg && a->ccfg->cv_w > 0) ? a->ccfg->cv_w : 384;
    int32_t cv_fh = (a->ccfg && a->ccfg->cv_crop_h > 0) ? a->ccfg->cv_crop_h : 256;
    int32_t cv_y0 = a->ccfg ? a->ccfg->cv_crop_y0 : 0;

    for (uint32_t g = 0u; g < n; ++g) {
        fp_zero_bytes(&obs[g], sizeof(obs[g]));
        const z8_face_geom_result_t *gr = &a->geom_res[g];
        int32_t gid = gr->group_id;
        obs[g].gid            = gid;
        obs[g].gen16          = fp_db_lookup_gen16(a->db, gid);
        obs[g].fused_sim_q15  = P0_REID_SIM_INVALID;
        obs[g].second_sim_q15 = P0_REID_SIM_INVALID;
        obs[g].fn_sim_q15     = P0_REID_SIM_INVALID;
        obs[g].a1a_sim_q15    = P0_REID_SIM_INVALID;
        obs[g].top_person     = -1;
        obs[g].prio_rank      = P0_REID_RANK_NONE;

        int32_t lw = gr->face_lv.x1 - gr->face_lv.x0;
        int32_t lh = gr->face_lv.y1 - gr->face_lv.y0;
        if (lw < 0) lw = 0;
        if (lh < 0) lh = 0;
        obs[g].lv_w = (uint16_t)(lw > 65535 ? 65535 : lw);
        obs[g].lv_h = (uint16_t)(lh > 65535 ? 65535 : lh);

        int32_t lcx = (gr->face_lv.x0 + gr->face_lv.x1) >> 1;
        int32_t lcy = (gr->face_lv.y0 + gr->face_lv.y1) >> 1;
        obs[g].cv_cx = (int16_t)(((lcx * cv_fw) + (lv_fw >> 1)) / lv_fw);
        obs[g].cv_cy = (int16_t)(cv_y0 + ((((lcy - lv_y0) * cv_fh) + (lv_fh >> 1)) / lv_fh));
        obs[g].cv_w  = (int16_t)(((lw * cv_fw) + (lv_fw >> 1)) / lv_fw);
        obs[g].cv_h  = (int16_t)(((lh * cv_fh) + (lv_fh >> 1)) / lv_fh);

        uint16_t iod = a->probed_iod_lv ? a->probed_iod_lv[g] : 0u;
        if (iod == 0u && gr->crop_req.has_eyes) {
            int32_t edx = (int32_t)gr->crop_req.reye_x - (int32_t)gr->crop_req.leye_x;
            int32_t edy = (int32_t)gr->crop_req.reye_y - (int32_t)gr->crop_req.leye_y;
            if (edx < 0) edx = -edx;
            if (edy < 0) edy = -edy;
            int32_t od = (edx >= edy) ? (edx + (edy >> 1)) : (edy + (edx >> 1));
            if (od > 0 && od < 65535) iod = (uint16_t)od;
        }
        obs[g].iod_lv_px = iod;

        /* Populate exact probe telemetry when this face was probed in the current tick */
        if ((a->probed_mask & (1u << g)) != 0u) {
            for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
                const fp_cand_cache_entry_t *ce = &t->cand_cache[c];
                if (!ce->valid || ce->gid != gid) continue;
                if (ce->cv_w > 0 && ce->cv_h > 0) {
                    obs[g].cv_cx = ce->cv_cx;
                    obs[g].cv_cy = ce->cv_cy;
                    obs[g].cv_w  = ce->cv_w;
                    obs[g].cv_h  = ce->cv_h;
                }
                obs[g].has_probe      = 1u;
                obs[g].probe_fid      = ce->probe_fid;
                obs[g].probe_ts_us    = ce->ts_us;
                obs[g].tear_flag      = ((ce->flags & Z8_FP_FTF_TORN) != 0u) ? 1u : 0u;
                obs[g].fused_sim_q15  = ce->fused_sim;
                obs[g].second_sim_q15 = ce->pub_sec_sim;
                obs[g].fn_sim_q15     = ce->fn_sim;
                obs[g].a1a_sim_q15    = ce->a1a_sim;
                obs[g].top_person     = ce->matched_person;
                obs[g].prio_rank      = (ce->matched_person >= 0) ? ce->prio_rank : (uint8_t)P0_REID_RANK_NONE;
                obs[g].a1a_checked    = ce->a1a_checked;
                obs[g].a1a_vetoed     = ((ce->flags & Z8_FP_FTF_A1A_VETO) != 0u) ? 1u : 0u;
                obs[g].has_5pt_align  = ((a->probed_5pt_mask & (1u << g)) != 0u) ? 1u : 0u;
                break;
            }
        }
    }

    p0_tick_in_t tin;
    fp_zero_bytes(&tin, sizeof(tin));
    tin.now_us     = a->now_us;
    tin.frame_id   = a->db_frame_id;
    tin.lv_frame_w = (uint16_t)lv_fw;
    tin.cv_frame_w = (uint16_t)cv_fw;
    tin.gyro_state = a->gyro_is_pan ? (uint8_t)P0_GYRO_PAN : (uint8_t)P0_GYRO_STATIC;
    tin.face_count = (uint8_t)n;
    tin.faces      = (n > 0u) ? obs : (const p0_face_obs_t *)0;
#ifndef Z8_FACEPRIO_HOST_TEST
    p0_body_obs_t body_obs[Z8_P0_BODY_MBOX_MAX_CANDS];
    uint32_t n_bodies = z8_fhb1_fill_p0_body_obs(&ctx->p0_reid, body_obs, Z8_P0_BODY_MBOX_MAX_CANDS, a->now_us);
    tin.body_count = (uint8_t)n_bodies;
    tin.bodies     = (n_bodies > 0u) ? body_obs : (const p0_body_obs_t *)0;
    if (z8_fhb1_fc2z_is_active()) {
        tin.tick_flags |= P0_TICK_FLAG_HD_ZOOM_ACTIVE;
    }
#endif

    uint8_t prev_p0_state = ctx->p0_reid.state;
    p0_reid_fsm_step(&ctx->p0_reid, &tin, out);
    ctx->p0_boost_gids[0] = out->boost_gids[0];
    ctx->p0_boost_gids[1] = out->boost_gids[1];
    fp_p0_reid_publish_mbox(ctx, a->db_frame_id, a->now_us, a->tick_epoch, prev_p0_state, out);
#ifndef Z8_FACEPRIO_HOST_TEST
    z8_fhb1_publish_p0_body_telem(&ctx->p0_reid, out, a->now_us);
#endif
}

static FP_P0_REID_SEC void fp_p0_reid_on_empty_frame(
    z8_fp_worker_ctx_t        *ctx,
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *ccfg,
    uint64_t                   now_us,
    uint32_t                   db_frame_id,
    uint32_t                   tick_epoch
) {
    if (ctx->p0_reid.state != (uint8_t)P0_STATE_LOCKED &&
        ctx->p0_reid.state != (uint8_t)P0_STATE_COASTING &&
        ctx->p0_reid.state != (uint8_t)P0_STATE_CONFLICT_PAUSE) {
        return;
    }
    p0_tick_out_t p0_empty_out;
    fp_p0_step_args_t pa;
    fp_zero_bytes(&pa, sizeof(pa));
    pa.db          = db;
    pa.ccfg        = ccfg;
    pa.now_us      = now_us;
    pa.db_frame_id = db_frame_id;
    pa.tick_epoch  = tick_epoch;
    pa.gyro_is_pan = (w_read_gyro_state() == Z8_CV_MOTION_MULTI_MOVING) ? 1u : 0u;
    fp_p0_reid_step_and_publish(ctx, &pa, &p0_empty_out);
}

static FP_P0_REID_SEC void fp_p0_record_roi_probe(
    z8_fp_worker_ctx_t     *ctx,
    const z8_fp_roi_slot_t *slot,
    uint32_t                gi_p0,
    uint8_t                 has_lm5,
    int                     have_l5_lm,
    const int32_t           l5_lm_q8[10]
) {
    if (!ctx || gi_p0 >= Z8_FP_MAX_ROIS_PER_TICK) return;
    ctx->p0_probed_mask |= (uint8_t)(1u << gi_p0);
    if (has_lm5 != 0u || have_l5_lm != 0) {
        ctx->p0_probed_5pt_mask |= (uint8_t)(1u << gi_p0);
    }
    if (have_l5_lm != 0 && l5_lm_q8) {
        int32_t ldx = (l5_lm_q8[2] - l5_lm_q8[0]) >> 8;
        int32_t ldy = (l5_lm_q8[3] - l5_lm_q8[1]) >> 8;
        if (ldx < 0) ldx = -ldx;
        if (ldy < 0) ldy = -ldy;
        int32_t liod = ((ldx >= ldy) ? (ldx + (ldy >> 1)) : (ldy + (ldx >> 1))) * (int32_t)slot->roi_step;
        if (liod > 0 && liod < 65535) ctx->p0_probed_iod_lv[gi_p0] = (uint16_t)liod;
    }
}

static FP_P0_REID_SEC void fp_p0_reid_arbitrate_bridge(
    z8_fp_worker_ctx_t          *ctx,
    const z8_subject_db_t       *db,
    const z8_face_geom_result_t *geom_res,
    const z8_face_coord_cfg_t   *ccfg,
    uint64_t                     now_us,
    uint64_t                     fid_and_epoch,
    uint32_t                     cand_count,
    fp_arb_out_t                *arb
) {
    fp_p0_arb_bridge_t *br = &ctx->p0_br;
    fp_zero_bytes(br, sizeof(*br));
    br->best_gid     = -1;
    br->best_person  = -1;
    br->best_prio    = 255u;
    br->best_sim_q15 = -32768;
    br->best_sec_q15 = -32768;

    fp_p0_step_args_t pa;
    pa.db              = db;
    pa.geom_res        = geom_res;
    pa.ccfg            = ccfg;
    pa.probed_iod_lv   = ctx->p0_probed_iod_lv;
    pa.now_us          = now_us;
    pa.db_frame_id     = (uint32_t)(fid_and_epoch & 0xFFFFFFFFu);
    pa.tick_epoch      = (uint32_t)(fid_and_epoch >> 32u);
    pa.cand_count      = cand_count;
    pa.probed_mask     = ctx->p0_probed_mask;
    pa.probed_5pt_mask = ctx->p0_probed_5pt_mask;
    pa.gyro_is_pan     = (w_read_gyro_state() == Z8_CV_MOTION_MULTI_MOVING) ? 1u : 0u;
    pa._pad            = 0u;

    p0_tick_out_t p0_out;
    fp_zero_bytes(&p0_out, sizeof(p0_out));
    p0_out.active_gid         = -1;
    p0_out.active_person      = -1;
    p0_out.boost_gids[0]      = -1;
    p0_out.boost_gids[1]      = -1;
    p0_out.active_avg_sim_q15 = P0_REID_SIM_INVALID;
    p0_out.challenger_avg_q15 = P0_REID_SIM_INVALID;
    p0_out.active_prio_rank   = P0_REID_RANK_NONE;
    fp_p0_reid_step_and_publish(ctx, &pa, &p0_out);

    br->p0_confirmed   = 0u;
    br->p0_clear_dv    = 0u;
    br->p0_hard_revoke = ((p0_out.out_flags & (P0_OUT_FLAG_REVOKED | P0_OUT_FLAG_GEN_RECYCLED | P0_OUT_FLAG_TELEPORT_REJ)) != 0u)
                       ? 1u : 0u;
    if (p0_out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE ||
        (p0_out.out_flags & P0_OUT_FLAG_CONFLICT_PAUSE) != 0u) {
        arb->conflict_detected = 1u;
    }

    const fp_463_tail_t *t = &ctx->t463;
    /* P0 r3 Single-Source-of-Truth 4-state contract:
     *   - LOCKED (+blue_auth): publish active VIP, align arb->win_cache_idx, clear stale conflict flag
     *   - UNLOCKED / CONFLICT_PAUSE / COASTING: NEVER fall back to legacy arb->win_cache_idx!
     *     External VIP identity & blue box stay OFF while internal P0 state preserves history. */
    if (p0_out.state == (uint8_t)P0_STATE_LOCKED &&
        p0_out.blue_box_authorized != 0u && p0_out.active_gid >= 0) {
        arb->conflict_detected = 0u;
        arb->win_cache_idx     = -1;
        br->best_gid        = p0_out.active_gid;
        br->best_person     = p0_out.active_person;
        br->best_prio       = p0_out.active_prio_rank;
        br->best_sim_q15    = (int32_t)p0_out.active_avg_sim_q15;
        br->best_sec_q15    = -32768;
        br->best_eff_thresh = (uint32_t)ctx->p0_reid.cfg.t_track_q15;
        br->p0_confirmed    = 1u;
        for (uint32_t c = 0u; c < Z8_FP_MAX_ROIS_PER_TICK; ++c) {
            const fp_cand_cache_entry_t *we = &t->cand_cache[c];
            if (we->valid && we->gid == br->best_gid) {
                arb->win_cache_idx  = (int32_t)c;
                br->best_sec_q15    = (int32_t)we->pub_sec_sim;
                if (we->eff_thresh > 0u) br->best_eff_thresh = (uint32_t)we->eff_thresh;
                break;
            }
        }
    } else {
        arb->win_cache_idx  = -1;
        br->best_gid        = -1;
        br->best_person     = -1;
        br->best_prio       = 255u;
        br->best_sim_q15    = (arb->conflict_detected != 0u ||
                               p0_out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE ||
                               p0_out.state == (uint8_t)P0_STATE_COASTING) ? 0 : -32768;
        br->best_sec_q15    = -32768;
        br->p0_confirmed    = 0u;
        if (p0_out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE || br->p0_hard_revoke != 0u) {
            br->p0_clear_dv = 1u;
        }
    }
}

/*
 * Bounded CPU1 prio-30 worker tick (r104 tearing-free + 4.63 Dual-Consensus/Compat edition):
 *   Phase 1 (lock-free): geometry-only / Subject-Detection / empty-gallery 0 Hz gates,
 *                        C0 cadence & 120 Hz half-press detect, adaptive miss backoff,
 *                        post-C0 safe copy window check.
 *   Phase 2 (POOL_MUTEX non-blocking 0 ms try-lock, hard 300 us budget, <= 2 ROIs):
 *                        cached-alias dc ivac + 64-bit wide copy, immediate unlock + telemetry.
 *   Phase 3 (lock-free, CPU1 NEON / XM6): Re-ID + cand_cache[6] unbiased arbitration + 'FPST'.
 */
static int fp_cpu1_worker_tick_body(
    volatile z8_faceprio_state_t *st,
    volatile Z8AiUiState         *ui,
    z8_fp_worker_ctx_t           *ctx,
    volatile Z8AiHubState        *hub,
    volatile Z8AfB1State         *afb1,
    int8_t                       *scratch_32k,
    const z8_face_gallery_t      *gal,
    uint32_t                      tick_epoch,
    int                           is_reid_mode,
    int                           is_v2_tap,
    uint32_t                      ctrl_mask,
    uint32_t                      start_epoch,
    int                           allow_slot3
);

int z8_faceprio_cpu1_worker_tick(void) {
    if (w_standby_quiesced()) {
        return -1;
    }

    uint32_t tick_epoch = w_read_reset_epoch();
    fp_sync_worker_reset_epoch(fp_worker_ctx_get_ex(0, Z8_AI_CTX_PART_FACE), tick_epoch);

    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!st || st->magic != Z8_FACEPRIO_STATE_MAGIC) {
        return -2;
    }

    /* Geometry-only modes (Leftmost/Rightmost) need ZERO pixels: NEVER touch POOL_MUTEX! */
    uint32_t cur_mode = st->mode;
    if (cur_mode == Z8_FP_MODE_LEFTMOST || cur_mode == Z8_FP_MODE_RIGHTMOST) {
        return -2;
    }

    int is_reid_mode = (cur_mode == Z8_FP_MODE_REID);
    int is_v2_tap    = ((st->flags & Z8_FP_FLAG_FACENP_V2_TAP) != 0u);
    if (!is_reid_mode && !is_v2_tap) {
        return -2;
    }

    uint32_t ctrl_mask = Z8_NF_MOD_ALL;
    if ((st->flags & Z8_FP_FLAG_STANDALONE_NO_NF) == 0u) {
        volatile z8_nf_ctrl_view_t *ctrl = w_nf_ctrl();
        if (!ctrl || ctrl->magic != Z8_NF_CTRL_MAGIC || ctrl->safe_bypass != 0u) {
            return -2;
        }
        ctrl_mask = ctrl->enabled_mask;
        if ((ctrl_mask & (Z8_NF_MOD_FACEPRIO | Z8_NF_MOD_AF_B1)) == 0u) {
            return -2;
        }
        if (is_reid_mode && !is_v2_tap && (ctrl_mask & Z8_NF_MOD_FACEPRIO) == 0u) {
            return -2;
        }
    }

    volatile Z8AiUiState *ui = fp_ai_ui();

    /* Nikon Subject Detection coupling: suspend Face Priority unless Auto(1) or People(2)! */
    if (!fp_subj_detect_allows_face()) {
        fp_clear_vip_promo_state(st, ui);
        z8_fp_worker_ctx_t *sctx = fp_worker_ctx_get_ex(0, Z8_AI_CTX_PART_FACE);
        if (sctx) {
            fp_463_tail_t *st4 = &sctx->t463;
            sctx->reid_miss_streak     = 0u;
            sctx->prev_gid_count       = 0u;
            st4->active_gid_rej_streak = 0u;
            st4->active_gid_rej_gid    = -1;
            st4->rr_interleave_parity  = 0u;
            fp_cand_cache_clear(st4);
        }
        st->reserved[Z8_FP_RES_SUBJ_SUSPEND_SKIPS]++;
        return -9;
    }

    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(is_v2_tap ? 1 : 0, Z8_AI_CTX_PART_FACE);
    const z8_face_gallery_t *gal = w_fp_gallery();
#ifdef Z8_FACEPRIO_HOST_TEST
    int8_t *scratch_32k = w_fp_scratch_32k() ? w_fp_scratch_32k() : (ctx ? ctx->scratch_32k : (int8_t *)0);
#else
    int8_t *scratch_32k = ctx ? ctx->scratch_32k : (int8_t *)0;
#endif
    volatile Z8AiHubState *hub = fp_ai_hub();
    volatile Z8AfB1State *afb1 = fp_afb1();

    if (!ctx || !scratch_32k) {
        return -3;
    }

    /* Stage 1+2 Unified Zero-LL/SC Workspace Bakery + Per-Owner Multi-Reader Lease */
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (!z8_ai_rg_ws_trylock(rg, Z8_AI_WS_PART_FACE)) {
        return -6;
    }
    uint32_t start_epoch = 0u;
    int allow_slot3 = 1;
    if (!z8_ai_rg_acquire_reader(
            hub, Z8_AI_OWN_CPU1_FACE,
            Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CPU_MODELS | Z8_AI_RFLAG_CORE2_HW,
            &start_epoch)) {
        if (z8_ai_rg_c2_is_quarantined(rg) &&
            z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_CPU1_FACE, Z8_AI_RFLAG_CPU_MODELS, &start_epoch)) {
            allow_slot3 = 0; /* Core 2 Slot 35 quarantined: safely degrade to CPU1 A1a/Land5 */
        } else {
            z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_FACE);
            return -3;
        }
    }
    __atomic_store_n(&ctx->ws_busy, 1u, __ATOMIC_RELEASE);
    int rc = fp_cpu1_worker_tick_body(
        st, ui, ctx, hub, afb1, scratch_32k, gal,
        tick_epoch, is_reid_mode, is_v2_tap, ctrl_mask, start_epoch, allow_slot3
    );
    __atomic_store_n(&ctx->ws_busy, 0u, __ATOMIC_RELEASE);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_CPU1_FACE);
    z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_FACE);
    return rc;
}

static int fp_cpu1_worker_tick_body(
    volatile z8_faceprio_state_t *st,
    volatile Z8AiUiState         *ui,
    z8_fp_worker_ctx_t           *ctx,
    volatile Z8AiHubState        *hub,
    volatile Z8AfB1State         *afb1,
    int8_t                       *scratch_32k,
    const z8_face_gallery_t      *gal,
    uint32_t                      tick_epoch,
    int                           is_reid_mode,
    int                           is_v2_tap,
    uint32_t                      ctrl_mask,
    uint32_t                      start_epoch,
    int                           allow_slot3
) {
    fp_sync_worker_reset_epoch(ctx, tick_epoch);

    /* Inspect dynamically committed AI Hub models (FACENP / A1a / Land5) + legacy r3 model */
    fp_hub_models_t hm;
    fp_hub_fetch_models(hub, 1, allow_slot3, &hm);
    const void             *facenp_ptr   = allow_slot3 ? hm.facenp_ptr : (const void *)0;
    uint32_t                facenp_bytes = allow_slot3 ? hm.facenp_bytes : 0u;
    int                     facenp_is_v2 = allow_slot3 ? (int)hm.facenp_is_v2 : 0;
    const z8_a1a_model_t   *a1a_mdl      = hm.a1a_mdl;
    const z8_land5_model_t *land5_mdl    = hm.land5_mdl;

    /* 4.63 P0-1c / P0-2b + Composite Bundle Guard (FACENP + A1A + LAND5) */
    fp_463_tail_t *t = &ctx->t463;
    t->a1a_fp   = a1a_mdl ? a1a_mdl->model_fingerprint : 0u;
    t->land5_fp = land5_mdl ? land5_mdl->model_fingerprint : 0u;
    fp_refresh_facenp_audit(t, hub, facenp_ptr, facenp_bytes);
    fp_audit_gallery_facenp_trust(t, &ctx->gallery_v2, ctx->gal_v2_loaded, 0);
    if (t->facenp_pcs_bad == 0u && facenp_ptr != (const void *)0 &&
        (t->bundle_mismatch_flags & (Z8_FACE_BAUDIT_LEGACY_UNBOUND | Z8_FACE_BAUDIT_FN_MISMATCH)) != 0u) {
        fp_maybe_auto_migrate_vault_0x9(ctx, hub, land5_mdl, facenp_ptr, facenp_bytes);
    }
    if (t->facenp_pcs_bad != 0u) {
        facenp_is_v2 = 0; /* Never use FN96 eye head from an overflowed FACENP.BIN! */
    }
    int facenp_usable = (facenp_ptr != (const void *)0 && t->facenp_pcs_bad == 0u) ? 1 : 0;

    int w2_fn96_want = (is_v2_tap && facenp_is_v2 && afb1 && afb1->enabled != 0u &&
                        (ctrl_mask & Z8_NF_MOD_AF_B1) != 0u &&
                        (afb1->feature_mask & Z8_B1_FEAT_WAVE2_MBOX) != 0u);
    uint32_t active_gal_cnt = fp_active_gallery_count(ctx, gal);
    int has_gal = (active_gal_cnt > 0u) ? 1 : 0;
    int reid_want = (is_reid_mode && has_gal && (ctrl_mask & Z8_NF_MOD_FACEPRIO) != 0u);
    if (!reid_want && !w2_fn96_want) {
        if (!has_gal) st->gallery_persons = 0u;
        if (is_reid_mode) {
            fp_clear_vip_promo_state(st, ui);
        }
        return -3;
    }

    int has_r3 = (ctx->model.magic == Z8_FACE_MODEL_MAGIC) ? 1 : 0;
    if (!facenp_usable && !a1a_mdl && !has_r3) {
        if (t->facenp_pcs_bad != 0u) {
            st->reserved[Z8_FP_RES_MATCHED_PRIO_RANK] =
                (st->reserved[Z8_FP_RES_MATCHED_PRIO_RANK] & 0x01FFFFFFu) | Z8_FP_COMPAT_FLAG_FN_PCS_BAD;
        }
        return -3;
    }

    /* 1. Snapshot Layer 0 NV12 tap via lock-free seqlock */
    z8_l0_tap_slot_t tap;
    if (!fp_snapshot_l0_tap(&st->l0_tap, &tap)) {
        return -4;
    }
    if (tap.width < 16u || tap.height < 16u ||
        tap.y_stride < tap.width || tap.uv_stride < tap.width ||
        tap.y_raw == 0u || tap.uv_raw == 0u) {
        return -4;
    }

    /* 2. Inspect SubjectDb (*0x0A03BD4338) via Team 3 Geometry v2 */
    const z8_subject_db_t *db = w_subject_db();
    if (!db) {
        return -5;
    }
    uint32_t db_frame_id = db->frame_id;
    /* Never match a stopped display tap against a moving subject list. */
    if (ctx->seen_l0_seq != tap.seq || !ctx->seen_l0_fid) {
        ctx->seen_l0_seq = tap.seq;
        ctx->seen_l0_fid = db_frame_id;
    } else if ((uint32_t)(db_frame_id - ctx->seen_l0_fid) > 6u) {
        fp_clear_vip_promo_state(st, ui);
        fp_cand_cache_clear(t);
        ctx->dv_prop_count = ctx->dv_prop_cursor = ctx->dv_confirm_streak = 0;
        ctx->last_human_us = 0;
        ctx->dv_pending_person = -1;
        return 0;
    }
    int32_t cv_w = 0, cv_h = 0;
    w_get_cv_dims(&cv_w, &cv_h);
    if (cv_w <= 0 || cv_h <= 0) {
        cv_w = (int32_t)tap.width;
        cv_h = (int32_t)tap.height;
    }

    /* Wave 2 FACENP_V2 'FN96' eye refinement runs in Photo+People mode only */
    int is_video_mode = (w_read_photo_video_mode() != 0u) ? 1 : 0;
    int32_t og_lv_h = (is_video_mode && w_is_open_gate_3x2()) ? (int32_t)tap.height : 0;

    z8_face_coord_cfg_t coord_cfg;
    if (!z8_face_coord_init(&coord_cfg, cv_w, cv_h, (int32_t)tap.width, (int32_t)tap.height, 0, og_lv_h)) {
        return -5;
    }
    coord_cfg.rot_mode = w_read_camera_rot_mode();
    int non_people = ((db->detector_flags[2] | db->detector_flags[3]) != 0u) ||
                     (hub && __atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_AUTO_HOLD], __ATOMIC_ACQUIRE) > 0u);
    int preview = is_video_mode && fp_movie_preview();
    int video_c2_live = (is_video_mode && hub && facenp_usable &&
                         t->facenp_emb_dim == Z8_FACENP_V3_EMB_DIM &&
                         fp_video_c2_live(hub)) ? 1 : 0;
    if (!preview) ctx->preview_next_xl_us = 0;
    if (ctx->was_video != is_video_mode) {
        ctx->was_video = (uint8_t)is_video_mode;
        ctx->last_human_us = 0;
        ctx->dv_pending_person = -1;
        ctx->dv_prop_count = ctx->dv_prop_cursor = ctx->dv_confirm_streak = 0;
        fp_clear_dv_mbox(w_dv_mbox());
        fp_cand_cache_clear(t);
    }
    int w2_fn96_photo_people = (w2_fn96_want && !non_people && !is_video_mode);

    z8_face_geom_result_t geom_res[Z8_FP_MAX_ROIS_PER_TICK];
    uint32_t cand_count = z8_face_geom_collect_all(
        db, &coord_cfg, geom_res, Z8_FP_MAX_ROIS_PER_TICK, hub
    );
#ifndef Z8_FACEPRIO_HOST_TEST
    if (!is_video_mode && !non_people) {
        z8_fhb1_apply_fc2z_to_geom(
            db_frame_id, coord_cfg.rot_mode, tap.width, tap.height, geom_res, &cand_count, Z8_FP_MAX_ROIS_PER_TICK
        );
        if (reid_want) {
            z8_fhb1_ensure_bodynp_probes(db, w_now_us(), ctx->p0_reid.active_gid);
        }
    }
#endif

    z8_fp_dv_mbox_t dv_cur;
    int dv_live = fp_snapshot_dv_mbox(w_dv_mbox(), &dv_cur);
    if (dv_live) {
        int32_t dv_age = (int32_t)(db_frame_id - dv_cur.frame_id);
        if (dv_cur.birth_epoch != tick_epoch || dv_age < -2 || dv_age > (int32_t)Z8_FP_DV_MAX_FRAME_AGE) {
            fp_clear_dv_mbox(w_dv_mbox());
            ctx->dv_miss_streak = 0u;
            dv_live = 0;
        }
    }

    /* Strictly 0 Hz empty-scene standby quiescence unless actively tracking a DV VIP
     * OR SubjectDb contains an active human HeadInd (e.g. dark-skin / angled face where
     * Nikon temporarily dropped FaceInd while a Rank-0 VIP may enter the frame — V1 S09 fix). */
    int head_only_cnt = (cand_count == 0u && reid_want) ? fp_db_has_active_human_head(db) : 0;
    int has_head_only = (head_only_cnt > 0) ? 1 : 0;
    /* Allow fresh probes, never a cached identity, after a human vanishes.
     * No scans on cold empty scenes, non-people modes, or after eight seconds. */
    uint64_t human_now = w_now_us();
    if (!reid_want || non_people || !has_gal)
        ctx->last_human_us = 0;
    else if (cand_count || has_head_only)
        ctx->last_human_us = human_now;
    int reacquire = !cand_count && !has_head_only && !dv_live &&
                    ctx->last_human_us && human_now >= ctx->last_human_us &&
                    human_now - ctx->last_human_us <= (is_video_mode ? UINT64_C(2000000) : UINT64_C(8000000));
    if (cand_count == 0u) {
        ctx->prev_gid_count      = 0u;
        t->active_gid_rej_streak = 0u;
        t->active_gid_rej_gid    = -1;
        t->rr_interleave_parity  = 0u;
        fp_cand_cache_clear(t);
        /* Preserve p0_reid shadow_coast across brief empty-frame occlusion! */
        ctx->p0_clear_gen_seen = t->cand_cache_clear_gen;
        if (reid_want) {
            fp_p0_reid_on_empty_frame(ctx, db, &coord_cfg, human_now, db_frame_id, tick_epoch);
        }
        if (!reid_want || (!dv_live && !has_head_only && !reacquire)) {
            ctx->dv_prop_count    = 0u;
            ctx->dv_prop_cursor   = 0u;
            ctx->reid_miss_streak = 0u;
            return 0;
        }
    }

    /* 2b. Measure C0 cadence (detect 120 Hz half-press) + Direct-Vision state + adaptive miss backoff */
    int have_c0 = 0;
    uint64_t c0_us = 0u, now = 0u;
    fp_sample_c0_cadence(st, ctx, &have_c0, &c0_us, &now);

    uint32_t multi_vip_policy = ui ? __atomic_load_n(&ui->fp_multi_vip_policy, __ATOMIC_ACQUIRE)
                                   : Z8_FP_VIP_POLICY_ORDER;
    int dv_covered_by_db = (dv_live && cand_count > 0u)
                         ? fp_dv_any_db_face_near(geom_res, cand_count, &coord_cfg,
                                                  (int32_t)dv_cur.cx, (int32_t)dv_cur.cy, 20, 20)
                         : 0;

    uint32_t db_active_rank = 255u;
    if (st->hyst_active_gid >= 0) {
        for (uint32_t g = 0u; g < cand_count; ++g) {
            if (geom_res[g].group_id == st->hyst_active_gid) {
                db_active_rank = st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] & 0xFFu;
                break;
            }
        }
    }
    uint32_t best_active_rank = db_active_rank;
    if (dv_live && (uint32_t)dv_cur.prio_rank < best_active_rank) {
        best_active_rank = (uint32_t)dv_cur.prio_rank;
    }

    int r124_sweep_fix = ((st->flags & Z8_FP_FLAG_DIAG_DISABLE_R124_SWEEP) == 0u) ? 1 : 0;
    int32_t cur_sorted_gids[Z8_FP_MAX_ROIS_PER_TICK];
    int gid_set_changed = fp_sort_gids_and_check_changed(ctx, geom_res, cand_count, cur_sorted_gids);
    if (gid_set_changed || cand_count < 2u) {
        ctx->multi_sweep_rem = 0u;
    }
    if (gid_set_changed) {
        ctx->reid_miss_streak = 0u;
    }

    int multi_sweep_active = (r124_sweep_fix && cand_count >= 2u && ctx->multi_sweep_rem > 0u) ? 1 : 0;
    int fast_crowd_sweep = (cand_count >= 2u && ctx->reid_miss_streak >= 1u &&
                            ctx->reid_miss_streak < cand_count) || multi_sweep_active;
    int fast_pending_cfm = (st->hyst_pending_gid >= 0) || (ctx->dv_pending_person >= 0);
    int has_scout_anchor = (cand_count >= 1u) || (dv_live && dv_cur.prio_rank > 0u) || has_head_only || reacquire;
    int dv_track_need    = (reid_want && dv_live && !dv_covered_by_db);
    int dv_prop_queued   = (reid_want && has_scout_anchor && best_active_rank > 0u &&
                            ctx->dv_prop_cursor < ctx->dv_prop_count);

    uint32_t backoff_thresh = Z8_FP_BACKOFF_MISS_STREAK;
    if (cand_count + 2u > backoff_thresh) {
        backoff_thresh = cand_count + 2u;
    }
    /* Option-1 Bounded Secondary-VIP Handover Scout (r122: also armed while DV_TRACK holds a
     * non-Rank-0 VIP or HeadInd-only human is present, eliminating V1 S09 / V2 S05 deadlock!).
     * r124: Defer solo scout while multi_sweep_active so untested visible SubjectDb faces
     * (e.g. Trump behind foreground Woman) are ALWAYS probed before scouting! */
    int want_scout_thumb = 0;
    if (reid_want && has_scout_anchor && best_active_rank > 0u &&
        ctx->dv_prop_count == 0u && !multi_sweep_active &&
        (db_active_rank < 255u || (dv_live && dv_cur.prio_rank > 0u) ||
         has_head_only || ctx->reid_miss_streak >= cand_count)) {
        uint64_t scout_iv = (ctx->reid_miss_streak >= backoff_thresh && !dv_live)
                          ? Z8_FP_BACKOFF_CADENCE_US : UINT64_C(240000);
        /* r123: Widen solo single-person HeadInd-only scout cadence to 450 ms to cut
         * solo headturn lock_budget_aborts, while keeping 240 ms when dv_live or multi-person! */
        if (!dv_live && (head_only_cnt == 1 || reacquire) && cand_count == 0u && scout_iv < UINT64_C(450000)) {
            scout_iv = UINT64_C(450000);
        }
        if (ctx->dv_last_scout_us == 0ULL || now < ctx->dv_last_scout_us ||
            (now - ctx->dv_last_scout_us) >= scout_iv) {
            want_scout_thumb = 1;
        }
    }
    if (cand_count == 0u && !dv_track_need && !dv_prop_queued && !want_scout_thumb) {
        return 0;
    }

    /* 4.63 P0-3a: NEVER lock into rank0_steady 1-ROI mode when >= 2 faces are visible! */
    int rank0_steady = (is_reid_mode && has_gal && db_active_rank == 0u &&
                        cand_count <= 1u &&
                        ctx->dv_active_reject_streak == 0u &&
                        t->active_gid_rej_streak == 0u &&
                        !fast_pending_cfm && !dv_track_need);
    uint64_t min_interval_us = 0u;
    if (ctx->is_120hz_halfpress) {
        min_interval_us = (fast_crowd_sweep || fast_pending_cfm || dv_track_need || dv_prop_queued)
                        ? Z8_FP_120HZ_SWEEP_US
                        : Z8_FP_120HZ_CADENCE_US;
    } else if (dv_track_need && !want_scout_thumb && !dv_prop_queued) {
        min_interval_us = UINT64_C(70000); /* ~14 Hz Direct-Vision tracking across SubjectDb dropouts */
    } else if (rank0_steady) {
        min_interval_us = UINT64_C(110000); /* ~9 Hz steady-state Rank-0 VIP verify (instant wake on GID change) */
    }

    if (is_reid_mode && has_gal && !fast_pending_cfm && !dv_track_need &&
        !dv_prop_queued && !want_scout_thumb && !multi_sweep_active &&
        ctx->reid_miss_streak >= backoff_thresh) {
        if (Z8_FP_BACKOFF_CADENCE_US > min_interval_us) {
            min_interval_us = Z8_FP_BACKOFF_CADENCE_US;
        }
    }
    /* Keep the slower 120 Hz and miss-backoff cadences intact.
     * j10: When Core 2 is live in Video (Preview & REC), run full Photo adaptive cadence;
     * keep the 100 ms recording floor only during A1A-only fallback when Core 2 is offline. */
    if (is_video_mode && !preview && !video_c2_live && min_interval_us < UINT64_C(100000))
        min_interval_us = UINT64_C(100000);
    if (min_interval_us > 0u && ctx->has_reid_run != 0u &&
        now >= ctx->last_reid_run_us && (now - ctx->last_reid_run_us) < min_interval_us) {
        return 0;
    }

    if (!fp_phase_window_open(st, ctx, have_c0, c0_us, now, is_video_mode)) {
        return -10;
    }

    z8_face_crop_req_t dv_extra_req = {0};
    int32_t dv_extra_gid = -1;
    if (want_scout_thumb) {
        /* Solo 96x64 thumbnail scout tick every >= 240 ms (dv_extra_gid stays -1 so scout runs solo
         * under POOL_MUTEX; FPDV survives 48 CV frames >> 1 tick so DV_TRACK never drops). */
    } else if (dv_prop_queued) {
        /* Peek cursor without popping yet: only advance if DV_SCOUT copy actually executes! */
        uint8_t pidx = ctx->dv_prop_cursor;
        dv_extra_req.x0 = ctx->dv_prop_lv_x0[pidx];
        dv_extra_req.y0 = ctx->dv_prop_lv_y0[pidx];
        dv_extra_req.x1 = ctx->dv_prop_lv_x1[pidx];
        dv_extra_req.y1 = ctx->dv_prop_lv_y1[pidx];
        dv_extra_req.has_eyes = 0;
        dv_extra_req.leye_x = dv_extra_req.leye_y = 0;
        dv_extra_req.reye_x = dv_extra_req.reye_y = 0;
        dv_extra_gid = Z8_FP_ROI_GID_DV_SCOUT;
    } else if (dv_track_need && (!is_video_mode || video_c2_live || !cand_count)) {
        int32_t pcx = fp_clamp_i32((int32_t)dv_cur.cx + ((int32_t)dv_cur.vx_q2 >> 2), 8, cv_w - 8);
        int32_t pcy = fp_clamp_i32((int32_t)dv_cur.cy + ((int32_t)dv_cur.vy_q2 >> 2), 8, cv_h - 8);
        fp_cv_to_lv_crop_req(&coord_cfg, pcx, pcy, dv_cur.w, dv_cur.h, &dv_extra_req);
        dv_extra_gid = Z8_FP_ROI_GID_DV_TRACK;
    }

    /* Run full-frame 96x64 scout thumbnail SOLO (1,536 cache lines dc ivac) so ROI#0 + scout_thumb
     * NEVER exceeds the 300 us POOL_MUTEX budget! Also run DV_SCOUT solo for 1 tick if prior tick
     * yielded behind a large close-up ROI#0 (anti-starvation). */
    int solo_scout_tick = (want_scout_thumb != 0) ||
                          (dv_prop_queued != 0 && ctx->dv_scout_yielded != 0u);
    uint32_t max_copy = ctx->is_120hz_halfpress ? Z8_FP_MAX_COPY_120HZ : Z8_FP_MAX_COPY_NORMAL;
    /* j10: Match Photo 2-crop sweep when Core 2 is live in Video (under the same 300 us POOL_MUTEX
     * budget + dynamic pre-ROI#1 yield); keep 1-crop cap only during A1A-only fallback. */
    if (is_video_mode && !video_c2_live) {
        max_copy = 1u;
        if (dv_extra_gid < -1) solo_scout_tick = 1;
    }
    int p0_need_dual_probe = (ctx->p0_reid.cross_window_active != 0u ||
                              ctx->p0_reid.state == (uint8_t)P0_STATE_CONFLICT_PAUSE) ? 1 : 0;
    if ((dv_extra_gid < -1 || (rank0_steady && !p0_need_dual_probe)) && max_copy > 1u) {
        max_copy = 1u; /* Keep POOL_MUTEX copies <= 2 (or 1 during steady Rank-0 VIP lock) */
    }
    /* 4.63 P0-3a: Prune expired/vanished/recycled cand_cache entries before candidate selection */
    fp_cand_cache_prune(t, db, geom_res, cand_count, now);
    if (st->hyst_active_gid < 0) {
        t->rr_interleave_parity = 0u;
    }

    uint32_t pick_idx[Z8_FP_MAX_COPY_NORMAL];
    uint32_t copy_limit = (!solo_scout_tick && cand_count > 0u)
                        ? fp_select_top_candidates(st, ctx, geom_res, cand_count, max_copy, pick_idx)
                        : 0u;

    uint64_t t0 = now;

    /* 3. Non-blocking try-lock POOL_MUTEX (0 ms), cached-alias copy <= 2 ROIs under 300 us budget */
    if (!w_pool_lock_timed(Z8_FP_POOL_LOCK_WAIT_MS)) {
        st->reserved[Z8_FP_RES_LOCK_SKIPS]++;
        return -6;
    }

    uint64_t lock_t0 = w_now_us();
    uint32_t roi_ok_count = 0u;
    uint32_t db_rois_copied = 0u;
    uint32_t roi_geom_idx[Z8_FP_MAX_ROIS_PER_TICK];
    uint8_t  roi_want_rot[Z8_FP_MAX_ROIS_PER_TICK];
    int budget_aborted  = 0;
    int scout_copied    = 0;
    int dv_extra_copied = 0;
    int dv_scout_yielded_now = 0;

    /* r108: Re-snapshot freshest Layer 0 tap inside POOL_MUTEX & check seqlock after copy to flag DMA tears */
    {
        z8_l0_tap_slot_t fresh_tap;
        if (fp_snapshot_l0_tap(&st->l0_tap, &fresh_tap) &&
            fresh_tap.width == tap.width && fresh_tap.height == tap.height &&
            fresh_tap.y_stride >= fresh_tap.width && fresh_tap.uv_stride >= fresh_tap.width &&
            fresh_tap.y_raw != 0u && fresh_tap.uv_raw != 0u) {
            tap = fresh_tap;
        }
    }
    uint32_t tap_seq_before   = tap.seq;
    int      pre_roi1_yielded = 0;

    if (w_pool_owns_source((uintptr_t)tap.y_raw)) {
        for (uint32_t i = 0u; i < copy_limit; ++i) {
            uint64_t now_i = w_now_us();
            uint64_t el_i  = (now_i >= lock_t0) ? (now_i - lock_t0) : 0ULL;
            if (el_i >= Z8_FP_LOCK_BUDGET_US) {
                budget_aborted = 1;
                break;
            }
            uint32_t gi = pick_idx[i];
            /* r116/r118/r124 dynamic pre-ROI #1 yield: combine measured ROI #0 cost with next ROI's
             * tiered cache-line cost so multi-face ticks yield cleanly with 0 lock_budget_aborts! */
            if (i > 0u) {
                uint64_t est_next;
                uint64_t pad_us;
                if (r124_sweep_fix) {
                    est_next = fp_est_next_roi_copy_us(&geom_res[gi].crop_req);
                    pad_us   = 110ULL;
                } else {
                    int32_t nw = geom_res[gi].crop_req.x1 - geom_res[gi].crop_req.x0;
                    int32_t nh = geom_res[gi].crop_req.y1 - geom_res[gi].crop_req.y0;
                    int32_t nmax = (nw > nh) ? nw : nh;
                    est_next = ((nmax * 3) > 192) ? 200ULL : 150ULL;
                    pad_us   = 55ULL;
                }
                if ((el_i * 2ULL + pad_us) >= Z8_FP_LOCK_BUDGET_US ||
                    (el_i + est_next) >= Z8_FP_LOCK_BUDGET_US) {
                    pre_roi1_yielded = 1;
                    break;
                }
            }
            ctx->rois[roi_ok_count].group_id  = geom_res[gi].group_id;
            ctx->rois[roi_ok_count].tear_flag = 0u;
            if (fp_copy_face_roi_nv12_locked(&tap, &geom_res[gi].crop_req,
                                             lock_t0, &budget_aborted,
                                             &ctx->rois[roi_ok_count])) {
                w_dmb_ishld();
                uint32_t tap_seq_after = st->l0_tap.seq;
                if (tap_seq_after != tap_seq_before) {
                    ctx->rois[roi_ok_count].tear_flag = 1u;
                }
                roi_geom_idx[roi_ok_count] = gi;
                roi_want_rot[roi_ok_count] = geom_res[gi].rot_mode;
                roi_ok_count++;
                db_rois_copied++;
            }
            if (budget_aborted) {
                break;
            }
            if (i + 1u < copy_limit && fp_lock_budget_expired(lock_t0)) {
                budget_aborted = 1;
                break;
            }
        }

        if (!budget_aborted && dv_extra_gid < -1) {
            uint64_t now_d = w_now_us();
            uint64_t el_d  = (now_d >= lock_t0) ? (now_d - lock_t0) : 0ULL;
            uint64_t est_dv;
            uint64_t pad_dv;
            if (r124_sweep_fix) {
                est_dv = fp_est_next_roi_copy_us(&dv_extra_req);
                pad_dv = 110ULL;
            } else {
                int32_t dw = dv_extra_req.x1 - dv_extra_req.x0;
                int32_t dh = dv_extra_req.y1 - dv_extra_req.y0;
                int32_t dmax = (dw > dh) ? dw : dh;
                est_dv = ((dmax * 3) > 192) ? 195ULL : 145ULL;
                pad_dv = 55ULL;
            }
            if (roi_ok_count == 0u ||
                ((el_d * 2ULL + pad_dv) < Z8_FP_LOCK_BUDGET_US && (el_d + est_dv) < Z8_FP_LOCK_BUDGET_US)) {
                ctx->rois[roi_ok_count].group_id  = dv_extra_gid;
                ctx->rois[roi_ok_count].tear_flag = 0u;
                if (fp_copy_face_roi_nv12_locked(&tap, &dv_extra_req,
                                                 lock_t0, &budget_aborted,
                                                 &ctx->rois[roi_ok_count])) {
                    w_dmb_ishld();
                    if (st->l0_tap.seq != tap_seq_before) {
                        ctx->rois[roi_ok_count].tear_flag = 1u;
                    }
                    roi_geom_idx[roi_ok_count] = 0xFFFFFFFFu;
                    roi_want_rot[roi_ok_count] = coord_cfg.rot_mode;
                    roi_ok_count++;
                    dv_extra_copied = 1;
                }
            } else if (dv_prop_queued) {
                dv_scout_yielded_now = 1;
            }
        } else if (!budget_aborted && want_scout_thumb) {
            uint64_t now_s = w_now_us();
            uint64_t el_s  = (now_s >= lock_t0) ? (now_s - lock_t0) : 0ULL;
            int32_t s_step = (int32_t)tap.width / 96;
            /* Width alone yields an oversized crop on wide movie taps. */
            if (is_video_mode && s_step > (int32_t)tap.height / 64)
                s_step = (int32_t)tap.height / 64;
            if (s_step >= 1 && (el_s + 185ULL) < Z8_FP_LOCK_BUDGET_US &&
                (int32_t)tap.height >= 64 * s_step) {
                int32_t s_rx0 = (((int32_t)tap.width  - 96 * s_step) >> 1) & ~1;
                int32_t s_ry0 = (((int32_t)tap.height - 64 * s_step) >> 1) & ~1;
                ctx->rois[4].group_id  = -4;
                ctx->rois[4].tear_flag = 0u;
                if (fp_copy_nv12_roi_planes_locked(&tap, s_rx0, s_ry0, 96, 64, s_step,
                                                   lock_t0, &budget_aborted, &ctx->rois[4])) {
                    scout_copied = 1;
                }
            }
        }
    } else {
        st->tap_drops++;
    }

    w_pool_unlock();
    fp_record_lock_hold(st, ctx, lock_t0, w_now_us(), budget_aborted);
    if (r124_sweep_fix) {
        if (budget_aborted || pre_roi1_yielded) {
            ctx->last_budget_aborted = 1u;
        } else if (copy_limit >= 2u && db_rois_copied >= 2u) {
            ctx->last_budget_aborted = 0u;
        }
        /* Preserve last_budget_aborted across solo_scout_tick (copy_limit==0) / max_copy==1! */
    } else {
        ctx->last_budget_aborted = (budget_aborted || pre_roi1_yielded) ? 1u : 0u;
    }

    if (dv_prop_queued) {
        if (dv_extra_copied || budget_aborted) {
            ctx->dv_scout_yielded = 0u;
            ctx->dv_prop_cursor++;
            if (ctx->dv_prop_cursor >= ctx->dv_prop_count) {
                ctx->dv_prop_count  = 0u;
                ctx->dv_prop_cursor = 0u;
            }
        } else if (dv_scout_yielded_now) {
            /* Preserve queued proposal & run DV_SCOUT solo on the very next tick! */
            ctx->dv_scout_yielded = 1u;
        }
    }

    if (scout_copied) {
        ctx->dv_last_scout_us = t0;
        ctx->dv_scout_yielded = 0u;
        st->reserved[Z8_FP_RES_ROI_COPIES]++;
        fp_dv_extract_scout_proposals(
            ctx, &ctx->rois[4], geom_res, cand_count, &coord_cfg, dv_live ? &dv_cur : NULL
        );
    } else if (want_scout_thumb) {
        ctx->dv_last_scout_us = t0;
    }

    if (roi_ok_count == 0u) {
        if (budget_aborted && cand_count >= 2u) {
            ctx->rr_cand_cursor = (uint8_t)((ctx->rr_cand_cursor + 1u) % cand_count);
        }
        return scout_copied ? 0 : -7;
    }
    st->reserved[Z8_FP_RES_ROI_COPIES] += roi_ok_count;

    /* 4. OUTSIDE POOL_MUTEX: Select Dual-Engine Backend via Mode-Aware Router */
    z8_face_backend_choice_t backend_choice = Z8_FACE_BACKEND_CPU1_A1A;
    void    *slot3_arena_va  = (void *)0;
    uint32_t slot3_arena_dsp = 0u;
    uint32_t facenp_dsp_va   = 0u;

    /* j10: Video Preview & REC run FACENP V3 + A1A dual-engine on every tick at Photo cadence
     * whenever Core 2 is live (kept on by 0x40FEBC68/88); fall back cleanly to j9 pure-A1A when off. */
    int video_xl = (video_c2_live && reid_want && facenp_usable &&
                    t->facenp_emb_dim == Z8_FACENP_V3_EMB_DIM &&
                    a1a_mdl != (const z8_a1a_model_t *)0 &&
                    land5_mdl != (const z8_land5_model_t *)0) ? 1 : 0;
    ctx->preview_next_xl_us = 0;
    if (hub) {
        int route_mode = video_xl ? Z8_FACE_VIDEO_PREVIEW : is_video_mode;
        /* r110/j10: Run full FACENP (NeuPro-XL) in Photo and Video even when Subject Detection
         * is set to Auto whenever human faces are present and FACENP is loaded!
         * (In Video mode Hook 2 masks Slot 31/32 off, so Core 2 has zero Auto contention.) */
        int force_auto = (__atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_AUTO_HOLD], __ATOMIC_ACQUIRE) > 0u) ? 1 : 0;
        int use_people_xl = (!force_auto && (!is_video_mode || video_xl) &&
                             (!non_people || (facenp_ptr != (const void *)0 && (is_video_mode || cand_count <= 1u)))) ? 1 : 0;
        z8_subject_detect_mode_t subj_mode =
            use_people_xl ? Z8_SUBJ_MODE_PEOPLE : Z8_SUBJ_MODE_AUTO;
#ifdef Z8_FACEPRIO_HOST_TEST
        if (facenp_ptr != (const void *)0 && use_people_xl &&
            fp_dsp_ops() != (const z8_facenp_dsp_ops_t *)0) {
            backend_choice = Z8_FACE_BACKEND_NEUPRO_XL;
        } else {
            backend_choice = z8_ai_select_face_backend(
                hub, (const z8_ai_loader_ops_t *)0, subj_mode, route_mode
            );
        }
#else
        backend_choice = z8_ai_select_face_backend(
            hub, (const z8_ai_loader_ops_t *)0, subj_mode, route_mode
        );
#endif
        if (backend_choice == Z8_FACE_BACKEND_NEUPRO_XL && facenp_ptr != (const void *)0) {
            if (fp_get_slot3_arena(&slot3_arena_va, &slot3_arena_dsp) == 0) {
                facenp_dsp_va = slot3_arena_dsp + hub->slots[Z8_AI_SLOT_FACENP].target_offset;
            } else {
                backend_choice = Z8_FACE_BACKEND_CPU1_A1A;
            }
        }
    }

    /* Compact stack cache of FACENP_V2 ('FN96') refined eye candidates per ROI */
    typedef struct fp_fn96_eye_cand {
        int32_t gid;
        int16_t cx, cy, w, h;
        uint8_t valid;
        uint8_t is_right;
        uint8_t _pad[2];
    } fp_fn96_eye_cand_t;
    fp_fn96_eye_cand_t fn96_cands[Z8_FP_MAX_ROIS_PER_TICK];
    z8_fp_l5_eye_entry_t l5_eye_cands[Z8_FP_MAX_ROIS_PER_TICK];
    for (uint32_t i = 0u; i < Z8_FP_MAX_ROIS_PER_TICK; ++i) {
        fn96_cands[i].gid = -1;
        fn96_cands[i].valid = 0u;
        l5_eye_cands[i].gid = -1;
        l5_eye_cands[i].flags = 0u;
    }

    int32_t  best_gid     = -1;
    int32_t  best_person  = -1;
    uint8_t  best_prio    = 255u;
    int32_t  best_sim_q15 = -32768;
    int32_t  best_sec_q15 = -32768;
    uint32_t crops_done      = 0u;
    uint32_t used_backend    = Z8_FP_BACKEND_ARM_NEON;
    uint32_t pub_eff_thresh  = 0u;
    uint32_t best_eff_thresh = 0u;

    int32_t base_thresh = (st->sim_thresh_q15 > 0) ? st->sim_thresh_q15 : Z8_FP_DEFAULT_SIM_THRESH_Q15;
    int32_t margin      = (st->margin_q15 >= 0)    ? st->margin_q15     : Z8_FP_DEFAULT_MARGIN_Q15;
    int do_reid = (is_reid_mode && has_gal && roi_ok_count >= 1u);
    int32_t a1a_dual_floor  = 11796;
    int32_t a1a_primary_thr = 13762;
    fp_a1a_thresholds_for_sens(ui, &a1a_dual_floor, &a1a_primary_thr);
    int want_path_a_reid = (do_reid && facenp_usable &&
                            (!ctx->gal_v2_loaded || t->person_fn_valid_mask != 0u)) ? 1 : 0;
    int run_path_a = ((!is_video_mode || video_xl) && backend_choice == Z8_FACE_BACKEND_NEUPRO_XL &&
                      facenp_usable && slot3_arena_va != (void *)0 &&
                      (want_path_a_reid || w2_fn96_photo_people)) ? 1 : 0;
    if (do_reid) {
        int a1a_only = (!run_path_a && a1a_mdl != (const z8_a1a_model_t *)0) ? 1 : 0;
        fp_p0_reid_sync_cfg(ctx, st, ui, multi_vip_policy, base_thresh, a1a_only);
    }

    /* Compact DV_TRACK/DV_SCOUT best holder + single-face auto-learn/verify holder (replaces 1 KiB fmatches[6]!) */
    typedef struct fp_dv_cand_match {
        int32_t  gid;
        int32_t  person;
        int32_t  best_sim;
        uint32_t eff_thresh;
        uint8_t  prio_rank;
        uint8_t  valid;
        uint8_t  dv_has_eye;
        uint8_t  _pad;
        int16_t  dv_cx, dv_cy, dv_w, dv_h;
        int16_t  dv_eye_cx, dv_eye_cy, dv_eye_w, dv_eye_h;
    } fp_dv_cand_match_t;
    fp_dv_cand_match_t dv_best;
    fp_zero_bytes(&dv_best, sizeof(dv_best));
    dv_best.gid = -1; dv_best.person = -1; dv_best.best_sim = -32768; dv_best.prio_rank = 255u;

    int8_t  single_fn_emb[128];
    uint8_t single_fn_valid = 0u;
    int32_t single_gid = -1, single_person = -1;

    int dv_track_checked = 0;
    int dv_track_matched = 0;
    int dv_scout_checked = 0;
    int revoke_recycled_active_gid = 0;
    int32_t dv_track_raw_sim = -32768;

    for (uint32_t i = 0u; i < roi_ok_count; ++i) {
        const z8_fp_roi_slot_t *slot = &ctx->rois[i];
        if ((roi_want_rot[i] == 1u || roi_want_rot[i] == 2u) &&
            fp_enroll_rotate_nv12_slot(slot, &ctx->rois[4], roi_want_rot[i])) {
            slot = &ctx->rois[4];
        }
        z8_nv12_frame_t roi_frame;
        roi_frame.y_plane   = slot->y_buf;
        roi_frame.uv_plane  = slot->uv_buf;
        roi_frame.width     = slot->roi_w;
        roi_frame.height    = slot->roi_h;
        roi_frame.y_stride  = slot->roi_w;
        roi_frame.uv_stride = slot->roi_w;

        int8_t embed[128];
        int8_t a1a_emb[128];
        fp_zero_bytes(embed, sizeof(embed));
        fp_zero_bytes(a1a_emb, sizeof(a1a_emb));
        int have_a1a_emb = 0;
        int fn_ran = 0;
        int infer_ok = 0;
        uint8_t infer_btag = Z8_FACE_TAG_BACKEND_LEGACY;
        uint8_t fn_emb_dim = Z8_FACENP_EMB_DIM;
        int have_l5_lm = 0;
        int32_t l5_lm_q8[10];
        int16_t lm5_v2_q12[Z8_FACENP_V2_LM5_OUT_DIM];
        uint8_t has_lm5 = 0u;
        z8_sim_xform_q12_t xf;
        xf.a_q12 = 4096; xf.b_q12 = 0; xf.tx_q12 = 0; xf.ty_q12 = 0; xf.valid = 0;

        int32_t  roi_fn_person  = -1;
        int32_t  roi_fn_sim     = -32768;
        int32_t  roi_fn_sec     = -32768;
        uint8_t  roi_a1a_chk    = 0u;
        int32_t  roi_a1a_person = -1;
        int32_t  roi_a1a_sim    = -32768;
        int32_t  roi_a1a_sec    = -32768;
        int32_t  roi_fused_sim  = -32768;
        int32_t  roi_pub_sec    = -32768;
        uint32_t roi_pub_thresh = 0u;
        int32_t  m_person       = -1;
        int32_t  m_sim          = -32768;
        int32_t  m_sec          = -32768;
        uint8_t  m_prio         = 255u;
        uint16_t roi_ft_flags   = (uint16_t)Z8_FP_FTF_PROBED_NOW;

        /* Path A: Photo + People NeuPro-XL (`FACENP.BIN` v1/v2/v3 on Core 2 Slot 35) */
        if (run_path_a) {
            int want_lm5_out = (w2_fn96_photo_people || slot->group_id < 0 || do_reid) ? 1 : 0;
            uint32_t prev_hub_brk  = hub ? hub->router_breaker_tripped : 0u;
            uint32_t prev_slot_brk = hub ? hub->reserved_tail[30] : 0u;
            fp_facenp_env_t fe = { land5_mdl, facenp_ptr, slot3_arena_va, facenp_bytes, facenp_dsp_va, slot3_arena_dsp };
            uint8_t fmeta = 0u;
            int frc = fp_run_facenp_v2_or_v3(
                ctx, &fe, &roi_frame, slot, embed,
                want_lm5_out ? lm5_v2_q12 : (int16_t *)0, &has_lm5, l5_lm_q8, &xf, &fmeta);
            have_l5_lm = (fmeta & 1u) ? 1 : 0;
            fn_emb_dim = (fmeta & 2u) ? Z8_FACENP_V3_EMB_DIM : Z8_FACENP_EMB_DIM;
            if (frc == Z8_FACENP_OK) {
                crops_done++;
                ctx->facenp_runs++;
                /* 4.63 P0-2b: Strict exact embed_dim equality guard (never read 64 B stack garbage!) */
                int gal_dim_ok = (ctx->gal_v2_loaded != 0u)
                               ? ((uint32_t)fn_emb_dim == ctx->gallery_v2.embed_dim)
                               : (gal != (const z8_face_gallery_t *)0 && fn_emb_dim == Z8_FACE_EMBED_DIM);
                if (want_path_a_reid && gal_dim_ok) {
                    fn_ran       = 1;
                    infer_ok     = 1;
                    infer_btag   = Z8_FACE_TAG_BACKEND_FACENP;
                    used_backend = Z8_FP_BACKEND_XM6_NEUPRO;
                }

                /* Invert 96x64 (V2) or 96x96 (V3) Umeyama -> ROI -> LV -> CV 384x256 for 'FN96' eye refine */
                if (w2_fn96_photo_people && slot->group_id >= 0 && has_lm5 != 0u && xf.valid != 0) {
                    int32_t pts_cv_x[3], pts_cv_y[3]; /* 0=LE, 1=RE, 2=Nose */
                    fp_umeyama_pts_to_cv(slot, &coord_cfg, lm5_v2_q12, &xf,
                                         (fn_emb_dim == Z8_FACENP_V3_EMB_DIM) ? 96LL : 64LL, 3u, pts_cv_x, pts_cv_y);
                    int32_t dx = pts_cv_x[1] - pts_cv_x[0];
                    int32_t dy = pts_cv_y[1] - pts_cv_y[0];
                    int32_t adx = (dx < 0) ? -dx : dx;
                    int32_t ady = (dy < 0) ? -dy : dy;
                    int32_t iod = (adx >= ady) ? (adx + (ady >> 1)) : (ady + (adx >> 1));

                    int32_t d_le = (slot->rot_mode != 0u) ? (pts_cv_y[2] - pts_cv_y[0]) : (pts_cv_x[2] - pts_cv_x[0]);
                    int32_t d_re = (slot->rot_mode != 0u) ? (pts_cv_y[1] - pts_cv_y[2]) : (pts_cv_x[1] - pts_cv_x[2]);
                    if (d_le < 0) d_le = -d_le;
                    if (d_re < 0) d_re = -d_re;
                    uint8_t pick_r = (d_re > d_le) ? 1u : 0u;

                    int32_t fl_w = (cv_w * 3 + 63) >> 6;
                    int32_t fl_h = (cv_h * 3 + 63) >> 6;
                    if (fl_w < 12) fl_w = 12;
                    if (fl_h < 12) fl_h = 12;
                    int32_t ew = fp_clamp_i32(iod >> 1, fl_w, cv_w >> 2);
                    int32_t eh = fp_clamp_i32(iod >> 1, fl_h, cv_h >> 2);

                    fn96_cands[i].gid      = slot->group_id;
                    fn96_cands[i].cx       = (int16_t)pts_cv_x[pick_r];
                    fn96_cands[i].cy       = (int16_t)pts_cv_y[pick_r];
                    fn96_cands[i].w        = (int16_t)ew;
                    fn96_cands[i].h        = (int16_t)eh;
                    fn96_cands[i].is_right = pick_r;
                    fn96_cands[i].valid    = 1u;
                }
            } else {
                if (hub) {
                    if (!is_video_mode && non_people && prev_hub_brk == 0u && prev_slot_brk == 0u &&
                        hub->reserved_tail[26] == 0u) {
                        hub->reserved_tail[30]      = 0u;
                        hub->router_breaker_tripped = 0u;
                    }
                    hub->router_reserved[Z8_AI_ROUTER_RES_FACE_ERRORS]++;
                }
            }
        }

        if (!do_reid) {
            if (slot->group_id >= 0 && (have_l5_lm || (has_lm5 != 0u && xf.valid != 0))) {
                fp_collect_l5_eye_entry(
                    db, &roi_frame, slot, &coord_cfg,
                    has_lm5 ? ((fn_emb_dim == Z8_FACENP_V3_EMB_DIM) ? 96 : 64) : 0,
                    has_lm5 ? lm5_v2_q12 : (const int16_t *)0, &xf,
                    have_l5_lm, l5_lm_q8, &l5_eye_cands[i]);
            }
            continue;
        }

        /* 4.63 P0-2b: Path A trusted FACENP match + UNCONDITIONAL A1A Dual-Model Cross-Verify */
        if (fn_ran) {
            int32_t eff_fn_thr = (base_thresh == Z8_FP_DEFAULT_SIM_THRESH_Q15)
                               ? Z8_FP_R8_DEFAULT_SIM_THRESH_Q15
                               : base_thresh;
            int32_t match_fn_thr = eff_fn_thr;
            int is_locked_active_gid = (ctx->p0_reid.state == (uint8_t)P0_STATE_LOCKED &&
                                        ctx->p0_reid.active_person >= 0 &&
                                        slot->group_id >= 0 &&
                                        slot->group_id == ctx->p0_reid.active_gid) ? 1 : 0;
            if (is_locked_active_gid &&
                (int32_t)ctx->p0_reid.cfg.t_track_q15 < match_fn_thr) {
                match_fn_thr = (int32_t)ctx->p0_reid.cfg.t_track_q15;
            }
            roi_ft_flags |= (uint16_t)Z8_FP_FTF_FN_VALID;
            if (ctx->gal_v2_loaded != 0u || gal != (const z8_face_gallery_t *)0) {
                z8_face_v2_match_t m2;
                if (ctx->gal_v2_loaded != 0u) {
                    fp_match_v2_masked(&ctx->gallery_v2, t->person_fn_valid_mask,
                                       embed, Z8_FACE_TAG_BACKEND_FACENP, match_fn_thr, margin, &m2);
                } else {
                    fp_match_v1_as_v2(gal, embed, match_fn_thr, margin, &m2);
                }
                roi_fn_person  = m2.person_idx;
                roi_fn_sim     = m2.best_sim_q15;
                roi_fn_sec     = m2.second_sim_q15;
                m_person       = m2.person_idx;
                m_sim          = m2.best_sim_q15;
                m_sec          = m2.second_sim_q15;
                m_prio         = m2.priority_rank;
                roi_fused_sim  = m_sim;
                roi_pub_sec    = m_sec;
                roi_pub_thresh = (uint32_t)eff_fn_thr;
                /* Unconditional A1A cross-verify: also run when the currently locked active_gid
                 * falls into the FACENP gray zone (fn_sim >= t_track but m_person == -1 due to
                 * tight margin) so impostor bystanders cannot skip A1A veto and stall P0 revoke! */
                int32_t a1a_target_person = m_person;
                int active_gray_a1a = 0;
                if (a1a_target_person < 0 && is_locked_active_gid && roi_fn_sim >= match_fn_thr) {
                    a1a_target_person = ctx->p0_reid.active_person;
                    active_gray_a1a   = 1;
                }
                if (m_person >= 0) {
                    roi_ft_flags |= (uint16_t)Z8_FP_FTF_FN_MATCH;
                }
                if (a1a_target_person >= 0) {
                    if (ctx->gal_v2_loaded != 0u && a1a_mdl != (const z8_a1a_model_t *)0 &&
                        z8_face_gallery_v2_person_has_backend(
                            &ctx->gallery_v2, (uint32_t)a1a_target_person, Z8_FACE_TAG_BACKEND_A1A)) {
                        roi_a1a_chk   = 1u;
                        roi_ft_flags |= (uint16_t)Z8_FP_FTF_A1A_CHECKED;
                        fp_a1a_probe_t ap;
                        ap.l5_lm_q8 = l5_lm_q8; ap.a1a_emb128 = a1a_emb;
                        ap.dual_floor = fp_acquire_dual_floor(
                            ctx, a1a_target_person, roi_fn_sim, eff_fn_thr, a1a_dual_floor);
                        ap.have_l5_lm = (uint8_t)have_l5_lm; ap.have_a1a_emb = (uint8_t)have_a1a_emb;
                        int v_ok = fp_a1a_verify_candidate(
                            ctx, ui, land5_mdl, a1a_mdl, &roi_frame, slot, a1a_target_person, &ap
                        );
                        have_a1a_emb   = (int)ap.have_a1a_emb;
                        roi_a1a_person = ap.a1a_person;
                        roi_a1a_sim    = ap.a1a_sim;
                        roi_a1a_sec    = ap.a1a_sec;
                        if (v_ok) {
                            roi_ft_flags |= (uint16_t)Z8_FP_FTF_A1A_PASS;
                            roi_fused_sim = (roi_fn_sim >= 31500)
                                          ? roi_a1a_sim
                                          : ((roi_fn_sim + roi_a1a_sim) >> 1);
                            int32_t fused_thr = (roi_fn_sim >= 31500)
                                              ? a1a_dual_floor
                                              : ((eff_fn_thr + a1a_dual_floor) >> 1);
                            if (fused_thr < 1) fused_thr = 1;
                            roi_pub_thresh = (uint32_t)fused_thr;
                            if (!active_gray_a1a) {
                                roi_pub_sec = (roi_a1a_sec > roi_fn_sec) ? roi_a1a_sec : roi_fn_sec;
                                if (roi_pub_sec > roi_fused_sim - margin) {
                                    roi_pub_sec = roi_fused_sim - margin;
                                }
                            }
                            m_sim = roi_fused_sim;
                            m_sec = roi_pub_sec;
                        } else {
                            roi_ft_flags |= (uint16_t)Z8_FP_FTF_A1A_VETO;
                            m_person      = -1;
                            roi_fused_sim = roi_a1a_sim;
                        }
                    }
                }
            }
        }

        /* Path B: CPU1 ARMv8.0-A NEON Z8FaceNet-A1a (A1A-Primary Compat OR FACENP unavailable) */
        int need_path_b = (a1a_mdl != (const z8_a1a_model_t *)0) &&
                          ((!fn_ran) ||
                           (m_person < 0 && ctx->gal_v2_loaded != 0u && t->a1a_primary_active != 0u));
        if (need_path_b) {
            int rc_a1a = 0;
            if (!have_a1a_emb) {
                rc_a1a = fp_run_a1a_on_roi(
                    ctx, land5_mdl, a1a_mdl, &roi_frame, slot,
                    have_l5_lm, l5_lm_q8, a1a_emb,
                    have_l5_lm ? (int32_t *)0 : l5_lm_q8
                );
                if (rc_a1a == 0) {
                    have_a1a_emb = 1;
                    if (!have_l5_lm && land5_mdl != (const z8_land5_model_t *)0) have_l5_lm = 1;
                    if (!fn_ran) crops_done++;
                }
            }
            if (rc_a1a == 0 && have_a1a_emb) {
                infer_ok = 1;
                if (!fn_ran) {
                    infer_btag   = Z8_FACE_TAG_BACKEND_A1A;
                    used_backend = Z8_FP_BACKEND_ARM_NEON;
                }
                roi_a1a_chk   = 1u;
                roi_ft_flags |= (uint16_t)Z8_FP_FTF_A1A_CHECKED;
                if (ctx->gal_v2_loaded != 0u || (gal != (const z8_face_gallery_t *)0 && !fn_ran)) {
                    int32_t match_a1a_thr = a1a_primary_thr;
                    if (!fn_ran && ctx->p0_reid.state == (uint8_t)P0_STATE_LOCKED &&
                        slot->group_id >= 0 && slot->group_id == ctx->p0_reid.active_gid &&
                        (int32_t)ctx->p0_reid.cfg.t_track_q15 < match_a1a_thr) {
                        match_a1a_thr = (int32_t)ctx->p0_reid.cfg.t_track_q15;
                    }
                    z8_face_v2_match_t ma;
                    if (ctx->gal_v2_loaded != 0u) {
                        fp_match_v2_masked(&ctx->gallery_v2, t->person_a1a_valid_mask, a1a_emb, Z8_FACE_TAG_BACKEND_A1A,
                                           match_a1a_thr, margin, &ma);
                    } else {
                        fp_match_v1_as_v2(gal, a1a_emb, match_a1a_thr, margin, &ma);
                    }
                    roi_a1a_person = ma.person_idx;
                    roi_a1a_sim    = ma.best_sim_q15;
                    roi_a1a_sec    = ma.second_sim_q15;
                    int allow_a1a_person = (ma.person_idx >= 0) &&
                                           (!fn_ran ||
                                            (t->person_fn_valid_mask & (1u << ma.person_idx)) == 0u);
                    if (allow_a1a_person) {
                        m_person       = ma.person_idx;
                        m_sim          = ma.best_sim_q15;
                        m_sec          = ma.second_sim_q15;
                        m_prio         = ma.priority_rank;
                        roi_fused_sim  = ma.best_sim_q15;
                        roi_pub_sec    = ma.second_sim_q15;
                        roi_pub_thresh = (uint32_t)a1a_primary_thr;
                        roi_ft_flags  |= (uint16_t)(Z8_FP_FTF_A1A_PASS | Z8_FP_FTF_A1A_PRIMARY);
                    } else {
                        if (!fn_ran) {
                            m_sim          = ma.best_sim_q15;
                            m_sec          = ma.second_sim_q15;
                            roi_fused_sim  = ma.best_sim_q15;
                            roi_pub_sec    = ma.second_sim_q15;
                            roi_pub_thresh = (uint32_t)a1a_primary_thr;
                        }
                        if (t->a1a_primary_active != 0u) {
                            roi_ft_flags |= (uint16_t)Z8_FP_FTF_A1A_PRIMARY;
                        }
                    }
                }
            }
        }

        /* Publish zero-cost LAND5/FACENP dual-eye snapshot candidate for Layer B cross-check & rescue */
        if (slot->group_id >= 0 && (have_l5_lm || (has_lm5 != 0u && xf.valid != 0))) {
            fp_collect_l5_eye_entry(
                db, &roi_frame, slot, &coord_cfg,
                has_lm5 ? ((fn_emb_dim == Z8_FACENP_V3_EMB_DIM) ? 96 : 64) : 0,
                has_lm5 ? lm5_v2_q12 : (const int16_t *)0, &xf,
                have_l5_lm, l5_lm_q8, &l5_eye_cands[i]);
        }

        /* Path C: Legacy r3 FACEMDL.BIN ('Z8FM') fallback */
        if (!infer_ok && has_r3) {
            fp_zero_bytes(embed + 64u, 64u);
            if (z8_nv12_crop_face_64x64_rgb0(&roi_frame, &slot->local_req, ctx->crop_buf_16k) == 0) {
                z8_facenet_infer_neon(&ctx->model, ctx->crop_buf_16k, scratch_32k, embed);
                infer_ok     = 1;
                infer_btag   = Z8_FACE_TAG_BACKEND_LEGACY;
                used_backend = Z8_FP_BACKEND_ARM_NEON;
                crops_done++;
                ctx->legacy_runs++;
                if (ctx->gal_v2_loaded != 0u || gal != (const z8_face_gallery_t *)0) {
                    z8_face_v2_match_t m2;
                    if (ctx->gal_v2_loaded != 0u) {
                        z8_face_gallery_v2_match_backend(
                            &ctx->gallery_v2, embed, Z8_FACE_TAG_BACKEND_LEGACY, base_thresh, margin, &m2
                        );
                    } else {
                        fp_match_v1_as_v2(gal, embed, base_thresh, margin, &m2);
                    }
                    m_person = m2.person_idx;
                    m_sim    = m2.best_sim_q15;
                    m_sec    = m2.second_sim_q15;
                    m_prio   = m2.priority_rank;
                }
                roi_fused_sim  = m_sim;
                roi_pub_sec    = m_sec;
                roi_pub_thresh = 0u;
            }
        }

        if (!infer_ok) {
            continue;
        }

        if (roi_pub_thresh != 0u) {
            pub_eff_thresh = roi_pub_thresh;
        }
        int32_t eff_th_i = (roi_pub_thresh > 0u) ? (int32_t)roi_pub_thresh : base_thresh;

        /* 4.63 P0-3a + r116 Guard: Track consecutive active-GID rejects (3 -> hard revoke)
         * and clear recycled-GID drops (2 below thresh-0.08 -> hard revoke). */
        if (slot->group_id >= 0 && slot->group_id == st->hyst_active_gid && slot->tear_flag == 0u) {
            if (m_person < 0) {
                if (t->active_gid_rej_gid == slot->group_id) {
                    if (t->active_gid_rej_streak < 255u) t->active_gid_rej_streak++;
                } else {
                    t->active_gid_rej_gid    = slot->group_id;
                    t->active_gid_rej_streak = 1u;
                }
                if (m_sim < (eff_th_i - 2621)) {
                    if (ctx->dv_active_reject_gid == slot->group_id) {
                        if (ctx->dv_active_reject_streak < 255u) ctx->dv_active_reject_streak++;
                    } else {
                        ctx->dv_active_reject_gid    = slot->group_id;
                        ctx->dv_active_reject_streak = 1u;
                    }
                    if (ctx->dv_active_reject_streak >= 2u) {
                        revoke_recycled_active_gid   = 1;
                        ctx->dv_active_reject_streak = 0u;
                    }
                }
            } else {
                t->active_gid_rej_streak     = 0u;
                t->active_gid_rej_gid        = slot->group_id;
                ctx->dv_active_reject_streak = 0u;
            }
        }

        if (slot->group_id == Z8_FP_ROI_GID_DV_TRACK) {
            dv_track_checked = (slot->tear_flag == 0u) ? 1 : 0;
            dv_track_raw_sim = m_sim;
        }
        if (slot->group_id == Z8_FP_ROI_GID_DV_SCOUT) {
            if (slot->tear_flag == 0u) dv_scout_checked = 1;
            int32_t scout_floor = (eff_th_i > 16384) ? eff_th_i : 16384; /* >= 0.500 Q15 */
            if (m_person >= 0 && m_sim < scout_floor) {
                m_person = -1;
            }
        }

        int16_t cv_cx = 0, cv_cy = 0, cv_bw = 0, cv_bh = 0;
        uint8_t cv_has_eye = 0u;
        int16_t cv_ecx = 0, cv_ecy = 0, cv_ew = 0, cv_eh = 0;
        if (slot->group_id >= 0 || m_person >= 0) {
            fp_slot_to_cv_face_eye(
                slot, &coord_cfg,
                (has_lm5 != 0u) ? ((fn_emb_dim == Z8_FACENP_V3_EMB_DIM) ? 96 : 64) : 0,
                lm5_v2_q12, &xf,
                have_l5_lm, l5_lm_q8,
                &cv_cx, &cv_cy, &cv_bw, &cv_bh,
                &cv_has_eye, &cv_ecx, &cv_ecy, &cv_ew, &cv_eh
            );
        }

        /* 4.63 P0-3a: Update per-face short-window cand_cache[6] for every probed SubjectDb face */
        if (slot->group_id >= 0) {
            fp_cand_cache_entry_t tmp_ce = {
                .ts_us = t0, .gid = slot->group_id, .probe_fid = db_frame_id, .flags = roi_ft_flags,
                .fn_sim = (int16_t)roi_fn_sim, .fn_sec = (int16_t)roi_fn_sec,
                .a1a_sim = (int16_t)roi_a1a_sim, .a1a_sec = (int16_t)roi_a1a_sec,
                .fused_sim = (int16_t)roi_fused_sim, .pub_sec_sim = (int16_t)roi_pub_sec,
                .eff_thresh = (uint16_t)roi_pub_thresh,
                .cv_cx = cv_cx, .cv_cy = cv_cy, .cv_w = cv_bw, .cv_h = cv_bh,
                .dv_eye_cx = cv_ecx, .dv_eye_cy = cv_ecy, .dv_eye_w = cv_ew, .dv_eye_h = cv_eh,
                .fn_person = (int8_t)roi_fn_person, .a1a_person = (int8_t)roi_a1a_person,
                .matched_person = (int8_t)m_person, .prio_rank = m_prio,
                .a1a_checked = roi_a1a_chk, .dv_has_eye = cv_has_eye, .valid = 1u
            };
            fp_cand_cache_store(t, db, &tmp_ce, slot->tear_flag);
            fp_p0_record_roi_probe(ctx, slot, roi_geom_idx[i], has_lm5, have_l5_lm, l5_lm_q8);
        }

        if (m_person >= 0) {
            if (slot->group_id < 0) {
                if (slot->group_id == Z8_FP_ROI_GID_DV_TRACK) dv_track_matched = 1;
                if (!dv_best.valid || m_prio < dv_best.prio_rank ||
                    (m_prio == dv_best.prio_rank && m_sim > dv_best.best_sim)) {
                    dv_best.gid = slot->group_id; dv_best.person = m_person;
                    dv_best.best_sim = m_sim; dv_best.eff_thresh = roi_pub_thresh;
                    dv_best.prio_rank = m_prio; dv_best.valid = 1u;
                    dv_best.dv_cx = cv_cx; dv_best.dv_cy = cv_cy; dv_best.dv_w = cv_bw; dv_best.dv_h = cv_bh;
                    dv_best.dv_has_eye = cv_has_eye;
                    dv_best.dv_eye_cx = cv_ecx; dv_best.dv_eye_cy = cv_ecy; dv_best.dv_eye_w = cv_ew; dv_best.dv_eye_h = cv_eh;
                }
            } else if (cand_count == 1u && i == 0u) {
                single_gid = slot->group_id;
                single_person = m_person;
                if (infer_btag == Z8_FACE_TAG_BACKEND_FACENP && fn_ran) {
                    single_fn_valid = 1u;
                    for (uint32_t d = 0u; d < 128u; ++d) single_fn_emb[d] = embed[d];
                }
            }
        }
    }

    /* Phase 3 Pre-Publish Epoch & Quiesce Fence:
     * Never overwrite QUIESCE_AF, RESET_TRACK, or REID->OFF mode transitions with an in-flight tick! */
    if ((w_read_photo_video_mode() != 0u) != is_video_mode) {
        ctx->preview_next_xl_us = 0;
        fp_cand_cache_clear(t);
        fp_clear_dv_mbox(w_dv_mbox());
        return 0;
    }
    int allow_reid_pub = do_reid && (w_read_reset_epoch() == tick_epoch) && w_fp_nf_enabled(st, 1);
    int allow_w2_pub   = w2_fn96_photo_people && (w_read_reset_epoch() == tick_epoch) && w_fp_nf_enabled(st, 0);
    if ((do_reid && !allow_reid_pub) || (!do_reid && w2_fn96_photo_people && !allow_w2_pub)) {
        fp_sync_worker_reset_epoch(ctx, w_read_reset_epoch());
        return 0;
    }

    /* 4.63 P0-3a Frame-Level Unbiased Arbitration across cand_cache[6] */
    fp_arb_out_t arb;
    fp_zero_bytes(&arb, sizeof(arb));
    arb.win_cache_idx = -1;
    int hard_revoke = 0;
    /* Stage 4: verify SLOT3_EPOCH freshness BEFORE publishing VIP Re-ID, dv_mbox, FN96, or auto-learn */
    Z8_CONC_INJECT(Z8_CONC_PT_READER_BEFORE_PUBLISH, (uint32_t)Z8_AI_OWN_CPU1_FACE, start_epoch);
    if (hub && !z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        volatile Z8AiResGuardState *rg_pub = z8_ai_rg_state();
        uint32_t sd = __atomic_load_n(&rg_pub->stale_result_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg_pub->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
        return 0;
    }

    if (allow_reid_pub) {
        fp_arbitrate_cand_cache(t, ctx->active_person_id, st, geom_res, cand_count, multi_vip_policy, &arb);
        int p0_ran = (db_rois_copied > 0u || cand_count > 0u) ? 1 : 0;
        if (p0_ran) {
            fp_p0_reid_arbitrate_bridge(
                ctx, db, geom_res, &coord_cfg, t0,
                (uint64_t)db_frame_id | ((uint64_t)tick_epoch << 32u), cand_count, &arb);
        }
        int active_rej_revoke = (!p0_ran && st->hyst_active_gid >= 0 && st->hyst_active_gid == t->active_gid_rej_gid && t->active_gid_rej_streak >= 3u) ? 1 : 0;
        hard_revoke = (revoke_recycled_active_gid || (arb.conflict_revoke != 0u && ctx->p0_br.p0_confirmed == 0u) || active_rej_revoke || ctx->p0_br.p0_hard_revoke != 0u) ? 1 : 0;

        volatile z8_fp_dv_mbox_t *dvm = w_dv_mbox();
        if (hard_revoke) {
            ctx->active_person_gid       = -1;
            ctx->active_person_id        = -1;
            ctx->active_person_sim_q15   = 0;
            ctx->active_person_ts_us     = 0ULL;
            ctx->last_matched_gid        = -1;
            t->active_gid_rej_streak     = 0u;
            t->active_gid_rej_gid        = -1;
            ctx->dv_active_reject_streak = 0u;
            t->rr_interleave_parity      = 0u;
            t->telem_hard_revokes++;
            fp_clear_dv_mbox(dvm);
            ctx->dv_miss_streak = 0u;
            dv_live             = 0;
            dv_best.valid       = 0u;
            best_gid            = -1;
            best_person         = -1;
            best_prio           = 255u;
            best_sim_q15        = 0;
            best_sec_q15        = -32768;
            best_eff_thresh     = pub_eff_thresh;
        } else {
            if (p0_ran) {
                best_gid        = ctx->p0_br.best_gid;
                best_person     = ctx->p0_br.best_person;
                best_prio       = ctx->p0_br.best_prio;
                best_sim_q15    = ctx->p0_br.best_sim_q15;
                best_sec_q15    = ctx->p0_br.best_sec_q15;
                best_eff_thresh = ctx->p0_br.best_eff_thresh;
                if (ctx->p0_br.p0_clear_dv != 0u && dvm) {
                    fp_clear_dv_mbox(dvm);
                    dv_live = 0;
                }
            } else if (arb.win_cache_idx >= 0) {
                const fp_cand_cache_entry_t *we = &t->cand_cache[arb.win_cache_idx];
                best_gid        = we->gid;
                best_person     = (int32_t)we->matched_person;
                best_prio       = we->prio_rank;
                best_sim_q15    = (int32_t)we->fused_sim;
                best_sec_q15    = (int32_t)we->pub_sec_sim;
                best_eff_thresh = (uint32_t)we->eff_thresh;
            } else if (arb.conflict_detected != 0u) {
                best_sim_q15 = 0;
                best_sec_q15 = -32768;
            }

            /* Synchronize Single-Writer Direct-Vision VIP mailbox (FPDV @ 0x0A1171CF40) */
            if (dv_best.valid != 0u) {
                const fp_dv_cand_match_t *dm = &dv_best;
                int is_scout = (dm->gid == Z8_FP_ROI_GID_DV_SCOUT) ? 1 : 0;
                int beats_db = (best_gid < 0) ||
                               ((dm->person == best_person)
                                ? (dm->best_sim > best_sim_q15)
                                : (multi_vip_policy == Z8_FP_VIP_POLICY_BEST
                                   ? (dm->best_sim > best_sim_q15)
                                   : (dm->prio_rank < best_prio)));
                int can_publish_dv = !arb.conflict_detected && beats_db && (!dv_live || dm->prio_rank <= dv_cur.prio_rank);
                if (!can_publish_dv) {
                    ctx->dv_pending_person = -1;
                    ctx->dv_confirm_streak = 0u;
                    ctx->dv_pending_ts_us  = 0ULL;
                } else {
                    int32_t strong_thr = (int32_t)((dm->eff_thresh > 0u) ? dm->eff_thresh : (uint32_t)base_thresh) + 3277;
                    int confirmed = !is_scout || (!reacquire && cand_count == 0u && dm->best_sim >= strong_thr);
                    if (!confirmed) {
                        int32_t pdx = (int32_t)dm->dv_cx - (int32_t)ctx->dv_pending_cx;
                        int32_t pdy = (int32_t)dm->dv_cy - (int32_t)ctx->dv_pending_cy;
                        if (pdx < 0) pdx = -pdx;
                        if (pdy < 0) pdy = -pdy;
                        int fresh_pending = (ctx->dv_pending_person == dm->person &&
                                             ctx->dv_pending_ts_us != 0ULL &&
                                             now >= ctx->dv_pending_ts_us &&
                                             (now - ctx->dv_pending_ts_us) <= UINT64_C(600000) &&
                                             pdx <= 32 && pdy <= 32);
                        if (fresh_pending) {
                            ctx->dv_confirm_streak++;
                        } else {
                            ctx->dv_pending_person = dm->person;
                            ctx->dv_confirm_streak = 1u;
                        }
                        ctx->dv_pending_ts_us = now;
                        ctx->dv_pending_cx    = dm->dv_cx;
                        ctx->dv_pending_cy    = dm->dv_cy;
                        if (ctx->dv_confirm_streak >= 2u) {
                            confirmed = 1;
                            ctx->dv_pending_person = -1;
                            ctx->dv_confirm_streak = 0u;
                            ctx->dv_pending_ts_us  = 0ULL;
                        } else if (is_scout) {
                            ctx->dv_prop_lv_x0[0] = (int16_t)dv_extra_req.x0;
                            ctx->dv_prop_lv_y0[0] = (int16_t)dv_extra_req.y0;
                            ctx->dv_prop_lv_x1[0] = (int16_t)dv_extra_req.x1;
                            ctx->dv_prop_lv_y1[0] = (int16_t)dv_extra_req.y1;
                            ctx->dv_prop_count    = 1u;
                            ctx->dv_prop_cursor   = 0u;
                        }
                    } else {
                        ctx->dv_pending_person = -1;
                        ctx->dv_confirm_streak = 0u;
                        ctx->dv_pending_ts_us  = 0ULL;
                    }
                    if (confirmed) {
                        ctx->dv_miss_streak = 0u;
                        fp_publish_dv_mbox(
                            dvm, t0, db_frame_id, dm->person, dm->prio_rank, dm->best_sim,
                            dm->dv_cx, dm->dv_cy, dm->dv_w, dm->dv_h,
                            dm->dv_has_eye, dm->dv_eye_cx, dm->dv_eye_cy, dm->dv_eye_w, dm->dv_eye_h,
                            is_scout, tick_epoch
                        );
                        dv_cur.prio_rank  = dm->prio_rank;
                        dv_cur.person_idx = dm->person;
                        dv_cur.active     = 1u;
                        dv_live           = 1;
                    }
                }
            } else {
                if ((best_gid >= 0 && best_prio == 0u) ||
                    db_active_rank == 0u ||
                    (dv_scout_checked && ctx->dv_prop_count == 0u) ||
                    (ctx->dv_pending_person >= 0 && ctx->dv_pending_ts_us != 0ULL &&
                     now >= ctx->dv_pending_ts_us && (now - ctx->dv_pending_ts_us) > UINT64_C(600000))) {
                    ctx->dv_pending_person = -1;
                    ctx->dv_confirm_streak = 0u;
                    ctx->dv_pending_ts_us  = 0ULL;
                }
                if (dv_track_checked && !dv_track_matched && dvm) {
                    int db_occluding = fp_dv_any_db_face_near(
                        geom_res, cand_count, &coord_cfg,
                        (int32_t)dv_cur.cx, (int32_t)dv_cur.cy,
                        (int32_t)dv_cur.w + 22, (int32_t)dv_cur.h + 28
                    );
                    uint8_t cur_ms = (ctx->dv_miss_streak < 255u) ? (uint8_t)(ctx->dv_miss_streak + 1u) : 255u;
                    ctx->dv_miss_streak = cur_ms;
                    int32_t clear_floor = (pub_eff_thresh > 0u ? (int32_t)pub_eff_thresh : base_thresh) - 3600;
                    uint8_t max_ms = db_occluding ? 8u : ((dv_track_raw_sim < clear_floor) ? 1u : 2u);
                    if (cur_ms >= max_ms) {
                        ctx->dv_miss_streak = 0u;
                        fp_clear_dv_mbox(dvm);
                        dv_live = 0;
                    } else {
                        fp_set_dv_miss_streak(dvm, cur_ms, tick_epoch);
                    }
                }
            }

            /* A cached winner can retain identity but must not refresh old coordinates
             * or erase a newer tracking miss while a different face is probed. */
            if (best_gid >= 0 && arb.win_cache_idx >= 0 && dvm &&
                t->cand_cache[arb.win_cache_idx].ts_us == t0 &&
                t->cand_cache[arb.win_cache_idx].probe_fid == db_frame_id &&
                (!dv_live || best_prio <= dv_cur.prio_rank)) {
                const fp_cand_cache_entry_t *we = &t->cand_cache[arb.win_cache_idx];
                ctx->dv_miss_streak = 0u;
                fp_publish_dv_mbox(
                    dvm, t0, db_frame_id, (int32_t)we->matched_person, we->prio_rank, (int32_t)we->fused_sim,
                    we->cv_cx, we->cv_cy, we->cv_w, we->cv_h,
                    we->dv_has_eye, we->dv_eye_cx, we->dv_eye_cy, we->dv_eye_w, we->dv_eye_h,
                    0, tick_epoch
                );
                dv_live = 1;
            }
        }
    }

    /* 4b. Publish PRIMARY face 'FN96' refined eye landmark to AFB1->wave2_mbox */
    int fn96_published = 0;
    if (allow_w2_pub && afb1) {
        int32_t want_gid = best_gid;
        if (want_gid < 0) want_gid = fp_read_ss_selected_gid();
        if (want_gid < 0) want_gid = st->last_chosen_gid;
        if (want_gid < 0) want_gid = st->last_orig_primary_gid;

        int chosen_idx = -1;
        for (uint32_t i = 0u; i < roi_ok_count; ++i) {
            if (!fn96_cands[i].valid) continue;
            if (want_gid >= 0 && fn96_cands[i].gid == want_gid) {
                chosen_idx = (int)i;
                break;
            }
            if (chosen_idx < 0) {
                chosen_idx = (int)i;
            }
        }
        if (chosen_idx >= 0) {
            const fp_fn96_eye_cand_t *c = &fn96_cands[chosen_idx];
            uint32_t w2_fl = Z8_B1_W2_FLAG_EYE_VALID |
                             (c->is_right ? Z8_B1_W2_FLAG_RIGHT_EYE : 0u);
            if (fp_publish_wave2_mbox_epoch(
                    afb1, hub, start_epoch,
                    db_frame_id, c->gid, w2_fl,
                    c->cx, c->cy, c->w, c->h,
                    28672 /* 0.875 Q15 */, 0,
                    0x36394E46u /* 'FN96' */)) {
                Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_FACENP_V2_EYE_PUBS]++;
                fn96_published = 1;
            }
        }
    }

    /* 4c. Publish zero-cost LAND5/FACENP dual-eye mailbox ('L5E1' @ 0x0A11723640) */
    if (allow_reid_pub || allow_w2_pub) {
        int32_t l5_pri_gid = best_gid;
        if (l5_pri_gid < 0) l5_pri_gid = st->hyst_active_gid;
        if (l5_pri_gid < 0) l5_pri_gid = fp_read_ss_selected_gid();
        fp_publish_l5_eye_mbox(w_l5_eye_mbox(), db_frame_id, l5_eye_cands, roi_ok_count, l5_pri_gid);
    }

    ctx->last_reid_run_us = t0;
    ctx->has_reid_run     = 1u;
    ctx->prev_gid_count   = cand_count;
    for (uint32_t i = 0u; i < cand_count; ++i) {
        ctx->prev_gids[i] = cur_sorted_gids[i];
    }

    if (allow_reid_pub) {
        if (db_rois_copied == 0u && cand_count > 0u) {
            /* Solo DV_SCOUT anti-starvation tick: FPDV already updated above; do NOT overwrite
             * SubjectDb reid_out or inflate reid_miss_streak since no SubjectDb ROI was probed! */
            uint64_t t1 = w_now_us();
            st->reid_out.worker_runs++;
            st->reid_out.worker_last_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;
            st->crops_extracted += crops_done;
            ctx->last_seen_frame_id = db_frame_id;
            return (int)roi_ok_count;
        }
        if (r124_sweep_fix && arb.cold_sweep_incomplete != 0u) {
            /* 4.63 P0-3a: Hold cold-acquisition publication until min(cand_count, 4) visible faces
             * have fresh cand_cache entries; do NOT clear multi_sweep_rem on the first hit! */
            uint32_t need_cold = (cand_count < 4u) ? cand_count : 4u;
            uint32_t rem_c = (need_cold > (uint32_t)arb.fresh_vis_cnt)
                           ? (need_cold - (uint32_t)arb.fresh_vis_cnt) : 1u;
            ctx->multi_sweep_rem  = (uint8_t)rem_c;
            ctx->last_matched_gid = -1;
            if (cand_count >= 2u) {
                ctx->rr_cand_cursor = (uint8_t)((ctx->rr_cand_cursor +
                    (db_rois_copied ? db_rois_copied : 1u)) % cand_count);
            }
        } else if (best_gid >= 0) {
            ctx->reid_miss_streak      = 0u;
            ctx->multi_sweep_rem       = 0u;
            ctx->last_matched_gid      = best_gid;
            ctx->active_person_gid     = best_gid;
            ctx->active_person_id      = best_person;
            ctx->active_person_sim_q15 = best_sim_q15;
            ctx->active_person_ts_us   = t0;
            if (st->hyst_active_gid >= 0 && cand_count >= 2u) {
                if (db_rois_copied >= 2u || (t->rr_interleave_parity & 1u) != 0u) {
                    ctx->rr_cand_cursor = (uint8_t)((ctx->rr_cand_cursor + 1u) & 0x3Fu);
                }
                t->rr_interleave_parity ^= 1u;
            } else if (best_gid == st->hyst_active_gid) {
                ctx->rr_cand_cursor = (uint8_t)((ctx->rr_cand_cursor + 1u) & 0x3Fu);
            } else {
                ctx->rr_cand_cursor = 0u;
            }
        } else {
            ctx->last_matched_gid = -1;
            if (!hard_revoke && st->hyst_active_gid >= 0 && cand_count >= 2u) {
                if (db_rois_copied >= 2u || (t->rr_interleave_parity & 1u) != 0u) {
                    ctx->rr_cand_cursor = (uint8_t)((ctx->rr_cand_cursor + 1u) & 0x3Fu);
                }
                t->rr_interleave_parity ^= 1u;
            }
            if (r124_sweep_fix && cand_count >= 2u && db_rois_copied < cand_count) {
                if (ctx->multi_sweep_rem == 0u) {
                    uint32_t rem_c = cand_count - db_rois_copied;
                    if (rem_c > 5u) rem_c = 5u;
                    ctx->multi_sweep_rem = (uint8_t)rem_c;
                } else {
                    ctx->multi_sweep_rem = (ctx->multi_sweep_rem > db_rois_copied)
                                         ? (uint8_t)(ctx->multi_sweep_rem - db_rois_copied) : 0u;
                }
                ctx->last_budget_aborted = 1u;
                ctx->rr_cand_cursor = (uint8_t)((ctx->rr_cand_cursor +
                    (db_rois_copied ? db_rois_copied : 1u)) % cand_count);
                if (ctx->multi_sweep_rem == 0u && ctx->reid_miss_streak < 255u) {
                    ctx->reid_miss_streak++;
                }
            } else {
                ctx->multi_sweep_rem = 0u;
                if (ctx->reid_miss_streak < 255u) {
                    ctx->reid_miss_streak++;
                }
                if ((copy_limit == 1u || budget_aborted != 0 || pre_roi1_yielded != 0) && cand_count >= 2u) {
                    ctx->rr_cand_cursor = (uint8_t)((ctx->rr_cand_cursor + 1u) % cand_count);
                } else if (cand_count > 2u) {
                    ctx->rr_cand_cursor = (uint8_t)((ctx->rr_cand_cursor + 1u) % (cand_count - 1u));
                }
            }
        }
        st->reserved[Z8_FP_RES_EFF_THRESH_Q15] = (best_gid >= 0) ? best_eff_thresh : pub_eff_thresh;
        uint32_t pub_flags = 0u;
        {
            uint32_t best_gen_tag = 0u;
            if (best_gid >= 0 && db) {
                for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                    if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE &&
                        db->groups[g].group_id == best_gid) {
                        best_gen_tag = 0x01000000u | ((db->groups[g].generation_id & 0xFFFFu) << 8u);
                        break;
                    }
                }
            }
            uint32_t mr_word = (best_gid >= 0) ? (best_gen_tag | ((uint32_t)best_prio & 0xFFu)) : 255u;
            if (arb.conflict_detected != 0u) {
                mr_word   |= Z8_FP_MR_FLAG_CONFLICT_REJECT;
                pub_flags |= Z8_FP_PUB_FLAG_CONFLICT;
            }
            if (hard_revoke) {
                mr_word   |= Z8_FP_MR_FLAG_HARD_REVOKE;
                pub_flags |= Z8_FP_PUB_FLAG_HARD_REVOKE;
            }
            if (r124_sweep_fix && arb.cold_sweep_incomplete != 0u) {
                pub_flags |= Z8_FP_PUB_FLAG_COLD_WAIT;
            }
            if (t->facenp_pcs_bad != 0u) {
                mr_word   |= Z8_FP_COMPAT_FLAG_FN_PCS_BAD;
                pub_flags |= Z8_FP_PUB_FLAG_FN_PCS_BAD;
            }
            if (t->a1a_primary_active != 0u) {
                mr_word   |= Z8_FP_COMPAT_FLAG_A1A_PRIMARY;
                pub_flags |= Z8_FP_PUB_FLAG_A1A_PRIMARY;
            }
            if (ctx->p0_br.p0_confirmed != 0u && best_gid >= 0) {
                mr_word   |= Z8_FP_MR_FLAG_P0_CONFIRMED;
            }
            st->reserved[Z8_FP_RES_MATCHED_PRIO_RANK] = mr_word;
        }
        st->active_backend = used_backend;

        uint64_t t1 = w_now_us();
        uint32_t elapsed_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;

        /* 5. Atomic seqlock publish to Z8FacePrioState.reid_out (BEFORE online auto-learning!) */
        __atomic_store_n(&z8_ai_rg_state()->reid_pub_epoch, start_epoch, __ATOMIC_RELEASE);
        uint32_t seq = st->reid_out.seq;
        st->reid_out.seq = (seq + 1u) | 1u;
        w_dmb_ishst();

        st->reid_out.matched_frame_id = db_frame_id;
        st->reid_out.matched_gid      = best_gid;
        st->reid_out.matched_person   = best_person;
        st->reid_out.matched_sim_q15  = best_sim_q15;
        st->reid_out.second_sim_q15   = best_sec_q15;
        st->reid_out.worker_runs++;
        st->reid_out.worker_last_us   = elapsed_us;

        w_dmb_ishst();
        st->reid_out.seq = (seq + 2u) & ~1u;

        /* 5b. 4.63 P0-3a: Publish 256 B 'FPST' per-face telemetry @ 0x0A1171CF80 */
        arb.winner_gid       = best_gid;
        arb.pub_flags        = pub_flags;
        arb.db_frame_id      = db_frame_id;
        arb.probed_now_count = (uint16_t)db_rois_copied;
        arb.rr_cursor        = ctx->rr_cand_cursor;
        fp_publish_face_telem(t, st, db, geom_res, cand_count, t0, &arb);

        st->crops_extracted += crops_done;
        st->gallery_persons  = ctx->gal_v2_loaded ? ctx->gallery_v2.person_count
                                                  : (gal ? gal->person_count : 0u);
        ctx->last_seen_frame_id = db_frame_id;

        volatile Z8EnrollSharedBlock *esh = z8_enroll_shared_state();
        if (ui && __atomic_load_n(&esh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC &&
            __atomic_load_n(&esh->check_result, __ATOMIC_ACQUIRE) == 1u) {
            int fresh=cand_count==1u && roi_ok_count==1u && single_fn_valid &&
                single_gid>=0 && !ctx->rois[0].tear_flag &&
                en_epoch(st,db,tap.seq,db_frame_id);
            en_verify(t1,db_frame_id,tap.seq,ui->fp_gallery_dirty_gen,fresh,
                      fresh ? single_person : -1);
        }
        /* r105/r110/r116: Safe anchor-verified online auto-learning into shadow bank.
         * Executed AFTER reid_out seqlock publish so it adds 0 us latency to AF Re-ID delivery! */
        int allow_al_cadence = (!ctx->is_120hz_halfpress) ||
                               (best_gid == st->hyst_active_gid &&
                                (ctx->learn_last_120hz_us == 0u || t0 < ctx->learn_last_120hz_us ||
                                 (t0 - ctx->learn_last_120hz_us) >= UINT64_C(400000)));
        /* r131 Anti-Poisoning Gate #1: Strict single-face frame gate (cand_count == 1u).
         * Never auto-learn when 2+ faces are present in frame! */
        if (cand_count == 1u && z8_enroll_shared_state()->check_result!=1u &&
            best_gid >= 0 && best_person >= 0 && best_person < (int32_t)Z8_ENROLL_MAX_UI_PERSONS &&
            !is_video_mode && roi_geom_idx[0] < cand_count && single_fn_valid != 0u && single_gid == best_gid &&
            allow_al_cadence && a1a_mdl != (const z8_a1a_model_t *)0 &&
            land5_mdl != (const z8_land5_model_t *)0 && ctx->gal_v2_loaded != 0u &&
            ui && ui->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON] != 0u &&
            w_read_reset_epoch() == tick_epoch && w_fp_nf_enabled(st, 1) &&
            z8_ai_rg_epoch_fresh(hub, start_epoch)) {
            if (ctx->is_120hz_halfpress) {
                ctx->learn_last_120hz_us = t0;
            }
            if (db_frame_id!=((const volatile z8_subject_db_t *)db)->frame_id ||
                !tap.seq || (tap.seq&1u) || st->l0_tap.seq!=tap.seq) {
                ctx->learn.count=ctx->learn_streak_cnt=0;
            } else {
            ctx->learn_seq=tap.seq;
            ctx->learn_frame=db_frame_id;
            fp_maybe_auto_learn(
                ctx, ui, hub, db, &coord_cfg, land5_mdl, a1a_mdl,
                &ctx->rois[0], &geom_res[roi_geom_idx[0]],
                best_gid, best_person, single_fn_emb, t0
            );
            }
        } else if (cand_count != 1u || best_gid < 0 || best_person < 0 || !ui ||
                   !ui->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON] || allow_al_cadence ||
                   w_read_gyro_state()!=3u) {
            ctx->learn.count=0;
            ctx->learn_streak_cnt = 0u;
        }

        return (best_gid >= 0 || dv_live) ? 1 : (fn96_published ? 1 : 0);
    }

    st->crops_extracted += crops_done;
    ctx->last_seen_frame_id = db_frame_id;
    return fn96_published ? 1 : 0;
}

/* ============================================================================
 * 6. Wave 2 BirdNP CPU1 Worker Tick (Photo+Bird mode, Core 2 Slot 35 'Z8BN')
 * ============================================================================ */

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST)
__attribute__((noinline, section(".face_vault")))
#endif
static void fp_invalidate_bn96_mbox(volatile Z8AfB1State *afb1) {
    if (!afb1) return;
    if (afb1->wave2_mbox.model_tag == 0x36394E42u && afb1->wave2_mbox.flags != 0u) {
        fp_publish_wave2_mbox(afb1, 0u, -1, 0u, 0, 0, 0, 0, 0, 0, 0x36394E42u);
    }
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST)
__attribute__((noinline, section(".face_vault")))
#endif
static uint32_t fp_read_l0_source_cv_fid(uint32_t tap_seq, uint64_t y_raw, uint32_t fallback_fid) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    const volatile z8_l0_tap_sync_t *sync = (const volatile z8_l0_tap_sync_t *)(uintptr_t)Z8_L0_TAP_SYNC_VA;
    for (uint32_t a = 0u; a < 2u; ++a) {
        uint32_t s1 = __atomic_load_n(&sync->seq, __ATOMIC_ACQUIRE);
        if (s1 == 0u || (s1 & 1u) != 0u) break;
        uint32_t magic = sync->magic;
        uint32_t tseq  = sync->tap_seq;
        uint32_t ylo   = sync->y_raw_lo32;
        uint32_t flags = sync->flags;
        uint32_t cfid  = sync->cv_frame_id_enq;
        w_dmb_ishld();
        if (__atomic_load_n(&sync->seq, __ATOMIC_ACQUIRE) == s1) {
            if (magic == Z8_L0_SYNC_MAGIC && tseq == tap_seq &&
                ylo == (uint32_t)(y_raw & 0xFFFFFFFFULL) &&
                (flags & Z8_L0_SYNC_FLAG_HAS_CV_FID) != 0u && cfid != 0u) {
                return cfid;
            }
            break;
        }
    }
#else
    (void)tap_seq; (void)y_raw;
#endif
    return fallback_fid;
}

static int fp_birdnp_worker_tick_body(volatile z8_faceprio_state_t *st,
                                      volatile Z8AiHubState *hub,
                                      volatile Z8AfB1State *afb1,
                                      z8_fp_worker_ctx_t *ctx,
                                      uint32_t start_epoch);

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST)
__attribute__((section(".enroll_ux.r110"), noinline))
#endif
int z8_birdnp_worker_tick(void) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!st || st->magic != Z8_FACEPRIO_STATE_MAGIC) {
        return -2;
    }
    if ((st->flags & Z8_FP_FLAG_STANDALONE_NO_NF) == 0u) {
        volatile z8_nf_ctrl_view_t *ctrl = w_nf_ctrl();
#if !defined(Z8_FACEPRIO_HOST_TEST) || defined(Z8_SILICON_EXACT_REPLAY)
        const uint32_t req_bird_mod = Z8_NF_MOD_AF_B1;
#else
        const uint32_t req_bird_mod = (Z8_NF_MOD_AF_B1 | Z8_NF_MOD_FACEPRIO);
#endif
        if (!ctrl || ctrl->magic != Z8_NF_CTRL_MAGIC || ctrl->safe_bypass != 0u ||
            (ctrl->enabled_mask & req_bird_mod) == 0u) {
            return -2;
        }
    }
    volatile Z8AiHubState *hub = fp_ai_hub();
    volatile Z8AfB1State *afb1 = fp_afb1();
    if (!hub || !afb1 || afb1->enabled == 0u ||
        (afb1->feature_mask & Z8_B1_FEAT_WAVE2_MBOX) == 0u) {
        return -3;
    }
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    /* Acquire per-owner reader lease BEFORE reading Slot 3 magic/descriptor!
     * Never dereference Slot 3 DRAM unguarded while Loader could be committing. */
    uint32_t start_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(
            hub, Z8_AI_OWN_CPU1_BIRD,
            Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CORE2_HW,
            &start_epoch)) {
        if (z8_ai_rg_ws_trylock(rg, Z8_AI_WS_PART_BIRD)) {
            fp_invalidate_bn96_mbox(afb1);
            z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_BIRD);
        }
        return -3;
    }
    if (z8_ai_slot3_active_magic(hub) != Z8_AI_MAGIC_BIRDNP) {
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_CPU1_BIRD);
        return -3;
    }
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(1, Z8_AI_CTX_PART_BIRD);
    if (!ctx) {
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_CPU1_BIRD);
        if (z8_ai_rg_ws_trylock(rg, Z8_AI_WS_PART_BIRD)) {
            fp_invalidate_bn96_mbox(afb1);
            z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_BIRD);
        }
        return -3;
    }
    if (!z8_ai_rg_ws_trylock(rg, Z8_AI_WS_PART_BIRD)) {
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_CPU1_BIRD);
        return -6;
    }
    __atomic_store_n(&ctx->ws_busy, 1u, __ATOMIC_RELEASE);
    int rc = fp_birdnp_worker_tick_body(st, hub, afb1, ctx, start_epoch);
    __atomic_store_n(&ctx->ws_busy, 0u, __ATOMIC_RELEASE);
    if (rc <= 0 && rc != -10) {
        fp_invalidate_bn96_mbox(afb1);
    }
    z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_BIRD);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_CPU1_BIRD);
    return rc;
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST)
__attribute__((noinline, section(".face_vault")))
#endif
static int fp_birdnp_worker_tick_body(volatile z8_faceprio_state_t *st,
                                      volatile Z8AiHubState *hub,
                                      volatile Z8AfB1State *afb1,
                                      z8_fp_worker_ctx_t *ctx,
                                      uint32_t start_epoch) {
    if (!fp_core2_ready_for_birdnp(hub)) {
        return -3;
    }

    const void *birdnp_ptr = (const void *)fp_to_cached_va((uintptr_t)(
        hub->slots[Z8_AI_SLOT_FACENP].target_va +
        (uint64_t)hub->slots[Z8_AI_SLOT_FACENP].target_offset));
    uint32_t birdnp_bytes = hub->slots[Z8_AI_SLOT_FACENP].payload_bytes;
    if (birdnp_ptr == (const void *)0 ||
        z8_birdnp_validate_header_fast(birdnp_ptr, birdnp_bytes) != Z8_BIRDNP_OK) {
        return -3;
    }

    /* The model parser accepts 128x96, the current NV12 slot does not.
     * Never submit a truncated RGB tensor to the wider stem. */
    const Z8BirdNpHeader *bhdr = (const Z8BirdNpHeader *)birdnp_ptr;
    uint32_t bnp_in_w = bhdr->in_w, bnp_in_h = bhdr->in_h;
    if (bnp_in_w > Z8_FP_ROI_MAX_DIM || bnp_in_h > Z8_FP_ROI_MAX_DIM) {
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_LAST_ERR] = (uint32_t)-13;
        return -13;
    }

    void *slot3_arena_va = (void *)0;
    uint32_t slot3_arena_dsp = 0u;
    if (fp_get_slot3_arena(&slot3_arena_va, &slot3_arena_dsp) != 0 || !slot3_arena_va) {
        return -3;
    }
    uint32_t birdnp_dsp_va = slot3_arena_dsp + hub->slots[Z8_AI_SLOT_FACENP].target_offset;

    /* 1. Snapshot Layer 0 NV12 tap via lock-free seqlock */
    z8_l0_tap_slot_t tap;
    if (!fp_snapshot_l0_tap(&st->l0_tap, &tap)) {
        return -4;
    }
    if (tap.width < 16u || tap.height < 16u ||
        tap.y_stride < tap.width || tap.uv_stride < tap.width ||
        tap.y_raw == 0u || tap.uv_raw == 0u) {
        return -4;
    }

    /* 2. Inspect SubjectDb for primary active Bird/Animal candidate (Photo mode only) */
    const z8_subject_db_t *db = w_subject_db();
    if (!db) {
        return -5;
    }
    int32_t cv_w = 0, cv_h = 0;
    w_get_cv_dims(&cv_w, &cv_h);
    if (cv_w <= 0 || cv_h <= 0) {
        cv_w = (int32_t)tap.width;
        cv_h = (int32_t)tap.height;
    }

    z8_face_coord_cfg_t coord_cfg;
    if (!z8_face_coord_init(&coord_cfg, cv_w, cv_h, (int32_t)tap.width, (int32_t)tap.height, 0, 0)) {
        return -5;
    }
    if (w_read_photo_video_mode() != 0u) {
        return 0; /* Core 2 is OFF in Video (Photo 16:9 crop area still supported!) */
    }

    int32_t pref_gid = fp_read_ss_selected_gid();
    if (pref_gid < 0 && afb1->coast_cache.valid != 0u) {
        pref_gid = afb1->coast_cache.group_id;
    }

    const z8_subject_part_t *best_part = (const z8_subject_part_t *)0;
    int32_t best_gid = -1;
    int32_t best_expand_q8 = 422;
    int32_t best_score = -1;

    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) {
            continue;
        }
        const z8_subject_part_t *cand = (const z8_subject_part_t *)0;
        int32_t exp_q8 = 422;
        int32_t is_head = 0;

        int8_t hslot = grp->part_slot[Z8_CAT_ANIMAL_HEAD];
        if (hslot >= 0 && hslot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
            const z8_subject_part_t *p = &db->banks[Z8_CAT_ANIMAL_HEAD].parts[(uint32_t)hslot];
            if (p->state == Z8_SUBJ_STATE_ACTIVE && p->expired_flag == 0u) {
                z8_rect16_t r = z8_part_get_rect(p);
                if (r.w > 0 && r.h > 0) {
                    cand = p;
                    exp_q8 = 422; /* 1.65x for Bird/Animal Head */
                    is_head = 1;
                }
            }
        }
        if (!cand) {
            int8_t bslot = grp->part_slot[Z8_CAT_ANIMAL_ENTIRE];
            if (bslot >= 0 && bslot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                const z8_subject_part_t *p = &db->banks[Z8_CAT_ANIMAL_ENTIRE].parts[(uint32_t)bslot];
                if (p->state == Z8_SUBJ_STATE_ACTIVE && p->expired_flag == 0u) {
                    z8_rect16_t r = z8_part_get_rect(p);
                    if (r.w > 0 && r.h > 0) {
                        cand = p;
                        exp_q8 = 346; /* 1.35x for Bird/Animal Entire */
                    }
                }
            }
        }
        if (!cand) {
            continue;
        }

        int32_t score = cand->confidence_score;
        if (score < 0) score = 0;
        if (is_head) score += 100000;
        if (pref_gid >= 0 && grp->group_id == pref_gid) score += 1000000;
        if (score > best_score) {
            best_score     = score;
            best_part      = cand;
            best_gid       = grp->group_id;
            best_expand_q8 = exp_q8;
        }
    }

    if (!best_part || best_gid < 0) {
        return 0;
    }

    z8_rect_i32_t bird_lv;
    z8_face_map_part_rect(best_part, &coord_cfg, &bird_lv);
    z8_rect16_t best_cv_rect = z8_part_get_rect(best_part);

    /* 2b. Measure C0 cadence (120 Hz half-press throttle) & check post-C0 safe copy window */
    int have_c0 = 0;
    uint64_t c0_us = 0u, now = 0u;
    fp_sample_c0_cadence(st, ctx, &have_c0, &c0_us, &now);
    if (ctx->is_120hz_halfpress && ctx->has_bird_run != 0u &&
        now >= ctx->last_bird_run_us && (now - ctx->last_bird_run_us) < Z8_FP_120HZ_CADENCE_US) {
        return 0;
    }
    if (!fp_phase_window_open(st, ctx, have_c0, c0_us, now, 0)) {
        return -10;
    }

    uint32_t source_cv_fid = fp_read_l0_source_cv_fid(tap.seq, tap.y_raw, db->frame_id);

    /* 3. Non-blocking try-lock POOL_MUTEX (0 ms), cached-alias <= 96x64 ROI under 300 us budget */
    if (!w_pool_lock_timed(Z8_FP_POOL_LOCK_WAIT_MS)) {
        st->reserved[Z8_FP_RES_LOCK_SKIPS]++;
        return -6;
    }

    uint64_t lock_t0 = w_now_us();
    int roi_ok = 0;
    int budget_aborted = 0;
    if (w_pool_owns_source((uintptr_t)tap.y_raw)) {
        ctx->rois[0].group_id = best_gid;
        roi_ok = fp_copy_bird_roi_nv12_locked_wh(&tap, &bird_lv, best_expand_q8,
                                                 (int32_t)bnp_in_w, (int32_t)bnp_in_h,
                                                 lock_t0, &budget_aborted, &ctx->rois[0]);
    } else {
        st->tap_drops++;
    }

    w_pool_unlock();
    fp_record_lock_hold(st, ctx, lock_t0, w_now_us(), budget_aborted);

    if (!roi_ok) {
        return -7;
    }
    ctx->last_bird_run_us = now;
    ctx->has_bird_run     = 1u;
    st->reserved[Z8_FP_RES_ROI_COPIES]++;

    /* 4. OUTSIDE POOL_MUTEX: NV12 -> (96x64 v1 | 96x96 v2) crop + Core 2 Slot 35 BIRDNP infer */
    const z8_fp_roi_slot_t *slot = &ctx->rois[0];
    z8_nv12_frame_t roi_frame;
    roi_frame.y_plane   = slot->y_buf;
    roi_frame.uv_plane  = slot->uv_buf;
    roi_frame.width     = slot->roi_w;
    roi_frame.height    = slot->roi_h;
    roi_frame.y_stride  = slot->roi_w;
    roi_frame.uv_stride = slot->roi_w;

    /* r139: Separate worker-local buffers protected by ctx->ws_busy.
     * 96x96x3 RGB (27,648 B) fits scratch_32k (32,768 B); V2 stem (55,296 B) fits a1a_ws (66,560 B). */
    _Static_assert(sizeof(ctx->scratch_32k) >= 96u * 96u * 3u, "BirdNP RGB fits scratch_32k");
    _Static_assert(sizeof(ctx->a1a_ws) >= 96u * 96u * 6u, "BirdNP V2 stem fits a1a_ws");
    if (bnp_in_w > 96u || bnp_in_h > 96u) {
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_LAST_ERR] = (uint32_t)-13;
        return -13;
    }
    int8_t *rgb_buf  = ctx->scratch_32k;
    int8_t *stem_scr = ctx->a1a_ws;
    uint32_t scr_bytes = (uint32_t)sizeof(ctx->a1a_ws);
    z8_birdnp_crop_box_t crop_box;

    int rc = z8_birdnp_crop_nv12(
        &roi_frame,
        slot->local_req.x0, slot->local_req.y0,
        slot->local_req.x1, slot->local_req.y1,
        best_expand_q8, bnp_in_w, bnp_in_h, &crop_box, rgb_buf
    );
    if (rc != Z8_BIRDNP_OK) {
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_LAST_ERR] = (uint32_t)rc;
        return rc;
    }

    Z8BirdNpResult res;
    Z8_CONC_INJECT(Z8_CONC_PT_READER_MID_INFER, (uint32_t)Z8_AI_OWN_CPU1_BIRD, start_epoch);
    rc = z8_birdnp_infer_e2e(
        birdnp_ptr, birdnp_bytes, birdnp_dsp_va,
        rgb_buf, stem_scr, scr_bytes,
        slot3_arena_va, slot3_arena_dsp,
        fp_dsp_ops(), &res
    );
    if (rc != Z8_BIRDNP_OK) {
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_LAST_ERR] = (uint32_t)rc;
        return rc;
    }

    Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_INFERS]++;
    Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_LAST_LOGIT] = (uint32_t)res.bird_logit_q12;
    Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_LAST_ERR]   = 0u;

    /* 5. Publish 'BN96' twig veto, refined eye coords, or an empty result using pre-copy source_cv_fid */
    uint32_t db_frame_id = (source_cv_fid != 0u) ? source_cv_fid : db->frame_id;
    if (!res.is_bird) {
        if (!fp_publish_wave2_mbox_epoch(
                afb1, hub, start_epoch,
                db_frame_id, best_gid,
                Z8_B1_W2_FLAG_TWIG_VETO,
                0, 0, 0, 0,
                0, res.twig_score_q15,
                0x36394E42u /* 'BN96' */)) {
            return 0;
        }
        return 1;
    }

    int has_eye = (res.re_visible || res.le_visible);
    if (!has_eye) {
        /* Supersede stale BN96 eye/veto. Keep the native head and eye slots. */
        if (!fp_publish_wave2_mbox_epoch(afb1, hub, start_epoch, db_frame_id, best_gid, 0u,
                                         0, 0, 0, 0, 0, 0, 0x36394E42u)) {
            return 0;
        }
        return 1;
    }
    {
        int pick_right = res.re_visible && (!res.le_visible || res.re_vis_logit_q12 >= res.le_vis_logit_q12);
        int32_t ex_q15 = pick_right ? res.re_x_q15 : res.le_x_q15;
        int32_t ey_q15 = pick_right ? res.re_y_q15 : res.le_y_q15;

        int64_t roi_x_q8 = (int64_t)crop_box.x0_q8 +
                           (((int64_t)ex_q15 * (int64_t)crop_box.w_q8 + 16384LL) >> 15);
        int64_t roi_y_q8 = (int64_t)crop_box.y0_q8 +
                           (((int64_t)ey_q15 * (int64_t)crop_box.h_q8 + 16384LL) >> 15);
        int64_t lv_x_q12 = ((int64_t)slot->roi_rx0 << 12) + (roi_x_q8 << 4) * (int64_t)slot->roi_step;
        int64_t lv_y_q12 = ((int64_t)slot->roi_ry0 << 12) + (roi_y_q8 << 4) * (int64_t)slot->roi_step;

        int32_t cv_x = 0, cv_y = 0;
        fp_lv_q12_to_cv(&coord_cfg, lv_x_q12, lv_y_q12, &cv_x, &cv_y);

        int32_t fl_w = (cv_w * 3 + 63) >> 6;
        int32_t fl_h = (cv_h * 3 + 63) >> 6;
        if (fl_w < 12) fl_w = 12;
        if (fl_h < 12) fl_h = 12;
        int32_t ew = fp_clamp_i32((int32_t)best_cv_rect.w >> 2, fl_w, 48);
        int32_t eh = fp_clamp_i32((int32_t)best_cv_rect.h >> 2, fl_h, 36);
        int32_t vis_logit = pick_right ? res.re_vis_logit_q12 : res.le_vis_logit_q12;
        int16_t eye_conf_q15 = (int16_t)fp_clamp_i32(16384 + (vis_logit * 2), 0, 32767);

        uint32_t w2_fl = Z8_B1_W2_FLAG_EYE_VALID |
                         (pick_right ? Z8_B1_W2_FLAG_RIGHT_EYE : 0u);
        if (!fp_publish_wave2_mbox_epoch(
                afb1, hub, start_epoch,
                db_frame_id, best_gid, w2_fl,
                (int16_t)cv_x, (int16_t)cv_y, (int16_t)ew, (int16_t)eh,
                eye_conf_q15, res.twig_score_q15,
                0x36394E42u /* 'BN96' */)) {
            return 0;
        }
        return 1;
    }

}

#ifndef Z8_FACEPRIO_HOST_TEST
/* Split-strip Layer 0 HD copy helpers for Core 2 HD Birds / People / Auto (placed in .core2_hd).
 * In 16:9 Video (pv != 0 && !OpenGate3:2), L0_TAP is 1024x682 / 1280x852 with symmetric top/bottom
 * black letterbox bars (52 px / 66 px); expose the active 16:9 height and offset src_y0 by bar_y so
 * both FACE_C2 (Slot 36) and BODYNP crop exact active pixels without vertical shift! */
static inline void fp_l0_active_vert_geom(
    uint32_t tap_w, uint32_t tap_h,
    uint32_t *out_active_h, int32_t *out_bar_y
) {
    uint32_t ah = tap_h;
    int32_t  by = 0;
    if (w_read_photo_video_mode() != 0u && !w_is_open_gate_3x2()) {
        uint32_t h16 = ((tap_w * 9u) / 16u) & ~1u;
        if (tap_h > h16 + 8u && h16 >= 256u) {
            ah = h16;
            by = (int32_t)(((tap_h - h16) / 2u) & ~1u);
        }
    }
    if (out_active_h) *out_active_h = ah;
    if (out_bar_y)    *out_bar_y    = by;
}

__attribute__((section(".core2_hd"), noinline))
int z8_fp_bird_snapshot_l0(
    uint32_t *out_seq, uint32_t *out_w, uint32_t *out_h,
    uint32_t *out_cv_fid, int32_t *out_cv_w, int32_t *out_cv_h
) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!st || st->magic != Z8_FACEPRIO_STATE_MAGIC) return 0;
    z8_l0_tap_slot_t tap;
    if (!fp_snapshot_l0_tap(&st->l0_tap, &tap)) return 0;
    if (tap.width < 384u || tap.height < 256u ||
        tap.y_stride < tap.width || tap.uv_stride < tap.width ||
        tap.y_raw == 0u || tap.uv_raw == 0u) return 0;
    uint32_t active_h = tap.height;
    fp_l0_active_vert_geom(tap.width, tap.height, &active_h, (int32_t *)0);
    const z8_subject_db_t *db = w_subject_db();
    int32_t cw = 0, ch = 0;
    w_get_cv_dims(&cw, &ch);
    if (cw <= 0 || ch <= 0) { cw = 384; ch = 256; }
    uint32_t fb_fid = db ? db->frame_id : 0u;
    uint32_t sfid = fp_read_l0_source_cv_fid(tap.seq, tap.y_raw, fb_fid);
    if (out_seq) *out_seq = tap.seq;
    if (out_w) *out_w = tap.width;
    if (out_h) *out_h = active_h;
    if (out_cv_fid) *out_cv_fid = sfid;
    if (out_cv_w) *out_cv_w = cw;
    if (out_cv_h) *out_cv_h = ch;
    return 1;
}

__attribute__((section(".core2_hd"), noinline))
uint8_t *z8_fp_bird_get_strip_scratch(void) {
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(1, Z8_AI_CTX_PART_BIRD);
    return ctx ? (uint8_t *)ctx->a1a_ws : (uint8_t *)0;
}

__attribute__((section(".core2_hd"), noinline))
int z8_fp_bird_copy_strip_nv12_hd(
    uint32_t  expect_tap_seq,
    int32_t   src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
    uint32_t  dst_w,  uint32_t dst_h,
    int32_t   strip_y0, int32_t strip_h,
    uint8_t  *out_y, uint8_t *out_uv,
    uint32_t *out_hold_us
) {
    if (out_hold_us) *out_hold_us = 0u;
    if (!out_y || !out_uv || src_w <= 0 || src_h <= 0 ||
        dst_w < 32u || dst_w > 640u || (dst_w & 1u) != 0u ||
        dst_h < 32u || dst_h > 480u || (dst_h & 1u) != 0u ||
        strip_h <= 0 || strip_h > 64 || (strip_h & 1) != 0 ||
        (dst_w * (uint32_t)strip_h) > 32768u) {
        return 0;
    }
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!st || st->magic != Z8_FACEPRIO_STATE_MAGIC) return 0;
    z8_l0_tap_slot_t tap;
    if (!fp_snapshot_l0_tap(&st->l0_tap, &tap) || tap.seq != expect_tap_seq) return 0;
    if (!w_pool_lock_timed(Z8_FP_POOL_LOCK_WAIT_MS)) {
        st->reserved[Z8_FP_RES_LOCK_SKIPS]++;
        return 0;
    }
    uint64_t lock_t0 = w_now_us();
    int ok = 0;
    int32_t fw = (int32_t)tap.width, fh = (int32_t)tap.height;
    uint32_t y_stride = tap.y_stride, uv_stride = tap.uv_stride;
    if (w_pool_owns_source((uintptr_t)tap.y_raw) && st->l0_tap.seq == expect_tap_seq) {
        uintptr_t y_cpu  = fp_resolve_cached_plane((uintptr_t)tap.y_raw,  (size_t)fh * (size_t)y_stride);
        uintptr_t uv_cpu = fp_resolve_cached_plane((uintptr_t)tap.uv_raw, (size_t)(fh >> 1) * (size_t)uv_stride);
        const uint8_t *ys = (const uint8_t *)(y_cpu ? y_cpu : (uintptr_t)tap.y_raw);
        const uint8_t *us = (const uint8_t *)(uv_cpu ? uv_cpu : (uintptr_t)tap.uv_raw);
        int32_t bar_y = 0;
        fp_l0_active_vert_geom(tap.width, tap.height, (uint32_t *)0, &bar_y);
        int32_t eff_y0 = src_y0 + bar_y;
        int32_t sx0 = fp_clamp_i32(src_x0, 0, fw - 2);
        int32_t sw  = fp_clamp_i32(src_w, 2, fw - sx0);
        int32_t dh_i = (int32_t)dst_h;
        if (y_cpu && uv_cpu) {
            int32_t prev_sy = -1, prev_suy = -1;
            for (int32_t y = 0; y < strip_h; ++y) {
                int32_t sy = fp_clamp_i32(eff_y0 + ((strip_y0 + y) * src_h) / dh_i, 0, fh - 1);
                if (sy != prev_sy) {
                    fp_dc_ivac_range_nb(y_cpu + (size_t)sy * (size_t)y_stride + (size_t)sx0, (size_t)sw);
                    prev_sy = sy;
                }
                if ((y & 1) == 0) {
                    int32_t suy = sy >> 1;
                    if (suy != prev_suy) {
                        fp_dc_ivac_range_nb(uv_cpu + (size_t)suy * (size_t)uv_stride + (size_t)(sx0 & ~1),
                                            (size_t)((sw + 1) & ~1));
                        prev_suy = suy;
                    }
                }
            }
            w_dsb_sy();
        }
        uint32_t step_x_q16 = (((uint32_t)sw) << 16) / dst_w;
        uint32_t ustep = step_x_q16 * 2u;
        int32_t prev_sy = -1;
        for (int32_t y = 0; y < strip_h; ++y) {
            int32_t sy = fp_clamp_i32(eff_y0 + ((strip_y0 + y) * src_h) / dh_i, 0, fh - 1);
            uint8_t *drow = out_y + (size_t)y * (size_t)dst_w;
            if (y > 0 && sy == prev_sy) {
                fp_copy_row_wide(drow, out_y + (size_t)(y - 1) * (size_t)dst_w, dst_w);
            } else if (step_x_q16 == 0x10000u) {
                fp_copy_row_wide(drow, ys + (size_t)sy * (size_t)y_stride + (size_t)sx0, dst_w);
            } else {
                const uint8_t *srow = ys + (size_t)sy * (size_t)y_stride + (size_t)sx0;
                uint32_t acc = 0u, x = 0u;
                for (; x + 4u <= dst_w; x += 4u) {
                    drow[x]      = srow[acc >> 16]; acc += step_x_q16;
                    drow[x + 1u] = srow[acc >> 16]; acc += step_x_q16;
                    drow[x + 2u] = srow[acc >> 16]; acc += step_x_q16;
                    drow[x + 3u] = srow[acc >> 16]; acc += step_x_q16;
                }
                for (; x < dst_w; ++x, acc += step_x_q16) {
                    drow[x] = srow[acc >> 16];
                }
            }
            prev_sy = sy;
            if ((y & 1) == 0) {
                const uint8_t *urow = us + (size_t)(sy >> 1) * (size_t)uv_stride;
                uint8_t *du = out_uv + (size_t)(y >> 1) * (size_t)dst_w;
                uint32_t uacc = 0u;
                for (uint32_t x = 0u; x < dst_w; x += 2u, uacc += ustep) {
                    int32_t ux = (sx0 + (int32_t)(uacc >> 16)) & ~1;
                    if (ux >= fw - 1) ux = (fw - 2) & ~1;
                    du[x]      = urow[ux];
                    du[x + 1u] = urow[ux + 1];
                }
            }
        }
        ok = (st->l0_tap.seq == expect_tap_seq) ? 1 : 0;
    }
    w_pool_unlock();
    uint64_t lock_t1 = w_now_us();
    uint32_t hold_us = (lock_t1 >= lock_t0) ? (uint32_t)(lock_t1 - lock_t0) : 0u;
    if (out_hold_us) *out_hold_us = hold_us;
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(0, Z8_AI_CTX_PART_BIRD);
    if (ctx) fp_record_lock_hold(st, ctx, lock_t0, lock_t1, 0);
    return ok;
}
#endif

/* ============================================================================
 * 6b. r105 Anti-Occlusion, Dual-Backend Consensus & Safe Auto-Learn Helpers
 *     (Placed in .enroll_ux.wire / .ext_menu.fp to keep .ai_core tiny!)
 * ============================================================================ */

static FP_ENROLL_SECTION uint32_t fp_isqrt_u32(uint32_t n) {
    uint32_t res = 0u;
    uint32_t bit = 1u << 30;
    while (bit > n) bit >>= 2;
    while (bit != 0u) {
        if (n >= res + bit) {
            n -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

static FP_ENROLL_SECTION int32_t fp_cosine_q7_to_q15_dim(const int8_t *a, const int8_t *b, uint32_t dim) {
    int32_t dot = 0;
    uint32_t na = 0u, nb = 0u;
    for (uint32_t i = 0u; i < dim; ++i) {
        int32_t va = (int32_t)a[i];
        int32_t vb = (int32_t)b[i];
        dot += va * vb;
        na  += (uint32_t)(va * va);
        nb  += (uint32_t)(vb * vb);
    }
    uint64_t prod = (uint64_t)na * (uint64_t)nb;
    if (prod == 0ULL) return -32768;
    /* Single 64-bit isqrt with 4 fractional bits (prod <= 4.4e12 -> prod<<8 <= 1.13e15 << UINT64_MAX) */
    uint64_t p8 = prod << 8;
    uint64_t denom_q4 = fp_v3_isqrt64(p8);
    if (denom_q4 == 0ULL) return -32768;
    if ((denom_q4 + 1ULL) * (denom_q4 + 1ULL) - p8 < p8 - denom_q4 * denom_q4) {
        denom_q4++;
    }
    int64_t num = (int64_t)dot * 32767LL * 16LL;
    int64_t d   = (int64_t)denom_q4;
    int64_t adj = (num >= 0) ? (num + (d >> 1)) : (num - (d >> 1));
    int32_t sim = (int32_t)(adj / d);
    if (sim > 32767) sim = 32767;
    if (sim < -32768) sim = -32768;
    return sim;
}

static inline int32_t fp_cosine_q7_to_q15(const int8_t a[64], const int8_t b[64]) {
    return fp_cosine_q7_to_q15_dim(a, b, 64u);
}

static FP_ENROLL_SECTION uint8_t fp_patch_y_std(
    const z8_nv12_frame_t *pfr,
    int32_t                cx,
    int32_t                cy,
    int32_t                r
) {
    if (!pfr || !pfr->y_plane || pfr->width < 4 || pfr->height < 4) return 0u;
    int32_t w = (int32_t)pfr->width;
    int32_t h = (int32_t)pfr->height;
    uint32_t stride = (uint32_t)pfr->y_stride;
    uint64_t sum = 0u, sum2 = 0u, cnt = 0u;
    for (int32_t dy = -r; dy <= r; ++dy) {
        int32_t py = fp_clamp_i32(cy + dy, 0, h - 1);
        const uint8_t *row = pfr->y_plane + (size_t)py * (size_t)stride;
        for (int32_t dx = -r; dx <= r; ++dx) {
            int32_t px = fp_clamp_i32(cx + dx, 0, w - 1);
            uint64_t v = (uint64_t)row[px];
            sum  += v;
            sum2 += v * v;
            cnt++;
        }
    }
    if (cnt == 0u) return 0u;
    uint64_t num = (sum2 * cnt > sum * sum) ? (sum2 * cnt - sum * sum) : 0u;
    uint32_t var = (uint32_t)(num / (cnt * cnt));
    uint32_t sd  = fp_isqrt_u32(var);
    return (sd > 255u) ? 255u : (uint8_t)sd;
}

/* r124 side-profile-aware hardware face quality */
static FP_ENROLL_SECTION int fp_eval_hw_face_quality_ex(
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *cfg,
    int32_t                    group_id,
    int                        has_lm,
    const int32_t              lm_q8[10],
    int32_t                    roi_rx0,
    int32_t                    roi_ry0,
    int32_t                    roi_step,
    int32_t                    face_lv_w,
    int                        is_side_pose,
    uint8_t                   *out_occluded,
    uint8_t                   *out_unstable,
    uint8_t                   *out_eye_cnt,
    uint8_t                   *out_eye_align_ok
) {
    if (out_occluded)     *out_occluded     = 0u;
    if (out_unstable)     *out_unstable     = 0u;
    if (out_eye_cnt)      *out_eye_cnt      = 0u;
    if (out_eye_align_ok) *out_eye_align_ok = 1u;
    if (!db || !cfg || group_id < 0) return 0;

    const z8_subject_group_t *grp = (const z8_subject_group_t *)0;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE &&
            db->groups[g].all_parts_expired == 0u &&
            db->groups[g].group_id == group_id) {
            grp = &db->groups[g];
            break;
        }
    }
    if (!grp) return 0;

    int8_t fslot = grp->part_slot[Z8_CAT_FACE_IND];
    if (fslot < 0 || fslot >= (int8_t)Z8_MAX_PARTS_PER_CAT) return 0;
    const z8_subject_part_t *face = &db->banks[Z8_CAT_FACE_IND].parts[(uint32_t)fslot];
    if (face->state != Z8_SUBJ_STATE_ACTIVE || face->expired_flag != 0u) return 0;

    /* r108/r124: Glasses-safe & side-profile-aware hardware face quality:
     *   - Frontal: confidence cutoff 160, eye alignment tol 65% (min 28 px).
     *   - Side profile (Step 2/3 or |yaw| large): Nikon FaceInd confidence naturally dips
     *     below 160 (often 80..150 at 20-35 deg yaw) and far eye foreshortens -> relax
     *     conf cutoff to 70 and alignment tol to 80% (min 32 px) so turning head stops
     *     falsely triggering "面部有遮挡"! */
    int32_t conf_min = is_side_pose ? 70 : 160;
    uint8_t occl = (face->occluded_flag != 0u ||
                    (face->confidence_score > 0 && face->confidence_score < conf_min)) ? 1u : 0u;
    uint8_t unst = (face->stale_flag != 0u ||
                    face->hold_active != 0u ||
                    face->miss_count >= 2u) ? 1u : 0u;

    int32_t l5_lx = 0, l5_ly = 0, l5_rx = 0, l5_ry = 0;
    int can_align = (has_lm && lm_q8 != (const int32_t *)0 && roi_step >= 1);
    if (can_align) {
        l5_lx = roi_rx0 + ((lm_q8[0] * roi_step + 128) >> 8);
        l5_ly = roi_ry0 + ((lm_q8[1] * roi_step + 128) >> 8);
        l5_rx = roi_rx0 + ((lm_q8[2] * roi_step + 128) >> 8);
        l5_ry = roi_ry0 + ((lm_q8[3] * roi_step + 128) >> 8);
    }
    int32_t tol_pct = is_side_pose ? 80 : 65;
    int32_t tol_min = is_side_pose ? 32 : 28;
    int32_t tol = (face_lv_w * tol_pct) / 100;
    if (tol < tol_min) tol = tol_min;

    uint8_t eye_cnt = 0u;
    uint8_t align_ok = 1u;
    uint8_t any_aligned = 0u;
    uint8_t checked_eyes = 0u;
    for (uint32_t k = 0u; k < 2u; ++k) {
        uint32_t ecat = (k == 0u) ? (uint32_t)Z8_CAT_LEYE_IND : (uint32_t)Z8_CAT_REYE_IND;
        int8_t eslot = grp->part_slot[ecat];
        if (eslot < 0 || eslot >= (int8_t)Z8_MAX_PARTS_PER_CAT) continue;
        const z8_subject_part_t *ep = &db->banks[ecat].parts[(uint32_t)eslot];
        if (ep->state != Z8_SUBJ_STATE_ACTIVE || ep->expired_flag != 0u ||
            ep->occluded_flag != 0u) {
            continue;
        }
        z8_rect16_t er = z8_part_get_rect(ep);
        if (er.x <= 0 || er.y <= 0 || er.x >= cfg->cv_w || er.y >= cfg->cv_h) continue;
        eye_cnt++;
        if (can_align) {
            z8_rect_i32_t elv;
            z8_face_map_part_rect(ep, cfg, &elv);
            int32_t ex = (elv.x0 + elv.x1) >> 1;
            int32_t ey = (elv.y0 + elv.y1) >> 1;
            int32_t dlx = ex - l5_lx; if (dlx < 0) dlx = -dlx;
            int32_t dly = ey - l5_ly; if (dly < 0) dly = -dly;
            int32_t drx = ex - l5_rx; if (drx < 0) drx = -drx;
            int32_t dry = ey - l5_ry; if (dry < 0) dry = -dry;
            int32_t d0 = dlx + dly;
            int32_t d1 = drx + dry;
            int32_t dm = (d0 < d1) ? d0 : d1;
            checked_eyes++;
            if (dm <= tol) {
                any_aligned = 1u;
            } else if (!is_side_pose) {
                align_ok = 0u;
            }
        }
    }
    /* 4.63 P1: On side poses, foreshortened far eye may drift; align passes if ANY active eye aligns! */
    if (is_side_pose && checked_eyes > 0u) {
        align_ok = any_aligned;
    }

    if (out_occluded)     *out_occluded     = occl;
    if (out_unstable)     *out_unstable     = unst;
    if (out_eye_cnt)      *out_eye_cnt      = eye_cnt;
    if (out_eye_align_ok) *out_eye_align_ok = align_ok;
    return (occl != 0u || unst != 0u || eye_cnt > 0u || fp_subj_detect_allows_face()) ? 1 : 0;
}

static FP_ENROLL_SECTION int fp_eval_hw_face_quality(
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *cfg,
    int32_t                    group_id,
    int                        has_lm,
    const int32_t              lm_q8[10],
    int32_t                    roi_rx0,
    int32_t                    roi_ry0,
    int32_t                    roi_step,
    int32_t                    face_lv_w,
    uint8_t                   *out_occluded,
    uint8_t                   *out_unstable,
    uint8_t                   *out_eye_cnt,
    uint8_t                   *out_eye_align_ok
) {
    return fp_eval_hw_face_quality_ex(
        db, cfg, group_id, has_lm, lm_q8, roi_rx0, roi_ry0, roi_step, face_lv_w,
        0 /* frontal default */, out_occluded, out_unstable, out_eye_cnt, out_eye_align_ok
    );
}

static FP_ENROLL_SECTION void fp_eval_eye_mouth_std(
    const z8_nv12_frame_t *pfr,
    const int32_t          eval_lm_q8[10],
    uint8_t               *out_eye_std_min,
    uint8_t               *out_eye_std_near,
    uint8_t               *out_mouth_std_min
) {
    int32_t ex_q8 = eval_lm_q8[2] - eval_lm_q8[0];
    int32_t ey_q8 = eval_lm_q8[3] - eval_lm_q8[1];
    int32_t ex_q4 = ex_q8 >> 4;
    int32_t ey_q4 = ey_q8 >> 4;
    uint32_t el_q4 = fp_isqrt_u32((uint32_t)((int64_t)ex_q4 * (int64_t)ex_q4 +
                                             (int64_t)ey_q4 * (int64_t)ey_q4));
    int32_t eye_len_q8 = (int32_t)(el_q4 << 4);
    int32_t iod_px = (eye_len_q8 + 128) >> 8;
    int32_t pr = (iod_px >= 24) ? 4 : (iod_px >= 14) ? 3 : 2;

    uint8_t sd_le = fp_patch_y_std(pfr, (eval_lm_q8[0] + 128) >> 8, (eval_lm_q8[1] + 128) >> 8, pr);
    uint8_t sd_re = fp_patch_y_std(pfr, (eval_lm_q8[2] + 128) >> 8, (eval_lm_q8[3] + 128) >> 8, pr);
    uint8_t sd_ml = fp_patch_y_std(pfr, (eval_lm_q8[6] + 128) >> 8, (eval_lm_q8[7] + 128) >> 8, pr);
    uint8_t sd_mr = fp_patch_y_std(pfr, (eval_lm_q8[8] + 128) >> 8, (eval_lm_q8[9] + 128) >> 8, pr);
    int32_t mcx = ((eval_lm_q8[6] + eval_lm_q8[8]) >> 1);
    int32_t mcy = ((eval_lm_q8[7] + eval_lm_q8[9]) >> 1);
    uint8_t sd_mc = fp_patch_y_std(pfr, (mcx + 128) >> 8, (mcy + 128) >> 8, pr);

    uint8_t eye_min = (sd_le < sd_re) ? sd_le : sd_re;
    int32_t mid_x = (eval_lm_q8[0] + eval_lm_q8[2]) >> 1;
    int32_t mid_y = (eval_lm_q8[1] + eval_lm_q8[3]) >> 1;
    int32_t yaw_num = (eye_len_q8 > 0)
                    ? (int32_t)(((int64_t)(eval_lm_q8[4] - mid_x) * (int64_t)ex_q8 +
                                 (int64_t)(eval_lm_q8[5] - mid_y) * (int64_t)ey_q8) / (int64_t)eye_len_q8)
                    : (eval_lm_q8[4] - mid_x);
    /* 4.63 P1: Scale-invariant Q8 yaw ratio (normalized by IOD) for near-eye selection */
    int32_t yaw_q8 = (eye_len_q8 > 0)
                   ? (int32_t)(((int64_t)yaw_num * 256LL) / (int64_t)eye_len_q8)
                   : 0;
    uint8_t eye_near = (yaw_q8 <= -36) ? sd_re : (yaw_q8 >= 36) ? sd_le : eye_min;
    uint8_t mouth_avg = (uint8_t)(((uint32_t)sd_ml + (uint32_t)sd_mr) >> 1);
    uint8_t mouth_min = (sd_mc < mouth_avg) ? sd_mc : mouth_avg;

    if (out_eye_std_min)   *out_eye_std_min   = eye_min;
    if (out_eye_std_near)  *out_eye_std_near  = eye_near;
    if (out_mouth_std_min) *out_mouth_std_min = mouth_min;
}

/* Pure-integer mirror-equivariant H/V-flip LAND5 self-consistency + eye/mouth luminance contrast evaluator.
 * NOTE: Flips `l5_in` (48x48x4 NHWC, 16B-aligned) in-place; caller must have already run forward LAND5.
 * Computes exact 0.00-bias flip-averaged landmarks in out_sym_lm_q12[10] at ZERO extra inference cost!
 * r124: Auto-selects vertical flip for 90-deg portrait faces (|ey| > |ex|) and eye-axis projection for eye_near! */
static FP_ENROLL_SECTION int fp_eval_vis_occlusion(
    const z8_land5_model_t *land5_mdl,
    const z8_nv12_frame_t  *pfr,
    int8_t                 *l5_in,
    int8_t                 *l5_scr,
    const z8_land5_roi_t   *l5_box,
    const int32_t           lm_q12[10],
    const int32_t           lm_q8[10],
    int32_t                 out_sym_lm_q12[10],
    uint8_t                *out_flip_err_q8,
    uint8_t                *out_eye_std_min,
    uint8_t                *out_eye_std_near,
    uint8_t                *out_mouth_std_min,
    uint8_t                *out_vis_occluded
) {
    if (!land5_mdl || !pfr || !l5_in || !l5_scr || !lm_q12 || !lm_q8) return 0;

    int32_t raw_edx = lm_q12[2] - lm_q12[0]; if (raw_edx < 0) raw_edx = -raw_edx;
    int32_t raw_edy = lm_q12[3] - lm_q12[1]; if (raw_edy < 0) raw_edy = -raw_edy;
    int portrait_flip = (raw_edy > raw_edx) ? 1 : 0;

    /* 1. Mirror flip 48x48x4 in-place via aligned 32-bit pixel swaps (~2 us):
     *    horizontal flip in landscape (|ex|>=|ey|), vertical flip in 90-deg portrait (|ey|>|ex|)! */
    uint32_t *px = (uint32_t *)(void *)l5_in;
    if (!portrait_flip) {
        for (uint32_t y = 0u; y < Z8_LAND5_INPUT_H; ++y) {
            uint32_t *row = px + y * Z8_LAND5_INPUT_W;
            for (uint32_t x = 0u; x < (Z8_LAND5_INPUT_W >> 1); ++x) {
                uint32_t tmp = row[x];
                row[x] = row[Z8_LAND5_INPUT_W - 1u - x];
                row[Z8_LAND5_INPUT_W - 1u - x] = tmp;
            }
        }
    } else {
        for (uint32_t y = 0u; y < (Z8_LAND5_INPUT_H >> 1); ++y) {
            uint32_t *r0 = px + y * Z8_LAND5_INPUT_W;
            uint32_t *r1 = px + (Z8_LAND5_INPUT_H - 1u - y) * Z8_LAND5_INPUT_W;
            for (uint32_t x = 0u; x < Z8_LAND5_INPUT_W; ++x) {
                uint32_t tmp = r0[x];
                r0[x] = r1[x];
                r1[x] = tmp;
            }
        }
    }

    int32_t lm_flip_q12[10];
    if (z8_land5_infer_neon(land5_mdl, l5_in, l5_scr, Z8_LAND5_SCRATCH_BYTES, lm_flip_q12) != 0) {
        return 0;
    }

    /* 2. Mirror & swap L/R eyes & mouth corners; compute 0.00-bias flip-averaged landmarks! */
    static const uint8_t k_swap[5] = { 1u, 0u, 2u, 4u, 3u };
    int32_t sym_q12[10];
    int32_t sum_l1 = 0;
    for (uint32_t k = 0u; k < 5u; ++k) {
        uint32_t mk = k_swap[k];
        int32_t fx = portrait_flip ? lm_flip_q12[2u * mk] : (4096 - lm_flip_q12[2u * mk]);
        int32_t fy = portrait_flip ? (4096 - lm_flip_q12[2u * mk + 1u]) : lm_flip_q12[2u * mk + 1u];
        sym_q12[2u * k]      = (lm_q12[2u * k] + fx) >> 1;
        sym_q12[2u * k + 1u] = (lm_q12[2u * k + 1u] + fy) >> 1;
        int32_t dx = lm_q12[2u * k] - fx;      if (dx < 0) dx = -dx;
        int32_t dy = lm_q12[2u * k + 1u] - fy; if (dy < 0) dy = -dy;
        sum_l1 += dx + dy;
    }
    if (out_sym_lm_q12 != (int32_t *)0) {
        for (uint32_t k = 0u; k < 10u; ++k) out_sym_lm_q12[k] = sym_q12[k];
    }

    int32_t edx12 = sym_q12[2] - sym_q12[0]; if (edx12 < 0) edx12 = -edx12;
    int32_t edy12 = sym_q12[3] - sym_q12[1]; if (edy12 < 0) edy12 = -edy12;
    int32_t iod12 = (edx12 >= edy12) ? (edx12 + (edy12 >> 1)) : (edy12 + (edx12 >> 1));

    uint8_t flip_err = 255u;
    uint8_t vis_occl = 0u;
    if (iod12 < 128) {
        vis_occl = 1u;
    } else {
        int32_t avg_l1 = sum_l1 / 5;
        int32_t err_q8 = (int32_t)(((int64_t)avg_l1 << 8) / (int64_t)iod12);
        if (err_q8 < 0) err_q8 = 0;
        if (err_q8 > 255) err_q8 = 255;
        flip_err = (uint8_t)err_q8;
    }

    /* 3. Local luminance std-dev on eye & mouth patches using mirror-equivariant landmarks */
    int32_t eval_lm_q8[10];
    if (l5_box != (const z8_land5_roi_t *)0) {
        z8_land5_roi_q12_to_frame_q8(l5_box, sym_q12, eval_lm_q8);
    } else {
        for (uint32_t k = 0u; k < 10u; ++k) eval_lm_q8[k] = lm_q8[k];
    }
    fp_eval_eye_mouth_std(pfr, eval_lm_q8, out_eye_std_min, out_eye_std_near, out_mouth_std_min);
    if (out_flip_err_q8)   *out_flip_err_q8   = flip_err;
    if (out_vis_occluded)  *out_vis_occluded  = vis_occl;
    return 1;
}

/* 4.63 P0-2b: Unconditional fail-closed A1A Dual-Model Cross-Verify (reuses l5_lm_q8, ZERO upper-score bypass!) */
static FP_463_R113 int fp_a1a_verify_candidate(
    z8_fp_worker_ctx_t     *ctx,
    volatile Z8AiUiState   *ui,
    const z8_land5_model_t *land5_mdl,
    const z8_a1a_model_t   *a1a_mdl,
    const z8_nv12_frame_t  *roi_frame,
    const z8_fp_roi_slot_t *slot,
    int32_t                 cand_person,
    fp_a1a_probe_t         *io
) {
    if (!io) return 0;
    io->a1a_person = -1; io->a1a_sim = -32768; io->a1a_sec = -32768;
    if (!ctx || !a1a_mdl || !roi_frame || !slot || !io->a1a_emb128 ||
        (uint32_t)cand_person >= Z8_ENROLL_MAX_UI_PERSONS) {
        return 0;
    }

    int rc_v = 0;
    if (!io->have_a1a_emb) {
        rc_v = fp_run_a1a_on_roi(
            ctx, land5_mdl, a1a_mdl, roi_frame, slot,
            (int)io->have_l5_lm, io->l5_lm_q8, io->a1a_emb128, (int32_t *)0
        );
        if (rc_v == 0) io->have_a1a_emb = 1u;
    }
    if (rc_v != 0) goto veto;

    int32_t a1a_floor = (io->dual_floor > 0) ? io->dual_floor : 11796;
    const Z8FaceGalleryV2 *gal = &ctx->gallery_v2;
    uint32_t np = gal->person_count;
    if (np > Z8_ENROLL_MAX_UI_PERSONS) np = Z8_ENROLL_MAX_UI_PERSONS;

    int32_t a1a_sim = -32768, other_best = -32768;
    int32_t best_all_sim = -32768, sec_all_sim = -32768, best_all_p = -1;
    for (uint32_t p = 0u; p < np; ++p) {
        if (!gal->persons[p].enabled) continue;
        int32_t tmpl = -1;
        int used_leg = 0;
        int32_t p_best = z8_face_gallery_v2_score_anchor_only(
            gal, p, io->a1a_emb128, Z8_FACE_TAG_BACKEND_A1A, &tmpl, &used_leg
        );
        if (used_leg || tmpl < 0) continue;
        if ((int32_t)p == cand_person) a1a_sim = p_best;
        else if (p_best > other_best)  other_best = p_best;
        if (p_best > best_all_sim) {
            sec_all_sim = best_all_sim; best_all_sim = p_best; best_all_p = (int32_t)p;
        } else if (p_best > sec_all_sim) {
            sec_all_sim = p_best;
        }
    }

    int pass = (a1a_sim >= a1a_floor &&
                (other_best == -32768 || a1a_sim >= (other_best + 1311))) ? 1 : 0;
    io->a1a_person = pass ? cand_person : ((best_all_sim >= a1a_floor) ? best_all_p : -1);
    io->a1a_sim    = pass ? a1a_sim : best_all_sim;
    io->a1a_sec    = pass ? other_best : sec_all_sim;
    if (pass) return 1;
veto:
    ctx->t463.telem_a1a_vetoes++;
    if (ui) __atomic_fetch_add(&ui->enroll_reserved[Z8_AI_UI_RES_A1A_VETOES], 1u, __ATOMIC_RELAXED);
    return 0;
}

/* Shared Y / UV persistent 1-row horizontal DMA tear detector (100% bit-exact for both planes) */
static FP_EXT_SECTION int fp_plane_has_tear(
    const uint8_t *buf,
    int32_t        stride,
    int32_t        cols,
    int32_t        rows,
    int            is_uv
) {
    uint16_t d_all[Z8_FP_ROI_MAX_DIM];
    uint16_t d_q[Z8_FP_ROI_MAX_DIM][4];
    uint16_t d_l[Z8_FP_ROI_MAX_DIM];
    uint16_t d_r[Z8_FP_ROI_MAX_DIM];

    int32_t q = cols >> 2;
    if (q < 1) q = 1;
    int32_t m = cols / 5;
    int32_t m_min = is_uv ? 2 : 4;
    if (m < m_min) m = m_min;

    for (int32_t y = 0; y < rows - 1; ++y) {
        const uint8_t *r0 = buf + (size_t)y * (size_t)stride;
        const uint8_t *r1 = r0 + stride;
        uint32_t qs[4] = { 0u, 0u, 0u, 0u };
        uint32_t ls = 0u, rs = 0u;
        for (int32_t x = 0; x < cols; ++x) {
            uint32_t ad;
            if (!is_uv) {
                int32_t dv = (int32_t)r1[x] - (int32_t)r0[x];
                ad = (uint32_t)(dv < 0 ? -dv : dv);
            } else {
                int32_t du = (int32_t)r1[x * 2]     - (int32_t)r0[x * 2];
                int32_t dv = (int32_t)r1[x * 2 + 1] - (int32_t)r0[x * 2 + 1];
                ad = (uint32_t)((du < 0 ? -du : du) + (dv < 0 ? -dv : dv));
            }
            uint32_t qi = (uint32_t)(x / q);
            if (qi > 3u) qi = 3u;
            qs[qi] += ad;
            if (x < m) ls += ad;
            if (x >= cols - m) rs += ad;
        }
        uint32_t sum4 = 0u;
        for (uint32_t k = 0u; k < 4u; ++k) {
            int32_t qw = (k < 3u) ? q : (cols - 3 * q);
            uint32_t v = (qs[k] * 16u) / (uint32_t)(qw > 0 ? qw : 1);
            d_q[y][k] = (uint16_t)(v > 65535u ? 65535u : v);
            sum4 += d_q[y][k];
        }
        d_all[y] = (uint16_t)(sum4 >> 2);
        d_l[y]   = (uint16_t)((ls * 16u) / (uint32_t)m);
        d_r[y]   = (uint16_t)((rs * 16u) / (uint32_t)m);
    }

    int32_t y_lo = is_uv ? 3 : 4;
    int32_t y_hi = rows - (is_uv ? 4 : 5);
    uint32_t dy_min = is_uv ? (18u * 16u) : (16u * 16u);
    uint32_t bg_mul = is_uv ? 28u : 26u;

    for (int32_t y = y_lo; y < y_hi; ++y) {
        uint32_t dy = d_all[y];
        uint32_t bg = ((uint32_t)d_all[y - 2] + d_all[y - 1] + d_all[y + 1] + d_all[y + 2]) >> 2;
        if (bg < 16u) bg = 16u;
        if (dy < dy_min || dy * 10u < bg * bg_mul) continue;
        if (dy * 10u < (uint32_t)d_all[y - 1] * 20u || dy * 10u < (uint32_t)d_all[y + 1] * 20u) continue;

        uint32_t lbg = ((uint32_t)d_l[y - 2] + d_l[y - 1] + d_l[y + 1] + d_l[y + 2]) >> 2;
        uint32_t rbg = ((uint32_t)d_r[y - 2] + d_r[y - 1] + d_r[y + 1] + d_r[y + 2]) >> 2;
        if (lbg < 16u) lbg = 16u;
        if (rbg < 16u) rbg = 16u;
        if (d_l[y] < 10u * 16u || (uint32_t)d_l[y] * 10u < lbg * 22u ||
            d_r[y] < 10u * 16u || (uint32_t)d_r[y] * 10u < rbg * 22u) {
            continue;
        }

        uint32_t qhits = 0u;
        for (uint32_t k = 0u; k < 4u; ++k) {
            uint32_t qbg = ((uint32_t)d_q[y - 2][k] + d_q[y - 1][k] + d_q[y + 1][k] + d_q[y + 2][k]) >> 2;
            if (qbg < 16u) qbg = 16u;
            if (d_q[y][k] >= 10u * 16u && (uint32_t)d_q[y][k] * 10u >= qbg * 22u) qhits++;
        }
        if (qhits >= 4u) {
            uint32_t psum = 0u;
            if (!is_uv) {
                const uint8_t *am2 = buf + (size_t)(y - 2) * (size_t)stride;
                const uint8_t *am1 = am2 + stride, *a0 = am1 + stride;
                const uint8_t *b1  = a0  + stride, *b2 = b1  + stride, *b3 = b2 + stride;
                for (int32_t x = 0; x < cols; ++x) {
                    int32_t pd = ((int32_t)am2[x] + am1[x] + a0[x]) - ((int32_t)b1[x] + b2[x] + b3[x]);
                    psum += (uint32_t)(pd < 0 ? -pd : pd);
                }
                if ((psum * 16u) / (uint32_t)(cols * 3) >= 12u * 16u) return 1;
            } else {
                const uint8_t *am1 = buf + (size_t)(y - 1) * (size_t)stride;
                const uint8_t *a0  = am1 + stride, *b1 = a0 + stride, *b2 = b1 + stride;
                for (int32_t x = 0; x < cols; ++x) {
                    int32_t du = ((int32_t)am1[x * 2]     + a0[x * 2])     - ((int32_t)b1[x * 2]     + b2[x * 2]);
                    int32_t dv = ((int32_t)am1[x * 2 + 1] + a0[x * 2 + 1]) - ((int32_t)b1[x * 2 + 1] + b2[x * 2 + 1]);
                    psum += (uint32_t)((du < 0 ? -du : du) + (dv < 0 ? -dv : dv));
                }
                if ((psum * 16u) / (uint32_t)(cols * 2) >= 12u * 16u) return 1;
            }
        }
    }
    return 0;
}

/* r108 Pure-Integer Full-Width Persistent DMA Horizontal Tear-Seam Detector (0 FP, 0 SIMD, ~15 us). */
static FP_EXT_SECTION int fp_roi_has_horizontal_tear(
    const uint8_t *y_buf,
    const uint8_t *uv_buf,
    int32_t        w,
    int32_t        h
) {
    if (!y_buf || w < 20 || h < 20 || w > (int32_t)Z8_FP_ROI_MAX_DIM || h > (int32_t)Z8_FP_ROI_MAX_DIM) {
        return 0;
    }
    if (fp_plane_has_tear(y_buf, w, w, h, 0)) return 1;
    if (uv_buf && (h >> 1) >= 12 && (w >> 1) >= 10 && fp_plane_has_tear(uv_buf, w, w >> 1, h >> 1, 1)) {
        return 1;
    }
    return 0;
}

/* Reserve a slot in the shadow bank only. The underlying upsert seals the CRC
 * using the selected cursor. A failed insertion restores the original cursor. */
static FP_R131_FV_SEC int en_adaptive_slot(Z8FaceGalleryV2 *g,const Z8FaceVault *v,
    uint32_t p,const int8_t *fn,const int8_t *a1,unsigned sharp,unsigned eyes) {
    if (p>=Z8_FACE_V2_ADAPT_OFFSET || g->person_count>Z8_FACE_V2_ADAPT_OFFSET ||
        p>=g->person_count || !g->persons[p].enabled || !fn || !a1) return 0;
    z8_face_person_v2_t *shadow=&g->persons[p+Z8_FACE_V2_ADAPT_OFFSET];
    if (!shadow->template_count)
        return z8_face_gallery_v2_upsert_adaptive_gated(g, p, fn, a1, 18022, 18022, 0, (z8_face_v2_same_tmpl_t *)0);
    if (shadow->enabled || shadow->priority_rank!=(Z8_FACE_V2_ADAPT_RANK_FLAG|p) ||
        shadow->template_count>Z8_FACE_V2_MAX_TEMPLATES) return 0;
    unsigned worst=0, low=~0u, oldest=0;
    for (unsigned j=0;j<4;++j) {
        unsigned pair=0;
        for (unsigned t=0;t<shadow->template_count;t++) {
            unsigned tag=shadow->pose_tags[t];
            if ((tag&3u)==j) pair|=(tag&0xc0u);
        }
        const Z8FaceSampleMeta *m=&v->entries[p][4+j].meta;
        if (!pair && !m->valid) { worst=j; low=0; break; }
        if (pair!=0xc0u || !m->valid || m->source!=Z8_FSRC_AUTO_LEARN) return 0;
        unsigned q=m->sharpness+(m->hw_eye_cnt>=2 ? 24u : 0u);
        unsigned age=v->hdr.capture_seq-m->capture_seq;
        if (q<low || (q==low && age>oldest)) {worst=j; low=q; oldest=age;}
    }
    if ((sharp>999u?999u:sharp)+(eyes>=2 ? 24u : 0u)<low) return 0;
    int32_t old=shadow->custom_thresh_q15;
    shadow->custom_thresh_q15=(int32_t)worst;
    int result = z8_face_gallery_v2_upsert_adaptive_gated(g, p, fn, a1, 18022, 18022, 0, (z8_face_v2_same_tmpl_t *)0);
    if (!result) shadow->custom_thresh_q15=old;
    return result;
}

static FP_EXT_SECTION void fp_maybe_auto_learn(
    z8_fp_worker_ctx_t          *ctx,
    volatile Z8AiUiState        *ui,
    volatile Z8AiHubState       *hub,
    const z8_subject_db_t       *db,
    const z8_face_coord_cfg_t   *coord_cfg,
    const z8_land5_model_t      *land5_mdl,
    const z8_a1a_model_t        *a1a_mdl,
    const z8_fp_roi_slot_t      *slot,
    const z8_face_geom_result_t *geom,
    int32_t                      best_gid,
    int32_t                      best_person,
    const int8_t                 fn_emb[128],
    uint64_t                     now
) {
    if (!ctx || !ui || !slot || !geom || best_person < 0 ||
        best_person >= (int32_t)Z8_ENROLL_MAX_UI_PERSONS) {
        return;
    }

    /* A press indicates intent, never proof of focus. */
    uint8_t af_focused=fp_af_target_focused(best_gid);
    uint32_t gyro_st = w_read_gyro_state();
    if (af_focused == 0u ||
        (gyro_st != 0u && gyro_st != 3u) ||
        slot->tear_flag != 0u ||
        fp_roi_has_horizontal_tear(slot->y_buf, slot->uv_buf, slot->roi_w, slot->roi_h)) {
        ctx->learn.count=0;
        ctx->learn_streak_cnt = 0u;
        return;
    }
    uint32_t pidx = (uint32_t)best_person;
    if (ctx->learn_streak_gid == best_gid && ctx->learn_streak_person == best_person) {
        if (ctx->learn_streak_cnt < 255u) ctx->learn_streak_cnt++;
    } else {
        ctx->learn_streak_gid    = best_gid;
        ctx->learn_streak_person = best_person;
        ctx->learn_streak_cnt    = 1u;
    }
    if (!db || !ctx->learn_streak_cnt || gyro_st!=3u) {ctx->learn.count=0;return;}
    uint32_t sharp = z8_face_crop_sharpness_y(
        slot->y_buf, slot->roi_w,
        slot->local_req.x0, slot->local_req.y0, slot->local_req.x1, slot->local_req.y1
    );
    if (!en_stable(&ctx->learn,geom,best_person,ctx->learn_frame,ctx->learn_seq,now,
                   sharp>=140u && best_gid==geom->group_id && db->frame_id==ctx->learn_frame,1)
        || ctx->learn_streak_cnt < 5u) return;

    /* Per-person 30 s cooldown prevents redundant near-identical captures */
    uint64_t last_u = ctx->learn_last_update_us[pidx];
    if (last_u != 0u && now >= last_u && (now - last_u) < UINT64_C(30000000)) {
        return;
    }

    /* Require clean geometry, sharp crop & BOTH dual-backend immutable anchors present */
    int32_t fw = geom->face_lv.x1 - geom->face_lv.x0;
    int32_t fh = geom->face_lv.y1 - geom->face_lv.y0;
    if (fw < 56 || fh < 56) return;
    if (!z8_face_gallery_v2_person_has_backend(&ctx->gallery_v2, pidx, Z8_FACE_TAG_BACKEND_FACENP) ||
        !z8_face_gallery_v2_person_has_backend(&ctx->gallery_v2, pidx, Z8_FACE_TAG_BACKEND_A1A)) {
        return;
    }



    /* r131 Anti-Poisoning Gate #2a: Slot-0 frontal-anchor FACENP verification (>= 0.65)
     * AND mean similarity across ALL immutable manual FACENP anchors (>= 0.60)! */
    int used_leg_fn = 0;
    int32_t fn_anc = z8_face_gallery_v2_score_slot0_anchor(
        &ctx->gallery_v2, pidx, fn_emb, Z8_FACE_TAG_BACKEND_FACENP, &used_leg_fn
    );
    if (used_leg_fn || fn_anc < 21299 /* 0.65 Q15 */) return;
    {
        const z8_face_person_v2_t *mp = &ctx->gallery_v2.persons[pidx];
        uint32_t mcnt = (mp->template_count <= Z8_FACE_V2_MAX_TEMPLATES)
                      ? (uint32_t)mp->template_count : Z8_FACE_V2_MAX_TEMPLATES;
        uint32_t fdim = (ctx->gallery_v2.embed_dim == 128u) ? 128u : 64u;
        int32_t anc_sum = 0;
        uint32_t anc_cnt = 0u;
        for (uint32_t t = 0u; t < mcnt; ++t) {
            if ((mp->pose_tags[t] & 0xC0u) == Z8_FACE_TAG_BACKEND_FACENP) {
                anc_sum += fp_cosine_q7_to_q15_dim(fn_emb, mp->templates[t], fdim);
                anc_cnt++;
            }
        }
        if (anc_cnt == 0u || (anc_sum / (int32_t)anc_cnt) < 19661 /* 0.60 Q15 */) return;
    }

    /* Novelty gate: skip if already >= 0.82 to any existing anchor or learned sample */
    int32_t max_all_fn = z8_face_gallery_v2_score_person_backend(
        &ctx->gallery_v2, pidx, fn_emb, Z8_FACE_TAG_BACKEND_FACENP, (int32_t *)0
    );
    if (max_all_fn > 26870 /* 0.82 Q15 */) return;

    uint32_t np = ctx->gallery_v2.person_count;
    if (np > Z8_ENROLL_MAX_UI_PERSONS) np = Z8_ENROLL_MAX_UI_PERSONS;
    for (uint32_t op = 0u; op < np; ++op) {
        if (op == pidx || !ctx->gallery_v2.persons[op].enabled) continue;
        int32_t os = z8_face_gallery_v2_score_anchor_only(
            &ctx->gallery_v2, op, fn_emb, Z8_FACE_TAG_BACKEND_FACENP, (int32_t *)0, (int *)0
        );
        if (os > (fn_anc - 4260 /* 0.13 Q15 */)) return;
    }

    /* Hardware + visual anti-occlusion check (never learn occluded/glanced faces!) */
    z8_nv12_frame_t roi_frame;
    roi_frame.y_plane   = slot->y_buf;
    roi_frame.uv_plane  = slot->uv_buf;
    roi_frame.width     = slot->roi_w;
    roi_frame.height    = slot->roi_h;
    roi_frame.y_stride  = slot->roi_w;
    roi_frame.uv_stride = slot->roi_w;

    int8_t *l5_in  = ctx->a1a_ws;
    int8_t *l5_scr = ctx->a1a_ws + Z8_LAND5_INPUT_BYTES;
    z8_land5_roi_t l5_box;
    int32_t lm_q12[10], lm_q8[10];
    if (z8_nv12_crop_land5_roi_48x48_rgb0(
            &roi_frame, slot->local_req.x0, slot->local_req.y0,
            slot->local_req.x1, slot->local_req.y1, 307, &l5_box, l5_in) != 0 ||
        z8_land5_infer_neon(land5_mdl, l5_in, l5_scr, Z8_LAND5_SCRATCH_BYTES, lm_q12) != 0) {
        return;
    }
    z8_land5_roi_q12_to_frame_q8(&l5_box, lm_q12, lm_q8);

    uint8_t flip_err = 255u, eye_min = 0u, eye_near = 0u, mouth_min = 0u, vis_occl = 1u;
    int32_t sym_q12[10];
    if (!fp_eval_vis_occlusion(land5_mdl, &roi_frame, l5_in, l5_scr, &l5_box, lm_q12, lm_q8,
                               sym_q12, &flip_err, &eye_min, &eye_near, &mouth_min, &vis_occl)) {
        return;
    }
    z8_land5_roi_q12_to_frame_q8(&l5_box, sym_q12, lm_q8);
    uint8_t hw_occl = 0u, hw_unst = 0u, hw_eyes = 0u, hw_align = 1u;
    if (fp_eval_hw_face_quality(db, coord_cfg, best_gid, 1, lm_q8,
                                slot->roi_rx0, slot->roi_ry0, slot->roi_step, fw,
                                &hw_occl, &hw_unst, &hw_eyes, &hw_align)) {
        if (hw_occl || hw_unst || hw_eyes < 1u || !hw_align) return;
    }
    uint8_t near_eye_al = (eye_near > 0u) ? eye_near : eye_min;
    if (vis_occl || flip_err > 64u || near_eye_al < 4u ||
        mouth_min < 4u) {
        return;
    }

    /* Slot-0 frontal-anchor A1a dual verification (>= 0.44, margin >= 0.12 vs every other VIP!) */
    int8_t a1a_emb[128];
    fp_zero_bytes(a1a_emb + 64u, 64u);
    if (z8_a1a_align_and_infer_nv12(
            land5_mdl, a1a_mdl, &roi_frame,
            slot->local_req.x0, slot->local_req.y0,
            slot->local_req.x1, slot->local_req.y1,
            1, ctx->a1a_ws, sizeof(ctx->a1a_ws), a1a_emb, NULL) != 0) {
        return;
    }
    /* r131 Anti-Poisoning Gate #2b: Slot-0 frontal-anchor A1a dual verification (>= 0.58, margin >= 0.12) */
    int used_leg_a1a = 0;
    int32_t a1a_anc = z8_face_gallery_v2_score_slot0_anchor(
        &ctx->gallery_v2, pidx, a1a_emb, Z8_FACE_TAG_BACKEND_A1A, &used_leg_a1a
    );
    if (used_leg_a1a || a1a_anc < 19005 /* 0.58 Q15 */) return;
    for (uint32_t op = 0u; op < np; ++op) {
        if (op == pidx || !ctx->gallery_v2.persons[op].enabled) continue;
        int32_t os = z8_face_gallery_v2_score_anchor_only(
            &ctx->gallery_v2, op, a1a_emb, Z8_FACE_TAG_BACKEND_A1A, (int32_t *)0, (int *)0
        );
        if (os > (a1a_anc - 3932 /* 0.12 Q15 */)) return;
    }

    /* All 9 safety invariants passed -> upsert ONLY into shadow adaptive bank persons[8+pidx]! */
    Z8FaceVault *v = z8_face_vault_get(1);
    const z8_fp_roi_slot_t *photo = slot;
    uint16_t *thumb = (uint16_t *)(void *)ctx->crop_buf_16k;
    if (!v || v->hdr.magic!=Z8_FACE_VAULT_MAGIC ||
        z8_face_vault_ctrl()->magic!=Z8_FACE_VAULT_CTRL_MAGIC ||
        photo->tear_flag || photo->roi_w<8 || photo->roi_h<8 ||
        photo->roi_w>Z8_FP_ROI_MAX_DIM || photo->roi_h>Z8_FP_ROI_MAX_DIM ||
        !z8_face_vault_pack_rgb565_from_nv12(photo->y_buf,photo->uv_buf,photo->roi_w,photo->roi_h,
            photo->local_req.x0,photo->local_req.y0,photo->local_req.x1,photo->local_req.y1,thumb)) {
        return;
    }
    if (!ui->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON] || gyro_st!=3u ||
        !fp_af_target_focused(best_gid) || w_read_gyro_state()!=3u || !hw_eyes || !hw_align || hw_unst || hw_occl) return;
    int ring_ret = en_adaptive_slot(&ctx->gallery_v2,v,pidx,fn_emb,a1a_emb,sharp,hw_eyes);
    if (ring_ret > 0) {
        uint32_t ring = (uint32_t)(ring_ret - 1) & 3u;
        /* Record real 64x64 color thumbnail + rich quality metadata into Z8FaceVault slot 4..7! */
        {
            {
                Z8FaceSampleMeta sm;
                fp_zero_bytes(&sm, sizeof(sm));
                sm.valid          = 1u;
                sm.source         = Z8_FSRC_AUTO_LEARN;
                sm.focus_flags    = (uint8_t)(Z8_FSF_LAND5_OK | Z8_FSF_OCCL_PASS |
                                              Z8_FSF_HAS_FACENP | Z8_FSF_HAS_A1A |
                                              (hw_eyes >= 1u ? Z8_FSF_HW_EYE_LOCK : 0u) |
                                              (hw_eyes >= 2u ? Z8_FSF_BOTH_EYES : 0u));
                sm.sharpness      = (uint16_t)(sharp > 999u ? 999u : sharp);
                sm.face_px        = (uint16_t)(fw > 0 ? fw : 0);
                int32_t edx_al = lm_q8[2] - lm_q8[0];
                if (edx_al < 0) edx_al = -edx_al;
                int32_t yaw_q8_al = (edx_al >= 512)
                                  ? (int32_t)(((int64_t)(lm_q8[4] - ((lm_q8[0] + lm_q8[2]) >> 1)) * 256LL) / edx_al)
                                  : 0;
                sm.yaw_deg        = (int16_t)((yaw_q8_al * 55) >> 8);
                sm.anchor_sim_q15 = (int16_t)fn_anc;
                sm.hw_eye_cnt     = hw_eyes;
                sm.flip_err_q8    = flip_err;
                sm.eye_std_min    = eye_min;
                (void)z8_face_vault_record_sample(v, pidx, Z8_FACE_VAULT_CORE_SLOTS + ring, &sm, thumb);
            }
        }
        ctx->learn_last_update_us[pidx] = now;
        ctx->learn_streak_cnt           = 0u;
        ctx->learn_save_pending         = 1u;
        ctx->learn_last_save_us         = now;
        __atomic_fetch_add(&ui->enroll_reserved[Z8_AI_UI_RES_LEARN_UPDATES], 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&ui->fp_gallery_dirty_gen, 1u, __ATOMIC_RELEASE);
        fp_sync_person_mirror(ctx, ui, hub);
        /* r110: Immediately queue background CPU2 save (30 s per-person cooldown already bounds write rate!) */
#if !defined(Z8_FACEPRIO_HOST_TEST)
        __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask,
                          Z8_NF_SAVE_FACEGAL | Z8_NF_SAVE_FACEVAULT, __ATOMIC_RELEASE);
#endif
    }
}

/* ============================================================================
 * 7. On-Camera Direct Face Enrollment Engine (CPU1 prio-30, Multi-Frame Sharpness
 *    Burst + Dual-Backend FACENP_V2 & A1a Extraction + Duplicate Guard)
 * ============================================================================ */

static FP_ENROLL_SECTION void fp_enroll_copy_roi_slot(z8_fp_roi_slot_t *dst, const z8_fp_roi_slot_t *src) {
    uint32_t *d = (uint32_t *)dst;
    const uint32_t *s = (const uint32_t *)src;
    uint32_t nw = (uint32_t)(sizeof(z8_fp_roi_slot_t) / 4u);
    for (uint32_t i = 0u; i < nw; ++i) d[i] = s[i];
}

/* 0 = winner (rois[5]), 1..2 = independent secondary views. */
static FP_R131_FV_SEC void en_offer(z8_fp_worker_ctx_t *ctx,
    const z8_fp_roi_slot_t *src, int better, uint32_t sharp, uint32_t seq,
    uint32_t frame, uint8_t rot) {
    __typeof__(ctx->blend) *b = &ctx->blend;
    if (src->tear_flag || src->group_id < 0 || !frame || !seq || (seq & 1u) || !sharp) {
        if (better) b->used = 0;
        return;
    }
    if (!b->used || b->gid != src->group_id || b->rotation != rot) {
        if (!better) return;
        b->gid = src->group_id;
        b->rotation = rot;
        b->used = 1;
    } else {
        for (unsigned j=0; j<b->used; ++j) {
            if (b->tap[j]==seq || b->frame[j]==frame) {
                if (!better) return;
                b->used=1;
                goto winner;
            }
        }
        unsigned j=b->used;
        if (j>=3) j=b->sharp[1] < b->sharp[2] ? 1u : 2u;
        unsigned quality=better ? b->sharp[0] : sharp;
        if (b->used<3 || quality>b->sharp[j]) {
            if (b->used<3) ++b->used;
            b->tap[j]=better ? b->tap[0] : seq;
            b->frame[j]=better ? b->frame[0] : frame;
            b->sharp[j]=quality;
#if defined(Z8_ENROLL_DETAIL)
            ctx->detail_lm[j]=ctx->detail_lm[better ? 0 : 3];
#endif
            fp_enroll_copy_roi_slot(&b->roi[j-1], better ? &ctx->rois[5] : src);
        }
        if (!better) return;
    }
winner:
    b->tap[0]=seq; b->frame[0]=frame; b->sharp[0]=sharp;
}

static FP_R131_FV_SEC int en_agree(const int8_t *x,const int8_t *y,const int8_t *z,unsigned dim) {
    /* All pairs must agree. Empirical tuning still needs held-out people. */
    return fp_cosine_q7_to_q15_dim(x,y,dim)>=21299 &&
           fp_cosine_q7_to_q15_dim(x,z,dim)>=21299 &&
           fp_cosine_q7_to_q15_dim(y,z,dim)>=21299;
}

static FP_R131_FV_SEC void en_blend_vec(int8_t *x,const int8_t *y,const int8_t *z,unsigned n) {
    /* The gallery uses dot/(127*127), so restore Q7 norm after averaging. */
    uint32_t norm2=0;
    for (unsigned j=0;j<n;++j) {
        int v=2*x[j]+y[j]+z[j];
        norm2+=(uint32_t)(v*v);
    }
    int norm=(int)fp_isqrt_u32(norm2);
    if (!norm) return;
    for (unsigned j=0;j<n;++j) {
        int v=(2*x[j]+y[j]+z[j])*127;
        int q=(v+(v>=0 ? norm/2 : -norm/2))/norm;
        x[j]=(int8_t)(q>127 ? 127 : q < -127 ? -127 : q);
    }
}

static FP_R131_FV_SEC int en_store_or_fuse(z8_fp_worker_ctx_t *ctx) {
    __typeof__(ctx->blend) *b=&ctx->blend;
    unsigned i=b->next;
    if (b->used!=3) return 0;
    if (i<2) {
        b->valid[i]=ctx->enroll_pend_mask;
        b->dim[i]=ctx->enroll_pend_fn_dim;
        fp_pack128(b->fn[i],ctx->enroll_pend_fn,ctx->enroll_pend_fn_hi);
        for (unsigned d=0;d<64;d++) b->a1[i][d]=ctx->enroll_pend_a1a[d];
        ctx->enroll_pend_mask=0;
        ++b->next;
        return 1; /* Run at most one backend pair in this worker tick. */
    }
    b->used=0;
    if (i!=2 || ctx->enroll_pend_mask!=3 || b->valid[0]!=3 || b->valid[1]!=3) return 0;
    unsigned n=ctx->enroll_pend_fn_dim;
    if ((n!=64 && n!=128) || b->dim[0]!=n || b->dim[1]!=n) return 0;
    int8_t fn[128];
    fp_pack128(fn,ctx->enroll_pend_fn,ctx->enroll_pend_fn_hi);
    if (!en_agree(fn,b->fn[0],b->fn[1],n) ||
        !en_agree(ctx->enroll_pend_a1a,b->a1[0],b->a1[1],64)) return 0;
    en_blend_vec(fn,b->fn[0],b->fn[1],n);
    for (unsigned d=0;d<64;++d) {
        ctx->enroll_pend_fn[d]=fn[d];
        ctx->enroll_pend_fn_hi[d]=(n==128)?fn[64+d]:0;
    }
    en_blend_vec(ctx->enroll_pend_a1a,b->a1[0],b->a1[1],64);
    return 0;
}

/* Dual ranking only against manual templates. Never merge via learned data.
 * -1 means new, -2 means ambiguous or unverifiable; >=0 requires explicit OK. */
static FP_R131_FV_SEC int en_rank(const Z8FaceGalleryV2 *g,const int8_t *query,uint8_t tag,
                                int32_t *top) {
    int best=-1, runner=-32768;
    *top=-32768;
    for (unsigned i=0; i<g->person_count && i<Z8_ENROLL_MAX_UI_PERSONS; ++i) {
        int legacy=0;
        int score=z8_face_gallery_v2_score_anchor_only(g,i,query,tag,0,&legacy);
        if (legacy) continue;
        if (score>*top) {runner=*top; *top=score; best=(int)i;}
        else if (score>runner) runner=score;
    }
    if (*top<18022) return -1;
    if (*top-runner<2621) return -2;
    return best;
}

static FP_R131_FV_SEC int en_duplicate(z8_fp_worker_ctx_t *ctx,int32_t *sim) {
    int8_t fn[128],a1[128],legacy[128];
    Z8FaceGalleryV2 *g=&ctx->gallery_v2;
    if (!ctx->gal_v2_loaded || g->magic!=Z8_FACE_GALLERY_V2_MAGIC ||
        g->person_count>Z8_ENROLL_MAX_UI_PERSONS) return -2;
    fp_pack128(fn,ctx->enroll_pend_fn,ctx->enroll_pend_fn_hi);
    fp_pack128(a1,ctx->enroll_pend_a1a,0);
    fp_pack128(legacy,ctx->enroll_pend_r3,0);
    int f=!!(ctx->enroll_pend_mask & 1u) && (ctx->enroll_pend_fn_dim==g->embed_dim);
    int a=!!(ctx->enroll_pend_mask & 2u);
    int32_t sf=-32768,sa=-32768;
    int pf=f?en_rank(g,fn,Z8_FACE_TAG_BACKEND_FACENP,&sf):-1;
    int pa=a?en_rank(g,a1,Z8_FACE_TAG_BACKEND_A1A,&sa):-1;
#if !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
    {
        /* P0UX.c1.reserved[2..3] @ 0x0A1171F678..0x0A1171F67F */
        volatile uint32_t *um_r2 = (volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171F678);
        um_r2[0] = ((uint32_t)(pf + 2) & 0xFFu) | (((uint32_t)(pa + 2) & 0xFFu) << 8u);
        um_r2[1] = ((uint32_t)(uint16_t)(int16_t)sf) | (((uint32_t)(uint16_t)(int16_t)sa) << 16u);
    }
#endif
    if (pf==-2 || pa==-2 || (pf>=0 && pa>=0 && pf!=pa)) return -2;
    if (pf<0 && pa<0) {
        if ((ctx->enroll_pend_mask & 4u) && en_rank(g,legacy,0,sim)!=-1) return -2;
        return -1;
    }
    int p=pf>=0 ? pf : pa;
    if (pf<0 || pa<0) return -2;
    *sim=sf<sa ? sf : sa;
    return p;
}

/* Guard both direct replacement and a confirmed duplicate, at the write boundary.
 * A frontal score cannot fall back to a side pose or an adaptive shadow. */
static FP_R131_FV_SEC int en_allow_front(const Z8FaceGalleryV2 *g, unsigned p,
    const int8_t *fn, const int8_t *a1) {
    if (p>=g->person_count || p>=Z8_ENROLL_MAX_UI_PERSONS ||
        g->magic!=Z8_FACE_GALLERY_V2_MAGIC || (g->embed_dim!=64 && g->embed_dim!=128)) return 0;
    const z8_face_person_v2_t *person=&g->persons[p];
    if (!person->enabled || person->template_count>Z8_FACE_V2_MAX_TEMPLATES) return 0;
    unsigned verified=0;
    for (unsigned i=0;i<person->template_count;++i) {
        unsigned tag=person->pose_tags[i];
        if ((tag&3u)!=0) continue;
        int is_fn=(tag&0xc0u)==Z8_FACE_TAG_BACKEND_FACENP;
        if (!is_fn && (tag&0xc0u)!=Z8_FACE_TAG_BACKEND_A1A) return 0;
        const int8_t *v=is_fn?fn:a1;
        if (!v) return 0;
        int score=(int)fp_cosine_q7_to_q15_dim(
            v, person->templates[i], is_fn ? (uint32_t)g->embed_dim : (uint32_t)Z8_FACE_EMBED_DIM
        );
        if (score<18022) return 0;
        for (unsigned other=0;other<g->person_count && other<Z8_ENROLL_MAX_UI_PERSONS;other++) {
            if (other==p) continue;
            int legacy=0;
            int peer=z8_face_gallery_v2_score_anchor_only(g,other,v,(uint8_t)(tag & 0xc0u),0,&legacy);
            if (!legacy && peer>score-2621) return 0;
        }
        ++verified;
    }
    return verified!=0;
}
static FP_ENROLL_SECTION void fp_enroll_sync_thresholds(
    volatile z8_faceprio_state_t *st,
    volatile Z8AiUiState         *ui
) {
    uint32_t sens = ui ? __atomic_load_n(&ui->fp_sensitivity, __ATOMIC_ACQUIRE) : Z8_FP_SENS_STANDARD;
    int32_t th = 15073, mg = 2621; /* Standard 0.46 / 0.08 */
    if (sens == Z8_FP_SENS_LOOSE) {
        th = 13107; mg = 1966;     /* Loose    0.40 / 0.06 */
    } else if (sens == Z8_FP_SENS_STRICT) {
        th = 17695; mg = 3277;     /* Strict   0.54 / 0.10 */
    }
    st->sim_thresh_q15 = th;
    st->margin_q15     = mg;
    if (st->confirm_frames < 1u || st->confirm_frames > 10u) {
        st->confirm_frames = Z8_FP_DEFAULT_CONFIRM_FRAMES;
    }
    if (st->hold_frames < 5u || st->hold_frames > 45u) {
        st->hold_frames = Z8_FP_DEFAULT_HOLD_FRAMES;
    }
    st->reserved[Z8_FP_RES_EFF_THRESH_Q15] = (uint32_t)th;
}

static FP_ENROLL_SECTION int fp_enroll_commit_pending(
    z8_fp_worker_ctx_t           *ctx,
    volatile z8_faceprio_state_t *st,
    volatile Z8AiUiState         *ui,
    int32_t                       target_slot
) {
    if (!ctx || !st || !ui || ctx->enroll_pend_mask == 0u) return 0;
    if (!ctx->gal_v2_loaded || ctx->gallery_v2.magic!=Z8_FACE_GALLERY_V2_MAGIC ||
        (target_slot>=0 && (uint32_t)target_slot>=ctx->gallery_v2.person_count)) {
        ui->enroll_last_err=Z8_ENROLL_ERR_ID_MISMATCH;
        return 0;
    }
    Z8FaceVault *v = z8_face_vault_get(1);
    const z8_fp_roi_slot_t *photo = &ctx->rois[5];
    uint16_t *thumb = (uint16_t *)(void *)ctx->crop_buf_16k;
    if (!v || v->hdr.magic!=Z8_FACE_VAULT_MAGIC ||
        z8_face_vault_ctrl()->magic!=Z8_FACE_VAULT_CTRL_MAGIC ||
        photo->tear_flag || photo->roi_w<8 || photo->roi_h<8 ||
        photo->roi_w>Z8_FP_ROI_MAX_DIM || photo->roi_h>Z8_FP_ROI_MAX_DIM ||
        !z8_face_vault_pack_rgb565_from_nv12(photo->y_buf,photo->uv_buf,photo->roi_w,photo->roi_h,
            photo->local_req.x0,photo->local_req.y0,photo->local_req.x1,photo->local_req.y1,thumb)) {
        ui->enroll_last_err=Z8_ENROLL_ERR_SAVE; return 0;
    }
    if (ctx->gallery_v2.person_count==0 && (ctx->enroll_pend_mask&1u))
        ctx->gallery_v2.embed_dim=ctx->enroll_pend_fn_dim;
    uint32_t slot = (target_slot >= 0) ? (uint32_t)target_slot : ctx->gallery_v2.person_count;
    if (slot >= Z8_ENROLL_MAX_UI_PERSONS) {
        ui->enroll_last_err = Z8_ENROLL_ERR_FULL;
        return 0;
    }

    uint8_t pose_slot  = (uint8_t)(ui->enroll_pose_idx & 0x03u);
    uint8_t is_frontal = (pose_slot == 0u || ctx->enroll_cap_source == Z8_FSRC_FRONT) ? 1u : 0u;
    uint8_t pose_tag   = (uint8_t)(pose_slot | (is_frontal ? Z8_FACE_TAG_FRONTAL_BIT : 0u));
    int8_t fn128[128], a1a128[128];
    fp_463_tail_t *t = &ctx->t463;
    int fn_dim_ok = (ctx->gal_v2_loaded != 0u &&
                     (uint32_t)ctx->enroll_pend_fn_dim == ctx->gallery_v2.embed_dim);
    int use_fn  = ((ctx->enroll_pend_mask & 1u) != 0u && fn_dim_ok && t->facenp_pcs_bad == 0u);
    int use_a1a = ((ctx->enroll_pend_mask & 2u) != 0u);
    fp_pack128(fn128,  use_fn ? ctx->enroll_pend_fn : ctx->enroll_pend_r3, use_fn ? ctx->enroll_pend_fn_hi : (const int8_t *)0);
    fp_pack128(a1a128, ctx->enroll_pend_a1a, (const int8_t *)0);
    const int8_t *e_fn  = use_fn ? fn128 : (const int8_t *)0;
    const int8_t *e_a1a = use_a1a ? a1a128 : (const int8_t *)0;
    const int8_t *e_r3  = (!use_fn && !use_a1a && (ctx->enroll_pend_mask & 4u)) ? fn128 : (const int8_t *)0;

    if (target_slot>=0 && !pose_slot &&
        !en_allow_front(&ctx->gallery_v2,slot,e_fn,e_a1a)) {
        ui->enroll_last_err=Z8_ENROLL_ERR_ID_MISMATCH;
        return 0;
    }
    if (!z8_face_gallery_v2_upsert_dual(&ctx->gallery_v2, slot, e_fn, e_a1a, e_r3, pose_tag)) {
        ui->enroll_last_err = Z8_ENROLL_ERR_EXTRACT;
        return 0;
    }

    /* Composite model-bundle fingerprint stamp (FACENP + A1A + LAND5, zero ABI/CRC break!) */
    if ((use_fn && t->facenp_pcs_bad == 0u && t->facenp_fp != 0u) ||
        (use_a1a && t->a1a_fp != 0u) || t->land5_fp != 0u) {
        z8_face_gallery_v2_stamp_bundle(
            &ctx->gallery_v2,
            (uint32_t)slot,
            (use_fn && t->facenp_pcs_bad == 0u) ? t->facenp_fp : 0u,
            use_a1a ? t->a1a_fp : 0u,
            t->land5_fp
        );
        z8_face_gallery_v2_seal_crc(&ctx->gallery_v2);
    }
    fp_cand_cache_clear(t);
    fp_audit_gallery_facenp_trust(t, &ctx->gallery_v2, ctx->gal_v2_loaded, 1);

    /* Record real 64x64 color thumbnail + focus/sharpness/yaw/engine metadata into Z8FaceVault! */
    {
        {
            {
                Z8FaceSampleMeta sm;
                fp_zero_bytes(&sm, sizeof(sm));
                sm.valid          = 1u;
                sm.source         = (uint8_t)((ctx->enroll_cap_source <= Z8_FSRC_EXTRA)
                                              ? ctx->enroll_cap_source : pose_slot);
                sm.focus_flags    = (uint8_t)(ctx->enroll_cap_flags |
                                              (e_fn  ? Z8_FSF_HAS_FACENP : 0u) |
                                              (e_a1a ? Z8_FSF_HAS_A1A    : 0u) |
                                              (e_r3  ? Z8_FSF_HAS_LEGACY : 0u));
                sm.sharpness      = (uint16_t)(ctx->enroll_best_sharp > 999u ? 999u : ctx->enroll_best_sharp);
                sm.face_px        = ctx->enroll_cap_face_px;
                sm.yaw_deg        = ctx->enroll_cap_yaw_deg;
                sm.anchor_sim_q15 = (pose_slot == 0u && ui->enroll_angles_done == 0u &&
                                     ctx->enroll_cap_anc_sim_q15 == 0)
                                  ? 32767 : ctx->enroll_cap_anc_sim_q15;
                sm.hw_eye_cnt     = ctx->enroll_cap_hw_eyes;
                sm.flip_err_q8    = ctx->enroll_cap_flip_err;
                sm.eye_std_min    = ctx->enroll_cap_eye_std;
                (void)z8_face_vault_record_sample(v, slot, (uint32_t)pose_slot, &sm, thumb);
            }
        }
    }

    z8_face_gallery_t *gal = w_fp_gallery();
    if (gal) {
        (void)z8_face_gallery_v2_to_v1(&ctx->gallery_v2, gal);
    }
    st->gallery_persons = ctx->gallery_v2.person_count;
    st->reserved[Z8_FP_RES_ASSET_FLAGS] |= Z8_FP_ASSET_GAL_OK;

    /* r104: Preserve Agent 1's rule — NEVER silently overwrite st->mode or save FACECFG!
     * Post-4/4 Bug #2b fix: ALWAYS sync thresholds, hysteresis & clear stale reid_out so if
     * user has REID enabled (or enables it), recognition fires immediately on Frame 1! */
    fp_enroll_sync_thresholds(st, ui);
    fp_clear_vip_promo_state(st, ui);
    ctx->reid_miss_streak = 0u;
    ctx->prev_gid_count   = 0u;

    fp_sync_person_mirror(ctx, ui, fp_ai_hub());
    ui->enroll_target_person = (int32_t)slot;
    ui->enroll_angles_done++;
    ui->enroll_pose_idx = (ui->enroll_pose_idx + 1u) & 3u;
    ui->enroll_total_saved++;
    ui->enroll_dup_person = -1;
    ui->enroll_dup_confirm = 0u;
    ui->enroll_last_err = Z8_ENROLL_ERR_OK;
    ctx->enroll_pend_mask = 0u;

    __atomic_fetch_add(&ui->fp_gallery_dirty_gen, 1u, __ATOMIC_RELEASE);
#if !defined(Z8_FACEPRIO_HOST_TEST)
    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask,
                      Z8_NF_SAVE_FACEGAL | Z8_NF_SAVE_FACEVAULT, __ATOMIC_RELEASE);
#endif
    return 1;
}

/* ============================================================================
 * 7b. r124 Enrollment Helpers (Balanced across .face_vault.enroll, .hil_ctrl.r124.fp,
 *     and .ai_ext.r124.fp: 0 B .ai_core growth, 0 FP, 0 SIMD, 0 LL/SC, 0 ROM globals!)
 * ============================================================================ */

static FP_ENROLL_SECTION int fp_enroll_copy_face_roi_locked(
    const z8_l0_tap_slot_t   *tap,
    const z8_face_crop_req_t *full_req,
    int                       use_96px,
    uint64_t                  lock_t0,
    int                      *budget_aborted_out,
    z8_fp_roi_slot_t         *out_slot
) {
    return fp_copy_face_roi_nv12_locked_max(
        tap, full_req, use_96px ? (int32_t)Z8_FP_ROI_MAX_DIM : 48,
        lock_t0, budget_aborted_out, out_slot
    );
}

/* r124 Pure-Integer 48x48x4 RGB0 Rotator for ±90° Portrait LAND5 Inference (LAND5MDL.BIN is ±24° trained!) */
static FP_R124_HIL_FP_SEC void fp_enroll_rot48_rgb0(
    const int8_t *src,
    int8_t       *dst,
    uint8_t       rot_mode
) {
    const uint32_t *s = (const uint32_t *)(const void *)src;
    uint32_t       *d = (uint32_t *)(void *)dst;
    for (uint32_t v = 0u; v < Z8_LAND5_INPUT_H; ++v) {
        uint32_t *drow = d + v * Z8_LAND5_INPUT_W;
        for (uint32_t u = 0u; u < Z8_LAND5_INPUT_W; ++u) {
            uint32_t sx = u, sy = v;
            if (rot_mode == 1u) {        /* CW90 to upright: (sx, sy) = (v, 47 - u) */
                sx = v;
                sy = (Z8_LAND5_INPUT_H - 1u) - u;
            } else if (rot_mode == 2u) { /* CCW90 to upright: (sx, sy) = (47 - v, u) */
                sx = (Z8_LAND5_INPUT_W - 1u) - v;
                sy = u;
            }
            drow[u] = s[sy * Z8_LAND5_INPUT_W + sx];
        }
    }
}

/* Run upright LAND5 + in-place H-flip mirror average for one rot_mode (0/1/2) -> upright sym_up_q12 + flip_err */
static FP_R124_HIL_FP_SEC int fp_enroll_land5_flip_upright(
    const z8_land5_model_t *land5_mdl,
    const int8_t           *l5_raw,
    int8_t                 *l5_work,
    int8_t                 *l5_scr,
    uint8_t                 rot_mode,
    int32_t                 out_sym_up_q12[10],
    uint8_t                *out_flip_err,
    uint8_t                *out_vis_occl,
    int                    *out_upright_ok
) {
    fp_enroll_rot48_rgb0(l5_raw, l5_work, rot_mode);
    int32_t lm_up[10];
    if (z8_land5_infer_neon(land5_mdl, l5_work, l5_scr, Z8_LAND5_SCRATCH_BYTES, lm_up) != 0) {
        return 0;
    }
    uint32_t *px = (uint32_t *)(void *)l5_work;
    for (uint32_t y = 0u; y < Z8_LAND5_INPUT_H; ++y) {
        uint32_t *row = px + y * Z8_LAND5_INPUT_W;
        for (uint32_t x = 0u; x < (Z8_LAND5_INPUT_W >> 1); ++x) {
            uint32_t tmp = row[x];
            row[x] = row[Z8_LAND5_INPUT_W - 1u - x];
            row[Z8_LAND5_INPUT_W - 1u - x] = tmp;
        }
    }
    int32_t lm_fl[10];
    if (z8_land5_infer_neon(land5_mdl, l5_work, l5_scr, Z8_LAND5_SCRATCH_BYTES, lm_fl) != 0) {
        return 0;
    }
    int32_t sum_l1 = 0;
    for (uint32_t k = 0u; k < 5u; ++k) {
        uint32_t mk = (k == 0u) ? 1u : (k == 1u) ? 0u : (k == 2u) ? 2u : (k == 3u) ? 4u : 3u;
        int32_t fx = 4096 - lm_fl[2u * mk];
        int32_t fy = lm_fl[2u * mk + 1u];
        out_sym_up_q12[2u * k]      = (lm_up[2u * k] + fx) >> 1;
        out_sym_up_q12[2u * k + 1u] = (lm_up[2u * k + 1u] + fy) >> 1;
        int32_t dx = lm_up[2u * k] - fx;      if (dx < 0) dx = -dx;
        int32_t dy = lm_up[2u * k + 1u] - fy; if (dy < 0) dy = -dy;
        sum_l1 += dx + dy;
    }
    int32_t ex  = out_sym_up_q12[2] - out_sym_up_q12[0];
    int32_t aex = (ex < 0) ? -ex : ex;
    int32_t aey = out_sym_up_q12[3] - out_sym_up_q12[1]; if (aey < 0) aey = -aey;
    int32_t iod = (aex >= aey) ? (aex + (aey >> 1)) : (aey + (aex >> 1));
    int32_t emy = (out_sym_up_q12[1] + out_sym_up_q12[3]) >> 1;
    int32_t mmy = (out_sym_up_q12[7] + out_sym_up_q12[9]) >> 1;
    int32_t em_v12 = mmy - emy; if (em_v12 < 0) em_v12 = -em_v12;
    /* 4.63 P1: Yaw-invariant denominator so foreshortened side-profile IOD doesn't inflate flip_err */
    int32_t scale12 = (em_v12 * 3) >> 2;
    if (iod > scale12) scale12 = iod;
    uint8_t fe  = 255u;
    uint8_t vo  = 0u;
    if (scale12 < 128) {
        vo = 1u;
    } else {
        int32_t err_q8 = (int32_t)((((int64_t)(sum_l1 / 5)) << 8) / (int64_t)scale12);
        if (err_q8 < 0) err_q8 = 0;
        if (err_q8 > 255) err_q8 = 255;
        fe = (uint8_t)err_q8;
    }
    int32_t eny = out_sym_up_q12[5] - emy;
    if (out_flip_err)   *out_flip_err   = fe;
    if (out_vis_occl)   *out_vis_occl   = vo;
    if (out_upright_ok) *out_upright_ok = (!vo && ex >= 256 && aex >= aey && eny >= 64) ? 1 : 0;
    return 1;
}

/* Portrait-90°-aware LAND5 + flip-average + eye/mouth luminance evaluator (0° accuracy in ±90° vertical shooting!)
 * Uses Nikon SubjectDb crop_req.has_eyes when |reye_y-leye_y| > |reye_x-leye_x|, or fallback ±90° probe when
 * flip_err > 55, rotates output landmarks back to raw ROI space so eye-axis yaw/pitch & is_portrait_90 are exact! */
static FP_R124_HIL_FP_SEC int fp_enroll_run_land5_vis(
    const z8_land5_model_t   *land5_mdl,
    const z8_nv12_frame_t    *pfr,
    const z8_face_crop_req_t *req,
    int8_t                   *ws,
    int                       use_eye_axis,
    int32_t                   out_lm_q8[10],
    uint8_t                  *out_has_vis,
    uint8_t                  *out_flip_err,
    uint8_t                  *out_eye_std_min,
    uint8_t                  *out_eye_std_near,
    uint8_t                  *out_mouth_std_min,
    uint8_t                  *out_vis_occl,
    uint8_t                  *out_rot_mode
) {
    if (out_has_vis)  *out_has_vis  = 0u;
    if (out_rot_mode) *out_rot_mode = 0u;
    if (!land5_mdl || !pfr || !req || !ws || !out_lm_q8) return 0;

    int8_t *l5_raw  = ws;
    int8_t *l5_work = ws + Z8_LAND5_INPUT_BYTES;
    int8_t *l5_scr  = l5_work + Z8_LAND5_INPUT_BYTES;

    z8_land5_roi_t l5_box;
    if (z8_nv12_crop_land5_roi_48x48_rgb0(
            pfr, req->x0, req->y0, req->x1, req->y1, 307, &l5_box, l5_raw) != 0) {
        return 0;
    }

    uint8_t best_rot = 0u;
    int32_t best_sym[10];
    uint8_t best_fe = 255u, best_vo = 0u;
    int     best_ok = 0;

    int nikon_portrait = 0;
    if (use_eye_axis && req->has_eyes) {
        int32_t aex = req->reye_x - req->leye_x; if (aex < 0) aex = -aex;
        int32_t aey = req->reye_y - req->leye_y; if (aey < 0) aey = -aey;
        if (aey > aex) nikon_portrait = 1;
    }

    if (nikon_portrait) {
        int32_t emx = (req->leye_x + req->reye_x) >> 1;
        int32_t bcx = (req->x0 + req->x1) >> 1;
        uint8_t g1  = (emx <= bcx) ? 1u : 2u;
        uint8_t g2  = (g1 == 1u) ? 2u : 1u;
        if (!fp_enroll_land5_flip_upright(land5_mdl, l5_raw, l5_work, l5_scr, g1,
                                          best_sym, &best_fe, &best_vo, &best_ok)) {
            return 0;
        }
        best_rot = g1;
        if (!best_ok || best_fe > 48u) {
            int32_t alt_sym[10];
            uint8_t alt_fe = 255u, alt_vo = 0u;
            int     alt_ok = 0;
            if (fp_enroll_land5_flip_upright(land5_mdl, l5_raw, l5_work, l5_scr, g2,
                                             alt_sym, &alt_fe, &alt_vo, &alt_ok) &&
                alt_ok && (!best_ok || alt_fe < best_fe)) {
                for (uint32_t k = 0u; k < 10u; ++k) best_sym[k] = alt_sym[k];
                best_fe  = alt_fe;
                best_vo  = alt_vo;
                best_ok  = alt_ok;
                best_rot = g2;
            }
        }
    } else {
        if (!fp_enroll_land5_flip_upright(land5_mdl, l5_raw, l5_work, l5_scr, 0u,
                                          best_sym, &best_fe, &best_vo, &best_ok)) {
            return 0;
        }
        best_rot = 0u;
        /* Fallback ±90° probe when Nikon eyes unavailable & landscape flip_err > 55 (#15!) */
        if (use_eye_axis && !req->has_eyes && best_fe > 55u) {
            uint8_t base_fe = best_fe;
            for (uint8_t r = 1u; r <= 2u; ++r) {
                int32_t alt_sym[10];
                uint8_t alt_fe = 255u, alt_vo = 0u;
                int     alt_ok = 0;
                if (fp_enroll_land5_flip_upright(land5_mdl, l5_raw, l5_work, l5_scr, r,
                                                 alt_sym, &alt_fe, &alt_vo, &alt_ok) &&
                    alt_ok && alt_fe <= 56u && (uint32_t)alt_fe + 16u < (uint32_t)base_fe &&
                    alt_fe < best_fe) {
                    for (uint32_t k = 0u; k < 10u; ++k) best_sym[k] = alt_sym[k];
                    best_fe  = alt_fe;
                    best_vo  = alt_vo;
                    best_ok  = alt_ok;
                    best_rot = r;
                }
            }
        }
    }

    /* Map winning upright Q12 landmarks BACK into raw NV12 ROI Q12 space */
    int32_t raw_sym[10];
    for (uint32_t k = 0u; k < 5u; ++k) {
        int32_t u = best_sym[2u * k];
        int32_t v = best_sym[2u * k + 1u];
        if (best_rot == 1u) {        /* Inverse of CW90 (sx=v, sy=47-u) */
            raw_sym[2u * k]      = v;
            raw_sym[2u * k + 1u] = 4096 - u;
        } else if (best_rot == 2u) { /* Inverse of CCW90 (sx=47-v, sy=u) */
            raw_sym[2u * k]      = 4096 - v;
            raw_sym[2u * k + 1u] = u;
        } else {
            raw_sym[2u * k]      = u;
            raw_sym[2u * k + 1u] = v;
        }
    }
    z8_land5_roi_q12_to_frame_q8(&l5_box, raw_sym, out_lm_q8);
    fp_eval_eye_mouth_std(pfr, out_lm_q8, out_eye_std_min, out_eye_std_near, out_mouth_std_min);
    if (out_has_vis)  *out_has_vis  = 1u;
    if (out_flip_err) *out_flip_err = best_fe;
    if (out_vis_occl) *out_vis_occl = best_vo;
    if (out_rot_mode) *out_rot_mode = best_rot;
    return 1;
}

/* Rotate a <=96x96 NV12 ROI slot by CW90 (rot=1) or CCW90 (rot=2) into upright orientation
 * so FACENP_V2 / A1a Umeyama alignment & Z8FaceVault thumbnails work at 0°-equivalent accuracy! */
static FP_R124_HIL_FP_SEC int fp_enroll_rotate_nv12_slot(
    const z8_fp_roi_slot_t *src,
    z8_fp_roi_slot_t       *dst,
    uint8_t                 rot_mode
) {
    if (!src || !dst || (rot_mode != 1u && rot_mode != 2u)) return 0;
    uint32_t sw = src->roi_w;
    uint32_t sh = src->roi_h;
    if (sw < 4u || sh < 4u || sw > Z8_FP_ROI_MAX_DIM || sh > Z8_FP_ROI_MAX_DIM) return 0;
    uint32_t dw = sh;
    uint32_t dh = sw;
    for (uint32_t v = 0u; v < dh; ++v) {
        uint8_t *dy = dst->y_buf + v * dw;
        for (uint32_t u = 0u; u < dw; ++u) {
            uint32_t sx = (rot_mode == 1u) ? v : (sw - 1u - v);
            uint32_t sy = (rot_mode == 1u) ? (sh - 1u - u) : u;
            dy[u] = src->y_buf[sy * sw + sx];
        }
    }
    uint32_t suw = sw >> 1, suh = sh >> 1;
    uint32_t duw = dw >> 1, duh = dh >> 1;
    for (uint32_t v = 0u; v < duh; ++v) {
        uint8_t *duv = dst->uv_buf + v * dw;
        for (uint32_t u = 0u; u < duw; ++u) {
            uint32_t sx = (rot_mode == 1u) ? v : (suw - 1u - v);
            uint32_t sy = (rot_mode == 1u) ? (suh - 1u - u) : u;
            duv[u * 2u]      = src->uv_buf[sy * sw + sx * 2u];
            duv[u * 2u + 1u] = src->uv_buf[sy * sw + sx * 2u + 1u];
        }
    }
    dst->group_id  = src->group_id;
    dst->roi_w     = (uint16_t)dw;
    dst->roi_h     = (uint16_t)dh;
    dst->roi_rx0   = src->roi_rx0;
    dst->roi_ry0   = src->roi_ry0;
    dst->roi_step  = src->roi_step;
    dst->tear_flag = src->tear_flag;
    dst->rot_mode  = rot_mode;
    int32_t bx0 = src->local_req.x0, by0 = src->local_req.y0;
    int32_t bx1 = src->local_req.x1, by1 = src->local_req.y1;
    if (rot_mode == 1u) {
        dst->local_req.x0 = fp_clamp_i32((int32_t)sh - by1, 0, (int32_t)dw - 4);
        dst->local_req.x1 = fp_clamp_i32((int32_t)sh - by0, dst->local_req.x0 + 4, (int32_t)dw);
        dst->local_req.y0 = fp_clamp_i32(bx0, 0, (int32_t)dh - 4);
        dst->local_req.y1 = fp_clamp_i32(bx1, dst->local_req.y0 + 4, (int32_t)dh);
    } else {
        dst->local_req.x0 = fp_clamp_i32(by0, 0, (int32_t)dw - 4);
        dst->local_req.x1 = fp_clamp_i32(by1, dst->local_req.x0 + 4, (int32_t)dw);
        dst->local_req.y0 = fp_clamp_i32((int32_t)sw - bx1, 0, (int32_t)dh - 4);
        dst->local_req.y1 = fp_clamp_i32((int32_t)sw - bx0, dst->local_req.y0 + 4, (int32_t)dh);
    }
    dst->local_req.has_eyes = 0;
    dst->local_req.leye_x = dst->local_req.leye_y = 0;
    dst->local_req.reye_x = dst->local_req.reye_y = 0;
    return 1;
}

static FP_R124_AIEXT_SEC void fp_enroll_reset_burst_counters(z8_fp_worker_ctx_t *ctx) {
    if (!ctx) return;
    ctx->enroll_burst_pose_fail       = 0u;
    ctx->enroll_burst_small_fail      = 0u;
    ctx->enroll_burst_blur_fail       = 0u;
    ctx->enroll_burst_occl_fail       = 0u;
    ctx->enroll_burst_id_fail         = 0u;
    ctx->enroll_burst_no_face         = 0u;
    ctx->enroll_burst_last_pose_coach = Z8_COACH_BURST_POSE;
}

static PBF_462 void fp_enroll_reset_session_lock(
    z8_fp_worker_ctx_t   *ctx,
    volatile Z8AiUiState *ui
) {
    if (ctx) {
        ctx->aim.count               = 0u;
        ctx->aim.miss_streak         = 0u;
        ctx->t463.aim_kin.valid      = 0u;
        ctx->af_focus_ok_us          = 0ULL;
        ctx->af_focus_gid            = -1;
        ctx->af_focus_miss_streak    = 0u;
        ctx->enroll_session_begin_us = 0u;
        ctx->enroll_lock_gid         = -1;
        ctx->enroll_lock_matched_ss  = -1;
        ctx->enroll_lock_cx          = 0;
        ctx->enroll_lock_cy          = 0;
        ctx->enroll_lock_w           = 0;
        ctx->enroll_lock_h           = 0;
        ctx->enroll_lock_active      = 0u;
        ctx->enroll_lock_user_picked = 0u;
        ctx->enroll_lock_miss_ticks  = 0u;
        ctx->enroll_step0_mask       = 0u;
        ctx->enroll_pose_valid       = 0u;
        ctx->enroll_pose_rot_mode    = 0u;
        ctx->enroll_cap_rot_mode     = 0u;
        fp_enroll_reset_burst_counters(ctx);
    }
    if (ui) {
        __atomic_store_n(&ui->af_reserved[Z8_AI_AF_RES_ENROLL_TARGET], 0u, __ATOMIC_RELEASE);
    }
}

static FP_R124_AIEXT_SEC void fp_enroll_read_ss_manual(
    int32_t *out_man_gid,
    int32_t *out_ss_gid,
    int     *out_is_man
) {
    int32_t ss_gid  = -1;
    int32_t man_gid = -1;
    int     is_man  = 0;
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    if (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_RUN_STATE == 2u) {
        ss_gid = *(const volatile int32_t *)(uintptr_t)Z8_DRAM_SS_SELECTED_GROUP_ID;
        uint8_t  man_act = *(const volatile uint8_t  *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_ACTIVE;
        uint32_t man_ovr = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_OVERRIDE_STATE;
        uint32_t man_rsn = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_REASON;
        if (man_act != 0u || (man_ovr == 2u && man_rsn == 2u)) {
            is_man  = 1;
            man_gid = *(const volatile int32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_LOCK_GROUP_ID;
            if (man_gid < 0) man_gid = ss_gid;
        }
    }
#else
    ss_gid = fp_read_ss_selected_gid();
    if (g_fp_host_ss_manual_active != 0u || g_fp_host_ss_manual_reason == 2u) {
        is_man  = 1;
        man_gid = (g_fp_host_ss_manual_gid >= 0) ? g_fp_host_ss_manual_gid : ss_gid;
    }
#endif
    if (out_man_gid) *out_man_gid = man_gid;
    if (out_ss_gid)  *out_ss_gid  = ss_gid;
    if (out_is_man)  *out_is_man  = is_man;
}

static FP_R124_AIEXT_SEC uint8_t fp_enroll_af_can_lr_select(const Z8EnrollSharedBlock *sh) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    /* r128: Always read live Nikon SettingDB DRAM directly on bare-metal ARM64 so mid-session
     * touchscreen i-menu / command-dial / USB AF-area switches reflect instantaneously! */
    (void)sh;
    if (w_read_photo_video_mode() == 0u) {
        uint32_t m  = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_AF_AREA_MODE_VA;
        uint32_t sd = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_SUBJ_DETECT_VA;
        int area_ok = z8_setdb_af_area_is_valid(m) &&
                      !z8_setdb_af_area_is_point_only(m) &&
                      (m != Z8_SETDB_AF_AREA_3D);
        int subj_ok = (sd == 1u || sd == 2u); /* Auto or People */
        return (area_ok && subj_ok) ? Z8_AF_SEL_CAP_AUTO_LR : Z8_AF_SEL_CAP_NO_LR;
    }
    return Z8_AF_SEL_CAP_NO_LR;
#else
    if (sh) {
        uint32_t info = __atomic_load_n(&sh->af_area_info, __ATOMIC_ACQUIRE);
        if ((info & Z8_AF_AREA_INFO_VALID_BIT) != 0u) {
            return ((info & Z8_AF_AREA_INFO_LR_AVAIL_BIT) != 0u)
                 ? Z8_AF_SEL_CAP_AUTO_LR : Z8_AF_SEL_CAP_NO_LR;
        }
    }
    if (z8_setdb_af_area_is_valid(g_fp_host_af_area_mode) &&
        (z8_setdb_af_area_is_point_only(g_fp_host_af_area_mode) ||
         g_fp_host_af_area_mode == Z8_SETDB_AF_AREA_3D)) {
        return Z8_AF_SEL_CAP_NO_LR;
    }
    return Z8_AF_SEL_CAP_AUTO_LR;
#endif
}

static FP_R124_AIEXT_SEC int fp_enroll_extract_ref_box_lv(
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *cfg,
    int32_t                    ref_gid,
    z8_rect_i32_t             *out_box
) {
    if (!db || !cfg || !out_box || ref_gid < 0) return 0;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u ||
            grp->group_id != ref_gid) {
            continue;
        }
        /* Prefer HeadInd (Nikon frequently splits HeadInd and FaceInd into two group_ids!) */
        for (uint32_t k = 0u; k < 5u; ++k) {
            uint32_t cat = (uint32_t)Z8_CAT_BODY_IND;
            if (k == 0u)      cat = (uint32_t)Z8_CAT_HEAD_IND;
            else if (k == 1u) cat = (uint32_t)Z8_CAT_FACE_IND;
            else if (k == 2u) cat = (uint32_t)Z8_CAT_LEYE_IND;
            else if (k == 3u) cat = (uint32_t)Z8_CAT_REYE_IND;
            int8_t ps = grp->part_slot[cat];
            if (ps < 0 || ps >= (int8_t)Z8_MAX_PARTS_PER_CAT) continue;
            const z8_subject_part_t *pt = &db->banks[cat].parts[(uint32_t)ps];
            if (pt->state != Z8_SUBJ_STATE_ACTIVE || pt->expired_flag != 0u) continue;
            z8_face_map_part_rect(pt, cfg, out_box);
            if (out_box->x1 > out_box->x0 && out_box->y1 > out_box->y0) {
                return 1;
            }
        }
        break;
    }
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    if (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PRIMARY_CACHE_VALID != 0u) {
        const volatile z8_selection_entry_t *pe =
            (const volatile z8_selection_entry_t *)(uintptr_t)Z8_DRAM_SS_PRIMARY_ENTRY_CACHE;
        if (pe->group_id == ref_gid && pe->rect_w > 0 && pe->rect_h > 0 &&
            cfg->cv_w > 0 && cfg->cv_h > 0) {
            int32_t cx = (int32_t)pe->rect_x;
            int32_t cy = (int32_t)pe->rect_y;
            int32_t rw = (int32_t)pe->rect_w;
            int32_t rh = (int32_t)pe->rect_h;
            int32_t x0 = ((cx - (rw >> 1)) * cfg->lv_w) / cfg->cv_w;
            int32_t x1 = ((cx + (rw >> 1)) * cfg->lv_w) / cfg->cv_w;
            int32_t y0 = cfg->lv_crop_y0 + (((cy - (rh >> 1) - cfg->cv_crop_y0) * cfg->lv_crop_h) /
                                            (cfg->cv_crop_h > 0 ? cfg->cv_crop_h : cfg->cv_h));
            int32_t y1 = cfg->lv_crop_y0 + (((cy + (rh >> 1) - cfg->cv_crop_y0) * cfg->lv_crop_h) /
                                            (cfg->cv_crop_h > 0 ? cfg->cv_crop_h : cfg->cv_h));
            if (x1 > x0 && y1 > y0) {
                out_box->x0 = x0; out_box->y0 = y0; out_box->x1 = x1; out_box->y1 = y1;
                return 1;
            }
        }
    }
#endif
    return 0;
}

static FP_R124_AIEXT_SEC int32_t fp_enroll_find_face_by_ref_gid(
    const z8_subject_db_t       *db,
    const z8_face_coord_cfg_t   *cfg,
    const z8_face_geom_result_t *geom_res,
    uint32_t                     cand_count,
    int32_t                      ref_gid,
    int                         *out_via_overlap
) {
    if (out_via_overlap) *out_via_overlap = 0;
    if (!geom_res || cand_count == 0u || ref_gid < 0) return -1;

    /* 1. Exact group_id match */
    for (uint32_t i = 0u; i < cand_count; ++i) {
        if (geom_res[i].group_id == ref_gid) {
            return (int32_t)i;
        }
    }

    /* 2. Spatial overlap between Nikon HeadInd/AF box of ref_gid and FaceInd candidates */
    z8_rect_i32_t rbox;
    if (!fp_enroll_extract_ref_box_lv(db, cfg, ref_gid, &rbox)) {
        return -1;
    }
    int32_t rw = rbox.x1 - rbox.x0;
    int32_t rh = rbox.y1 - rbox.y0;
    if (rw <= 0 || rh <= 0) return -1;
    int64_t r_area = (int64_t)rw * (int64_t)rh;
    int32_t mx = rw >> 2;
    int32_t my = rh >> 2;

    int32_t best_i = -1;
    int64_t best_score = 0;
    for (uint32_t i = 0u; i < cand_count; ++i) {
        const z8_rect_i32_t *fb = &geom_res[i].face_lv;
        int32_t fw_i = fb->x1 - fb->x0;
        int32_t fh_i = fb->y1 - fb->y0;
        if (fw_i <= 0 || fh_i <= 0) continue;
        int64_t f_area = (int64_t)fw_i * (int64_t)fh_i;
        int32_t ix0 = (fb->x0 > rbox.x0) ? fb->x0 : rbox.x0;
        int32_t iy0 = (fb->y0 > rbox.y0) ? fb->y0 : rbox.y0;
        int32_t ix1 = (fb->x1 < rbox.x1) ? fb->x1 : rbox.x1;
        int32_t iy1 = (fb->y1 < rbox.y1) ? fb->y1 : rbox.y1;
        int64_t inter = (ix1 > ix0 && iy1 > iy0) ? ((int64_t)(ix1 - ix0) * (int64_t)(iy1 - iy0)) : 0LL;
        int32_t fcx = (fb->x0 + fb->x1) >> 1;
        int32_t fcy = (fb->y0 + fb->y1) >> 1;
        int center_in = (fcx >= (rbox.x0 - mx) && fcx <= (rbox.x1 + mx) &&
                         fcy >= (rbox.y0 - my) && fcy <= (rbox.y1 + my));
        if (inter <= 0LL && !center_in) continue;
        if (inter * 4LL < f_area && inter * 2LL < r_area && !center_in) continue;
        int64_t denom = (f_area < r_area) ? f_area : r_area;
        if (denom < 1LL) denom = 1LL;
        int64_t sc = (inter > 0LL) ? ((inter * 1024LL) / denom) : 64LL;
        if (center_in) sc += 256LL;
        if (sc > best_score) {
            best_score = sc;
            best_i = (int32_t)i;
        }
    }
    if (best_i >= 0 && out_via_overlap) {
        *out_via_overlap = 1;
    }
    return best_i;
}

typedef struct fp_enroll_target_sel {
    int      found;
    uint32_t pick_i;
    int32_t  matched_ss_gid;
    int32_t  sec_area;
    uint8_t  match_method;
    uint8_t  user_manual_sel;
    uint8_t  af_target_sel;
    uint8_t  is_locked_reassoc;
} fp_enroll_target_sel_t;

static FP_R124_AIEXT_SEC void fp_enroll_latch_box(
    z8_fp_worker_ctx_t          *ctx,
    const z8_face_geom_result_t *gr,
    int32_t                      matched_ss_gid
) {
    if (!ctx || !gr) return;
    ctx->enroll_lock_gid        = gr->group_id;
    ctx->enroll_lock_matched_ss = matched_ss_gid;
    ctx->enroll_lock_cx         = (int16_t)((gr->face_lv.x0 + gr->face_lv.x1) >> 1);
    ctx->enroll_lock_cy         = (int16_t)((gr->face_lv.y0 + gr->face_lv.y1) >> 1);
    ctx->enroll_lock_w          = (int16_t)(gr->face_lv.x1 - gr->face_lv.x0);
    ctx->enroll_lock_h          = (int16_t)(gr->face_lv.y1 - gr->face_lv.y0);
    ctx->enroll_lock_miss_ticks = 0u;
}

static FP_R124_AIEXT_SEC int32_t fp_enroll_find_by_spatial_lock(
    const z8_fp_worker_ctx_t    *ctx,
    const z8_face_geom_result_t *geom_res,
    uint32_t                     cand_count,
    int                          in_burst
) {
    if (!ctx || !geom_res || cand_count == 0u || ctx->enroll_lock_w <= 0 || ctx->enroll_lock_h <= 0) {
        return -1;
    }
    int32_t max_dx = in_burst ? ((ctx->enroll_lock_w > 48) ? (int32_t)ctx->enroll_lock_w : 48)
                              : (((int32_t)ctx->enroll_lock_w * 2 > 96) ? ((int32_t)ctx->enroll_lock_w * 2) : 96);
    int32_t max_dy = in_burst ? ((ctx->enroll_lock_h > 48) ? (int32_t)ctx->enroll_lock_h : 48)
                              : (((int32_t)ctx->enroll_lock_h * 2 > 96) ? ((int32_t)ctx->enroll_lock_h * 2) : 96);
    int32_t best_i = -1;
    int32_t best_dist = INT32_MAX;
    for (uint32_t i = 0u; i < cand_count; ++i) {
        int32_t wi = geom_res[i].face_lv.x1 - geom_res[i].face_lv.x0;
        int32_t hi = geom_res[i].face_lv.y1 - geom_res[i].face_lv.y0;
        if (wi <= 0 || hi <= 0) continue;
        /* Reject drastically different-scale bystander boxes (must stay within 0.45x..2.25x) */
        if (wi * 9 < (int32_t)ctx->enroll_lock_w * 4 || wi * 4 > (int32_t)ctx->enroll_lock_w * 9) continue;
        if (hi * 9 < (int32_t)ctx->enroll_lock_h * 4 || hi * 4 > (int32_t)ctx->enroll_lock_h * 9) continue;
        int32_t cx = (geom_res[i].face_lv.x0 + geom_res[i].face_lv.x1) >> 1;
        int32_t cy = (geom_res[i].face_lv.y0 + geom_res[i].face_lv.y1) >> 1;
        int32_t dx = cx - (int32_t)ctx->enroll_lock_cx; if (dx < 0) dx = -dx;
        int32_t dy = cy - (int32_t)ctx->enroll_lock_cy; if (dy < 0) dy = -dy;
        if (dx > max_dx || dy > max_dy) continue;
        int32_t d = dx + dy;
        if (d < best_dist) {
            best_dist = d;
            best_i = (int32_t)i;
        }
    }
    return best_i;
}

static FP_R124_AIEXT_SEC void fp_enroll_select_target(
    z8_fp_worker_ctx_t          *ctx,
    const z8_subject_db_t       *db,
    const z8_face_coord_cfg_t   *cfg,
    const z8_face_geom_result_t *geom_res,
    uint32_t                     cand_count,
    int32_t                      man_gid,
    int32_t                      ss_gid,
    int                          is_man,
    int                          lr_just_pressed,
    int                          in_burst,
    uint32_t                     angles_done,
    int                          use_multi_lock,
    fp_enroll_target_sel_t      *out
) {
    fp_zero_bytes(out, sizeof(*out));
    out->matched_ss_gid = -1;
    out->match_method   = Z8_ENROLL_MATCH_NONE;
    if (cand_count == 0u) {
        if (ctx && ctx->enroll_lock_miss_ticks < 255u) ctx->enroll_lock_miss_ticks++;
        if (ctx && angles_done == 0u && !in_burst) {
            ctx->enroll_lock_user_picked = 0u;
        }
        return;
    }

    if (!use_multi_lock) {
        /* Legacy r123 fallback when Z8_ENROLL_R124_FEAT_MULTI_LOCK is toggled OFF via USB */
        int32_t best_area = -1;
        uint32_t pi = 0u;
        int af_sel = 0;
        for (uint32_t i = 0u; i < cand_count; ++i) {
            int32_t area = (geom_res[i].face_lv.x1 - geom_res[i].face_lv.x0) *
                           (geom_res[i].face_lv.y1 - geom_res[i].face_lv.y0);
            if (ss_gid >= 0 && geom_res[i].group_id == ss_gid) {
                pi = i;
                af_sel = 1;
                break;
            }
            if (area > best_area) {
                best_area = area;
                pi = i;
            }
        }
        out->found          = 1;
        out->pick_i         = pi;
        out->af_target_sel  = af_sel ? 1u : 0u;
        out->match_method   = af_sel ? Z8_ENROLL_MATCH_AF_GID : Z8_ENROLL_MATCH_SOLO_LARGEST;
        out->matched_ss_gid = af_sel ? ss_gid : -1;
        for (uint32_t i = 0u; i < cand_count; ++i) {
            if (i == pi) continue;
            int32_t a2 = (geom_res[i].face_lv.x1 - geom_res[i].face_lv.x0) *
                         (geom_res[i].face_lv.y1 - geom_res[i].face_lv.y0);
            if (a2 > out->sec_area) out->sec_area = a2;
        }
        return;
    }

    /* 1. Strict Burst-Stage Lock (all 5 frames stay locked to chosen person, NEVER swap to bystander!) */
    if (in_burst && ctx->enroll_lock_active != 0u && ctx->enroll_lock_gid >= 0) {
        int32_t hit = -1;
        for (uint32_t i = 0u; i < cand_count; ++i) {
            if (geom_res[i].group_id == ctx->enroll_lock_gid) {
                hit = (int32_t)i;
                out->match_method = Z8_ENROLL_MATCH_LOCKED_GID;
                break;
            }
        }
        if (hit < 0) {
            hit = fp_enroll_find_by_spatial_lock(ctx, geom_res, cand_count, 1);
            if (hit >= 0) {
                out->match_method      = Z8_ENROLL_MATCH_LOCKED_SPATIAL;
                out->is_locked_reassoc = 1u;
            }
        }
        if (hit < 0) {
            if (ctx->enroll_lock_miss_ticks < 255u) ctx->enroll_lock_miss_ticks++;
            return; /* Target temporarily lost mid-burst -> do NOT jump to another person! */
        }
        out->found           = 1;
        out->pick_i          = (uint32_t)hit;
        out->user_manual_sel = 1u;
        out->af_target_sel   = 1u;
        out->matched_ss_gid  = (ss_gid >= 0 && geom_res[hit].group_id == ss_gid) ? ss_gid
                             : ctx->enroll_lock_matched_ss;
        if (ss_gid >= 0 && out->matched_ss_gid != ss_gid) {
            int ov = 0;
            if (fp_enroll_find_face_by_ref_gid(db, cfg, geom_res, cand_count, ss_gid, &ov) == hit) {
                out->matched_ss_gid = ss_gid;
            }
        }
        fp_enroll_latch_box(ctx, &geom_res[hit], out->matched_ss_gid);
    } else if (!in_burst && angles_done >= 1u && ctx->enroll_lock_active != 0u &&
               ctx->enroll_lock_gid >= 0 && !lr_just_pressed && !is_man) {
        /* 2. Session-Wide Target Continuity across Steps 2/3/4 (after Step 0 committed) */
        int32_t hit = -1;
        for (uint32_t i = 0u; i < cand_count; ++i) {
            if (geom_res[i].group_id == ctx->enroll_lock_gid) {
                hit = (int32_t)i;
                out->match_method = Z8_ENROLL_MATCH_LOCKED_GID;
                break;
            }
        }
        if (hit < 0) {
            hit = fp_enroll_find_by_spatial_lock(ctx, geom_res, cand_count, 0);
            if (hit >= 0) {
                out->match_method      = Z8_ENROLL_MATCH_LOCKED_SPATIAL;
                out->is_locked_reassoc = 1u;
            }
        }
        if (hit < 0 && ctx->enroll_lock_miss_ticks < 10u) {
            ctx->enroll_lock_miss_ticks++;
            return; /* Brief hold during head turn so bystander doesn't steal Step 2/3 */
        }
        if (hit >= 0) {
            out->found           = 1;
            out->pick_i          = (uint32_t)hit;
            out->user_manual_sel = 1u;
            out->af_target_sel   = 1u;
            out->matched_ss_gid  = (ss_gid >= 0 && geom_res[hit].group_id == ss_gid) ? ss_gid : -1;
            if (ss_gid >= 0 && out->matched_ss_gid < 0) {
                int ov = 0;
                if (fp_enroll_find_face_by_ref_gid(db, cfg, geom_res, cand_count, ss_gid, &ov) == hit) {
                    out->matched_ss_gid = ss_gid;
                }
            }
            fp_enroll_latch_box(ctx, &geom_res[hit], out->matched_ss_gid);
        }
    }

    /* 3. Priority Hierarchy:
     *    (1) User manual L/R -> (2) Nikon AF ss_selected_gid exact -> (3) HeadInd/AF box spatial overlap
     *    -> (4) Unambiguous single / largest dominant face fallback */
    if (!out->found) {
        if (lr_just_pressed || is_man) {
            ctx->enroll_lock_user_picked = 1u;
        }
        int32_t hit = -1;
        int via_ov = 0;
        /* Tier 1: Manual L/R selection */
        if (is_man && man_gid >= 0) {
            hit = fp_enroll_find_face_by_ref_gid(db, cfg, geom_res, cand_count, man_gid, &via_ov);
            if (hit >= 0) {
                out->match_method    = via_ov ? Z8_ENROLL_MATCH_HEAD_FACE_IOU : Z8_ENROLL_MATCH_MANUAL_LR;
                out->matched_ss_gid  = man_gid;
                out->user_manual_sel = 1u;
                out->af_target_sel   = 1u;
            }
        }
        /* Tier 2 & 3: Nikon AF ss_selected_gid exact OR HeadInd/AF spatial overlap */
        if (hit < 0 && ss_gid >= 0) {
            hit = fp_enroll_find_face_by_ref_gid(db, cfg, geom_res, cand_count, ss_gid, &via_ov);
            if (hit >= 0) {
                out->match_method   = via_ov ? Z8_ENROLL_MATCH_HEAD_FACE_IOU : Z8_ENROLL_MATCH_AF_GID;
                out->matched_ss_gid = ss_gid;
                out->af_target_sel  = 1u;
                if (is_man || lr_just_pressed || ctx->enroll_lock_user_picked != 0u || angles_done >= 1u) {
                    out->user_manual_sel = 1u;
                }
            }
        }
        /* Tier 3b: DB Z8_RANK_PRIMARY HeadInd <-> FaceInd spatial overlap when ss_gid unset */
        if (hit < 0 && db) {
            for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE &&
                    db->groups[g].all_parts_expired == 0u &&
                    db->groups[g].selection_rank == Z8_RANK_PRIMARY &&
                    db->groups[g].group_id >= 0) {
                    hit = fp_enroll_find_face_by_ref_gid(
                        db, cfg, geom_res, cand_count, db->groups[g].group_id, &via_ov
                    );
                    if (hit >= 0) {
                        out->match_method   = via_ov ? Z8_ENROLL_MATCH_HEAD_FACE_IOU : Z8_ENROLL_MATCH_AF_GID;
                        out->matched_ss_gid = db->groups[g].group_id;
                        out->af_target_sel  = 1u;
                        if (is_man || lr_just_pressed || ctx->enroll_lock_user_picked != 0u || angles_done >= 1u) {
                            out->user_manual_sel = 1u;
                        }
                    }
                    break;
                }
            }
        }
        /* Continuity if user already selected via L/R on Step 0 and manual_switch_active cleared */
        if (hit < 0 && ctx->enroll_lock_user_picked != 0u && ctx->enroll_lock_gid >= 0) {
            for (uint32_t i = 0u; i < cand_count; ++i) {
                if (geom_res[i].group_id == ctx->enroll_lock_gid) {
                    hit = (int32_t)i;
                    out->match_method    = Z8_ENROLL_MATCH_LOCKED_GID;
                    out->user_manual_sel = 1u;
                    out->af_target_sel   = 1u;
                    break;
                }
            }
        }
        /* Tier 4: Unambiguous single / largest dominant face fallback */
        if (hit < 0) {
            int32_t best_area = -1;
            hit = 0;
            for (uint32_t i = 0u; i < cand_count; ++i) {
                int32_t area = (geom_res[i].face_lv.x1 - geom_res[i].face_lv.x0) *
                               (geom_res[i].face_lv.y1 - geom_res[i].face_lv.y0);
                if (area > best_area) {
                    best_area = area;
                    hit = (int32_t)i;
                }
            }
            out->match_method   = Z8_ENROLL_MATCH_SOLO_LARGEST;
            out->matched_ss_gid = (ss_gid >= 0 && geom_res[hit].group_id == ss_gid) ? ss_gid : -1;
            if (angles_done >= 1u) {
                out->user_manual_sel = 1u;
                out->af_target_sel   = 1u;
            }
        }
        out->found  = 1;
        out->pick_i = (uint32_t)hit;
        if (in_burst || out->user_manual_sel != 0u || angles_done >= 1u) {
            fp_enroll_latch_box(ctx, &geom_res[hit], out->matched_ss_gid);
            if (in_burst || angles_done >= 1u) {
                ctx->enroll_lock_active = 1u;
            }
        }
    }

    /* Compute 2nd-largest face area among other candidates for multi-face ambiguity check */
    for (uint32_t i = 0u; i < cand_count; ++i) {
        if (i == out->pick_i) continue;
        int32_t a2 = (geom_res[i].face_lv.x1 - geom_res[i].face_lv.x0) *
                     (geom_res[i].face_lv.y1 - geom_res[i].face_lv.y0);
        if (a2 > out->sec_area) out->sec_area = a2;
    }
}

static FP_R124_AIEXT_SEC int fp_enroll_check_id_match(
    int     has_fn,
    int32_t s_fn,
    int     has_a1,
    int32_t s_a1,
    int     is_side_step,
    int     relax_on
) {
    if (!has_fn && !has_a1) return 0;
    if (!relax_on || !is_side_step) {
        /* Strict frontal / legacy r123 dual-model gate */
        if (has_fn && s_fn < 13763 /* 0.42 Q15 */) return 0;
        if (has_a1) {
            int32_t a1_th = has_fn ? 12452 /* 0.38 */ : 13107 /* 0.40 */;
            if (s_a1 < a1_th) return 0;
        }
        return 1;
    }
    /* r124 Side-profile calibrated identity gate (20-35 deg side profiles vs frontal anchor):
     *   - Both models: strong single-model (>=0.42) with 0.24 sanity floor on peer,
     *     OR relaxed dual consensus (FACENP>=0.33, A1a>=0.30, avg>=0.335).
     *   - Rejects cross-person side impostors (+0.26..+0.36 on one model, <0.25 on peer)! */
    if (has_fn && has_a1) {
        if (s_fn >= 13763 /* 0.42 */ && s_a1 >= 7864 /* 0.24 */) return 1;
        if (s_a1 >= 13763 /* 0.42 */ && s_fn >= 7864 /* 0.24 */) return 1;
        if (s_fn >= 10813 /* 0.33 */ && s_a1 >= 9830 /* 0.30 */ &&
            (s_fn + s_a1) >= 21954 /* avg >= 0.335 */) {
            return 1;
        }
        return 0;
    }
    if (has_fn) return (s_fn >= 11796 /* 0.36 */) ? 1 : 0;
    return (s_a1 >= 11141 /* 0.34 */) ? 1 : 0;
}

static FP_R124_AIEXT_SEC int fp_enroll_burst_verify_step0_id(
    z8_fp_worker_ctx_t     *ctx,
    const z8_land5_model_t *land5_mdl,
    const z8_a1a_model_t   *a1a_mdl,
    const z8_fp_roi_slot_t *s0
) {
    if (!ctx || !a1a_mdl || !s0 || (ctx->enroll_step0_mask & 2u) == 0u) {
        return 1; /* Cannot check without Step-0 A1a anchor -> defer to EXTRACTING gate */
    }
    z8_nv12_frame_t rf;
    rf.y_plane   = s0->y_buf;
    rf.uv_plane  = s0->uv_buf;
    rf.width     = s0->roi_w;
    rf.height    = s0->roi_h;
    rf.y_stride  = s0->roi_w;
    rf.uv_stride = s0->roi_w;
    int8_t emb[64];
    int rc = -1;
    if (land5_mdl) {
        rc = z8_a1a_align_and_infer_nv12(
            land5_mdl, a1a_mdl, &rf,
            s0->local_req.x0, s0->local_req.y0, s0->local_req.x1, s0->local_req.y1,
            1, ctx->a1a_ws, sizeof(ctx->a1a_ws), emb, NULL
        );
    } else if (z8_nv12_crop_face_64x64_rgb0(&rf, &s0->local_req, ctx->crop_buf_16k) == 0) {
        rc = z8_a1a_infer_neon(a1a_mdl, ctx->crop_buf_16k, ctx->a1a_ws, Z8_A1A_SCRATCH_BYTES, emb);
    }
    if (rc != 0) return 1;
    int32_t sim = fp_cosine_q7_to_q15(emb, ctx->enroll_step0_a1a);
    return (sim >= 7864 /* 0.24 Q15 floor prevents bystander hijack on re-assoc */) ? 1 : 0;
}

static FP_R124_AIEXT_SEC void fp_enroll_record_burst_drop(
    z8_fp_worker_ctx_t     *ctx,
    const Z8EnrollPoseEval *cev,
    int                     had_tear
) {
    if (!ctx) return;
    if (had_tear) {
        if (ctx->enroll_burst_blur_fail < 250u) ctx->enroll_burst_blur_fail++;
        return;
    }
    if (!cev) {
        if (ctx->enroll_burst_no_face < 250u) ctx->enroll_burst_no_face++;
        return;
    }
    uint8_t cc = cev->coach_code;
    uint8_t rr = cev->reject_reason;
    if (cc == Z8_COACH_WRONG_PERSON || rr == Z8_ENROLL_ERR_ID_MISMATCH) {
        if (ctx->enroll_burst_id_fail < 250u) ctx->enroll_burst_id_fail++;
    } else if (cc == Z8_COACH_OCCLUDED || cc == Z8_COACH_NO_EYE || rr == Z8_ENROLL_ERR_OCCLUDED) {
        if (ctx->enroll_burst_occl_fail < 250u) ctx->enroll_burst_occl_fail++;
    } else if (cc == Z8_COACH_TOO_FAR || rr == Z8_ENROLL_ERR_TOO_SMALL) {
        if (ctx->enroll_burst_small_fail < 250u) ctx->enroll_burst_small_fail++;
    } else if (cc == Z8_COACH_BLURRY || rr == Z8_ENROLL_ERR_BLUR) {
        if (ctx->enroll_burst_blur_fail < 250u) ctx->enroll_burst_blur_fail++;
    } else if (cc == Z8_COACH_NO_FACE || rr == Z8_ENROLL_ERR_NO_FACE) {
        if (ctx->enroll_burst_no_face < 250u) ctx->enroll_burst_no_face++;
    } else {
        if (ctx->enroll_burst_pose_fail < 250u) ctx->enroll_burst_pose_fail++;
        if (cc == Z8_COACH_WRONG_DIR ||
            ctx->enroll_burst_last_pose_coach != Z8_COACH_WRONG_DIR) {
            ctx->enroll_burst_last_pose_coach =
                (cc == Z8_COACH_WRONG_DIR) ? Z8_COACH_WRONG_DIR : Z8_COACH_BURST_POSE;
        }
    }
}

static FP_R124_AIEXT_SEC void fp_enroll_pick_burst_fail_reason(
    const z8_fp_worker_ctx_t *ctx,
    uint32_t                 *out_err,
    uint8_t                  *out_coach
) {
    uint32_t err   = Z8_ENROLL_ERR_POSE;
    uint8_t  coach = Z8_COACH_BURST_POSE;
    if (!ctx) {
        if (out_err)   *out_err   = Z8_ENROLL_ERR_NO_FACE;
        if (out_coach) *out_coach = Z8_COACH_NO_FACE;
        return;
    }
    uint8_t best_c = 0u;
    /* Priority tie-break: id > occl > pose > blur > small > no_face (never defaults blindly to TOO_SMALL!) */
    if (ctx->enroll_burst_id_fail > best_c) {
        best_c = ctx->enroll_burst_id_fail;
        err = Z8_ENROLL_ERR_ID_MISMATCH; coach = Z8_COACH_WRONG_PERSON;
    }
    if (ctx->enroll_burst_occl_fail > best_c) {
        best_c = ctx->enroll_burst_occl_fail;
        err = Z8_ENROLL_ERR_OCCLUDED; coach = Z8_COACH_OCCLUDED;
    }
    if (ctx->enroll_burst_pose_fail > best_c) {
        best_c = ctx->enroll_burst_pose_fail;
        err = Z8_ENROLL_ERR_POSE;
        coach = (ctx->enroll_burst_last_pose_coach == Z8_COACH_WRONG_DIR)
              ? Z8_COACH_WRONG_DIR : Z8_COACH_BURST_POSE;
    }
    if (ctx->enroll_burst_blur_fail > best_c) {
        best_c = ctx->enroll_burst_blur_fail;
        err = Z8_ENROLL_ERR_BLUR; coach = Z8_COACH_BLURRY;
    }
    if (ctx->enroll_burst_small_fail > best_c) {
        best_c = ctx->enroll_burst_small_fail;
        err = Z8_ENROLL_ERR_TOO_SMALL; coach = Z8_COACH_TOO_FAR;
    }
    if (ctx->enroll_burst_no_face > best_c) {
        best_c = ctx->enroll_burst_no_face;
        err = Z8_ENROLL_ERR_NO_FACE; coach = Z8_COACH_NO_FACE;
    }
    if (best_c == 0u) {
        err = Z8_ENROLL_ERR_NO_FACE; coach = Z8_COACH_NO_FACE;
    }
    if (out_err)   *out_err   = err;
    if (out_coach) *out_coach = coach;
}

static FP_R124_HIL_FP_SEC void fp_enroll_publish_telemetry(
    z8_fp_worker_ctx_t        *ctx,
    volatile Z8AiUiState      *ui,
    const Z8EnrollSharedBlock *sh,
    int32_t                    yaw_q8,
    int32_t                    pitch_q8,
    int32_t                    mouth_q8,
    uint8_t                    flip_err,
    uint8_t                    reject_coach,
    int32_t                    af_sel_gid,
    int32_t                    locked_gid,
    int32_t                    matched_ss_gid,
    uint8_t                    match_method,
    uint8_t                    af_lr_cap,
    uint8_t                    user_manual_sel,
    uint8_t                    is_portrait_90,
    uint32_t                   total_faces,
    int                        ready_blue
) {
    if (!ctx || !ui) return;
    int16_t y16 = (int16_t)fp_clamp_i32(yaw_q8,   -32768, 32767);
    int16_t p16 = (int16_t)fp_clamp_i32(pitch_q8, -32768, 32767);
    int16_t m16 = (int16_t)fp_clamp_i32(mouth_q8, -32768, 32767);
    int8_t  af8 = (af_sel_gid >= 0 && af_sel_gid <= 127) ? (int8_t)af_sel_gid : (int8_t)-1;
    int8_t  lk8 = (locked_gid >= 0 && locked_gid <= 127) ? (int8_t)locked_gid : (int8_t)-1;
    int8_t  ms8 = (matched_ss_gid >= 0 && matched_ss_gid <= 127) ? (int8_t)matched_ss_gid : (int8_t)-1;
    uint32_t cf = (total_faces > 15u) ? 15u : total_faces;
    uint8_t dflags = (uint8_t)((af_lr_cap == Z8_AF_SEL_CAP_AUTO_LR ? Z8_ENROLL_DBG_FLAG_AF_LR_CAP : 0u) |
                               (user_manual_sel ? Z8_ENROLL_DBG_FLAG_MANUAL_LR : 0u) |
                               (is_portrait_90  ? Z8_ENROLL_DBG_FLAG_PORTRAIT_90 : 0u) |
                               ((sh && sh->ux.has_baseline) ? Z8_ENROLL_DBG_FLAG_HAS_BASE : 0u) |
                               (cf << Z8_ENROLL_DBG_CAND_SHIFT));
    int af_aligned = (af_sel_gid < 0) ||
                     (locked_gid >= 0 && af_sel_gid == locked_gid) ||
                     (matched_ss_gid >= 0 && af_sel_gid == matched_ss_gid);
    uint8_t tflags = (uint8_t)((ready_blue ? Z8_ENROLL_TGT_READY_BLUE : 0u) |
                               (af_aligned ? Z8_ENROLL_TGT_AF_ALIGNED : 0u) |
                               (locked_gid >= 0 ? Z8_ENROLL_TGT_LOCKED : 0u) |
                               (af_lr_cap == Z8_AF_SEL_CAP_NO_LR ? Z8_ENROLL_TGT_NO_LR_AF : 0u));
    uint8_t seq = (uint8_t)(ctx->enroll_tgt_pub_seq + 1u);
    if (seq == 0u) seq = 1u; /* Keep pub_seq non-zero while active for Blue-Box alignment! */
    ctx->enroll_tgt_pub_seq = seq;

    __atomic_store_n(&ui->af_reserved[Z8_AI_AF_RES_ENROLL_DBG0],
                     z8_ai_pack_enroll_dbg0(y16, p16), __ATOMIC_RELEASE);
    __atomic_store_n(&ui->af_reserved[Z8_AI_AF_RES_ENROLL_DBG1],
                     z8_ai_pack_enroll_dbg1(m16, flip_err, reject_coach), __ATOMIC_RELEASE);
    __atomic_store_n(&ui->af_reserved[Z8_AI_AF_RES_ENROLL_DBG2],
                     z8_ai_pack_enroll_dbg2(af8, lk8, match_method, dflags), __ATOMIC_RELEASE);
    __atomic_store_n(&ui->af_reserved[Z8_AI_AF_RES_ENROLL_TARGET],
                     z8_ai_pack_enroll_target(lk8, ms8, tflags, seq), __ATOMIC_RELEASE);
}

extern uint8_t z8_enroll_eye_detail(const uint8_t *,uint32_t,uint32_t,const int32_t *);
static PBF_462 int pbf_verify_detailed(const uint8_t *tile,const int32_t *lm,Z8PbfDiag *dg);

/* 4.62/4.63 AF-C servo micro-hunt bridge for ARMED HUD & en_stable continuity.
 * Raw strict fp_af_target_focused_ex() is always required to enter focus and for burst capture;
 * when af_key_held && AF-C (mode==2): bridge <= 380 ms / 6 ticks / 1.5x tol with dual-snapshot
 * bounds check; unheld/AF-S stays conservative (180 ms / 2 ticks / 1.25x tol). */
static FP_463_CORE uint8_t fp_af_eval_armed_focus(
    z8_fp_worker_ctx_t *ctx,
    int32_t             gid,
    int32_t             alt_gid,
    uint64_t            now,
    int                 af_key_held,
    int                *out_hard_loss
) {
    if (out_hard_loss) *out_hard_loss = 0;
    if (!ctx || (gid < 0 && alt_gid < 0)) {
        if (ctx) {
            ctx->af_focus_ok_us       = 0ULL;
            ctx->af_focus_gid         = -1;
            ctx->af_focus_miss_streak = 0u;
        }
        if (out_hard_loss) *out_hard_loss = 1;
        return 0u;
    }
    if (ctx->af_focus_gid >= 0 && !fp_af_gid_matches(ctx->af_focus_gid, gid, alt_gid)) {
        ctx->af_focus_ok_us       = 0ULL;
        ctx->af_focus_gid         = -1;
        ctx->af_focus_miss_streak = 0u;
    }
    if (fp_af_target_focused_ex(gid, alt_gid)) {
        ctx->af_focus_ok_us       = now;
        ctx->af_focus_gid         = (gid >= 0) ? gid : alt_gid;
        ctx->af_focus_miss_streak = 0u;
        return 1u;
    }
    if (ctx->af_focus_miss_streak < 255u) ctx->af_focus_miss_streak++;
    int can_bridge = 0;
    int severe_defocus = 0;
    uint64_t max_win_us   = UINT64_C(180000);
    uint8_t  max_miss_cnt = 2u;
#ifdef Z8_FACEPRIO_HOST_TEST
    if (!g_fp_host_af_raw_pair) {
        severe_defocus = 1;
    } else
#endif
    {
        fp_af_sample_t a = fp_af_read(0u);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        fp_af_sample_t b = fp_af_read(1u);
        int same_gid = (a.gid == b.gid) && fp_af_gid_matches(a.gid, gid, alt_gid);
        int run_ok   = (a.ss_run == 2u && b.ss_run == 2u &&
                        (a.mode == 1u || a.mode == 2u) && b.mode == a.mode);
        int afc_held = (af_key_held != 0 && a.mode == 2u) ? 1 : 0;
        if (afc_held) {
            max_win_us   = UINT64_C(380000);
            max_miss_cnt = 6u;
        }
        int recent = (ctx->af_focus_ok_us != 0ULL && ctx->af_focus_gid >= 0 &&
                      now >= ctx->af_focus_ok_us && (now - ctx->af_focus_ok_us) <= max_win_us);
        int tol_valid = (a.tolerance > 0 && a.tolerance < INT32_MAX && b.tolerance == a.tolerance);
        if (same_gid && run_ok && tol_valid) {
            int64_t ares    = (a.residual < 0) ? -(int64_t)a.residual : (int64_t)a.residual;
            int64_t bres    = (b.residual < 0) ? -(int64_t)b.residual : (int64_t)b.residual;
            int64_t max_res = (ares >= bres) ? ares : bres;
            int64_t tol     = (int64_t)a.tolerance;
            int64_t br_lim  = afc_held ? (tol + (tol >> 1)) : (tol + (tol >> 2));
            int64_t sev_lim = afc_held ? ((tol * 5LL) >> 1) : (tol * 2LL);
            if (afc_held) {
                if (recent && ctx->af_focus_miss_streak <= max_miss_cnt && max_res <= br_lim) {
                    can_bridge = 1;
                }
            } else {
                if (recent && ctx->af_focus_miss_streak <= max_miss_cnt &&
                    b.residual == a.residual && ares <= br_lim) {
                    can_bridge = 1;
                }
            }
            if (max_res > sev_lim) {
                severe_defocus = 1;
            }
        } else {
            severe_defocus = 1;
        }
    }
    if (can_bridge) return 1u;
    int still_recent = (ctx->af_focus_ok_us != 0ULL && ctx->af_focus_gid >= 0 &&
                        now >= ctx->af_focus_ok_us && (now - ctx->af_focus_ok_us) <= max_win_us);
    if (severe_defocus || ctx->af_focus_miss_streak > max_miss_cnt || !still_recent) {
        ctx->af_focus_ok_us = 0ULL;
        if (out_hard_loss) *out_hard_loss = 1;
    }
    return 0u;
}

/* Run only on the existing CPU1 recognition worker. All ROI coordinates are
 * local to the frozen tile. The source never supplies AF or eye-lock flags.
 * 4.62: ALL 7 quality gates run BEFORE Core 2 FaceNP DSP, populate Z8PbfDiag,
 * capture the exact aligned RGB565 preview crop, and pre-check duplicates. */
#include "z8_p0_ux_bridge.h"

/* Populate lightweight Z8P0WorkerPlanIn for Track C / P0 auto-supplement planner */
static Z8_DIAG_SEC_EXT4 Z8_DIAG_NOINLINE uint32_t pbf_eval_p0_plan(
    Z8Pbf *p, z8_fp_worker_ctx_t *ctx, const Z8FaceVault *vault,
    int dup_slot, int32_t dup_sim, uint32_t target_override, P0EnrollPlan *out_plan
) {
    const Z8FaceGalleryV2 *g = &ctx->gallery_v2;
    Z8P0WorkerPlanIn in;
    fp_zero_bytes(&in, sizeof(in));
    in.target_1based  = target_override;
    in.person_count   = g->person_count;
    in.pend_mask      = ctx->enroll_pend_mask;
    in.facenp_fp      = ctx->t463.facenp_fp;
    in.facenp_pcs_bad = (uint8_t)(ctx->t463.facenp_pcs_bad ? 1u : 0u);
    in.dim_ok         = (!g->person_count || g->embed_dim == ctx->enroll_pend_fn_dim) ? 1u : 0u;
    in.vault_ok       = vault ? 1u : 0u;
    in.yaw_deg             = ctx->enroll_cap_yaw_deg;
    in.replace_pose_1based = p ? p->replace_pose_1based : 0u;
    in.dup_slot            = dup_slot;
    in.dup_sim_q15         = dup_sim;

    int32_t check_idx = (target_override >= 1u && target_override <= 8u)
                      ? (int32_t)(target_override - 1u)
                      : (dup_slot >= 0 && dup_slot < 8) ? dup_slot : -1;
    if (check_idx >= 0 && (uint32_t)check_idx < g->person_count) {
        unsigned i = (unsigned)check_idx;
        const z8_face_person_v2_t *v = &g->persons[i];
        in.target_enabled = v->enabled ? 1u : 0u;
        {
            z8_face_bundle_audit_t ba;
            z8_face_gallery_v2_audit_bundle(g, i, ctx->t463.facenp_fp, ctx->t463.a1a_fp, ctx->t463.land5_fp, &ba);
            in.target_trusted = ba.trusted_for_enroll;
        }
        in.template_count = v->template_count;
        uint8_t used = 1u; /* Slot 0 frontal anchor is ALWAYS protected! */
        for (unsigned j = 0u; j < v->template_count && j < 8u; ++j)
            used |= (uint8_t)(1u << (v->pose_tags[j] & 3u));
        if (vault) {
            for (unsigned j = 1u; j < 4u; ++j)
                if (vault->entries[i][j].meta.valid) used |= (uint8_t)(1u << j);
        }
        in.used_pose_mask = used;
        uint8_t ccnt = 0u;
        for (unsigned b = 0u; b < 4u; ++b) if (used & (1u << b)) ccnt++;
        in.existing_core_cnt = ccnt;
        if (in.replace_pose_1based >= 1u && in.replace_pose_1based <= 4u) {
            uint32_t rslot = (uint32_t)(in.replace_pose_1based - 1u);
            uint8_t has_fn = 0u, has_a1a = 0u;
            for (unsigned j = 0u; j < v->template_count && j < 8u; ++j) {
                if ((v->pose_tags[j] & 3u) == rslot) {
                    uint8_t bt = v->pose_tags[j] & 0xC0u;
                    if (bt == Z8_FACE_TAG_BACKEND_FACENP) has_fn = 1u;
                    else if (bt == Z8_FACE_TAG_BACKEND_A1A) has_a1a = 1u;
                }
            }
            in.replace_need_slots = (uint8_t)((has_fn ? 0u : 1u) + (has_a1a ? 0u : 1u));
        }
    }
    return z8_p0_worker_eval_plan(&in, out_plan);
}

static PBF_462 int pbf_infer_body(
    Z8Pbf *p, z8_fp_worker_ctx_t *ctx, volatile Z8AiHubState *hub, uint32_t start_epoch
);

static PBF_462 int pbf_infer(Z8Pbf *p, z8_fp_worker_ctx_t *ctx) {
    uint32_t next_seq = p->diag.seq + 1u;
    fp_zero_bytes(&p->diag, sizeof(p->diag));
    p->diag.seq        = next_seq;
    p->diag.src_detail = (uint8_t)p->view.detail;
    p->diag.face_px    = (uint16_t)(p->face_px > 65535u ? 65535u : p->face_px);
    PBF_SET(p->preview_valid, 0u);
    p->preview_w = 0u;
    p->preview_h = 0u;

    volatile Z8FaceP0UxMbox *ux_m = z8_p0_ux_mbox();
    ux_m->c1.reserved[0] = 0u;
    ux_m->c1.reserved[1] = 0u;

    volatile Z8AiHubState *hub = fp_ai_hub();
    if (!hub || !ctx) {
        ux_m->c1.reserved[0] = 1u;
        p->diag.fail_code = (uint8_t)PBF_MODEL;
        p->diag.fail_stage = 8u;
        return PBF_MODEL;
    }
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (!z8_ai_rg_ws_trylock(rg, Z8_AI_WS_PART_ALBUM)) {
        ux_m->c1.reserved[0] = 2u;
        p->diag.fail_code = (uint8_t)PBF_MODEL;
        p->diag.fail_stage = 8u;
        return PBF_MODEL;
    }
    uint32_t start_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(
            hub, Z8_AI_OWN_CPU2_ALBUM,
            Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CPU_MODELS | Z8_AI_RFLAG_CORE2_HW,
            &start_epoch)) {
        z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_ALBUM);
        ux_m->c1.reserved[0] = 3u;
        p->diag.fail_code = (uint8_t)PBF_MODEL;
        p->diag.fail_stage = 8u;
        return PBF_MODEL;
    }
    __atomic_store_n(&ctx->ws_busy, 1u, __ATOMIC_RELEASE);
    int rc = pbf_infer_body(p, ctx, hub, start_epoch);
    __atomic_store_n(&ctx->ws_busy, 0u, __ATOMIC_RELEASE);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_CPU2_ALBUM);
    z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_ALBUM);
    return rc;
}

typedef struct {
    int32_t lm[10];
    uint32_t sharp;
} PbfLandmarks;

/* Shared by overview screening and the final HD enrollment. No gallery
 * mutation or DSP inference is allowed during the first pass. */
#define PBF_FAIL(code, stg) do { p->diag.fail_code = (uint8_t)(code); p->diag.fail_stage = (uint8_t)(stg); return (code); } while (0)
static PBF_462 int pbf_check_landmarks(Z8Pbf *p,z8_fp_worker_ctx_t *ctx,
                                      const z8_land5_model_t *land5_mdl,
                                      PbfLandmarks *check) {
    z8_fp_roi_slot_t *s = &ctx->rois[5];
    fp_zero_bytes(s, sizeof(*s));
    s->roi_w = s->roi_h = 96u;
    s->roi_step = 1;
    s->local_req.x0 = s->local_req.y0 = 16;
    s->local_req.x1 = s->local_req.y1 = 80;
    for (unsigned j = 0u; j < 9216u; j++) s->y_buf[j] = p->tile[j];
    for (unsigned j = 0u; j < 4608u; j++) s->uv_buf[j] = p->tile[9216u + j];

    /* Stage 2: Sharpness gate */
    uint32_t sharp = z8_face_crop_sharpness_y(s->y_buf, 96u, 16, 16, 80, 80);
    p->diag.sharp = (uint16_t)(sharp > 65535u ? 65535u : sharp);
    if (sharp < 90u) PBF_FAIL(PBF_Q_BLUR, 2);

    z8_nv12_frame_t im = {
        .y_plane = s->y_buf, .uv_plane = s->uv_buf,
        .width = 96u, .height = 96u, .y_stride = 96u, .uv_stride = 96u
    };

    /* Stage 3: H-Flip Equivariant LAND5 BEFORE Core 2 DSP */
    int8_t *l5_raw  = ctx->a1a_ws;
    int8_t *l5_work = ctx->a1a_ws + Z8_LAND5_INPUT_BYTES;
    int8_t *l5_scr  = l5_work + Z8_LAND5_INPUT_BYTES;
    z8_land5_roi_t l5_box;
    if (z8_nv12_crop_land5_roi_48x48_rgb0(&im, 16, 16, 80, 80, 307, &l5_box, l5_raw) != 0)
        PBF_FAIL(PBF_Q_LM, 3);
    int32_t sym_q12[10];
    uint8_t flip_err = 255u;
    if (!fp_enroll_land5_flip_upright(land5_mdl, l5_raw, l5_work, l5_scr, 0u,
                                      sym_q12, &flip_err, (uint8_t *)0, (int *)0))
        PBF_FAIL(PBF_Q_LM, 3);
    p->diag.flip_err_q8 = flip_err;
    int32_t *q_sym=check->lm;
    z8_land5_roi_q12_to_frame_q8(&l5_box, sym_q12, q_sym);
    for (unsigned k = 0u; k < 10u; k++) {
        if ((unsigned)q_sym[k] >= 96u * 256u) PBF_FAIL(PBF_Q_LM, 3);
    }
    {
        uint32_t le_y = (uint32_t)q_sym[1] >> 8;
        uint32_t re_y = (uint32_t)q_sym[3] >> 8;
        uint32_t no_y = (uint32_t)q_sym[5] >> 8;
        uint32_t m_y  = (uint32_t)((q_sym[7] + q_sym[9]) >> 9);
        p->diag.lm_pack = (le_y & 0xFFu) | ((re_y & 0xFFu) << 8) |
                          ((no_y & 0xFFu) << 16) | ((m_y & 0xFFu) << 24);
    }

    /* Stage 4: Eye-Axis Geometry & Anatomical Topology (Roll-Decoupled!) */
    int32_t ex = q_sym[2] - q_sym[0];
    int32_t ey = q_sym[3] - q_sym[1];
    uint64_t esq = (uint64_t)((int64_t)ex * (int64_t)ex + (int64_t)ey * (int64_t)ey);
    uint32_t edist = fp_isqrt_u32((uint32_t)(esq > UINT32_MAX ? UINT32_MAX : esq));
    p->diag.iod_q8 = (uint16_t)(edist > 65535u ? 65535u : edist);
    if (ex <= 0 || esq == 0ULL) PBF_FAIL(PBF_Q_LM, 4);
    if (edist < 16u * 256u) PBF_FAIL(PBF_Q_SMALL, 4);
    if (edist > 54u * 256u) PBF_FAIL(PBF_Q_CROP, 4);

    int64_t den = (int64_t)esq;
    int32_t mx  = (q_sym[0] + q_sym[2]) >> 1;
    int32_t my  = (q_sym[1] + q_sym[3]) >> 1;
    int64_t ndx = (int64_t)(q_sym[4] - mx);
    int64_t ndy = (int64_t)(q_sym[5] - my);
    int32_t ea_yaw_q8 = (int32_t)(((ndx * (int64_t)ex + ndy * (int64_t)ey) * 256LL) / den);
    int32_t en_v      = (int32_t)(((ndy * (int64_t)ex - ndx * (int64_t)ey) * 256LL) / den);

    int32_t mmx = (q_sym[6] + q_sym[8]) >> 1;
    int32_t mmy = (q_sym[7] + q_sym[9]) >> 1;
    int64_t mdx = (int64_t)(mmx - mx);
    int64_t mdy = (int64_t)(mmy - my);
    int32_t mouth_yaw_q8 = (int32_t)(((mdx * (int64_t)ex + mdy * (int64_t)ey) * 256LL) / den);
    int32_t em_v         = (int32_t)(((mdy * (int64_t)ex - mdx * (int64_t)ey) * 256LL) / den);

    int64_t mwx = (int64_t)(q_sym[8] - q_sym[6]);
    int64_t mwy = (int64_t)(q_sym[9] - q_sym[7]);
    int32_t mw_u = (int32_t)(((mwx * (int64_t)ex + mwy * (int64_t)ey) * 256LL) / den);

    int32_t nv_q8   = (em_v > 0) ? (int32_t)(((int64_t)en_v * 256LL) / (int64_t)em_v) : 0;
    int32_t roll_q8 = (int32_t)(((int64_t)ey * 256LL) / (int64_t)ex);

    p->diag.yaw_q8       = (int16_t)fp_clamp_i32(ea_yaw_q8, -32768, 32767);
    p->diag.roll_q8      = (int16_t)fp_clamp_i32(roll_q8, -32768, 32767);
    p->diag.mouth_yaw_q8 = (int16_t)fp_clamp_i32(mouth_yaw_q8, -32768, 32767);
    p->diag.em_v_q8      = (uint16_t)fp_clamp_i32(em_v, 0, 65535);
    p->diag.nv_q8        = (uint16_t)fp_clamp_i32(nv_q8, 0, 65535);
    p->diag.mw_u_q8      = (uint16_t)fp_clamp_i32(mw_u, 0, 65535);

    if (em_v < 105 || em_v > 520 || en_v <= 0 || en_v >= em_v ||
        nv_q8 < 25 || nv_q8 > 240 || mw_u < 65 || mw_u > 420) {
        PBF_FAIL(PBF_Q_LM, 4);
    }

    /* Stage 5: Pose gate (roll-decoupled; relaxed slight profile, frontal primary) */
    int32_t a_roll = (roll_q8 < 0) ? -roll_q8 : roll_q8;
    int32_t a_yaw  = (ea_yaw_q8 < 0) ? -ea_yaw_q8 : ea_yaw_q8;
    int32_t a_myaw = (mouth_yaw_q8 < 0) ? -mouth_yaw_q8 : mouth_yaw_q8;
    if (a_roll > 96 || a_yaw > 80 || a_myaw > 96) {
        PBF_FAIL(PBF_Q_POSE, 5);
    }

    /* Stage 6: Eye & Mouth Detail / Texture */
    uint8_t eye_det = z8_enroll_eye_detail(s->y_buf, 96u, 96u, q_sym);
    uint8_t eye_std_min = 0u, eye_std_near = 0u, mouth_std_min = 0u;
    fp_eval_eye_mouth_std(&im, q_sym, &eye_std_min, &eye_std_near, &mouth_std_min);
    p->diag.eye_detail    = eye_det;
    p->diag.eye_std_min   = eye_std_min;
    p->diag.mouth_std_min = mouth_std_min;
    if (eye_det < 6u || eye_std_min < 4u || mouth_std_min < 4u) {
        PBF_FAIL(PBF_Q_EYE, 6);
    }

    /* Stage 7: Multi-Factor Authenticity Verification + P0 Strict HD LAND5-vs-DetBox Gate */
    int ver_ok = pbf_verify_detailed(p->tile, q_sym, &p->diag);
    uint8_t max_flip = (a_yaw > 36) ? 64u : 48u;
    if (flip_err > max_flip || !ver_ok) {
        PBF_FAIL(PBF_Q_VERIFY, 7);
    }
    check->sharp=sharp;
    return 0;
}

static Z8_DIAG_SEC_EXT2 Z8_DIAG_NOINLINE uint32_t pbf_check_vault_save_sub(
    const z8_fp_worker_ctx_t *ctx, const Z8FaceVault *vault
) {
    if (!vault || !z8_face_vault_ctrl()->vault_loaded) return Z8_DIAG_PBF_SUB_SAVE_VAULT_UNLOADED;
    if (!z8_face_gallery_v2_verify_crc(&ctx->gallery_v2)) return Z8_DIAG_PBF_SUB_SAVE_GAL_CRC;
    if (!z8_face_vault_verify_crc(vault)) return Z8_DIAG_PBF_SUB_SAVE_VAULT_CRC;
    for (unsigned k = 0u; k < 8u; k++) {
        if ((k < ctx->gallery_v2.person_count) != !!vault->entries[k][0].meta.valid) {
            return Z8_DIAG_PBF_SUB_SAVE_VALID_MISMATCH | (k << 8u);
        }
    }
    return 0u;
}

static PBF_462 int pbf_infer_body(
    Z8Pbf *p, z8_fp_worker_ctx_t *ctx, volatile Z8AiHubState *hub, uint32_t start_epoch
) {
#define PBF_MODEL_FAIL(sub) do { z8_p0_ux_mbox()->c1.reserved[0] = (uint32_t)(sub); PBF_FAIL(PBF_MODEL, 8); } while (0)

    if (!ctx->gal_v2_loaded) PBF_MODEL_FAIL(4u);
    if (__atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE) != Z8_AI_LDR_IDLE)
        PBF_MODEL_FAIL(5u | ((hub->loader_state & 0xFFu) << 8u));
    if (hub->snap_reserved[3])
        PBF_MODEL_FAIL(6u | ((hub->snap_reserved[3] & 0xFFFFu) << 8u));
    /* Do NOT reject person_count==8 early: P0 auto-supplement allows matching an existing VIP! */
    const Z8FaceVault *vault = z8_face_vault_get(0);
    {
        uint32_t ssub = pbf_check_vault_save_sub(ctx, vault);
        if (ssub != 0u) {
            z8_p0_ux_mbox()->c1.reserved[0] = ssub;
            PBF_FAIL(PBF_SAVE, 8);
        }
    }
    /* Locate available neural backends */
    fp_hub_models_t hm;
    fp_hub_fetch_models(hub, 0, 1, &hm);
    const void             *facenp_ptr   = hm.facenp_ptr;
    uint32_t                facenp_bytes = hm.facenp_bytes;
    const z8_a1a_model_t   *a1a_mdl      = hm.a1a_mdl;
    const z8_land5_model_t *land5_mdl    = hm.land5_mdl;
    int models_loading = (int)hm.models_loading;

    fp_refresh_facenp_audit(&ctx->t463, hub, facenp_ptr, facenp_bytes);
    if (!facenp_ptr || ctx->t463.facenp_pcs_bad != 0u)
        PBF_MODEL_FAIL(7u | (((uint32_t)ctx->t463.facenp_pcs_bad & 0xFFu) << 8u) |
                       ((hub->slots[Z8_AI_SLOT_FACENP].state & 0xFFu) << 16u));
    if (!a1a_mdl)
        PBF_MODEL_FAIL(8u | ((hub->slots[Z8_AI_SLOT_FACE_A1A].state & 0xFFu) << 8u));
    if (!land5_mdl)
        PBF_MODEL_FAIL(9u | ((hub->slots[Z8_AI_SLOT_FACE_LAND5].state & 0xFFu) << 8u));
    if (models_loading)
        PBF_MODEL_FAIL(10u);
    if (z8_ai_select_face_backend(hub, 0, Z8_SUBJ_MODE_PEOPLE, 0) != Z8_FACE_BACKEND_NEUPRO_XL)
        PBF_MODEL_FAIL(11u | ((hub->router_last_reason & 0xFFu) << 8u) |
                       ((hub->slots[Z8_AI_SLOT_FACENP].state & 0xFFu) << 16u));
    void *arena = (void *)0;
    uint32_t dsp = 0u;
    if (fp_get_slot3_arena(&arena, &dsp) || !arena) PBF_MODEL_FAIL(12u);

    PbfLandmarks check;
    int rc=pbf_check_landmarks(p,ctx,land5_mdl,&check);
    if(rc)return rc;
    if(p->screening && !p->view.fixed)
        return z8_ai_rg_epoch_fresh(hub,start_epoch) ? 0 : PBF_CHANGED;

    z8_fp_roi_slot_t *s = &ctx->rois[5];
    z8_nv12_frame_t im = {
        .y_plane = s->y_buf, .uv_plane = s->uv_buf,
        .width = 96u, .height = 96u, .y_stride = 96u, .uv_stride = 96u
    };
    int32_t *q_sym=check.lm;
    uint32_t sharp=check.sharp,edist=p->diag.iod_q8;
    int32_t em_v=p->diag.em_v_q8,ea_yaw_q8=p->diag.yaw_q8;
    uint8_t flip_err=p->diag.flip_err_q8,eye_std_min=p->diag.eye_std_min;
    if (p->view.fixed) {
        uint32_t s_rc = z8_p0_worker_strict_hd_gate_ex(
            q_sym, p->diag.sharp, p->diag.eye_detail, eye_std_min, p->diag.mouth_std_min,
            flip_err, 1u, &p->crop_geom, (P0HdGateDiag *)0);
        if (s_rc != PBF_OK) {
            PBF_FAIL(s_rc, 7);
        }
        /* r7 Pillar 2: Pre-vs-Post Eye-Position Consistency Gate when Shoot-Photo anchored via Nikon NPU latch */
        volatile Z8FaceP0UxMbox *ux_e = z8_p0_ux_mbox();
        uint32_t er0 = ux_e->c2.reserved[0];
        uint32_t er1 = ux_e->c2.reserved[1];
        if ((er0 & UINT32_C(0xC0000000)) == UINT32_C(0xC0000000)) {
            int32_t det_x = ux_e->c2.pb_det_x;
            int32_t det_y = ux_e->c2.pb_det_y;
            int32_t det_w = ux_e->c2.pb_det_w;
            int32_t det_h = ux_e->c2.pb_det_h;
            if (det_w > 0 && det_h > 0) {
                int32_t side = 0, x0 = 0, y0 = 0;
                if (p->crop_geom.valid && p->crop_geom.side > 0) {
                    x0   = p->crop_geom.x0;
                    y0   = p->crop_geom.y0;
                    side = p->crop_geom.side;
                } else {
                    int32_t dmax = (det_w > det_h) ? det_w : det_h;
                    side = (dmax * 3) / 2;
                    x0   = det_x + (det_w - side) / 2;
                    y0   = det_y + (det_h - side) / 2;
                }
                int32_t lm_lx = x0 + (int32_t)(((int64_t)q_sym[0] * (int64_t)side + 12288LL) / 24576LL);
                int32_t lm_ly = y0 + (int32_t)(((int64_t)q_sym[1] * (int64_t)side + 12288LL) / 24576LL);
                int32_t lm_rx = x0 + (int32_t)(((int64_t)q_sym[2] * (int64_t)side + 12288LL) / 24576LL);
                int32_t lm_ry = y0 + (int32_t)(((int64_t)q_sym[3] * (int64_t)side + 12288LL) / 24576LL);

                int32_t np_lx = (int32_t)(er0 & 0x3FFu);
                int32_t np_ly = (int32_t)((er0 >> 10u) & 0x3FFu);
                int32_t np_rx = (int32_t)((er0 >> 20u) & 0x3FFu);
                int32_t np_ry = (int32_t)(er1 & 0x3FFu);

                int32_t dlx = lm_lx - np_lx, dly = lm_ly - np_ly;
                int32_t drx = lm_rx - np_rx, dry = lm_ry - np_ry;
                uint32_t dl = fp_isqrt_u32((uint32_t)(dlx * dlx + dly * dly));
                uint32_t dr = fp_isqrt_u32((uint32_t)(drx * drx + dry * dry));
                uint32_t dmax_e = (dl > dr) ? dl : dr;

                int32_t nix = np_rx - np_lx, niy = np_ry - np_ly;
                int32_t lix = lm_rx - lm_lx, liy = lm_ry - lm_ly;
                uint32_t iod_np = fp_isqrt_u32((uint32_t)(nix * nix + niy * niy));
                uint32_t iod_lm = fp_isqrt_u32((uint32_t)(lix * lix + liy * liy));

                uint32_t disp_pct  = (dmax_e * 100u) / (uint32_t)det_w;
                uint32_t ratio_pct = (iod_np > 0u) ? ((iod_lm * 100u) / iod_np) : 0u;
                ux_e->c1.reserved[1] = (disp_pct & 0xFFu) |
                                       ((ratio_pct & 0x3FFu) << 8u) |
                                       ((dmax_e & 0x3FFu) << 18u);
                if (iod_np >= 16u &&
                    (dmax_e * 100u > (uint32_t)det_w * 24u ||
                     iod_lm * 100u < iod_np * 66u ||
                     iod_lm * 100u > iod_np * 145u)) {
                    PBF_FAIL(PBF_Q_VERIFY, 7);
                }
            }
        }
    }

    /* Stage 8: FaceNP Core 2 DSP Inference + Actual Aligned RGB565 Preview + A1a + Early Dup */
    fp_facenp_env_t fe = {
        land5_mdl, facenp_ptr, arena, facenp_bytes,
        dsp + hub->slots[Z8_AI_SLOT_FACENP].target_offset, dsp
    };
    int8_t fn[128];
    int32_t q_out[10];
    z8_sim_xform_q12_t xf;
    uint8_t meta = 0u;
    ctx->enroll_pend_mask = 0u;
#if defined(Z8_ENROLL_DETAIL)
    ctx->align_index = 0u;
#endif
    if (fp_run_facenp_v2_or_v3(ctx, &fe, &im, s, fn, 0, 0, q_out, &xf, &meta))
        PBF_MODEL_FAIL(13u);
    if (!(meta & 1u)) PBF_FAIL(PBF_Q_LM, 8);
    uint32_t dim = (meta & 2u) ? 128u : 64u;
    if (ctx->gallery_v2.person_count && ctx->gallery_v2.embed_dim != dim)
        PBF_MODEL_FAIL(14u);

    /* Pack exact aligned HWC RGB int8 registration crop BEFORE A1a overwrites ctx->a1a_ws!
     * V3 (meta&2): 96x96x3 at ctx->a1a_ws; V2: 96x64x3 at ctx->a1a_ws + Z8_LAND5_INPUT_BYTES. */
    {
        const int8_t *rgb = (meta & 2u) ? ctx->a1a_ws : (ctx->a1a_ws + Z8_LAND5_INPUT_BYTES);
        uint16_t pw = 96u, ph = (meta & 2u) ? 96u : 64u;
        uint32_t npix = (uint32_t)pw * (uint32_t)ph;
        for (uint32_t k = 0u; k < npix; k++) {
            uint32_t r = (uint32_t)((int32_t)rgb[3u * k + 0u] + 128);
            uint32_t g = (uint32_t)((int32_t)rgb[3u * k + 1u] + 128);
            uint32_t b = (uint32_t)((int32_t)rgb[3u * k + 2u] + 128);
            p->preview_rgb565[k] = (uint16_t)(((r >> 3u) << 11u) | ((g >> 2u) << 5u) | (b >> 3u));
        }
        p->preview_w = pw;
        p->preview_h = ph;
    }

    if (z8_a1a_align_and_infer_nv12(land5_mdl, a1a_mdl, &im, 16, 16, 80, 80, 1,
        ctx->a1a_ws, sizeof(ctx->a1a_ws), ctx->enroll_pend_a1a, 0)) {
        PBF_SET(p->preview_valid, 0u);
        PBF_MODEL_FAIL(15u);
    }
    /* Stage 4: verify epoch freshness before publishing album enrollment features & preview */
    Z8_CONC_INJECT(Z8_CONC_PT_READER_BEFORE_PUBLISH, (uint32_t)Z8_AI_OWN_CPU2_ALBUM, start_epoch);
    if (!z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        volatile Z8AiResGuardState *rg_p = z8_ai_rg_state();
        uint32_t sd = __atomic_load_n(&rg_p->stale_result_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg_p->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
        ctx->enroll_pend_mask = 0u;
        PBF_SET(p->preview_valid, 0u);
        PBF_MODEL_FAIL(16u);
    }
    PBF_SET(p->preview_valid, 1u);
    for (unsigned k = 0u; k < 64u; k++) {
        ctx->enroll_pend_fn[k]    = fn[k];
        ctx->enroll_pend_fn_hi[k] = fn[k + 64u];
    }
    ctx->enroll_pend_mask       = 3u;
    ctx->enroll_pend_fn_dim     = (uint8_t)dim;
    ctx->enroll_best_sharp      = sharp;
    ctx->enroll_cap_source = (ea_yaw_q8 < -Z8_POSE_FRONT_ENTER_Q8) ? Z8_FSRC_LEFT :
                             (ea_yaw_q8 >  Z8_POSE_FRONT_ENTER_Q8) ? Z8_FSRC_RIGHT : Z8_FSRC_FRONT;
    ctx->enroll_cap_face_px     = (uint16_t)(p->face_px > 65535u ? 65535u : p->face_px);
    ctx->enroll_cap_yaw_deg     = z8_enroll_yaw_q8_to_deg(ea_yaw_q8);
    ctx->enroll_cap_anc_sim_q15 = 0;
    ctx->enroll_cap_flags       = Z8_FSF_LAND5_OK | Z8_FSF_OCCL_PASS;
    ctx->enroll_cap_hw_eyes     = 0u;
    ctx->enroll_cap_flip_err    = flip_err;
    ctx->enroll_cap_eye_std     = eye_std_min;

    /* P0 Unified Planner: New VIP vs Auto-Detect Existing Person -> Auto-Supplement vs Explicit Supplement */
    {
        int32_t dup_sim = 0;
        int dup_slot = en_duplicate(ctx, &dup_sim);
        P0EnrollPlan plan;
        uint32_t prc = pbf_eval_p0_plan(p, ctx, vault, dup_slot, dup_sim, p->target, &plan);
        if (prc != PBF_OK) {
            ctx->enroll_pend_mask = 0u;
            PBF_SET(p->preview_valid, 0u);
            p->person = (plan.assigned_vip >= 0) ? (uint32_t)(plan.assigned_vip + 1)
                      : (dup_slot >= 0) ? (uint32_t)(dup_slot + 1) : 0u;
            PBF_FAIL(prc, 8);
        }
        p->pose               = plan.pose_slot;
        p->view.auto_supp     = plan.auto_detected;
        p->view.auto_core_cnt = plan.existing_core_count;
        if (plan.decision == (uint32_t)P0_PLAN_CONFIRM_AUTO_SUPP) {
            p->target = (uint32_t)(plan.assigned_vip + 1);
            p->person = p->target;
        } else {
            p->person = (plan.assigned_vip >= 0) ? (uint32_t)(plan.assigned_vip + 1) : 0u;
        }
    }
    /* Center the 64x64 sample-wall vault thumbnail on LAND5 eye-mouth midpoint after inference */
    z8_p0_thumb_box_from_land5(q_sym, edist, em_v,
                               &s->local_req.x0, &s->local_req.y0,
                               &s->local_req.x1, &s->local_req.y1);
    p->diag.fail_code  = 0u;
    p->diag.fail_stage = 0u;
    return 0;
#undef PBF_MODEL_FAIL
#undef PBF_FAIL
}

static PBF_462 int pbf_worker(void) {
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (sh->magic != Z8_ENROLL_SHARED_MAGIC || sh->version != Z8_ENROLL_SHARED_VERSION) return 0;
    Z8Pbf *p = (Z8Pbf *)PBF_GET(sh->pbf);
    if (!p) return 0;
    uint32_t job = PBF_GET(p->job);
    if (job == PBJ_IDLE || job == PBJ_REPLY) return 0;
    if (job == PBJ_READY) {
        uint64_t now_w = w_now_us();
        uint64_t lease = PBF_GET(p->lease_us);
        uint64_t ref   = lease ? lease : p->started;
        if (!PBF_GET(p->cancel) && (now_w <= ref || (now_w - ref) < UINT64_C(15000000))) return 1;
    } else if (job != PBJ_QUEUE && job != PBJ_COMMIT && job != PBJ_ABORT) {
        return 1;
    }
    /* r7 P0-2 fix: Defer claiming PBJ_QUEUE up to 4.0 s while CPU2 hot-swaps Core 2 Slot 3
     * ('Z8BN' -> 'Z8NP' in Birds mode) or recovers rolled-back A1A/LAND5 slots. */
    if (job == PBJ_QUEUE && !PBF_GET(p->cancel)) {
        volatile Z8AiHubState *hub_w = fp_ai_hub();
        uint64_t now_w = w_now_us();
        uint32_t wait_ms = (now_w > p->started) ? (uint32_t)((now_w - p->started) / 1000u) : 0u;
        if (hub_w && (now_w <= p->started || (now_w - p->started) < UINT64_C(4000000))) {
            uint32_t ldr_st   = __atomic_load_n(&hub_w->loader_state, __ATOMIC_ACQUIRE);
            uint32_t req_mask = __atomic_load_n(&hub_w->snap_reserved[3], __ATOMIC_ACQUIRE);
            uint32_t fn_st    = __atomic_load_n(&hub_w->slots[Z8_AI_SLOT_FACENP].state, __ATOMIC_ACQUIRE);
            uint32_t a1_st    = __atomic_load_n(&hub_w->slots[Z8_AI_SLOT_FACE_A1A].state, __ATOMIC_ACQUIRE);
            uint32_t l5_st    = __atomic_load_n(&hub_w->slots[Z8_AI_SLOT_FACE_LAND5].state, __ATOMIC_ACQUIRE);
            int slot3_ok      = (z8_ai_select_face_backend(hub_w, 0, Z8_SUBJ_MODE_PEOPLE, 0) == Z8_FACE_BACKEND_NEUPRO_XL) ? 1 : 0;
            if (ldr_st != Z8_AI_LDR_IDLE || (req_mask & 0xEu) != 0u || !slot3_ok ||
                fn_st != Z8_AI_SLOT_COMMITTED || a1_st != Z8_AI_SLOT_COMMITTED ||
                l5_st != Z8_AI_SLOT_COMMITTED) {
                z8_diag_on_enr_wait(p->request_seq, wait_ms, 0);
                return 1;
            }
        } else if (hub_w && wait_ms >= 4000u) {
            z8_diag_on_enr_wait(p->request_seq, wait_ms, 1);
        }
    }
    uint32_t old = job;
    if (!__atomic_compare_exchange_n(&p->job, &old, PBJ_RUN, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 1;
    z8_diag_breadcrumb(Z8_DIAG_LANE_FACE_CPU1, job, p->request_seq);
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
    if (job == PBJ_ABORT) {
        if (ctx) ctx->enroll_pend_mask = 0u;
        PBF_SET(p->preview_valid, 0u);
        PBF_SET(p->job, PBJ_IDLE);
        z8_diag_breadcrumb(Z8_DIAG_LANE_FACE_CPU1, 0u, p->request_seq);
        return 1;
    }
    volatile Z8AiUiState *ui = fp_ai_ui();
    volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    int error = PBF_CHANGED;
    if (job != PBJ_READY && ctx && ui && ui->enroll_state == Z8_ENROLL_IDLE && !PBF_GET(p->cancel) &&
        p->request_seq == PBF_GET(sh->pb_req_seq) && p->request_seq != PBF_GET(sh->pb_abort_seq) &&
        ((sh->photo_target == 0u && (p->view.auto_supp || p->batch_active)) || p->target == sh->photo_target) &&
        !ui->pending_gal_op &&
        p->epoch == PBF_GET(*p->media) && p->gen == ui->fp_gallery_dirty_gen && p->vgen == vc->vault_dirty_gen) {
        if (job == PBJ_QUEUE) {
            if (p->existing && !(w_fp_state()->reserved[Z8_FP_RES_ASSET_FLAGS] & Z8_FP_ASSET_GAL_OK)) {
                z8_p0_ux_mbox()->c1.reserved[0] = Z8_DIAG_PBF_SUB_SAVE_ASSET_GAL_BAD;
                error = PBF_SAVE;
            } else {
                error = pbf_infer(p, ctx);
            }
            if (!error && (PBF_GET(p->cancel) || p->epoch != PBF_GET(*p->media))) error = PBF_CHANGED;
            if (!error && !p->screening) {
                PBF_SET(p->job, PBJ_READY);
                z8_diag_breadcrumb(Z8_DIAG_LANE_FACE_CPU1, 0u, p->request_seq);
                return 1;
            }
        } else {
            int32_t sim = 0;
            int dup = (ctx->enroll_pend_mask == 3u) ? en_duplicate(ctx, &sim) : -2;
            uint32_t proposed_pose = p->pose;
            uint32_t proposed_tgt  = p->target;
            uint32_t orig_tgt      = (sh->photo_target == 0u && p->batch_active) ? p->target : sh->photo_target;
            P0EnrollPlan plan;
            uint32_t prc = pbf_eval_p0_plan(p, ctx, z8_face_vault_get(0), dup, sim, orig_tgt, &plan);
            uint32_t eff_tgt = (plan.decision == (uint32_t)P0_PLAN_CONFIRM_NEW) ? 0u
                             : (plan.assigned_vip >= 0) ? (uint32_t)(plan.assigned_vip + 1) : 0u;
            if (prc != PBF_OK || plan.pose_slot != proposed_pose || eff_tgt != proposed_tgt) {
                p->person = (dup >= 0) ? (uint32_t)(dup + 1) : 0u;
                error = prc ? (int)prc : PBF_CHANGED;
            } else {
                uint64_t now_c = w_now_us();
                if (!PBF_GET(p->cancel) && p->epoch == PBF_GET(*p->media) &&
                    (now_c <= p->started || (now_c - p->started) < UINT64_C(12000000)) && vc->vault_loaded) {
                    ui->enroll_pose_idx = p->pose;
                    ctx->enroll_cap_anc_sim_q15 = p->target ? (int16_t)sim : 0;
                    ui->enroll_angles_done = 0u;
                    PBF_SET(ui->gal_save_status, 0u);
                    p->guard_epoch = p->epoch;
                    PBF_SET(p->guard, 1u);
                    error = fp_enroll_commit_pending(ctx, w_fp_state(), ui, (int32_t)p->target - 1) ? 0 : PBF_SAVE;
                    if (error) {
                        z8_p0_ux_mbox()->c1.reserved[0] = Z8_DIAG_PBF_SUB_SAVE_COMMIT_IO_FAIL;
                        PBF_SET(p->guard, 0u);
                    }
                    p->person = p->target ? p->target : ctx->gallery_v2.person_count;
                }
            }
        }
    }
    if (ctx) ctx->enroll_pend_mask = 0u;
    PBF_SET(p->preview_valid, 0u);
    p->result = error;
    if (error != 0) {
        z8_diag_on_pbf_origin(p->request_seq, (uint32_t)error, &p->diag, (uint32_t)job, (uint32_t)p->screening);
    }
    z8_diag_breadcrumb(Z8_DIAG_LANE_FACE_CPU1, 0u, p->request_seq);
    PBF_SET(p->job, PBJ_REPLY);
    return 1;
}

static FP_463_EXTM int32_t fp_lm_rel_yaw_abs_q8(const int32_t lm_q8[10], int has_base, int32_t base_yaw_q8, int32_t fallback_q8) {
    int32_t ex = lm_q8[2] - lm_q8[0];
    int32_t ey = lm_q8[3] - lm_q8[1];
    int64_t esq = (int64_t)ex * (int64_t)ex + (int64_t)ey * (int64_t)ey;
    int32_t ry = fallback_q8;
    if (esq > 0LL) {
        int32_t mx = (lm_q8[0] + lm_q8[2]) >> 1;
        int32_t my = (lm_q8[1] + lm_q8[3]) >> 1;
        int32_t raw_y = (int32_t)((((int64_t)(lm_q8[4] - mx) * (int64_t)ex +
                                    (int64_t)(lm_q8[5] - my) * (int64_t)ey) * 256LL) / esq);
        ry = has_base ? (raw_y - base_yaw_q8) : raw_y;
    }
    return (ry < 0) ? -ry : ry;
}

static FP_ENROLL_SECTION int fp_enroll_tick_body(
    volatile Z8AiUiState         *ui,
    volatile z8_faceprio_state_t *st,
    Z8EnrollSharedBlock          *sh,
    z8_fp_worker_ctx_t           *ctx,
    volatile Z8AiHubState        *hub,
    uint32_t                      es,
    uint64_t                      now,
    const Z8EnrollKeyEvents      *kev_p,
    uint32_t                      start_epoch,
    int                           allow_slot3
);

FP_ENROLL_SECTION int z8_faceprio_enroll_tick(void) {
    volatile Z8AiUiState *ui = fp_ai_ui();
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!ui || !st) return -1;

    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    uint32_t es = __atomic_load_n(&ui->enroll_state, __ATOMIC_ACQUIRE);
    if (es == Z8_ENROLL_IDLE) {
        st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 0u;
        fp_enroll_reset_session_lock(fp_worker_ctx_get(0), ui);
        if (sh->ux.phase != Z8_UX_IDLE) {
            sh->ux.phase = Z8_UX_IDLE;
            sh->ux.allow_case_b_reid = 1u;
            __atomic_store_n(&sh->enroll_audio_active, 0u, __ATOMIC_RELEASE);
            z8_enroll_shared_publish_hud();
        }
        return 0;
    }

    uint64_t now = w_now_us();

    /* r124 Zero-LL/SC single-writer atomic button mailbox consume (CPU0 -> CPU1, pure ldar/stlr!) */
    Z8EnrollKeyEvents kev;
    z8_enroll_btn_mbox_consume(ui, sh, &kev);

    /* Check user cancel / exit request (MENU key or API cancel) */
    if (kev.menu_pressed != 0u && es != Z8_ENROLL_SAVING &&
        es != Z8_ENROLL_SUCCESS && es != Z8_ENROLL_ERROR) {
        if (es == Z8_ENROLL_DUP_WARN) {
            /* Cancel duplicate merge -> return to ARMED without discarding session */
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ARMED, __ATOMIC_RELEASE);
            ui->enroll_dup_person = -1;
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
            sh->ux.phase = Z8_UX_ARMED;
            sh->ux.dup_person = -1;
            sh->ux.steady_start_us = 0u;
            sh->ux.stability_q8 = 0u;
            sh->ux.coach_code = Z8_COACH_NO_FACE;
            z8_enroll_shared_publish_hud();
            return 0;
        }
        st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 0u;
        ui->enroll_face_ready = Z8_ENROLL_FACE_NONE;
        fp_enroll_reset_session_lock(fp_worker_ctx_get(0), ui);
        if (ui->enroll_angles_done > 0u) {
            /* Early finish needs exactly the same acknowledgement as normal completion. */
            sh->ux.phase = Z8_UX_SAVING;
            sh->ux.coach_code = Z8_COACH_SAVING;
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_until_us = now + UINT64_C(2000000);
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_SAVING, __ATOMIC_RELEASE);
        } else {
            sh->ux.phase = Z8_UX_IDLE;
            sh->ux.allow_case_b_reid = 1u;
            __atomic_store_n(&sh->enroll_audio_active, 0u, __ATOMIC_RELEASE);
            z8_enroll_shared_post_voice(Z8_VOICE_CLIP_NONE);
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_code = Z8_AI_HUD_NONE;
            ui->enroll_hud_until_us = 0u;
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_IDLE, __ATOMIC_RELEASE);
        }
        return 0;
    }

    if (es == Z8_ENROLL_SUCCESS || es == Z8_ENROLL_ERROR) {
        st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 0u;
        ui->enroll_face_ready = Z8_ENROLL_FACE_NONE;
        if (ui->enroll_hud_until_us == 0u || now >= ui->enroll_hud_until_us) {
            ui->enroll_hud_code = Z8_AI_HUD_NONE;
            ui->enroll_hud_until_us = 0u;
            sh->ux.phase = Z8_UX_IDLE;
            sh->ux.allow_case_b_reid = 1u;
            __atomic_store_n(&sh->enroll_audio_active, 0u, __ATOMIC_RELEASE);
            fp_enroll_reset_session_lock(fp_worker_ctx_get(0), ui);
            z8_enroll_shared_publish_hud();
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_IDLE, __ATOMIC_RELEASE);
        } else {
            z8_enroll_shared_publish_hud();
        }
        return 0;
    }

    if (es == Z8_ENROLL_SAVING) {
        st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 0u;
        ui->enroll_face_ready = Z8_ENROLL_FACE_NONE;
        /* Pair acknowledgement: status=2 is published last, after both readbacks. */
        const volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
        uint32_t status = __atomic_load_n(&ui->gal_save_status, __ATOMIC_ACQUIRE);
        uint32_t dgen = __atomic_load_n(&ui->fp_gallery_dirty_gen, __ATOMIC_ACQUIRE);
        uint32_t vgen = __atomic_load_n(&vc->vault_dirty_gen, __ATOMIC_ACQUIRE);
        int save_ok = status == 2u && vc->magic == Z8_FACE_VAULT_CTRL_MAGIC && vc->vault_loaded &&
            __atomic_load_n(&ui->fp_gallery_saved_gen, __ATOMIC_ACQUIRE) == dgen &&
            __atomic_load_n(&vc->vault_saved_gen, __ATOMIC_ACQUIRE) == vgen &&
            dgen == __atomic_load_n(&ui->fp_gallery_dirty_gen, __ATOMIC_ACQUIRE) &&
            vgen == __atomic_load_n(&vc->vault_dirty_gen, __ATOMIC_ACQUIRE);
        if (save_ok || !ui->enroll_hud_until_us || now >= ui->enroll_hud_until_us) {
            if (!save_ok) ui->enroll_last_err = Z8_ENROLL_ERR_SAVE;
            if (save_ok && st->mode == Z8_FP_MODE_OFF) {
                __atomic_store_n(&st->mode, Z8_FP_MODE_REID, __ATOMIC_RELEASE);
                if (w_mode_mirror()) __atomic_store_n(w_mode_mirror(), Z8_FP_MODE_REID, __ATOMIC_RELEASE);
#ifndef Z8_FACEPRIO_HOST_TEST
                __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_SAVE_FACEPRIO, __ATOMIC_RELEASE);
#endif
            }
            uint32_t vclip = Z8_VOICE_CLIP_NONE;
            if (save_ok && ui->enroll_target_person>=0 && st->mode==Z8_FP_MODE_REID) {
                const volatile z8_subject_db_t *post=w_subject_db();
                sh->check_person=(uint32_t)ui->enroll_target_person;
                sh->check_frame=post ? post->frame_id : st->last_frame_id;
                sh->check_seq=st->l0_tap.seq;
                sh->check_count=sh->check_hits=0;
                sh->check_generation=ui->fp_gallery_dirty_gen;
                sh->check_start_us=now;
                sh->check_result=1u;
            }
            z8_enroll_ux_on_save_done(&sh->ux, save_ok, now, &vclip);
            z8_enroll_shared_post_voice(vclip);
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_code = save_ok ? Z8_AI_HUD_ENROLL_SAVED : Z8_AI_HUD_ENROLL_ERR;
            ui->enroll_hud_until_us = now + Z8_FP_TOAST_DURATION_US;
            fp_enroll_reset_session_lock(fp_worker_ctx_get(0), ui);
            __atomic_store_n(&ui->enroll_state, save_ok ? Z8_ENROLL_SUCCESS : Z8_ENROLL_ERROR, __ATOMIC_RELEASE);
        } else {
            sh->ux.phase = Z8_UX_SAVING;
            sh->ux.coach_code = Z8_COACH_SAVING;
            sh->ux.stability_q8 = 255u;
            z8_enroll_shared_publish_hud();
        }
        return 0;
    }

    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(1, Z8_AI_CTX_PART_ENROLL);
    if (!ctx) return -3;
    volatile Z8AiHubState *hub = fp_ai_hub();

    /* Stage 1+2 Unified Zero-LL/SC Workspace Bakery + Per-Owner Multi-Reader Lease */
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (!z8_ai_rg_ws_trylock(rg, Z8_AI_WS_PART_ENROLL)) {
        return -6;
    }
    uint32_t start_epoch = 0u;
    int allow_slot3 = 1;
    if (!z8_ai_rg_acquire_reader(
            hub, Z8_AI_OWN_CPU1_ENROLL,
            Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CPU_MODELS | Z8_AI_RFLAG_CORE2_HW,
            &start_epoch)) {
        if (z8_ai_rg_c2_is_quarantined(rg) &&
            z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_CPU1_ENROLL, Z8_AI_RFLAG_CPU_MODELS, &start_epoch)) {
            allow_slot3 = 0; /* Core 2 Slot 35 quarantined: safely degrade to CPU1 A1a/Land5 */
        } else {
            z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_ENROLL);
            sh->ux.phase        = Z8_UX_WAIT_MODEL;
            sh->ux.coach_code   = Z8_COACH_WAIT_MODEL;
            sh->ux.stability_q8 = 0u;
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
            return 0;
        }
    }
    __atomic_store_n(&ctx->ws_busy, 1u, __ATOMIC_RELEASE);
    int rc = fp_enroll_tick_body(ui, st, sh, ctx, hub, es, now, &kev, start_epoch, allow_slot3);
    __atomic_store_n(&ctx->ws_busy, 0u, __ATOMIC_RELEASE);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_CPU1_ENROLL);
    z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_ENROLL);
    return rc;
}

static FP_ENROLL_SECTION int fp_enroll_tick_body(
    volatile Z8AiUiState         *ui,
    volatile z8_faceprio_state_t *st,
    Z8EnrollSharedBlock          *sh,
    z8_fp_worker_ctx_t           *ctx,
    volatile Z8AiHubState        *hub,
    uint32_t                      es,
    uint64_t                      now,
    const Z8EnrollKeyEvents      *kev_p,
    uint32_t                      start_epoch,
    int                           allow_slot3
) {
    Z8EnrollKeyEvents kev = *kev_p;

    uint32_t r124_mask = __atomic_load_n(&ui->enroll_reserved[Z8_AI_UI_RES_R124_FEAT_MASK], __ATOMIC_ACQUIRE);
    sh->ux.r124_feat_mask = r124_mask;
    int use_96px        = z8_enroll_r124_feat_bit_on(r124_mask, Z8_ENROLL_R124_FEAT_96PX_POSE);
    int use_multi_lock  = z8_enroll_r124_feat_bit_on(r124_mask, Z8_ENROLL_R124_FEAT_MULTI_LOCK);
    int use_side_relax  = z8_enroll_r124_feat_bit_on(r124_mask, Z8_ENROLL_R124_FEAT_SIDE_RELAX);
    int use_either_side = z8_enroll_r124_feat_bit_on(r124_mask, Z8_ENROLL_R124_FEAT_EITHER_SIDE);
    int use_eye_axis    = z8_enroll_r124_feat_bit_on(r124_mask, Z8_ENROLL_R124_FEAT_EYE_AXIS);

    /* Latch early-finish DISP press across CAPTURING/EXTRACTING/ARMED so presses are never dropped! */
    if (kev.disp_pressed != 0u && ui->enroll_angles_done >= 1u) {
        sh->ux.req_finish = 1u;
    }

    /* Duplicate warning confirmation state: OK merges angle into matched existing VIP */
    if (es == Z8_ENROLL_DUP_WARN) {
        st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 1u;
        ui->enroll_hud_code = Z8_AI_HUD_ENROLL_DUP;
        sh->ux.phase = Z8_UX_DUP_WARN;
        sh->ux.coach_code = Z8_COACH_DUP_WARN;
        z8_enroll_shared_publish_hud();
        if (kev.ok_pressed != 0u) {
            int32_t dp = ui->enroll_dup_person;
            int32_t verified_sim=0;
            if (dp >= 0 && dp < (int32_t)Z8_ENROLL_MAX_UI_PERSONS &&
                z8_ai_rg_epoch_fresh(hub, start_epoch) &&
                dp==en_duplicate(ctx,&verified_sim) &&
                fp_enroll_commit_pending(ctx, st, ui, dp)) {
                sh->ux.phase = Z8_UX_SAVING;
                sh->ux.coach_code = Z8_COACH_SAVING;
                sh->ux.stability_q8 = 255u;
                z8_enroll_shared_publish_hud();
                ui->enroll_hud_code = Z8_AI_HUD_ENROLL_SAVED;
                ui->enroll_hud_until_us = now + Z8_FP_TOAST_DURATION_US;
                __atomic_store_n(&ui->enroll_state, Z8_ENROLL_SAVING, __ATOMIC_RELEASE);
                return 1;
            }
            z8_enroll_ux_on_error(&sh->ux, Z8_UX_ERR_EXTRACT, now);
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_ERR;
            ui->enroll_hud_until_us = now + Z8_FP_TOAST_DURATION_US;
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ERROR, __ATOMIC_RELEASE);
        }
        return 0;
    }

    /* Ensure Layer 0 NV12 tap flows while framing/capturing */
    st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 1u;

    /* Locate available neural backends */
    fp_hub_models_t hm;
    fp_hub_fetch_models(hub, 0, allow_slot3, &hm);
    const void             *facenp_ptr   = allow_slot3 ? hm.facenp_ptr : (const void *)0;
    uint32_t                facenp_bytes = allow_slot3 ? hm.facenp_bytes : 0u;
    const z8_a1a_model_t   *a1a_mdl      = hm.a1a_mdl;
    const z8_land5_model_t *land5_mdl    = hm.land5_mdl;
    int models_loading = (int)hm.models_loading;
    ctx->t463.a1a_fp   = a1a_mdl ? a1a_mdl->model_fingerprint : 0u;
    ctx->t463.land5_fp = land5_mdl ? land5_mdl->model_fingerprint : 0u;
    fp_refresh_facenp_audit(&ctx->t463, hub, facenp_ptr, facenp_bytes);
    fp_audit_gallery_facenp_trust(&ctx->t463, &ctx->gallery_v2, ctx->gal_v2_loaded, 0);
    int facenp_usable_enr = (facenp_ptr != (const void *)0 && ctx->t463.facenp_pcs_bad == 0u) ? 1 : 0;
    int has_r3 = (ctx->model.magic == Z8_FACE_MODEL_MAGIC) ? 1 : 0;
    int models_ready = (facenp_usable_enr || a1a_mdl != (const z8_a1a_model_t *)0 || has_r3) ? 1 : 0;

    /* Post-4/4 Bug #3b fix: hold cleanly in WAIT_MODEL while async AI loader is active! */
    if (!models_ready || !land5_mdl) {
        if (models_loading) {
            sh->ux.phase        = Z8_UX_WAIT_MODEL;
            sh->ux.coach_code   = Z8_COACH_WAIT_MODEL;
            sh->ux.stability_q8 = 0u;
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
            return 0;
        }
        z8_enroll_ux_on_error(&sh->ux, Z8_UX_ERR_NO_MODEL, now);
        z8_enroll_shared_publish_hud();
        ui->enroll_last_err = Z8_ENROLL_ERR_NO_MODEL;
        ui->enroll_hud_code = Z8_AI_HUD_ENROLL_ERR;
        ui->enroll_hud_until_us = now + Z8_FP_TOAST_DURATION_US;
        __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ERROR, __ATOMIC_RELEASE);
        return -3;
    }
    if (ui->enroll_target_person < 0 && ctx->gal_v2_loaded &&
        ctx->gallery_v2.person_count >= Z8_ENROLL_MAX_UI_PERSONS) {
        z8_enroll_ux_on_error(&sh->ux, Z8_UX_ERR_FULL, now);
        z8_enroll_shared_publish_hud();
        ui->enroll_last_err = Z8_ENROLL_ERR_FULL;
        ui->enroll_hud_code = Z8_AI_HUD_ENROLL_ERR;
        ui->enroll_hud_until_us = now + Z8_FP_TOAST_DURATION_US;
        __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ERROR, __ATOMIC_RELEASE);
        return -3;
    }

    /* State: Z8_ENROLL_EXTRACTING — run dual-backend extraction on sharpest captured ROI (rois[5]) */
    if (es == Z8_ENROLL_EXTRACTING) {
        ui->enroll_hud_code = Z8_AI_HUD_ENROLL_BUSY;
        sh->ux.phase = Z8_UX_EXTRACTING;
        sh->ux.coach_code = Z8_COACH_EXTRACTING;
        sh->ux.stability_q8 = 255u;
        z8_enroll_shared_publish_hud();

        __typeof__(ctx->blend) *blend=&ctx->blend;
        if (blend->used==3) {
            if (!hub || !facenp_usable_enr || !a1a_mdl || models_loading) blend->used=0;
            else {
                uint32_t crc[3]={hub->slots[Z8_AI_SLOT_FACENP].computed_crc32,
                                 hub->slots[Z8_AI_SLOT_FACE_A1A].computed_crc32,
                                 hub->slots[Z8_AI_SLOT_FACE_LAND5].computed_crc32};
                for (unsigned j=0;j<3;j++) {
                    if (!blend->next) blend->model_crc[j]=crc[j];
                    if (crc[j]!=blend->model_crc[j]) blend->used=0;
                }
            }
        }
        int secondary=(blend->used==3 && blend->next<2);
        z8_fp_roi_slot_t *best_slot=secondary ? &blend->roi[blend->next] : &ctx->rois[5];
        if (ctx->enroll_cap_rot_mode==1u || ctx->enroll_cap_rot_mode==2u) {
            if (!fp_enroll_rotate_nv12_slot(best_slot,&ctx->rois[4],ctx->enroll_cap_rot_mode)) {
                if (secondary) {blend->used=0;return 0;}
                ui->enroll_last_err=Z8_ENROLL_ERR_EXTRACT;
                z8_enroll_ux_on_error(&sh->ux,Z8_UX_ERR_EXTRACT,now);
                __atomic_store_n(&ui->enroll_state,Z8_ENROLL_ERROR,__ATOMIC_RELEASE);
                return -8;
            }
            fp_enroll_copy_roi_slot(best_slot,&ctx->rois[4]);
            if (!secondary) ctx->enroll_cap_rot_mode=0;
        }
        z8_nv12_frame_t roi_frame;
        roi_frame.y_plane   = best_slot->y_buf;
        roi_frame.uv_plane  = best_slot->uv_buf;
        roi_frame.width     = best_slot->roi_w;
        roi_frame.height    = best_slot->roi_h;
        roi_frame.y_stride  = best_slot->roi_w;
        roi_frame.uv_stride = best_slot->roi_w;

        ctx->enroll_pend_mask = 0u;
        void    *slot3_arena_va  = (void *)0;
        uint32_t slot3_arena_dsp = 0u;
        int is_video_ext = (w_read_photo_video_mode() != 0u) ? 1 : 0;
        /* Post-4/4 Bug #3b fix: route Core 2 FACENP_V2 via mode-aware router! */
        z8_face_backend_choice_t enr_backend = Z8_FACE_BACKEND_CPU1_A1A;
        if (facenp_usable_enr && hub) {
            enr_backend = z8_ai_select_face_backend(
                hub, (const z8_ai_loader_ops_t *)0, Z8_SUBJ_MODE_PEOPLE, is_video_ext
            );
        }
        if (enr_backend == Z8_FACE_BACKEND_NEUPRO_XL && facenp_usable_enr && hub &&
            fp_get_slot3_arena(&slot3_arena_va, &slot3_arena_dsp) == 0 &&
            slot3_arena_va != (void *)0) {
            uint32_t facenp_dsp_va = slot3_arena_dsp + hub->slots[Z8_AI_SLOT_FACENP].target_offset;
            int8_t fn_tmp[128];
            int32_t lm_q8[10];
            z8_sim_xform_q12_t xf;
            xf.a_q12 = 4096; xf.b_q12 = 0; xf.tx_q12 = 0; xf.ty_q12 = 0; xf.valid = 0;
            fp_facenp_env_t fe = { land5_mdl, facenp_ptr, slot3_arena_va, facenp_bytes, facenp_dsp_va, slot3_arena_dsp };
            uint8_t fmeta = 0u;
#if defined(Z8_ENROLL_DETAIL)
            ctx->align_index=secondary ? blend->next+2u : 1u;
#endif
            if (fp_run_facenp_v2_or_v3(
                    ctx, &fe, &roi_frame, best_slot, fn_tmp,
                    (int16_t *)0, (uint8_t *)0, lm_q8, &xf, &fmeta) == Z8_FACENP_OK) {
                for (uint32_t d = 0u; d < 64u; ++d) {
                    ctx->enroll_pend_fn[d]    = fn_tmp[d];
                    ctx->enroll_pend_fn_hi[d] = fn_tmp[64u + d];
                }
                ctx->enroll_pend_fn_dim = (fmeta & 2u) ? Z8_FACENP_V3_EMB_DIM : Z8_FACENP_EMB_DIM;
                ctx->enroll_pend_mask |= 1u;
            }
#if defined(Z8_ENROLL_DETAIL)
            ctx->align_index=0;
#endif
        }
        if (a1a_mdl) {
            int rc_a1a = -1;
            if (land5_mdl) {
                rc_a1a = z8_a1a_align_and_infer_nv12(
                    land5_mdl, a1a_mdl, &roi_frame,
                    best_slot->local_req.x0, best_slot->local_req.y0,
                    best_slot->local_req.x1, best_slot->local_req.y1,
                    1, ctx->a1a_ws, sizeof(ctx->a1a_ws),
                    ctx->enroll_pend_a1a, NULL);
            } else if (z8_nv12_crop_face_64x64_rgb0(&roi_frame, &best_slot->local_req, ctx->crop_buf_16k) == 0) {
                rc_a1a = z8_a1a_infer_neon(
                    a1a_mdl, ctx->crop_buf_16k, ctx->a1a_ws, Z8_A1A_SCRATCH_BYTES, ctx->enroll_pend_a1a);
            }
            if (rc_a1a == 0) ctx->enroll_pend_mask |= 2u;
        }
        /* Stage 4: verify SLOT3_EPOCH freshness before storing/committing extracted features */
        Z8_CONC_INJECT(Z8_CONC_PT_READER_BEFORE_PUBLISH, (uint32_t)Z8_AI_OWN_CPU1_ENROLL, start_epoch);
        if (hub && !z8_ai_rg_epoch_fresh(hub, start_epoch)) {
            volatile Z8AiResGuardState *rg_e = z8_ai_rg_state();
            uint32_t sd = __atomic_load_n(&rg_e->stale_result_dropped, __ATOMIC_RELAXED);
            __atomic_store_n(&rg_e->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
            ctx->enroll_pend_mask = 0u;
            return 0;
        }
        if (en_store_or_fuse(ctx)) return 0;
        if (ctx->enroll_pend_mask == 0u && has_r3) {
            if (z8_nv12_crop_face_64x64_rgb0(&roi_frame, &best_slot->local_req, ctx->crop_buf_16k) == 0) {
                z8_facenet_infer_neon(&ctx->model, ctx->crop_buf_16k, ctx->scratch_32k, ctx->enroll_pend_r3);
                ctx->enroll_pend_mask |= 4u;
            }
        }

        if (ctx->enroll_pend_mask == 0u) {
            z8_enroll_ux_on_error(&sh->ux, Z8_UX_ERR_EXTRACT, now);
            z8_enroll_shared_publish_hud();
            ui->enroll_last_err = Z8_ENROLL_ERR_EXTRACT;
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_ERR;
            ui->enroll_hud_until_us = now + Z8_FP_TOAST_DURATION_US;
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ERROR, __ATOMIC_RELEASE);
            return -8;
        }

        /* r124/r126/r131 Multi-Frontal Anchor Identity Gate (64-D & 128-D ASan-safe!) */
        int8_t p_fn128[128], p_a1a128[128], s0_fn128[128];
        fp_pack128(p_fn128,  ctx->enroll_pend_fn,  ctx->enroll_pend_fn_hi);
        fp_pack128(p_a1a128, ctx->enroll_pend_a1a, (const int8_t *)0);
        fp_pack128(s0_fn128, ctx->enroll_step0_fn, ctx->enroll_step0_fn_hi);
        int id_mismatch = 0;
        ctx->enroll_cap_anc_sim_q15 = 32767;
        int32_t cap_ayaw = (int32_t)ctx->enroll_cap_raw_yaw_q8;
        if (cap_ayaw < 0) cap_ayaw = -cap_ayaw;
        int is_side_cap = (cap_ayaw > Z8_POSE_FRONT_ENTER_Q8) ? 1 : 0;
        if (ui->enroll_target_person >= 0 &&
            ui->enroll_target_person < (int32_t)Z8_ENROLL_MAX_UI_PERSONS &&
            ctx->gal_v2_loaded != 0u) {
            uint32_t tp = (uint32_t)ui->enroll_target_person;
            {
                int fn_dim_ok = (ctx->gal_v2_loaded != 0u &&
                                 (uint32_t)ctx->enroll_pend_fn_dim == ctx->gallery_v2.embed_dim);
                int has_fn = ((ctx->enroll_pend_mask & 1u) != 0u && fn_dim_ok &&
                              z8_face_gallery_v2_person_has_backend(&ctx->gallery_v2, tp, Z8_FACE_TAG_BACKEND_FACENP));
                int has_a1 = ((ctx->enroll_pend_mask & 2u) != 0u &&
                              z8_face_gallery_v2_person_has_backend(&ctx->gallery_v2, tp, Z8_FACE_TAG_BACKEND_A1A));
                int leg_fn = 0, leg_a1 = 0;
                int32_t anc_fn = -32768, anc_a1 = -32768;
                if (has_fn) {
                    anc_fn = z8_face_gallery_v2_score_slot0_anchor(
                        &ctx->gallery_v2, tp, p_fn128, Z8_FACE_TAG_BACKEND_FACENP, &leg_fn
                    );
                }
                if (has_a1) {
                    anc_a1 = z8_face_gallery_v2_score_slot0_anchor(
                        &ctx->gallery_v2, tp, p_a1a128, Z8_FACE_TAG_BACKEND_A1A, &leg_a1
                    );
                }
                int chk_fn = (has_fn && !leg_fn && anc_fn > -32768) ? 1 : 0;
                int chk_a1 = (has_a1 && !leg_a1 && anc_a1 > -32768) ? 1 : 0;
                if (!chk_fn && !chk_a1) {
                    id_mismatch=1;
                    ctx->enroll_cap_anc_sim_q15=0;
                } else if ((ui->enroll_pose_idx&3u)==0u &&
                           !en_allow_front(&ctx->gallery_v2,tp,chk_fn?p_fn128:0,chk_a1?p_a1a128:0)) {
                    id_mismatch=1;
                } else if (!fp_enroll_check_id_match(chk_fn, anc_fn, chk_a1, anc_a1, is_side_cap, use_side_relax)) {
                    id_mismatch = 1;
                }
                if (has_fn && anc_fn > -32768) ctx->enroll_cap_anc_sim_q15 = (int16_t)anc_fn;
                else if (has_a1 && anc_a1 > -32768) ctx->enroll_cap_anc_sim_q15 = (int16_t)anc_a1;
            }
        } else if (ui->enroll_angles_done > 0u && ctx->enroll_step0_mask != 0u) {
            uint8_t common = (uint8_t)((ctx->enroll_pend_mask & ctx->enroll_step0_mask) & 3u);
            if (common == 0u) {
                id_mismatch = 1;
                ctx->enroll_cap_anc_sim_q15 = 0;
            } else {
                int has_fn = ((common & 1u) != 0u) ? 1 : 0;
                int has_a1 = ((common & 2u) != 0u) ? 1 : 0;
                uint32_t fdim = (ctx->enroll_pend_fn_dim == Z8_FACENP_V3_EMB_DIM &&
                                 ctx->enroll_step0_fn_dim == Z8_FACENP_V3_EMB_DIM)
                              ? Z8_FACENP_V3_EMB_DIM : 64u;
                int32_t s_fn = has_fn ? fp_cosine_q7_to_q15_dim(p_fn128, s0_fn128, fdim) : -32768;
                int32_t s_a1 = has_a1 ? fp_cosine_q7_to_q15(ctx->enroll_pend_a1a, ctx->enroll_step0_a1a) : -32768;
                if (!fp_enroll_check_id_match(has_fn, s_fn, has_a1, s_a1, is_side_cap, use_side_relax)) {
                    id_mismatch = 1;
                }
                ctx->enroll_cap_anc_sim_q15 = (int16_t)(has_fn ? s_fn : s_a1);
            }
        }
        int32_t dsim=-32768;
        int dup_p=-1;
        if (ui->enroll_target_person<0 && ctx->gal_v2_loaded && ctx->gallery_v2.person_count) {
            dup_p=en_duplicate(ctx,&dsim);
            if (dup_p==-2) id_mismatch=1;
        }
        if (id_mismatch) {
            ctx->enroll_pend_mask = 0u;
            ctx->enroll_pose_valid = 0u;
            ui->enroll_last_err = Z8_ENROLL_ERR_ID_MISMATCH;
            sh->ux.phase = Z8_UX_ARMED;
            sh->ux.coach_code = Z8_COACH_WRONG_PERSON;
            sh->ux.steady_start_us = 0u;
            sh->ux.stability_q8 = 0u;
            sh->ux.last_coach_voice_us = now;
            sh->ux.last_coach_code = Z8_COACH_WRONG_PERSON;
            fp_enroll_publish_telemetry(
                ctx, ui, sh, ctx->enroll_cap_raw_yaw_q8, ctx->enroll_cap_raw_pitch_q8, 0,
                ctx->enroll_cap_flip_err, Z8_COACH_WRONG_PERSON,
                fp_read_ss_selected_gid(), ctx->enroll_lock_gid, ctx->enroll_lock_matched_ss,
                Z8_ENROLL_MATCH_LOCKED_GID, fp_enroll_af_can_lr_select(sh),
                ctx->enroll_lock_user_picked, 0u, 1u, 0
            );
            z8_enroll_shared_post_voice(Z8_VOICE_CLIP_WRONG_PERSON);
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ARMED, __ATOMIC_RELEASE);
            return 0;
        }

        /* Only unambiguous dual manual matches are offered for confirmation. */
        {
            if (dup_p >= 0) {
                uint32_t vclip = Z8_VOICE_CLIP_NONE;
                z8_enroll_ux_on_duplicate(&sh->ux, dup_p, dsim, now, &vclip);
                z8_enroll_shared_post_voice(vclip);
                z8_enroll_shared_publish_hud();
                ui->enroll_dup_person  = dup_p;
                ui->enroll_dup_sim_q15 = dsim;
                ui->enroll_hud_code    = Z8_AI_HUD_ENROLL_DUP;
                __atomic_store_n(&ui->enroll_state, Z8_ENROLL_DUP_WARN, __ATOMIC_RELEASE);
                return 1;
            }
        }

        /* Save Step 0 embeddings & lock session target for Steps 2/3/4 */
        if (ui->enroll_angles_done == 0u) {
            ctx->enroll_step0_mask = 0u;
            if ((ctx->enroll_pend_mask & 1u) != 0u) {
                for (uint32_t d = 0u; d < 64u; ++d) {
                    ctx->enroll_step0_fn[d]    = ctx->enroll_pend_fn[d];
                    ctx->enroll_step0_fn_hi[d] = ctx->enroll_pend_fn_hi[d];
                }
                ctx->enroll_step0_fn_dim = ctx->enroll_pend_fn_dim;
                ctx->enroll_step0_mask |= 1u;
            }
            if ((ctx->enroll_pend_mask & 2u) != 0u) {
                for (uint32_t d = 0u; d < 64u; ++d) ctx->enroll_step0_a1a[d] = ctx->enroll_pend_a1a[d];
                ctx->enroll_step0_mask |= 2u;
            }
            if (ctx->enroll_lock_gid >= 0) {
                ctx->enroll_lock_active      = 1u;
                ctx->enroll_lock_user_picked = 1u;
            }
        }

        if (!fp_enroll_commit_pending(ctx, st, ui, ui->enroll_target_person)) {
            z8_enroll_ux_on_error(&sh->ux, ui->enroll_last_err ? ui->enroll_last_err : Z8_UX_ERR_EXTRACT, now);
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_ERR;
            ui->enroll_hud_until_us = now + Z8_FP_TOAST_DURATION_US;
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ERROR, __ATOMIC_RELEASE);
            return -9;
        }

        /* Push exact burst-winner yaw/pitch into UX ctx so Step 0 latches frontal baseline
         * and Step 2 latches first_side_sign before advancing to Step 3! */
        z8_enroll_ux_set_step_pose(&sh->ux, ctx->enroll_cap_raw_yaw_q8, ctx->enroll_cap_raw_pitch_q8);
        uint32_t vclip = Z8_VOICE_CLIP_NONE;
        z8_enroll_ux_on_step_committed(&sh->ux, now, &vclip);
        uint8_t finish_req = sh->ux.req_finish;
        sh->ux.req_finish = 0u;
        int finish_now = (sh->ux.phase == Z8_UX_SAVING ||
                          ui->enroll_angles_done >= (uint32_t)sh->ux.total_steps ||
                          ui->enroll_angles_done >= Z8_ENROLL_MAX_ANGLES ||
                          finish_req != 0u);
        if (finish_now) {
            sh->ux.phase        = Z8_UX_SAVING;
            sh->ux.coach_code   = Z8_COACH_SAVING;
            sh->ux.stability_q8 = 255u;
            z8_enroll_shared_publish_hud();
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_SAVED;
            ui->enroll_hud_until_us = now + UINT64_C(2000000);
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_SAVING, __ATOMIC_RELEASE);
        } else {
            z8_enroll_shared_post_voice(vclip);
            z8_enroll_shared_publish_hud();
            ctx->enroll_pose_valid = 0u;
            ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ARMED, __ATOMIC_RELEASE);
        }
        return 1;
    }

    sh->check_result=0u;
    /* States Z8_ENROLL_ARMED & Z8_ENROLL_CAPTURING: read LiveView tap & SubjectDb faces */
    z8_l0_tap_slot_t tap;
    if (!fp_snapshot_l0_tap(&st->l0_tap, &tap) ||
        tap.width < 16u || tap.height < 16u ||
        tap.y_stride < tap.width || tap.uv_stride < tap.width ||
        tap.y_raw == 0u || tap.uv_raw == 0u) {
        ui->enroll_face_ready = Z8_ENROLL_FACE_NONE;
        if (es == Z8_ENROLL_ARMED) ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
        return -4;
    }
    const z8_subject_db_t *db = w_subject_db();
    if (!db) {
        ui->enroll_face_ready = Z8_ENROLL_FACE_NONE;
        return -5;
    }
    uint32_t enroll_db_frame=((const volatile z8_subject_db_t *)db)->frame_id;
    if (!en_epoch(st,db,tap.seq,enroll_db_frame)) goto stale_enroll;
    int32_t cv_w = 0, cv_h = 0;
    w_get_cv_dims(&cv_w, &cv_h);
    if (cv_w <= 0 || cv_h <= 0) { cv_w = (int32_t)tap.width; cv_h = (int32_t)tap.height; }

    z8_face_coord_cfg_t coord_cfg;
    int32_t en_og_h = (w_read_photo_video_mode() != 0u && w_is_open_gate_3x2()) ? (int32_t)tap.height : 0;
    if (!z8_face_coord_init(&coord_cfg, cv_w, cv_h, (int32_t)tap.width, (int32_t)tap.height, 0, en_og_h)) {
        return -5;
    }
    coord_cfg.rot_mode = w_read_camera_rot_mode();

    if (now<ctx->en_last_valid_us || now-ctx->en_last_valid_us>250000u) {
        sh->ux.steady_start_us=0; sh->ux.ready_latched=0;ctx->enroll_pose_valid=0;
    }

    int32_t man_gid = -1, ss_gid = -1;
    int is_man = 0;
    fp_enroll_read_ss_manual(&man_gid, &ss_gid, &is_man);
    uint8_t af_lr_cap = fp_enroll_af_can_lr_select(sh);
    /* r128: If user switched to Single/Pinpoint/Dynamic/3D mid-session on Step 0, clear prior L/R latch! */
    if (af_lr_cap == Z8_AF_SEL_CAP_NO_LR && ui->enroll_angles_done == 0u && es == Z8_ENROLL_ARMED) {
        ctx->enroll_lock_user_picked = 0u;
    }

    z8_face_geom_result_t geom_res[Z8_FP_MAX_ROIS_PER_TICK];
    uint32_t total_faces = 0u;
    uint32_t cand_count = use_multi_lock
                        ? z8_face_geom_collect_prioritized(
                              db, &coord_cfg, geom_res, Z8_FP_MAX_ROIS_PER_TICK,
                              man_gid, ss_gid, &total_faces, hub)
                        : z8_face_geom_collect_all(
                              db, &coord_cfg, geom_res, Z8_FP_MAX_ROIS_PER_TICK, hub);
    if (!use_multi_lock || total_faces < cand_count) {
        total_faces = cand_count;
    }

    if (!en_epoch(st,db,tap.seq,enroll_db_frame)) {
stale_enroll:
        sh->stale_drops++;
        /* 4.63 P1: Within <= 150 ms of last valid eval, transient producer race clears ONLY
         * req_capture and returns -4 without clobbering HUD, stability_q8, or ready_latched! */
        sh->ux.req_capture=0;
        if (es==Z8_ENROLL_ARMED && !kev.ok_pressed && ctx->en_last_valid_us &&
            now>=ctx->en_last_valid_us && (now-ctx->en_last_valid_us)<=UINT64_C(150000)) {
            return -4;
        }
        ui->enroll_face_ready=Z8_ENROLL_FACE_NONE;
        if(es==Z8_ENROLL_ARMED){
            sh->ux.ready_latched=0;sh->ux.steady_start_us=0;
            if(!ctx->en_last_valid_us || now<ctx->en_last_valid_us ||
               now-ctx->en_last_valid_us>UINT64_C(150000)) {
                ctx->aim.count=0;ctx->aim.miss_streak=0;ctx->t463.aim_kin.valid=0;ctx->enroll_pose_valid=0;
            }
            /* A rejected pair supplies zero evidence of a newly detected
             * face. Only a coherent eval may replace NO_FACE. */
            if(sh->ux.coach_code==Z8_COACH_NO_FACE) {
                sh->ux.stability_q8=0;
                return -4;
            }
            if(sh->ux.coach_code!=Z8_COACH_WAIT_POSE || sh->ux.stability_q8){
                sh->ux.stability_q8=0;sh->ux.coach_code=Z8_COACH_WAIT_POSE;
                z8_enroll_shared_publish_hud();
            }
        }
        return -4;
    }
    ctx->en_last_valid_us=now;
    /* Detect fresh enroll session start without intervening IDLE tick */
    if (es == Z8_ENROLL_ARMED && ui->enroll_angles_done == 0u &&
        sh->ux.step_enter_us != 0u && ctx->enroll_session_begin_us != sh->ux.step_enter_us) {
        fp_enroll_reset_session_lock(ctx, (volatile Z8AiUiState *)0);
        ctx->enroll_session_begin_us = sh->ux.step_enter_us;
    }

    /* 4.63 P0-4: Snapshot locked box BEFORE fp_enroll_select_target overwrites enroll_lock_cx/cy! */
    int     burst_had_prev = (es == Z8_ENROLL_CAPTURING && ctx->enroll_lock_active != 0u &&
                              ctx->enroll_lock_w > 0 && ctx->enroll_lock_h > 0) ? 1 : 0;
    int32_t burst_prev_cx  = (int32_t)ctx->enroll_lock_cx;
    int32_t burst_prev_cy  = (int32_t)ctx->enroll_lock_cy;
    int32_t burst_prev_w   = (int32_t)ctx->enroll_lock_w;
    int32_t burst_prev_h   = (int32_t)ctx->enroll_lock_h;

    fp_enroll_target_sel_t tsel;
    fp_enroll_select_target(
        ctx, db, &coord_cfg, geom_res, cand_count,
        man_gid, ss_gid, is_man,
        (kev.lr_pressed && af_lr_cap == Z8_AF_SEL_CAP_AUTO_LR) ? 1 : 0,
        (es == Z8_ENROLL_CAPTURING) ? 1 : 0,
        ui->enroll_angles_done, use_multi_lock, &tsel
    );
    uint32_t pick_i = tsel.pick_i;
    int32_t fw = tsel.found ? (geom_res[pick_i].face_lv.x1 - geom_res[pick_i].face_lv.x0) : 0;
    int32_t fh = tsel.found ? (geom_res[pick_i].face_lv.y1 - geom_res[pick_i].face_lv.y0) : 0;

    if (es == Z8_ENROLL_ARMED) {
        int auto_cap = (__atomic_load_n(&ui->enroll_trigger_mode, __ATOMIC_ACQUIRE) == Z8_ENROLL_TRIG_AF_AUTO) ? 1 : 0;
        /* Resync UX state cleanly if enrollment was armed externally (e.g. host test harness) */
        if (sh->ux.phase != Z8_UX_ARMED && sh->ux.phase != Z8_UX_WAIT_MODEL &&
            sh->ux.phase != Z8_UX_STEP_OK) {
            uint32_t init_clip = Z8_VOICE_CLIP_NONE;
            z8_enroll_ux_begin(&sh->ux, ui->enroll_target_person,
                               1u, /* Same one-burst policy as LiveView arming. */
                               auto_cap, models_ready, now, &init_clip);
            sh->ux.r124_feat_mask = r124_mask;
            sh->ux.steps_done = (uint8_t)ui->enroll_angles_done;
            if (ui->enroll_target_person >= 0) {
                uint32_t pslot = ui->enroll_pose_idx & 3u;
                sh->ux.step_idx     = (uint8_t)pslot;
                sh->ux.is_add_angle = (pslot != 0u) ? 1u : 0u;
                init_clip = sh->ux.is_add_angle ? Z8_VOICE_CLIP_ADD_SIDE : Z8_VOICE_CLIP_FRONT;
            } else {
                sh->ux.step_idx   = (uint8_t)(ui->enroll_angles_done < sh->ux.total_steps
                                              ? ui->enroll_angles_done : (sh->ux.total_steps - 1u));
            }
            ctx->enroll_session_begin_us = sh->ux.step_enter_us;
            __atomic_store_n(&sh->enroll_audio_active, 1u, __ATOMIC_RELEASE);
            z8_enroll_shared_post_voice(init_clip);
        }
        sh->ux.auto_capture_on = auto_cap ? 1u : 0u;
        sh->ux.r124_feat_mask  = r124_mask;

        uint32_t req_cap = kev.ok_pressed ? 1u : 0u;
        if (req_cap != 0u) {
            sh->ux.req_capture = 1u;
            /* Explicit OK/S2 press on a valid Nikon AF-boxed target confirms & locks that face! */
            if (use_multi_lock && af_lr_cap == Z8_AF_SEL_CAP_AUTO_LR && tsel.found && !tsel.user_manual_sel &&
                (tsel.match_method == Z8_ENROLL_MATCH_AF_GID ||
                 tsel.match_method == Z8_ENROLL_MATCH_HEAD_FACE_IOU ||
                 tsel.match_method == Z8_ENROLL_MATCH_MANUAL_LR)) {
                tsel.user_manual_sel         = 1u;
                tsel.af_target_sel           = 1u;
                ctx->enroll_lock_user_picked = 1u;
                fp_enroll_latch_box(ctx, &geom_res[pick_i], tsel.matched_ss_gid);
            }
        }
        if (ui->enroll_angles_done == 0u) {
            ctx->enroll_step0_mask = 0u;
        }

        /* 10 Hz framing LAND5 pose, sharpness & visual anti-occlusion probe
         * (r124: upgraded to full 96px crop matching burst capture within 300 us lock budget!) */
        int pose_phase_blocked = 0;
        if (req_cap == 0u && land5_mdl != (const z8_land5_model_t *)0 &&
            tsel.found && fw >= 24 && fh >= 24 &&
            (!ctx->enroll_pose_valid || now < ctx->enroll_pose_ts_us ||
             (now - ctx->enroll_pose_ts_us) >= UINT64_C(100000))) {
            int have_c0_p = 0;
            uint64_t c0_us_p = 0u, p_now = 0u;
            fp_sample_c0_cadence(st, ctx, &have_c0_p, &c0_us_p, &p_now);
            int is_vid_p = (w_read_photo_video_mode() != 0u) ? 1 : 0;
            if (!fp_phase_window_open(st, ctx, have_c0_p, c0_us_p, p_now, is_vid_p)) {
                pose_phase_blocked = 1;
            } else if (w_pool_lock_timed(Z8_FP_POOL_LOCK_WAIT_MS)) {
                uint64_t lt0 = w_now_us();
                int pok = 0, pabort = 0;
                if (en_epoch(st,db,tap.seq,enroll_db_frame) && w_pool_owns_source((uintptr_t)tap.y_raw)) {
                    ctx->rois[0].group_id = geom_res[pick_i].group_id;
                    pok = fp_enroll_copy_face_roi_locked(&tap, &geom_res[pick_i].crop_req,
                                                         use_96px, lt0, &pabort, &ctx->rois[0]);
                }
                w_pool_unlock();
                fp_record_lock_hold(st, ctx, lt0, w_now_us(), pabort);
                if (pok && en_epoch(st,db,tap.seq,enroll_db_frame)) {
                    st->reserved[Z8_FP_RES_ROI_COPIES]++;
                    const z8_fp_roi_slot_t *ps = &ctx->rois[0];
                    z8_nv12_frame_t pfr;
                    pfr.y_plane   = ps->y_buf;
                    pfr.uv_plane  = ps->uv_buf;
                    pfr.width     = ps->roi_w;
                    pfr.height    = ps->roi_h;
                    pfr.y_stride  = ps->roi_w;
                    pfr.uv_stride = ps->roi_w;
                    ctx->enroll_pose_sharp = z8_face_crop_sharpness_y(
                        ps->y_buf, ps->roi_w,
                        ps->local_req.x0, ps->local_req.y0, ps->local_req.x1, ps->local_req.y1
                    );
                    int32_t prev_lm_q8[10];
                    int can_smooth_lm = (ctx->enroll_pose_valid && ctx->enroll_pose_has_lm &&
                                         ctx->enroll_pose_gid == geom_res[pick_i].group_id &&
                                         ctx->enroll_pose_roi_step == ps->roi_step &&
                                         now >= ctx->enroll_pose_ts_us &&
                                         (now - ctx->enroll_pose_ts_us) <= UINT64_C(500000));
                    if (can_smooth_lm) {
                        for (uint32_t k = 0u; k < 10u; ++k) prev_lm_q8[k] = ctx->enroll_pose_lm_q8[k];
                    }
                    ctx->enroll_pose_has_lm   = 0u;
                    ctx->enroll_pose_has_vis  = 0u;
                    ctx->enroll_pose_vis_occl = 0u;
                    ctx->enroll_pose_roi_bw   = (int16_t)(ps->local_req.x1 - ps->local_req.x0);
                    ctx->enroll_pose_roi_bh   = (int16_t)(ps->local_req.y1 - ps->local_req.y0);
                    ctx->enroll_pose_roi_rx0  = ps->roi_rx0;
                    ctx->enroll_pose_roi_ry0  = ps->roi_ry0;
                    ctx->enroll_pose_roi_step = ps->roi_step;
                    ctx->enroll_pose_gid      = geom_res[pick_i].group_id;
                    uint8_t new_rot = 0u;
                    if (fp_enroll_run_land5_vis(
                            land5_mdl, &pfr, &ps->local_req, ctx->a1a_ws, use_eye_axis,
                            ctx->enroll_pose_lm_q8, &ctx->enroll_pose_has_vis,
                            &ctx->enroll_pose_flip_err, &ctx->enroll_pose_eye_std_min,
                            &ctx->enroll_pose_eye_std_near, &ctx->enroll_pose_mouth_std_min,
                            &ctx->enroll_pose_vis_occl, &new_rot)) {
                        ctx->enroll_pose_has_lm = 1u;
                        if (can_smooth_lm && ctx->enroll_pose_rot_mode == new_rot) {
                            /* Gentle 3/4 new + 1/4 prev EMA suppresses 1-frame LAND5 micro-jitter */
                            for (uint32_t k = 0u; k < 10u; ++k) {
                                int32_t diff = ctx->enroll_pose_lm_q8[k] - prev_lm_q8[k];
                                if (diff < 0) diff = -diff;
                                if (diff <= (12 << 8)) {
                                    ctx->enroll_pose_lm_q8[k] = (ctx->enroll_pose_lm_q8[k] * 3 + prev_lm_q8[k] + 2) >> 2;
                                }
                            }
                        }
                        ctx->enroll_pose_rot_mode = new_rot;
                    }
                    ctx->enroll_pose_ts_us = now;
                    ctx->enroll_pose_valid = 1u;
                }
            }
        }

        if (!tsel.found || geom_res[pick_i].group_id != ctx->enroll_pose_gid) {
            ctx->enroll_pose_valid     = 0u;
            sh->ux.steady_start_us = 0u;
            sh->ux.last_pose_matched = 0u;
            /* Switching focus target immediately clears previous person's sticky hold! */
            sh->ux.af_lock_until_us    = 0u;
            sh->ux.ready_hold_until_us = 0u;
            sh->ux.ready_latched       = 0u;
            sh->ux.ready_drop_streak   = 0u;
            ctx->af_focus_ok_us        = 0ULL;
            ctx->af_focus_gid          = -1;
            ctx->af_focus_miss_streak  = 0u;
        }
        Z8EnrollFrameInput fr;
        fp_zero_bytes(&fr, sizeof(fr));
        z8_enroll_ux_fill_eval_ctx(&sh->ux, &fr);
        fr.cand_count           = tsel.found ? cand_count : 0u;
        fr.total_face_count     = (uint8_t)(total_faces > 255u ? 255u : total_faces);
        fr.primary_w            = fw;
        fr.primary_h            = fh;
        fr.secondary_area       = tsel.sec_area;
        fr.af_target_selected   = (af_lr_cap == Z8_AF_SEL_CAP_AUTO_LR) ? tsel.af_target_sel : 0u;
        fr.user_manual_selected = tsel.user_manual_sel;
        fr.af_can_lr_select     = af_lr_cap;
        fr.r124_feat_mask       = r124_mask;

        /* 4.62: 350 ms pose_fresh TTL survives 120 Hz S1 phase-window skips without WAIT_POSE flicker. */
        int pose_fresh = (tsel.found && ctx->enroll_pose_gid==geom_res[pick_i].group_id && ctx->enroll_pose_valid && now >= ctx->enroll_pose_ts_us &&
                          (now - ctx->enroll_pose_ts_us) <= UINT64_C(350000));
        if (pose_fresh) {
            fr.has_sharpness = 1u;
            fr.sharpness     = ctx->enroll_pose_sharp;
            fr.roi_bw_px     = ctx->enroll_pose_roi_bw;
            fr.roi_bh_px     = ctx->enroll_pose_roi_bh;
            if (ctx->enroll_pose_has_lm) {
                fr.has_landmarks = 1u;
                for (uint32_t k = 0u; k < 10u; ++k) fr.lm_q8[k] = ctx->enroll_pose_lm_q8[k];
            }
            if (ctx->enroll_pose_has_vis) {
                fr.has_vis_quality = 1u;
                fr.flip_err_q8     = ctx->enroll_pose_flip_err;
                fr.eye_std_min     = ctx->enroll_pose_eye_std_min;
                fr.eye_std_near    = ctx->enroll_pose_eye_std_near;
                fr.mouth_std_min   = ctx->enroll_pose_mouth_std_min;
                fr.vis_occluded    = ctx->enroll_pose_vis_occl;
            }
        }
        uint32_t armed_tgt_pose = use_either_side
            ? z8_enroll_target_pose_for_step_signed(sh->ux.step_idx, sh->ux.total_steps,
                                                    sh->ux.is_add_angle, sh->ux.first_side_sign)
            : z8_enroll_target_pose_for_step(sh->ux.step_idx, sh->ux.total_steps, sh->ux.is_add_angle);
        /* 4.63 P1: Compute current-frame yaw directly from fr.lm_q8 (never 1-tick-stale last_rel_yaw_q8!) */
        int32_t cur_ry = (pose_fresh && fr.has_landmarks != 0u)
                       ? fp_lm_rel_yaw_abs_q8(fr.lm_q8, sh->ux.has_baseline, sh->ux.base_yaw_q8, sh->ux.last_rel_yaw_q8)
                       : (sh->ux.last_rel_yaw_q8 < 0 ? -sh->ux.last_rel_yaw_q8 : sh->ux.last_rel_yaw_q8);
        int is_side_armed = (armed_tgt_pose == Z8_POSE_TARGET_LEFT ||
                             armed_tgt_pose == Z8_POSE_TARGET_RIGHT ||
                             armed_tgt_pose == Z8_POSE_TARGET_SIDE_ANY ||
                             (sh->ux.is_add_angle != 0u && (!pose_fresh || cur_ry >= Z8_POSE_FRONT_ENTER_Q8)) ||
                             (pose_fresh && cur_ry > Z8_POSE_FRONT_ENTER_Q8)) ? 1 : 0;
        if (tsel.found) {
            uint8_t hw_occl = 0u, hw_unst = 0u, hw_eyes = 0u, hw_align = 1u;
            if (fp_eval_hw_face_quality_ex(
                    db, &coord_cfg, geom_res[pick_i].group_id,
                    (pose_fresh && ctx->enroll_pose_has_lm) ? 1 : 0,
                    ctx->enroll_pose_lm_q8,
                    ctx->enroll_pose_roi_rx0, ctx->enroll_pose_roi_ry0,
                    ctx->enroll_pose_roi_step, fw,
                    (use_side_relax && is_side_armed) ? 1 : 0,
                    &hw_occl, &hw_unst, &hw_eyes, &hw_align)) {
                fr.has_hw_quality  = 1u;
                fr.hw_occluded     = hw_occl;
                fr.hw_unstable     = hw_unst;
                fr.hw_eye_count    = hw_eyes;
                fr.hw_eye_align_ok = hw_align;
            }
        }
        /* Key held is a request, not proof of focus.
         * 4.62/4.63: Match HeadInd/FaceInd split GIDs and bridge AF-C servo micro-hunt ticks. */
        uint8_t af_key_held = (__atomic_load_n(&sh->key_filter.af_key_held, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
        int hard_af_loss = 0;
        fr.has_af_focus = 1u;
        fr.af_key_held  = af_key_held;
        fr.af_in_focus  = tsel.found
                        ? fp_af_eval_armed_focus(ctx, geom_res[pick_i].group_id, tsel.matched_ss_gid, now, (int)af_key_held, &hard_af_loss)
                        : fp_af_eval_armed_focus(ctx, -1, -1, now, (int)af_key_held, &hard_af_loss);
        if (!fr.af_in_focus && hard_af_loss && (af_key_held || auto_cap)) {
            sh->ux.af_lock_until_us    = 0u;
            sh->ux.ready_latched       = 0u;
            sh->ux.ready_hold_until_us = 0u;
            sh->ux.ready_drop_streak   = 0u;
            sh->ux.req_capture         = 0u;
        }

        /* 4.63 P0-4: Calibrated 0x0A03BD4D08 motion check (1=SINGLE_SUBJ allowed, 2=MULTI_MOVING resets!)
         * + two-timescale focal-length-calibrated aim stability with instant fast-pan step-velocity reset. */
        int armed_body_moving = w_enroll_body_moving();
        if (armed_body_moving) {
            ctx->aim.count             = 0u;
            ctx->aim.miss_streak       = 0u;
            ctx->t463.aim_kin.valid    = 0u;
            sh->ux.ready_latched       = 0u;
            sh->ux.ready_hold_until_us = 0u;
            sh->ux.ready_drop_streak   = 0u;
        }
        uint32_t min_sharp_u = sh->ux.min_sharpness ? sh->ux.min_sharpness : Z8_UX_DEFAULT_MIN_SHARP;
        int hw_occl_block = 0;
        if (fr.has_hw_quality && fr.hw_occluded) {
            uint8_t flip_corrob = (is_side_armed && use_side_relax) ? 76u : 48u;
            uint8_t eff_eye     = (is_side_armed && use_side_relax) ? fr.eye_std_near : fr.eye_std_min;
            if (!fr.has_vis_quality ||
                fr.flip_err_q8 > flip_corrob ||
                eff_eye < 6u ||
                fr.mouth_std_min < 5u) {
                hw_occl_block = 1;
            }
        }
        int hw_unst_block = (fr.has_hw_quality && fr.hw_unstable &&
                             (!fr.has_landmarks || sh->ux.hw_unstable_streak >= 2u));
        int aim_good = (fr.has_landmarks && fr.has_sharpness && fr.sharpness >= min_sharp_u &&
                        fr.af_in_focus && !hw_unst_block && !hw_occl_block && !fr.vis_occluded &&
                        !armed_body_moving);
        uint32_t prev_aim_cnt  = ctx->aim.count;
        uint32_t prev_aim_miss = ctx->aim.miss_streak;
        uint8_t aim_prog = 0u;
        fr.confirm_only = 1u;
        int stab_rc = auto_cap
            ? en_stable_ex(&ctx->aim, &ctx->t463.aim_kin, tsel.found ? &geom_res[pick_i] : 0,
                           ui->enroll_target_person, enroll_db_frame, tap.seq, now, aim_good, 0, &aim_prog)
            : 0;
        if (stab_rc < 0) {
            /* Gate 1 fast-pan whip detected -> immediately drop ready_latched! */
            sh->ux.ready_latched       = 0u;
            sh->ux.ready_hold_until_us = 0u;
            sh->ux.ready_drop_streak   = 0u;
            sh->ux.steady_start_us     = 0u;
        }
        fr.steady_ok = (uint8_t)(auto_cap && stab_rc > 0);
        fr.steady_progress_q8 = auto_cap ? aim_prog : 0u;
        Z8EnrollUxStepOut step_out;
        z8_enroll_ux_step(&sh->ux, &fr, models_loading, models_ready, now, &step_out);
        if (!auto_cap) {
            ctx->aim.count          = 0u;
            ctx->aim.miss_streak    = 0u;
            ctx->t463.aim_kin.valid = 0u;
        } else if (stab_rc >= 0 && !step_out.eval.all_ready && aim_good) {
            if (prev_aim_cnt == 0u || ctx->aim.start == now || prev_aim_miss >= 3u) {
                ctx->aim.count          = 0u;
                ctx->aim.miss_streak    = 0u;
                ctx->t463.aim_kin.valid = 0u;
            } else {
                ctx->aim.count       = prev_aim_cnt;
                ctx->aim.miss_streak = prev_aim_miss + 1u;
            }
        }
        z8_enroll_shared_post_voice(step_out.voice_clip);
        z8_enroll_shared_publish_hud();

        int32_t pub_locked_gid = tsel.found ? geom_res[pick_i].group_id : ctx->enroll_lock_gid;
        fp_enroll_publish_telemetry(
            ctx, ui, sh,
            step_out.eval.yaw_q8, step_out.eval.pitch_q8, step_out.eval.mouth_yaw_q8,
            fr.has_vis_quality ? fr.flip_err_q8 : 0u,
            step_out.eval.coach_code,
            ss_gid, pub_locked_gid, tsel.matched_ss_gid, tsel.match_method,
            af_lr_cap, tsel.user_manual_sel, step_out.eval.is_portrait_90,
            total_faces, step_out.blue_box_ready ? 1 : 0
        );

        if (!tsel.found) {
            ui->enroll_face_ready = Z8_ENROLL_FACE_NONE;
            if (req_cap != 0u) ui->enroll_last_err = Z8_ENROLL_ERR_NO_FACE;
        } else if (fw < 24 || fh < 24) {
            ui->enroll_face_ready = Z8_ENROLL_FACE_SMALL;
            if (req_cap != 0u) ui->enroll_last_err = Z8_ENROLL_ERR_TOO_SMALL;
        } else if (step_out.eval.coach_code == Z8_COACH_MULTI_FACE ||
                   step_out.eval.coach_code == Z8_COACH_AF_MODE_HINT) {
            ui->enroll_face_ready = Z8_ENROLL_FACE_MULTI;
        } else if (step_out.blue_box_ready) {
            ui->enroll_face_ready = Z8_ENROLL_FACE_READY;
        } else {
            ui->enroll_face_ready = Z8_ENROLL_FACE_NONE;
        }
        ui->enroll_hud_code = step_out.blue_box_ready ? Z8_AI_HUD_ENROLL_READY : Z8_AI_HUD_ENROLL_AIM;

        if (step_out.action == Z8_UX_ACT_START_CAPTURE) {
            ctx->blend.used=0;
            ctx->blend.next=0;
            ctx->enroll_best_sharp       = 0u;
            ctx->enroll_best_af_focused  = 0u;
            ctx->enroll_pad[0]           = 0u;
            ctx->enroll_pad[1]           = 0u; /* current winner's local eye detail */
            ctx->enroll_cap_raw_yaw_q8   = (int16_t)step_out.eval.yaw_q8;
            ctx->enroll_cap_raw_pitch_q8 = (int16_t)step_out.eval.pitch_q8;
            fp_enroll_reset_burst_counters(ctx);
            if (tsel.found) {
                fp_enroll_latch_box(ctx, &geom_res[pick_i], tsel.matched_ss_gid);
                ctx->enroll_lock_active = 1u;
            } else {
                ctx->enroll_lock_miss_ticks = 0u;
            }
            ui->enroll_samples_taken    = 0u;
            ui->enroll_best_sharpness   = 0u;
            ui->enroll_hud_code         = Z8_AI_HUD_ENROLL_BUSY;
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_CAPTURING, __ATOMIC_RELEASE);
            return 0;
        } else if (step_out.action == Z8_UX_ACT_FINISH_SAVE) {
            ui->enroll_hud_code     = Z8_AI_HUD_ENROLL_SAVED;
            ui->enroll_hud_until_us = now + UINT64_C(2000000);
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_SAVING, __ATOMIC_RELEASE);
            return 0;
        } else if (step_out.action == Z8_UX_ACT_CANCEL) {
            st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 0u;
            __atomic_store_n(&sh->enroll_audio_active, 0u, __ATOMIC_RELEASE);
            fp_enroll_reset_session_lock(ctx, ui);
            z8_enroll_shared_post_voice(Z8_VOICE_CLIP_NONE);
            ui->enroll_hud_code     = Z8_AI_HUD_NONE;
            ui->enroll_hud_until_us = 0u;
            __atomic_store_n(&ui->enroll_state, Z8_ENROLL_IDLE, __ATOMIC_RELEASE);
            return 0;
        }
        return pose_phase_blocked ? -10 : 0;
    }

    /* Z8_ENROLL_CAPTURING: 4.63 resilient burst — abort early on MULTI_MOVING (2), burst whip-pan box jump, or face lost >= 3 ticks */
    int cap_body_moving = w_enroll_body_moving();
    int cap_box_jump = 0;
    if (burst_had_prev && tsel.found) {
        int32_t cur_cx = (geom_res[pick_i].face_lv.x0 + geom_res[pick_i].face_lv.x1) >> 1;
        int32_t cur_cy = (geom_res[pick_i].face_lv.y0 + geom_res[pick_i].face_lv.y1) >> 1;
        int32_t jdx = cur_cx - burst_prev_cx; if (jdx < 0) jdx = -jdx;
        int32_t jdy = cur_cy - burst_prev_cy; if (jdy < 0) jdy = -jdy;
        int32_t jlim_x = fp_clamp_i32(burst_prev_w >> 2, 24, 56);
        int32_t jlim_y = fp_clamp_i32(burst_prev_h >> 2, 24, 56);
        if (jdx > jlim_x || jdy > jlim_y) {
            cap_box_jump = 1;
        }
    }
    if (cap_body_moving || cap_box_jump) {
        ctx->blend.used = 0u;
        ctx->enroll_best_sharp = 0u;
        ctx->enroll_best_af_focused = 0u;
        if (ctx->enroll_burst_blur_fail < 250u) ctx->enroll_burst_blur_fail++;
        uint32_t dom_err = Z8_ENROLL_ERR_BLUR;
        uint8_t  dom_coach = Z8_COACH_BLURRY;
        uint32_t fclip = Z8_VOICE_CLIP_NONE;
        fp_enroll_pick_burst_fail_reason(ctx, &dom_err, &dom_coach);
        z8_enroll_ux_on_capture_fail(&sh->ux, dom_err, dom_coach, now, &fclip);
        z8_enroll_shared_post_voice(fclip);
        z8_enroll_shared_publish_hud();
        ui->enroll_last_err = dom_err;
        ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
        __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ARMED, __ATOMIC_RELEASE);
        return 1;
    }
    if (tsel.found) {
        ctx->enroll_lock_miss_ticks = 0u;
    }
    if (!tsel.found || fw < 24 || fh < 24) {
        if (!tsel.found) {
            ui->enroll_face_ready = Z8_ENROLL_FACE_NONE;
            if (ctx->enroll_burst_no_face < 250u) ctx->enroll_burst_no_face++;
        } else {
            ui->enroll_face_ready = Z8_ENROLL_FACE_SMALL;
            if (ctx->enroll_burst_small_fail < 250u) ctx->enroll_burst_small_fail++;
        }
        fp_enroll_publish_telemetry(
            ctx, ui, sh, 0, 0, 0, 0u,
            !tsel.found ? Z8_COACH_NO_FACE : Z8_COACH_TOO_FAR,
            ss_gid, ctx->enroll_lock_gid, ctx->enroll_lock_matched_ss, tsel.match_method,
            af_lr_cap, 1u, 0u, total_faces, 0
        );
        ui->enroll_samples_taken++;
        if ((!tsel.found && ctx->enroll_lock_miss_ticks >= 3u) ||
            ui->enroll_samples_taken >= Z8_ENROLL_BURST_MAX_ATTEMPTS) {
            if (ctx->enroll_best_sharp > 0u &&
                (!sh->ux.auto_capture_on || ctx->blend.used >= 1u || ctx->enroll_best_af_focused != 0u)) {
                z8_enroll_ux_on_capture_done(&sh->ux, 1, now);
                z8_enroll_shared_publish_hud();
                __atomic_store_n(&ui->enroll_state, Z8_ENROLL_EXTRACTING, __ATOMIC_RELEASE);
            } else {
                uint32_t dom_err = Z8_ENROLL_ERR_NO_FACE;
                uint8_t  dom_coach = Z8_COACH_NO_FACE;
                uint32_t fclip = Z8_VOICE_CLIP_NONE;
                fp_enroll_pick_burst_fail_reason(ctx, &dom_err, &dom_coach);
                z8_enroll_ux_on_capture_fail(&sh->ux, dom_err, dom_coach, now, &fclip);
                z8_enroll_shared_post_voice(fclip);
                z8_enroll_shared_publish_hud();
                ui->enroll_last_err = dom_err;
                ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
                __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ARMED, __ATOMIC_RELEASE);
            }
        }
        return 0;
    }

    /* Z8_ENROLL_CAPTURING: Agent 1's phase-gated, 0 ms try-lock, cached-alias ROI under 300 us budget */
    int have_c0 = 0;
    uint64_t c0_us = 0u, cap_now = 0u;
    fp_sample_c0_cadence(st, ctx, &have_c0, &c0_us, &cap_now);
    int is_video_mode = (w_read_photo_video_mode() != 0u) ? 1 : 0;
    if (!fp_phase_window_open(st, ctx, have_c0, c0_us, cap_now, is_video_mode)) {
        return -10;
    }

    if (!w_pool_lock_timed(Z8_FP_POOL_LOCK_WAIT_MS)) {
        st->reserved[Z8_FP_RES_LOCK_SKIPS]++;
        return -6;
    }
    uint64_t lock_t0 = w_now_us();
    int ok = 0;
    int budget_aborted = 0;
    uint32_t cap_tap_seq = tap.seq;
#if defined(Z8_ENROLL_DETAIL)
    int detail=0;
#endif
    if (ctx->last_cap_frame==enroll_db_frame || ctx->last_cap_seq==tap.seq) {
        sh->duplicate_drops++;
    } else if (en_epoch(st,db,tap.seq,enroll_db_frame) && w_pool_owns_source((uintptr_t)tap.y_raw)) {
        ctx->rois[0].group_id  = geom_res[pick_i].group_id;
        ctx->rois[0].tear_flag = 0u;
#if defined(Z8_ENROLL_DETAIL)
        if (ctx->detail_backoff) ctx->detail_backoff--;
        else if (use_96px && !ctx->is_120hz_halfpress && land5_mdl)
            detail=en_detail(ctx,&tap,&geom_res[pick_i].crop_req,lock_t0,&budget_aborted,&ctx->rois[0]);
        if (detail<0) {ctx->detail_backoff=15;sh->detail_aborts++;}
        else if (detail>0) ok=1;
        else
#endif
        ok = use_96px
           ? fp_enroll_copy_face_roi_locked(&tap, &geom_res[pick_i].crop_req,
                                            1, lock_t0, &budget_aborted, &ctx->rois[0])
           : fp_copy_face_roi_nv12_locked(&tap, &geom_res[pick_i].crop_req,
                                          lock_t0, &budget_aborted, &ctx->rois[0]);
        if (ok) {
            w_dmb_ishld();
            if (!en_epoch(st,db,cap_tap_seq,enroll_db_frame)) {
                /* Mid-copy Layer 0 frame flip -> discard torn enrollment frame! */
                ctx->rois[0].tear_flag = 1u;
                ok = 0;
            }
        }
    } else {
        st->tap_drops++;
    }
    w_pool_unlock();
    fp_record_lock_hold(st, ctx, lock_t0, w_now_us(), budget_aborted);
    if (ok) {
        st->reserved[Z8_FP_RES_ROI_COPIES]++;
    }

#if defined(Z8_ENROLL_DETAIL)
    if (ok && detail>0) {
        en_reduce(ctx->detail_y,ctx->rois[0].y_buf,detail,1);
        en_reduce(ctx->detail_uv,ctx->rois[0].uv_buf,detail,2);
        sh->detail_ok++;
    }
#endif
    if (ok) { ctx->last_cap_frame=enroll_db_frame; ctx->last_cap_seq=cap_tap_seq; }
    if (ctx->enroll_pad[0] < 250u) ctx->enroll_pad[0]++;
    if (ok || ctx->enroll_pad[0] >= 12u) {
        ui->enroll_samples_taken++;
    }
    if (sh->ux.phase != Z8_UX_CAPTURING) {
        sh->ux.phase = Z8_UX_CAPTURING;
        sh->ux.coach_code = Z8_COACH_CAPTURING;
    }
    z8_enroll_ux_on_capture_progress(&sh->ux, ui->enroll_samples_taken);
    if (ok) {
        const z8_fp_roi_slot_t *s0 = &ctx->rois[0];
        uint32_t sharp = z8_face_crop_sharpness_y(
            s0->y_buf, s0->roi_w,
            s0->local_req.x0, s0->local_req.y0, s0->local_req.x1, s0->local_req.y1
        );
        /* r108: Never let a horizontal DMA-torn frame win the sharpness burst! */
        int had_tear = fp_roi_has_horizontal_tear(s0->y_buf, s0->uv_buf, s0->roi_w, s0->roi_h) ? 1 : 0;
        int accept_frame = had_tear ? 0 : 1;
        uint32_t tgt_pose = use_either_side
            ? z8_enroll_target_pose_for_step_signed(sh->ux.step_idx, sh->ux.total_steps,
                                                    sh->ux.is_add_angle, sh->ux.first_side_sign)
            : z8_enroll_target_pose_for_step(sh->ux.step_idx, sh->ux.total_steps, sh->ux.is_add_angle);

        /* r105/r124: Re-verify hardware + visual anti-occlusion, baseline-relative pose & target lock on every burst frame! */
        Z8EnrollFrameInput cfr;
        fp_zero_bytes(&cfr, sizeof(cfr));
        z8_enroll_ux_fill_eval_ctx(&sh->ux, &cfr);
        cfr.cand_count           = cand_count;
        cfr.total_face_count     = (uint8_t)(total_faces > 255u ? 255u : total_faces);
        cfr.primary_w            = fw;
        cfr.primary_h            = fh;
        cfr.secondary_area       = tsel.sec_area;
        cfr.af_target_selected   = 1u;
        cfr.user_manual_selected = 1u;
        cfr.af_can_lr_select     = af_lr_cap;
        cfr.r124_feat_mask       = r124_mask;
        cfr.has_sharpness        = 1u;
        cfr.sharpness            = sharp;
        cfr.roi_bw_px            = (int16_t)(s0->local_req.x1 - s0->local_req.x0);
        cfr.roi_bh_px            = (int16_t)(s0->local_req.y1 - s0->local_req.y0);

        uint8_t cap_rot_mode = 0u;
        if (land5_mdl != (const z8_land5_model_t *)0) {
            z8_nv12_frame_t cnv;
            cnv.y_plane   = s0->y_buf;
            cnv.uv_plane  = s0->uv_buf;
            cnv.width     = s0->roi_w;
            cnv.height    = s0->roi_h;
            cnv.y_stride  = s0->roi_w;
            cnv.uv_stride = s0->roi_w;
            z8_face_crop_req_t req=s0->local_req;
#if defined(Z8_ENROLL_DETAIL)
            if (detail>0) {
                cnv.y_plane=ctx->detail_y;cnv.uv_plane=ctx->detail_uv;
                cnv.width=cnv.height=cnv.y_stride=cnv.uv_stride=detail;
                const z8_face_crop_req_t *b=&geom_res[pick_i].crop_req;
                int d=s0->roi_step/2;
                req.x0=(b->x0-s0->roi_rx0)/d;req.y0=(b->y0-s0->roi_ry0)/d;
                req.x1=(b->x1-s0->roi_rx0+d-1)/d;req.y1=(b->y1-s0->roi_ry0+d-1)/d;
                if(req.has_eyes) {
                    req.leye_x*=2;req.leye_y*=2;req.reye_x*=2;req.reye_y*=2;
                }
            }
#endif
            if (fp_enroll_run_land5_vis(
                    land5_mdl, &cnv, &req, ctx->a1a_ws, use_eye_axis,
                    cfr.lm_q8, &cfr.has_vis_quality,
                    &cfr.flip_err_q8, &cfr.eye_std_min, &cfr.eye_std_near,
                    &cfr.mouth_std_min, &cfr.vis_occluded, &cap_rot_mode)) {
#if defined(Z8_ENROLL_DETAIL)
                if (detail>0) for(unsigned k=0;k<10;k++) cfr.lm_q8[k]/=2;
#endif
                cfr.has_landmarks = 1u;
            }
        }
        int32_t burst_turn = (cfr.has_landmarks != 0u)
                           ? fp_lm_rel_yaw_abs_q8(cfr.lm_q8, sh->ux.has_baseline, sh->ux.base_yaw_q8, sh->ux.last_rel_yaw_q8)
                           : (sh->ux.last_rel_yaw_q8 < 0 ? -sh->ux.last_rel_yaw_q8 : sh->ux.last_rel_yaw_q8);
        int is_side_burst = ((burst_turn > Z8_POSE_FRONT_ENTER_Q8) ||
                             tgt_pose == Z8_POSE_TARGET_LEFT ||
                             tgt_pose == Z8_POSE_TARGET_RIGHT ||
                             tgt_pose == Z8_POSE_TARGET_SIDE_ANY ||
                             tgt_pose == Z8_POSE_TARGET_ANY) ? 1 : 0;
        uint8_t chw_occl = 0u, chw_unst = 0u, chw_eyes = 0u, chw_align = 1u;
        if (fp_eval_hw_face_quality_ex(
                db, &coord_cfg, geom_res[pick_i].group_id,
                cfr.has_landmarks ? 1 : 0, cfr.lm_q8,
                s0->roi_rx0, s0->roi_ry0, s0->roi_step, fw,
                (use_side_relax && is_side_burst) ? 1 : 0,
                &chw_occl, &chw_unst, &chw_eyes, &chw_align)) {
            cfr.has_hw_quality  = 1u;
            cfr.hw_occluded     = chw_occl;
            cfr.hw_unstable     = chw_unst;
            cfr.hw_eye_count    = chw_eyes;
            cfr.hw_eye_align_ok = chw_align;
        }
        Z8EnrollPoseEval cev;
        fp_zero_bytes(&cev, sizeof(cev));
        int cap_occl_pass = 1;
        extern int z8_enroll_capture_focus_ok(const Z8EnrollFrameInput *, int, int, uint32_t);
        extern uint8_t z8_enroll_eye_detail(const uint8_t *, uint32_t, uint32_t, const int32_t *);
        extern int z8_enroll_prefer_frame(uint32_t, uint8_t, int, uint32_t, uint8_t, int);
        uint8_t cur_af = fp_af_target_focused_ex(geom_res[pick_i].group_id, tsel.matched_ss_gid);
        cfr.has_af_focus = 1u;
        cfr.af_in_focus = cur_af;
        z8_enroll_eval_pose_and_quality(&cfr, tgt_pose, 0,
                                        sh->ux.min_face_px, sh->ux.min_sharpness, &cev);
        if (!cev.quality_ok || !cev.pose_matched || !cfr.has_landmarks) {
            accept_frame = 0;
            if (cev.coach_code == Z8_COACH_OCCLUDED || cev.coach_code == Z8_COACH_NO_EYE)
                cap_occl_pass = 0;
        } else if (!z8_enroll_capture_focus_ok(&cfr, sh->ux.auto_capture_on,
                       __atomic_load_n(&sh->key_filter.af_key_held, __ATOMIC_ACQUIRE),
                       sh->ux.min_sharpness)) {
            accept_frame = 0;
            cev.coach_code = cfr.hw_unstable ? Z8_COACH_WAIT_POSE : Z8_COACH_NEED_FOCUS;
        }
        /* r124: If locked_gid temporarily dropped & re-associated spatially mid-burst on Step 2/3/4,
         * cross-check Step-0 frontal embedding to guarantee zero mid-burst person switching! */
        if (((const volatile z8_subject_db_t *)db)->frame_id!=enroll_db_frame) {
            sh->stale_drops++;accept_frame=0;
        }
        if (accept_frame && use_multi_lock && tsel.is_locked_reassoc &&
            ui->enroll_angles_done > 0u && ctx->enroll_step0_mask != 0u) {
            const z8_fp_roi_slot_t *id_slot = s0;
            if ((cap_rot_mode == 1u || cap_rot_mode == 2u) &&
                fp_enroll_rotate_nv12_slot(s0, &ctx->rois[4], cap_rot_mode)) {
                id_slot = &ctx->rois[4];
            }
            if (!fp_enroll_burst_verify_step0_id(ctx, land5_mdl, a1a_mdl, id_slot)) {
                accept_frame      = 0;
                cev.coach_code    = Z8_COACH_WRONG_PERSON;
                cev.reject_reason = Z8_ENROLL_ERR_ID_MISMATCH;
            }
        }
        uint32_t cap_min_sharp = sh->ux.min_sharpness ? sh->ux.min_sharpness : Z8_UX_DEFAULT_MIN_SHARP;
        if (sh->ux.auto_capture_on && (!cur_af || sharp < cap_min_sharp ||
            cap_body_moving || cap_box_jump || !cap_occl_pass)) {
            accept_frame = 0;
        }
        /* 4.62: Skip individual failed burst frames WITHOUT wiping already-collected valid frames. */
        if (!accept_frame) {
            fp_enroll_record_burst_drop(ctx, &cev, had_tear);
        }

        fp_enroll_publish_telemetry(
            ctx, ui, sh, cev.yaw_q8, cev.pitch_q8, cev.mouth_yaw_q8,
            cfr.has_vis_quality ? cfr.flip_err_q8 : 0u,
            accept_frame ? Z8_COACH_CAPTURING : cev.coach_code,
            ss_gid, geom_res[pick_i].group_id, tsel.matched_ss_gid, tsel.match_method,
            af_lr_cap, 1u, cev.is_portrait_90, total_faces, 1
        );

        int better_frame = 0;
        if (accept_frame) {
            uint8_t detail = z8_enroll_eye_detail(s0->y_buf, s0->roi_w, s0->roi_h, cfr.lm_q8);
            better_frame = z8_enroll_prefer_frame(sharp, detail, cur_af,
                ctx->enroll_best_sharp, ctx->enroll_pad[1], ctx->enroll_best_af_focused);
            if (better_frame) ctx->enroll_pad[1] = detail;
        }
#if defined(Z8_ENROLL_DETAIL)
        ctx->detail_lm[3].valid=accept_frame && detail>0 && !cap_rot_mode && cfr.has_landmarks &&
                                cfr.has_vis_quality && cfr.flip_err_q8<=48;
        if(ctx->detail_lm[3].valid)
            for(int k=0;k<10;k++)ctx->detail_lm[3].pt[k]=cfr.lm_q8[k];
#endif
        if (accept_frame && cur_af && !had_tear && cap_occl_pass)
            en_offer(ctx,s0,better_frame,sharp,cap_tap_seq,enroll_db_frame,cap_rot_mode);
        else if (better_frame) ctx->blend.used=0;
        if (better_frame) {
#if defined(Z8_ENROLL_DETAIL)
            ctx->detail_lm[0]=ctx->detail_lm[3];
#endif
            fp_enroll_copy_roi_slot(&ctx->rois[5], s0);
            ctx->enroll_cap_rot_mode     = cap_rot_mode;
            ctx->enroll_best_sharp       = sharp;
            ctx->enroll_best_af_focused  = cur_af;
            ui->enroll_best_sharpness    = sharp;
            ctx->enroll_cap_face_px      = (uint16_t)(fw > 0 ? fw : 0);
            ctx->enroll_cap_raw_yaw_q8   = (int16_t)cev.yaw_q8;
            ctx->enroll_cap_raw_pitch_q8 = (int16_t)cev.pitch_q8;
            ctx->enroll_cap_yaw_deg      = z8_enroll_yaw_q8_to_deg(cev.yaw_q8);
            ctx->enroll_cap_hw_eyes      = cfr.has_hw_quality ? cfr.hw_eye_count : 0u;
            ctx->enroll_cap_flip_err     = cfr.has_vis_quality ? cfr.flip_err_q8 : 0u;
            ctx->enroll_cap_eye_std      = cfr.has_vis_quality ? cfr.eye_std_min : 0u;
            ctx->enroll_cap_flags        = (uint8_t)((cfr.has_hw_quality && cfr.hw_eye_count >= 1u ? Z8_FSF_HW_EYE_LOCK : 0u) |
                                                     (cfr.has_hw_quality && cfr.hw_eye_count >= 2u ? Z8_FSF_BOTH_EYES : 0u) |
                                                     (cfr.has_landmarks ? Z8_FSF_LAND5_OK : 0u) |
                                                     (cap_occl_pass ? Z8_FSF_OCCL_PASS : 0u));
            if (!sh->ux.is_add_angle && tgt_pose == Z8_POSE_TARGET_FRONT &&
                (!sh->ux.has_baseline || (cev.rel_yaw_q8 >= -Z8_POSE_FRONT_ENTER_Q8 &&
                                          cev.rel_yaw_q8 <= Z8_POSE_FRONT_ENTER_Q8))) {
                ctx->enroll_cap_source = Z8_FSRC_FRONT;
            } else {
                int32_t sy = sh->ux.has_baseline ? cev.rel_yaw_q8 : cev.yaw_q8;
                ctx->enroll_cap_source = (sy < -Z8_POSE_FRONT_ENTER_Q8) ? Z8_FSRC_LEFT :
                                         (sy >  Z8_POSE_FRONT_ENTER_Q8) ? Z8_FSRC_RIGHT : Z8_FSRC_FRONT;
            }
        }
    } else if (ctx->enroll_pad[0] >= 12u) {
        if (ctx->enroll_burst_blur_fail < 250u) ctx->enroll_burst_blur_fail++;
    }

    {
        uint32_t finish_sharp = sh->ux.min_sharpness ? sh->ux.min_sharpness : Z8_UX_DEFAULT_MIN_SHARP;
        int early_ready = (ctx->blend.used == 3u && ctx->enroll_best_af_focused &&
                           ctx->enroll_best_sharp >= finish_sharp) ||
                          (!sh->ux.auto_capture_on && ui->enroll_samples_taken >= 3u &&
                           ctx->enroll_best_af_focused && ctx->enroll_best_sharp >= 480u);
        if (ui->enroll_samples_taken >= Z8_ENROLL_BURST_MAX_ATTEMPTS || early_ready) {
            if (ctx->enroll_best_sharp > 0u &&
                (!sh->ux.auto_capture_on || ctx->blend.used >= 1u || ctx->enroll_best_af_focused != 0u)) {
                z8_enroll_ux_on_capture_done(&sh->ux, 1, now);
                __atomic_store_n(&ui->enroll_state, Z8_ENROLL_EXTRACTING, __ATOMIC_RELEASE);
            } else {
                uint32_t dom_err   = Z8_ENROLL_ERR_POSE;
                uint8_t  dom_coach = Z8_COACH_BURST_POSE;
                uint32_t fclip     = Z8_VOICE_CLIP_NONE;
                fp_enroll_pick_burst_fail_reason(ctx, &dom_err, &dom_coach);
                z8_enroll_ux_on_capture_fail(&sh->ux, dom_err, dom_coach, now, &fclip);
                z8_enroll_shared_post_voice(fclip);
                ui->enroll_last_err = dom_err;
                ui->enroll_hud_code = Z8_AI_HUD_ENROLL_AIM;
                __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ARMED, __ATOMIC_RELEASE);
            }
        }
    }
    z8_enroll_shared_publish_hud();
    return 1;
}

/*
 * Direct full-frame helper invoking z8_reid_worker_step(..., use_neon=1)
 * for callers that already own a private/stable cached NV12 snapshot outside POOL_MUTEX.
 */
int z8_faceprio_cpu1_worker_run_owned_frame(
    const z8_subject_db_t *db,
    const z8_nv12_frame_t *owned_frame,
    int32_t                cv_frame_w,
    int32_t                cv_frame_h
) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
    const z8_face_gallery_t *gal = w_fp_gallery();
#ifdef Z8_FACEPRIO_HOST_TEST
    int8_t *scratch_32k = w_fp_scratch_32k() ? w_fp_scratch_32k() : (ctx ? ctx->scratch_32k : (int8_t *)0);
#else
    int8_t *scratch_32k = ctx ? ctx->scratch_32k : (int8_t *)0;
#endif
    if (!st || !ctx || !gal || !scratch_32k || !db || !owned_frame) {
        return -1;
    }
    volatile Z8AiHubState *hub = fp_ai_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (!z8_ai_rg_ws_trylock(rg, Z8_AI_WS_PART_OWNED)) {
        return -6;
    }
    uint32_t start_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_CPU1_OWNED, Z8_AI_RFLAG_CPU_MODELS, &start_epoch)) {
        z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_OWNED);
        return -3;
    }
    __atomic_store_n(&ctx->ws_busy, 1u, __ATOMIC_RELEASE);
    uint64_t t0 = w_now_us();
    int rc = z8_reid_worker_step(
        st, db, &ctx->model, gal, owned_frame,
        cv_frame_w, cv_frame_h,
        ctx->crop_buf_16k, scratch_32k,
        1 /* use_neon */, 0u
    );
    uint64_t t1 = w_now_us();
    if (z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        st->reid_out.worker_last_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;
    }
    __atomic_store_n(&ctx->ws_busy, 0u, __ATOMIC_RELEASE);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_CPU1_OWNED);
    z8_ai_rg_ws_unlock(rg, Z8_AI_WS_PART_OWNED);
    return rc;
}

#ifndef PBF_DETECT_RO
#if defined(__aarch64__) && !defined(__APPLE__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST)
#define PBF_DETECT_RO __attribute__((section(".af_r113.r116.rodata.playdetect"),aligned(4)))
#else
#define PBF_DETECT_RO
#endif
#endif
/* Candidate generation only. Neither a quality certificate nor an identity test.
   Each 16x16 pixel-pair weak learner is trained offline on the local LFW subset. */
typedef struct { uint8_t a,b,t; int8_t vote; } PbfWeak;
static const PbfWeak pbf_weak[] PBF_DETECT_RO={
{8,32,18,104},
{117,63,24,82},
{22,246,9,68},
{122,240,40,65},
{139,77,16,53},
{39,69,18,53},
{216,237,24,51},
{9,71,9,49},
{124,75,4,43},
{186,239,30,42},
{121,249,6,40},
{229,242,16,40},
{25,89,6,39},
{118,31,40,42},
{122,169,0,37},
{254,251,40,38},
{50,232,18,-40},
{189,254,9,33},
{99,83,4,34},
{59,74,12,31},
{234,7,6,-34},
{255,13,9,33},
{34,130,9,-33},
{201,222,20,32},
{200,117,0,-32},
{240,242,18,31},
{10,30,16,29},
{67,147,0,-31},
{182,116,9,-29},
{214,225,30,35},
{117,63,24,-31},
{133,148,4,30},
{8,32,18,-29},
{118,228,6,29},
{54,48,40,30},
{92,217,30,-33},
{12,31,40,31},
{140,251,0,28},
{31,13,24,28},
{9,60,9,29},
{242,17,20,27},
{184,226,9,30},
{54,123,18,-29},
{23,104,4,28},
{104,90,9,26},
{231,143,12,27},
{223,34,18,25},
{214,24,18,-29},
{157,255,20,29},
{134,71,6,26},
{194,152,48,27},
{229,132,20,-28},
{92,16,24,26},
{81,31,20,23},
{8,199,0,26},
{180,241,18,25},
{249,231,0,-24},
{47,56,30,26},
{75,215,40,-28},
{251,19,30,29},
{37,179,0,26},
{72,87,12,24},
{120,72,18,28},
{201,207,24,25},
{216,91,48,-28},
{191,182,30,27},
{61,218,24,-27},
{4,49,16,26},
{64,35,16,26},
{130,227,6,27},
{100,167,9,23},
{80,212,24,-23},
{144,85,40,26},
{212,22,6,-24},
{230,206,30,27},
{30,223,4,-23},
{149,57,16,-25},
{58,72,9,22},
{183,210,6,23},
{59,140,16,-23},
{227,235,40,27},
{41,244,0,22},
{84,15,4,22},
{158,91,12,24},
{109,49,40,-22},
{16,18,18,24},
{65,147,12,-24},
{66,0,48,23},
{164,25,9,-24},
{119,70,9,22},
{55,61,30,25},
{186,139,6,-23},
{182,67,0,24},
{101,135,24,24},
{40,134,30,-25},
{70,84,18,24},
{8,213,0,24},
{213,238,24,26},
{239,15,20,24},
{182,116,9,-24},
{216,225,40,26},
{216,105,20,-23},
{224,129,24,23},
{108,216,20,-24},
{123,155,9,25},
{71,170,9,-24},
{82,192,30,24},
{21,199,16,21},
{180,96,4,24},
{124,236,9,23},
{206,83,12,20},
{199,239,12,25},
{117,196,4,24},
{25,117,0,23},
{165,31,12,24},
{239,92,18,24},
{247,55,20,-24},
{161,240,48,23},
{66,233,6,-24},
{165,131,0,-24},
{58,89,12,20},
{59,166,40,-25},
{225,252,40,23},
{234,7,6,-22},
{252,226,40,23},
{55,202,18,-22},
{202,139,0,-23},
{230,255,20,26},
{24,213,0,21},
{255,44,6,23},
{27,62,16,21},
{155,217,16,-21},
{16,18,18,23},
{24,146,48,-22},
{65,224,30,24},
{103,161,16,24},
{240,151,30,22},
{80,212,24,-26},
{170,249,0,21},
{249,253,18,21},
{117,167,16,24},
{72,87,12,21},
{211,145,20,-24},
{105,73,24,23},
{168,177,0,23},
{153,59,20,-21},
{14,219,0,-24},
{14,59,30,22},
{23,229,4,23},
{176,188,24,21},
{32,214,0,-24},
{134,166,9,21},
{68,197,16,-23},
{220,157,0,-21},
{6,58,12,20},
{218,241,40,22},
{139,187,9,21},
{70,213,9,-22},
{120,8,16,-21},
{64,5,30,25},
{197,117,20,-24},
{71,40,48,22},
{22,83,4,25},
{202,15,4,22},
{122,234,9,21},
{15,12,48,22},
{200,42,20,-24},
{166,62,18,23},
{71,187,16,-23},
{100,224,40,21},
{39,184,6,20},
{249,207,6,21},
{207,86,24,24},
{133,77,48,-24},
{232,204,0,21},
{138,248,4,20},
{210,234,48,22},
{75,215,40,-22},
{255,45,48,21},
{142,10,16,-23},
{200,16,16,22},
{57,89,12,21},
{117,214,4,21},
{235,254,24,21},
{130,227,6,20},
{43,52,9,22},
{65,128,12,-21},
{67,27,40,22},
{24,142,48,-23},
{198,208,20,20},
{203,36,0,-21},
{224,212,48,21},
{246,136,9,-24},
{76,218,4,-19},
{96,192,24,20},
{69,148,9,-19},
{68,66,48,21},
{150,212,48,-24},
{157,255,20,20},
{7,196,20,20},
{96,195,9,-19},
{102,154,18,23},
{7,123,30,-21},
{221,220,24,23},
{230,7,9,-21},
{231,207,9,19},
{254,234,40,23},
{249,139,18,-22},
};
static inline __attribute__((always_inline)) int pbf_pair(const uint8_t *p,unsigned a,const uint32_t *xx,const uint32_t *yy,unsigned dx,unsigned dy) {
    p+=xx[a&15u]+yy[a>>4];
    return p[0]+p[dx]+p[dy]+p[dx+dy];
}
/* Whole-frame results keep the original thresholds and left-to-right order.
 * A local scan expects a manual square spanning ~2.5 to 3 face widths. Only
 * consider windows around its centre, with denser sampling and at least seven
 * supporting responses. This is a proposal, never confirmation to enroll. */
static PBF_462 int pbf_scan(const Z8PbfImage *im,Z8PbfBox *out,uint32_t cap,int roi) {
    if(!im||!out||!im->y||!im->uv||!cap||!im->w||!im->h||(im->w|im->h|im->stride)&1u||
       im->stride<im->w||im->stride>4096||im->w>640||im->h>640||im->w*im->h>640u*480u)return -1;
    if(roi && (im->w!=im->h||im->w>480))return -1;
    if(im->w<48||im->h<48)return 0;
    if(cap>8)cap=8;
    struct cand { int x,y,w,score,n; } hits[24];
    unsigned used=0;
    int w=im->w,h=im->h;
    for(int z=roi && w>=152?w/4:38;z<=w&&z<=h;z=roi?(z*9+4)/8:(z*6+2)/5) {
        if(roi && (z*4<w || z*20>w*11)) continue;
        uint32_t xx[16],yy[16];
        int dx=(z+12)/24,dy=dx*(int)im->stride;
        for(int i=0;i<16;i++){
            xx[i]=((2*i+1)*z-16*dx)/32;
            yy[i]=xx[i]*im->stride;
        }
        int step=roi ? (z+12)/34 : (z+6)/13;
        for(int y=0;y<=h-z;y+=step)for(int x=0;x<=w-z;x+=step) {
            int dist=(2*x+z-w)*(2*x+z-w)+(2*y+z-h)*(2*y+z-h);
            if(roi && dist*16>w*w)continue;
            const uint8_t *p=im->y+(uint32_t)y*im->stride+x;
            int s=0;
            for(unsigned j=0;j<sizeof pbf_weak/sizeof pbf_weak[0];j++){
                PbfWeak k=pbf_weak[j];
                int dif=pbf_pair(p,k.a,xx,yy,dx,dy)-pbf_pair(p,k.b,xx,yy,dx,dy);
                s+=(dif>=4*k.t)?k.vote:-k.vote;
                if((j==15&&s< -120)||(j==47&&s<0)||(j==95&&s<100))break;
            }
            if(s<(roi?570:680)) continue;
            int mono;
            {
                int n=0,neutral=0;
                for(int j=1;j<=3;j++)for(int i=1;i<=3;i++) {
                    const uint8_t *uv=im->uv+((y+z*j/4)>>1)*im->stride+((x+z*i/4)&~1);
                    int u=uv[0],v=uv[1];
                    n+=v>130 && v<176 && u<133 && u>72 && v-u>=6 && v-u<78;
                    neutral+=v>=125 && v<=131 && u>=125 && u<=131;
                }
                mono=neutral>=8;
                if(n<4 && !mono)continue;
            }
            int peak[2]={-255,-255};
            for(int j=4;j<=6;j++)for(int k=0;k<2;k++){
                int eye=0,cheek=0,forehead=0;
                for(int i=3;i<=6;i++){
                    const uint8_t *q=p+z*(k?16-i:i)/16;
                    eye+=q[(z*j/16)*im->stride];
                    cheek+=q[(z*10/16)*im->stride];
                    forehead+=q[(z*2/16)*im->stride];
                }
                int v=cheek+forehead-2*eye;
                if(v>peak[k])peak[k]=v;
            }
            if(peak[0]<32||peak[1]<32)continue;
            s+=((peak[0]<peak[1])?peak[0]:peak[1]);
            int rev=0;
            for(unsigned j=0;j<sizeof pbf_weak/sizeof pbf_weak[0];j++){
                PbfWeak k=pbf_weak[j];
                int dif=pbf_pair(p,k.a^15,xx,yy,dx,dy)-pbf_pair(p,k.b^15,xx,yy,dx,dy);
                rev+=(dif>=4*k.t)?k.vote:-k.vote;
            }
            if(rev<(roi?360:460))continue;
            s+=rev;
            if(mono && s<3220) continue;
            unsigned pos=0;
            int u=x+z/2,v=y+z/2;
            for(;pos<used;pos++){
                struct cand *c=&hits[pos];
                int r=(z+c->w)*2/9;
                if(u-c->x<=r&&u-c->x>=-r&&v-c->y<=r&&v-c->y>=-r)break;
            }
            int n=1;
            if(pos<used){
                n=++hits[pos].n;
                if(s<=hits[pos].score)continue;
            }else if(used<24){
                used++;
            }else{
                pos=0;
                for(unsigned i=1;i<24;i++)if(hits[i].score<hits[pos].score)pos=i;
                if(s<=hits[pos].score)continue;
            }
            hits[pos]=(struct cand){u,v,z,s,n};
        }
    }
    /* 4.62: Precompute final expanded, image-clamped boxes before NMS so containment
     * (IoMin >= 0.50) and overlap (IoU >= 0.30) suppress nested mouth/eye/chin sub-boxes
     * while preserving side-by-side group faces. */
    Z8PbfBox cbox[24];
    for(unsigned j=0;j<used;j++){
        int side=hits[j].w+hits[j].w/7;
        if(side<48)side=48;
        if(side>w)side=w;
        if(side>h)side=h;
        int bx=hits[j].x-side/2,by=hits[j].y-side/2-hits[j].w/18;
        if(bx<0)bx=0;
        if(by<0)by=0;
        if(bx+side>w)bx=w-side;
        if(by+side>h)by=h-side;
        cbox[j]=(Z8PbfBox){bx,by,side,side};
    }
    unsigned n=0;
    while(n<cap){
        int best=-1,hi=0;
        for(unsigned j=0;j<used;j++){
            int v=hits[j].score;
            if(v<(roi?2000:2470)||hits[j].n<(roi?7:4))continue;
            if(roi){
                int x=2*hits[j].x-w,y=2*hits[j].y-h;
                /* dist*16<=w*w above. Integer centres differ by at most
                 * one pixel unit; w<=480 bounds this product below 310M. */
                v-=(x*x+y*y)*20000/(w*w);
            }else v+=hits[j].w*3;
            if(v>hi){best=(int)j;hi=v;}
        }
        if(best<0)break;
        struct cand c=hits[best];
        Z8PbfBox cb=cbox[best];
        int area_c=cb.w*cb.h;
        for(unsigned j=0;j<used;j++){
            if(hits[j].score<=0)continue;
            int r=(c.w+hits[j].w)*3/10;
            int dx=hits[j].x-c.x,dy=hits[j].y-c.y;
            int kill=(dx>=-r&&dx<=r&&dy>=-r&&dy<=r);
            if(!kill){
                Z8PbfBox hb=cbox[j];
                int area_h=hb.w*hb.h;
                int hcx=hb.x+hb.w/2;
                int ix0=cb.x>hb.x?cb.x:hb.x;
                int iy0=cb.y>hb.y?cb.y:hb.y;
                int ix1=(cb.x+cb.w)<(hb.x+hb.w)?(cb.x+cb.w):(hb.x+hb.w);
                int iy1=(cb.y+cb.h)<(hb.y+hb.h)?(cb.y+cb.h):(hb.y+hb.h);
                if(ix1>ix0&&iy1>iy0){
                    int inter=(ix1-ix0)*(iy1-iy0);
                    int min_a=area_c<area_h?area_c:area_h;
                    int uni=area_c+area_h-inter;
                    int giant_corner=(cb.w>hb.w*3&&(hcx<cb.x+cb.w/4||hcx>cb.x+(cb.w*3)/4));
                    if((inter*2>=min_a&&!giant_corner)||inter*10>=uni*3)kill=1;
                }
                /* Suppress lower-face/mouth/chin sub-boxes centered under parent face box
                 * (parent box shifts up by w/18, so a mouth box straddles the bottom edge). */
                if(!kill&&hb.w*2<=cb.w&&hcx>=cb.x+cb.w/6&&hcx<=cb.x+(cb.w*5)/6){
                    int cy1=cb.y+cb.h+cb.h/5;
                    int ciy1=cy1<(hb.y+hb.h)?cy1:(hb.y+hb.h);
                    if(ix1>ix0&&ciy1>iy0&&(ix1-ix0)*(ciy1-iy0)*2>=area_h)kill=1;
                }
            }
            if(kill)hits[j].score=0;
        }
        /* Select by strength first; traverse final candidates left to right. */
        uint32_t i=n++;
        while(!roi && i && 2*out[i-1].x+out[i-1].w>2*cb.x+cb.w) {
            out[i]=out[i-1];i--;
        }
        out[i]=cb;
    }
    return (int)n;
}
PBF_462 int z8_pbface_detect(const Z8PbfImage *im,Z8PbfBox *out,uint32_t cap) {
    return pbf_scan(im,out,cap,0);
}
PBF_462 int z8_pbface_refine(const Z8PbfImage *im,Z8PbfBox *out,uint32_t cap) {
    return pbf_scan(im,out,cap,1);
}

/* Landmark-relative multi-factor structure check for a 96x96 enrollment crop.
 * Estimates face plausibility using clamped 5x5 luma contrasts normalized by
 * central-crop luma standard deviation (0 FP, 0 SIMD, 0 globals). */
static PBF_462 int pbf_patch5(const uint8_t *p){
    int sum=0;
    for(int j=0;j<5;j++){
        for(int i=0;i<5;i++)sum+=p[i];
        if(j!=4)p+=96;
    }
    return sum;
}
static PBF_462 int pbf_verify_detailed(const uint8_t *tile,const int32_t *lm,Z8PbfDiag *dg){
    if(!tile || !lm)return 0;
    int v_le_raw=0,v_re_raw=0,v_no_raw=0,v_lip_raw=0;
    for(unsigned k=0;k<5;k++){
        unsigned x=(unsigned)lm[2*k]>>8,y=(unsigned)lm[2*k+1]>>8;
        if(x<2 || x>93 || y<10 || y>85)return 0;
        const uint8_t *p=tile+(y-2)*96+x-2;
        if(k>=3){
            v_lip_raw+=pbf_patch5(p+8*96)-pbf_patch5(p);
            continue;
        }
        /* Dark eye sockets above cheeks; brighter bridge above nostrils. */
        int v=k==2 ? pbf_patch5(p-8*96)+pbf_patch5(p-4*96)-2*pbf_patch5(p+4*96)
                   : 2*pbf_patch5(p+8*96)-pbf_patch5(p-4*96)-pbf_patch5(p);
        if(k==0) v_le_raw=v;
        else if(k==1) v_re_raw=v;
        else v_no_raw=v;
    }
    int v_le_cl  = fp_clamp_i32(v_le_raw,  -800, 2000);
    int v_re_cl  = fp_clamp_i32(v_re_raw,  -800, 2000);
    int v_no_cl  = fp_clamp_i32(v_no_raw,  -800, 2000);
    int v_lip_cl = fp_clamp_i32(v_lip_raw, -600, 1000);
    int ver_cl   = v_le_cl + v_re_cl + v_no_cl + v_lip_cl;

    /* Central 60% Y crop [26..70]x[26..70] stride 2 -> mean_y & face_std */
    uint32_t sum_y=0u,sum_y2=0u,cnt=0u;
    for(unsigned ry=26u;ry<=70u;ry+=2u){
        const uint8_t *row=tile+ry*96u;
        for(unsigned rx=26u;rx<=70u;rx+=2u){
            uint32_t yv=(uint32_t)row[rx];
            sum_y+=yv;
            sum_y2+=yv*yv;
            cnt++;
        }
    }
    uint32_t mean_y = cnt ? (sum_y / cnt) : 0u;
    int64_t var_num = (int64_t)sum_y2 * (int64_t)cnt - (int64_t)sum_y * (int64_t)sum_y;
    uint32_t var    = (cnt && var_num > 0) ? (uint32_t)(var_num / ((int64_t)cnt * (int64_t)cnt)) : 0u;
    uint32_t face_std = fp_isqrt_u32(var);

    int denom    = ((int)face_std > 10 ? (int)face_std : 10) * 50;
    int ver_norm = (ver_cl * 32) / denom;
    int pos_cnt  = (v_le_raw >= 150) + (v_re_raw >= 150) + (v_no_raw >= 150);

    if(dg){
        dg->ver_cl   = (int16_t)fp_clamp_i32(ver_cl,   -32768, 32767);
        dg->ver_norm = (int16_t)fp_clamp_i32(ver_norm, -32768, 32767);
        dg->v_le     = (int16_t)fp_clamp_i32(v_le_raw, -32768, 32767);
        dg->v_re     = (int16_t)fp_clamp_i32(v_re_raw, -32768, 32767);
        dg->v_no     = (int16_t)fp_clamp_i32(v_no_raw, -32768, 32767);
        dg->v_lip    = (int16_t)fp_clamp_i32(v_lip_raw,-32768, 32767);
        dg->face_std = (uint8_t)(face_std > 255u ? 255u : face_std);
        dg->mean_y   = (uint8_t)(mean_y > 255u ? 255u : mean_y);
        dg->pos_cnt  = (uint8_t)pos_cnt;
    }
    if (v_no_raw < 0 && v_lip_raw < -1200) return 0;
    return (pos_cnt >= 2 && ver_cl >= 500 && ver_norm >= 32 &&
            (ver_cl >= 1200 || ver_norm >= 52)) ? 1 : 0;
}
PBF_462 int z8_pbface_verify(const uint8_t *tile,const int32_t *lm){
    return pbf_verify_detailed(tile,lm,(Z8PbfDiag *)0);
}

#ifdef Z8_CONC_HOST_TEST
void *z8_conc_host_fp_worker_ctx_get(int create, uint32_t part) {
    return (void *)fp_worker_ctx_get_ex(create, (z8_ai_ctx_part_t)part);
}
int z8_conc_host_pbf_infer(void *pbf_ptr) {
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(1, Z8_AI_CTX_PART_INIT);
    return pbf_infer((Z8Pbf *)pbf_ptr, ctx);
}
int z8_conc_host_pbf_worker_step(void) {
    return pbf_worker();
}
void z8_conc_host_setup_gal_v2(const Z8FaceGalleryV2 *gal_v2) {
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(1, Z8_AI_CTX_PART_INIT);
    if (!ctx || !gal_v2) return;
    ctx->gallery_v2 = *gal_v2;
    ctx->gal_v2_loaded = 1u;
}
void z8_conc_host_seed_enroll_roi(const uint8_t *y96, const uint8_t *uv96) {
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(1, Z8_AI_CTX_PART_INIT);
    if (!ctx) return;
    z8_fp_roi_slot_t *s = &ctx->rois[5];
    fp_zero_bytes(s, sizeof(*s));
    s->group_id = 0;
    s->roi_w = 96u; s->roi_h = 96u; s->roi_step = 1;
    s->local_req.x0 = 12; s->local_req.y0 = 12;
    s->local_req.x1 = 84; s->local_req.y1 = 84;
    if (y96)  for (uint32_t i = 0u; i < 9216u; ++i) s->y_buf[i]  = y96[i];
    if (uv96) for (uint32_t i = 0u; i < 4608u; ++i) s->uv_buf[i] = uv96[i];
    ctx->enroll_cap_rot_mode = 0u;
    ctx->enroll_cap_raw_yaw_q8 = 0;
    ctx->enroll_cap_raw_pitch_q8 = 0;
    ctx->enroll_cap_face_px = 72u;
    ctx->enroll_best_sharp = 300u;
    ctx->blend.used = 0u;
}
uint32_t z8_conc_host_get_enroll_pend_mask(void) {
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(0, Z8_AI_CTX_PART_INIT);
    return ctx ? (uint32_t)ctx->enroll_pend_mask : 0u;
}
uint32_t z8_conc_host_get_gal_v2_count(void) {
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(0, Z8_AI_CTX_PART_INIT);
    return (ctx && ctx->gal_v2_loaded) ? ctx->gallery_v2.person_count : 0u;
}
void z8_conc_host_reset_ctx_state(void) {
    volatile z8_faceprio_state_t *st = w_fp_state();
    if (!st) return;
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get_ex(0, Z8_AI_CTX_PART_INIT);
    if (ctx) {
        ctx->last_reid_run_us = 0ULL;
        ctx->has_reid_run = 0u;
        ctx->reid_miss_streak = 0u;
        ctx->enroll_pend_mask = 0u;
        ctx->enroll_step0_mask = 0u;
        ctx->active_person_gid = -1;
        ctx->active_person_id = -1;
        fp_cand_cache_clear(&ctx->t463);
    }
}
#endif
