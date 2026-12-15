/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * All-in-One r5 Probe Coordinator Interface (AI Hub + IPU 1-Shot + Subject Policy).
 */
#ifndef Z8_ALLINONE_PROBE_H
#define Z8_ALLINONE_PROBE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*z8_aio_read_small_fn)(const char *path, void *dst, uint32_t cap, uint32_t *got_out);

/* Idempotently initialize Z8AiHubState ('AIH1' @ 0x0A11724C00 + 64 KiB DMA bounce),
 * Z8SubjectPolicyState ('ZSP1' @ 0x0A11725000, enabled=0 opt-in default), and
 * Z8L2RingTrace ('L2T1' @ 0x0A11725200, armed=0 opt-in default, 23,808 B). */
void z8_allinone_ensure_init(void);

/* Called from ext_cfg.c:load_all_configs() on boot/card-insert when card is ACTIVE.
 * Opt-in loads SUBJPOL.CFG, L2TRACE.REQ, SNAP{744,754,700,740,750}.REQ, and PCNNP744.BIN. */
void z8_allinone_cfg_load(char drive_letter, z8_aio_read_small_fn read_small_file_fn);

/* Called from ext_cfg.c:boot_probe_step() on SAFE.FLAG or card-removed Safe Bypass.
 * Immediately disarms snapshots & L2 Ring Trace, disables Subject Policy, and requests
 * True Quiesce ROM 0x42310000 rollback for any modified IPU/DSP slots. */
void z8_allinone_on_safe_or_eject(void);

/* Called cooperatively from ext_cfg.c:v71nf_ext_cfg_worker_step() BEFORE safe_bypass
 * early-return so SAFE.FLAG / card-eject True Quiesce ROM rollback always completes! */
void z8_allinone_worker_step(void);

/* Ensure rolled-back/missing FACE_A1A, FACE_LAND5, and FACENP are queued into AI Hub
 * (called on Z8_NF_ACT_FACE_START / Z8_NF_ACT_RELOAD_FACE when card is ACTIVE). */
void z8_allinone_ensure_face_models_queued(char drive_letter);

/* Slow-path C handler invoked by z8_ipu_snap_trampoline (hooked at 0x40C997BC) ONLY
 * when hub->snap_armed != 0. Reads verified IpuReq* offsets and captures tear-free 'IPS1'. */
void z8_ipu_oneshot_hook_c(const void *ipu_req_ptr);

/* Apply Menu UI / AFOPT0-1.CFG AI AF Optimization preset & toggles instantaneously in EL1
 * (0 card I/O, GUI-thread safe!). */
void z8_allinone_apply_af_ui(
    uint32_t master_on,
    uint32_t preset,
    uint32_t pol_feat_mask,
    uint32_t b1_feat_mask,
    uint32_t wave2_on
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_ALLINONE_PROBE_H */
