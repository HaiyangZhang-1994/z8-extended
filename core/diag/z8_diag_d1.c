/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 Diagnostic Firmware 04.71.d1 — Phase 1 Black-Box Diagnostics Core
 *
 * Implements Phase 1 Anti-Battery-Pull Fault/Crash Black-Box:
 *   - .core2_hd.diag      (Z8_DIAG_SEC_HOT)  : lock-free EVA/EVB writers, early boot,
 *                                              short-code formatter, UI refresh token,
 *                                              whitelist ERR package serializer
 *   - .reserve_slot_d.diag(Z8_DIAG_SEC_IO)   : SESS_0/1.BIN, ERR_0..7.BIN (.TMP -> remove
 *                                              -> rename), boot .TMP recovery
 *   - .reserve_lang_b.diag(Z8_DIAG_SEC_POLL) : 1 Hz delta poller, 5 s STALL detector,
 *                                              ring snapshots, §5.4 post-save recovery
 *
 * Bare-metal invariants:
 *   - ZERO writable .data / .bss globals (all state in ZDG1 @ 0x0A11723800 + 48 KiB heap)
 *   - ZERO FP, ZERO SIMD, ZERO Q-spills, ZERO Split-LL/SC
 *   - Dormant under SAFE.FLAG (0 heap alloc, 0 card writes)
 */
#include <stddef.h>
#include <stdint.h>
#ifdef Z8_DIAG_HOST_TEST
#include <sched.h>
#endif

#include "z8_diag_d1.h"
#include "z8_nf_shared.h"
#include "z8_p0_dcf_cap.h"
#include "z8_pbface.h"

/* ============================================================================
 * 1. Verified Bare-Metal Addresses & Struct Offsets
 * ============================================================================ */

#define DIAG_FN(addr, type) ((type)(uintptr_t)(addr))
#define ROM_CARD_OPEN    DIAG_FN(UINT64_C(0x402DD4F8), int32_t  (*)(const char *, uint32_t, uint32_t))
#define ROM_CARD_CLOSE   DIAG_FN(UINT64_C(0x402DD558), uint32_t (*)(int32_t))
#define ROM_CARD_READ    DIAG_FN(UINT64_C(0x402DD6C8), uint32_t (*)(int32_t, void *, uint32_t, uint32_t *))
#define ROM_CARD_WRITE   DIAG_FN(UINT64_C(0x402DD78C), uint32_t (*)(int32_t, const void *, uint32_t, uint32_t *, void *))
#define ROM_CARD_RENAME  DIAG_FN(UINT64_C(0x402DD9FC), uint32_t (*)(const char *, const char *))
#define ROM_CARD_REMOVE  DIAG_FN(UINT64_C(0x402DDA4C), uint32_t (*)(const char *))
#define ROM_CARD_MKDIR   DIAG_FN(UINT64_C(0x402DDBDC), uint32_t (*)(const char *))
#define ROM_DIR_CLOSE    DIAG_FN(UINT64_C(0x402DDD6C), uint32_t (*)(int32_t))
/* Direct physical card trampolines in cardslot cave (bypass hook_open / hook_opendir redirection!) */
#define ROM_RAW_OPEN     DIAG_FN(UINT64_C(0x401FE300), int32_t  (*)(const char *, uint32_t, uint32_t))
#define ROM_RAW_OPENDIR  DIAG_FN(UINT64_C(0x401FE318), uint32_t (*)(const char *, int32_t *))
#define ROM_HEAP_ALLOC   DIAG_FN(UINT64_C(0x40D2C408), void *(*)(uint32_t, uint32_t))
#define ROM_DLY_TSK      DIAG_FN(UINT64_C(0x40187B00), int32_t (*)(uint32_t))
#define ROM_DCACHE_CIVAC DIAG_FN(UINT64_C(0x40D2B9C8), int (*)(void *, uint32_t))

#define DIAG_TAIL_BASE_VA      UINT64_C(0x0A1171B000)
#define DIAG_VA_PV_TELEM       UINT64_C(0x0A11640180)
#define DIAG_VA_FX_RING        UINT64_C(0x0A11641000)
#define DIAG_VA_C2_BASE        UINT64_C(0x0A02E7FA64)
#define DIAG_VA_C2_MB          UINT64_C(0x0A02E80200)
#define DIAG_VA_C2_FW2         UINT64_C(0x0A02E803EA)
#define DIAG_VA_C2_FAULT       UINT64_C(0x0A02E803EE)
#define DIAG_VA_PHOTO_VID_SW   UINT64_C(0x0A03D7C94C)
#define DIAG_VA_SUBJ_PHOTO     UINT64_C(0x0A03D48520)
#define DIAG_VA_SUBJ_VIDEO     UINT64_C(0x0A03D5C25C)
#define DIAG_VA_AF_AREA_PHOTO  UINT64_C(0x0A03D484A0)
#define DIAG_VA_FOCUS_MODE     UINT64_C(0x0A038FBC58)
#define DIAG_VA_PIC_REVIEW     UINT64_C(0x0A03D47F14)
#define DIAG_VA_C64_PHOTO_PC   UINT64_C(0x0A02983CF8)
#define DIAG_VA_C64_VIDEO_PC   UINT64_C(0x0A02983CFC)
#define DIAG_VA_AF_IN_FOCUS    UINT64_C(0x0A037DBED0)
#define DIAG_VA_PHYS_REG_A     UINT64_C(0x17A00044)
#define DIAG_VA_PHYS_REG_B     UINT64_C(0x17A0000C)
#define DIAG_VA_FPF2_STATE     UINT64_C(0x0A1171FD00)
#define DIAG_VA_PB_IO_INFLIGHT UINT64_C(0x0A1171B058)

#define MAGIC_CSL1   UINT32_C(0x314C5343)
#define MAGIC_ZSQ1   UINT32_C(0x3151535A)
#define MAGIC_ZFP1   UINT32_C(0x3150465A)
#define MAGIC_ZAU1   UINT32_C(0x3155415A)
#define MAGIC_RG45   UINT32_C(0x35344752)
#define MAGIC_HDA1   UINT32_C(0x31414448)
#define MAGIC_P0UX   UINT32_C(0x58553050)
#define MAGIC_P0DC   UINT32_C(0x43443050)
#define MAGIC_C2L3   UINT32_C(0x334C3243)
#define MAGIC_AIH1   UINT32_C(0x31484941)
#define MAGIC_AIE1   UINT32_C(0x31454941)
#define MAGIC_V717   UINT32_C(0x56373137)
#define MAGIC_PVTR   UINT32_C(0x52545650)
#define MAGIC_LAR1   UINT32_C(0x4C415231)
#define MAGIC_Z8BN   UINT32_C(0x4E42385A)
#define MAGIC_ASY1   UINT32_C(0x31595341)
#define MAGIC_M1B1   UINT32_C(0x3142314D)
#define MAGIC_AHD1   UINT32_C(0x31444841)
#define MAGIC_FC2Z   UINT32_C(0x5A324346)
#define MAGIC_AC2Z   UINT32_C(0x5A324341)
#define MAGIC_ZRB1   UINT32_C(0x3142525A)
#define MAGIC_ZSP1   UINT32_C(0x3150535A)
#define MAGIC_CVT1   UINT32_C(0x31545643)
#define MAGIC_B1L4   UINT32_C(0x344C3142)
#define MAGIC_OSB1   UINT32_C(0x3142534F)
#define MAGIC_PLN1   UINT32_C(0x314E4C50)

#define DIAG_REL_CVT1        0x2800u /* 0x0A1171D800 (256 B prefix of 1024 B) */
#define DIAG_REL_M1B1        0x3400u /* 0x0A1171E400 (1024 B)                 */
#define DIAG_REL_FC2Z        0x7700u /* 0x0A11722700 (512 B)                  */
#define DIAG_REL_ASY1        0x7D00u /* 0x0A11722D00 (256 B)                  */
#define DIAG_REL_AHD1        0x7E00u /* 0x0A11722E00 (2112 B)                 */
#define DIAG_REL_B1L4_MBOX   0x8700u /* 0x0A11723700 (32 B, magic @ +0x04)    */
#define DIAG_REL_B1L4_TELEM  0x8720u /* 0x0A11723720 (16 B)                   */
#define DIAG_REL_OSB1        0x8740u /* 0x0A11723740 (64 B)                   */
#define DIAG_REL_PLN1        0x8780u /* 0x0A11723780 (64 B)                   */
#define DIAG_REL_AC2Z        0x9000u /* 0x0A11724000 (512 B)                  */
#define DIAG_REL_ZSP1        0xA000u /* 0x0A11725000 (384 B)                  */
#define DIAG_REL_ZRB1        0xA180u /* 0x0A11725180 (128 B)                  */

#define OFF_AIH_LDR_STATE       0x008u
#define OFF_AIH_CHUNKS_READ     0x054u
#define OFF_AIH_QUIESCE_WAITS   0x060u
#define OFF_AIH_COMMIT_TOTAL    0x064u
#define OFF_AIH_ROLLBACK_TOTAL  0x068u
#define OFF_AIH_SAFE_LATCH      0x078u
#define OFF_AIH_ROUTER_REASON   0x084u
#define OFF_AIH_BREAKER         0x0A4u
#define OFF_AIH_QMASK           0x124u
#define OFF_AIH_QDRV            0x128u
#define OFF_AIH_SLOTS           0x140u
#define STRIDE_AIH_SLOT         0x060u
#define OFF_AIH_SLOT_STATE      0x004u
#define OFF_AIH_SLOT_ERR        0x00Cu
#define OFF_AIH_SLOT_BYTES      0x02Cu
#define OFF_AIH_SLOT_CRC        0x03Cu
#define OFF_AIH_SLOT_RBPEND     0x054u

#define OFF_AIE_SLOTS           0x020u
#define STRIDE_AIE_SLOT         0x038u
#define OFF_AIE_SLOT_STATE      0x008u
#define OFF_AIE_SLOT_BYTES      0x020u
#define OFF_AIE_SLOT_CRC        0x02Cu
#define OFF_AIE_SLOT_RBPEND_B   0x036u
#define OFF_AIE_SLOT_ERR_B      0x037u

#define AI_LDR_IDLE             0u
#define AI_LDR_WAIT_Q_ROLLBACK  4u
#define AI_SLOT_COMMITTED       3u
#define AI_SLOT_ROLLING_BACK    4u

#define OFF_LR_TASK_ERR         1736u
#define OFF_LR_POLL_CNT         1752u
#define OFF_LR_WRITER_ACTIVE    1784u
#define OFF_LR_TX_CNT           1952u
#define OFF_LR_TX_ERR           1956u
#define OFF_LR_ENC_TGT          2696u
#define OFF_LR_ENC_DONE         2700u
#define OFF_LR_LOG_ERR          19280u

enum diag_blk_id {
    BLK_CSL1 = 0, BLK_STBY, BLK_ZNF1, BLK_ZSQ1, BLK_ZFP1, BLK_ZAU1,
    BLK_AFB1, BLK_RG45, BLK_LDRM, BLK_C2V1, BLK_SLOT3, BLK_HDA1,
    BLK_P0UX, BLK_P0DC, BLK_C2L3, BLK_FPT1, BLK_BHAF, BLK_AIH1, BLK_AIE1,
    BLK_COUNT
};

static const Z8_DIAG_RODATA uint16_t k_blk_rel[BLK_COUNT] = {
    0x0000u, 0x0050u, 0x0090u, 0x0800u, 0x0900u, 0x0A00u,
    0x1E00u, 0x2200u, 0x2300u, 0x2340u, 0x3800u, 0x4400u,
    0x4600u, 0x4C00u, 0x4E00u, 0x4F00u, 0x5000u, 0x9C00u, 0xFF00u
};

static const Z8_DIAG_RODATA uint32_t k_blk_tag[BLK_COUNT] = {
    Z8_DIAG_TLV_CSL1, Z8_DIAG_TLV_STBY, Z8_DIAG_TLV_ZNF1, Z8_DIAG_TLV_ZSQ1,
    MAGIC_ZFP1,       MAGIC_ZAU1,       Z8_DIAG_TLV_AFB1, Z8_DIAG_TLV_RG45,
    Z8_DIAG_TLV_LDRM, Z8_DIAG_TLV_C2V1, 0u,               Z8_DIAG_TLV_HDA1,
    Z8_DIAG_TLV_P0UX, Z8_DIAG_TLV_P0DC, Z8_DIAG_TLV_C2L3, Z8_DIAG_TLV_FPT1,
    Z8_DIAG_TLV_BHAF, Z8_DIAG_TLV_AIH1, Z8_DIAG_TLV_AIE1
};

/* Bitmask of BLK_* entries whose first u32 must equal k_blk_tag[id] in diag_blk_ok() */
#define DIAG_BLK_MAGIC_MASK ( \
    (1u << BLK_CSL1) | (1u << BLK_ZNF1) | (1u << BLK_ZSQ1) | (1u << BLK_ZFP1) | \
    (1u << BLK_ZAU1) | (1u << BLK_RG45) | (1u << BLK_HDA1) | (1u << BLK_P0UX) | \
    (1u << BLK_P0DC) | (1u << BLK_C2L3) | (1u << BLK_AIH1) | (1u << BLK_AIE1))

/* ============================================================================
 * 1.5 Compact Packed Read-Only String Pool (single ADRP base in .rodata.diag)
 * ============================================================================ */

typedef struct {
    char hex[17];
    char suf[28];
    char none[5];
    char c2[5];
    char s3[5];
    char fwext[9];
    char diag[5];
    char sess0[16];
    char errtmp[17];
    char err0[15];
    char noheal[12];
    char fwver[9];
    char lastop[17];
    char cpu2hung[10];
} DiagStrPool;

static const Z8_DIAG_RODATA DiagStrPool k_sp = {
    "0123456789ABCDEF",
    "NOT_SAVED\0WAIT\0SAVED\0IO_ERR",
    "NONE",
    " C2:",
    " S3:",
    ":\\FWEXT\\",
    "DIAG",
    "DIAG\\SESS_0.BIN",
    "DIAG\\ERR_NEW.TMP",
    "DIAG\\ERR_0.BIN",
    "NO_HEAL.REQ",
    Z8_DIAG_FW_VER_STR,
    "DIAG\\LAST_OP.BIN",
    "CPU2_HUNG"
};

#define SP_HEX      (k_sp.hex)
#define SP_SUF_BASE (k_sp.suf)
#define SP_NONE     (k_sp.none)
#define SP_C2       (k_sp.c2)
#define SP_S3       (k_sp.s3)
#define SP_FWEXT    (k_sp.fwext)
#define SP_DIAG     (k_sp.diag)
#define SP_SESS0    (k_sp.sess0)
#define SP_ERRTMP   (k_sp.errtmp)
#define SP_ERR0     (k_sp.err0)
#define SP_NOHEAL   (k_sp.noheal)
#define SP_FWVER    (k_sp.fwver)
#define SP_LASTOP   (k_sp.lastop)
#define SP_CPU2HUNG (k_sp.cpu2hung)

#ifndef Z8_DIAG_HOST_TEST
extern void     *live_ui_engine_get(void);
extern int       live_dcf_burst_active(uint64_t now_us_in, uint32_t quiet_ms);
extern void      live_ui_diag_read_usb_stby(uint32_t *usb_out, uint32_t *stby_out);
extern void      ext_cfg_diag_fill_ecfg(Z8DiagTlvEcfg *out);
extern void      z8_allinone_ensure_face_models_queued(char drive_letter);
extern uint64_t  v71r7_flight_ticks(void);
extern uint32_t  v71r7_flight_write_crash_log(const char *reason, uint64_t now_tick);
#endif

/* ============================================================================
 * 2. Platform & Host-Ops Abstraction (0 writable globals on bare-metal!)
 * ============================================================================ */

#ifdef Z8_DIAG_HOST_TEST
static const Z8DiagHostOps *g_diag_host_ops = NULL;
static Z8DiagAnchor         g_diag_host_anchor_default;

void z8_diag_set_host_ops(const Z8DiagHostOps *ops) {
    __atomic_store_n(&g_diag_host_ops, ops, __ATOMIC_RELEASE);
}

static inline const Z8DiagHostOps *diag_hops(void) {
    return __atomic_load_n(&g_diag_host_ops, __ATOMIC_ACQUIRE);
}

#define RD32(p, off) __atomic_load_n((const volatile uint32_t *)((const volatile uint8_t *)(p) + (off)), __ATOMIC_RELAXED)
#define RD16(p, off) __atomic_load_n((const volatile uint16_t *)((const volatile uint8_t *)(p) + (off)), __ATOMIC_RELAXED)
#define RD8(p, off)  __atomic_load_n((const volatile uint8_t *)((const volatile uint8_t *)(p) + (off)), __ATOMIC_RELAXED)
#define WR32(p, v)   __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#define WR64(p, v)   __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#define RD_A32(p)    __atomic_load_n((p), __ATOMIC_RELAXED)
#define RD_A64(p)    __atomic_load_n((p), __ATOMIC_RELAXED)
#else
#define RD32(p, off) (*(const volatile uint32_t *)((const volatile uint8_t *)(p) + (off)))
#define RD16(p, off) (*(const volatile uint16_t *)((const volatile uint8_t *)(p) + (off)))
#define RD8(p, off)  (*(const volatile uint8_t *)((const volatile uint8_t *)(p) + (off)))
#define WR32(p, v)   (*(p) = (v))
#define WR64(p, v)   (*(p) = (v))
#define RD_A32(p)    (*(p))
#define RD_A64(p)    (*(p))
#endif

Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE volatile Z8DiagAnchor *z8_diag_anchor(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->anchor) ? (volatile Z8DiagAnchor *)h->anchor
                            : (volatile Z8DiagAnchor *)&g_diag_host_anchor_default;
#else
    return (volatile Z8DiagAnchor *)(uintptr_t)Z8_DIAG_ANCHOR_VA;
#endif
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE volatile Z8DiagAnchor *diag_anc_ok(void) {
    volatile Z8DiagAnchor *a = z8_diag_anchor();
    return (__atomic_load_n(&a->magic, __ATOMIC_ACQUIRE) == Z8_DIAG_ANCHOR_MAGIC) ? a : NULL;
}

static Z8_DIAG_SEC_HOT volatile void *diag_blk_raw(uint32_t id) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (!h || id >= BLK_COUNT) return NULL;
    void *const ptrs[BLK_COUNT] = {
        h->csl1, h->stby_words, h->nf_ctrl, h->sq_state, h->fp_state, h->ai_ui,
        h->afb1, h->rg45, h->ldr_meta, h->c2v1, h->slot3_telem, h->hda1,
        h->p0ux, h->p0dc, h->c2l3, h->fpt1, h->bhaf, h->hub, h->ext_slots
    };
    return ptrs[id];
#else
    return (volatile void *)(uintptr_t)(DIAG_TAIL_BASE_VA + (uint64_t)k_blk_rel[id]);
#endif
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE volatile void *diag_blk_ok(uint32_t id) {
    volatile void *p = diag_blk_raw(id);
    if (!p) return NULL;
    if (((DIAG_BLK_MAGIC_MASK >> id) & 1u) &&
        __atomic_load_n((const volatile uint32_t *)p, __ATOMIC_ACQUIRE) != k_blk_tag[id]) return NULL;
    return p;
}

static Z8_DIAG_SEC_HOT uint32_t diag_blk_u32(uint32_t id, uint32_t off) {
    const volatile void *p = diag_blk_ok(id);
    return p ? RD32(p, off) : 0u;
}

static inline int diag_elapsed(uint64_t now_us, uint64_t start_us, uint64_t dur_us) {
    return (now_us >= start_us && (now_us - start_us) >= dur_us) ? 1 : 0;
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE uint64_t diag_now_us(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->now_us) ? h->now_us(h->ctx) : 0u;
#else
    uint64_t t = 0u, f = 0u;
    __asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f));
    if (!f) f = UINT64_C(24000000);
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
#endif
}

Z8_DIAG_SEC_HOT uint64_t z8_diag_now_us(void) {
    return diag_now_us();
}

static Z8_DIAG_SEC_HOT uint32_t diag_read_c2_fw_fault_mb(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    uint32_t fw2   = (h && h->c2_fw2_ptr)   ? (uint32_t)*h->c2_fw2_ptr   : 0u;
    uint32_t fault = (h && h->c2_fault_ptr) ? (uint32_t)*h->c2_fault_ptr : 0u;
    const uint32_t *mb = (h && h->c2_mb_ptr) ? h->c2_mb_ptr : NULL;
    uint32_t mb_id = (mb && mb[0] == UINT32_C(0xDEADBEEF) && mb[1] == UINT32_C(0x10000000) &&
                      mb[2] == UINT32_C(0xDEADBEEF) && mb[3] == UINT32_C(0x10000000)) ? 1u : 0u;
#else
    const volatile uint8_t *c2b = (const volatile uint8_t *)(uintptr_t)DIAG_VA_C2_BASE;
    uint32_t fw2   = c2b[DIAG_VA_C2_FW2 - DIAG_VA_C2_BASE];
    uint32_t fault = c2b[DIAG_VA_C2_FAULT - DIAG_VA_C2_BASE];
    const volatile uint64_t *mb64 = (const volatile uint64_t *)(c2b + (DIAG_VA_C2_MB - DIAG_VA_C2_BASE));
    uint64_t sig = UINT64_C(0x10000000DEADBEEF);
    uint32_t mb_id = (((mb64[0] ^ sig) | (mb64[1] ^ sig)) == 0u) ? 1u : 0u;
#endif
    return (fw2 & 0xFFu) | ((fault & 0xFFu) << 8u) | (mb_id << 16u);
}

static inline uint16_t diag_core_id(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->read_core) ? h->read_core(h->ctx) : 1u;
#else
    uint64_t id = 0u;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(id));
    return (uint16_t)((id & 15u) + 1u);
#endif
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE int diag_is_bypass(int safe_flag_only) {
    const volatile Z8NfControlState *c = (const volatile Z8NfControlState *)diag_blk_ok(BLK_ZNF1);
    if (!c || !RD_A32(&c->safe_bypass)) return 0;
    return (!safe_flag_only || RD_A32(&c->bypass_reason) == Z8_NF_BYPASS_SAFE_FLAG) ? 1 : 0;
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE void diag_zero(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = 0u;
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE void diag_copy(void *dst, const volatile void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    while (n--) *d++ = *s++;
}

static Z8_DIAG_SEC_HOT uint32_t diag_read_c2_state(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->c2_state_ptr) ? __atomic_load_n(h->c2_state_ptr, __ATOMIC_ACQUIRE) : 0u;
#else
    return *(const volatile uint32_t *)(uintptr_t)DIAG_VA_C2_BASE;
#endif
}

static Z8_DIAG_SEC_HOT void diag_publish_words(volatile uint32_t *dst,
                                               const uint32_t *src,
                                               uint32_t n_words,
                                               uint32_t seq32) {
    for (uint32_t i = 1u; i < n_words; ++i) {
        __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&dst[0], seq32, __ATOMIC_RELEASE);
}

/* ============================================================================
 * 3. Lock-Free Non-Spinning Slot Reservation (0 Split-LL/SC!)
 *    Strictly noinline helpers with ZERO function calls inside.
 * ============================================================================ */

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE uint64_t diag_inc_head64(volatile uint64_t *head) {
    return __atomic_fetch_add(head, 1u, __ATOMIC_RELAXED) + 1u;
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE uint32_t diag_inc_u32(volatile uint32_t *p) {
    return __atomic_fetch_add(p, 1u, __ATOMIC_RELAXED) + 1u;
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE void diag_or_u32(volatile uint32_t *p, uint32_t bits) {
    (void)__atomic_fetch_or(p, bits, __ATOMIC_RELEASE);
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE uint32_t diag_xchg_u32(volatile uint32_t *p, uint32_t v) {
    return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL);
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE int diag_claim_slot(volatile uint32_t *seq_ptr, uint32_t seq32) {
    uint32_t old = __atomic_load_n(seq_ptr, __ATOMIC_RELAXED);
    if ((old & Z8_DIAG_SEQ_BUSY32) != 0u) return 0;
    return __atomic_compare_exchange_n(seq_ptr, &old, seq32 | Z8_DIAG_SEQ_BUSY32,
                                       1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) ? 1 : 0;
}

static inline uint32_t diag_seq64_to_32(uint64_t seq) {
    uint32_t s = (uint32_t)(seq & Z8_DIAG_SEQ_MASK32);
    return s ? s : 1u;
}

/* ============================================================================
 * 4. Early Init, Heap Allocation & Early-Buffer Drain (Z8_DIAG_SEC_HOT)
 * ============================================================================ */

/* Forward declarations of Phase 2 helpers (defined in z8_diag_d2_photo.inc) */
static Z8_DIAG_SEC_P2_M Z8_DIAG_NOINLINE void diag_p2_disarm_owned(volatile Z8DiagAnchor *anc);
static Z8_DIAG_SEC_P2_H Z8_DIAG_NOINLINE void diag_p2_sync_rings(volatile Z8DiagAnchor *anc);
static Z8_DIAG_SEC_P2_Q Z8_DIAG_NOINLINE int  diag_p2_is_quiet(const volatile Z8DiagAnchor *anc, uint64_t now_us);
static Z8_DIAG_SEC_P2_G void                  diag_p2_worker_step(volatile Z8DiagAnchor *anc, char active_drv, uint64_t now_us);

Z8_DIAG_SEC_HOT void z8_diag_init_early(void) {
    volatile Z8DiagAnchor *a = z8_diag_anchor();
    if (__atomic_load_n(&a->magic, __ATOMIC_ACQUIRE) == Z8_DIAG_ANCHOR_MAGIC) return;
    uint32_t exp = 0u;
    if (!__atomic_compare_exchange_n(&a->magic, &exp, UINT32_C(0x3047445A),
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    diag_zero((void *)((volatile uint8_t *)a + 4u), Z8_DIAG_ANCHOR_BYTES - 4u);
    WR32(&a->abi_ver, Z8_DIAG_ABI_VER);
    WR32(&a->diag_enabled, 1u);
    WR32(&a->photo_replay_enabled, 1u);
    WR32(&a->last_err_slot, 0xFFFFFFFFu);
    WR64(&a->boot_ts_us, diag_now_us());
    __atomic_store_n(&a->magic, Z8_DIAG_ANCHOR_MAGIC, __ATOMIC_RELEASE);
}

Z8_DIAG_SEC_HOT void z8_diag_set_enabled(uint32_t enabled) {
    z8_diag_init_early();
    volatile Z8DiagAnchor *a = z8_diag_anchor();
    uint32_t v = (!RD_A32(&a->heap_alloc_failed) && enabled) ? 1u : 0u;
    __atomic_store_n(&a->diag_enabled, v, __ATOMIC_RELEASE);
    if (!v) diag_p2_disarm_owned(a);
}

Z8_DIAG_SEC_HOT uint32_t z8_diag_is_enabled(void) {
    const volatile Z8DiagAnchor *a = diag_anc_ok();
    return (a && !diag_is_bypass(1)) ? __atomic_load_n(&a->diag_enabled, __ATOMIC_ACQUIRE) : 0u;
}

Z8_DIAG_SEC_HOT uint32_t z8_diag_heal_need_lv(void) {
    const volatile Z8DiagAnchor *a = diag_anc_ok();
    return (a && __atomic_load_n(&a->heal_hint_need_lv, __ATOMIC_ACQUIRE)) ? 1u : 0u;
}

Z8_DIAG_SEC_HOT uint32_t z8_diag_no_heal_req(void) {
    const volatile Z8DiagAnchor *a = diag_anc_ok();
    return (a && __atomic_load_n(&a->no_heal_req, __ATOMIC_ACQUIRE)) ? 1u : 0u;
}

Z8_DIAG_SEC_HOT void z8_diag_set_no_heal_req(uint32_t v) {
    z8_diag_init_early();
    volatile Z8DiagAnchor *a = z8_diag_anchor();
    __atomic_store_n(&a->no_heal_req, v ? 1u : 0u, __ATOMIC_RELEASE);
}

Z8_DIAG_SEC_HOT void z8_diag_breadcrumb(uint32_t lane, uint32_t stage, uint32_t arg0) {
    volatile Z8DiagAnchor *a = diag_anc_ok();
    if (!a || lane >= Z8_DIAG_LANE_COUNT) return;
    volatile Z8DiagBreadcrumb *b = &a->lanes[lane];
    WR32(&b->arg0, arg0);
    WR64(&b->ts_us, diag_now_us());
    __atomic_store_n(&b->stage, stage, __ATOMIC_RELEASE);
}

Z8_DIAG_SEC_HOT void z8_diag_cpu2_heartbeat(uint32_t stage, uint32_t arg0, uint64_t now_us) {
    volatile Z8DiagAnchor *a = diag_anc_ok();
    if (!a) return;
    volatile Z8DiagBreadcrumb *b = &a->lanes[Z8_DIAG_LANE_CPU2_WORKER];
    WR32(&b->arg0, arg0);
    WR64(&b->ts_us, now_us);
    __atomic_store_n(&b->stage, stage, __ATOMIC_RELEASE);
    __atomic_store_n(&a->cpu2_last_alive_us, now_us ? now_us : 1u, __ATOMIC_RELEASE);
    WR32(&a->cpu2_stall_reported, 0u);
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE uint64_t diag_us_to_ms(uint64_t us) {
    return us / UINT64_C(1000);
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE volatile Z8DiagAnchor *diag_anc_init(void) {
    if (diag_is_bypass(1)) return NULL;
    z8_diag_init_early();
    return z8_diag_anchor();
}

Z8_DIAG_SEC_HOT int z8_diag_init_heap(void) {
    volatile Z8DiagAnchor *a = diag_anc_init();
    if (!a) return 0;
    if (__atomic_load_n(&a->heap_ready, __ATOMIC_ACQUIRE)) return 1;
    if (RD_A32(&a->heap_alloc_failed)) return 0;

    uint32_t alloc_bytes = Z8_DIAG_HEAP_TOTAL_BYTES + 64u;
    void *raw = NULL;
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (h && h->heap_alloc) raw = h->heap_alloc(h->ctx, alloc_bytes);
#else
    raw = ROM_HEAP_ALLOC(alloc_bytes, 0u);
#endif
    if (!raw) {
        WR32(&a->heap_alloc_failed, 1u);
        __atomic_store_n(&a->diag_enabled, 0u, __ATOMIC_RELEASE);
        return 0;
    }

    uintptr_t aligned = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
    diag_zero((void *)aligned, Z8_DIAG_HEAP_TOTAL_BYTES);

    volatile Z8DiagEvA *eva = (volatile Z8DiagEvA *)aligned;
    uint32_t early_n = RD_A32(&a->early_head);
    if (early_n > Z8_DIAG_EARLY_RING_CAP) early_n = Z8_DIAG_EARLY_RING_CAP;
    uint32_t moved = 0u;
    for (uint32_t i = 0u; i < early_n; ++i) {
        uint32_t s = __atomic_load_n(&a->early_ring[i].seq, __ATOMIC_ACQUIRE);
        if (!s || (s & Z8_DIAG_SEQ_BUSY32)) continue;
        diag_copy((void *)&eva[moved], &a->early_ring[i], sizeof(Z8DiagEvA));
        eva[moved].seq_hi = 0u;
        eva[moved].seq    = moved + 1u;
        moved++;
    }

    WR64(&a->heap_raw_va, (uint64_t)(uintptr_t)raw);
    WR64(&a->eva_va, (uint64_t)aligned);
    WR64(&a->evb_va, (uint64_t)(aligned + Z8_DIAG_EVA_CAP * sizeof(Z8DiagEvA)));
    WR64(&a->io_buf_va, (uint64_t)(aligned + Z8_DIAG_EVA_CAP * sizeof(Z8DiagEvA) + Z8_DIAG_EVB_CAP * sizeof(Z8DiagEvB)));
    WR64(&a->eva_head, (uint64_t)moved);
    WR32(&a->early_drained, moved);
    __atomic_store_n(&a->heap_ready, 1u, __ATOMIC_RELEASE);
    return 1;
}

/* ============================================================================
 * 5. Hot Event & Error Writers + 5-Second Dedup (Z8_DIAG_SEC_HOT)
 * ============================================================================ */

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE volatile Z8DiagAnchor *diag_enter(void) {
    volatile Z8DiagAnchor *anc = diag_anc_init();
    return (anc && __atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE)) ? anc : NULL;
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE void diag_ev_core(uint32_t id_arg, uint16_t flags,
                                                          uint32_t a, uint32_t b, uint32_t c,
                                                          const uint32_t *ext5) {
    volatile Z8DiagAnchor *anc = diag_enter();
    if (!anc) return;

    uint64_t now_us = diag_now_us();
    volatile Z8DiagEvA *slot;
    uint64_t seq;
    if (!__atomic_load_n(&anc->heap_ready, __ATOMIC_ACQUIRE)) {
        uint32_t idx = diag_inc_u32(&anc->early_head) - 1u;
        if (idx >= Z8_DIAG_EARLY_RING_CAP) { (void)diag_inc_u32(&anc->eva_drops); return; }
        flags |= Z8_DIAG_EVF_EARLY_BOOT;
        seq  = (uint64_t)idx + 1u;
        slot = &anc->early_ring[idx];
    } else {
        volatile Z8DiagEvA *ring = (volatile Z8DiagEvA *)(uintptr_t)RD_A64(&anc->eva_va);
        if (!ring) return;
        seq  = diag_inc_head64(&anc->eva_head);
        slot = &ring[(seq - 1u) & (Z8_DIAG_EVA_CAP - 1u)];
    }
    uint32_t seq32 = diag_seq64_to_32(seq);
    if (!diag_claim_slot(&slot->seq, seq32)) { (void)diag_inc_u32(&anc->eva_drops); return; }

    Z8DiagEvA ev;
    diag_zero(&ev, sizeof(ev));
    ev.seq_hi = (uint32_t)(seq >> 31u);
    ev.ts_ms  = diag_us_to_ms(now_us);
    ev.id     = (uint16_t)(id_arg & 0xFFFFu);
    ev.arg16  = (uint16_t)(id_arg >> 16u);
    ev.core   = diag_core_id();
    ev.flags  = flags;
    ev.a = a; ev.b = b; ev.c = c;
    if (ext5) { ev.d = ext5[0]; ev.e = ext5[1]; ev.f = ext5[2]; ev.g = ext5[3]; ev.h = ext5[4]; }
    diag_publish_words((volatile uint32_t *)(volatile void *)slot,
                       (const uint32_t *)(const void *)&ev, 16u, seq32);

    if (flags & Z8_DIAG_EVF_WARN) {
        WR64(&anc->last_warn_ts_us, now_us);
        __atomic_store_n(&anc->warn_dirty, 1u, __ATOMIC_RELEASE);
    }
}

Z8_DIAG_SEC_HOT void z8_diag_ev_ex(uint16_t id, uint16_t arg16, uint16_t flags,
                                   uint32_t a, uint32_t b, uint32_t c,
                                   uint32_t d, uint32_t e, uint32_t f,
                                   uint32_t g, uint32_t h) {
    uint32_t ext[5] = { d, e, f, g, h };
    diag_ev_core((uint32_t)id | ((uint32_t)arg16 << 16u), flags, a, b, c, ext);
}

Z8_DIAG_SEC_HOT void z8_diag_ev(uint16_t id, uint16_t arg16, uint32_t a, uint32_t b, uint32_t c) {
    diag_ev_core((uint32_t)id | ((uint32_t)arg16 << 16u), 0u, a, b, c, NULL);
}

Z8_DIAG_SEC_HOT void z8_diag_warn(uint16_t id, uint16_t arg16, uint32_t a, uint32_t b, uint32_t c) {
    diag_ev_core((uint32_t)id | ((uint32_t)arg16 << 16u), Z8_DIAG_EVF_WARN, a, b, c, NULL);
}

static Z8_DIAG_SEC_HOT void diag_kick_cpu2(volatile Z8DiagAnchor *anc, uint32_t freq_bit) {
    diag_or_u32(&anc->flush_req_mask, freq_bit);
    volatile Z8NfControlState *nf = (volatile Z8NfControlState *)diag_blk_raw(BLK_ZNF1);
    if (nf) diag_or_u32(&nf->save_dirty_mask, Z8_NF_ACT_DIAG_FLUSH);
}

Z8_DIAG_SEC_HOT void z8_diag_err_ex(uint16_t id, uint16_t err_code, uint32_t subcode,
                                    const void *detail, uint32_t bytes, int trigger_flush) {
    volatile Z8DiagAnchor *anc = diag_enter();
    if (!anc) return;

    uint64_t now_us = diag_now_us();
    uint64_t now_ms = diag_us_to_ms(now_us);
    uint64_t stamp  = now_ms + 1u; /* 0 = unused slot; diff is exact even at t=0 */
    uint32_t key    = ((uint32_t)id << 16u) | (((uint32_t)err_code & 0xFFu) << 8u) | (subcode & 0xFFu);

    /* 5-second dedup check */
    uint32_t prev_suppr = 0u, oi = 0u;
    uint64_t oms = UINT64_MAX;
    for (uint32_t i = 0u; i < Z8_DIAG_DEDUP_SLOTS; ++i) {
        volatile Z8DiagDedupEntry *de = &anc->dedup[i];
        uint32_t k = RD_A32(&de->key);
        uint64_t t = RD_A64(&de->last_ms);
        if (k == key && t) {
            if (stamp >= t && (stamp - t) < Z8_DIAG_DEDUP_WINDOW_MS) {
                (void)diag_inc_u32(&de->suppressed);
                return;
            }
            prev_suppr = diag_xchg_u32(&de->suppressed, 0u);
            WR64(&de->last_ms, stamp);
            oi = Z8_DIAG_DEDUP_SLOTS;
            break;
        }
        if (t < oms) { oms = t; oi = i; }
    }
    if (oi < Z8_DIAG_DEDUP_SLOTS) {
        volatile Z8DiagDedupEntry *de = &anc->dedup[oi];
        WR32(&de->suppressed, 0u);
        WR64(&de->last_ms, stamp);
        __atomic_store_n(&de->key, key, __ATOMIC_RELEASE);
    }

    if (bytes > Z8_DIAG_EVB_DETAIL_MAX) bytes = Z8_DIAG_EVB_DETAIL_MAX;

    if (__atomic_load_n(&anc->heap_ready, __ATOMIC_ACQUIRE)) {
        volatile Z8DiagEvB *ring = (volatile Z8DiagEvB *)(uintptr_t)RD_A64(&anc->evb_va);
        if (ring) {
            uint64_t seq = diag_inc_head64(&anc->evb_head);
            volatile Z8DiagEvB *slot = &ring[(seq - 1u) & (Z8_DIAG_EVB_CAP - 1u)];
            uint32_t seq32 = diag_seq64_to_32(seq);
            if (!diag_claim_slot(&slot->seq, seq32)) {
                (void)diag_inc_u32(&anc->evb_drops);
            } else {
                Z8DiagEvB ev;
                diag_zero(&ev, sizeof(ev));
                ev.seq_hi     = (uint32_t)(seq >> 31u);
                ev.ts_ms      = now_ms;
                ev.id         = id;
                ev.err_code   = err_code;
                ev.subcode    = subcode;
                ev.core       = diag_core_id();
                ev.detail_len = (uint16_t)bytes;
                ev.suppr_cnt  = prev_suppr;
                if (detail && bytes) diag_copy(ev.detail, detail, bytes);
                diag_publish_words((volatile uint32_t *)(volatile void *)slot,
                                   (const uint32_t *)(const void *)&ev, 32u, seq32);
            }
        }
    } else {
        z8_diag_ev(id, err_code, subcode, prev_suppr, (uint32_t)trigger_flush);
    }

    if (!trigger_flush) return;

    uint32_t route_r = 0u, s3_mag = 0u, aux0 = 0u, aux1 = 0u;
    const Z8DiagEnrDetail *ed = (detail && bytes == sizeof(Z8DiagEnrDetail)) ? (const Z8DiagEnrDetail *)detail : NULL;
    if (err_code == PBF_MULTI_FACE) {
        aux0 = diag_blk_u32(BLK_P0UX, 0x88u);
        aux1 = diag_blk_u32(BLK_P0DC, 0xDCu);
        if (ed) { if (!aux0) aux0 = ed->extra0; if (!aux1) aux1 = ed->extra1; }
    } else {
        route_r = diag_blk_u32(BLK_AIH1, OFF_AIH_ROUTER_REASON);
        s3_mag  = diag_blk_u32(BLK_SLOT3, 0u);
        if (ed) { if (ed->route_reason) route_r = ed->route_reason; if (ed->slot3_magic) s3_mag = ed->slot3_magic; }
    }

    __atomic_store_n(&anc->err_event_id, id, __ATOMIC_RELAXED);
    __atomic_store_n(&anc->err_code, err_code, __ATOMIC_RELAXED);
    WR32(&anc->err_subcode, subcode);
    WR64(&anc->err_ts_us, now_us);
    WR32(&anc->sc_route_reason, route_r);
    WR32(&anc->sc_c2_state, diag_read_c2_state());
    WR32(&anc->sc_slot3_magic, s3_mag);
    WR32(&anc->sc_warm_cnt, RD_A32(&anc->warm_resume_count));
    WR32(&anc->sc_aux0, aux0);
    WR32(&anc->sc_aux1, aux1);
    WR32(&anc->heal_hint_need_lv, 0u);
    WR32(&anc->save_status, Z8_DIAG_SAVE_PENDING);
    (void)diag_inc_u32(&anc->save_req_seq);
    __atomic_store_n(&anc->err_active, 1u, __ATOMIC_RELEASE);
    diag_kick_cpu2(anc, Z8_DIAG_FREQ_ERR);
}

Z8_DIAG_SEC_HOT void z8_diag_err(uint16_t id, uint16_t err_code, uint32_t subcode,
                                 const void *detail, uint32_t bytes) {
    z8_diag_err_ex(id, err_code, subcode, detail, bytes, 1);
}

Z8_DIAG_SEC_HOT void z8_diag_request_manual_export(void) {
    volatile Z8DiagAnchor *anc = diag_anc_init();
    if (!anc) return;
    __atomic_store_n(&anc->save_status, Z8_DIAG_SAVE_PENDING, __ATOMIC_RELEASE);
    (void)diag_inc_u32(&anc->save_req_seq);
    diag_kick_cpu2(anc, Z8_DIAG_FREQ_MANUAL);
}

Z8_DIAG_SEC_HOT void z8_diag_on_standby_resume(void) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || diag_is_bypass(1)) return;
    uint32_t wc = diag_inc_u32(&anc->warm_resume_count);
    WR32(&anc->boot_kind, Z8_DIAG_BOOT_WARM_RESUME);
    z8_diag_ev(Z8_DIAG_EV_WARM_RESUME, 0u, wc, 0u, 0u);
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE void diag_pre_shutdown_wait(uint32_t max_ms) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || diag_is_bypass(1) || !RD_A32(&anc->boot_inited)) return;

    uint32_t before = __atomic_load_n(&anc->shutdown_flush_ack, __ATOMIC_ACQUIRE);
    diag_kick_cpu2(anc, Z8_DIAG_FREQ_SHUTDOWN);
    for (uint32_t i = 0u; i < max_ms; ++i) {
        if (__atomic_load_n(&anc->shutdown_flush_ack, __ATOMIC_ACQUIRE) != before) break;
#ifdef Z8_DIAG_HOST_TEST
        const Z8DiagHostOps *h = diag_hops();
        if (h && h->dly_ms) h->dly_ms(h->ctx, 1u); else break;
#else
        (void)ROM_DLY_TSK(1u);
#endif
    }
}

Z8_DIAG_SEC_HOT void z8_diag_pre_shutdown_flush(void) {
    diag_pre_shutdown_wait(150u);
}

Z8_DIAG_SEC_HOT void z8_diag_pre_shutdown_flush_budget(uint64_t start_us) {
    uint64_t now = diag_now_us();
    uint32_t used_ms = (now >= start_us) ? (uint32_t)diag_us_to_ms(now - start_us) : 0u;
    diag_pre_shutdown_wait((used_ms < 150u) ? (150u - used_ms) : 0u);
}

Z8_DIAG_SEC_HOT void z8_diag_enr_incident(uint16_t ev_id, uint32_t req_seq, uint32_t err_code,
                                          uint32_t subcode, const void *pbf_diag48,
                                          uint32_t extra0, uint32_t extra1, int trigger_flush) {
    if (!z8_diag_is_enabled()) return;
    Z8DiagEnrDetail det;
    diag_zero(&det, sizeof(det));
    det.request_seq = req_seq;
    det.err_code    = err_code;
    det.subcode     = subcode;
    const volatile void *hub = diag_blk_ok(BLK_AIH1);
    if (hub) {
        det.loader_state          = RD32(hub, OFF_AIH_LDR_STATE);
        det.safe_rollback_latched = RD32(hub, OFF_AIH_SAFE_LATCH);
        det.route_reason          = RD32(hub, OFF_AIH_ROUTER_REASON);
        det.extra3                = RD32(hub, OFF_AIH_QUIESCE_WAITS);
        if (!extra0 && err_code != PBF_MULTI_FACE) extra0 = RD32(hub, OFF_AIH_QMASK);
    }
    det.c2_state    = diag_read_c2_state();
    det.slot3_magic = diag_blk_u32(BLK_SLOT3, 0u);
    det.extra0      = extra0;
    det.extra1      = extra1;
    det.extra2      = diag_read_c2_fw_fault_mb();
    if (pbf_diag48) diag_copy(det.pbf_diag, pbf_diag48, 48u);
    z8_diag_err_ex(ev_id, (uint16_t)err_code, subcode, &det, sizeof(det), trigger_flush);
}

Z8_DIAG_SEC_HOT void z8_diag_on_pbf_origin(uint32_t req_seq, uint32_t err, const void *pbf_diag48,
                                           uint32_t job, uint32_t screening) {
    const volatile void *p0ux = diag_blk_raw(BLK_P0UX);
    uint32_t sub = p0ux ? RD32(p0ux, 0x70u) : 0u; /* P0UX.c1.reserved[0] @ +0x70 */
    uint32_t e0 = job, e1 = screening;
    if (err == PBF_Q_VERIFY && p0ux) {
        e1 = RD32(p0ux, 0x74u); /* P0UX.c1.reserved[1]: disp_pct | ratio_pct<<8 | dmax_e<<18 */
    } else if ((err == PBF_DUP || err == PBF_DUP_CONFLICT || err == PBF_WRONG_VIP) && p0ux) {
        uint32_t dup_p = RD32(p0ux, 0x78u); /* P0UX.c1.reserved[2]: matched person / meta */
        uint32_t sims  = RD32(p0ux, 0x7Cu); /* P0UX.c1.reserved[3]: fn_sim | (a1a_sim<<16) */
        if (dup_p) e0 = dup_p;
        if (sims)  e1 = sims;
    }
    z8_diag_enr_incident(Z8_DIAG_EV_ENR_ORIGIN, req_seq, err, sub, pbf_diag48, e0, e1, 0);
}

Z8_DIAG_SEC_HOT void z8_diag_on_dir_err(uint32_t req_seq, uint32_t err, uint32_t det_cnt) {
    const volatile void *p0ux = diag_blk_raw(BLK_P0UX);
    const volatile void *p0dc = diag_blk_raw(BLK_P0DC);
    uint32_t sub = p0ux ? RD32(p0ux, 0x70u) : 0u; /* P0UX.c1.reserved[0] @ +0x70 */
    uint32_t lm  = p0dc ? RD32(p0dc, 0xDCu) : 0u; /* P0DC.c2.npu_latch_meta @ +0xDC */
    z8_diag_enr_incident(Z8_DIAG_EV_ENR_FAIL, req_seq, err, sub, (const void *)0, det_cnt, lm, 1);
}

/* ============================================================================
 * 6. ASCII Short-Code Formatter & Read-Only UI Refresh Token (Z8_DIAG_SEC_HOT)
 * ============================================================================ */

static Z8_DIAG_SEC_HOT uint32_t diag_is_tmo(const volatile Z8DiagAnchor *anc, uint32_t st, uint64_t now_us) {
    return (st == Z8_DIAG_SAVE_PENDING && diag_elapsed(now_us, RD_A64(&anc->err_ts_us), Z8_DIAG_NOT_SAVED_TIMEOUT_US)) ? 1u : 0u;
}

Z8_DIAG_SEC_HOT uint32_t z8_diag_ui_refresh_token(uint64_t now_us) {
    const volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc) return 0u;
    uint32_t done_seq = __atomic_load_n(&anc->save_done_seq, __ATOMIC_ACQUIRE);
    uint32_t st       = __atomic_load_n(&anc->save_status, __ATOMIC_ACQUIRE);
    uint32_t active   = __atomic_load_n(&anc->err_active, __ATOMIC_ACQUIRE);
    uint32_t tmo      = active ? diag_is_tmo(anc, st, now_us) : 0u;
    return ((done_seq & 0x1FFFu) << 3u) | ((st & 3u) << 1u) | tmo;
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE char *sc_dec(char *p, uint32_t v) {
    char rev[10];
    uint32_t n = 0u;
    do { uint32_t q = v / 10u; rev[n++] = (char)('0' + (v - q * 10u)); v = q; } while (v);
    while (n) *p++ = rev[--n];
    return p;
}

static Z8_DIAG_SEC_HOT char *sc_cp(char *p, const char *s) {
    while (*s) *p++ = *s++;
    return p;
}

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE char *sc_kv(char *p, char k, uint32_t v) {
    *p++ = ' '; *p++ = k;
    return sc_dec(p, v);
}

Z8_DIAG_SEC_HOT int z8_diag_format_shortcode(char *out, uint32_t cap, uint64_t now_us) {
    if (!out || cap < 8u) return 0;
    const volatile Z8DiagAnchor *anc = diag_anc_ok();
    char tmp[64], *p = tmp;

    if (!anc || !__atomic_load_n(&anc->err_active, __ATOMIC_ACQUIRE)) {
        p = sc_cp(p, SP_NONE);
    } else {
        uint32_t ec  = __atomic_load_n(&anc->err_code, __ATOMIC_RELAXED);
        uint32_t sub = RD_A32(&anc->err_subcode);
        uint32_t st  = __atomic_load_n(&anc->save_status, __ATOMIC_ACQUIRE);

        *p++ = 'E';
        *p++ = SP_HEX[(ec  >> 4u) & 0xFu]; *p++ = SP_HEX[ec  & 0xFu];
        *p++ = '.';
        *p++ = SP_HEX[(sub >> 4u) & 0xFu]; *p++ = SP_HEX[sub & 0xFu];

        if (ec == PBF_MULTI_FACE) {
            uint32_t lm = RD_A32(&anc->sc_aux1);
            p = sc_kv(p, 'N', RD_A32(&anc->sc_aux0));
            p = sc_kv(p, 'L', (lm & Z8_P0_NPU_LATCH_VALID) ? 1u : 0u);
            p = sc_kv(p, 'M', (lm >> Z8_P0_NPU_LATCH_MISS_SH) & Z8_P0_NPU_LATCH_MISS_MASK);
        } else {
            uint32_t s3 = RD_A32(&anc->sc_slot3_magic);
            p = sc_kv(p, 'R', RD_A32(&anc->sc_route_reason));
            p = sc_dec(sc_cp(p, SP_C2), RD_A32(&anc->sc_c2_state));
            p = sc_cp(p, SP_S3);
            for (uint32_t t = s3, i = 0u; i < 4u; ++i, t >>= 8u) {
                if ((uint8_t)((t & 0xFFu) - 0x20u) > 0x5Eu) { s3 = UINT32_C(0x30303030); break; }
            }
            for (uint32_t i = 0u; i < 4u; ++i, s3 >>= 8u) *p++ = (char)(s3 & 0xFFu);
        }

        p = sc_kv(p, 'W', RD_A32(&anc->sc_warm_cnt));
        *p++ = ' ';
        uint32_t si = (st <= Z8_DIAG_SAVE_IO_ERR && !diag_is_tmo(anc, st, now_us)) ? st : 0u;
        const char *suf = SP_SUF_BASE;
        while (si--) { while (*suf++) {} }
        p = sc_cp(p, suf);
    }

    uint32_t len = (uint32_t)(p - tmp);
    if (len >= cap) len = cap - 1u;
    diag_copy(out, tmp, len);
    out[len] = '\0';
    return (int)len;
}

/* ============================================================================
 * 7. Card File I/O, SESS_0/1.BIN, ERR_0..7.BIN & Whitelist Serializer
 * ============================================================================ */

static Z8_DIAG_SEC_P2_T Z8_DIAG_NOINLINE uint32_t diag_crc32_upd(uint32_t c, const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b) c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xEDB88320));
    }
    return c;
}

static Z8_DIAG_SEC_P2_T Z8_DIAG_NOINLINE uint32_t diag_crc32(const uint8_t *p, uint32_t n) {
    return ~diag_crc32_upd(UINT32_C(0xFFFFFFFF), p, n);
}

static Z8_DIAG_SEC_P2_T Z8_DIAG_NOINLINE int32_t io_open(const char *path, uint32_t flags, uint32_t mode) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->card_open) ? h->card_open(h->ctx, path, flags, mode) : -1;
#else
    int32_t fd = ROM_CARD_OPEN(path, flags, mode);
    return ((uint32_t)fd == 0x7FFF0000u) ? -1 : fd;
#endif
}

static Z8_DIAG_SEC_P2_T Z8_DIAG_NOINLINE uint32_t io_close(int32_t fd) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->card_close) ? h->card_close(h->ctx, fd) : 0u;
#else
    return ROM_CARD_CLOSE(fd);
#endif
}

static Z8_DIAG_SEC_P2_T Z8_DIAG_NOINLINE uint32_t io_remove(const char *path) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->card_remove) ? h->card_remove(h->ctx, path) : 0u;
#else
    return ROM_CARD_REMOVE(path);
#endif
}

static Z8_DIAG_SEC_P2_T Z8_DIAG_NOINLINE uint32_t io_rename(const char *from, const char *to) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->card_rename) ? h->card_rename(h->ctx, from, to) : 1u;
#else
    return ROM_CARD_RENAME(from, to);
#endif
}

static Z8_DIAG_SEC_IO Z8_DIAG_NOINLINE void io_build_path(char out[32], char drv, const char *rel) {
    char *p = out;
    *p++ = (drv == 'B') ? 'B' : 'A';
    for (const char *s = SP_FWEXT; *s; ) *p++ = *s++;
    for (const char *s = rel; *s; ) *p++ = *s++;
    *p = '\0';
}

static Z8_DIAG_SEC_IO void io_mkdir_diag(char p[32], char drv) {
    io_build_path(p, drv, SP_DIAG);
#ifdef Z8_DIAG_HOST_TEST
    if (diag_hops() && diag_hops()->card_mkdir) (void)diag_hops()->card_mkdir(diag_hops()->ctx, p);
#else
    (void)ROM_CARD_MKDIR(p);
#endif
}

static Z8_DIAG_SEC_IO Z8_DIAG_NOINLINE uint32_t io_commit_tmp(char drv, const char *tmp, uint32_t slot) {
    char dst[32];
    io_build_path(dst, drv, SP_ERR0);
    dst[18] = (char)('0' + (slot & 7u));
    (void)io_remove(dst);
    return io_rename(tmp, dst);
}

/* Unified 4 KiB-chunked card read/write: returns bytes transferred (>=0) or -1 on error */
static Z8_DIAG_SEC_IO Z8_DIAG_NOINLINE int32_t io_xfer(const char *path, uint8_t *buf, uint32_t bytes, int is_write) {
    int32_t fd = io_open(path, is_write ? 0x301u : 0u, 0x20u);
    if (fd < 0) return -1;
    uint32_t off = 0u, err = 0u;
    while (off < bytes) {
        uint32_t chunk = bytes - off;
        if (chunk > 4096u) chunk = 4096u;
        uint32_t got = 0u, rc = 1u;
#ifdef Z8_DIAG_HOST_TEST
        const Z8DiagHostOps *h = diag_hops();
        if (h) {
            rc = is_write ? (h->card_write ? h->card_write(h->ctx, fd, buf + off, chunk, &got) : 1u)
                          : (h->card_read  ? h->card_read (h->ctx, fd, buf + off, chunk, &got) : 1u);
        }
#else
        if (is_write) {
            (void)ROM_DCACHE_CIVAC((void *)(uintptr_t)(buf + off), (chunk + 63u) & ~63u);
            rc = ROM_CARD_WRITE(fd, buf + off, chunk, &got, NULL);
        } else {
            rc = ROM_CARD_READ(fd, buf + off, chunk, &got);
        }
#endif
        if (rc || (is_write && got != chunk)) { err = 1u; break; }
        if (!got) break;
        off += got;
    }
    return (io_close(fd) || err) ? -1 : (int32_t)off;
}

static inline uint32_t diag_read_build_id(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    return (h && h->read_build_id) ? h->read_build_id(h->ctx) : UINT32_C(0x6502BA49);
#else
    return *(const volatile uint32_t *)(uintptr_t)Z8_DIAG_BUILD_ID_VA;
#endif
}

static Z8_DIAG_SEC_IO Z8_DIAG_NOINLINE int diag_write_sess_slot(volatile Z8DiagAnchor *anc, char drv,
                                                                uint32_t slot, uint32_t state, uint64_t now_us) {
    uint8_t *io = (uint8_t *)(uintptr_t)RD_A64(&anc->io_buf_va);
    if (!io) return 0;
    Z8DiagSessRec *rec = (Z8DiagSessRec *)(void *)io;
    diag_zero(rec, sizeof(*rec));
    uint32_t rseq      = RD_A32(&anc->sess_rec_seq) + 1u;
    rec->magic         = Z8_DIAG_SESS_MAGIC;
    rec->version       = Z8_DIAG_SESS_VER;
    rec->rec_seq       = rseq;
    rec->boot_seq      = RD_A32(&anc->boot_seq);
    rec->state         = state;
    rec->boot_kind     = RD_A32(&anc->boot_kind);
    rec->build_id      = diag_read_build_id();
    rec->uptime_ms     = (uint32_t)diag_us_to_ms(now_us);
    rec->warm_resumes  = RD_A32(&anc->warm_resume_count);
    rec->err_dumps     = RD_A32(&anc->err_dumps_total);
    rec->last_err_slot = RD_A32(&anc->last_err_slot);
    rec->crc32         = diag_crc32(io, offsetof(Z8DiagSessRec, crc32));

    char path[32];
    io_build_path(path, drv, SP_SESS0);
    path[19] = (char)('0' + (slot & 1u));
    if (io_xfer(path, io, sizeof(*rec), 1) >= 0) {
        WR32(&anc->sess_rec_seq, rseq);
        WR32(&anc->sess_active_slot, slot & 1u);
        return 1;
    }
    WR32(&anc->last_io_rc, 0xE003u);
    return 0;
}

/* Forward declarations of Phase 1.1 extended builders (in Z8_DIAG_SEC_EXT / EXT2) */
static Z8_DIAG_SEC_EXT  Z8_DIAG_NOINLINE void     diag_probe_phys_cards(Z8DiagTlvCard *out);
static Z8_DIAG_SEC_EXT  Z8_DIAG_NOINLINE uint32_t diag_append_ext_tlvs(volatile Z8DiagAnchor *anc,
                                                                       const Z8DiagTlvCard *card_snap,
                                                                       uint8_t *buf, uint32_t off,
                                                                       uint32_t cap, uint32_t *tlv_cnt);
static Z8_DIAG_SEC_AF   Z8_DIAG_NOINLINE void     diag_poll_pvtr_1hz(volatile Z8DiagAnchor *anc, int seeded);
static Z8_DIAG_SEC_IO   Z8_DIAG_NOINLINE uint32_t diag_flush_err_pkg_to_card(volatile Z8DiagAnchor *anc,
                                                                             char drv, uint32_t trigger_kind,
                                                                             uint64_t now_us);

Z8_DIAG_SEC_IO void z8_diag_on_boot_card_ready(char active_drv, uint64_t now_us) {
    if (!z8_diag_init_heap()) return;

    volatile Z8DiagAnchor *anc = z8_diag_anchor();
    char p1[32];
    io_mkdir_diag(p1, active_drv);

    /* Cache FWEXT\NO_HEAL.REQ once on boot/reprobe (0 runtime card I/O!) */
    io_build_path(p1, active_drv, SP_NOHEAL);
    int32_t nh_fd = io_open(p1, 0u, 0x20u);
    if (nh_fd >= 0) {
        (void)io_close(nh_fd);
        __atomic_store_n(&anc->no_heal_req, 1u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&anc->no_heal_req, 0u, __ATOMIC_RELEASE);
    }

    /* §4.4 #4: Recover complete ERR_NEW.TMP or delete incomplete/corrupt leftover */
    uint8_t *io = (uint8_t *)(uintptr_t)RD_A64(&anc->io_buf_va);
    io_build_path(p1, active_drv, SP_ERRTMP);
    int32_t got = io_xfer(p1, io, Z8_DIAG_ERR_PKG_MAX_BYTES, 0);
    if (got >= 0) {
        const Z8DiagErrHeader *hdr = (const Z8DiagErrHeader *)(const void *)io;
        uint32_t tslot = hdr->err_slot_idx & 7u;
        uint16_t ok = 0u;
        if ((uint32_t)got >= sizeof(Z8DiagErrHeader) && hdr->magic == Z8_DIAG_ERR_MAGIC &&
            ((const uint32_t *)(const void *)io)[1] == (Z8_DIAG_ERR_VER | ((uint32_t)sizeof(Z8DiagErrHeader) << 16u)) &&
            hdr->total_bytes == (uint32_t)got && diag_crc32(io + 16u, (uint32_t)got - 16u) == hdr->payload_crc32 &&
            io_commit_tmp(active_drv, p1, tslot) == 0u) {
            ok = 1u;
        }
        if (ok) WR32(&anc->last_err_slot, tslot);
        else    (void)io_remove(p1);
        z8_diag_ev(Z8_DIAG_EV_TMP_RECOVERED, ok, ok ? tslot : (uint32_t)got, ok ? (uint32_t)got : 0u, 0u);
    }

    if (RD_A32(&anc->boot_inited)) return;

    uint32_t best_rseq = 0u, best_bseq = 0u, best_state = Z8_DIAG_SESS_NONE, best_eslot = 0xFFFFFFFFu;
    int best = -1;
    Z8DiagSessRec prev_sess_copy;
    diag_zero(&prev_sess_copy, sizeof(prev_sess_copy));
    io_build_path(p1, active_drv, SP_SESS0);
    for (uint32_t i = 0u; i < 2u; ++i) {
        p1[19] = (char)('0' + i);
        if (io_xfer(p1, io, sizeof(Z8DiagSessRec), 0) == (int32_t)sizeof(Z8DiagSessRec)) {
            const Z8DiagSessRec *cur = (const Z8DiagSessRec *)(const void *)io;
            if (cur->magic == Z8_DIAG_SESS_MAGIC && cur->version == Z8_DIAG_SESS_VER &&
                cur->rec_seq && (cur->state - 1u) < 2u &&
                cur->crc32 == diag_crc32(io, offsetof(Z8DiagSessRec, crc32)) &&
                (best < 0 || cur->rec_seq > best_rseq)) {
                best       = (int)i;
                best_rseq  = cur->rec_seq;
                best_bseq  = cur->boot_seq;
                best_state = cur->state;
                best_eslot = cur->last_err_slot;
                diag_copy(&prev_sess_copy, cur, sizeof(prev_sess_copy));
            }
        }
    }

    /* Recover pre-operation checkpoint FWEXT\DIAG\LAST_OP.BIN (64 B) if valid */
    Z8DiagLastOp prev_op;
    diag_zero(&prev_op, sizeof(prev_op));
    uint32_t pcrs_flags = 0u;
    io_build_path(p1, active_drv, SP_LASTOP);
    if (io_xfer(p1, io, sizeof(Z8DiagLastOp), 0) == (int32_t)sizeof(Z8DiagLastOp)) {
        const Z8DiagLastOp *lo = (const Z8DiagLastOp *)(const void *)io;
        if (lo->magic == Z8_DIAG_LAST_OP_MAGIC && lo->version == Z8_DIAG_LAST_OP_VER &&
            lo->crc32 == diag_crc32(io, offsetof(Z8DiagLastOp, crc32))) {
            diag_copy(&prev_op, lo, sizeof(prev_op));
            pcrs_flags |= 2u;
        }
    }

    uint32_t write_slot = (best >= 0) ? ((uint32_t)best ^ 1u) : 0u;
    uint32_t boot_kind  = (best < 0) ? Z8_DIAG_BOOT_COLD_FIRST
                        : ((best_state == Z8_DIAG_SESS_CLEAN) ? Z8_DIAG_BOOT_COLD_CLEAN : Z8_DIAG_BOOT_COLD_ABNORMAL);
    uint32_t next_bseq  = best_bseq + 1u;
    if (RD_A32(&anc->last_err_slot) == 0xFFFFFFFFu && best_eslot < Z8_DIAG_ERR_SLOTS) {
        WR32(&anc->last_err_slot, best_eslot);
    }

    WR32(&anc->boot_seq, next_bseq);
    WR32(&anc->sess_rec_seq, best_rseq);
    WR32(&anc->boot_kind, boot_kind);
    WR32(&anc->prev_sess_state, best_state);
    if (boot_kind == Z8_DIAG_BOOT_COLD_ABNORMAL) {
        diag_copy((void *)&anc->prev_crash.prev_sess, &prev_sess_copy, sizeof(prev_sess_copy));
        diag_copy((void *)&anc->prev_crash.last_op, &prev_op, sizeof(prev_op));
        pcrs_flags |= 1u;
        WR32(&anc->prev_crash_valid, pcrs_flags);
    } else if (pcrs_flags != 0u && prev_op.in_progress != 0u) {
        diag_copy((void *)&anc->prev_crash.last_op, &prev_op, sizeof(prev_op));
        WR32(&anc->prev_crash_valid, pcrs_flags);
    }
    __atomic_store_n(&anc->boot_inited, 1u, __ATOMIC_RELEASE);

    (void)diag_write_sess_slot(anc, active_drv, write_slot, Z8_DIAG_SESS_OPEN, now_us);
    z8_diag_ev(Z8_DIAG_EV_BOOT_SESSION, (uint16_t)write_slot, boot_kind, next_bseq, best_state);

    /* Phase 2: allocate 132 KiB & arm rolling AFT1/L2T1 iff enabled && !safe_bypass && !SNAP*.REQ */
    diag_p2_sync_rings(anc);

    /* Phase 1.1: Automatic post-mortem ERR_k.BIN on boot after crash / hard-freeze / battery pull */
    if (boot_kind == Z8_DIAG_BOOT_COLD_ABNORMAL && __atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE)) {
        z8_diag_ev(Z8_DIAG_EV_PREV_CRASH_BOOT, (uint16_t)prev_op.op_id,
                   prev_sess_copy.boot_seq, prev_sess_copy.uptime_ms,
                   (prev_op.in_progress ? 1u : 0u) | ((prev_op.stage & 0xFFFFu) << 8u));
        (void)diag_flush_err_pkg_to_card(anc, active_drv, Z8_DIAG_TRIG_PREV_CRASH, now_us);
    }
}

/* Forward declaration of unified tear-free ring snapshot helper in Z8_DIAG_SEC_POLL */
static Z8_DIAG_SEC_POLL Z8_DIAG_NOINLINE uint32_t diag_snapshot_ring(
    const volatile uint8_t *ring, uint64_t head, uint32_t cap_slots,
    uint32_t stride_bytes, uint32_t seq_w, uint8_t *out, uint32_t max_rows);

typedef struct { uint8_t blk_id; uint8_t flags; uint16_t len; } DiagTlvSpec;

static const Z8_DIAG_RODATA DiagTlvSpec k_tlv_table[16] = {
    { BLK_CSL1, 0u,  80u }, { BLK_STBY, 0u,  28u }, { BLK_ZNF1, 0u, 112u }, { BLK_AIH1, 0u,1024u },
    { BLK_AIE1, 0u, 256u }, { BLK_RG45, 0u, 256u }, { BLK_LDRM, 0u,  64u }, { BLK_C2V1, 0u,  64u },
    { BLK_C2L3, 0u, 256u }, { BLK_P0UX, 0u, 256u }, { BLK_P0DC, 1u, 256u }, { BLK_AFB1, 0u, 256u },
    { BLK_BHAF, 0u, 512u }, { BLK_HDA1, 0u, 256u }, { BLK_FPT1, 0u, 256u }, { BLK_ZSQ1, 0u, 216u }
};

/* Compact run-length header word-gather table: blk = blk_id[4:0] | ((cnt-1) << 5) (0x1F = anchor) */
typedef struct { uint8_t blk_cnt; uint8_t dw; uint8_t sw; } DiagHdrMap;

#define HMN(blk_id, cnt, hdr_f, src_off) \
    { (uint8_t)(((blk_id) & 0x1Fu) | (((cnt) - 1u) << 5u)), (uint8_t)(offsetof(Z8DiagErrHeader, hdr_f) / 4u), (uint8_t)((src_off) / 4u) }
#define HM(blk_id, hdr_f, src_off) HMN(blk_id, 1u, hdr_f, src_off)

static const Z8_DIAG_RODATA DiagHdrMap k_hdr_map[] = {
    HM (0x1Fu,     save_req_seq,           offsetof(Z8DiagAnchor, save_req_seq)),
    HM (0x1Fu,     boot_seq,               offsetof(Z8DiagAnchor, boot_seq)),
    HMN(0x1Fu, 2u, boot_kind,              offsetof(Z8DiagAnchor, boot_kind)),
    HM (0x1Fu,     warm_resumes,           offsetof(Z8DiagAnchor, warm_resume_count)),
    HMN(0x1Fu, 2u, eva_drops,              offsetof(Z8DiagAnchor, eva_drops)),
    HMN(0x1Fu, 2u, err_event_id,           offsetof(Z8DiagAnchor, err_event_id)),
    HMN(BLK_ZNF1,2u,active_drive,          offsetof(Z8NfControlState, active_drive)),
    HMN(BLK_ZNF1,3u,safe_bypass,           offsetof(Z8NfControlState, safe_bypass)),
    HM (BLK_ZNF1,  fp_mode,                offsetof(Z8NfControlState, reserved[Z8_NF_RES_FP_MODE_MIRROR])),
    HM (BLK_ZNF1,  c2_menu_word,           offsetof(Z8NfControlState, reserved[Z8_NF_RES_C2_MENU_WORD])),
    HM (BLK_ZNF1,  c64_limit,              offsetof(Z8NfControlState, c64_limit)),
    HMN(BLK_ZNF1,2u,c64_status,            offsetof(Z8NfControlState, c64_status)),
    HM (BLK_ZNF1,  card_change_seen,       offsetof(Z8NfControlState, card_change_seen)),
    HMN(BLK_CSL1,2u,card_a_class,          0x40u),
    HM (BLK_STBY,  standby_quiesce,        0x00u),
    HMN(BLK_ZAU1,2u,af_master_on,          0x40u),
    HM (BLK_ZSQ1,  sq_mode,                0x04u),
    HM (BLK_RG45,  c2_quarantine_active,   0x08u),
    HM (BLK_AIH1,  loader_state,           OFF_AIH_LDR_STATE),
    HM (BLK_AIH1,  safe_rollback_latched,  OFF_AIH_SAFE_LATCH),
    HM (BLK_AIH1,  rollback_total,         OFF_AIH_ROLLBACK_TOTAL),
    HM (BLK_AIH1,  quiesce_busy_waits,     OFF_AIH_QUIESCE_WAITS),
    HM (BLK_AIH1,  router_breaker_tripped, OFF_AIH_BREAKER),
    HM (BLK_AIH1,  router_last_reason,     OFF_AIH_ROUTER_REASON),
    HMN(BLK_AIH1,2u,loader_queue_mask,     OFF_AIH_QMASK),
    HM (BLK_SLOT3, slot3_magic,            0x00u),
    HM (BLK_SLOT3, slots[8].bytes,         0x1Cu),
    HM (BLK_SLOT3, slots[8].crc32,         0x00u),
    HM (BLK_SLOT3, slots[8].last_err,      0x18u)
};
_Static_assert(offsetof(Z8DiagErrHeader, err_code) == offsetof(Z8DiagErrHeader, err_event_id) + 2u &&
               offsetof(Z8DiagAnchor, err_code)    == offsetof(Z8DiagAnchor, err_event_id) + 2u,
               "err_event_id+err_code packed pair");

typedef struct { uint8_t blk, stride, o_st, o_by, o_cr, o_er; uint16_t base; } DiagSlotGroup;
static const Z8_DIAG_RODATA DiagSlotGroup k_slot_grp[2] = {
    { BLK_AIH1, STRIDE_AIH_SLOT, OFF_AIH_SLOT_STATE, OFF_AIH_SLOT_BYTES, OFF_AIH_SLOT_CRC, OFF_AIH_SLOT_ERR,   OFF_AIH_SLOTS },
    { BLK_AIE1, STRIDE_AIE_SLOT, OFF_AIE_SLOT_STATE, OFF_AIE_SLOT_BYTES, OFF_AIE_SLOT_CRC, OFF_AIE_SLOT_ERR_B, OFF_AIE_SLOTS }
};

static Z8_DIAG_SEC_HOT Z8_DIAG_NOINLINE uint32_t diag_build_err_package(volatile Z8DiagAnchor *anc,
                                                                        const Z8DiagTlvCard *card_snap,
                                                                        uint8_t *buf, uint32_t cap,
                                                                        uint32_t trigger_kind,
                                                                        uint32_t slot_idx,
                                                                        uint64_t now_us) {
    if (cap < sizeof(Z8DiagErrHeader)) return 0u;
    diag_zero(buf, sizeof(Z8DiagErrHeader));
    Z8DiagErrHeader *hdr = (Z8DiagErrHeader *)(void *)buf;
    uint32_t *hw = (uint32_t *)(void *)hdr;

    hdr->magic        = Z8_DIAG_ERR_MAGIC;
    hdr->format_ver   = Z8_DIAG_ERR_VER;
    hdr->hdr_bytes    = (uint16_t)sizeof(Z8DiagErrHeader);
    diag_copy(hdr->fw_ver, SP_FWVER, sizeof(Z8_DIAG_FW_VER_STR));
    hdr->build_id     = diag_read_build_id();
    hdr->trigger_kind = trigger_kind;
    hdr->err_slot_idx = slot_idx & 7u;
    hdr->uptime_ms    = diag_us_to_ms(now_us);
    hdr->eva_head     = RD_A64(&anc->eva_head);
    hdr->evb_head     = RD_A64(&anc->evb_head);

    uint32_t last_blk = 0xFEu;
    const volatile void *p = NULL;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_hdr_map) / sizeof(k_hdr_map[0])); ++i) {
        uint32_t bid = k_hdr_map[i].blk_cnt & 0x1Fu;
        uint32_t cnt = (uint32_t)(k_hdr_map[i].blk_cnt >> 5u) + 1u;
        if (bid != last_blk) {
            last_blk = bid;
            p = (bid == 0x1Fu) ? (const volatile void *)anc : diag_blk_ok(bid);
        }
        if (p) {
            for (uint32_t k = 0u; k < cnt; ++k) hw[k_hdr_map[i].dw + k] = RD32(p, ((uint32_t)k_hdr_map[i].sw + k) * 4u);
        }
    }

#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    uint32_t pv = (h && h->photo_vid_ptr) ? *h->photo_vid_ptr : 0u;
    hdr->photo_video_sw   = pv;
    hdr->subj_detect_mode = pv ? ((h && h->subj_video_ptr) ? *h->subj_video_ptr : 0u)
                               : ((h && h->subj_photo_ptr) ? *h->subj_photo_ptr : 0u);
    hdr->af_area_mode     = (h && h->af_area_ptr) ? *h->af_area_ptr : 0u;
#else
    const volatile uint8_t *sdb = (const volatile uint8_t *)(uintptr_t)DIAG_VA_AF_AREA_PHOTO;
    uint32_t pv = RD32(sdb, (uint32_t)(DIAG_VA_PHOTO_VID_SW - DIAG_VA_AF_AREA_PHOTO));
    hdr->photo_video_sw   = pv;
    hdr->subj_detect_mode = RD32(sdb, pv ? (uint32_t)(DIAG_VA_SUBJ_VIDEO - DIAG_VA_AF_AREA_PHOTO)
                                         : (uint32_t)(DIAG_VA_SUBJ_PHOTO - DIAG_VA_AF_AREA_PHOTO));
    hdr->af_area_mode     = RD32(sdb, 0u);
#endif
    hdr->c2_state       = diag_read_c2_state();
    hdr->c2_fw_fault_mb = diag_read_c2_fw_fault_mb();
    if (hdr->slot3_magic == MAGIC_Z8BN) hdr->slots[8].state = AI_SLOT_COMMITTED;
    for (uint32_t g = 0u; g < 2u; ++g) {
        const DiagSlotGroup *sg = &k_slot_grp[g];
        if (!(p = diag_blk_ok(sg->blk))) continue;
        for (uint32_t i = 0u; i < 4u; ++i) {
            Z8DiagSlotSnap *sn = &hdr->slots[g * 4u + i];
            uint32_t b = (uint32_t)sg->base + i * (uint32_t)sg->stride;
            sn->state    = RD32(p, b + sg->o_st);
            sn->bytes    = RD32(p, b + sg->o_by);
            sn->crc32    = RD32(p, b + sg->o_cr);
            sn->last_err = g ? ((const volatile uint8_t *)p)[b + sg->o_er] : RD32(p, b + sg->o_er);
        }
    }

    uint32_t off = (uint32_t)sizeof(Z8DiagErrHeader);

    hdr->evb_offset = off;
    hdr->evb_count  = z8_diag_snapshot_evb((Z8DiagEvB *)(void *)(buf + off), Z8_DIAG_ERR_DUMP_EVB_MAX);
    off += hdr->evb_count * (uint32_t)sizeof(Z8DiagEvB);

    hdr->eva_offset = off;
    hdr->eva_count  = z8_diag_snapshot_eva((Z8DiagEvA *)(void *)(buf + off), Z8_DIAG_ERR_DUMP_EVA_MAX);
    off += hdr->eva_count * (uint32_t)sizeof(Z8DiagEvA);

    hdr->fx_offset = off;
#ifdef Z8_DIAG_HOST_TEST
    const volatile uint8_t  *fx_ring = (h && h->fx_ring) ? (const volatile uint8_t *)h->fx_ring : NULL;
    const volatile uint64_t *fx_head = (h && h->fx_head) ? h->fx_head : NULL;
    const volatile void     *fx_hb   = (h && h->fx_hb)   ? h->fx_hb   : NULL;
    const volatile void     *fx_wd   = (h && h->fx_wd)   ? h->fx_wd   : NULL;
    if (fx_ring && fx_head) {
        uint32_t fn = diag_snapshot_ring(fx_ring, __atomic_load_n(fx_head, __ATOMIC_ACQUIRE),
                                         64u, 32u, 3u, buf + off, 64u);
        hdr->fx_rec_count = (uint16_t)fn;
        off += fn * 32u;
    }
    if (fx_hb && (off + 256u) <= cap) { diag_copy(buf + off, fx_hb, 256u); off += 256u; hdr->fx_hb_count = 8u; }
    if (fx_wd && (off + 32u)  <= cap) { diag_copy(buf + off, fx_wd, 32u);  off += 32u;  hdr->fx_wd_present = 1u; }
#else
    const volatile uint8_t *fx_ring = (const volatile uint8_t *)(uintptr_t)DIAG_VA_FX_RING;
    uint32_t fn = diag_snapshot_ring(fx_ring, __atomic_load_n((const volatile uint64_t *)(fx_ring + 0x800u), __ATOMIC_ACQUIRE),
                                     64u, 32u, 3u, buf + off, 64u);
    hdr->fx_rec_count = (uint16_t)fn;
    off += fn * 32u;
    if ((off + 288u) <= cap) {
        diag_copy(buf + off, fx_ring + 0x808u, 288u);
        off += 288u;
        hdr->fx_hb_count = 8u;
        hdr->fx_wd_present = 1u;
    }
#endif

    hdr->tlv_offset = off;
    uint32_t tlv_start = off, tlv_cnt = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        const DiagTlvSpec *sp = &k_tlv_table[i];
        const volatile void *src = diag_blk_raw(sp->blk_id);
        uint64_t bare_va = DIAG_TAIL_BASE_VA + (uint64_t)k_blk_rel[sp->blk_id];
        if (!src || !z8_diag_va_allowed(bare_va, sp->len)) continue;
        if (off + (uint32_t)sizeof(Z8DiagTlvHdr) + sp->len > cap) continue;

        uint32_t *thw = (uint32_t *)(void *)(buf + off);
        thw[0] = k_blk_tag[sp->blk_id];
        thw[1] = (uint32_t)sp->len | ((uint32_t)sp->flags << 16u);
        off += 8u;

        uint8_t *dst = buf + off;
        diag_copy(dst, src, sp->len);
        if (sp->flags & 1u) {
            /* Scrub DCF path in-place to basename stem only (§4.6) */
            char *dp = (char *)(dst + offsetof(Z8P0DcfCapMbox, dcf.path));
            uint32_t st = 0u, ed = 0u, n = 0u;
            for (; n < 32u && dp[n]; ++n) {
                if (dp[n] == '\\' || dp[n] == '/') { st = n + 1u; ed = 0u; }
                else if (dp[n] == '.') ed = n;
            }
            if (!ed) ed = n;
            uint32_t sl = ed - st;
            if (sl > 31u) sl = 31u;
            for (uint32_t k = 0u; k < 32u; ++k) dp[k] = (k < sl) ? dp[st + k] : '\0';
        }
        off += sp->len;
        tlv_cnt++;
    }

    off = diag_append_ext_tlvs(anc, card_snap, buf, off, cap, &tlv_cnt);

    hdr->tlv_bytes     = off - tlv_start;
    hdr->tlv_count     = tlv_cnt;
    hdr->total_bytes   = off;
    hdr->payload_crc32 = diag_crc32(buf + 16u, off - 16u);
    return off;
}

static Z8_DIAG_SEC_IO Z8_DIAG_NOINLINE uint32_t diag_flush_err_pkg_to_card(volatile Z8DiagAnchor *anc,
                                                                           char drv, uint32_t trigger_kind,
                                                                           uint64_t now_us) {
    uint8_t *io = (uint8_t *)(uintptr_t)RD_A64(&anc->io_buf_va);
    if (!io) return 0xE001u;
    uint32_t prev = RD_A32(&anc->last_err_slot);
    uint32_t slot = (prev < Z8_DIAG_ERR_SLOTS) ? ((prev + 1u) & 7u) : 0u;

    /* Probe physical A: and B: directly via raw o_opendir/o_open BEFORE building package.
     * Skip the synchronous dual-card directory/file scan for routine WARN flushes
     * so background warning dumps never stall CPU2 (~192 ms+ on real cards). */
    Z8DiagTlvCard card_snap;
    const Z8DiagTlvCard *card_ptr = NULL;
    if (trigger_kind != Z8_DIAG_TRIG_WARN) {
        diag_probe_phys_cards(&card_snap);
        card_ptr = &card_snap;
    }

    uint32_t total = diag_build_err_package(anc, card_ptr, io, Z8_DIAG_ERR_PKG_MAX_BYTES, trigger_kind, slot, now_us);
    if (total < sizeof(Z8DiagErrHeader) || total > Z8_DIAG_ERR_PKG_MAX_BYTES) return 0xE005u;

    char p1[32];
    io_mkdir_diag(p1, drv);
    io_build_path(p1, drv, SP_ERRTMP);

    (void)io_remove(p1);
    uint32_t rc = (io_xfer(p1, io, total, 1) >= 0) ? io_commit_tmp(drv, p1, slot) : 0xE003u;
    if (rc != 0u) { (void)io_remove(p1); WR32(&anc->last_io_rc, rc); return rc; }
    WR32(&anc->last_err_slot, slot);
    (void)diag_inc_u32(&anc->err_dumps_total);
    WR32(&anc->last_io_rc, 0u);
    return 0u;
}

/* ============================================================================
 * 8. Privacy Validator, Ring Snapshots, §5.4 Heal & 1 Hz Poll (Z8_DIAG_SEC_POLL)
 * ============================================================================ */

Z8_DIAG_SEC_POLL int z8_diag_va_allowed(uint64_t va, uint32_t len) {
    uint64_t end = va + (uint64_t)len;
    if (!len || end < va) return 0;
    uint64_t base = Z8_DIAG_FORBID_UI_LO;
    if (end <= base) return 1;
    if (va < base) return 0;
    uint64_t r0 = va - base, r1 = end - base;
    return (r0 >= (Z8_DIAG_FORBID_VAULT_HI - Z8_DIAG_FORBID_UI_LO) ||
            (r0 >= (Z8_DIAG_FORBID_GAL_HI - Z8_DIAG_FORBID_UI_LO) &&
             r1 <= (Z8_DIAG_FORBID_VAULT_LO - Z8_DIAG_FORBID_UI_LO))) ? 1 : 0;
}

static Z8_DIAG_SEC_POLL Z8_DIAG_NOINLINE uint32_t diag_snapshot_ring(
    const volatile uint8_t *ring, uint64_t head, uint32_t cap_slots,
    uint32_t stride_bytes, uint32_t seq_w, uint8_t *out, uint32_t max_rows) {
    if (!ring || !head || !out || !max_rows) return 0u;
    uint64_t span  = (max_rows < cap_slots) ? (uint64_t)max_rows : (uint64_t)cap_slots;
    uint64_t first = (head > span) ? (head - span + 1u) : 1u;
    uint32_t words = stride_bytes / 4u, cnt = 0u;
    for (uint64_t seq = first; seq <= head && cnt < max_rows; ++seq) {
        const volatile uint32_t *sw =
            (const volatile uint32_t *)(ring + (((seq - 1u) & (cap_slots - 1u)) * stride_bytes));
        uint32_t s1 = __atomic_load_n(&sw[seq_w], __ATOMIC_ACQUIRE);
        if (s1 != diag_seq64_to_32(seq)) continue;
        uint32_t *dw = (uint32_t *)(void *)(out + cnt * stride_bytes);
        for (uint32_t w = 0u; w < words; ++w) dw[w] = __atomic_load_n(&sw[w], __ATOMIC_RELAXED);
        uint32_t hi_w = (seq_w == 0u) ? 1u : 7u;
        if (__atomic_load_n(&sw[seq_w], __ATOMIC_ACQUIRE) == s1 && dw[hi_w] == (uint32_t)(seq >> 31u)) cnt++;
    }
    return cnt;
}

_Static_assert(offsetof(Z8DiagAnchor, evb_va)   == offsetof(Z8DiagAnchor, eva_va)   + 8u, "evb_va adjacent");
_Static_assert(offsetof(Z8DiagAnchor, evb_head) == offsetof(Z8DiagAnchor, eva_head) + 8u, "evb_head adjacent");

static Z8_DIAG_SEC_POLL Z8_DIAG_NOINLINE uint32_t diag_snapshot_ev(uint32_t is_b, void *out, uint32_t max_rows) {
    const volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || !__atomic_load_n(&anc->heap_ready, __ATOMIC_ACQUIRE)) return 0u;
    uint64_t va   = RD_A64(&(&anc->eva_va)[is_b]);
    uint64_t head = __atomic_load_n(&(&anc->eva_head)[is_b], __ATOMIC_ACQUIRE);
    return diag_snapshot_ring((const volatile uint8_t *)(uintptr_t)va, head,
                              256u >> is_b, 64u << is_b, 0u, (uint8_t *)out, max_rows);
}

Z8_DIAG_SEC_POLL uint32_t z8_diag_snapshot_eva(Z8DiagEvA *out_rows, uint32_t max_rows) {
    return diag_snapshot_ev(0, out_rows, max_rows);
}

Z8_DIAG_SEC_POLL uint32_t z8_diag_snapshot_evb(Z8DiagEvB *out_rows, uint32_t max_rows) {
    return diag_snapshot_ev(1, out_rows, max_rows);
}

static inline void diag_requeue_face(char drv) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (h && h->requeue_face_models) h->requeue_face_models(h->ctx, drv);
#else
    z8_allinone_ensure_face_models_queued(drv);
#endif
}

static Z8_DIAG_SEC_POLL void diag_run_post_save_heal(volatile Z8DiagAnchor *anc, char drv) {
    uint32_t req_seq = RD_A32(&anc->save_req_seq);
    if (RD_A32(&anc->last_heal_req_seq) == req_seq) return;
    WR32(&anc->last_heal_req_seq, req_seq);
    if (__atomic_load_n(&anc->err_code, __ATOMIC_ACQUIRE) != PBF_MODEL) return;

    char nh_path[32];
    io_build_path(nh_path, drv, SP_NOHEAL);
    int32_t nh_fd = io_open(nh_path, 0u, 0x20u);
    if (nh_fd >= 0) {
        (void)io_close(nh_fd);
        z8_diag_ev(Z8_DIAG_EV_HEAL_DISABLED, 0u, (uint32_t)(uint8_t)drv, 0u, 0u);
        return;
    }

    uint32_t sub_lo = RD_A32(&anc->err_subcode) & 0xFFu;
    uint32_t c2_st  = diag_read_c2_state();
    volatile void *hub = diag_blk_ok(BLK_AIH1);
    uint32_t ldr_st = hub ? RD32(hub, OFF_AIH_LDR_STATE) : 0u;
    uint32_t latch  = hub ? RD32(hub, OFF_AIH_SAFE_LATCH) : 0u;

    /* 1. ALWAYS check c2_state != 2 FIRST regardless of subcode (§5.4) */
    if (c2_st != 2u) {
        __atomic_store_n(&anc->heal_hint_need_lv, 1u, __ATOMIC_RELEASE);
        (void)diag_inc_u32(&anc->save_done_seq);
        z8_diag_ev(Z8_DIAG_EV_HEAL_NEED_LV, (uint16_t)sub_lo, c2_st, ldr_st, latch);
        return;
    }
    if (!hub) return;

    /* 2. H6 check: active or pending rollback anywhere -> NEVER clear latch */
    uint32_t any_rb = (ldr_st == AI_LDR_WAIT_Q_ROLLBACK);
    const volatile void *ext = diag_blk_ok(BLK_AIE1);
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint32_t bh = OFF_AIH_SLOTS + i * STRIDE_AIH_SLOT;
        uint32_t be = OFF_AIE_SLOTS + i * STRIDE_AIE_SLOT;
        any_rb |= RD32(hub, bh + OFF_AIH_SLOT_RBPEND) | (RD32(hub, bh + OFF_AIH_SLOT_STATE) == AI_SLOT_ROLLING_BACK);
        if (ext) any_rb |= ((const volatile uint8_t *)ext)[be + OFF_AIE_SLOT_RBPEND_B] | (RD32(ext, be + OFF_AIE_SLOT_STATE) == AI_SLOT_ROLLING_BACK);
    }
    if (any_rb) {
        z8_diag_ev(Z8_DIAG_EV_HEAL_SKIP_UNSAFE, 1u, ldr_st, latch, RD32(hub, OFF_AIH_QUIESCE_WAITS));
        return;
    }

    /* 3. Reason 6 / breaker / quarantine -> skip unsafe */
    uint32_t breaker = RD32(hub, OFF_AIH_BREAKER);
    uint32_t rreason = RD32(hub, OFF_AIH_ROUTER_REASON);
    uint32_t c2_quar = diag_blk_u32(BLK_RG45, 0x08u);
    if (breaker || rreason == 6u || c2_quar) {
        z8_diag_ev(Z8_DIAG_EV_HEAL_SKIP_UNSAFE, 2u, rreason, breaker, c2_quar);
        return;
    }
    if (diag_is_bypass(0)) return;

    /* 4. H7: IDLE + safe_rollback_latched==1 + no rollback_pending + !safe_bypass */
    if (ldr_st == AI_LDR_IDLE && latch) {
        __atomic_store_n((volatile uint32_t *)((volatile uint8_t *)hub + OFF_AIH_SAFE_LATCH), 0u, __ATOMIC_RELEASE);
        diag_requeue_face(drv);
        z8_diag_ev(Z8_DIAG_EV_HEAL_CLEAR_LATCH, (uint16_t)sub_lo, (uint32_t)(uint8_t)drv,
                   RD32(hub, OFF_AIH_ROLLBACK_TOTAL), 0u);
    } else if (sub_lo >= 5u && sub_lo <= 10u && !latch) {
        /* 5. Subcode 5..10 with latch==0 -> requeue */
        diag_requeue_face(drv);
        z8_diag_ev(Z8_DIAG_EV_HEAL_REQUEUE, (uint16_t)sub_lo, (uint32_t)(uint8_t)drv,
                   ldr_st, RD32(hub, OFF_AIH_QMASK));
    }
}

static Z8_DIAG_SEC_POLL Z8_DIAG_NOINLINE void diag_check_stall(volatile Z8DiagAnchor *anc,
                                                               uint32_t idx, int active,
                                                               uint32_t prog, uint64_t now_us,
                                                               uint64_t timeout_us,
                                                               uint32_t aux_bc) {
    if (idx >= 6u) return;
    volatile Z8DiagStallTrack *st = &anc->stall[idx];
    uint64_t stamp = now_us + 1u;
    if (!active) { st->since_us = 0u; st->stall_reported = 0u; st->last_prog = prog; return; }
    if (!st->since_us || prog != st->last_prog) {
        st->last_prog = prog; st->since_us = stamp; st->stall_reported = 0u;
        return;
    }
    if (!st->stall_reported && diag_elapsed(stamp, st->since_us, timeout_us)) {
        st->stall_reported = 1u;
        uint32_t sdet[8];
        uint32_t lidx = (idx < 5u) ? (idx + 1u) : 0u;
        sdet[0] = idx;
        sdet[1] = prog;
        sdet[2] = aux_bc;
        sdet[3] = RD_A32(&anc->lanes[lidx].stage);
        sdet[4] = RD_A32(&anc->lanes[lidx].arg0);
        uint64_t lts = RD_A64(&anc->lanes[lidx].ts_us);
        sdet[5] = (lts && now_us >= lts) ? (uint32_t)diag_us_to_ms(now_us - lts) : 0u;
        sdet[6] = diag_read_c2_state();
        sdet[7] = diag_blk_u32(BLK_AIH1, OFF_AIH_LDR_STATE);
        z8_diag_err((uint16_t)(Z8_DIAG_EV_STALL_FACE + idx), (uint16_t)(0xF0u + idx), aux_bc, sdet, sizeof(sdet));
        diag_kick_cpu2(anc, Z8_DIAG_FREQ_STALL);
    }
}

static const Z8_DIAG_RODATA uint16_t k_poll_ev[10] = {
    Z8_DIAG_EV_CARD_CHANGE, Z8_DIAG_EV_MOD_CFG_ERR, Z8_DIAG_EV_C2_STATE,
    Z8_DIAG_EV_MOD_C2L3_CHG, Z8_DIAG_EV_MOD_RG45_CHG, Z8_DIAG_EV_MOD_HDA1_ERR,
    Z8_DIAG_EV_MOD_FXCRASH_CHG, Z8_DIAG_EV_MOD_LLG2_ERR,
    Z8_DIAG_EV_MOD_C64_CHG, Z8_DIAG_EV_MOD_SQ_CHG
};

typedef struct {
    uint8_t val_idx, blk_id, w0, w1, w2, w3, sh1, sh2;
} DiagPollSpec;

static const Z8_DIAG_RODATA DiagPollSpec k_poll_specs[] = {
    { 0u, BLK_ZNF1, 0x14u/4u, 0u,       0u,       0u,        0u,  0u },
    { 1u, BLK_ZNF1, 0x3Cu/4u, 0u,       0u,       0u,        0u,  0u },
    { 8u, BLK_ZNF1, 0x2Cu/4u, 0x28u/4u, 0u,       0u,        8u,  0u },
    { 3u, BLK_C2L3, 0x20u/4u, 0x24u/4u, 0x48u/4u, 0u,        8u, 16u },
    { 4u, BLK_RG45, 0x08u/4u, 0x14u/4u, 0xDCu/4u, 0u,        4u,  8u },
    { 5u, BLK_HDA1, 0x80u/4u, 0x4Cu/4u, 0x44u/4u, 0x68u/4u,  8u, 16u },
    { 9u, BLK_ZSQ1, 0x34u/4u, 0x88u/4u, 0u,       0u,       16u,  0u }
};

static Z8_DIAG_SEC_POLL Z8_DIAG_NOINLINE void diag_poll_cmp(volatile Z8DiagAnchor *anc, uint32_t idx, uint32_t v) {
    uint32_t prev = anc->poll_shadow[idx];
    anc->poll_shadow[idx] = v;
    if (anc->poll_seeded && v != prev) {
        diag_ev_core((uint32_t)k_poll_ev[idx], (0xFAu & (1u << idx)) ? Z8_DIAG_EVF_WARN : 0u,
                     prev, v, 0u, NULL);
    }
}

static Z8_DIAG_SEC_POLL void diag_poll_1hz(volatile Z8DiagAnchor *anc, uint64_t now_us) {
    uint32_t last_blk = 0xFFu;
    const volatile void *p = NULL;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_poll_specs) / sizeof(k_poll_specs[0])); ++i) {
        const DiagPollSpec *s = &k_poll_specs[i];
        if (s->blk_id != last_blk) { last_blk = s->blk_id; p = diag_blk_ok(last_blk); }
        uint32_t v = 0u;
        if (p) {
            v = RD32(p, (uint32_t)s->w0 * 4u);
            if (s->sh1) v = (v & ((1u << s->sh1) - 1u)) | (RD32(p, (uint32_t)s->w1 * 4u) << s->sh1);
            if (s->sh2) v = (v & ((1u << s->sh2) - 1u)) | (RD32(p, (uint32_t)s->w2 * 4u) << s->sh2);
            if (s->w3)  v = (v & 0xFFFFFFu) | (RD32(p, (uint32_t)s->w3 * 4u) << 24u);
        }
        diag_poll_cmp(anc, s->val_idx, v);
    }
    diag_poll_cmp(anc, 2u, diag_read_c2_state());

#ifdef Z8_DIAG_HOST_TEST
    const volatile void *fxwd = (diag_hops() && diag_hops()->fx_wd) ? diag_hops()->fx_wd : NULL;
    const volatile void *lrt  = (diag_hops() && diag_hops()->live_rt) ? diag_hops()->live_rt : NULL;
#else
    const volatile void *fxwd = (const volatile void *)(uintptr_t)(DIAG_VA_FX_RING + 0x908u);
    const volatile void *lrt  = (const volatile void *)live_ui_engine_get();
#endif
    uint32_t v6 = (fxwd && RD32(fxwd, 0u) == MAGIC_V717)
                      ? ((RD32(fxwd, 0x04u) & 0xFFu) | ((RD32(fxwd, 0x08u) & 0xFFu) << 8u) | (RD32(fxwd, 0x0Cu) << 16u))
                      : 0u;
    diag_poll_cmp(anc, 6u, v6);

    int lr_ok = (lrt && RD32(lrt, 0u) == MAGIC_LAR1);
    const volatile uint8_t *lb = lr_ok ? ((const volatile uint8_t *)lrt + OFF_LR_TASK_ERR) : NULL;
    uint32_t v7 = lb ? ((RD32(lrt, OFF_LR_LOG_ERR) & 0xFFFu) | ((RD32(lb, OFF_LR_TX_ERR - OFF_LR_TASK_ERR) & 0x3FFu) << 12u) |
                        (RD32(lb, 0u) << 22u)) : 0u;
    diag_poll_cmp(anc, 7u, v7);
    diag_poll_pvtr_1hz(anc, (int)anc->poll_seeded);
    anc->poll_seeded = 1u;

    /* 6-subsystem Stall & Watchdog checks (immediate ERR_k.BIN flush, §4.5 + Phase 1.1) */
    if ((p = diag_blk_ok(BLK_ZFP1))) {
        uint32_t fp_mode = RD32(p, 0x08u), enr_st = diag_blk_u32(BLK_ZAU1, 0x80u);
        uint32_t f_stage = RD_A32(&anc->lanes[Z8_DIAG_LANE_FACE_CPU1].stage);
        uint32_t ticks   = RD32(p, 0xE8u) + RD32(p, 0xB8u);
        /* Only monitor fp_mode stall when CPU1 face worker actually started (models present)
         * or has produced ticks; avoids false STALL_FACE every 5s when AI models are absent. */
        int worker_up = ((RD32(p, 0xC8u) & 4u) != 0u) || ((RD32(p, 0xCCu) & 0xFFFFu) != 0u) || (ticks != 0u);
        int fp_active = (fp_mode != 0u && worker_up) || ((enr_st | f_stage) != 0u);
        diag_check_stall(anc, 0u, fp_active, ticks,
                         now_us, Z8_DIAG_STALL_TIMEOUT_US, (fp_mode & 0xFFFFu) | ((enr_st | (f_stage << 8u)) << 16u));
    }
    if ((p = diag_blk_ok(BLK_AIH1))) {
        uint32_t ldr_st = RD32(p, OFF_AIH_LDR_STATE);
        diag_check_stall(anc, 1u, ldr_st != AI_LDR_IDLE,
                         RD32(p, OFF_AIH_CHUNKS_READ) + RD32(p, OFF_AIH_COMMIT_TOTAL) + RD32(p, OFF_AIH_ROLLBACK_TOTAL),
                         now_us, Z8_DIAG_STALL_TIMEOUT_US, (ldr_st & 0xFFFFu) | (RD32(p, OFF_AIH_QUIESCE_WAITS) << 16u));
    }
    if (lb) {
        uint32_t lp_wr = RD32(lb, OFF_LR_WRITER_ACTIVE - OFF_LR_TASK_ERR);
        uint32_t lp_et = RD32(lb, OFF_LR_ENC_TGT       - OFF_LR_TASK_ERR);
        uint32_t lp_ed = RD32(lb, OFF_LR_ENC_DONE      - OFF_LR_TASK_ERR);
        diag_check_stall(anc, 2u, lp_wr || (lp_et && lp_ed < lp_et),
                         RD32(lb, OFF_LR_POLL_CNT - OFF_LR_TASK_ERR) + lp_ed + RD32(lb, OFF_LR_TX_CNT - OFF_LR_TASK_ERR),
                         now_us, Z8_DIAG_STALL_TIMEOUT_US, (lp_wr & 0xFFFFu) | (lp_ed << 16u));
    }
    if ((p = diag_blk_ok(BLK_HDA1))) {
        uint32_t qd = RD32(p, 0x28u);
        uint32_t comp = RD32(p, 0x3Cu) + RD32(p, 0xE8u);
        diag_check_stall(anc, 3u, qd > 0u, comp, now_us, Z8_DIAG_STALL_HDA1_TIMEOUT_US,
                         (qd & 0xFFFFu) | ((RD32(p, 0x80u) & 0xFFFFu) << 16u));
    }
    {
#ifdef Z8_DIAG_HOST_TEST
        uint32_t pb_io = (diag_hops() && diag_hops()->pb_io_inflight_ptr) ? *diag_hops()->pb_io_inflight_ptr : 0u;
#else
        uint32_t pb_io = __atomic_load_n((const volatile uint32_t *)(uintptr_t)DIAG_VA_PB_IO_INFLIGHT, __ATOMIC_ACQUIRE);
#endif
        uint32_t pb_st = RD_A32(&anc->lanes[Z8_DIAG_LANE_PB_DECODE].stage);
        uint32_t pb_a0 = RD_A32(&anc->lanes[Z8_DIAG_LANE_PB_DECODE].arg0);
        diag_check_stall(anc, 4u, (pb_io | pb_st) != 0u, pb_a0, now_us, Z8_DIAG_STALL_PB_TIMEOUT_US,
                         (pb_io & 0xFFFFu) | (pb_st << 16u));
    }
    if ((p = diag_blk_ok(BLK_RG45))) {
        uint32_t s35 = RD32(p, 0xFCu);
        uint32_t m1s = RD32(p, 0xF4u);
        diag_check_stall(anc, 5u, (s35 | m1s) != 0u, s35 ^ (m1s << 16u), now_us, Z8_DIAG_STALL_C2_TIMEOUT_US,
                         (s35 & 0xFFFFu) | ((m1s & 0xFFFFu) << 16u));
    }
    if (fxwd && RD32(fxwd, 0u) == MAGIC_V717) {
        uint32_t dumps = RD32(fxwd, 0x08u);
        uint32_t prev_d = RD_A32(&anc->fx_dumps_shadow);
        WR32(&anc->fx_dumps_shadow, dumps);
        if (anc->poll_seeded && dumps != prev_d) {
            uint32_t fx_det[4] = { dumps, prev_d, RD32(fxwd, 0x04u), RD32(fxwd, 0x0Cu) };
            z8_diag_err(Z8_DIAG_EV_STALL_CORE2, 0xF5u, dumps, fx_det, sizeof(fx_det));
            diag_kick_cpu2(anc, Z8_DIAG_FREQ_STALL);
        }
    }
}

Z8_DIAG_SEC_POLL void z8_diag_worker_tick(char active_drv, uint64_t now_us) {
    volatile Z8DiagAnchor *anc = diag_anc_init();
    if (!anc) return;

    z8_diag_cpu2_heartbeat(Z8_DIAG_C2STAGE_DIAG_IO, (uint32_t)(uint8_t)active_drv, now_us);

    uint32_t req = diag_xchg_u32(&anc->flush_req_mask, 0u);
    uint32_t en  = __atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE);

    if (!en && !(req & (Z8_DIAG_FREQ_MANUAL | Z8_DIAG_FREQ_SHUTDOWN))) {
        diag_p2_disarm_owned(anc);
        return;
    }
    int hok = z8_diag_init_heap();

    if (req & (Z8_DIAG_FREQ_ERR | Z8_DIAG_FREQ_MANUAL | Z8_DIAG_FREQ_STALL)) {
        uint32_t rc = 0xE001u;
        if (hok) {
            uint32_t trig = (req & Z8_DIAG_FREQ_STALL) ? Z8_DIAG_TRIG_STALL
                          : (req & Z8_DIAG_FREQ_ERR)   ? Z8_DIAG_TRIG_ERR
                                                       : Z8_DIAG_TRIG_MANUAL;
            if (trig == Z8_DIAG_TRIG_MANUAL) z8_diag_ev(Z8_DIAG_EV_MANUAL_EXPORT, 0u, (uint32_t)(uint8_t)active_drv, 0u, 0u);
            rc = diag_flush_err_pkg_to_card(anc, active_drv, trig, now_us);
        }
        __atomic_store_n(&anc->save_status, (rc == 0u) ? Z8_DIAG_SAVE_SAVED : Z8_DIAG_SAVE_IO_ERR, __ATOMIC_RELEASE);
        (void)diag_inc_u32(&anc->save_done_seq);
        if (rc == 0u && (req & Z8_DIAG_FREQ_ERR)) diag_run_post_save_heal(anc, active_drv);
    }

    if (req & Z8_DIAG_FREQ_SHUTDOWN) {
        if (hok) {
            if (diag_xchg_u32(&anc->warn_dirty, 0u)) {
                (void)diag_flush_err_pkg_to_card(anc, active_drv, Z8_DIAG_TRIG_SHUTDOWN, now_us);
            }
            z8_diag_last_op_end(active_drv, Z8_DIAG_OP_NONE, now_us);
            z8_diag_ev(Z8_DIAG_EV_SHUTDOWN_CLEAN, 0u, RD_A32(&anc->boot_seq), (uint32_t)diag_us_to_ms(now_us), 0u);
            (void)diag_write_sess_slot(anc, active_drv, RD_A32(&anc->sess_active_slot) ^ 1u, Z8_DIAG_SESS_CLEAN, now_us);
        }
        (void)diag_inc_u32(&anc->shutdown_flush_ack);
        return;
    }

    if (!hok || !en) return;

    if (RD_A32(&anc->warn_dirty) &&
        diag_elapsed(now_us, RD_A64(&anc->last_warn_ts_us), Z8_DIAG_WARN_IDLE_FLUSH_US) &&
        diag_p2_is_quiet(anc, now_us)) {
        WR32(&anc->warn_dirty, 0u);
        (void)diag_flush_err_pkg_to_card(anc, active_drv, Z8_DIAG_TRIG_WARN, now_us);
    }

    uint64_t lp = RD_A64(&anc->poll_last_us);
    uint64_t ps = now_us + 1u;
    if (!lp || diag_elapsed(ps, lp, Z8_DIAG_POLL_INTERVAL_US)) {
        WR64(&anc->poll_last_us, ps);
        diag_poll_1hz(anc, now_us);
    }
    diag_p2_worker_step(anc, active_drv, now_us);
    z8_diag_cpu2_heartbeat(Z8_DIAG_C2STAGE_IDLE, 0u, now_us);
}

Z8_DIAG_SEC_EXT4 void z8_diag_ev_enr_start(uint32_t src, uint32_t target, uint32_t req_seq) {
    const volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || !z8_diag_is_enabled()) return;
    uint32_t drv = diag_blk_u32(BLK_ZNF1, offsetof(Z8NfControlState, active_drive));
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    uint32_t pv = (h && h->photo_vid_ptr) ? *h->photo_vid_ptr : 0u;
    uint32_t sm = pv ? ((h && h->subj_video_ptr) ? *h->subj_video_ptr : 0u)
                     : ((h && h->subj_photo_ptr) ? *h->subj_photo_ptr : 0u);
#else
    const volatile uint8_t *sdb = (const volatile uint8_t *)(uintptr_t)DIAG_VA_AF_AREA_PHOTO;
    uint32_t pv = RD32(sdb, (uint32_t)(DIAG_VA_PHOTO_VID_SW - DIAG_VA_AF_AREA_PHOTO));
    uint32_t sm = RD32(sdb, pv ? (uint32_t)(DIAG_VA_SUBJ_VIDEO - DIAG_VA_AF_AREA_PHOTO)
                               : (uint32_t)(DIAG_VA_SUBJ_PHOTO - DIAG_VA_AF_AREA_PHOTO));
#endif
    z8_diag_ev_ex(Z8_DIAG_EV_ENR_START, (uint16_t)(((src & 0xFFu) << 8u) | (target & 0xFFu)), 0u,
                  req_seq, drv, sm, RD_A32(&anc->warm_resume_count), pv, 0u, 0u, 0u);
}

Z8_DIAG_SEC_EXT4 void z8_diag_ev_enr_detect(uint32_t src, uint32_t req_seq,
                                            uint32_t w, uint32_t h, uint32_t decode_ms,
                                            uint32_t npu_n, uint32_t cpu_n,
                                            const void *boxes_xywh, uint32_t latch_pack) {
    if (!z8_diag_is_enabled()) return;
    uint32_t pk[4] = { 0u, 0u, 0u, 0u };
    const Z8PbfBox *bx = (const Z8PbfBox *)boxes_xywh;
    uint32_t tot = npu_n + cpu_n;
    if (bx) {
        for (uint32_t i = 0u; i < 4u && i < tot; ++i) {
            uint32_t x = (bx[i].x > 0) ? ((uint32_t)bx[i].x >> 2u) : 0u;
            uint32_t y = (bx[i].y > 0) ? ((uint32_t)bx[i].y >> 2u) : 0u;
            uint32_t bw = (bx[i].w > 0) ? ((uint32_t)bx[i].w >> 2u) : 0u;
            uint32_t bh = (bx[i].h > 0) ? ((uint32_t)bx[i].h >> 2u) : 0u;
            if (x > 255u) x = 255u;
            if (y > 255u) y = 255u;
            if (bw > 255u) bw = 255u;
            if (bh > 255u) bh = 255u;
            pk[i] = x | (y << 8u) | (bw << 16u) | (bh << 24u);
        }
    }
    uint16_t arg16 = (uint16_t)(((src & 1u) << 15u) | (decode_ms & 0x7FFFu));
    z8_diag_ev_ex(Z8_DIAG_EV_ENR_DETECT, arg16, 0u,
                  req_seq, ((w & 0xFFFFu) << 16u) | (h & 0xFFFFu),
                  ((npu_n & 0xFFFFu) << 16u) | (cpu_n & 0xFFFFu),
                  latch_pack, pk[0], pk[1], pk[2], pk[3]);
}

Z8_DIAG_SEC_EXT4 void z8_diag_on_enr_wait(uint32_t req_seq, uint32_t elapsed_ms, int is_timeout) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || !z8_diag_is_enabled()) return;
    if (RD_A32(&anc->enr_wait_req) != req_seq) {
        if (is_timeout) return;
        WR32(&anc->enr_wait_req, req_seq);
        WR32(&anc->enr_wait_mask, 0u);
    }
    uint32_t mask = RD_A32(&anc->enr_wait_mask);
    uint32_t bit = is_timeout ? 4u : ((elapsed_ms >= 1000u) ? 2u : 1u);
    if (is_timeout && !(mask & 1u)) return;
    if (mask & bit) return;
    WR32(&anc->enr_wait_mask, mask | bit);

    const volatile void *hub = diag_blk_ok(BLK_AIH1);
    uint32_t ldr_st = hub ? RD32(hub, OFF_AIH_LDR_STATE) : 0u;
    uint32_t latch  = hub ? RD32(hub, OFF_AIH_SAFE_LATCH) : 0u;
    uint32_t rb_tot = hub ? RD32(hub, OFF_AIH_ROLLBACK_TOTAL) : 0u;
    uint32_t qwaits = hub ? RD32(hub, OFF_AIH_QUIESCE_WAITS) : 0u;
    uint32_t qmask  = hub ? RD32(hub, OFF_AIH_QMASK) : 0u;
    uint32_t qdrv   = hub ? RD32(hub, OFF_AIH_QDRV) : 0u;
    uint32_t rreas  = hub ? RD32(hub, OFF_AIH_ROUTER_REASON) : 0u;
    uint32_t fn_st  = hub ? RD32(hub, OFF_AIH_SLOTS + 1u * STRIDE_AIH_SLOT + OFF_AIH_SLOT_STATE) : 0u;
    uint32_t a1_st  = hub ? RD32(hub, OFF_AIH_SLOTS + 2u * STRIDE_AIH_SLOT + OFF_AIH_SLOT_STATE) : 0u;
    uint32_t l5_st  = hub ? RD32(hub, OFF_AIH_SLOTS + 3u * STRIDE_AIH_SLOT + OFF_AIH_SLOT_STATE) : 0u;
    uint32_t c2_st  = diag_read_c2_state();
    uint32_t c2_ffm = diag_read_c2_fw_fault_mb();
    uint32_t s3_mag = diag_blk_u32(BLK_SLOT3, 0u);
    uint32_t pack_b = (ldr_st & 0xFFu) | ((latch & 0xFFu) << 8u) |
                      ((c2_st & 0xFFu) << 16u) | ((rreas & 0xFFu) << 24u);
    uint32_t pack_c = (fn_st & 0xFFu) | ((a1_st & 0xFFu) << 8u) |
                      ((l5_st & 0xFFu) << 16u) | (((c2_ffm >> 16u) & 1u) << 24u);
    uint32_t pack_h = (c2_ffm & 0xFFFFu) | ((qdrv & 0xFFu) << 16u);
    z8_diag_ev_ex(Z8_DIAG_EV_ENR_WAIT, (uint16_t)(elapsed_ms > 65535u ? 65535u : elapsed_ms), 0u,
                  req_seq, pack_b, pack_c, s3_mag, qmask, rb_tot, qwaits, pack_h);
}

Z8_DIAG_SEC_EXT4 void z8_diag_ev_ldr_rollback(uint32_t need_rb, uint32_t packed_slots, uint32_t rb_total) {
    if (!z8_diag_is_enabled()) return;
    uint32_t stby = diag_blk_u32(BLK_STBY, 0u);
    uint32_t sbp  = diag_is_bypass(0) ? 1u : 0u;
    z8_diag_ev(Z8_DIAG_EV_LDR_ROLLBACK, (uint16_t)need_rb,
               (stby & 0xFFFFu) | (sbp << 16u), packed_slots, rb_total);
}

/* ============================================================================
 * 9. Phase 1.1 Extended Builders: CARD / ECFG / NBOD / BRDC / PCRS TLVs,
 *    LAST_OP.BIN Checkpoint, CPU2 Watchdog & 'MFBX' Candidate Box Snapshots
 *    (Placed in Z8_DIAG_SEC_EXT / Z8_DIAG_SEC_EXT2: .reserve_font_a / _b)
 * ============================================================================ */

static const Z8_DIAG_RODATA char k_card_files[] =
    "FACENP.BIN\0"      /* 0  */
    "FACEMDL_A1A.BIN\0" /* 1  */
    "FACEA1A.BIN\0"     /* 2  */
    "LAND5MDL.BIN\0"    /* 3  */
    "PCNNP700.BIN\0"    /* 4  */
    "PCNNP744.BIN\0"    /* 5  */
    "PCNNP74R.BIN\0"    /* 6  */
    "PCNNP740.BIN\0"    /* 7  */
    "PCNNP750.BIN\0"    /* 8  */
    "PCNNP754.BIN\0"    /* 9  */
    "BIRDNP.BIN\0"      /* 10 */
    "BODYNP.BIN\0"      /* 11 */
    "FACEGAL2.BIN\0"    /* 12 */
    "FVAULT2.BIN\0"     /* 13 */
    "SAFE.FLAG\0"       /* 14 */
    "NO_HEAL.REQ\0"     /* 15 */
    "SLTCARD0.CFG\0"    /* 16 (also checks '1') */
    "FACECFG0.CFG\0"    /* 17 (also checks '1') */
    "AFOPT0.CFG\0"      /* 18 (also checks '1') */
    "FACETHM.BIN\0";    /* 19 */

static const Z8_DIAG_RODATA char k_card_dirs[] =
    "FWEXT\0"
    "FENESTRA\0"
    "FWEXT\\FWEXT\0"
    "DCIM\\FWEXT\0"
    "FWEXT\\DIAG\0";

static const Z8_DIAG_RODATA char k_card_mis[] =
    "FACENP.BIN\0"
    "LAND5MDL.BIN\0"
    "PCNNP744.BIN\0"
    "SAFE.FLAG\0";

static Z8_DIAG_SEC_EXT Z8_DIAG_NOINLINE int phys_file_exists(const char *path) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    int32_t fd = (h && h->card_phys_open) ? h->card_phys_open(h->ctx, path, 0u, 0x20u)
               : (h && h->card_open)      ? h->card_open(h->ctx, path, 0u, 0x20u) : -1;
    if (fd >= 0) { if (h && h->card_close) (void)h->card_close(h->ctx, fd); return 1; }
    return 0;
#else
    int32_t fd = ROM_RAW_OPEN(path, 0u, 0x20u);
    if (fd >= 0 && (uint32_t)fd != 0x7FFF0000u) { (void)ROM_CARD_CLOSE(fd); return 1; }
    return 0;
#endif
}

static Z8_DIAG_SEC_EXT Z8_DIAG_NOINLINE int phys_dir_exists(const char *path) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (h && h->card_phys_dir_exists) return h->card_phys_dir_exists(h->ctx, path);
    return phys_file_exists(path);
#else
    int32_t fd = -1;
    uint32_t rc = ROM_RAW_OPENDIR(path, &fd);
    if (rc == 0u && fd >= 0) { (void)ROM_DIR_CLOSE(fd); return 1; }
    return 0;
#endif
}

static Z8_DIAG_SEC_EXT char *pcat(char *dst, const char *s) {
    while (*s) *dst++ = *s++;
    *dst = '\0';
    return dst;
}

static Z8_DIAG_SEC_EXT uint32_t phys_probe_dir_files(char drv, const char *subdir) {
    char buf[40];
    uint32_t mask = 0u;
    const char *s = k_card_files;
    for (uint32_t i = 0u; i < 20u; ++i) {
        char *p = buf;
        *p++ = drv; *p++ = ':'; *p++ = '\\';
        p = pcat(p, subdir);
        *p++ = '\\';
        char *fn_start = p;
        p = pcat(p, s);
        int hit = phys_file_exists(buf);
        if (!hit && i >= 16u && i <= 18u) {
            /* Also check slot-1 CFG twin (*1.CFG) */
            for (char *q = fn_start; *q; ++q) {
                if (*q == '0') { *q = '1'; break; }
            }
            hit = phys_file_exists(buf);
        }
        if (hit) mask |= (1u << i);
        while (*s++) {}
    }
    return mask;
}

static Z8_DIAG_SEC_EXT Z8_DIAG_NOINLINE void diag_probe_phys_cards(Z8DiagTlvCard *out) {
    diag_zero(out, sizeof(*out));
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    uint32_t ra = (h && h->phys_reg_a_ptr) ? *h->phys_reg_a_ptr : 2u; /* default A present */
    uint32_t rb = (h && h->phys_reg_b_ptr) ? *h->phys_reg_b_ptr : 1u; /* default B absent  */
#else
    uint32_t ra = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_PHYS_REG_A;
    uint32_t rb = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_PHYS_REG_B;
#endif
    uint32_t regs[2] = { ra, rb };
    uint8_t  pres[2] = { (uint8_t)(((ra >> 1u) & 1u) != 0u), (uint8_t)((rb & 1u) == 0u) };
    for (uint32_t s = 0u; s < 2u; ++s) {
        Z8DiagCardSlot *cs = &out->slot[s];
        cs->raw_reg      = regs[s];
        cs->phys_present = pres[s];
        if (!pres[s]) continue;
        char drv = (s == 0u) ? 'A' : 'B';
        char path[40];
        path[0] = drv; path[1] = ':'; path[2] = '\\'; path[3] = '\0';
        cs->root_mounted = (uint8_t)(phys_dir_exists(path) ? 1u : 0u);
        const char *ds = k_card_dirs;
        for (uint32_t i = 0u; i < 5u; ++i) {
            pcat(path + 3, ds);
            if (phys_dir_exists(path)) cs->dir_mask |= (uint8_t)(1u << i);
            while (*ds++) {}
        }
        const char *ms = k_card_mis;
        for (uint32_t i = 0u; i < 4u; ++i) {
            pcat(path + 3, ms);
            if (phys_file_exists(path)) cs->misplaced_root_mask |= (uint8_t)(1u << i);
            while (*ms++) {}
        }
        if (cs->dir_mask & Z8_DIAG_CARD_DIR_FWEXT) {
            cs->fwext_file_mask = phys_probe_dir_files(drv, k_card_dirs);
        }
        if (cs->dir_mask & Z8_DIAG_CARD_DIR_FENESTRA) {
            cs->fenestra_file_mask = phys_probe_dir_files(drv, k_card_dirs + 6u);
        }
    }
}

static Z8_DIAG_SEC_EXT Z8_DIAG_NOINLINE void diag_fill_ecfg(volatile Z8DiagAnchor *anc, Z8DiagTlvEcfg *ec) {
    diag_zero(ec, sizeof(*ec));
    ec->no_heal_req = (uint8_t)(RD_A32(&anc->no_heal_req) ? 1u : 0u);
    const volatile void *nf = diag_blk_ok(BLK_ZNF1);
    if (nf) ec->boot_cfg_loaded = RD32(nf, offsetof(Z8NfControlState, boot_cfg_loaded));

    const volatile void *fp = diag_blk_ok(BLK_ZFP1);
    if (fp) {
        ec->fp_mode           = RD32(fp, 0x08u);
        ec->fp_confirm_frames = (uint8_t)RD32(fp, 0x10u);
        ec->fp_hold_frames    = (uint8_t)RD32(fp, 0x14u);
        ec->fp_sim_thresh_q15 = (int32_t)RD32(fp, 0x30u);
        ec->fp_margin_q15     = (int32_t)RD32(fp, 0x34u);
    }

    /* Strictly explicit scalar config offsets from Z8AiUiState (0x008..0x108); NEVER touch persons[] @ +0x120! */
    const volatile void *ui = diag_blk_ok(BLK_ZAU1);
    if (ui) {
        ec->fp_blue_box_on      = (uint8_t)RD32(ui, 0x008u);
        ec->fp_sensitivity      = (uint8_t)RD32(ui, 0x00Cu);
        ec->fp_multi_vip_policy = (uint8_t)RD32(ui, 0x010u);
        ec->fp_hotkey_btn       = (uint8_t)RD32(ui, 0x014u);
        ec->af_master_on        = (uint8_t)RD32(ui, 0x040u);
        ec->af_preset           = (uint8_t)RD32(ui, 0x044u);
        ec->af_pol_feat_mask    = RD32(ui, 0x048u);
        ec->af_b1_feat_mask     = RD32(ui, 0x04Cu);
        ec->af_wave2_on         = (uint8_t)RD32(ui, 0x050u);
        ec->af_b1_enabled       = (uint8_t)RD32(ui, 0x058u);
        ec->auto_learn_on       = (uint8_t)(RD32(ui, 0x0E8u) ? 1u : 0u);
        ec->enroll_trigger_mode = (uint8_t)RD32(ui, 0x0FCu);
        ec->person_count        = RD32(ui, 0x104u);
        ec->active_models_mask  = RD32(ui, 0x108u);
    }

#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (h && h->fpf2) diag_copy(ec->fpf2, h->fpf2, 64u);
    if (h && h->ecfg_fill) h->ecfg_fill(h->ctx, ec);
#else
    diag_copy(ec->fpf2, (const volatile void *)(uintptr_t)DIAG_VA_FPF2_STATE, 64u);
    ext_cfg_diag_fill_ecfg(ec);
#endif
}

static Z8_DIAG_SEC_EXT Z8_DIAG_NOINLINE void diag_fill_nbod(Z8DiagTlvNbod *nb) {
    diag_zero(nb, sizeof(*nb));
    nb->af_area_video = 0xFFFFFFFFu;
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (!h) return;
    if (h->photo_vid_ptr)    nb->photo_video_sw    = *h->photo_vid_ptr;
    if (h->af_area_ptr)      nb->af_area_photo     = *h->af_area_ptr;
    if (h->focus_mode_ptr)   nb->focus_mode        = *h->focus_mode_ptr;
    if (h->subj_photo_ptr)   nb->subj_detect_photo = *h->subj_photo_ptr;
    if (h->subj_video_ptr)   nb->subj_detect_video = *h->subj_video_ptr;
    if (h->pic_review_ptr)   nb->picture_review    = *h->pic_review_ptr;
    if (h->c64_photo_pc_ptr) nb->c64_photo_pc      = *h->c64_photo_pc_ptr;
    if (h->c64_video_pc_ptr) nb->c64_video_pc      = *h->c64_video_pc_ptr;
    if (h->af_in_focus_ptr)  nb->af_in_focus       = *h->af_in_focus_ptr;
    if (h->usb_conn_ptr)     nb->usb_connected     = *h->usb_conn_ptr;
    if (h->standby_kept_ptr) nb->standby_kept      = *h->standby_kept_ptr;
#else
    nb->photo_video_sw    = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_PHOTO_VID_SW;
    nb->af_area_photo     = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_AF_AREA_PHOTO;
    nb->focus_mode        = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_FOCUS_MODE;
    nb->subj_detect_photo = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_SUBJ_PHOTO;
    nb->subj_detect_video = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_SUBJ_VIDEO;
    nb->picture_review    = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_PIC_REVIEW;
    nb->c64_photo_pc      = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_C64_PHOTO_PC;
    nb->c64_video_pc      = *(const volatile uint32_t *)(uintptr_t)DIAG_VA_C64_VIDEO_PC;
    nb->af_in_focus       = *(const volatile uint8_t  *)(uintptr_t)DIAG_VA_AF_IN_FOCUS;
    live_ui_diag_read_usb_stby(&nb->usb_connected, &nb->standby_kept);
#endif
}

static Z8_DIAG_SEC_EXT Z8_DIAG_NOINLINE uint32_t diag_push_tlv(uint8_t *buf, uint32_t off, uint32_t cap,
                                              uint32_t tag, const void *src, uint32_t len,
                                              uint32_t *tlv_cnt) {
    if (off + 8u + len > cap) return off;
    uint32_t *thw = (uint32_t *)(void *)(buf + off);
    thw[0] = tag;
    thw[1] = len;
    diag_copy(buf + off + 8u, src, len);
    (*tlv_cnt)++;
    return off + 8u + len;
}

/* ============================================================================
 * 9.5 Preview Tear ('PVTR') & Dual-Model / Strategy AF ('AFDM' + 'AFST')
 *     Placed exclusively in Z8_DIAG_SEC_AF (.reserve_slot_b.diag_af / _ro)
 * ============================================================================ */

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_DIAG_HOST_TEST)
#define DIAG_RODATA_AF __attribute__((section(".reserve_slot_b.diag_af_ro")))
#else
#define DIAG_RODATA_AF
#endif

enum diag_af_blk_id {
    AFB_ASY1 = 0, AFB_M1B1, AFB_AHD1, AFB_FC2Z, AFB_AC2Z, AFB_ZRB1,
    AFB_ZSP1, AFB_CVT1, AFB_B1L4_MBOX, AFB_B1L4_TELEM, AFB_OSB1, AFB_PLN1,
    AFB_COUNT
};

typedef struct { uint16_t rel; uint16_t len; uint32_t magic; } DiagAfBlkDesc;

static const DIAG_RODATA_AF DiagAfBlkDesc k_af_blks[AFB_COUNT] = {
    { DIAG_REL_ASY1,        256u, MAGIC_ASY1 },
    { DIAG_REL_M1B1,       1024u, MAGIC_M1B1 },
    { DIAG_REL_AHD1,       2112u, MAGIC_AHD1 },
    { DIAG_REL_FC2Z,        512u, MAGIC_FC2Z },
    { DIAG_REL_AC2Z,        512u, MAGIC_AC2Z },
    { DIAG_REL_ZRB1,        128u, MAGIC_ZRB1 },
    { DIAG_REL_ZSP1,        384u, MAGIC_ZSP1 },
    { DIAG_REL_CVT1,        256u, MAGIC_CVT1 },
    { DIAG_REL_B1L4_MBOX,    32u, MAGIC_B1L4 },
    { DIAG_REL_B1L4_TELEM,   16u, 0u         },
    { DIAG_REL_OSB1,         64u, MAGIC_OSB1 },
    { DIAG_REL_PLN1,         64u, MAGIC_PLN1 }
};

static Z8_DIAG_SEC_AF Z8_DIAG_NOINLINE const volatile void *diag_af_blk(uint32_t id) {
    if (id >= AFB_COUNT) return NULL;
    const DiagAfBlkDesc *d = &k_af_blks[id];
    uint64_t va = DIAG_TAIL_BASE_VA + (uint64_t)d->rel;
    if (!z8_diag_va_allowed(va, d->len)) return NULL;
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (!h) return NULL;
    void *const ptrs[AFB_COUNT] = {
        h->asy1, h->m1b1, h->ahd1, h->fc2z, h->ac2z, h->zrb1,
        h->zsp1, h->cvt1, h->b1l4_mbox, h->b1l4_telem, h->osb1, h->pln1
    };
    const volatile void *p = (const volatile void *)ptrs[id];
#else
    const volatile void *p = (const volatile void *)(uintptr_t)va;
#endif
    if (!p) return NULL;
    uint32_t moff = (id == AFB_B1L4_MBOX) ? 4u : 0u;
    if (d->magic && __atomic_load_n((const volatile uint32_t *)((const volatile uint8_t *)p + moff),
                                    __ATOMIC_ACQUIRE) != d->magic) {
        return NULL;
    }
    return p;
}

static Z8_DIAG_SEC_AF Z8_DIAG_NOINLINE uint32_t diag_pack_sat16(uint32_t lo, uint32_t hi) {
    if (lo > 0xFFFFu) lo = 0xFFFFu;
    if (hi > 0xFFFFu) hi = 0xFFFFu;
    return lo | (hi << 16u);
}

static inline uint32_t diag_sat8(uint32_t v) { return (v > 0xFFu) ? 0xFFu : v; }

static Z8_DIAG_SEC_AF uint16_t diag_clamp_i16_u16(int32_t v) {
    if (v < -32768) v = -32768;
    else if (v > 32767) v = 32767;
    return (uint16_t)(int16_t)v;
}

static Z8_DIAG_SEC_AF uint32_t diag_popcnt32(uint32_t x) {
    uint32_t c = 0u;
    while (x) { x &= (x - 1u); c++; }
    return c;
}

static Z8_DIAG_SEC_AF Z8_DIAG_NOINLINE const volatile void *diag_pvtr_ptr(void) {
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    const volatile void *p = (h && h->pvtr) ? (const volatile void *)h->pvtr : NULL;
#else
    const volatile void *p = (const volatile void *)(uintptr_t)DIAG_VA_PV_TELEM;
#endif
    if (!p || !z8_diag_va_allowed(DIAG_VA_PV_TELEM, 128u)) return NULL;
    return (__atomic_load_n((const volatile uint32_t *)p, __ATOMIC_ACQUIRE) == MAGIC_PVTR) ? p : NULL;
}

static Z8_DIAG_SEC_AF Z8_DIAG_NOINLINE void diag_fill_afdm_tlv(Z8DiagTlvAfdm *out, uint32_t *out_err_sum) {
    diag_zero(out, sizeof(*out));
    const volatile void *b[6];
    uint32_t pm = 0u;
    for (uint32_t i = 0u; i < 6u; ++i) {
        b[i] = diag_af_blk(i);
        if (b[i]) pm |= (1u << i);
    }
    const volatile void *asy  = b[AFB_ASY1];
    const volatile void *m1   = b[AFB_M1B1];
    const volatile void *ahd  = b[AFB_AHD1];
    const volatile void *fc   = b[AFB_FC2Z];
    const volatile void *ac   = b[AFB_AC2Z];
    const volatile void *zrb  = b[AFB_ZRB1];
    const volatile void *c2l3 = z8_diag_va_allowed(DIAG_TAIL_BASE_VA + 0x4E00u, 256u) ? diag_blk_ok(BLK_C2L3) : NULL;
    out->present_mask = pm;

    if (m1) {
        out->m1_state_pack =
            (RD32(m1, 0x018u) & 0xFFu) |
            ((RD32(m1, 0x090u) & 0xFFu) << 8u) |
            ((RD32(m1, 0x080u) & 0x0Fu) << 16u) |
            ((RD32(m1, 0x010u) ? 1u : 0u) << 20u) |
            ((RD32(m1, 0x014u) ? 1u : 0u) << 21u) |
            ((RD32(m1, 0x008u) ? 1u : 0u) << 22u) |
            ((RD32(m1, 0x0B4u) ? 1u : 0u) << 23u) |
            ((RD32(m1, 0x0BCu) & 0xFFu) << 24u);
    }

    uint32_t c2_mdl = c2l3 ? (RD32(c2l3, 0x08u) & 0xFFu) : 0u;
    uint32_t c2_ho  = c2l3 ? (RD32(c2l3, 0xC4u) & 0xFFu) : 0u;
    uint32_t z_veh  = zrb  ? (RD32(zrb,  0x18u) & 0x0Fu) : 0u;
    uint32_t z_ani  = zrb  ? (RD32(zrb,  0x1Cu) & 0x0Fu) : 0u;
    uint32_t z_err  = zrb  ? (RD32(zrb,  0x30u) & 0xFFu) : 0u;
    out->c2_coord_pack = c2_mdl | (c2_ho << 8u) | (z_veh << 16u) | (z_ani << 20u) | (z_err << 24u);

    if (c2l3) diag_copy(&out->c2_active_ticks_ok, (const volatile uint8_t *)c2l3 + 0xF4u, 12u);

    uint32_t ahd_ok  = asy ? RD32(asy, 0xC0u) : 0u;
    uint32_t ahd_err = asy ? RD32(asy, 0xC4u) : 0u;
    if (m1 && (!asy || (!ahd_ok && !ahd_err))) {
        ahd_ok  = RD32(m1, 0x20u);
        ahd_err = RD32(m1, 0x24u);
    }
    out->auto_hd_frames_ok  = ahd_ok;
    out->auto_hd_frames_err = ahd_err;

    uint32_t crop_us  = asy ? RD32(asy, 0xCCu) : 0u;
    uint32_t infer_us = asy ? RD32(asy, 0xE8u) : 0u;
    uint32_t dec_us   = asy ? RD32(asy, 0xC8u) : 0u;
    uint32_t e2e_us   = 0u;
    uint32_t ani_std  = asy ? (RD32(asy, 0xD4u) & 0xFFFFu) : 0u;
    uint32_t veh_std  = asy ? (RD32(asy, 0xD8u) & 0xFFFFu) : 0u;
    uint32_t spikes   = ahd ? RD32(ahd, 0x10u) : 0u;
    uint32_t l0_fb    = ahd ? RD32(ahd, 0x14u) : 0u;
    if (ahd && RD32(ahd, 0x0Cu) > 0u) {
        uint32_t idx = (RD32(ahd, 0x08u) - 1u) & 31u;
        const volatile uint8_t *ent = (const volatile uint8_t *)ahd + 0x40u + idx * 64u;
        if (!crop_us)  crop_us  = RD32(ent, 0x08u);
        if (!infer_us) infer_us = RD32(ent, 0x20u);
        if (!dec_us)   dec_us   = RD32(ent, 0x24u);
        e2e_us = RD32(ent, 0x28u);
        if (!asy || (!ani_std && !veh_std)) {
            ani_std = RD16(ent, 0x30u);
            veh_std = RD16(ent, 0x34u);
        }
    }
    if (!e2e_us) e2e_us = crop_us + infer_us + dec_us;
    out->auto_hd_crop_infer_us = diag_pack_sat16(crop_us, infer_us);
    out->auto_hd_e2e_dec_us    = diag_pack_sat16(dec_us, e2e_us);
    out->auto_hd_drops_pack    = diag_pack_sat16(asy ? RD32(asy, 0xE4u) : 0u,
                                                 asy ? RD32(asy, 0xF0u) : (c2l3 ? RD32(c2l3, 0xE0u) : 0u));
    out->auto_hd_cands_pack    = diag_sat8(ani_std) | (diag_sat8(veh_std) << 8u) |
                                 (diag_sat8(spikes) << 16u) | (diag_sat8(l0_fb) << 24u);

    uint32_t bird_err = 0u, ppl_err = 0u, ppl_mis = 0u, ac_err = 0u;
    if (asy) {
        const volatile uint8_t *ab = (const volatile uint8_t *)asy;
        diag_copy(&out->bird_real_nn_frames, ab + 0x2Cu, 8u);
        diag_copy(&out->bird_stale_drops,    ab + 0x20u, 12u);
        out->bird_subj_confirm_vetoes = RD32(asy, 0x48u);
        out->bird_b1_real_nn_applied  = RD32(asy, 0x3Cu);
        out->bird_load_shed_skips     = RD32(asy, 0x34u);
        bird_err                      = RD32(asy, 0x44u);
        out->bird_c2_err_count        = bird_err;
        out->bird_ewma_total_us       = RD32(asy, 0x38u);
        diag_copy(&out->bird_b1_last_meta,   ab + 0x58u, 8u);

        out->ppl_b1_hook_calls        = RD32(asy, 0x0Cu);
        diag_copy(&out->ppl_fc2z_b1_entries, ab + 0x14u, 8u);
        out->ppl_fc2z_b1_subj_matched = RD32(asy, 0xB4u);
        diag_copy(&out->ppl_fc2z_b1_rescues, ab + 0xA8u, 12u);
        out->ppl_fc2z_b1_drop_packed  = RD32(asy, 0xBCu);
        out->ppl_over_33ms_frames     = RD32(asy, 0x70u);
        diag_copy(&out->ppl_ewma_tick_us,    ab + 0x9Cu, 8u);
        ppl_err = RD32(asy, 0x80u);
        ppl_mis = RD32(asy, 0x88u);
        out->ppl_err_mismatch_pack    = diag_pack_sat16(ppl_err, ppl_mis & 0xFFFFu);
    }

    if (ac) {
        ac_err = RD32(ac, 0x54u);
        out->ac2z_status_pack =
            (RD32(ac, 0x08u) ? 1u : 0u) |
            ((RD32(ac, 0x0Cu) ? 1u : 0u) << 1u) |
            ((RD32(ac, 0x10u) ? 1u : 0u) << 2u) |
            ((RD32(ac, 0x18u) ? 1u : 0u) << 3u) |
            (((uint32_t)RD8(ac, 0x89u) & 0x0Fu) << 4u) |
            (((uint32_t)RD8(ac, 0x8Au) & 0x0Fu) << 8u) |
            ((RD8(ac, 0x8Bu) ? 1u : 0u) << 12u) |
            ((uint32_t)RD8(ac, 0x5Eu) << 16u) |
            ((ac_err & 0xFFu) << 24u);
        diag_copy(&out->ac2z_s36_runs, (const volatile uint8_t *)ac + 0x38u, 28u);
        out->ac2z_timing_pack    = diag_pack_sat16(RD32(ac, 0x28u), RD32(ac, 0x2Cu));
        out->ac2z_zoom_eye_pack  = (uint32_t)RD16(ac, 0x8Cu) | ((uint32_t)RD16(ac, 0xA2u) << 16u);
        out->ac2z_head_body_pack = (uint32_t)RD16(ac, 0xA0u) | ((uint32_t)RD16(ac, 0x9Eu) << 16u);
    }

    if (fc) {
        out->fc2z_live_pack =
            (uint32_t)RD16(fc, 0x8Cu) |
            ((RD32(fc, 0x0Cu) ? 1u : 0u) << 16u) |
            (((uint32_t)RD8(fc, 0x8Au) & 0x0Fu) << 20u);
    }

    if (out_err_sum) {
        *out_err_sum = bird_err + ppl_err + ahd_err + ac_err + ppl_mis + l0_fb;
    }
}

static Z8_DIAG_SEC_AF Z8_DIAG_NOINLINE void diag_fill_afst_tlv(Z8DiagTlvAfst *out) {
    diag_zero(out, sizeof(*out));
    const volatile void *zsp = diag_af_blk(AFB_ZSP1);
    const volatile void *cvt = diag_af_blk(AFB_CVT1);
    const volatile void *mb  = diag_af_blk(AFB_B1L4_MBOX);
    const volatile void *tm  = diag_af_blk(AFB_B1L4_TELEM);
    const volatile void *osb = diag_af_blk(AFB_OSB1);
    const volatile void *pln = diag_af_blk(AFB_PLN1);

    uint32_t pm = 0u;
    uint32_t l4_calls = tm ? RD32(tm, 0x00u) : 0u;
    int has_b1l4 = (mb != NULL || l4_calls != 0u) ? 1 : 0;
    if (zsp)      pm |= Z8_DIAG_AFST_HAS_ZSP1;
    if (cvt)      pm |= Z8_DIAG_AFST_HAS_CVT1;
    if (has_b1l4) pm |= Z8_DIAG_AFST_HAS_B1L4;
    if (osb)      pm |= Z8_DIAG_AFST_HAS_OSB1;
    if (pln)      pm |= Z8_DIAG_AFST_HAS_PLN1;
    out->present_mask = pm;

    if (zsp) {
        const volatile uint8_t *zb = (const volatile uint8_t *)zsp;
        uint32_t spk = RD8(zsp, 0x16Cu);
        if (spk > 7u) spk = 7u;
        out->zsp_ctrl_pack =
            (RD32(zsp, 0x008u) ? 1u : 0u) |
            ((RD32(zsp, 0x00Cu) & 7u) << 1u) |
            ((RD32(zsp, 0x010u) & 0xFFu) << 8u) |
            ((RD32(zsp, 0x014u) & 0xFFu) << 16u) |
            ((RD32(zsp, 0x054u) ? 1u : 0u) << 24u) |
            ((RD32(zsp, 0x090u) ? 1u : 0u) << 25u) |
            (((uint32_t)RD8(zsp, 0x16Au) & 3u) << 26u) |
            ((RD8(zsp, 0x16Bu) ? 1u : 0u) << 28u) |
            (spk << 29u);
        out->zsp_active_gid    = (int32_t)RD32(zsp, 0x040u);
        out->zsp_last_orig_gid = (int32_t)RD32(zsp, 0x118u);
        out->zsp_part_depth_pack =
            (RD32(zsp, 0x080u) & 0xFFu) |
            ((RD32(zsp, 0x12Cu) & 0xFFu) << 8u) |
            ((uint32_t)RD16(zsp, 0x168u) << 16u);
        out->zsp_hook_calls         = RD32(zsp, 0x0E0u);
        diag_copy(&out->zsp_sticky_holds,        zb + 0x0F4u, 20u);
        diag_copy(&out->zsp_part_stabilizations, zb + 0x10Cu, 8u);
        out->zsp_bypass_pack        = diag_pack_sat16(RD32(zsp, 0x0E8u), RD32(zsp, 0x0ECu));
        out->zsp_depth_decoy_blocks = RD32(zsp, 0x138u);
        out->zsp_adaptive_p4_pack   = diag_pack_sat16(RD32(zsp, 0x13Cu), RD32(zsp, 0x140u));
        out->zsp_b1_coast_handoffs  = RD32(zsp, 0x144u);
        diag_copy(&out->zsp_cross_gid_reacqs,    zb + 0x170u, 12u);
    }

    if (cvt) {
        uint32_t rcnt = diag_popcnt32(RD32(cvt, 0x044u));
        uint32_t ncnt = diag_popcnt32(RD32(cvt, 0x048u) & 0x00FFFFFFu);
        out->cvt_ctrl_pack =
            (RD32(cvt, 0x008u) ? 1u : 0u) |
            ((RD32(cvt, 0x00Cu) & 0x7Fu) << 1u) |
            ((uint32_t)RD8(cvt, 0x050u) << 8u) |
            ((RD8(cvt, 0x052u) ? 1u : 0u) << 16u) |
            ((RD8(cvt, 0x053u) ? 1u : 0u) << 17u) |
            ((rcnt & 0x3Fu) << 18u) |
            ((ncnt & 0xFFu) << 24u);
        out->cvt_s1_calls          = RD32(cvt, 0x014u);
        out->cvt_s1_overrides      = RD32(cvt, 0x018u);
        out->cvt_s1_admits         = RD32(cvt, 0x01Cu);
        out->cvt_s1_rejects        = RD32(cvt, 0x020u);
        out->cvt_s1_delta_pack     = diag_pack_sat16(RD32(cvt, 0x024u), RD32(cvt, 0x028u));
        out->cvt_s2_calls          = RD32(cvt, 0x02Cu);
        out->cvt_s2_overrides      = RD32(cvt, 0x030u);
        out->cvt_s2_admits         = RD32(cvt, 0x034u);
        out->cvt_s2_rejects        = RD32(cvt, 0x038u);
        out->cvt_s2_delta_pack     = diag_pack_sat16(RD32(cvt, 0x03Cu), RD32(cvt, 0x040u));
        out->cvt_birds_afon_frames = RD32(cvt, 0x06Cu);
        out->cvt_last_s1_th_pack   = RD32(cvt, 0x058u);
        out->cvt_last_s1_meta_pack = (uint32_t)RD16(cvt, 0x05Cu) |
                                     ((uint32_t)RD8(cvt, 0x055u) << 16u) |
                                     (((uint32_t)RD8(cvt, 0x054u) & 0x7Fu) << 24u) |
                                     ((RD8(cvt, 0x05Eu) ? 1u : 0u) << 31u);
        out->cvt_last_s2_th_pack   = RD32(cvt, 0x064u);
        out->cvt_last_s2_meta_pack = (uint32_t)RD16(cvt, 0x068u) |
                                     ((uint32_t)RD8(cvt, 0x061u) << 16u) |
                                     ((uint32_t)RD8(cvt, 0x060u) << 24u);
    }

    if (has_b1l4) {
        if (tm) diag_copy(&out->l4_hook_calls, tm, 16u);
        if (mb) out->b1l4_last_pack = RD32(mb, 0x0Cu);
    }

    if (osb) {
        out->osb_total_calls     = RD32(osb, 0x1Cu);
        out->osb_trk_corrections = RD32(osb, 0x24u);
        out->osb_bias_xy_q8      = (uint32_t)diag_clamp_i16_u16((int32_t)RD32(osb, 0x10u)) |
                                   ((uint32_t)diag_clamp_i16_u16((int32_t)RD32(osb, 0x14u)) << 16u);
    }

    if (pln) {
        diag_copy(&out->pln_cockpit_refines, (const volatile uint8_t *)pln + 0x28u, 12u);
        out->pln_state_pack = RD32(pln, 0x24u);
    }
}

static Z8_DIAG_SEC_AF Z8_DIAG_NOINLINE uint32_t diag_append_af_tlvs(uint8_t *buf, uint32_t off,
                                                                    uint32_t cap, uint32_t *tlv_cnt) {
    union {
        uint8_t       pvtr[128];
        Z8DiagTlvAfdm afdm;
        Z8DiagTlvAfst afst;
    } u;
    const volatile void *pv = diag_pvtr_ptr();
    if (pv) diag_copy(u.pvtr, pv, 128u);
    else    diag_zero(u.pvtr, 128u);
    off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_PVTR, u.pvtr, (uint32_t)sizeof(u.pvtr), tlv_cnt);
    diag_fill_afdm_tlv(&u.afdm, NULL);
    off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_AFDM, &u.afdm, (uint32_t)sizeof(u.afdm), tlv_cnt);
    diag_fill_afst_tlv(&u.afst);
    off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_AFST, &u.afst, (uint32_t)sizeof(u.afst), tlv_cnt);
    return off;
}

static Z8_DIAG_SEC_AF Z8_DIAG_NOINLINE void diag_poll_afdm_1hz(volatile Z8DiagAnchor *anc, int seeded) {
    Z8DiagTlvAfdm afdm;
    uint32_t af_err = 0u;
    diag_fill_afdm_tlv(&afdm, &af_err);
    uint32_t prev = anc->af_dual_shadow;
    anc->af_dual_shadow = af_err;
    if (seeded && af_err > prev) {
        uint32_t pack_c = (afdm.present_mask & 0xFFu) |
                          (((afdm.ppl_err_mismatch_pack >> 16u) & 0xFFu) << 8u) |
                          (((afdm.ac2z_status_pack >> 24u) & 0xFFu) << 16u) |
                          ((afdm.m1_state_pack & 0xFFu) << 24u);
        diag_ev_core((uint32_t)Z8_DIAG_EV_AF_DUAL_ERR | ((afdm.c2_coord_pack & 0xFFu) << 16u),
                     Z8_DIAG_EVF_WARN, prev, af_err, pack_c, NULL);
    }
}

static Z8_DIAG_SEC_AF Z8_DIAG_NOINLINE void diag_poll_pvtr_1hz(volatile Z8DiagAnchor *anc, int seeded) {
    static const Z8_DIAG_RODATA uint16_t k_pv_ev[3] = {
        Z8_DIAG_EV_PV_SCAN_OVERLAP,
        Z8_DIAG_EV_PV_L0_TEAR_DROP,
        Z8_DIAG_EV_PV_LIVE_TORN
    };
    const volatile void *pv = diag_pvtr_ptr();
    uint32_t cur[3] = { 0u, 0u, 0u };
    uint32_t pack = 0u, anom = 0u;
    if (pv) {
        /* V71r7PvTelem ('PVTR', 128 B @ 0x0A11640180):
         * [0] stock scanout wrap only (isp_gap_40ms_cnt @ +0x24 and
         *     disp_mid_vsync_flip_cnt @ +0x38 stay recorded in PVTR TLV, but are
         *     excluded from WARN auto-flush because low-light LiveView and normal
         *     menu/playback display transitions trigger them without real tearing)
         * [1] Layer 0 raw band tear abort / lag=0 tear drop / POOL_MUTEX 2ms lock fail
         * [2] Live Photo P0TP ring-wrap drop / 16-row pre+post hash tear drop
         *     (logged as informational EVA event only — never triggers ERR_*.BIN
         *     card write because the tear guard already dropped the frame safely) */
        cur[0] = RD32(pv, 0x34u);
        cur[1] = RD32(pv, 0x40u) + RD32(pv, 0x44u) + RD32(pv, 0x54u);
        cur[2] = RD32(pv, 0x68u) + RD32(pv, 0x6Cu);
        pack   = RD32(pv, 0x74u);
        anom   = RD32(pv, 0x7Cu);
    }
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint32_t prev = anc->pv_shadow[i];
        anc->pv_shadow[i] = cur[i];
        if (seeded && cur[i] > prev) {
            uint8_t ev_flags = (i == 2u) ? 0u : Z8_DIAG_EVF_WARN;
            diag_ev_core((uint32_t)k_pv_ev[i] | ((anom & 0xFFFFu) << 16u),
                         ev_flags, prev, cur[i], pack, NULL);
        }
    }
    diag_poll_afdm_1hz(anc, seeded);
}

static Z8_DIAG_SEC_EXT Z8_DIAG_NOINLINE uint32_t diag_append_ext_tlvs(volatile Z8DiagAnchor *anc,
                                                                      const Z8DiagTlvCard *card_snap,
                                                                      uint8_t *buf, uint32_t off,
                                                                      uint32_t cap, uint32_t *tlv_cnt) {
    if (card_snap) {
        off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_CARD, card_snap, sizeof(*card_snap), tlv_cnt);
    }
    Z8DiagTlvEcfg ec;
    diag_fill_ecfg(anc, &ec);
    off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_ECFG, &ec, sizeof(ec), tlv_cnt);

    Z8DiagTlvNbod nb;
    diag_fill_nbod(&nb);
    off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_NBOD, &nb, sizeof(nb), tlv_cnt);

    Z8DiagBreadcrumb brdc[Z8_DIAG_LANE_COUNT];
    diag_copy(brdc, anc->lanes, sizeof(brdc));
    off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_BRDC, brdc, sizeof(brdc), tlv_cnt);

    if (RD_A32(&anc->prev_crash_valid) != 0u) {
        Z8DiagTlvPcrs pcrs;
        diag_copy(&pcrs, &anc->prev_crash, sizeof(pcrs));
        off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_PCRS, &pcrs, sizeof(pcrs), tlv_cnt);
    }

    Z8DiagTlvPhrp phrp;
    z8_diag_fill_phrp_tlv(&phrp);
    off = diag_push_tlv(buf, off, cap, Z8_DIAG_TLV_PHRP, &phrp, (uint32_t)sizeof(phrp), tlv_cnt);

    return diag_append_af_tlvs(buf, off, cap, tlv_cnt);
}

static Z8_DIAG_SEC_EXT3 Z8_DIAG_NOINLINE void diag_write_last_op(char drv, uint32_t op_id, uint32_t stage,
                                                                uint32_t arg0, uint32_t arg1,
                                                                uint32_t in_prog, uint64_t now_us) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || !__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&anc->heap_ready, __ATOMIC_ACQUIRE)) return;
    uint8_t *io = (uint8_t *)(uintptr_t)RD_A64(&anc->io_buf_va);
    if (!io) return;

    Z8DiagLastOp *lo = (Z8DiagLastOp *)(void *)io;
    diag_zero(lo, sizeof(*lo));
    lo->magic        = Z8_DIAG_LAST_OP_MAGIC;
    lo->version      = Z8_DIAG_LAST_OP_VER;
    lo->boot_seq     = RD_A32(&anc->boot_seq);
    lo->op_id        = op_id;
    lo->stage        = stage;
    lo->arg0         = arg0;
    lo->arg1         = arg1;
    lo->c2_state     = diag_read_c2_state();
    lo->loader_state = diag_blk_u32(BLK_AIH1, OFF_AIH_LDR_STATE);
    lo->slot3_magic  = diag_blk_u32(BLK_SLOT3, 0u);
    lo->uptime_ms    = (uint32_t)diag_us_to_ms(now_us);
    lo->in_progress  = in_prog;
    lo->crc32        = diag_crc32(io, offsetof(Z8DiagLastOp, crc32));

    char path[32];
    io_mkdir_diag(path, drv);
    io_build_path(path, drv, SP_LASTOP);
    (void)io_xfer(path, io, sizeof(*lo), 1);
}

Z8_DIAG_SEC_EXT3 void z8_diag_last_op_begin(char active_drv, uint32_t op_id, uint32_t stage,
                                            uint32_t arg0, uint32_t arg1, uint64_t now_us) {
    diag_write_last_op(active_drv, op_id, stage, arg0, arg1, 1u, now_us);
}

Z8_DIAG_SEC_EXT3 void z8_diag_last_op_end(char active_drv, uint32_t op_id, uint64_t now_us) {
    diag_write_last_op(active_drv, op_id, 0u, 0u, 0u, 0u, now_us);
}

Z8_DIAG_SEC_EXT3 void z8_diag_pb_check_cpu2_stall(uint64_t now_us) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc || !__atomic_load_n(&anc->diag_enabled, __ATOMIC_ACQUIRE)) return;
    uint64_t last = __atomic_load_n(&anc->cpu2_last_alive_us, __ATOMIC_ACQUIRE);
    if (!last || RD_A32(&anc->cpu2_stall_reported)) return;
    if (!diag_elapsed(now_us, last, Z8_DIAG_STALL_CPU2_TIMEOUT_US)) return;
    WR32(&anc->cpu2_stall_reported, 1u);

    uint32_t stg = RD_A32(&anc->lanes[Z8_DIAG_LANE_CPU2_WORKER].stage);
    uint32_t a0  = RD_A32(&anc->lanes[Z8_DIAG_LANE_CPU2_WORKER].arg0);
    uint32_t dt_ms = (uint32_t)diag_us_to_ms(now_us - last);
    z8_diag_ev(Z8_DIAG_EV_STALL_CPU2, (uint16_t)stg, a0, dt_ms, diag_blk_u32(BLK_AIH1, OFF_AIH_LDR_STATE));

    /* Only write FXCRASH.LOG if cardslot CSL1.lock (+0x48) is 0 (bus not mid-probe!) */
    const volatile void *csl = diag_blk_ok(BLK_CSL1);
    if (csl && RD32(csl, 0x48u) != 0u) return;
#ifdef Z8_DIAG_HOST_TEST
    const Z8DiagHostOps *h = diag_hops();
    if (h && h->flight_write_crash) h->flight_write_crash(h->ctx, SP_CPU2HUNG);
#else
    (void)v71r7_flight_write_crash_log(SP_CPU2HUNG, v71r7_flight_ticks());
#endif
}

static Z8_DIAG_SEC_EXT3 Z8DiagDetBox16 diag_pack_box16(const Z8PbfBox *b) {
    Z8DiagDetBox16 o = { 0, 0, 0, 0 };
    if (!b) return o;
    o.x = (int16_t)((b->x < -32768) ? -32768 : (b->x > 32767 ? 32767 : b->x));
    o.y = (int16_t)((b->y < -32768) ? -32768 : (b->y > 32767 ? 32767 : b->y));
    o.w = (int16_t)((b->w < -32768) ? -32768 : (b->w > 32767 ? 32767 : b->w));
    o.h = (int16_t)((b->h < -32768) ? -32768 : (b->h > 32767 ? 32767 : b->h));
    return o;
}

Z8_DIAG_SEC_EXT3 void z8_diag_record_shoot_det(uint32_t req_seq, uint32_t npu_n, uint32_t cpu_n,
                                              uint32_t filtered_fp_n, uint32_t tier,
                                              const void *boxes, uint32_t box_cnt) {
    volatile Z8DiagAnchor *anc = diag_anc_ok();
    if (!anc) return;
    WR32(&anc->shoot_det_req_seq, req_seq);
    WR32(&anc->shoot_det_pack,
         (npu_n & 0xFFu) | ((cpu_n & 0xFFu) << 8u) |
         ((filtered_fp_n & 0xFFu) << 16u) | ((tier & 0xFFu) << 24u));
    const Z8PbfBox *bx = (const Z8PbfBox *)boxes;
    for (uint32_t i = 0u; i < 3u; ++i) {
        Z8DiagDetBox16 b16 = (bx && i < box_cnt) ? diag_pack_box16(&bx[i]) : (Z8DiagDetBox16){ 0, 0, 0, 0 };
        anc->shoot_raw_boxes[i].x = b16.x;
        anc->shoot_raw_boxes[i].y = b16.y;
        anc->shoot_raw_boxes[i].w = b16.w;
        anc->shoot_raw_boxes[i].h = b16.h;
    }
}

Z8_DIAG_SEC_EXT3 void z8_diag_on_dir_err_det(uint32_t req_seq, uint32_t err, uint32_t sub_reason,
                                            uint32_t det_cnt, uint32_t img_w, uint32_t img_h,
                                            uint32_t orient, uint32_t tier,
                                            const void *latched_box, const void *boxes, uint32_t box_cnt) {
    if (!z8_diag_is_enabled()) return;
    const volatile Z8DiagAnchor *anc = diag_anc_ok();
    const volatile void *p0dc = diag_blk_raw(BLK_P0DC);
    uint32_t lm = p0dc ? RD32(p0dc, 0xDCu) : 0u;

    Z8DiagDetSnap snap;
    diag_zero(&snap, sizeof(snap));
    snap.magic      = Z8_DIAG_DET_SNAP_MAGIC;
    snap.sub_reason = (uint8_t)sub_reason;
    snap.orient     = (uint8_t)orient;
    snap.tier       = (uint8_t)tier;
    snap.img_w      = (uint16_t)img_w;
    snap.img_h      = (uint16_t)img_h;
    snap.flags      = 2u | (latched_box ? 1u : 0u);
    if (anc && RD_A32(&anc->shoot_det_req_seq) == req_seq) {
        uint32_t pk = RD_A32(&anc->shoot_det_pack);
        snap.npu_n         = (uint8_t)(pk & 0xFFu);
        snap.cpu_n         = (uint8_t)((pk >> 8u) & 0xFFu);
        snap.filtered_fp_n = (uint8_t)((pk >> 16u) & 0xFFu);
        if (!snap.tier) snap.tier = (uint8_t)((pk >> 24u) & 0xFFu);
        for (uint32_t i = 0u; i < 3u; ++i) {
            snap.boxes[i].x = anc->shoot_raw_boxes[i].x;
            snap.boxes[i].y = anc->shoot_raw_boxes[i].y;
            snap.boxes[i].w = anc->shoot_raw_boxes[i].w;
            snap.boxes[i].h = anc->shoot_raw_boxes[i].h;
        }
    } else {
        snap.cpu_n = (uint8_t)(det_cnt > 255u ? 255u : det_cnt);
    }
    if (latched_box) snap.latched_box = diag_pack_box16((const Z8PbfBox *)latched_box);
    if (boxes && box_cnt > 0u) {
        const Z8PbfBox *bx = (const Z8PbfBox *)boxes;
        for (uint32_t i = 0u; i < 3u && i < box_cnt; ++i) snap.boxes[i] = diag_pack_box16(&bx[i]);
    }
    z8_diag_enr_incident(Z8_DIAG_EV_ENR_FAIL, req_seq, err, sub_reason, &snap, det_cnt, lm, 1);
}

Z8_DIAG_SEC_EXT3 void z8_diag_on_pbf_fail_det(uint32_t req_seq, uint32_t err, uint32_t sub_reason,
                                             const void *pbf_diag48, uint32_t img_w, uint32_t img_h,
                                             const void *boxes, uint32_t box_cnt,
                                             uint32_t extra0, uint32_t extra1, int trigger_flush) {
    if (!z8_diag_is_enabled()) return;
    if (err == PBF_MULTI_FACE || err == PBF_NOFACE || err == PBF_SOURCE) {
        Z8DiagDetSnap snap;
        diag_zero(&snap, sizeof(snap));
        snap.magic      = Z8_DIAG_DET_SNAP_MAGIC;
        snap.sub_reason = (uint8_t)sub_reason;
        snap.cpu_n      = (uint8_t)(box_cnt > 255u ? 255u : box_cnt);
        snap.img_w      = (uint16_t)img_w;
        snap.img_h      = (uint16_t)img_h;
        const Z8PbfBox *bx = (const Z8PbfBox *)boxes;
        for (uint32_t i = 0u; bx && i < 3u && i < box_cnt; ++i) snap.boxes[i] = diag_pack_box16(&bx[i]);
        z8_diag_enr_incident(trigger_flush ? Z8_DIAG_EV_ENR_FAIL : Z8_DIAG_EV_ENR_ORIGIN,
                             req_seq, err, sub_reason, &snap, extra0, extra1, trigger_flush);
        return;
    }
    z8_diag_enr_incident(trigger_flush ? Z8_DIAG_EV_ENR_FAIL : Z8_DIAG_EV_ENR_ORIGIN,
                         req_seq, err, sub_reason, pbf_diag48, extra0, extra1, trigger_flush);
}

#include "z8_diag_d2_photo.inc"
