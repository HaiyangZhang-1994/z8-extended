/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71 / Series 41 Rehab Track 2: Bird-HD-Crop-30Hz)
 * Pure-Scalar EL1 Control Logic for Two-Phase Decoupled L1-NEON Bird HD Crop.
 *
 * Bare-metal Cortex-A53 EL1 build contract:
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections -mgeneral-regs-only -mstrict-align \
 *     -mno-outline-atomics -Wall -Wextra -Werror
 *
 * Hard EL1 invariants:
 *   - ZERO FP instructions, ZERO SIMD instructions, ZERO writable .data/.bss, ZERO libc calls.
 */

#include "z8_bird_hd_crop.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BHC_HOST_TEST)
#define Z8_BHC_CTRL_SEC __attribute__((section(".core2_hd.text.bird_hd_crop")))
#else
#define Z8_BHC_CTRL_SEC
#endif

static inline int32_t bhc_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint32_t bhc_align64_u32(uint32_t v) {
    return (v + 63u) & ~63u;
}

static inline uint64_t bhc_now_us(const z8_bird_hd_crop_ops_t *ops) {
    if (ops && ops->now_us) {
        return ops->now_us(ops->user);
    }
    return 0u;
}

static inline uint32_t bhc_elapsed_us(uint64_t t0, uint64_t t1) {
    return (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;
}

Z8_BHC_CTRL_SEC
static void bhc_zero_bytes(void *p, size_t n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (size_t i = 0u; i < n; ++i) {
        b[i] = 0u;
    }
}

Z8_BHC_CTRL_SEC
int z8_bhc_validate_dims(uint32_t dst_w, uint32_t dst_h, uint32_t strip_h) {
    int dim_ok = 0;
    if ((dst_w == Z8_BHC_RES_384_W && dst_h == Z8_BHC_RES_384_H) ||
        (dst_w == Z8_BHC_RES_480_W && dst_h == Z8_BHC_RES_480_H) ||
        (dst_w == Z8_BHC_RES_576_W && dst_h == Z8_BHC_RES_576_H)) {
        dim_ok = 1;
    }
    if (!dim_ok) {
        return 0;
    }
    if (strip_h != Z8_BHC_DEFAULT_STRIP_H && strip_h != Z8_BHC_ALT_STRIP_H) {
        return 0;
    }
    if ((dst_w & 15u) != 0u || (dst_h % strip_h) != 0u) {
        return 0;
    }
    return 1;
}

static inline uint32_t bhc_default_strip_h(uint32_t dst_w, uint32_t dst_h) {
    return (dst_w >= Z8_BHC_RES_576_W || dst_h >= Z8_BHC_RES_576_H)
         ? Z8_BHC_ALT_STRIP_H : Z8_BHC_DEFAULT_STRIP_H;
}

Z8_BHC_CTRL_SEC
uint32_t z8_bhc_required_scratch_bytes(
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t strip_h,
    int      full_nv12_decoupled
) {
    if (strip_h == 0u) strip_h = bhc_default_strip_h(dst_w, dst_h);
    if (!z8_bhc_validate_dims(dst_w, dst_h, strip_h)) {
        return 0u;
    }
    uint32_t strip_y_sz  = bhc_align64_u32(dst_w * strip_h);
    uint32_t strip_uv_sz = bhc_align64_u32(dst_w * (strip_h >> 1));
    uint32_t bgr_stg_sz  = 3u * strip_y_sz;
    if (full_nv12_decoupled) {
        uint32_t plane   = dst_w * dst_h;
        uint32_t y_full  = bhc_align64_u32(plane);
        uint32_t uv_full = bhc_align64_u32(plane >> 1);
        return y_full + uv_full + bgr_stg_sz;
    }
    return strip_y_sz + strip_uv_sz + bgr_stg_sz;
}

Z8_BHC_CTRL_SEC
void z8_bhc_clamp_src_roi(
    const z8_bhc_src_roi_t *in_roi,
    uint32_t                l0_w,
    uint32_t                l0_h,
    z8_bhc_src_roi_t       *out_roi
) {
    if (!in_roi || !out_roi) return;
    if (l0_w < 2u || l0_h < 2u) {
        out_roi->src_x0 = 0;
        out_roi->src_y0 = 0;
        out_roi->src_w  = 0;
        out_roi->src_h  = 0;
        return;
    }
    int32_t fw  = (int32_t)l0_w;
    int32_t fh  = (int32_t)l0_h;
    int32_t sx0 = bhc_clamp_i32(in_roi->src_x0, 0, fw - 2);
    int32_t sy0 = bhc_clamp_i32(in_roi->src_y0, 0, fh - 2);
    int32_t sw  = bhc_clamp_i32(in_roi->src_w,  2, fw - sx0);
    int32_t sh  = bhc_clamp_i32(in_roi->src_h,  2, fh - sy0);
    out_roi->src_x0 = sx0;
    out_roi->src_y0 = sy0;
    out_roi->src_w  = sw;
    out_roi->src_h  = sh;
}

Z8_BHC_CTRL_SEC
void z8_bhc_compute_src_roi(
    int32_t           cv_x0,
    int32_t           cv_y0,
    int32_t           cv_w,
    int32_t           cv_h,
    uint32_t          l0_w,
    uint32_t          l0_h,
    z8_bhc_src_roi_t *out_roi
) {
    if (!out_roi) return;
    z8_bhc_src_roi_t raw;
    raw.src_x0 = (cv_x0 * (int32_t)l0_w) / Z8_BHC_CV_W;
    raw.src_y0 = (cv_y0 * (int32_t)l0_h) / Z8_BHC_CV_H;
    raw.src_w  = (cv_w  * (int32_t)l0_w) / Z8_BHC_CV_W;
    raw.src_h  = (cv_h  * (int32_t)l0_h) / Z8_BHC_CV_H;
    z8_bhc_clamp_src_roi(&raw, l0_w, l0_h, out_roi);
}

Z8_BHC_CTRL_SEC
int z8_bhc_copy_nv12_strip_from_planes(
    const uint8_t *y_plane,
    const uint8_t *uv_plane,
    uint32_t       l0_w,
    uint32_t       l0_h,
    uint32_t       y_stride,
    uint32_t       uv_stride,
    int32_t        src_x0,
    int32_t        src_y0,
    int32_t        src_w,
    int32_t        src_h,
    uint32_t       dst_w,
    uint32_t       dst_h,
    int32_t        strip_y0,
    int32_t        strip_h,
    uint8_t       *out_y,
    uint8_t       *out_uv
) {
    if (!y_plane || !uv_plane || !out_y || !out_uv) return 0;
    if (l0_w < 384u || l0_h < 256u || y_stride < l0_w || uv_stride < l0_w) return 0;
    if (src_w <= 0 || src_h <= 0 || dst_w < 32u || dst_w > 640u || (dst_w & 1u) != 0u) return 0;
    if (dst_h < 32u || dst_h > 480u || (dst_h & 1u) != 0u) return 0;
    if (strip_h <= 0 || strip_h > 64 || (strip_h & 1) != 0) return 0;
    if (strip_y0 < 0 || (uint32_t)(strip_y0 + strip_h) > dst_h) return 0;

    int32_t fw   = (int32_t)l0_w;
    int32_t fh   = (int32_t)l0_h;
    int32_t sx0  = bhc_clamp_i32(src_x0, 0, fw - 2);
    int32_t sw   = bhc_clamp_i32(src_w,  2, fw - sx0);
    int32_t dh_i = (int32_t)dst_h;
    int32_t uv_h = fh >> 1;

    uint32_t step_x_q16 = (((uint32_t)sw) << 16) / dst_w;
    uint32_t ustep      = step_x_q16 * 2u;

    for (int32_t y = 0; y < strip_h; ++y) {
        int32_t sy = bhc_clamp_i32(src_y0 + ((strip_y0 + y) * src_h) / dh_i, 0, fh - 1);
        const uint8_t *srow = y_plane + (size_t)sy * (size_t)y_stride + (size_t)sx0;
        uint8_t       *drow = out_y + (size_t)y * (size_t)dst_w;
        uint32_t acc = 0u;
        for (uint32_t x = 0u; x < dst_w; ++x, acc += step_x_q16) {
            int32_t px = (int32_t)(acc >> 16);
            if (px >= sw) px = sw - 1;
            drow[x] = srow[px];
        }
        if ((y & 1) == 0) {
            int32_t suy = sy >> 1;
            if (suy >= uv_h) suy = uv_h - 1;
            const uint8_t *urow = uv_plane + (size_t)suy * (size_t)uv_stride;
            uint8_t       *du   = out_uv + (size_t)(y >> 1) * (size_t)dst_w;
            uint32_t uacc = 0u;
            for (uint32_t x = 0u; x < dst_w; x += 2u, uacc += ustep) {
                int32_t ux = (sx0 + (int32_t)(uacc >> 16)) & ~1;
                if (ux >= fw - 1) ux = (fw - 2) & ~1;
                du[x]      = urow[ux];
                du[x + 1u] = urow[ux + 1];
            }
        }
    }
    return 1;
}

/* Phase B helper: convert one L1-staged NV12 strip to BGR + exact luma_sum, then stream via
 * single-stream 64B NEON bursts into Normal-NC destination planes. Strictly outside POOL_MUTEX. */
Z8_BHC_CTRL_SEC
static uint64_t bhc_phase_b_convert_and_burst_strip(
    const z8_bird_hd_crop_ops_t *ops,
    const uint8_t               *y_strip,
    const uint8_t               *uv_strip,
    uint32_t                     dst_w,
    uint32_t                     cur_h,
    uint8_t                     *stg_b,
    uint8_t                     *stg_g,
    uint8_t                     *stg_r,
    uint8_t                     *dst_b_row,
    uint8_t                     *dst_g_row,
    uint8_t                     *dst_r_row,
    uint32_t                    *io_conv_us,
    uint32_t                    *io_burst_us
) {
    uint32_t rbytes = dst_w * cur_h;

    uint64_t tc0 = bhc_now_us(ops);
    uint64_t y_sum = z8_nv12_strip_to_bgr_planar_luma_neon(
        y_strip, uv_strip, dst_w, cur_h, stg_b, stg_g, stg_r
    );
    uint64_t tc1 = bhc_now_us(ops);
    *io_conv_us += bhc_elapsed_us(tc0, tc1);

    uint64_t tb0 = tc1;
    z8_memcpy64_nc_neon(dst_b_row, stg_b, rbytes);
    z8_memcpy64_nc_neon(dst_g_row, stg_g, rbytes);
    z8_memcpy64_nc_neon(dst_r_row, stg_r, rbytes);
    uint64_t tb1 = bhc_now_us(ops);
    *io_burst_us += bhc_elapsed_us(tb0, tb1);

    return y_sum;
}

Z8_BHC_CTRL_SEC
int z8_bird_hd_crop_frame(
    const z8_bird_hd_crop_ops_t *ops,
    const z8_bhc_req_t          *req,
    uint8_t                     *cached_scratch,
    uint32_t                     scratch_bytes,
    uint8_t                     *bgr_dst,
    z8_bhc_result_t             *out_res
) {
    if (out_res) {
        bhc_zero_bytes(out_res, sizeof(*out_res));
    }
    if (!ops || !ops->snapshot_l0 || !ops->copy_strip_nv12 || !req || !cached_scratch || !bgr_dst) {
        return Z8_BHC_ERR_BAD_ARG;
    }

    uint32_t strip_h = (req->strip_h == 0u) ? bhc_default_strip_h(req->dst_w, req->dst_h) : req->strip_h;
    if (!z8_bhc_validate_dims(req->dst_w, req->dst_h, strip_h)) {
        return Z8_BHC_ERR_BAD_ARG;
    }
    uint32_t max_retries = req->max_retries;
    if (max_retries == 0u || max_retries > Z8_BHC_MAX_RETRIES) {
        max_retries = Z8_BHC_MAX_RETRIES;
    }

    /* Align scratch base up to 64B cache line safely without exceeding scratch_bytes */
    uintptr_t raw_addr     = (uintptr_t)cached_scratch;
    uintptr_t aligned_addr = (raw_addr + 63u) & ~(uintptr_t)63u;
    size_t    align_pad    = (size_t)(aligned_addr - raw_addr);
    if (align_pad >= (size_t)scratch_bytes) {
        return Z8_BHC_ERR_SCRATCH_SMALL;
    }
    uint8_t *ws        = (uint8_t *)aligned_addr;
    uint32_t ws_avail  = scratch_bytes - (uint32_t)align_pad;

    uint32_t dst_w     = req->dst_w;
    uint32_t dst_h     = req->dst_h;
    uint32_t plane     = dst_w * dst_h;
    uint32_t img_bytes = 3u * plane;
    uint32_t n_strips  = dst_h / strip_h;

    uint32_t need_full    = z8_bhc_required_scratch_bytes(dst_w, dst_h, strip_h, 1);
    uint32_t need_compact = z8_bhc_required_scratch_bytes(dst_w, dst_h, strip_h, 0);
    if (ws_avail < need_compact) {
        return Z8_BHC_ERR_SCRATCH_SMALL;
    }

    uint32_t mode = (ws_avail >= need_full) ? Z8_BHC_MODE_FULL_NV12_L1 : Z8_BHC_MODE_COMPACT_A1A_L1;

    /* Partition cached scratch into 64B-aligned NV12 + 3-plane L1 BGR staging buffers */
    uint32_t strip_y_sz  = bhc_align64_u32(dst_w * strip_h);
    uint32_t strip_uv_sz = bhc_align64_u32(dst_w * (strip_h >> 1));
    uint32_t y_full_sz   = bhc_align64_u32(plane);
    uint32_t uv_full_sz  = bhc_align64_u32(plane >> 1);

    uint8_t *y_buf  = ws;
    uint8_t *uv_buf = (mode == Z8_BHC_MODE_FULL_NV12_L1) ? (ws + y_full_sz) : (ws + strip_y_sz);
    uint8_t *stg_b  = (mode == Z8_BHC_MODE_FULL_NV12_L1) ? (uv_buf + uv_full_sz) : (uv_buf + strip_uv_sz);
    uint8_t *stg_g  = stg_b + strip_y_sz;
    uint8_t *stg_r  = stg_g + strip_y_sz;

    uint8_t *dst_b  = bgr_dst;
    uint8_t *dst_g  = dst_b + plane;
    uint8_t *dst_r  = dst_g + plane;

    uint64_t t_total0 = bhc_now_us(ops);
    uint32_t phase_a_us = 0u, phase_b_conv_us = 0u, phase_b_burst_us = 0u;
    uint32_t max_hold_us = 0u;
    uint64_t hold_sum_us = 0u;
    uint32_t hold_cnt = 0u;
    uint32_t tear_events = 0u, odd_seq_events = 0u;
    uint32_t attempts_used = 0u;

    z8_bhc_l0_snap_t committed_snap;
    z8_bhc_src_roi_t committed_roi;
    bhc_zero_bytes(&committed_snap, sizeof(committed_snap));
    bhc_zero_bytes(&committed_roi, sizeof(committed_roi));

    uint64_t luma_sum = 0u;
    int got_clean_frame = 0;
    int saw_valid_l0    = 0;

    for (uint32_t attempt = 0u; attempt < max_retries && !got_clean_frame; ++attempt) {
        attempts_used = attempt + 1u;

        /* Bounded lock-free L0 seqlock snapshot (up to 4 inner probes per attempt) */
        z8_bhc_l0_snap_t snap;
        bhc_zero_bytes(&snap, sizeof(snap));
        int snap_ok = 0;
        for (uint32_t p = 0u; p < Z8_BHC_SEQLOCK_PROBES; ++p) {
            if (ops->snapshot_l0(ops->user, &snap) &&
                snap.tap_seq != 0u && (snap.tap_seq & 1u) == 0u &&
                snap.l0_w >= 384u && snap.l0_h >= 256u) {
                snap_ok = 1;
                break;
            }
        }
        if (!snap_ok) {
            odd_seq_events++;
            if (attempt + 1u < max_retries && ops->yield_retry) {
                ops->yield_retry(ops->user, attempt, 1);
            }
            continue;
        }
        saw_valid_l0 = 1;

        z8_bhc_src_roi_t roi;
        if (req->use_direct_l0_roi != 0u) {
            z8_bhc_clamp_src_roi(&req->direct_roi, snap.l0_w, snap.l0_h, &roi);
        } else {
            z8_bhc_compute_src_roi(req->cv_x0, req->cv_y0, req->cv_w, req->cv_h,
                                   snap.l0_w, snap.l0_h, &roi);
        }
        if (roi.src_w < 2 || roi.src_h < 2) {
            return Z8_BHC_ERR_BAD_ARG;
        }

        int frame_ok = 1;
        uint64_t attempt_luma_sum = 0u;

        /* Phase A: Copy NV12 strips inside POOL_MUTEX with seqlock verification.
         * In Mode 1 (FULL_NV12_L1): copies ALL strips into cached y_buf/uv_buf before Phase B.
         * In Mode 2 (COMPACT_A1A_L1): copies 1 strip inside mutex, immediately runs Phase B
         *   strictly OUTSIDE mutex; any tear restarts cleanly from sy=0 on next attempt. */
        for (uint32_t sy = 0u; sy < dst_h; sy += strip_h) {
            uint8_t *ys = (mode == Z8_BHC_MODE_FULL_NV12_L1)
                        ? (y_buf + (size_t)sy * (size_t)dst_w) : y_buf;
            uint8_t *us = (mode == Z8_BHC_MODE_FULL_NV12_L1)
                        ? (uv_buf + (size_t)(sy >> 1) * (size_t)dst_w) : uv_buf;
            uint32_t shold = 0u;
            uint64_t ta0 = bhc_now_us(ops);
            int crc = ops->copy_strip_nv12(
                ops->user, snap.tap_seq,
                roi.src_x0, roi.src_y0, roi.src_w, roi.src_h,
                dst_w, dst_h, (int32_t)sy, (int32_t)strip_h,
                ys, us, &shold
            );
            uint64_t ta1 = bhc_now_us(ops);
            phase_a_us += bhc_elapsed_us(ta0, ta1);
            if (shold > max_hold_us) max_hold_us = shold;
            if (crc) {
                hold_sum_us += (uint64_t)shold;
                hold_cnt++;
            } else {
                frame_ok = 0;
                tear_events++;
                break;
            }

            if (mode == Z8_BHC_MODE_COMPACT_A1A_L1) {
                size_t rb = (size_t)sy * (size_t)dst_w;
                attempt_luma_sum += bhc_phase_b_convert_and_burst_strip(
                    ops, ys, us, dst_w, strip_h,
                    stg_b, stg_g, stg_r,
                    dst_b + rb, dst_g + rb, dst_r + rb,
                    &phase_b_conv_us, &phase_b_burst_us
                );
            }
        }

        if (frame_ok) {
            got_clean_frame          = 1;
            committed_snap.tap_seq   = snap.tap_seq;
            committed_snap.l0_w      = snap.l0_w;
            committed_snap.l0_h      = snap.l0_h;
            committed_snap.cv_fid    = snap.cv_fid;
            committed_snap.cv_w      = snap.cv_w;
            committed_snap.cv_h      = snap.cv_h;
            committed_roi.src_x0     = roi.src_x0;
            committed_roi.src_y0     = roi.src_y0;
            committed_roi.src_w      = roi.src_w;
            committed_roi.src_h      = roi.src_h;
            luma_sum                 = attempt_luma_sum;
            break;
        }

        if (attempt + 1u < max_retries && ops->yield_retry) {
            ops->yield_retry(ops->user, attempt, 0);
        }
    }

    if (!got_clean_frame) {
        if (out_res) {
            out_res->dst_w             = dst_w;
            out_res->dst_h             = dst_h;
            out_res->strip_h           = strip_h;
            out_res->n_strips          = n_strips;
            out_res->mode_used         = mode;
            out_res->attempts_used     = attempts_used;
            out_res->retries_used      = (attempts_used > 0u) ? (attempts_used - 1u) : 0u;
            out_res->tear_events       = tear_events;
            out_res->odd_seq_events    = odd_seq_events;
            out_res->max_strip_hold_us = max_hold_us;
            out_res->avg_strip_hold_us = (hold_cnt > 0u) ? (uint32_t)(hold_sum_us / hold_cnt) : 0u;
            out_res->phase_a_us        = phase_a_us;
            out_res->phase_b_conv_us   = phase_b_conv_us;
            out_res->phase_b_burst_us  = phase_b_burst_us;
            out_res->total_us          = bhc_elapsed_us(t_total0, bhc_now_us(ops));
        }
        return saw_valid_l0 ? Z8_BHC_ERR_TEAR_SKIP : Z8_BHC_ERR_NO_L0;
    }

    /* Phase B for Mode 1 (FULL_NV12_L1): strictly outside POOL_MUTEX after complete clean snapshot */
    if (mode == Z8_BHC_MODE_FULL_NV12_L1) {
        luma_sum = 0u;
        for (uint32_t sy = 0u; sy < dst_h; sy += strip_h) {
            size_t rb = (size_t)sy * (size_t)dst_w;
            luma_sum += bhc_phase_b_convert_and_burst_strip(
                ops,
                y_buf + rb,
                uv_buf + (size_t)(sy >> 1) * (size_t)dst_w,
                dst_w, strip_h,
                stg_b, stg_g, stg_r,
                dst_b + rb, dst_g + rb, dst_r + rb,
                &phase_b_conv_us, &phase_b_burst_us
            );
        }
    }

    uint64_t tf0 = bhc_now_us(ops);
    if (ops->dcache_civac) {
        ops->dcache_civac(ops->user, bgr_dst, img_bytes);
    }
    uint64_t tf1 = bhc_now_us(ops);

    if (out_res) {
        out_res->tap_seq           = committed_snap.tap_seq;
        out_res->cv_fid            = committed_snap.cv_fid;
        out_res->l0_w              = committed_snap.l0_w;
        out_res->l0_h              = committed_snap.l0_h;
        out_res->src_roi.src_x0    = committed_roi.src_x0;
        out_res->src_roi.src_y0    = committed_roi.src_y0;
        out_res->src_roi.src_w     = committed_roi.src_w;
        out_res->src_roi.src_h     = committed_roi.src_h;
        out_res->dst_w             = dst_w;
        out_res->dst_h             = dst_h;
        out_res->strip_h           = strip_h;
        out_res->n_strips          = n_strips;
        out_res->mode_used         = mode;
        out_res->attempts_used     = attempts_used;
        out_res->retries_used      = (attempts_used > 0u) ? (attempts_used - 1u) : 0u;
        out_res->tear_events       = tear_events;
        out_res->odd_seq_events    = odd_seq_events;
        out_res->max_strip_hold_us = max_hold_us;
        out_res->avg_strip_hold_us = (hold_cnt > 0u) ? (uint32_t)(hold_sum_us / hold_cnt) : 0u;
        out_res->phase_a_us        = phase_a_us;
        out_res->phase_b_conv_us   = phase_b_conv_us;
        out_res->phase_b_burst_us  = phase_b_burst_us;
        out_res->flush_us          = bhc_elapsed_us(tf0, tf1);
        out_res->total_us          = bhc_elapsed_us(t_total0, tf1);
        out_res->luma_sum          = luma_sum;
        out_res->frame_luma        = (uint8_t)(luma_sum / (uint64_t)plane);
    }
    return Z8_BHC_OK;
}
