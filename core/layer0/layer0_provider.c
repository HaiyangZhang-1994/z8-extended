/* SPDX-License-Identifier: GPL-3.0-only */
/* V71.7 Display Layer 0 WYSIWYG Preview (LUT + Ricoh HDF + Nikon Zf Grain),
 * HangFix V69 pool_suspend/pool_resume, and POWER_OFF_SYNC/POWER_CANCEL_SYNC.
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only), ZERO .data/.bss.
 * All mutable runtime state lives inside heap-allocated Layer0Ctx anchored at
 * v71r7_anchor()->layer0_ctx (DRAM 0xA11640000).
 */
#include "layer0_provider.h"

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#ifdef V71R7_HOST_TEST
#include <string.h>
#else
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
#endif

#define V71R7_LAYER0_CTX_MAGIC UINT32_C(0x4C305637) /* "L0V7" */
#define RECT(x, y, r, b) \
    ((uint64_t)(x) | ((uint64_t)(y) << 16) | ((uint64_t)(r) << 32) | ((uint64_t)(b) << 48))

/* Weak fallback for single-pass Live->LCD shared graded frame consumer.
 * Overridden by strong definition in filmsim_runtime.c (unified EL1 link) and
 * mockable in standalone host tests. */
__attribute__((weak))
int filmsim_live_try_copy_graded_lcd(uint32_t w, uint32_t h,
                                     uint32_t lut_gen, uint8_t hdf_level,
                                     uint32_t max_age_us,
                                     uint32_t last_seq,
                                     uint8_t *dst_y, uint8_t *dst_uv,
                                     uint32_t dst_stride,
                                     uint32_t *out_stages_applied,
                                     uint32_t *out_seq,
                                     uint64_t *out_age_us)
{
    (void)w;
    (void)h;
    (void)lut_gen;
    (void)hdf_level;
    (void)max_age_us;
    (void)last_seq;
    (void)dst_y;
    (void)dst_uv;
    (void)dst_stride;
    if (out_stages_applied) {
        *out_stages_applied = 0U;
    }
    if (out_seq) {
        *out_seq = 0U;
    }
    if (out_age_us) {
        *out_age_us = 0U;
    }
    return 0;
}

/* Weak fallbacks for V71.7-r7/r8 Reverse Layer0->Live feed & NEON plane copy
 * (overridden strongly by filmsim_runtime.c & lut_core in unified EL1 link; mockable on host). */
typedef struct {
    uint8_t *dst_y;
    uint8_t *dst_uv;
    uint64_t now_us;
    uint32_t uv_off;
    uint32_t ver;
    int32_t  slot;
    uint32_t active;
} FsLayer0LivePush;

__attribute__((weak))
int filmsim_runtime_live_push_layer0_nv12(const uint8_t *y, const uint8_t *uv,
                                          uint32_t w, uint32_t h,
                                          uint32_t y_stride, uint32_t uv_stride,
                                          uint64_t capture_us,
                                          uint32_t lut_gen, uint8_t hdf_level)
{
    (void)y; (void)uv; (void)w; (void)h; (void)y_stride; (void)uv_stride;
    (void)capture_us; (void)lut_gen; (void)hdf_level;
    return 0;
}

__attribute__((weak))
int filmsim_runtime_live_begin_layer0_push(uint32_t w, uint32_t h,
                                           uint32_t lut_gen, uint8_t hdf_level,
                                           FsLayer0LivePush *out)
{
    (void)w; (void)h; (void)lut_gen; (void)hdf_level;
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    return 0;
}

__attribute__((weak))
void filmsim_runtime_live_commit_layer0_push(FsLayer0LivePush *tok,
                                             uint32_t w, uint32_t h,
                                             uint64_t capture_us,
                                             uint32_t lut_gen, uint8_t hdf_level,
                                             int ok)
{
    (void)tok; (void)w; (void)h; (void)capture_us;
    (void)lut_gen; (void)hdf_level; (void)ok;
}

__attribute__((weak))
void filmsim_runtime_live_copy_nv12_smp(uint8_t *dst_y, uint8_t *dst_uv,
                                        const uint8_t *src_y, const uint8_t *src_uv,
                                        uint32_t w, uint32_t h,
                                        uint32_t y_stride, uint32_t uv_stride)
{
    (void)dst_y; (void)dst_uv; (void)src_y; (void)src_uv;
    (void)w; (void)h; (void)y_stride; (void)uv_stride;
}

__attribute__((weak)) int filmsim_runtime_live_layer0_feed_active(void) { return 0; }
__attribute__((weak)) int filmsim_runtime_live_independent_active(void) { return 0; }
__attribute__((weak)) int filmsim_runtime_xm6_still_in_flight(void) { return 0; }
__attribute__((weak)) int filmsim_runtime_photo_active(void) { return 0; }
__attribute__((weak)) void z8_faceprio_layer0_tap_c(uint32_t route, const void *pkt) {
    (void)route;
    (void)pkt;
}
__attribute__((weak)) void z8_faceprio_layer0_tap_sync_c(uint32_t route, const void *pkt,
                                                         int has_stamp, uint64_t source_stamp,
                                                         uint64_t enqueue_us) {
    (void)route; (void)pkt; (void)has_stamp; (void)source_stamp; (void)enqueue_us;
}

/* Weak fallbacks for SMP helper telemetry when linked standalone without smp.c. */
__attribute__((weak)) uint32_t v71r7_smp_online_helpers(void) { return 0U; }
__attribute__((weak)) void v71r7_smp_get_helper_sentinels(uint32_t out[3])
{
    if (out) {
        out[0] = 0U;
        out[1] = 0U;
        out[2] = 0U;
    }
}

/* V71.7-r11 shared ABI with work/lut_core/lut_runtime.c (chunked 4 MiB direct LUT builder). */
extern int v71r7_lut_build_direct_4mib_rows(uint32_t *table_4mib, uint32_t expected_gen,
                                            uint32_t first_cr, uint32_t end_cr, int use_smp);

#ifndef LAYER0_DEFAULT_DISPLAY_MODE
#define LAYER0_DEFAULT_DISPLAY_MODE 1U
#endif
#ifndef LAYER0_DEFAULT_COPY_MODE
#define LAYER0_DEFAULT_COPY_MODE 2U
#endif
#ifndef LAYER0_DEFAULT_SOURCE_LAG
#define LAYER0_DEFAULT_SOURCE_LAG 1U
#endif

_Static_assert(LAYER0_DEFAULT_DISPLAY_MODE == 0U || LAYER0_DEFAULT_DISPLAY_MODE == 1U,
               "display mode must be 0 or 1");
_Static_assert(LAYER0_DEFAULT_COPY_MODE <= 2U, "copy mode must be 0, 1 or 2");
_Static_assert(LAYER0_DEFAULT_SOURCE_LAG <= 2U, "source lag must be 0, 1 or 2");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2 && ATOMIC_LLONG_LOCK_FREE == 2,
               "lock-free hook counters and metadata");

enum {
    HISTORY = 8U,
    STEP_BURST_MS = 220U,
    STEP_MAX_FRAMES = 12U,
    STEP_IDLE_MS = 40U,
    COOP_SLICE_US = 48000U,
    LCD_NEON_STEP_MS = 250U,
    LCD_NEON_STEP_FRAMES = 16U,
    LCD_NEON_FRAME_INTERVAL_MS = 6U,
    EVF_NEON_STEP_MS = 10000U,
    EVF_NEON_STEP_FRAMES = 600U,
    LCD_HW_BANK_LIMIT = 3U,
    POOL_LOCK_WAIT_MS = 2U
};

enum {
    BANKS = PHOTO_WORKSPACE_PREVIEW_BANKS,
    BANK_BYTES = PHOTO_WORKSPACE_PREVIEW_BANK_BYTES,
    CACHE_OFFSET = BANK_BYTES,
    REAR_CACHE = PHOTO_WORKSPACE_PREVIEW_CACHE_BYTES,
    GRADED_OFFSET = CACHE_OFFSET + REAR_CACHE,
    WORK_BYTES = PHOTO_WORKSPACE_PREVIEW_BYTES,
    REAR_W = 1024U,
    REAR_H = 682U,
    LCD_Y_BYTES = REAR_W * REAR_H,
    EVF_W = 1280U,
    EVF_H = 852U,
    EVF_CANVAS_H = 960U,
    SOURCE_UV_OFFSET = 0x12c000U,
    SOURCE_BLOCK_BYTES = 0x1c2000U,
    SOURCE_MAX_AGE_MS = 250U,
    COPY_CHUNK_CACHED_ROWS = 432U,
    COPY_CHUNK_UNCACHED_ROWS = 16U,
    BAKED_LUT_OFFSET = V71R7_LAYER0_HDF_SCRATCH_BYTES,
    BAKED_LUT_BYTES = 64U * 64U * 33U * 4U,
    CACHE_CLEAR_CHUNK = 256U * 1024U,
    POOL_MAX_RECORDS = 64U,
    POOL_NODE_BYTES = 0x18U,
    DISP_STATE = 0xc60U,
    LAYER0_ENABLED = 0x248U,
    LAYER0_SHADOW_FLAG = 0x44U,
    DISPLAY_UPDATE_ENABLED = 0x2efU,
    DISP_CROP_ORIGIN = 0x2fcU,
    DISP_CACHE_DESC = 0xc78U,
    DESC_Y = 0x110U,
    DESC_UV = 0x118U,
    MAX_AGE_MS = 2000U,
    STOP_DRAIN_MS = 400U,
    POOL_SUSPEND_DRAIN_MS = 500U,
    POWER_DRAIN_MS = 100U,
    POWER_DRAIN_TICKS = 100U,
    POWER_FRAME_DRAIN_MS = 500U,
    POWER_OFF_SYNC = 10U,
    POWER_CANCEL_SYNC = 11U
};

_Static_assert(GRADED_OFFSET + BANKS * BANK_BYTES == WORK_BYTES && WORK_BYTES == 0xe8c000U &&
               WORK_BYTES <= PHOTO_WORKSPACE_MAX_BYTES, "workspace layout");
_Static_assert(LCD_Y_BYTES == 698368U && EVF_W * EVF_CANVAS_H == SOURCE_UV_OFFSET &&
               BANK_BYTES == SOURCE_BLOCK_BYTES && !(LCD_Y_BYTES % 128U) && !(EVF_W * EVF_H % 128U),
               "plane dimensions and cache line alignment");
_Static_assert(V71R7_LAYER0_HDF_SCRATCH_BYTES <= BANK_BYTES,
               "stage bank holds 512 KiB HDF scratch");
_Static_assert(BAKED_LUT_OFFSET + BAKED_LUT_BYTES <= BANK_BYTES,
               "stage bank holds 512 KiB HDF scratch + 528 KiB baked YCbCr LUT");

enum {
    LCD = 0U,
    EVF = 1U,
    NO_ROUTE = 2U,
    ROUTE_MASK = 3U,
    ASPECT_16X9 = 4U,
    ROUTE_STATE_MASK = 7U,
    ROUTE_EPOCH = 8U
};

typedef struct {
    uint32_t route, device, width, height, canvas, active_y_bytes, private_uv_offset;
    uint64_t bounds;
} Geometry;

/* Strictly read-only geometry table (.rodata, 0 mutable globals):
 *   [0] LCD 3:2  (1024x682 @ (0,0..1024,682))
 *   [1] EVF 3:2  (1280x852 @ (0,54..1280,906))
 *   [2] LCD 16:9 (1024x576 @ (0,54..1024,630))
 *   [3] EVF 16:9 (1280x720 @ (0,120..1280,840)) */
static const Geometry geometry[4] = {
    [0] = {0U, 0U, REAR_W, REAR_H, REAR_W | (REAR_H << 16), LCD_Y_BYTES, LCD_Y_BYTES,
           RECT(0, 0, REAR_W, REAR_H)},
    [1] = {3U, 2U, EVF_W, EVF_H, EVF_W | (EVF_CANVAS_H << 16), EVF_W * EVF_H, SOURCE_UV_OFFSET,
           RECT(0, 54, EVF_W, 54 + EVF_H)},
    [2] = {0U, 0U, REAR_W, 576U, REAR_W | (REAR_H << 16), REAR_W * 576U, REAR_W * 576U,
           RECT(0, 54, REAR_W, 630)},
    [3] = {3U, 2U, EVF_W, 720U, EVF_W | (EVF_CANVAS_H << 16), EVF_W * 720U, SOURCE_UV_OFFSET,
           RECT(0, 120, EVF_W, 840)}
};

static inline unsigned l0_geom_idx(uint32_t ticket)
{
    return (ticket & 1U) | ((ticket & ASPECT_16X9) >> 1);
}

static inline const Geometry *l0_geom(uint32_t ticket)
{
    return &geometry[l0_geom_idx(ticket)];
}

/* Verified-clean stock ROM BL hook descriptors (.rodata). */
const V71r7HookSpec v71r7_layer0_hook_specs[6] = {
    {0x40E9A540U, 0x40CD7AD8U, 0x97F8F566U, 0U}, /* Enqueue */
    {0x40CD862CU, 0x402B6D88U, 0x97D779D7U, 1U}, /* Display swap */
    {0x40CD72A4U, 0x40CD9640U, 0x940008E7U, 2U}, /* LCD VSync */
    {0x40CD72D4U, 0x40CD9640U, 0x940008DBU, 3U}, /* EVF VSync */
    {0x40D67328U, 0x40D60E94U, 0x97FFE6DBU, 4U}, /* POWER_CANCEL_SYNC (w0=11) */
    {0x40D67340U, 0x40D60E94U, 0x97FFE6D5U, 5U}  /* POWER_OFF_SYNC (w0=10) */
};

enum BankState {
    BANK_FREE = 0U,
    BANK_WORKING = 1U,
    BANK_READY = 2U,
    BANK_IN_HW = 3U,
    BANK_RETIRING = 4U,
    BANK_QUARANTINED = 5U
};

enum { REAR_HUNG_DMA = 0x101U };

typedef struct {
    _Atomic uint64_t seq;
    _Atomic uintptr_t y, uv;
    _Atomic uint64_t stamp, captured_ms, captured_tick;
    _Atomic uint32_t ticket;
} FrameMeta;

typedef struct {
    uint64_t y_lo_l, y_lo_r, uv_lo_l, uv_lo_r;
    uintptr_t src_y, src_uv;
    const FrameMeta *src_slot;
    uint32_t seed;
    uint8_t valid;
} SpotPreSample;

typedef struct {
    uint8_t *cpu;
    uint64_t captured_ms, captured_tick, stamp, generation;
    uint32_t copy_mode, ticket;
    uint8_t use_stnp;
    SpotPreSample pre_spot;
} Stage;

typedef struct {
    _Atomic uint32_t state;
    _Atomic uint32_t ticket;
    _Atomic uint64_t generation;
    uintptr_t raw_y, cpu_y;
    uint64_t captured_ms, captured_tick, replaced_at_vsync, replaced_at_ms, replaced_other_vsync;
} Bank;

typedef struct {
    FrameMeta history[HISTORY];
    _Atomic uint64_t history_head;
    uint64_t history_next, last_tried_gen;
    /* Owned by display_claim. VSync seq advances in the VSync hook. */
    uint64_t last_off_vsync, last_present_tick, presented_generation, jpeg_kept_ms;
    uint32_t off_streak, baseline_seen, last_present_ticket, last_present_vsync_lo;
} RouteState;

typedef struct {
    uintptr_t record, owner;
    uint32_t slot;
} PoolOwner;

typedef struct {
    uintptr_t y, uv;
    const FrameMeta *slot;
} SourcePlanes;

/* Heap-allocated Layer 0 provider context (anchored at v71r7_anchor()->layer0_ctx). */
typedef struct {
    uint32_t magic;
    uint32_t size;

    Layer0Metrics metrics;
    _Atomic uint32_t pool_lock_waits;
    _Atomic uint32_t pool_lock_wait_ok;
    RearPowerMetrics power;
    Layer0Evidence evidence;

    _Atomic uint32_t busy;
    _Atomic uint32_t display_claim;
    _Atomic uint32_t power_closing;
    _Atomic uint32_t pool_suspended;
    _Atomic uint32_t stop_lifecycle;
    _Atomic uint32_t ticket;
    _Atomic uint32_t layout_ticket;
    _Atomic uint32_t quarantine_mask;
    _Atomic uint32_t io_epoch;

    /* Activation state (LUT + FilmSim WYSIWYG HDF/Grain). */
    _Atomic uint32_t lut_active;
    _Atomic uint32_t lut_generation;
    _Atomic uint32_t cache_invalidate_req;
    _Atomic uint32_t cache_ready_gen;
    _Atomic uint32_t baked_ready_gen;
    _Atomic uint32_t cache_readers;
    _Atomic uint32_t push_wysiwyg_hdf;
    _Atomic uint32_t push_wysiwyg_grain;
    _Atomic uint32_t push_wysiwyg_ver;
    _Atomic uint32_t last_stages_applied;

    uint32_t cached_banks;       /* Owned by display_claim */
    uint32_t cache_ready;
    uint32_t cache_lut_gen;
    uint32_t baked_lut_gen;
    uint64_t last_evf_paced_vsync;
    uint32_t last_logged_stages;
    uint32_t last_logged_route;
    uint32_t last_reused_live_seq;
    uint64_t last_lcd_capture_ms;
    uint64_t last_neon_frame_ms;
    uint64_t evf_slice_start;
    uint64_t stop_started_ms;
    uint32_t closing;
    uint32_t stop_started;
    uint32_t load_error;

    /* Registered FilmSim WYSIWYG provider callbacks (protected by ops_seqlock). */
    _Atomic uint32_t ops_seqlock;
    uint32_t ops_registered;
    V71r7WysiwygOps wysiwyg_ops;

    PhotoWorkspace pool;
    PhotoWorkspaceView view;
    uint8_t *stage_cpu;

    RouteState route[NO_ROUTE];
    Bank bank[BANKS];

    /* V71.7-r8 EVF uniform 30/60 fps pacing hysteresis (offsets 11424..11439 frozen for r9probe). */
    uint32_t evf_ema_frame_us;
    uint8_t  evf_slow_streak;
    uint8_t  evf_fast_streak;
    uint8_t  evf_pace_30;       /* 0=60fps, 1=30fps locked, 2=probe60 (0.5s trial) */
    uint8_t  evf_pace_pad;
    uint32_t evf_pace_ticket;
    uint32_t evf_pace_reserved; /* Explicit 4B pad keeping tail fields strictly at offset >= 11440 */

    /* V71.7-r11/r13 EVF 30/60 window & lag=0 pre-publish tear-guard telemetry.
     * Note (V71.7-r13): evf_win_sub_start (frozen offset 11456) stores s->metrics.grades
     * at window start so pacing measures true worker throughput, not display-hook drops. */
    uint64_t evf_win_start_ms;
    uint64_t evf_win_src_head;
    uint32_t evf_win_sub_start;
    uint32_t evf_win_aborts_start;
    uint64_t evf_pace_enter_ms;
    uint32_t evf_pace_skips;
    uint32_t evf_pace_switches;
    uint32_t lag0_tear_drops;
    uint32_t lag0_recycled_skips;
    uint64_t evf_last_skip_gen;

    /* V71.7-r12/r15 EVF pacing exponential backoff, probe60 warmup, failure & live_indep telemetry (offset >= 11496). */
    uint32_t evf_probe_backoff_ms;
    uint32_t evf_probe_fails;
    uint8_t  evf_probe_warmed;
    uint8_t  evf_live_indep;   /* offset 11505: 1 when filmsim_runtime_live_independent_active() throttles EVF */
    uint16_t evf_indep_skips;  /* offset 11506: wrapping count of EVF VSync skips caused by live_indep */
    uint32_t evf_pace_cfg_sig;
} Layer0Ctx;

_Static_assert(sizeof(V71r7WysiwygOps) == 72U, "V71r7WysiwygOps frozen 72 B (9 pointers)");
_Static_assert(offsetof(Layer0Ctx, metrics) == 8U &&
               offsetof(Layer0Ctx, busy) == 9704U &&
               offsetof(Layer0Ctx, wysiwyg_ops) == 9880U &&
               offsetof(Layer0Ctx, evf_ema_frame_us) == 11424U &&
               offsetof(Layer0Ctx, evf_pace_30) == 11430U &&
               offsetof(Layer0Ctx, evf_pace_ticket) == 11432U &&
               offsetof(Layer0Ctx, evf_win_start_ms) == 11440U &&
               offsetof(Layer0Ctx, evf_win_src_head) == 11448U &&
               offsetof(Layer0Ctx, evf_win_sub_start) == 11456U &&
               offsetof(Layer0Ctx, evf_win_aborts_start) == 11460U &&
               offsetof(Layer0Ctx, evf_pace_enter_ms) == 11464U &&
               offsetof(Layer0Ctx, evf_pace_skips) == 11472U &&
               offsetof(Layer0Ctx, evf_pace_switches) == 11476U &&
               offsetof(Layer0Ctx, lag0_tear_drops) == 11480U &&
               offsetof(Layer0Ctx, lag0_recycled_skips) == 11484U &&
               offsetof(Layer0Ctx, evf_last_skip_gen) == 11488U &&
               offsetof(Layer0Ctx, evf_probe_backoff_ms) == 11496U &&
               offsetof(Layer0Ctx, evf_probe_fails) == 11500U &&
               offsetof(Layer0Ctx, evf_probe_warmed) == 11504U &&
               offsetof(Layer0Ctx, evf_live_indep) == 11505U &&
               offsetof(Layer0Ctx, evf_indep_skips) == 11506U &&
               offsetof(Layer0Ctx, evf_pace_cfg_sig) == 11508U &&
               sizeof(Layer0Ctx) == 11512U,
               "Layer0Ctx frozen offsets 0..11504/11508 preserved and r15 tail == 11512 bytes");

/* ============================================================================
 * Platform Abstraction Layer (Bare-Metal Z8 C3.11 vs Mac Host ASan+UBSan Mock)
 * ============================================================================ */
#ifndef V71R7_HOST_TEST

#define FN(a, t) ((t)(uintptr_t)(a))

/* Stock ROM adapters provided in lut_hooks.S (direct far-jump safe). */
extern uint32_t v71r7_stock_layer0_enqueue(uint32_t route, const void *pkt, const void *rect,
                                           const void *stamp, void *cb);
extern uint32_t v71r7_stock_layer0_display(uint32_t device, void *layer_desc);
extern void     v71r7_stock_layer0_vsync(uint32_t route);
extern void     v71r7_stock_power_sync(uint32_t command, uint64_t payload);

#define STOCK_COMPLETE UINT64_C(0x40e9a570)
#define TO_CPU         FN(0x41186718U, uintptr_t (*)(uintptr_t))
#define TO_RAW         FN(0x41186780U, uintptr_t (*)(uintptr_t))
#define CACHEABLE      FN(0x41186810U, uint32_t (*)(uintptr_t))
#define CLEAN_EX       FN(0x40d2b9e4U, void (*)(uintptr_t, uint32_t, uint32_t))
#define CV_CLEAN       FN(0x40d2b8d4U, void (*)(const void *, uint32_t, uint32_t))
#define IMAGE_COPY     FN(0x4127a900U, void *(*)(void *, const void *, size_t))
#define SLEEP_MS       FN(0x40187b00U, int32_t (*)(uint32_t))
#define HEAP_ALLOC     FN(0x40d2c408U, void *(*)(uint32_t, uint32_t))
#define HEAP_FREE      FN(0x40d2c448U, void (*)(void *))
#define POOL_UNLOCK_FN FN(0x40d2c660U, void (*)(uintptr_t))
#define VIEW_ID        FN(0x40393f6cU, uint32_t (*)(uintptr_t))
#define VIEW_STATE     FN(0x40393f28U, uint32_t (*)(uintptr_t))
#define READ_PROPERTY  FN(0x4101553cU, uint32_t (*)(uint32_t, uint32_t *))

#define POOL            UINT64_C(0xa03b6b538)
#define POOL_MUTEX      (POOL + 4U)
#define POOL_MAGIC      UINT64_C(0x410439ac)
#define RAM_START       UINT64_C(0xa00000000)
#define RAM_END         UINT64_C(0xa40000000)
#define DISP            UINT64_C(0xa02e70c98)
#define DISP_PROGRAMMED UINT64_C(0xa02e78c88)
#define PANEL_BANK      UINT64_C(0xa02810470)
#define CURRENT_VIEW    UINT64_C(0xa032280c8)
#define SHOOTING_VIEW   UINT64_C(0xa0282dab8)
#define GUI_LV          UINT64_C(0xa03229bc8)
#define DELTA           UINT64_C(0x400000000)
#define CONT_MODE_VA    UINT64_C(0xa03d7c7a4) /* DS 0x00002126: 0=S,1=CL,2=CH,3=C30,4=C120,5=C60,6=C15 */

static uint8_t  l0_u8(uintptr_t p)  { return *(const volatile uint8_t *)p; }
static uint16_t l0_u16(uintptr_t p) { return *(const volatile uint16_t *)p; }
static uint32_t l0_u32(uintptr_t p) { return *(const volatile uint32_t *)p; }
static uint64_t l0_u64(uintptr_t p) { return *(const volatile uint64_t *)p; }
static void     l0_s64(uintptr_t p, uint64_t v) { *(volatile uint64_t *)p = v; }
static void     l0_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static void     l0_cpu_relax(void) { __asm__ volatile("yield" ::: "memory"); }

static uint64_t l0_ticks(void)
{
    uint64_t v = 0U;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v;
}

static uint64_t l0_frequency(void)
{
    uint64_t v = 0U;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static uint16_t l0_core_id(void)
{
    uint64_t mpidr = 0U;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    return (uint16_t)((mpidr & 15U) + 1U);
}

static uint32_t l0_panel_bank(void)    { return l0_u32(PANEL_BANK); }
static uint64_t l0_current_view(void)  { return l0_u64(CURRENT_VIEW); }
static uint64_t l0_shooting_view(void) { return SHOOTING_VIEW; }
static uint32_t l0_gui_lv_canvas(void) { return l0_u32(GUI_LV + 4U); }
static uint64_t l0_gui_lv_bounds(void) { return l0_u64(GUI_LV + 8U); }

static uint32_t l0_disp_status(void)          { return l0_u32(DISP); }
static uint32_t l0_disp_state(void)           { return l0_u32(DISP + DISP_STATE); }
static uint32_t l0_disp_layer0_enabled(void)  { return l0_u32(DISP + LAYER0_ENABLED); }
static uint8_t  l0_disp_shadow_flag(void)     { return l0_u8(DISP + LAYER0_SHADOW_FLAG); }
static uint8_t  l0_disp_update_enabled(void)  { return l0_u8(DISP + DISPLAY_UPDATE_ENABLED); }
static uintptr_t l0_disp_crop_origin_ptr(void){ return (uintptr_t)(DISP + DISP_CROP_ORIGIN); }
static uint64_t l0_disp_cache_desc_y(void)    { return l0_u64(DISP + DISP_CACHE_DESC + DESC_Y); }
static uint64_t l0_disp_cache_desc_uv(void)   { return l0_u64(DISP + DISP_CACHE_DESC + DESC_UV); }
static uint64_t l0_disp_programmed(void)      { return l0_u64(DISP_PROGRAMMED); }
static uintptr_t l0_stock_complete_cb(void)   { return (uintptr_t)STOCK_COMPLETE; }

static int l0_pool_lock_timed(uint32_t tmout_ms)
{
    /* C3.11 0x40D2C698 wraps uITRON tloc_mtx(mtxid, tmout_ms) (verified 241 stock callers:
     * 0 = nonblocking poll; >0 = RTOS blocking timed wait in ms with priority inheritance,
     * 0% CPU busy-spin, instant wakeup on unl_mtx 0x40D2C660!). */
    return FN(0x40d2c698U, int (*)(uintptr_t, uint32_t))((uintptr_t)POOL_MUTEX, tmout_ms);
}

static void l0_pool_unlock(void)
{
    POOL_UNLOCK_FN((uintptr_t)POOL_MUTEX);
}

static uint32_t l0_gui_release_mode(void)
{
    return l0_u32(CONT_MODE_VA);
}

static int l0_in_pool_ram(uintptr_t p, uint64_t bytes)
{
    return !(p & 7U) && p >= RAM_START && bytes <= RAM_END - RAM_START && p <= RAM_END - bytes;
}

/* Pool 0's owner records can move between queues under the stock mutex. */
static __attribute__((noinline)) int l0_pool_owns_source(uintptr_t y, PoolOwner *identity)
{
    if (l0_u32(POOL) != 0U || l0_u64(POOL + 0x10U) != POOL_MAGIC) {
        return 0;
    }
    uint32_t a = l0_u32(POOL + 0x30U);
    uint32_t b = l0_u32(POOL + 0x70U);
    if (a > POOL_MAX_RECORDS || b > POOL_MAX_RECORDS - a || a + b == 0U) {
        return 0;
    }

    PoolOwner found = {0U, 0U, 0U};
    for (unsigned offset = 0x20U; offset <= 0x60U; offset += 0x40U) {
        uintptr_t q = (uintptr_t)(POOL + offset);
        uintptr_t head = (uintptr_t)l0_u64(q);
        uintptr_t tail = (uintptr_t)l0_u64(q + 8U);
        uint32_t count = (offset == 0x20U) ? a : b;
        if (!count) {
            if (head || tail) {
                return 0;
            }
            continue;
        }
        uint32_t cap = l0_u32(q + 0x14U);
        uintptr_t backing = (uintptr_t)l0_u64(q + 0x18U);
        uintptr_t node = head;
        uintptr_t prev = tail;
        uint64_t extent = (uint64_t)cap * POOL_NODE_BYTES;
        if (count > cap || !l0_in_pool_ram(backing, extent)) {
            return 0;
        }
        for (unsigned i = 0U; i < count; ++i) {
            if ((i && node == head) || node < backing || node - backing >= extent ||
                (node - backing) % POOL_NODE_BYTES || (uintptr_t)l0_u64(node) != prev) {
                return 0;
            }
            uintptr_t rec = (uintptr_t)l0_u64(node + 0x10U);
            if (!l0_in_pool_ram(rec, 0x28U)) {
                return 0;
            }
            uintptr_t owner = (uintptr_t)l0_u64(rec + 8U);
            if (!l0_in_pool_ram(owner, 0x10U)) {
                return 0;
            }
            if ((uintptr_t)l0_u64(owner) == y) {
                if (found.owner || (uintptr_t)l0_u64(rec + 0x20U) != y ||
                    l0_u32(owner + 8U) < SOURCE_BLOCK_BYTES) {
                    return 0;
                }
                found.record = rec;
                found.owner = owner;
                found.slot = l0_u32(rec + 0x18U);
            }
            prev = node;
            node = (uintptr_t)l0_u64(node + 8U);
        }
        if (prev != tail || node != head) {
            return 0;
        }
    }
    if (!found.owner || (identity->owner &&
                         (identity->owner != found.owner ||
                          identity->record != found.record ||
                          identity->slot != found.slot))) {
        return 0;
    }
    *identity = found;
    return 1;
}

static int l0_mapped_plane(uintptr_t raw, uintptr_t cpu, uint32_t bytes)
{
    uintptr_t end = (uintptr_t)bytes - 1U;
    return !(raw & 63U) && cpu == raw + DELTA &&
           TO_CPU(raw) == cpu && TO_CPU(raw + end) == cpu + end &&
           TO_RAW(cpu) == raw && TO_RAW(cpu + end) == raw + end &&
           !CACHEABLE(raw) && !CACHEABLE(raw + end) &&
           CACHEABLE(cpu) && CACHEABLE(cpu + end);
}

static int l0_source_planes(const Geometry *g, uintptr_t y, uintptr_t uv)
{
    return !(y & 511U) && y >= RAM_START &&
           y <= RAM_END - SOURCE_BLOCK_BYTES && uv == y + SOURCE_UV_OFFSET &&
           l0_mapped_plane(y, y + DELTA, g->active_y_bytes) &&
           l0_mapped_plane(uv, uv + DELTA, g->active_y_bytes / 2U);
}

static uintptr_t l0_source_cached_view(uintptr_t raw)
{
    return raw + DELTA;
}

static int l0_bank_in_single_512m_window(uintptr_t raw, uint32_t span)
{
    if (!span) {
        return 0;
    }
    uint64_t a = (uint64_t)raw;
    uint64_t b = a + (uint64_t)(span - 1U);
    return (a >> 29) == (b >> 29);
}

static void l0_cv_clean_chunked(const void *addr, uint32_t bytes)
{
    const uint8_t *cur = (const uint8_t *)addr;
    uint32_t rem = bytes;
    while (rem > 0U) {
        uint32_t chunk = rem > PHOTO_WORKSPACE_DCACHE_CHUNK ? PHOTO_WORKSPACE_DCACHE_CHUNK : rem;
        CV_CLEAN(cur, chunk, 0U);
        cur += chunk;
        rem -= chunk;
    }
    l0_barrier();
}

static uint32_t l0_stock_enqueue(uint32_t route, const void *pkt, const void *rect,
                                 const void *stamp, void *cb)
{
    return v71r7_stock_layer0_enqueue(route, pkt, rect, stamp, cb);
}

static uint32_t l0_stock_display(uint32_t device, void *desc)
{
    return v71r7_stock_layer0_display(device, desc);
}

static void l0_stock_vsync(uint32_t route)
{
    v71r7_stock_layer0_vsync(route);
}

static void l0_stock_power_sync(uint32_t command, uint64_t payload)
{
    v71r7_stock_power_sync(command, payload);
}

#else /* V71R7_HOST_TEST */

#define HEAP_ALLOC(n, f)   v71r7_host_heap_alloc((n), (f))
#define HEAP_FREE(p)       v71r7_host_heap_free((p))
#define IMAGE_COPY(d,s,n)  v71r7_host_image_copy((d), (s), (n))
#define SLEEP_MS(ms)       v71r7_host_sleep((ms))
#define TO_RAW(c)          v71r7_host_ws_to_raw((c))
#define VIEW_ID(v)         v71r7_host_view_id((v))
#define VIEW_STATE(v)      v71r7_host_view_state((v))
#define READ_PROPERTY(p,o) v71r7_host_read_property((p), (o))

static uint8_t  l0_u8(uintptr_t p)  { return *(const volatile uint8_t *)p; }
static uint16_t l0_u16(uintptr_t p)
{
    uint16_t v = 0U;
    memcpy(&v, (const void *)p, sizeof(v));
    return v;
}
static uint32_t l0_u32(uintptr_t p)
{
    uint32_t v = 0U;
    memcpy(&v, (const void *)p, sizeof(v));
    return v;
}
static uint64_t l0_u64(uintptr_t p)
{
    uint64_t v = 0U;
    memcpy(&v, (const void *)p, sizeof(v));
    return v;
}
static void l0_s64(uintptr_t p, uint64_t v)
{
    memcpy((void *)p, &v, sizeof(v));
}
extern void     v71r7_host_cpu_relax(void);
static void     l0_barrier(void)      { atomic_thread_fence(memory_order_seq_cst); }
static void     l0_cpu_relax(void)    { v71r7_host_cpu_relax(); }
static uint64_t l0_ticks(void)        { return v71r7_host_ticks(); }
static uint64_t l0_frequency(void)    { return v71r7_host_freq(); }
static uint16_t l0_core_id(void)      { return 1U; }

static uint32_t  l0_panel_bank(void)           { return v71r7_host_panel_bank(); }
static uint64_t  l0_current_view(void)         { return v71r7_host_current_view(); }
static uint64_t  l0_shooting_view(void)        { return v71r7_host_shooting_view(); }
static uint32_t  l0_gui_lv_canvas(void)        { return v71r7_host_gui_lv_canvas(); }
static uint64_t  l0_gui_lv_bounds(void)        { return v71r7_host_gui_lv_bounds(); }
static uint32_t  l0_disp_status(void)          { return v71r7_host_disp_status(); }
static uint32_t  l0_disp_state(void)           { return v71r7_host_disp_state(); }
static uint32_t  l0_disp_layer0_enabled(void)  { return v71r7_host_disp_layer0_enabled(); }
static uint8_t   l0_disp_shadow_flag(void)     { return v71r7_host_disp_shadow_flag(); }
static uint8_t   l0_disp_update_enabled(void)  { return v71r7_host_disp_update_enabled(); }
static uintptr_t l0_disp_crop_origin_ptr(void) { return v71r7_host_disp_crop_origin_ptr(); }
static uint64_t  l0_disp_cache_desc_y(void)    { return v71r7_host_disp_cache_desc_y(); }
static uint64_t  l0_disp_cache_desc_uv(void)   { return v71r7_host_disp_cache_desc_uv(); }
static uint64_t  l0_disp_programmed(void)      { return v71r7_host_disp_programmed(); }
static uintptr_t l0_stock_complete_cb(void)    { return v71r7_host_stock_complete_cb(); }
static int       l0_pool_lock_timed(uint32_t tmout_ms) { return v71r7_host_pool_lock_timed(tmout_ms); }
static void      l0_pool_unlock(void)                  { v71r7_host_pool_unlock(); }
static uint32_t  l0_gui_release_mode(void)             { return v71r7_host_gui_release_mode(); }

static int l0_pool_owns_source(uintptr_t y, PoolOwner *identity)
{
    return v71r7_host_pool_owns_source(y, &identity->record, &identity->owner, &identity->slot);
}

static int l0_mapped_plane(uintptr_t raw, uintptr_t cpu, uint32_t bytes)
{
    uintptr_t end = (uintptr_t)bytes - 1U;
    return !(raw & 63U) && v71r7_host_ws_to_cpu(raw) == cpu &&
           v71r7_host_ws_to_raw(cpu) == raw &&
           v71r7_host_ws_to_raw(cpu + end) == raw + end &&
           !v71r7_host_ws_cacheable(raw) && v71r7_host_ws_cacheable(cpu);
}

static int l0_source_planes(const Geometry *g, uintptr_t y, uintptr_t uv)
{
    return v71r7_host_source_planes_valid(y, uv, g->active_y_bytes, SOURCE_UV_OFFSET);
}

static uintptr_t l0_source_cached_view(uintptr_t raw)
{
    return v71r7_host_ws_to_cpu(raw);
}

static int l0_bank_in_single_512m_window(uintptr_t raw, uint32_t span)
{
    if (!span) {
        return 0;
    }
    uint64_t a = v71r7_host_ws_dma_window_addr(raw);
    uint64_t b = a + (uint64_t)(span - 1U);
    return (a >> 29) == (b >> 29);
}

static void l0_cv_clean_chunked(const void *addr, uint32_t bytes)
{
    photo_workspace_dcache_clean_chunked((uintptr_t)addr, bytes);
}

static uint32_t l0_stock_enqueue(uint32_t route, const void *pkt, const void *rect,
                                 const void *stamp, void *cb)
{
    return v71r7_host_stock_enqueue(route, pkt, rect, stamp, cb);
}

static uint32_t l0_stock_display(uint32_t device, void *desc)
{
    return v71r7_host_stock_display(device, desc);
}

static void l0_stock_vsync(uint32_t route)
{
    v71r7_host_stock_vsync(route);
}

static void l0_stock_power_sync(uint32_t command, uint64_t payload)
{
    v71r7_host_stock_power_sync(command, payload);
}

#endif /* V71R7_HOST_TEST */

/* ============================================================================
 * Anchor Lookup & Time Helpers (Zero Globals)
 * ============================================================================ */

/* V71.7-r18: Atomic decrement immune to Clang -Oz MachineOutliner LL/SC splitting.
 * Keeps LDAXR + SUB + STLXR + CBNZ strictly contiguous inside one inline-asm block. */
static inline void l0_atomic_dec_u32(_Atomic uint32_t *p)
{
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
    uint32_t tmp, st;
    __asm__ volatile(
        "1: ldaxr %w0, [%2]\n"
        "   sub   %w0, %w0, #1\n"
        "   stlxr %w1, %w0, [%2]\n"
        "   cbnz  %w1, 1b\n"
        : "=&r"(tmp), "=&r"(st)
        : "r"(p)
        : "memory");
#else
    atomic_fetch_sub_explicit(p, 1U, memory_order_acq_rel);
#endif
}

static Layer0Ctx *layer0_ctx_get(void)
{
    V71r7DramAnchor *anc = v71r7_anchor();
    if (__atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) != V71R7_ANCHOR_MAGIC) {
        return NULL;
    }
    Layer0Ctx *s = (Layer0Ctx *)__atomic_load_n(&anc->layer0_ctx, __ATOMIC_ACQUIRE);
    if (!s || s->magic != V71R7_LAYER0_CTX_MAGIC || s->size != sizeof(*s)) {
        return NULL;
    }
    return s;
}

static void anchor_flag_set(uint32_t bit)
{
    V71r7DramAnchor *anc = v71r7_anchor();
    if (__atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == V71R7_ANCHOR_MAGIC) {
        __atomic_fetch_or(&anc->flags, bit, __ATOMIC_ACQ_REL);
    }
}

static void anchor_flag_clear(uint32_t bit)
{
    V71r7DramAnchor *anc = v71r7_anchor();
    if (__atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == V71R7_ANCHOR_MAGIC) {
        __atomic_fetch_and(&anc->flags, ~bit, __ATOMIC_ACQ_REL);
    }
}

static int anchor_pool_suspended(const Layer0Ctx *s)
{
    if (s && atomic_load_explicit(&s->pool_suspended, memory_order_acquire)) {
        return 1;
    }
    const V71r7DramAnchor *anc = v71r7_anchor();
    if (__atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == V71R7_ANCHOR_MAGIC &&
        (__atomic_load_n(&anc->flags, __ATOMIC_ACQUIRE) & V71R7_ANCHOR_FLAG_POOL_SUSPENDED)) {
        return 1;
    }
    return 0;
}

static uint64_t tick_ms(uint64_t t)
{
    uint64_t hz = l0_frequency();
    return (hz && hz <= UINT32_MAX) ? (t / hz) * 1000U + ((t % hz) * 1000U) / hz : UINT64_MAX;
}

static uint64_t now_ms(void)
{
    return tick_ms(l0_ticks());
}

static uint32_t elapsed_us(uint64_t start, uint64_t end)
{
    uint64_t hz = l0_frequency();
    if (!hz || end < start) {
        return 0U;
    }
    uint64_t elapsed = end - start;
    if (elapsed > UINT64_MAX / 1000000U) {
        return UINT32_MAX;
    }
    uint64_t us = (elapsed * 1000000U) / hz;
    return us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

static uint32_t duration_us(uint64_t start)
{
    return elapsed_us(start, l0_ticks());
}

static uint32_t ticks_now_us32(void)
{
    uint64_t hz = l0_frequency();
    if (!hz) {
        return 0U;
    }
    uint64_t t = l0_ticks();
    return (uint32_t)((t / hz) * 1000000ULL + ((t % hz) * 1000000ULL) / hz);
}

static inline int evf_is_120hz(const Layer0Ctx *s)
{
    return (__atomic_load_n(&s->evf_pace_pad, __ATOMIC_RELAXED) & 0x80U) != 0U;
}

/* V71.7-r24: Independent 120 Hz ISP enqueue detectors stored in evf_fast_streak
 * (offset 11429, 0 ABI/size change):
 *   - EVF: bit 7 (0x80) = active, bits 0..3 (0x0F) = debounce count (3 fast to set, 4 slow to clear).
 *   - LCD: bit 6 (0x40) = active, bits 4..5 (0x30) = debounce count (3 fast to set, 4 slow to clear).
 * Catches Z8 real-silicon panning / half-press AF-C where ISP enqueue & display_hook boost
 * to 120 Hz (8.33 ms) while EVF (0x40CD72D4) or rear LCD (0x40CD72A4) VSync remains 60 Hz! */
static inline int evf_src_is_120hz(const Layer0Ctx *s)
{
    return (__atomic_load_n(&s->evf_fast_streak, __ATOMIC_RELAXED) & 0x80U) != 0U;
}

static inline int lcd_src_is_120hz(const Layer0Ctx *s)
{
    return (__atomic_load_n(&s->evf_fast_streak, __ATOMIC_RELAXED) & 0x40U) != 0U;
}

static inline int lcd_120_on_60(const Layer0Ctx *s)
{
    return lcd_src_is_120hz(s) &&
           atomic_load_explicit(&s->metrics.vsync_seq, memory_order_relaxed) != 0U;
}

#ifdef V71R7_HOST_TEST
#define V71R7_L0_AUX_SEC
#define V71R7_L0_PVTR_SEC
#define V71R7_L0_PVTR_B_SEC
#define V71R7_L0_PVTR_D_SEC
#define V71R7_L0_COLD_C_SEC
#else
#define V71R7_L0_AUX_SEC    __attribute__((section(".reserve_font_a.l0")))
#define V71R7_L0_PVTR_SEC   __attribute__((section(".reserve_slot_a.l0_pvtr")))
#define V71R7_L0_PVTR_B_SEC __attribute__((section(".reserve_slot_c.l0_pvtr")))
#define V71R7_L0_PVTR_D_SEC __attribute__((section(".reserve_slot_d.l0_pvtr")))
#define V71R7_L0_COLD_C_SEC __attribute__((section(".reserve_slot_c.l0_cold")))
#endif

static void timed(_Atomic uint32_t *last, _Atomic uint32_t *max_v, uint32_t value)
{
    atomic_store_explicit(last, value, memory_order_relaxed);
    uint32_t prev = atomic_load_explicit(max_v, memory_order_relaxed);
    while (prev < value &&
           !atomic_compare_exchange_weak_explicit(max_v, &prev, value,
                                                  memory_order_relaxed, memory_order_relaxed)) {
    }
}

#define COUNT(s, field) ((void)atomic_fetch_add_explicit(&(s)->metrics.field, 1U, memory_order_relaxed))

static int claim(_Atomic uint32_t *state, uint32_t prior, uint32_t next)
{
    return atomic_compare_exchange_strong(state, &prior, next);
}

static __attribute__((noinline)) int claim_display_bounded(Layer0Ctx *s)
{
    uint64_t t0 = 0U;
    for (unsigned i = 0U;; ++i) {
        if (atomic_load_explicit(&s->display_claim, memory_order_relaxed) == 0U &&
            claim(&s->display_claim, 0U, 1U)) {
            return 1;
        }
        if (i == 0U) {
            t0 = l0_ticks();
        } else if (i >= 64U || duration_us(t0) >= 3U) {
            return 0;
        }
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
        __asm__ volatile("yield" ::: "memory");
#elif defined(V71R7_HOST_TEST)
        v71r7_host_cpu_relax();
#endif
    }
}

static int preview_delay(Layer0Ctx *s, uint64_t *slice_start)
{
    uint64_t start = l0_ticks();
    int32_t rc = SLEEP_MS(1U);
    *slice_start = l0_ticks();
    timed(&s->metrics.last_sleep_us, &s->metrics.max_sleep_us, elapsed_us(start, *slice_start));
    return rc == 0;
}

static int preview_checkpoint(Layer0Ctx *s, uint64_t *slice_start)
{
    return duration_us(*slice_start) < COOP_SLICE_US || preview_delay(s, slice_start);
}

/* Snapshot registered WYSIWYG provider ops safely via bounded seqlock. */
static int snapshot_wysiwyg_ops(const Layer0Ctx *s, V71r7WysiwygOps *out)
{
    if (!s || !out) {
        return 0;
    }
    for (unsigned tries = 0U; tries < 4096U; ++tries) {
        uint32_t s1 = atomic_load_explicit(&s->ops_seqlock, memory_order_acquire);
        if (s1 & 1U) {
#ifdef __aarch64__
            __asm__ volatile("yield" ::: "memory");
#endif
            continue;
        }
        uint32_t reg = s->ops_registered;
        V71r7WysiwygOps tmp = s->wysiwyg_ops;
        uint32_t s2 = atomic_load_explicit(&s->ops_seqlock, memory_order_acquire);
        if (s1 == s2) {
            *out = tmp;
            return reg != 0U;
        }
    }
    return 0;
}

static int query_wysiwyg_state(const Layer0Ctx *s, const V71r7WysiwygOps *ops, int has_ops,
                               V71r7WysiwygState *out)
{
    memset(out, 0, sizeof(*out));
    if (has_ops && ops->query_state) {
        int active = ops->query_state(ops->ctx, out);
        if (!active || (!out->hdf_level && !out->zf_intensity)) {
            out->active = 0U;
            return 0;
        }
        out->active = 1U;
        return 1;
    }
    uint32_t hdf = atomic_load_explicit(&s->push_wysiwyg_hdf, memory_order_acquire);
    uint32_t grain = atomic_load_explicit(&s->push_wysiwyg_grain, memory_order_acquire);
    if (hdf || grain) {
        out->active = 1U;
        out->hdf_level = (uint8_t)hdf;
        out->zf_intensity = (uint8_t)grain;
        out->cfg_version = atomic_load_explicit(&s->push_wysiwyg_ver, memory_order_acquire);
        return 1;
    }
    return 0;
}

static int is_still_capturing(const Layer0Ctx *s)
{
    V71r7WysiwygOps ops;
    if (snapshot_wysiwyg_ops(s, &ops) && ops.is_still_capturing) {
        if (ops.is_still_capturing(ops.ctx)) {
            return 1;
        }
    }
    return 0;
}

static int query_lut_active(const Layer0Ctx *s, uint32_t *gen_out)
{
    if (!v71r7_lut_is_enabled_for(V71R7_LUT_STAGE_PREVIEW)) {
        if (gen_out) {
            *gen_out = 0U;
        }
        return 0;
    }
    uint32_t core_gen = 0U;
    if (v71r7_lut_is_active(&core_gen, NULL)) {
        if (gen_out) {
            *gen_out = core_gen ? core_gen : atomic_load_explicit(&s->lut_generation, memory_order_acquire);
        }
        return 1;
    }
    if (atomic_load_explicit(&s->lut_active, memory_order_acquire)) {
        if (gen_out) {
            *gen_out = atomic_load_explicit(&s->lut_generation, memory_order_acquire);
        }
        return 1;
    }
    if (gen_out) {
        *gen_out = 0U;
    }
    return 0;
}

static int layer0_is_dormant_fast(const Layer0Ctx *s)
{
    const V71r7DramAnchor *anc = v71r7_anchor();
    uint32_t aflags = (__atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == V71R7_ANCHOR_MAGIC)
                          ? __atomic_load_n(&anc->flags, __ATOMIC_ACQUIRE)
                          : 0U;
    return !atomic_load_explicit(&s->lut_active, memory_order_acquire) &&
           !(aflags & V71R7_ANCHOR_FLAG_WYSIWYG_ACTIVE) &&
           !atomic_load_explicit(&s->metrics.active_banks_mask, memory_order_acquire) &&
           !photo_workspace_is_allocated(&s->pool);
}

static int layer0_has_quarantined_bank(const Layer0Ctx *s)
{
    for (unsigned i = 0U; i < BANKS; ++i) {
        if (atomic_load_explicit(&s->bank[i].state, memory_order_acquire) == BANK_QUARANTINED) {
            return 1;
        }
    }
    return 0;
}

/* ============================================================================
 * Route Visibility, Admission & Hardware Bank State Machine
 * ============================================================================ */

static int visible_geom(unsigned gidx)
{
    const Geometry *g = &geometry[gidx];
    unsigned index = gidx & 1U;
    uint32_t bank = l0_panel_bank();
    return (bank == index || (index == EVF && bank == 2U)) &&
           l0_current_view() == l0_shooting_view() &&
           l0_gui_lv_canvas() == g->canvas &&
           l0_gui_lv_bounds() == g->bounds &&
           l0_panel_bank() == bank;
}

static int visible(unsigned index)
{
    return visible_geom(index) || visible_geom(index + 2U);
}

static uint32_t observe_route(Layer0Ctx *s)
{
    uint32_t prior = atomic_load(&s->ticket);
    for (unsigned retry = 0U; retry < 2U; ++retry) {
        unsigned state = visible_geom(0U) ? LCD :
                         visible_geom(2U) ? (LCD | ASPECT_16X9) :
                         visible_geom(1U) ? EVF :
                         visible_geom(3U) ? (EVF | ASPECT_16X9) : NO_ROUTE;
        if ((prior & ROUTE_STATE_MASK) == state) {
            return prior;
        }
        uint32_t next = ((prior & ~(uint32_t)ROUTE_STATE_MASK) + ROUTE_EPOCH) | state;
        if (atomic_compare_exchange_strong(&s->ticket, &prior, next)) {
            v71r7_flight_record(FX_Z8_FLIGHT_PREVIEW_ROUTE_SWITCH, l0_core_id(),
                                prior & ROUTE_STATE_MASK, state, next);
            return next;
        }
    }
    return prior;
}

/* Verified C3.11 DS 0x00002126 (0xA03D7C7A4) high-speed burst gate:
 * 0=S, 1=CL, 2=CH, 3=C30, 4=C120, 5=C60, 6=C15.
 * Bypass Layer 0 during C15..C120 High-Speed Frame Capture+ while keeping S/CL/CH active. */
static int l0_release_allowed(void)
{
    uint32_t rel = l0_gui_release_mode();
    return !(rel >= 3U && rel <= 6U);
}

static int worker_layout(Layer0Ctx *s, uint32_t ticket)
{
    unsigned index = ticket & ROUTE_MASK;
    uint32_t selector = UINT32_MAX;
    uintptr_t sv = (uintptr_t)l0_shooting_view();
    int ok = index < NO_ROUTE && l0_release_allowed() && visible_geom(l0_geom_idx(ticket)) &&
             VIEW_ID(sv) == 3U && VIEW_STATE(sv) == 1U &&
             READ_PROPERTY(0x06000003U, &selector) == 1U && selector == 0U &&
             observe_route(s) == ticket;
    atomic_store(&s->layout_ticket, ok ? ticket : NO_ROUTE);
    atomic_store(&s->metrics.mode_ok, ok ? 1U : 0U);
    atomic_store(&s->metrics.active_route, ok ? l0_geom(ticket)->route : UINT32_MAX);
    return ok && !is_still_capturing(s);
}

static int output_open(const Layer0Ctx *s)
{
    if (!atomic_load(&s->metrics.enabled)) {
        return 0;
    }
    if (atomic_load(&s->stop_lifecycle) || anchor_pool_suspended(s)) {
        return 0;
    }
    uint32_t epoch = fx_z8_lut_io_epoch(v71r7_io_gate());
    return epoch != 0U;
}

static int armed(const Layer0Ctx *s)
{
    return atomic_load(&s->metrics.online) &&
           output_open(s) &&
           atomic_load(&s->metrics.display_ready) &&
           !atomic_load(&s->power_closing) &&
           !anchor_pool_suspended(s) &&
           l0_release_allowed();
}

static int fresh(uint64_t now, uint64_t captured)
{
    return now != UINT64_MAX && now >= captured && (now - captured) < MAX_AGE_MS;
}

static int packet_matches(const Geometry *g, uintptr_t p, uintptr_t rect)
{
    if (!p || !rect || ((p | rect) & 7U)) {
        return 0;
    }
    uint64_t r = l0_u64(rect);
    return l0_u8(p) == 1U && l0_u64(p + 8U) == 2U &&
           l0_u16(p + 0x10U) == g->width && l0_u16(p + 0x12U) == g->width &&
           l0_u16(p + 0x18U) == g->width && l0_u16(p + 0x1aU) == g->height &&
           l0_u32(p + 0x1cU) == 0U &&
           (r == g->bounds || (g->route == 0U && r == RECT(0, 0, g->width, g->height)));
}

static __attribute__((noinline)) uint64_t l0_read_u64_unaligned(const uint8_t *p)
{
    uint64_t v = 0U;
    memcpy(&v, p, sizeof(v));
    return v;
}

static __attribute__((noinline)) void l0_spot_cols(unsigned row, unsigned width, uint32_t seed,
                                                   unsigned *left_out, unsigned *right_out)
{
    uint32_t phase = (row * UINT32_C(2654435761)) ^ seed;
    *left_out = ((phase >> 12) & 63U) * 8U;
    *right_out = width / 2U + ((phase >> 22) & 63U) * 8U;
}

static __attribute__((noinline)) void l0_record_mismatch(Layer0Ctx *s, int chroma, uint32_t row)
{
    if (chroma) {
        COUNT(s, mismatch_uv);
    } else {
        COUNT(s, mismatch_y);
    }
    atomic_store_explicit(&s->metrics.last_mismatch_row, row, memory_order_relaxed);
    /* V71.7-r11 strict lag=0 tear-guard: fall back 0 -> 1 on the VERY FIRST mismatch! */
    if (atomic_load_explicit(&s->metrics.source_lag, memory_order_relaxed) == 0U) {
        atomic_store_explicit(&s->metrics.source_lag, 1U, memory_order_relaxed);
    }
}

static int spot_matches_row_range(uintptr_t raw, const uint8_t *stage, unsigned first,
                                  unsigned count, unsigned rows, unsigned width,
                                  uint32_t seed, unsigned *bad_row)
{
    if (count == 0U) {
        return 1;
    }
    int aligned8 = (((uintptr_t)stage & 7U) == 0U && (width & 15U) == 0U);
    unsigned last = first + count - 1U;
    for (unsigned i = first; i <= last; ++i) {
        if (i != first && i != last && (((i - first) & 31U) != 0U)) {
            raw += width;
            stage += width;
            continue;
        }
        unsigned left = 0U;
        unsigned right = width - 8U;
        if (i && i != rows - 1U) {
            l0_spot_cols(i, width, seed, &left, &right);
        }
        uint64_t sl, sr;
        if (aligned8) {
            __builtin_memcpy(&sl, __builtin_assume_aligned(stage + left, 8), sizeof(sl));
            __builtin_memcpy(&sr, __builtin_assume_aligned(stage + right, 8), sizeof(sr));
        } else {
            sl = l0_read_u64_unaligned(stage + left);
            sr = l0_read_u64_unaligned(stage + right);
        }
        if (l0_u64(raw + left) != sl || l0_u64(raw + right) != sr) {
            *bad_row = i;
            return 0;
        }
        raw += width;
        stage += width;
    }
    return 1;
}

static uint64_t read_stamp(uintptr_t p)
{
    return (uint64_t)l0_u32(p) | ((uint64_t)l0_u32(p + 4U) << 32);
}

static int layer_matches(const Geometry *g, uintptr_t d)
{
    return l0_u32(d + 8U) == 4U && l0_u8(d + 0x14U) == 1U &&
           l0_u16(d + 0x16U) == g->width && l0_u16(d + 0x18U) == g->height &&
           l0_u16(d + 0x1aU) == g->width && l0_u16(d + 0x1cU) == g->width;
}

static int display_running(unsigned index)
{
    return l0_disp_state() == 3U && l0_panel_bank() == index;
}

static int update_enabled(unsigned index)
{
    uint32_t status = l0_disp_status();
    return display_running(index) && l0_disp_update_enabled() == 1U &&
           (status == 3U || status == 5U || status == 6U);
}

static int any_update_enabled(void)
{
    return update_enabled(LCD) || update_enabled(EVF);
}

static int safe_crop(const Geometry *g, uintptr_t desc)
{
    uintptr_t crop = l0_u8(desc + 0x1eU) ? (desc + 0x20U) : l0_disp_crop_origin_ptr();
    uint16_t y0 = (uint16_t)(g->bounds >> 16);
    uint16_t y1 = (uint16_t)(g->bounds >> 48);
    return l0_u32(crop) == 0U &&
           l0_u16(crop + 4U) <= g->width && l0_u16(crop + 6U) <= g->height &&
           (g->route == 0U ||
            (l0_u8(desc + 0x28U) && l0_u16(desc + 0x2aU) == 0U && l0_u16(desc + 0x2cU) == y0 &&
             l0_u16(desc + 0x2eU) == g->width && l0_u16(desc + 0x30U) == y1));
}

/* V71.7-r13 FIFO oldest_ready() bank selector with zombie/expired reclamation and
 * backlog catch-up cap (caller MUST hold display_claim == 1):
 * - Reclaims any BANK_READY bank on `ticket` with gen <= newer_than or !fresh().
 * - Cold start (newer_than == 0, keep_max = 1): delivers freshest ready bank and frees older ones.
 * - Steady state (newer_than > 0, keep_max = 2): delivers strictly FIFO (lowest gen > newer_than),
 *   dropping oldest superseded bank(s) only if >= 3 valid banks pile up (bounds lat <= 3T). */
static __attribute__((noinline))
int select_ready_bank(Layer0Ctx *s, uint32_t ticket, uint64_t newer_than,
                      uint64_t now, unsigned *valid_count_out)
{
    uint32_t mask = 0U;
    unsigned valid = 0U;

    for (unsigned i = 0U; i < BANKS; ++i) {
        Bank *b = &s->bank[i];
        if (atomic_load(&b->state) != BANK_READY || atomic_load(&b->ticket) != ticket) {
            continue;
        }
        uint64_t gen = atomic_load(&b->generation);
        if (gen <= newer_than || !fresh(now, b->captured_ms)) {
            (void)claim(&b->state, BANK_READY, BANK_FREE);
            continue;
        }
        mask |= (1U << i);
        ++valid;
    }

    unsigned ridx = ticket & ROUTE_MASK;
    int prefer_latest = (newer_than == 0U) ||
                        (ridx == EVF && evf_src_is_120hz(s) && !evf_is_120hz(s)) ||
                        (ridx == LCD && lcd_120_on_60(s));
    unsigned keep_max = prefer_latest ? 1U : 2U;
    int oldest = -1;
    while (valid > 0U) {
        uint64_t min_gen = UINT64_MAX;
        oldest = -1;
        for (unsigned i = 0U; i < BANKS; ++i) {
            if (!(mask & (1U << i))) {
                continue;
            }
            uint64_t gen = atomic_load_explicit(&s->bank[i].generation, memory_order_relaxed);
            if (gen < min_gen) {
                min_gen = gen;
                oldest = (int)i;
            }
        }
        if (valid <= keep_max || oldest < 0) {
            break;
        }
        (void)claim(&s->bank[oldest].state, BANK_READY, BANK_FREE);
        mask &= ~(1U << (unsigned)oldest);
        --valid;
    }

    *valid_count_out = valid;
    return oldest;
}

static int bank_address(const Bank *bank, uintptr_t y, uintptr_t uv)
{
    return (y - bank->raw_y < BANK_BYTES) || (y - bank->cpu_y < BANK_BYTES) ||
           (uv - bank->raw_y < BANK_BYTES) || (uv - bank->cpu_y < BANK_BYTES);
}

static int references_leased_bank(const Layer0Ctx *s, uintptr_t y, uintptr_t uv)
{
    uint32_t leased = atomic_load(&s->metrics.active_banks_mask);
    for (unsigned i = 0U; i < BANKS; ++i) {
        if ((leased & (1U << i)) && bank_address(&s->bank[i], y, uv)) {
            return 1;
        }
    }
    return 0;
}

static void refresh_cached_banks(Layer0Ctx *s)
{
    uintptr_t y = (uintptr_t)l0_disp_cache_desc_y();
    uintptr_t uv = (uintptr_t)l0_disp_cache_desc_uv();
    uint32_t leased = atomic_load(&s->metrics.active_banks_mask);
    uint32_t cached = 0U;
    for (unsigned i = 0U; i < BANKS; ++i) {
        if (!(leased & (1U << i)) || !bank_address(&s->bank[i], y, uv)) {
            continue;
        }
        cached |= (1U << i);
        if (atomic_load(&s->bank[i].state) != BANK_QUARANTINED) {
            atomic_store(&s->bank[i].state, BANK_IN_HW);
        }
    }
    s->cached_banks = cached;
}

static uint32_t hardware_pending(const Layer0Ctx *s)
{
    return atomic_load(&s->metrics.active_banks_mask);
}

static _Atomic uint64_t *vsync_seq(Layer0Ctx *s, unsigned index)
{
    return (index == LCD) ? &s->metrics.vsync_seq : &s->metrics.evf_vsync_seq;
}

static _Atomic int32_t *hw_current(Layer0Ctx *s, unsigned index)
{
    return (index == LCD) ? &s->metrics.lcd_hw_current : &s->metrics.evf_hw_current;
}

/* Retire non-quarantined, uncached banks when display hardware is already stopped/off.
 * Caller MUST hold display_claim == 1. */
static void retire_stopped_display_banks_locked(Layer0Ctx *s)
{
    if (any_update_enabled() || (l0_disp_state() == 3U && l0_disp_layer0_enabled() != 0U)) {
        return;
    }
    refresh_cached_banks(s);
    uint32_t leased = atomic_load(&s->metrics.active_banks_mask);
    for (unsigned i = 0U; i < BANKS; ++i) {
        if (!(leased & (1U << i)) || (s->cached_banks & (1U << i))) {
            continue;
        }
        Bank *bank = &s->bank[i];
        if (atomic_load(&bank->state) == BANK_QUARANTINED) {
            continue;
        }
        unsigned bidx = atomic_load(&bank->ticket) & ROUTE_MASK;
        atomic_fetch_and(&s->metrics.active_banks_mask, ~(1U << i));
        atomic_store(&bank->state, BANK_FREE);
        if (bidx < NO_ROUTE && atomic_load(hw_current(s, bidx)) == (int32_t)i) {
            atomic_store(hw_current(s, bidx), -1);
        }
        if (atomic_load(&s->metrics.hw_current) == (int32_t)i) {
            atomic_store(&s->metrics.hw_current, -1);
        }
        COUNT(s, banks_retired);
    }
}

/* Called with display_claim held. Keep hardware-owned banks pinned until a stock
 * replacement establishes a fresh VSync retirement fence. */
static void retain_hardware(Layer0Ctx *s)
{
    uint32_t leased = atomic_load(&s->metrics.active_banks_mask);
    atomic_store(&s->metrics.display_ready, 0U);
    atomic_store(&s->metrics.stock_baseline_confirmed, 0U);
    for (unsigned i = 0U; i < NO_ROUTE; ++i) {
        s->route[i].off_streak = 0U;
        s->route[i].baseline_seen = 0U;
    }
    uint32_t mask = 0U;
    for (unsigned i = 0U; i < BANKS; ++i) {
        if (!(leased & (1U << i))) {
            continue;
        }
        mask |= (1U << (atomic_load(&s->bank[i].ticket) & ROUTE_MASK));
        if (atomic_load(&s->bank[i].state) != BANK_QUARANTINED) {
            atomic_store(&s->bank[i].state, BANK_IN_HW);
        }
    }
    atomic_store(&s->quarantine_mask, mask);
    atomic_store(&s->metrics.quarantined, mask != 0U ? 1U : 0U);
}

static void replace_banks(Layer0Ctx *s, unsigned index, int keep, uint64_t seq,
                          uint64_t other_ms, uint64_t other_seq)
{
    for (unsigned i = 0U; i < BANKS; ++i) {
        Bank *bank = &s->bank[i];
        if ((int)i == keep || (s->cached_banks & (1U << i)) ||
            (atomic_load(&bank->ticket) & ROUTE_MASK) != index) {
            continue;
        }
        uint32_t st = atomic_load(&bank->state);
        if (st == BANK_IN_HW) {
            bank->replaced_at_vsync = seq;
            bank->replaced_at_ms = other_ms;
            bank->replaced_other_vsync = other_seq;
            atomic_store(&bank->state, BANK_RETIRING);
        } else if (st == BANK_RETIRING && other_ms && !bank->replaced_at_ms) {
            bank->replaced_at_ms = other_ms;
            bank->replaced_other_vsync = other_seq;
        }
    }
    atomic_store(hw_current(s, index), keep);
    s->route[index].off_streak = 0U;
}

static void pin_hardware(Layer0Ctx *s, unsigned index)
{
    atomic_fetch_or(&s->metrics.active_banks_mask, 1U << index);
    atomic_store(&s->bank[index].state, BANK_IN_HW);
}

static void record_present(Layer0Ctx *s, unsigned index, const Bank *bank, uint64_t now)
{
    if (now == UINT64_MAX) {
        return;
    }
    RouteState *r = &s->route[index];
    uint64_t present_tick = l0_ticks();
    uint32_t ticket = atomic_load(&bank->ticket);
    if (r->last_present_tick && r->last_present_ticket == ticket) {
        uint32_t gap = duration_us(r->last_present_tick);
        timed(&s->metrics.last_interframe_ms, &s->metrics.max_interframe_ms, gap / 1000U);
        atomic_store(&s->metrics.fps_milli, gap ? (1000000000U / gap) : 0U);
    } else {
        atomic_store(&s->metrics.fps_milli, 0U);
    }
    r->last_present_ticket = ticket;
    r->last_present_tick = present_tick;
    r->last_present_vsync_lo =
        (uint32_t)atomic_load_explicit(vsync_seq(s, index), memory_order_relaxed);
    atomic_store(&s->metrics.last_presented_ms, now);
    timed(&s->metrics.last_latency_us, &s->metrics.max_latency_us, duration_us(bank->captured_tick));
    atomic_store(&s->metrics.last_sub_raw_y, bank->raw_y);
    r->presented_generation = atomic_load(&bank->generation);
    atomic_store(&s->metrics.last_presented_generation, r->presented_generation);
}

static int route_banks(const Layer0Ctx *s, unsigned index)
{
    unsigned count = 0U;
    uint32_t leased = atomic_load(&s->metrics.active_banks_mask);
    for (unsigned i = 0U; i < BANKS; ++i) {
        if ((leased & (1U << i)) && (atomic_load(&s->bank[i].ticket) & ROUTE_MASK) == index) {
            ++count;
        }
    }
    return (int)count;
}

/* Caller owns display_claim and has refreshed cached_banks via DISP_CACHE_DESC. */
static void retire_banks(Layer0Ctx *s, unsigned active_index, uint64_t active_seq, uint64_t now)
{
    uint32_t retained = atomic_load(&s->quarantine_mask);
    int fence_allowed = !(retained & (1U << active_index)) ||
                        (atomic_load(&s->metrics.online) && s->route[active_index].baseline_seen);
    for (unsigned i = 0U; i < BANKS; ++i) {
        Bank *bank = &s->bank[i];
        if ((s->cached_banks & (1U << i)) || atomic_load(&bank->state) != BANK_RETIRING) {
            continue;
        }
        unsigned index = atomic_load(&bank->ticket) & ROUTE_MASK;
        if (index == active_index) {
            if (!fence_allowed || active_seq < bank->replaced_at_vsync ||
                (active_seq - bank->replaced_at_vsync) < 2U) {
                continue;
            }
        } else {
            int replaced = !(retained & (1U << index)) ||
                           (atomic_load(&s->metrics.online) && s->route[index].baseline_seen);
            if (!replaced || !bank->replaced_at_ms || now == UINT64_MAX ||
                now < bank->replaced_at_ms || (now - bank->replaced_at_ms) < 100U ||
                active_seq < bank->replaced_other_vsync ||
                (active_seq - bank->replaced_other_vsync) < 4U) {
                continue;
            }
            COUNT(s, cross_route_retires);
        }
        atomic_fetch_and(&s->metrics.active_banks_mask, ~(1U << i));
        atomic_store(&bank->state, BANK_FREE);
        COUNT(s, banks_retired);
    }
    for (unsigned index = 0U; retained && index < NO_ROUTE; ++index) {
        if ((retained & (1U << index)) && !route_banks(s, index)) {
            retained &= ~(1U << index);
        }
    }
    if (retained != atomic_load(&s->quarantine_mask)) {
        atomic_store(&s->quarantine_mask, retained);
        atomic_store(&s->metrics.quarantined, retained != 0U ? 1U : 0U);
    }
}

static void replace_sink(Layer0Ctx *s, unsigned index, int keep, uint32_t ticket)
{
    uint64_t seq = atomic_load(vsync_seq(s, index));
    uint64_t now = ((ticket & ROUTE_MASK) == index && visible(index)) ? now_ms() : 0U;
    replace_banks(s, index, keep, seq, 0U, 0U);
    replace_banks(s, index ^ 1U, -1, atomic_load(vsync_seq(s, index ^ 1U)),
                  now == UINT64_MAX ? 0U : now, seq);
}

static int can_substitute(Layer0Ctx *s, unsigned index, uint32_t ticket, uintptr_t d)
{
    return armed(s) &&
           !atomic_load(&s->metrics.quarantined) &&
           atomic_load(&s->metrics.display_mode) == 1U &&
           atomic_load(&s->layout_ticket) == ticket &&
           (ticket & ROUTE_MASK) == index &&
           visible(index) &&
           update_enabled(index) &&
           safe_crop(l0_geom(ticket), d) &&
           !is_still_capturing(s);
}

static int keep_current(RouteState *r, const Bank *bank, uint64_t now)
{
    if (fx_z8_lut_frame_count(v71r7_io_gate()) || filmsim_runtime_photo_active()) {
        r->jpeg_kept_ms = now;
        return now != UINT64_MAX;
    }
    return fresh(now, bank->captured_ms) ||
           (r->jpeg_kept_ms && now >= r->jpeg_kept_ms &&
            (now - r->jpeg_kept_ms) <= SOURCE_MAX_AGE_MS);
}

static __attribute__((noinline)) int can_keep_previous(Layer0Ctx *s, unsigned index,
                                                       int previous, uint32_t ticket, uint64_t now)
{
    return previous >= 0 && route_banks(s, index ^ 1U) < (int)(BANKS - 1U) &&
           atomic_load(&s->bank[previous].ticket) == ticket &&
           keep_current(&s->route[index], &s->bank[previous], now);
}

/* ============================================================================
 * 6 Verified-Clean Stock ROM Hook Implementations
 * ============================================================================ */

static inline uint64_t l0_pv_norm_va(uint64_t a)
{
#ifdef V71R7_HOST_TEST
    return a;
#else
    uint64_t hi = a >> 32U;
    return (hi >= 0x0CU && hi <= 0x0FU) ? (a - DELTA) : a;
#endif
}

static inline uint64_t l0_pv_now_us(uint64_t tick)
{
    uint64_t hz = l0_frequency();
    if (!hz) {
        hz = UINT64_C(24000000);
    }
    return (tick / hz) * UINT64_C(1000000) + ((tick % hz) * UINT64_C(1000000)) / hz;
}

V71R7_L0_PVTR_D_SEC static __attribute__((noinline))
V71r7PvTelem *l0_pv_telem_ensure(void)
{
    V71r7PvTelem *pv = v71r7_pv_telem();
    if (__atomic_load_n(&pv->magic, __ATOMIC_ACQUIRE) != V71R7_PV_TELEM_MAGIC) {
        __atomic_store_n(&pv->version, (uint16_t)V71R7_PV_TELEM_VER, __ATOMIC_RELAXED);
        __atomic_store_n(&pv->bytes, (uint16_t)sizeof(*pv), __ATOMIC_RELAXED);
        __atomic_store_n(&pv->magic, V71R7_PV_TELEM_MAGIC, __ATOMIC_RELEASE);
    }
    return pv;
}

V71R7_L0_PVTR_SEC static __attribute__((noinline))
uint32_t l0_pv_pack_state(const Layer0Ctx *s, uint32_t route, int is_120hz)
{
    uint32_t l0_on = 0U, lut_on = 0U, hdf = 0U, grn = 0U;
    if (s && !layer0_is_dormant_fast(s)) {
        l0_on = (atomic_load_explicit(&s->metrics.active_banks_mask, memory_order_relaxed) != 0U) ? 1U : 0U;
        lut_on = atomic_load_explicit(&s->lut_active, memory_order_relaxed) ? 1U : 0U;
        hdf = atomic_load_explicit(&s->push_wysiwyg_hdf, memory_order_relaxed) & 0xFFU;
        grn = atomic_load_explicit(&s->push_wysiwyg_grain, memory_order_relaxed) & 0xFFU;
    }
    uint32_t lp_on = (filmsim_runtime_live_layer0_feed_active() ||
                      filmsim_runtime_live_independent_active()) ? 1U : 0U;
    uint32_t c2_fp = 0U;
#ifndef V71R7_HOST_TEST
    /* Pack non-LivePhoto AI/Core2 runtime bits into [31:24]:
     * [25:24]=C2L3.active_model(0..3), [27:26]=ZFP1.mode(0..3),
     * [28]=C2L3.ho_busy, [29]=C2L3.ho_defers>0, [30]=ZFP1.lock_skips>0, [31]=C2L3.tear_skips>0 */
    const volatile uint32_t *c2l = (const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171FE00);
    if (c2l[0] == UINT32_C(0x334C3243)) {
        c2_fp |= (c2l[2] & 3U);
        if ((c2l[48U + 1U] & 0x1FU) != 0U) c2_fp |= (1U << 4U);
        if (c2l[48U + 15U] != 0U)          c2_fp |= (1U << 5U);
        if (c2l[48U + 8U] != 0U)           c2_fp |= (1U << 7U);
    }
    const volatile uint32_t *zfp = (const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B900);
    if (zfp[0] == UINT32_C(0x3150465A)) {
        c2_fp |= ((zfp[2] & 3U) << 2U);
        if (zfp[0xBCU / 4U] != 0U) c2_fp |= (1U << 6U);
    }
#endif
    return (route & 0xFU) | (l0_on << 4U) | (lut_on << 5U) | (lp_on << 6U) |
           ((is_120hz ? 1U : 0U) << 7U) | (hdf << 8U) | (grn << 16U) | (c2_fp << 24U);
}

V71R7_L0_PVTR_B_SEC static __attribute__((noinline))
void l0_pv_mark_anom(V71r7PvTelem *pv, uint32_t kind, uint64_t now_us,
                     uint32_t state_pack, uint32_t flight_b, uint32_t flight_c)
{
    V71r7PvScratch *sc = v71r7_pv_scratch();
    uint64_t base = __atomic_load_n(&sc->boot_base_us, __ATOMIC_RELAXED);
    if (!base && now_us) {
        base = now_us;
        __atomic_store_n(&sc->boot_base_us, base, __ATOMIC_RELAXED);
    }
    uint32_t up_ms = (now_us >= base) ? (uint32_t)((now_us - base) / 1000ULL) : 0U;
    __atomic_store_n(&pv->last_state_pack, state_pack, __ATOMIC_RELAXED);
    __atomic_store_n(&pv->last_anom_uptime_ms, up_ms, __ATOMIC_RELAXED);
    __atomic_store_n(&pv->last_anom_kind, kind, __ATOMIC_RELEASE);

    uint64_t prev_fl = __atomic_load_n(&sc->last_flight_us, __ATOMIC_RELAXED);
    if (!prev_fl || (now_us >= prev_fl && (now_us - prev_fl) >= UINT64_C(1000000))) {
        __atomic_store_n(&sc->last_flight_us, now_us ? now_us : 1ULL, __ATOMIC_RELAXED);
        if (__atomic_load_n(&v71r7_anchor()->magic, __ATOMIC_ACQUIRE) == V71R7_ANCHOR_MAGIC) {
            v71r7_flight_record(FX_Z8_FLIGHT_PV_TEAR_GUARD, l0_core_id(),
                                (kind & 0xFFU) | (state_pack << 8U), flight_b, flight_c);
        }
    }
}

/* Always-on ~25 ns lock-free completed Pool 0 tap + stock C0/engine1548 scanout wrap sensor.
 * Runs BEFORE layer0_is_dormant_fast(s) so both Live Photo (0-MMIO P0TP tap) and PVTR
 * black-box diagnostics work even when LUT = Off, HDF = Off, Grain = Off! */
V71R7_L0_PVTR_D_SEC static __attribute__((noinline))
void l0_pv_on_enqueue(const Layer0Ctx *s, uint32_t route, uintptr_t p, uintptr_t cb,
                      int has_st, uint64_t st_val, uint64_t tick, uint64_t enq_us)
{
    (void)tick;
    if ((route != 0U && route != 3U) || cb != l0_stock_complete_cb() || !p || (p & 7U)) {
        return;
    }
    if (l0_u8(p) != 1U || l0_u64(p + 8U) != 2U) {
        return;
    }
    uint32_t ys  = l0_u16(p + 0x10U);
    uint32_t uvs = l0_u16(p + 0x12U);
    uint32_t w   = l0_u16(p + 0x18U);
    uint32_t h   = l0_u16(p + 0x1AU);
    if (w < 64U || h < 64U || w > 4096U || h > 4096U ||
        ((w | h | ys | uvs) & 1U) != 0U || ys < w || uvs < w || ys > 8192U || uvs > 8192U) {
        return;
    }
    uint64_t y_raw  = l0_u64(p + 0x20U);
    uint64_t uv_raw = l0_u64(p + 0x28U);
    uint64_t y_norm  = l0_pv_norm_va(y_raw);
    uint64_t uv_norm = l0_pv_norm_va(uv_raw);
    if (!y_norm || !uv_norm) {
        return;
    }
#ifndef V71R7_HOST_TEST
    if (!((y_norm >= RAM_START && y_norm < RAM_END) ||
          (y_norm >= UINT64_C(0x840000000) && y_norm < UINT64_C(0x8fff47400))) ||
        !((uv_norm >= RAM_START && uv_norm < RAM_END) ||
          (uv_norm >= UINT64_C(0x840000000) && uv_norm < UINT64_C(0x8fff47400)))) {
        return;
    }
#endif

    V71r7Pool0Tap  *tap = v71r7_pool0_tap();
    V71r7PvTelem   *pv  = l0_pv_telem_ensure();
    V71r7PvScratch *sc  = v71r7_pv_scratch();
    if (!__atomic_load_n(&sc->boot_base_us, __ATOMIC_RELAXED) && enq_us) {
        __atomic_store_n(&sc->boot_base_us, enq_us, __ATOMIC_RELAXED);
    }

    uint32_t wh = (w << 16U) | h;
    uint32_t prev_rt = __atomic_load_n(&tap->active_route, __ATOMIC_RELAXED);
    uint32_t prev_wh = __atomic_load_n(&tap->last_wh, __ATOMIC_RELAXED);
    int geom_changed = (__atomic_load_n(&tap->magic, __ATOMIC_ACQUIRE) != V71R7_POOL0_TAP_MAGIC) ||
                       (prev_rt != route) || (prev_wh != wh);
    if (geom_changed) {
        __atomic_store_n(&tap->active_route, route, __ATOMIC_RELAXED);
        __atomic_store_n(&tap->last_wh, wh, __ATOMIC_RELAXED);
        __atomic_fetch_add(&tap->route_epoch, 1U, __ATOMIC_RELAXED);
        for (unsigned i = 0U; i < 8U; ++i) {
            __atomic_store_n(&sc->buf_y[i], 0ULL, __ATOMIC_RELAXED);
            __atomic_store_n(&sc->buf_seq[i], 0ULL, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&pv->pool0_nbufs_seen, 0U, __ATOMIC_RELAXED);
    }

    uint64_t prev_us = __atomic_exchange_n(&tap->last_enq_us, enq_us, __ATOMIC_RELAXED);
    uint32_t dt_us = (!geom_changed && prev_us && enq_us >= prev_us && (enq_us - prev_us) <= UINT64_C(1000000))
                         ? (uint32_t)(enq_us - prev_us)
                         : 0U;
    if (dt_us) {
        __atomic_store_n(&tap->last_dt_us, dt_us, __ATOMIC_RELAXED);
        __atomic_store_n(&pv->isp_last_dt_us, dt_us, __ATOMIC_RELAXED);
        if (dt_us >= 3000U && dt_us < 250000U) {
            uint32_t cur_min = __atomic_load_n(&pv->isp_min_dt_us, __ATOMIC_RELAXED);
            if (!cur_min || dt_us < cur_min) {
                __atomic_store_n(&pv->isp_min_dt_us, dt_us, __ATOMIC_RELAXED);
            }
            uint32_t cur_max = __atomic_load_n(&pv->isp_max_dt_us, __ATOMIC_RELAXED);
            if (dt_us > cur_max) {
                __atomic_store_n(&pv->isp_max_dt_us, dt_us, __ATOMIC_RELAXED);
            }
            if (dt_us >= 4000U && dt_us <= 11500U) {
                __atomic_fetch_add(&pv->isp_120hz_frames, 1U, __ATOMIC_RELAXED);
            } else if (dt_us >= 40000U) {
                uint32_t cnt = __atomic_add_fetch(&pv->isp_gap_40ms_cnt, 1U, __ATOMIC_RELAXED);
                l0_pv_mark_anom(pv, V71R7_PV_ANOM_ISP_GAP_40MS, enq_us,
                                l0_pv_pack_state(s, route, 0), dt_us, cnt);
            } else if (dt_us >= 25000U) {
                __atomic_fetch_add(&pv->isp_gap_25ms_cnt, 1U, __ATOMIC_RELAXED);
            }
        }
    }

    uint64_t seq = __atomic_add_fetch(&tap->alloc_seq, 1ULL, __ATOMIC_RELAXED);
    V71r7Pool0TapSlot *sl = &tap->slots[(seq - 1ULL) & (V71R7_POOL0_TAP_SLOTS - 1U)];
    __atomic_store_n(&sl->seq, 0ULL, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&sl->y_norm, y_norm, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->uv_norm, uv_norm, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->enq_us, enq_us, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->source_stamp, has_st ? st_val : 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->width, (uint16_t)w, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->height, (uint16_t)h, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->y_stride, (uint16_t)ys, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->uv_stride, (uint16_t)uvs, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->seq, seq, __ATOMIC_RELEASE);

    uint64_t cur_head = __atomic_load_n(&tap->head_seq, __ATOMIC_RELAXED);
    while (cur_head < seq &&
           !__atomic_compare_exchange_n(&tap->head_seq, &cur_head, seq,
                                        1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
    if (__atomic_load_n(&tap->magic, __ATOMIC_RELAXED) != V71R7_POOL0_TAP_MAGIC) {
        __atomic_store_n(&tap->magic, V71R7_POOL0_TAP_MAGIC, __ATOMIC_RELEASE);
    }
    __atomic_fetch_add(&pv->isp_frames_total, 1U, __ATOMIC_RELAXED);

    int is_120 = (dt_us >= 4000U && dt_us <= 11500U);
    uint32_t st_pack = l0_pv_pack_state(s, route, is_120);
    __atomic_store_n(&pv->last_state_pack, st_pack, __ATOMIC_RELAXED);

    /* Check active engine1548 display scanout buffer BEFORE updating y_norm's buf_seq,
     * so if y_norm ITSELF is still in DISP_CACHE_DESC (ring_dist == 6) or the next C0
     * target is in DISP_CACHE_DESC (ring_dist >= 5), we catch the exact overlap! */
    int l0_sub_active = (s && !layer0_is_dormant_fast(s) &&
                         atomic_load_explicit(&s->metrics.active_banks_mask, memory_order_relaxed) != 0U);
    uint16_t nbufs = __atomic_load_n(&pv->pool0_nbufs_seen, __ATOMIC_RELAXED);
    if (!l0_sub_active && nbufs >= 3U) {
        uint64_t disp_y = l0_pv_norm_va(l0_disp_cache_desc_y());
        if (disp_y) {
            for (unsigned i = 0U; i < nbufs && i < 8U; ++i) {
                if (__atomic_load_n(&sc->buf_y[i], __ATOMIC_RELAXED) == disp_y) {
                    uint64_t dseq = __atomic_load_n(&sc->buf_seq[i], __ATOMIC_RELAXED);
                    if (dseq && seq >= dseq) {
                        uint64_t dist64 = seq - dseq;
                        uint16_t dist16 = (dist64 > 65535ULL) ? 65535U : (uint16_t)dist64;
                        uint16_t prev_md = __atomic_load_n(&pv->max_scan_ring_dist, __ATOMIC_RELAXED);
                        if (dist16 > prev_md) {
                            __atomic_store_n(&pv->max_scan_ring_dist, dist16, __ATOMIC_RELAXED);
                        }
                        if (dist64 >= 5ULL && dist64 <= 32ULL) {
                            uint32_t wc = __atomic_add_fetch(&pv->stock_scan_wrap_cnt, 1U, __ATOMIC_RELAXED);
                            l0_pv_mark_anom(pv, V71R7_PV_ANOM_STOCK_SCAN_WRAP, enq_us,
                                            st_pack, (uint32_t)dist64, wc);
                        }
                    }
                    break;
                }
            }
        }
    }

    /* Record y_norm -> seq in 8-slot Pool 0 membership table */
    unsigned slot_idx = 8U;
    for (unsigned i = 0U; i < 8U; ++i) {
        uint64_t by = __atomic_load_n(&sc->buf_y[i], __ATOMIC_RELAXED);
        if (by == y_norm) {
            slot_idx = i;
            break;
        }
        if (!by && slot_idx == 8U) {
            slot_idx = i;
        }
    }
    if (slot_idx == 8U) {
        /* Pool switch (>8 distinct buffers): reset table cleanly */
        for (unsigned i = 1U; i < 8U; ++i) {
            __atomic_store_n(&sc->buf_y[i], 0ULL, __ATOMIC_RELAXED);
            __atomic_store_n(&sc->buf_seq[i], 0ULL, __ATOMIC_RELAXED);
        }
        slot_idx = 0U;
        nbufs = 0U;
    }
    if (__atomic_load_n(&sc->buf_y[slot_idx], __ATOMIC_RELAXED) != y_norm) {
        __atomic_store_n(&sc->buf_y[slot_idx], y_norm, __ATOMIC_RELAXED);
        if (slot_idx + 1U > nbufs) {
            __atomic_store_n(&pv->pool0_nbufs_seen, (uint16_t)(slot_idx + 1U), __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&sc->buf_seq[slot_idx], seq, __ATOMIC_RELAXED);
}

/* Always-on ~15 ns VSync cadence & gap sensor (runs even when Layer 0 is dormant). */
V71R7_L0_PVTR_SEC static __attribute__((noinline))
void l0_pv_on_vsync(uint32_t route)
{
    if (route != 0U && route != 3U) {
        return;
    }
    unsigned idx = (route == 0U) ? 0U : 1U;
    uint64_t now_us = l0_pv_now_us(l0_ticks());
    V71r7PvTelem   *pv = l0_pv_telem_ensure();
    V71r7PvScratch *sc = v71r7_pv_scratch();
    __atomic_fetch_add(&sc->vsync_seq[idx], 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&pv->vsync_frames_total, 1U, __ATOMIC_RELAXED);
    uint64_t prev_us = __atomic_exchange_n(&sc->last_vsync_us[idx], now_us, __ATOMIC_RELAXED);
    if (prev_us && now_us >= prev_us) {
        uint64_t dt64 = now_us - prev_us;
        if (dt64 >= 3000ULL && dt64 < 250000ULL) {
            uint32_t dt = (uint32_t)dt64;
            __atomic_store_n(&pv->vsync_last_dt_us, dt, __ATOMIC_RELAXED);
            uint32_t mx = __atomic_load_n(&pv->vsync_max_dt_us, __ATOMIC_RELAXED);
            if (dt > mx) {
                __atomic_store_n(&pv->vsync_max_dt_us, dt, __ATOMIC_RELAXED);
            }
            if (dt >= 25000U) {
                __atomic_fetch_add(&pv->vsync_gap_25ms_cnt, 1U, __ATOMIC_RELAXED);
            }
        }
    }
}

/* Always-on ~15 ns mid-VSync double-flip detector at 0x40CD862C (runs even when dormant). */
V71R7_L0_PVTR_SEC static __attribute__((noinline))
void l0_pv_on_display_swap(const Layer0Ctx *s, uint32_t device, const void *layer_desc)
{
    uintptr_t d = (uintptr_t)layer_desc;
    if ((device != 0U && device != 2U) || !d || (d & 7U) || l0_u32(d) != 0U) {
        return;
    }
    unsigned idx = (device == 0U) ? 0U : 1U;
    uint64_t y_norm = l0_pv_norm_va(l0_u64(d + DESC_Y));
    if (!y_norm) {
        return;
    }
    V71r7PvScratch *sc = v71r7_pv_scratch();
    uint64_t vseq = __atomic_load_n(&sc->vsync_seq[idx], __ATOMIC_RELAXED);
    uint64_t now_us = l0_pv_now_us(l0_ticks());
    uint64_t prev_y = __atomic_load_n(&sc->last_disp_y[idx], __ATOMIC_RELAXED);
    if (prev_y && prev_y != y_norm) {
        uint64_t prev_vs = __atomic_load_n(&sc->last_disp_vsync[idx], __ATOMIC_RELAXED);
        uint64_t prev_us = __atomic_load_n(&sc->last_disp_flip_us[idx], __ATOMIC_RELAXED);
        if (vseq != 0ULL && vseq == prev_vs && prev_us && now_us >= prev_us &&
            (now_us - prev_us) >= 500ULL && (now_us - prev_us) < 12000ULL) {
            V71r7PvTelem *pv = l0_pv_telem_ensure();
            uint32_t fc = __atomic_add_fetch(&pv->disp_mid_vsync_flip_cnt, 1U, __ATOMIC_RELAXED);
            l0_pv_mark_anom(pv, V71R7_PV_ANOM_MID_VSYNC_FLIP, now_us,
                            l0_pv_pack_state(s, idx ? 3U : 0U, 0),
                            (uint32_t)(now_us - prev_us), fc);
        }
    }
    if (prev_y != y_norm) {
        __atomic_store_n(&sc->last_disp_y[idx], y_norm, __ATOMIC_RELAXED);
        __atomic_store_n(&sc->last_disp_vsync[idx], vseq, __ATOMIC_RELAXED);
        __atomic_store_n(&sc->last_disp_flip_us[idx], now_us, __ATOMIC_RELAXED);
    }
}

V71R7_L0_PVTR_B_SEC static __attribute__((noinline))
void l0_pv_record_l0_tear(const Layer0Ctx *s, uint32_t route, int is_lag0,
                          int chroma, unsigned row, unsigned band)
{
    V71r7PvTelem *pv = l0_pv_telem_ensure();
    uint64_t now_us = l0_pv_now_us(l0_ticks());
    uint32_t info = (row & 0xFFFFU) | ((band & 0xFFU) << 16U) |
                    ((route & 0xFU) << 24U) | ((chroma ? 1U : 0U) << 28U);
    __atomic_store_n(&pv->l0_last_tear_info, info, __ATOMIC_RELAXED);
    uint32_t cnt = is_lag0
                       ? __atomic_add_fetch(&pv->l0_lag0_tear_drops, 1U, __ATOMIC_RELAXED)
                       : __atomic_add_fetch(&pv->l0_copy_tear_aborts, 1U, __ATOMIC_RELAXED);
    l0_pv_mark_anom(pv, is_lag0 ? V71R7_PV_ANOM_L0_LAG0_TEAR : V71R7_PV_ANOM_L0_COPY_TEAR,
                    now_us, l0_pv_pack_state(s, route, 0), info, cnt);
}

static void record_meta(Layer0Ctx *s, uint32_t route, uintptr_t p, uintptr_t rect,
                        uintptr_t stamp, uintptr_t cb)
{
    if ((route != 0U && route != 3U) || cb != l0_stock_complete_cb() || !armed(s)) {
        return;
    }
    COUNT(s, enqueue_seen);
    uint32_t ticket = observe_route(s);
    unsigned index = ticket & ROUTE_MASK;
    if (index >= NO_ROUTE) {
        return;
    }
    const Geometry *g = l0_geom(ticket);
    if (g->route != route) {
        return;
    }
    if (!packet_matches(g, p, rect) || !stamp || (stamp & 3U)) {
        COUNT(s, enqueue_rejected_fmt);
        return;
    }
    uintptr_t y = (uintptr_t)l0_u64(p + 0x20U);
    uintptr_t uv = (uintptr_t)l0_u64(p + 0x28U);
    if (!l0_source_planes(g, y, uv)) {
        COUNT(s, enqueue_rejected_fmt);
        return;
    }
    uint64_t source_stamp = read_stamp(stamp);
    uint64_t tick = l0_ticks();
    uint64_t captured_ms = tick_ms(tick);

    RouteState *r = &s->route[index];
    if ((index == EVF || index == LCD) && r->history_next > 0U) {
        const FrameMeta *prev_slot = &r->history[r->history_next & (HISTORY - 1U)];
        uint64_t prev_tick = atomic_load_explicit(&prev_slot->captured_tick, memory_order_relaxed);
        uint32_t src_dt = elapsed_us(prev_tick, tick);
        uint8_t cur = __atomic_load_n(&s->evf_fast_streak, __ATOMIC_RELAXED);
        if (index == EVF) {
            uint8_t keep = cur & 0x70U;
            uint8_t hi = cur & 0x80U;
            uint8_t cnt = cur & 0x0FU;
            if (src_dt >= 4000U && src_dt <= 11500U) {
                if (!hi) {
                    cnt = (cnt < 15U) ? (uint8_t)(cnt + 1U) : 15U;
                    if (cnt >= 3U) {
                        hi = 0x80U;
                        cnt = 0U;
                    }
                } else {
                    cnt = 0U;
                }
                __atomic_store_n(&s->evf_fast_streak, (uint8_t)(keep | hi | cnt), __ATOMIC_RELAXED);
            } else if (src_dt >= 13000U && src_dt <= 50000U) {
                if (hi) {
                    cnt = (cnt < 15U) ? (uint8_t)(cnt + 1U) : 15U;
                    if (cnt >= 4U) {
                        hi = 0U;
                        cnt = 0U;
                    }
                } else {
                    cnt = 0U;
                }
                __atomic_store_n(&s->evf_fast_streak, (uint8_t)(keep | hi | cnt), __ATOMIC_RELAXED);
            }
        } else {
            uint8_t keep = cur & 0x8FU;
            uint8_t hi = cur & 0x40U;
            uint8_t cnt = (uint8_t)((cur >> 4U) & 0x03U);
            if (src_dt >= 4000U && src_dt <= 11500U) {
                if (!hi) {
                    if (cnt >= 2U) {
                        hi = 0x40U;
                        cnt = 0U;
                    } else {
                        ++cnt;
                    }
                } else {
                    cnt = 0U;
                }
                __atomic_store_n(&s->evf_fast_streak,
                                 (uint8_t)(keep | hi | (uint8_t)(cnt << 4U)),
                                 __ATOMIC_RELAXED);
            } else if (src_dt >= 13000U && src_dt <= 50000U) {
                if (hi) {
                    if (cnt >= 3U) {
                        hi = 0U;
                        cnt = 0U;
                    } else {
                        ++cnt;
                    }
                } else {
                    cnt = 0U;
                }
                __atomic_store_n(&s->evf_fast_streak,
                                 (uint8_t)(keep | hi | (uint8_t)(cnt << 4U)),
                                 __ATOMIC_RELAXED);
            }
        }
    }
    uint64_t gen = ++r->history_next;
    FrameMeta *slot = &r->history[gen & (HISTORY - 1U)];
    atomic_store_explicit(&slot->seq, 0U, memory_order_release);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&slot->y, y, memory_order_relaxed);
    atomic_store_explicit(&slot->uv, uv, memory_order_relaxed);
    atomic_store_explicit(&slot->stamp, source_stamp, memory_order_relaxed);
    atomic_store_explicit(&slot->captured_ms, captured_ms, memory_order_relaxed);
    atomic_store_explicit(&slot->captured_tick, tick, memory_order_relaxed);
    atomic_store_explicit(&slot->ticket, ticket, memory_order_relaxed);
    atomic_store_explicit(&slot->seq, gen, memory_order_release);
    atomic_store_explicit(&r->history_head, gen, memory_order_release);
}

/* Hook #1: 0x40E9A540 (BL 0x40CD7AD8 -> v71r7_layer0_enqueue_hook). */
uint32_t v71r7_layer0_enqueue_hook_c(uint32_t route, const void *pkt, const void *rect,
                                     const void *stamp, void *cb)
{
    /* ~20 ns lock-free NV12 seqlock tap BEFORE dormant early-return so Face Priority
     * Re-ID, On-Camera Enrollment & Wave 2 work even when FilmSim/LUT preview are OFF. */
    z8_faceprio_layer0_tap_c(route, pkt);
    {
        int has_st = (stamp != (const void *)0 && (((uintptr_t)stamp & 3U) == 0U));
        uint64_t st_val = has_st ? read_stamp((uintptr_t)stamp) : 0ULL;
        uint64_t tick = l0_ticks();
        uint64_t enq_us = l0_pv_now_us(tick);
        z8_faceprio_layer0_tap_sync_c(route, pkt, has_st, st_val, enq_us);
        l0_pv_on_enqueue(layer0_ctx_get(), route, (uintptr_t)pkt, (uintptr_t)cb,
                         has_st, st_val, tick, enq_us);
    }
    Layer0Ctx *s = layer0_ctx_get();
    if (!s || layer0_is_dormant_fast(s)) {
        return l0_stock_enqueue(route, pkt, rect, stamp, cb);
    }
    atomic_fetch_add(&s->metrics.hook_active, 1U);
    record_meta(s, route, (uintptr_t)pkt, (uintptr_t)rect, (uintptr_t)stamp, (uintptr_t)cb);
    uint32_t rc = l0_stock_enqueue(route, pkt, rect, stamp, cb);
    l0_atomic_dec_u32(&s->metrics.hook_active);
    return rc;
}

/* Hook #2: 0x40CD862C (BL 0x402B6D88 -> v71r7_layer0_display_hook). */
uint32_t v71r7_layer0_display_hook_c(uint32_t device, void *layer_desc)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s || layer0_is_dormant_fast(s)) {
        l0_pv_on_display_swap(s, device, layer_desc);
        return l0_stock_display(device, layer_desc);
    }
    atomic_fetch_add(&s->metrics.hook_active, 1U);
    COUNT(s, disp_calls);
    uintptr_t d = (uintptr_t)layer_desc;
    if ((device != 0U && device != 2U) || !d || (d & 7U) || l0_u32(d) != 0U) {
        COUNT(s, disp_stock_pass);
        COUNT(s, disp_rejects);
        uint32_t rc = l0_stock_display(device, layer_desc);
        l0_atomic_dec_u32(&s->metrics.hook_active);
        return rc;
    }

    unsigned index = (device == 0U) ? LCD : EVF;
    uint32_t ticket = observe_route(s);
    const Geometry *g = ((ticket & ROUTE_MASK) == index) ? l0_geom(ticket) : &geometry[index];
    RouteState *r = &s->route[index];
    uint64_t orig_y = l0_u64(d + DESC_Y);
    uint64_t orig_uv = l0_u64(d + DESC_UV);
    atomic_store(&s->metrics.last_stock_y, orig_y);

    int tracking = claim_display_bounded(s);
    int format = layer_matches(g, d);
    int running = tracking && format && update_enabled(index);
    int previous = -1;
    int selected = -1;
    uint64_t now = UINT64_MAX;

    if (running && hardware_pending(s)) {
        refresh_cached_banks(s);
        now = now_ms();
        retire_banks(s, index, atomic_load(vsync_seq(s, index)),
                     (ticket & ROUTE_MASK) == index ? now : UINT64_MAX);
    } else if (tracking && !running && hardware_pending(s)) {
        retire_stopped_display_banks_locked(s);
    }
    if (running && can_substitute(s, index, ticket, d)) {
        if (now == UINT64_MAX) {
            now = now_ms();
        }
        previous = atomic_load(hw_current(s, index));
        int limit = (index == LCD) ? (int)LCD_HW_BANK_LIMIT : (int)(BANKS - 1U);
        unsigned ready_count = 0U;
        int ready = (route_banks(s, index) < limit)
                        ? select_ready_bank(s, ticket, r->presented_generation, now, &ready_count)
                        : -1;
        /* V71.7-r13/r14/r20/r24 Constant-3T (50.05 ms) EVF jitter cushion: ONLY for 60 Hz
         * non-paced EVF with 60 Hz ISP! Disable on 120 Hz VSync OR 120 Hz ISP enqueue (where
         * source_lag=1 is 8.33 ms so 42 ms holds 3-5 display calls -> 24 fps stutter!) and
         * whenever live_indep is active. */
        int hold_3t = (ready >= 0 && index == EVF && ready_count == 1U &&
                       !evf_is_120hz(s) &&
                       !evf_src_is_120hz(s) &&
                       __atomic_load_n(&s->evf_live_indep, __ATOMIC_RELAXED) == 0U &&
                       __atomic_load_n(&s->evf_pace_30, __ATOMIC_RELAXED) != 1U &&
                       atomic_load_explicit(&s->metrics.source_lag, memory_order_relaxed) >= 1U &&
                       r->presented_generation > 0U &&
                       atomic_load_explicit(&s->bank[ready].generation, memory_order_relaxed) >
                           r->presented_generation &&
                       duration_us(s->bank[ready].captured_tick) < 42000U &&
                       can_keep_previous(s, index, previous, ticket, now));
        /* V71.7-r25+: 60 Hz cadence lock when 120 Hz ISP/display_hook drives a 60 Hz EVF or LCD
         * VSync (e.g. panning or continuous half-press AF-C): NEVER substitute two frames inside
         * the SAME 60 Hz VSync (which overwrites the first frame before scan-out and causes
         * 8/25/33 ms judder). Anchoring on vsync_seq(s, index) prevents +8.33 ms half-phase
         * drift while holding `previous` on the mid-VSync 8.33 ms call (< 13 ms on same VSync). */
        /* V71.7-r25/r30: Immediate 1-bank-per-VSync cadence lock whenever hardware VSync is
         * active (cur_vsync != 0): NEVER substitute two different banks inside the SAME VSync
         * (cur_vsync_lo == r->last_present_vsync_lo within sub-VSync window < 13 ms @ 60 Hz or
         * < 6 ms @ 120 Hz EVF), even during the first 3 frames of a 60->120 Hz pan/AF-C boost
         * before src_120_on_60 debounces, or during 60 Hz APPLV post-stall frame bunching! */
        uint64_t cur_vsync =
            atomic_load_explicit(vsync_seq(s, index), memory_order_relaxed);
        uint32_t cur_vsync_lo = (uint32_t)cur_vsync;
        int src_120_on_60 = (index == EVF) ? (evf_src_is_120hz(s) && !evf_is_120hz(s))
                                           : (index == LCD && lcd_120_on_60(s));
        uint32_t same_vsync_win_us = (index == EVF && evf_is_120hz(s)) ? 6000U : 13000U;
        uint32_t since_present_us = (r->last_present_tick != 0U)
                                        ? duration_us(r->last_present_tick)
                                        : UINT32_MAX;
        int hold_60hz = (ready >= 0 &&
                         (src_120_on_60 || (cur_vsync != 0ULL && since_present_us >= 500U)) &&
                         r->last_present_tick != 0U &&
                         r->last_present_ticket == ticket &&
                         cur_vsync_lo == r->last_present_vsync_lo &&
                         since_present_us < same_vsync_win_us &&
                         can_keep_previous(s, index, previous, ticket, now));
        if (hold_60hz && index == LCD) {
            __atomic_fetch_add(&l0_pv_telem_ensure()->l0_lcd_120_holds, 1U, __ATOMIC_RELAXED);
        }
        int hold_frame = hold_3t || hold_60hz;
        if (ready >= 0 && !hold_frame && claim(&s->bank[ready].state, BANK_READY, BANK_WORKING)) {
            Bank *bank = &s->bank[ready];
            if (atomic_load(&bank->ticket) == ticket &&
                atomic_load(&bank->generation) > r->presented_generation &&
                fresh(now, bank->captured_ms)) {
                selected = ready;
            } else {
                atomic_store(&bank->state, BANK_FREE);
            }
        }
        if (selected < 0 && (hold_frame || can_keep_previous(s, index, previous, ticket, now))) {
            selected = previous;
        }
    }

    /* Final admission recheck right before transient pointer swap. */
    if (selected >= 0 &&
        (observe_route(s) != ticket || !can_substitute(s, index, ticket, d) ||
         !(selected == previous ? keep_current(r, &s->bank[selected], now_ms())
                                : fresh(now_ms(), s->bank[selected].captured_ms)))) {
        if (selected != previous) {
            atomic_store(&s->bank[selected].state, BANK_FREE);
        }
        selected = -1;
    }

    if (selected >= 0) {
        Bank *bank = &s->bank[selected];
        atomic_store(&s->metrics.stock_baseline_confirmed, 0U);
        r->baseline_seen = 0U;
        pin_hardware(s, (unsigned)selected);
        l0_s64(d + DESC_Y, (uint64_t)bank->raw_y);
        l0_s64(d + DESC_UV, (uint64_t)(bank->raw_y + g->private_uv_offset));
    }

    l0_pv_on_display_swap(s, device, layer_desc);
    uint32_t rc = l0_stock_display(device, layer_desc);

    /* Immediately restore caller's original Layer 0 pointers on return! */
    if (selected >= 0) {
        l0_s64(d + DESC_Y, orig_y);
        l0_s64(d + DESC_UV, orig_uv);
    }

    if (tracking) {
        int confirmed = running && (rc & 1U) && update_enabled(index) &&
                        l0_disp_programmed() == (uint64_t)(d + 0x100U);
        if (hardware_pending(s)) {
            refresh_cached_banks(s);
        }
        if (selected >= 0) {
            Bank *bank = &s->bank[selected];
            if (confirmed) {
                replace_sink(s, index, selected, ticket);
                atomic_store(&s->metrics.hw_current, selected);
                if (selected != previous) {
                    r->jpeg_kept_ms = 0U;
                    record_present(s, index, bank, now_ms());
                    COUNT(s, disp_substituted);
                    if (index == LCD) {
                        COUNT(s, lcd_substituted);
                    } else {
                        COUNT(s, evf_substituted);
                    }
                } else {
                    COUNT(s, disp_kept_current);
                }
            } else {
                /* P0 Fix #1: NEVER leak BANK_IN_HW on rejected display frames!
                 * Immediately unpin rejected fresh bank (or stopped-display bank) unless
                 * stock DISP_CACHE_DESC still references it. */
                if (!(s->cached_banks & (1U << selected)) &&
                    atomic_load(&bank->state) != BANK_QUARANTINED) {
                    if (selected != previous) {
                        atomic_fetch_and(&s->metrics.active_banks_mask, ~(1U << selected));
                        atomic_store(&bank->state, BANK_FREE);
                        atomic_store(hw_current(s, index), previous);
                        if (atomic_load(&s->metrics.hw_current) == selected) {
                            atomic_store(&s->metrics.hw_current, previous);
                        }
                    } else if (!update_enabled(index) &&
                               (l0_disp_state() != 3U || l0_disp_layer0_enabled() == 0U)) {
                        atomic_fetch_and(&s->metrics.active_banks_mask, ~(1U << selected));
                        atomic_store(&bank->state, BANK_FREE);
                        atomic_store(hw_current(s, index), -1);
                        if (atomic_load(&s->metrics.hw_current) == selected) {
                            atomic_store(&s->metrics.hw_current, -1);
                        }
                    }
                }
                r->off_streak = 0U;
                COUNT(s, disp_rejects);
            }
        } else {
            COUNT(s, disp_stock_pass);
            if (confirmed && orig_y && orig_uv &&
                !references_leased_bank(s, (uintptr_t)orig_y, (uintptr_t)orig_uv) &&
                (!atomic_load(&s->metrics.quarantined) || atomic_load(&s->metrics.online))) {
                replace_sink(s, index, -1, ticket);
                r->baseline_seen = 1U;
                s->route[index ^ 1U].baseline_seen = 1U;
                atomic_store(&s->metrics.hw_current, -1);
                atomic_store(&s->metrics.stock_baseline_confirmed, 1U);
            }
            if (!running && visible(index)) {
                COUNT(s, disp_rejects);
            }
        }
        atomic_store(&s->display_claim, 0U);
    } else {
        COUNT(s, disp_stock_pass);
        COUNT(s, disp_rejects);
    }
    l0_atomic_dec_u32(&s->metrics.hook_active);
    return rc;
}

/* Hooks #3 & #4: 0x40CD72A4 (LCD) & 0x40CD72D4 (EVF) (BL 0x40CD9640 -> v71r7_layer0_vsync_hook). */
void v71r7_layer0_vsync_hook_c(uint32_t route)
{
    l0_pv_on_vsync(route);
    Layer0Ctx *s = layer0_ctx_get();
    if (!s || layer0_is_dormant_fast(s)) {
        l0_stock_vsync(route);
        return;
    }
    atomic_fetch_add(&s->metrics.hook_active, 1U);
    if (route == 0U || route == 3U) {
        unsigned index = (route == 0U) ? LCD : EVF;
        RouteState *r = &s->route[index];
        uint64_t seq = atomic_fetch_add(vsync_seq(s, index), 1U) + 1U;
        COUNT(s, vsync_ticks);
        if (index == EVF) {
            uint32_t now_us32 = ticks_now_us32();
            uint32_t prev_us32 = __atomic_exchange_n(&s->evf_pace_reserved, now_us32, __ATOMIC_RELAXED);
            if (prev_us32 != 0U && now_us32 != 0U) {
                uint32_t dt = now_us32 - prev_us32;
                uint8_t cur = __atomic_load_n(&s->evf_pace_pad, __ATOMIC_RELAXED);
                uint8_t hi = cur & 0x80U;
                uint8_t cnt = cur & 0x0FU;
                if (dt >= 5000U && dt <= 11500U) {
                    if (!hi) {
                        cnt = (cnt < 15U) ? (uint8_t)(cnt + 1U) : 15U;
                        if (cnt >= 4U) {
                            hi = 0x80U;
                            cnt = 0U;
                        }
                    } else {
                        cnt = 0U;
                    }
                    __atomic_store_n(&s->evf_pace_pad, (uint8_t)(hi | cnt), __ATOMIC_RELAXED);
                } else if (dt >= 13000U && dt <= 50000U) {
                    if (hi) {
                        cnt = (cnt < 15U) ? (uint8_t)(cnt + 1U) : 15U;
                        if (cnt >= 4U) {
                            hi = 0U;
                            cnt = 0U;
                        }
                    } else {
                        cnt = 0U;
                    }
                    __atomic_store_n(&s->evf_pace_pad, (uint8_t)(hi | cnt), __ATOMIC_RELAXED);
                }
            }
        }
        if (claim_display_bounded(s)) {
            atomic_store(&s->metrics.disp_shadow_flag, l0_disp_shadow_flag());
            if (atomic_load(&s->metrics.active_banks_mask)) {
                refresh_cached_banks(s);
                int retained = (atomic_load(&s->quarantine_mask) & (1U << index)) != 0U;
                if (!retained && (l0_disp_state() != 3U || l0_disp_layer0_enabled() == 0U)) {
                    r->off_streak = (r->last_off_vsync + 1U == seq) ? (r->off_streak + 1U) : 1U;
                    r->last_off_vsync = seq;
                    if (r->off_streak >= 2U) {
                        int32_t current = atomic_load(hw_current(s, index));
                        replace_banks(s, index, -1, seq, 0U, 0U);
                        if (current >= 0 && atomic_load(&s->metrics.hw_current) == current) {
                            atomic_store(&s->metrics.hw_current, -1);
                        }
                    }
                } else {
                    r->off_streak = 0U;
                    /* LCD <-> EVF rapid switch safety: once active panel definitely owns `index`,
                     * ensure any remaining non-quarantined banks on the opposite route enter
                     * cross-route retirement even if no confirmed display_hook arrived yet. */
                    if (l0_panel_bank() == index && route_banks(s, index ^ 1U) > 0) {
                        uint64_t now_cross = now_ms();
                        replace_banks(s, index ^ 1U, -1, atomic_load(vsync_seq(s, index ^ 1U)),
                                      now_cross == UINT64_MAX ? 0U : now_cross, seq);
                    }
                }
                retire_banks(s, index, seq, visible(index) ? now_ms() : UINT64_MAX);
            }
            atomic_store(&s->display_claim, 0U);
        } else {
            COUNT(s, vsync_claim_misses);
        }
    }
    l0_stock_vsync(route);
    l0_atomic_dec_u32(&s->metrics.hook_active);
}

/* ============================================================================
 * Workspace Prepare / Retire & Unified WYSIWYG Render Pipeline
 * ============================================================================ */

static int display_drained(Layer0Ctx *s)
{
    if (!claim(&s->display_claim, 0U, 1U)) {
        return 0;
    }
    int drained = !hardware_pending(s) && !atomic_load(&s->metrics.quarantined);
    atomic_store(&s->display_claim, 0U);
    return drained;
}

static int io_pending(void)
{
    return (__atomic_load_n(&v71r7_io_gate()->state, __ATOMIC_ACQUIRE) & FX_Z8_LUT_IO_REFS) != 0U;
}

static __attribute__((noinline)) void evf_note_pace_skip(Layer0Ctx *s, uint64_t skip_gen,
                                                         int live_indep)
{
    if (skip_gen != s->evf_last_skip_gen) {
        s->evf_last_skip_gen = skip_gen;
        ++s->evf_pace_skips;
        if (live_indep) {
            __atomic_store_n(&s->evf_indep_skips,
                             (uint16_t)(s->evf_indep_skips + 1U),
                             __ATOMIC_RELAXED);
        }
    }
}

V71R7_L0_AUX_SEC static __attribute__((noinline)) void evf_reset_pacing(Layer0Ctx *s, uint32_t ticket)
{
    s->evf_ema_frame_us = 0U;
    s->evf_slow_streak = 0U;
    s->evf_pace_30 = 0U;
    s->last_evf_paced_vsync = 0U;
    s->evf_pace_ticket = ticket;
    s->evf_win_start_ms = 0U;
    s->evf_win_src_head = 0U;
    s->evf_win_sub_start = 0U;
    s->evf_win_aborts_start = 0U;
    s->evf_pace_enter_ms = 0U;
    s->evf_last_skip_gen = 0U;
    s->evf_probe_backoff_ms = 0U;
    s->evf_probe_warmed = 0U;
    s->evf_live_indep = 0U;
    s->evf_pace_cfg_sig = 0U;
    if (ticket == NO_ROUTE) {
        __atomic_and_fetch(&s->evf_fast_streak, 0x70U, __ATOMIC_RELAXED);
        __atomic_store_n(&s->evf_pace_reserved, 0U, __ATOMIC_RELAXED);
    } else {
        __atomic_and_fetch(&s->evf_fast_streak, 0x8FU, __ATOMIC_RELAXED);
    }
}

/* Caller holds s->busy == 1. Releases photo_workspace when no hardware banks remain leased.
 * When force_on_suspend != 0 (called ONLY after POOL_SUSPEND_DRAIN_MS grace wait expires
 * during stock Class 0x24 teardown), safely force-retires non-BANK_QUARANTINED banks so
 * photo_workspace is NEVER leaked across stock 0x410463e4/0x41046ef8 teardown. */
V71R7_BANK2_COLD static uint32_t retire_workspace_locked(Layer0Ctx *s, int allow_retained, int force_on_suspend)
{
    s->closing = 1U;
    atomic_store(&s->metrics.enabled, 0U);
    atomic_store(&s->metrics.display_ready, 0U);
    atomic_store(&s->metrics.mode_ok, 0U);
    atomic_store(&s->layout_ticket, NO_ROUTE);
    s->evf_slice_start = 0U;

    uint64_t now = now_ms();
    if (!s->stop_started) {
        s->stop_started_ms = now;
        s->stop_started = 1U;
    }
    if (!claim(&s->display_claim, 0U, 1U)) {
        return V71R7_L0_BUSY;
    }
    if (atomic_load(&s->metrics.hook_active)) {
        atomic_store(&s->display_claim, 0U);
        return V71R7_L0_BUSY;
    }
    if (hardware_pending(s) != 0U) {
        retire_stopped_display_banks_locked(s);
    }
    int held = hardware_pending(s) != 0U;
    if (held && force_on_suspend && !layer0_has_quarantined_bank(s) &&
        !atomic_load(&s->metrics.quarantined)) {
        /* Grace wait expired during stock Class 0x24 teardown/switch and no hung DSP DMA
         * bank exists: force-clear non-quarantined bank pins so Class 0x24 frees cleanly. */
        uint32_t leased = atomic_load(&s->metrics.active_banks_mask);
        for (unsigned i = 0U; i < BANKS; ++i) {
            if ((leased & (1U << i)) && atomic_load(&s->bank[i].state) != BANK_QUARANTINED) {
                atomic_fetch_and(&s->metrics.active_banks_mask, ~(1U << i));
                atomic_store(&s->bank[i].state, BANK_FREE);
                COUNT(s, banks_retired);
            }
        }
        atomic_store(&s->metrics.hw_current, -1);
        atomic_store(&s->metrics.lcd_hw_current, -1);
        atomic_store(&s->metrics.evf_hw_current, -1);
        s->cached_banks = 0U;
        COUNT(s, force_retires);
        held = hardware_pending(s) != 0U;
    }
    if (held) {
        int expired = (now == UINT64_MAX || s->stop_started_ms == UINT64_MAX ||
                       now < s->stop_started_ms || (now - s->stop_started_ms) >= STOP_DRAIN_MS);
        if (!allow_retained || (!atomic_load(&s->metrics.quarantined) &&
                                !atomic_load(&s->power_closing) &&
                                any_update_enabled() && !expired)) {
            atomic_store(&s->display_claim, 0U);
            return V71R7_L0_BUSY;
        }
        if (!atomic_load(&s->metrics.quarantined) || !atomic_load(&s->metrics.online)) {
            retain_hardware(s);
        }
    }

    for (unsigned i = 0U; i < NO_ROUTE; ++i) {
        RouteState *r = &s->route[i];
        atomic_store(&r->history_head, 0U);
        r->history_next = 0U;
        r->last_tried_gen = 0U;
        r->last_present_tick = 0U;
        r->last_present_vsync_lo = 0U;
        r->presented_generation = 0U;
        memset(r->history, 0, sizeof(r->history));
    }
    atomic_store(&s->metrics.active_route, UINT32_MAX);
    atomic_store(&s->metrics.fps_milli, 0U);
    atomic_store(&s->metrics.last_presented_generation, 0U);
    s->last_reused_live_seq = 0U;
    s->last_lcd_capture_ms = 0U;

    uint32_t leased = atomic_load(&s->metrics.active_banks_mask);
    for (unsigned i = 0U; i < BANKS; ++i) {
        if (!(leased & (1U << i))) {
            atomic_store(&s->bank[i].state, BANK_FREE);
        }
    }
    atomic_store(&s->display_claim, 0U);

    if (!held) {
        atomic_store_explicit(&s->cache_ready_gen, 0U, memory_order_seq_cst);
        atomic_store_explicit(&s->baked_ready_gen, 0U, memory_order_seq_cst);
        if (atomic_load_explicit(&s->cache_readers, memory_order_seq_cst) != 0U) {
            return V71R7_L0_BUSY;
        }
        if (s->view.cpu) {
            if (photo_workspace_unpin(&s->pool) != PHOTO_WS_OK) {
                return V71R7_L0_CLOSE;
            }
            memset(&s->view, 0, sizeof(s->view));
            s->stage_cpu = NULL;
        }
        int ws_rc = photo_workspace_release(&s->pool);
        atomic_store(&s->metrics.pool_result, ws_rc);
        if (ws_rc != PHOTO_WS_OK) {
            return (ws_rc == PHOTO_WS_BUSY) ? V71R7_L0_BUSY : V71R7_L0_CLOSE;
        }
        atomic_store(&s->metrics.surface_bytes, 0U);
    }

    atomic_store_explicit(&s->cache_ready_gen, 0U, memory_order_release);
    atomic_store_explicit(&s->baked_ready_gen, 0U, memory_order_release);
    s->cache_ready = 0U;
    s->cache_lut_gen = 0U;
    s->baked_lut_gen = 0U;
    evf_reset_pacing(s, NO_ROUTE);
    __atomic_store_n(&s->evf_fast_streak, 0U, __ATOMIC_RELAXED);
    s->load_error = V71R7_L0_OK;
    s->closing = 0U;
    s->stop_started = 0U;
    return V71R7_L0_OK;
}

static uint32_t prepare_workspace(Layer0Ctx *s, uint64_t *slice_start, int want_xm6_guard)
{
    if (atomic_load(&s->metrics.quarantined)) {
        return V71R7_L0_BUSY;
    }
    if (anchor_pool_suspended(s) || atomic_load(&s->power_closing) ||
        atomic_load(&s->stop_lifecycle)) {
        return V71R7_L0_STATE;
    }
    if (s->load_error != V71R7_L0_OK) {
        return s->load_error;
    }

    if (!s->view.cpu) {
        uint32_t ws_flags = want_xm6_guard ? PHOTO_WS_FLAG_XM6_512M_GUARD : PHOTO_WS_FLAG_NONE;
        int status = photo_workspace_acquire_ex(&s->pool, WORK_BYTES, ws_flags);
        atomic_store(&s->metrics.pool_result, status);
        if (status != PHOTO_WS_OK) {
            return (status == PHOTO_WS_BUSY) ? V71R7_L0_BUSY : V71R7_L0_BUDGET;
        }
        status = photo_workspace_pin(&s->pool, &s->view);
        atomic_store(&s->metrics.pool_result, status);
        if (status != PHOTO_WS_OK) {
            (void)photo_workspace_release(&s->pool);
            s->load_error = V71R7_L0_STATE;
            return V71R7_L0_STATE;
        }
        atomic_store(&s->metrics.surface_bytes, WORK_BYTES);
        s->stage_cpu = s->view.cpu;
        for (unsigned i = 0U; i < BANKS; ++i) {
            Bank *bank = &s->bank[i];
            uintptr_t cpu = (uintptr_t)(s->view.cpu + GRADED_OFFSET + (size_t)i * BANK_BYTES);
            uintptr_t raw = TO_RAW(cpu);
            bank->raw_y = raw;
            bank->cpu_y = cpu;
            if (!l0_mapped_plane(bank->raw_y, bank->cpu_y, BANK_BYTES)) {
                s->load_error = V71R7_L0_INTEGRITY;
                return V71R7_L0_INTEGRITY;
            }
            /* Pad unused EVF backing tail cleanly (luma=0, chroma=128). */
            unsigned y_bytes = EVF_W * EVF_H;
            unsigned pad = SOURCE_UV_OFFSET - y_bytes;
            memset((void *)(cpu + y_bytes), 0, pad);
            memset((void *)(cpu + SOURCE_UV_OFFSET + y_bytes / 2U), 128, pad / 2U);
            l0_cv_clean_chunked((const void *)(cpu + y_bytes), pad);
            l0_cv_clean_chunked((const void *)(cpu + SOURCE_UV_OFFSET + y_bytes / 2U), pad / 2U);
            if (anchor_pool_suspended(s) || atomic_load(&s->power_closing) ||
                atomic_load(&s->stop_lifecycle) || !preview_checkpoint(s, slice_start)) {
                return V71R7_L0_STATE;
            }
        }
        s->cache_ready = 0U;
        s->cache_lut_gen = 0U;
        s->baked_lut_gen = 0U;
        atomic_store_explicit(&s->cache_ready_gen, 0U, memory_order_release);
        atomic_store_explicit(&s->baked_ready_gen, 0U, memory_order_release);
    }

    if (!atomic_load(&s->metrics.online) || anchor_pool_suspended(s) ||
        atomic_load(&s->power_closing)) {
        return V71R7_L0_STATE;
    }
    if (atomic_load_explicit(&s->cache_invalidate_req, memory_order_acquire)) {
        atomic_store_explicit(&s->cache_ready_gen, 0U, memory_order_seq_cst);
        atomic_store_explicit(&s->baked_ready_gen, 0U, memory_order_seq_cst);
        if (atomic_load_explicit(&s->cache_readers, memory_order_seq_cst) != 0U) {
            return V71R7_L0_BUSY;
        }
        atomic_store_explicit(&s->cache_invalidate_req, 0U, memory_order_release);
        s->cache_ready = 0U;
        s->cache_lut_gen = 0U;
        s->baked_lut_gen = 0U;
    }
    if (!atomic_load(&s->metrics.online) || anchor_pool_suspended(s) ||
        atomic_load(&s->power_closing)) {
        return V71R7_L0_STATE;
    }
    atomic_store(&s->metrics.enabled, 1U);
    atomic_store(&s->metrics.display_ready, 1U);
    return V71R7_L0_OK;
}

static int source_generation_current(const RouteState *r, const FrameMeta *slot, uint64_t gen)
{
    return atomic_load_explicit(&slot->seq, memory_order_acquire) == gen &&
           (atomic_load_explicit(&r->history_head, memory_order_acquire) - gen) <= 4U;
}

static int read_source_frame(Layer0Ctx *s, uint32_t ticket, Stage *snapshot, SourcePlanes *source)
{
    unsigned index = ticket & ROUTE_MASK;
    RouteState *r = &s->route[index];
    uint64_t head = atomic_load_explicit(&r->history_head, memory_order_acquire);
    uint32_t lag = atomic_load(&s->metrics.source_lag);
    if (head <= lag) {
        return 0;
    }
    uint64_t gen = head - lag;
    if (gen <= r->last_tried_gen) {
        return 0;
    }
    r->last_tried_gen = gen;

    const FrameMeta *slot = &r->history[gen & (HISTORY - 1U)];
    if (atomic_load_explicit(&slot->seq, memory_order_acquire) != gen) {
        goto metadata_changed;
    }
    uintptr_t y = atomic_load_explicit(&slot->y, memory_order_relaxed);
    uintptr_t uv = atomic_load_explicit(&slot->uv, memory_order_relaxed);
    uint64_t stamp = atomic_load_explicit(&slot->stamp, memory_order_relaxed);
    uint64_t captured_ms = atomic_load_explicit(&slot->captured_ms, memory_order_relaxed);
    uint64_t captured_tick = atomic_load_explicit(&slot->captured_tick, memory_order_relaxed);
    uint32_t source_ticket = atomic_load_explicit(&slot->ticket, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&slot->seq, memory_order_acquire) != gen ||
        (atomic_load_explicit(&r->history_head, memory_order_acquire) - gen) > 3U ||
        source_ticket != ticket) {
        goto metadata_changed;
    }
    uint64_t now = now_ms();
    if (now == UINT64_MAX || now < captured_ms || (now - captured_ms) > SOURCE_MAX_AGE_MS) {
        return 0;
    }
    if (!l0_source_planes(l0_geom(ticket), y, uv)) {
        return 0;
    }
    source->y = y;
    source->uv = uv;
    source->slot = slot;
    snapshot->cpu = s->stage_cpu;
    snapshot->captured_ms = captured_ms;
    snapshot->captured_tick = captured_tick;
    snapshot->stamp = stamp;
    snapshot->generation = gen;
    snapshot->copy_mode = atomic_load(&s->metrics.copy_mode);
    snapshot->ticket = ticket;
    snapshot->use_stnp = 0U;
    memset(&snapshot->pre_spot, 0, sizeof(snapshot->pre_spot));
    return 1;

metadata_changed:
    COUNT(s, mismatch_meta);
    COUNT(s, enqueue_content_changed);
    return 0;
}

static __attribute__((noinline)) int copy_band(Layer0Ctx *s, const Stage *stage, uintptr_t plane,
                                               unsigned width, unsigned first, unsigned count,
                                               unsigned rows, int chroma)
{
    const Geometry *g = l0_geom(stage->ticket);
    uintptr_t raw = plane + (uintptr_t)first * width;
    uintptr_t read_addr = raw;
    uint8_t *dst = stage->cpu + (chroma ? g->private_uv_offset : 0U) + (size_t)first * width;
    if (stage->copy_mode != 1U) {
        read_addr = l0_source_cached_view(raw);
        if (v71r7_neon_sentinel_is_allowed()) {
            int use_smp = (fx_z8_lut_frame_count(v71r7_io_gate()) == 0U &&
                           !filmsim_runtime_photo_active()) ? 1 : 0;
            int ivac_flags = stage->use_stnp ? 3 : 1;
            v71r7_copy_plane_smp(dst, (const uint8_t *)read_addr, width, count, ivac_flags, use_smp);
            goto verify_spot;
        }
        photo_workspace_dcache_clean_chunked(read_addr, count * width);
    } else {
        l0_barrier();
    }
    IMAGE_COPY(dst, (const void *)read_addr, (size_t)count * width);
    l0_barrier();

verify_spot:;
    unsigned bad_row = 0U;
    uint32_t seed = (uint32_t)stage->stamp ^ (uint32_t)(stage->stamp >> 32);
    if (spot_matches_row_range(raw, dst, first, count, rows, width, seed, &bad_row)) {
        return 1;
    }
    l0_record_mismatch(s, chroma, (chroma ? g->height : 0U) + bad_row);
    l0_pv_record_l0_tear(s, g->route, 0, chroma, bad_row, 0xFFU);
    return 0;
}

/* Real uITRON RTOS timed mutex acquisition on Pool 0 (0x40D2C698 -> tloc_mtx):
 * - Fast path: 0 ms nonblocking poll (< 1 us when uncontended).
 * - Contended path: blocks cleanly in uITRON scheduler (<= 2 ms, priority inheritance,
 *   0% CPU busy-spin, instant wakeup on unl_mtx 0x40D2C660) so AFLENS/WTDG_C3/lower-prio
 *   tasks run freely instead of starving under a busy loop! */
static __attribute__((noinline)) int l0_pool_acquire(Layer0Ctx *s)
{
    if (l0_pool_lock_timed(0U) == 1) {
        return 1;
    }
    atomic_fetch_add_explicit(&s->pool_lock_waits, 1U, memory_order_relaxed);
    __atomic_fetch_add(&l0_pv_telem_ensure()->l0_pool_lock_waits, 1U, __ATOMIC_RELAXED);
    if (l0_pool_lock_timed(POOL_LOCK_WAIT_MS) == 1) {
        atomic_fetch_add_explicit(&s->pool_lock_wait_ok, 1U, memory_order_relaxed);
        return 1;
    }
    __atomic_fetch_add(&l0_pv_telem_ensure()->l0_pool_lock_fails, 1U, __ATOMIC_RELAXED);
    return 0;
}

enum {
    L0_GUARD_Y_BANDS  = 16U,
    L0_GUARD_UV_BANDS = 8U
};

typedef struct {
    uint64_t y_l[L0_GUARD_Y_BANDS];
    uint64_t y_r[L0_GUARD_Y_BANDS];
    uint64_t uv_l[L0_GUARD_UV_BANDS];
    uint64_t uv_r[L0_GUARD_UV_BANDS];
} L0FullFrameGuard;

static inline unsigned l0_guard_row(unsigned band, unsigned bands, unsigned rows)
{
    return (rows <= 1U) ? 0U
                        : ((band + 1U >= bands) ? (rows - 1U)
                                                : ((band * (rows - 1U)) / (bands - 1U)));
}

static inline void l0_band_cols(unsigned row, unsigned rows, unsigned width, uint32_t seed,
                                unsigned *left_out, unsigned *right_out)
{
    if (row == 0U || row + 1U >= rows) {
        *left_out = 0U;
        *right_out = width - 8U;
    } else {
        l0_spot_cols(row, width, seed, left_out, right_out);
    }
}

/* Multi-buffer Pool 0 ring-wrap & active ISP DMA overwrite detector (all source_lag modes):
 * - Forward check: rejects immediately if `source->y` reappeared in r->history[(gen+1)..head]
 *   after at least one distinct buffer (`yk != source->y`), proving Pool 0 wrapped around.
 * - Backward ring-period check: enqueue_hook fires on ISP frame COMPLETION, so on an N-buffer
 *   Pool 0 ring (N >= 3, inferred from `source->y`'s prior occurrence at `gen - d`), as soon
 *   as `(head - gen) >= (d - 1)` under lag < 2, ISP hardware DMA has ALREADY rotated back onto
 *   `source->y` for frame `gen + d`. Single- and 2-buffer host mocks (`d < 3`) are unaffected. */
V71R7_L0_AUX_SEC static __attribute__((noinline))
int l0_source_wrapped_or_dma_unsafe(const RouteState *r, const SourcePlanes *source,
                                    uint64_t gen, uint32_t lag, int *recycled_out)
{
    *recycled_out = 0;
    if (atomic_load_explicit(&source->slot->seq, memory_order_acquire) != gen) {
        return 1;
    }
    uint64_t head = atomic_load_explicit(&r->history_head, memory_order_acquire);
    if (head < gen || (head - gen) > 4U) {
        return 1;
    }
    int seen_other_fwd = 0;
    for (uint64_t k = gen + 1U; k <= head; ++k) {
        const FrameMeta *sk = &r->history[k & (HISTORY - 1U)];
        if (atomic_load_explicit(&sk->seq, memory_order_acquire) != k) {
            return 1;
        }
        uintptr_t yk = atomic_load_explicit(&sk->y, memory_order_relaxed);
        if (yk != source->y) {
            seen_other_fwd = 1;
        } else if (seen_other_fwd) {
            *recycled_out = 1;
            __atomic_fetch_add(&l0_pv_telem_ensure()->l0_recycled_skips, 1U, __ATOMIC_RELAXED);
            return 1;
        }
    }
    if (lag < 2U && (head - gen) >= 2U) {
        int seen_other_back = 0;
        for (unsigned d = 1U; d < HISTORY && gen >= (uint64_t)d; ++d) {
            uint64_t pg = gen - (uint64_t)d;
            const FrameMeta *sp = &r->history[pg & (HISTORY - 1U)];
            if (atomic_load_explicit(&sp->seq, memory_order_acquire) != pg) {
                break;
            }
            uintptr_t yp = atomic_load_explicit(&sp->y, memory_order_relaxed);
            if (yp != source->y) {
                seen_other_back = 1;
            } else {
                if (seen_other_back && d >= 3U && (head - gen) >= (uint64_t)(d - 1U)) {
                    *recycled_out = 1;
                    __atomic_fetch_add(&l0_pv_telem_ensure()->l0_recycled_skips, 1U, __ATOMIC_RELAXED);
                    return 1;
                }
                break;
            }
        }
    }
    return 0;
}

V71R7_L0_AUX_SEC static __attribute__((noinline))
void l0_guard_capture_pre(L0FullFrameGuard *gd, const SourcePlanes *source,
                          unsigned width, unsigned height, uint32_t seed)
{
    unsigned uv_rows = height / 2U;
    for (unsigned b = 0U; b < L0_GUARD_Y_BANDS; ++b) {
        unsigned r = l0_guard_row(b, L0_GUARD_Y_BANDS, height);
        unsigned l, rt;
        l0_band_cols(r, height, width, seed, &l, &rt);
        uintptr_t rr = source->y + (uintptr_t)r * width;
        gd->y_l[b] = l0_u64(rr + l);
        gd->y_r[b] = l0_u64(rr + rt);
    }
    for (unsigned b = 0U; b < L0_GUARD_UV_BANDS; ++b) {
        unsigned r = l0_guard_row(b, L0_GUARD_UV_BANDS, uv_rows);
        unsigned l, rt;
        l0_band_cols(r, uv_rows, width, seed, &l, &rt);
        uintptr_t rr = source->uv + (uintptr_t)r * width;
        gd->uv_l[b] = l0_u64(rr + l);
        gd->uv_r[b] = l0_u64(rr + rt);
    }
}

V71R7_L0_AUX_SEC static __attribute__((noinline))
int l0_guard_verify(Layer0Ctx *s, const L0FullFrameGuard *gd, const Stage *stage,
                    const SourcePlanes *source, const Geometry *g,
                    int chroma, unsigned first, unsigned count,
                    int is_final_chunk, uint32_t seed)
{
    unsigned width = g->width;
    unsigned height = g->height;
    unsigned uv_rows = height / 2U;

    if (!is_final_chunk) {
        unsigned bands = chroma ? L0_GUARD_UV_BANDS : L0_GUARD_Y_BANDS;
        unsigned rows = chroma ? uv_rows : height;
        uintptr_t plane = chroma ? source->uv : source->y;
        const uint8_t *dst_base = stage->cpu + (chroma ? g->private_uv_offset : 0U);
        const uint64_t *gl = chroma ? gd->uv_l : gd->y_l;
        const uint64_t *gr = chroma ? gd->uv_r : gd->y_r;
        for (unsigned b = 0U; b < bands; ++b) {
            unsigned r = l0_guard_row(b, bands, rows);
            if (r < first || r >= first + count) {
                continue;
            }
            unsigned l, rt;
            l0_band_cols(r, rows, width, seed, &l, &rt);
            const uint8_t *dr = dst_base + (size_t)r * width;
            uintptr_t rr = plane + (uintptr_t)r * width;
            if (l0_read_u64_unaligned(dr + l) != gl[b] ||
                l0_read_u64_unaligned(dr + rt) != gr[b] ||
                l0_u64(rr + l) != gl[b] || l0_u64(rr + rt) != gr[b]) {
                ++s->lag0_tear_drops;
                l0_record_mismatch(s, chroma, (chroma ? height : 0U) + r);
                l0_pv_record_l0_tear(s, g->route, 0, chroma, r, b);
                return 0;
            }
        }
        return 1;
    }

    for (unsigned b = 0U; b < L0_GUARD_Y_BANDS; ++b) {
        unsigned r = l0_guard_row(b, L0_GUARD_Y_BANDS, height);
        unsigned l, rt;
        l0_band_cols(r, height, width, seed, &l, &rt);
        const uint8_t *dr = stage->cpu + (size_t)r * width;
        uintptr_t rr = source->y + (uintptr_t)r * width;
        if (l0_read_u64_unaligned(dr + l) != gd->y_l[b] ||
            l0_read_u64_unaligned(dr + rt) != gd->y_r[b] ||
            l0_u64(rr + l) != gd->y_l[b] || l0_u64(rr + rt) != gd->y_r[b]) {
            ++s->lag0_tear_drops;
            l0_record_mismatch(s, 0, r);
            l0_pv_record_l0_tear(s, g->route, 0, 0, r, b);
            return 0;
        }
    }
    const uint8_t *uv_dst = stage->cpu + g->private_uv_offset;
    for (unsigned b = 0U; b < L0_GUARD_UV_BANDS; ++b) {
        unsigned r = l0_guard_row(b, L0_GUARD_UV_BANDS, uv_rows);
        unsigned l, rt;
        l0_band_cols(r, uv_rows, width, seed, &l, &rt);
        const uint8_t *dr = uv_dst + (size_t)r * width;
        uintptr_t rr = source->uv + (uintptr_t)r * width;
        if (l0_read_u64_unaligned(dr + l) != gd->uv_l[b] ||
            l0_read_u64_unaligned(dr + rt) != gd->uv_r[b] ||
            l0_u64(rr + l) != gd->uv_l[b] || l0_u64(rr + rt) != gd->uv_r[b]) {
            ++s->lag0_tear_drops;
            l0_record_mismatch(s, 1, height + r);
            l0_pv_record_l0_tear(s, g->route, 0, 1, r, L0_GUARD_Y_BANDS + b);
            return 0;
        }
    }
    return 1;
}

static __attribute__((noinline)) int copy_source_frame(Layer0Ctx *s, Stage *stage,
                                                       const SourcePlanes *source)
{
    uint32_t ticket = stage->ticket;
    unsigned index = ticket & ROUTE_MASK;
    const Geometry *g = l0_geom(ticket);
    unsigned width = g->width;
    unsigned height = g->height;
    RouteState *r = &s->route[index];
    uint64_t gen = stage->generation;
    uint64_t captured_ms = stage->captured_ms;
    uint64_t copy_start = l0_ticks();
    unsigned chunk_rows = (stage->copy_mode == 1U) ? COPY_CHUNK_UNCACHED_ROWS : COPY_CHUNK_CACHED_ROWS;
    PoolOwner owner = {0U, 0U, 0U};
    unsigned total = height + height / 2U;
    uint32_t lag = atomic_load_explicit(&s->metrics.source_lag, memory_order_relaxed);
    int lag0 = (lag == 0U);
    uint32_t spot_seed = (uint32_t)stage->stamp ^ (uint32_t)(stage->stamp >> 32);
    unsigned y_spot_row = (height * 3U) / 4U;
    unsigned uv_spot_row = ((height / 2U) * 3U) / 4U;
    int recycled = 0;
    L0FullFrameGuard guard;
    stage->pre_spot.valid = 0U;

    if (!worker_layout(s, ticket) || !armed(s) ||
        l0_source_wrapped_or_dma_unsafe(r, source, gen, lag, &recycled)) {
        if (recycled) {
            ++s->lag0_recycled_skips;
        }
        goto metadata_changed;
    }

    for (unsigned row = 0U; row < total;) {
        if (is_still_capturing(s)) {
            return 0;
        }
        if (!armed(s) || l0_source_wrapped_or_dma_unsafe(r, source, gen, lag, &recycled)) {
            if (recycled) {
                ++s->lag0_recycled_skips;
            }
            goto metadata_changed;
        }
        uint64_t now = now_ms();
        if (now == UINT64_MAX || now < captured_ms || (now - captured_ms) > SOURCE_MAX_AGE_MS) {
            return 0;
        }
        if (!l0_pool_acquire(s)) {
            COUNT(s, enqueue_skipped_busy);
            /* V71.7-r18: Rewind last_tried_gen on mid-frame pool contention too so next tick retries. */
            if (r->last_tried_gen == gen && gen > 0U) {
                r->last_tried_gen = gen - 1U;
            }
            return 0;
        }
        if (!l0_pool_owns_source(source->y, &owner) ||
            l0_source_wrapped_or_dma_unsafe(r, source, gen, lag, &recycled)) {
            l0_pool_unlock();
            if (recycled) {
                ++s->lag0_recycled_skips;
            }
            goto metadata_changed;
        }
        if (row == 0U) {
            l0_guard_capture_pre(&guard, source, width, height, spot_seed);
        }

        int chroma = (row >= height);
        unsigned first = chroma ? (row - height) : row;
        unsigned rows = chroma ? (height / 2U) : height;
        unsigned count = (rows - first < chunk_rows) ? (rows - first) : chunk_rows;
        uintptr_t plane = chroma ? source->uv : source->y;
        int is_final = (row + count >= total);
        int matches = copy_band(s, stage, plane, width, first, count, rows, chroma);
        if (matches &&
            !l0_guard_verify(s, &guard, stage, source, g, chroma, first, count,
                             is_final, spot_seed)) {
            matches = 0;
        }
        if (matches && lag0) {
            unsigned srow = chroma ? uv_spot_row : y_spot_row;
            if (srow >= first && srow < first + count) {
                unsigned sl, sr;
                l0_spot_cols(srow, width, spot_seed, &sl, &sr);
                uintptr_t raw_r = plane + (uintptr_t)srow * width;
                const uint8_t *dst_r = stage->cpu + (chroma ? g->private_uv_offset : 0U) +
                                       (size_t)srow * width;
                uint64_t dl = l0_read_u64_unaligned(dst_r + sl);
                uint64_t dr = l0_read_u64_unaligned(dst_r + sr);
                if (l0_u64(raw_r + sl) != dl || l0_u64(raw_r + sr) != dr) {
                    matches = 0;
                    l0_record_mismatch(s, chroma, (chroma ? height : 0U) + srow);
                } else if (chroma) {
                    stage->pre_spot.uv_lo_l = dl;
                    stage->pre_spot.uv_lo_r = dr;
                } else {
                    stage->pre_spot.y_lo_l = dl;
                    stage->pre_spot.y_lo_r = dr;
                }
            }
        }
        l0_pool_unlock();
        if (!matches) {
            goto source_changed;
        }
        if (l0_source_wrapped_or_dma_unsafe(r, source, gen, lag, &recycled)) {
            if (recycled) {
                ++s->lag0_recycled_skips;
            }
            goto metadata_changed;
        }
        row += count;
        v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
    }

    if (!worker_layout(s, ticket) || !armed(s) ||
        l0_source_wrapped_or_dma_unsafe(r, source, gen, lag, &recycled)) {
        if (recycled) {
            ++s->lag0_recycled_skips;
        }
        goto metadata_changed;
    }

    if (lag0) {
        stage->pre_spot.src_y = source->y;
        stage->pre_spot.src_uv = source->uv;
        stage->pre_spot.src_slot = source->slot;
        stage->pre_spot.seed = spot_seed;
        stage->pre_spot.valid = 1U;
    }

    uint32_t copy_elapsed_us = duration_us(copy_start);
    timed(&s->metrics.copy_us, &s->metrics.max_copy_us, copy_elapsed_us);
    atomic_store_explicit(&s->metrics.last_copy_us, copy_elapsed_us, memory_order_relaxed);
    atomic_store(&s->metrics.last_captured_ms, captured_ms);
    COUNT(s, enqueue_copied);
    return 1;

metadata_changed:
    COUNT(s, mismatch_meta);
source_changed:
    COUNT(s, enqueue_content_changed);
    return 0;
}

static int has_free_bank(const Layer0Ctx *s)
{
    for (unsigned i = 0U; i < BANKS; ++i) {
        if (atomic_load_explicit(&s->bank[i].state, memory_order_acquire) == BANK_FREE) {
            return 1;
        }
    }
    return 0;
}

static Bank *output_bank(Layer0Ctx *s, uint32_t ticket)
{
    for (unsigned i = 0U; i < BANKS; ++i) {
        if (claim(&s->bank[i].state, BANK_FREE, BANK_WORKING)) {
            return &s->bank[i];
        }
    }
    if (!claim(&s->display_claim, 0U, 1U)) {
        return NULL;
    }
    Bank *oldest = NULL;
    uint64_t oldest_gen = UINT64_MAX;
    unsigned ready_current = 0U;
    int oldest_stale = 0;
    unsigned ridx = ticket & ROUTE_MASK;
    uint64_t presented_gen = (ridx < NO_ROUTE) ? s->route[ridx].presented_generation : 0U;
    uint64_t now = now_ms();
    for (unsigned i = 0U; i < BANKS; ++i) {
        Bank *bank = &s->bank[i];
        if (atomic_load(&bank->state) != BANK_READY) {
            continue;
        }
        uint64_t bank_gen = atomic_load(&bank->generation);
        /* V71.7-r13/r14: treat superseded zombie/expired BANK_READY banks (gen <= presented_gen
         * or !fresh) as stale so they are reclaimed immediately instead of shrinking the pool! */
        int stale = (atomic_load(&bank->ticket) != ticket) ||
                    (bank_gen <= presented_gen) ||
                    !fresh(now, bank->captured_ms);
        if (!stale) {
            ++ready_current;
        }
        int take = 0;
        if (!oldest || stale > oldest_stale) {
            take = 1;
        } else if (stale == oldest_stale) {
            take = stale ? (bank->captured_tick < oldest->captured_tick)
                         : (bank_gen < oldest_gen);
        }
        if (take) {
            oldest = bank;
            oldest_stale = stale;
            oldest_gen = bank_gen;
        }
    }
    /* V71.7-r14: on EVF, NEVER reclaim a non-stale BANK_READY bank unless ready_current >= 3U
     * (matching select_ready_bank()'s keep_max = 2U), preventing pre-VSync stealing of g-1! */
    unsigned reclaim_min = (ridx == EVF) ? 3U : 2U;
    Bank *claimed = (oldest && (oldest_stale || ready_current >= reclaim_min) &&
                     claim(&oldest->state, BANK_READY, BANK_WORKING))
                        ? oldest
                        : NULL;
    atomic_store(&s->display_claim, 0U);
    return claimed;
}

typedef struct {
    Layer0Ctx *s;
    const Stage *stage;
    uint32_t abort_reason;
} RenderCancelCtx;

static int render_should_abort(RenderCancelCtx *c)
{
    if (c->abort_reason != V71R7_L0_OK) {
        return 1;
    }
    Layer0Ctx *s = c->s;
    const Stage *st = c->stage;
    int capture = is_still_capturing(s);
    uint32_t reason = V71R7_L0_OK;
    if (capture || !armed(s) || !visible(st->ticket & ROUTE_MASK) ||
        atomic_load(&s->ticket) != st->ticket ||
        atomic_load(&s->layout_ticket) != st->ticket) {
        reason = V71R7_L0_EMPTY;
    } else if (!fresh(now_ms(), st->captured_ms)) {
        reason = V71R7_L0_TIMEOUT;
    }
    if (reason == V71R7_L0_OK) {
        return 0;
    }
    c->abort_reason = reason;
    if (capture) {
        COUNT(s, capture_aborts);
        v71r7_flight_record(FX_Z8_FLIGHT_PREVIEW_CAPTURE_ABORT, l0_core_id(),
                            st->ticket, (uint32_t)st->generation, (uint32_t)st->stamp);
    }
    return 1;
}

static int render_cancelled_cb(void *opaque)
{
    return render_should_abort((RenderCancelCtx *)opaque);
}

V71R7_BANK2_COLD static __attribute__((noinline))
void evidence_capture_quads(Layer0Evidence *out, const uint8_t *buf, const Geometry *g,
                            unsigned qoff)
{
    unsigned width = g->width;
    unsigned height = g->height;
    for (unsigned j = 0U; j < LAYER0_EVIDENCE_ROWS; ++j) {
        unsigned row = (j * (height - 2U) / (LAYER0_EVIDENCE_ROWS - 1U)) & ~1U;
        for (unsigned i = 0U; i < LAYER0_EVIDENCE_COLS; ++i) {
            unsigned col = (i * (width - 2U) / (LAYER0_EVIDENCE_COLS - 1U)) & ~1U;
            unsigned at = row * width + col;
            unsigned uv = g->private_uv_offset + (row / 2U) * width + col;
            uint8_t *q = out->quads[j][i] + qoff;
            q[0] = buf[at];
            q[1] = buf[at + 1U];
            q[2] = buf[at + width];
            q[3] = buf[at + width + 1U];
            q[4] = buf[uv];
            q[5] = buf[uv + 1U];
        }
    }
}

static int evidence_needed(const Layer0Ctx *s, const Stage *stage, const Geometry *g)
{
    const Layer0Evidence *out = &s->evidence;
    return !((atomic_load(&out->ready) && out->reserved == g->route) ||
             stage->copy_mode != atomic_load(&s->metrics.copy_mode));
}

static void evidence_capture_src(Layer0Ctx *s, const Stage *stage, const Geometry *g)
{
    Layer0Evidence *out = &s->evidence;
    if (!evidence_needed(s, stage, g)) {
        return;
    }
    atomic_store(&out->ready, 0U);
    evidence_capture_quads(out, stage->cpu, g, 0U);
}

static void evidence_capture_dst(Layer0Ctx *s, const Stage *stage, const Bank *bank,
                                 const Geometry *g, uint64_t generation)
{
    Layer0Evidence *out = &s->evidence;
    if (!evidence_needed(s, stage, g)) {
        return;
    }
    evidence_capture_quads(out, (const uint8_t *)bank->cpu_y, g, 6U);
    out->generation = (uint32_t)generation;
    out->stamp = stage->stamp;
    out->copy_mode = stage->copy_mode;
    out->reserved = g->route;
    atomic_store(&out->ready, 1U);
}

static __attribute__((noinline)) void l0_update_smp_telemetry(Layer0Ctx *s, int use_smp, int update_cores)
{
    uint32_t online = v71r7_smp_online_helpers();
    atomic_store_explicit(&s->metrics.smp_helpers_online, online, memory_order_relaxed);
    if (update_cores) {
        /* V71.7-r10 Rear/EVF SMP runs cleanly on 2 cores (CPU2 + CPU1, excluding CPU0 straggler). */
        uint32_t cores = (!use_smp || online == 0U) ? 1U : 2U;
        atomic_store_explicit(&s->metrics.worker_cores, cores, memory_order_relaxed);
    }
    uint32_t hsent[3] = {0U, 0U, 0U};
    v71r7_smp_get_helper_sentinels(hsent);
    for (unsigned hi = 0U; hi < 3U; ++hi) {
        atomic_store_explicit(&s->metrics.helper_sentinel[hi], hsent[hi], memory_order_relaxed);
    }
}

/* V71.7-r13 worker-throughput EVF 30/60 controller (lives in Bank 1):
 * - Measures true worker throughput d_grd = grades - evf_win_sub_start (reusing frozen
 *   offset 11456 with 0 ABI change) instead of evf_substituted so display-hook holds/skips
 *   NEVER trigger false 30-fps locks.
 * - Low source-rate guard: d_src < 22 (500 ms) or < 44 (1000 ms) unlocks Mode 0 (never
 *   locks 30 when source is <= 35 fps, e.g. 30 fps / 15 fps low-light).
 * - Mode 0 -> 1: requires 4 consecutive 500 ms windows (2.0 s) with missed >= 7 (<= 46 fps).
 * - Mode 1 -> 2 (probe60): exponential backoff dwell 2 s -> 4 s -> 8 s -> 16 s cap.
 * - Mode 2 (probe60): 200 ms warmup + 1000 ms measurement; passes on missed <= 3. */
V71R7_L0_AUX_SEC static __attribute__((noinline))
void evf_eval_delivery_pacing(Layer0Ctx *s, const RouteState *r, unsigned index,
                              int live_indep, int still_grade, uint64_t now)
{
    __atomic_store_n(&s->evf_live_indep, (uint8_t)(live_indep ? 1U : 0U), __ATOMIC_RELAXED);
    if (index != EVF) {
        return;
    }
    if (live_indep || still_grade) {
        s->evf_win_start_ms = 0U;
        return;
    }
    if (now == UINT64_MAX ||
        atomic_load_explicit(&s->metrics.display_mode, memory_order_relaxed) != 1U) {
        return;
    }
    uint64_t head = atomic_load_explicit(&r->history_head, memory_order_acquire);
    uint64_t vsync_now = atomic_load_explicit(&s->metrics.evf_vsync_seq, memory_order_acquire);
    uint32_t grades_now = atomic_load_explicit(&s->metrics.grades, memory_order_relaxed);
    uint32_t aborts = atomic_load_explicit(&s->metrics.capture_aborts, memory_order_relaxed);
    uint64_t win_start = s->evf_win_start_ms;
    uint8_t mode = s->evf_pace_30;

    if (win_start == 0U || now < win_start ||
        aborts != s->evf_win_aborts_start || (now - win_start) > 2500U) {
        if (win_start == 0U || now < s->evf_pace_enter_ms) {
            s->evf_pace_enter_ms = now;
        }
        s->evf_slow_streak = 0U;
        if (mode == 2U) {
            s->evf_pace_30 = 1U;
            s->evf_pace_enter_ms = now;
            s->evf_probe_warmed = 0U;
            ++s->evf_pace_switches;
        }
        goto reset_win;
    }

    uint64_t win_ms = now - win_start;
    uint32_t need_ms = (mode == 2U) ? (s->evf_probe_warmed ? 1000U : 200U) : 500U;
    if (win_ms < need_ms) {
        return;
    }

    if (mode == 2U && s->evf_probe_warmed == 0U) {
        s->evf_probe_warmed = 1U;
        goto reset_win;
    }

    /* V71.7-r24: Cap delivery target to actual EVF panel VSync count (d_target = min(d_src, d_vsync))
     * so Z8's real-silicon 120 Hz ISP enqueue on a 60 Hz EVF VSync panel NEVER falsely trips
     * evf_pace_30 = 1 (which previously chopped 60 Hz EVF down to 20-30 fps during panning!). */
    uint32_t d_src   = (uint32_t)head - (uint32_t)s->evf_win_src_head;
    uint32_t d_vsync = (uint32_t)vsync_now - (uint32_t)(s->evf_win_src_head >> 32);
    uint32_t d_target = (d_vsync > 0U && d_vsync < d_src) ? d_vsync : d_src;
    uint32_t d_grd = grades_now - s->evf_win_sub_start;
    uint32_t missed = (d_target > d_grd) ? (d_target - d_grd) : 0U;
    uint32_t min_src = (mode == 2U) ? 44U : 22U;

    if (d_target < min_src) {
        s->evf_slow_streak = 0U;
        if (mode != 0U) {
            s->evf_pace_30 = 0U;
            s->evf_pace_enter_ms = now;
            s->evf_probe_backoff_ms = 0U;
            s->evf_probe_warmed = 0U;
            ++s->evf_pace_switches;
        }
        goto reset_win;
    }

    uint64_t dwell_ms = (now >= s->evf_pace_enter_ms) ? (now - s->evf_pace_enter_ms) : 0U;
    int hi_hz = evf_is_120hz(s) || (d_target >= ((mode == 2U) ? 88U : 44U));
    if (mode == 0U) {
        int is_slow = hi_hz ? (d_grd * 100U < d_target * 70U) : (missed >= 7U);
        if (is_slow) {
            if (s->evf_slow_streak < 255U) {
                ++s->evf_slow_streak;
            }
            if (s->evf_slow_streak >= 4U && dwell_ms >= 2000U) {
                s->evf_pace_30 = 1U;
                s->evf_pace_enter_ms = now;
                s->evf_slow_streak = 0U;
                s->evf_probe_backoff_ms = 2000U;
                s->evf_probe_warmed = 0U;
                ++s->evf_pace_switches;
            }
        } else {
            s->evf_slow_streak = 0U;
        }
    } else if (mode == 1U) {
        uint32_t target_dwell = s->evf_probe_backoff_ms ? s->evf_probe_backoff_ms : 2000U;
        if (dwell_ms >= target_dwell) {
            s->evf_pace_30 = 2U;
            s->evf_pace_enter_ms = now;
            s->evf_slow_streak = 0U;
            s->evf_probe_warmed = 0U;
            ++s->evf_pace_switches;
        }
    } else {
        s->evf_slow_streak = 0U;
        s->evf_probe_warmed = 0U;
        s->evf_pace_enter_ms = now;
        ++s->evf_pace_switches;
        int probe_ok = hi_hz ? (d_grd * 100U >= d_target * 85U) : (missed <= 3U);
        if (probe_ok) {
            s->evf_pace_30 = 0U;
            s->evf_probe_backoff_ms = 0U;
        } else {
            s->evf_pace_30 = 1U;
            uint32_t bo = s->evf_probe_backoff_ms ? (s->evf_probe_backoff_ms << 1) : 4000U;
            s->evf_probe_backoff_ms = (bo > 16000U) ? 16000U : bo;
            ++s->evf_probe_fails;
        }
    }

reset_win:
    s->evf_win_start_ms = now;
    s->evf_win_src_head = ((uint64_t)(uint32_t)vsync_now << 32) | (uint32_t)head;
    s->evf_win_sub_start = grades_now;
    s->evf_win_aborts_start = aborts;
}

static __attribute__((noinline))
void evf_record_paced_frame(Layer0Ctx *s, uint64_t start_vsync, uint32_t frame_us_now)
{
    uint32_t ema = s->evf_ema_frame_us;
    s->evf_ema_frame_us = ema ? (uint32_t)(((uint64_t)ema * 3U + frame_us_now) >> 2) : frame_us_now;
    s->last_evf_paced_vsync = start_vsync;
}

V71R7_BANK2_COLD static __attribute__((noinline))
void layer0_quarantine_bank(Layer0Ctx *s, Bank *bank, uint32_t ticket)
{
    /* Hung XM6 Live DMA or hung SMP (-2): permanently quarantine this bank so it is NEVER
     * returned to BANK_FREE or freed to Class 0x24 while DSP/helper DMA may still write! */
    unsigned bidx = (unsigned)(bank - &s->bank[0]);
    atomic_store(&bank->ticket, ticket);
    atomic_store(&bank->state, BANK_QUARANTINED);
    atomic_fetch_or(&s->metrics.active_banks_mask, 1U << bidx);
    atomic_fetch_or(&s->quarantine_mask, 1U << (ticket & ROUTE_MASK));
    atomic_store(&s->metrics.quarantined, 1U);
}

/* Stage 0: .cube 3D LUT row-range helper using fast 4 MiB tagged cache (both bare metal
 * and host test). Shared identically by full-frame (0..height) and async XM6 overlap
 * split-half (0..half, half..height) execution! */
static __attribute__((noinline))
uint32_t layer0_run_lut_rows(Layer0Ctx *s, RenderCancelCtx *cancel,
                             uint8_t *bank_y, uint8_t *bank_uv,
                             const Geometry *g, uint32_t ticket,
                             const V71r7WysiwygState *wstate,
                             uint32_t first_row, uint32_t end_row,
                             uint32_t *lut_gen_io, uint32_t *stages_applied_io,
                             uint32_t *lut_us_accum)
{
    if (first_row >= end_row) {
        return V71R7_L0_OK;
    }
    if (render_should_abort(cancel)) {
        return cancel->abort_reason;
    }

    uint32_t cur_gen = 0U;
    if (!query_lut_active(s, &cur_gen) || cur_gen == 0U) {
        if (first_row > 0U || !wstate->active) {
            return V71R7_L0_STALE;
        }
        *lut_gen_io = 0U;
        return V71R7_L0_OK;
    }
    if (first_row > 0U && (*lut_gen_io == 0U || cur_gen != *lut_gen_io)) {
        /* Never mix two different LUT generations across split top/bottom halves. */
        return V71R7_L0_STALE;
    }
    *lut_gen_io = cur_gen;

    uint32_t *cache_4mib = (uint32_t *)(void *)(s->view.cpu + CACHE_OFFSET);
    int use_smp = (fx_z8_lut_frame_count(v71r7_io_gate()) == 0U &&
                   !filmsim_runtime_photo_active()) ? 1 : 0;

    if (s->cache_lut_gen != cur_gen ||
        atomic_load_explicit(&s->cache_invalidate_req, memory_order_acquire) != 0U) {
        atomic_store_explicit(&s->cache_ready_gen, 0U, memory_order_seq_cst);
        atomic_store_explicit(&s->baked_ready_gen, 0U, memory_order_seq_cst);
        if (atomic_load_explicit(&s->cache_readers, memory_order_seq_cst) != 0U) {
            return V71R7_L0_BUSY;
        }
        s->cache_lut_gen = 0U;
        s->baked_lut_gen = 0U;
        s->cache_ready = 0U;
        atomic_store_explicit(&s->cache_invalidate_req, 0U, memory_order_release);
        v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_REAR_GRADE, 0U, ticket);
        for (uint32_t cr = 0U; cr < 64U; cr += 4U) {
            if (render_should_abort(cancel)) {
                return cancel->abort_reason;
            }
            int brc = v71r7_lut_build_direct_4mib_rows(cache_4mib, cur_gen, cr, cr + 4U, use_smp);
            v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
            if (brc == -2) {
                return REAR_HUNG_DMA;
            }
            if (brc <= 0) {
                return V71R7_L0_STALE;
            }
        }
        if (atomic_load_explicit(&s->cache_invalidate_req, memory_order_acquire) != 0U) {
            return V71R7_L0_STALE;
        }
        s->cache_lut_gen = cur_gen;
        s->cache_ready = 1U;
        atomic_store_explicit(&s->cache_ready_gen, cur_gen, memory_order_release);
    }

    /* Pin cache_readers so concurrent LUT swap waits for us before touching generation/cache. */
    atomic_fetch_add_explicit(&s->cache_readers, 1U, memory_order_seq_cst);
    if (atomic_load_explicit(&s->cache_ready_gen, memory_order_seq_cst) != cur_gen ||
        atomic_load_explicit(&s->cache_invalidate_req, memory_order_seq_cst) != 0U) {
        l0_atomic_dec_u32(&s->cache_readers);
        return V71R7_L0_BUSY;
    }

    uint64_t lut_start = l0_ticks();
    v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_REAR_GRADE, 0U, ticket);
    int lrc = v71r7_lut_apply_nv12_rows(bank_y, bank_uv, g->width, g->height,
                                        g->width, g->width,
                                        cache_4mib, &s->cache_lut_gen,
                                        first_row, end_row, use_smp);
    l0_atomic_dec_u32(&s->cache_readers);
    v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
    *lut_us_accum += duration_us(lut_start);

    l0_update_smp_telemetry(s, use_smp, lrc > 0);

    if (lrc == -2) {
        return REAR_HUNG_DMA;
    }
    if (lrc > 0) {
        if (s->cache_lut_gen != 0U &&
            !atomic_load_explicit(&s->cache_invalidate_req, memory_order_acquire)) {
            atomic_store_explicit(&s->cache_ready_gen, s->cache_lut_gen, memory_order_release);
        }
        if (end_row >= g->height) {
            *stages_applied_io |= V71R7_L0_STAGE_LUT;
        }
        return V71R7_L0_OK;
    }
    if (first_row > 0U || !wstate->active) {
        return V71R7_L0_STALE;
    }
    *lut_gen_io = 0U;
    return V71R7_L0_OK;
}

typedef struct {
    FsLayer0LivePush push;
    uint8_t claimed;
    uint8_t attempted;
    uint8_t applied;
    uint8_t pad;
} Xm6FusedState;

static __attribute__((noinline))
void layer0_live_push_commit(Xm6FusedState *f, const Geometry *g,
                             uint64_t cap_us, uint32_t lut_gen, uint8_t hdf_lvl, int ok)
{
    if (f && f->claimed) {
        filmsim_runtime_live_commit_layer0_push(&f->push, g->width, g->height,
                                                cap_us, lut_gen, hdf_lvl, ok);
        if (ok > 0) {
            __atomic_fetch_add(&l0_pv_telem_ensure()->l0_reverse_pushes, 1U, __ATOMIC_RELAXED);
        }
        f->claimed = 0U;
    }
}

static __attribute__((noinline))
void layer0_fused_abort(Xm6FusedState *f, const Geometry *g, uint32_t rc)
{
    layer0_live_push_commit(f, g, 0U, 0U, 0U, (rc == REAR_HUNG_DMA) ? -2 : 0);
}

/* V71.7-r12 helper: pre-claim optional Live LBUF slot and populate 64 B V71r7Xm6FusedTok
 * before begin_hdf_nv12 so XM6 Stage 3 can fuse Grain + LBUF Dual-DMA Tee + optional skip-ivac. */
static __attribute__((noinline))
void layer0_prepare_xm6_fused_tok(const Geometry *g,
                                  uint32_t stages_applied,
                                  uint32_t want_lut_gen,
                                  const V71r7WysiwygState *wstate,
                                  int capture_evidence,
                                  int live_reused,
                                  RenderCancelCtx *cancel,
                                  Xm6FusedState *f,
                                  uint64_t tok_buf[8])
{
    memset(tok_buf, 0, 64U);
    memset(f, 0, sizeof(*f));
    f->attempted = 1U;

    if (!live_reused &&
        ((stages_applied & V71R7_L0_STAGE_LUT) != 0U || wstate->hdf_level > 0U) &&
        !render_should_abort(cancel)) {
        uint32_t push_lut_gen = (stages_applied & V71R7_L0_STAGE_LUT) ? want_lut_gen : 0U;
        uint8_t push_hdf_lvl = wstate->hdf_level;
        if (filmsim_runtime_live_begin_layer0_push(
                g->width, g->height, push_lut_gen, push_hdf_lvl, &f->push) != 0) {
            f->claimed = 1U;
            if (!f->push.dst_y || !f->push.dst_uv) {
                layer0_live_push_commit(f, g, 0U, push_lut_gen, push_hdf_lvl, 0);
            }
        }
    }

    V71r7Xm6FusedTok *ftok = (V71r7Xm6FusedTok *)(void *)tok_buf;
    ftok->fused_magic = V71R7_XM6_FUSED_REQ_MAGIC;
    uint8_t req = 0U;
    if (wstate->zf_intensity > 0U && !(stages_applied & V71R7_L0_STAGE_GRAIN)) {
        req |= V71R7_XM6_FUSED_REQ_GRAIN;
    }
    if (f->claimed && f->push.slot >= 0 && f->push.slot <= 127) {
        req |= V71R7_XM6_FUSED_REQ_TEE_LBUF;
        ftok->live_slot = (int8_t)f->push.slot;
    } else {
        ftok->live_slot = -1;
    }
    if (!capture_evidence) {
        req |= V71R7_XM6_FUSED_REQ_SKIP_IVAC;
    }
    ftok->req_flags = req;
}

/* Stage 1: Synchronous Ricoh Optical HDF helper (used by LCD, non-overlapped EVF last frame,
 * and ARM fallback when async begin_hdf_nv12 / finish_hdf_nv12 returns 1). */
static __attribute__((noinline))
uint32_t layer0_run_hdf_sync(Layer0Ctx *s, RenderCancelCtx *cancel, Bank *bank,
                             uint8_t *bank_y, uint8_t *bank_uv,
                             const Geometry *g, uint32_t ticket,
                             const V71r7WysiwygOps *wops, int has_wops,
                             const V71r7WysiwygState *wstate,
                             int try_xm6_begin_finish,
                             int xm6_already_attempted,
                             uint32_t want_lut_gen,
                             int capture_evidence,
                             int live_reused,
                             uint32_t *stages_applied_io, uint32_t *hdf_us_io,
                             int *xm6_hdf_used_out,
                             Xm6FusedState *fused_io)
{
    *xm6_hdf_used_out = 0;
    if (fused_io) {
        fused_io->applied = 0U;
    }
    if (wstate->hdf_level == 0U || (*stages_applied_io & V71R7_L0_STAGE_HDF) || !has_wops) {
        return V71R7_L0_OK;
    }
    if (render_should_abort(cancel)) {
        return cancel->abort_reason;
    }

    unsigned index = ticket & ROUTE_MASK;
    int xm6_bank_ok = (index == LCD || index == EVF) &&
                      l0_bank_in_single_512m_window(bank->raw_y, BANK_BYTES);
    uint64_t hdf_start = l0_ticks();
    v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_REAR_HDF_GRAIN, 0U, ticket);

    int xm6_attempted = xm6_already_attempted;
    if (try_xm6_begin_finish && xm6_bank_ok && wstate->xm6_mode == 0U &&
        wops->begin_hdf_nv12 && wops->finish_hdf_nv12) {
        uint64_t xm6_tok[8];
        if (fused_io) {
            layer0_prepare_xm6_fused_tok(g, *stages_applied_io, want_lut_gen, wstate,
                                         capture_evidence, live_reused, cancel,
                                         fused_io, xm6_tok);
        } else {
            memset(xm6_tok, 0, sizeof(xm6_tok));
        }
        xm6_attempted = 1;
        int brc = wops->begin_hdf_nv12(wops->ctx, bank_y, bank_uv,
                                       bank->raw_y, bank->raw_y + g->private_uv_offset,
                                       g->width, g->height, g->width, g->width,
                                       wstate->hdf_level, wstate->xm6_mode,
                                       xm6_tok, (uint32_t)sizeof(xm6_tok));
        if (brc == 0) {
            uint8_t beg_applied =
                ((const V71r7Xm6FusedTok *)(const void *)xm6_tok)->applied_flags;
            int frc = wops->finish_hdf_nv12(wops->ctx, xm6_tok, (uint32_t)sizeof(xm6_tok));
            v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
            *hdf_us_io += duration_us(hdf_start);
            if (frc == -2) {
                return REAR_HUNG_DMA;
            }
            if (frc < 0) {
                return cancel->abort_reason != V71R7_L0_OK ? cancel->abort_reason : V71R7_L0_STALE;
            }
            if (frc == 0) {
                *stages_applied_io |= V71R7_L0_STAGE_HDF;
                *xm6_hdf_used_out = 1;
                uint8_t fin_applied =
                    ((const V71r7Xm6FusedTok *)(const void *)xm6_tok)->applied_flags;
                uint8_t applied = fin_applied ? fin_applied : beg_applied;
                if (fused_io) {
                    fused_io->applied = applied;
                }
                if (applied & V71R7_XM6_FUSED_OUT_GRAIN) {
                    *stages_applied_io |= V71R7_L0_STAGE_GRAIN;
                }
                return V71R7_L0_OK;
            }
            hdf_start = l0_ticks();
        } else if (brc == -2) {
            v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
            *hdf_us_io += duration_us(hdf_start);
            return REAR_HUNG_DMA;
        } else {
            *hdf_us_io += duration_us(hdf_start);
            hdf_start = l0_ticks();
        }
    }

    /* V71.7-r19/r25: When XM6 AUTO was attempted during active 45MP still develop (either
     * 3D LUT Still via FX_Z8_LUT_IO_FRAME OR FilmSim-only Still via xm6.still_in_flight) and
     * Core 0 was transiently busy, skip the slow ~20-27 ms ARM NEON HDF fallback cleanly on
     * this single frame so EVF/LCD stays fluid (< 8 ms) and XM6 recovers on the next frame.
     * Preserve full ARM NEON fallback whenever still == 0 OR xm6_mode != 0 (ARM_ONLY). */
    if (xm6_attempted && wstate->xm6_mode == 0U &&
        (fx_z8_lut_frame_count(v71r7_io_gate()) != 0U ||
         filmsim_runtime_xm6_still_in_flight())) {
        v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
        return V71R7_L0_OK;
    }

    if (!wops->apply_hdf_nv12) {
        return V71R7_L0_OK;
    }
    if (render_should_abort(cancel)) {
        return cancel->abort_reason;
    }

    /* When begin/finish already attempted XM6 (or caller requested ARM fallback directly),
     * pass y_dma=0, uv_dma=0, xm6_mode=1 so apply_hdf_nv12 runs ARM NEON without re-trying XM6. */
    int pass_dma = try_xm6_begin_finish && !xm6_attempted && xm6_bank_ok && wstate->xm6_mode == 0U;
    uintptr_t y_dma = pass_dma ? bank->raw_y : 0U;
    uintptr_t uv_dma = pass_dma ? (bank->raw_y + g->private_uv_offset) : 0U;
    uint8_t mode = (try_xm6_begin_finish && !xm6_attempted) ? wstate->xm6_mode : 1U;

    int hrc = wops->apply_hdf_nv12(wops->ctx, bank_y, bank_uv, y_dma, uv_dma,
                                   g->width, g->height, g->width, g->width,
                                   wstate->hdf_level, mode, wstate->monochrome,
                                   (index == EVF) ? 1 : 0,
                                   s->stage_cpu, V71R7_LAYER0_HDF_SCRATCH_BYTES,
                                   render_cancelled_cb, cancel);
    v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
    *hdf_us_io += duration_us(hdf_start);
    if (hrc == -2) {
        return REAR_HUNG_DMA;
    }
    if (hrc < 0) {
        return cancel->abort_reason != V71R7_L0_OK ? cancel->abort_reason : V71R7_L0_STALE;
    }
    if (hrc == 0) {
        *stages_applied_io |= V71R7_L0_STAGE_HDF;
    }
    return V71R7_L0_OK;
}

/* V71.7-r11 pre-publish same-gen source re-spot tear guard for explicit source_lag==0:
 * catches mid-copy ISP DMA tearing on the lower third BEFORE Live push AND BEFORE BANK_READY. */
V71R7_BANK2_COLD static __attribute__((noinline))
int layer0_verify_lag0_respot(Layer0Ctx *s, const Stage *stage, const Geometry *g)
{
    const SpotPreSample *sp = &stage->pre_spot;
    if (!sp->valid || atomic_load_explicit(&s->metrics.source_lag, memory_order_relaxed) != 0U) {
        return 1;
    }
    if (!l0_pool_acquire(s)) {
        ++s->lag0_recycled_skips;
        return 1;
    }
    unsigned index = stage->ticket & ROUTE_MASK;
    const RouteState *r = &s->route[index];
    PoolOwner owner = {0U, 0U, 0U};
    int current = l0_pool_owns_source(sp->src_y, &owner) &&
                  source_generation_current(r, sp->src_slot, stage->generation);
    if (current) {
        uint64_t head = atomic_load_explicit(&r->history_head, memory_order_acquire);
        for (uint64_t k = stage->generation + 1U; k <= head; ++k) {
            if (atomic_load_explicit(&r->history[k & (HISTORY - 1U)].y,
                                     memory_order_acquire) == sp->src_y) {
                current = 0;
                break;
            }
        }
    }
    if (!current) {
        l0_pool_unlock();
        ++s->lag0_recycled_skips;
        return 1;
    }
    unsigned width = g->width;
    unsigned y_row = (g->height * 3U) / 4U;
    unsigned uv_row = ((g->height / 2U) * 3U) / 4U;
    unsigned yl, yr, uvl, uvr;
    l0_spot_cols(y_row, width, sp->seed, &yl, &yr);
    l0_spot_cols(uv_row, width, sp->seed, &uvl, &uvr);
    uintptr_t raw_y = sp->src_y + (uintptr_t)y_row * width;
    uintptr_t raw_uv = sp->src_uv + (uintptr_t)uv_row * width;
    int bad_y = (l0_u64(raw_y + yl) != sp->y_lo_l || l0_u64(raw_y + yr) != sp->y_lo_r);
    int bad_uv = (l0_u64(raw_uv + uvl) != sp->uv_lo_l || l0_u64(raw_uv + uvr) != sp->uv_lo_r);
    l0_pool_unlock();
    if (!bad_y && !bad_uv) {
        return 1;
    }
    ++s->lag0_tear_drops;
    if (bad_y) {
        l0_record_mismatch(s, 0, y_row);
    }
    if (bad_uv) {
        l0_record_mismatch(s, 1, g->height + uv_row);
    }
    l0_pv_record_l0_tear(s, g->route, 1, bad_y ? 0 : 1, bad_y ? y_row : uv_row, 12U);
    return 0;
}

/* Post-HDF finish helper (shared by sync and async XM6 overlap paths):
 *   Lag=0 Tear Re-Spot + Demand-Driven Live Push (or XM6 Fused Tee Commit) +
 *   Fused Stage 2 Grain & Live Tee + D-Cache Clean + Publish BANK_READY. */
static __attribute__((noinline))
uint32_t layer0_finish_and_publish_bank(Layer0Ctx *s,
                                        const Stage *stage,
                                        Bank *bank,
                                        uint64_t eff_captured_ms,
                                        uint64_t eff_captured_tick,
                                        uint64_t grade_start,
                                        uint32_t stages_applied,
                                        uint32_t want_lut_gen,
                                        uint32_t lut_us,
                                        uint32_t hdf_us,
                                        int live_reused,
                                        int xm6_hdf_used,
                                        int overlapped,
                                        int capture_evidence,
                                        const V71r7WysiwygOps *wops,
                                        int has_wops,
                                        const V71r7WysiwygState *wstate,
                                        Xm6FusedState *fused)
{
    unsigned index = stage->ticket & ROUTE_MASK;
    const Geometry *g = l0_geom(stage->ticket);
    uint8_t *bank_y = (uint8_t *)bank->cpu_y;
    uint8_t *bank_uv = bank_y + g->private_uv_offset;
    RenderCancelCtx cancel = {s, stage, V71R7_L0_OK};
    uint32_t grain_us = 0U, clean_us = 0U;

    Xm6FusedState local_fused;
    Xm6FusedState *f = fused;
    if (!f) {
        memset(&local_fused, 0, sizeof(local_fused));
        f = &local_fused;
    }

    if (render_should_abort(&cancel)) {
        layer0_fused_abort(f, g, cancel.abort_reason);
        return cancel.abort_reason;
    }
    if (!live_reused && !layer0_verify_lag0_respot(s, stage, g)) {
        layer0_fused_abort(f, g, V71R7_L0_STALE);
        return V71R7_L0_STALE;
    }

    uint64_t hz = l0_frequency();
    uint64_t cap_us = (hz && eff_captured_tick)
                          ? (eff_captured_tick / hz * UINT64_C(1000000) +
                             (eff_captured_tick % hz) * UINT64_C(1000000) / hz)
                          : 0U;
    uint32_t push_lut_gen = (stages_applied & V71R7_L0_STAGE_LUT) ? want_lut_gen : 0U;
    uint8_t  push_hdf_lvl = (stages_applied & V71R7_L0_STAGE_HDF) ? wstate->hdf_level : 0U;

    /* Zero-Waste Demand-Driven Reverse Layer0->Live Push:
     * When caller already pre-claimed before begin_hdf_nv12 (f->attempted != 0), NEVER
     * double-claim; commit immediately if XM6 fused the Dual-DMA LBUF tee, else flow into
     * existing ARM grain+tee / copy_nv12_smp cleanly. Always committed so reader/slot NEVER leak! */
    int want_live_push = !live_reused &&
                         ((stages_applied & (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF)) != 0U) &&
                         !render_should_abort(&cancel);
    if (f->attempted) {
        if (f->claimed) {
            if (!want_live_push) {
                layer0_live_push_commit(f, g, cap_us, push_lut_gen, push_hdf_lvl, 0);
            } else if (xm6_hdf_used && (f->applied & V71R7_XM6_FUSED_OUT_TEE_LBUF)) {
                layer0_live_push_commit(f, g, cap_us, push_lut_gen, push_hdf_lvl, 1);
            }
        }
    } else if (want_live_push) {
        if (filmsim_runtime_live_begin_layer0_push(
                g->width, g->height, push_lut_gen, push_hdf_lvl, &f->push) != 0) {
            f->claimed = 1U;
            if (!f->push.dst_y || !f->push.dst_uv) {
                layer0_live_push_commit(f, g, cap_us, push_lut_gen, push_hdf_lvl, 0);
            }
        }
    }

    int want_grain = (wstate->zf_intensity > 0U && !(stages_applied & V71R7_L0_STAGE_GRAIN) &&
                      has_wops && (wops->apply_grain_nv12 != NULL ||
                                   (f->claimed && wops->apply_grain_and_tee_nv12 != NULL)));

    if (want_grain) {
        if (render_should_abort(&cancel)) {
            layer0_live_push_commit(f, g, cap_us, push_lut_gen, push_hdf_lvl, 0);
            return cancel.abort_reason;
        }

        if (f->claimed && wops->apply_grain_and_tee_nv12) {
            /* Case A1: Single 2-core SMP pass does Grain + dc cvac + non-temporal ungrained Y tee
             * + non-temporal UV copy! */
            uint64_t grain_start = l0_ticks();
            v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_REAR_HDF_GRAIN, 0U, stage->ticket);
            int grc = wops->apply_grain_and_tee_nv12(wops->ctx, bank_y, bank_uv,
                                                     g->width, g->height, g->width, g->width,
                                                     f->push.dst_y, f->push.dst_uv);
            v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
            grain_us = duration_us(grain_start);
            layer0_live_push_commit(f, g, cap_us, push_lut_gen, push_hdf_lvl,
                                    grc == 0 ? 1 : (grc == -2 ? -2 : 0));
            if (grc == -2) {
                return REAR_HUNG_DMA;
            }
            if (grc < 0) {
                return cancel.abort_reason != V71R7_L0_OK ? cancel.abort_reason : V71R7_L0_STALE;
            }
            if (grc == 0) {
                stages_applied |= V71R7_L0_STAGE_GRAIN;
            }
        } else {
            /* Case A2: Unfused Live copy BEFORE Grain (zero double-grain!), then Grain in-place. */
            if (f->claimed) {
                filmsim_runtime_live_copy_nv12_smp(f->push.dst_y, f->push.dst_uv, bank_y, bank_uv,
                                                   g->width, g->height, g->width, g->width);
                layer0_live_push_commit(f, g, cap_us, push_lut_gen, push_hdf_lvl, 1);
            }
            if (wops->apply_grain_nv12) {
                if (render_should_abort(&cancel)) {
                    return cancel.abort_reason;
                }
                uint64_t grain_start = l0_ticks();
                v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_REAR_HDF_GRAIN, 0U, stage->ticket);
                int grc = wops->apply_grain_nv12(wops->ctx, bank_y, g->width, g->height, g->width);
                v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
                grain_us = duration_us(grain_start);
                if (grc == -2) {
                    return REAR_HUNG_DMA;
                }
                if (grc < 0) {
                    return cancel.abort_reason != V71R7_L0_OK ? cancel.abort_reason : V71R7_L0_STALE;
                }
                if (grc == 0) {
                    stages_applied |= V71R7_L0_STAGE_GRAIN;
                }
            }
        }
    } else if (f->claimed) {
        /* Case B: Grain OFF (or already applied) -> SMP non-temporal copy to Live LBUF + commit. */
        if (render_should_abort(&cancel)) {
            layer0_live_push_commit(f, g, cap_us, push_lut_gen, push_hdf_lvl, 0);
            return cancel.abort_reason;
        }
        filmsim_runtime_live_copy_nv12_smp(f->push.dst_y, f->push.dst_uv, bank_y, bank_uv,
                                           g->width, g->height, g->width, g->width);
        layer0_live_push_commit(f, g, cap_us, push_lut_gen, push_hdf_lvl, 1);
    }

    if (!stages_applied) {
        return V71R7_L0_EMPTY;
    }

    /* Chunked <= 512 KiB dc civac + dsb sy before publishing bank to 0x40CD862C.
     * - When XM6 Core 0 ran HDF (xm6_hdf_used == 1), XM6 already wrote bank_y & bank_uv
     *   straight to DRAM; with XM6 fused grain (OUT_GRAIN), ARM never dirties bank_y either
     *   -> skip BOTH bank_y and bank_uv clean (clean_us = 0)! */
    uint64_t clean_start = l0_ticks();
#ifndef V71R7_HOST_TEST
    if (!xm6_hdf_used && !(stages_applied & V71R7_L0_STAGE_GRAIN)) {
        photo_workspace_dcache_clean_chunked((uintptr_t)bank_y, g->active_y_bytes);
    }
    if (!xm6_hdf_used) {
        photo_workspace_dcache_clean_chunked((uintptr_t)bank_uv, g->active_y_bytes / 2U);
    }
#else
    if (!(xm6_hdf_used && (f->applied & V71R7_XM6_FUSED_OUT_GRAIN))) {
        photo_workspace_dcache_clean_chunked((uintptr_t)bank_y, g->active_y_bytes);
    }
    if (!xm6_hdf_used) {
        photo_workspace_dcache_clean_chunked((uintptr_t)bank_uv, g->active_y_bytes / 2U);
    }
#endif
    clean_us = duration_us(clean_start);

    atomic_store_explicit(&s->metrics.last_lut_us, lut_us, memory_order_relaxed);
    atomic_store_explicit(&s->metrics.last_hdf_us, hdf_us, memory_order_relaxed);
    atomic_store_explicit(&s->metrics.last_grain_us, grain_us, memory_order_relaxed);
    atomic_store_explicit(&s->metrics.last_clean_us, clean_us, memory_order_relaxed);
    timed(&s->metrics.grade_us, &s->metrics.max_grade_us,
          overlapped ? (lut_us + hdf_us + grain_us + clean_us) : duration_us(grade_start));

    if (render_should_abort(&cancel)) {
        return cancel.abort_reason;
    }
    if (!worker_layout(s, stage->ticket) || !armed(s)) {
        return V71R7_L0_EMPTY;
    }
    uint64_t now = now_ms();
    if (!fresh(now, eff_captured_ms)) {
        return V71R7_L0_TIMEOUT;
    }

    uint64_t generation = stage->generation;
    bank->captured_ms = eff_captured_ms;
    bank->captured_tick = eff_captured_tick;
    atomic_store(&bank->generation, generation);
    atomic_store(&bank->ticket, stage->ticket);
    if (capture_evidence && !live_reused) {
        evidence_capture_dst(s, stage, bank, g, generation);
    }
    if (index == LCD && eff_captured_ms != UINT64_MAX && eff_captured_ms > s->last_lcd_capture_ms) {
        s->last_lcd_capture_ms = eff_captured_ms;
    }

    if (!atomic_load(&s->metrics.grades) || atomic_load(&s->metrics.last_source_stamp) != stage->stamp) {
        COUNT(s, distinct_sources);
    } else {
        COUNT(s, repeated_sources);
    }
    atomic_store(&s->metrics.last_source_stamp, stage->stamp);
    atomic_store(&s->metrics.last_graded_ms, now);
    atomic_store(&s->last_stages_applied, stages_applied);

    if (stages_applied != s->last_logged_stages || g->route != s->last_logged_route) {
        s->last_logged_stages = stages_applied;
        s->last_logged_route = g->route;
        v71r7_flight_record(FX_Z8_FLIGHT_L0_WYSIWYG, l0_core_id(),
                            g->route, stages_applied, wstate->cfg_version);
    }

    if (render_should_abort(&cancel)) {
        return cancel.abort_reason;
    }
    atomic_store(&bank->state, BANK_READY);
    COUNT(s, grades);
    return V71R7_L0_OK;
}

/* Unified WYSIWYG Synchronous Frame Pipeline (LCD & non-async EVF):
 *   Live->LCD Shared Reuse OR Copy source
 *   -> Stage 0 (.cube 3D LUT via 4 MiB cache) -> Stage 1 (Ricoh HDF)
 *   -> Stage 2 (Fused Grain+Live Tee) -> D-Cache Clean -> Publish BANK_READY.
 */
static __attribute__((noinline))
uint32_t layer0_render_bank(Layer0Ctx *s, const Stage *stage, const SourcePlanes *source,
                            Bank *bank, int lut_active, const V71r7WysiwygOps *wops, int has_wops,
                            const V71r7WysiwygState *wstate)
{
    unsigned index = stage->ticket & ROUTE_MASK;
    const Geometry *g = l0_geom(stage->ticket);
    RenderCancelCtx cancel = {s, stage, V71R7_L0_OK};

    if (render_should_abort(&cancel)) {
        return cancel.abort_reason;
    }

    uint8_t *bank_y = (uint8_t *)bank->cpu_y;
    uint8_t *bank_uv = bank_y + g->private_uv_offset;
    Stage direct_stage = *stage;
    direct_stage.cpu = bank_y;

    uint32_t stages_applied = 0U;
    uint32_t lut_us = 0U, hdf_us = 0U;
    uint32_t want_lut_gen = 0U;
    if (lut_active) {
        if (!query_lut_active(s, &want_lut_gen)) {
            lut_active = 0;
            want_lut_gen = 0U;
        }
    }
    direct_stage.use_stnp = lut_active ? 0U : 1U;

    /* Single-Pass Live->LCD Shared Frame Consumer (legacy fallback ONLY when Layer0->Live
     * reverse sharing is NOT active; LCD LUT-only (hdf_level == 0) and active XM6 HDF
     * skip legacy forward reuse so LCD runs copy_source_frame under POOL_MUTEX + 16-band
     * raw pre/post guard at 60 fps and feeds Live via fs_l0_feed instead of getting
     * trapped forever in 30 fps live_reused!). */
    int live_reused = 0;
    uint64_t eff_captured_ms = stage->captured_ms;
    uint64_t eff_captured_tick = stage->captured_tick;
    int prefer_reverse_feed = (lut_active && wstate->hdf_level == 0U) ||
                              (wstate->active && wstate->hdf_level > 0U &&
                               has_wops && (!lut_active ? (wops->apply_hdf_nv12 != NULL)
                                                        : (wops->begin_hdf_nv12 != NULL)));
    if (index == LCD && g->width == 1024U && (g->height == 682U || g->height == 680U || g->height == 576U) &&
        (lut_active || wstate->hdf_level > 0U) &&
        !prefer_reverse_feed &&
        !filmsim_runtime_live_layer0_feed_active()) {
        uint32_t reused_stages = 0U;
        uint32_t reused_seq = 0U;
        uint64_t reused_age_us = 0U;
        uint64_t reuse_start = l0_ticks();
        int rrc = filmsim_live_try_copy_graded_lcd(g->width, g->height, want_lut_gen,
                                                   wstate->hdf_level, 65000U,
                                                   s->last_reused_live_seq,
                                                   bank_y, bank_uv, g->width,
                                                   &reused_stages, &reused_seq, &reused_age_us);
        if (rrc < 0) {
            return V71R7_L0_STALE;
        }
        if (rrc > 0) {
            uint64_t now_m = now_ms();
            uint64_t age_ms = reused_age_us / 1000U;
            uint64_t cap_ms = (now_m != UINT64_MAX && now_m >= age_ms)
                                  ? (now_m - age_ms)
                                  : stage->captured_ms;
            if (s->last_lcd_capture_ms != 0U && cap_ms != UINT64_MAX &&
                cap_ms < s->last_lcd_capture_ms) {
                /* Do not jump backwards in time relative to the already-displayed LCD frame */
                COUNT(s, live_reuse_misses);
            } else {
                uint32_t reuse_us = duration_us(reuse_start);
                uint64_t hz = l0_frequency();
                uint64_t now_t = l0_ticks();
                uint64_t age_ticks = hz ? ((reused_age_us / 1000000U) * hz +
                                           ((reused_age_us % 1000000U) * hz) / 1000000U)
                                        : 0U;
                eff_captured_ms = cap_ms;
                eff_captured_tick = (now_t >= age_ticks) ? (now_t - age_ticks) : stage->captured_tick;
                s->last_reused_live_seq = reused_seq;
                timed(&s->metrics.copy_us, &s->metrics.max_copy_us, reuse_us);
                atomic_store_explicit(&s->metrics.last_copy_us, reuse_us, memory_order_relaxed);
                atomic_store(&s->metrics.last_captured_ms, eff_captured_ms);
                COUNT(s, live_reuse_hits);
                __atomic_fetch_add(&l0_pv_telem_ensure()->l0_live_reuse_hits, 1U, __ATOMIC_RELAXED);
                stages_applied |= (reused_stages & (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF |
                                                    V71R7_L0_STAGE_GRAIN));
                live_reused = 1;
            }
        } else {
            COUNT(s, live_reuse_misses);
        }
    }

    if (!live_reused) {
        /* Copy validated source directly into exclusively-owned BANK_WORKING bank_y/bank_uv,
         * eliminating the redundant 1.05-1.64 MiB stage_cpu -> bank IMAGE_COPY while leaving
         * s->stage_cpu completely free for ARM HDF's 512 KiB scratch! */
        if (!copy_source_frame(s, &direct_stage, source)) {
            return V71R7_L0_STALE;
        }
    }
    if (render_should_abort(&cancel)) {
        return cancel.abort_reason;
    }

    uint64_t grade_start = l0_ticks();

    /* Capture source evidence quads before in-place LUT/HDF/Grain mutates bank_y/bank_uv. */
    int cap_evidence = !live_reused && evidence_needed(s, &direct_stage, g);
    if (cap_evidence) {
        evidence_capture_src(s, &direct_stage, g);
    }

    int neon_allowed = v71r7_neon_sentinel_is_allowed();
    atomic_store_explicit(&s->metrics.neon_active, neon_allowed ? 1U : 0U, memory_order_relaxed);

    /* Stage 0: .cube 3D LUT via fast 4 MiB tagged cache (full frame 0..height). */
    if (lut_active && !(stages_applied & V71R7_L0_STAGE_LUT)) {
        uint32_t lrc = layer0_run_lut_rows(s, &cancel, bank_y, bank_uv, g, stage->ticket,
                                           wstate, 0U, g->height, &want_lut_gen,
                                           &stages_applied, &lut_us);
        if (lrc != V71R7_L0_OK) {
            return lrc;
        }
    } else {
        int copy_smp = (!live_reused && neon_allowed && stage->copy_mode != 1U &&
                        fx_z8_lut_frame_count(v71r7_io_gate()) == 0U &&
                        !filmsim_runtime_photo_active()) ? 1 : 0;
        l0_update_smp_telemetry(s, copy_smp, 1);
    }

    /* Stage 1: Ricoh Optical HDF (XM6 Core 0 Slot 41 w/ fused Grain+Tee or ARM NEON fallback).
     * V71.7-r19: Lift the r16 XM6 ban during 45MP still develop — XM6 Still executes in ~19 ms
     * strips yielding Core 0 between strips, so LCD/sync attempts XM6 normally and skips slow
     * ARM NEON HDF if XM6 AUTO is transiently busy while FX_Z8_LUT_IO_FRAME is held. */
    Xm6FusedState fused;
    memset(&fused, 0, sizeof(fused));
    int xm6_hdf_used = 0;
    uint32_t rc = layer0_run_hdf_sync(s, &cancel, bank, bank_y, bank_uv, g, stage->ticket,
                                      wops, has_wops, wstate, 1 /* try_xm6_begin_finish */,
                                      0 /* xm6_already_attempted */,
                                      want_lut_gen, cap_evidence, live_reused,
                                      &stages_applied, &hdf_us, &xm6_hdf_used, &fused);
    if (rc == V71R7_L0_OK) {
        /* Stage 2 Grain + Demand-Driven Live Push + Cache Clean + Publish BANK_READY. */
        rc = layer0_finish_and_publish_bank(s, &direct_stage, bank,
                                            eff_captured_ms, eff_captured_tick,
                                            grade_start, stages_applied, want_lut_gen,
                                            lut_us, hdf_us, live_reused, xm6_hdf_used,
                                            0 /* overlapped */, cap_evidence,
                                            wops, has_wops, wstate, &fused);
    }
    layer0_fused_abort(&fused, g, rc);
    return rc;
}

/* Stack-local async XM6 Core 0 pending frame (strictly confined to one make_frame() call;
 * guaranteed drained before ANY exit path from make_frame()). */
typedef struct {
    int active;
    int io_held;
    int capture_evidence;
    Bank *bank;
    Stage stage;
    uint64_t eff_captured_ms;
    uint64_t eff_captured_tick;
    uint64_t frame_start;
    uint64_t grade_start;
    uint64_t hdf_start;
    uint64_t evf_start_vsync;
    uint32_t cpu_pre_us;
    uint32_t hdf_begin_us;
    uint32_t stages_applied;
    uint32_t want_lut_gen;
    uint32_t lut_us;
    uint64_t xm6_tok[8]; /* 64 B, 8-byte aligned V71r7Xm6FusedTok / Z8Xm6AsyncPreviewToken */
    Xm6FusedState fused;
} PendingXm6Frame;

static __attribute__((noinline))
uint32_t drain_pending_xm6(Layer0Ctx *s, PendingXm6Frame *pend, FxZ8LutIoGate *gate,
                           const V71r7WysiwygOps *wops, int has_wops,
                           const V71r7WysiwygState *wstate, int overlapped,
                           unsigned *graded_io)
{
    if (!pend->active) {
        return V71R7_L0_OK;
    }

    Bank *bank = pend->bank;
    uint32_t ticket = pend->stage.ticket;
    unsigned index = ticket & ROUTE_MASK;
    const Geometry *g = l0_geom(ticket);
    uint8_t *bank_y = (uint8_t *)bank->cpu_y;
    uint8_t *bank_uv = bank_y + g->private_uv_offset;
    uint64_t drain_start = l0_ticks();

    v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_REAR_HDF_GRAIN, 0U, ticket);
    uint64_t fin_start = l0_ticks();
    int hrc = wops->finish_hdf_nv12(wops->ctx, pend->xm6_tok, (uint32_t)sizeof(pend->xm6_tok));
    uint32_t fin_wait_us = duration_us(fin_start);
    uint32_t hdf_cpu_us = pend->hdf_begin_us + fin_wait_us;
    v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);

    uint32_t rc = V71R7_L0_OK;
    int xm6_hdf_used = 0;

    if (hrc == -2) {
        rc = REAR_HUNG_DMA;
    } else if (hrc < 0) {
        RenderCancelCtx cancel = {s, &pend->stage, V71R7_L0_OK};
        (void)render_should_abort(&cancel);
        rc = (cancel.abort_reason != V71R7_L0_OK) ? cancel.abort_reason : V71R7_L0_STALE;
    } else if (hrc == 0) {
        pend->stages_applied |= V71R7_L0_STAGE_HDF;
        xm6_hdf_used = 1;
        uint8_t fin_applied =
            ((const V71r7Xm6FusedTok *)(const void *)pend->xm6_tok)->applied_flags;
        if (fin_applied != 0U) {
            pend->fused.applied = fin_applied;
        }
        if (pend->fused.applied & V71R7_XM6_FUSED_OUT_GRAIN) {
            pend->stages_applied |= V71R7_L0_STAGE_GRAIN;
        }
    } else {
        /* hrc == 1: XM6 unavailable/fallback -> run synchronous ARM HDF (or skip cleanly if
         * still_grade != 0 in XM6 AUTO mode so EVF avoids a ~20 ms ARM NEON hitch). */
        pend->fused.applied = 0U;
        RenderCancelCtx cancel = {s, &pend->stage, V71R7_L0_OK};
        rc = layer0_run_hdf_sync(s, &cancel, bank, bank_y, bank_uv, g, ticket,
                                 wops, has_wops, wstate, 0 /* ARM fallback */,
                                 1 /* xm6_already_attempted */,
                                 pend->want_lut_gen, pend->capture_evidence, 0 /* live_reused */,
                                 &pend->stages_applied, &hdf_cpu_us, &xm6_hdf_used, NULL);
    }

    if (rc == V71R7_L0_OK) {
        rc = layer0_finish_and_publish_bank(s, &pend->stage, bank,
                                            pend->eff_captured_ms, pend->eff_captured_tick,
                                            pend->grade_start, pend->stages_applied,
                                            pend->want_lut_gen, pend->lut_us, hdf_cpu_us,
                                            0 /* live_reused */, xm6_hdf_used,
                                            overlapped, pend->capture_evidence,
                                            wops, has_wops, wstate, &pend->fused);
    }

    layer0_fused_abort(&pend->fused, g, rc);
    pend->fused.attempted = 0U;
    pend->fused.applied = 0U;

    v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_WORKER_STEP, 0U, ticket);
    if (pend->io_held) {
        fx_z8_lut_io_drop(gate);
        pend->io_held = 0;
    }
    pend->active = 0;
    pend->bank = NULL;

    if (rc == REAR_HUNG_DMA) {
        layer0_quarantine_bank(s, bank, ticket);
        return REAR_HUNG_DMA;
    }
    if (rc == V71R7_L0_TIMEOUT) {
        COUNT(s, grade_timeouts);
    }
    if (rc != V71R7_L0_OK) {
        atomic_store(&bank->state, BANK_FREE);
        return rc;
    }

    uint32_t drain_us = duration_us(drain_start);
    uint32_t eff_frame_us = overlapped ? (pend->cpu_pre_us + drain_us)
                                       : duration_us(pend->frame_start);
    if (index == EVF) {
        evf_record_paced_frame(s, pend->evf_start_vsync, eff_frame_us);
    }
    timed(&s->metrics.frame_us, &s->metrics.max_frame_us, eff_frame_us);
    if (overlapped) {
        COUNT(s, overlapped_frames);
    }
    if (graded_io) {
        ++(*graded_io);
    }
    return V71R7_L0_OK;
}

/* Drain helper for inside make_frame()'s loop. Returns 1 to continue, 0 to break. */
static __attribute__((noinline))
int layer0_drain_pend_in_loop(Layer0Ctx *s, RouteState *r, PendingXm6Frame *pend,
                              FxZ8LutIoGate *gate, const V71r7WysiwygOps *wops,
                              int has_wops, const V71r7WysiwygState *wstate,
                              int overlapped, unsigned *graded_io,
                              uint64_t *last_activity_ms, uint32_t *rc_io)
{
    uint32_t drc = drain_pending_xm6(s, pend, gate, wops, has_wops, wstate, overlapped, graded_io);
    if (drc == REAR_HUNG_DMA) {
        *rc_io = V71R7_L0_BUSY;
        return 0;
    }
    if (drc == V71R7_L0_EMPTY) {
        r->last_tried_gen = atomic_load_explicit(&r->history_head, memory_order_acquire);
        *rc_io = drc;
        return 0;
    }
    if (drc != V71R7_L0_OK && drc != V71R7_L0_STALE) {
        *rc_io = drc;
        return 0;
    }
    *last_activity_ms = now_ms();
    return 1;
}

static __attribute__((noinline)) int evf_wait_should_stop(const Layer0Ctx *s)
{
    return is_still_capturing(s) || anchor_pool_suspended(s) ||
           (atomic_load_explicit(&s->power_closing, memory_order_relaxed) |
            atomic_load_explicit(&s->stop_lifecycle, memory_order_relaxed)) != 0U;
}

/* V71.7-r14 two-phase EVF bank wait when output_bank() returns NULL (enqueue_hook firing
 * ~50-150 us before vsync_hook retires g-3 -> BANK_FREE & display_hook presents g-1, both
 * when pend.active == 1 AND when pend.active == 0):
 * - Phase 1 (<= 250 us sub-tick micro-poll, stall-bounded at 256 for static-clock host mocks):
 *   read-only poll of BANK_FREE with CPU yield (0% display_claim contention!), catching the
 *   ~80 us vsync_hook retirement on Z8 silicon with ZERO 1 ms TOPPERS dly_tsk(0) tick sleep!
 * - Phase 2 (<= 1500 us, max 2 calls): 1-tick SLEEP_MS(0U) fallback (or preview_delay() if
 *   COOP_SLICE_US is reached) before falling back to pend drain or wait_no_bank. */
static __attribute__((noinline))
Bank *evf_wait_output_bank(Layer0Ctx *s, uint32_t ticket, const V71r7WysiwygOps *pend_wops,
                           int *err_out, uint64_t *slice_start)
{
    *err_out = 0;
    uint64_t t0 = l0_ticks();
    uint64_t last_t = t0;
    uint64_t last_poll_t = t0;
    for (unsigned stall = 0U;
         duration_us(t0) < 250U && stall < 256U && duration_us(*slice_start) < COOP_SLICE_US; ) {
        if (evf_wait_should_stop(s) || !armed(s)) {
            return NULL;
        }
        l0_cpu_relax();
        if (has_free_bank(s)) {
            Bank *bank = output_bank(s, ticket);
            if (bank) {
                return bank;
            }
        }
        uint64_t cur_t = l0_ticks();
        if (cur_t == last_t) {
            ++stall;
        } else {
            stall = 0U;
            last_t = cur_t;
            if (pend_wops && elapsed_us(last_poll_t, cur_t) >= 10U) {
                last_poll_t = cur_t;
                if (pend_wops->poll_hdf_done(pend_wops->ctx)) {
                    return NULL;
                }
            }
        }
    }
    for (unsigned k = 0U; k < 2U && duration_us(t0) < 1500U; ++k) {
        if (evf_wait_should_stop(s) || !armed(s) ||
            (pend_wops && pend_wops->poll_hdf_done(pend_wops->ctx))) {
            break;
        }
        if (duration_us(*slice_start) >= COOP_SLICE_US) {
            if (!preview_delay(s, slice_start)) {
                *err_out = 1;
                break;
            }
        } else if (SLEEP_MS(0U) != 0) {
            *err_out = 1;
            break;
        }
        Bank *bank = output_bank(s, ticket);
        if (bank) {
            return bank;
        }
    }
    return NULL;
}

/* V71.7-r10/r13 dual-event cooperative poll while XM6(N) is in-flight on EVF and source N+1
 * has not yet arrived. Never aborts on COOP_SLICE_US (preview_delay is hidden inside XM6
 * flight after begin_hdf_nv12 instead, preventing periodic 3-frame overlap collapse).
 * Returns: 2 = source N+1 arrived while XM6(N) still running (overlap!),
 *          1 = drain pend now (XM6 done, still/suspend/close abort, or 12 ms cap),
 *         -1 = SLEEP_MS(0) error. */
static __attribute__((noinline))
int evf_wait_pend_or_source(Layer0Ctx *s, const RouteState *r, uint32_t lag,
                            const V71r7WysiwygOps *wops)
{
    if (wops->poll_hdf_done(wops->ctx)) {
        return 1;
    }
    uint64_t t0 = l0_ticks();
    while (duration_us(t0) < 12000U) {
        if (evf_wait_should_stop(s)) {
            return 1;
        }
        uint64_t nh = atomic_load_explicit(&r->history_head, memory_order_acquire);
        if (nh > lag && (nh - lag) > r->last_tried_gen) {
            return 2;
        }
        if (SLEEP_MS(0U) != 0) {
            return -1;
        }
        if (wops->poll_hdf_done(wops->ctx)) {
            return 1;
        }
    }
    return 1;
}

/* V71.7-r13/r14 fast-yield up to 6.5 ms via SLEEP_MS(0) (dly_tsk(0)) for 60 Hz EVF source
 * arrival so fast 13-14 ms frames NEVER overshoot N+1 at 16.68 ms via dly_tsk(1), while
 * falling back to SLEEP_MS(1) in 15 fps low-light or at strict COOP_SLICE_US (48 ms) cap.
 * Returns: 1 = wake immediately (source or abort), 0 = timed out, -1 = sleep error. */
static __attribute__((noinline))
int evf_fast_yield_source(Layer0Ctx *s, const RouteState *r, uint32_t lag, uint64_t slice_start)
{
    if (duration_us(slice_start) >= COOP_SLICE_US) {
        return 0;
    }
    uint64_t t0 = l0_ticks();
    while (duration_us(t0) < 6500U) {
        if (SLEEP_MS(0U) != 0) {
            return -1;
        }
        uint64_t nh = atomic_load_explicit(&r->history_head, memory_order_acquire);
        if ((nh > lag && (nh - lag) > r->last_tried_gen) ||
            (atomic_load_explicit(&s->pool_suspended, memory_order_relaxed) |
             atomic_load_explicit(&s->power_closing, memory_order_relaxed) |
             atomic_load_explicit(&s->stop_lifecycle, memory_order_relaxed)) != 0U) {
            return 1;
        }
    }
    return 0;
}

/* V71.7-r24/r25: Low-overshoot cooperative yield for next 60 Hz EVF VSync when ISP runs at 120 Hz.
 * Avoids TOPPERS SLEEP_MS(1) (2.1-4.4 ms actual sleep on Z8 silicon!) overshooting V+1 while
 * strictly respecting COOP_SLICE_US (48 ms) so AFLENS/WTDG_C3 always get dly_tsk(1).
 * When wops != NULL (XM6 pend in flight, no LUT), performs dual-event wait:
 *   returns 1 = XM6 finished (drain pend immediately!) or stop requested,
 *           2 = VSync arrived while XM6 still in-flight (proceed directly into async overlap!),
 *           0 = timed out / COOP_SLICE_US reached, -1 = SLEEP_MS(0) error. */
static __attribute__((noinline))
int l0_fast_yield_vsync(Layer0Ctx *s, const _Atomic uint64_t *vseq_ptr,
                        uint64_t ref_vsync, uint32_t need_vsync,
                        const V71r7WysiwygOps *wops, uint64_t slice_start)
{
    if (wops && wops->poll_hdf_done(wops->ctx)) {
        return 1;
    }
    if (duration_us(slice_start) >= COOP_SLICE_US) {
        return 0;
    }
    uint64_t t0 = l0_ticks();
    uint64_t last_t = t0;
    for (unsigned stall = 0U;
         duration_us(t0) < 10000U && duration_us(slice_start) < COOP_SLICE_US && stall < 256U; ) {
        if (SLEEP_MS(0U) != 0) {
            return -1;
        }
        if (evf_wait_should_stop(s) || (wops && wops->poll_hdf_done(wops->ctx))) {
            return 1;
        }
        uint64_t ev_seq = atomic_load_explicit(vseq_ptr, memory_order_acquire);
        if (ev_seq >= ref_vsync && (ev_seq - ref_vsync) >= need_vsync) {
            return 2;
        }
        uint64_t cur_t = l0_ticks();
        if (cur_t == last_t) {
            ++stall;
        } else {
            stall = 0U;
            last_t = cur_t;
        }
    }
    return 0;
}

static __attribute__((noinline))
int layer0_config_changed(const Layer0Ctx *s, int lut_active,
                          const V71r7WysiwygOps *wops, int has_wops,
                          const V71r7WysiwygState *wstate)
{
    uint32_t cur_g = 0U;
    if (query_lut_active(s, &cur_g) != lut_active) {
        return 1;
    }
    V71r7WysiwygState cur_ws;
    (void)query_wysiwyg_state(s, wops, has_wops, &cur_ws);
    return cur_ws.active != wstate->active ||
           cur_ws.hdf_level != wstate->hdf_level ||
           cur_ws.zf_intensity != wstate->zf_intensity ||
           cur_ws.xm6_mode != wstate->xm6_mode ||
           cur_ws.monochrome != wstate->monochrome ||
           cur_ws.cfg_version != wstate->cfg_version;
}

static __attribute__((noinline)) uint32_t make_frame(Layer0Ctx *s, int lut_active,
                                                     const V71r7WysiwygOps *wops, int has_wops,
                                                     const V71r7WysiwygState *wstate)
{
    uint64_t entered = l0_ticks();
    uint64_t slice_start = entered;
    uint32_t ticket = observe_route(s);
    unsigned index = ticket & ROUTE_MASK;
    if (index == EVF && s->evf_slice_start) {
        slice_start = s->evf_slice_start;
    }
    s->evf_slice_start = 0U;

    /* Reset EVF pacing EMA/hysteresis/backoff on route switch OR LUT/WYSIWYG config change. */
    if (index != EVF) {
        if (s->evf_pace_ticket != NO_ROUTE || s->evf_ema_frame_us != 0U || s->evf_pace_30 != 0U) {
            evf_reset_pacing(s, NO_ROUTE);
        }
    } else {
        uint32_t cfg_sig = UINT32_C(0x80000000) |
                           ((uint32_t)((wstate->hdf_level >> 4U) & 3U) << 29) |
                           ((uint32_t)(lut_active != 0) << 28) |
                           ((uint32_t)(wstate->active != 0U) << 27) |
                           ((uint32_t)(wstate->hdf_level & 7U) << 24) |
                           ((uint32_t)(wstate->zf_intensity & 15U) << 20) |
                           ((uint32_t)(wstate->xm6_mode & 3U) << 18) |
                           ((uint32_t)(wstate->monochrome & 1U) << 17) |
                           (wstate->cfg_version & 0x1FFFFU);
        if (s->evf_pace_ticket != ticket ||
            (s->evf_pace_cfg_sig != 0U && s->evf_pace_cfg_sig != cfg_sig)) {
            evf_reset_pacing(s, ticket);
        }
        s->evf_pace_cfg_sig = cfg_sig;
    }

    if (is_still_capturing(s)) {
        COUNT(s, jpeg_pauses);
        return V71R7_L0_EMPTY;
    }
    if (!worker_layout(s, ticket) || !preview_checkpoint(s, &slice_start)) {
        return V71R7_L0_EMPTY;
    }

    /* Always guard single-512MiB XM6 window at allocation time so enabling LUT BEFORE HDF
     * never leaves workspace straddling a 512 MiB boundary and forcing slow ARM HDF later! */
    int want_xm6_guard = 1;
    uint32_t rc = prepare_workspace(s, &slice_start, want_xm6_guard);
    if (rc != V71R7_L0_OK) {
        return rc;
    }

    RouteState *r = &s->route[index];
    const Geometry *g = l0_geom(ticket);
    int neon = v71r7_neon_sentinel_is_allowed();
    atomic_store_explicit(&s->metrics.sentinel_status, neon ? 1U : 0U, memory_order_relaxed);
    if (!neon) {
        atomic_store_explicit(&s->metrics.neon_active, 0U, memory_order_relaxed);
    }

    int evf_neon = (index == EVF && neon);
    unsigned turn_ms = evf_neon ? EVF_NEON_STEP_MS : (neon ? LCD_NEON_STEP_MS : STEP_BURST_MS);
    unsigned turn_frames = evf_neon ? EVF_NEON_STEP_FRAMES
                                    : (neon ? LCD_NEON_STEP_FRAMES : STEP_MAX_FRAMES);
    COUNT(s, step_bursts);

    int evf_async_capable = evf_neon && g->height != 720U && has_wops &&
                            wops->begin_hdf_nv12 != NULL &&
                            wops->poll_hdf_done != NULL &&
                            wops->finish_hdf_nv12 != NULL &&
                            wstate->hdf_level > 0U &&
                            wstate->xm6_mode == 0U;

    FxZ8LutIoGate *gate = v71r7_io_gate();
    PendingXm6Frame pend;
    memset(&pend, 0, sizeof(pend));

    uint64_t last_activity_ms = now_ms();
    uint64_t burst_start = evf_neon ? tick_ms(entered) : last_activity_ms;
    uint64_t last_seen_head = atomic_load_explicit(&r->history_head, memory_order_acquire);
    int wait_src_yielded = 0;
    unsigned graded = 0U;
    int turn_expired = 0;

    /* INVARIANT: ZERO `return` inside this loop — every `break` exits to the mandatory
     * post-loop `if (pend.active) drain_pending_xm6(...)` guarantee! */
    while (graded < turn_frames) {
        uint64_t now = now_ms();
        if (now == UINT64_MAX || now < burst_start) {
            break;
        }
        if ((now - burst_start) >= turn_ms) {
            turn_expired = 1;
            break;
        }
        if (anchor_pool_suspended(s) || atomic_load(&s->power_closing) ||
            atomic_load(&s->stop_lifecycle)) {
            rc = V71R7_L0_EMPTY;
            break;
        }
        if (is_still_capturing(s)) {
            COUNT(s, jpeg_pauses);
            break;
        }
        if (!worker_layout(s, ticket) || !armed(s)) {
            rc = V71R7_L0_EMPTY;
            break;
        }
        /* FIX #4: Instant i-menu config perception (< 17 ms) when no XM6 frame is in-flight;
         * reset EVF pacing immediately so toggling LUT/HDF/Grain exits backed-off 30 mode! */
        if (!pend.active && layer0_config_changed(s, lut_active, wops, has_wops, wstate)) {
            if (index == EVF) {
                evf_reset_pacing(s, ticket);
            }
            break;
        }
        int photo_active = filmsim_runtime_photo_active();
        int still_grade = (fx_z8_lut_frame_count(gate) != 0U) || photo_active ||
                          filmsim_runtime_xm6_still_in_flight();
        int live_indep_raw = evf_neon && filmsim_runtime_live_independent_active();
        /* V71.7-r20: On 120 Hz EVF, 2-VSync pacing = silky 60.00 fps with 46% XM6 headroom
         * for 30 fps Live Photo. On 60 Hz EVF without 3D LUT (HDF+Grain only = 6.3 ms XM6),
         * allow full 60 fps + 30 fps Live (54% total XM6); only throttle 60 Hz EVF when
         * heavy 3D LUT is also active (or let delivery pacing step down automatically). */
        int live_indep = live_indep_raw && (lut_active || evf_is_120hz(s));
        evf_eval_delivery_pacing(s, r, index, live_indep, still_grade, now);
        uint64_t head = atomic_load_explicit(&r->history_head, memory_order_acquire);
        uint32_t lag = atomic_load(&s->metrics.source_lag);
        if (head != last_seen_head) {
            last_seen_head = head;
            last_activity_ms = now;
        }
        if (head <= lag || (head - lag) <= r->last_tried_gen) {
            if (pend.active) {
                wait_src_yielded = 0;
                int wres = evf_wait_pend_or_source(s, r, lag, wops);
                if (wres == 2) {
                    /* Source N+1 arrived while XM6(N) is running -> proceed to overlap! */
                    head = atomic_load_explicit(&r->history_head, memory_order_acquire);
                    if (head > lag && (head - lag) > r->last_tried_gen) {
                        last_seen_head = head;
                        last_activity_ms = now_ms();
                        goto have_source;
                    }
                }
                if (!layer0_drain_pend_in_loop(s, r, &pend, gate, wops, has_wops, wstate,
                                               0, &graded, &last_activity_ms, &rc) ||
                    wres < 0 || graded >= turn_frames) {
                    break;
                }
                continue;
            }
            COUNT(s, wait_no_source);
            if (now >= last_activity_ms && (now - last_activity_ms) >= STEP_IDLE_MS) {
                break;
            }
            if (evf_neon && s->evf_pace_30 != 1U && !wait_src_yielded && !live_indep && !photo_active) {
                int wake = evf_fast_yield_source(s, r, lag, slice_start);
                if (wake < 0) {
                    break;
                }
                if (wake > 0) {
                    continue;
                }
                wait_src_yielded = 1;
            }
            if (!preview_delay(s, &slice_start)) {
                break;
            }
            continue;
        }
        have_source:;
        wait_src_yielded = 0;
        /* FIX #1: Prioritize already-finished Frame N BEFORE throttle / bank alloc / copy(N+1)! */
        if (pend.active && wops->poll_hdf_done(wops->ctx)) {
            if (!layer0_drain_pend_in_loop(s, r, &pend, gate, wops, has_wops, wstate,
                                           0, &graded, &last_activity_ms, &rc) ||
                graded >= turn_frames) {
                break;
            }
            continue;
        }
        if (index == LCD && neon && now >= s->last_neon_frame_ms &&
            (now - s->last_neon_frame_ms) < LCD_NEON_FRAME_INTERVAL_MS) {
            if (!preview_delay(s, &slice_start)) {
                break;
            }
            continue;
        }
        /* FIX #2 + V71.7-r19/r24/r28: Delivery-based EVF VSync pacing:
         * - need_vsync = 2: Mode 1 (30 fps on 60 Hz VSync, 60 fps on 120 Hz VSync), live_indep,
         *   OR photo_active (V71.7-r28: frees ~81% CPU2 for prio-31 45MP filmsim_photo_worker
         *   while keeping 100% LUT+HDF+Grain visible & feeding 30 fps Live post-roll, cutting
         *   EVF Live processing time by ~1.0-1.2 s back to LCD speed without tripping evf_pace_30!).
         * - need_vsync = 1: Z8 real-silicon 120 Hz ISP enqueue on 60 Hz EVF VSync (!evf_is_120hz
         *   && evf_src_is_120hz) -> grade strictly 1 fresh frame per 60 Hz VSync (60.00 fps locked,
         *   zero wasted double-grading per VSync, zero 5-bank wait_no_bank starvation!). */
        uint32_t need_vsync = 0U;
        if (evf_neon) {
            if (live_indep || s->evf_pace_30 == 1U || photo_active) {
                need_vsync = 2U;
            } else if (evf_src_is_120hz(s) && !evf_is_120hz(s)) {
                need_vsync = 1U;
            }
        } else if (index == LCD && neon && lcd_120_on_60(s) &&
                   (s->last_neon_frame_ms == 0U ||
                    (now >= s->last_neon_frame_ms && (now - s->last_neon_frame_ms) < 20U))) {
            need_vsync = 1U;
        }
        if (need_vsync > 0U) {
            if (pend.active && (live_indep || photo_active)) {
                if (!layer0_drain_pend_in_loop(s, r, &pend, gate, wops, has_wops, wstate,
                                               0, &graded, &last_activity_ms, &rc) ||
                    graded >= turn_frames) {
                    break;
                }
                continue;
            }
            const _Atomic uint64_t *vseq_p = vsync_seq(s, index);
            uint64_t ref_vsync = pend.active ? pend.evf_start_vsync : s->last_evf_paced_vsync;
            uint64_t ev_seq = atomic_load_explicit(vseq_p, memory_order_acquire);
            if (ref_vsync != 0U && ev_seq >= ref_vsync && (ev_seq - ref_vsync) < need_vsync) {
                if (pend.active && need_vsync == 1U) {
                    if (lut_active) {
                        /* V71.7-r25: With 3D LUT + XM6 active on 120 Hz ISP / 60 Hz VSync (e.g.
                         * half-press AF), NEVER serialize copy+LUT+XM6 (~22 ms > 16.67 ms)!
                         * Fall through so copy(N+1)+LUT(N+1) overlaps XM6(N) (~11.5 ms wall time),
                         * then enforce 1-frame/VSync pacing right before submitting XM6(N+1). */
                    } else {
                        /* HDF+Grain only: dual-event wait for XM6 done (0 ms drain) OR V+1
                         * (immediate overlap recovery if AF preemption delayed Frame N). */
                        int wake = l0_fast_yield_vsync(s, vseq_p, ref_vsync, need_vsync,
                                                       wops, slice_start);
                        if (wake < 0) {
                            break;
                        }
                        if (wake != 2) {
                            if (!layer0_drain_pend_in_loop(s, r, &pend, gate, wops, has_wops, wstate,
                                                           0, &graded, &last_activity_ms, &rc) ||
                                graded >= turn_frames) {
                                break;
                            }
                            continue;
                        }
                    }
                } else {
                    if (index == EVF) {
                        evf_note_pace_skip(s, head - lag, live_indep);
                    } else {
                        __atomic_fetch_add(&l0_pv_telem_ensure()->l0_lcd_120_holds, 1U, __ATOMIC_RELAXED);
                    }
                    if (need_vsync == 1U) {
                        int wake = l0_fast_yield_vsync(s, vseq_p, ref_vsync, need_vsync,
                                                       NULL, slice_start);
                        if (wake < 0) {
                            break;
                        }
                        if (wake > 0) {
                            continue;
                        }
                    }
                    if (!preview_delay(s, &slice_start)) {
                        break;
                    }
                    continue;
                }
            }
        }

        Bank *bank = output_bank(s, ticket);
        if (!bank && index == EVF) {
            int bw_err = 0;
            bank = evf_wait_output_bank(s, ticket, pend.active ? wops : NULL,
                                        &bw_err, &slice_start);
            if (!bank && bw_err) {
                break;
            }
        }
        if (!bank) {
            if (pend.active) {
                if (!layer0_drain_pend_in_loop(s, r, &pend, gate, wops, has_wops, wstate,
                                               0, &graded, &last_activity_ms, &rc) ||
                    graded >= turn_frames) {
                    break;
                }
                continue;
            }
            COUNT(s, wait_no_bank);
            if (!preview_delay(s, &slice_start)) {
                break;
            }
            continue;
        }

        uint32_t epoch = fx_z8_lut_io_epoch(gate);
        if (!fx_z8_lut_io_take(gate, epoch)) {
            atomic_store(&bank->state, BANK_FREE);
            rc = V71R7_L0_EMPTY;
            break;
        }
        int next_io_held = 1;

        uint64_t evf_start_vsync =
            atomic_load_explicit(vsync_seq(s, index), memory_order_acquire);
        Stage snapshot;
        SourcePlanes source;
        uint64_t frame_start = l0_ticks();
        v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_REAR_COPY, 0U, ticket);

        if (!read_source_frame(s, ticket, &snapshot, &source)) {
            v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_WORKER_STEP, 0U, ticket);
            fx_z8_lut_io_drop(gate);
            next_io_held = 0;
            atomic_store(&bank->state, BANK_FREE);
            if (pend.active) {
                if (!layer0_drain_pend_in_loop(s, r, &pend, gate, wops, has_wops, wstate,
                                               0, &graded, &last_activity_ms, &rc) ||
                    graded >= turn_frames) {
                    break;
                }
                continue;
            }
            rc = V71R7_L0_OK;
            last_activity_ms = now_ms();
            if (!preview_delay(s, &slice_start)) {
                break;
            }
            continue;
        }

        if (!evf_async_capable) {
            /* Synchronous path (LCD, or EVF without async XM6 HDF). */
            rc = layer0_render_bank(s, &snapshot, &source, bank, lut_active, wops, has_wops, wstate);
            v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_WORKER_STEP, 0U, ticket);
            fx_z8_lut_io_drop(gate);
            next_io_held = 0;

            if (rc == REAR_HUNG_DMA) {
                layer0_quarantine_bank(s, bank, ticket);
                rc = V71R7_L0_BUSY;
                break;
            }
            if (rc == V71R7_L0_STALE) {
                atomic_store(&bank->state, BANK_FREE);
                rc = V71R7_L0_OK;
                last_activity_ms = now_ms();
                if (!preview_delay(s, &slice_start)) {
                    break;
                }
                continue;
            }
            if (rc == V71R7_L0_TIMEOUT) {
                COUNT(s, grade_timeouts);
            }
            if (rc != V71R7_L0_OK) {
                if (rc == V71R7_L0_EMPTY) {
                    r->last_tried_gen = atomic_load_explicit(&r->history_head, memory_order_acquire);
                }
                atomic_store(&bank->state, BANK_FREE);
                break;
            }

            uint32_t frame_us_now = duration_us(frame_start);
            if (index == LCD && neon) {
                s->last_neon_frame_ms = now;
                s->last_evf_paced_vsync = evf_start_vsync;
            } else if (index == EVF) {
                evf_record_paced_frame(s, evf_start_vsync, frame_us_now);
            }
            timed(&s->metrics.frame_us, &s->metrics.max_frame_us, frame_us_now);
            ++graded;
            last_activity_ms = now_ms();
            int arm_capture = (fx_z8_lut_frame_count(gate) != 0U) || photo_active;
            if (!(!arm_capture ? preview_checkpoint(s, &slice_start)
                               : preview_delay(s, &slice_start))) {
                break;
            }
            continue;
        }

        /* ====================================================================
         * V71.7-r8 2-Bank Async XM6 Overlap Path on EVF:
         *   1. Copy source -> bank_next (~3.8 ms, overlapping pend's XM6 Core 0!)
         *   2. If pend still running on XM6 & LUT active: Top-half LUT on bank_next (~2.2 ms!)
         *   3. Drain & Publish pend (~0 ms XM6 wait + Fused SMP Grain+Tee + Publish!)
         *   4. Finish remaining LUT rows on bank_next (half..h or 0..h)
         *   5. Submit bank_next asynchronously to XM6 into pend (or finish sync on last frame)
         * ==================================================================== */
        uint8_t *bank_y = (uint8_t *)bank->cpu_y;
        uint8_t *bank_uv = bank_y + g->private_uv_offset;
        Stage direct_stage = snapshot;
        direct_stage.cpu = bank_y;
        RenderCancelCtx cancel = {s, &direct_stage, V71R7_L0_OK};
        uint32_t stages_applied = 0U;
        uint32_t lut_us = 0U;
        uint32_t want_lut_gen = 0U;
        int eff_lut_active = lut_active;
        if (eff_lut_active && !query_lut_active(s, &want_lut_gen)) {
            eff_lut_active = 0;
            want_lut_gen = 0U;
        }
        direct_stage.use_stnp = eff_lut_active ? 0U : 1U;
        uint32_t lut_done_row = 0U;
        int next_cap_evidence = !pend.active && evidence_needed(s, &direct_stage, g);
        int had_pend = pend.active;
        int did_overlap_work = 0;

        if (render_should_abort(&cancel)) {
            rc = cancel.abort_reason;
        } else {
            did_overlap_work = 1;
            if (!copy_source_frame(s, &direct_stage, &source)) {
                rc = V71R7_L0_STALE;
            } else if (render_should_abort(&cancel)) {
                rc = cancel.abort_reason;
            } else {
                rc = V71R7_L0_OK;
            }
        }

        uint64_t grade_start = l0_ticks();
        if (rc == V71R7_L0_OK) {
            if (next_cap_evidence) {
                evidence_capture_src(s, &direct_stage, g);
            }
            int neon_allowed = v71r7_neon_sentinel_is_allowed();
            atomic_store_explicit(&s->metrics.neon_active, neon_allowed ? 1U : 0U,
                                  memory_order_relaxed);

            if (pend.active && eff_lut_active && !wops->poll_hdf_done(wops->ctx)) {
                /* V71.7-r25: Single 3/4-band overlap LUT (0..638 during XM6 flight, 638..852
                 * after drain -> 2 SMP barriers/frame instead of 4, ~8.4 ms copy+3/4-LUT matches
                 * Z8's ~8.7-9.8 ms XM6 HDF+Grain flight!). When CPU2 is transiently preempted by
                 * AF-C/Subject Detection during half-press, CPU1 helper steals 16-row stripes
                 * continuously across all 638 rows without stalling at 212-row quarter barriers! */
                uint32_t target_row = ((g->height * 3U) >> 2) & ~1U;
                rc = layer0_run_lut_rows(s, &cancel, bank_y, bank_uv, g, ticket, wstate,
                                         0U, target_row, &want_lut_gen,
                                         &stages_applied, &lut_us);
                if (rc == V71R7_L0_OK) {
                    if (want_lut_gen == 0U) {
                        eff_lut_active = 0;
                    } else {
                        lut_done_row = target_row;
                    }
                }
            }
        }
        uint32_t cpu_pre_us = duration_us(frame_start);

        if (pend.active) {
            uint32_t drain_rc = V71R7_L0_OK;
            if (!layer0_drain_pend_in_loop(s, r, &pend, gate, wops, has_wops, wstate,
                                           did_overlap_work, &graded, &last_activity_ms,
                                           &drain_rc)) {
                atomic_store(&bank->state, BANK_FREE);
                fx_z8_lut_io_drop(gate);
                next_io_held = 0;
                rc = drain_rc;
                break;
            }
        }

        uint64_t part2_start = l0_ticks();
        if (rc == V71R7_L0_OK) {
            if (eff_lut_active && !(stages_applied & V71R7_L0_STAGE_LUT)) {
                rc = layer0_run_lut_rows(s, &cancel, bank_y, bank_uv, g, ticket, wstate,
                                         lut_done_row, g->height, &want_lut_gen,
                                         &stages_applied, &lut_us);
            } else if (!eff_lut_active) {
                int copy_smp = (v71r7_neon_sentinel_is_allowed() && direct_stage.copy_mode != 1U &&
                                fx_z8_lut_frame_count(gate) == 0U && !photo_active) ? 1 : 0;
                l0_update_smp_telemetry(s, copy_smp, 1);
            }
        }

        uint32_t part2_lut_us = duration_us(part2_start);
        /* V71.7-r25: When 120 Hz ISP / 60 Hz VSync overlap (need_vsync == 1 && had_pend) finished
         * copy+LUT(N+1) before the next 60 Hz VSync ticked, yield cleanly BEFORE submitting XM6(N+1)
         * so XM6 runs strictly 1 frame per 60 Hz VSync without double-grading OR serializing!
         * Voluntary VSync yield time is excluded from part2_lut_us / frame_us telemetry. */
        if (rc == V71R7_L0_OK && need_vsync == 1U && had_pend) {
            uint64_t pace_ref = s->last_evf_paced_vsync;
            uint64_t cur_vseq = atomic_load_explicit(&s->metrics.evf_vsync_seq, memory_order_acquire);
            if (pace_ref != 0U && cur_vseq >= pace_ref && (cur_vseq - pace_ref) < 1U) {
                int wake = l0_fast_yield_vsync(s, &s->metrics.evf_vsync_seq,
                                               pace_ref, 1U, NULL, slice_start);
                if (wake < 0 || (wake == 0 && !preview_delay(s, &slice_start))) {
                    rc = V71R7_L0_EMPTY;
                } else if (render_should_abort(&cancel)) {
                    rc = cancel.abort_reason;
                }
            }
            evf_start_vsync = atomic_load_explicit(&s->metrics.evf_vsync_seq, memory_order_acquire);
        }

        uint64_t submit_start = l0_ticks();
        int xm6_bank_ok = l0_bank_in_single_512m_window(bank->raw_y, BANK_BYTES);
        int can_async_submit = (rc == V71R7_L0_OK) &&
                               xm6_bank_ok &&
                               !live_indep &&
                               !photo_active &&
                               (graded + 1U < turn_frames) &&
                               !render_should_abort(&cancel);
        int submitted_async = 0;
        uint32_t hdf_us = 0U;
        int xm6_hdf_used = 0;
        Xm6FusedState next_fused;
        memset(&next_fused, 0, sizeof(next_fused));

        if (can_async_submit) {
            uint64_t beg_start = l0_ticks();
            v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_REAR_HDF_GRAIN, 0U, ticket);
            layer0_prepare_xm6_fused_tok(g, stages_applied, want_lut_gen, wstate,
                                         next_cap_evidence, 0 /* live_reused */, &cancel,
                                         &next_fused, pend.xm6_tok);
            int brc = wops->begin_hdf_nv12(wops->ctx, bank_y, bank_uv,
                                           bank->raw_y, bank->raw_y + g->private_uv_offset,
                                           g->width, g->height, g->width, g->width,
                                           wstate->hdf_level, wstate->xm6_mode,
                                           pend.xm6_tok, (uint32_t)sizeof(pend.xm6_tok));
            uint32_t beg_us = duration_us(beg_start);
            v71r7_heartbeat_progress(FX_Z8_HB_REAR_STEP);
            if (brc == 0) {
                cpu_pre_us += part2_lut_us + duration_us(submit_start);
                pend.active = 1;
                pend.io_held = next_io_held;
                next_io_held = 0;
                pend.capture_evidence = next_cap_evidence;
                pend.bank = bank;
                pend.stage = direct_stage;
                pend.eff_captured_ms = direct_stage.captured_ms;
                pend.eff_captured_tick = direct_stage.captured_tick;
                pend.frame_start = frame_start;
                pend.grade_start = grade_start;
                pend.hdf_start = beg_start;
                pend.evf_start_vsync = evf_start_vsync;
                pend.cpu_pre_us = cpu_pre_us;
                pend.hdf_begin_us = beg_us;
                pend.stages_applied = stages_applied;
                pend.want_lut_gen = want_lut_gen;
                pend.lut_us = lut_us;
                pend.fused = next_fused;
                next_fused.claimed = 0U;
                pend.fused.applied =
                    ((const V71r7Xm6FusedTok *)(const void *)pend.xm6_tok)->applied_flags;
                submitted_async = 1;
            } else if (brc == -2) {
                rc = REAR_HUNG_DMA;
            } else {
                hdf_us = beg_us;
            }
        }

        if (submitted_async) {
            int arm_capture = (fx_z8_lut_frame_count(gate) != 0U) || photo_active;
            if (arm_capture) {
                if (!layer0_drain_pend_in_loop(s, r, &pend, gate, wops, has_wops, wstate,
                                               0, &graded, &last_activity_ms, &rc)) {
                    break;
                }
                if (!preview_delay(s, &slice_start)) {
                    break;
                }
            } else {
                /* V71.7-r14 RTOS safety: opportunistically hide dly_tsk(1) (for AFLENS prio 36
                 * & WTDG_C3 prio 40) inside XM6 flight as soon as slice_us >= 32 ms (~every 2
                 * frames) whenever !next_ready, with strict hard ceiling at COOP_SLICE_US (48 ms). */
                uint32_t slice_us = duration_us(slice_start);
                if (slice_us >= 32000U) {
                    uint64_t nh = atomic_load_explicit(&r->history_head, memory_order_acquire);
                    uint32_t nlag = atomic_load_explicit(&s->metrics.source_lag, memory_order_relaxed);
                    int next_ready = (nh > nlag && (nh - nlag) > r->last_tried_gen);
                    if (!next_ready || slice_us >= COOP_SLICE_US) {
                        if (!preview_delay(s, &slice_start)) {
                            break;
                        }
                    }
                }
            }
            continue;
        }

        /* Synchronous completion of bank_next (last frame of turn, fallback ARM HDF, or error). */
        if (rc == V71R7_L0_OK) {
            int try_xm6_sync = (!can_async_submit && xm6_bank_ok);
            rc = layer0_run_hdf_sync(s, &cancel, bank, bank_y, bank_uv, g, ticket,
                                     wops, has_wops, wstate, try_xm6_sync,
                                     can_async_submit /* xm6_already_attempted */,
                                     want_lut_gen, next_cap_evidence, 0 /* live_reused */,
                                     &stages_applied, &hdf_us, &xm6_hdf_used,
                                     try_xm6_sync ? &next_fused : NULL);
        }
        if (rc == V71R7_L0_OK) {
            rc = layer0_finish_and_publish_bank(s, &direct_stage, bank,
                                                direct_stage.captured_ms,
                                                direct_stage.captured_tick,
                                                grade_start, stages_applied, want_lut_gen,
                                                lut_us, hdf_us, 0 /* live_reused */, xm6_hdf_used,
                                                had_pend,
                                                next_cap_evidence,
                                                wops, has_wops, wstate, &next_fused);
        }
        layer0_fused_abort(&next_fused, g, rc);

        v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_WORKER_STEP, 0U, ticket);
        if (next_io_held) {
            fx_z8_lut_io_drop(gate);
            next_io_held = 0;
        }

        if (rc == REAR_HUNG_DMA) {
            layer0_quarantine_bank(s, bank, ticket);
            rc = V71R7_L0_BUSY;
            break;
        }
        if (rc == V71R7_L0_STALE) {
            atomic_store(&bank->state, BANK_FREE);
            rc = V71R7_L0_OK;
            last_activity_ms = now_ms();
            if (!preview_delay(s, &slice_start)) {
                break;
            }
            continue;
        }
        if (rc == V71R7_L0_TIMEOUT) {
            COUNT(s, grade_timeouts);
        }
        if (rc != V71R7_L0_OK) {
            if (rc == V71R7_L0_EMPTY) {
                r->last_tried_gen = atomic_load_explicit(&r->history_head, memory_order_acquire);
            }
            atomic_store(&bank->state, BANK_FREE);
            break;
        }

        uint32_t eff_frame_us = cpu_pre_us + part2_lut_us + duration_us(submit_start);
        evf_record_paced_frame(s, evf_start_vsync, eff_frame_us);
        timed(&s->metrics.frame_us, &s->metrics.max_frame_us, eff_frame_us);
        ++graded;
        last_activity_ms = now_ms();
        int arm_capture = (fx_z8_lut_frame_count(gate) != 0U) || photo_active;
        if (!(!arm_capture ? preview_checkpoint(s, &slice_start)
                           : preview_delay(s, &slice_start))) {
            break;
        }
    }

    /* MANDATORY EXIT DRAIN: Guarantee ZERO dangling XM6 state, bank lease, or io_gate ref
     * across ANY exit path (turn_expired, power_off, pool_suspend, still capture, route switch)! */
    if (pend.active) {
        uint32_t drc = drain_pending_xm6(s, &pend, gate, wops, has_wops, wstate, 0, &graded);
        if (drc == REAR_HUNG_DMA) {
            rc = V71R7_L0_BUSY;
        } else if (drc == V71R7_L0_EMPTY && rc == V71R7_L0_OK) {
            r->last_tried_gen = atomic_load_explicit(&r->history_head, memory_order_acquire);
            rc = drc;
        } else if (rc == V71R7_L0_OK && drc != V71R7_L0_OK && drc != V71R7_L0_STALE) {
            rc = drc;
        }
    }

    if (rc != V71R7_L0_OK && rc != V71R7_L0_EMPTY) {
        return rc;
    }
    int live = armed(s) && visible(index) && atomic_load(&s->ticket) == ticket;
    if (neon && graded && (turn_expired || graded == turn_frames) && live &&
        update_enabled(index) && atomic_load(&s->layout_ticket) == ticket && !is_still_capturing(s)) {
        if (evf_neon) {
            s->evf_slice_start = slice_start;
        }
        return REAR_STREAMING;
    }
    return (graded || live) ? V71R7_L0_OK : V71R7_L0_EMPTY;
}

/* ============================================================================
 * Public V71.7 Layer 0 Lifecycle, HangFix V69 & Power Sync Entry Points
 * ============================================================================ */

V71R7_BANK2_COLD int v71r7_layer0_init(void)
{
    v71r7_anchor_init_once();
    V71r7DramAnchor *anc = v71r7_anchor();

    Layer0Ctx *existing = layer0_ctx_get();
    if (existing) {
        return 0;
    }

    Layer0Ctx *s = (Layer0Ctx *)HEAP_ALLOC((uint32_t)sizeof(*s), 0U);
    if (!s) {
        return -1;
    }
    memset(s, 0, sizeof(*s));
    s->magic = V71R7_LAYER0_CTX_MAGIC;
    s->size = (uint32_t)sizeof(*s);

    atomic_store(&s->metrics.version, 12U);
    atomic_store(&s->metrics.bytes, (uint32_t)sizeof(Layer0Metrics));
    atomic_store(&s->metrics.hw_current, -1);
    atomic_store(&s->metrics.active_route, UINT32_MAX);
    atomic_store(&s->metrics.lcd_hw_current, -1);
    atomic_store(&s->metrics.evf_hw_current, -1);
    atomic_store(&s->metrics.display_mode, LAYER0_DEFAULT_DISPLAY_MODE);
    atomic_store(&s->metrics.copy_mode, LAYER0_DEFAULT_COPY_MODE);
    atomic_store(&s->metrics.source_lag, LAYER0_DEFAULT_SOURCE_LAG);
    atomic_store(&s->metrics.last_mismatch_row, UINT32_MAX);
    atomic_store(&s->metrics.online, 1U);

    s->power.version = 1U;
    s->power.bytes = (uint32_t)sizeof(RearPowerMetrics);

    atomic_store(&s->ticket, NO_ROUTE);
    atomic_store(&s->layout_ticket, NO_ROUTE);
    s->last_logged_route = UINT32_MAX;
    s->evf_pace_ticket = NO_ROUTE;

    /* Open FxZ8LutIoGate if not yet opened and not lifecycle-stopped. */
    FxZ8LutIoGate *gate = v71r7_io_gate();
    if (!fx_z8_lut_io_epoch(gate) &&
        !(__atomic_load_n(&gate->state, __ATOMIC_ACQUIRE) & FX_Z8_LUT_IO_STOPPED)) {
        fx_z8_lut_io_reopen(gate, 0);
    }
    atomic_store(&s->io_epoch, fx_z8_lut_io_epoch(gate));

    /* Sync initial pool_suspended flag if anchor already marked it. */
    if (__atomic_load_n(&anc->flags, __ATOMIC_ACQUIRE) & V71R7_ANCHOR_FLAG_POOL_SUSPENDED) {
        atomic_store(&s->pool_suspended, 1U);
    }

    void *expected = NULL;
    if (!__atomic_compare_exchange_n(&anc->layer0_ctx, &expected, s,
                                     0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        HEAP_FREE(s);
        return 0;
    }
    /* Strict Dormant Invariant: 0 B Class 0x24 allocated at init! */
    return 0;
}

V71R7_BANK2_COLD int v71r7_layer0_set_wysiwyg_ops(const V71r7WysiwygOps *ops)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        return -1;
    }
    uint32_t seq = atomic_load_explicit(&s->ops_seqlock, memory_order_acquire);
    for (unsigned spin = 0U; spin < 4096U; ++spin) {
        if ((seq & 1U) != 0U) {
#ifdef __aarch64__
            __asm__ volatile("yield" ::: "memory");
#endif
            seq = atomic_load_explicit(&s->ops_seqlock, memory_order_acquire);
            continue;
        }
        if (atomic_compare_exchange_weak_explicit(&s->ops_seqlock, &seq, seq + 1U,
                                                  memory_order_acq_rel, memory_order_acquire)) {
            if (ops) {
                s->wysiwyg_ops = *ops;
                s->ops_registered = 1U;
            } else {
                memset(&s->wysiwyg_ops, 0, sizeof(s->wysiwyg_ops));
                s->ops_registered = 0U;
            }
            atomic_store_explicit(&s->ops_seqlock, seq + 2U, memory_order_release);
            return 0;
        }
    }
    return -1;
}

void v71r7_layer0_notify_wysiwyg_changed(int hdf_level, int zf_intensity, uint32_t cfg_version)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (hdf_level > 0 || zf_intensity > 0) {
        anchor_flag_set(V71R7_ANCHOR_FLAG_WYSIWYG_ACTIVE);
    } else {
        anchor_flag_clear(V71R7_ANCHOR_FLAG_WYSIWYG_ACTIVE);
    }
    if (!s) {
        return;
    }
    atomic_store_explicit(&s->push_wysiwyg_hdf, hdf_level > 0 ? (uint32_t)hdf_level : 0U,
                          memory_order_release);
    atomic_store_explicit(&s->push_wysiwyg_grain, zf_intensity > 0 ? (uint32_t)zf_intensity : 0U,
                          memory_order_release);
    atomic_store_explicit(&s->push_wysiwyg_ver, cfg_version, memory_order_release);
}

void v71r7_layer0_cache_invalidate_before_swap(void)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        return;
    }
    atomic_store_explicit(&s->cache_ready_gen, 0U, memory_order_seq_cst);
    atomic_store_explicit(&s->baked_ready_gen, 0U, memory_order_seq_cst);
    atomic_store_explicit(&s->cache_invalidate_req, 1U, memory_order_seq_cst);
    /* Wait briefly for any active cache reader (Live or Layer 0) to leave before
     * LutCoreCtx->generation advances, eliminating concurrent 4 MiB memset races. */
    for (unsigned i = 0U; i < 50U; ++i) {
        if (atomic_load_explicit(&s->cache_readers, memory_order_seq_cst) == 0U) {
            break;
        }
        if (SLEEP_MS(1U) != 0) {
            break;
        }
    }
}

V71R7_BANK2_COLD void v71r7_layer0_notify_lut_changed(uint32_t generation, int active)
{
    V71r7DramAnchor *anc = v71r7_anchor();
    if (__atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == V71R7_ANCHOR_MAGIC) {
        __atomic_store_n(&anc->active_generation, generation, __ATOMIC_RELEASE);
        if (active) {
            anchor_flag_set(V71R7_ANCHOR_FLAG_LUT_ACTIVE);
        } else {
            anchor_flag_clear(V71R7_ANCHOR_FLAG_LUT_ACTIVE);
        }
    }
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        return;
    }
    uint32_t prev_gen = atomic_exchange_explicit(&s->lut_generation, generation, memory_order_acq_rel);
    atomic_store_explicit(&s->lut_active, active ? 1U : 0U, memory_order_release);
    if (!active || prev_gen != generation) {
        atomic_store_explicit(&s->cache_ready_gen, 0U, memory_order_seq_cst);
        atomic_store_explicit(&s->baked_ready_gen, 0U, memory_order_seq_cst);
    }
    if (active && prev_gen != generation) {
        atomic_store(&s->evidence.ready, 0U);
        atomic_store_explicit(&s->cache_invalidate_req, 1U, memory_order_seq_cst);
    }
}

/* HangFix V69 + V71.7-r17 Mandatory Hook: disable swaps at 0x40CD862C, wait bounded <= 500 ms
 * for active VSync bank leases & worker_step to drain, release 14.55 MiB photo_workspace.
 * Returns tri-state: 0 = drained (0 B held), 1 = still_busy (timed out), 2 = quarantined. */
__attribute__((noinline, minsize))
int v71r7_layer0_pool_suspend(void)
{
    V71r7DramAnchor *anc = v71r7_anchor();
    uint32_t prev_flag = 0U;
    if (__atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == V71R7_ANCHOR_MAGIC) {
        prev_flag = __atomic_fetch_or(&anc->flags, V71R7_ANCHOR_FLAG_POOL_SUSPENDED,
                                      __ATOMIC_ACQ_REL) & V71R7_ANCHOR_FLAG_POOL_SUSPENDED;
    }
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        if (!prev_flag) {
            v71r7_flight_record(FX_Z8_FLIGHT_POOL_SUSPEND, l0_core_id(), 0U, 0U, 0U);
        }
        return 0;
    }

    uint32_t prev_ctx = atomic_exchange_explicit(&s->pool_suspended, 1U, memory_order_acq_rel);
    atomic_store_explicit(&s->cache_ready_gen, 0U, memory_order_seq_cst);
    atomic_store_explicit(&s->baked_ready_gen, 0U, memory_order_seq_cst);
    atomic_store(&s->metrics.display_ready, 0U);
    atomic_store(&s->metrics.enabled, 0U);

    uint32_t mask_before = atomic_load(&s->metrics.active_banks_mask);
    uint32_t ws_before = atomic_load(&s->metrics.surface_bytes);
    if (!prev_ctx || ws_before != 0U) {
        v71r7_flight_record(FX_Z8_FLIGHT_POOL_SUSPEND, l0_core_id(), mask_before, ws_before, 0U);
    }

    uint64_t entered = now_ms();
    int have_busy = 0;
    uint32_t last_rc = V71R7_L0_BUSY;
    int is_quar = 0;

    for (unsigned i = 0U; ; ++i) {
        if (!have_busy) {
            have_busy = claim(&s->busy, 0U, 1U);
        }
        int drained = display_drained(s);
        if (!drained && claim(&s->display_claim, 0U, 1U)) {
            retire_stopped_display_banks_locked(s);
            atomic_store(&s->display_claim, 0U);
            drained = display_drained(s);
        }
        uint64_t now = now_ms();
        int expired = (i >= POOL_SUSPEND_DRAIN_MS || entered == UINT64_MAX ||
                       now == UINT64_MAX || now < entered ||
                       (now - entered) >= POOL_SUSPEND_DRAIN_MS);
        is_quar = (atomic_load(&s->metrics.quarantined) ||
                   photo_workspace_is_quarantined(&s->pool)) ? 1 : 0;
        if (have_busy) {
            if (!photo_workspace_is_allocated(&s->pool) && !s->view.cpu) {
                atomic_store(&s->busy, 0U);
                return 0;
            }
            if (is_quar) {
                break;
            }
            int force = (expired || i >= 100U || (now - entered) >= 100U);
            if (drained || force) {
                last_rc = retire_workspace_locked(s, 0, force);
                if (last_rc == V71R7_L0_OK) {
                    atomic_store(&s->busy, 0U);
                    return 0;
                }
                is_quar = (atomic_load(&s->metrics.quarantined) ||
                           photo_workspace_is_quarantined(&s->pool)) ? 1 : 0;
                if (is_quar) {
                    break;
                }
            }
        }
        if (expired || SLEEP_MS(1U)) {
            break;
        }
    }

    if (have_busy) {
        atomic_store(&s->busy, 0U);
    }
    v71r7_flight_record(FX_Z8_FLIGHT_POOL_SUSPEND,
                        (uint16_t)(l0_core_id() | 0x8000U),
                        (uint32_t)have_busy,
                        atomic_load(&s->metrics.surface_bytes),
                        last_rc);
    return is_quar ? 2 : 1;
}

void v71r7_layer0_pool_resume(void)
{
    V71r7DramAnchor *anc = v71r7_anchor();
    uint32_t prev_flag = 0U;
    if (__atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == V71R7_ANCHOR_MAGIC) {
        prev_flag = __atomic_fetch_and(&anc->flags, ~V71R7_ANCHOR_FLAG_POOL_SUSPENDED,
                                       __ATOMIC_ACQ_REL) & V71R7_ANCHOR_FLAG_POOL_SUSPENDED;
    }
    Layer0Ctx *s = layer0_ctx_get();
    uint32_t prev_ctx = s ? atomic_exchange_explicit(&s->pool_suspended, 0U, memory_order_acq_rel)
                          : 0U;
    if (!prev_flag && !prev_ctx) {
        return;
    }
    if (!s) {
        v71r7_flight_record(FX_Z8_FLIGHT_POOL_RESUME, l0_core_id(), 0U, 0U, 0U);
        return;
    }
    uint32_t lut_on = atomic_load_explicit(&s->lut_active, memory_order_acquire);
    uint32_t ws_on = (__atomic_load_n(&anc->flags, __ATOMIC_ACQUIRE) &
                      V71R7_ANCHOR_FLAG_WYSIWYG_ACTIVE) ? 1U : 0U;
    v71r7_flight_record(FX_Z8_FLIGHT_POOL_RESUME, l0_core_id(), lut_on, ws_on, 0U);
}

/* POWER_OFF_SYNC (10): close FxZ8LutIoGate, drain VSync banks (<= 100 ms) + Still/IO leases
 * (<= 500 ms), release 14.55 MiB photo_workspace cleanly BEFORE BSShutdown (ev=7). */
V71R7_L0_COLD_C_SEC void v71r7_layer0_power_off_sync(void)
{
    FxZ8LutIoGate *gate = v71r7_io_gate();
    fx_z8_lut_io_close(gate, 0);

    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        v71r7_flight_record(FX_Z8_FLIGHT_PREVIEW_POWER_OFF, l0_core_id(),
                            POWER_OFF_SYNC, 0U, fx_z8_lut_frame_count(gate));
        return;
    }

    atomic_store(&s->power_closing, 1U);
    atomic_store(&s->metrics.display_ready, 0U);
    atomic_store(&s->metrics.enabled, 0U);
    atomic_fetch_add(&s->power.off_calls, 1U);
    uint32_t mask = atomic_load(&s->metrics.active_banks_mask);
    atomic_store(&s->power.before_mask, mask);
    v71r7_flight_record(FX_Z8_FLIGHT_PREVIEW_POWER_OFF, l0_core_id(),
                        POWER_OFF_SYNC, mask, fx_z8_lut_frame_count(gate));

    uint64_t start = l0_ticks();
    int drained = display_drained(s);
    if (layer0_is_dormant_fast(s) && drained && !io_pending() &&
        !atomic_load(&s->metrics.hook_active)) {
        atomic_store(&s->power.elapsed_us, duration_us(start));
        atomic_store(&s->power.after_mask, 0U);
        atomic_store(&s->power.result, V71R7_L0_OK);
        return;
    }

    uint64_t entered = tick_ms(start);

    for (unsigned i = 0U; i < POWER_DRAIN_TICKS && (!drained || io_pending()); ++i) {
        uint64_t now = now_ms();
        if (entered == UINT64_MAX || now == UINT64_MAX || now < entered ||
            (now - entered) >= POWER_DRAIN_MS ||
            (!io_pending() && (!any_update_enabled() || atomic_load(&s->metrics.quarantined))) ||
            SLEEP_MS(1U)) {
            break;
        }
        drained = display_drained(s);
    }

    if (__atomic_load_n(&gate->state, __ATOMIC_ACQUIRE) & FX_Z8_LUT_IO_FRAME) {
        atomic_store(&s->power.result, V71R7_L0_BUSY);
        uint64_t grace = l0_ticks();
        for (unsigned i = 0U; i < POWER_FRAME_DRAIN_MS &&
             (__atomic_load_n(&gate->state, __ATOMIC_ACQUIRE) & FX_Z8_LUT_IO_FRAME); ++i) {
            if (duration_us(grace) >= 1000U * POWER_FRAME_DRAIN_MS || SLEEP_MS(1U)) {
                break;
            }
        }
        drained = display_drained(s);
    }

    /* Release photo_workspace cleanly once hardware banks & worker_step are idle. */
    int have_busy = claim(&s->busy, 0U, 1U);
    for (unsigned i = 0U; !have_busy && i < 150U; ++i) {
        if (SLEEP_MS(1U)) {
            break;
        }
        have_busy = claim(&s->busy, 0U, 1U);
    }
    if (have_busy) {
        if (photo_workspace_is_allocated(&s->pool) || s->view.cpu) {
            (void)retire_workspace_locked(s, 0, 0);
        }
        atomic_store(&s->busy, 0U);
    }
    /* V71.7-r18: Never stomp CPU2 photo_worker's FX_Z8_HB_WORKER heartbeat from CPU0! */
    v71r7_heartbeat_idle(FX_Z8_HB_REAR_STEP);

    drained = display_drained(s);
    atomic_store(&s->power.elapsed_us, duration_us(start));
    atomic_store(&s->power.after_mask, atomic_load(&s->metrics.active_banks_mask));
    atomic_store(&s->power.result,
                 (drained && !io_pending() && !photo_workspace_is_allocated(&s->pool))
                     ? V71R7_L0_OK
                     : V71R7_L0_BUSY);
}

/* POWER_CANCEL_SYNC (11): reopen FxZ8LutIoGate unless lifecycle STOPPED bit is set. */
V71R7_BANK2_COLD void v71r7_layer0_power_cancel_sync(void)
{
    FxZ8LutIoGate *gate = v71r7_io_gate();
    fx_z8_lut_io_reopen(gate, 1);
    uint32_t new_epoch = fx_z8_lut_io_epoch(gate);

    Layer0Ctx *s = layer0_ctx_get();
    if (s) {
        atomic_fetch_add(&s->power.cancel_calls, 1U);
        if (new_epoch != 0U && !atomic_load(&s->stop_lifecycle)) {
            atomic_store(&s->io_epoch, new_epoch);
            atomic_store(&s->power_closing, 0U);
        }
        v71r7_flight_record(FX_Z8_FLIGHT_POWER_CANCEL, l0_core_id(),
                            POWER_CANCEL_SYNC, new_epoch, atomic_load(&s->power_closing));
    } else {
        v71r7_flight_record(FX_Z8_FLIGHT_POWER_CANCEL, l0_core_id(),
                            POWER_CANCEL_SYNC, new_epoch, 1U);
    }
}

extern void     live_runtime_power_off_sync(void);
extern uint32_t filmsim_runtime_pool_suspend(void);

/* Hooks #5 & #6: 0x40D67328 (POWER_CANCEL_SYNC=11) & 0x40D67340 (POWER_OFF_SYNC=10). */
void v71r7_power_sync_hook_c(uint32_t command, uint64_t payload)
{
    if (command == POWER_OFF_SYNC) {
        live_runtime_power_off_sync();
        (void)filmsim_runtime_pool_suspend();
        v71r7_layer0_power_off_sync();
    }
    l0_stock_power_sync(command, payload);
    if (command == POWER_CANCEL_SYNC) {
        v71r7_layer0_power_cancel_sync();
    }
}

V71R7_BANK2_COLD void v71r7_layer0_lifecycle_stop(void)
{
    fx_z8_lut_io_close(v71r7_io_gate(), 1); /* Sets FX_Z8_LUT_IO_STOPPED bit 31 permanently */
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        return;
    }
    atomic_store(&s->stop_lifecycle, 1U);
    atomic_store(&s->metrics.online, 0U);
    atomic_store(&s->metrics.enabled, 0U);
    atomic_store(&s->metrics.display_ready, 0U);
    if (claim(&s->busy, 0U, 1U)) {
        (void)retire_workspace_locked(s, 1, 0);
        atomic_store(&s->busy, 0U);
    }
}

uint32_t v71r7_layer0_worker_step(void)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        return V71R7_L0_STATE;
    }
    if (!claim(&s->busy, 0U, 1U)) {
        return V71R7_L0_BUSY;
    }

    uint32_t result = V71R7_L0_EMPTY;
    if (!atomic_load(&s->metrics.online) || atomic_load(&s->stop_lifecycle)) {
        if (photo_workspace_is_allocated(&s->pool) || s->view.cpu) {
            result = retire_workspace_locked(s, 1, 0);
        } else {
            result = V71R7_L0_STATE;
        }
        goto done;
    }

    if (anchor_pool_suspended(s) || atomic_load(&s->power_closing) ||
        fx_z8_lut_io_epoch(v71r7_io_gate()) == 0U) {
        atomic_store(&s->metrics.display_ready, 0U);
        atomic_store(&s->metrics.enabled, 0U);
        if (photo_workspace_is_allocated(&s->pool) || s->view.cpu) {
            result = retire_workspace_locked(s, 0, 0);
        } else {
            result = V71R7_L0_EMPTY;
        }
        goto done;
    }

    /* P0 Crash Fix #2: During 45MP still capture, immediately bypass Layer 0 and
     * retire photo_workspace when banks drain so stock PhotoDevelop (0x40eac56c)
     * gets 21.84 MiB (2u) of Class 0x24 Selector 0 headroom back! */
    if (is_still_capturing(s)) {
        COUNT(s, jpeg_pauses);
        atomic_store(&s->metrics.display_ready, 0U);
        atomic_store(&s->metrics.enabled, 0U);
        if (photo_workspace_is_allocated(&s->pool) || s->view.cpu) {
            result = retire_workspace_locked(s, 0, 0);
            if (result == V71R7_L0_OK) {
                result = V71R7_L0_EMPTY;
            }
        } else {
            result = V71R7_L0_EMPTY;
        }
        goto done;
    }

    uint32_t lut_gen = 0U;
    int lut_on = query_lut_active(s, &lut_gen);
    V71r7WysiwygOps wops;
    int has_wops = snapshot_wysiwyg_ops(s, &wops);
    V71r7WysiwygState wstate;
    int wysiwyg_on = query_wysiwyg_state(s, &wops, has_wops, &wstate);

    if (wysiwyg_on) {
        anchor_flag_set(V71R7_ANCHOR_FLAG_WYSIWYG_ACTIVE);
    } else {
        anchor_flag_clear(V71R7_ANCHOR_FLAG_WYSIWYG_ACTIVE);
    }

    /* Strict Dormant Bypass: when LUT=Off & HDF=Off & Grain=Off, hold 0 B Class 0x24! */
    if (!lut_on && !wysiwyg_on) {
        atomic_store(&s->metrics.enabled, 0U);
        atomic_store(&s->metrics.display_ready, 0U);
        if (photo_workspace_is_allocated(&s->pool) || s->view.cpu) {
            result = retire_workspace_locked(s, 0, 0);
        } else {
            result = V71R7_L0_EMPTY;
        }
        goto done;
    }

    v71r7_heartbeat_enter(FX_Z8_HB_REAR_STEP, FX_Z8_STAGE_WORKER_STEP, 0U, atomic_load(&s->ticket));
    result = make_frame(s, lut_on, &wops, has_wops, &wstate);
    v71r7_heartbeat_idle(FX_Z8_HB_REAR_STEP);

done:
    atomic_store(&s->metrics.last_result,
                 (result == REAR_STREAMING) ? (int32_t)V71R7_L0_OK : (int32_t)result);
    if (result != V71R7_L0_OK && result != REAR_STREAMING && result != V71R7_L0_BUSY &&
        result != V71R7_L0_EMPTY && result != V71R7_L0_STALE) {
        COUNT(s, errors);
    }
    atomic_store(&s->busy, 0U);
    return result;
}

void v71r7_layer0_get_metrics(FxZ8RearFlightMetrics *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    const Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        out->active_route = UINT32_MAX;
        return;
    }
    out->active_route = atomic_load_explicit(&s->metrics.active_route, memory_order_relaxed);
    out->grade_us = atomic_load_explicit(&s->metrics.grade_us, memory_order_relaxed);
    out->worker_cores = atomic_load_explicit(&s->metrics.worker_cores, memory_order_relaxed);
    out->neon_active = atomic_load_explicit(&s->metrics.neon_active, memory_order_relaxed);
    out->capture_aborts = atomic_load_explicit(&s->metrics.capture_aborts, memory_order_relaxed);
    out->timeouts = atomic_load_explicit(&s->metrics.grade_timeouts, memory_order_relaxed);
}

void v71r7_layer0_gui_poll(void)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        return;
    }
    if ((observe_route(s) & ROUTE_MASK) == NO_ROUTE) {
        evf_reset_pacing(s, NO_ROUTE);
        __atomic_store_n(&s->evf_fast_streak, 0U, __ATOMIC_RELAXED);
        atomic_store(&s->layout_ticket, NO_ROUTE);
        atomic_store(&s->metrics.mode_ok, 0U);
        atomic_store(&s->metrics.active_route, UINT32_MAX);
    }
}

uint32_t v71r7_layer0_is_presented(void)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        return 0U;
    }
    uint32_t ticket = observe_route(s);
    unsigned index = ticket & ROUTE_MASK;
    if (index >= NO_ROUTE || !armed(s) || atomic_load(&s->layout_ticket) != ticket) {
        return 0U;
    }
    int32_t current = atomic_load(hw_current(s, index));
    return (current >= 0 && atomic_load(&s->bank[current].ticket) == ticket &&
            atomic_load(&s->metrics.last_presented_generation) != 0U) ? 1U : 0U;
}

uint32_t v71r7_layer0_set_display_mode(uint32_t mode)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s || mode > 1U) {
        return V71R7_L0_ARGUMENT;
    }
    if (mode && atomic_load(&s->metrics.quarantined)) {
        return V71R7_L0_STATE;
    }
    atomic_store(&s->metrics.display_mode, mode);
    return V71R7_L0_OK;
}

static __attribute__((noinline)) uint32_t layer0_set_mode_field(uint32_t value, int is_lag)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s || value > 2U) {
        return V71R7_L0_ARGUMENT;
    }
    if (!claim(&s->busy, 0U, 1U)) {
        return V71R7_L0_BUSY;
    }
    _Atomic uint32_t *field = is_lag ? &s->metrics.source_lag : &s->metrics.copy_mode;
    if (atomic_exchange(field, value) != value) {
        atomic_store(&s->evidence.ready, 0U);
    }
    atomic_store(&s->busy, 0U);
    return V71R7_L0_OK;
}

uint32_t v71r7_layer0_set_copy_mode(uint32_t mode)
{
    return layer0_set_mode_field(mode, 0);
}

uint32_t v71r7_layer0_set_source_lag(uint32_t lag)
{
    return layer0_set_mode_field(lag, 1);
}

int v71r7_layer0_workspace_allocated(void)
{
    const Layer0Ctx *s = layer0_ctx_get();
    return s ? photo_workspace_is_allocated(&s->pool) : 0;
}

static __attribute__((noinline)) uint32_t *layer0_table_acquire(uint32_t *gen_out, int baked)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s || !gen_out || anchor_pool_suspended(s) ||
        atomic_load_explicit(&s->power_closing, memory_order_acquire) ||
        atomic_load_explicit(&s->stop_lifecycle, memory_order_acquire) ||
        atomic_load_explicit(&s->cache_invalidate_req, memory_order_acquire)) {
        return NULL;
    }
    uint32_t active_gen = 0U;
    if (!v71r7_lut_is_active(&active_gen, NULL) || active_gen == 0U) {
        return NULL;
    }
    _Atomic uint32_t *ready_gen = baked ? &s->baked_ready_gen : &s->cache_ready_gen;
    if (atomic_load_explicit(ready_gen, memory_order_acquire) != active_gen) {
        return NULL;
    }
    PhotoWorkspaceView v;
    if (photo_workspace_pin(&s->pool, &v) != PHOTO_WS_OK) {
        return NULL;
    }
    atomic_fetch_add_explicit(&s->cache_readers, 1U, memory_order_seq_cst);
    if (anchor_pool_suspended(s) ||
        atomic_load_explicit(&s->power_closing, memory_order_seq_cst) ||
        atomic_load_explicit(&s->stop_lifecycle, memory_order_seq_cst) ||
        atomic_load_explicit(&s->cache_invalidate_req, memory_order_seq_cst) ||
        atomic_load_explicit(ready_gen, memory_order_seq_cst) != active_gen) {
        l0_atomic_dec_u32(&s->cache_readers);
        (void)photo_workspace_unpin(&s->pool);
        return NULL;
    }
    *gen_out = active_gen;
    return (uint32_t *)(void *)(v.cpu + (baked ? BAKED_LUT_OFFSET : CACHE_OFFSET));
}

uint32_t *v71r7_layer0_cache_acquire(uint32_t *gen_out)
{
    return layer0_table_acquire(gen_out, 0);
}

uint32_t *v71r7_layer0_baked_acquire(uint32_t *gen_out)
{
    return layer0_table_acquire(gen_out, 1);
}

void v71r7_layer0_cache_release(void)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s) {
        return;
    }
    l0_atomic_dec_u32(&s->cache_readers);
    (void)photo_workspace_unpin(&s->pool);
}

uint32_t v71r7_layer0_last_stages_applied(void)
{
    const Layer0Ctx *s = layer0_ctx_get();
    return s ? atomic_load_explicit(&s->last_stages_applied, memory_order_acquire) : 0U;
}

const Layer0Metrics *v71r7_layer0_metrics_ptr(void)
{
    const Layer0Ctx *s = layer0_ctx_get();
    return s ? &s->metrics : NULL;
}

const RearPowerMetrics *v71r7_layer0_power_metrics_ptr(void)
{
    const Layer0Ctx *s = layer0_ctx_get();
    return s ? &s->power : NULL;
}

const Layer0Evidence *v71r7_layer0_evidence_ptr(void)
{
    const Layer0Ctx *s = layer0_ctx_get();
    return s ? &s->evidence : NULL;
}

void v71r7_layer0_lock_stats(uint32_t *waits_out, uint32_t *wait_ok_out)
{
    const Layer0Ctx *s = layer0_ctx_get();
    if (waits_out) {
        *waits_out = s ? atomic_load_explicit(&s->pool_lock_waits, memory_order_relaxed) : 0U;
    }
    if (wait_ok_out) {
        *wait_ok_out = s ? atomic_load_explicit(&s->pool_lock_wait_ok, memory_order_relaxed) : 0U;
    }
}

#ifdef V71R7_HOST_TEST
/* Host test direct wrappers (on AArch64 EL1, lut_hooks.S defines these entry points). */
uint32_t v71r7_layer0_enqueue_hook(uint32_t route, const void *pkt, const void *rect,
                                   const void *stamp, void *cb)
{
    return v71r7_layer0_enqueue_hook_c(route, pkt, rect, stamp, cb);
}

uint32_t v71r7_layer0_display_hook(uint32_t device, void *layer_desc)
{
    return v71r7_layer0_display_hook_c(device, layer_desc);
}

void v71r7_layer0_vsync_hook(uint32_t route)
{
    v71r7_layer0_vsync_hook_c(route);
}

void v71r7_power_sync_hook(uint32_t command, uint64_t payload)
{
    v71r7_power_sync_hook_c(command, payload);
}

int v71r7_host_test_spot_matches(uintptr_t raw, const uint8_t *stage, unsigned first,
                                 unsigned count, unsigned rows, unsigned width,
                                 uint32_t seed, unsigned *bad_row)
{
    return spot_matches_row_range(raw, stage, first, count, rows, width, seed, bad_row);
}

void v71r7_host_test_get_r11_state(uint8_t *pace_30, uint32_t *ema_us,
                                   uint32_t *pace_skips, uint32_t *pace_switches,
                                   uint32_t *tear_drops, uint32_t *recycled_skips,
                                   uint32_t *cache_ready_gen, uint32_t *cache_lut_gen)
{
    const Layer0Ctx *s = layer0_ctx_get();
    if (pace_30) *pace_30 = s ? s->evf_pace_30 : 0U;
    if (ema_us) *ema_us = s ? s->evf_ema_frame_us : 0U;
    if (pace_skips) *pace_skips = s ? s->evf_pace_skips : 0U;
    if (pace_switches) *pace_switches = s ? s->evf_pace_switches : 0U;
    if (tear_drops) *tear_drops = s ? s->lag0_tear_drops : 0U;
    if (recycled_skips) *recycled_skips = s ? s->lag0_recycled_skips : 0U;
    if (cache_ready_gen) *cache_ready_gen = s ? atomic_load(&s->cache_ready_gen) : 0U;
    if (cache_lut_gen) *cache_lut_gen = s ? s->cache_lut_gen : 0U;
}

void v71r7_host_test_get_r12_state(uint32_t *probe_backoff_ms, uint32_t *probe_fails,
                                   uint8_t *probe_warmed, uint8_t *slow_streak)
{
    const Layer0Ctx *s = layer0_ctx_get();
    if (probe_backoff_ms) *probe_backoff_ms = s ? s->evf_probe_backoff_ms : 0U;
    if (probe_fails) *probe_fails = s ? s->evf_probe_fails : 0U;
    if (probe_warmed) *probe_warmed = s ? s->evf_probe_warmed : 0U;
    if (slow_streak) *slow_streak = s ? s->evf_slow_streak : 0U;
}

void v71r7_host_test_get_r13_banks(uint32_t states_out[5], uint64_t gens_out[5],
                                   uint64_t *evf_pres_gen_out)
{
    const Layer0Ctx *s = layer0_ctx_get();
    for (unsigned i = 0U; i < BANKS; ++i) {
        if (states_out) states_out[i] = s ? atomic_load(&s->bank[i].state) : 0U;
        if (gens_out) gens_out[i] = s ? atomic_load(&s->bank[i].generation) : 0U;
    }
    if (evf_pres_gen_out) {
        *evf_pres_gen_out = s ? s->route[EVF].presented_generation : 0U;
    }
}

void v71r7_host_test_set_r13_zombie_bank(unsigned bidx, uint64_t gen)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (!s || bidx >= BANKS) {
        return;
    }
    uint32_t ticket = atomic_load(&s->ticket);
    atomic_store(&s->bank[bidx].ticket, ticket);
    atomic_store(&s->bank[bidx].generation, gen);
    s->bank[bidx].captured_ms = now_ms();
    s->bank[bidx].captured_tick = l0_ticks();
    atomic_store(&s->bank[bidx].state, BANK_READY);
}

void v71r7_host_test_set_display_claim(uint32_t val)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (s) {
        atomic_store(&s->display_claim, val);
    }
}

void v71r7_host_test_set_busy(uint32_t val)
{
    Layer0Ctx *s = layer0_ctx_get();
    if (s) {
        atomic_store(&s->busy, val);
    }
}

uint32_t v71r7_host_test_get_display_claim(void)
{
    const Layer0Ctx *s = layer0_ctx_get();
    return s ? atomic_load(&s->display_claim) : 0U;
}

void v71r7_host_test_get_r15_state(uint8_t *live_indep_out, uint16_t *indep_skips_out,
                                   size_t *ctx_size_out)
{
    const Layer0Ctx *s = layer0_ctx_get();
    if (live_indep_out) {
        *live_indep_out = s ? __atomic_load_n(&s->evf_live_indep, __ATOMIC_RELAXED) : 0U;
    }
    if (indep_skips_out) {
        *indep_skips_out = s ? __atomic_load_n(&s->evf_indep_skips, __ATOMIC_RELAXED) : 0U;
    }
    if (ctx_size_out) {
        *ctx_size_out = sizeof(Layer0Ctx);
    }
}

void v71r7_host_test_get_r24_state(uint8_t *src_120hz_out, uint8_t *vsync_120hz_out)
{
    const Layer0Ctx *s = layer0_ctx_get();
    if (src_120hz_out) {
        *src_120hz_out = (s && evf_src_is_120hz(s)) ? 1U : 0U;
    }
    if (vsync_120hz_out) {
        *vsync_120hz_out = (s && evf_is_120hz(s)) ? 1U : 0U;
    }
}

void v71r7_host_test_get_lcd_120_state(uint8_t *lcd_src_120hz_out, uint8_t *lcd_120_on_60_out)
{
    const Layer0Ctx *s = layer0_ctx_get();
    if (lcd_src_120hz_out) {
        *lcd_src_120hz_out = (s && lcd_src_is_120hz(s)) ? 1U : 0U;
    }
    if (lcd_120_on_60_out) {
        *lcd_120_on_60_out = (s && lcd_120_on_60(s)) ? 1U : 0U;
    }
}
#endif
