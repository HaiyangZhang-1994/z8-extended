/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / V71.7 Pure-EL1)
 * Opt-In CEVA-XM6 Core 2 (ELF#2 Slot 35) + NeuPro-S CNNHA Real-Silicon Probe (r6-xm6-fix).
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align),
 * ZERO FP, ZERO SIMD, ZERO writable .data/.bss in ROM, ZERO ldaxr/stlxr on Normal-NC.
 *
 * r6-xm6-fix structural hardening:
 *   - P0: Monotonic step breadcrumbs written to Normal-NC telem->reserved[0..17]
 *         (0x0A022F00B8) only. AIH1 +0x360 is the IPU submit gate.
 *   - V2: Streams XM6PROBE.BIN / XM6REG1.BIN strictly via <= 64 KiB cacheable heap
 *         DMA bounce buffer (hub->bounce_buf_va), NEVER direct card DMA into DSP Pool.
 *   - V3: Runs cooperatively inside z8_allinone_worker_step() (ZERO extra CPU1 task /
 *         cre_tsk / 171 KiB heap) with cacheable Z8Xm6C2AsyncSlot in AIH1 +0x380.
 *   - V4: ZERO ldaxr/stlxr in probe code + 3-stage opt-in triggers:
 *           1) \FENESTRA\XM6PING.REQ  -> pure Core 2 Slot 35 OP_PING only
 *           2) \FENESTRA\XM6PROBE.BIN -> OP_PING + T7 NeuPro-S single-task oracle
 *           3) + \FENESTRA\XM6REG1.BIN -> OP_PING + T7 + Reg 1 4-layer chain
 */
#ifndef Z8_XM6_C2_PROBE_H
#define Z8_XM6_C2_PROBE_H

#include <stddef.h>
#include <stdint.h>
#include "z8_faceprio_worker.h"

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_XM6_C2_PROBE_MAGIC       0x5250325Au /* 'Z2PR' */
#define Z8_XM6_C2_PROBE_VERSION     1u
#define Z8_XM6_C2_BC_MAGIC          0x3652325Au /* 'Z2R6' (r6-xm6-fix breadcrumbs) */

/* Telemetry ran_mask / passed_mask / stage_mask bits */
#define Z8_XM6_C2_BIT_PING          (1u << 0)
#define Z8_XM6_C2_BIT_T7            (1u << 1)
#define Z8_XM6_C2_BIT_REG1          (1u << 2)

/* QData Slot 3 (1.5 MiB = 0x180000 B) fixed offsets */
#define Z8_XM6_C2_OFF_TELEM         0x000000u /*   256 B: Z8Xm6C2ProbeTelemetry      */
#define Z8_XM6_C2_OFF_REQ           0x000100u /*    64 B: Z8Xm6ReidReq               */
#define Z8_XM6_C2_OFF_RESP          0x000140u /*    64 B: Z8Xm6ReidResp              */
#define Z8_XM6_C2_OFF_ASYNC_SLOT    0x000180u /*   128 B: diagnostic mirror of slot  */
#define Z8_XM6_C2_OFF_RT_OBJ        0x000200u /*   256 B: persistent CNNHARuntime    */
#define Z8_XM6_C2_OFF_T7_IN         0x001000u /* 64 KiB:  T7 input  (49,152 B used)  */
#define Z8_XM6_C2_OFF_T7_OUT        0x011000u /* 64 KiB:  T7 output (53,248 B used)  */
#define Z8_XM6_C2_OFF_REG1_IN       0x021000u /* 64 KiB:  Reg1 in   (53,248 B used)  */
#define Z8_XM6_C2_OFF_REG1_OUT      0x031000u /* 64 KiB:  Reg1 out  (23,040 B used)  */
#define Z8_XM6_C2_OFF_PROBE_BLOB    0x040000u /* 192 KiB: XM6PROBE.BIN (76,960 B)    */
#define Z8_XM6_C2_CAP_PROBE_BLOB    0x030000u
#define Z8_XM6_C2_OFF_REG1_BLOB     0x070000u /* 1088 KiB: XM6REG1.BIN (538,192 B)   */
#define Z8_XM6_C2_CAP_REG1_BLOB     0x110000u

#define Z8_XM6_C2_T7_IN_BYTES       49152u    /* 64 * 16 * 24 * 2 B (0xC000)         */
#define Z8_XM6_C2_T7_OUT_BYTES      53248u    /* 64 * 16 * 26 * 2 B (0xD000)         */
#define Z8_XM6_C2_REG1_IN_BYTES     53248u    /* 64 * 16 * 26 * 2 B (0xD000)         */
#define Z8_XM6_C2_REG1_OUT_BYTES    23040u    /* 30 * 16 * 24 * 2 B (0x5A00)         */

/* telem->reserved[0..17] (+0xB8..+0xFC) r6-xm6-fix breadcrumb slot assignments */
#define Z8_XM6_C2_RES_BC_MAGIC      0u  /* +0xB8: 0x3652325A ('Z2R6')                */
#define Z8_XM6_C2_RES_BC_STEP       1u  /* +0xBC: monotonic step code (100..900)     */
#define Z8_XM6_C2_RES_STAGE_MASK    2u  /* +0xC0: requested stages (1/3/7)           */
#define Z8_XM6_C2_RES_WAIT_TICKS    3u  /* +0xC4: Core 2 ready wait ticks            */
#define Z8_XM6_C2_RES_IDLE_STREAK   4u  /* +0xC8: consecutive idle worker ticks      */
#define Z8_XM6_C2_RES_PING_CB_CODE  5u  /* +0xCC: raw DspFramework cb code for PING  */
#define Z8_XM6_C2_RES_T7_CB_CODE    6u  /* +0xD0: raw DspFramework cb code for T7    */
#define Z8_XM6_C2_RES_REG1_CB_CODE  7u  /* +0xD4: raw DspFramework cb code for REG1  */
#define Z8_XM6_C2_RES_BOUNCE_CHUNKS 8u  /* +0xD8: <= 64 KiB heap bounce chunks read  */
#define Z8_XM6_C2_RES_LOAD_ERR      9u  /* +0xDC: loader diagnostic error code       */
#define Z8_XM6_C2_RES_SLOT_ARMED    10u /* +0xE0: mirror of cacheable slot->armed    */
#define Z8_XM6_C2_RES_SLOT_RAN_ONCE 11u /* +0xE4: mirror of cacheable slot->ran_once */
#define Z8_XM6_C2_RES_SLOT_INFLIGHT 12u /* +0xE8: mirror of cacheable slot->inflight */
#define Z8_XM6_C2_RES_SLOT_DONE     13u /* +0xEC: mirror of cacheable slot->done     */
#define Z8_XM6_C2_RES_PROBE_CRC32   14u /* +0xF0: IEEE CRC32 of loaded XM6PROBE.BIN  */
#define Z8_XM6_C2_RES_REG1_CRC32    15u /* +0xF4: IEEE CRC32 of loaded XM6REG1.BIN   */
#define Z8_XM6_C2_RES_RUN_ENTRIES   16u /* +0xF8: total run_once_if_armed calls      */
#define Z8_XM6_C2_RES_R6_FLAGS      17u /* +0xFC: bit0=bounce,1=aio_step,2=wb_slot,3=ping_req */

/* Monotonic breadcrumb step codes */
#define Z8_XM6_C2_STEP_LOAD_ENTER      100u
#define Z8_XM6_C2_STEP_TRIG_DETECTED   110u
#define Z8_XM6_C2_STEP_PROBE_READ_BEG  120u
#define Z8_XM6_C2_STEP_PROBE_READ_OK   130u
#define Z8_XM6_C2_STEP_PROBE_BAD_HDR   135u
#define Z8_XM6_C2_STEP_REG1_READ_BEG   140u
#define Z8_XM6_C2_STEP_REG1_READ_OK    150u
#define Z8_XM6_C2_STEP_LOAD_ARMED      190u
#define Z8_XM6_C2_STEP_RUN_ENTER       200u
#define Z8_XM6_C2_STEP_RUN_GUARDS_OK   210u
#define Z8_XM6_C2_STEP_C2_SAMPLED      220u
#define Z8_XM6_C2_STEP_C2_WAIT_READY   230u
#define Z8_XM6_C2_STEP_C2_IDLE_ACCUM   240u
#define Z8_XM6_C2_STEP_LATCHED_RUN     250u
#define Z8_XM6_C2_STEP_IOMMU_OK        260u
#define Z8_XM6_C2_STEP_PING_PREP       300u
#define Z8_XM6_C2_STEP_PING_SUBMIT     310u
#define Z8_XM6_C2_STEP_PING_RETURNED   320u
#define Z8_XM6_C2_STEP_PING_OK         330u
#define Z8_XM6_C2_STEP_T7_RECHECK      400u
#define Z8_XM6_C2_STEP_T7_PREP         410u
#define Z8_XM6_C2_STEP_T7_SUBMIT       420u
#define Z8_XM6_C2_STEP_T7_RETURNED     430u
#define Z8_XM6_C2_STEP_T7_CRC_DONE     440u
#define Z8_XM6_C2_STEP_REG1_PREP       500u
#define Z8_XM6_C2_STEP_REG1_SUBMIT     510u
#define Z8_XM6_C2_STEP_REG1_RETURNED   520u
#define Z8_XM6_C2_STEP_REG1_CRC_DONE   530u
#define Z8_XM6_C2_STEP_DONE            900u

/* Exact 256 B telemetry block at *(u64*)0x0A02E803E0 + 0x00AF0000 (0x0A022F0000) */
typedef struct z8_xm6_c2_probe_telemetry {
    uint32_t magic;             /* +0x00: 0x5250325A ('Z2PR')                 */
    uint32_t version;           /* +0x04: 1                                   */
    uint32_t slot_id;           /* +0x08: 35 (0x23)                           */
    uint32_t ran_mask;          /* +0x0C: bit0=PING, bit1=T7, bit2=REG1       */
    uint32_t passed_mask;       /* +0x10: bit0=PING, bit1=T7, bit2=REG1       */
    uint32_t core2_state;       /* +0x14: sampled *(u32*)0x0A02E7FA64 (2=RUN) */
    uint8_t  fw_loaded2;        /* +0x18: sampled *(u8*)0x0A02E803EA (1=OK)   */
    uint8_t  loader_fault;      /* +0x19: sampled *(u8*)0x0A02E803EE (0=OK)   */
    uint8_t  iommu_ok;          /* +0x1A: 1 if IOMMU translated 1.5 MiB arena */
    uint8_t  iommu_win;         /* +0x1B: matched IOMMU window ID (0x48..0x60)*/
    uint8_t  breaker_tripped;   /* +0x1C: 1 if timeout/DSP fault tripped      */
    uint8_t  probe_loaded;      /* +0x1D: 1 if XM6PROBE.BIN loaded from card  */
    uint8_t  reg1_loaded;       /* +0x1E: 1 if XM6REG1.BIN loaded from card   */
    uint8_t  probe_done;        /* +0x1F: 1 once one-shot probe has completed */

    uint32_t ping_ok;           /* +0x20 */
    uint32_t ping_us;           /* +0x24 */
    uint32_t ping_status;       /* +0x28 */
    uint32_t ping_nonce_echo;   /* +0x2C */
    uint32_t ping_vtable0;      /* +0x30 */
    uint32_t ping_dsp_status;   /* +0x34 */

    uint32_t t7_ok;             /* +0x38 */
    uint32_t t7_us;             /* +0x3C */
    uint32_t t7_status;         /* +0x40 */
    uint32_t t7_stage;          /* +0x44 */
    uint32_t t7_rc;             /* +0x48 */
    uint32_t t7_n_tasks;        /* +0x4C */
    uint32_t t7_out_crc32;      /* +0x50 */
    uint32_t t7_out_nonzero;    /* +0x54: bytes != 0xA5 sentinel in t7_out    */
    uint32_t t7_dsp_status;     /* +0x58 */

    uint32_t reg1_ok;           /* +0x5C */
    uint32_t reg1_us;           /* +0x60 */
    uint32_t reg1_status;       /* +0x64 */
    uint32_t reg1_stage;        /* +0x68 */
    uint32_t reg1_rc;           /* +0x6C */
    uint32_t reg1_n_tasks;      /* +0x70 */
    uint32_t reg1_out_crc32;    /* +0x74 */
    uint32_t reg1_out_nonzero;  /* +0x78: bytes != 0x5A sentinel in reg1_out  */
    uint32_t reg1_dsp_status;   /* +0x7C */

    uint32_t arena_pa_lo;       /* +0x80 */
    uint32_t arena_pa_hi;       /* +0x84 */
    uint32_t arena_dsp_va;      /* +0x88 */
    uint32_t last_err;          /* +0x8C */
    uint32_t probe_file_bytes;  /* +0x90 */
    uint32_t reg1_file_bytes;   /* +0x94 */
    uint32_t t7_out_off;        /* +0x98: 0x011000                            */
    uint32_t t7_out_bytes;      /* +0x9C: 53248                               */
    uint32_t reg1_out_off;      /* +0xA0: 0x031000                            */
    uint32_t reg1_out_bytes;    /* +0xA4: 23040                               */
    int16_t  t7_samples[8];     /* +0xA8..+0xB7: quick-peek oracle taps       */
    uint32_t reserved[18];      /* +0xB8..+0xFF: r6 breadcrumbs & diagnostics */
} Z8Xm6C2ProbeTelemetry;

_Static_assert(sizeof(Z8Xm6C2ProbeTelemetry) == 256u, "Z8Xm6C2ProbeTelemetry must be 256 B");

/*
 * Opt-in card loader (called from z8_allinone_cfg_load after AIH1 bounce buffer is ready).
 * Streams XM6PROBE.BIN / XM6REG1.BIN strictly via <= 64 KiB cacheable heap bounce buffer,
 * or arms pure OP_PING if only XM6PING.REQ exists. Returns 1 if armed, 0 if absent/inert.
 */
int z8_xm6_c2_probe_load_from_card(
    char                     drive_letter,
    z8_fp_read_small_file_fn read_small_file_fn
);

/* Disarm pending probe (called from z8_allinone_on_safe_or_eject / SAFE.FLAG). */
void z8_xm6_c2_probe_reset_dormant(void);

/*
 * Bounded cooperative one-shot runner invoked inside z8_allinone_worker_step().
 * Immediately returns 0 if not armed or already ran.
 */
int z8_xm6_c2_probe_run_once_if_armed(void);

/*
 * r8-ultimate: Exported Core 2 Slot 35 NeuPro-S registry dispatcher for FACENP.BIN.
 * Reuses the exact silicon-verified r7 IOMMU resolver, persistent CNNHARuntime at
 * arena+0x200 (zero CPM re-reset after first init!), cacheable sync slot at AIH1+0x380,
 * bounded 200 ms CancelAsync timeout guard, and circuit breaker.
 * Returns 0 on OK (resp.status == 0 && resp.step_stage == 5), negative/non-zero on error.
 */
int z8_xm6_c2_get_arena_dsp_va(void **out_arena_va, uint32_t *out_arena_dsp_va);

/* Right before each Slot 29 request of the stock firmware: Core 2 starts anew. */
void z8_xm6_c2_on_core2_start(void);

int z8_xm6_c2_dispatch_neupro_registry(
    uint32_t reg_dsp_va,
    uint32_t in_dsp_va,
    uint32_t out_dsp_va,
    uint32_t in_w,
    uint32_t in_h,
    uint32_t out_w,
    uint32_t out_h
);

#ifdef Z8_XM6_C2_HOST_TEST
struct z8_ai_hub_state;
struct z8_faceprio_state;
struct z8_nf_ctrl_view;
struct z8_xm6_c2_dsp_req;

typedef struct z8_xm6_c2_host_ops {
    struct z8_ai_hub_state        *hub;
    struct z8_nf_ctrl_view        *nf_ctrl;
    uint32_t                      *standby_quiesce;
    void                          *arena;
    uint32_t                       arena_dsp_va;
    uint8_t                       *fw_loaded2;
    uint8_t                       *loader_fault;
    uint32_t                      *core2_state;
    uint32_t                      *mailbox_words; /* 4 x uint32_t */
    int32_t  (*card_open)(void *user, const char *path, uint32_t flags, uint32_t attr);
    uint32_t (*card_read)(void *user, int32_t fd, void *dst, uint32_t n, uint32_t *got);
    uint32_t (*card_close)(void *user, int32_t fd);
    void     (*submit_async)(void *user, struct z8_xm6_c2_dsp_req *req);
    void     (*cancel_async)(void *user, struct z8_xm6_c2_dsp_req *req);
    void     (*dcache_civac)(void *user, void *addr, uint32_t bytes);
    void     (*dly_tsk)(void *user, uint32_t ms);
    uint64_t (*now_us)(void *user);
    uint32_t  timeout_ms;
    uint32_t  drain_ms;
    uint32_t  idle_samples;
    void     *user;
} Z8Xm6C2HostOps;

void z8_xm6_c2_set_host_ops(const Z8Xm6C2HostOps *ops);
void z8_xm6_c2_host_invoke_done_cb(uint32_t code, void *req_ptr);
#endif

/* Synchronous Core 2 Slot 36 (M1U384 / M1U480 / FACE_C2) & recovery Slot 29 submitters */
int z8_xm6_c2_submit_slot36_sync(
    uint32_t  req_dsp_va,
    uint32_t  resp_dsp_va,
    void     *req_arm_va,
    void     *resp_arm_va,
    uint32_t *out_us,
    uint32_t *out_dsp_status
);
int z8_xm6_c2_submit_slot29_sync(
    uint64_t  s29_in_param_arm_va,
    uint32_t *out_us,
    uint32_t *out_dsp_status
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_XM6_C2_PROBE_H */
