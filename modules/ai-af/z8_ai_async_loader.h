/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / Pure-EL1) Stepwise Async Streaming AI Hot-Loader
 * & Mode-Aware Face Backend Router Public Interface (r9-allmodels: ALL 5 IPU PCNNP + Face slots).
 */
#ifndef Z8_AI_ASYNC_LOADER_H
#define Z8_AI_ASYNC_LOADER_H

#include "z8_ai_hub_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum z8_ai_step_rc {
    Z8_AI_STEP_IDLE            = 0,
    Z8_AI_STEP_IN_PROGRESS     = 1,
    Z8_AI_STEP_WAITING_QUIESCE = 2,
    Z8_AI_STEP_COMMITTED       = 3,
    Z8_AI_STEP_ROLLED_BACK     = 4,
    Z8_AI_STEP_REJECTED_ERROR  = -1
} z8_ai_step_rc_t;

typedef struct z8_ai_loader_ops {
    int32_t  (*card_open)(void *user, const char *path, uint32_t flags, uint32_t attr);
    uint32_t (*card_read)(void *user, int32_t fd, void *dst, uint32_t bytes, uint32_t *got_out);
    uint32_t (*card_close)(void *user, int32_t fd);
    int      (*dcache_civac)(void *user, void *addr, uint32_t bytes);
    int      (*ipu_queues_empty)(void *user, uint32_t *out_mask);
    int      (*core2_mailbox_idle)(void *user);
    void     (*core2_hw_status)(void *user, uint32_t *out_state, uint8_t *out_fw2, uint8_t *out_fault);
    int      (*ipu_reboot)(void *user);
    uint64_t (*now_us)(void *user);
    int      (*is_safe_bypass)(void *user);
    int      (*resolve_slot_mem)(
        void            *user,
        z8_ai_slot_id_t  slot_id,
        uint64_t        *out_target_va,
        uint64_t        *out_staging_va,
        uint64_t        *out_rom_backup_va,
        uint32_t        *out_rom_backup_bytes
    );
    void                       *user;
    volatile Z8AiExtSlotsState *ext_slots; /* Optional for host tests; NULL uses 0x0A1172AF00 on bare-metal */
    void    *(*heap_alloc)(void *user, uint32_t bytes, uint32_t flags); /* Optional; NULL uses 0x40D2C408 (or malloc in host test) */
    void     (*heap_free)(void *user, void *ptr);                       /* Optional; NULL uses 0x40D2C448 (or free in host test) */
    volatile uint8_t  *ipu_ready_flag;                                  /* Optional host-test sim of 0x0A02E8D8EC (1 B) */
    volatile uint64_t *ipu_dir6_entry;                                  /* Optional host-test sim of IPU_DIR[6].{off,size} */
    void     (*ipu_reboot_poll_step)(void *user);                       /* Optional host-test hook called each reboot poll iteration */
} z8_ai_loader_ops_t;

uint32_t z8_ai_crc32_update(uint32_t state, const uint8_t *buf, uint32_t len);
uint32_t z8_ai_crc32_final(uint32_t state);
uint32_t z8_ai_crc32_buf(const uint8_t *buf, uint32_t len);

void z8_ai_manifest_seal(Z8AiManifestHdr *hdr);
int  z8_ai_manifest_verify(const Z8AiManifestHdr *hdr);

int z8_ai_slot_is_ipu(z8_ai_slot_id_t slot_id);
int z8_ai_slot_for_ipu_model(uint32_t model_id);

void z8_ai_ext_slots_init(volatile Z8AiExtSlotsState *ext);

uint32_t z8_ai_slot_get_state(
    volatile const Z8AiHubState *hub,
    const z8_ai_loader_ops_t    *ops,
    z8_ai_slot_id_t              slot_id
);

uint32_t z8_ai_slot_get_flags(
    volatile const Z8AiHubState *hub,
    const z8_ai_loader_ops_t    *ops,
    z8_ai_slot_id_t              slot_id
);

/* Returns 4-byte magic ('Z8NP' / 'Z8BN' / 0) currently committed in DSP Slot 3 (+0x050000) */
uint32_t z8_ai_slot3_active_magic(volatile const Z8AiHubState *hub);

int z8_ai_hub_init(
    volatile Z8AiHubState *hub,
    void                  *bounce_buf_64k,
    uint32_t               bounce_bytes
);

int z8_ai_loader_start_slot(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    z8_ai_slot_id_t           slot_id,
    char                      drive_letter,
    uint32_t                  expected_crc32,
    uint32_t                  flags
);

int z8_ai_loader_request_rollback(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
);

int z8_ai_loader_rollback_slot(volatile Z8AiHubState *hub, z8_ai_slot_id_t slot_id);

z8_ai_step_rc_t z8_ai_loader_step(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops
);

/* Only the face worker can opt into preview after verifying recording state.
 * Legacy boolean callers continue to request unconditional video fallback. */
#define Z8_FACE_VIDEO_PREVIEW 2
z8_face_backend_choice_t z8_ai_select_face_backend(
    volatile Z8AiHubState    *hub,
    const z8_ai_loader_ops_t *ops,
    z8_subject_detect_mode_t  subject_mode,
    int                       is_video_mode
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_AI_ASYNC_LOADER_H */
