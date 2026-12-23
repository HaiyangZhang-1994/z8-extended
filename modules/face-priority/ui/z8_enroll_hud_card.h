/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / Pure-EL1)
 * 384x96 Multi-Angle Chinese LiveView Enrollment Guidance Card Renderer,
 * Pure-Integer 5-Point Head-Pose & Quality Evaluator, Auto-Capture UX FSM,
 * and OK Physical-Release + 400 ms Anti-Leak Key Filter.
 *
 * HARD INVARIANTS:
 *   - 0 writable .data / .bss globals in ROM (all state in caller-owned structs).
 *   - 0 floating-point instructions, 0 SIMD / Q-spills (-mgeneral-regs-only -mstrict-align).
 *   - 0 ARMv8.2+ instructions (Cortex-A53 ARMv8.0-A), 0 Split LL/SC.
 *   - 0 card/file I/O on GUI or display threads.
 */
#ifndef Z8_ENROLL_HUD_CARD_H
#define Z8_ENROLL_HUD_CARD_H

#include <stddef.h>
#include <stdint.h>
#include "z8_ai_ui_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. 384x96 RGBA8 Card Geometry & Rotation Modes
 * ============================================================================ */

#define Z8_ENROLL_HUD_W            384u
#define Z8_ENROLL_HUD_H            96u
#define Z8_ENROLL_HUD_PIXELS       (Z8_ENROLL_HUD_W * Z8_ENROLL_HUD_H)      /* 36,864 px */
#define Z8_ENROLL_HUD_BYTES        (Z8_ENROLL_HUD_PIXELS * 4u)              /* 147,456 B */

#define Z8_ENROLL_HUD_ROT_0        0u /* Landscape 384x96 */
#define Z8_ENROLL_HUD_ROT_CW90     1u /* Portrait CW 90 -> 96x384 */
#define Z8_ENROLL_HUD_ROT_CCW270   2u /* Portrait CCW 270 -> 96x384 */

/* ============================================================================
 * 2. Multi-Angle UX Phases, Target Poses, Coaching Codes & Thresholds
 * ============================================================================ */

/* Enrollment UX phases */
#define Z8_UX_IDLE                 0u
#define Z8_UX_WAIT_MODEL           1u /* Async AI loader busy -> "等待模型加载..." */
#define Z8_UX_ARMED                2u /* LiveView framing & pose coaching */
#define Z8_UX_CAPTURING            3u /* 5-frame sharpness burst */
#define Z8_UX_EXTRACTING           4u /* Dual-backend FACENP_V2 + A1a extraction */
#define Z8_UX_STEP_OK              5u /* Brief step captured celebration before next angle */
#define Z8_UX_DUP_WARN             6u /* Existing VIP matched: OK=merge, MENU=cancel */
#define Z8_UX_SAVING               7u /* Atomic FACEGAL2.BIN write on CPU2 */
#define Z8_UX_SUCCESS              8u /* Complete banner (Case B VIP active IMMEDIATELY!) */
#define Z8_UX_ERROR                9u /* Brief error banner */

/* Target head pose per step */
#define Z8_POSE_TARGET_FRONT       0u /* Step 1/3: Frontal */
#define Z8_POSE_TARGET_LEFT        1u /* Specific Left profile (rel_yaw_q8 <= -side) */
#define Z8_POSE_TARGET_RIGHT       2u /* Specific Right profile (rel_yaw_q8 >= +side) */
#define Z8_POSE_TARGET_UP          3u /* Step 4/4: Chin-up pitch (rel_pitch_q8 >= +up) */
#define Z8_POSE_TARGET_ANY         4u /* Fallback when LAND5 absent or add-angle */
#define Z8_POSE_TARGET_SIDE_ANY    5u /* Step 2/3 (order-independent!): EITHER Left OR Right! */

/* AF-area L/R face-selection capability (in Z8EnrollFrameInput.af_can_lr_select) */
#define Z8_AF_SEL_CAP_AUTO_LR      0u /* Default: Auto-Area / Wide-Area AF (L/R switches faces) */
#define Z8_AF_SEL_CAP_NO_LR        1u /* Single-Point / Pinpoint / Dynamic AF (no L/R face switch) */

/* Classified pose result from 5-point LAND5 landmarks */
#define Z8_POSE_CLASS_UNKNOWN      0u
#define Z8_POSE_CLASS_FRONT        1u
#define Z8_POSE_CLASS_LEFT         2u
#define Z8_POSE_CLASS_RIGHT        3u
#define Z8_POSE_CLASS_EXTREME      4u

/* Live coaching / status message codes (100% mapped to Chinese HUD prompts) */
#define Z8_COACH_NONE              0u
#define Z8_COACH_NO_FACE           1u  /* 未检测到人脸 */
#define Z8_COACH_MULTI_FACE        2u  /* 画面多人·请仅保留1人 */
#define Z8_COACH_TOO_FAR           3u  /* 请靠近一点 */
#define Z8_COACH_BLURRY            4u  /* 画面偏模糊·请保持稳定 */
#define Z8_COACH_TURN_FRONT        5u  /* 请面向镜头正面 */
#define Z8_COACH_TURN_LEFT         6u  /* 请将头向左微转 */
#define Z8_COACH_TURN_RIGHT        7u  /* 请将头向右微转 */
#define Z8_COACH_TILT_UP           8u  /* 请微微抬头 */
#define Z8_COACH_READY             9u  /* 保持稳定·按OK或快门拍摄 */
#define Z8_COACH_CAPTURING         10u /* 正在采集最佳清晰帧... */
#define Z8_COACH_EXTRACTING        11u /* 正在提取双模型特征... */
#define Z8_COACH_STEP_OK_FRONT     12u /* ✓ 正面采集成功！ */
#define Z8_COACH_STEP_OK_LEFT      13u /* ✓ 左侧面采集成功！ */
#define Z8_COACH_STEP_OK_RIGHT     14u /* ✓ 右侧面采集成功！ */
#define Z8_COACH_STEP_OK_GENERIC   15u /* ✓ 角度采集成功！ */
#define Z8_COACH_SAVING            16u /* ✓ 采集完成·正在保存至存储卡... */
#define Z8_COACH_DONE              17u /* ✓ 采集完成·已保存至存储卡 */
#define Z8_COACH_DUP_WARN          18u /* 已有重复人脸 (OK合并 / MENU取消) */
#define Z8_COACH_WAIT_MODEL        19u /* 等待相机加载AI模型... */
#define Z8_COACH_ERR_NO_MODEL      20u /* 卡上缺少人脸模型 */
#define Z8_COACH_ERR_FULL          21u /* 已注册列表已满 (8/8) */
#define Z8_COACH_ERR_SAVE          22u /* 保存失败·请检查存储卡 */
#define Z8_COACH_ERR_EXTRACT       23u /* 特征提取失败·请重试 */
#define Z8_COACH_ERR_VIDEO_MODE    24u /* 请先切换至照片模式 */
#define Z8_COACH_OCCLUDED          25u /* 面部有遮挡·请移开遮挡物 */
#define Z8_COACH_NO_EYE            26u /* 未看清眼睛·请正视且勿遮挡 */
#define Z8_COACH_WAIT_POSE         27u /* 正在检测姿态·请保持稳定 */
#define Z8_COACH_WRONG_PERSON      28u /* 与正面不符·请保持同一人 */
#define Z8_COACH_NEED_FOCUS        29u /* ✓ 角度到位·请半按快门合焦 */
#define Z8_COACH_TURN_SIDE_ANY     30u /* 请向任意一侧微转头 */
#define Z8_COACH_TURN_OTHER_SIDE   31u /* 请转向另一侧微转头 */
#define Z8_COACH_WRONG_DIR         32u /* 方向反了·请转向另一侧 */
#define Z8_COACH_AF_MODE_HINT      33u /* 请切至自动区域AF选人 */
#define Z8_COACH_BURST_POSE        34u /* 姿态偏离·请重新对准角度 */
#define Z8_COACH_FOCUSED_HOLD      35u /* 已合焦·请保持稳定 */
#define Z8_COACH_MAX               35u

/* Error codes (1:1 aligned with Z8_ENROLL_ERR_* in z8_ai_ui_abi.h) */
#define Z8_UX_ERR_OK               0u
#define Z8_UX_ERR_NO_MODEL         1u
#define Z8_UX_ERR_NO_FACE          2u
#define Z8_UX_ERR_TOO_SMALL        3u
#define Z8_UX_ERR_FULL             4u
#define Z8_UX_ERR_SAVE             5u
#define Z8_UX_ERR_EXTRACT          6u
#define Z8_UX_ERR_VIDEO_MODE       7u
#define Z8_UX_ERR_POSE             8u
#define Z8_UX_ERR_BLUR             9u
#define Z8_UX_ERR_OCCLUDED         10u
#define Z8_UX_ERR_ID_MISMATCH      11u

/* Pure-integer eye-axis head-pose thresholds (Q8 of eye_dist; empirically calibrated on real LAND5MDL.BIN
 * fp=0xfc85cfb2 across 43 MTCNN stills + 6 multi-pose portraits + 240 CelebV-HQ frames @ 96px!) */
#define Z8_POSE_FRONT_ENTER_Q8      36  /* |rel_yaw| <= 0.141 (~16 deg; strict frontal anchor, non-overlapping 36..40 deadband) */
#define Z8_POSE_FRONT_EXIT_Q8       64  /* |rel_yaw| <= 0.250 (relaxed slight-angle hold hysteresis) */
#define Z8_POSE_FRONT_LOCK_EXIT_Q8  80  /* |rel_yaw| <= 0.313 (sticky AF-locked hold) */
#define Z8_POSE_SIDE_ENTER_Q8       40  /* |rel_yaw| >= 0.156 (~18 deg comfortable side; strictly > 36!) */
#define Z8_POSE_SIDE_EXIT_Q8        24  /* |rel_yaw| >= 0.094 (normal hold hysteresis) */
#define Z8_POSE_SIDE_LOCK_EXIT_Q8   16  /* |rel_yaw| >= 0.063 (sticky AF-locked hold on micro-wobble) */
#define Z8_POSE_SIDE_MAX_Q8         220 /* |rel_yaw| <= 0.859 (reject extreme profile) */
#define Z8_POSE_WRONG_DIR_Q8        30  /* Step 3 opposite-sign turn >= 0.117 -> explicit WRONG_DIR cue! */
#define Z8_POSE_UP_NOMINAL_EN_Q8    146 /* Empirical frontal eye-to-nose vertical median (41 stills: 146.0) */
#define Z8_POSE_UP_ENTER_Q8         24  /* rel_pitch >= +24 (>4.7 sigma above 5.1 Q8 jitter -> ~15 deg chin-up) */
#define Z8_POSE_UP_EXIT_Q8          14  /* rel_pitch >= +14 (normal hold hysteresis) */
#define Z8_POSE_UP_LOCK_EXIT_Q8     8   /* rel_pitch >= +8  (sticky AF-locked hold) */
#define Z8_POSE_UP_MAX_Q8           120 /* Reject extreme look-up losing facial features */
#define Z8_POSE_MOUTH_FRONT_Q8      72  /* |mouth_yaw| <= 0.281 for frontal (smile-friendly) */
#define Z8_POSE_MOUTH_SIDE_ENTER_Q8 52  /* Relaxed opposite-sign mouth tolerance on side (155/155 valid pass!) */
#define Z8_POSE_MOUTH_SIDE_EXIT_Q8  72  /* Hold-hysteresis mouth tolerance on side */
#define Z8_POSE_MOUTH_SIDE_Q8       Z8_POSE_MOUTH_SIDE_ENTER_Q8

/* Unified yaw_q8 -> degrees conversion scale (single source of truth across HUD + Vault + Worker!
 * Empirical LAND5MDL.BIN slope ~0.45 deg/Q8: deg = (yaw_q8 * 115) >> 8 => 36->16°, 40->18°, 55->25°, 100->45°!) */
#define Z8_POSE_YAW_DEG_SCALE       115

static inline int16_t z8_enroll_yaw_q8_to_deg(int32_t yaw_q8) {
    int32_t v = (yaw_q8 * Z8_POSE_YAW_DEG_SCALE);
    return (int16_t)((v >= 0) ? ((v + 128) >> 8) : -((-v + 128) >> 8));
}

/* Glasses-safe visual anti-occlusion thresholds (calibrated on LFW + real LAND5MDL.BIN 96px side profiles) */
#define Z8_OCCL_FLIP_FRONT_MAX_Q8   66u /* Frontal non-occl (absorbs 96px LV 59..66 jitter; catches real occl 80+) */
#define Z8_OCCL_FLIP_SIDE_MAX_Q8    96u /* 4.63: Side profile non-occl (96, +16 sticky=112) */
#define Z8_OCCL_FLIP_SIDE_LEG_Q8    72u /* Legacy r123 side flip_err ceiling (when SIDE_RELAX toggled OFF) */
#define Z8_OCCL_EYE_STD_MIN        3u  /* Strong lens glare p05=3; catches 96.7% hand-half-face (p50=0) */
#define Z8_OCCL_MOUTH_STD_MIN      4u  /* Catches 100.0% hand/mask over mouth (p50=0) */

/* Default quality & timing parameters */
#define Z8_UX_DEFAULT_MIN_FACE_PX  48
#define Z8_UX_DEFAULT_MIN_SHARP    70u
#define Z8_UX_STEADY_HOLD_US       UINT64_C(500000)  /* 0.5 s steady-hold auto-capture */
#define Z8_UX_AF_LOCK_HOLD_US      UINT64_C(1800000) /* 1.8 s AF lock grace while moving thumb to OK */
#define Z8_UX_READY_HOLD_US        UINT64_C(1500000) /* 1.5 s sticky READY (blue box) grace on micro-shift */
#define Z8_UX_READY_DROP_TICKS     3u                /* 3 consecutive non-ready ticks before dropping blue */
#define Z8_UX_STEP_OK_HOLD_US      UINT64_C(650000)  /* 0.65 s step success celebration */
#define Z8_UX_TOAST_US             UINT64_C(1800000) /* 1.8 s completion / error toast */
#define Z8_UX_MULTI_VOICE_DEBOUNCE UINT64_C(4000000) /* 4.0 s voice coaching debounce */
#define Z8_UX_INTRO_URGENT_GRACE   UINT64_C(1600000) /* 1.6 s intro grace before urgent multi/occl */
#define Z8_UX_INTRO_COACH_GRACE    UINT64_C(2400000) /* 2.4 s intro grace before coaching/AF cues */
#define Z8_UX_OK_COOLDOWN_US       UINT64_C(400000)  /* 400 ms OK anti-leak cooldown */

/* Actions returned by z8_enroll_ux_step() for the worker caller to execute */
#define Z8_UX_ACT_NONE             0u
#define Z8_UX_ACT_START_CAPTURE    1u /* Begin 5-frame sharpness burst */
#define Z8_UX_ACT_FINISH_SAVE      2u /* Early save after >= 1 step (DISP) */
#define Z8_UX_ACT_CANCEL           3u /* Cancel & restore previous FP mode (MENU) */
#define Z8_UX_ACT_CONFIRM_DUP      4u /* Merge into duplicate VIP slot (OK on DUP_WARN) */

/* ============================================================================
 * 3. Data Structures (Zero Globals — All Caller-Owned!)
 * ============================================================================ */

/* Per-frame geometry, sharpness, hardware & visual anti-occlusion cues, and LAND5 landmarks */
typedef struct z8_enroll_frame_input {
    uint32_t cand_count;      /* Number of detected faces in LiveView */
    int32_t  primary_w;       /* Primary face width in LV pixels */
    int32_t  primary_h;       /* Primary face height in LV pixels */
    int32_t  secondary_area;  /* Area (w*h) of 2nd-largest face (0 if cand_count <= 1) */
    uint32_t sharpness;       /* Integer Laplacian sharpness score */
    uint8_t  has_sharpness;   /* 1 if sharpness is measured & valid */
    uint8_t  has_landmarks;   /* 1 if lm_q8[10] from LAND5 is valid */
    uint8_t  confirm_only, steady_ok; /* LiveView policy, formerly padding */
    int32_t  lm_q8[10];       /* [Lx,Ly, Rx,Ry, Nx,Ny, MLx,MLy, MRx,MRy] in Q8 pixels */
    /* r105 optional hardware & visual anti-occlusion fields (zero-init = legacy compat!) */
    uint8_t  has_hw_quality;  /* 1 if populated from Nikon SubjectDb FaceInd/LEye/REye */
    uint8_t  hw_occluded;     /* 1 if FaceInd occluded/hold/stale/low-conf/suppress_eye */
    uint8_t  hw_eye_count;    /* 0..2 live unoccluded Nikon LEye/REye detections */
    uint8_t  hw_eye_align_ok; /* 1 if live Nikon eye(s) spatially agree with LAND5 eyes */
    uint8_t  has_vis_quality; /* 1 if H-flip LAND5 & eye/mouth luminance std computed */
    uint8_t  flip_err_q8;     /* H-flip LAND5 self-consistency error in Q8 of eye_dist */
    uint8_t  eye_std_min;     /* Min luminance std-dev across L/R eye patches */
    uint8_t  eye_std_near;    /* Luminance std-dev of nearer (camera-facing) eye */
    uint8_t  mouth_std_min;   /* Min luminance std-dev across L/R mouth patches */
    uint8_t  vis_occluded;    /* 1 if visual ROI-level occlusion gate explicitly tripped */
    int16_t  roi_bw_px;       /* Face box width in ROI pixel space of lm_q8 (0=unknown) */
    int16_t  roi_bh_px;       /* Face box height in ROI pixel space of lm_q8 (0=unknown) */
    uint16_t _pad_q;
    /* r106/r108 optional AF focus-lock, head-turn stability & multi-face AF target fields (zero-init compat!) */
    uint8_t  has_af_focus;       /* 1 when a target-qualified AF result is provided */
    uint8_t  af_in_focus;        /* 1 = Nikon green-box in-focus locked, 0 = not focused yet */
    uint8_t  hw_unstable;        /* 1 = FaceInd stale/hold/miss>=2 during turn -> WAIT_POSE */
    uint8_t  af_target_selected; /* r108: 1 = Nikon eye/face AF selected this exact group_id */
    /* r124 optional frontal-baseline, order-independent side, AF-area & feature-toggle fields (zero-init compat!) */
    uint8_t  has_baseline;         /* 1 if base_yaw_q8 / base_pitch_q8 from Step 0 are valid */
    int8_t   first_side_sign;      /* 0=unset, -1=Step2 captured left, +1=Step2 captured right */
    uint8_t  af_can_lr_select;     /* Z8_AF_SEL_CAP_AUTO_LR (0) or Z8_AF_SEL_CAP_NO_LR (1) */
    uint8_t  user_manual_selected; /* 1 = user explicitly picked target (L/R) or session target locked */
    int16_t  base_yaw_q8;          /* Step 0 captured frontal yaw_q8 */
    int16_t  base_pitch_q8;        /* Step 0 captured frontal pitch_q8 */
    uint8_t  total_face_count;     /* Exact 26-group face count (0 => fallback to cand_count) */
    uint8_t  steady_progress_q8;   /* 4.62: continuous stability progress 0..255 while focused */
    uint8_t  af_key_held;          /* 4.62: 1 if S1/AF-ON currently held by user */
    uint8_t  _pad_r124;
    uint32_t r124_feat_mask;       /* Copy of Z8AiUiState.enroll_reserved[4] (0 = all r124 ON!) */
} Z8EnrollFrameInput;

/* Pose & quality evaluation output */
typedef struct z8_enroll_pose_eval {
    int32_t  yaw_q8;          /* Eye-axis projected nose yaw in Q8 of eye_dist */
    int32_t  eye_dist_q8;     /* Exact integer inter-ocular distance in Q8 pixels */
    uint8_t  pose_class;      /* Z8_POSE_CLASS_* */
    uint8_t  pose_matched;    /* 1 if pose matches current target pose (with hysteresis) */
    uint8_t  quality_ok;      /* 1 if face + size + occlusion + sharpness all pass */
    uint8_t  all_ready;       /* 1 if pose_matched && quality_ok && af_in_focus (blue box!) */
    uint8_t  coach_code;      /* Z8_COACH_* */
    uint8_t  is_portrait_90;  /* r124: 1 if |ey| > |ex| (portrait 90 deg or >45 deg roll) */
    uint8_t  reject_reason;   /* r124: Z8_ENROLL_ERR_* corresponding to rejection (0 if ready) */
    uint8_t  _pad;
    int32_t  pitch_q8;        /* r124: Eye-axis perpendicular pitch Q8 (positive = chin UP) */
    int32_t  mouth_yaw_q8;    /* r124: Eye-axis projected mouth yaw Q8 */
    int32_t  rel_yaw_q8;      /* r124: yaw_q8 - base_yaw_q8 (if has_baseline, else yaw_q8) */
    int32_t  rel_pitch_q8;    /* r124: pitch_q8 - base_pitch_q8 (if has_baseline, else pitch_q8) */
} Z8EnrollPoseEval;

/* Key filter output events (consumed by worker / UX FSM) */
typedef struct z8_enroll_key_events {
    uint8_t  ok_pressed;      /* Rising edge of OK / Sub-C / S2 in ARMED or DUP_WARN */
    uint8_t  disp_pressed;    /* Rising edge of DISP in ARMED (early finish if >=1 step) */
    uint8_t  menu_pressed;    /* Rising edge of MENU / leaving Photo LV */
    uint8_t  swallowed_ok;    /* 1 if OK bit was stripped from decoded_words[] */
    uint8_t  swallowed_disp;  /* 1 if DISP bit was stripped from decoded_words[] */
    uint8_t  active_guard;    /* 1 if anti-leak latch or cooldown is active */
    uint8_t  lr_pressed;      /* r124: rising edge of Multi-Selector Left/Right (un-swallowed!) */
    uint8_t  _pad;
} Z8EnrollKeyEvents;

/* OK Physical-Release + 400 ms Anti-Leak Key Filter + Live S1/AF-ON/S2 State (caller-owned!) */
typedef struct z8_enroll_key_filter {
    uint8_t  seen_photo_lv;
    uint8_t  ok_prev_down;
    uint8_t  ok_swallow_latched; /* Stays 1 until physical snap_down == 0! */
    uint8_t  disp_prev_down;
    uint8_t  menu_prev_down;
    uint8_t  s2_swallow_latched; /* Stays 1 until physical S2 full-shutter == 0! */
    uint8_t  s2_prev_down;       /* r107: rising-edge detector for MCU S2 full-shutter! */
    uint8_t  af_key_held;        /* r107: 1 while S1 half-press / AF-ON / V-AF is held! */
    uint64_t ok_cooldown_until_us;
    uint32_t ok_swallow_count;   /* Diagnostic telemetry */
    uint32_t af_key_since_ms;    /* r107: monotonic ms when S1/AF-ON engaged (0 = released) */
    uint8_t  lr_prev_down;       /* r124: Multi-Selector L/R edge detector (NEVER swallowed!) */
    uint8_t  af_key_edge_seq;    /* 4.63: CPU0 single-writer seq bumped on af_key_held 0<->1 */
    uint8_t  s2_phys_down;       /* live physical S2 state seen by Hook 20 (full_request) */
    uint8_t  s2_native_held;     /* 1 while current S2 hold belongs to Nikon's release FSM */
    uint8_t  _pad_kf[4];
} Z8EnrollKeyFilter;

_Static_assert(sizeof(Z8EnrollKeyFilter) == 32u, "Z8EnrollKeyFilter ABI size");

/* Output from z8_enroll_ux_step() */
typedef struct z8_enroll_ux_step_out {
    uint32_t action;          /* Z8_UX_ACT_* */
    uint32_t voice_clip;      /* Z8_VOICE_CLIP_* or 0xFF (Z8_VOICE_CLIP_NONE) */
    uint8_t  blue_box_ready;  /* 1 -> Plane 3 framing lock turns Sky-Blue! */
    uint8_t  allow_case_b;    /* 1 -> CPU1 worker runs real Case B VIP recognition! */
    uint8_t  _pad[2];
    Z8EnrollPoseEval eval;
} Z8EnrollUxStepOut;

/* Master Multi-Angle Enrollment UX Controller Context (caller-owned, 0 globals!) */
typedef struct z8_enroll_ux_ctx {
    uint32_t phase;               /* Z8_UX_* */
    int32_t  target_person;       /* -1 = new person, 0..7 = add angle to slot */
    uint8_t  total_steps;         /* 3 (default: Front/Left/Right) or 4 */
    uint8_t  step_idx;            /* 0..total_steps-1 */
    uint8_t  steps_done;          /* 0..total_steps */
    uint8_t  auto_capture_on;     /* 1 = 0.5 s steady-hold auto-capture + OK override */
    uint8_t  coach_code;          /* Current Z8_COACH_* */
    uint8_t  last_pose_matched;   /* For pose hysteresis */
    uint8_t  stability_q8;        /* 0..255 auto-capture countdown progress bar */
    uint8_t  last_err;            /* Z8_UX_ERR_* */
    uint8_t  is_add_angle;        /* 1 if supplementing existing person slot */
    uint8_t  front_voice_sent;    /* 1 once initial Front prompt has been emitted */
    uint8_t  burst_samples;       /* 0..5 during CAPTURING */
    uint8_t  allow_case_b_reid;   /* 1 during IDLE or SUCCESS (fixes post-4/4 delay!) */

    int32_t  dup_person;          /* Existing VIP slot on DUP_WARN, or -1 */
    int32_t  dup_sim_q15;         /* Similarity of duplicate match */
    int32_t  min_face_px;         /* Default Z8_UX_DEFAULT_MIN_FACE_PX (48) */
    uint32_t min_sharpness;       /* Default Z8_UX_DEFAULT_MIN_SHARP (120) */
    int32_t  last_yaw_q8;

    uint64_t steady_start_us;
    uint64_t steady_hold_us;      /* Default Z8_UX_STEADY_HOLD_US (500,000 us) */
    uint64_t phase_until_us;
    uint64_t last_multi_voice_us;
    uint64_t last_occl_voice_us;
    uint64_t step_enter_us;       /* Set on begin & step advance (protects intro voice!) */
    uint64_t last_coach_voice_us; /* Debounce timestamp across all coaching reminders */
    uint64_t need_focus_since_us; /* Time entered Z8_COACH_NEED_FOCUS (wait >= 2.4s -> clip 10) */

    /* Pending key triggers latched from key filter */
    uint8_t  req_capture;
    uint8_t  req_finish;
    uint8_t  req_cancel;
    uint8_t  last_coach_code;     /* Last coaching code voiced */

    /* r108: Sticky AF focus lock & blue-box ready hold (eliminates wobble drop when pressing OK!) */
    uint64_t af_lock_until_us;    /* 1.8 s AF lock grace while moving thumb to OK */
    uint64_t ready_hold_until_us; /* 1.5 s sticky READY blue-box grace on micro-shift */
    uint8_t  ready_latched;       /* 1 once pose+quality+AF all passed on current step */
    uint8_t  ready_drop_streak;   /* Consecutive non-ready ticks before dropping blue box */
    int8_t   first_side_sign;     /* r124: 0=unset, -1=Step2 was left, +1=Step2 was right */
    uint8_t  has_baseline;        /* r124: 1 once Step 0 frontal baseline captured */
    uint8_t  hw_unstable_streak;  /* r124: consecutive hw_unstable ticks (tolerates 1-2f hold!) */
    uint8_t  has_step_pose_ov;    /* r124: 1 if worker pushed exact burst-winner yaw/pitch */
    int16_t  base_yaw_q8;         /* r124: Step 0 frontal baseline yaw_q8 */
    int16_t  base_pitch_q8;       /* r124: Step 0 frontal baseline pitch_q8 */
    int16_t  last_pitch_q8;       /* r124: Latest evaluated pitch_q8 */
    int16_t  last_rel_yaw_q8;     /* r124: Latest evaluated rel_yaw_q8 */
    int16_t  step_cap_yaw_q8;     /* r124: Burst-winner raw yaw_q8 for commit baseline/side latch */
    int16_t  step_cap_pitch_q8;   /* r124: Burst-winner raw pitch_q8 for commit baseline latch */
    uint32_t r124_feat_mask;      /* r124: Runtime feature toggle mask (0 = all ON!) */
    uint8_t  multi_active_hud;    /* r126: 1 if multi-person frame with active Eye-AF lock */
    uint8_t  af_key_held_hud;     /* 4.62: 1 if S1/AF-ON currently held */
    uint8_t  pose_is_side_hud;    /* 4.63: 1 if current evaluated pose is turned side */
    uint8_t  _pad_r126;
    /* 4.63: Decoupled HUD display hysteresis & multi-frame voice confirmation streaks */
    uint8_t  disp_coach_code;
    uint8_t  disp_cand_code;
    uint8_t  disp_cand_streak;
    uint8_t  occl_voice_streak;
    uint8_t  swaf_voice_streak;
    uint8_t  _pad_r142[3];
    uint64_t disp_since_us;
    uint64_t disp_cand_since_us;
    uint64_t occl_voice_since_us;
    uint64_t swaf_voice_since_us;
} Z8EnrollUxCtx;

/* Compact read-only HUD rendering descriptor (can be snapshotted across threads!) */
typedef struct z8_enroll_hud_view {
    uint8_t  phase;           /* Z8_UX_* */
    uint8_t  step_idx;        /* 0..3 */
    uint8_t  steps_done;      /* 0..4 */
    uint8_t  total_steps;     /* 3 or 4 */
    uint8_t  coach_code;      /* Z8_COACH_* */
    uint8_t  stability_q8;    /* 0..255 progress bar fill */
    uint8_t  is_add_angle;    /* 1 if supplementing existing VIP */
    uint8_t  last_err;        /* Z8_UX_ERR_* */
    uint8_t  anim_tick;       /* Optional spinner animation tick */
    uint8_t  manual_shutter;  /* 0 = AF Lock Auto (def), 1 = Manual Shutter */
    uint8_t  _pad[2];         /* r124: [0]=(uint8_t)(int8_t)first_side_sign, [1]=hud_flags (keeps {0} init compat!) */
} Z8EnrollHudView;

#define Z8_HUD_FLAG_SIDE_POSE    (1u << 3) /* 4.63: turned side pose (near-eye prompt) */
#define Z8_HUD_FLAG_AF_HELD      (1u << 2) /* 4.62: S1/AF-ON currently held */
#define Z8_HUD_FLAG_RETAKE_FRONT (1u << 1)
#define Z8_HUD_FLAG_MULTI_ACTIVE   (1u << 0) /* Multi-person frame with active Eye-AF lock */

static inline int8_t z8_enroll_hud_view_first_side(const Z8EnrollHudView *v) {
    return v ? (int8_t)v->_pad[0] : 0;
}
static inline uint8_t z8_enroll_hud_view_flags(const Z8EnrollHudView *v) {
    return v ? v->_pad[1] : 0u;
}

_Static_assert(sizeof(Z8EnrollHudView) == 12u, "Z8EnrollHudView must remain 12 B");

/* ============================================================================
 * 3b. Cross-CPU Shared Enrollment Control Block (Boot-Cleared DRAM 0x0A11724A00)
 * ============================================================================ */

#define Z8_ENROLL_SHARED_VA        UINT64_C(0x0A11724A00) /* Free reserve below Z8AiHubState 0x0A11724C00 */
#define Z8_ENROLL_SHARED_MAGIC     UINT32_C(0x3155455A)   /* 'ZEU1' */
#define Z8_ENROLL_SHARED_VERSION   3u
#define Z8_AI_HUD_FLAG_ENROLL_CARD UINT32_C(0x20000000)   /* Bit 29: render 384x96 Chinese HUD card */

typedef struct z8_enroll_shared_block {
    uint32_t          magic;                /* +0x000: 'ZEU1' */
    uint32_t          version;              /* +0x004: 1 */
    uint32_t          voice_mode;           /* +0x008: Z8_VOICE_MODE_* (0=Voice, 1=Beep, 2=Off) */
    uint32_t          enroll_audio_active;  /* +0x00C: 1 while enrollment owns audio */
    uint32_t          voice_req_seq;        /* +0x010: incremented on voice clip post */
    uint32_t          voice_ack_seq;        /* +0x014: matched by CPU2 voice worker */
    uint32_t          voice_req_clip;       /* +0x018: Z8_VOICE_CLIP_* or 0xFF (stop) */
    uint32_t          hud_dirty_seq;        /* +0x01C: bumped whenever hud_view updates */
    uint32_t          voice_pack_ready;     /* +0x020: 1 once VOICE.BIN CRC32 verified */
    uint32_t          voice_plays_mirror;   /* +0x024: mirrored telemetry */
    uint64_t          hud_heap_buf_va;      /* +0x028: on-demand 147,480 B heap buffer for 384x96 */
    Z8EnrollHudView   hud_view;             /* +0x030 (12 B): read-only HUD view for live_ui.c */
    uint32_t          voice_clip_count;     /* +0x03C: validated clip_count in VOICE.BIN (13 in r106) */
    Z8EnrollKeyFilter key_filter;           /* +0x040: OK physical-release + 400 ms anti-leak */
    Z8EnrollUxCtx     ux;                   /* multi-angle UX state machine */
    /* r124 Zero-LL/SC single-writer button mailbox channels & AF-area info (pure stlr/ldar!) */
    uint32_t          key_evt_seq;          /* Single-writer: ONLY z8_fp_handle_enroll_keys:
                                             *   [7:0]=ok, [15:8]=disp, [23:16]=menu, [31:24]=lr */
    uint32_t          s2_cap_seq;           /* Single-writer: ONLY z8_enroll_s2_intercept_c (CPU0 Hook 20) */
    uint32_t          ui_cancel_seq;        /* Single-writer: ONLY z8_face_enroll_cancel (CPU0 API)        */
    uint32_t          af_area_info;         /* Single-writer: ONLY CPU0 (z8_ai_bluebox.c):
                                             *   [7:0]=setdb_af_area, [15:8]=subj_det, [16]=lr_avail, [17]=valid */
    uint32_t          key_evt_seen;         /* Single-writer: CPU1 worker (synced before ARMED!)           */
    uint32_t          s2_cap_seen;          /* Single-writer: CPU1 worker (synced before ARMED!)           */
    uint32_t          ui_cancel_seen;       /* Single-writer: CPU1 worker (synced before ARMED!)           */
    uint32_t tap_db_frame; /* SubjectDb epoch observed at publication, protected by L0 seq */
    uint32_t check_person, check_frame, check_seq, check_generation;
    uint32_t check_count, check_hits, check_result; /* 1 pending, 2 seen, 3 inconclusive */
    uint64_t check_start_us;
    uint32_t stale_drops, duplicate_drops, detail_ok, detail_aborts;
    uintptr_t pbf;
    uint32_t pb_request_ms; /* menu writer, key/cfg reader */
    uint32_t pb_seen_ms, pb_stage, pb_since_ms; /* CPU2 album tick single writer */
    uint32_t pb_req_seq;    /* menu single writer (pure stlr) */
    uint32_t pb_ok_rel_seq; /* key task single writer: OK released for req_seq */
    uint32_t pb_abort_seq;  /* key task single writer: MENU/Play abort for req_seq */
    uint32_t photo_target, photo_capture, photo_gen, photo_shot_seq, photo_vgen;
    uint32_t guide_frame, guide_track; /* CPU2 only; HUD reads top 2 bits (448 B exact!) */
} Z8EnrollSharedBlock;

_Static_assert(offsetof(Z8EnrollSharedBlock, voice_clip_count) == 0x3Cu, "voice_clip_count offset +0x3C");
_Static_assert(sizeof(Z8EnrollSharedBlock) <= 448u, "Z8EnrollSharedBlock must fit below 0x0A11724BF0");

/* Packed AF-area info helpers (in Z8EnrollSharedBlock.af_area_info) */
#define Z8_AF_AREA_INFO_LR_AVAIL_BIT   (1u << 16)
#define Z8_AF_AREA_INFO_VALID_BIT      (1u << 17)

static inline uint32_t z8_enroll_pack_af_area_info(uint8_t setdb_af_area, uint8_t subj_det, int lr_avail) {
    return ((uint32_t)setdb_af_area) |
           (((uint32_t)subj_det) << 8u) |
           (lr_avail ? Z8_AF_AREA_INFO_LR_AVAIL_BIT : 0u) |
           Z8_AF_AREA_INFO_VALID_BIT;
}

/* ============================================================================
 * 3c. r124 Zero-LL/SC Single-Writer Atomic Button Mailbox (CPU0 -> CPU1)
 *     Strictly pure ldar / stlr (ZERO ldaxr/stlxr on Cortex-A53!), ZERO dropped presses,
 *     100% backward-compatible with legacy enroll_*_req fields for existing host tests.
 * ============================================================================ */

/* Call in z8_face_enroll_start_slot() BEFORE setting u->enroll_state = Z8_ENROLL_ARMED. */
static inline void z8_enroll_btn_mbox_sync_on_arm(volatile Z8AiUiState *u,
                                                  volatile Z8EnrollSharedBlock *sh) {
    (void)u;
    if (!sh) return;
    uint32_t cur_key = __atomic_load_n(&sh->key_evt_seq,   __ATOMIC_ACQUIRE);
    uint32_t cur_s2  = __atomic_load_n(&sh->s2_cap_seq,    __ATOMIC_ACQUIRE);
    uint32_t cur_can = __atomic_load_n(&sh->ui_cancel_seq, __ATOMIC_ACQUIRE);
    __atomic_store_n(&sh->key_evt_seen,   cur_key, __ATOMIC_RELEASE);
    __atomic_store_n(&sh->s2_cap_seen,    cur_s2,  __ATOMIC_RELEASE);
    __atomic_store_n(&sh->ui_cancel_seen, cur_can, __ATOMIC_RELEASE);
}

/* Call ONLY on CPU0 key-poll task (z8_fp_handle_enroll_keys) — single writer to key_evt_seq! */
static inline void z8_enroll_btn_mbox_post_keys(volatile Z8AiUiState *u,
                                                volatile Z8EnrollSharedBlock *sh,
                                                const Z8EnrollKeyEvents *kev) {
    if (!kev) return;
    if (!kev->ok_pressed && !kev->disp_pressed && !kev->menu_pressed && !kev->lr_pressed) return;
    if (u) {
        if (kev->ok_pressed)   __atomic_store_n(&u->enroll_capture_req, 1u, __ATOMIC_RELEASE);
        if (kev->disp_pressed) __atomic_store_n(&u->enroll_finish_req,  1u, __ATOMIC_RELEASE);
        if (kev->menu_pressed) __atomic_store_n(&u->enroll_cancel_req,  1u, __ATOMIC_RELEASE);
    }
    if (sh) {
        uint32_t cur  = __atomic_load_n(&sh->key_evt_seq, __ATOMIC_RELAXED);
        uint32_t ok   = (cur & 0xFFu);
        uint32_t disp = ((cur >> 8u) & 0xFFu);
        uint32_t menu = ((cur >> 16u) & 0xFFu);
        uint32_t lr   = ((cur >> 24u) & 0xFFu);
        if (kev->ok_pressed)   ok   = (ok + 1u) & 0xFFu;
        if (kev->disp_pressed) disp = (disp + 1u) & 0xFFu;
        if (kev->menu_pressed) menu = (menu + 1u) & 0xFFu;
        if (kev->lr_pressed)   lr   = (lr + 1u) & 0xFFu;
        uint32_t nxt = ok | (disp << 8u) | (menu << 16u) | (lr << 24u);
        __atomic_store_n(&sh->key_evt_seq, nxt, __ATOMIC_RELEASE);
    }
}

/* Call ONLY in z8_enroll_s2_intercept_c (CPU0 Hook 20) — single writer to s2_cap_seq! */
static inline void z8_enroll_btn_mbox_post_s2(volatile Z8AiUiState *u,
                                              volatile Z8EnrollSharedBlock *sh) {
    if (u) {
        __atomic_store_n(&u->enroll_capture_req, 1u, __ATOMIC_RELEASE);
    }
    if (sh) {
        uint32_t s = __atomic_load_n(&sh->s2_cap_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&sh->s2_cap_seq, s + 1u, __ATOMIC_RELEASE);
    }
}

/* Call ONLY in z8_face_enroll_cancel (CPU0 API) — single writer to ui_cancel_seq! */
static inline void z8_enroll_btn_mbox_post_cancel(volatile Z8AiUiState *u,
                                                  volatile Z8EnrollSharedBlock *sh) {
    if (u) {
        __atomic_store_n(&u->enroll_cancel_req, 1u, __ATOMIC_RELEASE);
    }
    if (sh) {
        uint32_t s = __atomic_load_n(&sh->ui_cancel_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&sh->ui_cancel_seq, s + 1u, __ATOMIC_RELEASE);
    }
}

/* Call ONLY on CPU1 enroll worker (z8_faceprio_worker.c) — zero LL/SC, zero dropped events! */
static inline void z8_enroll_btn_mbox_consume(volatile Z8AiUiState *u,
                                              Z8EnrollSharedBlock *sh,
                                              Z8EnrollKeyEvents *out_ev) {
    if (!out_ev) return;
    out_ev->ok_pressed     = 0u;
    out_ev->disp_pressed   = 0u;
    out_ev->menu_pressed   = 0u;
    out_ev->swallowed_ok   = 0u;
    out_ev->swallowed_disp = 0u;
    out_ev->active_guard   = 0u;
    out_ev->lr_pressed     = 0u;
    out_ev->_pad           = 0u;
    if (!u || !sh) return;

    int use_mbox = z8_ai_ui_r124_feat_enabled(u, Z8_ENROLL_R124_FEAT_ATOM_MBOX);
    if (use_mbox) {
        uint32_t cur_key = __atomic_load_n(&sh->key_evt_seq, __ATOMIC_ACQUIRE);
        uint32_t old_key = sh->key_evt_seen;
        if (cur_key != old_key) {
            if ((cur_key & 0xFFu) != (old_key & 0xFFu))                     out_ev->ok_pressed   = 1u;
            if (((cur_key >> 8u) & 0xFFu) != ((old_key >> 8u) & 0xFFu))     out_ev->disp_pressed = 1u;
            if (((cur_key >> 16u) & 0xFFu) != ((old_key >> 16u) & 0xFFu))   out_ev->menu_pressed = 1u;
            if (((cur_key >> 24u) & 0xFFu) != ((old_key >> 24u) & 0xFFu))   out_ev->lr_pressed   = 1u;
            sh->key_evt_seen = cur_key;
        }

        uint32_t cur_s2 = __atomic_load_n(&sh->s2_cap_seq, __ATOMIC_ACQUIRE);
        if (cur_s2 != sh->s2_cap_seen) {
            out_ev->ok_pressed = 1u;
            sh->s2_cap_seen    = cur_s2;
        }

        uint32_t cur_can = __atomic_load_n(&sh->ui_cancel_seq, __ATOMIC_ACQUIRE);
        if (cur_can != sh->ui_cancel_seen) {
            out_ev->menu_pressed = 1u;
            sh->ui_cancel_seen   = cur_can;
        }
    }

    /* Backward-compat fallback for host tests writing enroll_*_req directly (pure ldar/stlr, 0 LL/SC!) */
    if (__atomic_load_n(&u->enroll_capture_req, __ATOMIC_ACQUIRE) != 0u) {
        out_ev->ok_pressed = 1u;
        __atomic_store_n(&u->enroll_capture_req, 0u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&u->enroll_finish_req, __ATOMIC_ACQUIRE) != 0u) {
        out_ev->disp_pressed = 1u;
        __atomic_store_n(&u->enroll_finish_req, 0u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&u->enroll_cancel_req, __ATOMIC_ACQUIRE) != 0u) {
        out_ev->menu_pressed = 1u;
        __atomic_store_n(&u->enroll_cancel_req, 0u, __ATOMIC_RELEASE);
    }
}

#if defined(V71R7_HOST_TEST) || defined(Z8_FACEPRIO_HOST_TEST) || defined(Z8_ENROLL_HOST_TEST)
extern Z8EnrollSharedBlock z8_enroll_shared_host_block;
static inline volatile Z8EnrollSharedBlock *z8_enroll_shared_state(void) {
    return &z8_enroll_shared_host_block;
}
#else
static inline volatile Z8EnrollSharedBlock *z8_enroll_shared_state(void) {
    return (volatile Z8EnrollSharedBlock *)(uintptr_t)Z8_ENROLL_SHARED_VA;
}
#endif

/* ============================================================================
 * 4. Public APIs (Pure Integer, 0 FP, 0 SIMD, 0 .data/.bss)
 * ============================================================================ */

/* Cross-CPU shared block helpers (implemented in z8_enroll_hud_card.c -> .enroll_ux bank) */
Z8EnrollSharedBlock *z8_enroll_shared_ensure_init(void);
void                 z8_enroll_shared_reset_dormant(void);
void                 z8_enroll_shared_post_voice(uint32_t clip_id);
void                 z8_enroll_shared_publish_hud(void);

/* Ultra-thin live_ui.c 384x96 scene compose / heap-release bridge (bare-metal ARM64 only) */
int  z8_enroll_hud_compose_scene_img(uint32_t status, uint32_t rot_mode,
                                     uint8_t **out_scene_data, uint32_t *out_scene_cap,
                                     uint32_t *out_scene_bytes);
void z8_enroll_hud_release_heap_buf(void);

/* Pure-integer 5-point head-pose & quality evaluator */
uint32_t z8_enroll_target_pose_for_step(uint32_t step_idx, uint32_t total_steps, int is_add_angle);
uint32_t z8_enroll_target_pose_for_step_signed(uint32_t step_idx, uint32_t total_steps,
                                               int is_add_angle, int first_side_sign);
void     z8_enroll_eval_pose_and_quality(const Z8EnrollFrameInput *in,
                                         uint32_t target_pose,
                                         int prev_pose_matched,
                                         int32_t min_face_px,
                                         uint32_t min_sharpness,
                                         Z8EnrollPoseEval *out);

/* Multi-angle UX state machine */
void z8_enroll_ux_init(Z8EnrollUxCtx *ctx);
void z8_enroll_ux_begin(Z8EnrollUxCtx *ctx, int32_t target_person_slot,
                        uint32_t total_steps, int auto_capture_on,
                        int models_ready, uint64_t now_us,
                        uint32_t *out_voice_clip);
void z8_enroll_ux_feed_keys(Z8EnrollUxCtx *ctx, const Z8EnrollKeyEvents *ev);
void z8_enroll_ux_fill_eval_ctx(const Z8EnrollUxCtx *ctx, Z8EnrollFrameInput *in);
void z8_enroll_ux_set_step_pose(Z8EnrollUxCtx *ctx, int32_t yaw_q8, int32_t pitch_q8);
void z8_enroll_ux_step(Z8EnrollUxCtx *ctx,
                       const Z8EnrollFrameInput *frame_in,
                       int models_loading,
                       int models_ready,
                       uint64_t now_us,
                       Z8EnrollUxStepOut *out);
void z8_enroll_ux_on_capture_progress(Z8EnrollUxCtx *ctx, uint32_t samples_taken);
void z8_enroll_ux_on_capture_done(Z8EnrollUxCtx *ctx, int ok, uint64_t now_us);
void z8_enroll_ux_on_capture_fail(Z8EnrollUxCtx *ctx, uint32_t err_code, uint8_t coach_code,
                                  uint64_t now_us, uint32_t *out_voice_clip);
void z8_enroll_ux_on_step_committed(Z8EnrollUxCtx *ctx, uint64_t now_us, uint32_t *out_voice_clip);
void z8_enroll_ux_on_duplicate(Z8EnrollUxCtx *ctx, int32_t dup_person, int32_t dup_sim_q15,
                               uint64_t now_us, uint32_t *out_voice_clip);
void z8_enroll_ux_on_save_done(Z8EnrollUxCtx *ctx, int ok, uint64_t now_us, uint32_t *out_voice_clip);
void z8_enroll_ux_on_error(Z8EnrollUxCtx *ctx, uint32_t err_code, uint64_t now_us);
void z8_enroll_ux_make_hud_view(const Z8EnrollUxCtx *ctx, Z8EnrollHudView *out_view);

/* OK physical-release + 400 ms anti-leak key filter (fixes Post-4/4 Bug #1!) */
void z8_enroll_key_filter_init(Z8EnrollKeyFilter *kf);
void z8_enroll_key_filter(Z8EnrollKeyFilter *kf,
                          uint32_t ux_phase,
                          uint32_t steps_done,
                          int in_photo_lv,
                          const uint8_t *raw_body,
                          uint32_t *decoded_words,
                          uint64_t now_us,
                          Z8EnrollKeyEvents *out_ev);

/* 384x96 RGBA8 translucent Chinese guidance card renderer (supports 0/90/270 deg rotation) */
void     z8_enroll_hud_render_rgba(const Z8EnrollHudView *view, uint32_t rot_mode, uint8_t *rgba_out);

/* Font & prompt audit helpers (verify 0 missing glyphs in unit tests!) */
uint32_t z8_enroll_hud_count_missing_glyphs(const char *utf8_str);
uint32_t z8_enroll_hud_measure_utf8_px(const char *utf8_str, int32_t tracking_delta);
const char *z8_enroll_hud_title_utf8(const Z8EnrollHudView *view);
const char *z8_enroll_hud_coach_utf8(uint32_t coach_code);

#ifdef __cplusplus
}
#endif

#endif /* Z8_ENROLL_HUD_CARD_H */
