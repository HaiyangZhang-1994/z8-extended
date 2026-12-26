/* SPDX-License-Identifier: GPL-3.0-only */
/* CL / CH pre-capture: windows, stamps and the verdicts of a half-press, against a plain model. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BP_BARRIER() ((void)0)
#include "bp_window.h"

#define TICK  BP_MS(50)

static void windows(void)
{
    static bp_presses p;
    const uint64_t s = BP_MS(1000), pre = BP_MS(500);

    assert(!bp_covered(&p, s, 0));
    bp_release(&p, s);                                 /* a release without a press */
    assert(p.count == 0);
    bp_press(&p, 10 * s, pre);
    assert(!bp_covered(&p, 10 * s - pre - 1, 0) && bp_covered(&p, 10 * s - pre, 0));
    assert(bp_covered(&p, 4000000000000ull, 0));          /* open: everything after it */
    bp_press(&p, 11 * s, pre);                         /* the line bounces */
    assert(p.count == 1);
    bp_release(&p, 12 * s);
    assert(bp_covered(&p, 12 * s - 1, 0) && !bp_covered(&p, 12 * s, 0));
    for (unsigned k = 0; k < 40; k++) {
        bp_press(&p, (20 + 2 * k) * s, pre);
        bp_release(&p, (21 + 2 * k) * s);
    }
    for (unsigned k = 0; k < 40; k++)
        assert(bp_covered(&p, (20 + 2 * k) * s, 0) == (k >= 40 - BP_WINDOWS));
    assert(!bp_covered(&p, 97 * s + s / 4, 0));           /* between two presses */

    /* An exposure of 100 ms that began before the release counts, one that began after it does not. */
    memset(&p, 0, sizeof p);
    bp_press(&p, 10 * s, pre);
    bp_release(&p, 11 * s);
    assert(bp_covered(&p, 11 * s + BP_MS(99), BP_MS(100)) && !bp_covered(&p, 11 * s + BP_MS(100), BP_MS(100)));

    /* A press is half recorded: until its count is there only the older windows count. */
    memset(&p, 0, sizeof p);
    bp_press(&p, 10 * s, pre);
    bp_release(&p, 11 * s);
    p.open = 1;
    p.at[1].from = 12 * s;
    p.at[1].to = BP_NO_END;
    assert(!bp_covered(&p, 11 * s + s / 2, 0) && !bp_covered(&p, 13 * s, 0));
    p.count = 2;
    assert(!bp_covered(&p, 11 * s + s / 2, 0) && bp_covered(&p, 13 * s, 0));

    memset(&p, 0, sizeof p);
    assert(bp_verdict(&p, 10 * s, 0, 10 * s + pre - 1, pre, 1) == BP_HOLD);
    assert(bp_verdict(&p, 10 * s, 0, 10 * s + pre, pre, 1) == BP_DROP);
    assert(bp_verdict(&p, 10 * s, 0, 10 * s, pre, 0) == BP_DROP);
    bp_press(&p, 10 * s + pre, pre);
    assert(bp_verdict(&p, 10 * s, 0, 99 * s, pre, 0) == BP_KEEP);
}

/* What d3 becomes at each speed of CL and CH. */
static void times(void)
{
    static const unsigned d3[3] = { 300, 500, 1000 };

    for (unsigned speed = 1; speed <= 20; speed++)
        for (unsigned k = 0; k < 3; k++) {
            unsigned ms = bp_window_ms(d3[k], speed, 1), frame = 1000 / speed;

            assert(ms >= frame + 50);                   /* reaches back to the last frame */
            assert(ms / frame <= 16);                   /* fits the buffer */
            assert(ms == d3[k] || ms == frame + 50 || (speed > 16 && k == 2 && ms == 500));
        }
    assert(bp_window_ms(1000, 15, 1) == 1000 && bp_window_ms(1000, 20, 1) == 500);
    assert(bp_window_ms(300, 5, 1) == 300 && bp_window_ms(300, 1, 1) == 1050);
    for (unsigned took = 1; took <= 125; took++) {      /* the shutter speed does not lift the limit */
        assert(bp_window_ms(1000, 20, took) == 500 && bp_window_ms(1000, 15, took) == 1000);
        assert(bp_window_ms(300, 20, took) == 300);
    }
}

static void stamps(void)
{
    static bp_stamps s;
    const uint64_t now = 0x1FFFFFF00ull;                /* close to a carry of the low word */
    uint64_t t = 0;

    assert(!bp_stamp_get(&s, 7, now, &t));
    bp_stamp_put(&s, 7, now);
    assert(bp_stamp_get(&s, 7, now + 0x200, &t) && t == now);
    bp_stamp_put(&s, 7, now + 0x100);                  /* the job's memory is used again */
    assert(bp_stamp_get(&s, 7, now + 0x200, &t) && t == now + 0x100);
    assert(!bp_stamp_get(&s, 7, now + 0x101 + BP_STAMP_MAX, &t));
    bp_stamp_drop(&s, 7);
    bp_stamp_drop(&s, 7);
    assert(!bp_stamp_get(&s, 7, now + 0x200, &t));

    for (uint32_t k = 1; k <= BP_STAMPS + 5; k++) bp_stamp_put(&s, k, now + k);
    for (uint32_t k = 1; k <= BP_STAMPS + 5; k++)      /* full: the oldest go, and count as not ours */
        assert(bp_stamp_get(&s, k, now + 1000, &t) == (k > 5) && (k <= 5 || t == now + k));
}

/* A half-press of `seconds` with random full presses.  Photos come at `speed`
 * and leave the gate in order, asked at every tick and edge as in the camera. */
static unsigned half_press(uint64_t start, unsigned seconds, unsigned pre_ms, unsigned speed, unsigned seed, int presses, unsigned *kept)
{
    static bp_presses p;
    static bp_stamps s;
    static uint64_t taken[1 << 17], from[4096], to[4096];
    static uint8_t got[1 << 17];
    const uint64_t pre = BP_MS(pre_ms), end = start + BP_MS(1000) * seconds, step = BP_MS(5), frame = BP_MS(1000 / speed / 5 * 5);
    unsigned n = 0, head = 0, waiting = 0, edges = 0;
    int down = 0;
    uint64_t edge;

    srand(seed);
    memset(&p, 0, sizeof p);
    memset(&s, 0, sizeof s);
    edge = presses ? start + BP_MS(rand() % 5000) : UINT64_MAX;
    for (uint64_t now = start; now < end + BP_MS(500); now += step) {
        int live = now < end, look = (now - start) % TICK == 0;

        if (live && now >= edge) {
            if (!down) { bp_press(&p, now, pre); from[edges] = now > pre ? now - pre : 0; to[edges++] = UINT64_MAX; }
            else { bp_release(&p, now); to[edges - 1] = now; }
            down = !down;
            edge = now + BP_MS(down ? 20 + rand() % 3000 : 100 + rand() % 8000);
            look = 1;
        }
        if (now >= end && down) { bp_release(&p, now); to[edges - 1] = now; down = 0; }
        if (live && (now - start) % frame == 0) {
            taken[n] = now;
            bp_stamp_put(&s, (n % 200) + 1, now);
            n++;
            look = 1;
        }
        while (look && head < n) {
            uint64_t t;
            uint32_t v;

            assert(bp_stamp_get(&s, (head % 200) + 1, now, &t) && t == taken[head]);
            v = bp_verdict(&p, t, 0, now, pre, live);
            if (v == BP_HOLD) break;
            got[head] = v == BP_KEEP;
            bp_stamp_drop(&s, (head % 200) + 1);
            head++;
        }
        if (n - head > waiting) waiting = n - head;
    }
    assert(head == n && n >= seconds * speed);
    *kept = 0;
    for (unsigned k = 0; k < n; k++) {
        int want = 0;

        for (unsigned e = 0; e < edges && !want; e++) want = taken[k] >= from[e] && taken[k] < to[e];
        assert(got[k] == want);
        *kept += want;
    }
    return waiting;
}

int main(void)
{
    static const unsigned d3[3] = { 300, 500, 1000 }, speeds[6] = { 1, 3, 5, 10, 15, 20 };
    unsigned kept;

    windows();
    times();
    stamps();
    for (unsigned f = 0; f < 6; f++)
        for (unsigned k = 0; k < 3; k++) {
            unsigned pre = bp_window_ms(d3[k], speeds[f], 1), most = pre * speeds[f] / 1000 + 2;

            /* An hour without a full press, over the wrap of a 32-bit count (47.7 min): nothing is
             * kept and never more photos wait than the pre-capture time holds. */
            assert(half_press(BP_MS(1000), 3600, pre, speeds[f], 1, 0, &kept) <= most && !kept);
            for (unsigned seed = 0; seed < 20; seed++) {
                unsigned waiting = half_press(0xFFFFFFFFull - BP_MS(20000), 60, pre, speeds[f], seed, 1, &kept);

                assert(waiting <= most && kept);
            }
        }
    puts("CL / CH pre-capture: windows, times, stamps, 18 hours of half-press, 360 random sessions: ok");
    return 0;
}
