/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Birds: three calls of the stock firmware go through here, each at the one
 * place where its work changes hands.
 *
 *   0x40FE9E8C  the hits of the finder reach the track manager
 *   0x4103C954  the window of the next look is made
 *   0x40E11440  a distance has become an order to the lens
 *
 * The stock routine always runs too; while the module is off or has nothing
 * to say, nothing around it is touched.
 */
#include "bird_link.h"
#include "rules/bird_math.h"

typedef uint64_t (*stock_call)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
#define STOCK(at) ((stock_call)(uintptr_t)(at))
#define REST uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g, uintptr_t h

static inline int32_t word(uintptr_t at) { return *(const volatile int32_t *)at; }
static inline int64_t wide(uintptr_t at) { return *(const volatile int64_t *)at; }
static inline int half(uintptr_t at) { return *(const volatile int16_t *)at; }
static inline int in_dram(uintptr_t at) { return (at >= 0xA00000000u && at < 0xA80000000u) || (at >= 0xE00000000u && at < 0xE80000000u); }

/* ---- the hits of the finder ---- */

enum { HITS_AT = 0x48, SLOT = 0x148, NUMBER = 0x140, HIT = 0x20, AF_ON = 0xFC, WINDOW = 0x2F0, OF_HITS = 0x310, SCORE = 990 };
static const struct { uint8_t slot, name, cls; } NAMES[6] = { { 7, 6, 0 }, { 6, 7, 1 }, { 11, 8, 2 }, { 10, 9, 3 }, { 7, 10, 4 }, { 14, 11, 5 } };          /* where the firmware keeps the six classes of the network */
static const uint8_t OF_PART[BIRD_PARTS] = { 0, 1, 3, 2 };          /* line of NAMES for body, head, right and left eye */

/* Takes the hits of this look for the rules. */
static void take(uintptr_t in, uintptr_t hits)
{
    struct bird_looks l;

    l.number = BIRD->looks.number + 1u;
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
        bird_put(&BIRD->looks, &l, sizeof l);
}

/* The track manager gets the one bird that the rules hold, and nothing else. */
static void hand_on(uintptr_t hits, const struct bird_target *t)
{
    for (int i = 0; i < 6; i++)
        *(volatile int32_t *)(hits + NAMES[i].slot * SLOT + NUMBER) = 0;
    for (int i = 0; i < BIRD_PARTS && t->kind == BIRD_HELD; i++) {
        uintptr_t s = hits + NAMES[OF_PART[i]].slot * SLOT;
        const int32_t v[8] = { t->part[i].x, t->part[i].y, t->part[i].w, t->part[i].h, -1, SCORE, NAMES[OF_PART[i]].slot, NAMES[OF_PART[i]].name };

        if (!t->part[i].on)
            continue;
        for (int j = 0; j < 8; j++)
            ((volatile int32_t *)s)[j] = v[j];
        *(volatile int32_t *)(s + NUMBER) = 1;
    }
}

uint64_t z8_bird_hits(uintptr_t in, uintptr_t b, REST)
{
    uintptr_t hits = (uintptr_t)wide(in + HITS_AT);
    struct bird_target t;

    if (bird_runs() && in_dram(hits)) {
        if ((uintptr_t)wide(in + OF_HITS) == hits)
            take(in, hits);
        if (bird_get(&t, &BIRD->target, sizeof t) && t.area)
            hand_on(hits, &t);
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
    *step = imax((int)(scale * 256 * of / size / 1024), 256);
    last = (int64_t)*step * (n - 1) / 256;
    if (from + last + 1 >= of)
        from = imax((int)(of - 2 - last) & ~1, 0);
    *fills = from + last + 1 < of ? n : (int)(((of - 1 - from) * 256 - 256) / *step + 1) & ~1;
    return from;
}

uint64_t z8_bird_window(uintptr_t in, uintptr_t out, REST)
{
    uint64_t r = STOCK(0x410B4ECC)(in, out, c, d, e, f, g, h);
    int of_w = half(0xA047CE260), of_h = half(0xA047CE268), w = half(in + 0x32), t = half(in + 0x34), step[2], n[2], x, y;
    struct bird_asked a = { .area = word(in), .x = half(in + 0x14), .y = half(in + 0x16) };
    struct bird_wanted q;
    volatile int64_t *map = (volatile int64_t *)(uintptr_t)wide(out + 0x18);
    int64_t scale;

    if (!z8_bird_af_on() || word(in + 8) != (int)BIRD_SUBJECT)
        return r;
    bird_put(&BIRD->asked, &a, sizeof a);
    if (!r || !map || w <= 0 || t <= 0 || of_w <= 0 || of_h <= 0 || !bird_runs() || !BIRD->target.area || !bird_get(&q, &BIRD->wanted, sizeof q))
        return r;
    scale = imin(imax(q.scale, imax((1024 * w + of_w - 1) / of_w, (1024 * t + of_h - 1) / of_h)), 1024);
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

enum { STATES = 0x19F0, ORDER = 0xB00, SPEED = 0xB08, PLACE = 0x1900, NEW_PRESS = 200 };
#define STATE_AT 0xA037DBF50u
#define IN_FOCUS (75 * 256)
#define FORGIVE 3000                    /* ms that the focus waits where it was when the bird is lost, and no longer than it was right */

/* The box as it lies on the 29 x 17 cells of the full sensor: the rules know those, and a smaller part of the sensor has its own. */
static struct bird_box on_cells(struct bird_box b)
{
    const volatile int32_t *q = (const volatile int32_t *)(((uintptr_t (*)(void))(uintptr_t)0x40E20E70)() + 0x1CFC);          /* middle cell and the one after it, 1/256 of 1/4096 of the picture */
    double x = q[0] / 1048576., y = q[1] / 1048576., w = q[2] / 1048576. - x, h = q[3] / 1048576. - y;
    const double W = 256 / 8256., H = 288 / 5504.;

    if (w < .01 || w > .1 || h < .02 || h > .2)
        return b;
    return (struct bird_box){ .5 + (b.x0 - x) / w * W, .5 + (b.y0 - y) / h * H, .5 + (b.x1 - x) / w * W, .5 + (b.y1 - y) / h * H };
}

/* The distance that counts now, um x 256 on the scale of the lens. */
static int distance(struct bird_lens_state *s, const struct bird_target *t, int32_t v, int32_t lens, double forecast)
{
    const volatile int32_t *d = (const volatile int32_t *)(uintptr_t)wide(0xA037D9710);
    const volatile uint8_t *q = (const volatile uint8_t *)(uintptr_t)wide(0xA037D9718);
    struct bird_box body = t->body, aim = t->aim;
    unsigned char rank[CELLS];
    int cell[CELLS];

    if (t->kind == BIRD_FREE)
        return s->rest ? BIRD_INVALID : v;
    if (!in_dram((uintptr_t)d) || !in_dram((uintptr_t)q))
        return v;
    for (int i = 0; i < CELLS; i++) {
        cell[i] = d[i] == BIRD_INVALID ? BIRD_INVALID : d[i] + lens;
        rank[i] = q[i];
    }
    body = on_cells(body);
    aim = on_cells(aim);
    return bird_read(&BIRD->focus, t->kind == BIRD_TRIED ? -t->id : t->id, &body, &aim, cell, rank, t->kind == BIRD_TRIED ? BIRD_INVALID : v, (int)forecast, s->fresh, t->sighted, t->k);
}

static void order(uintptr_t in, uintptr_t me)
{
    struct bird_lens_state *s = &BIRD->lens;
    struct bird_target *t = &s->target;
    struct bird_focus *q = &BIRD->focus;
    uintptr_t at = STATE_AT + (word(in + 0x18) & 0xFF) * (uintptr_t)STATES;
    int32_t now = word(me + 0x24), lens = -word(me + 0x20) * 256, v = word(me + 0x18), d, tried, still;
    double to[2], forecast;

    bird_get(t, &BIRD->target, sizeof *t);          /* else that of the last reading */
    if (!t->area)
        return;
    v = word(me + 0x14) || v == BIRD_INVALID ? BIRD_INVALID : v + lens;
    if (s->run != t->run || (uint32_t)(now - s->t) > NEW_PRESS) {          /* AF-ON has just been pressed */
        bird_focus_start(q);
        s->run = t->run;
        s->fresh = s->lost = 1;
        s->good = s->tried = 0;
        s->z = lens;
        s->v = 0;
        s->t = now;
    }
    forecast = s->z + s->v * (now - s->t);
    tried = t->kind == BIRD_TRIED ? t->id : 0;
    s->fresh |= tried && tried != s->tried;          /* another place: its distance counts at once */
    s->tried = tried;
    d = distance(s, t, v, lens, forecast);
    if (s->fresh && d == BIRD_INVALID) {
        s->z = forecast;
        s->v *= .9;
        still = mag(s->v) < 1;
    } else {
        if (s->fresh)
            bird_follow_start(q);
        s->fresh = 0;
        bird_follow(q, now, lens, d, to);
        s->z = to[0];
        s->v = to[1];
        still = to[0] == lens && to[1] == 0;
    }
    s->t = now;
    if (t->kind == BIRD_HELD && d != BIRD_INVALID && mag((double)d - lens) <= IN_FOCUS) {
        s->good = !s->lost && now - s->had < 500 ? s->good + now - s->had : 0;
        s->had = now;
        s->lost = 0;
    }
    *(volatile uint32_t *)&s->rest = t->kind != BIRD_HELD && !s->lost && now - s->had < imin(FORGIVE, s->good);

    *(volatile uint8_t *)(at + ORDER) = 1;
    *(volatile int32_t *)(at + SPEED) = (int32_t)-s->v;
    ((volatile int32_t *)(at + PLACE))[0] = 0;
    ((volatile int32_t *)(at + PLACE))[1] = (int32_t)-s->v;
    ((volatile int32_t *)(at + PLACE))[2] = (int32_t)(-s->z / 256 + (s->z > 0 ? -.5 : .5));
    ((volatile int32_t *)(at + PLACE))[3] = now;
    *(volatile uint8_t *)(in + 0x20) = !still;
}

uint64_t z8_bird_lens(uintptr_t in, uintptr_t b, REST)
{
    if (bird_runs() && BIRD->target.area)
        order(in, (uintptr_t)wide(in + 8));
    return STOCK(0x40E0F660)(in, b, c, d, e, f, g, h);
}
