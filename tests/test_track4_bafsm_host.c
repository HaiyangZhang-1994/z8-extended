/* SPDX-License-Identifier: GPL-3.0-only
 * test_track4_bafsm_host.c — Host C11 ASan/UBSan Unit Tests for Track 4 Asymmetric Dual-NPU FSM & Gate
 *
 * Build & run:
 *   cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 *      z8_bird_asym_gate.c test_track4_bafsm_host.c -o test_track4_bafsm_host
 *   ./test_track4_bafsm_host
 */
#include "z8_bird_adaptive_fsm.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

/* Strict ABI static assertions */
_Static_assert(sizeof(z8_bafsm_det_t) == 12u, "z8_bafsm_det_t ABI mismatch");
_Static_assert(sizeof(z8_bafsm_state_t) == 128u, "z8_bafsm_state_t MUST be exact 128 B");
_Static_assert(offsetof(z8_bafsm_state_t, state) == 0x50u, "state offset mismatch vs BHAF live probe");
_Static_assert(offsetof(z8_bafsm_state_t, next_crop_valid) == 0x63u, "next_crop_valid offset mismatch");
_Static_assert(offsetof(z8_bafsm_state_t, next_is_patrol) == 0x65u, "next_is_patrol offset mismatch");

static int g_tests_run = 0;
static int g_tests_passed = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __func__, __LINE__, (msg)); \
        exit(1); \
    } \
} while (0)

static z8_bafsm_det_t mk_det(int16_t cx, int16_t cy, int16_t w, int16_t h, int16_t score, uint8_t cls, uint8_t src) {
    z8_bafsm_det_t d;
    d.cx = cx; d.cy = cy; d.w = w; d.h = h; d.score = score; d.cls = cls; d.source = src;
    return d;
}

static z8_bafsm_bnp2_t mk_bnp(uint8_t luma, uint8_t valid, int16_t logit_q8) {
    z8_bafsm_bnp2_t b;
    b.bird_logit_q8 = logit_q8;
    b.valid = valid;
    b.crop_luma = luma;
    b.crop_luma_std = 32u;
    b.frame_luma = luma;
    return b;
}

/* Test 1: Idle Silent Pre-Warm (IPU0 weak cues & Whole5 steer next_crop with 0 flicker) */
static void test_idle_silent_prewarm_zero_flicker(void) {
    g_tests_run++;
    z8_bafsm_state_t st;
    z8_bafsm_cfg_t cfg;
    z8_bafsm_out_t out;
    z8_bafsm_asym_pool_t diag;
    z8_bafsm_bnp2_t bnp = mk_bnp(128u, 0u, 128);

    z8_bafsm_init(&st);
    z8_bafsm_default_cfg(&cfg, 0u, Z8_BAFSM_ZOOM_EVF_CAP);

    /* Case 1a: Unconfirmed strong IPU0 body (score 880) with empty Core 2 -> MUST NOT flicker! */
    z8_bafsm_det_t ipu_unconf[1] = { mk_det(300, 60, 24, 20, 880, Z8_BCLS_FULLBODY, 0u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_unconf, 1u, NULL, 0u, 0, 0, 384, 256, 1u, &bnp, &out, &diag);
    CHECK(out.has_active_target == 0u, "Idle unconfirmed IPU0 must emit 0 active target");
    CHECK(out.has_real_nn == 0u, "Idle unconfirmed IPU0 must emit 0 real_nn");
    CHECK(out.fsm_state == Z8_BAFSM_SEARCH, "Idle unconfirmed stays in SEARCH");
    CHECK((out.flags & Z8_BAFSM_FLAG_IDLE_SILENT_PREWARM) != 0u, "Idle silent pre-warm flag must be set");
    CHECK(out.next_crop.is_patrol == 0u, "Silent pre-warm crop must be target-centered, not patrol");
    CHECK(out.next_crop.x0 <= 300 && out.next_crop.x0 + out.next_crop.w >= 300, "Pre-warm crop X must cover cue");
    CHECK(out.next_crop.y0 <= 60  && out.next_crop.y0 + out.next_crop.h >= 60,  "Pre-warm crop Y must cover cue");

    /* Case 1b: Whole5 (cls=5, score=520) alone in Idle -> steers next_crop silently, 0 flicker! */
    z8_bafsm_init(&st);
    z8_bafsm_det_t ipu_w5[1] = { mk_det(80, 200, 28, 22, 520, Z8_BCLS_BODYAUX, 0u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 2u, ipu_w5, 1u, NULL, 0u, 0, 0, 384, 256, 1u, &bnp, &out, &diag);
    CHECK(out.has_active_target == 0u, "Idle Whole5 must emit 0 active target");
    CHECK(out.has_real_nn == 0u, "Idle Whole5 must emit 0 real_nn");
    CHECK((out.flags & Z8_BAFSM_FLAG_IDLE_SILENT_PREWARM) != 0u, "Idle Whole5 must trigger silent pre-warm");
    CHECK(st.idle_prewarm_active == 1u && st.idle_prewarm_cls == Z8_BCLS_BODYAUX, "State must record Whole5 prewarm");
    CHECK(out.next_crop.x0 <= 80 && out.next_crop.x0 + out.next_crop.w >= 80, "Whole5 crop X must cover cue");
    CHECK(out.next_crop.y0 <= 200 && out.next_crop.y0 + out.next_crop.h >= 200, "Whole5 crop Y must cover cue");

    /* Case 1c: Next frame, Core 2 zoomed onto pre-warm crop and confirms bird (>800) -> clean Idle lock! */
    z8_bafsm_det_t ipu_ok[1] = { mk_det(82, 198, 28, 22, 845, Z8_BCLS_FULLBODY, 0u) };
    z8_bafsm_det_t c2_ok[1]  = { mk_det(81, 199, 26, 20, 860, Z8_BCLS_FULLBODY, 2u) };
    z8_bafsm_asym_frame_step(
        &st, &cfg, 3u, ipu_ok, 1u, c2_ok, 1u,
        out.next_crop.x0, out.next_crop.y0, out.next_crop.w, out.next_crop.h,
        1u, &bnp, &out, &diag
    );
    CHECK(out.has_active_target == 1u && out.has_real_nn == 1u, "Idle must lock cleanly once Core 2 confirms");
    CHECK(out.fsm_state == Z8_BAFSM_TRACK_BODY, "Idle confirmed lock must enter TRACK_BODY");
    CHECK((out.flags & Z8_BAFSM_FLAG_IDLE_SILENT_PREWARM) == 0u, "Prewarm flag clears once locked");

    g_tests_passed++;
}

/* Test 2: AF-ON Frame-1 Fast-Lock from Core 2 HD AND from Strong IPU0 (>=701) */
static void test_afon_frame1_fast_lock_core2_and_ipu0(void) {
    g_tests_run++;
    z8_bafsm_state_t st;
    z8_bafsm_cfg_t cfg;
    z8_bafsm_out_t out;
    z8_bafsm_bnp2_t bnp = mk_bnp(128u, 0u, 128);

    /* Case 2a (k7 Fix 4): Blind zoomed Core 2 solo Body (!ipu_near):
     *   - >=52 px (zoomed twig hallucination, e.g. 105 px @ 790) MUST be rejected (<820)!
     *   - <52 px tiny blind patrol 760 (<780) enters ACQUIRE on frame 1 and locks on frame 2;
     *   - >=780 tiny OR IPU0-corroborated (>=430) fast-locks on frame 1! */
    z8_bafsm_init(&st);
    z8_bafsm_default_cfg(&cfg, 1u, Z8_BAFSM_ZOOM_EVF_CAP);
    z8_bafsm_det_t c2_twig790[1] = { mk_det(160, 110, 105, 80, 790, Z8_BCLS_FULLBODY, 2u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, NULL, 0u, c2_twig790, 1u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.fsm_state == Z8_BAFSM_SEARCH && out.has_real_nn == 0u, "k7 Fix 4: blind zoomed >=52px Body 790 rejected (<820)");
    z8_bafsm_init(&st);
    z8_bafsm_det_t c2_solo760[1] = { mk_det(160, 110, 22, 18, 760, Z8_BCLS_FULLBODY, 2u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, NULL, 0u, c2_solo760, 1u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.fsm_state == Z8_BAFSM_ACQUIRE && out.has_real_nn == 0u, "k7 Fix 4: blind zoomed tiny Core 2 Body 760 enters ACQUIRE on frame 1");
    z8_bafsm_asym_frame_step(&st, &cfg, 2u, NULL, 0u, c2_solo760, 1u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 1u && out.has_active_target == 1u, "k7 Fix 4: blind zoomed tiny Core 2 Body 760 locks cleanly on frame 2");
    z8_bafsm_init(&st);
    z8_bafsm_det_t c2_solo800[1] = { mk_det(160, 110, 22, 18, 800, Z8_BCLS_FULLBODY, 2u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, NULL, 0u, c2_solo800, 1u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 1u && out.has_active_target == 1u, "k7 Fix 4: Core 2 HD tiny >=780 fast-locks on frame 1");
    CHECK(out.real_nn_primary.source == 2u, "Locked primary source must be Core 2 crop");
    CHECK((out.flags & Z8_BAFSM_FLAG_C2_FAST_LOCK) != 0u, "Z8_BAFSM_FLAG_C2_FAST_LOCK must be set");
    /* k7 Fix 5: Ultra-tiny <=28px lock starts at >=2.0x (512..576)! */
    CHECK(st.cur_zoom_q8 >= Z8_BAFSM_ZOOM_2X, "k7 Fix 5: <=28px bird must enter lock at >=2.0x zoom");

    /* k7 Fix 6: SEARCH prewarm on 20 px HEAD cue MUST cap at <=2.0x (never 3.33x postage stamp!),
     * and on >=120 px large bird body MUST use 1.0x full-frame! */
    z8_bafsm_init(&st);
    z8_bafsm_det_t head_cue[2] = {
        mk_det(190, 110, 44, 38, 720, Z8_BCLS_HEAD, 0u),
        mk_det(190, 130, 160, 130, 750, Z8_BCLS_BODY, 0u)
    };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, head_cue, 2u, NULL, 0u, 0, 0, 384, 256, 1u, &bnp, &out, NULL);
    CHECK(out.next_crop.zoom_q8 == Z8_BAFSM_ZOOM_1X && out.next_crop.w == 384, "k7 Fix 6: giant bird prewarm uses 1.0x full-frame");
    z8_bafsm_init(&st);
    z8_bafsm_det_t giant_head_only[1] = { mk_det(190, 110, 64, 56, 720, Z8_BCLS_HEAD, 0u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, giant_head_only, 1u, NULL, 0u, 0, 0, 384, 256, 1u, &bnp, &out, NULL);
    CHECK(out.next_crop.zoom_q8 == Z8_BAFSM_ZOOM_1X && out.next_crop.w == 384, "k7 Fix 6: giant close-up HEAD >=60px uses 1.0x full-frame");

    /* Case 2b (k6 Fix 6a): Uncorroborated IPU0 mid-score (715) at 1x (Core 2 empty) MUST NOT
     * blind fast-lock on frame 1 (prevents RADAR1 Neg800 FP flood); instead it aims next_crop
     * onto (210,140) for 1-frame HD verify! Once Core 2 corroborates (>=450), it locks on frame 1! */
    z8_bafsm_init(&st);
    z8_bafsm_det_t ipu_715[1] = { mk_det(210, 140, 20, 16, 715, Z8_BCLS_FULLBODY, 0u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_715, 1u, NULL, 0u, 0, 0, 384, 256, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 0u && out.has_active_target == 0u, "k6: uncorroborated 1x IPU0 715 must NOT blind fast-lock");
    CHECK(out.next_crop.is_patrol == 0u &&
          out.next_crop.x0 <= 210 && out.next_crop.x0 + out.next_crop.w >= 210 &&
          out.next_crop.y0 <= 140 && out.next_crop.y0 + out.next_crop.h >= 140,
          "k6: uncorroborated 1x IPU0 715 must steer next_crop for 1-frame HD verify");
    z8_bafsm_det_t c2_corrob[1] = { mk_det(211, 141, 20, 16, 480, Z8_BCLS_FULLBODY, 2u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 2u, ipu_715, 1u, c2_corrob, 1u,
                             out.next_crop.x0, out.next_crop.y0, out.next_crop.w, out.next_crop.h,
                             1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 1u && out.has_active_target == 1u, "k6: Core 2 corroborated (>=450) IPU0 715 must lock immediately");

    /* Case 2c (k6 Fix 7): Soft AF-ON Head (647) + cross-core Core 2 >=450 locks; IPU0-only weak
     * 450 self-support MUST NOT lock! */
    z8_bafsm_init(&st);
    z8_bafsm_det_t ipu_self[2] = {
        mk_det(204, 134, 33, 30, 647, Z8_BCLS_HEAD, 0u),
        mk_det(204, 140, 44, 38, 460, Z8_BCLS_BODY, 0u)
    };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_self, 2u, NULL, 0u, 0, 0, 384, 256, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 0u, "k6 Fix 7: IPU0 weak 460 self-support must NOT unlock soft Head");
    z8_bafsm_det_t c2_sup[1] = { mk_det(204, 136, 36, 32, 480, Z8_BCLS_BODY, 1u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 2u, ipu_self, 2u, c2_sup, 1u, 0, 0, 384, 256, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 1u, "k6 Fix 7: Cross-core Core 2 >=450 corroborating soft Head must lock");

    /* Case 2d: Weak twig soft Head (677 + weak eye 581 < 650, S4_Twigs[69] pattern) -> MUST NOT lock! */
    z8_bafsm_init(&st);
    z8_bafsm_det_t twig_sh[2] = {
        mk_det(221, 71, 28, 19, 677, Z8_BCLS_HEAD, 0u),
        mk_det(220, 69,  7,  7, 581, Z8_BCLS_REYE, 0u)
    };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, twig_sh, 2u, NULL, 0u, 0, 0, 384, 256, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 0u && out.has_active_target == 0u, "Twig soft Head with weak eye (<650) must be rejected");

    g_tests_passed++;
}

/* Test 3: Fixed Eye-Veto v2 (Core-2-confirmed head NEVER vetoes real IPU0 eye; orphan eye IS vetoed) */
static void test_eye_veto_v2_fix_and_dual_xed(void) {
    g_tests_run++;
    z8_bafsm_state_t st;
    z8_bafsm_cfg_t cfg;
    z8_bafsm_out_t out;
    z8_bafsm_asym_pool_t diag;
    z8_bafsm_bnp2_t bnp = mk_bnp(128u, 0u, 128);

    /* Case 3a: Core 2 confirms bird HEAD (score 880) with max_c2_eye_raw == 0 (<340),
     * while IPU0 sees Body (860) + Head (850) + real Eye (890).
     * Old j8_nfp_hil line 1577 `(c2_has_head && max_c2_eye_raw < 340u)` FALSELY vetoed this eye!
     * Track 4 MUST PRESERVE the real eye! */
    z8_bafsm_init(&st);
    z8_bafsm_default_cfg(&cfg, 1u, Z8_BAFSM_ZOOM_EVF_CAP);
    z8_bafsm_det_t ipu_bird[3] = {
        mk_det(180, 120, 70, 50, 860, Z8_BCLS_BODY, 0u),
        mk_det(170, 105, 30, 26, 850, Z8_BCLS_HEAD, 0u),
        mk_det(168, 103,  8,  8, 890, Z8_BCLS_REYE, 0u)
    };
    z8_bafsm_det_t c2_head_no_eye[1] = {
        mk_det(171, 105, 32, 28, 880, Z8_BCLS_HEAD, 2u)
    };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_bird, 3u, c2_head_no_eye, 1u, 96, 64, 192, 128, 1u, &bnp, &out, &diag);
    CHECK(diag.ipu_eye_vetoed_v2 == 0u, "Core-2-confirmed head must NEVER falsely veto real IPU0 eye");
    CHECK(out.eye_emitted == 1u, "Real eye inside Core-2-confirmed bird head must be emitted");
    CHECK(out.fsm_state == Z8_BAFSM_TRACK_EYE, "FSM must enter TRACK_EYE");
    CHECK(out.active_target.cx == 168 && out.active_target.cy == 103, "Emitted eye coords must match real eye");

    /* Case 3b-i: Core 2 zoomed onto ROI and saw NO bird at all (max_c2_bh=200 < 450)
     * -> zoomed-ROI authoritative veto rejects the uncorroborated IPU0 primary & eye! */
    z8_bafsm_init(&st);
    z8_bafsm_det_t c2_empty_roi[1] = {
        mk_det(170, 105, 30, 28, 200, Z8_BCLS_BODY, 2u)
    };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_bird, 3u, c2_empty_roi, 1u, 96, 64, 192, 128, 1u, &bnp, &out, &diag);
    CHECK(out.has_active_target == 0u && out.eye_emitted == 0u,
          "Zoomed-ROI authoritative veto must reject uncorroborated IPU0 when Core 2 sees <450");

    /* Case 3b-ii: Core 2 zoomed onto ROI and sees weak body (520: corroborates >=450 so primary stays,
     * yet <620 BH & <460 Eye) -> Rule V2-B Eye-Veto v2 MUST veto the IPU0 eye while keeping body! */
    z8_bafsm_init(&st);
    z8_bafsm_det_t c2_weak_roi[1] = {
        mk_det(180, 120, 66, 48, 520, Z8_BCLS_BODY, 2u)
    };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_bird, 3u, c2_weak_roi, 1u, 96, 64, 192, 128, 1u, &bnp, &out, &diag);
    CHECK(diag.ipu_eye_vetoed_v2 == 1u, "IPU0 eye in ROI with Core 2 <620 BH & <460 Eye MUST be vetoed");
    CHECK(out.eye_emitted == 0u && out.has_active_target == 1u, "Vetoed eye suppressed while corroborated bird tracks");

    /* Case 3c: Dual-source XED validation: Core 2 soft head (500) validates Core 2 eye (860) inside body */
    z8_bafsm_init(&st);
    z8_bafsm_det_t ipu_body_only[1] = { mk_det(180, 120, 60, 44, 830, Z8_BCLS_BODY, 0u) };
    z8_bafsm_det_t c2_soft_h_eye[2] = {
        mk_det(170, 112, 24, 22, 500, Z8_BCLS_HEAD, 2u),
        mk_det(169, 111,  7,  7, 860, Z8_BCLS_LEYE, 2u)
    };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_body_only, 1u, c2_soft_h_eye, 2u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.eye_emitted == 1u && out.active_target.cls == Z8_BCLS_LEYE, "Dual-source XED must validate eye using Core 2 soft head");

    g_tests_passed++;
}

/* Test 4: Historical Waterfowl S31-S33 Rank-1 Silenced (<8500) 1-Frame & 2-Frame Unblock */
static void test_waterfowl_rank1_silenced_unblock(void) {
    g_tests_run++;
    z8_bafsm_state_t st;
    z8_bafsm_cfg_t cfg;
    z8_bafsm_out_t out;
    z8_bafsm_bnp2_t bnp = mk_bnp(140u, 0u, 128);

    /* Case 4a: Exact real Izembek sample 000_002 (IPU0=709 + Core 2=824, silenced by S31 <8500 & killed by j7!) */
    z8_bafsm_init(&st);
    z8_bafsm_default_cfg(&cfg, 1u, Z8_BAFSM_ZOOM_EVF_CAP);
    z8_bafsm_det_t ipu_002[1] = { mk_det(34, 167, 25, 33, 709, Z8_BCLS_FULLBODY, 0u) };
    z8_bafsm_det_t c2_002[1]  = { mk_det(31, 163, 22, 35, 824, Z8_BCLS_FULLBODY, 2u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_002, 1u, c2_002, 1u, 0, 93, 180, 120, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 1u && out.has_active_target == 1u, "Waterfowl 000_002 must unblock on frame 1");
    CHECK(out.real_nn_primary.cx == 31 && out.real_nn_primary.cy == 163, "Zoomed Core 2 HD coords preferred");

    /* Case 4b: Borderline Core-2-only tiny waterfowl (score 760, below 780 fast-lock) -> frame 1 ACQUIRE, frame 2 UNBLOCK!
     * And IPU0-corroborated weak 625 waterfowl unblocks immediately on frame 1! */
    z8_bafsm_init(&st);
    z8_bafsm_det_t c2_760[1] = { mk_det(120, 140, 20, 18, 760, Z8_BCLS_FULLBODY, 2u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, NULL, 0u, c2_760, 1u, 30, 80, 180, 120, 1u, &bnp, &out, NULL);
    CHECK(out.fsm_state == Z8_BAFSM_ACQUIRE && out.has_real_nn == 0u, "Borderline 760 blind Core 2 enters ACQUIRE on frame 1");
    z8_bafsm_asym_frame_step(&st, &cfg, 2u, NULL, 0u, c2_760, 1u, 30, 80, 180, 120, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 1u && out.fsm_state == Z8_BAFSM_TRACK_BODY, "Borderline 760 blind Core 2 unblocks cleanly on frame 2");
    z8_bafsm_init(&st);
    z8_bafsm_det_t ipu_cue[1] = { mk_det(120, 140, 22, 18, 460, Z8_BCLS_BODYAUX, 0u) };
    z8_bafsm_det_t c2_625[1]  = { mk_det(120, 140, 20, 18, 625, Z8_BCLS_FULLBODY, 2u) };
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, ipu_cue, 1u, c2_625, 1u, 30, 80, 180, 120, 1u, &bnp, &out, NULL);
    CHECK(out.has_real_nn == 1u && out.fsm_state == Z8_BAFSM_TRACK_BODY, "IPU0-corroborated 625 waterfowl unblocks on frame 1");

    g_tests_passed++;
}

/* Test 5: 7-State Tracking Lifecycle (Eye->Head fallback, OCCL_HOLD, LOCAL_RESEARCH, 14x14 PDAF floor) */
static void test_7state_lifecycle_and_pdaf_floor(void) {
    g_tests_run++;
    z8_bafsm_state_t st;
    z8_bafsm_cfg_t cfg;
    z8_bafsm_out_t out;
    z8_bafsm_bnp2_t bnp = mk_bnp(128u, 0u, 128);
    z8_bafsm_af_sensor_t sens = { 16, 120, 0u, 0u, 0u, 0u };
    z8_bafsm_af_zone_t zone;

    z8_bafsm_init(&st);
    z8_bafsm_default_cfg(&cfg, 1u, Z8_BAFSM_ZOOM_EVF_CAP);

    z8_bafsm_det_t f1[3] = {
        mk_det(190, 128, 44, 34, 860, Z8_BCLS_BODY, 0u),
        mk_det(184, 118, 22, 18, 870, Z8_BCLS_HEAD, 0u),
        mk_det(183, 117,  7,  7, 900, Z8_BCLS_REYE, 0u)
    };
    /* Frames 1..2: TRACK_EYE stable -> 14x14 tiny-eye PDAF floor flag! */
    z8_bafsm_asym_frame_step(&st, &cfg, 1u, f1, 3u, f1, 3u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    z8_bafsm_asym_frame_step(&st, &cfg, 2u, f1, 3u, f1, 3u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.fsm_state == Z8_BAFSM_TRACK_EYE && st.stable_frames >= 2u, "Must reach stable TRACK_EYE");
    z8_bafsm_compute_adaptive_af_zone(&st, &out, &sens, &zone);
    CHECK(zone.w == 14 && zone.h == 14 && zone.skip_downstream_shrink == 1u, "Tiny eye must clamp to 14x14 PDAF floor");
    CHECK((out.flags & Z8_BAFSM_FLAG_SKIP_DOWNSTREAM_SHRINK) != 0u, "SKIP_DOWNSTREAM_SHRINK flag must be set");

    /* Frames 3..4: Eye lost (eye_ttl=1 -> frame 4 falls back cleanly to TRACK_HEAD) */
    z8_bafsm_asym_frame_step(&st, &cfg, 3u, f1, 2u, f1, 2u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    z8_bafsm_asym_frame_step(&st, &cfg, 4u, f1, 2u, f1, 2u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.fsm_state == Z8_BAFSM_TRACK_HEAD, "Must fall back to TRACK_HEAD after eye_ttl");
    CHECK((out.flags & Z8_BAFSM_FLAG_EYE_TO_HEAD_FALLBACK) != 0u, "EYE_TO_HEAD_FALLBACK flag must be set");

    /* Frames 5..7: Occlusion -> OCCL_HOLD (body_ttl=3) */
    z8_bafsm_asym_frame_step(&st, &cfg, 5u, NULL, 0u, NULL, 0u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.fsm_state == Z8_BAFSM_OCCL_HOLD && out.is_hold == 1u, "Must enter OCCL_HOLD on miss 1");
    z8_bafsm_asym_frame_step(&st, &cfg, 6u, NULL, 0u, NULL, 0u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    z8_bafsm_asym_frame_step(&st, &cfg, 7u, NULL, 0u, NULL, 0u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.fsm_state == Z8_BAFSM_OCCL_HOLD, "Still in OCCL_HOLD on miss 3");

    /* Frame 8: Miss 4 -> LOCAL_RESEARCH */
    z8_bafsm_asym_frame_step(&st, &cfg, 8u, NULL, 0u, NULL, 0u, 96, 64, 192, 128, 1u, &bnp, &out, NULL);
    CHECK(out.fsm_state == Z8_BAFSM_LOCAL_RESEARCH && out.has_active_target == 0u, "Miss 4 enters LOCAL_RESEARCH");

    g_tests_passed++;
}

int main(void) {
    test_idle_silent_prewarm_zero_flicker();
    test_afon_frame1_fast_lock_core2_and_ipu0();
    test_eye_veto_v2_fix_and_dual_xed();
    test_waterfowl_rank1_silenced_unblock();
    test_7state_lifecycle_and_pdaf_floor();
    printf("ALL %d/%d TRACK 4 HOST C11 ASan/UBSan TESTS PASSED (sizeof(z8_bafsm_state_t)=%zu B)\n",
           g_tests_passed, g_tests_run, sizeof(z8_bafsm_state_t));
    return 0;
}
