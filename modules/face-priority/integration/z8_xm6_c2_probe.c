/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / V71.7 Pure-EL1)
 * Opt-In CEVA-XM6 Core 2 (ELF#2 Slot 35) + NeuPro-S CNNHA Real-Silicon Probe (r6-xm6-fix).
 *
 * Bare-metal build flags (strict scalar EL1 contract):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Hard r6-xm6-fix invariants:
 *   - ZERO .data, ZERO .bss, ZERO FP, ZERO SIMD, ZERO Q-spills, ZERO Split LL/SC.
 *   - ZERO ldaxr/stlxr anywhere in this translation unit (Normal-NC DSP Pool safe!).
 *   - ZERO direct card DMA into DSP Pool 0x0A022F0000..0x0A02470000 (streams strictly
 *     via <= 64 KiB 64B-aligned cacheable heap bounce buffer hub->bounce_buf_va).
 *   - ZERO extra CPU1 task / cre_tsk / heap allocation (runs cooperatively inside
 *     z8_allinone_worker_step() with 128 B cacheable Z8Xm6C2AsyncSlot at AIH1 +0x380).
 *   - Progressive 3-stage opt-in: XM6PING.REQ (OP_PING only) -> XM6PROBE.BIN (+T7) ->
 *     XM6REG1.BIN (+Reg 1), with monotonic step breadcrumbs in BOTH Normal-NC telem
 *     (+0xB8..+0xFC) only. AIH1 +0x360 holds the IPU submit gate.
 */

#include "z8_faceprio_abi.h"
#include "z8_xm6_reid_abi.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_xm6_c2_probe.h"

#if (defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)) || defined(Z8_XM6_C2_HOST_TEST)
#define C2P_IMPL_ENABLED 1
#else
#define C2P_IMPL_ENABLED 0
#endif

#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_XM6_C2_HOST_TEST)
#define C2P_BAREMETAL 1
#define C2P_R463_SEC  __attribute__((section(".r463_ext")))
#define C2P_FV_SEC    __attribute__((section(".face_vault")))
#define C2P_C2HD_SEC  __attribute__((section(".core2_hd")))
#else
#define C2P_BAREMETAL 0
#define C2P_R463_SEC
#define C2P_FV_SEC
#define C2P_C2HD_SEC
#endif

/* ============================================================================
 * 1. Bare-Metal Constants & Cacheable Async Slot Layout (Zero Static Globals!)
 * ============================================================================ */

#define C2P_FN(addr, type)         ((type)(uintptr_t)UINT64_C(addr))

#define C2P_FN_CARD_OPEN           C2P_FN(0x402DD4F8, int32_t  (*)(const char *, uint32_t, uint32_t))
#define C2P_FN_CARD_CLOSE          C2P_FN(0x402DD558, uint32_t (*)(int32_t))
#define C2P_FN_CARD_READ           C2P_FN(0x402DD6C8, uint32_t (*)(int32_t, void *, uint32_t, uint32_t *))
#define C2P_FN_SUBMIT_ASYNC        C2P_FN(0x40C909A8, void (*)(Z8Xm6Core2DspReq *))
#define C2P_FN_CANCEL_ASYNC        C2P_FN(0x40C90BEC, void (*)(Z8Xm6Core2DspReq *))
#define C2P_FN_IOMMU_WIN_BASE      C2P_FN(0x40CB6D50, uint64_t (*)(uint32_t))
#define C2P_FN_IOMMU_WIN_SIZE      C2P_FN(0x40CB6D0C, uint32_t (*)(uint32_t))
#define C2P_FN_IOMMU_ARM2DSP       C2P_FN(0x40CB6B50, uint32_t (*)(uint32_t, uint64_t, uint32_t *))
#define C2P_FN_DCACHE_CIVAC        C2P_FN(0x40D2B9C8, int (*)(void *, uint32_t))
#define C2P_FN_DLY_TSK             C2P_FN(0x40187B00, int (*)(uint32_t))

#define C2P_STANDBY_QUIESCE_VA     UINT64_C(0x0A1171B050)
#define C2P_AIH_SLOT_OFFSET        UINT64_C(0x380) /* AIH1 +0x380 = 0x0A11724F80 (64B aligned, Normal-WB) */
#define C2P_RAM_START              UINT64_C(0x0A00000000)
#define C2P_RAM_END                UINT64_C(0x0A40000000)
#define C2P_BOUNCE_CHUNK_BYTES     65536u     /* Exact 64 KiB (matches z8_ai_async_loader.c) */
#define C2P_DCACHE_MAX_CHUNK       0x80000u   /* 512 KiB (< 0x88000 native assert) */
#define C2P_TIMEOUT_MS             200u       /* Bounded 200 ms wait per DSP op    */
#define C2P_DRAIN_MS               200u       /* Bounded drain after CancelAsync   */
#define C2P_READY_WAIT_LIMIT       240u       /* ~4.8 s @ 50 Hz photo_worker       */
#define C2P_PING_NONCE             0x13572468u

/* Error codes stored in telem->last_err */
#define C2P_ERR_OK                 0u
#define C2P_ERR_NOT_READY          1u
#define C2P_ERR_IOMMU_FAIL         2u
#define C2P_ERR_ENQUEUE_FAIL       3u
#define C2P_ERR_TIMEOUT            4u
#define C2P_ERR_DSP_STATUS         5u
#define C2P_ERR_RESP_MISMATCH      6u
#define C2P_ERR_BREAKER            7u
#define C2P_ERR_BUSY_SKIP          8u         /* Core 2 became busy (Auto mode) or powered off (Video) */

/* Loader error codes stored in telem->reserved[Z8_XM6_C2_RES_LOAD_ERR] */
#define C2P_LERR_OK                0u
#define C2P_LERR_NO_BOUNCE         1u
#define C2P_LERR_PROBE_READ_IO     2u
#define C2P_LERR_PROBE_BAD_HDR     3u
#define C2P_LERR_REG1_READ_IO      4u
#define C2P_LERR_REG1_BAD_HDR      5u

#define C2P_IDLE_STABLE_SAMPLES    6u         /* 6 consecutive 20 ms ticks = 120 ms continuous idle */
#define C2P_IDLE_SAMPLE_GAP_MS     20u        /* > 16..33 ms Auto-mode Slot 31+32 frame cadence     */

#define C2P_R6_FLAG_BOUNCE         (1u << 0)
#define C2P_R6_FLAG_AIO_STEP       (1u << 1)
#define C2P_R6_FLAG_CACHED_SLOT    (1u << 2)
#define C2P_R6_FLAG_PING_REQ       (1u << 3)

/*
 * 128 B 64B-aligned async dispatch & synchronization slot living in CACHEABLE
 * Normal-WB DRAM at Z8AiHubState + 0x380 (0x0A11724F80..0x0A11724FFF).
 * Keeping dsp_req at offset 0 lets c2p_done_cb recover the slot pointer directly
 * from `void *req_ptr` with ZERO static globals in ROM, and guarantees stock
 * DspFramework_SubmitAsync receives a standard cacheable DRAM request struct!
 */
typedef struct z8_xm6_c2_async_slot {
    Z8Xm6Core2DspReq dsp_req;        /* +0x00..+0x3F (exact 64 B)           */
    uint32_t         done_flag;      /* +0x40: set to 1 by callback         */
    uint32_t         cb_code;        /* +0x44: raw callback code            */
    uint32_t         req_in_flight;  /* +0x48: 1 while submitted to Core 2  */
    uint32_t         armed;          /* +0x4C: 1 when probe armed           */
    uint32_t         ran_once;       /* +0x50: 1 once one-shot run latched  */
    uint32_t         wait_ticks;     /* +0x54: ticks waited for Core 2 ready*/
    uint32_t         breaker;        /* +0x58: 1 if timeout/fault tripped   */
    uint32_t         stage_mask;     /* +0x5C: bit0=PING, bit1=T7, bit2=R1  */
    uint32_t         idle_streak;    /* +0x60: consecutive idle worker ticks*/
    uint32_t         run_entries;    /* +0x64: total run_once_if_armed calls*/
    uint32_t         r6_flags;       /* +0x68: C2P_R6_FLAG_* bitmask        */
    uint32_t         bounce_chunks;  /* +0x6C: total <= 64 KiB bounce reads */
    uint32_t         load_err;       /* +0x70: C2P_LERR_* diagnostic        */
    uint32_t         probe_crc32;    /* +0x74: IEEE CRC32 of XM6PROBE.BIN   */
    uint32_t         reg1_crc32;     /* +0x78: IEEE CRC32 of XM6REG1.BIN    */
    uint32_t         active_seq;     /* +0x7C: monotonic req seq for cb chk */
} Z8Xm6C2AsyncSlot;

_Static_assert(sizeof(Z8Xm6C2AsyncSlot) == 128u, "Z8Xm6C2AsyncSlot must be 128 B");
_Static_assert(offsetof(Z8Xm6C2AsyncSlot, dsp_req) == 0u, "dsp_req must be at offset 0");
_Static_assert(offsetof(Z8AiHubState, reserved_tail) == 0x360u, "AIH1 reserved_tail must be +0x360");
_Static_assert(offsetof(Z8AiHubState, reserved_tail) + sizeof(Z8IpuGateBlock) == C2P_AIH_SLOT_OFFSET, "IPU gate ends before C2 slot");
_Static_assert(C2P_AIH_SLOT_OFFSET + sizeof(Z8Xm6C2AsyncSlot) == sizeof(Z8AiHubState), "C2 slot ends at hub boundary");
_Static_assert(sizeof(Z8AiHubState) == 0x400u, "AIH1 must be 1024 B");
_Static_assert(offsetof(Z8Xm6C2AsyncSlot, req_in_flight) == 0x48u && (8u + 0x48u / 4u) == 26u, "req_in_flight == reserved_tail[26]");
_Static_assert(offsetof(Z8Xm6C2AsyncSlot, breaker) == 0x58u && (8u + 0x58u / 4u) == 30u, "breaker == reserved_tail[30]");
_Static_assert(offsetof(Z8Xm6C2AsyncSlot, active_seq) == 0x7Cu && (8u + 0x7Cu / 4u) == 39u, "active_seq == reserved_tail[39]");

/* ============================================================================
 * 2. Low-Level Scalar Helpers (Zero Libc, Zero FP, Zero SIMD, Zero LL/SC)
 * ============================================================================ */

static void c2p_zero_bytes(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void c2p_copy_bytes(void *dst, const void *src, uint32_t n) {
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7u) == 0u) {
        uint64_t       *d64 = (uint64_t *)dst;
        const uint64_t *s64 = (const uint64_t *)src;
        uint32_t q = n >> 3;
        for (uint32_t i = 0u; i < q; ++i) {
            d64[i] = s64[i];
        }
        for (uint32_t i = q << 3; i < n; ++i) {
            d[i] = s[i];
        }
        return;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static void c2p_make_fen_path(char out[64], char drv, const char *name) {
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

/* Safely read unused 1.5 MiB QData Slot 3 ARM64 base address (typically 0x0A022F0000). */
#ifdef Z8_XM6_C2_HOST_TEST
static const Z8Xm6C2HostOps *g_c2p_host_ops = (const Z8Xm6C2HostOps *)0;
void z8_xm6_c2_set_host_ops(const Z8Xm6C2HostOps *ops) {
    __atomic_store_n(&g_c2p_host_ops, ops, __ATOMIC_RELEASE);
}
static inline const Z8Xm6C2HostOps *c2p_hops(void) {
    return __atomic_load_n(&g_c2p_host_ops, __ATOMIC_ACQUIRE);
}
#endif

static uintptr_t c2p_get_arena_base(void) {
#if C2P_BAREMETAL
    uint64_t pool_base = *(const volatile uint64_t *)(uintptr_t)Z8_XM6_DSP_POOL_BASE_PTR_VA;
    if (pool_base < C2P_RAM_START || pool_base >= C2P_RAM_END ||
        (pool_base & UINT64_C(0xFFFF)) != 0u) {
        return 0u;
    }
    uint64_t arena = pool_base + (uint64_t)Z8_XM6_CORE2_UNUSED_QDATA_OFFSET;
    if (arena < C2P_RAM_START ||
        (arena + (uint64_t)Z8_XM6_CORE2_UNUSED_QDATA_BYTES) > C2P_RAM_END) {
        return 0u;
    }
    return (uintptr_t)arena;
#elif defined(Z8_XM6_C2_HOST_TEST)
    const Z8Xm6C2HostOps *ho = c2p_hops();
    return (ho && ho->arena) ? (uintptr_t)ho->arena : 0u;
#else
    return 0u;
#endif
}

#if C2P_IMPL_ENABLED

static inline volatile Z8AiHubState *c2p_hub(void) {
#if C2P_BAREMETAL
    return (volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    return (ho && ho->hub) ? (volatile Z8AiHubState *)ho->hub : (volatile Z8AiHubState *)0;
#endif
}

static inline Z8Xm6C2AsyncSlot *c2p_slot_cached(void) {
    volatile Z8AiHubState *hub = c2p_hub();
    if (!hub) return (Z8Xm6C2AsyncSlot *)0;
    return (Z8Xm6C2AsyncSlot *)(uintptr_t)((uintptr_t)hub + (uintptr_t)C2P_AIH_SLOT_OFFSET);
}

static inline int c2p_standby_quiesced(void) {
#if C2P_BAREMETAL
    return (__atomic_load_n((const volatile uint32_t *)(uintptr_t)C2P_STANDBY_QUIESCE_VA,
                            __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (!ho || !ho->standby_quiesce) return 0;
    return (__atomic_load_n(ho->standby_quiesce, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
#endif
}

static inline const volatile z8_nf_ctrl_view_t *c2p_nf_ctrl(void) {
#if C2P_BAREMETAL
    return (const volatile z8_nf_ctrl_view_t *)(uintptr_t)Z8_NF_CTRL_VA;
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    return (ho && ho->nf_ctrl) ? (const volatile z8_nf_ctrl_view_t *)ho->nf_ctrl
                               : (const volatile z8_nf_ctrl_view_t *)0;
#endif
}

static inline void c2p_dsb_sy(void) {
#if C2P_BAREMETAL
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void c2p_dly_tsk(uint32_t ms) {
#if C2P_BAREMETAL
    (void)C2P_FN_DLY_TSK(ms);
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (ho && ho->dly_tsk) ho->dly_tsk(ho->user, ms);
#endif
}

static inline int32_t c2p_card_open_raw(const char *path) {
#if C2P_BAREMETAL
    return C2P_FN_CARD_OPEN(path, 0u, 0x20u);
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    return (ho && ho->card_open) ? ho->card_open(ho->user, path, 0u, 0x20u) : -1;
#endif
}

static inline uint32_t c2p_card_close_raw(int32_t fd) {
#if C2P_BAREMETAL
    return C2P_FN_CARD_CLOSE(fd);
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    return (ho && ho->card_close) ? ho->card_close(ho->user, fd) : 0u;
#endif
}

static inline uint32_t c2p_card_read_raw(int32_t fd, void *dst, uint32_t n, uint32_t *got) {
#if C2P_BAREMETAL
    return C2P_FN_CARD_READ(fd, dst, n, got);
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    return (ho && ho->card_read) ? ho->card_read(ho->user, fd, dst, n, got) : 1u;
#endif
}

static inline void c2p_submit_async_raw(Z8Xm6Core2DspReq *req) {
#if C2P_BAREMETAL
    C2P_FN_SUBMIT_ASYNC(req);
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (ho && ho->submit_async) ho->submit_async(ho->user, req);
#endif
}

static inline void c2p_cancel_async_raw(Z8Xm6Core2DspReq *req) {
#if C2P_BAREMETAL
    C2P_FN_CANCEL_ASYNC(req);
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (ho && ho->cancel_async) ho->cancel_async(ho->user, req);
#endif
}

static void c2p_fill_bytes(void *dst, uint8_t val, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) {
        p[i] = val;
    }
}

static uint64_t c2p_now_us(void) {
#if C2P_BAREMETAL
    uint64_t t = 0u, f = 0u;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(t), "=r"(f) :: "memory");
    if (f == 0u) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    return (ho && ho->now_us) ? ho->now_us(ho->user) : 0ULL;
#endif
}

static void c2p_dcache_civac(void *addr, uint32_t bytes) {
    if (!addr || bytes == 0u) return;
#if C2P_BAREMETAL
    uintptr_t raw   = (uintptr_t)addr;
    uintptr_t start = raw & ~(uintptr_t)63u;
    uintptr_t end   = (raw + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u;
    uintptr_t span  = end - start;
    uint8_t  *cur   = (uint8_t *)start;
    while (span > 0u) {
        uint32_t n = (span > C2P_DCACHE_MAX_CHUNK) ? C2P_DCACHE_MAX_CHUNK : (uint32_t)span;
        (void)C2P_FN_DCACHE_CIVAC(cur, n);
        cur  += n;
        span -= n;
    }
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (ho && ho->dcache_civac) ho->dcache_civac(ho->user, addr, bytes);
#endif
    c2p_dsb_sy();
}

/* Standard IEEE 802.3 CRC-32 (bitwise, zero lookup table -> zero .rodata) */
static uint32_t c2p_crc32(const uint8_t *buf, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)buf[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint32_t c2p_count_not_sentinel(const uint8_t *buf, uint32_t len, uint8_t sentinel) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < len; ++i) {
        if (buf[i] != sentinel) {
            cnt++;
        }
    }
    return cnt;
}

/* Write monotonic step breadcrumb to Normal-NC telemetry (+0xB8) only */
static void c2p_sync_bc(
    uintptr_t               arena,
    Z8Xm6C2ProbeTelemetry  *telem,
    const Z8Xm6C2AsyncSlot *slot,
    volatile Z8AiHubState  *hub,
    uint32_t                step
) {
    if (telem && slot) {
        telem->reserved[Z8_XM6_C2_RES_BC_MAGIC]      = Z8_XM6_C2_BC_MAGIC;
        telem->reserved[Z8_XM6_C2_RES_BC_STEP]       = step;
        telem->reserved[Z8_XM6_C2_RES_STAGE_MASK]    = slot->stage_mask;
        telem->reserved[Z8_XM6_C2_RES_WAIT_TICKS]    = slot->wait_ticks;
        telem->reserved[Z8_XM6_C2_RES_IDLE_STREAK]   = slot->idle_streak;
        telem->reserved[Z8_XM6_C2_RES_BOUNCE_CHUNKS] = slot->bounce_chunks;
        telem->reserved[Z8_XM6_C2_RES_LOAD_ERR]      = slot->load_err;
        telem->reserved[Z8_XM6_C2_RES_SLOT_ARMED]    = slot->armed;
        telem->reserved[Z8_XM6_C2_RES_SLOT_RAN_ONCE] = slot->ran_once;
        telem->reserved[Z8_XM6_C2_RES_SLOT_INFLIGHT] = slot->req_in_flight;
        telem->reserved[Z8_XM6_C2_RES_SLOT_DONE]     = slot->done_flag;
        telem->reserved[Z8_XM6_C2_RES_PROBE_CRC32]   = slot->probe_crc32;
        telem->reserved[Z8_XM6_C2_RES_REG1_CRC32]    = slot->reg1_crc32;
        telem->reserved[Z8_XM6_C2_RES_RUN_ENTRIES]   = slot->run_entries;
        telem->reserved[Z8_XM6_C2_RES_R6_FLAGS]      = slot->r6_flags;
    }
    if (arena && slot) {
        /* Read-only diagnostic mirror of cacheable slot into Normal-NC arena +0x180 */
        c2p_copy_bytes((void *)(arena + Z8_XM6_C2_OFF_ASYNC_SLOT), slot, (uint32_t)sizeof(*slot));
    }
    (void)hub; /* AIH1 +0x360..0x37f belongs exclusively to the IPU submit gate. */
    c2p_dsb_sy();
}

static int c2p_file_exists(const char *path) {
    int32_t fd = c2p_card_open_raw(path);
    if (fd >= 0 && (uint32_t)fd != 0x7FFF0000u) {
        (void)c2p_card_close_raw(fd);
        return 1;
    }
    return 0;
}

/*
 * V2 Hardened Card Reader: streams file strictly in <= 64 KiB 64B-aligned chunks
 * through the already-proven cacheable heap DMA bounce buffer (hub->bounce_buf_va),
 * NEVER passing a Normal-NC DSP Pool address to ROM_CARD_READ!
 *
 * Returns: 1 = read OK, 0 = file absent, < 0 = I/O or overflow error.
 */
static int c2p_read_file_via_bounce(
    const char *path,
    uint8_t    *dst_arena,
    uint32_t    max_bytes,
    uint8_t    *bounce_64k,
    uint32_t    bounce_cap,
    uint32_t   *got_out,
    uint32_t   *chunks_out
) {
    if (got_out) *got_out = 0u;
    if (!path || !dst_arena || !bounce_64k ||
        ((uintptr_t)bounce_64k & 63u) != 0u ||
        bounce_cap < C2P_BOUNCE_CHUNK_BYTES ||
        max_bytes < 64u) {
        return -1;
    }

    int32_t fd = c2p_card_open_raw(path);
    if (fd < 0 || (uint32_t)fd == 0x7FFF0000u) {
        return 0; /* File absent */
    }

    uint32_t total  = 0u;
    uint32_t chunks = 0u;
    int      io_err = 0;

    while (total < max_bytes) {
        uint32_t rem  = max_bytes - total;
        uint32_t want = (rem >= C2P_BOUNCE_CHUNK_BYTES)
                      ? C2P_BOUNCE_CHUNK_BYTES
                      : (rem & ~63u);
        if (want == 0u) {
            break;
        }
        uint32_t got = 0u;
        c2p_dcache_civac(bounce_64k, want);
        uint32_t rc = c2p_card_read_raw(fd, bounce_64k, want, &got);
        if (rc != 0u || got > want) {
            io_err = 1;
            break;
        }
        if (got == 0u) {
            break; /* Clean EOF */
        }
        c2p_dcache_civac(bounce_64k, got);
        c2p_copy_bytes(dst_arena + total, bounce_64k, got);
        total += got;
        chunks++;
    }

    c2p_dsb_sy();
    uint32_t close_rc = c2p_card_close_raw(fd);
    if (chunks_out) *chunks_out += chunks;
    if (io_err || close_rc != 0u) {
        return -2;
    }
    if (got_out) *got_out = total;
    return 1;
}

static int c2p_core2_mailbox_idle(void) {
#if C2P_BAREMETAL
    const volatile uint32_t *mb = (const volatile uint32_t *)(uintptr_t)Z8_XM6_CORE2_MAILBOX_VA;
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (!ho || !ho->mailbox_words) return 0;
    const volatile uint32_t *mb = (const volatile uint32_t *)ho->mailbox_words;
#endif
    return (__atomic_load_n(&mb[0], __ATOMIC_ACQUIRE) == Z8_XM6_C2_MAILBOX_IDLE_W0 &&
            __atomic_load_n(&mb[1], __ATOMIC_ACQUIRE) == Z8_XM6_C2_MAILBOX_IDLE_W1 &&
            __atomic_load_n(&mb[2], __ATOMIC_ACQUIRE) == Z8_XM6_C2_MAILBOX_IDLE_W2 &&
            __atomic_load_n(&mb[3], __ATOMIC_ACQUIRE) == Z8_XM6_C2_MAILBOX_IDLE_W3) ? 1 : 0;
}

static inline void c2p_read_hw_regs(uint8_t *fw2, uint8_t *fault, uint32_t *st2) {
#if C2P_BAREMETAL
    *fw2   = *(const volatile uint8_t *)(uintptr_t)Z8_XM6_CORE2_FW_LOADED_VA;
    *fault = *(const volatile uint8_t *)(uintptr_t)Z8_XM6_LOADER_FAULT_VA;
    *st2   = *(const volatile uint32_t *)(uintptr_t)Z8_XM6_CORE2_CTRL_STATE_VA;
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    *fw2   = (ho && ho->fw_loaded2)   ? __atomic_load_n(ho->fw_loaded2, __ATOMIC_ACQUIRE) : 0u;
    *fault = (ho && ho->loader_fault) ? __atomic_load_n(ho->loader_fault, __ATOMIC_ACQUIRE) : 1u;
    *st2   = (ho && ho->core2_state)  ? __atomic_load_n(ho->core2_state, __ATOMIC_ACQUIRE) : 0u;
#endif
}

/*
 * Real-silicon v2.1 lifecycle guard: Video mode powers OFF Core 2 (core2_state 2 -> 0
 * even while cdnn_ready stays 1!). Always verify live fw_loaded[2]==1, loader_fault==0,
 * core2_state==2, AND all 4 Core 2 mailbox sentinel words idle before any submission.
 */
static int c2p_core2_hw_online_idle(void) {
    uint8_t  fw2 = 0u, fault = 1u;
    uint32_t st2 = 0u;
    c2p_read_hw_regs(&fw2, &fault, &st2);
    return (fw2 == 1u && fault == 0u && st2 == 2u && c2p_core2_mailbox_idle()) ? 1 : 0;
}

static int c2p_verify_core2_sustained_idle(uint32_t samples, uint32_t gap_ms) {
    for (uint32_t i = 0u; i < samples; ++i) {
        if (c2p_standby_quiesced()) {
            return 0;
        }
        if (!c2p_core2_hw_online_idle()) {
            return 0;
        }
        if (i + 1u < samples && gap_ms > 0u) {
            c2p_dly_tsk(gap_ms);
        }
    }
    return 1;
}

static int c2p_wait_mailbox_idle_bounded(uint32_t max_us) {
    if (c2p_core2_mailbox_idle()) {
        return 1;
    }
    uint64_t t0 = c2p_now_us();
    for (uint32_t sp = 0u; sp < 4096u; ++sp) {
        z8_rg_yield();
        if (c2p_core2_mailbox_idle()) {
            return 1;
        }
        uint64_t now = c2p_now_us();
        if (now >= t0 && (now - t0) >= (uint64_t)max_us) {
            return 0;
        }
    }
    for (uint32_t m = 0u; m < 4u; ++m) {
        c2p_dly_tsk(1u);
        if (c2p_core2_mailbox_idle()) {
            return 1;
        }
    }
    return c2p_core2_mailbox_idle();
}

/*
 * Dynamically translate the 1.5 MiB QData Slot 3 arena from ARM64 VA to Core 2 DSP32 VA.
 * Scans verified Core 2 IOMMU windows 0x48..0x4D first, then falls back to loader window 0x60.
 */
static int c2p_arm_to_dsp32(
    uint64_t  arm_va,
    uint32_t  span_bytes,
    uint32_t *out_dsp_va,
    uint8_t  *out_win
) {
    if (!arm_va || span_bytes < 64u || !out_dsp_va) {
        return 0;
    }
#if C2P_BAREMETAL
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        uint32_t w_lo = (pass == 0u) ? Z8_XM6_CORE2_IOMMU_WIN_FIRST : Z8_XM6_LOADER_IOMMU_WIN;
        uint32_t w_hi = (pass == 0u) ? Z8_XM6_CORE2_IOMMU_WIN_LAST  : Z8_XM6_LOADER_IOMMU_WIN;
        for (uint32_t w = w_lo; w <= w_hi; ++w) {
            uint64_t w_base = C2P_FN_IOMMU_WIN_BASE(w);
            uint64_t w_size = (uint64_t)C2P_FN_IOMMU_WIN_SIZE(w);
            if (w_size != 0u && arm_va >= w_base && (arm_va - w_base) <= w_size &&
                (uint64_t)span_bytes <= w_size - (arm_va - w_base)) {
                uint32_t dsp_start = 0u;
                uint32_t dsp_end   = 0u;
                if (C2P_FN_IOMMU_ARM2DSP(w, arm_va, &dsp_start) == 0u &&
                    C2P_FN_IOMMU_ARM2DSP(w, arm_va + (uint64_t)(span_bytes - 64u), &dsp_end) == 0u &&
                    dsp_start >= 0x40000000u &&
                    (dsp_start & 63u) == 0u &&
                    dsp_end == dsp_start + (span_bytes - 64u)) {
                    *out_dsp_va = dsp_start;
                    if (out_win) *out_win = (uint8_t)w;
                    return 1;
                }
            }
        }
    }
    return 0;
#else
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (!ho || !ho->arena || ho->arena_dsp_va == 0u) return 0;
    if (arm_va != (uint64_t)(uintptr_t)ho->arena) return 0;
    *out_dsp_va = ho->arena_dsp_va;
    if (out_win) *out_win = (uint8_t)Z8_XM6_CORE2_IOMMU_WIN_FIRST;
    return 1;
#endif
}

/* ============================================================================
 * 3. Deterministic Oracle Input Pattern Builders (Match build_neupro_probe_blobs.py)
 * ============================================================================ */

static void c2p_fill_t7_input(int16_t *buf) {
    c2p_zero_bytes(buf, 65536u);
    for (uint32_t c = 0u; c < 64u; ++c) {
        int16_t *plane = buf + c * 384u; /* 24 * 16 = 384 int16_t */
        int16_t ch_amp = (int16_t)(256 + (int32_t)c * 16);
        plane[4u * 24u + 4u]  = ch_amp;
        plane[4u * 24u + 12u] = (int16_t)(-ch_amp);
        if (c == 0u) {
            plane[8u * 24u + 12u] = 1024;
            plane[8u * 24u + 16u] = -1024;
        }
        int32_t c_bias = (int32_t)(c & 7u) * 32;
        for (uint32_t y = 12u; y < 16u; ++y) {
            int16_t *row = plane + y * 24u;
            for (uint32_t x = 0u; x < 24u; ++x) {
                row[x] = (int16_t)(((int32_t)x - 12) * 128 + c_bias);
            }
        }
    }
}

static void c2p_fill_reg1_input(int16_t *buf) {
    c2p_zero_bytes(buf, 65536u);
    for (uint32_t c = 0u; c < 64u; ++c) {
        int16_t *plane = buf + c * 416u; /* 26 * 16 = 416 int16_t */
        for (uint32_t y = 0u; y < 16u; ++y) {
            int16_t *row = plane + y * 26u;
            for (uint32_t x = 0u; x < 24u; ++x) {
                int32_t v = (((int32_t)x - 12) * 48) + (((int32_t)y - 8) * 32) + (((int32_t)c - 32) * 8);
                row[x] = (int16_t)v;
            }
        }
    }
}

/* ============================================================================
 * 4. Async Core 2 Slot 35 Submission + Bounded Wait + Quarantine + Seq Check
 * ============================================================================ */

C2P_R463_SEC static void c2p_try_drain_quarantine(
    volatile Z8AiHubState *hub,
    Z8Xm6C2AsyncSlot      *slot
) {
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    if (!slot || !z8_ai_rg_c2_is_quarantined(rg)) {
        return;
    }
    if (__atomic_load_n(&slot->req_in_flight, __ATOMIC_SEQ_CST) == 0u &&
        c2p_core2_mailbox_idle()) {
        z8_ai_rg_c2_clear_quarantine(hub, rg, 1);
    }
}

C2P_R463_SEC static void c2p_done_cb(uint32_t code, void *req_ptr) {
    if (!req_ptr) return;
    Z8Xm6C2AsyncSlot *cb_slot = (Z8Xm6C2AsyncSlot *)req_ptr;
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    uint32_t cb_seq = __atomic_load_n(&cb_slot->active_seq, __ATOMIC_ACQUIRE);
    uint32_t q_act  = __atomic_load_n(&rg->c2_quarantine_active, __ATOMIC_SEQ_CST);
    uint32_t q_seq  = __atomic_load_n(&rg->c2_quarantine_seq, __ATOMIC_ACQUIRE);
    uint32_t exp    = __atomic_load_n(&rg->c2_active_slot35_seq, __ATOMIC_SEQ_CST);

    if (q_act != 0u && cb_seq != 0u && cb_seq == q_seq) {
        /* Late callback for quarantined timed-out request: drain quarantine only,
         * NEVER set done_flag or write cb_code for any newer request! */
        Z8Xm6C2AsyncSlot *live_slot = c2p_slot_cached();
        __atomic_store_n(&cb_slot->req_in_flight, 0u, __ATOMIC_SEQ_CST);
        if (live_slot && live_slot != cb_slot) {
            __atomic_store_n(&live_slot->req_in_flight, 0u, __ATOMIC_SEQ_CST);
        }
        uint32_t sc = __atomic_load_n(&rg->stale_cb_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->stale_cb_dropped, sc + 1u, __ATOMIC_RELAXED);
        if (c2p_core2_mailbox_idle()) {
            z8_ai_rg_c2_clear_quarantine(c2p_hub(), rg, 1);
        }
        return;
    }

    if (q_act != 0u || exp == 0u || cb_seq != exp) {
        /* Stale or out-of-sequence callback: drop completely without mutating active state! */
        uint32_t sc = __atomic_load_n(&rg->stale_cb_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->stale_cb_dropped, sc + 1u, __ATOMIC_RELAXED);
        return;
    }

    __atomic_store_n(&cb_slot->cb_code, code, __ATOMIC_RELEASE);
    __atomic_store_n(&cb_slot->req_in_flight, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&cb_slot->done_flag, 1u, __ATOMIC_SEQ_CST);
}

#ifdef Z8_XM6_C2_HOST_TEST
void z8_xm6_c2_host_invoke_done_cb(uint32_t code, void *req_ptr) {
    c2p_done_cb(code, req_ptr);
}
#endif

C2P_R463_SEC static uint32_t c2p_submit_slot35_sync(
    volatile Z8AiHubState *hub,
    Z8Xm6C2AsyncSlot      *slot,
    Z8Xm6ReidReq          *req,
    uint32_t               req_dsp_va,
    Z8Xm6ReidResp         *resp,
    uint32_t               resp_dsp_va,
    uint32_t              *out_us,
    uint32_t              *out_dsp_status,
    uint32_t              *out_cb_code
) {
    if (out_us) *out_us = 0u;
    if (out_dsp_status) *out_dsp_status = 0xDEADBEEFu;
    if (out_cb_code) *out_cb_code = 0u;

    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    c2p_try_drain_quarantine(hub, slot);
    if (z8_ai_rg_c2_is_quarantined(rg) ||
        __atomic_load_n(&slot->breaker, __ATOMIC_ACQUIRE) != 0u) {
        return C2P_ERR_BREAKER;
    }

#ifndef Z8_XM6_C2_HOST_TEST
    /* j10: Core 2 is kept alive in Video Preview + REC via 0x40FEBC68/88;
     * still abort immediately on standby/playback quiesce! */
    if (c2p_standby_quiesced()) return C2P_ERR_NOT_READY;
#endif
    /* Hard check live Core 2 power/state/idle immediately before submitting (guards Photo->Video off!) */
    if (!c2p_core2_hw_online_idle()) {
        return C2P_ERR_NOT_READY;
    }

    uint32_t m1_ep0 = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    uint32_t my_seq = z8_ai_rg_next_c2_seq(rg);
    req->seq = my_seq;

    c2p_zero_bytes(resp, (uint32_t)sizeof(*resp));
    c2p_dcache_civac(req, (uint32_t)sizeof(*req));
    c2p_dcache_civac(resp, (uint32_t)sizeof(*resp));

    c2p_zero_bytes(&slot->dsp_req, (uint32_t)sizeof(slot->dsp_req));
    slot->dsp_req.core_id    = Z8_XM6_CORE2_ID;
    slot->dsp_req.slot_id    = Z8_XM6_CORE2_SLOT_REID; /* 35 (0x23) raw pass-through */
    slot->dsp_req.in_param   = (uint64_t)req_dsp_va;
    slot->dsp_req.out_param  = (uint64_t)resp_dsp_va;
    slot->dsp_req.channel    = 0u;
    slot->dsp_req.callback   = c2p_done_cb;
    slot->dsp_req.dsp_status = 0xDEADBEEFu;

    __atomic_store_n(&slot->cb_code, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->active_seq, my_seq, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->done_flag, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->req_in_flight, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->c2_active_slot35_seq, my_seq, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();

    if (__atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != m1_ep0) {
        __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot->active_seq, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->req_in_flight, 0u, __ATOMIC_SEQ_CST);
        return C2P_ERR_NOT_READY;
    }

    uint64_t t0 = c2p_now_us();
    c2p_submit_async_raw(&slot->dsp_req);

    uint32_t timeout_ms = C2P_TIMEOUT_MS;
    uint32_t drain_ms   = C2P_DRAIN_MS;
#ifdef Z8_XM6_C2_HOST_TEST
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (ho && ho->timeout_ms > 0u) timeout_ms = ho->timeout_ms;
    if (ho && ho->drain_ms > 0u)   drain_ms   = ho->drain_ms;
#endif
    uint64_t budget_us = (uint64_t)timeout_ms * UINT64_C(1000);
    int reset_aborted = 0;

    /* Short <= 2 ms yield prologue for sub-ms PING / fast NeuPro-S completion */
    for (uint32_t sp = 0u; sp < 16384u; ++sp) {
        if (__atomic_load_n(&slot->done_flag, __ATOMIC_SEQ_CST) != 0u) {
            break;
        }
        if (__atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != m1_ep0) {
            reset_aborted = 1;
            break;
        }
        z8_rg_yield();
        uint64_t now = c2p_now_us();
        if (now >= t0 && (now - t0) >= UINT64_C(2000)) {
            break;
        }
    }

    /* Bounded dly_tsk(1) loop up to timeout_ms */
    uint32_t iters = 0u;
    while (!reset_aborted && __atomic_load_n(&slot->done_flag, __ATOMIC_SEQ_CST) == 0u) {
        if (__atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != m1_ep0) {
            reset_aborted = 1;
            break;
        }
        uint64_t now = c2p_now_us();
        if ((now >= t0 && (now - t0) >= budget_us) || iters >= timeout_ms) {
            break;
        }
        c2p_dly_tsk(1u);
        iters++;
    }

    uint64_t t1 = c2p_now_us();
    uint32_t dt_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;
    if (out_us) *out_us = dt_us;

    if (reset_aborted || __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != m1_ep0) {
        /* Core 2 cold-start interrupted this Slot 35 transaction: abort cleanly
         * without tripping the permanent breaker or consuming zeroed/stale resp! */
        __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&slot->done_flag, __ATOMIC_SEQ_CST) == 0u) {
            c2p_cancel_async_raw(&slot->dsp_req);
        }
        __atomic_store_n(&slot->active_seq, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->req_in_flight, 0u, __ATOMIC_SEQ_CST);
        return C2P_ERR_NOT_READY;
    }

    if (__atomic_load_n(&slot->done_flag, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
        if (out_cb_code) *out_cb_code = __atomic_load_n(&slot->cb_code, __ATOMIC_ACQUIRE);
        (void)c2p_wait_mailbox_idle_bounded(2000u);
        uint32_t dsp_st = slot->dsp_req.dsp_status;
        if (out_dsp_status) *out_dsp_status = dsp_st;
        c2p_dcache_civac(resp, (uint32_t)sizeof(*resp));
        if (dsp_st == Z8_XM6_REID_STATUS_OK) {
            if (resp->magic != Z8_XM6_REID_RESP_MAGIC || resp->seq != my_seq) {
                uint32_t sd = __atomic_load_n(&rg->stale_result_dropped, __ATOMIC_RELAXED);
                __atomic_store_n(&rg->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
                return C2P_ERR_RESP_MISMATCH;
            }
            return C2P_ERR_OK;
        }
        if (dsp_st == Z8_XM6_REID_ERR_ABORT) {
            return C2P_ERR_ENQUEUE_FAIL;
        }
        __atomic_store_n(&slot->breaker, 1u, __ATOMIC_RELEASE);
        return C2P_ERR_DSP_STATUS;
    }

    /* Timeout -> latch breaker & arm tentative QUARANTINE BEFORE CancelAsync so a concurrent
     * late c2p_done_cb can NEVER race past cancel and pollute a subsequent request! */
    __atomic_store_n(&slot->breaker, 1u, __ATOMIC_RELEASE);
    z8_ai_rg_c2_enter_quarantine(hub, rg, my_seq, 0);
    Z8_CONC_INJECT(Z8_CONC_PT_C2_BEFORE_CANCEL, my_seq, 0u);
    c2p_cancel_async_raw(&slot->dsp_req);

    int drained = 0;
    for (uint32_t d = 0u; d < drain_ms; ++d) {
        if (__atomic_load_n(&slot->req_in_flight, __ATOMIC_SEQ_CST) == 0u &&
            c2p_core2_mailbox_idle()) {
            drained = 1;
            break;
        }
        c2p_dly_tsk(1u);
    }
    if (!drained &&
        __atomic_load_n(&slot->req_in_flight, __ATOMIC_SEQ_CST) == 0u &&
        c2p_core2_mailbox_idle()) {
        drained = 1;
    }

    if (out_dsp_status) *out_dsp_status = slot->dsp_req.dsp_status;
    if (out_cb_code) *out_cb_code = __atomic_load_n(&slot->cb_code, __ATOMIC_ACQUIRE);

    if (drained) {
        /* Cancel + drain confirmed hardware idle: exit quarantine cleanly. */
        if (z8_ai_rg_c2_is_quarantined(rg)) {
            z8_ai_rg_c2_clear_quarantine(hub, rg, 0);
        }
    } else {
        /* Unconfirmed cancel/drain: STAY QUARANTINED! Keep C2 quarantine lease HELD
         * so Loader CANNOT overwrite Slot 3 AND no caller can reuse req/resp/tensors. */
        uint32_t qt = __atomic_load_n(&rg->quarantine_trips, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->quarantine_trips, qt + 1u, __ATOMIC_RELAXED);
        Z8_CONC_INJECT(Z8_CONC_PT_C2_AFTER_TIMEOUT_QUAR, my_seq, 1u);
    }
    return C2P_ERR_TIMEOUT;
}

#endif /* C2P_IMPL_ENABLED */

/* ============================================================================
 * 5. Public Opt-In Loader, Reset, and Cooperative One-Shot Worker Runner
 * ============================================================================ */

void z8_xm6_c2_probe_reset_dormant(void) {
#if C2P_IMPL_ENABLED
    volatile Z8AiHubState *hub = c2p_hub();
    if (hub && hub->magic == Z8_AI_HUB_MAGIC) {
        Z8Xm6C2AsyncSlot *slot = c2p_slot_cached();
        if (slot) {
            __atomic_store_n(&slot->armed, 0u, __ATOMIC_RELEASE);
            slot->idle_streak = 0u;
        }
    }
    uintptr_t arena = c2p_get_arena_base();
    if (arena) {
        volatile Z8Xm6C2ProbeTelemetry *telem =
            (volatile Z8Xm6C2ProbeTelemetry *)(arena + Z8_XM6_C2_OFF_TELEM);
        if (telem->magic == Z8_XM6_C2_PROBE_MAGIC) {
            telem->reserved[Z8_XM6_C2_RES_SLOT_ARMED] = 0u;
            c2p_dsb_sy();
        }
    }
#endif
}

C2P_R463_SEC static int c2p_probe_load_from_card_locked(
    volatile Z8AiHubState *hub,
    Z8Xm6C2AsyncSlot      *slot,
    char                   drive_letter,
    uint32_t               start_epoch
) {
    /* Never reset while a previous DSP request is still in flight or quarantined */
    if (z8_ai_rg_c2_is_quarantined(z8_ai_rg_state()) ||
        __atomic_load_n(&slot->req_in_flight, __ATOMIC_SEQ_CST) != 0u) {
        return 0;
    }

    /* Check DSP pool base validity before touching any QData Slot 3 memory */
    uintptr_t arena = c2p_get_arena_base();
    if (!arena) {
        return 0;
    }

    /* 100% Opt-In Gate: check XM6PING.REQ and/or XM6PROBE.BIN via open+close only */
    char path[64];
    c2p_make_fen_path(path, drive_letter, "XM6PING.REQ");
    int has_ping_req = c2p_file_exists(path);

    c2p_make_fen_path(path, drive_letter, "XM6PROBE.BIN");
    int has_probe_file = c2p_file_exists(path);

    if (!has_ping_req && !has_probe_file) {
        return 0; /* Empty/no-XM6 card: ZERO touches to DSP Pool or AIH1 tail! */
    }

    Z8Xm6C2ProbeTelemetry *telem = (Z8Xm6C2ProbeTelemetry *)(arena + Z8_XM6_C2_OFF_TELEM);

    /* Validate 64 KiB cacheable heap DMA bounce buffer from AIH1 */
    uint64_t bounce_va = hub->bounce_buf_va;
    uint32_t bounce_cap = hub->bounce_buf_bytes;
#if C2P_BAREMETAL
    int bounce_valid = (bounce_va >= C2P_RAM_START &&
                        bounce_va <  C2P_RAM_END &&
                        (bounce_va & 63ULL) == 0ULL &&
                        bounce_cap >= C2P_BOUNCE_CHUNK_BYTES) ? 1 : 0;
#else
    int bounce_valid = (bounce_va != 0ULL &&
                        (bounce_va & 63ULL) == 0ULL &&
                        bounce_cap >= C2P_BOUNCE_CHUNK_BYTES) ? 1 : 0;
#endif

    /* Initialize telemetry and cacheable slot cleanly (quarantine already verified 0) */
    c2p_zero_bytes(telem, (uint32_t)sizeof(*telem));
    c2p_zero_bytes(slot, (uint32_t)sizeof(*slot));
    slot->r6_flags = C2P_R6_FLAG_AIO_STEP | C2P_R6_FLAG_CACHED_SLOT |
                     (bounce_valid ? C2P_R6_FLAG_BOUNCE : 0u) |
                     (has_ping_req ? C2P_R6_FLAG_PING_REQ : 0u);

    telem->version      = Z8_XM6_C2_PROBE_VERSION;
    telem->slot_id      = Z8_XM6_CORE2_SLOT_REID;
    telem->arena_pa_lo  = (uint32_t)((uint64_t)arena & 0xFFFFFFFFu);
    telem->arena_pa_hi  = (uint32_t)((uint64_t)arena >> 32);
    telem->t7_out_off   = Z8_XM6_C2_OFF_T7_OUT;
    telem->t7_out_bytes = Z8_XM6_C2_T7_OUT_BYTES;
    telem->reg1_out_off = Z8_XM6_C2_OFF_REG1_OUT;
    telem->reg1_out_bytes = Z8_XM6_C2_REG1_OUT_BYTES;

    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_TRIG_DETECTED);

    uint32_t probe_got = 0u;
    int      probe_ok  = 0;
    uint32_t reg1_got  = 0u;
    int      reg1_ok   = 0;

    if (has_probe_file) {
        if (!bounce_valid) {
            slot->load_err = C2P_LERR_NO_BOUNCE;
            c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_PROBE_BAD_HDR);
        } else {
            uint8_t *bounce_ptr = (uint8_t *)(uintptr_t)bounce_va;
            uint8_t *probe_dst  = (uint8_t *)(arena + Z8_XM6_C2_OFF_PROBE_BLOB);

            c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_PROBE_READ_BEG);
            c2p_make_fen_path(path, drive_letter, "XM6PROBE.BIN");
            int rrc = c2p_read_file_via_bounce(
                path, probe_dst, Z8_XM6_C2_CAP_PROBE_BLOB,
                bounce_ptr, bounce_cap, &probe_got, &slot->bounce_chunks
            );
            if (rrc != 1 || probe_got < 0x100u || probe_got > Z8_XM6_C2_CAP_PROBE_BLOB) {
                slot->load_err = C2P_LERR_PROBE_READ_IO;
                c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_PROBE_BAD_HDR);
            } else {
                const uint32_t *phdr = (const uint32_t *)probe_dst;
                if (phdr[0x3Cu / 4u] == Z8_XM6_NEUPRO_REG_MAGIC && phdr[13] == probe_got) {
                    probe_ok = 1;
                    slot->probe_crc32 = c2p_crc32(probe_dst, probe_got);
                    telem->probe_loaded = 1u;
                    telem->probe_file_bytes = probe_got;
                    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_PROBE_READ_OK);
                } else {
                    slot->load_err = C2P_LERR_PROBE_BAD_HDR;
                    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_PROBE_BAD_HDR);
                }
            }

            /* Optional Stage 3: stream XM6REG1.BIN strictly via same 64 KiB heap bounce */
            if (probe_ok) {
                c2p_make_fen_path(path, drive_letter, "XM6REG1.BIN");
                if (c2p_file_exists(path)) {
                    uint8_t *reg1_dst = (uint8_t *)(arena + Z8_XM6_C2_OFF_REG1_BLOB);
                    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_REG1_READ_BEG);
                    int r1rc = c2p_read_file_via_bounce(
                        path, reg1_dst, Z8_XM6_C2_CAP_REG1_BLOB,
                        bounce_ptr, bounce_cap, &reg1_got, &slot->bounce_chunks
                    );
                    if (r1rc == 1 && reg1_got >= 0x100u && reg1_got <= Z8_XM6_C2_CAP_REG1_BLOB) {
                        const uint32_t *rhdr = (const uint32_t *)reg1_dst;
                        if (rhdr[0x3Cu / 4u] == Z8_XM6_NEUPRO_REG_MAGIC && rhdr[13] == reg1_got) {
                            reg1_ok = 1;
                            slot->reg1_crc32 = c2p_crc32(reg1_dst, reg1_got);
                            telem->reg1_loaded = 1u;
                            telem->reg1_file_bytes = reg1_got;
                            c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_REG1_READ_OK);
                        } else {
                            slot->load_err = C2P_LERR_REG1_BAD_HDR;
                        }
                    } else {
                        slot->load_err = C2P_LERR_REG1_READ_IO;
                    }
                }
            }
        }
    }

    /* If neither XM6PING.REQ nor a valid XM6PROBE.BIN succeeded, stay disarmed! */
    if (!has_ping_req && !probe_ok) {
        return 0;
    }

    if (!z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        return 0;
    }

    uint32_t stage_mask = Z8_XM6_C2_BIT_PING;
    if (probe_ok) {
        stage_mask |= Z8_XM6_C2_BIT_T7;
        if (reg1_ok) {
            stage_mask |= Z8_XM6_C2_BIT_REG1;
        }
    }
    slot->stage_mask = stage_mask;

    __atomic_store_n(&telem->magic, Z8_XM6_C2_PROBE_MAGIC, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->armed, 1u, __ATOMIC_RELEASE);
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_LOAD_ARMED);
    return 1;
}

int z8_xm6_c2_probe_load_from_card(
    char                     drive_letter,
    z8_fp_read_small_file_fn read_small_file_fn
) {
    (void)read_small_file_fn;
#if C2P_IMPL_ENABLED
    volatile Z8AiHubState *hub = c2p_hub();
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC) {
        return 0;
    }
    Z8Xm6C2AsyncSlot *slot = c2p_slot_cached();
    if (!slot) return 0;

    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    c2p_try_drain_quarantine(hub, slot);
    if (!z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_PROBE_LOAD)) {
        return 0;
    }
    uint32_t start_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_PROBE,
                                 Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CORE2_HW,
                                 &start_epoch)) {
        z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_PROBE_LOAD);
        return 0;
    }
    int rc = c2p_probe_load_from_card_locked(hub, slot, drive_letter, start_epoch);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_PROBE);
    z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_PROBE_LOAD);
    return rc;
#else
    (void)drive_letter;
    return 0;
#endif
}

C2P_R463_SEC static int c2p_probe_run_once_locked(
    volatile Z8AiHubState *hub,
    Z8Xm6C2AsyncSlot      *slot,
    uint32_t               start_epoch
) {
    if (z8_ai_rg_c2_is_quarantined(z8_ai_rg_state()) ||
        __atomic_load_n(&slot->armed, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&slot->ran_once, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&slot->req_in_flight, __ATOMIC_SEQ_CST) != 0u) {
        return 0;
    }

    uintptr_t arena = c2p_get_arena_base();
    if (!arena) return 0;

    Z8Xm6C2ProbeTelemetry *telem = (Z8Xm6C2ProbeTelemetry *)(arena + Z8_XM6_C2_OFF_TELEM);
    if (__atomic_load_n(&telem->magic, __ATOMIC_ACQUIRE) != Z8_XM6_C2_PROBE_MAGIC) {
        return 0;
    }

    slot->run_entries++;
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_RUN_GUARDS_OK);

    /* Sample Core 2 hardware readiness & idle mailbox */
    uint8_t  fw2 = 0u, fault = 1u;
    uint32_t st2 = 0u;
    c2p_read_hw_regs(&fw2, &fault, &st2);
    int idle = c2p_core2_mailbox_idle();

    telem->fw_loaded2   = fw2;
    telem->loader_fault = fault;
    telem->core2_state  = st2;
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_C2_SAMPLED);

    if (fw2 != 1u || fault != 0u || st2 != 2u || !idle) {
        slot->idle_streak = 0u;
        slot->wait_ticks++;
        if (slot->wait_ticks >= C2P_READY_WAIT_LIMIT) {
            telem->last_err   = C2P_ERR_NOT_READY;
            telem->probe_done = 1u;
            __atomic_store_n(&slot->ran_once, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&slot->armed, 0u, __ATOMIC_RELEASE);
            c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_DONE);
        } else {
            c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_C2_WAIT_READY);
        }
        return 0;
    }

    /* Non-blocking sustained-idle accumulation across 20 ms photo_worker ticks */
    uint32_t req_idle = C2P_IDLE_STABLE_SAMPLES;
#ifdef Z8_XM6_C2_HOST_TEST
    const Z8Xm6C2HostOps *ho = c2p_hops();
    if (ho && ho->idle_samples > 0u) req_idle = ho->idle_samples;
#endif
    slot->idle_streak++;
    if (slot->idle_streak < req_idle) {
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_C2_IDLE_ACCUM);
        return 0;
    }

    /* Single-writer one-shot latch (ZERO ldaxr/stlxr!) */
    __atomic_store_n(&slot->ran_once, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->armed, 0u, __ATOMIC_RELEASE);
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_LATCHED_RUN);

    /* Dynamically verify 1.5 MiB QData Slot 3 IOMMU translation for Core 2 */
    uint32_t arena_dsp = 0u;
    uint8_t  win_id    = 0u;
    if (!c2p_arm_to_dsp32((uint64_t)arena, Z8_XM6_CORE2_UNUSED_QDATA_BYTES, &arena_dsp, &win_id)) {
        telem->iommu_ok   = 0u;
        telem->last_err   = C2P_ERR_IOMMU_FAIL;
        telem->probe_done = 1u;
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_DONE);
        return -1;
    }
    telem->iommu_ok     = 1u;
    telem->iommu_win    = win_id;
    telem->arena_dsp_va = arena_dsp;
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_IOMMU_OK);

    Z8Xm6ReidReq  *req  = (Z8Xm6ReidReq *)(arena + Z8_XM6_C2_OFF_REQ);
    Z8Xm6ReidResp *resp = (Z8Xm6ReidResp *)(arena + Z8_XM6_C2_OFF_RESP);
    uint32_t req_dsp    = arena_dsp + Z8_XM6_C2_OFF_REQ;
    uint32_t resp_dsp   = arena_dsp + Z8_XM6_C2_OFF_RESP;
    uint32_t rt_dsp     = arena_dsp + Z8_XM6_C2_OFF_RT_OBJ;
    uint32_t stage_mask = slot->stage_mask;

    /* ---- Stage 1: Zero-Risk Core 2 Slot 35 OP_PING (ZERO CPM/NeuPro-S touches!) ---- */
    c2p_zero_bytes(req, (uint32_t)sizeof(*req));
    req->magic   = Z8_XM6_REID_REQ_MAGIC;
    req->version = Z8_XM6_REID_ABI_VERSION;
    req->opcode  = (uint16_t)Z8_XM6_REID_OP_PING;
    req->nonce   = C2P_PING_NONCE;

    telem->ran_mask |= Z8_XM6_C2_BIT_PING;
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_PING_SUBMIT);

    uint32_t dt_us = 0u, dsp_st = 0xDEADBEEFu, cb_code = 0u;
    uint32_t err = c2p_submit_slot35_sync(hub, slot, req, req_dsp, resp, resp_dsp, &dt_us, &dsp_st, &cb_code);
    telem->ping_us         = dt_us;
    telem->ping_dsp_status = dsp_st;
    telem->ping_status     = resp->status;
    telem->ping_nonce_echo = resp->nonce_echo;
    telem->ping_vtable0    = resp->vtable_entry0;
    telem->reserved[Z8_XM6_C2_RES_PING_CB_CODE] = cb_code;
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_PING_RETURNED);

    if (err == C2P_ERR_OK &&
        resp->magic == Z8_XM6_REID_RESP_MAGIC &&
        resp->status == Z8_XM6_REID_STATUS_OK &&
        resp->nonce_echo == (C2P_PING_NONCE ^ Z8_XM6_REID_PING_XOR) &&
        z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        telem->ping_ok = 1u;
        telem->passed_mask |= Z8_XM6_C2_BIT_PING;
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_PING_OK);
    } else {
        telem->last_err        = (err != C2P_ERR_OK) ? err : C2P_ERR_RESP_MISMATCH;
        telem->breaker_tripped = (uint8_t)__atomic_load_n(&slot->breaker, __ATOMIC_ACQUIRE);
        telem->probe_done      = 1u;
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_DONE);
        return -2;
    }

    /* Pure OP_PING mode (XM6PING.REQ without XM6PROBE.BIN): stop cleanly here! */
    if ((stage_mask & Z8_XM6_C2_BIT_T7) == 0u || telem->probe_loaded == 0u) {
        telem->breaker_tripped = (uint8_t)__atomic_load_n(&slot->breaker, __ATOMIC_ACQUIRE);
        telem->probe_done      = 1u;
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_DONE);
        return 1;
    }

    /* P0-4 #3 & P1-3: Re-verify Core 2 is still online & continuously idle before FLAG_INIT_DEV */
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_T7_RECHECK);
    if (!c2p_verify_core2_sustained_idle(3u, C2P_IDLE_SAMPLE_GAP_MS) ||
        !z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        telem->last_err   = C2P_ERR_BUSY_SKIP;
        telem->probe_done = 1u;
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_DONE);
        return 1;
    }

    /* ---- Stage 2: Cloned R0.T7 Oracle Probe (XM6PROBE.BIN, single-task 64->64 3x3) ---- */
    int16_t *t7_in  = (int16_t *)(arena + Z8_XM6_C2_OFF_T7_IN);
    uint8_t *t7_out = (uint8_t *)(arena + Z8_XM6_C2_OFF_T7_OUT);
    uint8_t *t7_reg = (uint8_t *)(arena + Z8_XM6_C2_OFF_PROBE_BLOB);
    uint8_t *rt_buf = (uint8_t *)(arena + Z8_XM6_C2_OFF_RT_OBJ);

    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_T7_PREP);
    c2p_fill_t7_input(t7_in);
    c2p_fill_bytes(t7_out, 0xA5u, 65536u);
    c2p_zero_bytes(rt_buf, 256u);

    c2p_dcache_civac(rt_buf, 256u);
    c2p_dcache_civac(t7_in, 65536u);
    c2p_dcache_civac(t7_out, 65536u);
    c2p_dcache_civac(t7_reg, telem->probe_file_bytes);

    c2p_zero_bytes(req, (uint32_t)sizeof(*req));
    req->magic             = Z8_XM6_REID_REQ_MAGIC;
    req->version           = Z8_XM6_REID_ABI_VERSION;
    req->opcode            = (uint16_t)Z8_XM6_REID_OP_RUN_NEUPRO_TASK;
    req->nonce             = 0x24681357u;
    req->flags             = Z8_XM6_REID_FLAG_CHECK_VTABLE |
                             Z8_XM6_REID_FLAG_INIT_RT |
                             Z8_XM6_REID_FLAG_INIT_DEV |
                             Z8_XM6_REID_FLAG_AUTO_STRIDE;
    req->task_id           = 0u;
    req->registry_dsp_va   = arena_dsp + Z8_XM6_C2_OFF_PROBE_BLOB;
    req->runtime_obj_va    = rt_dsp;
    req->in_tensor_dsp_va  = arena_dsp + Z8_XM6_C2_OFF_T7_IN;
    req->out_tensor_dsp_va = arena_dsp + Z8_XM6_C2_OFF_T7_OUT;
    req->in_w              = 24u;
    req->in_h              = 384u;
    req->out_w             = 26u;
    req->out_h             = 416u;

    telem->ran_mask |= Z8_XM6_C2_BIT_T7;
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_T7_SUBMIT);

    err = c2p_submit_slot35_sync(hub, slot, req, req_dsp, resp, resp_dsp, &dt_us, &dsp_st, &cb_code);
    telem->t7_us         = dt_us;
    telem->t7_dsp_status = dsp_st;
    telem->t7_status     = resp->status;
    telem->t7_stage      = resp->step_stage;
    telem->t7_rc         = resp->neupro_rc;
    telem->t7_n_tasks    = resp->neupro_n_tasks;
    telem->reserved[Z8_XM6_C2_RES_T7_CB_CODE] = cb_code;
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_T7_RETURNED);

    if (err == C2P_ERR_OK) {
        c2p_dcache_civac(t7_out, 65536u);
        telem->t7_out_crc32   = c2p_crc32(t7_out, Z8_XM6_C2_T7_OUT_BYTES);
        telem->t7_out_nonzero = c2p_count_not_sentinel(t7_out, Z8_XM6_C2_T7_OUT_BYTES, 0xA5u);

        /* Record 8 quick-peek int16_t taps directly into telemetry (26-wide rows, 416/ch) */
        const int16_t *o16 = (const int16_t *)t7_out;
        telem->t7_samples[0] = o16[ 0u * 416u + 9u * 26u + 13u]; /* G0+0 anchor          */
        telem->t7_samples[1] = o16[ 9u * 416u + 9u * 26u + 13u]; /* G1+1 ch9 test        */
        telem->t7_samples[2] = o16[32u * 416u + 8u * 26u + 12u]; /* ch32 +1024 neutral   */
        telem->t7_samples[3] = o16[32u * 416u + 8u * 26u + 16u]; /* ch32 -1024 neutral   */
        telem->t7_samples[4] = o16[33u * 416u + 0u * 26u +  0u]; /* ch33 bias +1M        */
        telem->t7_samples[5] = o16[36u * 416u + 8u * 26u + 12u]; /* ch36 clip +-1000     */
        telem->t7_samples[6] = o16[43u * 416u + 8u * 26u + 16u]; /* ch43 clip_min=0 ReLU */
        telem->t7_samples[7] = o16[48u * 416u + 8u * 26u + 12u]; /* ch48 scale 8192 (0.5x)*/

        if (resp->magic == Z8_XM6_REID_RESP_MAGIC &&
            resp->status == Z8_XM6_REID_STATUS_OK &&
            resp->step_stage == 5u &&
            resp->neupro_rc == 0u) {
            telem->t7_ok = 1u;
            telem->passed_mask |= Z8_XM6_C2_BIT_T7;
        } else {
            telem->last_err = C2P_ERR_RESP_MISMATCH;
        }
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_T7_CRC_DONE);
    } else {
        telem->last_err = err;
    }

    /* ---- Stage 3: Optional Official 4-Layer Chained Reg 1 (XM6REG1.BIN) ---- */
    if ((stage_mask & Z8_XM6_C2_BIT_REG1) != 0u &&
        telem->reg1_loaded != 0u &&
        telem->t7_ok != 0u &&
        !z8_ai_rg_c2_is_quarantined(z8_ai_rg_state()) &&
        __atomic_load_n(&slot->breaker, __ATOMIC_ACQUIRE) == 0u &&
        z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        int16_t *r1_in  = (int16_t *)(arena + Z8_XM6_C2_OFF_REG1_IN);
        uint8_t *r1_out = (uint8_t *)(arena + Z8_XM6_C2_OFF_REG1_OUT);
        uint8_t *r1_reg = (uint8_t *)(arena + Z8_XM6_C2_OFF_REG1_BLOB);

        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_REG1_PREP);
        c2p_fill_reg1_input(r1_in);
        c2p_fill_bytes(r1_out, 0x5Au, 32768u);

        c2p_dcache_civac(r1_in, 65536u);
        c2p_dcache_civac(r1_out, 32768u);
        c2p_dcache_civac(r1_reg, telem->reg1_file_bytes);

        c2p_zero_bytes(req, (uint32_t)sizeof(*req));
        req->magic             = Z8_XM6_REID_REQ_MAGIC;
        req->version           = Z8_XM6_REID_ABI_VERSION;
        req->opcode            = (uint16_t)Z8_XM6_REID_OP_RUN_NEUPRO_TASK;
        req->nonce             = 0x35792468u;
        /* Reuse already-initialized persistent CNNHARuntime at rt_dsp (NO INIT_RT!) */
        req->flags             = Z8_XM6_REID_FLAG_CHECK_VTABLE |
                                 Z8_XM6_REID_FLAG_AUTO_STRIDE;
        req->task_id           = 0u;
        req->registry_dsp_va   = arena_dsp + Z8_XM6_C2_OFF_REG1_BLOB;
        req->runtime_obj_va    = rt_dsp;
        req->in_tensor_dsp_va  = arena_dsp + Z8_XM6_C2_OFF_REG1_IN;
        req->out_tensor_dsp_va = arena_dsp + Z8_XM6_C2_OFF_REG1_OUT;
        req->in_w              = 26u;
        req->in_h              = 416u;
        req->out_w             = 24u;
        req->out_h             = 384u;

        telem->ran_mask |= Z8_XM6_C2_BIT_REG1;
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_REG1_SUBMIT);

        err = c2p_submit_slot35_sync(hub, slot, req, req_dsp, resp, resp_dsp, &dt_us, &dsp_st, &cb_code);
        telem->reg1_us         = dt_us;
        telem->reg1_dsp_status = dsp_st;
        telem->reg1_status     = resp->status;
        telem->reg1_stage      = resp->step_stage;
        telem->reg1_rc         = resp->neupro_rc;
        telem->reg1_n_tasks    = resp->neupro_n_tasks;
        telem->reserved[Z8_XM6_C2_RES_REG1_CB_CODE] = cb_code;
        c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_REG1_RETURNED);

        if (err == C2P_ERR_OK) {
            c2p_dcache_civac(r1_out, 32768u);
            telem->reg1_out_crc32   = c2p_crc32(r1_out, Z8_XM6_C2_REG1_OUT_BYTES);
            telem->reg1_out_nonzero = c2p_count_not_sentinel(r1_out, Z8_XM6_C2_REG1_OUT_BYTES, 0x5Au);
            if (resp->magic == Z8_XM6_REID_RESP_MAGIC &&
                resp->status == Z8_XM6_REID_STATUS_OK &&
                resp->step_stage == 5u &&
                resp->neupro_rc == 0u &&
                resp->neupro_n_tasks == 4u) {
                telem->reg1_ok = 1u;
                telem->passed_mask |= Z8_XM6_C2_BIT_REG1;
            } else {
                telem->last_err = C2P_ERR_RESP_MISMATCH;
            }
            c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_REG1_CRC_DONE);
        } else {
            telem->last_err = err;
        }
    }

    telem->breaker_tripped = (uint8_t)__atomic_load_n(&slot->breaker, __ATOMIC_ACQUIRE);
    telem->probe_done      = 1u;
    c2p_sync_bc(arena, telem, slot, hub, Z8_XM6_C2_STEP_DONE);
    return 1;
}

int z8_xm6_c2_probe_run_once_if_armed(void) {
#if C2P_IMPL_ENABLED
    if (c2p_standby_quiesced()) {
        return 0;
    }
    const volatile z8_nf_ctrl_view_t *ctrl = c2p_nf_ctrl();
    if (!ctrl || ctrl->magic != Z8_NF_CTRL_MAGIC || ctrl->safe_bypass != 0u) {
        return 0;
    }

    volatile Z8AiHubState *hub = c2p_hub();
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC) {
        return 0;
    }
    Z8Xm6C2AsyncSlot *slot = c2p_slot_cached();
    if (!slot) return 0;

    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    c2p_try_drain_quarantine(hub, slot);
    if (__atomic_load_n(&slot->armed, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&slot->ran_once, __ATOMIC_ACQUIRE) != 0u) {
        return 0;
    }

    if (!z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_PROBE_RUN)) {
        return 0;
    }
    uint32_t start_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_PROBE,
                                 Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CORE2_HW,
                                 &start_epoch)) {
        z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_PROBE_RUN);
        return 0;
    }
    int rc = c2p_probe_run_once_locked(hub, slot, start_epoch);
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_PROBE);
    z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_PROBE_RUN);
    return rc;
#else
    return 0;
#endif
}

int z8_xm6_c2_get_arena_dsp_va(void **out_arena_va, uint32_t *out_arena_dsp_va) {
#if C2P_IMPL_ENABLED
    uintptr_t arena = c2p_get_arena_base();
    if (!arena) return -1;
    uint32_t dsp_va = 0u;
    uint8_t  win_id = 0u;
    if (!c2p_arm_to_dsp32((uint64_t)arena, Z8_XM6_CORE2_UNUSED_QDATA_BYTES, &dsp_va, &win_id)) {
        return -2;
    }
    if (out_arena_va)     *out_arena_va     = (void *)arena;
    if (out_arena_dsp_va) *out_arena_dsp_va = dsp_va;
    return 0;
#else
    (void)out_arena_va; (void)out_arena_dsp_va;
    return -1;
#endif
}

/* What the first request after a start of the accelerator has to ask for. */
#define C2P_FIRST_FLAGS (Z8_XM6_REID_FLAG_INIT_RT | Z8_XM6_REID_FLAG_INIT_DEV)

/*
 * XM6 Core 2 is about to start: called right before every Slot 29 request of
 * the stock firmware, at power-on and after standby, playback and a change
 * between photo and video.  The core has lost its registers, while the runtime
 * object lies in DRAM and is still there, even after off and on.  Taken for a
 * live one it keeps the next request from initialising the device, which then
 * fails with INIT_REG and trips the breaker.  So the object goes, and with it
 * what a failure of the life before has left behind.
 */
static int c2p_has_active_c2_tx(volatile Z8AiResGuardState *rg, const Z8Xm6C2AsyncSlot *slot) {
    if (rg) {
        if (__atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_DISPATCH], __ATOMIC_SEQ_CST) != 0u ||
            __atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_PROBE], __ATOMIC_SEQ_CST) != 0u ||
            __atomic_load_n(&rg->c2_active_slot35_seq, __ATOMIC_SEQ_CST) != 0u) {
            return 1;
        }
    }
    if (slot && __atomic_load_n(&slot->req_in_flight, __ATOMIC_SEQ_CST) != 0u) {
        if (!rg || !z8_ai_rg_c2_is_quarantined(rg)) {
            return 1;
        }
    }
    return 0;
}

C2P_FV_SEC
void z8_xm6_c2_on_core2_start(void) {
#if C2P_IMPL_ENABLED
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    volatile Z8AiHubState *hub = c2p_hub();
    Z8Xm6C2AsyncSlot *slot = (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC)
                           ? c2p_slot_cached() : (Z8Xm6C2AsyncSlot *)0;

    /* 1. Publish atomic Core 2 cold-start epoch bump FIRST (zero LL/SC, SeqCst) so any
     *    in-flight CPU1 Slot 35 / Slot 36 waiter immediately detects the reset and aborts
     *    cleanly instead of hanging or consuming zeroed resp/runtime state. */
    uint32_t next_ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) + 1u;
    if (next_ep == 0u) next_ep = 1u;
    __atomic_store_n(&rg->m1_model_epoch, next_ep, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();

    /* 2. Acquire CPU2 CvAlgorithmService Core 2 Bakery slot (Z8_AI_C2_PART_M1) with a
     *    short bounded wait so an active CPU1 transaction finishes its epoch-abort exit
     *    before we zero rt_buf (arena+0x200) or reset c2_active_slot35_seq. */
    int locked = z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_M1);
    if (!locked) {
        uint64_t t0 = c2p_now_us();
        for (uint32_t sp = 0u; sp < 4096u && !locked; ++sp) {
            z8_rg_yield();
            locked = z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_M1);
            uint64_t now = c2p_now_us();
            if (now >= t0 && (now - t0) >= UINT64_C(2000)) break;
        }
        for (uint32_t m = 0u; m < 8u && !locked; ++m) {
            c2p_dly_tsk(1u);
            locked = z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_M1);
        }
    }
    if (!locked) {
        /* CPU1 still holds Core 2 dispatch/probe lock: do NOT mutate rt_buf or
         * c2_active_slot35_seq underneath it; the bumped m1_model_epoch causes CPU1
         * to zero rt_buf and bail out cleanly on its own locked exit path. */
        return;
    }

    if (!c2p_has_active_c2_tx(rg, slot)) {
        uintptr_t arena = c2p_get_arena_base();
        if (arena) {
            uint8_t *rt_buf = (uint8_t *)(arena + Z8_XM6_C2_OFF_RT_OBJ);
            c2p_dcache_civac(rt_buf, 256u);
            if (*(const volatile uint32_t *)rt_buf == Z8_ELF2_CNNHARUNTIME_VTABLE_VA) {
                c2p_zero_bytes(rt_buf, 256u);
                c2p_dcache_civac(rt_buf, 256u);
            }
        }
        if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
            z8_ai_rg_on_core2_slot29_reset(hub);
        }
    }
    z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_M1);
#endif
}

C2P_FV_SEC
int z8_xm6_c2_dispatch_neupro_registry(
    uint32_t reg_dsp_va,
    uint32_t in_dsp_va,
    uint32_t out_dsp_va,
    uint32_t in_w,
    uint32_t in_h,
    uint32_t out_w,
    uint32_t out_h
) {
#if C2P_IMPL_ENABLED
    if (reg_dsp_va == 0u || in_dsp_va == 0u || out_dsp_va == 0u) {
        return -1;
    }
    if (c2p_standby_quiesced()) {
        return -2;
    }
    volatile Z8AiHubState *hub = c2p_hub();
    if (!hub || __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) != Z8_AI_HUB_MAGIC) {
        return -3;
    }
    Z8Xm6C2AsyncSlot *slot = c2p_slot_cached();
    if (!slot) {
        return -3;
    }

    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    c2p_try_drain_quarantine(hub, slot);
    if (__atomic_load_n(&hub->router_breaker_tripped, __ATOMIC_ACQUIRE) != 0u) {
        return -3;
    }
    if (z8_ai_rg_c2_is_quarantined(rg) ||
        __atomic_load_n(&slot->breaker, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&slot->armed, __ATOMIC_ACQUIRE) != 0u) {
        return -4;
    }

    if (!z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_DISPATCH)) {
        return -4;
    }
    uint32_t start_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_DISPATCH,
                                 Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CORE2_HW,
                                 &start_epoch)) {
        z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);
        return -4;
    }
    if (__atomic_load_n(&slot->req_in_flight, __ATOMIC_SEQ_CST) != 0u ||
        z8_ai_rg_c2_is_quarantined(rg)) {
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_DISPATCH);
        z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);
        return -4;
    }

    int rc = 0;
    uint32_t c2_start_ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    if (!c2p_core2_hw_online_idle()) {
        rc = -5;
        goto out;
    }

    uintptr_t arena = c2p_get_arena_base();
    if (!arena) {
        rc = -6;
        goto out;
    }
    uint32_t arena_dsp = 0u;
    uint8_t  win_id    = 0u;
    if (!c2p_arm_to_dsp32((uint64_t)arena, Z8_XM6_CORE2_UNUSED_QDATA_BYTES, &arena_dsp, &win_id)) {
        rc = -7;
        goto out;
    }

    Z8Xm6ReidReq  *req  = (Z8Xm6ReidReq  *)(arena + Z8_XM6_C2_OFF_REQ);
    Z8Xm6ReidResp *resp = (Z8Xm6ReidResp *)(arena + Z8_XM6_C2_OFF_RESP);
    uint32_t req_dsp    = arena_dsp + Z8_XM6_C2_OFF_REQ;
    uint32_t resp_dsp   = arena_dsp + Z8_XM6_C2_OFF_RESP;
    uint32_t rt_dsp     = arena_dsp + Z8_XM6_C2_OFF_RT_OBJ;

    /* Check persistent CNNHARuntime vtable at arena+0x200 */
    uint8_t *rt_buf = (uint8_t *)(arena + Z8_XM6_C2_OFF_RT_OBJ);
    c2p_dcache_civac(rt_buf, 256u);
    uint32_t rt_vptr = *(const volatile uint32_t *)rt_buf;
    uint32_t flags   = Z8_XM6_REID_FLAG_CHECK_VTABLE | Z8_XM6_REID_FLAG_AUTO_STRIDE;
    if (rt_vptr != Z8_ELF2_CNNHARUNTIME_VTABLE_VA) {
        c2p_zero_bytes(rt_buf, 256u);
        c2p_dcache_civac(rt_buf, 256u);
        flags |= C2P_FIRST_FLAGS;
    }

    c2p_zero_bytes(req, (uint32_t)sizeof(*req));
    req->magic             = Z8_XM6_REID_REQ_MAGIC;
    req->version           = Z8_XM6_REID_ABI_VERSION;
    req->opcode            = (uint16_t)Z8_XM6_REID_OP_RUN_NEUPRO_TASK;
    slot->run_entries++;
    req->nonce             = C2P_PING_NONCE ^ slot->run_entries;
    req->flags             = flags;
    req->task_id           = 0u;
    req->registry_dsp_va   = reg_dsp_va;
    req->runtime_obj_va    = rt_dsp;
    req->in_tensor_dsp_va  = in_dsp_va;
    req->out_tensor_dsp_va = out_dsp_va;
    req->in_w              = (uint16_t)in_w;
    req->in_h              = (uint16_t)in_h;
    req->out_w             = (uint16_t)out_w;
    req->out_h             = (uint16_t)out_h;

    if (__atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != c2_start_ep) {
        c2p_zero_bytes(rt_buf, 256u);
        c2p_dcache_civac(rt_buf, 256u);
        rc = -5;
        goto out;
    }

    uint32_t dt_us = 0u, dsp_st = 0xDEADBEEFu, cb_code = 0u;
    uint32_t err = c2p_submit_slot35_sync(
        hub, slot, req, req_dsp, resp, resp_dsp, &dt_us, &dsp_st, &cb_code
    );
    if (__atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != c2_start_ep) {
        c2p_zero_bytes(rt_buf, 256u);
        c2p_dcache_civac(rt_buf, 256u);
        rc = -5;
        goto out;
    }
    if (err == C2P_ERR_DSP_STATUS && dsp_st == Z8_XM6_REID_ERR_NEUPRO_INIT_REG &&
        (flags & C2P_FIRST_FLAGS) == 0u) {
        /* The device is not initialised after all: once more, from the start. */
        __atomic_store_n(&slot->breaker, 0u, __ATOMIC_RELEASE);
        c2p_zero_bytes(rt_buf, 256u);
        c2p_dcache_civac(rt_buf, 256u);
        req->flags = flags | C2P_FIRST_FLAGS;
        err = c2p_submit_slot35_sync(
            hub, slot, req, req_dsp, resp, resp_dsp, &dt_us, &dsp_st, &cb_code
        );
        if (__atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != c2_start_ep) {
            c2p_zero_bytes(rt_buf, 256u);
            c2p_dcache_civac(rt_buf, 256u);
            rc = -5;
            goto out;
        }
    }
    if (__atomic_load_n(&slot->breaker, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&hub->router_breaker_tripped, 1u, __ATOMIC_RELEASE);
    }
    if (err != C2P_ERR_OK) {
        rc = -(int)(10u + err);
        goto out;
    }
    if (!z8_ai_rg_epoch_fresh(hub, start_epoch)) {
        uint32_t sd = __atomic_load_n(&rg->stale_result_dropped, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
        rc = -21;
        goto out;
    }
    if (resp->magic != Z8_XM6_REID_RESP_MAGIC ||
        resp->status != Z8_XM6_REID_STATUS_OK ||
        resp->step_stage != 5u ||
        resp->neupro_rc != 0u) {
        rc = -20;
        goto out;
    }
    rc = 0;

out:
    /* Never unconditionally clear quarantine or C2_LEASE on timeout!
     * z8_ai_rg_release_reader clears ONLY OWN_C2_DISPATCH; if timeout entered
     * quarantine, rg->c2_quarantine_active == 1 stays held until late cb + idle. */
    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_DISPATCH);
    z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);
    return rc;
#else
    (void)reg_dsp_va; (void)in_dsp_va; (void)out_dsp_va;
    (void)in_w; (void)in_h; (void)out_w; (void)out_h;
    return -1;
#endif
}

C2P_C2HD_SEC
static int c2p_submit_custom_slot_sync(
    uint32_t  slot_id,
    uint64_t  in_param,
    uint64_t  out_param,
    void     *req_arm_va,
    uint32_t  req_bytes,
    void     *resp_arm_va,
    uint32_t  resp_bytes,
    uint32_t *out_us,
    uint32_t *out_dsp_status
) {
#if C2P_IMPL_ENABLED
    if (out_us) *out_us = 0u;
    if (out_dsp_status) *out_dsp_status = 0xDEADBEEFu;
    if (c2p_standby_quiesced()) return -2;

    volatile Z8AiHubState *hub = c2p_hub();
    if (!hub || __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) != Z8_AI_HUB_MAGIC) return -3;
    Z8Xm6C2AsyncSlot *slot = c2p_slot_cached();
    if (!slot) return -3;

    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    c2p_try_drain_quarantine(hub, slot);
    if (__atomic_load_n(&hub->router_breaker_tripped, __ATOMIC_ACQUIRE) != 0u ||
        z8_ai_rg_c2_is_quarantined(rg) ||
        __atomic_load_n(&slot->breaker, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&slot->armed, __ATOMIC_ACQUIRE) != 0u) {
        return -4;
    }

    if (!z8_ai_rg_c2_trylock(rg, Z8_AI_C2_PART_DISPATCH)) return -4;
    uint32_t start_epoch = 0u;
    if (!z8_ai_rg_acquire_reader(hub, Z8_AI_OWN_C2_DISPATCH, Z8_AI_RFLAG_CORE2_HW, &start_epoch)) {
        z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);
        return slot_id == 29u ? Z8_AI_C2_SLOT29_DEFERRED : -4;
    }
    if (__atomic_load_n(&slot->req_in_flight, __ATOMIC_SEQ_CST) != 0u ||
        z8_ai_rg_c2_is_quarantined(rg)) {
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_DISPATCH);
        z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);
        return -4;
    }
    if (!c2p_core2_hw_online_idle()) {
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_DISPATCH);
        z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);
        return -5;
    }

    uint32_t m1_ep0 = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST);
    uint32_t my_seq = z8_ai_rg_next_c2_seq(rg);
    if (resp_arm_va && resp_bytes) {
        c2p_zero_bytes(resp_arm_va, resp_bytes);
        c2p_dcache_civac(resp_arm_va, resp_bytes);
    }
    if (req_arm_va && req_bytes) {
        c2p_dcache_civac(req_arm_va, req_bytes);
    }

    c2p_zero_bytes(&slot->dsp_req, (uint32_t)sizeof(slot->dsp_req));
    slot->dsp_req.core_id    = Z8_XM6_CORE2_ID;
    slot->dsp_req.slot_id    = slot_id;
    slot->dsp_req.in_param   = in_param;
    slot->dsp_req.out_param  = out_param;
    slot->dsp_req.channel    = 0u;
    slot->dsp_req.callback   = c2p_done_cb;
    slot->dsp_req.dsp_status = 0xDEADBEEFu;

    __atomic_store_n(&slot->cb_code, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->active_seq, my_seq, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->done_flag, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->req_in_flight, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->c2_active_slot35_seq, my_seq, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();

    if (__atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != m1_ep0) {
        __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot->active_seq, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->req_in_flight, 0u, __ATOMIC_SEQ_CST);
        z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_DISPATCH);
        z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);
        return -5;
    }

    uint64_t t0 = c2p_now_us();
    c2p_submit_async_raw(&slot->dsp_req);

    uint64_t budget_us = (uint64_t)C2P_TIMEOUT_MS * UINT64_C(1000);
    uint32_t iters = 0u;
    int reset_aborted = 0;
    while (__atomic_load_n(&slot->done_flag, __ATOMIC_SEQ_CST) == 0u) {
        if (__atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != m1_ep0) {
            reset_aborted = 1;
            break;
        }
        uint64_t now = c2p_now_us();
        if ((now >= t0 && (now - t0) >= budget_us) || iters >= C2P_TIMEOUT_MS) break;
        c2p_dly_tsk(1u);
        iters++;
    }

    uint64_t t1 = c2p_now_us();
    if (out_us) *out_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;

    int rc = 0;
    if (reset_aborted || __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) != m1_ep0) {
        __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&slot->done_flag, __ATOMIC_SEQ_CST) == 0u) {
            c2p_cancel_async_raw(&slot->dsp_req);
        }
        __atomic_store_n(&slot->active_seq, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->req_in_flight, 0u, __ATOMIC_SEQ_CST);
        rc = -5;
    } else if (__atomic_load_n(&slot->done_flag, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
        (void)c2p_wait_mailbox_idle_bounded(2000u);
        uint32_t dsp_st = slot->dsp_req.dsp_status;
        if (out_dsp_status) *out_dsp_status = dsp_st;
        if (resp_arm_va && resp_bytes) c2p_dcache_civac(resp_arm_va, resp_bytes);
        rc = (dsp_st == 0u) ? 0 : -15;
    } else {
        c2p_cancel_async_raw(&slot->dsp_req);
        z8_ai_rg_c2_enter_quarantine(hub, rg, my_seq, 1);
        __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot->breaker, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&hub->router_breaker_tripped, 1u, __ATOMIC_RELEASE);
        rc = -14;
    }

    z8_ai_rg_release_reader(hub, Z8_AI_OWN_C2_DISPATCH);
    z8_ai_rg_c2_unlock(rg, Z8_AI_C2_PART_DISPATCH);
    return rc;
#else
    (void)slot_id; (void)in_param; (void)out_param; (void)req_arm_va; (void)req_bytes;
    (void)resp_arm_va; (void)resp_bytes; (void)out_us; (void)out_dsp_status;
    return -1;
#endif
}

C2P_C2HD_SEC
int z8_xm6_c2_submit_slot36_sync(
    uint32_t  req_dsp_va,
    uint32_t  resp_dsp_va,
    void     *req_arm_va,
    void     *resp_arm_va,
    uint32_t *out_us,
    uint32_t *out_dsp_status
) {
    if (!req_dsp_va || !resp_dsp_va || !req_arm_va || !resp_arm_va) return -1;
    return c2p_submit_custom_slot_sync(
        36u, (uint64_t)req_dsp_va, (uint64_t)resp_dsp_va,
        req_arm_va, 64u, resp_arm_va, 448u, out_us, out_dsp_status
    );
}

C2P_C2HD_SEC
int z8_xm6_c2_submit_slot29_sync(
    uint64_t  s29_in_param_arm_va,
    uint32_t *out_us,
    uint32_t *out_dsp_status
) {
    if (!s29_in_param_arm_va) return -1;
    return c2p_submit_custom_slot_sync(
        29u, s29_in_param_arm_va, 0ULL,
        (void *)(uintptr_t)s29_in_param_arm_va, 0x48u,
        (void *)0, 0u, out_us, out_dsp_status
    );
}
