/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Nikon Z8 C3.11 native OpenVG/GUI overlay attachment and presentation API.
 */
#ifndef Z8_DISPLAY_VG_H
#define Z8_DISPLAY_VG_H

#include "z8_display_menu.h"
#include "z8_display_scene.h"
#include <stdatomic.h>

/* Target-pinned Nikon Z8 C3.11 GUI / OpenVG ROM & DRAM entry-point table. */
typedef struct {
    uintptr_t compound_draw;
    uintptr_t current_view_pointer;
    uintptr_t ram_begin;
    uintptr_t ram_end;
    uintptr_t native_menu_progress;
    uintptr_t gui_base_initialize;
    uintptr_t gui_bind_target;
    uintptr_t gui_draw_body;
    uintptr_t gui_extended_draw_body;
    uintptr_t gui_get_visible;
    uintptr_t gui_mark_object_dirty;
    uintptr_t gui_mutex;
    uintptr_t gui_object_insert;
    uintptr_t gui_object_remove;
    uintptr_t gui_set_visible;
    uintptr_t gui_target_dimensions;
    uintptr_t native_constant_paint_rectangle;
    uintptr_t native_current_page;
    uintptr_t native_global_surface;
    uintptr_t global_surface_index;
    uintptr_t shooting_view_id;
    uintptr_t native_global_target;
    uintptr_t gui_surface_initialize;
    uintptr_t native_graphics_current_device;
    uintptr_t native_graphics_target_enabled;
    uintptr_t native_graphics_target_enable;
    uintptr_t native_graphics_acquire;
    uintptr_t native_graphics_backing_rectangle;
    uintptr_t native_graphics_release;
    uintptr_t native_list_begin;
    uintptr_t native_list_count;
    uintptr_t native_list_next;
    uintptr_t native_menu_compositor_submit;
    uintptr_t native_menu_find_row_by_id;
    uintptr_t native_mutex_acquire;
    uintptr_t native_mutex_release;
    uintptr_t native_object_dispatch;
    uintptr_t native_rgba_float_conversion;
    uintptr_t native_transparent_clear_rectangle;
    uintptr_t native_view_id;
    uintptr_t native_view_state;
    uintptr_t row_draw;
    uintptr_t row_children_offset;
    uintptr_t second_compound_draw;
    uintptr_t vgAppendPathData;
    uintptr_t vgClear;
    uintptr_t vgClearPath;
    uintptr_t vgCreatePaint;
    uintptr_t vgCreatePath;
    uintptr_t vgDestroyPaint;
    uintptr_t vgDestroyPath;
    uintptr_t vgDrawPath;
    uintptr_t vgGetError;
    uintptr_t vgGetPaint;
    uintptr_t vgGetfv;
    uintptr_t vgGeti;
    uintptr_t vgSetPaint;
    uintptr_t vgSetParameterfv;
    uintptr_t vgSetParameteri;
    uintptr_t vgSetfv;
    uintptr_t vgSeti;
    uintptr_t vgCreateImage;
    uintptr_t vgDestroyImage;
    uintptr_t vgImageSubData;
    uintptr_t vgDrawImage;
    uintptr_t vgLoadMatrix;
    uintptr_t vgGetMatrix;
    uintptr_t vgGetPixels;
    uintptr_t vgSetPixels;
} FxNativeDisplayProfile;

extern const FxNativeDisplayProfile fx_native_display_profile;

/* Retained overlay state embedded inside caller-owned DRAM structs.
 * The 0xC0-byte Nikon GUI base object MUST remain at byte offset 0. */
typedef struct {
    _Alignas(8) uint8_t object[0xc0];
    void *page;
    void *surface;
    const FxDemoScene *scene;
    uint32_t width;
    uint32_t height;
    _Atomic uint32_t attached;
    uint32_t frames;
    uint32_t callbacks;
    uint32_t rectangles;
    uint32_t error;
    uint32_t restores;
    uint8_t segments[128u * 5u];
    uint32_t coordinates[128u * 8u];
    uint64_t original_objects[32][4];
    uint32_t original_object_count;
    uintptr_t application;
    uint32_t global_overlay;
    uint32_t original_visible;
    uint16_t viewport[4];
    _Atomic uint64_t *gate;
    _Atomic uint32_t readers;
    uint32_t exact_colors;
    uint32_t target[3];
    uint32_t target_was_enabled;
} FxNativeDisplay;

typedef struct {
    uintptr_t address;
    uint32_t id;
    uint32_t state;
} FxNativeView;

FxNativeView fx_native_current_view(void);
uint32_t fx_native_display_capabilities(void);
uint32_t fx_native_display_global_ready(void);
uint32_t fx_native_display_is_current(const FxNativeDisplay *disp);
uint32_t fx_native_display_is_current_locked(const FxNativeDisplay *disp);
FxResult fx_native_display_attach_global(FxNativeDisplay *disp, const FxDemoScene *scene);
FxResult fx_native_display_attach(FxNativeDisplay *disp, void *page, const FxDemoScene *scene);
FxResult fx_native_display_present(FxNativeDisplay *disp, const FxDemoScene *scene);
void fx_native_display_detach(FxNativeDisplay *disp);
void *fx_native_display_current_page(uint32_t expected_id);

uint32_t fx_native_vg_create_path(uintptr_t vg_create_path_fn);

#endif /* Z8_DISPLAY_VG_H */
