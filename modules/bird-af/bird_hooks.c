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
#include "z8_faceprio_abi.h"

typedef uint64_t (*stock_call)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
#define STOCK(at) ((stock_call)(uintptr_t)(at))
#define REST uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g, uintptr_t h

static inline int32_t word(uintptr_t at) { return *(const volatile int32_t *)at; }
static inline int64_t wide(uintptr_t at) { return *(const volatile int64_t *)at; }
static inline int half(uintptr_t at) { return *(const volatile int16_t *)at; }
static inline int in_dram(uintptr_t at) { return (at >= 0xA00000000u && at < 0xA80000000u) || (at >= 0xE00000000u && at < 0xE80000000u); }

/* ---- the hits of the finder ---- */

enum { PICTURE = 0x10, HITS_AT = 0x48, SLOT = 0x148, NUMBER = 0x140, HIT = 0x20, AF_ON = 0xFC, RESULT = 0x2D0, WINDOW = 0x2F0, OF_HITS = 0x310, SCORE = 990 };
#define TAPPED (*(const volatile uint32_t *)(uintptr_t)(Z8_FACEPRIO_STATE_VA + offsetof(z8_faceprio_state_t, l0_tap)) & ~1u)          /* count of the live view: goes up by two with each picture */
static const struct { uint8_t slot, name, cls; } NAMES[6] = { { 7, 6, 0 }, { 6, 7, 1 }, { 11, 8, 2 }, { 10, 9, 3 }, { 7, 10, 4 }, { 14, 11, 5 } };          /* where the firmware keeps the six classes of the network */
static const uint8_t OF_PART[BIRD_PARTS] = { 0, 1, 3, 2 };          /* line of NAMES for body, head, right and left eye */

/* Which picture of the live view had this number.  The recognition has a picture three earlier than the display. */
enum { EARLIER = 3 * 2 };
static uint32_t picture_of(uint32_t number)
{
    const uint32_t last = TAPPED;
    const struct bird_seen *best = 0;

    for (int i = 0; i < BIRD_SEEN; i++) {
        const struct bird_seen *q = BIRD->seen + i;

        if (q->picture && (int32_t)(number - q->number) >= 0 && number - q->number < 256u && (!best || (int32_t)(q->number - best->number) > 0))
            best = q;
    }
    return best && (int32_t)(last - best->picture) > EARLIER ? best->picture + EARLIER : last;
}

/* Takes the hits of this look for the rules.  The stock firmware comes by with every picture, twice for one look while AF runs: what lies there the second time is what `hand_on` has left. */
static void take(uintptr_t in, uintptr_t hits)
{
    const uint32_t result = (uint32_t)word(in + RESULT);
    struct bird_looks l;

    if (result && result == BIRD->looks.result)
        return;
    l.result = result;
    l.picture = picture_of(result);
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
    const uint32_t now = bird_ms();

    for (int i = 0; i < 6; i++)
        *(volatile int32_t *)(hits + NAMES[i].slot * SLOT + NUMBER) = 0;
    for (int i = 0; i < BIRD_PARTS && t->shown; i++) {
        uintptr_t s = hits + NAMES[OF_PART[i]].slot * SLOT;
        const int32_t v[8] = { bird_now(t, t->part[i].x, t->vx, now, 384), bird_now(t, t->part[i].y, t->vy, now, 256), t->part[i].w, t->part[i].h, -1, SCORE, NAMES[OF_PART[i]].slot, NAMES[OF_PART[i]].name };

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

    if (z8_bird_af_on())
        BIRD->seen[BIRD->nseen++ % BIRD_SEEN] = (struct bird_seen){ (uint32_t)word(in + PICTURE), TAPPED };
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
#define STILL (8 * 256)                 /* a step of the lens: it has arrived */
#define BLIND 500                       /* ms without a distance after which the stock firmware goes on */
#define ZOOMED 50                       /* the focal length has changed by a part of so many: what was measured before says nothing any more */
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

/* The camera state that the order is made from. */
enum { FOCAL = 0x58, LOWEST = 0x70, HIGHEST = 0x78, FACTORS = 0x19C, ONE_TO_ONE = 256000, LEAST = 1000, TRIM = 0x11F8 };          /* focal length; range of the lens now, steps; steps per um by lens, zoom and place, 1/256000, and what cannot be one; the owner's fine tuning, um x 256 */

static double um_of(uintptr_t camera, double steps) { return steps * 256 * ONE_TO_ONE / word(camera + FACTORS + 8); }

/* Steps x 256 for a way in um x 256, as the stock firmware reckons them. */
static double steps_of(uintptr_t camera, double um)
{
    int32_t mm = (int32_t)(um / 1000), out = 0;

    if (mm && (int)STOCK(0x40DB76B0)(camera + FACTORS, (uint32_t)mm, (uintptr_t)&out, 0, 0, 0, 0, 0) == 1)
        return out * (um / 1000 / mm);
    return um * word(camera + FACTORS + 8) / ONE_TO_ONE;
}

/* What the stock firmware adds to every distance: the shift of best focus with the aperture and the fine tuning, um x 256. */
static int32_t shift(uintptr_t camera, uintptr_t me)
{
    uintptr_t table = (uintptr_t)STOCK(0x40DB2A1C)(0, 0, 0, 0, 0, 0, 0, 0);

    return (in_dram(table) ? half(table + 0x20) * word(me + 0x10) / 256 : 0) + word(camera + TRIM);
}

/* The distance that counts now, um x 256 on the scale of the rules; `zero`: where a distance of 0 lies on it; `now`: when the cells were read. */
static int distance(struct bird_lens_state *s, const struct bird_target *t, int32_t v, int32_t zero, double forecast, uint32_t now)
{
    const volatile int32_t *d = (const volatile int32_t *)(uintptr_t)wide(0xA037D9710);
    const volatile uint8_t *q = (const volatile uint8_t *)(uintptr_t)wide(0xA037D9718);
    const double x = bird_gone(t, t->vx, now) / 384., y = bird_gone(t, t->vy, now) / 256.;
    struct bird_box body = shifted(t->body, x, y), aim = shifted(t->aim, x, y);
    unsigned char rank[CELLS];
    int cell[CELLS];

    if (t->kind == BIRD_FREE)
        return s->rest ? BIRD_INVALID : v;
    if (!in_dram((uintptr_t)d) || !in_dram((uintptr_t)q))
        return v;
    for (int i = 0; i < CELLS; i++) {
        cell[i] = d[i] == BIRD_INVALID ? BIRD_INVALID : d[i] + zero;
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
    struct bird_lens_place *p = &BIRD->place;
    uintptr_t at = STATE_AT + (word(in + 0x18) & 0xFF) * (uintptr_t)STATES, camera = (uintptr_t)wide(in);
    int32_t now = word(me + 0x24), steps = word(me + 0x20), v = word(me + 0x18), lens, zero, d, tried, still, anew, goal, low, high;
    double to[2], forecast, speed, way;

    bird_get(t, &BIRD->target, sizeof *t);          /* else that of the last reading */
    if (!t->area || !in_dram(camera) || word(camera + FACTORS + 8) < LEAST)
        return;
    anew = s->run != t->run || (uint32_t)(now - s->t) > NEW_PRESS || mag(word(camera + FOCAL) - p->focal) * ZOOMED > p->focal;          /* AF-ON has just been pressed, or the lens zooms */
    if (anew) {
        p->focal = word(camera + FOCAL);
        p->um = -um_of(camera, steps);
        p->ours = p->blind = 0;
    } else
        p->um -= um_of(camera, steps - p->steps);
    p->steps = steps;
    lens = (int32_t)p->um;
    zero = lens + shift(camera, me);
    v = word(me + 0x14) || v == BIRD_INVALID ? BIRD_INVALID : v + zero;
    if (anew) {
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
    d = distance(s, t, v, zero, forecast, (uint32_t)now);
    if (s->fresh && d == BIRD_INVALID) {
        s->z = forecast;
        s->v *= .9;
        still = mag(s->v) < 1;
    } else {
        if (s->fresh)
            bird_follow_start(q);
        s->fresh = 0;
        bird_follow(q, now, forecast, d, to);          /* against the last order, not the lens: that is still on its way there, and to stop it where it was measured would turn it back */
        s->z = to[0];
        s->v = to[1];
        still = to[1] == 0 && mag(to[0] - lens) <= STILL;
    }
    s->t = now;
    if (t->kind == BIRD_HELD && d != BIRD_INVALID && mag((double)d - lens) <= IN_FOCUS) {
        s->good = !s->lost && now - s->had < 500 ? s->good + now - s->had : 0;
        s->had = now;
        s->lost = 0;
    }
    *(volatile uint32_t *)&s->rest = t->kind != BIRD_HELD && !s->lost && now - s->had < imin(FORGIVE, s->good);

    /* No distance where it counts, and none that was right a moment ago: far out of focus.  The stock firmware goes on, which can search, and the next distance counts at once. */
    p->blind = d != BIRD_INVALID || (!s->lost && now - s->had < FORGIVE) ? 0 : p->blind ? p->blind : now | 1;
    if (p->blind && (!p->ours || now - p->blind >= BLIND)) {
        p->ours = 0;
        s->fresh = 1;
        s->z = lens;
        s->v = 0;
    } else
        p->ours = 1;
    speed = -steps_of(camera, s->v);
    way = -steps_of(camera, s->z - lens) / 256;
    goal = steps + (int32_t)(way + (way > 0 ? .5 : -.5));
    low = word(camera + LOWEST);
    high = word(camera + HIGHEST);
    if (low < high && (goal < low || goal > high)) {
        goal = iclip(goal, low, high);
        speed = 0;
    }
    if (!p->ours)
        return;
    *(volatile uint8_t *)(at + ORDER) = 1;
    *(volatile int32_t *)(at + SPEED) = (int32_t)speed;
    ((volatile int32_t *)(at + PLACE))[0] = 0;
    ((volatile int32_t *)(at + PLACE))[1] = (int32_t)speed;
    ((volatile int32_t *)(at + PLACE))[2] = goal;
    ((volatile int32_t *)(at + PLACE))[3] = now;
    *(volatile uint8_t *)(in + 0x20) = !still;
}

uint64_t z8_bird_lens(uintptr_t in, uintptr_t b, REST)
{
    if (bird_runs() && BIRD->target.area)
        order(in, (uintptr_t)wide(in + 8));
    return STOCK(0x40E0F660)(in, b, c, d, e, f, g, h);
}
