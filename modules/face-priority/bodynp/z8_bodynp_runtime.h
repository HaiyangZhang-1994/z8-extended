/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 BODYNP V1 Pure-Integer EL1 Runtime & ARMv8.0-A NEON Kernel API
 *
 * Guarantees:
 *   - 0-LSB bit-exact match with eval_bodynp_v1_release.py ('Z8BD' v1)
 *   - Supports both BODYMDL_V1_COMPACT89K (91,744 B, flags=0) and STD142K (145,184 B, flags=1)
 *   - ZERO dynamic allocation, ZERO writable globals, ZERO FP, ZERO LL/SC, ZERO ARMv8.2 sdot
 *   - Pure-integer 3-stripe torso color histogram (zero FP) for dual-signal clothing gate
 *   - Session-temporary VIP torso template EMA (NEVER persisted to GalleryV2)
 */
#ifndef Z8_BODYNP_RUNTIME_H
#define Z8_BODYNP_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include "z8_bodynp_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Parsed Zero-Copy Model View (Stack/Caller Local; 0 Heap, 0 Globals)
 * ============================================================================ */

typedef struct z8_bodynp_layer_ptrs {
    const int8_t             *w;
    const z8_bodynp_qparam_t *qp;
    const int8_t             *sh;
} z8_bodynp_layer_ptrs_t;

typedef struct z8_bodynp_model_view {
    uint32_t in_w;
    uint32_t in_h;
    uint32_t emb_dim;
    uint32_t flags;
    uint32_t crc32;
    uint32_t total_bytes;
    uint16_t c1;
    uint16_t c2;
    uint16_t c2_exp;
    uint16_t c3;
    uint16_t c3a_exp;
    uint16_t c3b_exp;
    uint8_t  has_s3b;
    uint8_t  valid;
    uint8_t  _pad[2];

    z8_bodynp_layer_ptrs_t stem;
    z8_bodynp_layer_ptrs_t s1_dw1;
    z8_bodynp_layer_ptrs_t s1_pw1;
    z8_bodynp_layer_ptrs_t s1_dw2;
    z8_bodynp_layer_ptrs_t s1_pw2;
    z8_bodynp_layer_ptrs_t s2_dw1;
    z8_bodynp_layer_ptrs_t s2_pw1;
    z8_bodynp_layer_ptrs_t s2a_exp;
    z8_bodynp_layer_ptrs_t s2a_dw;
    z8_bodynp_layer_ptrs_t s2a_prj;
    z8_bodynp_layer_ptrs_t s3_dw1;
    z8_bodynp_layer_ptrs_t s3_pw1;
    z8_bodynp_layer_ptrs_t s3a_exp;
    z8_bodynp_layer_ptrs_t s3a_dw;
    z8_bodynp_layer_ptrs_t s3a_prj;
    z8_bodynp_layer_ptrs_t s3b_exp;
    z8_bodynp_layer_ptrs_t s3b_dw;
    z8_bodynp_layer_ptrs_t s3b_prj;
    z8_bodynp_layer_ptrs_t fc;
} z8_bodynp_model_view_t;

/* Validation error codes (strict fail-closed) */
#define Z8_BODYNP_OK                 0
#define Z8_BODYNP_ERR_NULL           (-1)
#define Z8_BODYNP_ERR_SIZE           (-2)
#define Z8_BODYNP_ERR_MAGIC          (-3)
#define Z8_BODYNP_ERR_VERSION        (-4)
#define Z8_BODYNP_ERR_DIMS           (-5)
#define Z8_BODYNP_ERR_CRC            (-6)
#define Z8_BODYNP_ERR_QPARAM         (-7)
#define Z8_BODYNP_ERR_SHIFT          (-8)
#define Z8_BODYNP_ERR_SCRATCH        (-9)
#define Z8_BODYNP_ERR_FLAGS          (-10)

int z8_bodynp_validate_and_bind(
    const void             *blob,
    size_t                  blob_bytes,
    z8_bodynp_model_view_t *out_view
);

/* ============================================================================
 * 2. Pure-Integer Scalar & ARMv8.0-A NEON Inference (0-LSB Parity)
 * ============================================================================ */

int z8_bodynp_infer_scalar(
    const z8_bodynp_model_view_t *m,
    const int8_t                 *in_48x96x4,   /* 18,432 B NHWC RGB0 [-127..127] */
    int8_t                       *scratch,      /* >= Z8_BODYNP_SCRATCH_BYTES (46,080 B) */
    size_t                        scratch_bytes,
    int8_t                        out_q7[Z8_BODYNP_EMB_DIM]
);

int z8_bodynp_infer_neon(
    const z8_bodynp_model_view_t *m,
    const int8_t                 *in_48x96x4,   /* 18,432 B NHWC RGB0 [-127..127] */
    int8_t                       *scratch,      /* >= Z8_BODYNP_SCRATCH_BYTES (46,080 B) */
    size_t                        scratch_bytes,
    int8_t                        out_q7[Z8_BODYNP_EMB_DIM]
);

/* Exact 64-D Q7 integer cosine similarity -> Q15 [-32768..32767] (zero FP) */
int32_t z8_bodynp_cosine_q7_to_q15_scalar(const int8_t a[64], const int8_t b[64]);
int32_t z8_bodynp_cosine_q7_to_q15_neon(const int8_t a[64], const int8_t b[64]);

/* Low-level ARMv8.0-A NEON kernels (compiled separately in z8_bodynp_neon.c) */
void z8_bodynp_k_stem_neon(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_bodynp_qparam_t *qp, const int8_t *sh,
    int8_t *out
);

void z8_bodynp_k_dwconv3x3_neon(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_bodynp_qparam_t *qp, const int8_t *sh,
    int8_t *out
);

void z8_bodynp_k_pwconv1x1_neon(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_bodynp_qparam_t *qp, const int8_t *sh,
    const int8_t *residual_in,
    int8_t *out
);

void z8_bodynp_k_hpool2_fc256_to_64_l2norm_neon(
    const int8_t *in_h_w_128, int32_t h, int32_t w,
    const int8_t *w_64x256, const z8_bodynp_qparam_t *qp64, const int8_t *sh64,
    int8_t *tmp_feat256, int32_t *tmp_raw64,
    int8_t out_q7[64]
);

/* ============================================================================
 * 3. Pure-Integer 3-Stripe Torso Color Histogram (Zero FP, Zero Alloc)
 *
 * Uses integer BT.601 YCbCr (6x6x6 = 216 bins/stripe) + integer HSV-like
 * (8x4x4 = 128 bins/stripe) over 3 horizontal torso stripes with Hellinger-sqrt
 * (isqrt32) + integer cosine (isqrt64), plus compact 20 B mailbox summary.
 * ============================================================================ */

#define Z8_BODYNP_CLOTH_STRIPE_BINS  (64u + 64u) /* 64 YCbCr (4x4x4) + 64 HSV (8x2x4) = 128 */
#define Z8_BODYNP_CLOTH_TOTAL_BINS   (3u * Z8_BODYNP_CLOTH_STRIPE_BINS) /* 384 bins */

typedef struct z8_bodynp_cloth_hist {
    uint16_t bins[Z8_BODYNP_CLOTH_TOTAL_BINS]; /* Hellinger-sqrt Q8 values [0..256] */
    uint8_t  sig20[Z8_P0_BODY_CLOTH_SIG_BYTES];/* Compact 20 B mailbox summary      */
} z8_bodynp_cloth_hist_t;

/* Extract from packed RGB888 image (w x h, stride_bytes >= w*3);
 * If skip_top30 != 0, automatically restricts to torso rows [30%..100% H]. */
void z8_bodynp_cloth_hist_from_rgb888(
    const uint8_t          *rgb,
    int32_t                 w,
    int32_t                 h,
    int32_t                 stride_bytes,
    int32_t                 skip_top30,
    z8_bodynp_cloth_hist_t *out_hist
);

/* Extract directly from 48x96x4 INT8 RGB0 tensor (zero extra decode!) */
void z8_bodynp_cloth_hist_from_rgb0_i8(
    const int8_t           *rgb0_i8,
    int32_t                 w,
    int32_t                 h,
    int32_t                 skip_top30,
    z8_bodynp_cloth_hist_t *out_hist
);

/* Exact integer cosine similarity -> Q15 [0..32767] (zero FP) */
int32_t z8_bodynp_cloth_hist_cosine_q15(
    const z8_bodynp_cloth_hist_t *a,
    const z8_bodynp_cloth_hist_t *b
);

/* Compact 20 B signature cosine -> Q15 [0..32767] (for mailbox-only quick check) */
int32_t z8_bodynp_cloth_sig20_sim_q15(
    const uint8_t a[Z8_P0_BODY_CLOTH_SIG_BYTES],
    const uint8_t b[Z8_P0_BODY_CLOTH_SIG_BYTES]
);

/* ============================================================================
 * 4. Session-Temporary VIP Torso Template & P0_BODY_MBOX Zero-LL/SC API
 *    (Strictly RAM/Mailbox-resident — NEVER written to GalleryV2!)
 * ============================================================================ */

void z8_bodynp_tpl_clear(z8_body_mbox_tpl_t *tpl);

/* Update session VIP torso template using pure-integer EMA (alpha = 1/8) + isqrt64 renorm.
 * Resets template if person_id changes. */
void z8_bodynp_tpl_update_ema(
    z8_body_mbox_tpl_t *tpl,
    int32_t             person_id,
    uint64_t            now_us,
    const int8_t        new_emb_q7[Z8_BODYNP_EMB_DIM],
    const uint8_t       new_cloth_sig[Z8_P0_BODY_CLOTH_SIG_BYTES]
);

/* P0_BODY_MBOX Zero-LL/SC single-writer & even/odd Seqlock operations */
void z8_body_mbox_init_defaults(z8_p0_body_mbox_t *mb);

void z8_body_mbox_write_cfg(
    z8_p0_body_mbox_t             *mb,
    const z8_body_mbox_cfg_line_t *cfg_in
);

void z8_body_mbox_post_req(
    z8_p0_body_mbox_t             *mb,
    const z8_body_mbox_req_line_t *req_in
);

void z8_body_mbox_publish_resp(
    z8_p0_body_mbox_t             *mb,
    const z8_body_mbox_resp_hdr_t *hdr_in,
    const z8_body_mbox_resp_vec_t *vec_in
);

/* Returns 1 on consistent Seqlock snapshot, 0 if writer busy after max_retries */
int z8_body_mbox_read_resp_snapshot(
    const z8_p0_body_mbox_t *mb,
    z8_body_resp_snapshot_t *out_snap,
    uint32_t                 max_retries
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_BODYNP_RUNTIME_H */
