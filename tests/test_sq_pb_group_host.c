/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan unit test for S&Q playback reorder group fix (Hook 22: 0x40CF9A04)
 * and MoviePlayCfg slow-mo sanitizer (Hook 19: 0x4071AFF0) in production sq_engine.c.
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

uint32_t z8_sq_host_get_setting(uint32_t setting_id) { (void)setting_id; return 0u; }
void z8_fp_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words) {
    (void)raw_body; (void)decoded_words;
}
void z8_fp_f2_sync_native_state(void) {}
void z8_ext_save_sq_cfg(void) {}
void sq_native_ui_notify_mode_changed(void) {}

static void reset_env(void) {
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    memset(&z8_sq_host_state, 0, sizeof(z8_sq_host_state));
    z8_sq_host_pb_play_codec = 0u;
    z8_sq_host_pb_mp4_codec = 0u;
    z8_sq_host_pb_mp4_w = 0u;
    z8_sq_host_pb_mp4_h = 0u;
    z8_sq_host_pb_mp4_ctts_state = 0u;
}

static void test_pb_group_matrix(void) {
    /* 1. 120p/100p N-RAW S&Q H.264 proxies (IPPP: 'stss' only -> ctts_state == 1):
     *    stock planner returns 3 (with upper byte 0x0403 from lsr 0x04030101 >> 16) -> must become 1. */
    assert(sq_pb_group_resolve(3u, 0u, 0u, 0u, 1920u, 1080u, 1u) == 1u);
    assert(sq_pb_group_resolve(0x0403u, 0u, 0u, 0u, 1920u, 1080u, 1u) == 1u);

    /* 2. All-I H.264 without 'ctts'/'stss' (ctts_state == 0) with valid dimensions -> 1. */
    assert(sq_pb_group_resolve(3u, 0u, 0u, 0u, 1920u, 1080u, 0u) == 1u);

    /* 3. B-frame H.264 clips ('ctts' + 'stss' present -> ctts_state == 2):
     *    N-RAW 60->30, H.264 60->30, ProRes RAW 60->30, and all stock 1080p <=60p AVC -> keep 3! */
    assert(sq_pb_group_resolve(3u, 0u, 0u, 0u, 1920u, 1080u, 2u) == 3u);
    assert(sq_pb_group_resolve(0x0403u, 0u, 0u, 0u, 1920u, 1080u, 2u) == 3u);

    /* 4. Unopened / closed MP4 info (width==0 or height==0 after 0x40CFB470 memset) -> fail-safe keep 3. */
    assert(sq_pb_group_resolve(3u, 0u, 0u, 0u, 0u, 0u, 0u) == 3u);
    assert(sq_pb_group_resolve(3u, 0u, 0u, 0u, 1920u, 0u, 1u) == 3u);
    assert(sq_pb_group_resolve(3u, 0u, 0u, 0u, 0u, 1080u, 1u) == 3u);

    /* 5. Non-AVC codecs (HEVC play_codec=1 or mp4_codec=1, ProRes=2/3, N-RAW=4) -> untouched. */
    assert(sq_pb_group_resolve(3u, 0u, 1u, 0u, 1920u, 1080u, 1u) == 3u);
    assert(sq_pb_group_resolve(3u, 0u, 0u, 1u, 1920u, 1080u, 1u) == 3u);
    assert(sq_pb_group_resolve(1u, 0u, 1u, 1u, 3840u, 2160u, 1u) == 1u);
    assert(sq_pb_group_resolve(0u, 0u, 2u, 2u, 3840u, 2160u, 0u) == 0u);

    /* 6. Non-3 stock groups (0, 1, 4) -> untouched even on non-ctts AVC. */
    assert(sq_pb_group_resolve(0u, 0u, 0u, 0u, 1920u, 1080u, 1u) == 0u);
    assert(sq_pb_group_resolve(1u, 0u, 0u, 0u, 1920u, 1080u, 1u) == 1u);
    assert(sq_pb_group_resolve(0x04030101u, 0u, 0u, 0u, 1920u, 1080u, 1u) == 1u);
    assert(sq_pb_group_resolve(4u, 0u, 0u, 0u, 1920u, 1080u, 1u) == 4u);

    /* 7. SAFE.FLAG bypass -> 100% stock passthrough (keep 3). */
    assert(sq_pb_group_resolve(3u, 1u, 0u, 0u, 1920u, 1080u, 1u) == 3u);
    assert(sq_pb_group_resolve(0x0403u, 1u, 0u, 0u, 1920u, 1080u, 1u) == 3u);
}

static void test_hook22_wrapper(void) {
    /* Works even when S&Q recording master switch is OFF (0), since already-recorded clips must play! */
    reset_env();
    z8_sq_host_pb_play_codec = 0u;
    z8_sq_host_pb_mp4_codec = 0u;
    z8_sq_host_pb_mp4_w = 1920u;
    z8_sq_host_pb_mp4_h = 1080u;
    z8_sq_host_pb_mp4_ctts_state = 1u;
    assert(sq_on_pb_group_fix(0x0403u) == 1u);

    /* B-frame clip keeps group 3 */
    z8_sq_host_pb_mp4_ctts_state = 2u;
    assert(sq_on_pb_group_fix(0x0403u) == 3u);

    /* SAFE.FLAG forces pure stock passthrough */
    z8_sq_host_pb_mp4_ctts_state = 1u;
    z8_nf_host_ctrl.safe_bypass = 1u;
    assert(sq_on_pb_group_fix(0x0403u) == 3u);
}

static void test_hook19_cfg_fix(void) {
    reset_env();
    uint8_t cfg[0x30];
    memset(cfg, 0, sizeof(cfg));
    /* Non-1080p-8b-H264 slow-mo fps_mode=7 -> normalized to 2, is_slow cleared */
    cfg[0x04] = 1u; /* HEVC */
    cfg[0x08] = 1u; /* 4K */
    cfg[0x0C] = 7u; /* Slow 30p */
    cfg[0x18] = 2u; /* 10-bit */
    cfg[0x28] = 1u; /* is_slow */
    sq_on_pb_cfg_fix(cfg);
    assert(cfg[0x0C] == 2u && cfg[0x28] == 0u);

    /* Stock 1080p 8-bit H.264 slow-mo untouched */
    memset(cfg, 0, sizeof(cfg));
    cfg[0x04] = 0u; cfg[0x08] = 2u; cfg[0x0C] = 7u; cfg[0x18] = 1u; cfg[0x28] = 1u;
    sq_on_pb_cfg_fix(cfg);
    assert(cfg[0x0C] == 7u && cfg[0x28] == 1u);
}

static void test_playback_ring(void) {
    reset_env();
    const uint32_t small = 10500096u;
    for (uint32_t codec = 0; codec < 3; ++codec)
    for (uint32_t depth = 0; depth < 2; ++depth)
    for (uint32_t size = 0; size < 4; ++size)
    for (uint32_t rate = 0; rate < 10; ++rate) {
        const uint32_t plan[4] = {codec, depth, size, rate};
        int match = !codec && !depth && size == 2 && rate >= 4 && rate <= 6;
        assert(sq_pb_ring_bytes(plan, small) == (match ? 21000192u : small));
        assert(sq_pb_ring_bytes(plan, 0u) == 0u);
        assert(sq_pb_ring_bytes(plan, 45000704u) == 45000704u);
    }
    const uint32_t avc24[4] = {0, 0, 2, 6};
    /* Two 60-frame GOPs from a 120 -> 24p proxy, plus initial headers. */
    const uint32_t needed = 5532535u + 5302853u + 24u + 4u + 12u;
    assert(needed > small && needed <= sq_pb_ring_bytes(avc24, small));
    z8_nf_host_ctrl.safe_bypass = 1u;
    assert(sq_pb_ring_bytes(avc24, small) == small);
}

int main(void) {
    test_playback_ring();
    test_pb_group_matrix();
    test_hook22_wrapper();
    test_hook19_cfg_fix();
    printf("PASS: test_sq_pb_group_host (Hook 24 ring + Hook 22 non-CTTS group 3->1 + Hook 19 + SAFE.FLAG)\n");
    return 0;
}
