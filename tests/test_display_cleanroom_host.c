/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Host ASan+UBSan contract tests for clean-room core/display/:
 *   - memory.c (fx_memset/memcpy/memmove/memcmp/ram_copy/ram_zero/ram_equal)
 *   - scene.c  (fx_scene_validate boundary & RGBA8 image overflow checks)
 *   - fx_glyph_export.c (5x7 ASCII bitmap glyphs)
 *   - native_display.c (attach_global / present / detach / OpenVG state restore)
 */
#include "z8_display_vg.h"
#include "z8_display_mem.h"
#include <assert.h>
#include <stdio.h>

static _Alignas(8) uint8_t g_view[0x120];
static _Alignas(8) uint8_t g_surface[0x120];
static uintptr_t g_cur_view = 0;
static uint32_t g_view_id = 3u;
static uint32_t g_view_state = 1u;
static uint16_t g_vp[4] = { 0u, 0u, 1024u, 682u };
static void *g_inserted_obj = NULL;
static uint32_t g_vg_draws = 0u;
static uint32_t g_vg_clears = 0u;
static uint32_t g_vg_images = 0u;
static uint32_t g_submits = 0u;
static int g_scissor_state = 1;
static int g_matrix_mode = 0x1400;
static int g_gfx_lock_held = 0;
static int g_rpc_lock_held = 0;
static uint32_t g_rpc_locks = 0u;
static uint32_t g_rpc_unlocks = 0u;
static uint32_t g_vg_finishes = 0u;
static uint32_t g_vg_draw_pending = 0u;
static uint32_t g_vg_clear_pending = 0u;
static int g_enforce_vg_finish_order = 0;
static uint32_t g_icon32_selects = 0u;
static uint32_t g_icon32_active_mismatch_left = 0u;
static uint32_t g_mock_vg_err_code = 0u;
static uintptr_t g_icon32_backing_val = (uintptr_t)0xCAFEBABEu;
static void *g_icon32_child_obj = NULL;

static void mock_gfx_acq(void) { assert(!g_gfx_lock_held && !g_rpc_lock_held); g_gfx_lock_held = 1; }
static void mock_gfx_rel(void) { assert(g_gfx_lock_held && !g_rpc_lock_held); g_gfx_lock_held = 0; }
static void mock_rpc_lock(void) { assert(g_gfx_lock_held && !g_rpc_lock_held); g_rpc_lock_held = 1; ++g_rpc_locks; }
static void mock_rpc_unlock(void) {
    assert(g_gfx_lock_held && g_rpc_lock_held);
    assert(g_vg_draw_pending == 0u && g_vg_clear_pending == 0u);
    g_rpc_lock_held = 0;
    ++g_rpc_unlocks;
}
static void mock_vg_finish(void) {
    assert(g_gfx_lock_held && g_rpc_lock_held);
    ++g_vg_finishes;
    g_vg_draw_pending = 0u;
    g_vg_clear_pending = 0u;
}
static uintptr_t mock_icon32_select(const FxNativeDisplay *d) {
    (void)d;
    assert(g_gfx_lock_held && !g_rpc_lock_held);
    ++g_icon32_selects;
    return g_icon32_backing_val;
}
static uintptr_t mock_icon32_active_backing(void) {
    assert(g_gfx_lock_held && g_rpc_lock_held);
    if (g_icon32_active_mismatch_left > 0u) {
        --g_icon32_active_mismatch_left;
        return g_icon32_backing_val ^ (uintptr_t)0x1000u;
    }
    return g_icon32_backing_val;
}

static void mock_noop_ptr(void *p) { (void)p; }
static void mock_noop_void(void) {}
static uint32_t mock_view_id(void *v) { assert(v == g_view); return g_view_id; }
static uint32_t mock_view_state(void *v) { assert(v == g_view); return g_view_state; }
static void *mock_glob_surf(void *ctx, uint32_t idx) { (void)ctx; assert(idx == 4u); return g_surface; }
static uint32_t mock_cur_dev(void) { return 1u; }
static uint32_t mock_glob_tgt(uint32_t idx) { assert(idx == 4u); return 4u; }
static uint32_t mock_tgt_enabled(uint32_t a, uint32_t b, uint32_t c) { (void)a;(void)b;(void)c; return 0u; }
static void mock_tgt_enable(uint32_t a, uint32_t b, uint32_t c, uint32_t en) { (void)a;(void)b;(void)c;(void)en; }
static uint32_t mock_backing_rect(uint32_t a, uint32_t b, uint32_t c, void *out) {
    assert(a == 1u && b == 1u && c == 4u);
    fx_memcpy(out, g_vp, sizeof(g_vp));
    return 1u;
}
static uint32_t mock_dims(void) { return 1024u | (682u << 16); }
static uint32_t mock_list_count(void *l) { (void)l; return g_icon32_child_obj ? 1u : 0u; }
static void *mock_list_begin(void *l) { (void)l; return g_icon32_child_obj; }
static void *mock_list_next(void *l, void **c) {
    (void)l;
    void *cur = *c;
    *c = NULL;
    return cur;
}
static uint32_t mock_insert(void *s, void *o) { assert(s == g_surface); g_inserted_obj = o; return 1u; }
static uint32_t mock_remove(void *s, void *o) { assert(s == g_surface && o == g_inserted_obj); g_inserted_obj = NULL; return 1u; }
static void *mock_find(uint32_t id, void *s) { (void)s; return (g_inserted_obj && *(uint32_t *)g_inserted_obj == id) ? g_inserted_obj : NULL; }
static uint32_t mock_get_vis(void *s) { (void)s; return 0u; }
static void mock_set_vis(void *s, uint32_t v) { (void)s;(void)v; }
static void mock_paint_rect(const uint16_t *r, const uint32_t *sz, const void *b, void *p) { (void)r;(void)sz;(void)b;(void)p; }
static void mock_rgba_f32(uint32_t rgba, void *out) { (void)rgba; fx_memset(out, 0, 16u); }
static void *mock_cur_page(void) { return NULL; }
static void mock_submit(void *prog, uint32_t a, uint32_t b) { (void)prog; assert(a == 3u && b == 7u); ++g_submits; }
static uint32_t mock_ext_draw(void *surf, void *a, void *b) {
    (void)a; (void)b;
    assert(surf == g_surface);
    if (!g_inserted_obj) return 1u;
    uint32_t (*cb)(void *, void *) = *(uint32_t (**)(void *, void *))((uint8_t *)g_inserted_obj + 0x48u);
    return cb ? cb(g_inserted_obj, NULL) : 1u;
}
static uint32_t mock_vg_err(void) { return g_mock_vg_err_code; }
static uint32_t mock_vg_geti(uint32_t k) {
    if (k == 0x1131u) return (uint32_t)g_scissor_state;
    if (k == 0x1100u) return (uint32_t)g_matrix_mode;
    return 0u;
}
static void mock_vg_seti(uint32_t k, int32_t v) {
    if (k == 0x1131u) g_scissor_state = v;
    if (k == 0x1100u) g_matrix_mode = v;
}
static void mock_vg_getfv(uint32_t k, int32_t n, void *v) { (void)k; assert(n == 4); fx_memset(v, 0, 16u); }
static void mock_vg_setfv(uint32_t k, int32_t n, const void *v) { (void)k;(void)v; assert(n == 4); }
static void mock_vg_get_mtx(void *m) { fx_memset(m, 0, 36u); }
static void mock_vg_load_mtx(const void *m) { (void)m; }
static void mock_vg_clear(int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)x;(void)y;(void)w;(void)h;
    ++g_vg_clears;
    ++g_vg_clear_pending;
}
static uint32_t mock_vg_create_paint(void) { return 11u; }
static void mock_vg_destroy_paint(uint32_t p) { assert(p == 11u); }
static uint32_t mock_vg_get_paint(uint32_t m) { (void)m; return 5u; }
static void mock_vg_set_paint(uint32_t p, uint32_t m) { (void)p;(void)m; }
static void mock_vg_set_pi(uint32_t o, uint32_t k, int32_t v) { (void)o;(void)k;(void)v; }
static void mock_vg_set_pfv(uint32_t o, uint32_t k, int32_t n, const void *v) { (void)o;(void)k;(void)n;(void)v; }
static void mock_vg_append(uint32_t p, int32_t n, const uint8_t *s, const void *c) { assert(p == 7u && n > 0 && s && c); }
static void mock_vg_draw_path(uint32_t p, uint32_t m) { assert(p == 7u && m == 2u); ++g_vg_draws; }
static void mock_vg_clear_path(uint32_t p, uint32_t c) { assert(p == 7u && c == 0xfffu); }
static void mock_vg_destroy_path(uint32_t p) { assert(p == 7u); }
static uint32_t mock_vg_create_img(uint32_t fmt, int32_t w, int32_t h, uint32_t q) {
    assert(fmt == 193u && w > 0 && h > 0 && q == 1u);
    return 19u;
}
static void mock_vg_img_sub(uint32_t h, const void *d, int32_t st, uint32_t f, int32_t x, int32_t y, int32_t w, int32_t hh) {
    assert(h == 19u && d && st < 0 && f == 193u && x == 0 && y == 0 && w > 0 && hh > 0);
}
static void mock_vg_draw_img(uint32_t h) { assert(h == 19u); ++g_vg_images; ++g_vg_draw_pending; }
static void mock_vg_destroy_img(uint32_t h) {
    assert(h == 19u);
    /* Must never free DMA pixel buffer while a vgDrawImage is still pending! */
    if (g_enforce_vg_finish_order) assert(g_vg_draw_pending == 0u);
}

uint32_t fx_native_vg_create_path(uintptr_t fn) { (void)fn; return 7u; }
FxResult pb_output_initialize_global(void *surface) { assert(surface == g_surface); return FX_OK; }
uint32_t pb_output_valid(const void *surface) { assert(surface == g_surface); return 1u; }

#define P(x) ((uintptr_t)(x))
const FxNativeDisplayProfile fx_native_display_profile = {
    .ram_begin = 0u,
    .ram_end = UINTPTR_MAX,
    .current_view_pointer = P(&g_cur_view),
    .global_surface_index = 4u,
    .shooting_view_id = 3u,
    .gui_base_initialize = P(mock_noop_ptr),
    .gui_bind_target = P(mock_noop_ptr),
    .gui_extended_draw_body = P(mock_ext_draw),
    .gui_get_visible = P(mock_get_vis),
    .gui_object_insert = P(mock_insert),
    .gui_object_remove = P(mock_remove),
    .gui_set_visible = P(mock_set_vis),
    .gui_surface_initialize = P(mock_noop_ptr),
    .gui_target_dimensions = P(mock_dims),
    .native_constant_paint_rectangle = P(mock_paint_rect),
    .native_current_page = P(mock_cur_page),
    .native_global_surface = P(mock_glob_surf),
    .native_global_target = P(mock_glob_tgt),
    .native_graphics_acquire = P(mock_gfx_acq),
    .native_graphics_backing_rectangle = P(mock_backing_rect),
    .native_graphics_current_device = P(mock_cur_dev),
    .native_graphics_release = P(mock_gfx_rel),
    .native_graphics_target_enable = P(mock_tgt_enable),
    .native_graphics_target_enabled = P(mock_tgt_enabled),
    .native_list_begin = P(mock_list_begin),
    .native_list_count = P(mock_list_count),
    .native_list_next = P(mock_list_next),
    .native_menu_compositor_submit = P(mock_submit),
    .native_menu_find_row_by_id = P(mock_find),
    .native_mutex_acquire = P(mock_noop_ptr),
    .native_mutex_release = P(mock_noop_ptr),
    .native_rgba_float_conversion = P(mock_rgba_f32),
    .native_view_id = P(mock_view_id),
    .native_view_state = P(mock_view_state),
    .vgAppendPathData = P(mock_vg_append),
    .vgClear = P(mock_vg_clear),
    .vgClearPath = P(mock_vg_clear_path),
    .vgCreateImage = P(mock_vg_create_img),
    .vgCreatePaint = P(mock_vg_create_paint),
    .vgCreatePath = P(mock_noop_void),
    .vgDestroyImage = P(mock_vg_destroy_img),
    .vgDestroyPaint = P(mock_vg_destroy_paint),
    .vgDestroyPath = P(mock_vg_destroy_path),
    .vgDrawImage = P(mock_vg_draw_img),
    .vgDrawPath = P(mock_vg_draw_path),
    .vgGetError = P(mock_vg_err),
    .vgGetMatrix = P(mock_vg_get_mtx),
    .vgGetPaint = P(mock_vg_get_paint),
    .vgGetfv = P(mock_vg_getfv),
    .vgGeti = P(mock_vg_geti),
    .vgImageSubData = P(mock_vg_img_sub),
    .vgLoadMatrix = P(mock_vg_load_mtx),
    .vgSetPaint = P(mock_vg_set_paint),
    .vgSetParameterfv = P(mock_vg_set_pfv),
    .vgSetParameteri = P(mock_vg_set_pi),
    .vgSetfv = P(mock_vg_setfv),
    .vgSeti = P(mock_vg_seti),
};

static void test_memory_primitives(void)
{
    _Alignas(8) uint8_t a[96], b[96];
    fx_memset(a, 0x5A, sizeof(a));
    for (size_t i = 0; i < sizeof(a); ++i) assert(a[i] == 0x5Au);
    fx_ram_copy(b, a, sizeof(a));
    assert(fx_memcmp(a, b, sizeof(a)) == 0);
    assert(fx_ram_equal(a, b, sizeof(a)) == 1);
    b[73] ^= 1u;
    assert(fx_ram_equal(a, b, sizeof(a)) == 0);
    assert(fx_memcmp(a, b, sizeof(a)) != 0);

    /* Overlapping memmove forward & backward */
    for (uint8_t i = 0; i < 32u; ++i) a[i] = i;
    fx_memmove(a + 5, a, 20u);
    for (uint8_t i = 0; i < 20u; ++i) assert(a[5 + i] == i);
    fx_memmove(a, a + 5, 20u);
    for (uint8_t i = 0; i < 20u; ++i) assert(a[i] == i);

    fx_ram_zero(b + 3, 77u);
    for (size_t i = 3; i < 80u; ++i) assert(b[i] == 0u);
}

static void test_scene_and_glyphs(void)
{
    assert(fx_glyph('A', 3u) == 0x1Fu);
    assert(fx_glyph(' ', 0u) == 0x00u);
    assert(fx_glyph('A', 7u) == 0x00u);

    FxSceneCommand cmds[4];
    _Alignas(4) uint8_t img_buf[sizeof(FxSceneImage) + 4u * 4u * 4u];
    FxSceneImage hdr = { 4u, 4u, 16u, FX_SCENE_RGBA8, (uint32_t)sizeof(FxSceneImage), 0u };
    fx_memcpy(img_buf, &hdr, sizeof(hdr));
    fx_memset(img_buf + sizeof(hdr), 0xFF, 64u);

    cmds[0] = (FxSceneCommand){ FX_SCENE_CLEAR, 0u, 0u, 0u, 0u, 0x112233u };
    cmds[1] = (FxSceneCommand){ FX_SCENE_RECT, 10u, 20u, 40u, 30u, 0x00FF00u };
    cmds[2] = (FxSceneCommand){ FX_SCENE_GLYPH, 60u, 20u, 'Z', 2u, 0xFFFFFFu };
    cmds[3] = (FxSceneCommand){ FX_SCENE_IMAGE, 100u, 20u, 16u, 16u, 0u };

    FxScene s = { 1024u, 682u, 4u, 4u, cmds, img_buf, (uint32_t)sizeof(img_buf), (uint32_t)sizeof(img_buf) };
    assert(fx_scene_validate(&s) == FX_OK);

    /* Reject truncated image payload */
    s.data_bytes -= 4u;
    assert(fx_scene_validate(&s) == FX_BOUNDS);
    s.data_bytes = (uint32_t)sizeof(img_buf);

    /* Reject KEEP without leading RECT */
    cmds[0].x = FX_SCENE_KEEP;
    cmds[0].rgb = 0u;
    cmds[1].kind = FX_SCENE_GLYPH;
    assert(fx_scene_validate(&s) == FX_INTEGRITY);
}

static void test_native_display_lifecycle(void)
{
    g_cur_view = (uintptr_t)g_view;
    fx_memset(g_surface, 0, sizeof(g_surface));
    *(uintptr_t *)(void *)(g_surface + 0xB0u) = fx_native_display_profile.gui_extended_draw_body;
    uint32_t tuple[3] = { 1u, 1u, 4u };
    fx_memcpy(g_surface + 0x108u, tuple, sizeof(tuple));

    assert((fx_native_display_capabilities() & (FX_SCENE_CAP_GLOBAL | FX_SCENE_CAP_IMAGE | FX_SCENE_CAP_KEEP)) != 0u);
    assert(fx_native_display_global_ready() == 1u);

    FxSceneCommand cmds[4];
    _Alignas(4) uint8_t img_buf[sizeof(FxSceneImage) + 4u * 4u * 4u];
    FxSceneImage hdr = { 4u, 4u, 16u, FX_SCENE_RGBA8, (uint32_t)sizeof(FxSceneImage), 0u };
    fx_memcpy(img_buf, &hdr, sizeof(hdr));
    fx_memset(img_buf + sizeof(hdr), 0xAA, 64u);

    cmds[0] = (FxSceneCommand){ FX_SCENE_CLEAR, 0u, 0u, 0u, 0u, 0x000000u };
    cmds[1] = (FxSceneCommand){ FX_SCENE_RECT, 8u, 8u, 32u, 16u, 0x22CC88u };
    cmds[2] = (FxSceneCommand){ FX_SCENE_GLYPH, 48u, 8u, '8', 2u, 0x22CC88u };
    cmds[3] = (FxSceneCommand){ FX_SCENE_IMAGE, 100u, 8u, 16u, 16u, 0u };
    FxDemoScene scene = { 1024u, 682u, 4u, 4u, cmds, img_buf, (uint32_t)sizeof(img_buf), (uint32_t)sizeof(img_buf) };

    FxNativeDisplay disp;
    fx_memset(&disp, 0, sizeof(disp));
    _Atomic uint64_t gate = 1u;
    disp.exact_colors = 1u;
    disp.gate = &gate;

    assert(fx_native_display_attach_global(&disp, &scene) == FX_OK);
    assert(fx_native_display_is_current(&disp) == 1u);
    assert(fx_native_display_present(&disp, &scene) == FX_OK);
    assert(disp.frames == 1u && disp.callbacks == 1u && disp.error == 0u);
    assert(g_vg_draws >= 1u && g_vg_images == 1u && g_vg_clears == 1u && g_submits == 1u);
    assert(g_scissor_state == 1 && g_matrix_mode == 0x1400);

    atomic_store_explicit(&gate, 2u, memory_order_release);
    fx_native_display_detach(&disp);
    assert(disp.attached == 0u && disp.restores == 1u && g_inserted_obj == NULL && g_submits == 2u);
    assert(g_scissor_state == 1 && !g_gfx_lock_held && !g_rpc_lock_held);
    g_vg_draw_pending = 0u;
    g_vg_clear_pending = 0u;
}

#define ICON32_SELECT(d)        mock_icon32_select(d)
#define ICON32_VG_RPC_LOCK()    mock_rpc_lock()
#define ICON32_VG_RPC_UNLOCK()  mock_rpc_unlock()
#define ICON32_VG_FINISH()      mock_vg_finish()
#define ICON32_ACTIVE_BACKING() mock_icon32_active_backing()
#include "../modules/live-photo/src/ui/icon32_alpha.h"

static void test_icon32_ovg_rpc_lock_and_finish_contract(void)
{
    FxNativeDisplay disp;
    fx_memset(&disp, 0, sizeof(disp));
    disp.surface = g_surface;
    disp.width = 720u;
    disp.height = 480u;
    disp.viewport[0] = 0u; disp.viewport[1] = 0u;
    disp.viewport[2] = 720u; disp.viewport[3] = 480u;

    _Alignas(4) uint8_t img_buf[sizeof(FxSceneImage) + 60u * 60u * 4u];
    FxSceneImage hdr = { 60u, 60u, 240u, FX_SCENE_RGBA8, (uint32_t)sizeof(FxSceneImage), 0u };
    fx_memcpy(img_buf, &hdr, sizeof(hdr));
    fx_memset(img_buf + sizeof(hdr), 0x77, 60u * 60u * 4u);

    FxSceneCommand cmds[3];
    cmds[0] = (FxSceneCommand){ FX_SCENE_CLEAR, FX_SCENE_KEEP, 0u, 0u, 0u, 0u };
    cmds[1] = (FxSceneCommand){ FX_SCENE_RECT, 640u, 16u, 60u, 60u, 0u };
    cmds[2] = (FxSceneCommand){ FX_SCENE_IMAGE, 640u, 16u, 60u, 60u, 0u };
    FxDemoScene scene = { 720u, 480u, 3u, 3u, cmds, img_buf, (uint32_t)sizeof(img_buf), (uint32_t)sizeof(img_buf) };
    disp.scene = &scene;

    /* 1. Normal image paint: select -> vg_rpc_lock -> vgDrawImage -> vgFinish -> vgDestroyImage -> unlock */
    g_enforce_vg_finish_order = 1;
    g_icon32_child_obj = disp.object;
    g_rpc_locks = g_rpc_unlocks = g_vg_finishes = g_icon32_selects = 0u;
    g_vg_draw_pending = g_vg_clear_pending = 0u;
    g_icon32_active_mismatch_left = 0u;
    g_mock_vg_err_code = 0u;
    uintptr_t last_backing = 0u;
    assert(icon32_paint(&disp, &fx_native_display_profile, 0, &last_backing) == 1u);
    assert(last_backing == g_icon32_backing_val);
    assert(g_icon32_selects == 1u && g_rpc_locks == 1u && g_rpc_unlocks == 1u && g_vg_finishes == 1u);
    assert(!g_gfx_lock_held && !g_rpc_lock_held && g_vg_draw_pending == 0u);

    /* 2. Concurrent active-backing switch between select and vg_rpc_lock -> retries cleanly */
    g_rpc_locks = g_rpc_unlocks = g_vg_finishes = g_icon32_selects = 0u;
    g_icon32_active_mismatch_left = 1u;
    assert(icon32_paint(&disp, &fx_native_display_profile, 0, &last_backing) == 1u);
    assert(g_icon32_selects == 2u && g_rpc_locks == 2u && g_rpc_unlocks == 2u && g_vg_finishes == 1u);
    assert(!g_gfx_lock_held && !g_rpc_lock_held);

    /* 3. Persistent foreign active backing -> aborts without touching vg* or leaking locks */
    g_rpc_locks = g_rpc_unlocks = g_vg_finishes = g_icon32_selects = 0u;
    g_icon32_active_mismatch_left = 4u;
    assert(icon32_paint(&disp, &fx_native_display_profile, 0, &last_backing) == 0u);
    assert(g_icon32_selects == 2u && g_rpc_locks == 2u && g_rpc_unlocks == 2u && g_vg_finishes == 0u);
    assert(!g_gfx_lock_held && !g_rpc_lock_held);

    /* 4. Erase (vgClear) path: must flush 2D GPU via vgFinish before vg_rpc_unlock */
    g_icon32_child_obj = NULL;
    g_rpc_locks = g_rpc_unlocks = g_vg_finishes = g_icon32_selects = 0u;
    g_icon32_active_mismatch_left = 0u;
    assert(icon32_paint(&disp, &fx_native_display_profile, 1, &last_backing) == 1u);
    assert(last_backing == 0u && g_rpc_locks == 1u && g_rpc_unlocks == 1u && g_vg_finishes == 1u);
    assert(!g_gfx_lock_held && !g_rpc_lock_held && g_vg_clear_pending == 0u);

    /* 5. Error path: vgGetError != 0 still balances vg_rpc_lock and graphics_mutex */
    g_icon32_child_obj = disp.object;
    g_rpc_locks = g_rpc_unlocks = g_vg_finishes = 0u;
    g_mock_vg_err_code = 0x1005u;
    assert(icon32_paint(&disp, &fx_native_display_profile, 0, &last_backing) == 0u);
    assert(disp.error == 0x1005u && g_rpc_locks == 1u && g_rpc_unlocks == 1u);
    assert(!g_gfx_lock_held && !g_rpc_lock_held);
    g_mock_vg_err_code = 0u;
    g_icon32_child_obj = NULL;
    g_enforce_vg_finish_order = 0;
}

int main(void)
{
    test_memory_primitives();
    test_scene_and_glyphs();
    test_native_display_lifecycle();
    test_icon32_ovg_rpc_lock_and_finish_contract();
    puts("[PASS] clean-room core/display memory + scene + glyph + OpenVG lifecycle + icon32 RPC/vgFinish contract");
    return 0;
}
