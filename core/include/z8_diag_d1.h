/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 Diagnostic Firmware 04.71.d1 — Phase 1 Black-Box Diagnostics ABI
 *
 * See docs/usb-debug-and-diagnostics.md for architecture and binary ABI details.
 *
 * Hard Pure-EL1 Firmware Invariants:
 *   - ZERO writable .data / .bss globals in ROM (fixed anchor 'ZDG1' @ 0x0A11723800, 2,048 B).
 *   - ZERO FP, ZERO SIMD, ZERO Q-spills (-mgeneral-regs-only, Cortex-A53 ARMv8.0-A).
 *   - ZERO Split-LL/SC (slot reservation isolated in tiny noinline helpers with 0 calls inside).
 *   - Strict whitelist-only card export (ERR_0..7.BIN <= 16,384 B): NEVER exports
 *     Z8FaceGallery (0x0A1171BC00..CD7F), Z8AiUiState names, ZFV1, FACEGAL2, FVAULT2,
 *     thumbnails, or portrait pixels; DCF paths scrubbed to basename stem only.
 *   - Under SAFE.FLAG (bypass_reason == Z8_NF_BYPASS_SAFE_FLAG): 0 heap alloc, 0 card writes.
 */
#ifndef Z8_DIAG_D1_H
#define Z8_DIAG_D1_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. ROM Section Placement & Fixed DRAM Addresses
 * ============================================================================ */

#if defined(__aarch64__) && defined(__ELF__) && \
    !defined(Z8_DIAG_HOST_TEST) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_AI_HUB_HOST_TEST) && \
    !defined(Z8_ENROLL_HOST_TEST) && !defined(P0_UX_HOST_TEST) && \
    !defined(Z8_CONC_HOST_TEST) && !defined(FILMSIM_HOST_TEST) && \
    !defined(Z8_BHAF_HOST_TEST) && !defined(Z8_FC2Z_HOST_TEST) && \
    !defined(Z8_BODYNP_HOST_TEST) && !defined(Z8_AF_B1_HOST_TEST) && \
    !defined(Z8_SUBJ_POLICY_HOST_TEST) && !defined(Z8_CV_THRESH_HOST_TEST) && \
    !defined(Z8_FACE_VAULT_HOST_TEST) && !defined(LIVE_HOST_TEST) && \
    !defined(TRACK5_HOST_TEST) && !defined(Z8_HIL_HOST_TEST)
#define Z8_DIAG_SEC_HOT    __attribute__((section(".core2_hd.diag")))
#define Z8_DIAG_SEC_IO     __attribute__((section(".reserve_slot_d.diag")))
#define Z8_DIAG_SEC_POLL   __attribute__((section(".reserve_lang_b.diag")))
#define Z8_DIAG_SEC_EXT    __attribute__((section(".reserve_font_a.diag")))
#define Z8_DIAG_SEC_EXT2   __attribute__((section(".reserve_font_b.diag")))
#define Z8_DIAG_SEC_EXT3   __attribute__((section(".reserve_slot_b.diag")))
#define Z8_DIAG_SEC_EXT4   __attribute__((section(".reserve_slot_c.diag")))
#define Z8_DIAG_SEC_AF     __attribute__((section(".reserve_slot_b.diag_af")))
#define Z8_DIAG_SEC_P2_TXT __attribute__((section(".diag_p2_fzh.text")))
#define Z8_DIAG_SEC_P2_A   __attribute__((section(".reserve_slot_b.diag2")))
#define Z8_DIAG_SEC_P2_B   __attribute__((section(".reserve_slot_b.diag2")))
#define Z8_DIAG_SEC_P2_C   __attribute__((section(".diag_p2_fzh.text")))
#define Z8_DIAG_SEC_P2_D   __attribute__((section(".diag_p2_fzh.text")))
#define Z8_DIAG_SEC_P2_E   __attribute__((section(".reserve_slot_d.diag2")))
#define Z8_DIAG_SEC_P2_F   __attribute__((section(".reserve_slot_d.diag2")))
#define Z8_DIAG_SEC_P2_G   __attribute__((section(".reserve_slot_b.diag2")))
#define Z8_DIAG_SEC_P2_H   __attribute__((section(".diag_p2_csp.text")))
#define Z8_DIAG_SEC_P2_I   __attribute__((section(".diag_p2_csp.text")))
#define Z8_DIAG_SEC_P2_J   __attribute__((section(".reserve_lang_b.diag2")))
#define Z8_DIAG_SEC_P2_K   __attribute__((section(".diag_p2_csp.text")))
#define Z8_DIAG_SEC_P2_L   __attribute__((section(".reserve_slot_c.diag2")))
#define Z8_DIAG_SEC_P2_M   __attribute__((section(".face_ux_font.diag2")))
#define Z8_DIAG_SEC_P2_N   __attribute__((section(".reserve_slot_c.diag2")))
#define Z8_DIAG_SEC_P2_O   __attribute__((section(".reserve_slot_d.diag2")))
#define Z8_DIAG_SEC_P2_P   __attribute__((section(".v71r7_lut_core.text.diag2")))
#define Z8_DIAG_SEC_P2_Q   __attribute__((section(".reserve_slot_c.diag2")))
#define Z8_DIAG_SEC_P2_R   __attribute__((section(".reserve_slot_a.diag2")))
#define Z8_DIAG_SEC_P2_S   __attribute__((section(".reserve_lang_b.diag2")))
#define Z8_DIAG_SEC_P2_T   __attribute__((section(".diag_p2_csp.text")))
#define Z8_DIAG_RODATA     __attribute__((section(".core2_hd.rodata.diag")))
#define Z8_DIAG_RODATA_P2  __attribute__((section(".filmsim.diag2_ro")))
#define Z8_DIAG_NOINLINE   __attribute__((noinline))
#else
#define Z8_DIAG_SEC_HOT
#define Z8_DIAG_SEC_IO
#define Z8_DIAG_SEC_POLL
#define Z8_DIAG_SEC_EXT
#define Z8_DIAG_SEC_EXT2
#define Z8_DIAG_SEC_EXT3
#define Z8_DIAG_SEC_EXT4
#define Z8_DIAG_SEC_AF
#define Z8_DIAG_SEC_P2_TXT
#define Z8_DIAG_SEC_P2_A
#define Z8_DIAG_SEC_P2_B
#define Z8_DIAG_SEC_P2_C
#define Z8_DIAG_SEC_P2_D
#define Z8_DIAG_SEC_P2_E
#define Z8_DIAG_SEC_P2_F
#define Z8_DIAG_SEC_P2_G
#define Z8_DIAG_SEC_P2_H
#define Z8_DIAG_SEC_P2_I
#define Z8_DIAG_SEC_P2_J
#define Z8_DIAG_SEC_P2_K
#define Z8_DIAG_SEC_P2_L
#define Z8_DIAG_SEC_P2_M
#define Z8_DIAG_SEC_P2_N
#define Z8_DIAG_SEC_P2_O
#define Z8_DIAG_SEC_P2_P
#define Z8_DIAG_SEC_P2_Q
#define Z8_DIAG_SEC_P2_R
#define Z8_DIAG_SEC_P2_S
#define Z8_DIAG_SEC_P2_T
#define Z8_DIAG_RODATA
#define Z8_DIAG_RODATA_P2
#define Z8_DIAG_NOINLINE
#endif

#if !defined(Z8_DIAG_HOST_TEST) && !defined(Z8_DIAG_LINKED) && ( \
    defined(V71R7_HOST_TEST) || defined(Z8_FACEPRIO_HOST_TEST) || \
    defined(Z8_AI_HUB_HOST_TEST) || defined(Z8_ENROLL_HOST_TEST) || \
    defined(P0_UX_HOST_TEST) || defined(Z8_CONC_HOST_TEST) || \
    defined(FILMSIM_HOST_TEST) || defined(Z8_BHAF_HOST_TEST) || \
    defined(Z8_FC2Z_HOST_TEST) || defined(Z8_BODYNP_HOST_TEST) || \
    defined(Z8_AF_B1_HOST_TEST) || defined(Z8_SUBJ_POLICY_HOST_TEST) || \
    defined(Z8_CV_THRESH_HOST_TEST) || defined(Z8_FACE_VAULT_HOST_TEST) || \
    defined(LIVE_HOST_TEST) || defined(TRACK5_HOST_TEST) || \
    defined(Z8_HIL_HOST_TEST))
#define Z8_DIAG_STUB_NOOP 1
#endif

/* Fixed DRAM anchor: 2,048 B @ 0x0A11723800..0x0A11723FFF (disjoint from OSB1..377F & HIL1 @ 4400) */
#define Z8_DIAG_ANCHOR_VA             UINT64_C(0x0A11723800)
#define Z8_DIAG_ANCHOR_BYTES          2048u
#define Z8_DIAG_ANCHOR_MAGIC          UINT32_C(0x3147445A) /* 'ZDG1' */
#define Z8_DIAG_ABI_VER               1u
#define Z8_DIAG_FW_VER_STR            "04.71.e0"

/* ROM build_id word (stamped by packager at 0x401FE060) */
#define Z8_DIAG_BUILD_ID_VA           UINT64_C(0x401FE060)

/* Deferred CPU2 flush trigger in Z8NfControlState.save_dirty_mask (bit 20; bits 0..19 occupied) */
#ifndef Z8_NF_ACT_DIAG_FLUSH
#define Z8_NF_ACT_DIAG_FLUSH          (1u << 20)
#endif
_Static_assert((Z8_NF_ACT_DIAG_FLUSH & UINT32_C(0x000FFFFF)) == 0u,
               "Z8_NF_ACT_DIAG_FLUSH must be disjoint from bits 0..19");

/* Ring & I/O buffer dimensions (48 KiB heap total) */
#define Z8_DIAG_EARLY_RING_CAP        16u
#define Z8_DIAG_EVA_CAP               256u                 /* 256 x 64 B  = 16 KiB */
#define Z8_DIAG_EVB_CAP               128u                 /* 128 x 128 B = 16 KiB */
#define Z8_DIAG_IO_BUF_BYTES          16384u               /* 16 KiB, 64B-aligned  */
#define Z8_DIAG_HEAP_TOTAL_BYTES      (Z8_DIAG_EVA_CAP * 64u + Z8_DIAG_EVB_CAP * 128u + Z8_DIAG_IO_BUF_BYTES)
#define Z8_DIAG_ERR_PKG_MAX_BYTES     16384u               /* ERR_0..7.BIN <= 16 KiB */
#define Z8_DIAG_ERR_SLOTS             8u                   /* ERR_0.BIN .. ERR_7.BIN */
#define Z8_DIAG_ERR_DUMP_EVA_MAX      64u                  /* Latest 64 EVA records  */
#define Z8_DIAG_ERR_DUMP_EVB_MAX      32u                  /* Latest 32 EVB records  */
#define Z8_DIAG_EVB_DETAIL_MAX        96u                  /* <= 96 B detail payload */
#define Z8_DIAG_DEDUP_SLOTS           8u                   /* 5-second dedup table   */
#define Z8_DIAG_DEDUP_WINDOW_MS       UINT64_C(5000)       /* 5 s error dedup window */
#define Z8_DIAG_NOT_SAVED_TIMEOUT_US  UINT64_C(5000000)    /* 5 s UI NOT_SAVED mark  */
#define Z8_DIAG_WARN_IDLE_FLUSH_US    UINT64_C(10000000)   /* 10 s idle warn dump    */
#define Z8_DIAG_STALL_TIMEOUT_US      UINT64_C(5000000)    /* 5 s non-idle STALL     */
#define Z8_DIAG_STALL_HDA1_TIMEOUT_US UINT64_C(6000000)    /* 6 s HDA1 STALL         */
#define Z8_DIAG_STALL_PB_TIMEOUT_US   UINT64_C(6000000)    /* 6 s PB decode STALL    */
#define Z8_DIAG_STALL_C2_TIMEOUT_US   UINT64_C(2000000)    /* 2 s Core 2 STALL       */
#define Z8_DIAG_STALL_CPU2_TIMEOUT_US UINT64_C(8000000)    /* 8 s CPU2 hung watchdog */
#define Z8_DIAG_POLL_INTERVAL_US      UINT64_C(1000000)    /* 1 Hz counter poll      */

/* Slot sequence busy/mask bits (same convention as photo_flight.c) */
#define Z8_DIAG_SEQ_BUSY32            UINT32_C(0x80000000)
#define Z8_DIAG_SEQ_MASK32            UINT32_C(0x7FFFFFFF)

/* Explicit forbidden privacy VA ranges (compile-time & runtime guard, §4.6) */
#define Z8_DIAG_FORBID_UI_LO          UINT64_C(0x0A1171BA00) /* Z8AiUiState (person names) */
#define Z8_DIAG_FORBID_UI_HI          UINT64_C(0x0A1171BC00)
#define Z8_DIAG_FORBID_GAL_LO         UINT64_C(0x0A1171BC00) /* Z8FaceGallery (embeddings) */
#define Z8_DIAG_FORBID_GAL_HI         UINT64_C(0x0A1171CD80)
#define Z8_DIAG_FORBID_VAULT_LO       UINT64_C(0x0A11724800) /* ZFV1 + Z8EnrollSharedBlock */
#define Z8_DIAG_FORBID_VAULT_HI       UINT64_C(0x0A11724C00)

/* ============================================================================
 * 2. Enumerations (Events, Sessions, Triggers, Save Status, TLVs)
 * ============================================================================ */

/* Event IDs (stored in Z8DiagEvA.id / Z8DiagEvB.id) */
enum z8_diag_event_id {
    /* 0x0001..0x00FF: System, Boot, Session, Power, Card */
    Z8_DIAG_EV_BOOT_EARLY        = 0x0001u,
    Z8_DIAG_EV_BOOT_SESSION      = 0x0002u, /* a=boot_kind, b=boot_seq, c=prev_sess_state */
    Z8_DIAG_EV_SYS_EVENT         = 0x0003u, /* live_ui_system_dispatch (7/8/15/16/19/24)  */
    Z8_DIAG_EV_WARM_RESUME       = 0x0004u, /* a=warm_resume_count                        */
    Z8_DIAG_EV_SHUTDOWN_CLEAN    = 0x0005u, /* a=boot_seq, b=uptime_ms                    */
    Z8_DIAG_EV_CARD_CHANGE       = 0x0006u, /* a=old_drv, b=new_drv, c=csl1_reason        */
    Z8_DIAG_EV_HEAP_FAIL         = 0x0007u, /* heap_alloc_failed                          */
    Z8_DIAG_EV_TMP_RECOVERED     = 0x0008u, /* a=slot_idx, b=1(renamed)/0(deleted)        */

    /* 0x0100..0x01FF: Face Registration, AI Loader, Core 2 (§5.3, §5.4) */
    Z8_DIAG_EV_ENR_START         = 0x0101u,
    Z8_DIAG_EV_ENR_WAIT          = 0x0102u,
    Z8_DIAG_EV_ENR_DETECT        = 0x0103u,
    Z8_DIAG_EV_ENR_ORIGIN        = 0x0104u, /* EVB (trigger_flush=0): error at origin     */
    Z8_DIAG_EV_ENR_FAIL          = 0x0105u, /* EVB (trigger_flush=1): user-visible error  */
    Z8_DIAG_EV_ENR_SAVE          = 0x0106u,
    Z8_DIAG_EV_LDR_ROLLBACK      = 0x0107u,
    Z8_DIAG_EV_LDR_COMMIT        = 0x0108u,
    Z8_DIAG_EV_LDR_ERR           = 0x0109u,
    Z8_DIAG_EV_C2_STATE          = 0x010Au, /* a=old_c2, b=new_c2, c=flags                */
    Z8_DIAG_EV_HEAL_NEED_LV      = 0x0110u, /* §5.4: c2_state != 2                        */
    Z8_DIAG_EV_HEAL_REQUEUE      = 0x0111u, /* §5.4: subcode 5..10, latch==0 -> requeue   */
    Z8_DIAG_EV_HEAL_CLEAR_LATCH  = 0x0112u, /* §5.4: H7 clear safe_rollback_latched + req */
    Z8_DIAG_EV_HEAL_SKIP_UNSAFE  = 0x0113u, /* §5.4: H6 or reason 6 -> record only        */
    Z8_DIAG_EV_HEAL_DISABLED     = 0x0114u, /* §5.4: NO_HEAL.REQ present                  */
    Z8_DIAG_EV_HEAL_RETRY_RES    = 0x0115u, /* §5.4: retry result after heal              */
    Z8_DIAG_EV_HEAL_STBY_PAUSE   = 0x0116u, /* Phase 1.1: standby quiesce paused active   */
    Z8_DIAG_EV_HEAL_CARD_FALLBACK= 0x0117u, /* Phase 1.1: Auto dual-card fallback A -> B  */
    Z8_DIAG_EV_HEAL_HAAR_FP      = 0x0118u, /* Phase 1.1: NPU700 filtered Haar false pos  */

    /* 0x0200..0x02FF: 1 Hz Module Error-Delta Poll & Stall/Crash Detection (§4.5, §6) */
    Z8_DIAG_EV_MOD_CFG_ERR       = 0x0201u, /* cfg_saves_err changed                      */
    Z8_DIAG_EV_MOD_C2L3_CHG      = 0x0202u, /* C2L3 restore state/err changed             */
    Z8_DIAG_EV_MOD_RG45_CHG      = 0x0203u, /* RG45 quarantine/trips changed              */
    Z8_DIAG_EV_MOD_HDA1_ERR      = 0x0204u, /* HDA1 error/drop/quarantine changed         */
    Z8_DIAG_EV_MOD_FXCRASH_CHG   = 0x0205u, /* FXCRASH watchdog status changed            */
    Z8_DIAG_EV_MOD_LLG2_ERR      = 0x0206u, /* LivePhoto log_err/tx_err/task_err changed  */
    Z8_DIAG_EV_MOD_C64_CHG       = 0x0207u, /* c64_status or c64_commits changed          */
    Z8_DIAG_EV_MOD_SQ_CHG        = 0x0208u, /* Z8SqRuntimeState drop/orient-block changed */
    Z8_DIAG_EV_STALL_FACE        = 0x0210u, /* §4.5: CPU1 face worker >= 5 s zero prog    */
    Z8_DIAG_EV_STALL_LOADER      = 0x0211u, /* §4.5: AI loader >= 5 s zero prog           */
    Z8_DIAG_EV_STALL_LIVEPHOTO   = 0x0212u, /* §4.5: LivePhoto >= 5 s zero prog           */
    Z8_DIAG_EV_STALL_HDA1        = 0x0213u, /* Phase 1.1: HDA1 queue >= 6 s zero prog     */
    Z8_DIAG_EV_STALL_PB_DECODE   = 0x0214u, /* Phase 1.1: PB decode/IO >= 6 s stuck       */
    Z8_DIAG_EV_STALL_CORE2       = 0x0215u, /* Phase 1.1: Core 2 lease >= 2 s / FXCRASH   */
    Z8_DIAG_EV_STALL_CPU2        = 0x0216u, /* Phase 1.1: PB watchdog saw CPU2 hung >= 8s */
    Z8_DIAG_EV_PREV_CRASH_BOOT   = 0x0217u, /* Phase 1.1: Boot post-mortem after OPEN     */
    Z8_DIAG_EV_PV_SCAN_OVERLAP   = 0x0220u, /* PVTR: stock_scan_wrap/mid_vsync/gap_40ms   */
    Z8_DIAG_EV_PV_L0_TEAR_DROP   = 0x0221u, /* PVTR: l0_copy_tear/lag0_tear/lock_fails    */
    Z8_DIAG_EV_PV_LIVE_TORN      = 0x0222u, /* PVTR: lp_pool_wrap_drops + lp_fr_torn_drops*/
    Z8_DIAG_EV_AF_DUAL_ERR       = 0x0223u, /* AFDM: Core2 dual-model err/mismatch/fb chg */

    /* 0x0300..0x03FF: Generic warnings & export */
    Z8_DIAG_EV_WARN              = 0x0301u,
    Z8_DIAG_EV_MANUAL_EXPORT     = 0x0302u,
    Z8_DIAG_EV_IO_ERR            = 0x0303u
};

/* Z8DiagEvA.flags bitmask */
#define Z8_DIAG_EVF_EARLY_BOOT       (1u << 0)
#define Z8_DIAG_EVF_WARN             (1u << 1)

/* §4.3 Session state & boot classification */
#define Z8_DIAG_SESS_MAGIC           UINT32_C(0x5345535A) /* 'ZSES' */
#define Z8_DIAG_SESS_VER             1u

enum z8_diag_sess_state {
    Z8_DIAG_SESS_NONE  = 0u,
    Z8_DIAG_SESS_OPEN  = 1u,
    Z8_DIAG_SESS_CLEAN = 2u
};

enum z8_diag_boot_kind {
    Z8_DIAG_BOOT_UNKNOWN       = 0u,
    Z8_DIAG_BOOT_WARM_RESUME   = 1u, /* ZDG1 intact: standby wake, DRAM preserved  */
    Z8_DIAG_BOOT_COLD_CLEAN    = 2u, /* ZDG1 empty + prev CLEAN: normal power off  */
    Z8_DIAG_BOOT_COLD_ABNORMAL = 3u, /* ZDG1 empty + prev OPEN: crash/pull/swap    */
    Z8_DIAG_BOOT_COLD_FIRST    = 4u  /* ZDG1 empty + no valid SESS: first/new card */
};

/* §4.7 UI save status */
enum z8_diag_save_status {
    Z8_DIAG_SAVE_NONE    = 0u,
    Z8_DIAG_SAVE_PENDING = 1u,
    Z8_DIAG_SAVE_SAVED   = 2u,
    Z8_DIAG_SAVE_IO_ERR  = 3u
};

/* Flush request bits inside Z8DiagAnchor.flush_req_mask */
#define Z8_DIAG_FREQ_ERR             (1u << 0)
#define Z8_DIAG_FREQ_MANUAL          (1u << 1)
#define Z8_DIAG_FREQ_WARN            (1u << 2)
#define Z8_DIAG_FREQ_SHUTDOWN        (1u << 3)
#define Z8_DIAG_FREQ_STALL           (1u << 4)
#define Z8_DIAG_FREQ_PHOTO_SYNC      (1u << 5)

/* ERR_0..7.BIN package header constants */
#define Z8_DIAG_ERR_MAGIC            UINT32_C(0x5252455A) /* 'ZERR' */
#define Z8_DIAG_ERR_VER              1u

enum z8_diag_trigger_kind {
    Z8_DIAG_TRIG_ERR        = 1u,
    Z8_DIAG_TRIG_WARN       = 2u,
    Z8_DIAG_TRIG_MANUAL     = 3u,
    Z8_DIAG_TRIG_SHUTDOWN   = 4u,
    Z8_DIAG_TRIG_PREV_CRASH = 5u,
    Z8_DIAG_TRIG_STALL      = 6u
};

/* PBJ_LOAD & PBF_SAVE supplemental subcodes (§5.3 + Phase 1.1) */
#define Z8_DIAG_PBF_SUB_PAIR_FAIL           17u
#define Z8_DIAG_PBF_SUB_MOD_NOT_RDY         18u
#define Z8_DIAG_PBF_SUB_VAULT_FAIL          19u
#define Z8_DIAG_PBF_SUB_USER_CANCEL         20u
#define Z8_DIAG_PBF_SUB_SAVE_VAULT_UNLOADED 21u
#define Z8_DIAG_PBF_SUB_SAVE_GAL_CRC        22u
#define Z8_DIAG_PBF_SUB_SAVE_VAULT_CRC      23u
#define Z8_DIAG_PBF_SUB_SAVE_VALID_MISMATCH 24u
#define Z8_DIAG_PBF_SUB_SAVE_ASSET_GAL_BAD  25u
#define Z8_DIAG_PBF_SUB_SAVE_COMMIT_IO_FAIL 26u

/* PBF_MULTI_FACE / PBF_NOFACE / PBF_SOURCE sub-reasons (stored in subcode & Z8DiagDetSnap) */
#define Z8_DIAG_DET_SNAP_MAGIC              UINT32_C(0x5842464D) /* 'MFBX' */
#define Z8_DIAG_DET_SUB_NPU700_MULTI        1u
#define Z8_DIAG_DET_SUB_CPU_HAAR_NO_LATCH   2u
#define Z8_DIAG_DET_SUB_INTRUSION_OUTER     3u
#define Z8_DIAG_DET_SUB_STRICT_PRECHECK     4u
#define Z8_DIAG_DET_SUB_ALBUM_MULTI         5u
#define Z8_DIAG_DET_SUB_DECODE_FAIL         6u
#define Z8_DIAG_DET_SUB_ZERO_FACES          7u

/* Whitelist TLV block tags (§4.6 + Phase 1.1) */
#define Z8_DIAG_TLV_CSL1             UINT32_C(0x314C5343) /* 'CSL1' (80 B)   */
#define Z8_DIAG_TLV_STBY             UINT32_C(0x59425453) /* 'STBY' (28 B)   */
#define Z8_DIAG_TLV_ZNF1             UINT32_C(0x31464E5A) /* 'ZNF1' (112 B)  */
#define Z8_DIAG_TLV_AIH1             UINT32_C(0x31484941) /* 'AIH1' (1024 B) */
#define Z8_DIAG_TLV_AIE1             UINT32_C(0x31454941) /* 'AIE1' (256 B)  */
#define Z8_DIAG_TLV_RG45             UINT32_C(0x35344752) /* 'RG45' (256 B)  */
#define Z8_DIAG_TLV_LDRM             UINT32_C(0x4D52444C) /* 'LDRM' (64 B)   */
#define Z8_DIAG_TLV_C2V1             UINT32_C(0x31563243) /* 'C2V1' (64 B)   */
#define Z8_DIAG_TLV_C2L3             UINT32_C(0x334C3243) /* 'C2L3' (256 B)  */
#define Z8_DIAG_TLV_P0UX             UINT32_C(0x58553050) /* 'P0UX' (256 B)  */
#define Z8_DIAG_TLV_P0DC             UINT32_C(0x43443050) /* 'P0DC' (256 B, path scrubbed) */
#define Z8_DIAG_TLV_AFB1             UINT32_C(0x31424641) /* 'AFB1' (256 B)  */
#define Z8_DIAG_TLV_BHAF             UINT32_C(0x46414842) /* 'BHAF' (512 B)  */
#define Z8_DIAG_TLV_HDA1             UINT32_C(0x31414448) /* 'HDA1' (256 B)  */
#define Z8_DIAG_TLV_FPT1             UINT32_C(0x31545046) /* 'FPT1' (256 B)  */
#define Z8_DIAG_TLV_ZSQ1             UINT32_C(0x3151535A) /* 'ZSQ1' (216 B)  */
#define Z8_DIAG_TLV_CARD             UINT32_C(0x44524143) /* 'CARD' (48 B: phys A/B audit) */
#define Z8_DIAG_TLV_ECFG             UINT32_C(0x47464345) /* 'ECFG' (128 B: sanitized cfg) */
#define Z8_DIAG_TLV_NBOD             UINT32_C(0x444F424E) /* 'NBOD' (48 B: Nikon body cfg) */
#define Z8_DIAG_TLV_BRDC             UINT32_C(0x43445242) /* 'BRDC' (96 B: 6-lane crumbs)  */
#define Z8_DIAG_TLV_PCRS             UINT32_C(0x53524350) /* 'PCRS' (128 B: prev crash)    */
#define Z8_DIAG_TLV_PHRP             UINT32_C(0x50524850) /* 'PHRP' (64 B Phase 2 / E1 TLV)*/
#define Z8_DIAG_TLV_PVTR             UINT32_C(0x52545650) /* 'PVTR' (128 B: preview tear)  */
#define Z8_DIAG_TLV_AFDM             UINT32_C(0x4D444641) /* 'AFDM' (192 B: dual-NPU AF)   */
#define Z8_DIAG_TLV_AFST             UINT32_C(0x54534641) /* 'AFST' (192 B: AF strategy)   */

/* ============================================================================
 * 2b. Phase 2 Photo-Linked AF Trajectory & Recipe Replay Frozen ABI
 *     (Phase 2 Photo AF Trajectory & Recipe Replay)
 * ============================================================================ */

#define Z8_DIAG_AFX_CAP               128u
#define Z8_DIAG_TRK_CAP               1024u  /* 1024 x 96 B = 98,304 B (96 KiB, ~34 s @ 30 Hz) */
#define Z8_DIAG_MRK_CAP               512u   /* 512  x 64 B = 32,768 B (32 KiB) */
#define Z8_DIAG_PHOTO_HEAP_BYTES      (2u * Z8_DIAG_AFX_CAP * 16u + Z8_DIAG_TRK_CAP * 96u + Z8_DIAG_MRK_CAP * 64u) /* 135,168 B = 132 KiB */
#define Z8_DIAG_SHOTS_FILE_SLOTS      4u
#define Z8_DIAG_SHOTS_FILE_MAX_BYTES  UINT32_C(1048576) /* 1 MiB per SHOTS_00..03.BIN */
#define Z8_DIAG_SHOTS_FILE_MAGIC      UINT32_C(0x4648535A) /* 'ZSHF' */
#define Z8_DIAG_SHOTS_CHUNK_MAGIC     UINT32_C(0x4348535A) /* 'ZSHC' */
#define Z8_DIAG_SHOTS_VER             1u

/* Enriched Z8DiagAfxB1.b1_ext_flags bits (flow into Z8DiagTrkFrame.b1_ext_flags16[15:8]) */
#define Z8_DIAG_B1EXT_VIP_LOCKED     (1u << 0)
#define Z8_DIAG_B1EXT_L5_EYE         (1u << 1)
#define Z8_DIAG_B1EXT_BIRD_ASYM      (1u << 2)
#define Z8_DIAG_B1EXT_C2_ACTIVE      (1u << 3)
#define Z8_DIAG_B1EXT_C2_ZOOM        (1u << 4) /* Core 2 crop zoom > 1.0x active           */
#define Z8_DIAG_B1EXT_RESCUE_OR_HOLD (1u << 5) /* Core 2 IPU rescue or PLN1 cockpit hold   */
#define Z8_DIAG_B1EXT_POL_GUARD      (1u << 6) /* ZSP1 anatomical lock or depth spike guard*/
#define Z8_DIAG_B1EXT_CVT_ACTIVE     (1u << 7) /* CVT1 override or Birds AF-ON low thresh  */

/* Z8DiagAfxB1 (exact 16 B, indexed by frame_id & 127u; single writer = Hook B1;
 * protocol: store frame_id=0 RELAXED -> dmb ishst -> write payload -> store frame_id=fid RELEASE) */
typedef struct z8_diag_afx_b1 {
    uint32_t frame_id;        /* +0x00: published last (0 = empty/writing) */
    int16_t  vip_score_q15;   /* +0x04: matched VIP cosine score Q15 (0 if none) */
    int8_t   vip_id;          /* +0x06: 0..7 matched VIP slot, -1 if none */
    uint8_t  fp_state;        /* +0x07: P0 Re-ID state / bluebox bit */
    uint8_t  bird_fsm_state;  /* +0x08: BHAF 7-state FSM (0..7) */
    uint8_t  c2_kind;         /* +0x09: 0=none, 1=bird_c2, 2=face_c2, 3=m1_auto, 4=ani_c2 */
    uint16_t c2_zoom_q8;      /* +0x0A: Core 2 zoom Q8 (256 = 1.00x) */
    uint16_t c2_conf;         /* +0x0C: Core 2 primary/eye confidence 0..1000 */
    uint8_t  subj_family;     /* +0x0E: (st & 0xF) | ((aux & 0xF) << 4) */
    uint8_t  b1_ext_flags;    /* +0x0F: bit0=vip_locked, bit1=l5_eye, bit2=bird_asym, bit3=c2_active */
} Z8DiagAfxB1;
_Static_assert(sizeof(Z8DiagAfxB1) == 16u, "Z8DiagAfxB1 must be 16 B");

/* Z8DiagAfxL4 (exact 16 B, indexed by l4_fid & 127u; single writer = z8_l4_post_copy_sync @ 0x40DFF990;
 * MUST record actual post-L4 active primary window even when B1 did NOT mutate L4!) */
typedef struct z8_diag_afx_l4 {
    uint32_t frame_id;        /* +0x00: l4_fid published last (0 = empty/writing) */
    int16_t  l4_scx;          /* +0x04: actual L4 window center X in sensor px (0..8256) */
    int16_t  l4_scy;          /* +0x06: actual L4 window center Y in sensor px (0..5504) */
    int16_t  l4_sw;           /* +0x08: actual L4 window width in sensor px */
    int16_t  l4_sh;           /* +0x0A: actual L4 window height in sensor px */
    uint8_t  l4_sel;          /* +0x0C: active L4 part selector (rec+0x14, 0..6; 0 if inactive) */
    uint8_t  l4_flags;        /* +0x0D: bit0=pri_valid, bit1=b1_mutated, bit2=b1_vetoed, bit3=in_focus, bit4=is_dx */
    uint16_t l4_score;        /* +0x0E: active L4 part score (*(u16*)(tp+0x0C)) */
} Z8DiagAfxL4;
_Static_assert(sizeof(Z8DiagAfxL4) == 16u, "Z8DiagAfxL4 must be 16 B");

/* trk_flags bits */
#define Z8_DIAG_TRKF_IN_FOCUS         (1u << 0)
#define Z8_DIAG_TRKF_MANUAL_ACT       (1u << 1)
#define Z8_DIAG_TRKF_COAST_ACT        (1u << 2)
#define Z8_DIAG_TRKF_PAN_ACT          (1u << 3)
#define Z8_DIAG_TRKF_B1_MUTATED       (1u << 4)
#define Z8_DIAG_TRKF_DEPTH_SHRUNK     (1u << 5)
#define Z8_DIAG_TRKF_VIP_BYPASS       (1u << 6)
#define Z8_DIAG_TRKF_TRACE_GAP        (1u << 7)

/* src_valid_mask bits (clear bit & zero fields on miss -- NEVER carry forward stale values!) */
#define Z8_DIAG_SRCV_L2T1             (1u << 0)
#define Z8_DIAG_SRCV_AFT1             (1u << 1)
#define Z8_DIAG_SRCV_AFX_B1           (1u << 2)
#define Z8_DIAG_SRCV_AFX_L4           (1u << 3)
#define Z8_DIAG_SRCV_PDAF_DEPTH       (1u << 4)

/* Z8DiagTrkFrame (exact 96 B, byte offsets 0..95) */
typedef struct z8_diag_trk_frame {
    /* 0..11 (12 B): frame_id, uptime_ms, flags, gyro, modes */
    uint32_t frame_id;        /* +0x00 */
    uint32_t uptime_ms;       /* +0x04: monotonic boot-relative ms (64-bit wrap-safe > 90 min!) */
    uint8_t  trk_flags;       /* +0x08: Z8_DIAG_TRKF_* */
    uint8_t  gyro_state;      /* +0x09: 0=OFF, 1=PAN, 2=SLOW, 3=STATIC */
    uint8_t  subj_mode;       /* +0x0A: SettingDB subject detect mode */
    uint8_t  af_area_low8;    /* +0x0B: SettingDB AF-area & 0xFF (0x11 = Auto 0x8011) */

    /* 12..19 (8 B): stock & final primary group_id, part, confidence */
    int16_t  stock_gid;       /* +0x0C */
    int16_t  final_gid;       /* +0x0E */
    int8_t   stock_part;      /* +0x10 */
    int8_t   final_part;      /* +0x11 */
    int16_t  pri_conf;        /* +0x12 */

    /* 20..43 (24 B): det, trk, pred boxes in CV space (cv_w x cv_h) */
    int16_t  det_cx,  det_cy,  det_w,  det_h;   /* +0x14..+0x1B */
    int16_t  trk_cx,  trk_cy,  trk_w,  trk_h;   /* +0x1C..+0x23 */
    int16_t  pred_cx, pred_cy, pred_w, pred_h;  /* +0x24..+0x2B */

    /* 44..59 (16 B): B1 pre & post boxes in CV space */
    int16_t  pre_cx,  pre_cy,  pre_w,  pre_h;   /* +0x2C..+0x33 */
    int16_t  post_cx, post_cy, post_w, post_h;  /* +0x34..+0x3B */

    /* 60..71 (12 B): PDAF near/far peaks, counts, ages, DET-TRK bias */
    int8_t   near_bin;        /* +0x3C: 0..29, -1=none */
    int8_t   far_bin;         /* +0x3D: 0..29, -1=none */
    uint8_t  bin_gap;         /* +0x3E */
    uint8_t  pos_src_mode;    /* +0x3F: 0=TRK, 1=DET, 2=PRED */
    uint8_t  depth_near_sat;  /* +0x40 */
    uint8_t  depth_far_sat;   /* +0x41 */
    uint8_t  det_age;         /* +0x42 */
    uint8_t  trk_age;         /* +0x43 */
    int16_t  bias_x_q8;       /* +0x44 */
    int16_t  bias_y_q8;       /* +0x46 */

    /* 72..79 (8 B): Actual window delivered to L4 (sensor space 8256x5504) */
    int16_t  l4_scx, l4_scy, l4_sw, l4_sh;      /* +0x48..+0x4F */

    /* 80..87 (8 B): VIP ID/score, Bird FSM & C2 kind, Core 2 zoom & conf */
    int8_t   vip_id;          /* +0x50: -1 or 0..7 */
    uint8_t  bird_c2_pack;    /* +0x51: (bird_fsm_state & 0xF) | ((c2_kind & 0xF) << 4) */
    int16_t  vip_score_q15;   /* +0x52 */
    uint16_t c2_zoom_q8;      /* +0x54 */
    uint16_t c2_conf;         /* +0x56 */

    /* 88..95 (8 B): Source validity mask, L4 selector/flags, CV dims, B1 flags */
    uint8_t  src_valid_mask;  /* +0x58: Z8_DIAG_SRCV_* */
    uint8_t  l4_sel_flags;    /* +0x59: (l4_sel & 0xF) | ((l4_flags & 0xF) << 4) */
    uint16_t cv_w;            /* +0x5A */
    uint16_t cv_h;            /* +0x5C */
    uint16_t b1_ext_flags16;  /* +0x5E: aft1_b1_flags | (afx_b1_ext_flags << 8) */
} Z8DiagTrkFrame;
_Static_assert(sizeof(Z8DiagTrkFrame) == 96u, "Z8DiagTrkFrame must be exact 96 B");
_Static_assert(offsetof(Z8DiagTrkFrame, stock_gid) == 12u, "12..19");
_Static_assert(offsetof(Z8DiagTrkFrame, det_cx) == 20u, "20..43");
_Static_assert(offsetof(Z8DiagTrkFrame, pre_cx) == 44u, "44..59");
_Static_assert(offsetof(Z8DiagTrkFrame, near_bin) == 60u, "60..71");
_Static_assert(offsetof(Z8DiagTrkFrame, l4_scx) == 72u, "72..79");
_Static_assert(offsetof(Z8DiagTrkFrame, vip_id) == 80u, "80..87");
_Static_assert(offsetof(Z8DiagTrkFrame, src_valid_mask) == 88u, "88..95");

/* Shot file_mask & integrity_flags bits */
#define Z8_DIAG_SHF_JPG               (1u << 0)
#define Z8_DIAG_SHF_NEF               (1u << 1)
#define Z8_DIAG_SHF_HIF               (1u << 2)
#define Z8_DIAG_SHF_CARD_A            (1u << 3)
#define Z8_DIAG_SHF_CARD_B            (1u << 4)
#define Z8_DIAG_SHF_MP02              (1u << 5)

#define Z8_DIAG_SHI_TRACE_GAP         (1u << 0)
#define Z8_DIAG_SHI_TRACE_LOST        (1u << 1)
#define Z8_DIAG_SHI_MARK_LOST         (1u << 2)
#define Z8_DIAG_SHI_PRESS_FALLBACK    (1u << 3)
#define Z8_DIAG_SHI_UNPAIRED_OPEN     (1u << 4)

/* Z8DiagShotMark (exact 64 B, MRK[512] = 32 KiB) */
typedef struct z8_diag_shot_mark {
    uint32_t shot_seq;        /* +0x00: 1..N (0 = empty) */
    uint32_t shot_ts_ms;      /* +0x04: monotonic uptime ms at capture/resize */
    uint32_t frame_id;        /* +0x08: latest AF frame_id at capture */
    uint32_t file_id;         /* +0x0C: primary Nikon file_id */
    uint32_t file_id_alt;     /* +0x10: secondary file_id if RAW+JPG uses paired ID */
    char     dcf_stem[12];    /* +0x14..+0x1F: basename stem only e.g. "DSC_9815\0" */
    uint8_t  file_mask;       /* +0x20: Z8_DIAG_SHF_* */
    uint8_t  quality_cont;    /* +0x21: (quality & 0xF) | ((container & 0xF) << 4) */
    uint8_t  af_area_low8;    /* +0x22 */
    uint8_t  focus_subj;      /* +0x23: (focus_mode & 0xF) | ((subj_mode & 0xF) << 4) */
    uint8_t  shutter_flags;   /* +0x24: bit0=in_focus, bit1=sw1, bit2=sw2, bit3=silent */
    uint8_t  c64_slot;        /* +0x25 */
    uint8_t  hdf_pack;        /* +0x26: (hdf_style << 4) | (hdf_level & 0xF) */
    uint8_t  grain_pack;      /* +0x27: (grain_size << 6) | (grain_intensity & 0x3F) */
    uint8_t  recipe_flags;    /* +0x28: bit0=fs_on, bit1=lut_still, bit2=raw_apply, bit3=lp_on, bit4=mp02, bit5=xm6 */
    uint8_t  film_style;      /* +0x29 */
    uint8_t  integrity_flags; /* +0x2A: Z8_DIAG_SHI_* */
    uint8_t  mrk_state;       /* +0x2B: 0=EMPTY, 1=AWAIT_FILE, 2=READY, 3=FLUSHED */
    uint16_t open_dt_ms;      /* +0x2C: sat(open_ts_ms - shot_ts_ms) */
    uint16_t shots_bin_slot;  /* +0x2E: 0..3 */
    uint32_t shots_bin_off;   /* +0x30: byte offset of Z8DiagShotChunkHdr */
    uint32_t trk_first_fid;   /* +0x34 */
    uint32_t trk_last_fid;    /* +0x38 */
    uint16_t trk_frame_cnt;   /* +0x3C */
    uint16_t reserved16;      /* +0x3E */
} Z8DiagShotMark;
_Static_assert(sizeof(Z8DiagShotMark) == 64u, "Z8DiagShotMark must be exact 64 B");

/* SHOTS_00..03.BIN 32-byte file header */
typedef struct z8_diag_shots_file_hdr {
    uint32_t magic;           /* +0x00: Z8_DIAG_SHOTS_FILE_MAGIC ('ZSHF') */
    uint16_t version;         /* +0x04: Z8_DIAG_SHOTS_VER (1) */
    uint16_t file_slot;       /* +0x06: 0..3 */
    uint32_t file_gen;        /* +0x08: monotonic rotation generation (1, 2, ...) */
    uint32_t boot_seq;        /* +0x0C */
    uint32_t build_id;        /* +0x10 */
    uint32_t reserved[3];     /* +0x14..+0x1F */
} Z8DiagShotsFileHdr;
_Static_assert(sizeof(Z8DiagShotsFileHdr) == 32u, "Z8DiagShotsFileHdr must be 32 B");

/* SHOTS_00..03.BIN 64-byte chunk header followed by frame_count x 96 B Z8DiagTrkFrame */
typedef struct z8_diag_shot_chunk_hdr {
    uint32_t magic;           /* +0x00: Z8_DIAG_SHOTS_CHUNK_MAGIC ('ZSHC') */
    uint16_t version;         /* +0x04: 1 */
    uint16_t frame_count;     /* +0x06: newly appended 96 B frames immediately following */
    uint32_t shot_seq;        /* +0x08 */
    uint32_t boot_seq;        /* +0x0C */
    uint32_t shot_ts_ms;      /* +0x10 */
    uint32_t anchor_frame_id; /* +0x14 */
    uint32_t window_lo_ms;    /* +0x18: shot_ts_ms >= 1500 ? shot_ts_ms - 1500 : 0 */
    uint32_t window_hi_ms;    /* +0x1C: shot_ts_ms + 500 */
    char     dcf_stem[12];    /* +0x20..+0x2B */
    uint32_t file_id;         /* +0x2C */
    uint8_t  file_mask;       /* +0x30 */
    uint8_t  integrity_flags; /* +0x31 */
    uint8_t  recipe_pack[6];  /* +0x32..+0x37: af_area_low8, focus_subj, shutter_flags, c64_slot, hdf_pack, grain_pack */
    uint8_t  recipe_flags;    /* +0x38 */
    uint8_t  film_style;      /* +0x39 */
    uint16_t open_dt_ms;      /* +0x3A */
    uint32_t payload_crc32;   /* +0x3C: IEEE CRC32 over [+0x08..+0x3B] (52 B) concatenated with frame_count * 96 B frames */
} Z8DiagShotChunkHdr;
_Static_assert(sizeof(Z8DiagShotChunkHdr) == 64u, "Z8DiagShotChunkHdr must be 64 B");

/* 64-byte Phase 2 / Experiment E1 Telemetry TLV ('PHRP') exported in ERR_0..7.BIN & readable in ZDG1 */
typedef struct z8_diag_tlv_phrp {
    uint32_t photo_replay_enabled; /* +0x00 */
    uint32_t photo_heap_ready;     /* +0x04 */
    uint32_t photo_heap_oom;       /* +0x08 */
    uint32_t snap_req_suspended;   /* +0x0C: 1 if SNAP*.REQ active paused AFT1/L2T1 */
    uint32_t trk_merged_total;     /* +0x10 */
    uint32_t trk_gap_events;       /* +0x14 */
    uint32_t mrk_shots_total;      /* +0x18 */
    uint32_t mrk_flushed_total;    /* +0x1C */
    uint32_t mrk_lost_total;       /* +0x20 */
    uint32_t trk_lost_total;       /* +0x24 */
    uint32_t e1_press_cnt;         /* +0x28 */
    uint32_t e1_resize_cnt;        /* +0x2C */
    uint32_t e1_open_cnt;          /* +0x30 */
    uint32_t e1_paired_files;      /* +0x34 */
    uint32_t e1_unpaired_opens;    /* +0x38 */
    uint32_t shots_file_gen_slot;  /* +0x3C: (file_gen << 8) | (active_slot & 0xFF) */
} Z8DiagTlvPhrp;
_Static_assert(sizeof(Z8DiagTlvPhrp) == 64u, "Z8DiagTlvPhrp must be 64 B");

/* CARD TLV directory & file presence bitmasks */
#define Z8_DIAG_CARD_DIR_FWEXT       (1u << 0)
#define Z8_DIAG_CARD_DIR_FENESTRA    (1u << 1)
#define Z8_DIAG_CARD_DIR_DOUBLE_FW   (1u << 2) /* X:\FWEXT\FWEXT */
#define Z8_DIAG_CARD_DIR_DCIM_FW     (1u << 3) /* X:\DCIM\FWEXT  */
#define Z8_DIAG_CARD_DIR_DIAG        (1u << 4) /* X:\FWEXT\DIAG  */

#define Z8_DIAG_CARD_MIS_FACENP      (1u << 0) /* X:\FACENP.BIN   */
#define Z8_DIAG_CARD_MIS_LAND5       (1u << 1) /* X:\LAND5MDL.BIN */
#define Z8_DIAG_CARD_MIS_PCNNP744    (1u << 2) /* X:\PCNNP744.BIN */
#define Z8_DIAG_CARD_MIS_SAFEFLAG    (1u << 3) /* X:\SAFE.FLAG    */

#define Z8_DIAG_CARD_F_FACENP        (1u << 0)
#define Z8_DIAG_CARD_F_FACEMDL_A1A   (1u << 1)
#define Z8_DIAG_CARD_F_FACEA1A       (1u << 2)
#define Z8_DIAG_CARD_F_LAND5MDL      (1u << 3)
#define Z8_DIAG_CARD_F_PCNNP700      (1u << 4)
#define Z8_DIAG_CARD_F_PCNNP744      (1u << 5)
#define Z8_DIAG_CARD_F_PCNNP74R      (1u << 6)
#define Z8_DIAG_CARD_F_PCNNP740      (1u << 7)
#define Z8_DIAG_CARD_F_PCNNP750      (1u << 8)
#define Z8_DIAG_CARD_F_PCNNP754      (1u << 9)
#define Z8_DIAG_CARD_F_BIRDNP        (1u << 10)
#define Z8_DIAG_CARD_F_BODYNP        (1u << 11)
#define Z8_DIAG_CARD_F_FACEGAL2      (1u << 12)
#define Z8_DIAG_CARD_F_FVAULT2       (1u << 13)
#define Z8_DIAG_CARD_F_SAFE_FLAG     (1u << 14)
#define Z8_DIAG_CARD_F_NO_HEAL_REQ   (1u << 15)
#define Z8_DIAG_CARD_F_SLTCARD_CFG   (1u << 16)
#define Z8_DIAG_CARD_F_FACECFG_CFG   (1u << 17)
#define Z8_DIAG_CARD_F_AFOPT_CFG     (1u << 18)
#define Z8_DIAG_CARD_F_FACETHM       (1u << 19)

/* Breadcrumb lanes & CPU2 worker stages */
enum z8_diag_lane_id {
    Z8_DIAG_LANE_CPU2_WORKER = 0u,
    Z8_DIAG_LANE_FACE_CPU1   = 1u,
    Z8_DIAG_LANE_AI_LOADER   = 2u,
    Z8_DIAG_LANE_LIVEPHOTO   = 3u,
    Z8_DIAG_LANE_HDA1        = 4u,
    Z8_DIAG_LANE_PB_DECODE   = 5u,
    Z8_DIAG_LANE_COUNT       = 6u
};

enum z8_diag_c2_stage {
    Z8_DIAG_C2STAGE_IDLE       = 0u,
    Z8_DIAG_C2STAGE_BOOT_PROBE = 1u,
    Z8_DIAG_C2STAGE_FACE_START = 2u,
    Z8_DIAG_C2STAGE_LOADER     = 3u,
    Z8_DIAG_C2STAGE_C64        = 4u,
    Z8_DIAG_C2STAGE_DIAG_IO    = 5u,
    Z8_DIAG_C2STAGE_FACEGAL    = 6u,
    Z8_DIAG_C2STAGE_XM6_DIAG   = 7u
};

/* Pre-operation hard-freeze checkpoint FWEXT\DIAG\LAST_OP.BIN (64 B) */
#define Z8_DIAG_LAST_OP_MAGIC        UINT32_C(0x504F4C5A) /* 'ZLOP' */
#define Z8_DIAG_LAST_OP_VER          1u

enum z8_diag_op_id {
    Z8_DIAG_OP_NONE        = 0u,
    Z8_DIAG_OP_FACE_START  = 1u,
    Z8_DIAG_OP_RELOAD_FACE = 2u,
    Z8_DIAG_OP_XM6_DIAG    = 3u,
    Z8_DIAG_OP_C64_SYNC    = 4u
};

/* ============================================================================
 * 3. Binary Ring Records, Session File & Error Package Structs (Natural Align)
 * ============================================================================ */

/* EVA record: exact 64 B (256 slots = 16 KiB heap; 24 early slots = 1,536 B in ZDG1) */
typedef struct z8_diag_ev_a {
    uint32_t seq;       /* +0x00: bit31=BUSY, [30:0]=seq32 (1..0x7FFFFFFF), 0=empty */
    uint32_t seq_hi;    /* +0x04: upper bits (seq64 >> 31)                          */
    uint64_t ts_ms;     /* +0x08: monotonic uptime ms                               */
    uint16_t id;        /* +0x10: Z8_DIAG_EV_*                                      */
    uint16_t arg16;     /* +0x12: event-specific 16-bit argument                    */
    uint16_t core;      /* +0x14: 1-based CPU core ID                               */
    uint16_t flags;     /* +0x16: Z8_DIAG_EVF_*                                     */
    uint32_t a;         /* +0x18 */
    uint32_t b;         /* +0x1C */
    uint32_t c;         /* +0x20 */
    uint32_t d;         /* +0x24 */
    uint32_t e;         /* +0x28 */
    uint32_t f;         /* +0x2C */
    uint32_t g;         /* +0x30 */
    uint32_t h;         /* +0x34 */
    uint32_t _res[2];   /* +0x38..+0x3F */
} Z8DiagEvA;
_Static_assert(sizeof(Z8DiagEvA) == 64u, "Z8DiagEvA must be 64 B");

/* EVB record: exact 128 B (128 slots = 16 KiB heap) */
typedef struct z8_diag_ev_b {
    uint32_t seq;                           /* +0x00: bit31=BUSY, [30:0]=seq32      */
    uint32_t seq_hi;                        /* +0x04: upper bits (seq64 >> 31)      */
    uint64_t ts_ms;                         /* +0x08: monotonic uptime ms           */
    uint16_t id;                            /* +0x10: Z8_DIAG_EV_*                  */
    uint16_t err_code;                      /* +0x12: PBF_* or module error code    */
    uint32_t subcode;                       /* +0x14: detailed subcode              */
    uint16_t core;                          /* +0x18: 1-based CPU core ID           */
    uint16_t detail_len;                    /* +0x1A: valid bytes in detail (0..96) */
    uint32_t suppr_cnt;                     /* +0x1C: 5 s dedup suppressed count    */
    uint8_t  detail[Z8_DIAG_EVB_DETAIL_MAX];/* +0x20..+0x7F: binary detail payload  */
} Z8DiagEvB;
_Static_assert(sizeof(Z8DiagEvB) == 128u, "Z8DiagEvB must be 128 B");

/* Standard 96-byte binary detail payload for ENR_ORIGIN / ENR_FAIL (§5.3) */
typedef struct z8_diag_enr_detail {
    uint32_t request_seq;           /* +0x00: links ENR_ORIGIN <-> ENR_FAIL     */
    uint32_t err_code;              /* +0x04: PBF_*                             */
    uint32_t subcode;               /* +0x08: 1..12, 17..20                     */
    uint32_t loader_state;          /* +0x0C: hub->loader_state                 */
    uint32_t safe_rollback_latched; /* +0x10: hub->safe_rollback_latched        */
    uint32_t c2_state;              /* +0x14: Z8_DSP_CORE2_STATE_VA             */
    uint32_t slot3_magic;           /* +0x18: 'Z8NP' / 'Z8BN' / 0               */
    uint32_t route_reason;          /* +0x1C: hub->router_last_reason           */
    uint32_t extra0;                /* +0x20: det_count / flags / qmask         */
    uint32_t extra1;                /* +0x24: latch_meta / source_mode          */
    uint32_t extra2;                /* +0x28: fw2 | (fault<<8) | (mb_idle<<16)  */
    uint32_t extra3;                /* +0x2C: quiesce_busy_waits                */
    uint8_t  pbf_diag[48];          /* +0x30..+0x5F: 48 B Z8PbfDiag or Z8DiagDetSnap ('MFBX') */
} Z8DiagEnrDetail;
_Static_assert(sizeof(Z8DiagEnrDetail) == 96u, "Z8DiagEnrDetail must be 96 B");

/* 48-byte detection-stage snapshot overlaid in Z8DiagEnrDetail.pbf_diag[48]
 * when PBF_MULTI_FACE / PBF_NOFACE / PBF_SOURCE fails before neural Z8PbfDiag runs. */
typedef struct z8_diag_det_box16 {
    int16_t x, y, w, h;
} Z8DiagDetBox16;
_Static_assert(sizeof(Z8DiagDetBox16) == 8u, "Z8DiagDetBox16 must be 8 B");

typedef struct z8_diag_det_snap {
    uint32_t       magic;          /* +0x00: Z8_DIAG_DET_SNAP_MAGIC ('MFBX')      */
    uint8_t        sub_reason;     /* +0x04: Z8_DIAG_DET_SUB_*                    */
    uint8_t        npu_n;          /* +0x05: NPU 700 candidate count              */
    uint8_t        cpu_n;          /* +0x06: CPU Haar candidate count             */
    uint8_t        filtered_fp_n;  /* +0x07: Haar false positives filtered        */
    uint8_t        orient;         /* +0x08: EXIF orientation (1/3/6/8)           */
    uint8_t        tier;           /* +0x09: fast_tier                            */
    uint16_t       img_w;          /* +0x0A: decoded image width                  */
    uint16_t       img_h;          /* +0x0C: decoded image height                 */
    uint16_t       flags;          /* +0x0E: bit0=has_latch, bit1=from_direct     */
    Z8DiagDetBox16 latched_box;    /* +0x10..+0x17: pre-shutter NPU latched box   */
    Z8DiagDetBox16 boxes[3];       /* +0x18..+0x2F: top 3 raw candidate boxes     */
} Z8DiagDetSnap;
_Static_assert(sizeof(Z8DiagDetSnap) == 48u, "Z8DiagDetSnap must be 48 B");

/* Phase 1.1 TLV payloads (strictly whitelist-only, 0 PII / 0 names / 0 embeddings) */
typedef struct z8_diag_card_slot {
    uint8_t  phys_present;        /* +0x00: 1 if HW register says inserted         */
    uint8_t  root_mounted;        /* +0x01: 1 if X:\ opened via raw o_opendir      */
    uint8_t  dir_mask;            /* +0x02: Z8_DIAG_CARD_DIR_*                     */
    uint8_t  misplaced_root_mask; /* +0x03: Z8_DIAG_CARD_MIS_*                     */
    uint32_t fwext_file_mask;     /* +0x04: Z8_DIAG_CARD_F_* inside X:\FWEXT\      */
    uint32_t fenestra_file_mask;  /* +0x08: Z8_DIAG_CARD_F_* inside X:\FENESTRA\   */
    uint32_t raw_reg;             /* +0x0C: raw HW reg (0x17a00044 A / 0x17a0000c B)*/
    uint32_t reserved[2];         /* +0x10..+0x17                                  */
} Z8DiagCardSlot;
_Static_assert(sizeof(Z8DiagCardSlot) == 24u, "Z8DiagCardSlot must be 24 B");

typedef struct z8_diag_tlv_card {
    Z8DiagCardSlot slot[2];       /* +0x00..+0x2F: slot[0]=phys A, slot[1]=phys B  */
} Z8DiagTlvCard;
_Static_assert(sizeof(Z8DiagTlvCard) == 48u, "Z8DiagTlvCard must be 48 B");

typedef struct z8_diag_tlv_ecfg {
    uint8_t  fpf2[64];            /* +0x00..+0x3F: Z8FpF2State (0x0A1171FD00)      */
    uint32_t boot_cfg_loaded;     /* +0x40: Z8NfControlState.boot_cfg_loaded       */
    uint32_t fp_mode;             /* +0x44: z8_faceprio_state_t.mode               */
    int32_t  fp_sim_thresh_q15;   /* +0x48: z8_faceprio_state_t.sim_thresh_q15     */
    int32_t  fp_margin_q15;       /* +0x4C: z8_faceprio_state_t.margin_q15         */
    uint8_t  fp_confirm_frames;   /* +0x50 */
    uint8_t  fp_hold_frames;      /* +0x51 */
    uint8_t  fp_blue_box_on;      /* +0x52 */
    uint8_t  fp_sensitivity;      /* +0x53 */
    uint8_t  fp_multi_vip_policy; /* +0x54 */
    uint8_t  fp_hotkey_btn;       /* +0x55 */
    uint8_t  enroll_trigger_mode; /* +0x56 */
    uint8_t  auto_learn_on;       /* +0x57 */
    uint32_t af_pol_feat_mask;    /* +0x58 */
    uint32_t af_b1_feat_mask;     /* +0x5C */
    uint8_t  af_master_on;        /* +0x60 */
    uint8_t  af_preset;           /* +0x61 */
    uint8_t  af_wave2_on;         /* +0x62 */
    uint8_t  af_b1_enabled;       /* +0x63 */
    uint8_t  fs_film_style;       /* +0x64 */
    uint8_t  fs_hdf_level;        /* +0x65 */
    uint8_t  fs_hdf_style;        /* +0x66 */
    uint8_t  fs_zf_intensity;     /* +0x67 */
    uint8_t  fs_zf_size;          /* +0x68 */
    uint8_t  fs_apply_mode;       /* +0x69 */
    uint8_t  fs_xm6_mode;         /* +0x6A */
    uint8_t  fs_wysiwyg_preview;  /* +0x6B */
    uint8_t  fs_raw_apply;        /* +0x6C */
    uint8_t  fs_live_link;        /* +0x6D */
    uint8_t  lut_master_on;       /* +0x6E */
    uint8_t  lut_stage_mask;      /* +0x6F */
    uint8_t  lp_requested;        /* +0x70 */
    uint8_t  lp_mute;             /* +0x71 */
    uint8_t  lp_pb_key;           /* +0x72 */
    uint8_t  lp_storage_target;   /* +0x73 */
    uint8_t  no_heal_req;         /* +0x74 */
    uint8_t  _pad[3];             /* +0x75..+0x77 */
    uint32_t person_count;        /* +0x78: scalar count only (0..8), 0 names!     */
    uint32_t active_models_mask;  /* +0x7C */
} Z8DiagTlvEcfg;
_Static_assert(sizeof(Z8DiagTlvEcfg) == 128u, "Z8DiagTlvEcfg must be 128 B");

typedef struct z8_diag_tlv_nbod {
    uint32_t photo_video_sw;      /* +0x00: 0x0A03D7C94C (0=Photo, 1=Video)        */
    uint32_t af_area_photo;       /* +0x04: 0x0A03D484A0                           */
    uint32_t af_area_video;       /* +0x08: 0xFFFFFFFF (unmapped/unset)            */
    uint32_t focus_mode;          /* +0x0C: 0x0A038FBC58                           */
    uint32_t subj_detect_photo;   /* +0x10: 0x0A03D48520                           */
    uint32_t subj_detect_video;   /* +0x14: 0x0A03D5C25C                           */
    uint32_t picture_review;      /* +0x18: 0x0A03D47F14                           */
    uint32_t c64_photo_pc;        /* +0x1C: 0x0A02983CF8                           */
    uint32_t c64_video_pc;        /* +0x20: 0x0A02983CFC                           */
    uint32_t af_in_focus;         /* +0x24: *(u8*)0x0A037DBED0                     */
    uint32_t usb_connected;       /* +0x28: live_ui UiState.usb                    */
    uint32_t standby_kept;        /* +0x2C: live_ui UiState.standby_kept           */
} Z8DiagTlvNbod;
_Static_assert(sizeof(Z8DiagTlvNbod) == 48u, "Z8DiagTlvNbod must be 48 B");

typedef struct z8_diag_breadcrumb {
    uint32_t stage;               /* +0x00: lane-specific stage code               */
    uint32_t arg0;                /* +0x04: auxiliary argument / seq               */
    uint64_t ts_us;               /* +0x08: monotonic us timestamp                 */
} Z8DiagBreadcrumb;
_Static_assert(sizeof(Z8DiagBreadcrumb) == 16u, "Z8DiagBreadcrumb must be 16 B");

typedef struct z8_diag_last_op {
    uint32_t magic;               /* +0x00: Z8_DIAG_LAST_OP_MAGIC ('ZLOP')         */
    uint32_t version;             /* +0x04: Z8_DIAG_LAST_OP_VER (1)                */
    uint32_t boot_seq;            /* +0x08                                         */
    uint32_t op_id;               /* +0x0C: Z8_DIAG_OP_*                           */
    uint32_t stage;               /* +0x10                                         */
    uint32_t arg0;                /* +0x14                                         */
    uint32_t arg1;                /* +0x18                                         */
    uint32_t c2_state;            /* +0x1C                                         */
    uint32_t loader_state;        /* +0x20                                         */
    uint32_t slot3_magic;         /* +0x24                                         */
    uint32_t uptime_ms;           /* +0x28                                         */
    uint32_t in_progress;         /* +0x2C: 1=in-flight, 0=cleanly completed       */
    uint32_t reserved[3];         /* +0x30..+0x3B                                  */
    uint32_t crc32;               /* +0x3C: IEEE CRC32 over bytes 0x00..0x3B       */
} Z8DiagLastOp;
_Static_assert(sizeof(Z8DiagLastOp) == 64u, "Z8DiagLastOp must be 64 B");
_Static_assert(offsetof(Z8DiagLastOp, crc32) == 0x3Cu, "LAST_OP crc32 +0x3C");

/* On-card session file: FWEXT\DIAG\SESS_0.BIN & SESS_1.BIN (exact 64 B, §4.3) */
typedef struct z8_diag_sess_rec {
    uint32_t magic;        /* +0x00: Z8_DIAG_SESS_MAGIC ('ZSES')               */
    uint32_t version;      /* +0x04: Z8_DIAG_SESS_VER (1)                      */
    uint32_t rec_seq;      /* +0x08: strictly monotonic record write counter   */
    uint32_t boot_seq;     /* +0x0C: monotonic cold-boot counter               */
    uint32_t state;        /* +0x10: Z8_DIAG_SESS_OPEN(1) or CLEAN(2)          */
    uint32_t boot_kind;    /* +0x14: Z8DiagBootKind                            */
    uint32_t build_id;     /* +0x18: ROM build_id                              */
    uint32_t uptime_ms;    /* +0x1C: uptime ms at write                        */
    uint32_t warm_resumes; /* +0x20: standby wake count                        */
    uint32_t err_dumps;    /* +0x24: ERR_*.BIN count written                   */
    uint32_t last_err_slot;/* +0x28: 0..7 or 0xFFFFFFFF                        */
    uint32_t reserved[4];  /* +0x2C..+0x3B                                     */
    uint32_t crc32;        /* +0x3C: IEEE CRC32 over bytes 0x00..0x3B          */
} Z8DiagSessRec;
_Static_assert(sizeof(Z8DiagSessRec) == 64u, "Z8DiagSessRec must be 64 B");
_Static_assert(offsetof(Z8DiagSessRec, crc32) == 0x3Cu, "SESS crc32 +0x3C");

typedef struct z8_diag_tlv_pcrs {
    Z8DiagSessRec prev_sess;      /* +0x00..+0x3F: interrupted OPEN session (64 B) */
    Z8DiagLastOp  last_op;        /* +0x40..+0x7F: pre-op LAST_OP.BIN (64 B)       */
} Z8DiagTlvPcrs;
_Static_assert(sizeof(Z8DiagTlvPcrs) == 128u, "Z8DiagTlvPcrs must be 128 B");

/* Dual-Model Coordination & Funnel Snapshot TLV ('AFDM', exact 192 B, 0 PII/names/embeddings) */
#define Z8_DIAG_AFDM_HAS_ASY1        (1u << 0) /* 0x0A11722D00 ('ASY1') */
#define Z8_DIAG_AFDM_HAS_M1B1        (1u << 1) /* 0x0A1171E400 ('M1B1') */
#define Z8_DIAG_AFDM_HAS_AHD1        (1u << 2) /* 0x0A11722E00 ('AHD1') */
#define Z8_DIAG_AFDM_HAS_FC2Z        (1u << 3) /* 0x0A11722700 ('FC2Z') */
#define Z8_DIAG_AFDM_HAS_AC2Z        (1u << 4) /* 0x0A11724000 ('AC2Z') */
#define Z8_DIAG_AFDM_HAS_ZRB1        (1u << 5) /* 0x0A11725180 ('ZRB1') */

typedef struct z8_diag_tlv_afdm {
    /* +0x00..+0x2F (48 B): Core 2 Coordinator, M1 Auto-HD & Route-B Summary */
    uint32_t present_mask;            /* +0x00: Z8_DIAG_AFDM_HAS_*                     */
    uint32_t m1_state_pack;           /* +0x04: [7:0]=load_err,[15:8]=last_err,[19:16]=stage_req,
                                       *        [20]=s29_done,[21]=attempted,[22]=active,[23]=clobbered,
                                       *        [31:24]=req_parse_flags & 0xFF         */
    uint32_t c2_coord_pack;           /* +0x08: [7:0]=c2l3_active_model,[15:8]=handoff_state,
                                       *        [19:16]=zrb_veh_st,[23:20]=zrb_ani_st,[31:24]=zrb_err */
    uint32_t c2_active_ticks_ok;      /* +0x0C: C2L3.reserved[13] (30Hz Slot36 ok)     */
    uint32_t c2_stock_coalesced;      /* +0x10: C2L3.reserved[14] (0.21ms PINGs)       */
    uint32_t c2_handoff_defers;       /* +0x14: C2L3.reserved[15] (Bakery defers)      */
    uint32_t auto_hd_frames_ok;       /* +0x18: ASY1 +0xC0 (or M1B1 frames_ok)         */
    uint32_t auto_hd_frames_err;      /* +0x1C: ASY1 +0xC4 (or M1B1 frames_err)        */
    uint32_t auto_hd_crop_infer_us;   /* +0x20: [15:0]=sat16(crop_us),[31:16]=sat16(infer_us) */
    uint32_t auto_hd_e2e_dec_us;      /* +0x24: [15:0]=sat16(dec_us), [31:16]=sat16(e2e_us)   */
    uint32_t auto_hd_drops_pack;      /* +0x28: [15:0]=sat16(stale_drops),[31:16]=sat16(tear_skips) */
    uint32_t auto_hd_cands_pack;      /* +0x2C: [7:0]=ani_std,[15:8]=veh_std,[23:16]=spikes_20ms,[31:24]=l0_fb */

    /* +0x30..+0x5F (48 B): Birds Dual-NPU (PCNNP744/74R Core 1 + BIRD_C2 Core 2) */
    uint32_t bird_real_nn_frames;     /* +0x30: ASY1 +0x2C                             */
    uint32_t bird_pred_hold_frames;   /* +0x34: ASY1 +0x30                             */
    uint32_t bird_stale_drops;        /* +0x38: ASY1 +0x20                             */
    uint32_t bird_eye_fallbacks;      /* +0x3C: ASY1 +0x24                             */
    uint32_t bird_strict_eye_vetoes;  /* +0x40: ASY1 +0x28                             */
    uint32_t bird_subj_confirm_vetoes;/* +0x44: ASY1 +0x48                             */
    uint32_t bird_b1_real_nn_applied; /* +0x48: ASY1 +0x3C                             */
    uint32_t bird_load_shed_skips;    /* +0x4C: ASY1 +0x34                             */
    uint32_t bird_c2_err_count;       /* +0x50: ASY1 +0x44                             */
    uint32_t bird_ewma_total_us;      /* +0x54: ASY1 +0x38                             */
    uint32_t bird_b1_last_meta;       /* +0x58: ASY1 +0x58                             */
    uint32_t bird_b1_last_confs;      /* +0x5C: ASY1 +0x5C                             */

    /* +0x60..+0x8F (48 B): People Dual-NPU / 3-Engine (PCNNP700 + FACE_C2 + FACENP + BODYNP) */
    uint32_t ppl_b1_hook_calls;       /* +0x60: ASY1 +0x0C                             */
    uint32_t ppl_fc2z_b1_entries;     /* +0x64: ASY1 +0x14                             */
    uint32_t ppl_fc2z_b1_mbox_valid;  /* +0x68: ASY1 +0x18                             */
    uint32_t ppl_fc2z_b1_subj_matched;/* +0x6C: ASY1 +0xB4                             */
    uint32_t ppl_fc2z_b1_rescues;     /* +0x70: ASY1 +0xA8                             */
    uint32_t ppl_fc2z_b1_eye_refines; /* +0x74: ASY1 +0xAC                             */
    uint32_t ppl_fc2z_b1_geom_rejects;/* +0x78: ASY1 +0xB0                             */
    uint32_t ppl_fc2z_b1_drop_packed; /* +0x7C: ASY1 +0xBC [native_eye,non_hum,age,nomatch] */
    uint32_t ppl_over_33ms_frames;    /* +0x80: ASY1 +0x70                             */
    uint32_t ppl_ewma_tick_us;        /* +0x84: ASY1 +0x9C                             */
    uint32_t ppl_competing_strict_cnt;/* +0x88: ASY1 +0xA0                             */
    uint32_t ppl_err_mismatch_pack;   /* +0x8C: [15:0]=sat16(ppl_c2_err),[31:16]=bundle_mismatch */

    /* +0x90..+0xBF (48 B): Animal Dual-NPU ('AC2Z' @ 0x0A11724000) & 'FC2Z' Live Zoom */
    uint32_t ac2z_status_pack;        /* +0x90: [0]=en,[1]=act,[2]=rdy,[3]=rst_req,[7:4]=trig,
                                       *        [11:8]=ani_cnt,[12]=sw1,[23:16]=miss,[31:24]=err */
    uint32_t ac2z_s36_runs;           /* +0x94: AC2Z +0x38                             */
    uint32_t ac2z_zoom_runs;          /* +0x98: AC2Z +0x3C                             */
    uint32_t ac2z_patrol_1x_runs;     /* +0x9C: AC2Z +0x40                             */
    uint32_t ac2z_slot31_publishes;   /* +0xA0: AC2Z +0x44                             */
    uint32_t ac2z_b1_eye_refines;     /* +0xA4: AC2Z +0x48                             */
    uint32_t ac2z_b1_rescues;         /* +0xA8: AC2Z +0x4C                             */
    uint32_t ac2z_b1_geom_rejects;    /* +0xAC: AC2Z +0x50                             */
    uint32_t ac2z_timing_pack;        /* +0xB0: [15:0]=sat16(crop_us),[31:16]=sat16(s36_us) */
    uint32_t ac2z_zoom_eye_pack;      /* +0xB4: [15:0]=zoom_q8,[31:16]=ani0_eye_score  */
    uint32_t ac2z_head_body_pack;     /* +0xB8: [15:0]=ani0_head_sc,[31:16]=ani0_body_sc*/
    uint32_t fc2z_live_pack;          /* +0xBC: [15:0]=fc2z_zoom_q8,[16]=act,[23:20]=faces */
} Z8DiagTlvAfdm;
_Static_assert(sizeof(Z8DiagTlvAfdm) == 192u, "Z8DiagTlvAfdm must be exact 192 B");

/* AF Strategy Engines Snapshot TLV ('AFST', exact 192 B: ZSP1 + CVT1 + B1L4 + OSB1 + PLN1) */
#define Z8_DIAG_AFST_HAS_ZSP1        (1u << 0) /* 0x0A11725000 ('ZSP1') */
#define Z8_DIAG_AFST_HAS_CVT1        (1u << 1) /* 0x0A1171D800 ('CVT1') */
#define Z8_DIAG_AFST_HAS_B1L4        (1u << 2) /* 0x0A11723700 ('B1L4') */
#define Z8_DIAG_AFST_HAS_OSB1        (1u << 3) /* 0x0A11723740 ('OSB1') */
#define Z8_DIAG_AFST_HAS_PLN1        (1u << 4) /* 0x0A11723780 ('PLN1') */

typedef struct z8_diag_tlv_afst {
    /* +0x00..+0x4F (80 B): SubjectPolicy v2 ('ZSP1' @ 0x0A11725000) */
    uint32_t present_mask;            /* +0x00: Z8_DIAG_AFST_HAS_*                     */
    uint32_t zsp_ctrl_pack;           /* +0x04: [0]=en,[3:1]=profile,[15:8]=feat,[23:16]=flags,
                                       *        [24]=coast_act,[25]=pan_act,[27:26]=anat_lock,
                                       *        [28]=vip_kin,[31:29]=sat3(depth_spike) */
    int32_t  zsp_active_gid;          /* +0x08: ZSP1 +0x040                            */
    int32_t  zsp_last_orig_gid;       /* +0x0C: ZSP1 +0x118                            */
    uint32_t zsp_part_depth_pack;     /* +0x10: [7:0]=(u8)part_active_cat,[15:8]=(u8)active_depth_bin,
                                       *        [31:16]=(u16)active_vz_q4              */
    uint32_t zsp_hook_calls;          /* +0x14: ZSP1 +0x0E0                            */
    uint32_t zsp_sticky_holds;        /* +0x18: ZSP1 +0x0F4                            */
    uint32_t zsp_decoy_blocks;        /* +0x1C: ZSP1 +0x0F8                            */
    uint32_t zsp_pan_switches;        /* +0x20: ZSP1 +0x0FC                            */
    uint32_t zsp_coast_holds;         /* +0x24: ZSP1 +0x100                            */
    uint32_t zsp_coast_reacqs;        /* +0x28: ZSP1 +0x104                            */
    uint32_t zsp_part_stabilizations; /* +0x2C: ZSP1 +0x10C                            */
    uint32_t zsp_promotions;          /* +0x30: ZSP1 +0x110                            */
    uint32_t zsp_bypass_pack;         /* +0x34: [15:0]=sat16(bypass_manual),[31:16]=sat16(bypass_vip) */
    uint32_t zsp_depth_decoy_blocks;  /* +0x38: ZSP1 +0x138                            */
    uint32_t zsp_adaptive_p4_pack;    /* +0x3C: [15:0]=sat16(p4_fast),[31:16]=sat16(p4_hold) */
    uint32_t zsp_b1_coast_handoffs;   /* +0x40: ZSP1 +0x144                            */
    uint32_t zsp_cross_gid_reacqs;    /* +0x44: ZSP1 +0x170                            */
    uint32_t zsp_anat_lock_holds;     /* +0x48: ZSP1 +0x174                            */
    uint32_t zsp_af_area_acqs;        /* +0x4C: ZSP1 +0x178                            */

    /* +0x50..+0x8F (64 B): CV Consumer Thresholds ('CVT1' @ 0x0A1171D800) */
    uint32_t cvt_ctrl_pack;           /* +0x50: [0]=en,[7:1]=flags&0x7F,[15:8]=last_subj_mode,
                                       *        [16]=last_birds_afon,[17]=state_176ad,
                                       *        [23:18]=active_rules_cnt,[31:24]=named_cnt */
    uint32_t cvt_s1_calls;            /* +0x54: CVT1 +0x014                            */
    uint32_t cvt_s1_admits;           /* +0x58: CVT1 +0x01C                            */
    uint32_t cvt_s1_rejects;          /* +0x5C: CVT1 +0x020                            */
    uint32_t cvt_s1_overrides;        /* +0x60: CVT1 +0x018                            */
    uint32_t cvt_s1_delta_pack;       /* +0x64: [15:0]=sat16(d_admits),[31:16]=sat16(d_rejects) */
    uint32_t cvt_s2_calls;            /* +0x68: CVT1 +0x02C                            */
    uint32_t cvt_s2_admits;           /* +0x6C: CVT1 +0x034                            */
    uint32_t cvt_s2_rejects;          /* +0x70: CVT1 +0x038                            */
    uint32_t cvt_s2_overrides;        /* +0x74: CVT1 +0x030                            */
    uint32_t cvt_s2_delta_pack;       /* +0x78: [15:0]=sat16(d_admits),[31:16]=sat16(d_rejects) */
    uint32_t cvt_birds_afon_frames;   /* +0x7C: CVT1 +0x06C                            */
    uint32_t cvt_last_s1_th_pack;     /* +0x80: [15:0]=(u16)stock_th,[31:16]=(u16)eff_th*/
    uint32_t cvt_last_s1_meta_pack;   /* +0x84: [15:0]=(u16)score,[23:16]=part,[30:24]=tbl,[31]=is_trk */
    uint32_t cvt_last_s2_th_pack;     /* +0x88: [15:0]=(u16)stock_th,[31:16]=(u16)eff_th*/
    uint32_t cvt_last_s2_meta_pack;   /* +0x8C: [15:0]=(u16)score,[23:16]=part,[31:24]=tbl */

    /* +0x90..+0xBF (48 B): B1L4 (0x3700) + OSB1 (0x3740) + PLN1 (0x3780) */
    uint32_t l4_hook_calls;           /* +0x90: B1L4 telem +0x00                       */
    uint32_t l4_sync_hits;            /* +0x94: B1L4 telem +0x04                       */
    uint32_t l4_eye_floor_hits;       /* +0x98: B1L4 telem +0x08                       */
    uint32_t l4_last_sens_wh;         /* +0x9C: B1L4 telem +0x0C (lo16=sw, hi16=sh)    */
    uint32_t b1l4_last_pack;          /* +0xA0: [7:0]=flags,[15:8]=subj_type,[23:16]=aux,[31:24]=(u8)final_slot */
    uint32_t osb_total_calls;         /* +0xA4: OSB1 +0x1C                             */
    uint32_t osb_trk_corrections;     /* +0xA8: OSB1 +0x24                             */
    uint32_t osb_bias_xy_q8;          /* +0xAC: [15:0]=(u16)bias_x_q8,[31:16]=(u16)bias_y_q8 */
    uint32_t pln_cockpit_refines;     /* +0xB0: PLN1 +0x28                             */
    uint32_t pln_cockpit_holds;       /* +0xB4: PLN1 +0x2C                             */
    uint32_t pln_whole_steers;        /* +0xB8: PLN1 +0x30                             */
    uint32_t pln_state_pack;          /* +0xBC: [7:0]=ref_kind,[15:8]=hold_ttl,[23:16]=(u8)coh_dir,[31:24]=coh_streak */
} Z8DiagTlvAfst;
_Static_assert(sizeof(Z8DiagTlvAfst) == 192u, "Z8DiagTlvAfst must be exact 192 B");

/* Per-slot compact AI model summary inside ERR_0..7.BIN fixed header (16 B x 9 = 144 B) */
typedef struct z8_diag_slot_snap {
    uint32_t state;        /* +0x00: z8_ai_slot_state_t */
    uint32_t bytes;        /* +0x04: payload bytes      */
    uint32_t crc32;        /* +0x08: computed CRC32 / magic */
    uint32_t last_err;     /* +0x0C: z8_ai_err_code_t   */
} Z8DiagSlotSnap;
_Static_assert(sizeof(Z8DiagSlotSnap) == 16u, "Z8DiagSlotSnap must be 16 B");

/* TLV block header inside ERR_0..7.BIN (8 B) */
typedef struct z8_diag_tlv_hdr {
    uint32_t tag;          /* +0x00: Z8_DIAG_TLV_*      */
    uint16_t len;          /* +0x04: payload bytes      */
    uint16_t flags;        /* +0x06: bit0=scrubbed      */
} Z8DiagTlvHdr;
_Static_assert(sizeof(Z8DiagTlvHdr) == 8u, "Z8DiagTlvHdr must be 8 B");

/* Fixed header of FWEXT\DIAG\ERR_0..7.BIN (exact 416 B, §4.2 + §4.5 + §4.6)
 * Layout of ERR_k.BIN (total_bytes <= 16,384 B):
 *   [0x000 .. 0x19F]          Z8DiagErrHeader (416 B; payload_crc32 covers [0x10..total_bytes))
 *   [evb_offset ..]           evb_count x Z8DiagEvB (128 B each, chronological, <= 32)
 *   [eva_offset ..]           eva_count x Z8DiagEvA (64 B each, chronological, <= 64)
 *   [fx_offset  ..]           fx_rec_count x 32 B FxZ8FlightRecord
 *                           + fx_hb_count  x 32 B FxZ8Heartbeat
 *                           + (fx_wd_present ? 32 B FxZ8WatchdogStatus : 0)
 *   [tlv_offset ..]           tlv_count x (Z8DiagTlvHdr + payload)
 */
typedef struct z8_diag_err_header {
    /* 0x000..0x00F: Container identity & integrity (CRC32 covers bytes [0x10..total_bytes)) */
    uint32_t magic;                 /* +0x000: Z8_DIAG_ERR_MAGIC ('ZERR')       */
    uint16_t format_ver;            /* +0x004: Z8_DIAG_ERR_VER (1)              */
    uint16_t hdr_bytes;             /* +0x006: sizeof(Z8DiagErrHeader) == 416   */
    uint32_t total_bytes;           /* +0x008: exact file size (<= 16,384)      */
    uint32_t payload_crc32;         /* +0x00C: IEEE CRC32 over [0x10..total)    */

    /* 0x010..0x02F: Firmware identity */
    char     fw_ver[16];            /* +0x010: "04.71.d1\0..."                  */
    uint32_t build_id;              /* +0x020: ROM build_id (0x401FE060)        */
    uint32_t trigger_kind;          /* +0x024: Z8_DIAG_TRIG_*                   */
    uint32_t err_slot_idx;          /* +0x028: 0..7 slot index                  */
    uint32_t save_req_seq;          /* +0x02C: diagnostic save sequence         */

    /* 0x030..0x04F: Session & timing */
    uint32_t boot_seq;              /* +0x030 */
    uint32_t boot_kind;             /* +0x034: Z8DiagBootKind                   */
    uint32_t prev_sess_state;       /* +0x038: Z8_DIAG_SESS_*                   */
    uint32_t warm_resumes;          /* +0x03C */
    uint64_t uptime_ms;             /* +0x040 */
    uint32_t eva_drops;             /* +0x048 */
    uint32_t evb_drops;             /* +0x04C */

    /* 0x050..0x06F: Triggering incident summary & card state */
    uint16_t err_event_id;          /* +0x050 */
    uint16_t err_code;              /* +0x052 */
    uint32_t err_subcode;           /* +0x054 */
    uint32_t active_drive;          /* +0x058: 0=none, 1='A', 2='B'             */
    uint32_t preferred_drive;       /* +0x05C: 0=Auto, 1=A, 2=B                 */
    uint32_t card_a_class;          /* +0x060: CSL1 class_a                     */
    uint32_t card_b_class;          /* +0x064: CSL1 class_b                     */
    uint32_t safe_bypass;           /* +0x068: Z8NfControlState.safe_bypass     */
    uint32_t bypass_reason;         /* +0x06C: Z8NfControlState.bypass_reason   */

    /* 0x070..0x09F: Config snapshot (§4.2) */
    uint32_t enabled_mask;          /* +0x070 */
    uint32_t fp_mode;               /* +0x074 */
    uint32_t af_master_on;          /* +0x078 */
    uint32_t af_preset;             /* +0x07C */
    uint32_t c2_menu_word;          /* +0x080 */
    uint32_t photo_video_sw;        /* +0x084: 0=Photo, 1=Video                 */
    uint32_t subj_detect_mode;      /* +0x088: Photo/Video subject detect       */
    uint32_t af_area_mode;          /* +0x08C: SettingDB AF-area mode           */
    uint32_t c64_limit;             /* +0x090 */
    uint32_t c64_status;            /* +0x094 */
    uint32_t portrait_on;           /* +0x098 */
    uint32_t sq_mode;               /* +0x09C */

    /* 0x0A0..0x0DF: Runtime & Core 2 / Loader / Guard state (§4.2) */
    uint32_t c2_state;              /* +0x0A0 */
    uint32_t c2_fw_fault_mb;        /* +0x0A4: [7:0]=fw2, [15:8]=fault, [16]=mb_idle */
    uint32_t loader_state;          /* +0x0A8 */
    uint32_t safe_rollback_latched; /* +0x0AC */
    uint32_t rollback_total;        /* +0x0B0 */
    uint32_t quiesce_busy_waits;    /* +0x0B4 */
    uint32_t standby_quiesce;       /* +0x0B8 */
    uint32_t router_breaker_tripped;/* +0x0BC */
    uint32_t c2_quarantine_active;  /* +0x0C0 */
    uint32_t slot3_magic;           /* +0x0C4 */
    uint32_t router_last_reason;    /* +0x0C8 */
    uint32_t loader_queue_mask;     /* +0x0CC: AIH1.snap_reserved[3]            */
    uint32_t loader_queue_drive;    /* +0x0D0: AIH1.snap_reserved[4]            */
    uint32_t card_change_seen;      /* +0x0D4 */
    uint64_t eva_head;              /* +0x0D8 */

    /* 0x0E0..0x10F: Section offsets & counts */
    uint64_t evb_head;              /* +0x0E0 */
    uint32_t evb_offset;            /* +0x0E8 */
    uint32_t evb_count;             /* +0x0EC */
    uint32_t eva_offset;            /* +0x0F0 */
    uint32_t eva_count;             /* +0x0F4 */
    uint32_t fx_offset;             /* +0x0F8 */
    uint16_t fx_rec_count;          /* +0x0FC */
    uint8_t  fx_hb_count;           /* +0x0FE */
    uint8_t  fx_wd_present;         /* +0x0FF */
    uint32_t tlv_offset;            /* +0x100 */
    uint32_t tlv_bytes;             /* +0x104 */
    uint32_t tlv_count;             /* +0x108 */
    uint32_t reserved0;             /* +0x10C */

    /* 0x110..0x19F: All 9 AI model slots (9 x 16 B = 144 B) */
    Z8DiagSlotSnap slots[9];        /* +0x110..+0x19F */
} Z8DiagErrHeader;
_Static_assert(sizeof(Z8DiagErrHeader) == 416u, "Z8DiagErrHeader must be exact 416 B");
_Static_assert(offsetof(Z8DiagErrHeader, payload_crc32) == 0x00Cu, "payload_crc32 +0x0C");
_Static_assert(offsetof(Z8DiagErrHeader, fw_ver) == 0x010u, "fw_ver +0x10");
_Static_assert(offsetof(Z8DiagErrHeader, slots) == 0x110u, "slots +0x110");

/* ============================================================================
 * 4. Fixed Boot-Cleared DRAM Anchor: Z8DiagAnchor ('ZDG1', Exact 2,048 B)
 * ============================================================================ */

typedef struct z8_diag_dedup_entry {
    uint32_t key;        /* +0x00: (id<<16) | ((err&0xFF)<<8) | (sub&0xFF) */
    uint32_t suppressed; /* +0x04: suppressed count in current 5 s window  */
    uint64_t last_ms;    /* +0x08: ms timestamp of last emitted EVB        */
} Z8DiagDedupEntry;
_Static_assert(sizeof(Z8DiagDedupEntry) == 16u, "Z8DiagDedupEntry must be 16 B");

typedef struct z8_diag_stall_track {
    uint32_t last_prog;      /* +0x00: last observed monotonic progress */
    uint32_t stall_reported; /* +0x04: 1 if STALL already emitted       */
    uint64_t since_us;       /* +0x08: us when active+unchanged began   */
} Z8DiagStallTrack;
_Static_assert(sizeof(Z8DiagStallTrack) == 16u, "Z8DiagStallTrack must be 16 B");

typedef struct z8_diag_anchor {
    /* 0x000..0x03F (64 B): Identity, Session & Lifecycle */
    uint32_t magic;               /* +0x000: 'ZDG1'                              */
    uint32_t abi_ver;             /* +0x004: 1                                   */
    uint32_t diag_enabled;        /* +0x008: 1 default in 04.71.d1               */
    uint32_t boot_inited;         /* +0x00C: 1 once boot card session ran        */
    uint32_t boot_seq;            /* +0x010: monotonic cold-boot counter         */
    uint32_t sess_rec_seq;        /* +0x014: monotonic SESS_0/1 record seq       */
    uint32_t boot_kind;           /* +0x018: Z8DiagBootKind                      */
    uint32_t prev_sess_state;     /* +0x01C: Z8_DIAG_SESS_*                      */
    uint32_t sess_active_slot;    /* +0x020: last written SESS slot (0 or 1)     */
    uint32_t warm_resume_count;   /* +0x024: standby wakeups with ZDG1 intact    */
    uint32_t heap_ready;          /* +0x028: 1 once 48 KiB heap allocated        */
    uint32_t heap_alloc_failed;   /* +0x02C: 1 if alloc failed (never retries)   */
    uint64_t boot_ts_us;          /* +0x030: cntpct us at early init             */
    uint64_t last_warn_ts_us;     /* +0x038: us timestamp of last warning        */

    /* 0x040..0x07F (64 B): Heap Pointers, Atomic Heads & Drop Counters */
    uint64_t heap_raw_va;         /* +0x040: raw RTOS heap pointer               */
    uint64_t eva_va;              /* +0x048: Z8DiagEvA[256] (16 KiB)             */
    uint64_t evb_va;              /* +0x050: Z8DiagEvB[128] (16 KiB)             */
    uint64_t io_buf_va;           /* +0x058: 64B-aligned 16 KiB I/O bounce buf   */
    uint64_t eva_head;            /* +0x060: atomic monotonic EVA seq head       */
    uint64_t evb_head;            /* +0x068: atomic monotonic EVB seq head       */
    uint32_t early_head;          /* +0x070: pre-heap early slot head (0..24)    */
    uint32_t early_drained;       /* +0x074: number of early records moved       */
    uint32_t eva_drops;           /* +0x078: lock-free slot contention drops     */
    uint32_t evb_drops;           /* +0x07C: lock-free slot contention drops     */

    /* 0x080..0x0DF (96 B): Flush Control, UI Short-Code Snapshot & Post-Save Heal */
    uint32_t flush_req_mask;      /* +0x080: Z8_DIAG_FREQ_*                      */
    uint32_t save_req_seq;        /* +0x084: bumped on every ERR/MANUAL request  */
    uint32_t save_done_seq;       /* +0x088: bumped after ERR_*.BIN completes    */
    uint32_t save_status;         /* +0x08C: Z8_DIAG_SAVE_*                      */
    uint32_t err_active;          /* +0x090: 1 once any user error recorded      */
    uint16_t err_event_id;        /* +0x094: Z8_DIAG_EV_*                        */
    uint16_t err_code;            /* +0x096: PBF_* or module error               */
    uint32_t err_subcode;         /* +0x098: subcode                             */
    uint32_t last_err_slot;       /* +0x09C: 0..7 or 0xFFFFFFFF                  */
    uint64_t err_ts_us;           /* +0x0A0: us timestamp of triggering error    */
    uint32_t sc_route_reason;     /* +0x0A8: R<n>                                */
    uint32_t sc_c2_state;         /* +0x0AC: C2:<n>                              */
    uint32_t sc_slot3_magic;      /* +0x0B0: S3:<4char>                          */
    uint32_t sc_warm_cnt;         /* +0x0B4: W<n>                                */
    uint32_t sc_aux0;             /* +0x0B8: multi-face det_count N              */
    uint32_t sc_aux1;             /* +0x0BC: multi-face latch_meta (L & M)       */
    uint32_t err_dumps_total;     /* +0x0C0: total ERR_*.BIN written in session  */
    uint32_t last_io_rc;          /* +0x0C4: last card I/O error code            */
    uint32_t shutdown_flush_ack;  /* +0x0C8: bumped when shutdown flush finishes */
    uint32_t heal_hint_need_lv;   /* +0x0CC: 1 when §5.4 saw c2_state != 2       */
    uint32_t last_heal_req_seq;   /* +0x0D0: ensures §5.4 runs once per incident */
    uint32_t warn_dirty;          /* +0x0D4: 1 when warning awaits 60 s idle     */
    uint64_t poll_last_us;        /* +0x0D8: last 1 Hz poll timestamp            */

    /* 0x0E0..0x15F (128 B): 5-Second Error Deduplication Table (8 x 16 B) */
    Z8DiagDedupEntry dedup[Z8_DIAG_DEDUP_SLOTS];

    /* 0x160..0x1FF (160 B): 1 Hz Poll Shadow Baselines (64 B) + 6 Stall Trackers (96 B) */
    uint32_t         poll_seeded;       /* +0x160: 1 once initial baseline captured */
    uint32_t         poll_shadow[15];   /* +0x164..+0x19F: module counter shadows   */
    Z8DiagStallTrack stall[6];          /* +0x1A0..+0x1FF: 0=Face,1=Ldr,2=Live,3=HDA1,4=PB,5=C2 */

    /* 0x200..0x25F (96 B): 6-Lane Lock-Free Breadcrumb Table ('BRDC') */
    Z8DiagBreadcrumb lanes[Z8_DIAG_LANE_COUNT];

    /* 0x260..0x2DF (128 B): Recovered Previous Crash / Abnormal Session ('PCRS') */
    Z8DiagTlvPcrs    prev_crash;

    /* 0x2E0..0x33F (96 B): Phase 1.1 Control, Watchdog & Shoot-Det Scratch */
    uint32_t         no_heal_req;         /* +0x2E0: cached FWEXT\NO_HEAL.REQ       */
    uint32_t         cpu2_stall_reported; /* +0x2E4: one-shot CPU2 hung flag        */
    uint32_t         enr_wait_req;        /* +0x2E8: ENR_WAIT dedup req_seq         */
    uint32_t         enr_wait_mask;       /* +0x2EC: ENR_WAIT milestone bits        */
    uint32_t         prev_crash_valid;    /* +0x2F0: b0=prev_sess, b1=last_op       */
    uint32_t         fx_dumps_shadow;     /* +0x2F4: FXCRASH dumps_written shadow   */
    uint32_t         shoot_det_req_seq;   /* +0x2F8: cached req_seq for shoot_det   */
    uint32_t         shoot_det_pack;      /* +0x2FC: npu|(cpu<<8)|(fp<<16)|(tier<<24)*/
    uint64_t         cpu2_last_alive_us;  /* +0x300: CPU2 cooperative heartbeat us  */
    Z8DiagDetBox16   shoot_raw_boxes[3];  /* +0x308..+0x31F: top 3 raw shoot boxes  */

    /* 0x320..0x3FF (224 B): Phase 2 Photo-Linked AF Trajectory & Recipe Replay ('PHRP') */
    uint32_t         photo_replay_enabled;/* +0x320: 1 when Photo AF Replay enabled */
    uint32_t         photo_heap_ready;    /* +0x324: 1 once 132 KiB heap ready      */
    uint32_t         photo_heap_oom;      /* +0x328: 1 if 132 KiB alloc failed      */
    uint32_t         snap_req_suspended;  /* +0x32C: 1 if SNAP*.REQ paused AFT1     */
    uint64_t         photo_heap_raw_va;   /* +0x330: raw 132 KiB heap pointer       */
    uint64_t         afx_b1_va;           /* +0x338: Z8DiagAfxB1[128] (2,048 B)     */
    uint64_t         afx_l4_va;           /* +0x340: Z8DiagAfxL4[128] (2,048 B)     */
    uint64_t         trk_va;              /* +0x348: Z8DiagTrkFrame[1024] (96 KiB)  */
    uint64_t         mrk_va;              /* +0x350: Z8DiagShotMark[512]  (32 KiB)  */
    uint64_t         trk_merge_last_us;   /* +0x358: last CPU2 200 ms merge us      */
    uint64_t         last_shutter_act_us; /* +0x360: last press/resize/open us      */
    uint32_t         trk_head;            /* +0x368: monotonic TRK frame count      */
    uint32_t         trk_last_fid;        /* +0x36C: last merged AF frame_id        */
    uint32_t         trk_merged_total;    /* +0x370: total merged TRK frames        */
    uint32_t         trk_gap_events;      /* +0x374: frame_id jump / overrun gaps   */
    uint32_t         trk_lost_total;      /* +0x378: shots hitting TRK wrap loss    */
    uint32_t         trk_last_flushed_seq;/* +0x37C: dedup watermark in active bin  */
    uint32_t         aft1_last_consumed;  /* +0x380: last consumed AFT1 frames_wr   */
    uint32_t         l2t1_last_consumed;  /* +0x384: last consumed L2T1 frames_wr   */
    uint32_t         mrk_lock;            /* +0x388: bounded CAS lock for MRK ring  */
    uint32_t         mrk_seq_next;        /* +0x38C: next shot_seq (1..N)           */
    uint32_t         mrk_head;            /* +0x390: monotonic MRK writes           */
    uint32_t         mrk_flush_cursor;    /* +0x394: monotonic next MRK to flush    */
    uint32_t         mrk_shots_total;     /* +0x398: total MRK entries created      */
    uint32_t         mrk_flushed_total;   /* +0x39C: total MRK entries flushed      */
    uint32_t         mrk_lost_total;      /* +0x3A0: MRK slots lost to burst wrap   */
    uint32_t         e1_press_cnt;        /* +0x3A4: live_press_notify count        */
    uint32_t         e1_resize_cnt;       /* +0x3A8: z8_np_hook_resize count        */
    uint32_t         e1_open_cnt;         /* +0x3AC: live_open_wrap still opens     */
    uint32_t         e1_paired_files;     /* +0x3B0: files paired to MRK            */
    uint32_t         e1_unpaired_opens;   /* +0x3B4: opens with no matching MRK     */
    uint32_t         shots_active_slot;   /* +0x3B8: 0..3 SHOTS_0x.BIN slot         */
    uint32_t         shots_file_gen;      /* +0x3BC: monotonic rotation generation  */
    uint32_t         shots_file_off;      /* +0x3C0: current byte offset in bin     */
    uint32_t         shots_inited;        /* +0x3C4: 1 once SHOTS_0x initialized    */
    uint32_t         diag_owns_aft1;      /* +0x3C8: 1 if Phase 2 armed AFT1        */
    uint32_t         diag_owns_l2t1;      /* +0x3CC: 1 if Phase 2 armed L2T1        */
    uint32_t         mrk_last_resize_idx; /* +0x3D0: latest resize shot_seq         */
    uint32_t         last_press_fid;      /* +0x3D4: latest AF fid at press         */
    uint32_t         last_press_ts_ms;    /* +0x3D8: uptime_ms at last press        */
    uint32_t         press_pending_fb;    /* +0x3DC: 1 if press awaits resize       */
    uint32_t         csv_header_written;  /* +0x3E0: 1 once SHOT_IDX.CSV header ok  */
    uint32_t         shots_io_err;        /* +0x3E4: last SHOTS/CSV I/O err         */
    uint32_t         pv_shadow[3];        /* +0x3E8..+0x3F3: 1 Hz PVTR shadows      */
    uint32_t         af_dual_shadow;      /* +0x3F4: 1 Hz AFDM err/fallback shadow  */
    uint32_t         ctrl_reserved[2];    /* +0x3F8..+0x3FF (8 B free expansion)    */

    /* 0x400..0x7FF (1,024 B): Pre-Heap Early-Boot Event Buffer (16 x 64 B) */
    Z8DiagEvA        early_ring[Z8_DIAG_EARLY_RING_CAP];
} Z8DiagAnchor;

_Static_assert(sizeof(Z8DiagAnchor) == Z8_DIAG_ANCHOR_BYTES, "Z8DiagAnchor must be exact 2,048 B");
_Static_assert(offsetof(Z8DiagAnchor, eva_va) == 0x048u, "eva_va +0x048");
_Static_assert(offsetof(Z8DiagAnchor, flush_req_mask) == 0x080u, "flush_req_mask +0x080");
_Static_assert(offsetof(Z8DiagAnchor, dedup) == 0x0E0u, "dedup +0x0E0");
_Static_assert(offsetof(Z8DiagAnchor, poll_seeded) == 0x160u, "poll_seeded +0x160");
_Static_assert(offsetof(Z8DiagAnchor, lanes) == 0x200u, "lanes +0x200");
_Static_assert(offsetof(Z8DiagAnchor, prev_crash) == 0x260u, "prev_crash +0x260");
_Static_assert(offsetof(Z8DiagAnchor, no_heal_req) == 0x2E0u, "no_heal_req +0x2E0");
_Static_assert(offsetof(Z8DiagAnchor, cpu2_last_alive_us) == 0x300u, "cpu2_last_alive_us +0x300");
_Static_assert(offsetof(Z8DiagAnchor, photo_replay_enabled) == 0x320u, "photo_replay_enabled +0x320");
_Static_assert(offsetof(Z8DiagAnchor, photo_heap_raw_va) == 0x330u, "photo_heap_raw_va +0x330");
_Static_assert(offsetof(Z8DiagAnchor, early_ring) == 0x400u, "early_ring +0x400");

/* ============================================================================
 * 5. Public API (Hot Event/Error Writers, UI Shortcode, CPU2 Worker, Lifecycle)
 * ============================================================================ */

#ifdef Z8_DIAG_STUB_NOOP
static inline volatile Z8DiagAnchor *z8_diag_anchor(void) { return (volatile Z8DiagAnchor *)0; }
static inline uint64_t z8_diag_now_us(void) { return 0u; }
static inline void     z8_diag_init_early(void) {}
static inline int      z8_diag_init_heap(void) { return 0; }
static inline void     z8_diag_set_enabled(uint32_t enabled) { (void)enabled; }
static inline uint32_t z8_diag_is_enabled(void) { return 0u; }
static inline uint32_t z8_diag_heal_need_lv(void) { return 0u; }
static inline uint32_t z8_diag_no_heal_req(void) { return 0u; }
static inline void     z8_diag_set_no_heal_req(uint32_t v) { (void)v; }
static inline void     z8_diag_breadcrumb(uint32_t lane, uint32_t stage, uint32_t arg0) {
    (void)lane; (void)stage; (void)arg0;
}
static inline void     z8_diag_cpu2_heartbeat(uint32_t stage, uint32_t arg0, uint64_t now_us) {
    (void)stage; (void)arg0; (void)now_us;
}
static inline void     z8_diag_pb_check_cpu2_stall(uint64_t now_us) { (void)now_us; }
static inline void     z8_diag_last_op_begin(char active_drv, uint32_t op_id, uint32_t stage,
                                             uint32_t arg0, uint32_t arg1, uint64_t now_us) {
    (void)active_drv; (void)op_id; (void)stage; (void)arg0; (void)arg1; (void)now_us;
}
static inline void     z8_diag_last_op_end(char active_drv, uint32_t op_id, uint64_t now_us) {
    (void)active_drv; (void)op_id; (void)now_us;
}
static inline void     z8_diag_record_shoot_det(uint32_t req_seq, uint32_t npu_n, uint32_t cpu_n,
                                                uint32_t filtered_fp_n, uint32_t tier,
                                                const void *boxes, uint32_t box_cnt) {
    (void)req_seq; (void)npu_n; (void)cpu_n; (void)filtered_fp_n;
    (void)tier; (void)boxes; (void)box_cnt;
}
static inline void     z8_diag_on_dir_err_det(uint32_t req_seq, uint32_t err, uint32_t sub_reason,
                                              uint32_t det_cnt, uint32_t img_w, uint32_t img_h,
                                              uint32_t orient, uint32_t tier,
                                              const void *latched_box, const void *boxes, uint32_t box_cnt) {
    (void)req_seq; (void)err; (void)sub_reason; (void)det_cnt; (void)img_w; (void)img_h;
    (void)orient; (void)tier; (void)latched_box; (void)boxes; (void)box_cnt;
}
static inline void     z8_diag_on_pbf_fail_det(uint32_t req_seq, uint32_t err, uint32_t sub_reason,
                                               const void *pbf_diag48, uint32_t img_w, uint32_t img_h,
                                               const void *boxes, uint32_t box_cnt,
                                               uint32_t extra0, uint32_t extra1, int trigger_flush) {
    (void)req_seq; (void)err; (void)sub_reason; (void)pbf_diag48; (void)img_w; (void)img_h;
    (void)boxes; (void)box_cnt; (void)extra0; (void)extra1; (void)trigger_flush;
}
static inline void     z8_diag_ev(uint16_t id, uint16_t arg16, uint32_t a, uint32_t b, uint32_t c) {
    (void)id; (void)arg16; (void)a; (void)b; (void)c;
}
static inline void     z8_diag_ev_ex(uint16_t id, uint16_t arg16, uint16_t flags,
                                     uint32_t a, uint32_t b, uint32_t c,
                                     uint32_t d, uint32_t e, uint32_t f,
                                     uint32_t g, uint32_t h) {
    (void)id; (void)arg16; (void)flags; (void)a; (void)b; (void)c;
    (void)d; (void)e; (void)f; (void)g; (void)h;
}
static inline void     z8_diag_warn(uint16_t id, uint16_t arg16, uint32_t a, uint32_t b, uint32_t c) {
    (void)id; (void)arg16; (void)a; (void)b; (void)c;
}
static inline void     z8_diag_err(uint16_t id, uint16_t err_code, uint32_t subcode,
                                   const void *detail, uint32_t bytes) {
    (void)id; (void)err_code; (void)subcode; (void)detail; (void)bytes;
}
static inline void     z8_diag_err_ex(uint16_t id, uint16_t err_code, uint32_t subcode,
                                      const void *detail, uint32_t bytes, int trigger_flush) {
    (void)id; (void)err_code; (void)subcode; (void)detail; (void)bytes; (void)trigger_flush;
}
static inline void     z8_diag_enr_incident(uint16_t ev_id, uint32_t req_seq, uint32_t err_code,
                                            uint32_t subcode, const void *pbf_diag48,
                                            uint32_t extra0, uint32_t extra1, int trigger_flush) {
    (void)ev_id; (void)req_seq; (void)err_code; (void)subcode;
    (void)pbf_diag48; (void)extra0; (void)extra1; (void)trigger_flush;
}
static inline void     z8_diag_ev_enr_start(uint32_t src, uint32_t target, uint32_t req_seq) {
    (void)src; (void)target; (void)req_seq;
}
static inline void     z8_diag_ev_enr_detect(uint32_t src, uint32_t req_seq,
                                             uint32_t w, uint32_t h, uint32_t decode_ms,
                                             uint32_t npu_n, uint32_t cpu_n,
                                             const void *boxes_xywh, uint32_t latch_pack) {
    (void)src; (void)req_seq; (void)w; (void)h; (void)decode_ms;
    (void)npu_n; (void)cpu_n; (void)boxes_xywh; (void)latch_pack;
}
static inline void     z8_diag_on_enr_wait(uint32_t req_seq, uint32_t elapsed_ms, int is_timeout) {
    (void)req_seq; (void)elapsed_ms; (void)is_timeout;
}
static inline void     z8_diag_ev_ldr_rollback(uint32_t need_rb, uint32_t packed_slots, uint32_t rb_total) {
    (void)need_rb; (void)packed_slots; (void)rb_total;
}
static inline void     z8_diag_on_dir_err(uint32_t req_seq, uint32_t err, uint32_t det_cnt) {
    (void)req_seq; (void)err; (void)det_cnt;
}
static inline void     z8_diag_on_pbf_origin(uint32_t req_seq, uint32_t err, const void *pbf_diag48,
                                             uint32_t job, uint32_t screening) {
    (void)req_seq; (void)err; (void)pbf_diag48; (void)job; (void)screening;
}
static inline void     z8_diag_request_manual_export(void) {}
static inline void     z8_diag_on_standby_resume(void) {}
static inline void     z8_diag_pre_shutdown_flush(void) {}
static inline void     z8_diag_pre_shutdown_flush_budget(uint64_t start_us) { (void)start_us; }
static inline int      z8_diag_format_shortcode(char *out, uint32_t cap, uint64_t now_us) {
    (void)now_us;
    if (out && cap) out[0] = '\0';
    return 0;
}
static inline uint32_t z8_diag_ui_refresh_token(uint64_t now_us) { (void)now_us; return 0u; }
static inline void     z8_diag_on_boot_card_ready(char active_drv, uint64_t now_us) {
    (void)active_drv; (void)now_us;
}
static inline void     z8_diag_worker_tick(char active_drv, uint64_t now_us) {
    (void)active_drv; (void)now_us;
}
static inline int      z8_diag_va_allowed(uint64_t va, uint32_t len) { (void)va; (void)len; return 0; }
static inline uint32_t z8_diag_snapshot_eva(Z8DiagEvA *out_rows, uint32_t max_rows) {
    (void)out_rows; (void)max_rows; return 0u;
}
static inline uint32_t z8_diag_snapshot_evb(Z8DiagEvB *out_rows, uint32_t max_rows) {
    (void)out_rows; (void)max_rows; return 0u;
}
static inline void     z8_diag_set_photo_replay(uint32_t enabled) { (void)enabled; }
static inline uint32_t z8_diag_photo_replay_enabled(void) { return 0u; }
static inline int      z8_diag_init_photo_heap(void) { return 0; }
static inline void     z8_diag_on_photo_press(void) {}
static inline void     z8_diag_on_photo_resize(uint32_t quality, uint32_t container,
                                               const void *fs_cfg_opt, int fs_active, int want_lut) {
    (void)quality; (void)container; (void)fs_cfg_opt; (void)fs_active; (void)want_lut;
}
static inline void     z8_diag_on_photo_file_open(const void *file) { (void)file; }
static inline void     z8_diag_on_photo_file_open_ex(uint32_t file_id, const char *path,
                                                     uint32_t path_len, uint64_t now_us) {
    (void)file_id; (void)path; (void)path_len; (void)now_us;
}
static inline void     z8_diag_on_photo_dcf_activity(void) {}
static inline void     z8_diag_on_photo_mp02_attached(uint32_t file_id, const char *path) {
    (void)file_id; (void)path;
}
static inline uint32_t z8_diag_photo_merge_now(uint64_t now_us) { (void)now_us; return 0u; }
static inline uint32_t z8_diag_photo_flush_now(char active_drv, uint64_t now_us) {
    (void)active_drv; (void)now_us; return 0u;
}
static inline void     z8_diag_fill_phrp_tlv(Z8DiagTlvPhrp *out) { (void)out; }
#else

/* Direct accessor to ZDG1 anchor (returns host mock anchor under Z8_DIAG_HOST_TEST) */
Z8_DIAG_SEC_HOT volatile Z8DiagAnchor *z8_diag_anchor(void);
Z8_DIAG_SEC_HOT uint64_t z8_diag_now_us(void);

/* Idempotent early boot init (zero heap, zero card I/O; safe from any core) */
Z8_DIAG_SEC_HOT void z8_diag_init_early(void);

/* Allocate 48 KiB heap once (EVA 16 KiB + EVB 16 KiB + 64B-aligned I/O 16 KiB),
 * drain early_ring into EVA, and publish heap_ready=1. Dormant under SAFE.FLAG.
 * Returns 1 if ready, 0 if dormant or heap alloc failed. */
Z8_DIAG_SEC_HOT int z8_diag_init_heap(void);

/* Runtime enable/disable toggle (Menu: Z8 Extensions -> Diagnostics & Status) */
Z8_DIAG_SEC_HOT void z8_diag_set_enabled(uint32_t enabled);
Z8_DIAG_SEC_HOT uint32_t z8_diag_is_enabled(void);
Z8_DIAG_SEC_HOT uint32_t z8_diag_heal_need_lv(void);
Z8_DIAG_SEC_HOT uint32_t z8_diag_no_heal_req(void);
Z8_DIAG_SEC_HOT void     z8_diag_set_no_heal_req(uint32_t v);

/* 6-lane lock-free breadcrumb + CPU2 heartbeat + PB cross-thread CPU2 stall watchdog */
Z8_DIAG_SEC_HOT  void z8_diag_breadcrumb(uint32_t lane, uint32_t stage, uint32_t arg0);
Z8_DIAG_SEC_HOT  void z8_diag_cpu2_heartbeat(uint32_t stage, uint32_t arg0, uint64_t now_us);
Z8_DIAG_SEC_EXT3 void z8_diag_pb_check_cpu2_stall(uint64_t now_us);

/* Pre-operation hard-freeze checkpoint FWEXT\DIAG\LAST_OP.BIN (64 B) */
Z8_DIAG_SEC_EXT3 void z8_diag_last_op_begin(char active_drv, uint32_t op_id, uint32_t stage,
                                            uint32_t arg0, uint32_t arg1, uint64_t now_us);
Z8_DIAG_SEC_EXT3 void z8_diag_last_op_end(char active_drv, uint32_t op_id, uint64_t now_us);

/* Phase 1.1 full 22-code PBF_* detection-box snapshot helpers ('MFBX') */
Z8_DIAG_SEC_EXT3 void z8_diag_record_shoot_det(uint32_t req_seq, uint32_t npu_n, uint32_t cpu_n,
                                               uint32_t filtered_fp_n, uint32_t tier,
                                               const void *boxes, uint32_t box_cnt);
Z8_DIAG_SEC_EXT3 void z8_diag_on_dir_err_det(uint32_t req_seq, uint32_t err, uint32_t sub_reason,
                                             uint32_t det_cnt, uint32_t img_w, uint32_t img_h,
                                             uint32_t orient, uint32_t tier,
                                             const void *latched_box, const void *boxes, uint32_t box_cnt);
Z8_DIAG_SEC_EXT3 void z8_diag_on_pbf_fail_det(uint32_t req_seq, uint32_t err, uint32_t sub_reason,
                                              const void *pbf_diag48, uint32_t img_w, uint32_t img_h,
                                              const void *boxes, uint32_t box_cnt,
                                              uint32_t extra0, uint32_t extra1, int trigger_flush);

/* Lock-free non-spinning event writers (0 spins, 0 Split-LL/SC, drops counted) */
Z8_DIAG_SEC_HOT void z8_diag_ev(uint16_t id, uint16_t arg16, uint32_t a, uint32_t b, uint32_t c);
Z8_DIAG_SEC_HOT void z8_diag_ev_ex(uint16_t id, uint16_t arg16, uint16_t flags,
                                   uint32_t a, uint32_t b, uint32_t c,
                                   uint32_t d, uint32_t e, uint32_t f,
                                   uint32_t g, uint32_t h);
Z8_DIAG_SEC_HOT void z8_diag_warn(uint16_t id, uint16_t arg16, uint32_t a, uint32_t b, uint32_t c);

/* Lock-free error writers with 5-second dedup (§4.1, §5.3):
 * - z8_diag_err() always triggers CPU2 ERR_0..7.BIN flush + UI short-code update.
 * - z8_diag_err_ex(..., trigger_flush=0) records EVB detail only (for ENR_ORIGIN). */
Z8_DIAG_SEC_HOT void z8_diag_err(uint16_t id, uint16_t err_code, uint32_t subcode,
                                 const void *detail, uint32_t bytes);
Z8_DIAG_SEC_HOT void z8_diag_err_ex(uint16_t id, uint16_t err_code, uint32_t subcode,
                                    const void *detail, uint32_t bytes, int trigger_flush);

/* Compact Phase 1 registration & loader event helpers (live in diag banks; 0 caller bloat) */
Z8_DIAG_SEC_HOT  void z8_diag_enr_incident(uint16_t ev_id, uint32_t req_seq, uint32_t err_code,
                                           uint32_t subcode, const void *pbf_diag48,
                                           uint32_t extra0, uint32_t extra1, int trigger_flush);
Z8_DIAG_SEC_EXT4 void z8_diag_ev_enr_start(uint32_t src, uint32_t target, uint32_t req_seq);
Z8_DIAG_SEC_EXT4 void z8_diag_ev_enr_detect(uint32_t src, uint32_t req_seq,
                                            uint32_t w, uint32_t h, uint32_t decode_ms,
                                            uint32_t npu_n, uint32_t cpu_n,
                                            const void *boxes_xywh, uint32_t latch_pack);
Z8_DIAG_SEC_EXT4 void z8_diag_on_enr_wait(uint32_t req_seq, uint32_t elapsed_ms, int is_timeout);
Z8_DIAG_SEC_EXT4 void z8_diag_ev_ldr_rollback(uint32_t need_rb, uint32_t packed_slots, uint32_t rb_total);
Z8_DIAG_SEC_HOT  void z8_diag_on_dir_err(uint32_t req_seq, uint32_t err, uint32_t det_cnt);
Z8_DIAG_SEC_HOT  void z8_diag_on_pbf_origin(uint32_t req_seq, uint32_t err, const void *pbf_diag48,
                                            uint32_t job, uint32_t screening);

/* Request explicit menu "Export Now" dump on CPU2 */
Z8_DIAG_SEC_HOT void z8_diag_request_manual_export(void);

/* Standby wakeup hook (zero card I/O; increments warm_resume_count & emits event) */
Z8_DIAG_SEC_HOT void z8_diag_on_standby_resume(void);

/* Normal shutdown pre-quiesce flush hook (called from live_ui.c ev=7 BEFORE quiesce;
 * combined C64 + diag wait bounded <= 150 ms). */
Z8_DIAG_SEC_HOT void z8_diag_pre_shutdown_flush(void);
Z8_DIAG_SEC_HOT void z8_diag_pre_shutdown_flush_budget(uint64_t start_us);

/* Pure-ASCII short-code formatter & read-only UI refresh token (§4.7) */
Z8_DIAG_SEC_HOT int      z8_diag_format_shortcode(char *out, uint32_t cap, uint64_t now_us);
Z8_DIAG_SEC_HOT uint32_t z8_diag_ui_refresh_token(uint64_t now_us);

/* CPU2 boot card-ready hook (§4.3 SESS_0/1 classify + OPEN write, §4.4 .TMP recovery) */
Z8_DIAG_SEC_IO void z8_diag_on_boot_card_ready(char active_drv, uint64_t now_us);

/* CPU2 cooperative worker tick (called at top of flush_dirty_saves & periodic step):
 * handles ERR_0..7.BIN flush, §5.4 post-save heal, 60 s idle warn dump,
 * 1 Hz module error-delta polling (§6), and 5 s non-idle STALL detection (§4.5). */
Z8_DIAG_SEC_POLL void z8_diag_worker_tick(char active_drv, uint64_t now_us);

/* Whitelist privacy validator (returns 1 iff [va, va+len) is strictly allowed) */
Z8_DIAG_SEC_POLL int z8_diag_va_allowed(uint64_t va, uint32_t len);

/* Read-only snapshot helpers (usable on camera and host tests) */
Z8_DIAG_SEC_POLL uint32_t z8_diag_snapshot_eva(Z8DiagEvA *out_rows, uint32_t max_rows);
Z8_DIAG_SEC_POLL uint32_t z8_diag_snapshot_evb(Z8DiagEvB *out_rows, uint32_t max_rows);

/* Phase 2 Photo-Linked AF Trajectory & Recipe Replay API (Phase 2 Photo-Linked AF Replay) */
void     z8_diag_set_photo_replay(uint32_t enabled);
uint32_t z8_diag_photo_replay_enabled(void);
int      z8_diag_init_photo_heap(void);
void     z8_diag_fill_phrp_tlv(Z8DiagTlvPhrp *out);
void     z8_diag_on_photo_press(void);
void     z8_diag_on_photo_resize(uint32_t quality, uint32_t container,
                                 const void *fs_cfg_opt, int fs_active, int want_lut);
void     z8_diag_on_photo_mp02_attached(uint32_t file_id, const char *path);
void     z8_diag_on_photo_file_open(const void *file);
void     z8_diag_on_photo_file_open_ex(uint32_t file_id, const char *path,
                                       uint32_t path_len, uint64_t now_us);
void     z8_diag_on_photo_dcf_activity(void);
uint32_t z8_diag_photo_merge_now(uint64_t now_us);
uint32_t z8_diag_photo_flush_now(char active_drv, uint64_t now_us);

#endif /* Z8_DIAG_STUB_NOOP */

/* ============================================================================
 * 6. Host Sanitizer Test Hooks (ONLY under Z8_DIAG_HOST_TEST)
 * ============================================================================ */

#ifdef Z8_DIAG_HOST_TEST
typedef struct z8_diag_host_ops {
    void     *ctx;
    uint64_t (*now_us)(void *ctx);
    uint16_t (*read_core)(void *ctx);
    char     (*active_drive)(void *ctx);
    uint32_t (*read_build_id)(void *ctx);
    void    *(*heap_alloc)(void *ctx, uint32_t bytes);
    void     (*heap_free)(void *ctx, void *ptr);
    void     (*dly_ms)(void *ctx, uint32_t ms);
    void     (*requeue_face_models)(void *ctx, char drv);
    uint32_t (*card_mkdir)(void *ctx, const char *path);
    int32_t  (*card_open)(void *ctx, const char *path, uint32_t flags, uint32_t mode);
    uint32_t (*card_read)(void *ctx, int32_t fd, void *buf, uint32_t bytes, uint32_t *got);
    uint32_t (*card_write)(void *ctx, int32_t fd, const void *buf, uint32_t bytes, uint32_t *done);
    uint32_t (*card_close)(void *ctx, int32_t fd);
    uint32_t (*card_remove)(void *ctx, const char *path);
    uint32_t (*card_rename)(void *ctx, const char *from, const char *to);

    /* Mock DRAM blocks (NULL -> treated as absent/zero) */
    Z8DiagAnchor *anchor;
    void *nf_ctrl;          /* Z8NfControlState (112 B)           */
    void *csl1;             /* cardslot CSL1 (80 B)               */
    void *stby_words;       /* 7 x uint32_t (28 B: 0xB050..0xB06B)*/
    void *hub;              /* Z8AiHubState (1024 B)              */
    void *ext_slots;        /* Z8AiExtSlotsState (256 B)          */
    void *rg45;             /* Z8AiResGuardState (256 B)          */
    void *ldr_meta;         /* Z8AiLoaderStageMeta (64 B)         */
    void *c2v1;             /* Z8C2VideoState (64 B)              */
    void *c2l3;             /* Z8Core2LoaderExtTelem (256 B)      */
    void *p0ux;             /* Z8FaceP0UxMbox (256 B)             */
    void *p0dc;             /* Z8P0DcfCapMbox (256 B)             */
    void *afb1;             /* Z8AfB1State (256 B)                */
    void *bhaf;             /* z8_bhaf_state_t (512 B)            */
    void *hda1;             /* Z8HdfAsyncTelem (256 B)            */
    void *fpt1;             /* Z8PhotoPerfTelem (256 B)           */
    void *sq_state;         /* Z8SqRuntimeState (216 B)           */
    void *fp_state;         /* z8_faceprio_state_t (256 B)        */
    void *ai_ui;            /* Z8AiUiState (512 B, config only!)  */
    void *slot3_telem;      /* uint32_t[8] (32 B)                 */
    void *fx_ring;          /* FxZ8FlightRecord[64] (2048 B)      */
    uint64_t *fx_head;      /* uint64_t*                          */
    void *fx_hb;            /* FxZ8Heartbeat[8] (256 B)           */
    void *fx_wd;            /* FxZ8WatchdogStatus (32 B)          */
    void *live_rt;          /* struct live_runtime*               */
    uint32_t *c2_state_ptr;
    uint8_t  *c2_fw2_ptr;
    uint8_t  *c2_fault_ptr;
    uint32_t *c2_mb_ptr;    /* uint32_t[4]                        */
    uint32_t *photo_vid_ptr;
    uint32_t *subj_photo_ptr;
    uint32_t *subj_video_ptr;
    uint32_t *af_area_ptr;

    /* Phase 1.1 optional host hooks (NULL -> safe defaults / fallback to card_open) */
    int32_t  (*card_phys_open)(void *ctx, const char *path, uint32_t flags, uint32_t mode);
    int      (*card_phys_dir_exists)(void *ctx, const char *path);
    void     (*ecfg_fill)(void *ctx, Z8DiagTlvEcfg *out);
    void     (*flight_write_crash)(void *ctx, const char *reason);
    uint32_t *phys_reg_a_ptr;
    uint32_t *phys_reg_b_ptr;
    void     *fpf2;              /* Z8FpF2State (64 B) */
    uint32_t *focus_mode_ptr;
    uint32_t *pic_review_ptr;
    uint32_t *c64_photo_pc_ptr;
    uint32_t *c64_video_pc_ptr;
    uint8_t  *af_in_focus_ptr;
    uint32_t *usb_conn_ptr;
    uint32_t *standby_kept_ptr;
    uint32_t *pb_io_inflight_ptr;

    /* Phase 2 optional host hooks (NULL -> safe defaults) */
    uint32_t (*card_seek)(void *ctx, int32_t fd, int64_t off, uint32_t whence, uint64_t *pos_out);
    void     (*read_keymgr)(void *ctx, uint32_t words[11]);
    void     *aft1_ring;         /* z8_aft1_ring_t* (16,640 B)           */
    void     *l2t1_ring;         /* z8_l2_ring_trace_t* (23,808 B)       */
    uint32_t *slot13_loaded_ptr; /* 0 = Slot 13 unused, 1 = PCNNP770     */
    void     *pvtr;              /* V71r7PvTelem* (128 B 'PVTR')         */
    void     *asy1;              /* z8_async_af_telem_t* (256 B 'ASY1')  */
    void     *m1b1;              /* Z8M1U384ArmState* (1024 B 'M1B1')    */
    void     *ahd1;              /* z8_ahd1_ring_t* (2112 B 'AHD1')      */
    void     *fc2z;              /* FC2Z state* (512 B 'FC2Z')           */
    void     *ac2z;              /* z8_ac2z_state_t* (512 B 'AC2Z')      */
    void     *zrb1;              /* Z8RouteBState* (128 B 'ZRB1')        */
    void     *zsp1;              /* z8_subject_policy_state_t* (384 B)   */
    void     *cvt1;              /* Z8CvThreshState* (1024 B 'CVT1')     */
    void     *b1l4_mbox;         /* z8_b1_l4_sync_mbox_t* (32 B 'B1L4')  */
    void     *b1l4_telem;        /* z8_b1_l4_sync_telem_t* (16 B)        */
    void     *osb1;              /* z8_osd_bias_state_t* (64 B 'OSB1')   */
    void     *pln1;              /* z8_b1_plane_stab_t* (64 B 'PLN1')    */
    /* Optional Phase 2 host-test DCF burst-active hook (mirrors bare-metal live_dcf_burst_active) */
    int      (*dcf_burst_active)(void *ctx, uint64_t now_us, uint32_t quiet_ms);
} Z8DiagHostOps;

void z8_diag_set_host_ops(const Z8DiagHostOps *ops);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_DIAG_D1_H */
