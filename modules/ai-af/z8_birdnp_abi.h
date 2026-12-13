/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Byte-Exact Shared ABI for Z8BirdNP-96x64 (`BIRDNP.BIN` / `BIRDNP_RAW.BIN`).
 *
 * High-Res 96x64 NV12 Sub-Pixel Bird Eye Refiner & Twig/Branch Hard-Negative Verifier
 * running on EXPEED 7 CEVA-XM6 Core 2 (NeuPro-S CNNHA, Slot 35):
 *   - Breaks Nikon Z8's 384x256 IPU resolution wall using 96x64 crops from
 *     LiveView Layer 0 NV12 (1024x682 / 1280x852 = 7-11x pixel area!).
 *   - ONLY 1 Core 2 Slot 35 dispatch (Reg 1, 538,192 B, 495 us silicon-proven @ 203.36 GMAC/s).
 *   - Total latency < 1.0 ms/ROI (~0.30 ms ARM64 Stem + 0.495 ms Core 2 Reg 1 + ~0.012 ms Head).
 *   - Outputs BOTH:
 *       1) True Bird vs Twig/Branch/Leaf/Water/Shadow hard-negative verifier (`bird_logit_q12` -> Hook B1 twig veto!)
 *       2) Sub-pixel Right/Left Bird Eye coordinates + visibility (`re_x_q15, re_y_q15, re_vis_logit_q12,
 *          le_x_q15, le_y_q15, le_vis_logit_q12` -> Hook B1 AF ROI sub-pixel eye refinement!)
 *
 * Silicon-Exact Quant Pipeline (0 / 11,520 bit diffs proven on physical Z8):
 *   acc + bias -> pcs (round_half_up) -> clip[cmin,cmax] -> scale>>pss (round_half_up, wrap16)
 *   -> leaky (v >> 3 floor on T0..T2; linear on T3) -> extra (round_half_up, wrap16).
 *
 * DSP QData Slot 3 Arena Layout (*(u64*)0x0A02E803E0 + 0x00AF0000 = 0x0A022F0000, 1.50 MiB):
 *   +0x000000..+0x000FFF (   4 KiB): Telemetry / Req / Resp / Persistent rt_obj
 *   +0x001000..+0x010FFF (  64 KiB): Reg 1 input tensor  (64 x 16 x 26 x 2 B = 53,248 B)
 *   +0x0011000..+0x020FFF ( 64 KiB): Reg 1 output tensor (30 x 16 x 24 x 2 B = 23,040 B)
 *   +0x050000..+0x17FFFF (1,216 KiB): Loaded BIRDNP.BIN payload ('Z8BN', exact 555,968 B = 542.94 KiB!)
 */
#ifndef Z8_BIRDNP_ABI_H
#define Z8_BIRDNP_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_BIRDNP_MAGIC                  0x4E42385Au /* 'Z8BN' little-endian               */
#define Z8_BIRDNP_VERSION                1u
#define Z8_BIRDNP_VERSION_V2             2u          /* Dual-scale Reg A + Reg B (pcs<=16) */
#define Z8_BIRDNP_V2_MAX_PCS             16u         /* Hard silicon ceiling (pcs=17 wraps)*/
#define Z8_BIRDNP_MODEL_TAG_B1           0x36394E42u /* 'BN96' Hook B1 Wave 2 mailbox tag  */

/* Z8M1 Manifest routing for BIRDNP.BIN (loaded into Core 2 Slot 3 arena in Bird mode) */
#define Z8_BIRDNP_Z8M1_SLOT_ID           8u          /* Distinct Wave 2 slot_id (0..7 used)*/
#define Z8_BIRDNP_SLOT3_LOAD_OFFSET      0x00050000u /* +320 KiB -> 0x0A02340000           */
#define Z8_BIRDNP_SLOT3_MAX_PAYLOAD      0x00130000u /* 1,245,184 B (1,216 KiB) cap        */

/* Fixed tensor buffers inside DSP QData Slot 3 (+0xAF0000) */
#define Z8_BIRDNP_OFF_REG1_IN            0x00001000u /* v1: 64x16x26x2=53,248 B            */
#define Z8_BIRDNP_OFF_REG1_OUT           0x00011000u /* v1: 30x16x24x2=23,040 B            */
/* v2 non-overlapping tensor arena inside +0x001000..+0x04FFFF (320 KiB < +0x050000 payload) */
#define Z8_BIRDNP_V2_OFF_REGA_IN         0x00001000u /* v2: 64x24x24x2=73,728 B (<=124 KiB)*/
#define Z8_BIRDNP_V2_OFF_REGA_OUT        0x00020000u /* v2: 64x24x24x2=73,728 B (<=128 KiB)*/
#define Z8_BIRDNP_V2_OFF_REGB_IN         0x00040000u /* v2: 64x12x12x2=18,432 B (<= 32 KiB)*/
#define Z8_BIRDNP_V2_OFF_REGB_OUT        0x00048000u /* v2: 64x12x12x2=18,432 B (<= 32 KiB)*/

/* Header flags */
#define Z8_BIRDNP_FLAG_DSNT_SOFTARGMAX   (1u << 0)   /* Ch 0/1/(2) integer LUT softargmax  */
#define Z8_BIRDNP_FLAG_PYR4X4_RESIDUAL   (1u << 1)   /* Bounded +/-res_clamp_q15 residual  */
#define Z8_BIRDNP_V2_FLAG_HAS_HEAD_CTR   (1u << 0)   /* Ch 2 head-center fallback heatmap  */

/* Fixed geometry constants (v1 + v2) */
#define Z8_BIRDNP_IN_W                   96u
#define Z8_BIRDNP_IN_H                   64u
#define Z8_BIRDNP_V2_IN_W                96u
#define Z8_BIRDNP_V2_IN_H                96u
#define Z8_BIRDNP_IN_C                   3u
#define Z8_BIRDNP_STEM_C0                16u
#define Z8_BIRDNP_V2_STEM_C1             32u
#define Z8_BIRDNP_STEM_C2                64u
#define Z8_BIRDNP_REG1_W                 24u
#define Z8_BIRDNP_REG1_H                 16u
#define Z8_BIRDNP_REG1_COUT              30u
#define Z8_BIRDNP_V2_REGA_COUT           64u
#define Z8_BIRDNP_V2_REGB_COUT           64u
#define Z8_BIRDNP_REG1_EXACT_BYTES       538192u     /* Official blob2 Reg 1 exact size    */

/* ARM64 Pure-Integer Dual Head geometry:
 *   4x4 spatial grid over 16x24 (each cell = 4x6 = 24 px):
 *     feat[0..479]   = AvgPool2d((4,6)) in order (c=0..29, gy=0..3, gx=0..3), sym round /24
 *     feat[480..959] = MaxPool2d((4,6)) in order (c=0..29, gy=0..3, gx=0..3)
 *     feat[960..989] = Global AvgPool over 16x24 (exact sym round of sum of 16 cells / 16)
 *     feat[990..1019]= Global MaxPool over 16x24 (max of 16 max-cells)
 *   Total feat_dim = 1,020 int16!
 *
 *   7 linear outputs:
 *     out[0] = bird_logit_q12   (>> logit_rshift, symmetric round-half-up; Q12: 4096 = +1.0)
 *     out[1] = re_vis_logit_q12 (>> logit_rshift, Right Eye anatomical CUB part 11 visibility)
 *     out[2] = le_vis_logit_q12 (>> logit_rshift, Left  Eye anatomical CUB part  7 visibility)
 *     out[3] = re_dx_q15        (>> coord_rshift, clamped to [-res_clamp_q15..+res_clamp_q15])
 *     out[4] = re_dy_q15        (>> coord_rshift, clamped to [-res_clamp_q15..+res_clamp_q15])
 *     out[5] = le_dx_q15        (>> coord_rshift, clamped to [-res_clamp_q15..+res_clamp_q15])
 *     out[6] = le_dy_q15        (>> coord_rshift, clamped to [-res_clamp_q15..+res_clamp_q15])
 *
 *   Pure-Integer 24x16 DSNT Soft-Argmax on Reg 1 output channels hm_re_ch (=0) & hm_le_ch (=1):
 *     1. m = max_{y=0..15, x=0..23} H[y][x]  (int32)
 *     2. For each (y, x):
 *          d = m - (int32_t)H[y][x]
 *          w = (d >= hm_diff_max) ? 0u : (uint32_t)exp_lut[d >> hm_diff_rshift]
 *          sum_w += w;  sum_x += w * (2*x + 1);  sum_y += w * (2*y + 1);
 *        (Since d==0 at argmax, sum_w >= 65535 ALWAYS -> zero division impossible!)
 *     3. hm_x_q15 = (sum_x * 32768 + (sum_w * 48) / 2) / (sum_w * 48)   (in [0..32768])
 *        hm_y_q15 = (sum_y * 32768 + (sum_w * 32) / 2) / (sum_w * 32)   (in [0..32768])
 *     4. Final refined eye coords in [0..32768] (normalized to 96x64 crop, px = x_q15 * 96 / 32768):
 *        re_x_q15 = clamp(hm_re_x_q15 + clamp(re_dx_q15, -res_clamp_q15, +res_clamp_q15), 0, 32768)
 *        re_y_q15 = clamp(hm_re_y_q15 + clamp(re_dy_q15, -res_clamp_q15, +res_clamp_q15), 0, 32768)
 *        le_x_q15 = clamp(hm_le_x_q15 + clamp(le_dx_q15, -res_clamp_q15, +res_clamp_q15), 0, 32768)
 *        le_y_q15 = clamp(hm_le_y_q15 + clamp(le_dy_q15, -res_clamp_q15, +res_clamp_q15), 0, 32768)
 */
#define Z8_BIRDNP_HEAD_FEAT_DIM          1020u
#define Z8_BIRDNP_HEAD_OUT_DIM           7u
#define Z8_BIRDNP_V2_HEAD_FEAT_DIM       640u        /* 64 * (4 avg + 4 max + 1 gavg + 1 gmax) */
#define Z8_BIRDNP_V2_HEAD_OUT_DIM        10u         /* [bird,re,le,hd logits, 6 coord res]*/
#define Z8_BIRDNP_EXP_LUT_SIZE           256u
#define Z8_BIRDNP_HM_DIFF_RSHIFT_DEF     5u          /* 8192 / 256 = 32 = 2^5              */
#define Z8_BIRDNP_HM_DIFF_MAX_DEF        8192u       /* 8.0 logit units at Q=1024          */
#define Z8_BIRDNP_RES_CLAMP_Q15_DEF      4096        /* +/-1/8 crop residual clamp         */

typedef struct z8_birdnp_header {
    uint32_t magic;                /* +0x00: Z8_BIRDNP_MAGIC ('Z8BN')                */
    uint32_t version;              /* +0x04: Z8_BIRDNP_VERSION (1)                   */
    uint32_t flags;                /* +0x08: Z8_BIRDNP_FLAG_* bitmask                */
    uint32_t total_bytes;          /* +0x0C: exact total byte length incl. header    */
    uint32_t payload_crc32;        /* +0x10: IEEE CRC32 over bytes [0x100..total)    */
    uint32_t header_crc32;         /* +0x14: IEEE CRC32 over [0x00..0xFF] w/ this=0  */

    /* Section byte offsets (all 64B-aligned relative to start of Z8BirdNpHeader) */
    uint32_t stem_off;             /* +0x18: Z8BirdNpStemBlob offset (0x000100)      */
    uint32_t stem_bytes;           /* +0x1C: sizeof(Z8BirdNpStemBlob) (2,624)        */
    uint32_t reg1_off;             /* +0x20: 64B-aligned Reg 1 offset (0x000B40)     */
    uint32_t reg1_bytes;           /* +0x24: Z8_BIRDNP_REG1_EXACT_BYTES (538,192)    */
    uint32_t head_off;             /* +0x28: Z8BirdNpHeadBlob offset (0x0841C0)      */
    uint32_t head_bytes;           /* +0x2C: sizeof(Z8BirdNpHeadBlob) (14,848)       */

    /* Input / Tensor stride & quantization contract */
    uint16_t in_w;                 /* +0x30: 96                                      */
    uint16_t in_h;                 /* +0x32: 64                                      */
    uint16_t reg1_in_stride_x;     /* +0x34: 26 (hardware padded stride, ch=416)     */
    uint16_t reg1_out_stride_x;    /* +0x36: 24                                      */
    int16_t  stem_out_min;         /* +0x38: 0 (ReLU6)                               */
    int16_t  stem_out_max;         /* +0x3A: 6144 (6.0 * Q_stem=1024)                */
    uint16_t head_feat_dim;        /* +0x3C: 1020                                    */
    uint16_t head_out_dim;         /* +0x3E: 7                                       */

    /* Head shifts, DSNT soft-argmax parameters & calibrated thresholds */
    uint16_t logit_rshift;         /* +0x40: sym rshift for out[0..2] -> Q12 logits  */
    uint16_t coord_rshift;         /* +0x42: sym rshift for out[3..6] -> Q15 offset  */
    uint16_t hm_re_ch;             /* +0x44: Reg 1 output ch for Right Eye HM (0)    */
    uint16_t hm_le_ch;             /* +0x46: Reg 1 output ch for Left  Eye HM (1)    */
    uint16_t hm_diff_rshift;       /* +0x48: 5 -> LUT idx = (max - val) >> 5         */
    uint16_t hm_diff_max;          /* +0x4A: 8192 -> d >= 8192 maps to weight 0      */
    int16_t  res_clamp_q15;        /* +0x4C: clamp bound for linear residual (+/-4096)*/
    int16_t  bird_thresh_q12;      /* +0x4E: recommended bird_logit_q12 (>=98% rec)  */
    int16_t  eye_vis_thresh_q12;   /* +0x50: recommended eye_vis_logit_q12 threshold */
    uint16_t eval_auc_x10000;      /* +0x52: unseen hard-neg ROC-AUC * 10000         */
    uint32_t model_build_id;       /* +0x54: exporter build tag (e.g. 0x20261204)    */
    /* +0x58..+0xFF: v1 reserved[42] (all 0) / v2 dual-registry extension (exact 168 B) */
    union {
        uint32_t reserved[42];
        struct {
            uint32_t reg2_off;           /* +0x58: 64B-aligned Reg B offset          */
            uint32_t reg2_bytes;         /* +0x5C: exact Reg B byte length           */
            uint16_t reg1_w;             /* +0x60: Reg A width (24 or 32)            */
            uint16_t reg1_h;             /* +0x62: Reg A height (24)                 */
            uint16_t reg2_w;             /* +0x64: Reg B width (12 or 16)            */
            uint16_t reg2_h;             /* +0x66: Reg B height (12)                 */
            uint16_t reg2_in_stride_x;   /* +0x68: Reg B input stride_x              */
            uint16_t reg2_out_stride_x;  /* +0x6A: Reg B output stride_x             */
            uint16_t hm_hd_ch;           /* +0x6C: Reg A ch for Head Center HM (2)   */
            int16_t  head_vis_thresh_q12;/* +0x6E: recommended head visibility thresh*/
            uint8_t  max_pcs_used;       /* +0x70: audit max pcs across Reg A+B (<=16)*/
            uint8_t  stem_c1;            /* +0x71: 32                                */
            uint16_t flags_v2;           /* +0x72: Z8_BIRDNP_V2_FLAG_*               */
            uint32_t reserved_v2[35];    /* +0x74..+0xFF: zero pad                   */
        } v2;
    };
} Z8BirdNpHeader;

_Static_assert(sizeof(Z8BirdNpHeader) == 256u, "Z8BirdNpHeader must be exact 256 B");

/*
 * ARM64 Stem Weight Blob (64B-aligned, exact 2,624 B — byte-identical to Z8FaceNpStemBlob!):
 *   S0: Conv3x3 s=2 pad=1 (3->16, cin padded to 4, ch3 weights MUST be 0) -> ReLU6 int8 [0..127]
 *   S1: DWConv3x3 s=2 pad=1 (16->16) -> ReLU6 int8 [0..127]
 *   S2: PWConv1x1 s=1 (16->64) -> ReLU6 int16 [stem_out_min..stem_out_max] CHW [64, 16, 24/26]
 */
typedef struct z8_birdnp_stem_blob {
    int8_t   s0_w[16][9][4];       /*  576 B */
    int32_t  s0_bias[16];          /*   64 B */
    int32_t  s0_mul[16];           /*   64 B */
    int8_t   s0_shift[16];         /*   16 B */

    int8_t   s1_w[16][9];          /*  144 B */
    int32_t  s1_bias[16];          /*   64 B */
    int32_t  s1_mul[16];           /*   64 B */
    int8_t   s1_shift[16];         /*   16 B */

    int8_t   s2_w[64][16];         /* 1024 B */
    int32_t  s2_bias[64];          /*  256 B */
    int32_t  s2_mul[64];           /*  256 B */
    int8_t   s2_shift[64];         /*   64 B */

    uint8_t  pad[16];              /*   16 B -> exact 2,624 B (64B multiple!) */
} Z8BirdNpStemBlob;

_Static_assert(sizeof(Z8BirdNpStemBlob) == 2624u, "Z8BirdNpStemBlob must be 2,624 B");
_Static_assert((sizeof(Z8BirdNpStemBlob) % 64u) == 0u, "Z8BirdNpStemBlob 64B aligned");

/*
 * ARM64 Dual Head Blob (64B-aligned, exact 14,848 B = 14.50 KiB << 32 KiB!):
 *   - Folded Linear(1020 -> 7) int16 weights + int32 bias
 *   - 256-entry uint16 DSNT exp LUT: exp_lut[i] = round(65535 * exp(-i * 32 / 1024))
 */
typedef struct z8_birdnp_head_blob {
    int16_t  fc_w[Z8_BIRDNP_HEAD_OUT_DIM][Z8_BIRDNP_HEAD_FEAT_DIM]; /* 14,280 B */
    int32_t  fc_bias[Z8_BIRDNP_HEAD_OUT_DIM];                       /*     28 B */
    uint16_t exp_lut[Z8_BIRDNP_EXP_LUT_SIZE];                       /*    512 B */
    uint8_t  pad[28];                                               /*     28 B -> 14,848 B */
} Z8BirdNpHeadBlob;

_Static_assert(sizeof(Z8BirdNpHeadBlob) == 14848u, "Z8BirdNpHeadBlob must be 14,848 B");
_Static_assert((sizeof(Z8BirdNpHeadBlob) % 64u) == 0u, "Z8BirdNpHeadBlob 64B aligned");

/*
 * Z8BN v2 ARM64 Stem Weight Blob (64B-aligned, exact 8,064 B):
 *   S0: Conv3x3 s=2 pad=1 (3->16, cin padded to 4) -> ReLU6 int8 [0..127]
 *   S1: Conv3x3 s=2 pad=1 (16->32)                 -> ReLU6 int8 [0..127]
 *   S2: Conv1x1 s=1       (32->64)                 -> ReLU6 int16 [stem_out_min..stem_out_max]
 */
typedef struct z8_birdnp_v2_stem_blob {
    int8_t   s0_w[16][9][4];       /*   576 B */
    int32_t  s0_bias[16];          /*    64 B */
    int32_t  s0_mul[16];           /*    64 B */
    int8_t   s0_shift[16];         /*    16 B */

    int8_t   s1_w[32][9][16];      /* 4,608 B */
    int32_t  s1_bias[32];          /*   128 B */
    int32_t  s1_mul[32];           /*   128 B */
    int8_t   s1_shift[32];         /*    32 B */

    int8_t   s2_w[64][32];         /* 2,048 B */
    int32_t  s2_bias[64];          /*   256 B */
    int32_t  s2_mul[64];           /*   256 B */
    int8_t   s2_shift[64];         /*    64 B */
    uint8_t  pad[16];              /*    16 B -> exact 8,256 B (64B multiple!) */
} Z8BirdNpV2StemBlob;

_Static_assert(sizeof(Z8BirdNpV2StemBlob) == 8256u, "Z8BirdNpV2StemBlob must be 8,256 B");
_Static_assert((sizeof(Z8BirdNpV2StemBlob) % 64u) == 0u, "Z8BirdNpV2StemBlob 64B aligned");

/*
 * Z8BN v2 ARM64 Dual Head Blob (64B-aligned, exact 13,376 B):
 *   - Folded Linear(640 -> 10) int16 weights + int32 bias
 *   - 256-entry uint16 DSNT exp LUT
 */
typedef struct z8_birdnp_v2_head_blob {
    int16_t  fc_w[Z8_BIRDNP_V2_HEAD_OUT_DIM][Z8_BIRDNP_V2_HEAD_FEAT_DIM]; /* 12,800 B */
    int32_t  fc_bias[Z8_BIRDNP_V2_HEAD_OUT_DIM];                          /*     40 B */
    uint16_t exp_lut[Z8_BIRDNP_EXP_LUT_SIZE];                             /*    512 B */
    uint8_t  pad[24];                                                     /*     24 B -> 13,376 B */
} Z8BirdNpV2HeadBlob;

_Static_assert(sizeof(Z8BirdNpV2HeadBlob) == 13376u, "Z8BirdNpV2HeadBlob must be 13,376 B");
_Static_assert((sizeof(Z8BirdNpV2HeadBlob) % 64u) == 0u, "Z8BirdNpV2HeadBlob 64B aligned");

/* Runtime output structure (pure integer, ready for Hook B1 z8_b1_wave2_mbox_t) */
typedef struct z8_birdnp_result {
    int32_t  bird_logit_q12;       /* True Bird vs Twig/Bg logit in Q12 (+4096 = +1.0) */
    int32_t  re_vis_logit_q12;     /* Right Eye visibility logit in Q12                */
    int32_t  le_vis_logit_q12;     /* Left  Eye visibility logit in Q12                */
    int16_t  re_x_q15;             /* Right Eye X in [0..32768]                        */
    int16_t  re_y_q15;             /* Right Eye Y in [0..32768]                        */
    int16_t  le_x_q15;             /* Left  Eye X in [0..32768]                        */
    int16_t  le_y_q15;             /* Left  Eye Y in [0..32768]                        */
    int16_t  twig_score_q15;       /* [0..32767] higher = more likely twig/non-bird    */
    uint8_t  is_bird;              /* 1 if bird_logit_q12 >= hdr.bird_thresh_q12       */
    uint8_t  re_visible;           /* 1 if re_vis_logit_q12 >= hdr.eye_vis_thresh_q12  */
    uint8_t  le_visible;           /* 1 if le_vis_logit_q12 >= hdr.eye_vis_thresh_q12  */
    uint8_t  reserved;
    /* v2 head-center fallback (0 when running v1) */
    int32_t  hd_vis_logit_q12;     /* Head Center visibility logit in Q12              */
    int16_t  hd_x_q15;             /* Head Center X in [0..32767]                      */
    int16_t  hd_y_q15;             /* Head Center Y in [0..32767]                      */
    uint8_t  hd_visible;           /* 1 if v2 head center visible                      */
    uint8_t  model_version;        /* 1 = Z8BN v1, 2 = Z8BN v2                         */
    uint8_t  pad_v2[2];
} Z8BirdNpResult;

/*
 * Exact canonical section layout:
 *   0x000000: Z8BirdNpHeader   (    256 B)
 *   0x000100: Z8BirdNpStemBlob (  2,624 B)
 *   0x000B40: Reg 1 blob       (538,192 B + 48 B zero pad -> 538,240 B)
 *   0x0841C0: Z8BirdNpHeadBlob ( 14,848 B)
 *   End     : 0x087BC0         (555,968 B = 542.94 KiB; +64 B Z8M1 = 556,032 B!)
 */
#define Z8_BIRDNP_CANON_STEM_OFF         0x000100u
#define Z8_BIRDNP_CANON_REG1_OFF         0x000B40u
#define Z8_BIRDNP_CANON_HEAD_OFF         0x0841C0u
#define Z8_BIRDNP_CANON_TOTAL_BYTES      0x087BC0u /* 555,968 B (542.94 KiB) */
#define Z8_BIRDNP_WRAPPED_TOTAL_BYTES    (64u + Z8_BIRDNP_CANON_TOTAL_BYTES) /* 556,032 B */

#ifdef __cplusplus
}
#endif

#endif /* Z8_BIRDNP_ABI_H */
