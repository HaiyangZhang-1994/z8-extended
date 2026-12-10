/* SPDX-License-Identifier: MIT
 * Shared EL1 DRAM control & registry layout for Nikon Z8 C3.11 Zero-Fenestra build.
 * Lives strictly inside boot-cleared DRAM tail 0xA1171B000..0xA1172B000 (64 KiB).
 *
 * Map:
 *   0xA1171B000..0xA1171B04F : cardslot CSL1 state (80 B)
 *   0xA1171B050..0xA1171B063 : r18 standby quiesce & inflight counters (20 B)
 *   0xA1171B068..0xA1171B06B : cardslot manual drive override (0=Auto, 1=A, 2=B)
 *   0xA1171B080..0xA1171B087 : FxRegistry * shared between pb-fix37 & live_ui (8 B)
 *   0xA1171B090..0xA1171B0FF : NfControlState (112 B, strictly below LIVE_TWIN @ 0xA1171B100)
 *   0xA1171B100..0xA1171B1FF : LIVE_TWIN (256 B)
 *   0xA1171B200..0xA1171B7FF : LIVE_PAIR_Q (1,536 B, 8-slot background 100LIVE_ pairing FIFO)
 *   0xA1171B800..0xA1171B8CF : Z8SqRuntimeState (208 B, Slow & Quick Motion + native g2/g1 + REC UI orient lock)
 */
#ifndef Z8_NF_SHARED_H
#define Z8_NF_SHARED_H

#include <stddef.h>
#include <stdint.h>

#define Z8_NF_CARDSLOT_VA        UINT64_C(0xA1171B000)
#define Z8_NF_STANDBY_QUIESCE_VA UINT64_C(0xA1171B050)
#define Z8_NF_WLM_INFLIGHT_VA    UINT64_C(0xA1171B054)
#define Z8_NF_PB_IO_INFLIGHT_VA  UINT64_C(0xA1171B058)
#define Z8_NF_STANDBY_EPOCH_VA   UINT64_C(0xA1171B05C)
#define Z8_NF_PB_MUX_SEQ_VA      UINT64_C(0xA1171B060)
#define Z8_NF_DRIVE_OVERRIDE_VA  UINT64_C(0xA1171B068)
#define Z8_NF_REGISTRY_ROOT_VA   UINT64_C(0xA1171B080)
#define Z8_NF_CTRL_VA            UINT64_C(0xA1171B090)
#define Z8_NF_SQ_STATE_VA        UINT64_C(0xA1171B800)

#define Z8_NF_CTRL_MAGIC         UINT32_C(0x31464E5A) /* 'ZNF1' */

/* Enabled module bits (replaces Fenestra Core 0x401ccde4) */
#define Z8_NF_MOD_LIVEPHOTO      (1u << 0)
#define Z8_NF_MOD_FILMSIM        (1u << 1)
#define Z8_NF_MOD_LUT            (1u << 2)
#define Z8_NF_MOD_C64            (1u << 3)
#define Z8_NF_MOD_PORTRAIT       (1u << 4)
#define Z8_NF_MOD_SQ             (1u << 5)
#define Z8_NF_MOD_ALL            0x3Fu

/* Boot phases */
#define Z8_NF_BOOT_PENDING       0u
#define Z8_NF_BOOT_PROBING       1u
#define Z8_NF_BOOT_ACTIVE        2u
#define Z8_NF_BOOT_BYPASS        3u

/* Safe bypass reasons */
#define Z8_NF_BYPASS_NONE        0u
#define Z8_NF_BYPASS_NO_CARD     1u
#define Z8_NF_BYPASS_SAFE_FLAG   2u

/* Deferred save/action request flags (processed on CPU2 prio-30 worker) */
#define Z8_NF_SAVE_LIVEPHOTO     (1u << 0)
#define Z8_NF_SAVE_FILMSIM       (1u << 1)
#define Z8_NF_SAVE_LUT           (1u << 2)
#define Z8_NF_SAVE_SLTCARD       (1u << 3)
#define Z8_NF_SAVE_PORTRAIT      (1u << 4)
#define Z8_NF_ACT_C64_SYNC       (1u << 5)
#define Z8_NF_ACT_XM6_DIAG       (1u << 6)
#define Z8_NF_ACT_RESET_ALL      (1u << 7)
#define Z8_NF_ACT_INIT_DIR       (1u << 8)
#define Z8_NF_ACT_REPROBE        (1u << 9)
#define Z8_NF_ACT_FLUSH_LP_LOG   (1u << 10)
#define Z8_NF_SAVE_FLMREC        (1u << 11)
#define Z8_NF_SAVE_SQ            (1u << 12)

/* C64 status codes */
#define Z8_NF_C64_IDLE           0u
#define Z8_NF_C64_LOADING        1u
#define Z8_NF_C64_READY          2u
#define Z8_NF_C64_EMPTY          3u
#define Z8_NF_C64_ERR            4u
#define Z8_NF_C64_DISABLED       5u

/* XM6 self-test UI states */
#define Z8_NF_XM6_DIAG_IDLE      0u
#define Z8_NF_XM6_DIAG_RUNNING   1u
#define Z8_NF_XM6_DIAG_PASS      2u
#define Z8_NF_XM6_DIAG_FAIL      3u

/* Fixed Z8 C3.11 DRAM hardware gates (same addresses as Stage 0 stubs) */
#define Z8_NF_SLOTS_LIMIT_VA     UINT64_C(0xA116D3400)
#define Z8_NF_PORTRAIT_GATE_VA   UINT64_C(0xA116D3480)
#define Z8_NF_SLOTS_INVALIDATE   UINT64_C(0x40B53400)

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
    uint32_t  reserved[3];      /* +0x64..+0x6F (ends at 0xA1171B0FF < LIVE_TWIN 0xA1171B100) */
} Z8NfControlState;

_Static_assert(sizeof(Z8NfControlState) == 112u, "Z8NfControlState must be 112 bytes (disjoint from LIVE_TWIN @ +0x100)");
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

/* Lock-free O(1) module active check (replaces Fenestra 0x401ccde4).
 * Returns 0 before boot probe completes, under No-Card / SAFE.FLAG safe bypass,
 * or if the specific module bit is disabled. */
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

#endif /* Z8_NF_SHARED_H */
