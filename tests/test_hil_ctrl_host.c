/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 YCX81 (z8-extended)
 *
 * Host C11 ASan + UBSan test suite for z8_hil_ctrl.{h,c}:
 *   - PING 96 B telemetry ABI
 *   - Virtual keys (KeyMgr pusher + 0x41020F80 key decode + MC-N10 S1/S2 shutter edges),
 *     <= 15 s hardware watchdog, and instant physical MENU/Play abort
 *   - High-speed 0x95E4 bulk SPSC card stager + CRC32 verification + atomic rename
 *   - Native FW update sequencer on BOTH stock C 3.11 44-row Setup Menu (row 42)
 *     AND extended 45-row Setup Menu (row 43) + OK-J confirm on page 0x2E1
 *   - Complete USB-connected unblock safety matrix across all 5 hook functions
 *     (FWUP 0x403AC448, Playback 0x403F8A64 + 5 sub-views, Video Rec 0x40D3181C & 0x40D42654)
 */
#ifndef V71R7_HOST_TEST
#define V71R7_HOST_TEST 1
#endif
#ifndef Z8_USB_DEBUG_HOST_TEST
#define Z8_USB_DEBUG_HOST_TEST 1
#endif
#include "z8_hil_ctrl.h"
#include "z8_nf_shared.h"
#include "z8_nf_ptp.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Z8NfControlState z8_nf_host_ctrl;

/* Simulated in-memory CFexpress/SD card filesystem */
typedef struct FakeFile {
    char     path[64];
    uint8_t *data;
    uint32_t len;
} FakeFile;

static FakeFile g_files[8];
static uint32_t g_clean_calls = 0u;

static void fs_reset(void) {
    for (uint32_t i = 0u; i < 8u; ++i) {
        free(g_files[i].data);
        memset(&g_files[i], 0, sizeof(g_files[i]));
    }
    g_clean_calls = 0u;
}

static FakeFile *fs_find(const char *path) {
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (g_files[i].path[0] && strcmp(g_files[i].path, path) == 0) return &g_files[i];
    }
    return NULL;
}

static int fake_card_write(const char *path, const uint8_t *data, uint32_t len) {
    FakeFile *f = fs_find(path);
    if (!f) {
        for (uint32_t i = 0u; i < 8u; ++i) {
            if (!g_files[i].path[0]) { f = &g_files[i]; break; }
        }
    }
    if (!f) return 0;
    free(f->data);
    f->data = (uint8_t *)malloc(len ? len : 1u);
    if (!f->data) return 0;
    if (len) memcpy(f->data, data, len);
    f->len = len;
    snprintf(f->path, sizeof(f->path), "%s", path);
    return 1;
}

static int fake_card_read(const char *path, uint8_t *dst, uint32_t cap, uint32_t *got) {
    FakeFile *f = fs_find(path);
    if (!f || f->len > cap) return 0;
    if (f->len) memcpy(dst, f->data, f->len);
    *got = f->len;
    return 1;
}

static int fake_card_rename(const char *from, const char *to) {
    FakeFile *src = fs_find(from);
    if (!src) return 0;
    FakeFile *old_dst = fs_find(to);
    if (old_dst && old_dst != src) {
        free(old_dst->data);
        memset(old_dst, 0, sizeof(*old_dst));
    }
    snprintf(src->path, sizeof(src->path), "%s", to);
    return 1;
}

static int fake_card_remove_glob_fw(char drv, const char *keep_name) {
    (void)drv;
    (void)keep_name;
    g_clean_calls += 1u;
    return 1;
}

static uint32_t host_crc32(const uint8_t *p, uint32_t n) {
    uint32_t c = UINT32_MAX;
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xedb88320));
        }
    }
    return ~c;
}

static void reset_env(Z8HilHostEnv *env) {
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    z8_nf_host_ctrl.magic = Z8_NF_CTRL_MAGIC;
    z8_nf_host_ctrl.boot_phase = Z8_NF_BOOT_ACTIVE;
    z8_nf_host_ctrl.safe_bypass = 0u;
    z8_nf_host_ctrl.active_drive = 1u;

    memset(env, 0, sizeof(*env));
    env->now_us = UINT64_C(10000000);
    env->build_id = UINT32_C(0x010471D4);
    env->in_liveview = 1u;
    env->battery_ok = 1u;
    env->fw_check_count = 1u;
    env->fw_check_type = Z8_HIL_FW_SLOT_MAIN_Z8;
    env->keymgr_words[0] = UINT32_C(0x00000200);
    env->card_write_file = fake_card_write;
    env->card_read_file = fake_card_read;
    env->card_rename = fake_card_rename;
    env->card_remove_glob_fw = fake_card_remove_glob_fw;

    z8_hil_host_set_env(env);
    z8_hil_host_set_ring_cap(65536u);
    z8_hil_reset_dormant();
    fs_reset();
}

static uint32_t hil_call(uint32_t subop, const uint8_t *pay, uint32_t plen,
                         uint8_t *out, uint32_t *out_len) {
    uint8_t req[1024];
    assert(8u + plen <= sizeof(req));
    memcpy(req, "HIL1", 4u);
    z8_nf_ptp_put32(req + 4u, subop);
    if (plen && pay) memcpy(req + 8u, pay, plen);
    uint32_t cap = out_len ? *out_len : 96u;
    uint32_t rc = z8_hil_ptp_handle(req, 8u + plen, out, &cap);
    if (out_len) *out_len = cap;
    return rc;
}

static void test_virtual_key_watchdog_shutter_and_physical_abort(void) {
    Z8HilHostEnv env;
    reset_env(&env);

    uint8_t pay[20];
    uint8_t out[128];
    uint32_t olen = sizeof(out);

    /* Request 60 s hold -> MUST clamp to Z8_HIL_MAX_HOLD_MS (15,000 ms) */
    memset(pay, 0, sizeof(pay));
    z8_nf_ptp_put32(pay + 0u, 0x00000004u); /* AF-ON */
    z8_nf_ptp_put32(pay + 16u, 60000u);
    assert(hil_call(Z8_HIL_SUB_VIRTUAL_KEY, pay, sizeof(pay), out, &olen) == NF_PTP_OK);
    assert(olen == 96u);
    assert(z8_nf_ptp_get32(out + 32u) == Z8_HIL_MAX_HOLD_MS);

    /* Worker pushes into KeyMgr; key-decode hook injects into decoded_words */
    z8_hil_worker_step('A');
    assert((env.keymgr_words[0] & 0x00000004u) != 0u);

    uint8_t raw[16] = {0};
    uint32_t dec[11] = {0};
    z8_hil_on_key_decode(raw, dec);
    assert((dec[0] & 0x00000004u) != 0u);

    /* Advance beyond 15 s -> hardware timer watchdog auto-releases */
    env.now_us += UINT64_C(15001000);
    z8_hil_worker_step('A');
    assert((env.keymgr_words[0] & 0x00000004u) == 0u);
    assert(z8_hil_state()->vkey_active == 0u);
    assert(z8_hil_state()->vkey_auto_releases >= 1u);

    /* MC-N10 hardware S1/S2 shutter edge driver: S1 (bit 31) + S2 (bit 30) asserted then released cleanly */
    memset(pay, 0, sizeof(pay));
    z8_nf_ptp_put32(pay + 0u, UINT32_C(0xC0000000)); /* S1 (0x80000000) + S2 (0x40000000) */
    z8_nf_ptp_put32(pay + 16u, 500u);
    olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_VIRTUAL_KEY, pay, sizeof(pay), out, &olen) == NF_PTP_OK);
    z8_hil_worker_step('A');
    assert(z8_hil_host_shutter_s1_state() == 1u);
    assert(z8_hil_host_shutter_s2_state() == 1u);
    assert(z8_hil_host_shutter_s1_edges() >= 1u);
    assert(z8_hil_host_shutter_s2_edges() >= 1u);
    env.now_us += UINT64_C(600000);
    z8_hil_worker_step('A');
    assert(z8_hil_host_shutter_s1_state() == 0u);
    assert(z8_hil_host_shutter_s2_state() == 0u);

    /* Re-arm and trigger physical MENU button -> instant manual abort */
    z8_nf_ptp_put32(pay + 0u, 0x00000001u); /* S1 */
    z8_nf_ptp_put32(pay + 16u, 5000u);
    olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_VIRTUAL_KEY, pay, sizeof(pay), out, &olen) == NF_PTP_OK);
    assert(z8_hil_state()->vkey_active == 1u);

    memset(dec, 0, sizeof(dec));
    dec[1] = 0x00008000u; /* physical MENU (w1 bit 15) */
    z8_hil_on_key_decode(raw, dec);
    assert(z8_hil_state()->vkey_active == 0u);
    assert(z8_hil_state()->vkey_manual_aborts >= 1u);
}

static void test_bulk_stager_and_crc_commit(void) {
    Z8HilHostEnv env;
    reset_env(&env);

    const uint32_t total = 20000u;
    uint8_t *blob = (uint8_t *)malloc(total);
    assert(blob != NULL);
    for (uint32_t i = 0u; i < total; ++i) blob[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    uint32_t crc = host_crc32(blob, total);

    /* FILE_BEGIN: Z_8_0471.BIN at card root (flags = bit0 root | bit1 is_fw) */
    uint8_t pay[56];
    memset(pay, 0, sizeof(pay));
    z8_nf_ptp_put32(pay + 0u, total);
    z8_nf_ptp_put32(pay + 4u, crc);
    z8_nf_ptp_put32(pay + 8u, 3u);
    pay[12] = (uint8_t)'A';
    memcpy(pay + 16u, "Z_8_0471.BIN", 12u);

    uint8_t out[128];
    uint32_t olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_FILE_BEGIN, pay, sizeof(pay), out, &olen) == NF_PTP_OK);
    z8_hil_worker_step('A');
    assert(z8_hil_state()->file_state == Z8_HIL_FILE_STREAMING);

    /* Bad CRC chunk rejected with INTEGRITY */
    assert(z8_hil_bulk_append(0u, 4096u, blob, crc ^ 1u) == NF_PTP_INTEGRITY);

    /* Stream via 0x95E4 bulk append in 4 KiB chunks interleaved with CPU2 drain */
    uint32_t off = 0u;
    while (off < total) {
        uint32_t chunk = (total - off > 4096u) ? 4096u : (total - off);
        uint32_t ccrc = host_crc32(blob + off, chunk);
        assert(z8_hil_bulk_append(off, chunk, blob + off, ccrc) == NF_PTP_OK);
        z8_hil_worker_step('A');
        off += chunk;
    }

    /* FILE_COMMIT: worker flushes, verifies readback CRC32, and renames to A:\Z_8_0471.BIN */
    olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_FILE_COMMIT, NULL, 0u, out, &olen) == NF_PTP_OK);
    for (int i = 0; i < 8 && z8_hil_state()->file_state != Z8_HIL_FILE_DONE; ++i) {
        z8_hil_worker_step('A');
    }
    assert(z8_hil_state()->file_state == Z8_HIL_FILE_DONE);
    assert(z8_hil_state()->file_err == Z8_HIL_ERR_NONE);
    assert(z8_hil_state()->file_actual_crc32 == crc);
    FakeFile *staged = fs_find("A:\\Z_8_0471.BIN");
    assert(staged != NULL && staged->len == total);
    assert(memcmp(staged->data, blob, total) == 0);

    /* Non-root file lands under FWEXT\ by default */
    memset(pay, 0, sizeof(pay));
    z8_nf_ptp_put32(pay + 0u, 1024u);
    uint32_t crc2 = host_crc32(blob, 1024u);
    z8_nf_ptp_put32(pay + 4u, crc2);
    z8_nf_ptp_put32(pay + 8u, 0u);
    pay[12] = (uint8_t)'A';
    memcpy(pay + 16u, "TEST.BIN", 8u);
    olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_FILE_BEGIN, pay, sizeof(pay), out, &olen) == NF_PTP_OK);
    z8_hil_worker_step('A');
    assert(z8_hil_bulk_append(0u, 1024u, blob, crc2) == NF_PTP_OK);
    z8_hil_worker_step('A');
    olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_FILE_COMMIT, NULL, 0u, out, &olen) == NF_PTP_OK);
    for (int i = 0; i < 8 && z8_hil_state()->file_state != Z8_HIL_FILE_DONE; ++i) {
        z8_hil_worker_step('A');
    }
    assert(fs_find("A:\\FWEXT\\TEST.BIN") != NULL);

    /* CLEAN_FW triggers stale firmware cleanup across card slots */
    uint32_t before_clean = g_clean_calls;
    olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_CLEAN_FW, NULL, 0u, out, &olen) == NF_PTP_OK);
    z8_hil_worker_step('A');
    assert(g_clean_calls > before_clean);

    free(blob);
    fs_reset();
}

static void run_fw_sequencer_case(uint16_t setup_rows, uint16_t expected_ver_row) {
    Z8HilHostEnv env;
    reset_env(&env);
    env.in_liveview = 0u;
    env.menu_page_id = 0x297u; /* Setup Menu */
    env.menu_raw_sel = 40u;
    env.menu_row_cnt = setup_rows;

    uint8_t pay[4];
    z8_nf_ptp_put32(pay, Z8_HIL_SEQ_FW_UPDATE);
    uint8_t out[128];
    uint32_t olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_SEQ_START, pay, sizeof(pay), out, &olen) == NF_PTP_OK);

    int reached_confirm = 0;
    for (int step = 0; step < 40; ++step) {
        env.now_us += UINT64_C(1000000);
        z8_hil_worker_step('A');
        uint32_t w0 = z8_hil_state()->vkey_w0;
        uint32_t w1 = z8_hil_state()->vkey_w1;

        if (env.menu_page_id == 0x297u) {
            if (w0 & 0x00000010u) env.menu_raw_sel = (uint16_t)((env.menu_raw_sel + 1u) % setup_rows);
            else if (w0 & 0x00000020u) env.menu_raw_sel = (uint16_t)((env.menu_raw_sel + setup_rows - 1u) % setup_rows);
            else if (w0 & 0x00008000u) {
                assert(env.menu_raw_sel == expected_ver_row);
                env.menu_page_id = 0x2E0u;
                env.menu_raw_sel = 0u;
                env.menu_row_cnt = 4u;
            }
        } else if (env.menu_page_id == 0x2E0u) {
            if (w0 & 0x00000010u) env.menu_raw_sel = 1u;
            else if (w0 & 0x00008000u) {
                assert(env.menu_raw_sel == 1u);
                env.menu_page_id = 0x2E1u;
                env.menu_raw_sel = 1u;
                env.menu_row_cnt = 2u;
            }
        } else if (env.menu_page_id == 0x2E1u) {
            if (w0 & 0x00000020u) env.menu_raw_sel = 0u;
            else if (w1 & 0x00000001u) {
                assert(env.menu_raw_sel == 0u);
                reached_confirm = 1;
                env.menu_page_id = 0x2E6u;
            }
        }
        if (z8_hil_state()->seq_state == Z8_HIL_SEQ_ST_DONE) break;
    }

    assert(reached_confirm == 1);
    assert(z8_hil_state()->seq_state == Z8_HIL_SEQ_ST_DONE);
    assert(z8_hil_state()->seq_err == Z8_HIL_ERR_NONE);
}

static void test_fw_sequencer_stock_and_extended_menus(void) {
    /* Stock Nikon Z8 C 3.11 Setup Menu: 44 rows -> Firmware Version is row 42 */
    run_fw_sequencer_case(44u, 42u);
    /* z8-extended Setup Menu: 45 rows -> Firmware Version is row 43 */
    run_fw_sequencer_case(45u, 43u);

    /* Low battery MUST abort before entering GUI navigation */
    Z8HilHostEnv env;
    reset_env(&env);
    env.battery_ok = 0u;
    uint8_t pay[4];
    z8_nf_ptp_put32(pay, Z8_HIL_SEQ_FW_UPDATE);
    uint8_t out[128];
    uint32_t olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_SEQ_START, pay, sizeof(pay), out, &olen) == NF_PTP_OK);
    z8_hil_worker_step('A');
    assert(z8_hil_state()->seq_state == Z8_HIL_SEQ_ST_ERROR);
    assert(z8_hil_state()->seq_err == Z8_HIL_ERR_LOW_BATTERY);
}

static void test_usb_unblock_full_safety_matrix(void) {
    Z8HilHostEnv env;
    reset_env(&env);

    /* 1. Disconnected (usb=0, mode=0): stock behavior preserved */
    env.usb_connected = 0u;
    env.usb_mode = 0u;
    assert(z8_usb_unblock_fwup_usb_check() == 0u);
    assert(z8_usb_unblock_pb_ok() == 0u);
    assert(z8_usb_unblock_pb_subview_usb() == 0u);
    assert(z8_usb_unblock_movie_rec_ok() == 0u);
    assert(z8_usb_unblock_movie_rec_usb_mode() == 0u);

    /* 2. Normal USB MTP/PTP connected & idle (mode=1, safe=0, busy=0): ALL 3 UNBLOCKED */
    env.usb_connected = 1u;
    env.usb_mode = 1u;
    assert(z8_usb_unblock_fwup_usb_check() == 0u);
    assert(z8_usb_unblock_pb_ok() == 1u);
    assert(z8_usb_unblock_pb_subview_usb() == 0u);
    assert(z8_usb_unblock_movie_rec_ok() == 1u);
    assert(z8_usb_unblock_movie_rec_usb_mode() == 0u);

    /* 3. UVC / Webcam mode (mode=2): video recording MUST stay blocked */
    env.usb_mode = 2u;
    assert(z8_usb_unblock_movie_rec_ok() == 0u);
    assert(z8_usb_unblock_movie_rec_usb_mode() == 2u);
    env.usb_mode = 1u;

    /* 4. MC-N10 / USB Accessory mode (prop_3201 == 1): FW update MUST stay blocked */
    env.usb_accessory_mode = 1u;
    assert(z8_usb_unblock_fwup_usb_check() == 1u);
    env.usb_accessory_mode = 0u;

    /* 5. Active PTP Host Mode (is_ptp_host_mode == 1): pb_ok & movie_rec_ok preserve 1 */
    env.usb_ptp_host_mode = 1u;
    assert(z8_usb_unblock_pb_ok() == 1u);
    assert(z8_usb_unblock_movie_rec_ok() == 1u);
    env.usb_ptp_host_mode = 0u;

    /* 6. Active HIL card staging (file_state == STREAMING): ALL 3 revert to blocked */
    volatile Z8HilCtrlState *st = z8_hil_state();
    st->magic = Z8_HIL_CTRL_MAGIC;
    st->file_state = Z8_HIL_FILE_STREAMING;
    assert(z8_usb_unblock_fwup_usb_check() == 1u);
    assert(z8_usb_unblock_pb_ok() == 0u);
    assert(z8_usb_unblock_pb_subview_usb() == 1u);
    assert(z8_usb_unblock_movie_rec_ok() == 0u);
    assert(z8_usb_unblock_movie_rec_usb_mode() == 1u);
    st->file_state = Z8_HIL_FILE_IDLE;

    /* 7. SAFE.FLAG bypass (safe_bypass == 1): ALL 3 revert to stock blocked behavior */
    z8_nf_host_ctrl.safe_bypass = 1u;
    assert(z8_usb_unblock_fwup_usb_check() == 1u);
    assert(z8_usb_unblock_pb_ok() == 0u);
    assert(z8_usb_unblock_pb_subview_usb() == 1u);
    assert(z8_usb_unblock_movie_rec_ok() == 0u);
    assert(z8_usb_unblock_movie_rec_usb_mode() == 1u);

    /* SAFE.FLAG also blocks HIL RPCs with NF_PTP_CLOSED */
    uint8_t out[128];
    uint32_t olen = sizeof(out);
    assert(hil_call(Z8_HIL_SUB_PING, NULL, 0u, out, &olen) == NF_PTP_CLOSED);
    z8_nf_host_ctrl.safe_bypass = 0u;

    /* 8. Standby quiesce (usb_quiesced == 1): ALL 3 revert to stock blocked behavior */
    env.usb_quiesced = 1u;
    assert(z8_usb_unblock_fwup_usb_check() == 1u);
    assert(z8_usb_unblock_pb_ok() == 0u);
    assert(z8_usb_unblock_pb_subview_usb() == 1u);
    assert(z8_usb_unblock_movie_rec_ok() == 0u);
    assert(z8_usb_unblock_movie_rec_usb_mode() == 1u);
}

int main(void) {
    test_virtual_key_watchdog_shutter_and_physical_abort();
    test_bulk_stager_and_crc_commit();
    test_fw_sequencer_stock_and_extended_menus();
    test_usb_unblock_full_safety_matrix();
    printf("test_hil_ctrl_host: ALL PASSED\n");
    return 0;
}
