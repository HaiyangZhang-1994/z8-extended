/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Byte-Exact Shared ABI for Z8FaceNet-NeuPro-XL v2 (`FACENP_V2.BIN` / `FACENP_V2_RAW.BIN`).
 *
 * ZERO-NPU-OVERHEAD DUAL-HEAD UPGRADE (Strict Superset of `z8_facenp_abi.h` v1!):
 *   - Keeps the EXACT same 0-LSB NeuPro-S Reg 1 (538,192 B) + Reg 2 (276,848 B) backbone (~0.6 ms NPU!)
 *   - Reuses the EXACT same 240-dim Spatial-Pyramid feature vector `feat[240]` (int16)
 *   - Appends ONLY a compact 4,864 B ARM64 INT16 linear 5-pt landmark refinement head (`240 -> 10`,
 *     2,400 MACs = < 2 us extra on Cortex-A53!):
 *       ONE single forward pass produces BOTH:
 *         1) 64-D Q7 VIP Re-ID embedding (`>= 95.5%` LFW!)
 *         2) High-res 96x64 5-point facial landmarks (Left Eye, Right Eye, Nose, Left Mouth, Right Mouth)
 *            in Q12 [0..4096] -> feeds Hook B1 `z8_b1_wave2_mbox_t` ('FN96') to fix f/1.2 eyelash/eyebrow
 *            front-focus in Portrait mode!
 *
 * Backward-Compatible Binary Layout (`FACENP_V2_RAW.BIN`, exact 853,888 B = 0x0D0780):
 *   0x000000: Z8FaceNpV2Header    (    256 B, offsets 0x00..0x63 100% IDENTICAL to v1, version=2!)
 *   0x000100: Z8FaceNpStemBlob    (  2,624 B, 64B-aligned)
 *   0x000B40: Reg 1 blob          (538,192 B + 48 B zero pad)
 *   0x0841C0: Reg 2 blob          (276,848 B + 16 B zero pad)
 *   0x0C7B40: Z8FaceNpHeadBlob    ( 31,040 B, 64B-aligned, 64-D Re-ID linear head)
 *   0x0CF480: Z8FaceNpLm5HeadBlob (  4,864 B, 64B-aligned, 10-D 5-pt landmark head)
 *   End     : 0x0D0780            (853,888 B = 833.875 KiB; +64 B Z8M1 = 853,952 B << 1,216 KiB!)
 */
#ifndef Z8_FACENP_V2_ABI_H
#define Z8_FACENP_V2_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_FACENP_V2_MAGIC               0x504E385Au /* 'Z8NP' little-endian (same magic!) */
#define Z8_FACENP_V2_VERSION             2u          /* Version 2 = Dual Re-ID + 5-pt LM   */
#define Z8_FACENP_V2_MODEL_TAG_B1        0x36394E46u /* 'FN96' Hook B1 Wave 2 mailbox tag  */

#define Z8_FACENP_V2_Z8M1_SLOT_ID        1u          /* Z8_AI_SLOT_FACENP                  */
#define Z8_FACENP_V2_SLOT3_LOAD_OFFSET   0x00050000u /* +320 KiB -> 0x0A02340000           */
#define Z8_FACENP_V2_SLOT3_MAX_PAYLOAD   0x00130000u /* 1,245,184 B (1,216 KiB) cap        */

/* Header flags */
#define Z8_FACENP_V2_FLAG_HAS_LM5_HEAD   (1u << 0)   /* Appended 4,864 B 5-pt landmark head*/

/* Geometry constants (100% identical to v1 + LM5_OUT_DIM=10) */
#define Z8_FACENP_V2_IN_W                96u
#define Z8_FACENP_V2_IN_H                64u
#define Z8_FACENP_V2_IN_C                3u
#define Z8_FACENP_V2_REG1_EXACT_BYTES    538192u
#define Z8_FACENP_V2_REG2_EXACT_BYTES    276848u
#define Z8_FACENP_V2_HEAD_IN_DIM         240u
#define Z8_FACENP_V2_EMB_DIM             64u
#define Z8_FACENP_V2_LM5_OUT_DIM         10u         /* [le_x,le_y, re_x,re_y, nose_x,nose_y, lm_x,lm_y, rm_x,rm_y] */

/*
 * Exact 256 B 64B-aligned container header (strict superset of Z8FaceNpHeader v1!).
 * All offsets 0x00..0x63 match v1 byte-for-byte.
 *
 * Pure-integer 5-pt landmark head evaluation (zero FP, < 2 us on ARM64 Cortex-A53):
 *   Given exact int16 `feat[240]` already produced by Spatial-Pyramid Pooling on Reg 2 output:
 *     for j = 0..9:
 *       acc[j] = lm5_bias[j] + sum_{k=0..239} ((int32_t)feat[k] * (int32_t)lm5_w[j][k])
 *       q12[j] = clamp(rounding_rshift_sym(acc[j], lm5_out_rshift), 0, 4096)
 *   Coordinate convention (exact match to Z8Land5-INT8 Q12!):
 *     x_px_in_96x64 = q12[2*p + 0] * 96.0 / 4096.0   (p = 0:LEye, 1:REye, 2:Nose, 3:LMouth, 4:RMouth)
 *     y_px_in_96x64 = q12[2*p + 1] * 64.0 / 4096.0
 *   (Map back to LiveView NV12 pixel coordinates via the inverse of the Q12 Umeyama warp!)
 */
typedef struct z8_facenp_v2_header {
    /* --- 0x00..0x63: 100% BYTE-IDENTICAL TO Z8FaceNpHeader v1 --- */
    uint32_t magic;                /* +0x00: 'Z8NP' (0x504E385A)                     */
    uint32_t version;              /* +0x04: 2 (Z8_FACENP_V2_VERSION)                */
    uint32_t flags;                /* +0x08: Z8_FACENP_V2_FLAG_HAS_LM5_HEAD          */
    uint32_t total_bytes;          /* +0x0C: 853,888 (0x0D0780)                      */
    uint32_t payload_crc32;        /* +0x10: IEEE CRC32 over bytes [0x100..total)    */
    uint32_t header_crc32;         /* +0x14: IEEE CRC32 over [0x00..0xFF] w/ this=0  */

    uint32_t stem_off;             /* +0x18: 0x000100                                */
    uint32_t stem_bytes;           /* +0x1C: 2,624                                   */
    uint32_t reg1_off;             /* +0x20: 0x000B40                                */
    uint32_t reg1_bytes;           /* +0x24: 538,192                                 */
    uint32_t reg2_off;             /* +0x28: 0x0841C0                                */
    uint32_t reg2_bytes;           /* +0x2C: 276,848                                 */
    uint32_t head_off;             /* +0x30: 0x0C7B40                                */
    uint32_t head_bytes;           /* +0x34: 31,040                                  */

    uint16_t in_w;                 /* +0x38: 96                                      */
    uint16_t in_h;                 /* +0x3A: 64                                      */
    uint16_t reg1_in_stride_x;     /* +0x3C: 26                                      */
    uint16_t reg1_out_stride_x;    /* +0x3E: 24                                      */
    uint16_t reg2_in_stride_x;     /* +0x40: 14                                      */
    uint16_t reg2_out_stride_x;    /* +0x42: 12                                      */

    int16_t  stem_out_min;         /* +0x44: 0                                       */
    int16_t  stem_out_max;         /* +0x46: 6144                                    */
    int16_t  bridge_clip_min;      /* +0x48: -6144                                   */
    int16_t  bridge_clip_max;      /* +0x4A: +6144                                   */
    int32_t  bridge_mul;           /* +0x4C: 16384 (1.0x Q14)                        */
    int16_t  bridge_shift;         /* +0x50: 0                                       */
    int16_t  bridge_out_min;       /* +0x52: -6144                                   */
    int16_t  bridge_out_max;       /* +0x54: +6144                                   */
    uint16_t head_rshift;          /* +0x56: Re-ID head symmetric right shift        */

    uint32_t model_build_id;       /* +0x58: exporter build tag (e.g. 0x20261204)    */
    uint32_t qat_lfw_x100;         /* +0x5C: e.g. 9575 = 95.75%                      */
    int32_t  recommended_thresh_q15;/* +0x60: recommended cosine threshold in Q15    */

    /* --- 0x64..0x6F: Wave 2 v2 Extension Fields (carved from v1 reserved[0..2]) --- */
    uint32_t lm5_head_off;         /* +0x64: 0x0CF480 (Z8FaceNpLm5HeadBlob offset)   */
    uint32_t lm5_head_bytes;       /* +0x68: 4,864 (sizeof(Z8FaceNpLm5HeadBlob))     */
    uint16_t lm5_out_rshift;       /* +0x6C: sym rshift converting int32 acc -> Q12  */
    uint16_t lm5_nme_x100;         /* +0x6E: LFW 5-pt IOD NME * 100 (e.g. 320=3.20%) */

    /* --- 0x70..0xFF: Remaining Reserved Words (must be 0) --- */
    uint32_t reserved_v2[36];      /* +0x70..+0xFF: 144 B -> exact 256 B total!      */
} Z8FaceNpV2Header;

_Static_assert(sizeof(Z8FaceNpV2Header) == 256u, "Z8FaceNpV2Header must be exact 256 B");
_Static_assert(offsetof(Z8FaceNpV2Header, recommended_thresh_q15) == 0x60u, "v1 compat offset 0x60");
_Static_assert(offsetof(Z8FaceNpV2Header, lm5_head_off) == 0x64u, "lm5_head_off +0x64");
_Static_assert(offsetof(Z8FaceNpV2Header, lm5_head_bytes) == 0x68u, "lm5_head_bytes +0x68");
_Static_assert(offsetof(Z8FaceNpV2Header, lm5_out_rshift) == 0x6Cu, "lm5_out_rshift +0x6C");
_Static_assert(offsetof(Z8FaceNpV2Header, reserved_v2) == 0x70u, "reserved_v2 +0x70");

/*
 * Appended ARM64 5-Pt Landmark Refinement Head Blob (64B-aligned, exact 4,864 B):
 *   Folded Linear(240 -> 10) int16 weights + int32 bias -> sym rshift -> Q12 [0..4096]
 */
typedef struct z8_facenp_lm5_head_blob {
    int16_t  lm5_w[Z8_FACENP_V2_LM5_OUT_DIM][Z8_FACENP_V2_HEAD_IN_DIM]; /* 4,800 B */
    int32_t  lm5_bias[Z8_FACENP_V2_LM5_OUT_DIM];                        /*    40 B */
    uint8_t  pad[24];                                                   /*    24 B -> 4,864 B */
} Z8FaceNpLm5HeadBlob;

_Static_assert(sizeof(Z8FaceNpLm5HeadBlob) == 4864u, "Z8FaceNpLm5HeadBlob must be exact 4,864 B");
_Static_assert((sizeof(Z8FaceNpLm5HeadBlob) % 64u) == 0u, "Z8FaceNpLm5HeadBlob 64B aligned");

/* Exact canonical section layout for FACENP_V2_RAW.BIN & FACENP_V2.BIN */
#define Z8_FACENP_V2_CANON_STEM_OFF      0x000100u
#define Z8_FACENP_V2_CANON_REG1_OFF      0x000B40u
#define Z8_FACENP_V2_CANON_REG2_OFF      0x0841C0u
#define Z8_FACENP_V2_CANON_HEAD_OFF      0x0C7B40u
#define Z8_FACENP_V2_CANON_LM5_OFF       0x0CF480u
#define Z8_FACENP_V2_CANON_TOTAL_BYTES   0x0D0780u /* 853,888 B (833.875 KiB) */
#define Z8_FACENP_V2_WRAPPED_TOTAL_BYTES (64u + Z8_FACENP_V2_CANON_TOTAL_BYTES) /* 853,952 B */

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACENP_V2_ABI_H */
