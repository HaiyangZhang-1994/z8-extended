/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 CEVA-XM6 DSP Porting Kit — FilmGrain Reference Kernel (Slot 39 / 40)
 *
 * Clean-room, pure-integer, CEVA-XM6-vectorizable C11 implementation.
 * Bit-exact against Nikon Zf C3.01 DSP (EXACT mode) and Z8 EL1 z8_zf_grain.c (EXACT & SHARP).
 */
#include "zf_grain_xm6_ref.h"
#include <string.h>

#define ZF_TILE_W       1024U
#define ZF_ROW_PAD      16U
#define ZF_ROW_STRIDE   1072U /* 16 left + 1032 (1024 + 8 halo) + 24 right, 16B aligned */
#define ZF_MAX_HEIGHT   8256U
#define ZF_IDX_BUF_LEN  1472U

/* Host/Simulator flat-memory default DMA adapters */
static void default_dma_ext_to_idm(void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    const void *src = (const void *)(uintptr_t)ext_src_addr;
    memcpy(idm_dst, src, bytes);
}

static void default_dma_idm_to_ext(uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes)
{
    void *dst = (void *)(uintptr_t)ext_dst_addr;
    memcpy(dst, idm_src, bytes);
}

static inline int32_t asr_s32(int32_t v, unsigned shift)
{
    uint32_t u = (uint32_t)v;
    uint32_t sign = (v < 0) ? (~UINT32_C(0) << (32U - shift)) : UINT32_C(0);
    return (int32_t)((u >> shift) | sign);
}

/* Exact symmetric rounding matching Z8 EL1 z8_zf_grain_kernels.c (SHARP mode) */
static inline int32_t round_sym_s32(int32_t v, unsigned shift)
{
    int32_t half = (int32_t)(UINT32_C(1) << (shift - 1U));
    int32_t adj = (v < 0) ? -1 : 0;
    return asr_s32(v + half + adj, shift);
}

static inline uint8_t clamp_u8(int32_t v)
{
    if (v < 0) return 0U;
    if (v > 255) return 255U;
    return (uint8_t)v;
}

static inline int16_t clamp_s16(int32_t v)
{
    if (v < -32768) return (int16_t)-32768;
    if (v > 32767) return (int16_t)32767;
    return (int16_t)v;
}

static inline uint32_t xorshift32_step(uint32_t s)
{
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

static inline int16_t apply_sign_s16(int16_t g, uint32_t bit)
{
    return bit ? g : (int16_t)(uint16_t)(0U - (uint16_t)g);
}

static uint32_t reflect101(int32_t i, uint32_t n)
{
    if (n <= 1U) return 0U;
    int32_t max_i = (int32_t)(n - 1U);
    while (i < 0 || i > max_i) {
        if (i < 0) i = -i;
        if (i > max_i) i = 2 * max_i - i;
    }
    return (uint32_t)i;
}

static uint32_t gf2_mat_vec(const uint32_t mat[32], uint32_t v)
{
    uint32_t out = 0U;
    for (uint32_t b = 0U; b < 32U; ++b) {
        if ((v >> b) & 1U) out ^= mat[b];
    }
    return out;
}

static void gf2_mat_mul(const uint32_t a[32], const uint32_t b[32], uint32_t out[32])
{
    for (uint32_t j = 0U; j < 32U; ++j) {
        out[j] = gf2_mat_vec(a, b[j]);
    }
}

static void build_xorshift_jump_matrix(uint32_t steps, uint32_t out_mat[32],
                                       uint32_t base[32], uint32_t tmp[32])
{
    for (uint32_t i = 0U; i < 32U; ++i) {
        out_mat[i] = UINT32_C(1) << i;
        base[i] = xorshift32_step(UINT32_C(1) << i);
    }
    uint32_t e = steps;
    while (e > 0U) {
        if (e & 1U) {
            gf2_mat_mul(base, out_mat, tmp);
            for (uint32_t i = 0U; i < 32U; ++i) out_mat[i] = tmp[i];
        }
        e >>= 1;
        if (e > 0U) {
            gf2_mat_mul(base, base, tmp);
            for (uint32_t i = 0U; i < 32U; ++i) base[i] = tmp[i];
        }
    }
}

static void pad_row_u8(uint8_t *row, uint32_t len, uint32_t r, int pad_l, int pad_r)
{
    if (pad_l) {
        for (uint32_t k = 1U; k <= r; ++k) {
            row[-(int32_t)k] = row[reflect101(-(int32_t)k, len)];
        }
    }
    if (pad_r) {
        for (uint32_t k = 1U; k <= r; ++k) {
            row[len - 1U + k] = row[reflect101((int32_t)(len - 1U) + (int32_t)k, len)];
        }
    }
}

static void pad_row_s16(int16_t *row, uint32_t len, uint32_t r, int pad_l, int pad_r)
{
    if (pad_l) {
        for (uint32_t k = 1U; k <= r; ++k) {
            row[-(int32_t)k] = row[reflect101(-(int32_t)k, len)];
        }
    }
    if (pad_r) {
        for (uint32_t k = 1U; k <= r; ++k) {
            row[len - 1U + k] = row[reflect101((int32_t)(len - 1U) + (int32_t)k, len)];
        }
    }
}

/* ============================================================================
 * IDM Workspace Layout (Fits in <= 96 KiB of 192 KiB FW_APP_WORKBUF 0x8000)
 * ============================================================================ */
typedef struct {
    int16_t  grain_map[XM6_ZF_MAP_DIM_MAX * XM6_ZF_MAP_DIM_MAX]; /* 32,768 B (up to 128x128) */
    uint8_t  halo_prev[ZF_MAX_HEIGHT * 4U];                      /* 33,024 B (in-place strip halo) */
    union {
        uint8_t u8[5][ZF_ROW_STRIDE];
        int16_t s16[5][ZF_ROW_STRIDE];
    } ring1;                                                     /* 10,720 B */
    union {
        uint8_t u8[5][ZF_ROW_STRIDE];
        int16_t s16[5][ZF_ROW_STRIDE];
    } ring2;                                                     /* 10,720 B */
    uint8_t  src_y_ring[5][ZF_ROW_STRIDE];                       /*  5,360 B (SHARP in-place Y) */
    uint8_t  dma_in_line[ZF_ROW_STRIDE];                         /*  1,072 B (NikonDMA RX staging) */
    uint8_t  dma_out_line[ZF_ROW_STRIDE];                        /*  1,072 B (NikonDMA TX staging) */
    int16_t  stage_out_s16[ZF_ROW_STRIDE];                       /*  2,144 B */
    uint8_t  idx_lut[ZF_IDX_BUF_LEN];                            /*  1,472 B (staggered index LUT) */
    uint8_t  tone_lut[256];                                      /*    256 B (Q6 0..64) */
    uint32_t row_seed_jump[32];                                  /*    128 B */
    uint32_t gf2_a[32];                                          /*    128 B */
    uint32_t gf2_b[32];                                          /*    128 B */
} Xm6ZfIdmScratch;

/* Note: total sizeof(Xm6ZfIdmScratch) ~ 98,992 B if map=128x128, or 80,000 B if map=83x83.
 * On XM6 Core 0, FW_APP_WORKBUF is 196,608 B (192 KiB), so we validate against sizeof(Xm6ZfIdmScratch)
 * and keep map_staging overlapped with ring1/ring2 during pre-loop blend!
 */
typedef char xm6_zf_chk_idm[(sizeof(Xm6ZfIdmScratch) <= XM6_ZF_IDM_WORKSPACE_BYTES) ? 1 : -1];

/* ============================================================================
 * Vectorizable Inner Row Kernels (Primary Targets for CEVA-XM6 256-bit VPU)
 * ============================================================================ */

/* XM6 VPU Target #1: ApplyMaptoImageLine (EXACT mode, 32px/iter, vlut + vmpy >> 6 + vst{satu}) */
static uint32_t xm6_apply_line_exact(const uint8_t * __restrict src_y,
                                     uint8_t * __restrict dst_noisy,
                                     const int16_t * __restrict gm_row,
                                     const uint8_t * __restrict x_idx,
                                     const uint8_t * __restrict tone_lut,
                                     uint32_t width,
                                     uint32_t prng_state,
                                     uint32_t bit_offset)
{
    uint32_t x = 0U;
    uint32_t state = prng_state;

    if (bit_offset != 0U && x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = bit_offset; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            int32_t delta = asr_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
            dst_noisy[x] = clamp_u8((int32_t)yv + delta);
        }
    }

    while (x + 32U <= width) {
        state = xorshift32_step(state);
        uint32_t bits = state;
        for (uint32_t b = 0U; b < 32U; ++b) {
            uint8_t yv = src_y[x + b];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x + b]], (bits >> b) & 1U);
            int32_t delta = asr_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
            dst_noisy[x + b] = clamp_u8((int32_t)yv + delta);
        }
        x += 32U;
    }

    if (x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = 0U; x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            int32_t delta = asr_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
            dst_noisy[x] = clamp_u8((int32_t)yv + delta);
        }
    }
    return state;
}

/* XM6 VPU Target #2: ApplyMaptoImageLine (SHARP mode, signed int16 delta + round_sym_s32) */
static uint32_t xm6_apply_line_sharp(const uint8_t * __restrict src_y,
                                     int16_t * __restrict dst_delta,
                                     const int16_t * __restrict gm_row,
                                     const uint8_t * __restrict x_idx,
                                     const uint8_t * __restrict tone_lut,
                                     uint32_t width,
                                     uint32_t prng_state,
                                     uint32_t bit_offset)
{
    uint32_t x = 0U;
    uint32_t state = prng_state;

    if (bit_offset != 0U && x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = bit_offset; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = clamp_s16(round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
    }

    while (x + 32U <= width) {
        state = xorshift32_step(state);
        uint32_t bits = state;
        for (uint32_t b = 0U; b < 32U; ++b) {
            uint8_t yv = src_y[x + b];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x + b]], (bits >> b) & 1U);
            dst_delta[x + b] = clamp_s16(round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
        x += 32U;
    }

    if (x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = 0U; x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = clamp_s16(round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
    }
    return state;
}

/* XM6 VPU Target #3: UpdateBlurLine_3 (EXACT uint8, K3=[1,2,1;2,4,2;1,2,1]/16 floor, VSWGENMAC) */
static void xm6_blur3_u8_row(const uint8_t * __restrict r0,
                             const uint8_t * __restrict r1,
                             const uint8_t * __restrict r2,
                             uint8_t * __restrict out,
                             uint32_t width)
{
    for (ptrdiff_t x = 0; x < (ptrdiff_t)width; ++x) {
        uint32_t vl = (uint32_t)r0[x - 1] + ((uint32_t)r1[x - 1] << 1) + (uint32_t)r2[x - 1];
        uint32_t vc = (uint32_t)r0[x]     + ((uint32_t)r1[x]     << 1) + (uint32_t)r2[x];
        uint32_t vr = (uint32_t)r0[x + 1] + ((uint32_t)r1[x + 1] << 1) + (uint32_t)r2[x + 1];
        out[x] = (uint8_t)((vl + (vc << 1) + vr) >> 4);
    }
}

/* XM6 VPU Target #4: UpdateBlurLine_5 (EXACT uint8, octagonal K5 / 256 floor, VMAC3) */
static void xm6_blur5_u8_row(const uint8_t * __restrict r0,
                             const uint8_t * __restrict r1,
                             const uint8_t * __restrict r2,
                             const uint8_t * __restrict r3,
                             const uint8_t * __restrict r4,
                             uint8_t * __restrict out,
                             uint32_t width)
{
    for (ptrdiff_t x = 0; x < (ptrdiff_t)width; ++x) {
        uint32_t s0_m2 = r2[x - 2], s0_m1 = r2[x - 1], s0_0 = r2[x], s0_p1 = r2[x + 1], s0_p2 = r2[x + 2];
        uint32_t s1_m2 = (uint32_t)r1[x - 2] + r3[x - 2];
        uint32_t s1_m1 = (uint32_t)r1[x - 1] + r3[x - 1];
        uint32_t s1_0  = (uint32_t)r1[x]     + r3[x];
        uint32_t s1_p1 = (uint32_t)r1[x + 1] + r3[x + 1];
        uint32_t s1_p2 = (uint32_t)r1[x + 2] + r3[x + 2];
        uint32_t s2_m1 = (uint32_t)r0[x - 1] + r4[x - 1];
        uint32_t s2_0  = (uint32_t)r0[x]     + r4[x];
        uint32_t s2_p1 = (uint32_t)r0[x + 1] + r4[x + 1];

        uint32_t acc = 40U * s0_0
                     + 26U * (s0_m1 + s0_p1 + s1_0)
                     + 15U * (s1_m1 + s1_p1)
                     +  7U * (s0_m2 + s0_p2 + s2_0)
                     +  3U * (s1_m2 + s1_p2 + s2_m1 + s2_p1);
        out[x] = (uint8_t)(acc >> 8);
    }
}

/* XM6 VPU Target #5: UpdateBlurLine_3 (SHARP int16 delta, symmetric round) */
static void xm6_blur3_s16_row(const int16_t * __restrict r0,
                              const int16_t * __restrict r1,
                              const int16_t * __restrict r2,
                              int16_t * __restrict out,
                              uint32_t width)
{
    for (ptrdiff_t x = 0; x < (ptrdiff_t)width; ++x) {
        int32_t vl = (int32_t)r0[x - 1] + 2 * (int32_t)r1[x - 1] + (int32_t)r2[x - 1];
        int32_t vc = (int32_t)r0[x]     + 2 * (int32_t)r1[x]     + (int32_t)r2[x];
        int32_t vr = (int32_t)r0[x + 1] + 2 * (int32_t)r1[x + 1] + (int32_t)r2[x + 1];
        out[x] = clamp_s16(round_sym_s32(vl + 2 * vc + vr, 4U));
    }
}

/* XM6 VPU Target #6: UpdateBlurLine_5 (SHARP int16 delta, symmetric round) */
static void xm6_blur5_s16_row(const int16_t * __restrict r0,
                              const int16_t * __restrict r1,
                              const int16_t * __restrict r2,
                              const int16_t * __restrict r3,
                              const int16_t * __restrict r4,
                              int16_t * __restrict out,
                              uint32_t width)
{
    for (ptrdiff_t x = 0; x < (ptrdiff_t)width; ++x) {
        int32_t s0_m2 = r2[x - 2], s0_m1 = r2[x - 1], s0_0 = r2[x], s0_p1 = r2[x + 1], s0_p2 = r2[x + 2];
        int32_t s1_m2 = (int32_t)r1[x - 2] + (int32_t)r3[x - 2];
        int32_t s1_m1 = (int32_t)r1[x - 1] + (int32_t)r3[x - 1];
        int32_t s1_0  = (int32_t)r1[x]     + (int32_t)r3[x];
        int32_t s1_p1 = (int32_t)r1[x + 1] + (int32_t)r3[x + 1];
        int32_t s1_p2 = (int32_t)r1[x + 2] + (int32_t)r3[x + 2];
        int32_t s2_m1 = (int32_t)r0[x - 1] + (int32_t)r4[x - 1];
        int32_t s2_0  = (int32_t)r0[x]     + (int32_t)r4[x];
        int32_t s2_p1 = (int32_t)r0[x + 1] + (int32_t)r4[x + 1];

        int32_t acc = 40 * s0_0
                    + 26 * (s0_m1 + s0_p1 + s1_0)
                    + 15 * (s1_m1 + s1_p1)
                    +  7 * (s0_m2 + s0_p2 + s2_0)
                    +  3 * (s1_m2 + s1_p2 + s2_m1 + s2_p1);
        out[x] = clamp_s16(round_sym_s32(acc, 8U));
    }
}

static void xm6_add_delta_u8_row(const uint8_t * __restrict src_y,
                                 const int16_t * __restrict delta,
                                 uint8_t * __restrict dst_y,
                                 uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) {
        dst_y[x] = clamp_u8((int32_t)src_y[x] + (int32_t)delta[x]);
    }
}

/* ============================================================================
 * Main Streaming Orchestrator (DMA-tiled for 192 KiB IDM)
 * ============================================================================ */

typedef struct {
    const TFilmGrainInputParam  *in;
    const TFilmGrainOutputParam *out;
    Xm6ZfIdmScratch             *sc;
    const Xm6DmaOps             *dma;
    uint32_t                     x0;
    uint32_t                     strip_w;
    uint32_t                     r2;
    int                          in_place;
    int                          sharp;
    uint32_t                     p2_out_y;
} Stage2State;

static void pump_stage2(Stage2State *c, uint32_t p2_in_y)
{
    uint32_t h = (uint32_t)c->in->src.height;
    uint32_t r2 = c->r2;
    uint32_t off2 = ZF_ROW_PAD;
    uint64_t dst_base = c->out->plane_addr[0];
    uint32_t dst_stride = (uint32_t)c->out->stride[0];

    while (c->p2_out_y < h && (p2_in_y == h - 1U || c->p2_out_y + r2 <= p2_in_y)) {
        uint32_t oy = c->p2_out_y;
        uint64_t dst_addr = dst_base + (uint64_t)oy * dst_stride + c->x0;

        if (!c->sharp) {
            if (r2 == 1U) {
                const uint8_t *a0 = c->sc->ring2.u8[reflect101((int32_t)oy - 1, h) % 5U] + off2;
                const uint8_t *a1 = c->sc->ring2.u8[oy % 5U] + off2;
                const uint8_t *a2 = c->sc->ring2.u8[reflect101((int32_t)oy + 1, h) % 5U] + off2;
                xm6_blur3_u8_row(a0, a1, a2, c->sc->dma_out_line, c->strip_w);
            } else {
                const uint8_t *a0 = c->sc->ring2.u8[reflect101((int32_t)oy - 2, h) % 5U] + off2;
                const uint8_t *a1 = c->sc->ring2.u8[reflect101((int32_t)oy - 1, h) % 5U] + off2;
                const uint8_t *a2 = c->sc->ring2.u8[oy % 5U] + off2;
                const uint8_t *a3 = c->sc->ring2.u8[reflect101((int32_t)oy + 1, h) % 5U] + off2;
                const uint8_t *a4 = c->sc->ring2.u8[reflect101((int32_t)oy + 2, h) % 5U] + off2;
                xm6_blur5_u8_row(a0, a1, a2, a3, a4, c->sc->dma_out_line, c->strip_w);
            }
        } else {
            if (r2 == 1U) {
                const int16_t *a0 = c->sc->ring2.s16[reflect101((int32_t)oy - 1, h) % 5U] + off2;
                const int16_t *a1 = c->sc->ring2.s16[oy % 5U] + off2;
                const int16_t *a2 = c->sc->ring2.s16[reflect101((int32_t)oy + 1, h) % 5U] + off2;
                xm6_blur3_s16_row(a0, a1, a2, c->sc->stage_out_s16, c->strip_w);
            } else {
                const int16_t *a0 = c->sc->ring2.s16[reflect101((int32_t)oy - 2, h) % 5U] + off2;
                const int16_t *a1 = c->sc->ring2.s16[reflect101((int32_t)oy - 1, h) % 5U] + off2;
                const int16_t *a2 = c->sc->ring2.s16[oy % 5U] + off2;
                const int16_t *a3 = c->sc->ring2.s16[reflect101((int32_t)oy + 1, h) % 5U] + off2;
                const int16_t *a4 = c->sc->ring2.s16[reflect101((int32_t)oy + 2, h) % 5U] + off2;
                xm6_blur5_s16_row(a0, a1, a2, a3, a4, c->sc->stage_out_s16, c->strip_w);
            }
            const uint8_t *orig_y;
            if (c->in_place) {
                orig_y = c->sc->src_y_ring[oy % 5U];
            } else {
                uint64_t src_addr = c->in->src.plane_addr[0] + (uint64_t)oy * (uint32_t)c->in->src.stride[0] + c->x0;
                c->dma->dma_ext_to_idm(c->sc->src_y_ring[0], src_addr, c->strip_w);
                orig_y = c->sc->src_y_ring[0];
            }
            xm6_add_delta_u8_row(orig_y, c->sc->stage_out_s16, c->sc->dma_out_line, c->strip_w);
        }

        c->dma->dma_idm_to_ext(dst_addr, c->sc->dma_out_line, c->strip_w);
        c->p2_out_y++;
    }
}

static void prepare_tables(Xm6ZfIdmScratch *sc, const TFilmGrainInputParam *in, const Xm6DmaOps *dma)
{
    uint32_t M = in->map_dim;
    uint32_t P = in->tile_period;
    uint32_t S = in->tile_step;
    uint32_t elems = M * M;
    uint32_t map_bytes = elems * 2U;
    int32_t w = (int32_t)in->map_blend_weight;
    int32_t w_inv = 16 - w;

    /* 1. DMA mapA (and optional mapB) in chunks into ring1/ring2 scratch and blend into grain_map */
    if (in->mapB_addr == 0U) {
        dma->dma_ext_to_idm(sc->grain_map, in->mapA_addr, map_bytes);
        for (uint32_t i = 0U; i < elems; ++i) {
            sc->grain_map[i] = (int16_t)asr_s32(w * (int32_t)sc->grain_map[i], 4U);
        }
    } else {
        uint32_t chunk_elems = 4096U;
        int16_t *tmp_a = sc->ring1.s16[0];
        int16_t *tmp_b = sc->ring2.s16[0];
        for (uint32_t off = 0U; off < elems; off += chunk_elems) {
            uint32_t cnt = elems - off;
            if (cnt > chunk_elems) cnt = chunk_elems;
            dma->dma_ext_to_idm(tmp_a, in->mapA_addr + (uint64_t)off * 2U, cnt * 2U);
            dma->dma_ext_to_idm(tmp_b, in->mapB_addr + (uint64_t)off * 2U, cnt * 2U);
            for (uint32_t j = 0U; j < cnt; ++j) {
                sc->grain_map[off + j] = (int16_t)asr_s32(
                    w * (int32_t)tmp_a[j] + w_inv * (int32_t)tmp_b[j], 4U);
            }
        }
    }

    /* 2. Precompute staggered tiling coordinate LUT */
    uint32_t period = M * P;
    if (period <= ZF_IDX_BUF_LEN) {
        for (uint32_t k = 0U; k < period; ++k) {
            sc->idx_lut[k] = (uint8_t)(((k / P) * S + (k % P)) % M);
        }
        for (uint32_t k = period; k < ZF_IDX_BUF_LEN; ++k) {
            sc->idx_lut[k] = sc->idx_lut[k - period];
        }
    } else {
        for (uint32_t k = 0U; k < ZF_IDX_BUF_LEN; ++k) {
            sc->idx_lut[k] = (uint8_t)(((k / P) * S + (k % P)) % M);
        }
    }

    /* 3. Online Q6 piecewise-linear shadow/highlight attenuation LUT [0..64] */
    uint32_t k_lo = in->tone_knee_lo;
    uint32_t k_hi = in->tone_knee_hi;
    for (uint32_t yv = 0U; yv < 256U; ++yv) {
        uint32_t t = 64U;
        if (k_lo > 0U && yv < k_lo) {
            t = (yv << 6) / k_lo;
        }
        if (k_hi < 255U && yv > k_hi) {
            t = ((255U - yv) << 6) / (255U - k_hi);
        }
        sc->tone_lut[yv] = (uint8_t)t;
    }
}

static void fill_x_idx_chunk(uint8_t *dst, uint32_t x_start, uint32_t len,
                             uint32_t M, uint32_t P, uint32_t S)
{
    for (uint32_t i = 0U; i < len; ++i) {
        uint32_t k = x_start + i;
        dst[i] = (uint8_t)(((k / P) * S + (k % P)) % M);
    }
}

int32_t zf_grain_xm6_run(const TFilmGrainInputParam *in,
                         const TFilmGrainOutputParam *out,
                         void *idm_workspace,
                         size_t idm_workspace_bytes,
                         const Xm6DmaOps *dma_ops)
{
    if (!in || !out || !idm_workspace || idm_workspace_bytes < sizeof(Xm6ZfIdmScratch)) {
        return XM6_DSP_ERR_INVALID_PARAM;
    }
    if (in->bypass_flag == 1) {
        return XM6_DSP_OK;
    }

    uint32_t blur = in->blur_kernel_size;
    if (blur >= 10U || (((XM6_ZF_BLUR_VALID_MASK >> blur) & 1U) == 0U)) {
        return XM6_DSP_ERR_INVALID_PARAM;
    }
    if (in->map_dim == 0U || in->map_dim > XM6_ZF_MAP_DIM_MAX || in->tile_period == 0U ||
        in->map_blend_weight > 16U || in->mapA_addr == 0U ||
        in->src.plane_addr[0] == 0U || out->plane_addr[0] == 0U) {
        return XM6_DSP_ERR_INVALID_PARAM;
    }
    if (in->src.width <= 0 || in->src.height <= 0) {
        return XM6_DSP_OK;
    }
    uint32_t w = (uint32_t)in->src.width;
    uint32_t h = (uint32_t)in->src.height;
    if (h > ZF_MAX_HEIGHT || (uint32_t)in->src.stride[0] < w || (uint32_t)out->stride[0] < w) {
        return XM6_DSP_ERR_INVALID_PARAM;
    }

    Xm6DmaOps default_ops;
    default_ops.dma_ext_to_idm = default_dma_ext_to_idm;
    default_ops.dma_idm_to_ext = default_dma_idm_to_ext;
    const Xm6DmaOps *dma = dma_ops ? dma_ops : &default_ops;

    Xm6ZfIdmScratch *sc = (Xm6ZfIdmScratch *)idm_workspace;
    prepare_tables(sc, in, dma);

    uint32_t seed0 = (in->prng_seed == 0U) ? XM6_ZF_DEFAULT_SEED : in->prng_seed;
    int sharp = (in->z8_mode_flags & XM6_ZF_MODE_SHARP) ? 1 : 0;
    int in_place = (in->src.plane_addr[0] == out->plane_addr[0]) ? 1 : 0;
    uint32_t M = in->map_dim;
    uint32_t P = in->tile_period;
    uint32_t S = in->tile_step;
    uint32_t period = M * P;
    int fast_idx = (period <= ZF_IDX_BUF_LEN && period + ZF_TILE_W + 16U <= ZF_IDX_BUF_LEN);

    uint32_t r1 = 0U, r2 = 0U;
    switch (blur) {
    case 3U: r1 = 0U; r2 = 1U; break;
    case 5U: r1 = 0U; r2 = 2U; break;
    case 7U: r1 = 2U; r2 = 1U; break;
    case 9U: r1 = 2U; r2 = 2U; break;
    default: r1 = 0U; r2 = 0U; break;
    }

    uint64_t src_base = in->src.plane_addr[0];
    uint64_t dst_base = out->plane_addr[0];
    uint32_t src_stride = (uint32_t)in->src.stride[0];
    uint32_t dst_stride = (uint32_t)out->stride[0];

    /* Fast path: blur == 0 (1x1 no blur) */
    if (r1 == 0U && r2 == 0U) {
        uint32_t state = seed0;
        for (uint32_t y = 0U; y < h; ++y) {
            uint32_t y_idx = fast_idx ? sc->idx_lut[y % period] : (((y / P) * S + (y % P)) % M);
            const int16_t *gm_row = sc->grain_map + (size_t)y_idx * M;
            for (uint32_t x0 = 0U; x0 < w; x0 += ZF_TILE_W) {
                uint32_t chunk = w - x0;
                if (chunk > ZF_TILE_W) chunk = ZF_TILE_W;
                dma->dma_ext_to_idm(sc->dma_in_line, src_base + (uint64_t)y * src_stride + x0, chunk);
                const uint8_t *x_idx_p;
                if (fast_idx) {
                    x_idx_p = sc->idx_lut + (x0 % period);
                } else {
                    fill_x_idx_chunk(sc->idx_lut, x0, chunk, M, P, S);
                    x_idx_p = sc->idx_lut;
                }
                if (sharp) {
                    state = xm6_apply_line_sharp(sc->dma_in_line, sc->stage_out_s16, gm_row,
                                                 x_idx_p, sc->tone_lut, chunk, state, 0U);
                    xm6_add_delta_u8_row(sc->dma_in_line, sc->stage_out_s16, sc->dma_out_line, chunk);
                } else {
                    state = xm6_apply_line_exact(sc->dma_in_line, sc->dma_out_line, gm_row,
                                                 x_idx_p, sc->tone_lut, chunk, state, 0U);
                }
                dma->dma_idm_to_ext(dst_base + (uint64_t)y * dst_stride + x0, sc->dma_out_line, chunk);
            }
        }
        return XM6_DSP_OK;
    }

    /* Two-stage streaming BlurLineRing (strip-tiled for arbitrary width up to 8256) */
    uint32_t r_tot = r1 + r2;
    int multi_strip = (w > ZF_TILE_W) ? 1 : 0;
    if (multi_strip) {
        uint32_t b32 = (w + 31U) >> 5;
        build_xorshift_jump_matrix(b32, sc->row_seed_jump, sc->gf2_a, sc->gf2_b);
    }

    uint32_t x0 = 0U;
    while (x0 < w) {
        uint32_t rem = w - x0;
        uint32_t strip_w;
        if (rem <= ZF_TILE_W) {
            strip_w = rem;
        } else if (rem < ZF_TILE_W + 32U) {
            strip_w = rem - 32U;
        } else {
            strip_w = ZF_TILE_W;
        }
        uint32_t x1 = x0 + strip_w;

        uint32_t hx0 = (x0 > 0U) ? (x0 - r_tot) : 0U;
        uint32_t hx1 = (x1 < w)  ? (x1 + r_tot) : w;
        uint32_t noisy_len = hx1 - hx0;

        uint32_t p1_x0 = (x0 > 0U) ? (x0 - r2) : 0U;
        uint32_t p1_x1 = (x1 < w)  ? (x1 + r2) : w;
        uint32_t p1_len = p1_x1 - p1_x0;

        uint32_t start_blk = hx0 >> 5;
        uint32_t bit_off = hx0 & 31U;
        uint32_t s_row = seed0;
        for (uint32_t b = 0U; b < start_blk; ++b) {
            s_row = xorshift32_step(s_row);
        }

        int pad_l = (x0 == 0U) ? 1 : 0;
        int pad_r = (x1 == w)  ? 1 : 0;
        const uint8_t *x_idx_p;
        if (fast_idx) {
            x_idx_p = sc->idx_lut + (hx0 % period);
        } else {
            fill_x_idx_chunk(sc->idx_lut, hx0, noisy_len, M, P, S);
            x_idx_p = sc->idx_lut;
        }

        uint32_t p1_out_y  = 0U;
        uint32_t off1      = ZF_ROW_PAD - (x0 - p1_x0);
        uint32_t ring_base = ZF_ROW_PAD - (x0 - hx0);
        uint32_t p2_base   = ZF_ROW_PAD - (x0 - p1_x0);

        Stage2State s2;
        s2.in       = in;
        s2.out      = out;
        s2.sc       = sc;
        s2.dma      = dma;
        s2.x0       = x0;
        s2.strip_w  = strip_w;
        s2.r2       = r2;
        s2.in_place = in_place;
        s2.sharp    = sharp;
        s2.p2_out_y = 0U;

        for (uint32_t y = 0U; y < h; ++y) {
            uint64_t row_addr = src_base + (uint64_t)y * src_stride;
            uint8_t *in_line = sc->dma_in_line + ZF_ROW_PAD;
            const uint8_t *in_ptr;

            if (in_place && x0 > 0U) {
                memcpy(in_line - r_tot, sc->halo_prev + (size_t)y * 4U, r_tot);
                dma->dma_ext_to_idm(in_line, row_addr + x0, hx1 - x0);
                in_ptr = in_line - r_tot;
            } else {
                dma->dma_ext_to_idm(in_line - (x0 - hx0), row_addr + hx0, noisy_len);
                in_ptr = in_line - (x0 - hx0);
            }

            if (in_place && x1 < w) {
                memcpy(sc->halo_prev + (size_t)y * 4U, in_line + (strip_w - r_tot), r_tot);
            }
            if (sharp && in_place) {
                memcpy(sc->src_y_ring[y % 5U], in_line, strip_w);
            }

            uint32_t y_idx = fast_idx ? sc->idx_lut[y % period] : (((y / P) * S + (y % P)) % M);
            const int16_t *gm_row = sc->grain_map + (size_t)y_idx * M;
            uint32_t s_after;

            if (!sharp) {
                uint8_t *dst_slot = (r1 > 0U)
                    ? (sc->ring1.u8[y % 5U] + ring_base)
                    : (sc->ring2.u8[y % 5U] + ring_base);
                s_after = xm6_apply_line_exact(in_ptr, dst_slot, gm_row, x_idx_p,
                                               sc->tone_lut, noisy_len, s_row, bit_off);
                pad_row_u8(dst_slot, noisy_len, (r1 > 0U) ? r1 : r2, pad_l, pad_r);
            } else {
                int16_t *dst_slot = (r1 > 0U)
                    ? (sc->ring1.s16[y % 5U] + ring_base)
                    : (sc->ring2.s16[y % 5U] + ring_base);
                s_after = xm6_apply_line_sharp(in_ptr, dst_slot, gm_row, x_idx_p,
                                               sc->tone_lut, noisy_len, s_row, bit_off);
                pad_row_s16(dst_slot, noisy_len, (r1 > 0U) ? r1 : r2, pad_l, pad_r);
            }

            s_row = multi_strip ? gf2_mat_vec(sc->row_seed_jump, s_row) : s_after;

            if (r1 > 0U) {
                while (p1_out_y < h && (y == h - 1U || p1_out_y + r1 <= y)) {
                    uint32_t oy1 = p1_out_y;
                    if (!sharp) {
                        const uint8_t *a0 = sc->ring1.u8[reflect101((int32_t)oy1 - 2, h) % 5U] + off1;
                        const uint8_t *a1 = sc->ring1.u8[reflect101((int32_t)oy1 - 1, h) % 5U] + off1;
                        const uint8_t *a2 = sc->ring1.u8[oy1 % 5U] + off1;
                        const uint8_t *a3 = sc->ring1.u8[reflect101((int32_t)oy1 + 1, h) % 5U] + off1;
                        const uint8_t *a4 = sc->ring1.u8[reflect101((int32_t)oy1 + 2, h) % 5U] + off1;
                        uint8_t *p2_slot = sc->ring2.u8[oy1 % 5U] + p2_base;
                        xm6_blur5_u8_row(a0, a1, a2, a3, a4, p2_slot, p1_len);
                        pad_row_u8(p2_slot, p1_len, r2, pad_l, pad_r);
                    } else {
                        const int16_t *a0 = sc->ring1.s16[reflect101((int32_t)oy1 - 2, h) % 5U] + off1;
                        const int16_t *a1 = sc->ring1.s16[reflect101((int32_t)oy1 - 1, h) % 5U] + off1;
                        const int16_t *a2 = sc->ring1.s16[oy1 % 5U] + off1;
                        const int16_t *a3 = sc->ring1.s16[reflect101((int32_t)oy1 + 1, h) % 5U] + off1;
                        const int16_t *a4 = sc->ring1.s16[reflect101((int32_t)oy1 + 2, h) % 5U] + off1;
                        int16_t *p2_slot = sc->ring2.s16[oy1 % 5U] + p2_base;
                        xm6_blur5_s16_row(a0, a1, a2, a3, a4, p2_slot, p1_len);
                        pad_row_s16(p2_slot, p1_len, r2, pad_l, pad_r);
                    }
                    pump_stage2(&s2, oy1);
                    p1_out_y++;
                }
            } else {
                pump_stage2(&s2, y);
            }
        }
        x0 = x1;
    }

    return XM6_DSP_OK;
}

void zf_grain_xm6_fill_preset(TFilmGrainInputParam *in,
                              uint8_t intensity,
                              uint8_t size,
                              uint8_t reduced_res,
                              uint8_t blur_mode,
                              uint32_t prng_seed,
                              uint64_t map0_addr,
                              uint64_t map1_addr)
{
    static const uint8_t k_full_w[6]   = { 2U, 3U, 7U, 11U, 16U, 16U };
    static const uint8_t k_full_blur[3]= { 3U, 5U, 9U };
    static const uint8_t k_red_w[6]    = { 2U, 2U, 3U,  4U,  6U,  9U };
    static const uint8_t k_red_blur[3] = { 3U, 3U, 3U };

    in->map_dim      = XM6_ZF_STD_MAP_DIM;
    in->tile_period  = XM6_ZF_STD_TILE_PERIOD;
    in->tile_step    = XM6_ZF_STD_TILE_STEP;
    in->tone_knee_lo = XM6_ZF_STD_KNEE_LO;
    in->tone_knee_hi = XM6_ZF_STD_KNEE_HI;
    in->z8_mode_flags = blur_mode;
    in->prng_seed    = prng_seed;
    in->mapA_dim     = XM6_ZF_STD_MAP_DIM;
    in->mapB_addr    = 0U;
    in->mapB_dim     = XM6_ZF_STD_MAP_DIM;

    if (intensity == 0U || intensity > 6U || size < 1U || size > 3U) {
        in->bypass_flag = 1;
        in->map_blend_weight = 0U;
        in->blur_kernel_size = 0U;
        in->mapA_addr = map0_addr;
        return;
    }
    in->bypass_flag = 0;
    if (reduced_res) {
        in->map_blend_weight = k_red_w[intensity - 1U];
        in->blur_kernel_size = k_red_blur[size - 1U];
        in->mapA_addr        = map0_addr;
    } else {
        in->map_blend_weight = k_full_w[intensity - 1U];
        in->blur_kernel_size = k_full_blur[size - 1U];
        in->mapA_addr        = (intensity == 6U) ? map1_addr : map0_addr;
    }
}

#ifdef XM6_TARGET_Z8_ELF0
/* Direct Slot 39 / 40 binding for Z8 C3.11 z8_xm6_elf0.elf (FW_APP_WORKBUF @ 0x00008000) */
int32_t Z8_FilmGrain_Slot39_40(const TFilmGrainInputParam *in,
                               TFilmGrainOutputParam *out)
{
    void *idm_buf = (void *)(uintptr_t)0x00008000u;
    return zf_grain_xm6_run(in, out, idm_buf, 196608U, NULL);
}
#endif
