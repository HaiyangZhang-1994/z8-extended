/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.50) ARM64 EL1 pb_fix37 — 4-Stage Safe Opt-In Diagnostic Harness
 * for M1_Unified_384 Mode B ('M1B1' @ 0x0A1171E400, exact 1,024 B).
 *
 * Safety invariants:
 *   1. Default-Off: Without \FENESTRA\M1DIAG.REQ specifying stage=1..4,
 *      pb_m1_on_submit() is a zero-cost no-op (100% stock Slot 31/32).
 *   2. Zero QDATA Clobber in Stages 1..3: M1U384.BIN is read and CRC32-verified
 *      in streaming fashion via a 64 KiB bounce buffer; dsp_pool + 0xC70000 is
 *      NEVER written during Stages 1..3 or on any Stage 4 pre-check failure.
 *   3. Stage 3 sends exactly 1 isolated Slot 36 PING (<1 ms, no NeuPro-S),
 *      records telemetry, and immediately disarms back to stock Slot 31/32.
 *   4. Stage 4 copies M1U384.BIN only after Stage 1+2+image-IOMMU pass, runs
 *      exactly 1 inference frame, and immediately disarms into safe 0-box
 *      Slot 36 PING bypass (never reusing clobbered stock Slot 31/32), unless
 *      rc == 0 AND continuous=1 was explicitly requested in M1DIAG.REQ.
 */
#ifndef Z8_M1_U384_ARM64_H
#define Z8_M1_U384_ARM64_H

#include <stddef.h>
#include <stdint.h>
#include "z8_m1_u384_slot36_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_M1_ARM_STATE_VA        UINT64_C(0x0A1171E400) /* Exact 1,024 B (..0x0A1171E7FF) */
#define Z8_M1_ARM_MAGIC           0x3142314Du            /* 'M1B1' */
#define Z8_M1_ARM_VERSION         2u                     /* v2: 4-Stage Safe Opt-In Harness */

#define Z8_M1_CORE2_MGR_VA        UINT64_C(0x0A03BD1DE8) /* Core 2 manager struct M */
#define Z8_M1_DSP_POOL_PTR_VA     UINT64_C(0x0A02E803E0) /* uint64_t dsp_pool_base  */
#define Z8_M1_QDATA_SLOT31_32_OFF UINT64_C(0x00C70000)   /* 3,735,552 B contiguous  */
#define Z8_M1_QDATA_BUDGET_BYTES  3735552u
#define Z8_M1_HDR_BYTES           1024u
#define Z8_M1_BUNDLE_MAGIC        0x3355314Du            /* 'M1U3' */
#define Z8_M1_NEUPRO_MAGIC        0x5AA5A55Au
#define Z8_M1_NUM_REGS            5u

/* Diagnostic stage values (from \FENESTRA\M1DIAG.REQ) */
#define Z8_M1_STAGE_OFF           0u
#define Z8_M1_STAGE_READ_CRC      1u
#define Z8_M1_STAGE_IOMMU         2u
#define Z8_M1_STAGE_PING          3u
#define Z8_M1_STAGE_INFER         4u

/* Diagnostic flags (diag_flags) */
#define Z8_M1_DFLAG_CONTINUOUS    (1u << 0) /* Stage 4: stay active if frame 1 rc == 0 */
#define Z8_M1_DFLAG_MODE_A        (1u << 1) /* Stage 4 continuous: Mode A alt fallback */

/* Request parse telemetry flags (req_parse_flags) */
#define Z8_M1_RPARSE_FOUND        (1u << 0) /* \FENESTRA\M1DIAG.REQ opened */
#define Z8_M1_RPARSE_VALID        (1u << 1) /* valid stage=1..4 parsed */
#define Z8_M1_RPARSE_SAFE_FLAG    (1u << 2) /* SAFE.FLAG detected */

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
#define Z8_M1_LERR_DIAG_OFF       11u /* M1DIAG.REQ absent -> default-off */
#define Z8_M1_LERR_BAD_REQ        12u /* M1DIAG.REQ invalid / missing stage=1..4 */
#define Z8_M1_LERR_BAD_IMG_IOMMU  13u /* input image buffer failed IOMMU map */
#define Z8_M1_LERR_BAD_RESP       14u /* Slot 36 response magic mismatch */
#define Z8_M1_LERR_BUSY_SKIP      15u /* Loader quiescing or Core 2 M1 quarantined */
#define Z8_M1_LERR_STALE_SEQ      16u /* Slot 36 resp seq or model_epoch mismatch */

/* Exact 1,024-byte control + IPC block @ 0x0A1171E400 (64B-aligned sub-blocks) */
typedef struct z8_m1_u384_arm_state {
    /* +0x000..+0x07F (128 B): Core ABI (backwards-compatible with v1 z8_nf_probe) */
    uint32_t magic;                  /* +0x000: 'M1B1' */
    uint32_t version;                /* +0x004: 2 */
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
    uint32_t inflight_orig_slot;     /* +0x054: 31 or 32 while Slot 36 in flight */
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
    uint32_t bytes_read;             /* +0x094: exact bytes read from M1U384.BIN */
    uint32_t ping_rc;                /* +0x098: Stage 3 PING status (0=OK) */
    uint32_t ping_resp_magic;        /* +0x09C: Stage 3 echoed resp.magic */
    uint32_t ping_elapsed_us;        /* +0x0A0: Stage 3 PING elapsed us */
    uint32_t last_step_stage;        /* +0x0A4: last resp.step_stage */
    uint32_t t_open_us;              /* +0x0A8: open(M1U384.BIN) duration us */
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
    uint32_t reserved_tail;          /* +0x0FC: spare */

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

#ifdef Z8_M1_ARM64_HOST_TEST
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
} Z8M1Arm64HostOps;

struct z8_ai_hub_state;
void pb_m1_set_host_env(Z8M1U384ArmState *st, const Z8M1Arm64HostOps *ops);
void pb_m1_set_host_hub(struct z8_ai_hub_state *hub);
#endif

/* Called by pb_c2t_on_submit AFTER C2T1 records orig slot/img_va, BEFORE DspFramework_SubmitAsync */
void pb_m1_on_submit(void *req_ptr);

/* Called by pb_c2t_on_complete BEFORE C2T1 records completion.
 * Returns effective slot_id for C2T1 ring (36 if Slot 36 ran, else original req->slot_id). */
uint32_t pb_m1_on_complete(uint32_t cb_code, void *req_ptr);

/* Called by pb_m1_ani_parser_hook / pb_m1_veh_parser_hook after primary parser finishes */
void pb_m1_mirror_sibling(uint32_t is_ani_primary, void *sibling_ctx, uint8_t *det_flags, uint32_t flag_val);

#ifdef __cplusplus
}
#endif

#endif /* Z8_M1_U384_ARM64_H */
