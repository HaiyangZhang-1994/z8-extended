/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Red-Team P1-4 Tear-Free 1-Shot IPU Diagnostic Snapshot (r5 multi-model safe clamping).
 */

#include "z8_ipu_oneshot_snap.h"
#include "z8_ai_async_loader.h"

static void snap_zero_bytes(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void snap_copy_fast(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7u) == 0u) {
        uint64_t *d64 = (uint64_t *)dst;
        const uint64_t *s64 = (const uint64_t *)src;
        uint32_t q = n >> 3;
        for (uint32_t i = 0u; i < q; ++i) {
            d64[i] = s64[i];
        }
        uint32_t done = q << 3;
        for (uint32_t i = done; i < n; ++i) {
            d[i] = s[i];
        }
        return;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static uint64_t snap_now_us(const z8_ipu_snap_ops_t *ops) {
    if (ops && ops->now_us) {
        return ops->now_us(ops->user);
    }
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    uint64_t t = 0u, f = 0u;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(t), "=r"(f) :: "memory");
    if (f == 0u) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
#else
    return 0ULL;
#endif
}

static void snap_dcache_civac(const z8_ipu_snap_ops_t *ops, void *addr, uint32_t bytes) {
    if (!addr || bytes == 0u) return;
    uintptr_t raw   = (uintptr_t)addr;
    uintptr_t start = raw & ~(uintptr_t)63u;
    uintptr_t end   = (raw + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u;
    uintptr_t span  = end - start;
    uint8_t  *cur   = (uint8_t *)start;

    while (span > 0u) {
        uint32_t chunk = (span > Z8_DCACHE_MAX_CHUNK_BYTES)
                       ? Z8_DCACHE_MAX_CHUNK_BYTES
                       : (uint32_t)span;
        if (ops && ops->dcache_civac) {
            (void)ops->dcache_civac(ops->user, cur, chunk);
        } else {
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
            ((int (*)(void *, uint32_t))(uintptr_t)Z8_ROM_FN_DCACHE_CIVAC_VA)(cur, chunk);
#endif
        }
        cur  += chunk;
        span -= chunk;
    }
#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static uint32_t snap_capture_subject_boxes(
    const z8_subject_db_t *db,
    Z8IpuSnapBox          *out_boxes,
    uint32_t               max_boxes
) {
    if (!db || !out_boxes || max_boxes == 0u) {
        return 0u;
    }
    uint32_t count = 0u;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS && count < max_boxes; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) {
            continue;
        }
        for (uint32_t cat = 0u; cat < Z8_NUM_CATEGORIES && count < max_boxes; ++cat) {
            int8_t slot = grp->part_slot[cat];
            if (slot < 0 || slot >= (int8_t)Z8_MAX_PARTS_PER_CAT) {
                continue;
            }
            const z8_subject_part_t *p = &db->banks[cat].parts[(uint32_t)slot];
            if (p->state != Z8_SUBJ_STATE_ACTIVE || p->expired_flag != 0u) {
                continue;
            }
            z8_rect16_t r = z8_part_get_rect(p);
            Z8IpuSnapBox *b = &out_boxes[count++];
            b->group_id         = grp->group_id;
            b->category_id      = (int32_t)cat;
            b->selection_rank   = grp->selection_rank;
            b->confidence_score = p->confidence_score;
            b->cx               = r.x;
            b->cy               = r.y;
            b->w                = r.w;
            b->h                = r.h;
            b->part_uid         = p->part_uid;
            b->state            = (uint8_t)p->state;
            b->pos_src_mode     = (uint8_t)p->pos_src_mode;
            b->size_src_mode    = (uint8_t)p->size_src_mode;
            b->flags            = p->stale_flag ? 1u : 0u;
        }
    }
    return count;
}

static void snap_stamp_crcs(
    Z8IpuSnapHeader *hdr,
    const uint8_t   *base
) {
    const uint8_t *boxes = base + Z8_IPU_SNAP_OFF_BOXES;
    const uint8_t *rgb   = base + Z8_IPU_SNAP_OFF_RGB;
    const uint8_t *out   = base + Z8_IPU_SNAP_OFF_OUT_HEAD;

    uint32_t out_n = hdr->out_bytes;
    if (out_n == 0u || out_n > Z8_IPU_744_OUT_HEAD_BYTES) {
        out_n = Z8_IPU_744_OUT_HEAD_BYTES;
    }
    uint32_t box_bytes = hdr->box_count * (uint32_t)sizeof(Z8IpuSnapBox);
    hdr->rgb_crc32    = z8_ai_crc32_buf(rgb, Z8_IPU_RGB_SLOT_STRIDE);
    hdr->out_crc32    = z8_ai_crc32_buf(out, out_n);
    hdr->boxes_crc32  = (box_bytes > 0u) ? z8_ai_crc32_buf(boxes, box_bytes) : 0u;
    hdr->crc_ready    = 1u;
    hdr->header_crc32 = z8_ai_crc32_buf((const uint8_t *)hdr, (uint32_t)offsetof(Z8IpuSnapHeader, header_crc32));
}

int z8_ipu_oneshot_arm(
    volatile Z8AiHubState *hub,
    void                  *dst_buf,
    uint32_t               dst_cap_bytes,
    uint32_t               target_model_id,
    uint32_t               flags
) {
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC || !dst_buf) {
        return -(int)Z8_AI_ERR_BAD_ARG;
    }
    if (((uintptr_t)dst_buf & 63u) != 0u || dst_cap_bytes < Z8_IPU_SNAP_TOTAL_BYTES) {
        return -(int)Z8_AI_ERR_BOUNCE_UNALIGNED;
    }
    if (__atomic_load_n(&hub->snap_state, __ATOMIC_ACQUIRE) == Z8_SNAP_CAPTURING) {
        return -(int)Z8_AI_ERR_BUSY;
    }

    __atomic_store_n(&hub->snap_armed, 0u, __ATOMIC_RELEASE);
    hub->snap_dst_va          = (uint64_t)(uintptr_t)dst_buf;
    hub->snap_dst_cap         = dst_cap_bytes;
    hub->snap_target_model_id = target_model_id;
    hub->snap_flags           = flags;
    hub->snap_bytes_written   = 0u;
    hub->snap_frame_id        = 0u;
    hub->snap_model_id        = 0u;
    hub->snap_rgb_slot_idx    = 0xFFFFFFFFu;
    hub->snap_box_count       = 0u;
    hub->snap_rgb_crc32       = 0u;
    hub->snap_out_crc32       = 0u;
    hub->snap_capture_us      = 0u;
    hub->snap_last_err        = (uint32_t)Z8_AI_ERR_OK;
    hub->snap_crc_ready       = 0u;

    __atomic_store_n(&hub->snap_state, Z8_SNAP_ARMED, __ATOMIC_RELEASE);
    __atomic_store_n(&hub->snap_armed, 1u, __ATOMIC_RELEASE);
    return 0;
}

void z8_ipu_oneshot_disarm(volatile Z8AiHubState *hub) {
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC) {
        return;
    }
    __atomic_store_n(&hub->snap_armed, 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&hub->snap_state, __ATOMIC_ACQUIRE) == Z8_SNAP_ARMED) {
        __atomic_store_n(&hub->snap_state, Z8_SNAP_DISARMED, __ATOMIC_RELEASE);
    }
}

static __attribute__((noinline)) int snap_capture_slow(
    volatile Z8AiHubState    *hub,
    const z8_ipu_snap_ops_t  *ops,
    uint32_t                  model_id,
    uint32_t                  frame_id,
    const void               *rgb_src_294912,
    const void               *out_head_src,
    uint32_t                  out_head_bytes,
    const z8_subject_db_t    *db,
    int32_t                   cv_w,
    int32_t                   cv_h
) {
    uint32_t want_model = hub->snap_target_model_id;
    if (want_model != 0u && model_id != want_model) {
        return 0;
    }

    if (__atomic_exchange_n(&hub->snap_armed, 0u, __ATOMIC_ACQ_REL) == 0u) {
        return 0;
    }
    __atomic_store_n(&hub->snap_state, Z8_SNAP_CAPTURING, __ATOMIC_RELEASE);

    uint64_t dst_va  = hub->snap_dst_va;
    uint32_t dst_cap = hub->snap_dst_cap;
    uint32_t flags   = hub->snap_flags;

    if (!rgb_src_294912 || !out_head_src || dst_va == 0ULL || dst_cap < Z8_IPU_SNAP_TOTAL_BYTES) {
        hub->snap_last_err = (uint32_t)Z8_AI_ERR_BAD_ARG;
        __atomic_store_n(&hub->snap_state, Z8_SNAP_ERROR, __ATOMIC_RELEASE);
        return -(int)Z8_AI_ERR_BAD_ARG;
    }

    uint32_t copy_out = out_head_bytes;
    if (copy_out == 0u || copy_out > Z8_IPU_744_OUT_HEAD_BYTES) {
        copy_out = Z8_IPU_744_OUT_HEAD_BYTES;
    }

    uint64_t rgb_va   = (uint64_t)(uintptr_t)rgb_src_294912;
    uint32_t slot_idx = 0xFFFFFFFFu;
    if (rgb_va >= Z8_IPU_RGB_RING_START_VA && rgb_va < Z8_IPU_RGB_RING_END_VA) {
        uint64_t diff = rgb_va - Z8_IPU_RGB_RING_START_VA;
        if ((diff % (uint64_t)Z8_IPU_RGB_SLOT_STRIDE) == 0ULL) {
            slot_idx = (uint32_t)(diff / (uint64_t)Z8_IPU_RGB_SLOT_STRIDE);
        }
    }
    if ((flags & Z8_SNAP_FLAG_CHECK_RING_RANGE) != 0u && slot_idx >= Z8_IPU_RGB_RING_SLOTS) {
        hub->snap_last_err = (uint32_t)Z8_AI_ERR_TARGET_UNAVAIL;
        __atomic_store_n(&hub->snap_state, Z8_SNAP_ERROR, __ATOMIC_RELEASE);
        return -(int)Z8_AI_ERR_TARGET_UNAVAIL;
    }

    uint64_t t0 = snap_now_us(ops);
    uint8_t *dst = (uint8_t *)(uintptr_t)dst_va;

#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST)
    /* Ensure ARM D-cache coherency with ISP/IPU DMA buffers BEFORE reading! */
    snap_dcache_civac(ops, (void *)(uintptr_t)rgb_src_294912, Z8_IPU_RGB_SLOT_STRIDE);
    snap_dcache_civac(ops, (void *)(uintptr_t)out_head_src,   copy_out);
#endif

    snap_copy_fast(dst + Z8_IPU_SNAP_OFF_RGB,      rgb_src_294912, Z8_IPU_RGB_SLOT_STRIDE);
    snap_copy_fast(dst + Z8_IPU_SNAP_OFF_OUT_HEAD, out_head_src,   copy_out);
    if (copy_out < Z8_IPU_744_OUT_HEAD_BYTES) {
        snap_zero_bytes(dst + Z8_IPU_SNAP_OFF_OUT_HEAD + copy_out,
                        Z8_IPU_744_OUT_HEAD_BYTES - copy_out);
    }

    Z8IpuSnapBox *boxes = (Z8IpuSnapBox *)(dst + Z8_IPU_SNAP_OFF_BOXES);
    snap_zero_bytes(boxes, Z8_IPU_SNAP_MAX_BOXES * (uint32_t)sizeof(Z8IpuSnapBox));
    uint32_t box_cnt = snap_capture_subject_boxes(db, boxes, Z8_IPU_SNAP_MAX_BOXES);

    uint64_t t1 = snap_now_us(ops);
    uint32_t dt_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;

    Z8IpuSnapHeader *hdr = (Z8IpuSnapHeader *)(dst + Z8_IPU_SNAP_OFF_HDR);
    snap_zero_bytes(hdr, (uint32_t)sizeof(*hdr));
    hdr->magic          = Z8_IPU_SNAP_MAGIC;
    hdr->version        = Z8_IPU_SNAP_VERSION;
    hdr->model_id       = model_id;
    hdr->frame_id       = frame_id;
    hdr->timestamp_us   = t0;
    hdr->rgb_src_va     = rgb_va;
    hdr->out_src_va     = (uint64_t)(uintptr_t)out_head_src;
    hdr->rgb_slot_idx   = slot_idx;
    hdr->rgb_bytes      = Z8_IPU_RGB_SLOT_STRIDE;
    hdr->out_bytes      = copy_out;
    hdr->boxes_offset   = Z8_IPU_SNAP_OFF_BOXES;
    hdr->rgb_offset     = Z8_IPU_SNAP_OFF_RGB;
    hdr->out_offset     = Z8_IPU_SNAP_OFF_OUT_HEAD;
    hdr->total_bytes    = Z8_IPU_SNAP_TOTAL_BYTES;
    hdr->box_count      = box_cnt;
    hdr->db_group_count = db ? db->group_count : 0u;
    hdr->db_frame_id    = db ? db->frame_id    : 0u;
    hdr->cv_w           = cv_w;
    hdr->cv_h           = cv_h;
    hdr->flags          = flags;
    hdr->capture_us     = dt_us;

    if ((flags & Z8_SNAP_FLAG_DEFER_CRC) == 0u) {
        snap_stamp_crcs(hdr, dst);
        hub->snap_rgb_crc32 = hdr->rgb_crc32;
        hub->snap_out_crc32 = hdr->out_crc32;
        hub->snap_crc_ready = 1u;
    } else {
        hub->snap_crc_ready = 0u;
    }

    snap_dcache_civac(ops, dst, Z8_IPU_SNAP_TOTAL_BYTES);

    hub->snap_bytes_written = Z8_IPU_SNAP_TOTAL_BYTES;
    hub->snap_frame_id      = frame_id;
    hub->snap_model_id      = model_id;
    hub->snap_rgb_slot_idx  = slot_idx;
    hub->snap_box_count     = box_cnt;
    hub->snap_capture_us    = dt_us;
    hub->snap_last_rgb_va   = rgb_va;
    hub->snap_last_out_va   = (uint64_t)(uintptr_t)out_head_src;
    hub->snap_last_err      = (uint32_t)Z8_AI_ERR_OK;
    hub->snap_captures_ok++;

    __atomic_store_n(&hub->snap_state, Z8_SNAP_DONE, __ATOMIC_RELEASE);
    return 1;
}

int z8_ipu_oneshot_on_complete_ex(
    volatile Z8AiHubState    *hub,
    const z8_ipu_snap_ops_t  *ops,
    uint32_t                  model_id,
    uint32_t                  frame_id,
    const void               *rgb_src_294912,
    const void               *out_head_src,
    uint32_t                  out_head_bytes,
    const z8_subject_db_t    *db,
    int32_t                   cv_w,
    int32_t                   cv_h
) {
    if (!hub || __atomic_load_n(&hub->snap_armed, __ATOMIC_RELAXED) == 0u) {
        return 0;
    }
    return snap_capture_slow(
        hub, ops, model_id, frame_id, rgb_src_294912, out_head_src, out_head_bytes, db, cv_w, cv_h
    );
}

int z8_ipu_oneshot_on_complete(
    volatile Z8AiHubState    *hub,
    const z8_ipu_snap_ops_t  *ops,
    uint32_t                  model_id,
    uint32_t                  frame_id,
    const void               *rgb_src_294912,
    const void               *out_head_src_25344,
    const z8_subject_db_t    *db,
    int32_t                   cv_w,
    int32_t                   cv_h
) {
    if (!hub || __atomic_load_n(&hub->snap_armed, __ATOMIC_RELAXED) == 0u) {
        return 0;
    }
    return snap_capture_slow(
        hub, ops, model_id, frame_id, rgb_src_294912, out_head_src_25344,
        Z8_IPU_744_OUT_HEAD_BYTES, db, cv_w, cv_h
    );
}

int z8_ipu_oneshot_finalize_crc(
    volatile Z8AiHubState   *hub,
    const z8_ipu_snap_ops_t *ops
) {
    if (!hub || hub->magic != Z8_AI_HUB_MAGIC) {
        return 0;
    }
    if (__atomic_load_n(&hub->snap_state, __ATOMIC_ACQUIRE) != Z8_SNAP_DONE) {
        return 0;
    }
    if (hub->snap_dst_va == 0ULL || hub->snap_dst_cap < Z8_IPU_SNAP_TOTAL_BYTES) {
        return 0;
    }
    uint8_t *dst = (uint8_t *)(uintptr_t)hub->snap_dst_va;
    Z8IpuSnapHeader *hdr = (Z8IpuSnapHeader *)dst;
    if (hdr->magic != Z8_IPU_SNAP_MAGIC || hdr->total_bytes != Z8_IPU_SNAP_TOTAL_BYTES) {
        return 0;
    }
    if (hdr->crc_ready == 0u) {
        snap_stamp_crcs(hdr, dst);
        snap_dcache_civac(ops, hdr, (uint32_t)sizeof(*hdr));
    }
    hub->snap_rgb_crc32 = hdr->rgb_crc32;
    hub->snap_out_crc32 = hdr->out_crc32;
    hub->snap_crc_ready = 1u;
    return 1;
}

int z8_ipu_oneshot_verify_buffer(const void *buf, uint32_t cap_bytes) {
    if (!buf || cap_bytes < Z8_IPU_SNAP_TOTAL_BYTES) {
        return 0;
    }
    const uint8_t *base = (const uint8_t *)buf;
    Z8IpuSnapHeader hdr;
    snap_copy_fast(&hdr, base, (uint32_t)sizeof(hdr));

    if (hdr.magic != Z8_IPU_SNAP_MAGIC ||
        hdr.version != Z8_IPU_SNAP_VERSION ||
        hdr.rgb_bytes != Z8_IPU_RGB_SLOT_STRIDE ||
        hdr.out_bytes == 0u ||
        hdr.out_bytes > Z8_IPU_744_OUT_HEAD_BYTES ||
        hdr.boxes_offset != Z8_IPU_SNAP_OFF_BOXES ||
        hdr.rgb_offset != Z8_IPU_SNAP_OFF_RGB ||
        hdr.out_offset != Z8_IPU_SNAP_OFF_OUT_HEAD ||
        hdr.total_bytes != Z8_IPU_SNAP_TOTAL_BYTES ||
        hdr.box_count > Z8_IPU_SNAP_MAX_BOXES ||
        hdr.crc_ready != 1u) {
        return 0;
    }

    uint32_t calc_hdr = z8_ai_crc32_buf(base, (uint32_t)offsetof(Z8IpuSnapHeader, header_crc32));
    if (calc_hdr != hdr.header_crc32) {
        return 0;
    }
    uint32_t box_bytes = hdr.box_count * (uint32_t)sizeof(Z8IpuSnapBox);
    uint32_t calc_boxes = (box_bytes > 0u)
                        ? z8_ai_crc32_buf(base + Z8_IPU_SNAP_OFF_BOXES, box_bytes)
                        : 0u;
    if (calc_boxes != hdr.boxes_crc32) {
        return 0;
    }
    if (z8_ai_crc32_buf(base + Z8_IPU_SNAP_OFF_RGB, Z8_IPU_RGB_SLOT_STRIDE) != hdr.rgb_crc32) {
        return 0;
    }
    if (z8_ai_crc32_buf(base + Z8_IPU_SNAP_OFF_OUT_HEAD, hdr.out_bytes) != hdr.out_crc32) {
        return 0;
    }
    return 1;
}
