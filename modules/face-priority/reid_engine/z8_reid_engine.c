/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Z8FaceNet-INT8-64 Graph Orchestrator, Scalar Reference & Gallery Matcher
 *
 * Compiles strictly as a PURE SCALAR unit (-mgeneral-regs-only -mstrict-align,
 * 0 FP, 0 SIMD, 0 writable .data/.bss!) so all control/memory/matching logic obeys
 * Nikon Z8 Pure-EL1 Stage 1 static audits while delegating inner tensor math
 * either to z8_reid_neon_kernels.c (ARMv8.0-A Cortex-A53) or future XM6 Core 2.
 */

#include "z8_subject_select_abi.h"
#include "z8_faceprio_abi.h"
#include "z8_reid_types.h"

/* ============================================================================
 * Pure-Scalar Bit-Exact Reference Implementations (Verified 0-diff vs NEON)
 * ============================================================================ */

static inline int32_t ref_sqrdmulh_s32(int32_t a, int32_t b) {
    return (int32_t)(((int64_t)a * (int64_t)b + (1LL << 30)) >> 31);
}

static inline int32_t ref_srshr_s32(int32_t x, uint8_t rshift) {
    if (rshift == 0u) return x;
    return (int32_t)(((int64_t)x + (1LL << (rshift - 1u))) >> rshift);
}

static inline int8_t ref_requant(
    int32_t acc, int32_t bias, int32_t mult_q31, uint8_t rshift, int32_t lo, int32_t hi
) {
    int32_t v = ref_srshr_s32(ref_sqrdmulh_s32(acc + bias, mult_q31), rshift);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (int8_t)v;
}

static uint64_t ref_isqrt64(uint64_t n) {
    if (n == 0ULL) return 0ULL;
    uint64_t x = 1ULL << ((64u - (uint32_t)__builtin_clzll((unsigned long long)n) + 1u) >> 1);
    uint64_t y = (x + n / x) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

static void ref_conv3x3_s2_c4_to_c16(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int8_t *out
) {
    int32_t out_h = in_h >> 1;
    int32_t out_w = in_w >> 1;
    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * 16u;
            for (int32_t oc = 0; oc < 16; ++oc) {
                const int8_t *wf = w + (size_t)oc * 36u;
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *row = in + (size_t)iy * (size_t)in_w * 4u;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        const int8_t *p = row + (size_t)ix * 4u;
                        const int8_t *wk = wf + (size_t)(ky * 3 + kx) * 4u;
                        acc += (int32_t)p[0] * (int32_t)wk[0]
                             + (int32_t)p[1] * (int32_t)wk[1]
                             + (int32_t)p[2] * (int32_t)wk[2]
                             + (int32_t)p[3] * (int32_t)wk[3];
                    }
                }
                out_px[oc] = ref_requant(acc, qp[oc].bias, qp[oc].mult_q31, rshift, 0, 127);
            }
        }
    }
}

static void ref_dwconv3x3(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int8_t *out
) {
    int32_t out_h = (stride == 2) ? (in_h >> 1) : in_h;
    int32_t out_w = (stride == 2) ? (in_w >> 1) : in_w;
    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iyb = oy * stride - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ixb = ox * stride - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * (size_t)ch;
            for (int32_t c = 0; c < ch; ++c) {
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *row = in + (size_t)iy * (size_t)in_w * (size_t)ch;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        acc += (int32_t)row[(size_t)ix * (size_t)ch + (size_t)c] *
                               (int32_t)w[(size_t)(ky * 3 + kx) * (size_t)ch + (size_t)c];
                    }
                }
                out_px[c] = ref_requant(acc, qp[c].bias, qp[c].mult_q31, rshift, 0, 127);
            }
        }
    }
}

static void ref_pwconv1x1(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int32_t relu_act, const int8_t *residual_in,
    int8_t *out
) {
    int32_t lo = relu_act ? 0 : -127;
    for (int32_t p = 0; p < pixels; ++p) {
        const int8_t *in_px  = in  + (size_t)p * (size_t)cin;
        int8_t       *out_px = out + (size_t)p * (size_t)cout;
        const int8_t *res_px = residual_in ? (residual_in + (size_t)p * (size_t)cout) : NULL;
        for (int32_t oc = 0; oc < cout; ++oc) {
            const int8_t *wr = w + (size_t)oc * (size_t)cin;
            int32_t acc = 0;
            for (int32_t ic = 0; ic < cin; ++ic) {
                acc += (int32_t)in_px[ic] * (int32_t)wr[ic];
            }
            int32_t y = (int32_t)ref_requant(acc, qp[oc].bias, qp[oc].mult_q31, rshift,
                                             res_px ? -127 : lo, 127);
            if (res_px) {
                y += (int32_t)res_px[oc];
                if (y < lo)  y = lo;
                if (y > 127) y = 127;
            }
            out_px[oc] = (int8_t)y;
        }
    }
}

static void ref_gdc4x4(
    const int8_t *in, int32_t ch,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int8_t *out
) {
    for (int32_t c = 0; c < ch; ++c) {
        int32_t acc = 0;
        for (int32_t k = 0; k < 16; ++k) {
            acc += (int32_t)in[(size_t)k * (size_t)ch + (size_t)c] *
                   (int32_t)w[(size_t)k * (size_t)ch + (size_t)c];
        }
        out[c] = ref_requant(acc, qp[c].bias, qp[c].mult_q31, rshift, -127, 127);
    }
}

static void ref_fc96_to_64_l2norm(
    const int8_t *in96,
    const int8_t *w_64x96, const z8_qparam_ch_t *qp64, uint8_t rshift,
    int8_t out_q7[64]
) {
    int32_t raw[64];
    uint64_t norm_sq = 0u;
    for (int32_t oc = 0; oc < 64; ++oc) {
        const int8_t *wr = w_64x96 + (size_t)oc * 96u;
        int32_t acc = 0;
        for (int32_t ic = 0; ic < 96; ++ic) {
            acc += (int32_t)in96[ic] * (int32_t)wr[ic];
        }
        int32_t v = ref_srshr_s32(ref_sqrdmulh_s32(acc + qp64[oc].bias, qp64[oc].mult_q31), rshift);
        if (v < -32767) v = -32767;
        if (v >  32767) v =  32767;
        raw[oc] = v;
        norm_sq += (uint64_t)((int64_t)v * (int64_t)v);
    }
    uint64_t norm = ref_isqrt64(norm_sq);
    if (norm == 0u) {
        for (int32_t oc = 0; oc < 64; ++oc) out_q7[oc] = 0;
        return;
    }
    int64_t denom = (int64_t)norm;
    int64_t half  = denom >> 1;
    for (int32_t oc = 0; oc < 64; ++oc) {
        int64_t num = (int64_t)raw[oc] * 127LL;
        int64_t q   = (num >= 0) ? ((num + half) / denom) : ((num - half) / denom);
        if (q < -127) q = -127;
        if (q >  127) q =  127;
        out_q7[oc] = (int8_t)q;
    }
}

int32_t z8_k_cosine_q7_to_q15_scalar(const int8_t a[64], const int8_t b[64]) {
    int64_t  dot = 0;
    uint64_t na  = 0ULL;
    uint64_t nb  = 0ULL;
    for (int32_t i = 0; i < 64; ++i) {
        int32_t ai = (int32_t)a[i];
        int32_t bi = (int32_t)b[i];
        dot += (int64_t)ai * (int64_t)bi;
        na  += (uint64_t)(int64_t)(ai * ai);
        nb  += (uint64_t)(int64_t)(bi * bi);
    }
    if (na == 0ULL || nb == 0ULL) {
        return 0;
    }
    uint64_t denom = ref_isqrt64(na * nb);
    if (denom == 0ULL) {
        return 0;
    }
    int64_t num  = dot * 32767LL;
    int64_t half = (int64_t)(denom >> 1);
    int64_t sim  = (num >= 0) ? ((num + half) / (int64_t)denom)
                              : ((num - half) / (int64_t)denom);
    if (sim >  32767LL) sim =  32767LL;
    if (sim < -32768LL) sim = -32768LL;
    return (int32_t)sim;
}

/* ============================================================================
 * Full 4-Stage Z8FaceNet-INT8-64 Inference (Zero Malloc, 32 KiB Ping-Pong)
 *   buf_a = scratch_32k[0 .. 16383]
 *   buf_b = scratch_32k[16384 .. 32767]
 *   buf_c = scratch_32k[24576 .. 32767] (residual stash when active tensor <= 4 KiB)
 * ============================================================================ */

static void copy_bytes_scalar(int8_t *dst, const int8_t *src, size_t n) {
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
}

void z8_facenet_infer_scalar(
    const z8_facenet_model_t *m,
    const int8_t             *in_64x64x4,
    int8_t                   *scratch_32k,
    int8_t                    out_embed[64]
) {
    int8_t *buf_a = scratch_32k;           /* 16,384 B */
    int8_t *buf_b = scratch_32k + 16384u;  /* 16,384 B (split to 8K+8K below 8x8) */
    int8_t *res   = scratch_32k + 24576u;  /*  8,192 B residual hold */

    /* Stage 0: 64x64x4 -> 32x32x16 (16,384 B in buf_a) */
    ref_conv3x3_s2_c4_to_c16(in_64x64x4, 64, 64, m->w_stem, m->q_stem, m->rshift_stem, buf_a);

    /* Stage 1: 32x32x16 -> DW s=2 16x16x16 (4,096 B in buf_b) -> PW 16x16x32 (8,192 B in buf_a) */
    ref_dwconv3x3(buf_a, 32, 32, 16, 2, m->w_s1_dw, m->q_s1_dw, m->rshift_s1_dw, buf_b);
    ref_pwconv1x1(buf_b, 256, 16, 32, m->w_s1_pw, m->q_s1_pw, m->rshift_s1_pw, 1, NULL, buf_a);

    /* Stage 2a: 16x16x32 -> DW s=2 8x8x32 (2,048 B in buf_b) -> PW 8x8x64 (4,096 B in buf_a) */
    ref_dwconv3x3(buf_a, 16, 16, 32, 2, m->w_s2_dw1, m->q_s2_dw1, m->rshift_s2_dw1, buf_b);
    ref_pwconv1x1(buf_b, 64, 32, 64, m->w_s2_pw1, m->q_s2_pw1, m->rshift_s2_pw1, 1, NULL, buf_a);

    /* Stage 2b Residual: save buf_a (4,096 B) -> res; DW s=1 -> buf_b -> PW + res -> buf_a */
    copy_bytes_scalar(res, buf_a, 4096u);
    ref_dwconv3x3(buf_a, 8, 8, 64, 1, m->w_s2_dw2, m->q_s2_dw2, m->rshift_s2_dw2, buf_b);
    ref_pwconv1x1(buf_b, 64, 64, 64, m->w_s2_pw2, m->q_s2_pw2, m->rshift_s2_pw2, 1, res, buf_a);

    /* Stage 3a: 8x8x64 -> DW s=2 4x4x64 (1,024 B in buf_b) -> PW 4x4x96 (1,536 B in buf_a) */
    ref_dwconv3x3(buf_a, 8, 8, 64, 2, m->w_s3_dw1, m->q_s3_dw1, m->rshift_s3_dw1, buf_b);
    ref_pwconv1x1(buf_b, 16, 64, 96, m->w_s3_pw1, m->q_s3_pw1, m->rshift_s3_pw1, 1, NULL, buf_a);

    /* Stage 3b Residual: save buf_a (1,536 B) -> res; DW s=1 -> buf_b -> PW + res -> buf_a */
    copy_bytes_scalar(res, buf_a, 1536u);
    ref_dwconv3x3(buf_a, 4, 4, 96, 1, m->w_s3_dw2, m->q_s3_dw2, m->rshift_s3_dw2, buf_b);
    ref_pwconv1x1(buf_b, 16, 96, 96, m->w_s3_pw2, m->q_s3_pw2, m->rshift_s3_pw2, 1, res, buf_a);

    /* Head: GDC 4x4 (96 -> 96 in buf_b) + FC (96 -> 64) + L2 Norm -> Q7 */
    ref_gdc4x4(buf_a, 96, m->w_gdc, m->q_gdc, m->rshift_gdc, buf_b);
    ref_fc96_to_64_l2norm(buf_b, m->w_fc, m->q_fc, m->rshift_fc, out_embed);
}

void z8_facenet_infer_neon(
    const z8_facenet_model_t *m,
    const int8_t             *in_64x64x4,
    int8_t                   *scratch_32k,
    int8_t                    out_embed[64]
) {
    int8_t *buf_a = scratch_32k;
    int8_t *buf_b = scratch_32k + 16384u;
    int8_t *res   = scratch_32k + 24576u;

    z8_k_conv3x3_s2_c4_to_c16_neon(in_64x64x4, 64, 64, m->w_stem, m->q_stem, m->rshift_stem, buf_a);

    z8_k_dwconv3x3_neon(buf_a, 32, 32, 16, 2, m->w_s1_dw, m->q_s1_dw, m->rshift_s1_dw, buf_b);
    z8_k_pwconv1x1_neon(buf_b, 256, 16, 32, m->w_s1_pw, m->q_s1_pw, m->rshift_s1_pw, 1, NULL, buf_a);

    z8_k_dwconv3x3_neon(buf_a, 16, 16, 32, 2, m->w_s2_dw1, m->q_s2_dw1, m->rshift_s2_dw1, buf_b);
    z8_k_pwconv1x1_neon(buf_b, 64, 32, 64, m->w_s2_pw1, m->q_s2_pw1, m->rshift_s2_pw1, 1, NULL, buf_a);

    copy_bytes_scalar(res, buf_a, 4096u);
    z8_k_dwconv3x3_neon(buf_a, 8, 8, 64, 1, m->w_s2_dw2, m->q_s2_dw2, m->rshift_s2_dw2, buf_b);
    z8_k_pwconv1x1_neon(buf_b, 64, 64, 64, m->w_s2_pw2, m->q_s2_pw2, m->rshift_s2_pw2, 1, res, buf_a);

    z8_k_dwconv3x3_neon(buf_a, 8, 8, 64, 2, m->w_s3_dw1, m->q_s3_dw1, m->rshift_s3_dw1, buf_b);
    z8_k_pwconv1x1_neon(buf_b, 16, 64, 96, m->w_s3_pw1, m->q_s3_pw1, m->rshift_s3_pw1, 1, NULL, buf_a);

    copy_bytes_scalar(res, buf_a, 1536u);
    z8_k_dwconv3x3_neon(buf_a, 4, 4, 96, 1, m->w_s3_dw2, m->q_s3_dw2, m->rshift_s3_dw2, buf_b);
    z8_k_pwconv1x1_neon(buf_b, 16, 96, 96, m->w_s3_pw2, m->q_s3_pw2, m->rshift_s3_pw2, 1, res, buf_a);

    z8_k_gdc4x4_neon(buf_a, 96, m->w_gdc, m->q_gdc, m->rshift_gdc, buf_b);
    z8_k_fc96_to_64_l2norm_neon(buf_b, m->w_fc, m->q_fc, m->rshift_fc, (int32_t *)buf_a, out_embed);
}

/* ============================================================================
 * Gallery Matcher & End-to-End CPU1 Re-ID Worker Step
 * ============================================================================ */

void z8_reid_match_gallery(
    const z8_face_gallery_t *gallery,
    const int8_t             embed[64],
    int32_t                  global_thresh_q15,
    int32_t                  margin_q15,
    int32_t                  use_neon,
    z8_reid_match_t         *out_match
) {
    out_match->person_idx     = -1;
    out_match->best_sim_q15   = -32768;
    out_match->second_sim_q15 = -32768;
    out_match->priority_rank  = 255u;

    if (!gallery || gallery->magic != Z8_FACE_GALLERY_MAGIC || gallery->person_count == 0u) {
        return;
    }

    uint32_t np = gallery->person_count;
    if (np > Z8_FACE_MAX_PERSONS) np = Z8_FACE_MAX_PERSONS;

    int32_t best_person   = -1;
    int32_t best_sim      = -32768;
    int32_t second_sim    = -32768;
    int32_t best_thresh   = global_thresh_q15;
    uint8_t best_priority = 255u;

    for (uint32_t p = 0u; p < np; ++p) {
        const z8_face_person_t *per = &gallery->persons[p];
        if (!per->enabled || per->template_count == 0u) continue;
        uint32_t nt = per->template_count;
        if (nt > Z8_FACE_MAX_TEMPLATES) nt = Z8_FACE_MAX_TEMPLATES;

        int32_t person_max = -32768;
        for (uint32_t t = 0u; t < nt; ++t) {
            int32_t sim = use_neon
                ? z8_k_cosine_q7_to_q15_neon(embed, per->templates[t])
                : z8_k_cosine_q7_to_q15_scalar(embed, per->templates[t]);
            if (sim > person_max) {
                person_max = sim;
            }
        }

        if (person_max > best_sim) {
            second_sim    = best_sim;
            best_sim      = person_max;
            best_person   = (int32_t)p;
            best_priority = per->priority_rank;
            best_thresh   = (per->custom_thresh_q15 > 0) ? per->custom_thresh_q15 : global_thresh_q15;
        } else if (person_max > second_sim) {
            second_sim = person_max;
        }
    }

    out_match->best_sim_q15   = best_sim;
    out_match->second_sim_q15 = second_sim;

    if (best_person >= 0 && best_sim >= best_thresh) {
        /* Enforce top-1 minus top-2 margin when multiple registered persons exist */
        if (second_sim <= -32768 || (best_sim - second_sim) >= margin_q15) {
            out_match->person_idx    = best_person;
            out_match->priority_rank = best_priority;
        }
    }
}

/*
 * Complete asynchronous CPU1 worker cycle (runs OUTSIDE POOL_MUTEX after ROI snapshot
 * or on a stable frame view). Evaluates all active FaceInd candidates in SubjectDb,
 * picks the highest-priority registered person present, and publishes atomically to
 * Z8FacePrioState.reid_out for Hook Site A1 (0x40FEAEC0) to consume in O(1).
 */
int z8_reid_worker_step(
    volatile z8_faceprio_state_t *st,
    const z8_subject_db_t        *db,
    const z8_facenet_model_t     *model,
    const z8_face_gallery_t      *gallery,
    const z8_nv12_frame_t        *frame,
    int32_t                       cv_frame_w,
    int32_t                       cv_frame_h,
    int8_t                       *crop_buf_16k,   /* 16,384 B (16B aligned) */
    int8_t                       *scratch_32k,    /* 32,768 B (16B aligned) */
    int32_t                       use_neon,
    uint32_t                      elapsed_us
) {
    if (!st || !db || !model || !gallery || !frame || !crop_buf_16k || !scratch_32k) {
        return -1;
    }
    if (model->magic != Z8_FACE_MODEL_MAGIC || gallery->magic != Z8_FACE_GALLERY_MAGIC) {
        return -2;
    }

    int32_t best_gid      = -1;
    int32_t best_person   = -1;
    uint8_t best_prio     = 255u;
    int32_t best_sim_q15  = -32768;
    int32_t best_sec_q15  = -32768;
    uint32_t crops_done   = 0u;

    int32_t thresh = (st->sim_thresh_q15 > 0) ? st->sim_thresh_q15 : Z8_FP_DEFAULT_SIM_THRESH_Q15;
    int32_t margin = (st->margin_q15 >= 0)    ? st->margin_q15     : Z8_FP_DEFAULT_MARGIN_Q15;

    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u) {
            continue;
        }
        int8_t face_slot = grp->part_slot[Z8_CAT_FACE_IND];
        if (face_slot < 0 || face_slot >= (int8_t)Z8_MAX_PARTS_PER_CAT) {
            continue;
        }
        const z8_subject_part_t *face = &db->banks[Z8_CAT_FACE_IND].parts[(uint32_t)face_slot];
        if (face->state != Z8_SUBJ_STATE_ACTIVE || face->expired_flag != 0u) {
            continue;
        }

        z8_face_crop_req_t req;
        req.has_eyes = 0;
        req.leye_x = req.leye_y = req.reye_x = req.reye_y = 0;

        z8_part_to_lv_bbox(
            face, cv_frame_w, cv_frame_h,
            (int32_t)frame->width, (int32_t)frame->height,
            &req.x0, &req.y0, &req.x1, &req.y1
        );

        /* Attach left/right eye centers if both are active for roll alignment */
        int8_t le_slot = grp->part_slot[Z8_CAT_LEYE_IND];
        int8_t re_slot = grp->part_slot[Z8_CAT_REYE_IND];
        if (le_slot >= 0 && le_slot < (int8_t)Z8_MAX_PARTS_PER_CAT &&
            re_slot >= 0 && re_slot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
            const z8_subject_part_t *le = &db->banks[Z8_CAT_LEYE_IND].parts[(uint32_t)le_slot];
            const z8_subject_part_t *re = &db->banks[Z8_CAT_REYE_IND].parts[(uint32_t)re_slot];
            if (le->state == Z8_SUBJ_STATE_ACTIVE && re->state == Z8_SUBJ_STATE_ACTIVE &&
                cv_frame_w > 0 && cv_frame_h > 0) {
                z8_rect16_t lr = z8_part_get_rect(le);
                z8_rect16_t rr = z8_part_get_rect(re);
                req.leye_x = ((int32_t)lr.x * (int32_t)frame->width)  / cv_frame_w;
                req.leye_y = ((int32_t)lr.y * (int32_t)frame->height) / cv_frame_h;
                req.reye_x = ((int32_t)rr.x * (int32_t)frame->width)  / cv_frame_w;
                req.reye_y = ((int32_t)rr.y * (int32_t)frame->height) / cv_frame_h;
                req.has_eyes = 1;
            }
        }

        if (z8_nv12_crop_face_64x64_rgb0(frame, &req, crop_buf_16k) != 0) {
            continue;
        }
        crops_done++;

        int8_t embed[64];
        if (use_neon) {
            z8_facenet_infer_neon(model, crop_buf_16k, scratch_32k, embed);
        } else {
            z8_facenet_infer_scalar(model, crop_buf_16k, scratch_32k, embed);
        }

        z8_reid_match_t m;
        z8_reid_match_gallery(gallery, embed, thresh, margin, use_neon, &m);
        if (m.person_idx >= 0) {
            /* Prefer lower priority_rank (0 = highest VIP), tie-break by similarity */
            int better = 0;
            if (best_gid < 0) {
                better = 1;
            } else if (m.priority_rank < best_prio) {
                better = 1;
            } else if (m.priority_rank == best_prio && m.best_sim_q15 > best_sim_q15) {
                better = 1;
            }
            if (better) {
                best_gid     = grp->group_id;
                best_person  = m.person_idx;
                best_prio    = m.priority_rank;
                best_sim_q15 = m.best_sim_q15;
                best_sec_q15 = m.second_sim_q15;
            }
        }
    }

    /* Atomic seqlock publish to Z8FacePrioState.reid_out */
    uint32_t seq = st->reid_out.seq;
    st->reid_out.seq = (seq + 1u) | 1u;
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    __asm__ volatile("dmb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif

    st->reid_out.matched_frame_id = db->frame_id;
    st->reid_out.matched_gid      = best_gid;
    st->reid_out.matched_person   = best_person;
    st->reid_out.matched_sim_q15  = best_sim_q15;
    st->reid_out.second_sim_q15   = best_sec_q15;
    st->reid_out.worker_runs++;
    st->reid_out.worker_last_us   = elapsed_us;

#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    __asm__ volatile("dmb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
    st->reid_out.seq = (seq + 2u) & ~1u;

    st->crops_extracted += crops_done;
    st->active_backend   = use_neon ? Z8_FP_BACKEND_ARM_NEON : Z8_FP_BACKEND_ARM_SCALAR;
    st->gallery_persons  = gallery->person_count;
    return (best_gid >= 0) ? 1 : 0;
}
