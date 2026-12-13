/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Route B Pre-Slot-29 QData Boot Hot-Loader ABI ('ZRB1' @ 0x0A11725180, exact 128 B).
 *
 * Strictly obeys ROUTE_B_BOOT_LOADER_SPEC.md:
 *   - Single-instruction Hook at 0x40FE86D0: bl 0x40D2B8B8 -> bl z8_route_b_pre_slot29_hook
 *   - ZERO Slot 30 (CCdnnNetwork_Release) interaction!
 *   - Vehicle QDATA_VEH.BIN (exact 1,042,864 B, Slot 32) -> dsp_pool + 0xC70000
 *   - Animal  QDATA_ANI.BIN (exact 1,083,248 B, Slot 31) -> dsp_pool + 0xDF0000
 *   - Streams strictly through 64B-aligned cacheable 64 KiB heap DMA bounce buffer ->
 *     dsp_pool + 0xAF0000 staging -> full structural + CRC32 + unrelocated pre[14]==0
 *     validation -> scalar u64 copy -> chunked <= 512 KiB FW_CLEAN (0x40D2B8B8) + dsb sy
 *     -> zero staging +0xAF0000 cleanly!
 */
#ifndef Z8_ROUTE_B_LOADER_H
#define Z8_ROUTE_B_LOADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_ROUTEB_STATE_VA           0x0A11725180ULL /* Exact 128 B (0x0A11725180..51FF) */
#define Z8_ROUTEB_MAGIC              0x3142525Au     /* 'ZRB1'                           */
#define Z8_ROUTEB_VERSION            1u

/* ROM-verified exact QData byte lengths & DSP Pool offsets (z8-c311-main.bin C3.11) */
#define Z8_ROUTEB_VEH_BYTES          1042864u        /* 0x0FE9B0: Vehicle Slot 32 (+0xC70000) */
#define Z8_ROUTEB_ANI_BYTES          1083248u        /* 0x108770: Animal  Slot 31 (+0xDF0000) */
#define Z8_ROUTEB_STAGING_OFF        0x00AF0000u     /* Unused Slot 3 (1.5 MiB = 1,572,864 B) */
#define Z8_ROUTEB_VEH_OFF            0x00C70000u     /* Slot 32 Vehicle QData base            */
#define Z8_ROUTEB_ANI_OFF            0x00DF0000u     /* Slot 31 Animal  QData base            */

/* ROM-verified NeuPro-S Registry offsets & task counts */
#define Z8_ROUTEB_VEH_REG0_OFF       0x00003100u
#define Z8_ROUTEB_VEH_REG1_OFF       0x000414C0u
#define Z8_ROUTEB_VEH_REG2_OFF       0x000C4700u
#define Z8_ROUTEB_ANI_REG0_OFF       0x000033C0u
#define Z8_ROUTEB_ANI_REG1_OFF       0x00041780u
#define Z8_ROUTEB_ANI_REG2_OFF       0x000C4E00u

typedef enum z8_routeb_model_state {
    Z8_RB_ST_NONE       = 0u, /* File absent -> stock ROM QData kept untouched */
    Z8_RB_ST_COMMITTED  = 1u, /* Validated & committed cleanly to target slot  */
    Z8_RB_ST_REJECTED   = 2u, /* Present on card, failed validation (stock OK) */
    Z8_RB_ST_SKIPPED    = 3u  /* Skipped due to SAFE.FLAG / pool not ready     */
} z8_routeb_model_state_t;

typedef enum z8_routeb_err {
    Z8_RB_ERR_OK              = 0u,
    Z8_RB_ERR_SAFE_BYPASS     = 1u,
    Z8_RB_ERR_POOL_NOT_READY  = 2u,
    Z8_RB_ERR_NO_BOUNCE       = 3u,
    Z8_RB_ERR_OPEN_FAIL       = 4u,
    Z8_RB_ERR_READ_FAIL       = 5u,
    Z8_RB_ERR_BAD_MANIFEST    = 6u,
    Z8_RB_ERR_SIZE_MISMATCH   = 7u,
    Z8_RB_ERR_CRC_MISMATCH    = 8u,
    Z8_RB_ERR_BAD_QDATA_HDR   = 9u,
    Z8_RB_ERR_BAD_REG_MAGIC   = 10u,
    Z8_RB_ERR_REG_RELOCATED   = 11u,
    Z8_RB_ERR_BAD_HW_CAPS     = 12u,
    Z8_RB_ERR_BAD_TASK_COUNT  = 13u,
    Z8_RB_ERR_BAD_REG_BOUNDS  = 14u,
    Z8_RB_ERR_TARGET_RELOCATED= 15u
} z8_routeb_err_t;

/* Flags in Z8RouteBState.flags */
#define Z8_RB_FLAG_TEMP_BOUNCE       (1u << 0)
#define Z8_RB_FLAG_HUB_BOUNCE        (1u << 1)
#define Z8_RB_FLAG_SAFE_FILE_FOUND   (1u << 2)
#define Z8_RB_FLAG_STANDBY_OR_NF     (1u << 3)

typedef struct z8_route_b_state {
    /* 0x00..0x3F (64 B) */
    uint32_t magic;                /* +0x00: 'ZRB1' (0x3142525A)                   */
    uint32_t version;              /* +0x04: 1                                     */
    uint32_t hook_calls;           /* +0x08: total calls to 0x40FE86D0 hook        */
    uint32_t card_drive;           /* +0x0C: 'A' (0x41), 'B' (0x42), or 0          */
    uint32_t safe_bypass_skips;    /* +0x10: skipped due to SAFE.FLAG / standby    */
    uint32_t pool_not_ready_skips; /* +0x14: skipped due to fw_loaded/pool invalid */
    uint32_t veh_state;            /* +0x18: z8_routeb_model_state_t (Slot 32)     */
    uint32_t ani_state;            /* +0x1C: z8_routeb_model_state_t (Slot 31)     */
    uint32_t veh_crc32;            /* +0x20: IEEE CRC32 of committed Vehicle QData */
    uint32_t ani_crc32;            /* +0x24: IEEE CRC32 of committed Animal QData  */
    uint32_t veh_bytes;            /* +0x28: committed Vehicle bytes (1,042,864)   */
    uint32_t ani_bytes;            /* +0x2C: committed Animal  bytes (1,083,248)   */
    uint32_t last_err;             /* +0x30: z8_routeb_err_t                       */
    uint32_t elapsed_us;           /* +0x34: elapsed microseconds of last hook run */
    uint32_t fw_clean_chunks;      /* +0x38: <= 512 KiB FW_CLEAN chunks issued     */
    uint32_t staging_zeroed;       /* +0x3C: 1 once +0xAF0000 zeroed post-copy     */

    /* 0x40..0x7F (64 B) */
    uint64_t dsp_pool_base;        /* +0x40: sampled *(u64*)0x0A02E803E0           */
    uint64_t veh_dst_va;           /* +0x48: dsp_pool + 0xC70000                   */
    uint64_t ani_dst_va;           /* +0x50: dsp_pool + 0xDF0000                   */
    uint32_t veh_has_manifest;     /* +0x58: 1 if QDATA_VEH.BIN wrapped in 'Z8M1'  */
    uint32_t ani_has_manifest;     /* +0x5C: 1 if QDATA_ANI.BIN wrapped in 'Z8M1'  */
    uint32_t veh_err;              /* +0x60: Vehicle-specific z8_routeb_err_t      */
    uint32_t ani_err;              /* +0x64: Animal-specific z8_routeb_err_t       */
    uint32_t flags;                /* +0x68: Z8_RB_FLAG_*                          */
    uint32_t reserved[5];          /* +0x6C..+0x7F                                 */
} Z8RouteBState;

_Static_assert(sizeof(Z8RouteBState) == 128u, "Z8RouteBState must be exact 128 B");
_Static_assert(offsetof(Z8RouteBState, dsp_pool_base) == 0x40u, "dsp_pool_base +0x40");

/* Testable platform ops (NULL on bare-metal EL1 -> direct ROM/hardware bindings) */
typedef struct z8_route_b_ops {
    int32_t  (*card_open)(void *user, const char *path, uint32_t flags, uint32_t attr);
    uint32_t (*card_read)(void *user, int32_t fd, void *dst, uint32_t bytes, uint32_t *got_out);
    uint32_t (*card_close)(void *user, int32_t fd);
    void     (*fw_clean)(void *user, void *addr, uint32_t bytes);
    void     (*dcache_civac)(void *user, void *addr, uint32_t bytes);
    void    *(*heap_alloc)(void *user, uint32_t bytes, uint32_t flags);
    void     (*heap_free)(void *user, void *ptr);
    int      (*is_standby_or_nf_safe)(void *user);
    int      (*get_pool_info)(void *user, uint64_t *out_pool_base, uint8_t *out_fw4, uint8_t *out_fw5, uint8_t *out_fault);
    uint32_t (*get_active_drive)(void *user); /* 0=auto, 1='A', 2='B' */
    uint64_t (*now_us)(void *user);
    void    *user;
} z8_route_b_ops_t;

/* Pure structural validator (0 = OK, else z8_routeb_err_t) */
uint32_t z8_route_b_validate_qdata(const uint8_t *buf, uint32_t len, int is_animal);

#ifdef Z8_AI_HUB_HOST_TEST
/* Testable core routine (host ASan/UBSan suite with custom ops) */
void z8_route_b_run_with_ops(
    void                   *slot29_req,
    uint32_t                slot29_req_len,
    volatile Z8RouteBState *rb,
    const z8_route_b_ops_t *ops
);
#endif

/* Bare-metal Stage 1 Hook at 0x40FE86D0 (replaces bl 0x40D2B8B8):
 * Preserves x0 = slot29_req, w1 = 0x48, invokes original 0x40D2B8B8(x0, w1) on exit. */
void z8_route_b_pre_slot29_hook(void *slot29_req, uint32_t slot29_req_len);

#ifdef __cplusplus
}
#endif

#endif /* Z8_ROUTE_B_LOADER_H */
