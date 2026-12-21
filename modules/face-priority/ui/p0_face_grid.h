/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71r2 — Track C P0 Face Registration & Management UX Prototype
 * Deliverable 1: Sony-style 2x4 Avatar Grid UI in Nikon Native Menu Aesthetic
 *
 * Renders onto Z8's native 600x380 RGBA8888 canvas (reusing Z8FaceVault 64x64
 * RGB565 thumbnails & z8_font20_draw_utf8_buf with 0 duplicate font .rodata).
 *
 * HARD BARE-METAL EL1 INVARIANTS:
 *   - Pure C11 scalar (-mgeneral-regs-only -mstrict-align -Oz).
 *   - 0 FP, 0 SIMD, 0 writable .data/.bss globals (100% caller-owned state).
 *   - 0 card/file I/O on GUI thread; pure event output for CPU1/CPU2 worker.
 */
#ifndef P0_FACE_GRID_H
#define P0_FACE_GRID_H

#include <stddef.h>
#include <stdint.h>
#include "z8_face_vault.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && !defined(P0_UX_HOST_TEST)
#define P0_UX_P0_SEC   __attribute__((section(".face_ux_p0")))
#define P0_UX_GRID_SEC __attribute__((section(".face_ux_grid")))
#define P0_UX_FONT_SEC __attribute__((section(".face_reid_p0.text.del")))
#else
#define P0_UX_P0_SEC
#define P0_UX_GRID_SEC
#define P0_UX_FONT_SEC
#endif

/* ============================================================================
 * 1. Canvas & Grid Geometry Constants (Nikon Native 600x380 Inspector Canvas)
 * ============================================================================ */

#define P0_GRID_W                  Z8_FACE_INSP_W       /* 600 px */
#define P0_GRID_H                  Z8_FACE_INSP_H       /* 380 px */
#define P0_GRID_BYTES              Z8_FACE_INSP_BYTES   /* 912,000 B */

#define P0_GRID_ROWS               2u
#define P0_GRID_COLS               4u
#define P0_GRID_SLOTS              8u

#define P0_GRID_TOAST_DURATION_US  UINT64_C(1600000)    /* 1.6 s confirmation pill */

/* ============================================================================
 * 2. Registration Sources, Modes, Key Masks & Emitted Actions
 * ============================================================================ */

typedef enum p0_enroll_source {
    P0_SRC_PHOTO_CAPTURE = 0u, /* 拍摄照片注册 / Photo-Capture with center guide */
    P0_SRC_ALBUM         = 1u, /* 从相册注册 / Album selection */
    P0_SRC_LIVE_DIRECT   = 2u, /* Retired from user UI in r4; retained for ABI compat */
    P0_SRC_COUNT         = 3u
} P0EnrollSource;
#define P0_SRC_USER_COUNT 2u /* r4: Only Shoot-Photo & From-Album exposed to users */

typedef enum p0_grid_mode {
    P0_GRID_MODE_BROWSE      = 0u, /* 2x4 avatar grid navigation */
    P0_GRID_MODE_ACTIONS     = 1u, /* Quick action bar for occupied slot */
    P0_GRID_MODE_SOURCE_PICK = 2u, /* Unified 2-source registration/supplement picker */
    P0_GRID_MODE_DEL_CONFIRM = 3u  /* Stock Playback Page 0x5CA translucent "是否删除?" overlay */
} P0GridMode;

typedef enum p0_grid_quick_opt {
    P0_QACT_ADD_SAMPLE    = 0u, /* 补充样本 -> opens 3-source picker for cursor */
    P0_QACT_VIEW_SAMPLES  = 1u, /* 查看样本 -> launches 600x380 inspector wall */
    P0_QACT_PIN_OR_TOGGLE = 2u, /* 移至首位 (cursor>0) or 开关此人 (cursor==0) */
    P0_QACT_DELETE        = 3u, /* 删除此人 (2-tap confirm) */
    P0_QACT_COUNT         = 4u
} P0GridQuickOpt;

typedef enum p0_grid_action {
    P0_GRID_ACT_NONE           = 0u,
    P0_GRID_ACT_PIN_TOP        = 1u, /* Fast-pin occupied slot 1..7 to #1 priority */
    P0_GRID_ACT_TOGGLE_ENABLE  = 2u, /* Toggle VIP enabled flag */
    P0_GRID_ACT_OPEN_INSPECTOR = 3u, /* Open 600x380 sample inspector wall */
    P0_GRID_ACT_DELETE_PERSON  = 4u, /* Delete occupied VIP after 2-tap confirm */
    P0_GRID_ACT_START_ENROLL   = 5u, /* Start enrollment/supplement via enroll_source */
    P0_GRID_ACT_CLOSE          = 6u  /* Clean back / cancel out of grid */
} P0GridAction;

typedef enum p0_grid_toast {
    P0_GRID_TOAST_NONE        = 0u,
    P0_GRID_TOAST_PINNED      = 1u,
    P0_GRID_TOAST_ALREADY_TOP = 2u,
    P0_GRID_TOAST_DELETED     = 3u,
    P0_GRID_TOAST_TOGGLED     = 4u
} P0GridToast;

/* Hardware-aligned key bitmask (1:1 with z8_face_inspector.c) */
#define P0_KEY_RIGHT               (1u << 0)
#define P0_KEY_LEFT                (1u << 1)
#define P0_KEY_UP                  (1u << 2)
#define P0_KEY_DOWN                (1u << 3)
#define P0_KEY_OK                  (1u << 4)
#define P0_KEY_DISP                (1u << 5)
#define P0_KEY_MENU                (1u << 6)
#define P0_KEY_S1                  (1u << 7)
#define P0_KEY_DELETE              (1u << 8) /* ID_SW1_DELETE: raw_body[0x45] / w1 & 0x4000 */

/* P0FaceGridState.ui_flags bits */
#define P0_GRID_FLAG_SEEN_LV       (1u << 0) /* 1 once LiveView observed */
#define P0_GRID_FLAG_SRC_FROM_ACT  (1u << 1) /* 1 if source picker opened from Actions */
#define P0_GRID_FLAG_DEL_FROM_ACT  (1u << 2) /* 1 if delete confirm opened from Actions */

/* ============================================================================
 * 3. Caller-Owned Snapshot & Controller Structures (Strict Alignment, 0 Globals)
 * ============================================================================ */

/* Read-only per-slot metadata mirrored from Z8AiUiState + Z8FaceVault */
typedef struct p0_grid_person_slot {
    uint8_t valid;         /* 1 = VIP slot occupied, 0 = empty slot */
    uint8_t enabled;       /* 1 = active in Re-ID priority */
    uint8_t core_count;    /* Manual core sample count (0..4) */
    uint8_t adapt_count;   /* Auto-learned shadow count (0..4) */
    uint8_t is_active_vip; /* 1 = currently matched live VIP (sky-blue highlight!) */
    uint8_t has_thumb;     /* 1 = valid RGB565 thumbnail present in vault */
    uint8_t _pad[2];
    char    label[16];     /* Optional ASCII label; fallback "VIP N" if empty */
} P0GridPersonSlot;

_Static_assert(sizeof(P0GridPersonSlot) == 24u, "P0GridPersonSlot must be 24 B");

/* Action emitted by key controller for firmware worker / menu bridge */
typedef struct p0_grid_event {
    uint32_t action;        /* P0GridAction */
    int32_t  target_slot;   /* -1 for new VIP, 0..7 for specific VIP slot */
    uint32_t enroll_source; /* P0EnrollSource when action == P0_GRID_ACT_START_ENROLL */
    uint32_t dirty;         /* 1 if canvas needs redraw */
} P0GridEvent;

_Static_assert(sizeof(P0GridEvent) == 16u, "P0GridEvent must be 16 B");

/* Master 2x4 Grid Controller Context (caller-owned, 0 writable globals!) */
typedef struct p0_face_grid_state {
    uint8_t  active;              /* 1 = grid overlay active */
    uint8_t  mode;                /* P0GridMode */
    uint8_t  cursor;              /* 0..7 (row = cursor>>2, col = cursor&3) */
    uint8_t  action_cursor;       /* 0..3 inside P0_GRID_MODE_ACTIONS */
    uint8_t  source_cursor;       /* 0..1 inside P0_GRID_MODE_SOURCE_PICK */
    uint8_t  del_armed;           /* 1 = waiting 2nd OK tap to delete in Actions */
    uint8_t  toast;               /* P0GridToast */
    uint8_t  source_replace_pose; /* 0 = auto free slot, 1..4 = explicit replace core slot 0..3 */
    uint16_t nav_prev;            /* 16-bit edge detector (0xFFFF on open = anti-leak!) */
    int8_t   source_target_slot;  /* -1 = new person, 0..7 = target VIP supplement */
    uint8_t  ui_flags;            /* P0_GRID_FLAG_* (seen_lv / src_from_act / del_from_act) */
    uint32_t dirty_seq;           /* Monotonic redraw counter */
    uint64_t toast_until_us;      /* Monotonic expiry for toast pill */
} P0FaceGridState;

_Static_assert(sizeof(P0FaceGridState) == 24u, "P0FaceGridState must be 24 B");

/* ============================================================================
 * 4. Public APIs
 * ============================================================================ */

P0_UX_P0_SEC void    p0_face_grid_open(P0FaceGridState *st, uint8_t initial_cursor);
P0_UX_P0_SEC void    p0_face_grid_close(P0FaceGridState *st);

/* Decode Nikon Z8 hardware MCU key frame (raw_body + decoded_words) -> P0_KEY_* mask.
 * When strip_keys != 0, strips nav/OK/DISP/DELETE/S2 bits from decoded_words so grid keys
 * never leak to AF box movement, playback delete, or shutter release. */
P0_UX_P0_SEC uint16_t p0_face_grid_decode_hw_keys(const uint8_t *raw_body,
                                                  uint32_t      *decoded_words,
                                                  int            strip_keys);

/* Feed current key bitmask (rising-edge filtered internally).
 * Returns 1 if grid consumed input, 0 if inactive. */
P0_UX_P0_SEC int     p0_face_grid_handle_key_mask(P0FaceGridState        *st,
                                     const P0GridPersonSlot  slots[P0_GRID_SLOTS],
                                     uint16_t                cur_mask,
                                     int                     in_lv,
                                     uint64_t                now_us,
                                     P0GridEvent            *out_ev);

/* Pure 600x380 RGBA8888 renderer (host-testable, 0 heap, 0 globals) */
/* Display only. Prefer the anchor, then the first available core photo. */
P0_UX_P0_SEC const uint16_t *p0_core_thumb(const Z8FaceVault *vault, uint32_t slot);
P0_UX_FONT_SEC void p0_key_strip(uint8_t *rgba, uint32_t w, uint32_t h, int y, const char *labels);
P0_UX_FONT_SEC void p0_draw_delete_confirm_overlay(uint8_t *rgba, uint32_t w, uint32_t h);
P0_UX_P0_SEC void    p0_face_grid_render_rgba(const P0FaceGridState  *st,
                                 const Z8FaceVault      *vault,
                                 const P0GridPersonSlot  slots[P0_GRID_SLOTS],
                                 uint64_t                now_us,
                                 uint8_t                *rgba_out);

#ifdef __cplusplus
}
#endif

#endif /* P0_FACE_GRID_H */
