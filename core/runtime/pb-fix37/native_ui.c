/* Private emulation-only playback attachment, source snapshot 2026-11-04.
 * Copied from services/tree/src/native_display.c; shared service is untouched.
 * View 2 ownership is experimental until playback QEMU evidence closes it. */
/* Shared Nikon native GUI/render service binding. No MMIO, physical address
 * arithmetic, emulator register layout or owned scanout buffer is used.
 * The base-object/list/paint ABI is derived from this firmware's own menu
 * callers (403bc830..403bc8c4, 40331468..40331574, 40400358..403e8).
 * This is an internal, version-pinned ABI; it is not a public Nikon SDK. */
#include "native_ui.h"
extern const FxDemoScene *pb_icon32_scene(FxNativeDisplay *,const FxDemoScene *);
#include "fenestra_memory.h"
#include "icon32_alpha.h"
#include "runtime.h"
extern void pb_icon32_label(FxDemoScene *,FxSceneCommand *,uint32_t,uint32_t,uint32_t,uint32_t);
#define FN(name,t) ((t)(uintptr_t)pb_native_display_profile.name)
#define GUI_LOCK pb_native_display_profile.gui_mutex
static void lock(void) { FN(native_mutex_acquire,void (*)(void *))((void *)GUI_LOCK); }
static void unlock(void) { FN(native_mutex_release,void (*)(void *))((void *)GUI_LOCK); }
/* This private adapter is used only through PbNativeDisplay. Counters outlive
 * each attachment; the native base object remains the first member. */
static PbNativeDisplay *account(FxNativeDisplay *d) { return (PbNativeDisplay *)(void *)d; }
/* v69: unused modal-backdrop helpers (pb_native_backdrop_open/restore/close)
 * had no callers in pb-fix37; reclaimed within the existing PB bank. */
static int native_ram(const void *p,uint32_t bytes) {
    uintptr_t a=(uintptr_t)p;
    return !(a&7u) && a>=pb_native_display_profile.ram_begin &&
        bytes<=pb_native_display_profile.ram_end-pb_native_display_profile.ram_begin &&
        a<=pb_native_display_profile.ram_end-bytes;
}
FxNativeView pb_native_current_view(void) {
    if(!pb_native_display_profile.current_view_pointer)return (FxNativeView){0,UINT32_MAX,UINT32_MAX};
    void *view=*(void *volatile *)(uintptr_t)pb_native_display_profile.current_view_pointer;
    if(!native_ram(view,0x110u)) return (FxNativeView){0,UINT32_MAX,UINT32_MAX};
    uint32_t id=FN(native_view_id,uint32_t (*)(void *))(view);
    uint32_t state=FN(native_view_state,uint32_t (*)(void *))(view);
    return (FxNativeView){(uintptr_t)view,id,state};
}
uint32_t pb_native_display_capabilities(void) {
    return FX_SCENE_CAP_PAGE |
        (pb_native_display_profile.vgCreateImage && pb_native_display_profile.vgDestroyImage &&
         pb_native_display_profile.vgImageSubData && pb_native_display_profile.vgDrawImage &&
         pb_native_display_profile.vgLoadMatrix && pb_native_display_profile.vgGetMatrix?FX_SCENE_CAP_IMAGE:0u) |
        (pb_native_display_profile.current_view_pointer && pb_native_display_profile.native_global_surface &&
         pb_native_display_profile.native_graphics_backing_rectangle &&
         pb_native_display_profile.native_global_target && pb_native_display_profile.gui_surface_initialize &&
         pb_native_display_profile.native_graphics_current_device && pb_native_display_profile.native_graphics_target_enabled &&
         pb_native_display_profile.native_graphics_target_enable?FX_SCENE_CAP_GLOBAL|FX_SCENE_CAP_KEEP:0u);
}
uint32_t pb_native_display_global_ready(void) {
    FxNativeView view=pb_native_current_view();
    return view.address && view.id==pb_native_display_profile.shooting_view_id && view.state==1u;
}
/* A native application transition transfers the target as well as visibility.
 * The old module object may still need unlinking, but clearing that target now
 * would erase pixels the new application has already drawn (notably headers). */
static uint32_t owns_global_target(const FxNativeDisplay *d) {
    FxNativeView view=pb_native_current_view();
    const uint32_t *target=(const uint32_t *)((const uint8_t *)d->surface+0x108u);
    return view.address==d->application && view.id==pb_native_display_profile.shooting_view_id &&
        !memcmp(target,d->target,sizeof(d->target)) &&
        target[0]==FN(native_graphics_current_device,uint32_t (*)(void))() &&
        target[2]==FN(native_global_target,uint32_t (*)(uint32_t))
            ((uint32_t)pb_native_display_profile.global_surface_index);
}
static uint32_t is_current(const FxNativeDisplay *d) {
    if(!d || !atomic_load_explicit(&d->attached,memory_order_acquire))return 0u;
    if(d->global_overlay) {
        FxNativeView view=pb_native_current_view();
        const uint32_t *target=(const uint32_t *)((const uint8_t *)d->surface+0x108u);
        uint16_t viewport[4];
        return owns_global_target(d) && view.state==1u &&
            (FN(native_graphics_backing_rectangle,uint32_t (*)(uint32_t,uint32_t,uint32_t,void *))
                (target[0],target[1],target[2],viewport)&1u) && !memcmp(viewport,d->viewport,sizeof(viewport));
    }
    return FN(native_current_page,void *(*)(void))()==d->page &&
        *(void **)((uint8_t *)d->page+32u)==d->surface;
}
uint32_t pb_native_display_is_current(const FxNativeDisplay *d) {
    lock();uint32_t current=is_current(d);unlock();return current;
}
static void bind(FxNativeDisplay *d) {
    FN(gui_bind_target,void (*)(void *))(d->object);
}
/* A projected badge and its display are two fields of one retained owner.
 * Test field addresses before dereferencing an enclosing runtime. */
static PbRuntime *badge_owner(const FxNativeDisplay *d) {
    uintptr_t base=(uintptr_t)d - offsetof(PbRuntime,display.display);
    return base+offsetof(PbRuntime,badge_scene)==(uintptr_t)d->scene ? (PbRuntime *)base : 0;
}
static uint32_t draw_body(void *object,void *progress) {
    (void)progress;
    FxNativeDisplay *d=object; /* Owned base object is the first field. */
    if(!d->scene->count) return 1u;
    PbRuntime *badge=badge_owner(d);
    if(badge) {
        d->error=0;
        uint32_t result=icon32_paint(d,&pb_native_display_profile,0,&badge->badge_backing);
        int face=d->scene->data_bytes==sizeof(FxSceneImage)+600u*380u*4u;
        if(!face && !result && d->error && d->scene->data) {
            FxDemoScene text;
            FxSceneCommand commands[6];
            const FxSceneCommand *b=&d->scene->commands[1];
            pb_icon32_label(&text,commands,b->x,b->y,b->glyph,b->scale);
            result=icon32_paint_scene(d,&pb_native_display_profile,0,&badge->badge_backing,&text);
        }
        atomic_store_explicit(&badge->badge_blocked,result==2u || (face && !result),memory_order_release);
        if(result==2u){d->callbacks++;return 1;}
        return result;
    }
    /* Non-badge legacy .LVP / Matrix-rain OpenVG renderer reclaimed (One-MOV badge-only). */
    return 1u;
}
static uint32_t draw(void *object,void *progress) {
    FxNativeDisplay *d=object;if(!d->gate)return draw_body(object,progress);
    uint64_t ticket=atomic_load_explicit(d->gate,memory_order_acquire);
    if(!(ticket&1u))return 1u;
    atomic_fetch_add_explicit(&d->readers,1u,memory_order_seq_cst);
    uint32_t result=1u;
    if(atomic_load_explicit(d->gate,memory_order_seq_cst)==ticket &&
       is_current(d))result=draw_body(object,progress);
    atomic_fetch_sub_explicit(&d->readers,1u,memory_order_release);return result;
}
static void invalidate(void *object,uint32_t depth,uint32_t *budget) {
    if(!*budget || depth>8u || !native_ram(object,0xc0u)) return;
    --*budget;
    /* The profile's gui_mark_object_dirty is Nikon's CONTAINER child-dirty
     * operation (C1.10 403360d4 / C5.32 4032a030), not a base setter. Calling
     * it on a text/image leaf treats unrelated fields as a child list. Mark
     * this actual base object; recurse only through recognized native classes. */
    ((uint8_t *)object)[0x3cu]=1u;
    uintptr_t callback=*(uintptr_t *)((uint8_t *)object+0x48u);
    uint32_t offset,wrapped;
    if(callback==pb_native_display_profile.gui_draw_body ||
       (!callback && !*(uintptr_t *)((uint8_t *)object+0xb0u))) { offset=0xc8u;wrapped=0u; }
    else if(callback==pb_native_display_profile.compound_draw || callback==pb_native_display_profile.second_compound_draw) {
        offset=0xd8u;wrapped=1u;
    } else if(callback==pb_native_display_profile.row_draw) {
        /* Native row widgets contain cached image/text children, including
         * sidebar icons. Marking only the row cannot repaint those children. */
        offset=(uint32_t)pb_native_display_profile.row_children_offset;wrapped=0u;
    } else return;
    if(!native_ram(object,offset+32u)) return;
    void *list=(uint8_t *)object+offset;
    uint32_t count=FN(native_list_count,uint32_t (*)(void *))(list);
    if(count>256u) return;
    void *cursor=FN(native_list_begin,void *(*)(void *))(list);
    for(uint32_t i=0u;i<count && *budget;++i) {
        void *child=FN(native_list_next,void *(*)(void *,void **))(list,&cursor);
        if(wrapped) {
            if(!native_ram(child,8u)) return;
            child=*(void **)child;
        }
        invalidate(child,depth+1u,budget);
    }
}
/* Native pages share menu surfaces. The category icons belong to an ancestor
 * page, outside the current Fenestra page's object lists. C1.10's own redraw
 * walks the parent at+8 from oldest to newest (403e8828..403e8888). */
static FxResult restore_pages(void *page) {
    void *pages[8];uint32_t count=0u,budget=1024u;
    while(page && count<8u && native_ram(page,96u)) {
        for(uint32_t i=0u;i<count;++i) if(pages[i]==page) return FX_INTEGRITY;
        pages[count++]=page;
        page=*(void **)((uint8_t *)page+8u);
    }
    if(page) return FX_INTEGRITY; /* Reject a malformed/truncated parent chain. */
    while(count) {
        page=pages[--count];
        for(uint32_t offset=24u;offset<=32u;offset+=8u) {
            void *surface=*(void **)((uint8_t *)page+offset);
            if(!native_ram(surface,0x118u)) continue;
            invalidate(surface,0u,&budget);
            if(!*(uintptr_t *)((uint8_t *)surface+0x48u) && !*(uintptr_t *)((uint8_t *)surface+0xb0u)) {
                /* The stock menu root owns children without a draw callback.
                 * The general object dispatcher deliberately skips that root. */
                FN(gui_bind_target,void (*)(void *))(surface);
                (void)FN(gui_draw_body,uint32_t (*)(void *,void *))(surface,0);
            } else (void)FN(native_object_dispatch,uint32_t (*)(void *,void *,void *))(surface,0,0);
        }
    }
    return budget?FX_OK:FX_BUDGET;
}
/* v69: unused pb_native_menu_restore removed (no callers in pb-fix37). */
static void describe(FxNativeDisplay *d,void *object,uint32_t depth) {
    if(d->original_object_count>=32u || depth>3u || !native_ram(object,0xc0u)) return;
    for(uint32_t i=0u;i<d->original_object_count;++i)
        if(d->original_objects[i][0]==(uintptr_t)object) return;
    uint64_t *row=d->original_objects[d->original_object_count++];
    row[0]=(uintptr_t)object;
    row[1]=*(uint64_t *)object;
    row[2]=*(uintptr_t *)((uint8_t *)object+0x48u);
    row[3]=*(uintptr_t *)((uint8_t *)object+0xb0u);
    uint32_t offset,wrapped;
    if(row[2]==pb_native_display_profile.gui_draw_body) { offset=0xc8u;wrapped=0u; }
    else if(row[2]==pb_native_display_profile.compound_draw || row[2]==pb_native_display_profile.second_compound_draw) { offset=0xd8u;wrapped=1u; }
    else if(row[2]==pb_native_display_profile.row_draw) { offset=(uint32_t)pb_native_display_profile.row_children_offset;wrapped=0u; }
    else return;
    void *list=(uint8_t *)object+offset;
    uint32_t count=FN(native_list_count,uint32_t (*)(void *))(list);
    if(count>256u) return;
    void *cursor=FN(native_list_begin,void *(*)(void *))(list);
    for(uint32_t i=0u;i<count && d->original_object_count<32u;++i) {
        void *child=FN(native_list_next,void *(*)(void *,void **))(list,&cursor);
        if(wrapped) { if(!native_ram(child,8u)) return;child=*(void **)child; }
        describe(d,child,depth+1u);
    }
}
#include "global_output.h"
FxResult pb_native_display_attach(FxNativeDisplay *d,void *page,const FxDemoScene *scene) {
    if(!d || d->attached || (page && !native_ram(page,96u)) || !scene) return FX_STATE;
    if(!page && !(pb_native_display_capabilities()&FX_SCENE_CAP_GLOBAL))return FX_CAPABILITY;
    lock();
    void *current=FN(native_current_page,void *(*)(void))();
    /* Own a last foreground object. Painting the shared background destroys
     * permanent chrome whose objects are outside the active subpage tree. */
    void *surface;
    d->global_overlay=page?0u:1u;
    if(page) surface=*(void **)((uint8_t *)page+32u);
    else {
        FxNativeView view=pb_native_current_view();
        if(view.id!=pb_native_display_profile.shooting_view_id || view.state!=1u) { unlock();return FX_STATE; }
        d->application=view.address;
        /* The profile names the initialized native foreground root. Its
         * backing allocation can be square: obtain the visible source rect
         * from Nikon's graphics service instead of treating it as LCD size. */
        surface=FN(native_global_surface,void *(*)(void *,uint32_t))
            (0,(uint32_t)pb_native_display_profile.global_surface_index);
    }
    if((page && current!=page) || !native_ram(surface,0x118u)) { unlock();return FX_STATE; }
    if(d->global_overlay) {
        FxResult initialized=pb_output_initialize_global(surface);
        if(initialized!=FX_OK){unlock();return initialized;}
    }
    if(d->global_overlay &&
       (*(uintptr_t *)((uint8_t *)surface+0xb0u)!=pb_native_display_profile.gui_extended_draw_body ||
        !pb_output_valid(surface) ||
        *(uint32_t *)((uint8_t *)surface+0x108u)!=FN(native_graphics_current_device,uint32_t (*)(void))() ||
        *(uint32_t *)((uint8_t *)surface+0x110u)!=FN(native_global_target,uint32_t (*)(uint32_t))
            ((uint32_t)pb_native_display_profile.global_surface_index))) { unlock();return FX_CAPABILITY; }
    if(d->gate && FN(native_menu_find_row_by_id,void *(*)(uint32_t,void *))(0x7fe2u,surface)) {
        unlock();return FX_BUSY; /* Never insert a duplicate native object. */
    }
    d->page=page;d->surface=surface;d->scene=scene;
    void *ancestors[8],*ancestor=page;uint32_t ancestor_count=0u;
    while(ancestor_count<8u && native_ram(ancestor,96u)) {
        ancestors[ancestor_count++]=ancestor;
        ancestor=*(void **)((uint8_t *)ancestor+8u);
    }
    while(ancestor_count) {
        ancestor=ancestors[--ancestor_count];
        describe(d,*(void **)((uint8_t *)ancestor+24u),0u);
        describe(d,*(void **)((uint8_t *)ancestor+32u),0u);
    }
    describe(d,surface,0u);
    memset(d->object,0,sizeof(d->object));
    *(uint32_t *)(void *)d->object=0x7fe2u; /* Separate from every native menu row. */
    *(uintptr_t *)(void *)(d->object+0x40u)=(uintptr_t)surface;
    FN(gui_base_initialize,void (*)(void *))(d->object);
    *(uintptr_t *)(void *)(d->object+0x48u)=(uintptr_t)draw;
    d->object[0x28u]=d->object[0x3cu]=1u;
    bind(d);
    uint32_t size=FN(gui_target_dimensions,uint32_t (*)(void))( );
    d->width=size&65535u;d->height=size>>16;
    if(!d->width || !d->height || d->width>4096u || d->height>4096u) {
        d->error=1u;unlock();return FX_CAPABILITY;
    }
    d->viewport[0]=d->viewport[1]=0u;
    d->viewport[2]=(uint16_t)d->width;d->viewport[3]=(uint16_t)d->height;
    if(d->global_overlay) {
        const uint32_t *target=(const uint32_t *)((const uint8_t *)surface+0x108u);
        memcpy(d->target,target,sizeof(d->target));
        /* Native composition rectangle within the backing allocation.
         * The paired getter at4034d770 describes logical output coordinates;
         * native callers obtain both (40338e70..40338e94). */
        uint32_t valid=FN(native_graphics_backing_rectangle,uint32_t (*)(uint32_t,uint32_t,uint32_t,void *))
            (target[0],target[1],target[2],d->viewport);
        if(!(valid&1u) || d->viewport[0]>=d->viewport[2] || d->viewport[1]>=d->viewport[3] ||
           d->viewport[2]>d->width || d->viewport[3]>d->height) {
            d->error=3u;unlock();return FX_CAPABILITY;
        }
    }
    d->scene=pb_icon32_scene(d,scene);
    uint16_t *rect=(uint16_t *)(void *)(d->object+0x10u);
    rect[0]=rect[1]=0u;rect[2]=(uint16_t)d->width;rect[3]=(uint16_t)d->height;
    /* Same list insertion API used by the original menu. No fixed RAM slot. */
    uint32_t added=FN(gui_object_insert,uint32_t (*)(void *,void *))(surface,d->object);
    d->attached=added&1u;
    if(d->attached && d->global_overlay) {
        d->original_visible=FN(gui_get_visible,uint32_t (*)(void *))(surface)&1u;
        d->target_was_enabled=FN(native_graphics_target_enabled,uint32_t (*)(uint32_t,uint32_t,uint32_t))
            (d->target[0],d->target[1],d->target[2]);
        FN(native_graphics_target_enable,void (*)(uint32_t,uint32_t,uint32_t,uint32_t))
            (d->target[0],d->target[1],d->target[2],1u);
        FN(gui_set_visible,void (*)(void *,uint32_t))(surface,1u);
    }
    unlock();
    return d->attached?FX_OK:FX_BUDGET;
}
FxResult pb_native_display_attach_global(FxNativeDisplay *d,const FxDemoScene *scene) {
    return pb_native_display_attach(d,0,scene);
}
void *pb_native_display_current_page(uint32_t expected_id) {
    lock();void *page=FN(native_current_page,void *(*)(void))();
    if(!native_ram(page,96u) || (*(uint32_t *)page>>16)!=expected_id)page=0;
    unlock();return page;
}
FxResult pb_native_display_present(FxNativeDisplay *d,const FxDemoScene *scene) {
    if(!d || !d->attached) return FX_STATE;
    FxResult r=fx_scene_validate(scene);
    if(r!=FX_OK) return r;
    lock();
    if(!is_current(d)) { unlock();return FX_STATE; }
    d->scene=pb_icon32_scene(d,scene);
    d->object[0x3cu]=1u;
    /* Original extended GUI renderer, under the native GUI mutex.
     * Native callbacks run only after private EL1 execution has returned. */
    uint32_t before=d->callbacks;
    uint32_t rendered=FN(gui_extended_draw_body,uint32_t (*)(void *,void *,void *))(d->surface,0,0);
    if(d->gate && !(atomic_load_explicit(d->gate,memory_order_acquire)&1u))r=FX_STATE;
    else if(!(rendered&1u) || d->callbacks!=before+1u || d->error) r=FX_IO;
    else ++d->frames;
    unlock();
    if(r==FX_OK) {
        /* Native menu callers follow object drawing with this compositor
         * submission (403b6ef0..403b6f20, 4060ad6c..4060ad98). Drawing into a
         * Nikon surface alone does not publish it to the physical LCD path. */
        FN(native_menu_compositor_submit,void (*)(void *,uint32_t,uint32_t))
            ((void *)(uintptr_t)pb_native_display_profile.native_menu_progress,3u,7u);
    }
    return r;
}
void pb_native_display_detach(FxNativeDisplay *d) {
    if(!d || !d->attached) return;
    uint32_t submit=0u;
    lock();
    if(d->attached) {
        /* The caller disabled the epoch gate before entering native GUI
         * exclusion. Unlink FIRST, even if the application already changed.
         * No paint may run while our callback is still native-list reachable. */
        PbRuntime *badge=badge_owner(d);
        uint32_t owns_target=!d->global_overlay || (badge ? icon32_owner(d,&pb_native_display_profile) : is_current(d));
        (void)FN(gui_object_remove,uint32_t (*)(void *,void *))(d->surface,d->object);
        if(FN(native_menu_find_row_by_id,void *(*)(uint32_t,void *))(0x7fe2u,d->surface)==d->object) {
            unlock();return; /* Removal failed: retain every borrowed byte. */
        }
        ++account(d)->unlinks;
        /* Native removal can dirty its parent. Revalidate the complete tuple,
         * viewport and state before touching any graphics state or pixels. */
        uint32_t viewport_current=1;
        if(d->global_overlay) {
            viewport_current=is_current(d);
            owns_target=owns_target && (badge ? icon32_owner(d,&pb_native_display_profile) : viewport_current);
        }
        d->attached=0u;
        if(d->global_overlay && !owns_target) {
            if(badge)badge->badge_backing=0;
            ++account(d)->skipped_owner;
            unlock();return;
        }
        if(d->global_overlay && badge) {
            uint32_t previously_painted=badge->badge_backing!=0;
            uint32_t painted=icon32_paint(d,&pb_native_display_profile,1,&badge->badge_backing);
            badge->badge_backing=0;
            uint32_t empty=!FN(native_list_count,uint32_t (*)(void *))((uint8_t *)d->surface+0xc8u);
            if(empty && (painted==1u || (!previously_painted && viewport_current))) {
                FN(gui_set_visible,void (*)(void *,uint32_t))(d->surface,d->original_visible);
                FN(native_graphics_target_enable,void (*)(uint32_t,uint32_t,uint32_t,uint32_t))
                    (d->target[0],d->target[1],d->target[2],d->target_was_enabled);
            }
            unlock();
            if(viewport_current && (empty || painted==1u))FN(native_menu_compositor_submit,void (*)(void *,uint32_t,uint32_t))
                ((void *)(uintptr_t)pb_native_display_profile.native_menu_progress,3u,7u);
            return;
        }
        bind(d);
        const uint16_t rect[4]={0u,0u,(uint16_t)d->width,(uint16_t)d->height};
        const uint32_t size=d->width|(d->height<<16);
        if(d->global_overlay) {
            /* Establish this private target through Nikon's graphics service,
             * then clear its entire allocation to transparent. Restore all VG
             * state before Nikon's retained reserved-root objects redraw. */
            if(d->width && d->height) {
                const struct { uint32_t type,reserved;uint64_t color; } brush={2u,0u,255u};
                FN(native_constant_paint_rectangle,void (*)(const uint16_t *,const uint32_t *,const void *,void *))
                    (rect,&size,&brush,0);
                ++d->rectangles;
            }
            FN(native_graphics_acquire,void (*)(void))();
            uint32_t scissor=FN(vgGeti,uint32_t (*)(uint32_t))(0x1131u);
            uint32_t old_clear[4],transparent[4]={0u,0u,0u,0u};
            FN(vgGetfv,void (*)(uint32_t,int32_t,void *))(0x1121u,4,old_clear);
            FN(vgSeti,void (*)(uint32_t,int32_t))(0x1131u,0);
            FN(vgSetfv,void (*)(uint32_t,int32_t,const void *))(0x1121u,4,transparent);
            FN(vgClear,void (*)(int32_t,int32_t,int32_t,int32_t))
                (0,0,(int32_t)d->width,(int32_t)d->height);
            FN(vgSetfv,void (*)(uint32_t,int32_t,const void *))(0x1121u,4,old_clear);
            FN(vgSeti,void (*)(uint32_t,int32_t))(0x1131u,(int32_t)scissor);
            if(FN(vgGetError,uint32_t (*)(void))()) d->error=4u;
            FN(native_graphics_release,void (*)(void))();
            uint32_t budget=1024u;
            invalidate(d->surface,0u,&budget);
            (void)FN(gui_extended_draw_body,uint32_t (*)(void *,void *,void *))(d->surface,0,0);
            FN(gui_set_visible,void (*)(void *,uint32_t))(d->surface,d->original_visible);
            FN(native_graphics_target_enable,void (*)(uint32_t,uint32_t,uint32_t,uint32_t))
                (d->target[0],d->target[1],d->target[2],d->target_was_enabled);
            /* The photo/chrome targets remain Nikon-owned. Never walk their
             * cached parent pages or reenter a playback state callback here. */
        } else {
            FN(native_transparent_clear_rectangle,void (*)(const uint16_t *,const uint32_t *,void *))(rect,&size,0);
            void *page=FN(native_current_page,void *(*)(void))();
            restore_pages(page);
        }
        ++d->restores;submit=1u;
    }
    unlock();
    if(submit)FN(native_menu_compositor_submit,void (*)(void *,uint32_t,uint32_t))
        ((void *)(uintptr_t)pb_native_display_profile.native_menu_progress,3u,7u);
}

/* This instance is mutated on the original playback UI owner. Drawing borrows the
 * retained scene only under Nikon GUI exclusion; hide the epoch gate before
 * changing or releasing any scene storage. */
FxNativeDisplay *pb_display_state(PbNativeDisplay *p) { return &p->display; }
uint32_t pb_display_ready(void) { return pb_native_display_global_ready(); }
uint32_t pb_display_is_current(const PbNativeDisplay *p) { return pb_native_display_is_current(&p->display); }
FxResult pb_display_attach(PbNativeDisplay *p,const FxDemoScene *scene,_Atomic uint64_t *gate) {
    if(!p||!scene||!gate)return FX_ARGUMENT;
    FxResult valid=fx_scene_validate(scene);if(valid!=FX_OK)return valid;
    FxNativeDisplay *d=&p->display;
    if(d->attached)return FX_STATE;
    memset(d,0,sizeof(*d));
    d->exact_colors=1u;d->gate=gate;
    return pb_native_display_attach_global(d,scene);
}
FxResult pb_display_present(PbNativeDisplay *p,const FxDemoScene *scene) {
    return pb_native_display_present(&p->display,scene);
}
void pb_display_detach(PbNativeDisplay *p) { pb_native_display_detach(&p->display); }
