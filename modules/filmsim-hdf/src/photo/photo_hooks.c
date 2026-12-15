/* SPDX-License-Identifier: MIT
 * Unified Dual-Path Photo Hook Callbacks for Nikon Z8 C 4.71 ('HDA1' + 'NFSP' Coexistence).
 *
 * Deterministic zero-conflict, zero-double-grading dispatch across 25 stock callsites:
 *   - 8-bit JPEG only (any raw_apply)           -> Async HDA1 (0 ms wait, 0 ms PB freeze; NFSP skips)
 *   - 8-bit RAW + JPEG, raw_apply == OFF        -> Async HDA1 on .JPG (.NEF untouched; NFSP skips)
 *   - RAW only, raw_apply == OFF (& LUT off)    -> Both skip (0 B alloc, 0 overhead)
 *   - RAW only, raw_apply != OFF (or LUT on)    -> NFSP (.NEF Job 2 preview + err 85 single-retry)
 *   - 8-bit RAW + JPEG, raw_apply != OFF        -> NFSP (single-pass Job 1 .JPG + Job 2 .NEF; HDA1 skips)
 *   - 10-bit HEIF/HIF (metadata+0x2fc == 1)     -> NFSP HIF10 directly at resize entry
 *     (both HIF-only and RAW+HIF)                  (dormant HDA1 pool released; HDA1 never claims .HIF!)
 *   - Auto Image Review (2 scaler hooks)        -> Strict 0 ms non-blocking READY-only NFSP policy
 *
 * Freestanding C11, scalar-only (-mgeneral-regs-only), zero .data/.bss.
 */
#include "z8_native_filmsim_photo.h"
#include "z8_hdf_async.h"
#include "filmsim_runtime.h"
#include <string.h>

#ifndef FILMSIM_PHOTO_TIMEOUT_US
#define FILMSIM_PHOTO_TIMEOUT_US UINT64_C(4000000)
#endif

#define FN(a, t) ((t)(uintptr_t)UINT64_C(a))

#ifdef FILMSIM_HOST_TEST
extern uint64_t filmsim_host_jpeg_engine(uint64_t engine, void *params);
#define Z8_NP_CALL_JPEG_ENGINE(eng, p) filmsim_host_jpeg_engine((eng), (p))
__attribute__((weak)) struct z8_hdf_async_engine *filmsim_runtime_async_hdf(void) { return 0; }
__attribute__((weak)) int filmsim_runtime_still_lut_active(void) { return 0; }
__attribute__((weak)) uint64_t filmsim_host_wait64(uint64_t o, uint32_t ev, uint64_t out, uint32_t to)
{ (void)o; (void)ev; (void)out; (void)to; return 1u; }
__attribute__((weak)) uint64_t filmsim_host_wait54(uint64_t o, uint32_t ev, uint64_t out, uint32_t to)
{ (void)o; (void)ev; (void)out; (void)to; return 1u; }
__attribute__((weak)) uint64_t filmsim_host_thumb_resize(uint64_t params)
{ (void)params; return 1u; }
__attribute__((weak)) uint64_t filmsim_host_review_scaler(void *params)
{ (void)params; return 1u; }
__attribute__((weak)) void filmsim_host_hevc_start(void *params, uint64_t cb)
{ (void)params; (void)cb; }
__attribute__((weak)) void filmsim_host_hevc_finish(void *params)
{ (void)params; }
__attribute__((weak)) uint64_t filmsim_host_hevc_sync(void *params)
{ (void)params; return 1u; }
static inline void z8_np_sleep_1ms(struct z8_native_filmsim_photo *p)
{
    if (p && p->ops.yield) {
        p->ops.yield(p->ops.context);
    }
}
#define Z8_NP_CALL_WAIT64(o, ev, out, to) filmsim_host_wait64((o), (ev), (out), (to))
#define Z8_NP_CALL_WAIT54(o, ev, out, to) filmsim_host_wait54((o), (ev), (out), (to))
#define Z8_NP_CALL_THUMB_RESIZE(params)   filmsim_host_thumb_resize((params))
#define Z8_NP_CALL_REVIEW_SCALER(params)  filmsim_host_review_scaler((params))
#define Z8_NP_CALL_HEVC_START(p, cb)      filmsim_host_hevc_start((p), (cb))
#define Z8_NP_CALL_HEVC_FINISH(p)         filmsim_host_hevc_finish((p))
#define Z8_NP_CALL_HEVC_SYNC(p)           filmsim_host_hevc_sync((p))
#define Z8_NP_SLEEP_1MS(p)                z8_np_sleep_1ms((p))
#else
#define Z8_NP_CALL_JPEG_ENGINE(eng, p) \
    FN(0x40e82090, uint64_t (*)(uint64_t, void *))((eng), (p))
#define Z8_NP_CALL_WAIT64(o, ev, out, to) \
    FN(0x40d2bd64, uint64_t (*)(uint64_t, uint32_t, uint64_t, uint32_t))((o), (ev), (out), (to))
#define Z8_NP_CALL_WAIT54(o, ev, out, to) \
    FN(0x40d2be54, uint64_t (*)(uint64_t, uint32_t, uint64_t, uint32_t))((o), (ev), (out), (to))
#define Z8_NP_CALL_THUMB_RESIZE(params) \
    FN(0x40e85c54, uint64_t (*)(uint64_t))((params))
#define Z8_NP_CALL_REVIEW_SCALER(params) \
    FN(0x40e85c54, uint64_t (*)(void *))((params))
#define Z8_NP_CALL_HEVC_START(p, cb) \
    FN(0x40e81dcc, void (*)(void *, uint64_t))((p), (cb))
#define Z8_NP_CALL_HEVC_FINISH(p) \
    FN(0x40e81d78, void (*)(void *))((p))
#define Z8_NP_CALL_HEVC_SYNC(p) \
    FN(0x40e81b60, uint64_t (*)(void *))((p))
#define Z8_NP_SLEEP_1MS(p) \
    ((void)(p), (void)FN(0x40187b00, int (*)(uint32_t))(1))
#endif

#if defined(__aarch64__) && defined(__ELF__) && !defined(FILMSIM_HOST_TEST) && !defined(V71R7_HOST_TEST)
#define Z8_NP_COLD_SECT __attribute__((section(".r463_ext")))
#else
#define Z8_NP_COLD_SECT
#endif

extern uint64_t z8_np_original_resize(uint64_t);
extern uint64_t z8_np_original_thumbnail(uint64_t);
extern uint64_t z8_np_original_cleanup(uint64_t);
extern void live_exposure_confirm_notify(void);

Z8_NP_COLD_SECT
static int z8_np_probe_meta(const struct z8_native_filmsim_photo *s0,
                            const Z8HdfAsyncEngine *eng,
                            uint64_t ctx, uint32_t *quality_out,
                            uint32_t *container_out)
{
    z8_photo_read_fn rd = 0;
    void *rd_ctx = 0;
    if (eng && eng->ops.read_ram) {
        rd = eng->ops.read_ram;
        rd_ctx = eng->ops.ctx;
    } else if (s0 && s0->ops.read) {
        rd = s0->ops.read;
        rd_ctx = s0->ops.context;
    }
    if (!rd || !ctx || !quality_out || !container_out) {
        return 0;
    }
    uint64_t outer = 0u, metadata = 0u;
    uint32_t q = 0u, cont = 0u;
    if (!rd(rd_ctx, ctx + 0x18u, &outer, 8u) || !outer ||
        !rd(rd_ctx, outer + 0x790u, &metadata, 8u) || !metadata ||
        !rd(rd_ctx, metadata + 0x294u, &q, 4u) ||
        !rd(rd_ctx, metadata + 0x2fcu, &cont, 4u)) {
        return 0;
    }
    *quality_out = q;
    *container_out = cont;
    return 1;
}

Z8_NP_COLD_SECT
static void z8_np_begin_nfsp(struct z8_native_filmsim_photo *s0,
                             struct z8_native_filmsim_photo *s1,
                             uint64_t ctx, const Z8FilmSimConfig *cfg, uint32_t seq)
{
    struct z8_native_filmsim_photo *chosen = 0;
    int begun = 0;
    int tried_s0 = 0;
    if (s0 && __atomic_load_n(&s0->phase, __ATOMIC_ACQUIRE) == Z8_NFSP_IDLE) {
        tried_s0 = 1;
        begun = z8_nfsp_begin(s0, ctx, cfg, seq);
        if (begun) {
            chosen = s0;
        }
    }
    if (!begun && s1 && __atomic_load_n(&s1->phase, __ATOMIC_ACQUIRE) == Z8_NFSP_IDLE) {
        begun = z8_nfsp_begin(s1, ctx, cfg, seq);
        if (begun) {
            chosen = s1;
        }
    }
    if (begun && chosen) {
        Z8FilmSimConfig check;
        if (!filmsim_runtime_photo_config(&check, 0)) {
            z8_nfsp_cancel(chosen);
        }
    } else if (!tried_s0 && s0) {
        __atomic_fetch_add(&s0->photos_bypassed, 1u, __ATOMIC_RELAXED);
    }
}

Z8_NP_COLD_SECT
static void z8_np_wait_nfsp(struct z8_native_filmsim_photo *s0,
                            struct z8_native_filmsim_photo *s1,
                            struct z8_native_filmsim_photo *p,
                            uint64_t g, uint64_t start_us)
{
    while (!z8_nfsp_poll_generation(p, g)) {
        uint64_t elapsed = filmsim_runtime_time_us() - start_us;
        if (__atomic_load_n(&p->phase, __ATOMIC_ACQUIRE) == Z8_NFSP_PENDING) {
            struct z8_native_filmsim_photo *other = (p == s0) ? s1 : s0;
            int blocked = elapsed >= UINT64_C(100000) && other &&
                __atomic_load_n(&other->phase, __ATOMIC_ACQUIRE) == Z8_NFSP_READY;
            uint32_t play = filmsim_play_sequence();
            if ((blocked || play) && z8_nfsp_yield_pending_hdf(p, g, play, blocked)) {
                break;
            }
        }
        if (elapsed >= FILMSIM_PHOTO_TIMEOUT_US) {
            z8_nfsp_timeout_generation(p, g);
        }
        Z8_NP_SLEEP_1MS(p);
    }
}

uint64_t z8_np_hook_resize(uint64_t ctx)
{
    live_exposure_confirm_notify();
    Z8HdfAsyncEngine *eng = filmsim_runtime_async_hdf();
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    Z8FilmSimConfig cfg;
    uint32_t seq = 0u;
    int active = filmsim_runtime_photo_config(&cfg, &seq);
    int want_lut = filmsim_runtime_still_lut_active();
    int want_hdf = active && z8_filmsim_cfg_needs_hdf(&cfg);
    int want_grain = active && z8_filmsim_cfg_needs_grain(&cfg);

    uint32_t quality = 3u, container = 0u;
    int m_ok = z8_np_probe_meta(s0, eng, ctx, &quality, &container);

    if (!active && !want_lut) {
        if (eng) {
            if (m_ok && (container == 1u || quality == 1u)) {
                z8_hdf_async_release_if_dormant(eng);
            } else {
                z8_hdf_async_on_resize(eng, ctx, 0, seq, 0, 0, 0);
            }
        } else if (s0) {
            __atomic_fetch_add(&s0->photos_bypassed, 1u, __ATOMIC_RELAXED);
        }
        return z8_np_original_resize(ctx);
    }

    /* ROM-proved C 3.11 resize-entry routing via already-valid metadata = *(outer + 0x790):
     *   - container == 1 (metadata+0x2fc, HIF10: HIF-only & RAW+HIF) -> NFSP only
     *   - quality == 1 (metadata+0x294, RAW-only)                    -> NFSP only (0 B if OFF)
     *   - quality == 0 (RAW+JPEG) && cfg.raw_apply != OFF            -> NFSP only (Job1+Job2)
     *   - Otherwise (8-bit JPEG-only, or RAW+JPEG with raw_apply==0) -> Async HDA1 only! */
    int route_nfsp = 0;
    if (!eng) {
        route_nfsp = 1;
    } else if (m_ok && (container == 1u || quality == 1u ||
                        (quality == 0u && cfg.raw_apply != Z8_RAW_APPLY_OFF))) {
        route_nfsp = 1;
    }

    if (route_nfsp) {
        if (eng) {
            /* Free dormant 27-granule HDA1 pool so Class 0x24 Playback carve keeps >=84g free.
             * NEVER call z8_hdf_async_on_resize() for NFSP shots (prevents ticket_ceiling clamp!). */
            z8_hdf_async_release_if_dormant(eng);
        }
        if (m_ok && quality == 1u && container != 1u && !want_lut) {
            int raw_hdf = (cfg.raw_apply >= Z8_RAW_APPLY_HDF_ONLY) && want_hdf;
            int raw_grain = (cfg.raw_apply == Z8_RAW_APPLY_HDF_GRAIN) && want_grain;
            if (!raw_hdf && !raw_grain) {
                /* RAW-only with raw_apply OFF (or HDF-only when only Grain active): 0 B alloc! */
                if (s0) {
                    __atomic_fetch_add(&s0->photos_bypassed, 1u, __ATOMIC_RELAXED);
                }
                return z8_np_original_resize(ctx);
            }
        }
        if (s0 || s1) {
            z8_np_begin_nfsp(s0, s1, ctx, &cfg, seq);
        }
    } else {
        z8_hdf_async_on_resize(eng, ctx, &cfg, seq, want_lut, want_hdf, want_grain);
    }
    return z8_np_original_resize(ctx);
}

uint64_t z8_np_hook_thumbnail(uint64_t ctx)
{
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    struct z8_native_filmsim_photo *p = s0;
    uint64_t g = z8_nfsp_context_generation(s0, ctx);
    if (!g && s1) {
        g = z8_nfsp_context_generation(s1, ctx);
        if (g) {
            p = s1;
        }
    }
    uint64_t result = z8_np_original_thumbnail(ctx);
    if (result) {
        return result;
    }
    if (p && g) {
        uint64_t start_us = filmsim_runtime_time_us();
        if (z8_nfsp_prepare_generation(p, ctx, g, start_us, FILMSIM_PHOTO_TIMEOUT_US)) {
            z8_np_wait_nfsp(s0, s1, p, g, start_us);
        }
        return result;
    }
    Z8HdfAsyncEngine *eng = filmsim_runtime_async_hdf();
    if (eng) {
        /* Strictly non-blocking NV16 snapshot enqueue for 8-bit JPEG / RAW+JPEG (raw_apply==0). */
        (void)z8_hdf_async_on_thumbnail(eng, ctx);
    }
    return result;
}

uint64_t z8_np_hook_cleanup(uint64_t outer)
{
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    struct z8_native_filmsim_photo *p = 0;
    uint64_t g = 0u;
    if (s0 && s0->outer == outer) {
        g = z8_nfsp_cleanup_begin(s0, outer);
        if (g) {
            p = s0;
        }
    } else if (s1 && s1->outer == outer) {
        g = z8_nfsp_cleanup_begin(s1, outer);
        if (g) {
            p = s1;
        }
    }
    if (!g) {
        g = z8_nfsp_cleanup_begin(s0, outer);
        if (g) {
            p = s0;
        } else {
            g = z8_nfsp_cleanup_begin(s1, outer);
            if (g) {
                p = s1;
            }
        }
    }
    while (p && !z8_nfsp_cleanup_poll(p, g)) {
        Z8_NP_SLEEP_1MS(p);
    }
    Z8HdfAsyncEngine *eng = filmsim_runtime_async_hdf();
    if (eng) {
        /* Strictly non-blocking HDA1 cleanup notification (no-op if shot belonged to NFSP). */
        z8_hdf_async_on_cleanup(eng, outer);
    }
    uint64_t result = z8_np_original_cleanup(outer);
    if (p) {
        z8_nfsp_cleanup_end(p, g);
    }
    return result;
}

uint64_t z8_np_hook_wait64(uint64_t event_obj, uint32_t event, uint64_t output,
                           uint32_t timeout, uint64_t outer)
{
    uint64_t result = Z8_NP_CALL_WAIT64(event_obj, event, output, timeout);
    z8_nfsp_wait_return(filmsim_runtime_photo_slot(0u), outer, event, result);
    z8_nfsp_wait_return(filmsim_runtime_photo_slot(1u), outer, event, result);
    Z8HdfAsyncEngine *eng = filmsim_runtime_async_hdf();
    if (eng) {
        z8_hdf_async_on_wait(eng, outer, event, result);
    }
    return result;
}

uint64_t z8_np_hook_wait54(uint64_t event_obj, uint32_t event, uint64_t output,
                           uint32_t timeout, uint64_t outer)
{
    uint64_t result = Z8_NP_CALL_WAIT54(event_obj, event, output, timeout);
    z8_nfsp_wait_return(filmsim_runtime_photo_slot(0u), outer, event, result);
    z8_nfsp_wait_return(filmsim_runtime_photo_slot(1u), outer, event, result);
    Z8HdfAsyncEngine *eng = filmsim_runtime_async_hdf();
    if (eng) {
        z8_hdf_async_on_wait(eng, outer, event, result);
    }
    return result;
}

uint64_t z8_np_hook_thumbnail_resize(uint64_t params, uint64_t outer)
{
    uint64_t result = Z8_NP_CALL_THUMB_RESIZE(params);
    z8_nfsp_thumbnail_return(filmsim_runtime_photo_slot(0u), outer, result);
    z8_nfsp_thumbnail_return(filmsim_runtime_photo_slot(1u), outer, result);
    Z8HdfAsyncEngine *eng = filmsim_runtime_async_hdf();
    if (eng) {
        z8_hdf_async_on_thumbnail_resize(eng, outer, result);
    }
    return result;
}

uint64_t z8_np_hook_engine_ex(uint64_t engine, void *params, uint64_t outer,
                              uint32_t engine_slot)
{
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    struct z8_native_filmsim_photo *owner = 0;
    _Alignas(16) uint8_t local[0x50], descriptor[0x28];
    int swapped = z8_nfsp_engine_begin_ex(s0, outer, params, local, descriptor, engine_slot);
    if (swapped) {
        owner = s0;
    } else if (s1) {
        swapped = z8_nfsp_engine_begin_ex(s1, outer, params, local, descriptor, engine_slot);
        if (swapped) {
            owner = s1;
        }
    }

    Z8HdfAsyncEngine *eng = (!swapped) ? filmsim_runtime_async_hdf() : 0;
    _Alignas(16) uint8_t pre_params[0x50];
    int want_hda_cap = (eng != 0 && params != 0 && engine_slot != Z8_NFSP_SLOT_NEF_PREVIEW);
    if (want_hda_cap) {
        memcpy(pre_params, params, sizeof(pre_params));
    }

    int job2_retry_guard = (swapped && owner && engine_slot == Z8_NFSP_SLOT_NEF_PREVIEW);
    uint8_t *out_desc = 0;
    void *rc_ptr = 0;
    void *res_ptr = 0;
    uint8_t saved_res[0x60];
    uint8_t saved_rc[0x20];
    uint32_t saved_out_sz = 0u;
    if (job2_retry_guard) {
        memcpy(&out_desc, (const uint8_t *)params + 0x10u, sizeof(out_desc));
        memcpy(&rc_ptr,   (const uint8_t *)params + 0x40u, sizeof(rc_ptr));
        memcpy(&res_ptr,  (const uint8_t *)params + 0x48u, sizeof(res_ptr));
        if (res_ptr) {
            memcpy(saved_res, res_ptr, sizeof(saved_res));
        }
        if (rc_ptr) {
            memcpy(saved_rc, rc_ptr, sizeof(saved_rc));
        }
        if (out_desc) {
            memcpy(&saved_out_sz, out_desc + 0x10u, sizeof(saved_out_sz));
        }
    }
    uint64_t result = Z8_NP_CALL_JPEG_ENGINE(engine, swapped ? local : params);
    if (swapped && owner) {
        if (result != 1u && job2_retry_guard) {
            /* EXPEED 7 engine 15e2 Job 2 (fixed 7.04 MiB Basic NEF preview) hit err 85
             * output overflow on a worst-case grained scene: restore caller buffers and
             * retry once with the pristine stock un-grained source params (0% shot fail). */
            if (res_ptr) {
                memcpy(res_ptr, saved_res, sizeof(saved_res));
            }
            if (rc_ptr) {
                memcpy(rc_ptr, saved_rc, sizeof(saved_rc));
            }
            if (out_desc) {
                memcpy(out_desc + 0x10u, &saved_out_sz, sizeof(saved_out_sz));
            }
            result = Z8_NP_CALL_JPEG_ENGINE(engine, params);
            __atomic_fetch_add(&owner->job2_grain_bypasses, 1u, __ATOMIC_RELAXED);
        } else {
            memcpy((uint8_t *)params + 0x20u, local + 0x20u, 0x28u);
        }
        z8_nfsp_engine_end(owner, result);
    } else if (want_hda_cap && result == 1u) {
        /* Strictly non-blocking capture of stock HW JPEG params + coding-stream digest
         * (no-op if outer is not tracked by HDA1, preventing any double-grading). */
        z8_hdf_async_on_engine_capture(eng, outer, (uint32_t)engine, pre_params, engine_slot);
    }
    return result;
}

uint64_t z8_np_hook_engine(uint64_t engine, void *params, uint64_t outer)
{
    return z8_np_hook_engine_ex(engine, params, outer, Z8_NFSP_SLOT_DEFAULT);
}

uint64_t z8_np_hook_review_scaler(void *params, uint64_t outer)
{
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    /* Strict 0 ms non-blocking READY-only policy: pin a ready NFSP shadow or display stock. */
    struct z8_native_filmsim_photo *owner = 0;
    _Alignas(16) uint8_t local[Z8_NFSP_REVIEW_PARAMS_BYTES];
    int swapped = z8_nfsp_review_begin(s0, outer, params, local);
    if (swapped) {
        owner = s0;
    } else if (s1) {
        swapped = z8_nfsp_review_begin(s1, outer, params, local);
        if (swapped) {
            owner = s1;
        }
    }
    uint64_t result = Z8_NP_CALL_REVIEW_SCALER(swapped ? local : params);
    if (swapped && owner) {
        z8_nfsp_review_end(owner);
    }
    return result;
}

/* Issue #3 HIF 10-bit 4:2:0 HEVC Still Encoder Hooks:
 * FUN_40e81c08 copies 40 B descriptor from *(uint64_t *)params synchronously and
 * retains params+0x10 (caller stack pointer), so we temporarily swap *(uint64_t *)params
 * to the permanent planes[j].descriptor address inside p and immediately restore it. */
Z8_NP_COLD_SECT
void z8_np_hook_hevc_start(void *params, uint64_t cb, uint64_t outer)
{
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    /* Without a completion byte, leave the stock HEVC descriptor untouched. */
    uint64_t completion = 0;
    if (params) {
        memcpy(&completion, (const uint8_t *)params + 0x40u, 8u);
    }
    if (!completion) {
        Z8_NP_CALL_HEVC_START(params, cb);
        return;
    }
    const void *priv_desc = z8_nfsp_hevc_begin(s0, outer, params, 1);
    if (!priv_desc && s1) {
        priv_desc = z8_nfsp_hevc_begin(s1, outer, params, 1);
    }
    uint64_t orig_desc = 0u;
    if (priv_desc && params) {
        uint64_t new_desc = (uint64_t)(uintptr_t)priv_desc;
        memcpy(&orig_desc, params, 8u);
        memcpy(params, &new_desc, 8u);
    }
    Z8_NP_CALL_HEVC_START(params, cb);
    if (priv_desc && params) {
        memcpy(params, &orig_desc, 8u);
    }
}

Z8_NP_COLD_SECT
void z8_np_hook_hevc_finish(void *params, uint64_t outer)
{
    Z8_NP_CALL_HEVC_FINISH(params);
    /* 0x40e81d78 writes (hw_err == 0) to *(uint8_t *)(*(void **)(params + 0x40)) if non-NULL. */
    uint64_t st_ptr = 0u;
    if (params) {
        memcpy(&st_ptr, (const uint8_t *)params + 0x40u, 8u);
    }
    uint64_t ok = (st_ptr && *(const uint8_t *)(uintptr_t)st_ptr == 1u) ? 1u : 0u;
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    if (!z8_nfsp_hevc_end(s0, outer, ok) && s1) {
        (void)z8_nfsp_hevc_end(s1, outer, ok);
    }
}

Z8_NP_COLD_SECT
uint64_t z8_np_hook_hevc_sync(void *params, uint64_t outer)
{
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    struct z8_native_filmsim_photo *owner = 0;
    const void *priv_desc = z8_nfsp_hevc_begin(s0, outer, params, 0);
    if (priv_desc) {
        owner = s0;
    } else if (s1) {
        priv_desc = z8_nfsp_hevc_begin(s1, outer, params, 0);
        if (priv_desc) {
            owner = s1;
        }
    }
    uint64_t orig_desc = 0u;
    if (priv_desc && params) {
        uint64_t new_desc = (uint64_t)(uintptr_t)priv_desc;
        memcpy(&orig_desc, params, 8u);
        memcpy(params, &new_desc, 8u);
    }
    uint64_t res = Z8_NP_CALL_HEVC_SYNC(params);
    if (priv_desc && params) {
        memcpy(params, &orig_desc, 8u);
    }
    if (priv_desc && owner) {
        z8_nfsp_engine_end(owner, (res & 1u) ? 1u : 0u);
    }
    return res;
}
