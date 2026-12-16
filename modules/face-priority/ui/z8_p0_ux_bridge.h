/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71r2 -> P0 Face Registration & Management UX Production Bridge
 *
 * Connects Track C pure-C UX modules (p0_face_grid, p0_strict_enroll, p0_enroll_plan)
 * to merge471r2 firmware hooks while strictly enforcing Track B memory & concurrency rules:
 *   - ROM sections: Track C modules in .face_ux_p0 (28 KiB @ 0x40B49000),
 *                   bridge adapters in .face_ux_grid (24 KiB @ 0x40AFA000).
 *   - Static DRAM mailboxes (Zero-LL/SC, strict 64 B single-writer cache-line split):
 *       P0_UX_MBOX   @ 0x0A1171F600 (256 B, 'P0UX')
 *       P0_GRID_VIEW @ 0x0A1171F900 (256 B, 'P0GD')
 *     NEVER appends fields to ZEU1 (already at exact 448 B ceiling!).
 *   - Pool 0 Heap: shared canvas (2x4 grid reuses ZFV1.insp_heap_buf_va 1,382,424 B;
 *     thumbnails read directly from Z8FaceVault 528,448 B; PB confirm reuses PB_SCENE_DATA_BYTES).
 *   - Bare-metal EL1 invariants: pure C11 scalar, 0 FP, 0 SIMD, 0 LL/SC, 0 writable globals.
 */
#ifndef Z8_P0_UX_BRIDGE_H
#define Z8_P0_UX_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include "z8_face_vault.h"
#include "z8_pbface.h"
#include "p0_face_grid.h"
#include "p0_strict_enroll.h"
#include "p0_enroll_plan.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Track B Static DRAM Mailbox Addresses & Constants (Zero-LL/SC ABI)
 * ============================================================================ */

#define Z8_P0_UX_MBOX_VA                  UINT64_C(0x0A1171F600)
#define Z8_P0_UX_MBOX_MAGIC               UINT32_C(0x58553050) /* 'P0UX' */
#define Z8_P0_UX_MBOX_ABI_VER             1u

#define Z8_P0_GRID_VIEW_VA                UINT64_C(0x0A1171F900)
#define Z8_P0_GRID_VIEW_MAGIC             UINT32_C(0x44473050) /* 'P0GD' */
#define Z8_P0_DIRECT_MAGIC                UINT32_C(0x46433050) /* 'P0CF' */

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && \
    !defined(P0_UX_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
#define P0_UX_DIR_SEC   __attribute__((section(".face_ux.text.p0dir"), minsize, noinline))
#define P0_UX_AIEXT_SEC __attribute__((section(".ai_ext.p0dir"), minsize, noinline))
#define P0_UX_FV_SEC    __attribute__((section(".face_vault.p0dir"), minsize, noinline))
#define P0_UX_BIRD_SEC  __attribute__((section(".pbf462.p0dir"), minsize, noinline))
#define P0_UX_AFR_SEC   __attribute__((section(".af_r113.r116.text.p0dir"), minsize, noinline))
#else
#define P0_UX_DIR_SEC
#define P0_UX_AIEXT_SEC
#define P0_UX_FV_SEC
#define P0_UX_BIRD_SEC
#define P0_UX_AFR_SEC
#endif

typedef enum z8_p0_direct_phase {
    Z8_P0_DIR_IDLE       = 0u,
    Z8_P0_DIR_EXTRACTING = 1u, /* Fast 1620x1080 decode + detect + CPU1 landmark/embed */
    Z8_P0_DIR_CONFIRM    = 2u, /* Canon-style Dark Confirm Dialog: [ 取消 ] [ 确定 ] */
    Z8_P0_DIR_SAVING     = 3u, /* Writing GalleryV2 + FaceVault */
    Z8_P0_DIR_DONE       = 4u, /* Brief 1.2s toast / OK dismiss -> LiveView */
    Z8_P0_DIR_ERROR      = 5u  /* Dark Error Dialog: [ 关闭 ] [ 重拍 ] */
} Z8P0DirectPhase;

typedef enum z8_p0_direct_btn_op {
    Z8_P0_DIR_OP_NONE     = 0u,
    Z8_P0_DIR_OP_CONFIRM  = 1u,
    Z8_P0_DIR_OP_CANCEL   = 2u,
    Z8_P0_DIR_OP_RESHOOT  = 3u,
    Z8_P0_DIR_OP_CONTINUE = 4u
} Z8P0DirectBtnOp;

/* P0CF.dir_c2.flags bit layout */
#define Z8_P0_DIR_FLAG_AUTO_SUPP   (1u << 0)
#define Z8_P0_DIR_FLAG_FROM_ALBUM  (1u << 12)
#define Z8_P0_DIR_FLAG_BATCH_CONT  (1u << 13)

/* P0_UX_MBOX.c0.reserved[2] session flags */
#define Z8_P0_SESS_FLAG_BATCH_NEW  (1u << 0)

/* P0_UX_MBOX.c0.strict_gate_req_flags (DEFAULT 0 = STRICT SINGLE-FACE ON!) */
#define Z8_P0_STRICT_FLAG_NONE            0u
#define Z8_P0_STRICT_FLAG_ALLOW_FALLBACK  (1u << 0) /* Explicit opt-in ONLY: allow n==0 3/4 fallback */

/* P0_UX_MBOX.c0.ui_cmd_op */
typedef enum z8_p0_ux_cmd_op {
    Z8_P0_CMD_NONE            = 0u,
    Z8_P0_CMD_GRID_OPEN       = 1u,
    Z8_P0_CMD_GRID_CLOSE      = 2u,
    Z8_P0_CMD_START_ENROLL    = 3u,
    Z8_P0_CMD_PIN_TOP         = 4u,
    Z8_P0_CMD_TOGGLE_ENABLE   = 5u,
    Z8_P0_CMD_DELETE_PERSON   = 6u,
    Z8_P0_CMD_OPEN_INSPECTOR  = 7u,
    Z8_P0_CMD_CONFIRM_ACCEPT  = 8u,
    Z8_P0_CMD_CONFIRM_CANCEL  = 9u
} Z8P0UxCmdOp;

/* P0_UX_MBOX.c2.pb_state */
typedef enum z8_p0_pb_state {
    Z8_P0_PB_IDLE          = 0u,
    Z8_P0_PB_DECODING      = 1u,
    Z8_P0_PB_AWAIT_CONFIRM = 2u,
    Z8_P0_PB_SAVING        = 3u,
    Z8_P0_PB_DONE          = 4u,
    Z8_P0_PB_ERR           = 5u
} Z8P0PbState;

/* ============================================================================
 * 2. Z8FaceP0UxMbox ('P0UX' @ 0x0A1171F600, Exact 256 B = 4 x 64 B Lines)
 * ============================================================================ */

typedef struct z8_p0_ux_line_c0 {
    uint32_t magic;                 /* +0x00: 'P0UX' */
    uint32_t abi_ver;               /* +0x04: 1 */
    uint32_t ui_cmd_seq;            /* +0x08: stlr published last */
    uint32_t ui_cmd_op;             /* +0x0C: Z8P0UxCmdOp */
    int32_t  target_person;         /* +0x10: -1 = new, 0..7 = target VIP */
    uint32_t source_mode;           /* +0x14: P0EnrollSource */
    uint32_t confirm_choice;        /* +0x18: 0=none, 1=accept, 2=cancel */
    uint32_t strict_gate_req_flags; /* +0x1C: 0=STRICT ON (default) */
    uint32_t reserved[8];           /* +0x20..+0x3F */
} Z8P0UxLineC0;

typedef struct z8_p0_ux_line_c1 {
    uint32_t worker_ack_seq;        /* +0x40 */
    uint32_t strict_eval_seq;       /* +0x44: stlr published last */
    uint32_t strict_gate_reason;    /* +0x48: P0GateSubReason */
    uint32_t cand_face_count;       /* +0x4C */
    uint32_t primary_lv_w;          /* +0x50 */
    uint32_t primary_iod_px;        /* +0x54: Q8 IOD */
    int32_t  match_person_idx;      /* +0x58: -1=new, -2=conflict, 0..7=VIP */
    int32_t  match_sim_q15;         /* +0x5C */
    uint32_t plan_action;           /* +0x60: P0PlanDecision */
    uint32_t plan_slot_idx;         /* +0x64: 0..3 pose slot */
    uint32_t last_err;              /* +0x68: PBF_* */
    uint32_t existing_core_cnt;     /* +0x6C: 0..4 for auto-supp confirm UI */
    uint32_t reserved[4];           /* +0x70..+0x7F */
} Z8P0UxLineC1;

typedef struct z8_p0_ux_line_c2 {
    uint32_t pb_ack_seq;            /* +0x80: stlr published last */
    uint32_t pb_state;              /* +0x84: Z8P0PbState */
    uint32_t pb_face_count;         /* +0x88: exact HD detector count n */
    uint32_t pb_selected_face;      /* +0x8C */
    uint32_t pb_vault_commit_gen;   /* +0x90 */
    uint32_t pb_last_err;           /* +0x94: PBF_* */
    int32_t  pb_det_x;              /* +0x98: real det_boxes[0].x in HD ROI */
    int32_t  pb_det_y;              /* +0x9C: real det_boxes[0].y in HD ROI */
    int32_t  pb_det_w;              /* +0xA0: real det_boxes[0].w in HD ROI */
    int32_t  pb_det_h;              /* +0xA4: real det_boxes[0].h in HD ROI */
    uint32_t pb_roi_w;              /* +0xA8: HD square width (128..480) */
    uint32_t pb_roi_h;              /* +0xAC: HD square height (128..480) */
    uint32_t pb_override_used;      /* +0xB0: 1 ONLY if explicit override used */
    uint32_t pb_sub_reason;         /* +0xB4: P0GateSubReason */
    uint32_t reserved[2];           /* +0xB8..+0xBF */
} Z8P0UxLineC2;

typedef struct z8_p0_ux_line_hil {
    uint32_t hil_override_seq;      /* +0xC0 */
    uint32_t hil_inject_cmd;        /* +0xC4 */
    uint32_t hil_debug_flags;       /* +0xC8 */
    uint32_t reserved[13];          /* +0xCC..+0xFF */
} Z8P0UxLineHil;

typedef struct z8_face_p0_ux_mbox {
    Z8P0UxLineC0  c0;  /* +0x000: CPU0 sole writer */
    Z8P0UxLineC1  c1;  /* +0x040: CPU1 sole writer */
    Z8P0UxLineC2  c2;  /* +0x080: CPU2 sole writer */
    Z8P0UxLineHil hil; /* +0x0C0: USB/HIL sole writer */
} Z8FaceP0UxMbox;

_Static_assert(sizeof(Z8P0UxLineC0)  == 64u, "Z8P0UxLineC0 must be 64 B");
_Static_assert(sizeof(Z8P0UxLineC1)  == 64u, "Z8P0UxLineC1 must be 64 B");
_Static_assert(sizeof(Z8P0UxLineC2)  == 64u, "Z8P0UxLineC2 must be 64 B");
_Static_assert(sizeof(Z8P0UxLineHil) == 64u, "Z8P0UxLineHil must be 64 B");
_Static_assert(sizeof(Z8FaceP0UxMbox) == 256u, "Z8FaceP0UxMbox must be 256 B");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1)  == 0x40u, "c1 must be 64 B aligned");
_Static_assert(offsetof(Z8FaceP0UxMbox, c2)  == 0x80u, "c2 must be 64 B aligned");
_Static_assert(offsetof(Z8FaceP0UxMbox, hil) == 0xC0u, "hil must be 64 B aligned");

/* ============================================================================
 * 3. Z8FaceP0GridState ('P0GD' @ 0x0A1171F900, Exact 256 B = 4 x 64 B Lines)
 * ============================================================================ */

typedef struct z8_p0_grid_line_c0 {
    uint32_t        magic;              /* +0x00: 'P0GD' */
    uint32_t        ui_seq;             /* +0x04: stlr published last */
    uint32_t        grid_active;        /* +0x08: 1 = 2x4 grid active on 600x380 canvas */
    uint32_t        sub_mode;           /* +0x0C: P0GridMode */
    uint32_t        cursor_idx;         /* +0x10: 0..7 */
    uint32_t        action_idx;         /* +0x14: 0..3 */
    uint32_t        active_person_mask; /* +0x18: bit i = VIP i valid */
    uint32_t        vault_gen_seen;     /* +0x1C */
    uint32_t        dirty_flags;        /* +0x20 */
    uint32_t        _pad0;              /* +0x24: 8 B align for P0FaceGridState */
    P0FaceGridState grid;               /* +0x28..+0x3F (24 B exact!) */
} Z8P0GridLineC0;

typedef struct z8_p0_grid_line_c2 {
    uint32_t pb_seq;                    /* +0x40: stlr published last */
    uint32_t save_in_progress;          /* +0x44 */
    int32_t  last_saved_person;         /* +0x48: -1 or 0..7 */
    uint32_t last_saved_sample_count;   /* +0x4C */
    uint32_t last_save_rc;              /* +0x50 */
    uint32_t reserved[11];              /* +0x54..+0x7F */
} Z8P0GridLineC2;

/* Line 2 (+0x80..+0xBF @ 0x0A1171F980): SOLE WRITER = CPU0 (Key hook & UI commands) */
typedef struct z8_p0_direct_line_c0 {
    uint32_t magic;            /* +0x00: 'P0CF' */
    uint32_t req_seq;          /* +0x04: matches sh->pb_req_seq */
    uint32_t focus_btn;        /* +0x08: 0 = left ([取消]/[关闭]), 1 = right ([确定]/[重拍], default) */
    uint32_t btn_seq;          /* +0x0C: stlr published last on OK/MENU/Re-shoot button action */
    uint32_t btn_op;           /* +0x10: 1=CONFIRM_OK, 2=CANCEL_CLOSE, 3=RESHOOT_GUIDE */
    uint32_t nav_prev;         /* +0x14: edge detector (0xFF on confirm open = anti-leak) */
    uint32_t ui_dirty_seq;     /* +0x18: bumped on Left/Right focus toggle -> instant live_ui redraw */
    uint32_t active_ack_phase; /* +0x1C: last direct_phase observed by CPU0 */
    uint32_t reserved[8];      /* +0x20..+0x3F -> exact 64 B */
} Z8P0DirectLineC0;

/* Line 3 (+0xC0..+0xFF @ 0x0A1171F9C0): SOLE WRITER = CPU2 (pb-fix37/worker) */
typedef struct z8_p0_direct_line_c2 {
    uint32_t direct_phase;     /* +0x00: Z8P0DirectPhase (stlr published last) */
    uint32_t direct_err;       /* +0x04: PBF_* error code */
    uint32_t direct_req_seq;   /* +0x08: req_seq owned by current direct job */
    uint32_t dirty_seq;        /* +0x0C: bumped on every visual state/portrait update */
    uint32_t person_1based;    /* +0x10: 1..8 target/matched person */
    uint32_t flags;            /* +0x14: bit0=auto_supp, bits1..3=auto_core_cnt, bits4..7=target, bits8..11=pose */
    uint64_t portrait_va;      /* +0x18: pointer to 160x160 RGB565 in PbRuntime.pixels+1048576 (or 96x96 fallback) */
    uint16_t portrait_w;       /* +0x20: 160 (or 96 fallback) */
    uint16_t portrait_h;       /* +0x22: 160 (or 96 fallback) */
    uint16_t decode_ms;        /* +0x24: telemetry: fast decode time (ms) */
    uint16_t infer_ms;         /* +0x26: telemetry: detect + CPU1 embed time (ms) */
    uint8_t  fast_tier;        /* +0x28: 1=1620x1080 Screen-Nail, 2=45MP Primary fallback, 3=HD HEVC, 4=complete JPEG prefix crop */
    uint8_t  _pad[3];
    uint32_t reserved[5];      /* +0x2C..+0x3F -> exact 64 B ([0]=seen_btn_seq, [1]=substate, [2..3]=phase_t0_us) */
} Z8P0DirectLineC2;

typedef struct z8_face_p0_grid_state {
    Z8P0GridLineC0   c0;     /* +0x000: CPU0 sole writer (64 B) */
    Z8P0GridLineC2   c2;     /* +0x040: CPU2 sole writer (64 B) */
    Z8P0DirectLineC0 dir_c0; /* +0x080: CPU0 Direct Confirm sole writer (64 B) */
    Z8P0DirectLineC2 dir_c2; /* +0x0C0: CPU2 Direct Confirm sole writer (64 B) */
} Z8FaceP0GridState;

_Static_assert(sizeof(Z8P0GridLineC0) == 64u, "Z8P0GridLineC0 must be 64 B");
_Static_assert(sizeof(Z8P0GridLineC2) == 64u, "Z8P0GridLineC2 must be 64 B");
_Static_assert(sizeof(Z8P0DirectLineC0) == 64u, "Z8P0DirectLineC0 must be 64 B");
_Static_assert(sizeof(Z8P0DirectLineC2) == 64u, "Z8P0DirectLineC2 must be 64 B");
_Static_assert(sizeof(Z8FaceP0GridState) == 256u, "Z8FaceP0GridState must be 256 B");
_Static_assert(offsetof(Z8FaceP0GridState, c2) == 0x40u, "c2 must be 64 B aligned");
_Static_assert(offsetof(Z8FaceP0GridState, dir_c0) == 0x80u, "dir_c0 must be 64 B aligned");
_Static_assert(offsetof(Z8FaceP0GridState, dir_c2) == 0xC0u, "dir_c2 must be 64 B aligned");

/* Host-testable mailbox accessors (0 writable globals on bare-metal AArch64!) */
#if defined(V71R7_HOST_TEST) || defined(Z8_FACEPRIO_HOST_TEST) || \
    defined(Z8_ENROLL_HOST_TEST) || defined(P0_UX_HOST_TEST) || defined(Z8_CONC_HOST_TEST)
extern Z8FaceP0UxMbox    z8_p0_ux_host_mbox;
extern Z8FaceP0GridState z8_p0_grid_host_state;
static inline volatile Z8FaceP0UxMbox *z8_p0_ux_mbox(void) {
    return &z8_p0_ux_host_mbox;
}
static inline volatile Z8FaceP0GridState *z8_p0_grid_view(void) {
    return &z8_p0_grid_host_state;
}
#else
static inline volatile Z8FaceP0UxMbox *z8_p0_ux_mbox(void) {
    return (volatile Z8FaceP0UxMbox *)(uintptr_t)Z8_P0_UX_MBOX_VA;
}
static inline volatile Z8FaceP0GridState *z8_p0_grid_view(void) {
    return (volatile Z8FaceP0GridState *)(uintptr_t)Z8_P0_GRID_VIEW_VA;
}
#endif

/* ============================================================================
 * 4. Bridge Helper Structs (Zero Heap, Zero Globals)
 * ============================================================================ */

/* Lightweight input from CPU1 pbf_infer_body() / pbf_worker() to P0 planner */
typedef struct z8_p0_worker_plan_in {
    uint32_t target_1based;    /* 0 = new entry, 1..8 = explicit target VIP */
    uint32_t person_count;     /* ctx->gallery_v2.person_count (0..8) */
    uint32_t pend_mask;        /* ctx->enroll_pend_mask (must be 3) */
    uint32_t facenp_fp;        /* ctx->t463.facenp_fp */
    uint8_t  facenp_pcs_bad;   /* ctx->t463.facenp_pcs_bad */
    uint8_t  dim_ok;           /* 1 if embed_dim matches */
    uint8_t  vault_ok;         /* 1 if vault != NULL */
    uint8_t  target_enabled;   /* 1 if matched/target person is enabled */
    uint8_t  target_trusted;   /* 1 if model_fingerprint or reserved[1] trusts person */
    uint8_t  template_count;   /* gallery_v2.persons[k].template_count */
    uint8_t  used_pose_mask;   /* Bitmask of occupied manual slots 0..3 (bit 0 always forced 1) */
    uint8_t  existing_core_cnt;/* Count of occupied manual slots 0..3 (for confirm UI) */
    int16_t  yaw_deg;          /* Estimated yaw deg (-60..+60) */
    uint8_t  replace_pose_1based; /* 0 = auto free slot, 1..4 = explicit replace core slot 0..3 */
    uint8_t  replace_need_slots;  /* Extra template slots needed (0..2) for in-place replacement */
    int32_t  dup_slot;         /* en_duplicate() result: -1=new, -2=conflict, 0..7=VIP */
    int32_t  dup_sim_q15;      /* en_duplicate() consensus similarity Q15 */
} Z8P0WorkerPlanIn;

/* Action returned by z8_p0_grid_handle_keys() for host caller dispatch */
typedef struct z8_p0_grid_dispatch {
    P0GridEvent ev;            /* Emitted Track C grid event */
    uint32_t    gal_op;        /* Z8_GAL_OP_* (0 = none) */
    uint32_t    gal_arg;       /* Target VIP slot (0..7) */
    uint8_t     need_save_kick;/* 1 if caller should set Z8_NF_SAVE_FACEGAL|FACEVAULT */
    uint8_t     open_inspector;/* 1 if caller should open z8_face_insp_open(ev.target_slot) */
    uint8_t     start_enroll;        /* 1 if caller should route unified 2-entry source */
    uint8_t     replace_pose_1based; /* 0 = auto, 1..4 = explicit replace core slot 0..3 */
} Z8P0GridDispatch;

/* ============================================================================
 * 5. Production Bridge Public APIs (Section-Tagged .face_ux_grid)
 * ============================================================================ */

/* Initialize mailboxes idempotently (CPU0/1/2 safe, Zero-LL/SC) */
P0_UX_GRID_SEC void     z8_p0_ux_mbox_ensure_init(void);
P0_UX_GRID_SEC void     z8_p0_grid_view_ensure_init(void);

/* 2x4 Avatar Grid lifecycle & HUD status (reuses ZFV1.insp_heap_buf_va 1,382,424 B!) */
P0_UX_GRID_SEC void     z8_p0_grid_open(uint8_t initial_cursor);
P0_UX_GRID_SEC void     z8_p0_grid_open_source_pick(uint8_t target_slot);
P0_UX_GRID_SEC void     z8_p0_grid_open_source_pick_slot(uint8_t target_slot, uint8_t replace_pose_1based);
P0_UX_GRID_SEC void     z8_p0_grid_close(void);
P0_UX_GRID_SEC int      z8_p0_grid_is_active(void);
P0_UX_GRID_SEC uint32_t z8_p0_grid_hud_status(void);

/* Populate 8-slot snapshot from Z8AiUiState + Z8FaceVault (0 B extra thumbnails!) */
P0_UX_GRID_SEC void     z8_p0_grid_build_slots(P0GridPersonSlot out_slots[P0_GRID_SLOTS],
                                               const Z8FaceVault *vault);

/* Render 2x4 Avatar Grid directly into existing 600x380 RGBA8 inspector buffer */
P0_UX_GRID_SEC void     z8_p0_grid_render_into_buf(const Z8FaceVault *vault,
                                                   uint64_t           now_us,
                                                   uint8_t           *rgba_600x380);

/* Hardware MCU key handler for 2x4 Avatar Grid (returns 1 if consumed) */
P0_UX_GRID_SEC int      z8_p0_grid_handle_keys(int               in_any_lv,
                                               const uint8_t    *raw_body,
                                               uint32_t         *decoded_words,
                                               uint64_t          now_us,
                                               Z8P0GridDispatch *out_disp);

/* Publish CPU0 enrollment/session start intent into P0_UX_MBOX (Zero-LL/SC) */
P0_UX_GRID_SEC void     z8_p0_ux_publish_session_start(int32_t  target_person,
                                                       uint32_t source_mode,
                                                       uint32_t strict_flags);

/* Stage 2A (CPU2 z8_pbf_finish): Strict single-face gate for fixed HD center square!
 * Eliminates photo-enroll's n == 0 fake 3/4 box fallback unless explicitly overridden
 * via P0_UX_MBOX.c0.strict_gate_req_flags & Z8_P0_STRICT_FLAG_ALLOW_FALLBACK.
 * Sets *out_next_phase (PBF_READING / PBF_ANALYZE / PBF_ERROR) & *out_err (0 or PBF_*).
 * Returns 1 if ready for PBF_ANALYZE (boxes_8[0] holds real accepted det box),
 * 2 if advancing PBF_LOADING -> PBF_READING (*out_rect populated), 0 on error. */
P0_UX_P0_SEC int      z8_p0_pb_finish_strict(uint32_t  phase,
                                               uint32_t  img_w,
                                               uint32_t  img_h,
                                               int       ok,
                                               int       n,
                                               Z8PbfBox *boxes_8,
                                               Z8PbfBox *out_rect,
                                               uint32_t *out_next_phase,
                                               uint32_t *out_err);

/* Stage 2B (CPU1 pbf_infer_body): Full strict LAND5-vs-DetBox cross-check in HD ROI!
 * Back-projects 96x96 tile landmarks q_sym[10] into original HD ROI coords from P0_UX_MBOX.c2
 * and invokes Track C's p0_hd_strict_gate(). Returns PBF_OK (0) or PBF_* error. */
P0_UX_P0_SEC uint32_t z8_p0_worker_strict_hd_gate(const int32_t  q_sym[10],
                                                    uint16_t       sharpness,
                                                    uint8_t        eye_detail,
                                                    uint8_t        eye_std_min,
                                                    uint8_t        mouth_std_min,
                                                    uint8_t        flip_err_q8,
                                                    uint8_t        verify_ok,
                                                    P0HdGateDiag  *out_diag);
P0_UX_P0_SEC uint32_t z8_p0_worker_strict_hd_gate_ex(const int32_t        q_sym[10],
                                                       uint16_t             sharpness,
                                                       uint8_t              eye_detail,
                                                       uint8_t              eye_std_min,
                                                       uint8_t              mouth_std_min,
                                                       uint8_t              flip_err_q8,
                                                       uint8_t              verify_ok,
                                                       const Z8PbfCropGeom *crop_opt,
                                                       P0HdGateDiag        *out_diag);

/* Unified 3-entry + Auto-Detect Existing Person -> Auto-Supplement planner for CPU1 worker!
 * Never overwrites Slot 0 frontal anchor; fail-closed on single-model disagreement (-2).
 * Returns PBF_OK (0) when ready for confirm/commit, or PBF_* error. */
P0_UX_P0_SEC uint32_t z8_p0_worker_eval_plan(const Z8P0WorkerPlanIn *in,
                                               P0EnrollPlan           *out_plan);

/* Publish CPU2 PB save completion status into P0_GRID_VIEW.c2 & P0_UX_MBOX.c2 */
P0_UX_P0_SEC void     z8_p0_pb_publish_save_result(int32_t  person_idx,
                                                     uint32_t sample_count,
                                                     uint32_t save_rc,
                                                     uint32_t vault_gen);

/* Render P0 New/Auto-Supplement/Explicit-Supplement/Done/Error confirmation screen
 * directly onto existing 600x380 PB_SCENE_DATA_BYTES buffer (0 B extra canvas heap!).
 * Returns 1 if rendered by P0 bridge, 0 if caller should use legacy PB renderer. */
P0_UX_P0_SEC int      z8_p0_pb_draw_confirm(uint8_t           *rgba_600x380,
                                              uint32_t           phase,
                                              uint32_t           err,
                                              uint32_t           person,
                                              uint8_t            target,
                                              uint8_t            pose,
                                              uint8_t            fixed,
                                              uint8_t            auto_supp,
                                              uint8_t            auto_core_cnt,
                                              const uint16_t    *preview,
                                              uint16_t           preview_w,
                                              uint16_t           preview_h,
                                              const Z8FaceVault *vault);

/* r5 Zero-Playback Direct Confirm Dialog & Canon-Style Dimmed Guide APIs */
P0_UX_P0_SEC void     z8_p0_direct_arm_c0(uint32_t req_seq);
P0_UX_P0_SEC void     z8_p0_direct_reset_dormant(void);
P0_UX_P0_SEC int      z8_p0_direct_is_active(void);
P0_UX_P0_SEC uint32_t z8_p0_direct_hud_status(void);
P0_UX_DIR_SEC int      z8_p0_direct_handle_keys(const uint8_t *raw_body, uint32_t *decoded_words);
P0_UX_P0_SEC int      z8_p0_direct_rgb565_from_crop(const Z8PbfImage *img,
                                                    Z8PbfCropGeom     crop,
                                                    uint16_t         *out_rgb565,
                                                    uint32_t          out_w,
                                                    uint32_t          out_h);
P0_UX_P0_SEC int      z8_p0_direct_rgb565_from_nv12(const Z8PbfImage *img,
                                                    Z8PbfBox          face_box,
                                                    uint16_t         *out_rgb565,
                                                    uint32_t          out_w,
                                                    uint32_t          out_h);
P0_UX_DIR_SEC void    z8_p0_thumb_box_from_land5(const int32_t q_sym[10],
                                                 uint32_t      edist_q8,
                                                 int32_t       em_v_q8,
                                                 int32_t      *out_x0,
                                                 int32_t      *out_y0,
                                                 int32_t      *out_x1,
                                                 int32_t      *out_y1);
int                   z8_p0_guide_is_active(void);
int                   z8_fp_photo_session(uint32_t target, uint32_t capture);
int                   z8_fp_photo_session_ex(uint32_t target, uint32_t capture,
                                             uint32_t replace_pose_1based, uint32_t session_flags);
int                   z8_pbf_crop_tile_pub(Z8Pbf *p);

/* Low HUD nibble. Only READY sets bit zero. When the streak is zero,
 * guide_track stores a rejection reason instead of geometry. */
enum { P0_AIM=0, P0_READY=1, P0_SMALL=2, P0_LARGE=4, P0_MULTI=6, P0_STEADY=8 };
P0_UX_P0_SEC void z8_p0_guide_render_rgba(uint8_t *rgba, uint32_t cw, uint32_t ch,
                                              uint32_t cue, uint32_t target_1based);
P0_UX_AIEXT_SEC void  z8_p0_direct_confirm_render_rgba(uint8_t           *rgba,
                                                       uint32_t           cw,
                                                       uint32_t           ch,
                                                       uint32_t           phase,
                                                       uint32_t           err,
                                                       uint32_t           person_1based,
                                                       uint32_t           flags,
                                                       uint32_t           focus_btn,
                                                       const uint16_t    *portrait,
                                                       uint16_t           pw,
                                                       uint16_t           ph,
                                                       const Z8FaceVault *vault);
P0_UX_DIR_SEC int     z8_p0_guide_compose_scene_img(uint32_t status, uint32_t vw, uint32_t vh,
                                                    uint8_t **data_out, uint32_t *cap_out,
                                                    uint32_t *bytes_out);
P0_UX_AIEXT_SEC int   z8_p0_direct_confirm_compose_scene_img(uint32_t status, uint32_t vw, uint32_t vh,
                                                             uint8_t **data_out, uint32_t *cap_out,
                                                             uint32_t *bytes_out);

#ifdef __cplusplus
}
#endif

#endif /* Z8_P0_UX_BRIDGE_H */
