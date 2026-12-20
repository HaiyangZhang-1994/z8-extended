/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 EL1 ARM64 <-> CEVA-XM6 Core 0 Hardware Acceleration Bridge.
 *
 * Freestanding C11, scalar-only (-mgeneral-regs-only), zero FP, zero SIMD,
 * zero writable .data/.bss, zero libc heap calls.
 */
#include "z8_xm6_bridge.h"
#include "z8_photo_perf_telem.h"
#include "z8_native_photo_platform.h"
#include "z8_filmsim_stages.h"
#include <string.h>

#define XM6_FN(a, t) ((t)(uintptr_t)(a))

/* Verified Z8 C3.11 main.main bare-metal ROM / DRAM addresses */
#define Z8_ADDR_XM6_LOADER_FAULT  UINT64_C(0x0a02e803ee) /* uint8_t */
#define Z8_ADDR_XM6_CORE0_LOADED  UINT64_C(0x0a02e803e8) /* uint8_t */
#define Z8_ADDR_XM6_CORE0_STATE   UINT64_C(0x0a02e7e734) /* uint32_t (0x0a02e7e6d0 + 0x64) */
#define Z8_ADDR_XM6_CORE0_MAILBOX UINT64_C(0x0a02e7eed0) /* uint32_t[4] idle sentinel words */

#define Z8_ADDR_IOMMU_WIN_BASE    UINT64_C(0x40cb6d50)
#define Z8_ADDR_IOMMU_WIN_SIZE    UINT64_C(0x40cb6d0c)
#define Z8_ADDR_IOMMU_ARM2DSP     UINT64_C(0x40cb6b50)
#define Z8_ADDR_DCACHE_CIVAC      UINT64_C(0x40d2b9c8)
#define Z8_ADDR_DSP_SUBMIT_ASYNC  UINT64_C(0x40c909a8)
#define Z8_ADDR_DSP_SUBMIT_SYNC   UINT64_C(0x40c90aec)
#define Z8_ADDR_DSP_CANCEL_ASYNC  UINT64_C(0x40c90bec)
#define Z8_ADDR_RTOS_DLY_TSK      UINT64_C(0x40187b00)

/* Flight event IDs matching v71r7_lut_abi.h (zero header coupling to lut_core) */
#define Z8_XM6_FLIGHT_SUBMIT      18U /* FX_Z8_FLIGHT_XM6_SUBMIT */
#define Z8_XM6_FLIGHT_TIMEOUT     19U /* FX_Z8_FLIGHT_XM6_TIMEOUT */
#define Z8_XM6_FLIGHT_SPACER      20U /* FX_Z8_FLIGHT_XM6_SPACER */

/* V71.7-r13 internal req_flags bit: caller guarantees LBUF[slot] has no dirty ARM D-Cache lines */
#ifndef V71R7_XM6_FUSED_REQ_TEE_CLEAN
#define V71R7_XM6_FUSED_REQ_TEE_CLEAN   0x08U
#endif

#if defined(V71R7_HOST_TEST) || !defined(FILMSIM_HOST_TEST)
extern void v71r7_flight_record(uint16_t event, uint16_t core_flags,
                                uint32_t a, uint32_t b, uint32_t c);
#endif

static inline void xm6_flight_log(uint16_t event, uint16_t flags,
                                  uint32_t a, uint32_t b, uint32_t c)
{
#if defined(V71R7_HOST_TEST) || !defined(FILMSIM_HOST_TEST)
    v71r7_flight_record(event, flags, a, b, c);
#else
    (void)event;
    (void)flags;
    (void)a;
    (void)b;
    (void)c;
#endif
}

/* Diag temporary Class 0x24 layout (~4.02 MiB, fits in 1 Z8 11.45 MiB granule):
 *   src_buf  : 1,044,480 B (1024*680 NV12, 512B aligned)
 *   xm6_buf  : 1,044,480 B (off-screen out != in)
 *   arm_buf  : 1,044,480 B (ARM NEON reference output)
 *   arm_ws   :   524,288 B (512 KiB ARM NEON workspace)
 *   syn_map  :    32,768 B (optional synthetic 83x83 int16 grain map if ZF_GRAIN.BIN absent)
 *   hdf_ext  :   524,288 B + 64 B align pad (dedicated Slot 41 external grid workspace; NEVER 0!)
 */
#define XM6_DIAG_FRAME_BYTES      1044480U /* 1024 * 680 * 3 / 2, multiple of 512 */
#define XM6_DIAG_WS_BYTES         524288U
#define XM6_DIAG_SYNMAP_BYTES     32768U
#define XM6_DIAG_HDF_EXT_WS_BYTES Z8_XM6_HDF_EXT_WS_BYTES
#define XM6_DIAG_TOTAL_BYTES      (3U * XM6_DIAG_FRAME_BYTES + XM6_DIAG_WS_BYTES + XM6_DIAG_SYNMAP_BYTES + XM6_DIAG_HDF_EXT_WS_BYTES + 64U)

#define XM6_DIAG_SRC_OFF          0U
#define XM6_DIAG_XM6_OFF          XM6_DIAG_FRAME_BYTES
#define XM6_DIAG_ARM_OFF          (2U * XM6_DIAG_FRAME_BYTES)
#define XM6_DIAG_WS_OFF           (3U * XM6_DIAG_FRAME_BYTES)
#define XM6_DIAG_SYNMAP_OFF       (3U * XM6_DIAG_FRAME_BYTES + XM6_DIAG_WS_BYTES)
#define XM6_DIAG_HDF_EXT_WS_OFF   (3U * XM6_DIAG_FRAME_BYTES + XM6_DIAG_WS_BYTES + XM6_DIAG_SYNMAP_BYTES)

#define XM6_DIAG_STILL_W          128U
#define XM6_DIAG_STILL_H          128U
#define XM6_DIAG_LIVE_W           1024U
#define XM6_DIAG_LIVE_H           680U
#define XM6_DIAG_LIVE_Y_BYTES     (XM6_DIAG_LIVE_W * XM6_DIAG_LIVE_H)
#define XM6_DIAG_LIVE_C_BYTES     (XM6_DIAG_LIVE_W * (XM6_DIAG_LIVE_H >> 1))

/* ---- Low-level hardware / mock dispatchers ---- */

static inline Z8Xm6DmaSlots *xm6_slots(struct z8_xm6_bridge *b)
{
    uintptr_t raw = (uintptr_t)b->dma_param_raw;
    uintptr_t aligned = (raw + 63U) & ~(uintptr_t)63U;
    return (Z8Xm6DmaSlots *)aligned;
}

static uint32_t hw_read_core0_state(const struct z8_xm6_bridge *b)
{
    if (b && b->hw && b->hw->read_core0_state) {
        return b->hw->read_core0_state(b->hw->ctx);
    }
#ifdef FILMSIM_HOST_TEST
    return 0U;
#else
    return *(const volatile uint32_t *)(uintptr_t)Z8_ADDR_XM6_CORE0_STATE;
#endif
}

static uint8_t hw_read_loader_fault(const struct z8_xm6_bridge *b)
{
    if (b && b->hw && b->hw->read_loader_fault) {
        return b->hw->read_loader_fault(b->hw->ctx);
    }
#ifdef FILMSIM_HOST_TEST
    return 0U;
#else
    return *(const volatile uint8_t *)(uintptr_t)Z8_ADDR_XM6_LOADER_FAULT;
#endif
}

static uint8_t hw_read_fw_loaded(const struct z8_xm6_bridge *b)
{
    if (b && b->hw && b->hw->read_fw_loaded) {
        return b->hw->read_fw_loaded(b->hw->ctx);
    }
#ifdef FILMSIM_HOST_TEST
    return 0U;
#else
    return *(const volatile uint8_t *)(uintptr_t)Z8_ADDR_XM6_CORE0_LOADED;
#endif
}

static uint64_t hw_iommu_win_base(const struct z8_xm6_bridge *b, uint32_t win)
{
    if (b && b->hw && b->hw->iommu_win_base) {
        return b->hw->iommu_win_base(b->hw->ctx, win);
    }
#ifdef FILMSIM_HOST_TEST
    (void)win;
    return 0U;
#else
    return XM6_FN(Z8_ADDR_IOMMU_WIN_BASE, uint64_t (*)(uint32_t))(win);
#endif
}

static uint32_t hw_iommu_win_size(const struct z8_xm6_bridge *b, uint32_t win)
{
    if (b && b->hw && b->hw->iommu_win_size) {
        return b->hw->iommu_win_size(b->hw->ctx, win);
    }
#ifdef FILMSIM_HOST_TEST
    (void)win;
    return 0U;
#else
    return XM6_FN(Z8_ADDR_IOMMU_WIN_SIZE, uint32_t (*)(uint32_t))(win);
#endif
}

static uint32_t hw_iommu_xlat(const struct z8_xm6_bridge *b, uint32_t win,
                              uint64_t dma_va, uint32_t *out_dsp_va)
{
    if (b && b->hw && b->hw->iommu_xlat) {
        return b->hw->iommu_xlat(b->hw->ctx, win, dma_va, out_dsp_va);
    }
#ifdef FILMSIM_HOST_TEST
    (void)win;
    (void)dma_va;
    (void)out_dsp_va;
    return 3U;
#else
    return XM6_FN(Z8_ADDR_IOMMU_ARM2DSP, uint32_t (*)(uint32_t, uint64_t, uint32_t *))(
        win, dma_va, out_dsp_va);
#endif
}

static void hw_dcache_civac_chunk(const struct z8_xm6_bridge *b, void *addr, uint32_t bytes)
{
    if (b && b->hw && b->hw->dcache_civac) {
        b->hw->dcache_civac(b->hw->ctx, addr, bytes);
        return;
    }
#ifdef FILMSIM_HOST_TEST
    (void)addr;
    (void)bytes;
#else
    (void)XM6_FN(Z8_ADDR_DCACHE_CIVAC, int (*)(void *, uint32_t))(addr, bytes);
#endif
}

static void hw_async_submit(const struct z8_xm6_bridge *b, Z8Xm6DspReq *req)
{
    if (b && b->hw && b->hw->async_submit) {
        b->hw->async_submit(b->hw->ctx, req);
        return;
    }
#ifdef FILMSIM_HOST_TEST
    if (req) {
        req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
        if (req->callback) {
            req->callback(UINT32_C(0x42180003), req);
        }
    }
#else
    XM6_FN(Z8_ADDR_DSP_SUBMIT_ASYNC, void (*)(Z8Xm6DspReq *))(req);
#endif
}

static void hw_async_cancel(const struct z8_xm6_bridge *b, Z8Xm6DspReq *req)
{
    if (b && b->hw && b->hw->async_cancel) {
        b->hw->async_cancel(b->hw->ctx, req);
        return;
    }
#ifdef FILMSIM_HOST_TEST
    (void)req;
#else
    XM6_FN(Z8_ADDR_DSP_CANCEL_ASYNC, void (*)(Z8Xm6DspReq *))(req);
#endif
}

static __attribute__((noinline)) void hw_sleep_ms(const struct z8_xm6_bridge *b, uint32_t ms)
{
    if (b && b->hw && b->hw->sleep_ms) {
        b->hw->sleep_ms(b->hw->ctx, ms);
        return;
    }
#ifdef FILMSIM_HOST_TEST
    (void)ms;
#else
    (void)XM6_FN(Z8_ADDR_RTOS_DLY_TSK, int (*)(uint32_t))(ms);
#endif
}

static uint64_t hw_time_us(const struct z8_xm6_bridge *b)
{
    if (b && b->hw && b->hw->time_us) {
        return b->hw->time_us(b->hw->ctx);
    }
#ifdef FILMSIM_HOST_TEST
    return 0U;
#else
    uint64_t tick = 0U, hz = 0U;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(tick), "=r"(hz) :: "memory");
    return hz ? (tick / hz * UINT64_C(1000000) +
                 (tick % hz) * UINT64_C(1000000) / hz) : 0U;
#endif
}

static void hw_release_class24(const struct z8_xm6_bridge *b, struct z8_nfsp_allocation *blk)
{
    if (b && b->hw && b->hw->release_class24) {
        b->hw->release_class24(b->hw->ctx, blk);
        return;
    }
#ifdef FILMSIM_HOST_TEST
    if (blk) {
        memset(blk, 0, sizeof(*blk));
    }
#else
    z8_fs_plat_release_class24(blk);
#endif
}

/* 512 MiB window-straddle spacer retry wrapper for XM6 Class 0x24 allocations */
static int hw_alloc_class24_xm6(const struct z8_xm6_bridge *b, uint32_t requested,
                                struct z8_nfsp_allocation *out)
{
    if (!out) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    if (!requested || requested > UINT32_C(0x20000000)) {
        return 0;
    }
    if (b && b->hw && b->hw->alloc_class24) {
        struct z8_nfsp_allocation spacer;
        struct z8_nfsp_allocation fresh;
        memset(&spacer, 0, sizeof(spacer));
        if (!b->hw->alloc_class24(b->hw->ctx, requested, &spacer)) {
            return 0;
        }
        if (!z8_fs_plat_span_straddles_512m(spacer.dma, spacer.actual)) {
            *out = spacer;
            return 1;
        }
        uint64_t spacer_dma = spacer.dma;
        uint32_t spacer_actual = spacer.actual;
        memset(&fresh, 0, sizeof(fresh));
        int fresh_ok = b->hw->alloc_class24(b->hw->ctx, requested, &fresh);
        hw_release_class24(b, &spacer);
        if (fresh_ok && z8_fs_plat_span_straddles_512m(fresh.dma, fresh.actual)) {
            hw_release_class24(b, &fresh);
            fresh_ok = 0;
        }
        xm6_flight_log(Z8_XM6_FLIGHT_SPACER, (uint16_t)(fresh_ok ? 1u : 0u),
                       (uint32_t)(spacer_dma >> 12), spacer_actual,
                       fresh_ok ? (uint32_t)(fresh.dma >> 12) : 0u);
        if (!fresh_ok) {
            return 0;
        }
        *out = fresh;
        return 1;
    }
#ifdef FILMSIM_HOST_TEST
    return 0;
#else
    return z8_fs_plat_alloc_class24_xm6(requested, out);
#endif
}

static uint32_t hw_sync_submit(const struct z8_xm6_bridge *b,
                               Z8Xm6RgblutJob *job_cpu,
                               uint64_t job_dma,
                               uint32_t lock_arg)
{
    if (b && b->hw && b->hw->sync_submit) {
        return b->hw->sync_submit(b->hw->ctx, job_cpu, job_dma, lock_arg);
    }
#ifdef FILMSIM_HOST_TEST
    (void)job_dma;
    (void)lock_arg;
    if (job_cpu) {
        job_cpu->status = Z8_XM6_DSP_ERR_ABORT;
    }
    return 0U;
#else
    (void)job_cpu;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t accepted = XM6_FN(Z8_ADDR_DSP_SUBMIT_SYNC,
                               uint32_t (*)(Z8Xm6RgblutJob *, uint32_t))(
        (Z8Xm6RgblutJob *)(uintptr_t)job_dma, lock_arg);
    __asm__ volatile("dsb sy" ::: "memory");
    return accepted;
#endif
}

/* ---- Core Defense Helpers ---- */

int z8_xm6_core0_mailbox_idle(const struct z8_xm6_bridge *b)
{
    if (b && b->hw && b->hw->read_mailbox_words) {
        uint32_t w[4] = {0U, 0U, 0U, 0U};
        b->hw->read_mailbox_words(b->hw->ctx, w);
        return w[0] == Z8_XM6_MAILBOX_IDLE_W0 &&
               w[1] == Z8_XM6_MAILBOX_IDLE_W1 &&
               w[2] == Z8_XM6_MAILBOX_IDLE_W2 &&
               w[3] == Z8_XM6_MAILBOX_IDLE_W3;
    }
#ifdef FILMSIM_HOST_TEST
    /* Legacy V71.6 host mocks leave read_mailbox_words == NULL; treat as idle */
    return 1;
#else
    const volatile uint32_t *lane =
        (const volatile uint32_t *)(uintptr_t)Z8_ADDR_XM6_CORE0_MAILBOX;
    return lane[0] == Z8_XM6_MAILBOX_IDLE_W0 &&
           lane[1] == Z8_XM6_MAILBOX_IDLE_W1 &&
           lane[2] == Z8_XM6_MAILBOX_IDLE_W2 &&
           lane[3] == Z8_XM6_MAILBOX_IDLE_W3;
#endif
}

void z8_xm6_read_hw_raw(const struct z8_xm6_bridge *b,
                        uint32_t *state_out,
                        uint8_t *loader_fault_out,
                        uint8_t *fw_loaded_out)
{
    uint32_t st = hw_read_core0_state(b);
    uint8_t flt = hw_read_loader_fault(b);
    uint8_t fwl = hw_read_fw_loaded(b);
    if (state_out) {
        *state_out = st;
    }
    if (loader_fault_out) {
        *loader_fault_out = flt;
    }
    if (fw_loaded_out) {
        *fw_loaded_out = fwl;
    }
}

/* Pre-lock hardware presence check (EXCLUDES mailbox_idle so concurrent callers
 * wait cleanly on xm6_busy instead of instant ERR_NOT_READY(5) ARM fallback!). */
static int xm6_core0_hw_only_present(const struct z8_xm6_bridge *b)
{
    if (hw_read_loader_fault(b) != 0U) {
        return 0;
    }
    if (hw_read_fw_loaded(b) == 0U) {
        return 0;
    }
    return hw_read_core0_state(b) == 2U;
}

static int xm6_core0_hw_present_ready(const struct z8_xm6_bridge *b, uint8_t xm6_mode)
{
    if (!b || xm6_mode != Z8_XM6_MODE_AUTO) {
        return 0;
    }
    if (__atomic_load_n(&b->pool_suspended, __ATOMIC_ACQUIRE) != 0U) {
        return 0;
    }
    if (__atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE) != 0U) {
        return 0;
    }
    return xm6_core0_hw_only_present(b);
}

int z8_xm6_core0_hw_only_ready(const struct z8_xm6_bridge *b)
{
    if (!xm6_core0_hw_only_present(b)) {
        return 0;
    }
    return z8_xm6_core0_mailbox_idle(b);
}

static int xm6_wait_mailbox_idle_bounded(const struct z8_xm6_bridge *b, uint32_t max_us);

/* V71.7-r9 Still/pre-lock readiness check:
 * - Tolerates an active peer EVF/Live bridge job (xm6_busy != 0; caller waits on xm6_busy).
 * - Waits bounded <= 2 ms when xm6_busy == 0 to absorb ~10-100 us post-callback mailbox
 *   restore after an EVF job finishes (eliminating false ERR_NOT_READY(5) on 45MP stills).
 * - Rejects cleanly BEFORE Class 0x24 allocation if an external owner holds Core 0's mailbox. */
int z8_xm6_core0_hw_ready(const struct z8_xm6_bridge *b, uint8_t xm6_mode)
{
    if (!xm6_core0_hw_present_ready(b, xm6_mode)) {
        return 0;
    }
    if (__atomic_load_n(&b->xm6_busy, __ATOMIC_ACQUIRE) != 0U) {
        return 1;
    }
    if (xm6_wait_mailbox_idle_bounded(b, 2000U)) {
        return 1;
    }
    return __atomic_load_n(&b->xm6_busy, __ATOMIC_ACQUIRE) != 0U;
}

int z8_xm6_core0_arm_to_dsp32(const struct z8_xm6_bridge *b,
                              uint64_t arm_va,
                              uint32_t span_bytes,
                              uint32_t *out_dsp_va)
{
    if (!arm_va || !span_bytes || !out_dsp_va) {
        return 0;
    }
    /* Strip Z8 cached CPU alias 0x0c40000000..0x0cbfffffff -> DMA 0x0840000000..0x08bfffffff */
    uint64_t dma = (arm_va >= UINT64_C(0x0c40000000) && arm_va < UINT64_C(0x0cc0000000))
                       ? (arm_va - UINT64_C(0x400000000))
                       : arm_va;
    if (dma > UINT64_MAX - (uint64_t)span_bytes) {
        return 0;
    }

    for (uint32_t w = Z8_XM6_IOMMU_WIN_FIRST; w <= Z8_XM6_IOMMU_WIN_LAST; ++w) {
        uint64_t w_base = hw_iommu_win_base(b, w);
        uint64_t w_size = (uint64_t)hw_iommu_win_size(b, w);
        if (w_size != 0U && dma >= w_base && (dma - w_base) <= w_size &&
            (uint64_t)span_bytes <= w_size - (dma - w_base)) {
            uint32_t dsp = 0U;
            if (hw_iommu_xlat(b, w, dma, &dsp) == 0U &&
                dsp >= UINT32_C(0x40000000) &&
                (uint64_t)dsp + (uint64_t)(span_bytes - 1U) <= UINT32_MAX) {
                *out_dsp_va = dsp;
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

static int xm6_check_iommu_cb(const struct z8_xm6_bridge *b,
                              uint64_t arm_va, uint32_t span_bytes)
{
    uint32_t dsp = 0U;
    return z8_xm6_core0_arm_to_dsp32(b, arm_va, span_bytes, &dsp);
}

void z8_xm6_dcache_civac(const struct z8_xm6_bridge *b, void *addr, uint32_t bytes)
{
    if (!addr || !bytes) {
        return;
    }
    uintptr_t raw = (uintptr_t)addr;
    if (raw > UINTPTR_MAX - bytes || raw + bytes > UINTPTR_MAX - 63U) {
        return;
    }
    uintptr_t start = raw & ~(uintptr_t)63U;
    uintptr_t end = (raw + bytes + 63U) & ~(uintptr_t)63U;
    size_t span = (size_t)(end - start);
    uint8_t *cur = (uint8_t *)start;

    /* Strictly chunk <= 512 KiB (0x80000 < 0x88000 native threshold) */
    while (span > 0U) {
        uint32_t n = (span > Z8_XM6_DCACHE_MAX_CHUNK)
                         ? Z8_XM6_DCACHE_MAX_CHUNK
                         : (uint32_t)span;
        hw_dcache_civac_chunk(b, cur, n);
        cur += n;
        span -= n;
    }
}

void z8_xm6_dcache_ivac(const struct z8_xm6_bridge *b, void *addr, uint32_t bytes)
{
    if (!addr || !bytes) {
        return;
    }
    if (b && b->hw && b->hw->dcache_civac) {
        z8_xm6_dcache_civac(b, addr, bytes);
        return;
    }
#if defined(__aarch64__) && !defined(FILMSIM_HOST_TEST) && !defined(V71R7_HOST_TEST)
    uintptr_t raw = (uintptr_t)addr;
    if (raw > UINTPTR_MAX - bytes || raw + bytes > UINTPTR_MAX - 63U) {
        return;
    }
    /* Guard partial edge lines against accidental dirty-line discard */
    if (((raw | (uintptr_t)bytes) & 63U) != 0U) {
        z8_xm6_dcache_civac(b, addr, bytes);
        return;
    }
    uintptr_t p = raw;
    uintptr_t end = raw + bytes;
    while (p + 256U <= end) {
        __asm__ volatile(
            "dc ivac, %0\n\t"
            "dc ivac, %1\n\t"
            "dc ivac, %2\n\t"
            "dc ivac, %3"
            :: "r"(p), "r"(p + 64U), "r"(p + 128U), "r"(p + 192U) : "memory");
        p += 256U;
    }
    for (; p < end; p += 64U) {
        __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
#else
    z8_xm6_dcache_civac(b, addr, bytes);
#endif
}

/* ---- Exact Zf C3.01 Preset & Seed Helpers (bit-exact with z8_zf_grain.c) ---- */

uint32_t z8_xm6_fold_grain_seed(uint64_t shot_id)
{
    uint64_t x = shot_id ^ UINT64_C(0x9E3779B97F4A7C15);
    x = (x ^ (x >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94D049BB133111EB);
    x = x ^ (x >> 31);
    uint32_t s = (uint32_t)(x ^ (x >> 32));
    return s ? s : Z8_XM6_ZF_DEFAULT_SEED;
}

void z8_xm6_fill_grain_preset(Z8Xm6GrainIn *in,
                              uint8_t intensity,
                              uint8_t size,
                              uint8_t reduced_res,
                              uint8_t blur_mode,
                              uint32_t prng_seed,
                              uint32_t map0_dsp_va,
                              uint32_t map1_dsp_va)
{
    static const uint8_t k_full_w[6]    = { 2U, 3U, 7U, 11U, 16U, 16U };
    static const uint8_t k_full_blur[3] = { 3U, 5U, 9U };
    static const uint8_t k_red_w[6]     = { 2U, 2U, 3U,  4U,  6U,  9U };
    static const uint8_t k_red_blur[3]  = { 3U, 3U, 3U };

    if (!in) {
        return;
    }
    in->map_dim       = Z8_XM6_ZF_MAP_DIM;
    in->tile_period   = Z8_XM6_ZF_TILE_PERIOD;
    in->tile_step     = Z8_XM6_ZF_TILE_STEP;
    in->tone_knee_lo  = Z8_XM6_ZF_KNEE_LO;
    in->tone_knee_hi  = Z8_XM6_ZF_KNEE_HI;
    in->z8_mode_flags = (blur_mode <= Z8_ZF_BLUR_SHARP) ? blur_mode : (uint8_t)Z8_ZF_BLUR_SHARP;
    in->prng_seed     = prng_seed ? prng_seed : Z8_XM6_ZF_DEFAULT_SEED;
    in->mapA_dim      = Z8_XM6_ZF_MAP_DIM;
    in->mapB_addr     = 0U;
    in->mapB_dim      = Z8_XM6_ZF_MAP_DIM;

    if (intensity == 0U || intensity > Z8_ZF_INTENSITY_MAX ||
        size < Z8_ZF_SIZE_MIN || size > Z8_ZF_SIZE_MAX) {
        in->bypass_flag = 1;
        in->map_blend_weight = 0U;
        in->blur_kernel_size = 0U;
        in->mapA_addr = (uint64_t)map0_dsp_va;
        return;
    }

    in->bypass_flag = 0;
    if ((reduced_res & 1U) != 0U) {
        in->map_blend_weight = k_red_w[intensity - 1U];
        in->blur_kernel_size = k_red_blur[size - 1U];
        in->mapA_addr        = (uint64_t)map0_dsp_va;
    } else {
        in->map_blend_weight = k_full_w[intensity - 1U];
        in->blur_kernel_size = k_full_blur[size - 1U];
        in->mapA_addr        = (uint64_t)((intensity == Z8_ZF_INTENSITY_MAX)
                                              ? map1_dsp_va
                                              : map0_dsp_va);
    }
}

/* ---- Async Submit / Callback / Timeout / Cancel / Breaker Core ---- */

static void xm6_bridge_done_cb(uint32_t code, void *req_ptr)
{
    if (!req_ptr) {
        return;
    }
    Z8Xm6DmaSlots *slots = (Z8Xm6DmaSlots *)req_ptr;
    struct z8_xm6_bridge *b = slots->owner;
    if (!b) {
        return;
    }
    __atomic_store_n(&b->cb_code, code, __ATOMIC_RELAXED);
    __atomic_store_n(&b->req_in_flight, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->done_flag, 1U, __ATOMIC_RELEASE);
}

static void xm6_set_last_err(struct z8_xm6_bridge *b, uint16_t err)
{
    if (!b) {
        return;
    }
    /* Preserve the fault error that tripped the circuit breaker until RESET_BREAKER */
    if (__atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE) != 0U &&
        err != Z8_XM6_ERR_TIMEOUT && err != Z8_XM6_ERR_DSP_ERR) {
        return;
    }
    __atomic_store_n(&b->last_err, (uint32_t)err, __ATOMIC_RELEASE);
}

static int xm6_try_acquire_core0(struct z8_xm6_bridge *b, uint32_t wait_ms)
{
    uint64_t t_start = wait_ms ? hw_time_us(b) : 0ULL;
    uint64_t limit_us = (uint64_t)wait_ms * 1000ULL;
    for (uint32_t t = 0U; ; ++t) {
        if (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) == 0U &&
            __atomic_exchange_n(&b->xm6_busy, 1U, __ATOMIC_ACQ_REL) == 0U) {
            if (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) == 0U) {
                return 1;
            }
            __atomic_store_n(&b->xm6_busy, 0U, __ATOMIC_RELEASE);
        }
        if (wait_ms == 0U || t >= wait_ms) {
            return 0;
        }
        uint64_t now = hw_time_us(b);
        if (now >= t_start && (now - t_start) >= limit_us) {
            return 0;
        }
        hw_sleep_ms(b, 1U);
    }
}

static inline void xm6_os_yield(void)
{
#if !defined(FILMSIM_HOST_TEST) && !defined(V71R7_HOST_TEST)
    (void)XM6_FN(Z8_ADDR_RTOS_DLY_TSK, int (*)(uint32_t))(0U);
#endif
}

static int xm6_try_acquire_core0_live(struct z8_xm6_bridge *b, uint32_t wait_ms)
{
    uint64_t t_start = wait_ms ? hw_time_us(b) : 0ULL;
    int counted_waiter = 0;
    for (uint32_t t = 0U; ; ++t) {
        if (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) == 0U &&
            __atomic_load_n(&b->pool_suspended, __ATOMIC_ACQUIRE) == 0U &&
            __atomic_exchange_n(&b->xm6_busy, 1U, __ATOMIC_ACQ_REL) == 0U) {
            if (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) == 0U &&
                __atomic_load_n(&b->pool_suspended, __ATOMIC_ACQUIRE) == 0U) {
                if (counted_waiter) {
                    __atomic_fetch_sub(&b->waiters, 1U, __ATOMIC_RELEASE);
                }
                return 1;
            }
            __atomic_store_n(&b->xm6_busy, 0U, __ATOMIC_RELEASE);
        }
        /* Caller chooses wait_ms explicitly: Live Photo (is_preview==0) passes 26 ms
         * during still_in_flight to interleave cleanly; EVF/LCD preview (is_preview!=0)
         * passes 0 ms during still_in_flight so Still finishes without Core 0 yields.
         * Always fast-skip immediately on pool_suspend or tripped hard breaker. */
        uint64_t limit_us = (uint64_t)wait_ms * 1000ULL;
        if (wait_ms == 0U || t >= wait_ms ||
            __atomic_load_n(&b->pool_suspended, __ATOMIC_ACQUIRE) != 0U ||
            __atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE) != 0U) {
            if (counted_waiter) {
                __atomic_fetch_sub(&b->waiters, 1U, __ATOMIC_RELEASE);
            }
            return 0;
        }
        uint64_t now = hw_time_us(b);
        if (now >= t_start && (now - t_start) >= limit_us) {
            if (counted_waiter) {
                __atomic_fetch_sub(&b->waiters, 1U, __ATOMIC_RELEASE);
            }
            return 0;
        }
        if (!counted_waiter) {
            __atomic_fetch_add(&b->waiters, 1U, __ATOMIC_ACQ_REL);
            counted_waiter = 1;
        }
        hw_sleep_ms(b, 1U);
    }
}

static void xm6_release_core0(struct z8_xm6_bridge *b)
{
    __atomic_store_n(&b->xm6_busy, 0U, __ATOMIC_RELEASE);
    if (__atomic_load_n(&b->waiters, __ATOMIC_ACQUIRE) != 0U) {
        xm6_os_yield();
    }
}

static inline void xm6_cpu_yield(void)
{
#if defined(__aarch64__) && !defined(FILMSIM_HOST_TEST)
    __asm__ volatile("yield" ::: "memory");
#endif
}

/* Close DspFramework 0x40c90fb0 -> 0x40c90fcc post-callback mailbox restore race:
 * xm6_bridge_done_cb() fires right BEFORE DspFramework restores 0x0a02e7eed0[0..1]
 * to {0xdeadbeef, 0x10000000}. Wait bounded <= max_us before releasing xm6_busy. */
static int xm6_wait_mailbox_idle_bounded(const struct z8_xm6_bridge *b, uint32_t max_us)
{
    if (z8_xm6_core0_mailbox_idle(b)) {
        return 1;
    }
    uint64_t t0 = hw_time_us(b);
    uint64_t prev_t = t0;
    uint32_t stall_iters = 0U;
    uint32_t max_ms = (max_us + 999U) / 1000U;
    for (uint32_t sp = 0U; sp < 4096U; ++sp) {
        xm6_cpu_yield();
        if (z8_xm6_core0_mailbox_idle(b)) {
            return 1;
        }
        uint64_t now = hw_time_us(b);
        if (now >= t0 && (now - t0) >= (uint64_t)max_us) {
            return 0;
        }
        if (now == prev_t) {
            if (++stall_iters >= 256U) {
                break;
            }
        } else {
            prev_t = now;
            stall_iters = 0U;
        }
    }
    for (uint32_t m = 0U; m < max_ms; ++m) {
        hw_sleep_ms(b, 1U);
        if (z8_xm6_core0_mailbox_idle(b)) {
            return 1;
        }
        uint64_t now = hw_time_us(b);
        if (now >= t0 && (now - t0) >= (uint64_t)max_us) {
            break;
        }
    }
    return z8_xm6_core0_mailbox_idle(b);
}

/* Lazily allocate a dedicated 64B-aligned 1,056 KiB Class 0x24 unified XM6 arena:
 *   +0x000000 .. +0x080000 (512 KiB): Live / Layer 0 Slot 41 ext_ws (ext_ws_dsp_va)
 *   +0x080000 .. +0x100000 (512 KiB): Still PRIVATE Slot 41 ext_ws + Slot 39 66 KiB halo
 *   +0x100000 .. +0x108000 ( 32 KiB): IOMMU-safe 64B-aligned ZF_GRAIN.BIN map0/map1 mirror
 * Caller MUST already hold xm6_busy!
 * NEVER falls back to ext_work_addr = 0 (which clobbers Nikon FreeRTOS tsk0esc/tsk1esc!). */
static uint16_t xm6_ensure_ext_ws_locked(struct z8_xm6_bridge *b, uint32_t *dsp_va_out)
{
    if (!b || !dsp_va_out) {
        return Z8_XM6_ERR_ALLOC_FAIL;
    }
    if (b->ext_ws_dsp_va != 0U && b->ext_ws_aligned_ptr != 0 &&
        b->ext_ws_blk.cpu != 0 && b->ext_ws_blk.actual >= Z8_XM6_EXT_ARENA_BYTES) {
        *dsp_va_out = b->ext_ws_dsp_va;
        return Z8_XM6_ERR_OK;
    }

    struct z8_nfsp_allocation blk;
    memset(&blk, 0, sizeof(blk));
    if (!hw_alloc_class24_xm6(b, Z8_XM6_HDF_EXT_WS_ALLOC, &blk) ||
        !blk.cpu || !blk.dma || blk.actual < Z8_XM6_EXT_ARENA_BYTES) {
        if (blk.handle || blk.cpu) {
            blk.used |= Z8_NFSP_USED_CLEANED_BIT;
            hw_release_class24(b, &blk);
        }
        return Z8_XM6_ERR_ALLOC_FAIL;
    }

    uint64_t dma_aligned = (blk.dma + 63U) & ~UINT64_C(63);
    uint64_t delta = dma_aligned - blk.dma;
    if (delta > blk.actual || (blk.actual - (uint32_t)delta) < Z8_XM6_EXT_ARENA_BYTES) {
        blk.used |= Z8_NFSP_USED_CLEANED_BIT;
        hw_release_class24(b, &blk);
        return Z8_XM6_ERR_ALLOC_FAIL;
    }

    uint32_t dsp_va = 0U;
    uint32_t dsp_end = 0U;
    if (z8_fs_plat_span_straddles_512m(dma_aligned, Z8_XM6_EXT_ARENA_BYTES) ||
        !z8_xm6_core0_arm_to_dsp32(b, dma_aligned, Z8_XM6_EXT_ARENA_BYTES, &dsp_va) ||
        !z8_xm6_core0_arm_to_dsp32(b, dma_aligned + Z8_XM6_EXT_ARENA_BYTES - 64U, 64U, &dsp_end) ||
        dsp_va == 0U || (dsp_va & 63U) != 0U ||
        dsp_end != dsp_va + Z8_XM6_EXT_ARENA_BYTES - 64U) {
        blk.used |= Z8_NFSP_USED_CLEANED_BIT;
        hw_release_class24(b, &blk);
        return Z8_XM6_ERR_IOMMU_OOB;
    }

    uint8_t *cpu_aligned = blk.cpu + (size_t)delta;
    /* One-time D-Cache clean+invalidate (chunked <= 512 KiB) so ARM holds zero dirty lines */
    z8_xm6_dcache_civac(b, cpu_aligned, Z8_XM6_EXT_ARENA_BYTES);
    blk.used |= Z8_NFSP_USED_CLEANED_BIT;

    b->ext_ws_blk         = blk;
    b->ext_ws_aligned_ptr = cpu_aligned;
    b->ext_ws_dsp_va      = dsp_va;
    z8_xm6_dma_slots(b)->zf_mirror_src   = 0;
    z8_xm6_dma_slots(b)->zf_mirror_ready = 0U;
    *dsp_va_out           = dsp_va;
    return Z8_XM6_ERR_OK;
}

static int xm6_validate_zfg1_header(const void *zf_raw_buf)
{
    if (!zf_raw_buf) {
        return 0;
    }
    const uint8_t *raw = (const uint8_t *)zf_raw_buf;
    if (raw[0] != (uint8_t)'Z' || raw[1] != (uint8_t)'F' ||
        raw[2] != (uint8_t)'G' || raw[3] != (uint8_t)'1') {
        return 0;
    }
    uint16_t hdr_bytes = (uint16_t)raw[6]  | ((uint16_t)raw[7]  << 8);
    uint16_t map_dim   = (uint16_t)raw[8]  | ((uint16_t)raw[9]  << 8);
    uint16_t map_cnt   = (uint16_t)raw[10] | ((uint16_t)raw[11] << 8);
    uint32_t payload   = (uint32_t)raw[12] | ((uint32_t)raw[13] << 8) |
                         ((uint32_t)raw[14] << 16) | ((uint32_t)raw[15] << 24);
    if (hdr_bytes != Z8_XM6_ZFG1_HEADER_BYTES ||
        map_dim != Z8_XM6_ZF_MAP_DIM ||
        map_cnt != 2U ||
        payload != 2U * Z8_XM6_ZFG1_MAP_BYTES) {
        return 0;
    }
    return 1;
}

/* Mirror ZF_GRAIN.BIN map0/map1 into the 64B-aligned Class 0x24 IOMMU-safe +1 MiB slot
 * inside ext_ws_blk so Slot 39 & fused Slot 41 NEVER hit Z8_XM6_ERR_IOMMU_OOB on heap buffers.
 * Caller MUST already hold xm6_busy and have called xm6_ensure_ext_ws_locked(). */
static uint16_t xm6_prepare_zf_maps_locked(struct z8_xm6_bridge *b,
                                           const void *zf_raw_buf,
                                           uint32_t *map0_dsp_out,
                                           uint32_t *map1_dsp_out)
{
    if (!b || !map0_dsp_out || !map1_dsp_out || !xm6_validate_zfg1_header(zf_raw_buf)) {
        return Z8_XM6_ERR_ALLOC_FAIL;
    }
    uint32_t ext_base = 0U;
    uint16_t ws_err = xm6_ensure_ext_ws_locked(b, &ext_base);
    if (ws_err != Z8_XM6_ERR_OK) {
        return ws_err;
    }
    Z8Xm6DmaSlots *slots = z8_xm6_dma_slots(b);
    if (slots->zf_mirror_ready == 0U || slots->zf_mirror_src != zf_raw_buf) {
        const uint8_t *raw = (const uint8_t *)zf_raw_buf;
        uint8_t *dst_m0 = b->ext_ws_aligned_ptr + Z8_XM6_ZF_MAPS_MIRROR_OFFSET;
        uint8_t *dst_m1 = dst_m0 + Z8_XM6_ZF_MAPS_MIRROR_MAP1_OFF;
        memcpy(dst_m0, raw + Z8_XM6_ZFG1_HEADER_BYTES, Z8_XM6_ZFG1_MAP_BYTES);
        memset(dst_m0 + Z8_XM6_ZFG1_MAP_BYTES, 0, 16U);
        memcpy(dst_m1, raw + Z8_XM6_ZFG1_HEADER_BYTES + Z8_XM6_ZFG1_MAP_BYTES,
               Z8_XM6_ZFG1_MAP_BYTES);
        memset(dst_m1 + Z8_XM6_ZFG1_MAP_BYTES, 0, 16U);
        z8_xm6_dcache_civac(b, dst_m0, Z8_XM6_ZF_MAPS_MIRROR_BYTES);
        slots->zf_mirror_src   = zf_raw_buf;
        slots->zf_mirror_ready = 1U;
    }
    *map0_dsp_out = ext_base + Z8_XM6_ZF_MAPS_MIRROR_OFFSET;
    *map1_dsp_out = *map0_dsp_out + Z8_XM6_ZF_MAPS_MIRROR_MAP1_OFF;
    return Z8_XM6_ERR_OK;
}

__attribute__((minsize))
int z8_xm6_release_ext_ws(struct z8_xm6_bridge *b)
{
    if (!b) {
        return 0;
    }
    if (!b->ext_ws_blk.handle && !b->ext_ws_blk.cpu && b->ext_ws_dsp_va == 0U) {
        return 0;
    }
    if (!xm6_try_acquire_core0(b, 500U)) {
        return 1;
    }
    /* Strict UAF guard: NEVER release Class 0x24 ext_ws while a DSP job or multi-strip
     * Still pipeline may still touch it! If Core 0 is powered down (hw_state != 2),
     * DSP cannot be doing DMA. */
    int still_held = 1;
    uint32_t hw_state = 0U;
    uint8_t lf = 0U, fl = 0U;
    z8_xm6_read_hw_raw(b, &hw_state, &lf, &fl);
    if (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) == 0U &&
        __atomic_load_n(&b->still_in_flight, __ATOMIC_ACQUIRE) == 0U &&
        (hw_state != 2U || z8_xm6_core0_mailbox_idle(b))) {
        b->ext_ws_dsp_va = 0U;
        b->ext_ws_aligned_ptr = 0;
        z8_xm6_dma_slots(b)->zf_mirror_src = 0;
        z8_xm6_dma_slots(b)->zf_mirror_ready = 0U;
        if (b->ext_ws_blk.handle || b->ext_ws_blk.cpu) {
            b->ext_ws_blk.used |= Z8_NFSP_USED_CLEANED_BIT;
            hw_release_class24(b, &b->ext_ws_blk);
        }
        __atomic_store_n(&b->live_flight_logged, 0U, __ATOMIC_RELEASE);
        still_held = 0;
    }
    xm6_release_core0(b);
    return still_held;
}

/* Caller MUST already hold xm6_busy! Submits async request and returns t0_us. */
static uint64_t xm6_submit_async_locked(struct z8_xm6_bridge *b,
                                        uint32_t slot_id,
                                        uint32_t in_dsp_va,
                                        uint32_t out_dsp_va,
                                        uint32_t timeout_ms,
                                        int is_live)
{
    Z8Xm6DmaSlots *slots = xm6_slots(b);
    memset(&slots->req, 0, sizeof(slots->req));
    slots->req.core_id    = 0U;
    slots->req.slot_id    = slot_id;
    slots->req.in_param   = (uint64_t)in_dsp_va;
    slots->req.out_param  = (uint64_t)out_dsp_va;
    slots->req.channel    = 0U;
    slots->req.callback   = xm6_bridge_done_cb;
    slots->req.dsp_status = Z8_XM6_DSP_STATUS_SENTINEL;
    slots->owner          = b;

    __atomic_store_n(&b->cb_code, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&b->done_flag, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->req_in_flight, 1U, __ATOMIC_RELEASE);

    /* Suppress 60 Hz Live HDF FLIGHT_SUBMIT flood: edge-log once per Live session */
    if (!is_live || __atomic_exchange_n(&b->live_flight_logged, 1U, __ATOMIC_ACQ_REL) == 0U) {
        xm6_flight_log(Z8_XM6_FLIGHT_SUBMIT, (uint16_t)slot_id, in_dsp_va, out_dsp_va, timeout_ms);
    }
    uint64_t t0 = hw_time_us(b);
    hw_async_submit(b, &slots->req);
    return t0;
}

/* Caller MUST already hold xm6_busy! Shared completion/timeout/cancel/drain state machine
 * for BOTH synchronous xm6_submit_locked and async z8_xm6_preview_hdf_nv12_finish. */
static uint16_t xm6_wait_finish_locked(struct z8_xm6_bridge *b,
                                       uint32_t slot_id,
                                       uint64_t t0,
                                       uint32_t timeout_ms,
                                       int is_live,
                                       uint32_t *dsp_status_out,
                                       uint32_t *elapsed_us_out,
                                       int *hung_dma_out)
{
    if (hung_dma_out) {
        *hung_dma_out = 0;
    }
    Z8Xm6DmaSlots *slots = xm6_slots(b);

    /* Fast path: already completed (overlap finish, enqueue failure, or immediate mock completion) */
    if (__atomic_load_n(&b->done_flag, __ATOMIC_ACQUIRE) != 0U) {
        uint64_t t1 = hw_time_us(b);
        uint32_t dt = (t1 >= t0) ? (uint32_t)((t1 - t0) > UINT32_MAX ? UINT32_MAX : (t1 - t0)) : 0U;
        (void)xm6_wait_mailbox_idle_bounded(b, 2000U);
        uint32_t st = slots->req.dsp_status;
        __atomic_store_n(&b->last_dsp_status, st, __ATOMIC_RELEASE);
        if (dsp_status_out) {
            *dsp_status_out = st;
        }
        if (elapsed_us_out) {
            *elapsed_us_out = dt;
        }
        if (st == Z8_XM6_DSP_OK) {
            return Z8_XM6_ERR_OK;
        }
        if (is_live) {
            __atomic_store_n(&b->live_flight_logged, 0U, __ATOMIC_RELEASE);
        }
        if (st == Z8_XM6_DSP_ERR_ABORT) {
            xm6_set_last_err(b, Z8_XM6_ERR_ENQUEUE_FAIL);
            return Z8_XM6_ERR_ENQUEUE_FAIL;
        }
        __atomic_store_n(&b->breaker_tripped, 1U, __ATOMIC_RELEASE);
        xm6_set_last_err(b, Z8_XM6_ERR_DSP_ERR);
        return Z8_XM6_ERR_DSP_ERR;
    }

    /* V71.7-r14:
     * - Still/Diag (is_live == 0): <= 2000 us busy-yield prologue (xm6_cpu_yield).
     * - Live Mode 2 (is_live == 1): 0 us prologue -> clean dly_tsk(1) sleep.
     * - Layer 0 EVF/LCD Preview (is_live == 2): <= 250 us sub-tick xm6_cpu_yield()
     *   poll from wait_t0 (avoids TOPPERS dly_tsk(0) 0-1 ms next-tick sleep when
     *   overlapped XM6 is within 0-250 us of finishing), then dly_tsk(0) across
     *   250..2500 us, then dly_tsk(1) beyond 2500 us. */
    uint64_t budget_us = (uint64_t)timeout_ms * UINT64_C(1000);
    uint64_t spin_budget_us = (is_live == 1) ? UINT64_C(0)
                                             : (is_live ? UINT64_C(2500) : UINT64_C(2000));
    if (spin_budget_us > 0U) {
        uint64_t wait_t0 = hw_time_us(b);
        uint64_t prev_t = wait_t0;
        uint32_t stall_iters = 0U;
        for (uint32_t sp = 0U; sp < 65536U; ++sp) {
            if (__atomic_load_n(&b->done_flag, __ATOMIC_ACQUIRE) != 0U ||
                (prev_t >= t0 && (prev_t - t0) >= budget_us)) {
                break;
            }
            if (is_live && prev_t >= wait_t0 && (prev_t - wait_t0) >= UINT64_C(250)) {
                hw_sleep_ms(b, 0U);
            } else {
                xm6_cpu_yield();
            }
            uint64_t now = hw_time_us(b);
            if (now >= wait_t0 && (now - wait_t0) >= spin_budget_us) {
                break;
            }
            if (now == prev_t) {
                if (++stall_iters >= 64U) {
                    break;
                }
            } else {
                prev_t = now;
                stall_iters = 0U;
            }
        }
    }

    /* Bounded dly_tsk(1) polling wait */
    uint32_t iters = 0U;
    while (__atomic_load_n(&b->done_flag, __ATOMIC_ACQUIRE) == 0U) {
        uint64_t now = hw_time_us(b);
        if ((now >= t0 && (now - t0) >= budget_us) || iters >= timeout_ms) {
            break;
        }
        if (!is_live &&
            __atomic_load_n(&b->pool_suspended, __ATOMIC_ACQUIRE) != 0U &&
            now >= t0 && (now - t0) >= UINT64_C(350000)) {
            break;
        }
        hw_sleep_ms(b, 1U);
        ++iters;
    }

    uint64_t t1 = hw_time_us(b);
    uint32_t dt = (t1 >= t0) ? (uint32_t)((t1 - t0) > UINT32_MAX ? UINT32_MAX : (t1 - t0)) : 0U;
    if (elapsed_us_out) {
        *elapsed_us_out = dt;
    }

    /* Re-check done_flag right before issuing cancel (closes boundary completion race) */
    if (__atomic_load_n(&b->done_flag, __ATOMIC_ACQUIRE) != 0U) {
        (void)xm6_wait_mailbox_idle_bounded(b, 2000U);
        uint32_t st = slots->req.dsp_status;
        __atomic_store_n(&b->last_dsp_status, st, __ATOMIC_RELEASE);
        if (dsp_status_out) {
            *dsp_status_out = st;
        }
        if (st == Z8_XM6_DSP_OK) {
            return Z8_XM6_ERR_OK;
        }
        if (is_live) {
            __atomic_store_n(&b->live_flight_logged, 0U, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&b->breaker_tripped, 1U, __ATOMIC_RELEASE);
        xm6_set_last_err(b, Z8_XM6_ERR_DSP_ERR);
        return Z8_XM6_ERR_DSP_ERR;
    }

    /* Timeout: issue native cancel (0x40c90bec) and drain until BOTH req_in_flight==0
     * AND Core 0 mailbox is proven idle (120 ms Live / 500 ms Still). */
    hw_async_cancel(b, &slots->req);
    xm6_flight_log(Z8_XM6_FLIGHT_TIMEOUT, (uint16_t)slot_id, timeout_ms, dt, slots->req.dsp_status);

    uint32_t drain_ms = is_live ? Z8_XM6_LIVE_DRAIN_MS : Z8_XM6_STILL_DRAIN_MS;
    for (uint32_t d = 0U; d < drain_ms; ++d) {
        if (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) == 0U &&
            z8_xm6_core0_mailbox_idle(b)) {
            break;
        }
        hw_sleep_ms(b, 1U);
    }

    int drained = (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) == 0U &&
                   z8_xm6_core0_mailbox_idle(b));
    if (hung_dma_out) {
        *hung_dma_out = drained ? 0 : 1;
    }

    if (is_live == 2) {
        /* Layer 0 Preview (isolated): drained timeout enters preview-only 5s cooldown
         * without touching Live Photo's live_timeout_streak or live_soft_disabled!
         * Only a true hung DMA (drained == 0) trips the global hard breaker. */
        if (drained) {
            __atomic_fetch_add(&b->preview_timeout_streak, 1U, __ATOMIC_ACQ_REL);
            uint64_t now = hw_time_us(b);
            uint64_t until = (now <= UINT64_MAX - Z8_XM6_LIVE_BACKOFF_US)
                                 ? (now + Z8_XM6_LIVE_BACKOFF_US)
                                 : UINT64_MAX;
            __atomic_store_n(&b->preview_backoff_until_us, until, __ATOMIC_RELEASE);
            xm6_set_last_err(b, Z8_XM6_ERR_TIMEOUT);
        } else {
            __atomic_store_n(&b->breaker_tripped, 1U, __ATOMIC_RELEASE);
            xm6_set_last_err(b, Z8_XM6_ERR_TIMEOUT);
        }
    } else if (is_live == 1) {
        __atomic_store_n(&b->live_flight_logged, 0U, __ATOMIC_RELEASE);
        if (drained) {
            /* 2-Tier Breaker (Soft Live Backoff): DSP drained cleanly -> alive!
             * Keep global breaker_tripped == 0 so Still HDF/Grain & Op12 stay 100% active. */
            uint32_t streak = __atomic_fetch_add(&b->live_timeout_streak, 1U, __ATOMIC_ACQ_REL) + 1U;
            if (streak >= Z8_XM6_LIVE_SOFT_DISABLE_STREAK) {
                __atomic_store_n(&b->live_soft_disabled, 1U, __ATOMIC_RELEASE);
                __atomic_store_n(&b->live_backoff_until_us, 0U, __ATOMIC_RELEASE);
            } else {
                uint64_t now = hw_time_us(b);
                uint64_t until = (now <= UINT64_MAX - Z8_XM6_LIVE_BACKOFF_US)
                                     ? (now + Z8_XM6_LIVE_BACKOFF_US)
                                     : UINT64_MAX;
                __atomic_store_n(&b->live_backoff_until_us, until, __ATOMIC_RELEASE);
            }
            xm6_set_last_err(b, Z8_XM6_ERR_TIMEOUT);
        } else {
            /* True DSP hang (not drained after 120 ms) -> trip hard global circuit breaker */
            __atomic_store_n(&b->breaker_tripped, 1U, __ATOMIC_RELEASE);
            xm6_set_last_err(b, Z8_XM6_ERR_TIMEOUT);
        }
    } else {
        /* Still HDF / Still Grain / Diag: trip hard global circuit breaker */
        __atomic_store_n(&b->breaker_tripped, 1U, __ATOMIC_RELEASE);
        xm6_set_last_err(b, Z8_XM6_ERR_TIMEOUT);
    }

    uint32_t st = slots->req.dsp_status;
    __atomic_store_n(&b->last_dsp_status, st, __ATOMIC_RELEASE);
    if (dsp_status_out) {
        *dsp_status_out = st;
    }
    return Z8_XM6_ERR_TIMEOUT;
}

/* Caller MUST already hold xm6_busy! Returns enum Z8Xm6Error (0 == OK). */
static uint16_t xm6_submit_locked(struct z8_xm6_bridge *b,
                                  uint32_t slot_id,
                                  uint32_t in_dsp_va,
                                  uint32_t out_dsp_va,
                                  uint32_t timeout_ms,
                                  int is_live,
                                  uint32_t *dsp_status_out,
                                  uint32_t *elapsed_us_out,
                                  int *hung_dma_out)
{
    uint64_t t0 = xm6_submit_async_locked(b, slot_id, in_dsp_va, out_dsp_va, timeout_ms, is_live);
    return xm6_wait_finish_locked(b, slot_id, t0, timeout_ms, is_live,
                                  dsp_status_out, elapsed_us_out, hung_dma_out);
}

/* ---- Internal Dispatchers for Slot 41 (HDF) & Slot 39 (Grain) ---- */

typedef struct {
    uint8_t  fused_flags;
    uint8_t  req_flags;
    uint8_t  applied_flags;
    int8_t   live_slot;
    uint32_t gtile_dsp;
    uint32_t tee_y_dsp;
    uint32_t tee_c_dsp;
    uint8_t *tee_y_cpu;
    uint8_t *tee_c_cpu;
} Z8Xm6HdfFusedArgs;

static uint16_t xm6_prepare_hdf_dsp_locked(struct z8_xm6_bridge *b,
                                           uint32_t src_y_dsp, uint32_t src_c_dsp,
                                           uint32_t dst_y_dsp, uint32_t dst_c_dsp,
                                           uint32_t width, uint32_t height,
                                           uint32_t y_stride, uint32_t c_stride,
                                           uint8_t hdf_level, uint8_t hdf_mode,
                                           uint32_t fmt_code,
                                           uint32_t ext_ws_dsp_va, uint32_t ext_ws_bytes,
                                           const Z8Xm6HdfFusedArgs *fused,
                                           uint32_t *in_dsp_out, uint32_t *out_dsp_out)
{
    Z8Xm6DmaSlots *slots = xm6_slots(b);
    uint32_t in_dsp = 0U, out_dsp = 0U;

    if (ext_ws_dsp_va == 0U || (ext_ws_dsp_va & 63U) != 0U ||
        ext_ws_bytes < Z8_XM6_HDF_EXT_WS_BYTES) {
        xm6_set_last_err(b, Z8_XM6_ERR_IOMMU_OOB);
        return Z8_XM6_ERR_IOMMU_OOB;
    }
    if (!z8_xm6_core0_arm_to_dsp32(b, (uint64_t)(uintptr_t)&slots->hdf_in,
                                   (uint32_t)sizeof(slots->hdf_in), &in_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, (uint64_t)(uintptr_t)&slots->out_param,
                                   (uint32_t)sizeof(slots->out_param), &out_dsp)) {
        xm6_set_last_err(b, Z8_XM6_ERR_IOMMU_OOB);
        return Z8_XM6_ERR_IOMMU_OOB;
    }

    memset(&slots->hdf_in, 0, sizeof(slots->hdf_in));
    slots->hdf_in.src.plane_addr[0] = (uint64_t)src_y_dsp;
    slots->hdf_in.src.plane_addr[1] = (uint64_t)src_c_dsp;
    slots->hdf_in.src.width         = (int32_t)width;
    slots->hdf_in.src.height        = (int32_t)height;
    slots->hdf_in.src.stride[0]     = (int32_t)y_stride;
    slots->hdf_in.src.stride[1]     = (int32_t)c_stride;
    slots->hdf_in.src.format        = fmt_code;

    slots->hdf_in.bypass_flag    = 0;
    slots->hdf_in.level          = Z8_HDF_SPEC_LEVEL(hdf_level);
    slots->hdf_in.monochrome     = 0U;
    slots->hdf_in.mode           = hdf_mode;
    slots->hdf_in.knee_q16       = 0U;
    slots->hdf_in.neutrality_q8  = 0xFFFFU;
    slots->hdf_in.ev_gain_q8     = 256U;
    slots->hdf_in.white[0]       = 255U;
    slots->hdf_in.white[1]       = 255U;
    slots->hdf_in.white[2]       = 255U;
    slots->hdf_in.style          = Z8_HDF_SPEC_STYLE(hdf_level);
    /* P0 Silicon Safety: ALWAYS pass dedicated 64B-aligned 512 KiB Class 0x24 workspace
     * (NEVER 0, which clobbers Nikon FreeRTOS tsk0esc/tsk1esc @ 0x41940000..0x419A0000!). */
    slots->hdf_in.ext_work_addr  = (uint64_t)ext_ws_dsp_va;
    slots->hdf_in.ext_work_bytes = ext_ws_bytes;

    slots->out_param               = slots->hdf_in.src;
    slots->out_param.plane_addr[0] = (uint64_t)dst_y_dsp;
    slots->out_param.plane_addr[1] = (uint64_t)dst_c_dsp;

    if (fused && fused->fused_flags != 0U) {
        slots->hdf_in.fused_flags   = fused->fused_flags;
        slots->hdf_in.gtile_addr_lo = fused->gtile_dsp;
        if ((fused->fused_flags & Z8_XM6_HDF_FLAG_TEE_LBUF) != 0U) {
            slots->hdf_in.src.plane_addr[2] = (uint64_t)fused->tee_y_dsp;
            slots->hdf_in.src.stride[2]     = (int32_t)width;
            slots->out_param.plane_addr[2]  = (uint64_t)fused->tee_c_dsp;
            slots->out_param.stride[2]      = (int32_t)width;
        }
    }

    z8_xm6_dcache_civac(b, &slots->hdf_in, (uint32_t)sizeof(slots->hdf_in));
    z8_xm6_dcache_civac(b, &slots->out_param, (uint32_t)sizeof(slots->out_param));

    *in_dsp_out  = in_dsp;
    *out_dsp_out = out_dsp;
    return Z8_XM6_ERR_OK;
}

static uint16_t xm6_dispatch_hdf_dsp_locked(struct z8_xm6_bridge *b,
                                            uint32_t src_y_dsp, uint32_t src_c_dsp,
                                            uint32_t dst_y_dsp, uint32_t dst_c_dsp,
                                            uint32_t width, uint32_t height,
                                            uint32_t y_stride, uint32_t c_stride,
                                            uint8_t hdf_level, uint8_t hdf_mode,
                                            uint32_t fmt_code,
                                            uint32_t ext_ws_dsp_va, uint32_t ext_ws_bytes,
                                            const Z8Xm6HdfFusedArgs *fused,
                                            uint32_t timeout_ms, int is_live,
                                            uint32_t *dsp_status_out,
                                            uint32_t *elapsed_us_out,
                                            int *hung_dma_out)
{
    uint32_t in_dsp = 0U, out_dsp = 0U;
    uint16_t err = xm6_prepare_hdf_dsp_locked(b, src_y_dsp, src_c_dsp, dst_y_dsp, dst_c_dsp,
                                              width, height, y_stride, c_stride,
                                              hdf_level, hdf_mode, fmt_code,
                                              ext_ws_dsp_va, ext_ws_bytes, fused,
                                              &in_dsp, &out_dsp);
    if (err != Z8_XM6_ERR_OK) {
        if (hung_dma_out) {
            *hung_dma_out = 0;
        }
        return err;
    }
    return xm6_submit_locked(b, Z8_XM6_SLOT_HDF, in_dsp, out_dsp,
                             timeout_ms, is_live, dsp_status_out,
                             elapsed_us_out, hung_dma_out);
}

static uint16_t xm6_dispatch_hdf_locked(struct z8_xm6_bridge *b,
                                        uint64_t src_y_va, uint64_t src_c_va,
                                        uint64_t dst_y_va, uint64_t dst_c_va,
                                        uint32_t width, uint32_t height,
                                        uint32_t y_stride, uint32_t c_stride,
                                        uint32_t y_span, uint32_t c_span,
                                        uint8_t hdf_level, uint8_t hdf_mode,
                                        uint32_t fmt_code,
                                        uint32_t ext_ws_dsp_va, uint32_t ext_ws_bytes,
                                        uint32_t timeout_ms, int is_live,
                                        uint32_t *dsp_status_out,
                                        uint32_t *elapsed_us_out,
                                        int *hung_dma_out)
{
    uint32_t src_y_dsp = 0U, src_c_dsp = 0U, dst_y_dsp = 0U, dst_c_dsp = 0U;
    if (!z8_xm6_core0_arm_to_dsp32(b, src_y_va, y_span, &src_y_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, src_c_va, c_span, &src_c_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, dst_y_va, y_span, &dst_y_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, dst_c_va, c_span, &dst_c_dsp)) {
        xm6_set_last_err(b, Z8_XM6_ERR_IOMMU_OOB);
        return Z8_XM6_ERR_IOMMU_OOB;
    }
    return xm6_dispatch_hdf_dsp_locked(b, src_y_dsp, src_c_dsp, dst_y_dsp, dst_c_dsp,
                                       width, height, y_stride, c_stride,
                                       hdf_level, hdf_mode, fmt_code,
                                       ext_ws_dsp_va, ext_ws_bytes, 0,
                                       timeout_ms, is_live,
                                       dsp_status_out, elapsed_us_out, hung_dma_out);
}

static uint16_t xm6_dispatch_grain_dsp_locked(struct z8_xm6_bridge *b,
                                              uint32_t src_y_dsp, uint32_t dst_y_dsp,
                                              uint32_t width, uint32_t height,
                                              uint32_t y_stride,
                                              uint8_t intensity, uint8_t size,
                                              uint8_t blur_mode, uint8_t reduced_res,
                                              uint32_t prng_seed,
                                              uint32_t map0_dsp, uint32_t map1_dsp,
                                              uint32_t slice_flags,
                                              uint32_t slice_row_start,
                                              uint32_t slice_row_count,
                                              uint32_t slice_halo_lo,
                                              uint32_t slice_halo_hi,
                                              uint32_t timeout_ms,
                                              uint32_t *dsp_status_out,
                                              uint32_t *elapsed_us_out,
                                              int *hung_dma_out)
{
    if (hung_dma_out) {
        *hung_dma_out = 0;
    }
    Z8Xm6DmaSlots *slots = xm6_slots(b);
    uint32_t in_dsp = 0U, out_dsp = 0U;

    if (!z8_xm6_core0_arm_to_dsp32(b, (uint64_t)(uintptr_t)&slots->grain_in,
                                   (uint32_t)sizeof(slots->grain_in), &in_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, (uint64_t)(uintptr_t)&slots->out_param,
                                   (uint32_t)sizeof(slots->out_param), &out_dsp)) {
        xm6_set_last_err(b, Z8_XM6_ERR_IOMMU_OOB);
        return Z8_XM6_ERR_IOMMU_OOB;
    }

    uint32_t fmt_code = ((reduced_res & Z8_XM6_ZF_GRAIN_REDUCED_HIF10) != 0U)
                            ? Z8_XM6_FMT_Y10_3IN4
                            : Z8_XM6_FMT_Y_ONLY;
    memset(&slots->grain_in, 0, sizeof(slots->grain_in));
    slots->grain_in.src.plane_addr[0] = (uint64_t)src_y_dsp;
    slots->grain_in.src.width         = (int32_t)width;
    slots->grain_in.src.height        = (int32_t)height;
    slots->grain_in.src.stride[0]     = (int32_t)y_stride;
    slots->grain_in.src.format        = fmt_code;
    slots->grain_in.slice_flags       = slice_flags;
    slots->grain_in.slice_row_start   = slice_row_start;
    slots->grain_in.slice_row_count   = slice_row_count;
    slots->grain_in.slice_halo_lo     = slice_halo_lo;
    slots->grain_in.slice_halo_hi     = slice_halo_hi;

    z8_xm6_fill_grain_preset(&slots->grain_in, intensity, size, (uint8_t)(reduced_res & 1U),
                             blur_mode, prng_seed, map0_dsp, map1_dsp);

    memset(&slots->out_param, 0, sizeof(slots->out_param));
    slots->out_param.plane_addr[0] = (uint64_t)dst_y_dsp;
    slots->out_param.width         = (int32_t)width;
    slots->out_param.height        = (int32_t)height;
    slots->out_param.stride[0]     = (int32_t)y_stride;
    slots->out_param.format        = fmt_code;

    z8_xm6_dcache_civac(b, &slots->grain_in, (uint32_t)sizeof(slots->grain_in));
    z8_xm6_dcache_civac(b, &slots->out_param, (uint32_t)sizeof(slots->out_param));

    return xm6_submit_locked(b, Z8_XM6_SLOT_GRAIN_STILL, in_dsp, out_dsp,
                             timeout_ms, 0, dsp_status_out, elapsed_us_out, hung_dma_out);
}

static uint16_t xm6_dispatch_grain_locked(struct z8_xm6_bridge *b,
                                          uint64_t src_y_va, uint64_t dst_y_va,
                                          uint32_t width, uint32_t height,
                                          uint32_t y_stride, uint32_t y_span,
                                          uint8_t intensity, uint8_t size,
                                          uint8_t blur_mode, uint8_t reduced_res,
                                          uint32_t prng_seed,
                                          uint64_t map0_va, uint64_t map1_va,
                                          uint32_t timeout_ms,
                                          uint32_t *dsp_status_out,
                                          uint32_t *elapsed_us_out,
                                          int *hung_dma_out)
{
    uint32_t src_y_dsp = 0U, dst_y_dsp = 0U;
    uint32_t map0_dsp = 0U, map1_dsp = 0U;

    if (!z8_xm6_core0_arm_to_dsp32(b, src_y_va, y_span, &src_y_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, dst_y_va, y_span, &dst_y_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, map0_va, Z8_XM6_ZFG1_MAP_BYTES, &map0_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, map1_va, Z8_XM6_ZFG1_MAP_BYTES, &map1_dsp)) {
        if (hung_dma_out) {
            *hung_dma_out = 0;
        }
        xm6_set_last_err(b, Z8_XM6_ERR_IOMMU_OOB);
        return Z8_XM6_ERR_IOMMU_OOB;
    }

    return xm6_dispatch_grain_dsp_locked(b, src_y_dsp, dst_y_dsp,
                                         width, height, y_stride,
                                         intensity, size, blur_mode, reduced_res,
                                         prng_seed, map0_dsp, map1_dsp,
                                         0U, 0U, 0U, 0U, 0U,
                                         timeout_ms, dsp_status_out,
                                         elapsed_us_out, hung_dma_out);
}

static inline uint64_t xm6_strip_cpu_alias(uint64_t arm_va)
{
    return (arm_va >= UINT64_C(0x0c40000000) && arm_va < UINT64_C(0x0cc0000000))
               ? (arm_va - UINT64_C(0x400000000))
               : arm_va;
}

/* Acquire Core 0 lock + verify present & mailbox-idle for a single Still strip/phase.
 * Caller manages b->still_in_flight around the whole Still job. */
static __attribute__((noinline))
int xm6_still_acquire_step_core0(struct z8_xm6_bridge *b, uint8_t xm6_mode)
{
    if (!xm6_try_acquire_core0(b, 250U)) {
        z8_xm6_record_fallback(b, Z8_XM6_ERR_BUSY);
        return 0;
    }
    if (!xm6_core0_hw_present_ready(b, xm6_mode) ||
        !xm6_wait_mailbox_idle_bounded(b, 15000U)) {
        xm6_release_core0(b);
        z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
        return 0;
    }
    return 1;
}

/* Acquire Core 0 lock + verify present & mailbox-idle for single-shot Still/Op12 jobs.
 * Records ERR_BUSY / ERR_NOT_READY fallback automatically on failure. */
static __attribute__((noinline))
int xm6_still_acquire_core0(struct z8_xm6_bridge *b, uint8_t xm6_mode)
{
    __atomic_fetch_add(&b->still_in_flight, 1U, __ATOMIC_ACQ_REL);
    if (!xm6_still_acquire_step_core0(b, xm6_mode)) {
        __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
        return 0;
    }
    return 1;
}

static __attribute__((noinline))
void xm6_still_release_core0(struct z8_xm6_bridge *b)
{
    xm6_release_core0(b);
    __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
}

static inline void xm6_still_yield_if_waiters(struct z8_xm6_bridge *b)
{
    if (__atomic_load_n(&b->waiters, __ATOMIC_ACQUIRE) != 0U) {
        __atomic_fetch_add(&b->still_interleave_yields, 1U, __ATOMIC_RELAXED);
        hw_sleep_ms(b, 1U);
    }
}

/* ---- V71.7-r19 512 MiB Window Boundary Capper & Strip Geometry Helpers ---- */

static uint32_t xm6_calc_still_strip_rows(uint32_t width, uint32_t height, int is_nv12)
{
    if ((uint64_t)width * (uint64_t)height <= UINT64_C(1500000)) {
        return height;
    }
    uint32_t sr = 1280000U / width;
    sr &= ~15U;
    if (sr < 32U) {
        sr = 32U;
    }
    if (is_nv12 && (sr & 1U) != 0U) {
        sr &= ~1U;
    }
    if (sr > height) {
        sr = height;
    }
    return sr;
}

/* Returns max contiguous rows (<= want_rows) starting at row_origin inside a single Core 0
 * IOMMU window without crossing a 512 MiB ARM VA boundary. */
static uint32_t xm6_max_rows_in_win(const struct z8_xm6_bridge *b,
                                    uint64_t base_va,
                                    uint32_t stride,
                                    uint32_t width,
                                    uint32_t row_origin,
                                    uint32_t want_rows,
                                    uint32_t *out_dsp)
{
    if (!base_va || !stride || !width || !want_rows) {
        return 0U;
    }
    uint64_t row_va = base_va + (uint64_t)row_origin * (uint64_t)stride;
    uint64_t dma = xm6_strip_cpu_alias(row_va);

    for (uint32_t w = Z8_XM6_IOMMU_WIN_FIRST; w <= Z8_XM6_IOMMU_WIN_LAST; ++w) {
        uint64_t w_base = hw_iommu_win_base(b, w);
        uint64_t w_size = (uint64_t)hw_iommu_win_size(b, w);
        if (w_size == 0U || dma < w_base || (dma - w_base) >= w_size) {
            continue;
        }
        uint64_t avail = w_size - (dma - w_base);
        uint64_t rem_512m = UINT64_C(0x20000000) - (dma & UINT64_C(0x1fffffff));
        if (rem_512m < avail) {
            avail = rem_512m;
        }
        if (avail < (uint64_t)width) {
            return 0U;
        }
        uint64_t max_r64 = 1ULL + (avail - (uint64_t)width) / (uint64_t)stride;
        uint32_t max_r = (max_r64 > (uint64_t)want_rows) ? want_rows : (uint32_t)max_r64;
        uint32_t span = (max_r - 1U) * stride + width;
        uint32_t dsp = 0U;
        if (!z8_xm6_core0_arm_to_dsp32(b, row_va, span, &dsp)) {
            return 0U;
        }
        if (out_dsp) {
            *out_dsp = dsp;
        }
        return max_r;
    }
    return 0U;
}

/* Cap Stage 3 HDF / Fused HDF+Grain row strip [r0 .. r0 + want_rows) so src_y, src_c,
 * dst_y, dst_c (including 0..4 bottom halo rows when fused_grain blur in {3,5,7,9}) each
 * translate contiguously inside one Core 0 IOMMU window without straddling 512 MiB. */
static uint32_t xm6_cap_strip_for_512m(const struct z8_xm6_bridge *b,
                                       uint64_t src_y_dma, uint64_t src_c_dma,
                                       uint64_t dst_y_dma, uint64_t dst_c_dma,
                                       uint32_t width, uint32_t height,
                                       uint32_t y_stride, uint32_t c_stride,
                                       int is_nv12, uint32_t bottom_halo_rows,
                                       uint32_t r0, uint32_t want_rows,
                                       uint32_t *sy_dsp_out, uint32_t *sc_dsp_out,
                                       uint32_t *dy_dsp_out, uint32_t *dc_dsp_out)
{
    if (r0 >= height || !want_rows) {
        return 0U;
    }
    if (want_rows > height - r0) {
        want_rows = height - r0;
    }
    uint32_t ch = is_nv12 ? ((height + 1U) >> 1) : height;
    uint32_t c_r0 = is_nv12 ? (r0 >> 1) : r0;
    uint32_t dy_dsp = 0U, dc_dsp = 0U, sy_dsp = 0U, sc_dsp = 0U;

    /* Destination Y & C */
    uint32_t dy_allow = xm6_max_rows_in_win(b, dst_y_dma, y_stride, width, r0, want_rows, &dy_dsp);
    if (!dy_allow) {
        return 0U;
    }
    uint32_t dc_want = is_nv12 ? (((r0 + want_rows + 1U) >> 1) - c_r0) : want_rows;
    uint32_t dc_max  = xm6_max_rows_in_win(b, dst_c_dma, c_stride, width, c_r0, dc_want, &dc_dsp);
    if (!dc_max) {
        return 0U;
    }
    uint32_t dc_allow = is_nv12
                            ? ((c_r0 + dc_max >= ch) ? (height - r0) : (dc_max * 2U))
                            : dc_max;

    /* Source Y & C (with optional +bottom_halo_rows for fused blur in {3,5,7,9}) */
    uint32_t y_last_excl = r0 + want_rows;
    if (bottom_halo_rows > 0U && y_last_excl < height) {
        y_last_excl = (y_last_excl + bottom_halo_rows < height)
                          ? (y_last_excl + bottom_halo_rows)
                          : height;
    }
    uint32_t sy_want = y_last_excl - r0;
    uint32_t sy_max  = xm6_max_rows_in_win(b, src_y_dma, y_stride, width, r0, sy_want, &sy_dsp);
    if (!sy_max) {
        return 0U;
    }
    uint32_t sy_allow;
    if (bottom_halo_rows == 0U || r0 + sy_max >= height) {
        sy_allow = (r0 + sy_max >= height) ? (height - r0) : sy_max;
    } else {
        sy_allow = (sy_max > bottom_halo_rows) ? (sy_max - bottom_halo_rows) : 0U;
    }

    uint32_t c_last_excl = is_nv12 ? ((y_last_excl + 1U) >> 1) : y_last_excl;
    uint32_t sc_want = c_last_excl - c_r0;
    uint32_t sc_max  = xm6_max_rows_in_win(b, src_c_dma, c_stride, width, c_r0, sc_want, &sc_dsp);
    if (!sc_max) {
        return 0U;
    }
    uint32_t sc_allow;
    if (bottom_halo_rows == 0U || c_r0 + sc_max >= ch) {
        sc_allow = is_nv12
                       ? ((c_r0 + sc_max >= ch) ? (height - r0) : (sc_max * 2U))
                       : sc_max;
    } else if (is_nv12) {
        uint32_t y_span_c = sc_max * 2U;
        sc_allow = (y_span_c > bottom_halo_rows) ? (y_span_c - bottom_halo_rows) : 0U;
    } else {
        sc_allow = (sc_max > bottom_halo_rows) ? (sc_max - bottom_halo_rows) : 0U;
    }

    uint32_t cap = want_rows;
    if (dy_allow < cap) cap = dy_allow;
    if (dc_allow < cap) cap = dc_allow;
    if (sy_allow < cap) cap = sy_allow;
    if (sc_allow < cap) cap = sc_allow;
    if (is_nv12 && r0 + cap < height) {
        cap &= ~1U;
    }
    if (!cap) {
        return 0U;
    }
    if (sy_dsp_out) *sy_dsp_out = sy_dsp;
    if (sc_dsp_out) *sc_dsp_out = sc_dsp;
    if (dy_dsp_out) *dy_dsp_out = dy_dsp;
    if (dc_dsp_out) *dc_dsp_out = dc_dsp;
    return cap;
}

/* Compute Stage 1 HDF grid dimensions (exact match to ricoh_hdf_xm6_opt.cpp) */
static void xm6_still_hdf_grid_dims(uint32_t width, uint32_t height,
                                    uint32_t *b_out, uint32_t *gh_out)
{
    uint32_t b = 1U, gw, gh, gws;
    for (;;) {
        gw  = (width  + b - 1U) / b;
        gh  = (height + b - 1U) / b;
        gws = (gw + 7U) & ~7U;
        if (gw <= 344U && gh <= 344U && (uint64_t)gws * gh <= 68608U) {
            break;
        }
        ++b;
    }
    *b_out  = b;
    *gh_out = gh;
}

/* Cap Stage 1 grid-row chunk [gy0 .. gy0 + gcnt) when source straddles a 512 MiB boundary */
static uint32_t xm6_cap_s1_grid_rows_for_512m(const struct z8_xm6_bridge *b,
                                              uint64_t src_y_dma, uint64_t src_c_dma,
                                              uint32_t width, uint32_t height,
                                              uint32_t y_stride, uint32_t c_stride,
                                              int is_nv12, uint32_t grid_b, uint32_t gh,
                                              uint32_t gy0, uint32_t *sy_orig_out,
                                              uint32_t *sy_dsp_out, uint32_t *sc_dsp_out)
{
    uint32_t y_start = gy0 * grid_b;
    uint32_t sy_orig = is_nv12 ? (y_start & ~1U) : y_start;
    uint32_t ch      = is_nv12 ? ((height + 1U) >> 1) : height;
    uint32_t c_r0    = is_nv12 ? (sy_orig >> 1) : sy_orig;
    uint32_t sy_dsp = 0U, sc_dsp = 0U;

    uint32_t sy_max = xm6_max_rows_in_win(b, src_y_dma, y_stride, width,
                                          sy_orig, height - sy_orig, &sy_dsp);
    if (!sy_max) {
        return 0U;
    }
    uint32_t sc_max = xm6_max_rows_in_win(b, src_c_dma, c_stride, width,
                                          c_r0, ch - c_r0, &sc_dsp);
    if (!sc_max) {
        return 0U;
    }
    uint32_t max_y_end = sy_orig + sy_max;
    uint32_t max_c_y_end = is_nv12
                               ? ((c_r0 + sc_max >= ch) ? height : ((c_r0 + sc_max) * 2U))
                               : (c_r0 + sc_max);
    if (max_c_y_end < max_y_end) {
        max_y_end = max_c_y_end;
    }
    uint32_t gcnt = 0U;
    while (gy0 + gcnt < gh) {
        uint32_t gy_y_end = (gy0 + gcnt + 1U) * grid_b;
        if (gy_y_end > height) {
            gy_y_end = height;
        }
        if (gy_y_end > max_y_end) {
            break;
        }
        ++gcnt;
    }
    if (!gcnt) {
        return 0U;
    }
    if (sy_orig_out) *sy_orig_out = sy_orig;
    if (sy_dsp_out)  *sy_dsp_out  = sy_dsp;
    if (sc_dsp_out)  *sc_dsp_out  = sc_dsp;
    return gcnt;
}

/* Cap Slot 39 FilmGrain row strip [r0 .. r0 + want_rows) for 512 MiB window containment.
 * For BUF_SHIFTED Slot 39, src starts at y_in_start = max(0, r0 - r_tot) and dst starts at r0. */
static uint32_t xm6_cap_grain_strip_for_512m(const struct z8_xm6_bridge *b,
                                             uint64_t src_y_dma, uint64_t dst_y_dma,
                                             uint32_t width, uint32_t height,
                                             uint32_t y_stride, uint32_t r_tot,
                                             uint32_t r0, uint32_t want_rows,
                                             uint32_t *sy_dsp_out, uint32_t *dy_dsp_out)
{
    if (r0 >= height || !want_rows) {
        return 0U;
    }
    if (want_rows > height - r0) {
        want_rows = height - r0;
    }
    uint32_t dy_dsp = 0U, sy_dsp = 0U;
    uint32_t dy_allow = xm6_max_rows_in_win(b, dst_y_dma, y_stride, width, r0, want_rows, &dy_dsp);
    if (!dy_allow) {
        return 0U;
    }
    uint32_t y_in_start = (r0 > r_tot) ? (r0 - r_tot) : 0U;
    uint32_t y_in_end   = (r0 + want_rows + r_tot < height) ? (r0 + want_rows + r_tot) : height;
    uint32_t sy_max = xm6_max_rows_in_win(b, src_y_dma, y_stride, width,
                                          y_in_start, y_in_end - y_in_start, &sy_dsp);
    if (!sy_max) {
        return 0U;
    }
    uint32_t covered_end = y_in_start + sy_max;
    uint32_t sy_allow;
    if (covered_end >= height) {
        sy_allow = height - r0;
    } else if (covered_end > r0 + r_tot) {
        sy_allow = covered_end - r0 - r_tot;
    } else {
        sy_allow = 0U;
    }
    uint32_t cap = (dy_allow < sy_allow) ? dy_allow : sy_allow;
    if (!cap) {
        return 0U;
    }
    if (sy_dsp_out) *sy_dsp_out = sy_dsp;
    if (dy_dsp_out) *dy_dsp_out = dy_dsp;
    return cap;
}

static uint32_t xm6_grain_blur_rtot(uint8_t blur_kernel_size)
{
    if (blur_kernel_size == 3U) return 1U;
    if (blur_kernel_size == 5U) return 2U;
    if (blur_kernel_size == 7U) return 3U;
    if (blur_kernel_size == 9U) return 4U;
    return 0U;
}

static uint16_t xm6_dispatch_still_sub_locked(struct z8_xm6_bridge *b,
                                              uint32_t src_y_dsp, uint32_t src_c_dsp,
                                              uint32_t dst_y_dsp, uint32_t dst_c_dsp,
                                              uint32_t width, uint32_t height,
                                              uint32_t y_stride, uint32_t c_stride,
                                              uint8_t hdf_level, uint32_t fmt_code,
                                              uint32_t still_ext_ws_dsp,
                                              const Z8Xm6StillSubParam *sub_src,
                                              uint32_t timeout_ms,
                                              uint32_t *dsp_status_out,
                                              uint32_t *elapsed_us_out,
                                              int *hung_dma_out)
{
    Z8Xm6DmaSlots *slots = xm6_slots(b);
    uint32_t sub_dsp = 0U;
    if (!z8_xm6_core0_arm_to_dsp32(b, (uint64_t)(uintptr_t)&slots->still_sub,
                                   (uint32_t)sizeof(slots->still_sub), &sub_dsp)) {
        if (hung_dma_out) {
            *hung_dma_out = 0;
        }
        xm6_set_last_err(b, Z8_XM6_ERR_IOMMU_OOB);
        return Z8_XM6_ERR_IOMMU_OOB;
    }
    slots->still_sub = *sub_src;
    z8_xm6_dcache_civac(b, &slots->still_sub, (uint32_t)sizeof(slots->still_sub));

    Z8Xm6HdfFusedArgs fargs;
    memset(&fargs, 0, sizeof(fargs));
    fargs.fused_flags = Z8_XM6_HDF_FLAG_STILL_SUBPARAM;
    fargs.gtile_dsp   = sub_dsp;
    return xm6_dispatch_hdf_dsp_locked(b, src_y_dsp, src_c_dsp, dst_y_dsp, dst_c_dsp,
                                       width, height, y_stride, c_stride,
                                       hdf_level, Z8_XM6_HDF_MODE_STILL_GENERAL, fmt_code,
                                       still_ext_ws_dsp, Z8_XM6_HDF_EXT_WS_BYTES,
                                       &fargs, timeout_ms, 0,
                                       dsp_status_out, elapsed_us_out, hung_dma_out);
}

static void xm6_fill_still_sub_grain(Z8Xm6StillSubParam *sub,
                                     const Z8Xm6GrainIn *gpreset)
{
    sub->map_blend_weight = gpreset->map_blend_weight;
    sub->blur_kernel_size = gpreset->blur_kernel_size;
    sub->map_dim          = gpreset->map_dim;
    sub->tile_period      = gpreset->tile_period;
    sub->tile_step        = gpreset->tile_step;
    sub->z8_mode_flags    = gpreset->z8_mode_flags;
    sub->tone_knee_lo     = gpreset->tone_knee_lo;
    sub->tone_knee_hi     = gpreset->tone_knee_hi;
    sub->prng_seed        = gpreset->prng_seed;
    sub->mapA_addr        = gpreset->mapA_addr;
    sub->mapB_addr        = gpreset->mapB_addr;
}

static int xm6_map_still_step_err(struct z8_xm6_bridge *b,
                                  uint16_t err, uint32_t dsp_st,
                                  int hung_dma, int any_dst_written)
{
    __atomic_fetch_add(&b->fallback_cnt, 1U, __ATOMIC_RELAXED);
    if (hung_dma != 0) {
        __atomic_store_n(&b->still_hung_dma, 1U, __ATOMIC_RELEASE);
        return Z8_XM6_STILL_HUNG_DMA;
    }
    if (!any_dst_written &&
        (err == Z8_XM6_ERR_IOMMU_OOB || err == Z8_XM6_ERR_ENQUEUE_FAIL ||
         err == Z8_XM6_ERR_ALLOC_FAIL ||
         (err == Z8_XM6_ERR_DSP_ERR && dsp_st == Z8_XM6_DSP_ERR_BAD_PARAM))) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    return Z8_XM6_STILL_FALLBACK_DIRTY;
}

/* ---- Still Photo Integration Entry Points (V71.7-r19 Interleaved + Fused) ---- */

static int xm6_still_hdf_exec(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                              uint64_t src_y_dma, uint64_t src_c_dma,
                              uint64_t dst_y_dma, uint64_t dst_c_dma,
                              uint32_t width, uint32_t height,
                              uint32_t y_stride, uint32_t c_stride,
                              uint32_t y_span, uint32_t c_span,
                              uint8_t hdf_level, uint32_t fmt_code,
                              int fused_grain,
                              uint8_t intensity, uint8_t size,
                              uint8_t blur_mode, uint8_t reduced_res,
                              uint32_t prng_seed, const void *zf_raw_buf,
                              uint32_t *elapsed_us_out)
{
    if (elapsed_us_out) {
        *elapsed_us_out = 0U;
    }
    if (!b || xm6_mode != Z8_XM6_MODE_AUTO) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    if (!z8_xm6_core0_hw_ready(b, xm6_mode)) {
        z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    uint8_t h_lvl = Z8_HDF_SPEC_LEVEL(hdf_level);
    uint8_t h_sty = Z8_HDF_SPEC_STYLE(hdf_level);
    int is_10bit = (fmt_code == Z8_XM6_FMT_HIF10_420) ? 1 : 0;
    uint32_t row_bytes = is_10bit ? (((width + 2U) / 3U) * 4U) : width;
    if (!width || !height || width > 8256U || height > 8256U || (width & 3U) != 0U ||
        y_stride < row_bytes || c_stride < row_bytes ||
        (fmt_code != Z8_XM6_FMT_NV16 && fmt_code != Z8_XM6_FMT_NV12 && !is_10bit) ||
        (is_10bit && ((y_stride & 63U) != 0U || (c_stride & 63U) != 0U || (height & 1U) != 0U)) ||
        h_lvl < Z8_HDF_WEAK || h_lvl > Z8_HDF_STRONG || h_sty > Z8_HDF_STYLE_MAX) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    int is_nv12 = (fmt_code == Z8_XM6_FMT_NV12 || is_10bit) ? 1 : 0;
    uint32_t ch = is_nv12 ? ((height + 1U) >> 1) : height;
    if ((uint64_t)y_span < (uint64_t)(height - 1U) * y_stride + row_bytes ||
        (uint64_t)c_span < (uint64_t)(ch - 1U) * c_stride + row_bytes) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }

    Z8Xm6GrainIn gpreset;
    memset(&gpreset, 0, sizeof(gpreset));
    uint32_t bottom_halo_rows = 0U;
    if (fused_grain) {
        if (!xm6_validate_zfg1_header(zf_raw_buf) ||
            intensity == 0U || intensity > Z8_ZF_INTENSITY_MAX ||
            size < Z8_ZF_SIZE_MIN || size > Z8_ZF_SIZE_MAX) {
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }
        z8_xm6_fill_grain_preset(&gpreset, intensity, size, reduced_res,
                                 blur_mode, prng_seed, 0U, 0U);
        if (gpreset.bypass_flag != 0 ||
            (is_10bit && gpreset.blur_kernel_size != 0U) ||
            gpreset.blur_kernel_size >= 10U ||
            (((0x2A9U >> gpreset.blur_kernel_size) & 1U) == 0U)) {
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }
        bottom_halo_rows = xm6_grain_blur_rtot(gpreset.blur_kernel_size);
    }

    int in_place = (xm6_strip_cpu_alias(src_y_dma) == xm6_strip_cpu_alias(dst_y_dma) &&
                    xm6_strip_cpu_alias(src_c_dma) == xm6_strip_cpu_alias(dst_c_dma))
                       ? 1
                       : 0;

    uint32_t full_sy_dsp = 0U, full_sc_dsp = 0U, full_dy_dsp = 0U, full_dc_dsp = 0U;
    int full_src_ok = z8_xm6_core0_arm_to_dsp32(b, src_y_dma, y_span, &full_sy_dsp) &&
                      z8_xm6_core0_arm_to_dsp32(b, src_c_dma, c_span, &full_sc_dsp);
    int full_dst_ok = z8_xm6_core0_arm_to_dsp32(b, dst_y_dma, y_span, &full_dy_dsp) &&
                      z8_xm6_core0_arm_to_dsp32(b, dst_c_dma, c_span, &full_dc_dsp);
    int full_ok = full_src_ok && full_dst_ok;

    uint32_t grid_b = 1U, gh = 1U;
    uint32_t strip_target = xm6_calc_still_strip_rows(width, height, is_nv12);

    /* Pre-flight IOMMU dry-run when any plane crosses a 512 MiB window boundary:
     * guarantees 0 Core 0 acquisitions and 0 partial writes on unmappable planes! */
    if (!full_ok) {
        xm6_still_hdf_grid_dims(width, height, &grid_b, &gh);
        if (!full_src_ok) {
            uint32_t gy0 = 0U;
            while (gy0 < gh) {
                uint32_t gcnt = xm6_cap_s1_grid_rows_for_512m(b, src_y_dma, src_c_dma,
                                                              row_bytes, height, y_stride, c_stride,
                                                              is_nv12, grid_b, gh, gy0,
                                                              0, 0, 0);
                if (!gcnt) {
                    z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
                    return Z8_XM6_STILL_FALLBACK_CLEAN;
                }
                gy0 += gcnt;
            }
        }
        uint32_t r0 = 0U;
        while (r0 < height) {
            uint32_t want = (height - r0 < strip_target) ? (height - r0) : strip_target;
            uint32_t rcnt = xm6_cap_strip_for_512m(b, src_y_dma, src_c_dma,
                                                   dst_y_dma, dst_c_dma,
                                                   row_bytes, height, y_stride, c_stride,
                                                   is_nv12, bottom_halo_rows,
                                                   r0, want, 0, 0, 0, 0);
            if (!rcnt) {
                z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
                return Z8_XM6_STILL_FALLBACK_CLEAN;
            }
            r0 += rcnt;
        }
    }

    int use_single_shot = (full_ok && (uint64_t)width * (uint64_t)height <= UINT64_C(1500000));
    if (use_single_shot) {
        if (!xm6_still_acquire_core0(b, xm6_mode)) {
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }
        uint32_t ext_base_dsp = 0U;
        uint16_t ws_err = xm6_ensure_ext_ws_locked(b, &ext_base_dsp);
        uint32_t map0_dsp = 0U, map1_dsp = 0U;
        if (ws_err == Z8_XM6_ERR_OK && fused_grain) {
            ws_err = xm6_prepare_zf_maps_locked(b, zf_raw_buf, &map0_dsp, &map1_dsp);
        }
        if (ws_err != Z8_XM6_ERR_OK) {
            xm6_still_release_core0(b);
            z8_xm6_record_fallback(b, ws_err);
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }

        uint32_t still_ext_ws_dsp = ext_base_dsp + Z8_XM6_STILL_EXT_WS_OFFSET;
        uint32_t dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        uint32_t dt_us = 0U;
        int hung_dma = 0;
        uint16_t err;
        if (!fused_grain) {
            err = xm6_dispatch_hdf_dsp_locked(b, full_sy_dsp, full_sc_dsp,
                                              full_dy_dsp, full_dc_dsp,
                                              width, height, y_stride, c_stride,
                                              hdf_level, Z8_XM6_HDF_MODE_STILL_GENERAL, fmt_code,
                                              still_ext_ws_dsp, Z8_XM6_HDF_EXT_WS_BYTES, 0,
                                              Z8_XM6_TIMEOUT_STILL_MS, 0,
                                              &dsp_st, &dt_us, &hung_dma);
        } else {
            z8_xm6_fill_grain_preset(&gpreset, intensity, size, reduced_res,
                                     blur_mode, prng_seed, map0_dsp, map1_dsp);
            Z8Xm6StillSubParam sub;
            memset(&sub, 0, sizeof(sub));
            sub.magic       = Z8_XM6_HDF_STILL_SUBPARAM_MAGIC;
            sub.stage_mask  = Z8_XM6_HDF_STILL_STAGE_ALL;
            sub.grain_flags = (uint8_t)(Z8_XM6_HDF_STILL_GRAIN_ENABLE |
                                        (in_place ? Z8_XM6_HDF_STILL_IN_PLACE : 0U));
            sub.row_start   = 0U;
            sub.row_count   = (uint16_t)height;
            xm6_fill_still_sub_grain(&sub, &gpreset);
            err = xm6_dispatch_still_sub_locked(b, full_sy_dsp, full_sc_dsp,
                                                full_dy_dsp, full_dc_dsp,
                                                width, height, y_stride, c_stride,
                                                hdf_level, fmt_code, still_ext_ws_dsp,
                                                &sub, Z8_XM6_TIMEOUT_STILL_MS,
                                                &dsp_st, &dt_us, &hung_dma);
        }
        xm6_still_release_core0(b);

        if (elapsed_us_out) {
            *elapsed_us_out = dt_us;
        }
        if (err == Z8_XM6_ERR_OK) {
            if (fused_grain && gpreset.blur_kernel_size >= 5U) {
                volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
                z8_fpt_inc(&fpt->fused_med_large_ok);
                z8_fpt_touch(fpt);
            }
            return Z8_XM6_STILL_OK;
        }
        return xm6_map_still_step_err(b, err, dsp_st, hung_dma, 0);
    }

    /* Multi-strip interleaved Still pipeline (> 1.5M px or 512 MiB boundary straddle):
     *   Phase 1: Stage 1 + Stage 2 (~12-15 ms), into PRIVATE still_ext_ws (+512 KiB)
     *   Phase 2: Stage 3 row strips (~18-20 ms each), yielding Core 0 between strips
     *            whenever Live/Layer 0 is waiting! */
    xm6_still_hdf_grid_dims(width, height, &grid_b, &gh);
    __atomic_fetch_add(&b->still_in_flight, 1U, __ATOMIC_ACQ_REL);

    uint64_t total_dt_us = 0ULL;
    uint32_t saved_ext_base_dsp = 0U;
    uint32_t map0_dsp = 0U, map1_dsp = 0U;
    int any_dst_written = 0;
    /* 10-bit HIF10 has no ARM NEON fallback: losing any single strip under prio-30
     * SDR Layer 0 / LiveWorker preemption would force 100% HDF bypass. Hold Core 0
     * continuously across strips for HIF10 while keeping 8-bit NV16 strip-interleaved. */
    int hold_core0 = is_10bit;
    int core0_held = 0;

    /* Phase 1: Stage 1 (+ Stage 2 on final chunk) */
    uint32_t gy0 = 0U;
    while (gy0 < gh) {
        uint32_t sy_orig = 0U, sy_dsp = 0U, sc_dsp = 0U;
        uint32_t gcnt = gh;
        int s1_shifted = 0;
        if (full_src_ok) {
            sy_dsp = full_sy_dsp;
            sc_dsp = full_sc_dsp;
            gcnt   = gh;
        } else {
            gcnt = xm6_cap_s1_grid_rows_for_512m(b, src_y_dma, src_c_dma,
                                                 row_bytes, height, y_stride, c_stride,
                                                 is_nv12, grid_b, gh, gy0,
                                                 &sy_orig, &sy_dsp, &sc_dsp);
            if (!gcnt) {
                if (core0_held) {
                    xm6_release_core0(b);
                }
                __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
                z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
                return Z8_XM6_STILL_FALLBACK_CLEAN;
            }
            s1_shifted = 1;
        }
        uint8_t smask = (gy0 + gcnt >= gh)
                            ? (uint8_t)(Z8_XM6_HDF_STILL_STAGE_1 | Z8_XM6_HDF_STILL_STAGE_2)
                            : (uint8_t)Z8_XM6_HDF_STILL_STAGE_1;

        if (!core0_held) {
            if (!xm6_still_acquire_step_core0(b, xm6_mode)) {
                __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
                return Z8_XM6_STILL_FALLBACK_CLEAN;
            }
            core0_held = 1;
        } else if (!xm6_core0_hw_present_ready(b, xm6_mode) ||
                   !xm6_wait_mailbox_idle_bounded(b, 15000U)) {
            xm6_release_core0(b);
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }
        if (saved_ext_base_dsp == 0U) {
            uint16_t ws_err = xm6_ensure_ext_ws_locked(b, &saved_ext_base_dsp);
            if (ws_err == Z8_XM6_ERR_OK && fused_grain) {
                ws_err = xm6_prepare_zf_maps_locked(b, zf_raw_buf, &map0_dsp, &map1_dsp);
            }
            if (ws_err != Z8_XM6_ERR_OK) {
                xm6_release_core0(b);
                __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
                z8_xm6_record_fallback(b, ws_err);
                return Z8_XM6_STILL_FALLBACK_CLEAN;
            }
            if (fused_grain) {
                z8_xm6_fill_grain_preset(&gpreset, intensity, size, reduced_res,
                                         blur_mode, prng_seed, map0_dsp, map1_dsp);
            }
        } else if (b->ext_ws_dsp_va != saved_ext_base_dsp) {
            xm6_release_core0(b);
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_ALLOC_FAIL);
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }

        Z8Xm6StillSubParam sub;
        memset(&sub, 0, sizeof(sub));
        sub.magic          = Z8_XM6_HDF_STILL_SUBPARAM_MAGIC;
        sub.stage_mask     = smask;
        sub.grain_flags    = s1_shifted ? (uint8_t)Z8_XM6_HDF_STILL_BUF_SHIFTED : 0U;
        sub.src_row_origin = (uint16_t)sy_orig;
        sub.dst_row_origin = 0U;
        sub.s1_gy_start    = (uint16_t)gy0;
        sub.s1_gy_count    = (uint16_t)gcnt;

        uint32_t still_ext_ws_dsp = saved_ext_base_dsp + Z8_XM6_STILL_EXT_WS_OFFSET;
        uint32_t dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        uint32_t step_us = 0U;
        int hung_dma = 0;
        /* Pass valid non-zero out plane_addr (Stage 1/2 never writes out!) */
        uint32_t out_y_tmp = full_dst_ok ? full_dy_dsp : sy_dsp;
        uint32_t out_c_tmp = full_dst_ok ? full_dc_dsp : sc_dsp;
        uint16_t err = xm6_dispatch_still_sub_locked(b, sy_dsp, sc_dsp, out_y_tmp, out_c_tmp,
                                                     width, height, y_stride, c_stride,
                                                     hdf_level, fmt_code, still_ext_ws_dsp,
                                                     &sub, Z8_XM6_TIMEOUT_STILL_MS,
                                                     &dsp_st, &step_us, &hung_dma);
        if (!hold_core0 || err != Z8_XM6_ERR_OK) {
            xm6_release_core0(b);
            core0_held = 0;
        }
        total_dt_us += step_us;

        if (err != Z8_XM6_ERR_OK) {
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            if (elapsed_us_out) {
                *elapsed_us_out = (total_dt_us > UINT32_MAX) ? UINT32_MAX : (uint32_t)total_dt_us;
            }
            /* Stage 1/2 NEVER writes destination planes! */
            if (hung_dma != 0) {
                __atomic_fetch_add(&b->fallback_cnt, 1U, __ATOMIC_RELAXED);
                __atomic_store_n(&b->still_hung_dma, 1U, __ATOMIC_RELEASE);
                return Z8_XM6_STILL_HUNG_DMA;
            }
            __atomic_fetch_add(&b->fallback_cnt, 1U, __ATOMIC_RELAXED);
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }

        gy0 += gcnt;
        if (!hold_core0) {
            xm6_still_yield_if_waiters(b);
        }
    }

    /* Phase 2: Stage 3 interleaved row-strip loop */
    uint32_t r0 = 0U;
    while (r0 < height) {
        uint32_t want = (height - r0 < strip_target) ? (height - r0) : strip_target;
        uint32_t sy_dsp = 0U, sc_dsp = 0U, dy_dsp = 0U, dc_dsp = 0U;
        uint32_t rcnt = xm6_cap_strip_for_512m(b, src_y_dma, src_c_dma,
                                               dst_y_dma, dst_c_dma,
                                               row_bytes, height, y_stride, c_stride,
                                               is_nv12, bottom_halo_rows,
                                               r0, want,
                                               &sy_dsp, &sc_dsp, &dy_dsp, &dc_dsp);
        if (!rcnt) {
            if (core0_held) {
                xm6_release_core0(b);
            }
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
            return any_dst_written ? Z8_XM6_STILL_FALLBACK_DIRTY : Z8_XM6_STILL_FALLBACK_CLEAN;
        }

        if (!core0_held) {
            if (!xm6_still_acquire_step_core0(b, xm6_mode)) {
                __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
                return any_dst_written ? Z8_XM6_STILL_FALLBACK_DIRTY : Z8_XM6_STILL_FALLBACK_CLEAN;
            }
            core0_held = 1;
        } else if (!xm6_core0_hw_present_ready(b, xm6_mode) ||
                   !xm6_wait_mailbox_idle_bounded(b, 15000U)) {
            xm6_release_core0(b);
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
            return any_dst_written ? Z8_XM6_STILL_FALLBACK_DIRTY : Z8_XM6_STILL_FALLBACK_CLEAN;
        }
        if (b->ext_ws_dsp_va != saved_ext_base_dsp) {
            xm6_release_core0(b);
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_ALLOC_FAIL);
            return any_dst_written ? Z8_XM6_STILL_FALLBACK_DIRTY : Z8_XM6_STILL_FALLBACK_CLEAN;
        }

        Z8Xm6StillSubParam sub;
        memset(&sub, 0, sizeof(sub));
        sub.magic          = Z8_XM6_HDF_STILL_SUBPARAM_MAGIC;
        sub.stage_mask     = Z8_XM6_HDF_STILL_STAGE_3;
        sub.grain_flags    = (uint8_t)(Z8_XM6_HDF_STILL_BUF_SHIFTED |
                                       (fused_grain ? Z8_XM6_HDF_STILL_GRAIN_ENABLE : 0U) |
                                       (in_place ? Z8_XM6_HDF_STILL_IN_PLACE : 0U));
        sub.row_start      = (uint16_t)r0;
        sub.row_count      = (uint16_t)rcnt;
        sub.src_row_origin = (uint16_t)r0;
        sub.dst_row_origin = (uint16_t)r0;
        if (fused_grain) {
            xm6_fill_still_sub_grain(&sub, &gpreset);
        }

        uint32_t still_ext_ws_dsp = saved_ext_base_dsp + Z8_XM6_STILL_EXT_WS_OFFSET;
        uint32_t dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        uint32_t step_us = 0U;
        int hung_dma = 0;
        uint16_t err = xm6_dispatch_still_sub_locked(b, sy_dsp, sc_dsp, dy_dsp, dc_dsp,
                                                     width, height, y_stride, c_stride,
                                                     hdf_level, fmt_code, still_ext_ws_dsp,
                                                     &sub, Z8_XM6_TIMEOUT_STILL_MS,
                                                     &dsp_st, &step_us, &hung_dma);
        if (!hold_core0 || err != Z8_XM6_ERR_OK) {
            xm6_release_core0(b);
            core0_held = 0;
        }
        total_dt_us += step_us;

        if (err != Z8_XM6_ERR_OK) {
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            if (elapsed_us_out) {
                *elapsed_us_out = (total_dt_us > UINT32_MAX) ? UINT32_MAX : (uint32_t)total_dt_us;
            }
            return xm6_map_still_step_err(b, err, dsp_st, hung_dma, any_dst_written);
        }

        any_dst_written = 1;
        r0 += rcnt;
        if (!hold_core0 && r0 < height) {
            xm6_still_yield_if_waiters(b);
        }
    }

    if (core0_held) {
        xm6_release_core0(b);
    }
    __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
    if (fused_grain && gpreset.blur_kernel_size >= 5U) {
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        z8_fpt_inc(&fpt->fused_med_large_ok);
        z8_fpt_touch(fpt);
    }
    if (elapsed_us_out) {
        *elapsed_us_out = (total_dt_us > UINT32_MAX) ? UINT32_MAX : (uint32_t)total_dt_us;
    }
    return Z8_XM6_STILL_OK;
}

int z8_xm6_still_hdf(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                     uint64_t src_y_dma, uint64_t src_c_dma,
                     uint64_t dst_y_dma, uint64_t dst_c_dma,
                     uint32_t width, uint32_t height,
                     uint32_t y_stride, uint32_t c_stride,
                     uint32_t y_span, uint32_t c_span,
                     uint8_t hdf_level, uint32_t fmt_code,
                     uint32_t *elapsed_us_out)
{
    return xm6_still_hdf_exec(b, xm6_mode, src_y_dma, src_c_dma, dst_y_dma, dst_c_dma,
                              width, height, y_stride, c_stride, y_span, c_span,
                              hdf_level, fmt_code, 0, 0U, 0U, 0U, 0U, 0U, 0,
                              elapsed_us_out);
}

int z8_xm6_still_hdf_fused(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                           uint64_t src_y_dma, uint64_t src_c_dma,
                           uint64_t dst_y_dma, uint64_t dst_c_dma,
                           uint32_t width, uint32_t height,
                           uint32_t y_stride, uint32_t c_stride,
                           uint32_t y_span, uint32_t c_span,
                           uint8_t hdf_level, uint32_t fmt_code,
                           uint8_t intensity, uint8_t size,
                           uint8_t blur_mode, uint8_t reduced_res,
                           uint32_t prng_seed, const void *zf_raw_buf,
                           uint32_t *elapsed_us_out)
{
    return xm6_still_hdf_exec(b, xm6_mode, src_y_dma, src_c_dma, dst_y_dma, dst_c_dma,
                              width, height, y_stride, c_stride, y_span, c_span,
                              hdf_level, fmt_code, 1, intensity, size,
                              blur_mode, reduced_res, prng_seed, zf_raw_buf,
                              elapsed_us_out);
}

int z8_xm6_still_grain(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                       uint64_t src_y_dma, uint64_t dst_y_dma,
                       uint32_t width, uint32_t height,
                       uint32_t y_stride, uint32_t y_span,
                       uint8_t intensity, uint8_t size,
                       uint8_t blur_mode, uint8_t reduced_res,
                       uint32_t prng_seed, const void *zf_raw_buf,
                       uint32_t *elapsed_us_out)
{
    if (elapsed_us_out) {
        *elapsed_us_out = 0U;
    }
    if (!b || xm6_mode != Z8_XM6_MODE_AUTO || !zf_raw_buf) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    if (!z8_xm6_core0_hw_ready(b, xm6_mode)) {
        z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    int is_10bit = ((reduced_res & Z8_XM6_ZF_GRAIN_REDUCED_HIF10) != 0U) ? 1 : 0;
    uint32_t row_bytes = is_10bit ? (((width + 2U) / 3U) * 4U) : width;
    if (!width || !height || width > 8256U || height > 8256U || y_stride < row_bytes ||
        (is_10bit && ((y_stride & 63U) != 0U || y_stride > 11008U)) ||
        (uint64_t)y_span < (uint64_t)(height - 1U) * y_stride + row_bytes ||
        intensity == 0U || intensity > Z8_ZF_INTENSITY_MAX ||
        size < Z8_ZF_SIZE_MIN || size > Z8_ZF_SIZE_MAX ||
        !xm6_validate_zfg1_header(zf_raw_buf)) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }

    Z8Xm6GrainIn gtmp;
    memset(&gtmp, 0, sizeof(gtmp));
    z8_xm6_fill_grain_preset(&gtmp, intensity, size, (uint8_t)(reduced_res & 1U), blur_mode, prng_seed, 0U, 0U);
    uint32_t r_tot = xm6_grain_blur_rtot(gtmp.blur_kernel_size);
    int in_place = (xm6_strip_cpu_alias(src_y_dma) == xm6_strip_cpu_alias(dst_y_dma)) ? 1 : 0;

    uint32_t full_sy_dsp = 0U, full_dy_dsp = 0U;
    int full_ok = z8_xm6_core0_arm_to_dsp32(b, src_y_dma, y_span, &full_sy_dsp) &&
                  z8_xm6_core0_arm_to_dsp32(b, dst_y_dma, y_span, &full_dy_dsp);

    uint32_t strip_target = xm6_calc_still_strip_rows(width, height, 0);
    if (!full_ok) {
        uint32_t r0 = 0U;
        while (r0 < height) {
            uint32_t want = (height - r0 < strip_target) ? (height - r0) : strip_target;
            uint32_t rcnt = xm6_cap_grain_strip_for_512m(b, src_y_dma, dst_y_dma,
                                                         row_bytes, height, y_stride, r_tot,
                                                         r0, want, 0, 0);
            if (!rcnt) {
                z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
                return Z8_XM6_STILL_FALLBACK_CLEAN;
            }
            r0 += rcnt;
        }
    }

    int use_single_shot = (full_ok && (uint64_t)width * (uint64_t)height <= UINT64_C(1500000));
    if (use_single_shot) {
        if (!xm6_still_acquire_core0(b, xm6_mode)) {
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }
        uint32_t map0_dsp = 0U, map1_dsp = 0U;
        uint16_t map_err = xm6_prepare_zf_maps_locked(b, zf_raw_buf, &map0_dsp, &map1_dsp);
        if (map_err != Z8_XM6_ERR_OK) {
            xm6_still_release_core0(b);
            z8_xm6_record_fallback(b, map_err);
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }

        uint32_t dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        uint32_t dt_us = 0U;
        int hung_dma = 0;
        uint16_t err = xm6_dispatch_grain_dsp_locked(b, full_sy_dsp, full_dy_dsp,
                                                     width, height, y_stride,
                                                     intensity, size, blur_mode, reduced_res,
                                                     prng_seed, map0_dsp, map1_dsp,
                                                     0U, 0U, 0U, 0U, 0U,
                                                     Z8_XM6_TIMEOUT_STILL_MS,
                                                     &dsp_st, &dt_us, &hung_dma);
        xm6_still_release_core0(b);

        if (elapsed_us_out) {
            *elapsed_us_out = dt_us;
        }
        if (err == Z8_XM6_ERR_OK) {
            return Z8_XM6_STILL_OK;
        }
        return xm6_map_still_step_err(b, err, dsp_st, hung_dma, 0);
    }

    /* Multi-strip interleaved Slot 39 FilmGrain with 66 KiB ping-pong halo */
    __atomic_fetch_add(&b->still_in_flight, 1U, __ATOMIC_ACQ_REL);
    uint64_t total_dt_us = 0ULL;
    uint32_t saved_ext_base_dsp = 0U;
    uint32_t map0_dsp = 0U, map1_dsp = 0U;
    int any_dst_written = 0;
    int hold_core0 = is_10bit;
    int core0_held = 0;

    uint32_t r0 = 0U;
    uint32_t strip_idx = 0U;
    while (r0 < height) {
        uint32_t want = (height - r0 < strip_target) ? (height - r0) : strip_target;
        uint32_t sy_dsp = 0U, dy_dsp = 0U;
        uint32_t rcnt = xm6_cap_grain_strip_for_512m(b, src_y_dma, dst_y_dma,
                                                     row_bytes, height, y_stride, r_tot,
                                                     r0, want, &sy_dsp, &dy_dsp);
        if (!rcnt) {
            if (core0_held) {
                xm6_release_core0(b);
            }
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
            return any_dst_written ? Z8_XM6_STILL_FALLBACK_DIRTY : Z8_XM6_STILL_FALLBACK_CLEAN;
        }

        if (!core0_held) {
            if (!xm6_still_acquire_step_core0(b, xm6_mode)) {
                __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
                return any_dst_written ? Z8_XM6_STILL_FALLBACK_DIRTY : Z8_XM6_STILL_FALLBACK_CLEAN;
            }
            core0_held = 1;
        } else if (!xm6_core0_hw_present_ready(b, xm6_mode) ||
                   !xm6_wait_mailbox_idle_bounded(b, 15000U)) {
            xm6_release_core0(b);
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
            return any_dst_written ? Z8_XM6_STILL_FALLBACK_DIRTY : Z8_XM6_STILL_FALLBACK_CLEAN;
        }
        if (saved_ext_base_dsp == 0U) {
            uint16_t map_err = xm6_prepare_zf_maps_locked(b, zf_raw_buf, &map0_dsp, &map1_dsp);
            if (map_err != Z8_XM6_ERR_OK) {
                xm6_release_core0(b);
                __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
                z8_xm6_record_fallback(b, map_err);
                return Z8_XM6_STILL_FALLBACK_CLEAN;
            }
            saved_ext_base_dsp = b->ext_ws_dsp_va;
        } else if (b->ext_ws_dsp_va != saved_ext_base_dsp) {
            xm6_release_core0(b);
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_ALLOC_FAIL);
            return any_dst_written ? Z8_XM6_STILL_FALLBACK_DIRTY : Z8_XM6_STILL_FALLBACK_CLEAN;
        }

        uint32_t sf = Z8_XM6_ZF_SLICE_ENABLE | Z8_XM6_ZF_SLICE_BUF_SHIFTED;
        uint32_t halo_lo = 0U;
        if (in_place) {
            sf |= Z8_XM6_ZF_SLICE_IN_PLACE;
            if (r_tot > 0U) {
                sf |= Z8_XM6_ZF_SLICE_HALO_EXT;
                if ((strip_idx & 1U) != 0U) {
                    sf |= Z8_XM6_ZF_SLICE_HALO_BANK1;
                }
                halo_lo = saved_ext_base_dsp + Z8_XM6_STILL_HALO_OFFSET;
            }
        }

        uint32_t dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        uint32_t step_us = 0U;
        int hung_dma = 0;
        uint16_t err = xm6_dispatch_grain_dsp_locked(b, sy_dsp, dy_dsp,
                                                     width, height, y_stride,
                                                     intensity, size, blur_mode, reduced_res,
                                                     prng_seed, map0_dsp, map1_dsp,
                                                     sf, r0, rcnt, halo_lo, 0U,
                                                     Z8_XM6_TIMEOUT_STILL_MS,
                                                     &dsp_st, &step_us, &hung_dma);
        if (!hold_core0 || err != Z8_XM6_ERR_OK) {
            xm6_release_core0(b);
            core0_held = 0;
        }
        total_dt_us += step_us;

        if (err != Z8_XM6_ERR_OK) {
            __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
            if (elapsed_us_out) {
                *elapsed_us_out = (total_dt_us > UINT32_MAX) ? UINT32_MAX : (uint32_t)total_dt_us;
            }
            return xm6_map_still_step_err(b, err, dsp_st, hung_dma, any_dst_written);
        }

        any_dst_written = 1;
        r0 += rcnt;
        ++strip_idx;
        if (!hold_core0 && r0 < height) {
            xm6_still_yield_if_waiters(b);
        }
    }

    if (core0_held) {
        xm6_release_core0(b);
    }
    __atomic_fetch_sub(&b->still_in_flight, 1U, __ATOMIC_RELEASE);
    if (elapsed_us_out) {
        *elapsed_us_out = (total_dt_us > UINT32_MAX) ? UINT32_MAX : (uint32_t)total_dt_us;
    }
    return Z8_XM6_STILL_OK;
}

/* ---- Live Mode 2 & Layer 0 Preview NV12 HDF Integration Entry Points ---- */

static __attribute__((noinline))
void xm6_dcache_nv12(const struct z8_xm6_bridge *b,
                     uint8_t *y, uint8_t *c,
                     uint32_t y_span, uint32_t c_span,
                     int ivac)
{
    void (*fn)(const struct z8_xm6_bridge *, void *, uint32_t) =
        ivac ? z8_xm6_dcache_ivac : z8_xm6_dcache_civac;
    if (y && c) {
        fn(b, y, y_span);
        fn(b, c, c_span);
    }
}

static __attribute__((noinline))
int xm6_live_or_preview_hdf_begin_internal(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                                           uint8_t *y_cpu, uint8_t *c_cpu,
                                           uint64_t y_dma, uint64_t c_dma,
                                           uint32_t width, uint32_t height,
                                           uint32_t y_stride, uint32_t c_stride,
                                           uint8_t hdf_level, int is_preview,
                                           const Z8Xm6HdfFusedArgs *fused,
                                           Z8Xm6AsyncPreviewToken *tok_out)
{
    if (tok_out) {
        memset(tok_out, 0, sizeof(*tok_out));
    }
    if (!b || !tok_out || xm6_mode != Z8_XM6_MODE_AUTO) {
        return Z8_XM6_LIVE_FALLBACK;
    }
    /* V71.7-r7: Check hardware presence ONLY before lock (NEVER mailbox_idle before acquiring
     * xm6_busy!), so concurrent Live/Preview callers wait cleanly on xm6_busy instead of
     * immediately failing with ERR_NOT_READY(5) while the peer holds Core 0! */
    if (!xm6_core0_hw_present_ready(b, xm6_mode)) {
        z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
        return Z8_XM6_LIVE_FALLBACK;
    }
    /* Preview uses isolated preview_backoff_until_us; Live uses live_soft_disabled + live_backoff_until_us */
    if (!is_preview && __atomic_load_n(&b->live_soft_disabled, __ATOMIC_ACQUIRE) != 0U) {
        __atomic_fetch_add(&b->fallback_cnt, 1U, __ATOMIC_RELAXED);
        return Z8_XM6_LIVE_FALLBACK;
    }
    uint64_t *backoff_ptr = is_preview ? &b->preview_backoff_until_us : &b->live_backoff_until_us;
    uint64_t backoff_until = __atomic_load_n(backoff_ptr, __ATOMIC_ACQUIRE);
    if (backoff_until != 0U) {
        if (hw_time_us(b) < backoff_until) {
            __atomic_fetch_add(&b->fallback_cnt, 1U, __ATOMIC_RELAXED);
            return Z8_XM6_LIVE_FALLBACK;
        }
        __atomic_store_n(backoff_ptr, 0U, __ATOMIC_RELEASE);
    }
    /* V71.7-r5:
     *   - 1024x{680,682} NV12: Slot 41 LIVE_256_YC (both Live Photo and Layer 0 LCD).
     *   - 1280x{850,852,854,856} NV12: Slot 41 LIVE_EVF_256_YC (Layer 0 EVF preview only;
     *     dcli-verified 0-diff vs ARM z8_hdf_live_nv12_1280). Live Photo stays 1024 only. */
    int is_live_1024 = (width == 1024U && (height == 680U || height == 682U));
    int is_evf_1280  = (is_preview != 0 && width == 1280U &&
                        height >= 850U && height <= 856U && (height & 1U) == 0U);
    uint8_t h_lvl = Z8_HDF_SPEC_LEVEL(hdf_level);
    uint8_t h_sty = Z8_HDF_SPEC_STYLE(hdf_level);
    if (!y_cpu || !c_cpu || (!is_live_1024 && !is_evf_1280) ||
        y_stride < width || c_stride < width ||
        h_lvl < Z8_HDF_WEAK || h_lvl > Z8_HDF_STRONG || h_sty > Z8_HDF_STYLE_MAX) {
        return Z8_XM6_LIVE_FALLBACK;
    }
    uint8_t hdf_mode = is_evf_1280 ? (uint8_t)Z8_XM6_HDF_MODE_LIVE_EVF_256_YC
                                   : (uint8_t)Z8_XM6_HDF_MODE_LIVE_256_YC;

    uint32_t y_span = y_stride * height;
    uint32_t c_span = c_stride * (height >> 1);
    uint64_t y_addr = y_dma ? y_dma : (uint64_t)(uintptr_t)y_cpu;
    uint64_t c_addr = c_dma ? c_dma : (uint64_t)(uintptr_t)c_cpu;

    /* Pre-check & hoist IOMMU translation before acquiring Core 0, ext_ws, or D-Cache clean */
    uint32_t y_dsp = 0U, c_dsp = 0U;
    if (!z8_xm6_core0_arm_to_dsp32(b, y_addr, y_span, &y_dsp) ||
        !z8_xm6_core0_arm_to_dsp32(b, c_addr, c_span, &c_dsp)) {
        z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
        return Z8_XM6_LIVE_FALLBACK;
    }

    /* Live Photo (is_preview==0) waits up to 26 ms during still_in_flight to grab an
     * interleaved slot cleanly; EVF/LCD WYSIWYG preview (is_preview!=0) uses 0 ms non-blocking
     * try-lock during still_in_flight so Still finishes ~340 ms/shot faster with 0 yields
     * (layer0_provider.c skips slow ARM NEON HDF on busy frames so EVF stays 60 fps fluid). */
    if (__atomic_load_n(&b->pool_suspended, __ATOMIC_ACQUIRE) != 0U) {
        return Z8_XM6_LIVE_FALLBACK;
    }
    uint32_t still_busy = __atomic_load_n(&b->still_in_flight, __ATOMIC_ACQUIRE);
    if (is_preview && still_busy != 0U) {
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        z8_fpt_inc(&fpt->wysiwyg_burst_skips);
        z8_fpt_touch(fpt);
        return Z8_XM6_LIVE_FALLBACK;
    }

    /* Hoist pre-submit D-Cache clean+invalidate BEFORE xm6_busy (buffers are caller-private),
     * overlapping 0.2 ms cache flush with any active peer XM6 job and shortening lock hold! */
    xm6_dcache_nv12(b, y_cpu, c_cpu, y_span, c_span, 0);
    if (fused && (fused->fused_flags & Z8_XM6_HDF_FLAG_TEE_LBUF) != 0U &&
        (fused->req_flags & V71R7_XM6_FUSED_REQ_TEE_CLEAN) == 0U) {
        xm6_dcache_nv12(b, fused->tee_y_cpu, fused->tee_c_cpu, y_span, c_span, 0);
    }

    uint32_t wait_ms = (still_busy != 0U)
                           ? (is_preview ? 0U : 26U)
                           : (is_preview ? Z8_XM6_PREVIEW_WAIT_MS : Z8_XM6_LIVE_WAIT_MS);
    if (!xm6_try_acquire_core0_live(b, wait_ms)) {
        if (is_preview && still_busy != 0U) {
            volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
            z8_fpt_inc(&fpt->wysiwyg_burst_skips);
            z8_fpt_touch(fpt);
        } else {
            z8_xm6_record_fallback(b, Z8_XM6_ERR_BUSY);
        }
        return Z8_XM6_LIVE_FALLBACK;
    }
    if (!xm6_core0_hw_present_ready(b, xm6_mode) ||
        !xm6_wait_mailbox_idle_bounded(b, 2000U)) {
        xm6_release_core0(b);
        z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
        return Z8_XM6_LIVE_FALLBACK;
    }

    uint32_t ext_ws_dsp = 0U;
    uint16_t ws_err = xm6_ensure_ext_ws_locked(b, &ext_ws_dsp);
    if (ws_err != Z8_XM6_ERR_OK) {
        xm6_release_core0(b);
        z8_xm6_record_fallback(b, ws_err);
        return Z8_XM6_LIVE_FALLBACK;
    }

    uint32_t in_dsp = 0U, out_dsp = 0U;
    uint16_t prep_err = xm6_prepare_hdf_dsp_locked(b, y_dsp, c_dsp, y_dsp, c_dsp,
                                                   width, height, y_stride, c_stride,
                                                   hdf_level, hdf_mode,
                                                   Z8_XM6_FMT_NV12,
                                                   ext_ws_dsp, Z8_XM6_HDF_EXT_WS_BYTES,
                                                   fused, &in_dsp, &out_dsp);
    if (prep_err != Z8_XM6_ERR_OK) {
        xm6_release_core0(b);
        z8_xm6_record_fallback(b, prep_err);
        return Z8_XM6_LIVE_FALLBACK;
    }

    uint32_t timeout_ms = is_preview ? (is_evf_1280 ? 30U : 25U) : (uint32_t)Z8_XM6_TIMEOUT_LIVE_MS;
    int live_kind = is_preview ? 2 : 1;
    uint64_t t0 = xm6_submit_async_locked(b, Z8_XM6_SLOT_HDF, in_dsp, out_dsp,
                                          timeout_ms, live_kind);

    tok_out->y_cpu      = y_cpu;
    tok_out->c_cpu      = c_cpu;
    tok_out->t0_us      = t0;
    tok_out->y_span     = y_span;
    tok_out->c_span     = c_span;
    tok_out->timeout_ms = timeout_ms;
    tok_out->active     = 1U;
    if (fused && (fused->fused_flags != 0U || fused->req_flags != 0U)) {
        tok_out->fused_magic   = V71R7_XM6_FUSED_REQ_MAGIC;
        tok_out->req_flags     = fused->req_flags;
        tok_out->applied_flags = fused->applied_flags;
        tok_out->live_slot     = fused->live_slot;
        tok_out->tee_y_cpu     = fused->tee_y_cpu;
        tok_out->tee_c_cpu     = fused->tee_c_cpu;
    }
    return Z8_XM6_LIVE_OK;
}

static int xm6_live_or_preview_hdf_finish_internal(struct z8_xm6_bridge *b,
                                                   Z8Xm6AsyncPreviewToken *tok,
                                                   int is_preview)
{
    if (!b || !tok || !tok->active) {
        return Z8_XM6_LIVE_FALLBACK;
    }
    int live_kind = is_preview ? 2 : 1;
    uint32_t dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
    uint32_t dt_us = 0U;
    int hung_dma = 0;
    uint16_t err = xm6_wait_finish_locked(b, Z8_XM6_SLOT_HDF, tok->t0_us, tok->timeout_ms,
                                          live_kind, &dsp_st, &dt_us, &hung_dma);
    xm6_release_core0(b);
    tok->active = 0U;

    int rc;
    int inv_bank = 0;
    int inv_tee = 0;
    if (err == Z8_XM6_ERR_OK) {
        if (is_preview) {
            __atomic_store_n(&b->preview_timeout_streak, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&b->preview_backoff_until_us, 0U, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&b->live_timeout_streak, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&b->live_backoff_until_us, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&b->live_soft_disabled, 0U, __ATOMIC_RELEASE);
        }
        int is_fused = (tok->fused_magic == V71R7_XM6_FUSED_REQ_MAGIC);
        inv_bank = !is_fused || (tok->req_flags & V71R7_XM6_FUSED_REQ_SKIP_IVAC) == 0U;
        inv_tee  = is_fused && (tok->applied_flags & V71R7_XM6_FUSED_OUT_TEE_LBUF) != 0U;
        uint32_t clamped_us = (dt_us > 65535U) ? 65535U : dt_us;
        __atomic_store_n(&b->last_live_us, clamped_us, __ATOMIC_RELAXED);
        __atomic_fetch_add(&b->live_ok, 1U, __ATOMIC_RELAXED);
        rc = Z8_XM6_LIVE_OK;
    } else {
        tok->applied_flags = 0U;
        __atomic_fetch_add(&b->fallback_cnt, 1U, __ATOMIC_RELAXED);
        if (err == Z8_XM6_ERR_IOMMU_OOB || err == Z8_XM6_ERR_ENQUEUE_FAIL ||
            err == Z8_XM6_ERR_ALLOC_FAIL ||
            (err == Z8_XM6_ERR_DSP_ERR && dsp_st == Z8_XM6_DSP_ERR_BAD_PARAM)) {
            return Z8_XM6_LIVE_FALLBACK;
        }
        if (hung_dma != 0) {
            return Z8_XM6_LIVE_HUNG_DMA;
        }
        inv_bank = 1;
        inv_tee  = 1;
        rc = Z8_XM6_LIVE_SKIP_DIRTY;
    }

    if (inv_bank) {
        xm6_dcache_nv12(b, tok->y_cpu, tok->c_cpu, tok->y_span, tok->c_span, 1);
    }
    if (inv_tee) {
        xm6_dcache_nv12(b, tok->tee_y_cpu, tok->tee_c_cpu, tok->y_span, tok->c_span, 1);
    }
    return rc;
}

static int xm6_live_or_preview_hdf_nv12(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                                        uint8_t *y_cpu, uint8_t *c_cpu,
                                        uint64_t y_dma, uint64_t c_dma,
                                        uint32_t width, uint32_t height,
                                        uint32_t y_stride, uint32_t c_stride,
                                        uint8_t hdf_level, int is_preview)
{
    Z8Xm6AsyncPreviewToken tok;
    if (xm6_live_or_preview_hdf_begin_internal(b, xm6_mode, y_cpu, c_cpu, y_dma, c_dma,
                                               width, height, y_stride, c_stride,
                                               hdf_level, is_preview, 0, &tok) != Z8_XM6_LIVE_OK) {
        return Z8_XM6_LIVE_FALLBACK;
    }
    return xm6_live_or_preview_hdf_finish_internal(b, &tok, is_preview);
}

int z8_xm6_live_hdf_nv12(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                         uint8_t *y_cpu, uint8_t *c_cpu,
                         uint64_t y_dma, uint64_t c_dma,
                         uint32_t width, uint32_t height,
                         uint32_t y_stride, uint32_t c_stride,
                         uint8_t hdf_level)
{
    return xm6_live_or_preview_hdf_nv12(b, xm6_mode, y_cpu, c_cpu, y_dma, c_dma,
                                        width, height, y_stride, c_stride, hdf_level, 0);
}

int z8_xm6_preview_hdf_nv12(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                            uint8_t *y_cpu, uint8_t *c_cpu,
                            uint64_t y_dma, uint64_t c_dma,
                            uint32_t width, uint32_t height,
                            uint32_t y_stride, uint32_t c_stride,
                            uint8_t hdf_level)
{
    return xm6_live_or_preview_hdf_nv12(b, xm6_mode, y_cpu, c_cpu, y_dma, c_dma,
                                        width, height, y_stride, c_stride, hdf_level, 1);
}

int z8_xm6_preview_hdf_nv12_begin(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                                  uint8_t *y_cpu, uint8_t *c_cpu,
                                  uint64_t y_dma, uint64_t c_dma,
                                  uint32_t width, uint32_t height,
                                  uint32_t y_stride, uint32_t c_stride,
                                  uint8_t hdf_level,
                                  Z8Xm6AsyncPreviewToken *tok_out)
{
    return xm6_live_or_preview_hdf_begin_internal(b, xm6_mode, y_cpu, c_cpu, y_dma, c_dma,
                                                  width, height, y_stride, c_stride,
                                                  hdf_level, 1, 0, tok_out);
}

int z8_xm6_preview_hdf_nv12_begin_ex(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                                     uint8_t *y_cpu, uint8_t *c_cpu,
                                     uint64_t y_dma, uint64_t c_dma,
                                     uint32_t width, uint32_t height,
                                     uint32_t y_stride, uint32_t c_stride,
                                     uint8_t hdf_level,
                                     uint8_t fused_flags,
                                     uint32_t gtile_dsp,
                                     uint8_t *tee_y_cpu, uint8_t *tee_c_cpu,
                                     uint32_t tee_y_dsp, uint32_t tee_c_dsp,
                                     uint8_t req_flags,
                                     uint8_t applied_flags,
                                     int8_t live_slot,
                                     Z8Xm6AsyncPreviewToken *tok_out)
{
    Z8Xm6HdfFusedArgs fused = {
        .fused_flags   = fused_flags,
        .req_flags     = req_flags,
        .applied_flags = applied_flags,
        .live_slot     = live_slot,
        .gtile_dsp     = gtile_dsp,
        .tee_y_dsp     = tee_y_dsp,
        .tee_c_dsp     = tee_c_dsp,
        .tee_y_cpu     = tee_y_cpu,
        .tee_c_cpu     = tee_c_cpu
    };
    return xm6_live_or_preview_hdf_begin_internal(b, xm6_mode, y_cpu, c_cpu, y_dma, c_dma,
                                                  width, height, y_stride, c_stride,
                                                  hdf_level, 1, &fused, tok_out);
}

int z8_xm6_preview_hdf_nv12_poll_done(struct z8_xm6_bridge *b)
{
    return (b && __atomic_load_n(&b->done_flag, __ATOMIC_ACQUIRE) != 0U) ? 1 : 0;
}

int z8_xm6_preview_hdf_nv12_finish(struct z8_xm6_bridge *b,
                                   Z8Xm6AsyncPreviewToken *tok)
{
    return xm6_live_or_preview_hdf_finish_internal(b, tok, 1);
}

/* ---- Stock Core 0 Opcode 12 (RGBLUT) 1D Separable .cube Dispatcher ---- */

static inline int xm6_spans_overlap(uint64_t a, uint64_t a_bytes,
                                    uint64_t b, uint64_t b_bytes)
{
    return a < b + b_bytes && b < a + a_bytes;
}

uint32_t z8_xm6_rgblut_arena_bytes(uint32_t pitch)
{
    if (pitch == 0U || pitch > Z8_XM6_RGBLUT_MAX_PITCH) {
        return 0U;
    }
    uint32_t work = Z8_XM6_RGBLUT_WORK_BASE + Z8_XM6_RGBLUT_WORK_PER_PITCH * pitch;
    return (Z8_XM6_RGBLUT_CONTROL_BYTES + work + 63U) & ~63U;
}

int z8_xm6_rgblut_nv16(struct z8_xm6_bridge *b, uint8_t xm6_mode,
                       const Z8Xm6RgblutCurves *curves,
                       const uint8_t *src_y_cpu, const uint8_t *src_c_cpu,
                       uint64_t src_y_dma, uint64_t src_c_dma,
                       uint8_t *dst_y_cpu, uint8_t *dst_c_cpu,
                       uint64_t dst_y_dma, uint64_t dst_c_dma,
                       uint32_t width, uint32_t height,
                       uint32_t pitch,
                       uint32_t *elapsed_us_out)
{
    static const int16_t k_front[12] = {
        1024, 0, 1436, 1024, -352, -731, 1024, 1815, 0, 0, 0, 0
    };
    static const int16_t k_back[12] = {
        306, 601, 117, -173, -339, 512, 512, -429, -83, 0, 0, 0
    };

    if (elapsed_us_out) {
        *elapsed_us_out = 0U;
    }
    if (!b || xm6_mode != Z8_XM6_MODE_AUTO || !curves) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    if (!z8_xm6_core0_hw_ready(b, xm6_mode)) {
        z8_xm6_record_fallback(b, Z8_XM6_ERR_NOT_READY);
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    if (curves->source[0] > 2U || curves->source[1] > 2U || curves->source[2] > 2U) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    if (width < 2U || (width & 1U) != 0U || width > Z8_XM6_RGBLUT_MAX_PITCH ||
        height < 8U || (height & 7U) != 0U || height > Z8_XM6_RGBLUT_MAX_HEIGHT ||
        pitch < width || pitch > Z8_XM6_RGBLUT_MAX_PITCH || (pitch & 63U) != 0U) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }

    uint64_t plane_bytes64 = (uint64_t)pitch * (uint64_t)height;
    if (plane_bytes64 == 0U || plane_bytes64 > UINT32_MAX) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    uint32_t plane_bytes = (uint32_t)plane_bytes64;

    uint64_t sy = xm6_strip_cpu_alias(src_y_dma ? src_y_dma : (uint64_t)(uintptr_t)src_y_cpu);
    uint64_t sc = xm6_strip_cpu_alias(src_c_dma ? src_c_dma : (uint64_t)(uintptr_t)src_c_cpu);
    uint64_t dy = xm6_strip_cpu_alias(dst_y_dma ? dst_y_dma : (uint64_t)(uintptr_t)dst_y_cpu);
    uint64_t dc = xm6_strip_cpu_alias(dst_c_dma ? dst_c_dma : (uint64_t)(uintptr_t)dst_c_cpu);
    const uint64_t planes[4] = { sy, sc, dy, dc };

    /* Validate 64B align, single 512 MiB window, Core 0 IOMMU containment & disjointness */
    for (unsigned i = 0U; i < 4U; ++i) {
        uint32_t tmp_dsp = 0U;
        if (!planes[i] || (planes[i] & 63U) != 0U ||
            z8_fs_plat_span_straddles_512m(planes[i], plane_bytes) ||
            !z8_xm6_core0_arm_to_dsp32(b, planes[i], plane_bytes, &tmp_dsp)) {
            z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }
        for (unsigned j = 0U; j < i; ++j) {
            if (xm6_spans_overlap(planes[i], plane_bytes, planes[j], plane_bytes)) {
                return Z8_XM6_STILL_FALLBACK_CLEAN;
            }
        }
    }

    uint32_t work_bytes = Z8_XM6_RGBLUT_WORK_BASE + Z8_XM6_RGBLUT_WORK_PER_PITCH * pitch;
    uint32_t arena_bytes = z8_xm6_rgblut_arena_bytes(pitch);
    if (!arena_bytes) {
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }

    struct z8_nfsp_allocation arena_blk;
    memset(&arena_blk, 0, sizeof(arena_blk));
    if (!hw_alloc_class24_xm6(b, arena_bytes, &arena_blk) ||
        !arena_blk.cpu || !arena_blk.dma || arena_blk.actual < arena_bytes) {
        if (arena_blk.handle || arena_blk.cpu) {
            hw_release_class24(b, &arena_blk);
        }
        z8_xm6_record_fallback(b, Z8_XM6_ERR_ALLOC_FAIL);
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }

    uint64_t arena_dma = xm6_strip_cpu_alias(arena_blk.dma);
    uint32_t tmp_arena_dsp = 0U;
    if ((arena_dma & 63U) != 0U ||
        z8_fs_plat_span_straddles_512m(arena_dma, arena_bytes) ||
        !z8_xm6_core0_arm_to_dsp32(b, arena_dma, arena_bytes, &tmp_arena_dsp)) {
        hw_release_class24(b, &arena_blk);
        z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }
    for (unsigned i = 0U; i < 4U; ++i) {
        if (xm6_spans_overlap(planes[i], plane_bytes, arena_dma, arena_bytes)) {
            hw_release_class24(b, &arena_blk);
            z8_xm6_record_fallback(b, Z8_XM6_ERR_IOMMU_OOB);
            return Z8_XM6_STILL_FALLBACK_CLEAN;
        }
    }

    if (!xm6_still_acquire_core0(b, xm6_mode)) {
        hw_release_class24(b, &arena_blk);
        return Z8_XM6_STILL_FALLBACK_CLEAN;
    }

    uint8_t *arena_cpu = arena_blk.cpu;
    memset(arena_cpu, 0, Z8_XM6_RGBLUT_CONTROL_BYTES);

    Z8Xm6RgblutJob   *job = (Z8Xm6RgblutJob *)(void *)arena_cpu;
    Z8Xm6RgblutParam *in  = (Z8Xm6RgblutParam *)(void *)(arena_cpu + 0x200U);
    Z8Xm6ImageParam  *out = (Z8Xm6ImageParam *)(void *)(arena_cpu + 0xa00U);

    uint64_t expected_in_dma   = arena_dma + 0x200U;
    uint64_t expected_out_dma  = arena_dma + 0xa00U;
    uint64_t expected_work_dma = arena_dma + Z8_XM6_RGBLUT_CONTROL_BYTES;

    Z8Xm6ImageParam expected_src;
    memset(&expected_src, 0, sizeof(expected_src));
    expected_src.plane_addr[0] = sy;
    expected_src.plane_addr[1] = sc;
    expected_src.width         = (int32_t)width;
    expected_src.height        = (int32_t)height;
    expected_src.stride[0]     = (int32_t)pitch;
    expected_src.stride[1]     = (int32_t)pitch;
    expected_src.format        = Z8_XM6_FMT_NV16;

    Z8Xm6ImageParam expected_dst = expected_src;
    expected_dst.plane_addr[0]   = dy;
    expected_dst.plane_addr[1]   = dc;

    in->image      = expected_src;
    in->mode       = 0x40U;
    in->work       = expected_work_dma;
    in->work_bytes = work_bytes;
    for (unsigned c = 0U; c < 3U; ++c) {
        memcpy(in->front + c * 3U, k_front + (unsigned)curves->source[c] * 3U,
               3U * sizeof(int16_t));
    }
    in->front[9] = 0;
    in->front[10] = 0;
    in->front[11] = 0;
    memcpy(in->back, k_back, sizeof(k_back));
    memcpy(in->curve, curves->values, sizeof(in->curve));

    *out = expected_dst;

    memset(job, 0, sizeof(*job));
    job->opcode  = Z8_XM6_SLOT_RGBLUT;
    job->in_ptr  = expected_in_dma;
    job->out_ptr = expected_out_dma;
    job->lane    = 1U;
    job->status  = Z8_XM6_RGBLUT_STATUS_INIT;

    /* Pre-submit D-cache maintenance on control block & planes */
    z8_xm6_dcache_civac(b, arena_cpu, Z8_XM6_RGBLUT_CONTROL_BYTES);
    if (src_y_cpu) {
        z8_xm6_dcache_civac(b, (void *)(uintptr_t)src_y_cpu, plane_bytes);
    }
    if (src_c_cpu) {
        z8_xm6_dcache_civac(b, (void *)(uintptr_t)src_c_cpu, plane_bytes);
    }
    if (dst_y_cpu) {
        z8_xm6_dcache_civac(b, dst_y_cpu, plane_bytes);
    }
    if (dst_c_cpu) {
        z8_xm6_dcache_civac(b, dst_c_cpu, plane_bytes);
    }

    xm6_flight_log(Z8_XM6_FLIGHT_SUBMIT, Z8_XM6_SLOT_RGBLUT,
                   (uint32_t)(arena_dma >> 12), width, height);
    uint64_t t0 = hw_time_us(b);
    uint32_t accepted = hw_sync_submit(b, job, arena_dma, Z8_XM6_RGBLUT_LOCK_MS);
    uint64_t t1 = hw_time_us(b);
    uint32_t dt = (t1 >= t0) ? (uint32_t)((t1 - t0) > UINT32_MAX ? UINT32_MAX : (t1 - t0)) : 0U;
    if (elapsed_us_out) {
        *elapsed_us_out = dt;
    }

    /* Post-submit D-cache invalidate on control block & destination planes */
    z8_xm6_dcache_civac(b, arena_cpu, Z8_XM6_RGBLUT_CONTROL_BYTES);
    if (dst_y_cpu) {
        z8_xm6_dcache_civac(b, dst_y_cpu, plane_bytes);
    }
    if (dst_c_cpu) {
        z8_xm6_dcache_civac(b, dst_c_cpu, plane_bytes);
    }

    uint32_t result = job->status;
    __atomic_store_n(&b->last_dsp_status, result, __ATOMIC_RELEASE);

    /* Wait bounded <= 2 ms for DspFramework post-callback mailbox cleanup (0x40c90fcc) */
    int mbox_idle = xm6_wait_mailbox_idle_bounded(b, 2000U);
    int uncertain = !(accepted & 1U) ||
                    result == Z8_XM6_RGBLUT_STATUS_INIT ||
                    !mbox_idle ||
                    job->opcode != Z8_XM6_SLOT_RGBLUT ||
                    job->in_ptr != expected_in_dma ||
                    job->out_ptr != expected_out_dma ||
                    job->lane != 1U ||
                    in->mode != 0x40U ||
                    in->work != expected_work_dma ||
                    in->work_bytes != work_bytes ||
                    memcmp(&in->image, &expected_src, sizeof(expected_src)) != 0 ||
                    memcmp(out, &expected_dst, sizeof(expected_dst)) != 0;

    xm6_still_release_core0(b);

    if (uncertain) {
        __atomic_store_n(&b->breaker_tripped, 1U, __ATOMIC_RELEASE);
        if (!mbox_idle) {
            __atomic_store_n(&b->still_hung_dma, 1U, __ATOMIC_RELEASE);
        }
        uint16_t err = (result == Z8_XM6_RGBLUT_STATUS_INIT || !mbox_idle)
                           ? Z8_XM6_ERR_TIMEOUT
                           : Z8_XM6_ERR_DSP_ERR;
        xm6_set_last_err(b, err);
        __atomic_fetch_add(&b->fallback_cnt, 1U, __ATOMIC_RELAXED);
        xm6_flight_log(Z8_XM6_FLIGHT_TIMEOUT, Z8_XM6_SLOT_RGBLUT, accepted, result, (uint32_t)mbox_idle);
#ifdef FILMSIM_HOST_TEST
        hw_release_class24(b, &arena_blk);
#else
        /* On bare metal, only free arena if DSP mailbox is proven idle. */
        if (mbox_idle) {
            hw_release_class24(b, &arena_blk);
        }
#endif
        return Z8_XM6_STILL_FALLBACK_DIRTY;
    }

    hw_release_class24(b, &arena_blk);
    if (result == Z8_XM6_DSP_OK) {
        return Z8_XM6_STILL_OK;
    }
    z8_xm6_record_fallback(b, Z8_XM6_ERR_ENQUEUE_FAIL);
    return Z8_XM6_STILL_FALLBACK_CLEAN;
}

/* ---- Telemetry & Control ---- */

void z8_xm6_record_still_ok(struct z8_xm6_bridge *b, uint64_t total_us)
{
    if (!b) {
        return;
    }
    uint64_t ms = (total_us + 500U) / 1000U;
    uint32_t clamped_ms = (ms > 65535U) ? 65535U : (uint32_t)ms;
    __atomic_store_n(&b->last_still_ms, clamped_ms, __ATOMIC_RELAXED);
    __atomic_fetch_add(&b->still_ok, 1U, __ATOMIC_RELAXED);
}

void z8_xm6_record_fallback(struct z8_xm6_bridge *b, uint16_t err_code)
{
    if (!b) {
        return;
    }
    xm6_set_last_err(b, err_code);
    __atomic_fetch_add(&b->fallback_cnt, 1U, __ATOMIC_RELAXED);
}

void z8_xm6_fill_status(const struct z8_xm6_bridge *b, uint8_t xm6_mode, Z8FilmSimStatus *st)
{
    if (!st) {
        return;
    }
    uint32_t hw_state = 0U;
    uint8_t loader_fault = 0U;
    uint8_t fw_loaded = 0U;
    z8_xm6_read_hw_raw(b, &hw_state, &loader_fault, &fw_loaded);

    uint8_t packed_hw = (uint8_t)(hw_state & Z8_XM6_HW_STATE_MASK);
    if (loader_fault != 0U) {
        packed_hw |= (uint8_t)Z8_XM6_HW_LOADER_FAULT_BIT;
    }
    st->xm6_hw_state = packed_hw;

    uint8_t rflags = 0U;
    if (xm6_mode == Z8_XM6_MODE_AUTO) {
        rflags |= (uint8_t)Z8_XM6_FLAG_AUTO_ENABLED;
    }
    if (loader_fault == 0U && fw_loaded != 0U && hw_state == 2U &&
        z8_xm6_core0_mailbox_idle(b)) {
        rflags |= (uint8_t)Z8_XM6_FLAG_HW_READY;
    }
    if (b) {
        if (__atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE) != 0U) {
            rflags |= (uint8_t)Z8_XM6_FLAG_BREAKER_TRIPPED;
        }
        if (__atomic_load_n(&b->diag_ran, __ATOMIC_ACQUIRE) != 0U) {
            rflags |= (uint8_t)Z8_XM6_FLAG_DIAG_RAN;
        }
        if (__atomic_load_n(&b->diag_passed, __ATOMIC_ACQUIRE) != 0U) {
            rflags |= (uint8_t)Z8_XM6_FLAG_DIAG_PASSED;
        }
        st->xm6_last_err      = (uint16_t)__atomic_load_n(&b->last_err, __ATOMIC_ACQUIRE);
        st->xm6_last_still_ms = (uint16_t)__atomic_load_n(&b->last_still_ms, __ATOMIC_RELAXED);
        st->xm6_still_ok      = __atomic_load_n(&b->still_ok, __ATOMIC_RELAXED);
        st->xm6_live_ok       = __atomic_load_n(&b->live_ok, __ATOMIC_RELAXED);
        st->xm6_fallback_cnt  = __atomic_load_n(&b->fallback_cnt, __ATOMIC_RELAXED);
        st->xm6_last_live_us  = (uint16_t)__atomic_load_n(&b->last_live_us, __ATOMIC_RELAXED);
    } else {
        st->xm6_last_err      = Z8_XM6_ERR_OK;
        st->xm6_last_still_ms = 0U;
        st->xm6_still_ok      = 0U;
        st->xm6_live_ok       = 0U;
        st->xm6_fallback_cnt  = 0U;
        st->xm6_last_live_us  = 0U;
    }
    st->xm6_runtime_flags = rflags;
    st->xm6_reserved      = 0U;
}

void z8_xm6_clear_live_soft_backoff(struct z8_xm6_bridge *b)
{
    if (!b) {
        return;
    }
    __atomic_store_n(&b->live_soft_disabled, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->live_timeout_streak, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->live_backoff_until_us, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->live_flight_logged, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->preview_timeout_streak, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->preview_backoff_until_us, 0U, __ATOMIC_RELEASE);
}

void z8_xm6_set_pool_suspended(struct z8_xm6_bridge *b, uint32_t suspended)
{
    if (!b) {
        return;
    }
    __atomic_store_n(&b->pool_suspended, suspended ? 1U : 0U, __ATOMIC_RELEASE);
}

void z8_xm6_reset_breaker(struct z8_xm6_bridge *b)
{
    if (!b) {
        return;
    }
    /* Always clear soft Live backoff state */
    z8_xm6_clear_live_soft_backoff(b);
    /* Refuse to clear hard breaker_tripped while a DSP request is still in flight
     * or Core 0 hardware / mailbox is not healthy & idle! */
    if (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) != 0U ||
        !z8_xm6_core0_hw_only_ready(b)) {
        return;
    }
    __atomic_store_n(&b->still_hung_dma, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->breaker_tripped, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&b->last_err, Z8_XM6_ERR_OK, __ATOMIC_RELEASE);
}

/* ---- On-Camera 0-Diff Off-Screen Self-Test (Z8_FS_OP_XM6_DIAG, op 10) ---- */

static void diag_fill_pattern(uint8_t *y, uint8_t *c, uint32_t w, uint32_t h, int is_nv12)
{
    /* Deterministic rich scene: bright highlight blocks (240..255), midtone gradients,
     * shadow blocks (10..30), and crisp chroma edges to exercise every Grain & HDF path. */
    for (uint32_t r = 0U; r < h; ++r) {
        uint8_t *yr = y + (size_t)r * w;
        for (uint32_t x = 0U; x < w; ++x) {
            uint32_t v;
            if ((x >= w / 8U && x < w / 4U && r >= h / 8U && r < h / 4U) ||
                (x >= (w * 5U) / 8U && x < (w * 6U) / 8U && r >= h / 3U && r < h / 2U)) {
                v = 242U + ((x + r) & 13U);
                if (v > 255U) {
                    v = 255U;
                }
            } else if (x < w / 3U && r >= (h * 2U) / 3U) {
                v = 12U + ((x ^ r) & 15U);
            } else {
                v = ((x * 3U + r * 5U) ^ ((x >> 2) * 17U)) & 255U;
            }
            yr[x] = (uint8_t)v;
        }
    }
    if (c) {
        uint32_t ch = is_nv12 ? (h >> 1) : h;
        for (uint32_t r = 0U; r < ch; ++r) {
            uint8_t *cr = c + (size_t)r * w;
            for (uint32_t x = 0U; x < w; x += 2U) {
                uint8_t cb = (uint8_t)(80U + (((x * 3U + r * 7U) + ((x & 32U) ? 64U : 0U)) & 95U));
                uint8_t cv = (uint8_t)(88U + (((x * 5U + r * 3U) + ((r & 16U) ? 48U : 0U)) & 95U));
                cr[x] = cb;
                cr[x + 1U] = cv;
            }
        }
    }
}

static void diag_fill_syn_grain_maps(int16_t *map0, int16_t *map1)
{
    uint32_t s = UINT32_C(0x5a38f117);
    uint32_t n = Z8_XM6_ZF_MAP_DIM * Z8_XM6_ZF_MAP_DIM;
    for (uint32_t i = 0U; i < n; ++i) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        int32_t v0 = (int32_t)(s & 1023U) - 512;
        int32_t v1 = (int32_t)((s >> 10) & 1023U) - 512;
        map0[i] = (int16_t)v0;
        map1[i] = (int16_t)v1;
    }
}

static uint32_t diag_count_diff(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint32_t diff = 0U;
    for (size_t i = 0U; i < n; ++i) {
        if (a[i] != b[i]) {
            ++diff;
        }
    }
    return diff;
}

#if !defined(FILMSIM_HOST_TEST) && !defined(Z8_XM6_HOST_TEST) && !defined(V71R7_HOST_TEST) && defined(__aarch64__)
__attribute__((section(".v71r7_lut_menu.cold")))
#endif
void z8_xm6_run_diag_ex(struct z8_xm6_bridge *b,
                        const void *zf_raw_buf,
                        uint32_t zf_raw_loaded,
                        uint32_t caller_skip_reason,
                        Z8Xm6DiagResult *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->magic   = Z8_XM6_DIAG_MAGIC;
    out->version = (uint16_t)Z8_XM6_DIAG_VERSION;
    out->bytes   = (uint16_t)Z8_XM6_DIAG_BYTES;

    uint32_t hw_state = 0U;
    uint8_t loader_fault = 0U;
    uint8_t fw_loaded = 0U;
    z8_xm6_read_hw_raw(b, &hw_state, &loader_fault, &fw_loaded);

    out->hw_state        = (uint8_t)(hw_state & 0xFFU);
    out->loader_fault    = loader_fault;
    out->fw_loaded       = fw_loaded;
    out->breaker_tripped = (b && __atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE)) ? 1U : 0U;

    /* Auto-clear soft Live backoff on every DIAG run */
    if (b) {
        z8_xm6_clear_live_soft_backoff(b);
    }

    /* Safe immediate return when hardware is absent (e.g. QEMU): keep dsp_status_last == 0 */
    if (loader_fault != 0U || fw_loaded == 0U || hw_state != 2U) {
        return;
    }

    /* Explicit skip reason codes (0xF1..0xF7) when HW is present (hw_state==2, !loader_fault) */
    if (caller_skip_reason != 0U) {
        out->dsp_status_last = caller_skip_reason;
        return;
    }
    if (!b) {
        out->dsp_status_last = Z8_XM6_DIAG_SKIP_NO_CTX;
        return;
    }
    if (out->breaker_tripped != 0U) {
        return;
    }
    if (__atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) != 0U) {
        out->dsp_status_last = Z8_XM6_DIAG_SKIP_REQ_IN_FLIGHT;
        return;
    }
    if (!z8_xm6_core0_mailbox_idle(b)) {
        out->dsp_status_last = Z8_XM6_DIAG_SKIP_MAILBOX_BUSY;
        return;
    }

    struct z8_nfsp_allocation blk;
    memset(&blk, 0, sizeof(blk));
    if (!hw_alloc_class24_xm6(b, XM6_DIAG_TOTAL_BYTES, &blk) ||
        !blk.cpu || !blk.dma || blk.actual < XM6_DIAG_TOTAL_BYTES) {
        if (blk.handle || blk.cpu) {
            hw_release_class24(b, &blk);
        }
        xm6_set_last_err(b, Z8_XM6_ERR_ALLOC_FAIL);
        out->dsp_status_last = Z8_XM6_DIAG_SKIP_ALLOC_FAIL;
        return;
    }

    if (!xm6_try_acquire_core0(b, 100U)) {
        hw_release_class24(b, &blk);
        xm6_set_last_err(b, Z8_XM6_ERR_BUSY);
        out->dsp_status_last = Z8_XM6_DIAG_SKIP_CORE0_BUSY;
        return;
    }

    uint8_t *src_cpu = blk.cpu + XM6_DIAG_SRC_OFF;
    uint8_t *xm6_cpu = blk.cpu + XM6_DIAG_XM6_OFF;
    uint8_t *arm_cpu = blk.cpu + XM6_DIAG_ARM_OFF;
    uint8_t *ws_cpu  = blk.cpu + XM6_DIAG_WS_OFF;
    uint64_t src_dma = blk.dma + XM6_DIAG_SRC_OFF;
    uint64_t xm6_dma = blk.dma + XM6_DIAG_XM6_OFF;

    /* Dedicated 64B-aligned 512 KiB Slot 41 external grid workspace inside diag block
     * (NEVER pass ext_work_addr = 0!) */
    uint64_t ext_raw_dma     = blk.dma + XM6_DIAG_HDF_EXT_WS_OFF;
    uint64_t ext_aligned_dma = (ext_raw_dma + 63U) & ~UINT64_C(63);
    uint64_t ext_delta       = ext_aligned_dma - ext_raw_dma;
    uint8_t *ext_aligned_cpu = blk.cpu + XM6_DIAG_HDF_EXT_WS_OFF + (size_t)ext_delta;
    z8_xm6_dcache_civac(b, ext_aligned_cpu, XM6_DIAG_HDF_EXT_WS_BYTES);
    uint32_t diag_ext_ws_dsp = 0U;
    (void)z8_xm6_core0_arm_to_dsp32(b, ext_aligned_dma, XM6_DIAG_HDF_EXT_WS_BYTES, &diag_ext_ws_dsp);

    /* Resolve grain maps: use real ZF_GRAIN.BIN if loaded, else deterministic synthetic maps */
    const int16_t *map0_cpu = 0;
    const int16_t *map1_cpu = 0;
    uint64_t map0_va = 0U;
    uint64_t map1_va = 0U;
    if (zf_raw_loaded && zf_raw_buf) {
        const uint8_t *raw = (const uint8_t *)zf_raw_buf;
        map0_cpu = (const int16_t *)(const void *)(raw + Z8_XM6_ZFG1_HEADER_BYTES);
        map1_cpu = (const int16_t *)(const void *)(raw + Z8_XM6_ZFG1_HEADER_BYTES + Z8_XM6_ZFG1_MAP_BYTES);
        uint32_t tmp_dsp0 = 0U, tmp_dsp1 = 0U;
        if (z8_xm6_core0_arm_to_dsp32(b, (uint64_t)(uintptr_t)map0_cpu, Z8_XM6_ZFG1_MAP_BYTES, &tmp_dsp0) &&
            z8_xm6_core0_arm_to_dsp32(b, (uint64_t)(uintptr_t)map1_cpu, Z8_XM6_ZFG1_MAP_BYTES, &tmp_dsp1)) {
            map0_va = (uint64_t)(uintptr_t)map0_cpu;
            map1_va = (uint64_t)(uintptr_t)map1_cpu;
        } else {
            /* Mirror into Class 0x24 diag synmap slot so DIAG is immune to kernel-heap OOB */
            uint8_t *dm0 = blk.cpu + XM6_DIAG_SYNMAP_OFF;
            uint8_t *dm1 = dm0 + Z8_XM6_ZF_MAPS_MIRROR_MAP1_OFF;
            memcpy(dm0, map0_cpu, Z8_XM6_ZFG1_MAP_BYTES);
            memset(dm0 + Z8_XM6_ZFG1_MAP_BYTES, 0, 16U);
            memcpy(dm1, map1_cpu, Z8_XM6_ZFG1_MAP_BYTES);
            memset(dm1 + Z8_XM6_ZFG1_MAP_BYTES, 0, 16U);
            z8_xm6_dcache_civac(b, dm0, XM6_DIAG_SYNMAP_BYTES);
            map0_va = blk.dma + XM6_DIAG_SYNMAP_OFF;
            map1_va = blk.dma + XM6_DIAG_SYNMAP_OFF + Z8_XM6_ZF_MAPS_MIRROR_MAP1_OFF;
        }
    } else {
        int16_t *sm0 = (int16_t *)(void *)(blk.cpu + XM6_DIAG_SYNMAP_OFF);
        int16_t *sm1 = sm0 + (Z8_XM6_ZF_MAP_DIM * Z8_XM6_ZF_MAP_DIM);
        diag_fill_syn_grain_maps(sm0, sm1);
        z8_xm6_dcache_civac(b, blk.cpu + XM6_DIAG_SYNMAP_OFF, XM6_DIAG_SYNMAP_BYTES);
        map0_cpu = sm0;
        map1_cpu = sm1;
        map0_va = blk.dma + XM6_DIAG_SYNMAP_OFF;
        map1_va = blk.dma + XM6_DIAG_SYNMAP_OFF + Z8_XM6_ZFG1_MAP_BYTES;
    }

    uint32_t dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
    uint32_t dt_us = 0U;
    uint16_t err = Z8_XM6_ERR_OK;
    int any_hung_dma = 0;

    /* ---- Test 0: Slot 39 FilmGrain EXACT (128x128 NV16 Y, out != in) ---- */
    {
        uint32_t y_bytes = XM6_DIAG_STILL_W * XM6_DIAG_STILL_H;
        uint32_t seed = UINT32_C(0x5a380001);
        int hung_dma = 0;
        dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        dt_us = 0U;
        diag_fill_pattern(src_cpu, 0, XM6_DIAG_STILL_W, XM6_DIAG_STILL_H, 0);
        memcpy(arm_cpu, src_cpu, y_bytes);
        memset(xm6_cpu, 0xA5, y_bytes);
        z8_xm6_dcache_civac(b, src_cpu, y_bytes);
        z8_xm6_dcache_civac(b, xm6_cpu, y_bytes);

        out->ran_mask |= (uint16_t)Z8_XM6_DIAG_GRAIN_EXACT;
        err = xm6_dispatch_grain_locked(b, src_dma, xm6_dma,
                                        XM6_DIAG_STILL_W, XM6_DIAG_STILL_H,
                                        XM6_DIAG_STILL_W, y_bytes,
                                        3U, 2U, Z8_ZF_BLUR_EXACT, 0U, seed,
                                        map0_va, map1_va, Z8_XM6_TIMEOUT_DIAG_MS,
                                        &dsp_st, &dt_us, &hung_dma);
        out->us_grain_exact = dt_us;
        out->dsp_status_last = dsp_st;
        any_hung_dma |= hung_dma;
        if (!hung_dma) {
            z8_xm6_dcache_civac(b, xm6_cpu, y_bytes);
        }

        int arc = z8_fs_stage_grain_run_raw_maps(3U, 2U, Z8_ZF_BLUR_EXACT, 1U,
                                                 map0_cpu, map1_cpu, seed,
                                                 arm_cpu, XM6_DIAG_STILL_W,
                                                 XM6_DIAG_STILL_W, XM6_DIAG_STILL_H,
                                                 ws_cpu, XM6_DIAG_WS_BYTES);
        uint32_t diff = (err == Z8_XM6_ERR_OK && arc == Z8_FS_INT_OK)
                            ? diag_count_diff(xm6_cpu, arm_cpu, y_bytes)
                            : UINT32_C(0xffffffff);
        out->diff_grain_exact = diff;
        if (err == Z8_XM6_ERR_OK && arc == Z8_FS_INT_OK && diff == 0U) {
            out->passed_mask |= (uint16_t)Z8_XM6_DIAG_GRAIN_EXACT;
        }
    }

    /* ---- Test 1: Slot 39 FilmGrain SHARP (128x128 NV16 Y, out != in) ---- */
    if (__atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE) == 0U) {
        uint32_t y_bytes = XM6_DIAG_STILL_W * XM6_DIAG_STILL_H;
        uint32_t seed = UINT32_C(0x5a380002);
        int hung_dma = 0;
        dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        dt_us = 0U;
        diag_fill_pattern(src_cpu, 0, XM6_DIAG_STILL_W, XM6_DIAG_STILL_H, 0);
        memcpy(arm_cpu, src_cpu, y_bytes);
        memset(xm6_cpu, 0xA5, y_bytes);
        z8_xm6_dcache_civac(b, src_cpu, y_bytes);
        z8_xm6_dcache_civac(b, xm6_cpu, y_bytes);

        out->ran_mask |= (uint16_t)Z8_XM6_DIAG_GRAIN_SHARP;
        err = xm6_dispatch_grain_locked(b, src_dma, xm6_dma,
                                        XM6_DIAG_STILL_W, XM6_DIAG_STILL_H,
                                        XM6_DIAG_STILL_W, y_bytes,
                                        4U, 3U, Z8_ZF_BLUR_SHARP, 0U, seed,
                                        map0_va, map1_va, Z8_XM6_TIMEOUT_DIAG_MS,
                                        &dsp_st, &dt_us, &hung_dma);
        out->us_grain_sharp = dt_us;
        out->dsp_status_last = dsp_st;
        any_hung_dma |= hung_dma;
        if (!hung_dma) {
            z8_xm6_dcache_civac(b, xm6_cpu, y_bytes);
        }

        int arc = z8_fs_stage_grain_run_raw_maps(4U, 3U, Z8_ZF_BLUR_SHARP, 1U,
                                                 map0_cpu, map1_cpu, seed,
                                                 arm_cpu, XM6_DIAG_STILL_W,
                                                 XM6_DIAG_STILL_W, XM6_DIAG_STILL_H,
                                                 ws_cpu, XM6_DIAG_WS_BYTES);
        uint32_t diff = (err == Z8_XM6_ERR_OK && arc == Z8_FS_INT_OK)
                            ? diag_count_diff(xm6_cpu, arm_cpu, y_bytes)
                            : UINT32_C(0xffffffff);
        out->diff_grain_sharp = diff;
        if (err == Z8_XM6_ERR_OK && arc == Z8_FS_INT_OK && diff == 0U) {
            out->passed_mask |= (uint16_t)Z8_XM6_DIAG_GRAIN_SHARP;
        }
    }

    /* ---- Test 2: Slot 41 HDF STILL_GENERAL (128x128 NV16 Y+CbCr, out != in) ---- */
    if (__atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE) == 0U) {
        uint32_t y_bytes = XM6_DIAG_STILL_W * XM6_DIAG_STILL_H;
        uint32_t c_bytes = y_bytes;
        int hung_dma = 0;
        dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        dt_us = 0U;
        uint8_t *src_c = src_cpu + y_bytes;
        uint8_t *xm6_c = xm6_cpu + y_bytes;
        uint8_t *arm_c = arm_cpu + y_bytes;

        diag_fill_pattern(src_cpu, src_c, XM6_DIAG_STILL_W, XM6_DIAG_STILL_H, 0);
        memcpy(arm_cpu, src_cpu, y_bytes + c_bytes);
        memset(xm6_cpu, 0xA5, y_bytes + c_bytes);
        z8_xm6_dcache_civac(b, src_cpu, y_bytes + c_bytes);
        z8_xm6_dcache_civac(b, xm6_cpu, y_bytes + c_bytes);

        out->ran_mask |= (uint16_t)Z8_XM6_DIAG_HDF_STILL;
        err = xm6_dispatch_hdf_locked(b, src_dma, src_dma + y_bytes,
                                      xm6_dma, xm6_dma + y_bytes,
                                      XM6_DIAG_STILL_W, XM6_DIAG_STILL_H,
                                      XM6_DIAG_STILL_W, XM6_DIAG_STILL_W,
                                      y_bytes, c_bytes,
                                      Z8_HDF_MEDIUM, Z8_XM6_HDF_MODE_STILL_GENERAL,
                                      Z8_XM6_FMT_NV16,
                                      diag_ext_ws_dsp, XM6_DIAG_HDF_EXT_WS_BYTES,
                                      Z8_XM6_TIMEOUT_DIAG_MS, 0,
                                      &dsp_st, &dt_us, &hung_dma);
        out->us_hdf_still = dt_us;
        out->dsp_status_last = dsp_st;
        any_hung_dma |= hung_dma;
        if (!hung_dma) {
            z8_xm6_dcache_civac(b, xm6_cpu, y_bytes + c_bytes);
        }

        z8_fs_stage_plane pl;
        memset(&pl, 0, sizeof(pl));
        pl.y = arm_cpu;
        pl.c = arm_c;
        pl.y_bytes = y_bytes;
        pl.c_bytes = c_bytes;
        pl.width = XM6_DIAG_STILL_W;
        pl.height = XM6_DIAG_STILL_H;
        pl.y_stride = XM6_DIAG_STILL_W;
        pl.c_stride = XM6_DIAG_STILL_W;
        pl.format = Z8_FS_INT_FMT_NV16;
        pl.is_full_res = 1U;
        int arc = z8_fs_stage_hdf_run(Z8_HDF_MEDIUM, UINT64_C(1), 1U, 0U, &pl,
                                      ws_cpu, XM6_DIAG_WS_BYTES, 0, 0);

        uint32_t diff = (err == Z8_XM6_ERR_OK && arc == Z8_FS_INT_OK)
                            ? (diag_count_diff(xm6_cpu, arm_cpu, y_bytes) +
                               diag_count_diff(xm6_c, arm_c, c_bytes))
                            : UINT32_C(0xffffffff);
        out->diff_hdf_still = diff;
        if (err == Z8_XM6_ERR_OK && arc == Z8_FS_INT_OK && diff == 0U) {
            out->passed_mask |= (uint16_t)Z8_XM6_DIAG_HDF_STILL;
        }
    }

    /* ---- Test 3: Slot 41 HDF LIVE_256_YC (1024x680 NV12 Y+CbCr, out != in) ---- */
    if (__atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE) == 0U) {
        uint32_t y_bytes = XM6_DIAG_LIVE_Y_BYTES;
        uint32_t c_bytes = XM6_DIAG_LIVE_C_BYTES;
        int hung_dma = 0;
        dsp_st = Z8_XM6_DSP_STATUS_SENTINEL;
        dt_us = 0U;
        uint8_t *src_c = src_cpu + y_bytes;
        uint8_t *xm6_c = xm6_cpu + y_bytes;
        uint8_t *arm_c = arm_cpu + y_bytes;

        diag_fill_pattern(src_cpu, src_c, XM6_DIAG_LIVE_W, XM6_DIAG_LIVE_H, 1);
        memcpy(arm_cpu, src_cpu, y_bytes + c_bytes);
        memset(xm6_cpu, 0xA5, y_bytes + c_bytes);
        z8_xm6_dcache_civac(b, src_cpu, y_bytes + c_bytes);
        z8_xm6_dcache_civac(b, xm6_cpu, y_bytes + c_bytes);

        out->ran_mask |= (uint16_t)Z8_XM6_DIAG_HDF_LIVE;
        err = xm6_dispatch_hdf_locked(b, src_dma, src_dma + y_bytes,
                                      xm6_dma, xm6_dma + y_bytes,
                                      XM6_DIAG_LIVE_W, XM6_DIAG_LIVE_H,
                                      XM6_DIAG_LIVE_W, XM6_DIAG_LIVE_W,
                                      y_bytes, c_bytes,
                                      Z8_HDF_MEDIUM, Z8_XM6_HDF_MODE_LIVE_256_YC,
                                      Z8_XM6_FMT_NV12,
                                      diag_ext_ws_dsp, XM6_DIAG_HDF_EXT_WS_BYTES,
                                      Z8_XM6_TIMEOUT_DIAG_MS, 0,
                                      &dsp_st, &dt_us, &hung_dma);
        out->us_hdf_live = dt_us;
        out->dsp_status_last = dsp_st;
        any_hung_dma |= hung_dma;
        if (!hung_dma) {
            z8_xm6_dcache_civac(b, xm6_cpu, y_bytes + c_bytes);
        }

        z8_fs_stage_plane pl;
        memset(&pl, 0, sizeof(pl));
        pl.y = arm_cpu;
        pl.c = arm_c;
        pl.y_bytes = y_bytes;
        pl.c_bytes = c_bytes;
        pl.width = XM6_DIAG_LIVE_W;
        pl.height = XM6_DIAG_LIVE_H;
        pl.y_stride = XM6_DIAG_LIVE_W;
        pl.c_stride = XM6_DIAG_LIVE_W;
        pl.format = Z8_FS_INT_FMT_NV12;
        pl.is_full_res = 0U;
        int arc = z8_fs_stage_hdf_run(Z8_HDF_MEDIUM, UINT64_C(1), 1U, 0U, &pl,
                                      ws_cpu, XM6_DIAG_WS_BYTES, 0, 0);

        uint32_t diff = (err == Z8_XM6_ERR_OK && arc == Z8_FS_INT_OK)
                            ? (diag_count_diff(xm6_cpu, arm_cpu, y_bytes) +
                               diag_count_diff(xm6_c, arm_c, c_bytes))
                            : UINT32_C(0xffffffff);
        out->diff_hdf_live = diff;
        if (err == Z8_XM6_ERR_OK && arc == Z8_FS_INT_OK && diff == 0U) {
            out->passed_mask |= (uint16_t)Z8_XM6_DIAG_HDF_LIVE;
        }
    }

    xm6_release_core0(b);
#ifdef FILMSIM_HOST_TEST
    (void)any_hung_dma;
    hw_release_class24(b, &blk);
#else
    /* Close Diag Class 0x24 UAF: only release blk on bare metal when no DSP job is in flight
     * and Core 0 is either powered down or proven mailbox-idle. */
    uint32_t post_hw_state = 0U;
    uint8_t post_lf = 0U, post_fl = 0U;
    z8_xm6_read_hw_raw(b, &post_hw_state, &post_lf, &post_fl);
    if (!any_hung_dma &&
        __atomic_load_n(&b->req_in_flight, __ATOMIC_ACQUIRE) == 0U &&
        (post_hw_state != 2U || z8_xm6_core0_mailbox_idle(b))) {
        hw_release_class24(b, &blk);
    }
#endif

    out->breaker_tripped = __atomic_load_n(&b->breaker_tripped, __ATOMIC_ACQUIRE) ? 1U : 0U;
    __atomic_store_n(&b->diag_ran, 1U, __ATOMIC_RELEASE);
    uint32_t all_ok = (out->ran_mask == Z8_XM6_DIAG_ALL_MASK &&
                       out->passed_mask == Z8_XM6_DIAG_ALL_MASK) ? 1U : 0U;
    __atomic_store_n(&b->diag_passed, all_ok, __ATOMIC_RELEASE);
}

void z8_xm6_run_diag(struct z8_xm6_bridge *b,
                     const void *zf_raw_buf,
                     uint32_t zf_raw_loaded,
                     Z8Xm6DiagResult *out)
{
    z8_xm6_run_diag_ex(b, zf_raw_buf, zf_raw_loaded, 0U, out);
}

/* ---- Read-only vtable (.rodata, zero .data/.bss) & Initialization ---- */

static const Z8Xm6BridgeOps k_z8_xm6_ops = {
    .hw_ready        = z8_xm6_core0_hw_ready,
    .check_iommu     = xm6_check_iommu_cb,
    .still_hdf       = z8_xm6_still_hdf,
    .still_grain     = z8_xm6_still_grain,
    .record_still_ok = z8_xm6_record_still_ok,
    .record_fallback = z8_xm6_record_fallback,
    .fold_grain_seed = z8_xm6_fold_grain_seed,
    .still_rgblut    = z8_xm6_rgblut_nv16,
    .still_hdf_fused = z8_xm6_still_hdf_fused
};

void z8_xm6_bridge_init(struct z8_xm6_bridge *b, const Z8Xm6HwOps *hw)
{
    if (!b) {
        return;
    }
    memset(b, 0, sizeof(*b));
    b->ops = &k_z8_xm6_ops;
    b->hw  = hw;
}

void z8_xm6_bridge_set_hw_ops(struct z8_xm6_bridge *b, const Z8Xm6HwOps *hw)
{
    if (!b) {
        return;
    }
    b->hw = hw;
}
