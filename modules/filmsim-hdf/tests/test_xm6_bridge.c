/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan + UBSan Acceptance Test Suite for Nikon Z8 C3.11 EL1 ARM64 <-> CEVA-XM6 Bridge.
 *
 * Mocks Z8 C3.11 ROM entry points (0x40c909a8, 0x40c90bec, 0x40cb6d50, 0x40cb6d0c,
 * 0x40cb6b50, 0x40d2b9c8, 0x40187b00) and dispatches real 32-bit DSP IOMMU VAs into the
 * actual CEVA-XM6 reference kernels:
 *   - Slot 39/40: zf_grain_xm6_run()     (v71r5-xm6-dsp-kit/sim_harness/zf_grain_xm6_ref.c)
 *   - Slot 41:    ricoh_hdf_xm6_v2_run() (v71r5-xm6-hdf-kit/sim_harness/ricoh_hdf_xm6_v2.c)
 *
 * Coverage:
 *   (a) QEMU state!=2 / loader_fault!=0 / fw_loaded==0 / xm6_mode=ARM_ONLY zero-latency NEON fallback
 *   (b) 0x0c4..0x0cb CPU alias stripping + >=0x08c0000000 IOMMU OOB rejection + cross-window rejection
 *       + chunked <= 512 KiB 0x40d2b9c8 D-Cache maintenance
 *   (c) Async polling, enqueue-fail, BAD_PARAM, timeout -> 0x40c90bec cancel -> one-shot circuit breaker
 *       -> pristine source atomic ARM NEON fallback -> Z8_FS_OP_XM6_RESET_BREAKER recovery
 *       + Stage-2 dirty rollback telemetry & stuck req_in_flight protection
 *   (d) Still Out-Of-Place (src -> shadow) HDF + In-Place Grain chaining 0-diff vs ARM NEON
 *       (full-frame NV16, multi-strip width > 1024, Grain-only Y-only, cropped/right-padded ROI,
 *        partial multi-plane fallback with SMALL-before-MEDIUM analysis_index)
 *   (e) Live Mode 2 NV12 HDF (Slot 41 LIVE_256_YC, 1024x680 & 1024x682) pre-clean + post-invalidate 0-diff
 *       + end-to-end filmsim_runtime triple-buffer & timeout skip-1-frame recovery
 *   (f) Z8_FS_OP_XM6_DIAG 4/4 (Grain EXACT, Grain SHARP, HDF STILL, HDF LIVE) diff_bytes == 0
 *       (real ZF_GRAIN.BIN + synthetic maps), no-HW safe ran_mask == 0, OOB sentinel, stopped/suspended guard
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "z8_photo_perf_telem.h"

/* Include filmsim_runtime.c directly under FILMSIM_HOST_TEST so we exercise the exact
 * production runtime context, service calls, and Live Mode 2 worker step with zero edits
 * to production headers. */
#define FILMSIM_HOST_TEST_MOCK_IPC 1
#include "../src/runtime/filmsim_runtime.c"

/* Include CEVA-XM6 FilmGrain reference header (no naming collisions with z8_xm6_bridge.h) */
#include "zf_grain_xm6_ref.h"
#include "z8_zf_grain.h"

/* Declare z8_hdf_live_nv12_1024 / 1280 directly to avoid z8_hdf.h vs z8_filmsim_abi.h enum name collision */
extern int z8_hdf_live_nv12_1024(uint8_t *y, uint32_t y_stride,
                                 uint8_t *c, uint32_t c_stride,
                                 uint32_t height, uint32_t level,
                                 uint32_t monochrome,
                                 int (*cancelled)(void *), void *cancel_ctx,
                                 void *workspace, size_t workspace_bytes);
extern int z8_hdf_live_nv12_1024_ex(uint8_t *y, uint32_t y_stride,
                                    uint8_t *c, uint32_t c_stride,
                                    uint32_t height, uint32_t level,
                                    uint32_t style, uint32_t monochrome,
                                    int (*cancelled)(void *), void *cancel_ctx,
                                    void *workspace, size_t workspace_bytes);
extern int z8_hdf_live_nv12_1280(uint8_t *y, uint32_t y_stride,
                                 uint8_t *c, uint32_t c_stride,
                                 uint32_t height, uint32_t level,
                                 uint32_t monochrome,
                                 int (*cancelled)(void *), void *cancel_ctx,
                                 void *workspace, size_t workspace_bytes);
extern int z8_hdf_live_nv12_1280_ex(uint8_t *y, uint32_t y_stride,
                                    uint8_t *c, uint32_t c_stride,
                                    uint32_t height, uint32_t level,
                                    uint32_t style, uint32_t monochrome,
                                    int (*cancelled)(void *), void *cancel_ctx,
                                    void *workspace, size_t workspace_bytes);
#include "../src/photo/z8_native_photo_platform.h"

/* Strong host mocks overriding weak live_ipc_service_call / v71r7_lut_ipc_service_call
 * in filmsim_runtime.c to verify unified slots.state 32..79 dispatch. */
static uint32_t g_mock_lp_last_op = 0U;
static int      g_mock_lp_rc = 0;
static uint32_t g_mock_lp_resp_magic = Z8_LP_SLOTS_TUNNEL_MAGIC;
static uint32_t g_mock_lt_last_op = 0U;
static int      g_mock_lt_rc = 0;
static uint32_t g_mock_lt_resp_magic = Z8_LUT_SLOTS_TUNNEL_MAGIC;

int live_ipc_service_call(uint32_t raw_op, const void *req, uint32_t req_bytes,
                          void *resp, uint32_t *resp_bytes)
{
    (void)req;
    (void)req_bytes;
    g_mock_lp_last_op = raw_op;
    if (g_mock_lp_rc != 0) {
        if (resp_bytes) *resp_bytes = 0U;
        return g_mock_lp_rc;
    }
    if (resp && resp_bytes && *resp_bytes >= 8U) {
        uint32_t hdr[2] = { g_mock_lp_resp_magic, raw_op };
        memcpy(resp, hdr, sizeof(hdr));
        *resp_bytes = (uint32_t)sizeof(hdr);
    } else if (resp_bytes) {
        *resp_bytes = 0U;
    }
    return 0;
}

int v71r7_lut_ipc_service_call(uint32_t raw_op, const void *req, uint32_t req_bytes,
                               void *resp, uint32_t *resp_bytes)
{
    (void)req;
    (void)req_bytes;
    g_mock_lt_last_op = raw_op;
    if (g_mock_lt_rc != 0) {
        if (resp_bytes) *resp_bytes = 0U;
        return g_mock_lt_rc;
    }
    if (resp && resp_bytes && *resp_bytes >= 8U) {
        uint32_t hdr[2] = { g_mock_lt_resp_magic, raw_op };
        memcpy(resp, hdr, sizeof(hdr));
        *resp_bytes = (uint32_t)sizeof(hdr);
    } else if (resp_bytes) {
        *resp_bytes = 0U;
    }
    return 0;
}

/* Exact binary-compatible prototype for CEVA-XM6 Ricoh HDF v2 reference kernel
 * (compiled as separate TU from v71r5-xm6-hdf-kit/sim_harness/ricoh_hdf_xm6_v2.c). */
typedef struct {
    void *ctx;
    void (*dma_1d_ext_to_idm)(void *ctx, void *idm_dst, uint64_t ext_src_addr, uint32_t bytes);
    void (*dma_1d_idm_to_ext)(void *ctx, uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes);
    void (*dma_2d_ext_to_idm)(void *ctx, void *idm_dst, uint32_t idm_stride,
                              uint64_t ext_src_addr, uint32_t ext_stride,
                              uint32_t width_bytes, uint32_t height_rows);
    void (*dma_2d_idm_to_ext)(void *ctx, uint64_t ext_dst_addr, uint32_t ext_stride,
                              const void *idm_src, uint32_t idm_stride,
                              uint32_t width_bytes, uint32_t height_rows);
} HostHdfDmaOps;

extern int32_t ricoh_hdf_xm6_v2_run(const Z8Xm6HdfIn *in,
                                    const Z8Xm6ImageParam *out,
                                    void *idm_workspace,
                                    size_t idm_workspace_bytes,
                                    void *ext_workspace,
                                    size_t ext_workspace_bytes,
                                    const HostHdfDmaOps *dma_ops,
                                    void *profile);

_Static_assert(sizeof(Z8Xm6ImageParam) == sizeof(tagDSPImageParam), "ImageParam ABI");
_Static_assert(sizeof(Z8Xm6GrainIn) == sizeof(TFilmGrainInputParam), "GrainIn ABI");
_Static_assert(sizeof(Z8Xm6HdfIn) == 0x60U, "HdfIn ABI");

/* ============================================================================
 * Host Runtime Stubs Required by filmsim_runtime.c under -DFILMSIM_HOST_TEST
 * ============================================================================ */

static _Atomic(void *) g_ctx_slot = NULL;
static char            g_card_drive = 'A';
static int             g_module_loaded = 1;
static uint32_t        g_active_pc_sel = 0U;
static const char     *g_zf_grain_host_path = NULL;
static uint64_t        g_plat_clock_us = 1000000ULL;

/* Host-backed Class 0x24 simulated DRAM pool (placed in Core 0 IOMMU window 0x2c) */
#define HOST_DRAM_SIZE         (16U * 1024U * 1024U) /* 16 MiB */
#define HOST_DRAM_DMA_BASE     UINT64_C(0x0840000000)
#define HOST_DRAM_DSP_BASE     UINT32_C(0x80000000)

static uint8_t *g_host_dram = NULL;
static uint32_t g_host_dram_bump = 0U;
static int      g_plat_alloc_force_oob = 0;

void *filmsim_host_alloc(uint32_t bytes)
{
    void *p = NULL;
    if (posix_memalign(&p, 64U, bytes ? bytes : 64U) != 0) {
        return NULL;
    }
    memset(p, 0, bytes ? bytes : 64U);
    return p;
}

void filmsim_host_free(void *ptr)
{
    free(ptr);
}

static void (*g_host_sleep_cb)(uint32_t ms) = NULL;

void filmsim_host_sleep_ms(uint32_t ms)
{
    g_plat_clock_us += (uint64_t)ms * 1000ULL;
    if (g_host_sleep_cb) {
        g_host_sleep_cb(ms);
    }
}

char filmsim_host_card_drive(void)
{
    return g_card_drive;
}

int filmsim_host_module_loaded(void)
{
    return g_module_loaded;
}

int filmsim_host_bus_read(Z8FilmSimConfig *out_cfg, uint64_t *out_corr)
{
    (void)out_cfg;
    (void)out_corr;
    return 0;
}

uint32_t filmsim_host_read_pc_sel(void)
{
    return g_active_pc_sel;
}

int filmsim_host_read_sc_recipe(uint32_t sc_index, Z8Np3Recipe *out)
{
    (void)sc_index;
    (void)out;
    return 0;
}

_Atomic(void *) *live_ui_filmsim_context_slot(void)
{
    return &g_ctx_slot;
}

int la_native_cpu2_start(struct la_native_task *t, void (*fn)(void *), void *arg,
                         void *stack, uint32_t bytes, uint32_t prio)
{
    (void)fn;
    (void)arg;
    (void)stack;
    (void)bytes;
    (void)prio;
    if (t) {
        t->id = 1;
        t->native_error = 0;
        t->phase = 1U;
    }
    return 1;
}

void la_native_yield(void)
{
}

static uint32_t g_mock_live_status = LIVE_REQUESTED;

uint32_t live_status(void)
{
    return g_mock_live_status;
}

static int g_mock_post_roll_active = 0;

int live_runtime_post_roll_active(void)
{
    return g_mock_post_roll_active;
}

/* Host file ops serving real ZF_GRAIN.BIN when requested */
static FILE *g_host_fds[8];

static int host_file_open_read(void *opaque, const char *path, int *fd_out)
{
    (void)opaque;
    if (!path || !fd_out || !g_zf_grain_host_path) {
        return 0;
    }
    if (!strstr(path, "ZF_GRAIN.BIN")) {
        return 0;
    }
    FILE *f = fopen(g_zf_grain_host_path, "rb");
    if (!f) {
        return 0;
    }
    for (int i = 1; i < 8; ++i) {
        if (!g_host_fds[i]) {
            g_host_fds[i] = f;
            *fd_out = i;
            return 1;
        }
    }
    fclose(f);
    return 0;
}

static int host_file_read(void *opaque, int fd, void *buf, size_t n, size_t *got)
{
    (void)opaque;
    if (fd <= 0 || fd >= 8 || !g_host_fds[fd] || !buf || !got) {
        return 0;
    }
    *got = fread(buf, 1U, n, g_host_fds[fd]);
    return 1;
}

static int host_file_close(void *opaque, int fd)
{
    (void)opaque;
    if (fd > 0 && fd < 8 && g_host_fds[fd]) {
        fclose(g_host_fds[fd]);
        g_host_fds[fd] = NULL;
    }
    return 1;
}

void live_native_file_ops(live_file_ops *ops, live_native_file_context *ctx)
{
    memset(ops, 0, sizeof(*ops));
    if (ctx) {
        memset(ctx, 0, sizeof(*ctx));
    }
    ops->opaque = ctx;
    ops->open_read = host_file_open_read;
    ops->read = host_file_read;
    ops->close = host_file_close;
}

int z8_fs_plat_pool_valid(void)
{
    return 1;
}

int z8_fs_plat_alloc_class24(uint32_t requested, struct z8_nfsp_allocation *out)
{
    if (!out || !requested || !g_host_dram) {
        return 0;
    }
    uint32_t aligned_req = (requested + 511U) & ~511U;
    uint32_t off = (g_host_dram_bump + 511U) & ~511U;
    if (off + aligned_req > HOST_DRAM_SIZE) {
        return 0;
    }
    g_host_dram_bump = off + aligned_req;
    memset(out, 0, sizeof(*out));
    out->handle = (void *)(uintptr_t)(0x24000000U + off);
    out->cpu    = g_host_dram + off;
    out->dma    = (g_plat_alloc_force_oob ? UINT64_C(0x08c0000000) : HOST_DRAM_DMA_BASE) + off;
    out->actual = aligned_req;
    out->used   = 0U;
    return 1;
}

int z8_fs_plat_alloc_class24_xm6(uint32_t requested, struct z8_nfsp_allocation *out)
{
    return z8_fs_plat_alloc_class24(requested, out);
}

void z8_fs_plat_release_class24(struct z8_nfsp_allocation *blk)
{
    if (blk) {
        memset(blk, 0, sizeof(*blk));
    }
}

int z8_fs_plat_clean_dcache(uint8_t *cpu, uint32_t bytes)
{
    (void)cpu;
    (void)bytes;
    return 1;
}

uint64_t z8_fs_plat_time_us(void)
{
    g_plat_clock_us += 10ULL;
    return g_plat_clock_us;
}

void z8_nfsp_v66_ops(struct z8_nfsp_ops *ops)
{
    memset(ops, 0, sizeof(*ops));
    ops->time_us = NULL;
}

/* ============================================================================
 * Comprehensive Mock Z8 C3.11 CEVA-XM6 Core 0 + IOMMU + D-Cache Harness
 * ============================================================================ */

typedef struct {
    uint64_t arm_base;
    uint32_t win_size;
    uint32_t dsp_base;
    uint8_t *host_backing;
    uint32_t host_cap;
} MockWin;

typedef struct {
    void    *addr;
    uint32_t bytes;
    uint32_t after_submits;
} DcacheLogEntry;

typedef enum {
    MOCK_DSP_RUN_REAL = 0,       /* Invoke real zf_grain_xm6_run / ricoh_hdf_xm6_v2_run */
    MOCK_DSP_ENQUEUE_FAIL,       /* Synchronous 0x10000000 callback (queue full) */
    MOCK_DSP_BAD_PARAM,          /* 0x10000001 callback (parameter reject) */
    MOCK_DSP_TIMEOUT_CANCEL_OK,  /* Hang until 0x40c90bec cancel, then retire callback */
    MOCK_DSP_TIMEOUT_STUCK,      /* Hang forever even after cancel (req_in_flight stays 1) */
} MockDspBehavior;

typedef struct {
    uint32_t core0_state;
    uint8_t  loader_fault;
    uint8_t  fw_loaded;

    MockWin  wins[8]; /* Indexed by (win - 0x28), covering 0x28..0x2f */

    MockDspBehavior behavior;
    MockDspBehavior slot39_override; /* Optional per-slot override (0 = use behavior) */
    int             use_slot39_override;
    uint32_t        async_delay_ticks; /* 0 = sync callback; >0 = complete after N sleep_ms(1) */
    uint32_t        async_delay_yields; /* >0 = complete after N sleep_ms(0) cooperative yields */
    uint32_t        async_delay_us;    /* >0 = complete when clock_us advances by N us after submit */
    uint32_t        dly0_sleep_us;     /* Simulated TOPPERS dly_tsk(0) sub-tick sleep (0 = no-op) */
    int             scribble_dst_on_timeout;

    /* Pending async request state */
    Z8Xm6DspReq    *pending_req;
    uint32_t        pending_ticks_left;
    uint32_t        pending_yields_left;
    uint64_t        pending_complete_at_us;
    uint32_t        pending_result_status;

    /* Mailbox simulation (0x0a02e7eed0[0..3]):
     *   mailbox_forced_busy: 1 -> always non-idle
     *   mailbox_post_cb_busy_polls: >0 -> stays non-idle for N read_mailbox_words calls after callback */
    int             mailbox_forced_busy;
    uint32_t        mailbox_post_cb_busy_polls;
    uint32_t        mailbox_busy_countdown;
    uint32_t        mailbox_read_calls;
    int             alloc_force_fail;

    /* Telemetry & verification counters */
    uint64_t        clock_us;
    uint32_t        submit_calls;
    uint32_t        sync_submit_calls;
    uint32_t        alloc_calls;
    uint32_t        cancel_calls;
    uint32_t        sleep_calls;
    uint32_t        yield_calls;
    uint32_t        time_us_calls;
    int             static_clock;
    uint32_t        slot39_calls;
    uint32_t        slot41_calls;
    uint32_t        ext_work_zero_violations;
    uint32_t        dcache_calls;
    uint32_t        dcache_max_chunk_seen;
    uint32_t        dcache_unaligned_violations;
    uint32_t        dcache_oversize_violations;
    DcacheLogEntry  dcache_log[256];
    uint32_t        dcache_log_count;
    /* Optional: release b->xm6_busy (and optional mailbox_forced_busy) after N sleep_ms calls */
    struct z8_xm6_bridge *release_busy_bridge;
    uint32_t        release_busy_after_sleeps;
    int             clear_mbox_busy_on_release;
    /* Optional: set pool_suspended=1 after N sleep_ms calls (tests 350ms early-cancel) */
    struct z8_xm6_bridge *suspend_pool_bridge;
    uint32_t        suspend_pool_after_sleeps;

    /* Dedicated XM6 Core 0 IDM (192 KiB) & fallback EXT (512 KiB) scratch arenas */
    uint8_t        *idm_ws;
    uint8_t        *ext_ws;
    uint8_t        *active_ext_ws_host;
    uint32_t        active_ext_ws_bytes;

    /* V71.7-r12 wire inspection snapshot captured on Slot 41 / Slot 39 dispatch */
    Z8Xm6HdfIn      last_hdf_in;
    Z8Xm6ImageParam last_hdf_out;
    Z8Xm6GrainIn    last_grain_in;

    /* V71.7-r19 Still interleaving test hook: simulate waiting Live/Layer 0 thread */
    struct z8_xm6_bridge *interleave_bridge;
    void          (*interleave_on_yield)(void *user_ctx);
    void           *interleave_user_ctx;
    int             interleave_armed;
    int             interleave_waiter_added;
    uint32_t        interleave_triggers;
} MockXm6Env;

static void mock_env_init(MockXm6Env *e)
{
    memset(e, 0, sizeof(*e));
    e->core0_state  = 2U;
    e->loader_fault = 0U;
    e->fw_loaded    = 1U;
    e->clock_us     = 500000ULL;

    /* Exact Z8 C3.11 Core 0 default windows 0x2a..0x2f (0x28 & 0x29 bind host heap structs) */
    /* 0x2a: 0x0a00000000 .. 0x0a0fffffff (256 MiB) -> DSP 0x50000000 */
    e->wins[2] = (MockWin){ UINT64_C(0x0a00000000), 0x10000000U, 0x50000000U, NULL, 0U };
    /* 0x2b: 0x0a10000000 .. 0x0a1fffffff (256 MiB) -> DSP 0x60000000 */
    e->wins[3] = (MockWin){ UINT64_C(0x0a10000000), 0x10000000U, 0x60000000U, NULL, 0U };
    /* 0x2c: 0x0840000000 .. 0x085fffffff (512 MiB) -> DSP 0x80000000 (backed by g_host_dram) */
    e->wins[4] = (MockWin){ HOST_DRAM_DMA_BASE, 0x20000000U, HOST_DRAM_DSP_BASE,
                            g_host_dram, HOST_DRAM_SIZE };
    /* 0x2d: 0x0860000000 .. 0x087fffffff (512 MiB) -> DSP 0xa0000000 */
    e->wins[5] = (MockWin){ UINT64_C(0x0860000000), 0x20000000U, 0xa0000000U, NULL, 0U };
    /* 0x2e: 0x0880000000 .. 0x089fffffff (512 MiB) -> DSP 0xc0000000 */
    e->wins[6] = (MockWin){ UINT64_C(0x0880000000), 0x20000000U, 0xc0000000U, NULL, 0U };
    /* 0x2f: 0x08a0000000 .. 0x08bfffffff (512 MiB) -> DSP 0xe0000000 */
    e->wins[7] = (MockWin){ UINT64_C(0x08a0000000), 0x20000000U, 0xe0000000U, NULL, 0U };

    assert(posix_memalign((void **)&e->idm_ws, 64U, 196608U) == 0);
    assert(posix_memalign((void **)&e->ext_ws, 64U, 524288U) == 0);
    memset(e->idm_ws, 0, 196608U);
    memset(e->ext_ws, 0, 524288U);
}

static void mock_env_destroy(MockXm6Env *e)
{
    free(e->idm_ws);
    free(e->ext_ws);
    e->idm_ws = NULL;
    e->ext_ws = NULL;
}

static void mock_env_bind_host_win(MockXm6Env *e, uint32_t win_id,
                                   void *host_ptr, uint32_t cap_bytes, uint32_t dsp_base)
{
    assert(win_id >= 0x28U && win_id <= 0x2FU);
    e->wins[win_id - 0x28U] = (MockWin){
        .arm_base     = (uint64_t)(uintptr_t)host_ptr,
        .win_size     = cap_bytes,
        .dsp_base     = dsp_base,
        .host_backing = (uint8_t *)host_ptr,
        .host_cap     = cap_bytes
    };
}

static uint8_t *mock_dsp_to_host(MockXm6Env *e, uint64_t addr, uint32_t bytes)
{
    /* Allow ricoh_hdf_xm6_v2_run's translated ext_ws_host window strictly during Slot 41 execution */
    if (e->active_ext_ws_host && e->active_ext_ws_bytes) {
        uintptr_t ext0 = (uintptr_t)e->active_ext_ws_host;
        if (addr >= (uint64_t)ext0 && addr <= (uint64_t)ext0 + e->active_ext_ws_bytes &&
            bytes <= e->active_ext_ws_bytes - (uint32_t)(addr - (uint64_t)ext0)) {
            return (uint8_t *)(uintptr_t)addr;
        }
    }

    /* Otherwise MUST be a valid 32-bit DSP VA >= 0x40000000 inside a mapped window */
    assert(addr >= UINT64_C(0x40000000) && addr <= UINT64_C(0xffffffff));
    uint32_t dsp = (uint32_t)addr;
    for (uint32_t i = 0U; i < 8U; ++i) {
        MockWin *w = &e->wins[i];
        if (!w->host_backing || !w->host_cap) {
            continue;
        }
        if (dsp >= w->dsp_base && (uint64_t)(dsp - w->dsp_base) + bytes <= w->host_cap) {
            return w->host_backing + (dsp - w->dsp_base);
        }
    }
    fprintf(stderr, "FATAL: Unmapped DSP VA 0x%08x (bytes=%u)\n", dsp, bytes);
    abort();
}

/* Global active env pointer for zf_grain_xm6_run's context-less Xm6DmaOps */
static MockXm6Env *g_active_grain_env = NULL;

static void mock_grain_dma_r(void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    const uint8_t *src = mock_dsp_to_host(g_active_grain_env, ext_src_addr, bytes);
    memcpy(idm_dst, src, bytes);
}

static void mock_grain_dma_w(uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes)
{
    uint8_t *dst = mock_dsp_to_host(g_active_grain_env, ext_dst_addr, bytes);
    memcpy(dst, idm_src, bytes);
}

static void mock_hdf_dma_1d_r(void *ctx, void *idm_dst, uint64_t ext_src_addr, uint32_t bytes)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    const uint8_t *src = mock_dsp_to_host(e, ext_src_addr, bytes);
    memcpy(idm_dst, src, bytes);
}

static void mock_hdf_dma_1d_w(void *ctx, uint64_t ext_dst_addr, const void *idm_src, uint32_t bytes)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    uint8_t *dst = mock_dsp_to_host(e, ext_dst_addr, bytes);
    memcpy(dst, idm_src, bytes);
}

static uint32_t mock_read_state(void *ctx) { return ((MockXm6Env *)ctx)->core0_state; }
static uint8_t  mock_read_fault(void *ctx) { return ((MockXm6Env *)ctx)->loader_fault; }
static uint8_t  mock_read_fw(void *ctx)    { return ((MockXm6Env *)ctx)->fw_loaded; }

static uint64_t mock_iommu_base(void *ctx, uint32_t win)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    if (win < 0x28U || win > 0x2FU) return 0U;
    return e->wins[win - 0x28U].arm_base;
}

static uint32_t mock_iommu_size(void *ctx, uint32_t win)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    if (win < 0x28U || win > 0x2FU) return 0U;
    return e->wins[win - 0x28U].win_size;
}

static uint32_t mock_iommu_xlat(void *ctx, uint32_t win, uint64_t dma_va, uint32_t *out_dsp)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    if (win < 0x28U || win > 0x2FU) return 3U;
    MockWin *w = &e->wins[win - 0x28U];
    if (!w->win_size || dma_va < w->arm_base || dma_va - w->arm_base >= w->win_size) {
        return 3U;
    }
    *out_dsp = w->dsp_base + (uint32_t)(dma_va - w->arm_base);
    return 0U;
}

static void mock_dcache_civac(void *ctx, void *addr, uint32_t bytes)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    ++e->dcache_calls;
    if (bytes > e->dcache_max_chunk_seen) {
        e->dcache_max_chunk_seen = bytes;
    }
    if ((((uintptr_t)addr) & 63U) != 0U || (bytes & 63U) != 0U) {
        ++e->dcache_unaligned_violations;
    }
    if (bytes == 0U || bytes > Z8_XM6_DCACHE_MAX_CHUNK) {
        ++e->dcache_oversize_violations;
    }
    if (e->dcache_log_count < 256U) {
        e->dcache_log[e->dcache_log_count++] = (DcacheLogEntry){
            .addr = addr,
            .bytes = bytes,
            .after_submits = e->submit_calls
        };
    }
}

static uint32_t mock_execute_real_dsp(MockXm6Env *e, Z8Xm6DspReq *req)
{
    assert(req->core_id == 0U);
    assert(req->channel == 0U);
    assert(req->callback != NULL);
    assert(req->dsp_status == Z8_XM6_DSP_STATUS_SENTINEL);
    assert(req->in_param >= UINT64_C(0x40000000) && req->in_param <= UINT64_C(0xffffffff));
    assert(req->out_param >= UINT64_C(0x40000000) && req->out_param <= UINT64_C(0xffffffff));

    if (req->slot_id == Z8_XM6_SLOT_GRAIN_STILL || req->slot_id == Z8_XM6_SLOT_GRAIN_LIVE) {
        ++e->slot39_calls;
        const Z8Xm6GrainIn *gin_w =
            (const Z8Xm6GrainIn *)mock_dsp_to_host(e, req->in_param, sizeof(*gin_w));
        const Z8Xm6ImageParam *gout_w =
            (const Z8Xm6ImageParam *)mock_dsp_to_host(e, req->out_param, sizeof(*gout_w));
        e->last_grain_in = *gin_w;

        int32_t rc = XM6_DSP_OK;
        uint32_t sf = gin_w->slice_flags;
        if (sf == 0U) {
            Xm6DmaOps dops = {
                .dma_ext_to_idm = mock_grain_dma_r,
                .dma_idm_to_ext = mock_grain_dma_w
            };
            g_active_grain_env = e;
            rc = zf_grain_xm6_run((const TFilmGrainInputParam *)gin_w,
                                  (const TFilmGrainOutputParam *)gout_w,
                                  e->idm_ws, XM6_ZF_IDM_WORKSPACE_BYTES, &dops);
            g_active_grain_env = NULL;
        } else {
            /* V71.7-r19 Host Slot 39 Row-Strip Slice Shim (matches zf_grain_xm6_opt.cpp exact ABI) */
            if ((sf & ~0x1FU) != 0U || (sf & Z8_XM6_ZF_SLICE_ENABLE) == 0U ||
                gin_w->src.width <= 0 || gin_w->src.height <= 0) {
                return Z8_XM6_DSP_ERR_BAD_PARAM;
            }
            uint32_t w = (uint32_t)gin_w->src.width;
            uint32_t h = (uint32_t)gin_w->src.height;
            uint32_t blur = gin_w->blur_kernel_size;
            uint32_t r_tot = (blur == 3U) ? 1U : ((blur == 5U) ? 2U : ((blur == 7U) ? 3U : ((blur == 9U) ? 4U : 0U)));
            if (gin_w->slice_row_start >= h) {
                return Z8_XM6_DSP_ERR_BAD_PARAM;
            }
            uint32_t rc_n = gin_w->slice_row_count ? gin_w->slice_row_count : (h - gin_w->slice_row_start);
            if (rc_n == 0U || gin_w->slice_row_start > h - rc_n) {
                return Z8_XM6_DSP_ERR_BAD_PARAM;
            }
            uint32_t row_start = gin_w->slice_row_start;
            uint32_t row_end   = row_start + rc_n;
            int buf_shifted    = (sf & Z8_XM6_ZF_SLICE_BUF_SHIFTED) ? 1 : 0;
            uint32_t y_in_start = (row_start > r_tot) ? (row_start - r_tot) : 0U;
            uint32_t y_in_end   = (row_end + r_tot < h) ? (row_end + r_tot) : h;
            uint32_t src_row_origin = buf_shifted ? y_in_start : 0U;
            uint32_t dst_row_origin = buf_shifted ? row_start  : 0U;
            int in_place = buf_shifted
                ? ((sf & Z8_XM6_ZF_SLICE_IN_PLACE) ? 1 : 0)
                : ((gin_w->src.plane_addr[0] == gout_w->plane_addr[0]) ? 1 : 0);

            uint64_t halo_base = ((uint64_t)gin_w->slice_halo_hi << 32) | (uint64_t)gin_w->slice_halo_lo;
            int use_ext_halo = ((sf & Z8_XM6_ZF_SLICE_HALO_EXT) != 0U && in_place && r_tot > 0U) ? 1 : 0;
            if (use_ext_halo && (halo_base == 0ULL || w > Z8_XM6_ZF_SLICE_HALO_STRIDE)) {
                return Z8_XM6_DSP_ERR_BAD_PARAM;
            }
            uint32_t in_hbank      = (sf & Z8_XM6_ZF_SLICE_HALO_BANK1) ? 1U : 0U;
            uint64_t in_halo_base  = halo_base + (uint64_t)in_hbank * Z8_XM6_ZF_SLICE_HALO_BANK_BYTES;
            uint64_t out_halo_base = halo_base + (uint64_t)(in_hbank ^ 1U) * Z8_XM6_ZF_SLICE_HALO_BANK_BYTES;
            int read_top_halo      = (use_ext_halo && row_start > 0U) ? 1 : 0;
            int write_bot_halo     = (use_ext_halo && row_end < h) ? 1 : 0;
            uint32_t read_y0       = (row_start > r_tot) ? (row_start - r_tot) : 0U;
            uint32_t save_y0       = (row_end > r_tot) ? (row_end - r_tot) : 0U;

            uint8_t *tmp_src = (uint8_t *)malloc((size_t)w * h);
            uint8_t *tmp_dst = (uint8_t *)malloc((size_t)w * h);
            assert(tmp_src != NULL && tmp_dst != NULL);
            memset(tmp_src, 0xCC, (size_t)w * h); /* poison unmapped rows to verify strict halo isolation */
            memset(tmp_dst, 0xDD, (size_t)w * h);

            uint64_t src_base = gin_w->src.plane_addr[0];
            uint64_t dst_base = gout_w->plane_addr[0];
            uint32_t src_stride = (uint32_t)gin_w->src.stride[0];
            uint32_t dst_stride = (uint32_t)gout_w->stride[0];

            for (uint32_t y = y_in_start; y < y_in_end; ++y) {
                uint64_t row_addr = (read_top_halo && y < row_start)
                    ? (in_halo_base + (uint64_t)(y - read_y0) * Z8_XM6_ZF_SLICE_HALO_STRIDE)
                    : (src_base + (uint64_t)(y - src_row_origin) * src_stride);
                const uint8_t *srow = mock_dsp_to_host(e, row_addr, w);
                memcpy(tmp_src + (size_t)y * w, srow, w);
                if (write_bot_halo && y >= save_y0 && y < row_end) {
                    uint64_t h_dst = out_halo_base + (uint64_t)(y - save_y0) * Z8_XM6_ZF_SLICE_HALO_STRIDE;
                    uint8_t *hdst_p = mock_dsp_to_host(e, h_dst, w);
                    memcpy(hdst_p, srow, w);
                }
            }

            TFilmGrainInputParam flat_in;
            memcpy(&flat_in, gin_w, sizeof(flat_in));
            flat_in.slice_flags     = 0U;
            flat_in.slice_row_start = 0U;
            flat_in.slice_row_count = 0U;
            flat_in.slice_halo_lo   = 0U;
            flat_in.slice_halo_hi   = 0U;
            flat_in.src.plane_addr[0] = (uint64_t)(uintptr_t)tmp_src;
            flat_in.src.stride[0]     = (int32_t)w;
            uint32_t map_bytes = (uint32_t)gin_w->map_dim * (uint32_t)gin_w->map_dim * 2U;
            flat_in.mapA_addr = (uint64_t)(uintptr_t)mock_dsp_to_host(e, gin_w->mapA_addr, map_bytes);
            flat_in.mapB_addr = gin_w->mapB_addr
                                    ? (uint64_t)(uintptr_t)mock_dsp_to_host(e, gin_w->mapB_addr, map_bytes)
                                    : 0ULL;

            TFilmGrainOutputParam flat_out;
            memcpy(&flat_out, gout_w, sizeof(flat_out));
            flat_out.plane_addr[0] = (uint64_t)(uintptr_t)tmp_dst;
            flat_out.stride[0]     = (int32_t)w;

            rc = zf_grain_xm6_run(&flat_in, &flat_out, e->idm_ws, XM6_ZF_IDM_WORKSPACE_BYTES, NULL);
            if (rc == XM6_DSP_OK) {
                for (uint32_t y = row_start; y < row_end; ++y) {
                    uint8_t *drow = mock_dsp_to_host(e, dst_base + (uint64_t)(y - dst_row_origin) * dst_stride, w);
                    memcpy(drow, tmp_dst + (size_t)y * w, w);
                }
            }
            free(tmp_src);
            free(tmp_dst);
        }
        e->clock_us += 1200ULL;
        return (uint32_t)rc;
    }

    if (req->slot_id == Z8_XM6_SLOT_HDF) {
        ++e->slot41_calls;
        const Z8Xm6HdfIn *hin =
            (const Z8Xm6HdfIn *)mock_dsp_to_host(e, req->in_param, sizeof(*hin));
        const Z8Xm6ImageParam *hout =
            (const Z8Xm6ImageParam *)mock_dsp_to_host(e, req->out_param, sizeof(*hout));
        e->last_hdf_in  = *hin;
        e->last_hdf_out = *hout;
        /* P0 Silicon Safety: ALWAYS enforce dedicated 64B-aligned 512 KiB ext_work_addr != 0
         * (avoids clobbering Nikon FreeRTOS tsk0esc/tsk1esc @ 0x41940000..0x419A0000!) */
        uint8_t *ext_ws_host = e->ext_ws;
        uint32_t ext_ws_bytes = 524288U;
        if (hin->ext_work_addr == 0U || (hin->ext_work_addr & 63U) != 0U ||
            hin->ext_work_bytes < Z8_XM6_HDF_EXT_WS_BYTES) {
            ++e->ext_work_zero_violations;
        } else {
            ext_ws_host = mock_dsp_to_host(e, hin->ext_work_addr, hin->ext_work_bytes);
            ext_ws_bytes = hin->ext_work_bytes;
        }
        HostHdfDmaOps dops;
        memset(&dops, 0, sizeof(dops));
        dops.ctx = e;
        dops.dma_1d_ext_to_idm = mock_hdf_dma_1d_r;
        dops.dma_1d_idm_to_ext = mock_hdf_dma_1d_w;
        e->active_ext_ws_host  = ext_ws_host;
        e->active_ext_ws_bytes = ext_ws_bytes;
        int32_t rc = ricoh_hdf_xm6_v2_run(hin, hout,
                                          e->idm_ws, 196608U,
                                          ext_ws_host, ext_ws_bytes,
                                          &dops, NULL);
        e->active_ext_ws_host  = NULL;
        e->active_ext_ws_bytes = 0U;
        e->clock_us += 3500ULL;
        return (uint32_t)rc;
    }

    return Z8_XM6_DSP_ERR_BAD_PARAM;
}

static void mock_scribble_dst(MockXm6Env *e, Z8Xm6DspReq *req)
{
    const Z8Xm6ImageParam *out =
        (const Z8Xm6ImageParam *)mock_dsp_to_host(e, req->out_param, sizeof(*out));
    if (out->plane_addr[0] && out->width > 0 && out->height > 0 && out->stride[0] >= out->width) {
        uint8_t *y = mock_dsp_to_host(e, out->plane_addr[0], (uint32_t)out->stride[0]);
        memset(y, 0xEE, (size_t)out->width);
    }
}

static void mock_async_submit(void *ctx, Z8Xm6DspReq *req)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    ++e->submit_calls;
    assert(req && req->callback != NULL);

    MockDspBehavior beh = e->behavior;
    if (e->use_slot39_override &&
        (req->slot_id == Z8_XM6_SLOT_GRAIN_STILL || req->slot_id == Z8_XM6_SLOT_GRAIN_LIVE)) {
        beh = e->slot39_override;
    }

    if (beh == MOCK_DSP_ENQUEUE_FAIL) {
        req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
        req->callback(UINT32_C(0x42180003), req);
        return;
    }
    if (beh == MOCK_DSP_BAD_PARAM) {
        req->dsp_status = Z8_XM6_DSP_ERR_BAD_PARAM;
        req->callback(UINT32_C(0x42180003), req);
        return;
    }
    if (beh == MOCK_DSP_TIMEOUT_CANCEL_OK || beh == MOCK_DSP_TIMEOUT_STUCK) {
        if (e->scribble_dst_on_timeout) {
            mock_scribble_dst(e, req);
        }
        e->pending_req = req;
        e->pending_ticks_left = UINT32_MAX; /* Never completes on its own */
        return;
    }

    uint32_t st = mock_execute_real_dsp(e, req);
    /* V71.7-r19 interleaving test hook: simulate a Layer 0 waiter arriving mid-Still strip */
    if (e->interleave_armed && e->interleave_bridge && !e->interleave_waiter_added &&
        __atomic_load_n(&e->interleave_bridge->still_in_flight, __ATOMIC_ACQUIRE) != 0U) {
        __atomic_fetch_add(&e->interleave_bridge->waiters, 1U, __ATOMIC_ACQ_REL);
        e->interleave_waiter_added = 1;
    }
    if (e->async_delay_ticks == 0U && e->async_delay_yields == 0U &&
        e->async_delay_us == 0U) {
        req->dsp_status = st;
        e->mailbox_busy_countdown = e->mailbox_post_cb_busy_polls;
        req->callback(UINT32_C(0x42180003), req);
    } else {
        e->pending_req = req;
        e->pending_ticks_left = e->async_delay_ticks ? e->async_delay_ticks : UINT32_MAX;
        e->pending_yields_left = e->async_delay_yields;
        e->pending_complete_at_us = e->async_delay_us
                                        ? (e->clock_us + (uint64_t)e->async_delay_us)
                                        : 0ULL;
        e->pending_result_status = st;
    }
}

static void mock_retire_pending(MockXm6Env *e)
{
    Z8Xm6DspReq *r = e->pending_req;
    if (!r) {
        return;
    }
    e->pending_req = NULL;
    e->pending_ticks_left = 0U;
    e->pending_yields_left = 0U;
    e->pending_complete_at_us = 0ULL;
    r->dsp_status = e->pending_result_status;
    e->mailbox_busy_countdown = e->mailbox_post_cb_busy_polls;
    r->callback(UINT32_C(0x42180003), r);
}

static void mock_async_cancel(void *ctx, Z8Xm6DspReq *req)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    ++e->cancel_calls;
    MockDspBehavior beh = e->behavior;
    if (e->use_slot39_override && req &&
        (req->slot_id == Z8_XM6_SLOT_GRAIN_STILL || req->slot_id == Z8_XM6_SLOT_GRAIN_LIVE)) {
        beh = e->slot39_override;
    }
    if (e->pending_req == req && beh == MOCK_DSP_TIMEOUT_CANCEL_OK) {
        e->pending_req = NULL;
        e->pending_ticks_left = 0U;
        e->pending_yields_left = 0U;
        e->pending_complete_at_us = 0ULL;
        req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
        req->callback(UINT32_C(0x42180003), req);
    }
}

static void mock_sleep_ms(void *ctx, uint32_t ms)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    if (ms == 0U) {
        ++e->yield_calls;
        if (!e->static_clock && e->dly0_sleep_us > 0U) {
            e->clock_us += (uint64_t)e->dly0_sleep_us;
        }
        if (e->pending_req && e->pending_complete_at_us != 0ULL &&
            e->clock_us >= e->pending_complete_at_us) {
            mock_retire_pending(e);
            return;
        }
        if (e->pending_req && e->pending_yields_left > 0U) {
            --e->pending_yields_left;
            if (e->pending_yields_left == 0U) {
                mock_retire_pending(e);
            }
        }
        return;
    }
    ++e->sleep_calls;
    e->clock_us += (uint64_t)ms * 1000ULL;
    if (e->interleave_waiter_added && e->interleave_bridge && e->interleave_on_yield &&
        __atomic_load_n(&e->interleave_bridge->xm6_busy, __ATOMIC_ACQUIRE) == 0U) {
        e->interleave_waiter_added = 0;
        __atomic_fetch_sub(&e->interleave_bridge->waiters, 1U, __ATOMIC_RELEASE);
        ++e->interleave_triggers;
        int saved_armed = e->interleave_armed;
        e->interleave_armed = 0;
        e->interleave_on_yield(e->interleave_user_ctx);
        e->interleave_armed = saved_armed;
    }
    if (e->release_busy_bridge && e->release_busy_after_sleeps > 0U) {
        --e->release_busy_after_sleeps;
        if (e->release_busy_after_sleeps == 0U) {
            if (e->clear_mbox_busy_on_release) {
                e->mailbox_forced_busy = 0;
                e->clear_mbox_busy_on_release = 0;
            }
            __atomic_store_n(&e->release_busy_bridge->xm6_busy, 0U, __ATOMIC_RELEASE);
            e->release_busy_bridge = NULL;
        }
    }
    if (e->suspend_pool_bridge && e->suspend_pool_after_sleeps > 0U) {
        --e->suspend_pool_after_sleeps;
        if (e->suspend_pool_after_sleeps == 0U) {
            z8_xm6_set_pool_suspended(e->suspend_pool_bridge, 1U);
            e->suspend_pool_bridge = NULL;
        }
    }
    if (e->pending_req && e->pending_complete_at_us != 0ULL &&
        e->clock_us >= e->pending_complete_at_us) {
        mock_retire_pending(e);
        return;
    }
    if (e->pending_req && e->pending_ticks_left != UINT32_MAX) {
        if (e->pending_ticks_left <= ms) {
            mock_retire_pending(e);
        } else {
            e->pending_ticks_left -= ms;
        }
    }
}

static uint64_t mock_time_us(void *ctx)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    ++e->time_us_calls;
    if (!e->static_clock) {
        e->clock_us += 5ULL;
    }
    if (e->pending_req && e->pending_complete_at_us != 0ULL &&
        e->clock_us >= e->pending_complete_at_us) {
        mock_retire_pending(e);
    }
    return e->clock_us;
}

static int mock_alloc_c24(void *ctx, uint32_t req, struct z8_nfsp_allocation *out)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    if (e) {
        ++e->alloc_calls;
    }
    if (e && e->alloc_force_fail) {
        if (out) {
            memset(out, 0, sizeof(*out));
        }
        return 0;
    }
    return z8_fs_plat_alloc_class24(req, out);
}

static uint32_t mock_sync_submit(void *ctx, Z8Xm6RgblutJob *job, uint64_t job_dma, uint32_t lock_arg)
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    (void)job_dma;
    (void)lock_arg;
    if (e) {
        ++e->sync_submit_calls;
        e->clock_us += 1500ULL;
    }
    if (job) {
        job->status = Z8_XM6_DSP_OK;
    }
    return 1U;
}

static void mock_release_c24(void *ctx, struct z8_nfsp_allocation *blk)
{
    (void)ctx;
    z8_fs_plat_release_class24(blk);
}

static void mock_read_mailbox_words(void *ctx, uint32_t out_words[4])
{
    MockXm6Env *e = (MockXm6Env *)ctx;
    ++e->mailbox_read_calls;
    if (e->mailbox_forced_busy) {
        out_words[0] = 0x11111111U;
        out_words[1] = 0x22222222U;
        out_words[2] = Z8_XM6_MAILBOX_IDLE_W2;
        out_words[3] = Z8_XM6_MAILBOX_IDLE_W3;
        return;
    }
    if (e->mailbox_busy_countdown > 0U) {
        --e->mailbox_busy_countdown;
        out_words[0] = 0x41000000U;
        out_words[1] = 0x00000000U;
        out_words[2] = Z8_XM6_MAILBOX_IDLE_W2;
        out_words[3] = Z8_XM6_MAILBOX_IDLE_W3;
        return;
    }
    out_words[0] = Z8_XM6_MAILBOX_IDLE_W0;
    out_words[1] = Z8_XM6_MAILBOX_IDLE_W1;
    out_words[2] = Z8_XM6_MAILBOX_IDLE_W2;
    out_words[3] = Z8_XM6_MAILBOX_IDLE_W3;
}

static Z8Xm6HwOps mock_hw_ops(MockXm6Env *e)
{
    Z8Xm6HwOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.read_core0_state   = mock_read_state;
    ops.read_loader_fault  = mock_read_fault;
    ops.read_fw_loaded     = mock_read_fw;
    ops.iommu_win_base     = mock_iommu_base;
    ops.iommu_win_size     = mock_iommu_size;
    ops.iommu_xlat         = mock_iommu_xlat;
    ops.dcache_civac       = mock_dcache_civac;
    ops.async_submit       = mock_async_submit;
    ops.async_cancel       = mock_async_cancel;
    ops.sleep_ms           = mock_sleep_ms;
    ops.time_us            = mock_time_us;
    ops.alloc_class24      = mock_alloc_c24;
    ops.release_class24    = mock_release_c24;
    ops.read_mailbox_words = mock_read_mailbox_words;
    ops.sync_submit        = mock_sync_submit;
    ops.ctx                = e;
    return ops;
}

static void reset_host_dram_bump(struct z8_xm6_bridge *b, uint32_t new_bump)
{
    if (b) {
        z8_xm6_release_ext_ws(b);
    }
    g_host_dram_bump = new_bump;
}

/* ============================================================================
 * Helpers: Load Real ZF_GRAIN.BIN, Scene Generation, Simulated Photo Harness
 * ============================================================================ */

static char g_synth_zf_grain_path[256];

static void synthesize_zf_grain_fixture(uint8_t *raw_out)
{
    memset(raw_out, 0, Z8_XM6_ZFG1_FILE_BYTES);
    raw_out[0] = 'Z'; raw_out[1] = 'F'; raw_out[2] = 'G'; raw_out[3] = '1';
    uint16_t v = Z8_ZF_GRAIN_FILE_VERSION;
    uint16_t hb = Z8_ZF_GRAIN_HEADER_BYTES;
    uint16_t md = Z8_ZF_GRAIN_MAP_DIM;
    uint16_t mc = Z8_ZF_GRAIN_MAP_COUNT;
    uint32_t pb = Z8_ZF_GRAIN_PAYLOAD_BYTES;
    memcpy(raw_out + 4U, &v, 2U);
    memcpy(raw_out + 6U, &hb, 2U);
    memcpy(raw_out + 8U, &md, 2U);
    memcpy(raw_out + 10U, &mc, 2U);
    memcpy(raw_out + 12U, &pb, 4U);
    raw_out[24] = Z8_ZF_GRAIN_TILE_PERIOD;
    raw_out[25] = Z8_ZF_GRAIN_TILE_STEP;
    raw_out[26] = Z8_ZF_GRAIN_DEFAULT_KNEE_LO;
    raw_out[27] = Z8_ZF_GRAIN_DEFAULT_KNEE_HI;

    /* Deterministic synthetic int16_t grain maps (zero proprietary Nikon data):
     * map0 (fine) nominal RMS ~64, map1 (coarse) nominal RMS ~96. */
    uint32_t s = 0x2468ACE1U;
    int16_t *maps = (int16_t *)(void *)(raw_out + Z8_ZF_GRAIN_HEADER_BYTES);
    size_t per_map = (size_t)Z8_ZF_GRAIN_MAP_DIM * (size_t)Z8_ZF_GRAIN_MAP_DIM;
    size_t count = Z8_ZF_GRAIN_PAYLOAD_BYTES / sizeof(int16_t);
    for (size_t i = 0U; i < count; ++i) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        if (i < per_map) {
            maps[i] = (int16_t)((int32_t)(s % 221U) - 110);
        } else {
            maps[i] = (int16_t)((int32_t)(s % 333U) - 166);
        }
    }

    uint32_t maps_crc = z8_zf_grain_crc32_update(
        0U, raw_out + Z8_ZF_GRAIN_HEADER_BYTES, Z8_ZF_GRAIN_PAYLOAD_BYTES);
    memcpy(raw_out + 16U, &maps_crc, 4U);
    static const uint8_t k_zero4[4] = { 0U, 0U, 0U, 0U };
    uint32_t hdr_crc = z8_zf_grain_crc32_update(0U, raw_out, 20U);
    hdr_crc = z8_zf_grain_crc32_update(hdr_crc, k_zero4, 4U);
    hdr_crc = z8_zf_grain_crc32_update(hdr_crc, raw_out + 24U, 8U);
    memcpy(raw_out + 20U, &hdr_crc, 4U);
}

static void load_real_zf_grain(uint8_t *raw_out, z8_zf_grain_maps *maps_out)
{
    const char *path = getenv("ZF_GRAIN_BIN");
    if (!path || !path[0]) {
        synthesize_zf_grain_fixture(raw_out);
        snprintf(g_synth_zf_grain_path, sizeof(g_synth_zf_grain_path),
                 "/tmp/z8_ext_synth_zf_grain.bin");
        FILE *wf = fopen(g_synth_zf_grain_path, "wb");
        assert(wf != NULL);
        assert(fwrite(raw_out, 1U, Z8_XM6_ZFG1_FILE_BYTES, wf) == Z8_XM6_ZFG1_FILE_BYTES);
        fclose(wf);
        g_zf_grain_host_path = g_synth_zf_grain_path;
        assert(z8_zf_grain_validate_bin(raw_out, Z8_XM6_ZFG1_FILE_BYTES, maps_out) == Z8_ZF_GRAIN_OK);
        return;
    }
    g_zf_grain_host_path = path;
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    size_t got = fread(raw_out, 1U, Z8_XM6_ZFG1_FILE_BYTES, f);
    fclose(f);
    assert(got == Z8_XM6_ZFG1_FILE_BYTES);
    assert(z8_zf_grain_validate_bin(raw_out, got, maps_out) == Z8_ZF_GRAIN_OK);
}

static void fill_scene_nv(uint8_t *y, uint8_t *c, uint32_t w, uint32_t h,
                          uint32_t y_st, uint32_t c_st, int is_nv12, uint32_t tag)
{
    for (uint32_t r = 0U; r < h; ++r) {
        uint8_t *yr = y + (size_t)r * y_st;
        for (uint32_t x = 0U; x < w; ++x) {
            uint32_t v;
            if ((x >= w / 8U && x < w / 4U && r >= h / 8U && r < h / 4U) ||
                (x >= (w * 5U) / 8U && x < (w * 6U) / 8U && r >= h / 3U && r < h / 2U)) {
                v = 240U + ((x + r + tag) & 15U);
            } else if (x < w / 3U && r >= (h * 2U) / 3U) {
                v = 10U + ((x ^ r ^ tag) & 15U);
            } else {
                v = ((x * 5U + r * 3U + tag * 13U) ^ ((x >> 2) * 19U)) & 255U;
            }
            yr[x] = (uint8_t)v;
        }
    }
    if (c) {
        uint32_t ch = is_nv12 ? ((h + 1U) >> 1) : h;
        for (uint32_t r = 0U; r < ch; ++r) {
            uint8_t *cr = c + (size_t)r * c_st;
            for (uint32_t x = 0U; x < w; x += 2U) {
                cr[x]      = (uint8_t)(72U + (((x * 3U + r * 7U + tag) + ((x & 32U) ? 64U : 0U)) & 111U));
                cr[x + 1U] = (uint8_t)(80U + (((x * 5U + r * 3U + tag) + ((r & 16U) ? 56U : 0U)) & 111U));
            }
        }
    }
}

static uint32_t count_diff_2d(const uint8_t *a, const uint8_t *b,
                              uint32_t w, uint32_t h, uint32_t stride)
{
    uint32_t diff = 0U;
    for (uint32_t r = 0U; r < h; ++r) {
        for (uint32_t x = 0U; x < w; ++x) {
            if (a[(size_t)r * stride + x] != b[(size_t)r * stride + x]) {
                ++diff;
            }
        }
    }
    return diff;
}

/* ---- Simulated Z8 Photo Memory Image for End-to-End z8_nfsp_worker Tests ---- */

#define PHOTO_MEM_BASE  UINT64_C(0x0a00100000)
#define PHOTO_MEM_SIZE  (64U * 1024U)

typedef struct {
    uint8_t                meta_mem[PHOTO_MEM_SIZE];
    uint64_t               ctx_addr;
    uint64_t               outer_addr;
    uint64_t               meta_addr;
    struct z8_xm6_bridge  *xm6;
    const z8_zf_grain_maps *zf_maps;
    const void            *zf_raw_buf;
    uint32_t               map_source_calls;
    uint32_t               clean_calls;
    uint32_t               alloc_calls;
    uint32_t               release_calls;
    int                    force_shadow_oob_after; /* >0: force OOB on alloc N */
} PhotoSim;

static void pmem_put16(PhotoSim *s, uint64_t a, uint16_t v)
{
    assert(a >= PHOTO_MEM_BASE && a + 2U <= PHOTO_MEM_BASE + PHOTO_MEM_SIZE);
    uint8_t *p = s->meta_mem + (a - PHOTO_MEM_BASE);
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)(v >> 8);
}

static void pmem_put32(PhotoSim *s, uint64_t a, uint32_t v)
{
    assert(a >= PHOTO_MEM_BASE && a + 4U <= PHOTO_MEM_BASE + PHOTO_MEM_SIZE);
    uint8_t *p = s->meta_mem + (a - PHOTO_MEM_BASE);
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)(v >> 24);
}

static void pmem_put64(PhotoSim *s, uint64_t a, uint64_t v)
{
    pmem_put32(s, a, (uint32_t)(v & UINT32_C(0xffffffff)));
    pmem_put32(s, a + 4U, (uint32_t)(v >> 32));
}

static void pmem_write_desc(PhotoSim *s, uint64_t a,
                            uint16_t y_st, uint16_t c_st,
                            uint16_t sw, uint16_t sh,
                            uint16_t w, uint16_t h,
                            uint16_t ox, uint16_t oy,
                            uint64_t y_dma, uint64_t c_dma)
{
    pmem_put32(s, a + 0U, 1U);  /* format = NV16 */
    pmem_put32(s, a + 4U, 0U);  /* layout = 0 */
    pmem_put16(s, a + 8U, y_st);
    pmem_put16(s, a + 10U, c_st);
    pmem_put16(s, a + 12U, sw);
    pmem_put16(s, a + 14U, sh);
    pmem_put16(s, a + 16U, w);
    pmem_put16(s, a + 18U, h);
    pmem_put16(s, a + 20U, ox);
    pmem_put16(s, a + 22U, oy);
    pmem_put64(s, a + 24U, y_dma);
    pmem_put64(s, a + 32U, c_dma);
}

static int psim_read(void *ctx, uint64_t addr, void *dst, size_t n)
{
    PhotoSim *s = (PhotoSim *)ctx;
    if (addr >= PHOTO_MEM_BASE && addr + n <= PHOTO_MEM_BASE + PHOTO_MEM_SIZE) {
        memcpy(dst, s->meta_mem + (addr - PHOTO_MEM_BASE), n);
        return 1;
    }
    return 0;
}

static int psim_alloc(void *ctx, uint32_t req, struct z8_nfsp_allocation *out)
{
    PhotoSim *s = (PhotoSim *)ctx;
    ++s->alloc_calls;
    int saved = g_plat_alloc_force_oob;
    if (s->force_shadow_oob_after > 0 && (int)s->alloc_calls >= s->force_shadow_oob_after) {
        g_plat_alloc_force_oob = 1;
    }
    int ok = z8_fs_plat_alloc_class24(req, out);
    g_plat_alloc_force_oob = saved;
    return ok;
}

static void psim_release(void *ctx, struct z8_nfsp_allocation *blk)
{
    PhotoSim *s = (PhotoSim *)ctx;
    if (s && blk && (blk->handle || blk->cpu || blk->dma)) {
        ++s->release_calls;
    }
    z8_fs_plat_release_class24(blk);
}

static const uint8_t *psim_map_source(void *ctx, uint64_t dma, uint32_t bytes)
{
    PhotoSim *s = (PhotoSim *)ctx;
    ++s->map_source_calls;
    uint64_t base = (dma >= UINT64_C(0x08c0000000)) ? UINT64_C(0x08c0000000) : HOST_DRAM_DMA_BASE;
    assert(dma >= base && (dma - base) + bytes <= HOST_DRAM_SIZE);
    return g_host_dram + (dma - base);
}

static int psim_clean(void *ctx, uint8_t *cpu, uint32_t bytes)
{
    PhotoSim *s = (PhotoSim *)ctx;
    (void)cpu;
    (void)bytes;
    ++s->clean_calls;
    return 1;
}

static int psim_pool_valid(void *ctx) { (void)ctx; return 1; }
static void psim_yield(void *ctx)     { (void)ctx; }
static uint64_t psim_time_us(void *ctx) { (void)ctx; return z8_fs_plat_time_us(); }

static int psim_acquire_assets(void *ctx, z8_filmsim_assets *out)
{
    PhotoSim *s = (PhotoSim *)ctx;
    memset(out, 0, sizeof(*out));
    out->zf_maps = s->zf_maps;
    out->xm6_bridge = s->xm6;
    out->xm6_zf_raw_buf = s->zf_raw_buf;
    return 1;
}

static void psim_release_assets(void *ctx) { (void)ctx; }

typedef struct {
    uint32_t role;
    uint16_t w, h, sw, sh, y_st, c_st, ox, oy;
    uint64_t y_dma, c_dma;
    uint32_t y_off, c_off;
    uint32_t block_actual;
    uint64_t block_base;
} PhotoPlaneSpec;

static void psim_build_shot(PhotoSim *s, const PhotoPlaneSpec *specs, uint32_t nspecs)
{
    memset(s->meta_mem, 0, sizeof(s->meta_mem));
    s->ctx_addr   = PHOTO_MEM_BASE + 0x0000U;
    s->outer_addr = PHOTO_MEM_BASE + 0x1000U;
    s->meta_addr  = PHOTO_MEM_BASE + 0x2000U;

    pmem_put32(s, s->ctx_addr + 0x00U, 0x11223344U);
    pmem_put64(s, s->ctx_addr + 0x18U, s->outer_addr);
    pmem_put32(s, s->outer_addr + 0x10U, 0x55667788U);
    pmem_put64(s, s->outer_addr + 0x790U, s->meta_addr);
    pmem_put64(s, s->outer_addr + 0x6a8U, PHOTO_MEM_BASE + 0x2800U);
    pmem_put32(s, s->meta_addr + 0x00U, 1U);
    pmem_put32(s, s->meta_addr + 0x294U, 2U);
    pmem_put32(s, s->meta_addr + 0x2fcU, 3U);

    static const uint16_t outer_offs[6] = { 0x688, 0x690, 0x698, 0x6a0, 0x6a0, 0x6a0 };
    static const uint8_t  desc_offs[6]  = { 0x30,  0x30,  0x30,  0x20,  0x48,  0x70  };
    static const uint8_t  flag_offs[6]  = { 0x28,  0x28,  0x28,  0x18,  0x19,  0x1a  };

    uint64_t shared_res345 = PHOTO_MEM_BASE + 0x3600U;
    for (uint32_t i = 0U; i < nspecs; ++i) {
        const PhotoPlaneSpec *sp = &specs[i];
        uint64_t res = (sp->role >= 3U) ? shared_res345 : (PHOTO_MEM_BASE + 0x3000U + sp->role * 0x200U);
        uint64_t blk = PHOTO_MEM_BASE + 0x4000U + i * 0x40U;
        if (sp->role >= 3U) {
            /* Shared resource for SMALL/MEDIUM/THUMBNAIL shares block pointer at res+8 */
            blk = PHOTO_MEM_BASE + 0x4000U + 3U * 0x40U;
        }
        pmem_put64(s, s->outer_addr + outer_offs[sp->role], res);
        pmem_put64(s, res + 8U, blk);
        pmem_put64(s, blk + 0U, sp->block_base);
        pmem_put32(s, blk + 8U, sp->block_actual);
        pmem_write_desc(s, res + desc_offs[sp->role],
                        sp->y_st, sp->c_st, sp->sw, sp->sh,
                        sp->w, sp->h, sp->ox, sp->oy,
                        sp->y_dma, sp->c_dma);
        s->meta_mem[(res + flag_offs[sp->role]) - PHOTO_MEM_BASE] = 1U;
    }
}

static void run_nfsp_shot(struct z8_native_filmsim_photo *p, PhotoSim *s,
                          const Z8FilmSimConfig *cfg, uint32_t shot_seq)
{
    struct z8_nfsp_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.read           = psim_read;
    ops.allocate       = psim_alloc;
    ops.release        = psim_release;
    ops.map_source     = psim_map_source;
    ops.clean          = psim_clean;
    ops.pool_valid     = psim_pool_valid;
    ops.yield          = psim_yield;
    ops.time_us        = psim_time_us;
    ops.acquire_assets = psim_acquire_assets;
    ops.release_assets = psim_release_assets;
    ops.context        = s;

    z8_nfsp_init(p, &ops);
    assert(z8_nfsp_begin(p, s->ctx_addr, cfg, shot_seq) == 1);
    z8_nfsp_wait_return(p, s->outer_addr, 0x80000U, 1U);
    z8_nfsp_wait_return(p, s->outer_addr, 0x40000U, 1U);
    z8_nfsp_wait_return(p, s->outer_addr, 0x200000U, 1U);
    z8_nfsp_wait_return(p, s->outer_addr, 0x40U, 1U);
    z8_nfsp_thumbnail_return(p, s->outer_addr, 1U);
    uint64_t g = z8_nfsp_context_generation(p, s->ctx_addr);
    assert(g != 0U);
    assert(z8_nfsp_prepare_generation(p, s->ctx_addr, g, 100000U, 5000000U) == 1);
    z8_nfsp_worker(p);
    if (p->phase != Z8_NFSP_READY) {
        fprintf(stderr, "run_nfsp_shot failed: shot_seq=%u phase=%u reason=%u kernel_result=%d\n",
                shot_seq, p->phase, p->reason, p->kernel_result);
    }
    assert(p->phase == Z8_NFSP_READY);
}

/* ============================================================================
 * Test Group (a): QEMU state!=2 / loader_fault!=0 / xm6_mode=ARM_ONLY fallback
 * ============================================================================ */

static void test_group_a_hw_gate_and_qemu_fallback(const uint8_t *zf_raw,
                                                   const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (a)] QEMU state!=2 / loader_fault!=0 / fw_loaded==0 / ARM_ONLY zero-latency fallback...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct z8_xm6_bridge *b = (struct z8_xm6_bridge *)filmsim_host_alloc(sizeof(*b));
    z8_xm6_bridge_init(b, &hw);
    mock_env_bind_host_win(&env, 0x28U, b, (uint32_t)sizeof(*b), 0x41000000U);

    /* Ready when state==2, loader_fault==0, fw_loaded==1, mode==AUTO */
    assert(z8_xm6_core0_hw_only_ready(b) == 1);
    assert(z8_xm6_core0_hw_ready(b, Z8_XM6_MODE_AUTO) == 1);
    assert(z8_xm6_core0_hw_ready(b, Z8_XM6_MODE_ARM_ONLY) == 0);

    /* QEMU: state=0 or state=1 -> hw_ready==0 */
    env.core0_state = 0U;
    assert(z8_xm6_core0_hw_ready(b, Z8_XM6_MODE_AUTO) == 0);
    env.core0_state = 1U;
    assert(z8_xm6_core0_hw_ready(b, Z8_XM6_MODE_AUTO) == 0);
    env.core0_state = 3U;
    assert(z8_xm6_core0_hw_ready(b, Z8_XM6_MODE_AUTO) == 0);

    /* loader_fault != 0 -> hw_ready==0 & status bit7 set */
    env.core0_state = 2U;
    env.loader_fault = 1U;
    assert(z8_xm6_core0_hw_ready(b, Z8_XM6_MODE_AUTO) == 0);
    Z8FilmSimStatus st;
    memset(&st, 0, sizeof(st));
    z8_xm6_fill_status(b, Z8_XM6_MODE_AUTO, &st);
    assert(st.xm6_hw_state == (2U | Z8_XM6_HW_LOADER_FAULT_BIT));
    assert((st.xm6_runtime_flags & Z8_XM6_FLAG_HW_READY) == 0U);
    assert((st.xm6_runtime_flags & Z8_XM6_FLAG_AUTO_ENABLED) != 0U);

    /* fw_loaded == 0 -> hw_ready==0 */
    env.loader_fault = 0U;
    env.fw_loaded = 0U;
    assert(z8_xm6_core0_hw_ready(b, Z8_XM6_MODE_AUTO) == 0);

    /* Live & Still calls under QEMU state=0 do 0 submits, 0 dcache, 0 sleeps */
    env.core0_state = 0U;
    env.fw_loaded = 1U;
    assert(z8_xm6_live_hdf_nv12(b, Z8_XM6_MODE_AUTO, g_host_dram, g_host_dram + 700000U,
                                HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + 700000U,
                                1024U, 680U, 1024U, 1024U, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
    assert(z8_xm6_still_hdf(b, Z8_XM6_MODE_AUTO,
                            HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + 65536U,
                            HOST_DRAM_DMA_BASE + 131072U, HOST_DRAM_DMA_BASE + 196608U,
                            128U, 128U, 128U, 128U, 16384U, 16384U,
                            Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL) == Z8_XM6_STILL_FALLBACK_CLEAN);
    assert(env.submit_calls == 0U && env.dcache_calls == 0U && env.sleep_calls == 0U);
    assert(b->fallback_cnt == 2U && b->last_err == Z8_XM6_ERR_NOT_READY);

    /* ARM_ONLY mode when HW IS ready: 0 submits, 0 fallback_cnt increment */
    env.core0_state = 2U;
    uint32_t prev_fb = b->fallback_cnt;
    assert(z8_xm6_live_hdf_nv12(b, Z8_XM6_MODE_ARM_ONLY, g_host_dram, g_host_dram + 700000U,
                                HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + 700000U,
                                1024U, 680U, 1024U, 1024U, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
    assert(env.submit_calls == 0U && env.dcache_calls == 0U && b->fallback_cnt == prev_fb);

    /* End-to-end Still photo under QEMU state=0 vs ARM_ONLY: identical ARM NEON output */
    g_host_dram_bump = 0U;
    uint32_t w = 128U, h = 128U, y_b = w * h, c_b = w * h;
    uint32_t src_y_off = 0U, src_c_off = y_b;
    g_host_dram_bump = 2U * y_b;
    fill_scene_nv(g_host_dram + src_y_off, g_host_dram + src_c_off, w, h, w, w, 0, 11U);

    PhotoPlaneSpec sp = {
        .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
        .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
        .ox = 0U, .oy = 0U,
        .y_dma = HOST_DRAM_DMA_BASE + src_y_off, .c_dma = HOST_DRAM_DMA_BASE + src_c_off,
        .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * y_b
    };
    Z8FilmSimConfig cfg;
    z8_filmsim_cfg_default(&cfg);
    cfg.film_style = Z8_STYLE_NIKON_ZF;
    cfg.zf_intensity = 3U;
    cfg.zf_size = 2U;
    cfg.zf_blur_mode = Z8_ZF_BLUR_SHARP;
    cfg.hdf_level = Z8_HDF_MEDIUM;
    cfg.xm6_mode = Z8_XM6_MODE_AUTO;
    z8_filmsim_cfg_finalize(&cfg, 1U);

    env.core0_state = 0U; /* QEMU */
    b->fallback_cnt = 0U;
    PhotoSim psim;
    memset(&psim, 0, sizeof(psim));
    psim.xm6 = b;
    psim.zf_maps = zf_maps;
    psim.zf_raw_buf = zf_raw;
    psim_build_shot(&psim, &sp, 1U);

    struct z8_native_filmsim_photo ph_qemu;
    run_nfsp_shot(&ph_qemu, &psim, &cfg, 7U);
    assert(env.submit_calls == 0U);
    assert(b->still_ok == 0U && b->fallback_cnt == 1U && b->last_err == Z8_XM6_ERR_NOT_READY);

    uint8_t *ref_y = (uint8_t *)malloc(y_b);
    uint8_t *ref_c = (uint8_t *)malloc(c_b);
    memcpy(ref_y, ph_qemu.planes[0].y, y_b);
    memcpy(ref_c, ph_qemu.planes[0].uv, c_b);
    z8_nfsp_retire(&ph_qemu, psim.outer_addr);

    /* Now ARM_ONLY with HW ready */
    env.core0_state = 2U;
    cfg.xm6_mode = Z8_XM6_MODE_ARM_ONLY;
    z8_filmsim_cfg_finalize(&cfg, 2U);
    b->fallback_cnt = 0U;
    struct z8_native_filmsim_photo ph_arm;
    run_nfsp_shot(&ph_arm, &psim, &cfg, 7U);
    assert(env.submit_calls == 0U && b->still_ok == 0U && b->fallback_cnt == 0U);
    assert(memcmp(ph_arm.planes[0].y, ref_y, y_b) == 0);
    assert(memcmp(ph_arm.planes[0].uv, ref_c, c_b) == 0);
    z8_nfsp_retire(&ph_arm, psim.outer_addr);

    free(ref_y);
    free(ref_c);
    filmsim_host_free(b);
    mock_env_destroy(&env);
    printf("  PASS (a)\n");
}

/* ============================================================================
 * Test Group (b): 0x0c4.. Alias Stripping, >=0x08c0000000 OOB, Chunked D-Cache
 * ============================================================================ */

static void test_group_b_iommu_and_dcache(const uint8_t *zf_raw,
                                          const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (b)] 0x0c4.. alias stripping, >=0x08c0000000 IOMMU OOB, cross-window reject, <=512KiB D-Cache...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct z8_xm6_bridge *b = (struct z8_xm6_bridge *)filmsim_host_alloc(sizeof(*b));
    z8_xm6_bridge_init(b, &hw);
    mock_env_bind_host_win(&env, 0x28U, b, (uint32_t)sizeof(*b), 0x41000000U);

    uint32_t dsp = 0U;
    /* 0x0c4..0x0cb alias stripping -> matches 0x084..0x08b windows 0x2c..0x2f */
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x0c40010000), 696320U, &dsp) == 1);
    assert(dsp == UINT32_C(0x80010000));

    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x0cbffff000), 0x1000U, &dsp) == 1);
    assert(dsp == UINT32_C(0xfffff000));

    /* Spilling 1 byte past 0x0cbfffffff into 0x0cc0000000 (>= 0x08c0000000) -> REJECT */
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x0cbffff000), 0x1001U, &dsp) == 0);
    /* Exact >= 0x08c0000000 and its 0x0cc.. alias -> REJECT */
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x08c0000000), 4096U, &dsp) == 0);
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x08f0000000), 4096U, &dsp) == 0);
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x0cc0000000), 4096U, &dsp) == 0);
    /* Cross-window boundary straddle (0x2c -> 0x2d at 0x0860000000, 0x2a -> 0x2b at 0x0a10000000) -> REJECT */
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x085ffff800), 0x1000U, &dsp) == 0);
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x0c5ffff800), 0x1000U, &dsp) == 0);
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x0a0ffff800), 0x1000U, &dsp) == 0);
    /* Kernel heap 0x0a00100000 -> OK */
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x0a00100000), 27588U, &dsp) == 1);
    assert(dsp == UINT32_C(0x50100000));
    /* Zero / overflow args -> REJECT */
    assert(z8_xm6_core0_arm_to_dsp32(b, 0U, 64U, &dsp) == 0);
    assert(z8_xm6_core0_arm_to_dsp32(b, UINT64_C(0x0a00100000), 0U, &dsp) == 0);

    /* Chunked <= 512 KiB 0x40d2b9c8 D-Cache maintenance on unaligned 2.5 MiB span */
    uint32_t span_2p5m = 2621440U + 13U;
    uint8_t *unaligned_ptr = g_host_dram + 19U;
    z8_xm6_dcache_civac(b, unaligned_ptr, span_2p5m);
    assert(env.dcache_calls == 6U); /* 5 * 512 KiB + 1 tail chunk */
    assert(env.dcache_max_chunk_seen == Z8_XM6_DCACHE_MAX_CHUNK);
    assert(env.dcache_oversize_violations == 0U);
    assert(env.dcache_unaligned_violations == 0U);
    uint64_t total_cleaned = 0U;
    for (uint32_t i = 0U; i < env.dcache_log_count; ++i) {
        total_cleaned += env.dcache_log[i].bytes;
    }
    uintptr_t exp_start = ((uintptr_t)unaligned_ptr) & ~(uintptr_t)63U;
    uintptr_t exp_end   = (((uintptr_t)unaligned_ptr) + span_2p5m + 63U) & ~(uintptr_t)63U;
    assert(total_cleaned == (uint64_t)(exp_end - exp_start));

    /* Live HDF with >= 0x08c0000000 buffer: safe OOB reject, 0 submits, 0 dcache, breaker NOT tripped */
    env.dcache_calls = 0U;
    assert(z8_xm6_live_hdf_nv12(b, Z8_XM6_MODE_AUTO, g_host_dram, g_host_dram + 700000U,
                                UINT64_C(0x08c0000000), UINT64_C(0x08c0100000),
                                1024U, 680U, 1024U, 1024U, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
    assert(env.submit_calls == 0U && env.dcache_calls == 0U);
    assert(b->last_err == Z8_XM6_ERR_IOMMU_OOB && b->breaker_tripped == 0U);

    /* End-to-end Still photo with shadow in >= 0x08c0000000: clean fallback to ARM NEON, breaker stays 0 */
    g_host_dram_bump = 0U;
    uint32_t w = 128U, h = 128U, y_b = w * h;
    g_host_dram_bump = 2U * y_b;
    fill_scene_nv(g_host_dram, g_host_dram + y_b, w, h, w, w, 0, 22U);

    PhotoPlaneSpec sp = {
        .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
        .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
        .ox = 0U, .oy = 0U,
        .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + y_b,
        .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * y_b
    };
    Z8FilmSimConfig cfg;
    z8_filmsim_cfg_default(&cfg);
    cfg.hdf_level = Z8_HDF_MEDIUM;
    cfg.xm6_mode = Z8_XM6_MODE_AUTO;
    z8_filmsim_cfg_finalize(&cfg, 1U);

    PhotoSim psim;
    memset(&psim, 0, sizeof(psim));
    psim.xm6 = b;
    psim.zf_maps = zf_maps;
    psim.zf_raw_buf = zf_raw;
    psim.force_shadow_oob_after = 1; /* Force shadow Class 0x24 block into 0x08c0000000 */
    psim_build_shot(&psim, &sp, 1U);

    struct z8_native_filmsim_photo ph;
    run_nfsp_shot(&ph, &psim, &cfg, 12U);
    assert(env.submit_calls == 0U);
    assert(b->last_err == Z8_XM6_ERR_IOMMU_OOB && b->breaker_tripped == 0U && b->still_ok == 0U);
    assert(psim.map_source_calls > 0U); /* ARM NEON fallback copied & processed cleanly */
    z8_nfsp_retire(&ph, psim.outer_addr);

    filmsim_host_free(b);
    mock_env_destroy(&env);
    printf("  PASS (b)\n");
}

/* ============================================================================
 * Test Group (c): Async Poll, Timeout -> Cancel -> Breaker -> Pristine Fallback -> Reset
 * ============================================================================ */

static void test_group_c_timeout_cancel_breaker_reset(const uint8_t *zf_raw,
                                                      const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (c)] Async polling, timeout -> 0x40c90bec cancel -> breaker -> pristine fallback -> RESET_BREAKER...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    /* Allocate full runtime_context so we test Z8_FS_OP_XM6_RESET_BREAKER & Z8_FS_OP_STATUS via service_call_ctx */
    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
    mock_env_bind_host_win(&env, 0x29U, (void *)zf_raw, FS_ZF_BUF_BYTES, 0x42000000U);

    uint32_t w = 128U, h = 128U, y_b = w * h, c_b = w * h;
    reset_host_dram_bump(&rt->xm6, 8U * y_b);
    fill_scene_nv(g_host_dram, g_host_dram + y_b, w, h, w, w, 0, 33U);
    uint8_t *pristine_src = (uint8_t *)malloc(2U * y_b);
    memcpy(pristine_src, g_host_dram, 2U * y_b);

    PhotoPlaneSpec sp = {
        .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
        .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
        .ox = 0U, .oy = 0U,
        .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + y_b,
        .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * y_b
    };

    Z8FilmSimConfig cfg;
    z8_filmsim_cfg_default(&cfg);
    cfg.film_style = Z8_STYLE_NIKON_ZF;
    cfg.zf_intensity = 4U;
    cfg.zf_size = 2U;
    cfg.zf_blur_mode = Z8_ZF_BLUR_SHARP;
    cfg.hdf_level = Z8_HDF_MEDIUM;
    cfg.xm6_mode = Z8_XM6_MODE_AUTO;
    z8_filmsim_cfg_finalize(&cfg, 1U);

    /* Compute pure ARM NEON golden reference */
    Z8FilmSimConfig cfg_arm = cfg;
    cfg_arm.xm6_mode = Z8_XM6_MODE_ARM_ONLY;
    z8_filmsim_cfg_finalize(&cfg_arm, 1U);
    PhotoSim psim_ref;
    memset(&psim_ref, 0, sizeof(psim_ref));
    psim_ref.xm6 = &rt->xm6;
    psim_ref.zf_maps = zf_maps;
    psim_ref.zf_raw_buf = zf_raw;
    psim_build_shot(&psim_ref, &sp, 1U);
    struct z8_native_filmsim_photo ph_gold;
    run_nfsp_shot(&ph_gold, &psim_ref, &cfg_arm, 99U);
    uint8_t *gold_y = (uint8_t *)malloc(y_b);
    uint8_t *gold_c = (uint8_t *)malloc(c_b);
    memcpy(gold_y, ph_gold.planes[0].y, y_b);
    memcpy(gold_c, ph_gold.planes[0].uv, c_b);
    z8_nfsp_retire(&ph_gold, psim_ref.outer_addr);

    /* (c1) Async delayed completion (completes after 3 dly_tsk(1) ticks) -> OK, 0-diff */
    env.behavior = MOCK_DSP_RUN_REAL;
    env.async_delay_ticks = 3U;
    PhotoSim psim;
    memset(&psim, 0, sizeof(psim));
    psim.xm6 = &rt->xm6;
    psim.zf_maps = zf_maps;
    psim.zf_raw_buf = zf_raw;
    psim_build_shot(&psim, &sp, 1U);
    struct z8_native_filmsim_photo ph_async;
    run_nfsp_shot(&ph_async, &psim, &cfg, 99U);
    assert(env.submit_calls == 1U && env.sleep_calls >= 3U); /* V71.8: size=2 blur=5 fused in 1 submit! */
    assert(rt->xm6.still_ok == 1U && rt->xm6.breaker_tripped == 0U);
    assert(memcmp(ph_async.planes[0].y, gold_y, y_b) == 0);
    assert(memcmp(ph_async.planes[0].uv, gold_c, c_b) == 0);
    z8_nfsp_retire(&ph_async, psim.outer_addr);

    /* (c2) Enqueue fail (0x10000000): clean fallback, breaker stays 0 */
    env.async_delay_ticks = 0U;
    env.behavior = MOCK_DSP_ENQUEUE_FAIL;
    rt->xm6.still_ok = 0U;
    rt->xm6.fallback_cnt = 0U;
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                            HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + y_b,
                            HOST_DRAM_DMA_BASE + 4U * y_b, HOST_DRAM_DMA_BASE + 5U * y_b,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_FALLBACK_CLEAN);
    assert(rt->xm6.breaker_tripped == 0U && rt->xm6.last_err == Z8_XM6_ERR_ENQUEUE_FAIL);

    /* (c3) BAD_PARAM (0x10000001): trips breaker, returns CLEAN fallback */
    env.behavior = MOCK_DSP_BAD_PARAM;
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                            HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + y_b,
                            HOST_DRAM_DMA_BASE + 4U * y_b, HOST_DRAM_DMA_BASE + 5U * y_b,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_FALLBACK_CLEAN);
    assert(rt->xm6.breaker_tripped == 1U && rt->xm6.last_err == Z8_XM6_ERR_DSP_ERR);
    z8_xm6_reset_breaker(&rt->xm6);
    assert(rt->xm6.breaker_tripped == 0U && rt->xm6.last_err == Z8_XM6_ERR_OK);

    /* (c4) Stage 1 Timeout -> 0x40c90bec cancel -> breaker trip -> pristine source -> ARM NEON 0-diff */
    env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
    env.scribble_dst_on_timeout = 1;
    env.submit_calls = 0U;
    env.cancel_calls = 0U;
    rt->xm6.still_ok = 0U;
    rt->xm6.fallback_cnt = 0U;

    struct z8_native_filmsim_photo ph_to;
    run_nfsp_shot(&ph_to, &psim, &cfg, 99U);
    assert(env.submit_calls == 1U);
    assert(env.cancel_calls == 1U);
    assert(rt->xm6.breaker_tripped == 1U);
    assert(rt->xm6.last_err == Z8_XM6_ERR_TIMEOUT);
    assert(rt->xm6.still_ok == 0U);
    /* Source MUST be 100% untouched byte-for-byte */
    assert(memcmp(g_host_dram, pristine_src, 2U * y_b) == 0);
    /* Shadow MUST be 0-diff against ARM NEON golden despite mid-execution scribble */
    assert(memcmp(ph_to.planes[0].y, gold_y, y_b) == 0);
    assert(memcmp(ph_to.planes[0].uv, gold_c, c_b) == 0);
    z8_nfsp_retire(&ph_to, psim.outer_addr);

    /* Next shot while breaker tripped: 0 submits, last_err stays TIMEOUT, 0-diff ARM NEON */
    env.behavior = MOCK_DSP_RUN_REAL;
    env.submit_calls = 0U;
    struct z8_native_filmsim_photo ph_tripped;
    run_nfsp_shot(&ph_tripped, &psim, &cfg, 99U);
    assert(env.submit_calls == 0U);
    assert(rt->xm6.breaker_tripped == 1U && rt->xm6.last_err == Z8_XM6_ERR_TIMEOUT);
    assert(memcmp(ph_tripped.planes[0].y, gold_y, y_b) == 0);
    assert(memcmp(ph_tripped.planes[0].uv, gold_c, c_b) == 0);
    z8_nfsp_retire(&ph_tripped, psim.outer_addr);

    /* Z8_FS_OP_XM6_RESET_BREAKER via filmsim_runtime_service_call_ctx */
    Z8FilmSimStatus st;
    uint32_t st_len = (uint32_t)sizeof(st);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_STATUS, NULL, 0U, &st, &st_len) == 0);
    assert((st.xm6_runtime_flags & Z8_XM6_FLAG_BREAKER_TRIPPED) != 0U);
    assert(st.xm6_last_err == Z8_XM6_ERR_TIMEOUT);

    st_len = (uint32_t)sizeof(st);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_RESET_BREAKER, NULL, 0U, &st, &st_len) == 0);
    assert(st_len == Z8_FILMSIM_STATUS_BYTES);
    assert((st.xm6_runtime_flags & Z8_XM6_FLAG_BREAKER_TRIPPED) == 0U);
    assert(st.xm6_last_err == Z8_XM6_ERR_OK);

    /* Shot after reset resumes XM6 hardware acceleration cleanly (1 fused submit) */
    env.submit_calls = 0U;
    struct z8_native_filmsim_photo ph_recovered;
    run_nfsp_shot(&ph_recovered, &psim, &cfg, 99U);
    assert(env.submit_calls == 1U && rt->xm6.still_ok == 1U);
    assert(memcmp(ph_recovered.planes[0].y, gold_y, y_b) == 0);
    assert(memcmp(ph_recovered.planes[0].uv, gold_c, c_b) == 0);
    z8_nfsp_retire(&ph_recovered, psim.outer_addr);

    /* (c5) Stage 1 HDF OK -> Stage 2 Grain Timeout (dirty rollback, via 2-pass unfused ops):
     *      source pristine, 0-diff ARM NEON fallback, and still_ok NOT falsely incremented! */
    const Z8Xm6BridgeOps *saved_ops_c5 = rt->xm6.ops;
    Z8Xm6BridgeOps unfused_ops_c5 = *saved_ops_c5;
    unfused_ops_c5.still_hdf_fused = NULL;
    rt->xm6.ops = &unfused_ops_c5;
    env.behavior = MOCK_DSP_RUN_REAL;
    env.use_slot39_override = 1;
    env.slot39_override = MOCK_DSP_TIMEOUT_CANCEL_OK;
    env.scribble_dst_on_timeout = 1;
    env.submit_calls = 0U;
    env.cancel_calls = 0U;
    rt->xm6.still_ok = 0U;

    struct z8_native_filmsim_photo ph_s2_to;
    run_nfsp_shot(&ph_s2_to, &psim, &cfg, 99U);
    rt->xm6.ops = saved_ops_c5;
    assert(env.submit_calls == 2U && env.cancel_calls == 1U);
    assert(rt->xm6.breaker_tripped == 1U && rt->xm6.last_err == Z8_XM6_ERR_TIMEOUT);
    assert(rt->xm6.still_ok == 0U); /* Audit Fix #3 verified! */
    assert(memcmp(g_host_dram, pristine_src, 2U * y_b) == 0);
    assert(memcmp(ph_s2_to.planes[0].y, gold_y, y_b) == 0);
    assert(memcmp(ph_s2_to.planes[0].uv, gold_c, c_b) == 0);
    z8_nfsp_retire(&ph_s2_to, psim.outer_addr);

    /* (c6) Stuck cancel (req_in_flight stays 1): V71.7-r4 returns Z8_XM6_STILL_HUNG_DMA (-2)
     *      and latches still_hung_dma=1 so caller NEVER frees shadow DMA buffer while DSP DMA
     *      may still write it! Safe RESET_BREAKER MUST refuse while req_in_flight==1. */
    env.use_slot39_override = 0;
    env.behavior = MOCK_DSP_TIMEOUT_STUCK;
    z8_xm6_reset_breaker(&rt->xm6);
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                            HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + y_b,
                            HOST_DRAM_DMA_BASE + 4U * y_b, HOST_DRAM_DMA_BASE + 5U * y_b,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_HUNG_DMA);
    assert(rt->xm6.req_in_flight == 1U);
    assert(rt->xm6.still_hung_dma == 1U);
    assert(rt->xm6.breaker_tripped == 1U);
    z8_xm6_reset_breaker(&rt->xm6);
    /* Safe reset MUST refuse while req_in_flight==1 -> breaker stays 1, err stays TIMEOUT */
    assert(rt->xm6.breaker_tripped == 1U && rt->xm6.last_err == Z8_XM6_ERR_TIMEOUT);
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                            HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + y_b,
                            HOST_DRAM_DMA_BASE + 4U * y_b, HOST_DRAM_DMA_BASE + 5U * y_b,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_FALLBACK_CLEAN);
    assert(rt->xm6.last_err == Z8_XM6_ERR_TIMEOUT);
    /* Simulate late callback retirement -> now RESET_BREAKER succeeds and clears still_hung_dma */
    assert(env.pending_req != NULL);
    env.pending_req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
    env.pending_req->callback(UINT32_C(0x42180003), env.pending_req);
    env.pending_req = NULL;
    assert(rt->xm6.req_in_flight == 0U);
    z8_xm6_reset_breaker(&rt->xm6);
    assert(rt->xm6.breaker_tripped == 0U && rt->xm6.still_hung_dma == 0U && rt->xm6.last_err == Z8_XM6_ERR_OK);
    env.behavior = MOCK_DSP_RUN_REAL;
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                            HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + y_b,
                            HOST_DRAM_DMA_BASE + 4U * y_b, HOST_DRAM_DMA_BASE + 5U * y_b,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_OK);

    assert(env.ext_work_zero_violations == 0U);
    z8_xm6_release_ext_ws(&rt->xm6);
    free(pristine_src);
    free(gold_y);
    free(gold_c);
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (c)\n");
}

/* ============================================================================
 * Test Group (d): Still Out-Of-Place HDF + In-Place Grain Chaining 0-diff
 * ============================================================================ */

static void test_group_d_still_hdf_grain_0diff(const uint8_t *zf_raw,
                                               const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (d)] Still Out-Of-Place (src->shadow) HDF + In-Place Grain chaining 0-diff...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct z8_xm6_bridge *b = (struct z8_xm6_bridge *)filmsim_host_alloc(sizeof(*b));
    z8_xm6_bridge_init(b, &hw);
    mock_env_bind_host_win(&env, 0x28U, b, (uint32_t)sizeof(*b), 0x41000000U);
    mock_env_bind_host_win(&env, 0x29U, (void *)zf_raw, FS_ZF_BUF_BYTES, 0x42000000U);

    /* (d1) Full-frame 256x192 NV16 across HDF levels & Grain EXACT/SHARP & intensity 1..6 (incl. map1!) */
    struct { uint8_t hdf, inten, size, blur; } cases[] = {
        { Z8_HDF_WEAK,   1U, 1U, Z8_ZF_BLUR_EXACT },
        { Z8_HDF_MEDIUM, 3U, 2U, Z8_ZF_BLUR_SHARP },
        { Z8_HDF_STRONG, 6U, 3U, Z8_ZF_BLUR_EXACT }, /* intensity=6 selects map1 + blur9! */
        { Z8_HDF_STRONG, 6U, 3U, Z8_ZF_BLUR_SHARP },
        { Z8_HDF_OFF,    5U, 3U, Z8_ZF_BLUR_SHARP }, /* Grain-only Y-only shadow alloc! */
    };

    for (size_t ci = 0U; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
        uint32_t w = 256U, h = 192U, st = 256U, yb = st * h;
        reset_host_dram_bump(b, 2U * yb);
        fill_scene_nv(g_host_dram, g_host_dram + yb, w, h, st, st, 0, (uint32_t)(40U + ci));
        uint8_t *orig = (uint8_t *)malloc(2U * yb);
        memcpy(orig, g_host_dram, 2U * yb);

        PhotoPlaneSpec sp = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)st, .c_st = (uint16_t)st,
            .ox = 0U, .oy = 0U,
            .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + yb,
            .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * yb
        };

        Z8FilmSimConfig cfg_xm6, cfg_arm;
        z8_filmsim_cfg_default(&cfg_xm6);
        cfg_xm6.film_style   = Z8_STYLE_NIKON_ZF;
        cfg_xm6.zf_intensity = cases[ci].inten;
        cfg_xm6.zf_size      = cases[ci].size;
        cfg_xm6.zf_blur_mode = cases[ci].blur;
        cfg_xm6.hdf_level    = cases[ci].hdf;
        cfg_xm6.xm6_mode     = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg_xm6, (uint32_t)(ci + 1U));

        cfg_arm = cfg_xm6;
        cfg_arm.xm6_mode = Z8_XM6_MODE_ARM_ONLY;
        z8_filmsim_cfg_finalize(&cfg_arm, (uint32_t)(ci + 1U));

        PhotoSim psim_x, psim_a;
        memset(&psim_x, 0, sizeof(psim_x));
        psim_x.xm6 = b; psim_x.zf_maps = zf_maps; psim_x.zf_raw_buf = zf_raw;
        psim_build_shot(&psim_x, &sp, 1U);

        memset(&psim_a, 0, sizeof(psim_a));
        psim_a.xm6 = b; psim_a.zf_maps = zf_maps; psim_a.zf_raw_buf = zf_raw;
        psim_build_shot(&psim_a, &sp, 1U);

        struct z8_native_filmsim_photo ph_x, ph_a;
        run_nfsp_shot(&ph_x, &psim_x, &cfg_xm6, (uint32_t)(100U + ci));
        /* Full-frame XM6 MUST skip copy_rows (0 map_source_calls) and skip CPU D-Cache clean (0 clean_calls)! */
        assert(psim_x.map_source_calls == 0U);
        assert(psim_x.clean_calls == 0U);
        /* Source MUST be 100% untouched! */
        assert(memcmp(g_host_dram, orig, 2U * yb) == 0);

        run_nfsp_shot(&ph_a, &psim_a, &cfg_arm, (uint32_t)(100U + ci));
        assert(count_diff_2d(ph_x.planes[0].y, ph_a.planes[0].y, w, h, st) == 0U);
        if (cases[ci].hdf != Z8_HDF_OFF) {
            assert(count_diff_2d(ph_x.planes[0].uv, ph_a.planes[0].uv, w, h, st) == 0U);
        } else {
            /* Grain-only keeps native uv_address directly without allocating shadow UV! */
            assert(ph_x.planes[0].uv == NULL && ph_x.planes[0].uv_dma == sp.c_dma);
        }

        z8_nfsp_retire(&ph_x, psim_x.outer_addr);
        z8_nfsp_retire(&ph_a, psim_a.outer_addr);
        free(orig);
    }

    /* (d2) Multi-strip width 1152x64 (> 1024 -> exercises GF(2) xorshift jump + halo_prev in-place) */
    {
        uint32_t w = 1152U, h = 64U, st = 1152U, yb = st * h;
        reset_host_dram_bump(b, 2U * yb);
        fill_scene_nv(g_host_dram, g_host_dram + yb, w, h, st, st, 0, 77U);

        PhotoPlaneSpec sp = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)st, .c_st = (uint16_t)st,
            .ox = 0U, .oy = 0U,
            .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + yb,
            .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * yb
        };
        for (uint8_t bm = 0U; bm <= 1U; ++bm) {
            Z8FilmSimConfig cfg_x, cfg_a;
            z8_filmsim_cfg_default(&cfg_x);
            cfg_x.film_style = Z8_STYLE_NIKON_ZF;
            cfg_x.zf_intensity = 6U;
            cfg_x.zf_size = 3U; /* blur 9 (r1=2, r2=2, r_tot=4) */
            cfg_x.zf_blur_mode = bm;
            cfg_x.hdf_level = Z8_HDF_MEDIUM;
            cfg_x.xm6_mode = Z8_XM6_MODE_AUTO;
            z8_filmsim_cfg_finalize(&cfg_x, 1U);
            cfg_a = cfg_x;
            cfg_a.xm6_mode = Z8_XM6_MODE_ARM_ONLY;
            z8_filmsim_cfg_finalize(&cfg_a, 1U);

            PhotoSim px, pa;
            memset(&px, 0, sizeof(px)); px.xm6 = b; px.zf_maps = zf_maps; px.zf_raw_buf = zf_raw;
            psim_build_shot(&px, &sp, 1U);
            memset(&pa, 0, sizeof(pa)); pa.xm6 = b; pa.zf_maps = zf_maps; pa.zf_raw_buf = zf_raw;
            psim_build_shot(&pa, &sp, 1U);

            struct z8_native_filmsim_photo phx, pha;
            run_nfsp_shot(&phx, &px, &cfg_x, 200U + bm);
            run_nfsp_shot(&pha, &pa, &cfg_a, 200U + bm);
            assert(count_diff_2d(phx.planes[0].y, pha.planes[0].y, w, h, st) == 0U);
            assert(count_diff_2d(phx.planes[0].uv, pha.planes[0].uv, w, h, st) == 0U);
            z8_nfsp_retire(&phx, px.outer_addr);
            z8_nfsp_retire(&pha, pa.outer_addr);
        }
    }

    /* (d3) Right-padded ROI (ox=0, oy=0, w=128 < sw=160, h=sh=96) verifying Audit Fix #1:
     *      must copy_rows so border columns [128..160) are preserved! */
    {
        uint32_t sw = 160U, sh = 96U, w = 128U, h = 96U, st = 192U, yb = st * sh;
        reset_host_dram_bump(b, 2U * yb);
        memset(g_host_dram, 0x5AU, 2U * yb); /* Distinct border pattern in columns [128..160) */
        fill_scene_nv(g_host_dram, g_host_dram + yb, w, h, st, st, 0, 88U);

        PhotoPlaneSpec sp = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)sw, .sh = (uint16_t)sh, .y_st = (uint16_t)st, .c_st = (uint16_t)st,
            .ox = 0U, .oy = 0U,
            .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + yb,
            .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * yb
        };
        Z8FilmSimConfig cfg_x, cfg_a;
        z8_filmsim_cfg_default(&cfg_x);
        cfg_x.film_style = Z8_STYLE_NIKON_ZF; cfg_x.zf_intensity = 3U; cfg_x.zf_size = 2U;
        cfg_x.zf_blur_mode = Z8_ZF_BLUR_SHARP; cfg_x.hdf_level = Z8_HDF_MEDIUM;
        cfg_x.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg_x, 1U);
        cfg_a = cfg_x; cfg_a.xm6_mode = Z8_XM6_MODE_ARM_ONLY; z8_filmsim_cfg_finalize(&cfg_a, 1U);

        PhotoSim px, pa;
        memset(&px, 0, sizeof(px)); px.xm6 = b; px.zf_maps = zf_maps; px.zf_raw_buf = zf_raw;
        psim_build_shot(&px, &sp, 1U);
        memset(&pa, 0, sizeof(pa)); pa.xm6 = b; pa.zf_maps = zf_maps; pa.zf_raw_buf = zf_raw;
        psim_build_shot(&pa, &sp, 1U);

        struct z8_native_filmsim_photo phx, pha;
        run_nfsp_shot(&phx, &px, &cfg_x, 300U);
        assert(px.map_source_calls > 0U); /* Audit Fix #1: did NOT skip copy_rows when roi_w < storage_width! */
        run_nfsp_shot(&pha, &pa, &cfg_a, 300U);
        /* Active region [0..128) AND right border [128..160) BOTH 0-diff! */
        assert(count_diff_2d(phx.planes[0].y, pha.planes[0].y, sw, sh, st) == 0U);
        assert(count_diff_2d(phx.planes[0].uv, pha.planes[0].uv, sw, sh, st) == 0U);
        z8_nfsp_retire(&phx, px.outer_addr);
        z8_nfsp_retire(&pha, pa.outer_addr);
    }

    /* (d4) Multi-plane partial XM6 fallback with SMALL before MEDIUM (Audit Fix #2):
     *      MAIN (256x192) succeeds on XM6; SMALL (64x48), MEDIUM (128x96), and letterboxed
     *      THUMBNAIL (160x120, ROI 128x96 @ (16,12)) have source OOB -> ARM fallback.
     *      Verifies hjob.analysis_index picks MEDIUM (not SMALL) so z8_hdf_apply_ex succeeds! */
    {
        uint32_t m_yb = 256U * 192U;
        uint32_t s_yb = 64U * 48U;
        uint32_t md_yb = 128U * 96U;
        uint32_t th_yb = 192U * 120U; /* stride 192, storage 160x120 */
        uint32_t off_main  = 0U;
        uint32_t off_small = (2U * m_yb + 511U) & ~511U;
        uint32_t off_med   = (off_small + 2U * s_yb + 511U) & ~511U;
        uint32_t off_thumb = (off_med + 2U * md_yb + 511U) & ~511U;
        uint32_t end_src   = (off_thumb + 2U * th_yb + 511U) & ~511U;
        reset_host_dram_bump(b, end_src);

        fill_scene_nv(g_host_dram + off_main,  g_host_dram + off_main + m_yb,   256U, 192U, 256U, 256U, 0, 91U);
        fill_scene_nv(g_host_dram + off_small, g_host_dram + off_small + s_yb,   64U,  48U,  64U,  64U, 0, 92U);
        fill_scene_nv(g_host_dram + off_med,   g_host_dram + off_med + md_yb,   128U,  96U, 128U, 128U, 0, 93U);
        memset(g_host_dram + off_thumb, 0x10U, 2U * th_yb);
        fill_scene_nv(g_host_dram + off_thumb + 12U * 192U + 16U,
                      g_host_dram + off_thumb + th_yb + 12U * 192U + 16U,
                      128U, 96U, 192U, 192U, 0, 94U);

        /* Place SMALL, MEDIUM, THUMBNAIL sources at 0x08c0000000+ (IOMMU OOB) while MAIN is at 0x0840000000 */
        PhotoPlaneSpec specs[4] = {
            { .role = Z8_PHOTO_MAIN, .w = 256, .h = 192, .sw = 256, .sh = 192, .y_st = 256, .c_st = 256,
              .y_dma = HOST_DRAM_DMA_BASE + off_main, .c_dma = HOST_DRAM_DMA_BASE + off_main + m_yb,
              .block_base = HOST_DRAM_DMA_BASE, .block_actual = end_src },
            { .role = Z8_PHOTO_SMALL, .w = 64, .h = 48, .sw = 64, .sh = 48, .y_st = 64, .c_st = 64,
              .y_dma = UINT64_C(0x08c0000000) + off_small, .c_dma = UINT64_C(0x08c0000000) + off_small + s_yb,
              .block_base = UINT64_C(0x08c0000000), .block_actual = end_src },
            { .role = Z8_PHOTO_MEDIUM, .w = 128, .h = 96, .sw = 128, .sh = 96, .y_st = 128, .c_st = 128,
              .y_dma = UINT64_C(0x08c0000000) + off_med, .c_dma = UINT64_C(0x08c0000000) + off_med + md_yb,
              .block_base = UINT64_C(0x08c0000000), .block_actual = end_src },
            { .role = Z8_PHOTO_THUMBNAIL, .w = 128, .h = 96, .sw = 160, .sh = 120, .y_st = 192, .c_st = 192,
              .ox = 16, .oy = 12,
              .y_dma = UINT64_C(0x08c0000000) + off_thumb, .c_dma = UINT64_C(0x08c0000000) + off_thumb + th_yb,
              .block_base = UINT64_C(0x08c0000000), .block_actual = end_src },
        };

        Z8FilmSimConfig cfg;
        z8_filmsim_cfg_default(&cfg);
        cfg.film_style = Z8_STYLE_NIKON_ZF; cfg.zf_intensity = 3U; cfg.zf_size = 2U;
        cfg.zf_blur_mode = Z8_ZF_BLUR_SHARP; cfg.hdf_level = Z8_HDF_MEDIUM;
        cfg.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg, 1U);

        PhotoSim px;
        memset(&px, 0, sizeof(px)); px.xm6 = b; px.zf_maps = zf_maps; px.zf_raw_buf = zf_raw;
        psim_build_shot(&px, specs, 4U);

        struct z8_native_filmsim_photo phx;
        run_nfsp_shot(&phx, &px, &cfg, 400U); /* Must reach Z8_NFSP_READY, NOT Z8_HDF_E_FORMAT! */
        assert(phx.kernel_result == Z8_FS_OK);
        assert((phx.last_stages_applied & (Z8_FS_STAGE_HDF | Z8_FS_STAGE_GRAIN)) ==
               (Z8_FS_STAGE_HDF | Z8_FS_STAGE_GRAIN));
        z8_nfsp_retire(&phx, px.outer_addr);
    }

    assert(env.ext_work_zero_violations == 0U);
    assert(env.dcache_oversize_violations == 0U && env.dcache_unaligned_violations == 0U);
    z8_xm6_release_ext_ws(b);
    filmsim_host_free(b);
    mock_env_destroy(&env);
    printf("  PASS (d)\n");
}

/* ============================================================================
 * Test Group (e): Live Mode 2 NV12 HDF Slot 41 Pre-Clean + Post-Invalidate 0-diff
 * ============================================================================ */

static void test_group_e_live_mode2_hdf_0diff(void)
{
    printf("[Test (e)] Live Mode 2 NV12 HDF (Slot 41 LIVE_256_YC, 1024x680 & 1024x682) pre-clean + post-inv 0-diff...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);

    uint8_t *arm_ws = (uint8_t *)filmsim_host_alloc(Z8_FILMSIM_WORKSPACE_BYTES);
    uint32_t heights[2] = { 680U, 682U };
    uint8_t  levels[3]  = { Z8_HDF_WEAK, Z8_HDF_MEDIUM, Z8_HDF_STRONG };

    for (size_t hi = 0U; hi < 2U; ++hi) {
        uint32_t w = 1024U, h = heights[hi];
        uint32_t y_bytes = w * h;
        uint32_t c_bytes = w * (h >> 1);
        uint32_t uv_off  = (y_bytes + 63U) & ~63U;

        for (size_t li = 0U; li < 3U; ++li) {
            reset_host_dram_bump(&rt->xm6, uv_off + c_bytes);
            uint8_t *xm6_y = g_host_dram;
            uint8_t *xm6_c = g_host_dram + uv_off;
            uint8_t *arm_y = (uint8_t *)malloc(y_bytes);
            uint8_t *arm_c = (uint8_t *)malloc(c_bytes);
            fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, (uint32_t)(hi * 10U + li));
            memcpy(arm_y, xm6_y, y_bytes);
            memcpy(arm_c, xm6_c, c_bytes);

            /* Pass 0x0c4.. CPU alias to also verify alias stripping in Live path */
            uint64_t y_alias = HOST_DRAM_DMA_BASE + UINT64_C(0x400000000);
            uint64_t c_alias = y_alias + uv_off;

            env.dcache_log_count = 0U;
            env.submit_calls = 0U;
            uint32_t prev_live_ok = rt->xm6.live_ok;
            int rc = z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                          xm6_y, xm6_c, y_alias, c_alias,
                                          w, h, w, w, levels[li]);
            assert(rc == Z8_XM6_LIVE_OK);
            assert(env.submit_calls == 1U);
            assert(rt->xm6.live_ok == prev_live_ok + 1U);
            assert(rt->xm6.last_live_us > 0U);

            /* Verify BOTH pre-submit clean (after_submits==0) AND post-submit invalidate (after_submits==1)
             * covered both y_cpu (chunked <= 512 KiB!) and c_cpu! */
            uint32_t pre_y = 0U, pre_c = 0U, post_y = 0U, post_c = 0U;
            uintptr_t y0 = (uintptr_t)xm6_y, y1 = y0 + y_bytes;
            uintptr_t c0 = (uintptr_t)xm6_c, c1 = c0 + c_bytes;
            for (uint32_t i = 0U; i < env.dcache_log_count; ++i) {
                uintptr_t a0 = (uintptr_t)env.dcache_log[i].addr;
                uintptr_t a1 = a0 + env.dcache_log[i].bytes;
                if (env.dcache_log[i].after_submits == 0U) {
                    if (a0 >= y0 && a1 <= ((y1 + 63U) & ~(uintptr_t)63U)) pre_y += env.dcache_log[i].bytes;
                    if (a0 >= c0 && a1 <= ((c1 + 63U) & ~(uintptr_t)63U)) pre_c += env.dcache_log[i].bytes;
                } else {
                    if (a0 >= y0 && a1 <= ((y1 + 63U) & ~(uintptr_t)63U)) post_y += env.dcache_log[i].bytes;
                    if (a0 >= c0 && a1 <= ((c1 + 63U) & ~(uintptr_t)63U)) post_c += env.dcache_log[i].bytes;
                }
            }
            assert(pre_y >= y_bytes && pre_c >= c_bytes);
            assert(post_y >= y_bytes && post_c >= c_bytes);

            /* Compare 0-diff vs ARM NEON z8_hdf_live_nv12_1024 */
            assert(z8_hdf_live_nv12_1024(arm_y, w, arm_c, w, h, levels[li], 0U,
                                         NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
            assert(memcmp(xm6_y, arm_y, y_bytes) == 0);
            assert(memcmp(xm6_c, arm_c, c_bytes) == 0);

            free(arm_y);
            free(arm_c);
        }
    }

    /* V71.7-r5:
     *   (1) Live Photo z8_xm6_live_hdf_nv12() on EVF 1280x852 MUST return Z8_XM6_LIVE_FALLBACK
     *       with 0 DSP submits (Live Photo remains strictly 1024x{680,682});
     *   (2) Layer 0 EVF preview z8_xm6_preview_hdf_nv12() on 1280x852 runs 0-diff via Slot 41
     *       LIVE_EVF_256_YC across WEAK/MEDIUM/STRONG against ARM z8_hdf_live_nv12_1280;
     *   (3) z8_xm6_preview_hdf_nv12() on LCD 1024x682 runs 0-diff when idle, uses 0 ms fast-skip
     *       when still_in_flight==1, AND 3 preview timeouts NEVER touch live_soft_disabled or
     *       live_timeout_streak so Live Photo 30fps (z8_xm6_live_hdf_nv12) stays 100% accelerated! */
    {
        uint32_t w = 1280U, h = 852U;
        uint32_t y_bytes = w * h;
        uint32_t c_bytes = w * (h >> 1);
        uint32_t uv_off  = (y_bytes + 63U) & ~63U;
        reset_host_dram_bump(&rt->xm6, uv_off + c_bytes);
        uint64_t y_alias = HOST_DRAM_DMA_BASE + UINT64_C(0x400000000);
        uint64_t c_alias = y_alias + uv_off;

        env.submit_calls = 0U;
        assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                    g_host_dram, g_host_dram + uv_off,
                                    y_alias, c_alias, w, h, w, w, Z8_HDF_STRONG) == Z8_XM6_LIVE_FALLBACK);
        assert(env.submit_calls == 0U);

        uint8_t *arm_y = (uint8_t *)malloc(y_bytes);
        uint8_t *arm_c = (uint8_t *)malloc(c_bytes);
        assert(arm_y && arm_c);
        for (size_t li = 0U; li < 3U; ++li) {
            uint8_t *xm6_y = g_host_dram;
            uint8_t *xm6_c = g_host_dram + uv_off;
            fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, 91U + (uint32_t)li);
            memcpy(arm_y, xm6_y, y_bytes);
            memcpy(arm_c, xm6_c, c_bytes);

            env.submit_calls = 0U;
            assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                           xm6_y, xm6_c, y_alias, c_alias,
                                           w, h, w, w, levels[li]) == Z8_XM6_LIVE_OK);
            assert(env.submit_calls == 1U);
            assert(z8_hdf_live_nv12_1280(arm_y, w, arm_c, w, h, levels[li], 0U,
                                         NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
            assert(memcmp(xm6_y, arm_y, y_bytes) == 0);
            assert(memcmp(xm6_c, arm_c, c_bytes) == 0);
        }
        free(arm_y);
        free(arm_c);
    }
    {
        uint32_t w = 1024U, h = 682U;
        uint32_t y_bytes = w * h;
        uint32_t c_bytes = w * (h >> 1);
        uint32_t uv_off  = (y_bytes + 63U) & ~63U;
        reset_host_dram_bump(&rt->xm6, uv_off + c_bytes);
        uint8_t *xm6_y = g_host_dram;
        uint8_t *xm6_c = g_host_dram + uv_off;
        uint8_t *arm_y = (uint8_t *)malloc(y_bytes);
        uint8_t *arm_c = (uint8_t *)malloc(c_bytes);
        fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, 77U);
        memcpy(arm_y, xm6_y, y_bytes);
        memcpy(arm_c, xm6_c, c_bytes);
        uint64_t y_alias = HOST_DRAM_DMA_BASE + UINT64_C(0x400000000);
        uint64_t c_alias = y_alias + uv_off;

        /* V71.8 WYSIWYG burst arbitration:
         *   - is_preview (z8_xm6_preview_hdf_nv12) during still_in_flight==1 -> 0 ms fast-skip
         *     (0 sleeps, 0 submits, 0 waiters, bumps FPT1 wysiwyg_burst_skips) so Still never stalls!
         *   - Live Photo (z8_xm6_live_hdf_nv12, is_preview==0) during still_in_flight==1 ->
         *     waits up to Z8_XM6_LIVE_WAIT_MS (26 ms), succeeds on mid-wait Still yield at 19 ms,
         *     and falls back cleanly after 26 ms with 0 waiter leak if held!
         *   - Busy Core 0 WITH still_in_flight==0 -> preview waits up to Z8_XM6_PREVIEW_WAIT_MS (16 ms). */
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        uint32_t prev_skips = fpt->wysiwyg_burst_skips;
        __atomic_store_n(&rt->xm6.xm6_busy, 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&rt->xm6.still_in_flight, 1U, __ATOMIC_RELEASE);
        uint32_t prev_sleeps = env.sleep_calls;
        env.submit_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
        assert(env.submit_calls == 0U && env.sleep_calls == prev_sleeps && rt->xm6.waiters == 0U);
        assert(fpt->wysiwyg_burst_skips == prev_skips + 1U);

        /* Also fast-skips in 0 ms when BOTH xm6_busy==1 and still_in_flight==1 */
        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
        assert(env.submit_calls == 0U && env.sleep_calls == prev_sleeps && rt->xm6.waiters == 0U);
        assert(fpt->wysiwyg_burst_skips == prev_skips + 2U);

        /* Live Photo (is_preview==0) while still_in_flight==1: waits up to 26 ms and succeeds on yield at 19 ms */
        env.release_busy_bridge = &rt->xm6;
        env.release_busy_after_sleeps = 19U;
        prev_sleeps = env.sleep_calls;
        env.submit_calls = 0U;
        assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                    xm6_y, xm6_c, y_alias, c_alias,
                                    w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_OK);
        assert(env.submit_calls == 1U && env.sleep_calls == prev_sleeps + 19U);
        assert(rt->xm6.waiters == 0U);
        assert(z8_hdf_live_nv12_1024(arm_y, w, arm_c, w, h, Z8_HDF_MEDIUM, 0U,
                                     NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
        assert(memcmp(xm6_y, arm_y, y_bytes) == 0 && memcmp(xm6_c, arm_c, c_bytes) == 0);

        /* Live Photo held past 26 ms while still_in_flight==1 -> bounded 26 ms fallback with 0 waiter leak */
        fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, 77U);
        memcpy(arm_y, xm6_y, y_bytes);
        memcpy(arm_c, xm6_c, c_bytes);
        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&rt->xm6.still_in_flight, 1U, __ATOMIC_RELEASE);
        prev_sleeps = env.sleep_calls;
        env.submit_calls = 0U;
        assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                    xm6_y, xm6_c, y_alias, c_alias,
                                    w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
        assert(env.submit_calls == 0U && env.sleep_calls == prev_sleeps + 26U && rt->xm6.waiters == 0U);

        __atomic_store_n(&rt->xm6.still_in_flight, 0U, __ATOMIC_RELEASE);
        prev_sleeps = env.sleep_calls;
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
        assert(env.submit_calls == 0U && env.sleep_calls == prev_sleeps + Z8_XM6_PREVIEW_WAIT_MS);
        __atomic_store_n(&rt->xm6.xm6_busy, 0U, __ATOMIC_RELEASE);

        /* Idle Core 0 -> LCD 1024x682 preview runs 0-diff via Slot 41 LIVE_256_YC */
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_OK);
        assert(z8_hdf_live_nv12_1024(arm_y, w, arm_c, w, h, Z8_HDF_MEDIUM, 0U,
                                     NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
        assert(memcmp(xm6_y, arm_y, y_bytes) == 0 && memcmp(xm6_c, arm_c, c_bytes) == 0);

        /* 3 drained preview timeouts -> NEVER writes live_soft_disabled or live_timeout_streak! */
        env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
        for (int t = 0; t < 3; ++t) {
            env.clock_us += Z8_XM6_LIVE_BACKOFF_US + 1000ULL;
            assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                           xm6_y, xm6_c, y_alias, c_alias,
                                           w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_SKIP_DIRTY);
        }
        assert(rt->xm6.breaker_tripped == 0U);
        assert(rt->xm6.live_soft_disabled == 0U && rt->xm6.live_timeout_streak == 0U);
        assert(rt->xm6.preview_timeout_streak == 3U && rt->xm6.preview_backoff_until_us > 0U);

        /* While preview is in its 5s cooldown, Live Photo 30fps STILL uses XM6 immediately! */
        env.behavior = MOCK_DSP_RUN_REAL;
        env.submit_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
        assert(env.submit_calls == 0U);
        assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                    xm6_y, xm6_c, y_alias, c_alias,
                                    1024U, 680U, 1024U, 1024U, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_OK);
        assert(env.submit_calls == 1U);

        /* After 5s preview cooldown expires, preview auto-recovers cleanly without menu edit! */
        env.clock_us += Z8_XM6_LIVE_BACKOFF_US + 1000ULL;
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_OK);
        assert(rt->xm6.preview_timeout_streak == 0U && rt->xm6.preview_backoff_until_us == 0U);

        free(arm_y);
        free(arm_c);
    }

    /* End-to-end filmsim_runtime Mode 2 triple-buffer + 2-tier soft Live backoff -> ARM NEON recovery */
    reset_host_dram_bump(&rt->xm6, 0U);
    atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
    atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
    assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
    rt->live_ws_ready = 1U;
    Z8FilmSimConfig lcfg;
    z8_filmsim_cfg_default(&lcfg);
    lcfg.hdf_level = Z8_HDF_MEDIUM;
    lcfg.live_link = Z8_LIVE_LINK_ON;
    lcfg.xm6_mode  = Z8_XM6_MODE_AUTO;
    z8_filmsim_cfg_finalize(&lcfg, 1U);
    filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);
    assert(filmsim_runtime_live_mode() == FILMSIM_LIVE_MODE_FULL_CPU2);

    /* Idle step with no pending frame MUST return did_work == 0 (CPU2 hot-spin fix) */
    assert(filmsim_live_worker_step(rt) == 0);

    /* Frame 1: XM6 Live succeeds via filmsim_live_worker_step -> 0-diff */
    uint8_t *sub_y = NULL, *sub_uv = NULL;
    unsigned ys = 0U, uvs = 0U;
    int sl = filmsim_runtime_live_begin_submit_nv12(1024U, 680U, &sub_y, &sub_uv, &ys, &uvs);
    assert(sl >= 0 && ys == 1024U && uvs == 1024U);
    fill_scene_nv(sub_y, sub_uv, 1024U, 680U, 1024U, 1024U, 1, 55U);
    uint8_t *ref_y = (uint8_t *)malloc(1024U * 680U);
    uint8_t *ref_c = (uint8_t *)malloc(1024U * 340U);
    memcpy(ref_y, sub_y, 1024U * 680U);
    memcpy(ref_c, sub_uv, 1024U * 340U);
    filmsim_runtime_live_commit_submit_nv12(sl, 1024U, 680U, 10000U, 1);

    uint32_t prev_submits = env.submit_calls;
    assert(filmsim_live_worker_step(rt) == 1);
    assert(env.submit_calls == prev_submits + 1U);
    const uint8_t *acq_y = NULL, *acq_uv = NULL;
    unsigned aw = 0U, ah = 0U;
    uint64_t agen = 0U;
    assert(filmsim_runtime_live_acquire_nv12(&acq_y, &acq_uv, &aw, &ah, &agen, NULL) == 1);
    assert(aw == 1024U && ah == 680U && agen == 1U);
    assert(z8_hdf_live_nv12_1024(ref_y, 1024U, ref_c, 1024U, 680U, Z8_HDF_MEDIUM, 0U,
                                 NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
    assert(memcmp(acq_y, ref_y, 1024U * 680U) == 0);
    assert(memcmp(acq_uv, ref_c, 1024U * 340U) == 0);
    filmsim_runtime_live_release();

    /* Frame 2: Live XM6 drained timeout -> skip 1 torn frame, enter Tier-1 soft Live backoff
     *          WITHOUT tripping hard global breaker_tripped! */
    env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
    env.cancel_calls = 0U;
    sl = filmsim_runtime_live_begin_submit_nv12(1024U, 680U, &sub_y, &sub_uv, &ys, &uvs);
    assert(sl >= 0);
    fill_scene_nv(sub_y, sub_uv, 1024U, 680U, 1024U, 1024U, 1, 56U);
    filmsim_runtime_live_commit_submit_nv12(sl, 1024U, 680U, 20000U, 1);
    assert(filmsim_live_worker_step(rt) == 1);
    assert(env.cancel_calls == 1U);
    assert(rt->xm6.breaker_tripped == 0U);
    assert(rt->xm6.live_timeout_streak == 1U && rt->xm6.live_backoff_until_us > 0U);
    assert(atomic_load(&rt->live_skipped) == 1U);

    /* Frame 3: Within 5s soft backoff -> immediate ARM NEON grading succeeds with 0-diff! */
    env.behavior = MOCK_DSP_RUN_REAL;
    prev_submits = env.submit_calls;
    sl = filmsim_runtime_live_begin_submit_nv12(1024U, 680U, &sub_y, &sub_uv, &ys, &uvs);
    assert(sl >= 0);
    fill_scene_nv(sub_y, sub_uv, 1024U, 680U, 1024U, 1024U, 1, 57U);
    memcpy(ref_y, sub_y, 1024U * 680U);
    memcpy(ref_c, sub_uv, 1024U * 340U);
    filmsim_runtime_live_commit_submit_nv12(sl, 1024U, 680U, 30000U, 1);
    assert(filmsim_live_worker_step(rt) == 1);
    assert(env.submit_calls == prev_submits); /* 0 XM6 submits while backed off */
    assert(filmsim_runtime_live_acquire_nv12(&acq_y, &acq_uv, &aw, &ah, &agen, NULL) == 1);
    assert(agen == 2U);
    assert(z8_hdf_live_nv12_1024(ref_y, 1024U, ref_c, 1024U, 680U, Z8_HDF_MEDIUM, 0U,
                                 NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
    assert(memcmp(acq_y, ref_y, 1024U * 680U) == 0);
    assert(memcmp(acq_uv, ref_c, 1024U * 340U) == 0);
    filmsim_runtime_live_release();

    assert(env.ext_work_zero_violations == 0U);
    assert(env.dcache_oversize_violations == 0U && env.dcache_unaligned_violations == 0U);
    z8_xm6_release_ext_ws(&rt->xm6);

    atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    free(ref_y);
    free(ref_c);
    filmsim_host_free(arm_ws);
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (e)\n");
}

/* ============================================================================
 * Test Group (f): Z8_FS_OP_XM6_DIAG 4/4 diff_bytes == 0 + No-HW Safe ran_mask == 0
 * ============================================================================ */

static void test_group_f_xm6_diag(const uint8_t *zf_raw)
{
    printf("[Test (f)] Z8_FS_OP_XM6_DIAG 4/4 diff_bytes == 0 + no-HW safe ran_mask == 0...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);

    /* (f1) No-hardware / QEMU states -> safe return ran_mask == 0, 0 submits */
    Z8Xm6DiagResult diag;
    uint32_t dlen = (uint32_t)sizeof(diag);

    /* ctx == NULL (dormant on QEMU) */
    assert(filmsim_runtime_service_call_ctx(NULL, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(dlen == Z8_XM6_DIAG_BYTES);
    assert(diag.magic == Z8_XM6_DIAG_MAGIC && diag.version == Z8_XM6_DIAG_VERSION &&
           diag.bytes == Z8_XM6_DIAG_BYTES);
    assert(diag.ran_mask == 0U && diag.passed_mask == 0U);

    /* ctx != NULL, QEMU state=0 */
    env.core0_state = 0U;
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.hw_state == 0U && diag.ran_mask == 0U && diag.passed_mask == 0U);
    assert(env.submit_calls == 0U);

    /* loader_fault != 0 */
    env.core0_state = 2U;
    env.loader_fault = 1U;
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.loader_fault == 1U && diag.ran_mask == 0U && diag.passed_mask == 0U);
    assert(env.submit_calls == 0U);

    /* Invalid req_bytes != 0 or undersized resp -> -1 */
    uint8_t dummy = 0U;
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, &dummy, 1U, &diag, &dlen) == -1);
    dlen = 16U;
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == -1);

    /* (f2) Hardware READY WITH real ZF_GRAIN.BIN (loaded into rt->zf_grain_buf) -> 4/4 diff_bytes == 0! */
    env.loader_fault = 0U;
    env.fw_loaded = 1U;
    env.core0_state = 2U;
    rt->zf_grain_buf = filmsim_host_alloc(FS_ZF_BUF_BYTES);
    memcpy(rt->zf_grain_buf, zf_raw, Z8_XM6_ZFG1_FILE_BYTES);
    rt->zf_maps_loaded = 1U;
    mock_env_bind_host_win(&env, 0x29U, rt->zf_grain_buf, FS_ZF_BUF_BYTES, 0x42000000U);

    g_host_dram_bump = 0U;
    env.submit_calls = 0U;
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(dlen == Z8_XM6_DIAG_BYTES);
    assert(diag.magic == Z8_XM6_DIAG_MAGIC && diag.version == 1U && diag.bytes == 64U);
    assert(diag.hw_state == 2U && diag.loader_fault == 0U && diag.fw_loaded == 1U);
    assert(diag.breaker_tripped == 0U);
    assert(diag.ran_mask == Z8_XM6_DIAG_ALL_MASK);
    assert(diag.passed_mask == Z8_XM6_DIAG_ALL_MASK);
    assert(diag.diff_grain_exact == 0U);
    assert(diag.diff_grain_sharp == 0U);
    assert(diag.diff_hdf_still == 0U);
    assert(diag.diff_hdf_live == 0U);
    assert(diag.us_grain_exact > 0U && diag.us_grain_sharp > 0U &&
           diag.us_hdf_still > 0U && diag.us_hdf_live > 0U);
    assert(diag.dsp_status_last == Z8_XM6_DSP_OK);
    assert(env.submit_calls == 4U && env.slot39_calls == 2U && env.slot41_calls == 2U);

    /* Status flags MUST now report DIAG_RAN | DIAG_PASSED | HW_READY */
    Z8FilmSimStatus st;
    uint32_t slen = (uint32_t)sizeof(st);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_STATUS, NULL, 0U, &st, &slen) == 0);
    assert((st.xm6_runtime_flags & (Z8_XM6_FLAG_HW_READY | Z8_XM6_FLAG_DIAG_RAN | Z8_XM6_FLAG_DIAG_PASSED))
           == (Z8_XM6_FLAG_HW_READY | Z8_XM6_FLAG_DIAG_RAN | Z8_XM6_FLAG_DIAG_PASSED));

    /* (f3) Hardware READY WITHOUT ZF_GRAIN.BIN (synthetic maps in Class 0x24) -> 4/4 diff_bytes == 0! */
    filmsim_host_free(rt->zf_grain_buf);
    rt->zf_grain_buf = NULL;
    rt->zf_maps_loaded = 0U;
    g_zf_grain_host_path = NULL; /* Simulate missing card file */
    g_host_dram_bump = 0U;
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == Z8_XM6_DIAG_ALL_MASK && diag.passed_mask == Z8_XM6_DIAG_ALL_MASK);
    assert(diag.diff_grain_exact == 0U && diag.diff_grain_sharp == 0U &&
           diag.diff_hdf_still == 0U && diag.diff_hdf_live == 0U);

    /* (f4) Class 0x24 OOB (>= 0x08c0000000): Audit Fix #6 verifies dsp_status_last == 0xDEADBEEF (NOT 0!) */
    g_host_dram_bump = 0U;
    g_plat_alloc_force_oob = 1;
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    g_plat_alloc_force_oob = 0;
    assert(diag.ran_mask == Z8_XM6_DIAG_ALL_MASK && diag.passed_mask == 0U);
    assert(diag.dsp_status_last == Z8_XM6_DSP_STATUS_SENTINEL);
    assert(diag.diff_grain_exact == UINT32_C(0xffffffff));

    /* (f5) stopped == 1 / pool_suspended == 1 guard: safe return ran_mask == 0 with explicit skip codes */
    atomic_store_explicit(&rt->pool_suspended, 1U, memory_order_release);
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == 0U && diag.passed_mask == 0U);
    assert(diag.dsp_status_last == Z8_XM6_DIAG_SKIP_SUSPENDED);
    atomic_store_explicit(&rt->pool_suspended, 0U, memory_order_release);

    assert(env.ext_work_zero_violations == 0U);
    assert(env.dcache_oversize_violations == 0U && env.dcache_unaligned_violations == 0U);
    filmsim_host_free(rt->zf_grain_buf);
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (f)\n");
}

/* ============================================================================
 * Test Group (g): P0 ext_ws != 0 Lifecycle, 2-Tier Live Breaker, Post-CB Mailbox Wait,
 *                 Hung-DMA Quarantine, & Explicit Diag Skip Codes (0xF1..0xF7)
 * ============================================================================ */

static void test_group_g_silicon_hardening(void)
{
    printf("[Test (g)] P0 ext_ws!=0 lifecycle, 2-tier breaker, post-CB mailbox wait, hung-DMA quarantine & 0xF1..0xF7...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);

    uint32_t w = 128U, h = 128U, y_b = w * h, c_b = w * h;
    uint32_t lv_w = 1024U, lv_h = 680U;
    uint32_t lv_y_b = lv_w * lv_h;
    uint32_t lv_uv_off = (lv_y_b + 63U) & ~63U;
    uint32_t lv_c_b = lv_w * (lv_h >> 1);
    uint32_t manual_end = (lv_uv_off + lv_c_b + 8U * y_b + 511U) & ~511U;
    reset_host_dram_bump(&rt->xm6, manual_end);

    uint8_t *lv_y = g_host_dram;
    uint8_t *lv_c = g_host_dram + lv_uv_off;
    uint64_t lv_y_dma = HOST_DRAM_DMA_BASE;
    uint64_t lv_c_dma = HOST_DRAM_DMA_BASE + lv_uv_off;
    uint32_t st_off = (lv_uv_off + lv_c_b + 511U) & ~511U;
    uint64_t st_sy = HOST_DRAM_DMA_BASE + st_off;
    uint64_t st_sc = st_sy + y_b;
    uint64_t st_dy = st_sc + c_b;
    uint64_t st_dc = st_dy + y_b;
    fill_scene_nv(lv_y, lv_c, lv_w, lv_h, lv_w, lv_w, 1, 71U);
    fill_scene_nv(g_host_dram + st_off, g_host_dram + st_off + y_b, w, h, w, w, 0, 72U);

    /* (g1) Lazy 512 KiB ext_ws: 0 B while dormant -> alloc fail never uses 0 -> alloc & reuse -> UAF-safe release */
    assert(rt->xm6.ext_ws_dsp_va == 0U && rt->xm6.ext_ws_blk.handle == NULL);
    env.alloc_force_fail = 1;
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, st_sy, st_sc, st_dy, st_dc,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_FALLBACK_CLEAN);
    assert(rt->xm6.last_err == Z8_XM6_ERR_ALLOC_FAIL && env.submit_calls == 0U);
    assert(rt->xm6.ext_ws_dsp_va == 0U);
    env.alloc_force_fail = 0;

    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, st_sy, st_sc, st_dy, st_dc,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_OK);
    uint32_t first_ext_va = rt->xm6.ext_ws_dsp_va;
    assert(first_ext_va != 0U && (first_ext_va & 63U) == 0U && rt->xm6.ext_ws_blk.handle != NULL);
    /* Second HDF reuses existing ext_ws without reallocating */
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, st_sy, st_sc, st_dy, st_dc,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_OK);
    assert(rt->xm6.ext_ws_dsp_va == first_ext_va);
    /* Refuse release while mailbox is busy (UAF guard) */
    env.mailbox_forced_busy = 1;
    z8_xm6_release_ext_ws(&rt->xm6);
    assert(rt->xm6.ext_ws_dsp_va == first_ext_va);
    env.mailbox_forced_busy = 0;
    /* Clean release when idle */
    z8_xm6_release_ext_ws(&rt->xm6);
    assert(rt->xm6.ext_ws_dsp_va == 0U && rt->xm6.ext_ws_blk.handle == NULL);

    /* (g2) 2-Tier Breaker: Live soft backoff (5s streak 1..2, soft-disable at streak 3)
     *      keeps Still HDF 100% active on XM6 (breaker_tripped == 0)! */
    reset_host_dram_bump(&rt->xm6, manual_end);
    env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
    assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO, lv_y, lv_c, lv_y_dma, lv_c_dma,
                                lv_w, lv_h, lv_w, lv_w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_SKIP_DIRTY);
    assert(rt->xm6.breaker_tripped == 0U && rt->xm6.live_timeout_streak == 1U &&
           rt->xm6.live_soft_disabled == 0U && rt->xm6.live_backoff_until_us > env.clock_us &&
           rt->xm6.last_err == Z8_XM6_ERR_TIMEOUT);

    /* Immediately backed off -> 0 submits on Live, while Still HDF succeeds on XM6! */
    env.behavior = MOCK_DSP_RUN_REAL;
    uint32_t prev_sub = env.submit_calls;
    assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO, lv_y, lv_c, lv_y_dma, lv_c_dma,
                                lv_w, lv_h, lv_w, lv_w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
    assert(env.submit_calls == prev_sub);
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, st_sy, st_sc, st_dy, st_dc,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_OK);
    assert(env.submit_calls == prev_sub + 1U);

    /* Advance 5s -> streak 2 -> Still active; advance 5s -> streak 3 -> live_soft_disabled=1! */
    env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
    env.clock_us += Z8_XM6_LIVE_BACKOFF_US + 1000ULL;
    assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO, lv_y, lv_c, lv_y_dma, lv_c_dma,
                                lv_w, lv_h, lv_w, lv_w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_SKIP_DIRTY);
    assert(rt->xm6.breaker_tripped == 0U && rt->xm6.live_timeout_streak == 2U &&
           rt->xm6.live_soft_disabled == 0U);

    env.clock_us += Z8_XM6_LIVE_BACKOFF_US + 1000ULL;
    assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO, lv_y, lv_c, lv_y_dma, lv_c_dma,
                                lv_w, lv_h, lv_w, lv_w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_SKIP_DIRTY);
    assert(rt->xm6.breaker_tripped == 0U && rt->xm6.live_timeout_streak == 3U &&
           rt->xm6.live_soft_disabled == 1U);

    /* Even +20s later, soft-disabled Live skips with 0 submits while Still HDF still works! */
    env.behavior = MOCK_DSP_RUN_REAL;
    env.clock_us += 20000000ULL;
    prev_sub = env.submit_calls;
    assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO, lv_y, lv_c, lv_y_dma, lv_c_dma,
                                lv_w, lv_h, lv_w, lv_w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
    assert(env.submit_calls == prev_sub);
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, st_sy, st_sc, st_dy, st_dc,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_OK);

    /* Config change via Z8_FS_OP_SET auto-clears soft Live backoff -> Live recovers! */
    Z8FilmSimConfig new_cfg;
    z8_filmsim_cfg_default(&new_cfg);
    new_cfg.hdf_level = Z8_HDF_STRONG;
    new_cfg.live_link = Z8_LIVE_LINK_ON;
    new_cfg.xm6_mode = Z8_XM6_MODE_AUTO;
    z8_filmsim_cfg_finalize(&new_cfg, 2U);
    uint32_t rlen = 0U;
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_SET, &new_cfg, Z8_FILMSIM_CFG_BYTES, NULL, &rlen) == 0);
    assert(rt->xm6.live_soft_disabled == 0U && rt->xm6.live_timeout_streak == 0U);
    assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO, lv_y, lv_c, lv_y_dma, lv_c_dma,
                                lv_w, lv_h, lv_w, lv_w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_OK);

    /* (g3) Post-callback mailbox race (0x40c90fb0 -> 0x40c90fcc): submit waits for idle! */
    env.mailbox_post_cb_busy_polls = 3U;
    env.mailbox_read_calls = 0U;
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, st_sy, st_sc, st_dy, st_dc,
                            w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
           == Z8_XM6_STILL_OK);
    assert(env.mailbox_busy_countdown == 0U && env.mailbox_read_calls >= 4U);
    env.mailbox_post_cb_busy_polls = 0U;

    /* (g4) Hung Live DMA (MOCK_DSP_TIMEOUT_STUCK): returns -2 (Z8_XM6_LIVE_HUNG_DMA),
     *      trips hard global breaker_tripped==1, does NOT post-timeout dcache_civac,
     *      and quarantines triple-buffer slot as FS_TB_QUARANTINED! */
    reset_host_dram_bump(&rt->xm6, 0U);
    atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
    atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
    assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
    rt->live_ws_ready = 1U;
    filmsim_publish_cfg(rt, &new_cfg, 1U, 1U, 2U);

    uint8_t *sub_y = NULL, *sub_uv = NULL;
    unsigned ys = 0U, uvs = 0U;
    int sl = filmsim_runtime_live_begin_submit_nv12(1024U, 680U, &sub_y, &sub_uv, &ys, &uvs);
    assert(sl >= 0);
    fill_scene_nv(sub_y, sub_uv, 1024U, 680U, 1024U, 1024U, 1, 79U);
    filmsim_runtime_live_commit_submit_nv12(sl, 1024U, 680U, 40000U, 1);

    env.behavior = MOCK_DSP_TIMEOUT_STUCK;
    env.dcache_log_count = 0U;
    env.submit_calls = 0U;
    assert(filmsim_live_worker_step(rt) == 1);
    assert(rt->xm6.breaker_tripped == 1U && rt->xm6.req_in_flight == 1U);
    assert(fs_tb_get(atomic_load(&rt->lv_tb_state), (unsigned)sl) == FS_TB_QUARANTINED);
    assert(filmsim_runtime_live_is_busy() == 0U);
    /* Verify ZERO post-submit dcache_civac calls on the hung DMA buffer! */
    for (uint32_t i = 0U; i < env.dcache_log_count; ++i) {
        assert(env.dcache_log[i].after_submits == 0U);
    }
    /* Safe reset refuses while req_in_flight==1, and refuses while mailbox is busy */
    z8_xm6_reset_breaker(&rt->xm6);
    assert(rt->xm6.breaker_tripped == 1U);
    assert(env.pending_req != NULL);
    env.pending_req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
    env.pending_req->callback(UINT32_C(0x42180003), env.pending_req);
    env.pending_req = NULL;
    env.mailbox_forced_busy = 1;
    z8_xm6_reset_breaker(&rt->xm6);
    assert(rt->xm6.breaker_tripped == 1U);
    env.mailbox_forced_busy = 0;
    z8_xm6_reset_breaker(&rt->xm6);
    assert(rt->xm6.breaker_tripped == 0U && rt->xm6.last_err == Z8_XM6_ERR_OK);

    /* (g5) Explicit Z8_FS_OP_XM6_DIAG skip codes 0xF1..0xF7 (and 0 when hw_state != 2) */
    Z8Xm6DiagResult diag;
    uint32_t dlen;

    /* 0xF1: stopped */
    atomic_store_explicit(&rt->stopped, 1U, memory_order_release);
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == 0U && diag.dsp_status_last == Z8_XM6_DIAG_SKIP_STOPPED);
    atomic_store_explicit(&rt->stopped, 0U, memory_order_release);

    /* 0xF2: pool_suspended */
    atomic_store_explicit(&rt->pool_suspended, 1U, memory_order_release);
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == 0U && diag.dsp_status_last == Z8_XM6_DIAG_SKIP_SUSPENDED);
    atomic_store_explicit(&rt->pool_suspended, 0U, memory_order_release);

    /* 0xF3: mailbox_busy */
    env.mailbox_forced_busy = 1;
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == 0U && diag.dsp_status_last == Z8_XM6_DIAG_SKIP_MAILBOX_BUSY);
    env.mailbox_forced_busy = 0;

    /* 0xF4: alloc_fail */
    env.alloc_force_fail = 1;
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == 0U && diag.dsp_status_last == Z8_XM6_DIAG_SKIP_ALLOC_FAIL);
    env.alloc_force_fail = 0;

    /* 0xF5: core0_busy (xm6_busy held) */
    reset_host_dram_bump(&rt->xm6, 0U);
    __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == 0U && diag.dsp_status_last == Z8_XM6_DIAG_SKIP_CORE0_BUSY);
    __atomic_store_n(&rt->xm6.xm6_busy, 0U, __ATOMIC_RELEASE);

    /* 0xF6: no_ctx (simulated via z8_xm6_run_diag_ex with caller_skip_reason=0xF6 when HW ready) */
    z8_xm6_run_diag_ex(&rt->xm6, NULL, 0U, Z8_XM6_DIAG_SKIP_NO_CTX, &diag);
    assert(diag.ran_mask == 0U && diag.dsp_status_last == Z8_XM6_DIAG_SKIP_NO_CTX);

    /* 0xF7: req_in_flight */
    __atomic_store_n(&rt->xm6.req_in_flight, 1U, __ATOMIC_RELEASE);
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == 0U && diag.dsp_status_last == Z8_XM6_DIAG_SKIP_REQ_IN_FLIGHT);
    __atomic_store_n(&rt->xm6.req_in_flight, 0U, __ATOMIC_RELEASE);

    /* hw_state != 2 (QEMU) MUST keep dsp_status_last == 0 even if stopped/suspended/no_ctx! */
    env.core0_state = 0U;
    atomic_store_explicit(&rt->stopped, 1U, memory_order_release);
    dlen = (uint32_t)sizeof(diag);
    assert(filmsim_runtime_service_call_ctx(rt, Z8_FS_OP_XM6_DIAG, NULL, 0U, &diag, &dlen) == 0);
    assert(diag.ran_mask == 0U && diag.dsp_status_last == 0U);
    atomic_store_explicit(&rt->stopped, 0U, memory_order_release);

    assert(env.ext_work_zero_violations == 0U);
    atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (g)\n");
}

/* ============================================================================
 * Test Group (h): V71.7-r4 Deliverables
 *   (h1) P1 Crash Fix #3: XM6 Grain & HDF un-drained timeout -> hung_dma quarantine
 *        (NEVER calls free_blocks() while DSP DMA may still write d->y_dma!)
 *   (h2) XM6 Live/Preview FPS Optimization:
 *        - is_live != 0 -> spin_budget_us == 0 (sleeps cleanly instead of 2ms busy-spin)
 *        - preview wait_ms = 6 acquires Core 0 mid-wait when still_in_flight == 0
 *        - preview fast-skips (0 sleeps) when still_in_flight == 1 or pool_suspended == 1
 *   (h3) Single-Pass Live->LCD Shared Frame Producer (filmsim_live_try_copy_graded_lcd):
 *        - 0-diff copy (tight + padded stride canary), V71R7_L0_STAGE_* bitmask (no grain bit!)
 *        - freshness / w / h / lut_gen / hdf_level miss checks + pool_suspend invalidation
 *        - Dekker pin concurrency guard prevents CPU0 from overwriting a pinned slot
 *   (h4) Shared slots.state EL1 IPC Router (filmsim_slots_svc_dispatch ops 32..79):
 *        - 32..47 ('FSI1'): Z8_FS_OP_STATUS active_drive ('A'/'B') + xm6_reserved==0
 *        - 48..63 ('LPI1'): routes to live_ipc_service_call(raw_op, ...)
 *        - 64..79 ('LTI1'): routes to v71r7_lut_ipc_service_call(raw_op, ...) + -5 -> FX_BUSY (5)
 *        - invalid magic / z8_op >= 48 -> FX_ARGUMENT (1)
 *   (h5) EVF 1280x852 Stage HDF Dispatcher (z8_fs_stage_hdf_run -> z8_hdf_live_nv12_1280)
 * ============================================================================ */

static void test_group_h_v71r7_r4_deliverables(const uint8_t *zf_raw,
                                             const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (h)] V71.7-r4: Hung-DMA quarantine, XM6 Live/Preview wait+0-spin, Shared LCD copy, IPC router 32..79, EVF stage...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
    mock_env_bind_host_win(&env, 0x29U, (void *)zf_raw, FS_ZF_BUF_BYTES, 0x42000000U);

    /* (h1) P1 Crash Fix #3: XM6 Grain un-drained timeout -> Z8_XM6_STILL_HUNG_DMA &
     *      z8_nfsp_worker MUST quarantine with 0 free_blocks() releases (NO Class 0x24 UAF!) */
    {
        uint32_t w = 128U, h = 128U, y_b = w * h;
        reset_host_dram_bump(&rt->xm6, 2U * y_b);
        fill_scene_nv(g_host_dram, g_host_dram + y_b, w, h, w, w, 0, 71U);

        /* Direct z8_xm6_still_grain stuck timeout -> Z8_XM6_STILL_HUNG_DMA (-2) */
        env.behavior = MOCK_DSP_TIMEOUT_STUCK;
        int grc = z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO,
                                     HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + 2U * y_b,
                                     w, h, w, y_b,
                                     3U, 2U, Z8_ZF_BLUR_SHARP, 0U,
                                     1234U, zf_raw, NULL);
        assert(grc == Z8_XM6_STILL_HUNG_DMA);
        assert(rt->xm6.req_in_flight == 1U && rt->xm6.still_hung_dma == 1U && rt->xm6.breaker_tripped == 1U);
        assert(rt->xm6.still_in_flight == 0U);
        /* Retire stuck request cleanly so we can test end-to-end z8_nfsp_worker */
        assert(env.pending_req != NULL);
        env.pending_req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
        env.pending_req->callback(UINT32_C(0x42180003), env.pending_req);
        env.pending_req = NULL;
        z8_xm6_reset_breaker(&rt->xm6);
        assert(rt->xm6.breaker_tripped == 0U && rt->xm6.still_hung_dma == 0U);

        /* End-to-end z8_nfsp_worker: Stage 1 HDF OK -> Stage 2 Grain TIMEOUT_STUCK!
         * MUST enter Z8_NFSP_QUARANTINE, NEVER call psim_release (release_calls == 0),
         * and clear z8_nfsp_class24_busy so Class 0x24 does not deadlock! */
        reset_host_dram_bump(&rt->xm6, 2U * y_b);
        fill_scene_nv(g_host_dram, g_host_dram + y_b, w, h, w, w, 0, 72U);
        env.behavior = MOCK_DSP_RUN_REAL;
        env.use_slot39_override = 1;
        env.slot39_override = MOCK_DSP_TIMEOUT_STUCK;

        PhotoPlaneSpec sp = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
            .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + y_b,
            .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * y_b
        };
        Z8FilmSimConfig cfg;
        z8_filmsim_cfg_default(&cfg);
        cfg.film_style = Z8_STYLE_NIKON_ZF; cfg.zf_intensity = 3U; cfg.zf_size = 2U;
        cfg.zf_blur_mode = Z8_ZF_BLUR_SHARP; cfg.hdf_level = Z8_HDF_MEDIUM;
        cfg.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg, 1U);

        PhotoSim psim;
        memset(&psim, 0, sizeof(psim));
        psim.xm6 = &rt->xm6; psim.zf_maps = zf_maps; psim.zf_raw_buf = zf_raw;
        psim_build_shot(&psim, &sp, 1U);

        struct z8_nfsp_ops ops;
        memset(&ops, 0, sizeof(ops));
        ops.read = psim_read; ops.allocate = psim_alloc; ops.release = psim_release;
        ops.map_source = psim_map_source; ops.clean = psim_clean;
        ops.pool_valid = psim_pool_valid; ops.yield = psim_yield; ops.time_us = psim_time_us;
        ops.acquire_assets = psim_acquire_assets; ops.release_assets = psim_release_assets;
        ops.context = &psim;

        struct z8_native_filmsim_photo ph_q;
        z8_nfsp_init(&ph_q, &ops);
        assert(z8_nfsp_begin(&ph_q, psim.ctx_addr, &cfg, 777U) == 1);
        z8_nfsp_wait_return(&ph_q, psim.outer_addr, 0x80000U, 1U);
        z8_nfsp_wait_return(&ph_q, psim.outer_addr, 0x40000U, 1U);
        z8_nfsp_wait_return(&ph_q, psim.outer_addr, 0x200000U, 1U);
        z8_nfsp_wait_return(&ph_q, psim.outer_addr, 0x40U, 1U);
        z8_nfsp_thumbnail_return(&ph_q, psim.outer_addr, 1U);
        uint64_t g = z8_nfsp_context_generation(&ph_q, psim.ctx_addr);
        assert(z8_nfsp_prepare_generation(&ph_q, psim.ctx_addr, g, 100000U, 5000000U) == 1);
        const Z8Xm6BridgeOps *saved_ops_h = rt->xm6.ops;
        Z8Xm6BridgeOps unfused_ops_h = *saved_ops_h;
        unfused_ops_h.still_hdf_fused = NULL;
        rt->xm6.ops = &unfused_ops_h;
        z8_nfsp_worker(&ph_q);
        rt->xm6.ops = saved_ops_h;

        assert(ph_q.phase == Z8_NFSP_QUARANTINE);
        assert(ph_q.poisoned >= Z8_NFSP_QUARANTINE_THRESHOLD);
        assert(psim.release_calls == 0U); /* CRITICAL: shadow block NOT freed while DSP DMA hung! */
        assert(z8_nfsp_class24_busy(&ph_q) == 2); /* V71.7-r17 tri-state: 2 = quarantined with pinned blocks */
        /* Even retiring a quarantined shot MUST NOT free its hung DMA blocks! */
        z8_nfsp_retire(&ph_q, psim.outer_addr);
        assert(psim.release_calls == 0U);
        assert(z8_nfsp_class24_busy(&ph_q) == 2);

        /* Clean up stuck callback & breaker */
        assert(env.pending_req != NULL);
        env.pending_req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
        env.pending_req->callback(UINT32_C(0x42180003), env.pending_req);
        env.pending_req = NULL;
        env.use_slot39_override = 0;
        env.behavior = MOCK_DSP_RUN_REAL;
        z8_xm6_reset_breaker(&rt->xm6);
    }

    /* (h2) XM6 Live/Preview FPS Optimization:
     *      - is_live != 0 uses spin_budget_us = 0 (no 2ms CPU2 busy-spin!)
     *      - preview wait_ms = 6 acquires Core 0 mid-wait when still_in_flight == 0
     *      - preview & live fast-skip with 0 sleeps when pool_suspended == 1 */
    {
        uint32_t w = 1024U, h = 682U, y_b = w * h, c_b = w * (h >> 1);
        uint32_t uv_off = (y_b + 63U) & ~63U;
        reset_host_dram_bump(&rt->xm6, uv_off + c_b);
        uint8_t *xm6_y = g_host_dram, *xm6_c = g_host_dram + uv_off;
        uint8_t *arm_y = (uint8_t *)malloc(y_b), *arm_c = (uint8_t *)malloc(c_b);
        uint8_t *arm_ws = (uint8_t *)filmsim_host_alloc(Z8_FILMSIM_WORKSPACE_BYTES);
        fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, 81U);
        memcpy(arm_y, xm6_y, y_b); memcpy(arm_c, xm6_c, c_b);
        uint64_t y_alias = HOST_DRAM_DMA_BASE + UINT64_C(0x400000000);
        uint64_t c_alias = y_alias + uv_off;

        /* Async 3-tick Live job -> MUST NOT spin 2000us (old code called time_us ~400x!) */
        env.async_delay_ticks = 3U;
        env.time_us_calls = 0U;
        env.sleep_calls = 0U;
        assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                    xm6_y, xm6_c, y_alias, c_alias,
                                    w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_OK);
        assert(env.sleep_calls == 3U);
        assert(env.time_us_calls <= 10U); /* 0-spin! Would have been >400 under 2000us busy-spin! */
        env.async_delay_ticks = 0U;
        assert(z8_hdf_live_nv12_1024(arm_y, w, arm_c, w, h, Z8_HDF_MEDIUM, 0U,
                                     NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
        assert(memcmp(xm6_y, arm_y, y_b) == 0 && memcmp(xm6_c, arm_c, c_b) == 0);

        /* Preview wait_ms = 6 acquires Core 0 cleanly when freed on sleep tick 3! */
        fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, 82U);
        memcpy(arm_y, xm6_y, y_b); memcpy(arm_c, xm6_c, c_b);
        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&rt->xm6.still_in_flight, 0U, __ATOMIC_RELEASE);
        env.release_busy_bridge = &rt->xm6;
        env.release_busy_after_sleeps = 3U;
        env.sleep_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_OK);
        assert(env.sleep_calls == 3U);
        assert(z8_hdf_live_nv12_1024(arm_y, w, arm_c, w, h, Z8_HDF_MEDIUM, 0U,
                                     NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
        assert(memcmp(xm6_y, arm_y, y_b) == 0 && memcmp(xm6_c, arm_c, c_b) == 0);

        /* pool_suspended == 1 -> 0-sleep instant fast-skip on both preview and live */
        z8_xm6_set_pool_suspended(&rt->xm6, 1);
        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        env.sleep_calls = 0U;
        env.submit_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
        assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                    xm6_y, xm6_c, y_alias, c_alias,
                                    w, h, w, w, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_FALLBACK);
        assert(env.sleep_calls == 0U && env.submit_calls == 0U);
        __atomic_store_n(&rt->xm6.xm6_busy, 0U, __ATOMIC_RELEASE);
        z8_xm6_set_pool_suspended(&rt->xm6, 0);

        free(arm_y); free(arm_c); filmsim_host_free(arm_ws);
    }

    /* (h3) Single-Pass Live->LCD Shared Frame Producer (filmsim_live_try_copy_graded_lcd) */
    {
        reset_host_dram_bump(&rt->xm6, 0U);
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
        assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
        rt->live_ws_ready = 1U;
        Z8FilmSimConfig lcfg;
        z8_filmsim_cfg_default(&lcfg);
        lcfg.hdf_level = Z8_HDF_STRONG;
        lcfg.live_link = Z8_LIVE_LINK_ON;
        lcfg.xm6_mode  = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&lcfg, 1U);
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);

        uint8_t *sub_y = NULL, *sub_uv = NULL;
        unsigned ys = 0U, uvs = 0U;
        int sl = filmsim_runtime_live_begin_submit_nv12(1024U, 682U, &sub_y, &sub_uv, &ys, &uvs);
        assert(sl >= 0);
        fill_scene_nv(sub_y, sub_uv, 1024U, 682U, 1024U, 1024U, 1, 91U);
        uint8_t *ref_y = (uint8_t *)malloc(1024U * 682U);
        uint8_t *ref_c = (uint8_t *)malloc(1024U * 341U);
        uint8_t *arm_ws = (uint8_t *)filmsim_host_alloc(Z8_FILMSIM_WORKSPACE_BYTES);
        memcpy(ref_y, sub_y, 1024U * 682U);
        memcpy(ref_c, sub_uv, 1024U * 341U);
        uint64_t cap_us = g_plat_clock_us;
        filmsim_runtime_live_commit_submit_nv12(sl, 1024U, 682U, cap_us, 1);
        assert(filmsim_live_worker_step(rt) == 1);

        assert(z8_hdf_live_nv12_1024(ref_y, 1024U, ref_c, 1024U, 682U, Z8_HDF_STRONG, 0U,
                                     NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);

        /* Tight stride hit (dst_stride == 1024) */
        uint8_t *dst_y = (uint8_t *)malloc(1088U * 682U);
        uint8_t *dst_c = (uint8_t *)malloc(1088U * 341U);
        uint32_t stages = 0xDEADBEEFU;
        uint32_t seq1 = 0U;
        uint64_t age1 = 0U;
        assert(filmsim_live_try_copy_graded_lcd(1024U, 682U, 0U, Z8_HDF_STRONG, 100000U, 0U,
                                                dst_y, dst_c, 1024U, &stages, &seq1, &age1) == 1);
        /* V71R7_L0_STAGE_HDF == (1<<1); GRAIN (1<<2) MUST be 0 so no double-grain ambiguity! */
        assert(stages == (1U << 1));
        assert(seq1 >= 1U && age1 <= 100000U);
        assert(memcmp(dst_y, ref_y, 1024U * 682U) == 0);
        assert(memcmp(dst_c, ref_c, 1024U * 341U) == 0);

        /* Duplicate seq guard: passing last_seq == seq1 while still fresh MUST return -1 (keep current)! */
        assert(filmsim_live_try_copy_graded_lcd(1024U, 682U, 0U, Z8_HDF_STRONG, 100000U, seq1,
                                                dst_y, dst_c, 1024U, &stages, NULL, NULL) == -1);

        /* Padded stride hit (dst_stride == 1088, last_seq == 0) with canary preservation in cols 1024..1087 */
        memset(dst_y, 0x5AU, 1088U * 682U);
        memset(dst_c, 0xA5U, 1088U * 341U);
        assert(filmsim_live_try_copy_graded_lcd(1024U, 682U, 0U, Z8_HDF_STRONG, 100000U, 0U,
                                                dst_y, dst_c, 1088U, &stages, NULL, NULL) == 1);
        for (uint32_t r = 0U; r < 682U; ++r) {
            assert(memcmp(dst_y + (size_t)r * 1088U, ref_y + (size_t)r * 1024U, 1024U) == 0);
            for (uint32_t p = 1024U; p < 1088U; ++p) assert(dst_y[(size_t)r * 1088U + p] == 0x5AU);
        }
        for (uint32_t r = 0U; r < 341U; ++r) {
            assert(memcmp(dst_c + (size_t)r * 1088U, ref_c + (size_t)r * 1024U, 1024U) == 0);
            for (uint32_t p = 1024U; p < 1088U; ++p) assert(dst_c[(size_t)r * 1088U + p] == 0xA5U);
        }

        /* Mismatch & capture-age staleness checks MUST return 0 (even when last_seq == seq1!) */
        assert(filmsim_live_try_copy_graded_lcd(1024U, 680U, 0U, Z8_HDF_STRONG, 100000U, 0U, dst_y, dst_c, 1024U, &stages, NULL, NULL) == 0);
        assert(filmsim_live_try_copy_graded_lcd(1024U, 682U, 1U, Z8_HDF_STRONG, 100000U, 0U, dst_y, dst_c, 1024U, &stages, NULL, NULL) == 0);
        assert(filmsim_live_try_copy_graded_lcd(1024U, 682U, 0U, Z8_HDF_WEAK,   100000U, 0U, dst_y, dst_c, 1024U, &stages, NULL, NULL) == 0);
        assert(filmsim_live_try_copy_graded_lcd(1024U, 682U, 0U, Z8_HDF_STRONG, 100000U, 0U, dst_y, dst_c, 1000U, &stages, NULL, NULL) == 0);
        g_plat_clock_us += 200000ULL;
        assert(filmsim_live_try_copy_graded_lcd(1024U, 682U, 0U, Z8_HDF_STRONG, 50000U, seq1, dst_y, dst_c, 1024U, &stages, NULL, NULL) == 0);

        /* Dekker pin protection: while slot `sl` is pinned by LCD consumer, CPU0 MUST NOT claim it */
        atomic_store_explicit(&rt->lv_slot_lcd_pins[sl], 1U, memory_order_release);
        int sl2 = filmsim_runtime_live_begin_submit_nv12(1024U, 682U, &sub_y, &sub_uv, &ys, &uvs);
        assert(sl2 >= 0 && sl2 != sl);
        filmsim_runtime_live_commit_submit_nv12(sl2, 1024U, 682U, g_plat_clock_us, 0);
        atomic_store_explicit(&rt->lv_slot_lcd_pins[sl], 0U, memory_order_release);

        /* pool_suspend invalidates via lcd_shared_valid ONLY (single-writer seqlock stays even & untouched!) */
        uint32_t seq_before = atomic_load_explicit(&rt->lcd_shared.seqlock, memory_order_acquire);
        assert((seq_before & 1U) == 0U);
        filmsim_runtime_pool_suspend();
        assert(atomic_load_explicit(&rt->lcd_shared.seqlock, memory_order_acquire) == seq_before);
        assert(atomic_load_explicit(&rt->lcd_shared_valid, memory_order_acquire) == 0U);
        assert(filmsim_live_try_copy_graded_lcd(1024U, 682U, 0U, Z8_HDF_STRONG, 10000000U, 0U, dst_y, dst_c, 1024U, &stages, NULL, NULL) == 0);
        filmsim_runtime_pool_resume();

        free(dst_y); free(dst_c); free(ref_y); free(ref_c); filmsim_host_free(arm_ws);
    }

    /* (h4) Shared slots.state EL1 IPC Router (filmsim_slots_svc_dispatch ops 32..79) */
    {
        uint8_t q_pkt[0x30U + 768U], a_pkt[0x30U + 768U];
        uint32_t rlen = 0U;

        #define CALL_SLOTS(ZOP, MAG, REQ, REQLEN, RESP, RESPLEN_P) do { \
            memset(q_pkt, 0, sizeof(q_pkt)); \
            memset(a_pkt, 0, sizeof(a_pkt)); \
            uint32_t _qb = Z8_FS_SLOTS_HDR_BYTES + (uint32_t)(REQLEN); \
            uint32_t _hdr[4] = { (MAG), (uint32_t)(REQLEN), 0U, 0U }; \
            memcpy(q_pkt + 0x0cU, &_qb, 4U); \
            memcpy(q_pkt + 0x30U, _hdr, sizeof(_hdr)); \
            const void *_req_p = (REQ); \
            if (_req_p && (REQLEN) > 0U) memcpy(q_pkt + 0x30U + Z8_FS_SLOTS_HDR_BYTES, _req_p, (REQLEN)); \
            fx = filmsim_slots_svc_dispatch((ZOP), q_pkt, a_pkt); \
            uint32_t _ab = 0U; \
            memcpy(&_ab, a_pkt + 0x08U, 4U); \
            if (RESPLEN_P) *(RESPLEN_P) = _ab; \
            void *_resp_p = (RESP); \
            if (_resp_p && _ab > 0U && _ab <= sizeof(a_pkt) - 0x30U) memcpy(_resp_p, a_pkt + 0x30U, _ab); \
        } while (0)

        uint32_t fx = 99U;
        uint8_t req_buf[128], resp_buf[128];
        memset(req_buf, 0, sizeof(req_buf));

        /* 32..47 ('FSI1'): Z8_FS_OP_STATUS (z8_op == 1) reports active_drive 'A' and 'B' */
        g_card_drive = 'B';
        Z8FilmSimStatus st;
        memset(&st, 0xFF, sizeof(st));
        CALL_SLOTS(Z8_FS_OP_STATUS, Z8_FS_SLOTS_TUNNEL_MAGIC, NULL, 0U, &st, &rlen);
        assert(fx == 0U && rlen == Z8_FILMSIM_STATUS_BYTES);
        assert(st.active_drive == (uint8_t)'B' && st.xm6_reserved == 0U);

        g_card_drive = 'A';
        CALL_SLOTS(Z8_FS_OP_STATUS, Z8_FS_SLOTS_TUNNEL_MAGIC, NULL, 0U, &st, &rlen);
        assert(fx == 0U && st.active_drive == (uint8_t)'A' && st.xm6_reserved == 0U);

        /* Dormant (ctx == NULL) ALSO reports active_drive cleanly! */
        atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
        g_card_drive = 'B';
        CALL_SLOTS(Z8_FS_OP_STATUS, Z8_FS_SLOTS_TUNNEL_MAGIC, NULL, 0U, &st, &rlen);
        assert(fx == 0U && st.active_drive == (uint8_t)'B' && st.xm6_reserved == 0U);
        g_card_drive = 'A';

        /* 48..63 ('LPI1'): z8_op 17 -> raw_op 49 routed to live_ipc_service_call */
        g_mock_lp_last_op = 0U; g_mock_lp_rc = 0; g_mock_lp_resp_magic = Z8_LP_SLOTS_TUNNEL_MAGIC;
        CALL_SLOTS(17U, Z8_LP_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 0U && g_mock_lp_last_op == 49U && rlen == 8U);
        uint32_t hdr[2];
        memcpy(hdr, resp_buf, sizeof(hdr));
        assert(hdr[0] == Z8_LP_SLOTS_TUNNEL_MAGIC && hdr[1] == 49U);

        /* Wrong tunnel magic on 'LPI1' -> FX_ARGUMENT (1) */
        CALL_SLOTS(18U, Z8_FS_SLOTS_TUNNEL_MAGIC, req_buf, 16U, resp_buf, &rlen);
        assert(fx == 1U);

        /* 64..79 ('LTI1'): z8_op 33 -> raw_op 65 routed to v71r7_lut_ipc_service_call */
        g_mock_lt_last_op = 0U; g_mock_lt_rc = 0; g_mock_lt_resp_magic = Z8_LUT_SLOTS_TUNNEL_MAGIC;
        CALL_SLOTS(33U, Z8_LUT_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 0U && g_mock_lt_last_op == 65U && rlen == 8U);
        memcpy(hdr, resp_buf, sizeof(hdr));
        assert(hdr[0] == Z8_LUT_SLOTS_TUNNEL_MAGIC && hdr[1] == 65U);

        /* -5 -> FX_BUSY (5), -3 -> FX_CAPABILITY (3), -2 -> FX_ARGUMENT (1), -1 -> FX_STATE (2) */
        g_mock_lt_rc = -5;
        CALL_SLOTS(36U, Z8_LUT_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 5U && g_mock_lt_last_op == 68U);
        g_mock_lt_rc = -3;
        CALL_SLOTS(36U, Z8_LUT_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 3U);
        g_mock_lt_rc = -2;
        CALL_SLOTS(36U, Z8_LUT_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 1U);
        g_mock_lt_rc = -1;
        CALL_SLOTS(36U, Z8_LUT_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 2U);
        g_mock_lt_rc = 0;

        /* Wrong tunnel magic on 'LTI1' and out-of-range z8_op >= 48 -> FX_ARGUMENT (1) */
        CALL_SLOTS(33U, Z8_LP_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 1U);
        CALL_SLOTS(48U, Z8_LUT_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 1U);
        CALL_SLOTS(99U, Z8_LUT_SLOTS_TUNNEL_MAGIC, NULL, 0U, resp_buf, &rlen);
        assert(fx == 1U);
        #undef CALL_SLOTS
    }

    /* (h5) EVF 1280x852 Stage HDF Dispatcher (z8_fs_stage_hdf_run -> z8_hdf_live_nv12_1280 0-diff) */
    {
        uint32_t w = 1280U, h = 852U, y_b = w * h, c_b = w * (h >> 1);
        uint8_t *y_stg = (uint8_t *)malloc(y_b), *c_stg = (uint8_t *)malloc(c_b);
        uint8_t *y_dir = (uint8_t *)malloc(y_b), *c_dir = (uint8_t *)malloc(c_b);
        uint8_t *ws    = (uint8_t *)filmsim_host_alloc(Z8_FILMSIM_WORKSPACE_BYTES);
        fill_scene_nv(y_stg, c_stg, w, h, w, w, 1, 95U);
        memcpy(y_dir, y_stg, y_b); memcpy(c_dir, c_stg, c_b);

        z8_fs_stage_plane pl = {
            .y = y_stg, .c = c_stg, .y_bytes = y_b, .c_bytes = c_b,
            .width = w, .height = h, .y_stride = w, .c_stride = w,
            .format = Z8_FS_INT_FMT_NV12, .is_full_res = 0U
        };
        assert(z8_fs_stage_hdf_run(Z8_HDF_MEDIUM, 1U, 1U, 0U, &pl, ws, Z8_FILMSIM_WORKSPACE_BYTES, NULL, NULL) == Z8_FS_INT_OK);
        assert(z8_hdf_live_nv12_1280(y_dir, w, c_dir, w, h, Z8_HDF_MEDIUM, 0U, NULL, NULL, ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
        assert(memcmp(y_stg, y_dir, y_b) == 0 && memcmp(c_stg, c_dir, c_b) == 0);

        free(y_stg); free(c_stg); free(y_dir); free(c_dir); filmsim_host_free(ws);
    }

    z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (h)\n");
}

/* ============================================================================
 * Test Group (i): V71.7-r7 Performance & Fluency Fixes
 *   (i1) XM6 Pre-Lock Mailbox-Busy Fix: peer holding xm6_busy + non-idle mailbox MUST
 *        wait cleanly (NOT instant ERR_NOT_READY(5)) and succeed when peer releases!
 *   (i2) Reverse Single-Pass Layer 0 -> Live Sharing (EVF 1280x852 & LCD 1024x682):
 *        push -> layer0_feed_active()==1 -> live_acquire_nv12() 0-diff native 1280x852,
 *        >=18ms cadence gate, stage-parity mismatch instant decoupling, 80ms expiry!
 *   (i3) Post-Shutter 45MP Still Deferral: single-shot defers during post-roll (<1.65s),
 *        clears at >=1.65s or post-roll end, bypasses immediately when burst-full!
 *   (i4) Fused grain clean kernel z8_zf_grain_live_apply_tile_y_rows_clean 0-diff!
 * ============================================================================ */
static void test_group_i_v71r7_r7_fluency_fixes(const uint8_t *zf_raw,
                                                const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (i)] V71.7-r7: XM6 pre-lock wait (0 NOT_READY), Reverse Layer0->Live 1280x852, Post-roll defer, Grain clean...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
    mock_env_bind_host_win(&env, 0x29U, (void *)zf_raw, FS_ZF_BUF_BYTES, 0x42000000U);

    /* (i1) XM6 Pre-Lock Mailbox-Busy Fix: while peer holds xm6_busy AND Core 0 mailbox is
     *      non-idle, BOTH preview and live MUST wait up to 16ms instead of failing with
     *      ERR_NOT_READY(5) at t=0! */
    {
        uint32_t w = 1280U, h = 852U, y_b = w * h, c_b = w * (h >> 1);
        uint32_t uv_off = (y_b + 63U) & ~63U;
        reset_host_dram_bump(&rt->xm6, uv_off + c_b);
        uint8_t *xm6_y = g_host_dram, *xm6_c = g_host_dram + uv_off;
        fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, 101U);
        uint64_t y_alias = HOST_DRAM_DMA_BASE + UINT64_C(0x400000000);
        uint64_t c_alias = y_alias + uv_off;

        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        env.mailbox_forced_busy = 1;
        env.release_busy_bridge = &rt->xm6;
        env.release_busy_after_sleeps = 4U;
        env.clear_mbox_busy_on_release = 1;
        env.sleep_calls = 0U;
        uint32_t prev_fb = rt->xm6.fallback_cnt;
        assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                       xm6_y, xm6_c, y_alias, c_alias,
                                       w, h, w, w, Z8_HDF_STRONG) == Z8_XM6_LIVE_OK);
        assert(env.sleep_calls == 4U);
        assert(rt->xm6.fallback_cnt == prev_fb);
        assert(rt->xm6.waiters == 0U);
    }

    /* (i2) Reverse Single-Pass Layer 0 -> Live Sharing (Native EVF 1280x852 & LCD 1024x682) */
    {
        reset_host_dram_bump(&rt->xm6, 0U);
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
        assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
        rt->live_ws_ready = 1U;
        Z8FilmSimConfig lcfg;
        z8_filmsim_cfg_default(&lcfg);
        lcfg.hdf_level = Z8_HDF_STRONG;
        lcfg.live_link = Z8_LIVE_LINK_ON;
        lcfg.xm6_mode  = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&lcfg, 1U);
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);

        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        assert(filmsim_runtime_live_independent_active() == 1);

        uint32_t w = 1280U, h = 852U;
        uint8_t *evf_y = (uint8_t *)malloc(w * h);
        uint8_t *evf_c = (uint8_t *)malloc(w * (h >> 1));
        fill_scene_nv(evf_y, evf_c, w, h, w, w, 1, 102U);

        /* Push matching EVF 1280x852 frame -> succeeds and activates feed! */
        uint64_t t0 = g_plat_clock_us;
        assert(filmsim_runtime_live_push_layer0_nv12(evf_y, evf_c, w, h, w, w, t0, 0U, Z8_HDF_STRONG) == 1);
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        assert(filmsim_runtime_live_independent_active() == 0);
        assert(atomic_load(&rt->l0_feed_pushes) == 1U);

        /* Demand-driven skip: while fresh (< 25ms) GRADED_READY exists unconsumed, skip copy! */
        g_plat_clock_us += 16000ULL;
        assert(filmsim_runtime_live_push_layer0_nv12(evf_y, evf_c, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 0);
        assert(atomic_load(&rt->l0_feed_pushes) == 1U);

        /* CPU0 acquires exact 0-diff native 1280x852 frame directly from LBUF! */
        const uint8_t *ay = NULL, *auv = NULL;
        unsigned aw = 0U, ah = 0U;
        uint64_t agen1 = 0U;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen1, NULL) == 1);
        assert(aw == 1280U && ah == 852U && agen1 >= 1U);
        assert(memcmp(ay, evf_y, w * h) == 0 && memcmp(auv, evf_c, w * (h >> 1)) == 0);
        filmsim_runtime_live_release();

        /* V71.7-r13: Even after CPU0 consumes GRADED_READY -> CPU0_FRONT (has_ready == 0),
         * < 24 ms (e.g. 20 ms) stays throttled to lock 60 Hz EVF to exact 29.97 Hz; >= 24 ms pushes! */
        g_plat_clock_us += 4000ULL;
        evf_y[0] ^= 0x5AU;
        assert(filmsim_runtime_live_push_layer0_nv12(evf_y, evf_c, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 0);
        g_plat_clock_us += 5000ULL; /* +25 ms total >= 24 ms -> push succeeds! */
        assert(filmsim_runtime_live_push_layer0_nv12(evf_y, evf_c, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);
        uint64_t agen2 = 0U;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen2, NULL) == 1);
        assert(agen2 > agen1 && ay[0] == evf_y[0]);
        filmsim_runtime_live_release();

        /* Stage-parity mismatch (Layer 0 hdf=0 vs Live hdf=3) instantly decouples feed! */
        assert(filmsim_runtime_live_push_layer0_nv12(evf_y, evf_c, w, h, w, w, g_plat_clock_us, 0U, 0U) == 0);
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        assert(filmsim_runtime_live_independent_active() == 1);

        /* Re-push and verify 220ms freshness window expiry (V71.7-r10 low-light 15fps EVF safe) */
        g_plat_clock_us += 30000ULL;
        assert(filmsim_runtime_live_push_layer0_nv12(evf_y, evf_c, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us += 150000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us += 80000ULL; /* +230ms total -> expired */
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        assert(filmsim_runtime_live_independent_active() == 1);

        free(evf_y); free(evf_c);
    }

    /* (i3) V71.7-r19 Post-Shutter Parallel Still Execution (no 1.65s serial freeze!) */
    {
        __atomic_store_n(&rt->photo.phase, Z8_NFSP_PENDING, __ATOMIC_RELEASE);
        __atomic_store_n(&rt->photo_slot1.phase, Z8_NFSP_IDLE, __ATOMIC_RELEASE);
        g_mock_post_roll_active = 1;
        uint64_t st_us = g_plat_clock_us;
        /* Sentinel UINT64_MAX still tightens cooperative yield slice during post-roll */
        assert(filmsim_photo_should_defer(rt, UINT64_MAX) == 1);
        /* V71.7-r19: 45MP Still executes immediately in parallel during post-roll (interleaved XM6 strips) */
        assert(filmsim_photo_should_defer(rt, st_us) == 0);
        g_plat_clock_us = st_us + 1500000ULL;
        assert(filmsim_photo_should_defer(rt, st_us) == 0);
        g_mock_post_roll_active = 0;
        /* Independent Live mid-frame (FS_TB_CPU2_GRADING) still gets bounded <= 40ms yield */
        st_us = g_plat_clock_us;
        uint32_t old_tb = atomic_load_explicit(&rt->lv_tb_state, memory_order_acquire);
        atomic_store_explicit(&rt->lv_tb_state, fs_tb_set(old_tb, 0u, FS_TB_CPU2_GRADING), memory_order_release);
        assert(filmsim_photo_should_defer(rt, UINT64_MAX) == 1);
        assert(filmsim_photo_should_defer(rt, st_us) == 1);
        g_plat_clock_us = st_us + 45000ULL;
        assert(filmsim_photo_should_defer(rt, st_us) == 0);
        atomic_store_explicit(&rt->lv_tb_state, old_tb, memory_order_release);
        /* V71.7-r28: filmsim_runtime_photo_active() covers PENDING/COPY/PROCESS on both slots */
        __atomic_store_n(&rt->photo.phase, Z8_NFSP_COPY, __ATOMIC_RELEASE);
        __atomic_store_n(&rt->photo_slot1.phase, Z8_NFSP_PENDING, __ATOMIC_RELEASE);
        assert(filmsim_runtime_photo_active() == 1);
        __atomic_store_n(&rt->photo.phase, Z8_NFSP_IDLE, __ATOMIC_RELEASE);
        assert(filmsim_runtime_photo_active() == 1);
        __atomic_store_n(&rt->photo_slot1.phase, Z8_NFSP_READY, __ATOMIC_RELEASE);
        assert(filmsim_runtime_photo_active() == 0);
        __atomic_store_n(&rt->photo_slot1.phase, Z8_NFSP_IDLE, __ATOMIC_RELEASE);
    }

    /* (i4) Fused grain clean kernel 0-diff parity */
    {
        uint32_t w = 256U, h = 64U;
        int8_t *gtile = (int8_t *)filmsim_host_alloc(Z8_ZF_LIVE_TILE_BYTES);
        uint8_t *gws = (uint8_t *)filmsim_host_alloc(Z8_ZF_GRAIN_WORKSPACE_BYTES);
        z8_zf_grain_preset pr = { 3U, 2U, Z8_ZF_GRAIN_BLUR_SHARP, 1U };
        assert(z8_zf_grain_live_bake_tile(&pr, zf_maps, FILMSIM_LIVE_GRAIN_SEED,
                                          gtile, Z8_ZF_LIVE_TILE_BYTES,
                                          gws, Z8_ZF_GRAIN_WORKSPACE_BYTES) == Z8_ZF_GRAIN_OK);
        uint8_t *y1 = (uint8_t *)malloc(w * h);
        uint8_t *y2 = (uint8_t *)malloc(w * h);
        for (uint32_t i = 0; i < w * h; ++i) y1[i] = y2[i] = (uint8_t)((i * 17u + 3u) & 255u);
        z8_zf_grain_live_apply_tile_y_rows(y1, w, w, 0U, h, gtile);
        z8_zf_grain_live_apply_tile_y_rows_clean(y2, w, w, 0U, h, gtile, 1);
        assert(memcmp(y1, y2, w * h) == 0);
        free(y1); free(y2); filmsim_host_free(gtile); filmsim_host_free(gws);
    }

    atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (i)\n");
}

/* ============================================================================
 * Test Group (j): V71.7-r8 Async XM6 Preview HDF, Fast [32,223] Grain + Fused Tee,
 *                 Demand-Driven LBUF Push, Newer-Frame Protection & Post-Roll Grace
 * ============================================================================ */
static uint8_t scalar_live_grain_ref(uint8_t yv, int8_t g)
{
    uint32_t lo = (uint32_t)yv << 1;
    uint32_t hi = (255U - (uint32_t)yv) << 1;
    uint32_t t = (lo < hi) ? lo : hi;
    if (t > 64U) t = 64U;
    int32_t v = (int32_t)g * (int32_t)t + 32;
    uint32_t u = (uint32_t)v;
    uint32_t sign = (v < 0) ? (~0U << 26) : 0U;
    int32_t delta = (int32_t)((u >> 6) | sign);
    int32_t out = (int32_t)yv + delta;
    if (out < 0) return 0U;
    if (out > 255) return 255U;
    return (uint8_t)out;
}

static void test_group_j_v71r8_async_xm6_and_fused_tee(const uint8_t *zf_raw)
{
    printf("[Test (j)] V71.7-r8: Async XM6 preview begin/poll/finish, 256x256 Grain+Tee 0-diff, Demand LBUF, Post-roll 320ms...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
    mock_env_bind_host_win(&env, 0x29U, (void *)zf_raw, FS_ZF_BUF_BYTES, 0x42000000U);

    /* (j1) Async XM6 Preview HDF: begin / poll_done / finish across all outcomes */
    {
        uint32_t w = 1280U, h = 852U, y_b = w * h, c_b = w * (h >> 1);
        uint32_t uv_off = (y_b + 63U) & ~63U;
        reset_host_dram_bump(&rt->xm6, uv_off + c_b);
        uint8_t *xm6_y = g_host_dram, *xm6_c = g_host_dram + uv_off;
        uint8_t *arm_y = (uint8_t *)malloc(y_b), *arm_c = (uint8_t *)malloc(c_b);
        uint8_t *arm_ws = (uint8_t *)filmsim_host_alloc(Z8_FILMSIM_WORKSPACE_BYTES);
        uint64_t y_alias = HOST_DRAM_DMA_BASE + UINT64_C(0x400000000);
        uint64_t c_alias = y_alias + uv_off;

        /* 1a. Delayed async completion (EVF 1280x852): poll_done==0 -> finishes during sleep -> 0-diff */
        fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, 111U);
        memcpy(arm_y, xm6_y, y_b); memcpy(arm_c, xm6_c, c_b);
        env.behavior = MOCK_DSP_RUN_REAL;
        env.async_delay_ticks = 4U;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        env.sleep_calls = 0U;

        Z8Xm6AsyncPreviewToken tok;
        memset(&tok, 0, sizeof(tok));
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             xm6_y, xm6_c, y_alias, c_alias,
                                             w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
        assert(tok.active == 1U && rt->xm6.xm6_busy == 1U);
        assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 0);
        assert(env.submit_calls == 1U && env.sleep_calls == 0U);

        /* Simulate CPU2 doing Frame N+1 LUT while XM6 runs (2 ticks elapsed -> still running) */
        mock_sleep_ms(&env, 2U);
        assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 0);
        /* Remaining 2 ticks finish DSP -> poll_done becomes 1 before finish()! */
        mock_sleep_ms(&env, 2U);
        assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 1);
        uint32_t sleeps_before_fin = env.sleep_calls;
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 0U);
        assert(env.sleep_calls == sleeps_before_fin); /* 0 ms wait on overlapped completion! */
        assert(z8_hdf_live_nv12_1280(arm_y, w, arm_c, w, h, Z8_HDF_STRONG, 0U,
                                     NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
        assert(memcmp(xm6_y, arm_y, y_b) == 0 && memcmp(xm6_c, arm_c, c_b) == 0);

        /* Verify post-submit invalidate ran for both Y and C */
        uint32_t post_y = 0U, post_c = 0U;
        uintptr_t y0 = (uintptr_t)xm6_y, y1 = y0 + y_b;
        uintptr_t c0 = (uintptr_t)xm6_c, c1 = c0 + c_b;
        for (uint32_t i = 0U; i < env.dcache_log_count; ++i) {
            if (env.dcache_log[i].after_submits == 1U) {
                uintptr_t a0 = (uintptr_t)env.dcache_log[i].addr;
                uintptr_t a1 = a0 + env.dcache_log[i].bytes;
                if (a0 >= y0 && a1 <= ((y1 + 63U) & ~(uintptr_t)63U)) post_y += env.dcache_log[i].bytes;
                if (a0 >= c0 && a1 <= ((c1 + 63U) & ~(uintptr_t)63U)) post_c += env.dcache_log[i].bytes;
            }
        }
        assert(post_y >= y_b && post_c >= c_b);

        /* Inactive / double finish guard */
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_FALLBACK);
        assert(rt->xm6.xm6_busy == 0U);

        /* 1b. Async finish waiting in dly_tsk(1) loop (LCD 1024x682) */
        uint32_t lw = 1024U, lh = 682U, lyb = lw * lh, lcb = lw * (lh >> 1);
        uint32_t luv_off = (lyb + 63U) & ~63U;
        uint8_t *l_y = g_host_dram, *l_c = g_host_dram + luv_off;
        fill_scene_nv(l_y, l_c, lw, lh, lw, lw, 1, 112U);
        memcpy(arm_y, l_y, lyb); memcpy(arm_c, l_c, lcb);
        env.async_delay_ticks = 3U;
        env.sleep_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             l_y, l_c, y_alias, y_alias + luv_off,
                                             lw, lh, lw, lw, Z8_HDF_MEDIUM, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 0);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 0U && env.sleep_calls == 3U);
        assert(z8_hdf_live_nv12_1024(arm_y, lw, arm_c, lw, lh, Z8_HDF_MEDIUM, 0U,
                                     NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
        assert(memcmp(l_y, arm_y, lyb) == 0 && memcmp(l_c, arm_c, lcb) == 0);

        /* 1c. Immediate completion (async_delay_ticks == 0) */
        env.async_delay_ticks = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             l_y, l_c, y_alias, y_alias + luv_off,
                                             lw, lh, lw, lw, Z8_HDF_WEAK, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 1);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 0U);

        /* 1d. Enqueue fail -> finish returns FALLBACK, breaker stays 0, xm6_busy released */
        env.behavior = MOCK_DSP_ENQUEUE_FAIL;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             l_y, l_c, y_alias, y_alias + luv_off,
                                             lw, lh, lw, lw, Z8_HDF_MEDIUM, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_FALLBACK);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 0U && rt->xm6.breaker_tripped == 0U);

        /* 1e. Drained timeout -> SKIP_DIRTY, preview backoff only, live_soft_disabled untouched, xm6_busy=0 */
        env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
        env.cancel_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             l_y, l_c, y_alias, y_alias + luv_off,
                                             lw, lh, lw, lw, Z8_HDF_MEDIUM, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_SKIP_DIRTY);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 0U && env.cancel_calls == 1U);
        assert(rt->xm6.breaker_tripped == 0U && rt->xm6.live_soft_disabled == 0U);
        assert(rt->xm6.preview_timeout_streak == 1U && rt->xm6.preview_backoff_until_us > 0U);
        z8_xm6_clear_live_soft_backoff(&rt->xm6);

        /* 1f. Hung DMA quarantine -> HUNG_DMA, breaker=1, ZERO post-submit dcache calls, xm6_busy=0 */
        env.behavior = MOCK_DSP_TIMEOUT_STUCK;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             l_y, l_c, y_alias, y_alias + luv_off,
                                             lw, lh, lw, lw, Z8_HDF_MEDIUM, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_HUNG_DMA);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 0U && rt->xm6.breaker_tripped == 1U);
        for (uint32_t i = 0U; i < env.dcache_log_count; ++i) {
            assert(env.dcache_log[i].after_submits == 0U);
        }
        assert(env.pending_req != NULL);
        env.pending_req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
        env.pending_req->callback(UINT32_C(0x42180003), env.pending_req);
        env.pending_req = NULL;
        env.behavior = MOCK_DSP_RUN_REAL;
        z8_xm6_reset_breaker(&rt->xm6);

        /* 1g. V71.8: preview_begin during still_in_flight==1 fast-skips in 0 ms (0 sleeps, 0 waiter leaks);
         *     when still_in_flight==0 it still waits up to Z8_XM6_PREVIEW_WAIT_MS and succeeds on release;
         *     pool_suspended fast-skips with 0 sleeps and zero xm6_busy/waiter leaks */
        __atomic_store_n(&rt->xm6.still_in_flight, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        uint32_t j_prev_sleeps = env.sleep_calls;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             l_y, l_c, y_alias, y_alias + luv_off,
                                             lw, lh, lw, lw, Z8_HDF_MEDIUM, &tok) == Z8_XM6_LIVE_FALLBACK);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 1U && rt->xm6.waiters == 0U &&
               env.sleep_calls == j_prev_sleeps);

        __atomic_store_n(&rt->xm6.still_in_flight, 0U, __ATOMIC_RELEASE);
        env.release_busy_bridge = &rt->xm6;
        env.release_busy_after_sleeps = 10U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             l_y, l_c, y_alias, y_alias + luv_off,
                                             lw, lh, lw, lw, Z8_HDF_MEDIUM, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 0U && rt->xm6.waiters == 0U);

        z8_xm6_set_pool_suspended(&rt->xm6, 1U);
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             l_y, l_c, y_alias, y_alias + luv_off,
                                             lw, lh, lw, lw, Z8_HDF_MEDIUM, &tok) == Z8_XM6_LIVE_FALLBACK);
        assert(tok.active == 0U && rt->xm6.xm6_busy == 0U);
        z8_xm6_set_pool_suspended(&rt->xm6, 0U);

        free(arm_y); free(arm_c); filmsim_host_free(arm_ws);
    }

    /* (j2) Exhaustive 256x256 (y in [0..255], g in [-128..127]) 0-diff Grain + Fused Tee + NT copy */
    {
        /* Build a synthetic 512x256 int8 tile where row r has all 256 grain values [-128..127]
         * twice across columns 0..511, and test every y value 0..255 across all 256 rows:
         * rows 32..223 have ALL pixels in [32..223], forcing the 32-px usqadd fast path!
         * rows 0..31 & 224..255 exercise the slow tapering path! */
        int8_t *tile = (int8_t *)filmsim_host_alloc(Z8_ZF_LIVE_TILE_BYTES);
        for (uint32_t r = 0U; r < 256U; ++r) {
            for (uint32_t c = 0U; c < 512U; ++c) {
                tile[r * 512U + c] = (int8_t)((int32_t)(c & 255U) - 128);
            }
        }

        /* Test 1: Full 256x256 exhaustive matrix with 16B-aligned tee (exercises stnp!) */
        uint32_t w = 256U, h = 256U;
        uint8_t *y_buf  = (uint8_t *)filmsim_host_alloc(w * h);
        uint8_t *y_orig = (uint8_t *)malloc(w * h);
        uint8_t *y_ref  = (uint8_t *)malloc(w * h);
        uint8_t *y_tee  = (uint8_t *)filmsim_host_alloc(w * h);
        for (uint32_t r = 0U; r < h; ++r) {
            for (uint32_t c = 0U; c < w; ++c) {
                uint8_t yv = (uint8_t)r; /* row r has constant y=r -> rows 32..223 hit usqadd fast path! */
                int8_t  gv = tile[r * 512U + c];
                y_buf[r * w + c]  = yv;
                y_orig[r * w + c] = yv;
                y_ref[r * w + c]  = scalar_live_grain_ref(yv, gv);
            }
        }
        memset(y_tee, 0xCC, w * h);
        z8_zf_grain_live_apply_tile_y_rows_clean_tee(y_buf, w, w, 0U, h, tile, 1, y_tee, w, 0);
        assert(memcmp(y_buf, y_ref, w * h) == 0);
        assert(memcmp(y_tee, y_orig, w * h) == 0);

        /* Test 2: Odd width (563 = 512 + 32 + 16 + 3) + twist wrap (row >= 256) + unaligned tee! */
        uint32_t ow = 563U, ost = 576U, oh = 272U;
        uint8_t *oy_buf  = (uint8_t *)malloc(ost * oh);
        uint8_t *oy_orig = (uint8_t *)malloc(ost * oh);
        uint8_t *oy_ref  = (uint8_t *)malloc(ost * oh);
        uint8_t *oy_tee_raw = (uint8_t *)malloc(ost * oh + 32U);
        uint8_t *oy_tee = oy_tee_raw + 3U; /* Deliberately unaligned (addr & 15 == 3) */
        for (uint32_t r = 0U; r < oh; ++r) {
            uint32_t tx0 = ((r >> 8) * Z8_ZF_LIVE_TILE_TWIST) & 511U;
            for (uint32_t c = 0U; c < ow; ++c) {
                /* Mix pure-midtone rows (r&1==0) and full-range rows (r&1==1) */
                uint8_t yv = (r & 1U) ? (uint8_t)((c * 7U + r * 13U) & 255U)
                                      : (uint8_t)(32U + ((c * 5U + r * 3U) % 192U));
                int8_t  gv = tile[(r & 255U) * 512U + ((tx0 + c) & 511U)];
                oy_buf[r * ost + c]  = yv;
                oy_orig[r * ost + c] = yv;
                oy_ref[r * ost + c]  = scalar_live_grain_ref(yv, gv);
            }
        }
        memset(oy_tee_raw, 0xA5, ost * oh + 32U);
        z8_zf_grain_live_apply_tile_y_rows_clean_tee(oy_buf, ost, ow, 0U, oh, tile, 1, oy_tee, ost, 0);
        for (uint32_t r = 0U; r < oh; ++r) {
            assert(memcmp(oy_buf + r * ost, oy_ref + r * ost, ow) == 0);
            assert(memcmp(oy_tee + r * ost, oy_orig + r * ost, ow) == 0);
        }

        /* Test 3: zf_grain_copy_u8_nontemporal (aligned 16B & unaligned + odd lengths) */
        uint8_t *nt_src = (uint8_t *)filmsim_host_alloc(2048U);
        uint8_t *nt_dst = (uint8_t *)filmsim_host_alloc(2048U);
        for (uint32_t i = 0U; i < 2048U; ++i) nt_src[i] = (uint8_t)((i * 29U + 7U) & 255U);
        uint32_t lens[] = { 0U, 1U, 15U, 16U, 63U, 64U, 65U, 128U, 1024U, 1303U };
        for (size_t li = 0U; li < sizeof(lens) / sizeof(lens[0]); ++li) {
            uint32_t n = lens[li];
            memset(nt_dst, 0xEE, 2048U);
            zf_grain_copy_u8_nontemporal(nt_dst, nt_src, n);
            assert(memcmp(nt_dst, nt_src, n) == 0);
            assert(nt_dst[n] == 0xEE);
            /* Unaligned dst fallback path */
            memset(nt_dst, 0xDD, 2048U);
            zf_grain_copy_u8_nontemporal(nt_dst + 5U, nt_src + 3U, n);
            assert(memcmp(nt_dst + 5U, nt_src + 3U, n) == 0);
            assert(nt_dst[5U + n] == 0xDD);
        }

        filmsim_host_free(nt_src); filmsim_host_free(nt_dst);
        free(oy_buf); free(oy_orig); free(oy_ref); free(oy_tee_raw);
        filmsim_host_free(y_buf); free(y_orig); free(y_ref); filmsim_host_free(y_tee);
        filmsim_host_free(tile);
    }

    /* (j3) Demand-driven begin/commit_layer0_push, PER_NP3 parity, newer-frame guard & 320ms post-roll grace */
    {
        reset_host_dram_bump(&rt->xm6, 0U);
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
        assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
        rt->live_ws_ready = 1U;

        Z8FilmSimConfig lcfg;
        z8_filmsim_cfg_default(&lcfg);
        lcfg.hdf_level = Z8_HDF_MEDIUM;
        lcfg.live_link = Z8_LIVE_LINK_ON;
        lcfg.xm6_mode  = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&lcfg, 1U);
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);

        uint32_t w = 1280U, h = 852U;
        uint8_t *sy = (uint8_t *)malloc(w * h);
        uint8_t *sc = (uint8_t *)malloc(w * (h >> 1));
        fill_scene_nv(sy, sc, w, h, w, w, 1, 121U);

        /* Push 1 via split begin + copy_nv12_smp + commit */
        FsLayer0LivePush push;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_MEDIUM, &push) == 1);
        assert(push.active == 1U && push.slot >= 0 && push.slot < 3);
        assert(atomic_load(&rt->asset_readers) == 1U);
        filmsim_runtime_live_copy_nv12_smp(push.dst_y, push.dst_uv, sy, sc, w, h, w, w);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_MEDIUM, 1);
        assert(push.active == 0U && atomic_load(&rt->asset_readers) == 0U);
        assert(atomic_load(&rt->l0_feed_pushes) == 1U);

        /* Fresh GRADED_READY (< 28 ms) exists -> begin_layer0_push SKIPS (returns 0), feed stays active! */
        g_plat_clock_us += 20000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_MEDIUM, &push) == 0);
        assert(filmsim_runtime_live_layer0_feed_active() == 1);

        /* Age 26 ms (still < 28 ms V71.7-r12 cadence throttle) -> STILL SKIPS! */
        g_plat_clock_us += 6000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_MEDIUM, &push) == 0);

        /* Age 29 ms (< 30 ms V71.7-r13 cadence throttle when has_ready == 1) -> STILL SKIPS! */
        g_plat_clock_us += 3000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_MEDIUM, &push) == 0);

        /* Age >= 30 ms with unconsumed GRADED_READY -> begin_layer0_push SUCCEEDS (refreshes stale frame)! */
        g_plat_clock_us += 2000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_MEDIUM, &push) == 1);
        /* Test abort commit (ok == 0) releases slot -> FREE and asset_readers -> 0 */
        int aborted_slot = push.slot;
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_MEDIUM, 0);
        assert(atomic_load(&rt->asset_readers) == 0U);
        assert(fs_tb_get(atomic_load(&rt->lv_tb_state), (unsigned)aborted_slot) == FS_TB_FREE);

        /* Push again and have CPU0 consume GRADED_READY -> CPU0_FRONT; < 24 ms skips, >= 24 ms pushes! */
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_MEDIUM, &push) == 1);
        filmsim_runtime_live_copy_nv12_smp(push.dst_y, push.dst_uv, sy, sc, w, h, w, w);
        uint64_t ts_new = g_plat_clock_us + 50000ULL;
        filmsim_runtime_live_commit_layer0_push(&push, w, h, ts_new, 0U, Z8_HDF_MEDIUM, 1);

        const uint8_t *ay = NULL, *auv = NULL;
        unsigned aw = 0U, ah = 0U;
        uint64_t agen = 0U;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        assert(aw == w && ah == h && memcmp(ay, sy, w * h) == 0 && memcmp(auv, sc, w * (h >> 1)) == 0);
        filmsim_runtime_live_release();

        g_plat_clock_us += 1000ULL; /* Only 1 ms later -> throttled even with has_ready == 0! */
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_MEDIUM, &push) == 0);
        g_plat_clock_us += 24000ULL; /* +25 ms >= 24 ms with has_ready == 0 -> push succeeds! */
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_MEDIUM, &push) == 1);
        uint64_t ts_newer = g_plat_clock_us + 100000ULL;
        filmsim_runtime_live_commit_layer0_push(&push, w, h, ts_newer, 0U, Z8_HDF_MEDIUM, 1);
        int newer_slot = push.slot;

        /* filmsim_tb_finish_grading newer-frame protection: older CPU2_GRADING slot (ts < ts_newer)
         * MUST be discarded to FS_TB_FREE rather than evicting strictly newer GRADED_READY slot! */
        unsigned older_slot = ((unsigned)newer_slot + 1U) % 3U;
        if (fs_tb_get(atomic_load(&rt->lv_tb_state), older_slot) == FS_TB_CPU0_FRONT) {
            older_slot = ((unsigned)newer_slot + 2U) % 3U;
        }
        uint32_t tb = atomic_load(&rt->lv_tb_state);
        tb = fs_tb_set(tb, older_slot, FS_TB_CPU2_GRADING);
        atomic_store(&rt->lv_tb_state, tb);
        rt->lv_slot_us[older_slot] = ts_newer - 5000ULL; /* Strictly older */
        assert(filmsim_tb_finish_grading(rt, older_slot, 1) == 0);
        assert(fs_tb_get(atomic_load(&rt->lv_tb_state), older_slot) == FS_TB_FREE);
        assert(fs_tb_get(atomic_load(&rt->lv_tb_state), (unsigned)newer_slot) == FS_TB_GRADED_READY);

        /* Strictly newer CPU2_GRADING slot DOES supersede older GRADED_READY slot! */
        tb = fs_tb_set(atomic_load(&rt->lv_tb_state), older_slot, FS_TB_CPU2_GRADING);
        atomic_store(&rt->lv_tb_state, tb);
        rt->lv_slot_us[older_slot] = ts_newer + 5000ULL; /* Strictly newer */
        assert(filmsim_tb_finish_grading(rt, older_slot, 1) == 1);
        assert(fs_tb_get(atomic_load(&rt->lv_tb_state), older_slot) == FS_TB_GRADED_READY);
        assert(fs_tb_get(atomic_load(&rt->lv_tb_state), (unsigned)newer_slot) == FS_TB_FREE);

        /* 1500 ms post-roll grace in filmsim_runtime_live_layer0_feed_active() (V71.7-r18) */
        uint64_t push_t = atomic_load(&rt->l0_feed_last_push_us);
        g_mock_post_roll_active = 1;
        g_plat_clock_us = push_t + 220000ULL;  /* ~220ms shutter blackout -> MUST stay active! */
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = push_t + 1490000ULL; /* 1490ms (< 1500ms burst/blackout grace) -> active! */
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = push_t + 1510000ULL; /* > 1500ms -> expires */
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        g_mock_post_roll_active = 0;
        g_plat_clock_us = push_t + 210000ULL; /* Normal mode < 220ms (V71.7-r10) -> active */
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = push_t + 230000ULL; /* Normal mode > 220ms -> expired */
        assert(filmsim_runtime_live_layer0_feed_active() == 0);

        /* PER_NP3 parity in begin_layer0_push: when apply_mode == PER_NP3 and active selector
         * resolves to a recipe with hdf=STRONG + live_link=ON, begin_layer0_push accepts STRONG
         * even if stale ctx->cfg had hdf=OFF! */
        Z8FilmSimConfig base_np3;
        z8_filmsim_cfg_default(&base_np3);
        base_np3.apply_mode = Z8_FS_APPLY_PER_NP3;
        base_np3.wysiwyg_preview = Z8_WYSIWYG_ON;
        z8_filmsim_cfg_finalize(&base_np3, 5U);
        rt->base_cfg = base_np3;
        rt->base_cfg_valid = 1U;
        Z8FilmSimConfig stale_off;
        z8_filmsim_cfg_default(&stale_off);
        filmsim_publish_cfg(rt, &stale_off, 0U, 1U, 2U);

        g_active_pc_sel = 1U; /* Standard slot 1 */
        uint32_t slot_idx = z8_np3_selector_to_slot(g_active_pc_sel);
        assert(slot_idx < Z8_NP3_SLOT_COUNT);
        Z8Np3Recipe rec;
        memset(&rec, 0, sizeof(rec));
        rec.magic = Z8_NP3_RECIPE_MAGIC;
        rec.version = Z8_NP3_RECIPE_VERSION;
        rec.flags = Z8_NP3_RECIPE_FLAG_ENABLED;
        rec.hdf_level = Z8_HDF_STRONG;
        rec.live_link = Z8_LIVE_LINK_ON;
        z8_np3_recipe_finalize(&rec);
        z8_np3_recipe_to_entry(&rec, &rt->recipe_table.entries[slot_idx]);
        rt->recipe_table_loaded = 1U;

        filmsim_reset_live_tb(rt);
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);

        free(sy); free(sc);
    }

    atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (j)\n");
}

/* ============================================================================
 * Test Group (k): V71.7-r9 XM6 Still-Wait (Transient Mailbox & Concurrent EVF),
 *                 Freshness-Aligned Demand LBUF Push & 650 ms Post-Roll Grace
 * ============================================================================ */
static void test_group_k_v71r9_still_wait_and_fresh_lbuf(const uint8_t *zf_raw,
                                                         const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (k)] V71.7-r9: Still transient mailbox wait, EVF concurrent wait, Freshness LBUF (<15ms/>=15ms + wrap), 650ms grace...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
    mock_env_bind_host_win(&env, 0x29U, (void *)zf_raw, FS_ZF_BUF_BYTES, 0x42000000U);

    /* (k0) ABI layout invariants: exact 9544 B size & unchanged telemetry offsets */
    assert(sizeof(struct filmsim_runtime_context) == 9544U);
    assert(offsetof(struct filmsim_runtime_context, l0_feed_last_consume_us_lo) == 9444U);
    assert(offsetof(struct filmsim_runtime_context, lcd_shared) == 9448U);
    assert(offsetof(struct filmsim_runtime_context, l0_feed_last_push_us) == 9528U);
    assert(offsetof(struct filmsim_runtime_context, l0_feed_pushes) == 9536U);

    /* (k1) XM6 Still transient pre-busy mailbox recovery, concurrent EVF wait, & permanent reject */
    {
        uint32_t w = 128U, h = 128U, y_b = w * h, c_b = w * h;
        reset_host_dram_bump(&rt->xm6, 4U * y_b);
        uint64_t sy = HOST_DRAM_DMA_BASE;
        uint64_t sc = sy + y_b;
        uint64_t dy = sc + c_b;
        uint64_t dc = dy + y_b;
        fill_scene_nv(g_host_dram, g_host_dram + y_b, w, h, w, w, 0, 131U);

        Z8Xm6RgblutCurves curves;
        memset(&curves, 0, sizeof(curves));
        curves.source[0] = 0U; curves.source[1] = 1U; curves.source[2] = 2U;
        for (unsigned c = 0U; c < 3U; ++c) {
            for (unsigned i = 0U; i < 256U; ++i) {
                curves.values[c][i] = (uint16_t)((i * 32768U) / 255U);
            }
        }

        /* 1a. Transient pre-busy mailbox (recovers in 2 polls while xm6_busy == 0):
         *     z8_xm6_still_hdf, z8_xm6_still_grain, z8_xm6_rgblut_nv16 ALL succeed cleanly! */
        uint32_t fb0 = rt->xm6.fallback_cnt;
        env.mailbox_busy_countdown = 2U;
        env.submit_calls = 0U;
        assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, sy, sc, dy, dc,
                                w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
               == Z8_XM6_STILL_OK);
        assert(env.mailbox_busy_countdown == 0U && env.submit_calls == 1U && rt->xm6.fallback_cnt == fb0);

        env.mailbox_busy_countdown = 2U;
        env.submit_calls = 0U;
        assert(z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO, dy, dy,
                                  w, h, w, y_b, 3U, 2U, Z8_ZF_BLUR_SHARP, 0U, 99U, zf_raw, NULL)
               == Z8_XM6_STILL_OK);
        assert(env.mailbox_busy_countdown == 0U && env.submit_calls == 1U && rt->xm6.fallback_cnt == fb0);

        env.mailbox_busy_countdown = 2U;
        env.sync_submit_calls = 0U;
        assert(z8_xm6_rgblut_nv16(&rt->xm6, Z8_XM6_MODE_AUTO, &curves,
                                  g_host_dram, g_host_dram + y_b, sy, sc,
                                  g_host_dram + 2U * y_b, g_host_dram + 3U * y_b, dy, dc,
                                  w, h, w, NULL) == Z8_XM6_STILL_OK);
        assert(env.mailbox_busy_countdown == 0U && env.sync_submit_calls == 1U && rt->xm6.fallback_cnt == fb0);

        /* 1b. Active EVF peer (xm6_busy == 1 + mailbox non-idle, releases after 4 sleeps):
         *     z8_xm6_core0_hw_ready()==1, still_hdf/rgblut_nv16 & end-to-end z8_nfsp_worker wait
         *     cleanly and finish on XM6 with ZERO ERR_NOT_READY fallbacks! */
        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        env.mailbox_forced_busy = 1;
        assert(z8_xm6_core0_hw_ready(&rt->xm6, Z8_XM6_MODE_AUTO) == 1);
        env.release_busy_bridge = &rt->xm6;
        env.release_busy_after_sleeps = 4U;
        env.clear_mbox_busy_on_release = 1;
        env.sleep_calls = 0U;
        assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, sy, sc, dy, dc,
                                w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
               == Z8_XM6_STILL_OK);
        assert(env.sleep_calls == 4U && rt->xm6.fallback_cnt == fb0);

        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        env.mailbox_forced_busy = 1;
        env.release_busy_bridge = &rt->xm6;
        env.release_busy_after_sleeps = 4U;
        env.clear_mbox_busy_on_release = 1;
        env.sleep_calls = 0U;
        env.sync_submit_calls = 0U;
        assert(z8_xm6_rgblut_nv16(&rt->xm6, Z8_XM6_MODE_AUTO, &curves,
                                  g_host_dram, g_host_dram + y_b, sy, sc,
                                  g_host_dram + 2U * y_b, g_host_dram + 3U * y_b, dy, dc,
                                  w, h, w, NULL) == Z8_XM6_STILL_OK);
        assert(env.sleep_calls == 4U && env.sync_submit_calls == 1U && rt->xm6.fallback_cnt == fb0);

        /* End-to-end z8_nfsp_worker while EVF holds xm6_busy == 1 + mailbox non-idle! */
        PhotoPlaneSpec sp = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
            .y_dma = sy, .c_dma = sc, .block_base = sy, .block_actual = 2U * y_b
        };
        Z8FilmSimConfig pcfg;
        z8_filmsim_cfg_default(&pcfg);
        pcfg.film_style = Z8_STYLE_NIKON_ZF; pcfg.zf_intensity = 3U; pcfg.zf_size = 2U;
        pcfg.zf_blur_mode = Z8_ZF_BLUR_SHARP; pcfg.hdf_level = Z8_HDF_MEDIUM;
        pcfg.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&pcfg, 1U);
        PhotoSim psim;
        memset(&psim, 0, sizeof(psim));
        psim.xm6 = &rt->xm6; psim.zf_maps = zf_maps; psim.zf_raw_buf = zf_raw;
        psim_build_shot(&psim, &sp, 1U);
        __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
        env.mailbox_forced_busy = 1;
        env.release_busy_bridge = &rt->xm6;
        env.release_busy_after_sleeps = 4U;
        env.clear_mbox_busy_on_release = 1;
        uint32_t prev_still_ok = rt->xm6.still_ok;
        struct z8_native_filmsim_photo ph_evf;
        run_nfsp_shot(&ph_evf, &psim, &pcfg, 901U);
        assert(rt->xm6.still_ok == prev_still_ok + 1U);
        assert(rt->xm6.fallback_cnt == fb0);
        z8_nfsp_retire(&ph_evf, psim.outer_addr);

        /* 1c. Permanently stuck external mailbox (xm6_busy == 0, mailbox_forced_busy == 1):
         *     MUST reject cleanly BEFORE Class 0x24 alloc -> allocs == 0, submits == 0, err == 5! */
        z8_xm6_release_ext_ws(&rt->xm6);
        env.mailbox_forced_busy = 1;
        env.alloc_calls = 0U;
        env.submit_calls = 0U;
        env.sync_submit_calls = 0U;
        assert(z8_xm6_rgblut_nv16(&rt->xm6, Z8_XM6_MODE_AUTO, &curves,
                                  g_host_dram, g_host_dram + y_b, sy, sc,
                                  g_host_dram + 2U * y_b, g_host_dram + 3U * y_b, dy, dc,
                                  w, h, w, NULL) == Z8_XM6_STILL_FALLBACK_CLEAN);
        assert(env.alloc_calls == 0U && env.sync_submit_calls == 0U);
        assert(rt->xm6.last_err == Z8_XM6_ERR_NOT_READY && rt->xm6.breaker_tripped == 0U);

        assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO, sy, sc, dy, dc,
                                w, h, w, w, y_b, c_b, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
               == Z8_XM6_STILL_FALLBACK_CLEAN);
        assert(env.alloc_calls == 0U && env.submit_calls == 0U);
        assert(rt->xm6.last_err == Z8_XM6_ERR_NOT_READY && rt->xm6.breaker_tripped == 0U);

        assert(z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO, dy, dy,
                                  w, h, w, y_b, 3U, 2U, Z8_ZF_BLUR_SHARP, 0U, 99U, zf_raw, NULL)
               == Z8_XM6_STILL_FALLBACK_CLEAN);
        assert(env.alloc_calls == 0U && env.submit_calls == 0U);
        assert(rt->xm6.last_err == Z8_XM6_ERR_NOT_READY && rt->xm6.breaker_tripped == 0U);
        env.mailbox_forced_busy = 0;
    }

    /* (k2) Freshness-aligned demand LBUF push (<15ms skips, >=15ms refreshes even <25ms, 32-bit wrap)
     *  & (k3) 650 ms post-roll grace */
    {
        reset_host_dram_bump(&rt->xm6, 0U);
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
        assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
        rt->live_ws_ready = 1U;

        Z8FilmSimConfig lcfg;
        z8_filmsim_cfg_default(&lcfg);
        lcfg.hdf_level = Z8_HDF_STRONG;
        lcfg.live_link = Z8_LIVE_LINK_ON;
        lcfg.xm6_mode  = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&lcfg, 1U);
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);

        uint32_t w = 1280U, h = 852U;
        uint8_t *sy = (uint8_t *)malloc(w * h);
        uint8_t *sc = (uint8_t *)malloc(w * (h >> 1));
        fill_scene_nv(sy, sc, w, h, w, w, 1, 132U);

        /* Push 1 -> CPU0 consumes via live_acquire_nv12 -> records l0_feed_last_consume_us_lo! */
        filmsim_reset_live_tb(rt);
        assert(atomic_load(&rt->l0_feed_last_consume_us_lo) == 0U);
        sy[0] = 0x11U;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);

        const uint8_t *ay = NULL, *auv = NULL;
        unsigned aw = 0U, ah = 0U;
        uint64_t agen = 0U;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        assert(ay[0] == 0x11U);
        filmsim_runtime_live_release();
        uint32_t c_lo1 = atomic_load(&rt->l0_feed_last_consume_us_lo);
        assert(c_lo1 != 0U);

        /* Repeating CPU0_FRONT when no GRADED_READY exists MUST NOT advance consume timestamp! */
        g_plat_clock_us += 2000ULL;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        filmsim_runtime_live_release();
        assert(atomic_load(&rt->l0_feed_last_consume_us_lo) == c_lo1);

        /* Push 2: at +2 ms (has_ready == 0) skips under V71.7-r13 24 ms lock; at +25 ms succeeds! */
        sy[0] = 0x22U;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 0);
        g_plat_clock_us += 23000ULL;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);
        uint64_t push2_t = atomic_load(&rt->l0_feed_last_push_us);

        /* V71.7-r13 29.97 Hz throttle: at +10 ms AND +16.7 ms (< 30 ms) MUST SKIP while has_ready == 1! */
        g_plat_clock_us = push2_t + 10000ULL;
        sy[0] = 0x2AU;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 0);

        g_plat_clock_us = push2_t + 16700ULL;
        sy[0] = 0x2BU;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 0);

        /* At >= 30 ms since last push (even if unconsumed) -> MUST REFRESH! */
        g_plat_clock_us = push2_t + 30500ULL;
        sy[0] = 0x33U;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);

        /* CPU0's next acquire receives the FRESH 0x33 frame (NOT stale 0x22)! */
        uint64_t agen2 = 0U;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen2, NULL) == 1);
        assert(agen2 > agen && ay[0] == 0x33U);
        filmsim_runtime_live_release();

        /* 64-bit clock wrap past 32-bit boundary 0xFFFFFFFF -> 0x100000000 */
        filmsim_reset_live_tb(rt);
        g_plat_clock_us = UINT64_C(0x00000000FFFF9000);
        sy[0] = 0x44U;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        filmsim_runtime_live_release();
        uint64_t wrap_consume_t = g_plat_clock_us; /* Near 0xFFFF9020 */

        g_plat_clock_us = wrap_consume_t + 24500ULL; /* Near 0xFFFFEFD4 (just before 32-bit wrap) */
        sy[0] = 0x55U;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);
        uint64_t wrap_push_t = atomic_load(&rt->l0_feed_last_push_us);

        /* +8 ms & +16 ms after push (wrapped past 0x100000000ULL, < 30 ms) -> MUST SKIP! */
        g_plat_clock_us = wrap_push_t + 8000ULL;
        assert(g_plat_clock_us > UINT64_C(0x100000000));
        sy[0] = 0x5AU;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 0);

        g_plat_clock_us = wrap_push_t + 16000ULL;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 0);

        /* +30.5 ms after push (wrapped past 0x100000000ULL, >= 30 ms) -> MUST REFRESH! */
        g_plat_clock_us = wrap_push_t + 30500ULL;
        sy[0] = 0x66U;
        assert(filmsim_runtime_live_push_layer0_nv12(sy, sc, w, h, w, w, g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen2, NULL) == 1);
        assert(ay[0] == 0x66U);
        filmsim_runtime_live_release();

        /* (k3) 1500 ms post-roll grace (V71.7-r18) + 220 ms low-light normal grace */
        uint64_t push_t = atomic_load(&rt->l0_feed_last_push_us);
        g_mock_post_roll_active = 1;
        g_plat_clock_us = push_t + 330000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = push_t + 1000000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = push_t + 1490000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = push_t + 1510000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        g_mock_post_roll_active = 0;
        g_plat_clock_us = push_t + 150000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = push_t + 210000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = push_t + 230000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 0);

        free(sy); free(sc);
    }

    atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (k)\n");
}

/* ============================================================================
 * Test Group (l): V71.7-r10 EVF 1:1 Post-Grain Tee (0 Double-Grain on CPU0)
 *                 & 220 ms Dim-Light Reverse-Feed Grace
 * ============================================================================ */
static void test_group_l_v71r10_evf_post_grain_tee_and_grace(const uint8_t *zf_raw,
                                                             const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (l)] V71.7-r10: ABI 9544B, clean vs post-grain tee 0-diff, EVF 1280x852 0-double-grain, LCD/grain-off clean tee, 220ms grace...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
    mock_env_bind_host_win(&env, 0x29U, (void *)zf_raw, FS_ZF_BUF_BYTES, 0x42000000U);

    /* (l0) Strictly frozen 9544 B ABI & ALL probe offsets unchanged */
    assert(sizeof(struct filmsim_runtime_context) == 9544U);
    assert(offsetof(struct filmsim_runtime_context, pool_suspended) == 0x1000U);
    assert(offsetof(struct filmsim_runtime_context, lv_slot_grained_mask) == 0x1008U);
    assert(offsetof(struct filmsim_runtime_context, l0_feed_last_consume_us_lo) == 9444U);
    assert(offsetof(struct filmsim_runtime_context, lcd_shared) == 9448U);
    assert(offsetof(struct filmsim_runtime_context, l0_feed_last_push_us) == 9528U);
    assert(offsetof(struct filmsim_runtime_context, l0_feed_pushes) == 9536U);

    /* (l1) z8_zf_grain_live_apply_tile_y_rows_clean_tee: tee_post_grain == 0 vs 1
     *      0-diff parity across exhaustive 256x256 (aligned stnp) AND odd 563x272 (unaligned + twist) */
    {
        int8_t *tile = (int8_t *)filmsim_host_alloc(Z8_ZF_LIVE_TILE_BYTES);
        for (uint32_t r = 0U; r < 256U; ++r) {
            for (uint32_t c = 0U; c < 512U; ++c) {
                tile[r * 512U + c] = (int8_t)((int32_t)(c & 255U) - 128);
            }
        }

        /* 1a. Exhaustive 256x256 (y in [0..255], g in [-128..127]), 16B-aligned tee (stnp!) */
        uint32_t w = 256U, h = 256U;
        uint8_t *y_orig  = (uint8_t *)malloc(w * h);
        uint8_t *y_ref   = (uint8_t *)malloc(w * h);
        uint8_t *y_buf   = (uint8_t *)filmsim_host_alloc(w * h);
        uint8_t *y_tee0  = (uint8_t *)filmsim_host_alloc(w * h);
        uint8_t *y_tee1  = (uint8_t *)filmsim_host_alloc(w * h);
        for (uint32_t r = 0U; r < h; ++r) {
            for (uint32_t c = 0U; c < w; ++c) {
                uint8_t yv = (uint8_t)r;
                y_orig[r * w + c] = yv;
                y_ref[r * w + c]  = scalar_live_grain_ref(yv, tile[r * 512U + c]);
            }
        }
        memcpy(y_buf, y_orig, w * h);
        memset(y_tee0, 0xCC, w * h);
        z8_zf_grain_live_apply_tile_y_rows_clean_tee(y_buf, w, w, 0U, h, tile, 1, y_tee0, w, 0);
        assert(memcmp(y_buf, y_ref, w * h) == 0);
        assert(memcmp(y_tee0, y_orig, w * h) == 0);

        memcpy(y_buf, y_orig, w * h);
        memset(y_tee1, 0x33, w * h);
        z8_zf_grain_live_apply_tile_y_rows_clean_tee(y_buf, w, w, 0U, h, tile, 1, y_tee1, w, 1);
        assert(memcmp(y_buf, y_ref, w * h) == 0);
        assert(memcmp(y_tee1, y_buf, w * h) == 0); /* Exact 0-diff post-grain tee! */
        assert(memcmp(y_tee1, y_orig, w * h) != 0);

        /* 1b. Odd width (563 = 512 + 32 + 16 + 3), twist wrap (row >= 256), unaligned tee! */
        uint32_t ow = 563U, ost = 576U, oh = 272U;
        uint8_t *oy_orig = (uint8_t *)malloc(ost * oh);
        uint8_t *oy_ref  = (uint8_t *)malloc(ost * oh);
        uint8_t *oy_buf  = (uint8_t *)malloc(ost * oh);
        uint8_t *oy_tee_raw = (uint8_t *)malloc(ost * oh + 32U);
        uint8_t *oy_tee = oy_tee_raw + 5U; /* Unaligned: (addr & 15) == 5 */
        for (uint32_t r = 0U; r < oh; ++r) {
            uint32_t tx0 = ((r >> 8) * Z8_ZF_LIVE_TILE_TWIST) & 511U;
            for (uint32_t c = 0U; c < ow; ++c) {
                uint8_t yv = (r & 1U) ? (uint8_t)((c * 11U + r * 17U) & 255U)
                                      : (uint8_t)(32U + ((c * 7U + r * 5U) % 192U));
                int8_t  gv = tile[(r & 255U) * 512U + ((tx0 + c) & 511U)];
                oy_orig[r * ost + c] = yv;
                oy_ref[r * ost + c]  = scalar_live_grain_ref(yv, gv);
            }
        }
        memcpy(oy_buf, oy_orig, ost * oh);
        memset(oy_tee_raw, 0xA5, ost * oh + 32U);
        z8_zf_grain_live_apply_tile_y_rows_clean_tee(oy_buf, ost, ow, 0U, oh, tile, 1, oy_tee, ost, 1);
        for (uint32_t r = 0U; r < oh; ++r) {
            assert(memcmp(oy_buf + r * ost, oy_ref + r * ost, ow) == 0);
            assert(memcmp(oy_tee + r * ost, oy_buf + r * ost, ow) == 0);
        }

        free(oy_orig); free(oy_ref); free(oy_buf); free(oy_tee_raw);
        free(y_orig); free(y_ref); filmsim_host_free(y_buf);
        filmsim_host_free(y_tee0); filmsim_host_free(y_tee1); filmsim_host_free(tile);
    }

    /* Setup runtime context with real ZF_GRAIN.BIN maps + Full 3-slot Live arena */
    reset_host_dram_bump(&rt->xm6, 0U);
    atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
    atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
    assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
    rt->live_ws_ready = 1U;
    memcpy(rt->zf_maps_box.storage, zf_maps, sizeof(*zf_maps));
    rt->zf_maps_loaded = 1U;
    rt->zf_epoch = 1U;

    Z8FilmSimConfig lcfg;
    z8_filmsim_cfg_default(&lcfg);
    lcfg.film_style      = Z8_STYLE_NIKON_ZF;
    lcfg.zf_intensity    = 4U;
    lcfg.zf_size         = 2U;
    lcfg.zf_blur_mode    = Z8_ZF_BLUR_SHARP;
    lcfg.hdf_level       = Z8_HDF_STRONG;
    lcfg.live_link       = Z8_LIVE_LINK_ON;
    lcfg.wysiwyg_preview = Z8_WYSIWYG_ON;
    lcfg.xm6_mode        = Z8_XM6_MODE_AUTO;
    z8_filmsim_cfg_finalize(&lcfg, 1U);
    filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);
    /* Bake arena GTILE so live_acquire_nv12 returns non-NULL gtile whenever slot is NOT pre-grained */
    assert(filmsim_live_bake_locked(rt, &lcfg) == 1);
    assert(atomic_load(&rt->gtile_ready) == 1U);

    /* (l2) EVF 1280x852 with matching Live grain -> tees POST-GRAIN Y & live_acquire_nv12 returns gtile == NULL! */
    {
        uint32_t w = 1280U, h = 852U;
        uint8_t *evf_orig_y = (uint8_t *)malloc(w * h);
        uint8_t *evf_y      = (uint8_t *)malloc(w * h);
        uint8_t *evf_uv     = (uint8_t *)malloc(w * (h >> 1));
        fill_scene_nv(evf_orig_y, evf_uv, w, h, w, w, 1, 141U);
        memcpy(evf_y, evf_orig_y, w * h);

        filmsim_reset_live_tb(rt);
        assert(filmsim_live_bake_locked(rt, &lcfg) == 1);
        assert(atomic_load(&rt->lv_slot_grained_mask) == 0U);

        FsLayer0LivePush push;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        int pslot = push.slot;
        assert(pslot >= 0 && pslot < 3);
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, evf_y, evf_uv, w, h, w, w,
                                                        push.dst_y, push.dst_uv) == 0);
        assert((atomic_load(&rt->lv_slot_grained_mask) & (1U << (unsigned)pslot)) != 0U);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        assert((atomic_load(&rt->last_live_stages) & Z8_FS_STAGE_GRAIN) != 0U);

        /* Bank Y was grained, and LBUF received the EXACT post-grain Y! */
        assert(memcmp(evf_y, evf_orig_y, w * h) != 0);
        const uint8_t *ay = NULL, *auv = NULL;
        unsigned aw = 0U, ah = 0U;
        uint64_t agen = 0U;
        const int8_t *gtile = (const int8_t *)(uintptr_t)0x1; /* sentinel */
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, &gtile) == 1);
        assert(aw == 1280U && ah == 852U && gtile == NULL);
        assert(atomic_load(&rt->lv_cpu0_gtile_held) == 0U);
        assert(memcmp(ay, evf_y, w * h) == 0);
        assert(memcmp(auv, evf_uv, w * (h >> 1)) == 0);
        filmsim_runtime_live_release();

        /* Repeat acquire of same CPU0_FRONT still suppresses gtile (zero double-grain!) */
        gtile = (const int8_t *)(uintptr_t)0x1;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, &gtile) == 1);
        assert(gtile == NULL);
        filmsim_runtime_live_release();

        /* (l3) LCD 1024x682 with matching Live grain -> STILL tees CLEAN pre-grain Y & returns non-NULL gtile! */
        uint32_t lw = 1024U, lh = 682U;
        uint8_t *lcd_orig_y = (uint8_t *)malloc(lw * lh);
        uint8_t *lcd_y      = (uint8_t *)malloc(lw * lh);
        uint8_t *lcd_uv     = (uint8_t *)malloc(lw * (lh >> 1));
        fill_scene_nv(lcd_orig_y, lcd_uv, lw, lh, lw, lw, 1, 142U);
        memcpy(lcd_y, lcd_orig_y, lw * lh);

        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(lw, lh, 0U, Z8_HDF_STRONG, &push) == 1);
        int lslot = push.slot;
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, lcd_y, lcd_uv, lw, lh, lw, lw,
                                                        push.dst_y, push.dst_uv) == 0);
        assert((atomic_load(&rt->lv_slot_grained_mask) & (1U << (unsigned)lslot)) == 0U);
        filmsim_runtime_live_commit_layer0_push(&push, lw, lh, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);

        assert(memcmp(lcd_y, lcd_orig_y, lw * lh) != 0); /* LCD display bank IS grained */
        gtile = NULL;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, &gtile) == 1);
        assert(aw == 1024U && ah == 682U && gtile != NULL); /* CPU0 gets gtile to apply after 1024->1280 upscale */
        assert(atomic_load(&rt->lv_cpu0_gtile_held) == 1U);
        assert(memcmp(ay, lcd_orig_y, lw * lh) == 0); /* LBUF has CLEAN pre-grain Y! */
        assert(memcmp(auv, lcd_uv, lw * (lh >> 1)) == 0);
        filmsim_runtime_live_release();
        assert(atomic_load(&rt->lv_cpu0_gtile_held) == 0U);

        /* Verify independent CPU2 live_worker_step clears grained bit on slot reuse */
        uint8_t *sub_y = NULL, *sub_uv = NULL;
        unsigned sy_st = 0U, suv_st = 0U;
        /* Mark all 3 mask bits defensively then run independent live_worker_step on submitted slot */
        atomic_store_explicit(&rt->lv_slot_grained_mask, 7U, memory_order_release);
        int sl = filmsim_runtime_live_begin_submit_nv12(lw, lh, &sub_y, &sub_uv, &sy_st, &suv_st);
        assert(sl >= 0 && sl < 3);
        memcpy(sub_y, lcd_orig_y, lw * lh);
        memcpy(sub_uv, lcd_uv, lw * (lh >> 1));
        filmsim_runtime_live_commit_submit_nv12(sl, lw, lh, g_plat_clock_us + 50000ULL, 1);
        env.behavior = MOCK_DSP_RUN_REAL;
        env.async_delay_ticks = 0U;
        assert(filmsim_live_worker_step(rt) == 1);
        assert((atomic_load(&rt->lv_slot_grained_mask) & (1U << (unsigned)sl)) == 0U);
        gtile = NULL;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, &gtile) == 1);
        assert(gtile != NULL);
        filmsim_runtime_live_release();

        /* filmsim_lcd_shared_invalidate() clears lv_slot_grained_mask == 0 */
        atomic_store_explicit(&rt->lv_slot_grained_mask, 7U, memory_order_release);
        filmsim_lcd_shared_invalidate(rt);
        assert(atomic_load(&rt->lv_slot_grained_mask) == 0U);

        /* (l4) EVF 1280x852 when Live Photo wants NO grain (live_link == OFF) -> tees CLEAN pre-grain Y! */
        Z8FilmSimConfig off_live_cfg = lcfg;
        off_live_cfg.live_link = Z8_LIVE_LINK_OFF;
        z8_filmsim_cfg_finalize(&off_live_cfg, 2U);
        filmsim_publish_cfg(rt, &off_live_cfg, 1U, 1U, 2U);
        memcpy(evf_y, evf_orig_y, w * h);
        uint8_t *slot0_y  = rt->arena_blk.cpu + fs_arena_lbuf_off(0U);
        uint8_t *slot0_uv = slot0_y + (((size_t)w * h + 63U) & ~(size_t)63U);
        memset(slot0_y, 0xEE, w * h);
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, evf_y, evf_uv, w, h, w, w,
                                                        slot0_y, slot0_uv) == 0);
        assert(memcmp(evf_y, evf_orig_y, w * h) != 0);   /* Preview bank IS grained */
        assert(memcmp(slot0_y, evf_orig_y, w * h) == 0); /* Live tee is CLEAN pre-grain! */
        assert(atomic_load(&rt->lv_slot_grained_mask) == 0U);

        /* (l5) EVF 1280x852 PER_NP3 transient mismatch (preview intensity=2 vs live snapshot intensity=4)
         *      -> MUST stay clean pre-grain tee (tee_post_grain == 0)! */
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 3U); /* ctx->cfg has zf_intensity = 4 */
        Z8FilmSimConfig base_np3;
        z8_filmsim_cfg_default(&base_np3);
        base_np3.apply_mode = Z8_FS_APPLY_PER_NP3;
        base_np3.wysiwyg_preview = Z8_WYSIWYG_ON;
        z8_filmsim_cfg_finalize(&base_np3, 4U);
        rt->base_cfg = base_np3;
        rt->base_cfg_valid = 1U;
        g_active_pc_sel = 2U;
        uint32_t sidx = z8_np3_selector_to_slot(g_active_pc_sel);
        Z8Np3Recipe rec;
        memset(&rec, 0, sizeof(rec));
        rec.magic = Z8_NP3_RECIPE_MAGIC;
        rec.version = Z8_NP3_RECIPE_VERSION;
        rec.flags = Z8_NP3_RECIPE_FLAG_ENABLED;
        rec.film_style = Z8_STYLE_NIKON_ZF;
        rec.zf_intensity = 2U; /* Different from live snapshot intensity 4! */
        rec.zf_size = 2U;
        rec.zf_blur_mode = Z8_ZF_BLUR_SHARP;
        rec.hdf_level = Z8_HDF_STRONG;
        rec.live_link = Z8_LIVE_LINK_ON;
        z8_np3_recipe_finalize(&rec);
        z8_np3_recipe_to_entry(&rec, &rt->recipe_table.entries[sidx]);
        rt->recipe_table_loaded = 1U;

        memcpy(evf_y, evf_orig_y, w * h);
        memset(slot0_y, 0xDD, w * h);
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, evf_y, evf_uv, w, h, w, w,
                                                        slot0_y, slot0_uv) == 0);
        assert(memcmp(evf_y, evf_orig_y, w * h) != 0);   /* Preview bank IS grained with intensity 2 */
        assert(memcmp(slot0_y, evf_orig_y, w * h) == 0); /* Live tee stays CLEAN pre-grain! */
        assert(atomic_load(&rt->lv_slot_grained_mask) == 0U);
        rt->base_cfg_valid = 0U;

        /* (l6) 220 ms low-light normal grace boundary (15 fps dim-light safe) + 650 ms post-roll
         *      (Note: mock z8_fs_plat_time_us() advances g_plat_clock_us by +10 us per call.) */
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 5U);
        filmsim_reset_live_tb(rt);
        g_plat_clock_us = 5000000ULL;
        assert(filmsim_runtime_live_push_layer0_nv12(evf_orig_y, evf_uv, w, h, w, w,
                                                     g_plat_clock_us, 0U, Z8_HDF_STRONG) == 1);
        uint64_t t_push = atomic_load(&rt->l0_feed_last_push_us);
        g_mock_post_roll_active = 0;
        g_plat_clock_us = t_push + 150000ULL;
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = t_push + 219980ULL; /* +10 us = +219990 < 220000 -> active */
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = t_push + 219990ULL; /* +10 us = +220000 >= 220000 -> expired */
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        g_mock_post_roll_active = 1;
        g_plat_clock_us = t_push + 1499980ULL; /* +10 us = +1499990 < 1500000 -> active (V71.7-r18) */
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        g_plat_clock_us = t_push + 1499990ULL; /* +10 us = +1500000 >= 1500000 -> expired */
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        g_mock_post_roll_active = 0;

        free(lcd_orig_y); free(lcd_y); free(lcd_uv);
        free(evf_orig_y); free(evf_y); free(evf_uv);
    }

    if (rt->wy_gtile_buf) {
        filmsim_host_free(rt->wy_gtile_buf);
        rt->wy_gtile_buf = NULL;
    }
    atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (l)\n");
}

/* ============================================================================
 * Test Group (m): V71.7-r12 XM6 Fused Grain + LBUF Dual-DMA, Zero-Waste SKIP_IVAC,
 *                 30 fps Live Push Cadence Throttle & HUNG_DMA LBUF Quarantine
 * ============================================================================ */
static uint32_t sum_dcache_range(const MockXm6Env *e, uint32_t after_submits,
                                 const void *base, uint32_t bytes)
{
    uintptr_t p0 = (uintptr_t)base & ~(uintptr_t)63U;
    uintptr_t p1 = ((uintptr_t)base + bytes + 63U) & ~(uintptr_t)63U;
    uint32_t total = 0U;
    for (uint32_t i = 0U; i < e->dcache_log_count; ++i) {
        if (e->dcache_log[i].after_submits != after_submits) {
            continue;
        }
        uintptr_t a0 = (uintptr_t)e->dcache_log[i].addr;
        uintptr_t a1 = a0 + e->dcache_log[i].bytes;
        if (a0 >= p0 && a1 <= p1) {
            total += e->dcache_log[i].bytes;
        }
    }
    return total;
}

static void test_group_m_v71r12_fused_grain_tee_and_30fps_throttle(const uint8_t *zf_raw,
                                                                   const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (m)] V71.7-r12: Wire/Token ABI, begin_ex fused grain+LBUF dual-DMA, SKIP_IVAC + safety gate, 1-time gtile civac, 30fps throttle & -2 quarantine...\n");
    (void)zf_raw;

    /* (m0) Frozen ABI assertions */
    assert(sizeof(Z8Xm6HdfIn) == 0x60U);
    assert(offsetof(Z8Xm6HdfIn, fused_flags) == 0x3fU);
    assert(offsetof(Z8Xm6HdfIn, gtile_addr_hi) == 0x4cU);
    assert(offsetof(Z8Xm6HdfIn, ext_work_addr) == 0x50U);
    assert(offsetof(Z8Xm6HdfIn, gtile_addr_lo) == 0x5cU);
    assert(sizeof(Z8Xm6ImageParam) == 0x38U);
    assert(sizeof(Z8Xm6DmaSlots) <= 448U);
    assert(sizeof(Z8Xm6AsyncPreviewToken) == 64U);
    assert(offsetof(Z8Xm6AsyncPreviewToken, fused_magic) == 0x28U);
    assert(offsetof(Z8Xm6AsyncPreviewToken, req_flags) == 0x2cU);
    assert(offsetof(Z8Xm6AsyncPreviewToken, applied_flags) == 0x2dU);
    assert(offsetof(Z8Xm6AsyncPreviewToken, live_slot) == 0x2eU);
    assert(offsetof(Z8Xm6AsyncPreviewToken, tee_y_cpu) == 0x30U);
    assert(offsetof(Z8Xm6AsyncPreviewToken, tee_c_cpu) == 0x38U);
    assert(sizeof(struct filmsim_runtime_context) == 9544U);

    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);

    /* (m1) Direct z8_xm6_preview_hdf_nv12_begin_ex + finish wire fields & cache maintenance */
    {
        uint32_t w = 1280U, h = 852U;
        uint32_t y_b = w * h, c_b = w * (h >> 1);
        uint32_t uv_off = (y_b + 63U) & ~63U;
        uint32_t frame_span = (uv_off + c_b + 511U) & ~511U;
        reset_host_dram_bump(&rt->xm6, 2U * frame_span);

        uint8_t *bank_y = g_host_dram;
        uint8_t *bank_c = bank_y + uv_off;
        uint8_t *tee_y  = g_host_dram + frame_span;
        uint8_t *tee_c  = tee_y + uv_off;
        uint64_t bank_y_alias = HOST_DRAM_DMA_BASE + UINT64_C(0x400000000);
        uint64_t bank_c_alias = bank_y_alias + uv_off;
        uint32_t tee_y_dsp    = HOST_DRAM_DSP_BASE + frame_span;
        uint32_t tee_c_dsp    = tee_y_dsp + uv_off;

        int8_t *gtile = (int8_t *)filmsim_host_alloc(FS_ARENA_GTILE_SIZE);
        mock_env_bind_host_win(&env, 0x29U, gtile, FS_ARENA_GTILE_SIZE, 0x42000000U);
        uint32_t gtile_dsp = 0U;
        assert(z8_xm6_core0_arm_to_dsp32(&rt->xm6, (uint64_t)(uintptr_t)gtile,
                                         FS_ARENA_GTILE_SIZE, &gtile_dsp) == 1);
        assert(gtile_dsp == 0x42000000U);

        fill_scene_nv(bank_y, bank_c, w, h, w, w, 1, 151U);
        memset(tee_y, 0xAA, y_b);
        memset(tee_c, 0x55, c_b);

        /* 1a. Fused Grain + Tee + Post-Grain + SKIP_IVAC */
        env.behavior = MOCK_DSP_RUN_REAL;
        env.async_delay_ticks = 0U;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        Z8Xm6AsyncPreviewToken tok;
        memset(&tok, 0, sizeof(tok));
        uint8_t fflags = (uint8_t)(Z8_XM6_HDF_FLAG_FUSED_GTILE |
                                   Z8_XM6_HDF_FLAG_TEE_LBUF |
                                   Z8_XM6_HDF_FLAG_TEE_POST_GRAIN);
        uint8_t rflags = (uint8_t)(V71R7_XM6_FUSED_REQ_GRAIN |
                                   V71R7_XM6_FUSED_REQ_TEE_LBUF |
                                   V71R7_XM6_FUSED_REQ_SKIP_IVAC);
        uint8_t aflags = (uint8_t)(V71R7_XM6_FUSED_OUT_GRAIN |
                                   V71R7_XM6_FUSED_OUT_TEE_LBUF |
                                   V71R7_XM6_FUSED_OUT_POST_GRAIN);
        assert(z8_xm6_preview_hdf_nv12_begin_ex(&rt->xm6, Z8_XM6_MODE_AUTO,
                                                bank_y, bank_c, bank_y_alias, bank_c_alias,
                                                w, h, w, w, Z8_HDF_STRONG,
                                                fflags, gtile_dsp,
                                                tee_y, tee_c, tee_y_dsp, tee_c_dsp,
                                                rflags, aflags, 1, &tok) == Z8_XM6_LIVE_OK);
        assert(tok.active == 1U && tok.fused_magic == V71R7_XM6_FUSED_REQ_MAGIC);
        assert(tok.req_flags == rflags && tok.applied_flags == aflags && tok.live_slot == 1);
        assert(tok.tee_y_cpu == tee_y && tok.tee_c_cpu == tee_c);

        /* Verify exact wire fields submitted to Slot 41 */
        assert(env.last_hdf_in.fused_flags == fflags);
        assert(env.last_hdf_in.gtile_addr_hi == 0U);
        assert(env.last_hdf_in.gtile_addr_lo == gtile_dsp);
        assert(env.last_hdf_in.src.plane_addr[2] == (uint64_t)tee_y_dsp);
        assert(env.last_hdf_in.src.stride[2] == (int32_t)w);
        assert(env.last_hdf_out.plane_addr[2] == (uint64_t)tee_c_dsp);
        assert(env.last_hdf_out.stride[2] == (int32_t)w);

        /* Pre-submit civac covered BOTH bank Y/C and LBUF tee Y/C */
        assert(sum_dcache_range(&env, 0U, bank_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 0U, bank_c, c_b) >= c_b);
        assert(sum_dcache_range(&env, 0U, tee_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 0U, tee_c, c_b) >= c_b);

        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(tok.active == 0U && tok.applied_flags == aflags);
        /* SKIP_IVAC suppressed bank dc ivac completely while STILL invalidating LBUF tee! */
        assert(sum_dcache_range(&env, 1U, bank_y, y_b) == 0U);
        assert(sum_dcache_range(&env, 1U, bank_c, c_b) == 0U);
        assert(sum_dcache_range(&env, 1U, tee_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 1U, tee_c, c_b) >= c_b);

        /* 1b. Legacy z8_xm6_preview_hdf_nv12_begin zeroes all fused fields & invalidates bank */
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             bank_y, bank_c, bank_y_alias, bank_c_alias,
                                             w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
        assert(tok.fused_magic == 0U && tok.req_flags == 0U && tok.applied_flags == 0U);
        assert(tok.tee_y_cpu == NULL && tok.tee_c_cpu == NULL);
        assert(env.last_hdf_in.fused_flags == 0U && env.last_hdf_in.gtile_addr_lo == 0U);
        assert(env.last_hdf_in.src.plane_addr[2] == 0U && env.last_hdf_in.src.stride[2] == 0);
        assert(env.last_hdf_out.plane_addr[2] == 0U && env.last_hdf_out.stride[2] == 0);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(sum_dcache_range(&env, 1U, bank_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 1U, bank_c, c_b) >= c_b);

        /* 1c. Drained timeout (SKIP_DIRTY) invalidates BOTH bank AND LBUF tee & clears applied_flags */
        env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin_ex(&rt->xm6, Z8_XM6_MODE_AUTO,
                                                bank_y, bank_c, bank_y_alias, bank_c_alias,
                                                w, h, w, w, Z8_HDF_STRONG,
                                                fflags, gtile_dsp,
                                                tee_y, tee_c, tee_y_dsp, tee_c_dsp,
                                                rflags, aflags, 1, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_SKIP_DIRTY);
        assert(tok.applied_flags == 0U);
        assert(sum_dcache_range(&env, 1U, bank_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 1U, bank_c, c_b) >= c_b);
        assert(sum_dcache_range(&env, 1U, tee_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 1U, tee_c, c_b) >= c_b);
        z8_xm6_clear_live_soft_backoff(&rt->xm6);

        /* 1d. Hung DMA (HUNG_DMA) touches ZERO post-submit cache lines & clears applied_flags */
        env.behavior = MOCK_DSP_TIMEOUT_STUCK;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin_ex(&rt->xm6, Z8_XM6_MODE_AUTO,
                                                bank_y, bank_c, bank_y_alias, bank_c_alias,
                                                w, h, w, w, Z8_HDF_STRONG,
                                                fflags, gtile_dsp,
                                                tee_y, tee_c, tee_y_dsp, tee_c_dsp,
                                                rflags, aflags, 1, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_HUNG_DMA);
        assert(tok.applied_flags == 0U && rt->xm6.breaker_tripped == 1U);
        for (uint32_t i = 0U; i < env.dcache_log_count; ++i) {
            assert(env.dcache_log[i].after_submits == 0U);
        }
        assert(env.pending_req != NULL);
        env.pending_req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
        env.pending_req->callback(UINT32_C(0x42180003), env.pending_req);
        env.pending_req = NULL;
        env.behavior = MOCK_DSP_RUN_REAL;
        z8_xm6_reset_breaker(&rt->xm6);

        filmsim_host_free(gtile);
    }

    /* (m2) End-to-end filmsim_wysiwyg_begin_hdf_nv12 / finish_hdf_nv12 fused integration */
    {
        reset_host_dram_bump(&rt->xm6, 0U);
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
        assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
        rt->live_ws_ready = 1U;
        memcpy(rt->zf_maps_box.storage, zf_maps, sizeof(*zf_maps));
        rt->zf_maps_loaded = 1U;
        rt->zf_epoch = 1U;

        /* Pre-allocate wy_gtile_buf inside a mapped IOMMU window (0x29) so XM6 fused grain binds */
        rt->wy_gtile_buf = (int8_t *)filmsim_host_alloc(FS_ARENA_GTILE_SIZE);
        rt->wy_gtile_ready = 0U;
        mock_env_bind_host_win(&env, 0x29U, rt->wy_gtile_buf, FS_ARENA_GTILE_SIZE, 0x42000000U);

        Z8FilmSimConfig lcfg;
        z8_filmsim_cfg_default(&lcfg);
        lcfg.film_style      = Z8_STYLE_NIKON_ZF;
        lcfg.zf_intensity    = 4U;
        lcfg.zf_size         = 2U;
        lcfg.zf_blur_mode    = Z8_ZF_BLUR_SHARP;
        lcfg.hdf_level       = Z8_HDF_STRONG;
        lcfg.live_link       = Z8_LIVE_LINK_ON;
        lcfg.wysiwyg_preview = Z8_WYSIWYG_ON;
        lcfg.xm6_mode        = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&lcfg, 1U);
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);
        assert(filmsim_live_bake_locked(rt, &lcfg) == 1);

        /* Place simulated Layer 0 display bank at 14 MiB inside g_host_dram (disjoint from arena_blk) */
        uint32_t bank_off = 14U * 1024U * 1024U;
        uint32_t w = 1280U, h = 852U;
        uint32_t y_b = w * h, c_b = w * (h >> 1);
        uint32_t uv_off = (y_b + 63U) & ~63U;
        uint8_t *bank_y = g_host_dram + bank_off;
        uint8_t *bank_c = bank_y + uv_off;
        uintptr_t bank_y_dma = (uintptr_t)(HOST_DRAM_DMA_BASE + bank_off);
        uintptr_t bank_c_dma = (uintptr_t)(HOST_DRAM_DMA_BASE + bank_off + uv_off);
        fill_scene_nv(bank_y, bank_c, w, h, w, w, 1, 161U);

        /* 2a. EVF 1280x852: Grain + LBUF Tee + SKIP_IVAC -> ALL fused + POST_GRAIN + 1-time gtile civac */
        filmsim_reset_live_tb(rt);
        assert(filmsim_live_bake_locked(rt, &lcfg) == 1);
        FsLayer0LivePush push;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        int pslot = push.slot;
        assert(pslot >= 0 && pslot < 3);

        Z8Xm6AsyncPreviewToken tok;
        memset(&tok, 0, sizeof(tok));
        tok.fused_magic = V71R7_XM6_FUSED_REQ_MAGIC;
        tok.req_flags   = (uint8_t)(V71R7_XM6_FUSED_REQ_GRAIN |
                                    V71R7_XM6_FUSED_REQ_TEE_LBUF |
                                    V71R7_XM6_FUSED_REQ_SKIP_IVAC);
        tok.live_slot   = (int8_t)pslot;

        env.behavior = MOCK_DSP_RUN_REAL;
        env.async_delay_ticks = 0U;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;

        assert(filmsim_wysiwyg_begin_hdf_nv12(rt, bank_y, bank_c, bank_y_dma, bank_c_dma,
                                              w, h, w, w, Z8_HDF_STRONG, Z8_XM6_MODE_AUTO,
                                              &tok, (uint32_t)sizeof(tok)) == 0);
        assert(filmsim_wysiwyg_poll_hdf_done(rt) == 1);
        assert(tok.applied_flags == (V71R7_XM6_FUSED_OUT_GRAIN |
                                     V71R7_XM6_FUSED_OUT_TEE_LBUF |
                                     V71R7_XM6_FUSED_OUT_POST_GRAIN));
        assert((tok.req_flags & V71R7_XM6_FUSED_REQ_SKIP_IVAC) != 0U);
        assert(env.last_hdf_in.fused_flags == (Z8_XM6_HDF_FLAG_FUSED_GTILE |
                                               Z8_XM6_HDF_FLAG_TEE_LBUF |
                                               Z8_XM6_HDF_FLAG_TEE_POST_GRAIN));
        assert(env.last_hdf_in.gtile_addr_lo >= 0x42000000U &&
               env.last_hdf_in.gtile_addr_lo <= 0x42000000U + FS_ARENA_GTILE_SIZE - FS_ARENA_GTILE_VIEW_BYTES &&
               ((env.last_hdf_in.gtile_addr_lo - 0x42000000U) & 511U) == 0U);
        uint32_t first_gtile_dsp = env.last_hdf_in.gtile_addr_lo;
        assert(env.last_hdf_in.src.plane_addr[2] ==
               (uint64_t)(HOST_DRAM_DSP_BASE + (uint32_t)(rt->arena_blk.dma - HOST_DRAM_DMA_BASE) +
                          fs_arena_lbuf_off((unsigned)pslot)));
        assert(env.last_hdf_out.plane_addr[2] == env.last_hdf_in.src.plane_addr[2] + uv_off);
        /* wy_gtile_buf cleaned ONCE on first bake/copy */
        assert(sum_dcache_range(&env, 0U, rt->wy_gtile_buf, FS_ARENA_GTILE_SIZE) == FS_ARENA_GTILE_SIZE);

        assert(filmsim_wysiwyg_finish_hdf_nv12(rt, &tok, (uint32_t)sizeof(tok)) == 0);
        assert(sum_dcache_range(&env, 1U, bank_y, y_b) == 0U);
        assert(sum_dcache_range(&env, 1U, bank_c, c_b) == 0U);
        assert(sum_dcache_range(&env, 1U, push.dst_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 1U, push.dst_uv, c_b) >= c_b);
        assert((atomic_load(&rt->lv_slot_grained_mask) & (1U << (unsigned)pslot)) != 0U);

        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        assert((atomic_load(&rt->last_live_stages) & Z8_FS_STAGE_GRAIN) != 0U);
        const uint8_t *ay = NULL, *auv = NULL;
        unsigned aw = 0U, ah = 0U;
        uint64_t agen = 0U;
        const int8_t *gtile_out = (const int8_t *)(uintptr_t)0x1;
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, &gtile_out) == 1);
        assert(aw == 1280U && ah == 852U && gtile_out == NULL); /* Zero double-grain on CPU0! */
        filmsim_runtime_live_release();

        /* 2b. Second frame with same (gkey, zepoch) -> 0 per-frame wy_gtile_buf civac! */
        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        memset(&tok, 0, sizeof(tok));
        tok.fused_magic = V71R7_XM6_FUSED_REQ_MAGIC;
        tok.req_flags   = (uint8_t)(V71R7_XM6_FUSED_REQ_GRAIN |
                                    V71R7_XM6_FUSED_REQ_TEE_LBUF |
                                    V71R7_XM6_FUSED_REQ_SKIP_IVAC);
        tok.live_slot   = (int8_t)push.slot;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        assert(filmsim_wysiwyg_begin_hdf_nv12(rt, bank_y, bank_c, bank_y_dma, bank_c_dma,
                                              w, h, w, w, Z8_HDF_STRONG, Z8_XM6_MODE_AUTO,
                                              &tok, (uint32_t)sizeof(tok)) == 0);
        assert(sum_dcache_range(&env, 0U, rt->wy_gtile_buf, FS_ARENA_GTILE_SIZE) == 0U);
        /* Dynamic 30 Hz grain shifts gtile_addr_lo on the next 30 Hz frame with 0 B civac! */
        assert(env.last_hdf_in.gtile_addr_lo != first_gtile_dsp);
        assert(env.last_hdf_in.gtile_addr_lo >= 0x42000000U &&
               env.last_hdf_in.gtile_addr_lo <= 0x42000000U + FS_ARENA_GTILE_SIZE - FS_ARENA_GTILE_VIEW_BYTES);
        assert(filmsim_wysiwyg_finish_hdf_nv12(rt, &tok, (uint32_t)sizeof(tok)) == 0);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);

        /* 2c. LCD 1024x682 -> FUSED_GTILE + TEE_LBUF, strictly NO POST_GRAIN (clean pre-grain tee!) */
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, &gtile_out) == 1);
        filmsim_runtime_live_release();
        uint32_t lw = 1024U, lh = 682U;
        uint32_t ly_b = lw * lh, luv_off = (ly_b + 63U) & ~63U;
        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(lw, lh, 0U, Z8_HDF_STRONG, &push) == 1);
        int lslot = push.slot;
        memset(&tok, 0, sizeof(tok));
        tok.fused_magic = V71R7_XM6_FUSED_REQ_MAGIC;
        tok.req_flags   = (uint8_t)(V71R7_XM6_FUSED_REQ_GRAIN |
                                    V71R7_XM6_FUSED_REQ_TEE_LBUF |
                                    V71R7_XM6_FUSED_REQ_SKIP_IVAC);
        tok.live_slot   = (int8_t)lslot;
        assert(filmsim_wysiwyg_begin_hdf_nv12(rt, bank_y, bank_y + luv_off,
                                              bank_y_dma, bank_y_dma + luv_off,
                                              lw, lh, lw, lw, Z8_HDF_STRONG, Z8_XM6_MODE_AUTO,
                                              &tok, (uint32_t)sizeof(tok)) == 0);
        assert(tok.applied_flags == (V71R7_XM6_FUSED_OUT_GRAIN | V71R7_XM6_FUSED_OUT_TEE_LBUF));
        assert(env.last_hdf_in.fused_flags == (Z8_XM6_HDF_FLAG_FUSED_GTILE | Z8_XM6_HDF_FLAG_TEE_LBUF));
        assert(filmsim_wysiwyg_finish_hdf_nv12(rt, &tok, (uint32_t)sizeof(tok)) == 0);
        assert((atomic_load(&rt->lv_slot_grained_mask) & (1U << (unsigned)lslot)) == 0U);
        filmsim_runtime_live_commit_layer0_push(&push, lw, lh, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);

        /* 2d. Safety Gate: when wy_gtile_buf fails IOMMU (unmap win 0x29), OUT_GRAIN == 0
         *     -> SKIP_IVAC is CLEARED automatically so bank dc ivac RUNS for ARM grain fallback! */
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, &gtile_out) == 1);
        filmsim_runtime_live_release();
        env.wins[0x29U - 0x28U] = (MockWin){ 0U, 0U, 0U, NULL, 0U }; /* Unmap gtile IOMMU window */
        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        memset(&tok, 0, sizeof(tok));
        tok.fused_magic = V71R7_XM6_FUSED_REQ_MAGIC;
        tok.req_flags   = (uint8_t)(V71R7_XM6_FUSED_REQ_GRAIN |
                                    V71R7_XM6_FUSED_REQ_TEE_LBUF |
                                    V71R7_XM6_FUSED_REQ_SKIP_IVAC);
        tok.live_slot   = (int8_t)push.slot;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        assert(filmsim_wysiwyg_begin_hdf_nv12(rt, bank_y, bank_c, bank_y_dma, bank_c_dma,
                                              w, h, w, w, Z8_HDF_STRONG, Z8_XM6_MODE_AUTO,
                                              &tok, (uint32_t)sizeof(tok)) == 0);
        assert(tok.applied_flags == V71R7_XM6_FUSED_OUT_TEE_LBUF);
        assert((tok.req_flags & V71R7_XM6_FUSED_REQ_SKIP_IVAC) == 0U); /* Safety gate cleared SKIP_IVAC! */
        assert(env.last_hdf_in.fused_flags == Z8_XM6_HDF_FLAG_TEE_LBUF);
        assert(env.last_hdf_in.gtile_addr_lo == 0U);
        assert(filmsim_wysiwyg_finish_hdf_nv12(rt, &tok, (uint32_t)sizeof(tok)) == 0);
        /* Bank Y/C WERE invalidated for ARM fallback, AND LBUF tee was invalidated! */
        assert(sum_dcache_range(&env, 1U, bank_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 1U, bank_c, c_b) >= c_b);
        assert(sum_dcache_range(&env, 1U, push.dst_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 1U, push.dst_uv, c_b) >= c_b);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);

        /* (m3) 60 fps EVF vs 30 fps CPU0 cadence simulation + commit(-2) LBUF quarantine */
        filmsim_reset_live_tb(rt);
        g_plat_clock_us = 10000000ULL;
        uint32_t pushes_ok = 0U, pushes_skip = 0U;
        uint64_t next_cfr_us = g_plat_clock_us + 33370ULL;
        for (uint32_t evf = 0U; evf < 10U; ++evf) {
            if (g_plat_clock_us >= next_cfr_us) {
                assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
                filmsim_runtime_live_release();
                next_cfr_us += 33370ULL;
            }
            if (filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push)) {
                ++pushes_ok;
                filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us,
                                                        0U, Z8_HDF_STRONG, 1);
            } else {
                ++pushes_skip;
            }
            g_plat_clock_us += 16680ULL; /* 60 fps EVF step */
        }
        /* Exact 30 fps push cadence: 5 pushes & 5 skipped intermediate frames across 10 EVF ticks! */
        assert(pushes_ok == 5U && pushes_skip == 5U);

        /* Boundary check: 29.9 ms skips when has_ready==1, 30.1 ms refreshes (V71.7-r13) */
        uint64_t last_p = atomic_load(&rt->l0_feed_last_push_us);
        g_plat_clock_us = last_p + 29900ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 0);
        g_plat_clock_us = last_p + 30100ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);

        /* commit(..., -2) on XM6 HUNG_DMA quarantines LBUF slot & releases reader lock cleanly! */
        int qslot = push.slot;
        assert(qslot >= 0 && qslot < 3);
        assert(atomic_load(&rt->asset_readers) == 1U);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, -2);
        assert(push.active == 0U);
        assert(atomic_load(&rt->asset_readers) == 0U);
        assert(fs_tb_get(atomic_load(&rt->lv_tb_state), (unsigned)qslot) == FS_TB_QUARANTINED);
        assert((atomic_load(&rt->lv_slot_grained_mask) & (1U << (unsigned)qslot)) == 0U);

        /* Subsequent begin_layer0_push MUST NEVER touch the quarantined slot! */
        g_plat_clock_us += 35000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        assert(push.slot != qslot);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        assert(fs_tb_get(atomic_load(&rt->lv_tb_state), (unsigned)qslot) == FS_TB_QUARANTINED);
    }

    if (rt->wy_gtile_buf) {
        filmsim_host_free(rt->wy_gtile_buf);
        rt->wy_gtile_buf = NULL;
    }
    atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (m)\n");
}

/* ============================================================================
 * Test Group (n): V71.7-r13 Performance & Cadence Fixes
 *   (n0) Frozen 9544 B ABI + lv_lbuf_tee_clean_mask @ 0x1018
 *   (n1) EVF Preview (is_live == 2) <= 2500 us cooperative dly_tsk(0) fast-poll
 *        prologue (overlapped finish 0 ms sleep, >2.5 ms fallback to dly_tsk(1),
 *        static-clock 64-iter guard, already-expired guard, is_live==1/0 unchanged)
 *   (n2) LBUF Tee pre-submit civac skip on clean slot + re-dirty after CPU writes
 *        (copy_nv12_smp, apply_grain_and_tee_nv12, begin_submit_nv12, res switch, suspend)
 *   (n3) Exact 29.97 Hz L0->Live push cadence lock across all 60 Hz EVF phases +
 *        30 Hz LCD / 15 Hz low-light 100% pass-through + 24 ms / 30 ms boundaries
 * ============================================================================ */
static void test_group_n_v71r13_perf_and_cadence_fixes(const uint8_t *zf_raw,
                                                       const z8_zf_grain_maps *zf_maps)
{
    (void)zf_raw;
    printf("[Test (n)] V71.7-r13: EVF dly_tsk(0) fast-poll, LBUF Tee civac skip/re-dirty, exact 29.97 Hz lock...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);

    /* (n0) Frozen ABI sizes & offsets */
    assert(sizeof(struct filmsim_runtime_context) == 9544U);
    assert(offsetof(struct filmsim_runtime_context, lv_slot_grained_mask) == 0x1008U);
    assert(offsetof(struct filmsim_runtime_context, lv_lbuf_tee_clean_mask) == 0x10CU);
    assert(offsetof(struct filmsim_runtime_context, l0_feed_last_push_us) == 9528U);
    assert(offsetof(struct filmsim_runtime_context, l0_feed_pushes) == 9536U);
    assert(atomic_load(&rt->lv_lbuf_tee_clean_mask) == 0U);

    /* (n1) V71.7-r14 EVF Preview (is_live == 2) sub-250 us xm6_cpu_yield() + 250..2500 us dly_tsk(0) */
    {
        uint32_t w = 1280U, h = 852U, y_b = w * h, c_b = w * (h >> 1);
        uint32_t uv_off = (y_b + 63U) & ~63U;
        reset_host_dram_bump(&rt->xm6, uv_off + c_b);
        uint8_t *xm6_y = g_host_dram, *xm6_c = g_host_dram + uv_off;
        uint8_t *arm_y = (uint8_t *)malloc(y_b), *arm_c = (uint8_t *)malloc(c_b);
        uint8_t *arm_ws = (uint8_t *)filmsim_host_alloc(Z8_FILMSIM_WORKSPACE_BYTES);
        uint64_t y_alias = HOST_DRAM_DMA_BASE + UINT64_C(0x400000000);
        uint64_t c_alias = y_alias + uv_off;
        Z8Xm6AsyncPreviewToken tok;

        /* 1a. Sub-250 us overlapped EVF completion (120 us & 245 us remaining after ~7.0 ms
         *     CPU2 copy+LUT overlap): finishes purely via xm6_cpu_yield() with ZERO
         *     hw_sleep_ms(0) calls (avoids TOPPERS 0-1 ms tick sleep!) and ZERO hw_sleep_ms(1)! */
        fill_scene_nv(xm6_y, xm6_c, w, h, w, w, 1, 171U);
        memcpy(arm_y, xm6_y, y_b); memcpy(arm_c, xm6_c, c_b);
        env.behavior = MOCK_DSP_RUN_REAL;
        env.async_delay_ticks = 0U;
        env.async_delay_yields = 0U;
        env.async_delay_us = 3620U; /* +3500 us in mock_execute_real_dsp => ~7.12 ms total */
        env.dly0_sleep_us = 500U;   /* Model TOPPERS 0.5 ms avg dly_tsk(0) next-tick sleep */
        memset(&tok, 0, sizeof(tok));
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             xm6_y, xm6_c, y_alias, c_alias,
                                             w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
        env.clock_us += 3500ULL; /* 7.0 ms total overlap elapsed; 120 us remaining (< 250 us!) */
        assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 0);
        env.sleep_calls = 0U;
        env.yield_calls = 0U;
        uint32_t t_calls0 = env.time_us_calls;
        uint64_t fin_t0 = env.clock_us;
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(env.yield_calls == 0U && env.sleep_calls == 0U);
        assert(env.time_us_calls - t_calls0 >= 20U);
        assert(env.clock_us - fin_t0 < 250ULL);
        assert(z8_hdf_live_nv12_1280(arm_y, w, arm_c, w, h, Z8_HDF_STRONG, 0U,
                                     NULL, NULL, arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
        assert(memcmp(xm6_y, arm_y, y_b) == 0 && memcmp(xm6_c, arm_c, c_b) == 0);

        /* Upper sub-250 us boundary (245 us after wait_t0): STILL 0 hw_sleep_ms(0) & 0 hw_sleep_ms(1)! */
        env.async_delay_us = 3750U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             xm6_y, xm6_c, y_alias, c_alias,
                                             w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
        env.clock_us += 3500ULL; /* wait_t0 = clock_us + 5 => 245 us remaining! */
        assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 0);
        env.sleep_calls = 0U;
        env.yield_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(env.yield_calls == 0U && env.sleep_calls == 0U);

        /* 1b. 300..2000 us completion: polls <250 us via xm6_cpu_yield(), then transitions
         *     cleanly to hw_sleep_ms(0) (dly_tsk(0)) with ZERO hw_sleep_ms(1) calls! */
        static const uint32_t k_mid_rem_us[2] = { 300U, 1600U };
        for (unsigned mi = 0U; mi < 2U; ++mi) {
            env.async_delay_us = 3505U + k_mid_rem_us[mi];
            env.dly0_sleep_us = 450U;
            assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                                 xm6_y, xm6_c, y_alias, c_alias,
                                                 w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
            env.clock_us += 3500ULL; /* k_mid_rem_us[mi] remaining from wait_t0 */
            assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 0);
            env.sleep_calls = 0U;
            env.yield_calls = 0U;
            t_calls0 = env.time_us_calls;
            assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
            assert(env.yield_calls > 0U && env.sleep_calls == 0U);
            /* Must have spun 50 x 5 us = 250 us via xm6_cpu_yield() BEFORE first dly_tsk(0)! */
            assert(env.time_us_calls - t_calls0 >= 50U + env.yield_calls);
        }

        /* Also verify cooperative yield-count retirement (5 hw_sleep_ms(0) calls after 250 us) */
        env.async_delay_us = 0U;
        env.dly0_sleep_us = 0U;
        env.async_delay_ticks = 0U;
        env.async_delay_yields = 5U;
        env.sleep_calls = 0U;
        env.yield_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             xm6_y, xm6_c, y_alias, c_alias,
                                             w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
        env.clock_us += 4500ULL;
        assert(z8_xm6_preview_hdf_nv12_poll_done(&rt->xm6) == 0);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(env.yield_calls == 5U && env.sleep_calls == 0U);

        /* 1c. Slow EVF frame (> 2.5 ms remaining): runs 250 us xm6_cpu_yield() + 250..2500 us
         *     dly_tsk(0) then cleanly falls back to dly_tsk(1) (2 ms ticks) and succeeds */
        env.async_delay_ticks = 2U;
        env.async_delay_yields = 0U;
        env.dly0_sleep_us = 500U;
        env.sleep_calls = 0U;
        env.yield_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             xm6_y, xm6_c, y_alias, c_alias,
                                             w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(env.yield_calls > 0U && env.sleep_calls == 2U);
        env.dly0_sleep_us = 0U;

        /* 1d. Static-clock host mock: stall_iters guard breaks after 64 xm6_cpu_yield() polls
         *     (0 hw_sleep_ms(0) since clock stays <250 us, zero hang!) and falls through to dly_tsk(1) */
        env.static_clock = 1;
        env.async_delay_ticks = 2U;
        env.async_delay_yields = 0U;
        env.sleep_calls = 0U;
        env.yield_calls = 0U;
        t_calls0 = env.time_us_calls;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             xm6_y, xm6_c, y_alias, c_alias,
                                             w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_OK);
        assert(env.yield_calls == 0U && env.sleep_calls == 2U);
        assert(env.time_us_calls - t_calls0 >= 65U && env.time_us_calls - t_calls0 <= 72U);
        env.static_clock = 0;

        /* 1e. Already-expired EVF frame (wait_t0 - t0 >= timeout_ms): 0 yields, 0 sleeps, immediate cancel */
        env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
        env.async_delay_ticks = 0U;
        env.async_delay_yields = 0U;
        env.yield_calls = 0U;
        env.sleep_calls = 0U;
        env.cancel_calls = 0U;
        assert(z8_xm6_preview_hdf_nv12_begin(&rt->xm6, Z8_XM6_MODE_AUTO,
                                             xm6_y, xm6_c, y_alias, c_alias,
                                             w, h, w, w, Z8_HDF_STRONG, &tok) == Z8_XM6_LIVE_OK);
        env.clock_us += (uint64_t)tok.timeout_ms * 1000ULL + 100ULL;
        t_calls0 = env.time_us_calls;
        assert(z8_xm6_preview_hdf_nv12_finish(&rt->xm6, &tok) == Z8_XM6_LIVE_SKIP_DIRTY);
        assert(env.yield_calls == 0U && env.sleep_calls == 0U && env.cancel_calls == 1U);
        assert(env.time_us_calls - t_calls0 <= 4U);
        z8_xm6_clear_live_soft_backoff(&rt->xm6);
        env.behavior = MOCK_DSP_RUN_REAL;

        /* 1f. Live Mode-2 (is_live == 1) & Still (is_live == 0) unchanged */
        uint32_t lw = 1024U, lh = 682U, lyb = lw * lh, luv_off = (lyb + 63U) & ~63U;
        env.async_delay_ticks = 3U;
        env.async_delay_yields = 0U;
        env.yield_calls = 0U;
        env.sleep_calls = 0U;
        assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                    g_host_dram, g_host_dram + luv_off,
                                    y_alias, y_alias + luv_off,
                                    lw, lh, lw, lw, Z8_HDF_MEDIUM) == Z8_XM6_LIVE_OK);
        assert(env.yield_calls == 0U && env.sleep_calls == 3U);
        env.async_delay_ticks = 0U;

        /* Still/Diag (is_live == 0) at 1000 us (> 250 us) STILL uses pure xm6_cpu_yield() (0 dly_tsk(0))! */
        env.async_delay_us = 1000U;
        env.yield_calls = 0U;
        env.sleep_calls = 0U;
        Z8Xm6DiagResult drep;
        memset(&drep, 0, sizeof(drep));
        z8_xm6_run_diag(&rt->xm6, NULL, 0U, &drep);
        assert(drep.ran_mask == 0xFU && drep.passed_mask == 0xFU);
        assert(env.yield_calls == 0U && env.sleep_calls == 0U);
        env.async_delay_us = 0U;

        free(arm_y); free(arm_c); filmsim_host_free(arm_ws);
    }

    /* (n2) LBUF Tee pre-submit civac skip on clean slot + re-dirty on every CPU write path */
    {
        reset_host_dram_bump(&rt->xm6, 0U);
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
        assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
        rt->live_ws_ready = 1U;
        memcpy(rt->zf_maps_box.storage, zf_maps, sizeof(*zf_maps));
        rt->zf_maps_loaded = 1U;
        rt->zf_epoch = 1U;
        rt->wy_gtile_buf = (int8_t *)filmsim_host_alloc(FS_ARENA_GTILE_SIZE);
        rt->wy_gtile_ready = 0U;
        mock_env_bind_host_win(&env, 0x29U, rt->wy_gtile_buf, FS_ARENA_GTILE_SIZE, 0x42000000U);

        Z8FilmSimConfig lcfg;
        z8_filmsim_cfg_default(&lcfg);
        lcfg.film_style      = Z8_STYLE_NIKON_ZF;
        lcfg.zf_intensity    = 4U;
        lcfg.zf_size         = 2U;
        lcfg.zf_blur_mode    = Z8_ZF_BLUR_SHARP;
        lcfg.hdf_level       = Z8_HDF_STRONG;
        lcfg.live_link       = Z8_LIVE_LINK_ON;
        lcfg.wysiwyg_preview = Z8_WYSIWYG_ON;
        lcfg.xm6_mode        = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&lcfg, 1U);
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);
        filmsim_reset_live_tb(rt);
        assert(filmsim_live_bake_locked(rt, &lcfg) == 1);
        assert(atomic_load(&rt->lv_lbuf_tee_clean_mask) == 0U);

        uint32_t bank_off = 14U * 1024U * 1024U;
        uint32_t w = 1280U, h = 852U;
        uint32_t y_b = w * h, c_b = w * (h >> 1);
        uint32_t uv_off = (y_b + 63U) & ~63U;
        uint8_t *bank_y = g_host_dram + bank_off;
        uint8_t *bank_c = bank_y + uv_off;
        uintptr_t bank_y_dma = (uintptr_t)(HOST_DRAM_DMA_BASE + bank_off);
        uintptr_t bank_c_dma = (uintptr_t)(HOST_DRAM_DMA_BASE + bank_off + uv_off);
        fill_scene_nv(bank_y, bank_c, w, h, w, w, 1, 172U);

        env.behavior = MOCK_DSP_RUN_REAL;
        env.async_delay_ticks = 0U;
        env.async_delay_yields = 0U;

        /* Helper macro to run one XM6 Tee frame + CPU0 read-only acquire on chosen slot */
        const uint8_t *ay = NULL, *auv = NULL;
        unsigned aw = 0U, ah = 0U;
        uint64_t agen = 0U;
        FsLayer0LivePush push;
        Z8Xm6AsyncPreviewToken tok;

        /* 2a. First 2 EVF frames warm up slots 0 & 1: BOTH run pre-submit civac on tee_y/c! */
        int first_slot = -1;
        for (int f = 0; f < 2; ++f) {
            g_plat_clock_us += 33370ULL;
            assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
            if (f == 0) first_slot = push.slot;
            memset(&tok, 0, sizeof(tok));
            tok.fused_magic = V71R7_XM6_FUSED_REQ_MAGIC;
            tok.req_flags   = (uint8_t)(V71R7_XM6_FUSED_REQ_GRAIN |
                                        V71R7_XM6_FUSED_REQ_TEE_LBUF |
                                        V71R7_XM6_FUSED_REQ_SKIP_IVAC);
            tok.live_slot   = (int8_t)push.slot;
            env.dcache_log_count = 0U;
            env.submit_calls = 0U;
            assert(filmsim_wysiwyg_begin_hdf_nv12(rt, bank_y, bank_c, bank_y_dma, bank_c_dma,
                                                  w, h, w, w, Z8_HDF_STRONG, Z8_XM6_MODE_AUTO,
                                                  &tok, (uint32_t)sizeof(tok)) == 0);
            /* Cold slot -> pre-submit civac RAN on tee_y/c; commit marks slot clean! */
            assert((tok.req_flags & V71R7_XM6_FUSED_REQ_TEE_CLEAN) == 0U);
            assert(sum_dcache_range(&env, 0U, push.dst_y, y_b) >= y_b);
            assert(sum_dcache_range(&env, 0U, push.dst_uv, c_b) >= c_b);
            assert(filmsim_wysiwyg_finish_hdf_nv12(rt, &tok, (uint32_t)sizeof(tok)) == 0);
            assert(sum_dcache_range(&env, 1U, push.dst_y, y_b) >= y_b);
            assert(sum_dcache_range(&env, 1U, push.dst_uv, c_b) >= c_b);
            int cslot = push.slot;
            filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
            assert((atomic_load(&rt->lv_lbuf_tee_clean_mask) & (1U << (unsigned)cslot)) != 0U);
            assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
            filmsim_runtime_live_release();
        }

        /* 2b. 3rd frame reuses first_slot (which became FREE when slot 1 promoted to CPU0_FRONT):
         *     MUST set REQ_TEE_CLEAN and run ZERO pre-submit civac on tee_y/c, while STILL
         *     running pre-submit civac on bank_y/c AND post-DMA dc ivac on tee_y/c! */
        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        assert(push.slot == first_slot);
        memset(&tok, 0, sizeof(tok));
        tok.fused_magic = V71R7_XM6_FUSED_REQ_MAGIC;
        tok.req_flags   = (uint8_t)(V71R7_XM6_FUSED_REQ_GRAIN |
                                    V71R7_XM6_FUSED_REQ_TEE_LBUF |
                                    V71R7_XM6_FUSED_REQ_SKIP_IVAC);
        tok.live_slot   = (int8_t)push.slot;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        assert(filmsim_wysiwyg_begin_hdf_nv12(rt, bank_y, bank_c, bank_y_dma, bank_c_dma,
                                              w, h, w, w, Z8_HDF_STRONG, Z8_XM6_MODE_AUTO,
                                              &tok, (uint32_t)sizeof(tok)) == 0);
        assert((tok.req_flags & V71R7_XM6_FUSED_REQ_TEE_CLEAN) != 0U);
        assert(sum_dcache_range(&env, 0U, bank_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 0U, bank_c, c_b) >= c_b);
        assert(sum_dcache_range(&env, 0U, push.dst_y, y_b) == 0U);  /* 0 B pre-submit tee civac! */
        assert(sum_dcache_range(&env, 0U, push.dst_uv, c_b) == 0U); /* 0 B pre-submit tee civac! */
        assert(filmsim_wysiwyg_finish_hdf_nv12(rt, &tok, (uint32_t)sizeof(tok)) == 0);
        assert(sum_dcache_range(&env, 1U, push.dst_y, y_b) >= y_b);  /* Post-DMA ivac STILL runs! */
        assert(sum_dcache_range(&env, 1U, push.dst_uv, c_b) >= c_b); /* Post-DMA ivac STILL runs! */
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        filmsim_runtime_live_release();

        /* 2c. CPU write via filmsim_runtime_live_copy_nv12_smp + commit (both ok=1 and ok=0)
         *     re-dirties slot -> next XM6 Tee runs civac again! */
        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        int cpu_slot = push.slot;
        assert((atomic_load(&rt->lv_lbuf_tee_clean_mask) & (1U << (unsigned)cpu_slot)) != 0U);
        filmsim_runtime_live_copy_nv12_smp(push.dst_y, push.dst_uv, bank_y, bank_c, w, h, w, w);
        /* Commit ok=1 without XM6 Tee -> clears clean bit (re-dirties slot)! */
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        assert((atomic_load(&rt->lv_lbuf_tee_clean_mask) & (1U << (unsigned)cpu_slot)) == 0U);
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        filmsim_runtime_live_release();

        /* Cycle one clean frame on another slot so cpu_slot rotates back to FREE, then verify
         * next XM6 Tee on cpu_slot MUST run pre-submit civac again! */
        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        assert(push.slot != cpu_slot);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        filmsim_runtime_live_release();

        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        assert(push.slot == cpu_slot);
        memset(&tok, 0, sizeof(tok));
        tok.fused_magic = V71R7_XM6_FUSED_REQ_MAGIC;
        tok.req_flags   = (uint8_t)(V71R7_XM6_FUSED_REQ_GRAIN |
                                    V71R7_XM6_FUSED_REQ_TEE_LBUF |
                                    V71R7_XM6_FUSED_REQ_SKIP_IVAC);
        tok.live_slot   = (int8_t)push.slot;
        env.dcache_log_count = 0U;
        env.submit_calls = 0U;
        assert(filmsim_wysiwyg_begin_hdf_nv12(rt, bank_y, bank_c, bank_y_dma, bank_c_dma,
                                              w, h, w, w, Z8_HDF_STRONG, Z8_XM6_MODE_AUTO,
                                              &tok, (uint32_t)sizeof(tok)) == 0);
        assert((tok.req_flags & V71R7_XM6_FUSED_REQ_TEE_CLEAN) == 0U);
        assert(sum_dcache_range(&env, 0U, push.dst_y, y_b) >= y_b);
        assert(sum_dcache_range(&env, 0U, push.dst_uv, c_b) >= c_b);
        assert(filmsim_wysiwyg_finish_hdf_nv12(rt, &tok, (uint32_t)sizeof(tok)) == 0);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        filmsim_runtime_live_release();

        /* 2d. CPU write via filmsim_wysiwyg_apply_grain_and_tee_nv12 (abort ok=0)
         *     and filmsim_runtime_live_begin_submit_nv12 BOTH re-dirty their target slot! */
        uint32_t lw = 1024U, lh = 682U;
        uint32_t ly_b = lw * lh, luv_off = (ly_b + 63U) & ~63U;
        atomic_store_explicit(&rt->lv_lbuf_tee_clean_mask, 7U, memory_order_release);
        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(lw, lh, 0U, Z8_HDF_STRONG, &push) == 1);
        int g_slot = push.slot;
        assert((atomic_load(&rt->lv_lbuf_tee_clean_mask) & (1U << (unsigned)g_slot)) != 0U);
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, bank_y, bank_y + luv_off, lw, lh, lw, lw,
                                                        push.dst_y, push.dst_uv) == 0);
        filmsim_runtime_live_commit_layer0_push(&push, lw, lh, g_plat_clock_us, 0U, Z8_HDF_STRONG, 0);
        assert((atomic_load(&rt->lv_lbuf_tee_clean_mask) & (1U << (unsigned)g_slot)) == 0U);

        /* Mark all 3 clean, then verify begin_submit_nv12 clears clean mask & pool_resume clears all */
        atomic_store_explicit(&rt->lv_lbuf_tee_clean_mask, 7U, memory_order_release);
        uint8_t *sub_y = NULL, *sub_uv = NULL;
        unsigned ys = 0U, uvs = 0U;
        int sub_sl = filmsim_runtime_live_begin_submit_nv12(lw, lh, &sub_y, &sub_uv, &ys, &uvs);
        assert(sub_sl >= 0 && sub_sl < 3);
        assert((atomic_load(&rt->lv_lbuf_tee_clean_mask) & (1U << (unsigned)sub_sl)) == 0U);
        filmsim_runtime_live_commit_submit_nv12(sub_sl, lw, lh, g_plat_clock_us, 0);

        atomic_store_explicit(&rt->lv_lbuf_tee_clean_mask, 7U, memory_order_release);
        filmsim_runtime_pool_resume();
        assert(atomic_load(&rt->lv_lbuf_tee_clean_mask) == 0U);

        /* (n3) Exact 29.97 Hz L0->Live push cadence lock */
        /* 3a. 60 Hz EVF (16,683 us) across ALL 6 CPU0 consumer phase offsets (0..33 ms):
         *     MUST yield EXACT 30 pushes & 30 skips over 60 EVF ticks, with EVERY inter-push
         *     spacing == 33.366 ms (ZERO 16.7 ms double-pushes, ZERO 50.0 ms beats)! */
        static const uint64_t k_phases[6] = { 0ULL, 5000ULL, 10000ULL, 16683ULL, 25000ULL, 33000ULL };
        for (unsigned p = 0U; p < 6U; ++p) {
            filmsim_reset_live_tb(rt);
            uint64_t t_evf = 20000000ULL + p * 10000000ULL;
            uint64_t next_cfr = t_evf + k_phases[p];
            uint64_t prev_push = 0ULL;
            uint32_t ok_cnt = 0U, skip_cnt = 0U;
            for (uint32_t i = 0U; i < 60U; ++i) {
                g_plat_clock_us = t_evf;
                if (t_evf >= next_cfr) {
                    if (filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1) {
                        filmsim_runtime_live_release();
                    }
                    next_cfr += 33367ULL;
                }
                g_plat_clock_us = t_evf;
                if (filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push)) {
                    if (prev_push != 0ULL) {
                        uint64_t gap = t_evf - prev_push;
                        assert(gap == 33366ULL); /* Exact 2 * 16,683 us = 29.970 Hz lock! */
                    }
                    prev_push = t_evf;
                    ++ok_cnt;
                    filmsim_runtime_live_commit_layer0_push(&push, w, h, t_evf, 0U, Z8_HDF_STRONG, 1);
                } else {
                    ++skip_cnt;
                }
                t_evf += 16683ULL;
            }
            assert(ok_cnt == 30U && skip_cnt == 30U);
        }

        /* 3b. 30 Hz LCD (33,367 us): 30/30 pushes (100% pass-through even with has_ready == 1) */
        filmsim_reset_live_tb(rt);
        uint64_t t_lcd = 90000000ULL;
        for (uint32_t i = 0U; i < 30U; ++i) {
            g_plat_clock_us = t_lcd;
            assert(filmsim_runtime_live_begin_layer0_push(lw, lh, 0U, Z8_HDF_STRONG, &push) == 1);
            filmsim_runtime_live_commit_layer0_push(&push, lw, lh, t_lcd, 0U, Z8_HDF_STRONG, 1);
            t_lcd += 33367ULL;
        }

        /* 3c. 15 Hz low-light (66,733 us): 15/15 pushes (100% pass-through) */
        filmsim_reset_live_tb(rt);
        uint64_t t_low = 95000000ULL;
        for (uint32_t i = 0U; i < 15U; ++i) {
            g_plat_clock_us = t_low;
            assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
            filmsim_runtime_live_commit_layer0_push(&push, w, h, t_low, 0U, Z8_HDF_STRONG, 1);
            t_low += 66733ULL;
        }

        /* 3d. Exact threshold boundaries:
         *     has_ready == 0 -> 23.9 ms skips, 24.0 ms pushes
         *     has_ready == 1 -> 29.9 ms skips, 30.0 ms pushes */
        filmsim_reset_live_tb(rt);
        g_plat_clock_us = 100000000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        uint64_t lp0 = atomic_load(&rt->l0_feed_last_push_us);
        assert(filmsim_runtime_live_acquire_nv12(&ay, &auv, &aw, &ah, &agen, NULL) == 1);
        filmsim_runtime_live_release(); /* has_ready == 0 */
        g_plat_clock_us = lp0 + 23900ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 0);
        g_plat_clock_us = lp0 + 24000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        uint64_t lp1 = atomic_load(&rt->l0_feed_last_push_us); /* has_ready == 1 */
        g_plat_clock_us = lp1 + 29900ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 0);
        g_plat_clock_us = lp1 + 30000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 0);

        /* (n4) Live Photo OFF (LIVE_REQUESTED == 0) MUST NEVER report live_independent_active == 1
         *      even when live_ws_ready == 1, arena_blk is allocated, hdf_level == STRONG, and
         *      live_link == ON (prevents false 30 fps EVF throttle & async XM6 overlap disable)! */
        filmsim_reset_live_tb(rt);
        assert(filmsim_live_bake_locked(rt, &lcfg) == 1);
        assert(rt->live_ws_ready == 1U && rt->arena_blk.handle != 0U);
        assert(filmsim_runtime_live_mode() == FILMSIM_LIVE_MODE_FULL_CPU2);

        /* 4a. Live Photo OFF (g_mock_live_status = 0, plus non-requested status bits):
         *     begin_layer0_push returns 0, zeroes l0_feed_last_push_us, AND
         *     filmsim_runtime_live_independent_active() returns 0 (NOT 1)! */
        g_mock_live_status = 0U;
        g_plat_clock_us = 110000000ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 0);
        assert(atomic_load(&rt->l0_feed_last_push_us) == 0U);
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        assert(filmsim_runtime_live_independent_active() == 0);
        g_mock_live_status = LIVE_ERROR | LIVE_WARM;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 0);
        assert(filmsim_runtime_live_independent_active() == 0);

        /* 4b. Live Photo ON (g_mock_live_status = LIVE_REQUESTED):
         *     1 before push -> 0 after push -> 0 immediately when Live Photo is turned OFF! */
        g_mock_live_status = LIVE_REQUESTED;
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        assert(filmsim_runtime_live_independent_active() == 1);
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 1);
        filmsim_runtime_live_commit_layer0_push(&push, w, h, g_plat_clock_us, 0U, Z8_HDF_STRONG, 1);
        assert(filmsim_runtime_live_layer0_feed_active() == 1);
        assert(filmsim_runtime_live_independent_active() == 0);

        g_mock_live_status = 0U;
        assert(filmsim_runtime_live_independent_active() == 0);
        g_plat_clock_us += 33370ULL;
        assert(filmsim_runtime_live_begin_layer0_push(w, h, 0U, Z8_HDF_STRONG, &push) == 0);
        assert(atomic_load(&rt->l0_feed_last_push_us) == 0U);
        assert(filmsim_runtime_live_layer0_feed_active() == 0);
        assert(filmsim_runtime_live_independent_active() == 0);
        g_mock_live_status = LIVE_REQUESTED;

        filmsim_host_free(rt->wy_gtile_buf);
        rt->wy_gtile_buf = NULL;
    }

    atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (n)\n");
}

/* ============================================================================
 * Test Group (o): V71.7-r17 Pool-Suspend Hardening, Tri-State Busy & Reclaim
 * ============================================================================ */
static void test_group_o_v71r17_pool_suspend_and_quarantine(const uint8_t *zf_raw,
                                                            const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (o)] V71.7-r17 pool_suspended XM6 gate/350ms cancel, release_ext_ws 0/1, reap free-before-quar, cancel_pool & tri-state busy...\n");

    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc(sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
    mock_env_bind_host_win(&env, 0x29U, (void *)(uintptr_t)zf_raw, FS_ZF_BUF_BYTES, 0x42000000U);

    uint32_t w = 128U, h = 128U, y_b = w * h;
    reset_host_dram_bump(&rt->xm6, 4U * y_b);
    fill_scene_nv(g_host_dram, g_host_dram + y_b, w, h, w, w, 0, 51U);

    /* (o1) xm6.pool_suspended == 1 blocks ALL new XM6 submits (even when xm6_busy == 0!) */
    assert(z8_xm6_core0_hw_ready(&rt->xm6, Z8_XM6_MODE_AUTO) == 1);
    z8_xm6_set_pool_suspended(&rt->xm6, 1U);
    assert(z8_xm6_core0_hw_ready(&rt->xm6, Z8_XM6_MODE_AUTO) == 0);
    env.submit_calls = 0U;
    env.sleep_calls = 0U;
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                            HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + y_b,
                            HOST_DRAM_DMA_BASE + 2U * y_b, HOST_DRAM_DMA_BASE + 3U * y_b,
                            w, h, w, w, y_b, y_b,
                            Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL) == Z8_XM6_STILL_FALLBACK_CLEAN);
    assert(z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO,
                              HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + 2U * y_b,
                              w, h, w, y_b, 3U, 2U, Z8_ZF_BLUR_SHARP, 0U,
                              1234U, zf_raw, NULL) == Z8_XM6_STILL_FALLBACK_CLEAN);
    assert(env.submit_calls == 0U && env.sleep_calls == 0U);
    z8_xm6_set_pool_suspended(&rt->xm6, 0U);
    assert(z8_xm6_core0_hw_ready(&rt->xm6, Z8_XM6_MODE_AUTO) == 1);

    /* (o2) xm6_wait_finish_locked 350 ms early-cancel on stalled still job when pool_suspended fires */
    env.behavior = MOCK_DSP_TIMEOUT_CANCEL_OK;
    env.sleep_calls = 0U;
    env.cancel_calls = 0U;
    env.suspend_pool_bridge = &rt->xm6;
    env.suspend_pool_after_sleeps = 5U;
    uint32_t dt_cancel = 0U;
    assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                            HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + y_b,
                            HOST_DRAM_DMA_BASE + 2U * y_b, HOST_DRAM_DMA_BASE + 3U * y_b,
                            w, h, w, w, y_b, y_b,
                            Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, &dt_cancel) == Z8_XM6_STILL_FALLBACK_DIRTY);
    assert(env.cancel_calls == 1U);
    assert(env.sleep_calls >= 340U && env.sleep_calls < 600U); /* 350 ms early-cancel << 3000 ms! */
    z8_xm6_set_pool_suspended(&rt->xm6, 0U);
    z8_xm6_reset_breaker(&rt->xm6);
    env.behavior = MOCK_DSP_RUN_REAL;

    /* (o3) z8_xm6_release_ext_ws() returns 0 (released/none) vs 1 (held/in-flight) + 500 ms wait */
    /* After (o2), ext_ws was allocated by still_hdf! */
    assert(rt->xm6.ext_ws_blk.handle != NULL);
    /* Case A: Core 0 xm6_busy stuck -> waits 500 ms, returns 1 (still held!) */
    __atomic_store_n(&rt->xm6.xm6_busy, 1U, __ATOMIC_RELEASE);
    env.sleep_calls = 0U;
    assert(z8_xm6_release_ext_ws(&rt->xm6) == 1);
    assert(env.sleep_calls >= 490U && env.sleep_calls <= 500U);
    assert(rt->xm6.ext_ws_blk.handle != NULL);
    __atomic_store_n(&rt->xm6.xm6_busy, 0U, __ATOMIC_RELEASE);
    /* Case B: req_in_flight == 1 -> UAF guard refuses release, returns 1! */
    __atomic_store_n(&rt->xm6.req_in_flight, 1U, __ATOMIC_RELEASE);
    assert(z8_xm6_release_ext_ws(&rt->xm6) == 1);
    assert(rt->xm6.ext_ws_blk.handle != NULL);
    __atomic_store_n(&rt->xm6.req_in_flight, 0U, __ATOMIC_RELEASE);
    /* Case C: idle -> releases ext_ws cleanly and returns 0! Second call with none held also returns 0. */
    assert(z8_xm6_release_ext_ws(&rt->xm6) == 0);
    assert(rt->xm6.ext_ws_blk.handle == NULL && rt->xm6.ext_ws_dsp_va == 0U);
    assert(z8_xm6_release_ext_ws(&rt->xm6) == 0);

    /* Shared PhotoSim setup for (o4)..(o6) */
    PhotoPlaneSpec sp = {
        .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
        .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
        .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + y_b,
        .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * y_b
    };
    Z8FilmSimConfig cfg;
    z8_filmsim_cfg_default(&cfg);
    cfg.film_style = Z8_STYLE_NIKON_ZF; cfg.zf_intensity = 3U; cfg.zf_size = 2U;
    cfg.zf_blur_mode = Z8_ZF_BLUR_SHARP; cfg.hdf_level = Z8_HDF_MEDIUM;
    cfg.xm6_mode = Z8_XM6_MODE_ARM_ONLY;
    z8_filmsim_cfg_finalize(&cfg, 1U);

    PhotoSim psim;
    memset(&psim, 0, sizeof(psim));
    psim.xm6 = &rt->xm6; psim.zf_maps = zf_maps; psim.zf_raw_buf = zf_raw;
    psim_build_shot(&psim, &sp, 1U);

    struct z8_nfsp_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.read = psim_read; ops.allocate = psim_alloc; ops.release = psim_release;
    ops.map_source = psim_map_source; ops.clean = psim_clean;
    ops.pool_valid = psim_pool_valid; ops.yield = psim_yield; ops.time_us = psim_time_us;
    ops.acquire_assets = psim_acquire_assets; ops.release_assets = psim_release_assets;
    ops.context = &psim;

    uint8_t orig_params[0x50], local_params[0x50], local_desc[Z8_PHOTO_DESCRIPTOR_BYTES];
    memset(orig_params, 0, sizeof(orig_params));
    uint64_t main_desc_addr = PHOTO_MEM_BASE + 0x3030U;
    for (unsigned b = 0U; b < 8U; ++b) {
        orig_params[8U + b] = (uint8_t)((main_desc_addr >> (b * 8U)) & 0xFFU);
    }

    /* (o4) reap() MUST free Class 0x24 blocks BEFORE transitioning to Z8_NFSP_QUARANTINE on 3-strike error! */
    {
        struct z8_native_filmsim_photo ph3;
        z8_nfsp_init(&ph3, &ops);
        psim.alloc_calls = 0U; psim.release_calls = 0U;
        for (uint32_t strike = 1U; strike <= Z8_NFSP_QUARANTINE_THRESHOLD; ++strike) {
            reset_host_dram_bump(&rt->xm6, 2U * y_b);
            assert(z8_nfsp_begin(&ph3, psim.ctx_addr, &cfg, 100U + strike) == 1);
            z8_nfsp_wait_return(&ph3, psim.outer_addr, 0x80000U, 1U);
            z8_nfsp_wait_return(&ph3, psim.outer_addr, 0x40000U, 1U);
            z8_nfsp_wait_return(&ph3, psim.outer_addr, 0x200000U, 1U);
            z8_nfsp_wait_return(&ph3, psim.outer_addr, 0x40U, 1U);
            z8_nfsp_thumbnail_return(&ph3, psim.outer_addr, 1U);
            uint64_t g = z8_nfsp_context_generation(&ph3, psim.ctx_addr);
            assert(z8_nfsp_prepare_generation(&ph3, psim.ctx_addr, g, 100000U, 5000000U) == 1);
            z8_nfsp_worker(&ph3);
            assert(ph3.phase == Z8_NFSP_READY && ph3.block_count > 0U);
            assert(z8_nfsp_class24_busy(&ph3) == 1);
            assert(z8_nfsp_engine_begin(&ph3, psim.outer_addr, orig_params, local_params, local_desc) == 1);
            z8_nfsp_engine_end(&ph3, 0U); /* Engine error -> increments poisoned */
            z8_nfsp_retire(&ph3, psim.outer_addr);
        }
        assert(ph3.phase == Z8_NFSP_QUARANTINE);
        assert(ph3.block_count == 0U); /* 0 B Class 0x24 leaked! */
        assert(psim.release_calls == psim.alloc_calls && psim.alloc_calls > 0U);
        assert(z8_nfsp_class24_busy(&ph3) == 0); /* Quarantined with 0 blocks == drained (0)! */
    }

    /* (o5) z8_nfsp_cancel_pool() reclaims committed READY slot when !active_engines,
     *      blocks new engine_begin_ex on committed slot, and soft cancel never downgrades 2 -> 1! */
    {
        struct z8_native_filmsim_photo phc;
        z8_nfsp_init(&phc, &ops);
        psim.alloc_calls = 0U; psim.release_calls = 0U;
        reset_host_dram_bump(&rt->xm6, 2U * y_b);
        assert(z8_nfsp_begin(&phc, psim.ctx_addr, &cfg, 200U) == 1);
        z8_nfsp_wait_return(&phc, psim.outer_addr, 0x80000U, 1U);
        z8_nfsp_wait_return(&phc, psim.outer_addr, 0x40000U, 1U);
        z8_nfsp_wait_return(&phc, psim.outer_addr, 0x200000U, 1U);
        z8_nfsp_wait_return(&phc, psim.outer_addr, 0x40U, 1U);
        z8_nfsp_thumbnail_return(&phc, psim.outer_addr, 1U);
        uint64_t g = z8_nfsp_context_generation(&phc, psim.ctx_addr);
        assert(z8_nfsp_prepare_generation(&phc, psim.ctx_addr, g, 100000U, 5000000U) == 1);
        z8_nfsp_worker(&phc);
        assert(phc.phase == Z8_NFSP_READY && phc.block_count > 0U);

        /* Commit Job 1 and finish it (committed=1, active_engines=0) */
        assert(z8_nfsp_engine_begin(&phc, psim.outer_addr, orig_params, local_params, local_desc) == 1);
        assert(phc.committed == 1U && phc.active_engines == 1U);
        z8_nfsp_engine_end(&phc, 1U);
        assert(phc.active_engines == 0U && phc.phase == Z8_NFSP_READY);

        /* Soft cancel (1u) MUST NOT reclaim committed READY slot or block Job 2 */
        z8_nfsp_cancel(&phc);
        assert(phc.cancel == 1U);
        z8_nfsp_reclaim_cancelled(&phc, 0);
        assert(phc.phase == Z8_NFSP_READY && phc.block_count > 0U);
        assert(z8_nfsp_engine_begin(&phc, psim.outer_addr, orig_params, local_params, local_desc) == 1);
        z8_nfsp_engine_end(&phc, 1U);

        /* Hard pool cancel (2u): soft cancel MUST NOT downgrade 2 -> 1; engine_begin refused;
         * reclaim_cancelled immediately frees all blocks even when committed == 1! */
        z8_nfsp_cancel_pool(&phc);
        assert(phc.cancel == 2U);
        z8_nfsp_cancel(&phc);
        assert(phc.cancel == 2U);
        assert(z8_nfsp_engine_begin(&phc, psim.outer_addr, orig_params, local_params, local_desc) == 0);
        z8_nfsp_reclaim_cancelled(&phc, 0);
        assert(phc.phase == Z8_NFSP_BYPASS);
        assert(phc.block_count == 0U);
        assert(psim.release_calls == psim.alloc_calls);
        assert(z8_nfsp_class24_busy(&phc) == 0);
    }

    /* (o6) Tri-state z8_nfsp_class24_busy (0/1/2), quarantined block reclaim & pool_suspend bitmask */
    {
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        z8_nfsp_init(&rt->photo, &ops);
        z8_nfsp_init(&rt->photo_slot1, &ops);
        psim.alloc_calls = 0U; psim.release_calls = 0U;

        /* Drive rt->photo into hung-DMA Z8_NFSP_QUARANTINE with pinned Class 0x24 blocks */
        reset_host_dram_bump(&rt->xm6, 2U * y_b);
        cfg.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg, 2U);
        env.behavior = MOCK_DSP_RUN_REAL;
        env.use_slot39_override = 1;
        env.slot39_override = MOCK_DSP_TIMEOUT_STUCK;

        assert(z8_nfsp_begin(&rt->photo, psim.ctx_addr, &cfg, 300U) == 1);
        z8_nfsp_wait_return(&rt->photo, psim.outer_addr, 0x80000U, 1U);
        z8_nfsp_wait_return(&rt->photo, psim.outer_addr, 0x40000U, 1U);
        z8_nfsp_wait_return(&rt->photo, psim.outer_addr, 0x200000U, 1U);
        z8_nfsp_wait_return(&rt->photo, psim.outer_addr, 0x40U, 1U);
        z8_nfsp_thumbnail_return(&rt->photo, psim.outer_addr, 1U);
        uint64_t g = z8_nfsp_context_generation(&rt->photo, psim.ctx_addr);
        assert(z8_nfsp_prepare_generation(&rt->photo, psim.ctx_addr, g, 100000U, 5000000U) == 1);
        const Z8Xm6BridgeOps *saved_ops_o6 = rt->xm6.ops;
        Z8Xm6BridgeOps unfused_ops_o6 = *saved_ops_o6;
        unfused_ops_o6.still_hdf_fused = NULL;
        rt->xm6.ops = &unfused_ops_o6;
        z8_nfsp_worker(&rt->photo);
        rt->xm6.ops = saved_ops_o6;

        assert(rt->photo.phase == Z8_NFSP_QUARANTINE);
        assert(rt->photo.block_count > 0U);
        assert(z8_nfsp_class24_busy(&rt->photo) == 2); /* Tri-state 2: quarantined with pinned blocks */

        /* While XM6 DMA is STILL hung (still_hung_dma == 1, req_in_flight == 1):
         * pool_suspend MUST NOT free quarantined blocks and MUST report bit 1 (0x02) + bit 3 (0x08 ext_ws)! */
        uint64_t t_before = g_plat_clock_us;
        uint32_t mask_hung = filmsim_runtime_pool_suspend();
        uint64_t elapsed_us = g_plat_clock_us - t_before;
        assert((mask_hung & 0x02U) != 0U); /* bit 1: photo quarantined with blocks */
        assert((mask_hung & 0x08U) != 0U); /* bit 3: xm6 ext_ws still held due to req_in_flight */
        assert((mask_hung & 0x01U) == 0U); /* NOT actively draining */
        assert(elapsed_us < UINT64_C(1200000)); /* Early break at ~500 ms instead of full 2500 ms! */
        assert(rt->photo.block_count > 0U && psim.release_calls == 0U);

        /* Retire stuck XM6 callback & clear breaker -> now can_free_quar == 1!
         * Next filmsim_runtime_pool_suspend() reclaims quarantined blocks + ext_ws -> returns 0x00! */
        assert(env.pending_req != NULL);
        env.pending_req->dsp_status = Z8_XM6_DSP_ERR_ABORT;
        env.pending_req->callback(UINT32_C(0x42180003), env.pending_req);
        env.pending_req = NULL;
        env.use_slot39_override = 0;
        z8_xm6_reset_breaker(&rt->xm6);
        filmsim_runtime_pool_resume();

        uint32_t mask_clean = filmsim_runtime_pool_suspend();
        assert(mask_clean == 0U);
        assert(rt->photo.phase == Z8_NFSP_QUARANTINE);
        assert(rt->photo.block_count == 0U);
        assert(psim.release_calls == psim.alloc_calls);
        assert(z8_nfsp_class24_busy(&rt->photo) == 0);
        filmsim_runtime_pool_resume();
        atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
    }

    (void)z8_xm6_release_ext_ws(&rt->xm6);
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (o)\n");
}

/* ============================================================================
 * Test Group (p): V71.7-r19 Interleaved Row-Strips, Single-Pass Fused HDF+Grain,
 *                 zf_maps_mirror IOMMU-OOB Immunity, Source-OOB Retry & 512M Cap
 * ============================================================================ */

typedef struct {
    struct z8_xm6_bridge *b;
    uint8_t              *lv_y;
    uint8_t              *lv_c;
    uint64_t              lv_y_dma;
    uint64_t              lv_c_dma;
    uint8_t              *lv_arm_y;
    uint8_t              *lv_arm_c;
    uint8_t              *arm_ws;
    uint32_t              lv_ok_count;
} P2InterleaveCtx;

static void p2_on_still_yield(void *user_ctx)
{
    P2InterleaveCtx *ic = (P2InterleaveCtx *)user_ctx;
    uint32_t lw = 1024U, lh = 682U;
    uint32_t ly_b = lw * lh, lc_b = lw * (lh >> 1);
    fill_scene_nv(ic->lv_y, ic->lv_c, lw, lh, lw, lw, 1, 200U + ic->lv_ok_count);
    memcpy(ic->lv_arm_y, ic->lv_y, ly_b);
    memcpy(ic->lv_arm_c, ic->lv_c, lc_b);

    int rc = z8_xm6_live_hdf_nv12(ic->b, Z8_XM6_MODE_AUTO,
                                  ic->lv_y, ic->lv_c, ic->lv_y_dma, ic->lv_c_dma,
                                  lw, lh, lw, lw, Z8_HDF_STRONG);
    assert(rc == Z8_XM6_LIVE_OK);
    assert(z8_hdf_live_nv12_1024(ic->lv_arm_y, lw, ic->lv_arm_c, lw, lh,
                                 Z8_HDF_STRONG, 0U, NULL, NULL,
                                 ic->arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == 0);
    assert(memcmp(ic->lv_y, ic->lv_arm_y, ly_b) == 0);
    assert(memcmp(ic->lv_c, ic->lv_arm_c, lc_b) == 0);
    ++ic->lv_ok_count;
}

static void test_group_p_v71r19_interleave_fused_mirror(const uint8_t *zf_raw,
                                                        const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (p)] V71.7-r19 Fused HDF+Grain, Multi-Strip Interleaving, zf_maps_mirror OOB, Source-OOB Retry & 512M Cap...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt =
        (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
    rt->magic = FILMSIM_RUNTIME_MAGIC;
    rt->size  = (uint32_t)sizeof(*rt);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
    /* Deliberately DO NOT bind zf_raw into window 0x29 to prove zf_maps_mirror works everywhere! */

    uint8_t *arm_ws = (uint8_t *)filmsim_host_alloc(Z8_FILMSIM_WORKSPACE_BYTES);

    /* (p1) Single-pass z8_xm6_still_hdf_fused: 0-diff vs separate still_hdf + still_grain */
    {
        struct { uint32_t w, h, fmt; uint8_t hdf, inten, size, blur, red; } cases[] = {
            { 256U, 192U, Z8_XM6_FMT_NV16, Z8_HDF_WEAK,   1U, 1U, Z8_ZF_BLUR_EXACT, 0U },
            { 256U, 192U, Z8_XM6_FMT_NV16, Z8_HDF_MEDIUM, 6U, 1U, Z8_ZF_BLUR_SHARP, 0U }, /* map1! */
            { 256U, 192U, Z8_XM6_FMT_NV16, Z8_HDF_STRONG, 5U, 3U, Z8_ZF_BLUR_EXACT, 1U }, /* reduced_res blur 3 */
            { 256U, 192U, Z8_XM6_FMT_NV12, Z8_HDF_MEDIUM, 4U, 1U, Z8_ZF_BLUR_SHARP, 0U }, /* NV12 fused! */
            { 256U, 192U, Z8_XM6_FMT_NV12, Z8_HDF_STRONG, 6U, 2U, Z8_ZF_BLUR_EXACT, 1U }, /* NV12 reduced */
        };
        for (size_t ci = 0U; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
            uint32_t w = cases[ci].w, h = cases[ci].h;
            int is_nv12 = (cases[ci].fmt == Z8_XM6_FMT_NV12) ? 1 : 0;
            uint32_t yb = w * h;
            uint32_t cb = is_nv12 ? (w * (h >> 1)) : (w * h);
            uint32_t fspan = (yb + cb + 511U) & ~511U;
            reset_host_dram_bump(&rt->xm6, 3U * fspan);

            uint8_t *src_y = g_host_dram;
            uint8_t *src_c = src_y + yb;
            uint8_t *f_y   = g_host_dram + fspan;
            uint8_t *f_c   = f_y + yb;
            uint8_t *s_y   = g_host_dram + 2U * fspan;
            uint8_t *s_c   = s_y + yb;
            fill_scene_nv(src_y, src_c, w, h, w, w, is_nv12, (uint32_t)(10U + ci));
            memset(f_y, 0xA5, yb + cb);
            memset(s_y, 0x5A, yb + cb);

            uint64_t sy = HOST_DRAM_DMA_BASE;
            uint64_t sc = sy + yb;
            uint64_t fy = HOST_DRAM_DMA_BASE + fspan;
            uint64_t fc = fy + yb;
            uint64_t ry = HOST_DRAM_DMA_BASE + 2U * fspan;
            uint64_t rc_dma = ry + yb;
            uint32_t seed = z8_xm6_fold_grain_seed(1000ULL + ci);

            env.slot41_calls = 0U;
            env.slot39_calls = 0U;
            uint32_t dt_fused = 0U;
            assert(z8_xm6_still_hdf_fused(&rt->xm6, Z8_XM6_MODE_AUTO,
                                          sy, sc, fy, fc, w, h, w, w, yb, cb,
                                          cases[ci].hdf, cases[ci].fmt,
                                          cases[ci].inten, cases[ci].size,
                                          cases[ci].blur, cases[ci].red,
                                          seed, zf_raw, &dt_fused) == Z8_XM6_STILL_OK);
            assert(env.slot41_calls == 1U && env.slot39_calls == 0U);
            assert(rt->xm6.last_err == Z8_XM6_ERR_OK && rt->xm6.fallback_cnt == 0U);

            /* Reference: separate still_hdf + still_grain */
            assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                                    sy, sc, ry, rc_dma, w, h, w, w, yb, cb,
                                    cases[ci].hdf, cases[ci].fmt, NULL) == Z8_XM6_STILL_OK);
            assert(z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO,
                                      ry, ry, w, h, w, yb,
                                      cases[ci].inten, cases[ci].size,
                                      cases[ci].blur, cases[ci].red,
                                      seed, zf_raw, NULL) == Z8_XM6_STILL_OK);
            assert(memcmp(f_y, s_y, yb) == 0);
            assert(memcmp(f_c, s_c, cb) == 0);
        }

        /* V71.8: Full-res Medium (size=2, blur=5) & Large (size=3, blur=9) fused 0-diff
         * across EXACT & SHARP s8/s16, multi-column width 1280, NV16 & NV12! */
        {
            const struct {
                uint32_t w, h; uint8_t hdf, fmt, inten, size, blur, red;
            } ml_cases[] = {
                { 1280U, 96U, Z8_HDF_STRONG, Z8_XM6_FMT_NV16, 6U, 2U, Z8_ZF_BLUR_SHARP, 0U }, /* blur=5 s16 multi-col */
                { 1280U, 96U, Z8_HDF_STRONG, Z8_XM6_FMT_NV16, 6U, 3U, Z8_ZF_BLUR_SHARP, 0U }, /* blur=9 s16 multi-col */
                { 1280U, 96U, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, 3U, 2U, Z8_ZF_BLUR_EXACT, 0U }, /* blur=5 exact */
                { 1280U, 96U, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV12, 3U, 3U, Z8_ZF_BLUR_EXACT, 0U }, /* blur=9 exact NV12 */
                { 1280U, 96U, Z8_HDF_STRONG, Z8_XM6_FMT_NV16, 2U, 3U, Z8_ZF_BLUR_SHARP, 0U }, /* blur=9 sharp s8 */
            };
            volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
            uint32_t prev_ml = fpt->fused_med_large_ok;
            for (size_t ci = 0U; ci < sizeof(ml_cases) / sizeof(ml_cases[0]); ++ci) {
                uint32_t mw = ml_cases[ci].w, mh = ml_cases[ci].h;
                uint32_t myb = mw * mh;
                uint32_t mcb = (ml_cases[ci].fmt == Z8_XM6_FMT_NV12) ? (mw * (mh >> 1)) : myb;
                uint32_t mspan = ((myb + mcb) + 63U) & ~63U;
                reset_host_dram_bump(&rt->xm6, 3U * mspan + 4096U);
                uint8_t *msy = g_host_dram, *msc = g_host_dram + myb;
                uint8_t *mfy = g_host_dram + mspan, *mfc = mfy + myb;
                uint8_t *mry = g_host_dram + 2U * mspan, *mrc = mry + myb;
                fill_scene_nv(msy, msc, mw, mh, mw, mw, ml_cases[ci].fmt == Z8_XM6_FMT_NV12, 200U + (uint32_t)ci);
                memset(mfy, 0xAA, myb + mcb);
                memset(mry, 0x55, myb + mcb);
                uint64_t msy_d = HOST_DRAM_DMA_BASE, msc_d = msy_d + myb;
                uint64_t mfy_d = HOST_DRAM_DMA_BASE + mspan, mfc_d = mfy_d + myb;
                uint64_t mry_d = HOST_DRAM_DMA_BASE + 2U * mspan, mrc_d = mry_d + myb;
                uint32_t mseed = z8_xm6_fold_grain_seed(5000ULL + ci);

                env.slot41_calls = 0U; env.slot39_calls = 0U; rt->xm6.fallback_cnt = 0U;
                assert(z8_xm6_still_hdf_fused(&rt->xm6, Z8_XM6_MODE_AUTO,
                                              msy_d, msc_d, mfy_d, mfc_d,
                                              mw, mh, mw, mw, myb, mcb,
                                              ml_cases[ci].hdf, ml_cases[ci].fmt,
                                              ml_cases[ci].inten, ml_cases[ci].size,
                                              ml_cases[ci].blur, ml_cases[ci].red,
                                              mseed, zf_raw, NULL) == Z8_XM6_STILL_OK);
                assert(env.slot41_calls == 1U && env.slot39_calls == 0U && rt->xm6.fallback_cnt == 0U);
                assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                                        msy_d, msc_d, mry_d, mrc_d,
                                        mw, mh, mw, mw, myb, mcb,
                                        ml_cases[ci].hdf, ml_cases[ci].fmt, NULL) == Z8_XM6_STILL_OK);
                assert(z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO,
                                          mry_d, mry_d, mw, mh, mw, myb,
                                          ml_cases[ci].inten, ml_cases[ci].size,
                                          ml_cases[ci].blur, ml_cases[ci].red,
                                          mseed, zf_raw, NULL) == Z8_XM6_STILL_OK);
                assert(memcmp(mfy, mry, myb) == 0);
                assert(memcmp(mfc, mrc, mcb) == 0);
            }
            assert(fpt->fused_med_large_ok == prev_ml + 5U);
        }

        /* 10-bit HIF10 with blur != 0 -> CLEAN fallback with 0 submits & 0 breaker */
        env.submit_calls = 0U;
        assert(z8_xm6_still_hdf_fused(&rt->xm6, Z8_XM6_MODE_AUTO,
                                      HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + 65536U,
                                      HOST_DRAM_DMA_BASE + 131072U, HOST_DRAM_DMA_BASE + 196608U,
                                      256U, 192U, 384U, 384U, 73728U, 36864U,
                                      Z8_HDF_MEDIUM, Z8_XM6_FMT_HIF10_420,
                                      3U, 2U, Z8_ZF_BLUR_SHARP, 0U,
                                      1234U, zf_raw, NULL) == Z8_XM6_STILL_FALLBACK_CLEAN);
        assert(env.submit_calls == 0U && rt->xm6.breaker_tripped == 0U);
    }

    /* (p2) Multi-strip interleaving (> 1.5M px: 4096x640 = 2.62M px -> 3 strips [0..304), [304..608), [608..640))
     *      with mid-Still Layer 0 preview execution proving:
     *        - still_interleave_yields >= 2
     *        - Live ext_ws (+0) does NOT clobber Still still_ext_ws (+512 KiB) or Slot 39 66 KiB halo
     *        - BOTH interleaved Layer 0 preview AND Still outputs are 0-diff vs ARM NEON! */
    {
        uint32_t w = 4096U, h = 640U;
        uint32_t yb = w * h, cb = w * h; /* 2,621,440 B each (2.5 MiB) */
        uint32_t lw = 1024U, lh = 682U;
        uint32_t ly_b = lw * lh, lc_b = lw * (lh >> 1);
        uint32_t live_off = 4U * yb; /* 10.0 MiB */
        uint32_t live_c_off = live_off + ((ly_b + 63U) & ~63U);
        uint32_t bump_start = (live_c_off + lc_b + 511U) & ~511U; /* ~11.0 MiB, leaving ~5 MiB for 1.056 MiB ext_ws */
        reset_host_dram_bump(&rt->xm6, bump_start);

        uint8_t *src_y = g_host_dram;
        uint8_t *src_c = g_host_dram + yb;
        uint8_t *dst_y = g_host_dram + 2U * yb;
        uint8_t *dst_c = g_host_dram + 3U * yb;
        uint8_t *lv_y  = g_host_dram + live_off;
        uint8_t *lv_c  = g_host_dram + live_c_off;

        uint8_t *lv_arm_y = (uint8_t *)malloc(ly_b);
        uint8_t *lv_arm_c = (uint8_t *)malloc(lc_b);
        uint8_t *ref_y    = (uint8_t *)malloc(yb);
        uint8_t *ref_c    = (uint8_t *)malloc(cb);
        assert(lv_arm_y && lv_arm_c && ref_y && ref_c);

        P2InterleaveCtx ictx = {
            .b        = &rt->xm6,
            .lv_y     = lv_y,
            .lv_c     = lv_c,
            .lv_y_dma = HOST_DRAM_DMA_BASE + live_off,
            .lv_c_dma = HOST_DRAM_DMA_BASE + live_c_off,
            .lv_arm_y = lv_arm_y,
            .lv_arm_c = lv_arm_c,
            .arm_ws   = arm_ws,
            .lv_ok_count = 0U
        };

        /* (p2a) Multi-strip Fused HDF+Grain (out-of-place SHARP blur 3) interleaved with Layer 0 preview */
        fill_scene_nv(src_y, src_c, w, h, w, w, 0, 51U);
        memcpy(ref_y, src_y, yb);
        memcpy(ref_c, src_c, cb);
        memset(dst_y, 0xCC, yb);
        memset(dst_c, 0xCC, cb);
        uint32_t seed_a = z8_xm6_fold_grain_seed(202601ULL);

        env.interleave_bridge   = &rt->xm6;
        env.interleave_on_yield = p2_on_still_yield;
        env.interleave_user_ctx = &ictx;
        env.interleave_armed    = 1;
        env.interleave_triggers = 0U;
        env.slot41_calls = 0U;
        env.dcache_oversize_violations = 0U;
        env.dcache_unaligned_violations = 0U;
        rt->xm6.still_interleave_yields = 0U;

        assert(z8_xm6_still_hdf_fused(&rt->xm6, Z8_XM6_MODE_AUTO,
                                      HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + yb,
                                      HOST_DRAM_DMA_BASE + 2U * yb, HOST_DRAM_DMA_BASE + 3U * yb,
                                      w, h, w, w, yb, cb,
                                      Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16,
                                      6U, 1U, Z8_ZF_BLUR_SHARP, 0U,
                                      seed_a, zf_raw, NULL) == Z8_XM6_STILL_OK);
        env.interleave_armed = 0;
        /* Drain any trailing simulated waiter armed on the final strip */
        if (env.interleave_waiter_added) {
            env.interleave_waiter_added = 0;
            __atomic_fetch_sub(&rt->xm6.waiters, 1U, __ATOMIC_RELEASE);
        }
        assert(rt->xm6.waiters == 0U && rt->xm6.still_in_flight == 0U);
        assert(rt->xm6.still_interleave_yields >= 3U); /* S1+S2 yield + 2 inter-strip yields! */
        assert(ictx.lv_ok_count >= 3U && env.interleave_triggers >= 3U);
        assert(env.dcache_oversize_violations == 0U && env.dcache_unaligned_violations == 0U);

        /* Compare multi-strip fused output vs ARM reference (HDF + Grain) */
        z8_fs_stage_plane pl;
        memset(&pl, 0, sizeof(pl));
        pl.y = ref_y; pl.c = ref_c; pl.y_bytes = yb; pl.c_bytes = cb;
        pl.width = w; pl.height = h; pl.y_stride = w; pl.c_stride = w;
        pl.format = Z8_FS_INT_FMT_NV16; pl.is_full_res = 1U;
        assert(z8_fs_stage_hdf_run(Z8_HDF_MEDIUM, 1U, 1U, 0U, &pl,
                                   arm_ws, Z8_FILMSIM_WORKSPACE_BYTES, 0, 0) == Z8_FS_INT_OK);
        assert(z8_fs_stage_grain_run_raw_maps(6U, 1U, Z8_ZF_BLUR_SHARP, 1U,
                                              zf_maps->map0, zf_maps->map1, seed_a,
                                              ref_y, w, w, h,
                                              arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == Z8_FS_INT_OK);
        assert(memcmp(dst_y, ref_y, yb) == 0);
        assert(memcmp(dst_c, ref_c, cb) == 0);

        /* (p2b) Multi-strip Slot 39 FilmGrain IN-PLACE with blur=9 (size=3, r_tot=4) across 3 strips
         *       (ping-pong halo banks 0->1->0) interleaved with Layer 0 preview! */
        fill_scene_nv(dst_y, NULL, w, h, w, w, 0, 52U);
        memcpy(ref_y, dst_y, yb);
        uint32_t seed_b = z8_xm6_fold_grain_seed(202602ULL);
        ictx.lv_ok_count = 0U;
        env.interleave_armed = 1;
        env.slot39_calls = 0U;
        rt->xm6.still_interleave_yields = 0U;

        assert(z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO,
                                  HOST_DRAM_DMA_BASE + 2U * yb, HOST_DRAM_DMA_BASE + 2U * yb,
                                  w, h, w, yb,
                                  6U, 3U, Z8_ZF_BLUR_SHARP, 0U,
                                  seed_b, zf_raw, NULL) == Z8_XM6_STILL_OK);
        env.interleave_armed = 0;
        if (env.interleave_waiter_added) {
            env.interleave_waiter_added = 0;
            __atomic_fetch_sub(&rt->xm6.waiters, 1U, __ATOMIC_RELEASE);
        }
        assert(env.slot39_calls == 3U); /* 3 strips: [0..304), [304..608), [608..640) */
        assert(rt->xm6.still_interleave_yields >= 2U && ictx.lv_ok_count >= 2U);
        assert(z8_fs_stage_grain_run_raw_maps(6U, 3U, Z8_ZF_BLUR_SHARP, 1U,
                                              zf_maps->map0, zf_maps->map1, seed_b,
                                              ref_y, w, w, h,
                                              arm_ws, Z8_FILMSIM_WORKSPACE_BYTES) == Z8_FS_INT_OK);
        assert(memcmp(dst_y, ref_y, yb) == 0);

        env.interleave_bridge   = NULL;
        env.interleave_on_yield = NULL;
        env.interleave_user_ctx = NULL;
        free(lv_arm_y);
        free(lv_arm_c);
        free(ref_y);
        free(ref_c);
    }

    /* (p3) zf_maps_mirror IOMMU-OOB Immunity: zf_oob_buf OUTSIDE all mock IOMMU windows */
    {
        uint8_t *zf_oob = (uint8_t *)malloc(Z8_XM6_ZFG1_FILE_BYTES);
        assert(zf_oob != NULL);
        memcpy(zf_oob, zf_raw, Z8_XM6_ZFG1_FILE_BYTES);
        uint32_t dummy_dsp = 0U;
        assert(z8_xm6_core0_arm_to_dsp32(&rt->xm6, (uint64_t)(uintptr_t)zf_oob,
                                         Z8_XM6_ZFG1_FILE_BYTES, &dummy_dsp) == 0);

        uint32_t w = 256U, h = 192U, yb = w * h, cb = w * h;
        reset_host_dram_bump(&rt->xm6, 4U * yb);
        assert(z8_xm6_dma_slots(&rt->xm6)->zf_mirror_ready == 0U && z8_xm6_dma_slots(&rt->xm6)->zf_mirror_src == NULL);
        fill_scene_nv(g_host_dram, g_host_dram + yb, w, h, w, w, 0, 61U);
        rt->xm6.fallback_cnt = 0U;
        rt->xm6.last_err = Z8_XM6_ERR_OK;

        assert(z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO,
                                  HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + 2U * yb,
                                  w, h, w, yb, 6U, 3U, Z8_ZF_BLUR_EXACT, 0U,
                                  0xCAFE1234U, zf_oob, NULL) == Z8_XM6_STILL_OK);
        assert(rt->xm6.fallback_cnt == 0U && rt->xm6.last_err == Z8_XM6_ERR_OK);
        assert(z8_xm6_dma_slots(&rt->xm6)->zf_mirror_ready == 1U && z8_xm6_dma_slots(&rt->xm6)->zf_mirror_src == zf_oob);

        assert(z8_xm6_still_hdf_fused(&rt->xm6, Z8_XM6_MODE_AUTO,
                                      HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + yb,
                                      HOST_DRAM_DMA_BASE + 2U * yb, HOST_DRAM_DMA_BASE + 3U * yb,
                                      w, h, w, w, yb, cb, Z8_HDF_STRONG, Z8_XM6_FMT_NV16,
                                      5U, 1U, Z8_ZF_BLUR_SHARP, 0U,
                                      0xCAFE5678U, zf_oob, NULL) == Z8_XM6_STILL_OK);
        assert(rt->xm6.fallback_cnt == 0U && rt->xm6.last_err == Z8_XM6_ERR_OK);

        /* DIAG with OOB zf_raw_buf also passes 4/4 with 0 diff! */
        Z8Xm6DiagResult diag;
        z8_xm6_run_diag(&rt->xm6, zf_oob, 1U, &diag);
        assert(diag.ran_mask == Z8_XM6_DIAG_ALL_MASK && diag.passed_mask == Z8_XM6_DIAG_ALL_MASK);
        assert(diag.diff_grain_exact == 0U && diag.diff_grain_sharp == 0U);

        /* Release ext_ws resets zf_mirror_src & zf_mirror_ready */
        assert(z8_xm6_release_ext_ws(&rt->xm6) == 0);
        assert(z8_xm6_dma_slots(&rt->xm6)->zf_mirror_ready == 0U && z8_xm6_dma_slots(&rt->xm6)->zf_mirror_src == NULL);
        free(zf_oob);
    }

    /* (p4) z8_native_filmsim_photo.c End-to-End Fused Call Site + Multi-Plane + Source-OOB Retry */
    {
        uint32_t w = 256U, h = 192U, yb = w * h, cb = w * h;
        uint32_t tw = 128U, th = 96U, tyb = tw * th;

        /* (p4a) Full-frame fused call site (size=1 -> blur 3): 1 Slot 41 call, 0 Slot 39 calls, 0 copy/clean! */
        reset_host_dram_bump(&rt->xm6, 2U * yb);
        fill_scene_nv(g_host_dram, g_host_dram + yb, w, h, w, w, 0, 71U);
        PhotoPlaneSpec sp = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
            .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + yb,
            .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * yb
        };
        Z8FilmSimConfig cfg_x, cfg_a;
        z8_filmsim_cfg_default(&cfg_x);
        cfg_x.film_style = Z8_STYLE_NIKON_ZF; cfg_x.zf_intensity = 5U; cfg_x.zf_size = 1U;
        cfg_x.zf_blur_mode = Z8_ZF_BLUR_SHARP; cfg_x.hdf_level = Z8_HDF_MEDIUM;
        cfg_x.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg_x, 1U);
        cfg_a = cfg_x; cfg_a.xm6_mode = Z8_XM6_MODE_ARM_ONLY; z8_filmsim_cfg_finalize(&cfg_a, 1U);

        PhotoSim px, pa;
        memset(&px, 0, sizeof(px)); px.xm6 = &rt->xm6; px.zf_maps = zf_maps; px.zf_raw_buf = zf_raw;
        psim_build_shot(&px, &sp, 1U);
        memset(&pa, 0, sizeof(pa)); pa.xm6 = &rt->xm6; pa.zf_maps = zf_maps; pa.zf_raw_buf = zf_raw;
        psim_build_shot(&pa, &sp, 1U);

        env.slot41_calls = 0U; env.slot39_calls = 0U;
        struct z8_native_filmsim_photo ph_x, ph_a;
        run_nfsp_shot(&ph_x, &px, &cfg_x, 701U);
        assert(env.slot41_calls == 1U && env.slot39_calls == 0U);
        assert(px.map_source_calls == 0U && px.clean_calls == 0U);
        run_nfsp_shot(&ph_a, &pa, &cfg_a, 701U);
        assert(memcmp(ph_x.planes[0].y, ph_a.planes[0].y, yb) == 0);
        assert(memcmp(ph_x.planes[0].uv, ph_a.planes[0].uv, cb) == 0);
        z8_nfsp_retire(&ph_x, px.outer_addr);
        z8_nfsp_retire(&ph_a, pa.outer_addr);

        /* (p4b) Multi-plane: MAIN (size=2 -> 2-pass) + SMALL/MEDIUM/THUMBNAIL (reduced_res=1 -> 1-pass fused!) */
        uint32_t sw_s = 64U, sh_s = 48U, syb = sw_s * sh_s;
        uint32_t off_m = 0U;
        uint32_t off_s = (2U * yb + 511U) & ~511U;
        uint32_t off_md = (off_s + 2U * syb + 511U) & ~511U;
        uint32_t off_th = (off_md + 2U * tyb + 511U) & ~511U;
        uint32_t end_p4b = (off_th + 2U * tyb + 511U) & ~511U;
        reset_host_dram_bump(&rt->xm6, end_p4b);
        fill_scene_nv(g_host_dram + off_m,  g_host_dram + off_m  + yb,  w,    h,    w,    w,    0, 72U);
        fill_scene_nv(g_host_dram + off_s,  g_host_dram + off_s  + syb, sw_s, sh_s, sw_s, sw_s, 0, 73U);
        fill_scene_nv(g_host_dram + off_md, g_host_dram + off_md + tyb, tw,   th,   tw,   tw,   0, 74U);
        fill_scene_nv(g_host_dram + off_th, g_host_dram + off_th + tyb, tw,   th,   tw,   tw,   0, 75U);
        PhotoPlaneSpec specs2[4] = {
            { .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
              .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
              .y_dma = HOST_DRAM_DMA_BASE + off_m, .c_dma = HOST_DRAM_DMA_BASE + off_m + yb,
              .block_base = HOST_DRAM_DMA_BASE, .block_actual = end_p4b },
            { .role = Z8_PHOTO_SMALL, .w = (uint16_t)sw_s, .h = (uint16_t)sh_s,
              .sw = (uint16_t)sw_s, .sh = (uint16_t)sh_s, .y_st = (uint16_t)sw_s, .c_st = (uint16_t)sw_s,
              .y_dma = HOST_DRAM_DMA_BASE + off_s, .c_dma = HOST_DRAM_DMA_BASE + off_s + syb,
              .block_base = HOST_DRAM_DMA_BASE, .block_actual = end_p4b },
            { .role = Z8_PHOTO_MEDIUM, .w = (uint16_t)tw, .h = (uint16_t)th,
              .sw = (uint16_t)tw, .sh = (uint16_t)th, .y_st = (uint16_t)tw, .c_st = (uint16_t)tw,
              .y_dma = HOST_DRAM_DMA_BASE + off_md, .c_dma = HOST_DRAM_DMA_BASE + off_md + tyb,
              .block_base = HOST_DRAM_DMA_BASE, .block_actual = end_p4b },
            { .role = Z8_PHOTO_THUMBNAIL, .w = (uint16_t)tw, .h = (uint16_t)th,
              .sw = (uint16_t)tw, .sh = (uint16_t)th, .y_st = (uint16_t)tw, .c_st = (uint16_t)tw,
              .y_dma = HOST_DRAM_DMA_BASE + off_th, .c_dma = HOST_DRAM_DMA_BASE + off_th + tyb,
              .block_base = HOST_DRAM_DMA_BASE, .block_actual = end_p4b }
        };
        cfg_x.zf_size = 2U; z8_filmsim_cfg_finalize(&cfg_x, 2U);
        cfg_a.zf_size = 2U; z8_filmsim_cfg_finalize(&cfg_a, 2U);
        memset(&px, 0, sizeof(px)); px.xm6 = &rt->xm6; px.zf_maps = zf_maps; px.zf_raw_buf = zf_raw;
        psim_build_shot(&px, specs2, 4U);
        memset(&pa, 0, sizeof(pa)); pa.xm6 = &rt->xm6; pa.zf_maps = zf_maps; pa.zf_raw_buf = zf_raw;
        psim_build_shot(&pa, specs2, 4U);

        env.slot41_calls = 0U; env.slot39_calls = 0U;
        run_nfsp_shot(&ph_x, &px, &cfg_x, 702U);
        assert(env.slot41_calls == 4U && env.slot39_calls == 0U); /* V71.8: ALL 4 planes (incl. MAIN size=2 blur=5) fused in S41! */
        /* Compare 0-diff against 2-pass XM6 (still_hdf_fused=NULL) across ALL 4 planes! */
        const Z8Xm6BridgeOps *orig_ops = rt->xm6.ops;
        Z8Xm6BridgeOps ops_2pass = *orig_ops;
        ops_2pass.still_hdf_fused = NULL;
        rt->xm6.ops = &ops_2pass;
        env.slot41_calls = 0U; env.slot39_calls = 0U;
        run_nfsp_shot(&ph_a, &pa, &cfg_x, 702U);
        rt->xm6.ops = orig_ops;
        assert(env.slot41_calls == 4U && env.slot39_calls == 4U);
        for (uint32_t j = 0U; j < 4U; ++j) {
            assert(memcmp(ph_x.planes[j].y, ph_a.planes[j].y, ph_x.planes[j].y_bytes) == 0);
            assert(memcmp(ph_x.planes[j].uv, ph_a.planes[j].uv, ph_x.planes[j].uv_bytes) == 0);
        }
        z8_nfsp_retire(&ph_x, px.outer_addr);
        z8_nfsp_retire(&ph_a, pa.outer_addr);

        /* (p4c) Site 1 Source-OOB In-Place Retry: source @ 0x08c0000000 (IOMMU-OOB), shadow in Class 0x24! */
        reset_host_dram_bump(&rt->xm6, 2U * yb);
        fill_scene_nv(g_host_dram, g_host_dram + yb, w, h, w, w, 0, 74U);
        PhotoPlaneSpec sp_oob = sp;
        sp_oob.y_dma = UINT64_C(0x08c0000000);
        sp_oob.c_dma = UINT64_C(0x08c0000000) + yb;
        sp_oob.block_base = UINT64_C(0x08c0000000);

        /* Fused HDF+Grain (size=1) with OOB source -> copy once + clean + in-place fused on shadow! */
        cfg_x.zf_size = 1U; cfg_x.hdf_level = Z8_HDF_STRONG; z8_filmsim_cfg_finalize(&cfg_x, 3U);
        cfg_a.zf_size = 1U; cfg_a.hdf_level = Z8_HDF_STRONG; z8_filmsim_cfg_finalize(&cfg_a, 3U);
        memset(&px, 0, sizeof(px)); px.xm6 = &rt->xm6; px.zf_maps = zf_maps; px.zf_raw_buf = zf_raw;
        psim_build_shot(&px, &sp_oob, 1U);
        memset(&pa, 0, sizeof(pa)); pa.xm6 = &rt->xm6; pa.zf_maps = zf_maps; pa.zf_raw_buf = zf_raw;
        psim_build_shot(&pa, &sp_oob, 1U);

        env.slot41_calls = 0U; env.slot39_calls = 0U; rt->xm6.still_ok = 0U;
        run_nfsp_shot(&ph_x, &px, &cfg_x, 703U);
        assert(env.slot41_calls == 1U && env.slot39_calls == 0U && rt->xm6.still_ok == 1U);
        assert(px.map_source_calls == 2U && px.clean_calls == 2U); /* Y + UV copied & cleaned once! */
        run_nfsp_shot(&ph_a, &pa, &cfg_a, 703U);
        assert(memcmp(ph_x.planes[0].y, ph_a.planes[0].y, yb) == 0);
        assert(memcmp(ph_x.planes[0].uv, ph_a.planes[0].uv, cb) == 0);
        z8_nfsp_retire(&ph_x, px.outer_addr);
        z8_nfsp_retire(&ph_a, pa.outer_addr);

        /* Grain-only with OOB source -> copy Y once + clean Y + in-place Slot 39 on shadow! */
        cfg_x.hdf_level = Z8_HDF_OFF; cfg_x.zf_size = 2U; z8_filmsim_cfg_finalize(&cfg_x, 4U);
        cfg_a.hdf_level = Z8_HDF_OFF; cfg_a.zf_size = 2U; z8_filmsim_cfg_finalize(&cfg_a, 4U);
        memset(&px, 0, sizeof(px)); px.xm6 = &rt->xm6; px.zf_maps = zf_maps; px.zf_raw_buf = zf_raw;
        psim_build_shot(&px, &sp_oob, 1U);
        memset(&pa, 0, sizeof(pa)); pa.xm6 = &rt->xm6; pa.zf_maps = zf_maps; pa.zf_raw_buf = zf_raw;
        psim_build_shot(&pa, &sp_oob, 1U);

        env.slot41_calls = 0U; env.slot39_calls = 0U; rt->xm6.still_ok = 0U;
        run_nfsp_shot(&ph_x, &px, &cfg_x, 704U);
        assert(env.slot41_calls == 0U && env.slot39_calls == 1U && rt->xm6.still_ok == 1U);
        assert(px.map_source_calls == 1U && px.clean_calls == 1U); /* Y-only copied & cleaned once! */
        run_nfsp_shot(&ph_a, &pa, &cfg_a, 704U);
        assert(memcmp(ph_x.planes[0].y, ph_a.planes[0].y, yb) == 0);
        z8_nfsp_retire(&ph_x, px.outer_addr);
        z8_nfsp_retire(&ph_a, pa.outer_addr);
    }

    /* (p5) 512 MiB Window Straddle (0x2c ends at 0x0860000000, 0x2d starts at 0x0860000000):
     *      - z8_xm6_still_hdf splits Stage 1 & Stage 3 cleanly across the 512 MiB boundary via BUF_SHIFTED -> 0-diff!
     *      - z8_xm6_still_grain (blur=3) whose halo straddles the boundary rejects pre-flight CLEAN with 0 submits! */
    {
        MockXm6Env senv;
        mock_env_init(&senv);
        Z8Xm6HwOps shw = mock_hw_ops(&senv);
        struct z8_xm6_bridge *sb = (struct z8_xm6_bridge *)filmsim_host_alloc(sizeof(*sb));
        z8_xm6_bridge_init(sb, &shw);
        mock_env_bind_host_win(&senv, 0x28U, sb, (uint32_t)sizeof(*sb), 0x41000000U);

        uint32_t w = 256U, h = 128U, yb = w * h, half_yb = 64U * w;
        uint8_t *straddle_y = (uint8_t *)filmsim_host_alloc(yb);
        uint8_t *ref_y = (uint8_t *)malloc(yb);
        uint8_t *ref_c = (uint8_t *)malloc(yb);
        assert(straddle_y && ref_y && ref_c);

        /* Put g_host_dram in window 0x2e (0x0880000000 -> DSP 0xc0000000) for src_c/dst/ext_ws,
         * and split straddle_y across 0x2c (0x085fffc000..0x0860000000) and 0x2d (0x0860000000..0x0860004000)! */
        reset_host_dram_bump(sb, 4U * yb);
        senv.wins[4] = (MockWin){ UINT64_C(0x085fffc000), half_yb, 0x80000000U, straddle_y, half_yb };
        senv.wins[5] = (MockWin){ UINT64_C(0x0860000000), half_yb, 0xa0000000U, straddle_y + half_yb, half_yb };
        senv.wins[6] = (MockWin){ UINT64_C(0x0880000000), 0x20000000U, 0xc0000000U, g_host_dram, HOST_DRAM_SIZE };

        /* Override host_dram_dma base for ext_ws allocation via temporary window 0x2f -> remap 0x2c?
         * Keep ext_ws allocation inside window 0x2f using HOST_DRAM_DMA_BASE? Wait: z8_fs_plat_alloc_class24
         * returns HOST_DRAM_DMA_BASE (0x0840000000) + off! So bind 0x29 to g_host_dram @ HOST_DRAM_DMA_BASE! */
        senv.wins[1] = (MockWin){ HOST_DRAM_DMA_BASE, HOST_DRAM_SIZE, 0x70000000U, g_host_dram, HOST_DRAM_SIZE };

        fill_scene_nv(straddle_y, g_host_dram, w, h, w, w, 0, 88U);
        memcpy(ref_y, straddle_y, yb);
        memcpy(ref_c, g_host_dram, yb);
        memset(g_host_dram + yb, 0xEE, 2U * yb);

        /* Verify full-plane translation of straddle_y FAILS (crosses 0x0860000000!) */
        uint32_t tmp_dsp = 0U;
        assert(z8_xm6_core0_arm_to_dsp32(sb, UINT64_C(0x085fffc000), yb, &tmp_dsp) == 0);

        /* Still HDF MUST split cleanly at row 64 via BUF_SHIFTED and match ARM 0-diff! */
        senv.slot41_calls = 0U;
        assert(z8_xm6_still_hdf(sb, Z8_XM6_MODE_AUTO,
                                UINT64_C(0x085fffc000), HOST_DRAM_DMA_BASE,
                                HOST_DRAM_DMA_BASE + yb, HOST_DRAM_DMA_BASE + 2U * yb,
                                w, h, w, w, yb, yb, Z8_HDF_MEDIUM, Z8_XM6_FMT_NV16, NULL)
               == Z8_XM6_STILL_OK);
        assert(senv.slot41_calls == 4U); /* S1[0..64) + S1[64..128)|S2 + S3[0..64) + S3[64..128)! */

        z8_fs_stage_plane pl;
        memset(&pl, 0, sizeof(pl));
        pl.y = ref_y; pl.c = ref_c; pl.y_bytes = yb; pl.c_bytes = yb;
        pl.width = w; pl.height = h; pl.y_stride = w; pl.c_stride = w;
        pl.format = Z8_FS_INT_FMT_NV16; pl.is_full_res = 1U;
        assert(z8_fs_stage_hdf_run(Z8_HDF_MEDIUM, 1U, 1U, 0U, &pl,
                                   arm_ws, Z8_FILMSIM_WORKSPACE_BYTES, 0, 0) == Z8_FS_INT_OK);
        assert(memcmp(g_host_dram + yb, ref_y, yb) == 0);
        assert(memcmp(g_host_dram + 2U * yb, ref_c, yb) == 0);

        /* Still Grain (blur=3, r_tot=1) across 0x0860000000: row 63 needs row 64 across boundary ->
         * pre-flight dry-run MUST reject CLEAN with 0 submits & 0 breaker! */
        senv.slot39_calls = 0U;
        assert(z8_xm6_still_grain(sb, Z8_XM6_MODE_AUTO,
                                  UINT64_C(0x085fffc000), HOST_DRAM_DMA_BASE + yb,
                                  w, h, w, yb, 3U, 1U, Z8_ZF_BLUR_SHARP, 0U,
                                  1234U, zf_raw, NULL) == Z8_XM6_STILL_FALLBACK_CLEAN);
        assert(senv.slot39_calls == 0U && sb->last_err == Z8_XM6_ERR_IOMMU_OOB && sb->breaker_tripped == 0U);

        /* Real Z8 Slot 0 mid-row 2658 straddle regression (stride=8256, rem = 6080 B before 512 MiB):
         * Mirrors exact silicon Slot 0 Y=0x89EB13000 -> (0x8A0000000 - 0x89EB13000) % 8256 == 6080!
         * Row 2 starts 6080 B before 0x0860000000 -> xm6_max_rows_in_win returns 0 ->
         * BOTH still_hdf and still_hdf_fused MUST cleanly pre-flight reject with 0 submits! */
        {
            const uint32_t sw = 8256U, sh = 16U, syb = sw * sh;
            const uint32_t pre_bytes = 2U * sw + 6080U; /* 22592 = 0x5840 (64B aligned!) */
            const uint64_t slot0_dma = UINT64_C(0x0860000000) - pre_bytes;
            uint8_t *slot0_y = (uint8_t *)filmsim_host_alloc(syb);
            assert(slot0_y);
            memset(slot0_y, 0x60, syb);
            senv.wins[4] = (MockWin){ slot0_dma, pre_bytes, 0x80000000U, slot0_y, pre_bytes };
            senv.wins[5] = (MockWin){ UINT64_C(0x0860000000), syb - pre_bytes, 0xa0000000U,
                                      slot0_y + pre_bytes, syb - pre_bytes };
            senv.slot41_calls = 0U;
            assert(z8_xm6_still_hdf(sb, Z8_XM6_MODE_AUTO,
                                    slot0_dma, HOST_DRAM_DMA_BASE,
                                    HOST_DRAM_DMA_BASE + syb, HOST_DRAM_DMA_BASE + 2U * syb,
                                    sw, sh, sw, sw, syb, syb,
                                    Z8_HDF_STRONG, Z8_XM6_FMT_NV16, NULL) == Z8_XM6_STILL_FALLBACK_CLEAN);
            assert(senv.slot41_calls == 0U && sb->last_err == Z8_XM6_ERR_IOMMU_OOB && sb->breaker_tripped == 0U);
            assert(z8_xm6_still_hdf_fused(sb, Z8_XM6_MODE_AUTO,
                                          slot0_dma, HOST_DRAM_DMA_BASE,
                                          HOST_DRAM_DMA_BASE + syb, HOST_DRAM_DMA_BASE + 2U * syb,
                                          sw, sh, sw, sw, syb, syb,
                                          Z8_HDF_STRONG, Z8_XM6_FMT_NV16,
                                          6U, 3U, Z8_ZF_BLUR_SHARP, 0U,
                                          1234U, zf_raw, NULL) == Z8_XM6_STILL_FALLBACK_CLEAN);
            assert(senv.slot41_calls == 0U && sb->last_err == Z8_XM6_ERR_IOMMU_OOB && sb->breaker_tripped == 0U);
            filmsim_host_free(slot0_y);
        }

        (void)z8_xm6_release_ext_ws(sb);
        filmsim_host_free(straddle_y);
        free(ref_y);
        free(ref_c);
        filmsim_host_free(sb);
        mock_env_destroy(&senv);
    }

    (void)z8_xm6_release_ext_ws(&rt->xm6);
    filmsim_host_free(arm_ws);
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (p)\n");
}

/* ============================================================================
 * Test Group (q): V71.7-r26 Dynamic Seamless Twisted-Torus Grain (Preview + Live)
 *                 & Unlocked Live Medium (K5) / Large (K9) Grain Sizes
 * ============================================================================ */
static void test_group_q_v71r26_dynamic_grain_and_live_sizes(const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (q)] V71.7-r26: Dynamic 2-bank twisted-torus grain (Preview+Live, 0-seam XM6+NEON) & Live Small/Med/Large sizes...\n");

    /* (q1) 512 consecutive phases visit 512 strictly distinct 512B-aligned slices & alternate banks */
    {
        uint8_t seen[512];
        memset(seen, 0, sizeof(seen));
        uint32_t prev_bank = 99U;
        for (uint32_t k = 0U; k < 512U; ++k) {
            uint32_t off = filmsim_gtile_phase_offset(FS_ARENA_GTILE_SIZE, k);
            assert((off & 511U) == 0U);
            assert(off + FS_ARENA_GTILE_VIEW_BYTES <= FS_ARENA_GTILE_SIZE);
            uint32_t bank = off / FS_ARENA_GTILE_BANK_BYTES;
            uint32_t oy   = (off % FS_ARENA_GTILE_BANK_BYTES) / 512U;
            assert(bank < 2U && oy < 256U);
            if (k > 0U) {
                assert(bank != prev_bank); /* Adjacent frames strictly alternate independent banks */
            }
            prev_bank = bank;
            uint32_t id = bank * 256U + oy;
            assert(seen[id] == 0U);
            seen[id] = 1U;
        }
        /* 1-bank (256 KiB) fallback visits 256 unique slices cleanly inside 256 KiB */
        memset(seen, 0, sizeof(seen));
        for (uint32_t k = 0U; k < 256U; ++k) {
            uint32_t off = filmsim_gtile_phase_offset(FS_ARENA_GTILE_BANK_BYTES, k);
            assert((off & 511U) == 0U && off + FS_ARENA_GTILE_VIEW_BYTES <= FS_ARENA_GTILE_BANK_BYTES);
            uint32_t oy = off / 512U;
            assert(oy < 256U && seen[oy] == 0U);
            seen[oy] = 1U;
        }
        /* 128 KiB legacy fallback always returns offset 0 */
        for (uint32_t k = 0U; k < 16U; ++k) {
            assert(filmsim_gtile_phase_offset(FS_ARENA_GTILE_VIEW_BYTES, k) == 0U);
        }
    }

    /* (q2) Mathematical seamlessness across 256-row wraps (255->256, 511->512, 767->768)
     *      for shifted double-height torus banks on BOTH ARM NEON & XM6 Slot 41! */
    {
        int8_t *pool = (int8_t *)filmsim_host_alloc(FS_ARENA_GTILE_SIZE);
        uint8_t *ws  = (uint8_t *)filmsim_host_alloc(FS_ARENA_LWS_SIZE);
        assert(z8_fs_stage_grain_live_bake(5U, 3U, Z8_ZF_GRAIN_BLUR_SHARP,
                                           zf_maps, FILMSIM_LIVE_GRAIN_SEED,
                                           pool, FS_ARENA_GTILE_SIZE,
                                           ws, FS_ARENA_LWS_SIZE) == Z8_FS_INT_OK);
        /* Verify Bank 0 and Bank 1 are truly distinct independent noise fields */
        assert(memcmp(pool, pool + FS_ARENA_GTILE_BANK_BYTES, FS_ARENA_GTILE_VIEW_BYTES) != 0);

        const uint32_t w = 1280U, h = 852U;
        uint8_t *src_y = (uint8_t *)malloc(w * h);
        uint8_t *got_y = (uint8_t *)malloc(w * h);
        uint8_t *ref_y = (uint8_t *)malloc(w * h);
        for (uint32_t i = 0U; i < w * h; ++i) {
            src_y[i] = (uint8_t)(48U + ((i * 37U + (i >> 7) * 13U) & 159U));
        }
        const uint32_t test_oys[] = { 0U, 1U, 63U, 97U, 128U, 199U, 255U };
        for (uint32_t bank = 0U; bank < 2U; ++bank) {
            const int8_t *base_bank = pool + (size_t)bank * FS_ARENA_GTILE_BANK_BYTES;
            for (size_t ti = 0U; ti < sizeof(test_oys) / sizeof(test_oys[0]); ++ti) {
                uint32_t oy = test_oys[ti];
                const int8_t *slice = base_bank + (size_t)oy * 512U;
                memcpy(got_y, src_y, w * h);
                z8_zf_grain_live_apply_tile_y_rows_clean_tee(got_y, w, w, 0U, h, slice, 0, NULL, 0U, 0);

                /* Direct mathematical ground truth: T_bank(x, y + oy) */
                for (uint32_t y = 0U; y < h; ++y) {
                    uint32_t sy = y + oy;
                    uint32_t ty = sy & 255U;
                    uint32_t rx0 = ((sy >> 8) * Z8_ZF_LIVE_TILE_TWIST) & 511U;
                    const int8_t *trow = base_bank + (size_t)ty * 512U;
                    for (uint32_t x = 0U; x < w; ++x) {
                        int8_t g = trow[(x + rx0) & 511U];
                        ref_y[(size_t)y * w + x] = scalar_live_grain_ref(src_y[(size_t)y * w + x], g);
                    }
                }
                assert(memcmp(got_y, ref_y, w * h) == 0);
            }
        }
        free(src_y); free(got_y); free(ref_y);
        filmsim_host_free(pool); filmsim_host_free(ws);
    }

    /* (q3) Unlocked Live/Preview Sizes: Small (K3) < Medium (K5) < Large (K9) spatial correlation
     *      with L2-matched visibility RMS, while Still Photo z8_zf_grain_resolve_preset() is untouched! */
    {
        /* Still Photo reduced_res==1 & reduced_res==0 presets remain 100% Nikon Zf C3.01 bit-exact */
        for (uint8_t sz = 1U; sz <= 3U; ++sz) {
            z8_zf_grain_preset p_full = { 5U, sz, Z8_ZF_GRAIN_BLUR_SHARP, 0U };
            z8_zf_grain_preset p_red  = { 5U, sz, Z8_ZF_GRAIN_BLUR_SHARP, 1U };
            z8_zf_grain_dsp_params df, dr;
            assert(z8_zf_grain_resolve_preset(&p_full, &df) == Z8_ZF_GRAIN_OK);
            assert(z8_zf_grain_resolve_preset(&p_red,  &dr) == Z8_ZF_GRAIN_OK);
            const uint8_t exp_full_blur[3] = { 3U, 5U, 9U };
            assert(df.blur_size == exp_full_blur[sz - 1U] && df.blend_w == 16U);
            assert(dr.blur_size == 3U && dr.blend_w == 6U);
        }

        int8_t *tiles[3];
        uint8_t *ws = (uint8_t *)filmsim_host_alloc(FS_ARENA_LWS_SIZE);
        double var[3]   = { 0.0, 0.0, 0.0 };
        double rho_h[3] = { 0.0, 0.0, 0.0 };
        double rho_v[3] = { 0.0, 0.0, 0.0 };
        double rho2_h[3]= { 0.0, 0.0, 0.0 };
        for (uint32_t s = 0U; s < 3U; ++s) {
            tiles[s] = (int8_t *)filmsim_host_alloc(FS_ARENA_GTILE_VIEW_BYTES);
            assert(z8_fs_stage_grain_live_bake(5U, s + 1U, Z8_ZF_GRAIN_BLUR_SHARP,
                                               zf_maps, FILMSIM_LIVE_GRAIN_SEED,
                                               tiles[s], FS_ARENA_GTILE_VIEW_BYTES,
                                               ws, FS_ARENA_LWS_SIZE) == Z8_FS_INT_OK);
            double sum2 = 0.0, sum_h = 0.0, sum_v = 0.0, sum_h2 = 0.0;
            for (uint32_t y = 0U; y < 256U; ++y) {
                for (uint32_t x = 0U; x < 512U; ++x) {
                    double v0  = (double)tiles[s][y * 512U + x];
                    double vh  = (double)tiles[s][y * 512U + ((x + 1U) & 511U)];
                    double vh2 = (double)tiles[s][y * 512U + ((x + 2U) & 511U)];
                    double vv  = (y + 1U < 256U)
                                     ? (double)tiles[s][(y + 1U) * 512U + x]
                                     : (double)tiles[s][(x + Z8_ZF_LIVE_TILE_TWIST) & 511U];
                    sum2   += v0 * v0;
                    sum_h  += v0 * vh;
                    sum_h2 += v0 * vh2;
                    sum_v  += v0 * vv;
                }
            }
            var[s]    = sum2 / (512.0 * 256.0);
            rho_h[s]  = sum_h / sum2;
            rho_v[s]  = sum_v / sum2;
            rho2_h[s] = sum_h2 / sum2;
            /* Matched visibility variance at Intensity 5: RMS in [7.5, 11.0] -> var in [56, 121] */
            assert(var[s] >= 56.0 && var[s] <= 121.0);
        }
        printf("    Live Int=5 var=[%.1f, %.1f, %.1f] rho1_h=[%.3f, %.3f, %.3f] rho2_h=[%.3f, %.3f, %.3f]\n",
               var[0], var[1], var[2], rho_h[0], rho_h[1], rho_h[2], rho2_h[0], rho2_h[1], rho2_h[2]);
        /* Strictly larger spatial grain size: Small (K3) < Medium (K5) < Large (K9) */
        assert(memcmp(tiles[0], tiles[1], FS_ARENA_GTILE_VIEW_BYTES) != 0);
        assert(memcmp(tiles[1], tiles[2], FS_ARENA_GTILE_VIEW_BYTES) != 0);
        assert(rho_h[0] + 0.08 < rho_h[1] && rho_h[1] + 0.08 < rho_h[2]);
        assert(rho_v[0] + 0.08 < rho_v[1] && rho_v[1] + 0.08 < rho_v[2]);
        assert(rho2_h[0] + 0.15 < rho2_h[1] && rho2_h[1] + 0.15 < rho2_h[2]);
        for (uint32_t s = 0U; s < 3U; ++s) filmsim_host_free(tiles[s]);
        filmsim_host_free(ws);
    }

    /* (q4) Live Mode 1 & Mode 2 + Preview XM6/NEON dynamic per-frame phase advancement */
    {
        MockXm6Env env;
        mock_env_init(&env);
        Z8Xm6HwOps hw = mock_hw_ops(&env);
        struct filmsim_runtime_context *rt =
            (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
        rt->magic = FILMSIM_RUNTIME_MAGIC;
        rt->size  = (uint32_t)sizeof(*rt);
        z8_xm6_bridge_init(&rt->xm6, &hw);
        mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
        reset_host_dram_bump(&rt->xm6, 0U);
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
        assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
        rt->live_ws_ready = 1U;
        memcpy(rt->zf_maps_box.storage, zf_maps, sizeof(*zf_maps));
        rt->zf_maps_loaded = 1U;
        rt->zf_epoch = 1U;

        Z8FilmSimConfig lcfg;
        z8_filmsim_cfg_default(&lcfg);
        lcfg.film_style      = Z8_STYLE_NIKON_ZF;
        lcfg.zf_intensity    = 5U;
        lcfg.zf_size         = 3U; /* Large (K9) */
        lcfg.zf_blur_mode    = Z8_ZF_BLUR_SHARP;
        lcfg.hdf_level       = Z8_HDF_OFF;
        lcfg.live_link       = Z8_LIVE_LINK_ON;
        lcfg.wysiwyg_preview = Z8_WYSIWYG_ON;
        lcfg.xm6_mode        = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&lcfg, 1U);
        filmsim_publish_cfg(rt, &lcfg, 1U, 1U, 1U);
        assert(filmsim_live_bake_locked(rt, &lcfg) == 1);

        /* Mode 1 Grain-only Live: consecutive calls return strictly distinct slices across both banks */
        const int8_t *t0 = filmsim_runtime_live_acquire_grain_tile();
        assert(t0 != NULL);
        filmsim_runtime_live_release();
        const int8_t *t1 = filmsim_runtime_live_acquire_grain_tile();
        assert(t1 != NULL && t1 != t0);
        filmsim_runtime_live_release();
        const int8_t *t2 = filmsim_runtime_live_acquire_grain_tile();
        assert(t2 != NULL && t2 != t0 && t2 != t1);
        filmsim_runtime_live_release();
        const int8_t *pool_base = (const int8_t *)(const void *)(rt->arena_blk.cpu + FS_ARENA_GTILE_OFF);
        assert((size_t)(t0 - pool_base) < FS_ARENA_GTILE_BANK_BYTES);
        assert((size_t)(t1 - pool_base) >= FS_ARENA_GTILE_BANK_BYTES);
        assert((size_t)(t2 - pool_base) < FS_ARENA_GTILE_BANK_BYTES);

        /* Preview ARM NEON dynamic cadence: +5 ms (same 30 Hz bucket) identical, +34 ms distinct */
        uint32_t pw = 256U, ph = 64U;
        uint8_t *base_y = (uint8_t *)malloc(pw * ph);
        uint8_t *f0_y   = (uint8_t *)malloc(pw * ph);
        uint8_t *f1_y   = (uint8_t *)malloc(pw * ph);
        uint8_t *f2_y   = (uint8_t *)malloc(pw * ph);
        memset(base_y, 128, pw * ph);
        memcpy(f0_y, base_y, pw * ph);
        memcpy(f1_y, base_y, pw * ph);
        memcpy(f2_y, base_y, pw * ph);

        g_plat_clock_us = 3333300ULL; /* exact start of 30 Hz bucket 100 */
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, f0_y, NULL, pw, ph, pw, 0U, NULL, NULL) == 0);
        g_plat_clock_us = 3338000ULL; /* +4.7 ms, still in bucket 100 -> identical grain */
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, f1_y, NULL, pw, ph, pw, 0U, NULL, NULL) == 0);
        g_plat_clock_us = 3367000ULL; /* bucket 101 -> fresh independent-bank grain */
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, f2_y, NULL, pw, ph, pw, 0U, NULL, NULL) == 0);
        assert(memcmp(f0_y, base_y, pw * ph) != 0);
        assert(memcmp(f0_y, f1_y, pw * ph) == 0);
        assert(memcmp(f0_y, f2_y, pw * ph) != 0);

        /* Verify wy_gtile_buf graceful 256 KiB & 128 KiB capacity modes (ASan clean) */
        filmsim_host_free(rt->wy_gtile_buf);
        rt->wy_gtile_buf = (int8_t *)filmsim_host_alloc(FS_ARENA_GTILE_BANK_BYTES);
        rt->wy_gtile_ready = FS_ARENA_GTILE_BANK_BYTES;
        memcpy(f0_y, base_y, pw * ph);
        memcpy(f2_y, base_y, pw * ph);
        g_plat_clock_us = 3333300ULL;
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, f0_y, NULL, pw, ph, pw, 0U, NULL, NULL) == 0);
        g_plat_clock_us = 3367000ULL;
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, f2_y, NULL, pw, ph, pw, 0U, NULL, NULL) == 0);
        assert(memcmp(f0_y, f2_y, pw * ph) != 0);

        filmsim_host_free(rt->wy_gtile_buf);
        rt->wy_gtile_buf = (int8_t *)filmsim_host_alloc(FS_ARENA_GTILE_VIEW_BYTES);
        rt->wy_gtile_ready = FS_ARENA_GTILE_VIEW_BYTES;
        memcpy(f0_y, base_y, pw * ph);
        assert(filmsim_wysiwyg_apply_grain_and_tee_nv12(rt, f0_y, NULL, pw, ph, pw, 0U, NULL, NULL) == 0);
        assert(memcmp(f0_y, base_y, pw * ph) != 0);

        free(base_y); free(f0_y); free(f1_y); free(f2_y);
        filmsim_host_free(rt->wy_gtile_buf);
        rt->wy_gtile_buf = NULL;
        atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
        z8_xm6_release_ext_ws(&rt->xm6);
        filmsim_host_free(rt);
        mock_env_destroy(&env);
    }

    printf("  PASS (q)\n");
}

/* ============================================================================
 * Group (r): V71.7-r27 3-Style Optical HDF (Standard / Black Mist / White Mist)
 *            End-to-End Parity: Still XM6 == ARM, Live 1024 XM6 == ARM,
 *            EVF 1280 XM6 == ARM, Layer 0 WYSIWYG spec packing & cache invalidation
 * ============================================================================ */
static void test_group_r_v71r27_hdf_3styles(uint8_t *zf_raw, const z8_zf_grain_maps *zf_maps)
{
    printf("[Test (r)] V71.7-r27: 3-Style HDF (Standard/BlackMist/WhiteMist) Still + Live + EVF + Layer0 0-diff...\n");

    /* (r1) Z8_HDF_SPEC_PACK round-trip & backward compatibility */
    assert(Z8_HDF_SPEC_PACK(0U, 0U) == 0U);
    assert(Z8_HDF_SPEC_PACK(0U, 2U) == 0U);
    for (uint32_t lvl = 1U; lvl <= 3U; ++lvl) {
        assert(Z8_HDF_SPEC_PACK(lvl, Z8_HDF_STYLE_STANDARD) == lvl);
        for (uint32_t sty = 0U; sty <= Z8_HDF_STYLE_MAX; ++sty) {
            uint8_t spec = Z8_HDF_SPEC_PACK(lvl, sty);
            assert(Z8_HDF_SPEC_LEVEL(spec) == lvl);
            assert(Z8_HDF_SPEC_STYLE(spec) == sty);
        }
    }

    /* (r2) Still NV16 end-to-end (XM6 Slot 41 == ARM NEON/Scalar 0-diff, distinct per style) */
    {
        MockXm6Env env;
        mock_env_init(&env);
        Z8Xm6HwOps hw = mock_hw_ops(&env);
        struct z8_xm6_bridge *b = (struct z8_xm6_bridge *)filmsim_host_alloc((uint32_t)sizeof(*b));
        z8_xm6_bridge_init(b, &hw);
        mock_env_bind_host_win(&env, 0x28U, b, (uint32_t)sizeof(*b), 0x41000000U);
        reset_host_dram_bump(b, 0U);
        env.core0_state = 2U;

        const uint32_t w = 128U, h = 128U, yb = w * h, cb = w * h;
        uint32_t src_y_off = 0U, src_c_off = yb;
        g_host_dram_bump = 2U * yb;
        fill_scene_nv(g_host_dram + src_y_off, g_host_dram + src_c_off, w, h, w, w, 0, 27U);

        PhotoPlaneSpec sp = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
            .ox = 0U, .oy = 0U,
            .y_dma = HOST_DRAM_DMA_BASE + src_y_off, .c_dma = HOST_DRAM_DMA_BASE + src_c_off,
            .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * yb
        };
        uint8_t *sty_y[3] = { NULL, NULL, NULL };
        uint8_t *sty_c[3] = { NULL, NULL, NULL };

        for (uint8_t sty = 0U; sty <= Z8_HDF_STYLE_MAX; ++sty) {
            Z8FilmSimConfig cfg;
            z8_filmsim_cfg_default(&cfg);
            cfg.film_style = Z8_STYLE_OFF;
            cfg.hdf_level  = Z8_HDF_STRONG;
            cfg.hdf_style  = sty;
            cfg.xm6_mode   = Z8_XM6_MODE_AUTO;
            z8_filmsim_cfg_finalize(&cfg, 10U + sty);

            PhotoSim psim;
            memset(&psim, 0, sizeof(psim));
            psim.xm6 = b; psim.zf_maps = zf_maps; psim.zf_raw_buf = zf_raw;
            psim_build_shot(&psim, &sp, 1U);

            struct z8_native_filmsim_photo ph_xm6;
            b->still_ok = 0U; b->fallback_cnt = 0U;
            run_nfsp_shot(&ph_xm6, &psim, &cfg, 100U + sty);
            assert(b->still_ok == 1U && b->fallback_cnt == 0U);
            assert(z8_xm6_dma_slots(b)->hdf_in.style == sty);
            assert(z8_xm6_dma_slots(b)->hdf_in.level == Z8_HDF_STRONG);

            sty_y[sty] = (uint8_t *)malloc(yb);
            sty_c[sty] = (uint8_t *)malloc(cb);
            memcpy(sty_y[sty], ph_xm6.planes[0].y, yb);
            memcpy(sty_c[sty], ph_xm6.planes[0].uv, cb);
            z8_nfsp_retire(&ph_xm6, psim.outer_addr);

            /* Compare 0-diff vs ARM_ONLY path */
            cfg.xm6_mode = Z8_XM6_MODE_ARM_ONLY;
            z8_filmsim_cfg_finalize(&cfg, 20U + sty);
            struct z8_native_filmsim_photo ph_arm;
            run_nfsp_shot(&ph_arm, &psim, &cfg, 200U + sty);
            assert(memcmp(ph_arm.planes[0].y, sty_y[sty], yb) == 0);
            assert(memcmp(ph_arm.planes[0].uv, sty_c[sty], cb) == 0);
            z8_nfsp_retire(&ph_arm, psim.outer_addr);
        }
        /* All 3 styles MUST produce distinct outputs! */
        assert(memcmp(sty_y[0], sty_y[1], yb) != 0);
        assert(memcmp(sty_y[0], sty_y[2], yb) != 0);
        assert(memcmp(sty_y[1], sty_y[2], yb) != 0);
        for (int i = 0; i < 3; ++i) { free(sty_y[i]); free(sty_c[i]); }
        z8_xm6_release_ext_ws(b);
        filmsim_host_free(b);
        mock_env_destroy(&env);
    }

    /* (r3) Runtime config publish + LCD 1024 + EVF 1280 XM6 == ARM 0-diff across all 3 styles */
    {
        MockXm6Env env;
        mock_env_init(&env);
        Z8Xm6HwOps hw = mock_hw_ops(&env);
        struct filmsim_runtime_context *rt =
            (struct filmsim_runtime_context *)filmsim_host_alloc((uint32_t)sizeof(*rt));
        rt->magic = FILMSIM_RUNTIME_MAGIC;
        rt->size  = (uint32_t)sizeof(*rt);
        z8_xm6_bridge_init(&rt->xm6, &hw);
        mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);
        reset_host_dram_bump(&rt->xm6, 0U);
        atomic_store_explicit(&g_ctx_slot, rt, memory_order_release);
        atomic_store_explicit(&rt->live_worker_ready, 1U, memory_order_release);
        assert(filmsim_ensure_arena(rt, FS_ARENA_FULL_BYTES) == 1);
        rt->live_ws_ready = 1U;
        env.core0_state = 2U;

        const uint32_t W = 1024U, H = 682U, CH = H >> 1;
        const uint32_t EW = 1280U, EH = 852U, ECH = EH >> 1;
        uint32_t sy_off = g_host_dram_bump; g_host_dram_bump += EW * EH;
        uint32_t sc_off = g_host_dram_bump; g_host_dram_bump += EW * ECH;
        uint32_t ly_off = g_host_dram_bump; g_host_dram_bump += EW * EH;
        uint32_t lc_off = g_host_dram_bump; g_host_dram_bump += EW * ECH;

        void *arm_ws = filmsim_host_alloc(524288U);
        uint8_t *arm_y = (uint8_t *)malloc(EW * EH);
        uint8_t *arm_c = (uint8_t *)malloc(EW * ECH);
        uint8_t *prev_y = (uint8_t *)malloc(EW * EH);
        memset(prev_y, 0, EW * EH);

        /* LCD 1024x682 */
        fill_scene_nv(g_host_dram + sy_off, g_host_dram + sc_off, W, H, W, W, 1, 91U);
        for (uint8_t sty = 0U; sty <= Z8_HDF_STYLE_MAX; ++sty) {
            Z8FilmSimConfig cfg;
            z8_filmsim_cfg_default(&cfg);
            cfg.hdf_level = Z8_HDF_MEDIUM;
            cfg.hdf_style = sty;
            cfg.wysiwyg_preview = Z8_WYSIWYG_ON;
            cfg.xm6_mode = Z8_XM6_MODE_AUTO;
            z8_filmsim_cfg_finalize(&cfg, 30U + sty);
            filmsim_publish_cfg(rt, &cfg, 1U, 1U, 0ULL);
            assert(rt->cfg.hdf_style == sty);
            uint8_t spec = Z8_HDF_SPEC_PACK(cfg.hdf_level, cfg.hdf_style);

            memcpy(g_host_dram + ly_off, g_host_dram + sy_off, W * H);
            memcpy(g_host_dram + lc_off, g_host_dram + sc_off, W * CH);
            assert(z8_xm6_live_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                        g_host_dram + ly_off, g_host_dram + lc_off,
                                        HOST_DRAM_DMA_BASE + ly_off, HOST_DRAM_DMA_BASE + lc_off,
                                        W, H, W, W, spec) == Z8_XM6_LIVE_OK);
            assert(z8_xm6_dma_slots(&rt->xm6)->hdf_in.style == sty);

            memcpy(arm_y, g_host_dram + sy_off, W * H);
            memcpy(arm_c, g_host_dram + sc_off, W * CH);
            assert(z8_hdf_live_nv12_1024_ex(arm_y, W, arm_c, W, H, Z8_HDF_MEDIUM, sty, 0U, NULL, NULL, arm_ws, 524288U) == 0);
            assert(memcmp(arm_y, g_host_dram + ly_off, W * H) == 0);
            assert(memcmp(arm_c, g_host_dram + lc_off, W * CH) == 0);
            if (sty > 0U) assert(memcmp(arm_y, prev_y, W * H) != 0);
            memcpy(prev_y, arm_y, W * H);
        }

        /* EVF 1280x852 */
        fill_scene_nv(g_host_dram + sy_off, g_host_dram + sc_off, EW, EH, EW, EW, 1, 92U);
        memset(prev_y, 0, EW * EH);
        for (uint8_t sty = 0U; sty <= Z8_HDF_STYLE_MAX; ++sty) {
            uint8_t spec = Z8_HDF_SPEC_PACK(Z8_HDF_STRONG, sty);
            memcpy(g_host_dram + ly_off, g_host_dram + sy_off, EW * EH);
            memcpy(g_host_dram + lc_off, g_host_dram + sc_off, EW * ECH);
            assert(z8_xm6_preview_hdf_nv12(&rt->xm6, Z8_XM6_MODE_AUTO,
                                           g_host_dram + ly_off, g_host_dram + lc_off,
                                           HOST_DRAM_DMA_BASE + ly_off, HOST_DRAM_DMA_BASE + lc_off,
                                           EW, EH, EW, EW, spec) == Z8_XM6_LIVE_OK);
            assert(z8_xm6_dma_slots(&rt->xm6)->hdf_in.style == sty);

            memcpy(arm_y, g_host_dram + sy_off, EW * EH);
            memcpy(arm_c, g_host_dram + sc_off, EW * ECH);
            assert(z8_hdf_live_nv12_1280_ex(arm_y, EW, arm_c, EW, EH, Z8_HDF_STRONG, sty, 0U, NULL, NULL, arm_ws, 524288U) == 0);
            assert(memcmp(arm_y, g_host_dram + ly_off, EW * EH) == 0);
            assert(memcmp(arm_c, g_host_dram + lc_off, EW * ECH) == 0);
            if (sty > 0U) assert(memcmp(arm_y, prev_y, EW * EH) != 0);
            memcpy(prev_y, arm_y, EW * EH);
        }

        free(arm_y); free(arm_c); free(prev_y);
        filmsim_host_free(arm_ws);
        atomic_store_explicit(&g_ctx_slot, NULL, memory_order_release);
        z8_xm6_release_ext_ws(&rt->xm6);
        filmsim_host_free(rt);
        mock_env_destroy(&env);
    }

    printf("  PASS (r)\n");
}

/* ============================================================================
 * Test Group (s): Built-in Clean-Room Procedural Default Grain & Card Override
 * ============================================================================ */

typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
    int            force_cancel;
} SynthCardMock;

static int synth_mock_open(void *opaque, const char *path, int *fd_out)
{
    SynthCardMock *m = (SynthCardMock *)opaque;
    (void)path;
    if (!m || !m->data) return -1;
    m->pos = 0U;
    *fd_out = 1;
    return 0;
}

static int synth_mock_read(void *opaque, int fd, void *buf, size_t bytes, size_t *got_out)
{
    SynthCardMock *m = (SynthCardMock *)opaque;
    (void)fd;
    if (!m || !m->data) return -1;
    size_t rem = (m->pos < m->len) ? (m->len - m->pos) : 0U;
    size_t n = (bytes < rem) ? bytes : rem;
    if (n > 0U) {
        memcpy(buf, m->data + m->pos, n);
        m->pos += n;
    }
    *got_out = n;
    return 0;
}

static int synth_mock_close(void *opaque, int fd)
{
    (void)opaque;
    (void)fd;
    return 0;
}

static int synth_mock_cancelled(void *opaque)
{
    SynthCardMock *m = (SynthCardMock *)opaque;
    return (m && m->force_cancel) ? 1 : 0;
}

static void test_group_s_builtin_cleanroom_grain(const uint8_t *card_override_raw)
{
    printf("[Test (s)] Built-in clean-room procedural default ZFG1 grain + optional card override...\n");

    uint8_t *buf = (uint8_t *)filmsim_host_alloc(FS_ZF_BUF_BYTES);
    uint8_t *buf2 = (uint8_t *)filmsim_host_alloc(FS_ZF_BUF_BYTES);
    z8_zf_grain_maps maps, maps2;

    /* (s1) Direct synthesis: exact ZFG1 format, deterministic, Gaussian RMS/kurtosis, s16_mul_safe */
    assert(z8_zf_grain_synth_default_bin(NULL, FS_ZF_BUF_BYTES, &maps) == Z8_ZF_GRAIN_E_ARGUMENT);
    assert(z8_zf_grain_synth_default_bin(buf, Z8_ZF_GRAIN_FILE_BYTES - 1U, &maps) == Z8_ZF_GRAIN_E_CAPACITY);
    assert(z8_zf_grain_synth_default_bin(buf + 1U, Z8_ZF_GRAIN_FILE_BYTES, &maps) == Z8_ZF_GRAIN_E_ALIGNMENT);
    assert(z8_zf_grain_synth_default_bin(buf, FS_ZF_BUF_BYTES, &maps) == Z8_ZF_GRAIN_OK);
    assert(z8_zf_grain_synth_default_bin(buf2, FS_ZF_BUF_BYTES, &maps2) == Z8_ZF_GRAIN_OK);
    assert(memcmp(buf, buf2, Z8_ZF_GRAIN_FILE_BYTES) == 0);
    assert(z8_zf_grain_validate_bin(buf, Z8_ZF_GRAIN_FILE_BYTES, &maps2) == Z8_ZF_GRAIN_OK);

    const int16_t *arr[2] = { maps.map0, maps.map1 };
    double rms_lo[2] = { 60.0, 90.0 };
    double rms_hi[2] = { 70.0, 105.0 };
    for (int k = 0; k < 2; ++k) {
        double sum = 0.0, sq = 0.0;
        int32_t max_abs = 0;
        for (uint32_t i = 0U; i < Z8_ZF_GRAIN_MAP_ELEMENTS; ++i) {
            int32_t v = arr[k][i];
            int32_t av = (v < 0) ? -v : v;
            if (av > max_abs) max_abs = av;
            sum += (double)v;
            sq += (double)v * (double)v;
        }
        double mean = sum / (double)Z8_ZF_GRAIN_MAP_ELEMENTS;
        double ms = sq / (double)Z8_ZF_GRAIN_MAP_ELEMENTS;
        double var = ms - mean * mean;
        double m4 = 0.0;
        for (uint32_t i = 0U; i < Z8_ZF_GRAIN_MAP_ELEMENTS; ++i) {
            double d = (double)arr[k][i] - mean;
            m4 += d * d * d * d;
        }
        double kurt = (m4 / (double)Z8_ZF_GRAIN_MAP_ELEMENTS) / (var * var);
        assert(mean > -0.5 && mean < 0.5);
        assert(ms >= rms_lo[k] * rms_lo[k] && ms <= rms_hi[k] * rms_hi[k]);
        assert(max_abs <= 511); /* Guaranteed fast NEON s16_mul_safe path */
        assert(kurt >= 2.4 && kurt <= 3.3); /* Smooth bell-curve Gaussian film grain */
    }

    /* (s2) Asset loader: missing card file -> clean-room default fallback; corrupt -> fallback;
     *      cancelled -> E_CANCELLED; valid card ZF_GRAIN.BIN -> exact card override! */
    z8_filmsim_zf_maps_box box;
    SynthCardMock mock;
    z8_filmsim_file_ops fops = {
        .opaque = &mock,
        .open_read = synth_mock_open,
        .read = synth_mock_read,
        .close = synth_mock_close,
        .cancelled = synth_mock_cancelled
    };

    /* Missing file -> built-in default */
    memset(&mock, 0, sizeof(mock));
    memset(buf2, 0xCC, FS_ZF_BUF_BYTES);
    assert(z8_filmsim_load_or_synth_zf_grain_bin(&fops, 'A', buf2, FS_ZF_BUF_BYTES, &box) == Z8_FS_ASSET_OK);
    assert(memcmp(buf2, buf, Z8_ZF_GRAIN_FILE_BYTES) == 0);

    /* Corrupt card file -> safe fallback to built-in default */
    uint8_t corrupt[Z8_ZF_GRAIN_FILE_BYTES];
    memcpy(corrupt, card_override_raw, sizeof(corrupt));
    corrupt[100] ^= 0xFFU; /* Break CRC32 */
    mock.data = corrupt;
    mock.len = sizeof(corrupt);
    memset(buf2, 0xCC, FS_ZF_BUF_BYTES);
    assert(z8_filmsim_load_or_synth_zf_grain_bin(&fops, 'A', buf2, FS_ZF_BUF_BYTES, &box) == Z8_FS_ASSET_OK);
    assert(memcmp(buf2, buf, Z8_ZF_GRAIN_FILE_BYTES) == 0);

    /* Cancelled -> returns E_CANCELLED immediately */
    mock.force_cancel = 1;
    assert(z8_filmsim_load_or_synth_zf_grain_bin(&fops, 'A', buf2, FS_ZF_BUF_BYTES, &box) == Z8_FS_ASSET_E_CANCELLED);
    mock.force_cancel = 0;

    /* Valid card ZF_GRAIN.BIN -> card override takes priority over built-in default */
    mock.data = card_override_raw;
    mock.len = Z8_ZF_GRAIN_FILE_BYTES;
    memset(buf2, 0xCC, FS_ZF_BUF_BYTES);
    assert(z8_filmsim_load_or_synth_zf_grain_bin(&fops, 'A', buf2, FS_ZF_BUF_BYTES, &box) == Z8_FS_ASSET_OK);
    assert(memcmp(buf2, card_override_raw, Z8_ZF_GRAIN_FILE_BYTES) == 0);
    assert(memcmp(buf2, buf, Z8_ZF_GRAIN_FILE_BYTES) != 0);

    /* (s3) End-to-end Live bake + XM6 Slot 39 vs ARM 0-diff parity on built-in default maps */
    uint8_t *ws = (uint8_t *)filmsim_host_alloc(Z8_ZF_GRAIN_WORKSPACE_BYTES);
    int8_t *tile = (int8_t *)filmsim_host_alloc(Z8_ZF_LIVE_TILE_BANK_BYTES);
    assert(z8_fs_stage_grain_live_bake(3U, 2U, Z8_ZF_GRAIN_BLUR_SHARP,
                                       &maps, 0x12345678ULL,
                                       tile, Z8_ZF_LIVE_TILE_BANK_BYTES,
                                       ws, Z8_ZF_GRAIN_WORKSPACE_BYTES) == Z8_FS_INT_OK);

    /* Verify still photo ARM vs XM6 Slot 39 0-diff on built-in clean-room ZFG1 (Intensity 3 & 6) */
    const uint32_t W = 128U, H = 128U;
    uint8_t *src_y = (uint8_t *)filmsim_host_alloc(W * H);
    uint8_t *arm_y = (uint8_t *)filmsim_host_alloc(W * H);
    uint8_t *xm6_y = (uint8_t *)filmsim_host_alloc(W * H);
    uint8_t *idm_ws = (uint8_t *)filmsim_host_alloc(XM6_ZF_IDM_WORKSPACE_BYTES);
    memset(src_y, 128, W * H);
    for (uint32_t inten = 3U; inten <= 6U; inten += 3U) {
        z8_zf_grain_preset pr = { (uint8_t)inten, 2U, Z8_ZF_GRAIN_BLUR_SHARP, 0U };
        z8_zf_grain_dsp_params dsp;
        assert(z8_zf_grain_resolve_preset(&pr, &dsp) == Z8_ZF_GRAIN_OK);
        z8_zf_grain_plane_job pjob;
        memset(&pjob, 0, sizeof(pjob));
        pjob.abi = Z8_ZF_GRAIN_ABI;
        pjob.maps = &maps;
        pjob.params = dsp;
        pjob.src_y = src_y; pjob.src_y_bytes = W * H; pjob.src_y_stride = W;
        pjob.dst_y = arm_y; pjob.dst_y_bytes = W * H; pjob.dst_y_stride = W;
        pjob.width = W; pjob.height = H;
        pjob.prng_seed = 0x5A380001U;
        assert(z8_zf_grain_process_plane(&pjob, ws, Z8_ZF_GRAIN_WORKSPACE_BYTES) == Z8_ZF_GRAIN_OK);

        TFilmGrainInputParam fin;
        TFilmGrainOutputParam fout;
        memset(&fin, 0, sizeof(fin));
        memset(&fout, 0, sizeof(fout));
        fin.src.plane_addr[0] = (uint64_t)(uintptr_t)src_y;
        fin.src.width = (int32_t)W; fin.src.height = (int32_t)H;
        fin.src.stride[0] = (int32_t)W;
        fin.src.format = XM6_ZF_FMT_Y_ONLY;
        fout = fin.src;
        fout.plane_addr[0] = (uint64_t)(uintptr_t)xm6_y;
        zf_grain_xm6_fill_preset(&fin, (uint8_t)inten, 2U, 0U, Z8_ZF_GRAIN_BLUR_SHARP,
                                 0x5A380001U,
                                 (uint64_t)(uintptr_t)maps.map0,
                                 (uint64_t)(uintptr_t)maps.map1);
        assert(zf_grain_xm6_run(&fin, &fout, idm_ws, XM6_ZF_IDM_WORKSPACE_BYTES, NULL) == 0);
        assert(memcmp(arm_y, xm6_y, W * H) == 0);
        /* Verify non-trivial midtone grain MS on flat gray 128 */
        double gsq = 0.0;
        for (uint32_t i = 0U; i < W * H; ++i) {
            double d = (double)arm_y[i] - 128.0;
            gsq += d * d;
        }
        double gms = gsq / (double)(W * H);
        assert(gms > 9.0 && gms < 1600.0);
    }

    filmsim_host_free(idm_ws);
    filmsim_host_free(xm6_y);
    filmsim_host_free(arm_y);
    filmsim_host_free(src_y);
    filmsim_host_free(tile);
    filmsim_host_free(ws);
    filmsim_host_free(buf2);
    filmsim_host_free(buf);
    printf("  PASS (s)\n");
}

/* ============================================================================
 * Test Group (t): HIF10 SDR-H / Unfused Grain / Core 0 Hold / Burst Pipeline /
 *                 Graceful Playback Drain & play_through_seq Clear
 * ============================================================================ */
typedef struct {
    const Z8Xm6BridgeOps *real_ops;
    uint32_t hdf_calls;
    uint32_t hdf_fused_calls;
    uint32_t grain_calls;
    uint32_t last_hdf_fmt;
    uint8_t  last_grain_red;
} Hif10SpyOps;

static Hif10SpyOps g_t_spy;

static int t_spy_hw_ready(const struct z8_xm6_bridge *b, uint8_t m)
{ return g_t_spy.real_ops->hw_ready(b, m); }
static int t_spy_check_iommu(const struct z8_xm6_bridge *b, uint64_t a, uint32_t n)
{ return g_t_spy.real_ops->check_iommu(b, a, n); }
static void t_spy_record_fb(struct z8_xm6_bridge *b, uint16_t e)
{ g_t_spy.real_ops->record_fallback(b, e); }
static uint32_t t_spy_fold_seed(uint64_t s)
{ return g_t_spy.real_ops->fold_grain_seed(s); }

static int t_spy_still_hdf(struct z8_xm6_bridge *b, uint8_t m,
                           uint64_t sy, uint64_t sc, uint64_t dy, uint64_t dc,
                           uint32_t w, uint32_t h, uint32_t ys, uint32_t cs,
                           uint32_t ysp, uint32_t csp, uint8_t lvl, uint32_t fmt, uint32_t *dt)
{
    (void)b; (void)m; (void)sy; (void)sc; (void)dy; (void)dc;
    (void)w; (void)h; (void)ys; (void)cs; (void)ysp; (void)csp; (void)lvl;
    g_t_spy.hdf_calls++;
    g_t_spy.last_hdf_fmt = fmt;
    if (dt) *dt = 1000U;
    return Z8_XM6_STILL_OK;
}

static int t_spy_still_hdf_fused(struct z8_xm6_bridge *b, uint8_t m,
                                 uint64_t sy, uint64_t sc, uint64_t dy, uint64_t dc,
                                 uint32_t w, uint32_t h, uint32_t ys, uint32_t cs,
                                 uint32_t ysp, uint32_t csp, uint8_t lvl, uint32_t fmt,
                                 uint8_t inten, uint8_t sz, uint8_t bm, uint8_t rr,
                                 uint32_t seed, const void *zf, uint32_t *dt)
{
    (void)b; (void)m; (void)sy; (void)sc; (void)dy; (void)dc;
    (void)w; (void)h; (void)ys; (void)cs; (void)ysp; (void)csp; (void)lvl; (void)fmt;
    (void)inten; (void)sz; (void)bm; (void)rr; (void)seed; (void)zf; (void)dt;
    g_t_spy.hdf_fused_calls++;
    return Z8_XM6_STILL_OK;
}

static int t_spy_still_grain(struct z8_xm6_bridge *b, uint8_t m,
                             uint64_t sy, uint64_t dy, uint32_t w, uint32_t h,
                             uint32_t ys, uint32_t ysp, uint8_t inten, uint8_t sz,
                             uint8_t bm, uint8_t rr, uint32_t seed, const void *zf, uint32_t *dt)
{
    (void)b; (void)m; (void)sy; (void)dy; (void)w; (void)h; (void)ys; (void)ysp;
    (void)inten; (void)sz; (void)bm; (void)seed; (void)zf;
    g_t_spy.grain_calls++;
    g_t_spy.last_grain_red = rr;
    if (dt) *dt = 800U;
    return Z8_XM6_STILL_OK;
}

typedef struct {
    struct z8_native_filmsim_photo *photo;
    uint64_t outer;
    uint32_t elapsed_ms;
    uint32_t retire_at_ms;
    int      retired;
    uint32_t cancel_at_retire;
} T2DrainState;

static T2DrainState g_t2_drain;

static void t2_sleep_retire_cb(uint32_t ms)
{
    g_t2_drain.elapsed_ms += ms;
    if (!g_t2_drain.retired && g_t2_drain.elapsed_ms >= g_t2_drain.retire_at_ms) {
        g_t2_drain.cancel_at_retire = __atomic_load_n(&g_t2_drain.photo->cancel, __ATOMIC_ACQUIRE);
        g_t2_drain.retired = 1;
        z8_nfsp_retire(g_t2_drain.photo, g_t2_drain.outer);
    }
}

typedef struct {
    struct z8_xm6_bridge *b;
    uint32_t submit_calls;
    uint32_t busy_ok_calls;
} T4Hif10SubmitCtx;

static T4Hif10SubmitCtx g_t4_sub;

static void t4_hif10_submit(void *ctx, Z8Xm6DspReq *req)
{
    (void)ctx;
    g_t4_sub.submit_calls++;
    if (__atomic_load_n(&g_t4_sub.b->xm6_busy, __ATOMIC_ACQUIRE) != 0U) {
        g_t4_sub.busy_ok_calls++;
    }
    req->dsp_status = 0U;
    req->callback(UINT32_C(0x42180003), req);
}

static void test_group_t_hif10_sdr_pb_burst_fixes(uint8_t *zf_raw, const z8_zf_grain_maps *zf_maps)
{
    printf("[Group t] HIF10 SDR-H / Unfused Grain / Core 0 Hold / Burst Pipeline / Graceful PB Drain...\n");
    MockXm6Env env;
    mock_env_init(&env);
    Z8Xm6HwOps hw = mock_hw_ops(&env);

    struct filmsim_runtime_context *rt = filmsim_ensure_context();
    assert(rt != NULL);
    z8_xm6_bridge_init(&rt->xm6, &hw);
    mock_env_bind_host_win(&env, 0x28U, rt, (uint32_t)sizeof(*rt), 0x41000000U);

    /* (t1) Burst Pipelining: s0=READY (active_engines=1) + s1=PENDING ->
     *      filmsim_photo_worker_step MUST immediately grade s1 -> READY with HDF! */
    {
        uint32_t w = 64U, h = 48U, yb = w * h;
        reset_host_dram_bump(&rt->xm6, 4U * yb);
        fill_scene_nv(g_host_dram, g_host_dram + yb, w, h, w, w, 0, 91U);
        fill_scene_nv(g_host_dram + 2U * yb, g_host_dram + 3U * yb, w, h, w, w, 0, 92U);

        PhotoPlaneSpec sp0 = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
            .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + yb,
            .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * yb
        };
        PhotoPlaneSpec sp1 = sp0;
        sp1.y_dma = HOST_DRAM_DMA_BASE + 2U * yb;
        sp1.c_dma = HOST_DRAM_DMA_BASE + 3U * yb;
        sp1.block_base = HOST_DRAM_DMA_BASE + 2U * yb;

        Z8FilmSimConfig cfg;
        z8_filmsim_cfg_default(&cfg);
        cfg.hdf_level = Z8_HDF_MEDIUM;
        cfg.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg, 1U);

        PhotoSim ps0, ps1;
        memset(&ps0, 0, sizeof(ps0)); ps0.xm6 = &rt->xm6; ps0.zf_maps = zf_maps; ps0.zf_raw_buf = zf_raw;
        psim_build_shot(&ps0, &sp0, 1U);
        memset(&ps1, 0, sizeof(ps1)); ps1.xm6 = &rt->xm6; ps1.zf_maps = zf_maps; ps1.zf_raw_buf = zf_raw;
        psim_build_shot(&ps1, &sp1, 1U);

        struct z8_nfsp_ops saved_ops0 = rt->photo.ops, saved_ops1 = rt->photo_slot1.ops;
        run_nfsp_shot(&rt->photo, &ps0, &cfg, 101U);
        rt->photo.active_engines = 1U; /* Shot 1 is mid-HW-encode in READY */

        struct z8_nfsp_ops ops1;
        memset(&ops1, 0, sizeof(ops1));
        ops1.read = psim_read; ops1.allocate = psim_alloc; ops1.release = psim_release;
        ops1.map_source = psim_map_source; ops1.clean = psim_clean; ops1.pool_valid = psim_pool_valid;
        ops1.yield = psim_yield; ops1.time_us = psim_time_us;
        ops1.acquire_assets = psim_acquire_assets; ops1.release_assets = psim_release_assets;
        ops1.context = &ps1;
        z8_nfsp_init(&rt->photo_slot1, &ops1);
        assert(z8_nfsp_begin(&rt->photo_slot1, ps1.ctx_addr, &cfg, 102U) == 1);
        z8_nfsp_wait_return(&rt->photo_slot1, ps1.outer_addr, 0x80000U, 1U);
        z8_nfsp_wait_return(&rt->photo_slot1, ps1.outer_addr, 0x40000U, 1U);
        z8_nfsp_wait_return(&rt->photo_slot1, ps1.outer_addr, 0x200000U, 1U);
        z8_nfsp_wait_return(&rt->photo_slot1, ps1.outer_addr, 0x40U, 1U);
        z8_nfsp_thumbnail_return(&rt->photo_slot1, ps1.outer_addr, 1U);
        uint64_t g1 = z8_nfsp_context_generation(&rt->photo_slot1, ps1.ctx_addr);
        assert(z8_nfsp_prepare_generation(&rt->photo_slot1, ps1.ctx_addr, g1, 100000U, 5000000U) == 1);
        assert(rt->photo_slot1.phase == Z8_NFSP_PENDING);

        /* Worker step MUST pipeline s1 -> READY immediately while s0 stays READY! */
        filmsim_photo_worker_step(rt);
        assert(rt->photo.phase == Z8_NFSP_READY && rt->photo.active_engines == 1U);
        assert(rt->photo_slot1.phase == Z8_NFSP_READY);
        assert((rt->photo_slot1.last_stages_applied & Z8_FS_STAGE_HDF) != 0U);

        rt->photo.active_engines = 0U;
        z8_nfsp_retire(&rt->photo, ps0.outer_addr);
        z8_nfsp_retire(&rt->photo_slot1, ps1.outer_addr);
        z8_nfsp_init(&rt->photo, &saved_ops0);
        z8_nfsp_init(&rt->photo_slot1, &saved_ops1);
    }

    /* (t2) Graceful Playback Drain (<= 600 ms) + Playback Exit clears play_through_seq */
    {
        uint32_t w = 64U, h = 48U, yb = w * h;
        reset_host_dram_bump(&rt->xm6, 2U * yb);
        fill_scene_nv(g_host_dram, g_host_dram + yb, w, h, w, w, 0, 93U);
        PhotoPlaneSpec sp = {
            .role = Z8_PHOTO_MAIN, .w = (uint16_t)w, .h = (uint16_t)h,
            .sw = (uint16_t)w, .sh = (uint16_t)h, .y_st = (uint16_t)w, .c_st = (uint16_t)w,
            .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + yb,
            .block_base = HOST_DRAM_DMA_BASE, .block_actual = 2U * yb
        };
        Z8FilmSimConfig cfg;
        z8_filmsim_cfg_default(&cfg);
        cfg.hdf_level = Z8_HDF_MEDIUM; cfg.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg, 2U);

        PhotoSim ps;
        memset(&ps, 0, sizeof(ps)); ps.xm6 = &rt->xm6; ps.zf_maps = zf_maps; ps.zf_raw_buf = zf_raw;
        psim_build_shot(&ps, &sp, 1U);

        /* (t2a) Shot retires at 40 ms -> playback_enter MUST NOT cancel_pool before retire! */
        struct z8_nfsp_ops saved_ops = rt->photo.ops;
        run_nfsp_shot(&rt->photo, &ps, &cfg, 201U);
        atomic_store_explicit(&rt->next_shot_seq, 201U, memory_order_release);
        memset(&g_t2_drain, 0, sizeof(g_t2_drain));
        g_t2_drain.photo = &rt->photo;
        g_t2_drain.outer = ps.outer_addr;
        g_t2_drain.retire_at_ms = 40U;
        g_host_sleep_cb = t2_sleep_retire_cb;
        filmsim_runtime_playback_enter();
        g_host_sleep_cb = NULL;
        assert(g_t2_drain.retired == 1 && g_t2_drain.cancel_at_retire == 0U);
        assert(rt->photo.phase == Z8_NFSP_IDLE && rt->photo.block_count == 0U);
        assert(atomic_load_explicit(&rt->play_through_seq, memory_order_acquire) == 201U);

        /* playback_exit MUST clear play_through_seq back to 0! */
        filmsim_runtime_playback_exit();
        assert(atomic_load_explicit(&rt->play_through_seq, memory_order_acquire) == 0U);

        /* (t2b) Stuck READY shot past 600 ms -> escalates cleanly to cancel_pool & reclaims Class 0x24 */
        reset_host_dram_bump(&rt->xm6, 2U * yb);
        run_nfsp_shot(&rt->photo, &ps, &cfg, 202U);
        atomic_store_explicit(&rt->next_shot_seq, 202U, memory_order_release);
        uint64_t t_before = g_plat_clock_us;
        filmsim_runtime_playback_enter();
        assert(g_plat_clock_us - t_before >= UINT64_C(600000));
        assert(rt->photo.phase == Z8_NFSP_BYPASS && rt->photo.block_count == 0U &&
               z8_nfsp_class24_busy(&rt->photo) == 0);
        z8_nfsp_retire(&rt->photo, ps.outer_addr);
        assert(rt->photo.phase == Z8_NFSP_IDLE);
        filmsim_runtime_playback_exit();
        assert(atomic_load_explicit(&rt->play_through_seq, memory_order_acquire) == 0U);
        z8_nfsp_init(&rt->photo, &saved_ops);
    }

    /* (t3) HIF10 Unfused HDF + Grain: 10-bit HIF10 MUST NEVER call still_hdf_fused,
     *      running Stage 1 still_hdf (HIF10_420) + Stage 2 still_grain (Y10_3IN4) on ALL planes! */
    {
        uint32_t mw = 96U, mh = 64U, m_st = 128U; /* z8_photo_hif10_min_stride(96) == 128 */
        uint32_t pw = 48U, ph = 32U, p_st = 64U;  /* z8_photo_hif10_min_stride(48) == 64 */
        uint32_t myb = m_st * mh, mcb = m_st * (mh >> 1);
        uint32_t pyb = p_st * ph, pcb = p_st * (ph >> 1);
        uint32_t p_off = (myb + mcb + 511U) & ~511U;
        uint32_t end_off = (p_off + pyb + pcb + 511U) & ~511U;
        reset_host_dram_bump(&rt->xm6, end_off);
        memset(g_host_dram, 0x40, end_off);

        PhotoPlaneSpec hspecs[2] = {
            { .role = Z8_PHOTO_MAIN, .w = (uint16_t)mw, .h = (uint16_t)mh,
              .sw = (uint16_t)mw, .sh = (uint16_t)mh, .y_st = (uint16_t)m_st, .c_st = (uint16_t)m_st,
              .y_dma = HOST_DRAM_DMA_BASE, .c_dma = HOST_DRAM_DMA_BASE + myb,
              .block_base = HOST_DRAM_DMA_BASE, .block_actual = end_off },
            { .role = Z8_PHOTO_PREVIEW, .w = (uint16_t)pw, .h = (uint16_t)ph,
              .sw = (uint16_t)pw, .sh = (uint16_t)ph, .y_st = (uint16_t)p_st, .c_st = (uint16_t)p_st,
              .y_dma = HOST_DRAM_DMA_BASE + p_off, .c_dma = HOST_DRAM_DMA_BASE + p_off + pyb,
              .block_base = HOST_DRAM_DMA_BASE, .block_actual = end_off }
        };
        PhotoSim phif;
        memset(&phif, 0, sizeof(phif));
        phif.xm6 = &rt->xm6; phif.zf_maps = zf_maps; phif.zf_raw_buf = zf_raw;
        psim_build_shot(&phif, hspecs, 2U);
        /* Convert both descriptors to 10-bit packed 3-in-4 HIF10 (format=2, layout=1) */
        pmem_put32(&phif, phif.meta_addr + 0x2fcU, 1U);
        pmem_put32(&phif, PHOTO_MEM_BASE + 0x3000U + 0x30U + 0U, 2U);
        pmem_put32(&phif, PHOTO_MEM_BASE + 0x3000U + 0x30U + 4U, 1U);
        pmem_put32(&phif, PHOTO_MEM_BASE + 0x3200U + 0x30U + 0U, 2U);
        pmem_put32(&phif, PHOTO_MEM_BASE + 0x3200U + 0x30U + 4U, 1U);

        Z8FilmSimConfig cfg;
        z8_filmsim_cfg_default(&cfg);
        cfg.hdf_level = Z8_HDF_STRONG;
        cfg.film_style = Z8_STYLE_NIKON_ZF;
        cfg.zf_intensity = 2U;
        cfg.zf_size = 1U; /* Small grain -> blur 3 (previously hit fused bug on HIF10!) */
        cfg.zf_blur_mode = Z8_ZF_BLUR_SHARP;
        cfg.xm6_mode = Z8_XM6_MODE_AUTO;
        z8_filmsim_cfg_finalize(&cfg, 3U);

        const Z8Xm6BridgeOps *orig_ops = rt->xm6.ops;
        memset(&g_t_spy, 0, sizeof(g_t_spy));
        g_t_spy.real_ops = orig_ops;
        Z8Xm6BridgeOps spy_ops = *orig_ops;
        spy_ops.hw_ready        = t_spy_hw_ready;
        spy_ops.check_iommu     = t_spy_check_iommu;
        spy_ops.record_fallback = t_spy_record_fb;
        spy_ops.fold_grain_seed = t_spy_fold_seed;
        spy_ops.still_hdf       = t_spy_still_hdf;
        spy_ops.still_hdf_fused = t_spy_still_hdf_fused;
        spy_ops.still_grain     = t_spy_still_grain;
        rt->xm6.ops = &spy_ops;

        struct z8_native_filmsim_photo ph_hif;
        run_nfsp_shot(&ph_hif, &phif, &cfg, 301U);
        rt->xm6.ops = orig_ops;

        assert(g_t_spy.hdf_fused_calls == 0U && "HIF10 MUST NOT use broken fused blur==3 path!");
        assert(g_t_spy.hdf_calls == 2U && g_t_spy.last_hdf_fmt == Z8_XM6_FMT_HIF10_420);
        assert(g_t_spy.grain_calls == 2U && (g_t_spy.last_grain_red & Z8_XM6_ZF_GRAIN_REDUCED_HIF10) != 0U);
        assert((ph_hif.last_stages_applied & (Z8_FS_STAGE_HDF | Z8_FS_STAGE_GRAIN)) ==
               (Z8_FS_STAGE_HDF | Z8_FS_STAGE_GRAIN));
        z8_nfsp_retire(&ph_hif, phif.outer_addr);
    }

    /* (t4) HIF10 Continuous Core 0 Hold under SDR Layer 0 / LiveWorker waiters>0 contention:
     *      multi-strip HIF10 HDF + Grain hold Core 0 continuously (0 inter-strip yields, 0% bypass)! */
    {
        uint32_t w = 3072U, h = 640U; /* 1.97M px > 1.5M -> multi-strip path! */
        uint32_t st = z8_photo_hif10_min_stride(w); /* 4096 B (64B aligned) */
        uint32_t yb = st * h;           /* 2,621,440 B */
        uint32_t cb = st * (h >> 1);    /* 1,310,720 B */
        uint32_t dst_y_off = yb + cb;
        uint32_t dst_c_off = dst_y_off + yb;
        uint32_t bump = (dst_c_off + cb + 511U) & ~511U; /* ~7.86 MiB < 16 MiB */
        reset_host_dram_bump(&rt->xm6, bump);
        memset(g_host_dram, 0x33, bump);

        Z8Xm6HwOps hw_hif = hw;
        hw_hif.async_submit = t4_hif10_submit;
        z8_xm6_bridge_set_hw_ops(&rt->xm6, &hw_hif);

        /* Simulate concurrent SDR Layer 0 / LiveWorker waiting on Core 0 throughout multi-strip! */
        __atomic_store_n(&rt->xm6.waiters, 1U, __ATOMIC_RELEASE);
        rt->xm6.still_interleave_yields = 0U;
        rt->xm6.fallback_cnt = 0U;
        memset(&g_t4_sub, 0, sizeof(g_t4_sub));
        g_t4_sub.b = &rt->xm6;

        assert(z8_xm6_still_hdf(&rt->xm6, Z8_XM6_MODE_AUTO,
                                HOST_DRAM_DMA_BASE, HOST_DRAM_DMA_BASE + yb,
                                HOST_DRAM_DMA_BASE + dst_y_off, HOST_DRAM_DMA_BASE + dst_c_off,
                                w, h, st, st, yb, cb,
                                Z8_HDF_MEDIUM, Z8_XM6_FMT_HIF10_420, NULL) == Z8_XM6_STILL_OK);
        assert(g_t4_sub.submit_calls >= 3U && g_t4_sub.busy_ok_calls == g_t4_sub.submit_calls);
        assert(rt->xm6.still_interleave_yields == 0U && "HIF10 HDF MUST hold Core 0 without yielding!");
        assert(rt->xm6.xm6_busy == 0U && rt->xm6.still_in_flight == 0U && rt->xm6.fallback_cnt == 0U);

        memset(&g_t4_sub, 0, sizeof(g_t4_sub));
        g_t4_sub.b = &rt->xm6;
        assert(z8_xm6_still_grain(&rt->xm6, Z8_XM6_MODE_AUTO,
                                  HOST_DRAM_DMA_BASE + dst_y_off, HOST_DRAM_DMA_BASE + dst_y_off,
                                  w, h, st, yb, 4U, 2U, Z8_ZF_BLUR_SHARP,
                                  Z8_XM6_ZF_GRAIN_REDUCED_HIF10, 777U, zf_raw, NULL) == Z8_XM6_STILL_OK);
        assert(g_t4_sub.submit_calls >= 2U && g_t4_sub.busy_ok_calls == g_t4_sub.submit_calls);
        assert(rt->xm6.still_interleave_yields == 0U && "HIF10 Grain MUST hold Core 0 without yielding!");
        assert(rt->xm6.xm6_busy == 0U && rt->xm6.still_in_flight == 0U && rt->xm6.fallback_cnt == 0U);
        __atomic_store_n(&rt->xm6.waiters, 0U, __ATOMIC_RELEASE);
        z8_xm6_bridge_set_hw_ops(&rt->xm6, &hw);
    }

    (void)z8_xm6_release_ext_ws(&rt->xm6);
    if (rt->hda_engine) { filmsim_host_free(rt->hda_engine); rt->hda_engine = NULL; }
    if (rt->live_stack) { filmsim_host_free(rt->live_stack); rt->live_stack = NULL; }
    if (rt->photo_stack) { filmsim_host_free(rt->photo_stack); rt->photo_stack = NULL; }
    atomic_store(live_ui_filmsim_context_slot(), NULL);
    if (rt->zf_grain_buf) { filmsim_host_free(rt->zf_grain_buf); rt->zf_grain_buf = NULL; }
    filmsim_host_free(rt);
    mock_env_destroy(&env);
    printf("  PASS (t)\n");
}

int main(void)
{
    {
        struct filmsim_runtime_context t;
        memset(&t, 0, sizeof(t));
        struct z8_native_filmsim_photo *p = &t.photo_slot1;
        /* When sibling s0 is actively in PROCESS (using CPU2/XM6), s1 MUST remain serialized in PENDING. */
        t.photo.phase = Z8_NFSP_PROCESS;
        t.photo.committed = 1;
        t.photo.active_engines = 1;
        p->phase = Z8_NFSP_PENDING;
        p->cfg.hdf_level = 2;
        p->generation = 33;
        p->shot_seq = 8;
        for (int i = 0; i < 40; i++) filmsim_photo_worker_step(&t);
        assert(!z8_nfsp_poll_generation(p, 33));
        assert(!z8_nfsp_yield_pending_hdf(p, 32, 8, 0));
        assert(!z8_nfsp_yield_pending_hdf(p, 33, 7, 0));
        p->source_gate = 1;
        assert(!z8_nfsp_yield_pending_hdf(p, 33, 8, 1));
        p->source_gate = 0;
        p->cfg.hdf_level = 0;
        assert(!z8_nfsp_yield_pending_hdf(p, 33, 8, 1));
        p->cfg.hdf_level = 2;
        assert(z8_nfsp_yield_pending_hdf(p, 33, 8, 0));
        assert(z8_nfsp_poll_generation(p, 33));
        assert(t.photo.phase == Z8_NFSP_PROCESS && t.photo.active_engines == 1);
        assert(p->phase == Z8_NFSP_BYPASS && p->photos_bypassed == 1);
        assert(!z8_nfsp_yield_pending_hdf(p, 33, 8, 1));
        p->phase = Z8_NFSP_COPY;
        assert(!z8_nfsp_yield_pending_hdf(p, 33, 8, 1));
        p->phase = Z8_NFSP_PENDING;
        p->source_gate = 0;
        p->reason = 0;
        p->source_reads_done = 0;
        p->generation = 34;
        assert(z8_nfsp_yield_pending_hdf(p, 34, 0, 1));
        assert(p->reason == Z8_NFSP_TIMEOUT && p->photos_bypassed == 2);
        puts("PASS HDF PROCESS + PENDING, playback, blocked deadline, stale generation and pins");
    }
    assert(posix_memalign((void **)&g_host_dram, 512U, HOST_DRAM_SIZE) == 0);
    memset(g_host_dram, 0, HOST_DRAM_SIZE);

    uint8_t *zf_raw = (uint8_t *)filmsim_host_alloc(FS_ZF_BUF_BYTES);
    z8_zf_grain_maps zf_maps;
    load_real_zf_grain(zf_raw, &zf_maps);

    test_group_a_hw_gate_and_qemu_fallback(zf_raw, &zf_maps);
    test_group_b_iommu_and_dcache(zf_raw, &zf_maps);
    test_group_c_timeout_cancel_breaker_reset(zf_raw, &zf_maps);
    test_group_d_still_hdf_grain_0diff(zf_raw, &zf_maps);
    test_group_e_live_mode2_hdf_0diff();
    test_group_f_xm6_diag(zf_raw);
    test_group_g_silicon_hardening();
    test_group_h_v71r7_r4_deliverables(zf_raw, &zf_maps);
    test_group_i_v71r7_r7_fluency_fixes(zf_raw, &zf_maps);
    test_group_j_v71r8_async_xm6_and_fused_tee(zf_raw);
    test_group_k_v71r9_still_wait_and_fresh_lbuf(zf_raw, &zf_maps);
    test_group_l_v71r10_evf_post_grain_tee_and_grace(zf_raw, &zf_maps);
    test_group_m_v71r12_fused_grain_tee_and_30fps_throttle(zf_raw, &zf_maps);
    test_group_n_v71r13_perf_and_cadence_fixes(zf_raw, &zf_maps);
    test_group_o_v71r17_pool_suspend_and_quarantine(zf_raw, &zf_maps);
    test_group_p_v71r19_interleave_fused_mirror(zf_raw, &zf_maps);
    test_group_q_v71r26_dynamic_grain_and_live_sizes(&zf_maps);
    test_group_r_v71r27_hdf_3styles(zf_raw, &zf_maps);
    test_group_s_builtin_cleanroom_grain(zf_raw);
    test_group_t_hif10_sdr_pb_burst_fixes(zf_raw, &zf_maps);

    /* C 4.71 ABI & Isolation Check: HIF1 tap @ +0x198 MUST NOT overwrite hda_engine @ +0x1020 */
    {
        struct filmsim_runtime_context *rt = filmsim_ensure_context();
        assert(rt != NULL);
        Z8HdfAsyncEngine *orig_hda = rt->hda_engine;
        Z8HdfAsyncEngine dummy_hda;
        Z8HdfAsyncOps dummy_ops;
        memset(&dummy_ops, 0, sizeof(dummy_ops));
        z8_hdf_async_init(&dummy_hda, &dummy_ops);
        rt->hda_engine = &dummy_hda;
        assert(filmsim_async_get(rt) == &dummy_hda);
        uint8_t y32[32], uv32[32];
        memset(y32, 0x5A, sizeof(y32));
        memset(uv32, 0xA5, sizeof(uv32));
        filmsim_runtime_record_hif_tap(8256u, 5504u, y32, uv32);
        assert(filmsim_async_get(rt) == &dummy_hda);
        /* Verify reserved_lut3d_abi[0] was NEVER touched and HIF1 landed in dedicated tap slot */
        assert(rt->reserved_lut3d_abi[0] == 0u);
        uint32_t tap_magic = 0u, tap_wh = 0u;
        memcpy(&tap_magic, filmsim_host_hif_tap_ptr(), 4u);
        memcpy(&tap_wh, (const uint8_t *)filmsim_host_hif_tap_ptr() + 4u, 4u);
        assert(tap_magic == UINT32_C(0x31464948));
        assert(tap_wh == ((8256u << 16) | 5504u));
        /* Verify HDA1 quarantined slot sets bit 7 (0x80) in pool_suspend mask while NFSP owns bits 0..1 */
        dummy_hda.slots[0].blk.handle = &dummy_hda;
        dummy_hda.slots[0].state = Z8_HDA_SLOT_QUARANTINED;
        dummy_hda.slots[0].quarantined = 1u;
        uint32_t m_q = filmsim_runtime_pool_suspend();
        assert((m_q & 0x80u) != 0u);
        rt->hda_engine = orig_hda;
        filmsim_runtime_pool_resume();
        if (orig_hda) { filmsim_host_free(orig_hda); rt->hda_engine = NULL; }
        if (rt->live_stack) { filmsim_host_free(rt->live_stack); rt->live_stack = NULL; }
        if (rt->photo_stack) { filmsim_host_free(rt->photo_stack); rt->photo_stack = NULL; }
        atomic_store(live_ui_filmsim_context_slot(), NULL);
        filmsim_host_free(rt);
        printf("  PASS: C 4.71 HIF1 tap (+0x198) vs hda_engine (+0x1020) isolation + dual pool_suspend mask!\n");
    }

    filmsim_host_free(zf_raw);
    free(g_host_dram);

    printf("\n=== ALL 19 XM6 BRIDGE + V71.7-r27 + CLEAN-ROOM GRAIN TEST GROUPS (a..s) PASSED (0-DIFF, ASan+UBSan CLEAN) ===\n");
    return 0;
}

int z8_fs_plat_alloc_class24_reserved(uint32_t bytes, uint32_t reserve, struct z8_nfsp_allocation *out)
{
    if ((uint64_t)g_host_dram_bump + ((bytes + 511ULL) & ~511ULL) + reserve > HOST_DRAM_SIZE)
        return 0;
    return z8_fs_plat_alloc_class24(bytes, out);
}
