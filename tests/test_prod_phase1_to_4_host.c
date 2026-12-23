/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan+UBSan test suite for Phases 1-4 production AF/HD/Re-ID/Auto integration:
 *   1) Z8FaceGalleryV2 composite bundle stamp/audit (FACENP + A1A + LAND5) + zero CRC drift
 *   2) FACENP V3 ARMv8.0-A NEON stem 0-LSB bit-exact parity vs pure scalar reference
 *   3) BODYNP V1 + P0 Re-ID multimodal FSM (pure-face parity, torso handoff, cloth ambig, face veto)
 *   4) People FACE_C2 zoom decoder & scheduler state
 *   5) Auto V5 HD 56-channel (30 Animal + 26 Vehicle) pure-integer 480x320 decoder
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
#include "z8_c2_hd.h"
#include "z8_hd_crop.h"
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

static void test_auto_hd_56ch_and_nv12(void) {
    /* 1. Auto V5 HD 480x320 56-channel decoder */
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

    /* 2. Pure-integer 2-row fused NEON NV12 -> BGR planar 0-LSB bit-exact parity (480x{4,8,16} & 576x16) */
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
    printf("  [PASS] Auto 480x320 56ch + 2-row NEON NV12->BGR 0-LSB\n");
}

static void test_fc2z_b1_bridge(void) {
    /* 1. j3 FACE_C2 V2 -> Hook B1 Bridge (K19 blur RC1 rescue + existing-person eye refine + geom guard) */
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

    /* 2. j4 Single-stream 64B NEON burst copy exact parity (aligned & unaligned tails) */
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

    /* 3. j4 Multi-person e0/VIP priority in z8_fc2z_associate_and_map (3 faces -> e0 pinned in slot 0!) */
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

    printf("  [PASS] FC2Z->B1 + 64B NEON\n");
}

int main(void) {
    test_gallery_v2_composite_bundle();
    test_facenp_v3_stem_parity();
    test_p0_body_fsm_and_fc2z();
    test_auto_hd_56ch_and_nv12();
    test_fc2z_b1_bridge();
    printf("ALL PHASE 1-4 + J3 PRODUCTION HOST TESTS PASSED!\n");
    return 0;
}
