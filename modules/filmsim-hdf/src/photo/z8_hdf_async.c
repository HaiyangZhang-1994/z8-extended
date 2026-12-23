/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.67 Live-Like True Asynchronous Background HDF/Grain Engine ('HDA1').
 *
 * Freestanding C11, scalar-only (-mgeneral-regs-only), zero FP, zero SIMD,
 * zero writable .data/.bss, ZERO LL/SC on uncached 0x0A... DRAM telemetry.
 */
#include "z8_hdf_async.h"
#include "z8_photo_perf_telem.h"
#include "z8_xm6_bridge.h"
#include "z8_zf_grain_kernels.h"
#include <string.h>

#if !defined(FILMSIM_HOST_TEST) || defined(V71R7_HOST_TEST)
#include "v71r7_lut_abi.h"
#include "lut_runtime.h"
#define HDA_HAS_V71R7_LUT 1
#else
#define HDA_HAS_V71R7_LUT 0
#endif

#define HDA_INVALID_IDX       UINT32_C(0xFFFFFFFF)
#define HDA_DCF_TIMEOUT_US    UINT64_C(15000000) /* 15 s max wait for stock DCF .JPG close */
#define HDA_DEFER_TIMEOUT_US  UINT64_C(60000000) /* 60 s max wait for unbound deferred DCF .JPG */
#define HDA_META_TIMEOUT_US   UINT64_C(5000000)  /* 5 s max wait if cleanup missed */

/* ---- Scalar byte helpers ---- */

static uint16_t rd_u16_be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint16_t rd_u16_end(const uint8_t *p, int le)
{
    return le ? (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8))
              : rd_u16_be(p);
}

static uint32_t rd_u32_end(const uint8_t *p, int le)
{
    if (le) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr_u32_end(uint8_t *p, int le, uint32_t v)
{
    if (le) {
        p[0] = (uint8_t)(v & 0xffu);
        p[1] = (uint8_t)((v >> 8) & 0xffu);
        p[2] = (uint8_t)((v >> 16) & 0xffu);
        p[3] = (uint8_t)((v >> 24) & 0xffu);
    } else {
        p[0] = (uint8_t)((v >> 24) & 0xffu);
        p[1] = (uint8_t)((v >> 16) & 0xffu);
        p[2] = (uint8_t)((v >> 8) & 0xffu);
        p[3] = (uint8_t)(v & 0xffu);
    }
}

static uint64_t hda_u64_le(const void *p)
{
    uint64_t v = 0u;
    memcpy(&v, p, 8u);
    return v;
}

static void hda_put64_le(void *p, uint64_t v)
{
    memcpy(p, &v, 8u);
}

static uint32_t hda_u32_le(const void *p)
{
    uint32_t v = 0u;
    memcpy(&v, p, 4u);
    return v;
}

/* ---- Cached-heap lock & uncached-DRAM plain-store telemetry publisher ---- */

static void hda_lock(Z8HdfAsyncEngine *eng)
{
    while (__atomic_exchange_n(&eng->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        if (eng->ops.yield) {
            eng->ops.yield(eng->ops.ctx);
        }
    }
}

static void hda_unlock(Z8HdfAsyncEngine *eng)
{
    __atomic_store_n(&eng->lock, 0u, __ATOMIC_RELEASE);
}

static uint64_t hda_now_us(const Z8HdfAsyncEngine *eng)
{
    return (eng && eng->ops.time_us) ? eng->ops.time_us(eng->ops.ctx) : 0u;
}

static void hda_sleep_ms(const Z8HdfAsyncEngine *eng, uint32_t ms)
{
    if (eng && eng->ops.sleep_ms) {
        eng->ops.sleep_ms(eng->ops.ctx, ms);
    } else if (eng && eng->ops.yield) {
        eng->ops.yield(eng->ops.ctx);
    }
}

static int hda_playback_active_live(const Z8HdfAsyncEngine *eng)
{
    if (!eng) {
        return 0;
    }
    if (__atomic_load_n(&eng->playback_priority, __ATOMIC_ACQUIRE) != 0u) {
        return 1;
    }
    if (eng->ops.playback_view_active && eng->ops.playback_view_active(eng->ops.ctx)) {
        return 1;
    }
    return 0;
}

static int hda_standby_active(const Z8HdfAsyncEngine *eng)
{
    if (!eng) {
        return 1;
    }
    if (__atomic_load_n(&eng->stopped, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&eng->hard_suspend, __ATOMIC_ACQUIRE) != 0u) {
        return 1;
    }
    if (eng->ops.standby_quiesced && eng->ops.standby_quiesced(eng->ops.ctx)) {
        return 1;
    }
    return 0;
}

/* Publish cached telem_shadow to uncached DRAM 0xA1171F400 using ONLY plain aligned stores.
 * Caller MUST hold eng->lock. ZERO LL/SC, ZERO CAS, ZERO fetch_add on uncached 0x0A... DRAM! */
static void hda_publish_telem_locked(Z8HdfAsyncEngine *eng)
{
    uint32_t slots_total = 0u;
    uint32_t slots_active = 0u;
    uint64_t bytes_alloc = eng->work_slab_ready ? (uint64_t)eng->work_slab.actual : 0u;

    for (unsigned i = 0u; i < Z8_HDF_POOL_SLOTS; ++i) {
        uint32_t st = eng->slots[i].state;
        eng->telem_shadow.slot_states[i] = st;
        eng->telem_shadow.pool_slot_dma[i] = eng->slots[i].blk.handle ? eng->slots[i].blk.dma : 0u;
        if (eng->slots[i].blk.handle) {
            ++slots_total;
            bytes_alloc += (uint64_t)eng->slots[i].blk.actual;
        }
        if (st != Z8_HDA_SLOT_UNALLOC && st != Z8_HDA_SLOT_FREE) {
            ++slots_active;
        }
    }
    for (unsigned i = Z8_HDF_POOL_SLOTS; i < 4u; ++i) {
        eng->telem_shadow.slot_states[i] = 0u;
        eng->telem_shadow.pool_slot_dma[i] = 0u;
    }

    eng->telem_shadow.magic = Z8_HDA_MAGIC;
    eng->telem_shadow.version = Z8_HDA_TELEM_VERSION;
    eng->telem_shadow.struct_bytes = (uint32_t)sizeof(Z8HdfAsyncTelem);
    eng->telem_shadow.seq += 1u;
    eng->telem_shadow.pool_slots_total = slots_total;
    eng->telem_shadow.pool_slots_active = slots_active;
    if (slots_active > eng->telem_shadow.pool_slots_peak) {
        eng->telem_shadow.pool_slots_peak = slots_active;
    }
    eng->telem_shadow.pool_work_allocated = eng->work_slab_ready;
    eng->telem_shadow.pool_bytes_allocated = bytes_alloc;
    eng->telem_shadow.work_slab_dma = eng->work_slab_ready ? eng->work_slab.dma : 0u;
    __atomic_store_n(&eng->storage_claim, ((eng->q_count != 0u || eng->defer_count != 0u) ? 1u : 0u) |
                     (eng->telem_shadow.commit_in_flight << 1), __ATOMIC_RELEASE);
    eng->telem_shadow.queue_depth = eng->q_count;
    if (eng->q_count > eng->telem_shadow.queue_depth_peak) {
        eng->telem_shadow.queue_depth_peak = eng->q_count;
    }
    eng->telem_shadow.deferred_depth = eng->defer_count;
    if (eng->defer_count > eng->telem_shadow.deferred_peak) {
        eng->telem_shadow.deferred_peak = eng->defer_count;
    }
    eng->telem_shadow.queue_cap = Z8_HDF_QUEUE_CAP;
    eng->telem_shadow.pool_cap = eng->pool_slot_limit;
    eng->telem_shadow.playback_priority =
        __atomic_load_n(&eng->playback_priority, __ATOMIC_ACQUIRE);
    eng->telem_shadow.playback_yields =
        __atomic_load_n(&eng->playback_yield_events, __ATOMIC_RELAXED);

    volatile Z8HdfAsyncTelem *sink = eng->ops.telem_sink;
#ifndef FILMSIM_HOST_TEST
    if (!sink) {
        sink = (volatile Z8HdfAsyncTelem *)(uintptr_t)Z8_HDA_TELEM_VA;
    }
#endif
    if (!sink) {
        return;
    }
    /* Plain 32-bit aligned stores (64 x uint32_t = 256 B), zero LL/SC instructions. */
    const uint32_t *src = (const uint32_t *)(const void *)&eng->telem_shadow;
    volatile uint32_t *dst = (volatile uint32_t *)(volatile void *)sink;
    for (unsigned i = 1u; i < sizeof(Z8HdfAsyncTelem) / 4u; ++i) {
        __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&dst[0], src[0], __ATOMIC_RELEASE);
}

/* ---- Independent Dedicated SDRAM Pool Helpers ---- */

static int hda_slab_disjoint_locked(const Z8HdfAsyncEngine *eng,
                                    uint64_t dma, uint32_t actual)
{
    if (!actual || (dma & 511u) != 0u || dma > UINT64_MAX - actual) {
        return 0;
    }
    if (eng->work_slab.handle &&
        dma < eng->work_slab.dma + eng->work_slab.actual &&
        eng->work_slab.dma < dma + actual) {
        return 0;
    }
    for (unsigned i = 0u; i < Z8_HDF_POOL_SLOTS; ++i) {
        const struct z8_nfsp_allocation *b = &eng->slots[i].blk;
        if (b->handle && dma < b->dma + b->actual && b->dma < dma + actual) {
            return 0;
        }
    }
    return 1;
}

/* Ensure shared 32.77 MiB work slab exists and copy descriptor into *blk_out under lock */
static int hda_ensure_work_slab(Z8HdfAsyncEngine *eng, struct z8_nfsp_allocation *blk_out)
{
    hda_lock(eng);
    if (eng->work_slab_ready) {
        if (blk_out) {
            *blk_out = eng->work_slab;
        }
        hda_unlock(eng);
        return 1;
    }
    if (hda_standby_active(eng) || eng->pool_growing) {
        /* A concurrent capture is carving an image slot. No allocation
         * failed and the worker must not consume its queued job. */
        int rc = eng->pool_growing ? -1 : 0;
        hda_unlock(eng);
        return rc;
    }
    eng->pool_growing = 1u;
    uint32_t req = eng->work_slab_bytes;
    uint32_t res = eng->playback_reserve_bytes;
    hda_unlock(eng);

    struct z8_nfsp_allocation blk;
    memset(&blk, 0, sizeof(blk));
    int ok = 0;
    if (eng->ops.alloc_slab && (!eng->ops.pool_valid || eng->ops.pool_valid(eng->ops.ctx))) {
        ok = eng->ops.alloc_slab(eng->ops.ctx, req, res, &blk);
    }

    int keep = 0;
    int ready = 0;
    hda_lock(eng);
    eng->pool_growing = 0u;
    if (ok && !eng->work_slab_ready && !hda_standby_active(eng) &&
        blk.handle && blk.cpu && blk.actual >= req &&
        hda_slab_disjoint_locked(eng, blk.dma, blk.actual)) {
        eng->work_slab = blk;
        eng->work_slab_ready = 1u;
        keep = 1;
    } else if (!ok) {
        eng->telem_shadow.last_error = Z8_HDA_ERR_POOL_OOM;
    }
    ready = (int)eng->work_slab_ready;
    if (ready && blk_out) {
        *blk_out = eng->work_slab;
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);

    if (ok && !keep && eng->ops.release_slab) {
        blk.used |= Z8_NFSP_USED_CLEANED_BIT;
        eng->ops.release_slab(eng->ops.ctx, &blk);
    }
    return keep || ready;
}

static inline uint64_t hda_win_straddle_pad(uint64_t dma, uint32_t n);

static inline int hda_slot_y_straddles_512m(uint64_t dma, uint32_t slot_bytes)
{
    uint32_t y_probe = (slot_bytes >= UINT32_C(90882048))
                           ? UINT32_C(45441024)
                           : (slot_bytes >> 1);
    return (y_probe > 0u && hda_win_straddle_pad(dma, y_probe) > 0u) ? 1 : 0;
}

/* Claim a FREE reusable slot (O(1) fast path, preferring slots whose 45.7MP Y plane
 * does NOT straddle a 512 MiB XM6 IOMMU boundary), or lazily grow up to pool_slot_limit
 * with single-shot 512 MiB spacer-retry (strictly preserving playback_reserve_bytes!). */
static uint32_t hda_claim_slot_for_capture(Z8HdfAsyncEngine *eng,
                                           struct z8_nfsp_allocation *blk_out,
                                           int allow_queue_full)
{
    uint32_t unalloc_idx = HDA_INVALID_IDX;

    for (unsigned grow_wait = 0u; grow_wait < 25u; ++grow_wait) {
        unalloc_idx = HDA_INVALID_IDX;
        hda_lock(eng);
        if (hda_standby_active(eng) || (!allow_queue_full && eng->q_count >= Z8_HDF_QUEUE_CAP)) {
            hda_unlock(eng);
            return HDA_INVALID_IDX;
        }
        /* Two-pass O(1) FREE slot pick: prefer non-straddling Y-plane slots first! */
        uint32_t best_free = HDA_INVALID_IDX;
        uint32_t fallback_free = HDA_INVALID_IDX;
        int saw_straddling_free = 0;
        for (uint32_t i = 0u; i < eng->pool_slot_limit; ++i) {
            if (eng->slots[i].state == Z8_HDA_SLOT_FREE && !eng->slots[i].quarantined &&
                eng->slots[i].blk.handle) {
                if (!hda_slot_y_straddles_512m(eng->slots[i].blk.dma, eng->slots[i].blk.actual)) {
                    if (best_free == HDA_INVALID_IDX) {
                        best_free = i;
                    }
                } else {
                    saw_straddling_free = 1;
                    if (fallback_free == HDA_INVALID_IDX) {
                        fallback_free = i;
                    }
                }
            } else if (eng->slots[i].state == Z8_HDA_SLOT_UNALLOC && !eng->slots[i].quarantined &&
                       unalloc_idx == HDA_INVALID_IDX) {
                unalloc_idx = i;
            }
        }
        uint32_t chosen_free = (best_free != HDA_INVALID_IDX) ? best_free : fallback_free;
        if (chosen_free != HDA_INVALID_IDX) {
            eng->slots[chosen_free].state = Z8_HDA_SLOT_CAPTURING;
            eng->slots[chosen_free].owner_job = HDA_INVALID_IDX;
            if (blk_out) {
                *blk_out = eng->slots[chosen_free].blk;
            }
            if (best_free != HDA_INVALID_IDX && saw_straddling_free) {
                volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
                z8_fpt_inc(&fpt->hda_non_straddle_picks);
                z8_fpt_touch(fpt);
            }
            hda_publish_telem_locked(eng);
            hda_unlock(eng);
            return chosen_free;
        }
        if (unalloc_idx == HDA_INVALID_IDX) {
            hda_unlock(eng);
            return HDA_INVALID_IDX;
        }
        if (eng->pool_growing) {
            hda_unlock(eng);
            hda_sleep_ms(eng, 1u);
            continue;
        }
        if (hda_playback_active_live(eng)) {
            hda_unlock(eng);
            return HDA_INVALID_IDX;
        }
        eng->pool_growing = 1u;
        break;
    }
    if (unalloc_idx == HDA_INVALID_IDX) {
        return HDA_INVALID_IDX;
    }
    uint32_t req = eng->slot_bytes;
    uint32_t res = eng->playback_reserve_bytes;
    hda_unlock(eng);

    struct z8_nfsp_allocation blk;
    memset(&blk, 0, sizeof(blk));
    int ok = 0;
    if (eng->ops.alloc_slab && (!eng->ops.pool_valid || eng->ops.pool_valid(eng->ops.ctx))) {
        ok = eng->ops.alloc_slab(eng->ops.ctx, req, res, &blk);
    }
    /* Allocation-time 512 MiB spacer-retry: if the carved slab's Y plane would straddle a
     * 512 MiB XM6 IOMMU window boundary (e.g. Slot 0 @ 0x89EB13000), hold it temporarily as
     * a spacer and try ONE reserve-checked retry. Strictly preserves playback_reserve_bytes! */
    if (ok && blk.handle && blk.cpu && blk.actual >= req &&
        hda_slot_y_straddles_512m(blk.dma, blk.actual) &&
        eng->ops.release_slab && (!eng->ops.pool_valid || eng->ops.pool_valid(eng->ops.ctx))) {
        struct z8_nfsp_allocation blk2;
        memset(&blk2, 0, sizeof(blk2));
        int ok2 = eng->ops.alloc_slab(eng->ops.ctx, req, res, &blk2);
        if (ok2 && blk2.handle && blk2.cpu && blk2.actual >= req &&
            !hda_slot_y_straddles_512m(blk2.dma, blk2.actual)) {
            blk.used |= Z8_NFSP_USED_CLEANED_BIT;
            eng->ops.release_slab(eng->ops.ctx, &blk);
            blk = blk2;
            volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
            z8_fpt_inc(&fpt->hda_spacer_retries);
            z8_fpt_touch(fpt);
        } else if (ok2 && blk2.handle) {
            blk2.used |= Z8_NFSP_USED_CLEANED_BIT;
            eng->ops.release_slab(eng->ops.ctx, &blk2);
        }
    }

    uint32_t claimed = HDA_INVALID_IDX;
    hda_lock(eng);
    eng->pool_growing = 0u;
    if (ok && !hda_standby_active(eng) &&
        eng->slots[unalloc_idx].state == Z8_HDA_SLOT_UNALLOC &&
        !eng->slots[unalloc_idx].quarantined &&
        blk.handle && blk.cpu && blk.actual >= req &&
        hda_slab_disjoint_locked(eng, blk.dma, blk.actual)) {
        eng->slots[unalloc_idx].blk = blk;
        eng->slots[unalloc_idx].state = Z8_HDA_SLOT_CAPTURING;
        eng->slots[unalloc_idx].owner_job = HDA_INVALID_IDX;
        if (blk_out) {
            *blk_out = blk;
        }
        claimed = unalloc_idx;
    } else if (!ok) {
        eng->telem_shadow.last_error = Z8_HDA_ERR_POOL_OOM;
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);

    if (ok && claimed == HDA_INVALID_IDX && eng->ops.release_slab) {
        blk.used |= Z8_NFSP_USED_CLEANED_BIT;
        eng->ops.release_slab(eng->ops.ctx, &blk);
    }
    return claimed;
}

static void hda_return_slot_locked(Z8HdfAsyncEngine *eng, uint32_t slot_idx, int quarantine)
{
    if (slot_idx >= Z8_HDF_POOL_SLOTS) {
        return;
    }
    eng->slots[slot_idx].owner_job = HDA_INVALID_IDX;
    if (quarantine || eng->slots[slot_idx].quarantined) {
        eng->slots[slot_idx].quarantined = 1u;
        eng->slots[slot_idx].state = Z8_HDA_SLOT_QUARANTINED;
        if (quarantine) {
            eng->telem_shadow.xm6_hung_quarantines += 1u;
            eng->telem_shadow.last_error = Z8_HDA_ERR_XM6_HUNG;
        }
    } else if (eng->slots[slot_idx].blk.handle) {
        eng->slots[slot_idx].state = Z8_HDA_SLOT_FREE;
    } else {
        eng->slots[slot_idx].state = Z8_HDA_SLOT_UNALLOC;
    }
}

/* ---- Fast bounded NV16 snapshot copy from stock cls 0x31/0x34 into private slot ---- */

static int hda_span_inside(uint64_t a, uint64_t n, uint64_t base, uint32_t cap)
{
    return a >= base && a - base <= cap && n <= (uint64_t)cap - (a - base);
}

static int hda_validate_source_plane(const Z8HdfAsyncEngine *eng,
                                     const struct z8_photo_source_snapshot *s,
                                     Z8HdfSlotPlane *out)
{
    if (!s || !s->present || s->firmware_done_flag != 1u || !eng->ops.read_ram) {
        return 0;
    }
    struct z8_photo_descriptor q = s->decoded;
    uint64_t block = 0u, base = 0u, yb = 0u, cb = 0u;
    uint32_t actual = 0u;
    uint32_t ox = q.origin_x, oy = q.origin_y;
    q.origin_x = q.origin_y = 0u;

    if (z8_photo_nv16_spans(&q, &yb, &cb) != Z8_PHOTO_LAYOUT_OK ||
        ((q.y_stride | q.uv_stride | q.width | ox) & 3u) != 0u ||
        ((q.y_address | q.uv_address) & 63u) != 0u ||
        ox + q.width > q.storage_width ||
        oy + q.height > q.storage_height ||
        yb > UINT32_MAX || cb > UINT32_MAX ||
        !eng->ops.read_ram(eng->ops.ctx, s->resource + 8u, &block, 8u) ||
        !eng->ops.read_ram(eng->ops.ctx, block, &base, 8u) ||
        !eng->ops.read_ram(eng->ops.ctx, block + 8u, &actual, 4u) ||
        !hda_span_inside(q.y_address, yb, base, actual) ||
        !hda_span_inside(q.uv_address, cb, base, actual)) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    out->present = 1u;
    out->orig_desc_va = s->descriptor_address;
    memcpy(out->orig_descriptor, s->raw, Z8_PHOTO_DESCRIPTOR_BYTES);
    memcpy(out->descriptor, s->raw, Z8_PHOTO_DESCRIPTOR_BYTES);
    out->source = s->decoded;
    out->y_bytes = (uint32_t)yb;
    out->uv_bytes = (uint32_t)cb;
    out->roi_x = (uint16_t)ox;
    out->roi_y = (uint16_t)oy;
    out->roi_w = q.width;
    out->roi_h = q.height;
    return 1;
}

#if defined(__aarch64__) && !defined(FILMSIM_HOST_TEST)
#define HDA_STRIDE __attribute__((section(".face_reid_p0.text.hda_compact"), noinline, minsize))
#else
#define HDA_STRIDE
#endif

static HDA_STRIDE int hda_copy_plane_rows(const Z8HdfAsyncEngine *eng,
                               uint8_t *dest, uint64_t src_dma,
                               uint32_t stride, uint32_t rows, uint32_t dst_stride)
{
    if (!stride || !rows || !dst_stride || dst_stride > stride) {
        return 0;
    }
    if (!dest || !eng->ops.map_source) {
        return 0;
    }
    uint32_t max_rows = 491520u / stride; /* <= 480 KiB chunk (< 0x88000 cache-maint assert) */
    if (!max_rows) {
        max_rows = 1u;
    }
    int use_neon = 0;
#if HDA_HAS_V71R7_LUT
    use_neon = v71r7_neon_sentinel_is_allowed();
#endif
    uint32_t r = 0u;
    while (r < rows) {
        if (hda_standby_active(eng)) {
            return 0;
        }
        uint32_t chunk = rows - r;
        if (chunk > max_rows) {
            chunk = max_rows;
        }
        uint32_t bytes = chunk * stride;
        const uint8_t *s = eng->ops.map_source(eng->ops.ctx,
                                               src_dma + (uint64_t)r * stride, bytes);
        if (!s) {
            return 0;
        }
        /* Keep the existing contiguous path. For padded DMA input, still map
         * in bounded batches, but never include row tails in the destination. */
        uint8_t *out = dest + (size_t)r * dst_stride;
        uint32_t count = stride == dst_stride ? 1u : chunk;
        uint32_t width = stride == dst_stride ? bytes : dst_stride;
        for (uint32_t i = 0; i < count; ++i) {
            if (use_neon) zf_grain_copy_u8_fast(out + (size_t)i * dst_stride,
                                               s + (size_t)i * stride, width);
            else memcpy(out + (size_t)i * dst_stride, s + (size_t)i * stride, width);
        }
        r += chunk;
    }
    return 1;
}

static uint32_t hda_align512(uint32_t v)
{
    return (v + 511u) & ~511u;
}

static inline uint64_t hda_win_straddle_pad(uint64_t dma, uint32_t n)
{
    if (!n || dma > UINT64_MAX - (uint64_t)n) {
        return 0u;
    }
    uint64_t end = dma + (uint64_t)n - 1u;
    if (dma >= UINT64_C(0x0840000000) && dma < UINT64_C(0x08C0000000)) {
        if ((dma >> 29) != (end >> 29)) {
            uint64_t next = (dma + UINT64_C(0x20000000)) & ~UINT64_C(0x1FFFFFFF);
            return next - dma;
        }
    } else if (dma >= UINT64_C(0x0A00000000) && dma < UINT64_C(0x0A20000000)) {
        if ((dma >> 28) != (end >> 28)) {
            uint64_t next = (dma + UINT64_C(0x10000000)) & ~UINT64_C(0x0FFFFFFF);
            return next - dma;
        }
    }
    return 0u;
}

static HDA_STRIDE int hda_copy_snapshot_into_slot(const Z8HdfAsyncEngine *eng,
                                       const struct z8_nfsp_allocation *blk,
                                       Z8HdfSlotPlane *main_pl,
                                       Z8HdfSlotPlane *thumb_pl,
                                       int need_uv)
{
    uint32_t cursor = 0u;
    uint32_t cap = blk->actual;

    /* Prove disjointness against full original spans, including padding,
     * before shrinking anything or writing the first destination byte. */
    for (unsigned i = 0u; i < 2u; ++i) {
        const Z8HdfSlotPlane *p = i ? thumb_pl : main_pl;
        if (p && p->present &&
            ((blk->dma < p->source.y_address + p->y_bytes &&
              p->source.y_address < blk->dma + cap) ||
             (blk->dma < p->source.uv_address + p->uv_bytes &&
              p->source.uv_address < blk->dma + cap))) return 0;
    }
    struct z8_photo_descriptor *q = &main_pl->source;
    uint32_t src_y = q->y_stride, src_uv = q->uv_stride;
    /* Only discard trailing columns beyond 8256. Keep padded rows, the
     * original coordinate system and every pixel inside the active ROI. */
    if (src_y > Z8_FILMSIM_MAX_WIDTH || src_uv > Z8_FILMSIM_MAX_WIDTH) {
        if ((uint32_t)q->origin_x + q->width > Z8_FILMSIM_MAX_WIDTH) return 0;
        if (src_y > Z8_FILMSIM_MAX_WIDTH) q->y_stride = Z8_FILMSIM_MAX_WIDTH;
        if (src_uv > Z8_FILMSIM_MAX_WIDTH) q->uv_stride = Z8_FILMSIM_MAX_WIDTH;
        if (q->storage_width > Z8_FILMSIM_MAX_WIDTH) q->storage_width = Z8_FILMSIM_MAX_WIDTH;
        memcpy(main_pl->descriptor + 8u, &q->y_stride, 2u);
        memcpy(main_pl->descriptor + 10u, &q->uv_stride, 2u);
        memcpy(main_pl->descriptor + 12u, &q->storage_width, 2u);
        main_pl->y_bytes = (uint32_t)q->y_stride * q->storage_height;
        main_pl->uv_bytes = (uint32_t)q->uv_stride * q->storage_height;
    }
    if (!main_pl->y_bytes || main_pl->y_bytes > cap) return 0;
    uint32_t thumb_res = (thumb_pl && thumb_pl->present)
                             ? (hda_align512(thumb_pl->y_bytes) + thumb_pl->uv_bytes + 1024u)
                             : 0u;
    uint64_t y_pad = hda_win_straddle_pad(blk->dma, main_pl->y_bytes);
    if (y_pad > 0u && y_pad <= cap) {
        uint32_t yp = hda_align512((uint32_t)y_pad);
        uint32_t need_after = hda_align512(main_pl->y_bytes) + main_pl->uv_bytes + thumb_res;
        if (yp <= cap && need_after <= cap - yp) {
            cursor = yp;
        }
    }
    main_pl->y_cpu = blk->cpu + cursor;
    main_pl->y_dma = blk->dma + cursor;
    cursor += hda_align512(main_pl->y_bytes);
    uint64_t uv_pad = hda_win_straddle_pad(blk->dma + cursor, main_pl->uv_bytes);
    if (uv_pad > 0u && uv_pad <= cap - cursor &&
        main_pl->uv_bytes + thumb_res <= cap - (cursor + (uint32_t)uv_pad)) {
        cursor += (uint32_t)uv_pad;
    }
    if (cursor > cap || !main_pl->uv_bytes || main_pl->uv_bytes > cap - cursor) return 0;
    main_pl->uv_cpu = blk->cpu + cursor;
    main_pl->uv_dma = blk->dma + cursor;
    cursor += main_pl->uv_bytes;
    (void)need_uv;

    if (!hda_copy_plane_rows(eng, main_pl->y_cpu, q->y_address,
                             src_y, q->storage_height, q->y_stride) ||
        !hda_copy_plane_rows(eng, main_pl->uv_cpu, q->uv_address,
                             src_uv, q->storage_height, q->uv_stride)) return 0;
    hda_put64_le(main_pl->descriptor + 24u, main_pl->y_dma);
    hda_put64_le(main_pl->descriptor + 32u, main_pl->uv_dma);

    /* If a valid thumbnail was supplied, commit both or neither. Never
     * silently publish a graded main image with a skipped source thumbnail. */
    if (thumb_pl && thumb_pl->present) {
        uint32_t tcur = hda_align512(cursor);
        uint32_t ty_end = tcur + thumb_pl->y_bytes;
        uint32_t tuv_off = hda_align512(ty_end);
        if (thumb_pl->y_bytes > 0u && thumb_pl->uv_bytes > 0u &&
            tcur <= cap && thumb_pl->y_bytes <= cap - tcur &&
            tuv_off <= cap && thumb_pl->uv_bytes <= cap - tuv_off) {
            thumb_pl->y_cpu = blk->cpu + tcur;
            thumb_pl->y_dma = blk->dma + tcur;
            thumb_pl->uv_cpu = blk->cpu + tuv_off;
            thumb_pl->uv_dma = blk->dma + tuv_off;
            if (hda_copy_plane_rows(eng, thumb_pl->y_cpu, thumb_pl->source.y_address,
                                    thumb_pl->source.y_stride, thumb_pl->source.storage_height,
                                    thumb_pl->source.y_stride) &&
                hda_copy_plane_rows(eng, thumb_pl->uv_cpu, thumb_pl->source.uv_address,
                                    thumb_pl->source.uv_stride, thumb_pl->source.storage_height,
                                    thumb_pl->source.uv_stride)) {
                hda_put64_le(thumb_pl->descriptor + 24u, thumb_pl->y_dma);
                hda_put64_le(thumb_pl->descriptor + 32u, thumb_pl->uv_dma);
            } else {
                return 0;
            }
        } else {
            return 0;
        }
    }
    return 1;
}

/* ---- Non-blocking PhotoDevelop Hook Handlers (ZERO 30-second blocking wait!) ---- */

void z8_hdf_async_init(Z8HdfAsyncEngine *eng, const Z8HdfAsyncOps *ops)
{
    if (!eng) {
        return;
    }
    memset(eng, 0, sizeof(*eng));
    eng->magic = Z8_HDA_MAGIC;
    if (ops) {
        eng->ops = *ops;
    }
    eng->pool_slot_limit = (eng->ops.pool_slot_limit > 0u &&
                            eng->ops.pool_slot_limit <= Z8_HDF_POOL_SLOTS)
                               ? eng->ops.pool_slot_limit
                               : Z8_HDF_POOL_SLOTS;
    eng->slot_bytes = eng->ops.slot_bytes_override
                          ? eng->ops.slot_bytes_override
                          : Z8_HDF_SLOT_BYTES;
    eng->work_slab_bytes = eng->ops.work_slab_bytes_override
                               ? eng->ops.work_slab_bytes_override
                               : Z8_HDF_WORK_SLAB_BYTES;
    eng->playback_reserve_bytes = eng->ops.playback_reserve_override
                                      ? eng->ops.playback_reserve_override
                                      : Z8_HDF_PLAYBACK_RESERVE_BYTES;
    for (unsigned i = 0u; i < Z8_HDF_POOL_SLOTS; ++i) {
        eng->slots[i].state = Z8_HDA_SLOT_UNALLOC;
        eng->slots[i].owner_job = HDA_INVALID_IDX;
    }
    for (unsigned i = 0u; i < Z8_HDF_TRACK_SLOTS; ++i) {
        eng->track[i].job_idx = HDA_INVALID_IDX;
        eng->track[i].defer_idx = HDA_INVALID_IDX;
    }
    hda_lock(eng);
    hda_publish_telem_locked(eng);
    hda_unlock(eng);
}

void z8_hdf_async_set_playback_priority(Z8HdfAsyncEngine *eng, uint32_t active)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return;
    }
    uint32_t v = active ? 1u : 0u;
    uint32_t prev = __atomic_exchange_n(&eng->playback_priority, v, __ATOMIC_ACQ_REL);
    if (v != prev) {
        if (v) {
            __atomic_fetch_add(&eng->playback_yield_events, 1u, __ATOMIC_RELAXED);
        }
        /* Strictly non-blocking trylock telemetry publish (0 ns wait on decoder/PB path!) */
        if (__atomic_exchange_n(&eng->lock, 1u, __ATOMIC_ACQUIRE) == 0u) {
            hda_publish_telem_locked(eng);
            hda_unlock(eng);
        }
    }
}

void z8_hdf_async_on_card_change(Z8HdfAsyncEngine *eng, uint32_t new_epoch)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return;
    }
    hda_lock(eng);
    eng->card_epoch_seen = new_epoch;
    memset(eng->dcf_ring, 0, sizeof(eng->dcf_ring));
    eng->dcf_write_idx = 0u;
    /* Discard queued unstarted / waiting-DCF jobs from old card epoch; NEVER touch active XM6/commit! */
    for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
        Z8HdfAsyncJob *j = &eng->queue[i];
        if (j->state == Z8_HDA_JOB_WAIT_META || j->state == Z8_HDA_JOB_QUEUED ||
            j->state == Z8_HDA_JOB_GRADED_WAIT_META || j->state == Z8_HDA_JOB_GRADED_WAIT_DCF) {
            if (j->card_epoch != new_epoch) {
                if (j->review_pin == 0u) {
                    hda_return_slot_locked(eng, j->pool_slot, 0);
                    j->state = Z8_HDA_JOB_DONE;
                } else {
                    j->abandoned = 1u;
                }
            }
        }
    }
    for (unsigned i = 0u; i < Z8_HDF_DEFER_CAP; ++i) {
        Z8HdfDeferredJob *d = &eng->defer[i];
        if ((d->state == Z8_HDA_DEFER_WAIT_META || d->state == Z8_HDA_DEFER_READY) &&
            d->card_epoch != new_epoch) {
            d->state = Z8_HDA_DEFER_EMPTY;
            if (eng->defer_count > 0u) {
                eng->defer_count -= 1u;
            }
        }
    }
    while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
        eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
        eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
        eng->q_count -= 1u;
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);
}

void z8_hdf_async_on_stop(Z8HdfAsyncEngine *eng)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return;
    }
    __atomic_store_n(&eng->stopped, 1u, __ATOMIC_RELEASE);
    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_DEFER_CAP; ++i) {
        if (eng->defer[i].state == Z8_HDA_DEFER_WAIT_META ||
            eng->defer[i].state == Z8_HDA_DEFER_READY) {
            eng->defer[i].state = Z8_HDA_DEFER_EMPTY;
            if (eng->defer_count > 0u) {
                eng->defer_count -= 1u;
            }
        }
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);
    (void)z8_hdf_async_hard_suspend(eng, 1500u);
}

static int hda_any_inflight_locked(const Z8HdfAsyncEngine *eng)
{
    if (eng->pool_growing || eng->telem_shadow.xm6_in_flight ||
        eng->telem_shadow.commit_in_flight ||
        eng->review_fast.state == Z8_HDA_REV_RUNNING) {
        return 1;
    }
    for (unsigned i = 0u; i < Z8_HDF_POOL_SLOTS; ++i) {
        uint32_t st = eng->slots[i].state;
        if (st == Z8_HDA_SLOT_CAPTURING || st == Z8_HDA_SLOT_XM6_RUNNING ||
            st == Z8_HDA_SLOT_COMMITTING) {
            return 1;
        }
    }
    for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
        if (eng->queue[i].state != Z8_HDA_JOB_EMPTY && eng->queue[i].review_pin != 0u) {
            return 1;
        }
    }
    for (unsigned i = 0u; i < Z8_HDF_DEFER_CAP; ++i) {
        if (eng->defer[i].state == Z8_HDA_DEFER_RUNNING) {
            return 1;
        }
    }
    return 0;
}

static void hda_demote_job_to_defer_locked(Z8HdfAsyncEngine *eng, const Z8HdfAsyncJob *j)
{
    if (!j || j->abandoned || !j->main_jpeg_cap.valid || !j->stock_bytes ||
        __atomic_load_n(&eng->stopped, __ATOMIC_ACQUIRE) ||
        !eng->ops.hw_jpeg_decode || eng->defer_count >= Z8_HDF_DEFER_CAP) {
        return;
    }
    for (uint32_t k = 0u; k < Z8_HDF_DEFER_CAP; ++k) {
        if (eng->defer[k].state == Z8_HDA_DEFER_EMPTY) {
            Z8HdfDeferredJob *d = &eng->defer[k];
            memset(d, 0, sizeof(*d));
            d->state = Z8_HDA_DEFER_READY;
            d->shot_seq = j->shot_seq;
            d->outer = j->outer;
            d->enqueue_us = j->enqueue_us;
            d->card_epoch = j->card_epoch;
            d->ticket_floor = j->ticket_floor;
            d->dcf_try_after_gen = j->dcf_try_after_gen;
            d->want_lut = j->want_lut;
            d->want_hdf = j->want_hdf;
            d->want_grain = j->want_grain;
            d->review_priority = j->review_priority;
            d->cleanup_seen = j->cleanup_seen;
            d->cfg = j->cfg;
            d->thumb_meta = j->thumb_plane;
            d->preview_meta = j->preview_meta;
            d->small_meta = j->small_meta;
            d->main_jpeg_cap = j->main_jpeg_cap;
            d->thumb_jpeg_cap = j->thumb_jpeg_cap;
            d->preview_jpeg_cap = j->preview_jpeg_cap;
            d->small_jpeg_cap = j->small_jpeg_cap;
            d->stock_bytes = j->stock_bytes;
            d->stock_digest = j->stock_digest;
            eng->defer_count += 1u;
            eng->telem_shadow.deferred_enqueued += 1u;
            return;
        }
    }
}

uint32_t z8_hdf_async_hard_suspend(Z8HdfAsyncEngine *eng, uint32_t max_wait_ms)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return 0u;
    }
    __atomic_store_n(&eng->hard_suspend, 1u, __ATOMIC_RELEASE);

    hda_lock(eng);
    eng->telem_shadow.hard_suspends += 1u;
    /* Release RAM slots for Movie mode: if hw_jpeg_decode is available (and not shutting down),
     * demote ready RAM jobs into 0-RAM Flag Queue so 100% of burst shots survive Photo->Movie->Photo! */
    for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
        Z8HdfAsyncJob *j = &eng->queue[i];
        if (j->state == Z8_HDA_JOB_WAIT_META || j->state == Z8_HDA_JOB_QUEUED ||
            j->state == Z8_HDA_JOB_GRADED_WAIT_META || j->state == Z8_HDA_JOB_GRADED_WAIT_DCF) {
            hda_demote_job_to_defer_locked(eng, j);
            if (j->review_pin == 0u) {
                hda_return_slot_locked(eng, j->pool_slot, 0);
                j->state = Z8_HDA_JOB_DONE;
            } else {
                j->abandoned = 1u;
            }
        }
    }
    while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
        eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
        eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
        eng->q_count -= 1u;
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);

    /* Wait bounded for any in-flight CAPTURING / XM6_RUNNING / COMMITTING job to finish safely
     * (Resource Isolation: NEVER rip buffers out from under XM6 DMA or HW JPEG!). */
    uint64_t t0 = hda_now_us(eng);
    for (uint32_t waited = 0u; ; waited += 2u) {
        hda_lock(eng);
        /* Also reclaim any jobs that transitioned to GRADED_WAIT_DCF/META during wait */
        for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
            Z8HdfAsyncJob *j = &eng->queue[i];
            if ((j->state == Z8_HDA_JOB_GRADED_WAIT_DCF || j->state == Z8_HDA_JOB_GRADED_WAIT_META) &&
                j->review_pin == 0u) {
                hda_demote_job_to_defer_locked(eng, j);
                hda_return_slot_locked(eng, j->pool_slot, 0);
                j->state = Z8_HDA_JOB_DONE;
            }
        }
        while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
            eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
            eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
            eng->q_count -= 1u;
        }
        int busy = hda_any_inflight_locked(eng);
        hda_unlock(eng);
        if (!busy) {
            break;
        }
        uint64_t now = hda_now_us(eng);
        if ((t0 && now >= t0 && (now - t0) >= (uint64_t)max_wait_ms * UINT64_C(1000)) ||
            waited >= max_wait_ms) {
            break;
        }
        hda_sleep_ms(eng, 2u);
    }

    /* Detach every FREE slab under lock and release outside lock (never free QUARANTINED!) */
    struct z8_nfsp_allocation to_free[Z8_HDF_POOL_SLOTS + 1u];
    unsigned n_free = 0u;
    uint32_t rc = 0u;

    hda_lock(eng);
    int still_inflight = hda_any_inflight_locked(eng);
    for (unsigned i = 0u; i < Z8_HDF_POOL_SLOTS; ++i) {
        if (eng->slots[i].state == Z8_HDA_SLOT_FREE && eng->slots[i].blk.handle) {
            to_free[n_free++] = eng->slots[i].blk;
            memset(&eng->slots[i].blk, 0, sizeof(eng->slots[i].blk));
            eng->slots[i].state = Z8_HDA_SLOT_UNALLOC;
        } else if (eng->slots[i].state == Z8_HDA_SLOT_QUARANTINED && eng->slots[i].blk.handle) {
            if (rc < 2u) rc = 2u;
        } else if (eng->slots[i].blk.handle) {
            rc = 1u;
        }
    }
    if (!still_inflight && eng->work_slab_ready && eng->work_slab.handle) {
        to_free[n_free++] = eng->work_slab;
        memset(&eng->work_slab, 0, sizeof(eng->work_slab));
        eng->work_slab_ready = 0u;
    } else if (eng->work_slab.handle) {
        rc = 1u;
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);

    if (eng->ops.release_slab) {
        for (unsigned i = 0u; i < n_free; ++i) {
            eng->ops.release_slab(eng->ops.ctx, &to_free[i]);
        }
    }
    return rc;
}

void z8_hdf_async_hard_resume(Z8HdfAsyncEngine *eng)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return;
    }
    __atomic_store_n(&eng->hard_suspend, 0u, __ATOMIC_RELEASE);
}

void z8_hdf_async_release_if_dormant(Z8HdfAsyncEngine *eng)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return;
    }
    struct z8_nfsp_allocation to_free[Z8_HDF_POOL_SLOTS + 1u];
    unsigned n_free = 0u;

    hda_lock(eng);
    if (eng->q_count == 0u && eng->defer_count == 0u && !hda_any_inflight_locked(eng)) {
        for (unsigned i = 0u; i < Z8_HDF_POOL_SLOTS; ++i) {
            if (eng->slots[i].state == Z8_HDA_SLOT_FREE && eng->slots[i].blk.handle) {
                to_free[n_free++] = eng->slots[i].blk;
                memset(&eng->slots[i].blk, 0, sizeof(eng->slots[i].blk));
                eng->slots[i].state = Z8_HDA_SLOT_UNALLOC;
            }
        }
        if (eng->work_slab_ready && eng->work_slab.handle) {
            to_free[n_free++] = eng->work_slab;
            memset(&eng->work_slab, 0, sizeof(eng->work_slab));
            eng->work_slab_ready = 0u;
        }
        if (n_free > 0u) {
            hda_publish_telem_locked(eng);
        }
    }
    hda_unlock(eng);

    if (eng->ops.release_slab) {
        for (unsigned i = 0u; i < n_free; ++i) {
            eng->ops.release_slab(eng->ops.ctx, &to_free[i]);
        }
    }
}

int z8_hdf_async_is_busy(Z8HdfAsyncEngine *eng)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return 0;
    }
    hda_lock(eng);
    int busy = (eng->q_count > 0u) || (eng->defer_count > 0u) || hda_any_inflight_locked(eng);
    hda_unlock(eng);
    return busy;
}

void z8_hdf_async_on_resize(Z8HdfAsyncEngine *eng, uint64_t ctx,
                            const Z8FilmSimConfig *cfg, uint32_t shot_seq,
                            int want_lut, int want_hdf, int want_grain)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !ctx || !eng->ops.read_ram) {
        return;
    }
    int dormant_shot = (hda_standby_active(eng) || !cfg || (!want_lut && !want_hdf && !want_grain));

    uint64_t outer = 0u, metadata = 0u;
    uint32_t ctx_word = 0u, outer_word = 0u;
    if (!eng->ops.read_ram(eng->ops.ctx, ctx + 0x18u, &outer, 8u) || !outer ||
        !eng->ops.read_ram(eng->ops.ctx, ctx, &ctx_word, 4u) ||
        !eng->ops.read_ram(eng->ops.ctx, outer + 0x790u, &metadata, 8u) || !metadata ||
        !eng->ops.read_ram(eng->ops.ctx, outer + 0x10u, &outer_word, 4u)) {
        return;
    }

    uint32_t tfloor = eng->ops.current_ticket_gen
                          ? eng->ops.current_ticket_gen(eng->ops.ctx)
                          : 0u;
    uint32_t cepoch = eng->ops.current_card_epoch
                          ? eng->ops.current_card_epoch(eng->ops.ctx)
                          : eng->card_epoch_seen;

    hda_lock(eng);
    /* Do NOT clamp prev->ticket_ceiling on subsequent on_resize(): in RAW+JPEG bursts
     * with Live Photo OFF, an intervening .NEF open bumps ticket_generation before the
     * previous shot's .JPG opens, which falsely locked out the .JPG for 15 s.
     * Exact file identity is proven by coding-stream hda_match_stock() with candidate retry. */
    int pick = -1;
    for (int i = 0; i < (int)Z8_HDF_TRACK_SLOTS; ++i) {
        if (eng->track[i].active && eng->track[i].outer == outer) {
            pick = i;
            break;
        }
        if (!eng->track[i].active && pick < 0) {
            pick = i;
        }
    }
    if (pick < 0) {
        /* Evict oldest completed tracker slot if all 8 active */
        pick = 0;
        for (int i = 1; i < (int)Z8_HDF_TRACK_SLOTS; ++i) {
            if ((int32_t)(eng->track[i].shot_seq - eng->track[pick].shot_seq) < 0) {
                pick = i;
            }
        }
    }
    Z8HdfTrackSlot *tr = &eng->track[pick];
    memset(tr, 0, sizeof(*tr));
    tr->active = 1u;
    tr->dormant_only = (uint32_t)(dormant_shot ? 1u : 0u);
    tr->shot_seq = shot_seq;
    tr->context = ctx;
    tr->outer = outer;
    tr->metadata = metadata;
    tr->context_word = ctx_word;
    tr->outer_word = outer_word;
    tr->card_epoch = cepoch;
    tr->ticket_floor = tfloor;
    tr->want_lut = (uint32_t)(want_lut ? 1u : 0u);
    tr->want_hdf = (uint32_t)(want_hdf ? 1u : 0u);
    tr->want_grain = (uint32_t)(want_grain ? 1u : 0u);
    tr->job_idx = HDA_INVALID_IDX;
    tr->defer_idx = HDA_INVALID_IDX;
    if (cfg) {
        tr->cfg = *cfg;
    }
    if (dormant_shot) {
        eng->telem_shadow.bypass_dormant += 1u;
        hda_publish_telem_locked(eng);
    }
    hda_unlock(eng);
}

void z8_hdf_async_on_wait(Z8HdfAsyncEngine *eng, uint64_t outer,
                          uint32_t event, uint64_t result)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !outer) {
        return;
    }
    uint32_t bit = (event == 0x80000u) ? 1u :
                   (event == 0x40000u) ? 2u :
                   (event == 0x200000u) ? 4u :
                   (event == 0x40u) ? 8u : 0u;
    if (!bit) {
        return;
    }
    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_TRACK_SLOTS; ++i) {
        if (eng->track[i].active && eng->track[i].outer == outer) {
            eng->track[i].wait_seen |= bit;
            if (!(result & 1u)) {
                eng->track[i].wait_failed = 1u;
            }
            break;
        }
    }
    hda_unlock(eng);
}

static __attribute__((noinline)) void hda_on_thumbnail_resize_active(
    Z8HdfAsyncEngine *eng, uint64_t outer, uint64_t ctx, uint64_t result)
{
    struct z8_photo_snapshot before;
    memset(&before, 0, sizeof(before));
    int ok_before = (result == 1u) &&
                    z8_photo_snapshot_outer_read(eng->ops.read_ram, eng->ops.ctx, outer, &before);

    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_TRACK_SLOTS; ++i) {
        if (eng->track[i].active && eng->track[i].outer == outer && eng->track[i].context == ctx) {
            eng->track[i].thumb_seen = 1u;
            eng->track[i].thumb_result = (uint32_t)result;
            if (ok_before) {
                eng->track[i].before_border = before;
            }
            break;
        }
    }
    hda_unlock(eng);
}

void z8_hdf_async_on_thumbnail_resize(Z8HdfAsyncEngine *eng, uint64_t outer,
                                      uint64_t result)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !outer || !eng->ops.read_ram) {
        return;
    }
    uint64_t ctx = 0u;
    int dormant = 1;
    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_TRACK_SLOTS; ++i) {
        if (eng->track[i].active && eng->track[i].outer == outer) {
            ctx = eng->track[i].context;
            dormant = (int)eng->track[i].dormant_only;
            break;
        }
    }
    hda_unlock(eng);
    if (!ctx || dormant) {
        return;
    }
    hda_on_thumbnail_resize_active(eng, outer, ctx, result);
}

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(FILMSIM_HOST_TEST)
#define HDA_SPLICE_SEC __attribute__((section(".face_vault.hda_splice"), noinline, minsize))
#define HDA_DS_SEC     __attribute__((section(".face_vault.hda_ds"), noinline, minsize))
#define HDA_REVIEW_SEC __attribute__((section(".face_vault.hda_review"), noinline, minsize))
#define HDA_COMMIT_SEC __attribute__((section(".ai_core.r111.hda_commit"), noinline, minsize))
#define HDA_DEFER_SEC  __attribute__((section(".ai_core.r111.hda_defer"), noinline, minsize))
#define HDA_REV_SEC    __attribute__((section(".r463_ext.hda_revfast"), noinline, minsize))
#define HDA_MPF_SEC    __attribute__((section(".face_ux_font.hda_mpf"), noinline, minsize))
#else
#define HDA_SPLICE_SEC
#define HDA_DS_SEC
#define HDA_REVIEW_SEC
#define HDA_COMMIT_SEC
#define HDA_DEFER_SEC
#define HDA_REV_SEC
#define HDA_MPF_SEC
#endif

static HDA_COMMIT_SEC void hda_capture_mpf_meta(const Z8HdfAsyncEngine *eng,
                                                const struct z8_photo_snapshot *snap_ptr,
                                                const struct z8_photo_snapshot *before_border,
                                                Z8HdfSlotPlane *preview_meta,
                                                Z8HdfSlotPlane *small_meta);

static inline uint32_t hda_pick_preview_role(const struct z8_photo_snapshot *snap)
{
    const struct z8_photo_source_snapshot *m = &snap->sources[Z8_PHOTO_MEDIUM];
    if (m->present && m->firmware_done_flag == 1u &&
        m->decoded.y_address != 0u && m->decoded.width >= 16u) {
        return Z8_PHOTO_MEDIUM;
    }
    return Z8_PHOTO_PREVIEW;
}

/* ZERO-BLOCKING thumbnail hook: snapshots NV16 into an owned independent pool slot,
 * enqueues into FIFO, and returns IMMEDIATELY (NEVER waits for XM6 or NEON HDF!).
 * Defensive guard: if 10-bit 4:2:0 HIF/HLG (format=2, layout=1) ever reaches HDA1,
 * releases tracker cleanly (0 B alloc, 0 errors, 0 bypass_dormant bump). */
/* Active-shot heavy path split out as noinline so dormant/RAW-only shots never
 * allocate ~2.5 KiB (Z8HdfTrackSlot + z8_photo_snapshot + 4x Z8HdfSlotPlane)
 * on Nikon's stock PhotoDevelop task stack during 20 fps bursts. */
static __attribute__((noinline)) int hda_on_thumbnail_active(Z8HdfAsyncEngine *eng, uint64_t ctx)
{
    uint64_t t_enter = hda_now_us(eng);

    /* 1. Lookup tracker entry under lock */
    Z8HdfTrackSlot tr_copy;
    int tr_idx = -1;
    hda_lock(eng);
    for (int i = 0; i < (int)Z8_HDF_TRACK_SLOTS; ++i) {
        if (eng->track[i].active && eng->track[i].context == ctx) {
            tr_idx = i;
            tr_copy = eng->track[i];
            break;
        }
    }
    hda_unlock(eng);
    if (tr_idx < 0 || tr_copy.dormant_only) {
        return 0;
    }

    /* 2. Read stock descriptor addresses (fast ~200 ns RAM read even for dormant/backpressured shots
     *    so Job 1 Main JPEG ordinal stays 100% locked 1-for-1 with closed DSC_xxxx.JPG!). */
    struct z8_photo_snapshot local_snap;
    struct z8_photo_snapshot *snap_ptr = &local_snap;
    memset(snap_ptr, 0, sizeof(*snap_ptr));
    int snap_ok = z8_photo_snapshot_read(eng->ops.read_ram, eng->ops.ctx, ctx, snap_ptr) &&
                  snap_ptr->outer == tr_copy.outer &&
                  snap_ptr->metadata == tr_copy.metadata &&
                  snap_ptr->context_word == tr_copy.context_word &&
                  snap_ptr->outer_word10 == tr_copy.outer_word &&
                  snap_ptr->sources[Z8_PHOTO_MAIN].present;

    /* Defensive coexistence guard: 10-bit 4:2:0 HIF/HLG (format=2, layout=1)
     * MUST skip HDA1 completely (never touch jpg_shot_seq, pool, or .HIF files). */
    if (snap_ok && z8_photo_is_hif10(&snap_ptr->sources[Z8_PHOTO_MAIN].decoded)) {
        hda_lock(eng);
        if (eng->track[tr_idx].active && eng->track[tr_idx].context == ctx) {
            eng->track[tr_idx].active = 0u;
            eng->track[tr_idx].job_idx = HDA_INVALID_IDX;
            eng->track[tr_idx].defer_idx = HDA_INVALID_IDX;
        }
        hda_unlock(eng);
        return 0;
    }

    if (snap_ok) {
        hda_lock(eng);
        if (eng->track[tr_idx].active && eng->track[tr_idx].context == ctx) {
            eng->track[tr_idx].main_desc_va = snap_ptr->sources[Z8_PHOTO_MAIN].descriptor_address;
            if (snap_ptr->sources[Z8_PHOTO_THUMBNAIL].present) {
                eng->track[tr_idx].thumb_desc_va = snap_ptr->sources[Z8_PHOTO_THUMBNAIL].descriptor_address;
            }
            {
                uint32_t prev_role = hda_pick_preview_role(snap_ptr);
                if (snap_ptr->sources[prev_role].present) {
                    eng->track[tr_idx].preview_desc_va = snap_ptr->sources[prev_role].descriptor_address;
                }
            }
            if (snap_ptr->sources[Z8_PHOTO_SMALL].present) {
                eng->track[tr_idx].small_desc_va = snap_ptr->sources[Z8_PHOTO_SMALL].descriptor_address;
            }
        }
        hda_unlock(eng);
    }

    if (tr_copy.dormant_only) {
        return 0;
    }

    if (hda_standby_active(eng) ||
        tr_copy.wait_seen != Z8_NFSP_WAIT_ALL || tr_copy.wait_failed ||
        !tr_copy.thumb_seen || tr_copy.thumb_result != 1u) {
        hda_lock(eng);
        if (eng->track[tr_idx].active && eng->track[tr_idx].context == ctx) {
            eng->track[tr_idx].dormant_only = 1u;
        }
        eng->telem_shadow.bypass_dormant += 1u;
        hda_publish_telem_locked(eng);
        hda_unlock(eng);
        return 0;
    }

    if (!snap_ok || snap_ptr->sources[Z8_PHOTO_AUX].present) {
        hda_lock(eng);
        if (eng->track[tr_idx].active && eng->track[tr_idx].context == ctx) {
            eng->track[tr_idx].dormant_only = 1u;
        }
        eng->telem_shadow.last_error = Z8_HDA_ERR_SNAPSHOT;
        eng->telem_shadow.bypass_dormant += 1u;
        hda_publish_telem_locked(eng);
        hda_unlock(eng);
        return 0;
    }

    Z8HdfSlotPlane main_pl, thumb_pl, preview_meta, small_meta;
    memset(&main_pl, 0, sizeof(main_pl));
    memset(&thumb_pl, 0, sizeof(thumb_pl));
    memset(&preview_meta, 0, sizeof(preview_meta));
    memset(&small_meta, 0, sizeof(small_meta));
    if (!hda_validate_source_plane(eng, &snap_ptr->sources[Z8_PHOTO_MAIN], &main_pl) ||
        main_pl.roi_w < 16u || main_pl.roi_h < 16u) {
        hda_lock(eng);
        if (eng->track[tr_idx].active && eng->track[tr_idx].context == ctx) {
            eng->track[tr_idx].dormant_only = 1u;
        }
        eng->telem_shadow.last_error = Z8_HDA_ERR_SNAPSHOT;
        eng->telem_shadow.bypass_dormant += 1u;
        hda_publish_telem_locked(eng);
        hda_unlock(eng);
        return 0;
    }
    if (snap_ptr->sources[Z8_PHOTO_THUMBNAIL].present &&
        hda_validate_source_plane(eng, &snap_ptr->sources[Z8_PHOTO_THUMBNAIL], &thumb_pl)) {
        const struct z8_photo_descriptor *b = &tr_copy.before_border.sources[Z8_PHOTO_THUMBNAIL].decoded;
        if (tr_copy.before_border.sources[Z8_PHOTO_THUMBNAIL].present &&
            b->y_address == thumb_pl.source.y_address &&
            b->uv_address == thumb_pl.source.uv_address &&
            b->width > 0u && b->height > 0u &&
            (uint32_t)b->origin_x + b->width <= b->storage_width &&
            (uint32_t)b->origin_y + b->height <= b->storage_height) {
            thumb_pl.roi_x = b->origin_x;
            thumb_pl.roi_y = b->origin_y;
            thumb_pl.roi_w = b->width;
            thumb_pl.roi_h = b->height;
        }
    }
    /* Record MPF[2] (1620x1080 PREVIEW) & MPF[1] (640x424 SMALL) geometry/descriptors only
     * (0 B slot pixel copy at hook time; background worker downsamples from graded main_plane). */
    hda_capture_mpf_meta(eng, snap_ptr, &tr_copy.before_border, &preview_meta, &small_meta);

    /* 3. Claim independent pool slot (O(1) reuse or reserve-guarded lazy carve).
     *    If all 3 RAM slots are busy during a high-speed burst, flag the shot into the
     *    0-RAM Overflow Burst Flag Queue (decoded later via native z8_jdec 0x40c9bb44)
     *    so continuous bursts suffer ZERO dropped HDF/Grain shots and ZERO shutter lag! */
    int want_hdf = tr_copy.want_hdf ? 1 : z8_filmsim_cfg_needs_hdf(&tr_copy.cfg);
    int want_grain = tr_copy.want_grain ? 1 : z8_filmsim_cfg_needs_grain(&tr_copy.cfg);
    int want_lut = tr_copy.want_lut ? 1 : 0;
#if HDA_HAS_V71R7_LUT
    if (!want_lut) {
        want_lut = v71r7_lut_is_active_for(V71R7_LUT_STAGE_STILL, 0, 0);
    }
#endif
    struct z8_nfsp_allocation slot_blk;
    memset(&slot_blk, 0, sizeof(slot_blk));
    uint32_t slot_idx = hda_claim_slot_for_capture(eng, &slot_blk, 0);
    if (slot_idx == HDA_INVALID_IDX) {
        int deferred_ok = 0;
        hda_lock(eng);
        if (!hda_standby_active(eng) && eng->ops.hw_jpeg_decode &&
            eng->defer_count < Z8_HDF_DEFER_CAP &&
            eng->track[tr_idx].active && eng->track[tr_idx].shot_seq == tr_copy.shot_seq &&
            eng->track[tr_idx].outer == tr_copy.outer &&
            eng->track[tr_idx].job_idx == HDA_INVALID_IDX &&
            eng->track[tr_idx].defer_idx == HDA_INVALID_IDX) {
            uint32_t didx = HDA_INVALID_IDX;
            for (uint32_t k = 0u; k < Z8_HDF_DEFER_CAP; ++k) {
                if (eng->defer[k].state == Z8_HDA_DEFER_EMPTY) {
                    didx = k;
                    break;
                }
            }
            if (didx != HDA_INVALID_IDX) {
                Z8HdfDeferredJob *d = &eng->defer[didx];
                memset(d, 0, sizeof(*d));
                d->state = Z8_HDA_DEFER_WAIT_META;
                d->shot_seq = tr_copy.shot_seq;
                d->outer = tr_copy.outer;
                d->enqueue_us = hda_now_us(eng);
                d->card_epoch = tr_copy.card_epoch;
                d->ticket_floor = tr_copy.ticket_floor;
                d->want_lut = (uint32_t)(want_lut ? 1u : 0u);
                d->want_hdf = (uint32_t)(want_hdf ? 1u : 0u);
                d->want_grain = (uint32_t)(want_grain ? 1u : 0u);
                d->cfg = tr_copy.cfg;
                d->thumb_meta = thumb_pl;
                d->preview_meta = preview_meta;
                d->small_meta = small_meta;
                eng->defer_count += 1u;
                eng->track[tr_idx].defer_idx = didx;
                eng->telem_shadow.enqueued_total += 1u;
                eng->telem_shadow.deferred_enqueued += 1u;
                eng->telem_shadow.last_shot_seq = tr_copy.shot_seq;
                deferred_ok = 1;
            }
        }
        if (!deferred_ok) {
            eng->telem_shadow.backpressure_drops += 1u;
            eng->telem_shadow.last_error = Z8_HDA_ERR_BACKPRESSURE;
            if (eng->track[tr_idx].active && eng->track[tr_idx].context == ctx) {
                eng->track[tr_idx].dormant_only = 1u;
            }
        }
        uint64_t dt = hda_now_us(eng) - t_enter;
        if (dt > eng->telem_shadow.max_hook_us) eng->telem_shadow.max_hook_us = dt;
        hda_publish_telem_locked(eng);
        hda_unlock(eng);
        return deferred_ok;
    }

    /* 4. Fast bounded NV16 snapshot copy into owned private pool slot (decouples from stock!) */
    uint64_t t_cp0 = hda_now_us(eng);
    int copied = hda_copy_snapshot_into_slot(eng, &slot_blk, &main_pl, &thumb_pl,
                                             want_lut || want_hdf);
    uint64_t t_cp1 = hda_now_us(eng);
    if (!copied) {
        hda_lock(eng);
        hda_return_slot_locked(eng, slot_idx, 0);
        eng->telem_shadow.last_error = Z8_HDA_ERR_COPY;
        eng->telem_shadow.backpressure_drops += 1u;
        if (eng->track[tr_idx].active && eng->track[tr_idx].context == ctx) {
            eng->track[tr_idx].dormant_only = 1u;
        }
        hda_publish_telem_locked(eng);
        hda_unlock(eng);
        return 0;
    }

    /* Flush copied NV16 to DRAM so XM6 Core 0 can read it immediately without stale cache lines */
    if (eng->ops.clean_dcache) {
        (void)eng->ops.clean_dcache(eng->ops.ctx, main_pl.y_cpu, main_pl.y_bytes);
        (void)eng->ops.clean_dcache(eng->ops.ctx, main_pl.uv_cpu, main_pl.uv_bytes);
        if (thumb_pl.present) {
            (void)eng->ops.clean_dcache(eng->ops.ctx, thumb_pl.y_cpu, thumb_pl.y_bytes);
            (void)eng->ops.clean_dcache(eng->ops.ctx, thumb_pl.uv_cpu, thumb_pl.uv_bytes);
        }
    }
    uint64_t t_cl1 = hda_now_us(eng);
    {
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        if (t_cp1 >= t_cp0) z8_fpt_set(&fpt->hda_last_copy_us, z8_fpt_clamp_us(t_cp1 - t_cp0));
        if (t_cl1 >= t_cp1) z8_fpt_set(&fpt->hda_last_clean_us, z8_fpt_clamp_us(t_cl1 - t_cp1));
        z8_fpt_set(&fpt->hda_last_slot_idx, slot_idx);
        z8_fpt_touch(fpt);
    }

    /* 5. Enqueue into bounded FIFO in strict monotonic capture order */
    int enqueued = 0;
    hda_lock(eng);
    if (!hda_standby_active(eng) && eng->q_count < Z8_HDF_QUEUE_CAP &&
        eng->track[tr_idx].active && eng->track[tr_idx].shot_seq == tr_copy.shot_seq &&
        eng->track[tr_idx].outer == tr_copy.outer && eng->track[tr_idx].job_idx == HDA_INVALID_IDX) {
        uint32_t jidx = eng->q_tail;
        Z8HdfAsyncJob *j = &eng->queue[jidx];
        memset(j, 0, sizeof(*j));
        j->state = Z8_HDA_JOB_WAIT_META;
        j->shot_seq = tr_copy.shot_seq;
        j->outer = tr_copy.outer;
        j->enqueue_us = hda_now_us(eng);
        j->card_epoch = tr_copy.card_epoch;
        j->ticket_floor = tr_copy.ticket_floor;
        j->pool_slot = slot_idx;
        j->want_lut = (uint32_t)(want_lut ? 1u : 0u);
        j->want_hdf = (uint32_t)(want_hdf ? 1u : 0u);
        j->want_grain = (uint32_t)(want_grain ? 1u : 0u);
        j->need_uv = (uint32_t)((want_lut || want_hdf) ? 1u : 0u);
        j->cfg = tr_copy.cfg;
        j->main_plane = main_pl;
        j->thumb_plane = thumb_pl;
        j->preview_meta = preview_meta;
        j->small_meta = small_meta;

        eng->q_tail = (eng->q_tail + 1u) % Z8_HDF_QUEUE_CAP;
        eng->q_count += 1u;

        eng->slots[slot_idx].state = Z8_HDA_SLOT_QUEUED;
        eng->slots[slot_idx].owner_job = jidx;

        if (eng->track[tr_idx].active && eng->track[tr_idx].outer == tr_copy.outer) {
            eng->track[tr_idx].job_idx = jidx;
        }
        eng->telem_shadow.enqueued_total += 1u;
        eng->telem_shadow.last_shot_seq = tr_copy.shot_seq;
        enqueued = 1;
    } else {
        hda_return_slot_locked(eng, slot_idx, 0);
        eng->telem_shadow.backpressure_drops += 1u;
        eng->telem_shadow.last_error = Z8_HDA_ERR_BACKPRESSURE;
    }
    uint64_t dt_end = hda_now_us(eng) - t_enter;
    if (dt_end > eng->telem_shadow.max_hook_us) {
        eng->telem_shadow.max_hook_us = dt_end;
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);
    return enqueued;
}

int z8_hdf_async_on_thumbnail(Z8HdfAsyncEngine *eng, uint64_t ctx)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !ctx || !eng->ops.read_ram) {
        return 0;
    }
    int active_shot = 0;
    hda_lock(eng);
    for (int i = 0; i < (int)Z8_HDF_TRACK_SLOTS; ++i) {
        if (eng->track[i].active && eng->track[i].context == ctx) {
            active_shot = !eng->track[i].dormant_only;
            break;
        }
    }
    hda_unlock(eng);
    if (!active_shot) {
        return 0;
    }
    return hda_on_thumbnail_active(eng, ctx);
}

#if defined(__aarch64__) && !defined(FILMSIM_HOST_TEST)
#define HDA_ID __attribute__((section(".ai_core.r111.hda_identity"), noinline, minsize))
#else
#define HDA_ID
#endif

/* The Nikon wrapper prepends EXIF/MPF to the encoder stream. Exclude APP/COM
 * segments on both sides; never substitute a path or counter for the stream. */
static HDA_COMMIT_SEC uint32_t hda_code_start(const uint8_t *p, uint32_t n)
{
    if (n < 8u || rd_u16_be(p) != 0xffd8u) return 0;
    uint32_t i = 2;
    while (i + 4u <= n && p[i] == 0xffu) {
        uint8_t m = p[i + 1u];
        if ((m & 0xf0u) != 0xe0u && m != 0xfeu)
            return (m >= 0xc0u && m <= 0xddu) ? i : 0u;
        uint32_t len = rd_u16_be(p + i + 2u);
        if (len < 2u) return 0;
        i += 2u + len;
    }
    return 0;
}

/* Non-cryptographic fingerprint of every 64-bit word and final partial
 * word. Split only at multiples of eight from the coding stream start. */
static HDA_COMMIT_SEC uint64_t hda_digest(uint64_t h, const uint8_t *p, uint32_t n)
{
    while (n >= 8u) {
        h = (h ^ hda_u64_le(p)) * UINT64_C(0x9e3779b185ebca87);
        p += 8u;
        n -= 8u;
    }
    while (n--) h = (h ^ *p++) * UINT64_C(0x100000001b3);
    return h;
}

/* Called immediately on the successful stock encoder return. All original
 * DMA accesses go through the checked cache-maintained platform mapper. */
static HDA_ID uint32_t hda_capture_stock(Z8HdfAsyncEngine *eng,
                                         const Z8HdfHwJpegCapture *cap,
                                         uint64_t *digest)
{
    uint64_t t_h0 = hda_now_us(eng);
    uint64_t desc = hda_u64_le(cap->params + 16u), out[3];
    if (!desc || !eng->ops.map_source || !eng->ops.read_ram ||
        !eng->ops.read_ram(eng->ops.ctx, desc, out, sizeof(out))) return 0;
    uint64_t dma = out[1];
    uint32_t n = (uint32_t)out[2];
    if (!dma || dma > UINT64_MAX - n || n < 16u || n > cap->out_cap ||
        n > Z8_HDF_WORK_JPEG_CAP) return 0;
    uint32_t k = n > 0x78000u ? 0x78000u : n;
    const uint8_t *first = eng->ops.map_source(eng->ops.ctx, dma, k);
    if (!first) return 0;
    uint32_t skip = hda_code_start(first, k);
    if (!skip || n - skip < 8u) return 0;
    uint64_t h = 0;
    /* Match digest boundaries to the file reader independently of APP length.
     * Keep DMA maps aligned by including prefix bytes at each chunk boundary. */
    for (uint32_t i = skip; i < n;) {
        uint32_t base = i & ~63u, lead = i - base;
        uint32_t take = n - i > 0x77000u ? 0x77000u : n - i;
        if (n - i - take == 1u) take -= 8u;
        const uint8_t *p = (base == 0u && lead + take <= k) ? first :
            eng->ops.map_source(eng->ops.ctx, dma + base, lead + take);
        if (!p) return 0;
        h = hda_digest(h, p + lead, take);
        i += take;
        if (i == n && rd_u16_be(p + lead + take - 2u) != 0xffd9u) return 0;
    }
    *digest = h;
    uint64_t t_h1 = hda_now_us(eng);
    if (t_h1 >= t_h0) {
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        z8_fpt_set(&fpt->hda_last_hash_us, z8_fpt_clamp_us(t_h1 - t_h0));
        z8_fpt_touch(fpt);
    }
    return n - skip;
}

static HDA_ID int hda_match_stock(Z8HdfAsyncEngine *eng, const Z8HdfAsyncJob *j,
                                   int fd, uint8_t *scratch, size_t capacity,
                                   uint64_t actual_size)
{
    const Z8HdfFileOps *f = &eng->ops.file_ops;
    void *ctx = eng->ops.ctx;
    uint64_t t_m0 = hda_now_us(eng);
    uint64_t pos;
    size_t got;
    capacity &= ~(size_t)7u;
    if (!f->seek || !eng->ops.current_card_epoch || !j->stock_bytes ||
        actual_size != j->dcf_orig_size || capacity < 8u || capacity > UINT32_MAX ||
        j->card_epoch != eng->ops.current_card_epoch(ctx) ||
        hda_standby_active(eng) || hda_playback_active_live(eng) ||
        f->seek(ctx, fd, 0u, &pos) || pos) return 0;
    size_t head = actual_size < capacity ? (size_t)actual_size : capacity;
    if (f->read(ctx, fd, scratch, head, &got) || got != head) return 0;
    uint32_t skip = hda_code_start(scratch, (uint32_t)head);
    if (!skip || j->stock_bytes > actual_size - skip ||
        f->seek(ctx, fd, skip, &pos) || pos != skip) return 0;
    uint64_t h = 0;
    for (uint32_t left = j->stock_bytes; left;) {
        if (hda_standby_active(eng) || hda_playback_active_live(eng)) {
            volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
            z8_fpt_inc(&fpt->hda_pb_match_aborts);
            z8_fpt_touch(fpt);
            return 0;
        }
        uint32_t take = left > capacity ? (uint32_t)capacity : left;
        if (f->read(ctx, fd, scratch, take, &got) || got != take) return 0;
        h = hda_digest(h, scratch, take);
        left -= take;
    }
    uint64_t t_m1 = hda_now_us(eng);
    if (t_m1 >= t_m0) {
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        z8_fpt_set(&fpt->hda_last_match_us, z8_fpt_clamp_us(t_m1 - t_m0));
        z8_fpt_touch(fpt);
    }
    return h == j->stock_digest && !f->seek(ctx, fd, 0u, &pos) && !pos &&
           j->card_epoch == eng->ops.current_card_epoch(ctx);
}

/* Probe the tracker twice: never hold the engine lock during DMA reads, and
 * never attach the completed digest to a recycled outer or FIFO slot. */
HDA_ID void z8_hdf_async_on_engine_capture(Z8HdfAsyncEngine *eng, uint64_t outer,
                                    uint32_t engine_id, const void *params,
                                    uint32_t engine_slot)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !outer || !params ||
        engine_slot == Z8_NFSP_SLOT_NEF_PREVIEW) return;
    Z8HdfHwJpegCapture cap = {0};
    cap.valid = 1u;
    cap.engine_id = engine_id & 1u;
    memcpy(cap.params, params, sizeof(cap.params));
    /* Strip ephemeral Lane 6 stack pointers: params+0x40 (burst rc_aux set when
     * inter-shot gap <= 499 ms by 0x40e824c0) and params+0x48 (status_buf).
     * Passing a dead stack pointer at +0x40 into 0x40e82090 causes 0x40eb772c
     * to skip validation for job_kind 1/2/3 (MPF[1] 640x424, MPF[2] 1620x1080,
     * Thumb) and clamp DQT to 255 (blocky mosaic), and can also corrupt Main.
     * NULL selects clean stock single-shot rate control for the graded plane. */
    memset(cap.params + 0x40u, 0, 0x10u);
    cap.out_cap = hda_u32_le(cap.params + 0x18u);
    uint64_t desc = hda_u64_le(cap.params + 8u);
    hda_lock(eng);
    for (unsigned i = 0; i < Z8_HDF_TRACK_SLOTS; ++i) {
        Z8HdfTrackSlot *tr = &eng->track[i];
        if (!tr->active || tr->outer != outer || !desc) continue;
        if (tr->job_idx < Z8_HDF_QUEUE_CAP) {
            uint32_t idx = tr->job_idx, seq = tr->shot_seq;
            Z8HdfAsyncJob *j = &eng->queue[idx];
            if (j->outer != outer || j->shot_seq != seq) break;
            int cap_ok = (j->state == Z8_HDA_JOB_WAIT_META || j->state == Z8_HDA_JOB_QUEUED ||
                          j->state == Z8_HDA_JOB_GRADING || j->state == Z8_HDA_JOB_GRADED_WAIT_META ||
                          j->state == Z8_HDA_JOB_GRADED_WAIT_DCF);
            if (cap_ok) {
                if (desc == tr->thumb_desc_va) j->thumb_jpeg_cap = cap;
                if (desc == tr->small_desc_va) j->small_jpeg_cap = cap;
                if (desc == tr->preview_desc_va) j->preview_jpeg_cap = cap;
            }
            int main_ok = (j->state == Z8_HDA_JOB_WAIT_META || j->state == Z8_HDA_JOB_GRADING ||
                           j->state == Z8_HDA_JOB_GRADED_WAIT_META);
            if (desc != tr->main_desc_va || tr->main_engine_seen || !main_ok) break;
            tr->main_engine_seen = 1;
            hda_unlock(eng);
            uint64_t digest = 0;
            uint32_t bytes = hda_capture_stock(eng, &cap, &digest);
            hda_lock(eng);
            if (tr->active && tr->outer == outer && tr->job_idx == idx && tr->shot_seq == seq &&
                j->shot_seq == seq && j->outer == outer &&
                (j->state == Z8_HDA_JOB_WAIT_META || j->state == Z8_HDA_JOB_GRADING ||
                 j->state == Z8_HDA_JOB_GRADED_WAIT_META)) {
                j->main_jpeg_cap = cap;
                j->stock_digest = digest;
                j->stock_bytes = bytes;
                if (j->state == Z8_HDA_JOB_WAIT_META) {
                    j->state = Z8_HDA_JOB_QUEUED;
                } else if (j->state == Z8_HDA_JOB_GRADED_WAIT_META) {
                    j->state = Z8_HDA_JOB_GRADED_WAIT_DCF;
                }
            }
            break;
        }
        if (tr->defer_idx < Z8_HDF_DEFER_CAP) {
            uint32_t didx = tr->defer_idx, seq = tr->shot_seq;
            Z8HdfDeferredJob *d = &eng->defer[didx];
            if (d->outer != outer || d->shot_seq != seq) break;
            if (d->state == Z8_HDA_DEFER_WAIT_META || d->state == Z8_HDA_DEFER_READY) {
                if (desc == tr->thumb_desc_va) d->thumb_jpeg_cap = cap;
                if (desc == tr->small_desc_va) d->small_jpeg_cap = cap;
                if (desc == tr->preview_desc_va) d->preview_jpeg_cap = cap;
            }
            if (desc != tr->main_desc_va || tr->main_engine_seen ||
                d->state != Z8_HDA_DEFER_WAIT_META) break;
            tr->main_engine_seen = 1;
            hda_unlock(eng);
            uint64_t digest = 0;
            uint32_t bytes = hda_capture_stock(eng, &cap, &digest);
            hda_lock(eng);
            if (tr->active && tr->outer == outer && tr->defer_idx == didx && tr->shot_seq == seq &&
                d->state == Z8_HDA_DEFER_WAIT_META && d->shot_seq == seq && d->outer == outer) {
                d->main_jpeg_cap = cap;
                d->stock_digest = digest;
                d->stock_bytes = bytes;
                d->state = Z8_HDA_DEFER_READY;
            }
            break;
        }
    }
    hda_unlock(eng);
}

/* ZERO-BLOCKING cleanup hook: clears stock tracker; if shot was RAW-only (never invoked
 * Job 1 Main JPEG), immediately releases its pool slot or Flag entry so zero leaks! */
void z8_hdf_async_on_cleanup(Z8HdfAsyncEngine *eng, uint64_t outer)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !outer) {
        return;
    }
    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_TRACK_SLOTS; ++i) {
        if (eng->track[i].active && eng->track[i].outer == outer) {
            eng->track[i].active = 0u;
            eng->track[i].job_idx = HDA_INVALID_IDX;
            eng->track[i].defer_idx = HDA_INVALID_IDX;
        }
    }
    for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
        Z8HdfAsyncJob *j = &eng->queue[i];
        if (j->outer != outer || j->cleanup_seen || j->state == Z8_HDA_JOB_EMPTY || j->state == Z8_HDA_JOB_DONE) {
            continue;
        }
        j->cleanup_seen = 1u;
        if ((j->state == Z8_HDA_JOB_WAIT_META || j->state == Z8_HDA_JOB_GRADED_WAIT_META) &&
            !j->main_jpeg_cap.valid) {
            /* RAW-only shot (no JPEG written): cleanly release slot, zero leak! */
            if (j->review_pin == 0u) {
                hda_return_slot_locked(eng, j->pool_slot, 0);
                j->state = Z8_HDA_JOB_DONE;
            } else {
                j->abandoned = 1u;
            }
            eng->telem_shadow.bypass_dormant += 1u;
            eng->telem_shadow.last_error = Z8_HDA_ERR_NO_JPEG;
        }
        break;
    }
    for (unsigned i = 0u; i < Z8_HDF_DEFER_CAP; ++i) {
        Z8HdfDeferredJob *d = &eng->defer[i];
        if (d->outer != outer || d->cleanup_seen || d->state == Z8_HDA_DEFER_EMPTY) {
            continue;
        }
        d->cleanup_seen = 1u;
        if (d->state == Z8_HDA_DEFER_WAIT_META && !d->main_jpeg_cap.valid) {
            d->state = Z8_HDA_DEFER_EMPTY;
            if (eng->defer_count > 0u) {
                eng->defer_count -= 1u;
            }
            eng->telem_shadow.bypass_dormant += 1u;
            eng->telem_shadow.last_error = Z8_HDA_ERR_NO_JPEG;
        }
        break;
    }
    while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
        eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
        eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
        eng->q_count -= 1u;
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);
}

/* Closed DCF notifications are candidates, never proof of identity. */

static int hda_is_jpg_path(const char *p)
{
    if (!p) {
        return 0;
    }
    size_t n = 0u;
    while (n < Z8_HDF_PATH_MAX - 1u && p[n]) {
        ++n;
    }
    if (n < 5u || p[n] || p[n - 4u] != '.') {
        return 0;
    }
    uint8_t c0 = (uint8_t)p[n - 3u] & (uint8_t)~0x20u;
    uint8_t c1 = (uint8_t)p[n - 2u] & (uint8_t)~0x20u;
    uint8_t c2 = (uint8_t)p[n - 1u] & (uint8_t)~0x20u;
    return c0 == 'J' && c1 == 'P' && c2 == 'G';
}

static int hda_same_rel_path(const char *a, const char *b)
{
    /* Compare path skipping leading drive letter ("A:" vs "B:") for dual-card backup dedup */
    if (!a || !b) {
        return 0;
    }
    if (a[0] && a[1] == ':') a += 2;
    if (b[0] && b[1] == ':') b += 2;
    for (size_t i = 0u; i < Z8_HDF_PATH_MAX; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
        if (a[i] == '\0') {
            return 1;
        }
    }
    return 0;
}

void z8_hdf_async_notify_dcf_closed(Z8HdfAsyncEngine *eng, const char *path,
                                    uint64_t file_size, uint32_t card_epoch,
                                    uint32_t ticket_gen)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !path || !ticket_gen || !file_size || !hda_is_jpg_path(path)) {
        return;
    }
    hda_lock(eng);
    /* Deduplicate if both 0x04180002 and live_closed_notify report the same ticket_gen,
     * OR if Dual-Card Backup writes identical \DCIM\...\DSC_xxxx.JPG to Slot A and Slot B! */
    for (unsigned i = 0u; i < Z8_HDF_DCF_RING_CAP; ++i) {
        if (eng->dcf_ring[i].valid && eng->dcf_ring[i].card_epoch == card_epoch &&
            (eng->dcf_ring[i].ticket_gen == ticket_gen ||
             hda_same_rel_path(eng->dcf_ring[i].path, path))) {
            hda_unlock(eng);
            return;
        }
    }
    Z8HdfDcfEvent *ev = &eng->dcf_ring[eng->dcf_write_idx];
    memset(ev, 0, sizeof(*ev));
    ev->valid = 1u;
    ev->consumed = 0u;
    ev->card_epoch = card_epoch;
    ev->ticket_gen = ticket_gen;
    ev->file_size = file_size;
    size_t k = 0u;
    while (k + 1u < Z8_HDF_PATH_MAX && path[k]) {
        ev->path[k] = path[k];
        ++k;
    }
    ev->path[k] = '\0';
    eng->dcf_write_idx = (eng->dcf_write_idx + 1u) % Z8_HDF_DCF_RING_CAP;
    eng->telem_shadow.dcf_notifies += 1u;
    hda_publish_telem_locked(eng);
    hda_unlock(eng);
}

/* Non-mutating peek: find lowest unconsumed dcf_ring candidate newer than floor & try_after_gen. */
static int hda_peek_dcf_locked(const Z8HdfAsyncEngine *eng,
                               uint32_t card_epoch,
                               uint32_t ticket_floor,
                               uint32_t try_after_gen)
{
    uint32_t min_gen = (try_after_gen > ticket_floor) ? try_after_gen : ticket_floor;
    int best = -1;
    for (int i = 0; i < (int)Z8_HDF_DCF_RING_CAP; ++i) {
        const Z8HdfDcfEvent *ev = &eng->dcf_ring[i];
        if (!ev->valid || ev->consumed || ev->card_epoch != card_epoch) {
            continue;
        }
        if (ev->ticket_gen <= min_gen) {
            continue;
        }
        if (best < 0 || ev->ticket_gen < eng->dcf_ring[best].ticket_gen) {
            best = i;
        }
    }
    return best;
}

/* Bind one candidate ONLY when this job is the single active commit/defer winner so no
 * queued job can ever pre-consume another shot's true .JPG across a burst drop! */
static int hda_bind_dcf_fields_locked(Z8HdfAsyncEngine *eng,
                                      uint32_t card_epoch,
                                      uint32_t ticket_floor,
                                      uint32_t try_after_gen,
                                      uint32_t *dcf_bound,
                                      uint32_t *dcf_ticket_gen,
                                      uint32_t *dcf_idx,
                                      uint64_t *dcf_orig_size,
                                      char dcf_path[Z8_HDF_PATH_MAX])
{
    if (*dcf_bound) {
        return 1;
    }
    int best = hda_peek_dcf_locked(eng, card_epoch, ticket_floor, try_after_gen);
    if (best < 0) {
        return 0;
    }
    eng->dcf_ring[best].consumed = 1u;
    *dcf_bound = 1u;
    *dcf_ticket_gen = eng->dcf_ring[best].ticket_gen;
    *dcf_idx = (uint32_t)best;
    *dcf_orig_size = eng->dcf_ring[best].file_size;
    memcpy(dcf_path, eng->dcf_ring[best].path, Z8_HDF_PATH_MAX);
    eng->telem_shadow.dcf_matched += 1u;
    return 1;
}

static int hda_try_bind_dcf_locked(Z8HdfAsyncEngine *eng, Z8HdfAsyncJob *j)
{
    return hda_bind_dcf_fields_locked(eng, j->card_epoch, j->ticket_floor,
                                      j->dcf_try_after_gen, &j->dcf_bound,
                                      &j->dcf_ticket_gen, &j->dcf_idx,
                                      &j->dcf_orig_size, j->dcf_path);
}

static int hda_try_bind_dcf_defer_locked(Z8HdfAsyncEngine *eng, Z8HdfDeferredJob *d)
{
    return hda_bind_dcf_fields_locked(eng, d->card_epoch, d->ticket_floor,
                                      d->dcf_try_after_gen, &d->dcf_bound,
                                      &d->dcf_ticket_gen, &d->dcf_idx,
                                      &d->dcf_orig_size, d->dcf_path);
}

static void hda_release_mismatched_dcf_locked(Z8HdfAsyncEngine *eng,
                                              uint32_t dcf_idx,
                                              uint32_t dcf_ticket_gen,
                                              uint32_t *dcf_bound,
                                              uint32_t *dcf_try_after_gen,
                                              int advance_bound)
{
    /* Un-consume the candidate so its true owner (or this job after Playback exit)
     * can still match it; advance try_after_gen ONLY on actual identity mismatch! */
    if (dcf_idx < Z8_HDF_DCF_RING_CAP &&
        eng->dcf_ring[dcf_idx].valid &&
        eng->dcf_ring[dcf_idx].ticket_gen == dcf_ticket_gen) {
        eng->dcf_ring[dcf_idx].consumed = 0u;
    }
    if (advance_bound && dcf_ticket_gen > *dcf_try_after_gen) {
        *dcf_try_after_gen = dcf_ticket_gen;
        eng->telem_shadow.identity_retries += 1u;
    }
    *dcf_bound = 0u;
}

/* ---- EXIF / IFD1-Thumbnail / APP2-MPF Preserving JPEG Container Splicer ---- */

static HDA_COMMIT_SEC void hda_capture_mpf_meta(const Z8HdfAsyncEngine *eng,
                                                const struct z8_photo_snapshot *snap_ptr,
                                                const struct z8_photo_snapshot *before_border,
                                                Z8HdfSlotPlane *preview_meta,
                                                Z8HdfSlotPlane *small_meta)
{
    /* On Z8 C3.11 SDR JPEG, MPF[2] (1620x1080 Playback 1x preview) lives in Z8_PHOTO_MEDIUM
     * (outer+0x6a0 + 0x48, flag +0x19), whereas Z8_PHOTO_PREVIEW (outer+0x690) is NULL on
     * JPEG-only shots! Prefer Z8_PHOTO_MEDIUM and fall back to Z8_PHOTO_PREVIEW when absent. */
    uint32_t prev_role = hda_pick_preview_role(snap_ptr);
    for (unsigned mi = 0u; mi < 2u; ++mi) {
        uint32_t role = (mi == 0u) ? prev_role : Z8_PHOTO_SMALL;
        Z8HdfSlotPlane *mp = (mi == 0u) ? preview_meta : small_meta;
        if (snap_ptr->sources[role].present &&
            hda_validate_source_plane(eng, &snap_ptr->sources[role], mp) &&
            mp->roi_w >= 16u && mp->roi_h >= 16u && (mp->roi_w & 1u) == 0u) {
            const struct z8_photo_descriptor *b = &before_border->sources[role].decoded;
            if (before_border->sources[role].present &&
                b->y_address == mp->source.y_address &&
                b->uv_address == mp->source.uv_address &&
                b->width >= 16u && b->height >= 16u && (b->width & 1u) == 0u &&
                (b->origin_x & 1u) == 0u &&
                (uint32_t)b->origin_x + b->width <= b->storage_width &&
                (uint32_t)b->origin_y + b->height <= b->storage_height) {
                mp->roi_x = b->origin_x;
                mp->roi_y = b->origin_y;
                mp->roi_w = b->width;
                mp->roi_h = b->height;
            }
        } else {
            memset(mp, 0, sizeof(*mp));
        }
    }
}

static HDA_REV_SEC void hda_patch_ifd1_thumb_in_app1(uint8_t *app1_payload, size_t app1_payload_len,
                                                        const uint8_t *new_thumb, size_t new_thumb_len)
{
    if (!app1_payload || !new_thumb || new_thumb_len < 4u ||
        app1_payload_len < 14u ||
        app1_payload[0] != 'E' || app1_payload[1] != 'x' ||
        app1_payload[2] != 'i' || app1_payload[3] != 'f' ||
        app1_payload[4] != 0u || app1_payload[5] != 0u) {
        return;
    }
    if (new_thumb[0] != 0xFFu || new_thumb[1] != 0xD8u ||
        new_thumb[new_thumb_len - 2u] != 0xFFu || new_thumb[new_thumb_len - 1u] != 0xD9u) {
        return;
    }
    uint8_t *tiff = app1_payload + 6u;
    size_t tiff_len = app1_payload_len - 6u;
    int le = (tiff[0] == 'I' && tiff[1] == 'I');
    int be = (tiff[0] == 'M' && tiff[1] == 'M');
    if (!le && !be) {
        return;
    }
    if (rd_u16_end(tiff + 2u, le) != 42u) {
        return;
    }
    uint32_t ifd0 = rd_u32_end(tiff + 4u, le);
    if (ifd0 < 8u || ifd0 > tiff_len - 2u) {
        return;
    }
    uint16_t cnt0 = rd_u16_end(tiff + ifd0, le);
    size_t next_off = (size_t)ifd0 + 2u + (size_t)cnt0 * 12u;
    if (next_off + 4u > tiff_len) {
        return;
    }
    uint32_t ifd1 = rd_u32_end(tiff + next_off, le);
    if (ifd1 < 8u || ifd1 > tiff_len - 2u) {
        return;
    }
    uint16_t cnt1 = rd_u16_end(tiff + ifd1, le);
    size_t ent_base = (size_t)ifd1 + 2u;
    if (ent_base + (size_t)cnt1 * 12u > tiff_len) {
        return;
    }
    uint32_t thumb_off = 0u, thumb_len = 0u;
    size_t thumb_len_val_pos = 0u;
    for (uint16_t i = 0u; i < cnt1; ++i) {
        size_t e = ent_base + (size_t)i * 12u;
        uint16_t tag = rd_u16_end(tiff + e, le);
        uint16_t typ = rd_u16_end(tiff + e + 2u, le);
        uint32_t cnt = rd_u32_end(tiff + e + 4u, le);
        if (tag == 0x0201u && typ == 4u && cnt == 1u) {
            thumb_off = rd_u32_end(tiff + e + 8u, le);
        } else if (tag == 0x0202u && typ == 4u && cnt == 1u) {
            thumb_len = rd_u32_end(tiff + e + 8u, le);
            thumb_len_val_pos = e + 8u;
        }
    }
    /* Strict in-place replacement ONLY when new_thumb_len <= orig thumb_len -> 0 offset shift! */
    if (thumb_off && thumb_len && thumb_len_val_pos &&
        thumb_off <= tiff_len && thumb_len <= tiff_len - thumb_off &&
        new_thumb_len <= thumb_len) {
        memcpy(tiff + thumb_off, new_thumb, new_thumb_len);
        if (new_thumb_len < thumb_len) {
            memset(tiff + thumb_off + new_thumb_len, 0, thumb_len - new_thumb_len);
        }
        wr_u32_end(tiff + thumb_len_val_pos, le, (uint32_t)new_thumb_len);
    }
}

/* Pure-scalar integer 2x2 area NV16 downsampler (0 FP, 0 SIMD, 0 inner-loop division).
 * Downsamples graded main_plane ROI into staging dst_cpu[0..dst_cap) using dst_meta's
 * exact stride/storage/ROI geometry, preserving letterbox margins (Y=0, UV=128). */
static HDA_DS_SEC int hda_downsample_nv16(const Z8HdfSlotPlane *src,
                                              const Z8HdfSlotPlane *dst_meta,
                                              uint8_t *dst_cpu, uint64_t dst_dma,
                                              uint32_t dst_cap,
                                              uint8_t out_desc40[Z8_PHOTO_DESCRIPTOR_BYTES],
                                              uint32_t *out_total_bytes)
{
    if (!src || !src->present || !src->y_cpu || !src->uv_cpu ||
        !dst_meta || !dst_meta->present || !dst_cpu || !dst_dma || !out_desc40 || !out_total_bytes) {
        return 0;
    }
    if (dst_meta->source.format != 1u || dst_meta->source.layout != 0u) {
        return 0;
    }
    uint32_t sw = src->roi_w, sh = src->roi_h;
    uint32_t dw = dst_meta->roi_w, dh = dst_meta->roi_h;
    if (sw < 4u || sh < 4u || dw < 4u || dh < 4u || (dw & 1u) != 0u || (dst_meta->roi_x & 1u) != 0u) {
        return 0;
    }
    uint32_t ds_y = dst_meta->source.y_stride;
    uint32_t ds_c = dst_meta->source.uv_stride;
    uint32_t ds_w = dst_meta->source.storage_width;
    uint32_t ds_h = dst_meta->source.storage_height;
    if ((uint32_t)dst_meta->roi_x + dw > ds_w || (uint32_t)dst_meta->roi_y + dh > ds_h ||
        ds_w > ds_y || ds_w > ds_c) {
        return 0;
    }
    uint32_t y_bytes = ds_y * ds_h;
    uint32_t uv_off = hda_align512(y_bytes);
    uint32_t uv_bytes = ds_c * ds_h;
    if (!y_bytes || !uv_bytes || uv_off > dst_cap || uv_bytes > dst_cap - uv_off) {
        return 0;
    }

    uint8_t *dst_y = dst_cpu;
    uint8_t *dst_uv = dst_cpu + uv_off;
    /* Clean neutral black margins & stride tails (preserves 16:9 / 1:1 / 4:5 letterbox). */
    memset(dst_y, 0x00, y_bytes);
    memset(dst_uv, 0x80, uv_bytes);

    uint32_t sy_stride = src->source.y_stride;
    uint32_t sc_stride = src->source.uv_stride;
    uint32_t src_rx = src->roi_x;
    uint32_t src_ry = src->roi_y;
    uint32_t src_rcx = src_rx & ~1u;
    uint32_t src_pairs = sw >> 1;
    uint32_t dst_pairs = dw >> 1;
    uint32_t step_y2 = sh / (dh * 2u);
    uint32_t step_x2 = sw / (dw * 2u);
    uint32_t inc_x = (uint32_t)(((uint64_t)sw << 16) / dw);
    uint32_t inc_p = (uint32_t)(((uint64_t)src_pairs << 16) / dst_pairs);

    for (uint32_t dy = 0u; dy < dh; ++dy) {
        uint32_t sy0 = (uint32_t)(((uint64_t)dy * sh) / dh);
        if (sy0 >= sh) sy0 = sh - 1u;
        uint32_t sy1 = (sy0 + step_y2 < sh) ? (sy0 + step_y2) : sy0;
        const uint8_t *ry0 = src->y_cpu + (size_t)(src_ry + sy0) * sy_stride + src_rx;
        const uint8_t *ry1 = src->y_cpu + (size_t)(src_ry + sy1) * sy_stride + src_rx;
        uint8_t *oy = dst_y + (size_t)(dst_meta->roi_y + dy) * ds_y + dst_meta->roi_x;
        uint32_t ax = 0u;
        for (uint32_t dx = 0u; dx < dw; ++dx) {
            uint32_t sx0 = ax >> 16;
            if (sx0 >= sw) sx0 = sw - 1u;
            uint32_t sx1 = (sx0 + step_x2 < sw) ? (sx0 + step_x2) : sx0;
            oy[dx] = (uint8_t)(((uint32_t)ry0[sx0] + ry0[sx1] + ry1[sx0] + ry1[sx1] + 2u) >> 2);
            ax += inc_x;
        }

        const uint8_t *rc0 = src->uv_cpu + (size_t)(src_ry + sy0) * sc_stride + src_rcx;
        const uint8_t *rc1 = src->uv_cpu + (size_t)(src_ry + sy1) * sc_stride + src_rcx;
        uint8_t *oc = dst_uv + (size_t)(dst_meta->roi_y + dy) * ds_c + dst_meta->roi_x;
        uint32_t ap = 0u;
        for (uint32_t px = 0u; px < dst_pairs; ++px) {
            uint32_t sp0 = ap >> 16;
            if (sp0 >= src_pairs) sp0 = src_pairs - 1u;
            uint32_t o0 = sp0 << 1;
            oc[px * 2u]      = (uint8_t)(((uint32_t)rc0[o0] + rc1[o0] + 1u) >> 1);
            oc[px * 2u + 1u] = (uint8_t)(((uint32_t)rc0[o0 + 1u] + rc1[o0 + 1u] + 1u) >> 1);
            ap += inc_p;
        }
    }

    memcpy(out_desc40, dst_meta->descriptor, Z8_PHOTO_DESCRIPTOR_BYTES);
    hda_put64_le(out_desc40 + 24u, dst_dma);
    hda_put64_le(out_desc40 + 32u, dst_dma + uv_off);
    *out_total_bytes = uv_off + uv_bytes;
    return 1;
}

/* Locate APP2 MPF entry table inside a JPEG header buffer (read-only helper). */
static HDA_DS_SEC int hda_find_mpf_in_hdr(const uint8_t *hdr_buf, size_t hdr_len,
                                              size_t *out_mpf_tiff_off,
                                              size_t *out_mpf_entries_off,
                                              uint32_t *out_entry_count,
                                              int *out_le)
{
    if (!hdr_buf || hdr_len < 4u || hdr_buf[0] != 0xFFu || hdr_buf[1] != 0xD8u) {
        return 0;
    }
    size_t pos = 2u;
    while (pos + 2u <= hdr_len) {
        if (hdr_buf[pos] != 0xFFu) return 0;
        while (pos + 1u < hdr_len && hdr_buf[pos + 1u] == 0xFFu) ++pos;
        if (pos + 2u > hdr_len) return 0;
        uint8_t m = hdr_buf[pos + 1u];
        if (m == 0xDBu || m == 0xC4u || m == 0xDDu || m == 0xDAu ||
            (m >= 0xC0u && m <= 0xCFu && m != 0xC4u && m != 0xC8u && m != 0xCCu)) {
            break;
        }
        if (m == 0xD9u || m == 0x00u || pos + 4u > hdr_len) return 0;
        uint16_t seg_len = rd_u16_be(hdr_buf + pos + 2u);
        if (seg_len < 2u || pos + 2u + seg_len > hdr_len) return 0;
        const uint8_t *payload = hdr_buf + pos + 4u;
        size_t plen = (size_t)seg_len - 2u;
        if (m == 0xE2u && plen >= 16u &&
            payload[0] == 'M' && payload[1] == 'P' &&
            payload[2] == 'F' && payload[3] == 0u) {
            const uint8_t *mt = payload + 4u;
            size_t mt_len = plen - 4u;
            int le = (mt[0] == 'I' && mt[1] == 'I');
            int be = (mt[0] == 'M' && mt[1] == 'M');
            if ((le || be) && rd_u16_end(mt + 2u, le) == 42u) {
                uint32_t ifd = rd_u32_end(mt + 4u, le);
                if (ifd >= 8u && ifd <= mt_len - 2u) {
                    uint16_t nent = rd_u16_end(mt + ifd, le);
                    size_t eb = (size_t)ifd + 2u;
                    if (eb + (size_t)nent * 12u <= mt_len) {
                        uint32_t n_imgs = 0u, mp_ent_off = 0u, mp_ent_bytes = 0u;
                        for (uint16_t i = 0u; i < nent; ++i) {
                            size_t e = eb + (size_t)i * 12u;
                            uint16_t tag = rd_u16_end(mt + e, le);
                            if (tag == 0xB001u) {
                                n_imgs = rd_u32_end(mt + e + 8u, le);
                            } else if (tag == 0xB002u) {
                                mp_ent_bytes = rd_u32_end(mt + e + 4u, le);
                                mp_ent_off = rd_u32_end(mt + e + 8u, le);
                            }
                        }
                        if (n_imgs >= 1u && mp_ent_bytes >= n_imgs * 16u &&
                            mp_ent_off <= mt_len && mp_ent_bytes <= mt_len - mp_ent_off) {
                            *out_mpf_tiff_off = pos + 8u;
                            *out_mpf_entries_off = pos + 8u + mp_ent_off;
                            *out_entry_count = n_imgs;
                            *out_le = le;
                            return 1;
                        }
                    }
                }
            }
        }
        pos += 2u + (size_t)seg_len;
    }
    return 0;
}

HDA_MPF_SEC int z8_hdf_parse_mpf_plan(const uint8_t *hdr_buf, size_t hdr_len,
                                         size_t orig_total_size, Z8HdfMpfSplicePlan *plan)
{
    if (!plan) return -1;
    memset(plan, 0, sizeof(*plan));
    size_t tiff_off = 0u, ent_off = 0u;
    uint32_t n_imgs = 0u;
    int le = 0;
    if (!hda_find_mpf_in_hdr(hdr_buf, hdr_len, &tiff_off, &ent_off, &n_imgs, &le)) {
        return 0;
    }
    if (n_imgs > Z8_HDF_MPF_MAX_ENTRIES) {
        return 0;
    }
    const uint8_t *ents = hdr_buf + ent_off;
    uint32_t e0_sz = rd_u32_end(ents + 4u, le);
    plan->entry_count = n_imgs;
    if (n_imgs < 2u) {
        return 1;
    }
    uint64_t prev_end = 0u;
    for (uint32_t k = 1u; k < n_imgs; ++k) {
        uint32_t attr = rd_u32_end(ents + (size_t)k * 16u + 0u, le);
        uint32_t sz   = rd_u32_end(ents + (size_t)k * 16u + 4u, le);
        uint32_t rel  = rd_u32_end(ents + (size_t)k * 16u + 8u, le);
        uint64_t abs_off = (uint64_t)tiff_off + (uint64_t)rel;
        if (sz <= 4u || rel == 0u || abs_off >= orig_total_size ||
            sz > orig_total_size - abs_off || (k > 1u && abs_off < prev_end)) {
            memset(plan, 0, sizeof(*plan));
            return 0;
        }
        Z8HdfMpfSubEntry *se = &plan->sub[k - 1u];
        se->attr = attr;
        se->orig_size = sz;
        se->orig_abs_off = abs_off;
        prev_end = abs_off + sz;
    }
    plan->sub_count = n_imgs - 1u;
    plan->align512 = (plan->sub[0].orig_abs_off > e0_sz &&
                      (plan->sub[0].orig_abs_off & 511u) == 0u) ? 1 : 0;
    if (prev_end < orig_total_size) {
        plan->trailing_orig_off = prev_end;
        plan->trailing_len = (size_t)(orig_total_size - prev_end);
    }
    return 1;
}

/* Probe SOI+APPn/COM prefix length of an embedded MPF[k] JPEG directly via tiny 4-byte reads. */
static HDA_REV_SEC uint32_t hda_probe_mpf_sub_prefix(Z8HdfAsyncEngine *eng, int fd,
                                                        uint64_t abs_off, uint32_t sub_size)
{
    const Z8HdfFileOps *f = &eng->ops.file_ops;
    void *ctx = eng->ops.ctx;
    uint64_t pos = 0u;
    size_t got = 0u;
    uint8_t b[4];
    if (!f->seek || sub_size < 16u ||
        f->seek(ctx, fd, abs_off, &pos) != 0 || pos != abs_off ||
        f->read(ctx, fd, b, 2u, &got) != 0 || got != 2u ||
        b[0] != 0xFFu || b[1] != 0xD8u) {
        return 0u;
    }
    uint32_t off = 2u;
    for (unsigned step = 0u; step < 32u && off + 4u <= sub_size; ++step) {
        if (f->seek(ctx, fd, abs_off + off, &pos) != 0 || pos != abs_off + off ||
            f->read(ctx, fd, b, 4u, &got) != 0 || got != 4u || b[0] != 0xFFu) {
            return 0u;
        }
        uint8_t m = b[1];
        if ((m & 0xF0u) != 0xE0u && m != 0xFEu) {
            return (m >= 0xC0u && m <= 0xDDu) ? off : 0u;
        }
        uint16_t seg_len = rd_u16_be(b + 2u);
        if (seg_len < 2u || (uint32_t)seg_len + 2u > sub_size - off) {
            return 0u;
        }
        off += 2u + (uint32_t)seg_len;
    }
    return 0u;
}

HDA_SPLICE_SEC int z8_hdf_prepare_spliced_jpeg_header_ex(uint8_t *hdr_buf, size_t hdr_len,
                                                         size_t orig_total_size,
                                                         const uint8_t *graded_main, size_t graded_main_len,
                                                         const uint8_t *graded_thumb, size_t graded_thumb_len,
                                                         Z8HdfMpfSplicePlan *mpf_plan,
                                                         size_t *out_hdr_prefix_len,
                                                         size_t *out_graded_main_skip,
                                                         size_t *out_orig_mpf_tail_off,
                                                         size_t *out_orig_mpf_tail_len)
{
    if (!hdr_buf || hdr_len < 4u || !graded_main || graded_main_len < 8u ||
        !out_hdr_prefix_len || !out_graded_main_skip ||
        !out_orig_mpf_tail_off || !out_orig_mpf_tail_len) {
        return -1;
    }
    *out_hdr_prefix_len = 0u;
    *out_graded_main_skip = 0u;
    *out_orig_mpf_tail_off = 0u;
    *out_orig_mpf_tail_len = 0u;

    /* Validate both original header SOI and graded main JPEG SOI..EOI */
    if (hdr_buf[0] != 0xFFu || hdr_buf[1] != 0xD8u) {
        return -2;
    }
    if (graded_main[0] != 0xFFu || graded_main[1] != 0xD8u ||
        graded_main[graded_main_len - 2u] != 0xFFu ||
        graded_main[graded_main_len - 1u] != 0xD9u) {
        return -3;
    }

    /* Skip leading SOI (and optional APP0 JFIF if HW encoder emitted one) in graded_main */
    size_t g_skip = 2u;
    if (g_skip + 4u <= graded_main_len &&
        graded_main[g_skip] == 0xFFu && graded_main[g_skip + 1u] == 0xE0u) {
        uint16_t l0 = rd_u16_be(graded_main + g_skip + 2u);
        if (l0 >= 2u && g_skip + 2u + l0 < graded_main_len) {
            g_skip += 2u + (size_t)l0;
        }
    }
    if (g_skip >= graded_main_len - 2u) {
        return -4;
    }

    /* Walk original APP0..APP15 / COM segments to locate Main JPEG coding start,
     * APP1 (Exif) and APP2 (MPF). */
    size_t pos = 2u;
    size_t app1_off = 0u, app1_plen = 0u;
    size_t mpf_tiff_file_off = 0u;
    uint8_t *mpf_entries = 0;
    uint32_t mpf_entry_count = 0u;
    int mpf_le = 0;

    while (pos + 2u <= hdr_len) {
        if (hdr_buf[pos] != 0xFFu) {
            return -5;
        }
        while (pos + 1u < hdr_len && hdr_buf[pos + 1u] == 0xFFu) {
            ++pos;
        }
        if (pos + 2u > hdr_len) {
            return -5;
        }
        uint8_t m = hdr_buf[pos + 1u];
        /* Stop at first image-coding marker (DQT, DHT, DRI, SOF*, SOS) */
        if (m == 0xDBu || m == 0xC4u || m == 0xDDu || m == 0xDAu ||
            (m >= 0xC0u && m <= 0xCFu && m != 0xC4u && m != 0xC8u && m != 0xCCu)) {
            break;
        }
        if (m == 0xD9u || m == 0x00u) {
            return -6;
        }
        if (pos + 4u > hdr_len) {
            return -7;
        }
        uint16_t seg_len = rd_u16_be(hdr_buf + pos + 2u);
        if (seg_len < 2u || pos + 2u + seg_len > hdr_len) {
            return -8;
        }
        uint8_t *payload = hdr_buf + pos + 4u;
        size_t plen = (size_t)seg_len - 2u;

        if (m == 0xE1u && app1_off == 0u && plen >= 6u &&
            payload[0] == 'E' && payload[1] == 'x' && payload[2] == 'i' && payload[3] == 'f') {
            app1_off = pos + 4u;
            app1_plen = plen;
        } else if (m == 0xE2u && !mpf_entries && plen >= 16u &&
                   payload[0] == 'M' && payload[1] == 'P' &&
                   payload[2] == 'F' && payload[3] == 0u) {
            uint8_t *mt = payload + 4u;
            size_t mt_len = plen - 4u;
            int le = (mt[0] == 'I' && mt[1] == 'I');
            int be = (mt[0] == 'M' && mt[1] == 'M');
            if ((le || be) && rd_u16_end(mt + 2u, le) == 42u) {
                uint32_t ifd = rd_u32_end(mt + 4u, le);
                if (ifd >= 8u && ifd <= mt_len - 2u) {
                    uint16_t nent = rd_u16_end(mt + ifd, le);
                    size_t eb = (size_t)ifd + 2u;
                    if (eb + (size_t)nent * 12u <= mt_len) {
                        uint32_t n_imgs = 0u, mp_ent_off = 0u, mp_ent_bytes = 0u;
                        for (uint16_t i = 0u; i < nent; ++i) {
                            size_t e = eb + (size_t)i * 12u;
                            uint16_t tag = rd_u16_end(mt + e, le);
                            if (tag == 0xB001u) {
                                n_imgs = rd_u32_end(mt + e + 8u, le);
                            } else if (tag == 0xB002u) {
                                mp_ent_bytes = rd_u32_end(mt + e + 4u, le);
                                mp_ent_off = rd_u32_end(mt + e + 8u, le);
                            }
                        }
                        if (n_imgs >= 1u && mp_ent_bytes >= n_imgs * 16u &&
                            mp_ent_off <= mt_len && mp_ent_bytes <= mt_len - mp_ent_off) {
                            mpf_tiff_file_off = pos + 8u;
                            mpf_entries = mt + mp_ent_off;
                            mpf_entry_count = n_imgs;
                            mpf_le = le;
                        }
                    }
                }
            }
        }
        pos += 2u + (size_t)seg_len;
    }

    if (pos <= 2u || pos >= hdr_len) {
        return -9;
    }

    /* Update IFD1 thumbnail strictly in-place inside APP1 if graded thumbnail fits */
    if (app1_off && graded_thumb && graded_thumb_len > 0u) {
        hda_patch_ifd1_thumb_in_app1(hdr_buf + app1_off, app1_plen,
                                     graded_thumb, graded_thumb_len);
    }

    size_t new_main_bytes = pos + (graded_main_len - g_skip);
    if (new_main_bytes > UINT32_MAX) {
        return -10;
    }

    /* Update APP2 MPF Entry 0 (main size) & trailing MPF preview entries in-place */
    if (mpf_entries && mpf_entry_count >= 1u) {
        wr_u32_end(mpf_entries + 4u, mpf_le, (uint32_t)new_main_bytes);
        int did_sub_replace = 0;
        if (mpf_plan && mpf_plan->entry_count == mpf_entry_count &&
            mpf_plan->sub_count + 1u == mpf_entry_count &&
            mpf_plan->sub_count > 0u && new_main_bytes > mpf_tiff_file_off) {
            uint32_t rmask = 0u;
            for (uint32_t s = 0u; s < mpf_plan->sub_count; ++s) {
                Z8HdfMpfSubEntry *se = &mpf_plan->sub[s];
                if (se->graded_data && se->graded_len >= 8u &&
                    se->orig_prefix_len >= 2u && se->orig_prefix_len < se->orig_size &&
                    se->graded_skip >= 2u && se->graded_skip < se->graded_len - 2u &&
                    se->graded_data[0] == 0xFFu && se->graded_data[1] == 0xD8u &&
                    se->graded_data[se->graded_len - 2u] == 0xFFu &&
                    se->graded_data[se->graded_len - 1u] == 0xD9u) {
                    rmask |= (1u << s);
                } else {
                    se->graded_data = 0;
                    se->graded_len = 0u;
                    se->graded_skip = 0u;
                    se->orig_prefix_len = 0u;
                }
            }
            if (rmask != 0u) {
                uint64_t cursor = (uint64_t)new_main_bytes;
                int ok_layout = 1;
                uint32_t new_sz[Z8_HDF_MPF_MAX_ENTRIES];
                uint32_t new_rel[Z8_HDF_MPF_MAX_ENTRIES];
                uint32_t pads[Z8_HDF_MPF_MAX_ENTRIES];
                for (uint32_t s = 0u; s < mpf_plan->sub_count; ++s) {
                    Z8HdfMpfSubEntry *se = &mpf_plan->sub[s];
                    uint32_t pad = mpf_plan->align512
                                       ? (uint32_t)((512u - (cursor & 511u)) & 511u)
                                       : 0u;
                    cursor += pad;
                    uint64_t rel = cursor - (uint64_t)mpf_tiff_file_off;
                    uint64_t sz = (rmask & (1u << s))
                                      ? ((uint64_t)se->orig_prefix_len +
                                         (uint64_t)(se->graded_len - se->graded_skip))
                                      : (uint64_t)se->orig_size;
                    if (rel == 0u || rel > UINT32_MAX || sz <= 4u || sz > UINT32_MAX) {
                        ok_layout = 0;
                        break;
                    }
                    pads[s] = pad;
                    new_sz[s] = (uint32_t)sz;
                    new_rel[s] = (uint32_t)rel;
                    cursor += sz;
                }
                if (ok_layout) {
                    for (uint32_t s = 0u; s < mpf_plan->sub_count; ++s) {
                        uint32_t k = s + 1u;
                        mpf_plan->sub[s].new_pad_bytes = pads[s];
                        mpf_plan->sub[s].new_size = new_sz[s];
                        wr_u32_end(mpf_entries + (size_t)k * 16u + 4u, mpf_le, new_sz[s]);
                        wr_u32_end(mpf_entries + (size_t)k * 16u + 8u, mpf_le, new_rel[s]);
                    }
                    cursor += (uint64_t)mpf_plan->trailing_len;
                    mpf_plan->replaced_mask = rmask;
                    mpf_plan->total_tail_bytes = (size_t)(cursor - (uint64_t)new_main_bytes);
                    *out_orig_mpf_tail_off = (size_t)mpf_plan->sub[0].orig_abs_off;
                    *out_orig_mpf_tail_len = mpf_plan->total_tail_bytes;
                    did_sub_replace = 1;
                }
            }
        }
        if (!did_sub_replace && mpf_entry_count >= 2u) {
            if (mpf_plan) {
                mpf_plan->replaced_mask = 0u;
            }
            uint32_t e1_sz = rd_u32_end(mpf_entries + 16u + 4u, mpf_le);
            uint32_t e1_off = rd_u32_end(mpf_entries + 16u + 8u, mpf_le);
            uint64_t orig_tail = (uint64_t)mpf_tiff_file_off + (uint64_t)e1_off;
            if (e1_sz > 4u && e1_off > 0u &&
                orig_tail < orig_total_size &&
                e1_sz <= orig_total_size - orig_tail &&
                new_main_bytes > mpf_tiff_file_off) {
                *out_orig_mpf_tail_off = (size_t)orig_tail;
                *out_orig_mpf_tail_len = (size_t)(orig_total_size - orig_tail);
                int64_t delta = (int64_t)new_main_bytes - (int64_t)orig_tail;
                for (uint32_t k = 1u; k < mpf_entry_count; ++k) {
                    uint32_t ek_off = rd_u32_end(mpf_entries + (size_t)k * 16u + 8u, mpf_le);
                    int64_t new_off = (int64_t)ek_off + delta;
                    if (new_off > 0 && new_off <= (int64_t)UINT32_MAX) {
                        wr_u32_end(mpf_entries + (size_t)k * 16u + 8u, mpf_le, (uint32_t)new_off);
                    }
                }
            }
        }
    }

    *out_hdr_prefix_len = pos;
    *out_graded_main_skip = g_skip;
    return 0;
}

HDA_SPLICE_SEC int z8_hdf_prepare_spliced_jpeg_header(uint8_t *hdr_buf, size_t hdr_len,
                                       size_t orig_total_size,
                                       const uint8_t *graded_main, size_t graded_main_len,
                                       const uint8_t *graded_thumb, size_t graded_thumb_len,
                                       size_t *out_hdr_prefix_len,
                                       size_t *out_graded_main_skip,
                                       size_t *out_orig_mpf_tail_off,
                                       size_t *out_orig_mpf_tail_len)
{
    return z8_hdf_prepare_spliced_jpeg_header_ex(hdr_buf, hdr_len, orig_total_size,
                                                 graded_main, graded_main_len,
                                                 graded_thumb, graded_thumb_len, 0,
                                                 out_hdr_prefix_len, out_graded_main_skip,
                                                 out_orig_mpf_tail_off, out_orig_mpf_tail_len);
}

/* ---- Background Grading (XM6 Core 0 + ARM NEON Fallback) & Atomic Commit ---- */

static int hda_grade_yield_cb(void *opaque)
{
    Z8HdfAsyncEngine *eng = (Z8HdfAsyncEngine *)opaque;
    if (hda_standby_active(eng)) {
        return 1;
    }
    uint64_t now = hda_now_us(eng);
    if (hda_playback_active_live(eng)) {
        /* Playback priority: rate-limited 2 ms sleep every 8 ms slice so Playback UI/decode
         * stays 100% smooth while active XM6/NEON finishes cleanly without stalling. */
        if (!eng->last_yield_us || now < eng->last_yield_us ||
            now - eng->last_yield_us >= UINT64_C(8000)) {
            hda_sleep_ms(eng, 2u);
            eng->last_yield_us = hda_now_us(eng);
        }
    } else if (eng->ops.yield) {
        if (!eng->last_yield_us || now < eng->last_yield_us ||
            now - eng->last_yield_us >= UINT64_C(4000)) {
            eng->ops.yield(eng->ops.ctx);
            eng->last_yield_us = hda_now_us(eng);
        }
    }
    return hda_standby_active(eng);
}

static int hda_builtin_grade_job(Z8HdfAsyncEngine *eng, Z8HdfAsyncJob *j,
                                 uint8_t *ws_cpu, uint32_t ws_bytes,
                                 uint32_t *lut_cache, uint32_t lut_cache_bytes,
                                 const z8_filmsim_assets *assets)
{
    struct z8_xm6_bridge *xm6 = assets ? (struct z8_xm6_bridge *)assets->xm6_bridge : 0;
    const Z8Xm6BridgeOps *xops = (xm6 && xm6->ops) ? xm6->ops : 0;
    int want_lut = (j->want_lut != 0u);
    int want_hdf = (j->want_hdf != 0u);
    int run_grain = (j->want_grain != 0u) && (assets && assets->zf_maps != 0);
    int try_xm6 = xops && (j->cfg.xm6_mode == Z8_XM6_MODE_AUTO) &&
                  (want_hdf || run_grain) &&
                  xops->hw_ready(xm6, j->cfg.xm6_mode);

    Z8HdfSlotPlane *planes[2] = { &j->main_plane, j->thumb_plane.present ? &j->thumb_plane : 0 };
    unsigned n_planes = j->thumb_plane.present ? 2u : 1u;
    uint32_t applied = 0u;
    uint32_t main_xm6 = 0u;
    uint32_t thumb_xm6 = 0u;
    uint32_t main_flags = (hda_win_straddle_pad(j->main_plane.y_dma, j->main_plane.y_bytes) > 0u)
                              ? Z8_FPT_FLAG_SLOT_Y_STRADDLE
                              : 0u;

    for (unsigned p = 0u; p < n_planes; ++p) {
        Z8HdfSlotPlane *d = planes[p];
        if (!d || !d->present) {
            continue;
        }
        if (hda_grade_yield_cb(eng)) {
            return -1;
        }
        size_t yo = (size_t)d->roi_y * d->source.y_stride + d->roi_x;
        size_t co = (size_t)d->roi_y * d->source.uv_stride + d->roi_x;
        int lut_done = 0, hdf_done = 0, grain_done = 0, cpu_dirty = 0;

        /* Stage 0: optional .cube LUT */
        (void)lut_cache_bytes;
        if (want_lut) {
#if HDA_HAS_V71R7_LUT
            int lrc = v71r7_lut_apply_still_nv16(d->y_cpu + yo, d->uv_cpu + co,
                                                 d->roi_w, d->roi_h,
                                                 d->source.y_stride, d->source.uv_stride,
                                                 lut_cache, &eng->lut_cache_gen);
            if (lrc == -2) {
                return -2;
            }
            if (lrc <= 0) {
                return -1;
            }
            lut_done = 1;
            cpu_dirty = 1;
            applied |= Z8_FS_STAGE_LUT;
            if (try_xm6 && eng->ops.clean_dcache) {
                (void)eng->ops.clean_dcache(eng->ops.ctx, d->y_cpu, d->y_bytes);
                (void)eng->ops.clean_dcache(eng->ops.ctx, d->uv_cpu, d->uv_bytes);
                cpu_dirty = 0;
            }
#else
            (void)lut_cache;
#endif
        }

        /* Stage 1 (Ricoh HDF) + Stage 2 (Nikon Zf Grain) on XM6 Core 0 in-place on private slot.
         * Use 64B start-in-window check so strippable cross-window planes reach XM6's own dry-run! */
        uint8_t reduced_res = (p == 0u) ? 0u : 1u;
        uint32_t y_span = (uint32_t)(d->y_bytes - yo);
        uint32_t c_span = (uint32_t)(d->uv_bytes - co);
        uint64_t shot_id = ((uint64_t)j->shot_seq << 32) ^ (j->enqueue_us * UINT64_C(0x9E3779B97F4A7C15));
        if (!shot_id) shot_id = 1u;

        if (try_xm6 && xops->hw_ready(xm6, j->cfg.xm6_mode) &&
            xops->check_iommu(xm6, d->y_dma + yo, 64u) &&
            (!want_hdf || xops->check_iommu(xm6, d->uv_dma + co, 64u))) {
            uint32_t grain_seed = xops->fold_grain_seed(shot_id ^ ((uint64_t)p * UINT64_C(0x9E3779B97F4A7C15)));
            int can_grain_xm6 = run_grain && (assets && assets->xm6_zf_raw_buf != 0);
            int can_fuse = want_hdf && can_grain_xm6 && xops->still_hdf_fused != 0;
            uint32_t dt_us = 0u;

            if (want_hdf) {
                int hrc = can_fuse
                              ? xops->still_hdf_fused(xm6, j->cfg.xm6_mode,
                                                      d->y_dma + yo, d->uv_dma + co,
                                                      d->y_dma + yo, d->uv_dma + co,
                                                      d->roi_w, d->roi_h,
                                                      d->source.y_stride, d->source.uv_stride,
                                                      y_span, c_span,
                                                      Z8_HDF_SPEC_PACK(j->cfg.hdf_level, j->cfg.hdf_style),
                                                      Z8_XM6_FMT_NV16,
                                                      j->cfg.zf_intensity, j->cfg.zf_size,
                                                      j->cfg.zf_blur_mode, reduced_res,
                                                      grain_seed, assets->xm6_zf_raw_buf, &dt_us)
                              : xops->still_hdf(xm6, j->cfg.xm6_mode,
                                                d->y_dma + yo, d->uv_dma + co,
                                                d->y_dma + yo, d->uv_dma + co,
                                                d->roi_w, d->roi_h,
                                                d->source.y_stride, d->source.uv_stride,
                                                y_span, c_span,
                                                Z8_HDF_SPEC_PACK(j->cfg.hdf_level, j->cfg.hdf_style),
                                                Z8_XM6_FMT_NV16, &dt_us);
                if (hrc == Z8_XM6_STILL_HUNG_DMA ||
                    (hrc == Z8_XM6_STILL_FALLBACK_DIRTY &&
                     __atomic_load_n(&xm6->still_hung_dma, __ATOMIC_ACQUIRE) != 0u)) {
                    return -2; /* Hung XM6 DMA -> MUST quarantine slot, NEVER force-free! */
                }
                if (hrc == Z8_XM6_STILL_OK) {
                    hdf_done = 1;
                    if (p == 0u) {
                        main_xm6 = 1u;
                        main_flags |= Z8_FPT_FLAG_MAIN_HDF_XM6;
                    } else {
                        thumb_xm6 = 1u;
                    }
                    applied |= Z8_FS_STAGE_HDF;
                    if (can_fuse) {
                        grain_done = 1;
                        if (p == 0u) {
                            main_flags |= Z8_FPT_FLAG_MAIN_GRAIN_XM6 | Z8_FPT_FLAG_MAIN_FUSED;
                        }
                        applied |= Z8_FS_STAGE_GRAIN;
                    }
                }
            }
            if (run_grain && !grain_done && (!want_hdf || hdf_done) &&
                can_grain_xm6 && xops->hw_ready(xm6, j->cfg.xm6_mode)) {
                int grc = xops->still_grain(xm6, j->cfg.xm6_mode,
                                            d->y_dma + yo, d->y_dma + yo,
                                            d->roi_w, d->roi_h,
                                            d->source.y_stride, y_span,
                                            j->cfg.zf_intensity, j->cfg.zf_size,
                                            j->cfg.zf_blur_mode, reduced_res,
                                            grain_seed, assets->xm6_zf_raw_buf, &dt_us);
                if (grc == Z8_XM6_STILL_HUNG_DMA ||
                    (grc == Z8_XM6_STILL_FALLBACK_DIRTY &&
                     __atomic_load_n(&xm6->still_hung_dma, __ATOMIC_ACQUIRE) != 0u)) {
                    return -2;
                }
                if (grc == Z8_XM6_STILL_OK) {
                    grain_done = 1;
                    if (p == 0u) {
                        main_xm6 = 1u;
                        main_flags |= Z8_FPT_FLAG_MAIN_GRAIN_XM6;
                    } else {
                        thumb_xm6 = 1u;
                    }
                    applied |= Z8_FS_STAGE_GRAIN;
                }
            }
        }

        /* ARM NEON/Scalar fallback if XM6 unavailable or partial */
        if ((want_hdf && !hdf_done) || (run_grain && !grain_done)) {
            if (p == 0u) {
                main_flags |= Z8_FPT_FLAG_MAIN_ARM_FB;
            }
            if (eng->ops.clean_dcache) {
                (void)eng->ops.clean_dcache(eng->ops.ctx, d->y_cpu, d->y_bytes);
                if (want_hdf) {
                    (void)eng->ops.clean_dcache(eng->ops.ctx, d->uv_cpu, d->uv_bytes);
                }
            }
            z8_filmsim_job fjob;
            memset(&fjob, 0, sizeof(fjob));
            fjob.abi = Z8_FILMSIM_PIPELINE_ABI;
            fjob.count = 1u;
            fjob.analysis_index = 0u;
            fjob.shot_id = shot_id ^ ((uint64_t)p * UINT64_C(0x9E3779B97F4A7C15));
            fjob.cfg = j->cfg;
            if (hdf_done) {
                fjob.cfg.hdf_level = Z8_HDF_OFF;
            }
            if (grain_done) {
                fjob.cfg.zf_intensity = 0u;
            }
            z8_filmsim_cfg_finalize(&fjob.cfg, j->cfg.seq);
            if (assets) {
                fjob.assets = *assets;
            }
            fjob.cancelled = hda_grade_yield_cb;
            fjob.cancel_ctx = eng;
            uint32_t pstages = 0u;
            fjob.stages_applied_out = &pstages;
            fjob.planes[0].y = d->y_cpu + yo;
            fjob.planes[0].c = d->uv_cpu + co;
            fjob.planes[0].y_bytes = d->y_bytes - yo;
            fjob.planes[0].c_bytes = d->uv_bytes - co;
            fjob.planes[0].width = d->roi_w;
            fjob.planes[0].height = d->roi_h;
            fjob.planes[0].y_stride = d->source.y_stride;
            fjob.planes[0].c_stride = d->source.uv_stride;
            fjob.planes[0].format = Z8_FS_FMT_NV16;
            fjob.planes[0].is_full_res = (p == 0u) ? 1u : 0u;

            int rc = z8_filmsim_apply_group(&fjob, ws_cpu, ws_bytes);
            if (rc != Z8_FS_OK) {
                return -1;
            }
            applied |= pstages;
            cpu_dirty = 1;
        }
        if (cpu_dirty && eng->ops.clean_dcache) {
            (void)eng->ops.clean_dcache(eng->ops.ctx, d->y_cpu, d->y_bytes);
            (void)eng->ops.clean_dcache(eng->ops.ctx, d->uv_cpu, d->uv_bytes);
        }
        (void)lut_done;
    }

    j->stages_applied = applied;
    /* Main-only XM6 tracking: never let 160x120 thumb XM6 mask Main ARM fallback
     * or trigger redundant 91 MiB D-cache invalidation in Step 0 MPF downsample! */
    j->used_xm6 = main_xm6;
    {
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        if (main_xm6) z8_fpt_inc(&fpt->hda_main_xm6_ok);
        if (main_flags & Z8_FPT_FLAG_MAIN_FUSED) z8_fpt_inc(&fpt->hda_main_xm6_fused);
        if (main_flags & Z8_FPT_FLAG_MAIN_ARM_FB) z8_fpt_inc(&fpt->hda_main_arm_fb);
        if (thumb_xm6) z8_fpt_inc(&fpt->hda_thumb_xm6_ok);
        z8_fpt_set(&fpt->hda_last_slot_idx, j->pool_slot);
        z8_fpt_set(&fpt->hda_last_main_flags, main_flags);
        z8_fpt_touch(fpt);
    }
    return 0;
}

/* One transaction per DCF file. No startup sweep ever deletes sidecars.
 * .HBK with data is the original JPEG, .HTM is disposable only if this
 * invocation created it and the original still has its normal name. */
#include "z8_zf_grain.h"
#ifndef HDA_TX_SEC
#define HDA_TX_SEC
#endif

static HDA_TX_SEC int hda_same_media(Z8HdfAsyncEngine *eng, const Z8HdfAsyncJob *j)
{
    return eng->ops.current_card_epoch &&
           eng->ops.current_card_epoch(eng->ops.ctx) == j->card_epoch;
}

static HDA_TX_SEC int hda_can_swap(Z8HdfAsyncEngine *eng, const Z8HdfAsyncJob *j)
{
    return !__atomic_load_n(&eng->recovery_required, __ATOMIC_ACQUIRE) &&
           !hda_standby_active(eng) && !hda_playback_active_live(eng) &&
           hda_same_media(eng, j);
}

/* open_read failure does not prove absence. Never remove a pre-existing
 * backup, even on a read error. Probe with exclusive create, then release
 * only our own empty reservation. Both renames still require exclusive
 * ownership of the directory by the camera during the short swap. */
static HDA_TX_SEC int hda_vacant(Z8HdfAsyncEngine *eng, const Z8HdfAsyncJob *j,
                                 const char *path)
{
    const Z8HdfFileOps *f = &eng->ops.file_ops;
    void *ctx = eng->ops.ctx;
    int fd = -1;
    return hda_same_media(eng, j) && !f->create_exclusive(ctx, path, &fd) &&
           fd >= 0 && !f->close(ctx, fd) && hda_same_media(eng, j) &&
           !f->remove_file(ctx, path);
}

static HDA_TX_SEC int hda_staged_ok(Z8HdfAsyncEngine *eng, const Z8HdfAsyncJob *j,
                                     const char *path, uint8_t *io, size_t cap,
                                     size_t prefix, const uint8_t *main, size_t bytes,
                                     size_t tail, uint32_t expected)
{
    const Z8HdfFileOps *f = &eng->ops.file_ops;
    void *ctx = eng->ops.ctx;
    int fd = -1;
    uint64_t len = 0;
    if (!hda_can_swap(eng, j) || f->open_read(ctx, path, &fd) || fd < 0) return 0;
    int ok = cap && !f->file_size(ctx, fd, &len) && len == prefix + bytes + tail;
    uint32_t crc = 0;
    /* The full main JPEG is still in RAM. Check it byte-for-byte. Only
     * the displaced EXIF/MPF prefix and tail require a streaming checksum. */
    while (ok && (prefix || bytes || tail)) {
        size_t *rem = prefix ? &prefix : bytes ? &bytes : &tail;
        size_t n = *rem < cap ? *rem : cap;
        size_t got = 0;
        if (!hda_can_swap(eng, j) || f->read(ctx, fd, io, n, &got) || got != n) {
            ok = 0;
        } else if (rem == &bytes) {
            ok = memcmp(io, main, n) == 0;
            main += n;
        } else {
            crc = z8_zf_grain_crc32_update(crc, io, n);
        }
        *rem -= n;
    }
    return !f->close(ctx, fd) && ok && crc == expected;
}

static int hda_write_all(Z8HdfAsyncEngine *eng, const Z8HdfAsyncJob *j, int fd,
                         const uint8_t *buf, size_t len)
{
    size_t off = 0u;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 262144u) chunk = 262144u;
        size_t put = 0u;
        if (!hda_can_swap(eng, j) ||
            eng->ops.file_ops.write(eng->ops.ctx, fd, buf + off, chunk, &put) != 0 || put != chunk) {
            return -1;
        }
        off += put;
    }
    return 0;
}

static HDA_COMMIT_SEC int hda_copy_range_crc(Z8HdfAsyncEngine *eng, const Z8HdfAsyncJob *j,
                              int in_fd, int out_fd, uint64_t src_off, size_t len,
                              uint8_t *io_cpu, uint32_t io_cap, uint32_t *crc_io)
{
    const Z8HdfFileOps *f = &eng->ops.file_ops;
    uint64_t actual = 0u;
    if (!len) return 0;
    if (f->seek(eng->ops.ctx, in_fd, src_off, &actual) != 0 || actual != src_off) {
        return -1;
    }
    size_t rem = len;
    while (rem > 0u) {
        size_t chunk = (rem < io_cap) ? rem : io_cap;
        size_t r_got = 0u;
        if (f->read(eng->ops.ctx, in_fd, io_cpu, chunk, &r_got) != 0 || r_got != chunk ||
            hda_write_all(eng, j, out_fd, io_cpu, r_got) != 0) {
            return -1;
        }
        *crc_io = z8_zf_grain_crc32_update(*crc_io, io_cpu, r_got);
        rem -= r_got;
    }
    return 0;
}

/* Encode graded NV16 via stock HW JPEG 0x40e82090 + splice EXIF/MPF/IFD1-Thumb +
 * recoverable FAT swap. Two native renames are not an atomic operation. */
static HDA_COMMIT_SEC int hda_encode_and_commit_job(Z8HdfAsyncEngine *eng, Z8HdfAsyncJob *j,
                                     const struct z8_nfsp_allocation *wblk)
{
    const Z8HdfFileOps *f = &eng->ops.file_ops;
    if (!hda_can_swap(eng, j)) return Z8_HDA_ERR_SUSPENDED;
    if (!f->seek || !eng->ops.hw_jpeg_encode || !wblk || !wblk->cpu || !j->main_jpeg_cap.valid ||
        !f->open_read || !f->create_exclusive || !f->read || !f->write ||
        !f->close || !f->remove_file || !f->rename_file || !f->file_size) {
        return Z8_HDA_ERR_FILE_IO;
    }

    int full_slab = (eng->work_slab_bytes >= Z8_HDF_WORK_SLAB_BYTES);
    uint8_t *jpeg_cpu = wblk->cpu;
    uint64_t jpeg_dma = wblk->dma;
    uint32_t jpeg_cap = full_slab ? Z8_HDF_WORK_JPEG_CAP : (eng->work_slab_bytes / 2u);
    uint8_t *io_cpu = full_slab ? (wblk->cpu + Z8_HDF_WORK_IO_OFF) : (wblk->cpu + jpeg_cap);
    uint32_t io_cap = full_slab ? Z8_HDF_WORK_IO_BYTES : ((eng->work_slab_bytes - jpeg_cap) / 2u);
    uint8_t *thumb_cpu = full_slab ? (wblk->cpu + Z8_HDF_WORK_THUMB_OFF) : (io_cpu + io_cap);
    uint64_t thumb_dma = wblk->dma + (uint64_t)(thumb_cpu - wblk->cpu);
    uint32_t thumb_cap = 0u;
    uint8_t *preview_cpu = 0;
    uint64_t preview_dma = 0u;
    uint32_t preview_cap = 0u;
    uint8_t *small_cpu = 0;
    uint64_t small_dma = 0u;
    uint32_t small_cap = 0u;
    if (full_slab) {
        thumb_cap   = Z8_HDF_WORK_THUMB_CAP;
        preview_cpu = wblk->cpu + Z8_HDF_WORK_PREVIEW_OFF;
        preview_dma = wblk->dma + Z8_HDF_WORK_PREVIEW_OFF;
        preview_cap = Z8_HDF_WORK_PREVIEW_CAP;
        small_cpu   = wblk->cpu + Z8_HDF_WORK_SMALL_OFF;
        small_dma   = wblk->dma + Z8_HDF_WORK_SMALL_OFF;
        small_cap   = Z8_HDF_WORK_SMALL_CAP;
    } else {
        uint32_t rem = eng->work_slab_bytes - (uint32_t)(thumb_cpu - wblk->cpu);
        thumb_cap = (rem / 4u) & ~511u;
        preview_cap = (rem / 2u) & ~511u;
        small_cap = rem - thumb_cap - preview_cap;
        preview_cpu = thumb_cpu + thumb_cap;
        preview_dma = wblk->dma + (uint64_t)(preview_cpu - wblk->cpu);
        small_cpu = preview_cpu + preview_cap;
        small_dma = wblk->dma + (uint64_t)(small_cpu - wblk->cpu);
    }

    /* 0A. Early exact coding-stream identity check BEFORE HW JPEG encode.
     *     If an earlier burst shot was dormant/dropped or closed out-of-order,
     *     return Z8_HDA_ERR_IDENTITY_RETRY so the worker un-consumes this dcf_ring
     *     entry and tries the next candidate with ZERO wasted encode and ZERO cascade. */
    {
        int pre_fd = -1;
        uint64_t pre_size = 0u;
        if (!hda_can_swap(eng, j)) return Z8_HDA_ERR_SUSPENDED;
        if (f->open_read(eng->ops.ctx, j->dcf_path, &pre_fd) != 0 || pre_fd < 0) {
            return Z8_HDA_ERR_FILE_IO;
        }
        int pre_ok = (f->file_size(eng->ops.ctx, pre_fd, &pre_size) == 0 &&
                      pre_size >= 64u &&
                      hda_match_stock(eng, j, pre_fd, io_cpu, io_cap, pre_size));
        (void)f->close(eng->ops.ctx, pre_fd);
        if (!pre_ok) {
            return hda_can_swap(eng, j) ? Z8_HDA_ERR_IDENTITY_RETRY : Z8_HDA_ERR_SUSPENDED;
        }
    }

    /* 0. Optional graded MPF[2] (1620x1080) & MPF[1] (640x424) re-encode using jpeg_cpu
     *    as temporary NV16 downsample staging BEFORE Main HW JPEG overwrites jpeg_cpu.
     *    Fixes Playback 1x view losing HDF/Grain (Z8 Playback decodes MPF[2] 1620x1080!). */
    if (!hda_can_swap(eng, j)) return Z8_HDA_ERR_SUSPENDED;
    uint64_t t_enc0 = hda_now_us(eng);
    uint32_t preview_jpg_len = 0u;
    uint32_t small_jpg_len = 0u;
    int want_prev_mpf = (j->preview_meta.present && j->preview_jpeg_cap.valid &&
                         preview_cpu && preview_cap >= 1024u);
    int want_small_mpf = (j->small_meta.present && j->small_jpeg_cap.valid &&
                          small_cpu && small_cap >= 1024u);
    if (want_prev_mpf || want_small_mpf) {
        /* If XM6 wrote graded pixels to DRAM, clean/invalidate main_plane so ARM reads fresh DRAM. */
        if (j->used_xm6 && eng->ops.clean_dcache) {
            (void)eng->ops.clean_dcache(eng->ops.ctx, j->main_plane.y_cpu, j->main_plane.y_bytes);
            (void)eng->ops.clean_dcache(eng->ops.ctx, j->main_plane.uv_cpu, j->main_plane.uv_bytes);
        }
        _Alignas(16) uint8_t stage_desc[Z8_PHOTO_DESCRIPTOR_BYTES];
        uint32_t stage_bytes = 0u;
        if (want_prev_mpf &&
            hda_downsample_nv16(&j->main_plane, &j->preview_meta,
                                jpeg_cpu, jpeg_dma, jpeg_cap, stage_desc, &stage_bytes)) {
            if (!hda_can_swap(eng, j)) return Z8_HDA_ERR_SUSPENDED;
            if (!eng->ops.clean_dcache ||
                eng->ops.clean_dcache(eng->ops.ctx, jpeg_cpu, stage_bytes)) {
                uint32_t out_n = 0u;
                if (eng->ops.hw_jpeg_encode(eng->ops.ctx, j->preview_jpeg_cap.engine_id,
                                            &j->preview_jpeg_cap, stage_desc,
                                            preview_dma, preview_cpu, preview_cap, &out_n) &&
                    out_n >= 16u && out_n <= preview_cap &&
                    preview_cpu[0] == 0xFFu && preview_cpu[1] == 0xD8u &&
                    preview_cpu[out_n - 2u] == 0xFFu && preview_cpu[out_n - 1u] == 0xD9u) {
                    preview_jpg_len = out_n;
                    j->preview_jpg_bytes = out_n;
                }
            }
        }
        if (want_small_mpf &&
            hda_downsample_nv16(&j->main_plane, &j->small_meta,
                                jpeg_cpu, jpeg_dma, jpeg_cap, stage_desc, &stage_bytes)) {
            if (!hda_can_swap(eng, j)) return Z8_HDA_ERR_SUSPENDED;
            if (!eng->ops.clean_dcache ||
                eng->ops.clean_dcache(eng->ops.ctx, jpeg_cpu, stage_bytes)) {
                uint32_t out_n = 0u;
                if (eng->ops.hw_jpeg_encode(eng->ops.ctx, j->small_jpeg_cap.engine_id,
                                            &j->small_jpeg_cap, stage_desc,
                                            small_dma, small_cpu, small_cap, &out_n) &&
                    out_n >= 16u && out_n <= small_cap &&
                    small_cpu[0] == 0xFFu && small_cpu[1] == 0xD8u &&
                    small_cpu[out_n - 2u] == 0xFFu && small_cpu[out_n - 1u] == 0xD9u) {
                    small_jpg_len = out_n;
                    j->small_jpg_bytes = out_n;
                }
            }
        }
    }

    /* 1. Hardware JPEG encode Main NV16 -> jpeg_cpu via stock 0x40e82090 */
    if (!hda_can_swap(eng, j)) return Z8_HDA_ERR_SUSPENDED;
    uint32_t main_jpg_len = 0u;
    int enc_ok = eng->ops.hw_jpeg_encode(eng->ops.ctx, j->main_jpeg_cap.engine_id,
                                         &j->main_jpeg_cap, j->main_plane.descriptor,
                                         jpeg_dma, jpeg_cpu, jpeg_cap, &main_jpg_len);
    if (!enc_ok || main_jpg_len < 16u || main_jpg_len > jpeg_cap) {
        return Z8_HDA_ERR_HW_JPEG;
    }
    j->main_jpg_bytes = main_jpg_len;

    /* 2. Optional Hardware JPEG encode 160x120 Thumbnail NV16 -> thumb_cpu */
    uint32_t thumb_jpg_len = 0u;
    if (j->thumb_plane.present && j->thumb_jpeg_cap.valid && thumb_cap >= 1024u) {
        if (!hda_can_swap(eng, j)) return Z8_HDA_ERR_SUSPENDED;
        if (eng->ops.hw_jpeg_encode(eng->ops.ctx, j->thumb_jpeg_cap.engine_id,
                                    &j->thumb_jpeg_cap, j->thumb_plane.descriptor,
                                    thumb_dma, thumb_cpu, thumb_cap, &thumb_jpg_len) &&
            thumb_jpg_len >= 16u && thumb_jpg_len <= thumb_cap) {
            j->thumb_jpg_bytes = thumb_jpg_len;
        } else {
            thumb_jpg_len = 0u;
        }
    }
    uint64_t t_io0 = hda_now_us(eng);
    if (t_io0 >= t_enc0) {
        volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
        z8_fpt_set(&fpt->hda_last_encode_us, z8_fpt_clamp_us(t_io0 - t_enc0));
    }

    /* 3. Read original DSC_xxxx.JPG header prefix & splice preserving EXIF/APP1/MPF/IFD1 */
    int in_fd = -1, out_fd = -1;
    if (!hda_can_swap(eng, j)) return Z8_HDA_ERR_SUSPENDED;
    if (f->open_read(eng->ops.ctx, j->dcf_path, &in_fd) != 0 || in_fd < 0) {
        return Z8_HDA_ERR_FILE_IO;
    }
    uint64_t orig_size = 0u;
    if (f->file_size(eng->ops.ctx, in_fd, &orig_size) != 0 || orig_size < 64u ||
        !hda_match_stock(eng, j, in_fd, io_cpu, io_cap, orig_size)) {
        (void)f->close(eng->ops.ctx, in_fd);
        return Z8_HDA_ERR_IDENTITY;
    }
    size_t hdr_read = (orig_size < (uint64_t)io_cap) ? (size_t)orig_size : (size_t)io_cap;
    size_t got = 0u;
    if (f->read(eng->ops.ctx, in_fd, io_cpu, hdr_read, &got) != 0 || got != hdr_read) {
        (void)f->close(eng->ops.ctx, in_fd);
        return Z8_HDA_ERR_FILE_IO;
    }

    Z8HdfMpfSplicePlan mpf_plan;
    memset(&mpf_plan, 0, sizeof(mpf_plan));
    if ((preview_jpg_len > 0u || small_jpg_len > 0u) &&
        z8_hdf_parse_mpf_plan(io_cpu, hdr_read, (size_t)orig_size, &mpf_plan) > 0 &&
        mpf_plan.sub_count > 0u) {
        for (uint32_t s = 0u; s < mpf_plan.sub_count; ++s) {
            uint32_t mtype = mpf_plan.sub[s].attr & UINT32_C(0x00FFFFFF);
            const uint8_t *gdata = 0;
            uint32_t glen = 0u;
            if (mtype == UINT32_C(0x010001) && small_jpg_len > 0u) {
                gdata = small_cpu;
                glen = small_jpg_len;
            } else if (mtype == UINT32_C(0x010002) && preview_jpg_len > 0u) {
                gdata = preview_cpu;
                glen = preview_jpg_len;
            }
            if (gdata && glen >= 16u) {
                uint32_t gskip = hda_code_start(gdata, glen);
                uint32_t opref = hda_probe_mpf_sub_prefix(eng, in_fd,
                                                          mpf_plan.sub[s].orig_abs_off,
                                                          mpf_plan.sub[s].orig_size);
                if (gskip >= 2u && gskip < glen - 2u &&
                    opref >= 2u && opref < mpf_plan.sub[s].orig_size) {
                    mpf_plan.sub[s].orig_prefix_len = opref;
                    mpf_plan.sub[s].graded_data = gdata;
                    mpf_plan.sub[s].graded_len = glen;
                    mpf_plan.sub[s].graded_skip = gskip;
                }
            }
        }
    }

    size_t hdr_prefix_len = 0u, main_skip = 0u, tail_off = 0u, tail_len = 0u;
    if (z8_hdf_prepare_spliced_jpeg_header_ex(io_cpu, hdr_read, (size_t)orig_size,
                                              jpeg_cpu, main_jpg_len,
                                              thumb_jpg_len ? thumb_cpu : 0, thumb_jpg_len,
                                              mpf_plan.sub_count ? &mpf_plan : 0,
                                              &hdr_prefix_len, &main_skip,
                                              &tail_off, &tail_len) != 0) {
        (void)f->close(eng->ops.ctx, in_fd);
        return Z8_HDA_ERR_SPLICE;
    }

    /* 4. Keep the DCF basename and replace only its extension (8.3). */
    char tmp_path[Z8_HDF_PATH_MAX], bak_path[Z8_HDF_PATH_MAX];
    size_t n = 0u;
    while (n < sizeof(tmp_path) && j->dcf_path[n]) ++n;
    if (n == sizeof(tmp_path) || !hda_is_jpg_path(j->dcf_path)) {
        (void)f->close(eng->ops.ctx, in_fd);
        return Z8_HDA_ERR_FILE_IO;
    }
    memcpy(tmp_path, j->dcf_path, n - 3u);
    memcpy(bak_path, j->dcf_path, n - 3u);
    memcpy(tmp_path + n - 3u, "HTM", 4u);
    memcpy(bak_path + n - 3u, "HBK", 4u);
    void *ctx = eng->ops.ctx;
    int proceed = hda_can_swap(eng, j);
    if (!proceed || f->create_exclusive(ctx, tmp_path, &out_fd) || out_fd < 0) {
        (void)f->close(ctx, in_fd);
        return proceed ? Z8_HDA_ERR_FILE_IO : Z8_HDA_ERR_SUSPENDED;
    }
    uint32_t crc = z8_zf_grain_crc32_update(0, io_cpu, hdr_prefix_len);
    int io_err = 0;
    if (hda_write_all(eng, j, out_fd, io_cpu, hdr_prefix_len) != 0 ||
        hda_write_all(eng, j, out_fd, jpeg_cpu + main_skip, main_jpg_len - main_skip) != 0) {
        io_err = 1;
    }

    /* Append trailing MPF preview entries (graded MPF[1]/MPF[2] when encoded, else verbatim). */
    if (!io_err && tail_len > 0u && f->seek) {
        if (mpf_plan.replaced_mask != 0u) {
            for (uint32_t s = 0u; s < mpf_plan.sub_count && !io_err; ++s) {
                const Z8HdfMpfSubEntry *se = &mpf_plan.sub[s];
                if (se->new_pad_bytes > 0u) {
                    uint32_t p = se->new_pad_bytes;
                    if (p > io_cap) {
                        io_err = 1;
                        break;
                    }
                    memset(io_cpu, 0, p);
                    if (hda_write_all(eng, j, out_fd, io_cpu, p) != 0) {
                        io_err = 1;
                        break;
                    }
                    crc = z8_zf_grain_crc32_update(crc, io_cpu, p);
                }
                if (mpf_plan.replaced_mask & (1u << s)) {
                    if (hda_copy_range_crc(eng, j, in_fd, out_fd, se->orig_abs_off,
                                           se->orig_prefix_len, io_cpu, io_cap, &crc) != 0) {
                        io_err = 1;
                        break;
                    }
                    const uint8_t *gb = se->graded_data + se->graded_skip;
                    size_t gl = (size_t)(se->graded_len - se->graded_skip);
                    if (hda_write_all(eng, j, out_fd, gb, gl) != 0) {
                        io_err = 1;
                        break;
                    }
                    crc = z8_zf_grain_crc32_update(crc, gb, gl);
                } else {
                    if (hda_copy_range_crc(eng, j, in_fd, out_fd, se->orig_abs_off,
                                           se->orig_size, io_cpu, io_cap, &crc) != 0) {
                        io_err = 1;
                        break;
                    }
                }
            }
            if (!io_err && mpf_plan.trailing_len > 0u) {
                if (hda_copy_range_crc(eng, j, in_fd, out_fd, mpf_plan.trailing_orig_off,
                                       mpf_plan.trailing_len, io_cpu, io_cap, &crc) != 0) {
                    io_err = 1;
                }
            }
        } else {
            if (hda_copy_range_crc(eng, j, in_fd, out_fd, (uint64_t)tail_off,
                                   tail_len, io_cpu, io_cap, &crc) != 0) {
                io_err = 1;
            }
        }
    }

    int c_in = f->close(eng->ops.ctx, in_fd);
    int c_out = f->close(eng->ops.ctx, out_fd);
    int failure = Z8_HDA_ERR_FILE_IO;
    size_t body_len = main_jpg_len - main_skip;
    if (io_err || c_in || c_out ||
        !hda_staged_ok(eng, j, tmp_path, io_cpu, io_cap, hdr_prefix_len,
                       jpeg_cpu + main_skip, body_len, tail_len, crc) ||
        !hda_can_swap(eng, j) || !hda_vacant(eng, j, bak_path)) goto discard;

    /* Reopen and match the current file, never a stale descriptor. */
    if (!hda_can_swap(eng, j) || f->open_read(ctx, j->dcf_path, &in_fd)) goto discard;
    failure = Z8_HDA_ERR_IDENTITY;
    int matched = !f->file_size(ctx, in_fd, &orig_size) &&
                  hda_match_stock(eng, j, in_fd, io_cpu, io_cap, orig_size);
    if (f->close(ctx, in_fd) || !matched || !hda_can_swap(eng, j)) goto discard;

    failure = Z8_HDA_ERR_RENAME;
    /* A failed acknowledgement may arrive after the FAT rename took effect. */
    if (f->rename_file(ctx, j->dcf_path, bak_path)) goto recovery;
    if (!hda_can_swap(eng, j) || f->rename_file(ctx, tmp_path, j->dcf_path)) {
        /* Do not overwrite an unexpected replacement or touch a new card. */
        if (!hda_vacant(eng, j, j->dcf_path) || !hda_same_media(eng, j) ||
            f->rename_file(ctx, bak_path, j->dcf_path)) goto recovery;
        goto discard;
    }

    /* Never destroy a recoverable original if installation is ambiguous. */
    if (!hda_same_media(eng, j) || f->open_read(ctx, j->dcf_path, &in_fd)) goto recovery;
    int installed = !f->file_size(ctx, in_fd, &orig_size) &&
                    orig_size == hdr_prefix_len + body_len + tail_len;
    if (f->close(ctx, in_fd) || !installed || !hda_same_media(eng, j) ||
        f->remove_file(ctx, bak_path)) goto recovery;
    {
        uint64_t t_io1 = hda_now_us(eng);
        if (t_io1 >= t_io0) {
            volatile Z8PhotoPerfTelem *fpt = z8_photo_perf_telem();
            z8_fpt_set(&fpt->hda_last_io_us, z8_fpt_clamp_us(t_io1 - t_io0));
            z8_fpt_touch(fpt);
        }
    }
    return Z8_HDA_ERR_NONE;

discard:
    if (hda_same_media(eng, j) && !f->remove_file(ctx, tmp_path) &&
        hda_playback_active_live(eng)) return Z8_HDA_ERR_SUSPENDED;
    return failure;

recovery:
    __atomic_store_n(&eng->recovery_required, 1u, __ATOMIC_RELEASE);
    return Z8_HDA_ERR_RECOVERY;
}

/* ---- Pure-Scalar JPEG SOF0 Header Parser, Auto Review Priority & PAIRQ Barrier ---- */

HDA_REVIEW_SEC int z8_hdf_parse_sof0(const uint8_t *jpg, size_t len,
                                     uint32_t *w_out, uint32_t *h_out,
                                     uint32_t *fmt_out)
{
    if (!jpg || len < 16u || jpg[0] != 0xFFu || jpg[1] != 0xD8u) {
        return 0;
    }
    size_t pos = 2u;
    while (pos + 2u <= len) {
        if (jpg[pos] != 0xFFu) {
            return 0;
        }
        while (pos + 1u < len && jpg[pos + 1u] == 0xFFu) {
            ++pos;
        }
        if (pos + 2u > len) {
            return 0;
        }
        uint8_t m = jpg[pos + 1u];
        if (m == 0xD9u || m == 0xDAu || m == 0x00u) {
            return 0;
        }
        if ((m >= 0xD0u && m <= 0xD8u) || m == 0x01u) {
            pos += 2u;
            continue;
        }
        if (pos + 4u > len) {
            return 0;
        }
        uint16_t seg_len = rd_u16_be(jpg + pos + 2u);
        if (seg_len < 2u || pos + 2u + (size_t)seg_len > len) {
            return 0;
        }
        if (m == 0xC0u) {
            if (seg_len < 17u) {
                return 0;
            }
            uint8_t prec = jpg[pos + 4u];
            uint32_t h   = rd_u16_be(jpg + pos + 5u);
            uint32_t w   = rd_u16_be(jpg + pos + 7u);
            uint8_t nf   = jpg[pos + 9u];
            if (prec != 8u || nf != 3u || w < 16u || h < 16u ||
                w > Z8_FILMSIM_MAX_WIDTH || h > 8192u || (w & 1u) != 0u) {
                return 0;
            }
            uint8_t s0 = jpg[pos + 11u];
            uint8_t s1 = jpg[pos + 14u];
            uint8_t s2 = jpg[pos + 17u];
            if (s1 != 0x11u || s2 != 0x11u || (s0 != 0x21u && s0 != 0x22u)) {
                return 0;
            }
            if (w_out) *w_out = w;
            if (h_out) *h_out = h;
            if (fmt_out) *fmt_out = (s0 == 0x21u) ? 1u : 2u; /* 1=NV16 4:2:2, 2=NV12 4:2:0 */
            return 1;
        }
        pos += 2u + (size_t)seg_len;
    }
    return 0;
}

HDA_REVIEW_SEC int z8_hdf_async_review_request(Z8HdfAsyncEngine *eng, uint64_t outer)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !outer || hda_standby_active(eng)) {
        return 0;
    }
    int matched = 0;
    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
        Z8HdfAsyncJob *j = &eng->queue[i];
        if (j->outer == outer && !j->abandoned &&
            j->state != Z8_HDA_JOB_EMPTY && j->state != Z8_HDA_JOB_DONE) {
            if (!j->review_priority) {
                j->review_priority = 1u;
                eng->telem_shadow.review_prio_hits += 1u;
                hda_publish_telem_locked(eng);
            }
            matched = 1;
            break;
        }
    }
    if (!matched) {
        for (unsigned i = 0u; i < Z8_HDF_DEFER_CAP; ++i) {
            Z8HdfDeferredJob *d = &eng->defer[i];
            if (d->outer == outer && d->state != Z8_HDA_DEFER_EMPTY) {
                if (!d->review_priority) {
                    d->review_priority = 1u;
                    eng->telem_shadow.review_prio_hits += 1u;
                    hda_publish_telem_locked(eng);
                }
                matched = 1;
                break;
            }
        }
    }
    hda_unlock(eng);
    return matched;
}

HDA_REVIEW_SEC int z8_hdf_async_review_should_wait(Z8HdfAsyncEngine *eng, uint64_t outer)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !outer ||
        hda_standby_active(eng) || hda_playback_active_live(eng)) {
        return 0;
    }
    int should_wait = 0;
    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
        const Z8HdfAsyncJob *j = &eng->queue[i];
        if (j->outer == outer && !j->abandoned && !j->graded_done &&
            (j->state == Z8_HDA_JOB_WAIT_META ||
             j->state == Z8_HDA_JOB_QUEUED ||
             j->state == Z8_HDA_JOB_GRADING)) {
            should_wait = 1;
            break;
        }
    }
    hda_unlock(eng);
    return should_wait;
}

HDA_REVIEW_SEC int z8_hdf_async_review_begin(Z8HdfAsyncEngine *eng, uint64_t outer,
                                             const void *original_params, void *local_params,
                                             uint32_t *job_idx_out)
{
    if (job_idx_out) {
        *job_idx_out = HDA_INVALID_IDX;
    }
    if (!eng || eng->magic != Z8_HDA_MAGIC || !outer || !original_params || !local_params ||
        hda_standby_active(eng) || hda_playback_active_live(eng)) {
        return 0;
    }
    const uint8_t *orig_bytes = (const uint8_t *)original_params;
    const uint8_t *orig_desc  = orig_bytes + Z8_NFSP_REVIEW_DESC_OFFSET;
    uint32_t stripes = hda_u32_le(orig_bytes + Z8_NFSP_REVIEW_STRIPE_COUNT_OFFSET);

    int swapped = 0;
    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
        Z8HdfAsyncJob *j = &eng->queue[i];
        if (j->outer != outer || j->abandoned || !j->graded_done || !j->main_plane.present ||
            (j->state != Z8_HDA_JOB_GRADED_WAIT_META &&
             j->state != Z8_HDA_JOB_GRADED_WAIT_DCF &&
             j->state != Z8_HDA_JOB_COMMITTING &&
             j->state != Z8_HDA_JOB_REVIEW_PINNED)) {
            continue;
        }
        if (j->pool_slot >= Z8_HDF_POOL_SLOTS) {
            continue;
        }
        uint32_t sst = eng->slots[j->pool_slot].state;
        if (sst == Z8_HDA_SLOT_UNALLOC || sst == Z8_HDA_SLOT_FREE || sst == Z8_HDA_SLOT_QUARANTINED) {
            continue;
        }
        /* Match BOTH FUN_40eae640 (passes MAIN) and FUN_40eade18 (passes PREVIEW or MAIN):
         * 0x40e85c54 scales directly from input_desc -> output_desc with no precomputed ratio. */
        const struct z8_photo_descriptor *src_ref = 0;
        if (memcmp(orig_desc, j->main_plane.orig_descriptor, Z8_PHOTO_DESCRIPTOR_BYTES) == 0) {
            src_ref = &j->main_plane.source;
        } else if (j->preview_meta.present &&
                   memcmp(orig_desc, j->preview_meta.orig_descriptor, Z8_PHOTO_DESCRIPTOR_BYTES) == 0) {
            src_ref = &j->preview_meta.source;
        }
        if (!src_ref) {
            continue;
        }
        if (stripes != 0u) {
            if (stripes != 1u ||
                hda_u64_le(orig_bytes + Z8_NFSP_REVIEW_Y_ADDR_OFFSET) != src_ref->y_address ||
                hda_u64_le(orig_bytes + Z8_NFSP_REVIEW_UV_ADDR_OFFSET) != src_ref->uv_address ||
                hda_u64_le(orig_bytes + Z8_NFSP_REVIEW_Y_ADDR_OFFSET + 8u) != 0u ||
                hda_u64_le(orig_bytes + Z8_NFSP_REVIEW_Y_ADDR_OFFSET + 16u) != 0u ||
                hda_u64_le(orig_bytes + Z8_NFSP_REVIEW_Y_ADDR_OFFSET + 24u) != 0u ||
                hda_u64_le(orig_bytes + Z8_NFSP_REVIEW_UV_ADDR_OFFSET + 8u) != 0u ||
                hda_u64_le(orig_bytes + Z8_NFSP_REVIEW_UV_ADDR_OFFSET + 16u) != 0u ||
                hda_u64_le(orig_bytes + Z8_NFSP_REVIEW_UV_ADDR_OFFSET + 24u) != 0u) {
                continue;
            }
        }
        j->review_pin += 1u;
        memcpy(local_params, original_params, Z8_NFSP_REVIEW_PARAMS_BYTES);
        memcpy((uint8_t *)local_params + Z8_NFSP_REVIEW_DESC_OFFSET,
               j->main_plane.descriptor, Z8_PHOTO_DESCRIPTOR_BYTES);
        if (stripes == 1u) {
            hda_put64_le((uint8_t *)local_params + Z8_NFSP_REVIEW_Y_ADDR_OFFSET, j->main_plane.y_dma);
            hda_put64_le((uint8_t *)local_params + Z8_NFSP_REVIEW_UV_ADDR_OFFSET, j->main_plane.uv_dma);
        }
        eng->telem_shadow.review_swaps_ok += 1u;
        hda_publish_telem_locked(eng);
        if (job_idx_out) {
            *job_idx_out = i;
        }
        swapped = 1;
        break;
    }
    hda_unlock(eng);
    return swapped;
}

HDA_REVIEW_SEC void z8_hdf_async_review_end(Z8HdfAsyncEngine *eng, uint32_t job_idx)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || job_idx >= Z8_HDF_QUEUE_CAP) {
        return;
    }
    hda_lock(eng);
    Z8HdfAsyncJob *j = &eng->queue[job_idx];
    if (j->review_pin > 0u) {
        j->review_pin -= 1u;
        if (j->review_pin == 0u &&
            (j->state == Z8_HDA_JOB_REVIEW_PINNED || j->abandoned)) {
            hda_return_slot_locked(eng, j->pool_slot, 0);
            j->state = Z8_HDA_JOB_DONE;
            while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
                eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
                eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
                eng->q_count -= 1u;
            }
            hda_publish_telem_locked(eng);
        }
    }
    hda_unlock(eng);
}

HDA_REV_SEC uint32_t z8_hdf_async_review_swap_seq(const Z8HdfAsyncEngine *eng)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return 0u;
    }
    return __atomic_load_n(&eng->review_scaler_swap_seq, __ATOMIC_ACQUIRE);
}

HDA_REV_SEC void z8_hdf_async_review_note_scaler_swap(Z8HdfAsyncEngine *eng)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC) {
        return;
    }
    __atomic_fetch_add(&eng->review_scaler_swap_seq, 1u, __ATOMIC_RELEASE);
}

HDA_REV_SEC int z8_hdf_async_review_post_grade(Z8HdfAsyncEngine *eng, uint64_t ctx,
                                               const Z8FilmSimConfig *cfg,
                                               int want_hdf, int want_grain)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || !ctx || !cfg ||
        (!want_hdf && !want_grain) || !eng->ops.read_ram ||
        !eng->ops.grade_review_fast ||
        hda_standby_active(eng) || hda_playback_active_live(eng)) {
        return 0;
    }
    uint64_t outer = 0u, r688 = 0u, r690 = 0u, desc_va = 0u;
    if (!eng->ops.read_ram(eng->ops.ctx, ctx + 0x18u, &outer, 8u) || !outer) {
        return 0;
    }
    (void)eng->ops.read_ram(eng->ops.ctx, outer + 0x688u, &r688, 8u);
    (void)eng->ops.read_ram(eng->ops.ctx, outer + 0x690u, &r690, 8u);
    if (!r688 && !r690) {
        return 0;
    }
    if (!eng->ops.read_ram(eng->ops.ctx, ctx + 0x6560u, &desc_va, 8u) || !desc_va) {
        return 0;
    }
    uint8_t raw[Z8_PHOTO_DESCRIPTOR_BYTES];
    struct z8_photo_descriptor desc;
    if (!eng->ops.read_ram(eng->ops.ctx, desc_va, raw, sizeof(raw)) ||
        !z8_photo_decode(raw, sizeof(raw), &desc)) {
        return 0;
    }
    int is_nv16  = (desc.format == 1u && desc.layout == 0u);
    int is_nv12  = (desc.format == 2u && desc.layout == 0u);
    int is_hif10 = (desc.format == 2u && desc.layout == 1u);
    if (!is_nv16 && !is_nv12 && !is_hif10) {
        return 0;
    }
    if (desc.width < 64u || desc.width > 4096u || (desc.width & 3u) != 0u ||
        desc.height < 64u || desc.height > 3072u || (desc.height & 1u) != 0u ||
        (uint32_t)desc.origin_x + desc.width > desc.storage_width ||
        (uint32_t)desc.origin_y + desc.height > desc.storage_height) {
        return 0;
    }
    uint32_t min_st = is_hif10 ? z8_photo_hif10_min_stride(desc.storage_width)
                               : (uint32_t)desc.storage_width;
    if (desc.y_stride < min_st || desc.uv_stride < min_st) {
        return 0;
    }
    if (is_hif10 && ((desc.y_stride & 63u) != 0u || (desc.uv_stride & 63u) != 0u ||
                     (desc.origin_x % 3u) != 0u || (desc.origin_y & 1u) != 0u ||
                     (desc.storage_height & 1u) != 0u)) {
        return 0;
    }
    if (is_nv12 && ((desc.origin_y & 1u) != 0u || (desc.storage_height & 1u) != 0u)) {
        return 0;
    }
    if (!desc.y_address || !desc.uv_address ||
        (desc.y_address & 63u) != 0u || (desc.uv_address & 63u) != 0u) {
        return 0;
    }
    uint32_t uv_rows = (is_nv12 || is_hif10) ? (uint32_t)(desc.storage_height >> 1)
                                             : (uint32_t)desc.storage_height;
    uint64_t y_bytes  = (uint64_t)desc.y_stride * desc.storage_height;
    uint64_t uv_bytes = (uint64_t)desc.uv_stride * uv_rows;
    if (!y_bytes || !uv_bytes || y_bytes + uv_bytes > UINT64_C(0x1000000) ||
        (desc.y_address < desc.uv_address + uv_bytes &&
         desc.uv_address < desc.y_address + y_bytes)) {
        return 0;
    }

    hda_lock(eng);
    if (eng->review_fast.state != Z8_HDA_REV_IDLE ||
        hda_standby_active(eng) || hda_playback_active_live(eng)) {
        hda_unlock(eng);
        return 0;
    }
    eng->review_fast.result     = 0u;
    eng->review_fast.want_hdf   = want_hdf ? 1u : 0u;
    eng->review_fast.want_grain = want_grain ? 1u : 0u;
    eng->review_fast.shot_id    = outer ^ (desc.y_address >> 6);
    eng->review_fast.cfg        = *cfg;
    eng->review_fast.desc       = desc;
    __atomic_store_n(&eng->review_fast.state, Z8_HDA_REV_PENDING, __ATOMIC_RELEASE);
    eng->telem_shadow.review_prio_hits += 1u;
    hda_publish_telem_locked(eng);
    hda_unlock(eng);

    uint64_t t0 = hda_now_us(eng);
    for (unsigned w = 0u; w < 3000u; ++w) {
        uint32_t st = __atomic_load_n(&eng->review_fast.state, __ATOMIC_ACQUIRE);
        if (st == Z8_HDA_REV_DONE) {
            hda_lock(eng);
            int ok = (int)eng->review_fast.result;
            __atomic_store_n(&eng->review_fast.state, Z8_HDA_REV_IDLE, __ATOMIC_RELEASE);
            hda_unlock(eng);
            return ok;
        }
        if (st == Z8_HDA_REV_IDLE) {
            return 0;
        }
        uint64_t now = hda_now_us(eng);
        int pend_expired = (w >= 400u) ||
                           (t0 && now >= t0 && (now - t0) >= UINT64_C(400000));
        if (st == Z8_HDA_REV_PENDING &&
            (pend_expired || hda_standby_active(eng) || hda_playback_active_live(eng))) {
            hda_lock(eng);
            uint32_t st2 = eng->review_fast.state;
            if (st2 == Z8_HDA_REV_PENDING) {
                __atomic_store_n(&eng->review_fast.state, Z8_HDA_REV_IDLE, __ATOMIC_RELEASE);
                hda_unlock(eng);
                return 0;
            }
            if (st2 == Z8_HDA_REV_DONE) {
                int ok = (int)eng->review_fast.result;
                __atomic_store_n(&eng->review_fast.state, Z8_HDA_REV_IDLE, __ATOMIC_RELEASE);
                hda_unlock(eng);
                return ok;
            }
            /* CPU2 already claimed RUNNING: wait for XM6 completion (~15 ms) so
             * FUN_40eade18 never returns while hardware DMA touches *(ctx+0x6560)! */
            hda_unlock(eng);
        }
        hda_sleep_ms(eng, 1u);
    }
    return 0;
}

HDA_REV_SEC int z8_hdf_async_review_fast_step(Z8HdfAsyncEngine *eng)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC ||
        __atomic_load_n(&eng->review_fast.state, __ATOMIC_ACQUIRE) != Z8_HDA_REV_PENDING) {
        return 0;
    }
    Z8HdfReviewFastReq req;
    hda_lock(eng);
    if (eng->review_fast.state != Z8_HDA_REV_PENDING) {
        hda_unlock(eng);
        return 0;
    }
    if (hda_standby_active(eng) || !eng->ops.grade_review_fast) {
        eng->review_fast.result = 0u;
        __atomic_store_n(&eng->review_fast.state, Z8_HDA_REV_DONE, __ATOMIC_RELEASE);
        hda_unlock(eng);
        return 1;
    }
    req = eng->review_fast;
    __atomic_store_n(&eng->review_fast.state, Z8_HDA_REV_RUNNING, __ATOMIC_RELEASE);
    hda_unlock(eng);

    int ok = eng->ops.grade_review_fast(eng->ops.ctx, &req);

    hda_lock(eng);
    eng->review_fast.result = ok ? 1u : 0u;
    if (ok) {
        eng->telem_shadow.review_swaps_ok += 1u;
        hda_publish_telem_locked(eng);
    }
    __atomic_store_n(&eng->review_fast.state, Z8_HDA_REV_DONE, __ATOMIC_RELEASE);
    hda_unlock(eng);
    return 1;
}

HDA_REVIEW_SEC int z8_hdf_async_path_pending(Z8HdfAsyncEngine *eng, const char *path)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || hda_standby_active(eng) ||
        __atomic_load_n(&eng->recovery_required, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    int pending = 0;
    hda_lock(eng);
    for (unsigned i = 0u; i < Z8_HDF_QUEUE_CAP; ++i) {
        const Z8HdfAsyncJob *j = &eng->queue[i];
        if (j->state == Z8_HDA_JOB_EMPTY || j->state == Z8_HDA_JOB_DONE ||
            j->state == Z8_HDA_JOB_REVIEW_PINNED || j->abandoned) {
            continue;
        }
        if (!path || !j->dcf_bound || hda_same_rel_path(j->dcf_path, path)) {
            pending = 1;
            break;
        }
    }
    if (!pending) {
        for (unsigned i = 0u; i < Z8_HDF_DEFER_CAP; ++i) {
            const Z8HdfDeferredJob *d = &eng->defer[i];
            if (d->state == Z8_HDA_DEFER_EMPTY) {
                continue;
            }
            if (!path || !d->dcf_bound || hda_same_rel_path(d->dcf_path, path)) {
                pending = 1;
                break;
            }
        }
    }
    hda_unlock(eng);
    return pending;
}

/* ---- Zero-Drop Overflow Burst Flag Queue Runner (z8_jdec 0x40c9bb44 -> XM6 -> Commit) ---- */

static HDA_DEFER_SEC int hda_run_deferred_job(Z8HdfAsyncEngine *eng,
                                               const Z8HdfDeferredJob *d_snap,
                                               const struct z8_nfsp_allocation *slot_blk,
                                               const struct z8_nfsp_allocation *wblk)
{
    const Z8HdfFileOps *f = &eng->ops.file_ops;
    if (!d_snap || !slot_blk || !slot_blk->cpu || !wblk || !wblk->cpu) {
        return Z8_HDA_ERR_POOL_OOM;
    }
    if (hda_standby_active(eng) || hda_playback_active_live(eng)) {
        return Z8_HDA_ERR_SUSPENDED;
    }
    if (!eng->ops.hw_jpeg_decode || !f->open_read || !f->file_size ||
        !f->read || !f->seek || !f->close) {
        return Z8_HDA_ERR_HW_JDEC;
    }

    Z8HdfAsyncJob *j = &eng->defer_work_job;
    memset(j, 0, sizeof(*j));
    j->state = Z8_HDA_JOB_COMMITTING;
    j->shot_seq = d_snap->shot_seq;
    j->outer = d_snap->outer;
    j->enqueue_us = d_snap->enqueue_us;
    j->card_epoch = d_snap->card_epoch;
    j->ticket_floor = d_snap->ticket_floor;
    j->want_lut = d_snap->want_lut;
    j->want_hdf = d_snap->want_hdf;
    j->want_grain = d_snap->want_grain;
    j->need_uv = (uint32_t)((d_snap->want_lut || d_snap->want_hdf) ? 1u : 0u);
    j->cfg = d_snap->cfg;
    j->preview_meta = d_snap->preview_meta;
    j->small_meta = d_snap->small_meta;
    j->main_jpeg_cap = d_snap->main_jpeg_cap;
    j->thumb_jpeg_cap = d_snap->thumb_jpeg_cap;
    j->preview_jpeg_cap = d_snap->preview_jpeg_cap;
    j->small_jpeg_cap = d_snap->small_jpeg_cap;
    j->stock_bytes = d_snap->stock_bytes;
    j->stock_digest = d_snap->stock_digest;
    j->dcf_bound = 1u;
    j->dcf_ticket_gen = d_snap->dcf_ticket_gen;
    j->dcf_orig_size = d_snap->dcf_orig_size;
    memcpy(j->dcf_path, d_snap->dcf_path, Z8_HDF_PATH_MAX);

    if (!hda_can_swap(eng, j)) {
        return Z8_HDA_ERR_SUSPENDED;
    }

    int full_slab = (eng->work_slab_bytes >= Z8_HDF_WORK_SLAB_BYTES);
    uint8_t *jpeg_cpu = wblk->cpu;
    uint64_t jpeg_dma = wblk->dma;
    uint32_t jpeg_cap = full_slab ? Z8_HDF_WORK_JPEG_CAP : (eng->work_slab_bytes / 2u);
    uint8_t *io_cpu   = full_slab ? (wblk->cpu + Z8_HDF_WORK_IO_OFF) : (wblk->cpu + jpeg_cap);
    uint32_t io_cap   = full_slab ? Z8_HDF_WORK_IO_BYTES : ((eng->work_slab_bytes - jpeg_cap) / 2u);

    /* 1. Verify exact coding stream BEFORE decoding via z8_jdec! */
    int in_fd = -1;
    uint64_t orig_size = 0u;
    if (f->open_read(eng->ops.ctx, j->dcf_path, &in_fd) != 0 || in_fd < 0) {
        return Z8_HDA_ERR_FILE_IO;
    }
    if (f->file_size(eng->ops.ctx, in_fd, &orig_size) != 0 || orig_size < 64u ||
        !hda_match_stock(eng, j, in_fd, io_cpu, io_cap, orig_size)) {
        (void)f->close(eng->ops.ctx, in_fd);
        return hda_can_swap(eng, j) ? Z8_HDA_ERR_IDENTITY_RETRY : Z8_HDA_ERR_SUSPENDED;
    }

    /* 2. Read stock Main JPEG [0 .. skip + stock_bytes) into jpeg_cpu + 512B zero tail */
    size_t head = (orig_size < (uint64_t)io_cap) ? (size_t)orig_size : (size_t)io_cap;
    size_t got = 0u;
    if (f->read(eng->ops.ctx, in_fd, io_cpu, head, &got) != 0 || got != head) {
        (void)f->close(eng->ops.ctx, in_fd);
        return Z8_HDA_ERR_FILE_IO;
    }
    uint32_t skip = hda_code_start(io_cpu, (uint32_t)head);
    uint64_t main_len = (uint64_t)skip + (uint64_t)j->stock_bytes;
    uint64_t pos = 0u;
    if (skip < 2u || main_len > orig_size || main_len + 512u > (uint64_t)jpeg_cap ||
        f->seek(eng->ops.ctx, in_fd, 0u, &pos) != 0 || pos != 0u) {
        (void)f->close(eng->ops.ctx, in_fd);
        return Z8_HDA_ERR_SPLICE;
    }
    uint64_t off = 0u;
    while (off < main_len) {
        if (!hda_can_swap(eng, j)) {
            (void)f->close(eng->ops.ctx, in_fd);
            return Z8_HDA_ERR_SUSPENDED;
        }
        size_t chunk = (main_len - off > 262144u) ? 262144u : (size_t)(main_len - off);
        got = 0u;
        if (f->read(eng->ops.ctx, in_fd, jpeg_cpu + off, chunk, &got) != 0 || got != chunk) {
            (void)f->close(eng->ops.ctx, in_fd);
            return Z8_HDA_ERR_FILE_IO;
        }
        off += got;
    }
    (void)f->close(eng->ops.ctx, in_fd);
    memset(jpeg_cpu + main_len, 0, 512u);

    uint32_t dec_w = 0u, dec_h = 0u, sof_fmt = 0u;
    if (!z8_hdf_parse_sof0(jpeg_cpu, (size_t)main_len, &dec_w, &dec_h, &sof_fmt)) {
        return Z8_HDA_ERR_HW_JDEC;
    }

    /* 3. Lay out decoded NV16 inside the claimed Class 0x24 slot & run native 0x40c9bb44 */
    uint32_t stride = (dec_w + 63u) & ~63u;
    if (!stride || stride > Z8_FILMSIM_MAX_WIDTH) {
        return Z8_HDA_ERR_HW_JDEC;
    }
    uint32_t y_bytes = stride * dec_h;
    uint32_t uv_off  = hda_align512(y_bytes);
    uint32_t uv_bytes = stride * dec_h;
    uint64_t uv_pad = hda_win_straddle_pad(slot_blk->dma + uv_off, uv_bytes);
    if (uv_pad > 0u && uv_pad <= slot_blk->actual - uv_off &&
        uv_bytes + 65536u <= slot_blk->actual - (uv_off + (uint32_t)uv_pad)) {
        uv_off += (uint32_t)uv_pad;
    }
    if (!y_bytes || !uv_bytes || uv_off > slot_blk->actual || uv_bytes > slot_blk->actual - uv_off) {
        return Z8_HDA_ERR_POOL_OOM;
    }

    Z8HdfSlotPlane *mp = &j->main_plane;
    memset(mp, 0, sizeof(*mp));
    mp->present = 1u;
    mp->y_cpu = slot_blk->cpu;
    mp->y_dma = slot_blk->dma;
    mp->uv_cpu = slot_blk->cpu + uv_off;
    mp->uv_dma = slot_blk->dma + uv_off;
    mp->y_bytes = y_bytes;
    mp->uv_bytes = uv_bytes;
    mp->roi_x = 0u;
    mp->roi_y = 0u;
    mp->roi_w = dec_w;
    mp->roi_h = dec_h;
    mp->source.format = 1u;
    mp->source.layout = 0u;
    mp->source.y_stride = (uint16_t)stride;
    mp->source.uv_stride = (uint16_t)stride;
    mp->source.storage_width = (uint16_t)dec_w;
    mp->source.storage_height = (uint16_t)dec_h;
    mp->source.width = (uint16_t)dec_w;
    mp->source.height = (uint16_t)dec_h;
    mp->source.y_address = mp->y_dma;
    mp->source.uv_address = mp->uv_dma;

    uint32_t fmt_nv16 = 1u, lay0 = 0u;
    uint16_t s16 = (uint16_t)stride, w16 = (uint16_t)dec_w, h16 = (uint16_t)dec_h, z16 = 0u;
    memcpy(mp->descriptor + 0u,  &fmt_nv16, 4u);
    memcpy(mp->descriptor + 4u,  &lay0, 4u);
    memcpy(mp->descriptor + 8u,  &s16, 2u);
    memcpy(mp->descriptor + 10u, &s16, 2u);
    memcpy(mp->descriptor + 12u, &w16, 2u);
    memcpy(mp->descriptor + 14u, &h16, 2u);
    memcpy(mp->descriptor + 16u, &w16, 2u);
    memcpy(mp->descriptor + 18u, &h16, 2u);
    memcpy(mp->descriptor + 20u, &z16, 2u);
    memcpy(mp->descriptor + 22u, &z16, 2u);
    hda_put64_le(mp->descriptor + 24u, mp->y_dma);
    hda_put64_le(mp->descriptor + 32u, mp->uv_dma);

    _Alignas(16) uint8_t dec_desc[Z8_PHOTO_DESCRIPTOR_BYTES];
    memcpy(dec_desc, mp->descriptor, sizeof(dec_desc));
    memcpy(dec_desc + 0u, &sof_fmt, 4u);

    /* Flush JPEG bitstream & purge any old dirty CPU cache lines in reused slot before HW DMA */
    if (!hda_can_swap(eng, j)) {
        return Z8_HDA_ERR_SUSPENDED;
    }
    if (eng->ops.clean_dcache) {
        (void)eng->ops.clean_dcache(eng->ops.ctx, jpeg_cpu, (uint32_t)main_len + 512u);
        (void)eng->ops.clean_dcache(eng->ops.ctx, mp->y_cpu, mp->y_bytes);
        (void)eng->ops.clean_dcache(eng->ops.ctx, mp->uv_cpu, mp->uv_bytes);
    }

    uint32_t out_w = 0u, out_h = 0u;
    if (!eng->ops.hw_jpeg_decode(eng->ops.ctx, j->main_jpeg_cap.engine_id,
                                 jpeg_dma, (uint32_t)main_len, dec_desc, &out_w, &out_h)) {
        return Z8_HDA_ERR_HW_JDEC;
    }
    if ((out_w && out_w != dec_w) || (out_h && out_h != dec_h)) {
        return Z8_HDA_ERR_HW_JDEC;
    }

    /* Invalidate any speculatively prefetched clean CPU lines after HW decode DMA */
    if (eng->ops.clean_dcache) {
        (void)eng->ops.clean_dcache(eng->ops.ctx, mp->y_cpu, mp->y_bytes);
        (void)eng->ops.clean_dcache(eng->ops.ctx, mp->uv_cpu, mp->uv_bytes);
    }
    if (sof_fmt == 2u) {
        /* Upsample decoded 4:2:0 NV12 UV rows in-place bottom-up into 4:2:2 NV16 for XM6 */
        for (uint32_t r = dec_h; r > 0u; ) {
            --r;
            memcpy(mp->uv_cpu + (size_t)r * stride,
                   mp->uv_cpu + (size_t)(r >> 1) * stride, stride);
        }
        if (eng->ops.clean_dcache) {
            (void)eng->ops.clean_dcache(eng->ops.ctx, mp->uv_cpu, mp->uv_bytes);
        }
    }

    if (!hda_can_swap(eng, j)) {
        return Z8_HDA_ERR_SUSPENDED;
    }

    /* 4. Grade decoded NV16 via XM6 Core 0 / ARM NEON */
    z8_filmsim_assets assets;
    memset(&assets, 0, sizeof(assets));
    int assets_held = 0;
    if (eng->ops.acquire_assets) {
        assets_held = eng->ops.acquire_assets(eng->ops.ctx, &assets);
    }
    uint8_t *ws_cpu   = full_slab ? (wblk->cpu + Z8_HDF_WORK_WS_OFF) : wblk->cpu;
    uint32_t ws_sz    = full_slab ? Z8_HDF_WORK_WS_BYTES : eng->work_slab_bytes;
    uint32_t *lut_cpu = full_slab ? (uint32_t *)(void *)(wblk->cpu + Z8_HDF_WORK_LUT_OFF) : 0;
    uint32_t lut_sz   = lut_cpu ? Z8_HDF_WORK_LUT_BYTES : 0u;

    int grc;
    if (eng->ops.grade_job) {
        grc = eng->ops.grade_job(eng->ops.ctx, j, ws_cpu, ws_sz, lut_cpu, lut_sz, &assets,
                                 hda_grade_yield_cb, eng);
    } else {
        grc = hda_builtin_grade_job(eng, j, ws_cpu, ws_sz, lut_cpu, lut_sz, &assets);
    }
    if (assets_held && eng->ops.release_assets) {
        eng->ops.release_assets(eng->ops.ctx);
    }
    if (grc == -2) {
        return -2; /* Hung XM6 DMA -> caller quarantines slot permanently! */
    }
    if (grc != 0) {
        return hda_standby_active(eng) ? Z8_HDA_ERR_SUSPENDED : Z8_HDA_ERR_GRADE_FAIL;
    }

    /* 5. Downsample graded main_plane -> IFD1 160x120 thumb_plane at tail of slot_blk */
    if (!hda_can_swap(eng, j)) {
        return Z8_HDA_ERR_SUSPENDED;
    }
    if (d_snap->thumb_meta.present && d_snap->thumb_jpeg_cap.valid) {
        if (j->used_xm6 && eng->ops.clean_dcache) {
            (void)eng->ops.clean_dcache(eng->ops.ctx, mp->y_cpu, mp->y_bytes);
            (void)eng->ops.clean_dcache(eng->ops.ctx, mp->uv_cpu, mp->uv_bytes);
        }
        uint32_t tcur = hda_align512(uv_off + uv_bytes);
        uint32_t t_bytes = 0u;
        if (tcur < slot_blk->actual &&
            hda_downsample_nv16(mp, &d_snap->thumb_meta,
                                slot_blk->cpu + tcur, slot_blk->dma + tcur,
                                slot_blk->actual - tcur,
                                j->thumb_plane.descriptor, &t_bytes)) {
            j->thumb_plane.present = 1u;
            if (eng->ops.clean_dcache) {
                (void)eng->ops.clean_dcache(eng->ops.ctx, slot_blk->cpu + tcur, t_bytes);
            }
        }
    }

    /* 6. Re-encode graded MPF[2]/MPF[1]/Main/Thumb & commit atomically to DCF .JPG */
    return hda_encode_and_commit_job(eng, j, wblk);
}

/* ---- Background CPU2 4-Tier Priority Worker Step ---- */

int z8_hdf_async_worker_step(Z8HdfAsyncEngine *eng)
{
    if (!eng || eng->magic != Z8_HDA_MAGIC || hda_standby_active(eng)) {
        return 0;
    }

    uint64_t now = hda_now_us(eng);
    uint32_t rev_grade_jidx = HDA_INVALID_IDX;
    uint32_t grade_jidx     = HDA_INVALID_IDX;
    uint32_t commit_jidx    = HDA_INVALID_IDX;
    uint32_t commit_slot    = HDA_INVALID_IDX;
    uint32_t grade_slot     = HDA_INVALID_IDX;
    uint32_t defer_idx      = HDA_INVALID_IDX;
    Z8HdfDeferredJob d_snap;
    memset(&d_snap, 0, sizeof(d_snap));

    /* 1. Scan bounded RAM FIFO (Tiers 0..2) and Overflow Flag Queue (Tier 3) under lock */
    hda_lock(eng);
    while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
        eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
        eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
        eng->q_count -= 1u;
    }

    uint32_t rec_req = __atomic_load_n(&eng->recovery_required, __ATOMIC_ACQUIRE);
    uint32_t cur_epoch = eng->ops.current_card_epoch
                             ? eng->ops.current_card_epoch(eng->ops.ctx) : 0u;
    int have_epoch_fn = (eng->ops.current_card_epoch != 0);
    int pb_live = hda_playback_active_live(eng);

    for (uint32_t off = 0u; off < eng->q_count; ++off) {
        uint32_t idx = (eng->q_head + off) % Z8_HDF_QUEUE_CAP;
        Z8HdfAsyncJob *j = &eng->queue[idx];

        /* Expire orphaned WAIT_META / GRADED_WAIT_META if cleanup never arrived */
        if ((j->state == Z8_HDA_JOB_WAIT_META || j->state == Z8_HDA_JOB_GRADED_WAIT_META) &&
            !j->main_jpeg_cap.valid &&
            j->enqueue_us && now >= j->enqueue_us &&
            now - j->enqueue_us >= HDA_META_TIMEOUT_US) {
            if (j->review_pin == 0u) {
                hda_return_slot_locked(eng, j->pool_slot, 0);
                j->state = Z8_HDA_JOB_DONE;
            } else {
                j->abandoned = 1u;
            }
            eng->telem_shadow.bypass_dormant += 1u;
            eng->telem_shadow.last_error = Z8_HDA_ERR_NO_JPEG;
            continue;
        }

        if ((j->state == Z8_HDA_JOB_QUEUED || j->state == Z8_HDA_JOB_GRADED_WAIT_DCF) &&
            (!j->stock_bytes || rec_req || !have_epoch_fn || cur_epoch != j->card_epoch)) {
            if (j->review_pin == 0u) {
                hda_return_slot_locked(eng, j->pool_slot, 0);
                j->state = Z8_HDA_JOB_DONE;
            } else {
                j->abandoned = 1u;
            }
            eng->telem_shadow.commit_errors++;
            eng->telem_shadow.last_error = rec_req ? Z8_HDA_ERR_RECOVERY : Z8_HDA_ERR_IDENTITY;
            continue;
        }

        /* Tier 0: Auto Image Review Priority preempts commits & normal FIFO grading!
         * Can grade even from WAIT_META so Auto Review displays HDF+Grain in ~150-250 ms. */
        if (j->review_priority && !j->graded_done && !j->abandoned &&
            (j->state == Z8_HDA_JOB_WAIT_META || j->state == Z8_HDA_JOB_QUEUED) &&
            rev_grade_jidx == HDA_INVALID_IDX) {
            rev_grade_jidx = idx;
        }

        /* Tier 1: Commit oldest graded job with an available DCF .JPG candidate (non-mutating
         * peek here; consumed ONLY on the single winning commit job so queued shots NEVER
         * pre-consume each other's candidates across burst drops!). */
        if (j->state == Z8_HDA_JOB_GRADED_WAIT_DCF && commit_jidx == HDA_INVALID_IDX) {
            int has_cand = j->dcf_bound ||
                           (hda_peek_dcf_locked(eng, j->card_epoch, j->ticket_floor,
                                                j->dcf_try_after_gen) >= 0);
            if (!has_cand && j->enqueue_us && now >= j->enqueue_us &&
                now - j->enqueue_us >= HDA_DCF_TIMEOUT_US) {
                if (j->review_pin == 0u) {
                    hda_return_slot_locked(eng, j->pool_slot, 0);
                    j->state = Z8_HDA_JOB_DONE;
                } else {
                    j->abandoned = 1u;
                }
                eng->telem_shadow.dcf_timeouts += 1u;
                eng->telem_shadow.last_error = Z8_HDA_ERR_DCF_TIMEOUT;
                continue;
            }
            if (has_cand) {
                if (pb_live) {
                    if (!j->playback_deferred_counted) {
                        j->playback_deferred_counted = 1u;
                        eng->telem_shadow.playback_defer_commits += 1u;
                    }
                } else {
                    commit_jidx = idx;
                    commit_slot = j->pool_slot;
                }
            }
        }

        /* Tier 2: Grade oldest QUEUED job in strict FIFO capture order */
        if (!j->graded_done && j->state == Z8_HDA_JOB_QUEUED && grade_jidx == HDA_INVALID_IDX) {
            grade_jidx = idx;
            grade_slot = j->pool_slot;
        }
    }

    /* Check Flag Queue timeouts/invalidation without pre-consuming dcf_ring entries */
    for (uint32_t i = 0u; i < Z8_HDF_DEFER_CAP; ++i) {
        Z8HdfDeferredJob *d = &eng->defer[i];
        if (d->state == Z8_HDA_DEFER_EMPTY || d->state == Z8_HDA_DEFER_RUNNING) {
            continue;
        }
        if (d->state == Z8_HDA_DEFER_WAIT_META &&
            d->enqueue_us && now >= d->enqueue_us &&
            now - d->enqueue_us >= HDA_META_TIMEOUT_US) {
            d->state = Z8_HDA_DEFER_EMPTY;
            if (eng->defer_count > 0u) eng->defer_count -= 1u;
            eng->telem_shadow.bypass_dormant += 1u;
            eng->telem_shadow.last_error = Z8_HDA_ERR_NO_JPEG;
            continue;
        }
        if (d->state == Z8_HDA_DEFER_READY) {
            if (!d->stock_bytes || rec_req || !have_epoch_fn || cur_epoch != d->card_epoch) {
                d->state = Z8_HDA_DEFER_EMPTY;
                if (eng->defer_count > 0u) eng->defer_count -= 1u;
                eng->telem_shadow.commit_errors++;
                eng->telem_shadow.last_error = rec_req ? Z8_HDA_ERR_RECOVERY : Z8_HDA_ERR_IDENTITY;
                continue;
            }
            int has_dc = d->dcf_bound ||
                         (hda_peek_dcf_locked(eng, d->card_epoch, d->ticket_floor,
                                              d->dcf_try_after_gen) >= 0);
            if (!has_dc && d->enqueue_us && now >= d->enqueue_us &&
                now - d->enqueue_us >= HDA_DEFER_TIMEOUT_US) {
                d->state = Z8_HDA_DEFER_EMPTY;
                if (eng->defer_count > 0u) eng->defer_count -= 1u;
                eng->telem_shadow.dcf_timeouts += 1u;
                eng->telem_shadow.last_error = Z8_HDA_ERR_DCF_TIMEOUT;
                continue;
            }
        }
    }

    /* Claim exactly one unit of work according to Tier 0 > Tier 1 > Tier 2 > Tier 3 */
    if (rev_grade_jidx != HDA_INVALID_IDX) {
        commit_jidx = HDA_INVALID_IDX;
        grade_jidx  = rev_grade_jidx;
        grade_slot  = eng->queue[grade_jidx].pool_slot;
        eng->queue[grade_jidx].state = Z8_HDA_JOB_GRADING;
        eng->slots[grade_slot].state = Z8_HDA_SLOT_XM6_RUNNING;
        eng->telem_shadow.xm6_in_flight = 1u;
    } else if (commit_jidx != HDA_INVALID_IDX &&
               hda_try_bind_dcf_locked(eng, &eng->queue[commit_jidx])) {
        grade_jidx = HDA_INVALID_IDX;
        eng->queue[commit_jidx].state = Z8_HDA_JOB_COMMITTING;
        eng->slots[commit_slot].state = Z8_HDA_SLOT_COMMITTING;
        eng->telem_shadow.commit_in_flight = 1u;
    } else if (grade_jidx != HDA_INVALID_IDX) {
        commit_jidx = HDA_INVALID_IDX;
        eng->queue[grade_jidx].state = Z8_HDA_JOB_GRADING;
        eng->slots[grade_slot].state = Z8_HDA_SLOT_XM6_RUNNING;
        eng->telem_shadow.xm6_in_flight = 1u;
    } else if (!pb_live && eng->defer_count > 0u) {
        commit_jidx = HDA_INVALID_IDX;
        /* Tier 3: Pick review_priority Flag job first, else oldest FIFO Flag job with candidate */
        for (uint32_t i = 0u; i < Z8_HDF_DEFER_CAP; ++i) {
            const Z8HdfDeferredJob *d = &eng->defer[i];
            if (d->state != Z8_HDA_DEFER_READY) {
                continue;
            }
            if (!d->dcf_bound &&
                hda_peek_dcf_locked(eng, d->card_epoch, d->ticket_floor,
                                    d->dcf_try_after_gen) < 0) {
                continue;
            }
            if (defer_idx == HDA_INVALID_IDX) {
                defer_idx = i;
            } else {
                const Z8HdfDeferredJob *best = &eng->defer[defer_idx];
                if ((d->review_priority && !best->review_priority) ||
                    ((d->review_priority == best->review_priority) &&
                     (int32_t)(d->shot_seq - best->shot_seq) < 0)) {
                    defer_idx = i;
                }
            }
        }
        if (defer_idx != HDA_INVALID_IDX &&
            hda_try_bind_dcf_defer_locked(eng, &eng->defer[defer_idx])) {
            d_snap = eng->defer[defer_idx];
            eng->defer[defer_idx].state = Z8_HDA_DEFER_RUNNING;
            eng->telem_shadow.commit_in_flight = 1u;
        } else {
            defer_idx = HDA_INVALID_IDX;
        }
    } else {
        commit_jidx = HDA_INVALID_IDX;
    }

    while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
        eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
        eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
        eng->q_count -= 1u;
    }
    hda_publish_telem_locked(eng);
    hda_unlock(eng);

    /* 2. Execute atomic HW JPEG + EXIF/MPF DCF .JPG commit (strictly outside eng->lock!) */
    if (commit_jidx != HDA_INVALID_IDX) {
        uint64_t tc0 = hda_now_us(eng);
        int err = Z8_HDA_ERR_POOL_OOM;
        struct z8_nfsp_allocation wblk;
        memset(&wblk, 0, sizeof(wblk));
#if !defined(FILMSIM_HOST_TEST)
        extern int z8_hil_storage_active(void);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (z8_hil_storage_active()) {
            err = Z8_HDA_ERR_SUSPENDED;
        } else
#endif
        if (hda_ensure_work_slab(eng, &wblk) > 0) {
            err = hda_encode_and_commit_job(eng, &eng->queue[commit_jidx], &wblk);
        }
        uint64_t dt_c = hda_now_us(eng) - tc0;

        hda_lock(eng);
        eng->telem_shadow.commit_in_flight = 0u;
        eng->telem_shadow.last_commit_us = dt_c;
        Z8HdfAsyncJob *j = &eng->queue[commit_jidx];
        if (err == Z8_HDA_ERR_SUSPENDED && !hda_standby_active(eng)) {
            hda_release_mismatched_dcf_locked(eng, j->dcf_idx, j->dcf_ticket_gen,
                                              &j->dcf_bound, &j->dcf_try_after_gen, 0);
            j->state = Z8_HDA_JOB_GRADED_WAIT_DCF;
            eng->slots[commit_slot].state = Z8_HDA_SLOT_GRADED;
            hda_publish_telem_locked(eng);
            hda_unlock(eng);
            return 1;
        }
        if (err == Z8_HDA_ERR_IDENTITY_RETRY && !hda_standby_active(eng)) {
            hda_release_mismatched_dcf_locked(eng, j->dcf_idx, j->dcf_ticket_gen,
                                              &j->dcf_bound, &j->dcf_try_after_gen, 1);
            j->state = Z8_HDA_JOB_GRADED_WAIT_DCF;
            eng->slots[commit_slot].state = Z8_HDA_SLOT_GRADED;
            hda_publish_telem_locked(eng);
            hda_unlock(eng);
            return 1;
        }
        if (err == Z8_HDA_ERR_NONE) {
            eng->telem_shadow.hw_jpeg_encoded += 1u;
            eng->telem_shadow.committed_total += 1u;
            eng->telem_shadow.last_committed_seq = j->shot_seq;
        } else if (err == Z8_HDA_ERR_SUSPENDED && hda_standby_active(eng) &&
                   !__atomic_load_n(&eng->stopped, __ATOMIC_ACQUIRE) &&
                   eng->ops.hw_jpeg_decode && eng->defer_count < Z8_HDF_DEFER_CAP) {
            hda_release_mismatched_dcf_locked(eng, j->dcf_idx, j->dcf_ticket_gen,
                                              &j->dcf_bound, &j->dcf_try_after_gen, 0);
            hda_demote_job_to_defer_locked(eng, j);
        } else {
            if (err == Z8_HDA_ERR_HW_JPEG) {
                eng->telem_shadow.hw_jpeg_errors += 1u;
            }
            eng->telem_shadow.commit_errors += 1u;
            eng->telem_shadow.last_error = (uint32_t)err;
        }
        if (j->review_pin == 0u) {
            hda_return_slot_locked(eng, commit_slot, 0);
            j->state = Z8_HDA_JOB_DONE;
        } else {
            j->state = Z8_HDA_JOB_REVIEW_PINNED;
            eng->slots[commit_slot].state = Z8_HDA_SLOT_GRADED;
        }
        while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
            eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
            eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
            eng->q_count -= 1u;
        }
        hda_publish_telem_locked(eng);
        hda_unlock(eng);
        return 1;
    }

    /* 3. Execute XM6 Core 0 / ARM NEON grading on exclusively-owned slot (outside eng->lock!) */
    if (grade_jidx != HDA_INVALID_IDX) {
        uint64_t tg0 = hda_now_us(eng);
        struct z8_nfsp_allocation wblk;
        memset(&wblk, 0, sizeof(wblk));
        int have_work = hda_ensure_work_slab(eng, &wblk);
        z8_filmsim_assets assets;
        memset(&assets, 0, sizeof(assets));
        int assets_held = 0;
        if (have_work > 0 && eng->ops.acquire_assets) {
            assets_held = eng->ops.acquire_assets(eng->ops.ctx, &assets);
        }

        int grc = -1;
        if (have_work > 0) {
            uint8_t *ws_cpu = (eng->work_slab_bytes >= Z8_HDF_WORK_SLAB_BYTES)
                                  ? (wblk.cpu + Z8_HDF_WORK_WS_OFF)
                                  : wblk.cpu;
            uint32_t ws_sz = (eng->work_slab_bytes >= Z8_HDF_WORK_SLAB_BYTES)
                                 ? Z8_HDF_WORK_WS_BYTES
                                 : eng->work_slab_bytes;
            uint32_t *lut_cpu = (eng->work_slab_bytes >= Z8_HDF_WORK_SLAB_BYTES)
                                    ? (uint32_t *)(void *)(wblk.cpu + Z8_HDF_WORK_LUT_OFF)
                                    : 0;
            uint32_t lut_sz = lut_cpu ? Z8_HDF_WORK_LUT_BYTES : 0u;

            if (eng->ops.grade_job) {
                grc = eng->ops.grade_job(eng->ops.ctx, &eng->queue[grade_jidx],
                                         ws_cpu, ws_sz, lut_cpu, lut_sz, &assets,
                                         hda_grade_yield_cb, eng);
            } else {
                grc = hda_builtin_grade_job(eng, &eng->queue[grade_jidx],
                                            ws_cpu, ws_sz, lut_cpu, lut_sz, &assets);
            }
        }

        if (assets_held && eng->ops.release_assets) {
            eng->ops.release_assets(eng->ops.ctx);
        }
        uint64_t dt_g = hda_now_us(eng) - tg0;

        hda_lock(eng);
        eng->telem_shadow.xm6_in_flight = 0u;
        eng->telem_shadow.last_grade_us = dt_g;
        Z8HdfAsyncJob *j = &eng->queue[grade_jidx];
        if (have_work < 0 && !hda_standby_active(eng)) {
            j->state = j->main_jpeg_cap.valid ? Z8_HDA_JOB_QUEUED : Z8_HDA_JOB_WAIT_META;
            eng->slots[grade_slot].state = Z8_HDA_SLOT_QUEUED;
            hda_publish_telem_locked(eng);
            hda_unlock(eng);
            return 0; /* retry next tick, never spin or wait inside a hook */
        }
        if (grc == -2) {
            /* Hung XM6 DMA: quarantine slot permanently, NEVER force-free! */
            hda_return_slot_locked(eng, grade_slot, 1);
            j->state = Z8_HDA_JOB_DONE;
        } else if (grc == 0 && !hda_standby_active(eng)) {
            j->graded_done = 1u;
            eng->telem_shadow.completed_total += 1u;
            if (j->used_xm6) {
                eng->telem_shadow.xm6_completed += 1u;
            }
            if (j->abandoned || (j->cleanup_seen && !j->main_jpeg_cap.valid)) {
                if (j->review_pin == 0u) {
                    hda_return_slot_locked(eng, grade_slot, 0);
                    j->state = Z8_HDA_JOB_DONE;
                } else {
                    j->abandoned = 1u;
                    j->state = Z8_HDA_JOB_REVIEW_PINNED;
                    eng->slots[grade_slot].state = Z8_HDA_SLOT_GRADED;
                }
            } else if (j->main_jpeg_cap.valid) {
                eng->slots[grade_slot].state = Z8_HDA_SLOT_GRADED;
                j->state = Z8_HDA_JOB_GRADED_WAIT_DCF;
            } else {
                eng->slots[grade_slot].state = Z8_HDA_SLOT_GRADED;
                j->state = Z8_HDA_JOB_GRADED_WAIT_META;
            }
        } else {
            int demoted = 0;
            if (hda_standby_active(eng) && !__atomic_load_n(&eng->stopped, __ATOMIC_ACQUIRE) &&
                eng->ops.hw_jpeg_decode && j->main_jpeg_cap.valid && j->stock_bytes &&
                eng->defer_count < Z8_HDF_DEFER_CAP) {
                uint32_t before_d = eng->defer_count;
                hda_demote_job_to_defer_locked(eng, j);
                demoted = (eng->defer_count > before_d);
            }
            if (!demoted) {
                eng->telem_shadow.commit_errors += 1u;
                eng->telem_shadow.last_error =
                    hda_standby_active(eng) ? Z8_HDA_ERR_SUSPENDED : Z8_HDA_ERR_GRADE_FAIL;
            }
            if (j->review_pin == 0u) {
                hda_return_slot_locked(eng, grade_slot, 0);
                j->state = Z8_HDA_JOB_DONE;
            } else {
                j->abandoned = 1u;
                j->state = Z8_HDA_JOB_REVIEW_PINNED;
                eng->slots[grade_slot].state = Z8_HDA_SLOT_GRADED;
            }
        }
        while (eng->q_count > 0u && eng->queue[eng->q_head].state == Z8_HDA_JOB_DONE) {
            eng->queue[eng->q_head].state = Z8_HDA_JOB_EMPTY;
            eng->q_head = (eng->q_head + 1u) % Z8_HDF_QUEUE_CAP;
            eng->q_count -= 1u;
        }
        hda_publish_telem_locked(eng);
        hda_unlock(eng);
        return 1;
    }

    /* 4. Execute Overflow Burst Flag Queue job (z8_jdec 0x40c9bb44 -> XM6 -> HW JPEG -> swap) */
    if (defer_idx != HDA_INVALID_IDX) {
        uint64_t td0 = hda_now_us(eng);
        struct z8_nfsp_allocation slot_blk, wblk;
        memset(&slot_blk, 0, sizeof(slot_blk));
        memset(&wblk, 0, sizeof(wblk));
        uint32_t d_slot = hda_claim_slot_for_capture(eng, &slot_blk, 1);
        int have_work = (d_slot != HDA_INVALID_IDX) ? hda_ensure_work_slab(eng, &wblk) : 0;
        if (d_slot == HDA_INVALID_IDX || have_work <= 0) {
            hda_lock(eng);
            if (d_slot != HDA_INVALID_IDX) {
                hda_return_slot_locked(eng, d_slot, 0);
            }
            eng->telem_shadow.commit_in_flight = 0u;
            eng->defer[defer_idx].state = Z8_HDA_DEFER_READY;
            hda_publish_telem_locked(eng);
            hda_unlock(eng);
            return 0;
        }

        hda_lock(eng);
        eng->slots[d_slot].state = Z8_HDA_SLOT_COMMITTING;
        hda_publish_telem_locked(eng);
        hda_unlock(eng);

        int err = hda_run_deferred_job(eng, &d_snap, &slot_blk, &wblk);
        uint64_t dt_d = hda_now_us(eng) - td0;

        hda_lock(eng);
        eng->telem_shadow.commit_in_flight = 0u;
        eng->telem_shadow.last_commit_us = dt_d;
        Z8HdfDeferredJob *d = &eng->defer[defer_idx];
        if (err == -2) {
            hda_return_slot_locked(eng, d_slot, 1);
            d->state = Z8_HDA_DEFER_EMPTY;
            if (eng->defer_count > 0u) eng->defer_count -= 1u;
            eng->telem_shadow.commit_errors += 1u;
            eng->telem_shadow.last_error = Z8_HDA_ERR_XM6_HUNG;
        } else if (err == Z8_HDA_ERR_SUSPENDED) {
            hda_return_slot_locked(eng, d_slot, 0);
            hda_release_mismatched_dcf_locked(eng, d->dcf_idx, d->dcf_ticket_gen,
                                              &d->dcf_bound, &d->dcf_try_after_gen, 0);
            d->state = Z8_HDA_DEFER_READY;
        } else if (err == Z8_HDA_ERR_IDENTITY_RETRY && !hda_standby_active(eng)) {
            hda_return_slot_locked(eng, d_slot, 0);
            hda_release_mismatched_dcf_locked(eng, d->dcf_idx, d->dcf_ticket_gen,
                                              &d->dcf_bound, &d->dcf_try_after_gen, 1);
            d->state = Z8_HDA_DEFER_READY;
        } else if (err == Z8_HDA_ERR_NONE) {
            hda_return_slot_locked(eng, d_slot, 0);
            d->state = Z8_HDA_DEFER_EMPTY;
            if (eng->defer_count > 0u) eng->defer_count -= 1u;
            eng->telem_shadow.completed_total += 1u;
            if (eng->defer_work_job.used_xm6) {
                eng->telem_shadow.xm6_completed += 1u;
            }
            eng->telem_shadow.hw_jpeg_encoded += 1u;
            eng->telem_shadow.committed_total += 1u;
            eng->telem_shadow.deferred_completed += 1u;
            eng->telem_shadow.last_committed_seq = d_snap.shot_seq;
        } else {
            hda_return_slot_locked(eng, d_slot, 0);
            d->state = Z8_HDA_DEFER_EMPTY;
            if (eng->defer_count > 0u) eng->defer_count -= 1u;
            if (err == Z8_HDA_ERR_HW_JPEG) {
                eng->telem_shadow.hw_jpeg_errors += 1u;
            } else if (err == Z8_HDA_ERR_HW_JDEC) {
                eng->telem_shadow.hw_jdec_errors += 1u;
            }
            eng->telem_shadow.commit_errors += 1u;
            eng->telem_shadow.last_error = (uint32_t)err;
        }
        hda_publish_telem_locked(eng);
        hda_unlock(eng);
        return 1;
    }

    return 0;
}

void z8_hdf_async_get_telem(Z8HdfAsyncEngine *eng, Z8HdfAsyncTelem *out)
{
    if (!eng || !out) {
        return;
    }
    hda_lock(eng);
    *out = eng->telem_shadow;
    hda_unlock(eng);
}
