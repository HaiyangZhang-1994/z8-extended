/* SPDX-License-Identifier: MIT
 * Internal shared CEVA-XM6 256-bit VPU Zf FilmGrain row micro-kernels
 * exported by zf_grain_xm6_opt.cpp (Slot 39/40) and reused directly by
 * ricoh_hdf_xm6_opt.cpp (Slot 41 fused Stage-3 Still HDF+Grain) so the
 * monolithic coexist_nikondma ELF0 pays ZERO duplicate VPU kernel code!
 */
#ifndef ZF_GRAIN_XM6_KERNELS_H
#define ZF_GRAIN_XM6_KERNELS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t zf_xm6_gf2_mat_vec(const uint32_t mat[32], uint32_t v);
void     zf_xm6_build_xorshift_jump_matrix(uint32_t steps, uint32_t out_mat[32],
                                           uint32_t base[32], uint32_t tmp[32]);
void     zf_xm6_pad_row_u8(uint8_t *row, uint32_t len, uint32_t r, int pad_l, int pad_r);
void     zf_xm6_pad_row_s16(int16_t *row, uint32_t len, uint32_t r, int pad_l, int pad_r);

uint32_t zf_xm6_apply_line_exact(const uint8_t *src_y, uint8_t *dst_noisy,
                                 const int16_t *gm_row, const uint8_t *x_idx,
                                 const uint8_t *tone_lut, uint32_t width,
                                 uint32_t prng_state, uint32_t bit_offset, int std_tone);
uint32_t zf_xm6_apply_line_sharp_s8(const uint8_t *src_y, int8_t *dst_delta,
                                    const int16_t *gm_row, const uint8_t *x_idx,
                                    const uint8_t *tone_lut, uint32_t width,
                                    uint32_t prng_state, uint32_t bit_offset, int std_tone);
uint32_t zf_xm6_apply_line_sharp_s16(const uint8_t *src_y, int16_t *dst_delta,
                                     const int16_t *gm_row, const uint8_t *x_idx,
                                     const uint8_t *tone_lut, uint32_t width,
                                     uint32_t prng_state, uint32_t bit_offset,
                                     int std_tone, int gm_small_511);

void     zf_xm6_blur3_u8_row(const uint8_t *r0, const uint8_t *r1, const uint8_t *r2,
                             uint8_t *out, uint32_t width);
void     zf_xm6_blur3_s8_row(const int8_t *r0, const int8_t *r1, const int8_t *r2,
                             int8_t *out, uint32_t width);
void     zf_xm6_blur3_s16_row(const int16_t *r0, const int16_t *r1, const int16_t *r2,
                              int16_t *out, uint32_t width,
                              int gm_small_511, int gm_small_16383);

void     zf_xm6_add_delta_s8_u8_row(const uint8_t *src_y, const int8_t *delta,
                                    uint8_t *dst_y, uint32_t width);
void     zf_xm6_add_delta_s16_u8_row(const uint8_t *src_y, const int16_t *delta,
                                     uint8_t *dst_y, uint32_t width);

#ifdef __cplusplus
}
#endif

#endif /* ZF_GRAIN_XM6_KERNELS_H */
