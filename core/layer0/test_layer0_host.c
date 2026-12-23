/* SPDX-License-Identifier: GPL-3.0-only */
/* V71.7 Display Layer 0 WYSIWYG Preview, photo_workspace 512MiB Spacer,
 * HangFix V69 pool_suspend/resume, and POWER_OFF_SYNC/POWER_CANCEL_SYNC
 * Mac Host ASan+UBSan Verification Suite.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "v71r7_lut_abi.h"
#include "photo_workspace.h"
#include "layer0_provider.h"

/* Simulated 16 KiB DRAM Anchor + Flight Recorder region (0xA11640000..0xA11644000). */
uint8_t v71r7_host_dram_region[0x4000];

/* ============================================================================
 * Mock Infrastructure (Class 0x24, Display HW, Pool 0, Flight, LUT, WYSIWYG)
 * ============================================================================ */

#define MOCK_MAX_WS_ALLOCS 16
#define MOCK_FLIGHT_CAP    64

typedef struct {
    int       used;
    int       malformed;
    uint32_t  bytes;
    uint32_t  capacity;
    uint8_t  *backing;        /* Aligned backing buffer */
    uintptr_t base;           /* Simulated raw base (= backing + 0) */
    uint64_t  sim_dma_base;   /* Simulated Z8 DMA address in 0x840000000..0x8C0000000 */
    uintptr_t handle;         /* Unique non-zero token */
} MockWsAlloc;

typedef struct {
    uint16_t event;
    uint16_t core_flags;
    uint32_t a, b, c;
} MockFlightEntry;

typedef struct {
    /* Clock (24 MHz like Z8 C3.11) */
    uint64_t tick;
    uint64_t freq;

    /* Heap tracking */
    uint32_t heap_allocs;
    uint32_t heap_frees;

    /* Class 0x24 allocator mock */
    int          pool_valid;
    uint32_t     ws_config_mutex_depth;
    uint32_t     ws_config_lock_calls;
    int          ws_fail_config_lock;
    int          ws_invalidate_pool_on_lock;
    MockWsAlloc  ws[MOCK_MAX_WS_ALLOCS];
    uint32_t     ws_alloc_calls;
    uint32_t     ws_free_calls;
    uint32_t     ws_live_count;
    uint64_t     ws_live_bytes;
    int          ws_force_next_straddle;
    int          ws_force_next_malformed;
    uint32_t     ws_max_dcache_chunk;
    uint32_t     ws_clean_calls;
    uint32_t     ws_bank_clean_calls;
    uint32_t     ws_inv_calls;

    /* Single-pass Live->LCD reuse mock + SMP helper telemetry mock */
    int          live_reuse_enable;
    uint32_t     live_reuse_stages;
    uint32_t     live_reuse_seq;
    uint64_t     live_reuse_age_us;
    uint8_t      live_reuse_fill_y;
    uint8_t      live_reuse_fill_uv;
    uint32_t     live_reuse_calls;
    uint32_t     smp_online_helpers;
    uint32_t     smp_sentinels[3];

    /* Display & UI HW registers */
    uint32_t panel_bank;          /* 0=LCD, 1=EVF */
    uint64_t current_view;
    uint64_t shooting_view;
    uint32_t gui_lv_canvas;
    uint64_t gui_lv_bounds;
    uint32_t view_id;
    uint32_t view_state;
    uint32_t prop_mode_selector;  /* 0=Photo */

    uint32_t disp_status;         /* 3=running */
    uint32_t disp_state;          /* 3=running */
    uint32_t disp_layer0_enabled; /* 1=on */
    uint8_t  disp_shadow_flag;
    uint8_t  disp_update_enabled; /* 1=on */
    uint8_t  disp_crop_origin[16];
    uint64_t disp_cache_desc_y;
    uint64_t disp_cache_desc_uv;
    uint64_t disp_programmed;

    /* Pool 0 timed lock / source ownership & DS 0x2126 GUI release mode */
    int      pool_busy;
    int      pool_busy_only_on_poll;
    int      pool_owned;
    uint32_t pool_lock_depth;
    uint32_t pool_last_tmout_ms;
    uint32_t gui_release_mode; /* DS 0x2126: 0=S, 1=CL, 2=CH, 3=C30, 4=C120, 5=C60, 6=C15 */

    /* Stock hook invocation telemetry */
    uint32_t stock_enqueue_calls;
    uint32_t stock_display_calls;
    uint64_t stock_display_seen_y;
    uint64_t stock_display_seen_uv;
    uint32_t stock_display_rc;
    uint32_t stock_vsync_calls;
    uint32_t stock_power_sync_calls;
    uint32_t stock_power_last_cmd;
    uint64_t stock_power_last_payload;
    int      stock_power_saw_gate_closed;
    uint32_t stock_power_saw_active_banks;
    int      stock_power_saw_ws_allocated;

    /* Sleep hook for simulating concurrent VSync / I/O drain during suspend & power_off */
    void (*on_sleep)(uint32_t ms, uint32_t sleep_idx);
    int  (*custom_sleep)(uint32_t ms, uint32_t sleep_idx);
    void (*on_cpu_relax)(uint32_t relax_idx);
    uint32_t sleep_calls;
    uint32_t yield_calls;
    uint32_t sleep_ms1_calls;
    uint32_t cpu_relax_calls;
    int      sleep_return_err;

    /* V71.7-r9 3-Core SMP copy mock */
    uint32_t copy_smp_calls;
    uint32_t copy_smp_last_width;
    uint32_t copy_smp_last_rows;
    int      copy_smp_last_do_dc_ivac;
    int      copy_smp_last_use_smp;
    uint32_t copy_smp_cost_us;
    void    (*on_copy_smp)(uint32_t rows);

    /* Active LUT mock (v71r7_lut_core) */
    int      lut_active;
    uint32_t lut_gen;
    int      neon_allowed;
    uint32_t lut_apply_calls;
    int      lut_last_use_smp;
    uint32_t lut_row_calls;
    uint32_t lut_first_rows[32];
    uint32_t lut_end_rows[32];
    uint32_t lut_cost_us;
    void    (*on_lut_done)(uint32_t first_row, uint32_t end_row);
    uint32_t stage_order_log[16];
    uint32_t stage_order_len;

    /* V71.7-r11 chunked 4 MiB direct LUT builder mock */
    uint32_t build_4mib_calls;
    uint64_t build_4mib_cr_mask;
    uint32_t build_4mib_last_gen;
    int      build_4mib_last_use_smp;
    int      build_4mib_force_rc; /* 0=normal(1), -2=hung, -99=gen-mismatch(0) */
    void    (*on_build_4mib_chunk)(uint32_t first_cr, uint32_t end_cr);

    /* V71.7-r11 exact call-order trace log (1=copy, 2=finish_hdf, 3=grain, 4=begin_hdf) */
    uint32_t order_log[64];
    uint32_t order_len;

    /* V71.7-r8 Demand-driven Layer0->Live push & independent Live pacing mocks */
    int      live_independent_active;
    int      xm6_still_in_flight;
    int      photo_active;
    int      live_push_enable;
    uint8_t *live_push_dst_y;
    uint8_t *live_push_dst_uv;
    uint32_t live_push_begin_calls;
    uint32_t live_push_commit_ok;
    uint32_t live_push_commit_abort;
    uint32_t live_push_commit_quarantine;
    uint32_t live_push_copy_calls;
    int32_t  live_push_in_flight;
    uint32_t live_push_last_lut_gen;
    uint8_t  live_push_last_hdf_level;

    /* Mid-copy corruption & row-432 pool_unlock boundary test hooks */
    uint8_t *corrupt_after_copy_ptr;
    uint32_t pool_unlock_calls;
    void   (*on_pool_unlock)(uint32_t unlock_idx);

    /* V71.7-r17 Power-off sync orchestration & heartbeat idle telemetry */
    uint32_t hb_idle_mask;
    uint32_t live_power_off_calls;
    uint32_t fs_pool_suspend_calls;
    uint32_t fs_pool_suspend_rc;
    uint32_t power_order_log[8];
    uint32_t power_order_len;

    /* Flight recorder log */
    MockFlightEntry flight[MOCK_FLIGHT_CAP];
    uint32_t        flight_count;
} MockEnv;

static MockEnv g_env;

/* Helper: aligned allocation for buffers */
static uint8_t *alloc_aligned_512(size_t bytes)
{
    void *p = NULL;
    int rc = posix_memalign(&p, 512, bytes);
    assert(rc == 0 && p != NULL);
    memset(p, 0, bytes);
    return (uint8_t *)p;
}

static void env_set_route_lcd(void)
{
    g_env.panel_bank = 0U;
    g_env.gui_lv_canvas = 1024U | (682U << 16);
    g_env.gui_lv_bounds = ((uint64_t)1024U << 32) | ((uint64_t)682U << 48);
}

static void env_set_route_evf(void)
{
    g_env.panel_bank = 1U;
    g_env.gui_lv_canvas = 1280U | (960U << 16);
    g_env.gui_lv_bounds = ((uint64_t)54U << 16) | ((uint64_t)1280U << 32) |
                          ((uint64_t)(54U + 852U) << 48);
}

static void env_advance_ms(uint64_t ms)
{
    g_env.tick += ms * (g_env.freq / 1000U);
}

static void env_advance_us(uint64_t us)
{
    g_env.tick += (us * (g_env.freq / 1000000U));
}

static void env_reset(void)
{
    for (int i = 0; i < MOCK_MAX_WS_ALLOCS; ++i) {
        if (g_env.ws[i].used && g_env.ws[i].backing) {
            free(g_env.ws[i].backing);
        }
    }
    /* Free any heap Layer0Ctx from previous test if still anchored */
    V71r7DramAnchor *anc = v71r7_anchor();
    if (anc->magic == V71R7_ANCHOR_MAGIC && anc->layer0_ctx) {
        free(anc->layer0_ctx);
        anc->layer0_ctx = NULL;
    }
    memset(v71r7_host_dram_region, 0, sizeof(v71r7_host_dram_region));
    memset(&g_env, 0, sizeof(g_env));

    g_env.freq = 24000000ULL;
    g_env.tick = 1000ULL * 24000ULL; /* Start at 1000 ms */
    g_env.pool_valid = 1;
    g_env.shooting_view = 0xA0282DAB8ULL;
    g_env.current_view = g_env.shooting_view;
    g_env.view_id = 3U;
    g_env.view_state = 1U;
    g_env.prop_mode_selector = 0U;
    g_env.disp_status = 3U;
    g_env.disp_state = 3U;
    g_env.disp_layer0_enabled = 1U;
    g_env.disp_update_enabled = 1U;
    g_env.pool_owned = 1;
    g_env.stock_display_rc = 1U;
    g_env.neon_allowed = 1;
    env_set_route_lcd();
}

static uint32_t flight_count_event(uint16_t ev)
{
    uint32_t n = 0U;
    for (uint32_t i = 0U; i < g_env.flight_count && i < MOCK_FLIGHT_CAP; ++i) {
        if (g_env.flight[i].event == ev) {
            ++n;
        }
    }
    return n;
}

static int flight_has_event(uint16_t ev)
{
    return flight_count_event(ev) != 0U;
}

/* ============================================================================
 * Mock Implementations of lut_core ABI + Host Hooks
 * ============================================================================ */

void v71r7_flight_record(uint16_t event, uint16_t core_flags, uint32_t a, uint32_t b, uint32_t c)
{
    if (g_env.flight_count < MOCK_FLIGHT_CAP) {
        g_env.flight[g_env.flight_count++] = (MockFlightEntry){event, core_flags, a, b, c};
    }
    if (event == FX_Z8_FLIGHT_PREVIEW_POWER_OFF && g_env.power_order_len < 8U) {
        g_env.power_order_log[g_env.power_order_len++] = 3U;
    }
}
void v71r7_heartbeat_enter(unsigned slot, unsigned stage, uint32_t cap_num, uint32_t aux)
{
    (void)slot; (void)stage; (void)cap_num; (void)aux;
}
void v71r7_heartbeat_progress(unsigned slot) { (void)slot; }
void v71r7_heartbeat_idle(unsigned slot)
{
    if (slot < 32U) {
        g_env.hb_idle_mask |= (1U << slot);
    }
}

void live_runtime_power_off_sync(void)
{
    ++g_env.live_power_off_calls;
    if (g_env.power_order_len < 8U) {
        g_env.power_order_log[g_env.power_order_len++] = 1U;
    }
}

uint32_t filmsim_runtime_pool_suspend(void)
{
    ++g_env.fs_pool_suspend_calls;
    if (g_env.power_order_len < 8U) {
        g_env.power_order_log[g_env.power_order_len++] = 2U;
    }
    return g_env.fs_pool_suspend_rc;
}

int v71r7_neon_sentinel_is_allowed(void) { return g_env.neon_allowed; }

int v71r7_lut_is_active(uint32_t *gen_out, int *is_1d_separable_out)
{
    if (gen_out) *gen_out = g_env.lut_active ? g_env.lut_gen : 0U;
    if (is_1d_separable_out) *is_1d_separable_out = 0;
    return g_env.lut_active;
}

/* Mock Stage 0 (.cube 3D LUT) row-range entry point (V71.7-r8 ABI):
 * non-commutative transform Y = clamp((Y + 10) * 2), UV ^= 0x11 on [first_row, end_row). */
int v71r7_lut_apply_nv12_rows(uint8_t *y, uint8_t *uv, uint32_t width, uint32_t height,
                              uint32_t y_stride, uint32_t uv_stride,
                              uint32_t *cache_4mib, uint32_t *cache_gen_inout,
                              uint32_t first_row, uint32_t end_row,
                              int use_smp)
{
    assert(y != NULL && uv != NULL);
    assert(cache_4mib != NULL && cache_gen_inout != NULL);
    assert((first_row & 1U) == 0U && (end_row & 1U) == 0U && first_row <= end_row && end_row <= height);
    if (!g_env.lut_active) {
        return 0;
    }
    *cache_gen_inout = g_env.lut_gen;
    cache_4mib[0] = g_env.lut_gen;
    if (first_row == 0U) {
        ++g_env.lut_apply_calls;
    }
    if (g_env.lut_row_calls < 32U) {
        g_env.lut_first_rows[g_env.lut_row_calls] = first_row;
        g_env.lut_end_rows[g_env.lut_row_calls] = end_row;
    }
    ++g_env.lut_row_calls;
    g_env.lut_last_use_smp = use_smp;
    if (first_row == 0U && g_env.stage_order_len < 16U) {
        g_env.stage_order_log[g_env.stage_order_len++] = V71R7_L0_STAGE_LUT;
    }

    for (uint32_t r = first_row; r < end_row; ++r) {
        uint8_t *row = y + (size_t)r * y_stride;
        for (uint32_t c = 0U; c < width; ++c) {
            uint32_t v = ((uint32_t)row[c] + 10U) * 2U;
            row[c] = (uint8_t)(v > 255U ? 255U : v);
        }
    }
    for (uint32_t r = first_row / 2U; r < end_row / 2U; ++r) {
        uint8_t *row = uv + (size_t)r * uv_stride;
        for (uint32_t c = 0U; c < width; ++c) {
            row[c] ^= 0x11U;
        }
    }
    if (g_env.lut_cost_us > 0U && height > 0U) {
        uint64_t slice_us = ((uint64_t)g_env.lut_cost_us * (end_row - first_row)) / height;
        env_advance_us(slice_us);
    }
    if (g_env.on_lut_done) {
        g_env.on_lut_done(first_row, end_row);
    }
    return 1;
}

int v71r7_lut_apply_nv12(uint8_t *y, uint8_t *uv, uint32_t width, uint32_t height,
                         uint32_t y_stride, uint32_t uv_stride,
                         uint32_t *cache_words_4mib, uint32_t *cache_gen_inout,
                         int use_smp)
{
    return v71r7_lut_apply_nv12_rows(y, uv, width, height, y_stride, uv_stride,
                                     cache_words_4mib, cache_gen_inout, 0U, height, use_smp);
}

int v71r7_lut_build_direct_4mib_rows(uint32_t *table_4mib, uint32_t expected_gen,
                                     uint32_t first_cr, uint32_t end_cr, int use_smp)
{
    assert(table_4mib != NULL);
    assert(first_cr < end_cr && end_cr <= 64U);
    ++g_env.build_4mib_calls;
    g_env.build_4mib_last_gen = expected_gen;
    g_env.build_4mib_last_use_smp = use_smp;
    if (g_env.on_build_4mib_chunk) {
        g_env.on_build_4mib_chunk(first_cr, end_cr);
    }
    if (g_env.build_4mib_force_rc == -2) {
        return -2;
    }
    if (g_env.build_4mib_force_rc == -99 || !g_env.lut_active || expected_gen != g_env.lut_gen) {
        return 0;
    }
    for (uint32_t cr = first_cr; cr < end_cr; ++cr) {
        g_env.build_4mib_cr_mask |= (UINT64_C(1) << cr);
        table_4mib[cr * 64U * 64U] = (expected_gen << 8) | cr;
    }
    return 1;
}

void v71r7_copy_plane_smp(uint8_t *dst, const uint8_t *src,
                          uint32_t width, uint32_t rows,
                          int do_dc_ivac, int use_smp)
{
    ++g_env.copy_smp_calls;
    g_env.copy_smp_last_width = width;
    g_env.copy_smp_last_rows = rows;
    g_env.copy_smp_last_do_dc_ivac = do_dc_ivac;
    g_env.copy_smp_last_use_smp = use_smp;
    if (g_env.order_len < 64U) {
        g_env.order_log[g_env.order_len++] = 1U;
    }
    if (g_env.on_copy_smp) {
        g_env.on_copy_smp(rows);
    }
    if (g_env.copy_smp_cost_us > 0U) {
        env_advance_us(g_env.copy_smp_cost_us);
    }
    (void)v71r7_host_image_copy(dst, src, (size_t)width * rows);
}

extern int v71r7_host_test_spot_matches(uintptr_t raw, const uint8_t *stage, unsigned first,
                                        unsigned count, unsigned rows, unsigned width,
                                        uint32_t seed, unsigned *bad_row);
extern void v71r7_host_test_get_r11_state(uint8_t *pace_30, uint32_t *ema_us,
                                          uint32_t *pace_skips, uint32_t *pace_switches,
                                          uint32_t *tear_drops, uint32_t *recycled_skips,
                                          uint32_t *cache_ready_gen, uint32_t *cache_lut_gen);
extern void v71r7_host_test_get_r12_state(uint32_t *probe_backoff_ms, uint32_t *probe_fails,
                                          uint8_t *probe_warmed, uint8_t *slow_streak);
extern void v71r7_host_test_get_r13_banks(uint32_t states_out[5], uint64_t gens_out[5],
                                          uint64_t *evf_pres_gen_out);
extern void v71r7_host_test_set_r13_zombie_bank(unsigned bidx, uint64_t gen);
extern void v71r7_host_test_set_display_claim(uint32_t val);
extern void v71r7_host_test_set_busy(uint32_t val);
extern uint32_t v71r7_host_test_get_display_claim(void);
extern void v71r7_host_test_get_r15_state(uint8_t *live_indep_out, uint16_t *indep_skips_out,
                                          size_t *ctx_size_out);
extern void v71r7_host_test_get_r24_state(uint8_t *src_120hz_out, uint8_t *vsync_120hz_out);

/* V71.7-r8 Demand-driven Layer0->Live push & independent Live pacing strong mocks */
typedef struct {
    uint8_t *dst_y;
    uint8_t *dst_uv;
    uint64_t now_us;
    uint32_t uv_off;
    uint32_t ver;
    int32_t  slot;
    uint32_t active;
} FsLayer0LivePush;

int filmsim_runtime_live_begin_layer0_push(uint32_t w, uint32_t h,
                                           uint32_t lut_gen, uint8_t hdf_level,
                                           FsLayer0LivePush *out)
{
    (void)w; (void)h;
    ++g_env.live_push_begin_calls;
    if (!g_env.live_push_enable || !out || !g_env.live_push_dst_y || !g_env.live_push_dst_uv) {
        return 0;
    }
    assert(g_env.live_push_in_flight == 0 && "nested Live push begin without commit!");
    g_env.live_push_in_flight = 1;
    g_env.live_push_last_lut_gen = lut_gen;
    g_env.live_push_last_hdf_level = hdf_level;
    memset(out, 0, sizeof(*out));
    out->dst_y = g_env.live_push_dst_y;
    out->dst_uv = g_env.live_push_dst_uv;
    out->slot = 0;
    out->active = 1U;
    return 1;
}

void filmsim_runtime_live_commit_layer0_push(FsLayer0LivePush *tok,
                                             uint32_t w, uint32_t h,
                                             uint64_t capture_us,
                                             uint32_t lut_gen, uint8_t hdf_level,
                                             int ok)
{
    (void)w; (void)h; (void)capture_us;
    assert(tok != NULL && tok->active == 1U);
    assert(g_env.live_push_in_flight == 1 && "unmatched Live push commit!");
    g_env.live_push_in_flight = 0;
    tok->active = 0U;
    g_env.live_push_last_lut_gen = lut_gen;
    g_env.live_push_last_hdf_level = hdf_level;
    if (ok > 0) {
        ++g_env.live_push_commit_ok;
    } else if (ok < 0) {
        ++g_env.live_push_commit_quarantine;
        ++g_env.live_push_commit_abort;
    } else {
        ++g_env.live_push_commit_abort;
    }
}

void filmsim_runtime_live_copy_nv12_smp(uint8_t *dst_y, uint8_t *dst_uv,
                                        const uint8_t *src_y, const uint8_t *src_uv,
                                        uint32_t w, uint32_t h,
                                        uint32_t y_stride, uint32_t uv_stride)
{
    ++g_env.live_push_copy_calls;
    assert(dst_y != NULL && dst_uv != NULL && src_y != NULL && src_uv != NULL);
    for (uint32_t r = 0U; r < h; ++r) {
        memcpy(dst_y + (size_t)r * w, src_y + (size_t)r * y_stride, w);
    }
    for (uint32_t r = 0U; r < h / 2U; ++r) {
        memcpy(dst_uv + (size_t)r * w, src_uv + (size_t)r * uv_stride, w);
    }
}

int filmsim_runtime_live_independent_active(void)
{
    return g_env.live_independent_active;
}

int filmsim_runtime_xm6_still_in_flight(void)
{
    return g_env.xm6_still_in_flight;
}

int filmsim_runtime_photo_active(void)
{
    return g_env.photo_active;
}

/* --- PhotoWorkspace Host Mocks --- */

int v71r7_host_ws_config_lock(void)
{
    ++g_env.ws_config_lock_calls;
    if (g_env.ws_fail_config_lock) {
        return 0;
    }
    assert(g_env.ws_config_mutex_depth == 0U && "recursive CONFIG_MUTEX lock!");
    g_env.ws_config_mutex_depth = 1U;
    if (g_env.ws_invalidate_pool_on_lock) {
        g_env.ws_invalidate_pool_on_lock = 0;
        g_env.pool_valid = 0;
    }
    return 1;
}

void v71r7_host_ws_config_unlock(void)
{
    assert(g_env.ws_config_mutex_depth == 1U && "unbalanced CONFIG_MUTEX unlock!");
    g_env.ws_config_mutex_depth = 0U;
}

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
    (void)lut_gen;
    (void)hdf_level;
    (void)max_age_us;
    ++g_env.live_reuse_calls;
    if (out_stages_applied) *out_stages_applied = 0U;
    if (out_seq) *out_seq = 0U;
    if (out_age_us) *out_age_us = 0U;
    if (!g_env.live_reuse_enable) {
        return 0;
    }
    uint32_t cur_seq = g_env.live_reuse_seq ? g_env.live_reuse_seq : 1U;
    if (last_seq != 0U && cur_seq == last_seq) {
        return -1;
    }
    assert(w == 1024U && (h == 682U || h == 680U));
    assert(dst_y != NULL && dst_uv != NULL && dst_stride >= w);
    for (uint32_t r = 0U; r < h; ++r) {
        memset(dst_y + (size_t)r * dst_stride, g_env.live_reuse_fill_y, w);
    }
    for (uint32_t r = 0U; r < h / 2U; ++r) {
        memset(dst_uv + (size_t)r * dst_stride, g_env.live_reuse_fill_uv, w);
    }
    if (out_stages_applied) {
        *out_stages_applied = g_env.live_reuse_stages;
    }
    if (out_seq) {
        *out_seq = cur_seq;
    }
    if (out_age_us) {
        *out_age_us = g_env.live_reuse_age_us;
    }
    return 1;
}

uint32_t v71r7_smp_online_helpers(void)
{
    return g_env.smp_online_helpers;
}

void v71r7_smp_get_helper_sentinels(uint32_t out[3])
{
    if (out) {
        out[0] = g_env.smp_sentinels[0];
        out[1] = g_env.smp_sentinels[1];
        out[2] = g_env.smp_sentinels[2];
    }
}

int v71r7_host_ws_pool_valid(void) { return g_env.pool_valid; }

uintptr_t v71r7_host_ws_alloc(uint32_t a, uint32_t b, uint32_t bytes)
{
    assert(a == 0U && b == 0x6bU);
    assert(g_env.ws_config_mutex_depth == 1U && "WS_ALLOC called without CONFIG_MUTEX!");
    ++g_env.ws_alloc_calls;
    for (int i = 0; i < MOCK_MAX_WS_ALLOCS; ++i) {
        if (!g_env.ws[i].used) {
            MockWsAlloc *m = &g_env.ws[i];
            memset(m, 0, sizeof(*m));
            m->used = 1;
            m->bytes = bytes;
            m->capacity = (bytes + 4095U) & ~4095U;
            m->handle = (uintptr_t)(0xA10000000ULL + (uint64_t)(i + 1) * 0x1000U);
            if (g_env.ws_force_next_malformed) {
                g_env.ws_force_next_malformed = 0;
                m->malformed = 1;
                return m->handle;
            }
            m->backing = alloc_aligned_512((size_t)m->capacity + 1024U);
            m->base = (uintptr_t)m->backing;
            if (g_env.ws_force_next_straddle) {
                g_env.ws_force_next_straddle = 0;
                /* Straddles 512 MiB boundary 0x860000000! */
                m->sim_dma_base = 0x85F800000ULL;
            } else {
                /* Cleanly inside single 512 MiB window 0x860000000..0x87FFFFFFF */
                m->sim_dma_base = 0x860100000ULL + (uint64_t)i * 0x01000000ULL;
            }
            ++g_env.ws_live_count;
            g_env.ws_live_bytes += m->capacity;
            return m->handle;
        }
    }
    return 0U;
}

uint32_t v71r7_host_ws_free(uintptr_t handle)
{
    assert(g_env.ws_config_mutex_depth == 1U && "WS_FREE called without CONFIG_MUTEX!");
    ++g_env.ws_free_calls;
    for (int i = 0; i < MOCK_MAX_WS_ALLOCS; ++i) {
        if (g_env.ws[i].used && g_env.ws[i].handle == handle) {
            if (!g_env.ws[i].malformed) {
                free(g_env.ws[i].backing);
                assert(g_env.ws_live_count > 0U);
                --g_env.ws_live_count;
                g_env.ws_live_bytes -= g_env.ws[i].capacity;
            }
            memset(&g_env.ws[i], 0, sizeof(g_env.ws[i]));
            return 1U;
        }
    }
    return 0U;
}

int v71r7_host_ws_inspect_handle(uintptr_t handle, uint32_t *cls_out,
                                 uintptr_t *owner_out, uintptr_t *owner_back_out,
                                 uintptr_t *base_out, uint32_t *capacity_out)
{
    for (int i = 0; i < MOCK_MAX_WS_ALLOCS; ++i) {
        if (g_env.ws[i].used && g_env.ws[i].handle == handle) {
            if (g_env.ws[i].malformed) {
                *cls_out = 0x99U; /* Invalid class */
                *owner_out = 0U;
                *owner_back_out = 0U;
                return 0;
            }
            *cls_out = 0x24U;
            *owner_out = handle + 0x40U;
            *owner_back_out = handle;
            *base_out = (uintptr_t)g_env.ws[i].sim_dma_base;
            *capacity_out = g_env.ws[i].capacity;
            return 1;
        }
    }
    return 0;
}

/* Host memory uses direct addresses (raw == cpu in user space; bit0 never used).
 * To distinguish raw vs cpu cleanly without changing real pointers, use a tagged
 * mock map OR simply verify exact round-trip via an offset table. Since host memory
 * is coherent and ASan validates real pointers, encode "raw" = addr and "cpu" = addr
 * in host tests while tracking cacheability by region helper. Wait: layer0_provider
 * checks !CACHEABLE(raw) && CACHEABLE(cpu)! So let's keep a 1-bit high-bit tag or
 * simply have raw == real_ptr (for u64 reads/writes!) and cpu == real_ptr (also
 * directly dereferenceable!), EXCEPT Wait: if raw == cpu, !CACHEABLE(raw) && CACHEABLE(cpu)
 * can't both be true for the SAME address!
 * Solution: keep a small host alias flag in to_cpu/to_raw? No — cpu MUST be a valid
 * dereferenceable pointer under ASan AND raw is dereferenced in spot_matches_row_range!
 * Look how easy it is: `ws_to_cpu` returns `raw` (valid ASan pointer!), and in
 * `v71r7_host_ws_cacheable`: return 0 on odd call / 1 on even call? NO, never flaky!
 * Even cleaner: allocate raw & cpu from a real `mmap` mirror OR check in
 * `v71r7_host_ws_cacheable`? Wait: look at `photo_workspace.c` and `layer0_provider.c`
 * under `V71R7_HOST_TEST`! In `photo_workspace.c`:
 *   a = raw - 64; b = raw + n + 63; c = WS_TO_CPU(a); d = WS_TO_CPU(b);
 *   !WS_CACHEABLE(a) && !WS_CACHEABLE(b) && WS_CACHEABLE(c) && WS_CACHEABLE(d)
 * Notice on Apple Silicon / macOS 64-bit, `mmap` can map TWO virtual addresses
 * pointing to the exact same physical memory OR even simpler: in `photo_workspace.c`,
 * `WS_TO_CPU` is ONLY dereferenced after `ws->cpu = ws_raw_to_cpu_addr(chosen.raw)`!
 * Wait: on macOS arm64, pointers have upper tag byte (TBI) or `vm_remap`! Wait: ASan
 * hates tagged pointers! So let's use TWO real equal-sized buffers OR keep `raw` as a
 * real buffer and `cpu` as the same buffer, and check how `ws_mapped` & `l0_mapped_plane`
 * check `WS_CACHEABLE`: wait — `WS_TO_CPU` is NEVER dereferenced inside `ws_mapped`!
 * Look! In `ws_mapped(raw, n)`: `a, b` are raw; `c, d` are `WS_TO_CPU(a), WS_TO_CPU(b)` —
 * `a, b, c, d` are NOT dereferenced in `ws_mapped`!
 * Where ARE `raw` and `cpu` dereferenced?
 * - `ws->cpu` is dereferenced everywhere (`memset`, `IMAGE_COPY`, `v71r7_lut_apply_nv12`, HDF, Grain).
 * - `bank->raw_y` is stored in `layer_desc+0x110` (only read by mock `stock_display`!).
 * - `source->y` (`raw`) is dereferenced in `spot_matches_row_range(raw, dst, ...)`, AND
 *   `l0_source_cached_view(raw)` is dereferenced in `IMAGE_COPY(dst, read_addr, ...)`!
 * THAT MEANS:
 * - For `photo_workspace`: `ws->cpu` is the real ASan pointer; `bank->raw_y` can be
 *   `sim_dma_base + offset` (a true Z8-style `0x860xxxxxx` address!) and `TO_RAW(cpu)`
 *   translates real `cpu` -> `sim_dma_base + (cpu - backing)` and `TO_CPU(raw)` translates
 *   `sim_dma_base + off` -> `backing + off`!!
 * OH!! THAT IS GENIUS!!
 * Let's verify that!
 * - Every Class `0x24` `photo_workspace` allocation has:
 *     - Real ASan heap buffer `backing` (used as `cpu`!) -> `WS_CACHEABLE(cpu) == 1`!
 *     - Simulated uncached DMA address `sim_dma_base` (`0x85F800000` or `0x860100000`) -> `WS_CACHEABLE(raw) == 0`!
 *     - `WS_TO_CPU(sim_dma_base + off)` returns `backing + off` (valid ASan pointer)!
 *     - `WS_TO_RAW(backing + off)` returns `sim_dma_base + off` (true Z8 uncached address)!
 *     - `v71r7_host_ws_verify_line(raw)` translates `raw -> backing + off` to test the real padding bytes!
 *     - `bank->raw_y` is a real Z8 `0x860xxxxxx` DMA address (so `layer_desc+0x110` has a real DMA address AND mock `stock_display` translates `bank->raw_y -> cpu` via `WS_TO_CPU` to inspect the actual graded pixels!)
 *     - And for source NV12 frames (in `enqueue_hook` / `copy_band`): `source->y` is a real ASan buffer pointer (directly dereferenced by `spot_matches_row_range`), and `l0_source_cached_view(source->y)` returns `source->y` directly (because in `copy_band` we don't call `l0_mapped_plane` on `source->y` — `l0_source_planes` calls `v71r7_host_source_planes_valid`)!
 */

static int ws_find_by_raw(uintptr_t raw, size_t *off_out)
{
    for (int i = 0; i < MOCK_MAX_WS_ALLOCS; ++i) {
        if (!g_env.ws[i].used || g_env.ws[i].malformed) continue;
        uint64_t lo = g_env.ws[i].sim_dma_base;
        uint64_t hi = lo + g_env.ws[i].capacity + 1024U;
        if ((uint64_t)raw >= lo && (uint64_t)raw < hi) {
            if (off_out) *off_out = (size_t)((uint64_t)raw - lo);
            return i;
        }
    }
    return -1;
}

static int ws_find_by_cpu(uintptr_t cpu, size_t *off_out)
{
    for (int i = 0; i < MOCK_MAX_WS_ALLOCS; ++i) {
        if (!g_env.ws[i].used || g_env.ws[i].malformed) continue;
        uintptr_t lo = (uintptr_t)g_env.ws[i].backing;
        uintptr_t hi = lo + g_env.ws[i].capacity + 1024U;
        if (cpu >= lo && cpu < hi) {
            if (off_out) *off_out = (size_t)(cpu - lo);
            return i;
        }
    }
    return -1;
}

uintptr_t v71r7_host_ws_to_cpu(uintptr_t raw)
{
    size_t off = 0U;
    int idx = ws_find_by_raw(raw, &off);
    if (idx >= 0) {
        return (uintptr_t)(g_env.ws[idx].backing + off);
    }
    return raw; /* Source NV12 buffers in host memory */
}

uintptr_t v71r7_host_ws_to_raw(uintptr_t cpu)
{
    size_t off = 0U;
    int idx = ws_find_by_cpu(cpu, &off);
    if (idx >= 0) {
        return (uintptr_t)(g_env.ws[idx].sim_dma_base + off);
    }
    return cpu;
}

uint32_t v71r7_host_ws_cacheable(uintptr_t addr)
{
    if (ws_find_by_raw(addr, NULL) >= 0) return 0U;
    if (ws_find_by_cpu(addr, NULL) >= 0) return 1U;
    return 1U;
}

int v71r7_host_ws_one_region(uintptr_t start, uintptr_t end, uint32_t kind)
{
    if (kind == 1U) {
        int i1 = ws_find_by_raw(start, NULL);
        int i2 = ws_find_by_raw(end, NULL);
        return i1 >= 0 && i1 == i2;
    }
    int i1 = ws_find_by_cpu(start, NULL);
    int i2 = ws_find_by_cpu(end, NULL);
    return i1 >= 0 && i1 == i2;
}

int v71r7_host_ws_in_class24(uintptr_t base, uint32_t capacity)
{
    return capacity != 0U && capacity <= 0x20000000U &&
           (uint64_t)base >= 0x840000000ULL &&
           (uint64_t)base <= 0x8C0000000ULL - capacity;
}

uint64_t v71r7_host_ws_dma_window_addr(uintptr_t raw)
{
    return (uint64_t)raw;
}

void v71r7_host_ws_clean(uintptr_t addr, uint32_t bytes, uint32_t mode)
{
    (void)mode;
    ++g_env.ws_clean_calls;
    if (ws_find_by_cpu(addr, NULL) >= 0) {
        ++g_env.ws_bank_clean_calls;
    }
    if (bytes > g_env.ws_max_dcache_chunk) {
        g_env.ws_max_dcache_chunk = bytes;
    }
    /* Strictly enforce <= 512 KiB chunking invariant! */
    assert(bytes <= PHOTO_WORKSPACE_DCACHE_CHUNK);
}

void v71r7_host_ws_invalidate(uintptr_t addr, uint32_t bytes, uint32_t mode)
{
    (void)addr; (void)mode;
    ++g_env.ws_inv_calls;
    if (bytes > g_env.ws_max_dcache_chunk) {
        g_env.ws_max_dcache_chunk = bytes;
    }
    assert(bytes <= PHOTO_WORKSPACE_DCACHE_CHUNK);
}

int v71r7_host_ws_verify_line(uintptr_t raw)
{
    size_t off = 0U;
    int idx = ws_find_by_raw(raw, &off);
    if (idx < 0) return 0;
    uint64_t *p = (uint64_t *)(void *)(g_env.ws[idx].backing + off);
    uint64_t orig = *p;
    *p = orig ^ UINT64_C(0x75612cc68e2975b1);
    *p = orig;
    return 1;
}

/* Fix up inspect_handle to report sim_dma_base as base_out (done via wrapper below). */
/* Wait: inspect_handle was already defined above — let's make sure base_out uses sim_dma_base! */
/* Let's check: in v71r7_host_ws_inspect_handle above, it set *base_out = g_env.ws[i].base;
 * Let's update base inside alloc to equal sim_dma_base? Wait: m->base is only used there!
 * Better yet, just use ws_inspect_dma_fixup directly by setting m->base = m->sim_dma_base
 * in v71r7_host_ws_alloc? Look: let's fix v71r7_host_ws_inspect_handle to call ws_inspect_dma_fixup! */

/* --- Layer 0 Provider Host Mocks --- */

void *v71r7_host_heap_alloc(uint32_t bytes, uint32_t flags)
{
    (void)flags;
    ++g_env.heap_allocs;
    return calloc(1U, bytes);
}

void v71r7_host_heap_free(void *ptr)
{
    ++g_env.heap_frees;
    free(ptr);
}

uint64_t v71r7_host_ticks(void) { return g_env.tick; }
uint64_t v71r7_host_freq(void)  { return g_env.freq; }

void v71r7_host_cpu_relax(void);
void v71r7_host_cpu_relax(void)
{
    ++g_env.cpu_relax_calls;
    if (g_env.on_cpu_relax) {
        g_env.on_cpu_relax(g_env.cpu_relax_calls);
    }
}

int32_t v71r7_host_sleep(uint32_t ms)
{
    ++g_env.sleep_calls;
    if (ms == 0U) {
        ++g_env.yield_calls;
    } else {
        ++g_env.sleep_ms1_calls;
    }
    if (g_env.custom_sleep) {
        return g_env.custom_sleep(ms, g_env.sleep_calls);
    }
    if (ms == 0U) {
        env_advance_us(250U);
    } else {
        env_advance_ms(ms);
    }
    if (g_env.on_sleep) {
        g_env.on_sleep(ms, g_env.sleep_calls);
    }
    return g_env.sleep_return_err ? -1 : 0;
}

void *v71r7_host_image_copy(void *dst, const void *src, size_t bytes)
{
    void *r = memcpy(dst, src, bytes);
    if (g_env.corrupt_after_copy_ptr &&
        (uintptr_t)g_env.corrupt_after_copy_ptr >= (uintptr_t)src &&
        (uintptr_t)g_env.corrupt_after_copy_ptr < (uintptr_t)src + bytes) {
        /* Simulate rotating ISP DMA overwriting source mid-copy! */
        *g_env.corrupt_after_copy_ptr ^= 0xFFU;
        g_env.corrupt_after_copy_ptr = NULL;
    }
    return r;
}

uint32_t  v71r7_host_panel_bank(void)          { return g_env.panel_bank; }
uint64_t  v71r7_host_current_view(void)        { return g_env.current_view; }
uint64_t  v71r7_host_shooting_view(void)       { return g_env.shooting_view; }
uint32_t  v71r7_host_gui_lv_canvas(void)       { return g_env.gui_lv_canvas; }
uint64_t  v71r7_host_gui_lv_bounds(void)       { return g_env.gui_lv_bounds; }
uint32_t  v71r7_host_view_id(uintptr_t view)   { (void)view; return g_env.view_id; }
uint32_t  v71r7_host_view_state(uintptr_t view){ (void)view; return g_env.view_state; }
uint32_t  v71r7_host_read_property(uint32_t prop, uint32_t *out)
{
    assert(prop == 0x06000003U);
    *out = g_env.prop_mode_selector;
    return 1U;
}

uint32_t  v71r7_host_disp_status(void)         { return g_env.disp_status; }
uint32_t  v71r7_host_disp_state(void)          { return g_env.disp_state; }
uint32_t  v71r7_host_disp_layer0_enabled(void) { return g_env.disp_layer0_enabled; }
uint8_t   v71r7_host_disp_shadow_flag(void)    { return g_env.disp_shadow_flag; }
uint8_t   v71r7_host_disp_update_enabled(void) { return g_env.disp_update_enabled; }
uintptr_t v71r7_host_disp_crop_origin_ptr(void){ return (uintptr_t)g_env.disp_crop_origin; }
uint64_t  v71r7_host_disp_cache_desc_y(void)   { return g_env.disp_cache_desc_y; }
uint64_t  v71r7_host_disp_cache_desc_uv(void)  { return g_env.disp_cache_desc_uv; }
uint64_t  v71r7_host_disp_programmed(void)     { return g_env.disp_programmed; }
uintptr_t v71r7_host_stock_complete_cb(void)   { return (uintptr_t)0x40E9A570ULL; }

int v71r7_host_pool_lock_timed(uint32_t tmout_ms)
{
    g_env.pool_last_tmout_ms = tmout_ms;
    if (g_env.pool_busy) {
        return 0;
    }
    if (g_env.pool_busy_only_on_poll && tmout_ms == 0U) {
        return 0;
    }
    ++g_env.pool_lock_depth;
    return 1;
}

uint32_t v71r7_host_gui_release_mode(void)
{
    return g_env.gui_release_mode;
}

void v71r7_host_pool_unlock(void)
{
    assert(g_env.pool_lock_depth > 0U);
    --g_env.pool_lock_depth;
    ++g_env.pool_unlock_calls;
    if (g_env.on_pool_unlock) {
        g_env.on_pool_unlock(g_env.pool_unlock_calls);
    }
}

int v71r7_host_pool_owns_source(uintptr_t y, uintptr_t *rec_io,
                                uintptr_t *owner_io, uint32_t *slot_io)
{
    if (!g_env.pool_owned) return 0;
    uintptr_t rec = y ^ 0x1000U;
    uintptr_t own = y ^ 0x2000U;
    if (*owner_io && (*owner_io != own || *rec_io != rec || *slot_io != 1U)) return 0;
    *rec_io = rec;
    *owner_io = own;
    *slot_io = 1U;
    return 1;
}

int v71r7_host_source_planes_valid(uintptr_t y, uintptr_t uv,
                                   uint32_t active_y_bytes, uint32_t uv_offset)
{
    (void)active_y_bytes;
    return y != 0U && !(y & 511U) && uv == y + uv_offset;
}

uint32_t v71r7_host_stock_enqueue(uint32_t route, const void *pkt, const void *rect,
                                  const void *stamp, void *cb)
{
    (void)route; (void)pkt; (void)rect; (void)stamp; (void)cb;
    ++g_env.stock_enqueue_calls;
    return 1U;
}

uint32_t v71r7_host_stock_display(uint32_t device, void *layer_desc)
{
    (void)device;
    ++g_env.stock_display_calls;
    uint8_t *d = (uint8_t *)layer_desc;
    memcpy(&g_env.stock_display_seen_y, d + 0x110, 8U);
    memcpy(&g_env.stock_display_seen_uv, d + 0x118, 8U);
    if (g_env.stock_display_rc & 1U) {
        g_env.disp_programmed = (uint64_t)(uintptr_t)(d + 0x100);
    }
    return g_env.stock_display_rc;
}

void v71r7_host_stock_vsync(uint32_t route)
{
    (void)route;
    ++g_env.stock_vsync_calls;
}

void v71r7_host_stock_power_sync(uint32_t command, uint64_t payload)
{
    ++g_env.stock_power_sync_calls;
    if (g_env.power_order_len < 8U) {
        g_env.power_order_log[g_env.power_order_len++] = 4U;
    }
    g_env.stock_power_last_cmd = command;
    g_env.stock_power_last_payload = payload;
    g_env.stock_power_saw_gate_closed = (fx_z8_lut_io_epoch(v71r7_io_gate()) == 0U);
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    g_env.stock_power_saw_active_banks = m ? atomic_load(&m->active_banks_mask) : 0U;
    g_env.stock_power_saw_ws_allocated = v71r7_layer0_workspace_allocated();
}

/* ============================================================================
 * Mock WYSIWYG FilmSim Provider (Stage 1 Ricoh HDF + Stage 2 Nikon Zf Grain)
 * ============================================================================ */

typedef struct {
    V71r7WysiwygState state;
    int still_capturing;
    uint32_t hdf_calls;
    uint32_t grain_calls;
    int last_hdf_is_evf;
    uintptr_t last_hdf_y_dma;
    uintptr_t last_hdf_uv_dma;
    uint8_t last_hdf_xm6_mode;
    uint32_t last_hdf_w;
    uint32_t last_hdf_h;
    uint32_t last_hdf_scratch_bytes;

    /* V71.7-r8 Async XM6 & Fused Grain+Tee mock controls */
    uint32_t async_begin_calls;
    uint32_t async_poll_calls;
    uint32_t async_finish_calls;
    int      async_in_flight;
    int      async_poll_busy_reads;
    int      async_begin_rc;
    int      async_finish_rc;
    uint32_t async_begin_cost_us;
    uint32_t async_finish_cost_us;
    void    (*on_async_begin)(void *fs_ptr, uint32_t call_idx);
    void    (*on_async_finish)(void *fs_ptr, uint32_t call_idx);
    void    (*on_apply_hdf)(void *fs_ptr, uint32_t call_idx);
    int     (*custom_poll_hdf)(void *ctx);
    uint32_t grain_tee_calls;
    int      grain_tee_rc;
    uint32_t grain_cost_us;

    /* V71.7-r12 XM6 Fused Grain + LBUF Tee mock controls (0 = legacy unfused!) */
    uint8_t  fused_reply_flags;
    uint32_t last_tok_fused_magic;
    uint8_t  last_tok_req_flags;
    int8_t   last_tok_live_slot;
} MockFilmSim;

typedef struct {
    uint8_t *y_cpu;
    uint8_t *uv_cpu;
    uint32_t width;
    uint32_t height;
    uint32_t y_stride;
    uint32_t uv_stride;
    uint32_t magic;
} MockXm6Tok;

_Static_assert(sizeof(MockXm6Tok) <= 64U, "MockXm6Tok fits in 64 B opaque token");

static int mock_fs_query_state(void *ctx, V71r7WysiwygState *out)
{
    MockFilmSim *fs = (MockFilmSim *)ctx;
    *out = fs->state;
    return fs->state.active ? 1 : 0;
}

static int mock_fs_is_still_capturing(void *ctx)
{
    MockFilmSim *fs = (MockFilmSim *)ctx;
    return fs->still_capturing;
}

/* Non-commutative Stage 1 (Ricoh HDF): Y = Y - 5, UV += 3; exercises 512 KiB scratch! */
static int mock_fs_apply_hdf(void *ctx, uint8_t *y_cpu, uint8_t *uv_cpu,
                             uintptr_t y_dma, uintptr_t uv_dma,
                             uint32_t width, uint32_t height,
                             uint32_t y_stride, uint32_t uv_stride,
                             uint8_t hdf_level, uint8_t xm6_mode, uint8_t monochrome,
                             int is_evf,
                             uint8_t *scratch_512k, uint32_t scratch_bytes,
                             int (*cancelled)(void *), void *cancel_ctx)
{
    (void)hdf_level; (void)monochrome;
    MockFilmSim *fs = (MockFilmSim *)ctx;
    if (cancelled && cancelled(cancel_ctx)) {
        return -1;
    }
    assert(scratch_512k != NULL && scratch_bytes == V71R7_LAYER0_HDF_SCRATCH_BYTES);
    /* Exercise writing to the full 512 KiB scratch (verifies ASan bounds & stage_cpu reuse!). */
    scratch_512k[0] = 0xAAU;
    scratch_512k[scratch_bytes - 1U] = 0x55U;

    ++fs->hdf_calls;
    fs->last_hdf_is_evf = is_evf;
    fs->last_hdf_y_dma = y_dma;
    fs->last_hdf_uv_dma = uv_dma;
    fs->last_hdf_xm6_mode = xm6_mode;
    fs->last_hdf_w = width;
    fs->last_hdf_h = height;
    fs->last_hdf_scratch_bytes = scratch_bytes;

    if (g_env.stage_order_len < 16U) {
        g_env.stage_order_log[g_env.stage_order_len++] = V71R7_L0_STAGE_HDF;
    }

    for (uint32_t r = 0U; r < height; ++r) {
        uint8_t *row = y_cpu + (size_t)r * y_stride;
        for (uint32_t c = 0U; c < width; ++c) {
            row[c] = (uint8_t)(row[c] >= 5U ? row[c] - 5U : 0U);
        }
    }
    for (uint32_t r = 0U; r < height / 2U; ++r) {
        uint8_t *row = uv_cpu + (size_t)r * uv_stride;
        for (uint32_t c = 0U; c < width; ++c) {
            row[c] = (uint8_t)(row[c] + 3U);
        }
    }
    if (fs->on_apply_hdf) {
        fs->on_apply_hdf(fs, fs->hdf_calls);
    }
    return 0;
}

static int mock_fs_begin_hdf(void *ctx,
                             uint8_t *y_cpu, uint8_t *uv_cpu,
                             uintptr_t y_dma, uintptr_t uv_dma,
                             uint32_t width, uint32_t height,
                             uint32_t y_stride, uint32_t uv_stride,
                             uint8_t hdf_level, uint8_t xm6_mode,
                             void *tok_buf, uint32_t tok_bytes)
{
    (void)hdf_level; (void)xm6_mode;
    MockFilmSim *fs = (MockFilmSim *)ctx;
    assert(tok_buf != NULL && tok_bytes >= 64U && ((uintptr_t)tok_buf & 7U) == 0U);
    assert(y_dma != 0U && uv_dma != 0U);
    assert(!fs->async_in_flight && "double XM6 begin without finish!");
    V71r7Xm6FusedTok req_ftok;
    memcpy(&req_ftok, tok_buf, sizeof(req_ftok));
    fs->last_tok_fused_magic = req_ftok.fused_magic;
    fs->last_tok_req_flags = req_ftok.req_flags;
    fs->last_tok_live_slot = req_ftok.live_slot;
    ++fs->async_begin_calls;
    if (g_env.order_len < 64U) {
        g_env.order_log[g_env.order_len++] = 4U;
    }
    if (fs->async_begin_cost_us > 0U) {
        env_advance_us(fs->async_begin_cost_us);
    }
    if (fs->async_begin_rc != 0) {
        return fs->async_begin_rc;
    }
    MockXm6Tok tok = {y_cpu, uv_cpu, width, height, y_stride, uv_stride, 0x584D3638U};
    memcpy(tok_buf, &tok, sizeof(tok));
    if (fs->fused_reply_flags != 0U && req_ftok.fused_magic == V71R7_XM6_FUSED_REQ_MAGIC) {
        V71r7Xm6FusedTok *out_ftok = (V71r7Xm6FusedTok *)tok_buf;
        out_ftok->applied_flags = fs->fused_reply_flags;
    }
    fs->async_in_flight = 1;
    if (fs->on_async_begin) {
        fs->on_async_begin(fs, fs->async_begin_calls);
    }
    return 0;
}

static int mock_fs_poll_hdf(void *ctx)
{
    MockFilmSim *fs = (MockFilmSim *)ctx;
    ++fs->async_poll_calls;
    if (fs->custom_poll_hdf) {
        return fs->custom_poll_hdf(ctx);
    }
    if (fs->async_poll_busy_reads > 0) {
        --fs->async_poll_busy_reads;
        return 0;
    }
    return 1;
}

static int mock_fs_finish_hdf(void *ctx, void *tok_buf, uint32_t tok_bytes)
{
    MockFilmSim *fs = (MockFilmSim *)ctx;
    assert(tok_buf != NULL && tok_bytes >= 64U);
    assert(fs->async_in_flight == 1 && "finish_hdf_nv12 called without matching begin!");
    MockXm6Tok tok;
    memcpy(&tok, tok_buf, sizeof(tok));
    assert(tok.magic == 0x584D3638U);
    V71r7Xm6FusedTok ftok;
    memcpy(&ftok, tok_buf, sizeof(ftok));
    fs->async_in_flight = 0;
    ++fs->async_finish_calls;
    if (g_env.order_len < 64U) {
        g_env.order_log[g_env.order_len++] = 2U;
    }
    if (fs->async_finish_cost_us > 0U) {
        env_advance_us(fs->async_finish_cost_us);
    }
    if (fs->on_async_finish) {
        fs->on_async_finish(fs, fs->async_finish_calls);
    }
    if (fs->async_finish_rc != 0) {
        return fs->async_finish_rc;
    }
    for (uint32_t r = 0U; r < tok.height; ++r) {
        uint8_t *row = tok.y_cpu + (size_t)r * tok.y_stride;
        for (uint32_t c = 0U; c < tok.width; ++c) {
            row[c] = (uint8_t)(row[c] >= 5U ? row[c] - 5U : 0U);
        }
    }
    for (uint32_t r = 0U; r < tok.height / 2U; ++r) {
        uint8_t *row = tok.uv_cpu + (size_t)r * tok.uv_stride;
        for (uint32_t c = 0U; c < tok.width; ++c) {
            row[c] = (uint8_t)(row[c] + 3U);
        }
    }
    if (ftok.applied_flags & V71R7_XM6_FUSED_OUT_GRAIN) {
        for (uint32_t r = 0U; r < tok.height; ++r) {
            uint8_t *row = tok.y_cpu + (size_t)r * tok.y_stride;
            for (uint32_t c = 0U; c < tok.width; ++c) {
                row[c] ^= 0x03U;
            }
        }
    }
    if ((ftok.applied_flags & V71R7_XM6_FUSED_OUT_TEE_LBUF) &&
        g_env.live_push_dst_y && g_env.live_push_dst_uv) {
        for (uint32_t r = 0U; r < tok.height; ++r) {
            memcpy(g_env.live_push_dst_y + (size_t)r * tok.width,
                   tok.y_cpu + (size_t)r * tok.y_stride, tok.width);
        }
        for (uint32_t r = 0U; r < tok.height / 2U; ++r) {
            memcpy(g_env.live_push_dst_uv + (size_t)r * tok.width,
                   tok.uv_cpu + (size_t)r * tok.uv_stride, tok.width);
        }
    }
    return 0;
}

/* Non-commutative Stage 2 (Nikon Zf Grain): Y ^= 0x03 (luma-only!). */
static int mock_fs_apply_grain(void *ctx, uint8_t *y_cpu,
                               uint32_t width, uint32_t height, uint32_t y_stride)
{
    MockFilmSim *fs = (MockFilmSim *)ctx;
    ++fs->grain_calls;
    if (g_env.order_len < 64U) {
        g_env.order_log[g_env.order_len++] = 3U;
    }
    if (g_env.stage_order_len < 16U) {
        g_env.stage_order_log[g_env.stage_order_len++] = V71R7_L0_STAGE_GRAIN;
    }
    for (uint32_t r = 0U; r < height; ++r) {
        uint8_t *row = y_cpu + (size_t)r * y_stride;
        for (uint32_t c = 0U; c < width; ++c) {
            row[c] ^= 0x03U;
        }
    }
    if (fs->grain_cost_us > 0U) {
        env_advance_us(fs->grain_cost_us);
    }
    return 0;
}

/* Fused Stage 2 Grain + Single-Pass Un-grained Live LBUF Tee */
static int mock_fs_apply_grain_and_tee(void *ctx,
                                       uint8_t *y_cpu, const uint8_t *uv_cpu,
                                       uint32_t width, uint32_t height,
                                       uint32_t y_stride, uint32_t uv_stride,
                                       uint8_t *tee_y_dst, uint8_t *tee_uv_dst)
{
    MockFilmSim *fs = (MockFilmSim *)ctx;
    ++fs->grain_tee_calls;
    if (fs->grain_tee_rc != 0) {
        return fs->grain_tee_rc;
    }
    for (uint32_t r = 0U; r < height; ++r) {
        uint8_t *row = y_cpu + (size_t)r * y_stride;
        uint8_t *ty = tee_y_dst ? (tee_y_dst + (size_t)r * width) : NULL;
        for (uint32_t c = 0U; c < width; ++c) {
            uint8_t orig = row[c];
            if (ty) {
                ty[c] = orig; /* Stream ungrained Y to Live LBUF (0 double-grain!) */
            }
            row[c] = (uint8_t)(orig ^ 0x03U);
        }
    }
    if (tee_uv_dst && uv_cpu) {
        for (uint32_t r = 0U; r < height / 2U; ++r) {
            memcpy(tee_uv_dst + (size_t)r * width, uv_cpu + (size_t)r * uv_stride, width);
        }
    }
    if (fs->grain_cost_us > 0U) {
        env_advance_us(fs->grain_cost_us);
    }
    return 0;
}

/* ============================================================================
 * Helpers for Building Valid Z8 C3.11 Enqueue Packets & Display Layer Descs
 * ============================================================================ */

static void build_enqueue_packet(uint8_t pkt[0x40], uint64_t *rect_out,
                                 uint32_t width, uint32_t height, uint32_t top,
                                 uintptr_t y_ptr, uintptr_t uv_ptr)
{
    memset(pkt, 0, 0x40);
    pkt[0] = 1U;
    uint64_t two = 2U;
    memcpy(pkt + 8, &two, 8U);
    uint16_t w = (uint16_t)width, h = (uint16_t)height;
    memcpy(pkt + 0x10, &w, 2U);
    memcpy(pkt + 0x12, &w, 2U);
    memcpy(pkt + 0x18, &w, 2U);
    memcpy(pkt + 0x1a, &h, 2U);
    uint64_t y64 = (uint64_t)y_ptr, uv64 = (uint64_t)uv_ptr;
    memcpy(pkt + 0x20, &y64, 8U);
    memcpy(pkt + 0x28, &uv64, 8U);
    *rect_out = ((uint64_t)top << 16) | ((uint64_t)width << 32) | ((uint64_t)(top + height) << 48);
}

static void build_display_desc(uint8_t desc[0x140], uint32_t width, uint32_t height,
                               int is_evf, uint64_t orig_y, uint64_t orig_uv)
{
    memset(desc, 0, 0x140);
    uint32_t fmt = 4U;
    memcpy(desc + 8, &fmt, 4U);
    desc[0x14] = 1U;
    uint16_t w = (uint16_t)width, h = (uint16_t)height;
    memcpy(desc + 0x16, &w, 2U);
    memcpy(desc + 0x18, &h, 2U);
    memcpy(desc + 0x1a, &w, 2U);
    memcpy(desc + 0x1c, &w, 2U);
    desc[0x1e] = 1U; /* Descriptor crop flag */
    memcpy(desc + 0x24, &w, 2U);
    memcpy(desc + 0x26, &h, 2U);
    if (is_evf) {
        desc[0x28] = 1U;
        uint16_t zero = 0U, top = 54U, bot = (uint16_t)(54U + height);
        memcpy(desc + 0x2a, &zero, 2U);
        memcpy(desc + 0x2c, &top, 2U);
        memcpy(desc + 0x2e, &w, 2U);
        memcpy(desc + 0x30, &bot, 2U);
    }
    memcpy(desc + 0x110, &orig_y, 8U);
    memcpy(desc + 0x118, &orig_uv, 8U);
}

static void fill_source_frame(uint8_t *buf, uint32_t width, uint32_t height,
                              uint8_t y_val, uint8_t uv_val)
{
    memset(buf, y_val, (size_t)width * height);
    memset(buf + 0x12C000U, uv_val, (size_t)width * (height / 2U));
}

/* ============================================================================
 * Suite 1: Dormant 0-Byte Class 0x24 Invariant & Early-Boot Hook Safety
 * ============================================================================ */
static void test_suite1_dormant_and_early_boot(void)
{
    printf("[Suite 1] Dormant 0-byte Class 0x24 invariant & early-boot safety...\n");
    env_reset();

    /* 1a. Early boot: hooks invoked BEFORE v71r7_layer0_init() must cleanly call stock! */
    _Alignas(8) uint8_t pkt[0x40], desc[0x140];
    uint64_t rect = 0U, stamp = 1U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, 0U, 0U);
    build_display_desc(desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    v71r7_layer0_vsync_hook(0U);
    assert(g_env.stock_enqueue_calls == 1U && g_env.stock_display_calls == 1U &&
           g_env.stock_vsync_calls == 1U);
    assert(g_env.ws_alloc_calls == 0U && g_env.ws_live_bytes == 0U);

    /* 1b. Init allocates Layer0Ctx on heap, 0 B Class 0x24! */
    assert(v71r7_layer0_init() == 0);
    assert(v71r7_layer0_init() == 0); /* Idempotent */
    assert(g_env.ws_alloc_calls == 0U && g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U);
    assert(!v71r7_layer0_workspace_allocated());

    /* 1c. Dormant loops (LUT=Off & FilmSim=Off): 0 B Class 0x24 allocated! */
    for (int i = 0; i < 5; ++i) {
        assert(v71r7_layer0_worker_step() == V71R7_L0_EMPTY);
        assert(v71r7_layer0_display_hook(0U, desc) == 1U);
        v71r7_layer0_vsync_hook(0U);
    }
    assert(g_env.ws_alloc_calls == 0U && g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U);
    assert(!v71r7_layer0_workspace_allocated());

    /* 1d. Enable LUT -> lazily allocates 14.55 MiB (0xE8C000); disable LUT -> frees back to 0 B! */
    g_env.lut_active = 1;
    g_env.lut_gen = 1U;
    v71r7_layer0_notify_lut_changed(1U, 1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated());
    assert(g_env.ws_live_count == 1U);
    assert(v71r7_layer0_metrics_ptr()->surface_bytes == PHOTO_WORKSPACE_PREVIEW_BYTES);

    g_env.lut_active = 0;
    v71r7_layer0_notify_lut_changed(0U, 0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(!v71r7_layer0_workspace_allocated());
    assert(g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U);
    assert(v71r7_layer0_metrics_ptr()->surface_bytes == 0U);

    /* 1e. FilmSim-only WYSIWYG (LUT=Off, HDF=2, Grain=3) -> allocates 14.55 MiB; turn Off -> 0 B! */
    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){.active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U};
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated());
    assert(g_env.ws_live_count == 1U);

    fs.state.active = 0U;
    fs.state.hdf_level = 0U;
    fs.state.zf_intensity = 0U;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(!v71r7_layer0_workspace_allocated());
    assert(g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U);
    printf("  PASS (0 B Class 0x24 verified dormant & after deactivate)\n");
}

/* ============================================================================
 * Suite 2: photo_workspace 512 MiB Spacer Retry, Chunked D-Cache & Quarantine
 * ============================================================================ */
static void test_suite2_workspace_spacer_and_quarantine(void)
{
    printf("[Suite 2] photo_workspace 512 MiB spacer retry, chunked dcache & quarantine...\n");
    env_reset();

    /* Force first allocation to straddle 512 MiB boundary (0x85F800000..0x86068C000) */
    g_env.ws_force_next_straddle = 1;
    PhotoWorkspace ws;
    memset(&ws, 0, sizeof(ws));
    int rc = photo_workspace_acquire_ex(&ws, PHOTO_WORKSPACE_PREVIEW_BYTES,
                                        PHOTO_WS_FLAG_XM6_512M_GUARD);
    assert(rc == PHOTO_WS_OK);
    assert(ws.xm6_window_ok == 1U);
    assert(ws.spacer_retries == 1U);
    assert(g_env.ws_alloc_calls == 2U); /* Primary straddler + spacer-guarded retry */
    assert(g_env.ws_free_calls == 1U);  /* Spacer freed immediately! */
    assert(g_env.ws_live_count == 1U);  /* Exactly 1 live 14.55 MiB block */
    assert(flight_has_event(FX_Z8_FLIGHT_XM6_SPACER));
    assert(g_env.ws_max_dcache_chunk <= PHOTO_WORKSPACE_DCACHE_CHUNK);

    PhotoWorkspaceView view;
    assert(photo_workspace_pin(&ws, &view) == PHOTO_WS_OK);
    assert(view.cpu != NULL && view.bytes == PHOTO_WORKSPACE_PREVIEW_BYTES && view.xm6_window_ok == 1U);
    /* Release while pinned must return BUSY and keep block alive */
    assert(photo_workspace_release(&ws) == PHOTO_WS_BUSY);
    assert(photo_workspace_unpin(&ws) == PHOTO_WS_OK);
    assert(photo_workspace_release(&ws) == PHOTO_WS_OK);
    assert(g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U);
    assert(g_env.ws_max_dcache_chunk <= PHOTO_WORKSPACE_DCACHE_CHUNK);

    /* Quarantine malformed/untyped handle (must NEVER free untyped handle) */
    g_env.ws_force_next_malformed = 1;
    PhotoWorkspace ws_bad;
    memset(&ws_bad, 0, sizeof(ws_bad));
    uint32_t frees_before = g_env.ws_free_calls;
    assert(photo_workspace_acquire(&ws_bad, PHOTO_WORKSPACE_PREVIEW_BYTES) == PHOTO_WS_RETAINED);
    assert(photo_workspace_is_quarantined(&ws_bad));
    assert(g_env.ws_free_calls == frees_before); /* Untyped handle never freed! */
    assert(photo_workspace_acquire(&ws_bad, PHOTO_WORKSPACE_PREVIEW_BYTES) == PHOTO_WS_RETAINED);
    assert(photo_workspace_release(&ws_bad) == PHOTO_WS_RETAINED);
    printf("  PASS (spacer retry=1, live=1, chunk<=512KiB, quarantine verified)\n");
}

/* ============================================================================
 * Suite 3: Full WYSIWYG Pipeline (Stage 0 LUT -> Stage 1 HDF -> Stage 2 Grain),
 *          source_lag=1, Display Swap+Restore, 2-VSync & 4-VSync Cross-Route
 * ============================================================================ */
static void test_suite3_wysiwyg_pipeline_and_fences(void)
{
    printf("[Suite 3] End-to-end WYSIWYG (LUT->HDF->Grain), source_lag=1, swap+restore, VSync fences...\n");
    env_reset();
    assert(v71r7_layer0_init() == 0);
    /* V71.7-r11 defaults to source_lag=1 for 100% tear-free shipping fluency! */
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->source_lag) == 1U);

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 4U, .xm6_mode = 0U, .cfg_version = 7U
    };
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);

    g_env.lut_active = 1;
    g_env.lut_gen = 42U;
    v71r7_layer0_notify_lut_changed(42U, 1);

    /* First worker_step arms & lazily allocates 14.55 MiB workspace (0 frames queued yet). */
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated());

    /* Allocate 3 distinct aligned NV12 source frame buffers (0x1C2000 each). */
    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    uint8_t *src3 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1024U, 682U, 40U, 100U);
    fill_source_frame(src2, 1024U, 682U, 50U, 120U);
    fill_source_frame(src3, 1024U, 682U, 60U, 140U);

    _Alignas(8) uint8_t pkt[0x40], desc[0x140];
    uint64_t rect = 0U, stamp = 0U;

    /* Enqueue Frame 1 (gen=1): with source_lag=1, worker_step must NOT grade yet! */
    stamp = 1001U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_metrics_ptr()->grades == 0U); /* source_lag=1 held back gen=1! */

    /* Enqueue Frame 2 (gen=2): now head=2 -> head - lag = 1 -> grades Frame 1 (Y=40, UV=100)! */
    stamp = 1002U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);

    g_env.stage_order_len = 0U;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_metrics_ptr()->grades == 1U);
    /* Verify EXACT non-commutative stage order: Stage 0 LUT -> Stage 1 HDF -> Stage 2 Grain! */
    assert(g_env.stage_order_len == 3U);
    assert(g_env.stage_order_log[0] == V71R7_L0_STAGE_LUT);
    assert(g_env.stage_order_log[1] == V71R7_L0_STAGE_HDF);
    assert(g_env.stage_order_log[2] == V71R7_L0_STAGE_GRAIN);
    assert(v71r7_layer0_last_stages_applied() ==
           (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));
    assert(fs.last_hdf_is_evf == 0 && fs.last_hdf_y_dma != 0U && fs.last_hdf_uv_dma != 0U);
    assert(flight_has_event(FX_Z8_FLIGHT_L0_WYSIWYG));

    /* Display hook (0x40CD862C): swaps layer_desc+0x110/+0x118 -> restores immediately! */
    const uint64_t orig_y = 0xA05000000ULL, orig_uv = 0xA0512C000ULL;
    build_display_desc(desc, 1024U, 682U, 0, orig_y, orig_uv);
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);

    /* Verify stock_display SAW the graded bank pointers! */
    assert(g_env.stock_display_seen_y != orig_y);
    assert(g_env.stock_display_seen_uv == g_env.stock_display_seen_y + 1024U * 682U);
    /* Verify original caller pointers restored IMMEDIATELY upon return! */
    uint64_t after_y = 0U, after_uv = 0U;
    memcpy(&after_y, desc + 0x110, 8U);
    memcpy(&after_uv, desc + 0x118, 8U);
    assert(after_y == orig_y && after_uv == orig_uv);

    /* Inspect exact graded pixels in the presented bank:
     * Frame 1 had Y=40, UV=100:
     *   Stage 0 LUT:   Y=(40+10)*2 = 100; UV=100^0x11 = 117
     *   Stage 1 HDF:   Y=100-5 = 95;      UV=117+3 = 120
     *   Stage 2 Grain: Y=95^3 = 92;       UV=120 (untouched) */
    const uint8_t *presented_y = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    const uint8_t *presented_uv = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_uv);
    assert(presented_y[0] == 92U && presented_y[1024U * 682U - 1U] == 92U);
    assert(presented_uv[0] == 120U && presented_uv[1024U * 341U - 1U] == 120U);

    /* Verify evidence captured BEFORE Stage 1 overwrote stage_cpu! */
    const Layer0Evidence *ev = v71r7_layer0_evidence_ptr();
    assert(ev->ready == 1U && ev->quads[0][0][0] == 40U && ev->quads[0][0][6] == 92U);
    assert(ev->quads[0][0][4] == 100U && ev->quads[0][0][10] == 120U);

    /* Verify Bank 0 is currently leased in hardware. */
    uint32_t mask1 = atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask);
    assert(mask1 == 1U);

    /* Test mid-copy mutation abort (uncached spot check catches ISP overwrite!). */
    env_advance_ms(30U);
    stamp = 1003U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src3, (uintptr_t)(src3 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    g_env.corrupt_after_copy_ptr = src2 + 0; /* Mutate row 0 of Frame 2 right during copy */
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_metrics_ptr()->mismatch_y == 1U);
    assert(v71r7_layer0_metrics_ptr()->grades == 1U); /* Aborted cleanly, did not publish! */

    /* Enqueue Frame 4 (gen=4) -> grades Frame 3 (Y=60 -> ((60+10)*2 - 5)^3 = 135^3 = 132). */
    env_advance_ms(30U);
    stamp = 1004U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_metrics_ptr()->grades == 2U);

    /* Present Bank 1 -> Bank 0 transitions to BANK_RETIRING; verify 2-VSync fence! */
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 3U); /* Bank 0 + Bank 1 */
    const uint8_t *presented2_y = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(presented2_y[0] == 132U);

    /* 1st VSync: Bank 0 must STILL be leased (fence requires >= 2 VSyncs!). */
    v71r7_layer0_vsync_hook(0U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 3U);
    assert(v71r7_layer0_metrics_ptr()->banks_retired == 0U);

    /* 2nd VSync: Bank 0 retires cleanly! Only Bank 1 remains leased. */
    v71r7_layer0_vsync_hook(0U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 2U);
    assert(v71r7_layer0_metrics_ptr()->banks_retired == 1U);

    /* DISP_CACHE_DESC pin protection: pin Bank 1 in stock suspend cache. */
    g_env.disp_cache_desc_y = g_env.stock_display_seen_y;
    g_env.disp_cache_desc_uv = g_env.stock_display_seen_uv;
    /* Pass stock frame (temporarily turn display_mode=0) + 4 VSyncs: Bank 1 MUST stay pinned! */
    assert(v71r7_layer0_set_display_mode(0U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    for (int i = 0; i < 4; ++i) v71r7_layer0_vsync_hook(0U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 2U);
    /* Clear DISP_CACHE_DESC, re-enable display_mode=1 -> Bank 1 ready to retire on next route! */
    g_env.disp_cache_desc_y = 0U;
    g_env.disp_cache_desc_uv = 0U;
    assert(v71r7_layer0_set_display_mode(1U) == V71R7_L0_OK);
    /* Re-pin Bank 1 on LCD via display_hook keep_current before switching to EVF */
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 2U);

    /* --- Switch to EVF (1280x852 y=54 in 1280x960) & verify 4-VSync + 100 ms cross-route fence! --- */
    env_set_route_evf();
    fill_source_frame(src1, 1280U, 852U, 30U, 90U);
    fill_source_frame(src2, 1280U, 852U, 35U, 95U);

    /* Enqueue 2 EVF frames (route=3, top=54) so lag=1 grades EVF Frame 1 (Y=30 -> ((30+10)*2-5)^3=75^3=72). */
    env_advance_ms(20U);
    stamp = 2001U;
    build_enqueue_packet(pkt, &rect, 1280U, 852U, 54U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(3U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    stamp = 2002U;
    build_enqueue_packet(pkt, &rect, 1280U, 852U, 54U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(3U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);

    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(fs.last_hdf_is_evf == 1 && fs.last_hdf_y_dma != 0U && fs.last_hdf_uv_dma != 0U);
    assert(fs.last_hdf_w == 1280U && fs.last_hdf_h == 852U);
    assert(fs.last_hdf_scratch_bytes == V71R7_LAYER0_HDF_SCRATCH_BYTES);

    /* Present EVF Bank (device=2): LCD Bank 1 enters cross-route retirement! */
    _Alignas(8) uint8_t evf_desc[0x140];
    build_display_desc(evf_desc, 1280U, 852U, 1, orig_y, orig_uv);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    assert(g_env.stock_display_seen_uv == g_env.stock_display_seen_y + 0x12C000U);
    const uint8_t *evf_y = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(evf_y[0] == 72U && evf_y[1280U * 852U - 1U] == 72U);
    assert((atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) & 2U) != 0U); /* LCD Bank 1 still leased */

    /* 4 EVF VSyncs with only 50 ms elapsed -> LCD Bank 1 MUST NOT retire yet (< 100 ms)! */
    env_advance_ms(50U);
    for (int i = 0; i < 4; ++i) v71r7_layer0_vsync_hook(3U);
    assert((atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) & 2U) != 0U);
    assert(v71r7_layer0_metrics_ptr()->cross_route_retires == 0U);

    /* Advance past 100 ms + 1 EVF VSync -> LCD Bank 1 retires cross-route! */
    env_advance_ms(60U); /* Total 110 ms >= 100 ms, 5 EVF VSyncs >= 4 */
    v71r7_layer0_vsync_hook(3U);
    assert((atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) & 2U) == 0U);
    assert(v71r7_layer0_metrics_ptr()->cross_route_retires == 1U);

    /* Verify reverse cross-route under-VSync guard: 3 LCD VSyncs + 150 ms MUST NOT retire EVF Bank! */
    uint32_t evf_mask = atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask);
    assert(evf_mask != 0U);
    env_set_route_lcd();
    assert(v71r7_layer0_display_hook(0U, desc) == 1U); /* Stock pass on LCD starts EVF cross-route retire */
    env_advance_ms(150U);
    for (int i = 0; i < 3; ++i) v71r7_layer0_vsync_hook(0U);
    assert((atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) & evf_mask) == evf_mask);
    v71r7_layer0_vsync_hook(0U); /* 4th LCD VSync with >= 100 ms retires EVF bank! */
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 0U);
    assert(v71r7_layer0_metrics_ptr()->cross_route_retires == 2U);

    /* Verify RTOS timed Pool 0 lock (0x40D2C698 tmout=2ms) recovers transient contention
     * with ZERO busy-skip, while persistent busy records enqueue_skipped_busy cleanly! */
    uint32_t prev_grades = atomic_load(&v71r7_layer0_metrics_ptr()->grades);
    uint32_t prev_busy = atomic_load(&v71r7_layer0_metrics_ptr()->enqueue_skipped_busy);
    g_env.pool_busy = 0;
    g_env.pool_busy_only_on_poll = 1;
    env_advance_ms(25U);
    stamp = 2003U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    stamp = 2004U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    uint32_t lock_waits = 0U, lock_wait_ok = 0U;
    v71r7_layer0_lock_stats(&lock_waits, &lock_wait_ok);
    assert(lock_waits >= 1U && lock_wait_ok == lock_waits);
    assert(g_env.pool_last_tmout_ms == 2U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->grades) > prev_grades);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->enqueue_skipped_busy) == prev_busy);
    g_env.pool_busy_only_on_poll = 0;

    /* Verify persistent Pool 0 busy skip, still_capturing pause, DS 0x2126 burst gate & gui_poll! */
    g_env.pool_busy = 1;
    env_advance_ms(25U);
    stamp = 2005U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    stamp = 2006U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_metrics_ptr()->enqueue_skipped_busy >= 1U);
    g_env.pool_busy = 0;

    /* Verify DS 0x2126 release mode gate: S(0), CL(1), CH(2) allowed; C30(3)..C15(6) bypassed! */
    for (uint32_t rel = 3U; rel <= 6U; ++rel) {
        g_env.gui_release_mode = rel;
        assert(v71r7_layer0_worker_step() == V71R7_L0_EMPTY);
        assert(atomic_load(&v71r7_layer0_metrics_ptr()->mode_ok) == 0U);
    }
    for (uint32_t rel = 0U; rel <= 2U; ++rel) {
        g_env.gui_release_mode = rel;
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        assert(atomic_load(&v71r7_layer0_metrics_ptr()->mode_ok) == 1U);
    }
    g_env.gui_release_mode = 0U;

    FxZ8RearFlightMetrics fm;
    v71r7_layer0_get_metrics(&fm);
    assert(fm.active_route == 0U && fm.neon_active == 1U);

    /* V71.7-r4 P0 Crash Fix #2: still capture pauses AND retires photo_workspace
     * to return 21.84 MiB Class 0x24 Selector 0 headroom to 45MP PhotoDevelop! */
    fs.still_capturing = 1;
    assert(v71r7_layer0_worker_step() == V71R7_L0_EMPTY);
    assert(v71r7_layer0_metrics_ptr()->jpeg_pauses >= 1U);
    assert(v71r7_layer0_workspace_allocated() == 0);
    fs.still_capturing = 0;

    /* Next active step re-acquires photo_workspace cleanly */
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    v71r7_layer0_get_metrics(&fm);
    assert(fm.active_route == 0U && fm.neon_active == 1U);

    g_env.current_view = 0U; /* Leave shooting view -> gui_poll clears mode_ok */
    v71r7_layer0_gui_poll();
    assert(v71r7_layer0_metrics_ptr()->mode_ok == 0U && !v71r7_layer0_is_presented());

    free(src1);
    free(src2);
    free(src3);
    printf("  PASS (LUT->HDF->Grain pixel-verified LCD+EVF, swap+restore, 2-VSync & 4-VSync+100ms fences)\n");
}

/* ============================================================================
 * Suite 4: HangFix V69 v71r7_layer0_pool_suspend() & pool_resume()
 * ============================================================================ */

static uint8_t g_suspend_desc[0x140];
static void sleep_pump_lcd_drain(uint32_t ms, uint32_t idx)
{
    (void)ms;
    if (idx == 1U) {
        /* Next display_hook sees pool_suspended/power_closing -> passes stock frame */
        assert(v71r7_layer0_display_hook(0U, g_suspend_desc) == 1U);
    } else if (idx == 2U || idx == 3U) {
        /* 2 VSyncs retire the leased hardware bank cleanly within 3 ms (< 100 ms)! */
        v71r7_layer0_vsync_hook(0U);
    }
}

static void test_suite4_hangfix_v69_pool_suspend_resume(void)
{
    printf("[Suite 4] HangFix V69 pool_suspend() drain+free 14.55MiB & pool_resume()...\n");
    env_reset();
    assert(v71r7_layer0_init() == 0);

    g_env.lut_active = 1;
    g_env.lut_gen = 5U;
    v71r7_layer0_notify_lut_changed(5U, 1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    /* Enqueue 2 frames, grade & present Bank 0 so hardware actively holds a lease! */
    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1024U, 682U, 40U, 128U);
    fill_source_frame(src2, 1024U, 682U, 42U, 128U);
    _Alignas(8) uint8_t pkt[0x40];
    uint64_t rect = 0U, stamp = 3001U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    stamp = 3002U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    build_display_desc(g_suspend_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);
    assert(v71r7_layer0_display_hook(0U, g_suspend_desc) == 1U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) != 0U);
    assert(g_env.ws_live_count == 1U);

    /* Trigger HangFix V69 pool_suspend(): drains VSync bank & releases 14.55 MiB! */
    g_env.sleep_calls = 0U;
    g_env.on_sleep = sleep_pump_lcd_drain;
    assert(v71r7_layer0_pool_suspend() == 0);
    g_env.on_sleep = NULL;

    assert((v71r7_anchor()->flags & V71R7_ANCHOR_FLAG_POOL_SUSPENDED) != 0U);
    assert(flight_count_event(FX_Z8_FLIGHT_POOL_SUSPEND) == 1U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 0U);
    assert(!v71r7_layer0_workspace_allocated());
    assert(g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U); /* 0 B Class 0x24 held! */

    /* Redundant pool_suspend() while already suspended + 0 B workspace MUST NOT flood flight ring */
    assert(v71r7_layer0_pool_suspend() == 0);
    assert(flight_count_event(FX_Z8_FLIGHT_POOL_SUSPEND) == 1U);

    /* While suspended, worker_step MUST NOT reallocate! */
    assert(v71r7_layer0_worker_step() == V71R7_L0_EMPTY);
    assert(g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U);

    /* HangFix V69 pool_resume(): clears flag lazily, edge-triggered flight log (no 10-30 Hz flood)! */
    v71r7_layer0_pool_resume();
    assert((v71r7_anchor()->flags & V71R7_ANCHOR_FLAG_POOL_SUSPENDED) == 0U);
    assert(flight_count_event(FX_Z8_FLIGHT_POOL_RESUME) == 1U);
    for (int r = 0; r < 5; ++r) {
        v71r7_layer0_pool_resume();
    }
    assert(flight_count_event(FX_Z8_FLIGHT_POOL_RESUME) == 1U);
    assert(g_env.ws_live_count == 0U); /* Lazy until worker_step */

    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 1U);

    /* Enqueue 2 fresh frames -> grades & swaps cleanly after resume! */
    env_advance_ms(30U);
    stamp = 3003U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    stamp = 3004U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(0U, g_suspend_desc) == 1U);
    assert(g_env.stock_display_seen_y != 0xA05000000ULL);

    free(src1);
    free(src2);
    printf("  PASS (0 B Class 0x24 while suspended, seamless lazy recovery on resume)\n");
}

/* ============================================================================
 * Suite 5: POWER_OFF_SYNC (10) / POWER_CANCEL_SYNC (11) & STOPPED Guard
 * ============================================================================ */

static int g_power_card_io_held = 0;
static int g_power_still_frame_held = 0;

static void sleep_pump_power_drain(uint32_t ms, uint32_t idx)
{
    (void)ms;
    if (idx == 1U) {
        assert(v71r7_layer0_display_hook(0U, g_suspend_desc) == 1U);
    } else if (idx == 2U || idx == 3U) {
        v71r7_layer0_vsync_hook(0U);
    } else if (idx == 4U && g_power_card_io_held) {
        fx_z8_lut_io_drop(v71r7_io_gate());
        g_power_card_io_held = 0;
    } else if (idx == 6U && g_power_still_frame_held) {
        fx_z8_lut_frame_drop(v71r7_io_gate());
        g_power_still_frame_held = 0;
    }
}

static void test_suite5_power_sync_and_lifecycle_stop(void)
{
    printf("[Suite 5] POWER_OFF_SYNC / POWER_CANCEL_SYNC & lifecycle STOPPED guard...\n");
    env_reset();
    assert(v71r7_layer0_init() == 0);

    g_env.lut_active = 1;
    g_env.lut_gen = 9U;
    v71r7_layer0_notify_lut_changed(9U, 1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    /* Grade & lease Bank 0 in hardware. */
    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1024U, 682U, 45U, 128U);
    fill_source_frame(src2, 1024U, 682U, 46U, 128U);
    _Alignas(8) uint8_t pkt[0x40];
    uint64_t rect = 0U, stamp = 4001U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    stamp = 4002U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    build_display_desc(g_suspend_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);
    assert(v71r7_layer0_display_hook(0U, g_suspend_desc) == 1U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) != 0U);

    /* Also hold active card I/O lease + Still JPEG frame lease on FxZ8LutIoGate! */
    FxZ8LutIoGate *gate = v71r7_io_gate();
    uint32_t epoch1 = fx_z8_lut_io_epoch(gate);
    assert(epoch1 == 1U);
    assert(fx_z8_lut_io_take(gate, epoch1) == 1);
    assert(fx_z8_lut_frame_take(gate, epoch1) == 1);
    g_power_card_io_held = 1;
    g_power_still_frame_held = 1;

    /* Trigger POWER_OFF_SYNC (10): must close gate, drain banks+IO+Still, free 14.55MiB BEFORE stock! */
    g_env.sleep_calls = 0U;
    g_env.on_sleep = sleep_pump_power_drain;
    v71r7_power_sync_hook(10U, 0xCAFEBABEULL);
    g_env.on_sleep = NULL;

    assert(g_env.stock_power_sync_calls == 1U && g_env.stock_power_last_cmd == 10U);
    assert(g_env.stock_power_saw_gate_closed == 1);
    assert(g_env.stock_power_saw_active_banks == 0U);
    assert(g_env.stock_power_saw_ws_allocated == 0); /* Freed BEFORE stock 0x40D60E94 ran! */
    assert(fx_z8_lut_io_epoch(gate) == 0U);
    assert(fx_z8_lut_io_take(gate, epoch1) == 0);    /* Gate closed rejects new leases */
    assert(g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U);
    assert(v71r7_layer0_power_metrics_ptr()->result == V71R7_L0_OK);
    assert(flight_has_event(FX_Z8_FLIGHT_PREVIEW_POWER_OFF));

    /* Trigger POWER_CANCEL_SYNC (11): reopens gate (epoch 2), resumes seamlessly! */
    v71r7_power_sync_hook(11U, 0xCAFEBABEULL);
    uint32_t epoch2 = fx_z8_lut_io_epoch(gate);
    assert(epoch2 == epoch1 + 1U);
    assert(flight_has_event(FX_Z8_FLIGHT_POWER_CANCEL));
    assert(v71r7_layer0_power_metrics_ptr()->cancel_calls == 1U);

    /* Next worker_step lazily reallocates workspace & resumes! */
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 1U);

    /* Permanent lifecycle stop sets FX_Z8_LUT_IO_STOPPED -> late POWER_CANCEL_SYNC CANNOT reopen! */
    v71r7_layer0_lifecycle_stop();
    assert((gate->state & FX_Z8_LUT_IO_STOPPED) != 0U);
    assert(fx_z8_lut_io_epoch(gate) == 0U);
    assert(!v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 0U);

    v71r7_power_sync_hook(11U, 0xDEAD0011ULL);
    assert(fx_z8_lut_io_epoch(gate) == 0U);          /* STOPPED bit blocked reopen! */
    assert((gate->state & FX_Z8_LUT_IO_STOPPED) != 0U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_STATE);
    assert(g_env.ws_live_count == 0U && g_env.ws_live_bytes == 0U);

    free(src1);
    free(src2);
    printf("  PASS (POWER_OFF drain+free before stock, POWER_CANCEL reopen, STOPPED lockout)\n");
}

/* ============================================================================
 * Suite 6: Exact AArch64 BL Preimage Verification for All 6 ROM Hook Sites
 * ============================================================================ */
static void test_suite6_hook_table_preimages(void)
{
    printf("[Suite 6] Verified 6-site stock ROM BL preimage math...\n");
    for (unsigned i = 0U; i < 6U; ++i) {
        const V71r7HookSpec *h = &v71r7_layer0_hook_specs[i];
        int64_t diff = (int64_t)(uint64_t)h->stock_target_va - (int64_t)(uint64_t)h->patch_va;
        assert((diff & 3) == 0);
        uint32_t expected_bl = 0x94000000U | ((uint32_t)(diff >> 2) & 0x03FFFFFFU);
        assert(expected_bl == h->expected_insn);
    }
    printf("  PASS (all 6 BL preimages match exact AArch64 encodings)\n");
}

/* ============================================================================
 * Suite 7: Hung XM6 Live DMA (-2) Bank Quarantine (Zero UAF on pool_suspend!)
 * ============================================================================ */
static int mock_fs_apply_hdf_hung_dma(void *ctx, uint8_t *y_cpu, uint8_t *uv_cpu,
                                      uintptr_t y_dma, uintptr_t uv_dma,
                                      uint32_t width, uint32_t height,
                                      uint32_t y_stride, uint32_t uv_stride,
                                      uint8_t hdf_level, uint8_t xm6_mode,
                                      uint8_t monochrome, int is_evf,
                                      uint8_t *scratch_512k, uint32_t scratch_bytes,
                                      int (*cancelled)(void *), void *cancel_ctx)
{
    (void)ctx; (void)y_cpu; (void)uv_cpu; (void)y_dma; (void)uv_dma;
    (void)width; (void)height; (void)y_stride; (void)uv_stride;
    (void)hdf_level; (void)xm6_mode; (void)monochrome; (void)is_evf;
    (void)scratch_512k; (void)scratch_bytes; (void)cancelled; (void)cancel_ctx;
    return -2; /* Z8_XM6_LIVE_HUNG_DMA */
}

static void test_suite7_hung_xm6_dma_quarantine(void)
{
    printf("[Suite 7] Hung XM6 Live DMA (-2) bank quarantine & pool_suspend UAF protection...\n");
    env_reset();
    assert(v71r7_layer0_init() == 0);

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state.active = 1U;
    fs.state.hdf_level = 2U;
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf_hung_dma,
        .apply_grain_nv12 = mock_fs_apply_grain
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1024U, 682U, 40U, 128U);
    fill_source_frame(src2, 1024U, 682U, 42U, 128U);
    _Alignas(8) uint8_t pkt[0x40];
    uint64_t rect = 0U, stamp = 7001U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    stamp = 7002U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);

    /* -2 return MUST quarantine the bank (NOT return to BANK_FREE) & return V71R7_L0_BUSY */
    assert(v71r7_layer0_worker_step() == V71R7_L0_BUSY);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->quarantined) == 1U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) != 0U);

    /* Even after stock display pass + VSync ticks + pool_suspend, quarantined bank & workspace
     * MUST stay pinned (NEVER freed to Class 0x24 while hung DSP DMA may still write!) */
    _Alignas(8) uint8_t desc[0x140];
    build_display_desc(desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    v71r7_layer0_vsync_hook(0U);
    v71r7_layer0_vsync_hook(0U);
    v71r7_layer0_vsync_hook(0U);
    assert(v71r7_layer0_pool_suspend() == 2);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) != 0U);
    assert(v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 1U);

    free(src1);
    free(src2);
    printf("  PASS (hung XM6 Live DMA -2 bank permanently quarantined, zero Class 0x24 UAF)\n");
}

/* ============================================================================
 * Suite 8: V71.7-r4 P0 Crash Fixes (#1 Mutex/Unpin/Force-Retire, #2 Still Relief & Dormant)
 * ============================================================================ */
static void test_suite8_r4_stability_mutex_unpin_suspend_still(void)
{
    printf("[Suite 8] V71.7-r4 CONFIG_MUTEX, disp_reject unpin, pool_suspend force-retire, LCD->EVF & still relief...\n");
    env_reset();

    /* 8a. photo_workspace CONFIG_MUTEX failure & TOCTOU pool-invalidation safety */
    PhotoWorkspace ws;
    memset(&ws, 0, sizeof(ws));
    g_env.ws_fail_config_lock = 1;
    assert(photo_workspace_acquire(&ws, PHOTO_WORKSPACE_PREVIEW_BYTES) == PHOTO_WS_BUSY);
    assert(g_env.ws_alloc_calls == 0U && g_env.ws_config_mutex_depth == 0U);
    g_env.ws_fail_config_lock = 0;

    g_env.pool_valid = 1;
    g_env.ws_invalidate_pool_on_lock = 1; /* Pool turns invalid after lock -> TOCTOU caught! */
    assert(photo_workspace_acquire(&ws, PHOTO_WORKSPACE_PREVIEW_BYTES) == PHOTO_WS_BUSY);
    assert(g_env.ws_alloc_calls == 0U && g_env.ws_config_mutex_depth == 0U);
    g_env.pool_valid = 1;

    assert(photo_workspace_acquire(&ws, PHOTO_WORKSPACE_PREVIEW_BYTES) == PHOTO_WS_OK);
    assert(g_env.ws_alloc_calls == 1U && g_env.ws_config_mutex_depth == 0U);
    assert(photo_workspace_release(&ws) == PHOTO_WS_OK);
    assert(g_env.ws_free_calls == 1U && g_env.ws_live_count == 0U && g_env.ws_config_mutex_depth == 0U);

    /* 8b. disp_rejects (confirmed == 0) MUST immediately unpin selected bank (0 BANK_IN_HW leak!) */
    env_reset();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 5U;
    v71r7_layer0_notify_lut_changed(5U, 1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1024U, 682U, 40U, 128U);
    fill_source_frame(src2, 1024U, 682U, 42U, 128U);
    _Alignas(8) uint8_t pkt[0x40], desc[0x140];
    uint64_t rect = 0U, stamp = 8001U;
    uint64_t orig_y = 0xA05000000ULL, orig_uv = 0xA0512C000ULL;
    build_display_desc(desc, 1024U, 682U, 0, orig_y, orig_uv);

    for (int rej = 0; rej < 6; ++rej) {
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

        /* Reject display call (rc == 0 -> confirmed == 0): MUST NOT leak active_banks_mask! */
        g_env.stock_display_rc = 0U;
        assert(v71r7_layer0_display_hook(0U, desc) == 0U);
        assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 0U);
        assert(atomic_load(&v71r7_layer0_metrics_ptr()->hw_current) == -1);
    }
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->disp_rejects) == 6U);
    g_env.stock_display_rc = 1U;

    /* 8c. pool_suspend() force-retire fallback when non-quarantined bank stays pinned across switch */
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) != 0U);

    /* Simulate stock Class 0x24 teardown during LCD->EVF switch with NO VSync/display ticks arriving:
     * force-retire MUST clear non-quarantined bank and free 14.55 MiB photo_workspace! */
    g_env.on_sleep = NULL;
    assert(v71r7_layer0_pool_suspend() == 0);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 0U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->force_retires) >= 1U);
    assert(!v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 0U);
    v71r7_layer0_pool_resume();

    /* 8d. Rapid LCD -> EVF switch without confirmed EVF display_hook still starts cross-route retire */
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) != 0U);

    env_set_route_evf();
    v71r7_layer0_vsync_hook(3U); /* Kicks off cross-route retire for LCD bank */
    env_advance_ms(120U);
    for (int i = 0; i < 4; ++i) v71r7_layer0_vsync_hook(3U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->active_banks_mask) == 0U);
    env_set_route_lcd();

    /* 8e. P0 Fix #2: Still capture (is_still_capturing==1) retires 14.55 MiB workspace for 45MP PhotoDevelop! */
    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){.active = 1U, .hdf_level = 0U, .zf_intensity = 3U, .cfg_version = 1U};
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 1U);

    fs.still_capturing = 1;
    assert(v71r7_layer0_worker_step() == V71R7_L0_EMPTY);
    assert(!v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 0U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->jpeg_pauses) >= 1U);

    /* Leaving still capture lazily re-acquires photo_workspace! */
    fs.still_capturing = 0;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 1U);

    /* 8f. lut.wlm dormant gating keeps FilmSim WYSIWYG decoupled, and 0 B when both off! */
    v71r7_host_set_lut_module_loaded(0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK); /* FilmSim WYSIWYG still keeps workspace! */
    assert(v71r7_layer0_workspace_allocated());
    fs.state.active = 0U;
    fs.state.zf_intensity = 0U;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK); /* Both off -> retires to 0 B! */
    assert(!v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 0U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_EMPTY);
    assert(!v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 0U);
    v71r7_host_set_lut_module_loaded(1);

    free(src1);
    free(src2);
    printf("  PASS (CONFIG_MUTEX verified, 0 rejected-bank leaks, pool_suspend force-retire, still 0 B relief, dormant 0 B)\n");
}

/* ============================================================================
 * Suite 9: Single-Pass Live->LCD Shared Frame Consumer & Split Per-Stage Telemetry
 * ============================================================================ */
static void test_suite9_r4_live_lcd_reuse_and_telemetry(void)
{
    printf("[Suite 9] V71.7-r4 Single-Pass Live->LCD reuse, zero double-grain, split telemetry & honest worker_cores...\n");
    env_reset();
    assert(v71r7_layer0_init() == 0);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->version) == 12U);
    assert(atomic_load(&v71r7_layer0_metrics_ptr()->bytes) == sizeof(Layer0Metrics));

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){.active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .cfg_version = 1U};
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 9U;
    v71r7_layer0_notify_lut_changed(9U, 1);

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1024U, 682U, 30U, 128U);
    fill_source_frame(src2, 1024U, 682U, 35U, 128U);
    _Alignas(8) uint8_t pkt[0x40], desc[0x140];
    uint64_t rect = 0U, stamp = 9001U;
    build_display_desc(desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);

    /* 9a. Live->LCD HIT with LUT+HDF applied by Live -> skips LUT+HDF, applies Grain ONCE! */
    g_env.live_reuse_enable = 1;
    g_env.live_reuse_seq = 1U;
    g_env.live_reuse_age_us = 10000U;
    g_env.live_reuse_stages = V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF;
    g_env.live_reuse_fill_y = 100U;
    g_env.live_reuse_fill_uv = 140U;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK); /* Allocates workspace */
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;

    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    assert(atomic_load(&m->live_reuse_hits) == 1U);
    assert(atomic_load(&m->live_reuse_misses) == 0U);
    assert(g_env.lut_apply_calls == 0U);
    assert(fs.hdf_calls == 0U);
    assert(fs.grain_calls == 1U); /* Grain applied ONCE on top of Live-graded frame */
    assert(atomic_load(&m->last_lut_us) == 0U && atomic_load(&m->last_hdf_us) == 0U);
    assert(v71r7_layer0_last_stages_applied() == (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));

    /* Verify pixel value = live_reuse_fill_y (100) ^ zf_intensity (3) = 103 (NOT LUT/HDF twice!) */
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    const uint8_t *out_y = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(out_y[0] == (100U ^ 3U));

    /* 9a-dup. Same Live seq (1) again -> keep current bank (0 double-present, 0 redundant grade!) */
    env_advance_ms(16U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    uint32_t grades_before_dup = atomic_load(&m->grades);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == grades_before_dup);
    assert(atomic_load(&m->live_reuse_hits) == 1U);
    assert(atomic_load(&m->live_reuse_misses) == 0U);
    assert(g_env.lut_apply_calls == 0U && fs.hdf_calls == 0U && fs.grain_calls == 1U);

    /* 9b. Live->LCD HIT with new seq=2 where Live ALREADY applied Grain -> skips Grain too (0 double-grain!) */
    g_env.live_reuse_seq = 2U;
    g_env.live_reuse_age_us = 10000U;
    g_env.live_reuse_stages = V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN;
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->live_reuse_hits) == 2U);
    assert(fs.grain_calls == 1U); /* Unchanged -> zero double-grain! */

    /* 9b-mono. Backwards capture_us (age=64ms > 40ms STEP_IDLE_MS -> cap_ms < last_lcd_capture_ms)
     * MUST NOT jump backwards in time: falls through to live_reuse_misses and grades fresh source! */
    g_env.live_reuse_seq = 3U;
    g_env.live_reuse_age_us = 64000U; /* 64ms old vs ~40ms since 9b -> ~14ms older than last_lcd_capture_ms! */
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->live_reuse_hits) == 2U);
    assert(atomic_load(&m->live_reuse_misses) == 1U);
    assert(g_env.lut_apply_calls == 1U && fs.hdf_calls == 1U && fs.grain_calls == 2U);

    /* 9c. Live->LCD MISS -> normal pipeline + honest worker_cores (1 vs 2) + helper_sentinel[0..2] */
    g_env.live_reuse_enable = 0;
    g_env.smp_online_helpers = 0U; /* 0 helpers online -> worker_cores MUST report 1 (not lie 2!) */
    g_env.smp_sentinels[0] = 1U;
    g_env.smp_sentinels[1] = 0U;
    g_env.smp_sentinels[2] = 0U;
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->live_reuse_misses) == 2U);
    assert(g_env.lut_apply_calls == 2U && fs.hdf_calls == 2U && fs.grain_calls == 3U);
    assert(atomic_load(&m->worker_cores) == 1U);
    assert(atomic_load(&m->smp_helpers_online) == 0U);
    assert(atomic_load(&m->helper_sentinel[0]) == 1U);

    /* With 1 SMP helper online -> worker_cores reports 2; with 2 helpers online -> Rear/EVF
     * intentionally caps worker_cores at 2 (CPU2 + CPU1, excluding CPU0 straggler) while
     * smp_helpers_online still honestly reports 2 and helper_sentinel[0..2] reports all 3! */
    g_env.smp_online_helpers = 1U;
    g_env.smp_sentinels[0] = 1U;
    g_env.smp_sentinels[1] = 1U;
    g_env.smp_sentinels[2] = 0U;
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->worker_cores) == 2U);
    assert(atomic_load(&m->smp_helpers_online) == 1U);

    g_env.smp_online_helpers = 2U;
    g_env.smp_sentinels[0] = 1U;
    g_env.smp_sentinels[1] = 1U;
    g_env.smp_sentinels[2] = 1U;
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->worker_cores) == 2U);
    assert(atomic_load(&m->smp_helpers_online) == 2U);
    assert(atomic_load(&m->helper_sentinel[0]) == 1U &&
           atomic_load(&m->helper_sentinel[1]) == 1U &&
           atomic_load(&m->helper_sentinel[2]) == 1U);

    free(src1);
    free(src2);
    printf("  PASS (Live->LCD reuse hit/miss, 0 double-grain, split telemetry, 2-core Rear SMP worker_cores=1/2 & helper_sentinel[0..2])\n");
}

/* ============================================================================
 * Suite 10: V71.7-r8 Async XM6 Overlap, Split-Half LUT, Fallback, Still Drain & Hung DMA
 * ============================================================================ */

static uint8_t *g_s10_src[6];
static uint32_t g_s10_enqueued = 0U;
static uint64_t g_s10_stamp = 10000U;
static int g_s10_trigger_still_on_call = 0;

static void s10_enqueue_evf_frame(uint8_t *buf)
{
    _Alignas(8) uint8_t pkt[0x40];
    uint64_t rect = 0U;
    uint64_t st = ++g_s10_stamp;
    build_enqueue_packet(pkt, &rect, 1280U, 852U, 54U, (uintptr_t)buf, (uintptr_t)(buf + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(3U, pkt, &rect, &st, (void *)v71r7_host_stock_complete_cb()) == 1U);
}

static void s10_on_async_begin(void *fs_ptr, uint32_t call_idx)
{
    MockFilmSim *fs = (MockFilmSim *)fs_ptr;
    if (g_s10_trigger_still_on_call > 0 && (int)call_idx == g_s10_trigger_still_on_call) {
        fs->still_capturing = 1;
        return;
    }
    /* Pump next EVF source frame while XM6 Core 0 is in-flight so Frame N+1 overlaps Frame N! */
    if (g_s10_enqueued < 6U) {
        env_advance_ms(4U);
        s10_enqueue_evf_frame(g_s10_src[g_s10_enqueued++]);
    }
}

static void test_suite10_r8_async_xm6_overlap_and_safety(void)
{
    printf("[Suite 10] V71.7-r8 Async XM6 overlap, split-half LUT, fallback, still drain & hung DMA...\n");
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);

    /* 10a. want_xm6_guard = 1 unconditionally: LUT enabled BEFORE HDF still runs 512 MiB spacer! */
    g_env.ws_force_next_straddle = 1;
    g_env.lut_active = 1;
    g_env.lut_gen = 11U;
    v71r7_layer0_notify_lut_changed(11U, 1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated());
    assert(flight_has_event(FX_Z8_FLIGHT_XM6_SPACER)); /* Spacer ran even with HDF=0! */
    assert(g_env.ws_live_count == 1U);

    /* 10b. 6 consecutive EVF frames with LUT + Async XM6 HDF + Grain -> split-half LUT + overlap! */
    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 10U
    };
    fs.async_poll_busy_reads = 14; /* Report XM6 busy so top-half LUT (0..426) overlaps XM6! */
    fs.on_async_begin = s10_on_async_begin;
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .begin_hdf_nv12 = mock_fs_begin_hdf,
        .poll_hdf_done = mock_fs_poll_hdf,
        .finish_hdf_nv12 = mock_fs_finish_hdf,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);

    for (unsigned i = 0U; i < 6U; ++i) {
        g_s10_src[i] = alloc_aligned_512(0x1C2000U);
        fill_source_frame(g_s10_src[i], 1280U, 852U, (uint8_t)(20U + i * 5U), (uint8_t)(80U + i * 4U));
    }
    g_s10_enqueued = 0U;
    g_s10_trigger_still_on_call = 0;

    /* Enqueue initial 2 frames (default source_lag=1 releases gen 1); on_async_begin feeds 3..6! */
    s10_enqueue_evf_frame(g_s10_src[g_s10_enqueued++]);
    s10_enqueue_evf_frame(g_s10_src[g_s10_enqueued++]);

    uint32_t cleans_before = g_env.ws_bank_clean_calls;
    g_env.lut_row_calls = 0U;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    assert(fs.async_in_flight == 0); /* Mandatory drain invariant */
    assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U); /* 0 leaked io_gate refs! */
    assert(atomic_load(&m->grades) == 5U); /* 6 enqueued with source_lag=1 -> 5 graded frames! */
    assert(atomic_load(&m->overlapped_frames) >= 4U);
    assert(fs.async_begin_calls == 5U && fs.async_finish_calls == 5U);
    assert(fs.async_poll_calls >= 4U);

    /* Verify V71.7-r25 3/4-band overlap LUT (0..638) + tail (638..852) executed (2 SMP barriers)! */
    int saw_top = 0, saw_tail = 0;
    for (uint32_t i = 0U; i < g_env.lut_row_calls && i < 32U; ++i) {
        if (g_env.lut_first_rows[i] == 0U && g_env.lut_end_rows[i] == 638U) saw_top = 1;
        if (g_env.lut_first_rows[i] == 638U && g_env.lut_end_rows[i] == 852U) saw_tail = 1;
    }
    assert(saw_top && saw_tail);

    /* Verify workspace bank_uv clean was skipped (5 frames * 3 chunks for 1.04MiB Y = 15 cleans, NOT 25!). */
    assert(g_env.ws_bank_clean_calls - cleans_before == 15U);

    /* Present newest ready EVF bank (Frame 5: src[4], Y=40, UV=96):
     * LUT: Y=(40+10)*2=100, UV=96^0x11=113 -> HDF: Y=95, UV=116 -> Grain: Y=95^3=92! */
    _Alignas(8) uint8_t evf_desc[0x140];
    build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    const uint8_t *puv = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_uv);
    /* Check top half (row 0, row 425) AND bottom half (row 426, row 851) + UV! */
    assert(py[0] == 92U && py[425U * 1280U] == 92U && py[426U * 1280U] == 92U && py[851U * 1280U + 1279U] == 92U);
    assert(puv[0] == 116U && puv[212U * 1280U] == 116U && puv[213U * 1280U] == 116U && puv[425U * 1280U + 1279U] == 116U);

    /* Retire presented bank via stock display + 2 EVF VSyncs */
    assert(v71r7_layer0_set_display_mode(0U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    v71r7_layer0_vsync_hook(3U);
    v71r7_layer0_vsync_hook(3U);
    assert(atomic_load(&m->active_banks_mask) == 0U);
    assert(v71r7_layer0_set_display_mode(1U) == V71R7_L0_OK);

    /* 10c. finish_hdf_nv12 returning 1 (fallback) -> runs synchronous ARM HDF + cleans bank_uv! */
    fs.on_async_begin = NULL;
    fs.async_finish_rc = 1;
    fs.hdf_calls = 0U;
    uint32_t cleans_fb = g_env.ws_bank_clean_calls;
    env_advance_ms(20U);
    /* Gen 6 (g_s10_src[5]) is next to grade under source_lag=1 when gen 7 arrives! */
    fill_source_frame(g_s10_src[5], 1280U, 852U, 30U, 90U);
    s10_enqueue_evf_frame(g_s10_src[0]);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(fs.async_in_flight == 0);
    assert(fs.hdf_calls == 1U && fs.last_hdf_y_dma == 0U && fs.last_hdf_xm6_mode == 1U);
    /* Fallback cleaned BOTH Y (3 chunks) and UV (2 chunks) = 5 workspace bank clean calls! */
    assert(g_env.ws_bank_clean_calls - cleans_fb == 5U);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    /* Frame graded was g_s10_src[5] (Y=30, UV=90) -> LUT Y=80 UV=75 -> ARM HDF Y=75 UV=78 -> Grain Y=72 */
    py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    puv = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_uv);
    assert(py[0] == 72U && puv[0] == 78U);
    assert(v71r7_layer0_set_display_mode(0U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    v71r7_layer0_vsync_hook(3U);
    v71r7_layer0_vsync_hook(3U);
    assert(v71r7_layer0_set_display_mode(1U) == V71R7_L0_OK);

    /* 10d. Mid-flight is_still_capturing while pend.active == 1: MUST drain finish_hdf_nv12,
     * drop io_gate to 0, release banks, and free workspace on next worker_step! */
    fs.async_finish_rc = 0;
    fs.async_begin_calls = 0U;
    fs.async_finish_calls = 0U;
    fs.on_async_begin = s10_on_async_begin;
    g_s10_trigger_still_on_call = 1; /* Trigger still_capturing right after Frame 1 async submit! */
    env_advance_ms(20U);
    s10_enqueue_evf_frame(g_s10_src[1]);
    uint32_t grades_before_still = atomic_load(&m->grades);
    uint32_t rc_still = v71r7_layer0_worker_step();
    assert(rc_still == V71R7_L0_OK || rc_still == V71R7_L0_EMPTY);
    assert(fs.async_begin_calls == 1U && fs.async_finish_calls == 1U && fs.async_in_flight == 0);
    assert(atomic_load(&m->grades) == grades_before_still); /* Aborted cleanly, did not publish! */
    assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_EMPTY);
    assert(!v71r7_layer0_workspace_allocated() && g_env.ws_live_count == 0U);
    fs.still_capturing = 0;
    g_s10_trigger_still_on_call = 0;

    /* 10e. Mid-flight REAR_HUNG_DMA (-2) while pend.active == 1 AND bank_next is active:
     * MUST quarantine pend.bank, free bank_next, drop BOTH io_gate refs, return V71R7_L0_BUSY! */
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK); /* Re-allocate workspace */
    fs.async_finish_rc = -2; /* Hung DMA on finish_hdf_nv12! */
    fs.async_poll_busy_reads = 2; /* Keep XM6 busy at have_source: so bank_next overlaps! */
    fs.on_async_begin = s10_on_async_begin;
    g_s10_enqueued = 2U; /* Feed next frame on begin so BOTH pend.bank and bank_next are live! */
    env_advance_ms(20U);
    s10_enqueue_evf_frame(g_s10_src[0]);
    s10_enqueue_evf_frame(g_s10_src[1]);
    assert(v71r7_layer0_worker_step() == V71R7_L0_BUSY);
    assert(fs.async_in_flight == 0);
    assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U); /* Both io_gate refs dropped! */
    assert(atomic_load(&m->quarantined) == 1U);
    uint32_t qmask = atomic_load(&m->active_banks_mask);
    assert(qmask != 0U && (qmask & (qmask - 1U)) == 0U); /* Exactly 1 quarantined bank (not bank_next!) */

    for (unsigned i = 0U; i < 6U; ++i) {
        free(g_s10_src[i]);
        g_s10_src[i] = NULL;
    }
    printf("  PASS (want_xm6_guard=1, 5 overlapped EVF frames, split-half LUT, UV clean skip, fallback, still drain, hung DMA quarantine)\n");
}

/* ============================================================================
 * Suite 11: V71.7-r8 Fused apply_grain_and_tee_nv12 & Demand-Driven Live Push
 * ============================================================================ */
static void test_suite11_r8_fused_grain_tee_and_live_push(void)
{
    printf("[Suite 11] V71.7-r8 Fused Grain+Live Tee & demand-driven begin/commit/copy_nv12_smp...\n");
    env_reset();
    assert(v71r7_layer0_init() == 0);

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    uint8_t *tee_y = alloc_aligned_512(1024U * 682U);
    uint8_t *tee_uv = alloc_aligned_512(1024U * 341U);
    fill_source_frame(src1, 1024U, 682U, 40U, 100U);
    fill_source_frame(src2, 1024U, 682U, 40U, 100U);

    g_env.live_push_dst_y = tee_y;
    g_env.live_push_dst_uv = tee_uv;
    g_env.live_push_enable = 1;
    g_env.lut_active = 1;
    g_env.lut_gen = 77U;
    v71r7_layer0_notify_lut_changed(77U, 1);

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 4U, .xm6_mode = 0U, .cfg_version = 1U
    };
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    _Alignas(8) uint8_t pkt[0x40], desc[0x140];
    uint64_t rect = 0U, stamp = 11001U;
    build_display_desc(desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);

    /* 11a. Case A1: Grain ON + Live push claimed + apply_grain_and_tee_nv12 -> single fused pass! */
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    assert(fs.grain_tee_calls == 1U && fs.grain_calls == 0U);
    assert(g_env.live_push_begin_calls == 1U && g_env.live_push_commit_ok == 1U);
    assert(g_env.live_push_copy_calls == 0U && g_env.live_push_in_flight == 0);
    assert(g_env.live_push_last_lut_gen == 77U && g_env.live_push_last_hdf_level == 2U);
    /* Verify tee_y got UNGRAINED Y=(40+10)*2-5=95, tee_uv got 100^0x11+3=120, display got GRAINED 95^3=92! */
    assert(tee_y[0] == 95U && tee_y[1024U * 682U - 1U] == 95U);
    assert(tee_uv[0] == 120U && tee_uv[1024U * 341U - 1U] == 120U);
    assert(v71r7_layer0_display_hook(0U, desc) == 1U);
    const uint8_t *disp_y = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(disp_y[0] == 92U);

    /* 11b. Fused bypass (grc == 1) -> MUST commit ok=0 (zero Live push slot/reader leak)! */
    fs.grain_tee_rc = 1;
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(g_env.live_push_commit_abort == 1U && g_env.live_push_in_flight == 0);
    fs.grain_tee_rc = 0;

    /* 11c. Case A2: Legacy apply_grain_and_tee_nv12 == NULL -> copy_nv12_smp BEFORE grain! */
    wops.apply_grain_and_tee_nv12 = NULL;
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    memset(tee_y, 0, 1024U * 682U);
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(g_env.live_push_copy_calls == 1U && g_env.live_push_commit_ok == 2U);
    assert(fs.grain_calls == 1U && g_env.live_push_in_flight == 0);
    assert(tee_y[0] == 95U); /* Pre-grain Y copied BEFORE grain! */

    /* 11d. Demand-driven skip: begin_layer0_push returns 0 -> 0 copy, 0 commit, grain runs directly! */
    wops.apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee;
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    g_env.live_push_enable = 0;
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(g_env.live_push_copy_calls == 1U && g_env.live_push_commit_ok == 2U);
    assert(fs.grain_calls == 2U && fs.grain_tee_calls == 2U); /* Used apply_grain_nv12! */

    /* 11e. Case B: Grain OFF + Live push claimed -> copy_nv12_smp + commit ok=1, 0 grain calls! */
    fs.state.zf_intensity = 0U;
    g_env.live_push_enable = 1;
    memset(tee_y, 0, 1024U * 682U);
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(g_env.live_push_copy_calls == 2U && g_env.live_push_commit_ok == 3U);
    assert(fs.grain_calls == 2U && fs.grain_tee_calls == 2U && g_env.live_push_in_flight == 0);
    assert(tee_y[0] == 95U);

    free(src1);
    free(src2);
    free(tee_y);
    free(tee_uv);
    printf("  PASS (fused grain+tee 0 double-grain, bypass ok=0 leak-free, demand-driven skip, Grain-OFF copy)\n");
}

/* ============================================================================
 * Suite 12: V71.7-r8 Start-of-Frame EVF Pacing & 30 fps <-> 60 fps Hysteresis
 * ============================================================================ */

static int g_s12_bump_vsync_during_lut = 0;

static void s12_on_lut_done(uint32_t first_row, uint32_t end_row)
{
    (void)first_row; (void)end_row;
    if (g_s12_bump_vsync_during_lut) {
        /* Simulate a VSync arriving mid-frame (e.g. 18 ms frame crossing 16.67 ms boundary!) */
        g_s12_bump_vsync_during_lut = 0;
        v71r7_layer0_vsync_hook(3U);
    }
}

static uint32_t g_stop_after_sleeps = 0U;

static void on_sleep_stop_fast(uint32_t ms, uint32_t idx)
{
    (void)ms;
    if (g_stop_after_sleeps > 0U && idx >= g_stop_after_sleeps) {
        g_env.sleep_return_err = 1;
    }
}

/* Helper: run one short worker_step (stops after <= 2 sleeps instead of waiting 40 ms / 1950 ms!). */
static uint32_t step_bounded(uint32_t max_sleeps)
{
    g_env.sleep_calls = 0U;
    g_env.sleep_return_err = 0;
    g_stop_after_sleeps = max_sleeps;
    g_env.on_sleep = on_sleep_stop_fast;
    uint32_t rc = v71r7_layer0_worker_step();
    g_env.on_sleep = NULL;
    g_stop_after_sleeps = 0U;
    g_env.sleep_return_err = 0;
    return rc;
}

/* Helper: pump one exact EVF throughput window of target_ms duration (n_src frames arrived,
 * worker grades n_grade frames + display_hook presents them, then advances to start_ms +
 * target_ms and triggers evf_eval_delivery_pacing). */
static void pump_evf_window_ms(uint8_t *src, uint8_t evf_desc[0x140],
                               uint32_t n_src, uint32_t n_grade, uint32_t target_ms)
{
    uint64_t start_ms = g_env.tick / (g_env.freq / 1000U);
    uint32_t span_ms = (target_ms > 20U) ? (target_ms - 20U) : target_ms;
    for (uint32_t i = 0U; i < n_src; ++i) {
        uint64_t want_ms = start_ms + ((uint64_t)(i + 1U) * span_ms) / (n_src ? n_src : 1U);
        uint64_t cur_ms = g_env.tick / (g_env.freq / 1000U);
        if (cur_ms < want_ms) {
            env_advance_ms(want_ms - cur_ms);
        }
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src);
        if (n_src > 0U &&
            ((uint64_t)(i + 1U) * n_grade) / n_src > ((uint64_t)i * n_grade) / n_src) {
            assert(step_bounded(1U) == V71R7_L0_OK);
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        }
    }
    uint64_t cur_ms = g_env.tick / (g_env.freq / 1000U);
    if (cur_ms < start_ms + target_ms) {
        env_advance_ms((start_ms + target_ms) - cur_ms);
    }
    assert(step_bounded(1U) == V71R7_L0_OK);
}

static void pump_evf_delivery_window(uint8_t *src, uint8_t evf_desc[0x140],
                                     uint32_t n_src, uint32_t n_disp, uint32_t ignored_ms)
{
    (void)ignored_ms;
    pump_evf_window_ms(src, evf_desc, n_src, n_disp, 502U);
}

static void test_suite12_r8_evf_start_vsync_pacing_and_hysteresis(void)
{
    printf("[Suite 12] V71.7-r11 Start-of-frame EVF pacing (exact 2 VSyncs) & delivery-based 30<->60 hysteresis...\n");
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);

    g_env.lut_active = 1;
    g_env.lut_gen = 12U;
    g_env.on_lut_done = s12_on_lut_done;
    v71r7_layer0_notify_lut_changed(12U, 1);
    assert(step_bounded(1U) == V71R7_L0_OK);

    uint8_t *src = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src, 1280U, 852U, 40U, 128U);
    _Alignas(8) uint8_t evf_desc[0x140];
    build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

    /* Pump EVF VSync to seq=10 */
    for (int i = 0; i < 10; ++i) {
        v71r7_layer0_vsync_hook(3U);
    }
    assert(atomic_load(&m->evf_vsync_seq) == 10U);

    /* 12a. Start-of-frame pacing bug fix: with live_independent_active=1 and a frame that
     * starts at ev_seq=10 and crosses VSync 11 mid-frame, last_evf_paced_vsync MUST record 10
     * (NOT 11!) so next frame is held at ev_seq=11 and released immediately at ev_seq=12! */
    g_env.live_independent_active = 1;
    g_env.lut_cost_us = 18000U;
    g_s12_bump_vsync_during_lut = 1;
    s10_enqueue_evf_frame(src);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 1U);
    assert(atomic_load(&m->evf_vsync_seq) == 11U);

    /* Enqueue Frame 2 while still at ev_seq=11: MUST wait (11 - 10 = 1 < 2)! */
    g_env.lut_cost_us = 1000U;
    s10_enqueue_evf_frame(src);
    assert(step_bounded(2U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 1U); /* Held at ev_seq=11! */

    /* Now advance ONE VSync to ev_seq=12 (12 - 10 == 2 >= 2!): Frame 2 MUST grade immediately! */
    v71r7_layer0_vsync_hook(3U);
    assert(atomic_load(&m->evf_vsync_seq) == 12U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 2U); /* Exact 2-VSync = 30.00 fps lock! */

    /* 12b. Delivery-based 30<->60 hysteresis & route-switch reset (live_independent_active = 0): */
    g_env.live_independent_active = 0;
    env_set_route_lcd();
    assert(step_bounded(1U) == V71R7_L0_OK);
    env_set_route_evf();
    assert(step_bounded(1U) == V71R7_L0_OK); /* Initializes delivery window on EVF */

    /* Seed 1 lead frame so source_lag=1 grades every subsequent frame. */
    s10_enqueue_evf_frame(src);

    /* 4 consecutive 0.5 s windows with 30 src and only 22 presented (missed=8 >= 7, dwell >= 2.0 s)
     * -> enters Mode 1 (evf_pace_30 == 1)! */
    g_env.lut_cost_us = 1000U;
    uint8_t p30 = 0U;
    uint32_t switches = 0U, skips = 0U;
    for (int w = 0; w < 3; ++w) {
        pump_evf_delivery_window(src, evf_desc, 30U, 22U, 17U);
        v71r7_host_test_get_r11_state(&p30, NULL, &skips, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 0U && switches == 0U); /* Needs 4 consecutive windows + >= 2.0 s dwell */
    }
    pump_evf_delivery_window(src, evf_desc, 30U, 22U, 17U);
    v71r7_host_test_get_r11_state(&p30, NULL, &skips, &switches, NULL, NULL, NULL, NULL);
    assert(p30 == 1U && switches == 1U);

    /* Verify +1 VSync is held by Mode 1 and increments evf_pace_skips! */
    uint32_t g_held = atomic_load(&m->grades);
    uint32_t skips0 = skips;
    env_advance_ms(16U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(2U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == g_held);
    v71r7_host_test_get_r11_state(&p30, NULL, &skips, &switches, NULL, NULL, NULL, NULL);
    assert(p30 == 1U && skips == skips0 + 1U);

    /* Dwell >= 2.0 s in Mode 1 -> enters Mode 2 (probe60), 200 ms warmup + 1.0 s clean -> Mode 0! */
    for (int w = 0; w < 3; ++w) {
        pump_evf_delivery_window(src, evf_desc, 30U, 15U, 17U);
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        assert(p30 == 1U);
    }
    pump_evf_delivery_window(src, evf_desc, 30U, 15U, 17U); /* >= 2.0 s dwell -> Mode 2 (probe60)! */
    v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
    assert(p30 == 2U && switches == 2U);

    /* 200 ms warmup + unthrottled 1.0 s probe60 window with full delivery (missed=0 <= 3) -> Mode 0! */
    pump_evf_window_ms(src, evf_desc, 12U, 12U, 202U);
    pump_evf_window_ms(src, evf_desc, 60U, 60U, 1002U);
    v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
    assert(p30 == 0U && switches == 3U);

    /* Immediately after promotion, +1 VSync grades cleanly at 60 fps! */
    uint32_t g_open = atomic_load(&m->grades);
    env_advance_ms(16U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == g_open + 1U);

    free(src);
    printf("  PASS (exact 2-VSync 30.00 fps lock, delivery-based Mode 0->1->probe60->0, route reset)\n");
}

/* ============================================================================
 * Suite 13: V71.7-r9 3-Core SMP Copy, Zero-Bypass EVF Pacing, Pure-CPU EMA
 *           Anti-Self-Lock, 60 Hz Fast-Yield & LCD No-LUT Reverse Feed
 * ============================================================================ */

static uint8_t *g_s13_src = NULL;
static int      g_s13_feed_on_yield_idx = 0;

static void s13_on_sleep_feed_source(uint32_t ms, uint32_t idx)
{
    if (ms == 0U && g_s13_feed_on_yield_idx > 0 && (int)idx == g_s13_feed_on_yield_idx && g_s13_src) {
        g_s13_feed_on_yield_idx = 0;
        s10_enqueue_evf_frame(g_s13_src);
    }
}

static void test_suite13_r9_smp_copy_pacing_yield_and_lcd_reverse_feed(void)
{
    printf("[Suite 13] V71.7-r11 SMP copy, aligned/unaligned spot check, EVF pace30 no-bypass + async XM6 ON, fast-yield & LCD No-LUT feed...\n");

    /* 13a. spot_matches_row_range aligned (1280), unaligned (+1), and width=24 (width%16!=0) */
    {
        uint8_t *raw_buf = alloc_aligned_512(1280U * 64U);
        uint8_t *stg_buf = alloc_aligned_512(1280U * 64U + 16U);
        for (size_t i = 0U; i < 1280U * 64U; ++i) {
            raw_buf[i] = (uint8_t)((i * 37U + 11U) & 0xFFU);
        }
        memcpy(stg_buf, raw_buf, 1280U * 64U);
        unsigned bad = 999U;
        assert(v71r7_host_test_spot_matches((uintptr_t)raw_buf, stg_buf, 0U, 64U, 64U, 1280U, 0x1234U, &bad) == 1);
        stg_buf[63U * 1280U + 1279U] ^= 1U;
        assert(v71r7_host_test_spot_matches((uintptr_t)raw_buf, stg_buf, 0U, 64U, 64U, 1280U, 0x1234U, &bad) == 0);
        assert(bad == 63U);

        /* Unaligned stage (+1 byte): must use memcpy fallback with 0 UBSan errors */
        memcpy(stg_buf + 1U, raw_buf, 1280U * 64U);
        assert(v71r7_host_test_spot_matches((uintptr_t)raw_buf, stg_buf + 1U, 0U, 64U, 64U, 1280U, 0x5678U, &bad) == 1);
        stg_buf[1U + 0U] ^= 1U;
        assert(v71r7_host_test_spot_matches((uintptr_t)raw_buf, stg_buf + 1U, 0U, 64U, 64U, 1280U, 0x5678U, &bad) == 0);
        assert(bad == 0U);

        /* Aligned stage with width=24 (width/2=12 not 8B-aligned): fallback safe under UBSan! */
        uint8_t *raw24 = alloc_aligned_512(24U * 8U);
        uint8_t *stg24 = alloc_aligned_512(24U * 8U);
        for (size_t i = 0U; i < 24U * 8U; ++i) {
            raw24[i] = (uint8_t)(i + 3U);
        }
        memcpy(stg24, raw24, 24U * 8U);
        assert(v71r7_host_test_spot_matches((uintptr_t)raw24, stg24, 0U, 8U, 8U, 24U, 0U, &bad) == 1);
        stg24[7U * 24U + 16U] ^= 0x80U;
        assert(v71r7_host_test_spot_matches((uintptr_t)raw24, stg24, 0U, 8U, 8U, 24U, 0U, &bad) == 0);
        assert(bad == 7U);

        free(raw_buf);
        free(stg_buf);
        free(raw24);
        free(stg24);
    }

    /* 13b. v71r7_copy_plane_smp integration: use_smp=1 normally, use_smp=0 when Still frame lease held,
     * and scalar IMAGE_COPY fallback when neon_allowed=0; plus 3-core worker_cores in No-LUT mode! */
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.smp_online_helpers = 2U;

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
    };
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .begin_hdf_nv12 = mock_fs_begin_hdf,
        .poll_hdf_done = mock_fs_poll_hdf,
        .finish_hdf_nv12 = mock_fs_finish_hdf,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    uint8_t *src = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src, 1280U, 852U, 44U, 112U);
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

    /* Normal EVF No-LUT frame: copy_band calls v71r7_copy_plane_smp(do_dc_ivac=3 [stnp], use_smp=1) & worker_cores==2 */
    g_env.copy_smp_calls = 0U;
    s10_enqueue_evf_frame(src);
    s10_enqueue_evf_frame(src);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(g_env.copy_smp_calls >= 3U); /* 852Y in 432+420 + 426UV in 426 = 3 bands */
    assert(g_env.copy_smp_last_width == 1280U && g_env.copy_smp_last_do_dc_ivac == 3);
    assert(g_env.copy_smp_last_use_smp == 1);
    assert(atomic_load(&m->worker_cores) == 2U);
    assert(atomic_load(&m->smp_helpers_online) == 2U);

    /* With Still JPEG frame lease held: use_smp MUST drop to 0 & worker_cores == 1! */
    FxZ8LutIoGate *gate = v71r7_io_gate();
    uint32_t ep = fx_z8_lut_io_epoch(gate);
    assert(fx_z8_lut_frame_take(gate, ep) == 1);
    g_env.copy_smp_calls = 0U;
    env_advance_ms(20U);
    s10_enqueue_evf_frame(src);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(g_env.copy_smp_calls >= 3U && g_env.copy_smp_last_use_smp == 0);
    assert(atomic_load(&m->worker_cores) == 1U);
    fx_z8_lut_frame_drop(gate);

    /* With neon_allowed == 0: copy_band falls back to IMAGE_COPY (0 copy_smp_calls)! */
    g_env.neon_allowed = 0;
    g_env.copy_smp_calls = 0U;
    env_advance_ms(20U);
    s10_enqueue_evf_frame(src);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(g_env.copy_smp_calls == 0U);
    g_env.neon_allowed = 1;

    /* 13c. EVF evf_pace_30 = 1 ZERO BYPASS + Async XM6 KEPT ENABLED in Mode 1 + Probe60 Recovery! */
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 13U;
    v71r7_layer0_notify_lut_changed(13U, 1);

    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
    };
    fs.async_begin_cost_us = 400U;
    fs.async_finish_cost_us = 200U;
    fs.grain_cost_us = 1500U;
    wops.ctx = &fs;
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(step_bounded(1U) == V71R7_L0_OK);

    _Alignas(8) uint8_t evf_desc[0x140];
    build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
    m = v71r7_layer0_metrics_ptr();
    for (int i = 0; i < 10; ++i) {
        v71r7_layer0_vsync_hook(3U);
    }
    s10_enqueue_evf_frame(src); /* Seed lead frame for source_lag=1 */

    /* Drive 4 consecutive missed 0.5 s windows (30 src, 22 disp, missed=8 >= 7) -> engages Mode 1 (evf_pace_30=1)! */
    g_env.lut_cost_us = 1000U;
    for (int w = 0; w < 4; ++w) {
        pump_evf_delivery_window(src, evf_desc, 30U, 22U, 17U);
    }
    uint8_t p30 = 0U;
    uint32_t ema_us = 0U, skips = 0U;
    v71r7_host_test_get_r11_state(&p30, &ema_us, &skips, NULL, NULL, NULL, NULL, NULL);
    assert(p30 == 1U && ema_us > 0U);

    /* Zero bypass at +1 VSync while Mode 1 locked: */
    uint32_t locked_grades = atomic_load(&m->grades);
    uint32_t skips_before = skips;
    env_advance_ms(16U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(2U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == locked_grades); /* Held cleanly at +1 VSync! */
    v71r7_host_test_get_r11_state(&p30, NULL, &skips, NULL, NULL, NULL, NULL, NULL);
    assert(skips == skips_before + 1U);

    /* Advance 1 more VSync (+2 VSyncs total): grades IMMEDIATELY AND keeps Async XM6 ON in Mode 1! */
    uint32_t async_beg_before = fs.async_begin_calls;
    env_advance_ms(16U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == locked_grades + 1U);
    assert(fs.async_begin_calls == async_beg_before + 1U); /* Async XM6 kept ON in 30 mode! */

    /* Dwell >= 2.0 s -> probe60 -> 200 ms warmup + clean 1.0 s trial unlocks Mode 0 (60.00 fps)! */
    for (int w = 0; w < 4; ++w) {
        pump_evf_delivery_window(src, evf_desc, 30U, 15U, 17U);
    }
    v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    assert(p30 == 2U); /* Entered probe60 */
    pump_evf_window_ms(src, evf_desc, 12U, 12U, 202U);
    pump_evf_window_ms(src, evf_desc, 60U, 60U, 1002U);
    v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    assert(p30 == 0U); /* Unlocked 60 fps! */

    /* Verify +1 VSync grades IMMEDIATELY (60.00 fps)! */
    uint32_t g_pre60 = atomic_load(&m->grades);
    env_advance_ms(16U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == g_pre60 + 1U);

    /* 13d. EVF 60 Hz wait_no_source < 2500 us SLEEP_MS(0U) fast-yield & 15 fps SLEEP_MS(1U) fallback! */
    g_env.yield_calls = 0U;
    g_env.sleep_ms1_calls = 0U;
    g_env.sleep_calls = 0U;
    g_env.lut_cost_us = 1000U;
    fs.async_finish_cost_us = 500U;
    g_s13_src = src;
    g_s13_feed_on_yield_idx = 2; /* Arrive 500 us into wait_no_source! */
    g_env.on_sleep = s13_on_sleep_feed_source;
    uint32_t before_yield_grades = atomic_load(&m->grades);
    /* Wait for source via SLEEP_MS(0U), grade 1 frame, then idle-out into SLEEP_MS(1U) */
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    g_env.on_sleep = NULL;
    assert(atomic_load(&m->grades) == before_yield_grades + 1U);
    assert(g_env.yield_calls >= 12U); /* >=2 before frame arrival + 10 (2500 us) before idle sleep */
    assert(g_env.sleep_ms1_calls > 0U); /* Fell back cleanly to SLEEP_MS(1U) after 2500 us! */

    /* Verify strict 0 SLEEP_MS(1U) before source arrival when burst stops right after frame grades: */
    g_env.yield_calls = 0U;
    g_env.sleep_ms1_calls = 0U;
    g_env.sleep_calls = 0U;
    g_s13_feed_on_yield_idx = 2;
    g_env.on_sleep = s13_on_sleep_feed_source;
    /* Stop right after frame grades via still_capturing on async_begin */
    fs.on_async_begin = s10_on_async_begin;
    g_s10_trigger_still_on_call = (int)fs.async_begin_calls + 1;
    (void)v71r7_layer0_worker_step();
    g_env.on_sleep = NULL;
    fs.on_async_begin = NULL;
    g_s10_trigger_still_on_call = 0;
    fs.still_capturing = 0;
    assert(g_env.yield_calls == 2U && g_env.sleep_ms1_calls == 0U); /* Zero 1.88 ms tick overshoot! */

    /* 13e. LCD No-LUT unified onto Layer0->Live reverse feed (skips legacy Live->LCD reuse)! */
    env_reset();
    env_set_route_lcd();
    assert(v71r7_layer0_init() == 0);

    uint8_t *tee_y = alloc_aligned_512(1024U * 682U);
    uint8_t *tee_uv = alloc_aligned_512(1024U * 341U);
    g_env.lut_active = 0; /* LCD No-LUT! */
    g_env.live_reuse_enable = 1; /* Legacy Live->LCD buffer available, MUST be skipped! */
    g_env.live_reuse_seq = 1U;
    g_env.live_reuse_stages = V71R7_L0_STAGE_HDF;
    g_env.live_push_enable = 1;
    g_env.live_push_dst_y = tee_y;
    g_env.live_push_dst_uv = tee_uv;

    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
    };
    wops = (V71r7WysiwygOps){
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    uint8_t *lcd1 = alloc_aligned_512(0x1C2000U);
    uint8_t *lcd2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(lcd1, 1024U, 682U, 60U, 128U);
    fill_source_frame(lcd2, 1024U, 682U, 64U, 128U);
    _Alignas(8) uint8_t pkt[0x40];
    uint64_t rect = 0U, stamp = 13001U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)lcd1, (uintptr_t)(lcd1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)lcd2, (uintptr_t)(lcd2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);

    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    m = v71r7_layer0_metrics_ptr();
    assert(g_env.live_reuse_calls == 0U); /* Legacy Live->LCD forward reuse skipped! */
    assert(atomic_load(&m->live_reuse_hits) == 0U);
    assert(fs.hdf_calls == 1U && fs.grain_tee_calls == 1U);
    assert(g_env.live_push_begin_calls == 1U && g_env.live_push_commit_ok == 1U);
    assert(g_env.live_push_last_lut_gen == 0U && g_env.live_push_last_hdf_level == 2U);
    assert(tee_y[0] == 55U); /* 60 - 5 (HDF), ungrained for Live! */

    g_s13_src = NULL;
    free(src);
    free(lcd1);
    free(lcd2);
    free(tee_y);
    free(tee_uv);
    printf("  PASS (spot aligned/unaligned, copy_plane_smp, pace30 0-bypass+async XM6 ON, probe60 unlock, 60Hz yield, LCD No-LUT reverse feed)\n");
}

/* ============================================================================
 * Suite 14: V71.7-r10 Dual-Event EVF Async Poll (evf_wait_pend_or_source),
 *           Zero-Lag Default + Tear-Guard 0->1 Fallback & 6/6 Hysteresis
 * ============================================================================ */

static MockFilmSim *g_s14_fs = NULL;
static uint8_t     *g_s14_src1 = NULL;
static uint8_t     *g_s14_src2 = NULL;
static uint32_t     g_s14_target_grades = 0U;
static int          g_s14_mode = 0; /* 1=Case A, 2=Case B, 3=Case C1 still, 4=Case C2 suspend */
static int          g_s14_fed_second = 0;

static void s14_on_async_begin_case_a(void *fs_ptr, uint32_t call_idx)
{
    (void)call_idx;
    MockFilmSim *fs = (MockFilmSim *)fs_ptr;
    /* Entry poll + 2 post-yield polls return 0; 3rd post-yield poll flips 1! */
    fs->async_poll_busy_reads = 3;
}

static void s14_on_sleep(uint32_t ms, uint32_t idx)
{
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    uint32_t g = m ? atomic_load(&m->grades) : 0U;
    if (g_s14_mode == 1) {
        /* Case A: XM6 finishes on 3rd yield BEFORE source N+1 arrives. */
        if (ms == 0U && g_s14_fs && g_s14_fs->async_in_flight) {
            /* Advance mock clock +2000 us per yield -> 3 yields = 6.75 ms XM6 run -> >17 ms wall! */
            env_advance_us(2000U);
            return;
        }
        if (ms == 0U && g < g_s14_target_grades) {
            v71r7_layer0_vsync_hook(3U);
            s10_enqueue_evf_frame((g & 1U) ? g_s14_src2 : g_s14_src1);
            return;
        }
        if (ms == 0U && g >= g_s14_target_grades) {
            g_env.sleep_return_err = 1; /* Stop cleanly right after target frames publish (0 SLEEP_MS(1)) */
        }
    } else if (g_s14_mode == 2) {
        /* Case B: Source N+1 arrives on 2nd yield WHILE poll_hdf_done == 0 -> SOURCE_READY overlap! */
        if (ms == 0U && !g_s14_fed_second && idx == 2U) {
            g_s14_fed_second = 1;
            s10_enqueue_evf_frame(g_s14_src1);
            return;
        }
        if (ms == 0U && g >= g_s14_target_grades) {
            g_env.sleep_return_err = 1;
        }
    } else if (g_s14_mode == 3) {
        /* Case C1: still_capturing fires on 2nd yield inside evf_wait_pend_or_source! */
        if (ms == 0U && idx == 2U && g_s14_fs) {
            g_s14_fs->still_capturing = 1;
        }
    } else if (g_s14_mode == 4) {
        /* Case C2: pool_suspended fires on 2nd yield inside evf_wait_pend_or_source! */
        if (ms == 0U && idx == 2U) {
            v71r7_anchor()->flags |= V71R7_ANCHOR_FLAG_POOL_SUSPENDED;
        }
    }
}

static void test_suite14_r10_evf_dual_poll_zero_lag_and_hysteresis(void)
{
    printf("[Suite 14] V71.7-r11 Dual-event EVF async poll (Cases A/B/C), default source_lag=1 + 1st-mismatch fallback & honest EMA...\n");

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    g_s14_src1 = src1;
    g_s14_src2 = src2;

    /* --- 14a. evf_wait_pend_or_source Case A: XM6 finishes on 3rd yield BEFORE source N+1 ->
     *          0 SLEEP_MS(1U) overshoot AND evf_pace_30 stays 0 despite >17 ms wall-clock! --- */
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 14U;
    v71r7_layer0_notify_lut_changed(14U, 1);

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
    };
    fs.async_begin_cost_us = 400U;
    fs.async_finish_cost_us = 100U; /* XM6 already finished -> 0 ms wait! */
    fs.grain_cost_us = 2200U;
    fs.on_async_begin = s14_on_async_begin_case_a;
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .begin_hdf_nv12 = mock_fs_begin_hdf,
        .poll_hdf_done = mock_fs_poll_hdf,
        .finish_hdf_nv12 = mock_fs_finish_hdf,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    fill_source_frame(src1, 1280U, 852U, 24U, 88U);
    fill_source_frame(src2, 1280U, 852U, 34U, 96U);
    for (int i = 0; i < 10; ++i) {
        v71r7_layer0_vsync_hook(3U);
    }

    /* CPU = copy 2500 + LUT 5500 + begin 400 + grain 2200 + margin 600 = 11.2 ms (< 15.5 ms),
     * XM6 wait = 3 yields * 2250 us = 6.75 ms -> wall-clock frame_us = ~17.45 ms (> 16.5 ms)!
     * Run 6 consecutive Case A frames (+1 VSync each): every frame drains immediately on 3rd
     * yield with ZERO SLEEP_MS(1U) calls, and evf_pace_30 stays 0 despite >17 ms wall-clock! */
    g_env.copy_smp_cost_us = 833U; /* 3 bands * 833 us = ~2.5 ms */
    g_env.lut_cost_us = 5500U;
    g_env.sleep_ms1_calls = 0U;
    g_s14_fs = &fs;
    g_s14_mode = 1;
    s10_enqueue_evf_frame(src1); /* Seed 1 lead frame for default source_lag=1 */
    for (uint32_t f = 0U; f < 6U; ++f) {
        g_env.yield_calls = 0U;
        g_env.sleep_calls = 0U;
        g_env.sleep_return_err = 0;
        g_s14_target_grades = f + 1U;
        g_env.on_sleep = s14_on_sleep;
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame((f & 1U) ? src2 : src1);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        g_env.on_sleep = NULL;
        g_env.sleep_return_err = 0;
        assert(atomic_load(&m->grades) == f + 1U);
        assert(g_env.yield_calls == 4U); /* Exact 3 XM6 wait yields + 1 exit yield! */
    }

    assert(fs.async_in_flight == 0);
    assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U);
    assert(atomic_load(&m->grades) == 6U);
    assert(atomic_load(&m->overlapped_frames) == 0U); /* XM6 finished before source N+1 every time */
    assert(g_env.sleep_ms1_calls == 0U);              /* ZERO dly_tsk(1) overshoot across all 6 frames! */
    assert(atomic_load(&m->frame_us) >= 17000U);      /* Honest wall-clock > 16.5 ms */

    /* Prove evf_pace_30 stayed 0 across all 6 >17ms frames: +1 VSync grades Frame 7 IMMEDIATELY! */
    g_s14_target_grades = 7U;
    g_env.yield_calls = 0U;
    g_env.sleep_calls = 0U;
    g_env.sleep_return_err = 0;
    g_env.on_sleep = s14_on_sleep;
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    g_env.on_sleep = NULL;
    g_env.sleep_return_err = 0;
    assert(atomic_load(&m->grades) == 7U);
    assert(g_env.sleep_ms1_calls == 0U);
    assert(g_env.yield_calls == 4U);

    /* --- 14b. evf_wait_pend_or_source Case B: source N+1 arrives on 2nd yield WHILE poll_hdf_done==0 ->
     *          returns SOURCE_READY, overlaps copy(N+1) + top-half LUT(N+1) with XM6(N)! --- */
    g_env.copy_smp_cost_us = 0U;
    g_env.lut_cost_us = 1000U;
    fs.grain_cost_us = 500U;
    fs.on_async_begin = NULL;
    fs.async_poll_busy_reads = 10; /* Stays busy across yields AND top-half LUT overlap! */
    g_env.lut_row_calls = 0U;
    g_env.yield_calls = 0U;
    g_env.sleep_ms1_calls = 0U;
    g_env.sleep_calls = 0U;
    g_s14_fed_second = 0;
    g_s14_mode = 2;
    uint32_t grades_b0 = atomic_load(&m->grades);
    uint32_t ov_b0 = atomic_load(&m->overlapped_frames);
    g_s14_target_grades = grades_b0 + 2U;
    g_env.on_sleep = s14_on_sleep;

    fill_source_frame(src1, 1280U, 852U, 20U, 80U);
    fill_source_frame(src2, 1280U, 852U, 30U, 90U);
    /* Under source_lag=1, gen 8 (src1) is ready when gen 9 (src2) arrives; on 2nd yield gen 10 (src1)
     * arrives and releases gen 9 (src2) to overlap XM6(gen 8)! */
    s10_enqueue_evf_frame(src2);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    g_env.on_sleep = NULL;
    g_env.sleep_return_err = 0;

    assert(fs.async_in_flight == 0);
    assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U);
    assert(atomic_load(&m->grades) == grades_b0 + 2U);
    assert(atomic_load(&m->overlapped_frames) == ov_b0 + 1U); /* Overlap recovered! */
    assert(g_env.sleep_ms1_calls == 0U);
    int saw_top = 0, saw_tail = 0;
    for (uint32_t i = 0U; i < g_env.lut_row_calls && i < 32U; ++i) {
        if (g_env.lut_first_rows[i] == 0U && g_env.lut_end_rows[i] == 638U) saw_top = 1;
        if (g_env.lut_first_rows[i] == 638U && g_env.lut_end_rows[i] == 852U) saw_tail = 1;
    }
    assert(saw_top && saw_tail);
    /* Verify Frame 2 (src2: Y=30, UV=90 -> LUT 80/75 -> HDF 75/78 -> Grain 72/78) */
    _Alignas(8) uint8_t evf_desc[0x140];
    build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    const uint8_t *puv = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_uv);
    assert(py[0] == 72U && py[426U * 1280U] == 72U && puv[0] == 78U);
    assert(v71r7_layer0_set_display_mode(0U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    v71r7_layer0_vsync_hook(3U);
    v71r7_layer0_vsync_hook(3U);
    assert(v71r7_layer0_set_display_mode(1U) == V71R7_L0_OK);

    /* --- 14c. evf_wait_pend_or_source Case C1 (still_capturing) & Case C2 (pool_suspended) --- */
    fs.async_poll_busy_reads = 100;
    g_env.yield_calls = 0U;
    g_env.sleep_ms1_calls = 0U;
    g_env.sleep_calls = 0U;
    g_s14_mode = 3; /* Sets fs.still_capturing = 1 on 2nd yield */
    g_env.on_sleep = s14_on_sleep;
    uint32_t grades_c1 = atomic_load(&m->grades);
    s10_enqueue_evf_frame(src1);
    uint32_t rc_c1 = v71r7_layer0_worker_step();
    g_env.on_sleep = NULL;
    assert(rc_c1 == V71R7_L0_OK || rc_c1 == V71R7_L0_EMPTY);
    assert(g_env.yield_calls == 2U && g_env.sleep_ms1_calls == 0U);
    assert(fs.async_in_flight == 0);
    assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U);
    assert(atomic_load(&m->grades) == grades_c1);
    fs.still_capturing = 0;

    fs.async_poll_busy_reads = 100;
    g_env.yield_calls = 0U;
    g_env.sleep_ms1_calls = 0U;
    g_env.sleep_calls = 0U;
    g_s14_mode = 4; /* Sets V71R7_ANCHOR_FLAG_POOL_SUSPENDED on 2nd yield */
    g_env.on_sleep = s14_on_sleep;
    uint32_t grades_c2 = atomic_load(&m->grades);
    /* Case C1's V71R7_L0_EMPTY abort advanced last_tried_gen == head; enqueue 2 frames for lag=1. */
    s10_enqueue_evf_frame(src1);
    s10_enqueue_evf_frame(src2);
    uint32_t rc_c2 = v71r7_layer0_worker_step();
    g_env.on_sleep = NULL;
    assert(rc_c2 == V71R7_L0_EMPTY);
    assert(g_env.yield_calls == 2U && g_env.sleep_ms1_calls == 0U);
    assert(fs.async_in_flight == 0);
    assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U);
    assert(atomic_load(&m->grades) == grades_c2);
    v71r7_anchor()->flags &= ~V71R7_ANCHOR_FLAG_POOL_SUSPENDED;
    g_s14_fs = NULL;
    g_s14_mode = 0;

    /* --- 14d. Default source_lag=1, explicit source_lag=0 happy path + 1st-mismatch 0->1 fallback --- */
    env_reset();
    env_set_route_lcd();
    assert(v71r7_layer0_init() == 0);
    m = v71r7_layer0_metrics_ptr();
    assert(atomic_load(&m->source_lag) == 1U); /* V71.7-r11 tear-free default! */
    assert(v71r7_layer0_set_source_lag(0U) == V71R7_L0_OK);
    assert(atomic_load(&m->source_lag) == 0U);

    g_env.lut_active = 1;
    g_env.lut_gen = 15U;
    v71r7_layer0_notify_lut_changed(15U, 1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

    fill_source_frame(src1, 1024U, 682U, 40U, 100U);
    fill_source_frame(src2, 1024U, 682U, 55U, 110U);
    _Alignas(8) uint8_t pkt[0x40], lcd_desc[0x140];
    uint64_t rect = 0U, stamp = 14001U;
    build_display_desc(lcd_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);

    /* Happy path: SINGLE frame graded IMMEDIATELY with explicit source_lag==0! */
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 1U);
    assert(atomic_load(&m->source_lag) == 0U);
    assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
    py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(py[0] == 100U); /* (40 + 10) * 2 = 100 */

    /* VERY FIRST spot mismatch (Y): immediately falls back source_lag 0 -> 1! */
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    g_env.corrupt_after_copy_ptr = src1 + 0;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->mismatch_y) == 1U && atomic_load(&m->mismatch_uv) == 0U);
    assert(atomic_load(&m->source_lag) == 1U); /* Instant 1st-mismatch fallback! */

    /* Verify active source_lag==1 holds back 1 frame and grades it on the 2nd frame! */
    fill_source_frame(src1, 1024U, 682U, 45U, 100U);
    fill_source_frame(src2, 1024U, 682U, 55U, 110U);
    env_advance_ms(20U);
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 1U); /* Held back by auto source_lag=1! */

    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 2U);
    assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
    py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(py[0] == 110U); /* Graded src1 (45+10)*2=110, NOT src2 (55+10)*2=130! */

    /* --- 14e. Diagnostic EVF EMA updates honestly without false EMA-only 30-lock when delivery is healthy --- */
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 16U;
    v71r7_layer0_notify_lut_changed(16U, 1);
    assert(step_bounded(1U) == V71R7_L0_OK);
    m = v71r7_layer0_metrics_ptr();
    fill_source_frame(src1, 1280U, 852U, 40U, 128U);
    for (int i = 0; i < 10; ++i) {
        v71r7_layer0_vsync_hook(3U);
    }
    s10_enqueue_evf_frame(src1); /* Lead frame for source_lag=1 */
    /* Even with 18 ms LUT cost (> old 16.5 ms EMA threshold), healthy 100% delivery stays Mode 0! */
    g_env.lut_cost_us = 18000U;
    pump_evf_delivery_window(src1, evf_desc, 30U, 30U, 1U);
    pump_evf_delivery_window(src1, evf_desc, 30U, 30U, 1U);
    uint8_t p30 = 99U;
    uint32_t ema = 0U;
    v71r7_host_test_get_r11_state(&p30, &ema, NULL, NULL, NULL, NULL, NULL, NULL);
    assert(ema >= 17500U); /* Honest EMA telemetry updated! */
    assert(p30 == 0U);     /* Delivery-based controller did NOT falsely lock 30! */

    g_s14_src1 = NULL;
    g_s14_src2 = NULL;
    free(src1);
    free(src2);
    printf("  PASS (Case A 0-overshoot/pace30=0, Case B overlap recovery, Case C1/C2 abort, default lag=1 + 1st-mismatch fallback, honest EMA)\n");
}

/* ============================================================================
 * Suite 15: V71.7-r11 Peer-Reviewed Improvements (15a..15e)
 *   15a: N-before-(N+1) priority when XM6(N) already finished at have_source:
 *   15b: Delivery-based EVF 30/60 controller (<22 guard, non-consec reset,
 *        shutter abort reset, Mode 1 async XM6 ON + skips, probe60 pass/fail)
 *   15c: Default source_lag=1 + lag=0 pre-publish same-gen Y/UV tear guard
 *        (discarded BEFORE Live push & BANK_READY) + recycled-buffer skip
 *   15d: Instant i-menu HDF/Grain/LUT change breaks out of 1.95 s EVF burst
 *   15e: Chunked v71r7_lut_build_direct_4mib_rows (16 chunks, abort, mismatch, -2)
 * ============================================================================ */

static uint8_t     *g_s15_src1 = NULL;
static uint8_t     *g_s15_src2 = NULL;
static MockFilmSim *g_s15_fs = NULL;
static int          g_s15_mutate_mode = 0; /* 1=Y lower-third, 2=UV lower-third, 3=recycle+mutate */
static uint32_t     g_s15_burst_feed_left = 0U;
static int          g_s15_change_kind = 0; /* 1=HDF change on call 2, 2=LUT off on call 2 */
static uint32_t     g_s15_abort_cr = 0U;

static void s15_on_apply_hdf_mutate(void *fs_ptr, uint32_t call_idx)
{
    (void)fs_ptr; (void)call_idx;
    if (!g_s15_src1) {
        return;
    }
    if (g_s15_mutate_mode == 1) {
        /* Mutate lower-third Y row (682*3/4 = 511) across full row -> hits both spot columns! */
        memset(g_s15_src1 + (size_t)((682U * 3U) / 4U) * 1024U, 0xEEU, 1024U);
        g_s15_mutate_mode = 0;
    } else if (g_s15_mutate_mode == 2) {
        /* Mutate lower-third UV row (341*3/4 = 255) across full row -> hits both spot columns! */
        memset(g_s15_src1 + 0x12C000U + (size_t)((341U * 3U) / 4U) * 1024U, 0xDDU, 1024U);
        g_s15_mutate_mode = 0;
    } else if (g_s15_mutate_mode == 3) {
        /* Simulate Pool 0 recycling g_s15_src1 onto a newer generation, then overwriting it! */
        _Alignas(8) uint8_t pkt[0x40];
        uint64_t rect = 0U, st = 15900U;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U,
                             (uintptr_t)g_s15_src1, (uintptr_t)(g_s15_src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &st,
                                         (void *)v71r7_host_stock_complete_cb()) == 1U);
        memset(g_s15_src1 + (size_t)((682U * 3U) / 4U) * 1024U, 0xCCU, 1024U);
        g_s15_mutate_mode = 0;
    }
}

static void s15_on_async_begin_burst(void *fs_ptr, uint32_t call_idx)
{
    MockFilmSim *fs = (MockFilmSim *)fs_ptr;
    if (g_s15_burst_feed_left > 0U && g_s15_src1 && g_s15_src2) {
        --g_s15_burst_feed_left;
        env_advance_ms(4U);
        s10_enqueue_evf_frame((call_idx & 1U) ? g_s15_src2 : g_s15_src1);
    }
    if (call_idx == 2U) {
        if (g_s15_change_kind == 1) {
            fs->state.hdf_level = 3U; /* User changed HDF 2 -> 3 in i-menu! */
        } else if (g_s15_change_kind == 2) {
            g_env.lut_active = 0;     /* User toggled LUT OFF in i-menu! */
            v71r7_layer0_notify_lut_changed(0U, 0);
        }
    }
}

static void s15_on_build_4mib_chunk(uint32_t first_cr, uint32_t end_cr)
{
    (void)end_cr;
    if (g_s15_abort_cr > 0U && first_cr == g_s15_abort_cr && g_s15_fs) {
        g_s15_fs->still_capturing = 1; /* Abort mid-build at cr == g_s15_abort_cr! */
    }
}

static void test_suite15_r11_all_improvements(void)
{
    printf("[Suite 15] V71.7-r11 N-before-N+1, delivery pacing, lag0 pre-publish tear guard, instant i-menu & 4MiB chunked build...\n");

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    uint8_t *src3 = alloc_aligned_512(0x1C2000U);
    g_s15_src1 = src1;
    g_s15_src2 = src2;

    /* --- 15a. N-before-(N+1) priority when XM6(N) already finished at have_source: --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 151U;
        v71r7_layer0_notify_lut_changed(151U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 25U, 90U);
        fill_source_frame(src2, 1280U, 852U, 35U, 96U);
        fill_source_frame(src3, 1280U, 852U, 45U, 102U);

        /* Feed 1 extra frame inside on_async_begin so when loop wraps around with pend.active==1,
         * source N+1 is ALREADY queued at the top of make_frame()'s loop!
         * With poll_hdf_done == 1 (async_poll_busy_reads = 0), Frame N MUST drain & publish
         * (finish_hdf=2, grain=3) BEFORE copy_source_frame(N+1) (copy=1) runs! */
        fs.on_async_begin = s15_on_async_begin_burst;
        g_s15_change_kind = 0;
        g_s15_burst_feed_left = 1U;
        fs.async_poll_busy_reads = 0;
        g_env.order_len = 0U;
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(step_bounded(1U) == V71R7_L0_OK);

        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        assert(atomic_load(&m->grades) == 2U);
        assert(atomic_load(&m->overlapped_frames) == 0U); /* Drained N first, zero delay! */
        /* Expected exact call sequence:
         * Frame 1: copy(1,1,1) -> begin_hdf(4) -> [next iter have_source: poll==1!] ->
         *          finish_hdf(2) -> grain(3) ->
         * Frame 2: copy(1,1,1) -> begin_hdf(4) -> finish_hdf(2) -> grain(3)! */
        assert(g_env.order_len == 12U);
        assert(g_env.order_log[0] == 1U && g_env.order_log[1] == 1U && g_env.order_log[2] == 1U);
        assert(g_env.order_log[3] == 4U); /* begin_hdf(N) */
        assert(g_env.order_log[4] == 2U); /* finish_hdf(N) BEFORE copy(N+1)! */
        assert(g_env.order_log[5] == 3U); /* grain(N) BEFORE copy(N+1)! */
        assert(g_env.order_log[6] == 1U && g_env.order_log[7] == 1U && g_env.order_log[8] == 1U); /* copy(N+1) */

        /* Contrast: when poll_hdf_done == 0 (XM6 still busy), copy(N+1) runs BEFORE finish_hdf(N)! */
        fs.async_poll_busy_reads = 2; /* Busy at have_source: + line 3399, then ready! */
        g_s15_burst_feed_left = 1U;
        g_env.order_len = 0U;
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src3);
        assert(step_bounded(1U) == V71R7_L0_OK);
        fs.on_async_begin = NULL;
        assert(atomic_load(&m->grades) == 4U);
        assert(atomic_load(&m->overlapped_frames) == 1U);
        /* Sequence: copy(1,1,1) -> begin_hdf(4) -> copy(1,1,1) -> finish_hdf(2) -> grain(3) */
        assert(g_env.order_log[3] == 4U); /* begin_hdf(N) */
        assert(g_env.order_log[4] == 1U && g_env.order_log[5] == 1U && g_env.order_log[6] == 1U); /* copy(N+1) overlapped! */
        assert(g_env.order_log[7] == 2U); /* finish_hdf(N) */
    }

    /* --- 15b. Delivery-based EVF 30/60 controller full state-machine audit --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 152U;
        v71r7_layer0_notify_lut_changed(152U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 32U, 100U);
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        for (int i = 0; i < 10; ++i) {
            v71r7_layer0_vsync_hook(3U);
        }
        s10_enqueue_evf_frame(src1);

        uint8_t p30 = 99U;
        uint32_t skips = 0U, switches = 0U;

        /* (i) Dim-light low-source-rate (< 22 src in 0.5 s, e.g. 8 frames @ 15 fps) NEVER locks 30! */
        pump_evf_delivery_window(src1, evf_desc, 8U, 0U, 66U);
        pump_evf_delivery_window(src1, evf_desc, 8U, 0U, 66U);
        pump_evf_delivery_window(src1, evf_desc, 8U, 0U, 66U);
        v71r7_host_test_get_r11_state(&p30, NULL, &skips, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 0U && switches == 0U);

        /* (ii) Non-consecutive miss (3x miss, ok, 3x miss) resets streak cleanly -> NEVER locks 30! */
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U); /* missed=8 -> streak=1 */
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U); /* missed=8 -> streak=2 */
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U); /* missed=8 -> streak=3 */
        pump_evf_delivery_window(src1, evf_desc, 30U, 30U, 17U); /* missed=0 -> streak=0! */
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U); /* missed=8 -> streak=1 */
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U); /* missed=8 -> streak=2 */
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U); /* missed=8 -> streak=3 */
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 0U && switches == 0U);

        /* (iii) Shutter abort mid-window resets window cleanly -> next missed window does NOT lock! */
        g_s15_fs = &fs;
        g_s10_trigger_still_on_call = (int)fs.async_begin_calls + 1;
        fs.on_async_begin = s10_on_async_begin;
        env_advance_ms(16U);
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src1);
        (void)step_bounded(1U); /* Triggers capture_aborts++ during drain */
        fs.on_async_begin = NULL;
        g_s10_trigger_still_on_call = 0;
        fs.still_capturing = 0;
        assert(atomic_load(&m->capture_aborts) >= 1U);
        /* Re-seed lead frame & observe abort reset before starting fresh post-abort window! */
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        /* Next single missed window must NOT combine with pre-abort streak=3 to lock 30! */
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U);
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 0U && switches == 0U);

        /* (iv) 4 consecutive missed windows (total >= 2.0 s dwell) -> enters Mode 1! */
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U);
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U);
        pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U);
        v71r7_host_test_get_r11_state(&p30, NULL, &skips, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 1U && switches == 1U);

        /* (v) Mode 1 keeps can_async_submit ON, throttles +1 VSync, counts evf_pace_skips once per gen! */
        uint32_t g_m1 = atomic_load(&m->grades);
        uint32_t sk0 = skips;
        uint32_t beg0 = fs.async_begin_calls;
        env_advance_ms(16U);
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(2U) == V71R7_L0_OK);
        assert(atomic_load(&m->grades) == g_m1);
        /* Repeating step_bounded on the SAME skipped gen MUST NOT double-count evf_pace_skips! */
        assert(step_bounded(2U) == V71R7_L0_OK);
        v71r7_host_test_get_r11_state(&p30, NULL, &skips, NULL, NULL, NULL, NULL, NULL);
        assert(skips == sk0 + 1U);
        /* +1 more VSync (+2 total) grades with Async XM6 still enabled! */
        env_advance_ms(16U);
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(atomic_load(&m->grades) == g_m1 + 1U);
        assert(fs.async_begin_calls == beg0 + 1U);

        /* (vi) >= 2.0 s dwell in Mode 1 -> Mode 2 (probe60); FAILED probe (missed > 3) -> Mode 1 (backoff=4s)! */
        for (int w = 0; w < 4; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 15U, 17U);
        }
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 2U && switches == 2U);
        /* 200 ms warmup + 1000 ms failed probe60 (missed = 10 > 3) -> reverts cleanly to Mode 1! */
        pump_evf_window_ms(src1, evf_desc, 12U, 12U, 202U);
        pump_evf_window_ms(src1, evf_desc, 60U, 50U, 1002U);
        uint32_t bo = 0U, pfails = 0U;
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, &pfails, NULL, NULL);
        assert(p30 == 1U && switches == 3U && pfails == 1U && bo == 4000U);

        /* (vii) Next >= 4.0 s dwell -> Mode 2 (probe60); SUCCESSFUL probe (missed <= 3) -> Mode 0! */
        for (int w = 0; w < 8; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 15U, 17U);
        }
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 2U && switches == 4U);
        pump_evf_window_ms(src1, evf_desc, 12U, 12U, 202U);
        pump_evf_window_ms(src1, evf_desc, 60U, 57U, 1002U); /* missed = 3 <= 3 -> PASS! */
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, NULL, NULL, NULL);
        assert(p30 == 0U && switches == 5U && bo == 0U);

        /* (viii) Re-lock Mode 1, then drop source rate < 22 -> low-source-rate guard unlocks Mode 0! */
        for (int w = 0; w < 4; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 22U, 17U);
        }
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        assert(p30 == 1U);
        pump_evf_delivery_window(src1, evf_desc, 8U, 4U, 66U); /* < 22 src -> unlock! */
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        assert(p30 == 0U);
        g_s15_fs = NULL;
    }

    /* --- 15c. Default source_lag=1 + lag=0 pre-publish same-gen tear guard & recycled skip --- */
    {
        env_reset();
        env_set_route_lcd();
        assert(v71r7_layer0_init() == 0);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        assert(atomic_load(&m->source_lag) == 1U); /* Default is 1! */

        uint8_t *tee_y = alloc_aligned_512(1024U * 682U);
        uint8_t *tee_uv = alloc_aligned_512(1024U * 341U);
        g_env.live_push_enable = 1;
        g_env.live_push_dst_y = tee_y;
        g_env.live_push_dst_uv = tee_uv;

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        fs.on_apply_hdf = s15_on_apply_hdf_mutate;
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        _Alignas(8) uint8_t pkt[0x40], lcd_desc[0x140];
        uint64_t rect = 0U, stamp = 15300U;
        build_display_desc(lcd_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);

        /* (i) Explicit source_lag=0 + lower-third Y same-gen mutation AFTER copy, BEFORE publish:
         *     MUST catch BEFORE Live push (live_push_begin_calls==0) AND BEFORE BANK_READY! */
        assert(v71r7_layer0_set_source_lag(0U) == V71R7_L0_OK);
        fill_source_frame(src1, 1024U, 682U, 50U, 120U);
        g_s15_mutate_mode = 1;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);

        uint32_t tear_drops = 0U, rec_skips = 0U;
        v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, &tear_drops, &rec_skips, NULL, NULL);
        assert(g_env.live_push_begin_calls == 0U); /* Discarded BEFORE Live push! */
        assert(atomic_load(&m->grades) == 0U);     /* Discarded BEFORE BANK_READY! */
        assert(tear_drops == 1U && rec_skips == 0U);
        assert(atomic_load(&m->mismatch_y) == 1U);
        assert(atomic_load(&m->source_lag) == 1U); /* Immediately fell back 0 -> 1! */
        /* Verify display_hook passes stock (no torn bank published!) */
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
        assert(g_env.stock_display_seen_y == 0xA05000000ULL);

        /* (ii) Same check for lower-third UV same-gen tear! */
        assert(v71r7_layer0_set_source_lag(0U) == V71R7_L0_OK);
        fill_source_frame(src1, 1024U, 682U, 50U, 120U);
        g_s15_mutate_mode = 2;
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, &tear_drops, &rec_skips, NULL, NULL);
        assert(g_env.live_push_begin_calls == 0U);
        assert(atomic_load(&m->grades) == 0U);
        assert(tear_drops == 2U && atomic_load(&m->mismatch_uv) == 1U);
        assert(atomic_load(&m->source_lag) == 1U);

        /* (iii) Recycled buffer (gen moved on to reuse src1 BEFORE publish):
         *       increments lag0_recycled_skips, NO false tear fallback, publishes cleanly! */
        assert(v71r7_layer0_set_source_lag(0U) == V71R7_L0_OK);
        fill_source_frame(src1, 1024U, 682U, 50U, 120U);
        g_s15_mutate_mode = 3;
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, &tear_drops, &rec_skips, NULL, NULL);
        assert(rec_skips >= 1U);
        assert(tear_drops == 2U);                  /* No false tear! */
        assert(atomic_load(&m->source_lag) == 0U); /* Stayed lag=0! */
        assert(atomic_load(&m->grades) >= 1U);
        assert(g_env.live_push_begin_calls >= 1U && g_env.live_push_commit_ok >= 1U);

        free(tee_y);
        free(tee_uv);
    }

    /* --- 15d. Instant i-menu HDF/Grain/LUT change breaks out of 1.95 s EVF burst on next frame --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 154U;
        v71r7_layer0_notify_lut_changed(154U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        fs.on_async_begin = s15_on_async_begin_burst;
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 40U, 100U);
        fill_source_frame(src2, 1280U, 852U, 42U, 104U);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

        /* Feed 20 continuous frames; flip hdf_level 2 -> 3 on Frame 2 -> MUST break at 2 frames! */
        g_s15_burst_feed_left = 20U;
        g_s15_change_kind = 1;
        fs.async_poll_busy_reads = 0; /* Drain pend immediately so !pend.active fires next iter */
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        assert(fs.async_in_flight == 0);
        assert(atomic_load(&m->grades) == 2U); /* Broke out immediately after 2 frames, NOT 20! */
        assert(g_s15_burst_feed_left == 18U);  /* Remaining 18 frames waited for new config! */

        /* Also test lut_active 1 -> 0 mid-burst: breaks out immediately! */
        g_s15_burst_feed_left = 20U;
        g_s15_change_kind = 2;
        fs.async_begin_calls = 0U;
        s10_enqueue_evf_frame(src1);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        assert(fs.async_in_flight == 0);
        assert(atomic_load(&m->grades) == 4U); /* Only 2 frames graded before breaking! */
        g_s15_burst_feed_left = 0U;
        g_s15_change_kind = 0;
    }

    /* --- 15e. Chunked v71r7_lut_build_direct_4mib_rows (16 chunks, abort, mismatch, -2 hung) --- */
    {
        env_reset();
        env_set_route_lcd();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 55U;
        v71r7_layer0_notify_lut_changed(55U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1024U, 682U, 40U, 100U);
        fill_source_frame(src2, 1024U, 682U, 44U, 104U);
        _Alignas(8) uint8_t pkt[0x40];
        uint64_t rect = 0U, stamp = 15500U;
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        uint32_t c_ready = 0U, c_lut = 0U;

        /* (i) Abort mid-build at cr==16 (still_capturing=1) -> does NOT mark cache_ready_gen! */
        g_s15_fs = &fs;
        g_s15_abort_cr = 16U;
        g_env.on_build_4mib_chunk = s15_on_build_4mib_chunk;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        uint32_t rc_abort = step_bounded(1U);
        assert(rc_abort == V71R7_L0_OK || rc_abort == V71R7_L0_EMPTY);
        assert(atomic_load(&m->capture_aborts) >= 1U);
        v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, NULL, NULL, &c_ready, &c_lut);
        assert(g_env.build_4mib_calls == 5U); /* Chunks 0, 4, 8, 12, 16 -> aborted before 20! */
        assert(c_ready == 0U && c_lut == 0U); /* NOT marked ready on abort! */
        assert(atomic_load(&m->grades) == 0U);

        /* (ii) Clear abort -> retries cleanly and builds all 16 chunks 0..64! */
        fs.still_capturing = 0;
        g_s15_abort_cr = 0U;
        g_env.on_build_4mib_chunk = NULL;
        g_env.build_4mib_calls = 0U;
        g_env.build_4mib_cr_mask = 0U;
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, NULL, NULL, &c_ready, &c_lut);
        assert(g_env.build_4mib_calls == 16U);
        assert(g_env.build_4mib_cr_mask == UINT64_MAX); /* Every cr6 slice 0..63 built! */
        assert(c_ready == 55U && c_lut == 55U);
        assert(atomic_load(&m->grades) == 1U);

        /* 2nd frame on SAME gen MUST NOT rebuild 4 MiB LUT! */
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(g_env.build_4mib_calls == 16U); /* Zero rebuild! */
        assert(atomic_load(&m->grades) == 2U);

        /* (iii) Gen mismatch (build returns 0) on new gen 56 -> stale, cache_ready_gen stays 0! */
        g_env.lut_gen = 56U;
        v71r7_layer0_notify_lut_changed(56U, 1);
        g_env.build_4mib_force_rc = -99;
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, NULL, NULL, &c_ready, &c_lut);
        assert(c_ready == 0U && c_lut == 0U);
        assert(atomic_load(&m->grades) == 2U);

        /* (iv) Undrained SMP quarantine (build returns -2) -> quarantines bank & returns BUSY! */
        g_env.build_4mib_force_rc = -2;
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_BUSY);
        assert(atomic_load(&m->quarantined) == 1U);
        assert(atomic_load(&m->active_banks_mask) != 0U);
        g_env.build_4mib_force_rc = 0;
        g_s15_fs = NULL;
    }

    g_s15_src1 = NULL;
    g_s15_src2 = NULL;
    free(src1);
    free(src2);
    free(src3);
    printf("  PASS (15a N-before-N+1, 15b delivery 30/60/probe60, 15c lag0 tear guard+recycle, 15d instant i-menu, 15e 16-chunk 4MiB LUT)\n");
}

/* ============================================================================
 * Suite 16: V71.7-r12 Pacing Seesaw Elimination, 600-Frame EVF Turn,
 *           XM6 Fused Grain+LBUF-Tee Wiring (EVF Async + LCD Sync),
 *           Fallback / Hung-DMA -2 Safety, and stnp (LUT=OFF) vs stp (LUT=ON)
 * ============================================================================ */

static uint8_t *g_s16_src1 = NULL;
static uint8_t *g_s16_src2 = NULL;
static uint32_t g_s16_feed_left = 0U;

static void s16_on_async_begin_150(void *fs_ptr, uint32_t call_idx)
{
    MockFilmSim *fs = (MockFilmSim *)fs_ptr;
    if (g_s16_feed_left > 0U && g_s16_src1 && g_s16_src2) {
        --g_s16_feed_left;
        env_advance_ms(4U);
        fs->async_poll_busy_reads = 2; /* Keep XM6 busy so next frame overlaps! */
        s10_enqueue_evf_frame((call_idx & 1U) ? g_s16_src2 : g_s16_src1);
    }
}

static void test_suite16_r12_pacing_turn_xm6_fused_stnp(void)
{
    printf("[Suite 16] V71.7-r12 Pacing backoff+warmup, 600-frame EVF turn, XM6 fused Grain+Tee, fallback/-2 & stnp...\n");

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    uint8_t *tee_y = alloc_aligned_512(1280U * 852U);
    uint8_t *tee_uv = alloc_aligned_512(1280U * 426U);
    g_s16_src1 = src1;
    g_s16_src2 = src2;

    /* --- 16a. r12 Pacing: 56-59 fps jitter immunity, 4x missed>=7 lock, 200ms warmup +
     *          1000ms steady-state probe60, exponential backoff 2->4->8->16s cap, config reset --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 160U;
        v71r7_layer0_notify_lut_changed(160U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 40U, 100U);
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        for (int i = 0; i < 10; ++i) v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src1);

        uint8_t p30 = 99U, warmed = 99U, streak = 99U;
        uint32_t switches = 0U, bo = 0U, pfails = 0U;

        /* (i) 56-59 fps jitter (missed = 1..6 per 0.5 s) across 6 consecutive windows NEVER locks! */
        static const uint32_t k_jitter_disp[6] = {29U, 28U, 27U, 26U, 25U, 24U};
        for (unsigned wi = 0U; wi < 6U; ++wi) {
            pump_evf_delivery_window(src1, evf_desc, 30U, k_jitter_disp[wi], 17U);
            v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
            v71r7_host_test_get_r12_state(&bo, &pfails, &warmed, &streak);
            assert(p30 == 0U && switches == 0U && bo == 0U && pfails == 0U && streak == 0U);
        }

        /* (ii) 4 consecutive missed >= 7 windows (2.0 s sustained <= 46 fps) -> Mode 1 (backoff=2000)! */
        for (unsigned wi = 0U; wi < 3U; ++wi) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 23U, 17U); /* missed = 7 */
            v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
            v71r7_host_test_get_r12_state(&bo, &pfails, &warmed, &streak);
            assert(p30 == 0U && switches == 0U && streak == wi + 1U);
        }
        pump_evf_delivery_window(src1, evf_desc, 30U, 23U, 17U); /* 4th window -> locks Mode 1! */
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, &pfails, &warmed, &streak);
        assert(p30 == 1U && switches == 1U && bo == 2000U && pfails == 0U && warmed == 0U && streak == 0U);

        /* (iii) Dwell 2000 ms -> probe60; 200 ms warmup with 100% ramp-up misses (12 src, 0 disp)
         *       is EXCLUDED from steady-state 1000 ms window -> missed=3/60 PASSES to Mode 0! */
        for (int w = 0; w < 4; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 15U, 17U);
        }
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, &pfails, &warmed, NULL);
        assert(p30 == 2U && switches == 2U && warmed == 0U);

        /* Heavy misses during 200 ms warmup must NOT cause probe60 failure! */
        pump_evf_window_ms(src1, evf_desc, 12U, 0U, 202U);
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, &pfails, &warmed, NULL);
        assert(p30 == 2U && warmed == 1U && switches == 2U);

        /* Steady-state 1000 ms measurement with missed = 3 <= 3 (57/60) -> PASS to Mode 0! */
        pump_evf_window_ms(src1, evf_desc, 60U, 57U, 1002U);
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, &pfails, &warmed, NULL);
        assert(p30 == 0U && switches == 3U && bo == 0U && pfails == 0U && warmed == 0U);

        /* (iv) Exponential backoff 2000 -> 4000 -> 8000 -> 16000 -> 16000 ms cap on repeated fails! */
        for (int w = 0; w < 4; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 20U, 17U); /* missed = 10 -> Mode 1 */
        }
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, &pfails, NULL, NULL);
        assert(p30 == 1U && switches == 4U && bo == 2000U);

        static const uint32_t k_dwell_wins[4] = {4U, 8U, 16U, 32U}; /* 2s, 4s, 8s, 16s */
        static const uint32_t k_next_bo[4]    = {4000U, 8000U, 16000U, 16000U};
        uint32_t exp_switches = 4U;
        for (unsigned iter = 0U; iter < 4U; ++iter) {
            /* Stay strictly in Mode 1 for all windows BEFORE target backoff! */
            for (uint32_t w = 0U; w + 1U < k_dwell_wins[iter]; ++w) {
                pump_evf_delivery_window(src1, evf_desc, 30U, 15U, 17U);
                v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
                assert(p30 == 1U);
            }
            /* Final window crosses backoff -> enters Mode 2 (probe60)! */
            pump_evf_delivery_window(src1, evf_desc, 30U, 15U, 17U);
            ++exp_switches;
            v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
            assert(p30 == 2U && switches == exp_switches);

            /* Warmup 200 ms + failed 1000 ms window (missed = 4 > 3) -> back to Mode 1 w/ 2x backoff! */
            pump_evf_window_ms(src1, evf_desc, 12U, 12U, 202U);
            pump_evf_window_ms(src1, evf_desc, 60U, 56U, 1002U);
            ++exp_switches;
            v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
            v71r7_host_test_get_r12_state(&bo, &pfails, &warmed, NULL);
            assert(p30 == 1U && switches == exp_switches && pfails == iter + 1U &&
                   bo == k_next_bo[iter] && warmed == 0U);
        }

        /* (v) Config change (wstate->cfg_version bump) immediately resets backed-off Mode 1 -> Mode 0! */
        fs.state.cfg_version = 2U;
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, NULL, &warmed, &streak);
        assert(p30 == 0U && bo == 0U && warmed == 0U && streak == 0U);

        /* Also test lut_active toggle resets backed-off Mode 1 -> Mode 0! */
        for (int w = 0; w < 4; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 20U, 17U);
        }
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        assert(p30 == 1U);
        g_env.lut_active = 0;
        v71r7_layer0_notify_lut_changed(0U, 0);
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(&bo, NULL, &warmed, &streak);
        assert(p30 == 0U && bo == 0U && warmed == 0U && streak == 0U);
    }

    /* --- 16b. EVF_NEON_STEP_FRAMES == 600: 150 continuous overlapped EVF frames in ONE burst! --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 161U;
        v71r7_layer0_notify_lut_changed(161U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 30U, 90U);
        fill_source_frame(src2, 1280U, 852U, 36U, 96U);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        uint32_t bursts_before = atomic_load(&m->step_bursts);

        fs.on_async_begin = s16_on_async_begin_150;
        g_s16_feed_left = 149U; /* Initial 2 frames (lag=1 -> 1) + 149 fed on begin = 150 frames! */
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        fs.on_async_begin = NULL;

        assert(atomic_load(&m->step_bursts) == bursts_before + 1U); /* Single turn, did NOT break at 120! */
        assert(atomic_load(&m->grades) == 150U);
        assert(atomic_load(&m->overlapped_frames) >= 148U); /* No forced serial frame at frame 120! */
        assert(fs.async_in_flight == 0);
        assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U);
    }

    /* --- 16c. XM6 Fused Grain + LBUF Tee happy path (BOTH EVF Async AND LCD Sync!) --- */
    {
        /* (i) EVF Async fused path */
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 162U;
        v71r7_layer0_notify_lut_changed(162U, 1);
        g_env.live_push_enable = 1;
        g_env.live_push_dst_y = tee_y;
        g_env.live_push_dst_uv = tee_uv;

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 4U, .xm6_mode = 0U, .cfg_version = 1U
        };
        fs.fused_reply_flags = V71R7_XM6_FUSED_OUT_GRAIN |
                               V71R7_XM6_FUSED_OUT_TEE_LBUF |
                               V71R7_XM6_FUSED_OUT_POST_GRAIN;
        fs.grain_cost_us = 1234U;
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 40U, 100U);
        fill_source_frame(src2, 1280U, 852U, 44U, 104U);
        memset(tee_y, 0, 1280U * 852U);
        memset(tee_uv, 0, 1280U * 426U);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        uint32_t cleans_before = g_env.ws_bank_clean_calls;

        /* Frame 1: evidence needed -> NO REQ_SKIP_IVAC */
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(step_bounded(1U) == V71R7_L0_OK);

        assert(fs.last_tok_fused_magic == V71R7_XM6_FUSED_REQ_MAGIC);
        assert(fs.last_tok_req_flags == (V71R7_XM6_FUSED_REQ_GRAIN | V71R7_XM6_FUSED_REQ_TEE_LBUF));
        assert(fs.last_tok_live_slot == 0);
        assert(fs.grain_calls == 0U && fs.grain_tee_calls == 0U);
        assert(g_env.live_push_copy_calls == 0U);
        assert(atomic_load(&m->last_grain_us) == 0U);
        assert(g_env.ws_bank_clean_calls == cleans_before); /* Both Y and UV clean skipped! */
        assert(v71r7_layer0_last_stages_applied() ==
               (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));
        assert(g_env.live_push_begin_calls == 1U && g_env.live_push_commit_ok == 1U);
        assert(g_env.live_push_commit_abort == 0U && g_env.live_push_in_flight == 0);
        /* Verify XM6 fused pixels landed in tee_y/tee_uv: ((40+10)*2 - 5)^3 = 92, (100^0x11)+3 = 120 */
        assert(tee_y[0] == 92U && tee_uv[0] == 120U);

        /* Frame 2: evidence already ready -> REQ_SKIP_IVAC IS set! */
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert((fs.last_tok_req_flags & V71R7_XM6_FUSED_REQ_SKIP_IVAC) != 0U);
        assert(fs.grain_calls == 0U && fs.grain_tee_calls == 0U && g_env.live_push_copy_calls == 0U);
        assert(g_env.live_push_begin_calls == 2U && g_env.live_push_commit_ok == 2U);
        assert(g_env.live_push_in_flight == 0);

        /* (ii) LCD Sync fused path (1024x682): ALSO uses XM6 fused Grain + LBUF Tee! */
        env_reset();
        env_set_route_lcd();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 163U;
        v71r7_layer0_notify_lut_changed(163U, 1);
        g_env.live_push_enable = 1;
        g_env.live_push_dst_y = tee_y;
        g_env.live_push_dst_uv = tee_uv;

        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 4U, .xm6_mode = 0U, .cfg_version = 1U
        };
        fs.fused_reply_flags = V71R7_XM6_FUSED_OUT_GRAIN |
                               V71R7_XM6_FUSED_OUT_TEE_LBUF |
                               V71R7_XM6_FUSED_OUT_POST_GRAIN;
        wops.ctx = &fs;
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1024U, 682U, 40U, 100U);
        fill_source_frame(src2, 1024U, 682U, 44U, 104U);
        _Alignas(8) uint8_t pkt[0x40];
        uint64_t rect = 0U, stamp = 16300U;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        m = v71r7_layer0_metrics_ptr();
        cleans_before = g_env.ws_bank_clean_calls;
        assert(step_bounded(1U) == V71R7_L0_OK);

        assert(fs.async_begin_calls == 1U && fs.async_finish_calls == 1U);
        assert(fs.last_tok_fused_magic == V71R7_XM6_FUSED_REQ_MAGIC);
        assert(fs.last_tok_req_flags == (V71R7_XM6_FUSED_REQ_GRAIN | V71R7_XM6_FUSED_REQ_TEE_LBUF));
        assert(fs.grain_calls == 0U && fs.grain_tee_calls == 0U && g_env.live_push_copy_calls == 0U);
        assert(atomic_load(&m->last_grain_us) == 0U);
        assert(g_env.ws_bank_clean_calls == cleans_before);
        assert(v71r7_layer0_last_stages_applied() ==
               (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));
        assert(g_env.live_push_begin_calls == 1U && g_env.live_push_commit_ok == 1U);
        assert(g_env.live_push_in_flight == 0);

        /* LCD Frame 2: evidence already ready -> REQ_SKIP_IVAC set! */
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert((fs.last_tok_req_flags & V71R7_XM6_FUSED_REQ_SKIP_IVAC) != 0U);
        assert(g_env.live_push_begin_calls == 2U && g_env.live_push_commit_ok == 2U);
        assert(g_env.live_push_in_flight == 0);
    }

    /* --- 16d. XM6 Fused Fallback (0 double-claim!) & Hung-DMA -2 LBUF Slot Quarantine --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 164U;
        v71r7_layer0_notify_lut_changed(164U, 1);
        g_env.live_push_enable = 1;
        g_env.live_push_dst_y = tee_y;
        g_env.live_push_dst_uv = tee_uv;

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 4U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 40U, 100U);
        fill_source_frame(src2, 1280U, 852U, 40U, 100U);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

        /* (i) begin_hdf_nv12 returns 1 (fallback) -> pre-claimed push flows into ARM grain+tee, 0 double-claim! */
        fs.async_begin_rc = 1;
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(fs.hdf_calls == 1U && fs.grain_tee_calls == 1U);
        assert(g_env.live_push_begin_calls == 1U && g_env.live_push_commit_ok == 1U);
        assert(g_env.live_push_in_flight == 0);
        assert(tee_y[0] == 95U); /* Ungrained ARM tee! */
        fs.async_begin_rc = 0;

        /* (ii) begin_hdf_nv12 returns 0 with applied_flags == 0 (unfused) -> ARM grain+tee, 0 double-claim! */
        fs.fused_reply_flags = 0U;
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(fs.grain_tee_calls == 2U);
        assert(g_env.live_push_begin_calls == 2U && g_env.live_push_commit_ok == 2U);
        assert(g_env.live_push_in_flight == 0);

        /* (iii) finish_hdf_nv12 returns 1 (fallback) -> ARM HDF + ARM grain+tee, 0 double-claim! */
        fs.fused_reply_flags = V71R7_XM6_FUSED_OUT_GRAIN | V71R7_XM6_FUSED_OUT_TEE_LBUF;
        fs.async_finish_rc = 1;
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src2);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(fs.hdf_calls == 2U && fs.grain_tee_calls == 3U);
        assert(g_env.live_push_begin_calls == 3U && g_env.live_push_commit_ok == 3U);
        assert(g_env.live_push_in_flight == 0);

        /* (iv) finish_hdf_nv12 returns -2 (REAR_HUNG_DMA) -> commit(..., -2) quarantines LBUF slot + bank! */
        fs.async_finish_rc = -2;
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_BUSY);
        assert(g_env.live_push_begin_calls == 4U && g_env.live_push_commit_ok == 3U);
        assert(g_env.live_push_commit_quarantine == 1U);
        assert(g_env.live_push_in_flight == 0); /* ZERO reader leak! */
        assert(atomic_load(&m->quarantined) == 1U);
        assert(atomic_load(&m->active_banks_mask) != 0U);
        assert((v71r7_io_gate()->state & FX_Z8_LUT_IO_REFS) == 0U);

        /* (v) LCD sync finish_hdf_nv12 returns -2 -> ALSO quarantines LBUF slot + bank with 0 leaks! */
        env_reset();
        env_set_route_lcd();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 165U;
        v71r7_layer0_notify_lut_changed(165U, 1);
        g_env.live_push_enable = 1;
        g_env.live_push_dst_y = tee_y;
        g_env.live_push_dst_uv = tee_uv;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 4U, .xm6_mode = 0U, .cfg_version = 1U
        };
        fs.fused_reply_flags = V71R7_XM6_FUSED_OUT_GRAIN | V71R7_XM6_FUSED_OUT_TEE_LBUF;
        fs.async_finish_rc = -2;
        wops.ctx = &fs;
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);
        fill_source_frame(src1, 1024U, 682U, 40U, 100U);
        fill_source_frame(src2, 1024U, 682U, 44U, 104U);
        _Alignas(8) uint8_t pkt[0x40];
        uint64_t rect = 0U, stamp = 16500U;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        m = v71r7_layer0_metrics_ptr();
        assert(step_bounded(1U) == V71R7_L0_BUSY);
        assert(g_env.live_push_begin_calls == 1U && g_env.live_push_commit_quarantine == 1U);
        assert(g_env.live_push_in_flight == 0);
        assert(atomic_load(&m->quarantined) == 1U);
    }

    /* --- 16e. LUT=OFF passes do_dc_ivac=3 (stnp); LUT=ON passes do_dc_ivac=1 (warm stp) --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 42U, 108U);
        fill_source_frame(src2, 1280U, 852U, 46U, 112U);

        /* EVF LUT=OFF -> do_dc_ivac == 3 (stnp) */
        g_env.lut_active = 0;
        g_env.copy_smp_last_do_dc_ivac = -1;
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(g_env.copy_smp_last_do_dc_ivac == 3);

        /* EVF LUT=ON -> do_dc_ivac == 1 (warm stp) */
        g_env.lut_active = 1;
        g_env.lut_gen = 166U;
        v71r7_layer0_notify_lut_changed(166U, 1);
        g_env.copy_smp_last_do_dc_ivac = -1;
        env_advance_ms(20U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(g_env.copy_smp_last_do_dc_ivac == 1);

        /* LCD LUT=OFF -> do_dc_ivac == 3; LCD LUT=ON -> do_dc_ivac == 1 */
        env_set_route_lcd();
        fill_source_frame(src1, 1024U, 682U, 42U, 108U);
        fill_source_frame(src2, 1024U, 682U, 46U, 112U);
        _Alignas(8) uint8_t pkt[0x40];
        uint64_t rect = 0U, stamp = 16600U;

        g_env.lut_active = 0;
        v71r7_layer0_notify_lut_changed(0U, 0);
        g_env.copy_smp_last_do_dc_ivac = -1;
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(g_env.copy_smp_last_do_dc_ivac == 3);

        g_env.lut_active = 1;
        g_env.lut_gen = 167U;
        v71r7_layer0_notify_lut_changed(167U, 1);
        g_env.copy_smp_last_do_dc_ivac = -1;
        env_advance_ms(20U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(g_env.copy_smp_last_do_dc_ivac == 1);
    }

    g_s16_src1 = NULL;
    g_s16_src2 = NULL;
    free(src1);
    free(src2);
    free(tee_y);
    free(tee_uv);
    printf("  PASS (16a pacing backoff+warmup+reset, 16b 150-frame EVF turn, 16c XM6 fused Grain+Tee EVF+LCD, 16d fallback/-2 quarantine, 16e stnp/stp)\n");
}

/* ============================================================================
 * Suite 17: V71.7-r13 EVF 60.00 fps Cadence & Overlap Perfection
 *   17a: Zombie BANK_READY reclamation in output_bank() (gen <= presented_gen)
 *   17b: Transient !bank && pend.active 400 us spin-yield waiting for vsync_hook
 *   17c: FIFO oldest_ready() + EVF 3T (42 ms) jitter cushion + >=3 backlog cap +
 *        LCD / source_lag=0 exemptions
 *   17d: Worker-throughput pacing (grades, NOT evf_substituted) -> 0 false 30-lock
 *   17e: COOP_SLICE_US no longer kills evf_wait_pend_or_source(), XM6-flight-hidden
 *        preview_delay() (48 ms idle / 96 ms backlog), 6500 us fast-yield cap
 *   17f: Quarter-band overlap LUT polling (0..212, 212..426, 426..638, 638..852)
 * ============================================================================ */

static uint8_t     *g_s17_src1 = NULL;
static uint8_t     *g_s17_src2 = NULL;
static MockFilmSim *g_s17_fs = NULL;
static int          g_s17_mode = 0;
static uint32_t     g_s17_feed_left = 0U;
static int          g_s17_yield_action_done = 0;
static uint32_t     g_s17_target_yield = 0U;
static uint32_t     g_s17_advance_on_begin_us = 0U;

static void s17_on_async_begin(void *fs_ptr, uint32_t call_idx)
{
    MockFilmSim *fs = (MockFilmSim *)fs_ptr;
    if (g_s17_advance_on_begin_us > 0U) {
        env_advance_us(g_s17_advance_on_begin_us);
    }
    if (g_s17_feed_left > 0U && g_s17_src1 && g_s17_src2) {
        --g_s17_feed_left;
        s10_enqueue_evf_frame((call_idx & 1U) ? g_s17_src2 : g_s17_src1);
    }
    (void)fs;
}

static void s17_on_sleep(uint32_t ms, uint32_t idx)
{
    if (g_s17_mode == 1) {
        /* 17b: Fire EVF VSync on 1st SLEEP_MS(0U) yield inside 400 us bank wait! */
        if (ms == 0U && !g_s17_yield_action_done && idx == g_s17_target_yield) {
            g_s17_yield_action_done = 1;
            v71r7_layer0_vsync_hook(3U);
        }
    } else if (g_s17_mode == 2) {
        /* 17e(i): Deliver N+1 on 2nd yield inside evf_wait_pend_or_source() even when slice > 48 ms! */
        if (ms == 0U && !g_s17_yield_action_done && idx == g_s17_target_yield && g_s17_src2) {
            g_s17_yield_action_done = 1;
            s10_enqueue_evf_frame(g_s17_src2);
        }
    } else if (g_s17_mode == 3) {
        /* 17e(ii): Stop cleanly on first SLEEP_MS(1U) or after target sleeps */
        if (ms == 1U) {
            g_env.sleep_return_err = 1;
        }
    } else if (g_s17_mode == 4) {
        /* 17e(iii): Deliver source at yield #18 (4500 us > old 2500 us, < 6500 us) */
        if (ms == 0U && !g_s17_yield_action_done && g_env.yield_calls == g_s17_target_yield && g_s17_src1) {
            g_s17_yield_action_done = 1;
            s10_enqueue_evf_frame(g_s17_src1);
        } else if (ms == 0U && g_s17_yield_action_done && g_s17_fs && !g_s17_fs->async_in_flight) {
            g_env.sleep_return_err = 1; /* Stop cleanly right after frame grades! */
        }
    } else if (g_s17_mode == 5) {
        /* 17b(ii): No VSync during SLEEP_MS(0U) bank wait -> falls back to sync drain + wait_no_bank,
         * then delayed VSync arrives during SLEEP_MS(1U) preview_delay() without stealing g-1! */
        if (ms == 1U && !g_s17_yield_action_done) {
            g_s17_yield_action_done = 1;
            v71r7_layer0_vsync_hook(3U);
        }
    }
}

static void test_suite17_r13_evf_cadence_and_overlap(void)
{
    printf("[Suite 17] V71.7-r13 Zombie reclaim, 400us bank retry, FIFO+3T cushion, grades pacing, hidden sleep & quarter-LUT...\n");

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    uint8_t *src3 = alloc_aligned_512(0x1C2000U);
    g_s17_src1 = src1;
    g_s17_src2 = src2;

    /* --- 17a. Zombie BANK_READY reclamation in output_bank() (gen <= presented_gen, ready_current==0) --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 171U;
        v71r7_layer0_notify_lut_changed(171U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 30U, 96U);
        fill_source_frame(src2, 1280U, 852U, 34U, 100U);
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        for (int i = 0; i < 10; ++i) v71r7_layer0_vsync_hook(3U);

        /* Pin 3 banks in HW/RETIRING (vsync=10,11,12 -> banks 0,1 retiring + bank 2 IN_HW), pres_gen=3! */
        s10_enqueue_evf_frame(src1); /* lead gen=1 */
        for (int k = 0; k < 3; ++k) {
            env_advance_ms(50U);
            s10_enqueue_evf_frame((k & 1) ? src2 : src1);
            assert(step_bounded(1U) == V71R7_L0_OK);
            env_advance_ms(50U);
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
            if (k < 2) {
                v71r7_layer0_vsync_hook(3U); /* seq=11, 12 (0 retires because 12-11 = 1 < 2!) */
            }
        }
        uint32_t st[5] = {0};
        uint64_t gn[5] = {0}, pgen = 0U;
        v71r7_host_test_get_r13_banks(st, gn, &pgen);
        assert(pgen == 3U);
        assert(__builtin_popcount(atomic_load(&m->active_banks_mask)) == 3);

        /* Find the 2 free banks; turn the first into a zombie BANK_READY (gen=2 <= pres_gen=3)! */
        unsigned free_b[2] = {99U, 99U}, nf = 0U;
        for (unsigned i = 0U; i < 5U; ++i) {
            if (st[i] == 0U && nf < 2U) free_b[nf++] = i;
        }
        assert(nf == 2U);
        v71r7_host_test_set_r13_zombie_bank(free_b[0], 2U); /* Zombie: same ticket, gen=2 <= 3! */

        /* Now run 2-frame async burst: Frame 4 takes free_b[1] into pend; Frame 5 hits output_bank()
         * with 0 FREE banks and 1 zombie READY bank -> MUST reclaim free_b[0] & OVERLAP! */
        uint32_t g0 = atomic_load(&m->grades);
        uint32_t ov0 = atomic_load(&m->overlapped_frames);
        fs.async_poll_busy_reads = 6;
        g_s17_feed_left = 1U;
        g_s17_advance_on_begin_us = 0U;
        fs.on_async_begin = s17_on_async_begin;
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        fs.on_async_begin = NULL;

        assert(atomic_load(&m->grades) == g0 + 2U);
        assert(atomic_load(&m->overlapped_frames) == ov0 + 1U); /* Reclaimed zombie & preserved overlap! */
        assert(atomic_load(&m->wait_no_bank) == 0U);
        assert(fs.async_in_flight == 0);
    }

    /* --- 17b. Transient !bank && pend.active 400 us retry waiting for vsync_hook retirement --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 172U;
        v71r7_layer0_notify_lut_changed(172U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 30U, 96U);
        fill_source_frame(src2, 1280U, 852U, 34U, 100U);
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        for (int i = 0; i < 10; ++i) v71r7_layer0_vsync_hook(3U);

        /* Pin 3 banks in HW/RETIRING: Bank 0 replaced at seq=11, Bank 1 replaced at seq=12, Bank 2 IN_HW.
         * Next single vsync_hook(3U) (seq=13) retires Bank 0 -> BANK_FREE! */
        s10_enqueue_evf_frame(src1);
        for (int k = 0; k < 3; ++k) {
            env_advance_ms(50U);
            s10_enqueue_evf_frame((k & 1) ? src2 : src1);
            assert(step_bounded(1U) == V71R7_L0_OK);
            env_advance_ms(50U);
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
            if (k < 2) {
                v71r7_layer0_vsync_hook(3U);
            }
        }
        assert(__builtin_popcount(atomic_load(&m->active_banks_mask)) == 3);

        /* Grade 1 valid BANK_READY bank (gen=4 > pres_gen=3 -> ready_current==1 < 2, NOT stealable!). */
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        /* State now: 3 HW/RETIRING + 1 valid READY(gen=4) + 1 FREE! */

        /* (i) 2-frame burst: gen=5 takes sole FREE into pend; gen=6 sees !bank && pend.active!
         *     On 1st SLEEP_MS(0U) yield (250 us < 400 us), vsync_hook(3U) retires Bank 0 -> OVERLAP! */
        uint32_t g0 = atomic_load(&m->grades);
        uint32_t ov0 = atomic_load(&m->overlapped_frames);
        g_env.yield_calls = 0U;
        g_env.sleep_calls = 0U;
        g_env.sleep_ms1_calls = 0U;
        g_env.sleep_return_err = 0;
        fs.async_poll_busy_reads = 8;
        g_s17_feed_left = 1U;
        g_s17_advance_on_begin_us = 0U;
        g_s17_mode = 1;
        g_s17_yield_action_done = 0;
        g_s17_target_yield = 1U;
        fs.on_async_begin = s17_on_async_begin;
        g_env.on_sleep = s17_on_sleep;
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src2);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        fs.on_async_begin = NULL;
        g_env.on_sleep = NULL;
        g_s17_mode = 0;

        assert(g_s17_yield_action_done == 1);
        assert(atomic_load(&m->grades) == g0 + 2U);
        assert(atomic_load(&m->overlapped_frames) == ov0 + 1U); /* Preserved async overlap! */
        assert(fs.async_in_flight == 0);

        /* (ii) Timeout fallback: rebuild 3 HW + 1 READY + 1 FREE, no vsync fires in 400 us ->
         *      cleanly falls back to draining pend without hanging or leaking!
         *      Note: 3 valid READY banks {4,5,6} exist -> 1st display_hook drops gen=4 (backlog
         *      cap >=3) & presents gen=5; +1 vsync retires Bank 1; 2nd display_hook presents gen=6
         *      leaving EXACTLY 3 HW/RETIRING + 0 READY + 2 FREE! */
        env_advance_ms(50U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        v71r7_layer0_vsync_hook(3U);
        env_advance_ms(50U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        assert(__builtin_popcount(atomic_load(&m->active_banks_mask)) == 3);
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK); /* 1 valid READY -> 3 HW + 1 READY + 1 FREE! */

        uint32_t g1 = atomic_load(&m->grades);
        uint32_t ov1 = atomic_load(&m->overlapped_frames);
        uint32_t wnb1 = atomic_load(&m->wait_no_bank);
        fs.async_poll_busy_reads = 8;
        g_s17_feed_left = 1U;
        g_s17_mode = 5;
        g_s17_yield_action_done = 0;
        fs.on_async_begin = s17_on_async_begin;
        g_env.on_sleep = s17_on_sleep;
        g_env.yield_calls = 0U;
        env_advance_ms(16U);
        s10_enqueue_evf_frame(src2);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        fs.on_async_begin = NULL;
        g_env.on_sleep = NULL;
        g_s17_mode = 0;
        assert(g_s17_yield_action_done == 1);
        assert(atomic_load(&m->grades) == g1 + 2U);
        assert(atomic_load(&m->overlapped_frames) == ov1); /* Fell back cleanly to sync drain after ~1.5 ms */
        assert(atomic_load(&m->wait_no_bank) > wnb1);      /* Never stole ready_current==2 bank! */
        assert(g_env.yield_calls >= 2U);
        assert(fs.async_in_flight == 0);
    }

    /* --- 17c. FIFO oldest_ready() + EVF 3T (42 ms) jitter cushion + >=3 backlog cap + LCD/lag0 exempt --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 173U;
        v71r7_layer0_notify_lut_changed(173U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        for (int i = 0; i < 10; ++i) v71r7_layer0_vsync_hook(3U);

        /* Distinct Y source buffers: Y -> LUT (Y+10)*2 -> HDF -5 -> Grain ^3:
         * Y=20 -> 55^3=52, Y=25 -> 65^3=66, Y=30 -> 75^3=72, Y=35 -> 85^3=86,
         * Y=40 -> 95^3=92, Y=45 -> 105^3=106 */
        uint8_t *fbuf[6];
        static const uint8_t k_y_in[6]  = {20U, 25U, 30U, 35U, 40U, 45U};
        static const uint8_t k_y_out[6] = {52U, 66U, 72U, 86U, 92U, 106U};
        for (int i = 0; i < 6; ++i) {
            fbuf[i] = alloc_aligned_512(0x1C2000U);
            fill_source_frame(fbuf[i], 1280U, 852U, k_y_in[i], 100U);
        }

        /* t=0: capture gen=1 (fbuf[0]) */
        s10_enqueue_evf_frame(fbuf[0]);
        /* t=16.7ms: capture gen=2 (fbuf[1]) -> grades gen=1; ready at t=31ms -> display at t=33.4ms! */
        env_advance_us(16680U);
        s10_enqueue_evf_frame(fbuf[1]);
        assert(step_bounded(1U) == V71R7_L0_OK);
        env_advance_us(16680U); /* t=33.36 ms (2T) */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(py[0] == k_y_out[0]); /* Cold-start presented gen=1 immediately at 2T! */
        assert(atomic_load(&m->evf_substituted) == 1U && atomic_load(&m->disp_kept_current) == 0U);

        /* t=33.36ms: capture gen=3 (fbuf[2]) -> fast 15ms grade of gen=2 (age at t=50ms is 33.4ms < 42ms!) */
        s10_enqueue_evf_frame(fbuf[2]);
        assert(step_bounded(1U) == V71R7_L0_OK);
        env_advance_us(16680U); /* t=50.04 ms: gen=2 age = 33.36 ms < 42 ms, ready_count == 1 -> HOLD 1 VSync! */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(py[0] == k_y_out[0]); /* Cleanly held previous (gen=1) for 1 VSync, 0 stock-pass! */
        assert(atomic_load(&m->evf_substituted) == 1U && atomic_load(&m->disp_kept_current) == 1U);
        assert(atomic_load(&m->disp_stock_pass) == 0U);

        /* t=50.04ms: capture gen=4 (fbuf[3]) -> grades gen=3 (captured at 33.36 ms).
         * At t=66.72ms: BOTH gen=2 (age=50.04ms) AND gen=3 (age=33.36ms) are BANK_READY!
         * FIFO MUST deliver gen=2 first (NOT jump to gen=3!), then gen=3 on next VSync! */
        s10_enqueue_evf_frame(fbuf[3]);
        assert(step_bounded(1U) == V71R7_L0_OK);
        env_advance_us(16680U); /* t=66.72 ms */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(py[0] == k_y_out[1]); /* Strictly FIFO: gen=2 delivered at exact 3T (50.04 ms)! */
        assert(atomic_load(&m->last_latency_us) >= 49000U && atomic_load(&m->last_latency_us) <= 52000U);

        /* Slow 19 ms frame (gen=4 captured at 50.04 ms, finishes at 85.7 ms) ->
         * At t=83.40ms: ONLY gen=3 (age=50.04 ms >= 42 ms) is ready -> delivers gen=3 with 0 repeats! */
        env_advance_us(16680U); /* t=83.40 ms */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(py[0] == k_y_out[2]); /* gen=3 delivered at exact 3T! 0 repeats! */

        /* Now gen=4 finishes late (19 ms worker time) before t=100.08ms! */
        s10_enqueue_evf_frame(fbuf[4]); /* gen=5 releases gen=4 */
        assert(step_bounded(1U) == V71R7_L0_OK);
        env_advance_us(16680U); /* t=100.08 ms: gen=4 age = 50.04 ms >= 42 ms */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(py[0] == k_y_out[3]); /* gen=4 delivered cleanly despite 19 ms jitter! */
        assert(atomic_load(&m->evf_substituted) == 4U);
        assert(atomic_load(&m->disp_kept_current) == 1U); /* Only the 1 initial transition hold! */

        /* Backlog catch-up cap (>= 3 valid BANK_READY banks): retire HW down to 1 bank so 3 READY fit,
         * grade gen=5,6,7 without calling display_hook -> next display_hook drops gen=5, delivers gen=6! */
        v71r7_layer0_vsync_hook(3U);
        v71r7_layer0_vsync_hook(3U);
        /* Grade gen=5 (fbuf[4]), gen=6 (fbuf[5]), gen=7 (fbuf[0]) */
        env_advance_us(16680U);
        s10_enqueue_evf_frame(fbuf[5]); /* gen=6 -> grades gen=5 (fbuf[4], k_y_out[4]=92) */
        assert(step_bounded(1U) == V71R7_L0_OK);
        env_advance_us(16680U);
        s10_enqueue_evf_frame(fbuf[0]); /* gen=7 -> grades gen=6 (fbuf[5], k_y_out[5]=102) */
        assert(step_bounded(1U) == V71R7_L0_OK);
        env_advance_us(16680U);
        s10_enqueue_evf_frame(fbuf[1]); /* gen=8 -> grades gen=7 (fbuf[0], k_y_out[0]=52) */
        assert(step_bounded(1U) == V71R7_L0_OK);

        /* 3 valid BANK_READY banks {5,6,7} -> MUST drop oldest (5) and deliver 6 (106), then 7 (52) at 3T! */
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(py[0] == k_y_out[5]); /* gen=6 delivered! gen=5 dropped to BANK_FREE! */
        env_advance_us(33360U); /* Advance gen=7 to 3T (50.04 ms >= 42 ms) */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(py[0] == k_y_out[0]); /* gen=7 delivered at 3T! */

        /* LCD exemption: LCD NEVER triggers 3T hold even when 2nd frame age == 20 ms < 42 ms! */
        env_set_route_lcd();
        fill_source_frame(src1, 1024U, 682U, 20U, 100U);
        fill_source_frame(src2, 1024U, 682U, 30U, 100U);
        _Alignas(8) uint8_t pkt[0x40], lcd_desc[0x140];
        uint64_t rect = 0U, stamp = 17300U;
        build_display_desc(lcd_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);
        /* Retire EVF banks cross-route */
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
        env_advance_ms(120U);
        for (int i = 0; i < 4; ++i) v71r7_layer0_vsync_hook(0U);
        assert(atomic_load(&m->active_banks_mask) == 0U);

        uint32_t kept_lcd0 = atomic_load(&m->disp_kept_current);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        env_advance_ms(10U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U); /* LCD frame 1 */
        env_advance_ms(15U); /* LCD frame 2 age = 25 ms < 42 ms! */
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U); /* MUST present immediately, NO 3T hold! */
        assert(atomic_load(&m->lcd_substituted) == 2U);
        assert(atomic_load(&m->disp_kept_current) == kept_lcd0);

        /* EVF source_lag==0 exemption: NEVER triggers 3T hold! */
        env_set_route_evf();
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        env_advance_ms(120U);
        for (int i = 0; i < 4; ++i) v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_set_source_lag(0U) == V71R7_L0_OK);
        uint32_t evf_sub0 = atomic_load(&m->evf_substituted);
        uint32_t kept_l0 = atomic_load(&m->disp_kept_current);
        s10_enqueue_evf_frame(fbuf[0]);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        env_advance_ms(16U); /* age = 16 ms < 42 ms */
        s10_enqueue_evf_frame(fbuf[1]);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U); /* MUST present immediately under lag=0! */
        assert(atomic_load(&m->evf_substituted) == evf_sub0 + 2U);
        assert(atomic_load(&m->disp_kept_current) == kept_l0);

        for (int i = 0; i < 6; ++i) free(fbuf[i]);
    }

    /* --- 17d. Worker-throughput pacing (grades, NOT evf_substituted): display drops NEVER lock 30! --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 174U;
        v71r7_layer0_notify_lut_changed(174U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 40U, 100U);
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        for (int i = 0; i < 10; ++i) v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src1); /* Lead frame */

        /* 6 consecutive 500 ms windows: worker grades ALL 30/30 frames, while display_hook is
         * only called 18/30 times (40% display drop!). Under r12 this locked 30 fps; under r13
         * grades==30 -> missed==0 -> ZERO slow streak, ZERO 30-fps lock! */
        for (int w = 0; w < 6; ++w) {
            uint64_t start_ms = g_env.tick / (g_env.freq / 1000U);
            for (uint32_t i = 0U; i < 30U; ++i) {
                uint64_t want_ms = start_ms + ((uint64_t)(i + 1U) * 482U) / 30U;
                uint64_t cur_ms = g_env.tick / (g_env.freq / 1000U);
                if (cur_ms < want_ms) env_advance_ms(want_ms - cur_ms);
                v71r7_layer0_vsync_hook(3U);
                s10_enqueue_evf_frame(src1);
                assert(step_bounded(1U) == V71R7_L0_OK); /* Worker grades 30/30! */
                if (((uint64_t)(i + 1U) * 18U) / 30U > ((uint64_t)i * 18U) / 30U) {
                    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U); /* Display only 18/30! */
                }
            }
            uint64_t cur_ms = g_env.tick / (g_env.freq / 1000U);
            if (cur_ms < start_ms + 502U) env_advance_ms((start_ms + 502U) - cur_ms);
            assert(step_bounded(1U) == V71R7_L0_OK);
        }
        uint8_t p30 = 99U, streak = 99U;
        uint32_t switches = 99U;
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r12_state(NULL, NULL, NULL, &streak);
        assert(p30 == 0U && streak == 0U && switches == 0U);

        /* Also verify 30 fps source (15 src in 500 ms, 10 graded) NEVER locks 30! */
        for (int w = 0; w < 5; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 15U, 10U, 33U);
        }
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 0U && switches == 0U);

        /* Also verify probe60 PASSES when worker grades 60/60 even if display only swaps 45/60! */
        for (int w = 0; w < 4; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 20U, 17U); /* Truly slow worker -> Mode 1 */
        }
        for (int w = 0; w < 4; ++w) {
            pump_evf_delivery_window(src1, evf_desc, 30U, 15U, 17U); /* Dwell 2 s -> Mode 2 (probe60) */
        }
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        assert(p30 == 2U);
        pump_evf_window_ms(src1, evf_desc, 12U, 12U, 202U); /* Warmup */
        uint64_t pstart = g_env.tick / (g_env.freq / 1000U);
        for (uint32_t i = 0U; i < 60U; ++i) {
            uint64_t want_ms = pstart + ((uint64_t)(i + 1U) * 982U) / 60U;
            uint64_t cur_ms = g_env.tick / (g_env.freq / 1000U);
            if (cur_ms < want_ms) env_advance_ms(want_ms - cur_ms);
            v71r7_layer0_vsync_hook(3U);
            s10_enqueue_evf_frame(src1);
            assert(step_bounded(1U) == V71R7_L0_OK); /* Worker grades 60/60! */
            if (((uint64_t)(i + 1U) * 45U) / 60U > ((uint64_t)i * 45U) / 60U) {
                assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U); /* Display only 45/60! */
            }
        }
        uint64_t pcur = g_env.tick / (g_env.freq / 1000U);
        if (pcur < pstart + 1002U) env_advance_ms((pstart + 1002U) - pcur);
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        assert(p30 == 0U); /* probe60 PASSED cleanly despite display skips! */
    }

    /* --- 17e. COOP_SLICE_US overlap preservation, XM6-flight-hidden preview_delay & 6500 us fast-yield --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 175U;
        v71r7_layer0_notify_lut_changed(175U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 30U, 96U);
        fill_source_frame(src2, 1280U, 852U, 34U, 100U);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        g_s17_fs = &fs;

        /* (i) COOP_SLICE_US (>= 48 ms) crossed INSIDE evf_wait_pend_or_source() MUST NOT abort
         *     overlap! Frame 1 LUT takes 47.5 ms (< 48 ms), then 3 yields cross 48 ms inside
         *     evf_wait_pend_or_source() and deliver N+1 -> MUST OVERLAP! Then after Frame 2
         *     begin_hdf_nv12() (slice_us >= 48 ms, !next_ready), preview_delay() hides inside
         *     XM6 flight (SLEEP_MS(1U) >= 1)! */
        g_env.lut_cost_us = 47500U;
        fs.async_poll_busy_reads = 10;
        g_env.sleep_calls = 0U;
        g_env.yield_calls = 0U;
        g_env.sleep_ms1_calls = 0U;
        g_s17_mode = 2;
        g_s17_yield_action_done = 0;
        g_s17_target_yield = 3U; /* Yield 1: 47.75ms, Yield 2: 48.0ms (>=COOP_SLICE_US!), Yield 3: 48.25ms feeds N+1! */
        g_env.on_sleep = s17_on_sleep;
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        g_env.on_sleep = NULL;
        g_s17_mode = 0;
        assert(g_env.sleep_ms1_calls >= 1U); /* Mandatory RTOS dly_tsk(1) executed inside XM6 flight! */
        assert(g_s17_yield_action_done == 1);
        assert(atomic_load(&m->grades) == 2U);
        assert(atomic_load(&m->overlapped_frames) == 1U); /* Overlap 100% preserved across COOP_SLICE_US! */

        /* (ii) Backlog case: N+1 IS already ready on BOTH frames (r14 32 ms / 48 ms ceiling)!
         *      Frame 1 (slice=36 ms in [32 ms, 48 ms), next_ready=1) -> MUST skip SLEEP_MS(1U) and overlap!
         *      Frame 2 (slice=72 ms >= 48 ms COOP_SLICE_US, next_ready=1) -> MUST sleep for RTOS watchdog! */
        g_env.lut_cost_us = 36000U;
        fs.async_poll_busy_reads = 6;
        g_s17_feed_left = 2U; /* Enqueue N+1 on BOTH begin_hdf calls so next_ready == 1 on both! */
        g_s17_advance_on_begin_us = 0U;
        fs.on_async_begin = s17_on_async_begin;
        g_env.sleep_ms1_calls = 0U;
        g_env.sleep_calls = 0U;
        g_s17_mode = 3; /* Stop immediately on first SLEEP_MS(1U) */
        g_env.on_sleep = s17_on_sleep;
        uint32_t g_b0 = atomic_load(&m->grades);
        uint32_t ov_b0 = atomic_load(&m->overlapped_frames);
        env_advance_ms(20U);
        s10_enqueue_evf_frame(src1);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        fs.on_async_begin = NULL;
        g_env.on_sleep = NULL;
        g_s17_mode = 0;
        g_env.sleep_return_err = 0;
        /* Frame 1 (36 ms, next_ready=1) skipped sleep -> overlapped Frame 2 -> Frame 2 crossed 72 ms >= 48 ms -> slept! */
        assert(atomic_load(&m->grades) == g_b0 + 2U);
        assert(atomic_load(&m->overlapped_frames) == ov_b0 + 1U);
        assert(g_env.sleep_ms1_calls == 1U); /* Strictly enforced COOP_SLICE_US (48 ms) ceiling! */

        /* (iii) evf_fast_yield_source() 6500 us cap catches N+1 arriving at 4500 us with 0 SLEEP_MS(1U)! */
        g_env.lut_cost_us = 1000U;
        fs.async_poll_busy_reads = 0;
        assert(step_bounded(1U) == V71R7_L0_OK); /* Drain leftover backlog frame from 17e(ii) */
        g_env.sleep_calls = 0U;
        g_env.yield_calls = 0U;
        g_env.sleep_ms1_calls = 0U;
        g_env.sleep_return_err = 0;
        g_s17_mode = 4;
        g_s17_yield_action_done = 0;
        g_s17_target_yield = 18U; /* 18 * 250 us = 4500 us (> old 2500 us, < new 6500 us!) */
        g_env.on_sleep = s17_on_sleep;
        uint32_t g_y0 = atomic_load(&m->grades);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        g_env.on_sleep = NULL;
        g_s17_mode = 0;
        g_env.sleep_return_err = 0;
        assert(g_s17_yield_action_done == 1);
        assert(atomic_load(&m->grades) == g_y0 + 1U);
        assert(g_env.sleep_ms1_calls == 0U); /* ZERO dly_tsk(1) overshoot at 4500 us wait! */
        assert(g_env.yield_calls >= 18U);
        g_s17_fs = NULL;
    }

    /* --- 17f. Quarter-band overlap LUT polling drains pend after 1/4 (0..212) when XM6 finishes early --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 176U;
        v71r7_layer0_notify_lut_changed(176U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        fill_source_frame(src1, 1280U, 852U, 26U, 92U);
        fill_source_frame(src2, 1280U, 852U, 36U, 100U);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

        /* async_poll_busy_reads = 2: busy at have_source: + busy before 3/4 overlap band (0..638),
         * then drains pend and finishes tail 638..852 (2 SMP barriers instead of 4)! */
        fs.async_poll_busy_reads = 2;
        g_s17_feed_left = 1U;
        g_s17_advance_on_begin_us = 0U;
        fs.on_async_begin = s17_on_async_begin;
        g_env.lut_row_calls = 0U;
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(step_bounded(1U) == V71R7_L0_OK);
        fs.on_async_begin = NULL;

        assert(atomic_load(&m->grades) == 2U);
        assert(atomic_load(&m->overlapped_frames) == 1U);
        int saw_0_638 = 0, saw_638_852 = 0;
        for (uint32_t i = 0U; i < g_env.lut_row_calls && i < 32U; ++i) {
            if (g_env.lut_first_rows[i] == 0U && g_env.lut_end_rows[i] == 638U) saw_0_638 = 1;
            if (g_env.lut_first_rows[i] == 638U && g_env.lut_end_rows[i] == 852U) saw_638_852 = 1;
        }
        assert(saw_0_638 && saw_638_852);
    }

    g_s17_src1 = NULL;
    g_s17_src2 = NULL;
    free(src1);
    free(src2);
    free(src3);
    printf("  PASS (17a zombie reclaim, 17b 400us bank retry, 17c FIFO+3T+backlog+LCD/lag0, 17d grades pacing, 17e COOP_SLICE+hidden sleep+6.5ms yield, 17f quarter-LUT)\n");
}

/* ============================================================================
 * Suite 18: V71.7-r14 Steady-State Full-5-Bank Pre-VSync Race, Post-Skip 3T
 *           Hold, and Strict 48 ms COOP_SLICE_US Watchdog/AF Ceiling
 *   18a: 68 consecutive 60 Hz EVF VSyncs (T = 16,683 us) with enqueue_hook at
 *        k*T, worker output_bank() at k*T + 10 us BEFORE vsync_hook + display_hook
 *        at k*T + 90 us, mixing 14.5 ms early frames (pend.active == 0,
 *        ready_current == 2) and 18+ ms overlapping frames (pend.active == 1):
 *        ZERO stolen g-1 frames, 0 skipped generations, 0 steady-state repeats!
 *        Plus Phase 2 (1-tick SLEEP_MS(0U)) fallback when VSync arrives at +500 us.
 *   18b: hold_3t across a skipped source frame (presented_generation = 10,
 *        source 11 skipped, gen = 12 arrives at 33.4 ms < 42 ms -> held to 50.1 ms!)
 *   18c: Strict 48 ms COOP_SLICE_US ceiling (32 ms opportunistic inside XM6 flight
 *        when !next_ready, 48 ms unconditional ceiling even when next_ready == 1,
 *        and evf_fast_yield_source() 48 ms ceiling)
 * ============================================================================ */

enum { S18_VSYNCS = 68U, S18_PERIOD_US = 16683U };

static struct {
    uint64_t    t0_tick;
    uint32_t    total_vsyncs;
    uint32_t    next_enq_k;
    uint32_t    next_disp_k;
    uint32_t    disp_delay_us;
    uint64_t    xm6_done_us;
    uint64_t    cur_frame_enq_us;
    MockFilmSim *fs;
    uint8_t    *src_ring[8];
    _Alignas(8) uint8_t evf_desc[0x140];
    uint64_t    pgen_at_vsync[S18_VSYNCS + 4U];
    uint32_t    kept_at_vsync[S18_VSYNCS + 4U];
    uint32_t    subs_at_vsync[S18_VSYNCS + 4U];
    uint32_t    saw_5bank_2ready_race;
    uint32_t    saw_5bank_pend_race;
    uint64_t    last_race_sampled_k;
} g_s18;

static uint64_t s18_now_us(void)
{
    return (g_env.tick - g_s18.t0_tick) / 24ULL;
}

static void s18_step_hw_until(uint64_t target_us)
{
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    for (;;) {
        uint64_t enq_us = (g_s18.next_enq_k < g_s18.total_vsyncs)
                              ? ((uint64_t)g_s18.next_enq_k * S18_PERIOD_US)
                              : UINT64_MAX;
        uint64_t disp_us = (g_s18.next_disp_k < g_s18.total_vsyncs)
                               ? ((uint64_t)g_s18.next_disp_k * S18_PERIOD_US + g_s18.disp_delay_us)
                               : UINT64_MAX;
        uint64_t ev_us = (enq_us <= disp_us) ? enq_us : disp_us;
        if (ev_us > target_us) {
            break;
        }
        uint64_t ev_tick = g_s18.t0_tick + ev_us * 24ULL;
        if (ev_tick > g_env.tick) {
            g_env.tick = ev_tick;
        }
        if (enq_us <= disp_us) {
            uint32_t k = g_s18.next_enq_k++;
            s10_enqueue_evf_frame(g_s18.src_ring[k & 7U]);
        } else {
            uint32_t k = g_s18.next_disp_k++;
            v71r7_layer0_vsync_hook(3U);
            assert(v71r7_layer0_display_hook(2U, g_s18.evf_desc) == 1U);
            if (k < S18_VSYNCS + 4U && m) {
                g_s18.pgen_at_vsync[k] = atomic_load(&m->last_presented_generation);
                g_s18.kept_at_vsync[k] = atomic_load(&m->disp_kept_current);
                g_s18.subs_at_vsync[k] = atomic_load(&m->evf_substituted);
            }
        }
    }
    uint64_t tgt_tick = g_s18.t0_tick + target_us * 24ULL;
    if (tgt_tick > g_env.tick) {
        g_env.tick = tgt_tick;
    }
}

static int s18_poll_hdf(void *ctx)
{
    (void)ctx;
    return s18_now_us() >= g_s18.xm6_done_us ? 1 : 0;
}

static void s18_on_copy_smp(uint32_t rows)
{
    (void)rows;
    /* 3 bands * 600 us = 1.8 ms SMP copy */
    s18_step_hw_until(s18_now_us() + 600ULL);
}

static void s18_on_lut_done(uint32_t first_row, uint32_t end_row)
{
    uint32_t span = (end_row >= first_row) ? (end_row - first_row) : 0U;
    uint64_t cost_us = (3600ULL * span) / 852ULL; /* 3.6 ms full-frame LUT (~900 us per quarter) */
    s18_step_hw_until(s18_now_us() + cost_us);
}

static void s18_on_async_begin(void *fs_ptr, uint32_t call_idx)
{
    (void)fs_ptr;
    uint64_t now_u = s18_now_us();
    /* Current EVF frame started at k*T + 10..90 us; begin_hdf runs at k*T + ~5.5 ms:
     * Mix early-finishing frames (14.5 ms < 16.683 ms -> pend.active == 0, ready_current == 2!)
     * and overlapping frames (18.5 ms > 16.683 ms -> pend.active == 1 at next (k+1)*T + 10 us!). */
    uint64_t base_u = (now_u / S18_PERIOD_US) * S18_PERIOD_US;
    int is_overlap_frame = (call_idx >= 3U) && ((call_idx % 3U) == 0U);
    g_s18.xm6_done_us = base_u + (is_overlap_frame ? 18500ULL : 14500ULL);
    s18_step_hw_until(now_u + 100ULL);
}

static void s18_on_async_finish(void *fs_ptr, uint32_t call_idx)
{
    (void)fs_ptr; (void)call_idx;
    uint64_t now_u = s18_now_us();
    if (now_u < g_s18.xm6_done_us) {
        now_u = g_s18.xm6_done_us;
    }
    s18_step_hw_until(now_u + 200ULL);
}

static void s18_on_cpu_relax(uint32_t relax_idx)
{
    (void)relax_idx;
    uint64_t now_u = s18_now_us();
    uint64_t cur_k = now_u / S18_PERIOD_US;
    if (cur_k != g_s18.last_race_sampled_k &&
        (now_u % S18_PERIOD_US) < g_s18.disp_delay_us) {
        uint32_t st[5] = {0};
        uint64_t gn[5] = {0}, pgen = 0U;
        v71r7_host_test_get_r13_banks(st, gn, &pgen);
        unsigned n_hw = 0U, n_ready = 0U, n_work = 0U;
        for (unsigned i = 0U; i < 5U; ++i) {
            if (st[i] == 3U || st[i] == 4U) ++n_hw;
            else if (st[i] == 2U && gn[i] > pgen) ++n_ready;
            else if (st[i] == 1U) ++n_work;
        }
        if (n_hw == 3U && n_ready == 2U && n_work == 0U) {
            ++g_s18.saw_5bank_2ready_race;
            g_s18.last_race_sampled_k = cur_k;
        } else if (n_hw == 3U && n_ready == 1U && n_work == 1U) {
            ++g_s18.saw_5bank_pend_race;
            g_s18.last_race_sampled_k = cur_k;
        }
    }
    s18_step_hw_until(now_u + 20ULL);
}

static int s18_custom_sleep(uint32_t ms, uint32_t sleep_idx)
{
    (void)sleep_idx;
    uint64_t now_u = s18_now_us();
    if (ms > 0U) {
        /* RTOS dly_tsk(1) hidden inside XM6 flight (~0.9 ms next tick) */
        s18_step_hw_until(now_u + 900ULL);
        return 0;
    }
    if (g_s18.next_enq_k >= g_s18.total_vsyncs &&
        g_s18.next_disp_k >= g_s18.total_vsyncs &&
        (!g_s18.fs || !g_s18.fs->async_in_flight)) {
        g_env.sleep_return_err = 1;
        return -1;
    }
    /* Inside evf_wait_output_bank Phase 2 when next_enq_k already fired at k*T,
     * advance 250 us so delayed vsync_hook (+500 us) is caught cleanly! */
    if (g_s18.next_disp_k < g_s18.next_enq_k && g_s18.next_disp_k < g_s18.total_vsyncs) {
        uint64_t disp_u = (uint64_t)g_s18.next_disp_k * S18_PERIOD_US + g_s18.disp_delay_us;
        if (now_u < disp_u) {
            uint64_t step_u = now_u + 260ULL;
            s18_step_hw_until(step_u);
            return 0;
        }
    }
    /* If XM6 completes BEFORE next enqueue_hook, wake right when XM6 finishes! */
    uint64_t next_enq_u = (g_s18.next_enq_k < g_s18.total_vsyncs)
                              ? ((uint64_t)g_s18.next_enq_k * S18_PERIOD_US)
                              : UINT64_MAX;
    if (g_s18.fs && g_s18.fs->async_in_flight &&
        g_s18.xm6_done_us > now_u && g_s18.xm6_done_us < next_enq_u &&
        g_s18.xm6_done_us <= now_u + 500ULL) {
        s18_step_hw_until(g_s18.xm6_done_us);
        return 0;
    }
    /* When next_enq_k * T falls within this sub-ms yield, land at EXACT k*T + 10 us
     * so worker ALWAYS attempts output_bank() 80 us BEFORE vsync_hook + display_hook! */
    if (next_enq_u != UINT64_MAX && next_enq_u + 10ULL > now_u &&
        next_enq_u <= now_u + 500ULL) {
        s18_step_hw_until(next_enq_u + 10ULL);
        return 0;
    }
    s18_step_hw_until(now_u + 250ULL);
    return 0;
}

static uint32_t g_s18c_stop_on_ms1 = 0U;
static uint32_t g_s18c_feed_left = 0U;
static uint8_t *g_s18c_src1 = NULL;
static uint8_t *g_s18c_src2 = NULL;

static void s18c_on_async_begin(void *fs_ptr, uint32_t call_idx)
{
    (void)fs_ptr;
    if (g_s18c_feed_left > 0U && g_s18c_src1 && g_s18c_src2) {
        --g_s18c_feed_left;
        s10_enqueue_evf_frame((call_idx & 1U) ? g_s18c_src2 : g_s18c_src1);
    }
}

static void s18c_on_sleep(uint32_t ms, uint32_t idx)
{
    (void)idx;
    if (ms == 1U && g_s18c_stop_on_ms1) {
        g_env.sleep_return_err = 1;
    }
}

static void test_suite18_r14_full_5bank_pre_vsync_race_and_3t_skip(void)
{
    printf("[Suite 18] V71.7-r14 68-VSync full-5-bank pre-VSync race, post-skip 3T hold & strict 48ms COOP_SLICE_US...\n");

    /* --- 18a(i). 68 consecutive 60 Hz EVF VSyncs (T = 16,683 us):
     *             enqueue_hook at k*T, output_bank() at k*T + 10 us, vsync+display at k*T + 90 us,
     *             mixing 14.5 ms early frames (pend.active == 0, ready_current == 2) and 18.5 ms
     *             overlapping frames (pend.active == 1): ZERO stolen g-1 frames, 0 skips, 0 repeats! --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 181U;
        v71r7_layer0_notify_lut_changed(181U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        fs.fused_reply_flags = V71R7_XM6_FUSED_OUT_GRAIN;
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK); /* Allocate workspace */

        /* Prime 4 MiB LUT cache before starting real-time 60 Hz race */
        uint8_t *prime_buf = alloc_aligned_512(0x1C2000U);
        fill_source_frame(prime_buf, 1280U, 852U, 30U, 100U);
        env_set_route_lcd();
        _Alignas(8) uint8_t pkt[0x40], lcd_desc[0x140];
        uint64_t rect = 0U, stmp = 18000U;
        build_display_desc(lcd_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U,
                             (uintptr_t)prime_buf, (uintptr_t)(prime_buf + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stmp,
                                         (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stmp;
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stmp,
                                         (void *)v71r7_host_stock_complete_cb()) == 1U);
        assert(step_bounded(1U) == V71R7_L0_OK);
        free(prime_buf);

        /* Re-enter clean EVF route with 4 MiB LUT cache already hot */
        env_set_route_evf();
        env_advance_ms(50U);
        assert(step_bounded(1U) == V71R7_L0_OK);
        for (int i = 0; i < 10; ++i) {
            v71r7_layer0_vsync_hook(3U);
        }

        fs.async_begin_calls = 0U;
        fs.custom_poll_hdf = s18_poll_hdf;
        fs.on_async_begin = s18_on_async_begin;
        fs.on_async_finish = s18_on_async_finish;

        memset(&g_s18, 0, sizeof(g_s18));
        g_s18.t0_tick = g_env.tick;
        g_s18.total_vsyncs = S18_VSYNCS;
        g_s18.disp_delay_us = 90U;
        g_s18.fs = &fs;
        g_s18.last_race_sampled_k = UINT64_MAX;
        build_display_desc(g_s18.evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        for (unsigned i = 0U; i < 8U; ++i) {
            g_s18.src_ring[i] = alloc_aligned_512(0x1C2000U);
            fill_source_frame(g_s18.src_ring[i], 1280U, 852U, (uint8_t)(20U + i * 5U), 100U);
        }

        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        uint32_t subs0 = atomic_load(&m->evf_substituted);
        uint32_t kept0 = atomic_load(&m->disp_kept_current);
        uint32_t wnb0  = atomic_load(&m->wait_no_bank);
        uint32_t ov0   = atomic_load(&m->overlapped_frames);

        g_env.on_copy_smp = s18_on_copy_smp;
        g_env.on_lut_done = s18_on_lut_done;
        g_env.on_cpu_relax = s18_on_cpu_relax;
        g_env.custom_sleep = s18_custom_sleep;
        g_env.sleep_ms1_calls = 0U;

        /* Advance to k=1*T + 10 us (gen=1 & gen=2 enqueued, 80 us BEFORE VSync #1!) and run! */
        s18_step_hw_until(S18_PERIOD_US + 10ULL);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);

        g_env.on_copy_smp = NULL;
        g_env.on_lut_done = NULL;
        g_env.on_cpu_relax = NULL;
        g_env.custom_sleep = NULL;
        g_env.sleep_return_err = 0;

        /* Verify ALL 68 VSyncs executed, BOTH steady-state 5-bank pre-VSync races hit repeatedly! */
        assert(g_s18.next_disp_k == S18_VSYNCS);
        assert(fs.async_in_flight == 0);
        assert(g_s18.saw_5bank_2ready_race >= 30U); /* Early 14.5ms pend==0, ready_current==2 race! */
        assert(g_s18.saw_5bank_pend_race >= 15U);   /* Overlap 18.5ms pend==1, ready_current==1 race! */
        assert(atomic_load(&m->overlapped_frames) >= ov0 + 15U);
        assert(atomic_load(&m->wait_no_bank) == wnb0); /* ZERO wait_no_bank fallbacks! */
        assert(g_env.sleep_ms1_calls >= 15U);          /* Opportunistic 32ms RTOS sleep ran inside XM6 flight! */

        /* Cold start: k=2 presents gen=1 at 2T; k=3 holds gen=1 for 1 VSync (3T lock);
         * k=4..67 MUST advance presented_generation strictly +1 on EVERY SINGLE VSYNC (2..65)
         * with ZERO stolen g-1 frames, ZERO skipped generations, and ZERO extra repeats! */
        assert(g_s18.pgen_at_vsync[2] == 1U);
        assert(g_s18.pgen_at_vsync[3] == 1U); /* Single cold-start 2T -> 3T lock hold */
        for (uint32_t k = 4U; k < S18_VSYNCS; ++k) {
            uint64_t expected_gen = (uint64_t)(k - 2U);
            assert(g_s18.pgen_at_vsync[k] == expected_gen);
        }
        assert(atomic_load(&m->evf_substituted) - subs0 == 65U); /* gen 1..65 all presented! */
        assert(atomic_load(&m->disp_kept_current) - kept0 == 1U); /* ZERO steady-state repeats! */

        uint8_t p30 = 99U;
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        assert(p30 == 0U);

        /* --- 18a(ii). Phase 2 (1-tick SLEEP_MS(0U)) fallback when VSync arrives at +500 us (> 250 us)
         *              with pend.active == 0 and ready_current == 2 -> STILL 0 stolen g-1 frames! --- */
        g_s18.disp_delay_us = 500U; /* > 250 us Phase 1 window, < 1500 us Phase 2 window! */
        g_s18.total_vsyncs = S18_VSYNCS + 3U;
        g_s18.saw_5bank_2ready_race = 0U;
        g_s18.last_race_sampled_k = UINT64_MAX;
        g_env.on_copy_smp = s18_on_copy_smp;
        g_env.on_lut_done = s18_on_lut_done;
        g_env.on_cpu_relax = s18_on_cpu_relax;
        g_env.custom_sleep = s18_custom_sleep;
        uint32_t y_before = g_env.yield_calls;
        s18_step_hw_until((uint64_t)S18_VSYNCS * S18_PERIOD_US + 10ULL);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        g_env.on_copy_smp = NULL;
        g_env.on_lut_done = NULL;
        g_env.on_cpu_relax = NULL;
        g_env.custom_sleep = NULL;
        g_env.sleep_return_err = 0;

        assert(g_s18.saw_5bank_2ready_race >= 1U);
        assert(g_env.yield_calls > y_before);
        assert(atomic_load(&m->wait_no_bank) == wnb0);
        for (uint32_t k = S18_VSYNCS; k < S18_VSYNCS + 3U; ++k) {
            assert(g_s18.pgen_at_vsync[k] == (uint64_t)(k - 2U)); /* 66, 67, 68 strictly +1! */
        }
        assert(atomic_load(&m->disp_kept_current) - kept0 == 1U);

        for (unsigned i = 0U; i < 8U; ++i) {
            free(g_s18.src_ring[i]);
            g_s18.src_ring[i] = NULL;
        }
        g_s18.fs = NULL;
    }

    /* --- 18b. hold_3t across a skipped source frame (presented_generation = 10, source 11 skipped,
     *          gen = 12 arrives early at 33.37 ms < 42 ms -> held cleanly to 50.05 ms!) --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 182U;
        v71r7_layer0_notify_lut_changed(182U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        for (int i = 0; i < 10; ++i) v71r7_layer0_vsync_hook(3U);

        /* Y=20 -> 52, Y=30 -> 72, Y=40 -> 92 */
        uint8_t *src_a = alloc_aligned_512(0x1C2000U);
        uint8_t *src_12 = alloc_aligned_512(0x1C2000U);
        uint8_t *src_13 = alloc_aligned_512(0x1C2000U);
        fill_source_frame(src_a,  1280U, 852U, 20U, 100U);
        fill_source_frame(src_12, 1280U, 852U, 30U, 100U);
        fill_source_frame(src_13, 1280U, 852U, 40U, 100U);

        /* Advance cleanly until presented_generation == 10 (bank in HW has gen=10, pixel=52) */
        s10_enqueue_evf_frame(src_a); /* gen=1 */
        for (uint32_t g = 1U; g <= 10U; ++g) {
            env_advance_us(16683U);
            s10_enqueue_evf_frame(src_a); /* gen = g+1 (after loop: gen=11 is in history!) */
            assert(step_bounded(1U) == V71R7_L0_OK); /* grades gen = g */
            env_advance_us(33366U); /* >= 50 ms so each frame presents immediately */
            v71r7_layer0_vsync_hook(3U);
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
            assert(atomic_load(&m->last_presented_generation) == g);
        }
        assert(atomic_load(&m->last_presented_generation) == 10U);

        /* Skip source gen=11: enqueue gen=12 (src_12) at T_12, then gen=13 (src_13) at T_12 + 16.683 ms
         * BEFORE worker runs, so worker skips gen=11 and grades gen=12! */
        env_advance_us(16683U);
        s10_enqueue_evf_frame(src_12); /* gen = 12 captured NOW */
        env_advance_us(16683U);        /* age(gen=12) = 16.683 ms (1T) */
        s10_enqueue_evf_frame(src_13); /* gen = 13 -> releases gen=12 (gen=11 skipped!) */
        assert(step_bounded(1U) == V71R7_L0_OK);

        /* Advance to 2T (33.366 ms < 42 ms) for gen=12:
         * gen=12 == presented_generation + 2 (> presented_generation)!
         * MUST hold gen=10 for 1 VSync instead of jumping early at 2T! */
        uint32_t kept_b = atomic_load(&m->disp_kept_current);
        uint32_t sp_b = atomic_load(&m->disp_stock_pass);
        env_advance_us(16683U); /* age(gen=12) = 33.366 ms < 42 ms */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(atomic_load(&m->last_presented_generation) == 10U); /* Held gen=10 cleanly! */
        assert(py[0] == 52U);
        assert(atomic_load(&m->disp_kept_current) == kept_b + 1U);
        assert(atomic_load(&m->disp_stock_pass) == sp_b);

        /* Grade gen=13 (captured 1T after gen=12) and advance 1 more VSync (+16.683 ms):
         * gen=12 reaches 3T (50.049 ms >= 42 ms) -> presents gen=12, then next VSync presents gen=13
         * with ZERO extra disp_kept_current repeat! */
        s10_enqueue_evf_frame(src_a); /* gen = 14 -> releases gen=13 */
        assert(step_bounded(1U) == V71R7_L0_OK);
        env_advance_us(16683U); /* age(gen=12) = 50.049 ms, age(gen=13) = 33.366 ms */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(atomic_load(&m->last_presented_generation) == 12U);
        assert(py[0] == 72U);
        assert(atomic_load(&m->last_latency_us) >= 49000U && atomic_load(&m->last_latency_us) <= 52000U);

        env_advance_us(16683U); /* age(gen=13) = 50.049 ms >= 42 ms */
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(atomic_load(&m->last_presented_generation) == 13U);
        assert(py[0] == 92U);
        assert(atomic_load(&m->disp_kept_current) == kept_b + 1U); /* Zero repeat between gen=12 & 13! */

        free(src_a);
        free(src_12);
        free(src_13);
    }

    /* --- 18c. Strict 48 ms COOP_SLICE_US ceiling (32 ms opportunistic when !next_ready,
     *          48 ms unconditional ceiling even when next_ready == 1, plus evf_fast_yield_source) --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 183U;
        v71r7_layer0_notify_lut_changed(183U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);

        uint8_t *src1 = alloc_aligned_512(0x1C2000U);
        uint8_t *src2 = alloc_aligned_512(0x1C2000U);
        fill_source_frame(src1, 1280U, 852U, 30U, 96U);
        fill_source_frame(src2, 1280U, 852U, 34U, 100U);
        g_s18c_src1 = src1;
        g_s18c_src2 = src2;
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

        /* (i) 32 ms opportunistic inside XM6 flight when !next_ready:
         *     lut_cost_us = 33000U (>= 32 ms, < 48 ms), next_ready == 0 -> sleeps immediately! */
        g_env.lut_cost_us = 33000U;
        fs.async_poll_busy_reads = 4;
        g_s18c_stop_on_ms1 = 1U;
        g_env.sleep_ms1_calls = 0U;
        g_env.sleep_return_err = 0;
        g_env.on_sleep = s18c_on_sleep;
        s10_enqueue_evf_frame(src1);
        s10_enqueue_evf_frame(src2);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        g_env.on_sleep = NULL;
        g_env.sleep_return_err = 0;
        assert(g_env.sleep_ms1_calls == 1U); /* Slept at 33 ms inside XM6 flight when !next_ready! */
        assert(atomic_load(&m->grades) == 1U);

        /* (ii) Hard 48 ms ceiling on single >= 48 ms frame EVEN WHEN next_ready == 1! */
        g_env.lut_cost_us = 48500U;
        fs.async_poll_busy_reads = 4;
        g_s18c_feed_left = 2U; /* next_ready == 1 at begin_hdf! */
        fs.on_async_begin = s18c_on_async_begin;
        g_env.sleep_ms1_calls = 0U;
        g_env.sleep_return_err = 0;
        g_env.on_sleep = s18c_on_sleep;
        env_advance_ms(20U);
        s10_enqueue_evf_frame(src1);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        fs.on_async_begin = NULL;
        g_env.on_sleep = NULL;
        g_env.sleep_return_err = 0;
        /* Stopped on Frame 1's SLEEP_MS(1U) (exit drain completed Frame 1, did NOT start Frame 2)! */
        assert(g_env.sleep_ms1_calls == 1U);
        assert(atomic_load(&m->grades) == 2U);

        /* (iii) evf_fast_yield_source() strict 48 ms ceiling:
         *       Frame takes 30 ms before begin_hdf (< 32 ms opportunistic threshold!), then
         *       finish_hdf takes 19 ms -> slice_us == 49 ms >= 48 ms COOP_SLICE_US when entering
         *       wait_no_source -> evf_fast_yield_source() returns 0 IMMEDIATELY (0 extra yields)
         *       and calls preview_delay() (SLEEP_MS(1U))! */
        g_env.lut_cost_us = 1000U;
        assert(step_bounded(1U) == V71R7_L0_OK); /* Drain leftover queued frame from (ii) */
        g_env.lut_cost_us = 30000U;
        fs.async_poll_busy_reads = 0; /*poll_hdf_done==1 immediately in evf_wait_pend_or_source (0 yields!)*/
        fs.async_finish_cost_us = 19000U; /* 30 ms + 19 ms = 49 ms >= 48 ms COOP_SLICE_US! */
        g_env.sleep_ms1_calls = 0U;
        g_env.yield_calls = 0U;
        g_env.sleep_return_err = 0;
        g_s18c_stop_on_ms1 = 1U;
        g_env.on_sleep = s18c_on_sleep;
        env_advance_ms(20U);
        s10_enqueue_evf_frame(src2);
        assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
        fs.async_finish_cost_us = 0U;
        g_env.on_sleep = NULL;
        g_env.sleep_return_err = 0;
        g_s18c_stop_on_ms1 = 0U;
        assert(g_env.yield_calls == 0U);     /* evf_fast_yield_source returned 0 immediately at 49 ms! */
        assert(g_env.sleep_ms1_calls == 1U); /* Immediately called preview_delay(1 ms)! */

        g_s18c_src1 = NULL;
        g_s18c_src2 = NULL;
        free(src1);
        free(src2);
    }

    printf("  PASS (18a 68-VSync full-5-bank pre-VSync race Phase1+Phase2 0 steals/0 skips/0 repeats, 18b post-skip 3T hold, 18c strict 48ms COOP_SLICE_US)\n");
}

/* ============================================================================
 * Suite 19: V71.7-r15 Bounded display_claim Spin-Retry & Honest live_indep Telemetry
 *   19a: display_claim held transiently across 4 v71r7_host_cpu_relax() ticks ->
 *        both display_hook and vsync_hook acquire cleanly with 0 disp_stock_pass
 *        ungraded flashes and 0 vsync_claim_misses.
 *   19b: display_claim held permanently (> 3 us AND > 64 iters) ->
 *        claim_display_bounded times out safely in <= 64 iterations without hanging
 *        (vsync_claim_misses == 1 on permanent hold).
 *   19c: live_indep == 1 vs 0 telemetry: evf_live_indep == 1, evf_indep_skips
 *        increments on every 2-VSync skip, evf_pace_skips ALSO increments (never
 *        hidden!), and clears evf_live_indep == 0 as soon as live_indep turns off
 *        (and on route exit / dormant).
 * ============================================================================ */

static uint32_t g_s19_release_on_relax = 0U;
static uint64_t g_s19_advance_ticks_per_relax = 0U;

static void s19_on_cpu_relax(uint32_t relax_idx)
{
    g_env.tick += g_s19_advance_ticks_per_relax;
    if (g_s19_release_on_relax > 0U && relax_idx >= g_s19_release_on_relax) {
        v71r7_host_test_set_display_claim(0U);
    }
}

static void test_suite19_r15_display_claim_retry_and_live_indep_telemetry(void)
{
    printf("[Suite 19] V71.7-r15 Bounded display_claim retry (0 stock flashes/0 misses) & honest live_indep telemetry...\n");

    /* --- 19a. Transient display_claim held across 4 cpu_relax ticks:
     *          BOTH display_hook and vsync_hook acquire cleanly with 0 disp_stock_pass & 0 vsync_claim_misses! --- */
    {
        env_reset();
        env_set_route_lcd();
        assert(v71r7_layer0_init() == 0);
        size_t ctx_sz = 0U;
        v71r7_host_test_get_r15_state(NULL, NULL, &ctx_sz);
        assert(ctx_sz == 11512U);

        g_env.lut_active = 1;
        g_env.lut_gen = 191U;
        v71r7_layer0_notify_lut_changed(191U, 1);
        assert(step_bounded(1U) == V71R7_L0_OK);

        uint8_t *src1 = alloc_aligned_512(0x1C2000U);
        uint8_t *src2 = alloc_aligned_512(0x1C2000U);
        fill_source_frame(src1, 1024U, 682U, 40U, 100U); /* graded Y = (40+10)*2 = 100 */
        fill_source_frame(src2, 1024U, 682U, 50U, 100U); /* graded Y = (50+10)*2 = 120 */

        _Alignas(8) uint8_t pkt[0x40], lcd_desc[0x140];
        uint64_t rect = 0U, stamp = 19001U;
        build_display_desc(lcd_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U,
                             (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp,
                                         (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U,
                             (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp,
                                         (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);

        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        assert(atomic_load(&m->grades) == 1U);
        uint32_t sp0 = atomic_load(&m->disp_stock_pass);
        uint32_t rej0 = atomic_load(&m->disp_rejects);
        uint32_t sub0 = atomic_load(&m->disp_substituted);

        /* Hold display_claim across 4 v71r7_host_cpu_relax() calls (~0.17 us each = 4 ticks @ 24MHz):
         * display_hook MUST acquire on 4th relax, substitute graded bank, and leave display_claim == 0! */
        v71r7_host_test_set_display_claim(1U);
        g_s19_release_on_relax = 4U;
        g_s19_advance_ticks_per_relax = 4U; /* 4 * 4 = 16 ticks = 0.67 us < 3 us */
        g_env.cpu_relax_calls = 0U;
        g_env.on_cpu_relax = s19_on_cpu_relax;
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
        g_env.on_cpu_relax = NULL;

        assert(g_env.cpu_relax_calls == 4U);
        assert(v71r7_host_test_get_display_claim() == 0U);
        assert(atomic_load(&m->disp_substituted) == sub0 + 1U);
        assert(atomic_load(&m->disp_stock_pass) == sp0);  /* ZERO ungraded stock flashes! */
        assert(atomic_load(&m->disp_rejects) == rej0);
        const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
        assert(py[0] == 100U);

        /* Grade & present Frame 2 so bank 0 enters BANK_RETIRING, then test vsync_hook under
         * transient 4-relax contention -> 0 vsync_claim_misses and bank 0 retires cleanly! */
        env_advance_ms(16U);
        v71r7_layer0_vsync_hook(0U);
        build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U,
                             (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
        assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp,
                                         (void *)v71r7_host_stock_complete_cb()) == 1U);
        ++stamp;
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U); /* Bank 0 now BANK_RETIRING */

        env_advance_ms(16U);
        v71r7_layer0_vsync_hook(0U); /* +1 VSync after replace */
        uint32_t ret0 = atomic_load(&m->banks_retired);
        uint32_t vcm0 = atomic_load(&m->vsync_claim_misses);

        env_advance_ms(16U);
        v71r7_host_test_set_display_claim(1U);
        g_s19_release_on_relax = 4U;
        g_s19_advance_ticks_per_relax = 4U;
        g_env.cpu_relax_calls = 0U;
        g_env.on_cpu_relax = s19_on_cpu_relax;
        v71r7_layer0_vsync_hook(0U); /* +2 VSyncs -> retires Bank 0 once display_claim acquired! */
        g_env.on_cpu_relax = NULL;

        assert(g_env.cpu_relax_calls == 4U);
        assert(v71r7_host_test_get_display_claim() == 0U);
        assert(atomic_load(&m->vsync_claim_misses) == vcm0 && vcm0 == 0U);
        assert(atomic_load(&m->banks_retired) == ret0 + 1U);
        assert(atomic_load(&m->disp_stock_pass) == sp0);

        /* --- 19b. Permanent display_claim contention (> 3 us AND > 64 iters) ->
         *          times out safely in <= 64 iterations without hanging! --- */
        /* Case (i): > 3 us time bound (1 us = 24 ticks per relax -> stops in 3 iterations)! */
        v71r7_host_test_set_display_claim(1U);
        g_s19_release_on_relax = 0U; /* Held permanently! */
        g_s19_advance_ticks_per_relax = 24U; /* 1.0 us per relax @ 24 MHz */
        g_env.cpu_relax_calls = 0U;
        g_env.on_cpu_relax = s19_on_cpu_relax;
        v71r7_layer0_vsync_hook(0U);
        g_env.on_cpu_relax = NULL;

        assert(g_env.cpu_relax_calls == 3U && g_env.cpu_relax_calls <= 64U);
        assert(atomic_load(&m->vsync_claim_misses) == 1U);
        assert(v71r7_host_test_get_display_claim() == 1U); /* Owner's lock untouched! */

        /* Case (ii): > 64 iteration bound (0 ticks elapsed per relax -> stops at exact 64 iters)! */
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 192U;
        v71r7_layer0_notify_lut_changed(192U, 1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        m = v71r7_layer0_metrics_ptr();

        v71r7_host_test_set_display_claim(1U);
        g_s19_release_on_relax = 0U;
        g_s19_advance_ticks_per_relax = 0U; /* Static clock -> exercises 64-iteration cap! */
        g_env.cpu_relax_calls = 0U;
        g_env.on_cpu_relax = s19_on_cpu_relax;
        v71r7_layer0_vsync_hook(3U);
        assert(g_env.cpu_relax_calls == 64U);
        assert(atomic_load(&m->vsync_claim_misses) == 1U);

        /* Also verify display_hook times out safely in <= 64 iterations when permanently held! */
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        g_env.cpu_relax_calls = 0U;
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        g_env.on_cpu_relax = NULL;
        assert(g_env.cpu_relax_calls == 64U);
        assert(v71r7_host_test_get_display_claim() == 1U);
        v71r7_host_test_set_display_claim(0U);

        free(src1);
        free(src2);
    }

    /* --- 19c. Honest live_indep == 1 vs 0 telemetry & non-hidden evf_pace_skips / evf_indep_skips --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 193U;
        v71r7_layer0_notify_lut_changed(193U, 1);
        assert(step_bounded(1U) == V71R7_L0_OK);

        uint8_t *src = alloc_aligned_512(0x1C2000U);
        fill_source_frame(src, 1280U, 852U, 42U, 110U);
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

        for (int i = 0; i < 10; ++i) {
            v71r7_layer0_vsync_hook(3U);
        }

        uint8_t live_indep = 99U, p30 = 99U;
        uint16_t indep_skips = 999U;
        uint32_t pace_skips = 999U;
        v71r7_host_test_get_r15_state(&live_indep, &indep_skips, NULL);
        v71r7_host_test_get_r11_state(&p30, NULL, &pace_skips, NULL, NULL, NULL, NULL, NULL);
        assert(live_indep == 0U && indep_skips == 0U && pace_skips == 0U && p30 == 0U);

        /* Enable live_independent_active = 1: grade initial frame at ev_seq = 10 */
        g_env.live_independent_active = 1;
        s10_enqueue_evf_frame(src);
        s10_enqueue_evf_frame(src);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(atomic_load(&m->grades) == 1U);
        v71r7_host_test_get_r15_state(&live_indep, &indep_skips, NULL);
        v71r7_host_test_get_r11_state(&p30, NULL, &pace_skips, NULL, NULL, NULL, NULL, NULL);
        assert(live_indep == 1U && indep_skips == 0U && pace_skips == 0U && p30 == 0U);

        /* Run 3 full 2-VSync throttle cycles:
         * On every +1 VSync skip, BOTH evf_indep_skips AND evf_pace_skips MUST increment (1:1, deduped per gen)! */
        for (uint32_t c = 1U; c <= 3U; ++c) {
            uint32_t g_before = atomic_load(&m->grades);
            env_advance_ms(16U);
            v71r7_layer0_vsync_hook(3U); /* +1 VSync (< 2) -> throttle skip! */
            s10_enqueue_evf_frame(src);
            assert(step_bounded(2U) == V71R7_L0_OK); /* 2 passes on same skip_gen -> deduped! */
            assert(atomic_load(&m->grades) == g_before);
            v71r7_host_test_get_r15_state(&live_indep, &indep_skips, NULL);
            v71r7_host_test_get_r11_state(&p30, NULL, &pace_skips, NULL, NULL, NULL, NULL, NULL);
            assert(live_indep == 1U);
            assert(indep_skips == c);
            assert(pace_skips == c); /* NEVER hidden! */

            env_advance_ms(16U);
            v71r7_layer0_vsync_hook(3U); /* +2 VSyncs (>= 2) -> grades! */
            s10_enqueue_evf_frame(src);
            assert(step_bounded(1U) == V71R7_L0_OK);
            assert(atomic_load(&m->grades) == g_before + 1U);
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
        }

        /* Turn live_indep OFF: evf_live_indep MUST clear to 0 immediately, +1 VSync grades unthrottled! */
        g_env.live_independent_active = 0;
        uint32_t g_off = atomic_load(&m->grades);
        env_advance_ms(16U);
        v71r7_layer0_vsync_hook(3U); /* Only +1 VSync! */
        s10_enqueue_evf_frame(src);
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r15_state(&live_indep, &indep_skips, NULL);
        v71r7_host_test_get_r11_state(&p30, NULL, &pace_skips, NULL, NULL, NULL, NULL, NULL);
        assert(live_indep == 0U);                 /* Cleared immediately! */
        assert(atomic_load(&m->grades) == g_off + 1U); /* Unthrottled 60 fps! */
        assert(indep_skips == 3U && pace_skips == 3U);

        /* Verify Mode 1 (evf_pace_30 == 1 while live_indep == 0) increments ONLY evf_pace_skips, NOT evf_indep_skips! */
        for (int w = 0; w < 4; ++w) {
            pump_evf_delivery_window(src, evf_desc, 30U, 22U, 17U);
        }
        v71r7_host_test_get_r11_state(&p30, NULL, &pace_skips, NULL, NULL, NULL, NULL, NULL);
        assert(p30 == 1U);
        uint32_t ps_m1 = pace_skips;
        uint32_t g_m1 = atomic_load(&m->grades);
        env_advance_ms(16U);
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src);
        assert(step_bounded(2U) == V71R7_L0_OK);
        assert(atomic_load(&m->grades) == g_m1);
        v71r7_host_test_get_r15_state(&live_indep, &indep_skips, NULL);
        v71r7_host_test_get_r11_state(&p30, NULL, &pace_skips, NULL, NULL, NULL, NULL, NULL);
        assert(live_indep == 0U);
        assert(pace_skips == ps_m1 + 1U);
        assert(indep_skips == 3U); /* Unchanged because skip was Mode 1, not live_indep! */

        /* Verify route switch EVF -> LCD & route exit (gui_poll) clear evf_live_indep == 0! */
        g_env.live_independent_active = 1;
        env_advance_ms(16U);
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src);
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r15_state(&live_indep, NULL, NULL);
        assert(live_indep == 1U);

        env_set_route_lcd();
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r15_state(&live_indep, NULL, NULL);
        assert(live_indep == 0U); /* Cleared on !evf_neon / LCD switch! */

        env_set_route_evf();
        assert(step_bounded(1U) == V71R7_L0_OK);
        v71r7_host_test_get_r15_state(&live_indep, NULL, NULL);
        assert(live_indep == 1U);
        g_env.current_view = 0U; /* Leave shooting view -> NO_ROUTE */
        v71r7_layer0_gui_poll();
        v71r7_host_test_get_r15_state(&live_indep, NULL, NULL);
        assert(live_indep == 0U); /* Cleared on route exit! */
        g_env.live_independent_active = 0;

        free(src);
    }

    printf("  PASS (19a 4-relax display/vsync retry 0 stock flash/0 miss, 19b <=3us/<=64-iter safe timeout, 19c honest live_indep + skip telemetry)\n");
}

/* ============================================================================
 * Suite 20: V71.7-r19 Interleaved 60 fps XM6 Preview & Transient Busy-Skip During 45MP Still
 *   20a: EVF while FX_Z8_LUT_IO_FRAME is held by 45MP still develop (xm6_mode == 0 AUTO):
 *        - photo_workspace stays allocated (0 retirement / 0 blackout)
 *        - Full unthrottled 60 fps (+1 VSync) with XM6 invoked interleaved (including fused Grain!)
 *        - LUT stays single-core (use_smp == 0) + 0 slow ARM NEON HDF + 0 pace30/live_indep pollution
 *   20b: EVF transient XM6 busy (Z8_XM6_LIVE_FALLBACK on begin or finish) during still_grade == 1:
 *        - Skips slow ~20 ms ARM NEON HDF cleanly (0 apply_hdf_nv12 calls, LUT+Grain preserved)
 *        - Immediately recovers XM6 HDF+Grain on the very next frame
 *   20c: LCD during still_grade == 1 (xm6_mode == 0 AUTO):
 *        - Invokes XM6 interleaved when available; skips slow ARM NEON HDF when transiently busy
 *   20d: Preserved ARM NEON HDF fallback:
 *        - xm6_mode == 1 (ARM_ONLY / QEMU) STILL runs ARM NEON HDF even while still_grade == 1
 *        - still_grade == 0 with xm6_mode == 0 (AUTO) busy STILL runs ARM NEON HDF fallback
 *   20e: Burst/OOM safety valve preserved: fs.still_capturing == 1 still retires photo_workspace
 * ============================================================================ */
static void test_suite20_r19_interleaved_xm6_during_still_grade(void)
{
    printf("[Suite 20] V71.7-r19 Interleaved 60fps XM6 during 45MP still develop (EVF+LCD XM6, busy-skip, ARM_ONLY/still=0 fallback, OOM retire)...\n");

    /* --- 20a. EVF 60 fps interleaved XM6 (incl. fused Grain) during FX_Z8_LUT_IO_FRAME --- */
    {
        env_reset();
        env_set_route_evf();
        assert(v71r7_layer0_init() == 0);
        g_env.lut_active = 1;
        g_env.lut_gen = 201U;
        v71r7_layer0_notify_lut_changed(201U, 1);

        MockFilmSim fs;
        memset(&fs, 0, sizeof(fs));
        fs.state = (V71r7WysiwygState){
            .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 1U
        };
        V71r7WysiwygOps wops = {
            .ctx = &fs,
            .query_state = mock_fs_query_state,
            .is_still_capturing = mock_fs_is_still_capturing,
            .apply_hdf_nv12 = mock_fs_apply_hdf,
            .apply_grain_nv12 = mock_fs_apply_grain,
            .begin_hdf_nv12 = mock_fs_begin_hdf,
            .poll_hdf_done = mock_fs_poll_hdf,
            .finish_hdf_nv12 = mock_fs_finish_hdf,
            .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
        };
        assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_workspace_allocated() == 1);

        uint8_t *src = alloc_aligned_512(0x1C2000U);
        /* Y=30, UV=90 -> LUT: Y=80 -> HDF: Y=75 -> Grain: Y=75^3=72; HDF-skipped Grain: 80^3=83 */
        fill_source_frame(src, 1280U, 852U, 30U, 90U);
        _Alignas(8) uint8_t evf_desc[0x140];
        build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

        for (int i = 0; i < 10; ++i) {
            v71r7_layer0_vsync_hook(3U);
        }

        /* Baseline 60 fps EVF frame before still capture: uses XM6 + SMP */
        s10_enqueue_evf_frame(src);
        s10_enqueue_evf_frame(src);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(atomic_load(&m->grades) == 1U);
        assert(fs.async_begin_calls >= 1U);
        assert(g_env.lut_last_use_smp == 1);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);

        /* Start 45MP still develop: take FX_Z8_LUT_IO_FRAME while fs.still_capturing == 0 */
        FxZ8LutIoGate *gate = v71r7_io_gate();
        uint32_t epoch = fx_z8_lut_io_epoch(gate);
        assert(epoch != 0U && fx_z8_lut_frame_take(gate, epoch) == 1);
        assert(fx_z8_lut_frame_count(gate) == 1U);

        uint32_t xm6_beg_before = fs.async_begin_calls;
        uint32_t xm6_fin_before = fs.async_finish_calls;
        uint32_t hdf_arm_before = fs.hdf_calls;

        /* 3 consecutive +1 VSync EVF frames during still_grade == 1: full 60 fps interleaved XM6! */
        for (uint32_t c = 0U; c < 3U; ++c) {
            uint32_t g_before = atomic_load(&m->grades);
            uint32_t grain_before = fs.grain_calls;
            /* Exercise fused XM6 HDF+Grain on the 3rd frame! */
            fs.fused_reply_flags = (c == 2U) ? V71R7_XM6_FUSED_OUT_GRAIN : 0U;
            env_advance_ms(16U);
            v71r7_layer0_vsync_hook(3U); /* +1 VSync ONLY (NO 2-VSync 30fps throttle!) */
            s10_enqueue_evf_frame(src);
            assert(step_bounded(1U) == V71R7_L0_OK);
            assert(atomic_load(&m->grades) == g_before + 1U);
            assert(v71r7_layer0_workspace_allocated() == 1);
            assert(fs.async_begin_calls == xm6_beg_before + c + 1U);
            assert(fs.async_finish_calls == xm6_fin_before + c + 1U);
            assert(fs.async_in_flight == 0);
            assert(fs.hdf_calls == hdf_arm_before); /* ZERO slow ARM NEON HDF calls! */
            if (c == 2U) {
                assert(fs.grain_calls == grain_before); /* Fused XM6 HDF+Grain ran! */
            }
            assert(g_env.lut_last_use_smp == 0); /* Still single-core LUT during still develop */
            assert(v71r7_layer0_last_stages_applied() ==
                   (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
            const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(py[0] == 72U);
        }
        fs.fused_reply_flags = 0U;

        /* Must NOT pollute evf_pace_30, evf_live_indep, or evf_indep_skips! */
        uint8_t p30 = 99U, live_indep = 99U;
        uint16_t indep_skips = 999U;
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        v71r7_host_test_get_r15_state(&live_indep, &indep_skips, NULL);
        assert(p30 == 0U && live_indep == 0U && indep_skips == 0U);
        assert(atomic_load(&m->jpeg_pauses) == 0U);

        /* --- 20b. EVF transient XM6 busy (Z8_XM6_LIVE_FALLBACK) during still_grade == 1 --- */
        /* (i) begin_hdf_nv12 returns 1 (Core 0 transiently busy with a 19 ms still strip) */
        {
            uint32_t g_before = atomic_load(&m->grades);
            uint32_t beg_before = fs.async_begin_calls;
            uint32_t arm_before = fs.hdf_calls;
            fs.async_begin_rc = 1;
            env_advance_ms(16U);
            v71r7_layer0_vsync_hook(3U);
            s10_enqueue_evf_frame(src);
            assert(step_bounded(1U) == V71R7_L0_OK);
            fs.async_begin_rc = 0;

            assert(atomic_load(&m->grades) == g_before + 1U);
            assert(fs.async_begin_calls == beg_before + 1U); /* XM6 AUTO was attempted */
            assert(fs.hdf_calls == arm_before);              /* Slow ARM NEON HDF SKIPPED! */
            assert(v71r7_layer0_last_stages_applied() ==
                   (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_GRAIN));
            /* FIFO 3T cushion presents previous gen 4 (20a fused XM6 = 72), buffers gen 5 (= 83). */
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
            const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(py[0] == 72U);
        }

        /* (ii) finish_hdf_nv12 returns 1 (fallback on finish) during still_grade == 1 */
        {
            uint32_t g_before = atomic_load(&m->grades);
            uint32_t fin_before = fs.async_finish_calls;
            uint32_t arm_before = fs.hdf_calls;
            fs.async_finish_rc = 1;
            env_advance_ms(16U);
            v71r7_layer0_vsync_hook(3U);
            s10_enqueue_evf_frame(src);
            assert(step_bounded(1U) == V71R7_L0_OK);
            fs.async_finish_rc = 0;

            assert(atomic_load(&m->grades) == g_before + 1U);
            assert(fs.async_finish_calls == fin_before + 1U);
            assert(fs.hdf_calls == arm_before); /* Slow ARM NEON HDF SKIPPED! */
            assert(v71r7_layer0_last_stages_applied() ==
                   (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_GRAIN));
            /* FIFO presents gen 5 from 20b(i): LUT 80 ^ Grain 3 = 83 (HDF cleanly skipped). */
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
            const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(py[0] == 83U);
        }

        /* (iii) Next frame recovers XM6 immediately while still_grade == 1! */
        {
            uint32_t g_before = atomic_load(&m->grades);
            uint32_t beg_before = fs.async_begin_calls;
            uint32_t arm_before = fs.hdf_calls;
            env_advance_ms(16U);
            v71r7_layer0_vsync_hook(3U);
            s10_enqueue_evf_frame(src);
            assert(step_bounded(1U) == V71R7_L0_OK);
            assert(atomic_load(&m->grades) == g_before + 1U);
            assert(fs.async_begin_calls == beg_before + 1U);
            assert(fs.hdf_calls == arm_before);
            assert(v71r7_layer0_last_stages_applied() ==
                   (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));
            /* FIFO presents gen 6 from 20b(ii) (= 83), then draining 3T cushion presents gen 7 (= 72)! */
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
            const uint8_t *py6 = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(py6[0] == 83U);
            env_advance_ms(45U);
            v71r7_layer0_vsync_hook(3U);
            assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
            const uint8_t *py7 = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(py7[0] == 72U);
        }

        /* --- 20c. LCD during still_grade == 1 (xm6_mode == 0): XM6 interleaved + busy-skip --- */
        env_set_route_lcd();
        /* Y=40, UV=100 -> LUT: 100 -> HDF: 95 -> Grain: 95^3=92; HDF-skipped Grain: 100^3=103 */
        fill_source_frame(src, 1024U, 682U, 40U, 100U);
        _Alignas(8) uint8_t pkt[0x40], lcd_desc[0x140];
        uint64_t rect = 0U, stamp = 20001U;
        build_display_desc(lcd_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);
        {
            uint32_t xm6_lcd_before = fs.async_begin_calls;
            uint32_t hdf_lcd_before = fs.hdf_calls;

            env_advance_ms(40U);
            build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src, (uintptr_t)(src + 0x12C000U));
            assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
            ++stamp;
            build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src, (uintptr_t)(src + 0x12C000U));
            assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
            assert(step_bounded(1U) == V71R7_L0_OK);

            assert(fs.async_begin_calls == xm6_lcd_before + 1U); /* XM6 invoked during still! */
            assert(fs.hdf_calls == hdf_lcd_before);              /* 0 slow ARM HDF! */
            assert(v71r7_layer0_last_stages_applied() ==
                   (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));
            assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
            const uint8_t *lpy = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(lpy[0] == 92U);
            v71r7_layer0_vsync_hook(0U);
            v71r7_layer0_vsync_hook(0U);
        }

        /* LCD transient XM6 busy during still_grade == 1 -> skips slow ARM HDF cleanly */
        {
            uint32_t xm6_lcd_before = fs.async_begin_calls;
            uint32_t hdf_lcd_before = fs.hdf_calls;
            fs.async_begin_rc = 1;
            env_advance_ms(40U);
            ++stamp;
            build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src, (uintptr_t)(src + 0x12C000U));
            assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
            assert(step_bounded(1U) == V71R7_L0_OK);
            fs.async_begin_rc = 0;

            assert(fs.async_begin_calls == xm6_lcd_before + 1U); /* XM6 attempted */
            assert(fs.hdf_calls == hdf_lcd_before);              /* Slow ARM HDF skipped! */
            assert(v71r7_layer0_last_stages_applied() ==
                   (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_GRAIN));
            assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
            const uint8_t *lpy = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(lpy[0] == 103U); /* LUT 100 ^ Grain 3 = 103 */
            v71r7_layer0_vsync_hook(0U);
            v71r7_layer0_vsync_hook(0U);
        }

        /* --- 20d. Preserved ARM NEON HDF fallback: xm6_mode == 1 (ARM_ONLY) & still_grade == 0 --- */
        /* (i) xm6_mode == 1 (ARM_ONLY / QEMU) STILL runs ARM NEON HDF even while still_grade == 1! */
        {
            fs.state.xm6_mode = 1U;
            ++fs.state.cfg_version;
            uint32_t xm6_before = fs.async_begin_calls;
            uint32_t arm_before = fs.hdf_calls;

            env_advance_ms(40U);
            ++stamp;
            build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src, (uintptr_t)(src + 0x12C000U));
            assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
            assert(step_bounded(1U) == V71R7_L0_OK);

            assert(fs.async_begin_calls == xm6_before); /* ARM_ONLY never touches XM6 */
            assert(fs.hdf_calls == arm_before + 1U);    /* ARM NEON HDF ran! */
            assert(fs.last_hdf_y_dma == 0U && fs.last_hdf_uv_dma == 0U && fs.last_hdf_xm6_mode == 1U);
            assert(v71r7_layer0_last_stages_applied() ==
                   (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));
            assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
            const uint8_t *lpy = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(lpy[0] == 92U);
            v71r7_layer0_vsync_hook(0U);
            v71r7_layer0_vsync_hook(0U);
        }

        /* (ii) Release FX_Z8_LUT_IO_FRAME (still_grade == 0) + xm6_mode == 0 (AUTO) busy -> ARM fallback runs! */
        fx_z8_lut_frame_drop(gate);
        assert(fx_z8_lut_frame_count(gate) == 0U);
        fs.state.xm6_mode = 0U;
        ++fs.state.cfg_version;
        {
            uint32_t xm6_before = fs.async_begin_calls;
            uint32_t arm_before = fs.hdf_calls;
            fs.async_begin_rc = 1; /* XM6 busy outside still_grade */

            env_advance_ms(40U);
            ++stamp;
            build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src, (uintptr_t)(src + 0x12C000U));
            assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
            assert(step_bounded(1U) == V71R7_L0_OK);
            fs.async_begin_rc = 0;

            assert(fs.async_begin_calls == xm6_before + 1U); /* XM6 attempted */
            assert(fs.hdf_calls == arm_before + 1U);         /* ARM NEON fallback intact when still_grade == 0! */
            assert(fs.last_hdf_y_dma == 0U && fs.last_hdf_uv_dma == 0U && fs.last_hdf_xm6_mode == 1U);
            assert(g_env.lut_last_use_smp == 1);             /* SMP resumed immediately! */
            assert(v71r7_layer0_last_stages_applied() ==
                   (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));
            assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
            const uint8_t *lpy = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
            assert(lpy[0] == 92U);
            v71r7_layer0_vsync_hook(0U);
            v71r7_layer0_vsync_hook(0U);
        }

        /* --- 20e. Burst/OOM safety valve preserved (drains leased LCD bank safely before release) --- */
        fs.still_capturing = 1;
        /* First step pauses & marks display unready; returns BUSY while LCD bank still leased! */
        (void)v71r7_layer0_worker_step();
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
        v71r7_layer0_vsync_hook(0U);
        v71r7_layer0_vsync_hook(0U);
        /* Also retire any cross-route EVF bank (>= 100 ms + 4 LCD VSyncs) so all leases drain cleanly. */
        env_advance_ms(120U);
        for (int i = 0; i < 4; ++i) {
            v71r7_layer0_vsync_hook(0U);
        }
        assert(v71r7_layer0_worker_step() == V71R7_L0_EMPTY);
        assert(v71r7_layer0_workspace_allocated() == 0);
        assert(atomic_load(&m->jpeg_pauses) >= 1U);
        fs.still_capturing = 0;
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_workspace_allocated() == 1);

        free(src);
    }

    printf("  PASS (20a EVF 60fps interleaved+fused XM6, 20b EVF busy-skip+recovery, 20c LCD XM6+busy-skip, 20d ARM_ONLY & still=0 fallback, 20e OOM retire)\n");
}

/* ============================================================================
 * Suite 21: V71.7-r17 Tri-State pool_suspend (0/1/2) & POWER_OFF_SYNC Order
 * ============================================================================ */
static void s21_release_busy_at_50ms(uint32_t ms, uint32_t idx)
{
    (void)ms;
    if (idx == 50U) {
        v71r7_host_test_set_busy(0U);
    }
}

static void test_suite21_r17_tristate_pool_suspend_and_power_off_order(void)
{
    printf("[Suite 21] V71.7-r17 tri-state pool_suspend (0/1/2) & POWER_OFF_SYNC ordering + HB idle...\n");

    /* --- 21a. Stuck s->busy -> 500 ms bounded timeout returns 1 + 0x8000 flight flag --- */
    env_reset();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 21U;
    v71r7_layer0_notify_lut_changed(21U, 1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated() == 1);

    v71r7_host_test_set_busy(1U);
    g_env.sleep_calls = 0U;
    assert(v71r7_layer0_pool_suspend() == 1);
    assert(g_env.sleep_calls == 500U); /* Widened POOL_SUSPEND_DRAIN_MS = 500U */
    assert(v71r7_layer0_workspace_allocated() == 1);
    int saw_fail_flight = 0;
    for (uint32_t i = 0U; i < g_env.flight_count && i < MOCK_FLIGHT_CAP; ++i) {
        if (g_env.flight[i].event == FX_Z8_FLIGHT_POOL_SUSPEND &&
            (g_env.flight[i].core_flags & 0x8000U) != 0U &&
            g_env.flight[i].a == 0U && g_env.flight[i].b == 0xe8c000U &&
            g_env.flight[i].c == V71R7_L0_BUSY) {
            saw_fail_flight = 1;
        }
    }
    assert(saw_fail_flight == 1);

    /* Release busy -> next pool_suspend drains cleanly (0) and frees workspace */
    v71r7_host_test_set_busy(0U);
    assert(v71r7_layer0_pool_suspend() == 0);
    assert(v71r7_layer0_workspace_allocated() == 0 && g_env.ws_live_count == 0U);
    v71r7_layer0_pool_resume();

    /* --- 21b. Transient display_claim cleared mid-window (50 ms) drains cleanly -> returns 0 --- */
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated() == 1);
    v71r7_host_test_set_busy(1U);
    g_env.sleep_calls = 0U;
    g_env.on_sleep = s21_release_busy_at_50ms;
    assert(v71r7_layer0_pool_suspend() == 0);
    g_env.on_sleep = NULL;
    assert(g_env.sleep_calls >= 50U && g_env.sleep_calls < 100U);
    assert(v71r7_layer0_workspace_allocated() == 0 && g_env.ws_live_count == 0U);
    v71r7_layer0_pool_resume();

    /* --- 21c. Quarantined bank returns 2 immediately + logs 0x8000 flight flag --- */
    env_reset();
    assert(v71r7_layer0_init() == 0);
    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state.active = 1U;
    fs.state.hdf_level = 2U;
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf_hung_dma,
        .apply_grain_nv12 = mock_fs_apply_grain
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1024U, 682U, 40U, 128U);
    fill_source_frame(src2, 1024U, 682U, 42U, 128U);
    _Alignas(8) uint8_t pkt[0x40];
    uint64_t rect = 0U, stamp = 21001U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src1, (uintptr_t)(src1 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++stamp;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U, (uintptr_t)src2, (uintptr_t)(src2 + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &stamp, (void *)v71r7_host_stock_complete_cb()) == 1U);
    assert(v71r7_layer0_worker_step() == V71R7_L0_BUSY);
    g_env.sleep_calls = 0U;
    assert(v71r7_layer0_pool_suspend() == 2);
    assert(g_env.sleep_calls == 0U); /* Fast-path quarantine detection without burning 500 ms */
    assert(v71r7_layer0_workspace_allocated() == 1);
    free(src1);
    free(src2);

    /* --- 21d. POWER_OFF_SYNC (10, 3) exact call order:
     *          live_runtime_power_off_sync -> filmsim_runtime_pool_suspend ->
     *          v71r7_layer0_power_off_sync -> l0_stock_power_sync,
     *          widened 150 ms busy claim (50 ms > old 20 ms), and HB idle clear! --- */
    env_reset();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 22U;
    v71r7_layer0_notify_lut_changed(22U, 1);
    assert(v71r7_layer0_worker_step() == V71R7_L0_OK);
    assert(v71r7_layer0_workspace_allocated() == 1);

    v71r7_host_test_set_busy(1U);
    g_env.hb_idle_mask = 0U;
    g_env.power_order_len = 0U;
    g_env.sleep_calls = 0U;
    g_env.on_sleep = s21_release_busy_at_50ms;
    v71r7_power_sync_hook_c(10U, 3U);
    g_env.on_sleep = NULL;

    assert(g_env.live_power_off_calls == 1U);
    assert(g_env.fs_pool_suspend_calls == 1U);
    assert(g_env.stock_power_sync_calls == 1U);
    assert(g_env.stock_power_last_cmd == 10U && g_env.stock_power_last_payload == 3U);
    assert(g_env.power_order_len == 4U);
    assert(g_env.power_order_log[0] == 1U); /* live_runtime_power_off_sync */
    assert(g_env.power_order_log[1] == 2U); /* filmsim_runtime_pool_suspend */
    assert(g_env.power_order_log[2] == 3U); /* v71r7_layer0_power_off_sync */
    assert(g_env.power_order_log[3] == 4U); /* l0_stock_power_sync */
    assert(g_env.stock_power_saw_ws_allocated == 0); /* Widened 150 ms wait beat 50 ms busy! */
    assert(!v71r7_layer0_workspace_allocated());
    assert((g_env.hb_idle_mask & (1U << FX_Z8_HB_REAR_STEP)) != 0U);
    /* V71.7-r18: CPU0 power_off_sync must NEVER stomp CPU2 photo_worker's FX_Z8_HB_WORKER slot! */
    assert((g_env.hb_idle_mask & (1U << FX_Z8_HB_WORKER)) == 0U);

    /* POWER_CANCEL_SYNC (11) MUST NOT call live/filmsim power-off hooks */
    v71r7_power_sync_hook_c(11U, 3U);
    assert(g_env.live_power_off_calls == 1U);
    assert(g_env.fs_pool_suspend_calls == 1U);
    assert(fx_z8_lut_io_epoch(v71r7_io_gate()) >= 2U);

    printf("  PASS (21a busy=1/500ms+flight, 21b transient=0, 21c quar=2, 21d POWER_OFF_SYNC order [1,2,3,4]+150ms+HB idle)\n");
}

/* ============================================================================
 * Suite 22: V71.7-r20 120 Hz EVF Detection, No 5-VSync hold_3t Stall,
 *           120 Hz Proportional Pacing & live_indep No-LUT 60fps + No 20fps Hold
 * ============================================================================ */
static void test_suite22_r20_evf_120hz_and_live_indep(void)
{
    printf("[Suite 22] V71.7-r20 120 Hz EVF auto-detect, zero 5-VSync hold_3t stall & live_indep smoothness...\n");

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1280U, 852U, 40U, 128U); /* graded Y = 100 */
    fill_source_frame(src2, 1280U, 852U, 60U, 128U); /* graded Y = 140 */
    _Alignas(8) uint8_t evf_desc[0x140];
    build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);

    /* --- 22a. 120 Hz EVF (8.333 ms/VSync): auto-detected after 4 VSyncs,
     *          hold_3t MUST NOT stall gen=2 for 5 VSyncs (< 42 ms)! --- */
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 221U;
    v71r7_layer0_notify_lut_changed(221U, 1);
    assert(step_bounded(1U) == V71R7_L0_OK);

    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    /* Pump 6 VSyncs at exact 120 Hz (8333 us) */
    for (int i = 0; i < 6; ++i) {
        env_advance_us(8333U);
        v71r7_layer0_vsync_hook(3U);
    }
    /* Enqueue gen=1 & gen=2 -> grade gen=1, present gen=1 */
    s10_enqueue_evf_frame(src1);
    env_advance_us(8333U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src2);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    const uint8_t *py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(py[0] == 100U);

    /* Enqueue gen=3 at +8.333 ms -> grades gen=2 (age only 8.33 ms << 42 ms!).
     * Under 120 Hz EVF, hold_3t MUST NOT hold gen=2 -> MUST present gen=2 immediately! */
    uint32_t kept0 = atomic_load(&m->disp_kept_current);
    env_advance_us(8333U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src1);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    py = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(py[0] == 140U);
    assert(atomic_load(&m->disp_kept_current) == kept0); /* Zero 5-VSync hold stall! */

    /* 120 Hz delivery pacing: 48/60 frames per 500 ms (96 fps, missed=12 >= 7) MUST stay Mode 0! */
    uint8_t p30 = 0U;
    uint32_t switches = 0U;
    for (int w = 0; w < 5; ++w) {
        pump_evf_window_ms(src1, evf_desc, 60U, 48U, 502U);
        v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
        assert(p30 == 0U && switches == 0U);
    }
    /* Slow 120 Hz (< 70%: 36/60 = 60% = 72 fps) for 4 windows -> cleanly locks 2-VSync (60.00 fps)! */
    for (int w = 0; w < 4; ++w) {
        pump_evf_window_ms(src1, evf_desc, 60U, 36U, 502U);
    }
    v71r7_host_test_get_r11_state(&p30, NULL, NULL, &switches, NULL, NULL, NULL, NULL);
    assert(p30 == 1U && switches == 1U);

    /* --- 22b. 60 Hz EVF + live_indep:
     *   (i)  No 3D LUT (HDF+Grain only): full 60 fps (live_indep == 0, 0 indep skips)!
     *   (ii) With 3D LUT + Live Photo: live_indep == 1 (30.00 fps) AND hold_3t disabled
     *        (delivers gen=2 at 33.3 ms immediately, NOT held to 50 ms / 20 fps)! --- */
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 0;
    g_env.live_independent_active = 1;
    /* Register active HDF+Grain WYSIWYG without 3D LUT */
    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 2U, .xm6_mode = 0U, .cfg_version = 1U
    };
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .begin_hdf_nv12 = mock_fs_begin_hdf,
        .poll_hdf_done = mock_fs_poll_hdf,
        .finish_hdf_nv12 = mock_fs_finish_hdf,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(step_bounded(1U) == V71R7_L0_OK);
    m = v71r7_layer0_metrics_ptr();

    for (int i = 0; i < 6; ++i) {
        env_advance_us(16683U);
        v71r7_layer0_vsync_hook(3U);
    }
    s10_enqueue_evf_frame(src1);
    s10_enqueue_evf_frame(src2);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 1U);
    /* Next VSync (+16.68 ms): MUST grade immediately at 60 fps (NOT held by live_indep)! */
    env_advance_us(16683U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src1);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 2U);

    /* Now enable 3D LUT + Live Photo on 60 Hz EVF -> live_indep == 1 (30 fps),
     * verify hold_3t does NOT hold gen=2 from 33.3 ms to 50 ms! */
    g_env.lut_active = 1;
    g_env.lut_gen = 222U;
    v71r7_layer0_notify_lut_changed(222U, 1);
    assert(step_bounded(1U) == V71R7_L0_OK);
    env_advance_us(16683U);
    v71r7_layer0_vsync_hook(3U);
    env_advance_us(16683U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src1);
    s10_enqueue_evf_frame(src2);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    env_advance_us(16683U);
    v71r7_layer0_vsync_hook(3U);
    env_advance_us(16683U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src1);
    uint32_t sub_before = atomic_load(&m->evf_substituted);
    assert(step_bounded(1U) == V71R7_L0_OK);
    /* gen=2 age is ~33.3 ms (< 42 ms), but evf_live_indep==1 disables hold_3t -> presents immediately! */
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    assert(atomic_load(&m->evf_substituted) == sub_before + 1U);

    free(src1);
    free(src2);
    printf("  PASS (22a 120Hz auto-detect + 0 hold_3t stall + 96fps no-lock + 60fps lock, 22b 60Hz live_indep no-LUT 60fps & LUT 30fps zero-20fps-hold)\n");
}

/* ============================================================================
 * Suite 23: V71.7-r24 Real-Z8 120 Hz ISP Enqueue on 60 Hz EVF VSync
 *           (Panning/Shake Fix: Zero Bank Starvation, Zero False 30fps Lock,
 *            Zero 42ms hold_3t Stutter, Locked 60.00 fps Cadence)
 * ============================================================================ */
static void test_suite23_r24_evf_120hz_isp_on_60hz_vsync(void)
{
    printf("[Suite 23] V71.7-r24 Real-Z8 120 Hz ISP enqueue on 60 Hz EVF VSync (zero starvation, locked 60fps)...\n");

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1280U, 852U, 40U, 128U);
    fill_source_frame(src2, 1280U, 852U, 60U, 128U);
    _Alignas(8) uint8_t evf_desc[0x140];
    build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);

    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 0;

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 2U, .xm6_mode = 0U, .cfg_version = 1U
    };
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .begin_hdf_nv12 = mock_fs_begin_hdf,
        .poll_hdf_done = mock_fs_poll_hdf,
        .finish_hdf_nv12 = mock_fs_finish_hdf,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(step_bounded(1U) == V71R7_L0_OK);

    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    uint8_t src120 = 0U, vs120 = 0U, p30 = 0U;
    uint32_t switches = 0U, skips = 0U;

    /* 23a. Warm up 6 calm 60 Hz EVF VSyncs (16.667 ms) -> both flags must be 0. */
    for (int i = 0; i < 6; ++i) {
        env_advance_us(16667U);
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame((i & 1) ? src2 : src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    }
    v71r7_host_test_get_r24_state(&src120, &vs120);
    assert(src120 == 0U && vs120 == 0U);

    /* 23b. Simulate exact real-Z8 panning capture (2.5 seconds = 150 60Hz VSyncs,
     *      300 120Hz ISP enqueues + 300 120Hz display_hook calls!).
     *      MUST:
     *        - Detect evf_src_is_120hz == 1 while evf_is_120hz == 0;
     *        - NEVER trip evf_pace_30 = 1 (0 false 30fps switches across 5x 500ms windows!);
     *        - NEVER starve the 5-bank pool (wait_no_bank == 0!);
     *        - Grade & present strictly ~1 fresh frame per 60 Hz VSync (~150 frames, NOT 300
     *          and NOT 75!) with ZERO 42ms hold_3t stall! */
    uint32_t grd_before = atomic_load(&m->grades);
    uint32_t sub_before = atomic_load(&m->evf_substituted);
    uint32_t nobank_before = atomic_load(&m->wait_no_bank);
    uint32_t disp_before = atomic_load(&m->disp_calls);

    for (int v = 0; v < 150; ++v) {
        /* First half of 60 Hz VSync (t = 0 ms): VSync fires + ISP 120 Hz frame 2v */
        env_advance_us(8333U);
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame(src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);

        /* Second half of SAME 60 Hz VSync (t = +8.333 ms): NO VSync, ISP 120 Hz frame 2v+1 */
        env_advance_us(8334U);
        s10_enqueue_evf_frame(src2);
        /* Step with bounded 2 sleeps: once src120 latches, worker MUST skip 2nd frame on same VSync! */
        assert(step_bounded(2U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    }

    uint32_t d_grd = atomic_load(&m->grades) - grd_before;
    uint32_t d_sub = atomic_load(&m->evf_substituted) - sub_before;
    uint32_t d_nobank = atomic_load(&m->wait_no_bank) - nobank_before;
    uint32_t d_disp = atomic_load(&m->disp_calls) - disp_before;
    v71r7_host_test_get_r24_state(&src120, &vs120);
    v71r7_host_test_get_r11_state(&p30, NULL, &skips, &switches, NULL, NULL, NULL, NULL);

    assert(src120 == 1U && vs120 == 0U);
    assert(d_disp == 300U);
    assert(p30 == 0U && switches == 0U); /* ZERO false 30fps lock or mode oscillation! */
    assert(d_nobank == 0U);              /* ZERO 5-bank starvation! */
    assert(skips >= 140U);               /* Cleanly decimated redundant 2nd ISP frame per VSync! */
    assert(d_grd >= 148U && d_grd <= 155U); /* Locked 60.00 fps (1 per VSync, ~3 frames before latch) */
    assert(d_sub >= 148U && d_sub <= 155U); /* Every graded frame presented immediately (0 hold_3t!) */

    /* 23c. Verify immediate fresh presentation (hold_3t disabled under src120==1 even when age < 42ms):
     *      Next VSync with fresh frame aged ~16.7ms MUST substitute immediately, NOT keep old frame! */
    uint32_t sub_imm = atomic_load(&m->evf_substituted);
    uint32_t kept_imm = atomic_load(&m->disp_kept_current);
    env_advance_us(8333U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src1);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    assert(atomic_load(&m->evf_substituted) == sub_imm + 1U);
    assert(atomic_load(&m->disp_kept_current) == kept_imm);

    /* 23d. Return to calm 60 Hz ISP (4 slow frames) clears evf_src_is_120hz back to 0 cleanly! */
    for (int i = 0; i < 6; ++i) {
        env_advance_us(16667U);
        v71r7_layer0_vsync_hook(3U);
        s10_enqueue_evf_frame((i & 1) ? src2 : src1);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    }
    v71r7_host_test_get_r24_state(&src120, &vs120);
    assert(src120 == 0U && vs120 == 0U);

    free(src1);
    free(src2);
    printf("  PASS (23a 60/60 calm, 23b 120Hz-ISP/60Hz-VSync 300 disp -> d_grd=%u d_sub=%u wait_no_bank=0 p30=0 sw=0, 23c 0 hold_3t, 23d 120->60 clear)\n",
           d_grd, d_sub);
}

/* ============================================================================
 * Suite 24: V71.7-r25 Half-Press AF EVF Fix Verification
 *   24a: 3D LUT + XM6 HDF+Grain under 120 Hz ISP / 60 Hz EVF VSync:
 *        verifies 2-bank async XM6 overlap stays ACTIVE (need_vsync==1 no longer
 *        serializes copy+LUT+XM6 to 22-24 ms!), 0 wait_no_bank, 0 pace_30, and
 *        EVERY display_hook presentation gap >= 16 ms (0 8ms double-swaps!).
 *   24b: Direct hold_60hz mid-VSync guard: two ready banks arriving < 13 ms apart
 *        on 120 Hz display_hook MUST keep previous at +8.33 ms and present fresh
 *        cleanly at +16.67 ms (locked 60.00 Hz cadence, ZERO 8 ms overwrite!).
 *   24c: filmsim_runtime_xm6_still_in_flight() skips 27 ms ARM NEON HDF fallback
 *        when FilmSim-only 45MP Still occupies XM6 Core 0 (even if LUT frame_count==0).
 * ============================================================================ */
static uint8_t *g_s24_src1 = NULL;
static uint8_t *g_s24_src2 = NULL;
static unsigned g_s24_vsync_budget = 0U;
static unsigned g_s24_flip = 0U;
static uint32_t g_s24_min_if_ms = 999U;
static uint32_t g_s24_8ms_swaps = 0U;
static _Alignas(8) uint8_t g_s24_evf_desc[0x140];

static void s24_on_async_begin(void *fs_ptr, uint32_t call_idx)
{
    (void)call_idx;
    /* Simulate real Z8 ~9 ms XM6 flight (> 8.33 ms 120 Hz ISP arrival + 3/4-band overlap LUT) */
    ((MockFilmSim *)fs_ptr)->async_poll_busy_reads = 4;
}

static void s24_on_sleep(uint32_t ms, uint32_t seq)
{
    (void)seq;
    if (g_s24_vsync_budget == 0U) {
        g_env.sleep_return_err = 1;
        return;
    }
    if (ms == 0U) {
        /* Advance 8.333 ms (one 120 Hz ISP + display_hook tick); every 2nd tick fires 60 Hz VSync! */
        env_advance_us(8333U);
        g_s24_flip ^= 1U;
        if (g_s24_flip == 0U) {
            v71r7_layer0_vsync_hook(3U);
            --g_s24_vsync_budget;
        }
        s10_enqueue_evf_frame(g_s24_flip ? g_s24_src2 : g_s24_src1);
        const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
        uint32_t sub_before = atomic_load(&m->evf_substituted);
        assert(v71r7_layer0_display_hook(2U, g_s24_evf_desc) == 1U);
        if (atomic_load(&m->evf_substituted) > sub_before && atomic_load(&m->fps_milli) > 0U) {
            uint32_t if_ms = atomic_load(&m->last_interframe_ms);
            if (if_ms < g_s24_min_if_ms) {
                g_s24_min_if_ms = if_ms;
            }
            if (if_ms < 13U) {
                ++g_s24_8ms_swaps;
            }
        }
    } else {
        env_advance_us(1500U);
    }
}

static void test_suite24_r25_evf_halfpress_af_3dlut_overlap_and_60hz_lock(void)
{
    printf("[Suite 24] V71.7-r25 Half-press AF EVF: 3D LUT+XM6 async overlap, 60Hz hold_60hz cadence lock & FilmSim still skip...\n");
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 25U;
    v71r7_layer0_notify_lut_changed(25U, 1);

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 2U, .xm6_mode = 0U, .cfg_version = 1U
    };
    fs.async_poll_busy_reads = 4; /* Keep XM6 in-flight so overlap path executes on every frame! */
    fs.on_async_begin = s24_on_async_begin;

    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .begin_hdf_nv12 = mock_fs_begin_hdf,
        .poll_hdf_done = mock_fs_poll_hdf,
        .finish_hdf_nv12 = mock_fs_finish_hdf,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(step_bounded(1U) == V71R7_L0_OK);

    uint8_t *src1 = alloc_aligned_512(0x1C2000U);
    uint8_t *src2 = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src1, 1280U, 852U, 30U, 110U);
    fill_source_frame(src2, 1280U, 852U, 42U, 124U);
    build_display_desc(g_s24_evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

    /* Warm up EVF 120 Hz ISP latch (4 frames @ 8.33 ms, VSync @ 16.67 ms) */
    for (int i = 0; i < 6; ++i) {
        env_advance_us(8333U);
        if ((i & 1) == 0) {
            v71r7_layer0_vsync_hook(3U);
        }
        s10_enqueue_evf_frame((i & 1) ? src2 : src1);
    }
    uint8_t src120 = 0U, vs120 = 0U;
    v71r7_host_test_get_r24_state(&src120, &vs120);
    assert(src120 == 1U && vs120 == 0U);

    /* 24a: Run continuous 3D LUT + XM6 HDF+Grain under 120 Hz ISP / 60 Hz VSync for 25 VSyncs.
     *      Verify: overlapped_frames rises strongly, wait_no_bank==0, pace_30==0, 0 8ms double-swaps! */
    uint32_t ov_before = atomic_load(&m->overlapped_frames);
    uint32_t grd_before = atomic_load(&m->grades);
    uint32_t sub_before = atomic_load(&m->evf_substituted);
    uint32_t wnb_before = atomic_load(&m->wait_no_bank);

    g_s24_src1 = src1;
    g_s24_src2 = src2;
    g_s24_vsync_budget = 25U;
    g_s24_flip = 0U;
    g_s24_min_if_ms = 999U;
    g_s24_8ms_swaps = 0U;
    g_env.on_sleep = s24_on_sleep;
    g_env.sleep_return_err = 0;
    uint32_t st_rc = v71r7_layer0_worker_step();
    assert(st_rc == V71R7_L0_OK || st_rc == V71R7_L0_EMPTY);
    g_env.on_sleep = NULL;
    g_env.sleep_return_err = 0;

    uint32_t d_ov = atomic_load(&m->overlapped_frames) - ov_before;
    uint32_t d_grd = atomic_load(&m->grades) - grd_before;
    uint32_t d_sub = atomic_load(&m->evf_substituted) - sub_before;
    uint32_t d_wnb = atomic_load(&m->wait_no_bank) - wnb_before;
    uint8_t p30 = 99U;
    uint32_t sw = 99U;
    v71r7_host_test_get_r11_state(&p30, NULL, NULL, &sw, NULL, NULL, NULL, NULL);

    assert(d_grd >= 20U);
    assert(d_ov >= d_grd / 2U); /* Async XM6 overlap stays ACTIVE under s120==1 + 3D LUT! */
    assert(d_wnb == 0U);        /* Zero 5-bank starvation! */
    assert(p30 == 0U && sw == 0U);
    assert(g_s24_8ms_swaps == 0U && g_s24_min_if_ms >= 16U); /* ZERO 8 ms double-swaps! */

    /* 24b: Direct hold_60hz test (exact real-Z8 timing):
     *      Grade Frame A on VSync V, present Frame A at start of VSync V+1 (so last_present_vsync=V+1),
     *      then grade Frame B on VSync V+1 (simulating in-flight Frame B finishing at +0.25 ms inside V+1!).
     *      At +8.333 ms (mid-VSync V+1, SAME evf_vsync_seq!) display_hook MUST hold Frame A
     *      (disp_kept_current++, NOT 8 ms double-swap!), then at +16.667 ms on VSync V+2
     *      display_hook MUST present Frame B cleanly (~60.0 fps, ZERO +8.33 ms phase drift)! */
    fs.on_async_begin = NULL;
    fs.async_poll_busy_reads = 0;
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U); /* VSync V */
    s10_enqueue_evf_frame(src1);
    assert(step_bounded(1U) == V71R7_L0_OK); /* Grades Frame A on VSync V (last_evf_paced_vsync=V) */

    /* VSync V+1 arrives: present Frame A (records last_present_vsync_lo = V+1), then grade Frame B
     * inside the SAME VSync V+1 (allowed since V+1 > V)! */
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U); /* VSync V+1 */
    assert(v71r7_layer0_display_hook(2U, g_s24_evf_desc) == 1U); /* Presents Frame A at t=0 of V+1 */
    s10_enqueue_evf_frame(src2);
    assert(step_bounded(1U) == V71R7_L0_OK); /* Frame B now BANK_READY inside SAME VSync V+1! */

    /* Mid-VSync 120 Hz display_hook call (+8.333 ms, SAME evf_vsync_seq == V+1!) with Frame B ready: */
    env_advance_us(8333U);
    uint32_t sub_mid = atomic_load(&m->evf_substituted);
    uint32_t kept_mid = atomic_load(&m->disp_kept_current);
    assert(v71r7_layer0_display_hook(2U, g_s24_evf_desc) == 1U);
    assert(atomic_load(&m->evf_substituted) == sub_mid);      /* NOT double-swapped at 8.33 ms! */
    assert(atomic_load(&m->disp_kept_current) == kept_mid + 1U);

    /* Next 60 Hz VSync V+2 (+8.334 ms -> total ~16.9 ms) -> MUST present Frame B immediately! */
    env_advance_us(8334U);
    v71r7_layer0_vsync_hook(3U); /* VSync V+2 */
    assert(v71r7_layer0_display_hook(2U, g_s24_evf_desc) == 1U);
    assert(atomic_load(&m->evf_substituted) == sub_mid + 1U); /* Substituted cleanly on V+2! */
    assert(atomic_load(&m->last_interframe_ms) >= 16U && atomic_load(&m->last_interframe_ms) <= 17U);

    /* 24c: FilmSim-only 45MP Still (xm6_still_in_flight == 1, LUT io_gate frame_count == 0):
     *      when begin_hdf_nv12 returns 1 (XM6 busy), Layer 0 MUST skip slow ARM NEON HDF! */
    g_env.lut_active = 0;
    v71r7_layer0_notify_lut_changed(26U, 0);
    g_env.xm6_still_in_flight = 1;
    fs.async_begin_rc = 1; /* Simulate XM6 Core 0 busy during FilmSim 45MP Still */
    fs.hdf_calls = 0U;
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src2);
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src1);
    uint32_t grd_still = atomic_load(&m->grades);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) > grd_still);
    assert(fs.hdf_calls == 0U); /* Skipped slow 27 ms ARM NEON HDF cleanly! */

    /* Confirm normal ARM fallback still works when xm6_still_in_flight == 0 */
    g_env.xm6_still_in_flight = 0;
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src2);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(fs.hdf_calls >= 1U);

    free(src1);
    free(src2);
    printf("  PASS (24a 3DLUT+XM6 s120=1 d_grd=%u d_ov=%u d_sub=%u min_if=%ums 8ms_swaps=0 wnb=0, 24b hold_60hz 8.33ms->kept 16.67ms->sub, 24c FilmSim still_in_flight skips ARM HDF)\n",
           d_grd, d_ov, d_sub, g_s24_min_if_ms);
}

/* ============================================================================
 * Suite 25: V71.7-r28 EVF photo_active 30 fps CPU2 Yield + LUT Non-Dropout
 *   25a: When filmsim_runtime_photo_active() == 1 on EVF, Layer 0 paces cleanly
 *        to 30 fps (need_vsync == 2), disables 2-bank async overlap & SMP helper
 *        stealing, yields SLEEP_MS(1) after each frame so prio-31 photo0 finishes
 *        at LCD speed, keeps LUT+HDF+Grain visible, and NEVER trips evf_pace_30!
 *   25b: Across a 400 ms shutter blackout (> 250 ms SOURCE_MAX_AGE_MS) while
 *        photo_active == 1, display_hook keeps the already-graded previous bank
 *        with ZERO disp_stock_pass (no ungraded stock LUT flash-off!).
 * ============================================================================ */
static void test_suite25_r28_photo_active_evf_yield_and_lut_keep(void)
{
    printf("[Suite 25] V71.7-r28 EVF photo_active 30fps yield + LUT non-dropout...\n");
    env_reset();
    env_set_route_evf();
    assert(v71r7_layer0_init() == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 42U;
    v71r7_layer0_notify_lut_changed(42U, 1);

    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 2U, .zf_intensity = 3U, .xm6_mode = 0U, .cfg_version = 9U
    };
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .begin_hdf_nv12 = mock_fs_begin_hdf,
        .poll_hdf_done = mock_fs_poll_hdf,
        .finish_hdf_nv12 = mock_fs_finish_hdf,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee,
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(step_bounded(1U) == V71R7_L0_OK);

    uint8_t *src = alloc_aligned_512(0x1C2000U);
    fill_source_frame(src, 1280U, 852U, 40U, 100U);
    _Alignas(8) uint8_t evf_desc[0x140];
    build_display_desc(evf_desc, 1280U, 852U, 1, 0xA05000000ULL, 0xA0512C000ULL);
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

    for (int i = 0; i < 6; ++i) {
        env_advance_us(16667U);
        v71r7_layer0_vsync_hook(3U);
    }

    /* Warmup normal 60 fps EVF frame -> substituted into HW */
    s10_enqueue_evf_frame(src);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    assert(atomic_load(&m->evf_substituted) == 1U);
    assert(g_env.lut_last_use_smp == 1);

    /* 25b: Simulate 400 ms shutter blackout (> 250 ms SOURCE_MAX_AGE_MS) while photo_active == 1 */
    g_env.photo_active = 1;
    uint32_t sp_before = atomic_load(&m->disp_stock_pass);
    uint32_t kept_before = atomic_load(&m->disp_kept_current);
    for (int k = 0; k < 24; ++k) { /* 24 * 16.67 ms = 400 ms > 250 ms! */
        env_advance_us(16667U);
        v71r7_layer0_vsync_hook(3U);
        assert(v71r7_layer0_display_hook(2U, evf_desc) == 1U);
    }
    assert(atomic_load(&m->disp_stock_pass) == sp_before); /* ZERO ungraded stock LUT flash-off! */
    assert(atomic_load(&m->disp_kept_current) == kept_before + 24U);

    /* 25a: During photo_active == 1, EVF paces to 30 fps (need_vsync == 2), single-core LUT,
     *      synchronous XM6 (no 2-bank async overlap), yields SLEEP_MS(1), evf_pace_30 stays 0! */
    /* Enqueue 1 prime frame after 400ms blackout so head-lag (source_lag=1) points to a fresh frame! */
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    uint32_t grd0 = atomic_load(&m->grades);
    uint32_t slp0 = g_env.sleep_ms1_calls;
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == grd0 + 1U);
    assert(g_env.lut_last_use_smp == 0);      /* Freed CPU1 SMP helper for photo0! */
    assert(g_env.sleep_ms1_calls > slp0);     /* Yielded CPU2 via preview_delay SLEEP_MS(1)! */
    assert(fs.async_in_flight == 0);       /* Synchronous drain, zero 2-bank async overlap! */
    assert(v71r7_layer0_last_stages_applied() ==
           (V71R7_L0_STAGE_LUT | V71R7_L0_STAGE_HDF | V71R7_L0_STAGE_GRAIN));

    /* +1 VSync only -> paced (need_vsync == 2 -> does NOT grade on odd VSync!) */
    uint32_t grd1 = atomic_load(&m->grades);
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == grd1); /* Skipped odd VSync -> clean 30 fps! */

    /* +2nd VSync -> grades immediately! */
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == grd1 + 1U);

    uint8_t p30 = 99U;
    v71r7_host_test_get_r11_state(&p30, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    assert(p30 == 0U); /* NEVER falsely tripped evf_pace_30 = 1! */

    /* Photo finishes -> photo_active drops to 0 -> instant return to 60 fps + SMP! */
    g_env.photo_active = 0;
    uint32_t grd2 = atomic_load(&m->grades);
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(3U);
    s10_enqueue_evf_frame(src);
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == grd2 + 1U);
    assert(g_env.lut_last_use_smp == 1);

    free(src);
    printf("  PASS (25a EVF photo_active=1 -> 30fps sync+yield+SMP=0, evf_pace_30=0, instant 60fps recovery; 25b 400ms blackout disp_stock_pass=0)\n");
}

extern void v71r7_host_test_get_lcd_120_state(uint8_t *lcd_src_120hz_out, uint8_t *lcd_120_on_60_out);

/* ============================================================================
 * Suite 26: V71.7-r29 Full-Frame Cross-Chunk DMA Tear / Ring-Wrap Guard (lag=1)
 *           & Rear LCD 120 Hz ISP -> 60 Hz VSync Cadence Lock
 *   26a: Default source_lag=1 cross-chunk row-432 split & active ISP DMA sweep:
 *        (i)   Silent ISP overwrite at row=432 l0_pool_unlock() (Chunk 0 = Y=60,
 *              Chunk 1 = Y=180 where raw==dst==180 previously passed spot check!)
 *              -> 100% caught & dropped (0 split upper/lower frames, 0 LBUF push);
 *        (ii)  Top-down ISP DMA mid-sweep overwriting rows 0..240 AFTER Chunk 0
 *              copied them -> caught by final-chunk 16-Y + 8-UV post_raw==pre_raw;
 *        (iii) 3-buffer Pool 0 active-DMA wrap (head - gen == 2 at row=432 unlock
 *              before source->y is re-enqueued) AND 4-buffer forward ring wrap ->
 *              aborted cleanly via lag0_recycled_skips, followed by clean recovery!
 *   26b: Rear LCD (1024x682, grain=3 + LUT) under 120 Hz ISP (8.33 ms) on 60 Hz
 *        LCD VSync (16.67 ms): locks to 1 grade/VSync, hold_60hz prevents < 13 ms
 *        mid-VSync double-substitutions, prefer_latest drops stale 2-bank backlog,
 *        and returning to 60 Hz ISP clears lcd_src_120hz back to 0 cleanly!
 * ============================================================================ */
static uint8_t *g_s26_buf[4];
static int      g_s26_mode = 0;
static uint64_t g_s26_stamp = 26000U;

static void s26_enqueue_lcd(uint8_t *buf)
{
    _Alignas(8) uint8_t pkt[0x40];
    uint64_t rect = 0U;
    build_enqueue_packet(pkt, &rect, 1024U, 682U, 0U,
                         (uintptr_t)buf, (uintptr_t)(buf + 0x12C000U));
    assert(v71r7_layer0_enqueue_hook(0U, pkt, &rect, &g_s26_stamp,
                                     (void *)v71r7_host_stock_complete_cb()) == 1U);
    ++g_s26_stamp;
}

static void s26_on_pool_unlock(uint32_t unlock_idx)
{
    if (unlock_idx != 1U) {
        return; /* Act right at the row=432 unlock between Chunk 0 (0..431) and Chunk 1 (432..681)! */
    }
    if (g_s26_mode == 1) {
        /* (i) Silent full-buffer ISP overwrite between Chunk 0 and Chunk 1:
         *     Chunk 1 will copy Y=180 so raw[432..681]==dst[432..681]==180, while dst[0..431]==60! */
        fill_source_frame(g_s26_buf[0], 1024U, 682U, 180U, 200U);
    } else if (g_s26_mode == 2) {
        /* (ii) Top-down ISP DMA mid-sweep overwriting rows 0..240 AFTER Chunk 0 already copied them,
         *      while rows 432..681 and UV remain untouched at Y=70 / UV=110! */
        memset(g_s26_buf[1], 210U, 1024U * 240U);
    } else if (g_s26_mode == 3) {
        /* (iii-a) 3-buffer Pool 0 [buf0, buf1, buf2]: worker is copying buf0 (gen = head - 1);
         *         buf2 completes mid-copy (head - gen becomes 2 == period - 1), meaning ISP
         *         hardware DMA has rotated back onto buf0 even before any pixel row changes! */
        s26_enqueue_lcd(g_s26_buf[2]);
    } else if (g_s26_mode == 4) {
        /* (iii-b) 4-buffer Pool 0 forward wrap: buf2, buf3, AND buf0 all enqueue mid-copy! */
        s26_enqueue_lcd(g_s26_buf[2]);
        s26_enqueue_lcd(g_s26_buf[3]);
        fill_source_frame(g_s26_buf[0], 1024U, 682U, 222U, 190U);
        s26_enqueue_lcd(g_s26_buf[0]);
    }
}

static void test_suite26_r29_fullframe_tear_guard_and_lcd_120hz_lock(void)
{
    printf("[Suite 26] V71.7-r29 Full-frame row-432 tear/DMA guard (lag=1) & LCD 120Hz->60Hz lock...\n");
    env_reset();
    env_set_route_lcd();
    assert(v71r7_layer0_init() == 0);
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();
    assert(atomic_load(&m->source_lag) == 1U); /* Default source_lag == 1! */

    uint8_t *tee_y = alloc_aligned_512(1024U * 682U);
    uint8_t *tee_uv = alloc_aligned_512(1024U * 341U);
    g_env.live_push_enable = 1;
    g_env.live_push_dst_y = tee_y;
    g_env.live_push_dst_uv = tee_uv;

    /* Match real-camera diagnostic profile: Zf Grain=3 (+ HDF=1 so Live tee is active too) */
    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){
        .active = 1U, .hdf_level = 1U, .zf_intensity = 3U, .xm6_mode = 1U, .cfg_version = 1U
    };
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
        .apply_hdf_nv12 = mock_fs_apply_hdf,
        .apply_grain_nv12 = mock_fs_apply_grain,
        .apply_grain_and_tee_nv12 = mock_fs_apply_grain_and_tee,
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    assert(step_bounded(1U) == V71R7_L0_OK);

    for (int i = 0; i < 4; ++i) {
        g_s26_buf[i] = alloc_aligned_512(0x1C2000U);
    }
    _Alignas(8) uint8_t lcd_desc[0x140];
    build_display_desc(lcd_desc, 1024U, 682U, 0, 0xA05000000ULL, 0xA0512C000ULL);

    /* Present clean baseline Frame A (buf3, Y=40 -> HDF: 35 -> Grain ^3: 32) */
    fill_source_frame(g_s26_buf[3], 1024U, 682U, 40U, 100U);
    fill_source_frame(g_s26_buf[0], 1024U, 682U, 60U, 110U);
    env_advance_ms(17U);
    v71r7_layer0_vsync_hook(0U);
    s26_enqueue_lcd(g_s26_buf[3]);
    env_advance_ms(17U);
    v71r7_layer0_vsync_hook(0U);
    s26_enqueue_lcd(g_s26_buf[0]); /* head=2, lag=1 -> grades gen=1 (buf3, Y=40) */
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == 1U);
    assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
    uint64_t clean_bank_raw = g_env.stock_display_seen_y;
    const uint8_t *clean_y = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)clean_bank_raw);
    assert(clean_y[0] == clean_y[681U * 1024U]); /* Top & bottom rows 100% uniform! */

    /* 26a(i): Mid-copy row=432 split under default source_lag=1!
     *         Enqueue buf1 so worker copies gen=2 (buf0, Y=60). At row=432 unlock, ISP overwrites
     *         buf0 with Y=180! MUST reject torn frame (0 grades, 0 Live push, holds clean Frame A)! */
    fill_source_frame(g_s26_buf[1], 1024U, 682U, 70U, 110U);
    env_advance_ms(17U);
    v71r7_layer0_vsync_hook(0U);
    s26_enqueue_lcd(g_s26_buf[1]); /* head=3, lag=1 -> tries gen=2 (buf0) */
    uint32_t grd0 = atomic_load(&m->grades);
    uint32_t lp0 = g_env.live_push_commit_ok;
    uint32_t td0 = 0U, rs0 = 0U;
    v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, &td0, &rs0, NULL, NULL);
    g_env.pool_unlock_calls = 0U;
    g_s26_mode = 1;
    g_env.on_pool_unlock = s26_on_pool_unlock;
    assert(step_bounded(1U) == V71R7_L0_OK);
    g_env.on_pool_unlock = NULL;
    g_s26_mode = 0;

    uint32_t td1 = 0U, rs1 = 0U;
    v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, &td1, &rs1, NULL, NULL);
    assert(atomic_load(&m->grades) == grd0);           /* Torn upper/lower frame NEVER published! */
    assert(g_env.live_push_commit_ok == lp0);          /* Torn frame NEVER committed to Live LBUF! */
    assert(td1 == td0 + 1U);                           /* Recorded in lag0_tear_drops! */
    assert(atomic_load(&m->mismatch_y) >= 1U);
    assert(atomic_load(&m->source_lag) == 1U);         /* Preserved source_lag == 1! */
    assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
    assert(g_env.stock_display_seen_y == clean_bank_raw); /* Smoothly held previous clean frame! */

    /* 26a(ii): Top-down ISP DMA mid-sweep overwriting rows 0..240 of buf1 AFTER Chunk 0 copied it */
    fill_source_frame(g_s26_buf[2], 1024U, 682U, 80U, 115U);
    env_advance_ms(17U);
    v71r7_layer0_vsync_hook(0U);
    s26_enqueue_lcd(g_s26_buf[2]); /* head=4, lag=1 -> tries gen=3 (buf1, Y=70) */
    g_env.pool_unlock_calls = 0U;
    g_s26_mode = 2;
    g_env.on_pool_unlock = s26_on_pool_unlock;
    assert(step_bounded(1U) == V71R7_L0_OK);
    g_env.on_pool_unlock = NULL;
    g_s26_mode = 0;

    uint32_t td2 = 0U;
    v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, &td2, NULL, NULL, NULL);
    assert(atomic_load(&m->grades) == grd0);           /* DMA-swept jelly frame NEVER published! */
    assert(td2 == td1 + 1U);

    /* 26a(iii): Establish 3-buffer Pool 0 history [buf0, buf1, buf2, buf0, buf1], then trigger
     *           active-DMA ring-period wrap (buf2 arrives at row=432 unlock -> head - gen == 2 == 3 - 1)
     *           BEFORE buf0 pixels are even touched! Worker aborts buf0 (recycled_skips++) and
     *           on next step cleanly grades fresh buf1 (Y=90) with 100% top-to-bottom uniformity! */
    fill_source_frame(g_s26_buf[0], 1024U, 682U, 84U, 120U);
    fill_source_frame(g_s26_buf[1], 1024U, 682U, 90U, 120U);
    fill_source_frame(g_s26_buf[2], 1024U, 682U, 96U, 120U);
    env_advance_ms(17U);
    s26_enqueue_lcd(g_s26_buf[0]); /* gen=5: buf0 (prior buf0 was gen=2 -> period d = 3!) */
    env_advance_ms(17U);
    s26_enqueue_lcd(g_s26_buf[1]); /* gen=6: buf1 -> worker picks gen=5 (buf0, period=3) */
    v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, NULL, &rs0, NULL, NULL);
    g_env.pool_unlock_calls = 0U;
    g_s26_mode = 3; /* Enqueues buf2 (gen=7) at row=432 unlock -> head-gen=2 >= 3-1! */
    g_env.on_pool_unlock = s26_on_pool_unlock;
    assert(step_bounded(1U) == V71R7_L0_OK); /* Aborts gen=5 on active DMA wrap + sleeps 1 ms */
    g_env.on_pool_unlock = NULL;
    g_s26_mode = 0;

    v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, NULL, &rs1, NULL, NULL);
    assert(rs1 >= rs0 + 1U);                 /* Active-DMA 3-buffer wrap caught before pixel tear! */
    assert(atomic_load(&m->grades) == grd0); /* Wrapped buf0 not published! */

    /* Next step immediately grades fresh clean gen=6 (buf1, Y=90) and presents uniform top/bottom! */
    assert(step_bounded(1U) == V71R7_L0_OK);
    assert(atomic_load(&m->grades) == grd0 + 1U);
    v71r7_layer0_vsync_hook(0U);
    assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
    const uint8_t *rec_y = (const uint8_t *)v71r7_host_ws_to_cpu((uintptr_t)g_env.stock_display_seen_y);
    assert(rec_y[0] == rec_y[300U * 1024U] && rec_y[0] == rec_y[681U * 1024U]);

    /* Also verify 4-buffer forward ring wrap (mode 4) increments recycled_skips and drops cleanly */
    env_advance_ms(17U);
    s26_enqueue_lcd(g_s26_buf[0]);
    env_advance_ms(17U);
    s26_enqueue_lcd(g_s26_buf[1]); /* Worker picks buf0; mode 4 wraps buf2->buf3->buf0 at row=432! */
    uint32_t grd_pre4 = atomic_load(&m->grades);
    uint32_t rs_pre4 = 0U;
    v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, NULL, &rs_pre4, NULL, NULL);
    g_env.pool_unlock_calls = 0U;
    g_s26_mode = 4;
    g_env.on_pool_unlock = s26_on_pool_unlock;
    assert(step_bounded(1U) == V71R7_L0_OK);
    g_env.on_pool_unlock = NULL;
    g_s26_mode = 0;
    uint32_t rs_post4 = 0U;
    v71r7_host_test_get_r11_state(NULL, NULL, NULL, NULL, NULL, &rs_post4, NULL, NULL);
    assert(rs_post4 >= rs_pre4 + 1U);
    assert(atomic_load(&m->grades) == grd_pre4);

    /* 26b: Rear LCD (1024x682) 120 Hz ISP (8.33 ms) -> 60 Hz LCD VSync (16.67 ms) cadence lock! */
    g_env.live_push_enable = 0;
    for (int i = 0; i < 6; ++i) {
        env_advance_us(16667U);
        v71r7_layer0_vsync_hook(0U);
        fill_source_frame(g_s26_buf[i & 3], 1024U, 682U, (uint8_t)(40 + i), 128U);
        s26_enqueue_lcd(g_s26_buf[i & 3]);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
    }
    uint8_t lcd120 = 99U, lcd_lock = 99U;
    v71r7_host_test_get_lcd_120_state(&lcd120, &lcd_lock);
    assert(lcd120 == 0U && lcd_lock == 0U);

    /* Boost Rear LCD ISP + display_hook to 120 Hz (8.333 ms) across 60 60Hz LCD VSyncs (1.0 s):
     *   - 120 ISP enqueues + 120 display_hook(0U) calls;
     *   - Worker must pace to ~1 grade per 60 Hz VSync (~60..63 grades, NOT 120!);
     *   - hold_60hz must prevent ANY mid-VSync 8.33 ms double-substitution (min interframe >= 16 ms)! */
    uint32_t lcd_grd0 = atomic_load(&m->grades);
    uint32_t lcd_sub0 = atomic_load(&m->lcd_substituted);
    uint32_t lcd_kept0 = atomic_load(&m->disp_kept_current);
    uint32_t min_lcd_if_ms = 999U;

    for (int v = 0; v < 60; ++v) {
        /* Start of 60 Hz LCD VSync: VSync ticks + 120 Hz ISP frame 2v */
        env_advance_us(8333U);
        v71r7_layer0_vsync_hook(0U);
        fill_source_frame(g_s26_buf[(2 * v) & 3], 1024U, 682U, (uint8_t)(50 + (v & 63)), 128U);
        s26_enqueue_lcd(g_s26_buf[(2 * v) & 3]);
        assert(step_bounded(1U) == V71R7_L0_OK);
        uint32_t s_pre = atomic_load(&m->lcd_substituted);
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
        if (v >= 3 && atomic_load(&m->lcd_substituted) > s_pre) {
            uint32_t if_ms = atomic_load(&m->last_interframe_ms);
            if (if_ms > 0U && if_ms < min_lcd_if_ms) {
                min_lcd_if_ms = if_ms;
            }
        }

        /* Mid-VSync (+8.334 ms, SAME 60 Hz LCD vsync_seq!): 120 Hz ISP frame 2v+1 */
        env_advance_us(8334U);
        fill_source_frame(g_s26_buf[(2 * v + 1) & 3], 1024U, 682U, (uint8_t)(51 + (v & 63)), 128U);
        s26_enqueue_lcd(g_s26_buf[(2 * v + 1) & 3]);
        assert(step_bounded(2U) == V71R7_L0_OK);
        s_pre = atomic_load(&m->lcd_substituted);
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
        if (v >= 3) {
            assert(atomic_load(&m->lcd_substituted) == s_pre); /* ZERO 8.33 ms mid-VSync swaps! */
        }
    }

    uint32_t d_lcd_grd = atomic_load(&m->grades) - lcd_grd0;
    uint32_t d_lcd_sub = atomic_load(&m->lcd_substituted) - lcd_sub0;
    uint32_t d_lcd_kept = atomic_load(&m->disp_kept_current) - lcd_kept0;
    v71r7_host_test_get_lcd_120_state(&lcd120, &lcd_lock);
    assert(lcd120 == 1U && lcd_lock == 1U);
    assert(d_lcd_grd >= 58U && d_lcd_grd <= 64U); /* Locked ~60 fps (halved redundant 120fps CPU load!) */
    assert(d_lcd_sub >= 58U && d_lcd_sub <= 64U);
    assert(d_lcd_kept >= 56U);                    /* Mid-VSync calls cleanly held current bank! */
    assert(min_lcd_if_ms >= 16U);                 /* Strictly >= 16 ms VSync-locked cadence! */

    /* Return to calm 60 Hz LCD ISP (4+ slow frames) -> clears lcd_src_120hz back to 0! */
    for (int i = 0; i < 5; ++i) {
        env_advance_us(16667U);
        v71r7_layer0_vsync_hook(0U);
        s26_enqueue_lcd(g_s26_buf[i & 3]);
        assert(step_bounded(1U) == V71R7_L0_OK);
        assert(v71r7_layer0_display_hook(0U, lcd_desc) == 1U);
    }
    v71r7_host_test_get_lcd_120_state(&lcd120, &lcd_lock);
    assert(lcd120 == 0U && lcd_lock == 0U);

    for (int i = 0; i < 4; ++i) {
        free(g_s26_buf[i]);
        g_s26_buf[i] = NULL;
    }
    free(tee_y);
    free(tee_uv);
    printf("  PASS (26a lag=1 row-432 tear+DMA sweep+3/4-buf wrap 0 torn/0 LBUF leak; 26b LCD 120Hz->60Hz d_grd=%u d_sub=%u min_if=%ums)\n",
           d_lcd_grd, d_lcd_sub, min_lcd_if_ms);
}

/* ============================================================================
 * SUITE 27: Non-HDF/Non-Grain Preview Tear & Jelly Root-Cause Fixes + 'PVTR' Sensor
 *           27a: Dormant (LUT=Off, HDF=Off, Grain=Off) 0-MMIO P0TP 4-slot tap,
 *                stock C0 6-buffer scanout wrap (dist>=5 & dist==6), mid-VSync
 *                double-flip, and >=40ms APPLV stall telemetry
 *           27b: Rear LCD LUT=On, HDF=Off, Grain=Off + Live=On 60fps reverse-feed
 *                unstick (skips 30fps live_reused trap, pushes untorn LBUF tee)
 * ============================================================================ */
static void test_suite27_r30_non_hdf_lut_reverse_feed_and_pvtr_sensor(void)
{
    printf("[Suite 27] Non-HDF/non-Grain P0TP 0-MMIO tap, PVTR stock scanout sensor & LUT-only 60fps reverse feed...\n");
    env_reset();
    assert(v71r7_layer0_init() == 0);
    const Layer0Metrics *m = v71r7_layer0_metrics_ptr();

    /* 27a: Completely dormant Layer 0 (LUT=Off, HDF=Off, Grain=Off, 0 B workspace) */
    uint8_t *pbuf[6];
    for (int i = 0; i < 6; ++i) {
        pbuf[i] = alloc_aligned_512(0x1C2000U);
        fill_source_frame(pbuf[i], 1024U, 682U, (uint8_t)(20 + i * 10), 128U);
    }

    /* Simulate stock engine1548 Display Layer 0 scanning out pbuf[0] while 120 Hz ISP
     * cycles through all 6 Pool 0 buffers (pbuf[0..5]) and wraps back onto pbuf[0]! */
    g_env.disp_cache_desc_y  = (uint64_t)(uintptr_t)pbuf[0];
    g_env.disp_cache_desc_uv = (uint64_t)(uintptr_t)(pbuf[0] + 0x12C000U);
    v71r7_layer0_vsync_hook(0U);
    for (int i = 0; i < 6; ++i) {
        env_advance_us(8333U);
        s26_enqueue_lcd(pbuf[i]);
    }
    assert(v71r7_layer0_workspace_allocated() == 0); /* Strictly 0 B workspace while dormant! */

    const V71r7Pool0Tap *tap = v71r7_pool0_tap();
    const V71r7PvTelem  *pv  = v71r7_pv_telem();
    assert(tap->magic == V71R7_POOL0_TAP_MAGIC);
    assert(tap->head_seq == 6ULL);
    assert(tap->active_route == 0U);
    assert(tap->last_dt_us == 8333U);
    /* Latest 4 completed frames (seq 3..6) are intact in lock-free P0TP ring */
    for (uint64_t q = 3ULL; q <= 6ULL; ++q) {
        const V71r7Pool0TapSlot *sl = &tap->slots[(q - 1ULL) & 3ULL];
        assert(sl->seq == q);
        assert(sl->y_norm == (uint64_t)(uintptr_t)pbuf[q - 1ULL]);
        assert(sl->width == 1024U && sl->height == 682U);
    }
    assert(pv->magic == V71R7_PV_TELEM_MAGIC && pv->bytes == 128U);
    assert(pv->isp_frames_total == 6U);
    assert(pv->isp_120hz_frames == 5U);
    assert(pv->pool0_nbufs_seen == 6U);
    assert(pv->stock_scan_wrap_cnt == 1U); /* seq=6 vs disp pbuf[0] (seq=1) -> dist=5 caught! */
    assert(pv->max_scan_ring_dist == 5U);
    assert(pv->last_anom_kind == V71R7_PV_ANOM_STOCK_SCAN_WRAP);

    /* Frame 7 wraps C0 completion directly onto pbuf[0] while pbuf[0] is STILL in DISP_CACHE_DESC -> dist=6! */
    env_advance_us(8333U);
    s26_enqueue_lcd(pbuf[0]);
    assert(pv->stock_scan_wrap_cnt == 2U);
    assert(pv->max_scan_ring_dist == 6U);

    /* Mid-VSync unsynchronized double Layer 0 flip (two distinct buffers within 1 VSync, 4ms apart) */
    _Alignas(8) uint8_t d0[0x140], d1[0x140];
    build_display_desc(d0, 1024U, 682U, 0, (uint64_t)(uintptr_t)pbuf[1], (uint64_t)(uintptr_t)(pbuf[1] + 0x12C000U));
    build_display_desc(d1, 1024U, 682U, 0, (uint64_t)(uintptr_t)pbuf[2], (uint64_t)(uintptr_t)(pbuf[2] + 0x12C000U));
    env_advance_us(16667U);
    v71r7_layer0_vsync_hook(0U);
    assert(v71r7_layer0_display_hook(0U, d0) == 1U);
    env_advance_us(4000U); /* Same VSync seq, only 4 ms later! */
    assert(v71r7_layer0_display_hook(0U, d1) == 1U);
    assert(pv->disp_mid_vsync_flip_cnt == 1U);
    assert(pv->last_anom_kind == V71R7_PV_ANOM_MID_VSYNC_FLIP);

    /* >= 40 ms APPLV enqueue stall (exceeds 120 Hz 6-buffer 41.7 ms wrap budget) */
    g_env.disp_cache_desc_y = (uint64_t)(uintptr_t)pbuf[0]; /* seq=7 -> dist=1 (clean scanout) */
    env_advance_us(45000U);
    s26_enqueue_lcd(pbuf[1]);
    assert(pv->isp_gap_40ms_cnt == 1U);
    assert(pv->last_anom_kind == V71R7_PV_ANOM_ISP_GAP_40MS);

    /* 27b: Rear LCD LUT=On, HDF=Off (0), Grain=Off (0) + Live Photo=On:
     *      MUST NOT fall into legacy 30fps live_reused trap; MUST grade fresh source under
     *      POOL_MUTEX + 16-band tear guard at 60fps and push reverse feed into Live LBUF! */
    uint8_t *tee_y  = alloc_aligned_512(1024U * 682U);
    uint8_t *tee_uv = alloc_aligned_512(1024U * 341U);
    MockFilmSim fs;
    memset(&fs, 0, sizeof(fs));
    fs.state = (V71r7WysiwygState){.active = 0U, .hdf_level = 0U, .zf_intensity = 0U, .cfg_version = 1U};
    V71r7WysiwygOps wops = {
        .ctx = &fs,
        .query_state = mock_fs_query_state,
        .is_still_capturing = mock_fs_is_still_capturing,
    };
    assert(v71r7_layer0_set_wysiwyg_ops(&wops) == 0);
    g_env.lut_active = 1;
    g_env.lut_gen = 7U;
    v71r7_layer0_notify_lut_changed(7U, 1);

    g_env.live_reuse_enable = 1; /* Legacy 30fps Live->LCD frame present, MUST be ignored! */
    g_env.live_reuse_seq = 1U;
    g_env.live_reuse_age_us = 8000U;
    g_env.live_reuse_stages = V71R7_L0_STAGE_LUT;
    g_env.live_reuse_fill_y = 222U;
    g_env.live_reuse_calls = 0U;

    g_env.live_push_enable = 1;
    g_env.live_push_dst_y = tee_y;
    g_env.live_push_dst_uv = tee_uv;
    g_env.live_push_commit_ok = 0U;

    assert(step_bounded(1U) == V71R7_L0_OK); /* Allocates workspace */
    for (int f = 0; f < 3; ++f) {
        env_advance_us(16667U);
        v71r7_layer0_vsync_hook(0U);
        fill_source_frame(pbuf[f], 1024U, 682U, (uint8_t)(60 + f * 5), 128U);
        s26_enqueue_lcd(pbuf[f]);
        assert(step_bounded(1U) == V71R7_L0_OK);
    }
    assert(g_env.live_reuse_calls == 0U);              /* 0 calls to legacy 30fps live_reuse! */
    assert(atomic_load(&m->live_reuse_hits) == 0U);
    assert(g_env.lut_apply_calls >= 2U);               /* Graded directly on 60fps Layer 0! */
    assert(g_env.live_push_commit_ok >= 2U);           /* Reverse Layer0->Live feed active! */
    assert(pv->l0_reverse_pushes >= 2U);

    for (int i = 0; i < 6; ++i) {
        free(pbuf[i]);
    }
    free(tee_y);
    free(tee_uv);
    printf("  PASS (27a P0TP 4-slot 0-MMIO tap + PVTR dist=5/6 wrap + mid-VSync + 40ms gap; 27b LUT-only 60fps reverse feed pushes=%u)\n",
           pv->l0_reverse_pushes);
}

int main(void)
{
    test_suite1_dormant_and_early_boot();
    test_suite2_workspace_spacer_and_quarantine();
    test_suite3_wysiwyg_pipeline_and_fences();
    test_suite4_hangfix_v69_pool_suspend_resume();
    test_suite5_power_sync_and_lifecycle_stop();
    test_suite6_hook_table_preimages();
    test_suite7_hung_xm6_dma_quarantine();
    test_suite8_r4_stability_mutex_unpin_suspend_still();
    test_suite9_r4_live_lcd_reuse_and_telemetry();
    test_suite10_r8_async_xm6_overlap_and_safety();
    test_suite11_r8_fused_grain_tee_and_live_push();
    test_suite12_r8_evf_start_vsync_pacing_and_hysteresis();
    test_suite13_r9_smp_copy_pacing_yield_and_lcd_reverse_feed();
    test_suite14_r10_evf_dual_poll_zero_lag_and_hysteresis();
    test_suite15_r11_all_improvements();
    test_suite16_r12_pacing_turn_xm6_fused_stnp();
    test_suite17_r13_evf_cadence_and_overlap();
    test_suite18_r14_full_5bank_pre_vsync_race_and_3t_skip();
    test_suite19_r15_display_claim_retry_and_live_indep_telemetry();
    test_suite20_r19_interleaved_xm6_during_still_grade();
    test_suite21_r17_tristate_pool_suspend_and_power_off_order();
    test_suite22_r20_evf_120hz_and_live_indep();
    test_suite23_r24_evf_120hz_isp_on_60hz_vsync();
    test_suite24_r25_evf_halfpress_af_3dlut_overlap_and_60hz_lock();
    test_suite25_r28_photo_active_evf_yield_and_lut_keep();
    test_suite26_r29_fullframe_tear_guard_and_lcd_120hz_lock();
    test_suite27_r30_non_hdf_lut_reverse_feed_and_pvtr_sensor();

    env_reset(); /* Final clean teardown for LeakSanitizer */
    printf("\nALL 27 V71.7-r30 LAYER 0 HOST SUITES PASSED (0 errors, 0 leaks)!\n");
    return 0;
}
