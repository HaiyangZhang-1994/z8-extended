/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / V71.7 Pure-EL1)
 * All-in-One r5 Probe Coordinator (AI Hub Async Hot-Loader + 1-Shot IPU Snapshot +
 * Relocated Subject Policy P1-P4 + Mode-Aware Face Backend Telemetry).
 *
 * Bare-metal build flags (strict scalar EL1 contract):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Hard Pure-EL1 invariants:
 *   - ZERO writable .data / .bss in ROM (all state in 0x0A11724C00 / 5000 / 5200).
 *   - ZERO FP, ZERO SIMD, ZERO Q-spills, ZERO ARMv8.2+, ZERO Split LL/SC.
 *   - 100% opt-in: empty card leaves IPU 744 stock, snapshot/L2 trace disarmed, policy disabled.
 */

#include "z8_ai_hub_abi.h"
#include "z8_ai_async_loader.h"
#include "z8_ipu_oneshot_snap.h"
#include "z8_subject_policy_v2_abi.h"
#include "z8_af_b1_abi.h"
#include "z8_facenp_abi.h"
#include "z8_l2_ring_trace_abi.h"
#include "z8_allinone_probe.h"
#include "z8_ai_ui_abi.h"
#include "z8_diag_d1.h"
#ifndef Z8_AI_HUB_HOST_TEST
#include "z8_xm6_c2_probe.h"
#include "z8_faceprio_worker.h"
#include "z8_nf_shared.h"
#include "z8_enroll_hud_card.h"
#include "z8_p0_ux_bridge.h"
#endif

/* ============================================================================
 * 1. Bare-Metal Helpers & Fixed DRAM Accessors (Zero ROM Globals)
 * ============================================================================ */

/* hub->snap_reserved[] coordinator slot indices */
#define AIO_SRES_PEND_MODEL   0u /* Target model ID requested by SNAP*.REQ (0 = none) */
#define AIO_SRES_DEFER_STATE  1u /* 0=none, 1=wait PCNNP744 commit, 2=wait IPU reboot */
#define AIO_SRES_REBOOT_CD    2u /* Post-reboot settle countdown ticks (~100 ms)      */
#define AIO_SRES_QUEUE_MASK   3u /* Bitmask of queued AI Hub slots (bits 0..3)        */
#define AIO_SRES_QUEUE_DRIVE  4u /* Drive letter ('A'/'B') for queued slots           */

static inline int aio_in_valid_dram(uint64_t addr, uint64_t bytes) {
    if (addr >= Z8_AI_UNCACHED_RAM_START && addr < Z8_AI_UNCACHED_RAM_END &&
        bytes <= (Z8_AI_UNCACHED_RAM_END - addr)) {
        return 1;
    }
    if (addr >= Z8_AI_CACHED_RAM_START && addr < Z8_AI_CACHED_RAM_END &&
        bytes <= (Z8_AI_CACHED_RAM_END - addr)) {
        return 1;
    }
    return 0;
}

static void aio_make_fen_path(char out[64], char drv, const char *name) {
    out[0] = (drv == 'B' || drv == 'b') ? 'B' : 'A';
    out[1] = ':';
    out[2] = '\\';
    out[3] = 'F'; out[4] = 'W'; out[5] = 'E'; out[6] = 'X'; out[7] = 'T';
    out[8] = '\\';
    uint32_t at = 9u;
    while (name && *name && at < 63u) {
        out[at++] = *name++;
    }
    out[at] = '\0';
}

#ifdef Z8_AI_HUB_HOST_TEST

typedef struct z8_aio_host_env {
    Z8AiHubState              *hub;
    z8_subject_policy_state_t *pol;
    z8_l2_ring_trace_t        *l2t;
    const z8_ai_loader_ops_t  *loader_ops;
    const z8_ipu_snap_ops_t   *snap_ops;
    const z8_subject_db_t     *subject_db;
    void                      *snap_buf;
    uint32_t                   snap_buf_cap;
    int32_t                    cv_w;
    int32_t                    cv_h;
    int                        slot13_unused;
    uint8_t                    ipu_ready;
    int                      (*file_exists)(void *user, char drv, const char *name);
    void                    *(*heap_alloc)(void *user, uint32_t bytes, uint32_t flags);
    void                      *user;
    /* r10-ultimate optional extensions (trailing fields keep r8/r9 host tests 100% compat!) */
    Z8AfB1State               *afb1;
    z8_faceprio_state_t       *fp;
} z8_aio_host_env_t;

static z8_aio_host_env_t g_aio_host_env;

void z8_allinone_set_host_env(const z8_aio_host_env_t *env) {
    g_aio_host_env = *env;
}

static inline volatile Z8AiHubState *aio_hub(void) {
    return (volatile Z8AiHubState *)g_aio_host_env.hub;
}
static inline volatile z8_subject_policy_state_t *aio_pol(void) {
    return (volatile z8_subject_policy_state_t *)g_aio_host_env.pol;
}
static inline volatile z8_l2_ring_trace_t *aio_l2t(void) {
    return (volatile z8_l2_ring_trace_t *)g_aio_host_env.l2t;
}
static inline volatile Z8AfB1State *aio_afb1(void) {
    return (volatile Z8AfB1State *)g_aio_host_env.afb1;
}
static inline volatile z8_faceprio_state_t *aio_fp(void) {
    return (volatile z8_faceprio_state_t *)g_aio_host_env.fp;
}
static inline const z8_ai_loader_ops_t *aio_loader_ops(void) {
    return g_aio_host_env.loader_ops;
}
static inline const z8_ipu_snap_ops_t *aio_snap_ops(void) {
    return g_aio_host_env.snap_ops;
}
static inline void *aio_heap_alloc(uint32_t bytes, uint32_t flags) {
    return g_aio_host_env.heap_alloc ? g_aio_host_env.heap_alloc(g_aio_host_env.user, bytes, flags) : (void *)0;
}
static int aio_file_exists(char drv, const char *name) {
    return g_aio_host_env.file_exists ? g_aio_host_env.file_exists(g_aio_host_env.user, drv, name) : 0;
}
static int aio_slot13_is_unused(void) {
    return g_aio_host_env.slot13_unused ? 1 : 0;
}
static void *aio_snap_buf(void) {
    return g_aio_host_env.snap_buf;
}
static uint32_t aio_snap_buf_cap(void) {
    return g_aio_host_env.snap_buf_cap;
}
static uint8_t aio_ipu_ready(void) {
    return g_aio_host_env.ipu_ready;
}
static void aio_get_cv_dims(int32_t *out_w, int32_t *out_h) {
    *out_w = (g_aio_host_env.cv_w > 0) ? g_aio_host_env.cv_w : 384;
    *out_h = (g_aio_host_env.cv_h > 0) ? g_aio_host_env.cv_h : 256;
}
static const z8_subject_db_t *aio_get_subject_db(void) {
    return g_aio_host_env.subject_db;
}

#else /* Bare-metal Nikon Z8 C3.11 EL1 */

#define AIO_FN(addr, type) ((type)(uintptr_t)(addr))

#define AIO_ROM_CARD_OPEN  AIO_FN(Z8_ROM_FN_CARD_OPEN_VA,  int32_t (*)(const char *, uint32_t, uint32_t))
#define AIO_ROM_CARD_CLOSE AIO_FN(Z8_ROM_FN_CARD_CLOSE_VA, uint32_t (*)(int32_t))
#define AIO_ROM_HEAP_ALLOC AIO_FN(Z8_ROM_FN_HEAP_ALLOC_VA, void *(*)(uint32_t, uint32_t))

static inline volatile Z8AiHubState *aio_hub(void) {
    return (volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
}

static inline volatile z8_subject_policy_state_t *aio_pol(void) {
    return (volatile z8_subject_policy_state_t *)(uintptr_t)Z8_SUBJ_POLICY_STATE_VA;
}

static inline volatile z8_l2_ring_trace_t *aio_l2t(void) {
    return (volatile z8_l2_ring_trace_t *)(uintptr_t)Z8_L2_TRACE_VA;
}

static inline volatile Z8AfB1State *aio_afb1(void) {
    return (volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
}

static inline volatile z8_faceprio_state_t *aio_fp(void) {
    return (volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
}

static inline const z8_ai_loader_ops_t *aio_loader_ops(void) {
    return (const z8_ai_loader_ops_t *)0;
}

static inline const z8_ipu_snap_ops_t *aio_snap_ops(void) {
    return (const z8_ipu_snap_ops_t *)0;
}

static inline void *aio_heap_alloc(uint32_t bytes, uint32_t flags) {
    return AIO_ROM_HEAP_ALLOC(bytes, flags);
}

static int aio_file_exists(char drv, const char *name) {
    char path[64];
    aio_make_fen_path(path, drv, name);
    int32_t fd = AIO_ROM_CARD_OPEN(path, 0u, 0x20u);
    if (fd >= 0 && (uint32_t)fd != 0x7FFF0000u) {
        (void)AIO_ROM_CARD_CLOSE(fd);
        return 1;
    }
    return 0;
}

static int aio_slot13_is_unused(void) {
    uintptr_t loaded_va = (uintptr_t)(Z8_IPU_PCNNP_STATUS_TBL_VA +
                                      (uint64_t)Z8_IPU_PCNNP770_INDEX * 20ULL + 16ULL);
    return (*(const volatile uint32_t *)loaded_va == 0u) ? 1 : 0;
}

static inline void *aio_snap_buf(void) {
    return (void *)(uintptr_t)Z8_IPU_SNAP_SLOT13_TAIL_VA;
}

static inline uint32_t aio_snap_buf_cap(void) {
    return Z8_IPU_SNAP_SLOT13_TAIL_BYTES;
}

static inline uint8_t aio_ipu_ready(void) {
    return *(const volatile uint8_t *)(uintptr_t)Z8_IPU_READY_FLAG_VA;
}

static void aio_get_cv_dims(int32_t *out_w, int32_t *out_h) {
    int16_t sw = *(const volatile int16_t *)(uintptr_t)(Z8_DRAM_SS_FRAME_RECT + 4u);
    int16_t sh = *(const volatile int16_t *)(uintptr_t)(Z8_DRAM_SS_FRAME_RECT + 6u);
    if (sw >= 64 && sw <= 4096 && sh >= 64 && sh <= 4096) {
        *out_w = (int32_t)sw;
        *out_h = (int32_t)sh;
        return;
    }
    int16_t cw = *(const volatile int16_t *)(uintptr_t)(Z8_DRAM_CV_COORD_CTX + 0x20u);
    int16_t ch = *(const volatile int16_t *)(uintptr_t)(Z8_DRAM_CV_COORD_CTX + 0x22u);
    if (cw >= 64 && cw <= 4096 && ch >= 64 && ch <= 4096) {
        *out_w = (int32_t)cw;
        *out_h = (int32_t)ch;
        return;
    }
    *out_w = 384;
    *out_h = 256;
}

static const z8_subject_db_t *aio_get_subject_db(void) {
    uint64_t p = *(const volatile uint64_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
    if ((p & 7ULL) != 0ULL) {
        return (const z8_subject_db_t *)0;
    }
    if (!aio_in_valid_dram(p, (uint64_t)sizeof(z8_subject_db_t))) {
        return (const z8_subject_db_t *)0;
    }
    return (const z8_subject_db_t *)(uintptr_t)p;
}

#endif /* Z8_AI_HUB_HOST_TEST */

static uint32_t aio_rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ============================================================================
 * 2. Opt-In SUBJPOL.CFG Parser (Binary 'ZSP1' 32B OR Plain ASCII key=value)
 * ============================================================================ */

static int aio_match_key(const uint8_t *line, uint32_t len, const char *key, uint32_t *val_out) {
    uint32_t klen = 0u;
    while (key[klen] != '\0') klen++;
    if (len <= klen + 1u) return 0;
    for (uint32_t i = 0u; i < klen; ++i) {
        uint8_t c = line[i];
        if (c >= (uint8_t)'A' && c <= (uint8_t)'Z') c = (uint8_t)(c + 32u);
        if (c != (uint8_t)key[i]) return 0;
    }
    uint32_t i = klen;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= len || line[i] != '=') return 0;
    i++;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= len) return 0;

    uint32_t base = 10u;
    if (i + 1u < len && line[i] == '0' && (line[i + 1u] == 'x' || line[i + 1u] == 'X')) {
        base = 16u;
        i += 2u;
    }
    uint32_t v = 0u;
    int any = 0;
    while (i < len) {
        uint8_t c = line[i++];
        uint32_t d = 99u;
        if (c >= (uint8_t)'0' && c <= (uint8_t)'9') d = (uint32_t)(c - (uint8_t)'0');
        else if (base == 16u && c >= (uint8_t)'a' && c <= (uint8_t)'f') d = 10u + (uint32_t)(c - (uint8_t)'a');
        else if (base == 16u && c >= (uint8_t)'A' && c <= (uint8_t)'F') d = 10u + (uint32_t)(c - (uint8_t)'A');
        else break;
        v = v * base + d;
        any = 1;
    }
    if (!any) return 0;
    *val_out = v;
    return 1;
}

static void aio_apply_subjpol_cfg(
    volatile z8_subject_policy_state_t *pol,
    volatile Z8AfB1State               *afb1,
    const uint8_t                      *buf,
    uint32_t                            got
) {
    /* Reset to clean defaults before applying card config */
    z8_subject_policy_init_defaults(pol);
    if (afb1) {
        uint64_t anchor = (uint64_t)(uintptr_t)afb1;
        pol->reserved[0] = (uint32_t)(anchor & 0xFFFFFFFFULL);
        pol->reserved[1] = (uint32_t)(anchor >> 32);
    }
    if (!buf || got == 0u) {
        return;
    }

    /* Format A: Compact 32-byte binary header ('ZSP1') — 100% v1 backward compatible */
    if (got >= 32u && aio_rd_u32_le(buf) == Z8_SUBJ_POLICY_MAGIC &&
        aio_rd_u32_le(buf + 4u) == Z8_SUBJ_POLICY_VERSION) {
        uint32_t en    = aio_rd_u32_le(buf + 8u);
        uint32_t prof  = aio_rd_u32_le(buf + 12u);
        uint32_t fmask = aio_rd_u32_le(buf + 16u);
        uint32_t flg   = aio_rd_u32_le(buf + 20u);
        uint32_t coast = aio_rd_u32_le(buf + 24u);
        uint32_t pan   = aio_rd_u32_le(buf + 28u);

        pol->profile      = (prof <= (uint32_t)Z8_POL_PROFILE_FOREGROUND) ? prof : (uint32_t)Z8_POL_PROFILE_STOCK;
        pol->feature_mask = fmask & Z8_POL_V2_FEAT_ALL;
        if (flg != 0u)   pol->flags = flg;
        if (coast != 0u && coast <= 120u) pol->coast_max_frames = coast;
        if (pan != 0u && pan <= 2048u)    pol->pan_shift_thresh_q12 = pan;
        __atomic_store_n(&pol->enabled, en ? 1u : 0u, __ATOMIC_RELEASE);
        return;
    }

    /* Format B: Plain ASCII key=value lines (v1 + v2 Policy + Hook B1 keys, or single digit '0'..'4') */
    z8_pol_v2_ext_t *v2 = (z8_pol_v2_ext_t *)(uintptr_t)&pol->reserved[0];
    uint32_t enabled_set = 0u;
    uint32_t enabled_val = 1u;
    uint32_t pos = 0u;
    while (pos < got) {
        while (pos < got && (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r' || buf[pos] == '\n')) {
            pos++;
        }
        if (pos >= got) break;
        uint32_t start = pos;
        while (pos < got && buf[pos] != '\r' && buf[pos] != '\n') {
            pos++;
        }
        uint32_t llen = pos - start;
        if (llen == 0u || buf[start] == '#') continue;

        /* Single-character shorthand '0'..'4' sets profile and enables policy */
        if (llen == 1u && buf[start] >= (uint8_t)'0' && buf[start] <= (uint8_t)'4') {
            pol->profile = (uint32_t)(buf[start] - (uint8_t)'0');
            continue;
        }
        uint32_t v = 0u;
        if (aio_match_key(buf + start, llen, "enabled", &v)) {
            enabled_set = 1u;
            enabled_val = v ? 1u : 0u;
        } else if (aio_match_key(buf + start, llen, "profile", &v)) {
            if (v <= (uint32_t)Z8_POL_PROFILE_FOREGROUND) pol->profile = v;
        } else if (aio_match_key(buf + start, llen, "feature_mask", &v)) {
            pol->feature_mask = v & Z8_POL_V2_FEAT_ALL;
        } else if (aio_match_key(buf + start, llen, "flags", &v)) {
            if (v != 0u) pol->flags = v;
        } else if (aio_match_key(buf + start, llen, "coast_max_frames", &v)) {
            if (v >= 1u && v <= 120u) pol->coast_max_frames = v;
        } else if (aio_match_key(buf + start, llen, "pan_shift_thresh_q12", &v)) {
            if (v >= 1u && v <= 2048u) pol->pan_shift_thresh_q12 = v;
        } else if (aio_match_key(buf + start, llen, "hyst_margin_pct", &v)) {
            if (v >= 1u && v <= 200u) pol->hyst_margin_pct = v;
        } else if (aio_match_key(buf + start, llen, "normal_confirm_frames", &v)) {
            if (v >= 1u && v <= 60u) pol->normal_confirm_frames = v;
        } else if (aio_match_key(buf + start, llen, "decoy_confirm_frames", &v)) {
            if (v >= 1u && v <= 120u) pol->decoy_confirm_frames = v;
        } else if (aio_match_key(buf + start, llen, "pan_confirm_frames", &v)) {
            if (v >= 1u && v <= 30u) pol->pan_confirm_frames = v;
        } else if (aio_match_key(buf + start, llen, "part_downgrade_frames", &v)) {
            if (v >= 1u && v <= 30u) pol->part_downgrade_frames = v;
        } else if (aio_match_key(buf + start, llen, "depth_jump_bins", &v)) {
            if (v >= 1u && v <= 29u) v2->depth_jump_bins = v;
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_enabled", &v)) {
            __atomic_store_n(&afb1->enabled, v ? 1u : 0u, __ATOMIC_RELEASE);
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_feature_mask", &v)) {
            afb1->feature_mask = (v & Z8_B1_FEAT_ALL) |
                                 (afb1->feature_mask & Z8_AF_STRATEGY_MASK);
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_flags", &v)) {
            if (v != 0u) afb1->flags = v;
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_shadow_only", &v)) {
            if (v != 0u) afb1->flags |= Z8_B1_FLAG_SHADOW_ONLY;
            else         afb1->flags &= ~Z8_B1_FLAG_SHADOW_ONLY;
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_body_shrink_pct", &v)) {
            if (v >= 55u && v <= 100u) afb1->body_shrink_pct = (uint16_t)v;
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_head_shrink_pct", &v)) {
            if (v >= 65u && v <= 100u) afb1->head_shrink_pct = (uint16_t)v;
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_depth_gap_bins", &v)) {
            if (v >= 1u && v <= 29u) afb1->depth_gap_bins = (uint16_t)v;
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_min_roi_px", &v)) {
            if (v >= 4u && v <= 64u) afb1->min_roi_px = (uint16_t)v;
        } else if (afb1 && aio_match_key(buf + start, llen, "b1_coast_cap_ms", &v)) {
            if (v >= 100u && v <= 1000u) afb1->coast_cap_us = v * 1000u;
        }
    }
    __atomic_store_n(&pol->enabled, enabled_set ? enabled_val : 1u, __ATOMIC_RELEASE);
}

static void aio_arm_aft1_from_cfg(
    volatile Z8AfB1State *afb1,
    const uint8_t        *buf,
    uint32_t              got
) {
    if (!afb1 || !aio_slot13_is_unused() || aio_snap_buf_cap() < Z8_AFT1_TOTAL_BYTES) {
        return;
    }
    void *ring_ptr = aio_snap_buf();
    if (!ring_ptr) {
        return;
    }
    uint32_t mode = 0u, stride = 1u, max_frames = Z8_AFT1_MAX_FRAMES;
    if (buf && got > 0u) {
        uint32_t pos = 0u;
        while (pos < got) {
            while (pos < got && (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r' || buf[pos] == '\n')) pos++;
            if (pos >= got) break;
            uint32_t start = pos;
            while (pos < got && buf[pos] != '\r' && buf[pos] != '\n') pos++;
            uint32_t llen = pos - start;
            if (llen == 0u || buf[start] == '#') continue;
            uint32_t v = 0u;
            if (aio_match_key(buf + start, llen, "mode", &v)) {
                if (v <= 1u) mode = v;
            } else if (aio_match_key(buf + start, llen, "stride", &v)) {
                if (v >= 1u && v <= 8u) stride = v;
            } else if (aio_match_key(buf + start, llen, "max_frames", &v)) {
                if (v >= 1u && v <= Z8_AFT1_MAX_FRAMES) max_frames = v;
            } else if (aio_match_key(buf + start, llen, "shadow_only", &v)) {
                if (v != 0u) afb1->flags |= Z8_B1_FLAG_SHADOW_ONLY;
            }
        }
    }
    z8_af_b1_arm_trace(afb1, (volatile z8_aft1_ring_t *)ring_ptr, mode, stride, max_frames);
}

static void aio_arm_snap_slot13(volatile Z8AiHubState *hub, uint32_t model_id) {
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC || model_id == 0u) {
        return;
    }
    if (!aio_slot13_is_unused()) {
        hub->snap_last_err = (uint32_t)Z8_AI_ERR_STAGING_UNAVAIL;
        return;
    }
    (void)z8_ipu_oneshot_arm(
        hub,
        aio_snap_buf(),
        aio_snap_buf_cap(),
        model_id,
        Z8_SNAP_FLAG_DEFER_CRC
    );
}

/* ============================================================================
 * 2b. Stage 6c-1 Zero-Heap L2 Ring Trace Lifecycle ('L2T1' @ 0x0A11725200)
 * ============================================================================ */

void z8_l2_trace_init_defaults(volatile z8_l2_ring_trace_t *tr) {
    if (!tr) return;
    __atomic_store_n(&tr->hdr.armed, 0u, __ATOMIC_RELEASE);
    volatile uint32_t *w = (volatile uint32_t *)&tr->hdr;
    for (uint32_t i = 0u; i < (sizeof(z8_l2_trace_hdr_t) / 4u); ++i) {
        w[i] = 0u;
    }
    tr->hdr.version           = Z8_L2_TRACE_VERSION;
    tr->hdr.state             = (uint32_t)Z8_L2T_STATE_DISARMED;
    tr->hdr.mode              = (uint32_t)Z8_L2T_MODE_ONESHOT_FREEZE;
    tr->hdr.wait_subject      = 1u;
    tr->hdr.stride            = 1u;
    tr->hdr.max_frames        = Z8_L2_TRACE_MAX_FRAMES;
    tr->hdr.last_written_slot = 0xFFFFFFFFu;
    __atomic_store_n(&tr->hdr.magic, Z8_L2_TRACE_MAGIC, __ATOMIC_RELEASE);
}

void z8_l2_trace_arm(
    volatile z8_l2_ring_trace_t *tr,
    uint32_t                     mode,
    uint32_t                     wait_subject,
    uint32_t                     stride,
    uint32_t                     max_frames
) {
    if (!tr) return;
    __atomic_store_n(&tr->hdr.armed, 0u, __ATOMIC_RELEASE);

    /* Zero header + frame ring cleanly while disarmed */
    volatile uint32_t *w = (volatile uint32_t *)tr;
    for (uint32_t i = 0u; i < (sizeof(z8_l2_ring_trace_t) / 4u); ++i) {
        w[i] = 0u;
    }

    if (mode > (uint32_t)Z8_L2T_MODE_ROLLING_RING) {
        mode = (uint32_t)Z8_L2T_MODE_ONESHOT_FREEZE;
    }
    if (stride < 1u) stride = 1u;
    if (stride > 8u) stride = 8u;
    if (max_frames < 1u || max_frames > Z8_L2_TRACE_MAX_FRAMES) {
        max_frames = Z8_L2_TRACE_MAX_FRAMES;
    }

    tr->hdr.version           = Z8_L2_TRACE_VERSION;
    tr->hdr.mode              = mode;
    tr->hdr.wait_subject      = wait_subject ? 1u : 0u;
    tr->hdr.stride            = stride;
    tr->hdr.max_frames        = max_frames;
    tr->hdr.last_written_slot = 0xFFFFFFFFu;
    tr->hdr.state             = wait_subject
                                ? (uint32_t)Z8_L2T_STATE_ARMED_WAIT
                                : (uint32_t)Z8_L2T_STATE_RECORDING;
    __atomic_store_n(&tr->hdr.magic, Z8_L2_TRACE_MAGIC, __ATOMIC_RELEASE);
    __atomic_store_n(&tr->hdr.armed, 1u, __ATOMIC_RELEASE);
}

void z8_l2_trace_disarm(volatile z8_l2_ring_trace_t *tr) {
    if (!tr || tr->hdr.magic != Z8_L2_TRACE_MAGIC) {
        return;
    }
    __atomic_store_n(&tr->hdr.armed, 0u, __ATOMIC_RELEASE);
    uint32_t st = __atomic_load_n(&tr->hdr.state, __ATOMIC_ACQUIRE);
    if (st == (uint32_t)Z8_L2T_STATE_ARMED_WAIT || st == (uint32_t)Z8_L2T_STATE_RECORDING) {
        __atomic_store_n(&tr->hdr.state, (uint32_t)Z8_L2T_STATE_STOPPED, __ATOMIC_RELEASE);
    }
}

void z8_l2_trace_finalize_crc(volatile z8_l2_ring_trace_t *tr) {
    if (!tr || tr->hdr.magic != Z8_L2_TRACE_MAGIC) {
        return;
    }
    if (__atomic_load_n(&tr->hdr.armed, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    uint32_t st = __atomic_load_n(&tr->hdr.state, __ATOMIC_ACQUIRE);
    if (st != (uint32_t)Z8_L2T_STATE_DONE && st != (uint32_t)Z8_L2T_STATE_STOPPED) {
        return;
    }
    if (tr->hdr.crc_ready != 0u) {
        return;
    }
    uint32_t cap = tr->hdr.max_frames;
    if (cap == 0u || cap > Z8_L2_TRACE_MAX_FRAMES) cap = Z8_L2_TRACE_MAX_FRAMES;
    uint32_t n = tr->hdr.frames_written;
    if (n > cap) n = cap;

    const uint8_t *fbytes = (const uint8_t *)(uintptr_t)&tr->frames[0];
    uint32_t fcrc = (n > 0u) ? z8_ai_crc32_buf(fbytes, n * Z8_L2_TRACE_FRAME_BYTES) : 0u;
    tr->hdr.frames_crc32 = fcrc;
    tr->hdr.crc_ready    = 1u;
    tr->hdr.header_crc32 = z8_ai_crc32_buf(
        (const uint8_t *)(uintptr_t)&tr->hdr,
        (uint32_t)offsetof(z8_l2_trace_hdr_t, header_crc32)
    );
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

void z8_l2_trace_arm_from_cfg(
    volatile z8_l2_ring_trace_t *tr,
    const uint8_t               *buf,
    uint32_t                     got
) {
    uint32_t mode         = (uint32_t)Z8_L2T_MODE_ONESHOT_FREEZE;
    uint32_t wait_subject = 1u;
    uint32_t stride       = 1u;
    uint32_t max_frames   = Z8_L2_TRACE_MAX_FRAMES;

    if (buf && got > 0u) {
        uint32_t pos = 0u;
        while (pos < got) {
            while (pos < got && (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r' || buf[pos] == '\n')) {
                pos++;
            }
            if (pos >= got) break;
            uint32_t start = pos;
            while (pos < got && buf[pos] != '\r' && buf[pos] != '\n') {
                pos++;
            }
            uint32_t llen = pos - start;
            if (llen == 0u || buf[start] == '#') continue;

            uint32_t v = 0u;
            if (aio_match_key(buf + start, llen, "mode", &v)) {
                if (v <= 1u) mode = v;
            } else if (aio_match_key(buf + start, llen, "wait_subject", &v)) {
                wait_subject = v ? 1u : 0u;
            } else if (aio_match_key(buf + start, llen, "stride", &v)) {
                if (v >= 1u && v <= 8u) stride = v;
            } else if (aio_match_key(buf + start, llen, "max_frames", &v)) {
                if (v >= 1u && v <= Z8_L2_TRACE_MAX_FRAMES) max_frames = v;
            }
        }
    }

    z8_l2_trace_arm(tr, mode, wait_subject, stride, max_frames);
}

/* ============================================================================
 * 3. Public Lifecycle Entrypoints (Boot Init, Card Load, Safe/Eject, Worker)
 * ============================================================================ */

/* Explicit priority load order (r9-allmodels):
 *   1. LAND5 (30 KB heap) -> commits immediately at boot
 *   2. FACE_A1A (107 KB heap) -> commits immediately at boot
 *   3. FACENP (849 KB DSP Slot 3, Core 2 quiesce only) -> commits <1s in People mode
 *   4. BIRD744 (1.54 MB IPU DRAM, MENU True Quiesce)
 *   5. PEOPLE700 (1.30 MB IPU DRAM, MENU True Quiesce)
 *   6. AIRPLANE754 (1.54 MB IPU DRAM, MENU True Quiesce)
 *   7. ANIMAL740 (1.17 MB IPU DRAM, MENU True Quiesce)
 *   8. VEHICLE750 (1.13 MB IPU DRAM, MENU True Quiesce)
 * NEVER clears bit `sid` on -BUSY or -QUIESCE_ABORT so repeated re-probes never drop slots. */
#ifndef Z8_AI_HUB_HOST_TEST
extern int live_dcf_burst_active(uint64_t now_us_in, uint32_t quiet_ms);
#endif

static int aio_burst_io_busy(void) {
#ifndef Z8_AI_HUB_HOST_TEST
    return live_dcf_burst_active(0u, 1500u);
#else
    return 0;
#endif
}

static uint32_t aio_try_start_next_queued(
    volatile Z8AiHubState *hub,
    uint32_t               qmask,
    char                   drive_letter
) {
    static const uint8_t k_load_order[Z8_AI_SLOT_MAX_ID] = {
        (uint8_t)Z8_AI_SLOT_FACE_LAND5,
        (uint8_t)Z8_AI_SLOT_FACE_A1A,
        (uint8_t)Z8_AI_SLOT_FACENP,
        (uint8_t)Z8_AI_SLOT_BIRDNP,
        (uint8_t)Z8_AI_SLOT_BIRD744,
        (uint8_t)Z8_AI_SLOT_PEOPLE700,
        (uint8_t)Z8_AI_SLOT_AIRPLANE754,
        (uint8_t)Z8_AI_SLOT_ANIMAL740,
        (uint8_t)Z8_AI_SLOT_VEHICLE750
    };
    const z8_ai_loader_ops_t *ops = aio_loader_ops();
    for (uint32_t i = 0u; i < (uint32_t)Z8_AI_SLOT_MAX_ID; ++i) {
        uint32_t sid = (uint32_t)k_load_order[i];
        if ((qmask & (1u << sid)) == 0u) {
            continue;
        }
        if (sid == (uint32_t)Z8_AI_SLOT_FACENP) {
            /* Already loaded as live FACENP ('Z8NP'): skip; reload if BIRDNP or wiped (0) by Video->Photo! */
            if (z8_ai_slot_get_state(hub, ops, Z8_AI_SLOT_FACENP) == Z8_AI_SLOT_COMMITTED &&
                z8_ai_slot3_active_magic(hub) == Z8_AI_MAGIC_FACENP) {
                qmask &= ~(1u << sid);
                continue;
            }
        } else if (sid == (uint32_t)Z8_AI_SLOT_BIRDNP) {
            /* Already loaded as live BIRDNP ('Z8BN'): skip; reload if FACENP or wiped (0)! */
            if (z8_ai_slot_get_state(hub, ops, Z8_AI_SLOT_BIRDNP) == Z8_AI_SLOT_COMMITTED &&
                z8_ai_slot3_active_magic(hub) == Z8_AI_MAGIC_BIRDNP) {
                qmask &= ~(1u << sid);
                continue;
            }
        } else if (z8_ai_slot_get_state(hub, ops, (z8_ai_slot_id_t)sid) == Z8_AI_SLOT_COMMITTED) {
            qmask &= ~(1u << sid);
            continue;
        }
        uint32_t start_flags = 0u;
        if (sid == (uint32_t)Z8_AI_SLOT_BIRD744 && aio_file_exists(drive_letter, "LARGE744.REQ")) {
            start_flags = Z8_AI_SFLAG_ALLOW_LARGE744 | Z8_AI_SFLAG_REBOOT_IPU_ON_COMMIT;
        }
        int rc = z8_ai_loader_start_slot(
            hub, ops,
            (z8_ai_slot_id_t)sid, drive_letter, 0u, start_flags
        );
        if (rc == 0) {
            qmask &= ~(1u << sid);
            break;
        }
        if (rc == -(int)Z8_AI_ERR_BUSY || rc == -(int)Z8_AI_ERR_QUIESCE_ABORT) {
            /* Transient busy / quiesce abort: keep qmask intact for retry on next tick! */
            break;
        }
        /* Permanent start error for this slot: drop bit and try next queued slot */
        qmask &= ~(1u << sid);
    }
    return qmask;
}

static void aio_clear_wave2_mbox(volatile Z8AfB1State *afb1) {
    if (!afb1) return;
    volatile uint32_t *w = (volatile uint32_t *)&afb1->wave2_mbox;
    uint32_t s = __atomic_load_n(&afb1->wave2_mbox.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&afb1->wave2_mbox.seq, (s + 1u) | 1u, __ATOMIC_RELEASE);
    for (uint32_t i = 1u; i < (uint32_t)(sizeof(z8_b1_wave2_mbox_t) / 4u); ++i) {
        w[i] = 0u;
    }
    afb1->wave2_mbox.group_id = -1;
    __atomic_store_n(&afb1->wave2_mbox.seq, 0u, __ATOMIC_RELEASE);
}

void z8_allinone_ensure_init(void) {
    volatile Z8AiHubState *hub = aio_hub();
    if (__atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) != Z8_AI_HUB_MAGIC) {
        /* Allocate 64 KiB 64B-aligned DMA bounce buffer ONCE (65,600 B <= 200 KiB cap) */
        uint32_t alloc_sz = Z8_AI_DMA_BOUNCE_BYTES + 64u;
        void *raw = aio_heap_alloc(alloc_sz, 0u);
        if (raw) {
            uintptr_t aligned = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
            if (z8_ai_hub_init(hub, (void *)aligned, Z8_AI_DMA_BOUNCE_BYTES) == 0) {
                hub->heap_used_bytes = alloc_sz;
            }
        }
    }

    volatile Z8AfB1State *afb1 = aio_afb1();
    if (afb1 && __atomic_load_n(&afb1->magic, __ATOMIC_ACQUIRE) != Z8_AF_B1_MAGIC) {
        z8_af_b1_init_defaults(afb1); /* enabled = 0u opt-in default */
    }

    volatile z8_subject_policy_state_t *pol = aio_pol();
    if (__atomic_load_n(&pol->magic, __ATOMIC_ACQUIRE) != Z8_SUBJ_POLICY_MAGIC) {
        z8_subject_policy_init_defaults(pol); /* enabled = 0u opt-in default */
    }
    if (afb1 && pol->magic == Z8_SUBJ_POLICY_MAGIC) {
        uint64_t anchor = (uint64_t)(uintptr_t)afb1;
        pol->reserved[0] = (uint32_t)(anchor & 0xFFFFFFFFULL);
        pol->reserved[1] = (uint32_t)(anchor >> 32);
    }

    volatile z8_l2_ring_trace_t *l2t = aio_l2t();
    if (__atomic_load_n(&l2t->hdr.magic, __ATOMIC_ACQUIRE) != Z8_L2_TRACE_MAGIC) {
        z8_l2_trace_init_defaults(l2t); /* armed = 0u opt-in default */
    }
}

void z8_allinone_on_safe_or_eject(void) {
    z8_allinone_ensure_init();

    volatile z8_l2_ring_trace_t *l2t = aio_l2t();
    if (l2t->hdr.magic == Z8_L2_TRACE_MAGIC) {
        z8_l2_trace_disarm(l2t);
    }

    volatile z8_subject_policy_state_t *pol = aio_pol();
    if (pol->magic == Z8_SUBJ_POLICY_MAGIC) {
        __atomic_store_n(&pol->enabled, 0u, __ATOMIC_RELEASE);
    }

    volatile Z8AfB1State *afb1 = aio_afb1();
    if (afb1 && afb1->magic == Z8_AF_B1_MAGIC) {
        __atomic_store_n(&afb1->enabled, 0u, __ATOMIC_RELEASE);
        z8_af_b1_disarm_trace(afb1);
        aio_clear_wave2_mbox(afb1);
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SLOT3_MAGIC] = 0u;
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SWAP_META]   = 0u;
    }

    volatile z8_faceprio_state_t *fp = aio_fp();
    if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
        fp->flags &= ~(Z8_FP_FLAG_BIRDNP_TAP | Z8_FP_FLAG_FACENP_V2_TAP);
    }

    volatile Z8AiHubState *hub = aio_hub();
    if (hub->magic == Z8_AI_HUB_MAGIC) {
        z8_ipu_oneshot_disarm(hub);
        hub->snap_reserved[AIO_SRES_PEND_MODEL]  = 0u;
        hub->snap_reserved[AIO_SRES_DEFER_STATE] = 0u;
        hub->snap_reserved[AIO_SRES_REBOOT_CD]   = 0u;
        hub->snap_reserved[AIO_SRES_QUEUE_MASK]  = 0u;
        (void)z8_ai_loader_request_rollback(hub, aio_loader_ops());
    }
#ifndef Z8_AI_HUB_HOST_TEST
    z8_xm6_c2_probe_reset_dormant();
    z8_ai_ui_reset_dormant();
#endif
}

void z8_allinone_apply_af_ui(
    uint32_t master_on,
    uint32_t preset,
    uint32_t pol_feat_mask,
    uint32_t b1_feat_mask,
    uint32_t wave2_on
) {
    z8_allinone_ensure_init();
    volatile z8_subject_policy_state_t *pol = aio_pol();
    volatile Z8AfB1State *afb1 = aio_afb1();
    uint32_t en = master_on ? 1u : 0u;
    uint32_t w2 = (en && wave2_on) ? 1u : 0u;
    if (preset >= Z8_AF_PRESET_COUNT) preset = Z8_AF_PRESET_BIRD;

    int cfg_ovr = 0;
#ifndef Z8_AI_HUB_HOST_TEST
    {
        volatile Z8AiUiState *ui_pre = z8_ai_ui_state();
        if (ui_pre && ui_pre->magic == Z8_AI_UI_STATE_MAGIC && ui_pre->af_cfg_override_active) {
            cfg_ovr = 1;
        }
    }
#endif
    uint32_t prof = Z8_POL_PROFILE_STOCK;
    if (preset == Z8_AF_PRESET_BIRD)          prof = Z8_POL_PROFILE_BIRD_ANIMAL;
    else if (preset == Z8_AF_PRESET_PORTRAIT) prof = Z8_POL_PROFILE_PEOPLE;
    else if (preset == Z8_AF_PRESET_SPORTS)   prof = Z8_POL_PROFILE_FOREGROUND;
    else if (preset == Z8_AF_PRESET_VEHICLE)  prof = Z8_POL_PROFILE_VEHICLE;
    else if (cfg_ovr && pol && pol->magic == Z8_SUBJ_POLICY_MAGIC) prof = pol->profile;

    if (pol && pol->magic == Z8_SUBJ_POLICY_MAGIC) {
        pol->profile      = prof;
        pol->feature_mask = pol_feat_mask & Z8_POL_V2_FEAT_ALL;
        __atomic_store_n(&pol->enabled, en, __ATOMIC_RELEASE);
    }
    if (afb1 && afb1->magic == Z8_AF_B1_MAGIC) {
        uint32_t bm = Z8_AF_EFFECTIVE_B1(preset, b1_feat_mask);
        if (w2) bm |= Z8_B1_FEAT_WAVE2_MBOX;
        else    bm &= ~Z8_B1_FEAT_WAVE2_MBOX;
        afb1->feature_mask = bm;
        /* r113 config unification: preserve z8_af_b1_init_defaults (body=68, head=100) across all presets
         * so real silicon matches offline cand_adapter.c bit-for-bit without clipping edge PDAF cells! */
        if (!(cfg_ovr && preset == Z8_AF_PRESET_CUSTOM)) {
            afb1->body_shrink_pct = 68u;
            afb1->head_shrink_pct = 100u;
        }
        uint32_t b1_en = (en && (bm & Z8_B1_FEAT_ALL) != 0u) ? 1u : 0u;
        __atomic_store_n(&afb1->enabled, b1_en, __ATOMIC_RELEASE);
        if (!w2) aio_clear_wave2_mbox(afb1);
    }
#ifndef Z8_AI_HUB_HOST_TEST
    volatile Z8AiUiState *ui = z8_ai_ui_state();
    if (ui && ui->magic == Z8_AI_UI_STATE_MAGIC) {
        __atomic_store_n(&ui->af_master_on, en, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->af_preset, preset, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->af_pol_feat_mask, pol_feat_mask & Z8_POL_V2_FEAT_ALL, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->af_b1_feat_mask, b1_feat_mask & Z8_AF_UI_MASK, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->af_wave2_on, wave2_on ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->af_b1_enabled, (en && (b1_feat_mask & Z8_B1_FEAT_ALL) != 0u) ? 1u : 0u, __ATOMIC_RELEASE);
    }
#endif
}

void z8_allinone_cfg_load(char drive_letter, z8_aio_read_small_fn read_small_file_fn) {
    z8_allinone_ensure_init();

    volatile Z8AfB1State *afb1 = aio_afb1();
    uint32_t prev_s3_magic = 0u, prev_s3_swaps = 0u, prev_bn_bytes = 0u;
    if (afb1 && afb1->magic == Z8_AF_B1_MAGIC) {
        prev_s3_magic = Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SLOT3_MAGIC];
        prev_s3_swaps = Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SLOT3_SWAPS];
        prev_bn_bytes = Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_BYTES];
    }
    if (afb1) {
        z8_af_b1_init_defaults(afb1);
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SLOT3_MAGIC]  = prev_s3_magic;
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SLOT3_SWAPS]  = prev_s3_swaps;
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_BYTES] = prev_bn_bytes;
    }

    /* 1. Opt-in Subject Policy v2 + Hook B1 (\FENESTRA\SUBJPOL.CFG); default disabled (0) */
    volatile z8_subject_policy_state_t *pol = aio_pol();
    z8_subject_policy_init_defaults(pol);
    if (afb1) {
        uint64_t anchor = (uint64_t)(uintptr_t)afb1;
        pol->reserved[0] = (uint32_t)(anchor & 0xFFFFFFFFULL);
        pol->reserved[1] = (uint32_t)(anchor >> 32);
    }
    if (read_small_file_fn) {
        int allow_subjpol_cfg = 0;
#ifdef Z8_AI_HUB_HOST_TEST
        allow_subjpol_cfg = 1;
#else
        /* r110: Ignore leftover legacy SUBJPOL.CFG unless SUBJPOL_FORCE.REQ is present so old
         * card configs never silently force-enable Bird Hook B1 and cause portrait AF hunting! */
        allow_subjpol_cfg = aio_file_exists(drive_letter, "SUBJPOL_FORCE.REQ");
#endif
        if (allow_subjpol_cfg) {
            char path[64];
            _Alignas(64) uint8_t cfg_buf[1024];
            for (uint32_t i = 0u; i < sizeof(cfg_buf); ++i) cfg_buf[i] = 0u;
            uint32_t got = 0u;
            aio_make_fen_path(path, drive_letter, "SUBJPOL.CFG");
            if (read_small_file_fn(path, cfg_buf, (uint32_t)sizeof(cfg_buf), &got) && got > 0u) {
                aio_apply_subjpol_cfg(pol, afb1, cfg_buf, got);
#ifndef Z8_AI_HUB_HOST_TEST
                z8_ai_ui_ensure_init();
                volatile Z8AiUiState *ui = z8_ai_ui_state();
                if (ui && ui->magic == Z8_AI_UI_STATE_MAGIC) {
                    ui->af_cfg_override_active = 1u;
                    ui->af_master_on           = pol->enabled ? 1u : 0u;
                    ui->af_preset              = Z8_AF_PRESET_CUSTOM;
                    ui->af_pol_feat_mask       = pol->feature_mask;
                    ui->af_b1_feat_mask        = afb1 ? afb1->feature_mask : 0u;
                    ui->af_b1_enabled          = afb1 ? (afb1->enabled ? 1u : 0u) : 0u;
                    ui->af_wave2_on            = (afb1 && (afb1->feature_mask & Z8_B1_FEAT_WAVE2_MBOX)) ? 1u : 0u;
                }
#endif
            }
        }
    }

    /* 1b. Opt-in Stage 6c-1 L2 Ring Trace (\FENESTRA\L2TRACE.REQ); default disarmed (0) */
    volatile z8_l2_ring_trace_t *l2t = aio_l2t();
    if (aio_file_exists(drive_letter, "L2TRACE.REQ")) {
        _Alignas(64) uint8_t l2_cfg[256];
        for (uint32_t i = 0u; i < sizeof(l2_cfg); ++i) l2_cfg[i] = 0u;
        uint32_t l2_got = 0u;
        if (read_small_file_fn) {
            char l2_path[64];
            aio_make_fen_path(l2_path, drive_letter, "L2TRACE.REQ");
            (void)read_small_file_fn(l2_path, l2_cfg, (uint32_t)sizeof(l2_cfg), &l2_got);
        }
        z8_l2_trace_arm_from_cfg(l2t, l2_cfg, l2_got);
    } else {
        z8_l2_trace_init_defaults(l2t);
    }

    volatile Z8AiHubState *hub = aio_hub();
    if (hub->magic != Z8_AI_HUB_MAGIC) {
        return;
    }

    /* Clear any stale rollback latch once a valid active card is mounted without SAFE.FLAG */
    if (hub->loader_state == Z8_AI_LDR_IDLE) {
        hub->safe_rollback_latched = 0u;
    }

    int has_facenp = aio_file_exists(drive_letter, "FACENP.BIN");
    int has_birdnp = aio_file_exists(drive_letter, "BIRDNP.BIN");
    int has_a1a    = aio_file_exists(drive_letter, "FACEMDL_A1A.BIN") ||
                     aio_file_exists(drive_letter, "FACEA1A.BIN");
    int has_land5  = aio_file_exists(drive_letter, "LAND5MDL.BIN");
    if (afb1) {
        uint32_t meta = Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SWAP_META] &
                        ~(Z8_B1_SWAP_META_HAS_FACENP | Z8_B1_SWAP_META_HAS_BIRDNP |
                          Z8_B1_SWAP_META_HAS_FACE_A1A | Z8_B1_SWAP_META_HAS_FACE_LAND5);
        if (has_facenp) meta |= Z8_B1_SWAP_META_HAS_FACENP;
        if (has_birdnp) meta |= Z8_B1_SWAP_META_HAS_BIRDNP;
        if (has_a1a)    meta |= Z8_B1_SWAP_META_HAS_FACE_A1A;
        if (has_land5)  meta |= Z8_B1_SWAP_META_HAS_FACE_LAND5;
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SWAP_META] = meta;
    }

#ifndef Z8_AI_HUB_HOST_TEST
    /* 1c. Skip legacy XM6PROBE/XM6REG1 whenever FACENP.BIN or BIRDNP.BIN is present on card */
    if (has_facenp || has_birdnp) {
        z8_xm6_c2_probe_reset_dormant();
    } else if (hub->loader_state == Z8_AI_LDR_IDLE) {
        (void)z8_xm6_c2_probe_load_from_card(drive_letter, read_small_file_fn);
    }
#endif

    /* 2. Detect opt-in 1-shot IPU snapshot trigger file (priority: 744 -> 754 -> 700 -> 740 -> 750) */
    uint32_t want_snap = 0u;
    if      (aio_file_exists(drive_letter, "SNAP744.REQ")) want_snap = 744u;
    else if (aio_file_exists(drive_letter, "SNAP754.REQ")) want_snap = 754u;
    else if (aio_file_exists(drive_letter, "SNAP700.REQ")) want_snap = 700u;
    else if (aio_file_exists(drive_letter, "SNAP740.REQ")) want_snap = 740u;
    else if (aio_file_exists(drive_letter, "SNAP750.REQ")) want_snap = 750u;

    /* 2b. Opt-in Read-Only 'AFT1' Shadow Trace (\FENESTRA\AFTRACE.REQ) at zero-heap-cost
     *     Z8_IPU_SNAP_SLOT13_TAIL_VA (0x0A0166C000). Skipped cleanly if SNAP*.REQ is present! */
    if (afb1) {
        if (want_snap == 0u && aio_file_exists(drive_letter, "AFTRACE.REQ")) {
            _Alignas(64) uint8_t af_cfg[256];
            for (uint32_t i = 0u; i < sizeof(af_cfg); ++i) af_cfg[i] = 0u;
            uint32_t af_got = 0u;
            if (read_small_file_fn) {
                char af_path[64];
                aio_make_fen_path(af_path, drive_letter, "AFTRACE.REQ");
                (void)read_small_file_fn(af_path, af_cfg, (uint32_t)sizeof(af_cfg), &af_got);
            }
            aio_arm_aft1_from_cfg(afb1, af_cfg, af_got);
        } else {
            z8_af_b1_disarm_trace(afb1);
            afb1->trace_buf_va    = 0ULL;
            afb1->trace_buf_bytes = 0u;
        }
    }

    /* 3. Build multi-slot queue (r10-ultimate: ALL 5 IPU PCNNP + FACENP/BIRDNP + A1A + LAND5):
     *    If ONLY BIRDNP.BIN (no FACENP.BIN) is present, load BIRDNP.BIN immediately at boot! */
    const z8_ai_loader_ops_t *lops = aio_loader_ops();
    uint32_t skip_mask = 0u;
    for (uint32_t sid = 0u; sid < (uint32_t)Z8_AI_SLOT_MAX_ID; ++sid) {
        if (sid == (uint32_t)Z8_AI_SLOT_FACENP) {
            if ((z8_ai_slot_get_state(hub, lops, Z8_AI_SLOT_FACENP) == Z8_AI_SLOT_COMMITTED &&
                 z8_ai_slot3_active_magic(hub) == Z8_AI_MAGIC_FACENP) ||
                (hub->loader_state != Z8_AI_LDR_IDLE &&
                 (hub->active_slot == Z8_AI_SLOT_FACENP || hub->active_slot == Z8_AI_SLOT_BIRDNP))) {
                skip_mask |= (1u << sid);
            }
        } else if (z8_ai_slot_get_state(hub, lops, (z8_ai_slot_id_t)sid) == Z8_AI_SLOT_COMMITTED ||
                   (hub->loader_state != Z8_AI_LDR_IDLE && hub->active_slot == sid)) {
            skip_mask |= (1u << sid);
        }
    }

    int allow_pcnnp = 1;
#ifndef Z8_AI_HUB_HOST_TEST
    {
        volatile Z8AiUiState *ui_chk = z8_ai_ui_state();
        int af_opt_on = (ui_chk && ui_chk->magic == Z8_AI_UI_STATE_MAGIC && ui_chk->af_master_on != 0u) ? 1 : 0;
        const volatile Z8NfControlState *nfc_chk = z8_nf_ctrl();
        int radar_on = (nfc_chk && nfc_chk->magic == Z8_NF_CTRL_MAGIC && !nfc_chk->safe_bypass &&
                        z8_nf_c2_word_bird_mdl(nfc_chk->reserved[Z8_NF_RES_C2_MENU_WORD]) == Z8_AF_BIRD_MDL_RADAR) ? 1 : 0;
        /* r110/k1: Keep Nikon's factory ROM IPU weights 100% untouched unless user explicitly
         * enabled AI AF Optimization or Bird Radar in menu, requested SNAP*.REQ, or PCNNP_FORCE.REQ! */
        allow_pcnnp = (af_opt_on || radar_on || want_snap != 0u || aio_file_exists(drive_letter, "PCNNP_FORCE.REQ")) ? 1 : 0;
    }
#endif

    uint32_t present_mask = 0u;
    if (allow_pcnnp &&
        (aio_file_exists(drive_letter, "PCNNP744.BIN") || aio_file_exists(drive_letter, "PCNNP74R.BIN"))) {
        present_mask |= (1u << Z8_AI_SLOT_BIRD744);
    }
    if (has_facenp) {
        /* If BirdNP is not already live in Slot 3, queue FACENP at boot */
        if (z8_ai_slot3_active_magic(hub) != Z8_AI_MAGIC_BIRDNP) {
            present_mask |= (1u << Z8_AI_SLOT_FACENP);
        }
    } else if (has_birdnp) {
        /* ONLY BIRDNP.BIN on card: load immediately at boot! */
        present_mask |= (1u << Z8_AI_SLOT_BIRDNP);
    }
    if (has_a1a)   present_mask |= (1u << Z8_AI_SLOT_FACE_A1A);
    if (has_land5) present_mask |= (1u << Z8_AI_SLOT_FACE_LAND5);
    if (allow_pcnnp && (hub->hub_flags & Z8_AI_HUB_FLAG_LARGE744_LOCKED) == 0u) {
        if (aio_file_exists(drive_letter, "PCNNP754.BIN")) present_mask |= (1u << Z8_AI_SLOT_AIRPLANE754);
        if (aio_file_exists(drive_letter, "PCNNP700.BIN")) present_mask |= (1u << Z8_AI_SLOT_PEOPLE700);
        if (aio_file_exists(drive_letter, "PCNNP740.BIN")) present_mask |= (1u << Z8_AI_SLOT_ANIMAL740);
        if (aio_file_exists(drive_letter, "PCNNP750.BIN")) present_mask |= (1u << Z8_AI_SLOT_VEHICLE750);
    }

    uint32_t qmask = (hub->snap_reserved[AIO_SRES_QUEUE_MASK] | present_mask) & ~skip_mask;

    hub->snap_reserved[AIO_SRES_QUEUE_DRIVE] = (uint32_t)(uint8_t)drive_letter;
    if (hub->loader_state == Z8_AI_LDR_IDLE) {
        qmask = aio_try_start_next_queued(hub, qmask, drive_letter);
    }
    hub->snap_reserved[AIO_SRES_QUEUE_MASK] = qmask;

    hub->snap_reserved[AIO_SRES_PEND_MODEL] = want_snap;
    if (want_snap == 0u) {
        hub->snap_reserved[AIO_SRES_DEFER_STATE] = 0u;
        hub->snap_reserved[AIO_SRES_REBOOT_CD]   = 0u;
        return;
    }

    int snap_sid = z8_ai_slot_for_ipu_model(want_snap);
    int snap_model_pending = 0;
    if (snap_sid >= 0 &&
        (present_mask & (1u << (uint32_t)snap_sid)) != 0u &&
        z8_ai_slot_get_state(hub, lops, (z8_ai_slot_id_t)snap_sid) != Z8_AI_SLOT_COMMITTED) {
        snap_model_pending = 1;
    }
    if (snap_model_pending) {
        /* Defer arming SNAP<id>.REQ until the matching IPU PCNNP<id>.BIN commits! */
        z8_ipu_oneshot_disarm(hub);
        hub->snap_reserved[AIO_SRES_DEFER_STATE] = 1u;
        hub->snap_reserved[AIO_SRES_REBOOT_CD]   = 0u;
        return;
    }

    /* No pending Bird 744 commit (Stage 2 stock 744 or Stage 5 bonus models): arm immediately! */
    if (hub->snap_reserved[AIO_SRES_DEFER_STATE] != 2u) {
        hub->snap_reserved[AIO_SRES_DEFER_STATE] = 0u;
        hub->snap_reserved[AIO_SRES_REBOOT_CD]   = 0u;
        aio_arm_snap_slot13(hub, want_snap);
    }
}

void z8_allinone_ensure_face_models_queued(char drive_letter) {
    z8_allinone_ensure_init();
    volatile Z8AiHubState *hub = aio_hub();
    if (hub->magic != Z8_AI_HUB_MAGIC) {
        return;
    }
    const z8_ai_loader_ops_t *lops = aio_loader_ops();
#ifndef Z8_AI_HUB_HOST_TEST
    /* Phase 1.1 Bug 1A / H7 self-heal: if safe_rollback_latched is stuck at 1 while loader is IDLE,
     * no slot is rolling back, and neither safe_bypass nor standby_quiesce is active, clear latch! */
    if (hub->safe_rollback_latched != 0u && !z8_diag_no_heal_req() &&
        !z8_nf_is_safe_bypass() &&
        __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_AI_STANDBY_QUIESCE_VA, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&hub->loader_state, __ATOMIC_ACQUIRE) == Z8_AI_LDR_IDLE) {
        int any_rb = 0;
        for (uint32_t i = 0u; i < (uint32_t)Z8_AI_SLOT_LEGACY_COUNT; ++i) {
            if (hub->slots[i].state == Z8_AI_SLOT_ROLLING_BACK || hub->slots[i].rollback_pending != 0u) {
                any_rb = 1;
                break;
            }
        }
        const volatile Z8AiExtSlotsState *ext = (const volatile Z8AiExtSlotsState *)(uintptr_t)Z8_AI_EXT_SLOTS_VA;
        if (!any_rb && __atomic_load_n(&ext->magic, __ATOMIC_ACQUIRE) == Z8_AI_EXT_SLOTS_MAGIC) {
            for (uint32_t i = 0u; i < Z8_AI_EXT_SLOT_COUNT; ++i) {
                if (ext->slots[i].state == Z8_AI_SLOT_ROLLING_BACK || ext->slots[i].rollback_pending != 0u) {
                    any_rb = 1;
                    break;
                }
            }
        }
        if (!any_rb) {
            __atomic_store_n(&hub->safe_rollback_latched, 0u, __ATOMIC_RELEASE);
            z8_diag_ev(Z8_DIAG_EV_HEAL_CLEAR_LATCH, 0xFFu, (uint32_t)(uint8_t)drive_letter,
                       hub->rollback_total, 0u);
        }
    }
#endif
    if (hub->safe_rollback_latched != 0u) {
        return;
    }
    uint32_t add_mask = 0u;
    if (z8_ai_slot_get_state(hub, lops, Z8_AI_SLOT_FACE_A1A) != Z8_AI_SLOT_COMMITTED &&
        (aio_file_exists(drive_letter, "FACEMDL_A1A.BIN") || aio_file_exists(drive_letter, "FACEA1A.BIN"))) {
        add_mask |= (1u << Z8_AI_SLOT_FACE_A1A);
    }
    if (z8_ai_slot_get_state(hub, lops, Z8_AI_SLOT_FACE_LAND5) != Z8_AI_SLOT_COMMITTED &&
        aio_file_exists(drive_letter, "LAND5MDL.BIN")) {
        add_mask |= (1u << Z8_AI_SLOT_FACE_LAND5);
    }
    if (z8_ai_slot3_active_magic(hub) != Z8_AI_MAGIC_FACENP &&
        aio_file_exists(drive_letter, "FACENP.BIN")) {
        add_mask |= (1u << Z8_AI_SLOT_FACENP);
    }
    if (add_mask != 0u) {
        hub->snap_reserved[AIO_SRES_QUEUE_DRIVE] = (uint32_t)(uint8_t)drive_letter;
        uint32_t qm = hub->snap_reserved[AIO_SRES_QUEUE_MASK] | add_mask;
        if (hub->loader_state == Z8_AI_LDR_IDLE) {
            qm = aio_try_start_next_queued(hub, qm, drive_letter);
        }
        hub->snap_reserved[AIO_SRES_QUEUE_MASK] = qm;
    }
}

void z8_allinone_worker_step(void) {
    z8_allinone_ensure_init();

    volatile Z8AiHubState *hub = aio_hub();
    if (hub->magic != Z8_AI_HUB_MAGIC) {
        return;
    }

    /* 0. Poll opt-in Core 2 HD Hybrid AF request (zero-cost when unarmed / absent) */
#if !defined(Z8_AI_HUB_HOST_TEST) && !defined(Z8_CONC_HOST_TEST) && !defined(V71R7_HOST_TEST)
    {
        extern void z8_bhaf_poll_hil_arm(void);
        z8_bhaf_poll_hil_arm();
    }
#endif

    /* 1. Step async streaming loader & True Quiesce commit/rollback (runs even under safe_bypass!
     *    Defer card-I/O chunk reads during active still burst drain; never defer commit/rollback.) */
    z8_ai_step_rc_t rc = Z8_AI_STEP_IDLE;
    int burst_defer_io = ((hub->loader_state == Z8_AI_LDR_OPENING ||
                           hub->loader_state == Z8_AI_LDR_STREAMING) &&
                          aio_burst_io_busy());
    if (!burst_defer_io) {
        rc = z8_ai_loader_step(hub, aio_loader_ops());
    }

    /* 1a. Track active DSP Slot 3 magic ('Z8NP' <-> 'Z8BN') & Wave 2 Layer 0 tap / CPU1 worker */
    volatile Z8AfB1State *afb1 = aio_afb1();
    uint32_t cur_s3_magic = z8_ai_slot3_active_magic(hub);
    if (afb1 && afb1->magic == Z8_AF_B1_MAGIC) {
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SLOT3_MAGIC] = cur_s3_magic;
        if (cur_s3_magic == Z8_AI_MAGIC_FACENP || cur_s3_magic == Z8_AI_MAGIC_BIRDNP) {
            uint32_t sm = Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SWAP_META];
            if (cur_s3_magic == Z8_AI_MAGIC_BIRDNP) {
                if ((sm & Z8_B1_SWAP_META_LAST_FACENP) != 0u) {
                    Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SLOT3_SWAPS]++;
                }
                sm = (sm & ~Z8_B1_SWAP_META_LAST_FACENP) | Z8_B1_SWAP_META_LAST_BIRDNP;
                Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_BIRDNP_BYTES] = hub->slots[Z8_AI_SLOT_FACENP].payload_bytes;
            } else {
                if ((sm & Z8_B1_SWAP_META_LAST_BIRDNP) != 0u) {
                    Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SLOT3_SWAPS]++;
                }
                sm = (sm & ~Z8_B1_SWAP_META_LAST_BIRDNP) | Z8_B1_SWAP_META_LAST_FACENP;
            }
            Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SWAP_META] = sm;
        }
        /* Synchronize Wave 2 Layer 0 tap flags & CPU1 worker liveness for BIRDNP / FACENP_V2 */
        volatile z8_faceprio_state_t *fp = aio_fp();
        if (cur_s3_magic == Z8_AI_MAGIC_BIRDNP && afb1->enabled != 0u &&
            (afb1->feature_mask & Z8_B1_FEAT_WAVE2_MBOX) != 0u) {
#ifndef Z8_AI_HUB_HOST_TEST
            (void)z8_faceprio_worker_start_once();
#endif
            if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
                fp->flags = (fp->flags | Z8_FP_FLAG_BIRDNP_TAP) & ~Z8_FP_FLAG_FACENP_V2_TAP;
            }
        } else if (cur_s3_magic == Z8_AI_MAGIC_FACENP && afb1->enabled != 0u &&
                   (afb1->feature_mask & Z8_B1_FEAT_WAVE2_MBOX) != 0u &&
                   hub->slots[Z8_AI_SLOT_FACENP].target_va != 0ULL &&
                   hub->slots[Z8_AI_SLOT_FACENP].payload_bytes >= Z8_FACENP_V2_CANON_TOTAL_BYTES) {
            const Z8FaceNpHeader *fh = (const Z8FaceNpHeader *)(uintptr_t)(
                hub->slots[Z8_AI_SLOT_FACENP].target_va +
                (uint64_t)hub->slots[Z8_AI_SLOT_FACENP].target_offset);
            if (fh->magic == Z8_FACENP_MAGIC && fh->version == Z8_FACENP_V2_VERSION &&
                (fh->flags & Z8_FACENP_V2_FLAG_HAS_LM5_HEAD) != 0u) {
#ifndef Z8_AI_HUB_HOST_TEST
                (void)z8_faceprio_worker_start_once();
#endif
                if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
                    fp->flags = (fp->flags | Z8_FP_FLAG_FACENP_V2_TAP) & ~Z8_FP_FLAG_BIRDNP_TAP;
                }
            } else if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
                fp->flags &= ~(Z8_FP_FLAG_BIRDNP_TAP | Z8_FP_FLAG_FACENP_V2_TAP);
            }
        } else if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
            fp->flags &= ~(Z8_FP_FLAG_BIRDNP_TAP | Z8_FP_FLAG_FACENP_V2_TAP);
        }
    }

    /* 1a. Live Bird744 Balanced <-> Radar menu switch (hot-reload while MENU True Quiesce is active) */
#ifndef Z8_AI_HUB_HOST_TEST
    if (hub->loader_state == Z8_AI_LDR_IDLE &&
        hub->safe_rollback_latched == 0u &&
        (hub->hub_flags & Z8_AI_HUB_FLAG_LARGE744_LOCKED) == 0u) {
        volatile Z8NfControlState *nfc_r = z8_nf_ctrl();
        if (nfc_r && __atomic_load_n(&nfc_r->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC &&
            __atomic_load_n(&nfc_r->safe_bypass, __ATOMIC_ACQUIRE) == 0u) {
            uint32_t c2w = __atomic_load_n(&nfc_r->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
            if ((c2w & Z8_NF_C2_BIT_BIRD_RELOAD) != 0u) {
                __atomic_store_n(&nfc_r->reserved[Z8_NF_RES_C2_MENU_WORD],
                                 c2w & ~Z8_NF_C2_BIT_BIRD_RELOAD, __ATOMIC_RELEASE);
                char rdrv = (char)(hub->snap_reserved[AIO_SRES_QUEUE_DRIVE] & 0xFFu);
                if (rdrv != 'A' && rdrv != 'B') {
                    rdrv = (__atomic_load_n(&nfc_r->active_drive, __ATOMIC_ACQUIRE) == 2u) ? 'B' : 'A';
                }
                hub->slots[Z8_AI_SLOT_BIRD744].state = Z8_AI_SLOT_EMPTY;
                hub->snap_reserved[AIO_SRES_QUEUE_MASK] |= (1u << Z8_AI_SLOT_BIRD744);
                hub->snap_reserved[AIO_SRES_QUEUE_DRIVE] = (uint32_t)(uint8_t)rdrv;
            }
        }
    }
#endif

    /* 1b. Advance queued opt-in slots once previous finishes (defer card I/O during still burst drain) */
    if (hub->loader_state == Z8_AI_LDR_IDLE &&
        hub->safe_rollback_latched == 0u &&
        hub->snap_reserved[AIO_SRES_QUEUE_MASK] != 0u &&
        !aio_burst_io_busy()) {
        uint32_t qmask = hub->snap_reserved[AIO_SRES_QUEUE_MASK];
        char qdrv = (char)(hub->snap_reserved[AIO_SRES_QUEUE_DRIVE] & 0xFFu);
        if (qdrv != 'A' && qdrv != 'B') {
#ifndef Z8_AI_HUB_HOST_TEST
            qdrv = (__atomic_load_n(&z8_nf_ctrl()->active_drive, __ATOMIC_ACQUIRE) == 2u) ? 'B' : 'A';
#else
            qdrv = 'A';
#endif
        }
        hub->snap_reserved[AIO_SRES_QUEUE_MASK] = aio_try_start_next_queued(hub, qmask, qdrv);
    }

    /* 2. Post-commit deferred 1-shot snapshot arming (for ANY of the 5 IPU PCNNP models!) */
    if (rc == Z8_AI_STEP_COMMITTED &&
        hub->snap_reserved[AIO_SRES_PEND_MODEL] != 0u &&
        hub->snap_reserved[AIO_SRES_DEFER_STATE] == 1u) {
        int snap_sid = z8_ai_slot_for_ipu_model(hub->snap_reserved[AIO_SRES_PEND_MODEL]);
        if (snap_sid >= 0 &&
            z8_ai_slot_get_state(hub, aio_loader_ops(), (z8_ai_slot_id_t)snap_sid) == Z8_AI_SLOT_COMMITTED) {
            uint32_t sfl = z8_ai_slot_get_flags(hub, aio_loader_ops(), (z8_ai_slot_id_t)snap_sid);
            if ((sfl & Z8_AI_SFLAG_REBOOT_IPU_ON_COMMIT) != 0u) {
                hub->snap_reserved[AIO_SRES_DEFER_STATE] = 2u;
                hub->snap_reserved[AIO_SRES_REBOOT_CD]   = 5u; /* ~100 ms + ipu_ready == 1 */
            } else {
                hub->snap_reserved[AIO_SRES_DEFER_STATE] = 0u;
                aio_arm_snap_slot13(hub, hub->snap_reserved[AIO_SRES_PEND_MODEL]);
            }
        }
    } else if (hub->snap_reserved[AIO_SRES_DEFER_STATE] == 2u) {
        uint8_t ipu_rdy = aio_ipu_ready();
        if (hub->snap_reserved[AIO_SRES_REBOOT_CD] > 0u) {
            hub->snap_reserved[AIO_SRES_REBOOT_CD]--;
        } else if (ipu_rdy == 1u) {
            hub->snap_reserved[AIO_SRES_DEFER_STATE] = 0u;
            aio_arm_snap_slot13(hub, hub->snap_reserved[AIO_SRES_PEND_MODEL]);
        }
    }

    /* 3. Finalize deferred 'IPS1' CRC32 outside the IPU completion thread */
    if (__atomic_load_n(&hub->snap_state, __ATOMIC_ACQUIRE) == Z8_SNAP_DONE &&
        hub->snap_crc_ready == 0u) {
        (void)z8_ipu_oneshot_finalize_crc(hub, aio_snap_ops());
    }

    /* 3b. Finalize deferred 'L2T1' CRC32 outside Hook Site A1 once frozen/stopped */
    volatile z8_l2_ring_trace_t *l2t = aio_l2t();
    if (l2t->hdr.magic == Z8_L2_TRACE_MAGIC &&
        __atomic_load_n(&l2t->hdr.armed, __ATOMIC_ACQUIRE) == 0u &&
        l2t->hdr.crc_ready == 0u) {
        uint32_t l2s = __atomic_load_n(&l2t->hdr.state, __ATOMIC_ACQUIRE);
        if (l2s == (uint32_t)Z8_L2T_STATE_DONE || l2s == (uint32_t)Z8_L2T_STATE_STOPPED) {
            z8_l2_trace_finalize_crc(l2t);
        }
    }

#ifndef Z8_AI_HUB_HOST_TEST
    /* 3c. r6-xm6-fix: Cooperative one-shot Core 2 Slot 35 + NeuPro-S probe inside proven
     *     z8_allinone_worker_step() (no-op unless armed and hub->loader_state == IDLE). */
    if (hub->loader_state == Z8_AI_LDR_IDLE) {
        (void)z8_xm6_c2_probe_run_once_if_armed();
    }
#endif

    /* 4. Live Mode-Aware Face Backend Router + Wave 2 FACENP<->BIRDNP Slot 3 Hot-Swap:
     *    Real Z8 detector_flags[0..4]:
     *      - Pure People: [1, 1, 0, 0, 0] -> Z8_SUBJ_MODE_PEOPLE (FACENP on Core 2)
     *      - Pure Bird  : [0, *, 1, 0, 0] -> Z8_SUBJ_MODE_BIRD   (BIRDNP on Core 2!)
     *      - Auto/Other : [1, 0, 1, 1, 0] -> Z8_SUBJ_MODE_AUTO   (CPU1 A1a fallback) */
    int32_t cv_w = 384, cv_h = 256;
    aio_get_cv_dims(&cv_w, &cv_h);
    int is_video = ((int64_t)cv_w * 25LL > (int64_t)cv_h * 41LL) ? 1 : 0;
#ifndef Z8_AI_HUB_HOST_TEST
    /* Include less-wide movie previews in the no-hot-swap policy. */
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA03D7C94C)) is_video = 1;
#endif
    const z8_subject_db_t *db = aio_get_subject_db();

    uint32_t meta = (afb1 && afb1->magic == Z8_AF_B1_MAGIC) ? Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SWAP_META] : 0u;
    uint32_t bird_hold = (meta >> 24) & 0xFFu;
    uint32_t swap_cd   = meta & 0xFFFFu;
    if (swap_cd > 0u) swap_cd--;

    /* 4.60: the worker lease is independent of the subject hold timer.
     * AIO alone mutates auto_hold. Readers take an acquire snapshot. */
    uint32_t auto_hold = __atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_AUTO_HOLD], __ATOMIC_RELAXED);
    if (db && (db->detector_flags[2] | db->detector_flags[3]) != 0u) {
        bird_hold = (!db->detector_flags[0] && db->detector_flags[2] && !db->detector_flags[3]) ? 30u : 0u;
        auto_hold = 30u;
    } else {
        if (db && db->detector_flags[0]) bird_hold = 0u;
        else if (bird_hold) bird_hold--;
        if (auto_hold) auto_hold--;
    }
    __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_AUTO_HOLD], auto_hold, __ATOMIC_RELEASE);

    z8_subject_detect_mode_t subj_mode =
        (bird_hold > 0u) ? Z8_SUBJ_MODE_BIRD :
        ((auto_hold > 0u) ? Z8_SUBJ_MODE_AUTO : Z8_SUBJ_MODE_PEOPLE);

#ifndef Z8_AI_HUB_HOST_TEST
    /* r7 P0-2 fix: While photo/album face enrollment is active (or FACE_A1A/LAND5 were
     * rolled back after a prior card-change/rollback while card is now ACTIVE), automatically
     * recover CPU face models and prioritize FACENP in Core 2 Slot 3 even in Birds mode! */
    int enroll_wants_facenp = 0;
    if (!z8_nf_is_safe_bypass()) {
        const volatile Z8EnrollSharedBlock *esh = z8_enroll_shared_state();
        if (__atomic_load_n(&esh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC &&
            esh->version == Z8_ENROLL_SHARED_VERSION) {
            uint32_t ps = __atomic_load_n(&esh->pb_stage, __ATOMIC_ACQUIRE);
            if (ps != 0u || z8_p0_direct_is_active()) {
                enroll_wants_facenp = 1;
            }
        }
        if (hub->loader_state == Z8_AI_LDR_IDLE && hub->safe_rollback_latched == 0u &&
            afb1 && afb1->magic == Z8_AF_B1_MAGIC) {
            uint32_t qm = hub->snap_reserved[AIO_SRES_QUEUE_MASK];
            if ((meta & Z8_B1_SWAP_META_HAS_FACE_A1A) != 0u &&
                hub->slots[Z8_AI_SLOT_FACE_A1A].state == Z8_AI_SLOT_ROLLED_BACK) {
                qm |= (1u << Z8_AI_SLOT_FACE_A1A);
            }
            if ((meta & Z8_B1_SWAP_META_HAS_FACE_LAND5) != 0u &&
                hub->slots[Z8_AI_SLOT_FACE_LAND5].state == Z8_AI_SLOT_ROLLED_BACK) {
                qm |= (1u << Z8_AI_SLOT_FACE_LAND5);
            }
            hub->snap_reserved[AIO_SRES_QUEUE_MASK] = qm;
        }
    }
    if (enroll_wants_facenp && is_video == 0) {
        subj_mode = Z8_SUBJ_MODE_PEOPLE;
    }
#endif

    (void)z8_ai_select_face_backend(hub, aio_loader_ops(), subj_mode, is_video);

    /* Mode-aware Core-2-quiesced DSP Slot 3 (+0x050000) hot-swap with cooldown hysteresis */
    if (afb1 && afb1->magic == Z8_AF_B1_MAGIC) {
        if (hub->loader_state == Z8_AI_LDR_IDLE &&
            hub->safe_rollback_latched == 0u &&
            is_video == 0 &&
            hub->router_core2_state == 2u &&
            swap_cd == 0u &&
            !aio_burst_io_busy()) {
            int has_fnp = ((meta & Z8_B1_SWAP_META_HAS_FACENP) != 0u);
            int has_bnp = ((meta & Z8_B1_SWAP_META_HAS_BIRDNP) != 0u);
            if (subj_mode == Z8_SUBJ_MODE_BIRD && has_bnp &&
                cur_s3_magic != Z8_AI_MAGIC_BIRDNP &&
                (hub->snap_reserved[AIO_SRES_QUEUE_MASK] & (1u << Z8_AI_SLOT_BIRDNP)) == 0u) {
                if (cur_s3_magic == 0u && hub->slots[Z8_AI_SLOT_FACENP].state == Z8_AI_SLOT_COMMITTED) {
                    hub->slots[Z8_AI_SLOT_FACENP].state = Z8_AI_SLOT_EMPTY;
                }
                hub->snap_reserved[AIO_SRES_QUEUE_MASK] |= (1u << Z8_AI_SLOT_BIRDNP);
                swap_cd = 20u;
            } else if (subj_mode == Z8_SUBJ_MODE_PEOPLE && has_fnp &&
                       cur_s3_magic != Z8_AI_MAGIC_FACENP &&
                       (hub->snap_reserved[AIO_SRES_QUEUE_MASK] & (1u << Z8_AI_SLOT_FACENP)) == 0u) {
                if (cur_s3_magic == 0u && hub->slots[Z8_AI_SLOT_FACENP].state == Z8_AI_SLOT_COMMITTED) {
                    hub->slots[Z8_AI_SLOT_FACENP].state = Z8_AI_SLOT_EMPTY;
                }
                hub->snap_reserved[AIO_SRES_QUEUE_MASK] |= (1u << Z8_AI_SLOT_FACENP);
                swap_cd = 20u;
            }
        }
        Z8_B1_SLOT3_RES(afb1)[Z8_B1_RES_SWAP_META] =
            ((bird_hold & 0xFFu) << 24) | (meta & 0x00FF0000u) | (swap_cd & 0xFFFFu);
    }
}

/* ============================================================================
 * 4. Slow-Path IPU Completion Hook (called from 0x40C997BC ONLY when armed!)
 * ============================================================================ */

void z8_ipu_oneshot_hook_c(const void *ipu_req_ptr) {
    volatile Z8AiHubState *hub = aio_hub();
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC) {
        return;
    }
    if (__atomic_load_n(&hub->snap_armed, __ATOMIC_RELAXED) == 0u) {
        return;
    }

    uint64_t req_va = (uint64_t)(uintptr_t)ipu_req_ptr;
    if ((req_va & 7ULL) != 0ULL || !aio_in_valid_dram(req_va, 0x40ULL)) {
        return;
    }

    /* Verified IpuReq offsets from 0x40C89A24 / 0x40C89D90 / 0x40C88F10:
     *   +0x18: uint32_t model_id  (744, 740, 754, 750, 700)
     *   +0x20: uint64_t param_buf (0xA8-byte IPU parameter block)
     *   +0x28: uint32_t param_len (0xA8 for all 5 detection models)
     */
    const volatile uint8_t *req = (const volatile uint8_t *)(uintptr_t)req_va;
    uint32_t model_id  = *(const volatile uint32_t *)(req + 0x18u);
    uint64_t param_va  = *(const volatile uint64_t *)(req + 0x20u);
    uint32_t param_len = *(const volatile uint32_t *)(req + 0x28u);

    uint32_t want = hub->snap_target_model_id;
    if (want != 0u && model_id != want) {
        return;
    }
    if (param_len < 0x54u || (param_va & 7ULL) != 0ULL || !aio_in_valid_dram(param_va, 0xA8ULL)) {
        return;
    }

    /* Verified param_buf offsets from 0x40FE7510 / 0x40FE7CC0 / 0x40FE6980:
     *   +0x00: uint32_t in_ch        (3)
     *   +0x08: uint64_t rgb_src      (384x256x3 = 294,912 B Planar RGB)
     *   +0x48: uint64_t out_head_ptr (param_buf + 0xC0)
     *   +0x50: uint32_t out_head_cap (0x7800 for 744/740, 0x6800 for 754/750, 0x5000 for 700)
     */
    const volatile uint8_t *pb = (const volatile uint8_t *)(uintptr_t)param_va;
    uint32_t in_ch    = *(const volatile uint32_t *)(pb + 0x00u);
    uint64_t rgb_va   = *(const volatile uint64_t *)(pb + 0x08u);
    uint64_t out_va   = *(const volatile uint64_t *)(pb + 0x48u);
    uint32_t out_cap  = *(const volatile uint32_t *)(pb + 0x50u);

    if (in_ch != 3u || out_cap < 0x1000u ||
        !aio_in_valid_dram(rgb_va, (uint64_t)Z8_IPU_RGB_SLOT_STRIDE) ||
        !aio_in_valid_dram(out_va, (uint64_t)out_cap)) {
        return;
    }

    const z8_subject_db_t *db = aio_get_subject_db();
    uint32_t frame_id = db ? db->frame_id : 0u;
    int32_t cv_w = 384, cv_h = 256;
    aio_get_cv_dims(&cv_w, &cv_h);

    (void)z8_ipu_oneshot_on_complete_ex(
        hub,
        aio_snap_ops(),
        model_id,
        frame_id,
        (const void *)(uintptr_t)rgb_va,
        (const void *)(uintptr_t)out_va,
        out_cap,
        db,
        cv_w,
        cv_h
    );
}
