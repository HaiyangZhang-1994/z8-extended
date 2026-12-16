/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan Unit Tests for Nikon Z8 C 4.71 Native Photo f2 Face Priority UI.
 *
 * Covers:
 *   1. Z8FpF2State ABI & 16 ROM-verified button table invariants + row lookup (16 valid + 9 excluded).
 *   2. Binding / unbinding across Custom Settings Banks A/B/C/D (0..3), multi-button masks, idempotency.
 *   3. NVRAM self-heal in z8_fp_f2_sync_native_state() + bank switching + heal_count/sync_count/save_dirty_mask.
 *   4. SAFE.FLAG & Z8_NF_MOD_FACEPRIO==0 passthrough + z8_fp_f2_reset_dormant().
 *   5. Native Page 0x1D1 Grid callbacks (fp_f2_grid_entry, fp_f2_grid_refresh) child 0x4BA7 -> 0x810D overlay.
 *   6. Native Page 0x221 Picker callbacks (fp_f2_pick_entry, fp_f2_pick_select_fp, fp_f2_pick_select_none):
 *        - Row 119 enable on supported rows vs disable on excluded rows (3, 8, 15, 18, 20..24) & SAFE.FLAG
 *        - Focus + mark 0x3012 / unmark 0x32A6 when bound
 *        - NVRAM 0 (None) write + unpair_a/unpair_b(btn_row, old_val) on select
 *        - None row clears only the target button bit in active bank and chains to stock pick_select
 *   7. Hook 21 fp_f2_override_focus_text() across bound/unbound/excluded/other-bank/SAFE.FLAG cases.
 *   8. Multilingual UTF-16LE text lookup (0x1F6E / 0x1F6F) both directly (fp_f2_lookup_text)
 *      and via sq_native_lookup_text() forwarding across EN / zh-CN / zh-TW / JA.
 *   9. Generated fp_f2_ro_tables.c static descriptor/vector/event-program invariants.
 *  10. sq_imenu_pngs.h 14th icon (0x810D) valid 72x36 8-bit grayscale PNG verification.
 *
 * Build & run:
 *   clang -DV71R7_HOST_TEST -fsanitize=address,undefined -fno-sanitize-recover=all \
 *     -g -O1 -Wall -Wextra -Werror \
 *     -Iwork/include -Iwork/ext_menu -Iwork/allinone -Iwork/subject-select \
 *     -Iwork/faceprio/include -Iwork/nf_ptp -Iwork/filmsim/src/include -Iwork/lut_core \
 *     tests/test_fp_f2_host.c work/ext_menu/fp_f2_ui.c \
 *     work/ext_menu/fp_f2_ro_tables.c work/ext_menu/sq_native_ui.c -o /tmp/test_fp_f2_host \
 *   && /tmp/test_fp_f2_host
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ext_menu.h"
#include "fp_f2_ui.h"
#include "sq_imenu_pngs.h"

/* Host backing globals required by z8_nf_shared.h under V71R7_HOST_TEST */
Z8NfControlState z8_nf_host_ctrl;
Z8FpF2State      z8_fp_f2_host_state;
Z8FpF2HostMocks  z8_fp_f2_host_mocks;

/* ============================================================================
 * Mock Nikon Firmware Environment
 * ============================================================================ */
typedef struct {
    uint32_t bank;
    uint32_t nvram[4][Z8_FP_F2_BTN_COUNT]; /* per-bank NVRAM values */
    uint8_t  parent_page[0x80];
    uint8_t  cur_page[0x80];
    int      parent_valid;

    /* Call trace counters & captured arguments */
    int      grid_entry_calls;
    int      grid_refresh_calls;
    int      pick_entry_calls;
    int      pick_select_calls;

    int      set_res_calls;
    uint32_t set_res_items[32];
    uint32_t set_res_ids[32];

    int      set_attr1_calls;
    uint32_t last_attr1_a, last_attr1_b;
    int      set_attr2_calls;
    uint32_t last_attr2_a, last_attr2_b;

    int      row_disable_calls;
    uint32_t last_disable_row, last_disable_val;

    int      item_focus_calls;
    uint32_t last_focus_item;

    int      item_mark_calls;
    uint32_t mark_items[8];
    uint32_t mark_vals[8];

    int      set_setting_calls;
    uint32_t last_set_id, last_set_val;

    int      unpair_a_calls;
    uint32_t last_unpair_a_row, last_unpair_a_old;
    int      unpair_b_calls;
    uint32_t last_unpair_b_row, last_unpair_b_old;

    uint32_t btn_val_override;
    int      use_btn_val_override;
} MockEnv;

static MockEnv g_env;

/* Synthetic widget tags so mock find_child / set_res know which item was touched */
static uint8_t g_fake_row_widget;
static uint8_t g_fake_child_widget[Z8_FP_F2_BTN_COUNT + 1u];

static void mock_set_parent_row(uint16_t row_off, uint16_t scroll_off) {
    memset(g_env.parent_page, 0, sizeof(g_env.parent_page));
    g_env.parent_page[0x32] = (uint8_t)(row_off & 0xFFu);
    g_env.parent_page[0x33] = (uint8_t)((row_off >> 8u) & 0xFFu);
    g_env.parent_page[0x58] = (uint8_t)(scroll_off & 0xFFu);
    g_env.parent_page[0x59] = (uint8_t)((scroll_off >> 8u) & 0xFFu);
    g_env.parent_valid = 1;
}

static void *mock_current_page(void) {
    return g_env.cur_page;
}

static void mock_get_parent(void **out, uint32_t depth) {
    assert(depth == 1u);
    *out = g_env.parent_valid ? (void *)g_env.parent_page : NULL;
}

static void *mock_find_widget(uint32_t item_id, void *parent_ctx) {
    assert(parent_ctx == (void *)(g_env.cur_page + 0x18u));
    if (item_id == Z8_FP_F2_PICK_ITEM) return &g_fake_row_widget;
    return NULL;
}

static void *mock_find_child(void *page, uint32_t item_id, uint32_t child_id) {
    assert(page == (void *)g_env.cur_page);
    assert(child_id == Z8_FP_F2_VALUE_CHILD);
    for (uint32_t i = 0u; i < Z8_FP_F2_BTN_COUNT; ++i) {
        const Z8FpF2BtnInfo *bi = z8_fp_f2_btn_info(i);
        if (bi && bi->item_id == item_id) return &g_fake_child_widget[i];
    }
    return NULL;
}

static void *mock_find_child_w(void *row_w, uint32_t child_id) {
    assert(row_w == &g_fake_row_widget);
    assert(child_id == Z8_FP_F2_VALUE_CHILD);
    return &g_fake_child_widget[Z8_FP_F2_BTN_COUNT];
}

static void mock_set_res(void *w, uint32_t res_id) {
    assert(g_env.set_res_calls < 32);
    uint32_t item = 0u;
    for (uint32_t i = 0u; i < Z8_FP_F2_BTN_COUNT; ++i) {
        if (w == &g_fake_child_widget[i]) {
            item = z8_fp_f2_btn_info(i)->item_id;
            break;
        }
    }
    assert(item != 0u);
    g_env.set_res_items[g_env.set_res_calls] = item;
    g_env.set_res_ids[g_env.set_res_calls]   = res_id;
    g_env.set_res_calls++;
}

static void mock_set_attr1(void *w, uint32_t a, uint32_t b) {
    assert(w == &g_fake_child_widget[Z8_FP_F2_BTN_COUNT]);
    g_env.set_attr1_calls++;
    g_env.last_attr1_a = a;
    g_env.last_attr1_b = b;
}

static void mock_set_attr2(void *w, uint32_t a, uint32_t b) {
    assert(w == &g_fake_child_widget[Z8_FP_F2_BTN_COUNT]);
    g_env.set_attr2_calls++;
    g_env.last_attr2_a = a;
    g_env.last_attr2_b = b;
}

static uint32_t mock_get_setting(uint32_t setting_id) {
    if (setting_id == Z8_FP_F2_BANK_SET_ID) return g_env.bank;
    for (uint32_t i = 0u; i < Z8_FP_F2_BTN_COUNT; ++i) {
        if (z8_fp_f2_btn_info(i)->setting_id == setting_id) {
            return g_env.nvram[g_env.bank & 3u][i];
        }
    }
    assert(!"unexpected setting_id in mock_get_setting");
    return 0u;
}

static void mock_set_setting(uint32_t setting_id, uint32_t val) {
    g_env.set_setting_calls++;
    g_env.last_set_id  = setting_id;
    g_env.last_set_val = val;
    for (uint32_t i = 0u; i < Z8_FP_F2_BTN_COUNT; ++i) {
        if (z8_fp_f2_btn_info(i)->setting_id == setting_id) {
            g_env.nvram[g_env.bank & 3u][i] = val;
            return;
        }
    }
    assert(!"unexpected setting_id in mock_set_setting");
}

static void mock_row_disable(void *page, uint32_t row, uint32_t dis) {
    assert(page == (void *)g_env.cur_page);
    g_env.row_disable_calls++;
    g_env.last_disable_row = row;
    g_env.last_disable_val = dis;
}

static void mock_item_focus(void *page, uint32_t item_id) {
    assert(page == (void *)g_env.cur_page);
    g_env.item_focus_calls++;
    g_env.last_focus_item = item_id;
}

static void mock_item_mark(void *page, uint32_t item_id, uint32_t mark) {
    assert(page == (void *)g_env.cur_page);
    assert(g_env.item_mark_calls < 8);
    g_env.mark_items[g_env.item_mark_calls] = item_id;
    g_env.mark_vals[g_env.item_mark_calls]  = mark;
    g_env.item_mark_calls++;
}

static int mock_grid_entry(void *page)   { assert(page == g_env.cur_page); g_env.grid_entry_calls++; return 11; }
static int mock_grid_refresh(void *page) { assert(page == g_env.cur_page); g_env.grid_refresh_calls++; return 22; }
static int mock_pick_entry(void *page)   { assert(page == g_env.cur_page); g_env.pick_entry_calls++; return 33; }
static int mock_pick_select(void *act)   { (void)act; g_env.pick_select_calls++; return 44; }

static uint32_t mock_get_btn_val(void *page, uint32_t btn_row) {
    assert(page == (void *)g_env.cur_page);
    if (g_env.use_btn_val_override) return g_env.btn_val_override;
    int bit = z8_fp_f2_find_by_row(btn_row);
    assert(bit >= 0);
    return g_env.nvram[g_env.bank & 3u][bit];
}

static uint32_t mock_unpair_a(uint32_t btn_row, uint32_t old_val) {
    g_env.unpair_a_calls++;
    g_env.last_unpair_a_row = btn_row;
    g_env.last_unpair_a_old = old_val;
    return 0x1D8u;
}

static uint32_t mock_unpair_b(uint32_t btn_row, uint32_t old_val) {
    g_env.unpair_b_calls++;
    g_env.last_unpair_b_row = btn_row;
    g_env.last_unpair_b_old = old_val;
    return 0x1D8u;
}

static void reset_trace(void) {
    g_env.grid_entry_calls = 0;
    g_env.grid_refresh_calls = 0;
    g_env.pick_entry_calls = 0;
    g_env.pick_select_calls = 0;
    g_env.set_res_calls = 0;
    g_env.set_attr1_calls = 0;
    g_env.set_attr2_calls = 0;
    g_env.row_disable_calls = 0;
    g_env.item_focus_calls = 0;
    g_env.item_mark_calls = 0;
    g_env.set_setting_calls = 0;
    g_env.unpair_a_calls = 0;
    g_env.unpair_b_calls = 0;
    g_env.use_btn_val_override = 0;
    g_env.btn_val_override = 0u;
}

static void reset_all(void) {
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    memset(&z8_fp_f2_host_state, 0, sizeof(z8_fp_f2_host_state));
    memset(&g_env, 0, sizeof(g_env));

    z8_nf_host_ctrl.magic        = Z8_NF_CTRL_MAGIC;
    z8_nf_host_ctrl.boot_phase   = Z8_NF_BOOT_ACTIVE;
    z8_nf_host_ctrl.safe_bypass  = 0u;
    z8_nf_host_ctrl.enabled_mask = Z8_NF_MOD_FACEPRIO | Z8_NF_MOD_SQ;

    z8_fp_f2_host_mocks = (Z8FpF2HostMocks){
        .current_page = mock_current_page,
        .get_parent   = mock_get_parent,
        .find_widget  = mock_find_widget,
        .find_child   = mock_find_child,
        .find_child_w = mock_find_child_w,
        .set_res      = mock_set_res,
        .set_attr1    = mock_set_attr1,
        .set_attr2    = mock_set_attr2,
        .get_setting  = mock_get_setting,
        .set_setting  = mock_set_setting,
        .row_disable  = mock_row_disable,
        .item_focus   = mock_item_focus,
        .item_mark    = mock_item_mark,
        .grid_entry   = mock_grid_entry,
        .grid_refresh = mock_grid_refresh,
        .pick_entry   = mock_pick_entry,
        .pick_select  = mock_pick_select,
        .get_btn_val  = mock_get_btn_val,
        .unpair_a     = mock_unpair_a,
        .unpair_b     = mock_unpair_b,
    };
}

/* ============================================================================
 * Test Suites
 * ============================================================================ */
static void test_suite1_buttons_and_abi(void) {
    assert(sizeof(Z8FpF2State) == 64u);
    assert(Z8_NF_FP_F2_STATE_VA == UINT64_C(0xA1171FD00));
    assert(Z8_FP_F2_STATE_MAGIC == UINT32_C(0x32465046));
    assert(z8_fp_f2_btn_info(16u) == NULL);
    assert(z8_fp_f2_btn_info(999u) == NULL);

    /* Expected 16 supported Page 0x1D1 rows and 9 excluded rows */
    const uint32_t expected_rows[16] = {
        0u, 1u, 2u, 4u, 5u, 6u, 7u, 9u, 10u, 11u, 12u, 13u, 14u, 16u, 17u, 19u
    };
    const uint32_t excluded_rows[9] = {
        3u, 8u, 15u, 18u, 20u, 21u, 22u, 23u, 24u
    };

    for (uint32_t i = 0u; i < 16u; ++i) {
        const Z8FpF2BtnInfo *b = z8_fp_f2_btn_info(i);
        assert(b != NULL);
        assert(b->row_idx == expected_rows[i]);
        assert(b->word_idx <= 2u);
        assert(b->bit_mask != 0u && (b->bit_mask & (b->bit_mask - 1u)) == 0u); /* single bit */
        assert(b->setting_id >= UINT32_C(0x02000000));
        assert(b->short_name != NULL && b->short_name[0] != '\0');
        assert(z8_fp_f2_find_by_row(expected_rows[i]) == (int)i);
        /* Ensure unique item_id, setting_id, and (word_idx, bit_mask) */
        for (uint32_t j = 0u; j < i; ++j) {
            const Z8FpF2BtnInfo *o = z8_fp_f2_btn_info(j);
            assert(b->item_id != o->item_id);
            assert(b->setting_id != o->setting_id);
            assert(!(b->word_idx == o->word_idx && b->bit_mask == o->bit_mask));
        }
    }
    for (uint32_t i = 0u; i < 9u; ++i) {
        assert(z8_fp_f2_find_by_row(excluded_rows[i]) == -1);
    }
    assert(z8_fp_f2_find_by_row(25u) == -1);
    assert(z8_fp_f2_find_by_row(UINT32_MAX) == -1);

    /* Spot-check critical well-known buttons against spec §3 */
    assert(z8_fp_f2_btn_info(Z8_FP_F2_BIT_FN1)->word_idx   == 0u && z8_fp_f2_btn_info(Z8_FP_F2_BIT_FN1)->bit_mask   == 0x00004000u);
    assert(z8_fp_f2_btn_info(Z8_FP_F2_BIT_FN2)->word_idx   == 2u && z8_fp_f2_btn_info(Z8_FP_F2_BIT_FN2)->bit_mask   == 0x00004000u);
    assert(z8_fp_f2_btn_info(Z8_FP_F2_BIT_VFN)->word_idx   == 1u && z8_fp_f2_btn_info(Z8_FP_F2_BIT_VFN)->bit_mask   == 0x02000000u);
    assert(z8_fp_f2_btn_info(Z8_FP_F2_BIT_FN3)->word_idx   == 2u && z8_fp_f2_btn_info(Z8_FP_F2_BIT_FN3)->bit_mask   == 0x00002000u);
    assert(z8_fp_f2_btn_info(Z8_FP_F2_BIT_AF_ON)->word_idx == 0u && z8_fp_f2_btn_info(Z8_FP_F2_BIT_AF_ON)->bit_mask == 0x00200000u);
    assert(z8_fp_f2_btn_info(Z8_FP_F2_BIT_V_AF)->word_idx  == 0u && z8_fp_f2_btn_info(Z8_FP_F2_BIT_V_AF)->bit_mask  == 0x00100000u);

    printf("[PASS] Suite 1: Z8FpF2State ABI & 16-button ROM table + 9 excluded rows\n");
}

static void test_suite2_banks_and_bindings(void) {
    reset_all();
    assert(z8_fp_f2_active_mask() == 0u); /* before init */

    /* Bind Fn2 (bit 1) + V-Fn (bit 2) in Bank A (0), AF-ON (bit 4) in Bank B (1),
     * Play (bit 7) + Rel (bit 15) in Bank D (3). */
    z8_fp_f2_set_binding(0u, Z8_FP_F2_BIT_FN2, 1u);
    assert(z8_fp_f2_state()->magic == Z8_FP_F2_STATE_MAGIC);
    assert((z8_nf_host_ctrl.save_dirty_mask & Z8_NF_SAVE_FACEPRIO) != 0u);

    /* Idempotency: re-binding same bit must NOT set save_dirty_mask again */
    z8_nf_host_ctrl.save_dirty_mask = 0u;
    z8_fp_f2_set_binding(0u, Z8_FP_F2_BIT_FN2, 1u);
    assert(z8_nf_host_ctrl.save_dirty_mask == 0u);

    /* Out-of-range bit ignored safely */
    z8_fp_f2_set_binding(0u, 16u, 1u);
    assert(z8_nf_host_ctrl.save_dirty_mask == 0u);

    z8_fp_f2_set_binding(0u, Z8_FP_F2_BIT_VFN, 1u);
    z8_fp_f2_set_binding(1u, Z8_FP_F2_BIT_AF_ON, 1u);
    z8_fp_f2_set_binding(3u, 7u, 1u);
    z8_fp_f2_set_binding(3u, 15u, 1u);

    /* Switch active banks via sync */
    g_env.bank = 0u;
    z8_fp_f2_sync_native_state();
    assert(z8_fp_f2_active_mask() == ((1u << Z8_FP_F2_BIT_FN2) | (1u << Z8_FP_F2_BIT_VFN)));

    g_env.bank = 1u;
    z8_fp_f2_sync_native_state();
    assert(z8_fp_f2_active_mask() == (1u << Z8_FP_F2_BIT_AF_ON));

    g_env.bank = 2u;
    z8_fp_f2_sync_native_state();
    assert(z8_fp_f2_active_mask() == 0u);

    g_env.bank = 3u;
    z8_fp_f2_sync_native_state();
    assert(z8_fp_f2_active_mask() == ((1u << 7u) | (1u << 15u)));

    /* Unbind one bit in Bank D, keep the other */
    z8_nf_host_ctrl.save_dirty_mask = 0u;
    z8_fp_f2_set_binding(3u, 7u, 0u);
    assert(z8_fp_f2_active_mask() == (1u << 15u));
    assert((z8_nf_host_ctrl.save_dirty_mask & Z8_NF_SAVE_FACEPRIO) != 0u);

    printf("[PASS] Suite 2: Multi-button bindings across Banks A/B/C/D + idempotency\n");
}

static void test_suite3_nvram_self_heal(void) {
    reset_all();
    z8_fp_f2_ensure_init();
    z8_fp_f2_set_binding(0u, Z8_FP_F2_BIT_FN1, 1u);
    z8_fp_f2_set_binding(0u, Z8_FP_F2_BIT_FN2, 1u);
    z8_fp_f2_set_binding(0u, Z8_FP_F2_BIT_FN3, 1u);
    z8_fp_f2_set_binding(1u, Z8_FP_F2_BIT_FN2, 1u);

    /* User reassigns Fn2 & Fn3 in Bank A to stock Nikon functions (NVRAM != 0) */
    g_env.bank = 0u;
    g_env.nvram[0][Z8_FP_F2_BIT_FN1] = 0u;   /* still None -> stays bound */
    g_env.nvram[0][Z8_FP_F2_BIT_FN2] = 0x12u; /* e.g. AF-area mode */
    g_env.nvram[0][Z8_FP_F2_BIT_FN3] = 0x25u; /* e.g. Playback */
    z8_nf_host_ctrl.save_dirty_mask = 0u;

    z8_fp_f2_sync_native_state();
    assert(z8_fp_f2_active_mask() == (1u << Z8_FP_F2_BIT_FN1));
    assert(z8_fp_f2_state()->heal_count == 2u);
    assert(z8_fp_f2_state()->sync_count == 1u);
    assert((z8_nf_host_ctrl.save_dirty_mask & Z8_NF_SAVE_FACEPRIO) != 0u);
    /* Bank B's Fn2 must remain untouched */
    assert(z8_fp_f2_state()->f2_btn_mask[1] == (1u << Z8_FP_F2_BIT_FN2));

    /* Subsequent sync with no further drift must NOT touch heal_count or dirty mask */
    z8_nf_host_ctrl.save_dirty_mask = 0u;
    z8_fp_f2_sync_native_state();
    assert(z8_fp_f2_state()->heal_count == 2u);
    assert(z8_fp_f2_state()->sync_count == 2u);
    assert(z8_nf_host_ctrl.save_dirty_mask == 0u);

    printf("[PASS] Suite 3: NVRAM self-heal clears overwritten buttons & preserves others\n");
}

static void test_suite4_safe_flag_and_module_gate(void) {
    reset_all();
    z8_fp_f2_set_binding(0u, Z8_FP_F2_BIT_FN2, 1u);
    assert(z8_fp_f2_active_mask() == (1u << Z8_FP_F2_BIT_FN2));
    assert(fp_f2_override_focus_text(0x0273u, 1u) == Z8_FP_F2_TITLE_TEXT_ID);

    /* SAFE.FLAG engaged -> full passthrough */
    z8_nf_host_ctrl.safe_bypass = 1u;
    assert(z8_fp_f2_is_enabled() == 0);
    assert(z8_fp_f2_active_mask() == 0u);
    assert(fp_f2_override_focus_text(0x0273u, 1u) == 0x0273u);

    reset_trace();
    assert(fp_f2_grid_entry(g_env.cur_page) == 11);
    assert(g_env.grid_entry_calls == 1);
    assert(g_env.set_res_calls == 0); /* zero icon overlays under SAFE.FLAG */

    reset_trace();
    mock_set_parent_row(1u, 0u); /* Fn2 */
    assert(fp_f2_pick_entry(g_env.cur_page) == 33);
    assert(g_env.row_disable_calls == 1);
    assert(g_env.last_disable_row == Z8_FP_F2_PICK_FP_ROW);
    assert(g_env.last_disable_val == 1u); /* Row 119 disabled under SAFE.FLAG */
    assert(g_env.last_attr1_a == 0x1000u && g_env.last_attr1_b == 250u);
    assert(g_env.item_focus_calls == 0 && g_env.item_mark_calls == 0);

    /* Module mask disabled -> also full passthrough */
    z8_nf_host_ctrl.safe_bypass = 0u;
    z8_nf_host_ctrl.enabled_mask = Z8_NF_MOD_SQ; /* no FACEPRIO */
    assert(z8_fp_f2_is_enabled() == 0);
    assert(z8_fp_f2_active_mask() == 0u);
    assert(fp_f2_override_focus_text(0x0273u, 1u) == 0x0273u);

    /* Re-enable module -> works again, then reset_dormant zeroes state */
    z8_nf_host_ctrl.enabled_mask = Z8_NF_MOD_FACEPRIO;
    assert(z8_fp_f2_active_mask() == (1u << Z8_FP_F2_BIT_FN2));
    z8_fp_f2_reset_dormant();
    assert(z8_fp_f2_state()->magic == 0u);
    assert(z8_fp_f2_active_mask() == 0u);

    printf("[PASS] Suite 4: SAFE.FLAG & module_mask passthrough + dormant reset\n");
}

static void test_suite5_grid_and_picker_callbacks(void) {
    reset_all();
    z8_fp_f2_ensure_init();
    g_env.bank = 2u; /* Bank C */
    /* Bind Fn2 (bit 1, row 1, item 0x3255) and V-Fn (bit 2, row 2, item 0x3260) */
    z8_fp_f2_set_binding(2u, Z8_FP_F2_BIT_FN2, 1u);
    z8_fp_f2_set_binding(2u, Z8_FP_F2_BIT_VFN, 1u);

    /* Grid entry & refresh must sync bank C and overlay 0x4BA7 -> 0x810D on both bound buttons */
    reset_trace();
    assert(fp_f2_grid_entry(g_env.cur_page) == 11);
    assert(g_env.grid_entry_calls == 1);
    assert(g_env.set_res_calls == 2);
    assert(g_env.set_res_items[0] == 0x3255u && g_env.set_res_ids[0] == Z8_FP_F2_MENU_ICON_BMP);
    assert(g_env.set_res_items[1] == 0x3260u && g_env.set_res_ids[1] == Z8_FP_F2_MENU_ICON_BMP);

    reset_trace();
    assert(fp_f2_grid_refresh(g_env.cur_page) == 22);
    assert(g_env.grid_refresh_calls == 1);
    assert(g_env.set_res_calls == 2);

    /* Picker entry on bound button (Fn2, row = 1 via row_off=1, scroll=0):
     * Row 119 enabled, attr 0x4000/0, None (0x32A6) unmarked, 0x3012 focused & marked! */
    reset_trace();
    mock_set_parent_row(1u, 0u);
    assert(fp_f2_pick_entry(g_env.cur_page) == 33);
    assert(g_env.last_disable_row == Z8_FP_F2_PICK_FP_ROW && g_env.last_disable_val == 0u);
    assert(g_env.last_attr1_a == 0x4000u && g_env.last_attr1_b == 0u);
    assert(g_env.last_attr2_a == 0x4000u && g_env.last_attr2_b == 0u);
    assert(g_env.item_focus_calls == 1 && g_env.last_focus_item == Z8_FP_F2_PICK_ITEM);
    assert(g_env.item_mark_calls == 2);
    assert(g_env.mark_items[0] == Z8_FP_F2_NONE_ITEM && g_env.mark_vals[0] == 0u);
    assert(g_env.mark_items[1] == Z8_FP_F2_PICK_ITEM && g_env.mark_vals[1] == 1u);

    /* Picker entry on unbound supported button (Rel, row = 19 via row_off=5, scroll=14):
     * Row 119 enabled, 0x3012 unmarked, focus untouched. */
    reset_trace();
    mock_set_parent_row(5u, 14u);
    assert(fp_f2_pick_entry(g_env.cur_page) == 33);
    assert(g_env.last_disable_row == Z8_FP_F2_PICK_FP_ROW && g_env.last_disable_val == 0u);
    assert(g_env.item_focus_calls == 0);
    assert(g_env.item_mark_calls == 1);
    assert(g_env.mark_items[0] == Z8_FP_F2_PICK_ITEM && g_env.mark_vals[0] == 0u);

    /* Picker entry on EXCLUDED button (Row 3 = Lens Fn, Row 18 = Lens Ring, Row 20 = Sub-Sel):
     * Row 119 MUST be disabled! */
    const uint16_t excl[] = { 3u, 8u, 15u, 18u, 20u, 24u };
    for (size_t i = 0; i < sizeof(excl) / sizeof(excl[0]); ++i) {
        reset_trace();
        mock_set_parent_row(excl[i], 0u);
        assert(fp_f2_pick_entry(g_env.cur_page) == 33);
        assert(g_env.last_disable_row == Z8_FP_F2_PICK_FP_ROW && g_env.last_disable_val == 1u);
        assert(g_env.last_attr1_a == 0x1000u && g_env.last_attr1_b == 250u);
        assert(g_env.item_focus_calls == 0 && g_env.item_mark_calls == 0);
    }

    /* Select Row 119 on Fn1 (row 0, bit 0) when Fn1 previously held Power Zoom (0x42):
     * must write NVRAM = 0, invoke unpair_a(0, 0x42) & unpair_b(0, 0x42), bind bit 0 in Bank C,
     * and set save_dirty_mask! */
    reset_trace();
    mock_set_parent_row(0u, 0u);
    g_env.nvram[2][Z8_FP_F2_BIT_FN1] = 0x42u;
    z8_nf_host_ctrl.save_dirty_mask = 0u;
    assert(fp_f2_pick_select_fp(NULL) == 0);
    assert(g_env.set_setting_calls == 1);
    assert(g_env.last_set_id == z8_fp_f2_btn_info(Z8_FP_F2_BIT_FN1)->setting_id);
    assert(g_env.last_set_val == 0u);
    assert(g_env.nvram[2][Z8_FP_F2_BIT_FN1] == 0u);
    assert(g_env.unpair_a_calls == 1 && g_env.last_unpair_a_row == 0u && g_env.last_unpair_a_old == 0x42u);
    assert(g_env.unpair_b_calls == 1 && g_env.last_unpair_b_row == 0u && g_env.last_unpair_b_old == 0x42u);
    assert((z8_fp_f2_active_mask() & (1u << Z8_FP_F2_BIT_FN1)) != 0u);
    assert((z8_nf_host_ctrl.save_dirty_mask & Z8_NF_SAVE_FACEPRIO) != 0u);

    /* Select Row 118 (None) on Fn2 (row 1, bit 1): clears bit 1 ONLY and chains to stock pick_select */
    reset_trace();
    mock_set_parent_row(1u, 0u);
    z8_nf_host_ctrl.save_dirty_mask = 0u;
    assert(fp_f2_pick_select_none((void *)0x1234) == 44);
    assert(g_env.pick_select_calls == 1);
    assert((z8_fp_f2_active_mask() & (1u << Z8_FP_F2_BIT_FN2)) == 0u);
    assert((z8_fp_f2_active_mask() & (1u << Z8_FP_F2_BIT_FN1)) != 0u);
    assert((z8_fp_f2_active_mask() & (1u << Z8_FP_F2_BIT_VFN)) != 0u);
    assert((z8_nf_host_ctrl.save_dirty_mask & Z8_NF_SAVE_FACEPRIO) != 0u);

    printf("[PASS] Suite 5: Page 0x1D1 Grid overlays & Page 0x221 Picker select/none/unpair flows\n");
}

static void test_suite6_hook21_focus_override(void) {
    reset_all();
    z8_fp_f2_ensure_init();
    g_env.bank = 1u;
    z8_fp_f2_set_binding(1u, Z8_FP_F2_BIT_AF_ON, 1u); /* row 5 */
    z8_fp_f2_set_binding(0u, Z8_FP_F2_BIT_FN2, 1u);   /* row 1 in Bank A only */
    z8_fp_f2_sync_native_state();

    /* Bound row 5 in active Bank B -> overridden to 0x1F6E */
    assert(fp_f2_override_focus_text(0x0273u, 5u) == Z8_FP_F2_TITLE_TEXT_ID);
    /* Row 1 is bound in Bank A, NOT Bank B -> original text ID returned */
    assert(fp_f2_override_focus_text(0x0273u, 1u) == 0x0273u);
    /* Excluded row 3 / out-of-range row 25 -> original text ID returned */
    assert(fp_f2_override_focus_text(0x0555u, 3u) == 0x0555u);
    assert(fp_f2_override_focus_text(0x0555u, 25u) == 0x0555u);

    printf("[PASS] Suite 6: Hook 21 fp_f2_override_focus_text() per-bank & bounds checks\n");
}

static void test_suite7_multilingual_text_and_forwarding(void) {
    const uint32_t langs[4] = { 0u, EXT_LANG_ZH_CN, EXT_LANG_ZH_TW, EXT_LANG_JA };
    const uint32_t ids[2]   = { Z8_FP_F2_TITLE_TEXT_ID, Z8_FP_F2_HELP_TEXT_ID };

    for (uint32_t l = 0u; l < 4u; ++l) {
        for (uint32_t k = 0u; k < 2u; ++k) {
            const uint16_t *t1 = NULL, *t2 = NULL;
            uint32_t b1 = 0u, b2 = 0u;
            assert(fp_f2_lookup_text(langs[l], ids[k], &t1, &b1) == 1);
            assert(t1 != NULL && b1 >= 8u && (b1 & 1u) == 0u);
            assert(t1[b1 / 2u] == 0u);

            /* Verify sq_native_lookup_text() forwards 0x1F6E / 0x1F6F identically */
            assert(sq_native_lookup_text((int32_t)langs[l], ids[k], &t2, &b2) == 1);
            assert(t2 == t1 && b2 == b1);
        }
        /* Existing S&Q IDs (0x1F6C / 0x1F6D) must remain unaffected */
        const uint16_t *tsq = NULL;
        uint32_t bsq = 0u;
        assert(sq_native_lookup_text((int32_t)langs[l], Z8_SQ_TITLE_TEXT_ID, &tsq, &bsq) == 1);
        assert(tsq != NULL && bsq > 0u);
        assert(sq_native_lookup_text((int32_t)langs[l], Z8_SQ_HELP_TEXT_ID, &tsq, &bsq) == 1);
        assert(tsq != NULL && bsq > 0u);
    }

    /* Unknown IDs & NULL out-pointers return 0 */
    const uint16_t *t = NULL;
    uint32_t b = 0u;
    assert(fp_f2_lookup_text(0u, 0x1F6Cu, &t, &b) == 0);
    assert(fp_f2_lookup_text(0u, 0x9999u, &t, &b) == 0);
    assert(fp_f2_lookup_text(0u, Z8_FP_F2_TITLE_TEXT_ID, NULL, &b) == 0);
    assert(fp_f2_lookup_text(0u, Z8_FP_F2_TITLE_TEXT_ID, &t, NULL) == 0);

    printf("[PASS] Suite 7: Multilingual UTF-16LE text (0x1F6E/0x1F6F) + sq_native_lookup_text forwarding\n");
}

static void test_suite8_ro_tables_and_png_0x810d(void) {
    /* Verify generated RO tables from work/ext_menu/fp_f2_ro_tables.c */
    assert(v71nf_fp_f2_grid_vector[0] == fp_f2_grid_entry);
    assert(v71nf_fp_f2_grid_vector[4] == fp_f2_grid_refresh);
    assert(v71nf_fp_f2_pick_vector[0] == fp_f2_pick_entry);

    assert(v71nf_fp_f2_pick_desc.count == Z8_FP_F2_PICK_ROWS);
    assert(v71nf_fp_f2_pick_desc.rows != NULL);
    assert(v71nf_fp_f2_pick_desc.events != NULL);

    const ExtMenuRow *rows = (const ExtMenuRow *)v71nf_fp_f2_pick_desc.rows;
    const ExtMenuRow *r118 = &rows[Z8_FP_F2_PICK_NONE_ROW];
    const ExtMenuRow *r119 = &rows[Z8_FP_F2_PICK_FP_ROW];
    assert(r118->words[6] == Z8_FP_F2_NONE_ITEM);
    assert(r119->words[0] == Z8_FP_F2_TITLE_TEXT_ID);
    assert(r119->words[1] == Z8_FP_F2_HELP_TEXT_ID);
    assert(r119->words[2] == Z8_FP_F2_TITLE_TEXT_ID);
    assert(r119->words[5] == Z8_FP_F2_MENU_ICON_BMP);
    assert(r119->words[6] == Z8_FP_F2_PICK_ITEM);

    /* Verify Row 118 & Row 119 event programs have 0x286 / 0x2AE wired to our callbacks + target 0x68D */
    const void *const *ev_tbl = (const void *const *)v71nf_fp_f2_pick_desc.events;
    const ExtMenuEventEntry *ev118 = (const ExtMenuEventEntry *)ev_tbl[Z8_FP_F2_PICK_NONE_ROW];
    const ExtMenuEventEntry *ev119 = (const ExtMenuEventEntry *)ev_tbl[Z8_FP_F2_PICK_FP_ROW];
    int n118 = 0, n119 = 0;
    for (int i = 0; i < 15; ++i) {
        if (ev118[i].event == 0x286u || ev118[i].event == 0x2AEu) {
            assert(ev118[i].callback == fp_f2_pick_select_none);
            assert(ev118[i].target == 0x68Du);
            n118++;
        }
        if (ev119[i].event == 0x286u || ev119[i].event == 0x2AEu) {
            assert(ev119[i].callback == fp_f2_pick_select_fp);
            assert(ev119[i].target == 0x68Du);
            n119++;
        }
    }
    assert(n118 == 2 && n119 == 2);

    /* Verify 14th icon (0x810D) in sq_imenu_pngs.h: valid 72x36 8-bit grayscale PNG */
    assert(Z8_SQ_IMENU_BMP_COUNT == 14u);
    assert(Z8_FP_F2_MENU_ICON_BMP == 0x810Du);
    const uint8_t *png = k_sq_imenu_png_ptrs[13];
    uint32_t plen = k_sq_imenu_png_sizes[13];
    assert(png != NULL && plen >= 48u && plen <= 1200u);
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
    assert(memcmp(png, sig, 8) == 0);
    assert(memcmp(png + 12, "IHDR", 4) == 0);
    uint32_t pw = ((uint32_t)png[16] << 24) | ((uint32_t)png[17] << 16) | ((uint32_t)png[18] << 8) | png[19];
    uint32_t ph = ((uint32_t)png[20] << 24) | ((uint32_t)png[21] << 16) | ((uint32_t)png[22] << 8) | png[23];
    assert(pw == 72u && ph == 36u);
    assert(png[24] == 8u && png[25] == 0u); /* 8-bit grayscale */
    assert(memcmp(png + plen - 8, "IEND", 4) == 0);

    printf("[PASS] Suite 8: fp_f2_ro_tables.c (120 rows, 0x3012) & 0x810D PNG (%u B, 72x36 L8)\n", plen);
}

int main(void) {
    test_suite1_buttons_and_abi();
    test_suite2_banks_and_bindings();
    test_suite3_nvram_self_heal();
    test_suite4_safe_flag_and_module_gate();
    test_suite5_grid_and_picker_callbacks();
    test_suite6_hook21_focus_override();
    test_suite7_multilingual_text_and_forwarding();
    test_suite8_ro_tables_and_png_0x810d();
    printf("ALL 8 FP_F2 HOST SUITES PASSED (ASan+UBSan clean)!\n");
    return 0;
}
