/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Clean-room Nikon Z8 C3.11 playback-view (view 2) GUI / OpenVG overlay driver.
 * Drives badge & face-panel overlays on foreground surface 4 under GUI mutex.
 */
#include "native_ui.h"
#include "z8_display_mem.h"
#include "icon32_alpha.h"
#include "runtime.h"

extern const FxDemoScene *pb_icon32_scene(FxNativeDisplay *disp, const FxDemoScene *scene);
extern void pb_icon32_label(FxDemoScene *out_scene, FxSceneCommand *out_cmds,
                            uint32_t x, uint32_t y, uint32_t w, uint32_t h);

#define PB_GUI_OBJ_ID            0x7FE2u
#define PB_GUI_OBJ_SIZE          0xC0u
#define PB_GUI_OFF_RECT          0x10u
#define PB_GUI_OFF_VISIBLE       0x28u
#define PB_GUI_OFF_DIRTY         0x3Cu
#define PB_GUI_OFF_PARENT        0x40u
#define PB_GUI_OFF_DRAW_CB       0x48u
#define PB_GUI_OFF_EXT_CB        0xB0u
#define PB_GUI_OFF_CHILDREN      0xC8u
#define PB_GUI_OFF_COMPOUND_LIST 0xD8u
#define PB_GUI_OFF_TARGET_TUPLE  0x108u
#define PB_GUI_SURFACE_MIN_SIZE  0x118u
#define PB_GUI_VIEW_MIN_SIZE     0x110u
#define PB_GUI_PAGE_SIZE         96u

#define PB_VG_CLEAR_COLOR        0x1121u
#define PB_VG_SCISSORING         0x1131u

#define PB_CALL(field, fn_t) ((fn_t)(uintptr_t)pb_native_display_profile.field)

typedef struct {
    uint32_t kind;
    uint32_t reserved;
    uint64_t rgba;
} pb_solid_brush_t;

static void pb_gui_lock(void)
{
    PB_CALL(native_mutex_acquire, void (*)(void *))((void *)pb_native_display_profile.gui_mutex);
}

static void pb_gui_unlock(void)
{
    PB_CALL(native_mutex_release, void (*)(void *))((void *)pb_native_display_profile.gui_mutex);
}

static PbNativeDisplay *pb_container(FxNativeDisplay *disp)
{
    return (PbNativeDisplay *)(void *)disp;
}

static int pb_addr_in_dram(const void *ptr, uint32_t span)
{
    if (!ptr) {
        return 0;
    }
    uintptr_t a = (uintptr_t)ptr;
    uintptr_t lo = pb_native_display_profile.ram_begin;
    uintptr_t hi = pb_native_display_profile.ram_end;
    if ((a & 7u) != 0u || a < lo || hi < lo) {
        return 0;
    }
    uintptr_t total = hi - lo;
    return span <= total && a <= hi - span;
}

FxNativeView pb_native_current_view(void)
{
    FxNativeView invalid = { 0u, UINT32_MAX, UINT32_MAX };
    if (!pb_native_display_profile.current_view_pointer) {
        return invalid;
    }
    void *view = *(void *volatile *)(uintptr_t)pb_native_display_profile.current_view_pointer;
    if (!pb_addr_in_dram(view, PB_GUI_VIEW_MIN_SIZE)) {
        return invalid;
    }
    uint32_t vid = PB_CALL(native_view_id, uint32_t (*)(void *))(view);
    uint32_t vst = PB_CALL(native_view_state, uint32_t (*)(void *))(view);
    return (FxNativeView){ (uintptr_t)view, vid, vst };
}

uint32_t pb_native_display_capabilities(void)
{
    uint32_t caps = FX_SCENE_CAP_PAGE;
    if (pb_native_display_profile.vgCreateImage &&
        pb_native_display_profile.vgDestroyImage &&
        pb_native_display_profile.vgImageSubData &&
        pb_native_display_profile.vgDrawImage &&
        pb_native_display_profile.vgLoadMatrix &&
        pb_native_display_profile.vgGetMatrix) {
        caps |= FX_SCENE_CAP_IMAGE;
    }
    if (pb_native_display_profile.current_view_pointer &&
        pb_native_display_profile.native_global_surface &&
        pb_native_display_profile.native_graphics_backing_rectangle &&
        pb_native_display_profile.native_global_target &&
        pb_native_display_profile.gui_surface_initialize &&
        pb_native_display_profile.native_graphics_current_device &&
        pb_native_display_profile.native_graphics_target_enabled &&
        pb_native_display_profile.native_graphics_target_enable) {
        caps |= FX_SCENE_CAP_GLOBAL | FX_SCENE_CAP_KEEP;
    }
    return caps;
}

uint32_t pb_native_display_global_ready(void)
{
    FxNativeView v = pb_native_current_view();
    return v.address != 0u && v.id == pb_native_display_profile.shooting_view_id && v.state == 1u;
}

static uint32_t pb_target_owned(const FxNativeDisplay *disp)
{
    FxNativeView v = pb_native_current_view();
    const uint32_t *tuple = (const uint32_t *)((const uint8_t *)disp->surface + PB_GUI_OFF_TARGET_TUPLE);
    if (v.address != disp->application || v.id != pb_native_display_profile.shooting_view_id) {
        return 0u;
    }
    if (fx_memcmp(tuple, disp->target, sizeof(disp->target)) != 0) {
        return 0u;
    }
    uint32_t cur_dev = PB_CALL(native_graphics_current_device, uint32_t (*)(void))();
    uint32_t glob_tgt = PB_CALL(native_global_target, uint32_t (*)(uint32_t))(
        (uint32_t)pb_native_display_profile.global_surface_index);
    return tuple[0] == cur_dev && tuple[2] == glob_tgt;
}

static uint32_t pb_is_current_unlocked(const FxNativeDisplay *disp)
{
    if (!disp || !atomic_load_explicit(&disp->attached, memory_order_acquire)) {
        return 0u;
    }
    if (disp->global_overlay) {
        FxNativeView v = pb_native_current_view();
        if (!pb_target_owned(disp) || v.state != 1u) {
            return 0u;
        }
        const uint32_t *tuple = (const uint32_t *)((const uint8_t *)disp->surface + PB_GUI_OFF_TARGET_TUPLE);
        uint16_t live_vp[4];
        uint32_t ok = PB_CALL(native_graphics_backing_rectangle,
                              uint32_t (*)(uint32_t, uint32_t, uint32_t, void *))(
            tuple[0], tuple[1], tuple[2], live_vp);
        return (ok & 1u) != 0u && fx_memcmp(live_vp, disp->viewport, sizeof(live_vp)) == 0;
    }
    void *cur_page = PB_CALL(native_current_page, void *(*)(void))();
    return cur_page == disp->page &&
           *(void **)((uint8_t *)disp->page + 32u) == disp->surface;
}

uint32_t pb_native_display_is_current(const FxNativeDisplay *disp)
{
    pb_gui_lock();
    uint32_t ok = pb_is_current_unlocked(disp);
    pb_gui_unlock();
    return ok;
}

static PbRuntime *resolve_badge_runtime(const FxNativeDisplay *disp)
{
    uintptr_t rt_addr = (uintptr_t)disp - offsetof(PbRuntime, display.display);
    return (rt_addr + offsetof(PbRuntime, badge_scene) == (uintptr_t)disp->scene)
               ? (PbRuntime *)rt_addr
               : 0;
}

static uint32_t pb_draw_body(void *obj, void *progress)
{
    (void)progress;
    FxNativeDisplay *disp = (FxNativeDisplay *)obj;
    if (!disp->scene->count) {
        return 1u;
    }
    PbRuntime *rt = resolve_badge_runtime(disp);
    if (!rt) {
        return 1u;
    }
    disp->error = 0u;
    uint32_t painted = icon32_paint(disp, &pb_native_display_profile, 0, &rt->badge_backing);
    int is_face_panel = (disp->scene->data_bytes == sizeof(FxSceneImage) + 600u * 380u * 4u);
    if (!is_face_panel && !painted && disp->error && disp->scene->data) {
        FxDemoScene fallback_scene;
        FxSceneCommand fallback_cmds[6];
        const FxSceneCommand *box = &disp->scene->commands[1];
        pb_icon32_label(&fallback_scene, fallback_cmds, box->x, box->y, box->glyph, box->scale);
        painted = icon32_paint_scene(disp, &pb_native_display_profile, 0,
                                     &rt->badge_backing, &fallback_scene);
    }
    atomic_store_explicit(&rt->badge_blocked,
                          (painted == 2u) || (is_face_panel && !painted),
                          memory_order_release);
    if (painted == 2u) {
        ++disp->callbacks;
        return 1u;
    }
    return painted;
}

static uint32_t pb_draw_trampoline(void *obj, void *progress)
{
    FxNativeDisplay *disp = (FxNativeDisplay *)obj;
    if (!disp->gate) {
        return pb_draw_body(obj, progress);
    }
    uint64_t epoch = atomic_load_explicit(disp->gate, memory_order_acquire);
    if ((epoch & 1u) == 0u) {
        return 1u;
    }
    atomic_fetch_add_explicit(&disp->readers, 1u, memory_order_seq_cst);
    uint32_t ok = 1u;
    if (atomic_load_explicit(disp->gate, memory_order_seq_cst) == epoch &&
        pb_is_current_unlocked(disp)) {
        ok = pb_draw_body(obj, progress);
    }
    atomic_fetch_sub_explicit(&disp->readers, 1u, memory_order_release);
    return ok;
}

static int pb_child_list(void *obj, uint32_t *out_off, uint32_t *out_indirect)
{
    uintptr_t draw_cb = *(uintptr_t *)((uint8_t *)obj + PB_GUI_OFF_DRAW_CB);
    uintptr_t ext_cb = *(uintptr_t *)((uint8_t *)obj + PB_GUI_OFF_EXT_CB);
    if (draw_cb == pb_native_display_profile.gui_draw_body || (!draw_cb && !ext_cb)) {
        *out_off = PB_GUI_OFF_CHILDREN;
        *out_indirect = 0u;
        return 1;
    }
    if (draw_cb == pb_native_display_profile.compound_draw ||
        draw_cb == pb_native_display_profile.second_compound_draw) {
        *out_off = PB_GUI_OFF_COMPOUND_LIST;
        *out_indirect = 1u;
        return 1;
    }
    if (draw_cb == pb_native_display_profile.row_draw) {
        *out_off = (uint32_t)pb_native_display_profile.row_children_offset;
        *out_indirect = 0u;
        return 1;
    }
    return 0;
}

static void pb_mark_dirty(void *obj, uint32_t depth, uint32_t *budget)
{
    if (*budget == 0u || depth > 8u || !pb_addr_in_dram(obj, PB_GUI_OBJ_SIZE)) {
        return;
    }
    --(*budget);
    ((uint8_t *)obj)[PB_GUI_OFF_DIRTY] = 1u;

    uint32_t list_off = 0u;
    uint32_t indirect = 0u;
    if (!pb_child_list(obj, &list_off, &indirect) || !pb_addr_in_dram(obj, list_off + 32u)) {
        return;
    }

    void *list = (uint8_t *)obj + list_off;
    uint32_t count = PB_CALL(native_list_count, uint32_t (*)(void *))(list);
    if (count > 256u) {
        return;
    }
    void *iter = PB_CALL(native_list_begin, void *(*)(void *))(list);
    for (uint32_t i = 0u; i < count && *budget > 0u; ++i) {
        void *child = PB_CALL(native_list_next, void *(*)(void *, void **))(list, &iter);
        if (indirect) {
            if (!pb_addr_in_dram(child, 8u)) {
                return;
            }
            child = *(void **)child;
        }
        pb_mark_dirty(child, depth + 1u, budget);
    }
}

static FxResult pb_repaint_pages(void *page)
{
    void *stack[8];
    uint32_t depth = 0u;
    uint32_t budget = 1024u;

    while (page && depth < 8u && pb_addr_in_dram(page, PB_GUI_PAGE_SIZE)) {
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
            if (!pb_addr_in_dram(surf, PB_GUI_SURFACE_MIN_SIZE)) {
                continue;
            }
            pb_mark_dirty(surf, 0u, &budget);
            uintptr_t cb = *(uintptr_t *)((uint8_t *)surf + PB_GUI_OFF_DRAW_CB);
            uintptr_t ext = *(uintptr_t *)((uint8_t *)surf + PB_GUI_OFF_EXT_CB);
            if (!cb && !ext) {
                PB_CALL(gui_bind_target, void (*)(void *))(surf);
                (void)PB_CALL(gui_draw_body, uint32_t (*)(void *, void *))(surf, 0);
            } else {
                (void)PB_CALL(native_object_dispatch, uint32_t (*)(void *, void *, void *))(surf, 0, 0);
            }
        }
    }
    return budget ? FX_OK : FX_BUDGET;
}

static void pb_snapshot_tree(FxNativeDisplay *disp, void *obj, uint32_t depth)
{
    if (disp->original_object_count >= 32u || depth > 3u || !pb_addr_in_dram(obj, PB_GUI_OBJ_SIZE)) {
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
    rec[2] = *(uintptr_t *)((uint8_t *)obj + PB_GUI_OFF_DRAW_CB);
    rec[3] = *(uintptr_t *)((uint8_t *)obj + PB_GUI_OFF_EXT_CB);

    uint32_t list_off = 0u;
    uint32_t indirect = 0u;
    if (rec[2] == pb_native_display_profile.gui_draw_body) {
        list_off = PB_GUI_OFF_CHILDREN;
    } else if (rec[2] == pb_native_display_profile.compound_draw ||
               rec[2] == pb_native_display_profile.second_compound_draw) {
        list_off = PB_GUI_OFF_COMPOUND_LIST;
        indirect = 1u;
    } else if (rec[2] == pb_native_display_profile.row_draw) {
        list_off = (uint32_t)pb_native_display_profile.row_children_offset;
    } else {
        return;
    }

    void *list = (uint8_t *)obj + list_off;
    uint32_t count = PB_CALL(native_list_count, uint32_t (*)(void *))(list);
    if (count > 256u) {
        return;
    }
    void *iter = PB_CALL(native_list_begin, void *(*)(void *))(list);
    for (uint32_t i = 0u; i < count && disp->original_object_count < 32u; ++i) {
        void *child = PB_CALL(native_list_next, void *(*)(void *, void **))(list, &iter);
        if (indirect) {
            if (!pb_addr_in_dram(child, 8u)) {
                return;
            }
            child = *(void **)child;
        }
        pb_snapshot_tree(disp, child, depth + 1u);
    }
}

#include "global_output.h"

FxResult pb_native_display_attach(FxNativeDisplay *disp, void *page, const FxDemoScene *scene)
{
    if (!disp || disp->attached || (page && !pb_addr_in_dram(page, PB_GUI_PAGE_SIZE)) || !scene) {
        return FX_STATE;
    }
    if (!page && (pb_native_display_capabilities() & FX_SCENE_CAP_GLOBAL) == 0u) {
        return FX_CAPABILITY;
    }

    pb_gui_lock();

    void *cur_page = PB_CALL(native_current_page, void *(*)(void))();
    void *surface = 0;
    disp->global_overlay = page ? 0u : 1u;

    if (page) {
        surface = *(void **)((uint8_t *)page + 32u);
    } else {
        FxNativeView view = pb_native_current_view();
        if (view.id != pb_native_display_profile.shooting_view_id || view.state != 1u) {
            pb_gui_unlock();
            return FX_STATE;
        }
        disp->application = view.address;
        surface = PB_CALL(native_global_surface, void *(*)(void *, uint32_t))(
            0, (uint32_t)pb_native_display_profile.global_surface_index);
    }

    if ((page && cur_page != page) || !pb_addr_in_dram(surface, PB_GUI_SURFACE_MIN_SIZE)) {
        pb_gui_unlock();
        return FX_STATE;
    }

    if (disp->global_overlay) {
        FxResult init_rc = pb_output_initialize_global(surface);
        if (init_rc != FX_OK) {
            pb_gui_unlock();
            return init_rc;
        }
        uint32_t cur_dev = PB_CALL(native_graphics_current_device, uint32_t (*)(void))();
        uint32_t glob_tgt = PB_CALL(native_global_target, uint32_t (*)(uint32_t))(
            (uint32_t)pb_native_display_profile.global_surface_index);
        if (*(uintptr_t *)((uint8_t *)surface + PB_GUI_OFF_EXT_CB) !=
                pb_native_display_profile.gui_extended_draw_body ||
            !pb_output_valid(surface) ||
            *(uint32_t *)((uint8_t *)surface + PB_GUI_OFF_TARGET_TUPLE) != cur_dev ||
            *(uint32_t *)((uint8_t *)surface + PB_GUI_OFF_TARGET_TUPLE + 8u) != glob_tgt) {
            pb_gui_unlock();
            return FX_CAPABILITY;
        }
    }

    if (disp->gate &&
        PB_CALL(native_menu_find_row_by_id, void *(*)(uint32_t, void *))(
            PB_GUI_OBJ_ID, surface)) {
        pb_gui_unlock();
        return FX_BUSY;
    }

    disp->page = page;
    disp->surface = surface;
    disp->scene = scene;

    void *ancestors[8];
    uint32_t anc_n = 0u;
    void *walk = page;
    while (anc_n < 8u && pb_addr_in_dram(walk, PB_GUI_PAGE_SIZE)) {
        ancestors[anc_n++] = walk;
        walk = *(void **)((uint8_t *)walk + 8u);
    }
    while (anc_n > 0u) {
        void *anc = ancestors[--anc_n];
        pb_snapshot_tree(disp, *(void **)((uint8_t *)anc + 24u), 0u);
        pb_snapshot_tree(disp, *(void **)((uint8_t *)anc + 32u), 0u);
    }
    pb_snapshot_tree(disp, surface, 0u);

    fx_memset(disp->object, 0, sizeof(disp->object));
    *(uint32_t *)(void *)disp->object = PB_GUI_OBJ_ID;
    *(uintptr_t *)(void *)(disp->object + PB_GUI_OFF_PARENT) = (uintptr_t)surface;
    PB_CALL(gui_base_initialize, void (*)(void *))(disp->object);
    *(uintptr_t *)(void *)(disp->object + PB_GUI_OFF_DRAW_CB) = (uintptr_t)pb_draw_trampoline;
    disp->object[PB_GUI_OFF_VISIBLE] = 1u;
    disp->object[PB_GUI_OFF_DIRTY] = 1u;

    PB_CALL(gui_bind_target, void (*)(void *))(disp->object);
    uint32_t dim = PB_CALL(gui_target_dimensions, uint32_t (*)(void))();
    disp->width = dim & 0xFFFFu;
    disp->height = dim >> 16;
    if (disp->width == 0u || disp->height == 0u || disp->width > 4096u || disp->height > 4096u) {
        disp->error = 1u;
        pb_gui_unlock();
        return FX_CAPABILITY;
    }

    disp->viewport[0] = 0u;
    disp->viewport[1] = 0u;
    disp->viewport[2] = (uint16_t)disp->width;
    disp->viewport[3] = (uint16_t)disp->height;

    if (disp->global_overlay) {
        const uint32_t *tuple = (const uint32_t *)((const uint8_t *)surface + PB_GUI_OFF_TARGET_TUPLE);
        fx_memcpy(disp->target, tuple, sizeof(disp->target));
        uint32_t ok = PB_CALL(native_graphics_backing_rectangle,
                              uint32_t (*)(uint32_t, uint32_t, uint32_t, void *))(
            tuple[0], tuple[1], tuple[2], disp->viewport);
        if ((ok & 1u) == 0u ||
            disp->viewport[0] >= disp->viewport[2] ||
            disp->viewport[1] >= disp->viewport[3] ||
            disp->viewport[2] > disp->width ||
            disp->viewport[3] > disp->height) {
            disp->error = 3u;
            pb_gui_unlock();
            return FX_CAPABILITY;
        }
    }

    disp->scene = pb_icon32_scene(disp, scene);

    uint16_t *rect = (uint16_t *)(void *)(disp->object + PB_GUI_OFF_RECT);
    rect[0] = 0u;
    rect[1] = 0u;
    rect[2] = (uint16_t)disp->width;
    rect[3] = (uint16_t)disp->height;

    uint32_t inserted = PB_CALL(gui_object_insert, uint32_t (*)(void *, void *))(surface, disp->object);
    disp->attached = inserted & 1u;
    if (disp->attached && disp->global_overlay) {
        disp->original_visible = PB_CALL(gui_get_visible, uint32_t (*)(void *))(surface) & 1u;
        disp->target_was_enabled = PB_CALL(native_graphics_target_enabled,
                                           uint32_t (*)(uint32_t, uint32_t, uint32_t))(
            disp->target[0], disp->target[1], disp->target[2]);
        PB_CALL(native_graphics_target_enable, void (*)(uint32_t, uint32_t, uint32_t, uint32_t))(
            disp->target[0], disp->target[1], disp->target[2], 1u);
        PB_CALL(gui_set_visible, void (*)(void *, uint32_t))(surface, 1u);
    }

    pb_gui_unlock();
    return disp->attached ? FX_OK : FX_BUDGET;
}

FxResult pb_native_display_attach_global(FxNativeDisplay *disp, const FxDemoScene *scene)
{
    return pb_native_display_attach(disp, 0, scene);
}

void *pb_native_display_current_page(uint32_t expected_id)
{
    pb_gui_lock();
    void *page = PB_CALL(native_current_page, void *(*)(void))();
    if (!pb_addr_in_dram(page, PB_GUI_PAGE_SIZE) || (*(uint32_t *)page >> 16) != expected_id) {
        page = 0;
    }
    pb_gui_unlock();
    return page;
}

FxResult pb_native_display_present(FxNativeDisplay *disp, const FxDemoScene *scene)
{
    if (!disp || !disp->attached) {
        return FX_STATE;
    }
    FxResult rc = fx_scene_validate(scene);
    if (rc != FX_OK) {
        return rc;
    }

    pb_gui_lock();
    if (!pb_is_current_unlocked(disp)) {
        pb_gui_unlock();
        return FX_STATE;
    }

    disp->scene = pb_icon32_scene(disp, scene);
    disp->object[PB_GUI_OFF_DIRTY] = 1u;
    uint32_t prev_cb = disp->callbacks;
    uint32_t drew = PB_CALL(gui_extended_draw_body, uint32_t (*)(void *, void *, void *))(
        disp->surface, 0, 0);

    if (disp->gate && (atomic_load_explicit(disp->gate, memory_order_acquire) & 1u) == 0u) {
        rc = FX_STATE;
    } else if ((drew & 1u) == 0u || disp->callbacks != prev_cb + 1u || disp->error) {
        rc = FX_IO;
    } else {
        ++disp->frames;
    }
    pb_gui_unlock();

    if (rc == FX_OK) {
        PB_CALL(native_menu_compositor_submit, void (*)(void *, uint32_t, uint32_t))(
            (void *)(uintptr_t)pb_native_display_profile.native_menu_progress, 3u, 7u);
    }
    return rc;
}

void pb_native_display_detach(FxNativeDisplay *disp)
{
    if (!disp || !disp->attached) {
        return;
    }

    uint32_t do_submit = 0u;
    pb_gui_lock();
    if (disp->attached) {
        PbRuntime *rt = resolve_badge_runtime(disp);
        uint32_t owned = !disp->global_overlay ||
                         (rt ? (uint32_t)icon32_owner(disp, &pb_native_display_profile)
                             : pb_is_current_unlocked(disp));

        /* Unlink first before touching pixels or graphics state. */
        (void)PB_CALL(gui_object_remove, uint32_t (*)(void *, void *))(disp->surface, disp->object);
        if (PB_CALL(native_menu_find_row_by_id, void *(*)(uint32_t, void *))(
                PB_GUI_OBJ_ID, disp->surface) == disp->object) {
            pb_gui_unlock();
            return;
        }
        ++pb_container(disp)->unlinks;

        uint32_t vp_valid = 1u;
        if (disp->global_overlay) {
            vp_valid = pb_is_current_unlocked(disp);
            owned = owned && (rt ? (uint32_t)icon32_owner(disp, &pb_native_display_profile)
                                 : vp_valid);
        }
        disp->attached = 0u;

        if (disp->global_overlay && !owned) {
            if (rt) {
                rt->badge_backing = 0u;
            }
            ++pb_container(disp)->skipped_owner;
            pb_gui_unlock();
            return;
        }

        if (disp->global_overlay && rt) {
            uint32_t had_backing = (rt->badge_backing != 0u);
            uint32_t erased = icon32_paint(disp, &pb_native_display_profile, 1, &rt->badge_backing);
            rt->badge_backing = 0u;
            uint32_t no_children =
                (PB_CALL(native_list_count, uint32_t (*)(void *))(
                     (uint8_t *)disp->surface + PB_GUI_OFF_CHILDREN) == 0u);
            if (no_children && (erased == 1u || (!had_backing && vp_valid))) {
                PB_CALL(gui_set_visible, void (*)(void *, uint32_t))(
                    disp->surface, disp->original_visible);
                PB_CALL(native_graphics_target_enable,
                        void (*)(uint32_t, uint32_t, uint32_t, uint32_t))(
                    disp->target[0], disp->target[1], disp->target[2], disp->target_was_enabled);
            }
            pb_gui_unlock();
            if (vp_valid && (no_children || erased == 1u)) {
                PB_CALL(native_menu_compositor_submit, void (*)(void *, uint32_t, uint32_t))(
                    (void *)(uintptr_t)pb_native_display_profile.native_menu_progress, 3u, 7u);
            }
            return;
        }

        PB_CALL(gui_bind_target, void (*)(void *))(disp->object);
        const uint16_t full_rect[4] = { 0u, 0u, (uint16_t)disp->width, (uint16_t)disp->height };
        const uint32_t packed_dim = disp->width | (disp->height << 16);

        if (disp->global_overlay) {
            if (disp->width && disp->height) {
                const pb_solid_brush_t brush = { 2u, 0u, 0xFFu };
                PB_CALL(native_constant_paint_rectangle,
                        void (*)(const uint16_t *, const uint32_t *, const void *, void *))(
                    full_rect, &packed_dim, &brush, 0);
                ++disp->rectangles;
            }
            PB_CALL(native_graphics_acquire, void (*)(void))();
            ICON32_VG_RPC_LOCK();
            uint32_t saved_scissor = PB_CALL(vgGeti, uint32_t (*)(uint32_t))(PB_VG_SCISSORING);
            uint32_t saved_clear[4];
            const uint32_t zero_rgba[4] = { 0u, 0u, 0u, 0u };
            PB_CALL(vgGetfv, void (*)(uint32_t, int32_t, void *))(PB_VG_CLEAR_COLOR, 4, saved_clear);
            PB_CALL(vgSeti, void (*)(uint32_t, int32_t))(PB_VG_SCISSORING, 0);
            PB_CALL(vgSetfv, void (*)(uint32_t, int32_t, const void *))(PB_VG_CLEAR_COLOR, 4, zero_rgba);
            PB_CALL(vgClear, void (*)(int32_t, int32_t, int32_t, int32_t))(
                0, 0, (int32_t)disp->width, (int32_t)disp->height);
            ICON32_VG_FINISH();
            PB_CALL(vgSetfv, void (*)(uint32_t, int32_t, const void *))(PB_VG_CLEAR_COLOR, 4, saved_clear);
            PB_CALL(vgSeti, void (*)(uint32_t, int32_t))(PB_VG_SCISSORING, (int32_t)saved_scissor);
            if (PB_CALL(vgGetError, uint32_t (*)(void))()) {
                disp->error = 4u;
            }
            ICON32_VG_RPC_UNLOCK();
            PB_CALL(native_graphics_release, void (*)(void))();

            uint32_t budget = 1024u;
            pb_mark_dirty(disp->surface, 0u, &budget);
            (void)PB_CALL(gui_extended_draw_body, uint32_t (*)(void *, void *, void *))(
                disp->surface, 0, 0);
            PB_CALL(gui_set_visible, void (*)(void *, uint32_t))(
                disp->surface, disp->original_visible);
            PB_CALL(native_graphics_target_enable,
                    void (*)(uint32_t, uint32_t, uint32_t, uint32_t))(
                disp->target[0], disp->target[1], disp->target[2], disp->target_was_enabled);
        } else {
            PB_CALL(native_transparent_clear_rectangle,
                    void (*)(const uint16_t *, const uint32_t *, void *))(
                full_rect, &packed_dim, 0);
            void *cur_page = PB_CALL(native_current_page, void *(*)(void))();
            (void)pb_repaint_pages(cur_page);
        }

        ++disp->restores;
        do_submit = 1u;
    }
    pb_gui_unlock();

    if (do_submit) {
        PB_CALL(native_menu_compositor_submit, void (*)(void *, uint32_t, uint32_t))(
            (void *)(uintptr_t)pb_native_display_profile.native_menu_progress, 3u, 7u);
    }
}

FxNativeDisplay *pb_display_state(PbNativeDisplay *wrap)
{
    return &wrap->display;
}

uint32_t pb_display_ready(void)
{
    return pb_native_display_global_ready();
}

uint32_t pb_display_is_current(const PbNativeDisplay *wrap)
{
    return pb_native_display_is_current(&wrap->display);
}

FxResult pb_display_attach(PbNativeDisplay *wrap, const FxDemoScene *scene, _Atomic uint64_t *gate)
{
    if (!wrap || !scene || !gate) {
        return FX_ARGUMENT;
    }
    FxResult rc = fx_scene_validate(scene);
    if (rc != FX_OK) {
        return rc;
    }
    FxNativeDisplay *disp = &wrap->display;
    if (disp->attached) {
        return FX_STATE;
    }
    fx_memset(disp, 0, sizeof(*disp));
    disp->exact_colors = 1u;
    disp->gate = gate;
    return pb_native_display_attach_global(disp, scene);
}

FxResult pb_display_present(PbNativeDisplay *wrap, const FxDemoScene *scene)
{
    return pb_native_display_present(&wrap->display, scene);
}

void pb_display_detach(PbNativeDisplay *wrap)
{
    pb_native_display_detach(&wrap->display);
}
