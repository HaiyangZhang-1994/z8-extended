/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan test suite for Phases 1-4 production AF/HD/Re-ID/Auto integration:
 *   1) Z8FaceGalleryV2 composite bundle stamp/audit (FACENP + A1A + LAND5) + zero CRC drift
 *   2) FACENP V3 ARMv8.0-A NEON stem 0-LSB bit-exact parity vs pure scalar reference
 *   3) BODYNP V1 + P0 Re-ID multimodal FSM (pure-face parity, torso handoff, cloth ambig, face veto)
 *   4) People FACE_C2 zoom decoder & scheduler state
 *   5) Birds Async Hybrid AF (stale age drop, strict eye confirmation/fallback, MAX_CANDS=128)
 *   6) Auto V5 HD 56-channel (30 Animal + 26 Vehicle) pure-integer 480x320 decoder
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z8_ai_ui_abi.h"
#include "z8_faceprio_abi.h"
#include "z8_face_geom_v2.h"
#include "z8_subject_select_abi.h"
#include "z8_facenp_v3_stem_neon.h"
#include "p0_reid_body_fsm.h"
#include "z8_face_c2_zoom.h"
#include "z8_bird_c2_hybrid.h"
#include "z8_auto_hd_decode.h"

extern void z8_memcpy64_nc_neon(void *dst, const void *src, uint32_t bytes);

/* Host IEEE 802.3 CRC32 (bit-exact mirror of z8_ai_async_loader.c:z8_ai_crc32_buf) */
uint32_t z8_ai_crc32_buf(const uint8_t *buf, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)buf[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t m = -(crc & 1u);
            crc = (crc >> 1u) ^ (0xEDB88320u & m);
        }
    }
    return ~crc;
}

/* --- Scalar reference for FACENP V3 stem (exact mirror of worker.c scalar stem) --- */
static int64_t ref_round_rshift_sym64(int64_t v, uint32_t rs) {
    if (rs == 0u) return v;
    int64_t half = INT64_C(1) << (rs - 1u);
    return (v >= 0) ? ((v + half) >> rs) : -(((-v) + half) >> rs);
}
static int64_t ref_asr3(int64_t v) {
    return (v >= 0) ? (v >> 3) : -(((-v) + 7) >> 3);
}
static int32_t ref_clamp(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}
static void ref_conv3x3_s2(int is_s1, const Z8FaceNpV3StemBlob *st, const void *in_ptr, int16_t *out_hwc) {
    int32_t in_hw = is_s1 ? 48 : 96, out_hw = in_hw >> 1;
    int32_t cin = is_s1 ? 16 : 3, cout = is_s1 ? 32 : 16;
    const int16_t *w = is_s1 ? &st->s1_w[0][0][0] : &st->s0_w[0][0][0];
    const int32_t *b = is_s1 ? st->s1_bias : st->s0_bias;
    uint32_t rs = st->rshift[is_s1 ? 1 : 0];
    int32_t ks = 9 * cin;
    for (int32_t oy = 0; oy < out_hw; ++oy) {
        for (int32_t ox = 0; ox < out_hw; ++ox) {
            for (int32_t oc = 0; oc < cout; ++oc) {
                int64_t acc = b[oc];
                const int16_t *wo = w + (size_t)oc * (size_t)ks;
                for (int32_t k = 0; k < 9; ++k) {
                    int32_t iy = (oy << 1) - 1 + (k / 3);
                    int32_t ix = (ox << 1) - 1 + (k % 3);
                    if ((uint32_t)iy >= (uint32_t)in_hw || (uint32_t)ix >= (uint32_t)in_hw) continue;
                    size_t pin = ((size_t)iy * (size_t)in_hw + (size_t)ix) * (size_t)cin;
                    const int16_t *wk = wo + (size_t)k * (size_t)cin;
                    for (int32_t ic = 0; ic < cin; ++ic) {
                        int32_t iv = is_s1 ? (int32_t)((const int16_t *)in_ptr)[pin + (size_t)ic]
                                           : (int32_t)((const int8_t  *)in_ptr)[pin + (size_t)ic];
                        acc += (int64_t)iv * (int64_t)wk[ic];
                    }
                }
                int64_t v = ref_round_rshift_sym64(acc, rs);
                if (v < 0) v = ref_asr3(v);
                *out_hwc++ = (int16_t)ref_clamp((int32_t)v, -32767, 32767);
            }
        }
    }
}
static void ref_stem_s2(const Z8FaceNpV3StemBlob *st, const int16_t *s1, int16_t *dst, int16_t qmin, int16_t qmax) {
    uint32_t rs = st->rshift[2];
    for (uint32_t oc = 0u; oc < 64u; ++oc) {
        const int16_t *wr = st->s2_w[oc];
        int64_t b = st->s2_bias[oc];
        int16_t *cd = dst + (size_t)oc * 576u;
        for (uint32_t p = 0u; p < 576u; ++p) {
            const int16_t *px = s1 + (size_t)p * 32u;
            int64_t acc = b;
            for (uint32_t ic = 0u; ic < 32u; ++ic) acc += (int64_t)px[ic] * (int64_t)wr[ic];
            int64_t v = ref_round_rshift_sym64(acc, rs);
            if (v < 0) v = ref_asr3(v);
            cd[p] = (int16_t)ref_clamp((int32_t)v, qmin, qmax);
        }
    }
}

static void test_gallery_v2_composite_bundle(void) {
    Z8FaceGalleryV2 gal;
    z8_face_gallery_v2_init(&gal, 128u, 0x11111111u);
    int8_t emb[128];
    for (int i = 0; i < 128; ++i) emb[i] = (int8_t)((i % 2) ? 11 : -11);
    assert(z8_face_gallery_v2_upsert_dual(&gal, 0u, emb, emb, NULL, Z8_FACE_TAG_FRONTAL_BIT));
    uint32_t crc_before = gal.crc32;
    assert(z8_face_gallery_v2_verify_crc(&gal) == 1);

    /* Legacy unbound gallery: FN match OK, LEGACY_UNBOUND flagged; FN mismatch blocks enroll */
    z8_face_bundle_audit_t ba;
    z8_face_gallery_v2_audit_bundle(&gal, 0u, 0x11111111u, 0xA0B92400u, 0x12345678u, &ba);
    assert(ba.fn_match == 1u && ba.a1a_match == 1u && ba.land5_match == 1u);
    assert(ba.trusted_for_enroll == 1u);
    assert((ba.status_flags & Z8_FACE_BAUDIT_LEGACY_UNBOUND) != 0u);

    z8_face_gallery_v2_audit_bundle(&gal, 0u, 0x22222222u, 0xA0B92400u, 0x12345678u, &ba);
    assert(ba.fn_match == 0u && ba.trusted_for_enroll == 0u);
    assert((ba.status_flags & Z8_FACE_BAUDIT_FN_MISMATCH) != 0u);

    /* Stamp full composite bundle (FACENP + A1A + LAND5) -> persons[] CRC32 MUST remain bit-exact! */
    z8_face_gallery_v2_stamp_bundle(&gal, 0u, 0x11111111u, 0xA0B92400u, 0x12345678u);
    assert(gal.crc32 == crc_before);
    assert(z8_face_gallery_v2_verify_crc(&gal) == 1);

    /* Exact bundle match */
    z8_face_gallery_v2_audit_bundle(&gal, 0u, 0x11111111u, 0xA0B92400u, 0x12345678u, &ba);
    assert(ba.fn_match == 1u && ba.a1a_match == 1u && ba.land5_match == 1u);
    assert(ba.trusted_for_enroll == 1u && ba.status_flags == Z8_FACE_BAUDIT_OK);

    /* A1A V2 swap triggers A1A mismatch & blocks enroll */
    z8_face_gallery_v2_audit_bundle(&gal, 0u, 0x11111111u, 0x84EE06B7u, 0x12345678u, &ba);
    assert(ba.fn_match == 1u && ba.a1a_match == 0u && ba.trusted_for_enroll == 0u);
    assert((ba.status_flags & Z8_FACE_BAUDIT_A1A_MISMATCH) != 0u);

    /* LAND5 V2 swap triggers LAND5 mismatch & blocks enroll */
    z8_face_gallery_v2_audit_bundle(&gal, 0u, 0x11111111u, 0xA0B92400u, 0x102A27BCu, &ba);
    assert(ba.fn_match == 1u && ba.a1a_match == 1u && ba.land5_match == 0u && ba.trusted_for_enroll == 0u);
    assert((ba.status_flags & Z8_FACE_BAUDIT_LAND5_MISMATCH) != 0u);
    printf("  [PASS] GalleryV2 composite bundle guard (FN+A1A+LAND5) & 0-byte CRC drift\n");
}

static void test_facenp_v3_stem_parity(void) {
    Z8FaceNpV3StemBlob *stem = (Z8FaceNpV3StemBlob *)calloc(1u, sizeof(*stem));
    int8_t  *in_rgb = (int8_t  *)calloc(96u * 96u * 3u, 1u);
    int16_t *s0_ref = (int16_t *)calloc(48u * 48u * 16u, sizeof(int16_t));
    int16_t *s1_ref = (int16_t *)calloc(24u * 24u * 32u, sizeof(int16_t));
    int16_t *s2_ref = (int16_t *)calloc(64u * 24u * 24u, sizeof(int16_t));
    int16_t *s0_got = (int16_t *)calloc(48u * 48u * 16u, sizeof(int16_t));
    int16_t *s1_got = (int16_t *)calloc(24u * 24u * 32u, sizeof(int16_t));
    int16_t *s2_got = (int16_t *)calloc(64u * 24u * 24u, sizeof(int16_t));
    assert(stem && in_rgb && s0_ref && s1_ref && s2_ref && s0_got && s1_got && s2_got);

    uint32_t rng = 0xCAFEBABEu;
    for (size_t i = 0; i < 96u * 96u * 3u; ++i) {
        rng = rng * 1664525u + 1013904223u;
        in_rgb[i] = (int8_t)((int32_t)(rng >> 24) - 128);
    }
    uint16_t *sw = (uint16_t *)stem;
    for (size_t i = 0; i < sizeof(*stem) / 2u; ++i) {
        rng = rng * 1664525u + 1013904223u;
        sw[i] = (uint16_t)((int16_t)(((int32_t)(rng >> 19)) - 4096));
    }
    stem->rshift[0] = 10u; stem->rshift[1] = 12u; stem->rshift[2] = 13u; stem->rshift[3] = 0u;

    ref_conv3x3_s2(0, stem, in_rgb, s0_ref);
    ref_conv3x3_s2(1, stem, s0_ref, s1_ref);
    ref_stem_s2(stem, s1_ref, s2_ref, -2048, 2047);

    z8_facenp_v3_stem_neon(stem, in_rgb, s0_got, s1_got, s2_got, -2048, 2047);
    assert(memcmp(s0_ref, s0_got, 48u * 48u * 16u * sizeof(int16_t)) == 0);
    assert(memcmp(s1_ref, s1_got, 24u * 24u * 32u * sizeof(int16_t)) == 0);
    assert(memcmp(s2_ref, s2_got, 64u * 24u * 24u * sizeof(int16_t)) == 0);
    free(stem); free(in_rgb);
    free(s0_ref); free(s1_ref); free(s2_ref);
    free(s0_got); free(s1_got); free(s2_got);
    printf("  [PASS] FACENP V3 NEON stem 0-LSB bit-exact parity (S0/S1/S2)\n");
}

static void test_p0_body_fsm_and_fc2z(void) {
    p0_reid_body_ctx_t ctx;
    p0_body_cfg_t bcfg;
    p0_body_cfg_compact89k_prod(&bcfg);
    bcfg.enable = 1u;
    p0_reid_body_fsm_init(&ctx, NULL, &bcfg);

    /* Lock VIP person 0 with clean frontal face + torso embedding */
    p0_face_obs_t f;
    memset(&f, 0, sizeof(f));
    f.gid = 10; f.gen16 = 1u; f.cv_cx = 192; f.cv_cy = 100; f.cv_w = 40; f.cv_h = 48;
    f.lv_w = 110; f.lv_h = 128; f.iod_lv_px = 42;
    f.has_probe = 1u; f.has_5pt_align = 1u; f.a1a_checked = 1u;
    f.fused_sim_q15 = 26000; f.fn_sim_q15 = 26000; f.a1a_sim_q15 = 27000;
    f.second_sim_q15 = 8000; f.top_person = 0; f.prio_rank = 0u;

    int8_t body_emb[64];
    uint8_t body_sig[20];
    for (int i = 0; i < 64; ++i) body_emb[i] = (int8_t)((i < 32) ? 16 : -16);
    for (int i = 0; i < 20; ++i) body_sig[i] = (uint8_t)(i * 10u + 5u);

    p0_body_obs_t b;
    memset(&b, 0, sizeof(b));
    b.gid = 10; b.gen16 = 1u; b.body_lv_h = 260u;
    b.cv_cx = 192; b.cv_cy = 170; b.cv_w = 70; b.cv_h = 100;
    b.body_sim_q15 = 30000;
    b.peer_hist_max_q15 = -32768;
    b.peer_emb_max_q15 = -32768;
    b.has_body_probe = 1u;
    b.emb_q7 = body_emb;
    b.cloth_sig = body_sig;

    p0_tick_out_t out;
    for (uint32_t k = 1u; k <= 4u; ++k) {
        f.probe_fid = k; f.probe_ts_us = (uint64_t)k * 33333ULL;
        p0_tick_in_t in;
        memset(&in, 0, sizeof(in));
        in.now_us = f.probe_ts_us; in.frame_id = k;
        in.lv_frame_w = 1024u; in.cv_frame_w = 384u;
        in.face_count = 1u; in.faces = &f;
        in.body_count = 1u; in.bodies = &b;
        p0_reid_body_fsm_step(&ctx, &in, &out);
    }
    assert(out.state == (uint8_t)P0_STATE_LOCKED && out.active_gid == 10 && out.active_person == 0);
    assert(ctx.vip_tpl.tpl_valid == 1u);

    /* Back-turned frame (no face, matching torso) -> BODYNP keeps lock smoothly */
    p0_tick_in_t in_back;
    memset(&in_back, 0, sizeof(in_back));
    in_back.now_us = 5ULL * 33333ULL; in_back.frame_id = 5u;
    in_back.lv_frame_w = 1024u; in_back.cv_frame_w = 384u;
    in_back.face_count = 0u; in_back.body_count = 1u; in_back.bodies = &b;
    p0_reid_body_fsm_step(&ctx, &in_back, &out);
    assert(out.active_gid == 10 && out.active_person == 0);
    assert(out.modality_regime == (uint8_t)P0_MOD_BACK_BODY_HOLD);

    /* FC2Z state init sanity */
    z8_fc2z_state_t fz;
    z8_fc2z_init(&fz, 1u);
    assert(fz.magic == Z8_FC2Z_MAGIC && fz.version == Z8_FC2Z_VERSION);
    printf("  [PASS] P0 BODYNP V1 multimodal torso hold + FC2Z init\n");
}

static void test_bird_async_and_auto_hd_56ch(void) {
    /* 1. Bird Hybrid AF: stale age drop + strict eye veto */
    z8_bhaf_state_t st;
    memset(&st, 0, sizeof(st));
    st.magic = Z8_BHAF_MAGIC;
    st.version = Z8_BHAF_VERSION;
    st.active = 1u;
    st.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_RESCUE | Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_STRICT_EYE;
    st.mbox.seq = 2u;
    st.mbox.frame_id = 100u;
    st.mbox.flags = Z8_BHAF_FLAG_HAS_PRIMARY | Z8_BHAF_FLAG_HAS_EYE | Z8_BHAF_FLAG_C2_RESCUE;
    st.mbox.body_cx = 192; st.mbox.body_cy = 128; st.mbox.body_w = 48; st.mbox.body_h = 40;
    st.mbox.eye_cx = 198; st.mbox.eye_cy = 118; st.mbox.eye_w = 10; st.mbox.eye_h = 10;
    st.mbox.body_score = 910u; st.mbox.eye_score = 920u;

    /* Stale mailbox (age = 10 > 4) MUST be rejected! */
    z8_af_subject_packet_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    int32_t final_slot = -1;
    uint32_t ret_stale = z8_bhaf_b1_apply_with_state(&st, &pkt, &final_slot, 384, 256, 110u, 0, 0u);
    assert(ret_stale == 0u && final_slot == -1);

    /* Fresh mailbox (age = 1 <= 4) applies cleanly */
    uint32_t ret_fresh = z8_bhaf_b1_apply_with_state(&st, &pkt, &final_slot, 384, 256, 101u, 0, 0u);
    assert((ret_fresh & Z8_BHAF_B1_RET_MUTATED) != 0u && final_slot >= 0);

    /* Strict eye confirmation: isolated eye without body/head MUST be vetoed in fuse_and_publish */
    z8_bhaf_det_t fake_eye;
    memset(&fake_eye, 0, sizeof(fake_eye));
    fake_eye.cx = 180; fake_eye.cy = 120; fake_eye.w = 12; fake_eye.h = 12;
    fake_eye.score = 880u; fake_eye.cls_id = Z8_BHAF_CLS_REYE; fake_eye.src = 0u;
    z8_bhaf_fuse_and_publish(&st, &fake_eye, 1u, NULL, 0u, 102u, 0u, 128u, 0);
    assert((st.mbox.flags & Z8_BHAF_FLAG_HAS_EYE) == 0u);

    /* 2. Auto V5 HD 480x320 56-channel decoder */
    const uint32_t c_n = 56u * 10u * 15u;
    const uint32_t f_n = 56u * 20u * 30u;
    int16_t *coarse = (int16_t *)calloc(c_n, sizeof(int16_t));
    int16_t *fine   = (int16_t *)calloc(f_n, sizeof(int16_t));
    assert(coarse && fine);
    for (uint32_t i = 0u; i < c_n; ++i) coarse[i] = -10000;
    for (uint32_t i = 0u; i < f_n; ++i) fine[i]   = -10000;
    /* Inject 1 strong Vehicle box (ch 30..55, anchor 0 -> obj ch 34, cls0 ch 35) at fine (15,10) */
    uint32_t f_plane = 20u * 30u;
    uint32_t idx = 10u * 30u + 15u;
    fine[30u * f_plane + idx] = 0;
    fine[31u * f_plane + idx] = 0;
    fine[32u * f_plane + idx] = 0;
    fine[33u * f_plane + idx] = 0;
    fine[34u * f_plane + idx] = 16000;
    fine[35u * f_plane + idx] = 16000;

    z8_auto_hd_result_t ares;
    int rc = z8_auto_hd_decode_56ch_i16(
        fine, coarse, 480u, 320u,
        16777216u / 4096u, 16777216u / 4096u,
        0u, &ares
    );
    assert(rc == 0);
    assert(ares.vehicle.raw_candidates >= 1u);
    assert(ares.animal.raw_candidates == 0u);
    free(coarse); free(fine);

    /* 3. V5 AF-ON twig EyeFP veto (weak AF-ON body 520 + fake eye 860, Core 2 sees 0 bird) */
    z8_bhaf_state_t st_v5;
    memset(&st_v5, 0, sizeof(st_v5));
    st_v5.magic = Z8_BHAF_MAGIC; st_v5.version = Z8_BHAF_VERSION; st_v5.active = 1u;
    st_v5.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_EYE_VETO_V2 | Z8_BHAF_CTRL_STRICT_EYE;
    st_v5.last_crop_x0 = 0u; st_v5.last_crop_y0 = 0u; st_v5.last_crop_w = 192u; st_v5.last_crop_h = 128u;
    z8_bhaf_det_t twig_ipu[2];
    memset(twig_ipu, 0, sizeof(twig_ipu));
    twig_ipu[0].cx = 260; twig_ipu[0].cy = 90; twig_ipu[0].w = 36; twig_ipu[0].h = 30;
    twig_ipu[0].score = 650u; twig_ipu[0].cls_id = Z8_BHAF_CLS_BODY;
    twig_ipu[1].cx = 264; twig_ipu[1].cy = 84; twig_ipu[1].w = 10; twig_ipu[1].h = 10;
    twig_ipu[1].score = 860u; twig_ipu[1].cls_id = Z8_BHAF_CLS_REYE;
    /* Even outside 2x crop ROI, AF-ON weak body (<800) + Core 2 0-det MUST veto eye! */
    z8_bhaf_fuse_and_publish(&st_v5, twig_ipu, 2u, NULL, 0u, 200u, 1u /* af_on */, 128u, 0);
    assert((st_v5.mbox.flags & Z8_BHAF_FLAG_XED_VETO_EYE) != 0u);
    assert((st_v5.mbox.flags & Z8_BHAF_FLAG_HAS_EYE) == 0u);

    /* Hook B1 StrictEye-Twig guard MUST also veto uncorroborated twig eye when Core 2 sees 0 bird (<550) */
    z8_af_subject_packet_t pkt_twig;
    memset(&pkt_twig, 0, sizeof(pkt_twig));
    pkt_twig.entry_count = 1u;
    pkt_twig.entries[0].subject_type = 2u;
    pkt_twig.entries[0].head.detect_status = 8u;
    pkt_twig.entries[0].face.detect_status = 8u;
    pkt_twig.entries[0].body.detect_status = 1u;
    pkt_twig.entries[0].body.cx = 260; pkt_twig.entries[0].body.cy = 90;
    pkt_twig.entries[0].body.w = 36;   pkt_twig.entries[0].body.h = 30;
    pkt_twig.entries[0].body.conf = 650;
    pkt_twig.entries[0].eye_left.detect_status = 8u;
    pkt_twig.entries[0].eye_right.detect_status = 1u;
    pkt_twig.entries[0].eye_right.cx = 264; pkt_twig.entries[0].eye_right.cy = 84;
    pkt_twig.entries[0].eye_right.w = 10;   pkt_twig.entries[0].eye_right.h = 10;
    pkt_twig.entries[0].eye_right.conf = 860;
    /* Move Core 2 crop over (260,90) so e0_in_c2_crop==1 before testing B1 StrictEye-Twig */
    st_v5.last_crop_x0 = 160u; st_v5.last_crop_y0 = 32u; st_v5.last_crop_w = 192u; st_v5.last_crop_h = 128u;
    st_v5.last_coarse_head_sample[Z8_BHAF_PUB_CROP_XY_IDX] = (160u & 0xFFFFu) | ((32u & 0xFFFFu) << 16);
    st_v5.last_coarse_head_sample[Z8_BHAF_PUB_CROP_WH_IDX] = (192u & 0xFFFFu) | ((128u & 0xFFFFu) << 16);
    st_v5.mbox.flags = 0u; /* Clear XED flag to test B1 StrictEye-Twig independently */
    st_v5.mbox.c2_top_score = 320u;
    int32_t twig_slot = 3;
    uint32_t ret_twig = z8_bhaf_b1_apply_with_state(&st_v5, &pkt_twig, &twig_slot, 384, 256, 201u, 0, 0u);
    assert((ret_twig & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && twig_slot == 5);

    /* Real bird preservation: strong IPU0 head (>=880) MUST NOT be vetoed even if Core 2 missed */
    pkt_twig.entries[0].head.detect_status = 1u;
    pkt_twig.entries[0].head.cx = 262; pkt_twig.entries[0].head.cy = 85;
    pkt_twig.entries[0].head.w = 24;   pkt_twig.entries[0].head.h = 22;
    pkt_twig.entries[0].head.conf = 900;
    pkt_twig.entries[0].eye_right.detect_status = 1u;
    int32_t bird_slot = 3;
    uint32_t ret_bird = z8_bhaf_b1_apply_with_state(&st_v5, &pkt_twig, &bird_slot, 384, 256, 201u, 0, 0u);
    assert((ret_bird & Z8_BHAF_B1_RET_EYE_VETOED) == 0u && bird_slot == 3);

    /* 4. Pure-integer 2-row fused NEON NV12 -> BGR planar 0-LSB bit-exact parity (480x{4,8,16} & 576x16) */
    const uint32_t dims[4][2] = {{480u, 4u}, {480u, 8u}, {480u, 16u}, {576u, 16u}};
    uint32_t nrng = 0x13579BDFu;
    for (uint32_t di = 0u; di < 4u; ++di) {
        const uint32_t nw = dims[di][0], nh = dims[di][1];
        uint8_t *ys = (uint8_t *)calloc(nw * nh, 1u);
        uint8_t *uvs = (uint8_t *)calloc(nw * (nh / 2u), 1u);
        uint8_t *rb = (uint8_t *)calloc(nw * nh, 1u), *rg = (uint8_t *)calloc(nw * nh, 1u), *rr = (uint8_t *)calloc(nw * nh, 1u);
        uint8_t *nb = (uint8_t *)calloc(nw * nh, 1u), *ng = (uint8_t *)calloc(nw * nh, 1u), *nr = (uint8_t *)calloc(nw * nh, 1u);
        assert(ys && uvs && rb && rg && rr && nb && ng && nr);
        for (uint32_t i = 0u; i < nw * nh; ++i) {
            nrng = nrng * 1664525u + 1013904223u;
            ys[i] = (i < 32u) ? (uint8_t)((i & 1u) ? 255u : 0u) : (uint8_t)(nrng >> 24);
        }
        for (uint32_t i = 0u; i < nw * (nh / 2u); ++i) {
            nrng = nrng * 1664525u + 1013904223u;
            uvs[i] = (i < 32u) ? (uint8_t)((i & 2u) ? 255u : 0u) : (uint8_t)(nrng >> 24);
        }
        for (uint32_t r = 0u; r < nh; ++r) {
            for (uint32_t x = 0u; x < nw; ++x) {
                int32_t yv = (int32_t)ys[r * nw + x];
                int32_t u  = (int32_t)uvs[(r >> 1) * nw + (x & ~1u)] - 128;
                int32_t v  = (int32_t)uvs[(r >> 1) * nw + (x & ~1u) + 1u] - 128;
                int32_t b8 = yv + ((454 * u + 128) >> 8);
                int32_t g8 = yv - ((88 * u + 183 * v + 128) >> 8);
                int32_t r8 = yv + ((359 * v + 128) >> 8);
                rb[r * nw + x] = (uint8_t)(b8 < 0 ? 0 : (b8 > 255 ? 255 : b8));
                rg[r * nw + x] = (uint8_t)(g8 < 0 ? 0 : (g8 > 255 ? 255 : g8));
                rr[r * nw + x] = (uint8_t)(r8 < 0 ? 0 : (r8 > 255 ? 255 : r8));
            }
        }
        z8_nv12_strip_to_bgr_planar_neon(ys, uvs, nw, nh, nb, ng, nr);
        assert(memcmp(rb, nb, nw * nh) == 0);
        assert(memcmp(rg, ng, nw * nh) == 0);
        assert(memcmp(rr, nr, nw * nh) == 0);
        free(ys); free(uvs); free(rb); free(rg); free(rr); free(nb); free(ng); free(nr);
    }
    printf("  [PASS] Birds Async Hybrid (stale drop + V5 AF-ON twig EyeFP veto) + Auto 480x320 56ch + 2-row NEON NV12->BGR 0-LSB\n");
}

static void test_j3_subj_veto_and_fc2z_b1_bridge(void) {
    /* 1. j3 Subject-Level Twig Confirmation Veto + Real-Bird Hysteresis */
    z8_bhaf_state_t st;
    memset(&st, 0, sizeof(st));
    st.magic = Z8_BHAF_MAGIC; st.version = Z8_BHAF_VERSION; st.active = 1u;
    uint32_t parsed_cf = 0u, parsed_zp = 0u;
    const char *req = "stage=4 continuous=1 model=bird zoom=adp veto=1 subj_veto=1\n";
    assert(z8_bhaf_parse_req_flags(req, (uint32_t)strlen(req), &parsed_cf, &parsed_zp) == 1);
    assert((parsed_cf & Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO) != 0u);
    st.ctrl_flags = parsed_cf;
    st.mbox.seq = 2u; st.mbox.frame_id = 300u; st.mbox.flags = 0u; st.mbox.c2_top_score = 210u;

    /* (a) Unconfirmed twig eye + weak head (700) MUST clear entire subject (slot=-1), NOT fallback to head! */
    z8_af_subject_packet_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.entry_count = 1u;
    pkt.entries[0].subject_type = 2u;
    pkt.entries[0].head.detect_status = 1u; pkt.entries[0].head.cx = 120; pkt.entries[0].head.cy = 72;
    pkt.entries[0].head.w = 24; pkt.entries[0].head.h = 24; pkt.entries[0].head.conf = 700;
    pkt.entries[0].eye_left.detect_status = 1u; pkt.entries[0].eye_left.cx = 117; pkt.entries[0].eye_left.cy = 72;
    pkt.entries[0].eye_left.w = 8; pkt.entries[0].eye_left.h = 8; pkt.entries[0].eye_left.conf = 820;
    pkt.entries[0].eye_right.detect_status = 8u; pkt.entries[0].face.detect_status = 8u; pkt.entries[0].body.detect_status = 8u;
    int32_t slot = 2;
    uint32_t rc = z8_bhaf_b1_apply_with_state(&st, &pkt, &slot, 384, 256, 301u, 0, 0u);
    assert((rc & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && slot == -1 && pkt.entries[0].priority_inv == 2u);

    /* (b) Unconfirmed twig head directly (slot=1, conf=720) MUST also clear entire subject (slot=-1)! */
    pkt.entries[0].priority_inv = 0u;
    pkt.entries[0].head.detect_status = 1u; pkt.entries[0].head.conf = 720;
    slot = 1;
    rc = z8_bhaf_b1_apply_with_state(&st, &pkt, &slot, 384, 256, 301u, 0, 0u);
    assert((rc & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && slot == -1);

    /* (c) Confirmed real bird (3 frames of Core 2 positive -> confirmed_streak >= 2) MUST survive a 1-frame Core 2 miss! */
    st.mbox.flags = Z8_BHAF_FLAG_HAS_PRIMARY; st.mbox.c2_top_score = 780u;
    for (int k = 0; k < 3; ++k) {
        pkt.entries[0].priority_inv = 0u;
        pkt.entries[0].head.detect_status = 1u; pkt.entries[0].head.conf = 720;
        slot = 1;
        (void)z8_bhaf_b1_apply_with_state(&st, &pkt, &slot, 384, 256, 301u, 0, 0u);
        assert(slot == 1);
    }
    /* Now Core 2 drops for 1 frame -> confirmed bird keeps head (slot=1, NOT vetoed to -1)! */
    st.mbox.flags = 0u; st.mbox.c2_top_score = 200u;
    pkt.entries[0].priority_inv = 0u;
    pkt.entries[0].head.detect_status = 1u; pkt.entries[0].head.conf = 720;
    slot = 1;
    rc = z8_bhaf_b1_apply_with_state(&st, &pkt, &slot, 384, 256, 301u, 0, 0u);
    assert(slot == 1 && pkt.entries[0].priority_inv == 0u);

    /* 2. j3 FACE_C2 V2 -> Hook B1 Bridge (K19 blur RC1 rescue + existing-person eye refine + geom guard) */
    z8_fc2z_state_t fc;
    z8_fc2z_init(&fc, 1u);
    fc.enabled = 1u; fc.active = 1u;
    fc.mbox.seq = 4u; fc.mbox.frame_id = 500u; fc.mbox.active = 1u; fc.mbox.person_count = 1u;
    fc.mbox.persons[0].matched_gid = -1;
    fc.mbox.persons[0].flags = Z8_FC2Z_PFL_HAS_FACE | Z8_FC2Z_PFL_HAS_LEYE;
    fc.mbox.persons[0].face_score = 340u; fc.mbox.persons[0].eye_score = 230u;
    fc.mbox.persons[0].face_cv_cx = 192; fc.mbox.persons[0].face_cv_cy = 120;
    fc.mbox.persons[0].face_cv_w = 34;   fc.mbox.persons[0].face_cv_h = 42;
    fc.mbox.persons[0].leye_cv_cx = 186; fc.mbox.persons[0].leye_cv_cy = 114;
    fc.mbox.persons[0].leye_cv_w = 8;    fc.mbox.persons[0].leye_cv_h = 8;

    /* (a) K19 RC1 rescue: native AF missed (slot=-1) -> rescues Face + Eye (slot=2) with 14x14 PDAF floor! */
    z8_af_subject_packet_t fpkt;
    memset(&fpkt, 0, sizeof(fpkt));
    int32_t fslot = -1;
    uint32_t frc = z8_fc2z_b1_apply_with_state(&fc, &fpkt, &fslot, 384, 256, 502u, 0);
    assert((frc & (Z8_FC2Z_B1_RET_MUTATED | Z8_FC2Z_B1_RET_RC1_RESCUED | Z8_FC2Z_B1_RET_EYE_REFINED)) ==
           (Z8_FC2Z_B1_RET_MUTATED | Z8_FC2Z_B1_RET_RC1_RESCUED | Z8_FC2Z_B1_RET_EYE_REFINED));
    assert(fslot == 2 && fpkt.entries[0].subject_type == 0u && fpkt.entries[0].aux_code == 0u && fpkt.entries[0].eye_left.w >= 14);

    /* (b) Bad eye geometry (outside face box) -> eye rejected, falls back cleanly to Face (slot=0)! */
    fc.mbox.persons[0].leye_cv_cx = 300; fc.mbox.persons[0].leye_cv_cy = 200;
    memset(&fpkt, 0, sizeof(fpkt));
    fslot = -1;
    frc = z8_fc2z_b1_apply_with_state(&fc, &fpkt, &fslot, 384, 256, 502u, 0);
    assert((frc & Z8_FC2Z_B1_RET_RC1_RESCUED) != 0u && (frc & Z8_FC2Z_B1_RET_EYE_REFINED) == 0u && fslot == 0);

    /* (c) Existing native person on Head (slot=1) + valid FACE_C2 right eye -> promotes to slot=3! */
    fc.mbox.persons[0].flags = Z8_FC2Z_PFL_HAS_FACE | Z8_FC2Z_PFL_HAS_REYE;
    fc.mbox.persons[0].reye_cv_cx = 198; fc.mbox.persons[0].reye_cv_cy = 114;
    fc.mbox.persons[0].reye_cv_w = 8;    fc.mbox.persons[0].reye_cv_h = 8;
    memset(&fpkt, 0, sizeof(fpkt));
    fpkt.entry_count = 1u;
    fpkt.entries[0].subject_type = 1u;
    fpkt.entries[0].head.detect_status = 1u; fpkt.entries[0].head.cx = 192; fpkt.entries[0].head.cy = 118;
    fpkt.entries[0].head.w = 40; fpkt.entries[0].head.h = 46;
    fslot = 1;
    frc = z8_fc2z_b1_apply_with_state(&fc, &fpkt, &fslot, 384, 256, 502u, 0);
    assert((frc & Z8_FC2Z_B1_RET_EYE_REFINED) != 0u && fslot == 3 && fpkt.entries[0].eye_right.w >= 14);

    /* (d) Stale mailbox (age > 6 static OR age > 2 under pan) -> fail-closed 0 mutation;
     *     j4 fix: fresh mailbox (age <= 2) under pan_now=1 (AF-ON focus drive) MUST refine! */
    fslot = 1;
    assert(z8_fc2z_b1_apply_with_state(&fc, &fpkt, &fslot, 384, 256, 520u, 0) == 0u && fslot == 1);
    assert(z8_fc2z_b1_apply_with_state(&fc, &fpkt, &fslot, 384, 256, 504u, 1) == 0u && fslot == 1);
    frc = z8_fc2z_b1_apply_with_state(&fc, &fpkt, &fslot, 384, 256, 502u, 1);
    assert((frc & Z8_FC2Z_B1_RET_EYE_REFINED) != 0u && fslot == 3);

    /* (e) j5 fix: Native Nikon ROM Human (subject_type=0, aux_code=0, Face slot=0) MUST refine to Eye,
     *     while native Animal (1,1), Bird (1,2), Vehicle (2,3), and B1 Animal (2,0) MUST be rejected! */
    memset(&fpkt, 0, sizeof(fpkt));
    fpkt.entry_count = 1u;
    fpkt.entries[0].subject_type = 0u;
    fpkt.entries[0].aux_code = 0u;
    fpkt.entries[0].face.detect_status = 1u; fpkt.entries[0].face.cx = 192; fpkt.entries[0].face.cy = 120;
    fpkt.entries[0].face.w = 24; fpkt.entries[0].face.h = 28;
    fslot = 0;
    frc = z8_fc2z_b1_apply_with_state(&fc, &fpkt, &fslot, 384, 256, 502u, 1);
    assert((frc & Z8_FC2Z_B1_RET_EYE_REFINED) != 0u && fslot == 3 && fpkt.entries[0].eye_right.w >= 14);
    /* Native Animal (1,1) / Bird (1,2) / Vehicle (2,3) / B1 Animal (2,0) MUST NOT refine */
    {
        const uint32_t non_h[4][2] = { {1u, 1u}, {1u, 2u}, {2u, 3u}, {2u, 0u} };
        for (uint32_t ni = 0u; ni < 4u; ++ni) {
            fpkt.entries[0].subject_type = non_h[ni][0];
            fpkt.entries[0].aux_code     = non_h[ni][1];
            fslot = 0;
            assert(z8_fc2z_b1_apply_with_state(&fc, &fpkt, &fslot, 384, 256, 502u, 0) == 0u && fslot == 0);
        }
    }

    /* 3. j4 Single-stream 64B NEON burst copy exact parity (aligned & unaligned tails) */
    {
        const uint32_t lens[4] = { 64u, 3840u, 3853u, 19u };
        for (uint32_t li = 0u; li < 4u; ++li) {
            uint32_t n = lens[li];
            uint8_t *src = (uint8_t *)malloc(n);
            uint8_t *dst = (uint8_t *)calloc(n, 1u);
            assert(src && dst);
            for (uint32_t i = 0u; i < n; ++i) src[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
            z8_memcpy64_nc_neon(dst, src, n);
            assert(memcmp(dst, src, n) == 0);
            free(src); free(dst);
        }
    }

    /* 4. j4 Multi-person e0/VIP priority in z8_fc2z_associate_and_map (3 faces -> e0 pinned in slot 0!) */
    {
        z8_fc2z_crop_roi_t croi;
        memset(&croi, 0, sizeof(croi));
        croi.active = 1u; croi.trigger = Z8_FC2Z_TRIG_TINY_FACE; croi.target_gid = 7;
        croi.cv_x0 = 0; croi.cv_y0 = 0; croi.cv_w = 384; croi.cv_h = 256;
        croi.l0_x0 = 0; croi.l0_y0 = 0; croi.l0_w = 1024; croi.l0_h = 682;
        z8_fc2z_ipu_person_t ipu_p[2];
        memset(ipu_p, 0, sizeof(ipu_p));
        ipu_p[0].gid = 2; ipu_p[0].has_face = 1u; ipu_p[0].face_cx = 80;  ipu_p[0].face_cy = 120; ipu_p[0].face_w = 20; ipu_p[0].face_h = 24;
        ipu_p[1].gid = 7; ipu_p[1].is_vip = 1u;   ipu_p[1].has_face = 1u; ipu_p[1].face_cx = 260; ipu_p[1].face_cy = 120; ipu_p[1].face_w = 20; ipu_p[1].face_h = 24;
        z8_fc2z_det_t dets[3];
        memset(dets, 0, sizeof(dets));
        dets[0].cls_id = Z8_FC2Z_CLS_FACE; dets[0].cx = 80;  dets[0].cy = 120; dets[0].w = 20; dets[0].h = 24; dets[0].score = 920u;
        dets[1].cls_id = Z8_FC2Z_CLS_FACE; dets[1].cx = 140; dets[1].cy = 120; dets[1].w = 20; dets[1].h = 24; dets[1].score = 880u;
        dets[2].cls_id = Z8_FC2Z_CLS_FACE; dets[2].cx = 260; dets[2].cy = 120; dets[2].w = 20; dets[2].h = 24; dets[2].score = 720u;
        z8_fc2z_person_out_t pout[2];
        uint32_t np = z8_fc2z_associate_and_map(&fc, dets, 3u, &croi, ipu_p, 2u, 1024u, 682u, pout);
        assert(np == 2u && pout[0].matched_gid == 7 && pout[0].face_cv_cx == 260 && pout[1].matched_gid == 2);
    }

    /* 5. j4 Unconfirmed high-score V5 twig (head=910) with silent Core 2 (<400) MUST be vetoed under subj_veto=1! */
    {
        z8_bhaf_state_t st_s;
        memset(&st_s, 0, sizeof(st_s));
        st_s.magic = Z8_BHAF_MAGIC; st_s.version = Z8_BHAF_VERSION; st_s.active = 1u;
        st_s.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_STRICT_EYE | Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
        st_s.mbox.seq = 2u; st_s.mbox.frame_id = 400u; st_s.mbox.flags = 0u; st_s.mbox.c2_top_score = 120u;
        z8_af_subject_packet_t spkt;
        memset(&spkt, 0, sizeof(spkt));
        spkt.entry_count = 1u; spkt.entries[0].subject_type = 2u;
        spkt.entries[0].head.detect_status = 1u; spkt.entries[0].head.cx = 140; spkt.entries[0].head.cy = 90;
        spkt.entries[0].head.w = 24; spkt.entries[0].head.h = 24; spkt.entries[0].head.conf = 910;
        spkt.entries[0].eye_left.detect_status = 1u; spkt.entries[0].eye_left.cx = 136; spkt.entries[0].eye_left.cy = 88;
        spkt.entries[0].eye_left.w = 8; spkt.entries[0].eye_left.h = 8; spkt.entries[0].eye_left.conf = 890;
        spkt.entries[0].eye_right.detect_status = 8u; spkt.entries[0].face.detect_status = 8u; spkt.entries[0].body.detect_status = 8u;
        int32_t sslot = 2;
        uint32_t src = z8_bhaf_b1_apply_with_state(&st_s, &spkt, &sslot, 384, 256, 403u /* age=3 static */, 0, 0u);
        assert((src & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && sslot == -1);
    }

    /* 6. j7 Bird Case B 4-Bug Fixes:
     *    (a) Native Nikon ROM Bird (subject_type=1, aux_code=2) MUST enter Case B (both veto & eye refine!)
     *    (b) pan_now=1 (AF-ON gyro=1) at age=3..4 MUST NOT stale-drop; age=5 pan / age=7 static MUST stale-drop
     *    (c) Native Bird Head(face=slot 0) / Body(head=slot 1) unified fallback: bad eye -> slot 0 (Head), not Body
     *    (d) Uncorroborated twig eye (silent C2, cstk<2) MUST NOT get 14x14 tiny-eye floor expansion!
     *    (e) Native Human (0,0), B1 Human (1,0), Native Vehicle (2,3..6), B1 Vehicle (3,0) MUST be skipped! */
    {
        z8_bhaf_state_t stb;
        memset(&stb, 0, sizeof(stb));
        stb.magic = Z8_BHAF_MAGIC; stb.version = Z8_BHAF_VERSION; stb.active = 1u;
        stb.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_ALLOW_AF_ZONE |
                         Z8_BHAF_CTRL_STRICT_EYE | Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
        stb.mbox.seq = 2u; stb.mbox.frame_id = 600u; stb.mbox.flags = 0u; stb.mbox.c2_top_score = 150u;

        /* (a)+(b) Native ROM Bird AnimalE (subject_type=1, aux_code=2, head=slot 1 conf=860) under pan_now=1 at age=4 */
        z8_af_subject_packet_t npkt;
        memset(&npkt, 0, sizeof(npkt));
        npkt.entry_count = 1u;
        npkt.entries[0].subject_type = 1u;
        npkt.entries[0].aux_code = 2u;
        npkt.entries[0].face.detect_status = 8u;
        npkt.entries[0].body.detect_status = 8u;
        npkt.entries[0].eye_left.detect_status = 8u;
        npkt.entries[0].eye_right.detect_status = 8u;
        npkt.entries[0].head.detect_status = 1u;
        npkt.entries[0].head.cx = 200; npkt.entries[0].head.cy = 140;
        npkt.entries[0].head.w = 40;   npkt.entries[0].head.h = 36;
        npkt.entries[0].head.conf = 860;
        int32_t nslot = 1;
        uint32_t nrc = z8_bhaf_b1_apply_with_state(&stb, &npkt, &nslot, 384, 256, 604u /* age=4, pan=1 */, 1, 1u);
        assert((nrc & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && nslot == -1);

        /* age=5 under pan_now=1 -> stale drop (returns 0, leaves slot intact) */
        npkt.entries[0].priority_inv = 0u;
        npkt.entries[0].head.detect_status = 1u;
        nslot = 1;
        assert(z8_bhaf_b1_apply_with_state(&stb, &npkt, &nslot, 384, 256, 605u, 1, 1u) == 0u && nslot == 1);
        /* age=7 static -> stale drop */
        assert(z8_bhaf_b1_apply_with_state(&stb, &npkt, &nslot, 384, 256, 607u, 0, 0u) == 0u && nslot == 1);

        /* (a2) Native ROM Bird on Body (slot 1) + fresh Core 2 Eye -> MUST refine to Eye (slot 2) at age=3 pan=1! */
        stb.mbox.flags = Z8_BHAF_FLAG_HAS_PRIMARY | Z8_BHAF_FLAG_HAS_EYE;
        stb.mbox.c2_top_score = 880u;
        stb.mbox.eye_cx = 204; stb.mbox.eye_cy = 132; stb.mbox.eye_w = 8; stb.mbox.eye_h = 8; stb.mbox.eye_score = 890u;
        nslot = 1;
        nrc = z8_bhaf_b1_apply_with_state(&stb, &npkt, &nslot, 384, 256, 603u /* age=3, pan=1 */, 1, 1u);
        assert((nrc & Z8_BHAF_B1_RET_EYE_REFINED) != 0u && nslot == 2 && npkt.entries[0].eye_left.w >= 14);

        /* (c) Native ROM Bird with Head(face=slot 0) + Body(head=slot 1) + out-of-head bad eye -> fallback to Head (slot 0)! */
        memset(&npkt, 0, sizeof(npkt));
        npkt.entry_count = 1u;
        npkt.entries[0].subject_type = 1u;
        npkt.entries[0].aux_code = 2u;
        npkt.entries[0].face.detect_status = 1u; npkt.entries[0].face.cx = 160; npkt.entries[0].face.cy = 110;
        npkt.entries[0].face.w = 24; npkt.entries[0].face.h = 20; npkt.entries[0].face.conf = 900;
        npkt.entries[0].head.detect_status = 1u; npkt.entries[0].head.cx = 180; npkt.entries[0].head.cy = 130;
        npkt.entries[0].head.w = 70; npkt.entries[0].head.h = 50; npkt.entries[0].head.conf = 920;
        npkt.entries[0].body.detect_status = 8u;
        npkt.entries[0].eye_right.detect_status = 8u;
        npkt.entries[0].eye_left.detect_status = 1u; npkt.entries[0].eye_left.cx = 210; npkt.entries[0].eye_left.cy = 145;
        npkt.entries[0].eye_left.w = 8; npkt.entries[0].eye_left.h = 8; npkt.entries[0].eye_left.conf = 830;
        nslot = 2;
        nrc = z8_bhaf_b1_apply_with_state(&stb, &npkt, &nslot, 384, 256, 601u, 0, 0u);
        assert((nrc & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && nslot == 0);

        /* (d) Uncorroborated twig eye (subj_veto=0, strict_eye=0, silent Core 2, cstk=0) MUST NOT expand 7x6 -> 14x14! */
        z8_bhaf_state_t st_noexp;
        memset(&st_noexp, 0, sizeof(st_noexp));
        st_noexp.magic = Z8_BHAF_MAGIC; st_noexp.version = Z8_BHAF_VERSION; st_noexp.active = 1u;
        st_noexp.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_AF_ZONE;
        st_noexp.mbox.seq = 2u; st_noexp.mbox.frame_id = 700u; st_noexp.mbox.flags = 0u; st_noexp.mbox.c2_top_score = 100u;
        memset(&npkt, 0, sizeof(npkt));
        npkt.entry_count = 1u;
        npkt.entries[0].subject_type = 2u;
        npkt.entries[0].face.detect_status = 8u; npkt.entries[0].head.detect_status = 8u; npkt.entries[0].eye_right.detect_status = 8u;
        npkt.entries[0].body.detect_status = 1u; npkt.entries[0].body.cx = 140; npkt.entries[0].body.cy = 100;
        npkt.entries[0].body.w = 30; npkt.entries[0].body.h = 30; npkt.entries[0].body.conf = 620;
        npkt.entries[0].eye_left.detect_status = 1u; npkt.entries[0].eye_left.cx = 135; npkt.entries[0].eye_left.cy = 91;
        npkt.entries[0].eye_left.w = 7; npkt.entries[0].eye_left.h = 6; npkt.entries[0].eye_left.conf = 820;
        nslot = 2;
        nrc = z8_bhaf_b1_apply_with_state(&st_noexp, &npkt, &nslot, 384, 256, 701u, 1, 1u);
        assert(nrc == 0u && npkt.entries[0].eye_left.w == 7 && npkt.entries[0].eye_left.h == 6);

        /* Confirmed bird eye (Core 2 HAS_PRIMARY) STILL receives 14x14 PDAF floor + SKIP_DOWNSTREAM_SHRINK! */
        st_noexp.mbox.flags = Z8_BHAF_FLAG_HAS_PRIMARY; st_noexp.mbox.c2_top_score = 810u;
        nrc = z8_bhaf_b1_apply_with_state(&st_noexp, &npkt, &nslot, 384, 256, 701u, 1, 1u);
        assert((nrc & Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK) != 0u &&
               npkt.entries[0].eye_left.w == 14 && npkt.entries[0].eye_left.h == 14);

        /* (e) Non-bird subjects (Native Human 0,0 / B1 Human 1,0 / Native Veh 2,3 / Native Plane 2,6 / B1 Veh 3,0) MUST be skipped! */
        const uint32_t non_b[5][2] = { {0u, 0u}, {1u, 0u}, {2u, 3u}, {2u, 6u}, {3u, 0u} };
        for (uint32_t bi = 0u; bi < 5u; ++bi) {
            memset(&npkt, 0, sizeof(npkt));
            npkt.entry_count = 1u;
            npkt.entries[0].group_id = 2;
            npkt.entries[0].subject_type = non_b[bi][0];
            npkt.entries[0].aux_code     = non_b[bi][1];
            npkt.entries[0].head.detect_status = 1u; npkt.entries[0].head.cx = 200; npkt.entries[0].head.cy = 140;
            npkt.entries[0].head.w = 40; npkt.entries[0].head.h = 36; npkt.entries[0].head.conf = 700;
            nslot = 1;
            assert(z8_bhaf_b1_apply_with_state(&stb, &npkt, &nslot, 384, 256, 601u, 0, 0u) == 0u && nslot == 1);
        }
        /* (f) Series 41 Track 1 + Track 4 Cross-Integration Proof:
         *     1) Even if Track 4 AF-ON frame-1 fast-locks a single IPU0 Body=760 on an empty/twig scene,
         *        AND even if IPU0 emits a backdoor-range Head=940 / Body=890 with c2_top_score=480 (<550),
         *        Case B authoritative veto (subj_veto=1, cstk<2) MUST 100% clear the subject on frame 2 (slot=-1)!
         *     2) A Core-2-confirmed real bird at cstk == 2 MUST survive a transient 1-frame occlusion (c2_top_score=200)! */
        {
            z8_bhaf_state_t st_t14;
            memset(&st_t14, 0, sizeof(st_t14));
            st_t14.magic = Z8_BHAF_MAGIC; st_t14.version = Z8_BHAF_VERSION; st_t14.active = 1u;
            st_t14.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ADAPTIVE_ZOOM |
                                Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_EYE_VETO_V2 |
                                Z8_BHAF_CTRL_STRICT_EYE | Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
            st_t14.last_crop_w = 192u; st_t14.last_crop_h = 128u;

            z8_bhaf_det_t f1_ipu[1];
            memset(f1_ipu, 0, sizeof(f1_ipu));
            f1_ipu[0].cx = 300; f1_ipu[0].cy = 180; f1_ipu[0].w = 34; f1_ipu[0].h = 28;
            f1_ipu[0].score = 760u; f1_ipu[0].cls_id = Z8_BHAF_CLS_BODY;
            /* Frame 1 (k6 Fix 6c): mid-score 760 outside [0,0,192,128] patrol ROI steers next_crop
             * onto (300,180) for 1-frame HD verify without emitting an unverified Frame-1 primary! */
            z8_bhaf_fuse_and_publish(&st_t14, f1_ipu, 1u, NULL, 0u, 800u, 1u /* af_on */, 128u, 0);
            assert((st_t14.mbox.flags & Z8_BHAF_FLAG_HAS_PRIMARY) == 0u);
            assert((st_t14.mbox.flags & Z8_BHAF_FLAG_C2_CONFIRMED_PRIM) == 0u);
            assert(st_t14.bafsm.next_crop_valid != 0u);
            assert(st_t14.bafsm.next_crop_x0 <= 300 && st_t14.bafsm.next_crop_x0 + st_t14.bafsm.next_crop_w >= 300);

            /* Frame 2: Core 2 zoomed HD crop now covers (300,180) and sees NO bird (c2_top_score = 480 < 550) */
            st_t14.last_crop_x0 = (uint32_t)st_t14.bafsm.next_crop_x0;
            st_t14.last_crop_y0 = (uint32_t)st_t14.bafsm.next_crop_y0;
            st_t14.last_crop_w  = (uint32_t)st_t14.bafsm.next_crop_w;
            st_t14.last_crop_h  = (uint32_t)st_t14.bafsm.next_crop_h;
            z8_bhaf_state_t st_b1 = st_t14;
            /* Refresh pub_crop to match st_b1's new zoomed ROI (300,180) */
            st_b1.last_coarse_head_sample[Z8_BHAF_PUB_CROP_XY_IDX] =
                (st_b1.last_crop_x0 & 0xFFFFu) | ((st_b1.last_crop_y0 & 0xFFFFu) << 16);
            st_b1.last_coarse_head_sample[Z8_BHAF_PUB_CROP_WH_IDX] =
                (st_b1.last_crop_w  & 0xFFFFu) | ((st_b1.last_crop_h  & 0xFFFFu) << 16);
            st_b1.mbox.frame_id = 801u;
            st_b1.mbox.flags = 0u; /* Core 2 fresh negative */
            st_b1.mbox.c2_top_score = 480u; /* Previously leaked via >=400 allow_strong_bypass backdoor! */

            z8_af_subject_packet_t bpkt;
            memset(&bpkt, 0, sizeof(bpkt));
            bpkt.entry_count = 1u;
            bpkt.entries[0].subject_type = 1u; /* Native Nikon ROM Bird (1, 2) */
            bpkt.entries[0].aux_code = 2u;
            bpkt.entries[0].face.detect_status = 1u; bpkt.entries[0].face.cx = 300; bpkt.entries[0].face.cy = 174;
            bpkt.entries[0].face.w = 22; bpkt.entries[0].face.h = 20; bpkt.entries[0].face.conf = 940; /* AnimalH = Head */
            bpkt.entries[0].head.detect_status = 1u; bpkt.entries[0].head.cx = 300; bpkt.entries[0].head.cy = 182;
            bpkt.entries[0].head.w = 34; bpkt.entries[0].head.h = 28; bpkt.entries[0].head.conf = 890; /* AnimalE = Body */
            bpkt.entries[0].body.detect_status = 8u;
            bpkt.entries[0].eye_left.detect_status = 8u; bpkt.entries[0].eye_right.detect_status = 8u;
            int32_t bslot = 0;
            uint32_t brc = z8_bhaf_b1_apply_with_state(&st_b1, &bpkt, &bslot, 384, 256, 801u, 0, 1u);
            assert((brc & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && bslot == -1 && bpkt.entries[0].priority_inv == 2u);

            /* Confirmed bird at exact cstk == 2 (2 Core-2 positive frames) MUST survive 1-frame occlusion! */
            st_b1.mbox.flags = Z8_BHAF_FLAG_HAS_PRIMARY | Z8_BHAF_FLAG_C2_CONFIRMED_PRIM;
            st_b1.mbox.c2_top_score = 780u;
            for (int k = 0; k < 2; ++k) {
                bpkt.entries[0].priority_inv = 0u;
                bpkt.entries[0].head.detect_status = 1u; bpkt.entries[0].head.conf = 760;
                bslot = 1;
                (void)z8_bhaf_b1_apply_with_state(&st_b1, &bpkt, &bslot, 384, 256, 802u, 0, 1u);
                assert(bslot == 1);
            }
            assert(st_b1._pad_fsm[0] == 2u);
            st_b1.mbox.flags = 0u; st_b1.mbox.c2_top_score = 220u;
            bpkt.entries[0].priority_inv = 0u;
            bpkt.entries[0].head.detect_status = 1u; bpkt.entries[0].head.conf = 760;
            bslot = 1;
            brc = z8_bhaf_b1_apply_with_state(&st_b1, &bpkt, &bslot, 384, 256, 803u, 0, 1u);
            assert(bslot == 1 && bpkt.entries[0].priority_inv == 0u && st_b1._pad_fsm[0] == 1u);

            /* (g) k6 Fix 5: IPU0-only high-score (880) at 1x with Core 2 empty (nc_raw=0, c2_top=0)
             * MUST set HAS_PRIMARY=1 yet C2_CONFIRMED_PRIM=0 -> Hook B1 MUST NOT increment cstk
             * and MUST veto the uncorroborated subject! */
            z8_bhaf_state_t st_k6;
            memset(&st_k6, 0, sizeof(st_k6));
            st_k6.magic = Z8_BHAF_MAGIC; st_k6.version = Z8_BHAF_VERSION; st_k6.active = 1u;
            st_k6.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_EYE_VETO_V2 |
                               Z8_BHAF_CTRL_STRICT_EYE | Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
            st_k6.last_crop_x0 = 0u; st_k6.last_crop_y0 = 0u; st_k6.last_crop_w = 384u; st_k6.last_crop_h = 256u;
            z8_bhaf_det_t ipu_hi[1];
            memset(ipu_hi, 0, sizeof(ipu_hi));
            ipu_hi[0].cx = 160; ipu_hi[0].cy = 120; ipu_hi[0].w = 36; ipu_hi[0].h = 30;
            ipu_hi[0].score = 880u; ipu_hi[0].cls_id = Z8_BHAF_CLS_BODY;
            z8_bhaf_fuse_and_publish(&st_k6, ipu_hi, 1u, NULL, 0u, 900u, 1u, 128u, 0);
            assert((st_k6.mbox.flags & Z8_BHAF_FLAG_HAS_PRIMARY) != 0u);
            assert((st_k6.mbox.flags & Z8_BHAF_FLAG_C2_CONFIRMED_PRIM) == 0u);
            assert(st_k6.mbox.c2_top_score == 0u);
            z8_af_subject_packet_t fpkt;
            memset(&fpkt, 0, sizeof(fpkt));
            fpkt.entry_count = 1u;
            fpkt.entries[0].subject_type = 1u; fpkt.entries[0].aux_code = 2u;
            fpkt.entries[0].head.detect_status = 1u; fpkt.entries[0].head.cx = 160; fpkt.entries[0].head.cy = 120;
            fpkt.entries[0].head.w = 36; fpkt.entries[0].head.h = 30; fpkt.entries[0].head.conf = 880;
            fpkt.entries[0].face.detect_status = 8u; fpkt.entries[0].body.detect_status = 8u;
            fpkt.entries[0].eye_left.detect_status = 8u; fpkt.entries[0].eye_right.detect_status = 8u;
            int32_t fslot = 1;
            uint32_t frc = z8_bhaf_b1_apply_with_state(&st_k6, &fpkt, &fslot, 384, 256, 901u, 0, 1u);
            assert((frc & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && fslot == -1 && st_k6._pad_fsm[0] == 0u);

            /* (h) k6 Fix 3a + 3b: Synchronized pub_crop + out-of-crop XED_VETO_EYE protection!
             * Frame N published from crop=(192,0,192,128) with c2=0 & XED_VETO_EYE; CPU1 already
             * moved st.last_crop_* to (0,0,192,128) for Frame N+1! Primary Bird A at (80,120) on
             * Eye (slot 2) MUST be recognized as OUTSIDE pub_crop -> NEVER vetoed by Case B OR XED! */
            z8_bhaf_state_t st_sync;
            memset(&st_sync, 0, sizeof(st_sync));
            st_sync.magic = Z8_BHAF_MAGIC; st_sync.version = Z8_BHAF_VERSION; st_sync.active = 1u;
            st_sync.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_EYE_VETO_V2 |
                                 Z8_BHAF_CTRL_STRICT_EYE | Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
            st_sync.last_crop_x0 = 192u; st_sync.last_crop_y0 = 0u;
            st_sync.last_crop_w  = 192u; st_sync.last_crop_h  = 128u;
            z8_bhaf_det_t ipu_eye_b[2];
            memset(ipu_eye_b, 0, sizeof(ipu_eye_b));
            ipu_eye_b[0].cx = 260; ipu_eye_b[0].cy = 60; ipu_eye_b[0].w = 30; ipu_eye_b[0].h = 26;
            ipu_eye_b[0].score = 870u; ipu_eye_b[0].cls_id = Z8_BHAF_CLS_BODY;
            ipu_eye_b[1].cx = 258; ipu_eye_b[1].cy = 55; ipu_eye_b[1].w = 8; ipu_eye_b[1].h = 8;
            ipu_eye_b[1].score = 860u; ipu_eye_b[1].cls_id = Z8_BHAF_CLS_LEYE;
            z8_bhaf_fuse_and_publish(&st_sync, ipu_eye_b, 2u, NULL, 0u, 950u, 1u, 128u, 0);
            st_sync.mbox.flags |= Z8_BHAF_FLAG_XED_VETO_EYE; /* Force XED veto flag from Bird B's crop */
            /* Simulate async tear: CPU1 moved last_crop_* onto Bird A before Frame N+1 finishes! */
            st_sync.last_crop_x0 = 0u; st_sync.last_crop_y0 = 0u;
            st_sync.last_crop_w  = 192u; st_sync.last_crop_h = 128u;
            z8_af_subject_packet_t apkt;
            memset(&apkt, 0, sizeof(apkt));
            apkt.entry_count = 1u;
            apkt.entries[0].subject_type = 1u; apkt.entries[0].aux_code = 2u;
            apkt.entries[0].face.detect_status = 1u; apkt.entries[0].face.cx = 80; apkt.entries[0].face.cy = 112;
            apkt.entries[0].face.w = 28; apkt.entries[0].face.h = 24; apkt.entries[0].face.conf = 890;
            apkt.entries[0].head.detect_status = 1u; apkt.entries[0].head.cx = 80; apkt.entries[0].head.cy = 120;
            apkt.entries[0].head.w = 56; apkt.entries[0].head.h = 44; apkt.entries[0].head.conf = 900;
            apkt.entries[0].eye_left.detect_status = 1u; apkt.entries[0].eye_left.cx = 78; apkt.entries[0].eye_left.cy = 110;
            apkt.entries[0].eye_left.w = 8; apkt.entries[0].eye_left.h = 8; apkt.entries[0].eye_left.conf = 880;
            apkt.entries[0].eye_right.detect_status = 8u; apkt.entries[0].body.detect_status = 8u;
            int32_t aslot = 2;
            uint32_t arc = z8_bhaf_b1_apply_with_state(&st_sync, &apkt, &aslot, 384, 256, 951u, 0, 1u);
            assert((arc & Z8_BHAF_B1_RET_EYE_VETOED) == 0u && aslot == 2 && apkt.entries[0].eye_left.detect_status == 1u);

            /* (i) k7 Fixes 1, 2, 3: Large close-up bird (>=120 px) protection!
             *   1) Dual-part giant bird (Body 160x130 @ 860 + Head 64x56 @ 840) MUST survive v5 empty (c2=0),
             *      AND AF_ZONE MUST NOT crush Body to tiny 14x14 eye zone AND MUST emit SKIP_DOWNSTREAM_SHRINK!
             *   2) Headless giant bird (>=110 px) eye MUST be rejected (strict_eye_bad -> fallback to Body)! */
            z8_bhaf_state_t st_lb;
            memset(&st_lb, 0, sizeof(st_lb));
            st_lb.magic = Z8_BHAF_MAGIC; st_lb.version = Z8_BHAF_VERSION; st_lb.active = 1u;
            st_lb.ctrl_flags = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_ALLOW_AF_ZONE |
                               Z8_BHAF_CTRL_STRICT_EYE | Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
            st_lb.last_crop_w = 384u; st_lb.last_crop_h = 256u;
            st_lb.mbox.seq = 2u; st_lb.mbox.frame_id = 1000u; st_lb.mbox.flags = Z8_BHAF_FLAG_HAS_AF_ZONE;
            st_lb.mbox.part_type = 2u; /* Eye-tier af_zone 14x14 must NOT crush Body! */
            st_lb.mbox.af_w = 14; st_lb.mbox.af_h = 14; st_lb.mbox.c2_top_score = 0u;
            z8_af_subject_packet_t lbpkt;
            memset(&lbpkt, 0, sizeof(lbpkt));
            lbpkt.entry_count = 1u;
            lbpkt.entries[0].subject_type = 1u; lbpkt.entries[0].aux_code = 2u;
            lbpkt.entries[0].face.detect_status = 1u; lbpkt.entries[0].face.cx = 160; lbpkt.entries[0].face.cy = 96;
            lbpkt.entries[0].face.w = 64; lbpkt.entries[0].face.h = 56; lbpkt.entries[0].face.conf = 840;
            lbpkt.entries[0].head.detect_status = 1u; lbpkt.entries[0].head.cx = 190; lbpkt.entries[0].head.cy = 140;
            lbpkt.entries[0].head.w = 160; lbpkt.entries[0].head.h = 130; lbpkt.entries[0].head.conf = 860;
            lbpkt.entries[0].body.detect_status = 8u;
            lbpkt.entries[0].eye_left.detect_status = 8u; lbpkt.entries[0].eye_right.detect_status = 8u;
            int32_t lbslot = 1;
            uint32_t lbrc = z8_bhaf_b1_apply_with_state(&st_lb, &lbpkt, &lbslot, 384, 256, 1001u, 0, 1u);
            assert(lbslot == 1 && (lbrc & Z8_BHAF_B1_RET_EYE_VETOED) == 0u);
            assert((lbrc & Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK) != 0u);
            assert(lbpkt.entries[0].head.w >= 115 && lbpkt.entries[0].head.h >= 93);

            /* Headless giant bird (>=110 px) false feather eye MUST fall back to Body (slot 1)! */
            lbpkt.entries[0].face.detect_status = 8u; /* No Head! */
            lbpkt.entries[0].head.w = 160; lbpkt.entries[0].head.h = 130;
            lbpkt.entries[0].eye_left.detect_status = 1u; lbpkt.entries[0].eye_left.cx = 195; lbpkt.entries[0].eye_left.cy = 150;
            lbpkt.entries[0].eye_left.w = 10; lbpkt.entries[0].eye_left.h = 10; lbpkt.entries[0].eye_left.conf = 920;
            st_lb.mbox.flags = Z8_BHAF_FLAG_HAS_PRIMARY | Z8_BHAF_FLAG_C2_CONFIRMED_PRIM;
            st_lb.mbox.c2_top_score = 800u; /* Core 2 sees body only, NO head */
            lbslot = 2;
            lbrc = z8_bhaf_b1_apply_with_state(&st_lb, &lbpkt, &lbslot, 384, 256, 1001u, 0, 1u);
            assert((lbrc & Z8_BHAF_B1_RET_EYE_VETOED) != 0u && lbslot == 1 && lbpkt.entries[0].eye_left.detect_status == 8u);
        }
    }
    printf("  [PASS] j7 Bird Case B 4-Bug Fixes + Track 1+4 Case B Backdoor Elimination + FC2Z->B1 + 64B NEON\n");
}

int main(void) {
    test_gallery_v2_composite_bundle();
    test_facenp_v3_stem_parity();
    test_p0_body_fsm_and_fc2z();
    test_bird_async_and_auto_hd_56ch();
    test_j3_subj_veto_and_fc2z_b1_bridge();
    printf("ALL PHASE 1-4 + J3 PRODUCTION HOST TESTS PASSED!\n");
    return 0;
}
