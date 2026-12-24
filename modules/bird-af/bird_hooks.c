/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Birds: three calls of the stock firmware go through here, each at the one
 * place where its work changes hands.
 *
 *   0x40FE9E8C  the hits of the finder reach the track manager
 *   0x4103C954  the window of the next look is made
 *   0x40E11440  a distance has become an order to the lens, and is about to be
 *               called in focus or not
 *
 * The stock routine always runs too; while the module is off or has nothing
 * to say, nothing around it is touched.
 *
 * Whole numbers only (-mgeneral-regs-only -mstrict-align clean): the focus
 * thread's floating-point order math lives in z8_bird_lens_order() inside
 * bird_task.c.
 */
#include "bird_link.h"
#include "z8_faceprio_abi.h"

typedef uint64_t (*stock_call)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
#define STOCK(at) ((stock_call)(uintptr_t)(at))
#define REST uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g, uintptr_t h

static inline int32_t word(uintptr_t at) { return *(const volatile int32_t *)at; }
static inline int64_t wide(uintptr_t at) { return *(const volatile int64_t *)at; }
static inline int half(uintptr_t at) { return *(const volatile int16_t *)at; }
static inline int in_dram(uintptr_t at) { return (at >= 0xA00000000u && at < 0xA80000000u) || (at >= 0xE00000000u && at < 0xE80000000u); }
static inline int bird_imax(int a, int b) { return b > a ? b : a; }
static inline int bird_imin(int a, int b) { return b < a ? b : a; }

/* ---- the hits of the finder ---- */

enum { PICTURE = 0x10, HITS_AT = 0x48, SLOT = 0x148, NUMBER = 0x140, HIT = 0x20, AF_ON = 0xFC, RESULT = 0x2D0, WINDOW = 0x2F0, OF_HITS = 0x310, SCORE = 990 };
#define TAPPED (*(const volatile uint32_t *)(uintptr_t)(Z8_FACEPRIO_STATE_VA + offsetof(z8_faceprio_state_t, l0_tap)) & ~1u)          /* count of the live view: goes up by two with each picture */
static const struct { uint8_t slot, name, cls; } NAMES[6] = { { 7, 6, 0 }, { 6, 7, 1 }, { 11, 8, 2 }, { 10, 9, 3 }, { 7, 10, 4 }, { 14, 11, 5 } };          /* where the firmware keeps the six classes of the network */
static const uint8_t OF_PART[BIRD_PARTS] = { 0, 1, 3, 2 };          /* line of NAMES for body, head, right and left eye */

/* Which picture of the live view had this number.  The recognition has a picture three earlier than the display. */
enum { EARLIER = 3 * 2 };
static uint32_t picture_of(const struct bird_memory *m, uint32_t number)
{
    const uint32_t last = TAPPED;
    const struct bird_seen *best = 0;

    for (int i = 0; i < BIRD_SEEN; i++) {
        const struct bird_seen *q = m->seen + i;

        if (q->picture && (int32_t)(number - q->number) >= 0 && number - q->number < 256u && (!best || (int32_t)(q->number - best->number) > 0))
            best = q;
    }
    return best && (int32_t)(last - best->picture) > EARLIER ? best->picture + EARLIER : last;
}

/* Takes the hits of this look for the rules.  The stock firmware comes by with every picture, twice for one look while AF runs: what lies there the second time is what `hand_on` has left. */
static void take(struct bird_memory *m, uintptr_t in, uintptr_t hits)
{
    const uint32_t result = (uint32_t)word(in + RESULT);
    struct bird_looks l;

    if (result && result == m->looks.result)
        return;
    l.result = result;
    l.picture = picture_of(m, result);
    l.number = m->looks.number + 1u;
    l.held = *(const volatile uint8_t *)(in + AF_ON) != 0;
    l.x = wide(in + WINDOW);
    l.y = wide(in + WINDOW + 8);
    l.scale = wide(in + WINDOW + 16);
    l.n = 0;
    for (int i = 0; i < 6; i++) {
        uintptr_t s = hits + NAMES[i].slot * SLOT;
        int n = word(s + NUMBER);

        for (uintptr_t q = s; n-- > 0 && q < s + NUMBER && l.n < BIRD_HITS; q += HIT)
            if (word(q + 0x1C) == NAMES[i].name)
                l.hit[l.n++] = (struct bird_look_hit){ NAMES[i].cls, word(q + 0x14), word(q), word(q + 4), word(q + 8), word(q + 12) };
    }
    if (l.scale > 0 && l.scale <= 1024)
        bird_put(&m->looks, &l, sizeof l);
}

/* The track manager gets the one bird that the rules hold, and nothing else. */
static void hand_on(uintptr_t hits, const struct bird_target *t)
{
    for (int i = 0; i < 6; i++)
        *(volatile int32_t *)(hits + NAMES[i].slot * SLOT + NUMBER) = 0;
    for (int i = 0; i < BIRD_PARTS && t->shown; i++) {
        uintptr_t s = hits + NAMES[OF_PART[i]].slot * SLOT;
        const int32_t v[8] = { bird_inside(t->part[i].x, 384), bird_inside(t->part[i].y, 256), t->part[i].w, t->part[i].h, -1, SCORE, NAMES[OF_PART[i]].slot, NAMES[OF_PART[i]].name };

        if (!t->part[i].on)
            continue;
        for (int j = 0; j < 8; j++)
            ((volatile int32_t *)s)[j] = v[j];
        *(volatile int32_t *)(s + NUMBER) = 1;
    }
}

uint64_t z8_bird_hits(uintptr_t in, uintptr_t b, REST)
{
    struct bird_memory *m = bird_mem();

    if (m) {
        uintptr_t hits = (uintptr_t)wide(in + HITS_AT);
        struct bird_target t;

        if (z8_bird_af_on())
            m->seen[m->nseen++ % BIRD_SEEN] = (struct bird_seen){ (uint32_t)word(in + PICTURE), TAPPED };
        if (bird_runs_m(m) && in_dram(hits)) {
            if ((uintptr_t)wide(in + OF_HITS) == hits)
                take(m, in, hits);
            if (bird_get(&t, &m->target, sizeof t) && t.area)
                hand_on(hits, &t);
        }
    }
    return STOCK(0x40FEEDF4)(in, b, c, d, e, f, g, h);
}

/* ---- the window of the next look ---- */

/* One side of the window: `n` px of the look, `size` px of the picture, `of` px of the source.  Hands back where it begins in the source, and how many px of the look it fills. */
static int side(int at, int64_t scale, int n, int size, int of, int *step, int *fills)
{
    int64_t end = at + (scale * n / 1024) / 2, begin, last;
    int from;

    end = end >= size ? size - 1 : end;
    begin = end - scale * n / 1024 + 1;
    from = (int)((begin < 0 ? 0 : begin) * of / 2 / size) * 2;
    *step = bird_imax((int)(scale * 256 * of / size / 1024), 256);
    last = (int64_t)*step * (n - 1) / 256;
    if (from + last + 1 >= of)
        from = bird_imax((int)(of - 2 - last) & ~1, 0);
    *fills = from + last + 1 < of ? n : (int)(((of - 1 - from) * 256 - 256) / *step + 1) & ~1;
    return from;
}

uint64_t z8_bird_window(uintptr_t in, uintptr_t out, REST)
{
    uint64_t r = STOCK(0x410B4ECC)(in, out, c, d, e, f, g, h);
    struct bird_memory *m = bird_mem();
    int of_w, of_h, w, t, step[2], n[2], x, y;
    struct bird_asked a;
    struct bird_wanted q;
    volatile int64_t *map;
    int64_t scale;

    if (!m || !z8_bird_af_on() || word(in + 8) != (int)BIRD_SUBJECT)
        return r;
    a = (struct bird_asked){ .area = word(in), .x = half(in + 0x14), .y = half(in + 0x16), .w = half(in + 0x10), .h = half(in + 0x12) };
    bird_put(&m->asked, &a, sizeof a);
    of_w = half(0xA047CE260);
    of_h = half(0xA047CE268);
    w = half(in + 0x32);
    t = half(in + 0x34);
    map = (volatile int64_t *)(uintptr_t)wide(out + 0x18);
    if (!r || !map || w <= 0 || t <= 0 || of_w <= 0 || of_h <= 0 || !bird_runs_m(m) || !m->target.area || !bird_get(&q, &m->wanted, sizeof q))
        return r;
    scale = bird_imin(bird_imax(q.scale, bird_imax((1024 * w + of_w - 1) / of_w, (1024 * t + of_h - 1) / of_h)), 1024);
    x = side(q.x, scale, w, w, of_w, step, n);
    y = side(q.y, scale, t, t, of_h, step + 1, n + 1);
    *(volatile uint16_t *)out = (uint16_t)x;
    *(volatile uint16_t *)(out + 2) = (uint16_t)y;
    *(volatile uint16_t *)(out + 8) = (uint16_t)step[0];
    *(volatile uint16_t *)(out + 10) = (uint16_t)step[1];
    *(volatile uint16_t *)(out + 12) = (uint16_t)n[0];
    *(volatile uint16_t *)(out + 14) = (uint16_t)n[1];
    map[0] = (int64_t)x * w * 1024 / of_w;
    map[1] = (int64_t)y * t * 1024 / of_h;
    map[2] = scale;
    return r;
}

/* ---- the order to the lens ---- */

/*
 * In focus or not, in place of the answer of 0x40E11A50, which asks only
 * whether the lens stands where the reading is and not whether the bird was
 * read.  The green frame, the dot in the finder and the release (a1, a2) go by
 * it.  The caller reads it again after this call: from its own frame, 0x38
 * behind `in`; from the place that 0x10 names; and only with the byte of the
 * lens state that says a reading came.
 */
enum { VERDICT = 0x38, VERDICT_AT = 0x10, STATE_OF = 0x18, READING = 0x78, READING_OTHER = 0x70, IN_FOCUS = 1, OUT_OF_FOCUS = 2 };

static void call_focused(uintptr_t in, int focused)
{
    const int32_t v = focused ? IN_FOCUS : OUT_OF_FOCUS;
    uintptr_t at = (uintptr_t)wide(in + VERDICT_AT);

    *(volatile int32_t *)(in + VERDICT) = v;
    if (in_dram(at))
        *(volatile int32_t *)at = v;
    *(volatile uint8_t *)(in + (*(const volatile uint8_t *)(in + STATE_OF) ? READING_OTHER : READING)) = 1;
}

uint64_t z8_bird_lens(uintptr_t in, uintptr_t b, REST)
{
    struct bird_memory *m = bird_mem();
    int focused = -1;
    uint64_t r;

    if (m && bird_runs_m(m) && m->target.area)
        focused = z8_bird_lens_order(m, in, (uintptr_t)wide(in + 8));
    r = STOCK(0x40E0F660)(in, b, c, d, e, f, g, h);
    if (focused >= 0)
        call_focused(in, focused);
    return r;
}
