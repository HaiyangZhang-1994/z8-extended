/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * What the tasks of the camera tell each other about birds, and where the
 * module keeps its memory.
 *
 *   recognition   bird_hits    the finder's hits       -> looks
 *   recognition   bird_window  the next look of it     <- window
 *   worker, CPU 1 bird_task.c  the rules               -> window, target, a look of the examiner
 *   examiner, CPU 2 bird_task.c  its network           <- that look, -> its hits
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
struct bird_asked { uint32_t seq; int32_t area, x, y, w, h; };          /* AF area of the firmware; its middle and size, px of 384 x 256 */

struct bird_wanted { uint32_t seq; int32_t x, y, scale; };          /* the next look: middle, px; share of the picture, 1/1024 */

/* What the focus and the display go by. */
enum { BIRD_FREE, BIRD_HELD, BIRD_TRIED };          /* no bird; the bird; a candidate for the focus */
enum { BIRD_PAST = 4, BIRD_PAST_MS = 16 };
struct bird_target {
    uint32_t seq, run, beat, area;      /* `run`: goes up at every start; `beat`: ms of the last turn */
    int32_t kind, id, k;
    uint32_t ms, shown;                 /* when the picture was taken in which all this lies; the bird that the display shows with these parts, or 0 */
    int32_t blur, by;                   /* how far out of focus the examiner sees the bird, 1/1000 of its length; the part that decides frame and focus: BIRD_EYE_R for either eye, BIRD_HEAD or BIRD_BODY */
    uint32_t till;                      /* ms: until then that part counts as being in its box */
    struct bird_box body, aim;
    struct { int32_t on, score; int16_t x, y, w, h; } part[BIRD_PARTS];          /* px of 384 x 256 */
    struct bird_point past[BIRD_PAST];  /* how far the bird has gone in the last 16, 32, 48 and 64 ms before that picture, as the image tracker saw it */
};

struct bird_lens_state {
    uint32_t run, rest;                 /* start of the worker that this belongs to; 1: the bird has just been lost, no candidate yet */
    int32_t t, had, good, tried, fresh, lost;          /* ms: last reading, last one with the bird in focus, and for how long it was */
    int32_t of, since;                  /* the held bird, and since when, ms */
    double z, v;                        /* last order, um x 256 and per ms */
    struct bird_target target;
};

/* Where the lens is.  It counts in steps of its own, more of them towards the camera; the rules count um along the light, more of them away from it. */
struct bird_lens_place {
    int32_t steps, focal, ours, blind;  /* last place and focal length as the firmware has them; 1: it goes by our order; ms: since when there is no distance, or 0 */
    double um;                          /* the same place, um x 256 */
    int32_t focused;                    /* 1: the bird is in focus */
};

/* The part of the bird by which the image tracker goes: when a network saw it, and when the last picture was taken that showed it; where it was there, its way per ms, and how far the frame has gone on without it since. */
struct bird_cut { int32_t on; uint32_t ms, was; struct bird_point at, speed, gone; double half; unsigned char t[PATCH * PATCH]; };

/* The way of the held bird through the last pictures, all of it seen by the image tracker, the newest last: count and time of the picture, and how far the bird has gone since the first. */
enum { BIRD_PATH = 8 };
struct bird_path { int32_t of, n; uint32_t seq[BIRD_PATH], ms[BIRD_PATH]; struct bird_point at[BIRD_PATH]; };

/* A part on the display. */
struct bird_shown {
    double x, y, w, h;                  /* middle and size, px */
    int32_t on, score;
    int32_t in;                         /* that look saw it in the frame as it stood then */
    uint32_t ms;                        /* when a look last showed it */
    int32_t open;                       /* the looks since, which have missed it */
    double saw, not;                    /* those that showed it, and those that missed it while it was there */
    double lean[4], apart;              /* how far the last ones lie off it, with their sign and without */
};

/* One look of the examiner: the worker asks, the examiner's task answers.  `state` says whose turn it is, and nobody else touches the rest. */
enum { EXAM_FREE, EXAM_ASKED, EXAM_DONE };
struct bird_exam {
    uint32_t state;
    int32_t task;                       /* its number; 0: not made yet; below 0: there is none, and the worker does its work */
    uint32_t picture;                   /* that the look shows, by the count of the live view */
    int32_t x, y, w, h, n;              /* the look, px of 384 x 256; hits, below 0: no answer */
    uint64_t mem;                       /* work memory of the second accelerator, with the look in it */
    struct bird_hit hit[BIRD_HITS];
};

struct bird_work {                      /* the worker's own */
    uint32_t on, epoch, run, area, number, used;          /* networks in place, since which wake; starts so far; AF area; last look of the finder; AF-ON has been pressed */
    uint32_t seq, done, tried, paused;  /* last picture; ms: last turn, last try to load, last failure of the examiner */
    uint32_t kept[2], took[2];          /* the pictures in our two planes, 0: none, and when they were taken, ms */
    int32_t planes, newest;             /* how many there are; the one with the newer picture */
    uint32_t looked;                    /* ms: last look of the finder */
    int32_t k, due;                     /* this turn; 1: a look of the finder that the examiner has not been asked about */
    uint32_t heard, apart;              /* the picture of the last look of the finder, and how many lie between it and the one before */
    struct bird_path path;
    struct bird_shown shown[BIRD_PARTS];
    int32_t shown_of, side;             /* the bird on the display, and which of its eyes */
    uint32_t sure;                      /* when the part that decides was last certain to be in its box, ms */
    struct bird_net net;
};

/* The worker's shared state and pictures live in one 64B-aligned cached heap
 * block allocated on CPU 1 via z8_fp_bird_get_picture_room().  A 16-byte fixed
 * DRAM anchor at 0x0A1171D380 (strictly between C2V1 @ D340..D37F and CVT1 @
 * D800) holds the menu off-flag and the published cached pointer. */
struct bird_seen { uint32_t number, picture; };          /* a picture by the count of the recognition and by that of the live view */
enum { BIRD_SEEN = 16 };
struct bird_memory {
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
    struct bird_exam exam;
};
struct bird_pictures { struct bird_patch patch; struct bird_cut part; };

#define BIRD_ANCHOR_VA     UINT64_C(0x0A1171D380)  /* 16 B (0xD380..0xD38F), boot-zeroed DRAM */
#define BIRD_ANCHOR_MAGIC  UINT32_C(0x31464142)    /* 'BAF1' */

struct bird_anchor {
    uint32_t magic;      /* +0x00: BIRD_ANCHOR_MAGIC once mem_ptr is published */
    uint32_t off_flag;   /* +0x04: 0 = enabled (boot default), 1 = disabled by menu */
    uint64_t mem_ptr;    /* +0x08: 64B-aligned cached VA of struct bird_memory (0 until init) */
};
_Static_assert(sizeof(struct bird_anchor) == 16u, "bird_anchor must be 16 B");
_Static_assert(BIRD_ANCHOR_VA >= Z8_NF_C2_VIDEO_STATE_VA + 64u, "bird_anchor overlaps C2V1");
_Static_assert(BIRD_ANCHOR_VA + sizeof(struct bird_anchor) <= Z8_NF_CV_THRESH_STATE_VA, "bird_anchor overlaps CVT1");

/* Single combined 64B-aligned cached heap layout:
 *   [0]                   : OWN_W * OWN_H luma picture plane (221,184 B, 64B-aligned)
 *   [BIRD_HEAP_MEM_OFF]   : struct bird_memory               (64B-aligned)
 *   [BIRD_HEAP_PIC_OFF]   : struct bird_pictures             (64B-aligned)
 *   [BIRD_HEAP_STACK_OFF] : stack of the examiner's task
 *   [BIRD_HEAP_OLDER_OFF] : the picture before
 * Without room for the last two the worker does the examiner's work itself. */
enum { BIRD_OWN_W = 576, BIRD_OWN_H = 384 };
#define BIRD_ALIGN64(n)       (((size_t)(n) + 63u) & ~(size_t)63u)
#define BIRD_HEAP_PLANE_OFF   ((size_t)0u)
#define BIRD_HEAP_PLANE_SIZE  BIRD_ALIGN64((size_t)BIRD_OWN_W * (size_t)BIRD_OWN_H)
#define BIRD_HEAP_MEM_OFF     (BIRD_HEAP_PLANE_OFF + BIRD_HEAP_PLANE_SIZE)
#define BIRD_HEAP_MEM_SIZE    BIRD_ALIGN64(sizeof(struct bird_memory))
#define BIRD_HEAP_PIC_OFF     (BIRD_HEAP_MEM_OFF + BIRD_HEAP_MEM_SIZE)
#define BIRD_HEAP_PIC_SIZE    BIRD_ALIGN64(sizeof(struct bird_pictures))
#define BIRD_HEAP_STACK_OFF   (BIRD_HEAP_PIC_OFF + BIRD_HEAP_PIC_SIZE)
#define BIRD_HEAP_STACK_SIZE  ((size_t)32768u)
#define BIRD_HEAP_OLDER_OFF   (BIRD_HEAP_STACK_OFF + BIRD_HEAP_STACK_SIZE)
#define BIRD_HEAP_LEAST_BYTES ((uint32_t)BIRD_HEAP_STACK_OFF)
#define BIRD_HEAP_TOTAL_BYTES ((uint32_t)(BIRD_HEAP_OLDER_OFF + BIRD_HEAP_PLANE_SIZE))

_Static_assert(sizeof(struct bird_looks) % 4u == 0u, "bird_looks size");
_Static_assert(sizeof(struct bird_asked) % 4u == 0u, "bird_asked size");
_Static_assert(sizeof(struct bird_wanted) % 4u == 0u, "bird_wanted size");
_Static_assert(sizeof(struct bird_target) % 4u == 0u, "bird_target size");

#ifdef Z8_BIRD_AF_HOST_TEST
extern struct bird_anchor z8_bird_host_anchor;
extern struct bird_memory z8_bird_host_memory;
extern struct bird_pictures z8_bird_host_pictures;
extern uint32_t z8_bird_host_ms;

static inline volatile struct bird_anchor *bird_anchor(void) { return &z8_bird_host_anchor; }
static inline uint32_t bird_ms(void) { return z8_bird_host_ms; }
#else
static inline volatile struct bird_anchor *bird_anchor(void) { return (volatile struct bird_anchor *)(uintptr_t)BIRD_ANCHOR_VA; }

static inline uint32_t bird_ms(void)
{
    uint64_t c, f;

    __asm__ volatile("mrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0" : "=r"(c), "=r"(f));
    return (uint32_t)(c / ((f ? f : 24000000u) / 1000u));
}
#endif

static inline struct bird_memory *bird_mem(void)
{
    const volatile struct bird_anchor *a = bird_anchor();

    if (__atomic_load_n(&a->magic, __ATOMIC_ACQUIRE) != BIRD_ANCHOR_MAGIC)
        return (struct bird_memory *)0;
    return (struct bird_memory *)(uintptr_t)__atomic_load_n(&a->mem_ptr, __ATOMIC_ACQUIRE);
}

static inline struct bird_pictures *bird_pics(struct bird_memory *m)
{
#ifdef Z8_BIRD_AF_HOST_TEST
    return m ? &z8_bird_host_pictures : (struct bird_pictures *)0;
#else
    return m ? (struct bird_pictures *)((uint8_t *)m + BIRD_HEAP_MEM_SIZE) : (struct bird_pictures *)0;
#endif
}

/* Focus-task lens order helper (FP/double math runs in bird_task.c so bird_hooks.c stays 100% scalar).  1: the bird is in focus, 0: it is not, below 0: the stock firmware leads the lens, and judges. */
int z8_bird_lens_order(struct bird_memory *m, uintptr_t in, uintptr_t me);

/* The work of the examiner's task (bird_task.c): the look that the worker has asked for; 0: there is none. */
int z8_bird_af_exam(void);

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

/* The middle of a part stays in the picture. */
static inline int bird_inside(int at, int size) { return at < 0 ? 0 : at >= size ? size - 1 : at; }

/* The worker is at it.  Its beat may be younger than the time read here. */
static inline int bird_runs_m(const struct bird_memory *m)
{
    if (!m)
        return 0;
    const volatile struct bird_target *t = &m->target;

    return t->run && z8_bird_af_on() && (int32_t)(bird_ms() - t->beat) < (int32_t)BIRD_NONE_MS;
}

static inline int bird_runs(void)
{
    return bird_runs_m(bird_mem());
}

#endif
