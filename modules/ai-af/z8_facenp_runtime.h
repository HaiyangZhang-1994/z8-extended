/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Z8FaceNet-NeuPro-XL (`FACENP.BIN`) Bare-Metal EL1 Runtime Public Interface.
 *
 * Strictly honors `z8_facenp_abi.h`:
 *   - ARM64 Stem (S0 Conv3x3 s=2 3->16, S1 DWConv3x3 s=2 16->16, S2 PWConv1x1 16->64 -> int16 CHW)
 *   - Core 2 Slot 35 NeuPro-S CNNHA Reg 1 (24x16, 4 layers, 538,192 B)
 *   - ARM64 Zero-Weight Spatial Bridge (24x16x30 -> 12x8x64 int16 CHW)
 *   - Core 2 Slot 35 NeuPro-S CNNHA Reg 2 (12x8, 4 layers, 276,848 B)
 *   - ARM64 Spatial-Pyramid Head (12x8x30 -> 240 -> Linear 240->64 -> isqrt L2Norm -> Q7 int8[64])
 *
 * Hard No-Fenestra Pure EL1 invariants:
 *   - 100% pure-integer scalar C11 (-mgeneral-regs-only -mstrict-align -Oz)
 *   - ZERO FP, ZERO SIMD, ZERO Q-spills, ZERO writable .data/.bss, ZERO libc calls
 */
#ifndef Z8_FACENP_RUNTIME_H
#define Z8_FACENP_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "z8_facenp_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Caller-backed scratch required by z8_facenp_run_stem():
 *   S0 output: 48 * 32 * 16 = 24,576 B
 *   S1 output: 24 * 16 * 16 =  6,144 B
 *   Total    : 30,720 B (fits cleanly inside Z8_A1A_SCRATCH_BYTES = 40,960 B!) */
#define Z8_FACENP_STEM_SCRATCH_BYTES    30720u

/* Error codes returned by z8_facenp_* APIs (0 = OK) */
#define Z8_FACENP_OK                    0
#define Z8_FACENP_ERR_BAD_ARG          -1
#define Z8_FACENP_ERR_BAD_MAGIC        -2
#define Z8_FACENP_ERR_BAD_HDR_CRC      -3
#define Z8_FACENP_ERR_BAD_PAY_CRC      -4
#define Z8_FACENP_ERR_BAD_LAYOUT       -5
#define Z8_FACENP_ERR_BAD_REG_MAGIC    -6
#define Z8_FACENP_ERR_SCRATCH_SMALL    -7
#define Z8_FACENP_ERR_DSP_DISPATCH     -8

/* Abstract DSP execution callbacks (NULL in bare-metal uses Core 2 Slot 35 driver) */
typedef struct z8_facenp_dsp_ops {
    /* Execute one 0x5AA5A55A NeuPro-S registry on Core 2 Slot 35 (returns 0 on OK).
     * `reg_idx` is 1 for Reg 1 (24x16) and 2 for Reg 2 (12x8). */
    int (*run_registry)(
        void     *user,
        uint32_t  reg_idx,
        uint32_t  reg_dsp_va,
        uint32_t  in_dsp_va,
        uint32_t  out_dsp_va,
        const void *reg_arm_va,
        uint32_t  reg_bytes,
        const int16_t *in_arm_va,
        uint32_t  in_bytes,
        int16_t  *out_arm_va,
        uint32_t  out_bytes
    );
    /* Optional cache clean+invalidate before/after DSP DMA (NULL = bare-metal CIVAC) */
    void (*dcache_civac)(void *user, void *addr, uint32_t bytes);
    void *user;
} z8_facenp_dsp_ops_t;

/* Pure-integer IEEE 802.3 CRC32 (matches zlib.crc32 & z8_ai_crc32_buf) */
uint32_t z8_facenp_crc32(const uint8_t *buf, uint32_t len);

/* Fast O(1) header-only validation (< 5 us on Cortex-A53): verifies magic, version,
 * total_bytes == bytes, 256 B header_crc32, all 4 section bounds/alignment, and both
 * Reg 1 / Reg 2 0x5AA5A55A registry magic words. Used on the per-face inference hot path
 * after z8_ai_async_loader has already verified full 849 KB payload_crc32 at commit time. */
int z8_facenp_validate_header_fast(const void *buf, uint32_t bytes);

/* Validate full 'Z8NP' container header, header CRC32, payload CRC32, section bounds,
 * and NeuPro-S 0x5AA5A55A magic words in both Reg 1 and Reg 2. Returns 0 on OK. */
int z8_facenp_validate_container(const void *buf, uint32_t bytes);

/* Pure-integer ARM64 Stem:
 *   in_96x64x3 [64, 96, 3] int8 (RGB - 128)
 *   -> S0 Conv3x3 s=2 -> S1 DWConv3x3 s=2 -> S2 PWConv1x1
 *   -> out_reg1_in CHW int16 [64, 16, hdr->reg1_in_stride_x] (zero-pads cols >= 24).
 * Dispatches to `z8_facenp_run_stem_neon()` on AArch64 (unless Z8_FACENP_FORCE_SCALAR
 * or Z8_FACENP_NO_NEON is defined); `z8_facenp_run_stem_scalar()` remains exposed for
 * bit-exact host equivalence testing and non-AArch64 targets. */
int z8_facenp_run_stem(
    const Z8FaceNpHeader   *hdr,
    const Z8FaceNpStemBlob *stem,
    const int8_t           *in_96x64x3,
    int8_t                 *scratch,
    uint32_t                scratch_bytes,
    int16_t                *out_reg1_in
);

int z8_facenp_run_stem_scalar(
    const Z8FaceNpHeader   *hdr,
    const Z8FaceNpStemBlob *stem,
    const int8_t           *in_96x64x3,
    int8_t                 *scratch,
    uint32_t                scratch_bytes,
    int16_t                *out_reg1_in
);

int z8_facenp_run_stem_neon(
    const Z8FaceNpHeader   *hdr,
    const Z8FaceNpStemBlob *stem,
    const int8_t           *in_96x64x3,
    int8_t                 *scratch,
    uint32_t                scratch_bytes,
    int16_t                *out_reg1_in
);

/* Pure-integer Zero-Weight Spatial Bridge:
 *   reg1_out CHW int16 [30, 16, hdr->reg1_out_stride_x]
 *   -> 2x2 Max (ch 0..29) + Avg (ch 30..59) + Dup ch0..3 (ch 60..63) + optional rescale
 *   -> reg2_in CHW int16 [64, 8, hdr->reg2_in_stride_x] (zero-pads cols >= 12). */
int z8_facenp_run_bridge(
    const Z8FaceNpHeader *hdr,
    const int16_t        *reg1_out,
    int16_t              *reg2_in
);

/* Pure-integer Spatial-Pyramid Head (v1 + v2 Dual Re-ID + Optional 5-Pt Landmarks):
 *   reg2_out CHW int16 [30, 8, hdr->reg2_out_stride_x]
 *   -> 2x2 AvgPool(4x6) [120] || 2x2 MaxPool(4x6) [120] -> feat[240]
 *   -> Head 1: Linear(240 -> 64) + sym rshift(head_rshift) + isqrt64 L2-norm -> Q7 int8[64]
 *   -> Head 2 (v2 when lm5_head_opt != NULL & out_lm5_q12_opt != NULL):
 *      Linear(240 -> 10) + sym rshift(lm5_out_rshift) + clamp[0..4096] -> Q12 int16[10]. */
int z8_facenp_run_head_v2(
    const Z8FaceNpHeader      *hdr,
    const Z8FaceNpHeadBlob    *head,
    const Z8FaceNpLm5HeadBlob *lm5_head_opt,
    const int16_t             *reg2_out,
    int8_t                     out_emb_q7[Z8_FACENP_EMB_DIM],
    int16_t                    out_lm5_q12_opt[Z8_FACENP_V2_LM5_OUT_DIM]
);

/* Legacy v1 head signature (100% backward compatible wrapper over z8_facenp_run_head_v2) */
int z8_facenp_run_head(
    const Z8FaceNpHeader   *hdr,
    const Z8FaceNpHeadBlob *head,
    const int16_t          *reg2_out,
    int8_t                  out_emb_q7[Z8_FACENP_EMB_DIM]
);

/* Full end-to-end Z8FaceNet-NeuPro-XL v1/v2 pipeline:
 *   Supports BOTH v1 (849,024 B) and v2 (853,888 B, Z8_FACENP_V2_FLAG_HAS_LM5_HEAD).
 *   When v2 LM5 head is present and out_lm5_q12_opt != NULL, writes 10 Q12 coords in [0..4096]
 *   and sets *out_has_lm5_opt = 1u; otherwise sets *out_has_lm5_opt = 0u. */
int z8_facenp_infer_e2e_v2(
    const void               *facenp_base,
    uint32_t                  facenp_bytes,
    uint32_t                  facenp_dsp_va,
    const int8_t             *in_96x64x3,
    int8_t                   *scratch,
    uint32_t                  scratch_bytes,
    void                     *slot3_arena_va,
    uint32_t                  slot3_arena_dsp_va,
    const z8_facenp_dsp_ops_t *ops,
    int8_t                    out_emb_q7[Z8_FACENP_EMB_DIM],
    int16_t                   out_lm5_q12_opt[Z8_FACENP_V2_LM5_OUT_DIM],
    uint8_t                  *out_has_lm5_opt
);

/* Legacy v1 E2E signature (100% backward compatible wrapper over z8_facenp_infer_e2e_v2) */
int z8_facenp_infer_e2e(
    const void               *facenp_base,
    uint32_t                  facenp_bytes,
    uint32_t                  facenp_dsp_va,
    const int8_t             *in_96x64x3,
    int8_t                   *scratch,
    uint32_t                  scratch_bytes,
    void                     *slot3_arena_va,
    uint32_t                  slot3_arena_dsp_va,
    const z8_facenp_dsp_ops_t *ops,
    int8_t                    out_emb_q7[Z8_FACENP_EMB_DIM]
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACENP_RUNTIME_H */
