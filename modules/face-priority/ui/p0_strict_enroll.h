/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71r2 — Track C P0 Face Registration & Management UX Prototype
 * Deliverable 2: Strict Single-Face Center Guide & Post-Capture HD Strict Gate
 *
 * Explicitly fixes photo-enroll's n == 0 fallback vulnerability where
 * z8_pbf_finish() allowed det_count == 0 to proceed with a synthetic 3/4 box.
 *
 * Implements BOTH stages in pure scalar C11 (0 FP, 0 SIMD, 0 globals, -mstrict-align):
 *   Stage 1 (p0_guide_tick):
 *     - Centered square = 50% of short edge (even-aligned).
 *     - Strictly requires pass_count == 1 (and in_guide_count == 1) inside guide
 *       with Q8.8 scale [min_scale_q8..max_scale_q8] & center tolerance.
 *     - 3 distinct fresh frames steady -> white -> green; stale detector -> white.
 *     - Default silent: 0 voice prompts, 0 posture HUD, 0 progress bar.
 *   Stage 2 (p0_hd_strict_gate):
 *     - Strictly requires det_count == 1 (n == 0 -> PBF_NOFACE, n >= 2 -> PBF_MULTI_FACE).
 *     - Validates detected face box center & size against guide box.
 *     - Cross-checks LAND5 5-point landmarks against detected face box:
 *         * all 5 points inside expanded det box,
 *         * eye-midpoint & nose-y & mouth-y anatomical consistency,
 *         * inter-eye distance (IOD) vs det-box width ratio,
 *         * sharpness, roll, yaw, mouth-yaw, eye detail/std, flip-err, verify_ok.
 */
#ifndef P0_STRICT_ENROLL_H
#define P0_STRICT_ENROLL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef P0_UX_P0_SEC
#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && !defined(P0_UX_HOST_TEST)
#define P0_UX_P0_SEC   __attribute__((section(".face_ux_p0")))
#define P0_UX_GRID_SEC __attribute__((section(".face_ux_grid")))
#else
#define P0_UX_P0_SEC
#define P0_UX_GRID_SEC
#endif
#endif

/* ============================================================================
 * 1. Error Codes (1:1 Aligned with z8_pbface.h PBF_* + PBF_MULTI_FACE)
 * ============================================================================ */

#ifndef Z8_PBF_HEADER
enum {
    PBF_SOURCE       = 1u,
    PBF_NOFACE       = 2u,
    PBF_QUALITY      = 3u,
    PBF_DUP          = 4u,
    PBF_FULL         = 5u,
    PBF_MODEL        = 6u,
    PBF_SAVE         = 7u,
    PBF_CHANGED      = 8u,
    PBF_BUSY         = 9u,
    PBF_Q_BLUR       = 10u,
    PBF_Q_POSE       = 11u,
    PBF_Q_EYE        = 12u,
    PBF_Q_LM         = 13u,
    PBF_Q_VERIFY     = 14u,
    PBF_Q_SMALL      = 15u,
    PBF_Q_CROP       = 16u
};
#endif

#ifndef PBF_OK
#define PBF_OK                     0u
#endif
#ifndef Z8_PBF_HAS_PHOTO_ENROLL_ERRS
#define PBF_WRONG_VIP              17u
#define PBF_NO_SLOT                18u
#define PBF_UNTRUSTED              19u
#endif
#ifndef PBF_MULTI_FACE
/* New explicit strict-gate error codes (strictly above photo-enroll 1..19) */
#define PBF_MULTI_FACE             20u /* det_count >= 2 in HD guide box */
#define PBF_DUP_CONFLICT           21u /* Single-model disagreement / ambiguity */
#endif

#define P0_VOICE_NONE              0xFFu

/* Detailed gate sub-reasons for diagnostics & unit testing */
typedef enum p0_gate_sub_reason {
    P0_SUB_OK                 = 0u,
    P0_SUB_BAD_ROI            = 1u,
    P0_SUB_ZERO_DET           = 2u, /* n == 0 (never falls back to fake 3/4 box!) */
    P0_SUB_MULTI_DET          = 3u, /* n >= 2 */
    P0_SUB_DET_BOUNDS         = 4u,
    P0_SUB_DET_TOO_SMALL      = 5u,
    P0_SUB_DET_TOO_LARGE      = 6u,
    P0_SUB_DET_OFF_CENTER     = 7u,
    P0_SUB_BLUR               = 8u,
    P0_SUB_LM_MISSING         = 9u,
    P0_SUB_LM_OUTSIDE_BOX     = 10u, /* >= 1 LAND5 point outside expanded det box */
    P0_SUB_LM_ANATOMY         = 11u, /* eye-mid / nose-y / mouth-y order or ratio invalid */
    P0_SUB_LM_IOD_SMALL       = 12u, /* inter-eye distance / det.w below floor */
    P0_SUB_LM_IOD_LARGE       = 13u, /* inter-eye distance / det.w above ceiling */
    P0_SUB_POSE_ROLL          = 14u,
    P0_SUB_POSE_YAW           = 15u,
    P0_SUB_POSE_MOUTH_YAW     = 16u,
    P0_SUB_EYE_DETAIL         = 17u,
    P0_SUB_FLIP_ERR           = 18u,
    P0_SUB_VERIFY_FAIL        = 19u
} P0GateSubReason;

/* ============================================================================
 * 2. Geometry & Stage 1 Live Guide Types (Pure Integer Q8.8)
 * ============================================================================ */

#define P0_GUIDE_MAX_FACES         26u
#define P0_HD_MAX_DETS             8u

typedef struct p0_rect {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
} P0Rect;

typedef struct p0_face_cand {
    int32_t  group_id; /* 0..255 SubjectDb group_id */
    P0Rect   box;      /* Face bbox in viewport coordinates */
    uint8_t  valid;    /* 1 = active detection */
    uint8_t  expired;  /* 1 = stale/expired part -> ignore */
    uint8_t  _pad[2];
} P0FaceCand;

typedef struct p0_guide_frame {
    uint32_t   frame_id;
    uint32_t   view_w;
    uint32_t   view_h;
    uint32_t   face_count;
    P0FaceCand faces[P0_GUIDE_MAX_FACES];
} P0GuideFrame;

typedef struct p0_guide_config {
    uint16_t min_scale_q8;       /* Default 102 (~0.40 of guide side) */
    uint16_t max_scale_q8;       /* Default 248 (~0.97 of guide side) */
    uint16_t center_tol_q8;      /* Default 44  (~0.17 of guide side) */
    uint16_t max_move_q8;        /* Default 16  (~0.0625 of guide side per frame) */
    uint16_t max_size_delta_q8;  /* Default 16  (~0.0625 of guide side per frame) */
    uint16_t box_overlap_pad_q8; /* Default 26  (~0.10 guide expansion for multi-face guard) */
    uint8_t  steady_frames_req;  /* Default 3 distinct fresh frames -> green */
    uint8_t  stale_expire_ticks; /* Default 3 duplicate frame_id ticks -> expire to white */
    uint8_t  silent_by_default;  /* Default 1: no voice prompts, no posture HUD, no progress bar */
    uint8_t  _pad;
} P0GuideConfig;

typedef enum p0_guide_status {
    P0_GUIDE_NO_FACE      = 0u,
    P0_GUIDE_MULTI_IN_BOX = 1u,
    P0_GUIDE_TOO_SMALL    = 2u,
    P0_GUIDE_TOO_LARGE    = 3u,
    P0_GUIDE_OFF_CENTER   = 4u,
    P0_GUIDE_STEADYING    = 5u,
    P0_GUIDE_READY_GREEN  = 6u
} P0GuideStatus;

typedef enum p0_guide_color {
    P0_GUIDE_COLOR_WHITE = 0u,
    P0_GUIDE_COLOR_GREEN = 1u
} P0GuideColor;

typedef struct p0_guide_state {
    uint32_t last_frame_id;
    int32_t  track_gid;
    int32_t  track_cx;
    int32_t  track_cy;
    int32_t  track_size;
    uint8_t  has_frame;
    uint8_t  steady_count;
    uint8_t  stale_ticks;
    uint8_t  is_green;
} P0GuideState;

typedef struct p0_guide_tick_out {
    P0Rect   guide_box;
    uint32_t status;            /* P0GuideStatus */
    uint32_t border_color;      /* P0GuideColor (WHITE or GREEN) */
    uint32_t in_guide_count;    /* Faces overlapping/inside guide box */
    uint32_t pass_count;        /* Faces passing strict scale + center inside guide */
    uint32_t steady_count;      /* 0..steady_frames_req */
    uint32_t voice_clip;        /* P0_VOICE_NONE when silent_by_default == 1 */
    uint8_t  is_green;          /* 1 iff steady_count >= steady_frames_req */
    uint8_t  show_posture_hud;  /* Always 0 when silent_by_default == 1 */
    uint8_t  show_progress_bar; /* Always 0 when silent_by_default == 1 */
    uint8_t  fresh_frame;       /* 1 if frame_id advanced */
} P0GuideTickOut;

/* ============================================================================
 * 3. Stage 2 Post-Capture HD Strict Gate Types
 * ============================================================================ */

typedef struct p0_hd_gate_config {
    uint16_t min_face_px;         /* Default 48 px */
    uint16_t min_det_ratio_q8;    /* Default 80  (~0.31 of guide side) */
    uint16_t max_det_ratio_q8;    /* Default 250 (~0.98 of guide side) */
    uint16_t max_center_off_q8;   /* Default 64  (0.25 of guide side) */
    uint16_t lm_box_expand_q8;    /* Default 38  (0.15 det-box margin for LAND5 check) */
    uint16_t min_iod_ratio_q8;    /* Default 56  (0.22 * det.w) */
    uint16_t max_iod_ratio_q8;    /* Default 180 (0.70 * det.w) */
    uint16_t min_iod_px_q8;       /* Default 16*256 = 4096 in 96px-norm space */
    uint16_t min_sharpness;       /* Default 90 */
    uint16_t max_roll_q8;         /* Default 96 (~20 deg) */
    uint16_t max_yaw_q8;          /* Default 80 (~36 deg moderate side allowed) */
    uint16_t max_mouth_yaw_q8;    /* Default 96 */
    uint8_t  min_eye_detail;      /* Default 6 */
    uint8_t  min_eye_std;         /* Default 4 */
    uint8_t  min_mouth_std;       /* Default 4 */
    uint8_t  max_flip_front_q8;   /* Default 48 */
    uint8_t  max_flip_side_q8;    /* Default 64 (when |yaw_q8| > 36) */
    uint8_t  allow_zero_det_override; /* Default 0 (STRICT ON!): set 1 ONLY if caller explicitly overrides */
    uint8_t  _pad[2];
} P0HdGateConfig;

typedef struct p0_hd_gate_input {
    uint32_t roi_w;
    uint32_t roi_h;
    P0Rect   guide_box;            /* If w==0 || h==0, defaults to (0,0,roi_w,roi_h) */
    uint32_t det_count;            /* Exact HD detector candidate count (0..8) */
    P0Rect   det_boxes[P0_HD_MAX_DETS];
    uint8_t  has_landmarks;        /* 1 if lm_q8[10] from LAND5 is valid */
    uint8_t  eye_detail;
    uint8_t  eye_std_min;
    uint8_t  mouth_std_min;
    uint8_t  flip_err_q8;
    uint8_t  verify_ok;            /* Result of pbf_verify_detailed authenticity check */
    uint16_t sharpness;            /* Integer Laplacian sharpness */
    int32_t  lm_q8[10];            /* [Lx,Ly, Rx,Ry, Nx,Ny, MLx,MLy, MRx,MRy] in ROI Q8 px */
} P0HdGateInput;

typedef struct p0_hd_gate_diag {
    uint32_t fail_code;            /* 0 (PBF_OK) or PBF_* */
    uint8_t  fail_stage;           /* 0..7 */
    uint8_t  sub_reason;           /* P0GateSubReason */
    uint8_t  det_count;
    uint8_t  _pad0;
    uint16_t sharpness;
    uint16_t iod_q8;               /* Inter-eye distance in Q8 ROI px */
    uint16_t iod_ratio_q8;         /* IOD / det.w in Q8 */
    uint16_t det_scale_q8;         /* max(det.w, det.h) / guide.w in Q8 */
    int16_t  det_dx_q8;            /* (det_cx - guide_cx) / guide.w in Q8 */
    int16_t  det_dy_q8;            /* (det_cy - guide_cy) / guide.h in Q8 */
    int16_t  yaw_q8;
    int16_t  roll_q8;
    int16_t  mouth_yaw_q8;
    int16_t  yaw_deg;              /* Exact Z8 scale (yaw_q8 * 115) >> 8 */
    uint16_t em_v_q8;
    uint16_t nv_q8;
    uint16_t mw_u_q8;
    uint8_t  flip_err_q8;
    uint8_t  eye_detail;
    P0Rect   accepted_box;         /* Real det_boxes[0] on PASS; zeroed on FAIL */
} P0HdGateDiag;

/* ============================================================================
 * 4. Public APIs
 * ============================================================================ */

/* Centered square = 50% of short edge, even-aligned for NV12 */
P0_UX_P0_SEC P0Rect   p0_guide_rect(uint32_t view_w, uint32_t view_h);

P0_UX_P0_SEC void     p0_guide_config_default(P0GuideConfig *cfg);
P0_UX_P0_SEC void     p0_guide_init(P0GuideState *st);
P0_UX_P0_SEC void     p0_guide_tick(P0GuideState        *st,
                       const P0GuideConfig *cfg,
                       const P0GuideFrame  *frame,
                       P0GuideTickOut      *out);

P0_UX_P0_SEC void     p0_hd_gate_config_default(P0HdGateConfig *cfg);

/* Stage 1+2 fast pre-check on CPU2 right after z8_pbface_detect() in the HD square:
 * Enforces strict det_count == 1 (rejects n == 0 -> PBF_NOFACE, n >= 2 -> PBF_MULTI_FACE)
 * and box bounds/size/center alignment BEFORE wasting Core 2 DSP time.
 * Optional fallback box is ONLY permitted when cfg->allow_zero_det_override != 0. */
P0_UX_P0_SEC uint32_t p0_hd_strict_box_precheck(uint32_t              roi_w,
                                                uint32_t              roi_h,
                                                uint32_t              det_count,
                                                const P0Rect         *det_boxes,
                                                const P0HdGateConfig *cfg,
                                                P0Rect               *out_box,
                                                uint8_t              *out_sub_reason,
                                                uint8_t              *out_override_used);

/* Returns PBF_OK (0) iff ALL strict single-face, guide alignment, LAND5-vs-box,
 * geometry, pose, texture, flip-equivariance, and authenticity gates pass. */
P0_UX_P0_SEC uint32_t p0_hd_strict_gate(const P0HdGateInput  *in,
                           const P0HdGateConfig *cfg,
                           P0HdGateDiag         *diag);

/* Render crisp Nikon-style center guide square onto an RGBA8888 LiveView frame.
 * Default silent: no posture banner, no progress bar. Draws compact error toast
 * ONLY if fail_toast_err != 0 (e.g. after a rejected capture). */
P0_UX_P0_SEC void     p0_guide_render_overlay_rgba(uint8_t              *rgba,
                                      uint32_t              w,
                                      uint32_t              h,
                                      const P0GuideTickOut *tick,
                                      uint32_t              fail_toast_err);

#ifdef __cplusplus
}
#endif

#endif /* P0_STRICT_ENROLL_H */
