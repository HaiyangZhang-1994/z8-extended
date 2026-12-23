/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan Verification for 04.71.k1 Native Page 0x5D5 Menu Integration:
 *   1. ExtAfOptCfg backward compatibility (legacy 64B zero-reserved), c2_hd_mode CRC32 and values of retired rows
 *   2. Z8NfControlState.reserved[Z8_NF_RES_C2_MENU_WORD] atomic bit-packing
 *   3. z8_m1_u384_arm64 menu-driven arming, video-mode lockout (pv!=0), and SAFE.FLAG suppression
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z8_nf_shared.h"
#include "z8_ai_ui_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_m1_u384_arm64.h"
#include "ext_menu.h"

/* Host test hook implemented in z8_m1_u384_arm64.c */
extern void     z8_m1_host_set_menu_c2_word(uint32_t w, int is_photo_mode);

/* Host-side state & minimal stubs required by ext_cfg.c / z8_ai_bluebox.c under -DV71R7_HOST_TEST=1 */
#include "z8_faceprio_abi.h"
Z8NfControlState             z8_nf_host_ctrl;
uint32_t                     z8_sq_host_movie_mode  = 0u;
uint32_t                     z8_sq_host_liveview_ok = 1u;
uint32_t                     z8_sq_host_imenu_open  = 0u;
uint64_t                     z8_ai_host_now_us      = UINT64_C(1000000);
z8_faceprio_state_t         *z8_ai_host_fp_state    = NULL;
static Z8AiResGuardState     g_host_rg_state;
Z8AiResGuardState           *z8_ai_rg_host_ptr = &g_host_rg_state;
static Z8AiHubState          g_host_hub;
static Z8M1U384ArmState      g_host_m1;
static Z8Core2LoaderExtTelem g_host_c2l3;
static uint32_t              g_host_safe_flag = 0u;
static uint32_t              g_host_subj_mode = Z8_C2_SUBJ_AUTO;

int live_ipc_service_call(uint32_t raw_op, const void *req, uint32_t req_bytes,
                          void *resp, uint32_t *resp_bytes) {
    (void)raw_op; (void)req; (void)req_bytes; (void)resp; (void)resp_bytes;
    return 0;
}
int filmsim_runtime_service_call(uint32_t op, const void *req, uint32_t req_bytes,
                                 void *resp, uint32_t *resp_bytes) {
    (void)op; (void)req; (void)req_bytes; (void)resp; (void)resp_bytes;
    return 0;
}
int v71r7_lut_ipc_service_call(uint32_t op, const void *req, uint32_t req_bytes,
                               void *resp, uint32_t *resp_bytes) {
    (void)op; (void)req; (void)req_bytes; (void)resp; (void)resp_bytes;
    return 0;
}
int z8_facenp_validate_container(const uint8_t *buf, uint32_t len, uint32_t *out_ver) {
    (void)buf; (void)len; if (out_ver) *out_ver = 0u; return 0;
}

static Z8M1Arm64HostOps g_m1_ops;
static uint32_t m1_mock_subj(void *u) { (void)u; return g_host_subj_mode; }
static int      m1_mock_safe(void *u) { (void)u; return g_host_safe_flag ? 1 : 0; }
static uint64_t m1_mock_now(void *u)  { (void)u; return 5000000ULL; }
static int32_t  m1_mock_open(void *u, const char *p) { (void)u; (void)p; return -1; } /* NO M1DIAG.REQ */

static void test_afopt_cfg_compat_and_crc(void) {
    ExtAfOptCfg cfg;
    ext_af_cfg_default(&cfg);
    assert(sizeof(cfg) == 64u);
    assert(offsetof(ExtAfOptCfg, c2_hd_mode) == 0x1Du);
    assert(offsetof(ExtAfOptCfg, bird_af) == 0x1Eu);
    assert(cfg.c2_hd_mode == Z8_AF_C2_AUTO);
    assert(cfg.bird_af == 0u);
    assert(ext_af_cfg_valid(&cfg) == 1);

    /* Legacy AFOPT0.CFG (all reserved bytes 0) must remain 100% valid */
    ExtAfOptCfg legacy = cfg;
    legacy.c2_hd_mode = Z8_AF_C2_OFF;
    legacy.master_on = 1u;
    legacy.follow_subject = 1u;
    ext_af_cfg_finalize(&legacy, 9u);
    assert(ext_af_cfg_valid(&legacy) == 1);
    assert(legacy.c2_hd_mode == Z8_AF_C2_OFF);
    assert(legacy.bird_af == 0u);

    /* Every c2_hd_mode is covered by the CRC32; legacy Z8_AF_C2_RETIRED (2) normalizes to Off on finalize */
    for (uint8_t cm = 0u; cm < Z8_AF_C2_COUNT; ++cm) {
        cfg.c2_hd_mode = cm;
        ext_af_cfg_finalize(&cfg, 10u + cm);
        assert(ext_af_cfg_valid(&cfg) == 1);
        assert(cfg.c2_hd_mode == (uint8_t)z8_af_c2_mode(cm));
        cfg.c2_hd_mode ^= 1u;
        assert(ext_af_cfg_valid(&cfg) == 0);
        cfg.c2_hd_mode ^= 1u;
        assert(ext_af_cfg_valid(&cfg) == 1);
    }

    /* A card written with a retired row still reads: Z8_AF_C2_RETIRED validates on read, runs as Off,
     * and normalizes cleanly to Z8_AF_C2_OFF on finalize; legacy bird_af==1 normalizes to 0 (On). */
    assert(z8_af_c2_mode(Z8_AF_C2_RETIRED) == Z8_AF_C2_OFF);
    assert(z8_af_c2_mode(Z8_AF_C2_AUTO) == Z8_AF_C2_AUTO);
    cfg.c2_hd_mode = Z8_AF_C2_RETIRED;
    cfg.crc32 = 0u;
    cfg.crc32 = ext_crc32_ieee((const uint8_t *)&cfg, (uint32_t)sizeof(cfg));
    assert(ext_af_cfg_valid(&cfg) == 1);
    ext_af_cfg_finalize(&cfg, 39u);
    assert(cfg.c2_hd_mode == Z8_AF_C2_OFF && ext_af_cfg_valid(&cfg) == 1);
    cfg.bird_af = 1u;
    cfg.crc32 = 0u;
    cfg.crc32 = ext_crc32_ieee((const uint8_t *)&cfg, (uint32_t)sizeof(cfg));
    assert(ext_af_cfg_valid(&cfg) == 1);
    ext_af_cfg_finalize(&cfg, 40u);
    assert(cfg.bird_af == 0u && ext_af_cfg_valid(&cfg) == 1);

    /* Bird AF switched off is kept; anything above fails */
    cfg.bird_af = EXT_AFOPT_BIRD_OFF;
    ext_af_cfg_finalize(&cfg, 41u);
    assert(cfg.bird_af == EXT_AFOPT_BIRD_OFF && ext_af_cfg_valid(&cfg) == 1);
    cfg.bird_af = EXT_AFOPT_BIRD_OFF + 1u;
    cfg.crc32 = 0u;
    cfg.crc32 = ext_crc32_ieee((const uint8_t *)&cfg, (uint32_t)sizeof(cfg));
    assert(ext_af_cfg_valid(&cfg) == 0);
    ext_af_cfg_finalize(&cfg, 42u);
    assert(cfg.bird_af == 0u && ext_af_cfg_valid(&cfg) == 1);

    /* Out-of-range values must fail validation and clamp on finalize */
    cfg.c2_hd_mode = Z8_AF_C2_COUNT;
    assert(ext_af_cfg_valid(&cfg) == 0);
    ext_af_cfg_finalize(&cfg, 50u);
    assert(cfg.c2_hd_mode == Z8_AF_C2_OFF && ext_af_cfg_valid(&cfg) == 1);
}

static void test_c2_menu_word_packing(void) {
    uint32_t w = (Z8_AF_C2_AUTO & Z8_NF_C2_MODE_MASK) |
                 ((0x5Au << Z8_NF_C2_EPOCH_SHIFT) & Z8_NF_C2_EPOCH_MASK);
    assert(z8_nf_c2_word_mode(w) == Z8_AF_C2_AUTO);
    assert(z8_nf_c2_word_epoch(w) == 0x5Au);
}

static void test_m1_menu_arming_and_video_lockout(void) {
    memset(&g_host_m1, 0, sizeof(g_host_m1));
    memset(&g_host_c2l3, 0, sizeof(g_host_c2l3));
    memset(&g_m1_ops, 0, sizeof(g_m1_ops));
    g_host_m1.magic = Z8_M1_ARM_MAGIC;
    g_host_m1.version = Z8_M1_ARM_VERSION;
    g_host_c2l3.magic = Z8_C2_EXT_MAGIC;
    g_host_c2l3.version = 3u;
    g_m1_ops.get_subj_mode  = m1_mock_subj;
    g_m1_ops.is_safe_bypass = m1_mock_safe;
    g_m1_ops.now_us         = m1_mock_now;
    g_m1_ops.card_open      = m1_mock_open;
    g_m1_ops.ext_telem      = &g_host_c2l3;

    pb_m1_set_host_env(&g_host_m1, &g_m1_ops);
    pb_m1_set_host_hub(&g_host_hub);
    pb_m1_set_host_ext(&g_host_c2l3);

    /* Off -> not armed */
    g_host_safe_flag = 0u;
    g_host_subj_mode = Z8_C2_SUBJ_AUTO;
    z8_m1_host_set_menu_c2_word(0u, 1);
    assert(z8_m1_u384_active_is_armed() == 0);

    /* Menu Auto (All) in Photo Auto mode -> ARMED without M1DIAG.REQ! */
    uint32_t w_auto = Z8_AF_C2_AUTO | (1u << Z8_NF_C2_EPOCH_SHIFT);
    z8_m1_host_set_menu_c2_word(w_auto, 1);
    assert(z8_m1_u384_active_is_armed() == 1);

    /* Menu Auto480 in Photo Auto mode -> ARMED without M1DIAG.REQ! */
    uint32_t w_480 = Z8_AF_C2_AUTO480 | (2u << Z8_NF_C2_EPOCH_SHIFT);
    z8_m1_host_set_menu_c2_word(w_480, 1);
    assert(z8_m1_u384_active_is_armed() == 1);

    /* Video mode (is_photo_mode == 0) -> STRICTLY LOCKED OUT (0 Slot 36 conflict with j10 Slot 35!) */
    z8_m1_host_set_menu_c2_word(w_auto, 0);
    assert(z8_m1_u384_active_is_armed() == 0);

    /* Photo Birds or People mode -> M1U480 yields the second accelerator */
    z8_m1_host_set_menu_c2_word(w_auto, 1);
    g_host_subj_mode = Z8_C2_SUBJ_BIRDS;
    assert(z8_m1_u384_active_is_armed() == 0);
    g_host_subj_mode = Z8_C2_SUBJ_PEOPLE;
    assert(z8_m1_u384_active_is_armed() == 0);

    /* SAFE.FLAG -> strictly disarmed */
    g_host_subj_mode = Z8_C2_SUBJ_AUTO;
    g_host_safe_flag = 1u;
    assert(z8_m1_u384_active_is_armed() == 0);
    g_host_safe_flag = 0u;
    z8_m1_host_set_menu_c2_word(0u, 1);
}

int main(void) {
    test_afopt_cfg_compat_and_crc();
    test_c2_menu_word_packing();
    test_m1_menu_arming_and_video_lockout();
    printf("PASS: test_k1_c2_radar_menu_host (AFOPT v1 compat, C2 word, Video/SAFE lockout)\n");
    return 0;
}
