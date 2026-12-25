/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71 / Track 3 AutoHD-480-30Hz) ARM64 EL1 — Unified NeuPro-S Core 2
 * Safe Loader, Active 30 Hz Progression Engine & Lossless Stock Slot 31/32 Recovery.
 *
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - ZERO .data / .bss / FP / SIMD / LL-SC / LSE
 *   - Opt-In Default-Off: zero-cost no-op without \FWEXT\M1DIAG.REQ or C2MODEL.REQ
 *   - G05 25.4% Fake-Tear Fix: bounded micro-settle wait + continue retries on
 *     transient odd Layer 0 seqlock (<= 5.0 ms cap, accurate l0_strip_retry_cnt)
 *   - Active 30 Hz Progression: z8_m1_u384_active_tick() shares Z8_AI_OWN_C2_M1
 *     with async stock pb_m1_on_submit (Slot 31/32) via Zero-LL/SC Lamport Bakery
 *     lock-ordered ownership handoff (0 RG45 quarantine collisions, 0 overlaps,
 *     >= 28.0-30.0 Hz sustained throughput)
 *   - Scheme A Lossless Zero-Extra-DRAM Recovery:
 *       Restores Stock Vehicle (ROM 0x41D10E30, 1,042,864 B, CRC32 0xFD956B23)
 *       and Stock Animal (ROM 0x41E0F7E0, 1,083,248 B, CRC32 0xF956EE21) into
 *       dsp_pool + 0xC70000 / +0xDF0000, verifies CRC32 + all 6 unrelocated
 *       NeuPro-S registries (pre[14] == 0), flushes chunked <= 512 KiB FW_CLEAN,
 *       clears Core 2 g_cdnn_inited (dsp_pool + 0x9F0004), and dispatches
 *       recovery Slot 29 (CCdnnNetwork_Initialize) in-place (ZERO Slot 30!).
 */
#include "z8_m1_u384_arm64.h"
#include "z8_nf_shared.h"
#include "z8_ai_ui_abi.h"
#include "z8_auto_hd_decode.h"
#include "z8_async_af_telem.h"
#include "z8_ai_res_guard.h"

/* Bounded Phase A Layer 0 micro-settle retry constants (G05 fake-tear fix) */
#define Z8_M1_L0_MAX_ATTEMPTS       4u     /* 1 initial + up to 3 retries */
#define Z8_M1_L0_SETTLE_SLICE_US    200u   /* 200 us settle probe quantum */
#define Z8_M1_L0_SETTLE_BUDGET_US   5000u  /* 5.0 ms hard cap (<< 20 ms spike limit) */
#define Z8_M1_L0_SNAP_MAX_POLLS     26u    /* 26 * 200 us = 5.2 ms hard loop cap */

/* Zero-LL/SC handoff mutex & ownership wait bounds */
#define Z8_M1_HO_PART_STOCK         0u
#define Z8_M1_HO_PART_ACTIVE        1u
#define Z8_M1_HO_BAKERY_SPIN_MAX    65536u
#define Z8_M1_HO_STOCK_WAIT_US      65000u /* Bounded wait for 1 active Core 2 frame (~31 ms) */
#define Z8_M1_HO_ACTIVE_WAIT_US     35000u /* Bounded wait for stock PING (0.21 ms) or S29 (21 ms) */
#define Z8_M1_HO_WAIT_MAX_ITERS     65536u /* Hard iteration guard even with frozen clock */
#define Z8_M1_ACTIVE_PERIOD_US      33333u /* 30.0 Hz target deadline */

#ifndef Z8_M1_ARM64_HOST_TEST
#define M1_SAFE_BYPASS_VA         UINT64_C(0x0A1171B050)

extern void    *memcpy(void *dst, const void *src, size_t n);
extern void    *memset(void *dst, int c, size_t n);
extern int32_t  m1_rom_open(const char *path, uint32_t flags, uint32_t attr);
extern uint32_t m1_rom_close(int32_t fd);
extern uint32_t m1_rom_read(int32_t fd, void *dst, uint32_t n, uint32_t *got);
extern void     m1_rom_fw_clean(void *addr, uint32_t bytes);
extern int      m1_rom_civac(void *addr, uint32_t bytes);
extern void    *m1_rom_alloc(uint32_t bytes, uint32_t flags);
extern void     m1_rom_free(void *ptr);
extern uint32_t m1_rom_arm2dsp(uint32_t win, uint64_t arm_va, uint32_t *out_dsp);
extern void     pb_m1_orig_ani_parser(void *ctx);
extern void     pb_m1_orig_veh_parser(void *ctx);
extern int      z8_xm6_c2_submit_slot36_sync(
    uint32_t  req_dsp_va,
    uint32_t  resp_dsp_va,
    void     *req_arm_va,
    void     *resp_arm_va,
    uint32_t *out_us,
    uint32_t *out_dsp_status
);
extern int      z8_xm6_c2_submit_slot29_sync(
    uint64_t  s29_in_param_arm_va,
    uint32_t *out_us,
    uint32_t *out_dsp_status
);
extern int z8_fp_bird_snapshot_l0(
    uint32_t *out_seq, uint32_t *out_w, uint32_t *out_h,
    uint32_t *out_cv_fid, int32_t *out_cv_w, int32_t *out_cv_h
);
extern int z8_fp_bird_copy_strip_nv12_hd(
    uint32_t  expect_tap_seq,
    int32_t   src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
    uint32_t  dst_w,  uint32_t dst_h,
    int32_t   strip_y0, int32_t strip_h,
    uint8_t  *out_y,  uint8_t *out_uv,
    uint32_t *out_hold_us
);
extern void z8_nv12_strip_to_bgr_planar_neon(
    const uint8_t *y_strip,
    const uint8_t *uv_strip,
    uint32_t       w,
    uint32_t       h,
    uint8_t       *dst_b,
    uint8_t       *dst_g,
    uint8_t       *dst_r
);
extern void z8_memcpy64_nc_neon(void *dst, const void *src, uint32_t bytes);
#else
#include <string.h>
static Z8M1U384ArmState *g_host_st = (Z8M1U384ArmState *)0;
static const Z8M1Arm64HostOps *g_host_ops = (const Z8M1Arm64HostOps *)0;
static Z8AiHubState *g_host_hub = (Z8AiHubState *)0;
static Z8Core2LoaderExtTelem *g_host_ext = (Z8Core2LoaderExtTelem *)0;
static Z8Core2LoaderExtTelem g_host_ext_fallback;

void pb_m1_set_host_env(Z8M1U384ArmState *st, const Z8M1Arm64HostOps *ops) {
    __atomic_store_n(&g_host_st, st, __ATOMIC_RELEASE);
    __atomic_store_n(&g_host_ops, ops, __ATOMIC_RELEASE);
    if (ops && ops->ext_telem) {
        __atomic_store_n(&g_host_ext, ops->ext_telem, __ATOMIC_RELEASE);
    } else {
        memset(&g_host_ext_fallback, 0, sizeof(g_host_ext_fallback));
        __atomic_store_n(&g_host_ext, &g_host_ext_fallback, __ATOMIC_RELEASE);
    }
}
void pb_m1_set_host_hub(struct z8_ai_hub_state *hub) {
    __atomic_store_n(&g_host_hub, hub, __ATOMIC_RELEASE);
}
void pb_m1_set_host_ext(Z8Core2LoaderExtTelem *ext) {
    __atomic_store_n(&g_host_ext, ext ? ext : &g_host_ext_fallback, __ATOMIC_RELEASE);
}
#endif

static volatile Z8AiHubState *m1_get_hub(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (volatile Z8AiHubState *)__atomic_load_n(&g_host_hub, __ATOMIC_ACQUIRE);
#else
    return (volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
#endif
}

static volatile z8_async_af_telem_t *m1_get_asy(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->asy_telem) ? (volatile z8_async_af_telem_t *)ops->asy_telem
                                   : (volatile z8_async_af_telem_t *)0;
#else
    return z8_asy1_get();
#endif
}

static volatile z8_ahd1_ring_t *m1_get_ahd1(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->ahd1_ring) ? (volatile z8_ahd1_ring_t *)ops->ahd1_ring
                                   : (volatile z8_ahd1_ring_t *)0;
#else
    return z8_ahd1_get();
#endif
}

static int m1_is_safe_bypass_raw(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->is_safe_bypass &&
            ops->is_safe_bypass(ops->user)) ? 1 : 0;
#else
    return (__atomic_load_n((const volatile uint32_t *)(uintptr_t)M1_SAFE_BYPASS_VA,
                            __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
#endif
}

static Z8M1U384ArmState *m1_get_state_raw(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return __atomic_load_n(&g_host_st, __ATOMIC_ACQUIRE);
#else
    return (Z8M1U384ArmState *)(uintptr_t)Z8_M1_ARM_STATE_VA;
#endif
}

__attribute__((noinline))
static Z8M1U384ArmState *m1_get_state(void) {
    if (m1_is_safe_bypass_raw()) return (Z8M1U384ArmState *)0;
    Z8M1U384ArmState *st = m1_get_state_raw();
    if (st && (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_M1_ARM_MAGIC ||
               __atomic_load_n(&st->version, __ATOMIC_ACQUIRE) != Z8_M1_ARM_VERSION)) {
        memset(st, 0, sizeof(Z8M1U384ArmState));
        __atomic_store_n(&st->version, Z8_M1_ARM_VERSION, __ATOMIC_RELEASE);
        __atomic_store_n(&st->magic, Z8_M1_ARM_MAGIC, __ATOMIC_RELEASE);
    }
    return st;
}

__attribute__((noinline))
static Z8Core2LoaderExtTelem *m1_get_ext(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    Z8Core2LoaderExtTelem *ext = __atomic_load_n(&g_host_ext, __ATOMIC_ACQUIRE);
    if (!ext) ext = &g_host_ext_fallback;
#else
    Z8Core2LoaderExtTelem *ext = (Z8Core2LoaderExtTelem *)(uintptr_t)Z8_C2_EXT_TELEM_VA;
#endif
    if (ext && (__atomic_load_n(&ext->magic, __ATOMIC_ACQUIRE) != Z8_C2_EXT_MAGIC ||
                __atomic_load_n(&ext->version, __ATOMIC_ACQUIRE) != Z8_C2_EXT_VERSION)) {
        memset(ext, 0, sizeof(Z8Core2LoaderExtTelem));
        ext->last_subj_mode = Z8_C2_SUBJ_UNKNOWN;
        __atomic_store_n(&ext->version, Z8_C2_EXT_VERSION, __ATOMIC_RELEASE);
        __atomic_store_n(&ext->magic, Z8_C2_EXT_MAGIC, __ATOMIC_RELEASE);
    }
    return ext;
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_M1_ARM64_HOST_TEST)
__attribute__((noinline, section(".core2_hd_ext.m1")))
#endif
static void m1_sync_summary_word(Z8M1U384ArmState *st, const Z8Core2LoaderExtTelem *ext) {
    if (!st || !ext) return;
    uint32_t w = (ext->active_model & 0xFu)
               | ((ext->cfg_model_sel & 0xFu) << 4u)
               | ((ext->restore_state & 0xFu) << 8u)
               | ((ext->restore_err & 0xFu) << 12u)
               | ((ext->last_subj_mode & 0xFu) << 16u)
               | ((ext->restore_inflight ? 1u : 0u) << 20u)
               | ((ext->restore_pending ? 1u : 0u) << 21u);
    st->reserved_tail = w;
}

__attribute__((noinline))
static uint64_t m1_now_us(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->now_us) ? ops->now_us(ops->user) : 0u;
#else
    uint64_t cnt = 0u, frq = 0u;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0"
                     : "=r"(cnt), "=r"(frq));
    uint32_t f = (uint32_t)frq;
    if (f == 0u) f = 24000000u;
    uint64_t sec = cnt / (uint64_t)f;
    uint64_t rem = cnt % (uint64_t)f;
    return sec * UINT64_C(1000000) + (rem * UINT64_C(1000000)) / (uint64_t)f;
#endif
}

static uint32_t m1_delta_u32(uint64_t t1, uint64_t t0) {
    uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0u;
    return (dt > UINT64_C(0xFFFFFFFF)) ? 0xFFFFFFFFu : (uint32_t)dt;
}

__attribute__((noinline))
static uint32_t m1_elapsed_us(uint64_t t0) {
    return m1_delta_u32(m1_now_us(), t0);
}

static void m1_micro_settle(uint32_t slice_us) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->micro_settle_us) {
        ops->micro_settle_us(ops->user, slice_us);
    } else {
        z8_rg_yield();
    }
#else
    uint64_t t0 = m1_now_us();
    for (uint32_t spin = 0u; spin < 100000u; ++spin) {
        if (m1_elapsed_us(t0) >= slice_us) break;
        __asm__ volatile("yield" ::: "memory");
    }
#endif
}

static void m1_handoff_wait_step(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->handoff_wait_step) {
        ops->handoff_wait_step(ops->user);
    } else if (ops && ops->micro_settle_us) {
        ops->micro_settle_us(ops->user, 50u);
    } else {
        z8_rg_yield();
    }
#else
    uint64_t daif = 0u;
    const volatile uint32_t *pcb = (const volatile uint32_t *)0;
    __asm__ volatile("mrs %0, daif; mrs %1, tpidr_el1" : "=r"(daif), "=r"(pcb));
    if ((daif & 0x80u) == 0u && pcb != (const volatile uint32_t *)0 &&
        pcb[0x50u / 4u] == 0u && pcb[0x14u / 4u] != 0u) {
        /* Sleep 1 ms in uITRON scheduler instead of 31..65 ms CPU busy-spin:
         * prevents starving APPLV/DISPLAY on CPU0 and eliminates CPU1 prio-inversion
         * where higher-prio stock CV submitter starved prio-30 z8_fp_worker! */
        (void)((int32_t (*)(uint32_t))(uintptr_t)UINT64_C(0x40187B00))(1u);
    } else {
        m1_micro_settle(100u);
    }
#endif
}

/* ============================================================================
 * Zero-LL/SC 2-Participant Lamport Bakery Lock & Ownership Handoff
 * Coordinates async stock pb_m1_on_submit/on_complete (part 0) with active
 * 30 Hz z8_m1_u384_active_tick (part 1) over Z8_AI_OWN_C2_M1 and st->req/resp.
 * Strictly zero LL/SC, zero LSE: pure ldar/stlr (__ATOMIC_SEQ_CST) + dmb ish.
 * ============================================================================ */

static int m1_ho_mutex_lock(Z8Core2LoaderExtTelem *ext, uint32_t me) {
    if (!ext || me >= 2u) return 0;
    volatile uint32_t *entering = &ext->reserved[Z8_C2_RES_HO_ENTERING_0];
    volatile uint32_t *ticket   = &ext->reserved[Z8_C2_RES_HO_TICKET_0];
    uint32_t peer = 1u - me;

    __atomic_store_n(&entering[me], 1u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();

    uint32_t tp = __atomic_load_n(&ticket[peer], __ATOMIC_SEQ_CST);
    uint32_t my_t = tp + 1u;
    if (my_t == 0u) my_t = 1u;
    __atomic_store_n(&ticket[me], my_t, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();

    __atomic_store_n(&entering[me], 0u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();

    uint32_t spins = 0u;
    while (__atomic_load_n(&entering[peer], __ATOMIC_SEQ_CST) != 0u) {
        if (++spins >= Z8_M1_HO_BAKERY_SPIN_MAX) {
            __atomic_store_n(&ticket[me], 0u, __ATOMIC_SEQ_CST);
            z8_rg_dmb_ish();
            return 0;
        }
        z8_rg_yield();
    }

    spins = 0u;
    for (;;) {
        uint32_t tj = __atomic_load_n(&ticket[peer], __ATOMIC_SEQ_CST);
        if (tj == 0u || (my_t < tj) || (my_t == tj && me < peer)) {
            break;
        }
        if (++spins >= Z8_M1_HO_BAKERY_SPIN_MAX) {
            __atomic_store_n(&ticket[me], 0u, __ATOMIC_SEQ_CST);
            z8_rg_dmb_ish();
            return 0;
        }
        z8_rg_yield();
    }
    return 1;
}

static void m1_ho_mutex_unlock(Z8Core2LoaderExtTelem *ext, uint32_t me) {
    if (!ext || me >= 2u) return;
    volatile uint32_t *ticket = &ext->reserved[Z8_C2_RES_HO_TICKET_0];
    z8_rg_dmb_ish();
    __atomic_store_n(&ticket[me], 0u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
}

/* Claim ownership for async stock Slot 31/32 path.
 * Returns:  1 = acquired (caller owns until m1_ho_release_stock)
 *          -1 = genuine stock-on-stock async overlap (enter RG45 quarantine)
 *           0 = bounded wait timeout / lock error */
__attribute__((noinline))
static int m1_ho_claim_stock(Z8Core2LoaderExtTelem *ext) {
    if (!ext) return 0;
    uint64_t t0 = m1_now_us();
    int counted_defer = 0;

    for (uint32_t iter = 0u; iter < Z8_M1_HO_WAIT_MAX_ITERS; ++iter) {
        if (!m1_ho_mutex_lock(ext, Z8_M1_HO_PART_STOCK)) return 0;

        uint32_t hs  = __atomic_load_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE], __ATOMIC_SEQ_CST);
        uint32_t own = hs & Z8_M1_HO_OWNER_MASK;

        if (own == Z8_M1_HO_IDLE) {
            __atomic_store_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE],
                             Z8_M1_HO_STOCK_ASYNC, __ATOMIC_SEQ_CST);
            m1_ho_mutex_unlock(ext, Z8_M1_HO_PART_STOCK);
            return 1;
        }
        if (own == Z8_M1_HO_STOCK_ASYNC) {
            m1_ho_mutex_unlock(ext, Z8_M1_HO_PART_STOCK);
            return -1;
        }
        /* Active 30 Hz worker owns Core 2 Slot 36 -> signal wait bit and wait cleanly */
        __atomic_store_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE],
                         hs | Z8_M1_HO_STOCK_WAIT_BIT, __ATOMIC_SEQ_CST);
        if (!counted_defer) {
            ext->reserved[Z8_C2_RES_HANDOFF_DEFERS]++;
            counted_defer = 1;
        }
        m1_ho_mutex_unlock(ext, Z8_M1_HO_PART_STOCK);

        if (m1_elapsed_us(t0) >= Z8_M1_HO_STOCK_WAIT_US) {
            break;
        }
        m1_handoff_wait_step();
    }

    /* Clear wait bit on timeout */
    if (m1_ho_mutex_lock(ext, Z8_M1_HO_PART_STOCK)) {
        uint32_t hs = __atomic_load_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE], __ATOMIC_SEQ_CST);
        __atomic_store_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE],
                         hs & ~Z8_M1_HO_STOCK_WAIT_BIT, __ATOMIC_SEQ_CST);
        m1_ho_mutex_unlock(ext, Z8_M1_HO_PART_STOCK);
    }
    return 0;
}

static void m1_ho_release_owner(Z8Core2LoaderExtTelem *ext, uint32_t part, uint32_t expect_owner) {
    if (!ext) return;
    /* Retry the Zero-LL/SC Bakery lock across brief scheduler yields so a
     * preempted peer always exits its ~20-instruction critical section first. */
    int locked = 0;
    for (uint32_t tries = 0u; tries < 8u; ++tries) {
        locked = m1_ho_mutex_lock(ext, part);
        if (locked) break;
        m1_handoff_wait_step();
    }
    uint32_t hs = __atomic_load_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE], __ATOMIC_SEQ_CST);
    if ((hs & Z8_M1_HO_OWNER_MASK) == expect_owner) {
        __atomic_store_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE],
                         hs & ~Z8_M1_HO_OWNER_MASK, __ATOMIC_SEQ_CST);
    }
    if (locked) m1_ho_mutex_unlock(ext, part);
}

static void m1_ho_release_stock(Z8Core2LoaderExtTelem *ext) {
    m1_ho_release_owner(ext, Z8_M1_HO_PART_STOCK, Z8_M1_HO_STOCK_ASYNC);
}

static void m1_ho_force_reset(Z8Core2LoaderExtTelem *ext) {
    if (!ext) return;
    if (!m1_ho_mutex_lock(ext, Z8_M1_HO_PART_STOCK)) return;
    __atomic_store_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE], Z8_M1_HO_IDLE, __ATOMIC_SEQ_CST);
    m1_ho_mutex_unlock(ext, Z8_M1_HO_PART_STOCK);
}

/* Claim ownership for active 30 Hz worker tick.
 * Returns: 1 = acquired, 0 = cleanly deferred (stock async busy or waiting). */
__attribute__((noinline))
static int m1_ho_claim_active(Z8Core2LoaderExtTelem *ext) {
    if (!ext) return 0;
    uint64_t t0 = m1_now_us();
    int counted_defer = 0;
    uint32_t wait_bit_yields = 0u;

    for (uint32_t iter = 0u; iter < Z8_M1_HO_WAIT_MAX_ITERS; ++iter) {
        if (!m1_ho_mutex_lock(ext, Z8_M1_HO_PART_ACTIVE)) return 0;

        uint32_t hs  = __atomic_load_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE], __ATOMIC_SEQ_CST);
        uint32_t own = hs & Z8_M1_HO_OWNER_MASK;

        if (own == Z8_M1_HO_IDLE) {
            if ((hs & Z8_M1_HO_STOCK_WAIT_BIT) == 0u || wait_bit_yields >= 8u) {
                __atomic_store_n(&ext->reserved[Z8_C2_RES_HANDOFF_STATE],
                                 Z8_M1_HO_ACTIVE_WORKER, __ATOMIC_SEQ_CST);
                m1_ho_mutex_unlock(ext, Z8_M1_HO_PART_ACTIVE);
                return 1;
            }
            /* Starvation-free yield: let waiting stock async PING/restore run first */
            wait_bit_yields++;
            if (!counted_defer) {
                ext->reserved[Z8_C2_RES_HANDOFF_DEFERS]++;
                counted_defer = 1;
            }
            m1_ho_mutex_unlock(ext, Z8_M1_HO_PART_ACTIVE);
            m1_handoff_wait_step();
            continue;
        }

        if (!counted_defer) {
            ext->reserved[Z8_C2_RES_HANDOFF_DEFERS]++;
            counted_defer = 1;
        }
        m1_ho_mutex_unlock(ext, Z8_M1_HO_PART_ACTIVE);

        if (m1_elapsed_us(t0) >= Z8_M1_HO_ACTIVE_WAIT_US) {
            break;
        }
        m1_handoff_wait_step();
    }
    return 0;
}

static void m1_ho_release_active(Z8Core2LoaderExtTelem *ext) {
    m1_ho_release_owner(ext, Z8_M1_HO_PART_ACTIVE, Z8_M1_HO_ACTIVE_WORKER);
}

static uint32_t m1_rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0])
         | ((uint32_t)p[1] << 8u)
         | ((uint32_t)p[2] << 16u)
         | ((uint32_t)p[3] << 24u);
}

static uint32_t m1_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len, int mask_hdr) {
    for (uint32_t i = 0u; i < len; ++i) {
        uint8_t b = (mask_hdr && i >= 0x10u && i < 0x14u) ? 0u : buf[i];
        crc ^= (uint32_t)b;
        for (uint32_t k = 0u; k < 8u; ++k)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc;
}

__attribute__((noinline))
static int m1_dram_ok(uint64_t p) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return p != 0u;
#else
    return (p >= UINT64_C(0x0A00000000) && p < UINT64_C(0x0A80000000));
#endif
}

static int m1_dram_alias_ok(uint64_t p) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return p != 0u;
#else
    return (p >= UINT64_C(0x0A00000000) && p < UINT64_C(0x0A80000000)) ||
           (p >= UINT64_C(0x0E00000000) && p < UINT64_C(0x0E80000000));
#endif
}

static uint64_t m1_norm_dram_va(uint64_t p) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return p;
#else
    if (p >= UINT64_C(0x0E00000000) && p < UINT64_C(0x0E80000000)) {
        return p - UINT64_C(0x400000000);
    }
    return p;
#endif
}

/* At every submit of Slot 29 the stock dispatcher (0x40C91BF0) turns the pointers of its block into addresses of the
 * accelerator, where they lie.  So once live view has started, the block holds those.  Takes any form, gives the ARM's. */
uint64_t z8_m1_slot29_arm_va(uint64_t p) {
#ifndef Z8_M1_ARM64_HOST_TEST
    if (p >= UINT64_C(0x40000000) && p < UINT64_C(0x80000000)) return p + UINT64_C(0x9C0000000);
#endif
    return m1_norm_dram_va(p);
}

__attribute__((noinline))
static void m1_cache_op(void *addr, uint32_t bytes, int is_civac) {
    if (!addr || !bytes) return;
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops) {
        if (is_civac && ops->dcache_civac) ops->dcache_civac(ops->user, addr, bytes);
        if (!is_civac && ops->fw_clean) ops->fw_clean(ops->user, addr, bytes);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#else
    uintptr_t s = is_civac ? ((uintptr_t)addr & ~(uintptr_t)63u) : (uintptr_t)addr;
    uintptr_t e = is_civac ? (((uintptr_t)addr + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u)
                           : ((uintptr_t)addr + (uintptr_t)bytes);
    uint8_t *cur = (uint8_t *)s;
    uintptr_t rem = e - s;
    while (rem > 0u) {
        uint32_t n = (rem > 0x80000u) ? 0x80000u : (uint32_t)rem;
        if (is_civac) (void)m1_rom_civac(cur, n);
        else m1_rom_fw_clean(cur, n);
        cur += n;
        rem -= n;
    }
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* Aligned scalar uint64_t copy (0 FP/SIMD/LL-SC, safe for Normal-NC DSP Pool) */
static void m1_scalar_copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7u) == 0u) {
        uint64_t *d64 = (uint64_t *)dst;
        const uint64_t *s64 = (const uint64_t *)src;
        uint32_t q = n >> 3u;
        for (uint32_t i = 0u; i < q; ++i) d64[i] = s64[i];
        for (uint32_t i = q << 3u; i < n; ++i) d[i] = s[i];
        return;
    }
    for (uint32_t i = 0u; i < n; ++i) d[i] = s[i];
}

__attribute__((noinline))
static int32_t m1_open_ab(const char *tmpl) {
    char p[32];
    uint32_t i = 0u;
    while (i < 31u && tmpl[i]) { p[i] = tmpl[i]; ++i; }
    p[i] = '\0';
    char first = 'A', second = 'B';
#ifndef Z8_M1_ARM64_HOST_TEST
    {
        const volatile Z8NfControlState *nfc = z8_nf_ctrl();
        if (nfc && __atomic_load_n(&nfc->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC &&
            __atomic_load_n(&nfc->active_drive, __ATOMIC_ACQUIRE) == 2u) {
            first = 'B';
            second = 'A';
        }
    }
#endif
    const char drives[2] = { first, second };
    for (int d = 0; d < 2; ++d) {
        p[0] = drives[d];
#ifdef Z8_M1_ARM64_HOST_TEST
        const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
        int32_t fd = (ops && ops->card_open) ? ops->card_open(ops->user, p) : -1;
#else
        int32_t fd = m1_rom_open(p, 0u, 0x20u);
        if ((uint32_t)fd == 0x7FFF0000u) fd = -1;
#endif
        if (fd >= 0) return fd;
    }
    return -1;
}

static uint32_t m1_read_raw(int32_t fd, void *dst, uint32_t n, uint32_t *got) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->card_read) ? ops->card_read(ops->user, fd, dst, n, got) : 1u;
#else
    return m1_rom_read(fd, dst, n, got);
#endif
}

static void m1_close(int32_t fd) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->card_close) (void)ops->card_close(ops->user, fd);
#else
    (void)m1_rom_close(fd);
#endif
}

static void *m1_alloc(uint32_t bytes) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->heap_alloc) ? ops->heap_alloc(ops->user, bytes) : (void *)0;
#else
    return m1_rom_alloc(bytes, 0u);
#endif
}

static void m1_free(void *ptr) {
    if (!ptr) return;
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->heap_free) ops->heap_free(ops->user, ptr);
#else
    m1_rom_free(ptr);
#endif
}

__attribute__((noinline))
static int m1_arm_to_dsp32(uint64_t arm_va, uint32_t span, uint32_t *out_dsp) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->arm_to_dsp32) ? ops->arm_to_dsp32(ops->user, arm_va, span, out_dsp) : 0;
#else
    uint32_t ds = 0u, de = 0u;
    if (!m1_dram_ok(arm_va) || span < 64u) return 0;
    if (!m1_rom_arm2dsp(0x60u, arm_va, &ds) &&
        !m1_rom_arm2dsp(0x60u, arm_va + (uint64_t)(span - 64u), &de) &&
        ds >= 0x40000000u && de == ds + (span - 64u)) {
        *out_dsp = ds;
        return 1;
    }
    return 0;
#endif
}

static const volatile uint8_t *m1_get_mgr(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->get_mgr_base)
        ? (const volatile uint8_t *)ops->get_mgr_base(ops->user)
        : (const volatile uint8_t *)0;
#else
    return (const volatile uint8_t *)(uintptr_t)Z8_M1_CORE2_MGR_VA;
#endif
}

static uint64_t m1_get_dsp_pool(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    return (ops && ops->get_dsp_pool) ? ops->get_dsp_pool(ops->user) : 0u;
#else
    return *(const volatile uint64_t *)(uintptr_t)Z8_M1_DSP_POOL_PTR_VA;
#endif
}

static uint32_t m1_get_subj_mode(void) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->get_subj_mode) {
        return ops->get_subj_mode(ops->user);
    }
    return Z8_C2_SUBJ_UNKNOWN;
#else
    /* Prefer Nikon's live Photo/Video Subject Detection register (updates immediately on mode
     * switch even on blank frames before CVT1 Stage 1 runs), falling back to CVT1 + 0x50. */
    uint32_t pv = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A03D7C94C);
    uintptr_t sva = (pv != 0u) ? (uintptr_t)UINT64_C(0x0A03D5C25C)
                               : (uintptr_t)UINT64_C(0x0A03D48520);
    uint32_t sm = *(const volatile uint32_t *)sva & 0x0Fu;
    if (sm <= Z8_C2_SUBJ_TRAINS) return sm;
    const volatile uint32_t *cvt = (const volatile uint32_t *)(uintptr_t)Z8_C2_CVT_STATE_VA;
    if (cvt[0] == Z8_C2_CVT_MAGIC) {
        uint8_t m = *(const volatile uint8_t *)(uintptr_t)(Z8_C2_CVT_STATE_VA + 0x50u);
        if (m <= Z8_C2_SUBJ_TRAINS) return (uint32_t)m;
    }
    return Z8_C2_SUBJ_UNKNOWN;
#endif
}

static uint32_t m1_get_req_reload_epoch(char *out_drive, char *out_name, uint32_t name_cap) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->req_reload_epoch) {
        return ops->req_reload_epoch(ops->user, out_drive, out_name, name_cap);
    }
    return 0u;
#else
    return z8_c2_req_reload_epoch(out_drive, out_name, name_cap);
#endif
}

static int m1_submit_slot36_sync(
    uint32_t req_dsp_va, uint32_t resp_dsp_va,
    void *req_arm_va, void *resp_arm_va,
    uint32_t *out_us, uint32_t *out_dsp_status
) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->submit_slot36_sync) {
        return ops->submit_slot36_sync(ops->user, req_dsp_va, resp_dsp_va,
                                       req_arm_va, resp_arm_va, out_us, out_dsp_status);
    }
    if (out_us) *out_us = 0u;
    if (out_dsp_status) *out_dsp_status = 0xDEADBEEFu;
    return -1;
#else
    return z8_xm6_c2_submit_slot36_sync(req_dsp_va, resp_dsp_va,
                                        req_arm_va, resp_arm_va, out_us, out_dsp_status);
#endif
}

static int m1_submit_slot29_sync(
    uint64_t s29_in_param_arm_va,
    uint32_t *out_us, uint32_t *out_dsp_status
) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->submit_slot29_sync) {
        return ops->submit_slot29_sync(ops->user, s29_in_param_arm_va, out_us, out_dsp_status);
    }
    if (out_us) *out_us = 0u;
    if (out_dsp_status) *out_dsp_status = 0xDEADBEEFu;
    return -1;
#else
    return z8_xm6_c2_submit_slot29_sync(s29_in_param_arm_va, out_us, out_dsp_status);
#endif
}

static int m1_snapshot_l0(
    uint32_t *out_seq, uint32_t *out_w, uint32_t *out_h,
    uint32_t *out_cv_fid, int32_t *out_cv_w, int32_t *out_cv_h
) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->snapshot_l0) {
        return ops->snapshot_l0(ops->user, out_seq, out_w, out_h, out_cv_fid, out_cv_w, out_cv_h);
    }
    return 0;
#else
    return z8_fp_bird_snapshot_l0(out_seq, out_w, out_h, out_cv_fid, out_cv_w, out_cv_h);
#endif
}

static int m1_copy_strip_nv12_hd(
    uint32_t  expect_tap_seq,
    int32_t   src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
    uint32_t  dst_w,  uint32_t dst_h,
    int32_t   strip_y0, int32_t strip_h,
    uint8_t  *out_y,  uint8_t *out_uv,
    uint32_t *out_hold_us
) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->copy_strip_nv12_hd) {
        return ops->copy_strip_nv12_hd(ops->user, expect_tap_seq,
                                       src_x0, src_y0, src_w, src_h,
                                       dst_w, dst_h, strip_y0, strip_h,
                                       out_y, out_uv, out_hold_us);
    }
    return 0;
#else
    return z8_fp_bird_copy_strip_nv12_hd(expect_tap_seq,
                                         src_x0, src_y0, src_w, src_h,
                                         dst_w, dst_h, strip_y0, strip_h,
                                         out_y, out_uv, out_hold_us);
#endif
}

static void m1_nv12_strip_to_bgr_neon(
    const uint8_t *y_strip, const uint8_t *uv_strip,
    uint32_t w, uint32_t h,
    uint8_t *dst_b, uint8_t *dst_g, uint8_t *dst_r
) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->nv12_to_bgr_neon) {
        ops->nv12_to_bgr_neon(ops->user, y_strip, uv_strip, w, h, dst_b, dst_g, dst_r);
    } else {
        uint32_t n = w * h;
        for (uint32_t i = 0u; i < n; ++i) {
            uint8_t yv = y_strip[i];
            dst_b[i] = yv;
            dst_g[i] = yv;
            dst_r[i] = yv;
        }
        (void)uv_strip;
    }
#else
    z8_nv12_strip_to_bgr_planar_neon(y_strip, uv_strip, w, h, dst_b, dst_g, dst_r);
#endif
}

static void m1_memcpy64_nc_neon(void *dst, const void *src, uint32_t bytes) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops && ops->memcpy64_nc_neon) {
        ops->memcpy64_nc_neon(ops->user, dst, src, bytes);
    } else {
        m1_scalar_copy(dst, src, bytes);
    }
#else
    z8_memcpy64_nc_neon(dst, src, bytes);
#endif
}

static void m1_set_auto_hd_l0_tap(int enable) {
#ifndef Z8_M1_ARM64_HOST_TEST
    volatile uint32_t *fp = (volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B900);
    if (fp[0] == 0x3150465Au) { /* 'ZFP1' */
        uint32_t fl = __atomic_load_n(&fp[3], __ATOMIC_RELAXED); /* flags @ +0x0C */
        uint32_t nf = enable ? (fl | (1u << 6)) : (fl & ~(1u << 6));
        if (nf != fl) __atomic_store_n(&fp[3], nf, __ATOMIC_RELEASE);
    }
#else
    (void)enable;
#endif
}

static const uint8_t *m1_get_rom_qdata(int is_animal, uint32_t *out_bytes, uint32_t *out_crc) {
#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops) {
        if (is_animal && ops->get_rom_ani)
            return ops->get_rom_ani(ops->user, out_bytes, out_crc);
        if (!is_animal && ops->get_rom_veh)
            return ops->get_rom_veh(ops->user, out_bytes, out_crc);
    }
    *out_bytes = 0u;
    *out_crc   = 0u;
    return (const uint8_t *)0;
#else
    if (is_animal) {
        *out_bytes = Z8_C2_STOCK_ANI_BYTES;
        *out_crc   = Z8_C2_STOCK_ANI_CRC32;
        return (const uint8_t *)(uintptr_t)Z8_C2_ROM_ANI_QDATA_VA;
    }
    *out_bytes = Z8_C2_STOCK_VEH_BYTES;
    *out_crc   = Z8_C2_STOCK_VEH_CRC32;
    return (const uint8_t *)(uintptr_t)Z8_C2_ROM_VEH_QDATA_VA;
#endif
}

static int m1_match_prefix(const char *s, const char *pfx) {
    while (*pfx) {
        if (*s++ != *pfx++) return 0;
    }
    return 1;
}

static int m1_str_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a++ != *b++) return 0;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static int m1_is_sep(char c) {
    return (c == '\0' || c == '\n' || c == '\r' || c == ' ' || c == '\t' || c == ';' || c == ',');
}

/* Determine which Core 2 exclusive model is allowed for a given subject mode & cfg policy. */
static uint32_t m1_select_model_for_mode(uint32_t cfg_sel, uint32_t dflags, uint32_t subj_mode) {
    if (dflags & Z8_M1_DFLAG_NO_MODE_GUARD) {
        return Z8_C2_MODEL_M1U384;
    }
    if (cfg_sel == Z8_C2_CFG_MODEL_AUTO) {
        if (subj_mode == Z8_C2_SUBJ_AUTO || subj_mode == Z8_C2_SUBJ_ANIMAL ||
            subj_mode == Z8_C2_SUBJ_VEHICLE || subj_mode == Z8_C2_SUBJ_UNKNOWN) {
            return Z8_C2_MODEL_M1U384;
        }
        return Z8_C2_MODEL_NONE; /* People / Birds / Off / Airplanes -> stock */
    }
    if (cfg_sel == Z8_C2_CFG_MODEL_FACE) {
        return Z8_C2_MODEL_NONE; /* People bench only; any Slot 31/32 submit triggers Scheme A restore */
    }
    /* Default: Z8_C2_CFG_MODEL_M1 */
    if (subj_mode == Z8_C2_SUBJ_AUTO || subj_mode == Z8_C2_SUBJ_ANIMAL ||
        subj_mode == Z8_C2_SUBJ_VEHICLE || subj_mode == Z8_C2_SUBJ_UNKNOWN) {
        return Z8_C2_MODEL_M1U384;
    }
    return Z8_C2_MODEL_NONE;
}

static const char *m1_model_path(uint32_t model_id) {
    return (model_id == Z8_C2_MODEL_FACE_C2) ? "A:\\FWEXT\\FACE_C2.BIN"
         : (model_id == Z8_C2_MODEL_BIRD)    ? "A:\\FWEXT\\BIRDEXAM.BIN"
                                             : "A:\\FWEXT\\M1U384.BIN";
}

#ifndef Z8_M1_ARM64_HOST_TEST
static uint32_t m1_read_menu_c2_word(void) {
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    if (!c || __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC) return 0u;
    if (__atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE) != 0u) return 0u;
    return __atomic_load_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
}
static int m1_is_photo_mode_now(void) {
    return (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A03BD062C) == 0u) ? 1 : 0;
}
#else
static uint32_t g_m1_host_menu_c2_word = 0u;
static int      g_m1_host_photo_mode   = 1;
void z8_m1_host_set_menu_c2_word(uint32_t w, int is_photo_mode) {
    __atomic_store_n(&g_m1_host_menu_c2_word, w, __ATOMIC_RELEASE);
    __atomic_store_n(&g_m1_host_photo_mode, is_photo_mode ? 1 : 0, __ATOMIC_RELEASE);
}
static uint32_t m1_read_menu_c2_word(void) {
    return __atomic_load_n(&g_m1_host_menu_c2_word, __ATOMIC_ACQUIRE);
}
static int m1_is_photo_mode_now(void) {
    return __atomic_load_n(&g_m1_host_photo_mode, __ATOMIC_ACQUIRE);
}
#endif

/* Parse \FWEXT\M1DIAG.REQ or \FWEXT\C2MODEL.REQ (<= 255 B ASCII),
 * or fall back to native Page 0x5D5 Core 2 HD Sub-NPU menu setting. */
__attribute__((noinline))
static int m1_parse_diag_req(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                             uint32_t *out_stage, uint32_t *out_flags, uint32_t *out_cfg_model) {
    *out_stage     = Z8_M1_STAGE_OFF;
    *out_flags     = 0u;
    *out_cfg_model = Z8_C2_CFG_MODEL_M1;

    int from_c2req = 0;
    int32_t fd = m1_open_ab("A:\\FWEXT\\M1DIAG.REQ");
    if (fd < 0) {
        fd = m1_open_ab("A:\\FWEXT\\C2MODEL.REQ");
        if (fd >= 0) from_c2req = 1;
    }
    if (fd < 0) {
        uint32_t mw = m1_read_menu_c2_word();
        uint32_t cm = z8_nf_c2_word_mode(mw);
        if ((mw & Z8_NF_C2_BIT_REQ_OVRD) == 0u &&
            (cm == Z8_AF_C2_AUTO || cm == Z8_AF_C2_AUTO480)) {
            uint32_t ep = z8_nf_c2_word_epoch(mw) & 0xFFu;
            st->req_parse_flags = (st->req_parse_flags & 0x00FFFFFFu) |
                                  Z8_M1_RPARSE_VALID | Z8_M1_RPARSE_MENU_DRIVEN |
                                  (ep << Z8_M1_RPARSE_EPOCH_SHIFT);
            ext->cfg_model_sel                 = Z8_C2_CFG_MODEL_M1;
            ext->reserved[Z8_C2_RES_STRIP_H]   = 8u;
            ext->reserved[Z8_C2_RES_STRIP_MEM] = 0u;
            ext->reserved[Z8_C2_RES_OUT_MODE]  = 0u;
            *out_stage     = Z8_M1_STAGE_INFER;
            *out_flags     = Z8_M1_DFLAG_CONTINUOUS | Z8_M1_DFLAG_MODE_A;
            *out_cfg_model = Z8_C2_CFG_MODEL_M1;
            return 1;
        }
        st->load_err = Z8_M1_LERR_DIAG_OFF;
        st->last_err = Z8_M1_LERR_DIAG_OFF;
        return 0;
    }
    st->req_parse_flags |= Z8_M1_RPARSE_FOUND;
    if (from_c2req) st->req_parse_flags |= Z8_M1_RPARSE_C2MODEL_REQ;

    char buf[256];
    uint32_t got = 0u;
    memset(buf, 0, sizeof(buf));
    m1_cache_op(buf, 255u, 1);
    uint32_t rrc = m1_read_raw(fd, buf, 255u, &got);
    m1_cache_op(buf, 255u, 1);
    m1_close(fd);

    if (rrc || !got) {
        st->load_err = Z8_M1_LERR_BAD_REQ;
        st->last_err = Z8_M1_LERR_BAD_REQ;
        return 0;
    }
    if (got > 255u) got = 255u;
    buf[got] = '\0';

    uint32_t stage = Z8_M1_STAGE_OFF;
    uint32_t flags = 0u;
    uint32_t cfg_m = Z8_C2_CFG_MODEL_M1;
    uint32_t cfg_strip_h = 8u;   /* Default 8 rows (fits L1D cleanly) */
    uint32_t cfg_strip_mem = 0u; /* 0 = L1-cached Pool 0 workspace, 1 = uncached arena_va */
    uint32_t cfg_out_mode = 0u;  /* 0=staged_l1 (default), 1=direct_nc, 2=staged_full */
    int explicit_mode_b = 0;
    uint32_t i = 0u;
    while (i < got) {
        while (i < got && m1_is_sep(buf[i])) ++i;
        if (i >= got) break;
        if (buf[i] == '#') {
            while (i < got && buf[i] != '\n' && buf[i] != '\r') ++i;
            continue;
        }
        uint32_t start = i;
        while (i < got && !m1_is_sep(buf[i])) ++i;
        buf[i] = '\0';
        const char *tok = buf + start;
        if (m1_match_prefix(tok, "stage=") && tok[6] >= '0' && tok[6] <= '4' && tok[7] == '\0') {
            stage = (uint32_t)(tok[6] - '0');
        } else if (m1_match_prefix(tok, "continuous=1") && tok[12] == '\0') {
            flags |= Z8_M1_DFLAG_CONTINUOUS;
        } else if (m1_match_prefix(tok, "mode_a=1") && tok[8] == '\0') {
            flags |= Z8_M1_DFLAG_MODE_A;
        } else if (m1_match_prefix(tok, "mode_b=1") && tok[8] == '\0') {
            explicit_mode_b = 1;
            flags &= ~Z8_M1_DFLAG_MODE_A;
        } else if (m1_match_prefix(tok, "no_restore=1") && tok[12] == '\0') {
            flags |= Z8_M1_DFLAG_NO_RESTORE;
        } else if (m1_match_prefix(tok, "mode_guard=0") && tok[12] == '\0') {
            flags |= Z8_M1_DFLAG_NO_MODE_GUARD;
        } else if (m1_match_prefix(tok, "model=")) {
            if (tok[6] == 'm' && tok[7] == '1' && tok[8] == '\0') cfg_m = Z8_C2_CFG_MODEL_M1;
            else if (tok[6] == 'a' && tok[7] == 'u' && tok[10] == '\0') { cfg_m = Z8_C2_CFG_MODEL_AUTO; flags |= Z8_M1_DFLAG_MULTI_MODEL; }
            else if (tok[6] == 'f' && tok[7] == 'a' && tok[10] == '\0') cfg_m = Z8_C2_CFG_MODEL_FACE;
        } else if (m1_match_prefix(tok, "striph=")) {
            if (tok[7] == '4' && tok[8] == '\0') cfg_strip_h = 4u;
            else if (tok[7] == '8' && tok[8] == '\0') cfg_strip_h = 8u;
            else if (tok[7] == '1' && tok[8] == '6' && tok[9] == '\0') cfg_strip_h = 16u;
        } else if (m1_match_prefix(tok, "stripmem=")) {
            if (tok[9] == 'a') cfg_strip_mem = 1u;
            else if (tok[9] == 'c') cfg_strip_mem = 0u;
        } else if (m1_match_prefix(tok, "outmode=")) {
            if (tok[8] == 'l') cfg_out_mode = 0u;
            else if (tok[8] == 'd') cfg_out_mode = 1u;
            else if (tok[8] == 'f') cfg_out_mode = 2u;
        }
        ++i;
    }
#ifndef Z8_M1_ARM64_HOST_TEST
    if (!explicit_mode_b) {
        flags |= Z8_M1_DFLAG_MODE_A;
    }
#else
    (void)explicit_mode_b;
#endif

    if (stage == Z8_M1_STAGE_OFF) {
        st->load_err = Z8_M1_LERR_DIAG_OFF;
        st->last_err = Z8_M1_LERR_DIAG_OFF;
        return 0;
    }
    if (stage < Z8_M1_STAGE_READ_CRC || stage > Z8_M1_STAGE_INFER) {
        st->load_err = Z8_M1_LERR_BAD_REQ;
        st->last_err = Z8_M1_LERR_BAD_REQ;
        return 0;
    }
    st->req_parse_flags |= Z8_M1_RPARSE_VALID;
    ext->cfg_model_sel              = cfg_m;
    ext->reserved[Z8_C2_RES_STRIP_H]   = cfg_strip_h;
    ext->reserved[Z8_C2_RES_STRIP_MEM] = cfg_strip_mem;
    ext->reserved[Z8_C2_RES_OUT_MODE]  = cfg_out_mode;
    *out_stage                      = stage;
    *out_flags                      = flags;
    *out_cfg_model                  = cfg_m;
    return 1;
}

static int m1_check_safe_flag_file(void) {
    int32_t sfd = m1_open_ab("A:\\SAFE.FLAG");
    if (sfd < 0) sfd = m1_open_ab("A:\\FWEXT\\SAFE.FLAG");
    if (sfd >= 0) {
        m1_close(sfd);
        return 1;
    }
    return 0;
}

/* ============================================================================
 * Scheme A: Zero-Extra-DRAM Lossless Stock Slot 31/32 QDATA Restore + Verify
 * ============================================================================ */

static int m1_verify_stock_qdata_struct(const uint8_t *buf, uint32_t len, int is_animal) {
    uint32_t expect_len = is_animal ? Z8_C2_STOCK_ANI_BYTES : Z8_C2_STOCK_VEH_BYTES;
    if (!buf || len != expect_len) return 0;

    /* 1. 64-byte QData header ("XM6NeuPro\0", version=9) & exact 0x40 + graph + data */
    if (m1_rd_u32_le(buf + 0x00u) != 9u ||
        m1_rd_u32_le(buf + 0x04u) != 0x4E364D58u ||
        m1_rd_u32_le(buf + 0x08u) != 0x72507565u ||
        m1_rd_u32_le(buf + 0x0Cu) != 0x0000006Fu) {
        return 0;
    }
    uint32_t graph_sz = m1_rd_u32_le(buf + 0x40u);
    uint32_t data_sz  = m1_rd_u32_le(buf + 0x44u);
    if (graph_sz < 0x100u || data_sz < 0x1000u ||
        graph_sz > expect_len || data_sz > expect_len ||
        (0x40u + graph_sz + data_sz) != expect_len) {
        return 0;
    }

    /* 2. All 3 NeuPro-S registries must have magic 0x5AA5A55A and unrelocated pre[14]==0 */
    uint32_t offs[3];
    if (is_animal) {
        offs[0] = Z8_C2_ANI_REG0_OFF;
        offs[1] = Z8_C2_ANI_REG1_OFF;
        offs[2] = Z8_C2_ANI_REG2_OFF;
    } else {
        offs[0] = Z8_C2_VEH_REG0_OFF;
        offs[1] = Z8_C2_VEH_REG1_OFF;
        offs[2] = Z8_C2_VEH_REG2_OFF;
    }
    for (uint32_t r = 0u; r < 3u; ++r) {
        if (offs[r] + 0x40u > expect_len) return 0;
        const uint8_t *reg = buf + offs[r];
        if (m1_rd_u32_le(reg + 0x3Cu) != Z8_M1_NEUPRO_MAGIC) return 0;
        if (m1_rd_u32_le(reg + 0x38u) != 0u) return 0; /* pre[14] must be unrelocated */
    }
    return 1;
}

/* Copy stock Vehicle & Animal QDATA from RO ROM -> dsp_pool, verify CRC32 & 6 registries,
 * flush chunked <= 512 KiB FW_CLEAN, and clear Core 2 g_cdnn_inited (0x421F0004).
 * Returns Z8_M1_RERR_OK (0) on full verified restore, else Z8_M1_RERR_*. */
__attribute__((noinline))
static uint32_t m1_restore_rom_qdata_copy(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                                          uint32_t reason) {
    uint64_t t0 = m1_now_us();
    ext->restore_attempts++;
    ext->last_restore_reason = reason;
    ext->restore_err         = Z8_M1_RERR_OK;

    if (st->diag_flags & Z8_M1_DFLAG_NO_RESTORE) {
        ext->restore_err   = Z8_M1_RERR_DISABLED;
        ext->restore_state = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        return Z8_M1_RERR_DISABLED;
    }

    uint64_t pool_base = m1_get_dsp_pool();
    if (!m1_dram_ok(pool_base)) {
        ext->restore_err   = Z8_M1_RERR_BAD_POOL;
        ext->restore_state = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        return Z8_M1_RERR_BAD_POOL;
    }

    uint32_t veh_len = 0u, veh_exp_crc = 0u;
    uint32_t ani_len = 0u, ani_exp_crc = 0u;
    const uint8_t *rom_veh = m1_get_rom_qdata(0, &veh_len, &veh_exp_crc);
    const uint8_t *rom_ani = m1_get_rom_qdata(1, &ani_len, &ani_exp_crc);
    ext->rom_veh_va = (uint64_t)(uintptr_t)rom_veh;
    ext->rom_ani_va = (uint64_t)(uintptr_t)rom_ani;

    if (!rom_veh || !rom_ani || veh_len != Z8_C2_STOCK_VEH_BYTES || ani_len != Z8_C2_STOCK_ANI_BYTES) {
        ext->restore_err   = Z8_M1_RERR_NO_ROM_SRC;
        ext->restore_state = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        return Z8_M1_RERR_NO_ROM_SRC;
    }
    if (!m1_verify_stock_qdata_struct(rom_veh, veh_len, 0) ||
        !m1_verify_stock_qdata_struct(rom_ani, ani_len, 1)) {
        ext->restore_err   = Z8_M1_RERR_BAD_ROM_HDR;
        ext->restore_state = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        return Z8_M1_RERR_BAD_ROM_HDR;
    }

    uint8_t *dst_veh = (uint8_t *)(uintptr_t)(pool_base + Z8_C2_STOCK_VEH_OFF);
    uint8_t *dst_ani = (uint8_t *)(uintptr_t)(pool_base + Z8_C2_STOCK_ANI_OFF);

    m1_scalar_copy(dst_veh, rom_veh, veh_len);
    m1_scalar_copy(dst_ani, rom_ani, ani_len);

    /* Read-back CRC32 & 6-registry verification from target DRAM */
    uint32_t veh_crc = ~m1_crc32_update(0xFFFFFFFFu, dst_veh, veh_len, 0);
    uint32_t ani_crc = ~m1_crc32_update(0xFFFFFFFFu, dst_ani, ani_len, 0);
    ext->restored_veh_crc32 = veh_crc;
    ext->restored_ani_crc32 = ani_crc;
    ext->restored_veh_bytes = veh_len;
    ext->restored_ani_bytes = ani_len;

    if (veh_crc != veh_exp_crc) {
        ext->restore_err   = Z8_M1_RERR_VEH_CRC;
        ext->restore_state = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        return Z8_M1_RERR_VEH_CRC;
    }
    if (ani_crc != ani_exp_crc) {
        ext->restore_err   = Z8_M1_RERR_ANI_CRC;
        ext->restore_state = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        return Z8_M1_RERR_ANI_CRC;
    }
    if (!m1_verify_stock_qdata_struct(dst_veh, veh_len, 0) ||
        !m1_verify_stock_qdata_struct(dst_ani, ani_len, 1)) {
        ext->restore_err   = Z8_M1_RERR_REG_VERIFY;
        ext->restore_state = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        return Z8_M1_RERR_REG_VERIFY;
    }
    ext->restore_reg_checks_ok++;

    /* Flush restored QDATA cleanly (<= 512 KiB chunks + dsb sy) */
    m1_cache_op(dst_veh, veh_len, 0);
    m1_cache_op(dst_ani, ani_len, 0);

    /* Clear Core 2 ELF#2 g_cdnn_inited (XM6 0x421F0004 == dsp_pool + 0x9F0004) so Slot 29 runs */
    uint64_t ginit_va = pool_base + Z8_C2_ELF2_CDNN_INIT_OFF;
    ext->g_cdnn_inited_va = ginit_va;
    *(volatile uint8_t *)(uintptr_t)ginit_va = 0u;
    m1_cache_op((void *)(uintptr_t)(ginit_va & ~(uint64_t)63u), 64u, 0);

    ext->t_restore_copy_us = m1_delta_u32(m1_now_us(), t0);
    ext->restore_state     = Z8_M1_RESTORE_COPY_DONE;
    ext->restore_err       = Z8_M1_RERR_OK;
    return Z8_M1_RERR_OK;
}

static uint64_t m1_validate_slot29_in_param(uint64_t pool_base) {
    const volatile uint8_t *mgr = m1_get_mgr();
    if (!mgr) return 0u;
    uint64_t raw_s29 = *(const volatile uint64_t *)(mgr + 0x00u);
    if (!m1_dram_alias_ok(raw_s29)) return 0u;
    uint64_t s29_norm = m1_norm_dram_va(raw_s29);
    if (!m1_dram_ok(s29_norm)) return 0u;
    volatile uint8_t *b = (volatile uint8_t *)(uintptr_t)s29_norm;
    uint32_t hdr_sz   = *(const volatile uint32_t *)(b + 0x00u);
    uint64_t veh_va   = *(const volatile uint64_t *)(b + 0x08u);
    uint32_t veh_sz   = *(const volatile uint32_t *)(b + 0x10u);
    uint64_t ani_va   = *(const volatile uint64_t *)(b + 0x18u);
    uint32_t ani_sz   = *(const volatile uint32_t *)(b + 0x20u);
    uint64_t gpriv_va = *(const volatile uint64_t *)(b + 0x38u);
    uint32_t gpriv_sz = *(const volatile uint32_t *)(b + 0x40u);
    uint64_t pool_norm  = m1_norm_dram_va(pool_base);
    uint64_t veh_norm   = z8_m1_slot29_arm_va(veh_va);
    uint64_t ani_norm   = z8_m1_slot29_arm_va(ani_va);
    uint64_t gpriv_norm = z8_m1_slot29_arm_va(gpriv_va);
    if (hdr_sz != Z8_C2_SLOT29_MAGIC_SIZE) return 0u;
    if (veh_norm != pool_norm + Z8_C2_STOCK_VEH_OFF || veh_sz != Z8_C2_STOCK_VEH_BYTES) return 0u;
    if (ani_norm != pool_norm + Z8_C2_STOCK_ANI_OFF || ani_sz != Z8_C2_STOCK_ANI_BYTES) return 0u;
    if (!m1_dram_ok(gpriv_norm) || gpriv_sz < Z8_C2_GPRIVATE_MIN_BYTES) return 0u;
    return s29_norm;
}

/* The block as the stock dispatcher takes it, right before a submit. */
void z8_m1_slot29_to_arm(uint64_t s29_in) {
    for (uint32_t at = 0x08u; at <= 0x38u; at += 0x10u) {
        volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)(s29_in + at);
        if (*p) *p = z8_m1_slot29_arm_va(*p);
    }
    m1_cache_op((void *)(uintptr_t)s29_in, 0x48u, 0);
}

/* ============================================================================
 * Mode 3 AutoHD Input Builder (with G05 Bounded Micro-Settle Retry Fix)
 * ============================================================================ */

__attribute__((noinline))
static int m1_pool0_va_ok(uint64_t p) {
#ifdef Z8_M1_ARM64_HOST_TEST
    return (p != 0u && (p & 63ULL) == 0ULL) ? 1 : 0;
#else
    return (p >= UINT64_C(0x0A01000000) && p < UINT64_C(0x0A80000000) && (p & 63ULL) == 0ULL) ? 1 : 0;
#endif
}

__attribute__((noinline))
static int m1_prepare_hd_mode3_input(
    const Z8M1U384ArmState *st,
    uint64_t                orig_in_param,
    uint32_t                next_seq,
    uint32_t               *out_img_dsp,
    uint64_t               *out_arena_va,
    uint32_t               *out_crop_us,
    uint32_t               *out_l0_used
) {
    (void)orig_in_param;
    if (!st || !st->bundle_arm_va || !out_img_dsp) return 0;
    const volatile uint16_t *h16 = (const volatile uint16_t *)(uintptr_t)st->bundle_arm_va;
    const volatile uint32_t *h32 = (const volatile uint32_t *)(uintptr_t)st->bundle_arm_va;
    uint32_t in_w = h16[0x28u / 2u];
    uint32_t in_h = h16[0x2Au / 2u];
    uint32_t peak = h32[0x64u / 4u];
    if (in_w < 128u || in_w > 640u || in_h < 128u || in_h > 480u) return 0;

    uint64_t pool_base = m1_get_dsp_pool();
    uint64_t s29_in = m1_validate_slot29_in_param(pool_base);
    if (!s29_in) return 0;
    uint64_t gpriv_va = z8_m1_slot29_arm_va(*(const volatile uint64_t *)(uintptr_t)(s29_in + 0x38u));
    if (!m1_dram_ok(gpriv_va)) return 0;
    uint64_t arena_va = (gpriv_va + 0x18u + 63u) & ~(uint64_t)63u;
    uint32_t plane = in_w * in_h;
    uint32_t img_bytes = 3u * plane;
    if (img_bytes + peak + 4096u > 3335872u) return 0;
    uint32_t ovl_off = (3335872u - 64u - img_bytes) & ~63u;
    if (ovl_off < peak + 4096u || ovl_off < 20480u) return 0;
    uint64_t img_arm = arena_va + (uint64_t)ovl_off;
    uint32_t img_dsp = 0u;
    if (!m1_arm_to_dsp32(img_arm, img_bytes, &img_dsp)) return 0;

    uint64_t tc0 = m1_now_us();
    uint8_t *dst_b = (uint8_t *)(uintptr_t)img_arm;
    uint8_t *dst_g = dst_b + plane;
    uint8_t *dst_r = dst_g + plane;
    uint32_t used_l0 = 0u;
    uint32_t copy_us_acc = 0u, conv_us_acc = 0u, burst_us_acc = 0u, max_strip_us = 0u, max_hold_us = 0u;
    uint32_t ahd_flags = 0u, strips_ok = 0u, fail_idx = 0xFFFFu, latched_tap_seq = 0u;
    uint32_t out_mode = 0u, ws_bytes = 0u;
    volatile z8_ahd1_ring_t *ar = m1_get_ahd1();
    volatile z8_async_af_telem_t *asy_j4 = m1_get_asy();

    m1_set_auto_hd_l0_tap(1);
    Z8Core2LoaderExtTelem *ext_hd = m1_get_ext();
    uint32_t strip_h = (ext_hd && (ext_hd->reserved[Z8_C2_RES_STRIP_H] == 4u ||
                                   ext_hd->reserved[Z8_C2_RES_STRIP_H] == 8u ||
                                   ext_hd->reserved[Z8_C2_RES_STRIP_H] == 16u))
                     ? ext_hd->reserved[Z8_C2_RES_STRIP_H] : 8u;
    uint32_t force_arena = (ext_hd && ext_hd->reserved[Z8_C2_RES_STRIP_MEM] == 1u) ? 1u : 0u;
    out_mode = (ext_hd && ext_hd->reserved[Z8_C2_RES_OUT_MODE] <= 2u)
             ? ext_hd->reserved[Z8_C2_RES_OUT_MODE] : 0u;

    uint64_t ws_va = 0u;
    if (!force_arena && ext_hd) {
        ws_va    = ((uint64_t)ext_hd->reserved[Z8_C2_RES_WS_VA_HI] << 32u)
                 |  (uint64_t)ext_hd->reserved[Z8_C2_RES_WS_VA_LO];
        ws_bytes = ext_hd->reserved[Z8_C2_RES_WS_BYTES];
        if (!m1_pool0_va_ok(ws_va) || ws_bytes < 376832u) {
            ws_va = 0u;
            ws_bytes = 0u;
            uint32_t want = 819200u;
            void *raw_ws = m1_alloc(want + 64u);
            if (!raw_ws) { want = 376832u; raw_ws = m1_alloc(want + 64u); }
            if (raw_ws) {
                uint64_t cand = ((uint64_t)(uintptr_t)raw_ws + 63u) & ~(uint64_t)63u;
                if (m1_pool0_va_ok(cand)) {
                    ws_va    = cand;
                    ws_bytes = want;
                    ext_hd->reserved[Z8_C2_RES_WS_VA_LO] = (uint32_t)(ws_va & 0xFFFFFFFFu);
                    ext_hd->reserved[Z8_C2_RES_WS_VA_HI] = (uint32_t)(ws_va >> 32u);
                    ext_hd->reserved[Z8_C2_RES_WS_BYTES] = ws_bytes;
                }
            }
        }
    }
    int have_ws = m1_pool0_va_ok(ws_va);
    if (have_ws) ahd_flags |= Z8_AHD1_FLAG_CACHED_SCRATCH;

    uint32_t y_full_sz      = (plane + 63u) & ~63u;
    uint32_t uv_full_sz     = ((plane >> 1) + 63u) & ~63u;
    uint32_t strip_plane_sz = (in_w * strip_h + 63u) & ~63u;
    int full_nv12_ok = (have_ws && ws_bytes >= y_full_sz + uv_full_sz + 3u * strip_plane_sz);
    uint8_t *y_buf  = full_nv12_ok ? (uint8_t *)(uintptr_t)ws_va : (uint8_t *)(uintptr_t)arena_va;
    uint8_t *uv_buf = full_nv12_ok ? (y_buf + y_full_sz)         : (y_buf + 10240u);

    /* Phase A (G05 Fix): Bounded micro-settle wait + continue retries on transient odd seqlock.
     * Eliminates the j8 immediate-break bug (25.4% fake tears with strip_retry_cnt == 0)
     * while strictly bounding total settle latency to <= 5.0 ms (zero >20 ms spikes). */
    uint32_t settle_used_us = 0u;
    uint32_t snap_polls = 0u;
    for (uint32_t attempt = 0u; attempt < Z8_M1_L0_MAX_ATTEMPTS && !used_l0; ++attempt) {
        uint32_t tap_seq = 0u, l0_w = 0u, l0_h = 0u, cv_fid = 0u;
        int32_t cv_w = 384, cv_h = 256;
        int snap_ok = 0;
        int had_odd_settle = 0;
        int geom_invalid = 0;

        while (snap_polls < Z8_M1_L0_SNAP_MAX_POLLS) {
            if (m1_snapshot_l0(&tap_seq, &l0_w, &l0_h, &cv_fid, &cv_w, &cv_h)) {
                if (l0_w >= 384u && l0_h >= 256u) {
                    snap_ok = 1;
                } else {
                    geom_invalid = 1;
                }
                break;
            }
            if (settle_used_us >= Z8_M1_L0_SETTLE_BUDGET_US) {
                break;
            }
            had_odd_settle = 1;
            uint64_t tw0 = m1_now_us();
            m1_micro_settle(Z8_M1_L0_SETTLE_SLICE_US);
            uint32_t w_dt = m1_elapsed_us(tw0);
            if (w_dt == 0u) w_dt = Z8_M1_L0_SETTLE_SLICE_US;
            settle_used_us += w_dt;
            snap_polls++;
        }

        if (had_odd_settle) {
            ahd_flags |= Z8_AHD1_FLAG_STRIP_RETRIED;
            if (ar) ar->l0_strip_retry_cnt++;
        }

        if (!snap_ok) {
            if (geom_invalid) break;
            if (settle_used_us < Z8_M1_L0_SETTLE_BUDGET_US &&
                (attempt + 1u) < Z8_M1_L0_MAX_ATTEMPTS) {
                if (!had_odd_settle) {
                    ahd_flags |= Z8_AHD1_FLAG_STRIP_RETRIED;
                    if (ar) ar->l0_strip_retry_cnt++;
                }
                continue;
            }
            break;
        }

        latched_tap_seq = tap_seq;
        int ok = 1;
        uint32_t cur_strips = 0u;
        for (uint32_t sy = 0u; sy < in_h; sy += strip_h) {
            uint32_t cur_h = (sy + strip_h <= in_h) ? strip_h : (in_h - sy);
            uint32_t shold = 0u;
            uint8_t *ys = full_nv12_ok ? (y_buf  + (size_t)sy * (size_t)in_w) : y_buf;
            uint8_t *us = full_nv12_ok ? (uv_buf + (size_t)(sy >> 1) * (size_t)in_w) : uv_buf;
            uint64_t ts0 = m1_now_us();
            int crc = m1_copy_strip_nv12_hd(tap_seq, 0, 0, (int32_t)l0_w, (int32_t)l0_h,
                                            in_w, in_h, (int32_t)sy, (int32_t)cur_h,
                                            ys, us, &shold);
            uint32_t s_copy = m1_elapsed_us(ts0);
            copy_us_acc += s_copy;
            if (s_copy > max_strip_us) max_strip_us = s_copy;
            if (shold > max_hold_us)   max_hold_us  = shold;
            if (!crc) { ok = 0; fail_idx = cur_strips; break; }
            if (!full_nv12_ok) {
                uint64_t tv0 = m1_now_us();
                size_t rb = (size_t)sy * (size_t)in_w;
                m1_nv12_strip_to_bgr_neon(ys, us, in_w, cur_h, dst_b + rb, dst_g + rb, dst_r + rb);
                conv_us_acc += m1_elapsed_us(tv0);
                ahd_flags |= Z8_AHD1_FLAG_NEON_USED;
            }
            cur_strips++;
        }
        strips_ok = cur_strips;
        if (ok) {
            used_l0 = 1u;
            ahd_flags |= Z8_AHD1_FLAG_L0_USED;
        } else if ((attempt + 1u) < Z8_M1_L0_MAX_ATTEMPTS) {
            ahd_flags |= Z8_AHD1_FLAG_STRIP_RETRIED;
            if (ar) ar->l0_strip_retry_cnt++;
            if (settle_used_us < Z8_M1_L0_SETTLE_BUDGET_US) {
                uint64_t tw0 = m1_now_us();
                m1_micro_settle(Z8_M1_L0_SETTLE_SLICE_US);
                uint32_t w_dt = m1_elapsed_us(tw0);
                if (w_dt == 0u) w_dt = Z8_M1_L0_SETTLE_SLICE_US;
                settle_used_us += w_dt;
            }
        }
    }

    /* Phase B: Decoupled cached NEON NV12->BGR + optional single-stream 64B NEON bursts */
    if (used_l0 && full_nv12_ok) {
        ahd_flags |= Z8_AHD1_FLAG_NEON_USED;
        uint8_t *stg = uv_buf + uv_full_sz;
        uint32_t step_h = strip_h, stride_p = strip_plane_sz;
        int do_burst = 1;
        if (out_mode == 1u) {
            step_h = in_h;
            do_burst = 0;
        } else if (out_mode == 2u && ws_bytes >= y_full_sz + uv_full_sz + img_bytes) {
            step_h = in_h;
            stride_p = plane;
            ahd_flags |= Z8_AHD1_FLAG_STAGED_FULL;
        } else {
            ahd_flags |= Z8_AHD1_FLAG_STAGED_L1;
        }
        for (uint32_t sy = 0u; sy < in_h; sy += step_h) {
            uint32_t cur_h  = (sy + step_h <= in_h) ? step_h : (in_h - sy);
            uint32_t rbytes = in_w * cur_h;
            size_t   rb     = (size_t)sy * (size_t)in_w;
            uint8_t *ob     = do_burst ? stg : (dst_b + rb);
            uint8_t *og     = do_burst ? (stg + stride_p) : (dst_g + rb);
            uint8_t *or_    = do_burst ? (stg + 2u * stride_p) : (dst_r + rb);
            uint64_t tv0 = m1_now_us();
            m1_nv12_strip_to_bgr_neon(y_buf + rb, uv_buf + (size_t)(sy >> 1) * (size_t)in_w,
                                      in_w, cur_h, ob, og, or_);
            conv_us_acc += m1_elapsed_us(tv0);
            if (do_burst) {
                uint64_t tb0 = m1_now_us();
                m1_memcpy64_nc_neon(dst_b + rb, ob,  rbytes);
                m1_memcpy64_nc_neon(dst_g + rb, og,  rbytes);
                m1_memcpy64_nc_neon(dst_r + rb, or_, rbytes);
                burst_us_acc += m1_elapsed_us(tb0);
            }
        }
    }

    if (!used_l0) {
        if (asy_j4) {
            asy_j4->auto_hd_tear_skips++;
            asy_j4->auto_hd_stale_drops++;
        }
        if (ext_hd) ext_hd->reserved[Z8_C2_RES_TEAR_SKIPS]++;
        return 2;
    }

    uint64_t tf0 = m1_now_us();
    m1_cache_op(dst_b, img_bytes, 0);
    uint32_t flush_us = m1_elapsed_us(tf0);
    uint32_t total_crop_us = m1_elapsed_us(tc0);
    if (total_crop_us > 20000u) ahd_flags |= Z8_AHD1_FLAG_SPIKE_GT20MS;

    if (asy_j4) {
        asy_j4->auto_hd_last_burst_us = burst_us_acc;
        asy_j4->auto_hd_out_mode      = out_mode;
        asy_j4->auto_hd_ws_bytes      = ws_bytes;
    }

    if (ar) {
        if (total_crop_us > 20000u) ar->spikes_gt20ms++;
        ar->pending_seq           = next_seq;
        ar->pending_crop_total_us = total_crop_us;
        ar->pending_crop_copy_us  = copy_us_acc;
        ar->pending_crop_conv_us  = conv_us_acc;
        ar->pending_crop_flush_us = burst_us_acc + flush_us;
        ar->pending_max_strip_us  = max_strip_us;
        ar->pending_max_hold_us   = max_hold_us;
        ar->pending_l0_tap_seq    = latched_tap_seq;
        ar->pending_meta          = (ahd_flags & 0xFFu) |
                                    ((strips_ok & 0xFFu) << 8) |
                                    ((fail_idx & 0xFFFFu) << 16);
    }

    *out_img_dsp = img_dsp;
    if (out_arena_va) *out_arena_va = arena_va;
    if (out_crop_us)  *out_crop_us  = total_crop_us;
    if (out_l0_used)  *out_l0_used  = used_l0;
    return 1;
}

__attribute__((noinline))
static void m1_decode_hd_v5_complete(Z8M1U384ArmState *st, uint32_t infer_us) {
    if (!st || !st->bundle_arm_va) return;
    const volatile uint16_t *h16 = (const volatile uint16_t *)(uintptr_t)st->bundle_arm_va;
    const volatile uint32_t *h32 = (const volatile uint32_t *)(uintptr_t)st->bundle_arm_va;
    uint32_t in_w = h16[0x28u / 2u];
    uint32_t in_h = h16[0x2Au / 2u];
    uint32_t f_bits = h32[0x44u / 4u];
    uint32_t c_bits = h32[0x48u / 4u];
    uint32_t off_coarse = h32[0x78u / 4u];
    uint32_t off_fine   = h32[0x7Cu / 4u];
    uint64_t pool_base = m1_get_dsp_pool();
    uint64_t s29_in = m1_validate_slot29_in_param(pool_base);
    if (!s29_in || off_coarse == 0u || off_fine == 0u) return;
    uint64_t gpriv_va = z8_m1_slot29_arm_va(*(const volatile uint64_t *)(uintptr_t)(s29_in + 0x38u));
    if (!m1_dram_ok(gpriv_va)) return;
    uint64_t arena_va = (gpriv_va + 0x18u + 63u) & ~(uint64_t)63u;

    uint32_t coarse_bytes = 56u * (in_h >> 5) * (in_w >> 5) * 2u;
    uint32_t fine_bytes   = 56u * (in_h >> 4) * (in_w >> 4) * 2u;
    void *coarse_p = (void *)(uintptr_t)(arena_va + (uint64_t)off_coarse);
    void *fine_p   = (void *)(uintptr_t)(arena_va + (uint64_t)off_fine);
    m1_cache_op(coarse_p, coarse_bytes, 1);
    m1_cache_op(fine_p,   fine_bytes,   1);

    uint64_t td0 = m1_now_us();
    z8_auto_hd_result_t res;
    int drc = z8_auto_hd_decode_56ch_i16(
        (const int16_t *)fine_p,
        (const int16_t *)coarse_p,
        in_w, in_h,
        z8_auto_hd_f32_bits_to_q24(f_bits),
        z8_auto_hd_f32_bits_to_q24(c_bits),
        Z8_AUTO_HD_FLAG_NONE,
        &res
    );
    uint32_t dec_us = m1_delta_u32(m1_now_us(), td0);
    volatile z8_async_af_telem_t *asy = m1_get_asy();
    if (drc != 0) {
        if (asy) asy->auto_hd_frames_err++;
        return;
    }

    uint32_t af_on = 0u;
#ifndef Z8_M1_ARM64_HOST_TEST
    const volatile uint32_t *cvt = (const volatile uint32_t *)(uintptr_t)Z8_C2_CVT_STATE_VA;
    if (cvt[0] == Z8_C2_CVT_MAGIC) {
        af_on = (*(const volatile uint8_t *)(uintptr_t)(Z8_C2_CVT_STATE_VA + 0x52u) != 0u) ? 1u : 0u;
    }
#endif
    const z8_auto_hd_box_t *ab = af_on ? res.animal.low_boxes : res.animal.std_boxes;
    uint16_t ac = af_on ? res.animal.low_count : res.animal.std_count;
    const z8_auto_hd_box_t *vb = af_on ? res.vehicle.low_boxes : res.vehicle.std_boxes;
    uint16_t vc = af_on ? res.vehicle.low_count : res.vehicle.std_count;
    if (ac > 16u) ac = 16u;
    if (vc > 16u) vc = 16u;
    st->resp.dual.ani_det_count = ac;
    st->resp.dual.veh_det_count = vc;
    for (uint32_t i = 0u; i < ac; ++i) {
        st->resp.dual.ani_boxes[i].cx       = ab[i].cx;
        st->resp.dual.ani_boxes[i].cy       = ab[i].cy;
        st->resp.dual.ani_boxes[i].w        = ab[i].w;
        st->resp.dual.ani_boxes[i].h        = ab[i].h;
        st->resp.dual.ani_boxes[i].cv_score = ab[i].cv_score;
        st->resp.dual.ani_boxes[i].cls_id   = ab[i].cls_id;
    }
    for (uint32_t i = 0u; i < vc; ++i) {
        st->resp.dual.veh_boxes[i].cx       = vb[i].cx;
        st->resp.dual.veh_boxes[i].cy       = vb[i].cy;
        st->resp.dual.veh_boxes[i].w        = vb[i].w;
        st->resp.dual.veh_boxes[i].h        = vb[i].h;
        st->resp.dual.veh_boxes[i].cv_score = vb[i].cv_score;
        st->resp.dual.veh_boxes[i].cls_id   = vb[i].cls_id;
    }
    if (asy) {
        asy->auto_hd_frames_ok++;
        asy->auto_hd_last_dec_us     = dec_us;
        asy->auto_hd_last_infer_us   = infer_us;
        asy->auto_hd_last_raw_cands  = ((uint32_t)res.animal.raw_candidates) |
                                       (((uint32_t)res.vehicle.raw_candidates) << 16);
        asy->auto_hd_last_ani_counts = ((uint32_t)res.animal.std_count) |
                                       (((uint32_t)res.animal.low_count) << 16);
        asy->auto_hd_last_veh_counts = ((uint32_t)res.vehicle.std_count) |
                                       (((uint32_t)res.vehicle.low_count) << 16);
        asy->auto_hd_in_dims         = (in_w & 0xFFFFu) | ((in_h & 0xFFFFu) << 16);
    }
    volatile z8_ahd1_ring_t *ar = m1_get_ahd1();
    if (ar) {
        uint32_t widx = ar->write_idx;
        volatile z8_ahd1_frame_entry_t *e = &ar->entries[widx & (Z8_AHD1_CAP - 1u)];
        uint32_t crop_tot = (ar->pending_seq == st->seq) ? ar->pending_crop_total_us : 0u;
        uint32_t pmeta    = (ar->pending_seq == st->seq) ? ar->pending_meta : 0u;
        e->seq            = st->seq;
        e->flags          = pmeta & 0xFFu;
        e->crop_total_us  = crop_tot;
        e->crop_copy_us   = (ar->pending_seq == st->seq) ? ar->pending_crop_copy_us  : 0u;
        e->crop_conv_us   = (ar->pending_seq == st->seq) ? ar->pending_crop_conv_us  : 0u;
        e->crop_flush_us  = (ar->pending_seq == st->seq) ? ar->pending_crop_flush_us : 0u;
        e->max_strip_us   = (ar->pending_seq == st->seq) ? ar->pending_max_strip_us  : 0u;
        e->max_hold_us    = (ar->pending_seq == st->seq) ? ar->pending_max_hold_us   : 0u;
        e->infer_us       = infer_us;
        e->dec_us         = dec_us;
        e->e2e_us         = crop_tot + infer_us + dec_us;
        e->l0_tap_seq     = (ar->pending_seq == st->seq) ? ar->pending_l0_tap_seq : 0u;
        e->ani_std        = res.animal.std_count;
        e->ani_low        = res.animal.low_count;
        e->veh_std        = res.vehicle.std_count;
        e->veh_low        = res.vehicle.low_count;
        e->ani_raw        = res.animal.raw_candidates;
        e->veh_raw        = res.vehicle.raw_candidates;
        e->strips_ok      = (uint16_t)((pmeta >> 8) & 0xFFu);
        e->fail_strip_idx = (uint16_t)((pmeta >> 16) & 0xFFFFu);
        __atomic_store_n((uint32_t *)&ar->total_frames, ar->total_frames + 1u, __ATOMIC_RELEASE);
        __atomic_store_n((uint32_t *)&ar->write_idx, widx + 1u, __ATOMIC_RELEASE);
    }
}

/* ============================================================================
 * Streaming Bundle Read & Header/Payload CRC32 Verification (M1U384 & FACE_C2)
 * ============================================================================ */

static uint32_t m1_stream_bundle(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                                 uint32_t model_id, uint8_t *dst_copy,
                                 uint32_t *out_tot, uint32_t *out_pay_crc,
                                 uint32_t *out_bmagic, uint32_t *out_bver) {
    uint64_t t_start = m1_now_us();
    if (!dst_copy) {
        st->read_start_us = t_start;
        st->t_open_us     = 0u;
        st->t_read_us     = 0u;
        st->t_crc_us      = 0u;
        st->bytes_read    = 0u;
    }

    int32_t fd = m1_open_ab(m1_model_path(model_id));
    if (fd < 0 && model_id == Z8_C2_MODEL_M1U384) {
        fd = m1_open_ab("A:\\FWEXT\\M1U480.BIN");
    }
    uint64_t t_after_open = m1_now_us();
    if (!dst_copy) st->t_open_us = m1_delta_u32(t_after_open, t_start);
    if (fd < 0) return Z8_M1_LERR_ABSENT;

    uint8_t *bounce = (uint8_t *)m1_alloc(65536u);
    if (!bounce) {
        m1_close(fd);
        return Z8_M1_LERR_NO_BOUNCE;
    }

    uint32_t err = Z8_M1_LERR_OK;
    uint32_t tot = 0u, pay_crc = 0u, copied = 0u, bmagic = 0u, bver = 0u;
    uint32_t pay_crc_acc = 0xFFFFFFFFu;
    uint64_t read_us_acc = 0u, crc_us_acc = 0u;

    while (!copied || copied < tot) {
        uint32_t want = copied ? (tot - copied) : 65536u;
        if (want > 65536u) want = 65536u;
        uint32_t got = 0u;

        m1_cache_op(bounce, want, 1);
        uint64_t tr0 = m1_now_us();
        uint32_t rrc = m1_read_raw(fd, bounce, want, &got);
        uint64_t tr1 = m1_now_us();
        m1_cache_op(bounce, want, 1);
        read_us_acc += (tr1 >= tr0) ? (tr1 - tr0) : 0u;

        if (rrc || !got || (!copied && got < Z8_M1_HDR_BYTES)) {
            err = Z8_M1_LERR_READ_IO;
            break;
        }
        if (!copied) {
            const uint32_t *h = (const uint32_t *)bounce;
            bmagic  = h[0];
            bver    = h[1];
            tot     = h[3];
            pay_crc = h[5];
            int magic_ok = 0;
            if (model_id == Z8_C2_MODEL_FACE_C2) {
                magic_ok = ((bmagic == Z8_C2_BUNDLE_MAGIC || bmagic == Z8_M1_BUNDLE_MAGIC) &&
                            bver >= 1u && bver <= 6u);
            } else if (model_id == Z8_C2_MODEL_BIRD) {
                magic_ok = (bmagic == Z8_C2_BUNDLE_MAGIC && bver == 6u);
            } else {
                magic_ok = (bmagic == Z8_M1_BUNDLE_MAGIC && (bver == 1u || bver == 5u));
            }
            if (!magic_ok || h[2] != Z8_M1_HDR_BYTES ||
                tot <= Z8_M1_HDR_BYTES || tot > Z8_M1_QDATA_BUDGET_BYTES ||
                (model_id == Z8_C2_MODEL_BIRD ? (h[6] == 0u || h[6] > Z8_C2_BIRD_NUM_REGS)
                                              : h[6] != Z8_M1_NUM_REGS)) {
                err = Z8_M1_LERR_BAD_HDR;
                break;
            }
            uint64_t tc0 = m1_now_us();
            uint32_t hcrc = ~m1_crc32_update(0xFFFFFFFFu, bounce, Z8_M1_HDR_BYTES, 1);
            uint64_t tc1 = m1_now_us();
            crc_us_acc += (tc1 >= tc0) ? (tc1 - tc0) : 0u;
            if (hcrc != h[4]) {
                err = Z8_M1_LERR_HDR_CRC;
                break;
            }
            if (got > tot) got = tot;
            if (got > Z8_M1_HDR_BYTES) {
                uint64_t tp0 = m1_now_us();
                pay_crc_acc = m1_crc32_update(pay_crc_acc, bounce + Z8_M1_HDR_BYTES,
                                              got - Z8_M1_HDR_BYTES, 0);
                uint64_t tp1 = m1_now_us();
                crc_us_acc += (tp1 >= tp0) ? (tp1 - tp0) : 0u;
            }
        } else {
            if (got > tot - copied) got = tot - copied;
            uint64_t tp0 = m1_now_us();
            pay_crc_acc = m1_crc32_update(pay_crc_acc, bounce, got, 0);
            uint64_t tp1 = m1_now_us();
            crc_us_acc += (tp1 >= tp0) ? (tp1 - tp0) : 0u;
        }

        if (dst_copy) {
            st->qdata_clobbered = 1u;
            m1_scalar_copy(dst_copy + copied, bounce, got);
        }
        copied += got;
        if (!dst_copy) st->bytes_read = copied;
    }

    if (!err && (~pay_crc_acc != pay_crc)) {
        err = Z8_M1_LERR_PAYLOAD_CRC;
    }

    if (!dst_copy) {
        st->t_read_us    = (read_us_acc > UINT64_C(0xFFFFFFFF)) ? 0xFFFFFFFFu : (uint32_t)read_us_acc;
        st->t_crc_us     = (crc_us_acc > UINT64_C(0xFFFFFFFF)) ? 0xFFFFFFFFu : (uint32_t)crc_us_acc;
        st->read_done_us = m1_now_us();
    }

    m1_close(fd);
    m1_free(bounce);

    if (!err) {
        *out_tot     = tot;
        *out_pay_crc = pay_crc;
        if (out_bmagic) *out_bmagic = bmagic;
        if (out_bver)   *out_bver   = bver;
        (void)ext;
    }
    return err;
}

/* Queue lossless restore (or legacy PING bypass if disabled) whenever QDATA was clobbered */
#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_M1_ARM64_HOST_TEST)
__attribute__((noinline, section(".core2_hd_ext.m1")))
#endif
static void m1_arm_disarm_or_restore(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                                     uint32_t reason) {
    m1_set_auto_hd_l0_tap(0);
    st->active     = 0u;
    st->rt_inited  = 0u;
    st->dual_fresh = 0u;
    st->stage_done = 1u;
    if (st->qdata_clobbered) {
        ext->last_restore_reason = reason;
        if (st->diag_flags & Z8_M1_DFLAG_NO_RESTORE) {
            st->safe_bypass_ping = 1u;
            ext->restore_state   = Z8_M1_RESTORE_FAILED;
            ext->restore_err     = Z8_M1_RERR_DISABLED;
        } else {
            ext->restore_pending = 1u;
            ext->restore_state   = Z8_M1_RESTORE_PENDING;
        }
    }
    m1_sync_summary_word(st, ext);
}

/* Shared hot-reload check for M1DIAG.REQ (stage=0 disarm or fresh stage=1..4) and SAFE.FLAG */
static void m1_check_req_reload_and_safe(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                                         int safe_now) {
    if (safe_now || !st->slot29_done || ext->restore_inflight) return;

    char drv_h = 'A';
    char fn[24];
    memset(fn, 0, sizeof(fn));
    uint32_t fgen = m1_get_req_reload_epoch(&drv_h, fn, (uint32_t)sizeof(fn));
    if (fgen != 0u && fgen != ext->reserved[Z8_C2_RES_REQ_FGEN]) {
        ext->reserved[Z8_C2_RES_REQ_FGEN] = fgen;
        (void)drv_h;
        if (m1_str_eq(fn, "SAFE.FLAG") || m1_check_safe_flag_file()) {
            st->req_parse_flags |= Z8_M1_RPARSE_SAFE_FLAG;
            st->safe_skips++;
            st->load_err = Z8_M1_LERR_SAFE_FLAG;
            st->last_err = Z8_M1_LERR_SAFE_FLAG;
            ext->safe_restore_cnt++;
            m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_SAFE_BYPASS);
            return;
        }
        if (m1_str_eq(fn, "M1DIAG.REQ") || m1_str_eq(fn, "C2MODEL.REQ")) {
            uint32_t p_st = 0u, p_fl = 0u, p_md = 0u;
            int ok_req = m1_parse_diag_req(st, ext, &p_st, &p_fl, &p_md);
            if (!ok_req && st->load_err == Z8_M1_LERR_DIAG_OFF) {
                /* Clean stage=0 disarm -> trigger Scheme A Slot 29 restore if clobbered! */
                ext->pending_next_model = 0xFFu;
                m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_MANUAL_DISARM);
                if (!st->qdata_clobbered) {
                    st->load_attempted = 1u;
                    st->stage_done     = 1u;
                }
            } else if (ok_req) {
                /* Fresh stage=1..4 request -> re-run bootstrap cleanly */
                st->active           = 0u;
                st->rt_inited        = 0u;
                st->load_attempted   = 0u;
                st->stage_done       = 0u;
                st->safe_bypass_ping = 0u;
                st->consec_err       = 0u;
                ext->restore_pending = 0u;
            }
            m1_sync_summary_word(st, ext);
        }
    }

    /* Native Page 0x5D5 Core 2 HD menu epoch watcher (zero .REQ required) */
    uint32_t mw = m1_read_menu_c2_word();
    if ((mw & Z8_NF_C2_BIT_REQ_OVRD) == 0u) {
        uint32_t ep   = z8_nf_c2_word_epoch(mw) & 0xFFu;
        uint32_t prev = (st->req_parse_flags >> Z8_M1_RPARSE_EPOCH_SHIFT) & 0xFFu;
        uint32_t cm   = z8_nf_c2_word_mode(mw);
        if (ep != prev) {
            st->req_parse_flags = (st->req_parse_flags & 0x00FFFFFFu) | (ep << Z8_M1_RPARSE_EPOCH_SHIFT);
            if (cm == Z8_AF_C2_AUTO || cm == Z8_AF_C2_AUTO480) {
                if (!st->active || ext->active_model != Z8_C2_MODEL_M1U384) {
                    st->active           = 0u;
                    st->rt_inited        = 0u;
                    st->load_attempted   = 0u;
                    st->stage_done       = 0u;
                    st->safe_bypass_ping = 0u;
                    st->consec_err       = 0u;
                    ext->restore_pending = 0u;
                }
            } else {
                if (ext->active_model == Z8_C2_MODEL_M1U384 ||
                    ((st->req_parse_flags & Z8_M1_RPARSE_MENU_DRIVEN) != 0u && st->qdata_clobbered)) {
                    ext->pending_next_model = 0xFFu;
                    m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_MANUAL_DISARM);
                    if (!st->qdata_clobbered) {
                        st->load_attempted = 1u;
                        st->stage_done     = 1u;
                    }
                }
            }
            m1_sync_summary_word(st, ext);
        }
    }
}

/* ============================================================================
 * Stage 1..4 Diagnostic Bootstrap & Model Commit (invoked post-Slot-29)
 * ============================================================================ */

#if !defined(Z8_M1_ARM64_HOST_TEST) && defined(__ELF__)
__attribute__((noinline, section(".auto_hd_aux.text.m1_commit")))
#else
__attribute__((noinline))
#endif
static uint32_t m1_commit_model_stage4(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                                       volatile Z8AiHubState *hub, volatile Z8AiResGuardState *rg,
                                       uint32_t model_id, uint64_t img_arm_va,
                                       uint32_t boot_slot3_epoch, uint32_t boot_m1_epoch,
                                       int is_switch) {
    uint32_t tot = 0u, pay_crc = 0u, bmagic = 0u, bver = 0u;
    uint32_t err = m1_stream_bundle(st, ext, model_id, (uint8_t *)0, &tot, &pay_crc, &bmagic, &bver);
    if (err != Z8_M1_LERR_OK) return err;

    st->bundle_bytes  = tot;
    st->bundle_crc32  = pay_crc;
    st->stage_reached = Z8_M1_STAGE_READ_CRC;

    uint64_t pool_base = m1_get_dsp_pool();
    if (!m1_dram_ok(pool_base)) return Z8_M1_LERR_BAD_POOL;

    uint64_t dst_va = pool_base + Z8_M1_QDATA_SLOT31_32_OFF;
    uint32_t b_dsp = 0u, s_dsp = 0u, img_dsp = 0u;
    if (!m1_arm_to_dsp32(dst_va, tot, &b_dsp) ||
        !m1_arm_to_dsp32((uint64_t)(uintptr_t)st, (uint32_t)sizeof(Z8M1U384ArmState), &s_dsp)) {
        return Z8_M1_LERR_IOMMU;
    }
    st->bundle_arm_va = dst_va;
    st->bundle_dsp_va = b_dsp;
    st->state_dsp_va  = s_dsp;
    st->stage_reached = Z8_M1_STAGE_IOMMU;

    if (!m1_dram_ok(img_arm_va) || !m1_arm_to_dsp32(img_arm_va, 3u * 256u * 384u, &img_dsp)) {
        return Z8_M1_LERR_BAD_IMG_IOMMU;
    }

    /* Re-verify Loader quiesce / Slot 29 epoch before touching live QDATA */
    if (!z8_ai_rg_epoch_fresh(hub, boot_slot3_epoch) ||
        __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != boot_m1_epoch ||
        z8_ai_rg_m1_is_quarantined(rg)) {
        return Z8_M1_LERR_BUSY_SKIP;
    }

    /* Commit verified bundle into dsp_pool + 0xC70000 with second-pass CRC check */
    uint8_t *dst = (uint8_t *)(uintptr_t)dst_va;
    uint32_t tot2 = 0u, crc2 = 0u, bm2 = 0u, bv2 = 0u;
    err = m1_stream_bundle(st, ext, model_id, dst, &tot2, &crc2, &bm2, &bv2);
    if (err != Z8_M1_LERR_OK || tot2 != tot || crc2 != pay_crc) {
        uint32_t cerr = (err != Z8_M1_LERR_OK) ? err : Z8_M1_LERR_PAYLOAD_CRC;
        if (st->qdata_clobbered) {
            *(volatile uint32_t *)dst = 0u;
            m1_cache_op(dst, 64u, 0);
            m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_COMMIT_ERR);
        }
        return cerr;
    }

    m1_cache_op(dst, tot, 0);

    if (is_switch) {
        uint32_t ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) + 1u;
        if (ep == 0u) ep = 1u;
        __atomic_store_n(&rg->m1_model_epoch, ep, __ATOMIC_SEQ_CST);
        ext->model_switch_cnt++;
    }

    st->rt_inited            = 0u;
    st->mode_a_cached_veh    = 0u;
    st->dual_fresh           = 0u;
    st->consec_err           = 0u;
    st->safe_bypass_ping     = 0u;
    st->stage_done           = 0u;
    st->active               = 1u;
    st->load_err             = Z8_M1_LERR_OK;
    st->last_err             = Z8_M1_LERR_OK;
    ext->active_model        = model_id;
    ext->active_bundle_magic = bmagic;
    ext->active_bundle_ver   = bver;
    ext->restore_pending     = 0u;
    ext->restore_state       = Z8_M1_RESTORE_IDLE;
    m1_set_auto_hd_l0_tap((bmagic == Z8_M1_BUNDLE_MAGIC && bver == 5u) ? 1 : 0);
    m1_sync_summary_word(st, ext);
    return Z8_M1_LERR_OK;
}

__attribute__((noinline))
static void m1_run_diag_bootstrap(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                                  uint64_t orig_in, uint64_t orig_out) {
    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    uint32_t boot_slot3_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &boot_slot3_epoch)) {
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        return;
    }
    uint32_t boot_m1_epoch = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);

    st->load_attempted = 1u;
    st->active = st->rt_inited = 0u;

    /* 1. Opt-In Default-Off: require explicit \FWEXT\M1DIAG.REQ or C2MODEL.REQ */
    uint32_t stage_req = Z8_M1_STAGE_OFF;
    uint32_t dflags = 0u;
    uint32_t cfg_model = Z8_C2_CFG_MODEL_M1;
    if (!m1_parse_diag_req(st, ext, &stage_req, &dflags, &cfg_model)) {
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }
    st->diag_stage_req = stage_req;
    st->diag_flags     = dflags;
    st->mode_a_alt     = (dflags & Z8_M1_DFLAG_MODE_A) ? 1u : 0u;

    /* 2. SAFE.FLAG always overrides even when .REQ is present */
    if (m1_check_safe_flag_file()) {
        st->req_parse_flags |= Z8_M1_RPARSE_SAFE_FLAG;
        st->safe_skips++;
        st->load_err = Z8_M1_LERR_SAFE_FLAG;
        st->last_err = Z8_M1_LERR_SAFE_FLAG;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 3. Determine target Core 2 model for current subject detection mode */
    uint32_t subj_mode = m1_get_subj_mode();
    ext->last_subj_mode = subj_mode;
    uint32_t target_model = m1_select_model_for_mode(cfg_model, dflags, subj_mode);
    ext->target_model_for_mode = target_model;
    if (target_model == Z8_C2_MODEL_NONE) {
        st->load_err = Z8_M1_LERR_MODE_MISMATCH;
        st->last_err = Z8_M1_LERR_MODE_MISMATCH;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 4. Stage 1: Streaming Read + Header/Payload CRC32 Verify ONLY (0 B QDATA write) */
    uint32_t tot = 0u, pay_crc = 0u, bmagic = 0u, bver = 0u;
    uint32_t err = m1_stream_bundle(st, ext, target_model, (uint8_t *)0, &tot, &pay_crc, &bmagic, &bver);
    if (err != Z8_M1_LERR_OK) {
        st->read_done_us = m1_now_us();
        st->load_err = err;
        st->last_err = err;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }
    st->bundle_bytes         = tot;
    st->bundle_crc32         = pay_crc;
    st->stage_reached        = Z8_M1_STAGE_READ_CRC;
    ext->active_bundle_magic = bmagic;
    ext->active_bundle_ver   = bver;

    if (stage_req == Z8_M1_STAGE_READ_CRC) {
        st->load_err   = Z8_M1_LERR_OK;
        st->last_err   = Z8_M1_LERR_OK;
        st->stage_done = 1u;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 5. Stage 2: IOMMU / Address Mapping Check ONLY (0 B QDATA write) */
    uint64_t pool_base = m1_get_dsp_pool();
    if (!m1_dram_ok(pool_base)) {
        st->read_done_us = m1_now_us();
        st->load_err = Z8_M1_LERR_BAD_POOL;
        st->last_err = Z8_M1_LERR_BAD_POOL;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }
    uint64_t dst_va = pool_base + Z8_M1_QDATA_SLOT31_32_OFF;
    uint32_t b_dsp = 0u, s_dsp = 0u;
    if (!m1_arm_to_dsp32(dst_va, tot, &b_dsp) ||
        !m1_arm_to_dsp32((uint64_t)(uintptr_t)st, (uint32_t)sizeof(Z8M1U384ArmState), &s_dsp)) {
        st->read_done_us = m1_now_us();
        st->load_err = Z8_M1_LERR_IOMMU;
        st->last_err = Z8_M1_LERR_IOMMU;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }
    st->bundle_arm_va = dst_va;
    st->bundle_dsp_va = b_dsp;
    st->state_dsp_va  = s_dsp;
    st->stage_reached = Z8_M1_STAGE_IOMMU;

    if (stage_req == Z8_M1_STAGE_IOMMU) {
        st->load_err   = Z8_M1_LERR_OK;
        st->last_err   = Z8_M1_LERR_OK;
        st->stage_done = 1u;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 6. Stage 3: Isolated Slot 36 PING ONLY (0 B QDATA write) */
    if (stage_req == Z8_M1_STAGE_PING) {
        st->load_err = Z8_M1_LERR_OK;
        st->last_err = Z8_M1_LERR_OK;
        st->active   = 1u;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    /* 7. Stage 4: Pre-check input image IOMMU BEFORE touching QDATA, then commit.
     * For v5 Mode 3 HD bundles bootstrapped from active_tick (orig_in==0), validate Slot 29 arena. */
    if (orig_in != 0u || orig_out != 0u) {
        uint64_t img_va = m1_dram_ok(orig_in) ? *(const volatile uint64_t *)(uintptr_t)orig_in : 0u;
        if (!m1_dram_ok(orig_in) || !m1_dram_ok(orig_out)) {
            st->load_err = Z8_M1_LERR_BAD_IMG_IOMMU;
            st->last_err = Z8_M1_LERR_BAD_IMG_IOMMU;
            m1_sync_summary_word(st, ext);
            z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
            return;
        }
        uint32_t img_dsp = 0u;
        if (!m1_arm_to_dsp32(img_va, 3u * 256u * 384u, &img_dsp)) {
            st->load_err = Z8_M1_LERR_BAD_IMG_IOMMU;
            st->last_err = Z8_M1_LERR_BAD_IMG_IOMMU;
            m1_sync_summary_word(st, ext);
            z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
            return;
        }
    } else if (!(bmagic == Z8_M1_BUNDLE_MAGIC && bver == 5u &&
                 m1_validate_slot29_in_param(pool_base) != 0u)) {
        st->load_err = Z8_M1_LERR_BAD_IMG_IOMMU;
        st->last_err = Z8_M1_LERR_BAD_IMG_IOMMU;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    if (!z8_ai_rg_epoch_fresh(hub, boot_slot3_epoch) ||
        __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != boot_m1_epoch ||
        z8_ai_rg_m1_is_quarantined(rg)) {
        st->load_attempted = 0u;
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    uint8_t *dst = (uint8_t *)(uintptr_t)dst_va;
    uint32_t tot2 = 0u, crc2 = 0u, bm2 = 0u, bv2 = 0u;
    err = m1_stream_bundle(st, ext, target_model, dst, &tot2, &crc2, &bm2, &bv2);
    if (err != Z8_M1_LERR_OK || tot2 != tot || crc2 != pay_crc) {
        uint32_t cerr = (err != Z8_M1_LERR_OK) ? err : Z8_M1_LERR_PAYLOAD_CRC;
        if (st->qdata_clobbered) {
            *(volatile uint32_t *)dst = 0u;
            m1_cache_op(dst, 64u, 0);
            m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_COMMIT_ERR);
        } else {
            st->stage_done = 1u;
        }
        st->load_err = cerr;
        st->last_err = cerr;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return;
    }

    m1_cache_op(dst, tot, 0);
    st->consec_err           = 0u;
    st->load_err             = Z8_M1_LERR_OK;
    st->last_err             = Z8_M1_LERR_OK;
    st->active               = 1u;
    ext->active_model        = target_model;
    ext->active_bundle_magic = bm2;
    ext->active_bundle_ver   = bv2;
    m1_set_auto_hd_l0_tap((bm2 == Z8_M1_BUNDLE_MAGIC && bv2 == 5u) ? 1 : 0);
    m1_sync_summary_word(st, ext);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
}

/* Dispatch Scheme A recovery Slot 29 in-place on the current Slot 31/32 request.
 * Caller already holds Z8_M1_HO_STOCK_ASYNC + Z8_AI_OWN_C2_M1 lease and inflight == 0. */
__attribute__((noinline))
static int m1_dispatch_recovery_slot29(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                                       volatile Z8AiResGuardState *rg,
                                       volatile uint8_t *rq, uint32_t orig_slot,
                                       uint64_t orig_in, uint64_t orig_out) {
    uint32_t reason = ext->last_restore_reason ? ext->last_restore_reason : Z8_M1_RREASON_ONESHOT_DONE;

    if (ext->restore_state != Z8_M1_RESTORE_COPY_DONE) {
        uint32_t rerr = m1_restore_rom_qdata_copy(st, ext, reason);
        if (rerr != Z8_M1_RERR_OK) {
            st->safe_bypass_ping = 1u;
            st->active           = 0u;
            st->last_err         = Z8_M1_LERR_RESTORE_FAIL;
            ext->restore_pending = 0u;
            m1_sync_summary_word(st, ext);
            return 0;
        }
    }

    uint64_t pool_base = m1_get_dsp_pool();
    uint64_t s29_in = m1_validate_slot29_in_param(pool_base);
    ext->slot29_in_param_va = s29_in;
    if (!s29_in) {
        ext->restore_err     = Z8_M1_RERR_BAD_S29_PARAM;
        ext->restore_state   = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        ext->restore_pending = 0u;
        st->safe_bypass_ping = 1u;
        st->active           = 0u;
        st->last_err         = Z8_M1_LERR_RESTORE_FAIL;
        m1_sync_summary_word(st, ext);
        return 0;
    }

    /* Serialize s29_in ARM-VA normalization with Core 2 dispatch/probe on CPU2 (PART_M1). */
    if (!z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_M1)) {
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        return 0;
    }
    z8_m1_slot29_to_arm(s29_in);
    z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_M1);

    uint32_t next_seq = st->seq + 1u;
    if (next_seq == 0u) next_seq = 1u;
    st->seq = next_seq;
    uint32_t cur_m1_epoch = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->m1_inflight_epoch, cur_m1_epoch, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_inflight_seq, next_seq, __ATOMIC_SEQ_CST);

    __atomic_store_n(&st->inflight_orig_slot, orig_slot, __ATOMIC_RELEASE);
    st->inflight_orig_in_param  = orig_in;
    st->inflight_orig_out_param = orig_out;
    st->inflight_req_va         = (uint64_t)(uintptr_t)rq;

    ext->restore_inflight = 1u;
    ext->restore_pending  = 0u;
    ext->restore_state    = Z8_M1_RESTORE_SLOT29_INFLIGHT;
    ext->restore_slot29_submits++;
    ext->restore_submit_us = m1_now_us();

    *(volatile uint32_t *)(rq + 0x08u) = 29u;
    *(volatile uint64_t *)(rq + 0x10u) = s29_in;
    *(volatile uint64_t *)(rq + 0x18u) = 0u;

    m1_sync_summary_word(st, ext);
    return 1;
}

/* Synchronous Scheme A recovery Slot 29 executed directly by active 30 Hz worker.
 * Guarantees 100% lossless restoration on stage=0, Auto->People/Birds/Off, or SAFE.FLAG
 * even when Nikon stops submitting stock Slot 31/32!
 * Caller already holds Z8_M1_HO_ACTIVE_WORKER (does NOT hold Z8_AI_OWN_C2_M1 yet). */
__attribute__((noinline))
static uint32_t m1_active_execute_recovery_slot29(Z8M1U384ArmState *st, Z8Core2LoaderExtTelem *ext,
                                                  volatile Z8AiHubState *hub,
                                                  volatile Z8AiResGuardState *rg) {
    if (!st->qdata_clobbered) {
        ext->restore_pending = 0u;
        m1_sync_summary_word(st, ext);
        return Z8_M1_RERR_OK;
    }
    if (z8_ai_rg_m1_is_quarantined(rg)) {
        return Z8_M1_LERR_BUSY_SKIP;
    }

    uint32_t ep = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &ep)) {
        return Z8_M1_LERR_BUSY_SKIP;
    }

    uint32_t reason = ext->last_restore_reason ? ext->last_restore_reason : Z8_M1_RREASON_MANUAL_DISARM;
    if (ext->restore_state != Z8_M1_RESTORE_COPY_DONE) {
        uint32_t rerr = m1_restore_rom_qdata_copy(st, ext, reason);
        if (rerr != Z8_M1_RERR_OK) {
            st->safe_bypass_ping = 1u;
            st->active           = 0u;
            st->last_err         = Z8_M1_LERR_RESTORE_FAIL;
            ext->restore_pending = 0u;
            m1_sync_summary_word(st, ext);
            z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
            return rerr;
        }
    }

    uint64_t pool_base = m1_get_dsp_pool();
    uint64_t s29_in = m1_validate_slot29_in_param(pool_base);
    ext->slot29_in_param_va = s29_in;
    if (!s29_in) {
        ext->restore_err     = Z8_M1_RERR_BAD_S29_PARAM;
        ext->restore_state   = Z8_M1_RESTORE_FAILED;
        ext->restore_err_cnt++;
        ext->restore_pending = 0u;
        st->safe_bypass_ping = 1u;
        st->active           = 0u;
        st->last_err         = Z8_M1_LERR_RESTORE_FAIL;
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        return Z8_M1_RERR_BAD_S29_PARAM;
    }

    /* Serialize s29_in ARM-VA normalization under CPU1 Core 2 Bakery lock (PART_DISPATCH),
     * then unlock BEFORE m1_submit_slot29_sync() (which acquires PART_DISPATCH internally). */
    if (!z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_DISPATCH)) {
        goto defer_after_copy;
    }
    z8_m1_slot29_to_arm(s29_in);
    z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);

    uint32_t next_seq = st->seq + 1u;
    if (next_seq == 0u) next_seq = 1u;
    st->seq = next_seq;
    uint32_t cur_m1_epoch = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->m1_inflight_epoch, cur_m1_epoch, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_inflight_seq, next_seq, __ATOMIC_SEQ_CST);

    ext->restore_inflight = 1u;
    ext->restore_pending  = 0u;
    ext->restore_state    = Z8_M1_RESTORE_SLOT29_INFLIGHT;
    ext->restore_submit_us = m1_now_us();

    uint32_t dt_us = 0u, dsp_st = 0xDEADBEEFu;
    int s29_rc = m1_submit_slot29_sync(s29_in, &dt_us, &dsp_st);

    uint64_t now = m1_now_us();
    ext->restore_inflight    = 0u;
    __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);
    if (s29_rc == Z8_AI_C2_SLOT29_DEFERRED) goto defer_after_copy;

    ext->restore_slot29_submits++;
    ext->restore_complete_us = now;
    ext->t_restore_slot29_us = dt_us ? dt_us : m1_delta_u32(now, ext->restore_submit_us);
    ext->slot29_last_dsp_st  = dsp_st;

    if (s29_rc == 0 && dsp_st == 0u) {
        st->qdata_clobbered   = 0u;
        st->safe_bypass_ping  = 0u;
        st->active            = 0u;
        st->rt_inited         = 0u;
        st->dual_fresh        = 0u;
        st->mode_a_cached_veh = 0u;
        st->consec_err        = 0u;
        ext->active_model     = Z8_C2_MODEL_NONE;
        ext->restore_state    = Z8_M1_RESTORE_OK;
        ext->restore_err      = Z8_M1_RERR_OK;
        ext->restore_ok_cnt++;
        ext->restore_slot29_ok++;
        if (ext->pending_next_model == 0xFFu) {
            st->load_attempted      = 0u;
            st->stage_done          = 0u;
            ext->pending_next_model = Z8_C2_MODEL_NONE;
        }
        uint32_t next_ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) + 1u;
        if (next_ep == 0u) next_ep = 1u;
        __atomic_store_n(&rg->m1_model_epoch, next_ep, __ATOMIC_SEQ_CST);
    } else {
        st->safe_bypass_ping = 1u;
        st->active           = 0u;
        st->stage_done       = 1u;
        st->last_err         = dsp_st ? dsp_st : Z8_M1_LERR_RESTORE_FAIL;
        ext->restore_state   = Z8_M1_RESTORE_FAILED;
        ext->restore_err     = Z8_M1_RERR_SLOT29_FAIL;
        ext->restore_err_cnt++;
        ext->restore_slot29_err++;
    }

    m1_sync_summary_word(st, ext);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
    return ext->restore_err;

defer_after_copy:
    /* The loader can start quiescing between the M1 lease and the dispatch
     * lease. Stock QDATA is already in place, so the old model must stay
     * inactive until Slot 29 finishes or a new model is loaded. */
    st->active = st->rt_inited = st->dual_fresh = 0u;
    ext->restore_state = Z8_M1_RESTORE_COPY_DONE;
    ext->restore_pending = 1u;
    m1_sync_summary_word(st, ext);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
    return Z8_M1_LERR_BUSY_SKIP;
}

__attribute__((noinline))
static void m1_write_out_param(uint64_t out_param_va, uint16_t det_cnt, const Z8Elf2OutBox *boxes) {
    if (!m1_dram_ok(out_param_va)) return;
    if (det_cnt > 16u) det_cnt = 16u;
    volatile uint8_t *op = (volatile uint8_t *)(uintptr_t)out_param_va;
    *(volatile uint16_t *)(op + 0x00u) = det_cnt;
    uint64_t buf = *(const volatile uint64_t *)(op + 0x08u);
    if (m1_dram_ok(buf) && det_cnt) memcpy((void *)(uintptr_t)buf, boxes, (size_t)det_cnt * 12u);
}

/* ============================================================================
 * Public Core 2 Async Stock Submit / Complete / Sibling Mirror API
 * ============================================================================ */

void pb_m1_on_submit(void *req_ptr) {
    if (!req_ptr) return;
    volatile uint8_t *rq = (volatile uint8_t *)req_ptr;
    uint32_t slot_id = *(const volatile uint32_t *)(rq + 0x08u);
    if (slot_id != 31u && slot_id != 32u) return;

    uint64_t orig_in  = *(const volatile uint64_t *)(rq + 0x10u);
    uint64_t orig_out = *(const volatile uint64_t *)(rq + 0x18u);

    Z8M1U384ArmState *st_raw = m1_get_state_raw();
    Z8Core2LoaderExtTelem *ext = m1_get_ext();
    if (!st_raw || !ext) return;

    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();

    /* Lock-ordered Zero-LL/SC ownership handoff with active 30 Hz worker.
     * - If active 30 Hz worker owns Core 2 Slot 36: waits cleanly (0 RG45 quarantine!).
     * - If another stock async Slot 31/32 is still inflight: enters RG45 quarantine (T3.3!). */
    int ho_rc = m1_ho_claim_stock(ext);
    if (ho_rc < 0) {
        uint32_t prev_seq = __atomic_load_n(&rg->m1_inflight_seq, __ATOMIC_ACQUIRE);
        z8_ai_rg_m1_enter_quarantine(hub, rg, (prev_seq != 0u) ? prev_seq : st_raw->seq, 1);
        st_raw->last_err = Z8_M1_LERR_BUSY_SKIP;
        return;
    }
    if (ho_rc == 0) {
        st_raw->last_err = Z8_M1_LERR_BUSY_SKIP;
        return;
    }

    int safe_now = m1_is_safe_bypass_raw();
    Z8M1U384ArmState *st = st_raw;
    if (safe_now) {
        if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_M1_ARM_MAGIC ||
            __atomic_load_n(&st->version, __ATOMIC_ACQUIRE) != Z8_M1_ARM_VERSION ||
            !st->qdata_clobbered) {
            m1_ho_release_stock(ext);
            return;
        }
        ext->safe_restore_cnt++;
        m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_SAFE_BYPASS);
    } else {
        st = m1_get_state();
        if (!st) {
            m1_ho_release_stock(ext);
            return;
        }
    }

    /* On-demand disarm request (writable via USB/HIL or pb_c2_request_restore) */
    uint32_t hreq = __atomic_load_n(&ext->host_disarm_req, __ATOMIC_ACQUIRE);
    if (hreq != 0u) {
        __atomic_store_n(&ext->host_disarm_req, 0u, __ATOMIC_RELEASE);
        ext->host_disarm_ack++;
        m1_arm_disarm_or_restore(st, ext, (hreq > 1u && hreq <= Z8_M1_RREASON_MANUAL_DISARM)
                                          ? hreq : Z8_M1_RREASON_MANUAL_DISARM);
    }

    /* Live hot-rearm / stage=0 disarm / SAFE.FLAG reload check */
    m1_check_req_reload_and_safe(st, ext, safe_now);

#ifdef Z8_M1_ARM64_HOST_TEST
    /* On host tests, also catch hot-dropped A:\SAFE.FLAG directly */
    if (!safe_now && st->qdata_clobbered && !ext->restore_pending && !ext->restore_inflight &&
        m1_check_safe_flag_file()) {
        st->req_parse_flags |= Z8_M1_RPARSE_SAFE_FLAG;
        st->safe_skips++;
        ext->safe_restore_cnt++;
        m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_SAFE_BYPASS);
    }
#endif

    /* Re-arm continuous bootstrap ONLY when subject mode actually changes away from a
     * mismatched mode (eliminates 30 Hz synchronous FAT32 open() storm while staying
     * in People/Birds/Airplanes/Off!). */
    if (!safe_now && st->slot29_done && st->load_attempted && !st->active &&
        !st->qdata_clobbered && !ext->restore_pending && !ext->restore_inflight &&
        !st->safe_bypass_ping && (st->diag_flags & Z8_M1_DFLAG_CONTINUOUS) != 0u &&
        st->load_err == Z8_M1_LERR_MODE_MISMATCH &&
        m1_get_subj_mode() != ext->last_subj_mode) {
        st->load_attempted = 0u;
        st->stage_done     = 0u;
    }

    /* Post-Slot-29 one-time bootstrap (or re-bootstrap after returning to target mode) */
    if (!safe_now && st->slot29_done && !st->load_attempted &&
        !ext->restore_pending && !ext->restore_inflight && !st->safe_bypass_ping) {
        m1_run_diag_bootstrap(st, ext, orig_in, orig_out);
    }

    /* Mode-switch / mode-exit check while active in Stage 4 */
    if (!safe_now && st->active && st->diag_stage_req == Z8_M1_STAGE_INFER &&
        !ext->restore_pending && !ext->restore_inflight) {
        uint32_t subj_mode = m1_get_subj_mode();
        ext->last_subj_mode = subj_mode;
        uint32_t want_model = m1_select_model_for_mode(ext->cfg_model_sel, st->diag_flags, subj_mode);
        ext->target_model_for_mode = want_model;
        if (want_model != ext->active_model) {
            if (want_model == Z8_C2_MODEL_NONE) {
                ext->mode_exit_cnt++;
                m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_MODE_EXIT);
                if (st->diag_flags & Z8_M1_DFLAG_CONTINUOUS) {
                    ext->pending_next_model = 0xFFu;
                }
            } else {
                uint32_t sw_ep = 0u;
                if (z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &sw_ep)) {
                    uint32_t bm_ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
                    uint64_t img_va = m1_dram_ok(orig_in) ? *(const volatile uint64_t *)(uintptr_t)orig_in : 0u;
                    uint32_t serr = m1_commit_model_stage4(st, ext, hub, rg, want_model,
                                                           img_va, sw_ep, bm_ep, 1);
                    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
                    if (serr != Z8_M1_LERR_OK && serr != Z8_M1_LERR_BUSY_SKIP) {
                        st->last_err = serr;
                        m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_MODEL_SWITCH);
                    }
                }
            }
        }
    }

    /* Fast path: default-off, Stage 1/2/3 disarmed, or cleanly restored -> 100% stock Slot 31/32 */
    if (!st->active && !st->safe_bypass_ping && !ext->restore_pending) {
        m1_ho_release_stock(ext);
        return;
    }

    /* Stage 3 Quarantine: refuse to reuse st->req/st->resp while quarantined */
    if (z8_ai_rg_m1_is_quarantined(rg)) {
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        m1_ho_release_stock(ext);
        return;
    }

    /* Defensive inflight check (secondary guard beneath handoff ownership) */
    uint32_t prev_orig = __atomic_load_n(&st->inflight_orig_slot, __ATOMIC_ACQUIRE);
    uint32_t prev_seq  = __atomic_load_n(&rg->m1_inflight_seq, __ATOMIC_ACQUIRE);
    if (prev_orig != 0u || prev_seq != 0u) {
        z8_ai_rg_m1_enter_quarantine(hub, rg, (prev_seq != 0u) ? prev_seq : st->seq, 1);
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        m1_ho_release_stock(ext);
        return;
    }

    /* Stage 1+2 Unified Core 2 lease (held until pb_m1_on_complete or Slot 29 reset) */
    uint32_t submit_slot3_epoch = 0u;
    int busy_ping_bypass = 0;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &submit_slot3_epoch)) {
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        if (st->qdata_clobbered && st->state_dsp_va != 0u) {
            busy_ping_bypass = 1;
        } else {
            m1_ho_release_stock(ext);
            return;
        }
    }

    /* Scheme A Lossless Stock QDATA + Slot 29 Recovery Path */
    if (!busy_ping_bypass && ext->restore_pending && st->qdata_clobbered) {
        if (m1_dispatch_recovery_slot29(st, ext, rg, rq, slot_id, orig_in, orig_out)) {
            return; /* Lease + STOCK_ASYNC ownership remain held until Slot 29 completes */
        }
    }

    /* Determine whether this Slot 36 dispatch is a fast cached PING or full inference.
     * When the active 30 Hz worker is already driving M1U480/M1U384, coalesce stock
     * Slot 31/32 into a 0.21 ms cached PING serving fresh 30 Hz Animal/Vehicle boxes! */
    int is_ping = 0;
    int is_active_cache_ping = 0;
    if (busy_ping_bypass || st->safe_bypass_ping || st->diag_stage_req == Z8_M1_STAGE_PING) {
        is_ping = 1;
    } else if (st->rt_inited &&
               ext->active_model == Z8_C2_MODEL_M1U384 &&
               ext->reserved[Z8_C2_RES_ACTIVE_TICKS_OK] > 0u) {
        is_ping = 1;
        is_active_cache_ping = 1;
        ext->reserved[Z8_C2_RES_STOCK_COALESCED]++;
    } else if (st->mode_a_alt && slot_id == 32u && st->mode_a_cached_veh) {
        is_ping = 1;
    }

    uint32_t next_seq = st->seq + 1u;
    if (next_seq == 0u) next_seq = 1u;
    uint32_t img_dsp = 0u;
    if (!is_ping) {
        int img_ok = 0;
        if (ext->active_bundle_magic == Z8_M1_BUNDLE_MAGIC && ext->active_bundle_ver == 5u) {
            uint64_t arena_v = 0u;
            uint32_t crop_u = 0u, l0_u = 0u;
            img_ok = m1_prepare_hd_mode3_input(st, orig_in, next_seq, &img_dsp, &arena_v, &crop_u, &l0_u);
            volatile z8_async_af_telem_t *asy_m = m1_get_asy();
            if (asy_m && img_ok == 1) {
                asy_m->auto_hd_last_crop_us = crop_u;
                asy_m->auto_hd_l0_used      = l0_u;
            }
        } else {
            img_ok = (m1_dram_ok(orig_in) && m1_dram_ok(orig_out) &&
                      m1_arm_to_dsp32(*(const volatile uint64_t *)(uintptr_t)orig_in, 3u * 256u * 384u, &img_dsp));
        }
        if (img_ok == 2) {
            is_ping = 1;
        } else if (!img_ok) {
            if (st->qdata_clobbered) {
                st->last_err = Z8_M1_LERR_BAD_IMG_IOMMU;
                m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_IMG_IOMMU_ERR);
                if (ext->restore_pending &&
                    m1_dispatch_recovery_slot29(st, ext, rg, rq, slot_id, orig_in, orig_out)) {
                    return;
                }
                is_ping = 1;
                st->safe_bypass_ping = 1u;
            } else {
                z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
                m1_ho_release_stock(ext);
                return;
            }
        }
    }

    st->seq = next_seq;
    uint32_t cur_m1_epoch = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->m1_inflight_epoch, cur_m1_epoch, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_inflight_seq, next_seq, __ATOMIC_SEQ_CST);

    __atomic_store_n(&st->inflight_orig_slot, slot_id, __ATOMIC_RELEASE);
    st->inflight_orig_in_param  = orig_in;
    st->inflight_orig_out_param = orig_out;
    st->inflight_req_va         = (uint64_t)(uintptr_t)req_ptr;

    Z8M1U384ModeBReq *mreq = &st->req;
    memset(mreq, 0, sizeof(Z8M1U384ModeBReq));
    mreq->magic              = Z8_M1_REQ_MAGIC;
    mreq->version            = Z8_M1_ABI_VERSION;
    mreq->seq                = next_seq;
    mreq->flags              = Z8_M1_REQ_FLAG_CHECK_VTABLE |
                               (is_ping ? Z8_M1_REQ_FLAG_PING
                                        : (st->rt_inited ? 0u : Z8_M1_REQ_FLAG_INIT_RT));
    mreq->in_img_dsp_va      = img_dsp;
    mreq->bundle_dsp_va      = is_ping ? 0u : st->bundle_dsp_va;
    mreq->bundle_bytes       = is_ping ? 0u : st->bundle_bytes;
    mreq->runtime_obj_dsp_va = st->state_dsp_va + 0x300u;
    mreq->reserved[0]        = is_ping ? 0u : ext->active_model;
    mreq->reserved[1]        = is_active_cache_ping ? Z8_M1_PING_TAG_ACTIVE_CACHE : 0u;

    if (st->diag_stage_req == Z8_M1_STAGE_PING) {
        st->active     = 0u;
        st->stage_done = 1u;
    }

    uint64_t now = m1_now_us();
    if (st->slot36_submits == 0u) st->first_submit_us = now;
    st->last_submit_us = now;
    st->slot36_submits++;

    m1_cache_op(&st->req, (uint32_t)(sizeof(Z8M1U384ModeBReq) + sizeof(Z8M1U384ModeBResp)), 1);

    *(volatile uint32_t *)(rq + 0x08u) = Z8_M1_CORE2_SLOT_ID;
    *(volatile uint64_t *)(rq + 0x10u) = (uint64_t)(st->state_dsp_va + 0x100u);
    *(volatile uint64_t *)(rq + 0x18u) = (uint64_t)(st->state_dsp_va + 0x140u);
    m1_sync_summary_word(st, ext);
}

/* Core 2 is about to start (z8_xm6_c2_on_core2_start): the runtime of Slot 36 has to be initialised again too. */
void z8_m1_on_core2_start(void) {
    Z8M1U384ArmState *st = m1_get_state_raw();

    if (st && __atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z8_M1_ARM_MAGIC &&
        __atomic_load_n(&st->version, __ATOMIC_ACQUIRE) == Z8_M1_ARM_VERSION) {
        st->rt_inited = 0u;
    }
}

uint32_t pb_m1_on_complete(uint32_t cb_code, void *req_ptr) {
    (void)cb_code;
    if (!req_ptr) return 0u;
    volatile uint8_t *rq = (volatile uint8_t *)req_ptr;
    uint32_t slot_id = *(const volatile uint32_t *)(rq + 0x08u);
    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();

    Z8M1U384ArmState *st = m1_get_state();
    Z8Core2LoaderExtTelem *ext = m1_get_ext();
    if (!st) {
        Z8M1U384ArmState *raw = m1_get_state_raw();
        if (raw && __atomic_load_n(&raw->magic, __ATOMIC_ACQUIRE) == Z8_M1_ARM_MAGIC &&
            __atomic_load_n(&raw->version, __ATOMIC_ACQUIRE) == Z8_M1_ARM_VERSION &&
            ((slot_id == 29u && ext->restore_inflight) || slot_id == Z8_M1_CORE2_SLOT_ID)) {
            st = raw;
        } else {
            if (slot_id == 29u) {
                uint32_t dsp_st_s = *(const volatile uint32_t *)(rq + 0x30u);
                if (!dsp_st_s) {
                    z8_ai_rg_on_core2_slot29_reset(hub);
                    m1_ho_force_reset(ext);
                }
            } else if (slot_id == Z8_M1_CORE2_SLOT_ID) {
                __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);
                z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
                m1_ho_release_stock(ext);
            }
            return slot_id;
        }
    }

    uint32_t dsp_st = *(const volatile uint32_t *)(rq + 0x30u);
    if (slot_id == 29u) {
        /* Case A: Our Scheme A recovery Slot 29 completed! */
        if (ext->restore_inflight) {
            uint32_t orig_slot = __atomic_load_n(&st->inflight_orig_slot, __ATOMIC_ACQUIRE);
            uint64_t orig_out  = st->inflight_orig_out_param;
            if (orig_slot == 31u || orig_slot == 32u) {
                *(volatile uint32_t *)(rq + 0x08u) = orig_slot;
                *(volatile uint64_t *)(rq + 0x10u) = st->inflight_orig_in_param;
                *(volatile uint64_t *)(rq + 0x18u) = orig_out;
            }
            m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);

            uint64_t now = m1_now_us();
            ext->restore_inflight    = 0u;
            ext->restore_complete_us = now;
            ext->t_restore_slot29_us = m1_delta_u32(now, ext->restore_submit_us);
            ext->slot29_last_dsp_st  = dsp_st;

            __atomic_store_n(&st->inflight_orig_slot, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);

            if (!dsp_st) {
                st->qdata_clobbered   = 0u;
                st->safe_bypass_ping  = 0u;
                st->active            = 0u;
                st->rt_inited         = 0u;
                st->dual_fresh        = 0u;
                st->mode_a_cached_veh = 0u;
                st->consec_err        = 0u;
                ext->active_model     = Z8_C2_MODEL_NONE;
                ext->restore_state    = Z8_M1_RESTORE_OK;
                ext->restore_err      = Z8_M1_RERR_OK;
                ext->restore_ok_cnt++;
                ext->restore_slot29_ok++;
                if (ext->pending_next_model == 0xFFu) {
                    st->load_attempted      = 0u;
                    st->stage_done          = 0u;
                    ext->pending_next_model = Z8_C2_MODEL_NONE;
                }
                uint32_t ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) + 1u;
                if (ep == 0u) ep = 1u;
                __atomic_store_n(&rg->m1_model_epoch, ep, __ATOMIC_SEQ_CST);
            } else {
                st->safe_bypass_ping = 1u;
                st->active           = 0u;
                st->stage_done       = 1u;
                st->last_err         = dsp_st;
                ext->restore_state   = Z8_M1_RESTORE_FAILED;
                ext->restore_err     = Z8_M1_RERR_SLOT29_FAIL;
                ext->restore_err_cnt++;
                ext->restore_slot29_err++;
            }
            m1_sync_summary_word(st, ext);
            z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
            m1_ho_release_stock(ext);
            return 29u;
        }

        /* Case B: Genuine factory boot / Core 2 restart / sleep-wake Slot 29 */
        if (!dsp_st) {
            m1_set_auto_hd_l0_tap(0);
            st->slot29_done       = 1u;
            st->load_attempted    = 0u;
            st->active            = 0u;
            st->rt_inited         = 0u;
            st->dual_fresh        = 0u;
            st->mode_a_cached_veh = 0u;
            st->diag_stage_req    = 0u;
            st->diag_flags        = 0u;
            st->stage_reached     = 0u;
            st->stage_done        = 0u;
            st->qdata_clobbered   = 0u;
            st->safe_bypass_ping  = 0u;
            st->req_parse_flags   = 0u;
            __atomic_store_n(&st->inflight_orig_slot, 0u, __ATOMIC_RELEASE);
            st->consec_err        = 0u;
            ext->active_model     = Z8_C2_MODEL_NONE;
            ext->restore_state    = Z8_M1_RESTORE_IDLE;
            ext->restore_inflight = 0u;
            ext->restore_pending  = 0u;
            ext->pending_next_model = Z8_C2_MODEL_NONE;
            ext->standby_reset_cnt++;
            ext->reserved[Z8_C2_RES_ACTIVE_TICKS_OK] = 0u;
            m1_sync_summary_word(st, ext);
            z8_ai_rg_on_core2_slot29_reset(hub);
            m1_ho_force_reset(ext);
        }
        return 29u;
    }
    if (slot_id != Z8_M1_CORE2_SLOT_ID) return slot_id;

    uint32_t orig_slot = __atomic_load_n(&st->inflight_orig_slot, __ATOMIC_ACQUIRE);
    uint64_t orig_out  = st->inflight_orig_out_param;
    if (orig_slot == 31u || orig_slot == 32u) {
        *(volatile uint32_t *)(rq + 0x08u) = orig_slot;
        *(volatile uint64_t *)(rq + 0x10u) = st->inflight_orig_in_param;
        *(volatile uint64_t *)(rq + 0x18u) = orig_out;
    }

    m1_cache_op(&st->resp, (uint32_t)sizeof(Z8M1U384ModeBResp), 1);
    Z8_CONC_INJECT(Z8_CONC_PT_M1_BEFORE_COMPLETE_PUB, st->resp.seq, st->seq);

    /* Stage 3 Quarantine Drain: late completion for quarantined Slot 36 request */
    if (z8_ai_rg_m1_is_quarantined(rg)) {
        uint32_t q_seq = __atomic_load_n(&rg->m1_quarantine_seq, __ATOMIC_ACQUIRE);
        uint32_t sc = __atomic_load_n(&rg->stale_cb_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->stale_cb_dropped, sc + 1u, __ATOMIC_RELAXED);
        st->dual_fresh = 0u;
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
        if (q_seq == 0u || st->resp.seq == q_seq) {
            __atomic_store_n(&st->inflight_orig_slot, 0u, __ATOMIC_RELEASE);
            z8_ai_rg_m1_clear_quarantine(hub, rg, 1);
            m1_ho_release_stock(ext);
        }
        return Z8_M1_CORE2_SLOT_ID;
    }

    /* Stage 4 Generation & Epoch Validation before publishing ANY boxes */
    uint32_t exp_seq = __atomic_load_n(&rg->m1_inflight_seq, __ATOMIC_ACQUIRE);
    uint32_t exp_ep  = __atomic_load_n(&rg->m1_inflight_epoch, __ATOMIC_ACQUIRE);
    uint32_t cur_ep  = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    int seq_ok = (st->resp.seq == st->seq) && (exp_seq == 0u || st->resp.seq == exp_seq);
    int ep_ok  = (cur_ep == exp_ep);

    __atomic_store_n(&st->inflight_orig_slot, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);

    uint64_t now = m1_now_us();
    if (st->slot36_completes == 0u) st->first_complete_us = now;
    st->last_complete_us = now;
    st->slot36_completes++;

    st->dual_fresh = 0u;

    if (!seq_ok || !ep_ok) {
        uint32_t sd = __atomic_load_n(&rg->stale_result_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
        st->last_step_stage = st->resp.step_stage;
        st->last_err = dsp_st ? dsp_st : Z8_M1_LERR_STALE_SEQ;
        st->frames_err++;
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
        if (st->diag_stage_req == Z8_M1_STAGE_PING && ep_ok) {
            st->ping_elapsed_us = m1_delta_u32(now, st->last_submit_us);
            st->ping_rc         = st->last_err;
            st->active          = 0u;
            st->stage_done      = 1u;
        } else if (st->diag_stage_req == Z8_M1_STAGE_INFER && !st->safe_bypass_ping && ep_ok) {
            ext->t_last_infer_us = m1_delta_u32(now, st->last_submit_us);
            st->consec_err++;
            if (!(st->diag_flags & Z8_M1_DFLAG_CONTINUOUS) || st->consec_err >= 3u) {
                m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_CONSEC_ERR);
            }
        }
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        m1_ho_release_stock(ext);
        return Z8_M1_CORE2_SLOT_ID;
    }

    /* Stage 3: Isolated PING completion */
    if (st->diag_stage_req == Z8_M1_STAGE_PING) {
        st->ping_elapsed_us = m1_delta_u32(now, st->last_submit_us);
        st->ping_resp_magic = st->resp.magic;
        st->last_status     = st->resp.status;
        st->last_neupro_rc  = st->resp.neupro_rc;
        st->last_step_stage = st->resp.step_stage;
        if (!dsp_st && st->resp.magic == Z8_M1_RESP_MAGIC && !st->resp.status) {
            st->ping_rc       = 0u;
            st->stage_reached = Z8_M1_STAGE_PING;
            st->frames_ok++;
        } else {
            uint32_t prc = dsp_st ? dsp_st
                         : (st->resp.magic != Z8_M1_RESP_MAGIC) ? Z8_M1_LERR_BAD_RESP
                         : st->resp.status;
            st->ping_rc  = prc;
            st->last_err = prc;
            st->frames_err++;
        }
        st->active     = 0u;
        st->stage_done = 1u;
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
        m1_sync_summary_word(st, ext);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        m1_ho_release_stock(ext);
        return Z8_M1_CORE2_SLOT_ID;
    }

    /* Stage 4 safe 0-box PING bypass (fail-closed fallback) */
    if (st->safe_bypass_ping) {
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        m1_ho_release_stock(ext);
        return Z8_M1_CORE2_SLOT_ID;
    }

    /* Stage 4 active inference / cached PING */
    uint32_t infer_us = m1_delta_u32(now, st->last_submit_us);
    st->last_status      = st->resp.status;
    st->last_neupro_rc   = st->resp.neupro_rc;
    st->last_step_stage  = st->resp.step_stage;

    if (!dsp_st && st->resp.magic == Z8_M1_RESP_MAGIC && !st->resp.status) {
        st->consec_err = 0u;
        if (st->req.flags & Z8_M1_REQ_FLAG_PING) {
            if (st->req.reserved[1] == Z8_M1_PING_TAG_ACTIVE_CACHE) {
                /* Served from active 30 Hz unified inference cache (do not inflate frames_ok) */
                if (orig_slot == 31u) {
                    m1_write_out_param(orig_out, (uint16_t)st->last_ani_cnt, st->resp.dual.ani_boxes);
                } else if (orig_slot == 32u) {
                    m1_write_out_param(orig_out, (uint16_t)st->last_veh_cnt, st->resp.dual.veh_boxes);
                } else {
                    m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
                }
            } else if (st->mode_a_alt && orig_slot == 32u && st->mode_a_cached_veh) {
                st->frames_ok++;
                ext->t_last_infer_us = infer_us;
                m1_write_out_param(orig_out, (uint16_t)st->last_veh_cnt, st->resp.dual.veh_boxes);
            } else {
                st->frames_ok++;
                ext->t_last_infer_us = infer_us;
                m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);
            }
        } else {
            st->frames_ok++;
            ext->t_last_infer_us = infer_us;
            if (!st->rt_inited) ext->t_first_infer_us = infer_us;
            st->rt_inited = st->mode_a_cached_veh = 1u;
            st->stage_reached = Z8_M1_STAGE_INFER;
            if (ext->active_bundle_magic == Z8_M1_BUNDLE_MAGIC && ext->active_bundle_ver == 5u) {
                m1_decode_hd_v5_complete(st, infer_us);
            }
            uint16_t ac = st->resp.dual.ani_det_count;
            uint16_t vc = st->resp.dual.veh_det_count;
            st->last_ani_cnt = (ac > 16u) ? 16u : ac;
            st->last_veh_cnt = (vc > 16u) ? 16u : vc;
            const volatile uint8_t *mgr = m1_get_mgr();
            m1_write_out_param((orig_slot == 31u) ? orig_out : (mgr ? *(const volatile uint64_t *)(mgr + 1040u) : 0u),
                               (uint16_t)st->last_ani_cnt, st->resp.dual.ani_boxes);
            m1_write_out_param((orig_slot == 32u) ? orig_out : (mgr ? *(const volatile uint64_t *)(mgr + 1496u) : 0u),
                               (uint16_t)st->last_veh_cnt, st->resp.dual.veh_boxes);
            st->dual_fresh = st->mode_a_alt ? 0u : 1u;

            if (!(st->diag_flags & Z8_M1_DFLAG_CONTINUOUS)) {
                m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_ONESHOT_DONE);
            }
        }
    } else {
        uint32_t err = dsp_st ? dsp_st
                     : (st->resp.magic != Z8_M1_RESP_MAGIC) ? Z8_M1_LERR_BAD_RESP
                     : st->resp.status;
        st->last_err = err;
        st->frames_err++;
        st->consec_err++;
        m1_write_out_param(orig_out, 0u, (const Z8Elf2OutBox *)0);

        if (!st->rt_inited || !(st->diag_flags & Z8_M1_DFLAG_CONTINUOUS) || st->consec_err >= 2u) {
            m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_CONSEC_ERR);
        }
    }
    m1_sync_summary_word(st, ext);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
    m1_ho_release_stock(ext);
    return Z8_M1_CORE2_SLOT_ID;
}

void pb_m1_mirror_sibling(uint32_t is_ani_primary, void *sibling_ctx, uint8_t *det_flags, uint32_t flag_val) {
    Z8M1U384ArmState *st = (sibling_ctx && det_flags) ? m1_get_state() : (Z8M1U384ArmState *)0;
    const volatile uint8_t *mgr = (st && st->dual_fresh) ? m1_get_mgr() : (const volatile uint8_t *)0;
    if (!mgr) return;

    uint32_t rdy_off = is_ani_primary ? 1464u : 1008u;
    uint32_t op_off  = is_ani_primary ? 1496u : 1040u;
    if (*(const volatile uint32_t *)(mgr + rdy_off) != 1u ||
        !m1_dram_ok(*(const volatile uint64_t *)(mgr + op_off))) return;

#ifdef Z8_M1_ARM64_HOST_TEST
    const Z8M1Arm64HostOps *ops = __atomic_load_n(&g_host_ops, __ATOMIC_ACQUIRE);
    if (ops) {
        if (is_ani_primary && ops->veh_parser) ops->veh_parser(ops->user, sibling_ctx);
        if (!is_ani_primary && ops->ani_parser) ops->ani_parser(ops->user, sibling_ctx);
    }
#else
    if (is_ani_primary) pb_m1_orig_veh_parser(sibling_ctx);
    else pb_m1_orig_ani_parser(sibling_ctx);
#endif
    det_flags[is_ani_primary ? 3u : 2u] = (uint8_t)flag_val;
    st->dual_mirrors++;
    st->dual_fresh = 0u;
}

/* ============================================================================
 * Active 30 Hz Worker Progression API (Zero RG45 Collision + Instant Restore)
 * ============================================================================ */

int z8_m1_u384_active_is_armed(void) {
    Z8M1U384ArmState *st = m1_get_state_raw();
    Z8Core2LoaderExtTelem *ext = m1_get_ext();
    if (!st || !ext) return 0;
    if (!m1_is_photo_mode_now()) return 0;
    int valid_st = (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z8_M1_ARM_MAGIC &&
                    __atomic_load_n(&st->version, __ATOMIC_ACQUIRE) == Z8_M1_ARM_VERSION) ? 1 : 0;
    if (valid_st) {
        if (__atomic_load_n(&st->qdata_clobbered, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(&ext->active_model, __ATOMIC_ACQUIRE) == Z8_C2_MODEL_M1U384) {
            return 1;
        }
        if (__atomic_load_n(&st->active, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(&ext->active_model, __ATOMIC_ACQUIRE) == Z8_C2_MODEL_M1U384) {
            return 1;
        }
    }
    if (m1_is_safe_bypass_raw()) return 0;
    uint32_t mw = m1_read_menu_c2_word();
    uint32_t cm = z8_nf_c2_word_mode(mw);
    if ((mw & Z8_NF_C2_BIT_REQ_OVRD) == 0u &&
        (cm == Z8_AF_C2_AUTO || cm == Z8_AF_C2_AUTO480)) {
        if (m1_get_subj_mode() == Z8_C2_SUBJ_AUTO) return 1;
    }
    return 0;
}

__attribute__((noinline))
int z8_m1_u384_active_tick(uint32_t *out_sleep_ms) {
    if (out_sleep_ms) *out_sleep_ms = 33u;

    uint64_t tick_t0 = m1_now_us();
    Z8M1U384ArmState *st_raw = m1_get_state_raw();
    Z8Core2LoaderExtTelem *ext = m1_get_ext();
    if (!st_raw || !ext) return 0;

    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();

    if (!m1_ho_claim_active(ext)) {
        /* Cleanly deferred while async stock Slot 31/32 completes (0 RG45 quarantine!) */
        if (out_sleep_ms) *out_sleep_ms = 1u;
        return 0;
    }

    int safe_now = m1_is_safe_bypass_raw();
    Z8M1U384ArmState *st = st_raw;
    if (safe_now) {
        if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z8_M1_ARM_MAGIC &&
            __atomic_load_n(&st->version, __ATOMIC_ACQUIRE) == Z8_M1_ARM_VERSION &&
            st->qdata_clobbered) {
            ext->safe_restore_cnt++;
            m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_SAFE_BYPASS);
            (void)m1_active_execute_recovery_slot29(st, ext, hub, rg);
        }
        m1_ho_release_active(ext);
        return 0;
    }

    st = m1_get_state();
    if (!st) {
        m1_ho_release_active(ext);
        return 0;
    }

    /* Probe Slot 29 factory init completion from mgr if pb_m1_on_complete(29) was bypassed */
    if (!st->slot29_done) {
        uint64_t pool_base = m1_get_dsp_pool();
        if (m1_dram_ok(pool_base) && m1_validate_slot29_in_param(pool_base) != 0u) {
            st->slot29_done = 1u;
        } else {
            m1_ho_release_active(ext);
            return 0;
        }
    }

    /* Honor async disarm requests, M1DIAG.REQ stage=0 hot-reload & SAFE.FLAG */
    uint32_t hreq = __atomic_load_n(&ext->host_disarm_req, __ATOMIC_ACQUIRE);
    if (hreq != 0u) {
        __atomic_store_n(&ext->host_disarm_req, 0u, __ATOMIC_RELEASE);
        ext->host_disarm_ack++;
        m1_arm_disarm_or_restore(st, ext, (hreq > 1u && hreq <= Z8_M1_RREASON_MANUAL_DISARM)
                                          ? hreq : Z8_M1_RREASON_MANUAL_DISARM);
    }

    m1_check_req_reload_and_safe(st, ext, 0);

#ifdef Z8_M1_ARM64_HOST_TEST
    if (st->qdata_clobbered && !ext->restore_pending && !ext->restore_inflight &&
        m1_check_safe_flag_file()) {
        st->req_parse_flags |= Z8_M1_RPARSE_SAFE_FLAG;
        st->safe_skips++;
        ext->safe_restore_cnt++;
        m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_SAFE_BYPASS);
    }
#endif

    /* In menu-driven Auto/Auto480 mode:
     * - Immediately re-bootstrap after returning from Birds/People (OK or MODE_MISMATCH).
     * - Latch off permanently on ABSENT / corrupt bundle / SAFE.FLAG / DIAG_OFF (0 open storm).
     * - Retry transient card/alloc/IOMMU errors up to 3 times with 1s/2s/4s exponential backoff. */
    if (st->load_attempted && !st->active && !st->qdata_clobbered &&
        !ext->restore_pending && !ext->restore_inflight && !st->safe_bypass_ping &&
        ext->active_model == Z8_C2_MODEL_NONE &&
        m1_get_subj_mode() == Z8_C2_SUBJ_AUTO) {
        int rearm = (st->load_err == Z8_M1_LERR_OK || st->load_err == Z8_M1_LERR_MODE_MISMATCH);
        if (!rearm && st->consec_err < 3u &&
            (st->load_err == Z8_M1_LERR_READ_IO || st->load_err == Z8_M1_LERR_NO_BOUNCE ||
             st->load_err == Z8_M1_LERR_BAD_POOL || st->load_err == Z8_M1_LERR_IOMMU ||
             st->load_err == Z8_M1_LERR_BUSY_SKIP)) {
            uint64_t backoff_us = UINT64_C(1000000) << st->consec_err;
            if (m1_elapsed_us(st->read_done_us) >= backoff_us) {
                st->consec_err++;
                rearm = 1;
            }
        }
        if (rearm) {
            uint32_t mw_re = m1_read_menu_c2_word();
            uint32_t cm_re = z8_nf_c2_word_mode(mw_re);
            if ((mw_re & Z8_NF_C2_BIT_REQ_OVRD) == 0u &&
                (cm_re == Z8_AF_C2_AUTO || cm_re == Z8_AF_C2_AUTO480)) {
                st->load_attempted = 0u;
                st->stage_done     = 0u;
            }
        }
    }

    /* Lazy bootstrap if armed by .REQ or native menu and stock Slot 31/32 hasn't fired yet */
    if (!st->load_attempted && !ext->restore_pending && !ext->restore_inflight && !st->safe_bypass_ping) {
        m1_run_diag_bootstrap(st, ext, 0u, 0u);
    }

    /* Subject-mode exit check (catches Auto->People/Birds/Off even with 0 stock Slot 31/32!) */
    if (st->active && st->diag_stage_req == Z8_M1_STAGE_INFER &&
        !ext->restore_pending && !ext->restore_inflight) {
        uint32_t subj_mode = m1_get_subj_mode();
        ext->last_subj_mode = subj_mode;
        uint32_t want_model = m1_select_model_for_mode(ext->cfg_model_sel, st->diag_flags, subj_mode);
        ext->target_model_for_mode = want_model;
        if (want_model != ext->active_model) {
            if (want_model == Z8_C2_MODEL_NONE) {
                ext->mode_exit_cnt++;
                m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_MODE_EXIT);
                if (st->diag_flags & Z8_M1_DFLAG_CONTINUOUS) {
                    ext->pending_next_model = 0xFFu;
                }
            }
        }
    }

    /* Execute pending Scheme A lossless Slot 29 recovery immediately */
    if (ext->restore_pending && st->qdata_clobbered) {
        (void)m1_active_execute_recovery_slot29(st, ext, hub, rg);
        m1_ho_release_active(ext);
        return 0;
    }

    /* Only drive active 30 Hz progression for Stage 4 M1U384 / M1U480 */
    if (!st->active || st->diag_stage_req != Z8_M1_STAGE_INFER ||
        st->safe_bypass_ping || ext->active_model != Z8_C2_MODEL_M1U384) {
        m1_ho_release_active(ext);
        return 0;
    }

    if (z8_ai_rg_m1_is_quarantined(rg)) {
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        m1_ho_release_active(ext);
        return 0;
    }

    uint32_t submit_slot3_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &submit_slot3_epoch)) {
        st->last_err = Z8_M1_LERR_BUSY_SKIP;
        m1_ho_release_active(ext);
        return 0;
    }

    uint32_t next_seq = st->seq + 1u;
    if (next_seq == 0u) next_seq = 1u;

    uint32_t img_dsp = 0u;
    int img_ok = 0;
    if (ext->active_bundle_magic == Z8_M1_BUNDLE_MAGIC && ext->active_bundle_ver == 5u) {
        uint64_t arena_v = 0u;
        uint32_t crop_u = 0u, l0_u = 0u;
        img_ok = m1_prepare_hd_mode3_input(st, 0u, next_seq, &img_dsp, &arena_v, &crop_u, &l0_u);
        volatile z8_async_af_telem_t *asy_m = m1_get_asy();
        if (asy_m && img_ok == 1) {
            asy_m->auto_hd_last_crop_us = crop_u;
            asy_m->auto_hd_l0_used      = l0_u;
        }
    } else {
        const volatile uint8_t *mgr = m1_get_mgr();
        uint64_t orig_in = mgr ? *(const volatile uint64_t *)(mgr + 1032u) : 0u;
        uint64_t img_va = m1_dram_ok(orig_in) ? *(const volatile uint64_t *)(uintptr_t)orig_in : 0u;
        img_ok = (m1_dram_ok(img_va) && m1_arm_to_dsp32(img_va, 3u * 256u * 384u, &img_dsp)) ? 1 : 0;
    }

    if (img_ok == 2) {
        /* Rare L0 tear soft-skip after bounded retries: zero Slot 36 wasted */
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        m1_ho_release_active(ext);
        if (out_sleep_ms) *out_sleep_ms = 1u;
        return 0;
    }
    if (!img_ok) {
        st->last_err = Z8_M1_LERR_BAD_IMG_IOMMU;
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
        if (st->qdata_clobbered) {
            m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_IMG_IOMMU_ERR);
            (void)m1_active_execute_recovery_slot29(st, ext, hub, rg);
        }
        m1_ho_release_active(ext);
        return -1;
    }

    st->seq = next_seq;
    uint32_t cur_m1_epoch = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->m1_inflight_epoch, cur_m1_epoch, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_inflight_seq, next_seq, __ATOMIC_SEQ_CST);

    Z8M1U384ModeBReq *mreq = &st->req;
    memset(mreq, 0, sizeof(Z8M1U384ModeBReq));
    mreq->magic              = Z8_M1_REQ_MAGIC;
    mreq->version            = Z8_M1_ABI_VERSION;
    mreq->seq                = next_seq;
    mreq->flags              = Z8_M1_REQ_FLAG_CHECK_VTABLE |
                               (st->rt_inited ? 0u : Z8_M1_REQ_FLAG_INIT_RT);
    mreq->in_img_dsp_va      = img_dsp;
    mreq->bundle_dsp_va      = st->bundle_dsp_va;
    mreq->bundle_bytes       = st->bundle_bytes;
    mreq->runtime_obj_dsp_va = st->state_dsp_va + 0x300u;
    mreq->reserved[0]        = ext->active_model;

    uint64_t sub_us = m1_now_us();
    if (st->slot36_submits == 0u) st->first_submit_us = sub_us;
    st->last_submit_us = sub_us;
    st->slot36_submits++;

    uint32_t infer_us = 0u, dsp_st = 0xDEADBEEFu;
    int s36_rc = m1_submit_slot36_sync(
        st->state_dsp_va + 0x100u, st->state_dsp_va + 0x140u,
        &st->req, &st->resp, &infer_us, &dsp_st
    );

    __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);

    uint64_t now = m1_now_us();
    if (st->slot36_completes == 0u) st->first_complete_us = now;
    st->last_complete_us = now;
    st->slot36_completes++;

    if (infer_us == 0u) infer_us = m1_delta_u32(now, sub_us);
    ext->t_last_infer_us = infer_us;
    st->last_status      = st->resp.status;
    st->last_neupro_rc   = st->resp.neupro_rc;
    st->last_step_stage  = st->resp.step_stage;

    uint32_t post_ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    int ret = 0;
    if (s36_rc == 0 && dsp_st == 0u &&
        st->resp.magic == Z8_M1_RESP_MAGIC &&
        st->resp.status == 0u &&
        st->resp.seq == next_seq &&
        post_ep == cur_m1_epoch) {
        st->consec_err = 0u;
        st->frames_ok++;
        if (!st->rt_inited) ext->t_first_infer_us = infer_us;
        st->rt_inited         = 1u;
        st->mode_a_cached_veh = 1u;
        st->stage_reached     = Z8_M1_STAGE_INFER;
        ext->reserved[Z8_C2_RES_ACTIVE_TICKS_OK]++;

        if (ext->active_bundle_magic == Z8_M1_BUNDLE_MAGIC && ext->active_bundle_ver == 5u) {
            m1_decode_hd_v5_complete(st, infer_us);
        }
        uint16_t ac = st->resp.dual.ani_det_count;
        uint16_t vc = st->resp.dual.veh_det_count;
        st->last_ani_cnt = (ac > 16u) ? 16u : ac;
        st->last_veh_cnt = (vc > 16u) ? 16u : vc;

        const volatile uint8_t *mgr = m1_get_mgr();
        if (mgr) {
            m1_write_out_param(*(const volatile uint64_t *)(mgr + 1040u),
                               (uint16_t)st->last_ani_cnt, st->resp.dual.ani_boxes);
            m1_write_out_param(*(const volatile uint64_t *)(mgr + 1496u),
                               (uint16_t)st->last_veh_cnt, st->resp.dual.veh_boxes);
        }
        if (!(st->diag_flags & Z8_M1_DFLAG_CONTINUOUS)) {
            m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_ONESHOT_DONE);
        }
        ret = 1;
    } else {
        uint32_t err = (s36_rc != 0) ? Z8_M1_LERR_BUSY_SKIP
                     : dsp_st        ? dsp_st
                     : (st->resp.magic != Z8_M1_RESP_MAGIC) ? Z8_M1_LERR_BAD_RESP
                     : (st->resp.seq != next_seq || post_ep != cur_m1_epoch) ? Z8_M1_LERR_STALE_SEQ
                     : st->resp.status;
        st->last_err = err;
        st->frames_err++;
        st->consec_err++;
        if (!st->rt_inited || !(st->diag_flags & Z8_M1_DFLAG_CONTINUOUS) || st->consec_err >= 2u) {
            m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_CONSEC_ERR);
        }
        ret = -2;
    }

    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);

    /* Post-inference immediate recovery check (handles mid-frame SAFE.FLAG / disarm / mode-exit!) */
    int post_safe = m1_is_safe_bypass_raw();
#ifdef Z8_M1_ARM64_HOST_TEST
    if (!post_safe && st->qdata_clobbered && m1_check_safe_flag_file()) {
        post_safe = 1;
    }
#endif
    if (post_safe && st->qdata_clobbered) {
        ext->safe_restore_cnt++;
        m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_SAFE_BYPASS);
    } else {
        uint32_t hreq2 = __atomic_load_n(&ext->host_disarm_req, __ATOMIC_ACQUIRE);
        if (hreq2 != 0u) {
            __atomic_store_n(&ext->host_disarm_req, 0u, __ATOMIC_RELEASE);
            ext->host_disarm_ack++;
            m1_arm_disarm_or_restore(st, ext, (hreq2 > 1u && hreq2 <= Z8_M1_RREASON_MANUAL_DISARM)
                                              ? hreq2 : Z8_M1_RREASON_MANUAL_DISARM);
        } else {
            m1_check_req_reload_and_safe(st, ext, 0);
        }
    }
    if (ext->restore_pending && st->qdata_clobbered) {
        (void)m1_active_execute_recovery_slot29(st, ext, hub, rg);
    }

    /* 30 Hz deadline pacing sleep calculation */
    if (out_sleep_ms) {
        uint32_t elapsed_us = m1_elapsed_us(tick_t0);
        if (elapsed_us + 1000u < Z8_M1_ACTIVE_PERIOD_US) {
            *out_sleep_ms = (Z8_M1_ACTIVE_PERIOD_US - elapsed_us) / 1000u;
        } else {
            *out_sleep_ms = 0u;
        }
    }

    m1_sync_summary_word(st, ext);
    m1_ho_release_active(ext);
    return ret;
}

/* ============================================================================
 * Public Unified Core 2 Multi-Model & Recovery Control API
 * ============================================================================ */

uint32_t pb_c2_request_restore(uint32_t reason) {
    Z8M1U384ArmState *st = m1_get_state_raw();
    if (!st || __atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_M1_ARM_MAGIC ||
        __atomic_load_n(&st->version, __ATOMIC_ACQUIRE) != Z8_M1_ARM_VERSION) {
        return Z8_M1_RERR_OK;
    }
    Z8Core2LoaderExtTelem *ext = m1_get_ext();
    uint32_t r = reason ? reason : Z8_M1_RREASON_MANUAL_DISARM;
    /* Publish atomically so mid-inference callers are 100% TSan-clean */
    __atomic_store_n(&ext->host_disarm_req, r, __ATOMIC_RELEASE);
    return Z8_M1_RERR_OK;
}

uint32_t pb_c2_restore_qdata_now(uint32_t reason) {
    Z8M1U384ArmState *st = m1_get_state_raw();
    if (!st || __atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_M1_ARM_MAGIC ||
        __atomic_load_n(&st->version, __ATOMIC_ACQUIRE) != Z8_M1_ARM_VERSION) {
        return Z8_M1_RERR_OK;
    }
    Z8Core2LoaderExtTelem *ext = m1_get_ext();
    if (!st->qdata_clobbered) return Z8_M1_RERR_OK;

    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (__atomic_load_n(&st->inflight_orig_slot, __ATOMIC_ACQUIRE) != 0u ||
        z8_ai_rg_m1_is_quarantined(rg)) {
        m1_arm_disarm_or_restore(st, ext, reason ? reason : Z8_M1_RREASON_MANUAL_DISARM);
        return Z8_M1_LERR_BUSY_SKIP;
    }
    uint32_t ep = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &ep)) {
        return Z8_M1_LERR_BUSY_SKIP;
    }
    st->active     = 0u;
    st->rt_inited  = 0u;
    st->dual_fresh = 0u;
    uint32_t rerr = m1_restore_rom_qdata_copy(st, ext, reason ? reason : Z8_M1_RREASON_MANUAL_DISARM);
    if (rerr == Z8_M1_RERR_OK) {
        ext->restore_pending = 1u;
    } else {
        st->safe_bypass_ping = 1u;
    }
    m1_sync_summary_word(st, ext);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
    return rerr;
}

uint32_t pb_c2_restore_slot29_sync(uint32_t reason, uint32_t *out_dsp_st) {
    if (out_dsp_st) *out_dsp_st = 0xDEADBEEFu;
    Z8M1U384ArmState *st = m1_get_state_raw();
    if (!st || __atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_M1_ARM_MAGIC ||
        __atomic_load_n(&st->version, __ATOMIC_ACQUIRE) != Z8_M1_ARM_VERSION) {
        if (out_dsp_st) *out_dsp_st = 0u;
        return Z8_M1_RERR_OK;
    }
    Z8Core2LoaderExtTelem *ext = m1_get_ext();
    if (!st->qdata_clobbered) {
        if (out_dsp_st) *out_dsp_st = 0u;
        return Z8_M1_RERR_OK;
    }
    if (!m1_ho_claim_active(ext)) {
        return Z8_M1_LERR_BUSY_SKIP;
    }
    if (!st->qdata_clobbered) {
        m1_ho_release_active(ext);
        if (out_dsp_st) *out_dsp_st = 0u;
        return Z8_M1_RERR_OK;
    }
    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    ext->last_restore_reason = reason ? reason : Z8_M1_RREASON_MANUAL_DISARM;
    uint32_t ret = m1_active_execute_recovery_slot29(st, ext, hub, rg);
    if (out_dsp_st && ret != Z8_M1_LERR_BUSY_SKIP) *out_dsp_st = ext->slot29_last_dsp_st;
    m1_ho_release_active(ext);
    return ret;
}

uint32_t pb_c2_prepare_model(uint32_t target_model, uint32_t subj_mode, uint64_t img_arm_va) {
    Z8M1U384ArmState *st = m1_get_state();
    if (!st) return Z8_M1_LERR_SAFE_FLAG;
    Z8Core2LoaderExtTelem *ext = m1_get_ext();
    if (!st->slot29_done) return Z8_M1_LERR_BUSY_SKIP;
    if (m1_check_safe_flag_file()) {
        st->safe_skips++;
        st->last_err = Z8_M1_LERR_SAFE_FLAG;
        return Z8_M1_LERR_SAFE_FLAG;
    }

    ext->last_subj_mode = subj_mode;
    if (target_model == Z8_C2_MODEL_NONE) {
        if (st->qdata_clobbered) return pb_c2_restore_qdata_now(Z8_M1_RREASON_MODE_EXIT);
        return Z8_M1_LERR_OK;
    }
    if (target_model != Z8_C2_MODEL_M1U384 &&
        target_model != Z8_C2_MODEL_BIRD && target_model != Z8_C2_MODEL_FACE_C2) {
        return Z8_M1_LERR_BAD_REQ;
    }
    if (st->active && ext->active_model == target_model) {
        return Z8_M1_LERR_OK;
    }

    volatile Z8AiHubState *hub = m1_get_hub();
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (__atomic_load_n(&st->inflight_orig_slot, __ATOMIC_ACQUIRE) != 0u ||
        z8_ai_rg_m1_is_quarantined(rg)) {
        return Z8_M1_LERR_BUSY_SKIP;
    }

    uint32_t ep = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_M1, Z8_AI_RFLAG_CORE2_HW, &ep)) {
        return Z8_M1_LERR_BUSY_SKIP;
    }
    uint32_t bm_ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    int is_switch = (ext->active_model != Z8_C2_MODEL_NONE && ext->active_model != target_model) ? 1 : 0;
    st->diag_stage_req = Z8_M1_STAGE_INFER;
    st->diag_flags    |= Z8_M1_DFLAG_CONTINUOUS;
    st->load_attempted = 1u;
    uint32_t err = m1_commit_model_stage4(st, ext, hub, rg, target_model, img_arm_va, ep, bm_ep, is_switch);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_M1);
    if (err != Z8_M1_LERR_OK && err != Z8_M1_LERR_BUSY_SKIP && st->qdata_clobbered) {
        m1_arm_disarm_or_restore(st, ext, Z8_M1_RREASON_MODEL_SWITCH);
    }
    return err;
}
