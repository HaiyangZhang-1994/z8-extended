/* SPDX-License-Identifier: MIT
 * Nikon Z8 C 4.71r2 — Track C P0 Face Registration & Management UX Prototype
 * Deliverable 3: Unified 3-Entry Flow + Avatar Confirmation + Auto-Detect
 * Existing Person -> Supplement Prompt
 *
 * Pure freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - 0 writable .data/.bss globals.
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 LL/SC.
 *   - Reuses Z8FaceVault (64x64 RGB565) & z8_font20_draw_utf8_buf.
 */
#ifndef P0_ENROLL_PLAN_H
#define P0_ENROLL_PLAN_H

#include <stddef.h>
#include <stdint.h>
#include "p0_face_grid.h"
#include "p0_strict_enroll.h"
#include "z8_face_vault.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Dual-Model Gallery Mirror & Cosine Matching Constants (1:1 Z8 FACEGAL2)
 * ============================================================================ */

#define P0_GAL_MAGIC               UINT32_C(0x3247465A) /* 'ZFG2' */
#define P0_GAL_MAX_PERSONS         8u
#define P0_GAL_MAX_TEMPLATES       8u   /* 4 manual slots (0..3) x 2 backends (FN + A1A) */
#define P0_GAL_EMBED_DIM           128u

#define P0_TAG_BACKEND_MASK        0xC0u
#define P0_TAG_BACKEND_FACENP      0x40u /* FACENP V3 128-D */
#define P0_TAG_BACKEND_A1A         0x80u /* A1A 128-D */
#define P0_TAG_POSE_MASK           0x03u /* Manual pose slot 0..3 */

#define P0_PEND_MASK_FACENP        (1u << 0)
#define P0_PEND_MASK_A1A           (1u << 1)
#define P0_PEND_MASK_BOTH          (P0_PEND_MASK_FACENP | P0_PEND_MASK_A1A)

/* Exact thresholds from z8_faceprio_worker.c en_rank() / en_duplicate_ex() (r7b) */
#define P0_DUP_THRESH_Q15          18022 /* 0.550 Q15: FACENP V3 auto-dup */
#define P0_DUP_A1A_THRESH_Q15      13762 /* 0.420 Q15: A1A auto-dup corroboration */
#define P0_SUPP_FN_THRESH_Q15      15073 /* 0.460 Q15: FACENP V3 explicit-target supplement */
#define P0_SUPP_A1A_THRESH_Q15     12452 /* 0.380 Q15: A1A explicit-target supplement */
#define P0_DUP_MARGIN_Q15          2621  /* 0.080 Q15: runner-up exclusion margin */

typedef struct p0_gal_person {
    uint8_t enabled;
    uint8_t template_count;                       /* 0..8 */
    uint8_t core_count;                           /* Distinct manual slots 0..3 occupied */
    uint8_t _pad0;
    uint8_t pose_tags[P0_GAL_MAX_TEMPLATES];      /* backend | pose_slot (0..3) */
    int8_t  templates[P0_GAL_MAX_TEMPLATES][P0_GAL_EMBED_DIM];
    char    label[16];
} P0GalPerson;

typedef struct p0_gallery_lite {
    uint32_t    magic;
    uint32_t    embed_dim;           /* 128 (or 64 for legacy) */
    uint32_t    model_fingerprint;   /* Active FACENP V3 model CRC32 fingerprint */
    uint32_t    trusted_person_mask; /* Per-person fallback trust mask */
    uint32_t    person_count;        /* 0..8 */
    uint32_t    gen;                 /* Monotonic mutation counter for TOCTOU check */
    uint32_t    crc32;               /* IEEE CRC32 over persons[0..7] */
    uint32_t    _pad0;
    P0GalPerson persons[P0_GAL_MAX_PERSONS];
} P0GalleryLite;

/* Detailed dual-model matching telemetry */
typedef struct p0_match_detail {
    int32_t fn_person;  /* -1=new, -2=ambiguous, 0..7=match */
    int32_t a1a_person; /* -1=new, -2=ambiguous, 0..7=match */
    int32_t fn_sim_q15;
    int32_t a1a_sim_q15;
    int32_t fused_sim_q15;
    int32_t result;     /* -1=new, -2=disagreement/ambiguous, 0..7=consensus VIP */
} P0MatchDetail;

/* ============================================================================
 * 2. Unified 3-Entry Planner & Session Controller Types
 * ============================================================================ */

typedef enum p0_plan_decision {
    P0_PLAN_REJECT               = 0u,
    P0_PLAN_CONFIRM_NEW          = 1u, /* New VIP -> Avatar Confirm (OK 注册) */
    P0_PLAN_CONFIRM_AUTO_SUPP    = 2u, /* Auto-detected existing VIP -> Side-by-side Confirm (OK 补充样本) */
    P0_PLAN_CONFIRM_EXPLICIT_SUPP= 3u  /* Explicit target VIP supplement -> Side-by-side Confirm (OK 补充样本) */
} P0PlanDecision;

typedef enum p0_sess_phase {
    P0_SESS_IDLE                 = 0u,
    P0_SESS_FRAMING              = 1u,
    P0_SESS_EXTRACTING           = 2u,
    P0_SESS_CONFIRM_NEW          = 3u,
    P0_SESS_CONFIRM_AUTO_SUPP    = 4u,
    P0_SESS_CONFIRM_EXPLICIT_SUPP= 5u,
    P0_SESS_DONE                 = 6u,
    P0_SESS_ERROR                = 7u
} P0SessPhase;

typedef struct p0_enroll_plan_input {
    uint32_t source;            /* P0EnrollSource (PHOTO_CAPTURE / ALBUM / LIVE_DIRECT) */
    int32_t  target_slot;       /* -1 = new registration entry, 0..7 = explicit VIP supplement */
    uint32_t pend_mask;         /* Must be P0_PEND_MASK_BOTH (3) */
    uint32_t pend_fn_dim;       /* 128 (FACENP V3) */
    uint32_t loaded_facenp_fp;  /* Active FACENP model fingerprint */
    uint8_t  facenp_pcs_bad;    /* 1 if model PCS integrity bad -> PBF_MODEL */
    uint8_t  _pad0;
    int16_t  yaw_deg;           /* Estimated yaw deg (-60..+60) for pose-slot preference */
    int32_t  dup_slot;          /* Output of p0_dual_model_match(): -1, -2, or 0..7 */
    int32_t  dup_sim_q15;       /* Consensus cosine similarity Q15 */
} P0EnrollPlanInput;

typedef struct p0_enroll_plan {
    uint32_t decision;            /* P0PlanDecision */
    uint32_t err_code;            /* PBF_OK (0) on confirm, else PBF_* */
    int32_t  assigned_vip;        /* 0..7 target VIP index, or -1 */
    uint8_t  pose_slot;           /* 0 for new anchor, 1..3 for supplement (never overwrites 0!) */
    uint8_t  pose_source;         /* Z8_FSRC_FRONT / LEFT / RIGHT / EXTRA */
    uint8_t  existing_core_count; /* Current manual core sample count m (0..4) */
    uint8_t  auto_detected;       /* 1 if new-entry flow auto-switched to existing VIP supplement */
    int32_t  sim_q15;             /* Consensus similarity for supplement */
} P0EnrollPlan;

/* Caller-owned enrollment session state (0 globals!) */
typedef struct p0_enroll_session {
    uint32_t     phase;          /* P0SessPhase */
    uint32_t     source;         /* P0EnrollSource */
    int32_t      target_slot;    /* -1 = new, 0..7 = explicit target */
    uint32_t     start_gal_gen;  /* Gallery generation snapshot at begin/extract */
    uint32_t     start_vault_seq;/* Vault sequence snapshot at begin/extract */
    uint32_t     err_code;       /* PBF_* when phase == P0_SESS_ERROR */
    uint32_t     pend_mask;
    uint32_t     pend_fn_dim;
    uint32_t     loaded_facenp_fp;
    int16_t      yaw_deg;
    uint16_t     sharpness;
    uint16_t     face_px;
    uint8_t      flip_err_q8;
    uint8_t      eye_std_min;
    P0EnrollPlan plan;
    P0MatchDetail match;
    int8_t       pend_fn[P0_GAL_EMBED_DIM];
    int8_t       pend_a1a[P0_GAL_EMBED_DIM];
    uint16_t     thumb_rgb565[Z8_FACE_THUMB_PIXELS]; /* 64x64 aligned crop */
} P0EnrollSession;

/* Lightweight 32-byte view for low-stack EL1 confirmation screen rendering */
typedef struct p0_confirm_view {
    uint32_t     phase;    /* P0SessPhase */
    uint32_t     source;   /* P0EnrollSource */
    uint32_t     err_code; /* PBF_* when phase == P0_SESS_ERROR */
    P0EnrollPlan plan;
} P0ConfirmView;

/* ============================================================================
 * 3. Public APIs
 * ============================================================================ */

/* Gallery lifecycle & pure-integer CRC32 */
P0_UX_P0_SEC void     p0_gallery_init(P0GalleryLite *g, uint32_t embed_dim, uint32_t model_fp);
P0_UX_P0_SEC void     p0_gallery_seal_crc(P0GalleryLite *g);
P0_UX_P0_SEC int      p0_gallery_verify_crc(const P0GalleryLite *g);
P0_UX_P0_SEC int      p0_gallery_upsert_dual(P0GalleryLite *g,
                                uint32_t       person_idx,
                                uint8_t        pose_slot,
                                const int8_t  *fn_emb,
                                const int8_t  *a1a_emb,
                                const char    *label_opt);

/* Pure-integer Q7->Q15 cosine similarity & dual-model (FACENP V3 + A1A) consensus match */
P0_UX_P0_SEC int32_t  p0_cosine_q7_to_q15(const int8_t *a, const int8_t *b, uint32_t dim);
P0_UX_P0_SEC int32_t  p0_dual_model_match_ex(const P0GalleryLite *gal,
                                const int8_t        *fn_emb,
                                uint32_t             fn_dim,
                                const int8_t        *a1a_emb,
                                uint32_t             pend_mask,
                                int                  explicit_supp,
                                int32_t             *out_sim_q15,
                                P0MatchDetail       *out_detail);
P0_UX_P0_SEC int32_t  p0_dual_model_match(const P0GalleryLite *gal,
                             const int8_t        *fn_emb,
                             uint32_t             fn_dim,
                             const int8_t        *a1a_emb,
                             uint32_t             pend_mask,
                             int32_t             *out_sim_q15,
                             P0MatchDetail       *out_detail);

/* Pure decision planner (side-effect free; safe to run on extract AND re-run on commit!) */
P0_UX_P0_SEC uint32_t p0_enroll_plan_evaluate(const P0EnrollPlanInput *in,
                                 const P0GalleryLite     *gal,
                                 const Z8FaceVault       *vault,
                                 P0EnrollPlan            *out_plan);

/* Session lifecycle: begin -> on_extracted -> confirm OK / cancel MENU */
P0_UX_P0_SEC void     p0_enroll_session_begin(P0EnrollSession     *sess,
                                 uint32_t             source,
                                 int32_t              target_slot,
                                 const P0GalleryLite *gal,
                                 const Z8FaceVault   *vault);

P0_UX_P0_SEC uint32_t p0_enroll_session_on_extracted(P0EnrollSession     *sess,
                                        const P0GalleryLite *gal,
                                        const Z8FaceVault   *vault,
                                        const int8_t        *fn_emb,
                                        uint32_t             fn_dim,
                                        const int8_t        *a1a_emb,
                                        uint32_t             pend_mask,
                                        uint32_t             loaded_facenp_fp,
                                        uint8_t              facenp_pcs_bad,
                                        int16_t              yaw_deg,
                                        uint16_t             sharpness,
                                        uint16_t             face_px,
                                        uint8_t              flip_err_q8,
                                        uint8_t              eye_std_min,
                                        const uint16_t       thumb_64x64[Z8_FACE_THUMB_PIXELS]);

/* Confirm page key handler:
 *   confirm_ok == 1 -> re-validates plan + generation + CRC and commits atomically!
 *   confirm_ok == 0 -> MENU cancel, aborts cleanly without mutating gallery or vault.
 * Returns PBF_OK (0) on clean commit or clean cancel, or PBF_* error on commit failure. */
P0_UX_P0_SEC uint32_t p0_enroll_session_confirm(P0EnrollSession *sess,
                                   P0GalleryLite   *gal,
                                   Z8FaceVault     *vault,
                                   int              confirm_ok);

/* Low-stack EL1 600x380 RGBA8888 renderer using 36 B P0ConfirmView */
P0_UX_P0_SEC void     p0_enroll_confirm_render_view_rgba(const P0ConfirmView *view,
                                                         const Z8FaceVault   *vault,
                                                         const uint16_t      *extracted_rgb565,
                                                         uint16_t             ext_w,
                                                         uint16_t             ext_h,
                                                         uint8_t             *rgba_out);

/* Pure 600x380 RGBA8888 renderer for New Avatar Confirm, Auto-Supplement Side-by-Side
 * Confirm, Done, and Error screens (reuses z8_font20_draw_utf8_buf & Z8FaceVault). */
P0_UX_P0_SEC void     p0_enroll_confirm_render_rgba(const P0EnrollSession *sess,
                                       const Z8FaceVault     *vault,
                                       const uint16_t        *extracted_rgb565,
                                       uint16_t               ext_w,
                                       uint16_t               ext_h,
                                       uint8_t               *rgba_out);

#ifdef __cplusplus
}
#endif

#endif /* P0_ENROLL_PLAN_H */
