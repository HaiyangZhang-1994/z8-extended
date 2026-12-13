/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1) Face Priority Config Loader
 * & CPU1 prio-30 Async Re-ID Worker Public Interface.
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align),
 * ZERO writable .data/.bss in ROM.
 */
#ifndef Z8_FACEPRIO_WORKER_H
#define Z8_FACEPRIO_WORKER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Matches work/ext_menu/ext_cfg.c:read_small_file() exact signature */
typedef int (*z8_fp_read_small_file_fn)(
    const char *path,
    void       *dst,
    uint32_t    cap,
    uint32_t   *got_out
);

/*
 * Boot / card-change config & asset loader (called from ext_cfg.c:load_all_configs()).
 *   1. Reads {drive_letter}:\FENESTRA\FACEPRIO.CFG ('0'..'3', default 0 if missing).
 *   2. Mirrors mode to 0x0A1171B0F4 (Z8NfControlState.reserved[0]) & Z8FacePrioState.mode.
 *   3. When mode == Z8_FP_MODE_REID (3):
 *        - Allocates heap-backed 64B-aligned Z8FacePrioWorkerCtx once (anchored in
 *          Z8FacePrioState.reserved[0..1]).
 *        - Loads FACEMDL.BIN (39,152 B, 'Z8FM') into ctx->model.
 *        - Loads FACEGAL.BIN (4,480 B, 'Z8FG') into fixed DRAM Z8_FACEPRIO_GALLERY_VA.
 *        - Lazily spawns the CPU1 prio-30 async worker task via cre_tsk/sta_tsk.
 * Returns loaded mode (0..3).
 */
uint32_t z8_faceprio_cfg_load(
    char                     drive_letter,
    z8_fp_read_small_file_fn read_small_file_fn
);

/* Safe-bypass / SAFE.FLAG dormant reset (called from ext_cfg.c boot bypass paths). */
void z8_faceprio_reset_dormant(void);

/*
 * Single bounded CPU1 prio-30 worker step:
 *   - Snapshots Z8FacePrioState.l0_tap via seqlock (non-blocking).
 *   - Verifies SubjectDb (*0x0A03BD4338) has >= 2 active FaceInd groups.
 *   - Acquires POOL_MUTEX (0x0A03B6B53C via 0x40D2C698(ptr, 2)), verifies Pool 0
 *     ownership, issues `dsb sy`, copies ONLY bounded <= 96x96 NV12 face ROIs from
 *     uncached y_raw/uv_raw, and IMMEDIATELY releases POOL_MUTEX (0x40D2C660).
 *   - Runs ARMv8.0-A NEON Z8FaceNet-INT8-64 + Z8FaceGallery matching OUTSIDE the lock
 *     and publishes the winning group_id via seqlock to Z8FacePrioState.reid_out.
 *
 * Returns:
 *   >0 : matched registered person (published)
 *    0 : ran cleanly, no registered person matched (or <2 faces / idle skip)
 *   <0 : skipped due to mutex busy / invalid tap / assets not loaded / quiesced
 */
int z8_faceprio_cpu1_worker_tick(void);

/*
 * r10-ultimate Wave 2 BirdNP CPU1 worker step (Photo+Bird mode, DSP Slot 3 = 'Z8BN'):
 *   - Snapshots Z8FacePrioState.l0_tap via seqlock.
 *   - Selects primary active Bird/Animal candidate (ANIMAL_HEAD 1.65x preferred, else ANIMAL_ENTIRE 1.35x).
 *   - Acquires POOL_MUTEX (2 ms), copies bounded <= 96x64 NV12 ROI, unlocks IMMEDIATELY.
 *   - Runs z8_birdnp_infer_e2e() on Core 2 Slot 35 Reg 1 (~495 us) OUTSIDE lock and
 *     publishes 'BN96' (Z8_B1_W2_FLAG_EYE_VALID or Z8_B1_W2_FLAG_TWIG_VETO) into AFB1->wave2_mbox.
 * Returns >0 if published to wave2_mbox, 0 if idle/no-op, <0 on skip/error.
 */
int z8_birdnp_worker_tick(void);

/* Explicitly spawn the CPU1 prio-30 worker once (idempotent CAS). Returns 1 if running. */
int z8_faceprio_worker_start_once(void);

/* Lazy asset load + CPU1 worker startup when enabled from Menu without rebooting */
int z8_faceprio_ensure_ready(char drive_letter, z8_fp_read_small_file_fn read_small_file_fn);

/* Apply any pending GUI person-list mutation op (enable/reorder/pin/delete) & sync mirror */
int z8_faceprio_process_gal_ops(void);

/* Snapshot current heap Z8FaceGalleryV2 into caller buffer for CPU2 atomic DMA save */
int z8_faceprio_copy_gallery_v2(void *dst_17024b);

/* Single CPU1 step of the On-Camera Direct Face Enrollment state machine */
int z8_faceprio_enroll_tick(void);

/* Layer 0 enqueue tap exported by el1_hook/z8_faceprio_hook.c (~20 ns lock-free) */
void z8_faceprio_layer0_tap_c(uint32_t route, const void *pkt);

/* ============================================================================
 * r131 Z8NP v3 (FACENP_V3_LARGE Candidate B: 96x96, 24x24+12x12, 128-D Q7 + LM5)
 * ============================================================================ */
#define Z8_FACENP_V3_VERSION            3u
#define Z8_FACENP_V3_MANIFEST_MAGIC     0x334E385Au /* 'Z8N3' Z8M1 payload_magic */
#define Z8_FACENP_V3_IN_W               96u
#define Z8_FACENP_V3_IN_H               96u
#define Z8_FACENP_V3_EMB_DIM            128u
#define Z8_FACENP_V3_HEAD_IN_DIM        512u
#define Z8_FACENP_V3_STEM_BYTES         14656u
#define Z8_FACENP_V3_HEAD_BYTES         98816u
#define Z8_FACENP_V3_LM5_BYTES          10304u
#define Z8_FACENP_V3_SCRATCH_BYTES      36864u /* 24*24*32*2 B int16 S1 buffer */

/* Zero-overlap 4 KiB-aligned Slot 35 tensor arena offsets for Z8NP v3 (+0xAF0000) */
#define Z8_FACENP_V3_OFF_REG1_IN        0x00001000u /* 64x24x24x2 = 73,728 B (72 KiB) */
#define Z8_FACENP_V3_OFF_REG1_OUT       0x00013000u /* 64x24x24x2 = 73,728 B (72 KiB) */
#define Z8_FACENP_V3_OFF_REG2_IN        0x00025000u /* 64x12x12x2 = 18,432 B (20 KiB) */
#define Z8_FACENP_V3_OFF_REG2_OUT       0x0002A000u /* 64x12x12x2 = 18,432 B (20 KiB) */

struct z8_facenp_dsp_ops;

/* Fast O(1) Z8NP v3 header + CRC32 + section-bounds + 0x5AA5A55A validator (0 = OK) */
int z8_facenp_v3_validate_header_fast(const void *buf, uint32_t bytes);

/* Full Z8NP v3 E2E pipeline: ARM64 Stem -> Reg A (24x24) -> Bridge -> Reg B (12x12) -> Head (128-D + LM5) */
int z8_facenp_v3_infer_e2e(
    const void                     *facenp_base,
    uint32_t                        facenp_bytes,
    uint32_t                        facenp_dsp_va,
    const int8_t                   *in_96x96x3,
    int8_t                         *scratch_36864b,
    uint32_t                        scratch_bytes,
    void                           *slot3_arena_va,
    uint32_t                        slot3_arena_dsp_va,
    const struct z8_facenp_dsp_ops *ops,
    int8_t                          out_emb_q7[Z8_FACENP_V3_EMB_DIM],
    int16_t                         out_lm5_q12_opt[10],
    uint8_t                        *out_has_lm5_opt
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACEPRIO_WORKER_H */
