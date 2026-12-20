/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 — Unified Async Hybrid AF Telemetry & Per-Window Error Delta ABI ('ASY1' @ 0x0A11722D00).
 *
 * Pure freestanding C11 header (zero writable ROM state, zero FP/SIMD/LL-SC).
 * Sits cleanly in boot-zeroed static DRAM 0x0A11722D00..0x0A11722DFF (exact 256 B),
 * strictly after P0BD (0x0A11722900..0x0A11722CFF) with zero overlap.
 */
#ifndef Z8_ASYNC_AF_TELEM_H
#define Z8_ASYNC_AF_TELEM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_ASY1_STATE_VA        UINT64_C(0x0A11722D00)
#define Z8_ASY1_MAGIC           0x31595341u /* 'ASY1' */
#define Z8_ASY1_VERSION         1u

typedef struct z8_async_af_telem {
    /* +0x00..+0x1F (32 B): Header + Hook B1 -> FC2Z Top-of-Funnel (j4) */
    uint32_t magic;                     /* +0x00: 'ASY1' */
    uint32_t version;                   /* +0x04: 1 */
    uint32_t asy_flags;                 /* +0x08: runtime capability bits */
    uint32_t ppl_b1_hook_calls;         /* +0x0C: Stage 1 - B1 hook calls (non-bypass) */
    uint32_t ppl_b1_non_shadow_calls;   /* +0x10: Stage 2 - B1 calls allowed to mutate AF */
    uint32_t ppl_fc2z_b1_entries;       /* +0x14: Stage 3 - entries into z8_fc2z_b1_apply */
    uint32_t ppl_fc2z_b1_mbox_valid;    /* +0x18: Stage 4 - active FC2Z mailbox snapshot ok */
    uint32_t ppl_fc2z_b1_age_ok;        /* +0x1C: Stage 5 - frame age within [-2..max_age] */

    /* +0x20..+0x5F (64 B): Birds Async Hybrid AF Counters */
    uint32_t bird_stale_drops;          /* +0x20: Hook B1 rejected stale Core 2 mailbox */
    uint32_t bird_eye_fallbacks;        /* +0x24: Subject-priority Eye -> Head/Body fallback */
    uint32_t bird_strict_eye_vetoes;    /* +0x28: Isolated/unconfirmed eye vetoed */
    uint32_t bird_real_nn_frames;       /* +0x2C: Fresh Core 2 / IPU0 NN published frames */
    uint32_t bird_pred_hold_frames;     /* +0x30: Bounded temporal hold/predicted frames */
    uint32_t bird_load_shed_skips;      /* +0x34: Auxiliary Core 2 load-shed skips */
    uint32_t bird_ewma_total_us;        /* +0x38: EWMA crop + C2 + dec duration (us) */
    uint32_t bird_b1_real_nn_applied;   /* +0x3C: Hook B1 applied fresh NN eye/rescue */
    uint32_t bird_b1_pred_hold_seen;    /* +0x40: Hook B1 observed hold-only mailbox */
    uint32_t bird_c2_err_count;         /* +0x44: Exact Birds-only Core 2 error count */
    uint32_t bird_subj_confirm_vetoes;  /* +0x48: Subject-level unconfirmed twig vetoes (j3) */
    uint32_t bird_confirmed_streak;     /* +0x4C: Live real-bird confirmation streak 0..16 */
    uint32_t bird_b1_caseb_entries;     /* +0x50: Hook B1 Bird Case B entries (native + B1) (j7) */
    uint32_t bird_b1_nonbird_skips;     /* +0x54: Hook B1 Bird Case B non-bird skips (j7) */
    uint32_t bird_b1_last_meta;         /* +0x58: [7:0]=age,[15:8]=st|aux<<4,[23:16]=slot|cstk<<4,[31:24]=act (j7) */
    uint32_t bird_b1_last_confs;        /* +0x5C: [15:0]=max_hb_conf, [31:16]=c2_top_score (j7) */

    /* +0x60..+0xBF (96 B): People Async Split-Frame 3-Engine & GalleryV2 Bundle Guard */
    uint32_t ppl_stale_fc2z_drops;      /* +0x60: Stale FC2Z boxes rejected (age > 2) */
    uint32_t ppl_stale_body_drops;      /* +0x64: Stale BODYNP probes rejected (> 200 ms) */
    uint32_t ppl_load_shed_body_defers; /* +0x68: BODYNP deferred to keep tick <= 33.3 ms */
    uint32_t ppl_load_shed_fnp_defers;  /* +0x6C: FACENP deferred/decimated under 2P load */
    uint32_t ppl_over_33ms_frames;      /* +0x70: Ticks exceeding 33.33 ms budget */
    uint32_t ppl_all3_same_frame;       /* +0x74: Ticks running all 3 engines same frame */
    uint32_t ppl_real_nn_frames;        /* +0x78: Ticks with fresh FACE_C2 / FACENP NN hit */
    uint32_t ppl_pred_hold_frames;      /* +0x7C: Ticks holding trusted VIP via BODYNP/coast */
    uint32_t ppl_c2_err_count;          /* +0x80: Exact People-only Core 2 error count */
    uint32_t ppl_split_phase;           /* +0x84: Split-frame scheduler phase */
    uint32_t ppl_bundle_mismatch_flags; /* +0x88: GalleryV2 composite bundle mismatch bits */
    uint32_t ppl_valid_masks_packed;    /* +0x8C: [7:0]=fn, [15:8]=a1a, [23:16]=land5 */
    uint32_t ppl_facenp_fp_loaded;      /* +0x90: Loaded FACENP CRC32 */
    uint32_t ppl_a1a_fp_loaded;         /* +0x94: Loaded A1A CRC32 */
    uint32_t ppl_land5_fp_loaded;       /* +0x98: Loaded LAND5 CRC32 */
    uint32_t ppl_ewma_tick_us;          /* +0x9C: EWMA People worker tick duration (us) */
    uint32_t ppl_competing_strict_cnt;  /* +0xA0: Competing-person strict-dual reverts */
    uint32_t ppl_trusted_hold_cnt;      /* +0xA4: Trusted-track conditional holds */
    uint32_t ppl_fc2z_b1_rescues;       /* +0xA8: Stage 8a - Hook B1 FACE_C2 RC1/blur rescues */
    uint32_t ppl_fc2z_b1_eye_refines;   /* +0xAC: Stage 8b - Hook B1 FACE_C2 eye refinements */
    uint32_t ppl_fc2z_b1_geom_rejects;  /* +0xB0: Stage 7b - Hook B1 FACE_C2 eye geom rejects */
    uint32_t ppl_fc2z_b1_subj_matched;  /* +0xB4: Stage 6  - subject matched (Path A/B) */
    uint32_t ppl_fc2z_b1_geom_ok;       /* +0xB8: Stage 7a - eye geometry validated */
    uint32_t ppl_fc2z_b1_drop_packed;   /* +0xBC: [7:0]=native_eye [15:8]=non_human [23:16]=age_drop [31:24]=no_match */

    /* +0xC0..+0xFF (64 B): Auto V5 HD (M1U480_V3 56ch ARM64 Decoder) Telemetry */
    uint32_t auto_hd_frames_ok;         /* +0xC0 */
    uint32_t auto_hd_frames_err;        /* +0xC4 */
    uint32_t auto_hd_last_dec_us;       /* +0xC8: ARM64 56ch decode duration (us) */
    uint32_t auto_hd_last_crop_us;      /* +0xCC: Layer 0 480x320 crop duration (us) */
    uint32_t auto_hd_last_raw_cands;    /* +0xD0: [15:0]=ani_raw, [31:16]=veh_raw */
    uint32_t auto_hd_last_ani_counts;   /* +0xD4: [15:0]=std, [31:16]=low */
    uint32_t auto_hd_last_veh_counts;   /* +0xD8: [15:0]=std, [31:16]=low */
    uint32_t auto_hd_in_dims;           /* +0xDC: [15:0]=in_w, [31:16]=in_h */
    uint32_t auto_hd_l0_used;           /* +0xE0: 1 if native Layer 0 HD fed M1U480 */
    uint32_t auto_hd_stale_drops;       /* +0xE4 */
    uint32_t auto_hd_last_infer_us;     /* +0xE8: Core 2 Slot 36 inference time (us) */
    uint32_t auto_hd_last_burst_us;     /* +0xEC: 64B NEON NC burst copy duration (us) (j4) */
    uint32_t auto_hd_tear_skips;        /* +0xF0: Soft-skip count replacing 195 ms 384 fallback (j4) */
    uint32_t auto_hd_out_mode;          /* +0xF4: 0=staged_l1, 1=direct, 2=staged_full (j4) */
    uint32_t auto_hd_ws_bytes;          /* +0xF8: Allocated Pool 0 workspace bytes (j4) */
    uint32_t _auto_res0;                /* +0xFC */
} z8_async_af_telem_t;

_Static_assert(sizeof(z8_async_af_telem_t) == 256u, "z8_async_af_telem_t must be exact 256 B");

/* Lossless 32-entry Per-Frame Auto V5 HD E2E Latency & Stage Breakdown Ring ('AHD1' @ 0x0A11722E00).
 * Sits in verified free static DRAM 0x0A11722E00..0x0A1172363F (2,112 B, strictly < 0x0A11724400). */
#define Z8_AHD1_RING_VA         UINT64_C(0x0A11722E00)
#define Z8_AHD1_MAGIC           0x31444841u /* 'AHD1' */
#define Z8_AHD1_VERSION         1u
#define Z8_AHD1_CAP             32u

#define Z8_AHD1_FLAG_L0_USED        (1u << 0)
#define Z8_AHD1_FLAG_NEON_USED      (1u << 1)
#define Z8_AHD1_FLAG_FALLBACK_384   (1u << 2)
#define Z8_AHD1_FLAG_STRIP_RETRIED  (1u << 3)
#define Z8_AHD1_FLAG_SPIKE_GT20MS   (1u << 4)
#define Z8_AHD1_FLAG_CACHED_SCRATCH (1u << 5)
#define Z8_AHD1_FLAG_STAGED_L1      (1u << 6)
#define Z8_AHD1_FLAG_STAGED_FULL    (1u << 7)

typedef struct z8_ahd1_frame_entry {
    uint32_t seq;            /* +0x00: Slot 36 M1 seq */
    uint32_t flags;          /* +0x04: Z8_AHD1_FLAG_* */
    uint32_t crop_total_us;  /* +0x08: total m1_prepare_hd_mode3_input duration */
    uint32_t crop_copy_us;   /* +0x0C: cumulative strip DMA/copy duration */
    uint32_t crop_conv_us;   /* +0x10: cumulative NEON/scalar NV12->BGR duration */
    uint32_t crop_flush_us;  /* +0x14: D-cache clean duration */
    uint32_t max_strip_us;   /* +0x18: max single strip wall duration (preemption detector) */
    uint32_t max_hold_us;    /* +0x1C: max POOL_MUTEX hold duration reported by copy_strip */
    uint32_t infer_us;       /* +0x20: paired Core 2 DSP round-trip for this seq */
    uint32_t dec_us;         /* +0x24: paired ARM64 56ch decode for this seq */
    uint32_t e2e_us;         /* +0x28: crop_total_us + infer_us + dec_us (same-frame E2E!) */
    uint32_t l0_tap_seq;     /* +0x2C: Layer 0 tap seq latched at crop start */
    uint16_t ani_std;        /* +0x30 */
    uint16_t ani_low;        /* +0x32 */
    uint16_t veh_std;        /* +0x34 */
    uint16_t veh_low;        /* +0x36 */
    uint16_t ani_raw;        /* +0x38 */
    uint16_t veh_raw;        /* +0x3A */
    uint16_t strips_ok;      /* +0x3C */
    uint16_t fail_strip_idx; /* +0x3E: strip idx on fail/retry, else 0xFFFF */
} z8_ahd1_frame_entry_t;

typedef struct z8_ahd1_ring {
    uint32_t magic;                 /* +0x00: 'AHD1' */
    uint32_t version;               /* +0x04: 1 */
    uint32_t write_idx;             /* +0x08: next ring slot (monotonic) */
    uint32_t total_frames;          /* +0x0C: committed E2E frames */
    uint32_t spikes_gt20ms;         /* +0x10: frames with crop_total_us > 20000 */
    uint32_t l0_fallback_cnt;       /* +0x14: frames that fell back to 384x256 */
    uint32_t l0_strip_retry_cnt;    /* +0x18: strip retries on 60Hz L0 seq flip */
    uint32_t pending_seq;           /* +0x1C: inflight M1 seq awaiting complete */
    uint32_t pending_crop_total_us; /* +0x20 */
    uint32_t pending_crop_copy_us;  /* +0x24 */
    uint32_t pending_crop_conv_us;  /* +0x28 */
    uint32_t pending_crop_flush_us; /* +0x2C */
    uint32_t pending_max_strip_us;  /* +0x30 */
    uint32_t pending_max_hold_us;   /* +0x34 */
    uint32_t pending_l0_tap_seq;    /* +0x38 */
    uint32_t pending_meta;          /* +0x3C: [7:0]=flags, [15:8]=strips_ok, [31:16]=fail_idx */
    z8_ahd1_frame_entry_t entries[Z8_AHD1_CAP];
} z8_ahd1_ring_t;

_Static_assert(sizeof(z8_ahd1_frame_entry_t) == 64u, "z8_ahd1_frame_entry_t must be 64 B");
_Static_assert(sizeof(z8_ahd1_ring_t) == 64u + 32u * 64u, "z8_ahd1_ring_t must be 2112 B");
_Static_assert((Z8_AHD1_RING_VA + sizeof(z8_ahd1_ring_t)) <= UINT64_C(0x0A11724400),
               "AHD1 must fit strictly before HIL1 @ 0x0A11724400");

static inline volatile z8_ahd1_ring_t *z8_ahd1_get(void) {
#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BODYNP_HOST_TEST) && !defined(Z8_BHAF_HOST_TEST) && !defined(Z8_M1_ARM64_HOST_TEST) && !defined(V71R7_HOST_TEST) && !defined(Z8_FP_HOST_TEST)
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) {
        return (volatile z8_ahd1_ring_t *)0;
    }
    volatile z8_ahd1_ring_t *r = (volatile z8_ahd1_ring_t *)(uintptr_t)Z8_AHD1_RING_VA;
    if (r->magic != Z8_AHD1_MAGIC || r->version != Z8_AHD1_VERSION) {
        volatile uint32_t *w = (volatile uint32_t *)r;
        for (uint32_t i = 0u; i < (uint32_t)(sizeof(z8_ahd1_ring_t) / 4u); ++i) w[i] = 0u;
        r->version = Z8_AHD1_VERSION;
        r->magic   = Z8_AHD1_MAGIC;
    }
    return r;
#else
    return (volatile z8_ahd1_ring_t *)0;
#endif
}

/* Optional card-reload epoch notifier (returns 0 in standalone clean builds;
 * can be overridden externally for automated card-refresh notifications). */
uint32_t z8_c2_req_reload_epoch(char *out_drive, char *out_name, uint32_t name_cap);

static inline volatile z8_async_af_telem_t *z8_asy1_get(void) {
#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BODYNP_HOST_TEST) && !defined(Z8_BHAF_HOST_TEST) && !defined(Z8_M1_ARM64_HOST_TEST) && !defined(V71R7_HOST_TEST) && !defined(Z8_FP_HOST_TEST)
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) {
        return (volatile z8_async_af_telem_t *)0;
    }
    volatile z8_async_af_telem_t *a = (volatile z8_async_af_telem_t *)(uintptr_t)Z8_ASY1_STATE_VA;
    if (a->magic != Z8_ASY1_MAGIC || a->version != Z8_ASY1_VERSION) {
        volatile uint32_t *w = (volatile uint32_t *)a;
        for (uint32_t i = 0u; i < 64u; ++i) w[i] = 0u;
        a->version = Z8_ASY1_VERSION;
        a->magic   = Z8_ASY1_MAGIC;
    }
    return a;
#else
    return (volatile z8_async_af_telem_t *)0;
#endif
}

#ifdef __cplusplus
}
#endif

#endif /* Z8_ASYNC_AF_TELEM_H */
