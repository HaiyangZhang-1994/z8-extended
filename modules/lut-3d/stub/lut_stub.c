/* SPDX-License-Identifier: GPL-3.0-only
 * Scalar stub and shared boot worker for modules/lut-3d when built with --disable lut-3d
 * (e.g. --profile core-no-lut).
 *
 * Preserves full core/layer0 WYSIWYG preview (3-Style Optical HDF + Dynamic Zf Grain)
 * and Live Photo reverse sharing while leaving Photo Shooting Menu Row 47 unmodified.
 *
 * Strictly freestanding scalar C11 (-mgeneral-regs-only), zero .data/.bss.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "v71r7_lut_abi.h"
#include "lut_runtime.h"
#include "neon_sentinel.h"

/* --- Shared copy, anchor init & NEON sentinel helpers needed by core/layer0 --- */

#ifndef V71R7_HOST_TEST
void v71r7_anchor_init_once(void)
{
    V71r7DramAnchor *a = v71r7_anchor();
    for (unsigned spin = 0u; spin < 4096u; ++spin) {
        uint32_t m = __atomic_load_n(&a->magic, __ATOMIC_ACQUIRE);
        if (m == V71R7_ANCHOR_MAGIC) {
            return;
        }
        if (m == V71R7_ANCHOR_INIT_MAGIC) {
#ifdef __aarch64__
            __asm__ volatile("yield" ::: "memory");
#endif
            continue;
        }
        uint32_t exp = m;
        if (__atomic_compare_exchange_n(&a->magic, &exp, V71R7_ANCHOR_INIT_MAGIC, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            volatile uint32_t *w = (volatile uint32_t *)a;
            for (unsigned i = 1u; i < sizeof(*a) / 4u; ++i) {
                w[i] = 0u;
            }
            if (m != 0u) {
                __atomic_store_n(&v71r7_io_gate()->state, 0u, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&a->magic, V71R7_ANCHOR_MAGIC, __ATOMIC_RELEASE);
            return;
        }
    }
}
#endif

void v71r7_copy_plane_smp(uint8_t *dst, const uint8_t *src,
                          uint32_t width, uint32_t rows,
                          int do_dc_ivac, int use_smp)
{
    (void)do_dc_ivac;
    (void)use_smp;
    if (!dst || !src || width == 0u || rows == 0u) return;
    memcpy(dst, src, (size_t)width * (size_t)rows);
}

unsigned v71r7_neon_sentinel_hw_probe(int32_t (*delay)(uint32_t))
{
    (void)delay;
    /* Scalar-safe pass when cube_frame_neon.c is not linked. */
    return 0u;
}

V71r7SmpPool *v71r7_lut_core_smp_pool(void)
{
    /* No LUT heap context allocated in no-LUT builds; smp.c executes inline. */
    return NULL;
}

V71r7SmpPool *v71r7_lut_core_smp_pool_peek(void)
{
    return NULL;
}

/* --- Disabled 3D LUT runtime stubs --- */

int v71r7_lut_prepare_from_buffer(const uint8_t *buf, uint32_t bytes, const char *path,
                                  uint32_t generation, FxZ8LutProgress *prog_out)
{
    (void)buf; (void)bytes; (void)path; (void)generation;
    if (prog_out) memset(prog_out, 0, sizeof(*prog_out));
    return -1;
}

void *v71r7_lut_stream_begin(uint32_t generation, FxZ8LutProgress *prog_out)
{
    (void)generation;
    if (prog_out) memset(prog_out, 0, sizeof(*prog_out));
    return NULL;
}

int v71r7_lut_stream_feed(void *stream_handle, const uint8_t *chunk, uint32_t bytes,
                          FxZ8LutProgress *prog_out)
{
    (void)stream_handle; (void)chunk; (void)bytes; (void)prog_out;
    return -1;
}

int v71r7_lut_stream_commit(void *stream_handle, const char *path, uint32_t generation,
                            FxZ8LutProgress *prog_out)
{
    (void)stream_handle; (void)path; (void)generation; (void)prog_out;
    return -1;
}

void v71r7_lut_stream_abort(void *stream_handle)
{
    (void)stream_handle;
}

void v71r7_lut_clear_active(void)
{
}

int v71r7_lut_is_active(uint32_t *gen_out, int *is_1d_separable_out)
{
    if (gen_out) *gen_out = 0u;
    if (is_1d_separable_out) *is_1d_separable_out = 0;
    return 0;
}

int v71r7_lut_is_active_for(uint32_t stage_bit, uint32_t *gen_out, int *is_1d_separable_out)
{
    (void)stage_bit;
    if (gen_out) *gen_out = 0u;
    if (is_1d_separable_out) *is_1d_separable_out = 0;
    return 0;
}

int v71r7_lut_get_active_curves(uint16_t curves_out[3][256], uint8_t source_out[3],
                                uint32_t *gen_out)
{
    (void)curves_out; (void)source_out;
    if (gen_out) *gen_out = 0u;
    return 0;
}

int v71r7_lut_get_active_path(char path_out[FX_Z8_LUT_PATH_BYTES])
{
    if (path_out) path_out[0] = '\0';
    return 0;
}

void v71r7_lut_bind_xm6(struct z8_xm6_bridge *bridge, uint8_t xm6_mode)
{
    (void)bridge; (void)xm6_mode;
}

int v71r7_lut_apply_still_nv16(uint8_t *y, uint8_t *uv, uint32_t width, uint32_t height,
                               uint32_t y_stride, uint32_t uv_stride,
                               uint32_t *cache_words_4mib, uint32_t *cache_gen_inout)
{
    (void)y; (void)uv; (void)width; (void)height;
    (void)y_stride; (void)uv_stride; (void)cache_words_4mib; (void)cache_gen_inout;
    return 0;
}

int v71r7_lut_apply_still_nv16_oop(const uint8_t *src_y, const uint8_t *src_uv,
                                   uint64_t src_y_dma, uint64_t src_uv_dma,
                                   uint8_t *dst_y, uint8_t *dst_uv,
                                   uint64_t dst_y_dma, uint64_t dst_uv_dma,
                                   uint32_t width, uint32_t height,
                                   uint32_t y_stride, uint32_t uv_stride,
                                   uint32_t *cache_words_4mib, uint32_t *cache_gen_inout)
{
    (void)src_y; (void)src_uv; (void)src_y_dma; (void)src_uv_dma;
    (void)dst_y; (void)dst_uv; (void)dst_y_dma; (void)dst_uv_dma;
    (void)width; (void)height; (void)y_stride; (void)uv_stride;
    (void)cache_words_4mib; (void)cache_gen_inout;
    return 0;
}

int v71r7_lut_build_direct_4mib_rows(uint32_t *table_4mib, uint32_t expected_gen,
                                     uint32_t first_cr, uint32_t end_cr, int use_smp)
{
    (void)table_4mib; (void)expected_gen; (void)first_cr; (void)end_cr; (void)use_smp;
    return 0;
}

int v71r7_lut_apply_nv12(uint8_t *y, uint8_t *uv, uint32_t width, uint32_t height,
                         uint32_t y_stride, uint32_t uv_stride,
                         uint32_t *cache_words_4mib, uint32_t *cache_gen_inout,
                         int use_smp)
{
    (void)y; (void)uv; (void)width; (void)height; (void)y_stride; (void)uv_stride;
    (void)cache_words_4mib; (void)cache_gen_inout; (void)use_smp;
    return 0;
}

int v71r7_lut_apply_nv12_rows(uint8_t *y, uint8_t *uv,
                              uint32_t width, uint32_t height,
                              uint32_t y_stride, uint32_t uv_stride,
                              uint32_t *cache_4mib, uint32_t *cache_gen_inout,
                              uint32_t first_row, uint32_t end_row,
                              int use_smp)
{
    (void)y; (void)uv; (void)width; (void)height; (void)y_stride; (void)uv_stride;
    (void)cache_4mib; (void)cache_gen_inout; (void)first_row; (void)end_row; (void)use_smp;
    return 0;
}

int v71r7_lut_apply_nv12_baked(uint8_t *y, uint8_t *uv, uint32_t width, uint32_t height,
                               uint32_t y_stride, uint32_t uv_stride,
                               uint32_t *baked_table_528k, uint32_t *baked_gen_inout,
                               int use_smp)
{
    (void)y; (void)uv; (void)width; (void)height; (void)y_stride; (void)uv_stride;
    (void)baked_table_528k; (void)baked_gen_inout; (void)use_smp;
    return 0;
}

void v71r7_lut_runtime_get_stats(V71r7LutRuntimeStats *out)
{
    if (out) memset(out, 0, sizeof(*out));
}

#ifdef V71R7_HOST_TEST
void v71r7_lut_runtime_shutdown_for_test(void)
{
}
#endif

/* --- Disabled Photo Menu Row 47 & LUT IPC stubs --- */

/* The extension boot probe and preview pump must run even without the
 * optional browser. Keep the anchor sentinel opaque to menu consumers. */
#ifndef V71R7_HOST_TEST
#define FN(address, type) ((type)(uintptr_t)UINT64_C(address))
#define ROM_HEAP_ALLOC  FN(0x40d2c408, void *(*)(uint32_t, uint32_t))
#define ROM_HEAP_FREE   FN(0x40d2c448, void (*)(void *))
#define ROM_CRE_TSK     FN(0x40185064, int32_t (*)(const void *))
#define ROM_STA_TSK     FN(0x401855e0, int32_t (*)(int32_t))
#define ROM_DLY_TSK     FN(0x40187b00, int32_t (*)(uint32_t))

typedef struct {
    uint32_t  attributes;
    uint32_t  reserved;
    uintptr_t context;
    uintptr_t entry;
    uint32_t  priority;
    uint32_t  reserved2;
    uint64_t  stack_bytes;
    uintptr_t stack;
    uint32_t  processor;
    uint32_t  affinity;
} PhotoRtosTaskRecord;
_Static_assert(sizeof(PhotoRtosTaskRecord) == 56u, "C3.11 task ABI");
_Static_assert(offsetof(PhotoRtosTaskRecord, processor) == 48u, "processor ABI");

extern void v71nf_ext_cfg_worker_step(void);

static void layer0_task(void *unused)
{
    (void)unused;
    uint64_t last = 0;
    for (;;) {
        v71nf_ext_cfg_worker_step();
        uint32_t delay = 20u;
        if (!v71r7_standby_quiesced() && fx_z8_lut_io_epoch(v71r7_io_gate())) {
            uint64_t now;
            __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(now));
            if (!last || now - last >= 100u * FX_Z8_TICKS_PER_MS) {
                last = now;
                (void)v71r7_watchdog_poll(now);
            }
            (void)v71r7_layer0_worker_step();
            if (__atomic_load_n(&v71r7_anchor()->flags, __ATOMIC_ACQUIRE) &
                V71R7_ANCHOR_FLAG_WYSIWYG_ACTIVE) delay = 2u;
        }
        (void)ROM_DLY_TSK(delay);
    }
}
#endif

void v71r7_photo_menu_boot_once(void)
{
#ifndef V71R7_HOST_TEST
    v71r7_anchor_init_once();
    V71r7DramAnchor *a = v71r7_anchor();
    void *expected = NULL;
    if (__atomic_load_n(&a->magic, __ATOMIC_ACQUIRE) != V71R7_ANCHOR_MAGIC ||
        !__atomic_compare_exchange_n(&a->menu_ctx, &expected, (void *)(uintptr_t)1u,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    enum { STACK_BYTES = 32768u };
    void *raw = ROM_HEAP_ALLOC(STACK_BYTES + 16u, 0u);
    if (raw) {
        v71r7_flight_init();
        if (!fx_z8_lut_io_epoch(v71r7_io_gate())) fx_z8_lut_io_reopen(v71r7_io_gate(), 0);
        (void)v71r7_layer0_init();
        PhotoRtosTaskRecord rec = {
            .entry = (uintptr_t)layer0_task, .priority = 30u,
            .stack_bytes = STACK_BYTES, .stack = ((uintptr_t)raw + 15u) & ~(uintptr_t)15u,
            .processor = 3u, .affinity = 4u,
        };
        int32_t id = ROM_CRE_TSK(&rec);
        if (id > 0) {
            /* The RTOS owns the stack once created, including on start error. */
            (void)ROM_STA_TSK(id);
            return;
        }
        ROM_HEAP_FREE(raw);
    }
    __atomic_store_n(&a->menu_ctx, NULL, __ATOMIC_RELEASE);
#endif
}

int v71r7_photo_menu_resolve_text(uint32_t text_id, uint16_t *dst_utf16, uint32_t max_chars)
{
    (void)text_id; (void)dst_utf16; (void)max_chars;
    return 0;
}

int v71r7_photo_menu_lookup_text(int32_t language, uint32_t text_id,
                                 const uint16_t **text_out, uint32_t *bytes_out)
{
    (void)language; (void)text_id;
    if (text_out) *text_out = NULL;
    if (bytes_out) *bytes_out = 0u;
    return 0;
}

void v71r7_photo_menu_on_card_change(void)
{
}

void photo_worker_shutdown(void)
{
#ifndef V71R7_HOST_TEST
    fx_z8_lut_io_close(v71r7_io_gate(), 1);
#endif
}

int v71r7_lut_ipc_service_call(uint32_t op, const void *req, uint32_t req_bytes,
                               void *resp, uint32_t *resp_bytes)
{
    (void)op; (void)req; (void)req_bytes;
    if (op == 1u /* GET_STATE */ && resp && resp_bytes && *resp_bytes >= sizeof(V71r7LutIpcState)) {
        memset(resp, 0, sizeof(V71r7LutIpcState));
        *resp_bytes = (uint32_t)sizeof(V71r7LutIpcState);
        return 0;
    }
    if (resp_bytes) *resp_bytes = 0u;
    return -1;
}
