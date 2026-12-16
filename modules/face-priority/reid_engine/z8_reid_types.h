/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Pure-Integer ARMv8.0-A NEON Face Embedding Model & Tensor Contracts
 *
 * Architecture: Z8FaceNet-INT8-64 (~1.34 MMACs, ~34 KiB weights, 32 KiB scratch)
 *   - Input:  64x64x3 INT8 RGB (normalized from NV12 Y/Cb/Cr to [-128..127])
 *   - Stage0: Conv3x3 s=2 (3 -> 16)         -> 32x32x16  (16,384 B)
 *   - Stage1: DW3x3 s=2 (16) + PW1x1 (16->32) -> 16x16x32 (8,192 B)
 *   - Stage2: DW3x3 s=2 (32) + PW1x1 (32->64) -> 8x8x64   (4,096 B)
 *           + Residual [DW3x3 s=1 (64) + PW1x1 (64->64)] -> 8x8x64
 *   - Stage3: DW3x3 s=2 (64) + PW1x1 (64->96) -> 4x4x96   (1,536 B)
 *           + Residual [DW3x3 s=1 (96) + PW1x1 (96->96)] -> 4x4x96
 *   - Head:   Global Depthwise Conv 4x4 (96->96) + Linear FC (96->64)
 *           + Pure-Integer Newton-Raphson L2 Norm -> 64-D Q7 INT8 embedding
 *
 * Quantization contract (TFLite / CMSIS-NN symmetric per-channel compatible):
 *   out_i8[c] = clamp_i8( rd_mul_hi( (acc_i32 + bias_i32[c]), mult_q31[c] ) >> rshift[c] )
 *   with ReLU (clamp [0..127]) or Linear (clamp [-127..127]).
 *   ZERO floating-point operations anywhere in crop, conv, norm, or cosine matching!
 */
#ifndef Z8_REID_TYPES_H
#define Z8_REID_TYPES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_REID_INPUT_W          64u
#define Z8_REID_INPUT_H          64u
#define Z8_REID_INPUT_C          3u
#define Z8_REID_INPUT_BYTES      (Z8_REID_INPUT_W * Z8_REID_INPUT_H * Z8_REID_INPUT_C) /* 12,288 B */
#define Z8_REID_SCRATCH_BYTES    32768u /* Ping (16 KiB) + Pong (16 KiB) */

#define Z8_FACE_MODEL_MAGIC      0x4D46385Au /* 'Z8FM' */
#define Z8_FACE_MODEL_VERSION    1u

/*
 * Per-channel symmetric INT8 requantization parameters (8 bytes/channel, aligned).
 * Effective multiplier M = (mult_q31 / 2^31) * 2^(-rshift), where mult_q31 in [2^30, 2^31-1].
 */
typedef struct z8_qparam_ch {
    int32_t bias;       /* INT32 bias added to accumulator before scaling */
    int32_t mult_q31;   /* Q31 fixed-point multiplier [0x40000000..0x7FFFFFFF] */
} z8_qparam_ch_t;

/*
 * Packed contiguous model weight blob for Z8FaceNet-INT8-64.
 * Exact binary layout (little-endian, 16-byte aligned sections for NEON vld1q_s8):
 *   - Can be loaded from {A|B}:\FENESTRA\FACEMDL.BIN into DRAM or embedded in .rodata.
 *   - All offsets are byte offsets from start of z8_facenet_model_t.
 */
typedef struct z8_facenet_model {
    uint32_t magic;            /* +0x00: 'Z8FM'                                     */
    uint32_t version;          /* +0x04: 1                                          */
    uint32_t model_fingerprint;/* +0x08: CRC32 / ID matched against Z8FaceGallery   */
    uint32_t total_bytes;      /* +0x0C: sizeof(z8_facenet_model_t)                 */

    /* Per-layer right-shifts (0..31) — one uniform shift per layer for NEON speed */
    uint8_t  rshift_stem;      /* Conv3x3 s=2 (3->16)                               */
    uint8_t  rshift_s1_dw;     /* DW3x3 s=2 (16)                                    */
    uint8_t  rshift_s1_pw;     /* PW1x1 (16->32)                                    */
    uint8_t  rshift_s2_dw1;    /* DW3x3 s=2 (32)                                    */
    uint8_t  rshift_s2_pw1;    /* PW1x1 (32->64)                                    */
    uint8_t  rshift_s2_dw2;    /* DW3x3 s=1 (64)                                    */
    uint8_t  rshift_s2_pw2;    /* PW1x1 (64->64, residual add)                      */
    uint8_t  rshift_s3_dw1;    /* DW3x3 s=2 (64)                                    */
    uint8_t  rshift_s3_pw1;    /* PW1x1 (64->96)                                    */
    uint8_t  rshift_s3_dw2;    /* DW3x3 s=1 (96)                                    */
    uint8_t  rshift_s3_pw2;    /* PW1x1 (96->96, residual add)                      */
    uint8_t  rshift_gdc;       /* GDC4x4 (96)                                       */
    uint8_t  rshift_fc;        /* Linear FC (96->64) pre-L2                         */
    uint8_t  _pad_shift[3];

    /* Layer weights (NHWC-friendly layout:
     *   Stem: [16][3][3][4] (padded Cin=4 for 4B-aligned inner dot!) = 576 B
     *   DW:   [3][3][C]     (C-contiguous -> 16 channels/cycle in NEON!)
     *   PW:   [Cout][Cin]   (Cin multiple of 16 -> pure 16-wide vmlal_s8!)
     *   GDC:  [4][4][96]    (C-contiguous -> 6x 16-wide NEON ops!)
     *   FC:   [64][96]      (Cin=96 = 6x16 -> pure 16-wide vmlal_s8!)
     */
    int8_t   w_stem[16 * 9 * 4];       /* 576 B (4th channel weight = 0)  */
    int8_t   w_s1_dw[9 * 16];          /* 144 B                           */
    int8_t   w_s1_pw[32 * 16];         /* 512 B                           */
    int8_t   w_s2_dw1[9 * 32];         /* 288 B                           */
    int8_t   w_s2_pw1[64 * 32];        /* 2,048 B                         */
    int8_t   w_s2_dw2[9 * 64];         /* 576 B                           */
    int8_t   w_s2_pw2[64 * 64];        /* 4,096 B                         */
    int8_t   w_s3_dw1[9 * 64];         /* 576 B                           */
    int8_t   w_s3_pw1[96 * 64];        /* 6,144 B                         */
    int8_t   w_s3_dw2[9 * 96];         /* 864 B                           */
    int8_t   w_s3_pw2[96 * 96];        /* 9,216 B                         */
    int8_t   w_gdc[16 * 96];           /* 1,536 B                         */
    int8_t   w_fc[64 * 96];            /* 6,144 B                         */
    /* Subtotal weights: 32,720 B (all 16-byte aligned!) */

    /* Per-channel quantization parameters (bias + Q31 mult) */
    z8_qparam_ch_t q_stem[16];
    z8_qparam_ch_t q_s1_dw[16];
    z8_qparam_ch_t q_s1_pw[32];
    z8_qparam_ch_t q_s2_dw1[32];
    z8_qparam_ch_t q_s2_pw1[64];
    z8_qparam_ch_t q_s2_dw2[64];
    z8_qparam_ch_t q_s2_pw2[64];
    z8_qparam_ch_t q_s3_dw1[64];
    z8_qparam_ch_t q_s3_pw1[96];
    z8_qparam_ch_t q_s3_dw2[96];
    z8_qparam_ch_t q_s3_pw2[96];
    z8_qparam_ch_t q_gdc[96];
    z8_qparam_ch_t q_fc[64];
    /* Subtotal qparams: 800 * 8 = 6,400 B; Grand total = 39,152 B (< 39 KiB!) */
} z8_facenet_model_t;

_Static_assert((offsetof(z8_facenet_model_t, w_stem) & 15u) == 0u, "weights must be 16B aligned");
_Static_assert((offsetof(z8_facenet_model_t, w_fc) & 15u) == 0u, "w_fc must be 16B aligned");
_Static_assert(sizeof(z8_facenet_model_t) == 39152u, "z8_facenet_model_t exact size 39,152 B");

/* LiveView Layer 0 NV12 frame view (matches 0x40E9A540 enqueue pkt & 0x0A02E71A20) */
typedef struct z8_nv12_frame {
    const uint8_t *y_plane;
    const uint8_t *uv_plane;
    uint16_t       width;     /* 1024 (LCD) or 1280 (EVF) */
    uint16_t       height;    /* 682 (LCD) or 852 (EVF)   */
    uint16_t       y_stride;  /* 1024 or 1280             */
    uint16_t       uv_stride; /* 1024 or 1280             */
} z8_nv12_frame_t;

/* Crop request in LiveView pixel coordinates (plus optional eyes for roll alignment) */
typedef struct z8_face_crop_req {
    int32_t x0, y0, x1, y1;  /* Face bbox in LV pixel coords (from z8_part_to_lv_bbox) */
    int32_t has_eyes;        /* 1 if leye & reye are valid                              */
    int32_t leye_x, leye_y;  /* Left eye center in LV pixel coords                      */
    int32_t reye_x, reye_y;  /* Right eye center in LV pixel coords                     */
} z8_face_crop_req_t;

/* Match result returned by z8_reid_match_gallery() */
typedef struct z8_reid_match {
    int32_t person_idx;      /* 0..15 or -1 if below threshold / ambiguous              */
    int32_t best_sim_q15;    /* Best cosine similarity in Q15 [-32768..32767]           */
    int32_t second_sim_q15;  /* Second-best person similarity in Q15                    */
    uint8_t priority_rank;   /* Winning person's priority_rank (0 = highest)            */
    uint8_t _pad[3];
} z8_reid_match_t;

/* ============================================================================
 * 6. Kernel Function Declarations (Scalar Reference & ARMv8.0-A NEON Backends)
 * ============================================================================ */

/* Pure-integer NV12 -> 64x64x4 INT8 (RGB0, 4th ch = 0) bilinear crop + optional roll align */
int z8_nv12_crop_face_64x64_rgb0(
    const z8_nv12_frame_t    *frame,
    const z8_face_crop_req_t *req,
    int8_t                   *out_nhwc4 /* 64 * 64 * 4 = 16,384 B (16B aligned) */
);

/* Compute 64-D Q7 INT8 embedding from 64x64x4 RGB0 input using 32 KiB ping-pong scratch */
void z8_facenet_infer_scalar(
    const z8_facenet_model_t *model,
    const int8_t             *in_64x64x4,  /* 16,384 B */
    int8_t                   *scratch_32k, /* 32,768 B (16B aligned) */
    int8_t                    out_embed[64]
);

void z8_facenet_infer_neon(
    const z8_facenet_model_t *model,
    const int8_t             *in_64x64x4,  /* 16,384 B */
    int8_t                   *scratch_32k, /* 32,768 B (16B aligned) */
    int8_t                    out_embed[64]
);

/* Low-level NEON / scalar kernels (exported for bit-exact unit testing) */
void z8_k_conv3x3_s2_c4_to_c16_neon(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int8_t *out
);

void z8_k_dwconv3x3_neon(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int8_t *out
);

void z8_k_pwconv1x1_neon(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int32_t relu_act, const int8_t *residual_in,
    int8_t *out
);

void z8_k_gdc4x4_neon(
    const int8_t *in, int32_t ch,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int8_t *out
);

void z8_k_fc96_to_64_l2norm_neon(
    const int8_t *in96,
    const int8_t *w_64x96, const z8_qparam_ch_t *qp64, uint8_t rshift,
    int32_t *tmp_raw64, /* 256 B aligned scratch (in buf_a), zero stack array! */
    int8_t out_q7[64]
);

int32_t z8_k_cosine_q7_to_q15_neon(const int8_t a[64], const int8_t b[64]);
int32_t z8_k_cosine_q7_to_q15_scalar(const int8_t a[64], const int8_t b[64]);

#ifdef __cplusplus
}
#endif

#endif /* Z8_REID_TYPES_H */
