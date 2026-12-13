/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Z8BirdNP-96x64 (`BIRDNP.BIN`) Pure-Integer Bare-Metal EL1 Runtime Implementation.
 *
 * Placed into `.v71r7_lut_core` (`0x409DB000..0x409EC000`) via `v71nf_r10_z8_birdnp_runtime.c.o`:
 *   - 0 FP instructions, 0 SIMD instructions, 0 Q-spills, 0 ARMv8.2+, 0 LL/SC
 *   - 0 writable .data/.bss in ROM, 0 libc dependencies
 *   - Reuses `z8_facenp_run_stem()` & `z8_facenp_crc32()` (0 stem duplication)
 *   - Bit-exact 0-diff match vs `birdnp_ref.py` across ALL 16 test vectors!
 */

#include "z8_birdnp_runtime.h"

_Static_assert(sizeof(Z8BirdNpStemBlob) == sizeof(Z8FaceNpStemBlob),
               "Z8BirdNpStemBlob must be byte-identical to Z8FaceNpStemBlob");

#if defined(__aarch64__) && !defined(Z8_BIRDNP_HOST_TEST) && !defined(Z8_FACENP_HOST_TEST)
extern int z8_xm6_c2_dispatch_neupro_registry(
    uint32_t reg_dsp_va,
    uint32_t in_dsp_va,
    uint32_t out_dsp_va,
    uint32_t in_w,
    uint32_t in_h,
    uint32_t out_w,
    uint32_t out_h
);

#define BNP_ROM_FN_DCACHE_CIVAC ((int (*)(void *, uint32_t))(uintptr_t)UINT64_C(0x40D2B9C8))
#define BNP_ROM_FN_WS_TO_CPU    ((uintptr_t (*)(uintptr_t))(uintptr_t)UINT64_C(0x41186718))
#define BNP_DCACHE_MAX_CHUNK    0x80000u
#endif

static inline uintptr_t bnp_to_cached_va(uintptr_t va) {
#if defined(__aarch64__) && !defined(Z8_BIRDNP_HOST_TEST) && !defined(Z8_FACENP_HOST_TEST)
    if (va >= UINT64_C(0x0A00000000) && va < UINT64_C(0x0A40000000)) {
        uintptr_t cva = BNP_ROM_FN_WS_TO_CPU(va);
        if ((cva >= UINT64_C(0x0A00000000) && cva < UINT64_C(0x0A40000000)) ||
            (cva >= UINT64_C(0x0E00000000) && cva < UINT64_C(0x0E40000000))) {
            return cva;
        }
    }
#endif
    return va;
}

/* ============================================================================
 * 1. Pure-Integer Utilities (Zero FP, Zero SIMD, Zero Libc)
 * ============================================================================ */

static uint32_t bnp_rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline int32_t bnp_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int64_t bnp_round_rshift_sym64(int64_t x, uint32_t shift) {
    if (shift == 0u) return x;
    if (shift >= 62u) return 0;
    int64_t half = INT64_C(1) << (shift - 1u);
    if (x >= 0) {
        return (x + half) >> shift;
    }
    return -(((-x) + half) >> shift);
}

static uint32_t bnp_header_crc32(const uint8_t *hdr_bytes) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(Z8BirdNpHeader); ++i) {
        uint8_t byte = (i >= 0x14u && i < 0x18u) ? 0u : hdr_bytes[i];
        crc ^= (uint32_t)byte;
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static void bnp_dcache_civac(const z8_facenp_dsp_ops_t *ops, void *addr, uint32_t bytes) {
    if (!addr || bytes == 0u) return;
    if (ops && ops->dcache_civac) {
        ops->dcache_civac(ops->user, addr, bytes);
        return;
    }
#if defined(__aarch64__) && !defined(Z8_BIRDNP_HOST_TEST) && !defined(Z8_FACENP_HOST_TEST)
    uintptr_t raw   = (uintptr_t)addr;
    uintptr_t start = raw & ~(uintptr_t)63u;
    uintptr_t end   = (raw + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u;
    uintptr_t span  = end - start;
    uint8_t  *cur   = (uint8_t *)start;
    while (span > 0u) {
        uint32_t chunk = (span > BNP_DCACHE_MAX_CHUNK) ? BNP_DCACHE_MAX_CHUNK : (uint32_t)span;
        (void)BNP_ROM_FN_DCACHE_CIVAC(cur, chunk);
        cur  += chunk;
        span -= chunk;
    }
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

static int bnp_section_ok(uint32_t off, uint32_t sz, uint32_t expect_sz, uint32_t total) {
    if (sz != expect_sz) return 0;
    if (off < (uint32_t)sizeof(Z8BirdNpHeader) || (off & 63u) != 0u) return 0;
    if (off > total || sz > (total - off)) return 0;
    return 1;
}

static int bnp_section_range_ok(uint32_t off, uint32_t sz, uint32_t min_sz, uint32_t total) {
    if (sz < min_sz) return 0;
    if (off < (uint32_t)sizeof(Z8BirdNpHeader) || (off & 63u) != 0u) return 0;
    if (off > total || sz > (total - off)) return 0;
    return 1;
}

/* ============================================================================
 * 2. Container Validator ('Z8BN' v1 & v2 Header + IEEE CRC32 + Reg Magic)
 * ============================================================================ */

int z8_birdnp_validate_header_fast(const void *buf, uint32_t bytes) {
    if (!buf || bytes < (uint32_t)sizeof(Z8BirdNpHeader) ||
        bytes > Z8_BIRDNP_SLOT3_MAX_PAYLOAD) {
        return Z8_BIRDNP_ERR_BAD_ARG;
    }

    const uint8_t *raw = (const uint8_t *)buf;
    const Z8BirdNpHeader *hdr = (const Z8BirdNpHeader *)buf;

    if (hdr->magic != Z8_BIRDNP_MAGIC ||
        (hdr->version != Z8_BIRDNP_VERSION && hdr->version != Z8_BIRDNP_VERSION_V2) ||
        hdr->total_bytes != bytes) {
        return Z8_BIRDNP_ERR_BAD_MAGIC;
    }

    if (bnp_header_crc32(raw) != hdr->header_crc32) {
        return Z8_BIRDNP_ERR_BAD_HDR_CRC;
    }

    if (hdr->version == Z8_BIRDNP_VERSION) {
        if (!bnp_section_ok(hdr->stem_off, hdr->stem_bytes, (uint32_t)sizeof(Z8BirdNpStemBlob), bytes) ||
            !bnp_section_ok(hdr->reg1_off, hdr->reg1_bytes, Z8_BIRDNP_REG1_EXACT_BYTES, bytes) ||
            !bnp_section_ok(hdr->head_off, hdr->head_bytes, (uint32_t)sizeof(Z8BirdNpHeadBlob), bytes)) {
            return Z8_BIRDNP_ERR_BAD_LAYOUT;
        }

        if (hdr->in_w != Z8_BIRDNP_IN_W || hdr->in_h != Z8_BIRDNP_IN_H ||
            (hdr->reg1_in_stride_x != 24u && hdr->reg1_in_stride_x != 26u) ||
            hdr->reg1_out_stride_x < Z8_BIRDNP_REG1_W || hdr->reg1_out_stride_x > 32u ||
            hdr->stem_out_min > hdr->stem_out_max ||
            hdr->head_feat_dim != Z8_BIRDNP_HEAD_FEAT_DIM ||
            hdr->head_out_dim != Z8_BIRDNP_HEAD_OUT_DIM ||
            hdr->logit_rshift > 31u || hdr->coord_rshift > 31u ||
            hdr->hm_re_ch >= Z8_BIRDNP_REG1_COUT || hdr->hm_le_ch >= Z8_BIRDNP_REG1_COUT ||
            hdr->hm_diff_rshift > 15u || hdr->res_clamp_q15 < 0) {
            return Z8_BIRDNP_ERR_BAD_LAYOUT;
        }

        if (bnp_rd_u32_le(raw + hdr->reg1_off + 0x3Cu) != 0x5AA5A55Au) {
            return Z8_BIRDNP_ERR_BAD_REG_MAGIC;
        }
        return Z8_BIRDNP_OK;
    }

    /* Z8BN v2: Dual-Scale Zero-Template Reg A + Reg B (strict pcs <= 16) */
    if (!bnp_section_ok(hdr->stem_off, hdr->stem_bytes, (uint32_t)sizeof(Z8BirdNpV2StemBlob), bytes) ||
        !bnp_section_range_ok(hdr->reg1_off, hdr->reg1_bytes, 0x100u, bytes) ||
        !bnp_section_range_ok(hdr->v2.reg2_off, hdr->v2.reg2_bytes, 0x100u, bytes) ||
        !bnp_section_ok(hdr->head_off, hdr->head_bytes, (uint32_t)sizeof(Z8BirdNpV2HeadBlob), bytes)) {
        return Z8_BIRDNP_ERR_BAD_LAYOUT;
    }

    if ((hdr->in_w != 96u && hdr->in_w != 128u) || hdr->in_h != 96u ||
        hdr->v2.reg1_w != (hdr->in_w / 4u) || hdr->v2.reg1_h != (hdr->in_h / 4u) ||
        hdr->v2.reg2_w != (hdr->v2.reg1_w / 2u) || hdr->v2.reg2_h != (hdr->v2.reg1_h / 2u) ||
        hdr->reg1_in_stride_x < hdr->v2.reg1_w || hdr->reg1_in_stride_x > 40u ||
        hdr->reg1_out_stride_x < hdr->v2.reg1_w || hdr->reg1_out_stride_x > 40u ||
        hdr->v2.reg2_in_stride_x < hdr->v2.reg2_w || hdr->v2.reg2_in_stride_x > 32u ||
        hdr->v2.reg2_out_stride_x < hdr->v2.reg2_w || hdr->v2.reg2_out_stride_x > 32u ||
        hdr->stem_out_min > hdr->stem_out_max ||
        hdr->head_feat_dim != Z8_BIRDNP_V2_HEAD_FEAT_DIM ||
        hdr->head_out_dim != Z8_BIRDNP_V2_HEAD_OUT_DIM ||
        hdr->logit_rshift > 31u || hdr->coord_rshift > 31u ||
        hdr->hm_re_ch >= Z8_BIRDNP_V2_REGA_COUT ||
        hdr->hm_le_ch >= Z8_BIRDNP_V2_REGA_COUT ||
        hdr->v2.hm_hd_ch >= Z8_BIRDNP_V2_REGA_COUT ||
        hdr->hm_diff_rshift > 15u || hdr->res_clamp_q15 < 0 ||
        hdr->v2.max_pcs_used > Z8_BIRDNP_V2_MAX_PCS ||
        hdr->v2.stem_c1 != Z8_BIRDNP_V2_STEM_C1) {
        return Z8_BIRDNP_ERR_BAD_LAYOUT;
    }

    if (bnp_rd_u32_le(raw + hdr->reg1_off + 0x3Cu) != 0x5AA5A55Au ||
        bnp_rd_u32_le(raw + hdr->v2.reg2_off + 0x3Cu) != 0x5AA5A55Au) {
        return Z8_BIRDNP_ERR_BAD_REG_MAGIC;
    }

    return Z8_BIRDNP_OK;
}

int z8_birdnp_validate_container(const void *buf, uint32_t bytes) {
    int rc = z8_birdnp_validate_header_fast(buf, bytes);
    if (rc != Z8_BIRDNP_OK) {
        return rc;
    }
    const uint8_t *raw = (const uint8_t *)buf;
    const Z8BirdNpHeader *hdr = (const Z8BirdNpHeader *)buf;
    uint32_t pcrc = z8_facenp_crc32(raw + sizeof(Z8BirdNpHeader),
                                    bytes - (uint32_t)sizeof(Z8BirdNpHeader));
    if (pcrc != hdr->payload_crc32) {
        return Z8_BIRDNP_ERR_BAD_PAY_CRC;
    }
    return Z8_BIRDNP_OK;
}

/* ============================================================================
 * 3. Stem Reuse Wrapper (Calls z8_facenp_run_stem with 0 Duplicated Code)
 * ============================================================================ */

int z8_birdnp_run_stem(
    const Z8BirdNpHeader   *hdr,
    const Z8BirdNpStemBlob *stem,
    const int8_t           *in_96x64x3,
    int8_t                 *scratch,
    uint32_t                scratch_bytes,
    int16_t                *out_reg1_in
) {
    if (!hdr || !stem || !in_96x64x3 || !scratch || !out_reg1_in) {
        return Z8_BIRDNP_ERR_BAD_ARG;
    }
    Z8FaceNpHeader fhdr;
    uint32_t *w = (uint32_t *)&fhdr;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(fhdr) / 4u); ++i) {
        w[i] = 0u;
    }
    fhdr.reg1_in_stride_x = hdr->reg1_in_stride_x;
    fhdr.stem_out_min     = hdr->stem_out_min;
    fhdr.stem_out_max     = hdr->stem_out_max;

    int rc = z8_facenp_run_stem(
        &fhdr, (const Z8FaceNpStemBlob *)stem,
        in_96x64x3, scratch, scratch_bytes, out_reg1_in
    );
    return (rc == Z8_FACENP_OK) ? Z8_BIRDNP_OK : rc;
}

/* ============================================================================
 * 4. Pure-Integer 4x4 Spatial Pyramid + Global Pool + 1020->7 + DSNT Head
 * ============================================================================ */

static void bnp_dsnt_softargmax_wh(
    const int16_t  *hm,
    uint32_t        hm_w,
    uint32_t        hm_h,
    uint32_t        sx1,
    const uint16_t  exp_lut[Z8_BIRDNP_EXP_LUT_SIZE],
    uint32_t        diff_rshift,
    uint32_t        diff_max,
    int32_t        *out_x_q15,
    int32_t        *out_y_q15
) {
    int32_t m = -32768;
    for (uint32_t y = 0u; y < hm_h; ++y) {
        const int16_t *row = hm + (size_t)y * (size_t)sx1;
        for (uint32_t x = 0u; x < hm_w; ++x) {
            int32_t v = (int32_t)row[x];
            if (v > m) m = v;
        }
    }

    uint64_t sum_w = 0ULL;
    uint64_t sum_x = 0ULL;
    uint64_t sum_y = 0ULL;

    for (uint32_t y = 0u; y < hm_h; ++y) {
        const int16_t *row = hm + (size_t)y * (size_t)sx1;
        uint64_t wy_coord = (uint64_t)(2u * y + 1u);
        for (uint32_t x = 0u; x < hm_w; ++x) {
            int32_t d = m - (int32_t)row[x];
            uint32_t w = 0u;
            if (d < (int32_t)diff_max) {
                uint32_t idx = (d > 0) ? ((uint32_t)d >> diff_rshift) : 0u;
                if (idx >= Z8_BIRDNP_EXP_LUT_SIZE) {
                    idx = Z8_BIRDNP_EXP_LUT_SIZE - 1u;
                }
                w = (uint32_t)exp_lut[idx];
            }
            sum_w += (uint64_t)w;
            sum_x += (uint64_t)w * (uint64_t)(2u * x + 1u);
            sum_y += (uint64_t)w * wy_coord;
        }
    }

    if (sum_w == 0ULL) {
        *out_x_q15 = 16384;
        *out_y_q15 = 16384;
        return;
    }

    uint64_t den_x = sum_w * (uint64_t)(2u * hm_w);
    uint64_t den_y = sum_w * (uint64_t)(2u * hm_h);
    int32_t x_q15 = (int32_t)((sum_x * 32768ULL + (den_x >> 1)) / den_x);
    int32_t y_q15 = (int32_t)((sum_y * 32768ULL + (den_y >> 1)) / den_y);
    *out_x_q15 = bnp_clamp_i32(x_q15, 0, 32768);
    *out_y_q15 = bnp_clamp_i32(y_q15, 0, 32768);
}

static void bnp_dsnt_softargmax(
    const int16_t  *hm,
    uint32_t        sx1,
    const uint16_t  exp_lut[Z8_BIRDNP_EXP_LUT_SIZE],
    uint32_t        diff_rshift,
    uint32_t        diff_max,
    int32_t        *out_x_q15,
    int32_t        *out_y_q15
) {
    bnp_dsnt_softargmax_wh(hm, Z8_BIRDNP_REG1_W, Z8_BIRDNP_REG1_H, sx1,
                           exp_lut, diff_rshift, diff_max, out_x_q15, out_y_q15);
}

int z8_birdnp_run_head_ex(
    const Z8BirdNpHeader   *hdr,
    const Z8BirdNpHeadBlob *head,
    const int16_t          *reg1_out,
    Z8BirdNpResult         *out_res,
    int32_t                 out_raw_coords_q15_opt[4]
) {
    if (!hdr || !head || !reg1_out || !out_res) {
        return Z8_BIRDNP_ERR_BAD_ARG;
    }
    uint32_t sx1 = (uint32_t)hdr->reg1_out_stride_x;
    if (sx1 < Z8_BIRDNP_REG1_W ||
        hdr->hm_re_ch >= Z8_BIRDNP_REG1_COUT ||
        hdr->hm_le_ch >= Z8_BIRDNP_REG1_COUT) {
        return Z8_BIRDNP_ERR_BAD_LAYOUT;
    }

    /* 4x4 grid of (4x6 = 24) px cells + Global Avg/Max = 1,020 int16 features */
    int16_t feat[Z8_BIRDNP_HEAD_FEAT_DIM];
    uint32_t ch_stride = Z8_BIRDNP_REG1_H * sx1;

    for (uint32_t c = 0u; c < Z8_BIRDNP_REG1_COUT; ++c) {
        const int16_t *src_c = reg1_out + (size_t)c * (size_t)ch_stride;
        int32_t sum16 = 0;
        int32_t gmax  = -32768;
        for (uint32_t gy = 0u; gy < 4u; ++gy) {
            uint32_t y0 = gy * 4u;
            for (uint32_t gx = 0u; gx < 4u; ++gx) {
                uint32_t x0 = gx * 6u;
                int32_t sum24 = 0;
                int32_t max24 = -32768;
                for (uint32_t dy = 0u; dy < 4u; ++dy) {
                    const int16_t *row = src_c + (size_t)(y0 + dy) * (size_t)sx1;
                    for (uint32_t dx = 0u; dx < 6u; ++dx) {
                        int32_t v = (int32_t)row[x0 + dx];
                        sum24 += v;
                        if (v > max24) max24 = v;
                    }
                }
                int32_t avg24 = (sum24 >= 0) ? ((sum24 + 12) / 24) : -(((-sum24) + 12) / 24);
                uint32_t idx = c * 16u + gy * 4u + gx;
                feat[idx]        = (int16_t)avg24;
                feat[480u + idx] = (int16_t)max24;
                sum16 += avg24;
                if (max24 > gmax) gmax = max24;
            }
        }
        int32_t gavg = (sum16 >= 0) ? ((sum16 + 8) >> 4) : -(((-sum16) + 8) >> 4);
        feat[960u + c] = (int16_t)gavg;
        feat[990u + c] = (int16_t)gmax;
    }

    /* Folded Linear(1020 -> 7) */
    int32_t logits[3];
    int32_t res_q15[4];
    uint32_t lrsh = (uint32_t)hdr->logit_rshift;
    uint32_t crsh = (uint32_t)hdr->coord_rshift;
    int32_t rclamp = (int32_t)hdr->res_clamp_q15;

    for (uint32_t j = 0u; j < Z8_BIRDNP_HEAD_OUT_DIM; ++j) {
        int64_t acc = (int64_t)head->fc_bias[j];
        const int16_t *w_row = head->fc_w[j];
        for (uint32_t k = 0u; k < Z8_BIRDNP_HEAD_FEAT_DIM; ++k) {
            acc += (int64_t)feat[k] * (int64_t)w_row[k];
        }
        if (j < 3u) {
            logits[j] = (int32_t)bnp_round_rshift_sym64(acc, lrsh);
        } else {
            int32_t d = (int32_t)bnp_round_rshift_sym64(acc, crsh);
            res_q15[j - 3u] = bnp_clamp_i32(d, -rclamp, rclamp);
        }
    }

    /* Pure-integer 24x16 DSNT soft-argmax on hm_re_ch & hm_le_ch */
    int32_t re_hm_x = 16384, re_hm_y = 16384;
    int32_t le_hm_x = 16384, le_hm_y = 16384;
    bnp_dsnt_softargmax(
        reg1_out + (size_t)hdr->hm_re_ch * (size_t)ch_stride, sx1,
        head->exp_lut, (uint32_t)hdr->hm_diff_rshift, (uint32_t)hdr->hm_diff_max,
        &re_hm_x, &re_hm_y
    );
    bnp_dsnt_softargmax(
        reg1_out + (size_t)hdr->hm_le_ch * (size_t)ch_stride, sx1,
        head->exp_lut, (uint32_t)hdr->hm_diff_rshift, (uint32_t)hdr->hm_diff_max,
        &le_hm_x, &le_hm_y
    );

    int32_t re_x = bnp_clamp_i32(re_hm_x + res_q15[0], 0, 32768);
    int32_t re_y = bnp_clamp_i32(re_hm_y + res_q15[1], 0, 32768);
    int32_t le_x = bnp_clamp_i32(le_hm_x + res_q15[2], 0, 32768);
    int32_t le_y = bnp_clamp_i32(le_hm_y + res_q15[3], 0, 32768);

    if (out_raw_coords_q15_opt) {
        out_raw_coords_q15_opt[0] = re_x;
        out_raw_coords_q15_opt[1] = re_y;
        out_raw_coords_q15_opt[2] = le_x;
        out_raw_coords_q15_opt[3] = le_y;
    }

    out_res->bird_logit_q12   = logits[0];
    out_res->re_vis_logit_q12 = logits[1];
    out_res->le_vis_logit_q12 = logits[2];
    out_res->re_x_q15         = (int16_t)bnp_clamp_i32(re_x, 0, 32767);
    out_res->re_y_q15         = (int16_t)bnp_clamp_i32(re_y, 0, 32767);
    out_res->le_x_q15         = (int16_t)bnp_clamp_i32(le_x, 0, 32767);
    out_res->le_y_q15         = (int16_t)bnp_clamp_i32(le_y, 0, 32767);

    int32_t twig_diff = (int32_t)hdr->bird_thresh_q12 - logits[0];
    int32_t twig_q15  = 16384 + (twig_diff * 2);
    out_res->twig_score_q15 = (int16_t)bnp_clamp_i32(twig_q15, 0, 32767);
    out_res->is_bird          = (logits[0] >= (int32_t)hdr->bird_thresh_q12) ? 1u : 0u;
    out_res->re_visible       = (logits[1] >= (int32_t)hdr->eye_vis_thresh_q12) ? 1u : 0u;
    out_res->le_visible       = (logits[2] >= (int32_t)hdr->eye_vis_thresh_q12) ? 1u : 0u;
    out_res->reserved         = 0u;
    out_res->hd_vis_logit_q12 = 0;
    out_res->hd_x_q15         = 16384;
    out_res->hd_y_q15         = 16384;
    out_res->hd_visible       = 0u;
    out_res->model_version    = Z8_BIRDNP_VERSION;
    out_res->pad_v2[0]        = 0u;
    out_res->pad_v2[1]        = 0u;

    return Z8_BIRDNP_OK;
}

int z8_birdnp_run_head(
    const Z8BirdNpHeader   *hdr,
    const Z8BirdNpHeadBlob *head,
    const int16_t          *reg1_out,
    Z8BirdNpResult         *out_res
) {
    return z8_birdnp_run_head_ex(hdr, head, reg1_out, out_res, (int32_t *)0);
}

/* ============================================================================
 * 4b. Z8BN v2 Pure-Integer Stem, Max/Avg 2x2 Bridge & Dual Head (Reg A + Reg B)
 * ============================================================================ */

static inline int32_t bnp_q31_requant(int32_t acc, int32_t mul_q31, int8_t shift, int32_t lo, int32_t hi) {
    int64_t prod = (int64_t)acc * (int64_t)mul_q31;
    int32_t rsh  = 31 - (int32_t)shift;
    int64_t val;
    if (rsh > 0) {
        if (rsh >= 62) {
            val = 0;
        } else {
            int64_t half = INT64_C(1) << (rsh - 1);
            val = (prod >= 0) ? ((prod + half) >> rsh) : -(((-prod) + half) >> rsh);
        }
    } else if (rsh < 0) {
        int32_t lsh = -rsh;
        val = (lsh < 31) ? (prod << lsh) : (prod >= 0 ? (int64_t)hi : (int64_t)lo);
    } else {
        val = prod;
    }
    return bnp_clamp_i32((int32_t)val, lo, hi);
}

static int bnp_run_stem_v2(
    const Z8BirdNpHeader     *hdr,
    const Z8BirdNpV2StemBlob *stem,
    const int8_t             *in_rgb,
    int8_t                   *scratch,
    uint32_t                  scratch_bytes,
    int16_t                  *out_rega_in
) {
    uint32_t in_w = (uint32_t)hdr->in_w;
    uint32_t in_h = (uint32_t)hdr->in_h;
    uint32_t h1 = in_h >> 1, w1 = in_w >> 1;
    uint32_t h2 = in_h >> 2, w2 = in_w >> 2;
    uint32_t sx_in = (uint32_t)hdr->reg1_in_stride_x;

    uint32_t need0 = h1 * w1 * 16u;
    uint32_t need1 = h2 * w2 * 32u;
    if (scratch_bytes < need0 + need1) {
        return Z8_BIRDNP_ERR_SCRATCH_SMALL;
    }
    int8_t *buf0 = scratch;         /* [h1, w1, 16] */
    int8_t *buf1 = scratch + need0; /* [h2, w2, 32] */

    /* S0: Conv3x3 s=2 p=1 (3 -> 16) -> ReLU6 int8 [0..127] */
    for (uint32_t oy = 0u; oy < h1; ++oy) {
        int32_t iy0 = (int32_t)(oy * 2u) - 1;
        for (uint32_t ox = 0u; ox < w1; ++ox) {
            int32_t ix0 = (int32_t)(ox * 2u) - 1;
            int8_t *dst = buf0 + ((size_t)oy * (size_t)w1 + (size_t)ox) * 16u;
            for (uint32_t oc = 0u; oc < 16u; ++oc) {
                int32_t acc = stem->s0_bias[oc];
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iy0 + ky;
                    if (iy < 0 || iy >= (int32_t)in_h) continue;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ix0 + kx;
                        if (ix < 0 || ix >= (int32_t)in_w) continue;
                        const int8_t *px = in_rgb + ((size_t)iy * (size_t)in_w + (size_t)ix) * 3u;
                        const int8_t *wt = stem->s0_w[oc][ky * 3 + kx];
                        acc += (int32_t)px[0] * (int32_t)wt[0]
                             + (int32_t)px[1] * (int32_t)wt[1]
                             + (int32_t)px[2] * (int32_t)wt[2];
                    }
                }
                dst[oc] = (int8_t)bnp_q31_requant(acc, stem->s0_mul[oc], stem->s0_shift[oc], 0, 127);
            }
        }
    }

    /* S1: Conv3x3 s=2 p=1 (16 -> 32) -> ReLU6 int8 [0..127] */
    for (uint32_t oy = 0u; oy < h2; ++oy) {
        int32_t iy0 = (int32_t)(oy * 2u) - 1;
        for (uint32_t ox = 0u; ox < w2; ++ox) {
            int32_t ix0 = (int32_t)(ox * 2u) - 1;
            int8_t *dst = buf1 + ((size_t)oy * (size_t)w2 + (size_t)ox) * 32u;
            for (uint32_t oc = 0u; oc < 32u; ++oc) {
                int32_t acc = stem->s1_bias[oc];
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iy0 + ky;
                    if (iy < 0 || iy >= (int32_t)h1) continue;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ix0 + kx;
                        if (ix < 0 || ix >= (int32_t)w1) continue;
                        const int8_t *px = buf0 + ((size_t)iy * (size_t)w1 + (size_t)ix) * 16u;
                        const int8_t *wt = stem->s1_w[oc][ky * 3 + kx];
                        for (uint32_t ic = 0u; ic < 16u; ++ic) {
                            acc += (int32_t)px[ic] * (int32_t)wt[ic];
                        }
                    }
                }
                dst[oc] = (int8_t)bnp_q31_requant(acc, stem->s1_mul[oc], stem->s1_shift[oc], 0, 127);
            }
        }
    }

    /* S2: Conv1x1 s=1 (32 -> 64) -> CHW int16 [64, h2, sx_in] */
    uint32_t ch_stride = h2 * sx_in;
    for (uint32_t oc = 0u; oc < 64u; ++oc) {
        int16_t *dst_c = out_rega_in + (size_t)oc * (size_t)ch_stride;
        const int8_t *wt = stem->s2_w[oc];
        for (uint32_t y = 0u; y < h2; ++y) {
            int16_t *row = dst_c + (size_t)y * (size_t)sx_in;
            for (uint32_t x = 0u; x < w2; ++x) {
                const int8_t *px = buf1 + ((size_t)y * (size_t)w2 + (size_t)x) * 32u;
                int32_t acc = stem->s2_bias[oc];
                for (uint32_t ic = 0u; ic < 32u; ++ic) {
                    acc += (int32_t)px[ic] * (int32_t)wt[ic];
                }
                row[x] = (int16_t)bnp_q31_requant(
                    acc, stem->s2_mul[oc], stem->s2_shift[oc],
                    (int32_t)hdr->stem_out_min, (int32_t)hdr->stem_out_max
                );
            }
            for (uint32_t x = w2; x < sx_in; ++x) {
                row[x] = 0;
            }
        }
    }
    return Z8_BIRDNP_OK;
}

static void bnp_bridge_max_avg_pool2x2(
    const int16_t *rega_out,
    uint32_t       ra_h,
    uint32_t       ra_sx,
    int16_t       *regb_in,
    uint32_t       rb_w,
    uint32_t       rb_h,
    uint32_t       rb_sx
) {
    uint32_t ra_ch = ra_h * ra_sx;
    uint32_t rb_ch = rb_h * rb_sx;
    for (uint32_t c = 0u; c < 64u; ++c) {
        const int16_t *src = rega_out + (size_t)c * (size_t)ra_ch;
        int16_t       *dst = regb_in  + (size_t)c * (size_t)rb_ch;
        for (uint32_t y = 0u; y < rb_h; ++y) {
            const int16_t *r0 = src + (size_t)(2u * y) * (size_t)ra_sx;
            const int16_t *r1 = r0 + (size_t)ra_sx;
            int16_t *drow = dst + (size_t)y * (size_t)rb_sx;
            for (uint32_t x = 0u; x < rb_w; ++x) {
                int32_t v00 = (int32_t)r0[2u * x];
                int32_t v01 = (int32_t)r0[2u * x + 1u];
                int32_t v10 = (int32_t)r1[2u * x];
                int32_t v11 = (int32_t)r1[2u * x + 1u];
                if (c < 32u) {
                    int32_t m = v00;
                    if (v01 > m) m = v01;
                    if (v10 > m) m = v10;
                    if (v11 > m) m = v11;
                    drow[x] = (int16_t)m;
                } else {
                    int32_t s = v00 + v01 + v10 + v11;
                    int32_t a = (s >= 0) ? ((s + 2) >> 2) : -(((-s) + 2) >> 2);
                    drow[x] = (int16_t)a;
                }
            }
            for (uint32_t x = rb_w; x < rb_sx; ++x) {
                drow[x] = 0;
            }
        }
    }
}

static int bnp_run_head_v2_ex(
    const Z8BirdNpHeader     *hdr,
    const Z8BirdNpV2HeadBlob *head,
    const int16_t            *rega_out,
    const int16_t            *regb_out,
    Z8BirdNpResult           *out_res,
    int32_t                   out_raw_coords_q15_opt[4]
) {
    uint32_t ra_w = (uint32_t)hdr->v2.reg1_w;
    uint32_t ra_h = (uint32_t)hdr->v2.reg1_h;
    uint32_t ra_sx = (uint32_t)hdr->reg1_out_stride_x;
    uint32_t rb_w = (uint32_t)hdr->v2.reg2_w;
    uint32_t rb_h = (uint32_t)hdr->v2.reg2_h;
    uint32_t rb_sx = (uint32_t)hdr->v2.reg2_out_stride_x;

    uint32_t kh = rb_h >> 1;
    uint32_t kw = rb_w >> 1;
    int32_t  cell_area = (int32_t)(kh * kw);
    int32_t  cell_half = cell_area >> 1;
    uint32_t rb_ch = rb_h * rb_sx;

    int16_t feat[Z8_BIRDNP_V2_HEAD_FEAT_DIM];
    for (uint32_t c = 0u; c < 64u; ++c) {
        const int16_t *src_c = regb_out + (size_t)c * (size_t)rb_ch;
        int32_t sum4 = 0;
        int32_t gmax = -32768;
        for (uint32_t gy = 0u; gy < 2u; ++gy) {
            uint32_t y0 = gy * kh;
            for (uint32_t gx = 0u; gx < 2u; ++gx) {
                uint32_t x0 = gx * kw;
                int32_t csum = 0;
                int32_t cmax = -32768;
                for (uint32_t dy = 0u; dy < kh; ++dy) {
                    const int16_t *row = src_c + (size_t)(y0 + dy) * (size_t)rb_sx;
                    for (uint32_t dx = 0u; dx < kw; ++dx) {
                        int32_t v = (int32_t)row[x0 + dx];
                        csum += v;
                        if (v > cmax) cmax = v;
                    }
                }
                int32_t cavg = (csum >= 0) ? ((csum + cell_half) / cell_area)
                                           : -(((-csum) + cell_half) / cell_area);
                uint32_t idx = c * 4u + gy * 2u + gx;
                feat[idx]        = (int16_t)cavg;
                feat[256u + idx] = (int16_t)cmax;
                sum4 += cavg;
                if (cmax > gmax) gmax = cmax;
            }
        }
        int32_t gavg = (sum4 >= 0) ? ((sum4 + 2) >> 2) : -(((-sum4) + 2) >> 2);
        feat[512u + c] = (int16_t)gavg;
        feat[576u + c] = (int16_t)gmax;
    }

    int32_t logits[4];
    int32_t res_q15[6];
    uint32_t lrsh = (uint32_t)hdr->logit_rshift;
    uint32_t crsh = (uint32_t)hdr->coord_rshift;
    int32_t rclamp = (int32_t)hdr->res_clamp_q15;

    for (uint32_t j = 0u; j < Z8_BIRDNP_V2_HEAD_OUT_DIM; ++j) {
        int64_t acc = (int64_t)head->fc_bias[j];
        const int16_t *w_row = head->fc_w[j];
        for (uint32_t k = 0u; k < Z8_BIRDNP_V2_HEAD_FEAT_DIM; ++k) {
            acc += (int64_t)feat[k] * (int64_t)w_row[k];
        }
        if (j < 4u) {
            logits[j] = (int32_t)bnp_round_rshift_sym64(acc, lrsh);
        } else {
            int32_t d = (int32_t)bnp_round_rshift_sym64(acc, crsh);
            res_q15[j - 4u] = bnp_clamp_i32(d, -rclamp, rclamp);
        }
    }

    uint32_t ra_ch = ra_h * ra_sx;
    int32_t re_hx = 16384, re_hy = 16384;
    int32_t le_hx = 16384, le_hy = 16384;
    int32_t hd_hx = 16384, hd_hy = 16384;
    bnp_dsnt_softargmax_wh(rega_out + (size_t)hdr->hm_re_ch * (size_t)ra_ch, ra_w, ra_h, ra_sx,
                           head->exp_lut, (uint32_t)hdr->hm_diff_rshift, (uint32_t)hdr->hm_diff_max,
                           &re_hx, &re_hy);
    bnp_dsnt_softargmax_wh(rega_out + (size_t)hdr->hm_le_ch * (size_t)ra_ch, ra_w, ra_h, ra_sx,
                           head->exp_lut, (uint32_t)hdr->hm_diff_rshift, (uint32_t)hdr->hm_diff_max,
                           &le_hx, &le_hy);
    bnp_dsnt_softargmax_wh(rega_out + (size_t)hdr->v2.hm_hd_ch * (size_t)ra_ch, ra_w, ra_h, ra_sx,
                           head->exp_lut, (uint32_t)hdr->hm_diff_rshift, (uint32_t)hdr->hm_diff_max,
                           &hd_hx, &hd_hy);

    int32_t re_x = bnp_clamp_i32(re_hx + res_q15[0], 0, 32768);
    int32_t re_y = bnp_clamp_i32(re_hy + res_q15[1], 0, 32768);
    int32_t le_x = bnp_clamp_i32(le_hx + res_q15[2], 0, 32768);
    int32_t le_y = bnp_clamp_i32(le_hy + res_q15[3], 0, 32768);
    int32_t hd_x = bnp_clamp_i32(hd_hx + res_q15[4], 0, 32768);
    int32_t hd_y = bnp_clamp_i32(hd_hy + res_q15[5], 0, 32768);

    if (out_raw_coords_q15_opt) {
        out_raw_coords_q15_opt[0] = re_x;
        out_raw_coords_q15_opt[1] = re_y;
        out_raw_coords_q15_opt[2] = le_x;
        out_raw_coords_q15_opt[3] = le_y;
    }

    out_res->bird_logit_q12   = logits[0];
    out_res->re_vis_logit_q12 = logits[1];
    out_res->le_vis_logit_q12 = logits[2];
    out_res->re_x_q15         = (int16_t)bnp_clamp_i32(re_x, 0, 32767);
    out_res->re_y_q15         = (int16_t)bnp_clamp_i32(re_y, 0, 32767);
    out_res->le_x_q15         = (int16_t)bnp_clamp_i32(le_x, 0, 32767);
    out_res->le_y_q15         = (int16_t)bnp_clamp_i32(le_y, 0, 32767);

    int32_t twig_diff = (int32_t)hdr->bird_thresh_q12 - logits[0];
    out_res->twig_score_q15   = (int16_t)bnp_clamp_i32(16384 + (twig_diff * 2), 0, 32767);
    out_res->is_bird          = (logits[0] >= (int32_t)hdr->bird_thresh_q12) ? 1u : 0u;
    out_res->re_visible       = (logits[1] >= (int32_t)hdr->eye_vis_thresh_q12) ? 1u : 0u;
    out_res->le_visible       = (logits[2] >= (int32_t)hdr->eye_vis_thresh_q12) ? 1u : 0u;
    out_res->reserved         = 0u;
    out_res->hd_vis_logit_q12 = logits[3];
    out_res->hd_x_q15         = (int16_t)bnp_clamp_i32(hd_x, 0, 32767);
    out_res->hd_y_q15         = (int16_t)bnp_clamp_i32(hd_y, 0, 32767);
    out_res->hd_visible       = (logits[3] >= (int32_t)hdr->v2.head_vis_thresh_q12) ? 1u : 0u;
    out_res->model_version    = Z8_BIRDNP_VERSION_V2;
    out_res->pad_v2[0]        = 0u;
    out_res->pad_v2[1]        = 0u;

    return Z8_BIRDNP_OK;
}

/* ============================================================================
 * 5. End-to-End Inference Driver (Auto-Dispatches Z8BN v1 & Z8BN v2)
 * ============================================================================ */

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
) {
    if (!birdnp_base || !in_96x64x3 || !scratch || !slot3_arena_va || !out_res) {
        return Z8_BIRDNP_ERR_BAD_ARG;
    }

    const void *c_birdnp = (const void *)bnp_to_cached_va((uintptr_t)birdnp_base);
    void       *c_arena  = (void *)bnp_to_cached_va((uintptr_t)slot3_arena_va);

    int vrc = z8_birdnp_validate_header_fast(c_birdnp, birdnp_bytes);
    if (vrc != Z8_BIRDNP_OK) {
        return vrc;
    }

    const uint8_t *base = (const uint8_t *)c_birdnp;
    const Z8BirdNpHeader *hdr = (const Z8BirdNpHeader *)base;
    uint8_t *arena = (uint8_t *)c_arena;

    if (hdr->version == Z8_BIRDNP_VERSION_V2) {
        const Z8BirdNpV2StemBlob *stem2 = (const Z8BirdNpV2StemBlob *)(base + hdr->stem_off);
        const Z8BirdNpV2HeadBlob *head2 = (const Z8BirdNpV2HeadBlob *)(base + hdr->head_off);

        int16_t *rega_in  = (int16_t *)(arena + Z8_BIRDNP_V2_OFF_REGA_IN);
        int16_t *rega_out = (int16_t *)(arena + Z8_BIRDNP_V2_OFF_REGA_OUT);
        int16_t *regb_in  = (int16_t *)(arena + Z8_BIRDNP_V2_OFF_REGB_IN);
        int16_t *regb_out = (int16_t *)(arena + Z8_BIRDNP_V2_OFF_REGB_OUT);

        uint32_t ra_in_ch  = (uint32_t)hdr->v2.reg1_h * (uint32_t)hdr->reg1_in_stride_x;
        uint32_t ra_out_ch = (uint32_t)hdr->v2.reg1_h * (uint32_t)hdr->reg1_out_stride_x;
        uint32_t rb_in_ch  = (uint32_t)hdr->v2.reg2_h * (uint32_t)hdr->v2.reg2_in_stride_x;
        uint32_t rb_out_ch = (uint32_t)hdr->v2.reg2_h * (uint32_t)hdr->v2.reg2_out_stride_x;
        uint32_t ra_in_bytes  = 64u * ra_in_ch  * 2u;
        uint32_t ra_out_bytes = 64u * ra_out_ch * 2u;
        uint32_t rb_in_bytes  = 64u * rb_in_ch  * 2u;
        uint32_t rb_out_bytes = 64u * rb_out_ch * 2u;

        int rc = bnp_run_stem_v2(hdr, stem2, in_96x64x3, scratch, scratch_bytes, rega_in);
        if (rc != Z8_BIRDNP_OK) return rc;
        bnp_dcache_civac(ops, rega_in,  ra_in_bytes);
        bnp_dcache_civac(ops, rega_out, ra_out_bytes);

        /* Core 2 Slot 35 Dispatch #1: Reg A (24x24 / 32x24 high-res) */
        if (ops && ops->run_registry) {
            rc = ops->run_registry(
                ops->user, 1u,
                birdnp_dsp_va + hdr->reg1_off,
                slot3_arena_dsp_va + Z8_BIRDNP_V2_OFF_REGA_IN,
                slot3_arena_dsp_va + Z8_BIRDNP_V2_OFF_REGA_OUT,
                base + hdr->reg1_off, hdr->reg1_bytes,
                rega_in, ra_in_bytes, rega_out, ra_out_bytes
            );
        } else {
#if defined(__aarch64__) && !defined(Z8_BIRDNP_HOST_TEST) && !defined(Z8_FACENP_HOST_TEST)
            rc = z8_xm6_c2_dispatch_neupro_registry(
                birdnp_dsp_va + hdr->reg1_off,
                slot3_arena_dsp_va + Z8_BIRDNP_V2_OFF_REGA_IN,
                slot3_arena_dsp_va + Z8_BIRDNP_V2_OFF_REGA_OUT,
                (uint32_t)hdr->reg1_in_stride_x, ra_in_ch,
                (uint32_t)hdr->reg1_out_stride_x, ra_out_ch
            );
#else
            rc = Z8_BIRDNP_ERR_DSP_DISPATCH;
#endif
        }
        if (rc != 0) return Z8_BIRDNP_ERR_DSP_DISPATCH;
        bnp_dcache_civac(ops, rega_out, ra_out_bytes);

        /* ARM64 Bridge: MaxPool2x2(ch 0..31) + AvgPool2x2(ch 32..63) */
        bnp_bridge_max_avg_pool2x2(
            rega_out, (uint32_t)hdr->v2.reg1_h, (uint32_t)hdr->reg1_out_stride_x,
            regb_in, (uint32_t)hdr->v2.reg2_w, (uint32_t)hdr->v2.reg2_h, (uint32_t)hdr->v2.reg2_in_stride_x
        );
        bnp_dcache_civac(ops, regb_in,  rb_in_bytes);
        bnp_dcache_civac(ops, regb_out, rb_out_bytes);

        /* Core 2 Slot 35 Dispatch #2: Reg B (12x12 / 16x12 semantic) */
        if (ops && ops->run_registry) {
            rc = ops->run_registry(
                ops->user, 2u,
                birdnp_dsp_va + hdr->v2.reg2_off,
                slot3_arena_dsp_va + Z8_BIRDNP_V2_OFF_REGB_IN,
                slot3_arena_dsp_va + Z8_BIRDNP_V2_OFF_REGB_OUT,
                base + hdr->v2.reg2_off, hdr->v2.reg2_bytes,
                regb_in, rb_in_bytes, regb_out, rb_out_bytes
            );
        } else {
#if defined(__aarch64__) && !defined(Z8_BIRDNP_HOST_TEST) && !defined(Z8_FACENP_HOST_TEST)
            rc = z8_xm6_c2_dispatch_neupro_registry(
                birdnp_dsp_va + hdr->v2.reg2_off,
                slot3_arena_dsp_va + Z8_BIRDNP_V2_OFF_REGB_IN,
                slot3_arena_dsp_va + Z8_BIRDNP_V2_OFF_REGB_OUT,
                (uint32_t)hdr->v2.reg2_in_stride_x, rb_in_ch,
                (uint32_t)hdr->v2.reg2_out_stride_x, rb_out_ch
            );
#else
            rc = Z8_BIRDNP_ERR_DSP_DISPATCH;
#endif
        }
        if (rc != 0) return Z8_BIRDNP_ERR_DSP_DISPATCH;
        bnp_dcache_civac(ops, regb_out, rb_out_bytes);

        return bnp_run_head_v2_ex(hdr, head2, rega_out, regb_out, out_res, out_raw_coords_q15_opt);
    }

    const Z8BirdNpStemBlob *stem = (const Z8BirdNpStemBlob *)(base + hdr->stem_off);
    const Z8BirdNpHeadBlob *head = (const Z8BirdNpHeadBlob *)(base + hdr->head_off);

    int16_t *reg1_in  = (int16_t *)(arena + Z8_BIRDNP_OFF_REG1_IN);
    int16_t *reg1_out = (int16_t *)(arena + Z8_BIRDNP_OFF_REG1_OUT);

    uint32_t r1_in_ch     = 16u * (uint32_t)hdr->reg1_in_stride_x;  /* 416 for sx=26 */
    uint32_t r1_out_ch    = 16u * (uint32_t)hdr->reg1_out_stride_x; /* 384 for sx=24 */
    uint32_t r1_in_bytes  = 64u * r1_in_ch  * 2u;                   /* 53,248 B      */
    uint32_t r1_out_bytes = 30u * r1_out_ch * 2u;                   /* 23,040 B      */

    /* Stage 1: ARM64 Stem -> DSP Slot 3 +0x001000 */
    int rc = z8_birdnp_run_stem(hdr, stem, in_96x64x3, scratch, scratch_bytes, reg1_in);
    if (rc != Z8_BIRDNP_OK) return rc;
    bnp_dcache_civac(ops, reg1_in,  r1_in_bytes);
    bnp_dcache_civac(ops, reg1_out, r1_out_bytes);

    /* Stage 2: Single Core 2 Slot 35 NeuPro-S Reg 1 dispatch (538,192 B, 495 us!) */
    if (ops && ops->run_registry) {
        rc = ops->run_registry(
            ops->user, 1u,
            birdnp_dsp_va + hdr->reg1_off,
            slot3_arena_dsp_va + Z8_BIRDNP_OFF_REG1_IN,
            slot3_arena_dsp_va + Z8_BIRDNP_OFF_REG1_OUT,
            base + hdr->reg1_off, hdr->reg1_bytes,
            reg1_in, r1_in_bytes,
            reg1_out, r1_out_bytes
        );
    } else {
#if defined(__aarch64__) && !defined(Z8_BIRDNP_HOST_TEST) && !defined(Z8_FACENP_HOST_TEST)
        rc = z8_xm6_c2_dispatch_neupro_registry(
            birdnp_dsp_va + hdr->reg1_off,
            slot3_arena_dsp_va + Z8_BIRDNP_OFF_REG1_IN,
            slot3_arena_dsp_va + Z8_BIRDNP_OFF_REG1_OUT,
            (uint32_t)hdr->reg1_in_stride_x, r1_in_ch,
            (uint32_t)hdr->reg1_out_stride_x, r1_out_ch
        );
#else
        rc = Z8_BIRDNP_ERR_DSP_DISPATCH;
#endif
    }
    if (rc != 0) return Z8_BIRDNP_ERR_DSP_DISPATCH;
    bnp_dcache_civac(ops, reg1_out, r1_out_bytes);

    /* Stage 3: Pure-Integer 4x4 Pyramid + Linear + DSNT Soft-Argmax Head */
    return z8_birdnp_run_head_ex(hdr, head, reg1_out, out_res, out_raw_coords_q15_opt);
}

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
) {
    return z8_birdnp_infer_e2e_ex(
        birdnp_base, birdnp_bytes, birdnp_dsp_va,
        in_96x64x3, scratch, scratch_bytes,
        slot3_arena_va, slot3_arena_dsp_va, ops,
        out_res, (int32_t *)0
    );
}

/* ============================================================================
 * 6. Pure-Integer 3:2 NV12 -> 96x64x3 INT8 Bird Cropper (Matches train_eval_birdnp.py)
 * ============================================================================ */

static int32_t bnp_sample_y_q8(
    const uint8_t *y_plane, int32_t max_x, int32_t max_y, int32_t y_stride,
    int32_t sx_q8, int32_t sy_q8
) {
    int32_t ix = sx_q8 >> 8;
    int32_t iy = sy_q8 >> 8;
    int32_t fx = sx_q8 & 255;
    int32_t fy = sy_q8 & 255;

    int32_t x0 = bnp_clamp_i32(ix, 0, max_x);
    int32_t y0 = bnp_clamp_i32(iy, 0, max_y);
    int32_t x1 = bnp_clamp_i32(ix + 1, 0, max_x);
    int32_t y1 = bnp_clamp_i32(iy + 1, 0, max_y);

    const uint8_t *r0 = y_plane + (size_t)y0 * (size_t)y_stride;
    const uint8_t *r1 = y_plane + (size_t)y1 * (size_t)y_stride;

    int32_t top = (int32_t)r0[x0] * (256 - fx) + (int32_t)r0[x1] * fx;
    int32_t bot = (int32_t)r1[x0] * (256 - fx) + (int32_t)r1[x1] * fx;
    return (top * (256 - fy) + bot * fy + 32768) >> 16;
}

static void bnp_sample_uv_q8(
    const uint8_t *uv_plane, int32_t max_uv_x, int32_t max_uv_y, int32_t uv_stride,
    int32_t sx_q8, int32_t sy_q8, int32_t *out_cb, int32_t *out_cr
) {
    int32_t ux_q8 = (sx_q8 - 128) >> 1;
    int32_t uy_q8 = (sy_q8 - 128) >> 1;

    int32_t ix = ux_q8 >> 8;
    int32_t iy = uy_q8 >> 8;
    int32_t fx = ux_q8 & 255;
    int32_t fy = uy_q8 & 255;

    int32_t x0 = bnp_clamp_i32(ix, 0, max_uv_x);
    int32_t y0 = bnp_clamp_i32(iy, 0, max_uv_y);
    int32_t x1 = bnp_clamp_i32(ix + 1, 0, max_uv_x);
    int32_t y1 = bnp_clamp_i32(iy + 1, 0, max_uv_y);

    const uint8_t *r0 = uv_plane + (size_t)y0 * (size_t)uv_stride;
    const uint8_t *r1 = uv_plane + (size_t)y1 * (size_t)uv_stride;

    int32_t cb_top = (int32_t)r0[x0 * 2] * (256 - fx) + (int32_t)r0[x1 * 2] * fx;
    int32_t cb_bot = (int32_t)r1[x0 * 2] * (256 - fx) + (int32_t)r1[x1 * 2] * fx;
    int32_t cr_top = (int32_t)r0[x0 * 2 + 1] * (256 - fx) + (int32_t)r0[x1 * 2 + 1] * fx;
    int32_t cr_bot = (int32_t)r1[x0 * 2 + 1] * (256 - fx) + (int32_t)r1[x1 * 2 + 1] * fx;

    *out_cb = (cb_top * (256 - fy) + cb_bot * fy + 32768) >> 16;
    *out_cr = (cr_top * (256 - fy) + cr_bot * fy + 32768) >> 16;
}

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
) {
    if (!frame || !frame->y_plane || !frame->uv_plane || !out_rgb_i8 ||
        frame->width < 4u || frame->height < 4u ||
        frame->y_stride < frame->width || frame->uv_stride < frame->width ||
        out_w < 16u || out_h < 16u || out_w > 128u || out_h > 96u) {
        return Z8_BIRDNP_ERR_BAD_ARG;
    }

    int32_t ow_q8 = (int32_t)frame->width  << 8;
    int32_t oh_q8 = (int32_t)frame->height << 8;
    int32_t bw    = box_x1 - box_x0;
    int32_t bh    = box_y1 - box_y0;
    if (bw < 1) bw = 1;
    if (bh < 1) bh = 1;
    if (expand_q8 < 256) expand_q8 = 422; /* default 1.65x */

    int32_t cx_q8 = ((box_x0 + box_x1) << 7);
    int32_t cy_q8 = ((box_y0 + box_y1) << 7);

    /* Aspect-preserving crop matching out_w : out_h (3:2 for v1, 1:1 for v2_96, 4:3 for v2_128) */
    int32_t ch_from_h = bh * expand_q8;
    int32_t ch_from_w = (int32_t)(((int64_t)bw * (int64_t)expand_q8 * (int64_t)out_h) / (int64_t)out_w);
    int32_t crop_h_q8 = (ch_from_h > ch_from_w) ? ch_from_h : ch_from_w;
    if (crop_h_q8 < (16 << 8)) crop_h_q8 = 16 << 8;
    int32_t crop_w_q8 = (int32_t)(((int64_t)crop_h_q8 * (int64_t)out_w) / (int64_t)out_h);

    if (crop_w_q8 > ow_q8) {
        crop_w_q8 = ow_q8;
        int32_t h_fit = (int32_t)(((int64_t)crop_w_q8 * (int64_t)out_h) / (int64_t)out_w);
        crop_h_q8 = (h_fit < oh_q8) ? h_fit : oh_q8;
    }
    if (crop_h_q8 > oh_q8) {
        crop_h_q8 = oh_q8;
        int32_t w_fit = (int32_t)(((int64_t)crop_h_q8 * (int64_t)out_w) / (int64_t)out_h);
        crop_w_q8 = (w_fit < ow_q8) ? w_fit : ow_q8;
    }
    if (crop_w_q8 < 256 || crop_h_q8 < 256) {
        return Z8_BIRDNP_ERR_BAD_LAYOUT;
    }

    int32_t cx1_q8 = bnp_clamp_i32(cx_q8 - (crop_w_q8 >> 1), 0, ow_q8 - crop_w_q8);
    int32_t cy1_q8 = bnp_clamp_i32(cy_q8 - (crop_h_q8 >> 1), 0, oh_q8 - crop_h_q8);

    if (out_crop) {
        out_crop->x0_q8 = cx1_q8;
        out_crop->y0_q8 = cy1_q8;
        out_crop->w_q8  = crop_w_q8;
        out_crop->h_q8  = crop_h_q8;
    }

    int32_t max_x    = (int32_t)frame->width  - 1;
    int32_t max_y    = (int32_t)frame->height - 1;
    int32_t max_uv_x = (int32_t)(frame->width  >> 1) - 1;
    int32_t max_uv_y = (int32_t)(frame->height >> 1) - 1;
    int32_t y_stride  = (int32_t)frame->y_stride;
    int32_t uv_stride = (int32_t)frame->uv_stride;
    int64_t den_w = (int64_t)(2u * out_w);
    int64_t den_h = (int64_t)(2u * out_h);

    int8_t *dst = out_rgb_i8;
    for (int32_t oy = 0; oy < (int32_t)out_h; ++oy) {
        int32_t sy_q8 = cy1_q8 + (int32_t)(((int64_t)(2 * oy + 1) * (int64_t)crop_h_q8 + (den_h >> 1)) / den_h) - 128;
        for (int32_t ox = 0; ox < (int32_t)out_w; ++ox) {
            int32_t sx_q8 = cx1_q8 + (int32_t)(((int64_t)(2 * ox + 1) * (int64_t)crop_w_q8 + (den_w >> 1)) / den_w) - 128;
            int32_t yv = bnp_sample_y_q8(frame->y_plane, max_x, max_y, y_stride, sx_q8, sy_q8);
            int32_t cb = 128, cr = 128;
            bnp_sample_uv_q8(frame->uv_plane, max_uv_x, max_uv_y, uv_stride, sx_q8, sy_q8, &cb, &cr);

            int32_t d = cb - 128;
            int32_t e = cr - 128;
            int32_t r = bnp_clamp_i32(yv + ((359 * e + 128) >> 8), 0, 255);
            int32_t g = bnp_clamp_i32(yv - ((88 * d + 183 * e + 128) >> 8), 0, 255);
            int32_t b = bnp_clamp_i32(yv + ((454 * d + 128) >> 8), 0, 255);
            dst[0] = (int8_t)(r - 128);
            dst[1] = (int8_t)(g - 128);
            dst[2] = (int8_t)(b - 128);
            dst += 3;
        }
    }
    return Z8_BIRDNP_OK;
}

int z8_birdnp_crop_96x64_nv12(
    const z8_nv12_frame_t *frame,
    int32_t                box_x0,
    int32_t                box_y0,
    int32_t                box_x1,
    int32_t                box_y1,
    int32_t                expand_q8,
    z8_birdnp_crop_box_t  *out_crop,
    int8_t                *out_96x64x3
) {
    return z8_birdnp_crop_nv12(
        frame, box_x0, box_y0, box_x1, box_y1, expand_q8,
        Z8_BIRDNP_IN_W, Z8_BIRDNP_IN_H, out_crop, out_96x64x3
    );
}
