/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71 — Native Photo f2 Custom Controls (shooting) Face Priority Injection.
 *
 * Linked strictly inside Bank 29 .fp_f2_menu (0x40B6B000..0x40B70000, 20 KiB).
 *   - Page 0x1D1 (f2 Grid): overlays right function icon child (0x4BA7) with 0x810D
 *     and overrides bottom focus label (Hook 21 @ 0x405352FC) to 0x1F6E.
 *   - Page 0x221 (f2 Picker): preserves stock rows 0..118 1-to-1, wraps Row 118 (None)
 *     to clear binding, and appends Row 119 (item_id 0x3012) Registered Face Priority.
 *   - Supports all 16 verified physical body buttons across Custom Banks A/B/C/D,
 *     with clean NVRAM = 0 (None), automatic NVRAM self-healing, and full SAFE.FLAG
 *     passthrough.
 *
 * STRICT INVARIANTS:
 *   - ZERO writable .data/.bss globals in ROM (runtime state at 0xA1171FD00 'FPF2').
 *   - Strict scalar (-mgeneral-regs-only, 0 FP/NEON, 0 Q-spills, 0 LL/SC).
 */
#ifndef Z8_FP_F2_UI_H
#define Z8_FP_F2_UI_H

#include <stddef.h>
#include <stdint.h>

#include "z8_nf_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Native Photo f2 Page / Row / Item / Asset / Text IDs (ROM-verified on C3.11) */
#define Z8_FP_F2_GRID_PAGE        0x01D1u
#define Z8_FP_F2_PICK_PAGE        0x0221u
#define Z8_FP_F2_GRID_ROW_COUNT   25u     /* Page 0x1D1 has 25 rows (0..24) */
#define Z8_FP_F2_PICK_ROWS        120u    /* 119 stock (0..118) + Row 119 Face Priority */
#define Z8_FP_F2_PICK_NONE_ROW    118u    /* Stock Row 118: None (0x32A6) */
#define Z8_FP_F2_PICK_FP_ROW      119u    /* Appended Row 119: Registered face priority */
#define Z8_FP_F2_PICK_ITEM        0x3012u /* Globally unused item_id <= 0x4B90 */
#define Z8_FP_F2_NONE_ITEM        0x32A6u /* Stock None item_id on Page 0x221 */
#define Z8_FP_F2_VALUE_CHILD      0x4BA7u /* Child function-icon widget on Page 0x1D1/0x221 */

#ifndef Z8_FP_F2_MENU_ICON_BMP
#define Z8_FP_F2_MENU_ICON_BMP    UINT32_C(0x810D) /* 72x36 8-bit grayscale PNG */
#endif
#ifndef Z8_FP_F2_TITLE_TEXT_ID
#define Z8_FP_F2_TITLE_TEXT_ID    0x1F6Eu /* "Registered face priority" / localized */
#endif
#ifndef Z8_FP_F2_HELP_TEXT_ID
#define Z8_FP_F2_HELP_TEXT_ID     0x1F6Fu /* "?" help text on Page 0x221 Row 119 */
#endif
#define Z8_FP_F2_BANK_SET_ID      UINT32_C(0x06001700) /* Custom Settings Bank 0..3 (A..D) */

/* Well-known button bit indices inside f2_btn_mask[0..3] */
#define Z8_FP_F2_BIT_FN1          0u
#define Z8_FP_F2_BIT_FN2          1u
#define Z8_FP_F2_BIT_VFN          2u
#define Z8_FP_F2_BIT_FN3          3u
#define Z8_FP_F2_BIT_AF_ON        4u
#define Z8_FP_F2_BIT_V_AF         9u

/* Descriptor for each of the 16 physical body buttons on Photo f2 (Page 0x1D1) */
typedef struct {
    uint16_t    row_idx;    /* Page 0x1D1 row index (0..24) */
    uint16_t    item_id;    /* Page 0x1D1 widget/row item_id */
    uint32_t    setting_id; /* Nikon NVRAM per-bank setting ID (0x0200xxxx) */
    uint32_t    word_idx;   /* KeyMgr decoded_words index (0..2) */
    uint32_t    bit_mask;   /* KeyMgr decoded_words bitmask */
    uint16_t    none_bmp;   /* Stock plain [Btn] left BMP ID on Page 0x1D1 */
    uint16_t    pad;
    const char *short_name; /* Compact ASCII diagnostic label (e.g. "Fn2") */
} Z8FpF2BtnInfo;

/* Core lookup, runtime state, bank sync, and NVRAM self-heal API */
void                  z8_fp_f2_ensure_init(void);
void                  z8_fp_f2_reset_dormant(void);
int                   z8_fp_f2_is_enabled(void);
const Z8FpF2BtnInfo  *z8_fp_f2_btn_info(uint32_t idx);
int                   z8_fp_f2_find_by_row(uint32_t row);
uint32_t              z8_fp_f2_active_mask(void);
void                  z8_fp_f2_set_binding(uint32_t bank, uint32_t bit, uint32_t enable);
void                  z8_fp_f2_sync_native_state(void);

/* Multilingual text lookup (0x1F6E title & 0x1F6F help; EN / zh-CN / zh-TW / JA) */
int fp_f2_lookup_text(uint32_t lang, uint32_t id,
                      const uint16_t **text, uint32_t *bytes);

/* Native Nikon Page 0x1D1 / Page 0x221 callbacks & Hook 21 focus-label override */
int      fp_f2_grid_entry(void *page);
int      fp_f2_grid_refresh(void *page);
int      fp_f2_pick_entry(void *page);
int      fp_f2_pick_select_fp(void *action);
int      fp_f2_pick_select_none(void *action);
uint32_t fp_f2_override_focus_text(uint32_t orig_text_id, uint32_t btn_row_idx);

#ifdef V71R7_HOST_TEST
/* Optional mock hooks for host ASan+UBSan unit tests */
typedef struct {
    void     *(*current_page)(void);
    void      (*get_parent)(void **out, uint32_t depth);
    void     *(*find_widget)(uint32_t item_id, void *parent_ctx);
    void     *(*find_child)(void *page, uint32_t item_id, uint32_t child_id);
    void     *(*find_child_w)(void *row_w, uint32_t child_id);
    void      (*set_res)(void *widget, uint32_t res_id);
    void      (*set_attr1)(void *widget, uint32_t a, uint32_t b);
    void      (*set_attr2)(void *widget, uint32_t a, uint32_t b);
    uint32_t  (*get_setting)(uint32_t setting_id);
    void      (*set_setting)(uint32_t setting_id, uint32_t val);
    void      (*row_disable)(void *page, uint32_t row, uint32_t disabled);
    void      (*item_focus)(void *page, uint32_t item_id);
    void      (*item_mark)(void *page, uint32_t item_id, uint32_t mark);
    int       (*grid_entry)(void *page);
    int       (*grid_refresh)(void *page);
    int       (*pick_entry)(void *page);
    int       (*pick_select)(void *action);
    uint32_t  (*get_btn_val)(void *page, uint32_t btn_row);
    uint32_t  (*unpair_a)(uint32_t btn_row, uint32_t old_val);
    uint32_t  (*unpair_b)(uint32_t btn_row, uint32_t old_val);
} Z8FpF2HostMocks;

extern Z8FpF2HostMocks z8_fp_f2_host_mocks;
#endif /* V71R7_HOST_TEST */

#ifdef __cplusplus
}
#endif

#endif /* Z8_FP_F2_UI_H */
