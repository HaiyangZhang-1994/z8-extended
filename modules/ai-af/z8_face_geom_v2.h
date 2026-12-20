/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / v2.1) HeadInd/FaceInd 3.8x Dual-Anchor Geometry,
 * Photo (384x256) & Video 16:9 (384x216) Square-Pixel Coordinate Mapping,
 * and Heap-Backed Multi-Pose Z8FaceGalleryV2 Public Interface.
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align),
 * ZERO FP, ZERO SIMD, ZERO writable .data/.bss in ROM.
 */
#ifndef Z8_FACE_GEOM_V2_H
#define Z8_FACE_GEOM_V2_H

#include "z8_ai_hub_abi.h"
#include "z8_subject_select_abi.h"
#include "z8_faceprio_abi.h"
#include "z8_reid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. v2.1 Photo / Video 16:9 Coordinate Space Configuration
 * ============================================================================ */

typedef struct z8_face_coord_cfg {
    int32_t cv_w;          /* SubjectDb coord width  (e.g. 384, 640, 1024)        */
    int32_t cv_h;          /* SubjectDb coord height (e.g. 256 Photo, 216 Video!) */
    int32_t lv_w;          /* Layer 0 NV12 width     (1024 LCD, 1280 EVF)         */
    int32_t lv_h;          /* Layer 0 NV12 height    (682/576 LCD, 852/720 EVF)   */
    int32_t cv_crop_y0;    /* Active CV vertical window start (auto-computed)     */
    int32_t cv_crop_h;     /* Active CV vertical window height (auto-computed)    */
    int32_t lv_crop_y0;    /* Active LV vertical window start (e.g. 53 or 66 bar) */
    int32_t lv_crop_h;     /* Active LV vertical window height (e.g. 576 or 720)  */
    uint8_t is_video_16_9; /* 1 if 16:9 video geometry (e.g. 384x216)                    */
    uint8_t rot_mode;      /* 0=landscape, 1=CW90 to upright (EXIF 6), 2=CCW90 (EXIF 8)  */
    uint8_t _pad[2];
} z8_face_coord_cfg_t;

/* Integer rectangle [x0, y0, x1, y1) in LiveView Layer 0 pixel coordinates */
typedef struct z8_rect_i32 {
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
} z8_rect_i32_t;

typedef enum z8_geom_status {
    Z8_GEOM_OK                 = 0,
    Z8_GEOM_SKIP_INACTIVE      = 1, /* Group empty/expired/invalid                 */
    Z8_GEOM_SKIP_BACK_OF_HEAD  = 2, /* HeadInd active but NO FaceInd -> 100% skip! */
    Z8_GEOM_SKIP_NO_FACE       = 3, /* Neither FaceInd nor HeadInd active          */
    Z8_GEOM_SKIP_TOO_SMALL     = 4  /* Face bbox < 4x4 in LV pixel space           */
} z8_geom_status_t;

typedef enum z8_geom_anchor_mode {
    Z8_GEOM_ANCHOR_NONE          = 0u,
    Z8_GEOM_ANCHOR_HEAD_DUAL     = 1u, /* FaceInd + HeadInd dual anchor (93.3%, 3.8x) */
    Z8_GEOM_ANCHOR_FACE_FALLBACK = 2u  /* HeadInd absent -> FaceInd shifted -16% up   */
} z8_geom_anchor_mode_t;

typedef struct z8_face_geom_result {
    int32_t               group_id;
    z8_geom_status_t      status;
    z8_geom_anchor_mode_t anchor_mode;
    z8_rect_i32_t         face_lv;          /* Raw mapped FaceInd box in LV pixels         */
    z8_rect_i32_t         head_lv;          /* Raw mapped HeadInd box (if HEAD_DUAL)       */
    z8_rect_i32_t         align_roi_48;     /* Tight square ROI for 48x48 5-pt aligner     */
    z8_rect_i32_t         fallback_roi_64;  /* Square-pixel ROI for 64x64 / 96x96 fallback */
    z8_face_crop_req_t    crop_req;         /* Drop-in request for z8_nv12_crop_face_64x64 */
    uint8_t               eyes_filtered;    /* 1 if (0,0) or implausible eyes were dropped */
    uint8_t               has_head;         /* 1 if HeadInd was active & consistent        */
    uint8_t               rot_mode;         /* Effective rot_mode (0/1/2) used for crop    */
    uint8_t               _pad[1];
} z8_face_geom_result_t;

/* Pure-integer check whether (cv_w, cv_h) represents a 16:9 video coordinate frame */
int z8_face_is_video_cv_dims(int32_t cv_w, int32_t cv_h);

/*
 * Initialize aspect-preserving square-pixel coordinate mapper for BOTH:
 *   - Photo 3:2 (384x256 / 640x426 -> 1024x682 LCD or 1280x852 EVF)
 *   - Video 16:9 (384x216 -> 1024x576 / 1280x720, OR letterboxed 1024x682 / 1280x852)
 * If explicit_lv_crop_h > 0, uses [explicit_lv_crop_y0, explicit_lv_crop_h] verbatim;
 * otherwise auto-computes centered active window with ZERO aspect distortion.
 */
uint8_t z8_face_resolve_rotation(
    uint8_t pose, const z8_face_geom_result_t *out,
    int32_t lx, int32_t ly, int32_t rx, int32_t ry);

int z8_face_coord_init(
    z8_face_coord_cfg_t *cfg,
    int32_t              cv_w,
    int32_t              cv_h,
    int32_t              lv_w,
    int32_t              lv_h,
    int32_t              explicit_lv_crop_y0,
    int32_t              explicit_lv_crop_h
);

/* Map a single SubjectPart center-rect into aspect-preserving LV pixel coordinates */
void z8_face_map_part_rect(
    const z8_subject_part_t   *part,
    const z8_face_coord_cfg_t *cfg,
    z8_rect_i32_t             *out_lv
);

/*
 * Resolve one SubjectGroup using the exact v2.1 real-Z8 verified crop anchor rule:
 *   1. Require active FaceInd (cat 0, state==2 && !expired) -> 100% skips back-of-head!
 *   2. If same group_id has active consistent HeadInd (cat 2), anchor vertical center
 *      and clamped scale to HeadInd (3.8x stabler, encompassing FaceInd).
 *   3. Else fall back to FaceInd shifted -16% up (clamped >= 0).
 *   4. Filter (0,0) & implausible LEye/REye coords and output both align_roi_48 &
 *      fallback_roi_64 + drop-in crop_req.
 * Optional `hub` updates telemetry counters if non-NULL.
 */
z8_geom_status_t z8_face_geom_resolve_group(
    const z8_subject_db_t     *db,
    uint32_t                   group_idx,
    const z8_face_coord_cfg_t *cfg,
    z8_face_geom_result_t     *out,
    volatile Z8AiHubState     *hub
);

/* Resolve all active FaceInd groups in SubjectDb into caller's output array (returns count) */
uint32_t z8_face_geom_collect_all(
    const z8_subject_db_t     *db,
    const z8_face_coord_cfg_t *cfg,
    z8_face_geom_result_t     *out_results,
    uint32_t                   max_results,
    volatile Z8AiHubState     *hub
);

/* ============================================================================
 * 2. Heap-Backed Multi-Pose Face Gallery V2 (16 Persons x 8 Templates, <= 17 KiB)
 *    NEVER placed at static 0x0A1171B980 (which only has 4,736 B before scratch)!
 * ============================================================================ */

#define Z8_FACE_GALLERY_V2_MAGIC     0x3246385Au /* 'Z8F2'                         */
#define Z8_FACE_GALLERY_V2_VERSION   2u
#define Z8_FACE_V2_MAX_PERSONS       16u
#define Z8_FACE_V2_MAX_TEMPLATES     8u          /* 8 multi-pose templates/person  */
#define Z8_FACE_V2_EMBED_MAX_DIM     128u        /* Supports both 64-D and 128-D!  */
#define Z8_FACE_V2_ADAPT_OFFSET      8u          /* persons[8..15] = shadow adaptive bank for VIP 0..7 */
#define Z8_FACE_V2_ADAPT_RANK_FLAG   0x80u       /* priority_rank = 0x80 | owner_idx on shadow slots   */
#define Z8_FACE_V2_LEGACY_BONUS_Q15  2621        /* +0.08 safety floor on untagged 0x00 legacy match   */

/* Pose tags for multi-pose templates */
#define Z8_FACE_POSE_FRONTAL         0u
#define Z8_FACE_POSE_YAW_LEFT        1u
#define Z8_FACE_POSE_YAW_RIGHT       2u
#define Z8_FACE_POSE_PITCH_UP        3u
#define Z8_FACE_POSE_PITCH_DOWN      4u
#define Z8_FACE_POSE_PROFILE_L       5u
#define Z8_FACE_POSE_PROFILE_R       6u
#define Z8_FACE_POSE_GLASSES_OR_HAT  7u

/* Per-person entry: 32 B header + 8 * 128 B = 1,056 B */
typedef struct z8_face_person_v2 {
    uint8_t  enabled;                                        /* +0x00              */
    uint8_t  priority_rank;                                  /* +0x01: 0=highest   */
    uint8_t  template_count;                                 /* +0x02: 0..8        */
    uint8_t  embed_dim;                                      /* +0x03: 64 or 128   */
    int32_t  custom_thresh_q15;                              /* +0x04: 0=global    */
    char     label[16];                                      /* +0x08..+0x17       */
    uint8_t  pose_tags[Z8_FACE_V2_MAX_TEMPLATES];            /* +0x18..+0x1F       */
    int8_t   templates[Z8_FACE_V2_MAX_TEMPLATES][Z8_FACE_V2_EMBED_MAX_DIM]; /* 1024B*/
} z8_face_person_v2_t;

_Static_assert(sizeof(z8_face_person_v2_t) == 1056u, "z8_face_person_v2_t must be 1,056 B");

/* Heap-backed Gallery V2: 128 B header + 16 * 1,056 B = 17,024 B (16.625 KiB << 200 KiB heap) */
typedef struct z8_face_gallery_v2 {
    uint32_t            magic;             /* +0x00: 'Z8F2'                        */
    uint32_t            version;           /* +0x04: 2                             */
    uint32_t            model_fingerprint; /* +0x08: model CRC32 / ID              */
    uint32_t            person_count;      /* +0x0C: 0..16                         */
    uint32_t            embed_dim;         /* +0x10: 64 or 128                     */
    uint32_t            max_templates;     /* +0x14: 8                             */
    uint32_t            crc32;             /* +0x18: IEEE CRC32 over persons[]     */
    uint32_t            flags;             /* +0x1C                                */
    uint32_t            reserved[24];      /* +0x20..+0x7F                         */
    z8_face_person_v2_t persons[Z8_FACE_V2_MAX_PERSONS]; /* +0x80..+0x427F         */
} Z8FaceGalleryV2;

_Static_assert(sizeof(Z8FaceGalleryV2) == 17024u, "Z8FaceGalleryV2 must be 17,024 B");
_Static_assert(offsetof(Z8FaceGalleryV2, persons) == 128u, "persons +0x80");

typedef struct z8_face_v2_match {
    int32_t person_idx;       /* 0..15 or -1 if rejected                           */
    int32_t best_tmpl_idx;    /* 0..7 winning template index, or -1                */
    int32_t best_sim_q15;     /* Top-1 cosine similarity in Q15 [-32768..32767]    */
    int32_t second_sim_q15;   /* Runner-up person cosine similarity in Q15         */
    uint8_t priority_rank;    /* Winning person's priority_rank (0 = highest)      */
    uint8_t best_pose_tag;    /* Pose tag of winning template                      */
    uint8_t _pad[2];
} z8_face_v2_match_t;

void z8_face_gallery_v2_init(Z8FaceGalleryV2 *gal, uint32_t embed_dim, uint32_t model_fp);
void z8_face_gallery_v2_seal_crc(Z8FaceGalleryV2 *gal);
int  z8_face_gallery_v2_verify_crc(const Z8FaceGalleryV2 *gal);

/* Zero-ABI-break composite model-bundle binding in Z8FaceGalleryV2.reserved[2..7]
 * (gal->crc32 covers persons[] only, so existing galleries stay 100% CRC-intact!) */
#define Z8_FACE_V2_BUNDLE_MAGIC         0x3242465Au /* 'ZFB2' */
#define Z8_FACE_V2_RSV_BUNDLE_MAGIC     2u
#define Z8_FACE_V2_RSV_A1A_FP           3u
#define Z8_FACE_V2_RSV_LAND5_FP         4u
#define Z8_FACE_V2_RSV_A1A_MASK         5u
#define Z8_FACE_V2_RSV_LAND5_MASK       6u
#define Z8_FACE_V2_RSV_BUNDLE_FLAGS     7u

#define Z8_FACE_BFLAG_A1A_BOUND         (1u << 0)
#define Z8_FACE_BFLAG_LAND5_BOUND       (1u << 1)

/* Composite bundle audit status bits */
#define Z8_FACE_BAUDIT_OK               0u
#define Z8_FACE_BAUDIT_FN_MISMATCH      (1u << 0)
#define Z8_FACE_BAUDIT_A1A_MISMATCH     (1u << 1)
#define Z8_FACE_BAUDIT_LAND5_MISMATCH   (1u << 2)
#define Z8_FACE_BAUDIT_LEGACY_UNBOUND   (1u << 3) /* Legacy gallery without 'ZFB2' stamp */

typedef struct z8_face_bundle_audit {
    uint8_t  fn_match;            /* 1 = FACENP fingerprint matches person */
    uint8_t  a1a_match;           /* 1 = A1A fingerprint matches (or unbound legacy + matched FN) */
    uint8_t  land5_match;         /* 1 = LAND5 fingerprint matches (or unbound legacy) */
    uint8_t  trusted_for_enroll;  /* 1 = safe for auto-supplement / target supplement */
    uint32_t status_flags;        /* Z8_FACE_BAUDIT_* bitmask */
} z8_face_bundle_audit_t;

void z8_face_gallery_v2_stamp_bundle(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    uint32_t         facenp_fp,
    uint32_t         a1a_fp,
    uint32_t         land5_fp
);

void z8_face_gallery_v2_audit_bundle(
    const Z8FaceGalleryV2  *gal,
    uint32_t                person_idx,
    uint32_t                facenp_fp,
    uint32_t                a1a_fp,
    uint32_t                land5_fp,
    z8_face_bundle_audit_t *out
);

/* Backward-compatible converter from static 4,480 B Z8FaceGallery v1 -> heap Z8FaceGalleryV2 */
int  z8_face_gallery_v2_from_v1(const z8_face_gallery_t *v1, Z8FaceGalleryV2 *v2);

/* Optional down-converter from 64-D Z8FaceGalleryV2 -> v1 (copies up to 4 templates/person) */
int  z8_face_gallery_v2_to_v1(const Z8FaceGalleryV2 *v2, z8_face_gallery_t *v1);

/* Append/update one multi-pose template for a person (up to 8 templates) */
int  z8_face_gallery_v2_add_template(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    const int8_t    *embed,
    uint8_t          pose_tag
);

/* Pure-integer scalar Q7->Q15 multi-pose cosine matching (supports 64-D and 128-D) */
void z8_face_gallery_v2_match_scalar(
    const Z8FaceGalleryV2 *gal,
    const int8_t          *embed,
    int32_t                global_thresh_q15,
    int32_t                margin_q15,
    z8_face_v2_match_t    *out_match
);

/* Backend-isolated matching (pose_tags high 2 bits: 0x40=FACENP_V2, 0x80=A1a, 0x00=legacy) */
int32_t z8_face_gallery_v2_score_anchor_only(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int32_t               *out_best_tmpl,
    int                   *out_used_legacy
);

/* r110/r126: Frontal anchor MAX similarity across Slot 0 + any Z8_FACE_TAG_FRONTAL_BIT slots */
int32_t z8_face_gallery_v2_score_slot0_anchor(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int                   *out_used_legacy
);

int32_t z8_face_gallery_v2_score_person_backend(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int32_t               *out_best_tmpl
);

int z8_face_gallery_v2_person_has_backend(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx,
    uint8_t                backend_tag
);

/* Shadow adaptive bank helpers (persons[8..15], 0 ABI break, immutable anchors untouched!) */
int     z8_face_gallery_v2_upsert_adaptive(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    const int8_t    *facenp_embed,
    const int8_t    *a1a_embed
);

/* Track 5 Tier-3: Same-Template Dual-Model Supplement & Shadow Enrollment Gate
 * Rejects 100% of cross-template-split impostors where FACENP matches template #i
 * and A1A matches a different template #j (i != j) with NO shared co-supported slot. */
typedef struct z8_face_v2_same_tmpl {
    int32_t matched_slot;  /* 0..3 shared pose/ring slot that passed BOTH models, or -1 */
    int32_t fn_sim_q15;    /* FACENP cosine Q15 on matched_slot */
    int32_t a1a_sim_q15;   /* A1A cosine Q15 on matched_slot */
    int32_t min_sim_q15;   /* min(fn_sim_q15, a1a_sim_q15) */
    uint8_t is_adaptive;   /* 0 = manual anchor slot 0..3, 1 = shadow adaptive slot 0..3 */
    uint8_t passed;        /* 1 = same-template dual-model gate passed */
    uint8_t _pad[2];
} z8_face_v2_same_tmpl_t;

int z8_face_gallery_v2_verify_same_template_dual(
    const Z8FaceGalleryV2  *gal,
    uint32_t                person_idx,
    const int8_t           *fn_embed,
    const int8_t           *a1a_embed,
    int32_t                 fn_thresh_q15,
    int32_t                 a1a_thresh_q15,
    int                     include_adaptive,
    z8_face_v2_same_tmpl_t *out
);

int32_t z8_face_gallery_v2_match_dual_same_template(
    const Z8FaceGalleryV2  *gal,
    const int8_t           *fn_embed,
    const int8_t           *a1a_embed,
    int32_t                 thresh_q15,
    int32_t                 margin_q15,
    int                     include_adaptive,
    z8_face_v2_same_tmpl_t *out
);

int z8_face_gallery_v2_upsert_adaptive_gated(
    Z8FaceGalleryV2        *gal,
    uint32_t                person_idx,
    const int8_t           *facenp_embed,
    const int8_t           *a1a_embed,
    int32_t                 fn_thresh_q15,
    int32_t                 a1a_thresh_q15,
    int32_t                 margin_q15,
    z8_face_v2_same_tmpl_t *out
);
uint32_t z8_face_gallery_v2_adaptive_angle_count(
    const Z8FaceGalleryV2 *gal,
    uint32_t               person_idx
);
int     z8_face_gallery_v2_reset_adaptive(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx
);
int     z8_face_gallery_v2_delete_sample(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    uint32_t         sample_slot
);

void z8_face_gallery_v2_match_backend(
    const Z8FaceGalleryV2 *gal,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int32_t                global_thresh_q15,
    int32_t                margin_q15,
    z8_face_v2_match_t    *out_match
);

/* Closed-loop person management & on-camera enrollment helpers (0 FP, 0 heap) */
void    z8_face_gallery_v2_normalize_ranks(Z8FaceGalleryV2 *gal);
int     z8_face_gallery_v2_apply_op(Z8FaceGalleryV2 *gal, uint32_t op, uint32_t arg);
int     z8_face_gallery_v2_upsert_dual(
    Z8FaceGalleryV2 *gal,
    uint32_t         person_idx,
    const int8_t    *facenp_embed,
    const int8_t    *a1a_embed,
    const int8_t    *legacy_embed,
    uint8_t          pose_idx
);
int32_t z8_face_gallery_v2_find_dup(
    const Z8FaceGalleryV2 *gal,
    const int8_t          *embed,
    uint8_t                backend_tag,
    int32_t                exclude_person,
    int32_t                thresh_q15,
    int32_t               *out_best_sim
);
/* Pure-integer NV12 Y-plane sharpness & exposure score (0 if blown/dark/tiny) */
uint32_t z8_face_crop_sharpness_y(
    const uint8_t *y_plane,
    uint32_t       y_stride,
    int32_t        x0,
    int32_t        y0,
    int32_t        x1,
    int32_t        y1
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACE_GEOM_V2_H */
