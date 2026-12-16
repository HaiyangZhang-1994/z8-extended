/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Nikon Z8 C3.11 playback-view (view 2) GUI / OpenVG address profile.
 */
#include "native_ui.h"

#define PB_ADDR(v) ((uintptr_t)UINT64_C(v))

const FxNativeDisplayProfile pb_native_display_profile = {
    .ram_begin                          = PB_ADDR(0xa00000000),
    .ram_end                            = PB_ADDR(0xa40000000),
    .current_view_pointer               = PB_ADDR(0xa032280c8),
    .gui_mutex                          = PB_ADDR(0xa032bbd68),
    .native_menu_progress               = PB_ADDR(0x403efe74),

    .global_surface_index               = PB_ADDR(0x4),
    .shooting_view_id                   = PB_ADDR(0x2),
    .row_children_offset                = PB_ADDR(0x128),

    .gui_base_initialize                = PB_ADDR(0x4031e36c),
    .gui_bind_target                    = PB_ADDR(0x4031e3a8),
    .gui_target_dimensions              = PB_ADDR(0x4031e3d8),
    .row_draw                           = PB_ADDR(0x4031f060),
    .compound_draw                      = PB_ADDR(0x40323930),
    .gui_draw_body                      = PB_ADDR(0x40325a80),
    .native_object_dispatch             = PB_ADDR(0x403262a0),
    .second_compound_draw               = PB_ADDR(0x40328f00),
    .gui_surface_initialize             = PB_ADDR(0x403297e4),
    .gui_extended_draw_body             = PB_ADDR(0x4032987c),
    .native_constant_paint_rectangle    = PB_ADDR(0x40329d10),
    .native_transparent_clear_rectangle = PB_ADDR(0x4032a5ec),

    .native_rgba_float_conversion       = PB_ADDR(0x402e8444),
    .native_graphics_acquire            = PB_ADDR(0x4031dedc),
    .native_graphics_release            = PB_ADDR(0x4031dee0),
    .native_view_state                  = PB_ADDR(0x40393f28),
    .native_view_id                     = PB_ADDR(0x40393f6c),
    .native_global_surface              = PB_ADDR(0x4039a0b4),
    .native_current_page                = PB_ADDR(0x403dbdb4),
    .native_menu_compositor_submit      = PB_ADDR(0x403efed8),
    .gui_object_insert                  = PB_ADDR(0x403f0b54),
    .native_menu_find_row_by_id         = PB_ADDR(0x403f0b58),
    .gui_object_remove                  = PB_ADDR(0x403f0b5c),
    .native_global_target               = PB_ADDR(0x403f0db8),
    .gui_mark_object_dirty              = PB_ADDR(0x403f1780),
    .gui_set_visible                    = PB_ADDR(0x403f1790),
    .gui_get_visible                    = PB_ADDR(0x403f179c),
    .native_graphics_current_device     = PB_ADDR(0x403f1b18),

    .native_graphics_target_enabled     = (uintptr_t)pb_output_target_enabled,
    .native_graphics_target_enable      = (uintptr_t)pb_output_target_enable,
    .native_graphics_backing_rectangle  = (uintptr_t)pb_output_backing_rectangle,

    .native_list_count                  = PB_ADDR(0x40c7a304),
    .native_list_next                   = PB_ADDR(0x40c7a470),
    .native_list_begin                  = PB_ADDR(0x40c7a6b4),
    .native_mutex_release               = PB_ADDR(0x40d2bf60),
    .native_mutex_acquire               = PB_ADDR(0x40d2bfb4),

    .vgGetError                         = PB_ADDR(0x402517fc),
    .vgSeti                             = PB_ADDR(0x402518a8),
    .vgSetfv                            = PB_ADDR(0x40251908),
    .vgGeti                             = PB_ADDR(0x40251a84),
    .vgGetfv                            = PB_ADDR(0x40251ae8),
    .vgSetParameteri                    = PB_ADDR(0x40251db8),
    .vgSetParameterfv                   = PB_ADDR(0x40251f34),
    .vgLoadMatrix                       = PB_ADDR(0x40252a68),
    .vgGetMatrix                        = PB_ADDR(0x40252ac0),
    .vgClear                            = PB_ADDR(0x40252e8c),
    .vgCreatePath                       = PB_ADDR(0x40252f0c),
    .vgClearPath                        = PB_ADDR(0x40252fb0),
    .vgDestroyPath                      = PB_ADDR(0x4025301c),
    .vgAppendPathData                   = PB_ADDR(0x4025321c),
    .vgDrawPath                         = PB_ADDR(0x402538fc),
    .vgCreatePaint                      = PB_ADDR(0x40253998),
    .vgDestroyPaint                     = PB_ADDR(0x40253a04),
    .vgSetPaint                         = PB_ADDR(0x40253a74),
    .vgGetPaint                         = PB_ADDR(0x40253b2c),
    .vgCreateImage                      = PB_ADDR(0x40253d10),
    .vgDestroyImage                     = PB_ADDR(0x40253e40),
    .vgImageSubData                     = PB_ADDR(0x40253f74),
    .vgDrawImage                        = PB_ADDR(0x4025449c),
    .vgSetPixels                        = PB_ADDR(0x40254534),
    .vgGetPixels                        = PB_ADDR(0x40254730),
};
