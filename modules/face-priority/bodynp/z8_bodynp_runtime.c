/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 BODYNP V1 Pure-Scalar EL1 Orchestrator, Fail-Closed Validator,
 * Pure-Integer 3-Stripe Torso Color Histogram, Session Template & Zero-LL/SC Mailbox
 *
 * Bare-metal AArch64 EL1 compile contract:
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Guarantees:
 *   - 0 FP, 0 non-kernel SIMD, 0 ARMv8.2 sdot, 0 LL/SC, 0 writable .data/.bss, 0 libc
 */

#include "z8_bodynp_runtime.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BODYNP_HOST_TEST)
#define Z8_BODYNP_SEC(nm) __attribute__((section(".bodynp_v1.text." #nm)))
#else
#define Z8_BODYNP_SEC(nm)
#endif

/* ============================================================================
 * 1. Zero-Libc Helpers & Pure-Integer Math
 * ============================================================================ */

static Z8_BODYNP_SEC(bnp_zero_mem) void bnp_zero_mem(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static Z8_BODYNP_SEC(bnp_copy_bytes) void bnp_copy_bytes(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t    *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

static Z8_BODYNP_SEC(bnp_read_u32_le) uint32_t bnp_read_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0])       |
           ((uint32_t)p[1] << 8)  |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static Z8_BODYNP_SEC(bnp_crc32_ieee) uint32_t bnp_crc32_ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static Z8_BODYNP_SEC(bnp_isqrt64) uint64_t bnp_isqrt64(uint64_t n) {
    if (n == 0ULL) return 0ULL;
    uint64_t x = 1ULL << ((64u - (uint32_t)__builtin_clzll((unsigned long long)n) + 1u) >> 1);
    uint64_t y = (x + n / x) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

#ifndef Z8_BODYNP_BAREMETAL_NEON_ONLY
static inline int32_t bnp_sqrdmulh_s32(int32_t a, int32_t b) {
    return (int32_t)(((int64_t)a * (int64_t)b + (1LL << 30)) >> 31);
}

static inline int32_t bnp_scale_s32(int32_t acc, int32_t bias, int32_t mult_q31, int8_t shift) {
    int32_t a = (int32_t)((uint32_t)acc + (uint32_t)bias);
    if (shift > 0) {
        a = (int32_t)((uint32_t)a << (uint8_t)shift);
        return bnp_sqrdmulh_s32(a, mult_q31);
    }
    int32_t mulh = bnp_sqrdmulh_s32(a, mult_q31);
    if (shift < 0) {
        uint8_t r = (uint8_t)(-shift);
        return (int32_t)(((int64_t)mulh + (1LL << (r - 1u))) >> r);
    }
    return mulh;
}

static inline int8_t bnp_clamp_relu_i8(int32_t v) {
    if (v < 0)   v = 0;
    if (v > 127) v = 127;
    return (int8_t)v;
}
#endif /* !Z8_BODYNP_BAREMETAL_NEON_ONLY */

/* ============================================================================
 * 2. Fail-Closed 'Z8BD' Binary Validator & Zero-Copy Binder
 * ============================================================================ */

static Z8_BODYNP_SEC(bnp_bind_layer) void bnp_bind_layer(
    const uint8_t          *base,
    size_t                 *w_off,
    size_t                 *q_off,
    size_t                 *s_off,
    size_t                  w_bytes,
    uint32_t                cout,
    z8_bodynp_layer_ptrs_t *out_l
) {
    out_l->w  = (const int8_t *)(base + *w_off);
    out_l->qp = (const z8_bodynp_qparam_t *)(const void *)(base + *q_off);
    out_l->sh = (const int8_t *)(base + *s_off);
    *w_off += w_bytes;
    *q_off += (size_t)cout * sizeof(z8_bodynp_qparam_t);
    *s_off += (size_t)cout;
}

Z8_BODYNP_SEC(z8_bodynp_validate_and_bind) int z8_bodynp_validate_and_bind(
    const void             *blob,
    size_t                  blob_bytes,
    z8_bodynp_model_view_t *out_view
) {
    if (!out_view) return Z8_BODYNP_ERR_NULL;
    bnp_zero_mem(out_view, sizeof(*out_view));
    if (!blob) return Z8_BODYNP_ERR_NULL;
    if (blob_bytes < sizeof(z8_bodynp_hdr_t)) return Z8_BODYNP_ERR_SIZE;
    if (((uintptr_t)blob & 3u) != 0u) return Z8_BODYNP_ERR_NULL;

    const uint8_t *base = (const uint8_t *)blob;
    uint32_t magic       = bnp_read_u32_le(base + 0u);
    uint32_t version     = bnp_read_u32_le(base + 4u);
    uint32_t crc_exp     = bnp_read_u32_le(base + 8u);
    uint32_t total_bytes = bnp_read_u32_le(base + 12u);
    uint32_t in_w        = bnp_read_u32_le(base + 16u);
    uint32_t in_h        = bnp_read_u32_le(base + 20u);
    uint32_t emb_dim     = bnp_read_u32_le(base + 24u);
    uint32_t flags       = bnp_read_u32_le(base + 28u);

    if (magic != Z8_BODYNP_MAGIC)     return Z8_BODYNP_ERR_MAGIC;
    if (version != Z8_BODYNP_VERSION) return Z8_BODYNP_ERR_VERSION;
    if (in_w != Z8_BODYNP_IN_W || in_h != Z8_BODYNP_IN_H || emb_dim != Z8_BODYNP_EMB_DIM) {
        return Z8_BODYNP_ERR_DIMS;
    }
    if ((flags & ~Z8_BODYNP_FLAG_HAS_S3B) != 0u) return Z8_BODYNP_ERR_FLAGS;

    uint8_t has_s3b = (flags & Z8_BODYNP_FLAG_HAS_S3B) ? 1u : 0u;
    uint32_t expected_bytes = has_s3b ? Z8_BODYNP_STD142K_BYTES : Z8_BODYNP_COMPACT89K_BYTES;
    if (total_bytes != expected_bytes || blob_bytes != (size_t)expected_bytes) {
        return Z8_BODYNP_ERR_SIZE;
    }

    uint32_t crc_got = bnp_crc32_ieee(base + 32u, (size_t)total_bytes - 32u);
    if (crc_got != crc_exp) return Z8_BODYNP_ERR_CRC;

    uint16_t c1      = 32u;
    uint16_t c2      = 64u;
    uint16_t c2_exp  = has_s3b ? 112u : 96u;
    uint16_t c3      = 128u;
    uint16_t c3a_exp = has_s3b ? 160u : 144u;
    uint16_t c3b_exp = has_s3b ? 160u : 0u;

    size_t w_sec_bytes =
        16u * 3u * 3u * 4u +
        3u * 3u * 16u + (size_t)c1 * 16u +
        3u * 3u * c1  + (size_t)c1 * c1 +
        3u * 3u * c1  + (size_t)c2 * c1 +
        (size_t)c2_exp * c2 + 3u * 3u * c2_exp + (size_t)c2 * c2_exp +
        3u * 3u * c2  + (size_t)c3 * c2 +
        (size_t)c3a_exp * c3 + 3u * 3u * c3a_exp + (size_t)c3 * c3a_exp +
        (has_s3b ? ((size_t)c3b_exp * c3 + 3u * 3u * c3b_exp + (size_t)c3 * c3b_exp) : 0u) +
        (size_t)emb_dim * ((size_t)c3 * 2u);
    size_t w_sec_aligned = (w_sec_bytes + 15u) & ~(size_t)15u;

    uint32_t total_ch =
        16u + 16u + c1 + c1 + c1 +
        c1 + c2 + c2_exp + c2_exp + c2 +
        c2 + c3 + c3a_exp + c3a_exp + c3 +
        (has_s3b ? (uint32_t)(c3b_exp + c3b_exp + c3) : 0u) +
        emb_dim;

    size_t q_base = 32u + w_sec_aligned;
    size_t s_base = q_base + (size_t)total_ch * sizeof(z8_bodynp_qparam_t);
    size_t end_aligned = s_base + (((size_t)total_ch + 15u) & ~(size_t)15u);
    if (end_aligned != (size_t)total_bytes) return Z8_BODYNP_ERR_SIZE;

    /* Strict Q31 multiplier & signed-shift bounds validation across ALL channels */
    const z8_bodynp_qparam_t *all_q  = (const z8_bodynp_qparam_t *)(const void *)(base + q_base);
    const int8_t             *all_sh = (const int8_t *)(base + s_base);
    for (uint32_t i = 0u; i < total_ch; ++i) {
        if (all_q[i].mult_q31 < Z8_BODYNP_Q31_MIN || all_q[i].mult_q31 > Z8_BODYNP_Q31_MAX) {
            return Z8_BODYNP_ERR_QPARAM;
        }
        if (all_sh[i] < Z8_BODYNP_SHIFT_MIN || all_sh[i] > Z8_BODYNP_SHIFT_MAX) {
            return Z8_BODYNP_ERR_SHIFT;
        }
    }

    out_view->in_w        = in_w;
    out_view->in_h        = in_h;
    out_view->emb_dim     = emb_dim;
    out_view->flags       = flags;
    out_view->crc32       = crc_exp;
    out_view->total_bytes = total_bytes;
    out_view->c1          = c1;
    out_view->c2          = c2;
    out_view->c2_exp      = c2_exp;
    out_view->c3          = c3;
    out_view->c3a_exp     = c3a_exp;
    out_view->c3b_exp     = c3b_exp;
    out_view->has_s3b     = has_s3b;

    size_t wo = 32u, qo = q_base, so = s_base;
    bnp_bind_layer(base, &wo, &qo, &so, 16u * 9u * 4u,       16u,     &out_view->stem);
    bnp_bind_layer(base, &wo, &qo, &so, 9u * 16u,            16u,     &out_view->s1_dw1);
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)c1 * 16u,    c1,      &out_view->s1_pw1);
    bnp_bind_layer(base, &wo, &qo, &so, 9u * c1,             c1,      &out_view->s1_dw2);
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)c1 * c1,     c1,      &out_view->s1_pw2);
    bnp_bind_layer(base, &wo, &qo, &so, 9u * c1,             c1,      &out_view->s2_dw1);
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)c2 * c1,     c2,      &out_view->s2_pw1);
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)c2_exp * c2, c2_exp,  &out_view->s2a_exp);
    bnp_bind_layer(base, &wo, &qo, &so, 9u * c2_exp,         c2_exp,  &out_view->s2a_dw);
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)c2 * c2_exp, c2,      &out_view->s2a_prj);
    bnp_bind_layer(base, &wo, &qo, &so, 9u * c2,             c2,      &out_view->s3_dw1);
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)c3 * c2,     c3,      &out_view->s3_pw1);
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)c3a_exp * c3,c3a_exp, &out_view->s3a_exp);
    bnp_bind_layer(base, &wo, &qo, &so, 9u * c3a_exp,        c3a_exp, &out_view->s3a_dw);
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)c3 * c3a_exp,c3,      &out_view->s3a_prj);
    if (has_s3b) {
        bnp_bind_layer(base, &wo, &qo, &so, (size_t)c3b_exp * c3, c3b_exp, &out_view->s3b_exp);
        bnp_bind_layer(base, &wo, &qo, &so, 9u * c3b_exp,         c3b_exp, &out_view->s3b_dw);
        bnp_bind_layer(base, &wo, &qo, &so, (size_t)c3 * c3b_exp, c3,      &out_view->s3b_prj);
    }
    bnp_bind_layer(base, &wo, &qo, &so, (size_t)emb_dim * ((size_t)c3 * 2u), emb_dim, &out_view->fc);

    out_view->valid = 1u;
    return Z8_BODYNP_OK;
}

/* ============================================================================
 * 3. Pure-Scalar Reference Kernels (-mgeneral-regs-only, 0-LSB vs NEON & Python)
 * ============================================================================ */

#ifndef Z8_BODYNP_BAREMETAL_NEON_ONLY
static Z8_BODYNP_SEC(ref_bnp_stem) void ref_bnp_stem(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const z8_bodynp_layer_ptrs_t *l, int8_t *out
) {
    int32_t out_h = in_h >> 1;
    int32_t out_w = in_w >> 1;
    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * 16u;
            for (int32_t oc = 0; oc < 16; ++oc) {
                const int8_t *wf = l->w + (size_t)oc * 36u;
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *row = in + (size_t)iy * (size_t)in_w * 4u;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        const int8_t *p  = row + (size_t)ix * 4u;
                        const int8_t *wk = wf  + (size_t)(ky * 3 + kx) * 4u;
                        acc += (int32_t)p[0] * (int32_t)wk[0] + (int32_t)p[1] * (int32_t)wk[1]
                             + (int32_t)p[2] * (int32_t)wk[2] + (int32_t)p[3] * (int32_t)wk[3];
                    }
                }
                out_px[oc] = bnp_clamp_relu_i8(
                    bnp_scale_s32(acc, l->qp[oc].bias, l->qp[oc].mult_q31, l->sh[oc])
                );
            }
        }
    }
}

static Z8_BODYNP_SEC(ref_bnp_dw3x3) void ref_bnp_dw3x3(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const z8_bodynp_layer_ptrs_t *l, int8_t *out
) {
    int32_t out_h = (stride == 2) ? (in_h >> 1) : in_h;
    int32_t out_w = (stride == 2) ? (in_w >> 1) : in_w;
    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iyb = oy * stride - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ixb = ox * stride - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * (size_t)ch;
            for (int32_t c = 0; c < ch; ++c) {
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *row = in + (size_t)iy * (size_t)in_w * (size_t)ch;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        acc += (int32_t)row[(size_t)ix * (size_t)ch + (size_t)c] *
                               (int32_t)l->w[(size_t)(ky * 3 + kx) * (size_t)ch + (size_t)c];
                    }
                }
                out_px[c] = bnp_clamp_relu_i8(
                    bnp_scale_s32(acc, l->qp[c].bias, l->qp[c].mult_q31, l->sh[c])
                );
            }
        }
    }
}

static Z8_BODYNP_SEC(ref_bnp_pw1x1) void ref_bnp_pw1x1(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const z8_bodynp_layer_ptrs_t *l, const int8_t *residual_in, int8_t *out
) {
    for (int32_t p = 0; p < pixels; ++p) {
        const int8_t *in_px  = in  + (size_t)p * (size_t)cin;
        int8_t       *out_px = out + (size_t)p * (size_t)cout;
        const int8_t *res_px = residual_in ? (residual_in + (size_t)p * (size_t)cout) : (const int8_t *)0;
        for (int32_t oc = 0; oc < cout; ++oc) {
            const int8_t *wr = l->w + (size_t)oc * (size_t)cin;
            int32_t acc = 0;
            for (int32_t ic = 0; ic < cin; ++ic) {
                acc += (int32_t)in_px[ic] * (int32_t)wr[ic];
            }
            int32_t y = bnp_scale_s32(acc, l->qp[oc].bias, l->qp[oc].mult_q31, l->sh[oc]);
            if (res_px) y += (int32_t)res_px[oc];
            out_px[oc] = bnp_clamp_relu_i8(y);
        }
    }
}

static Z8_BODYNP_SEC(ref_bnp_hpool2_fc_l2norm) void ref_bnp_hpool2_fc_l2norm(
    const int8_t *in_h_w_128, int32_t h, int32_t w,
    const z8_bodynp_layer_ptrs_t *fc, int8_t *feat256, int32_t *raw64, int8_t out_q7[64]
) {
    int32_t hh       = h >> 1;
    int32_t area_top = hh * w;
    int32_t area_bot = (h - hh) * w;
    int32_t half_top = area_top >> 1;
    int32_t half_bot = area_bot >> 1;

    for (int32_t c = 0; c < 128; ++c) {
        int32_t st = 0;
        for (int32_t y = 0; y < hh; ++y) {
            const int8_t *row = in_h_w_128 + (size_t)y * (size_t)w * 128u + (size_t)c;
            for (int32_t x = 0; x < w; ++x) st += (int32_t)row[(size_t)x * 128u];
        }
        int32_t sb = 0;
        for (int32_t y = hh; y < h; ++y) {
            const int8_t *row = in_h_w_128 + (size_t)y * (size_t)w * 128u + (size_t)c;
            for (int32_t x = 0; x < w; ++x) sb += (int32_t)row[(size_t)x * 128u];
        }
        feat256[c]       = (int8_t)((st + half_top) / area_top);
        feat256[128 + c] = (int8_t)((sb + half_bot) / area_bot);
    }

    uint64_t norm_sq = 0ULL;
    for (int32_t oc = 0; oc < 64; ++oc) {
        const int8_t *wr = fc->w + (size_t)oc * 256u;
        int32_t acc = 0;
        for (int32_t ic = 0; ic < 256; ++ic) acc += (int32_t)feat256[ic] * (int32_t)wr[ic];
        int32_t v = bnp_scale_s32(acc, fc->qp[oc].bias, fc->qp[oc].mult_q31, fc->sh[oc]);
        raw64[oc] = v;
        norm_sq += (uint64_t)((int64_t)v * (int64_t)v);
    }

    uint64_t norm = bnp_isqrt64(norm_sq);
    if (norm == 0ULL) norm = 1ULL;
    int64_t denom = (int64_t)norm;
    for (int32_t oc = 0; oc < 64; ++oc) {
        int64_t num = (int64_t)raw64[oc] * 127LL;
        int64_t q   = (num >= 0) ? (num / denom) : -((-num + denom - 1LL) / denom);
        if (q < -127) q = -127;
        if (q >  127) q =  127;
        out_q7[oc] = (int8_t)q;
    }
}

Z8_BODYNP_SEC(z8_bodynp_infer_scalar) int z8_bodynp_infer_scalar(
    const z8_bodynp_model_view_t *m,
    const int8_t                 *in_48x96x4,
    int8_t                       *scratch,
    size_t                        scratch_bytes,
    int8_t                        out_q7[Z8_BODYNP_EMB_DIM]
) {
    if (!m || !m->valid || !in_48x96x4 || !scratch || !out_q7) return Z8_BODYNP_ERR_NULL;
    if (scratch_bytes < Z8_BODYNP_SCRATCH_BYTES) return Z8_BODYNP_ERR_SCRATCH;
    if (((uintptr_t)scratch & 3u) != 0u) return Z8_BODYNP_ERR_SCRATCH;

    int8_t *buf_a = scratch + Z8_BODYNP_SCRATCH_BUF_A_OFF; /* 18,432 B */
    int8_t *buf_b = scratch + Z8_BODYNP_SCRATCH_BUF_B_OFF; /* 18,432 B */
    int8_t *res   = scratch + Z8_BODYNP_SCRATCH_RES_OFF;   /*  9,216 B */

    /* Stem: 96x48x4 -> 48x24x16 (18,432 B in buf_a) */
    ref_bnp_stem(in_48x96x4, 96, 48, &m->stem, buf_a);

    /* Stage 1: 48x24x16 -> 24x12x16 (buf_b) -> 24x12x32 (9,216 B in buf_a) */
    ref_bnp_dw3x3(buf_a, 48, 24, 16, 2, &m->s1_dw1, buf_b);
    ref_bnp_pw1x1(buf_b, 24 * 12, 16, (int32_t)m->c1, &m->s1_pw1, (const int8_t *)0, buf_a);

    /* Stage 1b Residual: 24x12x32 */
    bnp_copy_bytes(res, buf_a, 24u * 12u * (size_t)m->c1);
    ref_bnp_dw3x3(buf_a, 24, 12, (int32_t)m->c1, 1, &m->s1_dw2, buf_b);
    ref_bnp_pw1x1(buf_b, 24 * 12, (int32_t)m->c1, (int32_t)m->c1, &m->s1_pw2, res, buf_a);

    /* Stage 2: 24x12x32 -> 12x6x32 -> 12x6x64 (4,608 B in buf_a) */
    ref_bnp_dw3x3(buf_a, 24, 12, (int32_t)m->c1, 2, &m->s2_dw1, buf_b);
    ref_bnp_pw1x1(buf_b, 12 * 6, (int32_t)m->c1, (int32_t)m->c2, &m->s2_pw1, (const int8_t *)0, buf_a);

    /* Stage 2a MBConv Residual: 12x6x64 -> c2_exp -> 12x6x64 */
    bnp_copy_bytes(res, buf_a, 12u * 6u * (size_t)m->c2);
    ref_bnp_pw1x1(buf_a, 12 * 6, (int32_t)m->c2, (int32_t)m->c2_exp, &m->s2a_exp, (const int8_t *)0, buf_b);
    ref_bnp_dw3x3(buf_b, 12, 6, (int32_t)m->c2_exp, 1, &m->s2a_dw, buf_a);
    ref_bnp_pw1x1(buf_a, 12 * 6, (int32_t)m->c2_exp, (int32_t)m->c2, &m->s2a_prj, res, buf_b);
    bnp_copy_bytes(buf_a, buf_b, 12u * 6u * (size_t)m->c2);

    /* Stage 3: 12x6x64 -> 6x3x64 -> 6x3x128 (2,304 B in buf_a) */
    ref_bnp_dw3x3(buf_a, 12, 6, (int32_t)m->c2, 2, &m->s3_dw1, buf_b);
    ref_bnp_pw1x1(buf_b, 6 * 3, (int32_t)m->c2, (int32_t)m->c3, &m->s3_pw1, (const int8_t *)0, buf_a);

    /* Stage 3a MBConv Residual */
    bnp_copy_bytes(res, buf_a, 6u * 3u * (size_t)m->c3);
    ref_bnp_pw1x1(buf_a, 6 * 3, (int32_t)m->c3, (int32_t)m->c3a_exp, &m->s3a_exp, (const int8_t *)0, buf_b);
    ref_bnp_dw3x3(buf_b, 6, 3, (int32_t)m->c3a_exp, 1, &m->s3a_dw, buf_a);
    ref_bnp_pw1x1(buf_a, 6 * 3, (int32_t)m->c3a_exp, (int32_t)m->c3, &m->s3a_prj, res, buf_b);
    bnp_copy_bytes(buf_a, buf_b, 6u * 3u * (size_t)m->c3);

    /* Optional Stage 3b MBConv Residual (STD142K flags & 1) */
    if (m->has_s3b) {
        bnp_copy_bytes(res, buf_a, 6u * 3u * (size_t)m->c3);
        ref_bnp_pw1x1(buf_a, 6 * 3, (int32_t)m->c3, (int32_t)m->c3b_exp, &m->s3b_exp, (const int8_t *)0, buf_b);
        ref_bnp_dw3x3(buf_b, 6, 3, (int32_t)m->c3b_exp, 1, &m->s3b_dw, buf_a);
        ref_bnp_pw1x1(buf_a, 6 * 3, (int32_t)m->c3b_exp, (int32_t)m->c3, &m->s3b_prj, res, buf_b);
        bnp_copy_bytes(buf_a, buf_b, 6u * 3u * (size_t)m->c3);
    }

    /* 2-Stripe H-Pool + FC 256->64 + isqrt64 L2-Norm */
    ref_bnp_hpool2_fc_l2norm(buf_a, 6, 3, &m->fc, buf_b, (int32_t *)(void *)res, out_q7);
    return Z8_BODYNP_OK;
}
#endif /* !Z8_BODYNP_BAREMETAL_NEON_ONLY */

#ifndef Z8_BODYNP_SCALAR_ONLY
static Z8_BODYNP_SEC(bnp_mbconv_res_neon) void bnp_mbconv_res_neon(
    int8_t *buf_a, int8_t *buf_b, int8_t *res,
    int32_t h, int32_t w, int32_t c_io, int32_t c_exp,
    const z8_bodynp_layer_ptrs_t *l_exp,
    const z8_bodynp_layer_ptrs_t *l_dw,
    const z8_bodynp_layer_ptrs_t *l_prj
) {
    int32_t px = h * w;
    size_t  nb = (size_t)px * (size_t)c_io;
    bnp_copy_bytes(res, buf_a, nb);
    z8_bodynp_k_pwconv1x1_neon(buf_a, px, c_io, c_exp, l_exp->w, l_exp->qp, l_exp->sh, (const int8_t *)0, buf_b);
    z8_bodynp_k_dwconv3x3_neon(buf_b, h, w, c_exp, 1, l_dw->w, l_dw->qp, l_dw->sh, buf_a);
    z8_bodynp_k_pwconv1x1_neon(buf_a, px, c_exp, c_io, l_prj->w, l_prj->qp, l_prj->sh, res, buf_b);
    bnp_copy_bytes(buf_a, buf_b, nb);
}

Z8_BODYNP_SEC(z8_bodynp_infer_neon) int z8_bodynp_infer_neon(
    const z8_bodynp_model_view_t *m,
    const int8_t                 *in_48x96x4,
    int8_t                       *scratch,
    size_t                        scratch_bytes,
    int8_t                        out_q7[Z8_BODYNP_EMB_DIM]
) {
    if (!m || !m->valid || !in_48x96x4 || !scratch || !out_q7) return Z8_BODYNP_ERR_NULL;
    if (scratch_bytes < Z8_BODYNP_SCRATCH_BYTES) return Z8_BODYNP_ERR_SCRATCH;
    if (((uintptr_t)scratch & 3u) != 0u) return Z8_BODYNP_ERR_SCRATCH;

    int8_t *buf_a = scratch + Z8_BODYNP_SCRATCH_BUF_A_OFF;
    int8_t *buf_b = scratch + Z8_BODYNP_SCRATCH_BUF_B_OFF;
    int8_t *res   = scratch + Z8_BODYNP_SCRATCH_RES_OFF;

    z8_bodynp_k_stem_neon(in_48x96x4, 96, 48, m->stem.w, m->stem.qp, m->stem.sh, buf_a);

    z8_bodynp_k_dwconv3x3_neon(buf_a, 48, 24, 16, 2, m->s1_dw1.w, m->s1_dw1.qp, m->s1_dw1.sh, buf_b);
    z8_bodynp_k_pwconv1x1_neon(buf_b, 24 * 12, 16, (int32_t)m->c1, m->s1_pw1.w, m->s1_pw1.qp, m->s1_pw1.sh, (const int8_t *)0, buf_a);

    bnp_copy_bytes(res, buf_a, 24u * 12u * (size_t)m->c1);
    z8_bodynp_k_dwconv3x3_neon(buf_a, 24, 12, (int32_t)m->c1, 1, m->s1_dw2.w, m->s1_dw2.qp, m->s1_dw2.sh, buf_b);
    z8_bodynp_k_pwconv1x1_neon(buf_b, 24 * 12, (int32_t)m->c1, (int32_t)m->c1, m->s1_pw2.w, m->s1_pw2.qp, m->s1_pw2.sh, res, buf_a);

    z8_bodynp_k_dwconv3x3_neon(buf_a, 24, 12, (int32_t)m->c1, 2, m->s2_dw1.w, m->s2_dw1.qp, m->s2_dw1.sh, buf_b);
    z8_bodynp_k_pwconv1x1_neon(buf_b, 12 * 6, (int32_t)m->c1, (int32_t)m->c2, m->s2_pw1.w, m->s2_pw1.qp, m->s2_pw1.sh, (const int8_t *)0, buf_a);

    bnp_mbconv_res_neon(buf_a, buf_b, res, 12, 6, (int32_t)m->c2, (int32_t)m->c2_exp, &m->s2a_exp, &m->s2a_dw, &m->s2a_prj);

    z8_bodynp_k_dwconv3x3_neon(buf_a, 12, 6, (int32_t)m->c2, 2, m->s3_dw1.w, m->s3_dw1.qp, m->s3_dw1.sh, buf_b);
    z8_bodynp_k_pwconv1x1_neon(buf_b, 6 * 3, (int32_t)m->c2, (int32_t)m->c3, m->s3_pw1.w, m->s3_pw1.qp, m->s3_pw1.sh, (const int8_t *)0, buf_a);

    bnp_mbconv_res_neon(buf_a, buf_b, res, 6, 3, (int32_t)m->c3, (int32_t)m->c3a_exp, &m->s3a_exp, &m->s3a_dw, &m->s3a_prj);
    if (m->has_s3b) {
        bnp_mbconv_res_neon(buf_a, buf_b, res, 6, 3, (int32_t)m->c3, (int32_t)m->c3b_exp, &m->s3b_exp, &m->s3b_dw, &m->s3b_prj);
    }

    z8_bodynp_k_hpool2_fc256_to_64_l2norm_neon(
        buf_a, 6, 3, m->fc.w, m->fc.qp, m->fc.sh, buf_b, (int32_t *)(void *)res, out_q7
    );
    return Z8_BODYNP_OK;
}
#endif /* !Z8_BODYNP_SCALAR_ONLY */

Z8_BODYNP_SEC(z8_bodynp_cosine_q7_to_q15_scalar) int32_t z8_bodynp_cosine_q7_to_q15_scalar(
    const int8_t a[64], const int8_t b[64]
) {
    int64_t  dot = 0;
    uint64_t na  = 0ULL;
    uint64_t nb  = 0ULL;
    for (int32_t i = 0; i < 64; ++i) {
        int32_t ai = (int32_t)a[i];
        int32_t bi = (int32_t)b[i];
        dot += (int64_t)ai * (int64_t)bi;
        na  += (uint64_t)(int64_t)(ai * ai);
        nb  += (uint64_t)(int64_t)(bi * bi);
    }
    if (na == 0ULL || nb == 0ULL) return 0;
    uint64_t denom = bnp_isqrt64(na * nb);
    if (denom == 0ULL) return 0;
    int64_t num  = dot * 32767LL;
    int64_t half = (int64_t)(denom >> 1);
    int64_t sim  = (num >= 0) ? ((num + half) / (int64_t)denom)
                              : ((num - half) / (int64_t)denom);
    if (sim >  32767LL) sim =  32767LL;
    if (sim < -32768LL) sim = -32768LL;
    return (int32_t)sim;
}

/* ============================================================================
 * 4. Pure-Integer 3-Stripe Torso Color Histogram (Zero FP, Zero Heap)
 * ============================================================================ */

static inline int32_t bnp_clamp_int(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static Z8_BODYNP_SEC(bnp_accum_pixel_hist) void bnp_accum_pixel_hist(
    int32_t   r,
    int32_t   g,
    int32_t   b,
    uint16_t *stripe_bins,
    int32_t  *sum_y,
    int32_t  *sum_cb,
    int32_t  *sum_cr,
    int32_t  *sum_sat
) {
    /* 1) Pure-integer BT.601 YCbCr -> 4x4x4 = 64 bins (focused chroma range [72..184]) */
    int32_t y  = (77 * r + 150 * g + 29 * b) >> 8;
    int32_t cb = 128 + ((-43 * r - 85 * g + 128 * b) >> 8);
    int32_t cr = 128 + ((128 * r - 107 * g - 21 * b) >> 8);

    int32_t yb  = bnp_clamp_int(y >> 6, 0, 3);
    int32_t cbb = bnp_clamp_int((cb - 72) / 28, 0, 3);
    int32_t crb = bnp_clamp_int((cr - 72) / 28, 0, 3);
    stripe_bins[yb * 16 + cbb * 4 + crb]++;

    /* 2) Pure-integer HSV -> 8(H) x 2(S) x 4(V) = 64 bins */
    int32_t mx = r;
    if (g > mx) mx = g;
    if (b > mx) mx = b;
    int32_t mn = r;
    if (g < mn) mn = g;
    if (b < mn) mn = b;
    int32_t d = mx - mn;

    int32_t vb = bnp_clamp_int(mx >> 6, 0, 3);
    int32_t sat255 = (mx > 0) ? ((d * 255) / mx) : 0;
    int32_t sb = (sat255 >= 76) ? 1 : 0; /* Low vs chromatic saturation split */
    int32_t hb = 0;
    if (d > 4) {
        int32_t h_q8; /* [0..1535] */
        if (mx == r) {
            h_q8 = ((g - b) * 256) / d;
            if (h_q8 < 0) h_q8 += 1536;
        } else if (mx == g) {
            h_q8 = 512 + ((b - r) * 256) / d;
        } else {
            h_q8 = 1024 + ((r - g) * 256) / d;
        }
        hb = bnp_clamp_int((h_q8 * 8) / 1536, 0, 7);
    }
    stripe_bins[64 + hb * 8 + sb * 4 + vb]++;

    *sum_y   += y;
    *sum_cb  += cb;
    *sum_cr  += cr;
    *sum_sat += sat255;
}

static Z8_BODYNP_SEC(bnp_finalize_stripe) void bnp_finalize_stripe(
    uint16_t *stripe_bins,
    int32_t   px_count,
    int32_t   sum_y,
    int32_t   sum_cb,
    int32_t   sum_cr,
    int32_t   sum_sat,
    uint8_t   sig6[6]
) {
    if (px_count <= 0) px_count = 1;
    /* Hellinger-sqrt Q8 transform: sqrt(count / px_count) * 256 = isqrt(count * 65536 / px_count) */
    uint32_t dom_bin = 0u;
    uint16_t dom_cnt = 0u;
    for (uint32_t i = 0u; i < Z8_BODYNP_CLOTH_STRIPE_BINS; ++i) {
        uint32_t c = (uint32_t)stripe_bins[i];
        if (i < 64u && c > (uint32_t)dom_cnt) {
            dom_cnt = (uint16_t)c;
            dom_bin = i;
        }
        uint64_t scaled = ((uint64_t)c << 16) / (uint64_t)(uint32_t)px_count;
        uint64_t rt = bnp_isqrt64(scaled);
        if (rt > 256ULL) rt = 256ULL;
        stripe_bins[i] = (uint16_t)rt;
    }
    sig6[0] = (uint8_t)bnp_clamp_int(sum_y / px_count, 0, 255);
    sig6[1] = (uint8_t)bnp_clamp_int(sum_cb / px_count, 0, 255);
    sig6[2] = (uint8_t)bnp_clamp_int(sum_cr / px_count, 0, 255);
    sig6[3] = (uint8_t)bnp_clamp_int(sum_sat / px_count, 0, 255);
    sig6[4] = (uint8_t)(dom_bin & 0xFFu);
    sig6[5] = (uint8_t)bnp_clamp_int(((int32_t)dom_cnt * 255) / px_count, 0, 255);
}

static Z8_BODYNP_SEC(bnp_cloth_hist_core) void bnp_cloth_hist_core(
    const void             *pixels,
    int32_t                 w,
    int32_t                 h,
    int32_t                 stride_bytes,
    int32_t                 skip_top30,
    int32_t                 is_rgb0_i8,
    z8_bodynp_cloth_hist_t *out_hist
) {
    if (!out_hist) return;
    bnp_zero_mem(out_hist, sizeof(*out_hist));
    if (!pixels || w <= 0 || h <= 0) return;
    if (!is_rgb0_i8 && stride_bytes < w * 3) return;

    int32_t y_start = skip_top30 ? ((h * 3) / 10) : 0;
    int32_t y_span  = h - y_start;
    if (y_span < 3) { y_start = 0; y_span = h; }

    int32_t total_y = 0, total_sat = 0, total_px = 0;
    for (int32_t s = 0; s < 3; ++s) {
        int32_t sy0 = y_start + (s * y_span) / 3;
        int32_t sy1 = y_start + ((s + 1) * y_span) / 3;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > h) sy1 = h;

        uint16_t *sbins = &out_hist->bins[(size_t)s * Z8_BODYNP_CLOTH_STRIPE_BINS];
        int32_t sum_y = 0, sum_cb = 0, sum_cr = 0, sum_sat = 0, cnt = 0;
        for (int32_t y = sy0; y < sy1; ++y) {
            const uint8_t *row_u8 = (const uint8_t *)pixels + (size_t)y * (size_t)stride_bytes;
            const int8_t  *row_i8 = (const int8_t  *)pixels + (size_t)y * (size_t)w * 4u;
            for (int32_t x = 0; x < w; ++x) {
                int32_t r, g, b;
                if (is_rgb0_i8) {
                    const int8_t *px = row_i8 + (size_t)x * 4u;
                    r = bnp_clamp_int((int32_t)px[0] + 128, 0, 255);
                    g = bnp_clamp_int((int32_t)px[1] + 128, 0, 255);
                    b = bnp_clamp_int((int32_t)px[2] + 128, 0, 255);
                } else {
                    const uint8_t *px = row_u8 + (size_t)x * 3u;
                    r = (int32_t)px[0];
                    g = (int32_t)px[1];
                    b = (int32_t)px[2];
                }
                bnp_accum_pixel_hist(r, g, b, sbins, &sum_y, &sum_cb, &sum_cr, &sum_sat);
                cnt++;
            }
        }
        total_y   += sum_y;
        total_sat += sum_sat;
        total_px  += cnt;
        bnp_finalize_stripe(sbins, cnt, sum_y, sum_cb, sum_cr, sum_sat, &out_hist->sig20[s * 6]);
    }
    if (total_px <= 0) total_px = 1;
    out_hist->sig20[18] = (uint8_t)bnp_clamp_int(total_y / total_px, 0, 255);
    out_hist->sig20[19] = (uint8_t)bnp_clamp_int(total_sat / total_px, 0, 255);
}

Z8_BODYNP_SEC(z8_bodynp_cloth_hist_from_rgb888) void z8_bodynp_cloth_hist_from_rgb888(
    const uint8_t          *rgb,
    int32_t                 w,
    int32_t                 h,
    int32_t                 stride_bytes,
    int32_t                 skip_top30,
    z8_bodynp_cloth_hist_t *out_hist
) {
    bnp_cloth_hist_core(rgb, w, h, stride_bytes, skip_top30, 0, out_hist);
}

Z8_BODYNP_SEC(z8_bodynp_cloth_hist_from_rgb0_i8) void z8_bodynp_cloth_hist_from_rgb0_i8(
    const int8_t           *rgb0_i8,
    int32_t                 w,
    int32_t                 h,
    int32_t                 skip_top30,
    z8_bodynp_cloth_hist_t *out_hist
) {
    bnp_cloth_hist_core(rgb0_i8, w, h, w * 4, skip_top30, 1, out_hist);
}

Z8_BODYNP_SEC(z8_bodynp_cloth_hist_cosine_q15) int32_t z8_bodynp_cloth_hist_cosine_q15(
    const z8_bodynp_cloth_hist_t *a,
    const z8_bodynp_cloth_hist_t *b
) {
    if (!a || !b) return 0;
    uint64_t dot = 0ULL, na = 0ULL, nb = 0ULL;
    for (uint32_t i = 0u; i < Z8_BODYNP_CLOTH_TOTAL_BINS; ++i) {
        uint64_t ai = (uint64_t)a->bins[i];
        uint64_t bi = (uint64_t)b->bins[i];
        dot += ai * bi;
        na  += ai * ai;
        nb  += bi * bi;
    }
    if (na == 0ULL || nb == 0ULL) return 0;
    uint64_t denom = bnp_isqrt64(na * nb);
    if (denom == 0ULL) return 0;
    uint64_t sim = (dot * 32767ULL + (denom >> 1)) / denom;
    if (sim > 32767ULL) sim = 32767ULL;
    return (int32_t)sim;
}

Z8_BODYNP_SEC(z8_bodynp_cloth_sig20_sim_q15) int32_t z8_bodynp_cloth_sig20_sim_q15(
    const uint8_t a[Z8_P0_BODY_CLOTH_SIG_BYTES],
    const uint8_t b[Z8_P0_BODY_CLOTH_SIG_BYTES]
) {
    if (!a || !b) return 0;
    /* L1 similarity across 3-stripe mean (Y, Cb, Cr, Sat) -> Q15 [0..32767] */
    int32_t dist = 0;
    for (int32_t s = 0; s < 3; ++s) {
        int32_t dy  = (int32_t)a[s * 6 + 0] - (int32_t)b[s * 6 + 0];
        int32_t dcb = (int32_t)a[s * 6 + 1] - (int32_t)b[s * 6 + 1];
        int32_t dcr = (int32_t)a[s * 6 + 2] - (int32_t)b[s * 6 + 2];
        int32_t ds  = (int32_t)a[s * 6 + 3] - (int32_t)b[s * 6 + 3];
        if (dy  < 0) dy  = -dy;
        if (dcb < 0) dcb = -dcb;
        if (dcr < 0) dcr = -dcr;
        if (ds  < 0) ds  = -ds;
        /* Weight chroma (Cb,Cr) 2x relative to luma for lighting invariance */
        dist += dy + (dcb * 2) + (dcr * 2) + ds;
    }
    /* Max weighted L1 per stripe ~ 6*128; scale so dist=0 -> 32767, dist>=480 -> 0 */
    int32_t sim = 32767 - (dist * 32767) / 480;
    return bnp_clamp_int(sim, 0, 32767);
}

/* ============================================================================
 * 5. Session-Temporary VIP Torso Template EMA (NEVER Persisted to GalleryV2)
 * ============================================================================ */

Z8_BODYNP_SEC(z8_bodynp_tpl_clear) void z8_bodynp_tpl_clear(z8_body_mbox_tpl_t *tpl) {
    if (!tpl) return;
    bnp_zero_mem(tpl, sizeof(*tpl));
    tpl->tpl_person = -1;
}

Z8_BODYNP_SEC(z8_bodynp_tpl_update_ema) void z8_bodynp_tpl_update_ema(
    z8_body_mbox_tpl_t *tpl,
    int32_t             person_id,
    uint64_t            now_us,
    const int8_t        new_emb_q7[Z8_BODYNP_EMB_DIM],
    const uint8_t       new_cloth_sig[Z8_P0_BODY_CLOTH_SIG_BYTES]
) {
    if (!tpl || !new_emb_q7 || person_id < 0) return;

    if (!tpl->tpl_valid || tpl->tpl_person != person_id) {
        bnp_copy_bytes(tpl->vip_body_q7, new_emb_q7, Z8_BODYNP_EMB_DIM);
        if (new_cloth_sig) {
            bnp_copy_bytes(tpl->vip_cloth_sig, new_cloth_sig, Z8_P0_BODY_CLOTH_SIG_BYTES);
        }
        tpl->tpl_person     = person_id;
        tpl->tpl_updates    = 1u;
        tpl->tpl_last_ts_us = now_us;
        tpl->tpl_valid      = 1u;
        return;
    }

    /* Pure-integer EMA (alpha = 1/8): blend = 7*old + 1*new, then isqrt64 L2-renormalize -> Q7 */
    int32_t  acc[Z8_BODYNP_EMB_DIM];
    uint64_t norm_sq = 0ULL;
    for (uint32_t i = 0u; i < Z8_BODYNP_EMB_DIM; ++i) {
        int32_t v = (int32_t)tpl->vip_body_q7[i] * 7 + (int32_t)new_emb_q7[i];
        acc[i] = v;
        norm_sq += (uint64_t)((int64_t)v * (int64_t)v);
    }
    uint64_t norm = bnp_isqrt64(norm_sq);
    if (norm > 0ULL) {
        int64_t denom = (int64_t)norm;
        int64_t half  = denom >> 1;
        for (uint32_t i = 0u; i < Z8_BODYNP_EMB_DIM; ++i) {
            int64_t num = (int64_t)acc[i] * 127LL;
            int64_t q   = (num >= 0) ? ((num + half) / denom) : ((num - half) / denom);
            if (q < -127) q = -127;
            if (q >  127) q =  127;
            tpl->vip_body_q7[i] = (int8_t)q;
        }
    }
    if (new_cloth_sig) {
        for (uint32_t i = 0u; i < Z8_P0_BODY_CLOTH_SIG_BYTES; ++i) {
            uint32_t b = ((uint32_t)tpl->vip_cloth_sig[i] * 7u + (uint32_t)new_cloth_sig[i] + 4u) >> 3;
            tpl->vip_cloth_sig[i] = (uint8_t)(b > 255u ? 255u : b);
        }
    }
    if (tpl->tpl_updates < 0xFFFFFFFFu) tpl->tpl_updates++;
    tpl->tpl_last_ts_us = now_us;
}

/* ============================================================================
 * 6. P0_BODY_MBOX Zero-LL/SC Single-Writer & Even/Odd Seqlock Primitives
 *    - Compiles to pure LDAR / STLR / DMB ISHST / DMB ISHLD on AArch64 (0 LL/SC!)
 *    - 100% ThreadSanitizer-instrumented on Host!
 * ============================================================================ */

static inline uint32_t bnp_load_acquire_u32(const uint32_t *p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline void bnp_store_release_u32(uint32_t *p, uint32_t v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static inline void bnp_fence_store(void) {
#if defined(__aarch64__) && !defined(Z8_BODYNP_HOST_TEST)
    __asm__ volatile("dmb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void bnp_fence_load(void) {
#if defined(__aarch64__) && !defined(Z8_BODYNP_HOST_TEST)
    __asm__ volatile("dmb ishld" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

/* Relaxed word-wise atomic copy for Seqlock payload (TSan-clean & strict-align safe) */
static Z8_BODYNP_SEC(bnp_copy_u32_relaxed) void bnp_copy_u32_relaxed(
    uint32_t       *dst,
    const uint32_t *src,
    size_t          n_words
) {
    for (size_t i = 0u; i < n_words; ++i) {
        uint32_t w = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
        __atomic_store_n(&dst[i], w, __ATOMIC_RELAXED);
    }
}

Z8_BODYNP_SEC(z8_body_mbox_init_defaults) void z8_body_mbox_init_defaults(z8_p0_body_mbox_t *mb) {
    if (!mb) return;
    bnp_zero_mem(mb, sizeof(*mb));
    mb->cfg.magic            = Z8_P0_BODY_MBOX_MAGIC;
    mb->cfg.abi_ver          = Z8_P0_BODY_MBOX_ABI_VER;
    mb->cfg.enable_flags     = Z8_BODY_EN_RUNTIME | Z8_BODY_EN_SIDE_FUSE |
                               Z8_BODY_EN_BACK_HOLD | Z8_BODY_EN_DUAL_CLOTH_GATE;
    mb->cfg.t_body_keep_q15  = Z8_BODY_DEF_T_KEEP_Q15;
    mb->cfg.t_body_reacq_q15 = Z8_BODY_DEF_T_REACQ_Q15;
    mb->cfg.t_cloth_hist_q15 = Z8_BODY_DEF_T_CLOTH_HIST_Q15;
    mb->cfg.t_cloth_emb_q15  = Z8_BODY_DEF_T_CLOTH_EMB_Q15;
    mb->cfg.margin_body_q15  = Z8_BODY_DEF_MARGIN_Q15;
    mb->cfg.max_back_hold_ms = Z8_BODY_DEF_MAX_BACK_HOLD_MS;
    mb->cfg.min_body_lv_h    = Z8_BODY_DEF_MIN_LV_H;
    mb->req.active_person    = -1;
    mb->tpl.tpl_person       = -1;
    bnp_fence_store();
    bnp_store_release_u32(&mb->cfg.cfg_gen, 1u);
}

Z8_BODYNP_SEC(z8_body_mbox_write_cfg) void z8_body_mbox_write_cfg(
    z8_p0_body_mbox_t             *mb,
    const z8_body_mbox_cfg_line_t *cfg_in
) {
    if (!mb || !cfg_in) return;
    uint32_t next_gen = __atomic_load_n(&mb->cfg.cfg_gen, __ATOMIC_RELAXED) + 1u;
    const uint32_t *src = (const uint32_t *)(const void *)cfg_in;
    uint32_t       *dst = (uint32_t *)(void *)&mb->cfg;
    /* Copy all words except cfg_gen (word 2) */
    for (size_t i = 0u; i < sizeof(z8_body_mbox_cfg_line_t) / 4u; ++i) {
        if (i == 2u) continue;
        __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
    }
    bnp_fence_store();
    bnp_store_release_u32(&mb->cfg.cfg_gen, next_gen);
}

Z8_BODYNP_SEC(z8_body_mbox_post_req) void z8_body_mbox_post_req(
    z8_p0_body_mbox_t             *mb,
    const z8_body_mbox_req_line_t *req_in
) {
    if (!mb || !req_in) return;
    uint32_t next_seq = __atomic_load_n(&mb->req.req_seq, __ATOMIC_RELAXED) + 1u;
    const uint32_t *src = (const uint32_t *)(const void *)req_in;
    uint32_t       *dst = (uint32_t *)(void *)&mb->req;
    /* Copy payload words [1..15], then release-publish req_seq (word 0) */
    for (size_t i = 1u; i < sizeof(z8_body_mbox_req_line_t) / 4u; ++i) {
        __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
    }
    bnp_fence_store();
    bnp_store_release_u32(&mb->req.req_seq, next_seq);
}

Z8_BODYNP_SEC(z8_body_mbox_publish_resp) void z8_body_mbox_publish_resp(
    z8_p0_body_mbox_t             *mb,
    const z8_body_mbox_resp_hdr_t *hdr_in,
    const z8_body_mbox_resp_vec_t *vec_in
) {
    if (!mb || !hdr_in || !vec_in) return;
    uint32_t cur = __atomic_load_n(&mb->resp_hdr.resp_seq, __ATOMIC_RELAXED);
    uint32_t odd = (cur & ~1u) + 1u;

    /* Step 1: Publish odd sequence -> readers see write in progress */
    bnp_store_release_u32(&mb->resp_hdr.resp_seq, odd);
    bnp_fence_store();

    /* Step 2: Write payload (hdr words [1..31] + vec words [0..63]) */
    const uint32_t *hsrc = (const uint32_t *)(const void *)hdr_in;
    uint32_t       *hdst = (uint32_t *)(void *)&mb->resp_hdr;
    bnp_copy_u32_relaxed(hdst + 1u, hsrc + 1u, (sizeof(z8_body_mbox_resp_hdr_t) / 4u) - 1u);

    const uint32_t *vsrc = (const uint32_t *)(const void *)vec_in;
    uint32_t       *vdst = (uint32_t *)(void *)&mb->resp_vec;
    bnp_copy_u32_relaxed(vdst, vsrc, sizeof(z8_body_mbox_resp_vec_t) / 4u);

    /* Step 3: Store fence + publish even sequence -> snapshot consistent */
    bnp_fence_store();
    bnp_store_release_u32(&mb->resp_hdr.resp_seq, odd + 1u);
}

Z8_BODYNP_SEC(z8_body_mbox_read_resp_snapshot) int z8_body_mbox_read_resp_snapshot(
    const z8_p0_body_mbox_t *mb,
    z8_body_resp_snapshot_t *out_snap,
    uint32_t                 max_retries
) {
    if (!mb || !out_snap) return 0;
    if (max_retries == 0u) max_retries = 4u;

    for (uint32_t attempt = 0u; attempt < max_retries; ++attempt) {
        uint32_t s1 = bnp_load_acquire_u32(&mb->resp_hdr.resp_seq);
        if ((s1 & 1u) != 0u) {
            continue; /* Writer in progress */
        }
        const uint32_t *hsrc = (const uint32_t *)(const void *)&mb->resp_hdr;
        uint32_t       *hdst = (uint32_t *)(void *)&out_snap->hdr;
        hdst[0] = s1;
        bnp_copy_u32_relaxed(hdst + 1u, hsrc + 1u, (sizeof(z8_body_mbox_resp_hdr_t) / 4u) - 1u);

        const uint32_t *vsrc = (const uint32_t *)(const void *)&mb->resp_vec;
        uint32_t       *vdst = (uint32_t *)(void *)&out_snap->vec;
        bnp_copy_u32_relaxed(vdst, vsrc, sizeof(z8_body_mbox_resp_vec_t) / 4u);

        bnp_fence_load();
        uint32_t s2 = bnp_load_acquire_u32(&mb->resp_hdr.resp_seq);
        if (s1 == s2) {
            return 1;
        }
    }
    return 0;
}
