/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 Auto V5 HD — Freestanding Pure-Integer ARM64 56-Channel (30 Ani + 26 Veh)
 * Arbitrary-Resolution Head Decoder (`384x256`, `480x320`, `576x384`, `MAX_CANDS = 128`).
 *
 * Replaces XM6's hardcoded 24x16 / 12x8 CAnimalDetectionPostprocess_Main &
 * CVehicleDetectionPostprocess_Main for Mode 3 raw int16 HD bundles (`M1U480_V3.BIN`,
 * `V4Light_Auto_576`, and `M1U384_V2.BIN`).
 *
 * Strictly freestanding scalar C99/C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - ZERO FP / ZERO SIMD / ZERO LL-SC / ZERO malloc / ZERO libc (no memcpy/memset)
 *   - ZERO writable .data / ZERO .bss (read-only .rodata Q16 LUTs only)
 *   - Exact Nikon ELF#2 Animal (10-cls, 12 CvTable slots, eff_th=941/801) &
 *     Vehicle (8-cls, 32 CvTable slots, eff_th=981) semantics + 0.80 same-class NMS
 *   - Simultaneous STD (Idle class_eff_th) and LOW (AF-ON raw>=0.50) outputs
 */
#ifndef Z8_AUTO_HD_DECODE_H
#define Z8_AUTO_HD_DECODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_AUTO_HD_FINE_CH              56u /* 30 Animal + 26 Vehicle */
#define Z8_AUTO_HD_ANI_CH               30u /* 2 anchors x 15 ch (10 cls) */
#define Z8_AUTO_HD_VEH_CH               26u /* 2 anchors x 13 ch ( 8 cls) */
#define Z8_AUTO_HD_MAX_CANDS            128u
#define Z8_AUTO_HD_MAX_OUTBOXES         16u

/* Role selectors */
#define Z8_AUTO_HD_ROLE_ANIMAL          0u
#define Z8_AUTO_HD_ROLE_VEHICLE         1u

/* Decode flags */
#define Z8_AUTO_HD_FLAG_NONE            0u
#define Z8_AUTO_HD_FLAG_ANCHOR_CANON384 (1u << 0) /* Legacy /384,/256 anchor div (default 0 = input_px) */
#define Z8_AUTO_HD_FLAG_MC32_COMPAT     (1u << 1) /* Cap raw candidates to 32 (legacy XM6 parity mode)  */

/* Exact 12-byte ELF#2 OutBox layout (matches Z8Elf2OutBox & ARM64 parsers 0x40FE76A8 / 0x40FE7E68) */
typedef struct z8_auto_hd_box {
    uint16_t cx;        /* Canonical 384x256 center X (0..384) */
    uint16_t cy;        /* Canonical 384x256 center Y (0..256) */
    uint16_t w;         /* Canonical 384x256 width    (0..384) */
    uint16_t h;         /* Canonical 384x256 height   (0..256) */
    uint16_t cv_score;  /* Exact Nikon Cv_Table rank (1..1000) */
    uint16_t cls_id;    /* Animal 0..9 or Vehicle 0..7         */
} z8_auto_hd_box_t;

typedef struct z8_auto_hd_role_result {
    uint16_t         std_count;                        /* Boxes passing ClassEffectiveTh (Idle)     */
    uint16_t         low_count;                        /* All NMS boxes passing obj>=0.3, raw>=0.5  */
    uint16_t         raw_candidates;                   /* Pre-NMS accepted candidates (<= max_cands)*/
    uint16_t         reserved;
    z8_auto_hd_box_t std_boxes[Z8_AUTO_HD_MAX_OUTBOXES];
    z8_auto_hd_box_t low_boxes[Z8_AUTO_HD_MAX_OUTBOXES];
} z8_auto_hd_role_result_t;

typedef struct z8_auto_hd_result {
    z8_auto_hd_role_result_t animal;
    z8_auto_hd_role_result_t vehicle;
} z8_auto_hd_result_t;

/* Convert IEEE-754 binary32 bits of a positive dequantization scale to Q24 integer (0 FP insns). */
uint32_t z8_auto_hd_f32_bits_to_q24(uint32_t ieee754_bits);

/* Decode a single role (Z8_AUTO_HD_ROLE_ANIMAL [30ch] or Z8_AUTO_HD_ROLE_VEHICLE [26ch])
 * from planar CHW int16 NeuPro-S Mode 3 raw head tensors:
 *   fine_i16:   [C, in_h/16, in_w/16] int16
 *   coarse_i16: [C, in_h/32, in_w/32] int16
 * Returns 0 on success, negative error code on invalid parameters.
 */
int z8_auto_hd_decode_role_i16(
    uint32_t                  role,
    const int16_t            *fine_i16,
    const int16_t            *coarse_i16,
    uint32_t                  in_w,
    uint32_t                  in_h,
    uint32_t                  fine_scale_q24,
    uint32_t                  coarse_scale_q24,
    uint32_t                  flags,
    z8_auto_hd_role_result_t *out_res
);

/* Decode packed 56-channel (ch 0..29 Animal, ch 30..55 Vehicle) planar CHW int16 Mode 3 heads
 * from M1U480_V3.BIN / M1U384_V2.BIN / V4Light_Auto_576 in one call.
 * Returns 0 on success, negative error code on invalid parameters.
 */
int z8_auto_hd_decode_56ch_i16(
    const int16_t       *fine_56_i16,
    const int16_t       *coarse_56_i16,
    uint32_t             in_w,
    uint32_t             in_h,
    uint32_t             fine_scale_q24,
    uint32_t             coarse_scale_q24,
    uint32_t             flags,
    z8_auto_hd_result_t *out_res
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_AUTO_HD_DECODE_H */
