/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Byte-Exact Shared ABI for Z8FaceNet-NeuPro-XL (`FACENP.BIN`).
 *
 * FROZEN CONTRACT shared between:
 *   - Track 1: GPU Bit-Exact NeuPro-S QAT Exporter
 *   - Track 2: r8-ultimate Bare-Metal EL1 + CEVA-XM6 Core 2 Slot 35 Firmware
 *
 * Hardware Proven on Physical Nikon Z8 (EXPEED 7, 2026-12-03):
 *   - Reg 1 (blob2_vehicle 0x41780, 538,192 B, 4 layers 64->64->128->128->30 @ 24x16):
 *       495 us (203.36 GMAC/s), 0 / 11,520 bit diffs vs exact 0-LSB silicon oracle.
 *   - Reg 2 (blob2_vehicle 0xC4E00, 276,848 B, 4 layers 64->64->64->96->30 @ 12x8):
 *       same 0x5AA5A55A CNNHA format & 6D weight layout [cout//4, cin//4, kh, kw, 4, 4].
 *   - Quant pipeline (0 / 36,096 bit diffs on silicon):
 *       acc + bias -> pcs (round_half_up) -> clip[cmin,cmax] -> scale>>pss (round_half_up, wrap16)
 *       -> leaky (v >> 3 floor if act=0x200 / reg_f4=0x2F001010) -> extra (round_half_up, wrap16).
 *
 * DSP QData Slot 3 Arena Layout (*(u64*)0x0A02E803E0 + 0x00AF0000 = 0x0A022F0000, 1.50 MiB):
 *   +0x000000..+0x000FFF (  4 KiB): Telemetry / Z8Xm6ReidReq / Resp / AsyncSlot / Persistent rt_obj
 *   +0x001000..+0x010FFF ( 64 KiB): Reg 1 input tensor  (64 x 16 x 24 x 2B = 49,152 B; 26-col safe 53,248 B)
 *   +0x011000..+0x020FFF ( 64 KiB): Reg 1 output tensor (30 x 16 x 24 x 2B = 23,040 B)
 *   +0x021000..+0x028FFF ( 32 KiB): Reg 2 input tensor  (64 x  8 x 12 x 2B = 12,288 B)
 *   +0x029000..+0x030FFF ( 32 KiB): Reg 2 output tensor (30 x  8 x 12 x 2B =  5,760 B)
 *   +0x031000..+0x04FFFF (124 KiB): Reserved / probe spare
 *   +0x050000..+0x17FFFF (1,216 KiB): Loaded FACENP.BIN payload ('Z8NP' container, ~850 KiB!)
 */
#ifndef Z8_FACENP_ABI_H
#define Z8_FACENP_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_FACENP_MAGIC                 0x504E385Au /* 'Z8NP' little-endian               */
#define Z8_FACENP_VERSION               1u
#define Z8_FACENP_V2_VERSION            2u          /* Wave 2 dual Re-ID + 5-pt LM head   */
#define Z8_FACENP_V2_MODEL_TAG_B1       0x36394E46u /* 'FN96' Hook B1 Wave 2 mailbox tag  */
#define Z8_FACENP_V2_FLAG_HAS_LM5_HEAD  (1u << 0)   /* Appended 4,864 B 5-pt LM head      */
#define Z8_FACENP_V2_LM5_OUT_DIM        10u         /* [le_x,le_y, re_x,re_y, nose, lm, rm] */

/* Target offset inside DSP QData Slot 3 (+0xAF0000) where 'Z8NP' payload is committed */
#define Z8_FACENP_SLOT3_LOAD_OFFSET     0x00050000u /* +320 KiB -> 0x0A02340000           */
#define Z8_FACENP_SLOT3_MAX_PAYLOAD     0x00130000u /* 1,245,184 B (1,216 KiB) cap        */

/* Fixed tensor buffers inside DSP QData Slot 3 (+0xAF0000) for Core 2 Slot 35 execution */
#define Z8_FACENP_OFF_REG1_IN           0x00001000u /* 64 x 16 x 24 x 2 B = 49,152 B      */
#define Z8_FACENP_OFF_REG1_OUT          0x00011000u /* 30 x 16 x 24 x 2 B = 23,040 B      */
#define Z8_FACENP_OFF_REG2_IN           0x00021000u /* 64 x  8 x 12 x 2 B = 12,288 B      */
#define Z8_FACENP_OFF_REG2_OUT          0x00029000u /* 30 x  8 x 12 x 2 B =  5,760 B      */

/* Fixed geometry constants */
#define Z8_FACENP_IN_W                  96u
#define Z8_FACENP_IN_H                  64u
#define Z8_FACENP_IN_C                  3u
#define Z8_FACENP_STEM_C0               16u
#define Z8_FACENP_STEM_C2               64u
#define Z8_FACENP_REG1_W                24u
#define Z8_FACENP_REG1_H                16u
#define Z8_FACENP_REG1_COUT             30u
#define Z8_FACENP_REG2_W                12u
#define Z8_FACENP_REG2_H                8u
#define Z8_FACENP_REG2_COUT             30u
#define Z8_FACENP_HEAD_IN_DIM           240u        /* 30*(2*2) avg + 30*(2*2) max        */
#define Z8_FACENP_EMB_DIM               64u

#define Z8_FACENP_REG1_EXACT_BYTES      538192u     /* Official blob2 Reg 1 exact size    */
#define Z8_FACENP_REG2_EXACT_BYTES      276848u     /* Official blob2 Reg 2 exact size    */

/*
 * Exact 256 B 64B-aligned container header at offset 0 of FACENP.BIN payload
 * (immediately following the optional 64 B 'Z8M1' Z8AiManifestHdr on SD card).
 *
 * Pure-integer TFLite SQRDMULH convention for ARM64 Stem (matches Team 2 A1a):
 *   For any int32 accumulator `acc` + int32 `bias[c]`:
 *     left  = (shift[c] > 0) ? shift[c] : 0
 *     right = (shift[c] < 0) ? -shift[c] : 0
 *     v = sqrdmulh_q31(acc << left, mul[c])
 *     v = rounding_divide_by_pot(v, right)   (exact round-to-nearest-half-away)
 *     v = clamp(v, qmin, qmax)
 *
 * Stem input convention (matches Z8FaceNet-NeuPro-XL 96x64 conformal warp):
 *   uint8 RGB pixels [0..255] -> int8 x_in = (int8_t)((int32_t)pix - 128) in [-128..+127].
 *   Layer S0: Conv3x3 s=2 pad=1 (3->16)  -> ReLU6 quantized to int8 [0..127]  (48x32x16)
 *   Layer S1: DWConv3x3 s=2 pad=1 (16)   -> ReLU6 quantized to int8 [0..127]  (24x16x16)
 *   Layer S2: PWConv1x1 s=1 (16->64)     -> ReLU6 quantized directly to int16
 *             [stem_out_min..stem_out_max] in CHW layout [64, 16, 24] (49,152 B)!
 *             (If reg1_in_stride_x == 26, rows are written with 26-col stride & cols 24..25 zeroed.)
 *
 * Zero-Weight Spatial Bridge (ARM64 scalar/NEON, 0 learnable weights):
 *   Input : Reg 1 output CHW int16 [30, 16, 24] (23,040 B)
 *   For each 2x2 block (y=0..7, x=0..11) and c=0..29:
 *     m = max(p00, p01, p10, p11)
 *     s = p00 + p01 + p10 + p11
 *     a = (s >= 0) ? ((s + 2) >> 2) : -(((-s) + 2) >> 2)   (symmetric round-half-up /4)
 *     ch[0..29]  = clamp(m, bridge_clip_min, bridge_clip_max)
 *     ch[30..59] = clamp(a, bridge_clip_min, bridge_clip_max)
 *     ch[60..63] = clamp(ch[0..3], bridge_clip_min, bridge_clip_max)
 *   Then per-element optional rescale into Reg 2 input Q-scale:
 *     if bridge_mul != 16384 || bridge_shift != 0:
 *       v = (v * bridge_mul + half) >> (14 + bridge_shift)   (symmetric round-half-up)
 *       v = clamp(v, bridge_out_min, bridge_out_max)
 *   Output: Reg 2 input CHW int16 [64, 8, 12] (12,288 B; or padded stride if reg2_in_stride_x > 12).
 *
 * Spatial-Pyramid Head (ARM64 scalar/NEON):
 *   Input : Reg 2 output CHW int16 [30, 8, 12] (5,760 B)
 *   2x2 spatial grid of (4x6 = 24 pixels each): gy in {0,1} (rows 0..3 / 4..7), gx in {0,1} (cols 0..5 / 6..11)
 *   Feature vector feat[240] (int16):
 *     feat[0..119]   = AvgPool2d((4,6)) in order (c=0..29, gy=0..1, gx=0..1):
 *                      avg = (sum24 >= 0) ? ((sum24 + 12) / 24) : -(((-sum24) + 12) / 24)
 *     feat[120..239] = MaxPool2d((4,6)) in order (c=0..29, gy=0..1, gx=0..1)
 *   Folded Linear(240 -> 64) with int16 weights w_fc[64][240] & int32 bias_fc[64]:
 *     acc[j] = bias_fc[j] + sum_{k=0..239} ((int32_t)feat[k] * (int32_t)w_fc[j][k])
 *     val[j] = (head_rshift > 0) ? rounding_rshift_sym(acc[j], head_rshift) : acc[j]
 *   Exact integer L2-normalize val[0..63] -> int8 emb_q7[64] (norm ~ 127.0, identical to A1a / FACEGAL).
 */
typedef struct z8_facenp_header {
    uint32_t magic;                /* +0x00: Z8_FACENP_MAGIC ('Z8NP')                */
    uint32_t version;              /* +0x04: Z8_FACENP_VERSION (1)                   */
    uint32_t flags;                /* +0x08: reserved (0)                            */
    uint32_t total_bytes;          /* +0x0C: exact total byte length incl. header    */
    uint32_t payload_crc32;        /* +0x10: IEEE CRC32 over bytes [0x100..total)    */
    uint32_t header_crc32;         /* +0x14: IEEE CRC32 over [0x00..0xFF] w/ this=0  */

    /* Section byte offsets (all 64B-aligned relative to start of Z8FaceNpHeader) */
    uint32_t stem_off;             /* +0x18: Z8FaceNpStemBlob offset                 */
    uint32_t stem_bytes;           /* +0x1C: sizeof(Z8FaceNpStemBlob)                */
    uint32_t reg1_off;             /* +0x20: 64B-aligned offset of Reg 1 (538,192 B) */
    uint32_t reg1_bytes;           /* +0x24: Z8_FACENP_REG1_EXACT_BYTES (538,192)    */
    uint32_t reg2_off;             /* +0x28: 64B-aligned offset of Reg 2 (276,848 B) */
    uint32_t reg2_bytes;           /* +0x2C: Z8_FACENP_REG2_EXACT_BYTES (276,848)    */
    uint32_t head_off;             /* +0x30: Z8FaceNpHeadBlob offset                 */
    uint32_t head_bytes;           /* +0x34: sizeof(Z8FaceNpHeadBlob)                */

    /* Input / Tensor stride contract */
    uint16_t in_w;                 /* +0x38: 96                                      */
    uint16_t in_h;                 /* +0x3A: 64                                      */
    uint16_t reg1_in_stride_x;     /* +0x3C: 24 (or 26 if hardware padded stride)    */
    uint16_t reg1_out_stride_x;    /* +0x3E: 24                                      */
    uint16_t reg2_in_stride_x;     /* +0x40: 12 (or 14 if hardware padded stride)    */
    uint16_t reg2_out_stride_x;    /* +0x42: 12                                      */

    /* Stem S2 output clamp & Bridge integer rescale parameters */
    int16_t  stem_out_min;         /* +0x44: usually 0 (ReLU6)                       */
    int16_t  stem_out_max;         /* +0x46: e.g. 6 * Q_stem (e.g. 6144 or 12288)    */
    int16_t  bridge_clip_min;      /* +0x48: -6 * Q_reg1_out                         */
    int16_t  bridge_clip_max;      /* +0x4A: +6 * Q_reg1_out                         */
    int32_t  bridge_mul;           /* +0x4C: Q14 multiplier (16384 = 1.0x)           */
    int16_t  bridge_shift;         /* +0x50: extra right shift after >>14 (can be <0)*/
    int16_t  bridge_out_min;       /* +0x52: clamp min for Reg 2 int16 input         */
    int16_t  bridge_out_max;       /* +0x54: clamp max for Reg 2 int16 input         */
    uint16_t head_rshift;          /* +0x56: symmetric right shift before L2 norm    */

    /* Telemetry / provenance metadata */
    uint32_t model_build_id;       /* +0x58: exporter build tag                      */
    uint32_t qat_lfw_x100;         /* +0x5C: e.g. 9512 = 95.12%                      */
    int32_t  recommended_thresh_q15;/* +0x60: recommended cosine threshold in Q15    */

    /* Wave 2 v2 extension fields (+0x64..+0x6F, zero in v1 containers!) */
    uint32_t lm5_head_off;         /* +0x64: 0x0CF480 (v2) or 0 (v1)                 */
    uint32_t lm5_head_bytes;       /* +0x68: 4,864 (v2) or 0 (v1)                    */
    uint16_t lm5_out_rshift;       /* +0x6C: sym rshift int32 acc -> Q12 (v2)        */
    uint16_t lm5_nme_x100;         /* +0x6E: LFW 5-pt IOD NME * 100 (v2)             */
    uint32_t reserved[36];         /* +0x70..+0xFF: pad to exact 256 B (must be 0)   */
} Z8FaceNpHeader;

_Static_assert(sizeof(Z8FaceNpHeader) == 256u, "Z8FaceNpHeader must be exact 256 B");
_Static_assert(offsetof(Z8FaceNpHeader, lm5_head_off) == 0x64u, "lm5_head_off +0x64");
_Static_assert(offsetof(Z8FaceNpHeader, lm5_out_rshift) == 0x6Cu, "lm5_out_rshift +0x6C");
_Static_assert(offsetof(Z8FaceNpHeader, reserved) == 0x70u, "reserved +0x70");

/*
 * ARM64 Stem Weight Blob (64B-aligned, exact 2,688 B):
 *   S0: Conv3x3 s=2 (3->16, padded to 4 input channels [16][9][4] = 576 B)
 *   S1: DWConv3x3 s=2 (16->16, [16][9] = 144 B)
 *   S2: PWConv1x1 s=1 (16->64, [64][16] = 1,024 B)
 */
typedef struct z8_facenp_stem_blob {
    /* S0: Conv3x3 s=2 pad=1 (3->16), channel 3 weights MUST be 0 */
    int8_t   s0_w[16][9][4];       /*  576 B: [cout][ky*3+kx][cin_pad4]              */
    int32_t  s0_bias[16];          /*   64 B                                         */
    int32_t  s0_mul[16];           /*   64 B: Q31 TFLite multiplier                  */
    int8_t   s0_shift[16];         /*   16 B: signed shift (+left, -right)           */

    /* S1: DWConv3x3 s=2 pad=1 (16->16) */
    int8_t   s1_w[16][9];          /*  144 B: [c][ky*3+kx]                           */
    int32_t  s1_bias[16];          /*   64 B                                         */
    int32_t  s1_mul[16];           /*   64 B                                         */
    int8_t   s1_shift[16];         /*   16 B                                         */

    /* S2: PWConv1x1 s=1 (16->64) -> int16 CHW [64, 16, 24] */
    int8_t   s2_w[64][16];         /* 1024 B: [cout][cin]                            */
    int32_t  s2_bias[64];          /*  256 B                                         */
    int32_t  s2_mul[64];           /*  256 B                                         */
    int8_t   s2_shift[64];         /*   64 B                                         */

    uint8_t  pad[16];              /*   16 B -> exact 2,624 B (64B multiple!)        */
} Z8FaceNpStemBlob;

_Static_assert(sizeof(Z8FaceNpStemBlob) == 2624u, "Z8FaceNpStemBlob must be 2,624 B");
_Static_assert((sizeof(Z8FaceNpStemBlob) % 64u) == 0u, "Z8FaceNpStemBlob 64B aligned");

/*
 * ARM64 Spatial-Pyramid Head Blob (64B-aligned, exact 31,040 B):
 *   Folded Linear(240 -> 64) with int16 weights + int32 bias -> L2Norm -> Q7 int8[64]
 */
typedef struct z8_facenp_head_blob {
    int16_t  fc_w[64][240];        /* 30,720 B: [out_dim][in_dim]                    */
    int32_t  fc_bias[64];          /*    256 B                                       */
    uint8_t  pad[64];              /*     64 B -> exact 31,040 B (64B multiple!)     */
} Z8FaceNpHeadBlob;

_Static_assert(sizeof(Z8FaceNpHeadBlob) == 31040u, "Z8FaceNpHeadBlob must be 31,040 B");
_Static_assert((sizeof(Z8FaceNpHeadBlob) % 64u) == 0u, "Z8FaceNpHeadBlob 64B aligned");

/*
 * Wave 2 Appended 5-Pt Landmark Refinement Head Blob (64B-aligned, exact 4,864 B):
 *   Folded Linear(240 -> 10) int16 weights + int32 bias -> sym rshift -> Q12 [0..4096]
 */
typedef struct z8_facenp_lm5_head_blob {
    int16_t  lm5_w[Z8_FACENP_V2_LM5_OUT_DIM][Z8_FACENP_HEAD_IN_DIM]; /* 4,800 B */
    int32_t  lm5_bias[Z8_FACENP_V2_LM5_OUT_DIM];                     /*    40 B */
    uint8_t  pad[24];                                                /*    24 B -> 4,864 B */
} Z8FaceNpLm5HeadBlob;

_Static_assert(sizeof(Z8FaceNpLm5HeadBlob) == 4864u, "Z8FaceNpLm5HeadBlob must be 4,864 B");
_Static_assert((sizeof(Z8FaceNpLm5HeadBlob) % 64u) == 0u, "Z8FaceNpLm5HeadBlob 64B aligned");

/*
 * Exact canonical section layout:
 *   v1 total = 849,024 B (0x0CF480); v2 total = 853,888 B (0x0D0780)
 *   0x000000: Z8FaceNpHeader      (    256 B)
 *   0x000100: Z8FaceNpStemBlob    (  2,624 B)
 *   0x000B40: Reg 1 blob          (538,192 B + 48 B pad)
 *   0x0841C0: Reg 2 blob          (276,848 B + 16 B pad)
 *   0x0C7B40: Z8FaceNpHeadBlob    ( 31,040 B)
 *   0x0CF480: Z8FaceNpLm5HeadBlob (  4,864 B, v2 only)
 */
#define Z8_FACENP_CANON_STEM_OFF        0x000100u
#define Z8_FACENP_CANON_REG1_OFF        0x000B40u
#define Z8_FACENP_CANON_REG2_OFF        0x0841C0u
#define Z8_FACENP_CANON_HEAD_OFF        0x0C7B40u
#define Z8_FACENP_CANON_TOTAL_BYTES     0x0CF480u /* 849,024 B (v1) */
#define Z8_FACENP_V2_CANON_LM5_OFF      0x0CF480u
#define Z8_FACENP_V2_CANON_TOTAL_BYTES  0x0D0780u /* 853,888 B (v2) */

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACENP_ABI_H */
