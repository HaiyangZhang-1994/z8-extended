/* SPDX-License-Identifier: GPL-3.0-only
 * Read-only DRAM Per-Stage / Per-Slot Photo Performance Telemetry ('FPT1', 256 B).
 *
 * Lives at 0xA1171FF00..0xA1171FFFF inside boot-cleared DRAM tail gap
 * (strictly disjoint from FPF2 @ 0xA1171FD00 and HIL1 @ 0xA11724400).
 *
 * Hardware safety:
 *   - Accessed EXCLUSIVELY via plain aligned 32-bit loads/stores (ZERO LL/SC,
 *     ZERO CAS, ZERO fetch_add on uncached 0x0A... DRAM).
 *   - Zero ABI impact on filmsim_runtime_context (9544 B) or Z8HdfAsyncTelem ('HDA1', 256 B).
 */
#ifndef Z8_PHOTO_PERF_TELEM_H
#define Z8_PHOTO_PERF_TELEM_H

#include <stddef.h>
#include <stdint.h>

#include "../../../../core/include/z8_af_photo_layout.h"
#define Z8_PHOTO_PERF_VA Z8_NF_PHOTO_TELEM_VA
#define Z8_PHOTO_PERF_MAGIC     UINT32_C(0x31545046) /* 'FPT1' */
#define Z8_PHOTO_PERF_VERSION   1u

/* Bitmask values for nfsp_last_main_flags / hda_last_main_flags */
#define Z8_FPT_FLAG_MAIN_HDF_XM6    (1u << 0)
#define Z8_FPT_FLAG_MAIN_GRAIN_XM6  (1u << 1)
#define Z8_FPT_FLAG_MAIN_FUSED      (1u << 2)
#define Z8_FPT_FLAG_MAIN_ARM_FB     (1u << 3)
#define Z8_FPT_FLAG_MAIN_COPY_RETRY (1u << 4)
#define Z8_FPT_FLAG_SLOT_Y_STRADDLE (1u << 5)

typedef struct {
    uint32_t magic;                  /* +0x00: 'FPT1' */
    uint32_t version;                /* +0x04: 1 */
    uint32_t struct_bytes;           /* +0x08: 256 */
    uint32_t seq;                    /* +0x0C: monotonic update counter */

    /* Routing counters (photo_hooks.c) */
    uint32_t route_nfsp_jpg_only;    /* +0x10: Single-JPG routed to NFSP */
    uint32_t route_nfsp_rawjpg_off;  /* +0x14: RAW+JPG (raw_apply==OFF) routed to NFSP */
    uint32_t route_nfsp_other;       /* +0x18: RAW+JPG (raw_apply!=OFF), RAW-only, HIF10 -> NFSP */
    uint32_t route_hda_overflow;     /* +0x1C: NFSP busy/failed -> overflowed cleanly to HDA1 */

    /* WYSIWYG / XM6 arbitration (z8_xm6_bridge.c) */
    uint32_t wysiwyg_burst_skips;    /* +0x20: Preview XM6 fast-skipped (0ms) while still_in_flight */
    uint32_t fused_med_large_ok;     /* +0x24: Fused HDF+Grain blur>=5 XM6 completions */
    uint32_t nfsp_oob_direct_copy;   /* +0x28: NFSP source outside Core0 IOMMU -> direct shadow copy */
    uint32_t nfsp_xm6_main_ok;       /* +0x2C: NFSP main plane graded via XM6 */

    /* NFSP per-shot stage timings & main breakdown */
    uint32_t nfsp_xm6_main_fused;    /* +0x30: NFSP main plane used fused HDF+Grain */
    uint32_t nfsp_arm_main_fb;       /* +0x34: NFSP main plane fell back to ARM */
    uint32_t nfsp_last_main_flags;   /* +0x38: Z8_FPT_FLAG_* */
    uint32_t nfsp_last_xm6_err;      /* +0x3C: last XM6 err if main fell back */
    uint32_t nfsp_last_copy_us;      /* +0x40: last NFSP source->shadow copy_rows us */
    uint32_t nfsp_last_clean_us;     /* +0x44: last NFSP D-cache clean us */
    uint32_t nfsp_last_xm6_us;       /* +0x48: last NFSP total XM6 us */
    uint32_t nfsp_last_arm_us;       /* +0x4C: last NFSP ARM fallback us */
    uint32_t nfsp_last_total_us;     /* +0x50: last NFSP worker total us */
    uint32_t nfsp_max_total_us;      /* +0x54: peak NFSP worker total us */
    uint32_t nfsp_last_src_y_hi;     /* +0x58: upper 32b of main source.y_address */
    uint32_t nfsp_last_src_y_lo;     /* +0x5C: lower 32b of main source.y_address */

    /* HDA1 P1 slot/IOMMU/main-vs-thumb/stage breakdown */
    uint32_t hda_spacer_retries;     /* +0x60: 512 MiB boundary spacer-retry successes */
    uint32_t hda_non_straddle_picks; /* +0x64: FREE-slot picks avoiding 512 MiB Y-straddle */
    uint32_t hda_main_xm6_ok;        /* +0x68: HDA1 main plane graded via XM6 */
    uint32_t hda_main_xm6_fused;     /* +0x6C: HDA1 main plane used fused HDF+Grain */
    uint32_t hda_main_arm_fb;        /* +0x70: HDA1 main plane fell back to ARM (not masked by thumb) */
    uint32_t hda_thumb_xm6_ok;       /* +0x74: HDA1 thumb plane graded via XM6 */
    uint32_t hda_last_slot_idx;      /* +0x78: last HDA1 slot index used */
    uint32_t hda_last_main_flags;    /* +0x7C: Z8_FPT_FLAG_* */
    uint32_t hda_last_copy_us;       /* +0x80: last HDA1 hook snapshot copy us */
    uint32_t hda_last_clean_us;      /* +0x84: last HDA1 hook D-cache clean us */
    uint32_t hda_last_hash_us;       /* +0x88: last HDA1 stock coding-stream capture hash us */
    uint32_t hda_last_match_us;      /* +0x8C: last HDA1 match_stock file verify us */
    uint32_t hda_last_encode_us;     /* +0x90: last HDA1 HW JPEG encode us */
    uint32_t hda_last_io_us;         /* +0x94: last HDA1 file write+verify+swap us */
    uint32_t hda_pb_match_aborts;    /* +0x98: HDA1 match_stock/encode early aborts on Playback */
    uint32_t review_wait_count;      /* +0x9C: Auto Review bounded waits entered */
    uint32_t review_last_wait_us;    /* +0xA0: last Auto Review wait duration us */
    uint32_t review_max_wait_us;     /* +0xA4: peak Auto Review wait duration us */
    uint32_t nfsp_last_wait_begin_us;/* +0xA8: last z8_np_begin_nfsp slot-acquire wait us */
    uint32_t nfsp_max_wait_begin_us; /* +0xAC: peak z8_np_begin_nfsp slot-acquire wait us */
    uint32_t reserved[20];           /* +0xB0..+0xFF: zero-reserved to exact 256 B */
} Z8PhotoPerfTelem;

_Static_assert(sizeof(Z8PhotoPerfTelem) == 256u, "Z8PhotoPerfTelem must be 256 B");

_Static_assert(Z8_PHOTO_PERF_VA + sizeof(Z8PhotoPerfTelem) <= Z8_NF_BHAF_STATE_VA,
               "FPT1 overlaps BHAF");

#if defined(FILMSIM_HOST_TEST) || defined(V71R7_HOST_TEST)
__attribute__((weak)) Z8PhotoPerfTelem g_z8_photo_perf_host;
static inline volatile Z8PhotoPerfTelem *z8_photo_perf_telem(void)
{
    return &g_z8_photo_perf_host;
}
#else
static inline volatile Z8PhotoPerfTelem *z8_photo_perf_telem(void)
{
    return (volatile Z8PhotoPerfTelem *)(uintptr_t)Z8_PHOTO_PERF_VA;
}
#endif

static inline void z8_fpt_touch(volatile Z8PhotoPerfTelem *t)
{
    if (__atomic_load_n(&t->magic, __ATOMIC_RELAXED) != Z8_PHOTO_PERF_MAGIC) {
        __atomic_store_n(&t->version, Z8_PHOTO_PERF_VERSION, __ATOMIC_RELAXED);
        __atomic_store_n(&t->struct_bytes, (uint32_t)sizeof(Z8PhotoPerfTelem), __ATOMIC_RELAXED);
        __atomic_store_n(&t->magic, Z8_PHOTO_PERF_MAGIC, __ATOMIC_RELEASE);
    }
    uint32_t s = __atomic_load_n(&t->seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&t->seq, s, __ATOMIC_RELEASE);
}

static inline void z8_fpt_inc(volatile uint32_t *field)
{
    uint32_t v = __atomic_load_n(field, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(field, v, __ATOMIC_RELAXED);
}

static inline void z8_fpt_set(volatile uint32_t *field, uint32_t val)
{
    __atomic_store_n(field, val, __ATOMIC_RELAXED);
}

static inline void z8_fpt_max(volatile uint32_t *field, uint32_t val)
{
    if (val > __atomic_load_n(field, __ATOMIC_RELAXED)) {
        __atomic_store_n(field, val, __ATOMIC_RELAXED);
    }
}

static inline uint32_t z8_fpt_clamp_us(uint64_t dt_us)
{
    return (dt_us > UINT32_MAX) ? UINT32_MAX : (uint32_t)dt_us;
}

#endif /* Z8_PHOTO_PERF_TELEM_H */
