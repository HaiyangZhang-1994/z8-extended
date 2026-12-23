/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 Diagnostic Firmware 04.71.d4 -- Phase 2 Photo-Linked AF Trajectory & Recipe Replay
 *
 * Implements Phase 2 Photo AF Trajectory & Recipe Replay:
 *   - 132 KiB RTOS heap (AFX_B1[128] + AFX_L4[128] + TRK[1024] + MRK[512]), allocated once
 *     ONLY when diag_enabled && photo_replay_enabled && !safe_bypass (0 B Class 0x24 touch)
 *   - Rolling AFT1 + L2T1 lifecycle with strict SNAP*.REQ / one-shot coexistence
 *   - CPU2 ~200 ms tear-free merger (L2T1 + AFT1 + AFX_B1 + AFX_L4 -> 96 B Z8DiagTrkFrame)
 *     with 64-bit wrap-safe uptime_ms reconstruction past 90+ minutes
 *   - O(1) shutter/resize/file-open hooks with strict file_id + same-exposure pairing
 *   - Quiet-window gated 4 x 1 MiB SHOTS_00..03.BIN (self-contained per-file dedup + IEEE CRC32)
 *     and 40-column SHOT_IDX.CSV append
 *
 * Bare-metal invariants:
 *   - ZERO writable .data / .bss globals (all state in ZDG1 +0x320..+0x3FF + 132 KiB heap)
 *   - ZERO FP, ZERO SIMD, ZERO Q-spills, ZERO Split-LL/SC, ZERO growth in .ai_ext
 */

#include "z8_af_b1_abi.h"
#include "z8_l2_ring_trace_abi.h"
#include "z8_filmsim_abi.h"

#define DIAG_VA_SLOT13_LOADED     UINT64_C(0x0A028133E0) /* 0x0A02813330 + 8*20 + 16 */
#define DIAG_VA_AFT1_RING         UINT64_C(0x0A0166C000) /* Z8_IPU_SNAP_SLOT13_TAIL_VA */
#define DIAG_VA_L2T1_RING         Z8_L2_TRACE_VA         /* 0x0A11725200 */
#define ROM_KEY_GET               DIAG_FN(UINT64_C(0x40D27274), void (*)(void *))
#define ROM_CARD_SEEK             DIAG_FN(UINT64_C(0x402DD8E8), uint32_t (*)(int32_t, int64_t, uint32_t, uint64_t *))

#define OFF_AIH_SNAP_STATE        0x0C4u
#define OFF_AIH_SNAP_PEND_MODEL   0x118u
#define OFF_HDA_QUEUE_DEPTH       0x028u
#define OFF_HDA_XM6_INFLIGHT      0x060u
#define OFF_HDA_COMMIT_INFLIGHT   0x06Cu
#define OFF_HDA_DEFER_DEPTH       0x0E0u

#define DIAG_P2_MERGE_INTERVAL_US UINT64_C(200000)
#define DIAG_P2_QUIET_MS_US       UINT64_C(1500000)
#define DIAG_P2_QUIET_MS          1500u
#define DIAG_P2_MAX_CHUNK_FRAMES  ((Z8_DIAG_IO_BUF_BYTES - (uint32_t)sizeof(Z8DiagShotChunkHdr)) / (uint32_t)sizeof(Z8DiagTrkFrame))

typedef struct {
    char csv_hdr[sizeof(
        "boot_seq,shot_seq,uptime_ms,dcf_stem,files,cards,file_id,open_dt_ms,frame_id,"
        "af_area,focus_mode,subj_mode,in_focus,target_src,final_gid,final_part,"
        "l4_cx,l4_cy,l4_w,l4_h,l4_mut,pdaf_near,pdaf_far,pdaf_gap,vip_id,vip_score,"
        "bird_fsm,c2_zoom_x100,c2_conf,c64_slot,film_style,hdf,grain,lut_on,raw_apply,"
        "livephoto,bin_slot,bin_off,trk_frames,status\n")];
    char shots0[18];
    char csv[18];
    char toks[120];
    uint8_t af_map[14];
} DiagP2Pool;

static const Z8_DIAG_RODATA_P2 DiagP2Pool k_p2 = {
    "boot_seq,shot_seq,uptime_ms,dcf_stem,files,cards,file_id,open_dt_ms,frame_id,"
    "af_area,focus_mode,subj_mode,in_focus,target_src,final_gid,final_part,"
    "l4_cx,l4_cy,l4_w,l4_h,l4_mut,pdaf_near,pdaf_far,pdaf_gap,vip_id,vip_score,"
    "bird_fsm,c2_zoom_x100,c2_conf,c64_slot,film_style,hdf,grain,lut_on,raw_apply,"
    "livephoto,bin_slot,bin_off,trk_frames,status\n",
    "DIAG\\SHOTS_00.BIN",
    "DIAG\\SHOT_IDX.CSV",
    /* 0:NONE 5:NEF 9:JPG 13:HIF 17:MP02 22:A 24:B 26:MANUAL 33:COAST 39:DET 43:PRED 48:TRK 52:OK
     * 55:TRACE_GAP 65:TRACE_LOST 76:MARK_LOST 86:PRESS_FALLBACK 101:UNPAIRED_OPEN */
    "NONE\0NEF\0JPG\0HIF\0MP02\0A\0B\0MANUAL\0COAST\0DET\0PRED\0TRK\0OK\0"
    "TRACE_GAP\0TRACE_LOST\0MARK_LOST\0PRESS_FALLBACK\0UNPAIRED_OPEN",
    { 0x17u, 0x10u, 0x13u, 0x18u, 0x19u, 0x12u, 0x11u, 0u, 0u, 0u, 0u, 0u, 0x1Eu, 0x1Fu }
};

#define P2_TOK_NONE   (&k_p2.toks[0])
#define P2_TOK_NEF    (&k_p2.toks[5])
#define P2_TOK_JPG    (&k_p2.toks[9])
#define P2_TOK_HIF    (&k_p2.toks[13])
#define P2_TOK_MP02   (&k_p2.toks[17])
#define P2_TOK_A      (&k_p2.toks[22])
#define P2_TOK_B      (&k_p2.toks[24])
#define P2_TOK_MANUAL (&k_p2.toks[26])
#define P2_TOK_COAST  (&k_p2.toks[33])
#define P2_TOK_DET    (&k_p2.toks[39])
#define P2_TOK_PRED   (&k_p2.toks[43])
#define P2_TOK_TRK    (&k_p2.toks[48])
#define P2_TOK_OK     (&k_p2.toks[52])
#define P2_TOK_TGAP   (&k_p2.toks[55])
#define P2_TOK_TLOST  (&k_p2.toks[65])
#define P2_TOK_MLOST  (&k_p2.toks[76])
#define P2_TOK_PFB    (&k_p2.toks[86])
#define P2_TOK_UOPEN  (&k_p2.toks[101])

/* ============================================================================
 * P2.1 Lock-Free / Zero-Split-LL/SC Helpers & Platform Accessors
 * ============================================================================ */

static Z8_DIAG_SEC_P2_N Z8_DIAG_NOINLINE int diag_mrk_trylock(volatile uint32_t *lk) {
    uint32_t exp = 0u;
    return __atomic_compare_exchange_n(lk, &exp, 1u, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED) ? 1 : 0;
}

static Z8_DIAG_SEC_P2_N Z8_DIAG_NOINLINE int diag_mrk_lock(volatile Z8DiagAnchor *anc) {
    for (uint32_t i = 0u; i < 4096u; ++i) {
        if (diag_mrk_trylock(&anc->mrk_lock)) return 1;
#ifdef Z8_DIAG_HOST_TEST
        (void)sched_yield();
#elif defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
    return 0;
}

static inline void diag_mrk_unlock(volatile Z8DiagAnchor *anc) {
    __atomic_store_n(&anc->mrk_lock, 0u, __ATOMIC_RELEASE);
}

static inline volatile z8_aft1_ring_t *diag_p2_aft1(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->aft1_ring) ? (volatile z8_aft1_ring_t *)h->aft1_ring : NULL;
#else
    return (volatile z8_aft1_ring_t *)(uintptr_t)DIAG_VA_AFT1_RING;
#endif
}

static inline volatile z8_l2_ring_trace_t *diag_p2_l2t1(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->l2t1_ring) ? (volatile z8_l2_ring_trace_t *)h->l2t1_ring : NULL;
#else
    return (volatile z8_l2_ring_trace_t *)(uintptr_t)DIAG_VA_L2T1_RING;
#endif
}

static inline int diag_p2_slot13_unused(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->slot13_loaded_ptr) ? (*h->slot13_loaded_ptr == 0u) : 1;
#else
    return (*(const volatile uint32_t *)(uintptr_t)DIAG_VA_SLOT13_LOADED == 0u) ? 1 : 0;
#endif
}

static Z8_DIAG_SEC_P2_N Z8_DIAG_NOINLINE uint8_t diag_p2_af_area_low8(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    uint32_t raw = (h && h->af_area_ptr) ? *h->af_area_ptr : 6u;
#else
    uint32_t raw = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_AF_AREA_PHOTO;
#endif
    if ((raw & 0xFF00u) == 0x8000u) return (uint8_t)(raw & 0xFFu);
    return (raw < 14u) ? k_p2.af_map[raw] : (uint8_t)(raw & 0xFFu);
}

static inline uint8_t diag_p2_subj_mode(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    uint32_t pv = (h && h->photo_vid_ptr) ? *h->photo_vid_ptr : 0u;
    uint32_t sm = pv ? ((h && h->subj_video_ptr) ? *h->subj_video_ptr : 0u)
                     : ((h && h->subj_photo_ptr) ? *h->subj_photo_ptr : 0u);
#else
    uint32_t pv = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_PHOTO_VID_SW;
    uint32_t sm = *(const volatile uint32_t *)(uintptr_t)(pv ? DIAG_VA_SUBJ_VIDEO : DIAG_VA_SUBJ_PHOTO);
#endif
    return (uint8_t)(sm & 0xFFu);
}

static inline uint32_t diag_p2_uptime_ms(const volatile Z8DiagAnchor *anc, uint64_t ts_us) {
    uint64_t boot = RD_A64(&anc->boot_ts_us);
    return (ts_us > boot) ? (uint32_t)((ts_us - boot) / UINT64_C(1000)) : 0u;
}

static Z8_DIAG_SEC_P2_N Z8_DIAG_NOINLINE void diag_p2_read_keymgr(uint32_t words[11]) {
    diag_zero(words, 44u);
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (h && h->read_keymgr) h->read_keymgr(h->ctx, words);
#else
    ROM_KEY_GET(words);
#endif
}

/* ============================================================================
 * P2.2 Toggle, 132 KiB Heap Alloc, Rolling AFT1/L2T1 Arm/Disarm & PHRP TLV
 * ============================================================================ */

static Z8_DIAG_SEC_P2_M Z8_DIAG_NOINLINE void diag_p2_disarm_owned(volatile Z8DiagAnchor *anc) {
    if (diag_xchg_u32(&anc->diag_owns_aft1, 0u)) {
        volatile Z8AfB1State *afb1 = (volatile Z8AfB1State *)diag_blk_raw(BLK_AFB1);
        volatile z8_aft1_ring_t *aft1 = diag_p2_aft1();
        if (afb1 && aft1 &&
            __atomic_load_n(&aft1->hdr.magic, __ATOMIC_ACQUIRE) == Z8_AFT1_MAGIC &&
            __atomic_load_n(&aft1->hdr.mode, __ATOMIC_ACQUIRE) == 1u) {
            __atomic_store_n(&afb1->trace_armed, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&aft1->hdr.armed, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&aft1->hdr.state, (uint32_t)Z8_AFT1_STOPPED, __ATOMIC_RELEASE);
        }
    }
    if (diag_xchg_u32(&anc->diag_owns_l2t1, 0u)) {
        volatile z8_l2_ring_trace_t *l2t = diag_p2_l2t1();
        if (l2t &&
            __atomic_load_n(&l2t->hdr.magic, __ATOMIC_ACQUIRE) == Z8_L2_TRACE_MAGIC &&
            __atomic_load_n(&l2t->hdr.mode, __ATOMIC_ACQUIRE) == (uint32_t)Z8_L2T_MODE_ROLLING_RING) {
            __atomic_store_n(&l2t->hdr.armed, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&l2t->hdr.state, (uint32_t)Z8_L2T_STATE_STOPPED, __ATOMIC_RELEASE);
        }
    }
}

Z8_DIAG_SEC_P2_M void z8_diag_set_photo_replay(uint32_t enabled) {
    z8_diag_init_early();
    volatile Z8DiagAnchor *anc = z8_diag_anchor();
    uint32_t v = (enabled && !RD_A32(&anc->photo_heap_oom)) ? 1u : 0u;
    __atomic_store_n(&anc->photo_replay_enabled, v, __ATOMIC_RELEASE);
    if (!v) {
        diag_p2_disarm_owned(anc);
    } else {
        diag_kick_cpu2(anc, Z8_DIAG_FREQ_PHOTO_SYNC);
    }
}

Z8_DIAG_SEC_P2_S uint32_t z8_diag_photo_replay_enabled(void) {
    const volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || diag_is_bypass(1)) return 0u;
    if (!__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE)) return 0u;
    return __atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_ACQUIRE) ? 1u : 0u;
}

Z8_DIAG_SEC_P2_S int z8_diag_init_photo_heap(void) {
    volatile Z8DiagAnchor *anc = diag_anc_init();
    if (!anc) return 0;
    if (diag_is_bypass(0)) return 0;
    if (!__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_ACQUIRE)) return 0;
    if (__atomic_load_n(&anc->photo_heap_ready, __ATOMIC_ACQUIRE)) return 1;
    if (RD_A32(&anc->photo_heap_oom)) return 0;

    uint32_t alloc_bytes = Z8_DIAG_PHOTO_HEAP_BYTES + 64u;
    void *raw = NULL;
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (h && h->heap_alloc) raw = h->heap_alloc(h->ctx, alloc_bytes);
#else
    raw = ROM_HEAP_ALLOC(alloc_bytes, 0u);
#endif
    if (!raw) {
        WR32(&anc->photo_heap_oom, 1u);
        __atomic_store_n(&anc->photo_replay_enabled, 0u, __ATOMIC_RELEASE);
        z8_diag_ev(Z8_DIAG_EV_HEAP_FAIL, 2u, alloc_bytes, 0u, 0u);
        return 0;
    }

    uintptr_t aligned = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
    diag_zero((void *)aligned, Z8_DIAG_PHOTO_HEAP_BYTES);

    uint64_t b1_va  = (uint64_t)aligned;
    uint64_t l4_va  = b1_va + Z8_DIAG_AFX_CAP * (uint64_t)sizeof(Z8DiagAfxB1);
    uint64_t trk_va = l4_va + Z8_DIAG_AFX_CAP * (uint64_t)sizeof(Z8DiagAfxL4);
    uint64_t mrk_va = trk_va + Z8_DIAG_TRK_CAP * (uint64_t)sizeof(Z8DiagTrkFrame);

    WR64(&anc->photo_heap_raw_va, (uint64_t)(uintptr_t)raw);
    __atomic_store_n(&anc->trk_va, trk_va, __ATOMIC_RELEASE);
    __atomic_store_n(&anc->mrk_va, mrk_va, __ATOMIC_RELEASE);
    __atomic_store_n(&anc->afx_b1_va, b1_va, __ATOMIC_RELEASE);
    __atomic_store_n(&anc->afx_l4_va, l4_va, __ATOMIC_RELEASE);
    __atomic_store_n(&anc->photo_heap_ready, 1u, __ATOMIC_RELEASE);
    return 1;
}

static Z8_DIAG_SEC_P2_R Z8_DIAG_NOINLINE void diag_p2_arm_l2t1(volatile Z8DiagAnchor *anc) {
    volatile z8_l2_ring_trace_t *l2t = diag_p2_l2t1();
    if (!l2t) return;
    uint32_t l2_mag   = __atomic_load_n(&l2t->hdr.magic, __ATOMIC_ACQUIRE);
    uint32_t l2_armed = __atomic_load_n(&l2t->hdr.armed, __ATOMIC_ACQUIRE);
    uint32_t l2_mode  = __atomic_load_n(&l2t->hdr.mode, __ATOMIC_ACQUIRE);
    int l2_oneshot    = (l2_mag == Z8_L2_TRACE_MAGIC && l2_armed != 0u &&
                         l2_mode == (uint32_t)Z8_L2T_MODE_ONESHOT_FREEZE) ? 1 : 0;
    if (l2_oneshot) {
        WR32(&anc->snap_req_suspended, 1u);
    } else if (!l2_armed || l2_mag != Z8_L2_TRACE_MAGIC) {
        diag_zero((void *)&l2t->hdr, (uint32_t)sizeof(z8_l2_trace_hdr_t));
        l2t->hdr.version           = Z8_L2_TRACE_VERSION;
        l2t->hdr.mode              = (uint32_t)Z8_L2T_MODE_ROLLING_RING;
        l2t->hdr.wait_subject      = 0u;
        l2t->hdr.stride            = 1u;
        l2t->hdr.max_frames        = Z8_L2_TRACE_MAX_FRAMES;
        l2t->hdr.last_written_slot = 0xFFFFFFFFu;
        l2t->hdr.state             = (uint32_t)Z8_L2T_STATE_RECORDING;
        __atomic_store_n(&l2t->hdr.magic, Z8_L2_TRACE_MAGIC, __ATOMIC_RELEASE);
        __atomic_store_n(&l2t->hdr.armed, 1u, __ATOMIC_RELEASE);
        WR32(&anc->l2t1_last_consumed, 0u);
        __atomic_store_n(&anc->diag_owns_l2t1, 1u, __ATOMIC_RELEASE);
    }
}

static Z8_DIAG_SEC_P2_H Z8_DIAG_NOINLINE void diag_p2_sync_rings(volatile Z8DiagAnchor *anc) {
    if (!anc) return;
    int want = (!diag_is_bypass(0) &&
                __atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_ACQUIRE)) ? 1 : 0;
    if (!want) {
        diag_p2_disarm_owned(anc);
        return;
    }
    if (!z8_diag_init_photo_heap()) return;

    /* Check SNAP*.REQ / Slot 13 availability before touching AFT1 @ 0x0A0166C000 */
    const volatile void *hub = diag_blk_ok(BLK_AIH1);
    int snap_busy = !diag_p2_slot13_unused();
    if (hub) {
        if (RD32(hub, OFF_AIH_SNAP_STATE) != 0u || RD32(hub, OFF_AIH_SNAP_PEND_MODEL) != 0u) {
            snap_busy = 1;
        }
    }

    volatile Z8AfB1State *afb1 = (volatile Z8AfB1State *)diag_blk_raw(BLK_AFB1);
    volatile z8_aft1_ring_t *aft1 = diag_p2_aft1();
    int aft_oneshot = (aft1 &&
                       __atomic_load_n(&aft1->hdr.magic, __ATOMIC_ACQUIRE) == Z8_AFT1_MAGIC &&
                       __atomic_load_n(&aft1->hdr.armed, __ATOMIC_ACQUIRE) != 0u &&
                       __atomic_load_n(&aft1->hdr.mode, __ATOMIC_ACQUIRE) == 0u) ? 1 : 0;

    if (snap_busy || aft_oneshot) {
        WR32(&anc->snap_req_suspended, 1u);
        if (snap_busy && diag_xchg_u32(&anc->diag_owns_aft1, 0u)) {
            if (afb1) __atomic_store_n(&afb1->trace_armed, 0u, __ATOMIC_RELEASE);
        }
    } else {
        WR32(&anc->snap_req_suspended, 0u);
        if (afb1 && aft1 && __atomic_load_n(&afb1->trace_armed, __ATOMIC_ACQUIRE) == 0u) {
            diag_zero((void *)&aft1->hdr, (uint32_t)sizeof(z8_aft1_hdr_t));
            aft1->hdr.version    = Z8_AFT1_VERSION;
            aft1->hdr.mode       = 1u; /* Rolling ring */
            aft1->hdr.stride     = 1u;
            aft1->hdr.max_frames = Z8_AFT1_MAX_FRAMES;
            aft1->hdr.state      = (uint32_t)Z8_AFT1_ARMED;
            __atomic_store_n(&aft1->hdr.magic, Z8_AFT1_MAGIC, __ATOMIC_RELEASE);
            WR64(&afb1->trace_buf_va, (uint64_t)(uintptr_t)aft1);
            WR32(&afb1->trace_buf_bytes, (uint32_t)sizeof(z8_aft1_ring_t));
            __atomic_store_n(&aft1->hdr.armed, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&afb1->trace_armed, 1u, __ATOMIC_RELEASE);
            WR32(&anc->aft1_last_consumed, 0u);
            __atomic_store_n(&anc->diag_owns_aft1, 1u, __ATOMIC_RELEASE);
        }
    }
    diag_p2_arm_l2t1(anc);
}

Z8_DIAG_SEC_P2_L void z8_diag_fill_phrp_tlv(Z8DiagTlvPhrp *out) {
    if (!out) return;
    diag_zero(out, (uint32_t)sizeof(*out));
    const volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc) return;
    out->photo_replay_enabled = __atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_ACQUIRE);
    out->photo_heap_ready     = __atomic_load_n(&anc->photo_heap_ready, __ATOMIC_ACQUIRE);
    out->photo_heap_oom       = RD_A32(&anc->photo_heap_oom);
    out->snap_req_suspended   = RD_A32(&anc->snap_req_suspended);
    out->trk_merged_total     = RD_A32(&anc->trk_merged_total);
    out->trk_gap_events       = RD_A32(&anc->trk_gap_events);
    out->mrk_shots_total      = RD_A32(&anc->mrk_shots_total);
    out->mrk_flushed_total    = RD_A32(&anc->mrk_flushed_total);
    out->mrk_lost_total       = RD_A32(&anc->mrk_lost_total);
    out->trk_lost_total       = RD_A32(&anc->trk_lost_total);
    out->e1_press_cnt         = RD_A32(&anc->e1_press_cnt);
    out->e1_resize_cnt        = RD_A32(&anc->e1_resize_cnt);
    out->e1_open_cnt          = RD_A32(&anc->e1_open_cnt);
    out->e1_paired_files      = RD_A32(&anc->e1_paired_files);
    out->e1_unpaired_opens    = RD_A32(&anc->e1_unpaired_opens);
    out->shots_file_gen_slot  = (RD_A32(&anc->shots_file_gen) << 8u) |
                                (RD_A32(&anc->shots_active_slot) & 0xFFu);
}

/* ============================================================================
 * P2.3 O(1) Shutter Press, Photo Resize & Strict file_id Pairing Hooks
 * ============================================================================ */

static Z8_DIAG_SEC_P2_P Z8_DIAG_NOINLINE uint32_t diag_p2_latest_fid(const volatile Z8DiagAnchor *anc) {
    const volatile Z8AfB1State *afb1 = (const volatile Z8AfB1State *)diag_blk_raw(BLK_AFB1);
    uint32_t fid = (afb1 && RD32(afb1, 0u) == Z8_AF_B1_MAGIC) ? RD32(afb1, offsetof(Z8AfB1State, last_frame_id)) : 0u;
    return fid ? fid : RD_A32(&anc->trk_last_fid);
}

Z8_DIAG_SEC_P2_L void z8_diag_on_photo_press(void) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || diag_is_bypass(1) || !__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE)) return;
    (void)diag_inc_u32(&anc->e1_press_cnt);
    uint64_t now = diag_now_us();
    WR64(&anc->last_shutter_act_us, now);
    WR32(&anc->last_press_fid, diag_p2_latest_fid(anc));
    WR32(&anc->last_press_ts_ms, diag_p2_uptime_ms(anc, now));
    WR32(&anc->press_pending_fb, 1u);
}

static Z8_DIAG_SEC_P2_O Z8_DIAG_NOINLINE Z8DiagShotMark *diag_p2_alloc_mrk(
    volatile Z8DiagAnchor *anc, Z8DiagShotMark *mrk,
    uint32_t ts_ms, uint32_t fid, uint8_t init_iflg) {
    uint32_t head = RD_A32(&anc->mrk_head);
    uint32_t cur  = RD_A32(&anc->mrk_flush_cursor);
    if (head - cur >= Z8_DIAG_MRK_CAP) {
        WR32(&anc->mrk_flush_cursor, head - Z8_DIAG_MRK_CAP + 1u);
        WR32(&anc->mrk_lost_total, RD_A32(&anc->mrk_lost_total) + 1u);
        init_iflg |= Z8_DIAG_SHI_MARK_LOST;
    }
    Z8DiagShotMark *m = &mrk[head & (Z8_DIAG_MRK_CAP - 1u)];
    diag_zero(m, (uint32_t)sizeof(*m));
    uint32_t sseq       = RD_A32(&anc->mrk_seq_next) + 1u;
    WR32(&anc->mrk_seq_next, sseq);
    m->shot_seq         = sseq;
    m->shot_ts_ms       = ts_ms;
    m->frame_id         = fid;
    m->af_area_low8     = diag_p2_af_area_low8();
    m->integrity_flags  = init_iflg;
    WR32(&anc->mrk_head, head + 1u);
    WR32(&anc->mrk_shots_total, RD_A32(&anc->mrk_shots_total) + 1u);
    return m;
}

Z8_DIAG_SEC_P2_F void z8_diag_on_photo_resize(uint32_t quality, uint32_t container,
                                              const void *fs_cfg_opt, int fs_active, int want_lut) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || diag_is_bypass(1) || !__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE)) return;
    (void)diag_inc_u32(&anc->e1_resize_cnt);
    uint64_t now = diag_now_us();
    WR64(&anc->last_shutter_act_us, now);
    WR32(&anc->press_pending_fb, 0u);

    if (!__atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&anc->photo_heap_ready, __ATOMIC_ACQUIRE)) return;
    Z8DiagShotMark *mrk = (Z8DiagShotMark *)(uintptr_t)__atomic_load_n(&anc->mrk_va, __ATOMIC_ACQUIRE);
    if (!mrk) return;

    uint32_t kw[11];
    diag_p2_read_keymgr(kw);
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    uint32_t focus_m  = (h && h->focus_mode_ptr)   ? *h->focus_mode_ptr   : 0u;
    uint32_t in_foc   = (h && h->af_in_focus_ptr)  ? *h->af_in_focus_ptr  : 0u;
    uint32_t c64_pc   = (h && h->c64_photo_pc_ptr) ? *h->c64_photo_pc_ptr : 0u;
#else
    uint32_t focus_m  = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_FOCUS_MODE;
    uint32_t in_foc   = *(const volatile uint8_t  *)(uintptr_t)DIAG_VA_AF_IN_FOCUS;
    uint32_t c64_pc   = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_C64_PHOTO_PC;
#endif
    uint8_t sflg = (uint8_t)((in_foc ? 1u : 0u) |
                             ((kw[0] & UINT32_C(0x80000000)) ? 2u : 0u) |
                             ((kw[0] & UINT32_C(0x40000000)) ? 4u : 0u));

    const Z8FilmSimConfig *fsc = (const Z8FilmSimConfig *)fs_cfg_opt;
    uint8_t hdf_pk = 0u, grn_pk = 0u, fstyle = 0u;
    uint8_t rflg = (uint8_t)((fs_active ? 1u : 0u) | (want_lut ? 2u : 0u));
    if (fsc && fs_active) {
        fstyle = fsc->film_style;
        hdf_pk = (uint8_t)(((fsc->hdf_style & 0xFu) << 4u) | (fsc->hdf_level & 0xFu));
        grn_pk = (uint8_t)(((fsc->zf_size & 0x3u) << 6u) | (fsc->zf_intensity & 0x3Fu));
        if (fsc->raw_apply) rflg |= (1u << 2u);
        if (fsc->xm6_mode)  rflg |= (1u << 5u);
    }

    uint32_t ts_ms = diag_p2_uptime_ms(anc, now);
    uint32_t fid   = diag_p2_latest_fid(anc);
    uint8_t  fsubj = (uint8_t)((focus_m & 0xFu) | ((diag_p2_subj_mode() & 0xFu) << 4u));

    if (!diag_mrk_lock(anc)) return;
    Z8DiagShotMark *m   = diag_p2_alloc_mrk(anc, mrk, ts_ms, fid, 0u);
    m->quality_cont     = (uint8_t)((quality & 0xFu) | ((container & 0xFu) << 4u));
    m->focus_subj       = fsubj;
    m->shutter_flags    = sflg;
    m->c64_slot         = (uint8_t)(c64_pc & 0xFFu);
    m->hdf_pack         = hdf_pk;
    m->grain_pack       = grn_pk;
    m->recipe_flags     = rflg;
    m->film_style       = fstyle;
    m->mrk_state        = 1u; /* AWAIT_FILE */
    WR32(&anc->mrk_last_resize_idx, m->shot_seq);
    diag_mrk_unlock(anc);
}

static Z8_DIAG_SEC_P2_I Z8_DIAG_NOINLINE int diag_p2_parse_still_path(const char *path, uint32_t path_len,
                                                     uint8_t *mask_out, char stem_out[12]) {
    if (!path || path_len < 6u) return 0;
    if (path_len > 63u) path_len = 63u;
    uint32_t n = 0u;
    while (n < path_len && path[n]) n++;
    if (n < 5u || path[n - 4u] != '.') return 0;

    uint32_t ext = ((uint32_t)(uint8_t)path[n - 3u] & ~0x20u) |
                   (((uint32_t)(uint8_t)path[n - 2u] & ~0x20u) << 8u) |
                   (((uint32_t)(uint8_t)path[n - 1u] & ~0x20u) << 16u);
    uint8_t fm = 0u;
    if (ext == UINT32_C(0x47504A) || ext == UINT32_C(0x45504A)) fm = Z8_DIAG_SHF_JPG;      /* JPG/JPE */
    else if (ext == UINT32_C(0x46454E))                          fm = Z8_DIAG_SHF_NEF;      /* NEF */
    else if (ext == UINT32_C(0x464948))                          fm = Z8_DIAG_SHF_HIF;      /* HIF */
    else return 0;

    char d0 = (char)(path[0] & ~0x20u);
    if (d0 == 'A') fm |= Z8_DIAG_SHF_CARD_A;
    else if (d0 == 'B') fm |= Z8_DIAG_SHF_CARD_B;

    /* Extract basename stem only (privacy §4.6) */
    uint32_t st = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (path[i] == '\\' || path[i] == '/') st = i + 1u;
    }
    uint32_t ed = n - 4u;
    uint32_t sl = (ed > st) ? (ed - st) : 0u;
    if (sl > 11u) sl = 11u;
    for (uint32_t k = 0u; k < 12u; ++k) stem_out[k] = (k < sl) ? path[st + k] : '\0';
    *mask_out = fm;
    return 1;
}

static Z8_DIAG_SEC_P2_O Z8_DIAG_NOINLINE int diag_p2_stem_eq(const char a[12], const char b[12]) {
    if (!a[0] || !b[0]) return 0;
    for (uint32_t i = 0u; i < 12u; ++i) {
        if (a[i] != b[i]) return 0;
        if (!a[i]) return 1;
    }
    return 1;
}

Z8_DIAG_SEC_P2_J void z8_diag_on_photo_mp02_attached(uint32_t file_id, const char *path) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || !__atomic_load_n(&anc->photo_heap_ready, __ATOMIC_ACQUIRE)) return;
    Z8DiagShotMark *mrk = (Z8DiagShotMark *)(uintptr_t)__atomic_load_n(&anc->mrk_va, __ATOMIC_ACQUIRE);
    if (!mrk) return;
    uint8_t fm = 0u;
    char stem[12];
    int has_stem = path ? diag_p2_parse_still_path(path, 48u, &fm, stem) : 0;
    if (!diag_mrk_lock(anc)) return;
    uint32_t head = RD_A32(&anc->mrk_head);
    uint32_t lo = (head > 64u) ? (head - 64u) : 0u;
    uint32_t norm_id = file_id & UINT32_C(0x0FFFFFFF);
    for (uint32_t i = head; i > lo; --i) {
        Z8DiagShotMark *m = &mrk[(i - 1u) & (Z8_DIAG_MRK_CAP - 1u)];
        if ((norm_id && ((m->file_id & UINT32_C(0x0FFFFFFF)) == norm_id ||
                         (m->file_id_alt & UINT32_C(0x0FFFFFFF)) == norm_id)) ||
            (has_stem && diag_p2_stem_eq(m->dcf_stem, stem))) {
            m->file_mask |= Z8_DIAG_SHF_MP02;
            m->recipe_flags |= (1u << 3u) | (1u << 4u);
            break;
        }
    }
    diag_mrk_unlock(anc);
}

static Z8_DIAG_SEC_P2_O Z8_DIAG_NOINLINE void diag_p2_record_unpaired(
    volatile Z8DiagAnchor *anc, Z8DiagShotMark *mrk,
    uint32_t file_id, uint32_t now_ms, uint8_t fmask, const char stem[12]) {
    WR32(&anc->e1_unpaired_opens, RD_A32(&anc->e1_unpaired_opens) + 1u);
    uint8_t iflg = Z8_DIAG_SHI_UNPAIRED_OPEN;
    if (RD_A32(&anc->press_pending_fb)) {
        iflg |= Z8_DIAG_SHI_PRESS_FALLBACK;
        WR32(&anc->press_pending_fb, 0u);
    }
    Z8DiagShotMark *m = diag_p2_alloc_mrk(anc, mrk, now_ms, diag_p2_latest_fid(anc), iflg);
    m->file_id        = file_id;
    diag_copy(m->dcf_stem, stem, 12u);
    m->file_mask      = fmask;
    m->mrk_state      = 2u; /* READY */
}

Z8_DIAG_SEC_P2_E void z8_diag_on_photo_file_open_ex(uint32_t file_id, const char *path,
                                                    uint32_t path_len, uint64_t now_us) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || diag_is_bypass(1) || !__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE)) return;

    uint8_t fmask = 0u;
    char stem[12];
    if (!diag_p2_parse_still_path(path, path_len, &fmask, stem)) return;

    (void)diag_inc_u32(&anc->e1_open_cnt);
    WR64(&anc->last_shutter_act_us, now_us);

    if (!__atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&anc->photo_heap_ready, __ATOMIC_ACQUIRE)) return;
    Z8DiagShotMark *mrk = (Z8DiagShotMark *)(uintptr_t)__atomic_load_n(&anc->mrk_va, __ATOMIC_ACQUIRE);
    if (!mrk) return;

    uint32_t now_ms = diag_p2_uptime_ms(anc, now_us);

    if (!diag_mrk_lock(anc)) return;
    uint32_t head = RD_A32(&anc->mrk_head);
    uint32_t lo   = RD_A32(&anc->mrk_flush_cursor);
    if (head > lo + Z8_DIAG_MRK_CAP) lo = head - Z8_DIAG_MRK_CAP;
    uint32_t scan_lo = (head > 128u) ? (head - 128u) : 0u;
    if (scan_lo < lo) scan_lo = lo;

    uint32_t norm_new = file_id & UINT32_C(0x0FFFFFFF);
    uint32_t base_new = norm_new & UINT32_C(0x0FFFFFE0);
    Z8DiagShotMark *hit = NULL, *stem_hit = NULL;
    /* Priority 1 (slot-normalized file_id: Nikon sets bit 29 0x20000000 for Slot B)
     * & Priority 2 (same-exposure bits[27:5] or norm_diff<=4 with matching stem / cross-slot B<->A) */
    for (uint32_t i = head; i > scan_lo; --i) {
        Z8DiagShotMark *m = &mrk[(i - 1u) & (Z8_DIAG_MRK_CAP - 1u)];
        if (m->mrk_state == 0u || m->mrk_state == 3u || m->file_id == 0u) continue;
        uint32_t norm_old = m->file_id & UINT32_C(0x0FFFFFFF);
        uint32_t norm_alt = m->file_id_alt & UINT32_C(0x0FFFFFFF);
        if (norm_new != 0u && (norm_old == norm_new || (norm_alt != 0u && norm_alt == norm_new))) {
            hit = m;
            break;
        }
        if (!stem_hit) {
            uint32_t dt = (now_ms >= m->shot_ts_ms) ? (now_ms - m->shot_ts_ms) : (m->shot_ts_ms - now_ms);
            if (dt <= 2500u) {
                uint32_t norm_diff = (norm_new >= norm_old) ? (norm_new - norm_old) : (norm_old - norm_new);
                int same_stem = diag_p2_stem_eq(m->dcf_stem, stem);
                int same_base = (base_new != 0u && base_new == (norm_old & UINT32_C(0x0FFFFFE0)));
                int cross_slot = (((file_id ^ m->file_id) & UINT32_C(0x20000000)) != 0u);
                if ((same_stem && (same_base || norm_diff <= 4u)) ||
                    (cross_slot && same_base && dt <= 500u)) {
                    stem_hit = m;
                }
            }
        }
    }
    if (!hit) hit = stem_hit;
    /* Priority 3: FIFO bind to oldest AWAIT_FILE entry within valid capture window */
    if (!hit) {
        for (uint32_t i = lo; i < head; ++i) {
            Z8DiagShotMark *m = &mrk[i & (Z8_DIAG_MRK_CAP - 1u)];
            if (m->mrk_state != 1u || m->file_id != 0u) continue;
            if (now_ms + 50u >= m->shot_ts_ms &&
                (now_ms >= m->shot_ts_ms ? (now_ms - m->shot_ts_ms) : 0u) <= 5000u) {
                hit = m;
                break;
            }
        }
    }

    if (hit) {
        hit->file_mask |= fmask;
        if (hit->file_id == 0u) {
            hit->file_id = file_id;
            diag_copy(hit->dcf_stem, stem, 12u);
            uint32_t dt = (now_ms >= hit->shot_ts_ms) ? (now_ms - hit->shot_ts_ms) : 0u;
            hit->open_dt_ms = (dt > 65535u) ? 65535u : (uint16_t)dt;
            hit->mrk_state  = 2u; /* READY */
        } else if (file_id != 0u && hit->file_id != file_id && hit->file_id_alt == 0u) {
            hit->file_id_alt = file_id;
        }
        WR32(&anc->e1_paired_files, RD_A32(&anc->e1_paired_files) + 1u);
    } else {
        diag_p2_record_unpaired(anc, mrk, file_id, now_ms, fmask, stem);
    }
    diag_mrk_unlock(anc);
}

Z8_DIAG_SEC_P2_L void z8_diag_on_photo_dcf_activity(void) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || diag_is_bypass(1) || !__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE)) return;
    WR64(&anc->last_shutter_act_us, diag_now_us());
}

Z8_DIAG_SEC_P2_J void z8_diag_on_photo_file_open(const void *file) {
    if (!file) return;
    const uint8_t *p = (const uint8_t *)file;
    uint32_t n = *(const uint32_t *)(p + 0x94u);
    if (!n || n >= 64u || p[0x74u + n] != 0u) return;
    uint32_t id = *(const uint32_t *)(p + 0x28u);
    z8_diag_on_photo_file_open_ex(id, (const char *)(p + 0x74u), n, diag_now_us());
}

/* ============================================================================
 * P2.4 CPU2 ~200 ms Tear-Free Merger (L2T1 + AFT1 + AFX_B1 + AFX_L4 -> TRK)
 * ============================================================================ */

static Z8_DIAG_SEC_P2_P Z8_DIAG_NOINLINE int diag_p2_read_l2_slot(const volatile z8_l2_ring_trace_t *l2t,
                                                  uint32_t seq, uint32_t cap,
                                                  z8_l2_trace_frame_t *out) {
    const volatile uint32_t *sw = (const volatile uint32_t *)(const volatile void *)&l2t->frames[(seq - 1u) % cap];
    uint32_t *dw = (uint32_t *)(void *)out;
    for (uint32_t k = 0u; k < (uint32_t)(sizeof(*out) / 4u); ++k) {
        dw[k] = __atomic_load_n(&sw[k], __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t w1 = __atomic_load_n(&l2t->hdr.frames_written, __ATOMIC_ACQUIRE);
    return ((w1 - seq) < cap && __atomic_load_n(&sw[0], __ATOMIC_RELAXED) == dw[0] && out->frame_id != 0u) ? 1 : 0;
}

static Z8_DIAG_SEC_P2_A Z8_DIAG_NOINLINE int diag_p2_read_aft_slot(const volatile z8_aft1_ring_t *r,
                                                  uint32_t seq, uint32_t cap,
                                                  z8_aft1_frame_t *out) {
    uint32_t w0 = __atomic_load_n(&r->hdr.frames_written, __ATOMIC_ACQUIRE);
    if (seq == 0u || seq > w0 || (w0 - seq) >= cap) return 0;
    const volatile uint32_t *sw = (const volatile uint32_t *)(const volatile void *)&r->frames[(seq - 1u) % cap];
    uint32_t *dw = (uint32_t *)(void *)out;
    for (uint32_t k = 0u; k < (uint32_t)(sizeof(*out) / 4u); ++k) {
        dw[k] = __atomic_load_n(&sw[k], __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t w1 = __atomic_load_n(&r->hdr.frames_written, __ATOMIC_ACQUIRE);
    if ((w1 - seq) >= cap || __atomic_load_n(&sw[0], __ATOMIC_RELAXED) != dw[0]) return 0;
    return (out->frame_id != 0u) ? 1 : 0;
}

static Z8_DIAG_SEC_P2_A Z8_DIAG_NOINLINE int diag_p2_find_l2_by_fid(const volatile z8_l2_ring_trace_t *l2t,
                                                   uint32_t fid, z8_l2_trace_frame_t *out) {
    if (!l2t || !fid) return 0;
    if (__atomic_load_n(&l2t->hdr.magic, __ATOMIC_ACQUIRE) != Z8_L2_TRACE_MAGIC) return 0;
    uint32_t cap = __atomic_load_n(&l2t->hdr.max_frames, __ATOMIC_ACQUIRE);
    if (cap == 0u || cap > Z8_L2_TRACE_MAX_FRAMES) cap = Z8_L2_TRACE_MAX_FRAMES;
    uint32_t w0 = __atomic_load_n(&l2t->hdr.frames_written, __ATOMIC_ACQUIRE);
    if (w0 == 0u) return 0;
    uint32_t lo = (w0 > cap) ? (w0 - cap + 1u) : 1u;
    for (uint32_t s = w0; s >= lo; --s) {
        const volatile uint32_t *sw = (const volatile uint32_t *)(const volatile void *)&l2t->frames[(s - 1u) % cap];
        if (__atomic_load_n(&sw[0], __ATOMIC_RELAXED) == fid &&
            diag_p2_read_l2_slot(l2t, s, cap, out) && out->frame_id == fid) {
            return 1;
        }
        if (s == lo) break;
    }
    return 0;
}

static Z8_DIAG_SEC_P2_N Z8_DIAG_NOINLINE int diag_p2_read_afx16(uint64_t ring_va, uint32_t fid, uint32_t out_w[4]) {
    if (!ring_va || !fid) return 0;
    const volatile uint32_t *sw =
        (const volatile uint32_t *)(uintptr_t)(ring_va + (uint64_t)(fid & (Z8_DIAG_AFX_CAP - 1u)) * 16u);
    uint32_t f1 = __atomic_load_n(&sw[0], __ATOMIC_ACQUIRE);
    if (f1 != fid) return 0;
    out_w[0] = f1;
    out_w[1] = __atomic_load_n(&sw[1], __ATOMIC_RELAXED);
    out_w[2] = __atomic_load_n(&sw[2], __ATOMIC_RELAXED);
    out_w[3] = __atomic_load_n(&sw[3], __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return (__atomic_load_n(&sw[0], __ATOMIC_ACQUIRE) == fid) ? 1 : 0;
}

static Z8_DIAG_SEC_P2_G Z8_DIAG_NOINLINE void diag_p2_assemble_l2_afx(
    const volatile Z8DiagAnchor *anc, const z8_l2_trace_frame_t *l2,
    uint32_t fid, int has_aft, Z8DiagTrkFrame *out, uint8_t *mask_io, uint8_t *tflg_io) {
    uint8_t mask = *mask_io, tflg = *tflg_io;
    if (l2) {
        mask |= Z8_DIAG_SRCV_L2T1;
        out->stock_gid  = l2->stock_pri_gid;
        out->final_gid  = l2->final_pri_gid;
        out->stock_part = l2->stock_pri_part;
        out->final_part = l2->final_pri_part;
        if (!has_aft) out->gyro_state = (uint8_t)(l2->gyro_state & 0xFFu);
        if (l2->cv_h_div2) out->cv_h = (uint16_t)((uint32_t)l2->cv_h_div2 << 1u);
        if (l2->pol_flags & Z8_L2T_PFLAG_POL_COAST_ACTIVE) tflg |= Z8_DIAG_TRKF_COAST_ACT;
        if (l2->pol_flags & Z8_L2T_PFLAG_POL_PAN_ACTIVE)   tflg |= Z8_DIAG_TRKF_PAN_ACT;
        if (l2->pol_flags & Z8_L2T_PFLAG_MANUAL_BYPASS)    tflg |= Z8_DIAG_TRKF_MANUAL_ACT;
        if (l2->pol_flags & Z8_L2T_PFLAG_VIP_BYPASS)       tflg |= Z8_DIAG_TRKF_VIP_BYPASS;

        uint32_t sc = (l2->subj_count <= Z8_L2_TRACE_MAX_SUBJ) ? l2->subj_count : Z8_L2_TRACE_MAX_SUBJ;
        const z8_l2_trace_subj_t *sp = NULL;
        for (uint32_t i = 0u; i < sc; ++i) {
            if (l2->subj[i].group_id == (int32_t)l2->final_pri_gid) { sp = &l2->subj[i]; break; }
        }
        if (!sp && sc > 0u) sp = &l2->subj[0];
        if (sp) {
            if (!has_aft) {
                out->pri_conf     = sp->confidence_score;
                out->pos_src_mode = (uint8_t)(sp->pos_size_src & 0x0Fu);
            }
            diag_copy(&out->det_cx, &sp->det_cx, 24u); /* det/trk/pred 12 x i16 contiguous */
            out->det_age = sp->det_age;
            out->trk_age = sp->trk_age;
        }
    }

    Z8DiagAfxB1 ab;
    if (diag_p2_read_afx16(__atomic_load_n(&anc->afx_b1_va, __ATOMIC_ACQUIRE), fid, (uint32_t *)(void *)&ab)) {
        mask |= Z8_DIAG_SRCV_AFX_B1;
        out->vip_id         = ab.vip_id;
        out->vip_score_q15  = ab.vip_score_q15;
        out->bird_c2_pack   = (uint8_t)((ab.bird_fsm_state & 0xFu) | ((ab.c2_kind & 0xFu) << 4u));
        out->c2_zoom_q8     = ab.c2_zoom_q8;
        out->c2_conf        = ab.c2_conf;
        out->b1_ext_flags16 |= (uint16_t)((uint32_t)ab.b1_ext_flags << 8u);
    }

    Z8DiagAfxL4 al;
    if (diag_p2_read_afx16(__atomic_load_n(&anc->afx_l4_va, __ATOMIC_ACQUIRE), fid, (uint32_t *)(void *)&al)) {
        mask |= Z8_DIAG_SRCV_AFX_L4;
        diag_copy(&out->l4_scx, &al.l4_scx, 8u);
        out->l4_sel_flags = (uint8_t)((al.l4_sel & 0xFu) | ((al.l4_flags & 0xFu) << 4u));
        if (al.l4_flags & (1u << 1u)) tflg |= Z8_DIAG_TRKF_B1_MUTATED;
        if (al.l4_flags & (1u << 3u)) tflg |= Z8_DIAG_TRKF_IN_FOCUS;
    }
    *mask_io = mask;
    *tflg_io = tflg;
}

static Z8_DIAG_SEC_P2_B Z8_DIAG_NOINLINE void diag_p2_assemble_trk(volatile Z8DiagAnchor *anc,
                                                  const z8_aft1_frame_t *aft,
                                                  const z8_l2_trace_frame_t *l2,
                                                  uint32_t fid, uint32_t uptime_ms,
                                                  int had_overrun,
                                                  int16_t hdr_cv_w, int16_t hdr_cv_h,
                                                  Z8DiagTrkFrame *out) {
    diag_zero(out, (uint32_t)sizeof(*out));
    out->frame_id     = fid;
    out->uptime_ms    = uptime_ms;
    out->subj_mode    = diag_p2_subj_mode();
    out->af_area_low8 = diag_p2_af_area_low8();
    out->stock_gid    = -1;
    out->final_gid    = -1;
    out->stock_part   = -1;
    out->final_part   = -1;
    out->near_bin     = -1;
    out->far_bin      = -1;
    out->vip_id       = -1;
    out->cv_w         = (hdr_cv_w > 0) ? (uint16_t)hdr_cv_w : 384u;
    out->cv_h         = (hdr_cv_h > 0) ? (uint16_t)hdr_cv_h : 256u;

    uint8_t mask = 0u, tflg = 0u;
    uint32_t prev_fid = RD_A32(&anc->trk_last_fid);
    if (had_overrun || (prev_fid != 0u && fid > prev_fid + 1u)) {
        tflg |= Z8_DIAG_TRKF_TRACE_GAP;
        WR32(&anc->trk_gap_events, RD_A32(&anc->trk_gap_events) + 1u);
    }

    if (aft) {
        mask |= Z8_DIAG_SRCV_AFT1;
        out->gyro_state = (uint8_t)(aft->gyro_state & 0xFFu);
        out->final_gid  = (int16_t)aft->pri_gid;
        out->final_part = (aft->active_part_slot < 6u) ? (int8_t)aft->active_part_slot : (int8_t)-1;
        int32_t pc = aft->pri_conf;
        out->pri_conf   = (pc < -32768) ? -32768 : ((pc > 32767) ? 32767 : (int16_t)pc);
        diag_copy(&out->pre_cx, &aft->pre_cx, 16u); /* pre_cx..post_h contiguous */
        out->pos_src_mode = aft->pos_src_mode;
        out->bias_x_q8  = aft->bias_x_q8;
        out->bias_y_q8  = aft->bias_y_q8;
        out->b1_ext_flags16 = (uint16_t)aft->b1_flags;

        if (aft->af_in_focus) tflg |= Z8_DIAG_TRKF_IN_FOCUS;
        if (aft->manual_active) tflg |= Z8_DIAG_TRKF_MANUAL_ACT;
        if (aft->coast_active) tflg |= Z8_DIAG_TRKF_COAST_ACT;
        if (aft->b1_flags & (Z8_AFT1_FFLAG_PART_TIGHTENED | Z8_AFT1_FFLAG_DEPTH_SHRUNK |
                             Z8_AFT1_FFLAG_BIAS_CANCELLED | Z8_AFT1_FFLAG_COAST_REFRESHED |
                             Z8_AFT1_FFLAG_WAVE2_APPLIED)) {
            tflg |= Z8_DIAG_TRKF_B1_MUTATED;
        }
        if (aft->b1_flags & Z8_AFT1_FFLAG_DEPTH_SHRUNK) tflg |= Z8_DIAG_TRKF_DEPTH_SHRUNK;

        if (aft->near_bin >= 0 || aft->far_bin >= 0 || aft->depth_valid_cnt > 0u) {
            mask |= Z8_DIAG_SRCV_PDAF_DEPTH;
            out->near_bin       = aft->near_bin;
            out->far_bin        = aft->far_bin;
            out->bin_gap        = aft->bin_gap;
            out->depth_near_sat = (aft->depth_near_cnt > 255u) ? 255u : (uint8_t)aft->depth_near_cnt;
            out->depth_far_sat  = (aft->depth_far_cnt  > 255u) ? 255u : (uint8_t)aft->depth_far_cnt;
        }
    }

    diag_p2_assemble_l2_afx(anc, l2, fid, aft != NULL, out, &mask, &tflg);
    out->trk_flags      = tflg;
    out->src_valid_mask = mask;
}

static Z8_DIAG_SEC_P2_A Z8_DIAG_NOINLINE void diag_p2_push_trk(
    volatile Z8DiagAnchor *anc, Z8DiagTrkFrame *trk, uint32_t fid, const Z8DiagTrkFrame *f) {
    uint32_t th = RD_A32(&anc->trk_head);
    trk[th & (Z8_DIAG_TRK_CAP - 1u)] = *f;
    WR32(&anc->trk_head, th + 1u);
    WR32(&anc->trk_last_fid, fid);
    WR32(&anc->trk_merged_total, RD_A32(&anc->trk_merged_total) + 1u);
}

static Z8_DIAG_SEC_P2_I Z8_DIAG_NOINLINE uint32_t diag_p2_merge_l2_fallback(
    volatile Z8DiagAnchor *anc, Z8DiagTrkFrame *trk,
    const volatile z8_l2_ring_trace_t *l2t, uint64_t now_us) {
    uint32_t w = __atomic_load_n(&l2t->hdr.frames_written, __ATOMIC_ACQUIRE);
    uint32_t last_c = RD_A32(&anc->l2t1_last_consumed);
    if (w < last_c) last_c = 0u;
    if (w <= last_c) return 0u;
    uint32_t cap = __atomic_load_n(&l2t->hdr.max_frames, __ATOMIC_ACQUIRE);
    if (cap == 0u || cap > Z8_L2_TRACE_MAX_FRAMES) cap = Z8_L2_TRACE_MAX_FRAMES;
    int16_t cv_w = __atomic_load_n(&l2t->hdr.cv_w, __ATOMIC_RELAXED);
    int16_t cv_h = __atomic_load_n(&l2t->hdr.cv_h, __ATOMIC_RELAXED);
    uint32_t s0 = last_c + 1u, merged = 0u;
    int overrun = 0;
    if (w >= cap && s0 <= w - cap + 1u) { s0 = w - cap + 2u; overrun = 1; }
    uint32_t up_ms = diag_p2_uptime_ms(anc, now_us);
    for (uint32_t s = s0; s <= w; ++s) {
        z8_l2_trace_frame_t l2f;
        if (!diag_p2_read_l2_slot(l2t, s, cap, &l2f)) { overrun = 1; continue; }
        Z8DiagTrkFrame out;
        diag_p2_assemble_trk(anc, NULL, &l2f, l2f.frame_id, up_ms, overrun, cv_w, cv_h, &out);
        overrun = 0;
        diag_p2_push_trk(anc, trk, l2f.frame_id, &out);
        merged++;
    }
    WR32(&anc->l2t1_last_consumed, w);
    return merged;
}

Z8_DIAG_SEC_P2_A Z8_DIAG_NOINLINE uint32_t z8_diag_photo_merge_now(uint64_t now_us) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || !__atomic_load_n(&anc->photo_heap_ready, __ATOMIC_ACQUIRE)) return 0u;
    Z8DiagTrkFrame *trk = (Z8DiagTrkFrame *)(uintptr_t)__atomic_load_n(&anc->trk_va, __ATOMIC_ACQUIRE);
    if (!trk) return 0u;

    WR64(&anc->trk_merge_last_us, now_us ? now_us : 1u);

    const volatile z8_aft1_ring_t *aft1 = diag_p2_aft1();
    const volatile z8_l2_ring_trace_t *l2t = diag_p2_l2t1();
    uint32_t merged = 0u;

    if (aft1 && __atomic_load_n(&aft1->hdr.magic, __ATOMIC_ACQUIRE) == Z8_AFT1_MAGIC) {
        uint32_t w = __atomic_load_n(&aft1->hdr.frames_written, __ATOMIC_ACQUIRE);
        uint32_t last_c = RD_A32(&anc->aft1_last_consumed);
        if (w < last_c) last_c = 0u;
        if (w > last_c) {
            uint32_t cap = __atomic_load_n(&aft1->hdr.max_frames, __ATOMIC_ACQUIRE);
            if (cap == 0u || cap > Z8_AFT1_MAX_FRAMES) cap = Z8_AFT1_MAX_FRAMES;
            uint64_t start_us = __atomic_load_n(&aft1->hdr.start_ts_us, __ATOMIC_ACQUIRE);
            uint64_t end_us   = __atomic_load_n(&aft1->hdr.end_ts_us, __ATOMIC_ACQUIRE);
            int16_t  cv_w     = __atomic_load_n(&aft1->hdr.cv_w, __ATOMIC_RELAXED);
            int16_t  cv_h     = __atomic_load_n(&aft1->hdr.cv_h, __ATOMIC_RELAXED);
            uint32_t end_rel32 = (uint32_t)(end_us - start_us);

            uint32_t s0 = last_c + 1u;
            int overrun = 0;
            if (w >= cap && s0 <= w - cap + 1u) { s0 = w - cap + 2u; overrun = 1; }
            for (uint32_t s = s0; s <= w; ++s) {
                z8_aft1_frame_t af;
                if (!diag_p2_read_aft_slot(aft1, s, cap, &af)) { overrun = 1; continue; }
                uint32_t age_us = (uint32_t)(end_rel32 - af.ts_rel_us);
                uint64_t f_ts_us = (age_us <= UINT32_C(60000000) && end_us >= (uint64_t)age_us)
                                 ? (end_us - (uint64_t)age_us) : end_us;
                z8_l2_trace_frame_t l2f;
                int have_l2 = diag_p2_find_l2_by_fid(l2t, af.frame_id, &l2f);
                Z8DiagTrkFrame out;
                diag_p2_assemble_trk(anc, &af, have_l2 ? &l2f : NULL, af.frame_id,
                                     diag_p2_uptime_ms(anc, f_ts_us), overrun, cv_w, cv_h, &out);
                overrun = 0;
                diag_p2_push_trk(anc, trk, af.frame_id, &out);
                merged++;
            }
            WR32(&anc->aft1_last_consumed, w);
            if (l2t && __atomic_load_n(&l2t->hdr.magic, __ATOMIC_ACQUIRE) == Z8_L2_TRACE_MAGIC) {
                WR32(&anc->l2t1_last_consumed, __atomic_load_n(&l2t->hdr.frames_written, __ATOMIC_ACQUIRE));
            }
            return merged;
        }
    }

    if (l2t && __atomic_load_n(&l2t->hdr.magic, __ATOMIC_ACQUIRE) == Z8_L2_TRACE_MAGIC &&
        (!aft1 || __atomic_load_n(&aft1->hdr.armed, __ATOMIC_ACQUIRE) == 0u)) {
        return diag_p2_merge_l2_fallback(anc, trk, l2t, now_us);
    }
    return 0u;
}

/* ============================================================================
 * P2.5 Quiet-Window Gate + 4 x 1 MiB SHOTS_00..03.BIN Rotation + IEEE CRC32
 * ============================================================================ */

static Z8_DIAG_SEC_P2_Q Z8_DIAG_NOINLINE int diag_p2_is_quiet(const volatile Z8DiagAnchor *anc, uint64_t now_us) {
    if (diag_blk_u32(BLK_STBY, 0u) != 0u) return 0; /* Standby/shutdown quiesce active */
    uint32_t kw[11];
    diag_p2_read_keymgr(kw);
    if ((kw[0] & UINT32_C(0xC0000000)) != 0u) return 0; /* S1 or S2 held */
    uint64_t last_act = RD_A64(&anc->last_shutter_act_us);
    if (last_act && !diag_elapsed(now_us, last_act, DIAG_P2_QUIET_MS_US)) return 0;

#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (h && h->dcf_burst_active && h->dcf_burst_active(h->ctx, now_us, DIAG_P2_QUIET_MS)) return 0;
#else
    if (live_dcf_burst_active(now_us, DIAG_P2_QUIET_MS)) return 0;
#endif

    const volatile void *hda = diag_blk_ok(BLK_HDA1);
    if (hda) {
        if (RD32(hda, OFF_HDA_QUEUE_DEPTH) != 0u ||
            RD32(hda, OFF_HDA_XM6_INFLIGHT) != 0u ||
            RD32(hda, OFF_HDA_COMMIT_INFLIGHT) != 0u ||
            RD32(hda, OFF_HDA_DEFER_DEPTH) != 0u) {
            return 0;
        }
    }
#ifdef Z8_DIAG_HOST_TEST
    const volatile void *lrt = (diag_hops() && diag_hops()->live_rt) ? diag_hops()->live_rt : NULL;
#else
    const volatile void *lrt = (const volatile void *)live_ui_engine_get();
#endif
    if (lrt && RD32(lrt, 0u) == MAGIC_LAR1 && RD32(lrt, OFF_LR_WRITER_ACTIVE) != 0u) return 0;
    return 1;
}

static Z8_DIAG_SEC_P2_K Z8_DIAG_NOINLINE int diag_p2_append_file(const char *path, const uint8_t *buf,
                                                                 uint32_t bytes, int trunc_new,
                                                                 uint32_t *off_out) {
    uint32_t flg = trunc_new ? 0x301u : 0x109u; /* 0x301=CREAT|TRUNC|WRONLY, 0x109=CREAT|APPEND|WRONLY */
    int32_t fd = io_open(path, flg, 0x20u);
    if (fd < 0) return 0;
    if (off_out) {
        uint64_t pos = 0u;
        uint32_t ok = 0u;
#ifdef Z8_DIAG_HOST_TEST
        const Z8DiagHostOps *h = diag_hops();
        if (h && h->card_seek) ok = h->card_seek(h->ctx, fd, 0, 2u, &pos);
#else
        ok = ROM_CARD_SEEK(fd, 0, 2u, &pos);
#endif
        if (ok == 0u) { (void)io_close(fd); return 0; } /* Nikon 0x402DD8E8 returns non-zero on success */
        *off_out = (uint32_t)pos;
    }
    uint32_t off = 0u, err = 0u;
    while (off < bytes) {
        uint32_t chunk = bytes - off;
        if (chunk > 4096u) chunk = 4096u;
        uint32_t done = 0u, rc = 1u;
#ifdef Z8_DIAG_HOST_TEST
        const Z8DiagHostOps *h = diag_hops();
        if (h && h->card_write) rc = h->card_write(h->ctx, fd, buf + off, chunk, &done);
#else
        (void)ROM_DCACHE_CIVAC((void *)(uintptr_t)(buf + off), (chunk + 63u) & ~63u);
        rc = ROM_CARD_WRITE(fd, buf + off, chunk, &done, NULL);
#endif
        if (rc || done != chunk) { err = 1u; break; }
        off += done;
    }
    return (io_close(fd) == 0u && !err) ? 1 : 0;
}

static Z8_DIAG_SEC_P2_TXT Z8_DIAG_NOINLINE int diag_p2_rotate_shots_file(volatile Z8DiagAnchor *anc, char drv, uint8_t *io) {
    uint32_t slot = RD_A32(&anc->shots_inited) ? ((RD_A32(&anc->shots_active_slot) + 1u) & 3u) : 0u;
    uint32_t gen  = RD_A32(&anc->shots_file_gen) + 1u;

    Z8DiagShotsFileHdr *fh = (Z8DiagShotsFileHdr *)(void *)io;
    diag_zero(fh, (uint32_t)sizeof(*fh));
    fh->magic     = Z8_DIAG_SHOTS_FILE_MAGIC;
    fh->version   = Z8_DIAG_SHOTS_VER;
    fh->file_slot = (uint16_t)slot;
    fh->file_gen  = gen;
    fh->boot_seq  = RD_A32(&anc->boot_seq);
    fh->build_id  = diag_read_build_id();

    char path[32];
    io_mkdir_diag(path, drv);
    io_build_path(path, drv, k_p2.shots0);
    path[21] = (char)('0' + (slot & 3u)); /* X:\FWEXT\DIAG\SHOTS_0[0..3].BIN */
    if (!diag_p2_append_file(path, io, (uint32_t)sizeof(*fh), 1, NULL)) {
        WR32(&anc->shots_io_err, 0xE201u);
        return 0;
    }
    WR32(&anc->shots_active_slot, slot);
    WR32(&anc->shots_file_gen, gen);
    WR32(&anc->shots_file_off, (uint32_t)sizeof(*fh));
    WR32(&anc->shots_inited, 1u);
    /* Reset deduplication watermark so every rotated 1 MiB file is self-contained! */
    WR32(&anc->trk_last_flushed_seq, 0u);
    return 1;
}

static Z8_DIAG_SEC_P2_TXT Z8_DIAG_NOINLINE int diag_p2_write_shot_chunk(volatile Z8DiagAnchor *anc, char drv,
                                                     Z8DiagShotMark *m,
                                                     const Z8DiagTrkFrame *trk,
                                                     Z8DiagTrkFrame *anchor_out, int *has_anc_out) {
    uint8_t *io = (uint8_t *)(uintptr_t)RD_A64(&anc->io_buf_va);
    if (!io) return 0;

    uint32_t win_lo = (m->shot_ts_ms >= 1500u) ? (m->shot_ts_ms - 1500u) : 0u;
    uint32_t win_hi = m->shot_ts_ms + 500u;

    uint32_t th = RD_A32(&anc->trk_head);
    uint32_t avail_lo = (th > Z8_DIAG_TRK_CAP) ? (th - Z8_DIAG_TRK_CAP + 1u) : 1u;

    int has_win = 0, has_anc = 0, any_gap = 0;
    uint32_t win_s0 = 0u, win_s1 = 0u;
    uint32_t best_dist = UINT32_MAX;
    Z8DiagTrkFrame best_f;
    diag_zero(&best_f, (uint32_t)sizeof(best_f));

    if (th >= avail_lo) {
        /* Detect TRK ring wrap loss before quiet window */
        const Z8DiagTrkFrame *oldest = &trk[(avail_lo - 1u) & (Z8_DIAG_TRK_CAP - 1u)];
        if (avail_lo > 1u && oldest->uptime_ms > win_lo + 100u) {
            m->integrity_flags |= Z8_DIAG_SHI_TRACE_LOST;
            WR32(&anc->trk_lost_total, RD_A32(&anc->trk_lost_total) + 1u);
        }
        for (uint32_t s = avail_lo; s <= th; ++s) {
            const Z8DiagTrkFrame *f = &trk[(s - 1u) & (Z8_DIAG_TRK_CAP - 1u)];
            if (f->uptime_ms >= win_lo && f->uptime_ms <= win_hi) {
                if (!has_win) { win_s0 = s; has_win = 1; }
                win_s1 = s;
                if (f->trk_flags & Z8_DIAG_TRKF_TRACE_GAP) any_gap = 1;
            }
            /* Nearest frame to shot anchor (prefer exact frame_id match, else min time delta) */
            uint32_t d;
            if (m->frame_id && f->frame_id == m->frame_id) d = 0u;
            else d = 1u + ((f->uptime_ms >= m->shot_ts_ms) ? (f->uptime_ms - m->shot_ts_ms) : (m->shot_ts_ms - f->uptime_ms));
            if (d < best_dist) { best_dist = d; best_f = *f; has_anc = 1; }
        }
    }
    if (any_gap) m->integrity_flags |= Z8_DIAG_SHI_TRACE_GAP;
    if (anchor_out) *anchor_out = best_f;
    if (has_anc_out) *has_anc_out = has_anc;

    uint32_t last_fl = RD_A32(&anc->trk_last_flushed_seq);
    uint32_t wr_s0   = has_win ? ((last_fl >= win_s0) ? (last_fl + 1u) : win_s0) : 0u;
    uint32_t fcnt    = (has_win && win_s1 >= wr_s0) ? (win_s1 - wr_s0 + 1u) : 0u;
    if (fcnt > DIAG_P2_MAX_CHUNK_FRAMES) { wr_s0 = win_s1 - DIAG_P2_MAX_CHUNK_FRAMES + 1u; fcnt = DIAG_P2_MAX_CHUNK_FRAMES; }
    uint32_t chunk_bytes = (uint32_t)sizeof(Z8DiagShotChunkHdr) + fcnt * (uint32_t)sizeof(Z8DiagTrkFrame);

    if (!RD_A32(&anc->shots_inited) ||
        (RD_A32(&anc->shots_file_off) + chunk_bytes > Z8_DIAG_SHOTS_FILE_MAX_BYTES)) {
        if (!diag_p2_rotate_shots_file(anc, drv, io)) return 0;
        /* Recompute without dedup so rotated file starts self-contained */
        wr_s0 = win_s0;
        fcnt  = has_win ? (win_s1 - wr_s0 + 1u) : 0u;
        if (fcnt > DIAG_P2_MAX_CHUNK_FRAMES) { wr_s0 = win_s1 - DIAG_P2_MAX_CHUNK_FRAMES + 1u; fcnt = DIAG_P2_MAX_CHUNK_FRAMES; }
        chunk_bytes = (uint32_t)sizeof(Z8DiagShotChunkHdr) + fcnt * (uint32_t)sizeof(Z8DiagTrkFrame);
    }

    Z8DiagShotChunkHdr *ch = (Z8DiagShotChunkHdr *)(void *)io;
    diag_zero(ch, (uint32_t)sizeof(*ch));
    ch->magic           = Z8_DIAG_SHOTS_CHUNK_MAGIC;
    ch->version         = Z8_DIAG_SHOTS_VER;
    ch->frame_count     = (uint16_t)fcnt;
    ch->shot_seq        = m->shot_seq;
    ch->boot_seq        = RD_A32(&anc->boot_seq);
    ch->shot_ts_ms      = m->shot_ts_ms;
    ch->anchor_frame_id = m->frame_id;
    ch->window_lo_ms    = win_lo;
    ch->window_hi_ms    = win_hi;
    diag_copy(ch->dcf_stem, m->dcf_stem, 12u);
    ch->file_id         = m->file_id;
    ch->file_mask       = m->file_mask;
    ch->integrity_flags = m->integrity_flags;
    _Static_assert(offsetof(Z8DiagShotMark, film_style) - offsetof(Z8DiagShotMark, af_area_low8) == 7u,
                   "recipe_pack..film_style contiguous");
    _Static_assert(offsetof(Z8DiagShotChunkHdr, film_style) - offsetof(Z8DiagShotChunkHdr, recipe_pack) == 7u,
                   "chunk recipe_pack..film_style contiguous");
    diag_copy(ch->recipe_pack, &m->af_area_low8, 8u);
    ch->open_dt_ms      = m->open_dt_ms;

    Z8DiagTrkFrame *dst_f = (Z8DiagTrkFrame *)(void *)(io + sizeof(Z8DiagShotChunkHdr));
    for (uint32_t i = 0u; i < fcnt; ++i) {
        dst_f[i] = trk[(wr_s0 + i - 1u) & (Z8_DIAG_TRK_CAP - 1u)];
    }

    /* IEEE CRC32 over [+0x08..+0x3B] (52 B) concatenated with frame_count * 96 B frames */
    uint32_t crc = diag_crc32_upd(UINT32_C(0xFFFFFFFF), io + 0x08u, 52u);
    if (fcnt) crc = diag_crc32_upd(crc, io + sizeof(Z8DiagShotChunkHdr), fcnt * (uint32_t)sizeof(Z8DiagTrkFrame));
    ch->payload_crc32 = ~crc;

    uint32_t slot = RD_A32(&anc->shots_active_slot) & 3u;
    uint32_t chunk_off = RD_A32(&anc->shots_file_off);
    char path[32];
    io_build_path(path, drv, k_p2.shots0);
    path[21] = (char)('0' + slot);
    uint32_t actual_off = chunk_off;
    if (!diag_p2_append_file(path, io, chunk_bytes, 0, &actual_off)) {
        WR32(&anc->shots_io_err, 0xE202u);
        return 0;
    }
    if (actual_off >= (uint32_t)sizeof(Z8DiagShotsFileHdr)) chunk_off = actual_off;
    WR32(&anc->shots_file_off, chunk_off + chunk_bytes);
    if (has_win && win_s1 > last_fl) WR32(&anc->trk_last_flushed_seq, win_s1);

    m->shots_bin_slot = (uint16_t)slot;
    m->shots_bin_off  = chunk_off;
    m->trk_first_fid  = fcnt ? dst_f[0].frame_id : 0u;
    m->trk_last_fid   = fcnt ? dst_f[fcnt - 1u].frame_id : 0u;
    m->trk_frame_cnt  = (uint16_t)fcnt;
    return 1;
}

/* ============================================================================
 * P2.6 SHOT_IDX.CSV 40-Column Formatter & Cooperative Quiet-Window Flusher
 * ============================================================================ */

static Z8_DIAG_SEC_P2_Q Z8_DIAG_NOINLINE char *csv_c_i32(char *p, int32_t v) {
    *p++ = ',';
    if (v < 0) { *p++ = '-'; return sc_dec(p, 0u - (uint32_t)v); }
    return sc_dec(p, (uint32_t)v);
}

static Z8_DIAG_SEC_P2_Q Z8_DIAG_NOINLINE char *csv_append_tok(char *p, int *first, char sep, const char *s) {
    if (!*first) *p++ = sep;
    *first = 0;
    return sc_cp(p, s);
}

static Z8_DIAG_SEC_P2_D Z8_DIAG_NOINLINE char *diag_p2_csv_fmt_tail(char *p, const Z8DiagShotMark *m,
                                                                    const Z8DiagTrkFrame *af, int has_af) {
    Z8DiagTrkFrame zaf;
    if (!has_af) {
        diag_zero(&zaf, (uint32_t)sizeof(zaf));
        zaf.final_gid = -1; zaf.final_part = -1; zaf.near_bin = -1; zaf.far_bin = -1; zaf.vip_id = -1;
        af = &zaf;
    }
    p = csv_c_i32(p, (int32_t)m->file_id);
    p = csv_c_i32(p, (int32_t)m->open_dt_ms);
    p = csv_c_i32(p, (int32_t)m->frame_id);
    p = csv_c_i32(p, (int32_t)m->af_area_low8);
    p = csv_c_i32(p, (int32_t)(m->focus_subj & 0xFu));
    p = csv_c_i32(p, (int32_t)((m->focus_subj >> 4u) & 0xFu));
    p = csv_c_i32(p, has_af ? (int32_t)(af->trk_flags & 1u) : (int32_t)(m->shutter_flags & 1u));

    *p++ = ',';
    const char *tsrc = P2_TOK_NONE;
    if (has_af) {
        if (af->trk_flags & Z8_DIAG_TRKF_MANUAL_ACT)     tsrc = P2_TOK_MANUAL;
        else if (af->trk_flags & Z8_DIAG_TRKF_COAST_ACT) tsrc = P2_TOK_COAST;
        else if (af->pos_src_mode == 1u)                 tsrc = P2_TOK_DET;
        else if (af->pos_src_mode == 2u)                 tsrc = P2_TOK_PRED;
        else                                             tsrc = P2_TOK_TRK;
    }
    p = sc_cp(p, tsrc);

    p = csv_c_i32(p, af->final_gid);
    p = csv_c_i32(p, af->final_part);
    p = csv_c_i32(p, af->l4_scx);
    p = csv_c_i32(p, af->l4_scy);
    p = csv_c_i32(p, af->l4_sw);
    p = csv_c_i32(p, af->l4_sh);
    p = csv_c_i32(p, (int32_t)((af->l4_sel_flags >> 5u) & 1u));
    p = csv_c_i32(p, af->near_bin);
    p = csv_c_i32(p, af->far_bin);
    p = csv_c_i32(p, af->bin_gap);
    p = csv_c_i32(p, af->vip_id);
    p = csv_c_i32(p, af->vip_score_q15);
    p = csv_c_i32(p, (int32_t)(af->bird_c2_pack & 0xFu));
    p = csv_c_i32(p, (int32_t)(((uint32_t)af->c2_zoom_q8 * 100u + 128u) >> 8u));
    p = csv_c_i32(p, af->c2_conf);
    p = csv_c_i32(p, m->c64_slot);
    p = csv_c_i32(p, m->film_style);
    p = csv_c_i32(p, m->hdf_pack & 0xFu);
    p = csv_c_i32(p, m->grain_pack & 0x3Fu);
    p = csv_c_i32(p, (m->recipe_flags >> 1u) & 1u);
    p = csv_c_i32(p, (m->recipe_flags >> 2u) & 1u);
    p = csv_c_i32(p, (m->recipe_flags & (1u << 4u)) ? 2 : ((m->recipe_flags >> 3u) & 1));
    p = csv_c_i32(p, m->shots_bin_slot);
    p = csv_c_i32(p, (int32_t)m->shots_bin_off);
    p = csv_c_i32(p, m->trk_frame_cnt);
    return p;
}

static Z8_DIAG_SEC_P2_C Z8_DIAG_NOINLINE int diag_p2_append_csv_row(volatile Z8DiagAnchor *anc, char drv,
                                                   const Z8DiagShotMark *m,
                                                   const Z8DiagTrkFrame *af, int has_af) {
    uint8_t *io = (uint8_t *)(uintptr_t)RD_A64(&anc->io_buf_va);
    if (!io) return 0;

    char path[32];
    if (!RD_A32(&anc->csv_header_written)) {
        io_mkdir_diag(path, drv);
    }
    io_build_path(path, drv, k_p2.csv);

    if (!RD_A32(&anc->csv_header_written)) {
        int32_t rfd = io_open(path, 0u, 0x20u);
        if (rfd >= 0) {
            (void)io_close(rfd);
        } else {
            uint32_t hlen = (uint32_t)sizeof(k_p2.csv_hdr) - 1u;
            diag_copy(io, k_p2.csv_hdr, hlen);
            if (!diag_p2_append_file(path, io, hlen, 1, NULL)) {
                WR32(&anc->shots_io_err, 0xE203u);
                return 0;
            }
        }
        WR32(&anc->csv_header_written, 1u);
    }

    char *p = (char *)io;
    p = sc_dec(p, RD_A32(&anc->boot_seq));                         /* 1: boot_seq */
    p = csv_c_i32(p, (int32_t)m->shot_seq);                        /* 2: shot_seq */
    *p++ = ','; p = sc_dec(p, m->shot_ts_ms);                      /* 3: uptime_ms */
    *p++ = ','; p = sc_cp(p, m->dcf_stem[0] ? m->dcf_stem : P2_TOK_NONE); /* 4: dcf_stem */

    /* 5: files */
    *p++ = ',';
    {
        int first = 1;
        if (m->file_mask & Z8_DIAG_SHF_NEF)  p = csv_append_tok(p, &first, '+', P2_TOK_NEF);
        if (m->file_mask & Z8_DIAG_SHF_JPG)  p = csv_append_tok(p, &first, '+', P2_TOK_JPG);
        if (m->file_mask & Z8_DIAG_SHF_HIF)  p = csv_append_tok(p, &first, '+', P2_TOK_HIF);
        if (m->file_mask & Z8_DIAG_SHF_MP02) p = csv_append_tok(p, &first, '+', P2_TOK_MP02);
        if (first) p = sc_cp(p, P2_TOK_NONE);
    }

    /* 6: cards */
    *p++ = ',';
    {
        int first = 1;
        if (m->file_mask & Z8_DIAG_SHF_CARD_A) p = csv_append_tok(p, &first, '+', P2_TOK_A);
        if (m->file_mask & Z8_DIAG_SHF_CARD_B) p = csv_append_tok(p, &first, '+', P2_TOK_B);
        if (first) p = sc_cp(p, P2_TOK_NONE);
    }

    p = diag_p2_csv_fmt_tail(p, m, af, has_af);

    /* 40: status */
    *p++ = ',';
    if (m->integrity_flags == 0u) {
        p = sc_cp(p, P2_TOK_OK);
    } else {
        int first = 1;
        if (m->integrity_flags & Z8_DIAG_SHI_TRACE_GAP)      p = csv_append_tok(p, &first, '|', P2_TOK_TGAP);
        if (m->integrity_flags & Z8_DIAG_SHI_TRACE_LOST)     p = csv_append_tok(p, &first, '|', P2_TOK_TLOST);
        if (m->integrity_flags & Z8_DIAG_SHI_MARK_LOST)      p = csv_append_tok(p, &first, '|', P2_TOK_MLOST);
        if (m->integrity_flags & Z8_DIAG_SHI_PRESS_FALLBACK) p = csv_append_tok(p, &first, '|', P2_TOK_PFB);
        if (m->integrity_flags & Z8_DIAG_SHI_UNPAIRED_OPEN)  p = csv_append_tok(p, &first, '|', P2_TOK_UOPEN);
    }
    *p++ = '\n';

    uint32_t rlen = (uint32_t)(p - (char *)io);
    if (!diag_p2_append_file(path, io, rlen, 0, NULL)) {
        WR32(&anc->shots_io_err, 0xE204u);
        return 0;
    }
    return 1;
}

Z8_DIAG_SEC_P2_G Z8_DIAG_NOINLINE uint32_t z8_diag_photo_flush_now(char active_drv, uint64_t now_us) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || diag_is_bypass(0) ||
        !__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&anc->photo_heap_ready, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&anc->heap_ready, __ATOMIC_ACQUIRE)) return 0u;

    if (!diag_p2_is_quiet(anc, now_us)) return 0u;

    Z8DiagShotMark *mrk = (Z8DiagShotMark *)(uintptr_t)__atomic_load_n(&anc->mrk_va, __ATOMIC_ACQUIRE);
    const Z8DiagTrkFrame *trk = (const Z8DiagTrkFrame *)(uintptr_t)__atomic_load_n(&anc->trk_va, __ATOMIC_ACQUIRE);
    if (!mrk || !trk) return 0u;

    uint32_t now_ms = diag_p2_uptime_ms(anc, now_us);
    uint32_t flushed = 0u;
    int merged_tail = 0;

    for (uint32_t iter = 0u; iter < 2u; ++iter) {
        if (iter > 0u) {
            uint64_t t_chk = diag_now_us();
            if (t_chk < now_us) t_chk = now_us;
            if (!diag_p2_is_quiet(anc, t_chk)) break;
        }
        Z8DiagShotMark loc;
        uint32_t cur = 0u;
        int ready = 0;

        if (!diag_mrk_lock(anc)) break;
        cur = RD_A32(&anc->mrk_flush_cursor);
        if (cur < RD_A32(&anc->mrk_head)) {
            Z8DiagShotMark *m = &mrk[cur & (Z8_DIAG_MRK_CAP - 1u)];
            if (m->mrk_state == 3u || m->mrk_state == 0u) {
                WR32(&anc->mrk_flush_cursor, cur + 1u);
                diag_mrk_unlock(anc);
                continue;
            }
            if (now_ms >= m->shot_ts_ms + 500u) {
                if (m->mrk_state == 2u) {
                    loc = *m;
                    ready = 1;
                } else if (m->mrk_state == 1u && now_ms >= m->shot_ts_ms + 3000u) {
                    m->integrity_flags |= Z8_DIAG_SHI_PRESS_FALLBACK;
                    loc = *m;
                    ready = 1;
                }
            }
        }
        diag_mrk_unlock(anc);
        if (!ready) break;

        if (!merged_tail) {
            (void)z8_diag_photo_merge_now(now_us);
            merged_tail = 1;
        }

        Z8DiagTrkFrame anchor_f;
        int has_af = 0;
        if (!diag_p2_write_shot_chunk(anc, active_drv, &loc, trk, &anchor_f, &has_af)) break;
        if (!diag_p2_append_csv_row(anc, active_drv, &loc, &anchor_f, has_af)) break;

        if (diag_mrk_lock(anc)) {
            if (RD_A32(&anc->mrk_flush_cursor) == cur) {
                Z8DiagShotMark *m = &mrk[cur & (Z8_DIAG_MRK_CAP - 1u)];
                if (m->shot_seq == loc.shot_seq) {
                    m->shots_bin_slot = loc.shots_bin_slot;
                    m->shots_bin_off  = loc.shots_bin_off;
                    m->trk_first_fid  = loc.trk_first_fid;
                    m->trk_last_fid   = loc.trk_last_fid;
                    m->trk_frame_cnt  = loc.trk_frame_cnt;
                    m->integrity_flags = loc.integrity_flags;
                    m->mrk_state      = 3u; /* FLUSHED */
                }
                WR32(&anc->mrk_flush_cursor, cur + 1u);
            }
            WR32(&anc->mrk_flushed_total, RD_A32(&anc->mrk_flushed_total) + 1u);
            diag_mrk_unlock(anc);
        }
        flushed++;
    }
    return flushed;
}

static Z8_DIAG_SEC_P2_G void diag_p2_worker_step(volatile Z8DiagAnchor *anc, char active_drv, uint64_t now_us) {
    diag_p2_sync_rings(anc);
    if (!__atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&anc->photo_heap_ready, __ATOMIC_ACQUIRE)) return;

    uint64_t lm = RD_A64(&anc->trk_merge_last_us);
    if (!lm || diag_elapsed(now_us, lm, DIAG_P2_MERGE_INTERVAL_US)) {
        (void)z8_diag_photo_merge_now(now_us);
    }
    if (RD_A32(&anc->mrk_flush_cursor) < RD_A32(&anc->mrk_head)) {
        (void)z8_diag_photo_flush_now(active_drv, now_us);
    }
}
