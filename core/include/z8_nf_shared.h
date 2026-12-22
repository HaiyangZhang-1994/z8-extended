/* SPDX-License-Identifier: GPL-3.0-only
 * Shared EL1 DRAM control & registry layout for Nikon Z8 C3.11 Pure-EL1 Unified Build
 * (v71r7-ai-ultimate-r103 / C 4.20: C 4.16 Native S&Q + r10.2 AI Ultimate + Native Blue Box
 *  + On-Camera Face Registration + Full Native Page 0x5D5 AI/Face Menu).
 *
 * Lives strictly inside boot-cleared DRAM tail 0xA1171B000..0xA1172B000 (64 KiB).
 * ZERO byte overlaps — verified by compile-time _Static_asserts!
 *
 * Clean Unified DRAM Map (0x0A1171B000..0x0A1172B000):
 *   0xA1171B000..0xA1171B04F : cardslot CSL1 state (80 B)
 *   0xA1171B050..0xA1171B063 : r18 standby quiesce & inflight counters (20 B)
 *   0xA1171B068..0xA1171B06B : cardslot manual drive override (0=Auto, 1=A, 2=B)
 *   0xA1171B080..0xA1171B087 : FxRegistry * shared between pb-fix37 & live_ui (8 B)
 *   0xA1171B090..0xA1171B0FF : Z8NfControlState (112 B, strictly below LIVE_TWIN)
 *   0xA1171B100..0xA1171B1FF : LIVE_TWIN (256 B)
 *   0xA1171B200..0xA1171B7FF : LIVE_PAIR_Q (1,536 B, 8-slot background 100LIVE_ pairing FIFO)
 *   0xA1171B800..0xA1171B8CF : Z8SqRuntimeState (208 B, C 4.16 Native S&Q; reserved 256 B -> B8FF)
 *   0xA1171B900..0xA1171B9FF : Z8FacePrioState (256 B, 'ZFP1' Face Priority & Re-ID seqlocks)
 *   0xA1171BA00..0xA1171BBFF : Z8AiUiState (512 B, 'ZAU1' Blue Box + Hotkey + Enroll + Menu Mirror)
 *   0xA1171BC00..0xA1171CD7F : Z8FaceGallery v1 (4,480 B, 'Z8FG' legacy FACEGAL.BIN compat)
 *   0xA1171CD80..0xA1171CD9F : Z8FpA0bHandoff (32 B, 'FA0B' r123 Hook A0b post-memcpy cmd=6 handoff)
 *   0xA1171CDA0..0xA1171CDDF : FPQG (64 B)
 *   0xA1171CE00..0xA1171CEFF : Z8AfB1State (256 B, 'AFB1' Hook B1 AF-ROI + Wave2 mbox)
 *   0xA1171CF00..0xA1171CF3F : Z8FpA0State (64 B, 'FPA0' Hook A0 handoff & shadow coast)
 *   0xA1171CF40..0xA1171CF7F : Z8FpDvMbox  (64 B, 'FPDV' single-writer Direct-Vision VIP mbox)
 *   0xA1171CF80..0xA1171D07F : Z8FpFaceTelem (256 B, 'FPST' per-face score telemetry)
 *   0xA1171D200..0xA1171D2FF : Z8AiResGuardState (256 B, 'RG45' zero-LL/SC resource guard)
 *   0xA1171D300..0xA1171D33F : Z8AiLoaderStageMeta (64 B, pending loader slot shadow metadata)
 *   0xA1171D340..0xA1171D37F : Z8C2VideoState (64 B, 'C2V1' Video Core 2 unlock telemetry & debounce)
 *   0xA1171D800..0xA1171DBFF : Z8CvThreshState (1,024 B, 'CVT1' ARM CV threshold & admission hook)
 *   0xA1171DC00..0xA1171E3FF : C2T timing (2,048 B)
 *   0xA1171E400..0xA1171E7FF : M1 ARM (1,024 B)
 *   0xA1171E800..0xA1171E81F : Slot 3 telemetry (32 B)
 *   0xA1171E840..0xA1171E87F : L0 tap sync (64 B)
 *   0xA1171E900..0xA1171F3FF : ZSP1 pol_cand_t cands[32] (2,816 B)
 *   0xA1171F400..0xA1171F4FF : Z8HdfAsyncTelem (256 B, 'HDA1' async background HDF telemetry; RO/plain stores)
 *   0xA1171F500..0xA1171F5FF : 'HIF1' 72 B RO sample tap (256 B slot, plain aligned stores, 0 LL/SC)
 *   0xA1171F600..0xA1171F6FF : Z8FaceP0UxMbox (256 B, 'P0UX' P0 UX bridge mailbox)
 *   0xA1171F700..0xA1171F8FF : Z8FaceP0ReidMbox (512 B, 'P0RD' P0 Re-ID FSM mailbox)
 *   0xA1171F900..0xA1171F9FF : Z8FaceP0GridState (256 B, 'P0GD' P0 2x4 Avatar Grid state)
 *   0xA1171FA00..0xA1171FBFF : Z8FaceP0A0Telem (192 B, 'P0A0') (512 B slot)
 *   0xA1171FC00..0xA1171FCFF : Z8P0DcfCapMbox (256 B, 'P0DC' Shoot-Photo DCF write-complete mbox)
 *   0xA1171FD00..0xA1171FD3F : Z8FpF2State (64 B, 256 B slot -> FDFF, 'FPF2' Native Photo f2 bindings)
 *   0xA1171FE00..0xA1171FEFF : Core 2 loader (C2L3)
 *   0xA1171FF00..0xA1171FFFF : Photo performance (FPT1)
 *   0xA11720000..0xA117243FF : AF mailboxes and rings, not general scratch
 *     0xA11723800..0xA11723FFF : Z8DiagAnchor ('ZDG1', 2,048 B, Phase 1/2 Black-Box Diagnostics)
 *   0xA11724400..0xA117244FF : Z8HilCtrlState (256 B, 'HIL1' USB HIL controller)
 *   0xA11724800..0xA11724BFF : ZFV1 + Z8EnrollSharedBlock + Z8_VOICE_ACTIVE_CTX_VA (1,024 B)
 *   0xA11724C00..0xA11724FFF : Z8AiHubState (1,024 B, 'AIH1' async loader + C2 async slot)
 *   0xA11725000..0xA1172517F : Z8SubjectPolicyState (384 B, 'ZSP1' SubjectPolicy v2)
 *   0xA11725180..0xA117251FF : Z8RouteBState (128 B, 'ZRB1' Route B QData hot-loader)
 *   0xA11725200..0xA1172AEFF : Z8L2RingTrace (23,808 B, 'L2T1' diagnostic ring trace)
 *   0xA1172AF00..0xA1172AFFF : Z8AiExtSlotsState (256 B, 'AIE1' extended AI slots)
 */
#ifndef Z8_NF_SHARED_H
#define Z8_NF_SHARED_H

#include <stddef.h>
#include <stdint.h>

#define Z8_NF_CARDSLOT_VA          UINT64_C(0xA1171B000)
#define Z8_NF_STANDBY_QUIESCE_VA   UINT64_C(0xA1171B050)
#define Z8_NF_WLM_INFLIGHT_VA      UINT64_C(0xA1171B054)
#define Z8_NF_PB_IO_INFLIGHT_VA    UINT64_C(0xA1171B058)
#define Z8_NF_STANDBY_EPOCH_VA     UINT64_C(0xA1171B05C)
#define Z8_NF_PB_MUX_SEQ_VA        UINT64_C(0xA1171B060)
#define Z8_NF_DRIVE_OVERRIDE_VA    UINT64_C(0xA1171B068)
#define Z8_NF_REGISTRY_ROOT_VA     UINT64_C(0xA1171B080)
#ifndef Z8_NF_CTRL_VA
#define Z8_NF_CTRL_VA              UINT64_C(0xA1171B090)
#endif

/* Unified non-overlapping subsystem runtime blocks */
#define Z8_NF_SQ_STATE_VA          UINT64_C(0xA1171B800) /* 208 B (reserved 256 B -> B8FF) */
#define Z8_NF_FACEPRIO_STATE_VA    UINT64_C(0xA1171B900) /* 256 B (-> B9FF)                */
#define Z8_NF_AI_UI_STATE_VA       UINT64_C(0xA1171BA00) /* 512 B (-> BBFF)                */
#define Z8_NF_FACEPRIO_GALLERY_VA  UINT64_C(0xA1171BC00) /* 4,480 B (-> CD7F)              */
#define Z8_NF_AF_B1_STATE_VA       UINT64_C(0xA1171CE00) /* 256 B (-> CEFF)                */
#define Z8_NF_AI_RES_GUARD_VA      UINT64_C(0xA1171D200) /* 256 B (-> D2FF, 'RG45')        */
#define Z8_NF_AI_LDR_STAGE_META_VA UINT64_C(0xA1171D300) /* 64 B  (-> D33F, shadow meta)   */
#define Z8_NF_C2_VIDEO_STATE_VA    UINT64_C(0xA1171D340) /* 64 B  (-> D37F, 'C2V1' C2 vid) */
#define Z8_NF_CV_THRESH_STATE_VA   UINT64_C(0xA1171D800) /* 1,024 B (-> DBFF)              */
#define Z8_NF_HDF_ASYNC_TELEM_VA   UINT64_C(0xA1171F400) /* 256 B (-> F4FF), 'HDA1' RO     */
#define Z8_NF_HIF_TAP_VA           UINT64_C(0xA1171F500) /* 256 B (-> F5FF), 'HIF1' RO     */
/* 0xA1171F600..0xA1171FCFF: P0UX (F600), P0RD (F700), P0GD (F900), P0A0 (FA00), P0DC (FC00) */
#define Z8_NF_FP_F2_STATE_VA       UINT64_C(0xA1171FD00) /* 64 B (-> FD3F, 256 B slot), 'FPF2', 0 LL/SC */
#include "z8_af_photo_layout.h"
_Static_assert(Z8_NF_FP_F2_STATE_VA + 256u <= Z8_NF_C2L3_STATE_VA, "FPF2 overlaps C2L3");
#define Z8_NF_DIAG_ANCHOR_VA       UINT64_C(0xA11723800) /* 2,048 B (-> 3FFF, 'ZDG1')      */
_Static_assert(UINT64_C(0xA11723780) <= Z8_NF_DIAG_ANCHOR_VA, "ZDG1 overlaps OSB1");
_Static_assert(Z8_NF_DIAG_ANCHOR_VA + 2048u <= UINT64_C(0xA11724400), "ZDG1 overlaps HIL1");
#define Z8_NF_AI_HUB_STATE_VA      UINT64_C(0xA11724C00) /* 1,024 B (-> 4FFF)              */
#define Z8_NF_SUBJ_POLICY_STATE_VA UINT64_C(0xA11725000) /* 384 B (-> 517F)                */
#define Z8_NF_ROUTE_B_STATE_VA     UINT64_C(0xA11725180) /* 128 B (-> 51FF)                */
#define Z8_NF_L2_TRACE_VA          UINT64_C(0xA11725200) /* 23,808 B (-> AEFF)             */
#define Z8_NF_AI_EXT_SLOTS_VA      UINT64_C(0xA1172AF00) /* 256 B (-> AFFF)                */

#ifndef Z8_NF_CTRL_MAGIC
#define Z8_NF_CTRL_MAGIC           UINT32_C(0x31464E5A)  /* 'ZNF1' */
#endif

/* Enabled module bits (Pure-EL1 module enable mask) */
#define Z8_NF_MOD_LIVEPHOTO        (1u << 0)
#define Z8_NF_MOD_FILMSIM          (1u << 1)
#define Z8_NF_MOD_LUT              (1u << 2)
#define Z8_NF_MOD_C64              (1u << 3)
#define Z8_NF_MOD_PORTRAIT         (1u << 4)
#define Z8_NF_MOD_SQ               (1u << 5)
#define Z8_NF_MOD_FACEPRIO         (1u << 6)
#define Z8_NF_MOD_SUBJ_POLICY      (1u << 7)
#define Z8_NF_MOD_AF_B1            (1u << 8)
#define Z8_NF_MOD_ALL              0x1FFu

/* Boot phases */
#define Z8_NF_BOOT_PENDING         0u
#define Z8_NF_BOOT_PROBING         1u
#define Z8_NF_BOOT_ACTIVE          2u
#define Z8_NF_BOOT_BYPASS          3u

/* Safe bypass reasons */
#define Z8_NF_BYPASS_NONE          0u
#define Z8_NF_BYPASS_NO_CARD       1u
#define Z8_NF_BYPASS_SAFE_FLAG     2u

/* Deferred save/action request flags (processed on CPU2 prio-30 worker) */
#define Z8_NF_SAVE_LIVEPHOTO       (1u << 0)
#define Z8_NF_SAVE_FILMSIM         (1u << 1)
#define Z8_NF_SAVE_LUT             (1u << 2)
#define Z8_NF_SAVE_SLTCARD         (1u << 3)
#define Z8_NF_SAVE_PORTRAIT        (1u << 4)
#define Z8_NF_ACT_C64_SYNC         (1u << 5)
#define Z8_NF_ACT_XM6_DIAG         (1u << 6)
#define Z8_NF_ACT_RESET_ALL        (1u << 7)
#define Z8_NF_ACT_INIT_DIR         (1u << 8)
#define Z8_NF_ACT_REPROBE          (1u << 9)
#define Z8_NF_ACT_FLUSH_LP_LOG     (1u << 10)
#define Z8_NF_SAVE_FLMREC          (1u << 11)
#define Z8_NF_SAVE_SQ              (1u << 12)
#define Z8_NF_SAVE_FACEPRIO        (1u << 13)
#define Z8_NF_SAVE_AFOPT           (1u << 14)
#define Z8_NF_SAVE_FACEGAL         (1u << 15)
#define Z8_NF_ACT_RELOAD_FACE      (1u << 16)
#define Z8_NF_ACT_FACE_START       (1u << 17)
#define Z8_NF_SAVE_FACEVAULT       (1u << 18)
#define Z8_NF_ACT_C64_SEL_FLUSH    (1u << 19)
#define Z8_NF_ACT_DIAG_FLUSH       (1u << 20)
_Static_assert((Z8_NF_ACT_DIAG_FLUSH & UINT32_C(0x000FFFFF)) == 0u,
               "Z8_NF_ACT_DIAG_FLUSH must be disjoint from bits 0..19");

/* C64 status codes */
#define Z8_NF_C64_IDLE             0u
#define Z8_NF_C64_LOADING          1u
#define Z8_NF_C64_READY            2u
#define Z8_NF_C64_EMPTY            3u
#define Z8_NF_C64_ERR              4u
#define Z8_NF_C64_DISABLED         5u

/* XM6 self-test UI states */
#define Z8_NF_XM6_DIAG_IDLE        0u
#define Z8_NF_XM6_DIAG_RUNNING     1u
#define Z8_NF_XM6_DIAG_PASS        2u
#define Z8_NF_XM6_DIAG_FAIL        3u

/* Fixed Z8 C3.11 DRAM hardware gates (same addresses as Stage 0 stubs) */
#define Z8_NF_SLOTS_LIMIT_VA       UINT64_C(0xA116D3400)
#define Z8_NF_SLOTS_HIDE_C20_VA    UINT64_C(0xA116D3404)
#define Z8_NF_PORTRAIT_GATE_VA     UINT64_C(0xA116D3480)
#define Z8_NF_SLOTS_INVALIDATE     UINT64_C(0x40B53400)

typedef struct {
    uint32_t  magic;            /* +0x00: Z8_NF_CTRL_MAGIC once initialized */
    uint32_t  boot_phase;       /* +0x04: Z8_NF_BOOT_* */
    uint32_t  safe_bypass;      /* +0x08: 1 = dormant safe bypass */
    uint32_t  bypass_reason;    /* +0x0C: Z8_NF_BYPASS_* */
    uint32_t  enabled_mask;     /* +0x10: Z8_NF_MOD_* */
    uint32_t  active_drive;     /* +0x14: 0=none, 1='A', 2='B' */
    uint32_t  preferred_drive;  /* +0x18: 0=Auto, 1=CFx(A), 2=SD(B) */
    uint32_t  c64_limit;        /* +0x1C: 9 (off), 32, or 64 */
    uint32_t  c64_used_slots;   /* +0x20: populated extended slots (0..110) */
    uint32_t  c64_head_gen;     /* +0x24: SC*.REC head generation */
    uint32_t  c64_commits;      /* +0x28: SC*.REC commit count */
    uint32_t  c64_status;       /* +0x2C: Z8_NF_C64_* */
    uint32_t  portrait_on;      /* +0x30: mirror of 0xA116D3480 */
    uint32_t  save_dirty_mask;  /* +0x34: Z8_NF_SAVE_* / Z8_NF_ACT_* */
    uint32_t  cfg_saves_ok;     /* +0x38: completed config saves */
    uint32_t  cfg_saves_err;    /* +0x3C: failed config saves */
    uint32_t  xm6_diag_state;   /* +0x40: Z8_NF_XM6_DIAG_* */
    uint32_t  xm6_diag_mask;    /* +0x44: passed_mask (0..15) */
    uint32_t  card_change_seen; /* +0x48: card re-probe count */
    uint32_t  boot_cfg_loaded;  /* +0x4C: bitmask of loaded configs */
    uintptr_t ext_cfg_ctx;      /* +0x50: ExtCfgCtx * (heap) */
    uintptr_t ext_ui_ctx;       /* +0x58: ExtUiCtx * (heap) */
    uint32_t  init_dir_err;     /* +0x60: last mkdir error (0=ok) */
    uint32_t  reserved[3];      /* +0x64..+0x6F: [0]=FacePrio mode (0xA1171B0F4), [1]=AF reset epoch (0xA1171B0F8), [2]=Core2/Bird menu word (0xA1171B0FC) */
} Z8NfControlState;

#define Z8_NF_RES_FP_MODE_MIRROR   0u
#define Z8_NF_RES_AF_RESET_EPOCH   1u
#define Z8_NF_RES_C2_MENU_WORD     2u

/* Packed atomic Core 2 HD Sub-NPU & Bird Radar menu word (VA 0x0A1171B0FC):
 *   [3:0]   c2_hd_mode      (0=Off, 1=Auto[All], 2=Birds, 3=People, 4=Auto480)
 *   [7:4]   bird_model_mode (0=Balanced V4 PCNNP744.BIN, 1=Radar PCNNP74R.BIN)
 *   [8]     radar_fallback  (1=PCNNP74R.BIN missing -> fell back to PCNNP744.BIN)
 *   [9]     radar_loaded    (1=PCNNP74R.BIN active in IPU0 Bird744 slot)
 *   [10]    req_override    (1=card M1DIAG.REQ lab override active)
 *   [11]    bird_reload_req (1=pending live hot-reload of Z8_AI_SLOT_BIRD744)
 *   [23:16] menu_epoch      (8-bit monotonic counter bumped on every menu toggle) */
#define Z8_NF_C2_MODE_MASK         0x0000000Fu
#define Z8_NF_C2_BIRD_MDL_SHIFT    4u
#define Z8_NF_C2_BIRD_MDL_MASK     0x000000F0u
#define Z8_NF_C2_BIT_RADAR_FB      (1u << 8)
#define Z8_NF_C2_BIT_RADAR_LIVE    (1u << 9)
#define Z8_NF_C2_BIT_REQ_OVRD      (1u << 10)
#define Z8_NF_C2_BIT_BIRD_RELOAD   (1u << 11)
#define Z8_NF_C2_EPOCH_SHIFT       16u
#define Z8_NF_C2_EPOCH_MASK        0x00FF0000u

static inline uint32_t z8_nf_c2_word_mode(uint32_t w)      { return w & Z8_NF_C2_MODE_MASK; }
static inline uint32_t z8_nf_c2_word_bird_mdl(uint32_t w)  { return (w & Z8_NF_C2_BIRD_MDL_MASK) >> Z8_NF_C2_BIRD_MDL_SHIFT; }
static inline uint32_t z8_nf_c2_word_epoch(uint32_t w)     { return (w & Z8_NF_C2_EPOCH_MASK) >> Z8_NF_C2_EPOCH_SHIFT; }

_Static_assert(sizeof(Z8NfControlState) == 112u, "Z8NfControlState must be 112 B");
_Static_assert(offsetof(Z8NfControlState, ext_cfg_ctx) == 0x50u, "ext_cfg_ctx offset");

#ifdef V71R7_HOST_TEST
extern Z8NfControlState z8_nf_host_ctrl;
static inline volatile Z8NfControlState *z8_nf_ctrl(void) {
    return &z8_nf_host_ctrl;
}
#else
static inline volatile Z8NfControlState *z8_nf_ctrl(void) {
    return (volatile Z8NfControlState *)(uintptr_t)Z8_NF_CTRL_VA;
}
#endif

static inline int z8_nf_mod_enabled(uint32_t bit) {
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC) return 0;
    if (__atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE) != 0u) return 0;
    return (__atomic_load_n(&c->enabled_mask, __ATOMIC_ACQUIRE) & bit) != 0u;
}

static inline int z8_nf_is_safe_bypass(void) {
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC) return 1;
    return __atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE) != 0u;
}

/* ============================================================================
 * Native Photo f2 Custom Controls (shooting) Face Priority Binding State
 * Lives strictly inside boot-cleared DRAM 0xA1171FD00..0xA1171FD3F (64 B,
 * strictly disjoint from P0UX @ F600, P0RD @ F700, P0GD @ F900, P0A0 @ FA00,
 * and P0DC @ FC00). Accessed exclusively with plain acquire/release (0 LL/SC).
 * ============================================================================ */
#define Z8_FP_F2_STATE_MAGIC       UINT32_C(0x32465046)  /* 'FPF2' */
#define Z8_FP_F2_BTN_COUNT         16u
#define Z8_FP_F2_BTN_VALID_MASK    UINT32_C(0xFFFF)

typedef struct {
    uint32_t magic;            /* +0x00: 'FPF2' (0x32465046)                          */
    uint32_t active_bank;      /* +0x04: Nikon Custom Settings Bank 0..3 (0x06001700) */
    uint32_t f2_btn_mask[4];   /* +0x08..+0x17: Per-bank A/B/C/D 16-bit button masks  */
    uint32_t sync_count;       /* +0x18: Diagnostic counter of NVRAM syncs            */
    uint32_t heal_count;       /* +0x1C: Diagnostic counter of self-healed bits       */
    uint32_t reserved[8];      /* +0x20..+0x3F: Future expansion (e.g., Photo f1)     */
} Z8FpF2State;
_Static_assert(sizeof(Z8FpF2State) == 64u, "Z8FpF2State must be 64 B");
_Static_assert(offsetof(Z8FpF2State, f2_btn_mask) == 0x08u, "f2_btn_mask offset");
_Static_assert(offsetof(Z8FpF2State, sync_count) == 0x18u, "sync_count offset");

#ifdef V71R7_HOST_TEST
extern Z8FpF2State z8_fp_f2_host_state;
static inline volatile Z8FpF2State *z8_fp_f2_state(void) {
    return &z8_fp_f2_host_state;
}
#else
static inline volatile Z8FpF2State *z8_fp_f2_state(void) {
    return (volatile Z8FpF2State *)(uintptr_t)Z8_NF_FP_F2_STATE_VA;
}
#endif

#endif /* Z8_NF_SHARED_H */
