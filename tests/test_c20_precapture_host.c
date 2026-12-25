/* SPDX-License-Identifier: GPL-3.0-only */
/* C20 pre-capture: windows, stamps and the verdicts of a half-press, against a plain model. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define C20_BARRIER() ((void)0)
#include "c20_window.h"

#define FRAME C20_MS(50)
#define TICK  C20_MS(50)

static void windows(void)
{
    static c20_presses p;
    const uint64_t s = C20_MS(1000), pre = C20_MS(500);

    assert(!c20_covered(&p, s));
    c20_release(&p, s);                                 /* a release without a press */
    assert(p.count == 0);
    c20_press(&p, 10 * s, pre);
    assert(!c20_covered(&p, 10 * s - pre - 1) && c20_covered(&p, 10 * s - pre));
    assert(c20_covered(&p, 4000000000000ull));          /* open: everything after it */
    c20_press(&p, 11 * s, pre);                         /* the line bounces */
    assert(p.count == 1);
    c20_release(&p, 12 * s);
    assert(c20_covered(&p, 12 * s - 1) && !c20_covered(&p, 12 * s));
    for (unsigned k = 0; k < 40; k++) {
        c20_press(&p, (20 + 2 * k) * s, pre);
        c20_release(&p, (21 + 2 * k) * s);
    }
    for (unsigned k = 0; k < 40; k++)
        assert(c20_covered(&p, (20 + 2 * k) * s) == (k >= 40 - C20_WINDOWS));
    assert(!c20_covered(&p, 97 * s + s / 4));           /* between two presses */

    memset(&p, 0, sizeof p);
    assert(c20_verdict(&p, 10 * s, 10 * s + pre - 1, pre, 1) == C20_HOLD);
    assert(c20_verdict(&p, 10 * s, 10 * s + pre, pre, 1) == C20_DROP);
    assert(c20_verdict(&p, 10 * s, 10 * s, pre, 0) == C20_DROP);
    c20_press(&p, 10 * s + pre, pre);
    assert(c20_verdict(&p, 10 * s, 99 * s, pre, 0) == C20_KEEP);
}

static void stamps(void)
{
    static c20_stamps s;
    const uint64_t now = 0x1FFFFFF00ull;                /* close to a carry of the low word */
    uint64_t t = 0;

    assert(!c20_stamp_get(&s, 7, now, &t));
    c20_stamp_put(&s, 7, now);
    assert(c20_stamp_get(&s, 7, now + 0x200, &t) && t == now);
    c20_stamp_put(&s, 7, now + 0x100);                  /* the job's memory is used again */
    assert(c20_stamp_get(&s, 7, now + 0x200, &t) && t == now + 0x100);
    assert(!c20_stamp_get(&s, 7, now + 0x101 + C20_STAMP_MAX, &t));
    c20_stamp_drop(&s, 7);
    c20_stamp_drop(&s, 7);
    assert(!c20_stamp_get(&s, 7, now + 0x200, &t));

    for (uint32_t k = 1; k <= C20_STAMPS + 5; k++) c20_stamp_put(&s, k, now + k);
    for (uint32_t k = 1; k <= C20_STAMPS + 5; k++)      /* full: the oldest go, and count as not ours */
        assert(c20_stamp_get(&s, k, now + 1000, &t) == (k > 5) && (k <= 5 || t == now + k));
}

/* A half-press of `seconds` with random full presses.  Photos come every 50 ms
 * and leave the gate in order, asked at every tick and edge as in the camera. */
static unsigned half_press(uint64_t start, unsigned seconds, unsigned pre_ms, unsigned seed, int presses, unsigned *kept)
{
    static c20_presses p;
    static c20_stamps s;
    static uint64_t taken[1 << 17], from[4096], to[4096];
    static uint8_t got[1 << 17];
    const uint64_t pre = C20_MS(pre_ms), end = start + C20_MS(1000) * seconds, step = C20_MS(5);
    unsigned n = 0, head = 0, waiting = 0, edges = 0;
    int down = 0;
    uint64_t edge;

    srand(seed);
    memset(&p, 0, sizeof p);
    memset(&s, 0, sizeof s);
    edge = presses ? start + C20_MS(rand() % 5000) : UINT64_MAX;
    for (uint64_t now = start; now < end + C20_MS(500); now += step) {
        int live = now < end, look = (now - start) % TICK == 0;

        if (live && now >= edge) {
            if (!down) { c20_press(&p, now, pre); from[edges] = now > pre ? now - pre : 0; to[edges++] = UINT64_MAX; }
            else { c20_release(&p, now); to[edges - 1] = now; }
            down = !down;
            edge = now + C20_MS(down ? 20 + rand() % 3000 : 100 + rand() % 8000);
            look = 1;
        }
        if (now >= end && down) { c20_release(&p, now); to[edges - 1] = now; down = 0; }
        if (live && (now - start) % FRAME == 0) {
            taken[n] = now;
            c20_stamp_put(&s, (n % 200) + 1, now);
            n++;
            look = 1;
        }
        while (look && head < n) {
            uint64_t t;
            uint32_t v;

            assert(c20_stamp_get(&s, (head % 200) + 1, now, &t) && t == taken[head]);
            v = c20_verdict(&p, t, now, pre, live);
            if (v == C20_HOLD) break;
            got[head] = v == C20_KEEP;
            c20_stamp_drop(&s, (head % 200) + 1);
            head++;
        }
        if (n - head > waiting) waiting = n - head;
    }
    assert(head == n && n == seconds * 20);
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
    static const unsigned pre[3] = { 300, 500, 1000 };
    unsigned kept;

    windows();
    stamps();
    for (unsigned k = 0; k < 3; k++) {
        /* An hour without a full press, over the wrap of a 32-bit count (47.7 min): nothing is
         * kept and never more photos wait than the pre-capture time holds. */
        assert(half_press(C20_MS(1000), 3600, pre[k], 1, 0, &kept) <= pre[k] / 50 + 1 && !kept);
        for (unsigned seed = 0; seed < 40; seed++) {
            unsigned waiting = half_press(0xFFFFFFFFull - C20_MS(20000), 60, pre[k], seed, 1, &kept);

            assert(waiting <= pre[k] / 50 + 1 && kept);
        }
    }
    puts("C20 pre-capture: windows, stamps, one hour of half-press, 120 random sessions: ok");
    return 0;
}
