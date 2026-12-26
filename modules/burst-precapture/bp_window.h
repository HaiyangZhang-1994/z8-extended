/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * CL / CH pre-capture: which frames of a half-press are kept.
 *
 * Plain logic, no firmware address; tests/test_burst_precapture_host.c runs it.
 *
 * Every photo of a session is stamped when it is submitted to the still
 * pipeline.  The gate in front of the image processing asks for a verdict:
 *
 *   KEEP  the exposure ended after full press - pre and began before the
 *         release, of any full press
 *   HOLD  no press covers it yet, and one still could
 *   DROP  no press can cover it any more
 *
 * A photo without a stamp is not ours and is always kept.
 *
 * Times are 64-bit counts of cntvct >> 4 (1.5 MHz), so nothing wraps however
 * long the half-press lasts.  The stamps store the low 32 bits only and are
 * valid for BP_STAMP_MAX.
 *
 * Writers: edges come from the shutter-line interrupt (one core), stamps from
 * the submit function (under the firmware's submit mutex).  Readers take no
 * lock; each record is complete before the word that publishes it.
 */
#ifndef BP_WINDOW_H
#define BP_WINDOW_H

#include <stdint.h>

#define BP_MS(ms)      ((uint64_t)(ms) * 1500u)
#define BP_EXPOSURE    BP_MS(75)              /* exposure -> submit */
#define BP_STAMP_MAX   BP_MS(60000)           /* an older stamp belongs to nothing alive */
#define BP_WINDOWS     15u
#define BP_STAMPS      140u

#ifndef BP_BARRIER
#define BP_BARRIER()   __asm__ volatile("dmb ish" ::: "memory")
#endif

typedef struct { uint64_t from, to; } bp_window;
#define BP_NO_END      (UINT64_MAX / 2u)      /* `to` until the release */

typedef struct {
    uint32_t count;             /* full presses so far, the ring keeps the last BP_WINDOWS */
    uint32_t open;              /* the newest window has no end yet */
    bp_window at[BP_WINDOWS];
} bp_presses;

typedef struct { uint32_t key, time; } bp_stamp;        /* key 0: empty */

typedef struct {
    bp_stamp at[BP_STAMPS];
} bp_stamps;

enum { BP_KEEP = 0, BP_HOLD = 1, BP_DROP = 2 };

static inline void bp_press(volatile bp_presses *p, uint64_t now, uint64_t pre)
{
    uint32_t n = p->count;

    if (p->open) return;
    p->at[n % BP_WINDOWS].from = now > pre ? now - pre : 0;
    p->at[n % BP_WINDOWS].to = BP_NO_END;
    BP_BARRIER();
    p->count = n + 1u;                                  /* publishes the window */
    p->open = 1;
}

static inline void bp_release(volatile bp_presses *p, uint64_t now)
{
    if (!p->open || !p->count) return;
    p->at[(p->count - 1u) % BP_WINDOWS].to = now;
    p->open = 0;
}

/* The waiting photos are unprocessed RAW frames, and the buffer takes 21 of them
 * (FX): where the time of d3 needs more than this many, 0.5 s is used (1 s at
 * 20 frames per second).  That goes by the speed alone: a slow shutter may slow
 * the burst down, but it can get faster again during the half-press.  The other
 * way round a window always reaches back to the last frame, so that every full
 * press keeps one, however slow the burst. */
#define BP_WAITING_MAX  15u

static inline uint32_t bp_window_ms(uint32_t pre, uint32_t speed, uint32_t exposure)
{
    uint32_t frame = 1000u / speed;

    if (pre > BP_WAITING_MAX * frame + 100u) pre = 500;
    if (frame < exposure) frame = exposure;
    return pre > frame + 50u ? pre : frame + 50u;
}

/* `t` = end of the exposure, which took `took` at most. */
static inline int bp_covered(const volatile bp_presses *p, uint64_t t, uint64_t took)
{
    uint32_t n = p->count, left, k;

    BP_BARRIER();
    left = n < BP_WINDOWS ? n : BP_WINDOWS;
    for (k = 1; k <= left; k++) {
        const volatile bp_window *w = &p->at[(n - k) % BP_WINDOWS];

        if (t < w->from) continue;
        if (t < w->to + took) return 1;
    }
    return 0;
}

/* `live`: the half-press that took the photo is still held, so a press may come. */
static inline uint32_t bp_verdict(const volatile bp_presses *p, uint64_t t, uint64_t took, uint64_t now, uint64_t pre, int live)
{
    if (bp_covered(p, t, took)) return BP_KEEP;
    if (live && now < t + pre) return BP_HOLD;
    /* A press recorded since the first look starts at or after `now`, so it
     * covers t only if t was still young enough; look once more for the edge
     * that arrived between the caller's clock and the first look. */
    return bp_covered(p, t, took) ? BP_KEEP : BP_DROP;
}

/* Stamp slot of a photo, or BP_STAMPS. */
static inline uint32_t bp_stamp_find(const volatile bp_stamps *s, uint32_t key)
{
    uint32_t k;

    for (k = 0; k < BP_STAMPS && s->at[k].key != key; k++) {}
    return k;
}

static inline void bp_stamp_drop(volatile bp_stamps *s, uint32_t key)
{
    uint32_t k = bp_stamp_find(s, key);

    if (k < BP_STAMPS) s->at[k].key = 0;
}

/* Replaces an older stamp of the same job; takes a free slot, or the oldest. */
static inline void bp_stamp_put(volatile bp_stamps *s, uint32_t key, uint64_t t)
{
    uint32_t k, best = 0, age = 0, now = (uint32_t)t;

    for (k = 0; k < BP_STAMPS; k++) {
        uint32_t have = s->at[k].key, old = now - s->at[k].time;

        if (have == key) { best = k; break; }
        if (!have) old = UINT32_MAX;
        if (old > age) { age = old; best = k; }
    }
    s->at[best].key = 0;
    BP_BARRIER();
    s->at[best].time = now;
    BP_BARRIER();
    s->at[best].key = key;
}

/* 1 and the time of the photo, or 0 when it has no stamp or an outdated one: then
 * nothing says that no press covers it, and it is kept. */
static inline int bp_stamp_get(const volatile bp_stamps *s, uint32_t key, uint64_t now, uint64_t *t)
{
    uint32_t k = bp_stamp_find(s, key), ago;

    if (k == BP_STAMPS) return 0;
    BP_BARRIER();
    ago = (uint32_t)now - s->at[k].time;
    if (ago > BP_STAMP_MAX || ago > now) return 0;
    *t = now - ago;
    return 1;
}

#endif
