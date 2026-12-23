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
#include "z8_p0_dcf_cap.h"
#include "z8_p0_ux_bridge.h"
#include "p0_ui_labels.h"
#include "fp_f2_ui.h"
#include "ext_menu.h"
#include "af_follow.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#define PB700_HOST
#include "../core/runtime/pb-fix37/album700.h"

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
    assert(!af.follow_subject && sizeof(af) == 64 && offsetof(ExtAfOptCfg, follow_subject) == 28);
    assert(ext_af_cfg_valid(&af));
    af.follow_subject = 1;
    assert(!ext_af_cfg_valid(&af));
    ext_af_cfg_finalize(&af, 7u);
    assert(af.follow_subject == 1);
    const uint8_t expected[] = {4,4,1,0,3,4,3,4};
    for (uint32_t style = 0; style < 4; ++style) {
        uint32_t mask = (style << Z8_AF_STRATEGY_SHIFT) | Z8_AF_DEPTH_VETO | 7u;
        uint32_t manual = af_pack(1, Z8_AF_PRESET_CUSTOM, 0x95, mask, 0);
        assert(af_pol(manual) == 0x95 && af_b1(manual) == mask && !af_wave(manual));
        for (uint32_t mode = 0; mode < sizeof(expected); ++mode) {
            assert(af_resolve(manual, mode) == manual);
            uint32_t active = af_resolve(manual | AF_LINK, mode);
            assert(af_scene(active) == expected[mode] && (active & 1));
            assert((af_b1(active) >> Z8_AF_STRATEGY_SHIFT) == style);
            if (expected[mode] == 4) assert(active == (manual | AF_LINK));
            else {
                uint32_t pol, b1;
                uint8_t wave;
                z8_af_preset_params(expected[mode], NULL, &pol, &b1, &wave);
                assert(pol == af_pol(active) && wave == af_wave(active));
                assert((af_b1(active) & ~Z8_AF_STRATEGY_MASK) == b1);
            }
            uint64_t edit = af_edit(manual | AF_LINK, mode, active ^ (1u << 5));
            assert(af_resolve(edit, mode) == (active ^ (1u << 5)));
            assert(af_resolve(edit, mode ^ 1) == af_resolve(manual | AF_LINK, mode ^ 1));
            assert(((uint32_t)edit & ~AF_LINK) == manual);
            edit = af_edit(edit, mode, active ^ (1u << 30));
            assert(((uint32_t)edit & ~AF_LINK) == (manual ^ (1u << 30)));
        }
    }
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
    assert(res.rot_mode == 0u);

    /* Small faces can use the full head context. Through the sampling
     * transition the core grows monotonically and converges to 120%. */
    head->det_w = head->det_h = 100;
    int32_t prev = 0;
    for (int size = 16; size <= 62; ++size) {
        face->det_w = face->det_h = size;
        assert(z8_face_geom_resolve_group(&db, 0u, &cfg_photo, &res, NULL) == Z8_GEOM_OK);
        int32_t side = res.face_lv.x1 - res.face_lv.x0;
        if (res.face_lv.y1 - res.face_lv.y0 > side) side = res.face_lv.y1 - res.face_lv.y0;
        int32_t core = res.crop_req.x1 - res.crop_req.x0;
        assert(res.has_head && core >= prev);
        if (side <= 100) assert(core == (side * 165 + 50) / 100);
        if (side >= 104 && side <= 140) assert(core == 168);
        if (side >= 140) assert(core == (side * 120 + 50) / 100);
        prev = core;
    }

    /* A neighbouring head barely overlaps. It must not pull the crop
     * away from this face, even when both occupy the same group. */
    face->det_cx = 237; face->det_cy = 126; face->det_w = 50; face->det_h = 45;
    head->det_cx = 175; head->det_cy = 73; head->det_w = 76; head->det_h = 91;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_photo, &res, NULL) == Z8_GEOM_OK);
    assert(!res.has_head && res.anchor_mode == Z8_GEOM_ANCHOR_FACE_FALLBACK);
    assert(res.crop_req.x0 == res.face_lv.x0 && res.crop_req.x1 == res.face_lv.x1);

    /* Giant beret/wig HeadInd (2.2x FaceInd) must clamp to 1.20x FaceInd while keeping HeadInd center */
    face->det_cx = 131; face->det_cy = 104; face->det_w = 58; face->det_h = 54;
    head->det_cx = 121; head->det_cy = 83;  head->det_w = 82; head->det_h = 112;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_photo, &res, NULL) == Z8_GEOM_OK);
    assert(res.anchor_mode == Z8_GEOM_ANCHOR_HEAD_DUAL);
    int32_t fw_lv = res.face_lv.x1 - res.face_lv.x0;
    int32_t fh_lv = res.face_lv.y1 - res.face_lv.y0;
    int32_t fside = (fw_lv > fh_lv) ? fw_lv : fh_lv;
    int32_t cw_lv = res.crop_req.x1 - res.crop_req.x0;
    assert(cw_lv == (fside * 120 + 50) / 100);
    assert((res.crop_req.y0 + res.crop_req.y1) / 2 < (res.face_lv.y0 + res.face_lv.y1) / 2);

    /* Portrait rot_mode=2 (EXIF 8 / Rotate 270 CW: UP=+X): HEAD_DUAL and FACE_FALLBACK shift along +X
     * and small portrait faces share the 165% (cap 168 px) context expansion with upright faces. */
    z8_face_coord_cfg_t cfg_rot2 = cfg_photo;
    cfg_rot2.rot_mode = 2u;
    face->det_cx = 267; face->det_cy = 123; face->det_w = 31; face->det_h = 29;
    head->det_cx = 280; head->det_cy = 123; head->det_w = 60; head->det_h = 43;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_rot2, &res, NULL) == Z8_GEOM_OK);
    assert(res.rot_mode == 2u);
    assert((res.crop_req.x0 + res.crop_req.x1) / 2 > (res.face_lv.x0 + res.face_lv.x1) / 2);
    {
        int32_t fside2 = res.face_lv.x1 - res.face_lv.x0;
        int32_t wide2  = (fside2 * 165 + 50) / 100;
        if (wide2 > 168) wide2 = 168;
        assert((res.crop_req.x1 - res.crop_req.x0) == wide2);
    }

    /* Portrait rot_mode=1/2 small-face monotonic sweep (165% -> 168 px cap -> 120%) */
    for (uint8_t rm = 1u; rm <= 2u; ++rm) {
        z8_face_coord_cfg_t cfg_pr = cfg_photo;
        cfg_pr.rot_mode = rm;
        face->det_cx = 192; face->det_cy = 128;
        head->det_cx = (rm == 2u) ? 200 : 184; head->det_cy = 128;
        head->det_w = head->det_h = 100;
        int32_t pprev = 0;
        for (int size = 16; size <= 62; ++size) {
            face->det_w = face->det_h = size;
            assert(z8_face_geom_resolve_group(&db, 0u, &cfg_pr, &res, NULL) == Z8_GEOM_OK);
            int32_t side = res.face_lv.x1 - res.face_lv.x0;
            if (res.face_lv.y1 - res.face_lv.y0 > side) side = res.face_lv.y1 - res.face_lv.y0;
            int32_t core = res.crop_req.x1 - res.crop_req.x0;
            assert(res.has_head && res.rot_mode == rm && core >= pprev);
            if (side <= 100) assert(core == (side * 165 + 50) / 100);
            if (side >= 104 && side <= 140) assert(core == 168);
            if (side >= 140) assert(core == (side * 120 + 50) / 100);
            pprev = core;
        }
    }
    face->det_cx = 267; face->det_cy = 123; face->det_w = 31; face->det_h = 29;
    head->det_cx = 280; head->det_cy = 123; head->det_w = 60; head->det_h = 43;

    db.groups[0].part_slot[Z8_CAT_HEAD_IND] = -1;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_rot2, &res, NULL) == Z8_GEOM_OK);
    assert(res.anchor_mode == Z8_GEOM_ANCHOR_FACE_FALLBACK);
    assert(res.crop_req.x0 > res.face_lv.x0 && res.crop_req.y0 == res.face_lv.y0);

    /* Portrait rot_mode=1 (EXIF 6 / Rotate 90 CW: UP=-X): FACE_FALLBACK shifts along -X */
    z8_face_coord_cfg_t cfg_rot1 = cfg_photo;
    cfg_rot1.rot_mode = 1u;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_rot1, &res, NULL) == Z8_GEOM_OK);
    assert(res.rot_mode == 1u);
    assert(res.crop_req.x0 < res.face_lv.x0 && res.crop_req.y0 == res.face_lv.y0);

    /* Landscape camera + strongly vertical eye pair auto-detects rot_mode=2 / 1; tilted horizontal stays 0 */
    db.groups[0].part_slot[Z8_CAT_LEYE_IND] = 0;
    db.groups[0].part_slot[Z8_CAT_REYE_IND] = 0;
    z8_subject_part_t *le = &db.banks[Z8_CAT_LEYE_IND].parts[0];
    z8_subject_part_t *re = &db.banks[Z8_CAT_REYE_IND].parts[0];
    le->state = re->state = Z8_SUBJ_STATE_ACTIVE;
    le->group_id = re->group_id = 3;
    le->pos_src_mode = re->pos_src_mode = Z8_COORD_SRC_DETECTED;
    le->size_src_mode = re->size_src_mode = Z8_COORD_SRC_DETECTED;
    le->det_w = le->det_h = re->det_w = re->det_h = 6;
    /* Vertical eyes on +X side of face -> rot_mode=2 */
    le->det_cx = 272; le->det_cy = 117;
    re->det_cx = 272; re->det_cy = 129;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_photo, &res, NULL) == Z8_GEOM_OK);
    assert(res.rot_mode == 2u);
    /* Vertical eyes on -X side of face -> rot_mode=1 */
    le->det_cx = 262; le->det_cy = 117;
    re->det_cx = 262; re->det_cy = 129;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_photo, &res, NULL) == Z8_GEOM_OK);
    assert(res.rot_mode == 1u);
    /* Normal tilted landscape eyes -> rot_mode=0 */
    le->det_cx = 261; le->det_cy = 119;
    re->det_cx = 273; re->det_cy = 122;
    assert(z8_face_geom_resolve_group(&db, 0u, &cfg_photo, &res, NULL) == Z8_GEOM_OK);
    assert(res.rot_mode == 0u);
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
        const uint16_t keys[]={0,P0_KEY_OK,0,P0_KEY_OK,0,P0_KEY_MENU,0,P0_KEY_OK,0,
                               src?P0_KEY_DOWN:0,0,P0_KEY_OK};
        for(unsigned i=0;i<sizeof(keys)/sizeof(keys[0]);i++) {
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

static void test_face_reg_bugfixes_and_batch(void) {
    /* 1. Verify all newly added UI strings have 0 missing glyphs in z8_enroll_font20.h */
    const char *new_labels[] = {
        P0_F20_ACT_REPLACE_SAMPLE,
        P0_F20_ACT_TOGGLE_OFF,
        P0_F20_ACT_TOGGLE_ON,
        P0_F20_DIR_BTN_FINISH,
        P0_F20_DIR_BTN_NEXT_SHOT,
        P0_F20_DIR_BTN_NEXT_ALBUM,
        P0_F20_DIR_FOOTER_BATCH,
        P0_F20_DIR_FOOTER_ALB_NEXT
    };
    for (unsigned i = 0u; i < sizeof(new_labels) / sizeof(new_labels[0]); ++i) {
        assert(z8_enroll_hud_count_missing_glyphs(new_labels[i]) == 0u);
    }

    /* 2. Bug #1: 4/4 full replacement via Inspector succeeds in-place; auto-add without slot rejects */
    Z8P0WorkerPlanIn pin;
    P0EnrollPlan plan;
    memset(&pin, 0, sizeof(pin));
    pin.target_1based    = 1u;
    pin.person_count     = 1u;
    pin.pend_mask        = P0_PEND_MASK_BOTH;
    pin.facenp_fp        = 0x12345678u;
    pin.dim_ok           = 1u;
    pin.vault_ok         = 1u;
    pin.target_enabled   = 1u;
    pin.target_trusted   = 1u;
    pin.template_count   = 8u; /* 4/4 full (4 poses x 2 backends) */
    pin.used_pose_mask   = 0x0Fu;
    pin.existing_core_cnt = 4u;
    pin.dup_slot         = 0;
    pin.dup_sim_q15      = 24000;
    assert(z8_p0_worker_eval_plan(&pin, &plan) == PBF_NO_SLOT);
    for (uint8_t rp = 1u; rp <= 4u; ++rp) {
        pin.replace_pose_1based = rp;
        pin.replace_need_slots  = 0u;
        assert(z8_p0_worker_eval_plan(&pin, &plan) == PBF_OK);
        assert(plan.decision == (uint32_t)P0_PLAN_CONFIRM_EXPLICIT_SUPP);
        assert(plan.assigned_vip == 0);
        assert(plan.pose_slot == (uint8_t)(rp - 1u));
    }
    /* Wrong person must STILL fail closed on explicit replacement */
    pin.dup_slot = -1;
    assert(z8_p0_worker_eval_plan(&pin, &plan) == PBF_WRONG_VIP);

    /* 4/4 full VIP clicking Add Sample in Actions jumps to Sample Inspector to pick replacement slot */
    {
        P0FaceGridState st;
        P0GridEvent ev;
        P0GridPersonSlot slots[8];
        memset(slots, 0, sizeof(slots));
        slots[0].valid = 1u; slots[0].enabled = 1u; slots[0].core_count = 4u;
        p0_face_grid_open(&st, 0u);
        assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 10u, &ev));
        assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_OK, 1, 20u, &ev));
        assert(st.mode == P0_GRID_MODE_ACTIONS && st.action_cursor == P0_QACT_ADD_SAMPLE);
        assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 30u, &ev));
        assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_OK, 1, 40u, &ev));
        assert(ev.action == P0_GRID_ACT_OPEN_INSPECTOR && ev.target_slot == 0);
    }

    /* Inspector -> Source Picker preserves replace_pose_1based into Z8P0GridDispatch */
    {
        memset(&z8_ai_ui_host_state, 0, sizeof(z8_ai_ui_host_state));
        z8_ai_ui_host_state.magic = Z8_AI_UI_STATE_MAGIC;
        z8_ai_ui_host_state.person_count = 1u;
        z8_ai_ui_host_state.persons[0].valid = 1u;
        z8_ai_ui_host_state.persons[0].enabled = 1u;
        z8_ai_ui_host_state.persons[0].angle_count = 4u;
        z8_p0_grid_open_source_pick_slot(0u, 3u); /* replace core slot 2 */
        uint8_t raw[0x60];
        uint32_t dec[8];
        Z8P0GridDispatch disp;
        memset(raw, 0, sizeof(raw));
        memset(dec, 0, sizeof(dec));
        assert(z8_p0_grid_handle_keys(1, raw, dec, 100u, &disp));
        raw[0x2Au] = 1u; /* OK */
        assert(z8_p0_grid_handle_keys(1, raw, dec, 200u, &disp));
        assert(disp.start_enroll == 1u);
        assert(disp.ev.target_slot == 0);
        assert(disp.replace_pose_1based == 3u);
    }

    /* 3. Bug #2: Selecting disabled VIP #1 avatar opens Actions menu instead of re-enabling it */
    {
        P0FaceGridState st;
        P0GridEvent ev;
        P0GridPersonSlot slots[8];
        memset(slots, 0, sizeof(slots));
        slots[0].valid = 1u; slots[0].enabled = 0u; slots[0].core_count = 1u;
        p0_face_grid_open(&st, 0u);
        assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 10u, &ev));
        assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_OK, 1, 20u, &ev));
        assert(ev.action == P0_GRID_ACT_NONE); /* MUST NOT re-enable on avatar select! */
        assert(st.mode == P0_GRID_MODE_ACTIONS);
        assert(st.action_cursor == P0_QACT_PIN_OR_TOGGLE);
        /* Pressing MENU cancels cleanly back to grid without enabling */
        assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 30u, &ev));
        assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_MENU, 1, 40u, &ev));
        assert(ev.action == P0_GRID_ACT_NONE && st.mode == P0_GRID_MODE_BROWSE);
    }

    /* 4. Bug #3: Disabled VIP avatar renders low-saturation muted color, NOT monochrome B&W */
    {
        static Z8FaceVault vault;
        static uint8_t rgba_on[P0_GRID_BYTES], rgba_off[P0_GRID_BYTES];
        z8_face_vault_init(&vault);
        vault.entries[0][0].meta.valid = 1u;
        /* Warm skin/coral color RGB(224, 140, 104) -> RGB565 */
        uint16_t warm = (uint16_t)(((224u >> 3u) << 11u) | ((140u >> 2u) << 5u) | (104u >> 3u));
        for (unsigned i = 0u; i < Z8_FACE_THUMB_PIXELS; ++i) vault.entries[0][0].rgb565[i] = warm;
        P0FaceGridState st;
        p0_face_grid_open(&st, 0u);
        P0GridPersonSlot slots[8];
        memset(slots, 0, sizeof(slots));
        slots[0].valid = 1u; slots[0].enabled = 1u; slots[0].has_thumb = 1u; slots[0].core_count = 1u;
        p0_face_grid_render_rgba(&st, &vault, slots, 0u, rgba_on);
        slots[0].enabled = 0u;
        p0_face_grid_render_rgba(&st, &vault, slots, 0u, rgba_off);
        /* Sample center of tile 0 thumbnail: tx=12+19=31, ty=54+5=59 -> center (81, 109) */
        const uint8_t *pon  = rgba_on  + (109u * P0_GRID_W + 81u) * 4u;
        const uint8_t *poff = rgba_off + (109u * P0_GRID_W + 81u) * 4u;
        assert(pon[0] > 210u && pon[0] > pon[2] + 90u);
        assert(poff[0] < pon[0] - 40u);                    /* visibly dimmed */
        assert(poff[0] > poff[1] + 10u && poff[1] > poff[2] + 4u); /* preserves muted color (NOT B&W!) */
        assert((poff[0] - poff[2]) < (pon[0] - pon[2]) / 2u);      /* lower saturation */
    }

    /* 5. Bug #4 & #5: Album PBF_DONE/PBF_ERROR OK dismiss + 4-sample batch continuation */
    {
        static Z8Pbf p;
        static Z8FaceVault vault;
        uint32_t media_ep = 1u;
        memset(&p, 0, sizeof(p));
        p.media = &media_ep;
        z8_face_vault_init(&vault);
        memset(&z8_ai_ui_host_state, 0, sizeof(z8_ai_ui_host_state));
        z8_ai_ui_host_state.magic = Z8_AI_UI_STATE_MAGIC;
        z8_ai_ui_host_state.fp_gallery_dirty_gen = 10u;
        z8_ai_ui_host_state.fp_gallery_saved_gen = 10u;
        memset(&z8_face_vault_host_ctrl, 0, sizeof(z8_face_vault_host_ctrl));
        z8_face_vault_host_ctrl.magic = Z8_FACE_VAULT_CTRL_MAGIC;
        z8_face_vault_host_ctrl.vault_loaded = 1u;
        z8_face_vault_host_ctrl.vault_dirty_gen = 20u;
        z8_face_vault_host_ctrl.vault_saved_gen = 20u;
        z8_face_vault_host_ctrl.vault_ptr_va = (uint64_t)(uintptr_t)&vault;
        memset(&z8_enroll_shared_host_block, 0, sizeof(z8_enroll_shared_host_block));
        memset(&z8_p0_ux_host_mbox, 0, sizeof(z8_p0_ux_host_mbox));
        memset(&z8_p0_grid_host_state, 0, sizeof(z8_p0_grid_host_state));

        /* Start first-time new VIP album session (target=0, capture=0) -> auto-enables batch_new */
        assert(z8_fp_photo_session(0u, 0u) == 1);
        uint32_t req = z8_enroll_shared_host_block.pb_req_seq;
        z8_enroll_shared_host_block.pb_seen_ms = req;
        z8_enroll_shared_host_block.pb_stage   = 3u;

        /* Open Photo #1 via PBK_OPEN */
        p.available = 100u;
        p.repeat_at = ((uint64_t)media_ep << 32) | 100u;
        p.event = PBK_OPEN;
        assert(z8_pbf_advance(&p, 100u, media_ep, 1u, 1000u) == 1);
        assert(p.view.phase == PBF_LOADING && p.batch_active == 1u && p.target == 0u);

        /* No raw boxes appear while LAND5 owns a tile. */
        static uint8_t pixels[640*320*3/2];
        static _Alignas(16) uint8_t work[0xbe2c0];
        Z8PbfImage im={pixels,pixels+640*320,640,320,640};
        memset(pixels,128,sizeof pixels);
        memset(pixels,235,640*320);
        PbFit fit=people_fit(640,320);
        people_params(work,0);
        people_pack(&im,fit,work+0x762c0);
        assert(fit.x==0 && fit.y==32 && fit.w==384 && fit.h==192);
        assert(*(uintptr_t *)(work+0x78)==(uintptr_t)(work+0x660c0));
        assert(people_fit(320,480).x==106);
        for(int plane=0;plane<3;plane++){
            uint8_t *rgb=work+0x762c0+plane*384*256;
            assert(!rgb[0] && rgb[384*32]==255 && !rgb[384*224]);
        }
        PbPeopleHit hits[]={{330,105,32,33,1000,1},{332,104,32,34,980,1},
            {88,105,45,49,999,2},{100,200,88,80,917,0},{95,12,39,39,999,1},
            {180,100,37,37,900,1},{84,115,33,34,999,1}};
        for(int mode=0;mode<6;mode++){
            Z8Pbf q=p;
            q.view.image=im;
            int n=people_boxes(&im,fit,hits,7,q.view.boxes);
            assert(n==3 && people_boxes(&im,fit,hits,11,q.view.boxes)==0);
            z8_pbf_finish(&q,1,n);
            assert(q.view.phase==PBF_ANALYZE);
            assert(z8_pbf_advance(&q,100,media_ep,1,1100)==1 && q.job==PBJ_LOAD);
            if(mode>=2){
                q.job=PBJ_RUN;
                if(mode==2)q.event=PBK_BACK;
                if(mode==5){
                    q.job=PBJ_REPLY;q.result=PBF_MODEL;
                    assert(z8_pbf_advance(&q,100,media_ep,1,1200)==1);
                    assert(q.view.phase==PBF_ERROR && !q.view.count);
                    continue;
                }
                assert(z8_pbf_advance(&q,mode==3?101:100,media_ep,1,mode==4?7000000:1200)==-1);
                assert(q.cancel && q.job==PBJ_RUN && !q.visible);
                continue;
            }
            for(int i=0;i<n;i++){
                if(i)assert(q.job==PBJ_QUEUE);
                assert(q.visible==PBF_ANALYZE);
                q.job=PBJ_REPLY;
                q.result=(mode || i==1)?PBF_Q_VERIFY:0;
                assert(z8_pbf_advance(&q,100,media_ep,1,1200+i)==1);
            }
            assert(q.job==PBJ_IDLE && !q.screening);
            if(mode)assert(q.visible==PBF_MOVE && !q.view.count);
            else assert(q.visible==PBF_SELECT && q.view.count==2 &&
                        q.view.boxes[0].x<150 && q.view.boxes[1].x>500);
        }

        /* Retain a wider rescue crop when the tight IPU crop fails. */
        for(int reject=0;reject<=1;reject++){
            Z8Pbf q=p;
            q.view.image=im;
            q.view.boxes[0]=(Z8PbfBox){123,113,50,50};
            q.view.boxes[1]=(Z8PbfBox){116,88,75,75};
            z8_pbf_finish(&q,1,2);
            z8_pbf_advance(&q,100,media_ep,1,1100);
            q.job=PBJ_REPLY;q.result=reject?PBF_Q_VERIFY:0;
            z8_pbf_advance(&q,100,media_ep,1,1200);
            if(reject){
                assert(q.job==PBJ_QUEUE && q.visible==PBF_ANALYZE);
                q.job=PBJ_REPLY;q.result=0;
                z8_pbf_advance(&q,100,media_ep,1,1300);
            }
            assert(q.visible==PBF_SELECT && q.view.count==1);
            assert(q.view.boxes[0].w==(reject?75:50));
        }

        /* DSC_0630 regression: left-to-right spatial order preserved, but initial sel
         * defaults to the largest face (real face 133x133 over small left 62x62), and
         * both Left/Right and Up/Down cycle cleanly in PBF_SELECT. */
        {
            Z8Pbf q=p;
            q.view.image=im;
            q.view.boxes[0]=(Z8PbfBox){250,171,133,133};
            q.view.boxes[1]=(Z8PbfBox){268,65,62,62};
            z8_pbf_finish(&q,1,2);
            assert(z8_pbf_advance(&q,100,media_ep,1,1100)==1 && q.job==PBJ_LOAD);
            q.job=PBJ_REPLY; q.result=0;
            assert(z8_pbf_advance(&q,100,media_ep,1,1200)==1 && q.job==PBJ_QUEUE);
            q.job=PBJ_REPLY; q.result=0;
            assert(z8_pbf_advance(&q,100,media_ep,1,1300)==1);
            assert(q.visible==PBF_SELECT && q.view.count==2);
            assert(q.view.boxes[0].w==62 && q.view.boxes[1].w==133);
            assert(q.view.sel==1u);
            q.armed=PBF_SELECT; q.event=PBK_UP;
            assert(z8_pbf_advance(&q,100,media_ep,1,1400)==1 && q.view.sel==0u);
            q.armed=PBF_SELECT; q.event=PBK_DOWN;
            assert(z8_pbf_advance(&q,100,media_ep,1,1500)==1 && q.view.sel==1u);
        }

        /* Simulate save completion of sample 1/4 -> PBF_DONE with batch_cont=1 */
        p.view.phase = PBF_SAVING;
        p.gen = 10u; p.vgen = 20u; p.person = 1u; p.pose = 0u;
        vault.entries[0][0].meta.valid = 1u;
        z8_ai_ui_host_state.gal_save_status = 2u;
        z8_ai_ui_host_state.fp_gallery_dirty_gen = 11u;
        z8_ai_ui_host_state.fp_gallery_saved_gen = 11u;
        z8_face_vault_host_ctrl.vault_dirty_gen = 21u;
        z8_face_vault_host_ctrl.vault_saved_gen = 21u;
        p.job = PBJ_REPLY;
        p.result = 0u;
        assert(z8_pbf_advance(&p, 100u, media_ep, 1u, 2000u) == 1);
        assert(p.view.phase == PBF_DONE && p.view.batch_cont == 1u && p.view.auto_core_cnt == 1u);
        assert(p.batch_req_seq == req && p.batch_target == 1u && p.batch_gen == 11u && p.batch_vgen == 21u);

        /* Pressing OK on PBF_DONE MUST close overlay (-1) while keeping batch armed for Photo #2! */
        p.armed = PBF_DONE;
        p.event = PBK_OK;
        assert(z8_pbf_advance(&p, 100u, media_ep, 1u, 3000u) == -1);
        assert(p.view.phase == 0u && p.batch_done_req == 0u && p.batch_req_seq == req);

        /* Opening Photo #2 automatically targets VIP #1 with refreshed gen/vgen */
        p.available = 101u;
        p.repeat_at = ((uint64_t)media_ep << 32) | 101u;
        p.event = PBK_OPEN;
        assert(z8_pbf_advance(&p, 101u, media_ep, 1u, 4000u) == 1);
        assert(p.target == 1u && p.request_gen == 11u && p.request_vgen == 21u && p.batch_active == 1u);

        /* Pressing OK on a recoverable quality error (PBF_Q_SMALL) with an overview MUST enter
         * PBF_MOVE zoom selection instead of dismissing into native playback (where OK toggles 100% zoom). */
        static uint8_t ov_y[160 * 160];
        p.view.phase = PBF_ERROR; p.view.error = PBF_Q_SMALL; p.view.detail = 0u;
        p.view.image.y = ov_y; p.view.image.w = 160u; p.view.image.h = 160u;
        p.armed = PBF_ERROR; p.event = PBK_OK;
        assert(z8_pbf_advance(&p, 101u, media_ep, 1u, 4500u) == 1);
        assert(p.view.phase == PBF_MOVE);

        /* Pressing OK on non-quality PBF_ERROR in album mode MUST still dismiss cleanly (-1) */
        p.view.phase = PBF_ERROR; p.view.error = PBF_MULTI_FACE;
        p.armed = PBF_ERROR; p.event = PBK_OK;
        assert(z8_pbf_advance(&p, 101u, media_ep, 1u, 5000u) == -1);
        assert(p.view.phase == 0u);

        /* Simulate reaching 4/4 -> batch_cont clears and OK ends the session */
        p.available = 102u;
        p.repeat_at = ((uint64_t)media_ep << 32) | 102u;
        p.event = PBK_OPEN;
        assert(z8_pbf_advance(&p, 102u, media_ep, 1u, 6000u) == 1);
        p.view.phase = PBF_SAVING;
        p.gen = 11u; p.vgen = 21u; p.person = 1u; p.pose = 3u;
        vault.entries[0][1].meta.valid = 1u;
        vault.entries[0][2].meta.valid = 1u;
        vault.entries[0][3].meta.valid = 1u;
        z8_ai_ui_host_state.fp_gallery_dirty_gen = 12u;
        z8_ai_ui_host_state.fp_gallery_saved_gen = 12u;
        z8_face_vault_host_ctrl.vault_dirty_gen = 22u;
        z8_face_vault_host_ctrl.vault_saved_gen = 22u;
        p.job = PBJ_REPLY; p.result = 0u;
        assert(z8_pbf_advance(&p, 102u, media_ep, 1u, 7000u) == 1);
        assert(p.view.phase == PBF_DONE && p.view.batch_cont == 0u && p.view.auto_core_cnt == 4u);
        p.armed = PBF_DONE; p.event = PBK_OK;
        assert(z8_pbf_advance(&p, 102u, media_ep, 1u, 8000u) == -1);
        assert(p.batch_done_req == req);
    }

    /* 6. Shoot-Photo Direct Confirm Z8_P0_DIR_DONE batch continuation (OK->CONTINUE, LEFT+OK->CANCEL) */
    {
        static Z8Pbf p;
        static Z8FaceVault vault;
        uint32_t media_ep = 1u;
        memset(&p, 0, sizeof(p));
        p.media = &media_ep;
        z8_face_vault_init(&vault);
        vault.entries[0][0].meta.valid = 1u;
        memset(&z8_ai_ui_host_state, 0, sizeof(z8_ai_ui_host_state));
        z8_ai_ui_host_state.magic = Z8_AI_UI_STATE_MAGIC;
        z8_ai_ui_host_state.person_count = 1u;
        z8_ai_ui_host_state.persons[0].valid = 1u;
        z8_ai_ui_host_state.persons[0].enabled = 1u;
        memset(&z8_p0_grid_host_state, 0, sizeof(z8_p0_grid_host_state));
        z8_p0_direct_arm_c0(5u);
        z8_p0_grid_host_state.dir_c2.direct_req_seq = 5u;
        z8_p0_grid_host_state.dir_c2.person_1based  = 1u;
        z8_p0_grid_host_state.dir_c2.flags          = (1u << 1u) | Z8_P0_DIR_FLAG_BATCH_CONT;
        z8_p0_grid_host_state.dir_c2.direct_phase   = Z8_P0_DIR_DONE;
        uint8_t raw[0x60]; uint32_t dec[8];
        memset(raw, 0, sizeof(raw)); memset(dec, 0, sizeof(dec));
        /* First press OK (default focus_btn=1 -> [再拍一张]) emits Z8_P0_DIR_OP_CONTINUE */
        raw[0x2Au] = 1u;
        assert(z8_p0_direct_handle_keys(raw, dec) == 1);
        assert(z8_p0_grid_host_state.dir_c0.btn_op == Z8_P0_DIR_OP_CONTINUE);
        /* Release, press LEFT -> focus_btn=0 ([完成]), press OK -> Z8_P0_DIR_OP_CANCEL */
        raw[0x2Au] = 0u;
        assert(z8_p0_direct_handle_keys(raw, dec) == 1);
        raw[0x23u] = 1u; /* LEFT */
        assert(z8_p0_direct_handle_keys(raw, dec) == 1);
        assert(z8_p0_grid_host_state.dir_c0.focus_btn == 0u);
        raw[0x23u] = 0u;
        assert(z8_p0_direct_handle_keys(raw, dec) == 1);
        raw[0x2Au] = 1u; /* OK */
        assert(z8_p0_direct_handle_keys(raw, dec) == 1);
        assert(z8_p0_grid_host_state.dir_c0.btn_op == Z8_P0_DIR_OP_CANCEL);
        /* Render DONE screen across all 5 canvas sizes (album batch, shoot batch, 4/4 complete) */
        static uint8_t pixels[720*480*4 + 16];
        const unsigned sizes[][2] = {{720,480},{480,720},{672,504},{504,672},{600,380}};
        for (unsigned i = 0u; i < 5u; ++i) {
            unsigned w = sizes[i][0], h = sizes[i][1], n = w * h * 4u;
            memset(pixels + n, 0xA5, 16u);
            z8_p0_direct_confirm_render_rgba(pixels, w, h, Z8_P0_DIR_DONE, 0u, 1u,
                (1u << 1u) | Z8_P0_DIR_FLAG_BATCH_CONT | (i == 4u ? Z8_P0_DIR_FLAG_FROM_ALBUM : 0u),
                1u, NULL, 0u, 0u, &vault);
            for (unsigned j = 0u; j < 16u; ++j) assert(pixels[n + j] == 0xA5u);
            z8_p0_direct_confirm_render_rgba(pixels, w, h, Z8_P0_DIR_DONE, 0u, 1u,
                (4u << 1u) | (i == 4u ? Z8_P0_DIR_FLAG_FROM_ALBUM : 0u),
                1u, NULL, 0u, 0u, &vault);
            for (unsigned j = 0u; j < 16u; ++j) assert(pixels[n + j] == 0xA5u);
        }
        /* Reset host mailboxes so subsequent HUD tests observe clean dormant state */
        memset(&z8_p0_grid_host_state, 0, sizeof(z8_p0_grid_host_state));
        memset(&z8_p0_ux_host_mbox, 0, sizeof(z8_p0_ux_host_mbox));
        memset(&z8_enroll_shared_host_block, 0, sizeof(z8_enroll_shared_host_block));
        memset(&z8_face_vault_host_ctrl, 0, sizeof(z8_face_vault_host_ctrl));
    }
}

static void test_module_c_enroll_crop_geom_and_gates(void) {
    /* C1: Chin-biased NPU FaceInd + valid HeadInd -> HeadInd dual-anchor lifts crop upward cleanly */
    Z8PbfBox chin_face = { 170, 220, 200, 200 };
    Z8PbfBox head_box  = { 150, 110, 240, 270 };
    Z8PbfBox zero_head = { 0, 0, 0, 0 };

    Z8PbfCropGeom cg_raw = z8_pbf_compute_crop_geom(540u, 540u, chin_face, 0, zero_head, 0, 0, 0, 0, 0, 0, 0);
    Z8PbfCropGeom cg_dual = z8_pbf_compute_crop_geom(540u, 540u, chin_face, 1, head_box, 0, 0, 0, 0, 0, 1, 0);
    assert(cg_raw.valid == 1u && cg_dual.valid == 1u);
    assert(cg_raw.side == 300); /* 1.50x of 200 px face box */
    assert(cg_dual.y0 < cg_raw.y0 - 30); /* substantial forehead recovery */
    assert(cg_dual.x0 >= 0 && cg_dual.y0 >= 0 && cg_dual.x0 + cg_dual.side <= 540 && cg_dual.y0 + cg_dual.side <= 540);

    /* C2: Missing HeadInd -> -16% upward fallback for NPU latch; album (use_npu_face_bias=0) stays centered.
     * With 1.50x + (-16%), even a +20% chin-biased face box has 0 top-border clipping! */
    Z8PbfCropGeom cg_fb = z8_pbf_compute_crop_geom(540u, 540u, chin_face, 0, zero_head, 0, 0, 0, 0, 0, 1, 0);
    assert(cg_fb.valid == 1u && cg_fb.side == cg_raw.side && cg_fb.side == 300);
    assert(cg_raw.y0 - cg_fb.y0 == 32); /* exact 16% of 200 = 32 px upward shift */
    /* True face top when FaceInd is +20% chin-biased: 220 - 40 = 180; cg_fb.y0 = 138 < 180 -> 42 px headroom! */
    assert(cg_fb.y0 <= 140);

    /* C2b: LAND5 eye-mouth-centered 64x64 sample-wall vault thumbnail box */
    {
        /* Off-center face in 96x96 tile: eyes at y=44 (x=39,67), mouth at y=72 (x=44,62) */
        const int32_t lm_off[10] = {
            39 * 256, 44 * 256, 67 * 256, 44 * 256,
            53 * 256, 58 * 256, 44 * 256, 72 * 256, 62 * 256, 72 * 256
        };
        int32_t tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;
        z8_p0_thumb_box_from_land5(lm_off, 28u * 256u, 256, &tx0, &ty0, &tx1, &ty1);
        assert(tx0 >= 0 && ty0 >= 0 && tx1 <= 96 && ty1 <= 96);
        assert(tx1 - tx0 == ty1 - ty0 && (tx1 - tx0) == 62);
        /* Box center must track eye-mouth midpoint (53, 58) cleanly */
        assert(((tx0 + tx1) / 2) == 53 && ((ty0 + ty1) / 2) == 58);

        /* Extreme top-left corner face still clamps cleanly inside [0..96] */
        const int32_t lm_corner[10] = {
            8 * 256, 10 * 256, 26 * 256, 10 * 256,
            17 * 256, 19 * 256, 11 * 256, 28 * 256, 23 * 256, 28 * 256
        };
        z8_p0_thumb_box_from_land5(lm_corner, 18u * 256u, 256, &tx0, &ty0, &tx1, &ty1);
        assert(tx0 == 0 && ty0 == 0 && tx1 <= 96 && ty1 <= 96 && (tx1 - tx0) >= 36);
    }

    /* C3: Soft eye-line constraint [38%, 45%] nudges high eyes up and low eyes down, capped at side/8 */
    Z8PbfCropGeom cg_hi_eye = z8_pbf_compute_crop_geom(540u, 540u, chin_face, 0, zero_head, 1,
                                                       230, cg_raw.y0 + 50, 310, cg_raw.y0 + 50, 0, 0);
    Z8PbfCropGeom cg_ok_eye = z8_pbf_compute_crop_geom(540u, 540u, chin_face, 0, zero_head, 1,
                                                       230, cg_raw.y0 + (cg_raw.side * 41) / 100,
                                                       310, cg_raw.y0 + (cg_raw.side * 41) / 100, 0, 0);
    Z8PbfCropGeom cg_lo_eye = z8_pbf_compute_crop_geom(540u, 540u, chin_face, 0, zero_head, 1,
                                                       230, cg_raw.y0 + (cg_raw.side * 65) / 100,
                                                       310, cg_raw.y0 + (cg_raw.side * 65) / 100, 0, 0);
    assert(cg_ok_eye.y0 == cg_raw.y0);
    assert(cg_hi_eye.y0 < cg_raw.y0 && (cg_raw.y0 - cg_hi_eye.y0) <= (cg_raw.side / 8));
    assert(cg_lo_eye.y0 > cg_raw.y0 && (cg_lo_eye.y0 - cg_raw.y0) <= (cg_raw.side / 8));

    /* C4: 4-border safe window clamp + oversized face shrinkage (0 border-replication smearing!) */
    const Z8PbfBox edges[5] = {
        { 180,   0, 200, 200 }, /* top edge */
        { 180, 340, 200, 200 }, /* bottom edge */
        {   0, 170, 200, 200 }, /* left edge */
        { 340, 170, 200, 200 }, /* right edge */
        {  30,  30, 480, 480 }  /* oversized (4/3 * 480 = 640 > 540) */
    };
    for (unsigned k = 0u; k < 5u; ++k) {
        Z8PbfCropGeom cg = z8_pbf_compute_crop_geom(540u, 540u, edges[k], 0, zero_head, 0, 0, 0, 0, 0, 1, 0);
        assert(cg.valid == 1u);
        assert(cg.x0 >= 0 && cg.y0 >= 0);
        assert(cg.side >= 32 && cg.side <= 540);
        assert(cg.x0 + cg.side <= 540 && cg.y0 + cg.side <= 540);
    }

    /* C5: End-to-end z8_p0_direct_on_decoded + HeadInd latch + HD Strict Gate _ex exact sync
     * Verifies: pb_det_* stays untouched raw FaceInd while crop_geom shifts up & HD Strict Gate passes! */
    static uint8_t img_y[540u * 540u];
    static uint8_t img_uv[540u * 270u];
    static uint8_t port_buf[160u * 160u * 2u];
    static Z8Pbf   pbf;
    for (uint32_t y = 0u; y < 540u; ++y) {
        for (uint32_t x = 0u; x < 540u; ++x) {
            img_y[y * 540u + x] = (uint8_t)(80u + ((((x >> 1u) + (y >> 1u)) & 1u) ? 70u : 0u));
        }
    }
    memset(img_uv, 128, sizeof(img_uv));
    memset(&pbf, 0, sizeof(pbf));
    memset(&z8_p0_grid_host_state, 0, sizeof(z8_p0_grid_host_state));
    memset(&z8_p0_ux_host_mbox, 0, sizeof(z8_p0_ux_host_mbox));
    memset(&z8_enroll_shared_host_block, 0, sizeof(z8_enroll_shared_host_block));
    memset(&z8_p0_dcf_cap_host_mbox, 0, sizeof(z8_p0_dcf_cap_host_mbox));

    z8_p0_ux_host_mbox.c0.magic = Z8_P0_UX_MBOX_MAGIC;
    z8_p0_grid_host_state.dir_c2.direct_phase = (uint32_t)Z8_P0_DIR_EXTRACTING;
    z8_enroll_shared_host_block.pb_req_seq = 7u;
    pbf.request_seq = 7u;
    pbf.view.image = (Z8PbfImage){ img_y, img_uv, 540u, 540u, 540u };

    /* Latch raw chin-biased FaceInd + HeadInd + eyes (orient = 1) */
    z8_p0_dcf_cap_host_mbox.c0.magic        = Z8_P0_DCF_CAP_MAGIC;
    z8_p0_dcf_cap_host_mbox.c2.npu_latch_seq  = 2u;
    z8_p0_dcf_cap_host_mbox.c2.npu_latch_req  = 7u;
    z8_p0_dcf_cap_host_mbox.c2.npu_latch_meta = Z8_P0_NPU_LATCH_VALID | Z8_P0_NPU_LATCH_HAS_EYES | Z8_P0_NPU_LATCH_HAS_HEAD;
    z8_p0_dcf_cap_host_mbox.c2.npu_face_xy    = (uint32_t)170u | ((uint32_t)220u << 16u);
    z8_p0_dcf_cap_host_mbox.c2.npu_face_wh    = (uint32_t)200u | ((uint32_t)200u << 16u);
    z8_p0_dcf_cap_host_mbox.c2.npu_head_xy    = (uint32_t)150u | ((uint32_t)110u << 16u);
    z8_p0_dcf_cap_host_mbox.c2.npu_head_wh    = (uint32_t)240u | ((uint32_t)270u << 16u);
    z8_p0_dcf_cap_host_mbox.c2.npu_leye_xy    = (uint32_t)230u | ((uint32_t)255u << 16u);
    z8_p0_dcf_cap_host_mbox.c2.npu_reye_xy    = (uint32_t)310u | ((uint32_t)255u << 16u);
    z8_p0_dcf_cap_host_mbox.c2.dec_orient     = 1u;

    z8_p0_direct_on_decoded(&pbf, 1, 0, 1u, 12u, port_buf, UINT64_C(2000000));
    /* Detection box in mailbox must stay untouched original FaceInd (170, 220, 200, 200) */
    assert(z8_p0_ux_host_mbox.c2.pb_det_x == 170 && z8_p0_ux_host_mbox.c2.pb_det_y == 220);
    assert(z8_p0_ux_host_mbox.c2.pb_det_w == 200 && z8_p0_ux_host_mbox.c2.pb_det_h == 200);
    /* Crop geometry must be valid, shifted upward, and strictly inside 540x540 */
    assert(pbf.crop_geom.valid == 1u);
    assert(pbf.crop_geom.y0 < cg_raw.y0 - 30);
    assert(pbf.crop_geom.x0 >= 0 && pbf.crop_geom.y0 >= 0);
    assert(pbf.crop_geom.x0 + pbf.crop_geom.side <= 540 && pbf.crop_geom.y0 + pbf.crop_geom.side <= 540);
    /* Build true 5-pt landmarks in 540x540 space, forward-project into pbf.crop_geom 96x96 tile,
     * and prove z8_p0_worker_strict_hd_gate_ex accepts it via shared crop_geom! */
    const int32_t lm_540[10] = { 230, 255, 310, 255, 270, 305, 240, 355, 300, 355 };
    int32_t q_sym[10];
    for (unsigned k = 0u; k < 5u; ++k) {
        q_sym[2u * k]      = ((lm_540[2u * k]      - pbf.crop_geom.x0) * 96 * 256) / pbf.crop_geom.side;
        q_sym[2u * k + 1u] = ((lm_540[2u * k + 1u] - pbf.crop_geom.y0) * 96 * 256) / pbf.crop_geom.side;
    }
    P0HdGateDiag dg;
    uint32_t g_rc = z8_p0_worker_strict_hd_gate_ex(q_sym, 300u, 24u, 18u, 18u, 8u, 1u, &pbf.crop_geom, &dg);
    assert(g_rc == 0u);
    /* Reset host mailboxes so subsequent suites start clean */
    memset(&z8_p0_grid_host_state, 0, sizeof(z8_p0_grid_host_state));
    memset(&z8_p0_ux_host_mbox, 0, sizeof(z8_p0_ux_host_mbox));
    memset(&z8_enroll_shared_host_block, 0, sizeof(z8_enroll_shared_host_block));
    memset(&z8_p0_dcf_cap_host_mbox, 0, sizeof(z8_p0_dcf_cap_host_mbox));
}

static void test_album_face_fit(void) {
    static uint8_t y[640*480], uv[640*240], rgba[380][600][4];
    memset(uv,128,sizeof uv);
    Z8PbfView v = {.phase=PBF_SELECT, .image={y,uv,640,480,640},
        .count=6, .boxes={{0,0,48,48},{240,80,400,400},{150,110,95,95},
                          {22,35,60,60},{190,300,80,80},{592,432,48,48}}};
    for(unsigned i=0;i<v.count;i++){
        v.sel=i;
        v.detail=(i==2);
        Z8PbfView before=v;
        Z8PbfBox b=v.boxes[i];
        memset(y,16,sizeof y);
        for(int j=0;j<b.h;j++)memset(y+(b.y+j)*640+b.x,128,b.w);
        z8_pbface_draw(&rgba[0][0][0],&v);
        assert(!memcmp(&before,&v,sizeof v));
        for(int row=45;row<345;row++)for(int col=0;col<600;col++){
            const uint8_t *px=rgba[row][col];
            int inside=col>=225 && col<375 && row>=120 && row<270;
            int border=inside && (col<228 || col>=372 || row<123 || row>=267);
            if(border)assert(px[0]==251 && px[1]==214 && px[2]==36);
            else {
                assert(px[0]==px[1] && px[1]==px[2] && px[0]<200);
                if(inside)assert(px[0]>120);
                if(col<223 || col>=377 || row<118 || row>=272)assert(!px[0]);
            }
        }
    }
    v.phase=PBF_MOVE;
    v.rect=v.boxes[0];
    z8_pbface_draw(&rgba[0][0][0],&v);
    assert(rgba[45][100][0]==251 && rgba[120][225][0]==0);
    v.phase=PBF_SELECT;
    v.detail=2;
    v.count=1;
    v.sel=0;
    z8_pbface_draw(&rgba[0][0][0],&v);
    assert(rgba[45][100][0]==251 && rgba[120][225][0]==0);
}

static void test_f2_physical_edge_long_press_and_grid_sync(void) {
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    memset(&z8_ai_ui_host_state, 0, sizeof(z8_ai_ui_host_state));
    memset(&z8_fp_f2_host_state, 0, sizeof(z8_fp_f2_host_state));
    memset(&z8_p0_grid_host_state, 0, sizeof(z8_p0_grid_host_state));
    memset(&z8_p0_ux_host_mbox, 0, sizeof(z8_p0_ux_host_mbox));
    memset(&z8_enroll_shared_host_block, 0, sizeof(z8_enroll_shared_host_block));
    memset(&z8_face_vault_host_ctrl, 0, sizeof(z8_face_vault_host_ctrl));

    z8_nf_host_ctrl.magic = Z8_NF_CTRL_MAGIC;
    z8_nf_host_ctrl.enabled_mask = Z8_NF_MOD_FACEPRIO;
    z8_ai_ui_host_state.magic = Z8_AI_UI_STATE_MAGIC;
    z8_ai_ui_host_state.version = Z8_AI_UI_STATE_VERSION;
    z8_fp_f2_host_state.magic = Z8_FP_F2_STATE_MAGIC;
    z8_fp_f2_host_state.active_bank = 0u;
    z8_fp_f2_host_state.f2_btn_mask[0] = (UINT32_C(1) << Z8_FP_F2_BIT_FN2);

    z8_faceprio_state_t fp;
    memset(&fp, 0, sizeof(fp));
    fp.magic = Z8_FACEPRIO_STATE_MAGIC;
    fp.mode = Z8_FP_MODE_OFF;
    z8_ai_host_fp_state = &fp;
    z8_sq_host_movie_mode = 0u;
    z8_sq_host_liveview_ok = 1u;
    z8_sq_host_imenu_open = 0u;
    z8_ai_host_now_us = UINT64_C(10000000);

    uint8_t raw[96];
    uint32_t dec[8];
    memset(raw, 0, sizeof(raw));

    /* 1. True physical edge-driven long press (ONLY 1 press packet, 0 packets while held,
     * even when Face Priority is OFF!): 200 Hz z8_ai_hud_status() must open 2x4 Grid at 600 ms. */
    memset(dec, 0, sizeof(dec));
    dec[2] = UINT32_C(0x00004000); /* Fn2 down */
    z8_fp_on_key_decode(raw, dec);
    assert((dec[2] & UINT32_C(0x00004000)) == 0u); /* stripped while in Photo LV */
    assert(z8_ai_ui_host_state.hotkey_state == 1u);
    assert(z8_p0_grid_is_active() == 0);

    z8_ai_host_now_us += UINT64_C(595000);
    assert(z8_ai_hud_status() == 0u); /* 595 ms < 600 ms -> still closed */
    assert(z8_p0_grid_is_active() == 0);

    z8_ai_host_now_us += UINT64_C(5000); /* exact 600 ms */
    uint32_t hud = z8_ai_hud_status();
    assert((hud & (UINT32_C(0x40000000) | Z8_AI_HUD_INSPECTOR_BIT)) ==
           (UINT32_C(0x40000000) | Z8_AI_HUD_INSPECTOR_BIT));
    assert(z8_p0_grid_is_active() == 1);
    assert(z8_ai_ui_host_state.hotkey_state == 2u);
    assert(z8_ai_ui_host_state.fp_hotkey_enrolls == 1u);
    assert(z8_ai_ui_host_state.fp_hotkey_toggles == 0u);
    assert(fp.mode == Z8_FP_MODE_OFF); /* must NOT toggle ON/OFF */

    /* 2. Physical release while grid is open: grid stays open, hotkey_state/prev reset to 0! */
    z8_ai_host_now_us += UINT64_C(200000);
    memset(dec, 0, sizeof(dec));
    z8_fp_on_key_decode(raw, dec);
    assert(z8_p0_grid_is_active() == 1);
    assert(z8_ai_ui_host_state.hotkey_state == 0u);
    assert(z8_ai_ui_host_state.hotkey_prev_down == 0u);
    assert(fp.mode == Z8_FP_MODE_OFF);

    /* 3. Close grid directly (e.g. without a trailing non-f2 release packet), then verify
     * the very next short press (150 ms) immediately toggles OFF -> ON (Bug B regression)! */
    z8_p0_grid_close();
    assert(z8_p0_grid_is_active() == 0);
    z8_ai_host_now_us += UINT64_C(50000);
    memset(dec, 0, sizeof(dec));
    dec[2] = UINT32_C(0x00004000); /* Fn2 down */
    z8_fp_on_key_decode(raw, dec);
    z8_ai_host_now_us += UINT64_C(150000);
    memset(dec, 0, sizeof(dec)); /* Fn2 up */
    z8_fp_on_key_decode(raw, dec);
    assert(fp.mode == Z8_FP_MODE_REID);
    assert(z8_ai_ui_host_state.fp_hotkey_toggles == 1u);
    assert(z8_p0_grid_is_active() == 0);

    /* 4. Release arrives at >= 600 ms BEFORE any poll tick ran: release fallback still opens grid,
     * and the very first MENU press immediately closes it (no swallowed first key from nav_prev=0xFF)! */
    z8_ai_host_now_us += UINT64_C(50000);
    memset(dec, 0, sizeof(dec));
    dec[2] = UINT32_C(0x00004000);
    z8_fp_on_key_decode(raw, dec);
    z8_ai_host_now_us += UINT64_C(620000);
    memset(dec, 0, sizeof(dec)); /* released before poll tick */
    z8_fp_on_key_decode(raw, dec);
    assert(z8_p0_grid_is_active() == 1);
    assert(z8_ai_ui_host_state.fp_hotkey_enrolls == 2u);
    assert(z8_ai_ui_host_state.fp_hotkey_toggles == 1u);
    assert(fp.mode == Z8_FP_MODE_REID);
    memset(dec, 0, sizeof(dec));
    dec[1] = UINT32_C(0x00008000); /* immediate MENU tap without intermediate idle packet */
    z8_fp_on_key_decode(raw, dec);
    assert(z8_p0_grid_is_active() == 0);
    memset(dec, 0, sizeof(dec));
    z8_fp_on_key_decode(raw, dec);

    /* 5. Leaving Photo LV while held cancels pending long-press so grid never pops in Menu/Video. */
    z8_ai_host_now_us += UINT64_C(50000);
    memset(dec, 0, sizeof(dec));
    dec[2] = UINT32_C(0x00004000);
    z8_fp_on_key_decode(raw, dec);
    z8_sq_host_liveview_ok = 0u;
    z8_ai_host_now_us += UINT64_C(700000);
    (void)z8_ai_hud_status();
    assert(z8_p0_grid_is_active() == 0);
    assert(z8_ai_ui_host_state.hotkey_state == 0u);
    z8_sq_host_liveview_ok = 1u;
    memset(dec, 0, sizeof(dec));
    z8_fp_on_key_decode(raw, dec);

    /* 6. Binding Play (bit 7 = w1 & 0x2, which is also P0_KEY_MENU inside grid!):
     * holding Play >= 600 ms must open grid, keep it open while still held + on release,
     * and allow a fresh Play press AFTER release to close the grid cleanly! */
    z8_fp_f2_host_state.f2_btn_mask[0] = (UINT32_C(1) << 7u); /* Play */
    z8_ai_host_now_us += UINT64_C(50000);
    memset(dec, 0, sizeof(dec));
    dec[1] = UINT32_C(0x00000002); /* Play down */
    z8_fp_on_key_decode(raw, dec);
    assert((dec[1] & UINT32_C(0x00000002)) == 0u);
    z8_ai_host_now_us += UINT64_C(610000);
    assert((z8_ai_hud_status() & Z8_AI_HUD_INSPECTOR_BIT) != 0u);
    assert(z8_p0_grid_is_active() == 1);
    /* Still holding Play + pressing Right -> Play must NOT close grid! */
    memset(dec, 0, sizeof(dec));
    dec[1] = UINT32_C(0x00000002);
    dec[0] = UINT32_C(0x00000080); /* Right */
    z8_fp_on_key_decode(raw, dec);
    assert(z8_p0_grid_is_active() == 1);
    /* Release Play + Right -> grid stays open, hotkey resets to 0 */
    memset(dec, 0, sizeof(dec));
    z8_fp_on_key_decode(raw, dec);
    assert(z8_p0_grid_is_active() == 1);
    assert(z8_ai_ui_host_state.hotkey_state == 0u);
    /* Fresh Play tap inside grid -> closes grid cleanly! */
    memset(dec, 0, sizeof(dec));
    dec[1] = UINT32_C(0x00000002);
    z8_fp_on_key_decode(raw, dec);
    assert(z8_p0_grid_is_active() == 0);

    /* 7. 2x4 Avatar Grid -> empty slot -> Source Pick -> P0_SRC_ALBUM regression:
     * must inject native PLAY bit (dec[1] & 0x2) with OK stripped so Nikon's LiveView GUI
     * runs 0x404bf520(0x40000) (lv_stream 2->4) instead of calling Menu-only 0x403b1bb0! */
    z8_fp_f2_host_state.f2_btn_mask[0] = 0u;
    Z8Pbf mock_pbf;
    memset(&mock_pbf, 0, sizeof(mock_pbf));
    uint32_t mock_media = 1u;
    mock_pbf.media = &mock_media;
    mock_pbf.available = 0x10001u;
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    sh->magic = Z8_ENROLL_SHARED_MAGIC;
    sh->version = Z8_ENROLL_SHARED_VERSION;
    sh->pbf = (uint64_t)(uintptr_t)&mock_pbf;
    uint32_t req_before = sh->pb_req_seq;

    z8_p0_grid_open(0u);
    assert(z8_p0_grid_is_active() == 1);
    /* Idle frame clears nav_prev=0xFF */
    memset(dec, 0, sizeof(dec));
    z8_fp_on_key_decode(raw, dec);
    /* OK on empty slot 0 -> opens Source Pick (cursor 0 = Shoot) */
    memset(dec, 0, sizeof(dec));
    dec[1] = UINT32_C(0x00000001); /* OK */
    z8_fp_on_key_decode(raw, dec);
    assert((dec[1] & UINT32_C(0x00000003)) == 0u);
    memset(dec, 0, sizeof(dec));
    z8_fp_on_key_decode(raw, dec);
    /* DOWN -> selects P0_SRC_ALBUM (cursor 1) */
    memset(dec, 0, sizeof(dec));
    dec[0] = UINT32_C(0x00000010); /* Down */
    z8_fp_on_key_decode(raw, dec);
    memset(dec, 0, sizeof(dec));
    z8_fp_on_key_decode(raw, dec);
    /* OK on P0_SRC_ALBUM -> closes grid, arms Album session, injects PLAY (w1 & 0x2), strips OK! */
    memset(dec, 0, sizeof(dec));
    dec[1] = UINT32_C(0x00000001); /* OK */
    z8_fp_on_key_decode(raw, dec);
    assert(z8_p0_grid_is_active() == 0);
    assert(sh->pb_req_seq == req_before + 1u);
    assert(sh->photo_capture == 0u);
    assert((dec[1] & UINT32_C(0x00000001)) == 0u); /* OK stripped */
    assert((dec[1] & UINT32_C(0x00000002)) == UINT32_C(0x00000002)); /* native PLAY injected! */
    assert((mock_pbf.held & 264u) == 264u);
    /* Held OK frame 2 (50 Hz HIL): OK stripped, PLAY=0 (clean release), session NOT aborted */
    memset(dec, 0, sizeof(dec));
    dec[1] = UINT32_C(0x00000001);
    z8_fp_on_key_decode(raw, dec);
    assert((dec[1] & UINT32_C(0x00000003)) == 0u);
    assert(sh->pb_abort_seq != sh->pb_req_seq);
    /* OK release frame: sets pb_ok_rel_seq and clears mock_pbf.held without aborting */
    memset(dec, 0, sizeof(dec));
    z8_fp_on_key_decode(raw, dec);
    assert(sh->pb_ok_rel_seq == sh->pb_req_seq);
    assert(mock_pbf.held == 0u);
    assert(sh->pb_abort_seq != sh->pb_req_seq);
    /* Clean up mock pointer before leaving stack frame */
    sh->pbf = 0u;
    sh->pb_stage = 0u;
    sh->pb_abort_seq = sh->pb_req_seq;
}

static void test_trash_delete_confirm_and_ok_disp_flow(void) {
    /* 1. Verify all new delete-confirm & footer labels have 0 missing glyphs */
    const char *lbls[] = {
        P0_F20_DEL_CONFIRM_Q, P0_F20_DEL_CONFIRM_CANCEL, P0_F20_DEL_CONFIRM_YES,
        P0_F20_FOOT_OCC_TOP, P0_F20_FOOT_OCC_OTHER
    };
    for (unsigned i = 0u; i < sizeof(lbls) / sizeof(lbls[0]); ++i) {
        assert(z8_enroll_hud_count_missing_glyphs(lbls[i]) == 0u);
    }

    /* 2. Verify hardware decode & strip of ID_SW1_DELETE (raw_body[0x45] / w1 & 0x4000) */
    {
        uint8_t raw[0x60];
        uint32_t dec[8];
        memset(raw, 0, sizeof(raw));
        memset(dec, 0, sizeof(dec));
        raw[0x45u] = 1u;
        assert((p0_face_grid_decode_hw_keys(raw, dec, 1) & P0_KEY_DELETE) != 0u);
        raw[0x45u] = 0u;
        dec[1] = UINT32_C(0x00004000);
        assert((p0_face_grid_decode_hw_keys(raw, dec, 1) & P0_KEY_DELETE) != 0u);
        assert((dec[1] & UINT32_C(0x00004000)) == 0u); /* strictly stripped! */
    }

    /* 3. 2x4 Grid: OK uniformly opens Actions (never accidental pin on #2), DISP opens Inspector,
     *    Trash opens stock Playback Page 0x5CA overlay (2nd Trash deletes, any other key cancels) */
    static Z8FaceVault vault;
    static uint8_t rgba[P0_GRID_BYTES + 16u];
    z8_face_vault_init(&vault);
    vault.entries[0][0].meta.valid = 1u;
    vault.entries[1][0].meta.valid = 1u;
    for (unsigned i = 0u; i < Z8_FACE_THUMB_PIXELS; ++i) {
        vault.entries[0][0].rgb565[i] = 0x07E0u;
        vault.entries[1][0].rgb565[i] = 0x001Fu;
    }
    P0GridPersonSlot slots[8];
    memset(slots, 0, sizeof(slots));
    slots[0].valid = 1u; slots[0].enabled = 1u; slots[0].core_count = 1u; slots[0].has_thumb = 1u;
    slots[1].valid = 1u; slots[1].enabled = 1u; slots[1].core_count = 1u; slots[1].has_thumb = 1u;

    P0FaceGridState st;
    P0GridEvent ev;
    p0_face_grid_open(&st, 1u);
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 10u, &ev));

    /* On occupied slot #2: OK opens ACTIONS (not PIN_TOP!) */
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_OK, 1, 20u, &ev));
    assert(ev.action == P0_GRID_ACT_NONE && st.mode == P0_GRID_MODE_ACTIONS);
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 25u, &ev));
    /* Inside ACTIONS: Trash opens DEL_CONFIRM with DEL_FROM_ACT; OK cancels back to ACTIONS */
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_DELETE, 1, 30u, &ev));
    assert(ev.action == P0_GRID_ACT_NONE && st.mode == P0_GRID_MODE_DEL_CONFIRM);
    assert((st.ui_flags & P0_GRID_FLAG_DEL_FROM_ACT) != 0u);
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 35u, &ev));
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_OK, 1, 40u, &ev));
    assert(ev.action == P0_GRID_ACT_NONE && st.mode == P0_GRID_MODE_ACTIONS);
    /* MENU returns to BROWSE */
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 45u, &ev));
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_MENU, 1, 50u, &ev));
    assert(st.mode == P0_GRID_MODE_BROWSE);

    /* In BROWSE: DISP on slot #2 directly opens Sample Inspector */
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 55u, &ev));
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_DISP, 1, 60u, &ev));
    assert(ev.action == P0_GRID_ACT_OPEN_INSPECTOR && ev.target_slot == 1);

    /* In BROWSE: Trash on slot #2 opens DEL_CONFIRM; MENU/OK/RIGHT all cancel; 2nd Trash deletes */
    const uint16_t cancel_keys[] = { P0_KEY_OK, P0_KEY_MENU, P0_KEY_DISP, P0_KEY_RIGHT, P0_KEY_UP };
    for (unsigned i = 0u; i < sizeof(cancel_keys) / sizeof(cancel_keys[0]); ++i) {
        assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 100u + i * 20u, &ev));
        assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_DELETE, 1, 105u + i * 20u, &ev));
        assert(st.mode == P0_GRID_MODE_DEL_CONFIRM && ev.action == P0_GRID_ACT_NONE);
        assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 110u + i * 20u, &ev));
        assert(p0_face_grid_handle_key_mask(&st, slots, cancel_keys[i], 1, 115u + i * 20u, &ev));
        assert(st.mode == P0_GRID_MODE_BROWSE && ev.action == P0_GRID_ACT_NONE && st.cursor == 1u);
    }

    /* Render DEL_CONFIRM overlay & verify red (!) icon, #787878 border, and 0 OOB */
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 300u, &ev));
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_DELETE, 1, 310u, &ev));
    assert(st.mode == P0_GRID_MODE_DEL_CONFIRM);
    memset(rgba + P0_GRID_BYTES, 0xA5, 16u);
    p0_face_grid_render_rgba(&st, &vault, slots, 310u, rgba);
    for (unsigned j = 0u; j < 16u; ++j) assert(rgba[P0_GRID_BYTES + j] == 0xA5u);
    /* Border pixel at (90, 107) must be #787878 (120,120,120) */
    const uint8_t *bp = rgba + (107u * P0_GRID_W + 90u) * 4u;
    assert(bp[0] == 120u && bp[1] == 120u && bp[2] == 120u);
    /* Red (!) warning icon bbox (280..320, 123..163) must contain #F04848 pixels */
    unsigned red_px = 0u;
    for (uint32_t yy = 123u; yy <= 163u; ++yy) {
        for (uint32_t xx = 280u; xx <= 320u; ++xx) {
            const uint8_t *rp = rgba + (yy * P0_GRID_W + xx) * 4u;
            if (rp[0] >= 200u && rp[1] <= 90u && rp[2] <= 90u) red_px++;
        }
    }
    assert(red_px >= 60u);

    /* 2nd Trash press confirms & deletes slot #2! */
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 320u, &ev));
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_DELETE, 1, 330u, &ev));
    assert(ev.action == P0_GRID_ACT_DELETE_PERSON && ev.target_slot == 1);
    assert(st.mode == P0_GRID_MODE_BROWSE && st.toast == P0_GRID_TOAST_DELETED);

    /* Empty slot #3 (cursor=2): Trash is ignored */
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 340u, &ev));
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_RIGHT, 1, 350u, &ev));
    assert(st.cursor == 2u);
    assert(p0_face_grid_handle_key_mask(&st, slots, 0u, 1, 360u, &ev));
    assert(p0_face_grid_handle_key_mask(&st, slots, P0_KEY_DELETE, 1, 370u, &ev));
    assert(st.mode == P0_GRID_MODE_BROWSE && ev.action == P0_GRID_ACT_NONE);

    /* 4. Sample Inspector: Trash + legacy DISP compat + empty-slot guard */
    memset(&z8_face_vault_host_ctrl, 0, sizeof(z8_face_vault_host_ctrl));
    memset(&z8_ai_ui_host_state, 0, sizeof(z8_ai_ui_host_state));
    z8_ai_ui_host_state.magic = Z8_AI_UI_STATE_MAGIC;
    z8_ai_ui_host_state.person_count = 1u;
    z8_ai_ui_host_state.persons[0].valid = 1u;
    z8_ai_ui_host_state.persons[0].angle_count = 1u;
    z8_face_vault_ctrl_ensure_init()->vault_ptr_va = (uint64_t)(uintptr_t)&vault;
    z8_face_insp_open(0u);
    uint8_t raw[0x60];
    uint32_t dec[8];
    int32_t reenter = -1;
    uint32_t del_arg = UINT32_MAX;
    memset(raw, 0, sizeof(raw));
    memset(dec, 0, sizeof(dec));
    /* Idle clears nav_prev=0xFFFF */
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    /* Move to empty sample slot 1: Trash & DISP both ignored */
    dec[0] = UINT32_C(0x00000080); /* Right */
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_sel_sample == 1u);
    memset(dec, 0, sizeof(dec));
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    dec[1] = UINT32_C(0x00004000); /* Trash */
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_del_armed == 0u && del_arg == UINT32_MAX);
    assert((dec[1] & UINT32_C(0x00004000)) == 0u);
    /* Move back to occupied sample slot 0 */
    memset(dec, 0, sizeof(dec));
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    dec[0] = UINT32_C(0x00000040); /* Left */
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_sel_sample == 0u);
    /* 1st Trash arms modal (insp_del_armed == 1); MENU cancels without closing inspector! */
    memset(dec, 0, sizeof(dec));
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    raw[0x45u] = 1u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_del_armed == 1u && del_arg == UINT32_MAX);
    raw[0x45u] = 0u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    raw[0x43u] = 1u; /* MENU cancels modal only */
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_insp_is_active() == 1 && z8_face_vault_host_ctrl.insp_del_armed == 0u);
    /* Trash -> DISP also cancels (strict Page 0x5CA behavior when opened via Trash!) */
    raw[0x43u] = 0u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    raw[0x45u] = 1u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_del_armed == 1u);
    raw[0x45u] = 0u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    dec[2] = UINT32_C(0x00100000); /* DISP */
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_del_armed == 0u && del_arg == UINT32_MAX);
    /* Trash -> Trash confirms & deletes sample 0! */
    memset(dec, 0, sizeof(dec));
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    raw[0x45u] = 1u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_del_armed == 1u);
    raw[0x45u] = 0u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    raw[0x45u] = 1u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_del_armed == 0u && del_arg == 0u);
    /* Legacy DISP compat: DISP -> DISP confirms & deletes! */
    raw[0x45u] = 0u;
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    dec[2] = UINT32_C(0x00100000);
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_del_armed == 2u && del_arg == UINT32_MAX);
    memset(dec, 0, sizeof(dec));
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    dec[2] = UINT32_C(0x00100000);
    assert(z8_face_insp_handle_keys(1, raw, dec, &reenter, &del_arg) == 1);
    assert(z8_face_vault_host_ctrl.insp_del_armed == 0u && del_arg == 0u);
    z8_face_insp_close();
}

int main(void) {
    test_album_face_fit();
    test_supplement_pages();
    test_registration_panels();
    test_face_reg_bugfixes_and_batch();
    test_trash_delete_confirm_and_ok_disp_flow();
    test_module_c_enroll_crop_geom_and_gates();
    memset(&z8_nf_host_ctrl, 0, sizeof(z8_nf_host_ctrl));
    memset(&z8_ai_ui_host_state, 0, sizeof(z8_ai_ui_host_state));
    test_cfg_codecs_and_af_styles();
    test_coord_mapper_and_dual_anchor();
    test_gallery_v2_dual_backend_and_conflict();
    test_persistent_fp_hud_and_60x60_badge();
    test_f2_physical_edge_long_press_and_grid_sync();
    printf("test_ai_af_faceprio_host: ALL 5 SUITES PASSED (0 ASan/UBSan issues)\n");
    return 0;
}
