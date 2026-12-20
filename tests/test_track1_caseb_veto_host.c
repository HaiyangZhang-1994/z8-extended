/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_track1_caseb_veto_host.c — Exhaustive Host C11 ASan+UBSan Test Suite
 * for z8_bird_caseb_veto.h (Track 1 Gate T1.2 verification).
 *
 * Build & run:
 *   clang -std=c11 -Wall -Wextra -Werror -pedantic \
 *         -fsanitize=address,undefined -fno-omit-frame-pointer -O2 \
 *         test_track1_caseb_veto_host.c -o test_track1_caseb_veto_host
 *   ./test_track1_caseb_veto_host
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z8_bird_caseb_veto.h"

/* Minimal mock of Nikon Z8 AF subject entry (mirrors bh_clear_entry_parts in z8_bird_c2_hybrid.c) */
typedef struct {
    int32_t  conf;
    uint16_t cx, cy, w, h;
    uint8_t  detect_status;
} mock_part_t;

typedef struct {
    mock_part_t face;      /* Head / AnimalH */
    mock_part_t head;      /* Body / AnimalE (native) or Head (synth) */
    mock_part_t eye_left;
    mock_part_t eye_right;
    mock_part_t body;      /* Body (synth) */
    uint8_t     priority_inv;
} mock_entry_t;

static void mock_clear_entry(mock_entry_t *e)
{
    memset(e, 0, sizeof(*e));
    e->face.detect_status      = 8u;
    e->head.detect_status      = 8u;
    e->eye_left.detect_status  = 8u;
    e->eye_right.detect_status = 8u;
    e->body.detect_status      = 8u;
    e->priority_inv            = 2u;
}

static int mock_has_any_active_part(const mock_entry_t *e)
{
    return (e->face.detect_status != 8u && e->face.w > 0u) ||
           (e->head.detect_status != 8u && e->head.w > 0u) ||
           (e->eye_left.detect_status != 8u && e->eye_left.w > 0u) ||
           (e->eye_right.detect_status != 8u && e->eye_right.w > 0u) ||
           (e->body.detect_status != 8u && e->body.w > 0u);
}

static uint64_t g_checks = 0u;
static uint64_t g_fails  = 0u;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_fails++;                                                         \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
            if (g_fails >= 20u) {                                              \
                fprintf(stderr, "Too many failures, aborting.\n");             \
                exit(1);                                                       \
            }                                                                  \
        }                                                                      \
    } while (0)

/* 1. Exhaustive backdoor-elimination matrix:
 *    subj_veto=1, c2_fresh_neg=1 (c2_top_score 0..549), cstk in {0, 1},
 *    Head in {0, 700, 879, 880..999}, Body in {0, 700, 839, 840..999}.
 *    MUST achieve 100.0% subject-level interception with 0 residual Head/Body/Eye! */
static void test_exhaustive_backdoor_interception(uint64_t *out_total, uint64_t *out_intercepted, uint64_t *out_residuals)
{
    static const int32_t head_samples[] = {0, 700, 879, 880, 881, 900, 925, 950, 980, 999};
    static const int32_t body_samples[] = {0, 700, 839, 840, 841, 860, 900, 950, 990, 999};
    uint64_t total = 0u, intercepted = 0u, residuals = 0u;

    /* 1a. Sweep EVERY c2_top_score in 0..549 across representative Head/Body & cstk 0/1 */
    for (uint16_t c2s = 0u; c2s < 550u; c2s++) {
        for (uint8_t cstk = 0u; cstk <= 1u; cstk++) {
            for (size_t hi = 0u; hi < sizeof(head_samples) / sizeof(head_samples[0]); hi++) {
                for (size_t bi = 0u; bi < sizeof(body_samples) / sizeof(body_samples[0]); bi++) {
                    z8_bird_caseb_veto_in_t in;
                    z8_bird_caseb_veto_out_t out;
                    mock_entry_t e;
                    int32_t final_slot = 0;

                    memset(&e, 0, sizeof(e));
                    e.face.conf = head_samples[hi]; e.face.w = 24u; e.face.h = 24u; e.face.detect_status = 1u;
                    e.body.conf = body_samples[bi]; e.body.w = 48u; e.body.h = 40u; e.body.detect_status = 1u;
                    e.eye_left.conf = 920; e.eye_left.w = 7u; e.eye_left.h = 7u; e.eye_left.detect_status = 1u;
                    e.priority_inv = 0u;

                    in.subj_veto_en   = 1u;
                    in.c2_fresh_real  = 1u;
                    in.c2_has_primary = 0u;
                    in.cstk_in        = cstk;
                    in.c2_top_score   = c2s;
                    in.head_conf      = head_samples[hi];
                    in.body_conf      = body_samples[bi];

                    z8_bird_caseb_veto_step(&in, &out);
                    total++;

                    CHECK(out.c2_fresh_neg == 1u, "expected c2_fresh_neg == 1");
                    CHECK(out.c2_fresh_pos == 0u, "expected c2_fresh_pos == 0");
                    CHECK(out.allow_strong_bypass == 0u, "strong bypass MUST be 0");
                    CHECK(out.veto_subject == 1u, "unconfirmed fresh neg MUST be vetoed");
                    CHECK(out.cstk_out == 0u, "vetoed target MUST reset cstk to 0");

                    if (out.veto_subject != 0u) {
                        mock_clear_entry(&e);
                        final_slot = -1;
                        intercepted++;
                    }
                    if (mock_has_any_active_part(&e) || final_slot != -1 || e.priority_inv != 2u) {
                        residuals++;
                    }
                    CHECK(!mock_has_any_active_part(&e), "residual active part after veto");
                    CHECK(final_slot == -1, "final_slot must be -1 after veto");

                    if (head_samples[hi] >= 880 || body_samples[bi] >= 840) {
                        CHECK((out.reason_bits & Z8_CASEB_REASON_BACKDOOR_BLOCKED) != 0u,
                              "expected BACKDOOR_BLOCKED diagnostic bit");
                    }
                }
            }
        }
    }

    /* 1b. Sweep EVERY single integer Head in [880..999] and Body in [840..999] at critical c2_top_score values */
    static const uint16_t critical_c2[] = {0u, 200u, 399u, 400u, 450u, 500u, 549u};
    for (size_t ci = 0u; ci < sizeof(critical_c2) / sizeof(critical_c2[0]); ci++) {
        for (int32_t h = 880; h <= 999; h++) {
            z8_bird_caseb_veto_out_t out;
            z8_bird_caseb_veto_eval_explicit(1u, 1u, critical_c2[ci], h, 0, 0u, &out);
            total++;
            if (out.veto_subject == 1u) intercepted++; else residuals++;
            CHECK(out.veto_subject == 1u && out.allow_strong_bypass == 0u && out.cstk_out == 0u,
                  "Head 880..999 must be 100% vetoed");
        }
        for (int32_t b = 840; b <= 999; b++) {
            z8_bird_caseb_veto_out_t out;
            z8_bird_caseb_veto_eval_explicit(1u, 1u, critical_c2[ci], 0, b, 1u, &out);
            total++;
            if (out.veto_subject == 1u) intercepted++; else residuals++;
            CHECK(out.veto_subject == 1u && out.allow_strong_bypass == 0u && out.cstk_out == 0u,
                  "Body 840..999 must be 100% vetoed");
        }
    }

    *out_total = total;
    *out_intercepted = intercepted;
    *out_residuals = residuals;
}

/* 2. Core-2-confirmed real bird tracking continuity under brief foliage occlusion:
 *    cstk_in in [2..16], subj_veto=1, c2_fresh_neg=1 (c2_top_score 0..549).
 *    MUST have 0 false clears! */
static void test_confirmed_bird_occlusion_continuity(uint64_t *out_total, uint64_t *out_false_clears)
{
    uint64_t total = 0u, false_clears = 0u;
    static const uint16_t c2_scores[] = {0u, 50u, 250u, 399u, 400u, 549u};
    static const int32_t confs[] = {0, 650, 840, 880, 999};

    for (uint8_t cstk = 2u; cstk <= 16u; cstk++) {
        for (size_t si = 0u; si < sizeof(c2_scores) / sizeof(c2_scores[0]); si++) {
            for (size_t ci = 0u; ci < sizeof(confs) / sizeof(confs[0]); ci++) {
                z8_bird_caseb_veto_in_t in;
                z8_bird_caseb_veto_out_t out;
                in.subj_veto_en   = 1u;
                in.c2_fresh_real  = 1u;
                in.c2_has_primary = 0u;
                in.cstk_in        = cstk;
                in.c2_top_score   = c2_scores[si];
                in.head_conf      = confs[ci];
                in.body_conf      = confs[ci];

                z8_bird_caseb_veto_step(&in, &out);
                total++;
                if (out.veto_subject != 0u) {
                    false_clears++;
                }
                CHECK(out.veto_subject == 0u, "confirmed bird (cstk>=2) must NOT be falsely cleared");
                CHECK(out.cstk_out == (uint8_t)(cstk - 1u), "confirmed occlusion must decay cstk by 1");
                CHECK((out.reason_bits & Z8_CASEB_REASON_CONFIRMED_KEEP) != 0u,
                      "expected CONFIRMED_KEEP diagnostic bit");
            }
        }
    }

    /* Multi-frame realistic sequence:
     * 2 frames Core-2 confirmed (0->1->2), 1-frame foliage dip (2->1, NO clear!),
     * bird emerges (1->2->3), 2-frame foliage dip (3->2->1, NO clear on either frame!),
     * bird emerges (1->2). */
    uint8_t cstk = 0u;
    struct { uint8_t fresh; uint8_t has_p; uint16_t sc; uint8_t exp_veto; uint8_t exp_cstk; } seq[] = {
        {1u, 1u, 720u, 0u, 1u}, /* frame 0: Core 2 confirms */
        {1u, 1u, 760u, 0u, 2u}, /* frame 1: Core 2 confirms -> confirmed! */
        {1u, 0u, 120u, 0u, 1u}, /* frame 2: 1-frame foliage occlusion -> KEPT (0 false clear!) */
        {1u, 0u, 610u, 0u, 2u}, /* frame 3: Core 2 score >=550 recovers -> cstk=2 */
        {1u, 1u, 850u, 0u, 3u}, /* frame 4: solid track -> cstk=3 */
        {1u, 0u,  80u, 0u, 2u}, /* frame 5: 2-frame foliage dip #1 -> KEPT */
        {1u, 0u, 420u, 0u, 1u}, /* frame 6: 2-frame foliage dip #2 -> KEPT */
        {1u, 1u, 700u, 0u, 2u}, /* frame 7: bird emerges -> recovered! */
        {0u, 0u,   0u, 0u, 2u}, /* frame 8: Core 2 stale -> hold cstk=2, no clear */
    };
    for (size_t i = 0u; i < sizeof(seq) / sizeof(seq[0]); i++) {
        z8_bird_caseb_veto_in_t in = {1u, seq[i].fresh, seq[i].has_p, cstk, seq[i].sc, 900, 860};
        z8_bird_caseb_veto_out_t out;
        z8_bird_caseb_veto_step(&in, &out);
        total++;
        if (out.veto_subject != seq[i].exp_veto) false_clears++;
        CHECK(out.veto_subject == seq[i].exp_veto, "sequence veto mismatch");
        CHECK(out.cstk_out == seq[i].exp_cstk, "sequence cstk mismatch");
        cstk = out.cstk_out;
    }

    *out_total = total;
    *out_false_clears = false_clears;
}

/* 3. Matrix tests for Core 2 positive (>=550 or has_primary), subj_veto=0, stale Core 2,
 *    cstk clamping (>16), and unilateral IPU0 anti-inflation across stale frames. */
static void test_remaining_matrices(void)
{
    /* 3a. c2_top_score >= 550 (550..1000) => fresh positive, never vetoed, cstk++ capped at 16 */
    for (uint16_t sc = 550u; sc <= 1000u; sc += 15u) {
        for (uint8_t cstk = 0u; cstk <= 16u; cstk += 4u) {
            z8_bird_caseb_veto_in_t in = {1u, 1u, 0u, cstk, sc, 0, 720};
            z8_bird_caseb_veto_out_t out;
            z8_bird_caseb_veto_step(&in, &out);
            CHECK(out.c2_fresh_pos == 1u && out.c2_fresh_neg == 0u, "score>=550 must be fresh pos");
            CHECK(out.veto_subject == 0u, "fresh pos must never be vetoed");
            CHECK(out.cstk_out == (cstk < 16u ? (uint8_t)(cstk + 1u) : 16u), "fresh pos cstk inc");
        }
    }

    /* 3b. has_primary == 1 even with c2_top_score < 550 => fresh positive */
    {
        z8_bird_caseb_veto_in_t in = {1u, 1u, 1u, 0u, 300u, 900, 850};
        z8_bird_caseb_veto_out_t out;
        z8_bird_caseb_veto_step(&in, &out);
        CHECK(out.c2_fresh_pos == 1u && out.c2_fresh_neg == 0u && out.veto_subject == 0u && out.cstk_out == 1u,
              "has_primary=1 must count as fresh pos");
    }

    /* 3c. subj_veto_en == 0 => never vetoed even when c2_fresh_neg == 1 and cstk == 0 */
    for (uint8_t cstk = 0u; cstk <= 3u; cstk++) {
        z8_bird_caseb_veto_in_t in = {0u, 1u, 0u, cstk, 100u, 950, 900};
        z8_bird_caseb_veto_out_t out;
        z8_bird_caseb_veto_step(&in, &out);
        CHECK(out.veto_subject == 0u, "subj_veto=0 must never veto");
        CHECK((out.reason_bits & Z8_CASEB_REASON_VETO_DISABLED) != 0u, "expected VETO_DISABLED bit");
        CHECK(out.cstk_out == (cstk > 0u ? (uint8_t)(cstk - 1u) : 0u), "subj_veto=0 cstk decay");
    }

    /* 3d. Anti-inflation on stale Core 2: 5 consecutive stale frames with Head=999, Body=999
     *     MUST NOT inflate cstk from 0 to 2 (so next fresh Core 2 neg STILL vetoes!). */
    {
        uint8_t cstk = 0u;
        for (int f = 0; f < 5; f++) {
            z8_bird_caseb_veto_in_t in = {1u, 0u, 0u, cstk, 0u, 999, 999};
            z8_bird_caseb_veto_out_t out;
            z8_bird_caseb_veto_step(&in, &out);
            CHECK(out.veto_subject == 0u && out.cstk_out == 0u, "stale Core 2 must NOT inflate cstk");
            cstk = out.cstk_out;
        }
        /* Now Core 2 wakes up and returns fresh negative (score=480) -> MUST veto! */
        z8_bird_caseb_veto_in_t in = {1u, 1u, 0u, cstk, 480u, 999, 999};
        z8_bird_caseb_veto_out_t out;
        z8_bird_caseb_veto_step(&in, &out);
        CHECK(out.veto_subject == 1u && out.cstk_out == 0u,
              "fresh neg after stale frames must still veto unconfirmed Head=999/Body=999");
    }

    /* 3e. Defensive clamp for corrupted cstk_in > 16 and NULL pointer safety */
    {
        z8_bird_caseb_veto_in_t in = {1u, 1u, 0u, 255u, 100u, 0, 0};
        z8_bird_caseb_veto_out_t out;
        z8_bird_caseb_veto_step(&in, &out);
        CHECK(out.veto_subject == 0u && out.cstk_out == 15u, "cstk_in>16 clamped to 16 then decayed to 15");
        z8_bird_caseb_veto_step((const z8_bird_caseb_veto_in_t *)0, &out);
        z8_bird_caseb_veto_step(&in, (z8_bird_caseb_veto_out_t *)0);
    }
}

int main(void)
{
    uint64_t bd_total = 0u, bd_intercepted = 0u, bd_residuals = 0u;
    uint64_t occ_total = 0u, occ_false_clears = 0u;

    test_exhaustive_backdoor_interception(&bd_total, &bd_intercepted, &bd_residuals);
    test_confirmed_bird_occlusion_continuity(&occ_total, &occ_false_clears);
    test_remaining_matrices();

    printf("Track 1 Case B Veto Host Unit Test (ASan+UBSan)\n");
    printf("  backdoor_matrix_cases      : %llu / %llu intercepted (%.2f%%), residual_outputs=%llu\n",
           (unsigned long long)bd_intercepted,
           (unsigned long long)bd_total,
           bd_total ? (100.0 * (double)bd_intercepted / (double)bd_total) : 0.0,
           (unsigned long long)bd_residuals);
    printf("  confirmed_occlusion_cases  : %llu tested, false_clears=%llu\n",
           (unsigned long long)occ_total,
           (unsigned long long)occ_false_clears);
    printf("  total_assertions           : %llu passed, %llu failed\n",
           (unsigned long long)(g_checks - g_fails),
           (unsigned long long)g_fails);

    if (g_fails != 0u || bd_residuals != 0u || occ_false_clears != 0u || bd_intercepted != bd_total) {
        return 1;
    }
    return 0;
}
