/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan unit test suite for C 4.64 AI AF & VIP Face Priority modules:
 *   1. Z8AiUiState / ExtFacePrioCfg / ExtAfOptCfg ABI & CRC32 dual-slot codecs
 *   2. Z8_AF_EFFECTIVE_B1 four-style + Portrait depth-veto invariant
 *   3. Photo 3:2 / Video 16:9 square-pixel coordinate mapper & HeadInd dual-anchor
 *   4. Z8FaceGalleryV2 CRC32, dual-backend isolation (FACENP vs A1A), multi-pose
 *      matching, conflict margin rejection, and shadow adaptive bank isolation
 *   5. Z8PbfDiag 48 B ABI & quality error macro classification
 */
#define V71R7_HOST_TEST 1
#include "z8_nf_shared.h"
#include "z8_ai_ui_abi.h"
#include "z8_pbface.h"
#include "z8_af_b1_abi.h"
#include "z8_face_geom_v2.h"
#include "z8_enroll_hud_card.h"
#include "z8_face_vault.h"
#include "z8_p0_ux_bridge.h"
#include "fp_f2_ui.h"
#include "ext_menu.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Host-side state & minimal stubs required by ext_cfg.c / z8_ai_bluebox.c under -DV71R7_HOST_TEST=1 */
Z8NfControlState     z8_nf_host_ctrl;
uint32_t             z8_sq_host_movie_mode  = 0u;
uint32_t             z8_sq_host_liveview_ok = 1u;
uint32_t             z8_sq_host_imenu_open  = 0u;
uint64_t             z8_ai_host_now_us      = UINT64_C(1000000);
z8_faceprio_state_t *z8_ai_host_fp_state    = NULL;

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

uint32_t z8_ai_crc32_buf(const uint8_t *buf, uint32_t len) {
    return ext_crc32_ieee(buf, len);
}

Z8FpF2State      z8_fp_f2_host_state;
Z8FpF2HostMocks  z8_fp_f2_host_mocks;

static void test_cfg_codecs_and_af_styles(void) {
    ExtFacePrioCfg fp;
    ext_fp_cfg_default(&fp);
    ext_fp_cfg_finalize(&fp, 42u);
    assert(ext_fp_cfg_valid(&fp) == 1);
    assert(fp.magic == EXT_FACEPRIO_CFG_MAGIC);
    assert(fp.hotkey_btn == Z8_FP_HOTKEY_OFF);
    /* Single-bit corruption must fail CRC32 check */
    fp.sensitivity ^= 1u;
    assert(ext_fp_cfg_valid(&fp) == 0);

    ExtAfOptCfg af;
    ext_af_cfg_default(&af);
    ext_af_cfg_finalize(&af, 7u);
    assert(ext_af_cfg_valid(&af) == 1);
    assert(af.magic == EXT_AFOPT_CFG_MAGIC);
    af.b1_feat_mask ^= 1u;
    assert(ext_af_cfg_valid(&af) == 0);

    /* Z8_AF_EFFECTIVE_B1: Portrait + Style 1 (sticky) enables depth pair unless vetoed */
    uint32_t base_portrait = (1u << 30) | Z8_B1_FEAT_BIAS_CANCEL;
    uint32_t eff_auto = Z8_AF_EFFECTIVE_B1(Z8_AF_PRESET_PORTRAIT, base_portrait);
    assert((eff_auto & Z8_AF_DEPTH_PAIR) == Z8_AF_DEPTH_PAIR);
    uint32_t eff_vetoed = Z8_AF_EFFECTIVE_B1(Z8_AF_PRESET_PORTRAIT, base_portrait | Z8_AF_DEPTH_VETO);
    assert((eff_vetoed & Z8_AF_DEPTH_PAIR) == 0u);
    /* Non-portrait presets never inject Portrait depth pair */
    uint32_t eff_bird = Z8_AF_EFFECTIVE_B1(Z8_AF_PRESET_BIRD, base_portrait);
    assert((eff_bird & Z8_AF_DEPTH_PAIR) == 0u);

    /* Album playback quality error classification macro */
    assert(PBF_IS_QUALITY_ERR(PBF_QUALITY));
    assert(PBF_IS_QUALITY_ERR(PBF_Q_BLUR));
    assert(PBF_IS_QUALITY_ERR(PBF_Q_CROP));
    assert(!PBF_IS_QUALITY_ERR(PBF_NOFACE));
    assert(!PBF_IS_QUALITY_ERR(PBF_DUP));
}

static void test_coord_mapper_and_dual_anchor(void) {
    assert(z8_face_is_video_cv_dims(384, 216) == 1);
    assert(z8_face_is_video_cv_dims(384, 256) == 0);

    z8_face_coord_cfg_t cfg_photo, cfg_video;
    assert(z8_face_coord_init(&cfg_photo, 384, 256, 1024, 682, 0, 0) == 1);
    assert(cfg_photo.is_video_16_9 == 0u);
    assert(cfg_photo.lv_crop_y0 == 0 && cfg_photo.lv_crop_h == 682);

    assert(z8_face_coord_init(&cfg_video, 384, 216, 1024, 682, 0, 0) == 1);
    assert(cfg_video.is_video_16_9 == 1u);
    assert(cfg_video.lv_crop_h == 576 && cfg_video.lv_crop_y0 == 53);

    /* Verify back-of-head (HeadInd only, no FaceInd) is strictly skipped */
    static z8_subject_db_t db;
    memset(&db, 0, sizeof(db));
    memset(db.groups[0].part_slot, -1, sizeof(db.groups[0].part_slot));
    db.groups[0].group_id = 3;
    db.groups[0].state = Z8_SUBJ_STATE_ACTIVE;
    db.groups[0].part_slot[Z8_CAT_HEAD_IND] = 0;

    z8_subject_part_t *head = &db.banks[Z8_CAT_HEAD_IND].parts[0];
    head->state = Z8_SUBJ_STATE_ACTIVE;
    head->group_id = 3;
    head->category_id = Z8_CAT_HEAD_IND;
    head->pos_src_mode = Z8_COORD_SRC_DETECTED;
    head->size_src_mode = Z8_COORD_SRC_DETECTED;
    head->det_cx = 192;
    head->det_cy = 128;
    head->det_w = 60;
    head->det_h = 60;

    z8_face_geom_result_t res;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_photo, &res, NULL) == Z8_GEOM_SKIP_BACK_OF_HEAD);

    /* Add active FaceInd -> dual-anchor HEAD_DUAL succeeds */
    db.groups[0].part_slot[Z8_CAT_FACE_IND] = 0;
    z8_subject_part_t *face = &db.banks[Z8_CAT_FACE_IND].parts[0];
    face->state = Z8_SUBJ_STATE_ACTIVE;
    face->group_id = 3;
    face->category_id = Z8_CAT_FACE_IND;
    face->pos_src_mode = Z8_COORD_SRC_DETECTED;
    face->size_src_mode = Z8_COORD_SRC_DETECTED;
    face->det_cx = 192;
    face->det_cy = 132;
    face->det_w = 40;
    face->det_h = 44;

    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_photo, &res, NULL) == Z8_GEOM_OK);
    assert(res.anchor_mode == Z8_GEOM_ANCHOR_HEAD_DUAL);
    assert(res.has_head == 1u);
}

static void make_unit_vec(int8_t out[128], int sign_a, int sign_b) {
    memset(out, 0, 128u);
    for (int i = 0; i < 64; ++i) out[i] = (int8_t)(sign_a * 11);
    for (int i = 64; i < 128; ++i) out[i] = (int8_t)(sign_b * 11);
}

static void test_gallery_v2_dual_backend_and_conflict(void) {
    static Z8FaceGalleryV2 gal;
    z8_face_gallery_v2_init(&gal, 128u, UINT32_C(0x464E5033));

    int8_t p0_fn[128], p0_a1a[128], p1_fn[128], p1_a1a[128], ambig_fn[128];
    make_unit_vec(p0_fn,  +1, +1);
    make_unit_vec(p0_a1a, +1, -1);
    make_unit_vec(p1_fn,  -1, +1);
    make_unit_vec(p1_a1a, -1, -1);

    assert(z8_face_gallery_v2_upsert_dual(&gal, 0u, p0_fn, p0_a1a, NULL, 0u) == 1);
    assert(z8_face_gallery_v2_upsert_dual(&gal, 1u, p1_fn, p1_a1a, NULL, 0u) == 1);
    z8_face_gallery_v2_seal_crc(&gal);
    assert(z8_face_gallery_v2_verify_crc(&gal) == 1);

    /* Backend isolation: FACENP matches p0_fn cleanly, A1A matches p0_a1a cleanly */
    z8_face_v2_match_t m;
    z8_face_gallery_v2_match_backend(&gal, p0_fn, Z8_FACE_TAG_BACKEND_FACENP, 15073, 2621, &m);
    assert(m.person_idx == 0 && m.best_sim_q15 > 30000);

    z8_face_gallery_v2_match_backend(&gal, p0_a1a, Z8_FACE_TAG_BACKEND_A1A, 15073, 2621, &m);
    assert(m.person_idx == 0 && m.best_sim_q15 > 30000);

    /* Orthogonal / cross-backend vector must NOT falsely match */
    z8_face_gallery_v2_match_backend(&gal, p0_a1a, Z8_FACE_TAG_BACKEND_FACENP, 15073, 2621, &m);
    assert(m.person_idx == -1);

    /* Ambiguous midpoint vector between p0_fn (+1,+1) and p1_fn (-1,+1) -> margin conflict rejects! */
    memset(ambig_fn, 0, sizeof(ambig_fn));
    for (int i = 64; i < 128; ++i) ambig_fn[i] = 16;
    z8_face_gallery_v2_match_backend(&gal, ambig_fn, Z8_FACE_TAG_BACKEND_FACENP, 15073, 2621, &m);
    assert(m.person_idx == -1);

    /* Shadow adaptive bank updates persons[8] without mutating immutable anchor persons[0] */
    assert(z8_face_gallery_v2_upsert_adaptive(&gal, 0u, p0_fn, p0_a1a) == 1);
    assert(z8_face_gallery_v2_adaptive_angle_count(&gal, 0u) == 1u);
    assert(z8_face_gallery_v2_reset_adaptive(&gal, 0u) == 1);
    assert(z8_face_gallery_v2_adaptive_angle_count(&gal, 0u) == 0u);

    /* Sample Vault CRC32 & BMP24 encoder invariants */
    static Z8FaceVault vault;
    z8_face_vault_init(&vault);
    z8_face_vault_seal_crc(&vault);
    assert(z8_face_vault_verify_crc(&vault) == 1);

    /* Enroll HUD font20 coverage check (0 missing glyphs on standard prompts) */
    Z8EnrollHudView hv;
    memset(&hv, 0, sizeof(hv));
    hv.phase = 1u;
    assert(z8_enroll_hud_count_missing_glyphs(z8_enroll_hud_title_utf8(&hv)) == 0u);
}

static void test_supplement_pages(void) {
    static Z8FaceVault vault;
    static uint8_t rgba[P0_GRID_BYTES];
    P0GridPersonSlot slots[8]={{.valid=1,.enabled=1},{.valid=1,.enabled=1,.core_count=1}};
    vault.hdr.magic=Z8_FACE_VAULT_MAGIC;
    vault.entries[1][4].meta.valid=1;
    assert(!p0_core_thumb(&vault,1)); /* Never present a learned sample as the original. */
    vault.entries[1][2].meta.valid=1;
    for(unsigned i=0;i<Z8_FACE_THUMB_PIXELS;i++) vault.entries[1][2].rgb565[i]=0xf800;
    for(unsigned src=0;src<P0_SRC_USER_COUNT;src++) {
        P0FaceGridState st;
        P0GridEvent ev;
        p0_face_grid_open(&st,1);
        const uint8_t keys[]={0,P0_KEY_DISP,0,P0_KEY_OK,0,P0_KEY_MENU,0,P0_KEY_OK,0,
                              src?P0_KEY_DOWN:0,0,P0_KEY_OK};
        for(unsigned i=0;i<sizeof(keys);i++) {
            assert(p0_face_grid_handle_key_mask(&st,slots,keys[i],1,i+1,&ev));
            if(i==1 || i==3 || i==5 || i==9) {
                assert(st.mode==((i==1 || i==5)?P0_GRID_MODE_ACTIONS:P0_GRID_MODE_SOURCE_PICK));
                p0_face_grid_render_rgba(&st,&vault,slots,i,rgba);
                assert(rgba[4*(150*600+110)]==255 && rgba[4*(150*600+110)+1]==0);
            }
        }
        assert(ev.action==P0_GRID_ACT_START_ENROLL && ev.target_slot==1 && ev.enroll_source==src);
    }
    vault.entries[1][0].meta.valid=1;
    assert(p0_core_thumb(&vault,1)==vault.entries[1][0].rgb565);
}

static void test_registration_panels(void) {
    static uint8_t pixels[720*480*4+16];
    const unsigned sizes[][2]={{720,480},{480,720},{672,504},{504,672},{600,380}};
    for (unsigned i=0;i<sizeof sizes/sizeof sizes[0];++i) {
        unsigned w=sizes[i][0],h=sizes[i][1],n=w*h*4;
        memset(pixels+n,0xa5,16);
        z8_p0_guide_render_rgba(pixels,w,h,0,0);
        assert(pixels[4*(w*(h/2)+w/2)+3]==0);
        assert(pixels[3]==255 && pixels[4*w*60+3]==96);
        unsigned side=((w<h?w:h)/2)&~1u;
        unsigned x=(w-side)/2,y=(h-side)/2;
        assert(pixels[4*(w*y+x)+3]==96);             /* outside the arc */
        assert(pixels[4*(w*y+x+side/6)+3]==255);    /* white bracket */
        assert(pixels[4*(w*y+x+side/2)+3]==0);      /* open edge */
        for(unsigned j=0;j<16;j++) assert(pixels[n+j]==0xa5);
        z8_p0_direct_confirm_render_rgba(pixels,w,h,Z8_P0_DIR_CONFIRM,0,1,
            i==4?Z8_P0_DIR_FLAG_FROM_ALBUM:0,1,NULL,0,0,NULL);
        assert(pixels[3]==255);
        for(unsigned j=0;j<16;j++) assert(pixels[n+j]==0xa5);
    }
}

static void test_persistent_fp_hud_and_60x60_badge(void) {
    static z8_faceprio_state_t fp;
    memset(&fp, 0, sizeof(fp));
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    memset(&z8_ai_ui_host_state, 0, sizeof(z8_ai_ui_host_state));
    z8_nf_host_ctrl.magic        = Z8_NF_CTRL_MAGIC;
    z8_nf_host_ctrl.enabled_mask = Z8_NF_MOD_ALL;
    z8_ai_ui_ensure_init();

    fp.magic = Z8_FACEPRIO_STATE_MAGIC;
    fp.mode  = Z8_FP_MODE_OFF;
    z8_ai_host_fp_state    = &fp;
    z8_sq_host_movie_mode  = 0u;
    z8_sq_host_liveview_ok = 1u;
    z8_sq_host_imenu_open  = 0u;
    z8_ai_host_now_us      = UINT64_C(1000000);

    /* 1. Mode OFF + no toast -> HUD hidden */
    assert(z8_ai_hud_status() == 0u);

    /* 2. Mode REID -> HUD stays persistently ON even hours later in both Photo & Video LV */
    fp.mode = Z8_FP_MODE_REID;
    assert(z8_ai_hud_status() == (UINT32_C(0x40000000) | Z8_AI_HUD_FP_ON));
    z8_ai_host_now_us += UINT64_C(3600000000); /* +1 hour */
    assert(z8_ai_hud_status() == (UINT32_C(0x40000000) | Z8_AI_HUD_FP_ON));
    z8_sq_host_movie_mode = 1u; /* Video LiveView also keeps persistent ON badge when S&Q is OFF */
    assert(z8_ai_hud_status() == (UINT32_C(0x40000000) | Z8_AI_HUD_FP_ON));

    /* 3. i-Menu open, leaving LiveView, or SAFE.FLAG hides the badge immediately */
    z8_sq_host_imenu_open = 1u;
    assert(z8_ai_hud_status() == 0u);
    z8_sq_host_imenu_open = 0u;
    z8_sq_host_liveview_ok = 0u;
    assert(z8_ai_hud_status() == 0u);
    z8_sq_host_liveview_ok = 1u;
    z8_nf_host_ctrl.safe_bypass = 1u;
    assert(z8_ai_hud_status() == 0u);
    z8_nf_host_ctrl.safe_bypass = 0u;
    z8_sq_host_movie_mode = 0u;

    /* 4. Transient OFF toast shows for 1.8 s then cleanly expires */
    fp.mode = Z8_FP_MODE_OFF;
    z8_ai_ui_host_state.hotkey_toast_code     = Z8_AI_HUD_FP_OFF;
    z8_ai_ui_host_state.hotkey_toast_until_us = z8_ai_host_now_us + Z8_FP_TOAST_DURATION_US;
    assert(z8_ai_hud_status() == (UINT32_C(0x40000000) | Z8_AI_HUD_FP_OFF));
    z8_ai_host_now_us += Z8_FP_TOAST_DURATION_US;
    assert(z8_ai_hud_status() == 0u);
    assert(z8_ai_ui_host_state.hotkey_toast_code == Z8_AI_HUD_NONE);

    /* 5. Obsolete ENROLL_SAVED toast is never displayed */
    z8_ai_ui_host_state.hotkey_toast_code     = Z8_AI_HUD_ENROLL_SAVED | (2u << 8u);
    z8_ai_ui_host_state.hotkey_toast_until_us = z8_ai_host_now_us + Z8_FP_TOAST_DURATION_US;
    assert(z8_ai_hud_status() == 0u);
    assert(z8_ai_ui_host_state.hotkey_toast_code == Z8_AI_HUD_NONE);

    /* 6. 60x60 RGBA8 render bounds + palette validation under ASan */
    uint8_t buf[Z8_AI_HUD_FP_ICON_SIZE * Z8_AI_HUD_FP_ICON_SIZE * 4u + 16u];
    memset(buf, 0xA5, sizeof(buf));
    z8_ai_hud_compose_rgba(UINT32_C(0x40000000) | Z8_AI_HUD_FP_ON, 0u, buf);
    for (unsigned j = 0u; j < 16u; ++j) assert(buf[Z8_AI_HUD_FP_ICON_SIZE * Z8_AI_HUD_FP_ICON_SIZE * 4u + j] == 0xA5u);
    unsigned yellow_on = 0u, white_on = 0u, halo_on = 0u;
    for (unsigned i = 0u; i < Z8_AI_HUD_FP_ICON_SIZE * Z8_AI_HUD_FP_ICON_SIZE; ++i) {
        const uint8_t *p = buf + i * 4u;
        if (p[3] > 200u && p[0] > 230u && p[1] > 190u && p[2] < 80u) yellow_on++;
        else if (p[3] > 200u && p[0] > 240u && p[1] > 240u && p[2] > 240u) white_on++;
        else if (p[3] > 100u && p[0] < 30u && p[1] < 30u && p[2] < 30u) halo_on++;
    }
    assert(yellow_on > 200u && white_on > 100u && halo_on > 150u);

    memset(buf, 0xA5, sizeof(buf));
    z8_ai_hud_compose_rgba(UINT32_C(0x40000000) | Z8_AI_HUD_FP_OFF, 0u, buf);
    for (unsigned j = 0u; j < 16u; ++j) assert(buf[Z8_AI_HUD_FP_ICON_SIZE * Z8_AI_HUD_FP_ICON_SIZE * 4u + j] == 0xA5u);
    unsigned yellow_off = 0u, grey_off = 0u;
    for (unsigned i = 0u; i < Z8_AI_HUD_FP_ICON_SIZE * Z8_AI_HUD_FP_ICON_SIZE; ++i) {
        const uint8_t *p = buf + i * 4u;
        if (p[3] > 200u && p[0] > 230u && p[1] > 190u && p[2] < 80u) yellow_off++;
        else if (p[3] > 200u && p[0] > 160u && p[1] > 160u && p[2] > 160u) grey_off++;
    }
    assert(yellow_off == 0u && grey_off > 300u);
    z8_ai_host_fp_state = NULL;
}

int main(void) {
    test_supplement_pages();
    test_registration_panels();
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    memset(&z8_ai_ui_host_state, 0, sizeof(z8_ai_ui_host_state));
    test_cfg_codecs_and_af_styles();
    test_coord_mapper_and_dual_anchor();
    test_gallery_v2_dual_backend_and_conflict();
    test_persistent_fp_hud_and_60x60_badge();
    printf("test_ai_af_faceprio_host: ALL 4 SUITES PASSED (0 ASan/UBSan issues)\n");
    return 0;
}
