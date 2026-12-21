/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.22 / r105 Pure-EL1)
 * Face Sample Thumbnail Vault (FACETHM.BIN), Rich Per-Sample Quality Metadata,
 * Lossless 24-Bit PC-Viewable BMP Export (FENESTRA/FACES/), and 600x380
 * Flagship Nikon Visual Sample Inspector Wall ABI.
 *
 * HARD INVARIANTS:
 *   - 0 writable .data/.bss globals in ROM.
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 ARMv8.2+, 0 LL/SC.
 *   - 0 card/file I/O on GUI or display threads (all card I/O on CPU2 worker).
 *   - 0 B heap used when SAFE.FLAG / dormant.
 *   - Strict non-overlapping DRAM control block at 0x0A11724800 (256 B, 'ZFV1').
 */
#ifndef Z8_FACE_VAULT_H
#define Z8_FACE_VAULT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Shared Control Block & Vault Constants
 * ============================================================================ */

#define Z8_FACE_VAULT_CTRL_VA      UINT64_C(0x0A11724800) /* Free reserve below 0xA11724A00 */
#define Z8_FACE_VAULT_CTRL_MAGIC   UINT32_C(0x3156465A)   /* 'ZFV1' */
#define Z8_FACE_VAULT_CTRL_VER     1u

#define Z8_FACE_VAULT_MAGIC        UINT32_C(0x5646385A)   /* 'Z8FV' */
#define Z8_FACE_VAULT_VERSION      1u

#define Z8_FACE_VAULT_PERSONS      8u   /* Mirrors 8 UI VIP person slots */
#define Z8_FACE_VAULT_CORE_SLOTS   4u   /* 0=Front, 1=Left, 2=Right, 3=Extra */
#define Z8_FACE_VAULT_ADAPT_SLOTS  4u   /* 4..7 = Auto-learned shadow bank #1..#4 */
#define Z8_FACE_VAULT_SLOTS        8u   /* Total slots per person */

#define Z8_FACE_THUMB_W            64u
#define Z8_FACE_THUMB_H            64u
#define Z8_FACE_THUMB_PIXELS       (Z8_FACE_THUMB_W * Z8_FACE_THUMB_H) /* 4,096 px */

/* Standard 24-bit uncompressed Windows BMP size for 64x64 lossless export */
#define Z8_FACE_BMP24_BYTES        (54u + Z8_FACE_THUMB_W * Z8_FACE_THUMB_H * 3u) /* 12,342 B */

/* Flagship Nikon Sample Inspector Wall RGBA8 canvas dimensions */
#define Z8_FACE_INSP_W             600u
#define Z8_FACE_INSP_H             380u
#define Z8_FACE_INSP_BYTES         (Z8_FACE_INSP_W * Z8_FACE_INSP_H * 4u) /* 912,000 B */

/* Sample source classification */
#define Z8_FSRC_FRONT              0u /* 正面锚点 */
#define Z8_FSRC_LEFT               1u /* 左侧面 */
#define Z8_FSRC_RIGHT              2u /* 右侧面 */
#define Z8_FSRC_EXTRA              3u /* 补充角度 */
#define Z8_FSRC_AUTO_LEARN         4u /* 自动补充学习 */

/* Sample quality / focus / backend validity bitflags */
#define Z8_FSF_HW_EYE_LOCK         (1u << 0) /* Nikon SubjectDb eye locked at capture */
#define Z8_FSF_BOTH_EYES           (1u << 1) /* Both LEyeInd + REyeInd locked         */
#define Z8_FSF_LAND5_OK            (1u << 2) /* 5-point LAND5 alignment succeeded     */
#define Z8_FSF_OCCL_PASS           (1u << 3) /* HW + visual anti-occlusion passed     */
#define Z8_FSF_HAS_FACENP          (1u << 4) /* FACENP_V2 128-D feature present       */
#define Z8_FSF_HAS_A1A             (1u << 5) /* A1a 128-D feature present             */
#define Z8_FSF_HAS_LEGACY          (1u << 6) /* Legacy r3 feature present             */
#define Z8_FSF_MANUAL_CAP          (1u << 7) /* Captured manually via OK / S2 shutter */

/* Overall sample grade */
#define Z8_FGRADE_WEAK             0u /* 偏弱 / 建议重拍 */
#define Z8_FGRADE_GOOD             1u /* 良 (可用)       */
#define Z8_FGRADE_EXCELLENT        2u /* 优 (推荐基准)   */

/* ============================================================================
 * 2. On-Card Binary Vault Structures (FENESTRA/FACETHM.BIN, Exact 528,448 B)
 * ============================================================================ */

typedef struct z8_face_sample_meta {
    uint8_t  valid;          /* +0x00: 1 = photo + metadata valid              */
    uint8_t  source;         /* +0x01: Z8_FSRC_* (0..4)                        */
    uint8_t  focus_flags;    /* +0x02: Z8_FSF_* bitmask                        */
    uint8_t  quality_grade;  /* +0x03: Z8_FGRADE_* (0..2)                      */
    uint16_t sharpness;      /* +0x04: integer Laplacian sharpness (0..999)    */
    uint16_t face_px;        /* +0x06: face width in LiveView px at capture    */
    int16_t  yaw_deg;        /* +0x08: estimated yaw deg (-60..+60)            */
    int16_t  anchor_sim_q15; /* +0x0A: cosine sim vs frontal anchor (Q15)      */
    uint8_t  hw_eye_cnt;     /* +0x0C: Nikon SubjectDb locked eye count (0..2) */
    uint8_t  flip_err_q8;    /* +0x0D: H-flip symmetry error (lower = cleaner) */
    uint8_t  eye_std_min;    /* +0x0E: min eye-region Y std-dev                */
    uint8_t  reserved0;      /* +0x0F: 0                                       */
    uint32_t capture_seq;    /* +0x10: monotonic capture sequence              */
    uint8_t  reserved[44];   /* +0x14..+0x3F: zero                             */
} Z8FaceSampleMeta;

_Static_assert(sizeof(Z8FaceSampleMeta) == 64u, "Z8FaceSampleMeta must be 64 B");

typedef struct z8_face_sample_entry {
    Z8FaceSampleMeta meta;                        /* 64 B */
    uint16_t         rgb565[Z8_FACE_THUMB_PIXELS]; /* 8,192 B (64x64 RGB565 LE) */
} Z8FaceSampleEntry;

_Static_assert(sizeof(Z8FaceSampleEntry) == 8256u, "Z8FaceSampleEntry must be 8,256 B");

typedef struct z8_face_vault_header {
    uint32_t magic;          /* +0x00: 'Z8FV'                                  */
    uint32_t version;        /* +0x04: 1                                       */
    uint32_t total_bytes;    /* +0x08: sizeof(Z8FaceVault) = 528,448           */
    uint32_t crc32;          /* +0x0C: IEEE CRC32 over entries[0..7][0..7]     */
    uint32_t seq;            /* +0x10: monotonic mutation sequence             */
    uint32_t capture_seq;    /* +0x14: monotonic sample capture counter        */
    uint32_t reserved[10];   /* +0x18..+0x3F: zero                             */
} Z8FaceVaultHeader;

_Static_assert(sizeof(Z8FaceVaultHeader) == 64u, "Z8FaceVaultHeader must be 64 B");

typedef struct z8_face_vault {
    Z8FaceVaultHeader hdr;
    Z8FaceSampleEntry entries[Z8_FACE_VAULT_PERSONS][Z8_FACE_VAULT_SLOTS];
} Z8FaceVault;

_Static_assert(sizeof(Z8FaceVault) == 528448u, "Z8FaceVault must be 528,448 B");

/* ============================================================================
 * 3. Cross-CPU Control Block (Boot-Cleared DRAM @ 0x0A11724800, Exact 256 B)
 * ============================================================================ */

typedef struct z8_face_vault_ctrl {
    uint32_t magic;               /* +0x00: 'ZFV1'                                */
    uint32_t version;             /* +0x04: 1                                     */
    uint64_t vault_raw_va;        /* +0x08: raw heap alloc pointer (for free)     */
    uint64_t vault_ptr_va;        /* +0x10: 64B-aligned Z8FaceVault *             */
    uint64_t insp_heap_buf_va;    /* +0x18: on-demand 1,382,424 B RGBA8 canvas      */
    uint32_t vault_loaded;        /* +0x20: 1 once heap vault ready               */
    uint32_t vault_dirty_gen;     /* +0x24: bumped on vault mutation              */
    uint32_t vault_saved_gen;     /* +0x28: synced by CPU2 after card save        */
    uint32_t insp_active;         /* +0x2C: 1 = 600x380 Inspector Wall active     */
    uint32_t insp_person_slot;    /* +0x30: 0..7 inspected VIP slot               */
    uint32_t insp_sel_sample;     /* +0x34: 0..7 highlighted sample slot          */
    uint32_t insp_del_armed;      /* +0x38: 0=off, 1=armed via Trash, 2=armed via DISP */
    uint32_t insp_del_err;        /* +0x3C: 1 = cannot delete sole anchor         */
    uint32_t insp_dirty_seq;      /* +0x40: bumped on nav / delete / load         */
    uint32_t insp_reenter_enroll; /* +0x44: pending re-shoot person_slot+1        */
    uint64_t bmp_dirty_mask;      /* +0x48: bit (p*8+s) = rewrite/unlink BMP      */
    uint8_t  insp_seen_lv;        /* +0x50: 1 once Shooting LV observed           */
    uint8_t  insp_nav_prev_lo;    /* +0x51: reserved (superseded by 16-bit +0x56) */
    uint8_t  last_cap_valid;      /* +0x52: 1 = recent enroll thumb ready for HUD */
    uint8_t  last_cap_person;     /* +0x53: 0..7                                  */
    uint8_t  last_cap_slot;       /* +0x54: 0..7                                  */
    uint8_t  insp_s2_latched;     /* +0x55: 1 = S2 pressed inside inspector       */
    uint16_t insp_nav_prev;       /* +0x56..+0x57: 16-bit key edge bits           */
    uint32_t bmp_exports_ok;      /* +0x58: cumulative BMP exports                */
    uint32_t vault_saves_ok;      /* +0x5C: cumulative FACETHM.BIN saves          */
    uint32_t reserved[40];        /* +0x60..+0xFF: zero                           */
} Z8FaceVaultCtrl;

_Static_assert(sizeof(Z8FaceVaultCtrl) == 256u, "Z8FaceVaultCtrl must be 256 B");

#if defined(V71R7_HOST_TEST) || defined(Z8_FACEPRIO_HOST_TEST) || defined(Z8_ENROLL_HOST_TEST)
extern Z8FaceVaultCtrl z8_face_vault_host_ctrl;
static inline volatile Z8FaceVaultCtrl *z8_face_vault_ctrl(void) {
    return &z8_face_vault_host_ctrl;
}
#else
static inline volatile Z8FaceVaultCtrl *z8_face_vault_ctrl(void) {
    return (volatile Z8FaceVaultCtrl *)(uintptr_t)Z8_FACE_VAULT_CTRL_VA;
}
#endif

/* ============================================================================
 * 4. Inspector View Snapshot & Public APIs (Pure Integer, 0 FP, 0 SIMD)
 * ============================================================================ */

/* Read-only person metadata passed to pure renderer (decouples host tests from DRAM!) */
typedef struct z8_face_insp_person_info {
    uint8_t  valid;
    uint8_t  enabled;
    uint8_t  angle_count;     /* Core anchor count in FACEGAL2 (0..4)        */
    uint8_t  adaptive_count;  /* Shadow adaptive count in FACEGAL2 (0..4)    */
    uint8_t  facenp_cnt;
    uint8_t  a1a_cnt;
    uint8_t  legacy_cnt;
    uint8_t  _pad0;
    char     label[16];
} Z8FaceInspPersonInfo;

/* Vault core APIs (z8_face_vault.c -> .face_vault bank) */
Z8FaceVaultCtrl *z8_face_vault_ctrl_ensure_init(void);
void             z8_face_vault_reset_dormant(void);
Z8FaceVault     *z8_face_vault_get(int alloc_if_missing);

uint32_t z8_face_vault_crc32(const uint8_t *buf, uint32_t len);
void     z8_face_vault_init(Z8FaceVault *v);
void     z8_face_vault_seal_crc(Z8FaceVault *v);
int      z8_face_vault_verify_crc(const Z8FaceVault *v);
uint8_t  z8_face_vault_eval_grade(const Z8FaceSampleMeta *m, uint32_t sample_slot);

/* Pure-integer BT.601 NV12 ROI -> 64x64 RGB565 portrait thumbnail cropper */
int z8_face_vault_pack_rgb565_from_nv12(
    const uint8_t *y_plane,
    const uint8_t *uv_plane,
    int32_t        roi_w,
    int32_t        roi_h,
    int32_t        face_x0,
    int32_t        face_y0,
    int32_t        face_x1,
    int32_t        face_y1,
    uint16_t       out_rgb565[Z8_FACE_THUMB_PIXELS]
);

/* Record a newly captured or auto-learned face sample + metadata into vault */
int z8_face_vault_record_sample(
    Z8FaceVault            *v,
    uint32_t                person_slot,
    uint32_t                sample_slot,
    const Z8FaceSampleMeta *meta_in,
    const uint16_t          rgb565[Z8_FACE_THUMB_PIXELS]
);

/* Mirror FACEGAL2 person ops (1..7) onto Z8FaceVault in lock-step */
int z8_face_vault_apply_op(Z8FaceVault *v, uint32_t op, uint32_t arg, uint64_t *dirty_bmp_mask);

/* Pure-integer standard 24-bit lossless Windows BMP encoder (exact 12,342 B) */
uint32_t z8_face_vault_encode_bmp24(const uint16_t rgb565[Z8_FACE_THUMB_PIXELS],
                                    uint8_t *out_bmp_12342);

/* Format relative FENESTRA path e.g. "FACES\\P1_0_FRONT.BMP" */
void z8_face_vault_bmp_relpath(uint32_t person_slot, uint32_t sample_slot, char out[32]);

/* Inspector lifecycle & key controller (z8_face_inspector.c -> .face_vault bank) */
void z8_face_insp_open(uint32_t person_slot);
void z8_face_insp_close(void);
int  z8_face_insp_is_active(void);

/* Returns 1 if inspector consumed/handled keys; sets *out_reenter_slot >= 0 if OK/S2 requests re-shoot */
int z8_face_insp_handle_keys(
    int            in_lv,
    const uint8_t *raw_body,
    uint32_t      *decoded_words,
    int32_t       *out_reenter_slot,
    uint32_t      *out_del_gal_arg
);

/* Pure 600x380 Flagship Nikon Sample Inspector Wall renderer (host-testable!) */
void z8_face_insp_render_rgba(
    const Z8FaceVault          *vault,
    const Z8FaceInspPersonInfo *pinfo,
    uint32_t                    person_slot,
    uint32_t                    sel_sample,
    uint32_t                    del_armed,
    uint32_t                    del_err,
    uint8_t                    *rgba_out
);

/* Ultra-thin live_ui.c scene bridge for 600x380 Inspector Wall (bare-metal ARM64) */
int  z8_face_insp_compose_scene_img(uint32_t status,
                                    uint8_t **out_scene_data,
                                    uint32_t *out_scene_cap,
                                    uint32_t *out_scene_bytes);
void z8_face_insp_release_heap_buf(void);

/* Shared font20 & stock-icon drawer exported by z8_enroll_hud_card.c (0 duplicate .rodata!) */
#define Z8_FACE_ICON_WARN   0u
#define Z8_FACE_ICON_OK     1u
#define Z8_FACE_ICON_DISP   2u
#define Z8_FACE_ICON_TRASH  3u
#define Z8_FACE_ICON_MENU   4u
#define Z8_FACE_ICON_STAR   5u
#define Z8_FACE_ICON_COUNT  6u

void z8_face_corners(uint8_t *,int,int,int,int,int,int,int,int,uint32_t);
void z8_face_text_rgb(uint8_t *,uint32_t,uint32_t,int,int,int,const char *,int,uint8_t,uint8_t,uint8_t);
void z8_face_text(uint8_t *,uint32_t,uint32_t,int,int,int,const char *,int,uint8_t);
int z8_face_width(const char *,int);
int z8_face_icon_width(unsigned id);
int z8_face_icon(uint8_t *rgba,uint32_t w,uint32_t h,int x,int y,unsigned id,
                 uint8_t r,uint8_t g,uint8_t b);
void     z8_font20_draw_utf8_buf(uint8_t *rgba, uint32_t w, uint32_t h,
                                 int32_t x, int32_t y, int32_t max_x,
                                 const char *s, int32_t tracking_delta,
                                 uint8_t r, uint8_t g, uint8_t b);
uint32_t z8_font20_measure_utf8(const char *s, int32_t tracking_delta);

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACE_VAULT_H */
