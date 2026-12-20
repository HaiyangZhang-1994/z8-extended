/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r2 -> P0 Face Registration & Tracking)
 * Zero-LL/SC Static DRAM Cross-Core Mailbox ABI
 *
 * Placement inside verified boot-cleared 64 KiB static DRAM (0x0A1171B000..0x0A1172B000,
 * Normal-WB Inner-Shareable RW/NX, coherent across ARM CPU0/1/2):
 *   - P0_UX_MBOX   : 0x0A1171F600..0x0A1171F6FF (256 B = 4 x 64 B cache lines, 'P0UX')
 *   - P0_REID_MBOX : 0x0A1171F700..0x0A1171F8FF (512 B = 8 x 64 B cache lines, 'P0RD')
 *   - P0_GRID_VIEW : 0x0A1171F900..0x0A1171F9FF (256 B = 4 x 64 B cache lines, 'P0GD')
 *   - P0_A0_TELEM  : 0x0A1171FA00..0x0A1171FABF (192 B = 3 x 64 B cache lines, 'P0A0')
 *
 * Strictly obeys Nikon Z8 Cortex-A53 EL1 Zero-LL/SC & single-writer cache-line rules:
 *   - ZERO ldxr/stxr/ldaxr/stlxr/cas/ldadd instructions
 *   - Every 64 B cache line has strictly ONE writer CPU (no false sharing, no RMW races)
 *   - Pure ldar / stlr / dmb ishst / dmb ishld acquisition/publication barriers
 *   - Multi-field snapshots use bounded even/odd seqlock (max 4 retries, NEVER spins)
 */
#ifndef Z8_P0_MBOX_ABI_H
#define Z8_P0_MBOX_ABI_H

#include <stddef.h>
#include <stdint.h>
#include "p0_reid_fsm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed Boot-Cleared Static DRAM Addresses & Magic Tags
 * ============================================================================ */

#define Z8_P0_MBOX_ABI_VER       1u

/* Note: Z8FaceP0UxMbox ('P0UX' @ 0x0A1171F600) and Z8FaceP0GridState ('P0GD' @ 0x0A1171F900)
 * are exclusively owned by ext_menu/z8_p0_ux_bridge.h so both headers can be included together
 * with zero duplicate struct/macro definitions. */

#define Z8_P0_REID_MBOX_VA       0x0A1171F700ULL /* 512 B (8 x 64 B lines) */
#define Z8_P0_REID_MBOX_MAGIC    0x44523050u     /* 'P0RD'                 */
#define Z8_P0_A0_TELEM_VA        0x0A1171FA00ULL /* 192 B (3 x 64 B lines) */
#define Z8_P0_A0_TELEM_MAGIC     0x30413050u     /* 'P0A0'                 */

/* Config enable mask bits in Z8FaceP0ReidMbox.cfg_enable_mask */
#define Z8_P0_REID_CFG_EN_OVERRIDE   (1u << 0) /* Apply mbox->cfg to worker FSM */
#define Z8_P0_REID_CFG_EN_RESET_FSM  (1u << 1) /* Reset FSM state on cfg_gen bump */

/* ============================================================================
 * 2. Pure Zero-LL/SC Acquire/Release Helpers (strictly ldar / stlr / dmb)
 * ============================================================================ */

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)

static inline __attribute__((always_inline)) void z8_p0_dmb_ishst(void) {
    __asm__ volatile("dmb ishst" ::: "memory");
}

static inline __attribute__((always_inline)) void z8_p0_dmb_ishld(void) {
    __asm__ volatile("dmb ishld" ::: "memory");
}

static inline __attribute__((always_inline)) uint32_t z8_p0_ldar_u32(const volatile uint32_t *p) {
    uint32_t v;
    __asm__ volatile("ldar %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static inline __attribute__((always_inline)) void z8_p0_stlr_u32(volatile uint32_t *p, uint32_t v) {
    __asm__ volatile("stlr %w0, [%1]" :: "r"(v), "r"(p) : "memory");
}

#else /* Host ASan/UBSan/TSan build */

static inline void z8_p0_dmb_ishst(void) {
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void z8_p0_dmb_ishld(void) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}

static inline uint32_t z8_p0_ldar_u32(const volatile uint32_t *p) {
    return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE);
}

static inline void z8_p0_stlr_u32(volatile uint32_t *p, uint32_t v) {
    __atomic_store_n((uint32_t *)p, v, __ATOMIC_RELEASE);
}

#endif

/* ============================================================================
 * 3. Z8FaceP0ReidMbox ('P0RD' @ 0x0A1171F700, 512 B = 8 x 64 B lines)
 * ============================================================================ */

typedef struct z8_p0_reid_slot_snap {
    int32_t  gid;              /* +0x00 */
    uint16_t gen16;            /* +0x04 */
    uint8_t  ring_count;       /* +0x06 */
    uint8_t  size_tier;        /* +0x07 */
    int16_t  avg_fused_q15;    /* +0x08 */
    int16_t  avg_a1a_q15;      /* +0x0A */
    int16_t  cv_cx;            /* +0x0C */
    int16_t  cv_cy;            /* +0x0E */
    int16_t  cv_w;             /* +0x10 */
    int16_t  cv_h;             /* +0x12 */
    int8_t   top_person;       /* +0x14 */
    uint8_t  prio_rank;        /* +0x15 */
    uint8_t  veto_streak;      /* +0x16 */
    uint8_t  flags;            /* +0x17: bit0=valid, bit1=probed_now, bit2=torn, bit3=vetoed */
    uint32_t last_probe_fid;   /* +0x18 */
    uint16_t total_probes;     /* +0x1C */
    uint16_t _pad;             /* +0x1E */
} z8_p0_reid_slot_snap_t;

_Static_assert(sizeof(z8_p0_reid_slot_snap_t) == 32u, "z8_p0_reid_slot_snap_t must be 32 B");

/* Exact 32-byte wire decision layout inside Z8FaceP0ReidMbox (0 ABI break with Hook A0/A1!) */
typedef struct p0_reid_mbox_out {
    int32_t  active_gid;
    int32_t  active_person;
    int32_t  boost_gids[2];
    int16_t  active_avg_sim_q15;
    int16_t  challenger_avg_q15;
    int16_t  pred_cx;
    int16_t  pred_cy;
    uint32_t out_flags;
    uint8_t  state;
    uint8_t  blue_box_authorized;
    uint8_t  active_prio_rank;
    uint8_t  active_size_tier;
} p0_reid_mbox_out_t;

_Static_assert(sizeof(p0_reid_mbox_out_t) == 32u, "p0_reid_mbox_out_t must be exact 32 B");

typedef struct z8_face_p0_reid_mbox {
    /* Line 0 (+0x000..+0x03F): Writer = CPU0 / USB (Config Line) */
    uint32_t      magic;                 /* +0x000: 'P0RD' */
    uint32_t      abi_ver;               /* +0x004: 1 */
    uint32_t      cfg_gen;               /* +0x008: stlr published config generation */
    uint32_t      cfg_enable_mask;       /* +0x00C: Z8_P0_REID_CFG_EN_* */
    p0_reid_cfg_t cfg;                   /* +0x010..+0x03B (44 B exact) */
    uint32_t      cfg_pad;               /* +0x03C..+0x03F */

    /* Line 1 (+0x040..+0x07F): Writer = CPU1 (Even/Odd Seqlock Decision Line) */
    uint32_t      dec_seq;               /* +0x040: odd=writing, even=committed */
    uint32_t      frame_id;              /* +0x044: SubjectDb.frame_id for this step */
    uint64_t      now_us;                /* +0x048: worker timestamp (us) */
    p0_reid_mbox_out_t out;              /* +0x050..+0x06F (32 B exact) */
    uint16_t      active_gen16;          /* +0x070: SubjectGroup.generation_id & 0xFFFF */
    uint8_t       active_gen_valid;      /* +0x072: 1 if active_gen16 is valid */
    uint8_t       dec_pad;               /* +0x073 */
    uint32_t      birth_epoch;           /* +0x074: Z8_NF_RES_AF_RESET_EPOCH at publish */
    uint32_t      dec_reserved[2];       /* +0x078..+0x07F */

    /* Line 2 (+0x080..+0x0BF): Writer = CPU1 (Even/Odd Seqlock Telemetry Counters) */
    uint32_t      telem_seq;             /* +0x080: odd=writing, even=committed */
    uint32_t      telem_swaps;           /* +0x084 */
    uint32_t      telem_conflict_pauses; /* +0x088 */
    uint32_t      telem_revokes;         /* +0x08C */
    uint32_t      telem_cross_events;    /* +0x090 */
    uint32_t      telem_reacqs;          /* +0x094 */
    uint32_t      telem_tear_skips;      /* +0x098 */
    uint32_t      telem_dup_skips;       /* +0x09C */
    uint32_t      telem_pan_resets;      /* +0x0A0 */
    uint32_t      telem_gen_recycles;    /* +0x0A4 */
    uint32_t      telem_teleports;       /* +0x0A8 */
    uint32_t      telem_reserved[5];     /* +0x0AC..+0x0BF */

    /* Lines 3..7 (+0x0C0..+0x1FF, 320 B): Writer = CPU1 (Even/Odd Seqlock Per-Slot + Shadow Mirror) */
    uint32_t      slots_seq;             /* +0x0C0 */
    uint32_t      slot_count;            /* +0x0C4 */
    int16_t       shadow_cx_q2;          /* +0x0C8 */
    int16_t       shadow_cy_q2;          /* +0x0CA */
    int8_t        shadow_vx_q2;          /* +0x0CC */
    int8_t        shadow_vy_q2;          /* +0x0CD */
    uint8_t       shadow_coast_age;      /* +0x0CE */
    uint8_t       shadow_valid;          /* +0x0CF */
    uint32_t      shadow_bystander_mask; /* +0x0D0 */
    uint32_t      shadow_quar_valid_mask;/* +0x0D4 */
    int16_t       shadow_ref_w;          /* +0x0D8 */
    int16_t       shadow_ref_h;          /* +0x0DA */
    uint8_t       cross_window_active;   /* +0x0DC */
    uint8_t       active_rej_streak;     /* +0x0DD */
    uint8_t       pend_streak;           /* +0x0DE */
    uint8_t       conflict_miss_streak;  /* +0x0DF */
    int32_t       pend_gid;              /* +0x0E0 */
    int32_t       pend_person;           /* +0x0E4 */
    int32_t       last_vip_gid;          /* +0x0E8 */
    int32_t       cross_peer_gid;        /* +0x0EC */
    uint32_t      slots_hdr_res[4];      /* +0x0F0..+0x0FF */
    z8_p0_reid_slot_snap_t slots[P0_REID_MAX_SLOTS]; /* +0x100..+0x1BF (192 B) */
    uint32_t      slots_tail_res[16];    /* +0x1C0..+0x1FF (64 B) */
} Z8FaceP0ReidMbox;

_Static_assert(sizeof(Z8FaceP0ReidMbox) == 512u, "Z8FaceP0ReidMbox must be 512 B");
_Static_assert(offsetof(Z8FaceP0ReidMbox, dec_seq)   == 0x040u, "Decision line @ +0x040");
_Static_assert(offsetof(Z8FaceP0ReidMbox, telem_seq) == 0x080u, "Telem line @ +0x080");
_Static_assert(offsetof(Z8FaceP0ReidMbox, slots_seq) == 0x0C0u, "Slots line @ +0x0C0");
_Static_assert(offsetof(Z8FaceP0ReidMbox, slots)     == 0x100u, "Slots array @ +0x100");

/* Compact consumer snapshot for Hook A0 / Hook A1 / BlueBox (stack-friendly) */
typedef struct z8_p0_reid_dec_snap {
    uint32_t      dec_seq;
    uint32_t      frame_id;
    uint64_t      now_us;
    p0_reid_mbox_out_t out;
    uint16_t      active_gen16;
    uint8_t       active_gen_valid;
    uint8_t       _pad;
    uint32_t      birth_epoch;
} z8_p0_reid_dec_snap_t;

/* Lock-free bounded seqlock reader (max 4 retries, ZERO LL/SC, NEVER spins!) */
static inline int z8_p0_reid_mbox_read_dec(
    const volatile Z8FaceP0ReidMbox *mb,
    z8_p0_reid_dec_snap_t           *dst
) {
    if (!mb || !dst) return 0;
    if (z8_p0_ldar_u32(&mb->magic) != Z8_P0_REID_MBOX_MAGIC ||
        z8_p0_ldar_u32(&mb->abi_ver) != Z8_P0_MBOX_ABI_VER) {
        return 0;
    }
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        uint32_t s1 = z8_p0_ldar_u32(&mb->dec_seq);
        if (s1 == 0u || (s1 & 1u) != 0u) {
            continue;
        }
        z8_p0_dmb_ishld();
        dst->dec_seq          = s1;
        dst->frame_id         = mb->frame_id;
        dst->now_us           = mb->now_us;
        dst->out.active_gid          = mb->out.active_gid;
        dst->out.active_person       = mb->out.active_person;
        dst->out.boost_gids[0]       = mb->out.boost_gids[0];
        dst->out.boost_gids[1]       = mb->out.boost_gids[1];
        dst->out.active_avg_sim_q15  = mb->out.active_avg_sim_q15;
        dst->out.challenger_avg_q15  = mb->out.challenger_avg_q15;
        dst->out.pred_cx             = mb->out.pred_cx;
        dst->out.pred_cy             = mb->out.pred_cy;
        dst->out.out_flags           = mb->out.out_flags;
        dst->out.state               = mb->out.state;
        dst->out.blue_box_authorized = mb->out.blue_box_authorized;
        dst->out.active_prio_rank    = mb->out.active_prio_rank;
        dst->out.active_size_tier    = mb->out.active_size_tier;
        dst->active_gen16     = mb->active_gen16;
        dst->active_gen_valid = mb->active_gen_valid;
        dst->_pad             = 0u;
        dst->birth_epoch      = mb->birth_epoch;
        z8_p0_dmb_ishld();
        uint32_t s2 = z8_p0_ldar_u32(&mb->dec_seq);
        if (s1 == s2) {
            return 1;
        }
    }
    return 0;
}

/* ============================================================================
 * 4. Z8FaceP0A0Telem ('P0A0' @ 0x0A1171FA00, 192 B = 3 x 64 B cache lines)
 *    Native camera-frame telemetry owned STRICTLY by Hook A0 execution context
 *    (CPU0 Subject-Select callback):
 *      - Lines 0..1 (+0x000..+0x07F): EXCLUSIVELY written by Hook A0 (even/odd seqlock)
 *      - Line 2     (+0x080..+0x0BF): EXCLUSIVELY written by USB/HIL (reset_req_seq)
 *    NEVER touches CPU1-owned Z8FaceP0ReidMbox!
 * ============================================================================ */

typedef struct z8_face_p0_a0_telem {
    /* Line 0 (+0x000..+0x03F): Writer = Hook A0 (CPU0 Subject-Select callback ONLY) */
    uint32_t magic;                 /* +0x000: 'P0A0' */
    uint32_t abi_ver;               /* +0x004: 1 */
    uint32_t telem_seq;             /* +0x008: even/odd seqlock */
    uint32_t reset_ack_seq;         /* +0x00C: echoes Line 2 reset_req_seq after zeroing */
    uint32_t hook_calls;            /* +0x010: raw Mode-3 A0 callback invocations */
    uint32_t unique_fids;           /* +0x014: distinct frame_id count (deduplicated) */
    uint32_t p0_locked_fids;        /* +0x018: unique frames where P0_REID_MBOX == LOCKED */
    uint32_t a0_promoted_fids;      /* +0x01C: unique frames where A0 put VIP/HeadInd on primary */
    uint32_t head_redirect_fids;    /* +0x020: unique frames where inject_gid != target_gid (HeadInd) */
    uint32_t ss_disagree_fids;      /* +0x024: unique frames where P0 LOCKED but post SS != inject_gid */
    uint32_t cur_consec_disagree;   /* +0x028: current consecutive disagree unique frames */
    uint32_t max_consec_disagree;   /* +0x02C: peak consecutive disagree unique frames */
    uint32_t last_lock_to_ss_fids;  /* +0x030: frame_id - p0.frame_id when new lock synced to SS */
    uint32_t max_lock_to_ss_fids;   /* +0x034: peak lock-to-SS frame lag across unique transitions */
    uint32_t last_fid;              /* +0x038: most recent deduplicated frame_id */
    uint32_t first_ts_ms;           /* +0x03C: timestamp (ms) of first unique frame since reset */

    /* Line 1 (+0x040..+0x07F): Writer = Hook A0 (CPU0 Subject-Select callback ONLY) */
    uint32_t last_ts_ms;            /* +0x040: timestamp (ms) of latest unique frame */
    uint32_t last_lock_dec_seq;     /* +0x044: P0 dec_seq of latest lock observed */
    uint32_t lock_synced_dec_seq;   /* +0x048: P0 dec_seq once SS agreement recorded */
    int32_t  last_p0_gid;           /* +0x04C: latest P0 active_gid (-1 if not LOCKED) */
    int32_t  last_inject_gid;       /* +0x050: latest resolved inject_gid (-1 if none) */
    int32_t  last_post_ss_gid;      /* +0x054: latest post-callback native SS selected gid */
    uint32_t p0_unlocked_fids;      /* +0x058: unique frames where P0 == UNLOCKED */
    uint32_t p0_pause_fids;         /* +0x05C: unique frames where P0 == CONFLICT_PAUSE */
    uint32_t p0_coast_fids;         /* +0x060: unique frames where P0 == COASTING */
    uint32_t lock_sync_events;      /* +0x064: number of lock-to-SS sync transitions measured */
    uint32_t _pad1[6];              /* +0x068..+0x07F */

    /* Line 2 (+0x080..+0x0BF): Writer = USB / HIL Control ONLY */
    uint32_t reset_req_seq;         /* +0x080: bump with stlr to request A0 counter reset */
    uint32_t _pad2[15];             /* +0x084..+0x0BF */
} Z8FaceP0A0Telem;

_Static_assert(sizeof(Z8FaceP0A0Telem) == 192u, "Z8FaceP0A0Telem must be 192 B (3 x 64 B lines)");
_Static_assert(offsetof(Z8FaceP0A0Telem, last_ts_ms)    == 0x040u, "A0 telem Line 1 @ +0x040");
_Static_assert(offsetof(Z8FaceP0A0Telem, reset_req_seq) == 0x080u, "A0 telem Line 2 @ +0x080");

/* ============================================================================
 * 5. Host Test Bindings (Share Mock P0_REID_MBOX & P0_A0_TELEM)
 * ============================================================================ */

#if defined(Z8_FACEPRIO_HOST_TEST) || defined(Z8_CONC_HOST_TEST)
void z8_faceprio_worker_set_host_p0_reid_mbox(Z8FaceP0ReidMbox *mb);
void z8_faceprio_hook_set_host_p0_reid_mbox(Z8FaceP0ReidMbox *mb);
void z8_faceprio_hook_set_host_p0_a0_telem(Z8FaceP0A0Telem *tb);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_P0_MBOX_ABI_H */
