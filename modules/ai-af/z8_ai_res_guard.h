/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.65 Concurrency Hardening) Unified Zero-LL/SC Resource Guard
 *
 * Single source of truth for cross-core / cross-subsystem exclusion across:
 *   - Async AI Hot-Loader (z8_ai_async_loader.c)
 *   - CPU1/CPU2 Face Re-ID, Live Enroll, Album Enroll (z8_faceprio_worker.c)
 *   - XM6 Core 2 Slot 35 Dispatch & Probe (z8_xm6_c2_probe.c)
 *   - XM6 Core 2 Slot 36 M1_Unified_384 & Slot 29 Reset (z8_m1_u384_arm64.c)
 *   - Hook B1 Wave 2 Mailbox Consumer (z8_hook_b1_af_roi.c)
 *
 * CRITICAL EXPEED 7 HARDWARE IRON LAW (Cortex-A53 ARMv8.0):
 *   - ZERO LL/SC instructions (ldxr/stxr/ldaxr/stlxr) and ZERO LSE (cas/ldadd/swp).
 *   - Strictly pure acquire/release/seq_cst loads & stores (ldar / stlr) + dmb ish / dsb sy.
 *   - ZERO writable .data/.bss in ROM on bare-metal (fixed boot-zeroed DRAM @ 0x0A1171D200, 256 B).
 *   - ZERO FP, ZERO SIMD, strict-alignment safe.
 */
#ifndef Z8_AI_RES_GUARD_H
#define Z8_AI_RES_GUARD_H

#include <stddef.h>
#include <stdint.h>
#include "z8_ai_hub_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed Zero-Collision Boot-Cleared DRAM Placement (Exact 256 B)
 *    Gap 0x0A1171D080..0x0A1171D7FF (after FPST @ CF80..D07F, before CVT1 @ D800).
 *    Beside it live burst-precapture (D080..D1FF, D3A0..D7FF) and bird-af (D380..D38F).
 * ============================================================================ */

#define Z8_AI_RES_GUARD_VA       UINT64_C(0x0A1171D200) /* Exact 256 B: 0xD200..0xD2FF */
#define Z8_AI_RES_GUARD_MAGIC    0x35344752u            /* 'RG45'                      */
#define Z8_AI_RES_GUARD_VERSION  1u

/* Fixed per-owner reader lease slots (disjoint writer per slot -> 0/30 lost-busy, 0 LL/SC!) */
typedef enum z8_ai_res_owner {
    Z8_AI_OWN_RESERVED_0  = 0u,
    Z8_AI_OWN_CPU1_FACE   = 1u, /* z8_faceprio_cpu1_worker_tick                         */
    Z8_AI_OWN_CPU1_ENROLL = 2u, /* z8_faceprio_enroll_tick                              */
    Z8_AI_OWN_CPU2_ALBUM  = 3u, /* pbf_infer / album playback enrollment                */
    Z8_AI_OWN_C2_DISPATCH = 4u, /* z8_xm6_c2_dispatch_neupro_registry                   */
    Z8_AI_OWN_C2_PROBE    = 5u, /* z8_xm6_c2_probe_run_once_if_armed / load_from_card   */
    Z8_AI_OWN_C2_M1       = 6u, /* pb_m1_on_submit / m1_run_diag_bootstrap / complete   */
    Z8_AI_OWN_CPU1_OWNED  = 7u, /* z8_faceprio_cpu1_worker_run_owned_frame              */
    Z8_AI_OWN_COUNT       = 8u
} z8_ai_res_owner_t;

/* Worker workspace Bakery lock participants (protects a1a_ws / scratch_32k / crop_buf_16k / rois) */
typedef enum z8_ai_ws_part {
    Z8_AI_WS_PART_RESERVED_0 = 0u,
    Z8_AI_WS_PART_FACE    = 1u,
    Z8_AI_WS_PART_ENROLL  = 2u,
    Z8_AI_WS_PART_ALBUM   = 3u,
    Z8_AI_WS_PART_OWNED   = 4u,
    Z8_AI_WS_PART_COUNT   = 5u
} z8_ai_ws_part_t;

/* Core 2 Slot 35 / bounce buffer Bakery lock participants */
typedef enum z8_ai_c2_part {
    Z8_AI_C2_PART_DISPATCH   = 0u,
    Z8_AI_C2_PART_PROBE_RUN  = 1u,
    Z8_AI_C2_PART_PROBE_LOAD = 2u,
    Z8_AI_C2_PART_M1         = 3u,
    Z8_AI_C2_PART_COUNT      = 4u
} z8_ai_c2_part_t;

/* One-time fp_worker_ctx_get() publication Bakery lock participants */
typedef enum z8_ai_ctx_part {
    Z8_AI_CTX_PART_FACE   = 0u,
    Z8_AI_CTX_PART_BIRD   = 1u,
    Z8_AI_CTX_PART_ENROLL = 2u,
    Z8_AI_CTX_PART_INIT   = 3u,
    Z8_AI_CTX_PART_COUNT  = 4u
} z8_ai_ctx_part_t;

/* Resource bitmask guarded per owner */
#define Z8_AI_RFLAG_SLOT3        (1u << 0) /* DSP Slot 3 (FACENP / XM6PROBE)          */
#define Z8_AI_RFLAG_CPU_MODELS   (1u << 1) /* Heap FACE_A1A / FACE_LAND5              */
#define Z8_AI_RFLAG_CORE2_HW     (1u << 2) /* XM6 Core 2 hardware (Slot 35 / Slot 36) */
#define Z8_AI_RFLAG_ALL          (Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CPU_MODELS | Z8_AI_RFLAG_CORE2_HW)

/* Slot 29 only: the loader denied the dispatch lease before any DSP request.
 * Keep this distinct from -4 (breaker, quarantine or other dispatch failure). */
#define Z8_AI_C2_SLOT29_DEFERRED (-16)

/* Exact 256-byte boot-zeroed DRAM state block */
typedef struct z8_ai_res_guard_state {
    /* +0x00..+0x1F (32 B): Identity, Quarantine & Generation State */
    uint32_t magic;                                /* +0x00: 'RG45' */
    uint32_t version;                              /* +0x04: 1 */
    uint32_t c2_quarantine_active;                 /* +0x08: 1 = Slot 35 timed out, unconfirmed drain */
    uint32_t c2_quarantine_seq;                    /* +0x0C: timed-out Slot 35 req seq */
    uint32_t c2_req_seq_counter;                   /* +0x10: monotonic Slot 35 req seq */
    uint32_t m1_quarantine_active;                 /* +0x14: 1 = Slot 36 inflight on reset/overlap */
    uint32_t m1_quarantine_seq;                    /* +0x18: quarantined Slot 36 req seq */
    uint32_t m1_model_epoch;                       /* +0x1C: Slot 29 / M1 reload epoch */

    /* +0x20..+0x3F (32 B): Per-Owner Zero-LL/SC Reader Lease Vector (0=idle, >0=active) */
    uint32_t owner_lease[Z8_AI_OWN_COUNT];         /* +0x20..+0x3F */

    /* +0x40..+0x5F (32 B): Per-Owner Active Resource Flags */
    uint32_t owner_rflags[Z8_AI_OWN_COUNT];        /* +0x40..+0x5F */

    /* +0x60..+0x87 (40 B): Zero-LL/SC Bakery Lock for Worker Workspace (N=5) */
    uint32_t ws_entering[Z8_AI_WS_PART_COUNT];     /* +0x60..+0x73 */
    uint32_t ws_ticket[Z8_AI_WS_PART_COUNT];       /* +0x74..+0x87 */

    /* +0x88..+0xA7 (32 B): Zero-LL/SC Bakery Lock for Core 2 Slot 35 / Bounce (N=4) */
    uint32_t c2_entering[Z8_AI_C2_PART_COUNT];     /* +0x88..+0x97 */
    uint32_t c2_ticket[Z8_AI_C2_PART_COUNT];       /* +0x98..+0xA7 */

    /* +0xA8..+0xC7 (32 B): Zero-LL/SC Bakery Lock for fp_worker_ctx_get Init (N=4) */
    uint32_t ctx_entering[Z8_AI_CTX_PART_COUNT];   /* +0xA8..+0xB7 */
    uint32_t ctx_ticket[Z8_AI_CTX_PART_COUNT];     /* +0xB8..+0xC7 */

    /* +0xC8..+0xFF (56 B): Epoch Tracking, Quarantine & Contention Telemetry */
    uint32_t wave2_pub_epoch;                      /* +0xC8: SLOT3_EPOCH when wave2_mbox published */
    uint32_t reid_pub_epoch;                       /* +0xCC: SLOT3_EPOCH when reid_out published */
    uint32_t loader_partial_write;                 /* +0xD0: 1 if loader modified live target DRAM */
    uint32_t stale_cb_dropped;                     /* +0xD4: late/mismatched C2/M1 callbacks dropped */
    uint32_t stale_result_dropped;                 /* +0xD8: worker/B1/M1 results dropped on epoch */
    uint32_t quarantine_trips;                     /* +0xDC: total quarantine entries */
    uint32_t quarantine_clears;                    /* +0xE0: total quarantine clears */
    uint32_t lease_rejects;                        /* +0xE4: reader acquires rejected */
    uint32_t ws_contentions;                       /* +0xE8: workspace Bakery lock contentions */
    uint32_t c2_contentions;                       /* +0xEC: Core 2 Bakery lock contentions */
    uint32_t loader_busy_aborts;                   /* +0xF0: loader pre-write busy recheck aborts */
    uint32_t m1_inflight_seq;                      /* +0xF4: currently inflight Slot 36 seq */
    uint32_t m1_inflight_epoch;                    /* +0xF8: m1_model_epoch captured at M1 submit */
    uint32_t c2_active_slot35_seq;                 /* +0xFC: currently expected active Slot 35 seq */
} Z8AiResGuardState;

_Static_assert(sizeof(Z8AiResGuardState) == 256u, "Z8AiResGuardState must be exact 256 B");
_Static_assert((Z8_AI_RES_GUARD_VA + sizeof(Z8AiResGuardState)) <= UINT64_C(0x0A1171D800),
               "Z8AiResGuardState must fit strictly before CVT1 @ 0x0A1171D800");
_Static_assert(Z8_AI_RES_GUARD_VA >= UINT64_C(0x0A1171D080),
               "Z8AiResGuardState must start strictly after FPST @ 0x0A1171CF80..D07F");

/* Shadow staging metadata for active Async Loader job (64 B @ 0x0A1171D300..0x0A1171D33F).
 * Prevents Loader from mutating live COMMITTED Z8AiSlotDesc fields (target_va, target_offset,
 * payload_bytes, computed_crc32, flags) BEFORE quiesce while readers are still active! */
#define Z8_AI_LDR_STAGE_META_VA  UINT64_C(0x0A1171D300)

typedef struct z8_ai_loader_stage_meta {
    uint64_t target_va;        /* +0x00 */
    uint64_t staging_va;       /* +0x08 */
    uint64_t rom_backup_va;    /* +0x10 */
    uint32_t active;           /* +0x18: 1 while Loader staging/quiescing a job */
    uint32_t slot_id;          /* +0x1C */
    uint32_t rom_backup_bytes; /* +0x20 */
    uint32_t expected_crc32;   /* +0x24 */
    uint32_t computed_crc32;   /* +0x28 */
    uint32_t target_offset;    /* +0x2C */
    uint32_t flags;            /* +0x30 */
    uint32_t file_bytes;       /* +0x34 */
    uint32_t payload_bytes;    /* +0x38 */
    uint32_t model_version;    /* +0x3C */
} Z8AiLoaderStageMeta;

_Static_assert(sizeof(Z8AiLoaderStageMeta) == 64u, "Z8AiLoaderStageMeta must be exact 64 B");
_Static_assert(Z8_AI_LDR_STAGE_META_VA >= (Z8_AI_RES_GUARD_VA + sizeof(Z8AiResGuardState)),
               "Z8AiLoaderStageMeta must not overlap Z8AiResGuardState");
_Static_assert((Z8_AI_LDR_STAGE_META_VA + sizeof(Z8AiLoaderStageMeta)) <= UINT64_C(0x0A1171D800),
               "Z8AiLoaderStageMeta must fit strictly before CVT1 @ 0x0A1171D800");

/* Video Core 2 unlock telemetry & transition debounce block (64 B @ 0x0A1171D340..0x0A1171D37F).
 * Written solely by CvAlgorithmService hooks 0x40FEBC68 (Hook 1) and 0x40FEBC88 (Hook 2). */
#define Z8_C2_VIDEO_STATE_VA     UINT64_C(0x0A1171D340)
#define Z8_C2_VIDEO_MAGIC        0x31563243u /* 'C2V1' */
#define Z8_C2_VIDEO_VERSION      1u

typedef struct z8_c2_video_state {
    uint32_t magic;                   /* +0x00: 'C2V1' */
    uint32_t version;                 /* +0x04: 1 */
    uint32_t hook1_calls;             /* +0x08: total Video 0x40FEBC68 invocations */
    uint32_t hook1_start_core;        /* +0x0C: Hook 1 -> StartCore(2) keep-on */
    uint32_t hook1_poweroff_core;     /* +0x10: Hook 1 -> stock PowerOffCore(2) */
    uint32_t hook1_busy_defers;       /* +0x14: Hook 1 deferred due to Core 2 busy */
    uint32_t hook2_video_frames;      /* +0x18: Video CV frames masked (Slot 31/32 off) */
    uint32_t hook2_wake_triggers;     /* +0x1C: dynamic Video VIP OFF->ON 0x15C8 clears */
    uint32_t hook2_sleep_triggers;    /* +0x20: dynamic Video VIP ON->OFF 0x15C8 clears */
    uint32_t hook2_photo_passthrough; /* +0x24: Photo CV frames passed through untouched */
    uint32_t off_idle_streak;         /* +0x28: consecutive idle frames awaiting poweroff */
    uint32_t transition_cd;           /* +0x2C: frames before next dynamic 0x15C8 toggle */
    uint32_t last_want_on;            /* +0x30: latest evaluated want_keep_on (0/1) */
    uint32_t last_c2_state;           /* +0x34: latest Z8_DSP_CORE2_STATE_VA (0/1/2) */
    uint32_t last_cv_mode;            /* +0x38: latest cv_mode observed at Hook 2 */
    uint32_t last_vid_subj;           /* +0x3C: latest video subject detect reg & 0xF */
} Z8C2VideoState;

_Static_assert(sizeof(Z8C2VideoState) == 64u, "Z8C2VideoState must be exact 64 B");
_Static_assert(Z8_C2_VIDEO_STATE_VA >= (Z8_AI_LDR_STAGE_META_VA + sizeof(Z8AiLoaderStageMeta)),
               "Z8C2VideoState must not overlap Z8AiLoaderStageMeta");
_Static_assert((Z8_C2_VIDEO_STATE_VA + sizeof(Z8C2VideoState)) <= UINT64_C(0x0A1171D800),
               "Z8C2VideoState must fit strictly before CVT1 @ 0x0A1171D800");

/* ============================================================================
 * 2. Deterministic Forced-Interleaving Injection Hooks (Host-Test Only)
 * ============================================================================ */

typedef enum z8_conc_inject_point {
    Z8_CONC_PT_NONE                     = 0u,
    Z8_CONC_PT_READER_AFTER_LEASE_SET   = 1u,
    Z8_CONC_PT_READER_BEFORE_LEASE_REL  = 2u,
    Z8_CONC_PT_READER_MID_INFER         = 3u,
    Z8_CONC_PT_READER_BEFORE_PUBLISH    = 4u,
    Z8_CONC_PT_WS_AFTER_ENTERING        = 5u,
    Z8_CONC_PT_WS_AFTER_TICKET          = 6u,
    Z8_CONC_PT_WS_IN_CRITICAL           = 7u,
    Z8_CONC_PT_LDR_AFTER_QUIESCE_SET    = 8u,
    Z8_CONC_PT_LDR_BEFORE_EXCL_RECHECK  = 9u,
    Z8_CONC_PT_LDR_AFTER_EXCL_RECHECK   = 10u,
    Z8_CONC_PT_LDR_BEFORE_LIVE_WRITE    = 11u,
    Z8_CONC_PT_LDR_BEFORE_RB_SLOT_WRITE = 12u,
    Z8_CONC_PT_C2_BEFORE_CANCEL         = 13u,
    Z8_CONC_PT_C2_AFTER_TIMEOUT_QUAR    = 14u,
    Z8_CONC_PT_CTX_INIT_BEFORE_ALLOC    = 15u,
    Z8_CONC_PT_M1_BEFORE_COMPLETE_PUB   = 16u
} z8_conc_inject_point_t;

#ifdef Z8_CONC_HOST_TEST
extern Z8AiResGuardState *z8_ai_rg_host_ptr;
extern void (*z8_conc_inject_hook_fn)(uint32_t point_id, uint32_t arg0, uint32_t arg1);

static inline void z8_conc_inject_hook(uint32_t pt, uint32_t a0, uint32_t a1) {
    void (*fn)(uint32_t, uint32_t, uint32_t) = __atomic_load_n(&z8_conc_inject_hook_fn, __ATOMIC_ACQUIRE);
    if (fn) {
        fn(pt, a0, a1);
    }
}
#define Z8_CONC_INJECT(pt, a0, a1) z8_conc_inject_hook((uint32_t)(pt), (uint32_t)(a0), (uint32_t)(a1))
#else
#define Z8_CONC_INJECT(pt, a0, a1) do { (void)(pt); (void)(a0); (void)(a1); } while (0)
#endif

/* ============================================================================
 * 3. Low-Level Barriers & State Accessor (ZERO LL/SC!)
 * ============================================================================ */

#if defined(__aarch64__) && !defined(Z8_AI_HUB_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && \
    !defined(Z8_M1_ARM64_HOST_TEST) && !defined(Z8_AF_B1_HOST_TEST) && \
    !defined(Z8_XM6_C2_HOST_TEST) && !defined(Z8_CONC_HOST_TEST) && !defined(V71R7_HOST_TEST)
#define Z8_AI_RG_BAREMETAL 1
static inline void z8_rg_dmb_ish(void) { __asm__ volatile("dmb ish" ::: "memory"); }
static inline void z8_rg_dsb_sy(void)  { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void z8_rg_yield(void)   { __asm__ volatile("yield" ::: "memory"); }
#ifdef Z8_AI_RG_IMPL
#define Z8_AI_RG_API __attribute__((section(".r463_ext"), noinline))
#else
#define Z8_AI_RG_DECL_ONLY 1
#endif
#else
#define Z8_AI_RG_BAREMETAL 0
#define Z8_AI_RG_API static inline
static inline void z8_rg_dmb_ish(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void z8_rg_dsb_sy(void)  { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void z8_rg_yield(void)   { __atomic_thread_fence(__ATOMIC_RELAXED); }
#endif

#ifdef Z8_AI_RG_DECL_ONLY
volatile Z8AiResGuardState *z8_ai_rg_state(void);
void z8_ai_rg_reset_all(volatile Z8AiResGuardState *rg);
int  z8_ai_rg_ws_trylock(volatile Z8AiResGuardState *rg, z8_ai_ws_part_t part);
void z8_ai_rg_ws_unlock(volatile Z8AiResGuardState *rg, z8_ai_ws_part_t part);
int  z8_ai_rg_c2_trylock(volatile Z8AiResGuardState *rg, z8_ai_c2_part_t part);
void z8_ai_rg_c2_unlock(volatile Z8AiResGuardState *rg, z8_ai_c2_part_t part);
int  z8_ai_rg_ctx_lock(volatile Z8AiResGuardState *rg, z8_ai_ctx_part_t part);
void z8_ai_rg_ctx_unlock(volatile Z8AiResGuardState *rg, z8_ai_ctx_part_t part);
uint32_t z8_ai_rg_bump_epoch(volatile Z8AiHubState *hub);
int  z8_ai_rg_epoch_fresh(volatile const Z8AiHubState *hub, uint32_t start_epoch);
int  z8_ai_rg_acquire_reader(volatile Z8AiHubState *hub, z8_ai_res_owner_t owner,
                             uint32_t rflags, uint32_t *out_start_epoch);
void z8_ai_rg_release_reader(volatile Z8AiHubState *hub, z8_ai_res_owner_t owner);
uint32_t z8_ai_rg_count_active_readers(volatile Z8AiHubState *hub, uint32_t check_rflags);
void z8_ai_rg_c2_enter_quarantine(volatile Z8AiHubState *hub, volatile Z8AiResGuardState *rg,
                                  uint32_t seq, int count_trip);
void z8_ai_rg_c2_clear_quarantine(volatile Z8AiHubState *hub, volatile Z8AiResGuardState *rg,
                                  int count_clear);
void z8_ai_rg_m1_enter_quarantine(volatile Z8AiHubState *hub, volatile Z8AiResGuardState *rg,
                                  uint32_t seq, int count_trip);
void z8_ai_rg_m1_clear_quarantine(volatile Z8AiHubState *hub, volatile Z8AiResGuardState *rg,
                                  int count_clear);
void z8_ai_rg_on_core2_slot29_reset(volatile Z8AiHubState *hub);

static inline int z8_ai_rg_c2_is_quarantined(volatile Z8AiResGuardState *rg) {
    if (!rg) return 0;
    return (__atomic_load_n(&rg->c2_quarantine_active, __ATOMIC_SEQ_CST) != 0u) ? 1 : 0;
}
static inline int z8_ai_rg_m1_is_quarantined(volatile Z8AiResGuardState *rg) {
    if (!rg) return 0;
    return (__atomic_load_n(&rg->m1_quarantine_active, __ATOMIC_SEQ_CST) != 0u) ? 1 : 0;
}
static inline uint32_t z8_ai_rg_read_epoch(volatile const Z8AiHubState *hub) {
    if (!hub || __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) != Z8_AI_HUB_MAGIC) return 0u;
    return __atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_SLOT3_EPOCH], __ATOMIC_SEQ_CST);
}
static inline uint32_t z8_ai_rg_next_c2_seq(volatile Z8AiResGuardState *rg) {
    uint32_t s = __atomic_load_n(&rg->c2_req_seq_counter, __ATOMIC_ACQUIRE) + 1u;
    if (s == 0u) s = 1u;
    __atomic_store_n(&rg->c2_req_seq_counter, s, __ATOMIC_RELEASE);
    return s;
}
#else /* !Z8_AI_RG_DECL_ONLY */

Z8_AI_RG_API volatile Z8AiResGuardState *z8_ai_rg_state(void) {
#if Z8_AI_RG_BAREMETAL
    volatile Z8AiResGuardState *rg = (volatile Z8AiResGuardState *)(uintptr_t)Z8_AI_RES_GUARD_VA;
#elif defined(Z8_CONC_HOST_TEST)
    static Z8AiResGuardState s_rg_default;
    Z8AiResGuardState *p = __atomic_load_n(&z8_ai_rg_host_ptr, __ATOMIC_ACQUIRE);
    volatile Z8AiResGuardState *rg = p ? (volatile Z8AiResGuardState *)p
                                       : (volatile Z8AiResGuardState *)&s_rg_default;
#else
    static Z8AiResGuardState s_rg_fallback;
    volatile Z8AiResGuardState *rg = (volatile Z8AiResGuardState *)&s_rg_fallback;
#endif
    if (__atomic_load_n(&rg->magic, __ATOMIC_ACQUIRE) != Z8_AI_RES_GUARD_MAGIC) {
        __atomic_store_n(&rg->version, Z8_AI_RES_GUARD_VERSION, __ATOMIC_RELEASE);
        __atomic_store_n(&rg->magic, Z8_AI_RES_GUARD_MAGIC, __ATOMIC_RELEASE);
    }
    return rg;
}

Z8_AI_RG_API void z8_ai_rg_reset_all(volatile Z8AiResGuardState *rg) {
    if (!rg) return;
    volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)rg;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(Z8AiResGuardState) / 4u); ++i) {
        __atomic_store_n(&w[i], 0u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&rg->version, Z8_AI_RES_GUARD_VERSION, __ATOMIC_RELEASE);
    z8_rg_dmb_ish();
    __atomic_store_n(&rg->magic, Z8_AI_RES_GUARD_MAGIC, __ATOMIC_SEQ_CST);
}

/* ============================================================================
 * 4. Zero-LL/SC Lamport Bakery Mutual Exclusion (Try-Lock & Bounded-Wait Lock)
 *
 * Strictly zero LL/SC: each participant writes ONLY entering[me] and ticket[me]
 * via stlr (__ATOMIC_SEQ_CST), followed by dmb ish, and reads peer slots via ldar.
 * Proof of mutual exclusion holds identically for trylock and blocking lock:
 * a thread enters iff for every peer j != me it observes entering[j] == 0 and
 * either ticket[j] == 0 or (ticket[me], me) < (ticket[j], j).
 * ============================================================================ */

#define Z8_AI_BAKERY_ENTERING_SPIN_MAX 8192u

static inline int z8_ai_bakery_trylock(
    volatile uint32_t *entering,
    volatile uint32_t *ticket,
    uint32_t           n,
    uint32_t           me,
    uint32_t           inject_tag
) {
    if (!entering || !ticket || me >= n) {
        return 0;
    }
    __atomic_store_n(&entering[me], 1u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
    Z8_CONC_INJECT(Z8_CONC_PT_WS_AFTER_ENTERING, inject_tag, me);

    uint32_t max_t = 0u;
    for (uint32_t j = 0u; j < n; ++j) {
        uint32_t tj = __atomic_load_n(&ticket[j], __ATOMIC_SEQ_CST);
        if (tj > max_t) {
            max_t = tj;
        }
    }
    uint32_t my_t = max_t + 1u;
    if (my_t == 0u) {
        my_t = 1u;
    }
    __atomic_store_n(&ticket[me], my_t, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
    __atomic_store_n(&entering[me], 0u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
    Z8_CONC_INJECT(Z8_CONC_PT_WS_AFTER_TICKET, inject_tag, me);

    for (uint32_t j = 0u; j < n; ++j) {
        if (j == me) continue;
        uint32_t spins = 0u;
        while (__atomic_load_n(&entering[j], __ATOMIC_SEQ_CST) != 0u) {
            if (++spins >= Z8_AI_BAKERY_ENTERING_SPIN_MAX) {
                __atomic_store_n(&ticket[me], 0u, __ATOMIC_SEQ_CST);
                z8_rg_dmb_ish();
                return 0;
            }
            z8_rg_yield();
        }
        uint32_t tj = __atomic_load_n(&ticket[j], __ATOMIC_SEQ_CST);
        if (tj != 0u && (tj < my_t || (tj == my_t && j < me))) {
            __atomic_store_n(&ticket[me], 0u, __ATOMIC_SEQ_CST);
            z8_rg_dmb_ish();
            return 0;
        }
    }
    return 1;
}

static inline int z8_ai_bakery_lock_bounded(
    volatile uint32_t *entering,
    volatile uint32_t *ticket,
    uint32_t           n,
    uint32_t           me,
    uint32_t           max_spins
) {
    if (!entering || !ticket || me >= n) {
        return 0;
    }
    __atomic_store_n(&entering[me], 1u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();

    uint32_t max_t = 0u;
    for (uint32_t j = 0u; j < n; ++j) {
        uint32_t tj = __atomic_load_n(&ticket[j], __ATOMIC_SEQ_CST);
        if (tj > max_t) {
            max_t = tj;
        }
    }
    uint32_t my_t = max_t + 1u;
    if (my_t == 0u) {
        my_t = 1u;
    }
    __atomic_store_n(&ticket[me], my_t, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
    __atomic_store_n(&entering[me], 0u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();

    for (uint32_t j = 0u; j < n; ++j) {
        if (j == me) continue;
        uint32_t spins = 0u;
        while (__atomic_load_n(&entering[j], __ATOMIC_SEQ_CST) != 0u) {
            if (max_spins != 0u && ++spins >= max_spins) {
                __atomic_store_n(&ticket[me], 0u, __ATOMIC_SEQ_CST);
                z8_rg_dmb_ish();
                return 0;
            }
            z8_rg_yield();
        }
        spins = 0u;
        for (;;) {
            uint32_t tj = __atomic_load_n(&ticket[j], __ATOMIC_SEQ_CST);
            if (tj == 0u || (my_t < tj) || (my_t == tj && me < j)) {
                break;
            }
            if (max_spins != 0u && ++spins >= max_spins) {
                __atomic_store_n(&ticket[me], 0u, __ATOMIC_SEQ_CST);
                z8_rg_dmb_ish();
                return 0;
            }
            z8_rg_yield();
        }
    }
    return 1;
}

static inline void z8_ai_bakery_unlock(
    volatile uint32_t *ticket,
    uint32_t           n,
    uint32_t           me
) {
    if (!ticket || me >= n) return;
    z8_rg_dmb_ish();
    __atomic_store_n(&ticket[me], 0u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
}

Z8_AI_RG_API int z8_ai_rg_ws_trylock(volatile Z8AiResGuardState *rg, z8_ai_ws_part_t part) {
    if (!rg) return 0;
    int ok = z8_ai_bakery_trylock(rg->ws_entering, rg->ws_ticket, Z8_AI_WS_PART_COUNT, (uint32_t)part, 1u);
    if (!ok) {
        uint32_t c = __atomic_load_n(&rg->ws_contentions, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->ws_contentions, c + 1u, __ATOMIC_RELAXED);
    }
    return ok;
}

Z8_AI_RG_API void z8_ai_rg_ws_unlock(volatile Z8AiResGuardState *rg, z8_ai_ws_part_t part) {
    if (!rg) return;
    z8_ai_bakery_unlock(rg->ws_ticket, Z8_AI_WS_PART_COUNT, (uint32_t)part);
}

Z8_AI_RG_API int z8_ai_rg_c2_trylock(volatile Z8AiResGuardState *rg, z8_ai_c2_part_t part) {
    if (!rg) return 0;
    int ok = z8_ai_bakery_trylock(rg->c2_entering, rg->c2_ticket, Z8_AI_C2_PART_COUNT, (uint32_t)part, 2u);
    if (!ok) {
        uint32_t c = __atomic_load_n(&rg->c2_contentions, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->c2_contentions, c + 1u, __ATOMIC_RELAXED);
    }
    return ok;
}

Z8_AI_RG_API void z8_ai_rg_c2_unlock(volatile Z8AiResGuardState *rg, z8_ai_c2_part_t part) {
    if (!rg) return;
    z8_ai_bakery_unlock(rg->c2_ticket, Z8_AI_C2_PART_COUNT, (uint32_t)part);
}

Z8_AI_RG_API int z8_ai_rg_ctx_lock(volatile Z8AiResGuardState *rg, z8_ai_ctx_part_t part) {
    if (!rg) return 0;
    return z8_ai_bakery_lock_bounded(rg->ctx_entering, rg->ctx_ticket, Z8_AI_CTX_PART_COUNT, (uint32_t)part, 0u);
}

Z8_AI_RG_API void z8_ai_rg_ctx_unlock(volatile Z8AiResGuardState *rg, z8_ai_ctx_part_t part) {
    if (!rg) return;
    z8_ai_bakery_unlock(rg->ctx_ticket, Z8_AI_CTX_PART_COUNT, (uint32_t)part);
}

/* ============================================================================
 * 5. Per-Owner Multi-Reader Lease Acquire / Release + Epoch & Quarantine Checks
 * ============================================================================ */

static inline int z8_ai_rg_c2_is_quarantined(volatile Z8AiResGuardState *rg) {
    if (!rg) return 0;
    return (__atomic_load_n(&rg->c2_quarantine_active, __ATOMIC_SEQ_CST) != 0u) ? 1 : 0;
}

static inline int z8_ai_rg_m1_is_quarantined(volatile Z8AiResGuardState *rg) {
    if (!rg) return 0;
    return (__atomic_load_n(&rg->m1_quarantine_active, __ATOMIC_SEQ_CST) != 0u) ? 1 : 0;
}

static inline uint32_t z8_ai_rg_read_epoch(volatile const Z8AiHubState *hub) {
    if (!hub || __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) != Z8_AI_HUB_MAGIC) {
        return 0u;
    }
    return __atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_SLOT3_EPOCH], __ATOMIC_SEQ_CST);
}

Z8_AI_RG_API uint32_t z8_ai_rg_bump_epoch(volatile Z8AiHubState *hub) {
    if (!hub || __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) != Z8_AI_HUB_MAGIC) {
        return 0u;
    }
    uint32_t ep = __atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_SLOT3_EPOCH], __ATOMIC_SEQ_CST) + 1u;
    if (ep == 0u) {
        ep = 1u; /* Keep non-zero once loader has mutated any model */
    }
    __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_SLOT3_EPOCH], ep, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
    return ep;
}

Z8_AI_RG_API int z8_ai_rg_epoch_fresh(volatile const Z8AiHubState *hub, uint32_t start_epoch) {
    if (!hub || __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) != Z8_AI_HUB_MAGIC) {
        return 1;
    }
    if (__atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_SEQ_CST) != 0u) {
        return 0;
    }
    uint32_t cur = __atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_SLOT3_EPOCH], __ATOMIC_SEQ_CST);
    return (cur == start_epoch) ? 1 : 0;
}

/*
 * Zero-LL/SC Dekker multi-reader acquire:
 *   1. Publishes ONLY its own slot `rg->owner_lease[owner] = 1` (stlr + dmb ish).
 *   2. Checks `LOADER_QUIESCE == 0`, `loader_state == IDLE`, and quarantine flags.
 *   3. Captures `start_epoch` strictly AFTER confirming loader idle & quiesce == 0.
 * Returns 1 on success (caller MUST call z8_ai_rg_release_reader), 0 if blocked.
 */
Z8_AI_RG_API int z8_ai_rg_acquire_reader(
    volatile Z8AiHubState *hub,
    z8_ai_res_owner_t      owner,
    uint32_t               rflags,
    uint32_t              *out_start_epoch
) {
    if (out_start_epoch) *out_start_epoch = 0u;
    if ((uint32_t)owner >= (uint32_t)Z8_AI_OWN_COUNT) {
        return 0;
    }
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();

    /* Fast pre-check quarantine before publishing owner slot */
    if (((rflags & Z8_AI_RFLAG_SLOT3) != 0u && z8_ai_rg_c2_is_quarantined(rg)) ||
        (owner == Z8_AI_OWN_C2_M1 && z8_ai_rg_m1_is_quarantined(rg))) {
        uint32_t r = __atomic_load_n(&rg->lease_rejects, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->lease_rejects, r + 1u, __ATOMIC_RELAXED);
        return 0;
    }

    __atomic_store_n(&rg->owner_rflags[owner], rflags, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->owner_lease[owner], 1u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
    Z8_CONC_INJECT(Z8_CONC_PT_READER_AFTER_LEASE_SET, (uint32_t)owner, rflags);

    int blocked = 0;
    if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
        uint32_t lq = __atomic_load_n(&hub->router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_SEQ_CST);
        uint32_t ls = __atomic_load_n(&hub->loader_state, __ATOMIC_SEQ_CST);
        if (lq != 0u || ls != Z8_AI_LDR_IDLE) {
            blocked = 1;
        }
    }
    if (!blocked && (rflags & Z8_AI_RFLAG_SLOT3) != 0u && z8_ai_rg_c2_is_quarantined(rg)) {
        blocked = 1;
    }
    if (!blocked && owner == Z8_AI_OWN_C2_M1 && z8_ai_rg_m1_is_quarantined(rg)) {
        blocked = 1;
    }

    if (blocked) {
        __atomic_store_n(&rg->owner_lease[owner], 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&rg->owner_rflags[owner], 0u, __ATOMIC_RELEASE);
        z8_rg_dmb_ish();
        uint32_t r = __atomic_load_n(&rg->lease_rejects, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->lease_rejects, r + 1u, __ATOMIC_RELAXED);
        return 0;
    }

    uint32_t ep = z8_ai_rg_read_epoch(hub);
    if (out_start_epoch) *out_start_epoch = ep;
    return 1;
}

Z8_AI_RG_API void z8_ai_rg_release_reader(
    volatile Z8AiHubState *hub,
    z8_ai_res_owner_t      owner
) {
    (void)hub;
    if ((uint32_t)owner >= (uint32_t)Z8_AI_OWN_COUNT) {
        return;
    }
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    Z8_CONC_INJECT(Z8_CONC_PT_READER_BEFORE_LEASE_REL, (uint32_t)owner, 0u);
    z8_rg_dmb_ish();
    __atomic_store_n(&rg->owner_rflags[owner], 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->owner_lease[owner], 0u, __ATOMIC_SEQ_CST);
    z8_rg_dmb_ish();
}

/*
 * Loader-side exact multi-reader scan (strictly equivalent to refcount == 0, ZERO LL/SC).
 * Also updates the legacy WORKER_LEASE / C2_LEASE summary telemetry mirrors in AIH1
 * from the single loader writer so USB probes stay backwards-compatible with ZERO races.
 * Returns number of active owners matching `check_rflags` (plus quarantine counts).
 */
Z8_AI_RG_API uint32_t z8_ai_rg_count_active_readers(
    volatile Z8AiHubState *hub,
    uint32_t               check_rflags
) {
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    z8_rg_dmb_ish();

    uint32_t matched    = 0u;
    uint32_t worker_cnt = 0u;
    uint32_t c2_cnt     = 0u;

    for (uint32_t i = 0u; i < (uint32_t)Z8_AI_OWN_COUNT; ++i) {
        if (__atomic_load_n(&rg->owner_lease[i], __ATOMIC_SEQ_CST) != 0u) {
            uint32_t rf = __atomic_load_n(&rg->owner_rflags[i], __ATOMIC_ACQUIRE);
            if (rf == 0u) {
                rf = Z8_AI_RFLAG_ALL; /* Conservative if rflags still settling */
            }
            if ((rf & check_rflags) != 0u) {
                matched++;
            }
            if (i <= (uint32_t)Z8_AI_OWN_CPU2_ALBUM || i == (uint32_t)Z8_AI_OWN_CPU1_OWNED) {
                worker_cnt++;
            } else {
                c2_cnt++;
            }
        }
    }

    uint32_t c2_q = __atomic_load_n(&rg->c2_quarantine_active, __ATOMIC_SEQ_CST);
    uint32_t m1_q = __atomic_load_n(&rg->m1_quarantine_active, __ATOMIC_SEQ_CST);
    if ((check_rflags & (Z8_AI_RFLAG_SLOT3 | Z8_AI_RFLAG_CORE2_HW)) != 0u) {
        if (c2_q != 0u) {
            matched++;
            c2_cnt++;
        }
        if (m1_q != 0u) {
            matched++;
            c2_cnt++;
        }
    }

    if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
        __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_WORKER_LEASE],
                         (worker_cnt != 0u) ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_C2_LEASE],
                         (c2_cnt != 0u) ? 1u : 0u, __ATOMIC_RELEASE);
    }
    return matched;
}

/* ============================================================================
 * 6. Core 2 Slot 35 & Slot 36 Quarantine / Slot 29 Reset Coordination Helpers
 * ============================================================================ */

static inline uint32_t z8_ai_rg_next_c2_seq(volatile Z8AiResGuardState *rg) {
    uint32_t s = __atomic_load_n(&rg->c2_req_seq_counter, __ATOMIC_ACQUIRE) + 1u;
    if (s == 0u) s = 1u;
    __atomic_store_n(&rg->c2_req_seq_counter, s, __ATOMIC_RELEASE);
    return s;
}

Z8_AI_RG_API void z8_ai_rg_c2_enter_quarantine(
    volatile Z8AiHubState     *hub,
    volatile Z8AiResGuardState *rg,
    uint32_t                   seq,
    int                        count_trip
) {
    if (!rg) return;
    __atomic_store_n(&rg->c2_quarantine_seq, seq, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->c2_quarantine_active, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
    if (count_trip) {
        uint32_t t = __atomic_load_n(&rg->quarantine_trips, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->quarantine_trips, t + 1u, __ATOMIC_RELAXED);
    }
    if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
        __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_C2_LEASE], 1u, __ATOMIC_SEQ_CST);
    }
    z8_rg_dmb_ish();
}

Z8_AI_RG_API void z8_ai_rg_c2_clear_quarantine(
    volatile Z8AiHubState     *hub,
    volatile Z8AiResGuardState *rg,
    int                        count_clear
) {
    if (!rg) return;
    __atomic_store_n(&rg->c2_quarantine_seq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->c2_quarantine_active, 0u, __ATOMIC_SEQ_CST);
    if (count_clear) {
        uint32_t c = __atomic_load_n(&rg->quarantine_clears, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->quarantine_clears, c + 1u, __ATOMIC_RELAXED);
        if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
            /* Late callback + idle mailbox confirmed clean drain: release Slot 35 & router breaker */
            __atomic_store_n(&hub->reserved_tail[30], 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&hub->router_breaker_tripped, 0u, __ATOMIC_RELEASE);
        }
    }
    z8_rg_dmb_ish();
    if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
        uint32_t any_c2 =
            __atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_DISPATCH], __ATOMIC_SEQ_CST) |
            __atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_PROBE], __ATOMIC_SEQ_CST) |
            __atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_M1], __ATOMIC_SEQ_CST) |
            __atomic_load_n(&rg->m1_quarantine_active, __ATOMIC_SEQ_CST);
        if (any_c2 == 0u) {
            __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_C2_LEASE], 0u, __ATOMIC_RELEASE);
        }
    }
}

Z8_AI_RG_API void z8_ai_rg_m1_enter_quarantine(
    volatile Z8AiHubState     *hub,
    volatile Z8AiResGuardState *rg,
    uint32_t                   seq,
    int                        count_trip
) {
    if (!rg) return;
    __atomic_store_n(&rg->m1_quarantine_seq, seq, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_quarantine_active, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->owner_rflags[Z8_AI_OWN_C2_M1], Z8_AI_RFLAG_CORE2_HW, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->owner_lease[Z8_AI_OWN_C2_M1], 1u, __ATOMIC_SEQ_CST);
    if (count_trip) {
        uint32_t t = __atomic_load_n(&rg->quarantine_trips, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->quarantine_trips, t + 1u, __ATOMIC_RELAXED);
    }
    if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
        __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_C2_LEASE], 1u, __ATOMIC_SEQ_CST);
    }
    z8_rg_dmb_ish();
}

Z8_AI_RG_API void z8_ai_rg_m1_clear_quarantine(
    volatile Z8AiHubState     *hub,
    volatile Z8AiResGuardState *rg,
    int                        count_clear
) {
    if (!rg) return;
    __atomic_store_n(&rg->m1_quarantine_seq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_quarantine_active, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->owner_rflags[Z8_AI_OWN_C2_M1], 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->owner_lease[Z8_AI_OWN_C2_M1], 0u, __ATOMIC_SEQ_CST);
    if (count_clear) {
        uint32_t c = __atomic_load_n(&rg->quarantine_clears, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->quarantine_clears, c + 1u, __ATOMIC_RELAXED);
    }
    z8_rg_dmb_ish();
    if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
        uint32_t any_c2 =
            __atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_DISPATCH], __ATOMIC_SEQ_CST) |
            __atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_PROBE], __ATOMIC_SEQ_CST) |
            __atomic_load_n(&rg->c2_quarantine_active, __ATOMIC_SEQ_CST);
        if (any_c2 == 0u) {
            __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_C2_LEASE], 0u, __ATOMIC_RELEASE);
        }
    }
}

/*
 * Explicit Core 2 Hardware Reset / Slot 29 Reload Coordination:
 *   Called when Slot 29 cleanly reinitializes XM6 Core 2 DSP firmware.
 *   Bumps m1_model_epoch, clears any stale Slot 35 / Slot 36 hardware quarantine,
 *   and resets Slot 35 in-flight/breaker words inside AIH1 reserved_tail[26/30/39].
 */
Z8_AI_RG_API void z8_ai_rg_on_core2_slot29_reset(volatile Z8AiHubState *hub) {
    volatile Z8AiResGuardState *rg = z8_ai_rg_state();
    uint32_t ep = __atomic_load_n(&rg->m1_model_epoch, __ATOMIC_SEQ_CST) + 1u;
    if (ep == 0u) ep = 1u;
    __atomic_store_n(&rg->m1_model_epoch, ep, __ATOMIC_SEQ_CST);

    uint32_t had_q = __atomic_load_n(&rg->c2_quarantine_active, __ATOMIC_SEQ_CST) |
                     __atomic_load_n(&rg->m1_quarantine_active, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->c2_active_slot35_seq, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->c2_quarantine_seq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->c2_quarantine_active, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->m1_inflight_seq, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->m1_quarantine_seq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->m1_quarantine_active, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&rg->owner_rflags[Z8_AI_OWN_C2_M1], 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rg->owner_lease[Z8_AI_OWN_C2_M1], 0u, __ATOMIC_SEQ_CST);
    if (had_q != 0u) {
        uint32_t c = __atomic_load_n(&rg->quarantine_clears, __ATOMIC_RELAXED);
        __atomic_store_n(&rg->quarantine_clears, c + 1u, __ATOMIC_RELAXED);
    }
    z8_rg_dmb_ish();
    if (hub && __atomic_load_n(&hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
        /* Slot 35 async slot at AIH1+0x380: req_in_flight=[26], breaker=[30], active_seq=[39] */
        __atomic_store_n(&hub->reserved_tail[26], 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&hub->reserved_tail[30], 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&hub->reserved_tail[39], 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&hub->router_breaker_tripped, 0u, __ATOMIC_SEQ_CST);
        uint32_t any_c2 =
            __atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_DISPATCH], __ATOMIC_SEQ_CST) |
            __atomic_load_n(&rg->owner_lease[Z8_AI_OWN_C2_PROBE], __ATOMIC_SEQ_CST);
        if (any_c2 == 0u) {
            __atomic_store_n(&hub->router_reserved[Z8_AI_ROUTER_RES_C2_LEASE], 0u, __ATOMIC_RELEASE);
        }
    }
}
#endif /* !Z8_AI_RG_DECL_ONLY */

#ifdef __cplusplus
}
#endif

#endif /* Z8_AI_RES_GUARD_H */
