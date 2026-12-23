/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71 / Track 3 AutoHD-480-30Hz) ARM64 EL1 — Unified NeuPro-S Core 2
 * Safe Loader, Active 30 Hz Progression Engine & Lossless Stock Slot 31/32 Recovery.
 *   - Primary control/IPC block:  'M1B1' @ 0x0A1171E400 (exact 1,024 B)
 *   - Extended telemetry sidecar: 'C2L3' @ 0x0A1171FE00 (exact 256 B, disjoint from P0A0/P0DC/FPF2/P0BD)
 *
 * Track 3 Rehabilitation Fixes (derived cleanly from j8_nfp_hil):
 *   1. G05 25.4% Fake-Tear Fix: Replaces the immediate `break` on transient odd
 *      Layer 0 seqlock in `m1_prepare_hd_mode3_input` with bounded micro-settle
 *      wait + `continue` retries (<= 5.0 ms cap, accurate `l0_strip_retry_cnt`).
 *   2. Active 30 Hz Progression + Zero RG45 Collision: Adds `z8_m1_u384_active_tick`
 *      and `z8_m1_u384_active_is_armed` for the 30 Hz CPU1 worker loop, sharing
 *      `Z8_AI_OWN_C2_M1` and `st->req/resp` with async stock `pb_m1_on_submit`
 *      (Slot 31/32) via a Zero-LL/SC 2-participant Lamport Bakery handoff lock
 *      in `C2L3.reserved[]`. Stock Slot 31/32 coalesces into 0.21 ms cached PINGs
 *      while active 30 Hz drives full 480x320 M1U480_V3 at >= 28.0-30.0 Hz with
 *      0 RG45 quarantine collisions and 0 overlap errors.
 *   3. Lossless Scheme A Slot 29 Recovery at ANY Point: Guarantees that on
 *      `stage=0`, exiting Auto mode (Auto->People/Birds/Off), or `SAFE.FLAG`
 *      at any mid-cycle state, Scheme A restores 100% of Vehicle QDATA
 *      (CRC32 0xFD956B23), Animal QDATA (CRC32 0xF956EE21), and all 6 stock
 *      NeuPro-S registries via ROM copy + chunked FW_CLEAN + g_cdnn_inited=0 +
 *      recovery Slot 29 (even when stock Slot 31/32 stops firing on mode exit).
 *
 * Bare-metal AArch64 Purity:
 *   - Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align)
 *   - ZERO FP / ZERO SIMD / ZERO LL-SC / ZERO LSE / ZERO writable .data/.bss
 */
#ifndef Z8_M1_U384_ARM64_H
#define Z8_M1_U384_ARM64_H

#include <stddef.h>
#include <stdint.h>
#include "z8_m1_u384_slot36_abi.h"
#include "z8_af_photo_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed Boot-Zeroed Static DRAM Addresses & ABI Constants
 * ============================================================================ */

#define Z8_M1_ARM_STATE_VA        UINT64_C(0x0A1171E400) /* Exact 1,024 B (..0x0A1171E7FF) */
#define Z8_M1_ARM_MAGIC           0x3142314Du            /* 'M1B1' */
#define Z8_M1_ARM_VERSION         3u                     /* v3: Unified Core 2 Loader + Lossless Restore */

#define Z8_C2_EXT_TELEM_VA        Z8_NF_C2L3_STATE_VA
#define Z8_C2_EXT_MAGIC           0x334C3243u            /* 'C2L3' */
#define Z8_C2_EXT_VERSION         3u

/* Stock Z8 C 3.11 hardware / ROM constants (verified via static disassembly) */
#define Z8_M1_CORE2_MGR_VA        UINT64_C(0x0A03BD1DE8) /* Core 2 manager struct M */
#define Z8_M1_DSP_POOL_PTR_VA     UINT64_C(0x0A02E803E0) /* uint64_t dsp_pool_base  */
#define Z8_M1_QDATA_SLOT31_32_OFF UINT64_C(0x00C70000)   /* 3,735,552 B contiguous  */
#define Z8_M1_QDATA_BUDGET_BYTES  3735552u
#define Z8_M1_HDR_BYTES           1024u
#define Z8_M1_BUNDLE_MAGIC        0x3355314Du            /* 'M1U3' (M1U384.BIN / unified v1..5) */
#define Z8_C2_BUNDLE_MAGIC        0x55324342u            /* 'BC2U' (single-subject Core 2 bundle) */
#define Z8_C2_REQ_KIND_BC2U       2u                     /* request kind of a 'BC2U' bundle */
#define Z8_M1_NEUPRO_MAGIC        0x5AA5A55Au
#define Z8_M1_NUM_REGS            5u
#define Z8_C2_BIRD_NUM_REGS       6u

/* Factory ROM QDATA & Core 2 ELF#2 state addresses (verified from 0x40C91F3C & 0x41D159A0) */
#define Z8_C2_ROM_VEH_QDATA_VA    UINT64_C(0x41D10E30)   /* Vehicle Slot 32 QDATA in RO .rodata */
#define Z8_C2_ROM_ANI_QDATA_VA    UINT64_C(0x41E0F7E0)   /* Animal  Slot 31 QDATA in RO .rodata */
#define Z8_C2_STOCK_VEH_OFF       UINT64_C(0x00C70000)   /* dsp_pool + 0xC70000 */
#define Z8_C2_STOCK_ANI_OFF       UINT64_C(0x00DF0000)   /* dsp_pool + 0xDF0000 */
#define Z8_C2_STOCK_VEH_BYTES     1042864u               /* 0x0FE9B0 */
#define Z8_C2_STOCK_ANI_BYTES     1083248u               /* 0x108770 */
#define Z8_C2_STOCK_VEH_CRC32     0xFD956B23u            /* IEEE CRC32 of stock ROM Vehicle QDATA */
#define Z8_C2_STOCK_ANI_CRC32     0xF956EE21u            /* IEEE CRC32 of stock ROM Animal  QDATA */
#define Z8_C2_ELF2_CDNN_INIT_OFF  UINT64_C(0x009F0004)   /* dsp_pool + 0x9F0004 == XM6 0x421F0004 */
#define Z8_C2_SLOT29_MAGIC_SIZE   0x00010800u            /* in_param[0] expected by 0x41D159A0    */
#define Z8_C2_GPRIVATE_MIN_BYTES  0x00384D00u            /* in_param[+0x40] minimum workbuf size  */

/* ROM-verified stock NeuPro-S registry offsets inside Vehicle & Animal QDATA */
#define Z8_C2_VEH_REG0_OFF        0x00003100u
#define Z8_C2_VEH_REG1_OFF        0x000414C0u
#define Z8_C2_VEH_REG2_OFF        0x000C4700u
#define Z8_C2_ANI_REG0_OFF        0x000033C0u
#define Z8_C2_ANI_REG1_OFF        0x00041780u
#define Z8_C2_ANI_REG2_OFF        0x000C4E00u

/* Subject detection mode source (CVT1 + 0x50, Nikon SettingDB 0..7) */
#define Z8_C2_CVT_STATE_VA        UINT64_C(0x0A1171D800)
#define Z8_C2_CVT_MAGIC           0x31545643u            /* 'CVT1' */
#define Z8_C2_SUBJ_OFF            0u
#define Z8_C2_SUBJ_AUTO           1u
#define Z8_C2_SUBJ_PEOPLE         2u
#define Z8_C2_SUBJ_ANIMAL         3u
#define Z8_C2_SUBJ_VEHICLE        4u
#define Z8_C2_SUBJ_BIRDS          5u
#define Z8_C2_SUBJ_AIRPLANES      6u
#define Z8_C2_SUBJ_TRAINS         7u
#define Z8_C2_SUBJ_UNKNOWN        0xFFu

/* Diagnostic stage values (from \FWEXT\M1DIAG.REQ or \FWEXT\C2MODEL.REQ) */
#define Z8_M1_STAGE_OFF           0u
#define Z8_M1_STAGE_READ_CRC      1u
#define Z8_M1_STAGE_IOMMU         2u
#define Z8_M1_STAGE_PING          3u
#define Z8_M1_STAGE_INFER         4u

/* Diagnostic flags (diag_flags) */
#define Z8_M1_DFLAG_CONTINUOUS    (1u << 0) /* Stage 4: stay active if frame 1 rc == 0 */
#define Z8_M1_DFLAG_MODE_A        (1u << 1) /* Stage 4 continuous: Mode A alt fallback */
#define Z8_M1_DFLAG_NO_RESTORE    (1u << 2) /* Disable Scheme A restore (force legacy PING bypass) */
#define Z8_M1_DFLAG_NO_MODE_GUARD (1u << 3) /* Disable subject-mode exit guard */
#define Z8_M1_DFLAG_MULTI_MODEL   (1u << 4) /* model=auto: Auto->M1U384 */

/* Request parse telemetry flags (req_parse_flags) */
#define Z8_M1_RPARSE_FOUND        (1u << 0) /* M1DIAG.REQ or C2MODEL.REQ opened */
#define Z8_M1_RPARSE_VALID        (1u << 1) /* valid stage=1..4 parsed */
#define Z8_M1_RPARSE_SAFE_FLAG    (1u << 2) /* SAFE.FLAG detected */
#define Z8_M1_RPARSE_C2MODEL_REQ  (1u << 3) /* Loaded from C2MODEL.REQ */
#define Z8_M1_RPARSE_MENU_DRIVEN  (1u << 4) /* Armed from native Page 0x5D5 Core 2 HD menu */
#define Z8_M1_RPARSE_EPOCH_SHIFT  24u       /* [31:24] last-seen menu epoch */

/* Core 2 exclusive model IDs (Slot 36) */
#define Z8_C2_MODEL_NONE          0u
#define Z8_C2_MODEL_M1U384        1u /* \FWEXT\M1U384.BIN / M1U480.BIN (Auto / Animal / Vehicle) */
#define Z8_C2_MODEL_BIRD          2u /* \FWEXT\BIRDEXAM.BIN (modules/bird-af, started part by part in Slot 35) */
#define Z8_C2_MODEL_FACE_C2       3u /* \FWEXT\FACE_C2.BIN (People Core2)                        */

/* Model selection policy (from model=m1|auto|face in .REQ) */
#define Z8_C2_CFG_MODEL_M1        0u
/* id 1 is reserved */
#define Z8_C2_CFG_MODEL_AUTO      2u
#define Z8_C2_CFG_MODEL_FACE      3u

/* Stock QDATA + Slot 29 restore state machine */
#define Z8_M1_RESTORE_IDLE            0u
#define Z8_M1_RESTORE_PENDING         1u
#define Z8_M1_RESTORE_COPY_DONE       2u /* ROM QDATA copied & verified; awaiting Slot 29 */
#define Z8_M1_RESTORE_SLOT29_INFLIGHT 3u /* Recovery Slot 29 currently executing on Core 2 */
#define Z8_M1_RESTORE_OK              4u /* Stock Slot 31/32 cleanly restored & active     */
#define Z8_M1_RESTORE_FAILED          5u /* Fail-closed: staying in safe 0-box PING bypass */

/* Restore error codes (restore_err) */
#define Z8_M1_RERR_OK             0u
#define Z8_M1_RERR_BAD_POOL       1u
#define Z8_M1_RERR_NO_ROM_SRC     2u
#define Z8_M1_RERR_BAD_ROM_HDR    3u
#define Z8_M1_RERR_VEH_CRC        4u
#define Z8_M1_RERR_ANI_CRC        5u
#define Z8_M1_RERR_REG_VERIFY     6u
#define Z8_M1_RERR_BAD_S29_PARAM  7u
#define Z8_M1_RERR_SLOT29_FAIL    8u
#define Z8_M1_RERR_DISABLED       9u

/* Restore trigger reasons (last_restore_reason) */
#define Z8_M1_RREASON_NONE          0u
#define Z8_M1_RREASON_ONESHOT_DONE  1u
#define Z8_M1_RREASON_CONSEC_ERR    2u
#define Z8_M1_RREASON_COMMIT_ERR    3u
#define Z8_M1_RREASON_IMG_IOMMU_ERR 4u
#define Z8_M1_RREASON_MODE_EXIT     5u
#define Z8_M1_RREASON_MODEL_SWITCH  6u
#define Z8_M1_RREASON_SAFE_BYPASS   7u
#define Z8_M1_RREASON_MANUAL_DISARM 8u

/* Loader / diagnostic error codes */
#define Z8_M1_LERR_OK             0u
#define Z8_M1_LERR_SAFE_FLAG      1u
#define Z8_M1_LERR_ABSENT         2u
#define Z8_M1_LERR_BAD_POOL       3u
#define Z8_M1_LERR_NO_BOUNCE      4u
#define Z8_M1_LERR_READ_IO        5u
#define Z8_M1_LERR_BAD_HDR        6u
#define Z8_M1_LERR_HDR_CRC        7u
#define Z8_M1_LERR_PAYLOAD_CRC    8u
#define Z8_M1_LERR_REG_MAGIC      9u
#define Z8_M1_LERR_IOMMU          10u
#define Z8_M1_LERR_DIAG_OFF       11u /* M1DIAG.REQ absent or stage=0 -> default-off */
#define Z8_M1_LERR_BAD_REQ        12u /* M1DIAG.REQ invalid / missing stage=1..4 */
#define Z8_M1_LERR_BAD_IMG_IOMMU  13u /* input image buffer failed IOMMU map */
#define Z8_M1_LERR_BAD_RESP       14u /* Slot 36 response magic mismatch */
#define Z8_M1_LERR_BUSY_SKIP      15u /* Loader quiescing or Core 2 M1 quarantined */
#define Z8_M1_LERR_STALE_SEQ      16u /* Slot 36 resp seq or model_epoch mismatch */
#define Z8_M1_LERR_MODE_MISMATCH  17u /* Current subject mode does not match selected model */
#define Z8_M1_LERR_RESTORE_FAIL   18u /* Stock QDATA / Slot 29 restore failed (fail-closed) */

/* C2L3 reserved[16] slot assignments (zero ABI breakage, zero .data/.bss) */
#define Z8_C2_RES_REQ_FGEN         0u  /* Card reload epoch for M1DIAG.REQ / SAFE.FLAG */
#define Z8_C2_RES_HANDOFF_STATE    1u  /* [3:0]=owner (0=idle,1=stock,2=active), [4]=stock_wait */
#define Z8_C2_RES_STRIP_H          2u  /* AutoHD strip_h (4/8/16) */
#define Z8_C2_RES_STRIP_MEM        3u  /* AutoHD strip_mem (0=Pool0, 1=arena) */
#define Z8_C2_RES_WS_VA_LO         4u  /* Pool 0 cached workspace VA low32 */
#define Z8_C2_RES_WS_VA_HI         5u  /* Pool 0 cached workspace VA high32 */
#define Z8_C2_RES_WS_BYTES         6u  /* Pool 0 cached workspace size */
#define Z8_C2_RES_OUT_MODE         7u  /* AutoHD out_mode (0=l1, 1=direct, 2=full) */
#define Z8_C2_RES_TEAR_SKIPS       8u  /* AutoHD tear_skips mirror */
#define Z8_C2_RES_HO_ENTERING_0    9u  /* Zero-LL/SC 2-part Bakery entering[0] (stock async) */
#define Z8_C2_RES_HO_ENTERING_1   10u  /* Zero-LL/SC 2-part Bakery entering[1] (active 30Hz) */
#define Z8_C2_RES_HO_TICKET_0     11u  /* Zero-LL/SC 2-part Bakery ticket[0]   (stock async) */
#define Z8_C2_RES_HO_TICKET_1     12u  /* Zero-LL/SC 2-part Bakery ticket[1]   (active 30Hz) */
#define Z8_C2_RES_ACTIVE_TICKS_OK 13u  /* Active 30 Hz full Slot 36 frames completed */
#define Z8_C2_RES_STOCK_COALESCED 14u  /* Stock Slot 31/32 calls coalesced to 0.21ms cached PING */
#define Z8_C2_RES_HANDOFF_DEFERS  15u  /* Clean lock-ordered handoff defers (0 overlap, 0 RG45) */

/* Handoff ownership constants (in C2L3.reserved[Z8_C2_RES_HANDOFF_STATE]) */
#define Z8_M1_HO_IDLE             0u
#define Z8_M1_HO_STOCK_ASYNC      1u
#define Z8_M1_HO_ACTIVE_WORKER    2u
#define Z8_M1_HO_OWNER_MASK       0x0Fu
#define Z8_M1_HO_STOCK_WAIT_BIT   0x10u

/* Tag in Z8M1U384ModeBReq.reserved[1] for stock-coalesced active-30Hz cached PING */
#define Z8_M1_PING_TAG_ACTIVE_CACHE 0x30485A50u

/* ============================================================================
 * 2. Primary 1,024-Byte Control + IPC Block ('M1B1' @ 0x0A1171E400)
 * ============================================================================ */

typedef struct z8_m1_u384_arm_state {
    /* +0x000..+0x07F (128 B): Core ABI (backwards-compatible with v1/v2 z8_nf_probe) */
    uint32_t magic;                  /* +0x000: 'M1B1' */
    uint32_t version;                /* +0x004: 3 */
    uint32_t active;                 /* +0x008: 1 when actively dispatching Slot 36 */
    uint32_t mode_a_alt;             /* +0x00C: 0=Mode B 30 Hz, 1=Mode A alt fallback */
    uint32_t slot29_done;            /* +0x010: 1 after Slot 29 init completed */
    uint32_t load_attempted;         /* +0x014: 1 after post-Slot-29 diag attempted */
    uint32_t load_err;               /* +0x018: Z8_M1_LERR_* */
    uint32_t rt_inited;              /* +0x01C: 1 after Slot 36 initDevice+initReg ok */
    uint32_t frames_ok;              /* +0x020 */
    uint32_t frames_err;             /* +0x024 */
    uint32_t dual_mirrors;           /* +0x028: sibling parser mirror invocations */
    uint32_t safe_skips;             /* +0x02C */
    uint32_t bundle_bytes;           /* +0x030 */
    uint32_t bundle_crc32;           /* +0x034: payload_crc32 from verified header */
    uint32_t bundle_dsp_va;          /* +0x038 */
    uint32_t state_dsp_va;           /* +0x03C */
    uint32_t last_status;            /* +0x040 */
    uint32_t last_neupro_rc;         /* +0x044 */
    uint32_t last_ani_cnt;           /* +0x048 */
    uint32_t last_veh_cnt;           /* +0x04C */
    uint32_t dual_fresh;             /* +0x050: 1 when both ani+veh out_params fresh */
    uint32_t inflight_orig_slot;     /* +0x054: 31 or 32 while Slot 36 / recovery S29 in flight */
    uint32_t seq;                    /* +0x058 */
    uint32_t mode_a_cached_veh;      /* +0x05C: 1 if cached veh_boxes ready for Mode A */
    uint64_t inflight_orig_in_param; /* +0x060 */
    uint64_t inflight_orig_out_param;/* +0x068 */
    uint64_t inflight_req_va;        /* +0x070 */
    uint64_t bundle_arm_va;          /* +0x078 */

    /* +0x080..+0x0FF (128 B): 4-Stage Safe Diagnostic Telemetry & Timestamps */
    uint32_t diag_stage_req;         /* +0x080: 0=off, 1..4 from M1DIAG.REQ */
    uint32_t diag_flags;             /* +0x084: Z8_M1_DFLAG_* */
    uint32_t stage_reached;          /* +0x088: highest stage completed cleanly (0..4) */
    uint32_t stage_done;             /* +0x08C: 1 once one-shot stage disarmed */
    uint32_t last_err;               /* +0x090: last loader or runtime error code */
    uint32_t bytes_read;             /* +0x094: exact bytes read from bundle */
    uint32_t ping_rc;                /* +0x098: Stage 3 PING status (0=OK) */
    uint32_t ping_resp_magic;        /* +0x09C: Stage 3 echoed resp.magic */
    uint32_t ping_elapsed_us;        /* +0x0A0: Stage 3 PING elapsed us */
    uint32_t last_step_stage;        /* +0x0A4: last resp.step_stage */
    uint32_t t_open_us;              /* +0x0A8: open(bundle) duration us */
    uint32_t t_read_us;              /* +0x0AC: cumulative card_read() duration us */
    uint32_t t_crc_us;               /* +0x0B0: cumulative CRC32 duration us */
    uint32_t qdata_clobbered;        /* +0x0B4: 1 iff dsp_pool+0xC70000 was written */
    uint32_t safe_bypass_ping;       /* +0x0B8: 1 iff routing to 0-box Slot 36 PING */
    uint32_t req_parse_flags;        /* +0x0BC: Z8_M1_RPARSE_* */
    uint64_t read_start_us;          /* +0x0C0: monotonic us when open/read started */
    uint64_t read_done_us;           /* +0x0C8: monotonic us when read+CRC finished */
    uint64_t first_submit_us;        /* +0x0D0: monotonic us of first Slot 36 submit */
    uint64_t first_complete_us;      /* +0x0D8: monotonic us of first Slot 36 complete */
    uint64_t last_submit_us;         /* +0x0E0: monotonic us of latest Slot 36 submit */
    uint64_t last_complete_us;       /* +0x0E8: monotonic us of latest Slot 36 complete */
    uint32_t slot36_submits;         /* +0x0F0: total Slot 36 dispatches */
    uint32_t slot36_completes;       /* +0x0F4: total Slot 36 completions */
    uint32_t consec_err;             /* +0x0F8: consecutive Slot 36 errors (reset on OK) */
    uint32_t reserved_tail;          /* +0x0FC: packed v3 summary (active_mdl|cfg|rst|rerr|subj) */

    /* +0x100..+0x13F (64 B): Slot 36 Request */
    Z8M1U384ModeBReq  req;

    /* +0x140..+0x2FF (448 B): Slot 36 Response */
    Z8M1U384ModeBResp resp;

    /* +0x300..+0x3FF (256 B): Persistent Core 2 NeuPro::CNNHARuntime + Z8M1U384Context */
    uint8_t           rt_obj[256];
} Z8M1U384ArmState;

_Static_assert(offsetof(Z8M1U384ArmState, diag_stage_req) == 0x080u, "diag_stage_req must be +0x080");
_Static_assert(offsetof(Z8M1U384ArmState, read_start_us) == 0x0C0u, "read_start_us must be +0x0C0");
_Static_assert(offsetof(Z8M1U384ArmState, req) == 0x100u, "req must be +0x100");
_Static_assert(offsetof(Z8M1U384ArmState, resp) == 0x140u, "resp must be +0x140");
_Static_assert(offsetof(Z8M1U384ArmState, rt_obj) == 0x300u, "rt_obj must be +0x300");
_Static_assert(sizeof(Z8M1U384ArmState) == 1024u, "Z8M1U384ArmState must be 1024 B");

/* ============================================================================
 * 3. Extended 256-Byte Core 2 Multi-Model & Restore Telemetry ('C2L3' @ 0x0A1171FE00)
 * ============================================================================ */

typedef struct z8_core2_loader_ext_telem {
    /* +0x00..+0x3F (64 B): Identity, Model Ownership & Mode State */
    uint32_t magic;                  /* +0x00: 'C2L3' */
    uint32_t version;                /* +0x04: 3 */
    uint32_t active_model;           /* +0x08: Z8_C2_MODEL_* currently owning Slot 36 */
    uint32_t cfg_model_sel;          /* +0x0C: Z8_C2_CFG_MODEL_* from .REQ */
    uint32_t active_bundle_magic;    /* +0x10: 'M1U3' or 'BC2U' */
    uint32_t active_bundle_ver;      /* +0x14: bundle header version (1..6) */
    uint32_t last_subj_mode;         /* +0x18: last observed CVT1/host subj_mode */
    uint32_t target_model_for_mode;  /* +0x1C: model required for last_subj_mode */
    uint32_t restore_state;          /* +0x20: Z8_M1_RESTORE_* */
    uint32_t restore_err;            /* +0x24: Z8_M1_RERR_* */
    uint32_t last_restore_reason;    /* +0x28: Z8_M1_RREASON_* */
    uint32_t restore_inflight;       /* +0x2C: 1 while recovery Slot 29 is in flight */
    uint32_t restore_pending;        /* +0x30: 1 when lossless restore queued for next submit */
    uint32_t pending_next_model;     /* +0x34: Z8_C2_MODEL_* to load after restore (or NONE) */
    uint32_t host_disarm_req;        /* +0x38: writable by USB/HIL/test to trigger disarm+restore */
    uint32_t host_disarm_ack;        /* +0x3C: incremented when host_disarm_req handled */

    /* +0x40..+0x7F (64 B): Restore Verification, Latency & Lifecycle Counters */
    uint32_t restore_attempts;       /* +0x40 */
    uint32_t restore_ok_cnt;         /* +0x44 */
    uint32_t restore_err_cnt;        /* +0x48 */
    uint32_t restore_slot29_submits; /* +0x4C */
    uint32_t restore_slot29_ok;      /* +0x50 */
    uint32_t restore_slot29_err;     /* +0x54 */
    uint32_t restored_veh_crc32;     /* +0x58: verified IEEE CRC32 (expect 0xFD956B23) */
    uint32_t restored_ani_crc32;     /* +0x5C: verified IEEE CRC32 (expect 0xF956EE21) */
    uint32_t restored_veh_bytes;     /* +0x60: expect 1,042,864 */
    uint32_t restored_ani_bytes;     /* +0x64: expect 1,083,248 */
    uint32_t t_restore_copy_us;      /* +0x68: ROM->DRAM copy + CRC32 + FW_CLEAN duration */
    uint32_t t_restore_slot29_us;    /* +0x6C: recovery Slot 29 Core 2 round-trip duration */
    uint32_t t_first_infer_us;       /* +0x70: Stage 4 first inference round-trip duration */
    uint32_t t_last_infer_us;        /* +0x74: latest Slot 36 inference round-trip duration */
    uint32_t model_switch_cnt;       /* +0x78: successful Core 2 model swaps */
    uint32_t mode_exit_cnt;          /* +0x7C: mode-exit triggered restores */

    /* +0x80..+0xBF (64 B): Timestamps & Verified Hardware Pointers */
    uint64_t restore_submit_us;      /* +0x80 */
    uint64_t restore_complete_us;    /* +0x88 */
    uint64_t rom_veh_va;             /* +0x90: ROM source VA used for Vehicle restore */
    uint64_t rom_ani_va;             /* +0x98: ROM source VA used for Animal restore  */
    uint64_t slot29_in_param_va;     /* +0xA0: validated *(u64*)mgr Slot 29 in_param  */
    uint64_t g_cdnn_inited_va;       /* +0xA8: dsp_pool + 0x9F0004 (XM6 0x421F0004)   */
    uint32_t standby_reset_cnt;      /* +0xB0: factory Slot 29 (boot/wake) resets     */
    uint32_t safe_restore_cnt;       /* +0xB4: SAFE.FLAG/standby-triggered restores   */
    uint32_t restore_reg_checks_ok;  /* +0xB8: count of 6/6 unrelocated reg verifies  */
    uint32_t slot29_last_dsp_st;     /* +0xBC: last recovery Slot 29 dsp_status       */

    /* +0xC0..+0xFF (64 B): AutoHD workspace, Zero-LL/SC handoff mutex & 30 Hz telemetry */
    uint32_t reserved[16];
} Z8Core2LoaderExtTelem;

_Static_assert(sizeof(Z8Core2LoaderExtTelem) == 256u, "Z8Core2LoaderExtTelem must be exact 256 B");
_Static_assert(offsetof(Z8Core2LoaderExtTelem, restore_attempts) == 0x40u, "restore_attempts +0x40");
_Static_assert(offsetof(Z8Core2LoaderExtTelem, restore_submit_us) == 0x80u, "restore_submit_us +0x80");
_Static_assert((Z8_C2_EXT_TELEM_VA + sizeof(Z8Core2LoaderExtTelem)) <= Z8_NF_PHOTO_TELEM_VA,
               "C2L3 overlaps FPT1");

#ifdef Z8_M1_ARM64_HOST_TEST
struct z8_async_af_telem;
struct z8_ahd1_ring;

typedef struct z8_m1_arm64_host_ops {
    int32_t  (*card_open)(void *user, const char *path);
    uint32_t (*card_read)(void *user, int32_t fd, void *dst, uint32_t n, uint32_t *got);
    uint32_t (*card_close)(void *user, int32_t fd);
    void     (*dcache_civac)(void *user, void *addr, uint32_t bytes);
    void     (*fw_clean)(void *user, void *addr, uint32_t bytes);
    void    *(*heap_alloc)(void *user, uint32_t bytes);
    void     (*heap_free)(void *user, void *ptr);
    int      (*arm_to_dsp32)(void *user, uint64_t arm_va, uint32_t span, uint32_t *out_dsp);
    int      (*is_safe_bypass)(void *user);
    uint64_t (*get_dsp_pool)(void *user);
    uint8_t *(*get_mgr_base)(void *user);
    void     (*ani_parser)(void *user, void *ctx);
    void     (*veh_parser)(void *user, void *ctx);
    uint64_t (*now_us)(void *user);
    void    *user;
    /* v3 optional extensions (zero-initialized by legacy harnesses -> safe defaults) */
    uint32_t        (*get_subj_mode)(void *user);
    const uint8_t  *(*get_rom_veh)(void *user, uint32_t *out_bytes, uint32_t *out_crc32);
    const uint8_t  *(*get_rom_ani)(void *user, uint32_t *out_bytes, uint32_t *out_crc32);
    Z8Core2LoaderExtTelem *ext_telem;
    /* Track 3 optional AutoHD + Active 30 Hz host hooks (zero-init safe for legacy harnesses) */
    int      (*snapshot_l0)(void *user, uint32_t *out_seq, uint32_t *out_w, uint32_t *out_h,
                            uint32_t *out_cv_fid, int32_t *out_cv_w, int32_t *out_cv_h);
    int      (*copy_strip_nv12_hd)(void *user, uint32_t expect_tap_seq,
                                   int32_t src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
                                   uint32_t dst_w, uint32_t dst_h,
                                   int32_t strip_y0, int32_t strip_h,
                                   uint8_t *out_y, uint8_t *out_uv, uint32_t *out_hold_us);
    void     (*nv12_to_bgr_neon)(void *user, const uint8_t *y_strip, const uint8_t *uv_strip,
                                 uint32_t w, uint32_t h,
                                 uint8_t *dst_b, uint8_t *dst_g, uint8_t *dst_r);
    void     (*memcpy64_nc_neon)(void *user, void *dst, const void *src, uint32_t bytes);
    void     (*micro_settle_us)(void *user, uint32_t us);
    void     (*handoff_wait_step)(void *user);
    int      (*submit_slot36_sync)(void *user, uint32_t req_dsp_va, uint32_t resp_dsp_va,
                                   void *req_arm_va, void *resp_arm_va,
                                   uint32_t *out_us, uint32_t *out_dsp_status);
    int      (*submit_slot29_sync)(void *user, uint64_t s29_in_param_arm_va,
                                   uint32_t *out_us, uint32_t *out_dsp_status);
    uint32_t (*req_reload_epoch)(void *user, char *out_drive, char *out_name, uint32_t name_cap);
    struct z8_async_af_telem *asy_telem;
    struct z8_ahd1_ring      *ahd1_ring;
} Z8M1Arm64HostOps;

struct z8_ai_hub_state;
void pb_m1_set_host_env(Z8M1U384ArmState *st, const Z8M1Arm64HostOps *ops);
void pb_m1_set_host_hub(struct z8_ai_hub_state *hub);
void pb_m1_set_host_ext(Z8Core2LoaderExtTelem *ext);
#endif

/* Called by pb_c2t_on_submit AFTER C2T1 records orig slot/img_va, BEFORE DspFramework_SubmitAsync */
void pb_m1_on_submit(void *req_ptr);

/* Called by pb_c2t_on_complete BEFORE C2T1 records completion.
 * Returns effective slot_id for C2T1 ring (36 if Slot 36 ran, 29 if Slot 29 ran, else orig slot). */
uint32_t pb_m1_on_complete(uint32_t cb_code, void *req_ptr);

/* Called by pb_m1_ani_parser_hook / pb_m1_veh_parser_hook after primary parser finishes */
void pb_m1_mirror_sibling(uint32_t is_ani_primary, void *sibling_ctx, uint8_t *det_flags, uint32_t flag_val);

/* Active 30 Hz progression entry points (called by CPU1 30 Hz worker loop in z8_faceprio_worker.c) */
uint64_t z8_m1_slot29_arm_va(uint64_t p);
void z8_m1_on_core2_start(void);
void z8_m1_slot29_to_arm(uint64_t s29_in);
int z8_m1_u384_active_is_armed(void);
int z8_m1_u384_active_tick(uint32_t *out_sleep_ms);

/* Unified Core 2 multi-model & recovery control helpers (also callable by z8_c2_hd.c & tests) */
uint32_t pb_c2_request_restore(uint32_t reason);
uint32_t pb_c2_restore_qdata_now(uint32_t reason);
uint32_t pb_c2_restore_slot29_sync(uint32_t reason, uint32_t *out_dsp_st);
uint32_t pb_c2_prepare_model(uint32_t target_model, uint32_t subj_mode, uint64_t img_arm_va);

#ifdef __cplusplus
}
#endif

#endif /* Z8_M1_U384_ARM64_H */
