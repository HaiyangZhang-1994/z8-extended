/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.16 Native Pure-EL1 S&Q UI Integration:
 *   1. Video Shooting Menu (Page 0x0FE last row -> Child Page 0x551):
 *        Native S&Q mode picker (Off, 5 Slow, 6 Fast, Back; audio always muted).
 *   2. g2 Custom Controls (Page 0x1F6 + Page 0x235 Row 94):
 *        Native Press+Command Dial assignment for all 16 dial-capable body
 *        buttons across Custom Settings Banks A/B/C/D, with [Btn+Dial] + S&Q
 *        (72x36 0x810C) icons and localized focus label.
 *   3. g1 Custom i-Menu (Page 0x1F4 + Page 0x1F5 Row 39):
 *        Native assignment of S&Q to any of the 12 Video i-Menu tiles with
 *        0x810C grid icon and localized focus banner.
 *
 * ZERO-GLOBAL, STRICT SCALAR (-mgeneral-regs-only, 0 FP/NEON, 0 .data/.bss).
 * All LABEL4(...) strings are 100% audited against Stage 3 CJK fonts by
 * gen_sq_native_tables.py (0 missing glyphs across zh-CN, zh-TW, JA).
 */
#include "ext_menu.h"
#include "fp_f2_ui.h"
#include "sq_imenu_pngs.h"
#include <string.h>

#define FN(address, type) ((type)(uintptr_t)UINT64_C(address))
#define ROM_CURRENT_PAGE      FN(0x403dbdb4, void *(*)(void))
#define ROM_GET_PARENT        FN(0x403dbca8, void (*)(void **, uint32_t))
#define ROM_FIND_WIDGET       FN(0x4039e810, void *(*)(uint32_t, void *))
#define ROM_FIND_CHILD        FN(0x4050a6f0, void *(*)(void *, uint32_t, uint32_t))
#define ROM_FIND_CHILD_W      FN(0x403f19f0, void *(*)(void *, uint32_t))
#define ROM_SET_RES           FN(0x403f645c, void (*)(void *, uint32_t))
#define ROM_G1_SET_BMP        FN(0x403f1804, void (*)(void *, uint32_t))
#define ROM_SET_ATTR1         FN(0x403f625c, void (*)(void *, uint32_t, uint32_t))
#define ROM_SET_ATTR2         FN(0x403f6254, void (*)(void *, uint32_t, uint32_t))
#define ROM_GET_SETTING       FN(0x403ec398, uint32_t (*)(uint32_t))
#define ROM_SET_SETTING       FN(0x403ec39c, void (*)(uint32_t, uint32_t))
#define ROM_DRAW_FENCE        FN(0x402e76d4, void (*)(void))
#define ROM_DIRTY             FN(0x403f62b4, void (*)(void *, uint32_t))
#define ROM_DYNAMIC           FN(0x403f621c, void (*)(void *, uint32_t))
#define ROM_SET_WIDE          FN(0x403f2a58, void (*)(const uint16_t *, uint32_t, uint32_t))
#define ROM_BIND_TEXT         FN(0x4031e178, int (*)(void *, uint32_t, uint32_t))
#define ROM_LANGUAGE          FN(0x4032db54, uint32_t (*)(void))
#define ROM_TEXT_FONT         FN(0x4032e19c, uint32_t (*)(uint32_t, uint32_t))
#define ROM_ROW_COUNT         FN(0x403afed4, uint32_t (*)(void *))
#define ROM_ROW_DISABLE       FN(0x403b1ed0, void (*)(void *, uint32_t, uint32_t))
#define ROM_ITEM_GRAY         FN(0x403b1a5c, void (*)(void *, uint32_t, uint32_t))
#define ROM_ROW_FOCUS         FN(0x403aff78, void (*)(void *, uint32_t, uint32_t))
#define ROM_ITEM_FOCUS        FN(0x403b0048, void (*)(void *, uint32_t))
#define ROM_ITEM_MARK         FN(0x403b00b8, void (*)(void *, uint32_t, uint32_t))
#define ROM_ROW_DRAW          UINT64_C(0x4031f060)
#define ROM_LIST_LAYOUT       FN(0x403ae874, void (*)(void *))
#define ROM_VIEW_LAYOUT       FN(0x403aeb38, void (*)(void *))
#define ROM_SCROLLBAR         FN(0x403aec24, void (*)(void *))
#define ROM_RECT              FN(0x4031e2a8, void (*)(void *, const int16_t *))
#define ROM_VIEW_ID           FN(0x403f0db8, uint32_t (*)(uint32_t))
#define ROM_VIEW_SET          FN(0x4039ecc4, void (*)(uint32_t, const int16_t *))
#define ROM_VIEW_RECT         FN(0x4039ed6c, void (*)(uint32_t, int16_t *))
#define ROM_MARK              FN(0x4039e848, void (*)(void *, uintptr_t))
#define ROM_REDRAW            FN(0x403efed8, void (*)(uintptr_t, uint32_t, uint32_t))
#define ROM_TIMER_START       FN(0x403d7084, int (*)(uint32_t, uint32_t, void (*)(void)))
#define ROM_TIMER_CANCEL      FN(0x403d7144, void (*)(uint32_t))
#define ROM_STOCK_BACK_ACTION FN(0x403b1ba4, void (*)(void *))
#define ROM_HEAP_ALLOC        FN(0x40d2c408, void *(*)(uint32_t, uint32_t))

/* Stock g2 / g1 page callbacks chained by our wrappers */
#define ROM_G2_GRID_ENTRY     FN(0x4053becc, int (*)(void *))
#define ROM_G2_GRID_REFRESH   FN(0x4053c848, int (*)(void *))
#define ROM_G2_PICK_ENTRY     FN(0x4053cc40, int (*)(void *))
#define ROM_G2_PICK_SELECT    FN(0x4053dd74, int (*)(void *))
#define ROM_G2_GET_BTN_VAL    FN(0x40535b28, uint32_t (*)(void *, uint32_t))
#define ROM_G2_UNPAIR_A       FN(0x4053dacc, uint32_t (*)(uint32_t, uint32_t))
#define ROM_G2_UNPAIR_B       FN(0x4053dbe0, uint32_t (*)(uint32_t, uint32_t))

#define ROM_G1_GRID_ENTRY     FN(0x40525d8c, int (*)(void *))
#define ROM_G1_GRID_REFRESH   FN(0x40525e9c, int (*)(void *))
#define ROM_G1_PICK_ENTRY     FN(0x40525f48, int (*)(void *))
#define ROM_G1_PICK_DISABLE   FN(0x4052d6ac, int (*)(void *))

enum {
    SQ_TIMER_SLOT  = 0x1au,
    SQ_TITLE_STAT  = 0x1405u,
    SQ_VALUE_CHILD = 0x4ba7u,
    SQ_TEXT_BASE   = 0xfcu,
    SQ_STATUS_SLT  = Z8_SQ_VIDEO_CHILD_ROWS,
    SQ_FONT_FILE   = 0x207u,
    SQ_FONT_WIDE   = 0x21fu,
    SQ_UI_LEFT     = 0x285u,
    SQ_UI_TBACK    = 0x2a0u
};

/* ============================================================================
 * 1. Multilingual UTF-16LE Strings (Pure .rodata, Stage 3 CJK Audited)
 * ============================================================================ */
typedef struct {
    const uint16_t *en;
    const uint16_t *sc;
    const uint16_t *tc;
    const uint16_t *ja;
} SqLabel4;

#define W(s) ((const uint16_t *)u##s)
#define LABEL4(en_s, sc_s, tc_s, ja_s) { W(en_s), W(sc_s), W(tc_s), W(ja_s) }

static const SqLabel4 k_sq_title    = LABEL4("Slow & Quick (S&Q)", "慢与快动作 (S&Q)", "慢與快動作 (S&Q)", "スロー&クイック (S&Q)");
static const SqLabel4 k_sq_help     = LABEL4("Hold assigned button and rotate command dial to switch S&Q speed.",
                                             "按住已分配按钮并旋转指令拨盘以切换慢与快动作升降格。",
                                             "按住已指定按鍵並旋轉指令轉盤以切換慢與快動作升降格。",
                                             "割り当てたボタンを押しながらコマンドダイヤルで S&Q を切替えます。");
#ifndef V71R7_HOST_TEST
static const SqLabel4 k_sq_back     = LABEL4("Back", "返回", "返回", "戻る");
static const SqLabel4 k_sq_off      = LABEL4("Off", "关闭", "關閉", "OFF");
static const SqLabel4 k_sq_disabled = LABEL4("Disabled in Z8 Extensions", "已在 Z8 扩展设置中关闭", "已在 Z8 擴展設定中關閉", "Z8 拡張設定で OFF 中");
static const SqLabel4 k_sq_active   = LABEL4(" [Active]", " [当前]", " [目前]", " [選択中]");

static const SqLabel4 k_sq_vm_modes[Z8_SQ_MODE_COUNT] = {
    LABEL4("Off",               "关闭",              "關閉",              "OFF"),
    LABEL4("Slow -> 24p",       "升格慢放 -> 24p",   "升格慢放 -> 24p",   "スロー -> 24p"),
    LABEL4("Slow -> 25p",       "升格慢放 -> 25p",   "升格慢放 -> 25p",   "スロー -> 25p"),
    LABEL4("Slow -> 30p",       "升格慢放 -> 30p",   "升格慢放 -> 30p",   "スロー -> 30p"),
    LABEL4("Slow -> 50p",       "升格慢放 -> 50p",   "升格慢放 -> 50p",   "スロー -> 50p"),
    LABEL4("Slow -> 60p",       "升格慢放 -> 60p",   "升格慢放 -> 60p",   "スロー -> 60p"),
    LABEL4("Fast 2x (1/2)",     "降格快放 2x",       "降格快放 2x",       "クイック 2x"),
    LABEL4("Fast 4x (1/4)",     "降格快放 4x",       "降格快放 4x",       "クイック 4x"),
    LABEL4("Fast 8x (1/8)",     "降格快放 8x",       "降格快放 8x",       "クイック 8x"),
    LABEL4("Fast 12x (1/12)",   "降格快放 12x",      "降格快放 12x",      "クイック 12x"),
    LABEL4("Fast 24x (1/24)",   "降格快放 24x",      "降格快放 24x",      "クイック 24x"),
    LABEL4("Fast 30x (1/30)",   "降格快放 30x",      "降格快放 30x",      "クイック 30x"),
};

static const SqLabel4 k_sq_vm_short[Z8_SQ_MODE_COUNT] = {
    LABEL4("Off",      "关闭",    "關閉",    "OFF"),
    LABEL4("Slow 24p", "慢 24p",  "慢 24p",  "24p"),
    LABEL4("Slow 25p", "慢 25p",  "慢 25p",  "25p"),
    LABEL4("Slow 30p", "慢 30p",  "慢 30p",  "30p"),
    LABEL4("Slow 50p", "慢 50p",  "慢 50p",  "50p"),
    LABEL4("Slow 60p", "慢 60p",  "慢 60p",  "60p"),
    LABEL4("Fast 2x",  "快 2x",   "快 2x",   "2x"),
    LABEL4("Fast 4x",  "快 4x",   "快 4x",   "4x"),
    LABEL4("Fast 8x",  "快 8x",   "快 8x",   "8x"),
    LABEL4("Fast 12x", "快 12x",  "快 12x",  "12x"),
    LABEL4("Fast 24x", "快 24x",  "快 24x",  "24x"),
    LABEL4("Fast 30x", "快 30x",  "快 30x",  "30x"),
};
#endif

static const uint16_t *sq_pick4(const SqLabel4 *l, uint32_t lang) {
    if (lang == EXT_LANG_ZH_CN) return l->sc;
    if (lang == EXT_LANG_ZH_TW) return l->tc;
    if (lang == EXT_LANG_JA)    return l->ja;
    return l->en;
}

int sq_native_lookup_text(int32_t language, uint32_t text_id,
                          const uint16_t **text_out, uint32_t *bytes_out) {
    if (!text_out || !bytes_out) return 0;
    if (text_id == Z8_FP_F2_TITLE_TEXT_ID || text_id == Z8_FP_F2_HELP_TEXT_ID) {
        return fp_f2_lookup_text((uint32_t)language, text_id, text_out, bytes_out);
    }
    const SqLabel4 *lbl = NULL;
    if (text_id == Z8_SQ_TITLE_TEXT_ID) lbl = &k_sq_title;
    else if (text_id == Z8_SQ_HELP_TEXT_ID) lbl = &k_sq_help;
    else return 0;
    const uint16_t *s = sq_pick4(lbl, (uint32_t)language);
    uint32_t n = 0u;
    while (s[n]) ++n;
    *text_out = s;
    *bytes_out = n * (uint32_t)sizeof(uint16_t);
    return 1;
}

#ifndef V71R7_HOST_TEST

/* ============================================================================
 * 2. Native Video Shooting Menu Child Page (Page 0x551) — Zero Globals
 * ============================================================================ */
#define SQ_VIDEO_UI_MAGIC UINT32_C(0x31565153) /* 'SQV1' */

typedef struct {
    uint8_t record[24];
    uint8_t buffer[128];
} SqTextLease;

typedef struct {
    uint32_t    magic;
    uint8_t    *page;
    uint32_t    active;
    uint32_t    epoch;
    uint32_t    timer_epoch;
    uint32_t    language;
    uint32_t    bound;
    uint32_t    row_count;
    uint32_t    last_hash;
    SqTextLease saved_text[Z8_SQ_VIDEO_CHILD_ROWS + 1u];
    uint8_t     saved_fonts[2][16];
    uint8_t     saved_disabled[Z8_SQ_VIDEO_CHILD_ROWS];
    uint8_t     saved_gray[Z8_SQ_VIDEO_CHILD_ROWS];
} SqVideoUiCtx;

typedef struct {
    uint8_t  *page;
    uint32_t  event;
    uint32_t  target;
} SqMenuAction;

static SqVideoUiCtx *sq_vm_ctx_get(int create) {
    volatile Z8SqRuntimeState *st = z8_sq_state();
    uintptr_t p = (uintptr_t)__atomic_load_n(&st->sq_video_ui_ctx, __ATOMIC_ACQUIRE);
    if (p > 1u) {
        SqVideoUiCtx *u = (SqVideoUiCtx *)p;
        return (u->magic == SQ_VIDEO_UI_MAGIC) ? u : NULL;
    }
    if (!create || p == 1u) return NULL;
    uint64_t exp = 0u;
    if (!__atomic_compare_exchange_n(&st->sq_video_ui_ctx, &exp, UINT64_C(1),
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return NULL;
    SqVideoUiCtx *u = (SqVideoUiCtx *)ROM_HEAP_ALLOC((uint32_t)sizeof(SqVideoUiCtx), 0u);
    if (!u) {
        __atomic_store_n(&st->sq_video_ui_ctx, 0u, __ATOMIC_RELEASE);
        return NULL;
    }
    memset(u, 0, sizeof(*u));
    __atomic_store_n(&u->magic, SQ_VIDEO_UI_MAGIC, __ATOMIC_RELEASE);
    __atomic_store_n(&st->sq_video_ui_ctx, (uint64_t)(uintptr_t)u, __ATOMIC_RELEASE);
    return u;
}

static uintptr_t sq_ld_ptr(const uint8_t *m) {
    uintptr_t v;
    memcpy(&v, m, sizeof(v));
    return v;
}

static uint32_t sq_ld_u16(const uint8_t *m) {
    return (uint32_t)m[0] | ((uint32_t)m[1] << 8u);
}

static void sq_st_u16(uint8_t *m, uint16_t v) {
    memcpy(m, &v, sizeof(v));
}

static int sq_same_video_page(const void *page) {
    return page && sq_ld_ptr((const uint8_t *)page + 0x50u) == (uintptr_t)&v71nf_sq_video_child_desc;
}

static uint32_t sq_abs_row(const uint8_t *page) {
    return sq_ld_u16(page + 0x32u) + sq_ld_u16(page + 0x58u);
}

static void *sq_font_rec(uint32_t font) {
    return (void *)(uintptr_t)(UINT64_C(0xa032bf0c8) + 16u * font);
}

static void *sq_text_rec(uint32_t idx) {
    return (void *)(uintptr_t)(UINT64_C(0xa032bd4a8) + 24u * (SQ_TEXT_BASE + idx));
}

static void *sq_dis_flags(void) {
    return (void *)(uintptr_t)(UINT64_C(0xa032aa850) + Z8_SQ_VIDEO_ROW_BASE_ITEM - 0x2921u);
}

static void *sq_gray_flags(void) {
    return (void *)(uintptr_t)(UINT64_C(0xa032acac8) + Z8_SQ_VIDEO_ROW_BASE_ITEM - 0x2921u);
}

static int sq_timer_active(void (**cb_out)(void)) {
    int act = *(const volatile uint8_t *)(uintptr_t)UINT64_C(0xa032b4ba0) != 0u;
    if (cb_out) *cb_out = (void (*)(void))sq_ld_ptr((const uint8_t *)(uintptr_t)UINT64_C(0xa032b4bb0));
    return act;
}

static void sq_widgets_lease(SqVideoUiCtx *u, int save) {
    for (uint32_t i = 0u; i <= SQ_STATUS_SLT; ++i) {
        SqTextLease *l = &u->saved_text[i];
        uint8_t *rec = (uint8_t *)sq_text_rec(i);
        if (!rec) continue;
        uintptr_t buf = 0u;
        if (save) memcpy(l->record, rec, sizeof(l->record));
        memcpy(&buf, l->record + 8u, sizeof(buf));
        if (save) {
            if (buf) memcpy(l->buffer, (const void *)buf, sizeof(l->buffer));
        } else {
            if (buf) memcpy((void *)buf, l->buffer, sizeof(l->buffer));
            memcpy(rec, l->record, sizeof(l->record));
        }
    }
    const uint32_t fonts[2] = { SQ_FONT_FILE, SQ_FONT_WIDE };
    for (uint32_t i = 0u; i < 2u; ++i) {
        void *rec = sq_font_rec(fonts[i]);
        if (!rec) continue;
        if (save) memcpy(u->saved_fonts[i], rec, sizeof(u->saved_fonts[i]));
        else memcpy(rec, u->saved_fonts[i], sizeof(u->saved_fonts[i]));
    }
    void *fl = sq_dis_flags();
    if (fl) {
        if (save) memcpy(u->saved_disabled, fl, Z8_SQ_VIDEO_CHILD_ROWS);
        else memcpy(fl, u->saved_disabled, Z8_SQ_VIDEO_CHILD_ROWS);
    }
    void *gl = sq_gray_flags();
    if (gl) {
        if (save) memcpy(u->saved_gray, gl, Z8_SQ_VIDEO_CHILD_ROWS);
        else memcpy(gl, u->saved_gray, Z8_SQ_VIDEO_CHILD_ROWS);
    }
}

typedef struct {
    uint16_t buf[64];
    uint32_t len;
} SqWBuf;

static void sq_wb_init(SqWBuf *b) { b->len = 0u; b->buf[0] = 0u; }

static void sq_wb_cat_w(SqWBuf *b, const uint16_t *s) {
    if (!s) return;
    while (*s && b->len < 62u) b->buf[b->len++] = *s++;
    b->buf[b->len] = 0u;
}

static void sq_wb_cat_a(SqWBuf *b, const char *s) {
    if (!s) return;
    while (*s && b->len < 62u) b->buf[b->len++] = (uint16_t)(uint8_t)*s++;
    b->buf[b->len] = 0u;
}

static void sq_bind_wide(void *node, uint32_t slot_idx, uint32_t lang, const uint16_t *val) {
    if (!node) return;
    ROM_SET_WIDE(val, SQ_TEXT_BASE + slot_idx, SQ_FONT_WIDE);
    if (lang == EXT_LANG_JA || lang == EXT_LANG_ZH_CN || lang == EXT_LANG_ZH_TW) {
        uint8_t *fr = (uint8_t *)sq_font_rec(SQ_FONT_WIDE);
        if (fr) *fr = (uint8_t)ROM_TEXT_FONT(lang, 0x8aeu);
    }
    (void)ROM_BIND_TEXT(node, 0u, 0u);
    (void)ROM_BIND_TEXT(node, SQ_TEXT_BASE + slot_idx, 4u);
    ROM_DIRTY(node, 1u);
}

static void sq_vm_apply_layout(uint8_t *page, uint32_t count, uint32_t focus_row) {
    ext_menu_cancel_bounce(page);
    uint32_t old = sq_abs_row(page);
    if (old < Z8_SQ_VIDEO_CHILD_ROWS) ROM_ROW_FOCUS(page, old, 0u);
    for (uint32_t i = 0u; i < Z8_SQ_VIDEO_CHILD_ROWS; ++i) {
        uint32_t item = Z8_SQ_VIDEO_ROW_BASE_ITEM + i;
        int show = (i < count);
        void *widget = ROM_FIND_WIDGET(item, page + 0x18u);
        ROM_ROW_DISABLE(page, i, (uint32_t)!show);
        if (!widget) continue;
        uintptr_t rdraw = (uintptr_t)ROM_ROW_DRAW;
        memcpy((uint8_t *)widget + 0x48u, &rdraw, sizeof(rdraw));
        ROM_DIRTY(widget, (uint32_t)show);
        for (uint32_t cid = SQ_VALUE_CHILD; cid <= 0x4baau; ++cid) {
            void *ch = ROM_FIND_CHILD(page, item, cid);
            if (ch) ROM_DYNAMIC(ch, 0u);
        }
    }
    if (focus_row >= count) focus_row = 0u;
    uint16_t scroll = (focus_row >= 6u) ? (uint16_t)(focus_row - 5u) : 0u;
    uint16_t rel    = (uint16_t)(focus_row - scroll);
    sq_st_u16(page + 0x30u, (uint16_t)ROM_ROW_COUNT(page));
    sq_st_u16(page + 0x32u, rel);
    sq_st_u16(page + 0x58u, scroll);
    ROM_LIST_LAYOUT(page);
    for (uint32_t i = 0u; i < Z8_SQ_VIDEO_CHILD_ROWS; ++i) {
        uint8_t *w = (uint8_t *)ROM_FIND_WIDGET(Z8_SQ_VIDEO_ROW_BASE_ITEM + i, page + 0x18u);
        if (!w) continue;
        int16_t b[4];
        memcpy(b, w + 0x10u, sizeof(b));
        b[2] = (int16_t)(b[0] + 632);
        ROM_RECT(w, b);
        const int16_t t[4] = {
            (int16_t)(b[0] + 8), (int16_t)(b[1] + 8),
            (int16_t)(b[2] - 8), (int16_t)(b[1] + 48)
        };
        memcpy(w + 0xc0u, t, sizeof(t));
    }
    ROM_VIEW_LAYOUT(page);
    sq_st_u16(page + 0x32u, rel);
    sq_st_u16(page + 0x58u, scroll);
    uint32_t vid = ROM_VIEW_ID(2u);
    int16_t rect[4] = { 0, 0, 0, 0 };
    ROM_VIEW_RECT(vid, rect);
    int16_t vh = (int16_t)(rect[3] - rect[1]);
    rect[1] = (int16_t)(scroll * 56u);
    rect[3] = (int16_t)(rect[1] + vh);
    ROM_VIEW_SET(vid, rect);
    ROM_ROW_FOCUS(page, focus_row, 1u);
    ROM_SCROLLBAR(page);
    ext_menu_relayout_end_bar(page);
}

static void sq_vm_release(SqVideoUiCtx *u) {
    if (!u || !u->page) return;
    uint8_t *page = u->page;
    if (ROM_CURRENT_PAGE() == page && sq_same_video_page(page)) ext_menu_cancel_bounce(page);
    u->page = NULL;
    ++u->epoch;
    u->timer_epoch = 0u;
    void (*cb)(void) = NULL;
    if (sq_timer_active(&cb) && cb == sq_video_menu_timer) ROM_TIMER_CANCEL(SQ_TIMER_SLOT);
    ROM_DRAW_FENCE();
    sq_widgets_lease(u, 0);
    u->active = 0u;
    u->bound = 0u;
}

static void sq_vm_maybe_timer(SqVideoUiCtx *u) {
    if (u && u->active && !sq_timer_active(NULL)) {
        u->timer_epoch = u->epoch;
        if (!ROM_TIMER_START(SQ_TIMER_SLOT, 200u, sq_video_menu_timer)) u->timer_epoch = 0u;
    }
}

static void sq_vm_render(SqVideoUiCtx *u, uint8_t *page, int relayout, int initial_focus) {
    z8_sq_sync_native_state();
    int enabled = z8_sq_is_enabled();
    const volatile Z8SqRuntimeState *st = z8_sq_state();
    uint32_t mode = enabled ? __atomic_load_n(&st->mode, __ATOMIC_ACQUIRE) : Z8_SQ_MODE_OFF;
    if (mode >= Z8_SQ_MODE_COUNT) mode = Z8_SQ_MODE_OFF;
    uint32_t valid_mask = (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == EXT_SQ_CFG_MAGIC)
                              ? (__atomic_load_n(&st->valid_mode_mask, __ATOMIC_ACQUIRE) & Z8_SQ_MASK_ALL)
                              : Z8_SQ_MASK_ALL;
    if ((valid_mask & 1u) == 0u) valid_mask = Z8_SQ_MASK_ALL;
    uint32_t lang = ROM_LANGUAGE();
    uint32_t cnt  = enabled ? Z8_SQ_VIDEO_CHILD_ROWS : 2u;

    uint32_t h = ((uint32_t)(enabled ? 1u : 0u) << 28u) ^ (lang << 20u) ^ (valid_mask << 8u) ^ mode;
    if (!u->bound || relayout || cnt != u->row_count || lang != u->language || h != u->last_hash) {
        if (lang != u->language && u->bound) {
            void *ff = sq_font_rec(SQ_FONT_FILE);
            void *fw = sq_font_rec(SQ_FONT_WIDE);
            if (ff) memcpy(ff, u->saved_fonts[0], sizeof(u->saved_fonts[0]));
            if (fw) memcpy(fw, u->saved_fonts[1], sizeof(u->saved_fonts[1]));
        }
        if (!u->bound || relayout || cnt != u->row_count) {
            uint32_t frow = initial_focus ? (enabled ? mode : 1u) : sq_abs_row(page);
            sq_vm_apply_layout(page, cnt, frow);
            u->row_count = cnt;
        }
        for (uint32_t i = 0u; i < cnt; ++i) {
            SqWBuf wb;
            sq_wb_init(&wb);
            if (!enabled) {
                sq_wb_cat_w(&wb, sq_pick4((i == 0u) ? &k_sq_disabled : &k_sq_back, lang));
            } else if (i < Z8_SQ_MODE_COUNT) {
                if (i == mode) sq_wb_cat_a(&wb, "* ");
                sq_wb_cat_w(&wb, sq_pick4(&k_sq_vm_modes[i], lang));
                if (i == mode) sq_wb_cat_w(&wb, sq_pick4(&k_sq_active, lang));
            } else {
                sq_wb_cat_w(&wb, sq_pick4(&k_sq_back, lang));
            }
            uint32_t item = Z8_SQ_VIDEO_ROW_BASE_ITEM + i;
            void *node = ROM_FIND_WIDGET(item, page + 0x18u);
            sq_bind_wide(node, i, lang, wb.buf);
            uint32_t gray = (enabled && i < Z8_SQ_MODE_COUNT && (valid_mask & (1u << i)) == 0u) ? 1u : 0u;
            ROM_ITEM_GRAY(page, item, gray);
        }
        void *st_w = ROM_FIND_WIDGET(SQ_TITLE_STAT, page + 0x18u);
        if (st_w) {
            const SqLabel4 *sl = enabled ? &k_sq_vm_short[mode] : &k_sq_off;
            ROM_DYNAMIC(st_w, 1u);
            sq_bind_wide(st_w, SQ_STATUS_SLT, lang, sq_pick4(sl, lang));
        }
        FN(0x403b0c90, void (*)(void *))(page);
        if (!u->bound) u->bound = 1u;
        u->language = lang;
        u->last_hash = h;
        ROM_MARK(page + 0x18u, UINT64_C(0x403efe48));
        ROM_REDRAW(UINT64_C(0x403efe74), 3u, 7u);
    }
    sq_vm_maybe_timer(u);
}

int sq_video_menu_entry(void *page) {
    if (!sq_same_video_page(page)) return 0;
    SqVideoUiCtx *u = sq_vm_ctx_get(1);
    if (!u) return 0;
    if (!u->active || u->page != page) {
        sq_vm_release(u);
        u->page = (uint8_t *)page;
        u->active = 1u;
        ++u->epoch;
        u->bound = 0u;
        u->language = UINT32_MAX;
        sq_widgets_lease(u, 1);
    }
    sq_vm_render(u, (uint8_t *)page, 1, 1);
    return 0;
}

int sq_video_menu_exit(void *page) {
    SqVideoUiCtx *u = sq_vm_ctx_get(0);
    if (u && u->active && u->page == page) sq_vm_release(u);
    return 0;
}

int sq_video_menu_refresh(void *page) {
    SqVideoUiCtx *u = sq_vm_ctx_get(0);
    if (!u || !u->active || u->page != page || !sq_same_video_page(page)) return 0;
    sq_vm_render(u, (uint8_t *)page, (u->bound == 1u) ? 1 : 0, (u->bound == 1u) ? 1 : 0);
    return 0;
}

void sq_video_menu_timer(void) {
    SqVideoUiCtx *u = sq_vm_ctx_get(0);
    if (!u || !u->active || !u->timer_epoch || u->timer_epoch != u->epoch) return;
    if (ROM_CURRENT_PAGE() != u->page || !sq_same_video_page(u->page)) {
        sq_vm_release(u);
        return;
    }
    if (ext_menu_touch_busy()) {
        sq_vm_maybe_timer(u);
        return;
    }
    int first_post = (u->bound == 1u);
    if (first_post) u->bound = 2u;
    sq_vm_render(u, u->page, first_post, first_post);
}

int sq_video_menu_back_action(void *action_arg) {
    SqMenuAction *a = (SqMenuAction *)action_arg;
    if (!a) return 0;
    if (a->event == SQ_UI_LEFT || a->event == SQ_UI_TBACK) {
        ROM_STOCK_BACK_ACTION(a);
    }
    return 0;
}

int sq_video_menu_activate(void *action_arg) {
    SqMenuAction *a = (SqMenuAction *)action_arg;
    SqVideoUiCtx *u = sq_vm_ctx_get(0);
    if (!a || !u || !u->active || u->page != a->page || !sq_same_video_page(a->page)) return 0;
    uint32_t ev = a->event;
    if (ev != 0x286u && ev != 0x28bu && ev != 0x29fu && ev != 0x2aeu) return 0;
    uint32_t row = sq_abs_row(u->page);
    if (row >= u->row_count) return 0;

    if (!z8_sq_is_enabled()) {
        if (row == 1u) a->target = Z8_SQ_VIDEO_PARENT_PAGE;
        return 0;
    }

    z8_sq_sync_native_state();
    const volatile Z8SqRuntimeState *st = z8_sq_state();
    uint32_t valid_mask = __atomic_load_n(&st->valid_mode_mask, __ATOMIC_ACQUIRE) & Z8_SQ_MASK_ALL;
    if ((valid_mask & 1u) == 0u) valid_mask = Z8_SQ_MASK_ALL;

    if (row < Z8_SQ_MODE_COUNT) {
        if ((valid_mask & (1u << row)) == 0u) return 0; /* Block OK on greyed-out mode */
        ext_cfg_apply_sq_mode_mute(row, 1u);
    } else if (row == 12u) {
        a->target = Z8_SQ_VIDEO_PARENT_PAGE;
        return 0;
    }

    int first_post = (u->bound == 1u);
    if (first_post) u->bound = 2u;
    sq_vm_render(u, u->page, first_post, 0);
    return 0;
}

/* ============================================================================
 * 3. Native g2 Custom Controls (Page 0x1F6 + Page 0x235 Row 94)
 * ============================================================================ */
static void sq_g2_apply_overlays(void *page) {
    if (!page || !z8_sq_is_enabled()) return;
    const volatile Z8SqRuntimeState *st = z8_sq_state();
    uint32_t bank = __atomic_load_n(&st->active_bank, __ATOMIC_ACQUIRE) & 3u;
    uint32_t mask = __atomic_load_n(&st->g2_btn_mask[bank], __ATOMIC_ACQUIRE);
    if (mask == 0u) return;

    uint8_t *p = (uint8_t *)page;
    for (uint32_t b = 0u; b < Z8_SQ_G2_BTN_COUNT; ++b) {
        if ((mask & (1u << b)) == 0u) continue;
        const Z8SqG2BtnInfo *info = z8_sq_g2_btn_info(b);
        if (!info) continue;
        if (ROM_GET_SETTING(info->setting_id) != 0u) continue;
        void *row_w = ROM_FIND_WIDGET(info->item_id, p + 0x18u);
        if (row_w) ROM_SET_RES(row_w, info->dial_bmp);
        void *ch_w = ROM_FIND_CHILD(page, info->item_id, SQ_VALUE_CHILD);
        if (ch_w) ROM_SET_RES(ch_w, Z8_SQ_MENU_ICON_BMP);
    }
}

int sq_g2_entry(void *page) {
    z8_sq_sync_native_state();
    int rc = ROM_G2_GRID_ENTRY(page);
    sq_g2_apply_overlays(page);
    return rc;
}

int sq_g2_refresh(void *page) {
    z8_sq_sync_native_state();
    int rc = ROM_G2_GRID_REFRESH(page);
    sq_g2_apply_overlays(page);
    return rc;
}

static uint32_t sq_g2_parent_btn_row(void) {
    void *parent = NULL;
    ROM_GET_PARENT(&parent, 1u);
    if (!parent) return UINT32_MAX;
    const uint8_t *pp = (const uint8_t *)parent;
    return sq_ld_u16(pp + 0x32u) + sq_ld_u16(pp + 0x58u);
}

int sq_g2_pick_entry(void *page) {
    z8_sq_sync_native_state();
    int rc = ROM_G2_PICK_ENTRY(page);
    if (!page) return rc;

    uint32_t btn_row = sq_g2_parent_btn_row();
    int g2_bit = (btn_row < 26u) ? z8_sq_g2_find_by_row(btn_row) : -1;
    int show_sq = (z8_sq_is_enabled() && g2_bit >= 0);

    ROM_ROW_DISABLE(page, 94u, show_sq ? 0u : 1u);
    void *row_w = ROM_FIND_WIDGET(Z8_SQ_G2_PICK_ITEM, (uint8_t *)page + 0x18u);
    if (row_w) {
        void *ch = ROM_FIND_CHILD_W(row_w, SQ_VALUE_CHILD);
        if (ch) {
            if (show_sq) {
                ROM_SET_ATTR1(ch, 0x4000u, 0u);
                ROM_SET_ATTR2(ch, 0x4000u, 0u);
            } else {
                ROM_SET_ATTR1(ch, 0x1000u, 250u);
                ROM_SET_ATTR2(ch, 0x1000u, 250u);
            }
        }
    }

    if (show_sq) {
        const volatile Z8SqRuntimeState *st = z8_sq_state();
        uint32_t bank = __atomic_load_n(&st->active_bank, __ATOMIC_ACQUIRE) & 3u;
        uint32_t mask = __atomic_load_n(&st->g2_btn_mask[bank], __ATOMIC_ACQUIRE);
        if ((mask & (1u << (uint32_t)g2_bit)) != 0u) {
            ROM_ITEM_MARK(page, Z8_SQ_G2_NONE_ITEM, 0u);
            ROM_ITEM_FOCUS(page, Z8_SQ_G2_PICK_ITEM);
            ROM_ITEM_MARK(page, Z8_SQ_G2_PICK_ITEM, 1u);
        } else {
            ROM_ITEM_MARK(page, Z8_SQ_G2_PICK_ITEM, 0u);
        }
    }
    return rc;
}

int sq_g2_pick_select_sq(void *action) {
    (void)action;
    if (!z8_sq_is_enabled()) return 0;
    z8_sq_sync_native_state();

    void *page = ROM_CURRENT_PAGE();
    uint32_t btn_row = sq_g2_parent_btn_row();
    int g2_bit = (btn_row < 26u) ? z8_sq_g2_find_by_row(btn_row) : -1;
    if (g2_bit < 0) return 0;

    const Z8SqG2BtnInfo *info = z8_sq_g2_btn_info((uint32_t)g2_bit);
    if (!info) return 0;

    /* Cleanly set Nikon NVRAM to 0 (None) and unpair any Fn1/Fn2 paired function */
    uint32_t old_val = page ? ROM_G2_GET_BTN_VAL(page, btn_row) : ROM_GET_SETTING(info->setting_id);
    ROM_SET_SETTING(info->setting_id, 0u);
    (void)ROM_G2_UNPAIR_A(btn_row, old_val);
    (void)ROM_G2_UNPAIR_B(btn_row, old_val);

    uint32_t bank = ROM_GET_SETTING(Z8_SQ_BANK_SETTING_ID) & 3u;
    __atomic_store_n(&z8_sq_state()->active_bank, bank, __ATOMIC_RELEASE);
    z8_sq_runtime_set_g2_binding(bank, (uint32_t)g2_bit, 1);
    return 0;
}

int sq_g2_pick_select_none(void *action) {
    uint32_t btn_row = sq_g2_parent_btn_row();
    int g2_bit = (btn_row < 26u) ? z8_sq_g2_find_by_row(btn_row) : -1;
    if (g2_bit >= 0) {
        uint32_t bank = ROM_GET_SETTING(Z8_SQ_BANK_SETTING_ID) & 3u;
        z8_sq_runtime_set_g2_binding(bank, (uint32_t)g2_bit, 0);
    }
    return ROM_G2_PICK_SELECT(action);
}

/* ============================================================================
 * 4. Native g1 Custom i-Menu (Page 0x1F4 + Page 0x1F5 Row 39)
 * ============================================================================ */
static void sq_g1_apply_grid_overlays(void *page) {
    if (!page || !z8_sq_is_enabled()) return;
    uint32_t mask = __atomic_load_n(&z8_sq_state()->g1_slot_mask, __ATOMIC_ACQUIRE) & 0x0FFFu;
    if (mask == 0u) return;

    uint8_t *p = (uint8_t *)page;
    for (uint32_t s = 0u; s < Z8_SQ_G1_SLOT_COUNT; ++s) {
        if ((mask & (1u << s)) == 0u) continue;
        if (ROM_GET_SETTING(Z8_SQ_G1_SETTING_BASE + s) != Z8_SQ_G1_DISABLE_VAL) continue;
        void *w = ROM_FIND_WIDGET(0x0A70u + s, p + 0x18u);
        if (w) ROM_G1_SET_BMP(w, Z8_SQ_MENU_ICON_BMP);
    }
}

int sq_g1_grid_entry(void *page) {
    z8_sq_sync_native_state();
    int rc = ROM_G1_GRID_ENTRY(page);
    sq_g1_apply_grid_overlays(page);
    return rc;
}

int sq_g1_grid_refresh(void *page) {
    z8_sq_sync_native_state();
    int rc = ROM_G1_GRID_REFRESH(page);
    sq_g1_apply_grid_overlays(page);
    return rc;
}

static int32_t sq_g1_focused_slot(void) {
    int16_t slot = *(const volatile int16_t *)(uintptr_t)UINT64_C(0xA032FA108);
    if (slot < 0 || slot >= (int16_t)Z8_SQ_G1_SLOT_COUNT) return -1;
    return (int32_t)slot;
}

int sq_g1_pick_entry(void *page) {
    z8_sq_sync_native_state();
    int rc = ROM_G1_PICK_ENTRY(page);
    if (!page) return rc;

    int show_sq = z8_sq_is_enabled();
    ROM_ROW_DISABLE(page, 39u, show_sq ? 0u : 1u);

    if (show_sq) {
        int32_t slot = sq_g1_focused_slot();
        if (slot >= 0) {
            uint32_t mask = __atomic_load_n(&z8_sq_state()->g1_slot_mask, __ATOMIC_ACQUIRE);
            if ((mask & (1u << (uint32_t)slot)) != 0u) {
                ROM_ITEM_MARK(page, Z8_SQ_G1_DISABLE_ITEM, 0u);
                ROM_ITEM_FOCUS(page, Z8_SQ_G1_PICK_ITEM);
                ROM_ITEM_MARK(page, Z8_SQ_G1_PICK_ITEM, 1u);
            } else {
                ROM_ITEM_MARK(page, Z8_SQ_G1_PICK_ITEM, 0u);
            }
        }
    }
    return rc;
}

int sq_g1_pick_select_sq(void *action) {
    if (!z8_sq_is_enabled()) return 0;
    int32_t slot = sq_g1_focused_slot();
    /* Write stock 38 (Disable) to NVRAM via stock handler so Safe Bypass stays clean */
    int rc = ROM_G1_PICK_DISABLE(action);
    if (slot >= 0) {
        z8_sq_runtime_set_g1_binding((uint32_t)slot, 1);
    }
    return rc;
}

int sq_g1_pick_select_disable(void *action) {
    int32_t slot = sq_g1_focused_slot();
    if (slot >= 0) {
        z8_sq_runtime_set_g1_binding((uint32_t)slot, 0);
    }
    return ROM_G1_PICK_DISABLE(action);
}

#endif /* !V71R7_HOST_TEST */
