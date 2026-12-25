/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * C20 pre-capture: which frames of a half-press are kept.
 *
 * Plain logic, no firmware address; tests/test_c20_precapture_host.c runs it.
 *
 * Every photo of a session is stamped when it is submitted to the still
 * pipeline.  The gate in front of the image processing asks for a verdict:
 *
 *   KEEP  exposed in [full press - pre, full release) of any full press
 *   HOLD  no press covers it yet, and one still could
 *   DROP  no press can cover it any more
 *
 * A photo without a stamp is not ours and is always kept.
 *
 * Times are 64-bit counts of cntvct >> 4 (1.5 MHz), so nothing wraps however
 * long the half-press lasts.  The stamps store the low 32 bits only and are
 * valid for C20_STAMP_MAX.
 *
 * Writers: edges come from the shutter-line interrupt (one core), stamps from
 * the submit function (under the firmware's submit mutex).  Readers take no
 * lock; each record is complete before the word that publishes it.
 */
#ifndef C20_WINDOW_H
#define C20_WINDOW_H

#include <stdint.h>

#define C20_MS(ms)      ((uint64_t)(ms) * 1500u)
#define C20_EXPOSURE    C20_MS(75)              /* exposure -> submit */
#define C20_STAMP_MAX   C20_MS(60000)           /* an older stamp belongs to nothing alive */
#define C20_WINDOWS     15u
#define C20_STAMPS      140u

#ifndef C20_BARRIER
#define C20_BARRIER()   __asm__ volatile("dmb ish" ::: "memory")
#endif

typedef struct { uint64_t from, to; } c20_window;        /* `to` is valid once the window is closed */

typedef struct {
    uint32_t count;             /* full presses so far, the ring keeps the last C20_WINDOWS */
    uint32_t open;              /* the newest window has no end yet */
    c20_window at[C20_WINDOWS];
} c20_presses;

typedef struct { uint32_t key, time; } c20_stamp;        /* key 0: empty */

typedef struct {
    c20_stamp at[C20_STAMPS];
} c20_stamps;

enum { C20_KEEP = 0, C20_HOLD = 1, C20_DROP = 2 };

static inline void c20_press(volatile c20_presses *p, uint64_t now, uint64_t pre)
{
    uint32_t n = p->count;

    if (p->open) return;
    p->at[n % C20_WINDOWS].from = now > pre ? now - pre : 0;
    C20_BARRIER();
    p->open = 1;
    C20_BARRIER();
    p->count = n + 1u;
}

static inline void c20_release(volatile c20_presses *p, uint64_t now)
{
    if (!p->open || !p->count) return;
    p->at[(p->count - 1u) % C20_WINDOWS].to = now;
    C20_BARRIER();
    p->open = 0;
}

static inline int c20_covered(const volatile c20_presses *p, uint64_t t)
{
    uint32_t open = p->open, n, left, k;

    C20_BARRIER();
    n = p->count;
    C20_BARRIER();
    left = n < C20_WINDOWS ? n : C20_WINDOWS;
    for (k = 1; k <= left; k++) {
        const volatile c20_window *w = &p->at[(n - k) % C20_WINDOWS];

        if (t < w->from) continue;
        if ((k == 1u && open) || t < w->to) return 1;
    }
    return 0;
}

/* `live`: the half-press that took the photo is still held, so a press may come. */
static inline uint32_t c20_verdict(const volatile c20_presses *p, uint64_t t, uint64_t now, uint64_t pre, int live)
{
    if (c20_covered(p, t)) return C20_KEEP;
    if (live && now < t + pre) return C20_HOLD;
    /* A press recorded since the first look starts at or after `now`, so it
     * covers t only if t was still young enough; look once more for the edge
     * that arrived between the caller's clock and the first look. */
    return c20_covered(p, t) ? C20_KEEP : C20_DROP;
}

/* Stamp slot of a photo, or C20_STAMPS. */
static inline uint32_t c20_stamp_find(const volatile c20_stamps *s, uint32_t key)
{
    uint32_t k;

    for (k = 0; k < C20_STAMPS && s->at[k].key != key; k++) {}
    return k;
}

static inline void c20_stamp_drop(volatile c20_stamps *s, uint32_t key)
{
    uint32_t k = c20_stamp_find(s, key);

    if (k < C20_STAMPS) s->at[k].key = 0;
}

/* Replaces an older stamp of the same job; takes a free slot, or the oldest. */
static inline void c20_stamp_put(volatile c20_stamps *s, uint32_t key, uint64_t t)
{
    uint32_t k, best = 0, age = 0, now = (uint32_t)t;

    for (k = 0; k < C20_STAMPS; k++) {
        uint32_t have = s->at[k].key, old = now - s->at[k].time;

        if (have == key) { best = k; break; }
        if (!have) old = UINT32_MAX;
        if (old > age) { age = old; best = k; }
    }
    s->at[best].key = 0;
    C20_BARRIER();
    s->at[best].time = now;
    C20_BARRIER();
    s->at[best].key = key;
}

/* 1 and the time of the photo, or 0 when it has no stamp or an outdated one. */
static inline int c20_stamp_get(const volatile c20_stamps *s, uint32_t key, uint64_t now, uint64_t *t)
{
    uint32_t k = c20_stamp_find(s, key), ago;

    if (k == C20_STAMPS) return 0;
    C20_BARRIER();
    ago = (uint32_t)now - s->at[k].time;
    if (ago > C20_STAMP_MAX || ago > now) return 0;
    *t = now - ago;
    return 1;
}

#endif
