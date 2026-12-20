/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 — Track 5: Z8FaceVault Auto-Migration Engine (V3 -> V4 / V5)
 *
 * Eliminates 0x9 (Z8_FACE_BAUDIT_LEGACY_UNBOUND | Z8_FACE_BAUDIT_FN_MISMATCH)
 * gallery invalidation on FACENP model upgrades with ZERO user re-shoot by
 * re-extracting embeddings from strictly read-only enrollment thumbnails
 * (supports both 156x156 P0FaceVault156 and native 64x64 Z8FaceVault).
 *
 * Bare-metal Cortex-A53 EL1 contract:
 *   - Pure freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align)
 *   - 0 writable .data/.bss globals
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 LL/SC (only acquire/release/seq_cst load/store + dmb)
 *   - 0 heap allocations, 0 libc dependencies
 *   - Strict const read-only access to vault raw image bytes (SHA-256 bit-for-bit invariant)
 */
#ifndef P0_VAULT_AUTO_MIGRATE_H
#define P0_VAULT_AUTO_MIGRATE_H

#include <stddef.h>
#include <stdint.h>
#include "z8_face_geom_v2.h"
#include "z8_face_vault.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. High-Resolution 156x156 Enrollment Thumbnail Vault ABI (Read-Only Source)
 * ============================================================================ */

#define P0_VAULT156_MAGIC          UINT32_C(0x36353156) /* 'V156' */
#define P0_VAULT156_VERSION        1u
#define P0_VAULT156_W              156u
#define P0_VAULT156_H              156u
#define P0_VAULT156_PIXELS         (P0_VAULT156_W * P0_VAULT156_H) /* 24,336 px */

#define P0_VAULT_PXFMT_RGB565      1u

typedef struct p0_vault156_entry {
    Z8FaceSampleMeta meta;                        /* 64 B */
    uint16_t         rgb565[P0_VAULT156_PIXELS];  /* 48,672 B (156x156 RGB565 LE) */
} P0FaceVault156Entry;

_Static_assert(sizeof(P0FaceVault156Entry) == (64u + 156u * 156u * 2u),
               "P0FaceVault156Entry size mismatch");

typedef struct p0_vault156_header {
    uint32_t magic;       /* +0x00: 'V156'                                 */
    uint32_t version;     /* +0x04: 1                                      */
    uint32_t thumb_w;     /* +0x08: 156                                    */
    uint32_t thumb_h;     /* +0x0C: 156                                    */
    uint32_t pixel_fmt;   /* +0x10: P0_VAULT_PXFMT_RGB565                  */
    uint32_t total_bytes; /* +0x14: sizeof(P0FaceVault156)                 */
    uint32_t crc32;       /* +0x18: IEEE CRC32 over entries[0..7][0..7]    */
    uint32_t seq;         /* +0x1C: monotonic mutation sequence            */
    uint32_t capture_seq; /* +0x20: monotonic sample capture counter       */
    uint32_t reserved[7]; /* +0x24..+0x3F: zero                            */
} P0FaceVault156Header;

_Static_assert(sizeof(P0FaceVault156Header) == 64u, "P0FaceVault156Header must be 64 B");

typedef struct p0_face_vault_156 {
    P0FaceVault156Header hdr;
    P0FaceVault156Entry  entries[Z8_FACE_VAULT_PERSONS][Z8_FACE_VAULT_SLOTS];
} P0FaceVault156;

/* Strictly read-only view abstracting either 156x156 P0FaceVault156 or 64x64 Z8FaceVault */
typedef enum p0_vault_src_kind {
    P0_VAULT_SRC_NONE = 0u,
    P0_VAULT_SRC_64   = 1u,
    P0_VAULT_SRC_156  = 2u
} P0VaultSrcKind;

typedef struct p0_vault_ro_view {
    uint32_t              kind; /* P0VaultSrcKind */
    const Z8FaceVault    *v64;  /* Strictly const: NEVER mutated */
    const P0FaceVault156 *v156; /* Strictly const: NEVER mutated */
} P0VaultReadOnlyView;

/* ============================================================================
 * 2. Migration Configuration, Extractor Callback & Telemetry Report
 * ============================================================================ */

/* Valid L2 norm^2 range for quantized Q7 embeddings (matches z8_faceprio_worker.c:5163) */
#define P0_MIG_NORM2_MIN           8000u
#define P0_MIG_NORM2_MAX           26000u

typedef enum p0_mig_status {
    P0_MIG_OK                  =  0, /* All enabled VIPs migrated cleanly; 0x9 = 0; CRC32 OK */
    P0_MIG_PARTIAL             =  1, /* >=1 VIP migrated; non-fatal slot faults degraded cleanly */
    P0_MIG_ALREADY_CURRENT     =  2, /* Gallery already matches target FACENP fingerprint */
    P0_MIG_ERR_ARGS            = -1, /* Null pointer or invalid parameters */
    P0_MIG_ERR_BAD_GALLERY     = -2, /* Source gallery magic/version/CRC invalid */
    P0_MIG_ERR_BAD_VAULT       = -3, /* Vault header magic/version/size invalid */
    P0_MIG_ERR_VAULT_CRC       = -4, /* Vault CRC32 mismatch (when fail-closed enabled) */
    P0_MIG_ERR_NO_VIP_MIGRATED = -5  /* No enabled VIP could migrate even 1 valid core slot */
} P0MigStatus;

/* Per-VIP migration status flags */
#define P0_MIG_VIP_OK              (1u << 0) /* >= 1 core slot migrated & bundle stamped */
#define P0_MIG_VIP_DISABLED        (1u << 1) /* VIP disabled in gallery */
#define P0_MIG_VIP_HAS_SHADOW      (1u << 2) /* >= 1 shadow slot migrated */
#define P0_MIG_VIP_SLOT_FAULT      (1u << 3) /* >= 1 core or shadow slot skipped due to fault */
#define P0_MIG_VIP_NO_CORE         (1u << 4) /* 0 core slots succeeded; kept A1A fallback only */

/* Callback invoked to extract a target-model FACENP Q7 embedding from a read-only thumbnail.
 * Returns 0 on success (out_embed[0..target_embed_dim-1] populated), non-zero on failure. */
typedef int (*p0_vault_extract_fn_t)(
    void                   *user_ctx,
    const uint16_t         *thumb_rgb565,
    uint32_t                thumb_w,
    uint32_t                thumb_h,
    const Z8FaceSampleMeta *meta,
    uint32_t                person_idx,
    uint32_t                sample_slot,
    uint32_t                target_facenp_fp,
    uint32_t                target_embed_dim,
    int8_t                 *out_embed
);

typedef struct p0_vault_migrate_cfg {
    uint32_t target_facenp_fp;           /* New FACENP model CRC32 fingerprint (V4 / V5) */
    uint32_t target_a1a_fp;              /* Active A1A fingerprint (stamped into ZFB2) */
    uint32_t target_land5_fp;            /* Active LAND5 fingerprint (stamped into ZFB2) */
    uint32_t target_embed_dim;           /* 64 or 128 (default 128) */
    uint8_t  migrate_shadow_slots;       /* 1 = also re-extract shadow adaptive slots 4..7 */
    uint8_t  allow_partial_on_vault_crc; /* 0 = fail-closed on vault CRC error, 1 = per-slot check */
    uint8_t  force_remigrate;            /* 1 = re-extract even if fingerprint already matches */
    uint8_t  _pad0;
} P0VaultMigrateCfg;

typedef struct p0_vault_migrate_report {
    int32_t  status;                     /* P0MigStatus */
    uint32_t prev_facenp_fp;
    uint32_t new_facenp_fp;
    uint32_t vips_total;
    uint32_t vips_enabled;
    uint32_t vips_migrated;
    uint32_t vips_failed;
    uint32_t core_slots_attempted;
    uint32_t core_slots_migrated;
    uint32_t core_slots_corrupt;
    uint32_t core_slots_infer_failed;
    uint32_t shadow_slots_attempted;
    uint32_t shadow_slots_migrated;
    uint32_t shadow_slots_corrupt;
    uint32_t shadow_slots_infer_failed;
    uint32_t pre_audit_0x9_count;        /* VIPs with 0x9 / FN mismatch BEFORE migration */
    uint32_t post_audit_0x9_count;       /* VIPs with 0x9 / FN mismatch AFTER migration */
    uint32_t post_fn_valid_mask;         /* Bitmask of enabled VIPs with fn_match == 1 */
    uint32_t post_crc_valid;             /* 1 if migrated gallery passes IEEE CRC32 */
    uint32_t vault_crc_valid;            /* 1 if read-only vault passed IEEE CRC32 */
    uint8_t  vip_flags[Z8_FACE_VAULT_PERSONS]; /* P0_MIG_VIP_* per VIP */
} P0VaultMigrateReport;

/* ============================================================================
 * 3. Lock-Free Multi-Reader / Single-Writer Atomic Gallery Store (0 LL/SC!)
 *    Uses pure ARMv8.0 acquire/release + seq_cst fence hazard pinning.
 *    100% C11 & TSan data-race-free; 0 mutexes, 0 CAS, 0 LL/SC, 0 globals.
 * ============================================================================ */

#define P0_GAL_STORE_MAX_READERS   8u
#define P0_GAL_PIN_NONE            UINT32_C(0xFFFFFFFF)

typedef struct p0_gallery_atomic_store {
    Z8FaceGalleryV2 *slots;        /* Caller-owned array of slot_count >= 2 galleries */
    uint32_t         slot_count;   /* >= 2 (recommended >= active_readers + 2) */
    uint32_t         active_idx;   /* Atomic: currently published consistent slot */
    uint32_t         publish_seq;  /* Atomic: monotonic publish generation */
    uint32_t         writer_busy;  /* Atomic: single-writer serialization guard */
    uint32_t         reader_pin[P0_GAL_STORE_MAX_READERS]; /* Atomic per-reader hazard pin */
} P0GalleryAtomicStore;

/* ============================================================================
 * 4. Public APIs
 * ============================================================================ */

/* 156x156 Vault helpers (for staging / verification; migration never writes to vault!) */
uint32_t p0_vault_crc32(const uint8_t *buf, uint32_t len);
void     p0_vault156_init(P0FaceVault156 *v);
void     p0_vault156_seal_crc(P0FaceVault156 *v);
int      p0_vault156_verify_crc(const P0FaceVault156 *v);
int      p0_vault156_record_sample(
    P0FaceVault156         *v,
    uint32_t                person_slot,
    uint32_t                sample_slot,
    const Z8FaceSampleMeta *meta_in,
    const uint16_t          rgb565[P0_VAULT156_PIXELS]
);

void p0_vault_view_from_v64(const Z8FaceVault *v64, P0VaultReadOnlyView *out);
void p0_vault_view_from_v156(const P0FaceVault156 *v156, P0VaultReadOnlyView *out);

/* Returns 1 if gallery has FACENP fingerprint / 0x9 mismatch requiring migration */
int p0_vault_auto_migrate_needed(
    const Z8FaceGalleryV2 *gal,
    uint32_t               target_facenp_fp,
    uint32_t               target_a1a_fp,
    uint32_t               target_land5_fp,
    uint32_t               target_embed_dim
);

/* Pure staged migration: reads src_gal + const vault -> writes dst_staging_gal.
 * NEVER mutates src_gal or vault. Seals CRC32 on dst_staging_gal on success/partial. */
int p0_vault_auto_migrate_run(
    const Z8FaceGalleryV2    *src_gal,
    const P0VaultReadOnlyView *vault_ro,
    const P0VaultMigrateCfg  *cfg,
    p0_vault_extract_fn_t     extract_fn,
    void                     *extract_ctx,
    Z8FaceGalleryV2          *dst_staging_gal,
    P0VaultMigrateReport     *out_report
);

/* Convenience wrappers for 156x156 and 64x64 read-only vaults */
int p0_vault_auto_migrate_from_vault156(
    const Z8FaceGalleryV2   *src_gal,
    const P0FaceVault156    *vault156_ro,
    const P0VaultMigrateCfg *cfg,
    p0_vault_extract_fn_t    extract_fn,
    void                    *extract_ctx,
    Z8FaceGalleryV2         *dst_staging_gal,
    P0VaultMigrateReport    *out_report
);

int p0_vault_auto_migrate_from_vault64(
    const Z8FaceGalleryV2   *src_gal,
    const Z8FaceVault       *vault64_ro,
    const P0VaultMigrateCfg *cfg,
    p0_vault_extract_fn_t    extract_fn,
    void                    *extract_ctx,
    Z8FaceGalleryV2         *dst_staging_gal,
    P0VaultMigrateReport    *out_report
);

/* Atomic multi-reader / single-writer store APIs */
int p0_gal_store_init(
    P0GalleryAtomicStore  *store,
    Z8FaceGalleryV2       *slot_pool,
    uint32_t               slot_count,
    const Z8FaceGalleryV2 *initial_gal
);

const Z8FaceGalleryV2 *p0_gal_store_reader_acquire(
    P0GalleryAtomicStore *store,
    uint32_t              reader_id
);

void p0_gal_store_reader_release(
    P0GalleryAtomicStore *store,
    uint32_t              reader_id
);

uint32_t p0_gal_store_publish_seq(const P0GalleryAtomicStore *store);

/* Atomically migrates the active gallery in `store` into an unpinned free slot,
 * seals CRC32, and flips active_idx with release/seq_cst ordering.
 * Concurrent readers NEVER observe torn/partial state and NEVER crash. */
int p0_vault_auto_migrate_store(
    P0GalleryAtomicStore      *store,
    const P0VaultReadOnlyView *vault_ro,
    const P0VaultMigrateCfg   *cfg,
    p0_vault_extract_fn_t      extract_fn,
    void                      *extract_ctx,
    P0VaultMigrateReport      *out_report
);

#ifdef __cplusplus
}
#endif

#endif /* P0_VAULT_AUTO_MIGRATE_H */
