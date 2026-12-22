/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c12hd) EXPEED 7 CEVA-XM6 Core 2 (ELF#2 PHDR[11])
 * Parameterized HD + P3 NeuPro-S Core 2 Runtime & VPU-Accelerated Bridge Implementation
 * (supports legacy 'M1U3' v1, legacy 'BC2U' v1..v4, and parameterized 'BC2U' v5/v6 HD+P3).
 *
 * Strictly freestanding (compiles cleanly as C11 on Host ASan/UBSan and as
 * CEVA-XM6 C++11 with <vec-c.h> 256-bit VPU vector bursts + IDM TCM staging):
 *   - ZERO libc calls (no memcpy/memset/malloc)
 *   - ZERO writable .data / .bss, ZERO .rodata (bitwise CRC32, reg-only VPU consts)
 *   - ZERO FP in all 5 XM6 bridges & input LUT preprocessing (exact 0-LSB!)
 *   - Generalized 32B VPU+TCM nearest2x_add for all (in_h, in_w) with in_w <= 64
 *   - Granular live step_stage telemetry (0x41..0x49 -> 0x05)
 */

#include "z8_m1_u384_xm6_runtime.h"

#if defined(__cevaxm6__) && defined(__cplusplus)
#include <vec-c.h>
#define Z8_XM6_VPU 1
#else
#define Z8_XM6_VPU 0
#endif

/* ============================================================================
 * 1. Freestanding Scalar & Endian Helpers (Zero Libc, Zero .rodata)
 * ============================================================================ */

static inline void m1_mark_stage(const Z8M1U384Context *ctx, uint32_t code) {
    if (ctx && ctx->step_stage_ptr) {
        *ctx->step_stage_ptr = code;
    }
}

static inline uint32_t m1_align64(uint32_t v) {
    return (v + 63u) & ~63u;
}

static inline uint32_t m1_max32(uint32_t a, uint32_t b) {
    return (a > b) ? a : b;
}

static inline uint32_t m1_buf_sz(uint32_t c, uint32_t h, uint32_t w, uint32_t guard) {
    return m1_align64((c * h * w + (guard ? w : 0u)) * 2u);
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)(((uint32_t)p[0]) | ((uint32_t)p[1] << 8));
}

static void wr_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_outmap_slot(uint8_t *workbuf, uint32_t off, const uint8_t *g_private_base, const void *ptr) {
    if (sizeof(void *) == 4u) {
        wr_u32_le(workbuf + off, (uint32_t)(uintptr_t)ptr);
    } else {
        uint32_t rel = (uint32_t)((const uint8_t *)ptr - g_private_base);
        wr_u32_le(workbuf + off, rel);
    }
}

static void copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t n) {
#if Z8_XM6_VPU
    uint32_t i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)src) & 31u) == 0u) {
        for (; i + 32u <= n; i += 32u) {
            *(uchar32 *)(dst + i) = *(const uchar32 *)(src + i);
        }
    } else if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
        for (; i + 4u <= n; i += 4u) {
            *(uint32_t *)(dst + i) = *(const uint32_t *)(src + i);
        }
    }
    for (; i < n; ++i) {
        dst[i] = src[i];
    }
#else
    for (uint32_t i = 0u; i < n; ++i) {
        dst[i] = src[i];
    }
#endif
}

static void zero_i16(int16_t *dst, uint32_t count) {
#if Z8_XM6_VPU
    uint32_t i = 0u;
    if ((((uintptr_t)dst) & 31u) == 0u) {
        short16 z = (short16)((short)0);
        for (; i + 16u <= count; i += 16u) {
            *(short16 *)(dst + i) = z;
        }
    }
    for (; i < count; ++i) {
        dst[i] = 0;
    }
#else
    for (uint32_t i = 0u; i < count; ++i) {
        dst[i] = 0;
    }
#endif
}

/* ============================================================================
 * 1b. Deterministic 64B-Aligned Ping-Pong Arena Layout Calculator
 *     Exact match with compile_hd_bench_bundles.py & ARM64 decoder!
 * ============================================================================ */

void z8_m1_compute_arena_layout(
    const Z8M1U384BundleHeader *hdr,
    Z8M1ArenaLayout            *out
) {
    uint32_t is_m1 = (hdr->magic == Z8_M1U384_MAGIC) ? 1u : 0u;
    uint32_t is_param = ((hdr->magic == Z8_BIRD_C2_MAGIC || is_m1) &&
                         (hdr->version == Z8_BIRD_C2_VER_HD5 || hdr->version == Z8_BIRD_C2_VER_HD6_P3)) ? 1u : 0u;
    if (!is_param) {
        /* 100% bit-identical legacy M1U3 v1 / BC2U v1..4 384x256 layout */
        out->in_w            = Z8_M1_IN_W;
        out->in_h            = Z8_M1_IN_H;
        out->w1 = 192u; out->h1 = 128u;
        out->w2 = 96u;  out->h2 = 64u;
        out->w3 = 48u;  out->h3 = 32u;
        out->w4 = 24u;  out->h4 = 16u;
        out->w5 = 12u;  out->h5 = 8u;
        out->ch_stem = 16u; out->ch_s2 = 32u; out->ch_s3 = 64u; out->ch_s4 = 128u; out->ch_s5 = 160u;
        out->fine_c          = (hdr->magic == Z8_BIRD_C2_MAGIC) ? Z8_BIRD_C2_FINE_C : Z8_M1_PACKED_C;
        out->coarse_c        = (hdr->magic == Z8_BIRD_C2_MAGIC) ? Z8_BIRD_C2_COARSE_C : Z8_M1_PACKED_C;
        out->p3_c            = 0u;
        out->with_p3         = 0u;
        out->off_buf_in      = Z8_M1_OFF_BUF_IN;
        out->off_buf_stem    = Z8_M1_OFF_BUF_STEM;
        out->off_buf_s2c     = Z8_M1_OFF_BUF_S2C;
        out->off_buf_x_s3    = Z8_M1_OFF_BUF_X_S3;
        out->off_buf_s3_c2   = Z8_M1_OFF_BUF_S3_C2;
        out->off_buf_s3_out  = Z8_M1_OFF_BUF_S3_OUT;
        out->off_buf_p4_in   = Z8_M1_OFF_BUF_P4_IN;
        out->off_buf_s4_c    = Z8_M1_OFF_BUF_S4_C;
        out->off_buf_p4      = Z8_M1_OFF_BUF_P4;
        out->off_buf_p5_in   = Z8_M1_OFF_BUF_P5_IN;
        out->off_buf_s5_c    = Z8_M1_OFF_BUF_S5_C;
        out->off_buf_p5      = Z8_M1_OFF_BUF_P5;
        out->off_buf_fpn_lat = Z8_M1_OFF_BUF_FPN_LAT;
        out->off_buf_p3_lat  = 0u;
        out->off_buf_coarse  = Z8_M1_OFF_BUF_COARSE56;
        out->off_buf_p4_plus = Z8_M1_OFF_BUF_P4_PLUS;
        out->off_buf_fine    = Z8_M1_OFF_BUF_FINE56;
        out->off_buf_p3_out  = 0u;
        out->peak_bytes      = Z8_M1_ARENA_REQUIRED_BYTES;
        return;
    }

    uint32_t in_w = hdr->in_w;
    uint32_t in_h = hdr->in_h;
    uint32_t w1 = in_w >> 1, h1 = in_h >> 1;
    uint32_t w2 = in_w >> 2, h2 = in_h >> 2;
    uint32_t w3 = in_w >> 3, h3 = in_h >> 3;
    uint32_t w4 = in_w >> 4, h4 = in_h >> 4;
    uint32_t w5 = in_w >> 5, h5 = in_h >> 5;

    uint32_t ch_stem = hdr->ch_stem ? hdr->ch_stem : 16u;
    uint32_t ch_s2   = hdr->ch_s2   ? hdr->ch_s2   : 32u;
    uint32_t ch_s3   = hdr->ch_s3   ? hdr->ch_s3   : 64u;
    uint32_t ch_s4   = hdr->ch_s4   ? hdr->ch_s4   : 128u;
    uint32_t ch_s5   = hdr->ch_s5   ? hdr->ch_s5   : 160u;
    uint32_t fine_c  = is_m1 ? hdr->packed_out_c : hdr->ani_c;
    uint32_t coarse_c = is_m1 ? hdr->packed_out_c : hdr->veh_c;
    uint32_t with_p3 = (hdr->version == Z8_BIRD_C2_VER_HD6_P3 && hdr->n_registries == 6u) ? 1u : 0u;
    uint32_t p3_c    = with_p3 ? hdr->p3_c : 0u;

    uint32_t sz_in      = m1_buf_sz(3u,      in_h, in_w, 1u);
    uint32_t sz_stem    = m1_buf_sz(ch_stem, h1,   w1,   1u);
    uint32_t sz_s2c     = m1_buf_sz(ch_s2,   h2,   w2,   1u);
    uint32_t sz_s3      = m1_buf_sz(ch_s3,   h3,   w3,   1u);
    uint32_t sz_p4      = m1_buf_sz(ch_s4,   h4,   w4,   1u);
    uint32_t sz_p5      = m1_buf_sz(ch_s5,   h5,   w5,   0u);
    uint32_t sz_fpn_lat = m1_buf_sz(ch_s4,   h5,   w5,   0u);
    uint32_t sz_coarse  = m1_buf_sz(coarse_c, h5,  w5,   0u);
    uint32_t sz_fine    = m1_buf_sz(fine_c,  h4,   w4,   0u);
    uint32_t sz_p3_lat  = with_p3 ? m1_buf_sz(ch_s3, h4, w4, 0u) : 0u;
    uint32_t sz_p3_out  = with_p3 ? m1_buf_sz(p3_c,  h3, w3, 0u) : 0u;

    uint32_t off_stem   = m1_max32(sz_in, m1_max32(sz_s2c, sz_s3));
    uint32_t base_hi    = with_p3 ? sz_s3 : 0u;
    uint32_t p5_or_p3l  = m1_max32(sz_p5 + sz_fpn_lat, sz_p3_lat);
    uint32_t off_coarse = m1_align64(base_hi + sz_p4 + p5_or_p3l);
    uint32_t off_fine   = m1_align64(off_coarse + sz_coarse);
    uint32_t off_p3_out = with_p3 ? m1_align64(off_fine + sz_fine) : 0u;

    uint32_t peak = off_stem + sz_stem;
    peak = m1_max32(peak, off_stem + sz_s3);
    peak = m1_max32(peak, base_hi + sz_p4 + sz_p4);
    peak = m1_max32(peak, base_hi + sz_p4 + sz_p5 + sz_p5);
    peak = m1_max32(peak, off_fine + sz_fine);
    if (with_p3) {
        peak = m1_max32(peak, off_p3_out + sz_p3_out);
    }

    out->in_w = in_w; out->in_h = in_h;
    out->w1 = w1; out->h1 = h1;
    out->w2 = w2; out->h2 = h2;
    out->w3 = w3; out->h3 = h3;
    out->w4 = w4; out->h4 = h4;
    out->w5 = w5; out->h5 = h5;
    out->ch_stem = ch_stem; out->ch_s2 = ch_s2; out->ch_s3 = ch_s3;
    out->ch_s4 = ch_s4; out->ch_s5 = ch_s5;
    out->fine_c = fine_c; out->coarse_c = coarse_c; out->p3_c = p3_c;
    out->with_p3 = with_p3;

    out->off_buf_in      = 0u;
    out->off_buf_stem    = off_stem;
    out->off_buf_s2c     = 0u;
    out->off_buf_x_s3    = off_stem;
    out->off_buf_s3_c2   = 0u;
    out->off_buf_s3_out  = with_p3 ? 0u : off_stem;
    out->off_buf_p4_in   = base_hi;
    out->off_buf_s4_c    = base_hi + sz_p4;
    out->off_buf_p4      = base_hi;
    out->off_buf_p5_in   = base_hi + sz_p4;
    out->off_buf_s5_c    = base_hi + sz_p4 + sz_p5;
    out->off_buf_p5      = base_hi + sz_p4;
    out->off_buf_fpn_lat = base_hi + sz_p4 + sz_p5;
    out->off_buf_p3_lat  = base_hi + sz_p4;
    out->off_buf_coarse  = off_coarse;
    out->off_buf_p4_plus = base_hi;
    out->off_buf_fine    = off_fine;
    out->off_buf_p3_out  = off_p3_out;
    out->peak_bytes      = peak;
}

/* ============================================================================
 * 2. Bitwise IEEE 802.3 CRC-32 (Zero .rodata Table, TCM-Staged Header Read)
 * ============================================================================ */

static uint32_t crc32_update_byte(uint32_t crc, uint8_t b) {
    crc ^= (uint32_t)b;
    for (uint32_t bit = 0u; bit < 8u; ++bit) {
        uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
        crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
    return crc;
}

uint32_t z8_m1_u384_crc32(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc = crc32_update_byte(crc, data[i]);
    }
    return ~crc;
}

static uint32_t crc32_header_masked_buf(uint8_t *hdr_tcm) {
    uint8_t s0 = hdr_tcm[0x10], s1 = hdr_tcm[0x11], s2 = hdr_tcm[0x12], s3 = hdr_tcm[0x13];
    hdr_tcm[0x10] = 0u;
    hdr_tcm[0x11] = 0u;
    hdr_tcm[0x12] = 0u;
    hdr_tcm[0x13] = 0u;
    uint32_t crc = z8_m1_u384_crc32(hdr_tcm, Z8_M1U384_HEADER_BYTES);
    hdr_tcm[0x10] = s0;
    hdr_tcm[0x11] = s1;
    hdr_tcm[0x12] = s2;
    hdr_tcm[0x13] = s3;
    return crc;
}

/* ============================================================================
 * 3. Bundle Validation & Registry Native-Stride Reader
 * ============================================================================ */

uint32_t z8_m1_u384_validate_bundle(
    const uint8_t *bundle_base,
    uint32_t       bundle_bytes,
    int            check_payload_crc
) {
    if (bundle_base == (const uint8_t *)0 || bundle_bytes < Z8_M1U384_HEADER_BYTES) {
        return Z8_M1_ERR_BAD_PARAM;
    }
    if (bundle_bytes > Z8_M1U384_SLOT31_32_BUDGET) {
        return Z8_M1_ERR_BAD_SIZE;
    }

    Z8M1U384BundleHeader hdr_tcm __attribute__((aligned(32)));
    copy_bytes((uint8_t *)&hdr_tcm, bundle_base, Z8_M1U384_HEADER_BYTES);
    const Z8M1U384BundleHeader *hdr = &hdr_tcm;

    int is_m1   = (hdr->magic == Z8_M1U384_MAGIC);
    int is_bird = (hdr->magic == Z8_BIRD_C2_MAGIC);
    if (!is_m1 && !is_bird) {
        return Z8_M1_ERR_BAD_MAGIC;
    }
    if (is_m1 && hdr->version != Z8_M1U384_VERSION && hdr->version != Z8_BIRD_C2_VER_HD5) {
        return Z8_M1_ERR_BAD_VERSION;
    }
    if (is_bird && (hdr->version < 1u || hdr->version > Z8_BIRD_C2_VER_HD6_P3)) {
        return Z8_M1_ERR_BAD_VERSION;
    }

    int is_param = ((is_bird && (hdr->version == Z8_BIRD_C2_VER_HD5 || hdr->version == Z8_BIRD_C2_VER_HD6_P3)) ||
                    (is_m1 && hdr->version == Z8_BIRD_C2_VER_HD5));
    uint32_t exp_regs = (is_bird && hdr->version == Z8_BIRD_C2_VER_HD6_P3) ? 6u : 5u;

    if (hdr->header_bytes != Z8_M1U384_HEADER_BYTES ||
        hdr->total_bytes > bundle_bytes ||
        hdr->total_bytes <= Z8_M1U384_HEADER_BYTES ||
        hdr->n_registries != exp_regs ||
        hdr->in_c != Z8_M1_IN_C) {
        return Z8_M1_ERR_BAD_SIZE;
    }

    if (!is_param) {
        int out_geom_ok = is_m1
            ? (hdr->packed_out_c == Z8_M1_PACKED_C && hdr->ani_c == Z8_M1_ANI_C && hdr->veh_c == Z8_M1_VEH_C)
            : (hdr->packed_out_c == Z8_BIRD_C2_PACKED_C && hdr->ani_c == Z8_BIRD_C2_FINE_C && hdr->veh_c == Z8_BIRD_C2_COARSE_C);
        if (hdr->in_w != Z8_M1_IN_W || hdr->in_h != Z8_M1_IN_H ||
            !out_geom_ok ||
            hdr->fine_w != Z8_M1_FINE_W || hdr->fine_h != Z8_M1_FINE_H ||
            hdr->coarse_w != Z8_M1_COARSE_W || hdr->coarse_h != Z8_M1_COARSE_H) {
            return Z8_M1_ERR_BAD_SIZE;
        }
    } else {
        int ch_ok = is_m1
            ? (hdr->packed_out_c == Z8_M1_PACKED_C && hdr->ani_c == Z8_M1_ANI_C && hdr->veh_c == Z8_M1_VEH_C)
            : (hdr->ani_c >= 22u && hdr->ani_c <= 32u && hdr->veh_c >= 33u && hdr->veh_c <= 48u);
        if (hdr->in_w < 128u || hdr->in_w > 640u || (hdr->in_w & 31u) != 0u ||
            hdr->in_h < 128u || hdr->in_h > 480u || (hdr->in_h & 31u) != 0u ||
            hdr->fine_w != (hdr->in_w >> 4) || hdr->fine_h != (hdr->in_h >> 4) ||
            hdr->coarse_w != (hdr->in_w >> 5) || hdr->coarse_h != (hdr->in_h >> 5) ||
            !ch_ok) {
            return Z8_M1_ERR_BAD_SIZE;
        }
        if (exp_regs == 6u && (hdr->p3_c < 22u || hdr->p3_c > 32u)) {
            return Z8_M1_ERR_BAD_SIZE;
        }
        Z8M1ArenaLayout lay;
        z8_m1_compute_arena_layout(hdr, &lay);
        if (lay.peak_bytes > (Z8_M1U384_CDNN_HEAP_BYTES - 64u) ||
            (hdr->off_buf_coarse != 0u && hdr->off_buf_coarse != lay.off_buf_coarse) ||
            (hdr->off_buf_fine   != 0u && hdr->off_buf_fine   != lay.off_buf_fine)) {
            return Z8_M1_ERR_ARENA_TOO_SMALL;
        }
    }

    if (crc32_header_masked_buf((uint8_t *)&hdr_tcm) != hdr->header_crc32) {
        return Z8_M1_ERR_HDR_CRC;
    }

    if (check_payload_crc) {
        uint32_t payload_len = hdr->total_bytes - Z8_M1U384_HEADER_BYTES;
        if (z8_m1_u384_crc32(bundle_base + Z8_M1U384_HEADER_BYTES, payload_len) != hdr->payload_crc32) {
            return Z8_M1_ERR_PAYLOAD_CRC;
        }
    }

    for (uint32_t i = 0u; i < exp_regs; ++i) {
        const Z8M1U384RegEntry *re = &hdr->regs[i];
        if (re->offset < Z8_M1U384_HEADER_BYTES ||
            re->size < 0x50u ||
            re->offset > hdr->total_bytes ||
            re->size > (hdr->total_bytes - re->offset)) {
            return Z8_M1_ERR_BAD_SIZE;
        }
        const uint8_t *reg_ptr = bundle_base + re->offset;
        if (rd_u32_le(reg_ptr + 0x3Cu) != Z8_M1U384_NEUPRO_MAGIC) {
            return Z8_M1_ERR_REG_MAGIC;
        }
        if (check_payload_crc) {
            if (z8_m1_u384_crc32(reg_ptr, re->size) != re->crc32) {
                return Z8_M1_ERR_REG_CRC;
            }
        }
    }

    return Z8_M1_OK;
}

void z8_m1_u384_read_task_strides(
    const uint8_t *reg_base,
    uint32_t       task_idx,
    uint32_t      *out_in_w,
    uint32_t      *out_in_ch,
    uint32_t      *out_out_w,
    uint32_t      *out_out_ch
) {
    const uint8_t *ent = reg_base + 0x50u + task_idx * 0x2Cu;
    uint32_t desc_off  = rd_u32_le(ent + 0x20u);
    const uint8_t *td  = reg_base + desc_off;
    uint32_t td8       = rd_u32_le(td + 0x20u);
    uint32_t td9       = rd_u32_le(td + 0x24u);
    uint32_t td10      = rd_u32_le(td + 0x28u);

    *out_in_w   = td8 & 0xFFFFu;
    *out_out_w  = (td8 >> 16) & 0xFFFFu;
    *out_in_ch  = td9;
    *out_out_ch = td10;
}

/* ============================================================================
 * 4. Pure-Integer 0-LSB VPU-Accelerated XM6 Bridge & Preprocessing Kernels
 * ============================================================================ */

static inline int16_t clamp_i32_to_sym_i16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32767) return -32767;
    return (int16_t)v;
}

static inline int16_t leaky_rshift3_i16(int16_t v) {
    if (v >= 0) {
        return v;
    }
    uint32_t mag = (uint32_t)(-(int32_t)v);
    int32_t res  = -(int32_t)((mag + 7u) >> 3);
    return (int16_t)res;
}

void z8_m1_u384_u8_to_i16_chw(
    int16_t       *dst_i16,
    const uint8_t *src_u8,
    const int16_t  lut[256],
    uint32_t       n_elems,
    uint32_t       guard_elems
) {
#if Z8_XM6_VPU
    int16_t lut_tcm[256] __attribute__((aligned(32)));
    copy_bytes((uint8_t *)lut_tcm, (const uint8_t *)lut, 512u);

    uint8_t in_tcm[256]  __attribute__((aligned(32)));
    int16_t out_tcm[256] __attribute__((aligned(32)));

    uint32_t i = 0u;
    int src_aligned32 = ((((uintptr_t)src_u8) & 31u) == 0u);
    int dst_aligned32 = ((((uintptr_t)dst_i16) & 31u) == 0u);

    for (; i + 256u <= n_elems; i += 256u) {
        if (src_aligned32) {
            const uchar32 *sv = (const uchar32 *)(src_u8 + i);
            uchar32       *tv = (uchar32 *)in_tcm;
            for (uint32_t b = 0u; b < 8u; ++b) {
                tv[b] = sv[b];
            }
        } else {
            copy_bytes(in_tcm, src_u8 + i, 256u);
        }

        const uint32_t *in_w  = (const uint32_t *)in_tcm;
        uint32_t       *out_w = (uint32_t *)out_tcm;
        for (uint32_t w = 0u; w < 64u; ++w) {
            uint32_t px4 = in_w[w];
            uint32_t a0 = (uint16_t)lut_tcm[px4 & 0xFFu];
            uint32_t a1 = (uint16_t)lut_tcm[(px4 >> 8) & 0xFFu];
            uint32_t a2 = (uint16_t)lut_tcm[(px4 >> 16) & 0xFFu];
            uint32_t a3 = (uint16_t)lut_tcm[px4 >> 24];
            out_w[2u * w + 0u] = a0 | (a1 << 16);
            out_w[2u * w + 1u] = a2 | (a3 << 16);
        }

        if (dst_aligned32) {
            const short16 *tv = (const short16 *)out_tcm;
            short16       *dv = (short16 *)(dst_i16 + i);
            for (uint32_t b = 0u; b < 16u; ++b) {
                dv[b] = tv[b];
            }
        } else {
            copy_bytes((uint8_t *)(dst_i16 + i), (const uint8_t *)out_tcm, 512u);
        }
    }

    for (; i < n_elems; ++i) {
        dst_i16[i] = lut_tcm[src_u8[i]];
    }
#else
    for (uint32_t i = 0u; i < n_elems; ++i) {
        dst_i16[i] = lut[src_u8[i]];
    }
#endif
    if (guard_elems > 0u) {
        zero_i16(dst_i16 + n_elems, guard_elems);
    }
}

void z8_m1_u384_bridge_add_leaky(
    int16_t       *dst,
    const int16_t *a,
    const int16_t *b,
    uint32_t       n_elems,
    int            apply_leaky
) {
#if Z8_XM6_VPU
    uint32_t i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)a | (uintptr_t)b) & 31u) == 0u) {
        const short c_min = (short)-32767;
        const short c_max = (short)32767;
        const short c_zero = (short)0;
        if (apply_leaky) {
            for (; i + 16u <= n_elems; i += 16u) {
                short16 va = *(const short16 *)(a + i);
                short16 vb = *(const short16 *)(b + i);
                short16 s  = vaddsats16(va, vb);
                s          = vclip(s, c_min, c_max);
                unsigned short neg = vcmp(lt, s, c_zero);
                short16 sh = s >> 3;
                *(short16 *)(dst + i) = vselect(sh, s, neg);
            }
        } else {
            for (; i + 16u <= n_elems; i += 16u) {
                short16 va = *(const short16 *)(a + i);
                short16 vb = *(const short16 *)(b + i);
                short16 s  = vaddsats16(va, vb);
                *(short16 *)(dst + i) = vclip(s, c_min, c_max);
            }
        }
    }
    if (apply_leaky) {
        for (; i < n_elems; ++i) {
            int32_t s  = (int32_t)a[i] + (int32_t)b[i];
            int16_t cl = clamp_i32_to_sym_i16(s);
            dst[i]     = leaky_rshift3_i16(cl);
        }
    } else {
        for (; i < n_elems; ++i) {
            int32_t s = (int32_t)a[i] + (int32_t)b[i];
            dst[i]    = clamp_i32_to_sym_i16(s);
        }
    }
#else
    if (apply_leaky) {
        for (uint32_t i = 0u; i < n_elems; ++i) {
            int32_t s  = (int32_t)a[i] + (int32_t)b[i];
            int16_t cl = clamp_i32_to_sym_i16(s);
            dst[i]     = leaky_rshift3_i16(cl);
        }
    } else {
        for (uint32_t i = 0u; i < n_elems; ++i) {
            int32_t s = (int32_t)a[i] + (int32_t)b[i];
            dst[i]    = clamp_i32_to_sym_i16(s);
        }
    }
#endif
}

void z8_m1_u384_bridge_nearest2x_add(
    int16_t       *dst,
    const int16_t *p4,
    const int16_t *fpn_lat,
    uint32_t       channels,
    uint32_t       in_h,
    uint32_t       in_w
) {
    const uint32_t out_h     = in_h * 2u;
    const uint32_t out_w     = in_w * 2u;
    const uint32_t in_plane  = in_h * in_w;
    const uint32_t out_plane = out_h * out_w;

#if Z8_XM6_VPU
    /* Ultra-fast whole-plane VPU+TCM path for 384x256 P5->P4 (12x8 -> 24x16) */
    if (in_w == 12u && in_h == 8u &&
        (((uintptr_t)dst | (uintptr_t)p4 | (uintptr_t)fpn_lat) & 31u) == 0u) {
        int16_t lat_tcm[96]  __attribute__((aligned(32)));
        int16_t p4_tcm[384]  __attribute__((aligned(32)));
        int16_t up2_tcm[48]  __attribute__((aligned(32)));
        const short c_min = (short)-32767;
        const short c_max = (short)32767;

        for (uint32_t c = 0u; c < channels; ++c) {
            const short16 *lv = (const short16 *)(fpn_lat + c * 96u);
            const short16 *pv = (const short16 *)(p4      + c * 384u);
            short16       *dv = (short16 *)      (dst     + c * 384u);
            short16       *lt = (short16 *)lat_tcm;
            short16       *pt = (short16 *)p4_tcm;
            short16       *ut = (short16 *)up2_tcm;

            for (uint32_t v = 0u; v < 6u;  ++v) lt[v] = lv[v];
            for (uint32_t v = 0u; v < 24u; ++v) pt[v] = pv[v];

            uint32_t *up2_w = (uint32_t *)up2_tcm;
            for (uint32_t y = 0u; y < 8u; ++y) {
                const int16_t *lat_row = lat_tcm + y * 12u;
                for (uint32_t x = 0u; x < 12u; ++x) {
                    uint32_t d = (uint16_t)lat_row[x];
                    uint32_t pair = d | (d << 16);
                    up2_w[x]       = pair;
                    up2_w[x + 12u] = pair;
                }
                short16 *rp = pt + y * 3u;
                rp[0] = vclip(vaddsats16(rp[0], ut[0]), c_min, c_max);
                rp[1] = vclip(vaddsats16(rp[1], ut[1]), c_min, c_max);
                rp[2] = vclip(vaddsats16(rp[2], ut[2]), c_min, c_max);
            }

            for (uint32_t v = 0u; v < 24u; ++v) dv[v] = pt[v];
        }
        return;
    }

    /* Universal 100% 32-byte aligned short16 VPU streaming path for ALL HD & P3 sizes
     * (15x10, 18x12, 24x16, 30x20, 36x24, etc., in_w <= 64 -> out_w <= 128; stack = 448 B).
     * Eliminates ALL unaligned 1B/4B AXI DRAM bursts on uncached EXPEED 7 g_pPrivate:
     * exact minimum 32B short16 bursts for fpn_lat, p4, and dst! */
    if (in_w >= 4u && in_w <= 64u &&
        (((uintptr_t)dst | (uintptr_t)p4 | (uintptr_t)fpn_lat) & 31u) == 0u &&
        ((channels * in_plane) & 15u) == 0u &&
        ((channels * out_plane) & 15u) == 0u) {
        int16_t lat_blk[16]     __attribute__((aligned(32)));
        int16_t lat_row_tcm[64] __attribute__((aligned(32)));
        int16_t up_row_tcm[128] __attribute__((aligned(32)));
        int16_t up16_tcm[16]    __attribute__((aligned(32)));
        const short c_min = (short)-32767;
        const short c_max = (short)32767;
        const short16 *lv = (const short16 *)fpn_lat;
        const short16 *pv = (const short16 *)p4;
        short16       *dv = (short16 *)dst;
        uint32_t *up_row_w = (uint32_t *)up_row_tcm;
        const uint32_t total_out_vecs = (channels * out_plane) >> 4;

        uint32_t cached_blk = 0xFFFFFFFFu;
        uint32_t cur_lat_c  = 0xFFFFFFFFu;
        uint32_t cur_lat_y  = 0xFFFFFFFFu;
        uint32_t c = 0u, oy = 0u, ox = 0u;

        for (uint32_t vec = 0u; vec < total_out_vecs; ++vec) {
            if (ox + 16u <= out_w) {
                uint32_t y_in = oy >> 1;
                if (c != cur_lat_c || y_in != cur_lat_y) {
                    uint32_t rem = in_w;
                    uint32_t dx = 0u;
                    uint32_t cur = c * in_plane + y_in * in_w;
                    while (rem > 0u) {
                        uint32_t blk  = cur >> 4;
                        uint32_t lane = cur & 15u;
                        if (blk != cached_blk) {
                            *(short16 *)lat_blk = lv[blk];
                            cached_blk = blk;
                        }
                        uint32_t take = 16u - lane;
                        if (take > rem) take = rem;
                        for (uint32_t k = 0u; k < take; ++k) {
                            lat_row_tcm[dx + k] = lat_blk[lane + k];
                        }
                        cur += take;
                        dx  += take;
                        rem -= take;
                    }
                    for (uint32_t x = 0u; x < in_w; ++x) {
                        uint32_t d = (uint16_t)lat_row_tcm[x];
                        up_row_w[x] = d | (d << 16);
                    }
                    cur_lat_c = c;
                    cur_lat_y = y_in;
                }
                for (uint32_t k = 0u; k < 16u; ++k) {
                    up16_tcm[k] = up_row_tcm[ox + k];
                }
                ox += 16u;
                if (ox == out_w) {
                    ox = 0u;
                    if (++oy == out_h) {
                        oy = 0u;
                        ++c;
                    }
                }
            } else {
                for (uint32_t k = 0u; k < 16u; ++k) {
                    uint32_t y_in = oy >> 1;
                    if (c != cur_lat_c || y_in != cur_lat_y) {
                        uint32_t rem = in_w;
                        uint32_t dx = 0u;
                        uint32_t cur = c * in_plane + y_in * in_w;
                        while (rem > 0u) {
                            uint32_t blk  = cur >> 4;
                            uint32_t lane = cur & 15u;
                            if (blk != cached_blk) {
                                *(short16 *)lat_blk = lv[blk];
                                cached_blk = blk;
                            }
                            uint32_t take = 16u - lane;
                            if (take > rem) take = rem;
                            for (uint32_t k2 = 0u; k2 < take; ++k2) {
                                lat_row_tcm[dx + k2] = lat_blk[lane + k2];
                            }
                            cur += take;
                            dx  += take;
                            rem -= take;
                        }
                        for (uint32_t x = 0u; x < in_w; ++x) {
                            uint32_t d = (uint16_t)lat_row_tcm[x];
                            up_row_w[x] = d | (d << 16);
                        }
                        cur_lat_c = c;
                        cur_lat_y = y_in;
                    }
                    up16_tcm[k] = up_row_tcm[ox];
                    if (++ox == out_w) {
                        ox = 0u;
                        if (++oy == out_h) {
                            oy = 0u;
                            ++c;
                        }
                    }
                }
            }
            short16 vp = pv[vec];
            dv[vec] = vclip(vaddsats16(vp, *(const short16 *)up16_tcm), c_min, c_max);
        }
        return;
    }
#endif

    for (uint32_t c = 0u; c < channels; ++c) {
        const int16_t *lat_c = fpn_lat + c * in_plane;
        const int16_t *p4_c  = p4      + c * out_plane;
        int16_t       *dst_c = dst     + c * out_plane;

        for (uint32_t y = 0u; y < in_h; ++y) {
            const int16_t *lat_row = lat_c + y * in_w;
            const int16_t *p4_r0   = p4_c  + (2u * y) * out_w;
            const int16_t *p4_r1   = p4_r0 + out_w;
            int16_t       *dst_r0  = dst_c + (2u * y) * out_w;
            int16_t       *dst_r1  = dst_r0 + out_w;

            for (uint32_t x = 0u; x < in_w; ++x) {
                int32_t up = (int32_t)lat_row[x];
                uint32_t ox = 2u * x;
                dst_r0[ox]      = clamp_i32_to_sym_i16((int32_t)p4_r0[ox]      + up);
                dst_r0[ox + 1u] = clamp_i32_to_sym_i16((int32_t)p4_r0[ox + 1u] + up);
                dst_r1[ox]      = clamp_i32_to_sym_i16((int32_t)p4_r1[ox]      + up);
                dst_r1[ox + 1u] = clamp_i32_to_sym_i16((int32_t)p4_r1[ox + 1u] + up);
            }
        }
    }
}

/* ============================================================================
 * 5. Multi-Group NeuPro-S Registry Driver (5 or 6 Registries, Parameterized HD+P3)
 * ============================================================================ */

static uint32_t patch_task_native(
    const Z8M1U384RuntimeOps *ops,
    uint32_t                  reg_idx,
    const uint8_t            *reg_base,
    uint32_t                  task_id,
    const uint8_t            *in_ptr,
    uint8_t                  *out_ptr
) {
    uint32_t iw = 0u, ich = 0u, ow = 0u, och = 0u;
    z8_m1_u384_read_task_strides(reg_base, task_id, &iw, &ich, &ow, &och);
    uint32_t rc = ops->update_task_buffers(
        ops->user, reg_idx, task_id, in_ptr, iw, ich, out_ptr, ow, och
    );
    return (rc == 0u) ? Z8_M1_OK : Z8_M1_ERR_UPD_BUF;
}

static uint32_t kick_and_wait_reg(
    const Z8M1U384RuntimeOps *ops,
    uint32_t                  reg_idx
) {
    uint32_t rc = ops->execute_task(ops->user, reg_idx, 0u);
    if (rc != 0u) {
        return Z8_M1_ERR_EXEC_TASK;
    }
    rc = ops->wait_task(ops->user, reg_idx);
    if (rc != 0u) {
        return Z8_M1_ERR_WAIT_TASK;
    }
    return Z8_M1_OK;
}

uint32_t z8_m1_u384_init_registries(
    Z8M1U384Context          *ctx,
    const Z8M1U384RuntimeOps *ops
) {
    if (!ctx || !ops || !ops->init_registry || !ctx->bundle_base || !ctx->arena_base) {
        return Z8_M1_ERR_BAD_PARAM;
    }

    m1_mark_stage(ctx, Z8_M1_STEP_INIT_REG);

    uint32_t st = z8_m1_u384_validate_bundle(ctx->bundle_base, ctx->bundle_bytes, 0);
    if (st != Z8_M1_OK) {
        return st;
    }

    const Z8M1U384BundleHeader *hdr = (const Z8M1U384BundleHeader *)ctx->bundle_base;
    Z8M1ArenaLayout L;
    z8_m1_compute_arena_layout(hdr, &L);
    if (ctx->arena_bytes < L.peak_bytes) {
        return Z8_M1_ERR_ARENA_TOO_SMALL;
    }

    uint32_t n_regs = hdr->n_registries;
    for (uint32_t i = 0u; i < n_regs; ++i) {
        uint8_t *reg_ptr = ctx->bundle_base + hdr->regs[i].offset;
        if (ops->init_registry(ops->user, i, reg_ptr) != 0u) {
            return Z8_M1_ERR_INIT_REG;
        }
    }

    ctx->regs_initialized = 1u;
    return Z8_M1_OK;
}

uint32_t z8_m1_u384_run_inference(
    Z8M1U384Context          *ctx,
    const Z8M1U384RuntimeOps *ops,
    const uint8_t            *in_bgr_u8_chw
) {
    if (!ctx || !ops || !in_bgr_u8_chw ||
        !ops->set_registry || !ops->update_task_buffers ||
        !ops->execute_task || !ops->wait_task) {
        return Z8_M1_ERR_BAD_PARAM;
    }
    if (!ctx->regs_initialized) {
        uint32_t ist = z8_m1_u384_init_registries(ctx, ops);
        if (ist != Z8_M1_OK) {
            return ist;
        }
    }

    const Z8M1U384BundleHeader *hdr = (const Z8M1U384BundleHeader *)ctx->bundle_base;
    Z8M1ArenaLayout L;
    z8_m1_compute_arena_layout(hdr, &L);
    if (ctx->arena_bytes < L.peak_bytes) {
        return Z8_M1_ERR_ARENA_TOO_SMALL;
    }

    uint8_t *arena        = ctx->arena_base;
    uint8_t *buf_in       = arena + L.off_buf_in;
    uint8_t *buf_stem     = arena + L.off_buf_stem;
    uint8_t *buf_s2c      = arena + L.off_buf_s2c;
    uint8_t *buf_x_s3     = arena + L.off_buf_x_s3;
    uint8_t *buf_s3_c2    = arena + L.off_buf_s3_c2;
    uint8_t *buf_s3_out   = arena + L.off_buf_s3_out;
    uint8_t *buf_p4_in    = arena + L.off_buf_p4_in;
    uint8_t *buf_s4_c     = arena + L.off_buf_s4_c;
    uint8_t *buf_p4       = arena + L.off_buf_p4;
    uint8_t *buf_p5_in    = arena + L.off_buf_p5_in;
    uint8_t *buf_s5_c     = arena + L.off_buf_s5_c;
    uint8_t *buf_p5       = arena + L.off_buf_p5;
    uint8_t *buf_fpn_lat  = arena + L.off_buf_fpn_lat;
    uint8_t *buf_p3_lat   = arena + L.off_buf_p3_lat;
    uint8_t *buf_coarse   = arena + L.off_buf_coarse;
    uint8_t *buf_p4_plus  = arena + L.off_buf_p4_plus;
    uint8_t *buf_fine     = arena + L.off_buf_fine;
    uint8_t *buf_p3_out   = arena + L.off_buf_p3_out;

    /* Step 0: Zero-FP 0-LSB uint8 [3,H,W] -> int16 [3,H,W] + 1 guard row */
    m1_mark_stage(ctx, Z8_M1_STEP_PREPROC);
    z8_m1_u384_u8_to_i16_chw(
        (int16_t *)buf_in,
        in_bgr_u8_chw,
        hdr->input_lut,
        3u * L.in_h * L.in_w,
        L.in_w
    );

    uint32_t st = Z8_M1_OK;

    /* Reg 0 (6 tasks, 4 fusion groups) */
    m1_mark_stage(ctx, Z8_M1_STEP_REG0);
    uint8_t *reg0 = ctx->bundle_base + hdr->regs[0].offset;
    if (ops->set_registry(ops->user, 0u, reg0) != 0u) return Z8_M1_ERR_SET_REG;
    if ((st = patch_task_native(ops, 0u, reg0, 0u, buf_in,   buf_stem))  != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 0u, reg0, 1u, buf_stem, buf_s2c))   != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 0u, reg0, 2u, buf_stem, buf_s2c))   != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 0u, reg0, 3u, buf_s2c,  buf_x_s3))  != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 0u, reg0, 4u, buf_x_s3, buf_s3_c2)) != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 0u, reg0, 5u, buf_x_s3, buf_s3_c2)) != Z8_M1_OK) return st;
    if ((st = kick_and_wait_reg(ops, 0u)) != Z8_M1_OK) return st;

    uint32_t n_s3 = L.ch_s3 * L.h3 * L.w3;
    z8_m1_u384_bridge_add_leaky(
        (int16_t *)buf_s3_out,
        (const int16_t *)buf_x_s3,
        (const int16_t *)buf_s3_c2,
        n_s3,
        1
    );
    zero_i16(((int16_t *)buf_s3_out) + n_s3, L.w3);

    /* Reg 1 (2 tasks, 2 fusion groups) */
    m1_mark_stage(ctx, Z8_M1_STEP_REG1);
    uint8_t *reg1 = ctx->bundle_base + hdr->regs[1].offset;
    if (ops->set_registry(ops->user, 1u, reg1) != 0u) return Z8_M1_ERR_SET_REG;
    if ((st = patch_task_native(ops, 1u, reg1, 0u, buf_s3_out, buf_p4_in)) != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 1u, reg1, 1u, buf_p4_in,  buf_s4_c))  != Z8_M1_OK) return st;
    if ((st = kick_and_wait_reg(ops, 1u)) != Z8_M1_OK) return st;

    uint32_t n_p4 = L.ch_s4 * L.h4 * L.w4;
    z8_m1_u384_bridge_add_leaky(
        (int16_t *)buf_p4,
        (const int16_t *)buf_p4_in,
        (const int16_t *)buf_s4_c,
        n_p4,
        1
    );
    if (L.with_p3 || hdr->version >= Z8_BIRD_C2_VER_HD5) {
        zero_i16(((int16_t *)buf_p4) + n_p4, L.w4);
    }

    /* Reg 2 (2 tasks, 2 fusion groups) */
    m1_mark_stage(ctx, Z8_M1_STEP_REG2);
    uint8_t *reg2 = ctx->bundle_base + hdr->regs[2].offset;
    if (ops->set_registry(ops->user, 2u, reg2) != 0u) return Z8_M1_ERR_SET_REG;
    if ((st = patch_task_native(ops, 2u, reg2, 0u, buf_p4,    buf_p5_in)) != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 2u, reg2, 1u, buf_p5_in, buf_s5_c))  != Z8_M1_OK) return st;
    if ((st = kick_and_wait_reg(ops, 2u)) != Z8_M1_OK) return st;

    z8_m1_u384_bridge_add_leaky(
        (int16_t *)buf_p5,
        (const int16_t *)buf_p5_in,
        (const int16_t *)buf_s5_c,
        L.ch_s5 * L.h5 * L.w5,
        1
    );

    /* Reg 3 (3 tasks, 2 fusion groups) */
    m1_mark_stage(ctx, Z8_M1_STEP_REG3);
    uint8_t *reg3 = ctx->bundle_base + hdr->regs[3].offset;
    if (ops->set_registry(ops->user, 3u, reg3) != 0u) return Z8_M1_ERR_SET_REG;
    if ((st = patch_task_native(ops, 3u, reg3, 0u, buf_p5, buf_fpn_lat)) != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 3u, reg3, 1u, buf_p5, buf_coarse))  != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 3u, reg3, 2u, buf_p5, buf_coarse))  != Z8_M1_OK) return st;
    if ((st = kick_and_wait_reg(ops, 3u)) != Z8_M1_OK) return st;

    /* Bridge 4: P5->P4 top-down FPN merge */
    z8_m1_u384_bridge_nearest2x_add(
        (int16_t *)buf_p4_plus,
        (const int16_t *)buf_p4,
        (const int16_t *)buf_fpn_lat,
        L.ch_s4, L.h5, L.w5
    );

    /* Reg 4 (3 tasks if 5-reg; 4 tasks / 2 groups if 6-reg +P3) */
    m1_mark_stage(ctx, Z8_M1_STEP_REG4);
    uint8_t *reg4 = ctx->bundle_base + hdr->regs[4].offset;
    if (ops->set_registry(ops->user, 4u, reg4) != 0u) return Z8_M1_ERR_SET_REG;
    if ((st = patch_task_native(ops, 4u, reg4, 0u, buf_p4_plus, buf_fine)) != Z8_M1_OK) return st;
    if ((st = patch_task_native(ops, 4u, reg4, 2u, buf_p4_plus, buf_fine)) != Z8_M1_OK) return st;
    if (L.with_p3) {
        if ((st = patch_task_native(ops, 4u, reg4, 3u, buf_p4_plus, buf_p3_lat)) != Z8_M1_OK) return st;
    }
    if ((st = kick_and_wait_reg(ops, 4u)) != Z8_M1_OK) return st;

    /* Optional Bridge 5 + Reg 5 (P3 top-down FPN merge + P3 head) */
    if (L.with_p3) {
        z8_m1_u384_bridge_nearest2x_add(
            (int16_t *)buf_s3_out,
            (const int16_t *)buf_s3_out,
            (const int16_t *)buf_p3_lat,
            L.ch_s3, L.h4, L.w4
        );
        m1_mark_stage(ctx, Z8_M1_STEP_REG5);
        uint8_t *reg5 = ctx->bundle_base + hdr->regs[5].offset;
        if (ops->set_registry(ops->user, 5u, reg5) != 0u) return Z8_M1_ERR_SET_REG;
        if ((st = patch_task_native(ops, 5u, reg5, 0u, buf_s3_out, buf_p3_out)) != Z8_M1_OK) return st;
        if ((st = patch_task_native(ops, 5u, reg5, 1u, buf_s3_out, buf_p3_out)) != Z8_M1_OK) return st;
        if ((st = kick_and_wait_reg(ops, 5u)) != Z8_M1_OK) return st;
    }

    return Z8_M1_OK;
}

/* ============================================================================
 * 6. Zero-Clobber Dual Postprocess Handoff (Animal [0:30] -> Vehicle [30:56])
 * ============================================================================ */

static void dequant_i16_slice_to_f32(
    float         *dst_f32,
    const int16_t *src_i16,
    uint32_t       n_elems,
    float          scale
) {
#if Z8_XM6_VPU
    int16_t s_tcm[128] __attribute__((aligned(32)));
    float   f_tcm[128] __attribute__((aligned(32)));
    uint32_t i = 0u;
    int src_ok = ((((uintptr_t)src_i16) & 31u) == 0u);
    int dst_ok = ((((uintptr_t)dst_f32) & 31u) == 0u);

    for (; i + 128u <= n_elems; i += 128u) {
        if (src_ok) {
            const short16 *sv = (const short16 *)(src_i16 + i);
            short16       *tv = (short16 *)s_tcm;
            for (uint32_t v = 0u; v < 8u; ++v) tv[v] = sv[v];
        } else {
            copy_bytes((uint8_t *)s_tcm, (const uint8_t *)(src_i16 + i), 256u);
        }
        for (uint32_t k = 0u; k < 128u; ++k) {
            f_tcm[k] = (float)s_tcm[k] * scale;
        }
        if (dst_ok) {
            const uchar32 *tv = (const uchar32 *)f_tcm;
            uchar32       *dv = (uchar32 *)(dst_f32 + i);
            for (uint32_t v = 0u; v < 16u; ++v) dv[v] = tv[v];
        } else {
            copy_bytes((uint8_t *)(dst_f32 + i), (const uint8_t *)f_tcm, 512u);
        }
    }
    for (; i < n_elems; ++i) {
        dst_f32[i] = (float)src_i16[i] * scale;
    }
#else
    for (uint32_t i = 0u; i < n_elems; ++i) {
        dst_f32[i] = (float)src_i16[i] * scale;
    }
#endif
}

uint32_t z8_m1_u384_run_dual_postprocess(
    const Z8M1U384Context    *ctx,
    const Z8M1U384RuntimeOps *ops,
    Z8M1U384DualResult       *out_result
) {
    if (!ctx || !ops || !out_result ||
        !ctx->bundle_base || !ctx->arena_base ||
        !ctx->g_private_base || !ctx->fw_app_workbuf ||
        !ops->animal_postprocess || !ops->vehicle_postprocess) {
        return Z8_M1_ERR_BAD_PARAM;
    }

    m1_mark_stage(ctx, Z8_M1_STEP_POSTPROC);

    const Z8M1U384BundleHeader *hdr = (const Z8M1U384BundleHeader *)ctx->bundle_base;
    /* BIRD_C2.BIN ('BC2U' v1..v6) & Auto HD ('M1U3' v5/v6): raw int16 heads decoded on ARM64! */
    if (hdr->magic == Z8_BIRD_C2_MAGIC || hdr->version >= Z8_BIRD_C2_VER_HD5) {
        out_result->ani_det_count = 0u;
        out_result->veh_det_count = 0u;
        return Z8_M1_OK;
    }

    const float fine_scale   = hdr->fine_out_scale;
    const float coarse_scale = hdr->coarse_out_scale;
    const int16_t *fine_56   = (const int16_t *)(ctx->arena_base + Z8_M1_OFF_BUF_FINE56);
    const int16_t *coarse_56 = (const int16_t *)(ctx->arena_base + Z8_M1_OFF_BUF_COARSE56);

    const uint32_t fine_plane   = Z8_M1_FINE_H * Z8_M1_FINE_W;
    const uint32_t coarse_plane = Z8_M1_COARSE_H * Z8_M1_COARSE_W;

    uint8_t *workbuf = ctx->fw_app_workbuf;

    /* Pass 1: Animal [0:30] -> g_pPrivate + 0x376C00 / +0x382000 */
    float *ani_fine_f32   = (float *)(ctx->g_private_base + Z8_ELF2_GPRIVATE_ANI_FINE_OFF);
    float *ani_coarse_f32 = (float *)(ctx->g_private_base + Z8_ELF2_GPRIVATE_ANI_CRS_OFF);

    dequant_i16_slice_to_f32(ani_fine_f32,   fine_56,   Z8_M1_ANI_C * fine_plane,   fine_scale);
    dequant_i16_slice_to_f32(ani_coarse_f32, coarse_56, Z8_M1_ANI_C * coarse_plane, coarse_scale);

    wr_u16_le(workbuf + Z8_WORKBUF_ANI_TMP_CNT_OFF, 0u);
    wr_u16_le(workbuf + Z8_WORKBUF_ANI_OUT_CNT_OFF, 0u);
    wr_outmap_slot(workbuf, Z8_WORKBUF_ANI_POUTMAP0_OFF, ctx->g_private_base, ani_fine_f32);
    wr_outmap_slot(workbuf, Z8_WORKBUF_ANI_POUTMAP1_OFF, ctx->g_private_base, ani_coarse_f32);

    ops->animal_postprocess(ops->user, workbuf);

    uint16_t ani_cnt = rd_u16_le(workbuf + Z8_WORKBUF_ANI_OUT_CNT_OFF);
    if (ani_cnt > Z8_M1_MAX_OUTBOXES) ani_cnt = Z8_M1_MAX_OUTBOXES;
    out_result->ani_det_count = ani_cnt;
    copy_bytes(
        (uint8_t *)out_result->ani_boxes,
        workbuf + Z8_WORKBUF_ANI_OUTBOX_OFF,
        (uint32_t)sizeof(out_result->ani_boxes)
    );

    /* Pass 2: Vehicle [30:56] -> g_pPrivate + 0x376C00 / +0x380800 */
    float *veh_fine_f32   = (float *)(ctx->g_private_base + Z8_ELF2_GPRIVATE_VEH_FINE_OFF);
    float *veh_coarse_f32 = (float *)(ctx->g_private_base + Z8_ELF2_GPRIVATE_VEH_CRS_OFF);

    dequant_i16_slice_to_f32(
        veh_fine_f32,
        fine_56 + Z8_M1_ANI_C * fine_plane,
        Z8_M1_VEH_C * fine_plane,
        fine_scale
    );
    dequant_i16_slice_to_f32(
        veh_coarse_f32,
        coarse_56 + Z8_M1_ANI_C * coarse_plane,
        Z8_M1_VEH_C * coarse_plane,
        coarse_scale
    );

    wr_u16_le(workbuf + Z8_WORKBUF_VEH_TMP_CNT_OFF, 0u);
    wr_u16_le(workbuf + Z8_WORKBUF_VEH_OUT_CNT_OFF, 0u);
    wr_outmap_slot(workbuf, Z8_WORKBUF_VEH_POUTMAP0_OFF, ctx->g_private_base, veh_fine_f32);
    wr_outmap_slot(workbuf, Z8_WORKBUF_VEH_POUTMAP1_OFF, ctx->g_private_base, veh_coarse_f32);

    ops->vehicle_postprocess(ops->user, workbuf);

    uint16_t veh_cnt = rd_u16_le(workbuf + Z8_WORKBUF_VEH_OUT_CNT_OFF);
    if (veh_cnt > Z8_M1_MAX_OUTBOXES) veh_cnt = Z8_M1_MAX_OUTBOXES;
    out_result->veh_det_count = veh_cnt;
    copy_bytes(
        (uint8_t *)out_result->veh_boxes,
        workbuf + Z8_WORKBUF_VEH_OUTBOX_OFF,
        (uint32_t)sizeof(out_result->veh_boxes)
    );

    return Z8_M1_OK;
}

uint32_t z8_m1_u384_run_mode_b_frame(
    Z8M1U384Context          *ctx,
    const Z8M1U384RuntimeOps *ops,
    const uint8_t            *in_bgr_u8_chw,
    Z8M1U384DualResult       *out_result
) {
    uint32_t st = z8_m1_u384_run_inference(ctx, ops, in_bgr_u8_chw);
    if (st != Z8_M1_OK) {
        return st;
    }
    return z8_m1_u384_run_dual_postprocess(ctx, ops, out_result);
}
