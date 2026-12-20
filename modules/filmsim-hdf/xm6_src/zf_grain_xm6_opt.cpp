/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 CEVA-XM6 DSP — Vectorized 256-bit VPU SIMD FilmGrain Kernel (Slot 39 / 40)
 *
 * 100% bit-exact against Nikon Zf C3.01 DSP (EXACT mode) and Z8 EL1 z8_zf_grain.c (SHARP mode).
 * Zero writable globals/.bss, zero malloc, zero floating-point, stack <= 512 B.
 */
#include "zf_grain_xm6_ref.h"
#include "zf_grain_xm6_kernels.h"
#include <string.h>

#if defined(__cevaxm6__)
#include <vec-c.h>
#define XM6_NOINLINE __attribute__((noinline))
#define XM6_COLD     __attribute__((noinline, minsize))
#define XM6_MINSIZE  __attribute__((minsize))
#define XM6_NO_VEC_UNROLL \
    _Pragma("clang loop vectorize(disable)") \
    _Pragma("clang loop unroll(disable)")
#define XM6_UNROLL2
#else
#define XM6_NOINLINE
#define XM6_COLD
#define XM6_MINSIZE
#define XM6_NO_VEC_UNROLL
#define XM6_UNROLL2
#endif

#define ZF_TILE_W       1024U
#define ZF_TILE_W_10B   960U  /* Multiple of 48 px -> (x0/3)*4 is 64B aligned for 10-bit 3-in-4 */
#define ZF_ROW_PAD      32U   /* 32B aligned left pad for fast 256b VPU loads */
#define ZF_ROW_STRIDE   1088U /* 32 left + 1024 + 32 right, multiple of 32B */
#define ZF_MAX_HEIGHT   8256U
#define ZF_IDX_BUF_LEN  1472U

/* ============================================================================
 * Optional Z8 ELF0 Hardware NikonDMA Declarations (Phase 1 Verified ABI)
 * ============================================================================ */
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
typedef struct {
    uint32_t w[8]; /* 32 bytes; MUST be zero-initialized before CreateDescriptor1D! */
} NikonDmaDesc;

extern "C" {
void _ZN8NikonDMA18CreateDescriptor1DEPNS_10DescriptorEjjNS_12TRANSFER_DIRENS_13TRANSFER_MODEE(
    NikonDmaDesc *desc, uint32_t channel, uint32_t length, uint32_t dir, uint32_t mode);
uint32_t _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
    void *dst, const void *src, const NikonDmaDesc *desc);
void _ZN8NikonDMA11WaitRequestEjj(uint32_t channel, uint32_t sync_token);
}

#define NIKON_DMA_CH_READ   0U /* EXT_TO_INT, sync @ IDM 0x0003b800 */
#define NIKON_DMA_CH_WRITE  1U /* INT_TO_EXT, sync @ DRAM 0x41930000 */
#define NIKON_DMA_DIR_E2I   0U
#define NIKON_DMA_DIR_I2E   1U
#define NIKON_DMA_MODE_RAW  0U
#define NIKON_DMA_MODE_10B  4U /* EXPEED 7 hardware 10-bit 3-in-4 unpack/pack (length = 3*groups) */

static XM6_NOINLINE uint32_t nikon_dma_kick_e2i(void *idm_dst, uint64_t ext_src_addr, const NikonDmaDesc *desc)
{
    return _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
        idm_dst, (const void *)(uintptr_t)(uint32_t)ext_src_addr, desc);
}

static XM6_NOINLINE uint32_t nikon_dma_kick_i2e(uint64_t ext_dst_addr, const void *idm_src, const NikonDmaDesc *desc)
{
    return _ZN8NikonDMA15DispatchRequestEPvPKvPKNS_10DescriptorE(
        (void *)(uintptr_t)(uint32_t)ext_dst_addr, idm_src, desc);
}

static XM6_NOINLINE void nikon_dma_prep_1d_mode(NikonDmaDesc *desc, uint32_t ch,
                                                uint32_t length, uint32_t dir, uint32_t mode)
{
    memset(desc, 0, sizeof(*desc));
    _ZN8NikonDMA18CreateDescriptor1DEPNS_10DescriptorEjjNS_12TRANSFER_DIRENS_13TRANSFER_MODEE(
        desc, ch, length, dir, mode);
}

static inline void nikon_dma_prep_1d(NikonDmaDesc *desc, uint32_t ch, uint32_t bytes, uint32_t dir)
{
    nikon_dma_prep_1d_mode(desc, ch, bytes, dir, NIKON_DMA_MODE_RAW);
}

static XM6_NOINLINE void nikon_dma_ext_to_idm_sync(void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    if (bytes == 0U) return;
    NikonDmaDesc desc;
    nikon_dma_prep_1d(&desc, NIKON_DMA_CH_READ, bytes, NIKON_DMA_DIR_E2I);
    uint32_t tok = nikon_dma_kick_e2i(idm_dst, ext_src_addr, &desc);
    _ZN8NikonDMA11WaitRequestEjj(NIKON_DMA_CH_READ, tok);
}

static XM6_NOINLINE void nikon_dma_idm_to_ext_sync(uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes)
{
    if (bytes == 0U) return;
    NikonDmaDesc desc;
    nikon_dma_prep_1d(&desc, NIKON_DMA_CH_WRITE, bytes, NIKON_DMA_DIR_I2E);
    uint32_t tok = nikon_dma_kick_i2e(ext_dst_addr, idm_src, &desc);
    _ZN8NikonDMA11WaitRequestEjj(NIKON_DMA_CH_WRITE, tok);
}

extern "C" XM6_COLD XM6_MINSIZE void zf_xm6_nikon_dma_u10_sync(void *idm_ptr, uint64_t ext_addr, uint32_t n3, uint32_t is_write)
{
    if (n3 == 0U) return;
    NikonDmaDesc desc;
    uint32_t ch = is_write ? NIKON_DMA_CH_WRITE : NIKON_DMA_CH_READ;
    nikon_dma_prep_1d_mode(&desc, ch, n3, is_write ? NIKON_DMA_DIR_I2E : NIKON_DMA_DIR_E2I, NIKON_DMA_MODE_10B);
    uint32_t tok = is_write ? nikon_dma_kick_i2e(ext_addr, idm_ptr, &desc)
                            : nikon_dma_kick_e2i(idm_ptr, ext_addr, &desc);
    _ZN8NikonDMA11WaitRequestEjj(ch, tok);
}
#endif

/* 256-bit VPU fast block copy for direct/simulator DMA fallback */
static XM6_NOINLINE void xm6_vpu_memcpy(void * __restrict dst_p, const void * __restrict src_p, uint32_t bytes)
{
    uint8_t *d = (uint8_t *)dst_p;
    const uint8_t *s = (const uint8_t *)src_p;
    uint32_t i = 0U;
#if defined(__cevaxm6__)
    XM6_UNROLL2
    for (; i + 32U <= bytes; i += 32U) {
        *(uchar32 *)(d + i) = *(const uchar32 *)(s + i);
    }
#endif
    XM6_NO_VEC_UNROLL
    for (; i < bytes; ++i) {
        d[i] = s[i];
    }
}

static void default_dma_ext_to_idm(void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    xm6_vpu_memcpy(idm_dst, (const void *)(uintptr_t)ext_src_addr, bytes);
}

static void default_dma_idm_to_ext(uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes)
{
    xm6_vpu_memcpy((void *)(uintptr_t)ext_dst_addr, idm_src, bytes);
}

/* ============================================================================
 * Scalar Reference Helpers (Border / Tail / Setup)
 * ============================================================================ */

static XM6_NOINLINE uint32_t zf_udiv32(uint32_t n, uint32_t d)
{
    return n / d;
}

static inline uint32_t zf_umod32(uint32_t n, uint32_t d)
{
    return n - zf_udiv32(n, d) * d;
}

/* Exact fast mod-5 for 0 <= v <= 65535 (ZERO __udivmodsi4 libgcc calls under minsize!) */
static inline uint32_t zf_mod5(uint32_t v)
{
    uint32_t q = (v * 52429U) >> 18;
    return v - q * 5U;
}

static inline int32_t asr_s32(int32_t v, unsigned shift)
{
    uint32_t u = (uint32_t)v;
    uint32_t sign = (v < 0) ? (~UINT32_C(0) << (32U - shift)) : UINT32_C(0);
    return (int32_t)((u >> shift) | sign);
}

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

static inline uint32_t reflect101(int32_t i, uint32_t n)
{
    if (n <= 1U) return 0U;
    int32_t max_i = (int32_t)(n - 1U);
    XM6_NO_VEC_UNROLL
    while (i < 0 || i > max_i) {
        if (i < 0) i = -i;
        if (i > max_i) i = 2 * max_i - i;
    }
    return (uint32_t)i;
}

extern "C" XM6_COLD uint32_t zf_xm6_gf2_mat_vec(const uint32_t mat[32], uint32_t v)
{
    uint32_t out = 0U;
    XM6_NO_VEC_UNROLL
    for (uint32_t b = 0U; b < 32U; ++b) {
        if ((v >> b) & 1U) out ^= mat[b];
    }
    return out;
}

static XM6_COLD void gf2_mat_mul(const uint32_t a[32], const uint32_t b[32], uint32_t out[32])
{
    XM6_NO_VEC_UNROLL
    for (uint32_t j = 0U; j < 32U; ++j) {
        out[j] = zf_xm6_gf2_mat_vec(a, b[j]);
    }
}

extern "C" XM6_COLD void zf_xm6_build_xorshift_jump_matrix(uint32_t steps, uint32_t out_mat[32],
                                                           uint32_t base[32], uint32_t tmp[32])
{
    XM6_NO_VEC_UNROLL
    for (uint32_t i = 0U; i < 32U; ++i) {
        out_mat[i] = UINT32_C(1) << i;
        base[i] = xorshift32_step(UINT32_C(1) << i);
    }
    uint32_t e = steps;
    while (e > 0U) {
        if (e & 1U) {
            gf2_mat_mul(base, out_mat, tmp);
            XM6_NO_VEC_UNROLL
            for (uint32_t i = 0U; i < 32U; ++i) out_mat[i] = tmp[i];
        }
        e >>= 1;
        if (e > 0U) {
            gf2_mat_mul(base, base, tmp);
            XM6_NO_VEC_UNROLL
            for (uint32_t i = 0U; i < 32U; ++i) base[i] = tmp[i];
        }
    }
}

extern "C" XM6_COLD void zf_xm6_pad_row_u8(uint8_t *row, uint32_t len, uint32_t r, int pad_l, int pad_r)
{
    if (pad_l) {
        if (len > 2U) {
            row[-1] = row[1];
            if (r >= 2U) row[-2] = row[2];
        } else {
            XM6_NO_VEC_UNROLL
            for (uint32_t k = 1U; k <= r; ++k) row[-(int32_t)k] = row[reflect101(-(int32_t)k, len)];
        }
    }
    if (pad_r) {
        if (len > 2U) {
            row[len] = row[len - 2U];
            if (r >= 2U) row[len + 1U] = row[len - 3U];
        } else {
            XM6_NO_VEC_UNROLL
            for (uint32_t k = 1U; k <= r; ++k)
                row[len - 1U + k] = row[reflect101((int32_t)(len - 1U) + (int32_t)k, len)];
        }
    }
}

extern "C" XM6_COLD void zf_xm6_pad_row_s16(int16_t *row, uint32_t len, uint32_t r, int pad_l, int pad_r)
{
    if (pad_l) {
        if (len > 2U) {
            row[-1] = row[1];
            if (r >= 2U) row[-2] = row[2];
        } else {
            XM6_NO_VEC_UNROLL
            for (uint32_t k = 1U; k <= r; ++k) row[-(int32_t)k] = row[reflect101(-(int32_t)k, len)];
        }
    }
    if (pad_r) {
        if (len > 2U) {
            row[len] = row[len - 2U];
            if (r >= 2U) row[len + 1U] = row[len - 3U];
        } else {
            XM6_NO_VEC_UNROLL
            for (uint32_t k = 1U; k <= r; ++k)
                row[len - 1U + k] = row[reflect101((int32_t)(len - 1U) + (int32_t)k, len)];
        }
    }
}

/* ============================================================================
 * IDM Workspace Layout (Fits in <= 128 KiB of 192 KiB FW_APP_WORKBUF @ 0x8000)
 * ============================================================================ */
typedef struct {
    int16_t  grain_map[XM6_ZF_MAP_DIM_MAX * XM6_ZF_MAP_DIM_MAX] __attribute__((aligned(32))); /* 32,768 B */
    uint8_t  halo_prev[ZF_MAX_HEIGHT * 4U]                      __attribute__((aligned(32))); /* 33,024 B */
    union {
        uint8_t u8[5][ZF_ROW_STRIDE];
        int8_t  s8[5][ZF_ROW_STRIDE];
        int16_t s16[5][ZF_ROW_STRIDE];
    } ring1 __attribute__((aligned(32)));                                                     /* 10,880 B */
    union {
        uint8_t u8[5][ZF_ROW_STRIDE];
        int8_t  s8[5][ZF_ROW_STRIDE];
        int16_t s16[5][ZF_ROW_STRIDE];
    } ring2 __attribute__((aligned(32)));                                                     /* 10,880 B */
    uint8_t  src_y_ring[8][ZF_ROW_STRIDE]                       __attribute__((aligned(32))); /*  8,704 B */
    uint16_t src_y10_ring[8][ZF_ROW_STRIDE]                     __attribute__((aligned(32))); /* 17,408 B */
    uint8_t  dma_in_line[2][ZF_ROW_STRIDE]                      __attribute__((aligned(32))); /*  2,176 B */
    union {
        uint8_t  u8[2][ZF_ROW_STRIDE];
        uint16_t u16[2][ZF_ROW_STRIDE];
    } dma_out_line                                              __attribute__((aligned(32))); /*  4,352 B */
    union {
        int16_t s16[ZF_ROW_STRIDE];
        int8_t  s8[ZF_ROW_STRIDE];
    } stage_out __attribute__((aligned(32)));                                                 /*  2,176 B */
    uint8_t  idx_lut[ZF_IDX_BUF_LEN + 32U]                      __attribute__((aligned(32))); /*  1,504 B */
    uint8_t  tone_lut[256]                                      __attribute__((aligned(32))); /*    256 B */
    uint32_t row_seed_jump[32];                                                               /*    128 B */
    uint32_t gf2_a[32];                                                                       /*    128 B */
    uint32_t gf2_b[32];                                                                       /*    128 B */
    int32_t  std_tone_32_223;                                                                 /*      4 B */
    int32_t  gm_small_127;                                                                    /*      4 B */
    int32_t  gm_small_511;                                                                    /*      4 B */
    int32_t  gm_small_16383;                                                                  /*      4 B */
} Xm6ZfIdmScratch;

typedef char xm6_zf_opt_chk_idm[(sizeof(Xm6ZfIdmScratch) <= XM6_ZF_IDM_WORKSPACE_BYTES) ? 1 : -1];

/* ============================================================================
 * 256-bit CEVA-XM6 VPU SIMD Row Kernels
 * ============================================================================ */

#if defined(__cevaxm6__)

static inline ushort16 xm6_make_bitmasks(void)
{
    return (ushort16){
        1U, 2U, 4U, 8U, 16U, 32U, 64U, 128U,
        256U, 512U, 1024U, 2048U, 4096U, 8192U, 16384U, 32768U
    };
}

static inline short16 xm6_round_sym_int16_to_s16(int16 acc, int half, unsigned char shift)
{
    int8 a0 = acc.lo;
    int8 a1 = acc.hi;
    int8 adj0 = vshiftr(a0, (unsigned char)31);
    int8 adj1 = vshiftr(a1, (unsigned char)31);
    int8 r0 = vshiftr(a0 + (int8)half + adj0, shift);
    int8 r1 = vshiftr(a1 + (int8)half + adj1, shift);
    int16 r;
    r.lo = r0;
    r.hi = r1;
    return vcast(sat, r);
}

static inline char32 xm6_round_sym_short32_to_s8(short32 acc, short half_neg, short half_pos, unsigned char shift)
{
    short16 b_lo = vcmpmov(lt, acc.lo, (short)0, half_neg, half_pos);
    short16 b_hi = vcmpmov(lt, acc.hi, (short)0, half_neg, half_pos);
    short32 r;
    r.lo = vshiftr((short16)(acc.lo + b_lo), shift);
    r.hi = vshiftr((short16)(acc.hi + b_hi), shift);
    return vcast(r);
}

/* VPU Target #1: ApplyMaptoImageLine (EXACT mode, 32 px/iter) */
extern "C" XM6_NOINLINE uint32_t zf_xm6_apply_line_exact(const uint8_t * __restrict src_y,
                                                         uint8_t * __restrict dst_noisy,
                                                         const int16_t * __restrict gm_row,
                                                         const uint8_t * __restrict x_idx,
                                                         const uint8_t * __restrict tone_lut,
                                                         uint32_t width,
                                                         uint32_t prng_state,
                                                         uint32_t bit_offset,
                                                         int std_tone)
{
    uint32_t x = 0U;
    uint32_t state = prng_state;

    if (bit_offset != 0U && x < width) {
        state = xorshift32_step(state);
        XM6_NO_VEC_UNROLL
        for (uint32_t b = bit_offset; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            int32_t delta = asr_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
            dst_noisy[x] = clamp_u8((int32_t)yv + delta);
        }
    }

    const ushort16 bit_masks = xm6_make_bitmasks();

    if (std_tone) {
        const uchar32 v255 = (uchar32)255U;
        const uchar32 v32  = (uchar32)32U;
        XM6_UNROLL2
        while (x + 32U <= width) {
            state = xorshift32_step(state);
            uint32_t bits = state;

            uchar32 y32 = *(const uchar32 *)(src_y + x);
            char32 xi32 = *(const char32 *)(x_idx + x);

            uchar32 m_y = vmin(y32, (uchar32)(v255 - y32));
            uchar32 c_y = vmin(m_y, v32);
            uchar32 t32 = c_y + c_y;

            short16 g_lo = vpld(gm_row, xi32.lo);
            short16 g_hi = vpld(gm_row, xi32.hi);

            ushort16 m_lo = (ushort16)(uint16_t)(bits & 0xFFFFU);
            ushort16 m_hi = (ushort16)(uint16_t)(bits >> 16);
            short16 sg_lo = vcmpmov(neq, (ushort16)(m_lo & bit_masks), (unsigned short)0U, g_lo, vneg(g_lo));
            short16 sg_hi = vcmpmov(neq, (ushort16)(m_hi & bit_masks), (unsigned short)0U, g_hi, vneg(g_hi));

            short16 d_lo = vmpy(sg_lo, (ushort16)vcast(t32.lo), (unsigned char)6U);
            short16 d_hi = vmpy(sg_hi, (ushort16)vcast(t32.hi), (unsigned char)6U);

            short16 r_lo = (short16)vcast(y32.lo) + d_lo;
            short16 r_hi = (short16)vcast(y32.hi) + d_hi;

            vst(satu, r_lo, dst_noisy + x);
            vst(satu, r_hi, dst_noisy + x + 16U);
            x += 32U;
        }
    } else {
        XM6_UNROLL2
        while (x + 32U <= width) {
            state = xorshift32_step(state);
            uint32_t bits = state;

            uchar32 y32 = *(const uchar32 *)(src_y + x);
            char32 xi32 = *(const char32 *)(x_idx + x);

            short16 g_lo = vpld(gm_row, xi32.lo);
            short16 g_hi = vpld(gm_row, xi32.hi);

            ushort16 y_lo = vcast(y32.lo);
            ushort16 y_hi = vcast(y32.hi);
            ushort16 t_lo = vpldus16(tone_lut, (short16)y_lo);
            ushort16 t_hi = vpldus16(tone_lut, (short16)y_hi);

            ushort16 m_lo = (ushort16)(uint16_t)(bits & 0xFFFFU);
            ushort16 m_hi = (ushort16)(uint16_t)(bits >> 16);
            short16 sg_lo = vcmpmov(neq, (ushort16)(m_lo & bit_masks), (unsigned short)0U, g_lo, vneg(g_lo));
            short16 sg_hi = vcmpmov(neq, (ushort16)(m_hi & bit_masks), (unsigned short)0U, g_hi, vneg(g_hi));

            short16 d_lo = vmpy(sg_lo, t_lo, (unsigned char)6U);
            short16 d_hi = vmpy(sg_hi, t_hi, (unsigned char)6U);

            vst(satu, (short16)((short16)y_lo + d_lo), dst_noisy + x);
            vst(satu, (short16)((short16)y_hi + d_hi), dst_noisy + x + 16U);
            x += 32U;
        }
    }

    if (x < width) {
        state = xorshift32_step(state);
        XM6_NO_VEC_UNROLL
        for (uint32_t b = 0U; x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            int32_t delta = asr_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
            dst_noisy[x] = clamp_u8((int32_t)yv + delta);
        }
    }
    return state;
}

/* VPU Target #2a: ApplyMaptoImageLine (SHARP int8 fast mode when max_abs <= 127, 32 px/iter) */
extern "C" XM6_NOINLINE uint32_t zf_xm6_apply_line_sharp_s8(const uint8_t * __restrict src_y,
                                                            int8_t * __restrict dst_delta,
                                                            const int16_t * __restrict gm_row,
                                                            const uint8_t * __restrict x_idx,
                                                            const uint8_t * __restrict tone_lut,
                                                            uint32_t width,
                                                            uint32_t prng_state,
                                                            uint32_t bit_offset,
                                                            int std_tone)
{
    uint32_t x = 0U;
    uint32_t state = prng_state;

    if (bit_offset != 0U && x < width) {
        state = xorshift32_step(state);
        XM6_NO_VEC_UNROLL
        for (uint32_t b = bit_offset; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = (int8_t)round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
        }
    }

    const ushort16 bit_masks = xm6_make_bitmasks();
    const uchar32 v255 = (uchar32)255U;
    const uchar32 v32  = (uchar32)32U;

    XM6_UNROLL2
    while (x + 32U <= width) {
        state = xorshift32_step(state);
        uint32_t bits = state;

        uchar32 y32 = *(const uchar32 *)(src_y + x);
        char32 xi32 = *(const char32 *)(x_idx + x);

        short16 g_lo = vpld(gm_row, xi32.lo);
        short16 g_hi = vpld(gm_row, xi32.hi);

        short16 t_lo, t_hi;
        if (std_tone) {
            uchar32 m_y = vmin(y32, (uchar32)(v255 - y32));
            uchar32 c_y = vmin(m_y, v32);
            uchar32 t32 = c_y + c_y;
            t_lo = (short16)vcast(t32.lo);
            t_hi = (short16)vcast(t32.hi);
        } else {
            t_lo = (short16)vpldus16(tone_lut, (short16)vcast(y32.lo));
            t_hi = (short16)vpldus16(tone_lut, (short16)vcast(y32.hi));
        }

        ushort16 m_lo = (ushort16)(uint16_t)(bits & 0xFFFFU);
        ushort16 m_hi = (ushort16)(uint16_t)(bits >> 16);
        short16 sg_lo = vcmpmov(neq, (ushort16)(m_lo & bit_masks), (unsigned short)0U, g_lo, vneg(g_lo));
        short16 sg_hi = vcmpmov(neq, (ushort16)(m_hi & bit_masks), (unsigned short)0U, g_hi, vneg(g_hi));

        short32 prod;
        prod.lo = sg_lo * t_lo;
        prod.hi = sg_hi * t_hi;
        *(char32 *)(dst_delta + x) = xm6_round_sym_short32_to_s8(prod, (short)31, (short)32, (unsigned char)6U);
        x += 32U;
    }

    if (x < width) {
        state = xorshift32_step(state);
        XM6_NO_VEC_UNROLL
        for (uint32_t b = 0U; x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = (int8_t)round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
        }
    }
    return state;
}

/* VPU Target #2b: ApplyMaptoImageLine (SHARP generic int16 mode when max_abs > 127, 32 px/iter) */
extern "C" XM6_NOINLINE uint32_t zf_xm6_apply_line_sharp_s16(const uint8_t * __restrict src_y,
                                                             int16_t * __restrict dst_delta,
                                                             const int16_t * __restrict gm_row,
                                                             const uint8_t * __restrict x_idx,
                                                             const uint8_t * __restrict tone_lut,
                                                             uint32_t width,
                                                             uint32_t prng_state,
                                                             uint32_t bit_offset,
                                                             int std_tone,
                                                             int gm_small_511)
{
    uint32_t x = 0U;
    uint32_t state = prng_state;

    if (bit_offset != 0U && x < width) {
        state = xorshift32_step(state);
        XM6_NO_VEC_UNROLL
        for (uint32_t b = bit_offset; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = clamp_s16(round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
    }

    const ushort16 bit_masks = xm6_make_bitmasks();

    if (std_tone && gm_small_511) {
        const uchar32 v255 = (uchar32)255U;
        const uchar32 v32  = (uchar32)32U;
        XM6_UNROLL2
        while (x + 32U <= width) {
            state = xorshift32_step(state);
            uint32_t bits = state;
            uchar32 y32 = *(const uchar32 *)(src_y + x);
            char32 xi32 = *(const char32 *)(x_idx + x);

            uchar32 m_y = vmin(y32, (uchar32)(v255 - y32));
            uchar32 c_y = vmin(m_y, v32);
            uchar32 t32 = c_y + c_y;

            short16 g_lo = vpld(gm_row, xi32.lo);
            short16 g_hi = vpld(gm_row, xi32.hi);
            ushort16 m_lo = (ushort16)(uint16_t)(bits & 0xFFFFU);
            ushort16 m_hi = (ushort16)(uint16_t)(bits >> 16);
            short16 sg_lo = vcmpmov(neq, (ushort16)(m_lo & bit_masks), (unsigned short)0U, g_lo, vneg(g_lo));
            short16 sg_hi = vcmpmov(neq, (ushort16)(m_hi & bit_masks), (unsigned short)0U, g_hi, vneg(g_hi));

            short16 p_lo = sg_lo * (short16)vcast(t32.lo);
            short16 p_hi = sg_hi * (short16)vcast(t32.hi);
            short16 b_lo = vcmpmov(lt, p_lo, (short)0, (short)31, (short)32);
            short16 b_hi = vcmpmov(lt, p_hi, (short)0, (short)31, (short)32);

            *(short16 *)(dst_delta + x)       = vshiftr((short16)(p_lo + b_lo), (unsigned char)6U);
            *(short16 *)(dst_delta + x + 16U) = vshiftr((short16)(p_hi + b_hi), (unsigned char)6U);
            x += 32U;
        }
    } else {
        while (x + 32U <= width) {
            state = xorshift32_step(state);
            uint32_t bits = state;
            uchar32 y32 = *(const uchar32 *)(src_y + x);
            char32 xi32 = *(const char32 *)(x_idx + x);

            short16 g_lo = vpld(gm_row, xi32.lo);
            short16 g_hi = vpld(gm_row, xi32.hi);
            ushort16 t_lo = vpldus16(tone_lut, (short16)vcast(y32.lo));
            ushort16 t_hi = vpldus16(tone_lut, (short16)vcast(y32.hi));
            ushort16 m_lo = (ushort16)(uint16_t)(bits & 0xFFFFU);
            ushort16 m_hi = (ushort16)(uint16_t)(bits >> 16);
            short16 sg_lo = vcmpmov(neq, (ushort16)(m_lo & bit_masks), (unsigned short)0U, g_lo, vneg(g_lo));
            short16 sg_hi = vcmpmov(neq, (ushort16)(m_hi & bit_masks), (unsigned short)0U, g_hi, vneg(g_hi));

            *(short16 *)(dst_delta + x)       = xm6_round_sym_int16_to_s16(vmpy(sg_lo, t_lo), 32, 6U);
            *(short16 *)(dst_delta + x + 16U) = xm6_round_sym_int16_to_s16(vmpy(sg_hi, t_hi), 32, 6U);
            x += 32U;
        }
    }

    if (x < width) {
        state = xorshift32_step(state);
        XM6_NO_VEC_UNROLL
        for (uint32_t b = 0U; x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = clamp_s16(round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
    }
    return state;
}

/* VPU Target #3: UpdateBlurLine_3 (EXACT uint8, 32 px/iter via uchar32 vaddmac) */
extern "C" XM6_NOINLINE void zf_xm6_blur3_u8_row(const uint8_t * __restrict r0,
                                                 const uint8_t * __restrict r1,
                                                 const uint8_t * __restrict r2,
                                                 uint8_t * __restrict out,
                                                 uint32_t width)
{
    uint32_t x = 0U;
    XM6_UNROLL2
    for (; x + 32U <= width; x += 32U) {
        ushort32 acc = vmpy(*(const uchar32 *)(r1 + x), (unsigned char)4U);
        acc = vaddmac(*(const uchar32 *)(r0 + x),     *(const uchar32 *)(r2 + x),     (unsigned char)2U, acc);
        acc = vaddmac(*(const uchar32 *)(r1 + x - 1), *(const uchar32 *)(r1 + x + 1), (unsigned char)2U, acc);
        acc = vaddmac(*(const uchar32 *)(r0 + x - 1), *(const uchar32 *)(r0 + x + 1), (unsigned char)1U, acc);
        *(uchar32 *)(out + x) = vaddmac(*(const uchar32 *)(r2 + x - 1), *(const uchar32 *)(r2 + x + 1), (unsigned char)1U, (unsigned char)4U, acc);
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        uint32_t vl = (uint32_t)r0[i - 1] + ((uint32_t)r1[i - 1] << 1) + (uint32_t)r2[i - 1];
        uint32_t vc = (uint32_t)r0[i]     + ((uint32_t)r1[i]     << 1) + (uint32_t)r2[i];
        uint32_t vr = (uint32_t)r0[i + 1] + ((uint32_t)r1[i + 1] << 1) + (uint32_t)r2[i + 1];
        out[x] = (uint8_t)((vl + (vc << 1) + vr) >> 4);
    }
}

/* VPU Target #4: UpdateBlurLine_5 (EXACT uint8, octagonal K5 / 256, 32 px/iter via uchar32 vaddmac) */
extern "C" XM6_NOINLINE void zf_xm6_blur5_u8_row(const uint8_t * __restrict r0,
                                          const uint8_t * __restrict r1,
                                          const uint8_t * __restrict r2,
                                          const uint8_t * __restrict r3,
                                          const uint8_t * __restrict r4,
                                          uint8_t * __restrict out,
                                          uint32_t width)
{
    uint32_t x = 0U;
    XM6_UNROLL2
    for (; x + 32U <= width; x += 32U) {
        ushort32 acc = vmpy(*(const uchar32 *)(r2 + x), (unsigned char)40U);
        acc = vaddmac(*(const uchar32 *)(r2 + x - 1), *(const uchar32 *)(r2 + x + 1), (unsigned char)26U, acc);
        acc = vaddmac(*(const uchar32 *)(r1 + x),     *(const uchar32 *)(r3 + x),     (unsigned char)26U, acc);
        acc = vaddmac(*(const uchar32 *)(r1 + x - 1), *(const uchar32 *)(r3 + x - 1), (unsigned char)15U, acc);
        acc = vaddmac(*(const uchar32 *)(r1 + x + 1), *(const uchar32 *)(r3 + x + 1), (unsigned char)15U, acc);
        acc = vaddmac(*(const uchar32 *)(r2 + x - 2), *(const uchar32 *)(r2 + x + 2), (unsigned char)7U,  acc);
        acc = vaddmac(*(const uchar32 *)(r0 + x),     *(const uchar32 *)(r4 + x),     (unsigned char)7U,  acc);
        acc = vaddmac(*(const uchar32 *)(r1 + x - 2), *(const uchar32 *)(r3 + x - 2), (unsigned char)3U,  acc);
        acc = vaddmac(*(const uchar32 *)(r1 + x + 2), *(const uchar32 *)(r3 + x + 2), (unsigned char)3U,  acc);
        acc = vaddmac(*(const uchar32 *)(r0 + x - 1), *(const uchar32 *)(r4 + x - 1), (unsigned char)3U,  acc);
        *(uchar32 *)(out + x) = vaddmac(*(const uchar32 *)(r0 + x + 1), *(const uchar32 *)(r4 + x + 1), (unsigned char)3U, (unsigned char)8U, acc);
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        uint32_t s0_m2 = r2[i - 2], s0_m1 = r2[i - 1], s0_0 = r2[i], s0_p1 = r2[i + 1], s0_p2 = r2[i + 2];
        uint32_t s1_m2 = (uint32_t)r1[i - 2] + r3[i - 2];
        uint32_t s1_m1 = (uint32_t)r1[i - 1] + r3[i - 1];
        uint32_t s1_0  = (uint32_t)r1[i]     + r3[i];
        uint32_t s1_p1 = (uint32_t)r1[i + 1] + r3[i + 1];
        uint32_t s1_p2 = (uint32_t)r1[i + 2] + r3[i + 2];
        uint32_t s2_m1 = (uint32_t)r0[i - 1] + r4[i - 1];
        uint32_t s2_0  = (uint32_t)r0[i]     + r4[i];
        uint32_t s2_p1 = (uint32_t)r0[i + 1] + r4[i + 1];
        uint32_t acc = 40U * s0_0
                     + 26U * (s0_m1 + s0_p1 + s1_0)
                     + 15U * (s1_m1 + s1_p1)
                     +  7U * (s0_m2 + s0_p2 + s2_0)
                     +  3U * (s1_m2 + s1_p2 + s2_m1 + s2_p1);
        out[x] = (uint8_t)(acc >> 8);
    }
}

/* VPU Target #5a: UpdateBlurLine_3 (SHARP int8 fast path, 32 px/iter via dual-acc char32 vmac) */
extern "C" XM6_NOINLINE void zf_xm6_blur3_s8_row(const int8_t * __restrict r0,
                                                 const int8_t * __restrict r1,
                                                 const int8_t * __restrict r2,
                                                 int8_t * __restrict out,
                                                 uint32_t width)
{
    uint32_t x = 0U;
    for (; x + 32U <= width; x += 32U) {
        short32 acc0 = vmpy(*(const char32 *)(r1 + x), (unsigned char)4U);
        short32 acc1 = vmpy(*(const char32 *)(r0 + x), (unsigned char)2U);
        acc0 = vmac(*(const char32 *)(r2 + x),     (unsigned char)2U, acc0);
        acc1 = vmac(*(const char32 *)(r1 + x - 1), (unsigned char)2U, acc1);
        acc0 = vmac(*(const char32 *)(r1 + x + 1), (unsigned char)2U, acc0);
        acc1 = vmac(*(const char32 *)(r0 + x - 1), (unsigned char)1U, acc1);
        acc0 = vmac(*(const char32 *)(r0 + x + 1), (unsigned char)1U, acc0);
        acc1 = vmac(*(const char32 *)(r2 + x - 1), (unsigned char)1U, acc1);
        acc0 = vmac(*(const char32 *)(r2 + x + 1), (unsigned char)1U, acc0);
        short32 acc;
        acc.lo = acc0.lo + acc1.lo;
        acc.hi = acc0.hi + acc1.hi;
        *(char32 *)(out + x) = xm6_round_sym_short32_to_s8(acc, (short)7, (short)8, (unsigned char)4U);
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        int32_t vl = (int32_t)r0[i - 1] + 2 * (int32_t)r1[i - 1] + (int32_t)r2[i - 1];
        int32_t vc = (int32_t)r0[i]     + 2 * (int32_t)r1[i]     + (int32_t)r2[i];
        int32_t vr = (int32_t)r0[i + 1] + 2 * (int32_t)r1[i + 1] + (int32_t)r2[i + 1];
        out[x] = (int8_t)round_sym_s32(vl + 2 * vc + vr, 4U);
    }
}

/* VPU Target #6a: UpdateBlurLine_5 (SHARP int8 fast path, 32 px/iter via 4-acc char32 vmac) */
extern "C" XM6_NOINLINE void zf_xm6_blur5_s8_row(const int8_t * __restrict r0,
                                          const int8_t * __restrict r1,
                                          const int8_t * __restrict r2,
                                          const int8_t * __restrict r3,
                                          const int8_t * __restrict r4,
                                          int8_t * __restrict out,
                                          uint32_t width)
{
    uint32_t x = 0U;
    for (; x + 32U <= width; x += 32U) {
        short32 a0 = vmpy(*(const char32 *)(r2 + x),     (unsigned char)40U);
        short32 a1 = vmpy(*(const char32 *)(r2 + x - 1), (unsigned char)26U);
        short32 a2 = vmpy(*(const char32 *)(r2 + x + 1), (unsigned char)26U);
        short32 a3 = vmpy(*(const char32 *)(r1 + x),     (unsigned char)26U);
        a0 = vmac(*(const char32 *)(r3 + x),     (unsigned char)26U, a0);
        a1 = vmac(*(const char32 *)(r1 + x - 1), (unsigned char)15U, a1);
        a2 = vmac(*(const char32 *)(r3 + x - 1), (unsigned char)15U, a2);
        a3 = vmac(*(const char32 *)(r1 + x + 1), (unsigned char)15U, a3);
        a0 = vmac(*(const char32 *)(r3 + x + 1), (unsigned char)15U, a0);
        a1 = vmac(*(const char32 *)(r2 + x - 2), (unsigned char)7U,  a1);
        a2 = vmac(*(const char32 *)(r2 + x + 2), (unsigned char)7U,  a2);
        a3 = vmac(*(const char32 *)(r0 + x),     (unsigned char)7U,  a3);
        a0 = vmac(*(const char32 *)(r4 + x),     (unsigned char)7U,  a0);
        a1 = vmac(*(const char32 *)(r1 + x - 2), (unsigned char)3U,  a1);
        a2 = vmac(*(const char32 *)(r3 + x - 2), (unsigned char)3U,  a2);
        a3 = vmac(*(const char32 *)(r1 + x + 2), (unsigned char)3U,  a3);
        a0 = vmac(*(const char32 *)(r3 + x + 2), (unsigned char)3U,  a0);
        a1 = vmac(*(const char32 *)(r0 + x - 1), (unsigned char)3U,  a1);
        a2 = vmac(*(const char32 *)(r4 + x - 1), (unsigned char)3U,  a2);
        a3 = vmac(*(const char32 *)(r0 + x + 1), (unsigned char)3U,  a3);
        a0 = vmac(*(const char32 *)(r4 + x + 1), (unsigned char)3U,  a0);
        short32 acc;
        acc.lo = (a0.lo + a1.lo) + (a2.lo + a3.lo);
        acc.hi = (a0.hi + a1.hi) + (a2.hi + a3.hi);
        *(char32 *)(out + x) = xm6_round_sym_short32_to_s8(acc, (short)127, (short)128, (unsigned char)8U);
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        int32_t s0_m2 = r2[i - 2], s0_m1 = r2[i - 1], s0_0 = r2[i], s0_p1 = r2[i + 1], s0_p2 = r2[i + 2];
        int32_t s1_m2 = (int32_t)r1[i - 2] + (int32_t)r3[i - 2];
        int32_t s1_m1 = (int32_t)r1[i - 1] + (int32_t)r3[i - 1];
        int32_t s1_0  = (int32_t)r1[i]     + (int32_t)r3[i];
        int32_t s1_p1 = (int32_t)r1[i + 1] + (int32_t)r3[i + 1];
        int32_t s1_p2 = (int32_t)r1[i + 2] + (int32_t)r3[i + 2];
        int32_t s2_m1 = (int32_t)r0[i - 1] + (int32_t)r4[i - 1];
        int32_t s2_0  = (int32_t)r0[i]     + (int32_t)r4[i];
        int32_t s2_p1 = (int32_t)r0[i + 1] + (int32_t)r4[i + 1];
        int32_t acc = 40 * s0_0
                    + 26 * (s0_m1 + s0_p1 + s1_0)
                    + 15 * (s1_m1 + s1_p1)
                    +  7 * (s0_m2 + s0_p2 + s2_0)
                    +  3 * (s1_m2 + s1_p2 + s2_m1 + s2_p1);
        out[x] = (int8_t)round_sym_s32(acc, 8U);
    }
}

/* VPU Target #5b: UpdateBlurLine_3 (SHARP generic int16, 16 px/iter) */
extern "C" XM6_NOINLINE void zf_xm6_blur3_s16_row(const int16_t * __restrict r0,
                                                  const int16_t * __restrict r1,
                                                  const int16_t * __restrict r2,
                                                  int16_t * __restrict out,
                                                  uint32_t width,
                                                  int gm_small_511,
                                                  int gm_small_16383)
{
    uint32_t x = 0U;
    if (gm_small_511) {
        XM6_UNROLL2
        for (; x + 16U <= width; x += 16U) {
            short16 a0c = *(const short16 *)(r0 + x);
            short16 a1c = *(const short16 *)(r1 + x);
            short16 a2c = *(const short16 *)(r2 + x);
            short16 s_mid = (short16)(a0c + a2c + *(const short16 *)(r1 + x - 1) + *(const short16 *)(r1 + x + 1));
            short16 s_crn = (short16)(*(const short16 *)(r0 + x - 1) + *(const short16 *)(r0 + x + 1)
                                    + *(const short16 *)(r2 + x - 1) + *(const short16 *)(r2 + x + 1));
            short16 acc = (short16)(vshiftl(a1c, (unsigned char)2U) + vshiftl(s_mid, (unsigned char)1U) + s_crn);
            short16 bias = vcmpmov(lt, acc, (short)0, (short)7, (short)8);
            *(short16 *)(out + x) = vshiftr((short16)(acc + bias), (unsigned char)4U);
        }
    } else if (gm_small_16383) {
        for (; x + 16U <= width; x += 16U) {
            int16 acc = vmpy(*(const short16 *)(r1 + x), (short)4);
            acc = vaddmac(*(const short16 *)(r0 + x),     *(const short16 *)(r2 + x),     (short)2, acc);
            acc = vaddmac(*(const short16 *)(r1 + x - 1), *(const short16 *)(r1 + x + 1), (short)2, acc);
            acc = vaddmac(*(const short16 *)(r0 + x - 1), *(const short16 *)(r0 + x + 1), (short)1, acc);
            acc = vaddmac(*(const short16 *)(r2 + x - 1), *(const short16 *)(r2 + x + 1), (short)1, acc);
            *(short16 *)(out + x) = xm6_round_sym_int16_to_s16(acc, 8, 4U);
        }
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        int32_t vl = (int32_t)r0[i - 1] + 2 * (int32_t)r1[i - 1] + (int32_t)r2[i - 1];
        int32_t vc = (int32_t)r0[i]     + 2 * (int32_t)r1[i]     + (int32_t)r2[i];
        int32_t vr = (int32_t)r0[i + 1] + 2 * (int32_t)r1[i + 1] + (int32_t)r2[i + 1];
        out[x] = clamp_s16(round_sym_s32(vl + 2 * vc + vr, 4U));
    }
}

/* VPU Target #6b: UpdateBlurLine_5 (SHARP generic int16, 16 px/iter) */
extern "C" XM6_NOINLINE void zf_xm6_blur5_s16_row(const int16_t * __restrict r0,
                                           const int16_t * __restrict r1,
                                           const int16_t * __restrict r2,
                                           const int16_t * __restrict r3,
                                           const int16_t * __restrict r4,
                                           int16_t * __restrict out,
                                           uint32_t width,
                                           int gm_small_16383)
{
    uint32_t x = 0U;
    if (gm_small_16383) {
        XM6_UNROLL2
        for (; x + 16U <= width; x += 16U) {
            int16 acc = vmpy(*(const short16 *)(r2 + x), (short)40);
            acc = vaddmac(*(const short16 *)(r2 + x - 1), *(const short16 *)(r2 + x + 1), (short)26, acc);
            acc = vaddmac(*(const short16 *)(r1 + x),     *(const short16 *)(r3 + x),     (short)26, acc);
            acc = vaddmac(*(const short16 *)(r1 + x - 1), *(const short16 *)(r3 + x - 1), (short)15, acc);
            acc = vaddmac(*(const short16 *)(r1 + x + 1), *(const short16 *)(r3 + x + 1), (short)15, acc);
            acc = vaddmac(*(const short16 *)(r2 + x - 2), *(const short16 *)(r2 + x + 2), (short)7,  acc);
            acc = vaddmac(*(const short16 *)(r0 + x),     *(const short16 *)(r4 + x),     (short)7,  acc);
            acc = vaddmac(*(const short16 *)(r1 + x - 2), *(const short16 *)(r3 + x - 2), (short)3,  acc);
            acc = vaddmac(*(const short16 *)(r1 + x + 2), *(const short16 *)(r3 + x + 2), (short)3,  acc);
            acc = vaddmac(*(const short16 *)(r0 + x - 1), *(const short16 *)(r4 + x - 1), (short)3,  acc);
            acc = vaddmac(*(const short16 *)(r0 + x + 1), *(const short16 *)(r4 + x + 1), (short)3,  acc);
            *(short16 *)(out + x) = xm6_round_sym_int16_to_s16(acc, 128, 8U);
        }
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        int32_t s0_m2 = r2[i - 2], s0_m1 = r2[i - 1], s0_0 = r2[i], s0_p1 = r2[i + 1], s0_p2 = r2[i + 2];
        int32_t s1_m2 = (int32_t)r1[i - 2] + (int32_t)r3[i - 2];
        int32_t s1_m1 = (int32_t)r1[i - 1] + (int32_t)r3[i - 1];
        int32_t s1_0  = (int32_t)r1[i]     + (int32_t)r3[i];
        int32_t s1_p1 = (int32_t)r1[i + 1] + (int32_t)r3[i + 1];
        int32_t s1_p2 = (int32_t)r1[i + 2] + (int32_t)r3[i + 2];
        int32_t s2_m1 = (int32_t)r0[i - 1] + (int32_t)r4[i - 1];
        int32_t s2_0  = (int32_t)r0[i]     + (int32_t)r4[i];
        int32_t s2_p1 = (int32_t)r0[i + 1] + (int32_t)r4[i + 1];
        int32_t acc = 40 * s0_0
                    + 26 * (s0_m1 + s0_p1 + s1_0)
                    + 15 * (s1_m1 + s1_p1)
                    +  7 * (s0_m2 + s0_p2 + s2_0)
                    +  3 * (s1_m2 + s1_p2 + s2_m1 + s2_p1);
        out[x] = clamp_s16(round_sym_s32(acc, 8U));
    }
}

/* VPU Target #7a: AddDelta s8 (SHARP fast path, 32 px/iter) */
extern "C" XM6_NOINLINE void zf_xm6_add_delta_s8_u8_row(const uint8_t * __restrict src_y,
                                                        const int8_t * __restrict delta,
                                                        uint8_t * __restrict dst_y,
                                                        uint32_t width)
{
    uint32_t x = 0U;
    XM6_UNROLL2
    for (; x + 32U <= width; x += 32U) {
        uchar32 y32 = *(const uchar32 *)(src_y + x);
        char32  d32 = *(const char32  *)(delta + x);
        short16 r_lo = (short16)vcast(y32.lo) + (short16)vcast(d32.lo);
        short16 r_hi = (short16)vcast(y32.hi) + (short16)vcast(d32.hi);
        vst(satu, r_lo, dst_y + x);
        vst(satu, r_hi, dst_y + x + 16U);
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        dst_y[x] = clamp_u8((int32_t)src_y[x] + (int32_t)delta[x]);
    }
}

/* VPU Target #7b: AddDelta s16 (SHARP generic path, 32 px/iter) */
extern "C" XM6_NOINLINE void zf_xm6_add_delta_s16_u8_row(const uint8_t * __restrict src_y,
                                                         const int16_t * __restrict delta,
                                                         uint8_t * __restrict dst_y,
                                                         uint32_t width)
{
    uint32_t x = 0U;
    XM6_UNROLL2
    for (; x + 32U <= width; x += 32U) {
        uchar32 y32 = *(const uchar32 *)(src_y + x);
        short16 d_lo = *(const short16 *)(delta + x);
        short16 d_hi = *(const short16 *)(delta + x + 16U);
        vst(satu, (short16)((short16)vcast(y32.lo) + d_lo), dst_y + x);
        vst(satu, (short16)((short16)vcast(y32.hi) + d_hi), dst_y + x + 16U);
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        dst_y[x] = clamp_u8((int32_t)src_y[x] + (int32_t)delta[x]);
    }
}

/* VPU Target #8: 10-bit [0..1023] -> 8-bit [0..255] downshift (16 px/iter) */
extern "C" XM6_NOINLINE XM6_MINSIZE void zf_xm6_u10_to_u8_row(const uint16_t * __restrict src,
                                                              uint8_t * __restrict dst,
                                                              uint32_t width)
{
    uint32_t x = 0U;
    for (; x + 16U <= width; x += 16U) {
        short16 s = vshiftr(*(const ushort16 *)(src + x), (unsigned char)2U);
        vst(satu, s, dst + x);
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        uint32_t v = (uint32_t)src[x] >> 2;
        dst[x] = (uint8_t)(v > 255U ? 255U : v);
    }
}

/* VPU Target #9: AddDelta s16 onto 10-bit [0..1023] luma (16 px/iter) */
extern "C" XM6_NOINLINE XM6_MINSIZE void zf_xm6_add_delta_s16_u10_row(const uint16_t * __restrict src_y,
                                                                      const int16_t * __restrict delta,
                                                                      uint16_t * __restrict dst_y,
                                                                      uint32_t width)
{
    uint32_t x = 0U;
    const short16 v0 = (short16)0;
    const short16 v1023 = (short16)1023;
    for (; x + 16U <= width; x += 16U) {
        short16 y = *(const short16 *)(src_y + x);
        short16 d = *(const short16 *)(delta + x);
        *(short16 *)(dst_y + x) = vmax(v0, vmin(v1023, (short16)(y + d)));
    }
    XM6_NO_VEC_UNROLL
    for (; x < width; ++x) {
        int32_t v = (int32_t)src_y[x] + (int32_t)delta[x];
        if (v < 0) v = 0;
        else if (v > 1023) v = 1023;
        dst_y[x] = (uint16_t)v;
    }
}

#else /* !__cevaxm6__: Host / ASan+UBSan exact scalar reference kernels */

extern "C" uint32_t zf_xm6_apply_line_exact(const uint8_t *src_y, uint8_t *dst_noisy,
                                            const int16_t *gm_row, const uint8_t *x_idx,
                                            const uint8_t *tone_lut, uint32_t width,
                                            uint32_t prng_state, uint32_t bit_offset, int std_tone)
{
    (void)std_tone;
    uint32_t x = 0U, state = prng_state;
    if (bit_offset != 0U && x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = bit_offset; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_noisy[x] = clamp_u8((int32_t)yv + asr_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
    }
    while (x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = 0U; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_noisy[x] = clamp_u8((int32_t)yv + asr_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
    }
    return state;
}

extern "C" uint32_t zf_xm6_apply_line_sharp_s8(const uint8_t *src_y, int8_t *dst_delta,
                                               const int16_t *gm_row, const uint8_t *x_idx,
                                               const uint8_t *tone_lut, uint32_t width,
                                               uint32_t prng_state, uint32_t bit_offset, int std_tone)
{
    (void)std_tone;
    uint32_t x = 0U, state = prng_state;
    if (bit_offset != 0U && x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = bit_offset; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = (int8_t)round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
        }
    }
    while (x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = 0U; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = (int8_t)round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U);
        }
    }
    return state;
}

extern "C" uint32_t zf_xm6_apply_line_sharp_s16(const uint8_t *src_y, int16_t *dst_delta,
                                                const int16_t *gm_row, const uint8_t *x_idx,
                                                const uint8_t *tone_lut, uint32_t width,
                                                uint32_t prng_state, uint32_t bit_offset,
                                                int std_tone, int gm_small_511)
{
    (void)std_tone; (void)gm_small_511;
    uint32_t x = 0U, state = prng_state;
    if (bit_offset != 0U && x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = bit_offset; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = clamp_s16(round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
    }
    while (x < width) {
        state = xorshift32_step(state);
        for (uint32_t b = 0U; b < 32U && x < width; ++b, ++x) {
            uint8_t yv = src_y[x];
            int16_t sg = apply_sign_s16(gm_row[x_idx[x]], (state >> b) & 1U);
            dst_delta[x] = clamp_s16(round_sym_s32((int32_t)sg * (int32_t)tone_lut[yv], 6U));
        }
    }
    return state;
}

extern "C" void zf_xm6_blur3_u8_row(const uint8_t *r0, const uint8_t *r1, const uint8_t *r2,
                                    uint8_t *out, uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        uint32_t vl = (uint32_t)r0[i - 1] + ((uint32_t)r1[i - 1] << 1) + (uint32_t)r2[i - 1];
        uint32_t vc = (uint32_t)r0[i]     + ((uint32_t)r1[i]     << 1) + (uint32_t)r2[i];
        uint32_t vr = (uint32_t)r0[i + 1] + ((uint32_t)r1[i + 1] << 1) + (uint32_t)r2[i + 1];
        out[x] = (uint8_t)((vl + (vc << 1) + vr) >> 4);
    }
}

extern "C" void zf_xm6_blur5_u8_row(const uint8_t *r0, const uint8_t *r1, const uint8_t *r2,
                             const uint8_t *r3, const uint8_t *r4, uint8_t *out, uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        uint32_t acc = 40U * r2[i]
                     + 26U * ((uint32_t)r2[i - 1] + r2[i + 1] + r1[i] + r3[i])
                     + 15U * ((uint32_t)r1[i - 1] + r3[i - 1] + r1[i + 1] + r3[i + 1])
                     +  7U * ((uint32_t)r2[i - 2] + r2[i + 2] + r0[i] + r4[i])
                     +  3U * ((uint32_t)r1[i - 2] + r3[i - 2] + r1[i + 2] + r3[i + 2] +
                              r0[i - 1] + r4[i - 1] + r0[i + 1] + r4[i + 1]);
        out[x] = (uint8_t)(acc >> 8);
    }
}

extern "C" void zf_xm6_blur3_s8_row(const int8_t *r0, const int8_t *r1, const int8_t *r2,
                                    int8_t *out, uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        int32_t vl = (int32_t)r0[i - 1] + 2 * (int32_t)r1[i - 1] + (int32_t)r2[i - 1];
        int32_t vc = (int32_t)r0[i]     + 2 * (int32_t)r1[i]     + (int32_t)r2[i];
        int32_t vr = (int32_t)r0[i + 1] + 2 * (int32_t)r1[i + 1] + (int32_t)r2[i + 1];
        out[x] = (int8_t)round_sym_s32(vl + 2 * vc + vr, 4U);
    }
}

extern "C" void zf_xm6_blur5_s8_row(const int8_t *r0, const int8_t *r1, const int8_t *r2,
                             const int8_t *r3, const int8_t *r4, int8_t *out, uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        int32_t acc = 40 * (int32_t)r2[i]
                    + 26 * ((int32_t)r2[i - 1] + r2[i + 1] + r1[i] + r3[i])
                    + 15 * ((int32_t)r1[i - 1] + r3[i - 1] + r1[i + 1] + r3[i + 1])
                    +  7 * ((int32_t)r2[i - 2] + r2[i + 2] + r0[i] + r4[i])
                    +  3 * ((int32_t)r1[i - 2] + r3[i - 2] + r1[i + 2] + r3[i + 2] +
                            r0[i - 1] + r4[i - 1] + r0[i + 1] + r4[i + 1]);
        out[x] = (int8_t)round_sym_s32(acc, 8U);
    }
}

extern "C" void zf_xm6_blur3_s16_row(const int16_t *r0, const int16_t *r1, const int16_t *r2,
                                     int16_t *out, uint32_t width, int gm_small_511, int gm_small_16383)
{
    (void)gm_small_511; (void)gm_small_16383;
    for (uint32_t x = 0U; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        int32_t vl = (int32_t)r0[i - 1] + 2 * (int32_t)r1[i - 1] + (int32_t)r2[i - 1];
        int32_t vc = (int32_t)r0[i]     + 2 * (int32_t)r1[i]     + (int32_t)r2[i];
        int32_t vr = (int32_t)r0[i + 1] + 2 * (int32_t)r1[i + 1] + (int32_t)r2[i + 1];
        out[x] = clamp_s16(round_sym_s32(vl + 2 * vc + vr, 4U));
    }
}

extern "C" void zf_xm6_blur5_s16_row(const int16_t *r0, const int16_t *r1, const int16_t *r2,
                              const int16_t *r3, const int16_t *r4, int16_t *out, uint32_t width,
                              int gm_small_16383)
{
    (void)gm_small_16383;
    for (uint32_t x = 0U; x < width; ++x) {
        ptrdiff_t i = (ptrdiff_t)x;
        int32_t acc = 40 * (int32_t)r2[i]
                    + 26 * ((int32_t)r2[i - 1] + r2[i + 1] + r1[i] + r3[i])
                    + 15 * ((int32_t)r1[i - 1] + r3[i - 1] + r1[i + 1] + r3[i + 1])
                    +  7 * ((int32_t)r2[i - 2] + r2[i + 2] + r0[i] + r4[i])
                    +  3 * ((int32_t)r1[i - 2] + r3[i - 2] + r1[i + 2] + r3[i + 2] +
                            r0[i - 1] + r4[i - 1] + r0[i + 1] + r4[i + 1]);
        out[x] = clamp_s16(round_sym_s32(acc, 8U));
    }
}

extern "C" void zf_xm6_add_delta_s8_u8_row(const uint8_t *src_y, const int8_t *delta,
                                           uint8_t *dst_y, uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) dst_y[x] = clamp_u8((int32_t)src_y[x] + (int32_t)delta[x]);
}

extern "C" void zf_xm6_add_delta_s16_u8_row(const uint8_t *src_y, const int16_t *delta,
                                            uint8_t *dst_y, uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) dst_y[x] = clamp_u8((int32_t)src_y[x] + (int32_t)delta[x]);
}

extern "C" void zf_xm6_u10_to_u8_row(const uint16_t *src, uint8_t *dst, uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) {
        uint32_t v = (uint32_t)src[x] >> 2;
        dst[x] = (uint8_t)(v > 255U ? 255U : v);
    }
}

extern "C" void zf_xm6_add_delta_s16_u10_row(const uint16_t *src_y, const int16_t *delta,
                                             uint16_t *dst_y, uint32_t width)
{
    for (uint32_t x = 0U; x < width; ++x) {
        int32_t v = (int32_t)src_y[x] + (int32_t)delta[x];
        if (v < 0) v = 0;
        else if (v > 1023) v = 1023;
        dst_y[x] = (uint16_t)v;
    }
}

#endif /* __cevaxm6__ */

#if !defined(XM6_TARGET_Z8_ELF0) || !defined(XM6_USE_NIKON_DMA)
/* Software 10-bit 3-in-4 pack/unpack for host unit tests & simulator verification.
 * Hardware Z8 ELF0 uses EXPEED 7 NikonDMA TRANSFER_MODE=4 directly (0 B in ELF0!). */
extern "C" void zf_xm6_unpack_10bit_3in4_sw(uint16_t *dst, const uint8_t *src,
                                            uint32_t n_samples, uint32_t pack_order)
{
    uint32_t groups = (n_samples + 2U) / 3U;
    for (uint32_t g = 0U; g < groups; ++g) {
        const uint8_t *p = src + (size_t)g * 4U;
        uint32_t w;
        if (pack_order == 2U) {
            w = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
        } else {
            w = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        }
        uint16_t s0, s1, s2;
        if (pack_order == 1U || pack_order == 2U) {
            s0 = (uint16_t)((w >> 22) & 0x3FFU);
            s1 = (uint16_t)((w >> 12) & 0x3FFU);
            s2 = (uint16_t)((w >>  2) & 0x3FFU);
        } else if (pack_order == 3U) {
            s0 = (uint16_t)((w >>  2) & 0x3FFU);
            s1 = (uint16_t)((w >> 12) & 0x3FFU);
            s2 = (uint16_t)((w >> 22) & 0x3FFU);
        } else {
            s0 = (uint16_t)(w & 0x3FFU);
            s1 = (uint16_t)((w >> 10) & 0x3FFU);
            s2 = (uint16_t)((w >> 20) & 0x3FFU);
        }
        uint32_t base = g * 3U;
        if (base + 0U < n_samples) dst[base + 0U] = s0;
        if (base + 1U < n_samples) dst[base + 1U] = s1;
        if (base + 2U < n_samples) dst[base + 2U] = s2;
    }
}

extern "C" void zf_xm6_pack_10bit_3in4_sw(uint8_t *dst, const uint16_t *src,
                                          uint32_t n_samples, uint32_t pack_order)
{
    uint32_t groups = (n_samples + 2U) / 3U;
    for (uint32_t g = 0U; g < groups; ++g) {
        uint32_t base = g * 3U;
        uint32_t s0 = (base + 0U < n_samples) ? ((uint32_t)src[base + 0U] & 0x3FFU) : 0U;
        uint32_t s1 = (base + 1U < n_samples) ? ((uint32_t)src[base + 1U] & 0x3FFU) : 0U;
        uint32_t s2 = (base + 2U < n_samples) ? ((uint32_t)src[base + 2U] & 0x3FFU) : 0U;
        uint32_t w;
        if (pack_order == 1U || pack_order == 2U) {
            w = (s0 << 22) | (s1 << 12) | (s2 << 2);
        } else if (pack_order == 3U) {
            w = (s0 << 2) | (s1 << 12) | (s2 << 22);
        } else {
            w = s0 | (s1 << 10) | (s2 << 20);
        }
        uint8_t *p = dst + (size_t)g * 4U;
        if (pack_order == 2U) {
            p[0] = (uint8_t)(w >> 24); p[1] = (uint8_t)(w >> 16);
            p[2] = (uint8_t)(w >> 8);  p[3] = (uint8_t)w;
        } else {
            p[0] = (uint8_t)w;         p[1] = (uint8_t)(w >> 8);
            p[2] = (uint8_t)(w >> 16); p[3] = (uint8_t)(w >> 24);
        }
    }
}

static void zf_dma_u10_r_sw(const Xm6DmaOps *dma, uint16_t *idm_u16, uint64_t ext_src_addr, uint32_t n3)
{
    uint32_t bytes = (n3 / 3U) * 4U;
    uint8_t tmp[ZF_ROW_STRIDE * 2U];
    dma->dma_ext_to_idm(tmp, ext_src_addr, bytes);
    zf_xm6_unpack_10bit_3in4_sw(idm_u16, tmp, n3, Z8_HIF_3IN4_PACK_ORDER);
}

static void zf_dma_u10_w_sw(const Xm6DmaOps *dma, uint64_t ext_dst_addr, const uint16_t *idm_u16, uint32_t n3)
{
    uint32_t bytes = (n3 / 3U) * 4U;
    uint8_t tmp[ZF_ROW_STRIDE * 2U];
    zf_xm6_pack_10bit_3in4_sw(tmp, idm_u16, n3, Z8_HIF_3IN4_PACK_ORDER);
    dma->dma_idm_to_ext(ext_dst_addr, tmp, bytes);
}
#endif

/* ============================================================================
 * Main Streaming Orchestrator (Zero Duplicate DRAM Reads + Optional Ping-Pong DMA)
 * ============================================================================ */

typedef struct {
    const TFilmGrainInputParam  *in;
    const TFilmGrainOutputParam *out;
    Xm6ZfIdmScratch             *sc;
    const Xm6DmaOps             *dma;
    uint32_t                     x0_bytes;
    uint32_t                     strip_w;
    uint32_t                     strip_w_3;
    uint32_t                     r2;
    int                          sharp;
    int                          is_10bit;
    int                          gm_small_127;
    int                          gm_small_511;
    int                          gm_small_16383;
    uint32_t                     p2_out_y;
    uint32_t                     row_end;
    uint32_t                     p2_in_last;
    uint32_t                     dst_row_origin;
    uint32_t                     out_buf_idx;
    uint32_t                     src_y_off;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    int                          use_async_dma;
    int                          out_pending;
    uint32_t                     out_tok;
    NikonDmaDesc                 out_desc;
#endif
} Stage2State;

static XM6_COLD void pump_stage2(Stage2State *c, uint32_t p2_in_y)
{
    uint32_t h = (uint32_t)c->in->src.height;
    uint32_t r2 = c->r2;
    uint32_t off2 = ZF_ROW_PAD;
    uint64_t dst_base = c->out->plane_addr[0];
    uint32_t dst_stride = (uint32_t)c->out->stride[0];

    while (c->p2_out_y < c->row_end && (p2_in_y == c->p2_in_last || c->p2_out_y + r2 <= p2_in_y)) {
        uint32_t oy = c->p2_out_y;
        uint64_t dst_addr = dst_base + (uint64_t)(oy - c->dst_row_origin) * dst_stride + c->x0_bytes;
        uint8_t  *out_line = c->sc->dma_out_line.u8[c->out_buf_idx];
        uint16_t *out_u10  = c->sc->dma_out_line.u16[c->out_buf_idx];

        uint32_t i_m2 = zf_mod5(reflect101((int32_t)oy - 2, h));
        uint32_t i_m1 = zf_mod5(reflect101((int32_t)oy - 1, h));
        uint32_t i_0  = zf_mod5(oy);
        uint32_t i_p1 = zf_mod5(reflect101((int32_t)oy + 1, h));
        uint32_t i_p2 = zf_mod5(reflect101((int32_t)oy + 2, h));

        if (!c->sharp) {
            if (r2 == 1U) {
                zf_xm6_blur3_u8_row(c->sc->ring2.u8[i_m1] + off2, c->sc->ring2.u8[i_0] + off2,
                                    c->sc->ring2.u8[i_p1] + off2, out_line, c->strip_w);
            } else {
                zf_xm6_blur5_u8_row(c->sc->ring2.u8[i_m2] + off2, c->sc->ring2.u8[i_m1] + off2,
                                    c->sc->ring2.u8[i_0] + off2, c->sc->ring2.u8[i_p1] + off2,
                                    c->sc->ring2.u8[i_p2] + off2, out_line, c->strip_w);
            }
        } else {
            /* orig_y is ALWAYS cached in IDM src_y_ring[oy & 7U] + src_y_off (zero extra DRAM read!) */
            const uint8_t *orig_y = c->sc->src_y_ring[oy & 7U] + c->src_y_off;
            if (c->gm_small_127) {
                if (r2 == 1U) {
                    zf_xm6_blur3_s8_row(c->sc->ring2.s8[i_m1] + off2, c->sc->ring2.s8[i_0] + off2,
                                        c->sc->ring2.s8[i_p1] + off2, c->sc->stage_out.s8, c->strip_w);
                } else {
                    zf_xm6_blur5_s8_row(c->sc->ring2.s8[i_m2] + off2, c->sc->ring2.s8[i_m1] + off2,
                                        c->sc->ring2.s8[i_0] + off2, c->sc->ring2.s8[i_p1] + off2,
                                        c->sc->ring2.s8[i_p2] + off2, c->sc->stage_out.s8, c->strip_w);
                }
                zf_xm6_add_delta_s8_u8_row(orig_y, c->sc->stage_out.s8, out_line, c->strip_w);
            } else {
                if (r2 == 1U) {
                    zf_xm6_blur3_s16_row(c->sc->ring2.s16[i_m1] + off2, c->sc->ring2.s16[i_0] + off2,
                                         c->sc->ring2.s16[i_p1] + off2, c->sc->stage_out.s16, c->strip_w,
                                         c->gm_small_511, c->gm_small_16383);
                } else {
                    zf_xm6_blur5_s16_row(c->sc->ring2.s16[i_m2] + off2, c->sc->ring2.s16[i_m1] + off2,
                                         c->sc->ring2.s16[i_0] + off2, c->sc->ring2.s16[i_p1] + off2,
                                         c->sc->ring2.s16[i_p2] + off2, c->sc->stage_out.s16, c->strip_w,
                                         c->gm_small_16383);
                }
                if (c->is_10bit) {
                    const uint16_t *orig_y10 = c->sc->src_y10_ring[oy & 7U] + c->src_y_off;
                    zf_xm6_add_delta_s16_u10_row(orig_y10, c->sc->stage_out.s16, out_u10, c->strip_w);
                    XM6_NO_VEC_UNROLL
                    for (uint32_t t = c->strip_w; t < c->strip_w_3; ++t) out_u10[t] = orig_y10[t];
                } else {
                    zf_xm6_add_delta_s16_u8_row(orig_y, c->sc->stage_out.s16, out_line, c->strip_w);
                }
            }
        }

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        /* Wait for previous write-buffer transfer BEFORE flipping to it next row */
        if (c->out_pending) {
            _ZN8NikonDMA11WaitRequestEjj(NIKON_DMA_CH_WRITE, c->out_tok);
        }
        c->out_tok = nikon_dma_kick_i2e(dst_addr, c->is_10bit ? (const void *)out_u10 : (const void *)out_line, &c->out_desc);
        c->out_pending = 1;
        c->out_buf_idx ^= 1U;
#else
        if (c->is_10bit) {
            zf_dma_u10_w_sw(c->dma, dst_addr, out_u10, c->strip_w_3);
        } else {
            c->dma->dma_idm_to_ext(dst_addr, out_line, c->strip_w);
        }
#endif
        c->p2_out_y++;
    }
}

/* 16B-aligned 1D E2I read into dst_idm via 32B-aligned IDM staging buffer
 * (staging_idm must hold >= bytes + 32 B; sc->halo_prev is 33,024 B >= 32,784 B max).
 * Ensures NikonDMA E2I src/dst/len are all 16B-aligned even for ZF_GRAIN.BIN
 * map_bytes = 13,778 B (%4==2) and intensity==6 map1_addr = base+32+13,778 (%4==2).
 */
static XM6_COLD void zf_dma_read_aligned16(const Xm6DmaOps *dma,
                                           void *dst_idm,
                                           uint64_t ext_src_addr,
                                           uint32_t bytes,
                                           uint8_t *staging_idm)
{
    if (bytes == 0U) return;
    uint64_t src_aligned = ext_src_addr & ~UINT64_C(15);
    uint32_t lead        = (uint32_t)(ext_src_addr & UINT64_C(15));
    uint32_t len_aligned = (lead + bytes + 15U) & ~15U;
    dma->dma_ext_to_idm(staging_idm, src_aligned, len_aligned);
    xm6_vpu_memcpy(dst_idm, staging_idm + lead, bytes);
}

static XM6_COLD void prepare_tables(Xm6ZfIdmScratch *sc, const TFilmGrainInputParam *in,
                                    const Xm6DmaOps *dma, int is_10bit)
{
    uint32_t M = in->map_dim;
    uint32_t P = in->tile_period;
    uint32_t S = in->tile_step;
    uint32_t elems = M * M;
    uint32_t map_bytes = elems * 2U;
    int32_t w = (int32_t)in->map_blend_weight;
    int32_t w_inv = 16 - w;
    int32_t max_abs = 0;
    unsigned sh = is_10bit ? 2U : 4U; /* 10-bit HIF scales grain amplitude 4x with 2 extra fractional bits */

    if (in->mapB_addr == 0U) {
        zf_dma_read_aligned16(dma, sc->grain_map, in->mapA_addr, map_bytes, sc->halo_prev);
        XM6_NO_VEC_UNROLL
        for (uint32_t i = 0U; i < elems; ++i) {
            int16_t s = (int16_t)asr_s32(w * (int32_t)sc->grain_map[i], sh);
            sc->grain_map[i] = s;
            int32_t ab = (s < 0) ? -(int32_t)s : (int32_t)s;
            if (ab > max_abs) max_abs = ab;
        }
    } else {
        uint32_t chunk_elems = 4096U;
        int16_t *tmp_a = sc->ring1.s16[0];
        int16_t *tmp_b = sc->ring2.s16[0];
        for (uint32_t off = 0U; off < elems; off += chunk_elems) {
            uint32_t cnt = elems - off;
            if (cnt > chunk_elems) cnt = chunk_elems;
            zf_dma_read_aligned16(dma, tmp_a, in->mapA_addr + (uint64_t)off * 2U, cnt * 2U, sc->halo_prev);
            zf_dma_read_aligned16(dma, tmp_b, in->mapB_addr + (uint64_t)off * 2U, cnt * 2U, sc->halo_prev);
            XM6_NO_VEC_UNROLL
            for (uint32_t j = 0U; j < cnt; ++j) {
                int16_t s = (int16_t)asr_s32(w * (int32_t)tmp_a[j] + w_inv * (int32_t)tmp_b[j], sh);
                sc->grain_map[off + j] = s;
                int32_t ab = (s < 0) ? -(int32_t)s : (int32_t)s;
                if (ab > max_abs) max_abs = ab;
            }
        }
    }
    sc->gm_small_127   = (max_abs <= 127)   ? 1 : 0;
    sc->gm_small_511   = (max_abs <= 511)   ? 1 : 0;
    sc->gm_small_16383 = (max_abs <= 16383) ? 1 : 0;

    uint32_t period = M * P;
    uint32_t fill_n = (period <= ZF_IDX_BUF_LEN) ? period : ZF_IDX_BUF_LEN;
    uint32_t s_mod = zf_umod32(S, M);
    uint32_t base = 0U;
    uint32_t p_cnt = 0U;
    XM6_NO_VEC_UNROLL
    for (uint32_t k = 0U; k < fill_n; ++k) {
        uint32_t v = base + p_cnt;
        XM6_NO_VEC_UNROLL
        while (v >= M) v -= M;
        sc->idx_lut[k] = (uint8_t)v;
        if (++p_cnt == P) {
            p_cnt = 0U;
            base += s_mod;
            if (base >= M) base -= M;
        }
    }
    if (period <= ZF_IDX_BUF_LEN) {
        XM6_NO_VEC_UNROLL
        for (uint32_t k = period; k < ZF_IDX_BUF_LEN; ++k) {
            sc->idx_lut[k] = sc->idx_lut[k - period];
        }
    }

    uint32_t k_lo = in->tone_knee_lo;
    uint32_t k_hi = in->tone_knee_hi;
    sc->std_tone_32_223 = (k_lo == 32U && k_hi == 223U) ? 1 : 0;
    XM6_NO_VEC_UNROLL
    for (uint32_t yv = 0U; yv < 256U; ++yv) {
        uint32_t t = 64U;
        if (k_lo > 0U && yv < k_lo) t = zf_udiv32(yv << 6, k_lo);
        if (k_hi < 255U && yv > k_hi) t = zf_udiv32((255U - yv) << 6, 255U - k_hi);
        sc->tone_lut[yv] = (uint8_t)t;
    }
}

static XM6_COLD void fill_x_idx_chunk(uint8_t *dst, uint32_t x_start, uint32_t len,
                                      uint32_t M, uint32_t P, uint32_t S)
{
    XM6_NO_VEC_UNROLL
    for (uint32_t i = 0U; i < len; ++i) {
        uint32_t k = x_start + i;
        uint32_t q = zf_udiv32(k, P);
        uint32_t r = k - q * P;
        dst[i] = (uint8_t)zf_umod32(q * S + r, M);
    }
}

extern "C" XM6_MINSIZE int32_t zf_grain_xm6_run(const TFilmGrainInputParam *in,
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
    int is_10bit = (in->src.format == XM6_ZF_FMT_Y10_3IN4 || in->src.format == XM6_ZF_FMT_HIF10_420) ? 1 : 0;
    uint32_t min_stride = is_10bit ? (zf_udiv32(w + 2U, 3U) * 4U) : w;
    if (h > ZF_MAX_HEIGHT || (uint32_t)in->src.stride[0] < min_stride || (uint32_t)out->stride[0] < min_stride) {
        return XM6_DSP_ERR_INVALID_PARAM;
    }

    uint32_t r1 = 0U, r2 = 0U;
    if (blur == 3U)      { r1 = 0U; r2 = 1U; }
    else if (blur == 5U) { r1 = 0U; r2 = 2U; }
    else if (blur == 7U) { r1 = 2U; r2 = 1U; }
    else if (blur == 9U) { r1 = 2U; r2 = 2U; }
    uint32_t r_tot = r1 + r2;

    uint32_t sf = in->slice_flags;
    if ((sf & ~0x1FU) != 0U) {
        return XM6_DSP_ERR_INVALID_PARAM;
    }
    uint32_t row_start = 0U;
    uint32_t row_end   = h;
    int buf_shifted    = 0;
    if ((sf & XM6_ZF_SLICE_ENABLE) != 0U) {
        if (in->slice_row_start >= h) {
            return XM6_DSP_ERR_INVALID_PARAM;
        }
        uint32_t rc_n = in->slice_row_count ? in->slice_row_count : (h - in->slice_row_start);
        if (rc_n == 0U || in->slice_row_start > h - rc_n) {
            return XM6_DSP_ERR_INVALID_PARAM;
        }
        row_start   = in->slice_row_start;
        row_end     = row_start + rc_n;
        buf_shifted = (sf & XM6_ZF_SLICE_BUF_SHIFTED) ? 1 : 0;
    }
    uint32_t y_in_start     = (row_start > r_tot) ? (row_start - r_tot) : 0U;
    uint32_t y_in_end       = (row_end + r_tot < h) ? (row_end + r_tot) : h;
    uint32_t p1_start       = (row_start > r2) ? (row_start - r2) : 0U;
    uint32_t p1_end         = (row_end + r2 < h) ? (row_end + r2) : h;
    uint32_t src_row_origin = buf_shifted ? y_in_start : 0U;
    uint32_t dst_row_origin = buf_shifted ? row_start  : 0U;
    int in_place = buf_shifted
        ? ((sf & XM6_ZF_SLICE_IN_PLACE) ? 1 : 0)
        : ((in->src.plane_addr[0] == out->plane_addr[0]) ? 1 : 0);

    uint32_t halo_stride     = is_10bit ? XM6_ZF_SLICE_HALO_STRIDE_10B : XM6_ZF_SLICE_HALO_STRIDE;
    uint32_t halo_bank_bytes = 4U * halo_stride;
    uint64_t halo_base = ((uint64_t)in->slice_halo_hi << 32) | (uint64_t)in->slice_halo_lo;
    int use_ext_halo = ((sf & XM6_ZF_SLICE_ENABLE) != 0U &&
                        (sf & XM6_ZF_SLICE_HALO_EXT) != 0U &&
                        in_place && r_tot > 0U) ? 1 : 0;
    if (use_ext_halo && (halo_base == 0ULL || min_stride > halo_stride)) {
        return XM6_DSP_ERR_INVALID_PARAM;
    }
    uint32_t tile_w = is_10bit ? ZF_TILE_W_10B : ZF_TILE_W;
    int multi_strip = (w > tile_w) ? 1 : 0;
    if (is_10bit && in_place && multi_strip && r_tot > 0U && (y_in_end - y_in_start) > (ZF_MAX_HEIGHT / 2U)) {
        return XM6_DSP_ERR_INVALID_PARAM;
    }
    uint32_t in_hbank       = (sf & XM6_ZF_SLICE_HALO_BANK1) ? 1U : 0U;
    uint64_t in_halo_base   = halo_base + (uint64_t)in_hbank * halo_bank_bytes;
    uint64_t out_halo_base  = halo_base + (uint64_t)(in_hbank ^ 1U) * halo_bank_bytes;
    int read_top_halo       = (use_ext_halo && row_start > 0U) ? 1 : 0;
    int write_bot_halo      = (use_ext_halo && row_end < h) ? 1 : 0;
    uint32_t read_y0        = (row_start > r_tot) ? (row_start - r_tot) : 0U;
    uint32_t save_y0        = (row_end > r_tot) ? (row_end - r_tot) : 0U;

    Xm6DmaOps default_ops;
    default_ops.dma_ext_to_idm = default_dma_ext_to_idm;
    default_ops.dma_idm_to_ext = default_dma_idm_to_ext;
    const Xm6DmaOps *dma = dma_ops ? dma_ops : &default_ops;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
    const int use_hw_dma = 1;
#endif

    Xm6ZfIdmScratch *sc = (Xm6ZfIdmScratch *)idm_workspace;
    prepare_tables(sc, in, dma, is_10bit);

    uint32_t seed0 = (in->prng_seed == 0U) ? XM6_ZF_DEFAULT_SEED : in->prng_seed;
    int sharp = (is_10bit || (in->z8_mode_flags & XM6_ZF_MODE_SHARP)) ? 1 : 0;
    int std_tone = sc->std_tone_32_223;
    int gm_s127  = is_10bit ? 0 : sc->gm_small_127;
    int gm_s511  = sc->gm_small_511;
    int gm_s16k  = sc->gm_small_16383;
    uint32_t M = in->map_dim;
    uint32_t P = in->tile_period;
    uint32_t S = in->tile_step;
    uint32_t period = M * P;
    int fast_idx = (period <= ZF_IDX_BUF_LEN && period + ZF_TILE_W + 16U <= ZF_IDX_BUF_LEN);
    uint32_t b32 = (w + 31U) >> 5;

    uint64_t src_base = in->src.plane_addr[0];
    uint64_t dst_base = out->plane_addr[0];
    uint32_t src_stride = (uint32_t)in->src.stride[0];
    uint32_t dst_stride = (uint32_t)out->stride[0];

    /* Fast path: blur == 0 */
    if (r1 == 0U && r2 == 0U) {
        uint32_t state = seed0;
        if (row_start > 0U) {
            zf_xm6_build_xorshift_jump_matrix(b32 * row_start, sc->row_seed_jump, sc->gf2_a, sc->gf2_b);
            state = zf_xm6_gf2_mat_vec(sc->row_seed_jump, state);
        }
        uint32_t y_per = zf_umod32(row_start, period);
        for (uint32_t y = row_start; y < row_end; ++y) {
            uint32_t y_idx = fast_idx ? sc->idx_lut[y_per]
                                      : zf_umod32(zf_udiv32(y, P) * S + zf_umod32(y, P), M);
            if (++y_per == period) y_per = 0U;
            const int16_t *gm_row = sc->grain_map + (size_t)y_idx * M;
            for (uint32_t x0 = 0U; x0 < w; x0 += tile_w) {
                uint32_t chunk = w - x0;
                if (chunk > tile_w) chunk = tile_w;
                uint32_t x0_bytes = is_10bit ? (zf_udiv32(x0, 3U) * 4U) : x0;
                uint32_t chunk_3  = is_10bit ? (zf_udiv32(chunk + 2U, 3U) * 3U) : chunk;
                uint64_t s_addr   = src_base + (uint64_t)(y - src_row_origin) * src_stride + x0_bytes;
                uint64_t d_addr   = dst_base + (uint64_t)(y - dst_row_origin) * dst_stride + x0_bytes;
                if (is_10bit) {
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                    zf_xm6_nikon_dma_u10_sync(sc->src_y10_ring[0], s_addr, chunk_3, 0U);
#else
                    zf_dma_u10_r_sw(dma, sc->src_y10_ring[0], s_addr, chunk_3);
#endif
                    zf_xm6_u10_to_u8_row(sc->src_y10_ring[0], sc->dma_in_line[0], chunk);
                } else {
                    dma->dma_ext_to_idm(sc->dma_in_line[0], s_addr, chunk);
                }
                const uint8_t *x_idx_p;
                if (fast_idx) {
                    x_idx_p = sc->idx_lut + zf_umod32(x0, period);
                } else {
                    fill_x_idx_chunk(sc->idx_lut, x0, chunk, M, P, S);
                    x_idx_p = sc->idx_lut;
                }
                if (is_10bit) {
                    state = zf_xm6_apply_line_sharp_s16(sc->dma_in_line[0], sc->stage_out.s16, gm_row,
                                                        x_idx_p, sc->tone_lut, chunk, state, 0U, std_tone, gm_s511);
                    zf_xm6_add_delta_s16_u10_row(sc->src_y10_ring[0], sc->stage_out.s16, sc->dma_out_line.u16[0], chunk);
                    XM6_NO_VEC_UNROLL
                    for (uint32_t t = chunk; t < chunk_3; ++t) sc->dma_out_line.u16[0][t] = sc->src_y10_ring[0][t];
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                    zf_xm6_nikon_dma_u10_sync(sc->dma_out_line.u16[0], d_addr, chunk_3, 1U);
#else
                    zf_dma_u10_w_sw(dma, d_addr, sc->dma_out_line.u16[0], chunk_3);
#endif
                } else {
                    if (sharp) {
                        if (gm_s127) {
                            state = zf_xm6_apply_line_sharp_s8(sc->dma_in_line[0], sc->stage_out.s8, gm_row,
                                                               x_idx_p, sc->tone_lut, chunk, state, 0U, std_tone);
                            zf_xm6_add_delta_s8_u8_row(sc->dma_in_line[0], sc->stage_out.s8, sc->dma_out_line.u8[0], chunk);
                        } else {
                            state = zf_xm6_apply_line_sharp_s16(sc->dma_in_line[0], sc->stage_out.s16, gm_row,
                                                                x_idx_p, sc->tone_lut, chunk, state, 0U, std_tone, gm_s511);
                            zf_xm6_add_delta_s16_u8_row(sc->dma_in_line[0], sc->stage_out.s16, sc->dma_out_line.u8[0], chunk);
                        }
                    } else {
                        state = zf_xm6_apply_line_exact(sc->dma_in_line[0], sc->dma_out_line.u8[0], gm_row,
                                                        x_idx_p, sc->tone_lut, chunk, state, 0U, std_tone);
                    }
                    dma->dma_idm_to_ext(d_addr, sc->dma_out_line.u8[0], chunk);
                }
            }
        }
        return XM6_DSP_OK;
    }

    uint32_t seed_y0 = seed0;
    if (y_in_start > 0U) {
        zf_xm6_build_xorshift_jump_matrix(b32 * y_in_start, sc->row_seed_jump, sc->gf2_a, sc->gf2_b);
        seed_y0 = zf_xm6_gf2_mat_vec(sc->row_seed_jump, seed0);
    }

    if (multi_strip) {
        zf_xm6_build_xorshift_jump_matrix(b32, sc->row_seed_jump, sc->gf2_a, sc->gf2_b);
    }

    uint32_t x0 = 0U;
    while (x0 < w) {
        uint32_t rem = w - x0;
        uint32_t strip_w;
        if (rem <= tile_w) strip_w = rem;
        else if (is_10bit) strip_w = (rem < tile_w + 48U) ? (tile_w - 48U) : tile_w;
        else if (rem < tile_w + 32U) strip_w = rem - 32U;
        else strip_w = tile_w;
        uint32_t x1 = x0 + strip_w;
        uint32_t x0_bytes  = is_10bit ? (zf_udiv32(x0, 3U) * 4U) : x0;
        uint32_t strip_w_3 = is_10bit ? (zf_udiv32(strip_w + 2U, 3U) * 3U) : strip_w;

        uint32_t hx0 = (x0 > 0U) ? (x0 - r_tot) : 0U;
        uint32_t hx1 = (x1 < w)  ? (x1 + r_tot) : w;
        uint32_t noisy_len = hx1 - hx0;

        uint32_t p1_x0 = (x0 > 0U) ? (x0 - r2) : 0U;
        uint32_t p1_x1 = (x1 < w)  ? (x1 + r2) : w;
        uint32_t p1_len = p1_x1 - p1_x0;

        uint32_t start_blk = hx0 >> 5;
        uint32_t bit_off = hx0 & 31U;
        uint32_t s_row = seed_y0;
        XM6_NO_VEC_UNROLL
        for (uint32_t b = 0U; b < start_blk; ++b) s_row = xorshift32_step(s_row);

        int pad_l = (x0 == 0U) ? 1 : 0;
        int pad_r = (x1 == w)  ? 1 : 0;
        const uint8_t *x_idx_p;
        if (fast_idx) {
            x_idx_p = sc->idx_lut + zf_umod32(hx0, period);
        } else {
            fill_x_idx_chunk(sc->idx_lut, hx0, noisy_len, M, P, S);
            x_idx_p = sc->idx_lut;
        }

        uint32_t p1_out_y  = p1_start;
        uint32_t off1      = ZF_ROW_PAD - (x0 - p1_x0);
        uint32_t ring_base = ZF_ROW_PAD - (x0 - hx0);
        uint32_t p2_base   = ZF_ROW_PAD - (x0 - p1_x0);

        /* Align multi-strip halo E2I DMA to 16B (12 px = 16 B for 10-bit 3-in-4) */
        uint32_t req_x0 = (in_place && x0 > 0U) ? x0 : hx0;
        uint32_t max_lim = (use_ext_halo && src_stride > halo_stride) ? halo_stride : src_stride;
        uint32_t ax0, ax1, ax0_bytes;
        if (is_10bit) {
            ax0 = zf_udiv32(req_x0, 12U) * 12U;
            ax0_bytes = zf_udiv32(ax0, 3U) * 4U;
            uint32_t max_px = (max_lim >> 2) * 3U;
            ax1 = zf_udiv32(hx1 + 11U, 12U) * 12U;
            if (ax1 > max_px) {
                ax1 = zf_udiv32(hx1 + 2U, 3U) * 3U;
                if (ax1 > max_px) ax1 = max_px;
            }
        } else {
            ax0 = req_x0 & ~15U;
            ax0_bytes = ax0;
            ax1 = (hx1 + 15U) & ~15U;
            if (ax1 > max_lim) {
                ax1 = (hx1 + 3U) & ~3U;
                if (ax1 > max_lim) ax1 = max_lim;
            }
        }
        uint32_t in_dma_len  = ax1 - ax0;
        uint32_t dma_dst_off = 16U;
        uint32_t src_y_off   = dma_dst_off + (x0 - ax0);

        Stage2State s2;
        s2.in             = in;
        s2.out            = out;
        s2.sc             = sc;
        s2.dma            = dma;
        s2.x0_bytes       = x0_bytes;
        s2.strip_w        = strip_w;
        s2.strip_w_3      = strip_w_3;
        s2.r2             = r2;
        s2.sharp          = sharp;
        s2.is_10bit       = is_10bit;
        s2.gm_small_127   = gm_s127;
        s2.gm_small_511   = gm_s511;
        s2.gm_small_16383 = gm_s16k;
        s2.p2_out_y       = row_start;
        s2.row_end        = row_end;
        s2.p2_in_last     = (r1 > 0U) ? (p1_end - 1U) : (y_in_end - 1U);
        s2.dst_row_origin = dst_row_origin;
        s2.out_buf_idx    = 0U;
        s2.src_y_off      = src_y_off;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        s2.use_async_dma = use_hw_dma;
        s2.out_pending   = 0;
        s2.out_tok       = 0U;
        NikonDmaDesc in_desc;
        uint32_t in_tok = 0U;
        if (use_hw_dma) {
            uint32_t dmode = is_10bit ? NIKON_DMA_MODE_10B : NIKON_DMA_MODE_RAW;
            nikon_dma_prep_1d_mode(&in_desc, NIKON_DMA_CH_READ, in_dma_len, NIKON_DMA_DIR_E2I, dmode);
            nikon_dma_prep_1d_mode(&s2.out_desc, NIKON_DMA_CH_WRITE, strip_w_3, NIKON_DMA_DIR_I2E, dmode);
            uint64_t r0_addr = (read_top_halo && y_in_start < row_start)
                ? (in_halo_base + (uint64_t)(y_in_start - read_y0) * halo_stride)
                : (src_base + (uint64_t)(y_in_start - src_row_origin) * src_stride);
            void *dst0_p = is_10bit
                ? (void *)(sc->src_y10_ring[y_in_start & 7U] + dma_dst_off)
                : (void *)((sharp ? sc->src_y_ring[y_in_start & 7U] : sc->dma_in_line[y_in_start & 1U]) + dma_dst_off);
            in_tok = nikon_dma_kick_e2i(dst0_p, r0_addr + ax0_bytes, &in_desc);
        }
#endif

        uint16_t *halo_prev_u16 = (uint16_t *)(void *)sc->halo_prev;
        uint32_t y_per = zf_umod32(y_in_start, period);
        for (uint32_t y = y_in_start; y < y_in_end; ++y) {
            uint64_t row_addr = (read_top_halo && y < row_start)
                ? (in_halo_base + (uint64_t)(y - read_y0) * halo_stride)
                : (src_base + (uint64_t)(y - src_row_origin) * src_stride);
            /* In SHARP mode, read directly into src_y_ring[y&7] so stage 2 needs ZERO extra DRAM read or memcpy! */
            uint8_t  *row_buf     = sharp ? sc->src_y_ring[y & 7U] : sc->dma_in_line[y & 1U];
            uint8_t  *in_line     = row_buf + src_y_off;
            uint16_t *row_u10_buf = sc->src_y10_ring[y & 7U];
            uint16_t *in_line_u10 = row_u10_buf + src_y_off;
            const uint8_t *in_ptr;
            size_t hy = (size_t)(y - y_in_start) * 4U;

#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
            /* Wait for row y transfer kicked earlier */
            _ZN8NikonDMA11WaitRequestEjj(NIKON_DMA_CH_READ, in_tok);
            if (is_10bit) {
                const uint16_t *in_ptr_u10;
                if (in_place && x0 > 0U) {
                    XM6_NO_VEC_UNROLL
                    for (uint32_t k = 0U; k < r_tot; ++k) in_line_u10[-(int32_t)r_tot + (int32_t)k] = halo_prev_u16[hy + k];
                    in_ptr_u10 = in_line_u10 - r_tot;
                } else {
                    in_ptr_u10 = in_line_u10 - (x0 - hx0);
                }
                zf_xm6_u10_to_u8_row(in_ptr_u10, sc->src_y_ring[y & 7U], noisy_len);
                in_ptr = sc->src_y_ring[y & 7U];
            } else if (in_place && x0 > 0U) {
                XM6_NO_VEC_UNROLL
                for (uint32_t k = 0U; k < r_tot; ++k) in_line[-(int32_t)r_tot + (int32_t)k] = sc->halo_prev[hy + k];
                in_ptr = in_line - r_tot;
            } else {
                in_ptr = in_line - (x0 - hx0);
            }
            /* Kick async prefetch of row y + 1 (safe: src_y_ring / src_y10_ring has 8 slots vs max lag 4!) */
            if (y + 1U < y_in_end) {
                uint32_t yn = y + 1U;
                uint64_t next_row_addr = (read_top_halo && yn < row_start)
                    ? (in_halo_base + (uint64_t)(yn - read_y0) * halo_stride)
                    : (src_base + (uint64_t)(yn - src_row_origin) * src_stride);
                void *next_p = is_10bit
                    ? (void *)(sc->src_y10_ring[yn & 7U] + dma_dst_off)
                    : (void *)((sharp ? sc->src_y_ring[yn & 7U] : sc->dma_in_line[yn & 1U]) + dma_dst_off);
                in_tok = nikon_dma_kick_e2i(next_p, next_row_addr + ax0_bytes, &in_desc);
            }
            (void)row_addr;
#else
            {
                if (is_10bit) {
                    zf_dma_u10_r_sw(dma, row_u10_buf + dma_dst_off, row_addr + ax0_bytes, in_dma_len);
                    const uint16_t *in_ptr_u10;
                    if (in_place && x0 > 0U) {
                        XM6_NO_VEC_UNROLL
                        for (uint32_t k = 0U; k < r_tot; ++k) in_line_u10[-(int32_t)r_tot + (int32_t)k] = halo_prev_u16[hy + k];
                        in_ptr_u10 = in_line_u10 - r_tot;
                    } else {
                        in_ptr_u10 = in_line_u10 - (x0 - hx0);
                    }
                    zf_xm6_u10_to_u8_row(in_ptr_u10, sc->src_y_ring[y & 7U], noisy_len);
                    in_ptr = sc->src_y_ring[y & 7U];
                } else {
                    dma->dma_ext_to_idm(row_buf + dma_dst_off, row_addr + ax0_bytes, in_dma_len);
                    if (in_place && x0 > 0U) {
                        XM6_NO_VEC_UNROLL
                        for (uint32_t k = 0U; k < r_tot; ++k) in_line[-(int32_t)r_tot + (int32_t)k] = sc->halo_prev[hy + k];
                        in_ptr = in_line - r_tot;
                    } else {
                        in_ptr = in_line - (x0 - hx0);
                    }
                }
            }
#endif

            if (write_bot_halo && y >= save_y0 && y < row_end) {
                uint64_t h_dst = out_halo_base + (uint64_t)(y - save_y0) * halo_stride + x0_bytes;
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
                if (s2.out_pending) {
                    _ZN8NikonDMA11WaitRequestEjj(NIKON_DMA_CH_WRITE, s2.out_tok);
                    s2.out_pending = 0;
                }
                uint32_t h_tok = nikon_dma_kick_i2e(h_dst, is_10bit ? (const void *)in_line_u10 : (const void *)in_line, &s2.out_desc);
                _ZN8NikonDMA11WaitRequestEjj(NIKON_DMA_CH_WRITE, h_tok);
#else
                if (is_10bit) {
                    zf_dma_u10_w_sw(dma, h_dst, in_line_u10, strip_w_3);
                } else {
                    dma->dma_idm_to_ext(h_dst, in_line, strip_w);
                }
#endif
            }

            if (in_place && x1 < w) {
                XM6_NO_VEC_UNROLL
                for (uint32_t k = 0U; k < r_tot; ++k) {
                    if (is_10bit) halo_prev_u16[hy + k] = in_line_u10[strip_w - r_tot + k];
                    else          sc->halo_prev[hy + k] = in_line[strip_w - r_tot + k];
                }
            }

            uint32_t y_idx = fast_idx ? sc->idx_lut[y_per]
                                      : zf_umod32(zf_udiv32(y, P) * S + zf_umod32(y, P), M);
            if (++y_per == period) y_per = 0U;
            const int16_t *gm_row = sc->grain_map + (size_t)y_idx * M;
            uint32_t s_after;

            uint32_t ym5 = zf_mod5(y);
            if (!sharp) {
                uint8_t *dst_slot = (r1 > 0U)
                    ? (sc->ring1.u8[ym5] + ring_base)
                    : (sc->ring2.u8[ym5] + ring_base);
                s_after = zf_xm6_apply_line_exact(in_ptr, dst_slot, gm_row, x_idx_p,
                                                  sc->tone_lut, noisy_len, s_row, bit_off, std_tone);
                zf_xm6_pad_row_u8(dst_slot, noisy_len, (r1 > 0U) ? r1 : r2, pad_l, pad_r);
            } else if (gm_s127) {
                int8_t *dst_slot = (r1 > 0U)
                    ? (sc->ring1.s8[ym5] + ring_base)
                    : (sc->ring2.s8[ym5] + ring_base);
                s_after = zf_xm6_apply_line_sharp_s8(in_ptr, dst_slot, gm_row, x_idx_p,
                                                     sc->tone_lut, noisy_len, s_row, bit_off, std_tone);
                zf_xm6_pad_row_u8((uint8_t *)dst_slot, noisy_len, (r1 > 0U) ? r1 : r2, pad_l, pad_r);
            } else {
                int16_t *dst_slot = (r1 > 0U)
                    ? (sc->ring1.s16[ym5] + ring_base)
                    : (sc->ring2.s16[ym5] + ring_base);
                s_after = zf_xm6_apply_line_sharp_s16(in_ptr, dst_slot, gm_row, x_idx_p,
                                                      sc->tone_lut, noisy_len, s_row, bit_off, std_tone, gm_s511);
                zf_xm6_pad_row_s16(dst_slot, noisy_len, (r1 > 0U) ? r1 : r2, pad_l, pad_r);
            }

            s_row = multi_strip ? zf_xm6_gf2_mat_vec(sc->row_seed_jump, s_row) : s_after;

            if (r1 > 0U) {
                while (p1_out_y < p1_end && (y == y_in_end - 1U || p1_out_y + r1 <= y)) {
                    uint32_t oy1 = p1_out_y;
                    uint32_t j_m2 = zf_mod5(reflect101((int32_t)oy1 - 2, h));
                    uint32_t j_m1 = zf_mod5(reflect101((int32_t)oy1 - 1, h));
                    uint32_t j_0  = zf_mod5(oy1);
                    uint32_t j_p1 = zf_mod5(reflect101((int32_t)oy1 + 1, h));
                    uint32_t j_p2 = zf_mod5(reflect101((int32_t)oy1 + 2, h));
                    if (!sharp) {
                        uint8_t *p2_slot = sc->ring2.u8[j_0] + p2_base;
                        zf_xm6_blur5_u8_row(sc->ring1.u8[j_m2] + off1, sc->ring1.u8[j_m1] + off1,
                                            sc->ring1.u8[j_0] + off1, sc->ring1.u8[j_p1] + off1,
                                            sc->ring1.u8[j_p2] + off1, p2_slot, p1_len);
                        zf_xm6_pad_row_u8(p2_slot, p1_len, r2, pad_l, pad_r);
                    } else if (gm_s127) {
                        int8_t *p2_slot = sc->ring2.s8[j_0] + p2_base;
                        zf_xm6_blur5_s8_row(sc->ring1.s8[j_m2] + off1, sc->ring1.s8[j_m1] + off1,
                                            sc->ring1.s8[j_0] + off1, sc->ring1.s8[j_p1] + off1,
                                            sc->ring1.s8[j_p2] + off1, p2_slot, p1_len);
                        zf_xm6_pad_row_u8((uint8_t *)p2_slot, p1_len, r2, pad_l, pad_r);
                    } else {
                        int16_t *p2_slot = sc->ring2.s16[j_0] + p2_base;
                        zf_xm6_blur5_s16_row(sc->ring1.s16[j_m2] + off1, sc->ring1.s16[j_m1] + off1,
                                             sc->ring1.s16[j_0] + off1, sc->ring1.s16[j_p1] + off1,
                                             sc->ring1.s16[j_p2] + off1, p2_slot, p1_len, gm_s16k);
                        zf_xm6_pad_row_s16(p2_slot, p1_len, r2, pad_l, pad_r);
                    }
                    pump_stage2(&s2, oy1);
                    p1_out_y++;
                }
            } else {
                pump_stage2(&s2, y);
            }
        }
#if defined(XM6_TARGET_Z8_ELF0) && defined(XM6_USE_NIKON_DMA)
        if (s2.use_async_dma && s2.out_pending) {
            _ZN8NikonDMA11WaitRequestEjj(NIKON_DMA_CH_WRITE, s2.out_tok);
            s2.out_pending = 0;
        }
#endif
        x0 = x1;
    }

    return XM6_DSP_OK;
}

extern "C" void zf_grain_xm6_fill_preset(TFilmGrainInputParam *in,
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
extern "C" int32_t Z8_FilmGrain_Slot39_40(const TFilmGrainInputParam *in,
                                          TFilmGrainOutputParam *out)
{
    void *idm_buf = (void *)(uintptr_t)0x00008000u;
#ifdef XM6_USE_NIKON_DMA
    Xm6DmaOps ops;
    ops.dma_ext_to_idm = nikon_dma_ext_to_idm_sync;
    ops.dma_idm_to_ext = nikon_dma_idm_to_ext_sync;
    return zf_grain_xm6_run(in, out, idm_buf, 196608U, &ops);
#else
    return zf_grain_xm6_run(in, out, idm_buf, 196608U, NULL);
#endif
}
#endif
