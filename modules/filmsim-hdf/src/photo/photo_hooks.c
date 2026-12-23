/* SPDX-License-Identifier: GPL-3.0-only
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
#include "z8_photo_perf_telem.h"
#include "z8_diag_d1.h"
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
__attribute__((weak)) int filmsim_runtime_query_grain_exif(uint8_t *intensity_out, uint8_t *size_out)
{ (void)intensity_out; (void)size_out; return 0; }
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
extern uint64_t z8_np_original_review_func(uint64_t);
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
static int z8_np_slot_self_draining(const struct z8_native_filmsim_photo *p)
{
    if (!p) {
        return 0;
    }
    uint32_t ph = __atomic_load_n(&p->phase, __ATOMIC_ACQUIRE);
    return ph == Z8_NFSP_PENDING || ph == Z8_NFSP_COPY ||
           ph == Z8_NFSP_PROCESS || ph == Z8_NFSP_READY ||
           ph == Z8_NFSP_BYPASS  || ph == Z8_NFSP_RETIRING;
}

Z8_NP_COLD_SECT
static int z8_np_begin_nfsp(struct z8_native_filmsim_photo *s0,
                            struct z8_native_filmsim_photo *s1,
                            uint64_t ctx, const Z8FilmSimConfig *cfg, uint32_t seq,
                            int allow_hda_overflow)
{
    struct z8_native_filmsim_photo *chosen = 0;
    int begun = 0;
    int tried_s0 = 0;
    int tried_s1 = 0;
    uint64_t t0 = filmsim_runtime_time_us();
    /* Bounded deadlock-free wait (<= 1500 ms) for NFSP bursts:
     * only wait while at least one slot is actively self-draining on CPU2 or Lane 6-8
     * (never spin on COLLECT/QUARANTINE), breaking in <= 1 ms on Playback or disable. */
    for (unsigned wait_i = 0u; wait_i <= 1500u; ++wait_i) {
        if (s0 && __atomic_load_n(&s0->phase, __ATOMIC_ACQUIRE) == Z8_NFSP_IDLE) {
            tried_s0 = 1;
            begun = z8_nfsp_begin(s0, ctx, cfg, seq);
            if (begun) {
                chosen = s0;
                break;
            }
        }
        if (!begun && s1 && __atomic_load_n(&s1->phase, __ATOMIC_ACQUIRE) == Z8_NFSP_IDLE) {
            tried_s1 = 1;
            begun = z8_nfsp_begin(s1, ctx, cfg, seq);
            if (begun) {
                chosen = s1;
                break;
            }
        }
        if (tried_s0 || tried_s1) {
            break;
        }
        if (wait_i >= 1500u || filmsim_play_sequence() != 0u) {
            break;
        }
        if (!z8_np_slot_self_draining(s0) && !z8_np_slot_self_draining(s1)) {
            break;
        }
        Z8FilmSimConfig check;
        if (!filmsim_runtime_photo_config(&check, 0)) {
            break;
        }
        uint64_t now = filmsim_runtime_time_us();
        if (t0 && now >= t0 && (now - t0) >= UINT64_C(1500000)) {
            break;
        }
        Z8_NP_SLEEP_1MS(s0 ? s0 : s1);
    }
    uint64_t t_end = filmsim_runtime_time_us();
    if (t0 && t_end >= t0) {
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        uint32_t w_us = z8_fpt_clamp_us(t_end - t0);
        z8_fpt_set(&fpt->nfsp_last_wait_begin_us, w_us);
        z8_fpt_max(&fpt->nfsp_max_wait_begin_us, w_us);
    }
    if (begun && chosen) {
        Z8FilmSimConfig check;
        if (!filmsim_runtime_photo_config(&check, 0)) {
            z8_nfsp_cancel(chosen);
            return 0;
        }
        return 1;
    }
    if (!allow_hda_overflow && !tried_s0 && !tried_s1 && s0) {
        __atomic_fetch_add(&s0->photos_bypassed, 1u, __ATOMIC_RELAXED);
    }
    return 0;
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
            int blocked = elapsed >= UINT64_C(1200000) && other &&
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
    Z8FilmSimConfig cfg = {0};
    uint32_t seq = 0u;
    int active = filmsim_runtime_photo_config(&cfg, &seq);
    int want_lut = filmsim_runtime_still_lut_active();
    int want_hdf = active && z8_filmsim_cfg_needs_hdf(&cfg);
    int want_grain = active && z8_filmsim_cfg_needs_grain(&cfg);

    uint32_t quality = 3u, container = 0u;
    int m_ok = z8_np_probe_meta(s0, eng, ctx, &quality, &container);
    z8_diag_on_photo_resize(quality, container, active ? &cfg : (const Z8FilmSimConfig *)0, active, want_lut);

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

    /* NFSP-Primary + HDA1-Overflow routing:
     *   - container == 1 (HIF10) or quality == 1 (RAW-only) or (quality == 0 && raw_apply != OFF)
     *       -> NFSP only (HDA1 cannot grade HIF10 or .NEF previews).
     *   - 8-bit JPEG-only (quality == 3) or RAW+JPEG (quality == 0 && raw_apply == OFF)
     *       -> NFSP primary (one-pass stock HW JPEG to Slot A+B, instant Playback & Zoom > 1x;
     *          z8_nfsp_job2_must_bypass() keeps .NEF untouched when raw_apply == OFF!),
     *          overflowing cleanly to async HDA1 ONLY if NFSP cannot acquire a slot! */
    int nfsp_only = (!eng) ||
                    (m_ok && (container == 1u || quality == 1u ||
                              (quality == 0u && cfg.raw_apply != Z8_RAW_APPLY_OFF)));
    int can_hda_overflow = (!nfsp_only && eng != 0);
    volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();

    if (eng) {
        /* Free dormant HDA1 slabs whenever NFSP is primary so Playback retains full headroom. */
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

    int begun = (s0 || s1) ? z8_np_begin_nfsp(s0, s1, ctx, &cfg, seq, can_hda_overflow) : 0;
    if (begun) {
        if (!nfsp_only && m_ok && quality == 0u) {
            z8_fpt_inc(&fpt->route_nfsp_rawjpg_off);
        } else if (!nfsp_only) {
            z8_fpt_inc(&fpt->route_nfsp_jpg_only);
        } else {
            z8_fpt_inc(&fpt->route_nfsp_other);
        }
        z8_fpt_touch(fpt);
    } else if (can_hda_overflow) {
        z8_fpt_inc(&fpt->route_hda_overflow);
        z8_fpt_touch(fpt);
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
    /* Bounded wait (<= 5000 ms) so a stalled source reader can never permanently hang PhotoDevelop */
    for (unsigned cw = 0u; p && !z8_nfsp_cleanup_poll(p, g) && cw < 5000u; ++cw) {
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

Z8_NP_COLD_SECT
static __attribute__((noinline))
void z8_np_review_wait(struct z8_native_filmsim_photo *s0,
                       struct z8_native_filmsim_photo *s1,
                       Z8HdfAsyncEngine *eng, uint64_t outer)
{
    if (s0) {
        z8_nfsp_review_mark_priority(s0, outer);
    }
    if (s1) {
        z8_nfsp_review_mark_priority(s1, outer);
    }
    if (eng) {
        (void)z8_hdf_async_review_request(eng, outer);
    }
    int n0 = s0 ? z8_nfsp_review_should_wait(s0, outer) : 0;
    int n1 = s1 ? z8_nfsp_review_should_wait(s1, outer) : 0;
    int nh = eng ? z8_hdf_async_review_should_wait(eng, outer) : 0;
    if (!n0 && !n1 && !nh) {
        return;
    }
    uint64_t t0 = filmsim_runtime_time_us();
    volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
    z8_fpt_inc(&fpt->review_wait_count);
    for (unsigned w = 0u; w < 800u; ++w) {
        int w0 = s0 ? z8_nfsp_review_should_wait(s0, outer) : 0;
        int w1 = s1 ? z8_nfsp_review_should_wait(s1, outer) : 0;
        int wh = eng ? z8_hdf_async_review_should_wait(eng, outer) : 0;
        if (!w0 && !w1 && !wh) {
            break;
        }
        if (filmsim_play_sequence() != 0u) {
            break;
        }
        uint64_t now = filmsim_runtime_time_us();
        if (t0 && now >= t0 && (now - t0) >= UINT64_C(800000)) {
            break;
        }
        if (w0 || w1) {
            Z8_NP_SLEEP_1MS(w0 ? s0 : s1);
        } else if (eng && eng->ops.sleep_ms) {
            eng->ops.sleep_ms(eng->ops.ctx, 1u);
        } else {
            Z8_NP_SLEEP_1MS(s0);
        }
    }
    uint64_t t_end = filmsim_runtime_time_us();
    if (t0 && t_end >= t0) {
        uint32_t w_us = z8_fpt_clamp_us(t_end - t0);
        z8_fpt_set(&fpt->review_last_wait_us, w_us);
        z8_fpt_max(&fpt->review_max_wait_us, w_us);
    }
    z8_fpt_touch(fpt);
}

uint64_t z8_np_hook_review_scaler(void *params, uint64_t outer)
{
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    struct z8_native_filmsim_photo *s1 = filmsim_runtime_photo_slot(1u);
    Z8HdfAsyncEngine *eng = filmsim_runtime_async_hdf();
    /* Bounded deadlock-free wait (<= 800 ms) ONLY while CPU2 photo_worker owns this
     * exact shot in NFSP (PENDING/COPY/PROCESS) or HDA1 (RAM slot grading), prioritizing
     * the reviewed shot ahead of all queued burst work! */
    z8_np_review_wait(s0, s1, eng, outer);
    struct z8_native_filmsim_photo *owner = 0;
    uint32_t hda_jidx = UINT32_C(0xFFFFFFFF);
    int hda_swapped = 0;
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
    if (!swapped && eng) {
        hda_swapped = z8_hdf_async_review_begin(eng, outer, params, local, &hda_jidx);
        swapped = hda_swapped;
    }
    if (swapped && eng) {
        z8_hdf_async_review_note_scaler_swap(eng);
    }
    uint64_t result = Z8_NP_CALL_REVIEW_SCALER(swapped ? local : params);
    if (owner) {
        z8_nfsp_review_end(owner);
    } else if (hda_swapped && eng) {
        z8_hdf_async_review_end(eng, hda_jidx);
    }
    return result;
}

/* Wraps FUN_40eade18 (Auto Image Review producer): when stock takes the [x22+0x28]==0
 * RAW quick-develop branch (bypassing 0x40eae0e4 scaler2) or scaler2 fell back ungraded,
 * grades the ~1.5 MP review output descriptor *(ctx + 0x6560) on CPU2/XM6 (~15 ms) before
 * display, skipping whenever 0x40eae0e4 already swapped (zero double-grading!). */
uint64_t z8_np_hook_review_func(uint64_t ctx)
{
    Z8HdfAsyncEngine *eng = filmsim_runtime_async_hdf();
    uint32_t sw_before = eng ? z8_hdf_async_review_swap_seq(eng) : 0u;
    uint64_t result = z8_np_original_review_func(ctx);
    if (result != 0u || !eng || filmsim_play_sequence() != 0u) {
        return result;
    }
    if (z8_hdf_async_review_swap_seq(eng) != sw_before) {
        return result;
    }
    Z8FilmSimConfig cfg;
    if (!filmsim_runtime_photo_config(&cfg, 0)) {
        return result;
    }
    int want_hdf = z8_filmsim_cfg_needs_hdf(&cfg);
    int want_grain = z8_filmsim_cfg_needs_grain(&cfg);
    if (!want_hdf && !want_grain) {
        return result;
    }
    struct z8_native_filmsim_photo *s0 = filmsim_runtime_photo_slot(0u);
    uint32_t quality = 3u, container = 0u;
    if (z8_np_probe_meta(s0, eng, ctx, &quality, &container) &&
        quality == 1u && container != 1u) {
        want_hdf   = want_hdf && (cfg.raw_apply >= Z8_RAW_APPLY_HDF_ONLY);
        want_grain = want_grain && (cfg.raw_apply == Z8_RAW_APPLY_HDF_GRAIN);
        if (!want_hdf && !want_grain) {
            return result;
        }
    }
    (void)z8_hdf_async_review_post_grade(eng, ctx, &cfg, want_hdf, want_grain);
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

/* ============================================================================
 * Nikon MakerNote Tag 0x006B (Film Grain Metadata for Nikon NX Studio)
 *
 * Z8 C 3.11's unified little-endian TIFF IFD emitter (0x40d26464) populates
 * emitter->active[0..cnt-1] (capacity 100, offset +0x30) in Pass 1 and emits
 * entries + payloads in Pass 2. Hooking 0x40d2653c (between Pass 1 and Pass 2)
 * injects a single sorted .rodata Z8TiffTagDesc for Tag 0x006B (TIFF UNDEFINED,
 * 16 bytes: "0100" + intensity(1..6) + size(1=S,2=M,3=L) + 10 zero bytes) into
 * MakerNote IFDs (writer_ctx+0x34 == 5, emitter+0x18 == 0x440CD0B0) whenever
 * Nikon Zf Film Grain is active, and passes through untouched (0 bytes changed)
 * when Grain is Off, dormant, or SAFE.FLAG is active.
 * ============================================================================ */
#define Z8_MN_IFD_KIND_MAKERNOTE   5u
#define Z8_MN_DESC_TABLE_VA        UINT64_C(0x440CD0B0)
#define Z8_MN_EMITTER_DESC_OFF     0x18u
#define Z8_MN_EMITTER_ACTIVE_OFF   0x30u
#define Z8_MN_EMITTER_CNT_OFF      0x350u
#define Z8_MN_EMITTER_MAX_TAGS     100u
#define Z8_MN_WRITER_BASE_OFF      0x10u
#define Z8_MN_WRITER_CUR_OFF       0x20u
#define Z8_MN_WRITER_KIND_OFF      0x34u
#define Z8_MN_TAG_FILM_GRAIN       0x006Bu
#define Z8_MN_TYPE_UNDEFINED       7u
#define Z8_MN_FILM_GRAIN_BYTES     16u

typedef struct {
    uint16_t tag;       /* +0x00: 0x006B */
    uint16_t type;      /* +0x02: 7 (TIFF UNDEFINED) */
    uint32_t count;     /* +0x04: 16 */
    uint32_t value_off; /* +0x08: filled by write_fn with rel_off */
    uint32_t pad;       /* +0x0C: 0 */
    void (*write_fn)(uint8_t *ifd_entry, const void *meta_src, void *writer_ctx); /* +0x10 */
} Z8TiffTagDesc;

_Static_assert(sizeof(Z8TiffTagDesc) == 24u, "Z8TiffTagDesc must be 24 bytes");
_Static_assert(offsetof(Z8TiffTagDesc, write_fn) == 0x10u, "Z8TiffTagDesc.write_fn offset");

Z8_NP_COLD_SECT
void z8_mn_write_film_grain_entry(uint8_t *ifd_entry, void *writer_ctx,
                                  uint8_t intensity, uint8_t size)
{
    if (!ifd_entry || !writer_ctx) {
        return;
    }
    uint64_t tiff_base = 0u;
    uint64_t cur_ptr = 0u;
    memcpy(&tiff_base, (const uint8_t *)writer_ctx + Z8_MN_WRITER_BASE_OFF, sizeof(tiff_base));
    memcpy(&cur_ptr, (const uint8_t *)writer_ctx + Z8_MN_WRITER_CUR_OFF, sizeof(cur_ptr));
    if (!cur_ptr || cur_ptr < tiff_base) {
        return;
    }
    uint32_t rel_off = (uint32_t)(cur_ptr - tiff_base);

    /* Byte-wise writes into ifd_entry (2-byte aligned in TIFF IFD, SCTLR_EL1.A safe). */
    ifd_entry[4]  = (uint8_t)(Z8_MN_FILM_GRAIN_BYTES & 0xFFu);
    ifd_entry[5]  = 0u;
    ifd_entry[6]  = 0u;
    ifd_entry[7]  = 0u;
    ifd_entry[8]  = (uint8_t)(rel_off & 0xFFu);
    ifd_entry[9]  = (uint8_t)((rel_off >> 8) & 0xFFu);
    ifd_entry[10] = (uint8_t)((rel_off >> 16) & 0xFFu);
    ifd_entry[11] = (uint8_t)((rel_off >> 24) & 0xFFu);

    uint8_t payload[Z8_MN_FILM_GRAIN_BYTES];
    memset(payload, 0, sizeof(payload));
    payload[0] = (uint8_t)'0';
    payload[1] = (uint8_t)'1';
    payload[2] = (uint8_t)'0';
    payload[3] = (uint8_t)'0';
    if (intensity >= 1u && intensity <= Z8_ZF_INTENSITY_MAX) {
        payload[4] = intensity;
        payload[5] = (size >= Z8_ZF_SIZE_MIN && size <= Z8_ZF_SIZE_MAX)
                         ? size
                         : (uint8_t)Z8_ZF_SIZE_DEFAULT;
    }

    uint8_t *dst = (uint8_t *)(uintptr_t)cur_ptr;
    for (uint32_t i = 0u; i < Z8_MN_FILM_GRAIN_BYTES; ++i) {
        dst[i] = payload[i];
    }

    uint64_t next_ptr = cur_ptr + (uint64_t)Z8_MN_FILM_GRAIN_BYTES;
    memcpy((uint8_t *)writer_ctx + Z8_MN_WRITER_CUR_OFF, &next_ptr, sizeof(next_ptr));
}

Z8_NP_COLD_SECT
static void z8_np_write_mn_film_grain(uint8_t *ifd_entry, const void *meta_src, void *writer_ctx)
{
    (void)meta_src;
    uint8_t intensity = 0u;
    uint8_t size = 0u;
    if (!filmsim_runtime_query_grain_exif(&intensity, &size)) {
        intensity = 0u;
        size = 0u;
    }
    z8_mn_write_film_grain_entry(ifd_entry, writer_ctx, intensity, size);
}

static const Z8TiffTagDesc k_z8_mn_film_grain_desc = {
    Z8_MN_TAG_FILM_GRAIN,
    Z8_MN_TYPE_UNDEFINED,
    Z8_MN_FILM_GRAIN_BYTES,
    0u,
    0u,
    z8_np_write_mn_film_grain
};

Z8_NP_COLD_SECT
uint32_t z8_mn_inject_film_grain_tag(void *emitter, const void *writer_ctx,
                                     uint32_t active_cnt, uint64_t expected_desc_table,
                                     int grain_on, const void *desc_ptr)
{
    if (!grain_on || !emitter || !writer_ctx || !desc_ptr) {
        return active_cnt;
    }
    if (active_cnt == 0u || active_cnt >= Z8_MN_EMITTER_MAX_TAGS) {
        return active_cnt;
    }
    uint32_t ifd_kind = 0u;
    uint64_t desc_table = 0u;
    uint16_t stored_cnt = 0u;
    memcpy(&ifd_kind, (const uint8_t *)writer_ctx + Z8_MN_WRITER_KIND_OFF, sizeof(ifd_kind));
    memcpy(&desc_table, (const uint8_t *)emitter + Z8_MN_EMITTER_DESC_OFF, sizeof(desc_table));
    memcpy(&stored_cnt, (const uint8_t *)emitter + Z8_MN_EMITTER_CNT_OFF, sizeof(stored_cnt));
    if (ifd_kind != Z8_MN_IFD_KIND_MAKERNOTE ||
        desc_table != expected_desc_table ||
        (uint32_t)stored_cnt != active_cnt) {
        return active_cnt;
    }

    uint8_t *active_base = (uint8_t *)emitter + Z8_MN_EMITTER_ACTIVE_OFF;
    uint32_t insert_pos = active_cnt;
    for (uint32_t i = 0u; i < active_cnt; ++i) {
        uintptr_t entry_va = 0u;
        memcpy(&entry_va, active_base + (size_t)i * sizeof(uintptr_t), sizeof(entry_va));
        if (!entry_va) {
            return active_cnt;
        }
        uint16_t tag = 0u;
        memcpy(&tag, (const void *)entry_va, sizeof(tag));
        if (tag == Z8_MN_TAG_FILM_GRAIN) {
            return active_cnt;
        }
        if (insert_pos == active_cnt && tag > Z8_MN_TAG_FILM_GRAIN) {
            insert_pos = i;
        }
    }

    for (uint32_t j = active_cnt; j > insert_pos; --j) {
        uintptr_t prev_va = 0u;
        memcpy(&prev_va, active_base + (size_t)(j - 1u) * sizeof(uintptr_t), sizeof(prev_va));
        memcpy(active_base + (size_t)j * sizeof(uintptr_t), &prev_va, sizeof(prev_va));
    }
    uintptr_t new_va = (uintptr_t)desc_ptr;
    memcpy(active_base + (size_t)insert_pos * sizeof(uintptr_t), &new_va, sizeof(new_va));

    uint16_t next_cnt = (uint16_t)(active_cnt + 1u);
    memcpy((uint8_t *)emitter + Z8_MN_EMITTER_CNT_OFF, &next_cnt, sizeof(next_cnt));
    return (uint32_t)next_cnt;
}

Z8_NP_COLD_SECT
uint32_t z8_np_hook_mn_inject(void *emitter, const void *meta_src,
                              void *writer_ctx, uint32_t active_cnt)
{
    (void)meta_src;
    if (!emitter || !writer_ctx || active_cnt == 0u || active_cnt >= Z8_MN_EMITTER_MAX_TAGS) {
        return active_cnt;
    }
    uint32_t ifd_kind = 0u;
    uint64_t desc_table = 0u;
    memcpy(&ifd_kind, (const uint8_t *)writer_ctx + Z8_MN_WRITER_KIND_OFF, sizeof(ifd_kind));
    memcpy(&desc_table, (const uint8_t *)emitter + Z8_MN_EMITTER_DESC_OFF, sizeof(desc_table));
    if (ifd_kind != Z8_MN_IFD_KIND_MAKERNOTE || desc_table != Z8_MN_DESC_TABLE_VA) {
        return active_cnt;
    }
    if (!filmsim_runtime_query_grain_exif(0, 0)) {
        return active_cnt;
    }
    return z8_mn_inject_film_grain_tag(emitter, writer_ctx, active_cnt,
                                       Z8_MN_DESC_TABLE_VA, 1, &k_z8_mn_film_grain_desc);
}
