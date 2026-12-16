/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan unit test for Video i-Menu rear touchscreen S&Q switching
 * (Hook 23: 0x4048B2BC -> sq_imenu_on_activate) and Landscape/Portrait i-Menu
 * page detection (Page 0x5D8 / Page 0x61F) in production sq_engine.c.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sq_engine.h"
#include "ext_menu.h"
#include "fp_f2_ui.h"

/* Host-test globals required by sq_engine.c & z8_nf_shared.h */
Z8NfControlState z8_nf_host_ctrl;
Z8SqRuntimeState z8_sq_host_state;
uint32_t z8_sq_host_movie_mode = 0u;
uint32_t z8_sq_host_liveview_ok = 0u;
uint32_t z8_sq_host_rec_state = 0u;
uint32_t z8_sq_host_native_orient = 0u;
uint32_t z8_sq_host_portrait_gate = 0u;
uint32_t z8_sq_host_imenu_open = 0u;
uint32_t z8_sq_host_imenu_mode_id = 0u;
uint32_t z8_sq_host_imenu_slot = 0u;
int16_t  z8_sq_host_g1_slot = -1;
uint32_t z8_sq_host_pb_play_codec = 0u;
uint32_t z8_sq_host_pb_mp4_codec = 0u;
uint32_t z8_sq_host_pb_mp4_w = 0u;
uint32_t z8_sq_host_pb_mp4_h = 0u;
uint32_t z8_sq_host_pb_mp4_ctts_state = 0u;

static uint32_t s_host_filetype = 6u;       /* 6 = N-RAW */
static uint32_t s_host_fps_enum = 0u;       /* 0 = 120p */
static uint32_t s_host_g1_nvram[12];

uint32_t z8_sq_host_get_setting(uint32_t setting_id) {
    if (setting_id == Z8_SQ_VIDEO_FILETYPE_ID) return s_host_filetype;
    if (setting_id == Z8_SQ_VIDEO_FPS_NRAW_ID ||
        setting_id == Z8_SQ_VIDEO_FPS_H265_10_ID ||
        setting_id == Z8_SQ_VIDEO_FPS_H264_ID) {
        return s_host_fps_enum;
    }
    if (setting_id >= Z8_SQ_G1_SETTING_BASE &&
        setting_id < Z8_SQ_G1_SETTING_BASE + Z8_SQ_G1_SLOT_COUNT) {
        return s_host_g1_nvram[setting_id - Z8_SQ_G1_SETTING_BASE];
    }
    return 0u;
}

void z8_fp_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words) {
    (void)raw_body; (void)decoded_words;
}
void z8_fp_f2_sync_native_state(void) {}
void z8_ext_save_sq_cfg(void) {}
void sq_native_ui_notify_mode_changed(void) {}

static void reset_video_imenu(uint16_t g1_mask, uint32_t fps_enum) {
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    memset(&z8_sq_host_state, 0, sizeof(z8_sq_host_state));
    z8_nf_host_ctrl.magic = Z8_NF_CTRL_MAGIC;
    z8_nf_host_ctrl.enabled_mask = Z8_NF_MOD_ALL;
    s_host_filetype = 6u;
    s_host_fps_enum = fps_enum;
    for (uint32_t s = 0u; s < Z8_SQ_G1_SLOT_COUNT; ++s) {
        s_host_g1_nvram[s] = ((g1_mask & (1u << s)) != 0u) ? Z8_SQ_G1_DISABLE_VAL : 1u;
    }

    ExtSqCfg cfg;
    ext_sq_cfg_default(&cfg);
    cfg.master_on = 1u;
    cfg.mode = (uint8_t)Z8_SQ_MODE_OFF;
    cfg.g1_slot_mask = g1_mask;
    ext_sq_cfg_finalize(&cfg, 1u);
    z8_sq_runtime_apply_v2(&cfg);

    z8_sq_host_movie_mode = 1u;
    z8_sq_host_liveview_ok = 1u;
    z8_sq_host_rec_state = 0u;
    z8_sq_host_imenu_open = 1u;
    z8_sq_host_imenu_mode_id = Z8_SQ_IMENU_MODE_VIDEO;
    z8_sq_host_imenu_slot = 0u;
}

static void test_imenu_page_ids(void) {
    assert(z8_sq_is_imenu_page_id(Z8_SQ_IMENU_PAGE_LAND) == 1); /* 0x5D8 landscape */
    assert(z8_sq_is_imenu_page_id(Z8_SQ_IMENU_PAGE_PORT) == 1); /* 0x61F portrait */
    assert(z8_sq_is_imenu_page_id(0x0000u) == 0);
    assert(z8_sq_is_imenu_page_id(0x05D5u) == 0);
    assert(z8_sq_is_imenu_page_id(0x0551u) == 0);
}

static void test_touch_activate_ntsc_120p_cycle(void) {
    /* NTSC 120p: legal modes are Off, Slow 24p/30p/60p, Fast 2x..30x (10 modes) */
    reset_video_imenu((uint16_t)(1u << 10u), 0u /* 120p */);
    z8_sq_host_imenu_slot = 10u;

    const uint32_t expected[] = {
        Z8_SQ_MODE_SLOW_24P, Z8_SQ_MODE_SLOW_30P, Z8_SQ_MODE_SLOW_60P,
        Z8_SQ_MODE_FAST_2X,  Z8_SQ_MODE_FAST_4X,  Z8_SQ_MODE_FAST_8X,
        Z8_SQ_MODE_FAST_12X, Z8_SQ_MODE_FAST_24X, Z8_SQ_MODE_FAST_30X,
        Z8_SQ_MODE_OFF
    };
    for (size_t i = 0u; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        z8_sq_host_state.imenu_redraw_req = 0u;
        z8_nf_host_ctrl.save_dirty_mask = 0u;
        assert(sq_imenu_on_activate() == 1u);
        assert(z8_sq_host_state.mode == expected[i]);
        assert(z8_sq_host_state.imenu_hits == (uint32_t)(i + 1u));
        assert(z8_sq_host_state.imenu_redraw_req == 1u);
        assert((z8_nf_host_ctrl.save_dirty_mask & Z8_NF_SAVE_SQ) != 0u);
    }
}

static void test_touch_activate_pal_50p_and_fps_refresh(void) {
    /* Start at 120p with mode=Slow 60p, then camera switches to PAL 50p before tap:
     * z8_sq_sync_native_state() clamps Slow 60p -> Slow 50p? No, 50p only allows Slow 25p,
     * so clamp Slow 60p -> Slow 25p, then tap steps Slow 25p -> Fast 2x! */
    reset_video_imenu((uint16_t)(1u << 3u), 3u /* 50p */);
    z8_sq_host_state.mode = Z8_SQ_MODE_SLOW_60P;
    z8_sq_host_imenu_slot = 3u;

    assert(sq_imenu_on_activate() == 1u);
    assert(z8_sq_host_state.cached_cap_fps == 50u);
    assert(z8_sq_host_state.valid_mode_mask == UINT32_C(0x0FC5));
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_FAST_2X);
    assert(z8_sq_host_state.imenu_hits == 1u);
}

static void test_touch_activate_guards_and_passthrough(void) {
    /* 1. Unbound tile -> passthrough (returns 0), mode untouched */
    reset_video_imenu((uint16_t)(1u << 10u), 0u);
    z8_sq_host_imenu_slot = 2u;
    assert(sq_imenu_on_activate() == 0u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_OFF);
    assert(z8_sq_host_state.imenu_hits == 0u);

    /* 2. Photo mode (movie_mode == 0) -> passthrough */
    z8_sq_host_imenu_slot = 10u;
    z8_sq_host_movie_mode = 0u;
    assert(sq_imenu_on_activate() == 0u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_OFF);

    /* 3. Non-Video i-menu mode_id (e.g. Photo 0x4F or sub-menu) -> passthrough */
    z8_sq_host_movie_mode = 1u;
    z8_sq_host_imenu_mode_id = 0x4Fu;
    assert(sq_imenu_on_activate() == 0u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_OFF);

    /* 4. Master switch OFF -> passthrough */
    z8_sq_host_imenu_mode_id = Z8_SQ_IMENU_MODE_VIDEO;
    z8_sq_runtime_set_master(0u);
    assert(sq_imenu_on_activate() == 0u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_OFF);

    /* 5. SAFE.FLAG bypass -> passthrough */
    reset_video_imenu((uint16_t)(1u << 10u), 0u);
    z8_sq_host_imenu_slot = 10u;
    z8_nf_host_ctrl.safe_bypass = 1u;
    assert(sq_imenu_on_activate() == 0u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_OFF);

    /* 6. Closed i-Menu (top page is neither 0x5D8 nor 0x61F) with stale mode_id/slot ->
     *    must return 0 (passthrough) and NEVER step mode or request redraw! */
    reset_video_imenu((uint16_t)(1u << 10u), 0u);
    z8_sq_host_imenu_slot = 10u;
    z8_sq_host_imenu_open = 0u;
    z8_sq_host_state.imenu_redraw_req = 0u;
    z8_nf_host_ctrl.save_dirty_mask = 0u;
    assert(sq_imenu_on_activate() == 0u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_OFF);
    assert(z8_sq_host_state.imenu_hits == 0u);
    assert(z8_sq_host_state.imenu_redraw_req == 0u);
    assert(z8_nf_host_ctrl.save_dirty_mask == 0u);

    /* 7. Active recording guard (rec_state != 0):
     *    - Hook 23 swallows (returns 1u fail-closed so stock 0x4048A6C8(0xE0) is never
     *      entered if cached disable bit 8 was stale) while keeping mode, active_mode,
     *      active_stride, imenu_hits, imenu_redraw_req, and save_dirty_mask untouched.
     *    - Hook 7 keeps S&Q tile disabled during recording, re-enables when idle.
     *    - Hook 6 Path A ignores OK and Command Dial while recording. */
    reset_video_imenu((uint16_t)(1u << 10u), 0u);
    z8_sq_host_imenu_slot = 10u;
    z8_sq_host_state.mode = Z8_SQ_MODE_FAST_30X; /* next step would wrap to OFF & clobber stride! */
    z8_sq_host_state.active_mode = Z8_SQ_MODE_FAST_30X;
    z8_sq_host_state.active_stride = 30u;
    z8_sq_host_rec_state = 1u;
    z8_sq_host_state.imenu_redraw_req = 0u;
    z8_nf_host_ctrl.save_dirty_mask = 0u;
    assert(sq_imenu_override_disable(1u, Z8_SQ_IMENU_MODE_VIDEO, 10u) == 1u);
    assert(sq_imenu_on_activate() == 1u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_FAST_30X);
    assert(z8_sq_host_state.active_mode == Z8_SQ_MODE_FAST_30X);
    assert(z8_sq_host_state.active_stride == 30u);
    assert(z8_sq_host_state.imenu_hits == 0u);
    assert(z8_sq_host_state.imenu_redraw_req == 0u);
    assert(z8_nf_host_ctrl.save_dirty_mask == 0u);

    uint8_t raw_rec[0x80];
    uint32_t dec_rec[8];
    memset(raw_rec, 0, sizeof(raw_rec));
    memset(dec_rec, 0, sizeof(dec_rec));
    raw_rec[0x4Au] = 1u;
    dec_rec[1] = 1u;
    dec_rec[4] = 1u;
    sq_on_key_decode(raw_rec, dec_rec);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_FAST_30X);
    assert(z8_sq_host_state.active_stride == 30u);
    assert(z8_sq_host_state.imenu_hits == 0u);
    assert(z8_sq_host_state.imenu_redraw_req == 0u);

    /* Recording stopped -> Hook 7 un-greys tile again */
    z8_sq_host_rec_state = 0u;
    assert(sq_imenu_override_disable(1u, Z8_SQ_IMENU_MODE_VIDEO, 10u) == 0u);

    /* 8. Self-heal: if NVRAM was reassigned from 38 (Disable) to a stock function,
     *    sq_imenu_on_activate() must clear the stale g1 bit and pass through! */
    reset_video_imenu((uint16_t)(1u << 10u), 0u);
    z8_sq_host_imenu_slot = 10u;
    s_host_g1_nvram[10] = 5u; /* stock function */
    assert(sq_imenu_on_activate() == 0u);
    assert((z8_sq_host_state.g1_slot_mask & (1u << 10u)) == 0u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_OFF);
}

static void test_multislot_and_physical_ok_no_double_step(void) {
    /* Multi-slot binding: slots 0 and 11 bound; both respond to touch tap */
    reset_video_imenu((uint16_t)((1u << 0u) | (1u << 11u)), 2u /* 60p */);
    z8_sq_host_imenu_slot = 0u;
    assert(sq_imenu_on_activate() == 1u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_SLOW_24P);

    z8_sq_host_imenu_slot = 11u;
    assert(sq_imenu_on_activate() == 1u);
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_SLOW_30P);

    /* Physical OK in Hook 6 swallows decoded_words[0]/[1] so stock never fires ev=0x1c */
    uint8_t raw_body[0x80];
    uint32_t decoded[8];
    memset(raw_body, 0, sizeof(raw_body));
    memset(decoded, 0, sizeof(decoded));
    raw_body[0x4Au] = 1u;
    decoded[1] = 1u; /* OK/J */
    sq_on_key_decode(raw_body, decoded);
    assert((decoded[1] & 1u) == 0u); /* swallowed -> Hook 23 not invoked -> no double-step */
    assert(z8_sq_host_state.mode == Z8_SQ_MODE_FAST_2X); /* 60p skips Slow 50/60p */
    assert(z8_sq_host_state.imenu_hits == 3u);

    /* Verify async redraw request is consumed by z8_sq_imenu_poll_redraw() */
    assert(z8_sq_host_state.imenu_redraw_req == 1u);
    z8_sq_imenu_poll_redraw();
    assert(z8_sq_host_state.imenu_redraw_req == 0u);
}

int main(void) {
    test_imenu_page_ids();
    test_touch_activate_ntsc_120p_cycle();
    test_touch_activate_pal_50p_and_fps_refresh();
    test_touch_activate_guards_and_passthrough();
    test_multislot_and_physical_ok_no_double_step();
    printf("PASS: test_sq_imenu_touch_host (Hook 23 Video i-Menu touch switch + Page 0x5D8/0x61F + guards)\n");
    return 0;
}
