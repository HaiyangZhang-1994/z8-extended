/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Nikon Z8 C3.11 shooting-view (view 3) GUI / OpenVG address profile.
 * Binds live backing-rectangle and target-enable callbacks via pb_output_*.
 */
#include "z8_display_vg.h"

extern uint32_t pb_output_target_enabled(uint32_t dev, uint32_t grp, uint32_t tgt);
extern void pb_output_target_enable(uint32_t dev, uint32_t grp, uint32_t tgt, uint32_t en);
extern uint32_t pb_output_backing_rectangle(uint32_t dev, uint32_t grp, uint32_t tgt, void *out_rect);

#define Z8_ADDR(v) ((uintptr_t)UINT64_C(v))

const FxNativeDisplayProfile fx_native_display_profile = {
    .ram_begin                        = Z8_ADDR(0xa00000000),
    .ram_end                          = Z8_ADDR(0xa40000000),
    .current_view_pointer             = Z8_ADDR(0xa032280c8),
    .gui_mutex                        = Z8_ADDR(0xa032bbd68),
    .native_menu_progress             = Z8_ADDR(0x403efe74),

    .global_surface_index             = Z8_ADDR(0x4),
    .shooting_view_id                 = Z8_ADDR(0x3),
    .row_children_offset              = Z8_ADDR(0x128),

    .gui_base_initialize              = Z8_ADDR(0x4031e36c),
    .gui_bind_target                  = Z8_ADDR(0x4031e3a8),
    .gui_target_dimensions            = Z8_ADDR(0x4031e3d8),
    .row_draw                         = Z8_ADDR(0x4031f060),
    .compound_draw                    = Z8_ADDR(0x40323930),
    .gui_draw_body                    = Z8_ADDR(0x40325a80),
    .native_object_dispatch           = Z8_ADDR(0x403262a0),
    .second_compound_draw             = Z8_ADDR(0x40328f00),
    .gui_surface_initialize           = Z8_ADDR(0x403297e4),
    .gui_extended_draw_body           = Z8_ADDR(0x4032987c),
    .native_constant_paint_rectangle  = Z8_ADDR(0x40329d10),
    .native_transparent_clear_rectangle = Z8_ADDR(0x4032a5ec),

    .native_rgba_float_conversion     = Z8_ADDR(0x402e8444),
    .native_graphics_acquire          = Z8_ADDR(0x4031dedc),
    .native_graphics_release          = Z8_ADDR(0x4031dee0),
    .native_view_state                = Z8_ADDR(0x40393f28),
    .native_view_id                   = Z8_ADDR(0x40393f6c),
    .native_global_surface            = Z8_ADDR(0x4039a0b4),
    .native_current_page              = Z8_ADDR(0x403dbdb4),
    .native_menu_compositor_submit    = Z8_ADDR(0x403efed8),
    .gui_object_insert                = Z8_ADDR(0x403f0b54),
    .native_menu_find_row_by_id       = Z8_ADDR(0x403f0b58),
    .gui_object_remove                = Z8_ADDR(0x403f0b5c),
    .native_global_target             = Z8_ADDR(0x403f0db8),
    .gui_mark_object_dirty            = Z8_ADDR(0x403f1780),
    .gui_set_visible                  = Z8_ADDR(0x403f1790),
    .gui_get_visible                  = Z8_ADDR(0x403f179c),
    .native_graphics_current_device   = Z8_ADDR(0x403f1b18),

    .native_graphics_target_enabled   = (uintptr_t)pb_output_target_enabled,
    .native_graphics_target_enable    = (uintptr_t)pb_output_target_enable,
    .native_graphics_backing_rectangle = (uintptr_t)pb_output_backing_rectangle,

    .native_list_count                = Z8_ADDR(0x40c7a304),
    .native_list_next                 = Z8_ADDR(0x40c7a470),
    .native_list_begin                = Z8_ADDR(0x40c7a6b4),
    .native_mutex_release             = Z8_ADDR(0x40d2bf60),
    .native_mutex_acquire             = Z8_ADDR(0x40d2bfb4),

    .vgGetError                       = Z8_ADDR(0x402517fc),
    .vgSeti                           = Z8_ADDR(0x402518a8),
    .vgSetfv                          = Z8_ADDR(0x40251908),
    .vgGeti                           = Z8_ADDR(0x40251a84),
    .vgGetfv                          = Z8_ADDR(0x40251ae8),
    .vgSetParameteri                  = Z8_ADDR(0x40251db8),
    .vgSetParameterfv                 = Z8_ADDR(0x40251f34),
    .vgLoadMatrix                     = Z8_ADDR(0x40252a68),
    .vgGetMatrix                      = Z8_ADDR(0x40252ac0),
    .vgClear                          = Z8_ADDR(0x40252e8c),
    .vgCreatePath                     = Z8_ADDR(0x40252f0c),
    .vgClearPath                      = Z8_ADDR(0x40252fb0),
    .vgDestroyPath                    = Z8_ADDR(0x4025301c),
    .vgAppendPathData                 = Z8_ADDR(0x4025321c),
    .vgDrawPath                       = Z8_ADDR(0x402538fc),
    .vgCreatePaint                    = Z8_ADDR(0x40253998),
    .vgDestroyPaint                   = Z8_ADDR(0x40253a04),
    .vgSetPaint                       = Z8_ADDR(0x40253a74),
    .vgGetPaint                       = Z8_ADDR(0x40253b2c),
    .vgCreateImage                    = Z8_ADDR(0x40253d10),
    .vgDestroyImage                   = Z8_ADDR(0x40253e40),
    .vgImageSubData                   = Z8_ADDR(0x40253f74),
    .vgDrawImage                      = Z8_ADDR(0x4025449c),
    .vgSetPixels                      = Z8_ADDR(0x40254534),
    .vgGetPixels                      = Z8_ADDR(0x40254730),
};
