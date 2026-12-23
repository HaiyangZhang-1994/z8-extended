/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * What the tasks of the camera tell each other about birds, and where the
 * module keeps its memory.
 *
 *   recognition   bird_hits    the finder's hits       -> looks
 *   recognition   bird_window  the next look of it     <- window
 *   worker, CPU 1 bird_task.c  rules and examiner      -> window, target
 *   focus         bird_lens    phase cells, lens       <- target, -> rest
 *   display       bird_packet  the frame on the bird   <- target
 *
 * Every piece has one writer.  A reader copies it and looks at the count
 * before and after; nobody waits, nobody locks.
 */
#ifndef BIRD_LINK_H
#define BIRD_LINK_H

#include <stddef.h>
#include <stdint.h>

#include "rules/bird.h"
#include "z8_bird_af.h"
#include "z8_nf_shared.h"

#define BIRD_SUBJECT 5u                 /* the subject setting */
#define BIRD_HITS 16
#define BIRD_NONE_MS 500u               /* a worker silent for so long has stopped: the stock firmware goes on */

struct bird_look_hit { int32_t cls, score, x, y, w, h; };          /* middle and size, px of 384 x 256 */

/* One look of the finder. */
struct bird_looks {
    uint32_t seq, number, held, n;      /* `number` goes up by one; AF-ON */
    uint32_t picture, result;           /* the picture that the hits lie in, by the count of the live view; the same by that of the recognition */
    int64_t x, y, scale;                /* the window: origin in px of 384 x 256 and size, 1/1024 */
    struct bird_look_hit hit[BIRD_HITS];
};

/* What the camera asks a look for. */
struct bird_asked { uint32_t seq; int32_t area, x, y; };          /* AF area of the firmware; AF point, px */

struct bird_wanted { uint32_t seq; int32_t x, y, scale; };          /* the next look: middle, px; share of the picture, 1/1024 */

/* What the focus and the display go by. */
enum { BIRD_FREE, BIRD_HELD, BIRD_TRIED };          /* no bird; the bird; a candidate for the focus */
struct bird_target {
    uint32_t seq, run, beat, area;      /* `run`: goes up at every start; `beat`: ms of the last turn */
    int32_t kind, id, k, sighted;
    uint32_t ms, shown;                 /* when the picture was taken in which all this lies; the bird that the display shows with these parts, or 0 */
    int32_t vx, vy;                     /* the way of the bird, 1/65536 px of 384 x 256 per ms */
    struct bird_box body, aim;
    struct { int32_t on, score; int16_t x, y, w, h; } part[BIRD_PARTS];          /* px of 384 x 256 */
};

struct bird_lens_state {
    uint32_t run, rest;                 /* start of the worker that this belongs to; 1: the bird has just been lost, no candidate yet */
    int32_t t, had, good, tried, fresh, lost;          /* ms: last reading, last one with the bird in focus, and for how long it was */
    double z, v;                        /* last order, um x 256 and per ms */
    struct bird_target target;
};

/* Where the lens is.  It counts in steps of its own, more of them towards the camera; the rules count um along the light, more of them away from it. */
struct bird_lens_place {
    int32_t steps, focal, ours, blind;  /* last place and focal length as the firmware has them; 1: it goes by our order; ms: since when there is no distance, or 0 */
    double um;                          /* the same place, um x 256 */
};

struct bird_cut { int32_t k; double half; unsigned char t[PATCH * PATCH]; };          /* a patch, and the picture that it comes from */

/* The last places of one bird, the newest last: count and ms of the picture, and how far it has gone since the first. */
enum { BIRD_PATH = 8 };
struct bird_path { int32_t of, n; uint32_t seq[BIRD_PATH], ms[BIRD_PATH]; struct bird_point at[BIRD_PATH], now, step; };

struct bird_shown { double x, y, w, h, ax, ay; int32_t on, score, k, apart; };          /* a part on the display, and the turn that last saw it; 1: a look has seen it so far away from there */

struct bird_work {                      /* the worker's own */
    uint32_t on, epoch, run, area, number, used;          /* networks in place, since which wake; starts so far; AF area; last look of the finder; AF-ON has been pressed */
    uint32_t seq, done, tried, paused;  /* last picture; ms: last turn, last try to load, last failure of the examiner */
    int32_t k;                          /* this turn */
    struct bird_point body, gone;       /* where that was, and how far the bird had gone by then */
    struct bird_path path;
    struct bird_shown shown[BIRD_PARTS];
    int32_t shown_of, sure;             /* the bird on the display; the last turn that held it when it was proven */
    int32_t side, turned;               /* the eye on the display, and how many looks in a row have called it the other one */
    struct bird_net net;
};

/* 0x4099C000: the rules, the focus and the messages; 0x40B20000: the pictures. */
struct bird_seen { uint32_t number, picture; };          /* a picture by the count of the recognition and by that of the live view */
enum { BIRD_SEEN = 16 };
struct bird_memory {
    uint32_t off;                       /* set by the menu */
    struct bird_looks looks;
    struct bird_asked asked;
    struct bird_wanted wanted;
    struct bird_target target;
    struct bird_lens_state lens;
    struct bird_work work;
    struct bird rules;
    struct bird_focus focus;
    struct bird_lens_place place;
    struct bird_seen seen[BIRD_SEEN];
    uint32_t nseen;
};
struct bird_pictures { struct bird_sight sight; struct bird_patch patch; struct bird_cut part, whole; };          /* the last two: of the part by which the bird is followed, and of its body */

/* The memory lies in free pages of the firmware image.  They are used through their cached address alone. */
extern char z8_bird_memory[], z8_bird_pictures[];
#define BIRD_CACHED UINT64_C(0xDCF600000)
#define BIRD ((struct bird_memory *)((uintptr_t)z8_bird_memory + BIRD_CACHED))
#define BIRD_PICTURES ((struct bird_pictures *)((uintptr_t)z8_bird_pictures + BIRD_CACHED))
_Static_assert(sizeof(struct bird_memory) <= 0x14000, "bird memory 0x4099C000..0x409B0000");
_Static_assert(sizeof(struct bird_pictures) <= 0x23000, "bird pictures 0x40B20000..0x40B43000");

static inline uint32_t bird_ms(void)
{
    uint64_t c, f;

    __asm__ volatile("mrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0" : "=r"(c), "=r"(f));
    return (uint32_t)(c / ((f ? f : 24000000u) / 1000u));
}

/* Words after the first one, which counts: odd while they are written. */
static inline void bird_put(void *to, const void *from, unsigned bytes)
{
    volatile uint32_t *t = (volatile uint32_t *)to;
    const uint32_t *f = (const uint32_t *)from;
    uint32_t seq = t[0] | 1u;

    __atomic_store_n(t, seq, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (unsigned i = 1; i < bytes / 4u; i++)
        t[i] = f[i];
    __atomic_store_n(t, seq + 1u, __ATOMIC_RELEASE);
}

static inline int bird_get(void *to, const void *from, unsigned bytes)
{
    uint32_t *t = (uint32_t *)to;
    const volatile uint32_t *f = (const volatile uint32_t *)from;

    for (int i = 0; i < 4; i++) {
        uint32_t seq = __atomic_load_n(f, __ATOMIC_ACQUIRE);

        if (!seq || seq & 1u)
            continue;
        for (unsigned j = 1; j < bytes / 4u; j++)
            t[j] = f[j];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(f, __ATOMIC_RELAXED) == seq) {
            t[0] = seq;
            return 1;
        }
    }
    return 0;
}

/* How far the bird has gone at `now` along one side of the picture, px of 384 x 256: a turn is older than what the camera shows and measures.  Not further than it can be foretold. */
static inline int bird_gone(const struct bird_target *t, int32_t v, uint32_t now)
{
    int32_t ms = (int32_t)(now - t->ms);

    return (v * (ms < -60 ? -60 : ms > 120 ? 120 : ms) + 32768) >> 16;
}

/* The same for the middle of a part, which stays in the picture. */
static inline int bird_now(const struct bird_target *t, int at, int32_t v, uint32_t now, int size)
{
    at += bird_gone(t, v, now);
    return at < 0 ? 0 : at >= size ? size - 1 : at;
}

/* The worker is at it.  Its beat may be younger than the time read here. */
static inline int bird_runs(void)
{
    const volatile struct bird_target *t = &BIRD->target;

    return t->run && z8_bird_af_on() && (int32_t)(bird_ms() - t->beat) < (int32_t)BIRD_NONE_MS;
}

#endif
