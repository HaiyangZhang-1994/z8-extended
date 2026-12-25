/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Host C11 ASan + UBSan unit tests for modules/bird-af:
 *   1. bird_math.h: ex() / share() extreme-value guard (no IEEE-754 sign-flip, NaN, or Inf)
 *   2. bird_focus.c: bird_follow() with duplicate/backward timestamps, bird_in_focus() & bird_read()
 *   3. bird_motion.c: bird_patch_cut() / bird_patch_find()
 *   4. bird_rules.c: bird_start() / bird_goes() / bird_step() / bird_answer() / bird_stays() / bird_proven() / bird_trial()
 *   5. bird_link.h: 16-byte DRAM anchor fail-closed behavior, 64B-aligned combined heap layout, seqlock
 */
#define Z8_BIRD_AF_HOST_TEST 1
#define V71R7_HOST_TEST 1

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../modules/bird-af/rules/bird_rules.c"
#include "../modules/bird-af/rules/bird_focus.c"
#ifdef __aarch64__          /* NEON */
#include "../modules/bird-af/rules/bird_motion.c"
#endif
#include "../modules/bird-af/bird_link.h"

/* Host-side backing storage required under Z8_BIRD_AF_HOST_TEST / V71R7_HOST_TEST */
Z8NfControlState z8_nf_host_ctrl;
Z8FpF2State z8_fp_f2_host_state;
struct bird_anchor z8_bird_host_anchor;
struct bird_memory z8_bird_host_memory;
struct bird_pictures z8_bird_host_pictures;
uint32_t z8_bird_host_ms;

static void test_math_ex_and_share(void)
{
    static const double ex_xs[] = {
        -1e9, -10000.0, -750.0, -711.0, -710.0, -700.001, -700.0, -699.9,
        -100.0, -10.0, -1.0, 0.0, 1.0, 10.0, 100.0, 699.9, 700.0,
        700.001, 710.0, 711.0, 750.0, 1000.0, 1420.0, 10000.0, 1e9
    };
    double prev = -1.0;

    for (size_t i = 0; i < sizeof(ex_xs) / sizeof(ex_xs[0]); i++) {
        double x = ex_xs[i];
        double v = ex(x);
        assert(isfinite(v));
        assert(v >= 0.0);
        assert(v >= prev);
        if (x < -700.0)
            assert(v == 0.0);
        if (x >= -700.0)
            assert(v > 0.0);
        prev = v;
    }
    assert(fabs(ex(0.0) - 1.0) < 1e-12);
    assert(fabs(ex(1.0) - exp(1.0)) < 1e-12);
    assert(fabs(ex(-1.0) - exp(-1.0)) < 1e-12);
    assert(ex(700.0) > 1e303 && isfinite(ex(700.0)));
    assert(ex(710.0) > ex(700.0) && isfinite(ex(710.0)));
    assert(ex(10000.0) == ex(750.0) && isfinite(ex(10000.0)));
    assert(ex(NAN) == 0.0);

    static const double sh_xs[] = {
        -1e9, -10000.0, -1420.0, -750.0, -711.0, -710.0, -709.0, -700.0,
        -699.9, -50.0, -10.0, -1.0, 0.0, 1.0, 10.0, 50.0, 699.9, 700.0,
        709.0, 710.0, 711.0, 750.0, 1420.0, 10000.0, 1e9
    };
    prev = -1.0;
    for (size_t i = 0; i < sizeof(sh_xs) / sizeof(sh_xs[0]); i++) {
        double x = sh_xs[i];
        double v = share(x);
        assert(isfinite(v));
        assert(v >= 0.0 && v <= 1.0);
        assert(v >= prev);
        if (x <= -700.0)
            assert(v == 0.0);
        if (x >= 700.0)
            assert(v == 1.0);
        prev = v;
    }
    assert(fabs(share(0.0) - 0.5) < 1e-12);
    assert(fabs(share(1.0) + share(-1.0) - 1.0) < 1e-12);
    assert(fabs(share(10.0) + share(-10.0) - 1.0) < 1e-12);
    assert(share(NAN) == 0.0);

    /* Dense sweep across [-1500, +1500] checking monotonicity and no sign-flip */
    prev = 0.0;
    for (int step = -3000; step <= 3000; step++) {
        double x = step * 0.5;
        double v = share(x);
        assert(isfinite(v));
        assert(v >= 0.0 && v <= 1.0);
        assert(v >= prev);
        prev = v;
    }
    printf("PASS: test_math_ex_and_share\n");
}

static void check_filter(const struct bird_focus *f, const double *out)
{
    assert(isfinite(out[0]) && isfinite(out[1]));
    assert(isfinite(f->is.x) && isfinite(f->is.v) && isfinite(f->is.xv) && isfinite(f->off));
    assert(isfinite(f->is.xx) && f->is.xx >= 0.0 && isfinite(f->is.vv) && f->is.vv >= 0.0);
}

static void test_focus_duplicate_timestamps_and_read(void)
{
    struct bird_focus f;
    double out[2] = { 0.0, 0.0 };

    bird_focus_start(&f);
    bird_lens(&f, 5.6, 0.1);
    bird_follow_start(&f);
    assert(bird_in_focus(&f, 1000.0, 0.0, 0) == 0);

    /* 1. The first reading is the order */
    bird_follow(&f, 1000.0, 0.0, 0, 1e12, out);
    check_filter(&f, out);
    assert(out[0] == 0.0 && out[1] == 0.0);

    /* 2. Multiple large-jump readings at identical timestamp ms = 1033.0 */
    for (int i = 0; i < 6; i++) {
        bird_follow(&f, 1033.0, out[0], (5000 + i * 1000) * 256, 1e12, out);
        check_filter(&f, out);
    }
    assert(bird_in_focus(&f, 1033.0, out[0] / 256.0, 0) == 0);

    /* 3. Backward timestamp (ms < f.t) must not produce negative variance or NaN */
    bird_follow(&f, 1020.0, out[0], 5500 * 256, 1e12, out);
    check_filter(&f, out);

    /* 4. A bird that flies away steadily is followed at its speed (3 m/s on the image side).  It is in focus where the lens is with it once its place is known: by readings of four cells (36 um), not by those of a single one (72 um) */
    for (int four = 0; four < 2; four++) {
        bird_follow_start(&f);
        f.spread = four ? 36.0 : 72.0;
        for (int i = 0; i <= 30; i++) {
            bird_follow(&f, 2000.0 + i * 33.0, out[0] + out[1] * 33.0, (1000 + i * 99) * 256, 1e12, out);
            check_filter(&f, out);
        }
        assert(fabs(out[0] / 256.0 - (1000 + 30 * 99)) < 40.0);
        assert(fabs(out[1] / 256.0 - 3.0) < 0.5);
        assert(bird_in_focus(&f, 2990.0, out[0] / 256.0, 0) == four);
    }
    assert(bird_in_focus(&f, 2990.0, out[0] / 256.0 + 100.0, 1) == 0);          /* 13 um for each f-number */
    assert(bird_in_focus(&f, 4000.0, out[0] / 256.0, 1) == 0);          /* too old */

    /* A gap in the readings keeps the order going */
    bird_follow(&f, 3023.0, out[0] + out[1] * 33.0, BIRD_INVALID, 1e12, out);
    check_filter(&f, out);

    /* 5. Exercise bird_read() with synthetic 29x17 phase cells + degenerate box */
    int d[CELLS];
    unsigned char rank[CELLS];
    struct bird_box body = { 0.40, 0.40, 0.60, 0.60 };
    struct bird_box aim = { 0.46, 0.44, 0.54, 0.52 };
    for (int y = 0; y < CELLS_Y; y++) {
        for (int x = 0; x < CELLS_X; x++) {
            int idx = y * CELLS_X + x;
            int on_bird = (x >= 11 && x <= 17 && y >= 6 && y <= 10);
            d[idx] = on_bird ? 1000 * 256 : 4000 * 256;
            rank[idx] = 0;
        }
    }
    bird_focus_start(&f);
    int r1 = bird_read(&f, 1000.0, 1, BIRD_HEAD, &body, &aim, d, rank, 2000 * 256);
    assert(r1 != BIRD_INVALID);
    assert(abs(r1 - 1000 * 256) < 100 * 256);

    /* Degenerate zero-size box must not NaN/crash */
    struct bird_box zero_box = { 0.50, 0.50, 0.50, 0.50 };
    (void)bird_read(&f, 1000.0, 2, BIRD_HEAD, &zero_box, &zero_box, d, rank, 1000 * 256);
    assert(isfinite(f.spread) && isfinite(f.noise));

    /* Without any cell the first reading is that of the camera, and later there is none */
    for (int i = 0; i < CELLS; i++)
        d[i] = BIRD_INVALID;
    bird_focus_start(&f);
    assert(bird_read(&f, 1000.0, 1, BIRD_HEAD, &body, &aim, d, rank, 1234) == 1234);
    bird_follow(&f, 1000.0, 0.0, 1234, 1e12, out);
    assert(bird_read(&f, 1000.0, 1, BIRD_HEAD, &body, &aim, d, rank, 1234) == BIRD_INVALID);

    /* The last picture shows the ground alone where those before had the bird, and the cell in the corner reads nothing: there is no bird, and an end to the search for it */
    struct bird_box corner_box = { 0.0, 0.0, 0.25, 0.25 };
    bird_focus_start(&f);
    for (int k = 0; k < 5; k++) {
        for (int i = 0; i < CELLS; i++)
            d[i] = !i ? BIRD_INVALID : k < 4 && i % CELLS_X < 8 && i / CELLS_X < 5 ? 1000 * 256 : 4000 * 256;
        int r = bird_read(&f, 1000.0 + k * 16.0, 1, BIRD_HEAD, &corner_box, &corner_box, d, rank, 0);
        assert(r == BIRD_INVALID || abs(r - 1000 * 256) < 100 * 256 || k == 4);
        bird_follow(&f, 1000.0 + k * 16.0, 0.0, r, 1e12, out);
    }

    printf("PASS: test_focus_duplicate_timestamps_and_read\n");
}

#ifdef __aarch64__
static void fill_textured_luma(uint8_t *buf, int w, int h, int shift_x, int shift_y)
{
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sx = x - shift_x;
            int sy = y - shift_y;
            unsigned v = 128u;
            /* Multi-frequency deterministic texture (non-periodic across patch window) */
            int dx = sx - w / 2;
            int dy = sy - h / 2;
            int r2 = dx * dx + dy * dy;
            v = (unsigned)(128 + ((sx * 7 + sy * 13) & 31) - 16);
            if (((sx / 5) ^ (sy / 7)) & 1)
                v += 32;
            if (r2 < 24 * 24)
                v += 60;
            if (dx > -6 && dx < 6 && dy > -14 && dy < 2)
                v = 20;
            if (v > 255)
                v = 255;
            buf[y * w + x] = (uint8_t)v;
        }
    }
}

static void test_motion_patch(void)
{
    struct bird_patch *patch = (struct bird_patch *)calloc(1, sizeof(*patch));
    uint8_t *img0 = (uint8_t *)calloc(BIRD_OWN_W * BIRD_OWN_H, 1);
    uint8_t *img1 = (uint8_t *)calloc(BIRD_OWN_W * BIRD_OWN_H, 1);
    assert(patch && img0 && img1);

    /* 1. bird_patch_cut + bird_patch_find on shifted textured image */
    fill_textured_luma(img0, BIRD_OWN_W, BIRD_OWN_H, 0, 0);
    fill_textured_luma(img1, BIRD_OWN_W, BIRD_OWN_H, 6, -4);
    struct bird_plane p0 = { .y = img0, .w = BIRD_OWN_W, .h = BIRD_OWN_H, .stride = BIRD_OWN_W, .x0 = 0, .y0 = 0, .sx = BIRD_OWN_W, .sy = BIRD_OWN_H };
    struct bird_plane p1 = { .y = img1, .w = BIRD_OWN_W, .h = BIRD_OWN_H, .stride = BIRD_OWN_W, .x0 = 0, .y0 = 0, .sx = BIRD_OWN_W, .sy = BIRD_OWN_H };
    struct bird_point at = { 0.5, 0.5 }, to = { 0.0, 0.0 };

    bird_patch_cut(patch, &p0, at, 0.12);
    double fit = bird_patch_find(patch, &p1, at, (struct bird_point){ 0.0, 0.0 }, &to);
    assert(isfinite(fit) && fit > 0.85);
    assert(isfinite(to.x) && isfinite(to.y));
    double err_x_px = fabs((to.x - at.x) * BIRD_OWN_W - 6.0);
    double err_y_px = fabs((to.y - at.y) * BIRD_OWN_H - (-4.0));
    assert(err_x_px < 2.0 && err_y_px < 2.0);

    /* 2. Edge/corner cuts must not OOB-read or divide-by-zero in taps() */
    struct bird_point corners[4] = { { 0.0, 0.0 }, { 1.0, 0.0 }, { 0.0, 1.0 }, { 1.0, 1.0 } };
    for (int i = 0; i < 4; i++) {
        bird_patch_cut(patch, &p0, corners[i], 0.10);
        double f_corner = bird_patch_find(patch, &p1, corners[i], (struct bird_point){ 0.0, 0.0 }, &to);
        assert(isfinite(f_corner) && isfinite(to.x) && isfinite(to.y));
    }

    free(img1);
    free(img0);
    free(patch);
    printf("PASS: test_motion_patch\n");
}
#else
static void test_motion_patch(void) { printf("SKIP: test_motion_patch (needs an AArch64 host)\n"); }
#endif

static void make_test_net(struct bird_net *net)
{
    memset(net, 0, sizeof(*net));
    net->tag = BIRD_NET_TAG;
    net->version = BIRD_NET_VERSION;
    for (int c = 0; c < 6; c++) {
        net->keep[0][c] = 450;
        net->keep[1][c] = 350;
        net->first[c] = 400;
    }
    /* Finder & examiner log-odds weights (in hundredths) */
    net->finder_says[0] = -250;
    net->finder_says[1] = 300;
    net->finder_says[2] = 80;
    net->finder_says[3] = 20;
    net->examiner_says[0] = -150;
    net->examiner_says[1] = 280;
    net->examiner_says[2] = 150;
    net->examiner_says[3] = 80;
}

static void test_rules_lifecycle(void)
{
    struct bird *s = (struct bird *)calloc(1, sizeof(*s));
    struct bird_net net;
    assert(s);
    make_test_net(&net);

    bird_start(s, &net, BIRD_AUTO, 2);
    s->held = 1;

    struct bird_view win = { 0.0, 0.0, 1.0 };
    int trial_seen = 0;
    int proven_seen = 0;

    for (int k = 0; k < 24; k += 2) {
        struct bird_hit finder_hits[3] = {
            { .cls = 4, .out = 0, .score = 720.0, .b = { 0.35, 0.35, 0.55, 0.65 } },
            { .cls = 1, .out = 0, .score = 860.0, .b = { 0.42, 0.36, 0.50, 0.46 } },
            { .cls = 2, .out = 0, .score = 880.0, .b = { 0.45, 0.39, 0.47, 0.42 } },
        };

        bird_window(s);
        assert(isfinite(s->out[0]) && isfinite(s->out[1]) && isfinite(s->out[2]));

        bird_step(s, win, finder_hits, 3, 1000 + 50 * k);

        /* Exercise bird_trial while nothing is held */
        if (s->obj < 0 && bird_trial(s, k + 1, 30.0)) {
            trial_seen = 1;
            assert(isfinite(s->out[1]) && isfinite(s->out[2]) && isfinite(s->out[3]) && isfinite(s->out[4]));
        }

        if (bird_aim(s)) {
            struct bird_hit exam_hits[3] = {
                { .cls = 4, .out = 0, .score = 920.0, .b = { 0.35, 0.35, 0.55, 0.65 } },
                { .cls = 1, .out = 0, .score = 900.0, .b = { 0.42, 0.36, 0.50, 0.46 } },
                { .cls = 2, .out = 0, .score = 910.0, .b = { 0.45, 0.39, 0.47, 0.42 } },
            };
            bird_answer(s, exam_hits, 3, 1000 + 50 * k);
        }

        /* Between-turn step of the image tracker + between-turn examiner look */
        if (s->obj >= 0) {
            const struct bird_box before = s->pool[s->obj].b;

            bird_goes(s, 1, (struct bird_point){ 0.001, -0.001 });
            assert(fabs(s->pool[s->obj].b.x0 - before.x0 - 0.001) < 1e-9 && fabs(s->pool[s->obj].b.y1 - before.y1 + 0.001) < 1e-9);
        }
        if (bird_between(s)) {
            struct bird_hit exam_hits[3] = {
                { .cls = 4, .out = 0, .score = 920.0, .b = { 0.35, 0.35, 0.55, 0.65 } },
                { .cls = 1, .out = 0, .score = 900.0, .b = { 0.42, 0.36, 0.50, 0.46 } },
                { .cls = 2, .out = 0, .score = 910.0, .b = { 0.45, 0.39, 0.47, 0.42 } },
            };
            bird_answer(s, exam_hits, 3, 1050 + 50 * k);
        }

        if (bird_proven(s))
            proven_seen = 1;
    }

    assert(s->obj >= 0);
    assert(proven_seen == 1);
    assert(bird_proven(s) == 1);
    assert(bird_stays(s) == 1);
    assert(bird_in_area(s, s->pool[s->obj].b) == 1);
    /* The head of all looks is the one that is shown */
    assert(s->part[BIRD_BODY].on && s->part[BIRD_HEAD].on);

    /* A bird that neither network sees any more is let go, also when the examiner never answers */
    struct bird *gone = (struct bird *)malloc(sizeof(*gone));
    assert(gone);
    for (int answers = 0; answers < 2; answers++) {
        int n = 0;

        *gone = *s;
        while (gone->obj >= 0 && n < 90) {
            bird_step(gone, win, 0, 0, 2200 + 100 * n);
            if (bird_aim(gone) && answers)
                bird_answer(gone, 0, 0, 2200 + 100 * n);
            if (bird_between(gone) && answers)
                bird_answer(gone, 0, 0, 2250 + 100 * n);
            n++;
        }
        assert(gone->obj < 0);
    }
    free(gone);

    /* Now test bird_again() resets lock cleanly and bird_trial() can fire on weak candidate */
    bird_again(s);
    assert(s->obj == -1);
    assert(bird_proven(s) == 0);
    for (int k = 0; k < 6; k += 2) {
        struct bird_hit weak_hits[1] = {
            { .cls = 4, .out = 0, .score = 450.0, .b = { 0.20, 0.20, 0.35, 0.40 } },
        };
        bird_step(s, win, weak_hits, 1, 3000 + 50 * k);
        if (s->obj < 0 && bird_trial(s, k + 1, 30.0))
            trial_seen = 1;
    }
    assert(trial_seen == 1);

    free(s);
    printf("PASS: test_rules_lifecycle\n");
}

static void test_anchor_and_fail_closed(void)
{
    assert(sizeof(struct bird_anchor) == 16u);
    assert(BIRD_ANCHOR_VA == UINT64_C(0x0A1171D380));
    assert(BIRD_HEAP_PLANE_OFF == 0u);
    assert(BIRD_HEAP_PLANE_SIZE == (size_t)BIRD_OWN_W * (size_t)BIRD_OWN_H);
    assert((BIRD_HEAP_MEM_OFF & 63u) == 0u);
    assert((BIRD_HEAP_PIC_OFF & 63u) == 0u);
    assert(BIRD_HEAP_PIC_OFF >= BIRD_HEAP_MEM_OFF + sizeof(struct bird_memory));
    assert(BIRD_HEAP_LEAST_BYTES == BIRD_HEAP_PIC_OFF + BIRD_HEAP_PIC_SIZE);
    assert((BIRD_HEAP_STACK_OFF & 15u) == 0u && BIRD_HEAP_STACK_OFF >= BIRD_HEAP_LEAST_BYTES);
    assert((BIRD_HEAP_OLDER_OFF & 63u) == 0u && BIRD_HEAP_OLDER_OFF >= BIRD_HEAP_STACK_OFF + BIRD_HEAP_STACK_SIZE);
    assert(BIRD_HEAP_TOTAL_BYTES == BIRD_HEAP_OLDER_OFF + BIRD_HEAP_PLANE_SIZE);

    /* Uninitialized anchor fails closed cleanly */
    memset(&z8_bird_host_anchor, 0, sizeof(z8_bird_host_anchor));
    assert(bird_mem() == NULL);
    assert(bird_pics(bird_mem()) == NULL);
    assert(bird_runs() == 0);

    /* Publish memory pointer via release semantics */
    memset(&z8_bird_host_memory, 0, sizeof(z8_bird_host_memory));
    memset(&z8_bird_host_pictures, 0, sizeof(z8_bird_host_pictures));
    __atomic_store_n(&z8_bird_host_anchor.mem_ptr, (uint64_t)(uintptr_t)&z8_bird_host_memory, __ATOMIC_RELEASE);
    __atomic_store_n(&z8_bird_host_anchor.magic, BIRD_ANCHOR_MAGIC, __ATOMIC_RELEASE);
    assert(bird_mem() == &z8_bird_host_memory);
    assert(bird_pics(bird_mem()) == &z8_bird_host_pictures);

    /* Seqlock put/get round-trip */
    struct bird_wanted in_w = { .seq = 0, .x = 192, .y = 128, .scale = 512 };
    struct bird_wanted out_w = { 0 };
    bird_put(&z8_bird_host_memory.wanted, &in_w, sizeof(in_w));
    assert(bird_get(&out_w, &z8_bird_host_memory.wanted, sizeof(out_w)) == 1);
    assert(out_w.x == 192 && out_w.y == 128 && out_w.scale == 512 && (out_w.seq & 1u) == 0u);

    printf("PASS: test_anchor_and_fail_closed\n");
}

int main(void)
{
    test_math_ex_and_share();
    test_focus_duplicate_timestamps_and_read();
    test_motion_patch();
    test_rules_lifecycle();
    test_anchor_and_fail_closed();
    printf("ALL BIRD-AF HOST TESTS PASSED\n");
    return 0;
}
