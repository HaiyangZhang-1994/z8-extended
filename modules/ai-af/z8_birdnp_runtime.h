/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Z8BirdNP-96x64 (`BIRDNP.BIN`) Pure-Integer Bare-Metal EL1 Runtime Interface.
 *
 * Reuses `z8_facenp_run_stem()` (byte-identical 2,624 B Z8BirdNpStemBlob) +
 * single Core 2 Slot 35 Reg 1 dispatch (538,192 B, 495 us) + pure-integer
 * 4x4 spatial pyramid + 1020->7 linear + 256-entry exp_lut DSNT soft-argmax head.
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align),
 * 0 FP, 0 SIMD, 0 Q-spills, 0 writable .data/.bss, 0 LL/SC.
 */
#ifndef Z8_BIRDNP_RUNTIME_H
#define Z8_BIRDNP_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "z8_birdnp_abi.h"
#include "z8_facenp_runtime.h"
#include "z8_reid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Error codes (0 = OK) */
#define Z8_BIRDNP_OK                    0
#define Z8_BIRDNP_ERR_BAD_ARG          -1
#define Z8_BIRDNP_ERR_BAD_MAGIC        -2
#define Z8_BIRDNP_ERR_BAD_HDR_CRC      -3
#define Z8_BIRDNP_ERR_BAD_PAY_CRC      -4
#define Z8_BIRDNP_ERR_BAD_LAYOUT       -5
#define Z8_BIRDNP_ERR_BAD_REG_MAGIC    -6
#define Z8_BIRDNP_ERR_SCRATCH_SMALL    -7
#define Z8_BIRDNP_ERR_DSP_DISPATCH     -8

/* Exact 3:2 crop box geometry inside source NV12 ROI (in pixel coords) */
typedef struct z8_birdnp_crop_box {
    int32_t x0_q8;  /* Crop left   in ROI pixels (Q8) */
    int32_t y0_q8;  /* Crop top    in ROI pixels (Q8) */
    int32_t w_q8;   /* Crop width  in ROI pixels (Q8) */
    int32_t h_q8;   /* Crop height in ROI pixels (Q8) */
} z8_birdnp_crop_box_t;

/* Fast O(1) header + section-bounds + 0x5AA5A55A Reg 1 magic validation (< 5 us) */
int z8_birdnp_validate_header_fast(const void *buf, uint32_t bytes);

/* Full container validation (header CRC32 + 555 KB payload CRC32 + Reg 1 magic) */
int z8_birdnp_validate_container(const void *buf, uint32_t bytes);

/* Pure-integer ARM64 Stem (thin wrapper reusing z8_facenp_run_stem() with 0 duplication!) */
int z8_birdnp_run_stem(
    const Z8BirdNpHeader   *hdr,
    const Z8BirdNpStemBlob *stem,
    const int8_t           *in_96x64x3,
    int8_t                 *scratch,
    uint32_t                scratch_bytes,
    int16_t                *out_reg1_in
);

/* Pure-integer 4x4 Spatial Pyramid + Global Pool + Linear(1020->7) + 24x16 DSNT Soft-Argmax.
 * Optional `out_raw_coords_q15` receives exact int32 [0..32768] coords (matches test_vectors_birdnp.bin);
 * `out_res` receives the compact runtime Z8BirdNpResult ready for Hook B1 wave2_mbox. */
int z8_birdnp_run_head_ex(
    const Z8BirdNpHeader   *hdr,
    const Z8BirdNpHeadBlob *head,
    const int16_t          *reg1_out,
    Z8BirdNpResult         *out_res,
    int32_t                 out_raw_coords_q15_opt[4]
);

int z8_birdnp_run_head(
    const Z8BirdNpHeader   *hdr,
    const Z8BirdNpHeadBlob *head,
    const int16_t          *reg1_out,
    Z8BirdNpResult         *out_res
);

/* Full end-to-end Z8BirdNP-96x64 pipeline (1 Core 2 Slot 35 Reg 1 dispatch = ~495 us):
 *   Validate -> Stem -> CIVAC -> Core 2 Reg 1 -> CIVAC -> 4x4 Pyr + DSNT Head -> Z8BirdNpResult. */
int z8_birdnp_infer_e2e_ex(
    const void                *birdnp_base,
    uint32_t                   birdnp_bytes,
    uint32_t                   birdnp_dsp_va,
    const int8_t              *in_96x64x3,
    int8_t                    *scratch,
    uint32_t                   scratch_bytes,
    void                      *slot3_arena_va,
    uint32_t                   slot3_arena_dsp_va,
    const z8_facenp_dsp_ops_t *ops,
    Z8BirdNpResult            *out_res,
    int32_t                    out_raw_coords_q15_opt[4]
);

int z8_birdnp_infer_e2e(
    const void                *birdnp_base,
    uint32_t                   birdnp_bytes,
    uint32_t                   birdnp_dsp_va,
    const int8_t              *in_96x64x3,
    int8_t                    *scratch,
    uint32_t                   scratch_bytes,
    void                      *slot3_arena_va,
    uint32_t                   slot3_arena_dsp_va,
    const z8_facenp_dsp_ops_t *ops,
    Z8BirdNpResult            *out_res
);

/* Pure-integer NV12 -> out_w x out_h x 3 INT8 (RGB - 128) cropper (supports v1 96x64 & v2 96x96). */
int z8_birdnp_crop_nv12(
    const z8_nv12_frame_t *frame,
    int32_t                box_x0,
    int32_t                box_y0,
    int32_t                box_x1,
    int32_t                box_y1,
    int32_t                expand_q8,
    uint32_t               out_w,
    uint32_t               out_h,
    z8_birdnp_crop_box_t  *out_crop,
    int8_t                *out_rgb_i8
);

/* Legacy 96x64 wrapper (100% backward compatible with Z8BN v1 callers) */
int z8_birdnp_crop_96x64_nv12(
    const z8_nv12_frame_t *frame,
    int32_t                box_x0,
    int32_t                box_y0,
    int32_t                box_x1,
    int32_t                box_y1,
    int32_t                expand_q8,
    z8_birdnp_crop_box_t  *out_crop,
    int8_t                *out_96x64x3
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_BIRDNP_RUNTIME_H */
