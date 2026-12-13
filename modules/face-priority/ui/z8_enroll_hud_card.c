/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1)
 * 384x96 Multi-Angle Chinese LiveView Enrollment Guidance Card Renderer,
 * Pure-Integer 5-Point Head-Pose & Quality Evaluator, Auto-Capture UX FSM,
 * and OK Physical-Release + 400 ms Anti-Leak Key Filter.
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align -Oz):
 *   - 0 writable .data / .bss globals in ROM.
 *   - 0 FP instructions, 0 SIMD / Q-spills, 0 ARMv8.2+ instructions.
 */
#include "z8_enroll_hud_card.h"
#include "z8_enroll_font20.h"
#include "z8_voice_prompt.h"
#include "z8_face_vault.h"
#include <string.h>

/* Guarded r126 9-clip voice IDs (aligned with z8_voice_prompt.h) */
#ifndef Z8_VOICE_CLIP_STEP1_OK
#define Z8_VOICE_CLIP_STEP1_OK     1u
#endif
#ifndef Z8_VOICE_CLIP_STEP2_OK
#define Z8_VOICE_CLIP_STEP2_OK     2u
#endif
#ifndef Z8_VOICE_CLIP_SWITCH_AF
#define Z8_VOICE_CLIP_SWITCH_AF    4u
#endif
#ifndef Z8_VOICE_CLIP_WRONG_PERSON
#define Z8_VOICE_CLIP_WRONG_PERSON 7u
#endif
#ifndef Z8_VOICE_CLIP_ADD_SIDE
#define Z8_VOICE_CLIP_ADD_SIDE     8u
#endif

/* Route new/grown pose & UX helpers into .enroll_ux.r111.pose (9,284 B free;
 * leaves .hil_ctrl headroom for font_tbl/geom/worker and frees >2.7 KiB in .enroll_ux!). */
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && \
    !defined(Z8_ENROLL_HOST_TEST) && !defined(Z8_VOICE_HOST_TEST)
#define ENROLL_R124_POSE_SECTION __attribute__((section(".enroll_ux.r111.pose"), noinline))
#else
#define ENROLL_R124_POSE_SECTION
#endif

/* Route large UX FSM updates into .pbf462 (-> .birdnp_v2 bank) or .af_r113.r116.text (-> .af_r113 bank). */
#if defined(__aarch64__) && defined(__ELF__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && !defined(Z8_VOICE_HOST_TEST)
#define ENROLL_PBF462_SECTION __attribute__((section(".r463_ext"), minsize, noinline))
#define ENROLL_AIEXT_SECTION  __attribute__((section(".r463_ext"), minsize, noinline))
#else
#define ENROLL_PBF462_SECTION
#define ENROLL_AIEXT_SECTION
#endif

/* ============================================================================
 * 1. Pure-Integer 5-Point Head-Pose & Quality Evaluator (Eye-Axis Projected!)
 * ============================================================================ */

static inline int32_t i32_abs(int32_t v) {
    return (v < 0) ? -v : v;
}

ENROLL_R124_POSE_SECTION static uint32_t isqrt_u64(uint64_t x) {
    uint64_t res = 0u;
    uint64_t bit = UINT64_C(1) << 62u;
    while (bit > x) bit >>= 2u;
    while (bit != 0u) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1u) + bit;
        } else {
            res >>= 1u;
        }
        bit >>= 2u;
    }
    return (uint32_t)res;
}

/* Key state and a previously latched blue box cannot grant focus.
 * Explicit manual capture without AF is allowed only with fresh eye evidence. */
ENROLL_R124_POSE_SECTION int z8_enroll_capture_focus_ok(
    const Z8EnrollFrameInput *f, int auto_cap, int key_down, uint32_t min_sharp) {
    if (!f || !f->has_sharpness || f->sharpness < min_sharp ||
        (f->has_hw_quality && f->hw_unstable)) return 0;
    if (f->has_af_focus && f->af_in_focus) return 1;
    return !auto_cap && !key_down && f->has_landmarks && f->has_vis_quality &&
           !f->vis_occluded && f->eye_std_min >= Z8_OCCL_EYE_STD_MIN &&
           f->flip_err_q8 <= Z8_OCCL_FLIP_FRONT_MAX_Q8 && f->sharpness >= 2u * min_sharp;
}
/* Raw ROI coordinates from fp_enroll_run_land5_vis, including portrait
 * rotation. Average clipped edge energy in two 7x7 windows. */
ENROLL_R124_POSE_SECTION uint8_t z8_enroll_eye_detail(
    const uint8_t *y, uint32_t w, uint32_t h, const int32_t *lm) {
    if (!y || !lm || w < 9u || h < 9u || w > 4096u || h > 4096u) return 0u;
    uint32_t detail[2];
    for (uint32_t eye=0u; eye<2u; ++eye) {
        int32_t cx=lm[2u*eye]/256, cy=lm[2u*eye+1u]/256;
        if (cx<4 || cy<4 || cx>=(int32_t)w-4 || cy>=(int32_t)h-4) return 0u;
        uint32_t sum=0;
        for (int32_t j=cy-3; j<=cy+3; ++j) {
            for (int32_t i=cx-3; i<=cx+3; ++i) {
                uint32_t k=(uint32_t)j*w+(uint32_t)i;
                int32_t dx=(int32_t)y[k+1]-y[k-1];
                int32_t dy=(int32_t)y[k+w]-y[k-w];
                uint32_t g=(uint32_t)((dx<0?-dx:dx)+(dy<0?-dy:dy));
                sum += g>96u ? 96u : g;
            }
        }
        detail[eye] = sum / 49u;
    }
    uint32_t lo = detail[0]<detail[1] ? detail[0] : detail[1];
    return (uint8_t)((detail[0]+detail[1]+2u*lo)/4u);
}
ENROLL_R124_POSE_SECTION int z8_enroll_prefer_frame(
    uint32_t sharp, uint8_t eye, int focused,
    uint32_t prior_sharp, uint8_t prior_eye, int prior_focused) {
    if (!prior_sharp || focused != prior_focused) return !prior_sharp || focused;
    /* For comparable Laplacian scores prefer visible eye detail. Gradient
     * energy is not a substitute for the hardware AF signal. */
    return (sharp + (eye < 32u ? eye : 32u)) >
           (prior_sharp + (prior_eye < 32u ? prior_eye : 32u));
}

ENROLL_R124_POSE_SECTION uint32_t z8_enroll_target_pose_for_step_signed(
    uint32_t step_idx,
    uint32_t total_steps,
    int      is_add_angle,
    int      first_side_sign
) {
    (void)first_side_sign;
    if (is_add_angle) return Z8_POSE_TARGET_ANY;
    if (total_steps >= 2u) {
        if (step_idx <= 2u) return Z8_POSE_TARGET_FRONT;
        if (step_idx == 3u && total_steps >= 4u) return Z8_POSE_TARGET_UP;
        return Z8_POSE_TARGET_ANY;
    }
    /* Single-slot re-shoot from Inspector: slot 0 frontal, slots 1..3 any angle */
    return (step_idx == 0u) ? Z8_POSE_TARGET_FRONT : Z8_POSE_TARGET_ANY;
}

uint32_t z8_enroll_target_pose_for_step(uint32_t step_idx, uint32_t total_steps, int is_add_angle) {
    return z8_enroll_target_pose_for_step_signed(step_idx, total_steps, is_add_angle, 0);
}

ENROLL_R124_POSE_SECTION void z8_enroll_eval_pose_and_quality(const Z8EnrollFrameInput *in,
                                     uint32_t target_pose,
                                     int prev_pose_matched,
                                     int32_t min_face_px,
                                     uint32_t min_sharpness,
                                     Z8EnrollPoseEval *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->pose_class    = Z8_POSE_CLASS_UNKNOWN;
    out->coach_code    = Z8_COACH_NO_FACE;
    out->reject_reason = Z8_ENROLL_ERR_NO_FACE;

    if (!in || in->cand_count == 0u || in->primary_w <= 0 || in->primary_h <= 0) {
        return;
    }

    if (min_face_px < 24) min_face_px = 24;

    int feat_eye_axis    = z8_enroll_r124_feat_bit_on(in->r124_feat_mask, Z8_ENROLL_R124_FEAT_EYE_AXIS);
    int feat_either_side = z8_enroll_r124_feat_bit_on(in->r124_feat_mask, Z8_ENROLL_R124_FEAT_EITHER_SIDE);
    int feat_base_rel    = z8_enroll_r124_feat_bit_on(in->r124_feat_mask, Z8_ENROLL_R124_FEAT_BASE_REL);
    int feat_side_relax  = z8_enroll_r124_feat_bit_on(in->r124_feat_mask, Z8_ENROLL_R124_FEAT_SIDE_RELAX);
    int feat_true_pitch  = z8_enroll_r124_feat_bit_on(in->r124_feat_mask, Z8_ENROLL_R124_FEAT_TRUE_PITCH);

    int side_step = (target_pose == Z8_POSE_TARGET_LEFT ||
                     target_pose == Z8_POSE_TARGET_RIGHT ||
                     target_pose == Z8_POSE_TARGET_SIDE_ANY);
    int micro_candidate = (target_pose == Z8_POSE_TARGET_FRONT && in->has_baseline &&
                           feat_either_side && feat_side_relax && feat_base_rel);
    int allow_side_pose = (side_step || target_pose == Z8_POSE_TARGET_ANY || micro_candidate);

    /* Compute eye-axis projected yaw_q8, pitch_q8, mouth_yaw_q8 & 5-point anatomical topology */
    int lm_ok = 0;
    int topo_bad = 0;
    int over_turned = 0;
    int32_t mouth_yaw_q8 = 0;
    if (in->has_landmarks) {
        int32_t lx  = in->lm_q8[0];
        int32_t ly  = in->lm_q8[1];
        int32_t rx  = in->lm_q8[2];
        int32_t ry  = in->lm_q8[3];
        int32_t nx  = in->lm_q8[4];
        int32_t ny  = in->lm_q8[5];
        int32_t mlx = in->lm_q8[6];
        int32_t mly = in->lm_q8[7];
        int32_t mrx = in->lm_q8[8];
        int32_t mry = in->lm_q8[9];

        int32_t ex = rx - lx;
        int32_t ey = ry - ly;
        int32_t abs_ex = i32_abs(ex);
        int32_t abs_ey = i32_abs(ey);
        int32_t eye_mid_x   = (lx + rx) >> 1;
        int32_t eye_mid_y   = (ly + ry) >> 1;
        int32_t mouth_mid_x = (mlx + mrx) >> 1;
        int32_t mouth_mid_y = (mly + mry) >> 1;
        int has_mouth = (mlx != 0 || mly != 0 || mrx != 0 || mry != 0);

        out->is_portrait_90 = (abs_ey > abs_ex) ? 1u : 0u;

        int32_t eye_dist = 0;
        int32_t yaw = 0, en_v_q8 = 0, em_v_q8 = 0, mw_u_q8 = 0;

        if (feat_eye_axis) {
            int64_t eye_dist_sq = (int64_t)ex * (int64_t)ex + (int64_t)ey * (int64_t)ey;
            eye_dist = (int32_t)isqrt_u64((uint64_t)eye_dist_sq);
            out->eye_dist_q8 = eye_dist;
            if (eye_dist < (4 << 8) || eye_dist_sq <= 0) {
                topo_bad = 1;
            } else {
                int64_t ndx = (int64_t)(nx - eye_mid_x);
                int64_t ndy = (int64_t)(ny - eye_mid_y);
                yaw     = (int32_t)(((ndx * (int64_t)ex + ndy * (int64_t)ey) * 256LL) / eye_dist_sq);
                en_v_q8 = (int32_t)((((-ndx) * (int64_t)ey + ndy * (int64_t)ex) * 256LL) / eye_dist_sq);
                if (has_mouth) {
                    int64_t mdx = (int64_t)(mouth_mid_x - eye_mid_x);
                    int64_t mdy = (int64_t)(mouth_mid_y - eye_mid_y);
                    int64_t mwx = (int64_t)(mrx - mlx);
                    int64_t mwy = (int64_t)(mry - mly);
                    mouth_yaw_q8 = (int32_t)(((mdx * (int64_t)ex + mdy * (int64_t)ey) * 256LL) / eye_dist_sq);
                    em_v_q8      = (int32_t)((((-mdx) * (int64_t)ey + mdy * (int64_t)ex) * 256LL) / eye_dist_sq);
                    mw_u_q8      = (int32_t)(((mwx * (int64_t)ex + mwy * (int64_t)ey) * 256LL) / eye_dist_sq);
                }
            }
        } else {
            /* Legacy r123 horizontal-only ablation path */
            int32_t big = (abs_ex > abs_ey) ? abs_ex : abs_ey;
            int32_t sml = (abs_ex > abs_ey) ? abs_ey : abs_ex;
            eye_dist = big + ((sml * 3) >> 3);
            out->eye_dist_q8 = eye_dist;
            if (eye_dist < (4 << 8) || ex < (2 << 8)) {
                topo_bad = 1;
            } else {
                yaw     = (int32_t)(((int64_t)(nx - eye_mid_x) * 256LL) / (int64_t)eye_dist);
                en_v_q8 = (int32_t)(((int64_t)(ny - eye_mid_y) * 256LL) / (int64_t)eye_dist);
                if (has_mouth) {
                    if (abs_ey * 100 > ex * 47 || (mouth_mid_y - eye_mid_y) <= (2 << 8) || (mrx - mlx) <= (2 << 8)) {
                        topo_bad = 1;
                    } else {
                        mouth_yaw_q8 = (int32_t)(((int64_t)(mouth_mid_x - eye_mid_x) * 256LL) / (int64_t)eye_dist);
                        em_v_q8      = (int32_t)(((int64_t)(mouth_mid_y - eye_mid_y) * 256LL) / (int64_t)eye_dist);
                        mw_u_q8      = (int32_t)(((int64_t)(mrx - mlx) * 256LL) / (int64_t)eye_dist);
                    }
                }
            }
        }

        if (!topo_bad) {
            if (yaw > 1024) yaw = 1024;
            if (yaw < -1024) yaw = -1024;
            int32_t pitch = Z8_POSE_UP_NOMINAL_EN_Q8 - en_v_q8;
            if (pitch > 1024) pitch = 1024;
            if (pitch < -1024) pitch = -1024;
            if (mouth_yaw_q8 > 1024) mouth_yaw_q8 = 1024;
            if (mouth_yaw_q8 < -1024) mouth_yaw_q8 = -1024;
            out->yaw_q8       = yaw;
            out->pitch_q8     = pitch;
            out->mouth_yaw_q8 = mouth_yaw_q8;

            /* 4.63: Compute baseline-relative yaw/pitch BEFORE topology & occlusion checks! */
            int32_t base_y = (feat_base_rel && in->has_baseline) ? (int32_t)in->base_yaw_q8 : 0;
            int32_t base_p = (feat_base_rel && in->has_baseline) ? (int32_t)in->base_pitch_q8 : 0;
            if (base_y > 64) base_y = 64;
            if (base_y < -64) base_y = -64;
            if (base_p > 64) base_p = 64;
            if (base_p < -64) base_p = -64;
            out->rel_yaw_q8   = out->yaw_q8 - base_y;
            out->rel_pitch_q8 = out->pitch_q8 - base_p;

            if (has_mouth) {
                int32_t em_min = feat_eye_axis ? 105 : 115;
                int32_t nv_min = feat_eye_axis ? 25  : 35;
                int32_t nv_max = feat_eye_axis ? 240 : 235;
                int32_t mw_min = feat_eye_axis ? 65  : 70;
                int32_t mw_max = feat_eye_axis ? 450 : 420;
                if (em_v_q8 < em_min || en_v_q8 <= 0 || en_v_q8 >= em_v_q8 || mw_u_q8 < mw_min) {
                    topo_bad = 1;
                } else {
                    int32_t nv_q8 = (int32_t)(((int64_t)en_v_q8 * 256LL) / (int64_t)em_v_q8);
                    if (nv_q8 < nv_min || nv_q8 > nv_max) {
                        topo_bad = 1;
                    } else if (em_v_q8 > 550 || mw_u_q8 > mw_max) {
                        if (allow_side_pose &&
                            (i32_abs(yaw) > Z8_POSE_SIDE_ENTER_Q8 ||
                             i32_abs(out->rel_yaw_q8) > Z8_POSE_SIDE_ENTER_Q8)) over_turned = 1;
                        else topo_bad = 1;
                    }
                }
            }
            if (!topo_bad && !over_turned) {
                int32_t ref_box = (feat_eye_axis && out->is_portrait_90 && in->roi_bh_px >= 16)
                                ? (int32_t)in->roi_bh_px : (int32_t)in->roi_bw_px;
                if (ref_box >= 16) {
                    int32_t iod_bw_q8 = eye_dist / ref_box;
                    if (iod_bw_q8 > 200) {
                        topo_bad = 1;
                    } else if (iod_bw_q8 < 30) {
                        if (allow_side_pose &&
                            (i32_abs(yaw) > Z8_POSE_SIDE_ENTER_Q8 ||
                             i32_abs(out->rel_yaw_q8) > Z8_POSE_SIDE_ENTER_Q8)) over_turned = 1;
                        else topo_bad = 1;
                    }
                }
            }
        }

        if (!topo_bad && !over_turned) {
            lm_ok = 1;
            int32_t ry   = out->rel_yaw_q8;
            int32_t ayaw = i32_abs(ry);
            if (ayaw > Z8_POSE_SIDE_MAX_Q8) {
                out->pose_class = Z8_POSE_CLASS_EXTREME;
            } else if (ayaw <= Z8_POSE_FRONT_ENTER_Q8) {
                out->pose_class = Z8_POSE_CLASS_FRONT;
            } else if (ry <= -Z8_POSE_SIDE_ENTER_Q8) {
                out->pose_class = Z8_POSE_CLASS_LEFT;
            } else if (ry >= Z8_POSE_SIDE_ENTER_Q8) {
                out->pose_class = Z8_POSE_CLASS_RIGHT;
            } else {
                out->pose_class = (ry < 0) ? Z8_POSE_CLASS_LEFT : Z8_POSE_CLASS_RIGHT;
            }
        }
    }

    /* Gate 1: Multi-face selection & AF-Area capability check.
     * In Single-Point/Pinpoint/Dynamic AF (NO_LR), reject multi-face unless user_manual_selected.
     * In Auto/Wide AF, pass directly when Nikon's Eye-AF box is already on a face (af_target_selected). */
    uint32_t eff_faces = ((uint32_t)in->total_face_count > in->cand_count)
                       ? (uint32_t)in->total_face_count : in->cand_count;
    if (eff_faces >= 2u) {
        int no_lr_block      = (in->af_can_lr_select == Z8_AF_SEL_CAP_NO_LR && !in->user_manual_selected);
        int target_confirmed = (in->user_manual_selected != 0u || in->af_target_selected != 0u);
        if (no_lr_block || !target_confirmed) {
            int64_t pri_area = (int64_t)in->primary_w * (int64_t)in->primary_h;
            int64_t sec_area = (int64_t)(in->secondary_area > 0 ? in->secondary_area : 0);
            if (sec_area == 0 || sec_area * 4 >= pri_area) {
                out->coach_code    = no_lr_block ? Z8_COACH_AF_MODE_HINT : Z8_COACH_MULTI_FACE;
                out->reject_reason = Z8_ENROLL_ERR_NO_FACE;
                return;
            }
        }
    }

    /* Gate 2: Minimum face size */
    if (in->primary_w < min_face_px || in->primary_h < min_face_px) {
        out->coach_code    = Z8_COACH_TOO_FAR;
        out->reject_reason = Z8_ENROLL_ERR_TOO_SMALL;
        return;
    }

    /* An optional short turn after the frontal anchor; never require a
     * profile, nor count a second copy of the same turned pose. */
    int micro = target_pose == Z8_POSE_TARGET_FRONT && in->has_baseline &&
                feat_either_side && feat_side_relax && feat_base_rel && lm_ok;
    int32_t turn = i32_abs(out->rel_yaw_q8);
    if (micro && turn > Z8_POSE_FRONT_ENTER_Q8 &&
        !(prev_pose_matched >= 2 && in->has_af_focus && !in->af_in_focus)) {
        if (turn > 56 || !in->has_vis_quality ||
            in->eye_std_near < Z8_OCCL_EYE_STD_MIN || in->flip_err_q8 > Z8_OCCL_FLIP_SIDE_MAX_Q8 ||
            (in->has_hw_quality && (!in->hw_eye_count || !in->hw_eye_align_ok))) {
            out->coach_code = Z8_COACH_TURN_FRONT;
            out->reject_reason = Z8_ENROLL_ERR_POSE;
            return;
        }
        if ((in->first_side_sign < 0 && out->rel_yaw_q8 < 0) ||
            (in->first_side_sign > 0 && out->rel_yaw_q8 > 0)) {
            out->coach_code = Z8_COACH_WRONG_DIR;
            out->reject_reason = Z8_ENROLL_ERR_POSE;
            return;
        }
        target_pose = Z8_POSE_TARGET_SIDE_ANY;
        side_step = 1;
    }
    if (target_pose == Z8_POSE_TARGET_ANY && lm_ok && turn > 96) {
        out->coach_code = Z8_COACH_TURN_FRONT;
        out->reject_reason = Z8_ENROLL_ERR_POSE;
        return;
    }

    /* 4.63: Unified pose-aware near-eye evaluation across side steps AND is_add_angle=1 (TARGET_ANY)! */
    int pose_is_side = (side_step || (lm_ok && i32_abs(out->rel_yaw_q8) >= Z8_POSE_SIDE_ENTER_Q8));
    uint8_t near_eye = (in->eye_std_near > 0u) ? in->eye_std_near : in->eye_std_min;
    uint8_t eff_eye  = pose_is_side ? near_eye : in->eye_std_min;

    /* Gate 3a: Hard Occlusion ONLY (glasses-safe: corroborates hw_occluded against LAND5 visual quality!) */
    if (in->has_hw_quality && in->hw_occluded) {
        uint8_t flip_corrob = (pose_is_side && feat_side_relax) ? 84u : 48u;
        int vis_corroborates = (!in->has_vis_quality ||
                                in->flip_err_q8 > flip_corrob ||
                                eff_eye < 6u ||
                                in->mouth_std_min < 5u);
        if (vis_corroborates) {
            out->coach_code    = Z8_COACH_OCCLUDED;
            out->reject_reason = Z8_ENROLL_ERR_OCCLUDED;
            return;
        }
    }
    if (over_turned) {
        out->pose_class    = Z8_POSE_CLASS_EXTREME;
        out->coach_code    = Z8_COACH_TURN_FRONT;
        out->reject_reason = Z8_ENROLL_ERR_POSE;
        return;
    }
    if (topo_bad) {
        out->coach_code    = Z8_COACH_OCCLUDED;
        out->reject_reason = Z8_ENROLL_ERR_OCCLUDED;
        return;
    }
    if (in->has_vis_quality) {
        if (in->vis_occluded) {
            out->coach_code    = Z8_COACH_OCCLUDED;
            out->reject_reason = Z8_ENROLL_ERR_OCCLUDED;
            return;
        }
        uint8_t mouth_floor = pose_is_side ? (Z8_OCCL_MOUTH_STD_MIN - 1u) : Z8_OCCL_MOUTH_STD_MIN;
        if (eff_eye < Z8_OCCL_EYE_STD_MIN || in->mouth_std_min < mouth_floor) {
            out->coach_code    = Z8_COACH_OCCLUDED;
            out->reject_reason = Z8_ENROLL_ERR_OCCLUDED;
            return;
        }
    }

    /* Gate 3b: Persistent head-turn instability -> WAIT_POSE (skip when sticky-locked prev_pose_matched>=2) */
    if (in->has_hw_quality && in->hw_unstable && prev_pose_matched < 2) {
        out->coach_code    = Z8_COACH_WAIT_POSE;
        out->reject_reason = Z8_ENROLL_ERR_POSE;
        return;
    }

    /* Gate 4: Pose Angle Direction & Pitch Check BEFORE borderline flip_err / hw_eye / sharpness! */
    if (target_pose == Z8_POSE_TARGET_ANY) {
        if (in->has_vis_quality && !lm_ok) {
            out->coach_code    = Z8_COACH_WAIT_POSE;
            out->reject_reason = Z8_ENROLL_ERR_POSE;
            return;
        }
    } else {
        if (!lm_ok) {
            out->coach_code    = Z8_COACH_WAIT_POSE;
            out->reject_reason = Z8_ENROLL_ERR_POSE;
            return;
        }

        int32_t yaw   = out->rel_yaw_q8;
        int32_t ayaw  = i32_abs(yaw);
        int32_t pitch = out->rel_pitch_q8;
        int has_mouth = (in->lm_q8[6] != 0 || in->lm_q8[7] != 0 || in->lm_q8[8] != 0 || in->lm_q8[9] != 0);
        int32_t base_my = (feat_base_rel && in->has_baseline) ? ((int32_t)in->base_yaw_q8 >> 1) : 0;
        int32_t rel_my  = mouth_yaw_q8 - base_my;
        int32_t m_side_tol = feat_side_relax
                           ? (prev_pose_matched ? Z8_POSE_MOUTH_SIDE_EXIT_Q8 : Z8_POSE_MOUTH_SIDE_ENTER_Q8)
                           : (prev_pose_matched ? 20 : 8);
        int matched = 0;

        if (target_pose == Z8_POSE_TARGET_FRONT) {
            int32_t lim  = (prev_pose_matched >= 2) ? Z8_POSE_FRONT_LOCK_EXIT_Q8
                         : prev_pose_matched        ? Z8_POSE_FRONT_EXIT_Q8
                                                    : Z8_POSE_FRONT_ENTER_Q8;
            int32_t mlim = (prev_pose_matched >= 2) ? 108
                         : prev_pose_matched        ? 96
                                                    : Z8_POSE_MOUTH_FRONT_Q8;
            matched = (ayaw <= lim) && (!has_mouth || i32_abs(mouth_yaw_q8) <= mlim);
            if (!matched) {
                out->coach_code    = Z8_COACH_TURN_FRONT;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            }
        } else if (target_pose == Z8_POSE_TARGET_SIDE_ANY) {
            int32_t thr = (prev_pose_matched >= 2) ? Z8_POSE_SIDE_LOCK_EXIT_Q8
                        : prev_pose_matched        ? Z8_POSE_SIDE_EXIT_Q8
                                                   : Z8_POSE_SIDE_ENTER_Q8;
            if (micro) thr = Z8_POSE_FRONT_ENTER_Q8 + 1;
            int mouth_ok = (!has_mouth) ||
                           ((yaw < 0) ? (rel_my <= m_side_tol) : (rel_my >= -m_side_tol));
            if (ayaw > Z8_POSE_SIDE_MAX_Q8) {
                out->coach_code    = Z8_COACH_TURN_FRONT;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            } else if (ayaw >= thr && mouth_ok) {
                matched = 1;
            } else {
                out->coach_code    = Z8_COACH_TURN_SIDE_ANY;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            }
        } else if (target_pose == Z8_POSE_TARGET_LEFT) {
            int32_t thr = (prev_pose_matched >= 2) ? Z8_POSE_SIDE_LOCK_EXIT_Q8
                        : prev_pose_matched        ? Z8_POSE_SIDE_EXIT_Q8
                                                   : Z8_POSE_SIDE_ENTER_Q8;
            int mouth_ok = (!has_mouth) || (rel_my <= m_side_tol);
            if (yaw <= -thr && yaw >= -Z8_POSE_SIDE_MAX_Q8 && mouth_ok) {
                matched = 1;
            } else if (yaw < -Z8_POSE_SIDE_MAX_Q8) {
                out->coach_code    = Z8_COACH_TURN_FRONT;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            } else if (feat_either_side && in->first_side_sign > 0 && yaw >= Z8_POSE_WRONG_DIR_Q8) {
                out->coach_code    = Z8_COACH_WRONG_DIR;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            } else {
                out->coach_code    = (feat_either_side && in->first_side_sign > 0)
                                   ? Z8_COACH_TURN_OTHER_SIDE : Z8_COACH_TURN_LEFT;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            }
        } else if (target_pose == Z8_POSE_TARGET_RIGHT) {
            int32_t thr = (prev_pose_matched >= 2) ? Z8_POSE_SIDE_LOCK_EXIT_Q8
                        : prev_pose_matched        ? Z8_POSE_SIDE_EXIT_Q8
                                                   : Z8_POSE_SIDE_ENTER_Q8;
            int mouth_ok = (!has_mouth) || (rel_my >= -m_side_tol);
            if (yaw >= thr && yaw <= Z8_POSE_SIDE_MAX_Q8 && mouth_ok) {
                matched = 1;
            } else if (yaw > Z8_POSE_SIDE_MAX_Q8) {
                out->coach_code    = Z8_COACH_TURN_FRONT;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            } else if (feat_either_side && in->first_side_sign < 0 && yaw <= -Z8_POSE_WRONG_DIR_Q8) {
                out->coach_code    = Z8_COACH_WRONG_DIR;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            } else {
                out->coach_code    = (feat_either_side && in->first_side_sign < 0)
                                   ? Z8_COACH_TURN_OTHER_SIDE : Z8_COACH_TURN_RIGHT;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            }
        } else if (target_pose == Z8_POSE_TARGET_UP) {
            int32_t lim = (prev_pose_matched >= 2) ? 92 : (prev_pose_matched ? 76 : 64);
            if (feat_true_pitch) {
                int32_t up_thr = (prev_pose_matched >= 2) ? Z8_POSE_UP_LOCK_EXIT_Q8
                               : prev_pose_matched        ? Z8_POSE_UP_EXIT_Q8
                                                          : Z8_POSE_UP_ENTER_Q8;
                if (ayaw > lim) {
                    out->coach_code    = Z8_COACH_TURN_FRONT;
                    out->reject_reason = Z8_ENROLL_ERR_POSE;
                    return;
                }
                if (pitch < up_thr || pitch > Z8_POSE_UP_MAX_Q8) {
                    out->coach_code    = Z8_COACH_TILT_UP;
                    out->reject_reason = Z8_ENROLL_ERR_POSE;
                    return;
                }
                matched = 1;
            } else {
                int32_t leg_lim = (prev_pose_matched >= 2) ? 92 : (prev_pose_matched ? 76 : 60);
                matched = (i32_abs(out->yaw_q8) <= leg_lim);
                if (!matched) {
                    out->coach_code    = Z8_COACH_TILT_UP;
                    out->reject_reason = Z8_ENROLL_ERR_POSE;
                    return;
                }
            }
        }
    }

    out->pose_matched = 1u;

    /* Gate 5: 4.63 3-way split — True Occlusion vs Near-Eye Unclear vs Unreliable Landmarks */
    if (in->has_hw_quality) {
        if (in->hw_eye_count == 0u && (!in->has_vis_quality || eff_eye < 6u)) {
            out->coach_code    = Z8_COACH_NO_EYE;
            out->reject_reason = Z8_ENROLL_ERR_OCCLUDED;
            return;
        }
        if (!pose_is_side && target_pose == Z8_POSE_TARGET_FRONT &&
            lm_ok && !in->hw_eye_align_ok &&
            (!in->has_vis_quality || in->flip_err_q8 > 48u)) {
            out->coach_code    = Z8_COACH_OCCLUDED;
            out->reject_reason = Z8_ENROLL_ERR_OCCLUDED;
            return;
        }
    }
    if (in->has_vis_quality) {
        uint32_t flip_lim = pose_is_side
                          ? (feat_side_relax ? Z8_OCCL_FLIP_SIDE_MAX_Q8 : Z8_OCCL_FLIP_SIDE_LEG_Q8)
                          : Z8_OCCL_FLIP_FRONT_MAX_Q8;
        if (prev_pose_matched >= 2) {
            flip_lim += (pose_is_side && feat_side_relax) ? 16u : 12u;
        }
        if (in->flip_err_q8 > flip_lim) {
            if (pose_is_side && in->vis_occluded == 0u &&
                eff_eye >= 6u && in->mouth_std_min >= 4u) {
                out->quality_ok    = 0u;
                out->all_ready     = 0u;
                out->coach_code    = (i32_abs(out->rel_yaw_q8) > 72)
                                   ? Z8_COACH_TURN_FRONT : Z8_COACH_WAIT_POSE;
                out->reject_reason = Z8_ENROLL_ERR_POSE;
                return;
            }
            out->coach_code    = Z8_COACH_OCCLUDED;
            out->reject_reason = Z8_ENROLL_ERR_OCCLUDED;
            return;
        }
    }
    if (in->has_sharpness && in->sharpness < min_sharpness) {
        out->coach_code    = Z8_COACH_BLURRY;
        out->reject_reason = Z8_ENROLL_ERR_BLUR;
        return;
    }

    /* Gate 6: Target-qualified AF focus check */
    out->pose_matched  = 1u;
    out->quality_ok    = 1u;
    out->reject_reason = Z8_ENROLL_ERR_OK;
    if (in->has_af_focus && !in->af_in_focus) {
        out->all_ready  = 0u;
        out->coach_code = Z8_COACH_NEED_FOCUS;
        return;
    }
    out->all_ready  = 1u;
    out->coach_code = Z8_COACH_READY;
}

/* ============================================================================
 * 2. Multi-Angle UX State Machine (Auto-Capture + Manual Override + Voice Events)
 * ============================================================================ */

void z8_enroll_ux_init(Z8EnrollUxCtx *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->phase             = Z8_UX_IDLE;
    ctx->target_person     = -1;
    ctx->total_steps       = 1u;
    ctx->auto_capture_on   = 1u;
    ctx->allow_case_b_reid = 1u;
    ctx->dup_person        = -1;
    ctx->min_face_px       = Z8_UX_DEFAULT_MIN_FACE_PX;
    ctx->min_sharpness     = Z8_UX_DEFAULT_MIN_SHARP;
    ctx->steady_hold_us    = Z8_UX_STEADY_HOLD_US;
}

void z8_enroll_ux_begin(Z8EnrollUxCtx *ctx, int32_t target_person_slot,
                        uint32_t total_steps, int auto_capture_on,
                        int models_ready, uint64_t now_us,
                        uint32_t *out_voice_clip) {
    if (out_voice_clip) *out_voice_clip = Z8_VOICE_CLIP_NONE;
    if (!ctx) return;

    int32_t  keep_min_px    = ctx->min_face_px > 0 ? ctx->min_face_px : Z8_UX_DEFAULT_MIN_FACE_PX;
    uint32_t keep_min_sharp = ctx->min_sharpness > 0u ? ctx->min_sharpness : Z8_UX_DEFAULT_MIN_SHARP;
    uint64_t keep_hold      = ctx->steady_hold_us > 0u ? ctx->steady_hold_us : Z8_UX_STEADY_HOLD_US;

    memset(ctx, 0, sizeof(*ctx));
    ctx->min_face_px    = keep_min_px;
    ctx->min_sharpness  = keep_min_sharp;
    ctx->steady_hold_us = keep_hold;
    ctx->target_person  = target_person_slot;
    ctx->is_add_angle   = (target_person_slot >= 0) ? 1u : 0u;
    if (total_steps < 1u) total_steps = 1u;
    if (total_steps > 4u) total_steps = 4u;
    ctx->total_steps       = (uint8_t)total_steps;
    ctx->auto_capture_on   = auto_capture_on ? 1u : 0u;
    ctx->dup_person        = -1;
    ctx->allow_case_b_reid   = 0u;
    ctx->last_multi_voice_us = 0u;
    ctx->last_occl_voice_us  = 0u;
    ctx->last_coach_voice_us = 0u;
    ctx->need_focus_since_us = 0u;
    ctx->last_coach_code     = Z8_COACH_NONE;

    if (models_ready) {
        ctx->phase            = Z8_UX_ARMED;
        ctx->coach_code       = Z8_COACH_NO_FACE;
        ctx->disp_coach_code  = Z8_COACH_NO_FACE;
        ctx->disp_since_us    = now_us;
        ctx->front_voice_sent = 1u;
        ctx->step_enter_us    = now_us;
        if (out_voice_clip) {
            *out_voice_clip = ctx->is_add_angle ? Z8_VOICE_CLIP_ADD_SIDE : Z8_VOICE_CLIP_FRONT;
        }
    } else {
        ctx->phase            = Z8_UX_WAIT_MODEL;
        ctx->coach_code       = Z8_COACH_WAIT_MODEL;
        ctx->disp_coach_code  = Z8_COACH_WAIT_MODEL;
        ctx->disp_since_us    = now_us;
        ctx->front_voice_sent = 0u;
        ctx->step_enter_us    = 0u;
    }
}

void z8_enroll_ux_feed_keys(Z8EnrollUxCtx *ctx, const Z8EnrollKeyEvents *ev) {
    if (!ctx || !ev) return;
    if (ev->ok_pressed)   ctx->req_capture = 1u;
    if (ev->disp_pressed) ctx->req_finish  = 1u;
    if (ev->menu_pressed) ctx->req_cancel  = 1u;
}

ENROLL_R124_POSE_SECTION void z8_enroll_ux_fill_eval_ctx(const Z8EnrollUxCtx *ctx, Z8EnrollFrameInput *in) {
    if (!ctx || !in) return;
    if (!in->has_baseline && ctx->has_baseline) {
        in->has_baseline  = 1u;
        in->base_yaw_q8   = ctx->base_yaw_q8;
        in->base_pitch_q8 = ctx->base_pitch_q8;
    }
    if (in->first_side_sign == 0 && ctx->first_side_sign != 0) {
        in->first_side_sign = ctx->first_side_sign;
    }
    if (in->r124_feat_mask == 0u && ctx->r124_feat_mask != 0u) {
        in->r124_feat_mask = ctx->r124_feat_mask;
    }
}

ENROLL_R124_POSE_SECTION void z8_enroll_ux_set_step_pose(Z8EnrollUxCtx *ctx, int32_t yaw_q8, int32_t pitch_q8) {
    if (!ctx) return;
    if (yaw_q8 > 1024) yaw_q8 = 1024;
    if (yaw_q8 < -1024) yaw_q8 = -1024;
    if (pitch_q8 > 1024) pitch_q8 = 1024;
    if (pitch_q8 < -1024) pitch_q8 = -1024;
    ctx->step_cap_yaw_q8   = (int16_t)yaw_q8;
    ctx->step_cap_pitch_q8 = (int16_t)pitch_q8;
    ctx->has_step_pose_ov  = 1u;
}

static uint8_t coach_for_err(uint32_t err_code) {
    if (err_code == Z8_UX_ERR_NO_MODEL)   return Z8_COACH_ERR_NO_MODEL;
    if (err_code == Z8_UX_ERR_FULL)       return Z8_COACH_ERR_FULL;
    if (err_code == Z8_UX_ERR_SAVE)       return Z8_COACH_ERR_SAVE;
    if (err_code == Z8_UX_ERR_VIDEO_MODE) return Z8_COACH_ERR_VIDEO_MODE;
    return Z8_COACH_ERR_EXTRACT;
}

static inline int ux_is_immediate_banner(uint8_t c) {
    return (c == Z8_COACH_NONE || c == Z8_COACH_NO_FACE || c == Z8_COACH_MULTI_FACE ||
            c == Z8_COACH_AF_MODE_HINT || c == Z8_COACH_WRONG_PERSON || c == Z8_COACH_BURST_POSE ||
            (c >= Z8_COACH_CAPTURING && c <= Z8_COACH_ERR_VIDEO_MODE)) ? 1 : 0;
}

static inline int ux_is_framing_or_focus(uint8_t c) {
    return (c == Z8_COACH_NEED_FOCUS || c == Z8_COACH_FOCUSED_HOLD || c == Z8_COACH_READY ||
            c == Z8_COACH_TURN_FRONT || c == Z8_COACH_TURN_LEFT || c == Z8_COACH_TURN_RIGHT ||
            c == Z8_COACH_TURN_SIDE_ANY || c == Z8_COACH_TURN_OTHER_SIDE ||
            c == Z8_COACH_WRONG_DIR || c == Z8_COACH_TILT_UP) ? 1 : 0;
}

static inline int ux_is_transient_alert(uint8_t c) {
    return (c == Z8_COACH_OCCLUDED || c == Z8_COACH_NO_EYE ||
            c == Z8_COACH_WAIT_POSE || c == Z8_COACH_BLURRY || c == Z8_COACH_TOO_FAR) ? 1 : 0;
}

ENROLL_PBF462_SECTION static void ux_reset_voice_streaks(Z8EnrollUxCtx *ctx) {
    ctx->occl_voice_streak   = 0u;
    ctx->occl_voice_since_us = 0u;
    ctx->swaf_voice_streak   = 0u;
    ctx->swaf_voice_since_us = 0u;
}

ENROLL_PBF462_SECTION static void ux_sync_disp_immediate(Z8EnrollUxCtx *ctx, uint8_t code, uint64_t now_us) {
    ctx->coach_code         = code;
    ctx->disp_coach_code    = code;
    ctx->disp_since_us      = now_us;
    ctx->disp_cand_code     = Z8_COACH_NONE;
    ctx->disp_cand_streak   = 0u;
    ctx->disp_cand_since_us = 0u;
}

/* 4.63: Decoupled HUD display hysteresis (.pbf462 -> .birdnp_v2 bank, 0 B .enroll_ux growth!).
 * Never relaxes raw capture gate; smooths only disp_coach_code exported to HUD card. */
ENROLL_PBF462_SECTION static void ux_update_disp_hysteresis(
    Z8EnrollUxCtx *ctx, uint8_t raw_coach, int af_held, uint64_t now_us
) {
    uint8_t cur = ctx->disp_coach_code;
    if (now_us == 0u || ctx->disp_since_us == 0u || cur == Z8_COACH_NONE) {
        ctx->disp_coach_code    = raw_coach;
        ctx->disp_since_us      = now_us;
        ctx->disp_cand_code     = Z8_COACH_NONE;
        ctx->disp_cand_streak   = 0u;
        ctx->disp_cand_since_us = 0u;
        return;
    }
    if (raw_coach == cur) {
        ctx->disp_cand_code     = Z8_COACH_NONE;
        ctx->disp_cand_streak   = 0u;
        ctx->disp_cand_since_us = 0u;
        return;
    }

    /* Determine whether transition is immediate (0 ms) or requires dwell/streak confirmation */
    int immediate = 0;
    uint8_t  min_ticks = 1u;
    uint64_t min_us    = 0u;

    if (ux_is_immediate_banner(raw_coach) || ux_is_immediate_banner(cur)) {
        immediate = 1;
    } else if (raw_coach == Z8_COACH_READY) {
        immediate = 1; /* Reaching READY is always immediate */
    } else if (af_held && cur == Z8_COACH_NEED_FOCUS && raw_coach == Z8_COACH_FOCUSED_HOLD) {
        immediate = 1; /* Active S1 upgrade NEED_FOCUS -> FOCUSED_HOLD is immediate */
    } else if (ux_is_transient_alert(cur) &&
               (raw_coach == Z8_COACH_NEED_FOCUS || raw_coach == Z8_COACH_FOCUSED_HOLD)) {
        immediate = 1; /* Alert recovery to focus state is immediate */
    } else if (af_held && cur == Z8_COACH_READY && raw_coach == Z8_COACH_FOCUSED_HOLD) {
        min_ticks = 1u;
        min_us    = UINT64_C(400000); /* 400 ms hold while S1/AF-ON held */
    } else if (af_held && (cur == Z8_COACH_READY || cur == Z8_COACH_FOCUSED_HOLD) &&
               raw_coach == Z8_COACH_NEED_FOCUS) {
        min_ticks = 1u;
        min_us    = UINT64_C(450000); /* 450 ms hold on focus loss while S1/AF-ON held */
    } else if (!af_held &&
               ((cur == Z8_COACH_NEED_FOCUS && raw_coach == Z8_COACH_FOCUSED_HOLD) ||
                (cur == Z8_COACH_FOCUSED_HOLD && raw_coach == Z8_COACH_NEED_FOCUS))) {
        min_ticks = 4u;
        min_us    = UINT64_C(350000); /* 350 ms + 4 ticks passive AF-C anti-bounce */
    } else if (ux_is_framing_or_focus(cur) && ux_is_transient_alert(raw_coach)) {
        min_ticks = 3u;
        min_us    = UINT64_C(180000); /* 180 ms + 3 ticks transient alert debounce */
    } else {
        immediate = 1;
    }

    if (immediate) {
        ctx->disp_coach_code    = raw_coach;
        ctx->disp_since_us      = now_us;
        ctx->disp_cand_code     = Z8_COACH_NONE;
        ctx->disp_cand_streak   = 0u;
        ctx->disp_cand_since_us = 0u;
        return;
    }

    if (ctx->disp_cand_code != raw_coach) {
        ctx->disp_cand_code     = raw_coach;
        ctx->disp_cand_streak   = 1u;
        ctx->disp_cand_since_us = now_us;
    } else if (ctx->disp_cand_streak < 255u) {
        ctx->disp_cand_streak++;
    }

    uint64_t cand_dt = (now_us >= ctx->disp_cand_since_us) ? (now_us - ctx->disp_cand_since_us) : 0u;
    if (ctx->disp_cand_streak >= min_ticks && cand_dt >= min_us) {
        ctx->disp_coach_code    = raw_coach;
        ctx->disp_since_us      = now_us;
        ctx->disp_cand_code     = Z8_COACH_NONE;
        ctx->disp_cand_streak   = 0u;
        ctx->disp_cand_since_us = 0u;
    }
}

/* 4.63: Multi-frame confirmed voice coaching (.pbf462 -> .birdnp_v2 bank).
 * Removes NO_EYE from OCCLUDED voice; requires sustained streak + dwell before speaking! */
ENROLL_PBF462_SECTION static uint32_t ux_eval_voice_confirm(
    Z8EnrollUxCtx *ctx, uint8_t raw_coach, uint64_t now_us
) {
    if (raw_coach == Z8_COACH_OCCLUDED) {
        if (ctx->occl_voice_streak == 0u) ctx->occl_voice_since_us = now_us;
        if (ctx->occl_voice_streak < 255u) ctx->occl_voice_streak++;
    } else {
        ctx->occl_voice_streak   = 0u;
        ctx->occl_voice_since_us = 0u;
    }

    if (raw_coach == Z8_COACH_AF_MODE_HINT) {
        if (ctx->swaf_voice_streak == 0u) ctx->swaf_voice_since_us = now_us;
        if (ctx->swaf_voice_streak < 255u) ctx->swaf_voice_streak++;
    } else {
        ctx->swaf_voice_streak   = 0u;
        ctx->swaf_voice_since_us = 0u;
    }

    uint32_t want_clip = Z8_VOICE_CLIP_NONE;
    if (raw_coach == Z8_COACH_AF_MODE_HINT) {
        uint64_t dt = (now_us >= ctx->swaf_voice_since_us) ? (now_us - ctx->swaf_voice_since_us) : 0u;
        if (ctx->swaf_voice_streak >= 4u && dt >= UINT64_C(400000)) {
            want_clip = Z8_VOICE_CLIP_SWITCH_AF;
        }
    } else if (raw_coach == Z8_COACH_OCCLUDED) {
        uint64_t dt = (now_us >= ctx->occl_voice_since_us) ? (now_us - ctx->occl_voice_since_us) : 0u;
        if (ctx->occl_voice_streak >= 6u && dt >= UINT64_C(600000)) {
            want_clip = Z8_VOICE_CLIP_OCCLUDED;
        }
    }

    if (want_clip == Z8_VOICE_CLIP_NONE) return Z8_VOICE_CLIP_NONE;

    int past_intro = (ctx->step_enter_us == 0u ||
                      (now_us >= ctx->step_enter_us &&
                       (now_us - ctx->step_enter_us) >= Z8_UX_INTRO_URGENT_GRACE));
    int past_debounce = (ctx->last_coach_voice_us == 0u ||
                         (now_us >= ctx->last_coach_voice_us &&
                          (now_us - ctx->last_coach_voice_us) >= Z8_UX_MULTI_VOICE_DEBOUNCE));
    if (want_clip == Z8_VOICE_CLIP_OCCLUDED) {
        int past_occl = (ctx->last_occl_voice_us == 0u ||
                         (now_us >= ctx->last_occl_voice_us &&
                          (now_us - ctx->last_occl_voice_us) >= UINT64_C(6000000)));
        if (!past_occl) return Z8_VOICE_CLIP_NONE;
    }
    if (past_intro && past_debounce) {
        ctx->last_coach_voice_us = now_us;
        ctx->last_coach_code     = raw_coach;
        if (want_clip == Z8_VOICE_CLIP_OCCLUDED) ctx->last_occl_voice_us = now_us;
        return want_clip;
    }
    return Z8_VOICE_CLIP_NONE;
}

void z8_enroll_ux_step(Z8EnrollUxCtx *ctx,
                       const Z8EnrollFrameInput *frame_in,
                       int models_loading,
                       int models_ready,
                       uint64_t now_us,
                       Z8EnrollUxStepOut *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->action     = Z8_UX_ACT_NONE;
    out->voice_clip = Z8_VOICE_CLIP_NONE;
    if (!ctx) return;

    /* Consume pending key requests */
    uint8_t req_cap = ctx->req_capture;
    uint8_t req_fin = ctx->req_finish;
    uint8_t req_can = ctx->req_cancel;
    ctx->req_capture = 0u;
    ctx->req_finish  = 0u;
    ctx->req_cancel  = 0u;

    /* IDLE */
    if (ctx->phase == Z8_UX_IDLE) {
        ctx->allow_case_b_reid = 1u;
        out->allow_case_b      = 1u;
        return;
    }

    /* SUCCESS & ERROR timed banners (CRITICAL: SUCCESS immediately enables Case B VIP!) */
    if (ctx->phase == Z8_UX_SUCCESS || ctx->phase == Z8_UX_ERROR) {
        ctx->allow_case_b_reid = (ctx->phase == Z8_UX_SUCCESS) ? 1u : 0u;
        out->allow_case_b      = ctx->allow_case_b_reid;
        if (ctx->phase_until_us == 0u || now_us >= ctx->phase_until_us) {
            ctx->phase             = Z8_UX_IDLE;
            ux_sync_disp_immediate(ctx, Z8_COACH_NONE, now_us);
            ux_reset_voice_streaks(ctx);
            ctx->pose_is_side_hud  = 0u;
            ctx->stability_q8      = 0u;
            ctx->allow_case_b_reid = 1u;
            out->allow_case_b      = 1u;
        }
        return;
    }

    /* DUP_WARN: OK confirms merge, MENU returns to ARMED */
    if (ctx->phase == Z8_UX_DUP_WARN) {
        ux_sync_disp_immediate(ctx, Z8_COACH_DUP_WARN, now_us);
        ctx->allow_case_b_reid = 0u;
        if (req_can) {
            ctx->phase            = Z8_UX_ARMED;
            ctx->dup_person       = -1;
            ctx->steady_start_us  = 0u;
            ctx->stability_q8     = 0u;
            ux_sync_disp_immediate(ctx, Z8_COACH_NO_FACE, now_us);
            ux_reset_voice_streaks(ctx);
            return;
        }
        if (req_cap) {
            out->action = Z8_UX_ACT_CONFIRM_DUP;
            return;
        }
        return;
    }

    /* MENU cancel during WAIT_MODEL / ARMED / STEP_OK */
    if (req_can && (ctx->phase == Z8_UX_WAIT_MODEL || ctx->phase == Z8_UX_ARMED ||
                    ctx->phase == Z8_UX_STEP_OK)) {
        ux_reset_voice_streaks(ctx);
        if (ctx->steps_done > 0u) {
            ctx->phase        = Z8_UX_SAVING;
            ux_sync_disp_immediate(ctx, Z8_COACH_SAVING, now_us);
            ctx->stability_q8 = 255u;
            out->action       = Z8_UX_ACT_FINISH_SAVE;
        } else {
            ctx->phase             = Z8_UX_IDLE;
            ux_sync_disp_immediate(ctx, Z8_COACH_NONE, now_us);
            ctx->pose_is_side_hud  = 0u;
            ctx->stability_q8      = 0u;
            ctx->allow_case_b_reid = 1u;
            out->allow_case_b      = 1u;
            out->action            = Z8_UX_ACT_CANCEL;
        }
        return;
    }

    /* DISP early save after >= 1 captured angle */
    if (req_fin && (ctx->phase == Z8_UX_ARMED || ctx->phase == Z8_UX_STEP_OK) &&
        ctx->steps_done >= 1u) {
        ctx->phase        = Z8_UX_SAVING;
        ux_sync_disp_immediate(ctx, Z8_COACH_SAVING, now_us);
        ux_reset_voice_streaks(ctx);
        ctx->stability_q8 = 255u;
        out->action       = Z8_UX_ACT_FINISH_SAVE;
        return;
    }

    /* WAIT_MODEL: hold cleanly while async AI loader is active instead of false NO_MODEL */
    if (ctx->phase == Z8_UX_WAIT_MODEL) {
        ux_sync_disp_immediate(ctx, Z8_COACH_WAIT_MODEL, now_us);
        ctx->stability_q8 = 0u;
        if (models_ready) {
            ctx->phase               = Z8_UX_ARMED;
            ux_sync_disp_immediate(ctx, Z8_COACH_NO_FACE, now_us);
            ux_reset_voice_streaks(ctx);
            ctx->steady_start_us     = 0u;
            ctx->need_focus_since_us = 0u;
            ctx->last_coach_voice_us = 0u;
            ctx->last_coach_code     = Z8_COACH_NONE;
            ctx->step_enter_us       = now_us;
            if (!ctx->front_voice_sent) {
                ctx->front_voice_sent = 1u;
                out->voice_clip       = ctx->is_add_angle ? Z8_VOICE_CLIP_ADD_SIDE : Z8_VOICE_CLIP_FRONT;
            }
        } else if (!models_loading) {
            z8_enroll_ux_on_error(ctx, Z8_UX_ERR_NO_MODEL, now_us);
        }
        return;
    }

    /* STEP_OK: brief 650 ms visual confirmation before next angle auto-capture unlocks */
    if (ctx->phase == Z8_UX_STEP_OK) {
        ctx->stability_q8 = 255u;
        if (now_us >= ctx->phase_until_us) {
            ctx->phase               = Z8_UX_ARMED;
            ctx->steady_start_us     = 0u;
            ctx->stability_q8        = 0u;
            ctx->last_pose_matched   = 0u;
            ctx->af_lock_until_us    = 0u;
            ctx->ready_hold_until_us = 0u;
            ctx->ready_latched       = 0u;
            ctx->ready_drop_streak   = 0u;
            ctx->multi_active_hud    = 0u;
            ctx->af_key_held_hud     = 0u;
            ctx->pose_is_side_hud    = 0u;
            ux_sync_disp_immediate(ctx, Z8_COACH_NO_FACE, now_us);
            ux_reset_voice_streaks(ctx);
        }
        return;
    }

    /* CAPTURING / EXTRACTING / SAVING: wait for worker callbacks */
    if (ctx->phase == Z8_UX_CAPTURING) {
        ux_sync_disp_immediate(ctx, Z8_COACH_CAPTURING, now_us);
        out->blue_box_ready = 1u;
        return;
    }
    if (ctx->phase == Z8_UX_EXTRACTING) {
        ux_sync_disp_immediate(ctx, Z8_COACH_EXTRACTING, now_us);
        ctx->stability_q8   = 255u;
        out->blue_box_ready = 1u;
        return;
    }
    if (ctx->phase == Z8_UX_SAVING) {
        ux_sync_disp_immediate(ctx, Z8_COACH_SAVING, now_us);
        ctx->stability_q8 = 255u;
        return;
    }

    /* Z8_UX_ARMED: live head-pose & quality coaching + r108 sticky AF/READY blue-box hold! */
    Z8EnrollFrameInput eval_in;
    if (frame_in) {
        eval_in = *frame_in;
    } else {
        memset(&eval_in, 0, sizeof(eval_in));
    }
    ctx->af_key_held_hud = eval_in.af_key_held ? 1u : 0u;

    int has_valid_face = (eval_in.cand_count >= 1u &&
                          eval_in.primary_w >= 24 && eval_in.primary_h >= 24);
    if (!has_valid_face) {
        ctx->af_lock_until_us    = 0u;
        ctx->ready_hold_until_us = 0u;
        ctx->ready_latched       = 0u;
        ctx->ready_drop_streak   = 0u;
        ctx->hw_unstable_streak  = 0u;
    } else {
        /* r124: Tolerate 1-2 frame transient Nikon FaceInd hold during head turn when LAND5 is valid! */
        if (eval_in.has_hw_quality && eval_in.hw_unstable) {
            if (ctx->hw_unstable_streak < 255u) ctx->hw_unstable_streak++;
            if (ctx->hw_unstable_streak <= 2u && eval_in.has_landmarks) {
                eval_in.hw_unstable = 0u;
            }
        } else {
            ctx->hw_unstable_streak = 0u;
        }
        if (eval_in.has_af_focus) {
            /* Sticky AF focus hold (1.8 s grace after S1/AF-ON release while thumb moves to press OK!)
             * r110: Only latch sticky AF grace when sharpness & HW stability confirm real focus! */
            int clean_for_latch = (!eval_in.has_sharpness || eval_in.sharpness >= ctx->min_sharpness) &&
                                  (!eval_in.has_hw_quality || !eval_in.hw_unstable);
            if (eval_in.af_in_focus != 0u) {
                if (clean_for_latch) {
                    ctx->af_lock_until_us = now_us + Z8_UX_AF_LOCK_HOLD_US;
                }
            } else if (!ctx->auto_capture_on && ctx->af_lock_until_us != 0u && now_us <= ctx->af_lock_until_us && clean_for_latch) {
                /* Keep only the manual UI latch, never spoof the hardware sample. */
            } else {
                ctx->af_lock_until_us = 0u;
            }
        }
    }

    z8_enroll_ux_fill_eval_ctx(ctx, &eval_in);
    uint32_t target_pose = z8_enroll_target_pose_for_step_signed(
        ctx->step_idx, ctx->total_steps, (int)ctx->is_add_angle, (int)ctx->first_side_sign
    );
    int pose_hint = (ctx->ready_latched || (ctx->last_pose_matched && eval_in.has_af_focus && eval_in.af_in_focus))
                  ? 2 : (int)ctx->last_pose_matched;
    z8_enroll_eval_pose_and_quality(
        &eval_in, target_pose, pose_hint,
        ctx->min_face_px, ctx->min_sharpness, &out->eval
    );

    /* Clear sticky latches immediately on multi-face / AF-mode-hint / too-far / missing face */
    if (!has_valid_face || out->eval.coach_code == Z8_COACH_MULTI_FACE ||
        out->eval.coach_code == Z8_COACH_AF_MODE_HINT ||
        out->eval.coach_code == Z8_COACH_TOO_FAR) {
        ctx->ready_latched       = 0u;
        ctx->ready_hold_until_us = 0u;
        ctx->ready_drop_streak   = 0u;
        if (out->eval.coach_code == Z8_COACH_MULTI_FACE ||
            out->eval.coach_code == Z8_COACH_AF_MODE_HINT) {
            ctx->af_lock_until_us = 0u;
        }
    } else if (out->eval.all_ready) {
        ctx->ready_latched       = 1u;
        ctx->ready_drop_streak   = 0u;
        ctx->ready_hold_until_us = now_us + Z8_UX_READY_HOLD_US;
    } else if (ctx->ready_latched) {
        /* Once locked, absorb micro-wobbles, blinks, 120 Hz glare & 1-2 tick AF-C servo hunts!
         * Manual mode uses 1.5 s grace while thumb moves to OK unless turned away or hard-occluded.
         * AF-C confirm_only tolerates < Z8_UX_READY_DROP_TICKS (3) transient ticks without 1.5 s grace. */
        int severe_wrong_dir = (out->eval.coach_code == Z8_COACH_TURN_FRONT ||
                                out->eval.coach_code == Z8_COACH_TURN_LEFT ||
                                out->eval.coach_code == Z8_COACH_TURN_RIGHT ||
                                out->eval.coach_code == Z8_COACH_TURN_SIDE_ANY ||
                                out->eval.coach_code == Z8_COACH_TURN_OTHER_SIDE ||
                                out->eval.coach_code == Z8_COACH_WRONG_DIR ||
                                out->eval.coach_code == Z8_COACH_TILT_UP);
        int sticky_side = (target_pose == Z8_POSE_TARGET_LEFT ||
                           target_pose == Z8_POSE_TARGET_RIGHT ||
                           target_pose == Z8_POSE_TARGET_SIDE_ANY ||
                           (eval_in.has_landmarks && i32_abs(out->eval.rel_yaw_q8) >= Z8_POSE_SIDE_ENTER_Q8));
        uint8_t sticky_near  = (eval_in.eye_std_near > 0u) ? eval_in.eye_std_near : eval_in.eye_std_min;
        uint8_t sticky_eye   = sticky_side ? sticky_near : eval_in.eye_std_min;
        uint8_t sticky_mouth = sticky_side ? (Z8_OCCL_MOUTH_STD_MIN - 1u) : Z8_OCCL_MOUTH_STD_MIN;
        int severe_hard_occl = (eval_in.vis_occluded != 0u) ||
                               (eval_in.has_vis_quality &&
                                (sticky_eye < Z8_OCCL_EYE_STD_MIN ||
                                 eval_in.mouth_std_min < sticky_mouth));
        int in_ready_grace   = (ctx->ready_hold_until_us != 0u && now_us <= ctx->ready_hold_until_us);
        int hold_manual      = (!ctx->auto_capture_on && !severe_wrong_dir && !severe_hard_occl &&
                                (in_ready_grace || (ctx->ready_drop_streak + 1u) < Z8_UX_READY_DROP_TICKS));
        int hold_confirm     = (ctx->auto_capture_on && eval_in.confirm_only &&
                                !severe_wrong_dir && !severe_hard_occl &&
                                (!eval_in.has_af_focus || eval_in.af_in_focus != 0u) &&
                                (ctx->ready_drop_streak + 1u) < Z8_UX_READY_DROP_TICKS);
        if (hold_manual || hold_confirm) {
            ctx->ready_drop_streak++;
            out->eval.pose_matched = 1u;
            out->eval.quality_ok   = 1u;
            out->eval.all_ready    = 1u;
            out->eval.coach_code   = Z8_COACH_READY;
        } else {
            ctx->ready_latched       = 0u;
            ctx->ready_hold_until_us = 0u;
            ctx->ready_drop_streak   = 0u;
        }
    }

    ctx->last_yaw_q8       = out->eval.yaw_q8;
    ctx->last_pitch_q8     = (int16_t)out->eval.pitch_q8;
    ctx->last_rel_yaw_q8   = (int16_t)out->eval.rel_yaw_q8;
    ctx->last_pose_matched = out->eval.pose_matched;
    ctx->coach_code        = out->eval.coach_code;
    ctx->pose_is_side_hud  = (target_pose == Z8_POSE_TARGET_LEFT ||
                              target_pose == Z8_POSE_TARGET_RIGHT ||
                              target_pose == Z8_POSE_TARGET_SIDE_ANY ||
                              (eval_in.has_landmarks &&
                               i32_abs(out->eval.rel_yaw_q8) >= Z8_POSE_SIDE_ENTER_Q8)) ? 1u : 0u;

    uint32_t eff_faces = ((uint32_t)eval_in.total_face_count > eval_in.cand_count)
                       ? (uint32_t)eval_in.total_face_count : eval_in.cand_count;
    ctx->multi_active_hud = (eff_faces >= 2u && has_valid_face &&
                             out->eval.coach_code != Z8_COACH_MULTI_FACE &&
                             out->eval.coach_code != Z8_COACH_AF_MODE_HINT) ? 1u : 0u;

    /* Manual OK / S2 immediate capture override:
     * Honors user's explicit OK/S2 confirmation on any clean single face (including READY, NEED_FOCUS,
     * sticky-ready, or glasses frames), while STILL rejecting multi-face, hard occlusion, blurry, too-far! */
    if (!has_valid_face && (ctx->steps_done || ctx->is_add_angle)) {
        ctx->coach_code = Z8_COACH_TURN_FRONT;
        ctx->last_pose_matched = 0u;
    }
    if (req_cap && has_valid_face &&
        (!ctx->auto_capture_on || (out->eval.all_ready && (!eval_in.confirm_only || eval_in.steady_ok))) &&
        out->eval.coach_code != Z8_COACH_WRONG_DIR &&
        out->eval.coach_code != Z8_COACH_TURN_FRONT &&
        out->eval.coach_code != Z8_COACH_MULTI_FACE &&
        out->eval.coach_code != Z8_COACH_AF_MODE_HINT &&
        out->eval.coach_code != Z8_COACH_OCCLUDED &&
        out->eval.coach_code != Z8_COACH_NO_EYE &&
        out->eval.coach_code != Z8_COACH_BLURRY &&
        out->eval.coach_code != Z8_COACH_TOO_FAR) {
        ctx->phase               = Z8_UX_CAPTURING;
        ux_sync_disp_immediate(ctx, Z8_COACH_CAPTURING, now_us);
        ux_reset_voice_streaks(ctx);
        ctx->burst_samples       = 0u;
        ctx->stability_q8        = 255u;
        ctx->ready_latched       = 0u;
        ctx->ready_hold_until_us = 0u;
        ctx->ready_drop_streak   = 0u;
        out->blue_box_ready      = 1u;
        out->action              = Z8_UX_ACT_START_CAPTURE;
        return;
    }

    /* Pose, quality & AF focus ALL READY -> Blue focus box + 0.5 s steady-hold / confirm! */
    if (out->eval.all_ready) {
        out->blue_box_ready = 1u;
        ux_reset_voice_streaks(ctx);
        if (ctx->auto_capture_on && eval_in.confirm_only) {
            /* Never queue an early press or fire on a timer in LiveView. */
            if (eval_in.steady_ok) {
                ctx->stability_q8   = 255u;
                out->blue_box_ready = 1u;
                ctx->coach_code     = Z8_COACH_READY;
            } else {
                uint8_t sp = eval_in.steady_progress_q8;
                ctx->stability_q8   = (sp < 16u) ? 16u : (sp > 254u ? 254u : sp);
                out->blue_box_ready = 0u;
                ctx->coach_code     = Z8_COACH_FOCUSED_HOLD;
            }
            out->eval.coach_code = ctx->coach_code;
            ux_update_disp_hysteresis(ctx, ctx->coach_code, eval_in.af_key_held ? 1 : 0, now_us);
            return;
        }
        if (ctx->auto_capture_on) {
            if (ctx->steady_start_us == 0u) {
                ctx->steady_start_us = now_us;
                ctx->stability_q8    = 8u;
            } else {
                uint64_t elapsed = (now_us >= ctx->steady_start_us)
                                 ? (now_us - ctx->steady_start_us) : 0u;
                uint64_t hold = ctx->steady_hold_us ? ctx->steady_hold_us : Z8_UX_STEADY_HOLD_US;
                /* A shorter hold on clean, visible mild turns avoids coaching
                 * past the detector's useful range. Burst checks remain strict. */
                if ((ctx->is_add_angle || ctx->has_baseline) &&
                    i32_abs(out->eval.rel_yaw_q8) > Z8_POSE_FRONT_ENTER_Q8 &&
                    eval_in.has_vis_quality && eval_in.has_landmarks &&
                    eval_in.has_af_focus && eval_in.af_in_focus &&
                    hold == Z8_UX_STEADY_HOLD_US) hold = UINT64_C(240000);
                if (elapsed >= hold) {
                    ctx->phase               = Z8_UX_CAPTURING;
                    ux_sync_disp_immediate(ctx, Z8_COACH_CAPTURING, now_us);
                    ctx->burst_samples       = 0u;
                    ctx->stability_q8        = 255u;
                    ctx->ready_latched       = 0u;
                    ctx->ready_hold_until_us = 0u;
                    ctx->ready_drop_streak   = 0u;
                    out->action              = Z8_UX_ACT_START_CAPTURE;
                    return;
                }
                uint32_t prog = (uint32_t)((elapsed * UINT64_C(255)) / hold);
                if (prog < 8u) prog = 8u;
                if (prog > 254u) prog = 254u;
                ctx->stability_q8 = (uint8_t)prog;
            }
        } else {
            ctx->stability_q8 = 255u;
        }
        ux_update_disp_hysteresis(ctx, ctx->coach_code, eval_in.af_key_held ? 1 : 0, now_us);
        return;
    }

    ctx->steady_start_us = 0u;
    ctx->stability_q8    = 0u;
    ux_update_disp_hysteresis(ctx, ctx->coach_code, eval_in.af_key_held ? 1 : 0, now_us);

    /* 4.63: Multi-frame confirmed voice coaching (6f/600ms/6s OCCLUDED; 4f/400ms/4s SWITCH_AF).
     * NO_EYE & routine aiming stay silent. */
    out->voice_clip = ux_eval_voice_confirm(ctx, out->eval.coach_code, now_us);
}

void z8_enroll_ux_on_capture_progress(Z8EnrollUxCtx *ctx, uint32_t samples_taken) {
    if (!ctx || ctx->phase != Z8_UX_CAPTURING) return;
    if (samples_taken > 5u) samples_taken = 5u;
    ctx->burst_samples = (uint8_t)samples_taken;
    ctx->stability_q8  = (uint8_t)(samples_taken * 51u);
}

void z8_enroll_ux_on_capture_done(Z8EnrollUxCtx *ctx, int ok, uint64_t now_us) {
    if (!ctx) return;
    ux_reset_voice_streaks(ctx);
    if (ok) {
        ctx->phase        = Z8_UX_EXTRACTING;
        ux_sync_disp_immediate(ctx, Z8_COACH_EXTRACTING, now_us);
        ctx->stability_q8 = 255u;
    } else {
        ctx->phase           = Z8_UX_ARMED;
        ctx->steady_start_us = 0u;
        ctx->stability_q8    = 0u;
        ux_sync_disp_immediate(ctx, Z8_COACH_NO_FACE, now_us);
    }
}

ENROLL_PBF462_SECTION void z8_enroll_ux_on_capture_fail(
    Z8EnrollUxCtx *ctx,
    uint32_t       err_code,
    uint8_t        coach_code,
    uint64_t       now_us,
    uint32_t      *out_voice_clip
) {
    if (out_voice_clip) *out_voice_clip = Z8_VOICE_CLIP_NONE;
    if (!ctx) return;
    ctx->phase               = Z8_UX_ARMED;
    ctx->steady_start_us     = 0u;
    ctx->stability_q8        = 0u;
    ctx->ready_latched       = 0u;
    ctx->ready_hold_until_us = 0u;
    ctx->ready_drop_streak   = 0u;
    ctx->last_err            = (uint8_t)err_code;
    ux_reset_voice_streaks(ctx);
    uint8_t c = Z8_COACH_NO_FACE;
    if (coach_code != Z8_COACH_NONE) {
        c = coach_code;
    } else if (err_code == Z8_ENROLL_ERR_POSE) {
        c = Z8_COACH_BURST_POSE;
    } else if (err_code == Z8_ENROLL_ERR_TOO_SMALL) {
        c = Z8_COACH_TOO_FAR;
    } else if (err_code == Z8_ENROLL_ERR_BLUR) {
        c = Z8_COACH_BLURRY;
    } else if (err_code == Z8_ENROLL_ERR_OCCLUDED) {
        c = Z8_COACH_OCCLUDED;
    } else if (err_code == Z8_ENROLL_ERR_ID_MISMATCH) {
        c = Z8_COACH_WRONG_PERSON;
    }
    ux_sync_disp_immediate(ctx, c, now_us);

    /* 4.63: ONLY true OCCLUDED (never NO_EYE/TOO_FAR/BLURRY) requests OCCLUDED voice! */
    uint32_t vc = Z8_VOICE_CLIP_NONE;
    if (ctx->coach_code == Z8_COACH_OCCLUDED) {
        vc = Z8_VOICE_CLIP_OCCLUDED;
    } else if (ctx->coach_code == Z8_COACH_WRONG_PERSON) {
        vc = Z8_VOICE_CLIP_WRONG_PERSON;
    }
    if (vc != Z8_VOICE_CLIP_NONE && out_voice_clip) {
        ctx->last_coach_voice_us = now_us;
        if (vc == Z8_VOICE_CLIP_OCCLUDED) ctx->last_occl_voice_us = now_us;
        ctx->last_coach_code     = ctx->coach_code;
        *out_voice_clip          = vc;
    }
}

void z8_enroll_ux_on_step_committed(Z8EnrollUxCtx *ctx, uint64_t now_us, uint32_t *out_voice_clip) {
    if (out_voice_clip) *out_voice_clip = Z8_VOICE_CLIP_NONE;
    if (!ctx) return;

    uint8_t finished_step = ctx->step_idx;
    int32_t cap_yaw   = ctx->has_step_pose_ov ? (int32_t)ctx->step_cap_yaw_q8   : ctx->last_yaw_q8;
    int32_t cap_pitch = ctx->has_step_pose_ov ? (int32_t)ctx->step_cap_pitch_q8 : (int32_t)ctx->last_pitch_q8;
    ctx->has_step_pose_ov = 0u;

    /* Latch Step 0 frontal baseline BEFORE advancing step_idx! */
    if (finished_step == 0u && !ctx->is_add_angle) {
        int32_t by = cap_yaw;
        int32_t bp = cap_pitch;
        if (by > 24) by = 24;
        if (by < -24) by = -24;
        if (bp > 64) bp = 64;
        if (bp < -64) bp = -64;
        ctx->base_yaw_q8     = (int16_t)by;
        ctx->base_pitch_q8   = (int16_t)bp;
        ctx->has_baseline    = 1u;
        ctx->first_side_sign = 0;
    }

    if (finished_step == 1u && ctx->has_baseline && !ctx->is_add_angle) {
        int32_t rel = cap_yaw - ctx->base_yaw_q8;
        if (i32_abs(rel) > Z8_POSE_FRONT_ENTER_Q8 && i32_abs(rel) <= 56)
            ctx->first_side_sign = (rel < 0) ? -1 : 1;
    }
    ctx->steps_done++;
    ctx->steady_start_us     = 0u;
    ctx->last_pose_matched   = 0u;
    ctx->af_lock_until_us    = 0u;
    ctx->ready_hold_until_us = 0u;
    ctx->ready_latched       = 0u;
    ctx->ready_drop_streak   = 0u;
    ctx->hw_unstable_streak  = 0u;
    ctx->multi_active_hud    = 0u;
    ctx->pose_is_side_hud    = 0u;
    ux_reset_voice_streaks(ctx);
    ctx->dup_person          = -1;
    ctx->last_err            = Z8_UX_ERR_OK;

    if (ctx->steps_done >= ctx->total_steps) {
        ctx->phase        = Z8_UX_SAVING;
        ux_sync_disp_immediate(ctx, Z8_COACH_SAVING, now_us);
        ctx->stability_q8 = 255u;
        return;
    }

    ctx->step_idx++;
    ctx->phase               = Z8_UX_STEP_OK;
    ctx->phase_until_us      = now_us + Z8_UX_STEP_OK_HOLD_US;
    ctx->step_enter_us       = now_us;
    ctx->last_coach_voice_us = 0u;
    ctx->need_focus_since_us = 0u;
    ctx->last_multi_voice_us = 0u;
    ctx->last_occl_voice_us  = 0u;
    ctx->last_coach_code     = Z8_COACH_NONE;
    ctx->stability_q8        = 255u;

    uint8_t step_c = Z8_COACH_STEP_OK_GENERIC;
    if (ctx->is_add_angle) {
        if (i32_abs(cap_yaw) <= Z8_POSE_FRONT_ENTER_Q8) {
            step_c = Z8_COACH_STEP_OK_FRONT;
        } else {
            step_c = (cap_yaw < 0) ? Z8_COACH_STEP_OK_LEFT : Z8_COACH_STEP_OK_RIGHT;
        }
    } else if (finished_step == 1u && ctx->first_side_sign) {
        step_c = Z8_COACH_STEP_OK_GENERIC;
    } else if (finished_step <= 2u) {
        step_c = Z8_COACH_STEP_OK_FRONT;
        if (out_voice_clip) {
            if (finished_step == 0u)      *out_voice_clip = Z8_VOICE_CLIP_STEP1_OK;
            else if (finished_step == 1u) *out_voice_clip = Z8_VOICE_CLIP_STEP2_OK;
        }
    }
    ux_sync_disp_immediate(ctx, step_c, now_us);
}

void z8_enroll_ux_on_duplicate(Z8EnrollUxCtx *ctx, int32_t dup_person, int32_t dup_sim_q15,
                               uint64_t now_us, uint32_t *out_voice_clip) {
    if (out_voice_clip) *out_voice_clip = Z8_VOICE_CLIP_NONE;
    if (!ctx) return;
    ctx->phase             = Z8_UX_DUP_WARN;
    ctx->dup_person        = dup_person;
    ctx->dup_sim_q15       = dup_sim_q15;
    ux_sync_disp_immediate(ctx, Z8_COACH_DUP_WARN, now_us);
    ux_reset_voice_streaks(ctx);
    ctx->steady_start_us   = 0u;
    ctx->stability_q8      = 0u;
    ctx->allow_case_b_reid = 0u;
    if (out_voice_clip) *out_voice_clip = Z8_VOICE_CLIP_DUP_FACE;
}

void z8_enroll_ux_on_save_done(Z8EnrollUxCtx *ctx, int ok, uint64_t now_us, uint32_t *out_voice_clip) {
    if (out_voice_clip) *out_voice_clip = Z8_VOICE_CLIP_NONE;
    if (!ctx) return;
    if (!ok) {
        z8_enroll_ux_on_error(ctx, Z8_UX_ERR_SAVE, now_us);
        return;
    }
    ctx->phase             = Z8_UX_SUCCESS;
    ux_sync_disp_immediate(ctx, Z8_COACH_DONE, now_us);
    ux_reset_voice_streaks(ctx);
    ctx->stability_q8      = 255u;
    ctx->phase_until_us    = now_us + Z8_UX_TOAST_US;
    /* Fix Post-4/4 Bug #3: immediately allow real Case B VIP recognition on SUCCESS! */
    ctx->allow_case_b_reid = 1u;
    if (out_voice_clip) *out_voice_clip = Z8_VOICE_CLIP_DONE;
}

void z8_enroll_ux_on_error(Z8EnrollUxCtx *ctx, uint32_t err_code, uint64_t now_us) {
    if (!ctx) return;
    ctx->phase             = Z8_UX_ERROR;
    ctx->last_err          = (uint8_t)err_code;
    ux_sync_disp_immediate(ctx, coach_for_err(err_code), now_us);
    ux_reset_voice_streaks(ctx);
    ctx->stability_q8      = 0u;
    ctx->steady_start_us   = 0u;
    ctx->phase_until_us    = now_us + Z8_UX_TOAST_US;
    ctx->allow_case_b_reid = 0u;
}

void z8_enroll_ux_make_hud_view(const Z8EnrollUxCtx *ctx, Z8EnrollHudView *out_view) {
    if (!out_view) return;
    memset(out_view, 0, sizeof(*out_view));
    if (!ctx) return;
    out_view->phase        = (uint8_t)ctx->phase;
    out_view->step_idx     = ctx->step_idx;
    out_view->steps_done   = ctx->steps_done;
    out_view->total_steps  = ctx->total_steps;
    if (ctx->phase == Z8_UX_ARMED && ctx->disp_coach_code != Z8_COACH_NONE &&
        !ux_is_immediate_banner(ctx->coach_code)) {
        out_view->coach_code = ctx->disp_coach_code;
    } else {
        out_view->coach_code = ctx->coach_code;
    }
    out_view->stability_q8 = ctx->stability_q8;
    out_view->is_add_angle   = ctx->is_add_angle;
    out_view->last_err       = ctx->last_err;
    out_view->manual_shutter = ctx->auto_capture_on ? 0u : 1u;
    out_view->_pad[0] = (ctx->phase==Z8_UX_DUP_WARN) ?
        (ctx->dup_person>=0 && ctx->dup_person<8 ? (uint8_t)(1+ctx->dup_person) : 0u) :
        (uint8_t)ctx->first_side_sign;
    out_view->_pad[1]        = ctx->multi_active_hud ? Z8_HUD_FLAG_MULTI_ACTIVE : 0u;
    if (ctx->target_person >= 0 && !ctx->is_add_angle && ctx->step_idx == 0u)
        out_view->_pad[1] |= Z8_HUD_FLAG_RETAKE_FRONT;
    if (ctx->af_key_held_hud)
        out_view->_pad[1] |= Z8_HUD_FLAG_AF_HELD;
    if (ctx->pose_is_side_hud)
        out_view->_pad[1] |= Z8_HUD_FLAG_SIDE_POSE;
}

/* ============================================================================
 * 3. OK Physical-Release + 400 ms Anti-Leak Key Filter (Fixes Post-4/4 Bug #1!)
 * ============================================================================ */

void z8_enroll_key_filter_init(Z8EnrollKeyFilter *kf) {
    if (!kf) return;
    memset(kf, 0, sizeof(*kf));
}

void z8_enroll_key_filter(Z8EnrollKeyFilter *kf,
                          uint32_t ux_phase,
                          uint32_t steps_done,
                          int in_photo_lv,
                          const uint8_t *raw_body,
                          uint32_t *decoded_words,
                          uint64_t now_us,
                          Z8EnrollKeyEvents *out_ev) {
    if (out_ev) memset(out_ev, 0, sizeof(*out_ev));
    if (!kf || !raw_body || !decoded_words) return;

    /* Physical OK / Multi-Selector Center / Sub-C contacts (verified ROM 0x41020B68->0x41020EA4) */
    uint32_t snap_down = ((raw_body[0x2Au] != 0u) ||
                          (raw_body[0x4Au] != 0u) ||
                          ((decoded_words[0] & UINT32_C(0x00008000)) != 0u) ||
                          ((decoded_words[1] & UINT32_C(0x00000001)) != 0u) ||
                          ((decoded_words[2] & UINT32_C(0x00008000)) != 0u)) ? 1u : 0u;
    uint32_t disp_down = ((decoded_words[2] & UINT32_C(0x00100000)) != 0u) ? 1u : 0u;
    uint32_t menu_down = ((raw_body[0x43u] != 0u) ||
                          ((decoded_words[1] & UINT32_C(0x00008002)) != 0u)) ? 1u : 0u;
    /* Hardware-verified Nikon Z8 AF & Shutter MCU bits (sq_engine.c / 0x41020F80):
     *   dw[0] bit 31 (0x80000000) = S1 half-press, bit 30 (0x40000000) = S2 full-press
     *   dw[0] bit 21 (0x00200000) = AF-ON,         bit 20 (0x00100000) = V-AF */
    uint32_t s2_down   = ((decoded_words[0] & UINT32_C(0x40000000)) != 0u) ? 1u : 0u;
    uint32_t af_down   = ((decoded_words[0] & UINT32_C(0x80300000)) != 0u) ? 1u : 0u;
    /* Multi-Selector Left/Right rising edge (NEVER swallowed so Nikon natively switches focused face!) */
    uint32_t lr_down   = ((raw_body[0x22u] != 0u) || (raw_body[0x23u] != 0u) ||
                          ((decoded_words[0] & UINT32_C(0x000000C0)) != 0u)) ? 1u : 0u;
    uint32_t now_ms    = (uint32_t)(now_us / UINT64_C(1000));
    if (now_ms == 0u) now_ms = 1u;

    int in_enroll = (ux_phase != Z8_UX_IDLE);
    int in_cooldown = (kf->ok_cooldown_until_us != 0u && now_us < kf->ok_cooldown_until_us);

    /* Clear expired cooldown */
    if (!in_cooldown && kf->ok_cooldown_until_us != 0u) {
        kf->ok_cooldown_until_us = 0u;
    }

    /* Physical OK release detector: releases latch and starts 400 ms anti-leak cooldown! */
    if (kf->ok_swallow_latched && snap_down == 0u) {
        kf->ok_swallow_latched   = 0u;
        kf->ok_cooldown_until_us = now_us + Z8_UX_OK_COOLDOWN_US;
        in_cooldown              = 1;
    }

    /* Guard path when enrollment is IDLE: ONLY swallow residual latched/cooldown OK or S2! */
    if (!in_enroll) {
        kf->seen_photo_lv  = 0u;
        kf->ok_prev_down   = (uint8_t)snap_down;
        kf->disp_prev_down = (uint8_t)disp_down;
        kf->menu_prev_down = (uint8_t)menu_down;
        kf->s2_prev_down   = (uint8_t)s2_down;
        kf->lr_prev_down   = (uint8_t)lr_down;
        __atomic_store_n(&kf->af_key_held, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&kf->af_key_since_ms, 0u, __ATOMIC_RELEASE);
        if (!s2_down) {
            __atomic_store_n(&kf->s2_swallow_latched, 0u, __ATOMIC_RELEASE);
        } else if (__atomic_load_n(&kf->s2_swallow_latched, __ATOMIC_ACQUIRE) != 0u) {
            decoded_words[0] &= ~UINT32_C(0x40000000); /* Strip lingering MCU S2 bit */
            if (out_ev) out_ev->active_guard = 1u;
        }
        if (kf->ok_swallow_latched || in_cooldown) {
            if (snap_down) {
                decoded_words[0] &= ~UINT32_C(0x00008000);
                decoded_words[1] &= ~UINT32_C(0x00000001);
                decoded_words[2] &= ~UINT32_C(0x00008000);
                kf->ok_swallow_count++;
                if (out_ev) out_ev->swallowed_ok = 1u;
            }
            if (out_ev) out_ev->active_guard = 1u;
        }
        return;
    }

    /* Active enrollment (including SAVING / SUCCESS / ERROR!) */
    if (in_photo_lv) {
        __atomic_store_n(&kf->seen_photo_lv, 1u, __ATOMIC_RELEASE);

        /* Live AF-engagement telemetry (S1 half-press / AF-ON / V-AF) for AF-C yellow eye-box support! */
        if (af_down) {
            if (__atomic_load_n(&kf->af_key_held, __ATOMIC_ACQUIRE) == 0u) {
                __atomic_store_n(&kf->af_key_since_ms, now_ms, __ATOMIC_RELEASE);
                __atomic_store_n(&kf->af_key_held, 1u, __ATOMIC_RELEASE);
            }
        } else {
            __atomic_store_n(&kf->af_key_held, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&kf->af_key_since_ms, 0u, __ATOMIC_RELEASE);
        }

        /* Read S2 full-shutter rising edge BEFORE stripping bit 30 (fixes S2 black-hole swallow!)
         * Keeps S1 half-press (0x80000000) & AF-ON (0x00200000) 100% intact for Nikon AF! */
        uint32_t s2_prev = kf->s2_prev_down;
        kf->s2_prev_down = (uint8_t)s2_down;
        decoded_words[0] &= ~UINT32_C(0x40000000);
        if (s2_down) {
            if (!s2_prev && __atomic_load_n(&kf->s2_swallow_latched, __ATOMIC_ACQUIRE) == 0u) {
                __atomic_store_n(&kf->s2_swallow_latched, 1u, __ATOMIC_RELEASE);
                if (ux_phase == Z8_UX_ARMED || ux_phase == Z8_UX_DUP_WARN ||
                    ux_phase == Z8_UX_WAIT_MODEL) {
                    if (out_ev) out_ev->ok_pressed = 1u;
                }
            }
        } else if (s2_prev) {
            __atomic_store_n(&kf->s2_swallow_latched, 0u, __ATOMIC_RELEASE);
        }

        /* Swallow OK across ALL non-IDLE enrollment phases and latch until physical release! */
        uint32_t ok_prev = kf->ok_prev_down;
        kf->ok_prev_down = (uint8_t)snap_down;
        if (snap_down) {
            kf->ok_swallow_latched = 1u;
            decoded_words[0] &= ~UINT32_C(0x00008000);
            decoded_words[1] &= ~UINT32_C(0x00000001);
            decoded_words[2] &= ~UINT32_C(0x00008000);
            kf->ok_swallow_count++;
            if (out_ev) out_ev->swallowed_ok = 1u;
            if (!ok_prev && (ux_phase == Z8_UX_ARMED || ux_phase == Z8_UX_DUP_WARN ||
                             ux_phase == Z8_UX_WAIT_MODEL)) {
                if (out_ev) out_ev->ok_pressed = 1u;
            }
        } else if (in_cooldown) {
            if (out_ev) out_ev->active_guard = 1u;
        }
        if (kf->ok_swallow_latched && out_ev) {
            out_ev->active_guard = 1u;
        }

        /* Swallow DISP across active/saving/success/error:
         * >= 1 captured step triggers early save; 0 steps exits/cancels cleanly. */
        uint32_t disp_prev = kf->disp_prev_down;
        kf->disp_prev_down = (uint8_t)disp_down;
        if (disp_down) {
            decoded_words[2] &= ~UINT32_C(0x00100000);
            if (out_ev) out_ev->swallowed_disp = 1u;
            if (!disp_prev && (ux_phase == Z8_UX_ARMED || ux_phase == Z8_UX_STEP_OK ||
                               ux_phase == Z8_UX_WAIT_MODEL)) {
                if (steps_done >= 1u) {
                    if (out_ev) out_ev->disp_pressed = 1u;
                } else {
                    if (out_ev) out_ev->menu_pressed = 1u;
                }
            }
        }

        /* MENU rising edge cancels/exits enrollment cleanly */
        uint32_t menu_prev = kf->menu_prev_down;
        kf->menu_prev_down = (uint8_t)menu_down;
        if (menu_down && !menu_prev) {
            if (out_ev) out_ev->menu_pressed = 1u;
        }

        /* Multi-Selector Left/Right rising edge (detected only — NEVER stripped from decoded_words!) */
        uint32_t lr_prev = kf->lr_prev_down;
        kf->lr_prev_down = (uint8_t)lr_down;
        if (lr_down && !lr_prev) {
            if (out_ev) out_ev->lr_pressed = 1u;
        }
    } else if (kf->seen_photo_lv != 0u) {
        /* User exited Photo LiveView (e.g., pressed physical MENU or playback) */
        kf->seen_photo_lv  = 0u;
        kf->ok_prev_down   = 0u;
        kf->disp_prev_down = 0u;
        kf->menu_prev_down = 0u;
        kf->s2_prev_down   = 0u;
        kf->lr_prev_down   = 0u;
        __atomic_store_n(&kf->af_key_held, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&kf->af_key_since_ms, 0u, __ATOMIC_RELEASE);
        if (ux_phase != Z8_UX_SAVING && ux_phase != Z8_UX_SUCCESS && ux_phase != Z8_UX_ERROR) {
            if (out_ev) out_ev->menu_pressed = 1u;
        }
    }
}

/* ============================================================================
 * 4. UTF-8 Chinese Prompt Tables & O(log N) Font20 Lookup
 * ============================================================================ */

const char *z8_enroll_hud_title_utf8(const Z8EnrollHudView *view) {
    if (!view) return "";
    if (view->phase == Z8_UX_WAIT_MODEL) return "等待模型加载...";
    if (view->phase == Z8_UX_SUCCESS)    return "人脸注册完成";
    if (view->phase == Z8_UX_DUP_WARN)   return "检测到已注册人脸";
    if (view->phase == Z8_UX_ERROR)      return "人脸注册失败";
    if (view->is_add_angle)              return "补充侧面/角度";
    if (view->total_steps <= 1u && view->step_idx != 0u) return "补充侧面/角度";
    if (view->_pad[1] & Z8_HUD_FLAG_RETAKE_FRONT) return "重拍正面基准";
    if (view->steps_done == 0u &&
        ((view->_pad[1] & Z8_HUD_FLAG_MULTI_ACTIVE) != 0u ||
         view->coach_code == Z8_COACH_MULTI_FACE)) {
        return "正面注册 · ◀▶换人";
    }
    if (view->steps_done != 0u && view->phase == Z8_UX_ARMED)
        return "正面或微转头";
    return "正面注册";
}

const char *z8_enroll_hud_coach_utf8(uint32_t coach_code) {
    switch (coach_code) {
    case Z8_COACH_NO_FACE:         return "未检测到人脸";
    case Z8_COACH_MULTI_FACE:      return "用◀▶切眼框选择要注册的人";
    case Z8_COACH_TOO_FAR:         return "请靠近一点";
    case Z8_COACH_BLURRY:          return "画面偏模糊·请保持稳定";
    case Z8_COACH_TURN_FRONT:      return "请面向镜头正面";
    case Z8_COACH_TURN_LEFT:
    case Z8_COACH_TURN_RIGHT:
    case Z8_COACH_TURN_SIDE_ANY:
    case Z8_COACH_TURN_OTHER_SIDE: return "请微转侧脸拍摄";
    case Z8_COACH_TILT_UP:         return "请微微抬头";
    case Z8_COACH_READY:           return "✓ 已稳定·按OK或快门拍摄";
    case Z8_COACH_CAPTURING:       return "正在采集最佳清晰帧...";
    case Z8_COACH_EXTRACTING:      return "正在提取双模型特征...";
    case Z8_COACH_STEP_OK_FRONT:   return "✓ 正面采集成功！";
    case Z8_COACH_STEP_OK_LEFT:    return "✓ 左侧面采集成功！";
    case Z8_COACH_STEP_OK_RIGHT:   return "✓ 右侧面采集成功！";
    case Z8_COACH_STEP_OK_GENERIC: return "✓ 样本采集成功！";
    case Z8_COACH_SAVING:          return "✓ 采集完成·正在保存至存储卡...";
    case Z8_COACH_DONE:            return "✓ 采集完成·已保存至存储卡";
    case Z8_COACH_DUP_WARN:        return "已有重复人脸 (OK合并 / MENU取消)";
    case Z8_COACH_WAIT_MODEL:      return "等待相机加载AI模型...";
    case Z8_COACH_ERR_NO_MODEL:    return "卡上缺少人脸模型";
    case Z8_COACH_ERR_FULL:        return "已注册列表已满 (8/8)";
    case Z8_COACH_ERR_SAVE:        return "保存失败·请检查存储卡";
    case Z8_COACH_ERR_EXTRACT:     return "特征提取失败·请重试";
    case Z8_COACH_ERR_VIDEO_MODE:  return "请先切换至照片模式";
    case Z8_COACH_OCCLUDED:        return "未看清人脸·请靠近并保持稳定";
    case Z8_COACH_NO_EYE:          return "未看清眼睛·请正视且勿遮挡";
    case Z8_COACH_WAIT_POSE:       return "正在检测姿态·请保持稳定";
    case Z8_COACH_WRONG_PERSON:    return "与首次不符·请拍摄同一人";
    case Z8_COACH_NEED_FOCUS:      return "角度到位·请半按快门合焦";
    case Z8_COACH_WRONG_DIR:       return "请面向镜头或转向另一侧";
    case Z8_COACH_AF_MODE_HINT:    return "多人·请切自动或宽区域AF";
    case Z8_COACH_BURST_POSE:      return "姿态偏离·请重新对准";
    case Z8_COACH_FOCUSED_HOLD:    return "已合焦·请保持稳定";
    default:                       return "";
    }
}

static uint32_t utf8_next_cp(const char **pp) {
    const uint8_t *s = (const uint8_t *)(*pp);
    uint8_t b0 = s[0];
    if (b0 == 0u) return 0u;
    if ((b0 & 0x80u) == 0u) {
        *pp += 1;
        return (uint32_t)b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) {
        *pp += 2;
        return (((uint32_t)(b0 & 0x1Fu)) << 6u) | (uint32_t)(s[1] & 0x3Fu);
    }
    if ((b0 & 0xF0u) == 0xE0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) {
        *pp += 3;
        return (((uint32_t)(b0 & 0x0Fu)) << 12u) |
               (((uint32_t)(s[1] & 0x3Fu)) << 6u) |
               (uint32_t)(s[2] & 0x3Fu);
    }
    *pp += 1;
    return 0x20u;
}

static const Z8EnrollGlyph20 *font20_find(uint32_t cp) {
    uint32_t lo = 0u;
    uint32_t hi = Z8_ENROLL_FONT20_COUNT;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        uint32_t mcp = (uint32_t)k_z8_enroll_font20_table[mid].codepoint;
        if (mcp == cp) return &k_z8_enroll_font20_table[mid];
        if (mcp < cp) lo = mid + 1u;
        else          hi = mid;
    }
    return (const Z8EnrollGlyph20 *)0;
}

uint32_t z8_enroll_hud_count_missing_glyphs(const char *utf8_str) {
    if (!utf8_str) return 0u;
    uint32_t missing = 0u;
    const char *p = utf8_str;
    while (*p) {
        uint32_t cp = utf8_next_cp(&p);
        if (cp == 0u) break;
        if (!font20_find(cp)) missing++;
    }
    return missing;
}

uint32_t z8_enroll_hud_measure_utf8_px(const char *utf8_str, int32_t tracking_delta) {
    if (!utf8_str) return 0u;
    int32_t w = 0;
    const char *p = utf8_str;
    while (*p) {
        uint32_t cp = utf8_next_cp(&p);
        if (cp == 0u) break;
        const Z8EnrollGlyph20 *g = font20_find(cp);
        int32_t adv = g ? (int32_t)g->advance : 10;
        adv += tracking_delta;
        if (adv < 4) adv = 4;
        w += adv;
    }
    return (w > 0) ? (uint32_t)w : 0u;
}

/* ============================================================================
 * 5. Authentic Nikon Z8 / Z9 Native UI 384x96 RGBA8 Compositor
 *    - Sharp 2px micro-chamfered dark-charcoal technical shell (0 blue tint!)
 *    - Signature 4px inset left-edge vertical Nikon semantic accent bar
 *    - 34x34 dark inset technical square with 4-corner Nikon AF brackets &
 *      monochrome People silhouette / directional chevrons / check / alert
 *    - Top-right crisp 16x6 segmented step blocks + tabular 1/3 counter
 *    - 1px #3A3A3A horizontal technical divider + razor-sharp 3px flush progress bar
 *    - Bottom coaching row + miniature Nikon [OK] / [MENU] keycap badges
 * ============================================================================ */

static inline uint8_t *hud_px_ptr(uint8_t *rgba, uint32_t rot_mode, int32_t x, int32_t y) {
    if (rot_mode == Z8_ENROLL_HUD_ROT_CW90) {
        /* (x, y) in 384x96 -> (dx = H - 1 - y, dy = x) in 96x384 */
        uint32_t dx = (Z8_ENROLL_HUD_H - 1u) - (uint32_t)y;
        uint32_t dy = (uint32_t)x;
        return rgba + (dy * Z8_ENROLL_HUD_H + dx) * 4u;
    }
    if (rot_mode == Z8_ENROLL_HUD_ROT_CCW270) {
        /* (x, y) in 384x96 -> (dx = y, dy = W - 1 - x) in 96x384 */
        uint32_t dx = (uint32_t)y;
        uint32_t dy = (Z8_ENROLL_HUD_W - 1u) - (uint32_t)x;
        return rgba + (dy * Z8_ENROLL_HUD_H + dx) * 4u;
    }
    return rgba + ((uint32_t)y * Z8_ENROLL_HUD_W + (uint32_t)x) * 4u;
}

static inline void hud_set_px(uint8_t *rgba, uint32_t rot_mode, int32_t x, int32_t y,
                              uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || y < 0 || x >= (int32_t)Z8_ENROLL_HUD_W || y >= (int32_t)Z8_ENROLL_HUD_H) return;
    uint8_t *p = hud_px_ptr(rgba, rot_mode, x, y);
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

/* Straight-alpha Porter-Duff SRC_OVER blend (pure integer) */
static void hud_blend_px(uint8_t *rgba, uint32_t rot_mode, int32_t x, int32_t y,
                         uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0u || x < 0 || y < 0 ||
        x >= (int32_t)Z8_ENROLL_HUD_W || y >= (int32_t)Z8_ENROLL_HUD_H) return;
    uint8_t *p = hud_px_ptr(rgba, rot_mode, x, y);
    if (sa == 255u) {
        p[0] = sr; p[1] = sg; p[2] = sb; p[3] = 255u;
        return;
    }
    uint32_t da  = p[3];
    uint32_t inv = 255u - (uint32_t)sa;
    uint32_t out_a = (uint32_t)sa + ((da * inv + 127u) / 255u);
    if (out_a == 0u) return;
    uint32_t nr = ((uint32_t)sr * sa * 255u + (uint32_t)p[0] * da * inv) / (out_a * 255u);
    uint32_t ng = ((uint32_t)sg * sa * 255u + (uint32_t)p[1] * da * inv) / (out_a * 255u);
    uint32_t nb = ((uint32_t)sb * sa * 255u + (uint32_t)p[2] * da * inv) / (out_a * 255u);
    p[0] = (uint8_t)(nr > 255u ? 255u : nr);
    p[1] = (uint8_t)(ng > 255u ? 255u : ng);
    p[2] = (uint8_t)(nb > 255u ? 255u : nb);
    p[3] = (uint8_t)(out_a > 255u ? 255u : out_a);
}

static void hud_fill_rect(uint8_t *rgba, uint32_t rot_mode, int32_t x0, int32_t y0,
                          int32_t w, int32_t h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    for (int32_t y = y0; y < y0 + h; ++y) {
        for (int32_t x = x0; x < x0 + w; ++x) {
            hud_blend_px(rgba, rot_mode, x, y, r, g, b, a);
        }
    }
}

static int hud_is_alert(const Z8EnrollHudView *v) {
    return (v->phase == Z8_UX_ERROR || v->phase == Z8_UX_DUP_WARN ||
            v->coach_code == Z8_COACH_AF_MODE_HINT ||
            v->coach_code == Z8_COACH_OCCLUDED ||
            v->coach_code == Z8_COACH_NO_EYE ||
            v->coach_code == Z8_COACH_WRONG_PERSON ||
            v->coach_code == Z8_COACH_WRONG_DIR ||
            v->coach_code == Z8_COACH_BURST_POSE);
}

uint32_t z8_font20_measure_utf8(const char *s, int32_t tracking_delta) {
    return z8_enroll_hud_measure_utf8_px(s, tracking_delta);
}

static void font20_blend_buf_px(uint8_t *rgba, uint32_t w, uint32_t h,
                                int32_t x, int32_t y,
                                uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0u || x < 0 || y < 0 || x >= (int32_t)w || y >= (int32_t)h) return;
    uint8_t *p = rgba + ((uint32_t)y * w + (uint32_t)x) * 4u;
    if (sa == 255u) {
        p[0] = sr; p[1] = sg; p[2] = sb; p[3] = 255u;
        return;
    }
    uint32_t da = p[3];
    uint32_t inv = 255u - (uint32_t)sa;
    uint32_t out_a = (uint32_t)sa + ((da * inv + 127u) / 255u);
    if (out_a == 0u) return;
    uint32_t nr = ((uint32_t)sr * sa * 255u + (uint32_t)p[0] * da * inv) / (out_a * 255u);
    uint32_t ng = ((uint32_t)sg * sa * 255u + (uint32_t)p[1] * da * inv) / (out_a * 255u);
    uint32_t nb = ((uint32_t)sb * sa * 255u + (uint32_t)p[2] * da * inv) / (out_a * 255u);
    p[0] = (uint8_t)(nr > 255u ? 255u : nr);
    p[1] = (uint8_t)(ng > 255u ? 255u : ng);
    p[2] = (uint8_t)(nb > 255u ? 255u : nb);
    p[3] = (uint8_t)(out_a > 255u ? 255u : out_a);
}

void z8_font20_draw_utf8_buf(uint8_t *rgba, uint32_t w, uint32_t h,
                             int32_t x0, int32_t y0, int32_t max_x,
                             const char *utf8_str, int32_t tracking_delta,
                             uint8_t r, uint8_t g, uint8_t b) {
    if (!rgba || !utf8_str) return;
    static const uint8_t k_lvl_alpha[4] = { 0u, 96u, 185u, 255u };
    int32_t cx = x0;
    const char *p = utf8_str;
    while (*p) {
        uint32_t cp = utf8_next_cp(&p);
        if (cp == 0u) break;
        const Z8EnrollGlyph20 *gl = font20_find(cp);
        if (!gl) { cx += 10; continue; }
        int32_t adv = (int32_t)gl->advance + tracking_delta;
        if (adv < 4) adv = 4;
        if (cx + (int32_t)gl->xoff + (int32_t)gl->bw > max_x) break;
        if (gl->bw > 0u && gl->bh > 0u) {
            const uint8_t *bits = k_z8_enroll_font20_bits + gl->data_off;
            uint32_t idx = 0u;
            for (uint32_t row = 0u; row < (uint32_t)gl->bh; ++row) {
                int32_t py = y0 + (int32_t)gl->yoff + (int32_t)row;
                for (uint32_t col = 0u; col < (uint32_t)gl->bw; ++col, ++idx) {
                    uint32_t lv = (uint32_t)(bits[idx >> 2u] >> ((idx & 3u) * 2u)) & 3u;
                    if (lv == 0u) continue;
                    int32_t px = cx + (int32_t)gl->xoff + (int32_t)col;
                    uint8_t a = k_lvl_alpha[lv];
                    font20_blend_buf_px(rgba, w, h, px, py, r, g, b, a);
                }
            }
        }
        cx += adv;
    }
}

/* Draw crisp 2-bit antialiased UTF-8 text from k_z8_enroll_font20_table */
static void hud_draw_utf8(uint8_t *rgba, uint32_t rot_mode,
                          int32_t x0, int32_t y0, int32_t max_x,
                          const char *utf8_str, int32_t tracking_delta,
                          uint8_t r, uint8_t g, uint8_t b) {
    if (!utf8_str) return;
    static const uint8_t k_lvl_alpha[4] = { 0u, 96u, 185u, 255u };
    int32_t cx = x0;
    const char *p = utf8_str;

    while (*p) {
        uint32_t cp = utf8_next_cp(&p);
        if (cp == 0u) break;
        const Z8EnrollGlyph20 *gl = font20_find(cp);
        if (!gl) {
            cx += 10;
            continue;
        }
        int32_t adv = (int32_t)gl->advance + tracking_delta;
        if (adv < 4) adv = 4;
        if (cx + (int32_t)gl->xoff + (int32_t)gl->bw > max_x) break;

        if (gl->bw > 0u && gl->bh > 0u) {
            const uint8_t *bits = k_z8_enroll_font20_bits + gl->data_off;
            uint32_t idx = 0u;
            for (uint32_t row = 0u; row < (uint32_t)gl->bh; ++row) {
                int32_t py = y0 + (int32_t)gl->yoff + (int32_t)row;
                for (uint32_t col = 0u; col < (uint32_t)gl->bw; ++col, ++idx) {
                    uint32_t lv = (uint32_t)(bits[idx >> 2u] >> ((idx & 3u) * 2u)) & 3u;
                    if (lv == 0u) continue;
                    int32_t px = cx + (int32_t)gl->xoff + (int32_t)col;
                    uint8_t a = k_lvl_alpha[lv];
                    hud_blend_px(rgba, rot_mode, px, py, r, g, b, a);
                }
            }
        }
        cx += adv;
    }
}

void z8_enroll_hud_render_rgba(const Z8EnrollHudView *view, uint32_t rot_mode, uint8_t *rgba_out) {
    if (!rgba_out) return;
    memset(rgba_out, 0, Z8_ENROLL_HUD_BYTES);
    if (!view || view->phase == Z8_UX_IDLE) return;

    const int32_t W = (int32_t)Z8_ENROLL_HUD_W;
    const int32_t H = (int32_t)Z8_ENROLL_HUD_H;
    const uint8_t yellow_r = 251u, yellow_g = 214u, yellow_b = 36u;
    uint8_t coach_r = 238u, coach_g = 238u, coach_b = 238u;
    const int alert = hud_is_alert(view);
    const int show_thumb = (view->phase == Z8_UX_SUCCESS || view->phase == Z8_UX_STEP_OK ||
                            view->phase == Z8_UX_SAVING ||
                            (view->phase == Z8_UX_ARMED && view->steps_done >= 1u &&
                             !view->is_add_angle && !alert));

    if (view->phase == Z8_UX_WAIT_MODEL) {
        coach_r = 190u; coach_g = 190u; coach_b = 190u;
    } else if (alert || view->coach_code == Z8_COACH_READY ||
               view->coach_code == Z8_COACH_FOCUSED_HOLD ||
               view->phase == Z8_UX_SUCCESS || view->phase == Z8_UX_STEP_OK ||
               view->phase == Z8_UX_SAVING || view->phase == Z8_UX_CAPTURING ||
               view->phase == Z8_UX_EXTRACTING) {
        coach_r = yellow_r; coach_g = yellow_g; coach_b = yellow_b;
    }

    /* Flat charcoal rows follow the camera menu; only the four corner pixels stay clear. */
    for (int32_t y = 0; y < H; ++y) {
        const uint8_t bg = (y < 40) ? 43u : 34u;
        const uint8_t alpha = 248u;
        for (int32_t x = 0; x < W; ++x) {
            if ((x == 0 || x == W - 1) && (y == 0 || y == H - 1)) continue;
            hud_set_px(rgba_out, rot_mode, x, y, bg, bg, bg, alpha);
        }
    }
    hud_fill_rect(rgba_out, rot_mode, 0, 39, W, 1, 0u, 0u, 0u, 255u);

    /* Retain the captured face preview; the generic illustration and frame are removed. */
    int32_t title_x = 12;
    unsigned dup=view->phase==Z8_UX_DUP_WARN && view->_pad[0]<=8u ? view->_pad[0] : 0u;
    if (show_thumb || dup) {
        const volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
        unsigned who = dup ? dup-1u : vc->last_cap_person;
        unsigned which = dup ? 0u : vc->last_cap_slot;
        if (vc->magic==Z8_FACE_VAULT_CTRL_MAGIC && (dup || vc->last_cap_valid) &&
            who<Z8_FACE_VAULT_PERSONS && which<Z8_FACE_VAULT_SLOTS && vc->vault_ptr_va) {
            const Z8FaceVault *vault = (const Z8FaceVault *)(uintptr_t)vc->vault_ptr_va;
            const Z8FaceSampleEntry *entry = &vault->entries[who][which];
            if (entry->meta.valid) {
                title_x = 50;
                for (int32_t y = 0; y < 28; ++y) {
                    const uint32_t sy = ((uint32_t)y * Z8_FACE_THUMB_H) / 28u;
                    for (int32_t x = 0; x < 28; ++x) {
                        const uint32_t sx = ((uint32_t)x * Z8_FACE_THUMB_W) / 28u;
                        const uint16_t px = entry->rgb565[sy * Z8_FACE_THUMB_W + sx];
                        const uint8_t r = (uint8_t)((((px >> 11u) & 31u) << 3u) | (((px >> 11u) & 31u) >> 2u));
                        const uint8_t g = (uint8_t)((((px >> 5u) & 63u) << 2u) | (((px >> 5u) & 63u) >> 4u));
                        const uint8_t b = (uint8_t)(((px & 31u) << 3u) | ((px & 31u) >> 2u));
                        hud_set_px(rgba_out, rot_mode, 9 + x, 6 + y, r, g, b, 255u);
                    }
                }
            }
        }
    }

    uint32_t dots = view->total_steps;
    if (dots < 1u) dots = 3u;
    if (dots > 4u) dots = 4u;
    const char *title = z8_enroll_hud_title_utf8(view);
    int32_t title_max_x = W - 14;
    if (dup) {
        char id[3]={'#',(char)('0'+dup),0};
        hud_draw_utf8(rgba_out,rot_mode,W-36,10,W-12,id,0,yellow_r,yellow_g,yellow_b);
        title_max_x=W-42;
    }

    if (view->phase != Z8_UX_WAIT_MODEL && view->phase != Z8_UX_ERROR &&
        view->phase != Z8_UX_DUP_WARN && !view->is_add_angle && dots > 1u) {
        uint32_t shown = (uint32_t)view->step_idx + 1u;
        if (view->phase == Z8_UX_SUCCESS) shown = dots;
        else if (view->phase == Z8_UX_STEP_OK && view->step_idx > 0u) shown = view->step_idx;
        else if (view->phase == Z8_UX_SAVING && view->steps_done > 0u) shown = view->steps_done;
        if (shown > dots) shown = dots;
        if (shown < 1u) shown = 1u;

        char cur_s[2] = { (char)('0' + shown), '\0' };
        char tot_s[3] = { '/', (char)('0' + dots), '\0' };
        const uint32_t w_cur = z8_enroll_hud_measure_utf8_px(cur_s, 0);
        const uint32_t w_tot = z8_enroll_hud_measure_utf8_px(tot_s, 0);
        const int32_t counter_x = W - 14 - (int32_t)(w_cur + w_tot);
        hud_draw_utf8(rgba_out, rot_mode, counter_x, 10, W - 12,
                      cur_s, 0, yellow_r, yellow_g, yellow_b);
        hud_draw_utf8(rgba_out, rot_mode, counter_x + (int32_t)w_cur, 10, W - 12,
                      tot_s, 0, 184u, 184u, 184u);
        title_max_x = counter_x - 8;
    }

    uint32_t title_w = z8_enroll_hud_measure_utf8_px(title, 0);
    const int32_t title_track = ((int32_t)title_w > title_max_x - title_x) ? -1 : 0;
    hud_draw_utf8(rgba_out, rot_mode, title_x, 10, title_max_x,
                  title, title_track, 255u, 255u, 255u);

    /* Stability remains visible as a one-pixel yellow rule, without segmented blocks. */
    hud_fill_rect(rgba_out, rot_mode, 0, 38, W, 1, 0u, 0u, 0u, 255u);
    if (view->stability_q8 > 0u) {
        int32_t progress_w = (int32_t)(((uint32_t)(W - 12) * view->stability_q8 + 127u) / 255u);
        if (progress_w < 1) progress_w = 1;
        if (progress_w > W - 12) progress_w = W - 12;
        hud_fill_rect(rgba_out, rot_mode, 6, 38, progress_w, 1,
                      yellow_r, yellow_g, yellow_b, 255u);
    }

    /* Keep the existing button instruction, rendered as plain text instead of a badge. */
    const char *keycap = (const char *)0;
    const char *coach = z8_enroll_hud_coach_utf8(view->coach_code);
    const uint8_t hflags = z8_enroll_hud_view_flags(view);
    const int af_held = (hflags & Z8_HUD_FLAG_AF_HELD) != 0u;
    const int is_side_hint = ((hflags & Z8_HUD_FLAG_SIDE_POSE) != 0u) || (view->is_add_angle != 0u);
    if (view->phase == Z8_UX_ARMED) {
        if (view->steps_done >= 1u && !view->is_add_angle) {
            keycap = "DISP";
            if (view->coach_code == Z8_COACH_READY) {
                coach = view->manual_shutter ? "✓ 已合焦·OK续拍 / DISP保存"
                                             : "✓ 按OK续拍 · DISP保存";
                keycap = (const char *)0;
            } else if (view->coach_code == Z8_COACH_NEED_FOCUS) {
                if (af_held) {
                    coach = "正在对焦 · DISP保存";
                    keycap = (const char *)0;
                } else {
                    coach = "请半按合焦 · DISP保存";
                    keycap = (const char *)0;
                }
            } else if (view->coach_code == Z8_COACH_NO_EYE && is_side_hint) {
                coach = "单眼未看清·请微转正面";
            }
        } else {
            if (view->coach_code == Z8_COACH_NEED_FOCUS) {
                if (af_held) {
                    coach = "正在对焦·请保持稳定";
                    keycap = "MENU";
                } else if (view->manual_shutter) {
                    coach = "已对准·请半按快门合焦";
                    keycap = "OK";
                } else {
                    keycap = "MENU";
                }
            } else if (view->coach_code == Z8_COACH_NO_EYE && is_side_hint) {
                coach = "单眼未看清·请微转正面";
                keycap = "MENU";
            } else if (view->coach_code == Z8_COACH_READY) {
                if (view->manual_shutter) {
                    coach = "✓ 已合焦·按OK或快门拍摄";
                }
                /* Sentence already names OK. */
            } else {
                keycap = "MENU";
            }
        }
    } else if (view->phase == Z8_UX_WAIT_MODEL || view->phase == Z8_UX_ERROR) {
        keycap = "MENU";
    }

    /* Status is already conveyed by the line and its color. */
    if (coach && (uint8_t)coach[0] == 0xe2u && (uint8_t)coach[1] == 0x9cu && (uint8_t)coach[2] == 0x93u && coach[3] == ' ') coach += 4;
    int32_t coach_max_x = W - 12;
    int32_t key_x = W - 12;
    const int draw_key = keycap != (const char *)0;
    if (draw_key) {
        const uint32_t key_w = z8_enroll_hud_measure_utf8_px(keycap, 0);
        key_x = W - 12 - (int32_t)key_w;
        coach_max_x = key_x - 10;
    }
    int32_t coach_track = 0;
    if ((int32_t)z8_enroll_hud_measure_utf8_px(coach, 0) > coach_max_x - 12) {
        coach_track = -1;
        if ((int32_t)z8_enroll_hud_measure_utf8_px(coach, -1) > coach_max_x - 12) {
            coach_track = -2;
        }
    }
    hud_draw_utf8(rgba_out, rot_mode, 12, 58, coach_max_x,
                  coach, coach_track, coach_r, coach_g, coach_b);
    if (draw_key) {
        hud_draw_utf8(rgba_out, rot_mode, key_x, 58, W - 12,
                      keycap, 0, 204u, 204u, 204u);
    }
}

/* ============================================================================
 * 6. Cross-CPU Shared Enrollment Block & Ultra-Thin live_ui.c Scene Bridge
 * ============================================================================ */

#if defined(V71R7_HOST_TEST) || defined(Z8_FACEPRIO_HOST_TEST) || defined(Z8_ENROLL_HOST_TEST)
Z8EnrollSharedBlock z8_enroll_shared_host_block;
#endif

Z8EnrollSharedBlock *z8_enroll_shared_ensure_init(void) {
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC &&
        sh->version == Z8_ENROLL_SHARED_VERSION) {
        return (Z8EnrollSharedBlock *)(uintptr_t)sh;
    }
    Z8EnrollSharedBlock *p = (Z8EnrollSharedBlock *)(uintptr_t)sh;
    memset(p, 0, sizeof(*p));
    p->version = Z8_ENROLL_SHARED_VERSION;
    p->voice_mode = Z8_VOICE_MODE_VOICE;
    p->voice_req_clip = Z8_VOICE_CLIP_NONE;
    z8_enroll_key_filter_init(&p->key_filter);
    z8_enroll_ux_init(&p->ux);
    __atomic_store_n(&sh->magic, Z8_ENROLL_SHARED_MAGIC, __ATOMIC_RELEASE);
    return p;
}

void z8_enroll_shared_reset_dormant(void) {
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC) {
        sh->ux.phase = Z8_UX_IDLE;
        z8_enroll_hud_release_heap_buf();
    }
    Z8EnrollSharedBlock *p = (Z8EnrollSharedBlock *)(uintptr_t)sh;
    memset(p, 0, sizeof(*p));
}

void z8_enroll_shared_post_voice(uint32_t clip_id) {
    if (clip_id == Z8_VOICE_CLIP_NONE) return;
    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    __atomic_store_n(&sh->voice_req_clip, clip_id, __ATOMIC_RELEASE);
    uint32_t seq = __atomic_load_n(&sh->voice_req_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&sh->voice_req_seq, seq + 1u, __ATOMIC_RELEASE);
}

void z8_enroll_shared_publish_hud(void) {
    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    Z8EnrollHudView nxt;
    z8_enroll_ux_make_hud_view(&sh->ux, &nxt);
    nxt.anim_tick = sh->hud_view.anim_tick;
    if (sh->ux.phase == Z8_UX_WAIT_MODEL) {
        nxt.anim_tick = (uint8_t)(nxt.anim_tick + 1u);
    }
    if (memcmp(&sh->hud_view, &nxt, sizeof(nxt)) != 0) {
        sh->hud_view = nxt;
        uint32_t seq = __atomic_load_n(&sh->hud_dirty_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&sh->hud_dirty_seq, seq + 1u, __ATOMIC_RELEASE);
    }
}

#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
typedef struct {
    uint32_t width, height, stride, format, pixels, reserved;
} Z8HudSceneImage;

_Static_assert(sizeof(Z8HudSceneImage) == 24u, "FxSceneImage header must be 24 B");

ENROLL_AIEXT_SECTION int z8_enroll_hud_compose_scene_img(uint32_t status, uint32_t rot_mode,
                                    uint8_t **out_scene_data, uint32_t *out_scene_cap,
                                    uint32_t *out_scene_bytes) {
    (void)status;
    if (!out_scene_data || !out_scene_cap || !out_scene_bytes) return 0;
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) != Z8_ENROLL_SHARED_MAGIC) return 0;

    Z8EnrollHudView view;
    const volatile uint8_t *sp = (const volatile uint8_t *)&sh->hud_view;
    uint8_t *dp = (uint8_t *)&view;
    for (uint32_t i = 0u; i < sizeof(view); ++i) dp[i] = sp[i];
    if (view.phase == Z8_UX_IDLE) return 0;
    /* 4.63: Zero-lag live AF_HELD flag directly from CPU0 key_filter (beats CPU1 100ms tick!) */
    uint8_t live_af_held = __atomic_load_n(&sh->key_filter.af_key_held, __ATOMIC_ACQUIRE);
    if (live_af_held != 0u) {
        view._pad[1] |= Z8_HUD_FLAG_AF_HELD;
    } else {
        view._pad[1] &= (uint8_t)~Z8_HUD_FLAG_AF_HELD;
    }

    const uint32_t need = (uint32_t)sizeof(Z8HudSceneImage) + Z8_ENROLL_HUD_BYTES;
    uintptr_t buf_va = (uintptr_t)__atomic_load_n(&sh->hud_heap_buf_va, __ATOMIC_ACQUIRE);
    if (buf_va == 0u) {
        void *p = ((void *(*)(uint32_t, uint32_t))(uintptr_t)UINT64_C(0x40D2C408))(need, 0u);
        if (!p) return 0;
        buf_va = (uintptr_t)p;
        __atomic_store_n(&sh->hud_heap_buf_va, (uint64_t)buf_va, __ATOMIC_RELEASE);
    }

    uint8_t *buf = (uint8_t *)buf_va;
    uint32_t iw = (rot_mode == Z8_ENROLL_HUD_ROT_0) ? Z8_ENROLL_HUD_W : Z8_ENROLL_HUD_H;
    uint32_t ih = (rot_mode == Z8_ENROLL_HUD_ROT_0) ? Z8_ENROLL_HUD_H : Z8_ENROLL_HUD_W;
    Z8HudSceneImage im = { iw, ih, iw * 4u, 1u /* FX_SCENE_RGBA8 */, (uint32_t)sizeof(Z8HudSceneImage), 0u };
    memcpy(buf, &im, sizeof(im));
    z8_enroll_hud_render_rgba(&view, rot_mode, buf + sizeof(im));

    *out_scene_data  = buf;
    *out_scene_cap   = need;
    *out_scene_bytes = need;
    return 1;
}

void z8_enroll_hud_release_heap_buf(void) {
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) != Z8_ENROLL_SHARED_MAGIC) return;
    if (__atomic_load_n(&sh->ux.phase, __ATOMIC_ACQUIRE) != Z8_UX_IDLE) return;
    uint64_t va = __atomic_load_n(&sh->hud_heap_buf_va, __ATOMIC_ACQUIRE);
    if (va != 0ULL) {
        __atomic_store_n(&sh->hud_heap_buf_va, 0ULL, __ATOMIC_RELEASE);
        ((void (*)(void *))(uintptr_t)UINT64_C(0x40D2C448))((void *)(uintptr_t)va);
    }
}
#else
int z8_enroll_hud_compose_scene_img(uint32_t status, uint32_t rot_mode,
                                    uint8_t **out_scene_data, uint32_t *out_scene_cap,
                                    uint32_t *out_scene_bytes) {
    (void)status; (void)rot_mode; (void)out_scene_data; (void)out_scene_cap; (void)out_scene_bytes;
    return 0;
}
void z8_enroll_hud_release_heap_buf(void) {}
#endif
