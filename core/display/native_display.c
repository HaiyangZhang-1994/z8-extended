/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Clean-room Nikon Z8 C3.11 native GUI & OpenVG 1.1 overlay driver.
 * Compiled strictly freestanding with -mgeneral-regs-only and zero .data/.bss.
 */
#include "z8_display_vg.h"
#include "z8_display_mem.h"

/* Nikon Z8 GUI object IDs and structure offsets (C 3.11). */
#define Z8_GUI_OBJ_ID_SHOOT      0x7FE0u
#define Z8_GUI_OBJ_SIZE          0xC0u
#define Z8_GUI_OFF_RECT          0x10u
#define Z8_GUI_OFF_VISIBLE       0x28u
#define Z8_GUI_OFF_DIRTY         0x3Cu
#define Z8_GUI_OFF_PARENT        0x40u
#define Z8_GUI_OFF_DRAW_CB       0x48u
#define Z8_GUI_OFF_EXT_CB        0xB0u
#define Z8_GUI_OFF_CHILDREN      0xC8u
#define Z8_GUI_OFF_COMPOUND_LIST 0xD8u
#define Z8_GUI_OFF_TARGET_TUPLE  0x108u
#define Z8_GUI_SURFACE_MIN_SIZE  0x118u
#define Z8_GUI_VIEW_MIN_SIZE     0x110u
#define Z8_GUI_PAGE_SIZE         96u

/* OpenVG 1.1 standard enum constants used by EXPEED 7's OpenVG library. */
#define Z8_VG_MATRIX_MODE        0x1100u
#define Z8_VG_IMAGE_QUALITY      0x1102u
#define Z8_VG_BLEND_MODE         0x1104u
#define Z8_VG_IMAGE_MODE         0x1105u
#define Z8_VG_CLEAR_COLOR        0x1121u
#define Z8_VG_MASKING            0x1130u
#define Z8_VG_SCISSORING         0x1131u
#define Z8_VG_COLOR_TRANSFORM    0x1170u
#define Z8_VG_MATRIX_PATH        0x1400
#define Z8_VG_MATRIX_IMAGE       0x1401
#define Z8_VG_PAINT_TYPE         0x1A00u
#define Z8_VG_PAINT_COLOR        0x1A01u
#define Z8_VG_PAINT_TYPE_COLOR   0x1B00
#define Z8_VG_DRAW_IMAGE_NORMAL  0x1F00u
#define Z8_VG_BLEND_SRC_OVER     0x2001u
#define Z8_VG_FILL_PATH          2u
#define Z8_VG_PATH_CAP_ALL       0xFFFu
#define Z8_VG_FMT_SABGR_8888     193u
#define Z8_VG_F32_ONE            0x3F800000u

#define Z8_CALL(field, fn_t) ((fn_t)(uintptr_t)fx_native_display_profile.field)

#ifndef Z8_VG_RPC_LOCK
#if defined(__aarch64__) && defined(__STDC_HOSTED__) && (__STDC_HOSTED__ == 0) && !defined(V71R7_HOST_TEST)
/* Serialize direct OpenVG calls with Nikon's "GRAPHIC" worker thread (0xA02E8C658)
 * and drain the 2D GPU FIFO via lock-free vgFinish (0x40251268). */
#define Z8_VG_RPC_LOCK()   ((void (*)(void))(uintptr_t)UINT64_C(0x402e5550))()
#define Z8_VG_RPC_UNLOCK() ((void (*)(void))(uintptr_t)UINT64_C(0x402e5564))()
#define Z8_VG_FINISH()     ((void (*)(void))(uintptr_t)UINT64_C(0x40251268))()
#else
#define Z8_VG_RPC_LOCK()   ((void)0)
#define Z8_VG_RPC_UNLOCK() ((void)0)
#define Z8_VG_FINISH()     ((void)0)
#endif
#endif

extern FxResult pb_output_initialize_global(void *surface);
extern uint32_t pb_output_valid(const void *surface);

typedef struct {
    uint32_t kind;
    uint32_t reserved;
    uint64_t rgba;
} z8_solid_brush_t;

static void gui_mutex_lock(void)
{
    Z8_CALL(native_mutex_acquire, void (*)(void *))((void *)fx_native_display_profile.gui_mutex);
}

static void gui_mutex_unlock(void)
{
    Z8_CALL(native_mutex_release, void (*)(void *))((void *)fx_native_display_profile.gui_mutex);
}

static int addr_in_dram(const void *ptr, uint32_t span)
{
    if (!ptr) {
        return 0;
    }
    uintptr_t a = (uintptr_t)ptr;
    uintptr_t lo = fx_native_display_profile.ram_begin;
    uintptr_t hi = fx_native_display_profile.ram_end;
    if ((a & 7u) != 0u || a < lo || hi < lo) {
        return 0;
    }
    uintptr_t total = hi - lo;
    return span <= total && a <= hi - span;
}

static uint32_t u32_to_ieee754(uint32_t v)
{
    if (v == 0u) {
        return 0u;
    }
    uint32_t msb = 31u - (uint32_t)__builtin_clz(v);
    uint32_t frac = (msb <= 23u) ? ((v << (23u - msb)) & 0x7FFFFFu)
                                 : ((v >> (msb - 23u)) & 0x7FFFFFu);
    return ((127u + msb) << 23) | frac;
}

static uint32_t ratio_to_ieee754(uint32_t num, uint32_t den)
{
    int32_t exp = (int32_t)__builtin_clz(den) - (int32_t)__builtin_clz(num);
    int less = (exp >= 0) ? ((uint64_t)num < ((uint64_t)den << exp))
                          : (((uint64_t)num << -exp) < (uint64_t)den);
    if (less) {
        --exp;
    }
    uint64_t scaled = (uint64_t)num << (23 - exp);
    uint64_t quot = scaled / den;
    uint64_t rem = scaled % den;
    uint64_t twice = rem * 2u;
    if (twice > den || (twice == den && (quot & 1u) != 0u)) {
        ++quot;
    }
    if (quot == (UINT64_C(1) << 24)) {
        quot >>= 1;
        ++exp;
    }
    return ((uint32_t)(exp + 127) << 23) | ((uint32_t)quot & 0x7FFFFFu);
}

static uint32_t quantize_legacy_rgb(uint32_t rgb)
{
    switch (rgb) {
    case 0xFF6868u:
    case 0xF0F0F0u:
    case 0xB8B8B8u:
    case 0xD5FFE6u:
    case 0xC1FFE5u:
    case 0x54AF88u:
    case 0x3E8665u:
        return rgb;
    default: {
        uint32_t g = ((rgb >> 8) & 0xFFu);
        g = (g + 7u) & ~15u;
        if (g > 240u) {
            g = 240u;
        }
        return ((g / 14u) << 16) | (g << 8) | (g / 3u);
    }
    }
}

FxNativeView fx_native_current_view(void)
{
    FxNativeView invalid = { 0u, UINT32_MAX, UINT32_MAX };
    if (!fx_native_display_profile.current_view_pointer) {
        return invalid;
    }
    void *view = *(void *volatile *)(uintptr_t)fx_native_display_profile.current_view_pointer;
    if (!addr_in_dram(view, Z8_GUI_VIEW_MIN_SIZE)) {
        return invalid;
    }
    uint32_t vid = Z8_CALL(native_view_id, uint32_t (*)(void *))(view);
    uint32_t vst = Z8_CALL(native_view_state, uint32_t (*)(void *))(view);
    return (FxNativeView){ (uintptr_t)view, vid, vst };
}

uint32_t fx_native_display_capabilities(void)
{
    uint32_t caps = FX_SCENE_CAP_PAGE;
    if (fx_native_display_profile.vgCreateImage &&
        fx_native_display_profile.vgDestroyImage &&
        fx_native_display_profile.vgImageSubData &&
        fx_native_display_profile.vgDrawImage &&
        fx_native_display_profile.vgLoadMatrix &&
        fx_native_display_profile.vgGetMatrix) {
        caps |= FX_SCENE_CAP_IMAGE;
    }
    if (fx_native_display_profile.current_view_pointer &&
        fx_native_display_profile.native_global_surface &&
        fx_native_display_profile.native_graphics_backing_rectangle &&
        fx_native_display_profile.native_global_target &&
        fx_native_display_profile.gui_surface_initialize &&
        fx_native_display_profile.native_graphics_current_device &&
        fx_native_display_profile.native_graphics_target_enabled &&
        fx_native_display_profile.native_graphics_target_enable) {
        caps |= FX_SCENE_CAP_GLOBAL | FX_SCENE_CAP_KEEP;
    }
    return caps;
}

uint32_t fx_native_display_global_ready(void)
{
    FxNativeView v = fx_native_current_view();
    return v.address != 0u && v.id == fx_native_display_profile.shooting_view_id && v.state == 1u;
}

static uint32_t global_target_owned(const FxNativeDisplay *disp)
{
    FxNativeView v = fx_native_current_view();
    const uint32_t *tuple = (const uint32_t *)((const uint8_t *)disp->surface + Z8_GUI_OFF_TARGET_TUPLE);
    if (v.address != disp->application || v.id != fx_native_display_profile.shooting_view_id) {
        return 0u;
    }
    if (fx_memcmp(tuple, disp->target, sizeof(disp->target)) != 0) {
        return 0u;
    }
    uint32_t cur_dev = Z8_CALL(native_graphics_current_device, uint32_t (*)(void))();
    uint32_t glob_tgt = Z8_CALL(native_global_target, uint32_t (*)(uint32_t))(
        (uint32_t)fx_native_display_profile.global_surface_index);
    return tuple[0] == cur_dev && tuple[2] == glob_tgt;
}

static uint32_t check_current_unlocked(const FxNativeDisplay *disp)
{
    if (!disp || !atomic_load_explicit(&disp->attached, memory_order_acquire)) {
        return 0u;
    }
    if (disp->global_overlay) {
        FxNativeView v = fx_native_current_view();
        if (!global_target_owned(disp) || v.state != 1u) {
            return 0u;
        }
        const uint32_t *tuple = (const uint32_t *)((const uint8_t *)disp->surface + Z8_GUI_OFF_TARGET_TUPLE);
        uint16_t live_vp[4];
        uint32_t ok = Z8_CALL(native_graphics_backing_rectangle,
                              uint32_t (*)(uint32_t, uint32_t, uint32_t, void *))(
            tuple[0], tuple[1], tuple[2], live_vp);
        return (ok & 1u) != 0u && fx_memcmp(live_vp, disp->viewport, sizeof(live_vp)) == 0;
    }
    void *cur_page = Z8_CALL(native_current_page, void *(*)(void))();
    return cur_page == disp->page &&
           *(void **)((uint8_t *)disp->page + 32u) == disp->surface;
}

uint32_t fx_native_display_is_current_locked(const FxNativeDisplay *disp)
{
    return check_current_unlocked(disp);
}

uint32_t fx_native_display_is_current(const FxNativeDisplay *disp)
{
    gui_mutex_lock();
    uint32_t ok = check_current_unlocked(disp);
    gui_mutex_unlock();
    return ok;
}

static void submit_rect_batch(FxNativeDisplay *disp, uint32_t vg_path, uint32_t count)
{
    if (count == 0u) {
        return;
    }
    Z8_CALL(vgAppendPathData, void (*)(uint32_t, int32_t, const uint8_t *, const void *))(
        vg_path, (int32_t)(count * 5u), disp->segments, disp->coordinates);
    Z8_CALL(vgDrawPath, void (*)(uint32_t, uint32_t))(vg_path, Z8_VG_FILL_PATH);
    Z8_CALL(vgClearPath, void (*)(uint32_t, uint32_t))(vg_path, Z8_VG_PATH_CAP_ALL);
    disp->rectangles += count;
}

static void push_rect_quad(FxNativeDisplay *disp, uint32_t vg_path, uint32_t *queued,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t vw = (uint32_t)(disp->viewport[2] - disp->viewport[0]);
    uint32_t vh = (uint32_t)(disp->viewport[3] - disp->viewport[1]);
    uint32_t x0 = (uint32_t)disp->viewport[0] + x * vw / disp->scene->width;
    uint32_t x1 = (uint32_t)disp->viewport[0] + (x + w) * vw / disp->scene->width;
    uint32_t y_top = disp->height - (uint32_t)disp->viewport[1] - y * vh / disp->scene->height;
    uint32_t y_bot = disp->height - (uint32_t)disp->viewport[1] - (y + h) * vh / disp->scene->height;
    if (x0 == x1 || y_top == y_bot) {
        return;
    }

    uint32_t fx0 = u32_to_ieee754(x0);
    uint32_t fx1 = u32_to_ieee754(x1);
    uint32_t fy0 = u32_to_ieee754(y_bot);
    uint32_t fy1 = u32_to_ieee754(y_top);
    const uint32_t quad[8] = { fx0, fy0, fx1, fy0, fx1, fy1, fx0, fy1 };
    const uint8_t segs[5] = { 2u, 4u, 4u, 4u, 0u }; /* MOVE_TO_ABS, 3x LINE_TO_ABS, CLOSE_PATH */

    uint32_t idx = *queued;
    fx_memcpy(disp->coordinates + idx * 8u, quad, sizeof(quad));
    fx_memcpy(disp->segments + idx * 5u, segs, sizeof(segs));
    ++idx;
    if (idx == 128u) {
        submit_rect_batch(disp, vg_path, idx);
        idx = 0u;
    }
    *queued = idx;
}

static uint32_t draw_color_span(FxNativeDisplay *disp, uint32_t target_rgb,
                                uint32_t first, uint32_t last)
{
    uint32_t saved_paint = Z8_CALL(vgGetPaint, uint32_t (*)(uint32_t))(Z8_VG_FILL_PATH);
    uint32_t vg_path = fx_native_vg_create_path(fx_native_display_profile.vgCreatePath);
    uint32_t vg_paint = Z8_CALL(vgCreatePaint, uint32_t (*)(void))();
    if (!vg_path || !vg_paint) {
        if (vg_path) {
            Z8_CALL(vgDestroyPath, void (*)(uint32_t))(vg_path);
        }
        if (vg_paint) {
            Z8_CALL(vgDestroyPaint, void (*)(uint32_t))(vg_paint);
        }
        return 1u;
    }

    uint32_t rgba_f32[4];
    Z8_CALL(native_rgba_float_conversion, void (*)(uint32_t, void *))(
        (target_rgb << 8) | 0xFFu, rgba_f32);
    Z8_CALL(vgSetParameteri, void (*)(uint32_t, uint32_t, int32_t))(
        vg_paint, Z8_VG_PAINT_TYPE, Z8_VG_PAINT_TYPE_COLOR);
    Z8_CALL(vgSetParameterfv, void (*)(uint32_t, uint32_t, int32_t, const void *))(
        vg_paint, Z8_VG_PAINT_COLOR, 4, rgba_f32);
    Z8_CALL(vgSetPaint, void (*)(uint32_t, uint32_t))(vg_paint, Z8_VG_FILL_PATH);

    uint32_t queued = 0u;
    for (uint32_t i = first; i < last; ++i) {
        const FxSceneCommand *cmd = &disp->scene->commands[i];
        uint32_t effective = disp->exact_colors ? cmd->rgb : quantize_legacy_rgb(cmd->rgb);
        if (effective != target_rgb) {
            continue;
        }
        if (cmd->kind == FX_SCENE_RECT) {
            push_rect_quad(disp, vg_path, &queued, cmd->x, cmd->y, cmd->glyph, cmd->scale);
            continue;
        }
        for (uint32_t row = 0u; row < 7u; ++row) {
            uint32_t mask = fx_glyph((char)cmd->glyph, row);
            uint32_t col = 0u;
            while (col < 5u) {
                if ((mask & (1u << (4u - col))) == 0u) {
                    ++col;
                    continue;
                }
                uint32_t run_start = col++;
                while (col < 5u && (mask & (1u << (4u - col))) != 0u) {
                    ++col;
                }
                push_rect_quad(disp, vg_path, &queued,
                               cmd->x + run_start * cmd->scale,
                               cmd->y + row * cmd->scale,
                               (col - run_start) * cmd->scale,
                               cmd->scale);
            }
        }
    }

    submit_rect_batch(disp, vg_path, queued);
    Z8_CALL(vgSetPaint, void (*)(uint32_t, uint32_t))(saved_paint, Z8_VG_FILL_PATH);
    Z8_CALL(vgDestroyPath, void (*)(uint32_t))(vg_path);
    Z8_CALL(vgDestroyPaint, void (*)(uint32_t))(vg_paint);
    return Z8_CALL(vgGetError, uint32_t (*)(void))();
}

static void fill_native_rect(FxNativeDisplay *disp, uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h, uint32_t rgb)
{
    uint32_t x0 = x * disp->width / disp->scene->width;
    uint32_t y0 = y * disp->height / disp->scene->height;
    uint32_t x1 = (x + w) * disp->width / disp->scene->width;
    uint32_t y1 = (y + h) * disp->height / disp->scene->height;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    const uint16_t bounds[4] = { (uint16_t)x0, (uint16_t)y0, (uint16_t)x1, (uint16_t)y1 };
    const uint32_t packed_dim = disp->width | (disp->height << 16);
    const z8_solid_brush_t brush = { 2u, 0u, ((uint64_t)rgb << 8) | 0xFFu };
    Z8_CALL(native_constant_paint_rectangle,
            void (*)(const uint16_t *, const uint32_t *, const void *, void *))(
        bounds, &packed_dim, &brush, 0);
    ++disp->rectangles;
}

static uint32_t draw_rgba_image(FxNativeDisplay *disp, const FxSceneCommand *cmd)
{
    FxSceneImage img;
    fx_memcpy(&img, disp->scene->data + cmd->rgb, sizeof(img));

    uint32_t vw = (uint32_t)(disp->viewport[2] - disp->viewport[0]);
    uint32_t vh = (uint32_t)(disp->viewport[3] - disp->viewport[1]);
    uint32_t x0 = (uint32_t)disp->viewport[0] + cmd->x * vw / disp->scene->width;
    uint32_t x1 = (uint32_t)disp->viewport[0] + (cmd->x + cmd->glyph) * vw / disp->scene->width;
    uint32_t y_top = disp->height - (uint32_t)disp->viewport[1] - cmd->y * vh / disp->scene->height;
    uint32_t y_bot = disp->height - (uint32_t)disp->viewport[1] - (cmd->y + cmd->scale) * vh / disp->scene->height;
    if (x0 == x1 || y_top == y_bot) {
        return 0u;
    }

    uint32_t handle = Z8_CALL(vgCreateImage, uint32_t (*)(uint32_t, int32_t, int32_t, uint32_t))(
        Z8_VG_FMT_SABGR_8888, (int32_t)img.width, (int32_t)img.height, 1u);
    if (!handle) {
        uint32_t err = Z8_CALL(vgGetError, uint32_t (*)(void))();
        return err ? err : 0x1002u;
    }

    const uint8_t *bottom_row = disp->scene->data + img.pixels + (img.height - 1u) * img.stride;
    Z8_CALL(vgImageSubData,
            void (*)(uint32_t, const void *, int32_t, uint32_t, int32_t, int32_t, int32_t, int32_t))(
        handle, bottom_row, -(int32_t)img.stride,
        Z8_VG_FMT_SABGR_8888, 0, 0, (int32_t)img.width, (int32_t)img.height);

    uint32_t err = Z8_CALL(vgGetError, uint32_t (*)(void))();
    if (!err) {
        uint32_t saved_mtx[9];
        uint32_t xform[9] = {
            ratio_to_ieee754(x1 - x0, img.width), 0u, 0u,
            0u, ratio_to_ieee754(y_top - y_bot, img.height), 0u,
            u32_to_ieee754(x0), u32_to_ieee754(y_bot), Z8_VG_F32_ONE
        };
        Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(Z8_VG_MATRIX_MODE, Z8_VG_MATRIX_IMAGE);
        Z8_CALL(vgGetMatrix, void (*)(void *))(saved_mtx);
        Z8_CALL(vgLoadMatrix, void (*)(const void *))(xform);
        Z8_CALL(vgDrawImage, void (*)(uint32_t))(handle);
        Z8_VG_FINISH();
        err = Z8_CALL(vgGetError, uint32_t (*)(void))();
        Z8_CALL(vgLoadMatrix, void (*)(const void *))(saved_mtx);
        Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(Z8_VG_MATRIX_MODE, Z8_VG_MATRIX_PATH);
    }

    Z8_CALL(vgDestroyImage, void (*)(uint32_t))(handle);
    uint32_t destroy_err = Z8_CALL(vgGetError, uint32_t (*)(void))();
    return err ? err : destroy_err;
}

static uint32_t render_scene_body(void *obj, void *progress)
{
    (void)progress;
    FxNativeDisplay *disp = (FxNativeDisplay *)obj;
    if (!disp->scene->count) {
        return 1u;
    }

    Z8_CALL(gui_bind_target, void (*)(void *))(disp->object);

    uint32_t preserve = disp->exact_colors && disp->scene->commands[0].x == FX_SCENE_KEEP;
    if (!preserve) {
        fill_native_rect(disp, 0u, 0u, disp->scene->width, disp->scene->height,
                         disp->scene->commands[0].rgb);
    } else if (disp->scene->count > 1u) {
        fill_native_rect(disp, disp->scene->commands[1].x, disp->scene->commands[1].y,
                         1u, 1u, disp->scene->commands[1].rgb);
    }

    uint32_t palette_set[20];
    uint32_t palette_len = 0u;
    if (!disp->exact_colors) {
        for (uint32_t i = 1u; i < disp->scene->count; ++i) {
            uint32_t q = quantize_legacy_rgb(disp->scene->commands[i].rgb);
            uint32_t k = 0u;
            while (k < palette_len && palette_set[k] != q) {
                ++k;
            }
            if (k == palette_len) {
                if (palette_len >= 20u) {
                    disp->error = 2u;
                    return 0u;
                }
                palette_set[palette_len++] = q;
            }
        }
    }

    Z8_CALL(native_graphics_acquire, void (*)(void))();
    Z8_VG_RPC_LOCK();
    (void)Z8_CALL(vgGetError, uint32_t (*)(void))();

    const uint32_t keys[5] = {
        Z8_VG_IMAGE_QUALITY, Z8_VG_BLEND_MODE, Z8_VG_IMAGE_MODE,
        Z8_VG_MASKING, Z8_VG_COLOR_TRANSFORM
    };
    const uint32_t defaults[5] = {
        1u, Z8_VG_BLEND_SRC_OVER, Z8_VG_DRAW_IMAGE_NORMAL, 0u, 0u
    };

    uint32_t saved_scissor = Z8_CALL(vgGeti, uint32_t (*)(uint32_t))(Z8_VG_SCISSORING);
    uint32_t saved_mmode = Z8_CALL(vgGeti, uint32_t (*)(uint32_t))(Z8_VG_MATRIX_MODE);
    uint32_t saved_vals[5];
    for (uint32_t i = 0u; i < 5u; ++i) {
        saved_vals[i] = Z8_CALL(vgGeti, uint32_t (*)(uint32_t))(keys[i]);
    }

    uint32_t saved_clear[4];
    uint32_t bg_rgba[4];
    Z8_CALL(vgGetfv, void (*)(uint32_t, int32_t, void *))(Z8_VG_CLEAR_COLOR, 4, saved_clear);
    Z8_CALL(native_rgba_float_conversion, void (*)(uint32_t, void *))(
        (disp->scene->commands[0].rgb << 8) | 0xFFu, bg_rgba);

    Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(Z8_VG_SCISSORING, 0);
    Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(Z8_VG_MATRIX_MODE, Z8_VG_MATRIX_PATH);

    uint32_t saved_path_mtx[9];
    const uint32_t ident_mtx[9] = {
        Z8_VG_F32_ONE, 0u, 0u,
        0u, Z8_VG_F32_ONE, 0u,
        0u, 0u, Z8_VG_F32_ONE
    };
    Z8_CALL(vgGetMatrix, void (*)(void *))(saved_path_mtx);
    Z8_CALL(vgLoadMatrix, void (*)(const void *))(ident_mtx);
    for (uint32_t i = 0u; i < 5u; ++i) {
        Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(keys[i], (int32_t)defaults[i]);
    }
    Z8_CALL(vgSetfv, void (*)(uint32_t, int32_t, const void *))(Z8_VG_CLEAR_COLOR, 4, bg_rgba);

    if (!preserve) {
        Z8_CALL(vgClear, void (*)(int32_t, int32_t, int32_t, int32_t))(
            0, 0, (int32_t)disp->width, (int32_t)disp->height);
    }

    if (disp->exact_colors) {
        for (uint32_t pos = 1u; pos < disp->scene->count && !disp->error;) {
            if (disp->scene->commands[pos].kind == FX_SCENE_IMAGE) {
                disp->error = draw_rgba_image(disp, &disp->scene->commands[pos++]);
                continue;
            }
            uint32_t rgb = disp->scene->commands[pos].rgb;
            uint32_t stop = pos + 1u;
            while (stop < disp->scene->count &&
                   disp->scene->commands[stop].kind != FX_SCENE_IMAGE &&
                   disp->scene->commands[stop].rgb == rgb) {
                ++stop;
            }
            disp->error = draw_color_span(disp, rgb, pos, stop);
            pos = stop;
        }
    } else {
        for (uint32_t i = 0u; i < palette_len && !disp->error; ++i) {
            disp->error = draw_color_span(disp, palette_set[i], 1u, disp->scene->count);
        }
    }

    Z8_VG_FINISH();
    Z8_CALL(vgSetfv, void (*)(uint32_t, int32_t, const void *))(Z8_VG_CLEAR_COLOR, 4, saved_clear);
    Z8_CALL(vgLoadMatrix, void (*)(const void *))(saved_path_mtx);
    for (uint32_t i = 0u; i < 5u; ++i) {
        Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(keys[i], (int32_t)saved_vals[i]);
    }
    Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(Z8_VG_MATRIX_MODE, (int32_t)saved_mmode);
    Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(Z8_VG_SCISSORING, (int32_t)saved_scissor);
    Z8_VG_RPC_UNLOCK();
    Z8_CALL(native_graphics_release, void (*)(void))();

    if (disp->error) {
        return 0u;
    }
    ++disp->callbacks;
    return 1u;
}

static uint32_t overlay_draw_trampoline(void *obj, void *progress)
{
    FxNativeDisplay *disp = (FxNativeDisplay *)obj;
    if (!disp->gate) {
        return render_scene_body(obj, progress);
    }
    uint64_t epoch = atomic_load_explicit(disp->gate, memory_order_acquire);
    if ((epoch & 1u) == 0u) {
        return 1u;
    }
    atomic_fetch_add_explicit(&disp->readers, 1u, memory_order_acquire);
    uint32_t ok = 1u;
    if (atomic_load_explicit(disp->gate, memory_order_acquire) == epoch &&
        check_current_unlocked(disp)) {
        ok = render_scene_body(obj, progress);
    }
    atomic_fetch_sub_explicit(&disp->readers, 1u, memory_order_release);
    return ok;
}

static FxResult validate_legacy_scene(const FxDemoScene *scene)
{
    if (!scene || !scene->commands || scene->width != 1280u || scene->height != 800u ||
        scene->capacity != FX_DEMO_DRAW_CAPACITY || scene->count == 0u ||
        scene->count > scene->capacity) {
        return FX_BOUNDS;
    }
    uint32_t colors[20];
    uint32_t ncolors = 0u;
    for (uint32_t i = 0u; i < scene->count; ++i) {
        const FxDemoDraw *cmd = &scene->commands[i];
        if (cmd->rgb > 0xFFFFFFu) {
            return FX_BOUNDS;
        }
        if (cmd->kind == FX_DEMO_CLEAR) {
            if (i != 0u || cmd->x != 0u || cmd->y != 0u || cmd->glyph != 0u || cmd->scale != 0u) {
                return FX_INTEGRITY;
            }
        } else {
            if (cmd->kind != FX_DEMO_GLYPH || cmd->glyph < 32u || cmd->glyph > 126u ||
                cmd->scale < 1u || cmd->scale > 4u ||
                cmd->x + 5u * cmd->scale > scene->width ||
                cmd->y + 7u * cmd->scale > scene->height) {
                return FX_BOUNDS;
            }
            uint32_t q = quantize_legacy_rgb(cmd->rgb);
            uint32_t j = 0u;
            while (j < ncolors && colors[j] != q) {
                ++j;
            }
            if (j == ncolors) {
                if (ncolors == 20u) {
                    return FX_BOUNDS;
                }
                colors[ncolors++] = q;
            }
        }
    }
    return scene->commands[0].kind == FX_DEMO_CLEAR ? FX_OK : FX_INTEGRITY;
}

static int resolve_child_list(void *obj, uint32_t *out_offset, uint32_t *out_indirect)
{
    uintptr_t draw_cb = *(uintptr_t *)((uint8_t *)obj + Z8_GUI_OFF_DRAW_CB);
    uintptr_t ext_cb = *(uintptr_t *)((uint8_t *)obj + Z8_GUI_OFF_EXT_CB);
    if (draw_cb == fx_native_display_profile.gui_draw_body || (!draw_cb && !ext_cb)) {
        *out_offset = Z8_GUI_OFF_CHILDREN;
        *out_indirect = 0u;
        return 1;
    }
    if (draw_cb == fx_native_display_profile.compound_draw ||
        draw_cb == fx_native_display_profile.second_compound_draw) {
        *out_offset = Z8_GUI_OFF_COMPOUND_LIST;
        *out_indirect = 1u;
        return 1;
    }
    if (draw_cb == fx_native_display_profile.row_draw) {
        *out_offset = (uint32_t)fx_native_display_profile.row_children_offset;
        *out_indirect = 0u;
        return 1;
    }
    return 0;
}

static void mark_tree_dirty(void *obj, uint32_t depth, uint32_t *budget)
{
    if (*budget == 0u || depth > 8u || !addr_in_dram(obj, Z8_GUI_OBJ_SIZE)) {
        return;
    }
    --(*budget);
    ((uint8_t *)obj)[Z8_GUI_OFF_DIRTY] = 1u;

    uint32_t list_off = 0u;
    uint32_t indirect = 0u;
    if (!resolve_child_list(obj, &list_off, &indirect) || !addr_in_dram(obj, list_off + 32u)) {
        return;
    }

    void *list = (uint8_t *)obj + list_off;
    uint32_t count = Z8_CALL(native_list_count, uint32_t (*)(void *))(list);
    if (count > 256u) {
        return;
    }
    void *iter = Z8_CALL(native_list_begin, void *(*)(void *))(list);
    for (uint32_t i = 0u; i < count && *budget > 0u; ++i) {
        void *child = Z8_CALL(native_list_next, void *(*)(void *, void **))(list, &iter);
        if (indirect) {
            if (!addr_in_dram(child, 8u)) {
                return;
            }
            child = *(void **)child;
        }
        mark_tree_dirty(child, depth + 1u, budget);
    }
}

static FxResult repaint_page_stack(void *page)
{
    void *stack[8];
    uint32_t depth = 0u;
    uint32_t budget = 1024u;

    while (page && depth < 8u && addr_in_dram(page, Z8_GUI_PAGE_SIZE)) {
        for (uint32_t i = 0u; i < depth; ++i) {
            if (stack[i] == page) {
                return FX_INTEGRITY;
            }
        }
        stack[depth++] = page;
        page = *(void **)((uint8_t *)page + 8u);
    }
    if (page != 0) {
        return FX_INTEGRITY;
    }

    while (depth > 0u) {
        void *cur = stack[--depth];
        for (uint32_t slot = 24u; slot <= 32u; slot += 8u) {
            void *surf = *(void **)((uint8_t *)cur + slot);
            if (!addr_in_dram(surf, Z8_GUI_SURFACE_MIN_SIZE)) {
                continue;
            }
            mark_tree_dirty(surf, 0u, &budget);
            uintptr_t cb = *(uintptr_t *)((uint8_t *)surf + Z8_GUI_OFF_DRAW_CB);
            uintptr_t ext = *(uintptr_t *)((uint8_t *)surf + Z8_GUI_OFF_EXT_CB);
            if (!cb && !ext) {
                Z8_CALL(gui_bind_target, void (*)(void *))(surf);
                (void)Z8_CALL(gui_draw_body, uint32_t (*)(void *, void *))(surf, 0);
            } else {
                (void)Z8_CALL(native_object_dispatch, uint32_t (*)(void *, void *, void *))(surf, 0, 0);
            }
        }
    }
    return budget ? FX_OK : FX_BUDGET;
}

static void snapshot_gui_tree(FxNativeDisplay *disp, void *obj, uint32_t depth)
{
    if (disp->original_object_count >= 32u || depth > 3u || !addr_in_dram(obj, Z8_GUI_OBJ_SIZE)) {
        return;
    }
    for (uint32_t i = 0u; i < disp->original_object_count; ++i) {
        if (disp->original_objects[i][0] == (uintptr_t)obj) {
            return;
        }
    }
    uint64_t *rec = disp->original_objects[disp->original_object_count++];
    rec[0] = (uintptr_t)obj;
    rec[1] = *(uint64_t *)obj;
    rec[2] = *(uintptr_t *)((uint8_t *)obj + Z8_GUI_OFF_DRAW_CB);
    rec[3] = *(uintptr_t *)((uint8_t *)obj + Z8_GUI_OFF_EXT_CB);

    uint32_t list_off = 0u;
    uint32_t indirect = 0u;
    if (rec[2] == fx_native_display_profile.gui_draw_body) {
        list_off = Z8_GUI_OFF_CHILDREN;
    } else if (rec[2] == fx_native_display_profile.compound_draw ||
               rec[2] == fx_native_display_profile.second_compound_draw) {
        list_off = Z8_GUI_OFF_COMPOUND_LIST;
        indirect = 1u;
    } else if (rec[2] == fx_native_display_profile.row_draw) {
        list_off = (uint32_t)fx_native_display_profile.row_children_offset;
    } else {
        return;
    }

    void *list = (uint8_t *)obj + list_off;
    uint32_t count = Z8_CALL(native_list_count, uint32_t (*)(void *))(list);
    if (count > 256u) {
        return;
    }
    void *iter = Z8_CALL(native_list_begin, void *(*)(void *))(list);
    for (uint32_t i = 0u; i < count && disp->original_object_count < 32u; ++i) {
        void *child = Z8_CALL(native_list_next, void *(*)(void *, void **))(list, &iter);
        if (indirect) {
            if (!addr_in_dram(child, 8u)) {
                return;
            }
            child = *(void **)child;
        }
        snapshot_gui_tree(disp, child, depth + 1u);
    }
}

FxResult fx_native_display_attach(FxNativeDisplay *disp, void *page, const FxDemoScene *scene)
{
    if (!disp || disp->attached || (page && !addr_in_dram(page, Z8_GUI_PAGE_SIZE)) || !scene) {
        return FX_STATE;
    }
    if (!page && (fx_native_display_capabilities() & FX_SCENE_CAP_GLOBAL) == 0u) {
        return FX_CAPABILITY;
    }

    gui_mutex_lock();

    void *cur_page = Z8_CALL(native_current_page, void *(*)(void))();
    void *surface = 0;
    disp->global_overlay = page ? 0u : 1u;

    if (page) {
        surface = *(void **)((uint8_t *)page + 32u);
    } else {
        FxNativeView view = fx_native_current_view();
        if (view.id != fx_native_display_profile.shooting_view_id || view.state != 1u) {
            gui_mutex_unlock();
            return FX_STATE;
        }
        disp->application = view.address;
        surface = Z8_CALL(native_global_surface, void *(*)(void *, uint32_t))(
            0, (uint32_t)fx_native_display_profile.global_surface_index);
    }

    if ((page && cur_page != page) || !addr_in_dram(surface, Z8_GUI_SURFACE_MIN_SIZE)) {
        gui_mutex_unlock();
        return FX_STATE;
    }

    if (disp->global_overlay) {
        FxResult init_rc = pb_output_initialize_global(surface);
        if (init_rc != FX_OK) {
            gui_mutex_unlock();
            return init_rc;
        }
        uint32_t cur_dev = Z8_CALL(native_graphics_current_device, uint32_t (*)(void))();
        uint32_t glob_tgt = Z8_CALL(native_global_target, uint32_t (*)(uint32_t))(
            (uint32_t)fx_native_display_profile.global_surface_index);
        if (*(uintptr_t *)((uint8_t *)surface + Z8_GUI_OFF_EXT_CB) !=
                fx_native_display_profile.gui_extended_draw_body ||
            !pb_output_valid(surface) ||
            *(uint32_t *)((uint8_t *)surface + Z8_GUI_OFF_TARGET_TUPLE) != cur_dev ||
            *(uint32_t *)((uint8_t *)surface + Z8_GUI_OFF_TARGET_TUPLE + 8u) != glob_tgt) {
            gui_mutex_unlock();
            return FX_CAPABILITY;
        }
    }

    if (disp->gate &&
        Z8_CALL(native_menu_find_row_by_id, void *(*)(uint32_t, void *))(
            Z8_GUI_OBJ_ID_SHOOT, surface)) {
        gui_mutex_unlock();
        return FX_BUSY;
    }

    disp->page = page;
    disp->surface = surface;
    disp->scene = scene;

    void *ancestors[8];
    uint32_t anc_n = 0u;
    void *walk = page;
    while (anc_n < 8u && addr_in_dram(walk, Z8_GUI_PAGE_SIZE)) {
        ancestors[anc_n++] = walk;
        walk = *(void **)((uint8_t *)walk + 8u);
    }
    while (anc_n > 0u) {
        void *anc = ancestors[--anc_n];
        snapshot_gui_tree(disp, *(void **)((uint8_t *)anc + 24u), 0u);
        snapshot_gui_tree(disp, *(void **)((uint8_t *)anc + 32u), 0u);
    }
    snapshot_gui_tree(disp, surface, 0u);

    fx_memset(disp->object, 0, sizeof(disp->object));
    *(uint32_t *)(void *)disp->object = Z8_GUI_OBJ_ID_SHOOT;
    *(uintptr_t *)(void *)(disp->object + Z8_GUI_OFF_PARENT) = (uintptr_t)surface;
    Z8_CALL(gui_base_initialize, void (*)(void *))(disp->object);
    *(uintptr_t *)(void *)(disp->object + Z8_GUI_OFF_DRAW_CB) = (uintptr_t)overlay_draw_trampoline;
    disp->object[Z8_GUI_OFF_VISIBLE] = 1u;
    disp->object[Z8_GUI_OFF_DIRTY] = 1u;

    Z8_CALL(gui_bind_target, void (*)(void *))(disp->object);
    uint32_t dim = Z8_CALL(gui_target_dimensions, uint32_t (*)(void))();
    disp->width = dim & 0xFFFFu;
    disp->height = dim >> 16;
    if (disp->width == 0u || disp->height == 0u || disp->width > 4096u || disp->height > 4096u) {
        disp->error = 1u;
        gui_mutex_unlock();
        return FX_CAPABILITY;
    }

    disp->viewport[0] = 0u;
    disp->viewport[1] = 0u;
    disp->viewport[2] = (uint16_t)disp->width;
    disp->viewport[3] = (uint16_t)disp->height;

    if (disp->global_overlay) {
        const uint32_t *tuple = (const uint32_t *)((const uint8_t *)surface + Z8_GUI_OFF_TARGET_TUPLE);
        fx_memcpy(disp->target, tuple, sizeof(disp->target));
        uint32_t ok = Z8_CALL(native_graphics_backing_rectangle,
                              uint32_t (*)(uint32_t, uint32_t, uint32_t, void *))(
            tuple[0], tuple[1], tuple[2], disp->viewport);
        if ((ok & 1u) == 0u ||
            disp->viewport[0] >= disp->viewport[2] ||
            disp->viewport[1] >= disp->viewport[3] ||
            disp->viewport[2] > disp->width ||
            disp->viewport[3] > disp->height) {
            disp->error = 3u;
            gui_mutex_unlock();
            return FX_CAPABILITY;
        }
    }

    uint16_t *rect = (uint16_t *)(void *)(disp->object + Z8_GUI_OFF_RECT);
    rect[0] = 0u;
    rect[1] = 0u;
    rect[2] = (uint16_t)disp->width;
    rect[3] = (uint16_t)disp->height;

    uint32_t inserted = Z8_CALL(gui_object_insert, uint32_t (*)(void *, void *))(surface, disp->object);
    disp->attached = inserted & 1u;
    if (disp->attached && disp->global_overlay) {
        disp->original_visible = Z8_CALL(gui_get_visible, uint32_t (*)(void *))(surface) & 1u;
        disp->target_was_enabled = Z8_CALL(native_graphics_target_enabled,
                                           uint32_t (*)(uint32_t, uint32_t, uint32_t))(
            disp->target[0], disp->target[1], disp->target[2]);
        Z8_CALL(native_graphics_target_enable, void (*)(uint32_t, uint32_t, uint32_t, uint32_t))(
            disp->target[0], disp->target[1], disp->target[2], 1u);
        Z8_CALL(gui_set_visible, void (*)(void *, uint32_t))(surface, 1u);
    }

    gui_mutex_unlock();
    return disp->attached ? FX_OK : FX_BUDGET;
}

FxResult fx_native_display_attach_global(FxNativeDisplay *disp, const FxDemoScene *scene)
{
    return fx_native_display_attach(disp, 0, scene);
}

void *fx_native_display_current_page(uint32_t expected_id)
{
    gui_mutex_lock();
    void *page = Z8_CALL(native_current_page, void *(*)(void))();
    if (!addr_in_dram(page, Z8_GUI_PAGE_SIZE) || (*(uint32_t *)page >> 16) != expected_id) {
        page = 0;
    }
    gui_mutex_unlock();
    return page;
}

FxResult fx_native_display_present(FxNativeDisplay *disp, const FxDemoScene *scene)
{
    if (!disp || !disp->attached) {
        return FX_STATE;
    }
    FxResult rc = disp->exact_colors ? fx_scene_validate(scene) : validate_legacy_scene(scene);
    if (rc != FX_OK) {
        return rc;
    }

    gui_mutex_lock();
    if (!check_current_unlocked(disp)) {
        gui_mutex_unlock();
        return FX_STATE;
    }

    disp->scene = scene;
    disp->object[Z8_GUI_OFF_DIRTY] = 1u;
    uint32_t prev_cb = disp->callbacks;
    uint32_t drew = Z8_CALL(gui_extended_draw_body, uint32_t (*)(void *, void *, void *))(
        disp->surface, 0, 0);

    if (disp->gate && (atomic_load_explicit(disp->gate, memory_order_acquire) & 1u) == 0u) {
        rc = FX_STATE;
    } else if ((drew & 1u) == 0u || disp->callbacks != prev_cb + 1u || disp->error) {
        rc = FX_IO;
    } else {
        ++disp->frames;
    }
    gui_mutex_unlock();

    if (rc == FX_OK) {
        Z8_CALL(native_menu_compositor_submit, void (*)(void *, uint32_t, uint32_t))(
            (void *)(uintptr_t)fx_native_display_profile.native_menu_progress, 3u, 7u);
    }
    return rc;
}

void fx_native_display_detach(FxNativeDisplay *disp)
{
    if (!disp || !disp->attached) {
        return;
    }

    gui_mutex_lock();
    if (disp->attached) {
        uint32_t owned = !disp->global_overlay || global_target_owned(disp);
        if (owned) {
            Z8_CALL(gui_bind_target, void (*)(void *))(disp->object);
        }

        const uint16_t full_rect[4] = { 0u, 0u, (uint16_t)disp->width, (uint16_t)disp->height };
        const uint32_t packed_dim = disp->width | (disp->height << 16);

        if (disp->global_overlay && owned) {
            fill_native_rect(disp, 0u, 0u, disp->scene->width, disp->scene->height, 0u);
            Z8_CALL(native_graphics_acquire, void (*)(void))();
            Z8_VG_RPC_LOCK();
            uint32_t saved_scissor = Z8_CALL(vgGeti, uint32_t (*)(uint32_t))(Z8_VG_SCISSORING);
            uint32_t saved_clear[4];
            const uint32_t zero_rgba[4] = { 0u, 0u, 0u, 0u };
            Z8_CALL(vgGetfv, void (*)(uint32_t, int32_t, void *))(Z8_VG_CLEAR_COLOR, 4, saved_clear);
            Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(Z8_VG_SCISSORING, 0);
            Z8_CALL(vgSetfv, void (*)(uint32_t, int32_t, const void *))(Z8_VG_CLEAR_COLOR, 4, zero_rgba);
            Z8_CALL(vgClear, void (*)(int32_t, int32_t, int32_t, int32_t))(
                0, 0, (int32_t)disp->width, (int32_t)disp->height);
            Z8_VG_FINISH();
            Z8_CALL(vgSetfv, void (*)(uint32_t, int32_t, const void *))(Z8_VG_CLEAR_COLOR, 4, saved_clear);
            Z8_CALL(vgSeti, void (*)(uint32_t, int32_t))(Z8_VG_SCISSORING, (int32_t)saved_scissor);
            if (Z8_CALL(vgGetError, uint32_t (*)(void))()) {
                disp->error = 4u;
            }
            Z8_VG_RPC_UNLOCK();
            Z8_CALL(native_graphics_release, void (*)(void))();
        } else if (!disp->global_overlay) {
            Z8_CALL(native_transparent_clear_rectangle,
                    void (*)(const uint16_t *, const uint32_t *, void *))(
                full_rect, &packed_dim, 0);
        }

        (void)Z8_CALL(gui_object_remove, uint32_t (*)(void *, void *))(disp->surface, disp->object);
        if (disp->gate &&
            Z8_CALL(native_menu_find_row_by_id, void *(*)(uint32_t, void *))(
                Z8_GUI_OBJ_ID_SHOOT, disp->surface) == disp->object) {
            gui_mutex_unlock();
            return;
        }

        disp->attached = 0u;
        if (disp->global_overlay && owned) {
            uint32_t budget = 1024u;
            mark_tree_dirty(disp->surface, 0u, &budget);
            Z8_CALL(gui_set_visible, void (*)(void *, uint32_t))(disp->surface, disp->original_visible);
            Z8_CALL(native_graphics_target_enable, void (*)(uint32_t, uint32_t, uint32_t, uint32_t))(
                disp->target[0], disp->target[1], disp->target[2], disp->target_was_enabled);
            (void)Z8_CALL(gui_extended_draw_body, uint32_t (*)(void *, void *, void *))(
                disp->surface, 0, 0);
        }

        void *cur_page = Z8_CALL(native_current_page, void *(*)(void))();
        (void)repaint_page_stack(cur_page);
        ++disp->restores;
    }
    gui_mutex_unlock();

    Z8_CALL(native_menu_compositor_submit, void (*)(void *, uint32_t, uint32_t))(
        (void *)(uintptr_t)fx_native_display_profile.native_menu_progress, 3u, 7u);
}
