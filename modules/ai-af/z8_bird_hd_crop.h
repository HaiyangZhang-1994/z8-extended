/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71 / Series 41 Rehab Track 2: Bird-HD-Crop-30Hz)
 * Two-Phase Decoupled L1-Staged NEON HD Cropper for Core 2 Bird AF (384x256 / 480x320 / 576x384).
 *
 * Replaces z8_bird_c2_hybrid.c:2916-2936 (strip_h=4 scalar direct-to-Normal-NC, 0 retries) with:
 *   - Phase A (inside POOL_MUTEX / L0 seqlock): NV12-only strip copy (strip_h=8 or 16) into cached
 *     scratch memory with up to 3 bounded retries on L0 tear or transient odd seqlock; single mutex
 *     hold amortized < 150 us.
 *   - Phase B (strictly outside POOL_MUTEX): L1-staged fused 2-row NEON NV12->BGR planar + exact
 *     luma accumulation (v0..v7 only, 0 FP, 0 spills) + single-stream 64B NEON burst writes into
 *     Mode 3 Normal-NC CDNN Arena.
 *
 * Dual scratch-footprint support (ZERO Pool 0 growth required if caller passes ctx->a1a_ws):
 *   - Mode 1 (Z8_BHC_MODE_FULL_NV12_L1): when scratch_bytes >= full NV12 + 3x L1 BGR strip
 *     (e.g. Pool 0 >= 368 KiB / 800 KiB), Phase A snapshots the entire frame's NV12 strips before
 *     Phase B ever touches Normal-NC Arena (0 wasted NC writes on retry, shortest L0 exposure).
 *   - Mode 2 (Z8_BHC_MODE_COMPACT_A1A_L1): when scratch_bytes fits ctx->a1a_ws (66,560 B),
 *     Phase A copies one NV12 strip inside POOL_MUTEX and Phase B converts via L1-staged BGR +
 *     64B burst strictly outside POOL_MUTEX, with full-frame bounded retries on any strip tear.
 *
 * Freestanding C11 control header: ZERO libc/OS headers, ZERO writable globals.
 */
#ifndef Z8_BIRD_HD_CROP_H
#define Z8_BIRD_HD_CROP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Supported target Core 2 Bird HD input resolutions */
#define Z8_BHC_RES_384_W            384u
#define Z8_BHC_RES_384_H            256u
#define Z8_BHC_RES_480_W            480u
#define Z8_BHC_RES_480_H            320u
#define Z8_BHC_RES_576_W            576u
#define Z8_BHC_RES_576_H            384u

/* CV reference coordinate space (384x256) */
#define Z8_BHC_CV_W                 384
#define Z8_BHC_CV_H                 256

/* Bounded retry & strip defaults */
#define Z8_BHC_MAX_RETRIES          3u
#define Z8_BHC_SEQLOCK_PROBES       4u
#define Z8_BHC_DEFAULT_STRIP_H      8u
#define Z8_BHC_ALT_STRIP_H          16u

/* Known Z8 cached workspace sizes (64B-aligned) */
#define Z8_BHC_A1A_WS_BYTES         66560u
#define Z8_BHC_FULL_WS_MIN_BYTES    376832u /* Covers 576x384 NV12 + 3x 16-row L1 BGR + alignment */

/* Scratch operating modes */
#define Z8_BHC_MODE_NONE            0u
#define Z8_BHC_MODE_FULL_NV12_L1    1u
#define Z8_BHC_MODE_COMPACT_A1A_L1  2u

/* Status codes */
#define Z8_BHC_OK                   0
#define Z8_BHC_ERR_BAD_ARG         (-1)
#define Z8_BHC_ERR_SCRATCH_SMALL   (-2)
#define Z8_BHC_ERR_NO_L0           (-3)
#define Z8_BHC_ERR_TEAR_SKIP       (-4)

/* Snapshot of Display Layer 0 geometry + seqlock sequence */
typedef struct z8_bhc_l0_snap {
    uint32_t tap_seq;
    uint32_t l0_w;
    uint32_t l0_h;
    uint32_t cv_fid;
    int32_t  cv_w;
    int32_t  cv_h;
} z8_bhc_l0_snap_t;

/* Clamped Layer 0 source ROI in pixel coordinates */
typedef struct z8_bhc_src_roi {
    int32_t src_x0;
    int32_t src_y0;
    int32_t src_w;
    int32_t src_h;
} z8_bhc_src_roi_t;

/* Crop request parameters */
typedef struct z8_bhc_req {
    /* Crop ROI in 384x256 CV coordinates (supports 1.0x..3.33x+ and odd/even boundaries).
     * If use_direct_l0_roi != 0, direct_roi is used verbatim (still clamped to L0 bounds). */
    int32_t  cv_x0;
    int32_t  cv_y0;
    int32_t  cv_w;
    int32_t  cv_h;
    uint32_t dst_w;            /* 384, 480, or 576 */
    uint32_t dst_h;            /* 256, 320, or 384 */
    uint32_t strip_h;          /* 8 (default) or 16; 0 selects Z8_BHC_DEFAULT_STRIP_H (8) */
    uint32_t max_retries;      /* 1..3; 0 selects Z8_BHC_MAX_RETRIES (3) */
    uint32_t use_direct_l0_roi;
    z8_bhc_src_roi_t direct_roi;
} z8_bhc_req_t;

/* Per-frame crop result & microsecond breakdown */
typedef struct z8_bhc_result {
    uint32_t tap_seq;           /* Verified consistent even L0 tap sequence */
    uint32_t cv_fid;            /* Paired SubjectDb / Layer 0 source frame_id */
    uint32_t l0_w;
    uint32_t l0_h;
    z8_bhc_src_roi_t src_roi;   /* Actual clamped Layer 0 ROI used */
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t strip_h;
    uint32_t n_strips;
    uint32_t mode_used;         /* Z8_BHC_MODE_FULL_NV12_L1 or Z8_BHC_MODE_COMPACT_A1A_L1 */
    uint32_t attempts_used;     /* 1..3 */
    uint32_t retries_used;      /* attempts_used - 1 */
    uint32_t tear_events;       /* Mid-frame strip tears observed before success/skip */
    uint32_t odd_seq_events;    /* Transient odd seqlock / snapshot misses observed */
    uint32_t max_strip_hold_us; /* Peak single-strip POOL_MUTEX hold (us) */
    uint32_t avg_strip_hold_us; /* Amortized mean single-strip POOL_MUTEX hold (us) */
    uint32_t phase_a_us;        /* Total Phase A NV12 copy time across attempts (us) */
    uint32_t phase_b_conv_us;   /* Total Phase B NEON NV12->BGR+luma time (us) */
    uint32_t phase_b_burst_us;  /* Total Phase B 64B NEON Normal-NC burst time (us) */
    uint32_t flush_us;          /* Trailing DCache CIVAC time (us) */
    uint32_t total_us;          /* End-to-end crop wall time (us) */
    uint64_t luma_sum;          /* Exact 64-bit sum of all dst_w * dst_h Y samples */
    uint8_t  frame_luma;        /* Exact (uint8_t)(luma_sum / (dst_w * dst_h)), 0 err vs scalar */
    uint8_t  _pad[3];
} z8_bhc_result_t;

/* Dependency-injected platform / firmware operations (bare-metal EL1 or Host test harness) */
typedef struct z8_bird_hd_crop_ops {
    void *user;
    /* Lock-free L0 seqlock snapshot (matches z8_fp_bird_snapshot_l0). Returns 1 on valid even seq. */
    int (*snapshot_l0)(void *user, z8_bhc_l0_snap_t *out_snap);
    /* Phase A mutex-guarded NV12 strip copier (matches z8_fp_bird_copy_strip_nv12_hd).
     * Must acquire POOL_MUTEX, verify l0_tap.seq == expect_tap_seq before & after copying NV12
     * strip into cached out_y/out_uv, unlock POOL_MUTEX, and report hold time in *out_hold_us. */
    int (*copy_strip_nv12)(
        void     *user,
        uint32_t  expect_tap_seq,
        int32_t   src_x0,
        int32_t   src_y0,
        int32_t   src_w,
        int32_t   src_h,
        uint32_t  dst_w,
        uint32_t  dst_h,
        int32_t   strip_y0,
        int32_t   strip_h,
        uint8_t  *out_y,
        uint8_t  *out_uv,
        uint32_t *out_hold_us
    );
    /* Optional: clean+invalidate Normal-NC/DSP destination buffer once after Phase B completes */
    void (*dcache_civac)(void *user, void *addr, uint32_t bytes);
    /* Optional: monotonic microsecond clock for telemetry breakdown */
    uint64_t (*now_us)(void *user);
    /* Optional: bounded cooperative pause/yield between retries (e.g. wait past odd seqlock) */
    void (*yield_retry)(void *user, uint32_t attempt_idx, int was_odd_seq);
} z8_bird_hd_crop_ops_t;

/* ============================================================================
 * Dedicated NEON Kernels (z8_bird_hd_crop_neon.c)
 * Strictly caller-saved v0..v7 only, 0 FP, 0 vector stack spills, 0 .data/.bss
 * ============================================================================ */

/* Drop-in ABI-identical equivalent to j8_nfp_hil z8_nv12_strip_to_bgr_planar_neon */
void z8_nv12_strip_to_bgr_planar_neon(
    const uint8_t *y_strip,
    const uint8_t *uv_strip,
    uint32_t       w,
    uint32_t       h,
    uint8_t       *dst_b,
    uint8_t       *dst_g,
    uint8_t       *dst_r
);

/* Fused 2-row NEON NV12 -> BGR planar + exact in-register uint64_t Y luma_sum accumulator
 * (reuses loaded v0.16b via uaddlv h0, v0.16b — ZERO extra memory reads, 0 luma error!) */
uint64_t z8_nv12_strip_to_bgr_planar_luma_neon(
    const uint8_t *y_strip,
    const uint8_t *uv_strip,
    uint32_t       w,
    uint32_t       h,
    uint8_t       *dst_b,
    uint8_t       *dst_g,
    uint8_t       *dst_r
);

/* Drop-in ABI-identical equivalent to j8_nfp_hil z8_memcpy64_nc_neon (v0..v3 only) */
void z8_memcpy64_nc_neon(void *dst, const void *src, uint32_t bytes);

/* ============================================================================
 * Pure-Scalar EL1 Control & Geometry API (z8_bird_hd_crop.c, -mgeneral-regs-only -Oz)
 * ============================================================================ */

/* Returns 1 if (dst_w, dst_h) is one of {384x256, 480x320, 576x384} and strip_h in {8, 16}. */
int z8_bhc_validate_dims(uint32_t dst_w, uint32_t dst_h, uint32_t strip_h);

/* Minimum scratch bytes (including 64B alignment headroom) for Mode 1 (full_nv12=1) or Mode 2 (0). */
uint32_t z8_bhc_required_scratch_bytes(
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t strip_h,
    int      full_nv12_decoupled
);

/* Maps 384x256 CV crop ROI into clamped Layer 0 pixel coordinates (handles 1.0x..3.33x & odd coords). */
void z8_bhc_compute_src_roi(
    int32_t           cv_x0,
    int32_t           cv_y0,
    int32_t           cv_w,
    int32_t           cv_h,
    uint32_t          l0_w,
    uint32_t          l0_h,
    z8_bhc_src_roi_t *out_roi
);

/* Clamps an already-computed Layer 0 ROI safely to [0..l0_w-2] x [0..l0_h-2] with w,h >= 2. */
void z8_bhc_clamp_src_roi(
    const z8_bhc_src_roi_t *in_roi,
    uint32_t                l0_w,
    uint32_t                l0_h,
    z8_bhc_src_roi_t       *out_roi
);

/* Pure-integer NV12 strip nearest-neighbor sampler matching z8_faceprio_worker.c:8288-8309.
 * Safe for odd/even src_x0, src_y0, src_w, src_h and right/bottom frame boundaries. */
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
);

/* Two-phase decoupled L1-NEON Bird HD crop entrypoint.
 * Writes planar BGR [3, dst_h, dst_w] to bgr_dst (Mode 0 Slot 3 or Mode 3 Normal-NC Arena).
 * Returns Z8_BHC_OK (0) on a 100% consistent tear-free frame, or negative Z8_BHC_ERR_* code. */
int z8_bird_hd_crop_frame(
    const z8_bird_hd_crop_ops_t *ops,
    const z8_bhc_req_t          *req,
    uint8_t                     *cached_scratch,
    uint32_t                     scratch_bytes,
    uint8_t                     *bgr_dst,
    z8_bhc_result_t             *out_res
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_BIRD_HD_CROP_H */
