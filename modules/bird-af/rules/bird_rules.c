/* SPDX-License-Identifier: GPL-3.0-only */
/* Which of the things in the picture is the bird, and where both networks look next. */
#include "bird_inside.h"

enum { HOP = 1, GONE = 2, SMALL = 4 };          /* a hit: of another length than the bird; turned down; too small for the finder */
enum { NO_LOOK, AT_THING, AT_PICTURE, BETWEEN };

static int body(int cls) { return cls == 0 || cls >= 4; }
static int eye(int cls) { return cls == 2 || cls == 3; }
static struct bird_thing *held(struct bird *s) { return s->obj < 0 ? 0 : s->pool + s->obj; }
static struct bird_thing *cand(struct bird *s, int i) { return s->pool + s->cand[i]; }
static double mean_ext(const struct bird_thing *o) { return max2(o->w, o->h / 1.5); }
static double long_of(const struct bird_thing *o) { return o->length ? o->length : mean_ext(o); }
static int alive(const struct bird_thing *q) { return q->life >= TRAVEL; }
static struct bird_point on_ground(const struct bird *s, struct bird_point p) { return (struct bird_point){ p.x - s->pan.x, p.y - s->pan.y }; }
static int age(const struct bird *s, const struct bird_thing *q) { return q->at_t ? imin(s->t - q->at_t, 6) : 0; }          /* steps since its place was known */
static struct bird_box ahead(const struct bird_thing *q, double n) { return shifted(q->b, q->v.x * n, q->v.y * n); }
static int seen_last(const struct bird_thing *q) { return imax(q->at_t, q->mark); }

/* ---- the list of candidates ---- */

static int listed(const struct bird *s, int q)
{
    for (int i = 0; i < s->ncand; i++)
        if (s->cand[i] == q)
            return 1;
    return 0;
}

static void drop(struct bird *s, int q)
{
    int n = 0;

    for (int i = 0; i < s->ncand; i++)
        if (s->cand[i] != q)
            s->cand[n++] = s->cand[i];
    s->ncand = n;
}

static void list(struct bird *s, int q)
{
    if (s->ncand < BIRD_POOL)
        s->cand[s->ncand++] = q;
}

/* A new candidate, or 0 when everything in the pool was seen just now.  A thing keeps its place in the pool until `sweep`. */
static struct bird_thing *new_thing(struct bird *s, const struct bird_hit *h, double score, double width)
{
    struct bird_thing *q = 0;

    for (int i = 0; i < BIRD_POOL && (!q || q->live); i++) {
        struct bird_thing *c = s->pool + i;

        if (!c->live || (c->live == 1 && c->mark < s->t && i != s->obj && i != s->old && (!q || c->mark < q->mark)))
            q = c;
    }
    if (!q)
        return 0;
    drop(s, q - s->pool);
    clear(q, sizeof *q);
    q->b = h->b;
    q->score = q->top = score;
    q->cls = h->cls;
    q->w = h->b.x1 - h->b.x0;
    q->h = h->b.y1 - h->b.y0;
    q->live = q->hits = q->count = 1;
    q->side = -1;
    q->steady = q->seen_by = .5;
    q->zoom = 1 / width;
    q->mark = s->t;
    q->serial = ++s->made;
    list(s, q - s->pool);
    return q;
}

static void sweep(struct bird *s)
{
    for (int i = 0; i < BIRD_POOL; i++)
        s->pool[i].live = i == s->obj || i == s->old;
    for (int i = 0; i < s->ncand; i++)
        cand(s, i)->live = 1;
}

static int name(struct bird *s, struct bird_thing *o)
{
    if (!o->id)
        o->id = ++s->ids;
    return o->id;
}

/* The finder has seen a candidate again. */
static void again(struct bird *s, struct bird_thing *q, const struct bird_hit *h)
{
    q->b = h->b;
    q->score = h->score;
    q->top = max2(q->top, h->score);
    q->hits++;
    q->count++;
    q->miss = 0;
    q->mark = s->t;
}

/* ---- how well a hit fits ---- */

/* How badly a box fits the held bird: off its place or its path, and its size against the mean. */
static double odd(const struct bird_thing *o, struct bird_box b)
{
    double l = max2(max2(ext(o->b), mean_ext(o)), .01), n = o->miss + 1, u = o->v.x * n, v = o->v.y * n;
    struct bird_point m = mid(b), a = mid(o->b);
    double x = m.x - a.x, y = m.y - a.y;

    return min2(hyp(x, y / 1.5), hyp(x - u, (y - v) / 1.5) + PATH * hyp(u, v / 1.5)) / l + fold(ext(b), l);
}

static int near_bird(const struct bird_thing *o, const struct bird_hit *d, double least)
{
    return iou(d->b, o->b) >= .33 || odd(o, d->b) < least || (d->cls == 1 && within(o->b, mid(d->b)));
}

/* How far a box is from being another one again: its place in lengths and its size. */
static double other(struct bird_box b, struct bird_box x)
{
    return dist(x, b) / max2(max2(ext(x), ext(b)), 1e-4) + fold(ext(b), max2(ext(x), 1e-4));
}

/* The hit is on a place that was turned down. */
static int on_place(struct bird_box b, struct bird_box x) { return other(b, x) < .6; }

static int banned(const struct bird_ban *ban, int n, struct bird_box b)
{
    while (n--)
        if (on_place(b, ban[n].b))
            return 1;
    return 0;
}

static void ban(struct bird_ban *list, int *n, struct bird_ban x)
{
    if (*n == BIRD_BANS)
        for (*n = 0; *n < BIRD_BANS - 1; ++*n)
            list[*n] = list[*n + 1];
    list[(*n)++] = x;
}

static void expire(struct bird_ban *list, int *n, int now)
{
    int m = 0;

    for (int i = 0; i < *n; i++)
        if (list[i].until > now)
            list[m++] = list[i];
    *n = m;
}

static struct bird_thing *first_same(struct bird *s, struct bird_box b)
{
    for (int i = 0; i < s->ncand; i++)
        if (same_place(cand(s, i)->b, b))
            return cand(s, i);
    return 0;
}

/* The box ends at a border of the look that is none of the picture: the bird goes on outside. */
static int cut_off(struct bird_box b, struct bird_view w)
{
    double e = .012 * w.width;

    return (b.x0 < w.x + e && w.x > .01) || (b.x1 > w.x + w.width - e && w.x + w.width < .99)
        || (b.y0 < w.y + e && w.y > .01) || (b.y1 > w.y + w.width - e && w.y + w.width < .99);
}

/* A head that touches a body of the same look. */
static int on_a_body(const struct bird_hit *h, const struct bird_hit *d, int n)
{
    while (n--)
        if (!d[n].out && body(d[n].cls) && iou(h->b, d[n].b) > 0)
            return 1;
    return 0;
}

/* The i-th of 2 n hits that may start a candidate, bodies before heads without one; 0: this one may not. */
static const struct bird_hit *starter(const struct bird_hit *d, int n, int i)
{
    const struct bird_hit *h = d + i % n;

    return h->out || (i < n ? !body(h->cls) : h->cls != 1 || on_a_body(h, d, n)) ? 0 : h;
}

/* ---- the record: what is known beside the scores ---- */

/* The length of the bird that is held or was held a moment ago, or 0. */
static const struct bird_length *known_length(struct bird *s, const struct bird_thing *q)
{
    const struct bird_length *m = q && q == held(s) && q->known.n ? &q->known : &s->known;

    return m->n >= PROOFS && s->t - m->t <= SIZE_KEEPS * HZ ? m : 0;
}

/* Doublings by which the length of the box leaves the tolerance, which grows with the time. */
static double other_length(const struct bird *s, struct bird_box b, const struct bird_length *m)
{
    return max2(mag(log_2(max2(ext(b), 1e-3) / m->size)) - log_2(SIZE_NEAR + SIZE_WIDEN * (s->t - m->t) / HZ), 0);
}

/* The bird opens its wings: a longer box with a head in it that is as large as the one known. */
static int opens(const struct bird_thing *o, const struct bird_length *m, struct bird_box b, const struct bird_hit *d, int n)
{
    double l = ext(b), r;

    if (!o->has_head || !(m->size < l && l < WINGS * m->size))
        return 0;
    while (n--) {
        r = ext(d[n].b) / max2(ext(o->head), 1e-4);
        if (d[n].cls == 1 && d[n].score >= HEAD_KEEP && .55 < r && r < 1.8 && has(b, mid(d[n].b), 0))
            return 1;
    }
    return 0;
}

static struct bird_spot *spot_at(struct bird *s, struct bird_box b)
{
    struct bird_point g = on_ground(s, mid(b));
    double l = max2(ext(b), 1e-4);

    for (int i = 0; i < s->nspot; i++) {
        struct bird_spot *p = s->spot + i;

        if (far(p->at, g) < STILL * max2(p->size, l) && 1 / ALIKE < l / p->size && l / p->size < ALIKE)
            return p;
    }
    return 0;
}

static void add_spot(struct bird *s, struct bird_point at, double size, int n)
{
    if (s->nspot == BIRD_SPOTS)
        s->nspot--;
    s->spot[s->nspot++] = (struct bird_spot){ at, size, n, s->t };
}

static double memory(struct bird *s, const struct bird_thing *q)
{
    const struct bird_length *m = known_length(s, 0);
    double v = STEADY * clip((q->steady - .5) / .3, -1, alive(q) || q->stirs > .3 ? 1 : 0);

    if (m && q->cls != 1)
        v -= SIZE * min2(other_length(s, q->b, m), 2);
    if (alive(q))
        return v + LIFE;
    if (q->cls != 1) {
        const struct bird_spot *p = spot_at(s, q->b);

        if (p)
            v -= SCENERY * min2((double)p->n / LEARNT, 1);
    }
    return v + LIFE * min2(q->stirs / STIRS, 1);
}

/* Evidence that this is the bird: the best hit of the finder, all looks of the examiner, its motion, the record.  `now`: with the best hit as old as it is. */
static double sum(struct bird *s, const struct bird_thing *q, int now)
{
    const double *w = s->finder_says;
    double x = max2(q->top, q->score), y = x;

    if (now) {
        for (int n = s->t - q->mark; n > 0; n--)
            y *= STALE;
        x = max2(y, min2(x, PLAIN));
    }
    return q->looks + (q->looks >= 0 ? q->loose : 0) + FINDER_SHARE * (w[0] + w[1] * (x / 1000) + w[2] * (max2(x - 850, 0) / 100) + w[3] * (q->cls == 1)) + memory(s, q);
}

/* What speaks for a candidate because a proven bird stood there a moment ago. */
static double at_home(const struct bird *s, const struct bird_thing *q)
{
    int n = s->t - s->home_t;

    if (!s->home_t || n > HOME_S * HZ)
        return 0;
    return other(q->b, s->home) < .8 + .04 * n ? HOME : 0;
}

static void lost_at(struct bird *s, struct bird_box b)
{
    s->home = b;
    s->home_t = s->t;
}

/* A candidate on which the examiner was silent and that the finder does not see: no look goes there. */
static int hopeless(const struct bird *s, const struct bird_thing *q)
{
    return q->rates >= DEAD_LOOKS && q->rate < DEAD_RATE && q->dark && s->t - q->mark >= DEAD_UNSEEN;
}

/* A new place gives the way per look, half and half with the one before. */
static void speed(struct bird_point *v, struct bird_point from, struct bird_point to, double n)
{
    v->x = .5 * v->x + .5 * (to.x - from.x) / n;
    v->y = .5 * v->y + .5 * (to.y - from.y) / n;
}

/* The place of now gives a candidate its way per look. */
static void moved(struct bird *s, struct bird_thing *q)
{
    struct bird_point m = mid(q->b);

    if (q->at_t && s->t > q->at_t)
        speed(&q->v, q->at, m, s->t - q->at_t);
    q->at = m;
    q->at_t = s->t;
}

/* ... and the place of now gives the held bird its way after misses. */
static void found_at(struct bird_thing *o, struct bird_box b) { speed(&o->v, mid(o->b), mid(b), o->miss + 1); }

/* The box is that of the held bird; the mean size follows. */
static void takes(struct bird_thing *o, struct bird_box b)
{
    o->b = b;
    o->w = (o->w + (b.x1 - b.x0)) / 2;
    o->h = (o->h + (b.y1 - b.y0)) / 2;
}

/* A head alone takes the box along. */
static void drawn(struct bird_thing *o, struct bird_box head)
{
    struct bird_point x = mid(head), y = mid(o->has_head ? o->head : o->b);

    o->b = shifted(o->b, x.x - y.x, x.y - y.y);
}

/* ---- the lock ---- */

/* The held box had a bird and something still in it, and the bird has left: a box of another length parted from it and has travelled, what stays has never moved. */
static int has_left(const struct bird *s, const struct bird_thing *q, const struct bird_thing *o)
{
    struct bird_point a = { q->way[0][0], q->way[0][1] }, m = mid(q->b);

    return q->from == o->serial && q->ways && !alive(o) && !has(o->b, m, 0) && far(on_ground(s, m), a) > TRAVEL * ext(q->b);
}

static int may_lock(struct bird *s, const struct bird_thing *q)
{
    const struct bird_thing *o = held(s);
    int left;

    if (sum(s, q, 0) + at_home(s, q) < YES)
        return 0;
    if (!o)
        return 1;
    if (q - s->pool == s->old)
        return 0;          /* it comes back by its looks alone */
    left = has_left(s, q, o);
    if (!left && o->yes >= SURE_LOOKS && o->miss < VIE_MISSES && q->rates < VIE_PROVEN)
        return 0;
    if (q->rates >= VIE_LOOKS && q->rate > (o->rates ? o->rate : 9) + (left ? 0 : VIE_AHEAD))
        return 1;
    return o->miss >= SWAP || sum(s, q, 1) > sum(s, o, 1) + EDGE;
}

/* Back among the candidates, as if just found. */
static void renew(struct bird *s, struct bird_thing *o)
{
    o->looks = min2(o->looks, 0);
    o->miss = 0;
    o->count = 1;
    list(s, o - s->pool);
}

static void lock(struct bird *s, struct bird_thing *q, const struct bird_box *head)
{
    struct bird_thing *o = held(s);
    int n = q - s->pool, back = n == s->old, left = o && has_left(s, q, o), yes = left ? o->yes : q->yes;

    q->w = q->b.x1 - q->b.x0;
    q->h = q->b.y1 - q->b.y0;
    q->has_head = head || q->cls == 1;
    if (q->has_head)
        q->head = head ? *head : q->b;
    q->miss = q->yes = 0;
    s->obj = n;
    drop(s, n);
    if (back)
        s->old = -1;
    if (!o)
        return;
    /* the one before stays a candidate; what was collected for it is put aside */
    o->hits = imax(o->hits, 1);
    o->mark = s->t;
    o->stood = o->looks;
    renew(s, o);
    if (left) {          /* the same bird with all it had, but for a length that was that of both */
        q->stood = o->stood;
        q->life = max2(q->life, TRAVEL);
        s->known.n = 0;
    }
    if (back || left) {
        q->yes = q->back = yes;
        q->looks = max2(q->looks, q->stood);
    } else if (o->yes >= SURE_LOOKS) {
        s->old = o - s->pool;
        s->old_t = s->t;
        o->fresh = q->fresh = 0;
    }
}

static void let_go(struct bird *s, struct bird_thing *o)
{
    s->obj = -1;
    o->hits = 1;
    renew(s, o);
}

/* The length follows what a network that saw the whole bird says; the first boxes count more. */
static void stretch(struct bird_thing *o, double l, double rate)
{
    o->lengths++;
    o->length *= ex(max2(rate, 1.0 / (o->lengths + 1)) * ln(clip(l / o->length, .625, 1.6)));
}

/* ---- the head ---- */

/* The hit may be the head of the bird: a head keeps its size and its place on the bird; what is a third as large is a claw or a fold of the wing, whatever its score. */
static int is_head(struct bird *s, struct bird_thing *o, struct bird_box b, double score)
{
    double e = ext(b), l = max2(ext(o->b), mean_ext(o)), n = s->t - o->skull_t, r;
    struct bird_point m = mid(b), a = mid(o->b), here = { m.x - a.x, m.y - a.y };
    int close = 0;

    if (o->skull_t && n <= 3 * HZ) {
        r = e / o->skull;
        if (!(.55 < r && r < 1.8))
            return 0;
        close = min2(min2(hyp(m.x - o->skull_at.x - o->v.x * n, (m.y - o->skull_at.y - o->v.y * n) / 1.5), far(m, o->skull_at)), far(here, o->skull_on)) < o->skull + .12 * l * max2(n - 1, 0);
    } else {
        r = e / max2(l, 1e-4);
        if (!(.08 < r && r < .9))
            return 0;
    }
    if (o->new_t != s->t)
        o->new_n = o->new_t && s->t - o->new_t <= 3 && far(m, o->new_at) < 2 * e ? o->new_n + 1 : 1;
    o->new_at = m;
    o->new_t = s->t;
    if (score < HEAD_START && !(score >= HEAD_KEEP && (close || o->new_n >= HEAD_AGAIN)))
        return 0;
    o->skull = o->skull_t ? .7 * o->skull + .3 * e : e;
    o->skull_at = m;
    o->skull_on = here;
    o->skull_t = s->t;
    return 1;
}

static struct bird_point on_bird(struct bird_box b, struct bird_box bird, double l)
{
    struct bird_point m = mid(b), a = mid(bird);

    l = max2(l, 1e-3);
    return (struct bird_point){ (m.x - a.x) / l, (m.y - a.y) / 1.5 / l };
}

static double apart(struct bird_point a, struct bird_point b) { return hyp(a.x - b.x, a.y - b.y); }

static int free_side(struct bird *s)
{
    int i = 0;

    for (; i < BIRD_SIDES - 1; i++) {
        int used = i == s->side;

        for (int q = 0; q < BIRD_POOL; q++)
            used |= s->pool[q].live && s->pool[q].side == i;
        if (!used)
            break;
    }
    for (int q = 0; q < BIRD_POOL; q++)
        if (s->pool[q].side == i)
            s->pool[q].side = -1;
    clear(s->sides + i, sizeof s->sides[i]);
    s->sides[i].led = -1;
    return i;
}

/* The hit is a head on the bird, l long, in this box: where on it, in lengths. */
static int head_on(const struct bird_hit *h, struct bird_box bird, double l, struct bird_point *at)
{
    double r = ext(h->b) / l;

    *at = on_bird(h->b, bird, l);
    return h->cls == 1 && !h->out && h->score >= HEAD_KEEP && .08 < r && r < .75 && has(bird, mid(h->b), .15);
}

/* Which way the held bird flies: how its box has gone since the last look, and how the ground has.  Without a clear ground the way fades. */
static void flies(struct bird *s, struct bird_sight *g, const struct bird_thing *o, const struct bird_box *b)
{
    const int same = s->flew_of == o->serial;
    struct bird_point v = same ? s->flown : (struct bird_point){ 0, 0 };
    double step[2], x, y, w;

    if (!g)
        return;
    v = (struct bird_point){ (1 - FLIES_COUNTS) * v.x, (1 - FLIES_COUNTS) * v.y };
    if (b && same && s->flew_t == s->t - 1 && sight_far(g, s->flew, *b, step)) {
        x = mid(*b).x - mid(s->flew).x - step[0];
        y = (mid(*b).y - mid(s->flew).y - step[1]) / 1.5;
        w = hyp(x, y);
        if (w > FLIES * long_of(o)) {
            v.x += FLIES_COUNTS * x / w;
            v.y += FLIES_COUNTS * y / w;
        }
    }
    s->flown = v;
    s->flew_of = o->serial;
    if (b) {
        s->flew = *b;
        s->flew_t = s->t;
    }
}

/* What a head counts at a against another one of the same look at b: a bird flies with its head in front. */
static double in_front(struct bird_point way, struct bird_point a, struct bird_point b)
{
    const double r = apart(a, b), sure = hyp(way.x, way.y), x = (a.x - b.x) * way.x + (a.y - b.y) * way.y;

    return sure < FLIES_SURE || r < SIDE_NEAR || mag(x) < .5 * r * sure ? 1 : x > 0 ? IN_FRONT : BEHIND;
}

/* What a head counts by itself; an eye in it says as much again. */
static double speaks(const struct bird_hit *h, const struct bird_hit *d, int n)
{
    double w = min2(SPEAKS * (h->score - HEAD_KEEP) + SPEAKS_SURE * max2(h->score - SURE_HEAD, 0), SPEAKS_MOST);

    for (int i = 0; i < n; i++)
        if (eye(d[i].cls) && d[i].score >= EYE_SURE && has(h->b, mid(d[i].b), 0))
            return w + 1;
    return w;
}

static int nearest(const struct bird_point *at, int n, struct bird_point a)
{
    int p = 0;

    for (int i = 1; i < n; i++)
        if (apart(at[i], a) < apart(at[p], a))
            p = i;
    return p;
}

/*
 * Every head of a look on the bird speaks for its place on it.  The place with
 * the most to say leads, and is sure once it is well ahead of the next one.
 *   - Where two places look like a head, faint ones hardly count and the way the
 *     bird flies weighs them; a head without a rival counts from a low score on.
 *   - The box of a bird that beats its wings jumps, its head does not: when the
 *     box has another size than usual and a head is not at the place that leads
 *     but where the picture has carried it, the places of this look are off by
 *     as much.
 *   - A strong head that two looks in a row show elsewhere takes the lead: the
 *     bird has turned round.
 */
static void vote(struct bird *s, struct bird_thing *o, const struct bird_hit *d, int n, const struct bird_box *bird)
{
    enum { HEADS = 8, PLACES = BIRD_PLACES + HEADS };
    const struct bird_point way = s->flew_of == o->serial ? s->flown : (struct bird_point){ 0, 0 };
    const struct bird_box box = bird ? *bird : o->b;
    const double l = long_of(o);
    const struct bird_part *last = s->part + BIRD_HEAD;
    const struct bird_point carried = on_bird((struct bird_box){ last->x / 384, last->y / 256, last->x / 384, last->y / 256 }, box, l);
    const struct bird_hit *hit[HEADS];
    struct bird_point head[HEADS], at[PLACES];
    double weight[PLACES], best = LOUD;
    struct bird_side *S;
    int m, led, p, heads = 0, loud = -1, denied = 0, met = 0, on_body = 0, on_picture = 0;
    const int jumped = max2(mag(ln(max2(box.x1 - box.x0, 1e-4) / max2(o->w, 1e-4))), mag(ln(max2(box.y1 - box.y0, 1e-4) / max2(o->h, 1e-4)))) > JUMPS;

    if (o->side < 0)          /* that of the bird that was just lost, or a new one */
        o->side = s->side >= 0 && s->home_t && s->t - s->home_t <= 2 * HZ ? s->side : free_side(s);
    s->side = o->side;
    S = s->sides + o->side;
    m = S->n;
    led = S->led;
    for (int i = 0; i < m; i++) {
        at[i] = S->at[i];
        weight[i] = S->weight[i] * SIDE_STAYS;
    }
    for (int i = 0; i < n && heads < HEADS; i++)
        if (head_on(d + i, box, l, head + heads))
            hit[heads++] = d + i;
    for (int i = 0; i < heads && jumped && led >= 0 && last->on; i++) {
        on_body |= apart(head[i], at[led]) < SIDE_NEAR;
        on_picture |= apart(head[i], carried) < SIDE_NEAR;
    }
    for (int i = 0; i < heads && on_picture && !on_body; i++) {
        head[i].x += at[led].x - carried.x;
        head[i].y += at[led].y - carried.y;
    }
    for (int i = 0; i < heads; i++) {
        const struct bird_point a = head[i];
        double w = speaks(hit[i], d, n), front = 1;
        int alone = hit[i]->score >= LONE_HEAD;

        for (int j = 0; j < heads; j++) {
            front = front == 1 ? in_front(way, a, head[j]) : front;
            alone &= apart(a, head[j]) < SIDE_NEAR;
        }
        for (int j = 0; j < m; j++)
            alone &= apart(a, at[j]) < SIDE_NEAR || weight[j] < LEADS;
        w = alone ? max2(w, ALONE) : w * front;
        if (w >= best) {
            best = w;
            loud = i;
        }
        denied |= hit[i]->score >= SURE_HEAD;
        p = nearest(at, m, a);
        if (p < m && apart(at[p], a) < SIDE_NEAR) {
            const double r = SIDE_GOES * min2(w / SPEAKS_LOW, 1);          /* the head goes along the body when the bird turns */

            at[p].x += r * (a.x - at[p].x);
            at[p].y += r * (a.y - at[p].y);
            weight[p] = min2(weight[p] + w, SIDE_TOP);
            met |= p == led;
        } else {
            at[m] = a;
            weight[m++] = w;
        }
    }
    if (led < 0 || met || loud < 0)
        S->called = 0;
    else if (S->called && apart(S->call, head[loud]) < SIDE_NEAR) {
        p = nearest(at, m, head[loud]);
        weight[p] = max2(weight[p], weight[led]);
        weight[led] = weight[p] / 2;
        led = p;
        S->called = 0;
    } else {
        S->call = head[loud];
        S->called = 1;
    }
    if (led >= 0 && denied && !met)
        weight[led] *= DENIED;
    S->now = 0;
    S->led = -1;
    for (S->n = 0; S->n < BIRD_PLACES; S->n++) {          /* the heaviest come first; those that have come together are one */
        p = -1;
        for (int j = 0; j < m; j++)
            if (weight[j] > .2 && (p < 0 || weight[j] > weight[p]))
                p = j;
        if (p < 0)
            break;
        S->at[S->n] = at[p];
        S->weight[S->n] = weight[p];
        for (int j = 0; j < m; j++)
            if (apart(at[j], at[p]) < SIDE_NEAR) {
                S->led = j == led ? S->n : S->led;
                weight[j] = 0;
            }
    }
    if (S->n && (S->led < 0 || S->weight[0] > TURN_TIMES * S->weight[S->led] + TURN_PLUS))
        S->led = 0;
    S->sure = S->n && S->weight[S->led] >= max2(LEADS, S->n > 1 ? CERTAIN * S->weight[!S->led] : 0);
    best = 0;
    for (int i = 0; i < heads && S->sure; i++)          /* the head that this look shows at the place that leads */
        if (apart(head[i], S->at[S->led]) < SIDE_NEAR && hit[i]->score > best) {
            S->now = 1;
            S->head = hit[i]->b;
            best = hit[i]->score;
        }
}

/* The box lies where the head of the bird is, by its place on the body or by the head that this look shows; while the places are in doubt, nothing does. */
static int at_head(const struct bird *s, const struct bird_thing *o, struct bird_box b)
{
    const struct bird_side *S;
    const double l = long_of(o);

    if (o->side < 0)
        return 1;
    S = s->sides + o->side;
    return S->led < 0 || (S->sure && (apart(on_bird(b, o->b, l), S->at[S->led]) < SIDE_NEAR || (S->now && dist(b, S->head) < SIDE_NEAR * l)));
}

static int is_shown(const struct bird *s, const struct bird_thing *o, struct bird_box b)
{
    const struct bird_side *S;

    if (o->side < 0)
        return 0;
    S = s->sides + o->side;
    return S->now && S->head.x0 == b.x0 && S->head.y0 == b.y0 && S->head.x1 == b.x1 && S->head.y1 == b.y1;
}

/* The head for the focus comes from the place that leads; in doubt the body decides. */
static void show(struct bird *s, struct bird_thing *o)
{
    if (o->side >= 0 && s->sides[o->side].now) {
        o->head = s->sides[o->side].head;
        o->has_head = 1;
    } else if (o->has_head && !at_head(s, o, o->head))
        o->has_head = 0;
}

/* ---- where the finder looks ---- */

static double limit(double z, const struct bird_thing *o)
{
    return min2(z, max2(1 / max2((o->w * 384 + 48) / 384, (o->h * 256 + 48) / 256), 1));
}

void bird_window(struct bird *s)
{
    struct bird_thing *o = held(s), *q = 0;
    struct bird_point p = { .5, .5 };
    double z = 1;

    s->how = s->held;
    if (o) {
        p = mid(o->b);
        z = limit(clip(1 / (FOLLOW_FILL * max2(ext(o->b), 1e-3)), 1, FOLLOW_ZOOM), o);
    } else {
        for (int i = 0; i < s->ncand; i++) {
            struct bird_thing *c = cand(s, i);

            if (c->cls != 1 && (!q || c->score > q->score) && !hopeless(s, c) && (!c->asks || sum(s, c, 0) >= VISIT))
                q = c;
        }
        if (q) {
            q->asks++;
            p = mid(q->b);
        } else {          /* the search: the middle, one of four corners, and the whole picture between them; around the AF point outside the auto area */
            int turn = s->area == BIRD_AUTO ? s->t & 3 : s->area == BIRD_3D && s->t % 3 == 2;

            z = turn & 1 ? 1 : 1.5;
            if (s->area == BIRD_AUTO) {
                if (turn == 2) {
                    int i = s->corner++ & 3;

                    p = (struct bird_point){ i & 1 ? .72 : .28, i > 1 ? .72 : .28 };
                }
            } else if (!turn)
                p = s->point;
        }
    }
    for (int i = 0; i < 2; i++) {          /* the camera asks for the mean of this size and the last */
        double w = i ? 256 : 384, a = 0;

        if (o)
            a = max2(w * (i ? o->h : o->w), 3 * w * (i ? o->h : o->w) - 48);
        else if (q)
            a = 2 * w * (i ? q->b.y1 - q->b.y0 : q->b.x1 - q->b.x0);
        else if (z > 1)
            a = 24;
        s->ask[i] = (s->ask[i] + a) / 2;
    }
    if (q)
        z = min2(VISIT_ZOOM, max2(1, 1 / max2((s->ask[0] + 48) / 384, (s->ask[1] + 48) / 256)));
    if (o && o->miss > 1 && o->miss % 3 == 0) {          /* the bird may be anywhere */
        p = (struct bird_point){ .5, .5 };
        z = 1;
    } else if (o && o->miss & 1 && o->held_zoom)          /* the zoom of the last hit */
        z = limit(o->held_zoom, o);
    s->out[0] = p.x;
    s->out[1] = p.y;
    s->out[2] = z;
}

/* ---- the answer of the finder ---- */

/* How the ground has moved.  Boxes of all things are left out: what may move on its own says nothing about it. */
static void walk(struct bird *s, struct bird_sight *g)
{
    struct bird_box leave[BIRD_POOL + 1];
    double step[2];
    int n = 0, r;

    s->nmoving = 0;
    if (!g)
        return;
    for (int i = 0; i < s->ncand; i++)
        leave[n++] = cand(s, i)->b;
    if (s->obj >= 0)
        leave[n++] = s->pool[s->obj].b;
    r = sight_match(g, leave, n, step, s->moving, &s->nmoving);
    if (r == SIGHT_FAST)          /* faster than the blocks can follow: the places are lost */
        s->nspot = 0;
    else if (r) {
        s->pan.x -= step[0];
        s->pan.y -= step[1];
    }
}

/* The things that keep their record while no network sees them: the bird that has just lost the lock, then those with the most evidence of all that have moved or that the examiner takes for a bird. */
static int best_things(struct bird *s, struct bird_thing **kept)
{
    int n = 0, most = TRACKS - (s->old >= 0);

    if (s->old >= 0 && listed(s, s->old)) {
        kept[n++] = s->pool + s->old;
        most++;
    }
    while (n < most) {
        struct bird_thing *best = 0;
        double top = 0;

        for (int i = 0; i < s->ncand; i++) {
            struct bird_thing *q = cand(s, i);
            int new = s->cand[i] != s->old && (alive(q) || q->rate > TRACK_RATE) && s->t - seen_last(q) <= UNSEEN_S * HZ && !hopeless(s, q);
            double v;

            for (int j = 0; j < n; j++)
                new &= kept[j] != q;
            if (new && ((v = sum(s, q, 0)) > top || !best)) {
                best = q;
                top = v;
            }
        }
        if (!best)
            break;
        kept[n++] = best;
    }
    return n;
}

/* The held bird in this look. */
static void find_bird(struct bird *s, struct bird_thing *o, struct bird_hit *d, int n, const struct bird_box *track)
{
    const double *keep = s->keep[s->how];
    double size = max2(ext(o->b), .01), key = 0, top = 0;
    struct bird_box from = o->has_head ? o->head : o->b, b;
    struct bird_hit *best = 0;

    /* first what is sure enough near its place, then what lies on the box of the image tracker; a hit beside the bird waits until the bird was missed */
    for (int i = 0; i < 2 * n; i++) {
        struct bird_hit *h = d + i % n;
        double e = odd(o, h->b);
        int sure = h->score >= keep[h->cls];

        if (h->out || !body(h->cls) || !(i < n ? sure && e < FITS && (o->miss >= LEAP || e <= TIE) : track && !sure && iou(h->b, *track) >= .4))
            continue;
        if (!best || e - .0005 * h->score < key) {
            best = h;
            key = e - .0005 * h->score;
            o->leap = e > TIE;
        }
    }
    if (best) {
        found_at(o, best->b);
        takes(o, best->b);
        o->score = best->score;
        o->top = max2(o->top, best->score);
        o->mark = s->t;
        o->cut = cut_off(best->b, s->win);
        o->zoom = 1 / s->win.width;
        o->has_head = o->miss = 0;
        b = wider(best->b, .1);
        for (int i = 0; i < n; i++)
            if (d[i].cls == 1 && !d[i].out && d[i].score >= keep[1] && d[i].score > top && within(b, mid(d[i].b))) {
                o->has_head = 1;
                o->head = d[i].b;
                top = d[i].score;
            }
        return;
    }
    for (int i = 0; i < n; i++)
        if (d[i].cls == 1 && !d[i].out && d[i].score >= keep[1] && dist(d[i].b, from) < size * FITS && (!best || dist(d[i].b, o->b) < key)) {
            best = d + i;
            key = dist(d[i].b, o->b);
        }
    if (best) {          /* a head alone that is neither near the last one nor on the bird belongs to something else */
        int along = dist(best->b, from) < NOD * size * (1 + o->miss);

        if (!along && !within(o->b, mid(best->b)))
            best = 0;
        else if (along && o->has_head)
            drawn(o, best->b);
    }
    if (best) {
        o->head = best->b;
        o->has_head = 1;
        o->miss = 0;
        return;
    }
    if (++o->miss > .3 * HZ)
        o->has_head = 0;
    if (track)
        o->b = *track;
    if (o->miss >= HOLD_LOOKS[s->how])
        s->obj = -1;
}

/* Bodies become candidates, and heads without a body. */
static void find_others(struct bird *s, struct bird_hit *d, int n)
{
    struct bird_thing *o = held(s);
    signed char last[BIRD_POOL];
    int m = s->ncand;

    for (int i = 0; i < m; i++)
        last[i] = s->cand[i];
    s->ncand = 0;
    for (int i = 0; i < 2 * n; i++) {
        const struct bird_hit *h = starter(d, n, i);
        struct bird_thing *q = 0;

        if (!h || h->score < s->first[h->cls] || (o && near_bird(o, h, .6)))
            continue;
        for (int j = 0; j < m && !q; j++)
            if (s->pool[last[j]].mark != s->t && same_place(s->pool[last[j]].b, h->b))
                q = s->pool + last[j];
        if (q) {
            again(s, q, h);
            q->zoom = 1 / s->win.width;
            list(s, q - s->pool);
        } else
            q = new_thing(s, h, h->score, s->win.width);
        if (q)
            q->cut = cut_off(h->b, s->win);
    }
    for (int i = 0; i < m; i++) {
        struct bird_thing *q = s->pool + last[i];

        if (q->mark != s->t && q->miss < SLACK && q->count < TRIES) {
            q->miss++;
            list(s, last[i]);
        }
    }
}

/* Evidence fades; what is seen keeps its way; who has gathered enough takes the lock. */
static void weigh(struct bird *s, struct bird_sight *g)
{
    struct bird_thing *o = held(s);

    for (int i = 0; i <= s->ncand; i++) {
        struct bird_thing *q = i < s->ncand ? cand(s, i) : o;
        int now;

        if (!q)
            break;
        now = q == o ? !q->miss : q->mark == s->t;
        if (g)
            q->loose = max2(q->loose * FADE, now ? clip(sight_loose(g, q->b) - MOVES, 0, MOVES_MOST) : 0);
        q->looks *= FADE;
        if (now && q != o)
            moved(s, q);
    }
    for (int i = 0; i < s->ncand; i++) {
        struct bird_thing *q = cand(s, i);

        if (q->mark == s->t && may_lock(s, q) && !banned(s->ban, s->nban, q->b)) {
            lock(s, q, 0);
            break;
        }
    }
}

/* What becomes of the lock in this look. */
static void hold(struct bird *s, struct bird_hit *d, int n, struct bird_sight *g, const struct bird_box *track)
{
    struct bird_thing *o = held(s), *was = o;
    struct bird_box stood = { 0, 0, 0, 0 }, head = stood;
    int miss = 0, had = 0, proven = 0, firm = 0;
    double l = 1;

    if (o) {
        stood = o->b;
        head = o->head;
        miss = o->miss;
        had = o->has_head;
        proven = o->yes >= SURE_LOOKS;
        firm = proven && imax(o->miss, o->dark) < FIRM_MISSES;
        l = long_of(o);
        o->leap = 0;
    }
    /* places that were turned down stay out; so do heads on the bird that are not its head, and boxes of another length than a proven bird */
    for (int i = 0; i < n; i++) {
        struct bird_box b = d[i].b;
        double r = ext(b) / l;

        for (int j = 0; j < s->nban && !d[i].out; j++)
            if (on_place(b, s->ban[j].b) && d[i].score < s->ban[j].top && (!o || dist(b, o->b) > .5 * ext(o->b)))
                d[i].out = GONE;
        if (!d[i].out && o && (d[i].cls == 1 ? has(o->b, mid(b), .3) && !is_head(s, o, b, d[i].score) : firm && body(d[i].cls) && !(1 / FIRM < r && r < FIRM) && near_bird(o, d + i, FITS)))
            d[i].out = GONE;
        if (max2((b.x1 - b.x0) * 384, (b.y1 - b.y0) * 256) < SMALLEST[d[i].cls])
            d[i].out |= SMALL;
    }
    if (o)
        find_bird(s, o, d, n, track);
    find_others(s, d, n);
    o = held(s);
    if (firm && o && !o->miss && o->mark != s->t) {          /* a head alone keeps the bird and does not move its box */
        o->b = stood;
        if (!(o->has_head && has(stood, mid(o->head), 0))) {
            o->miss = miss + 1;
            o->has_head = had;
            o->head = head;
        }
    }
    if (proven && (!o || o->leap))
        lost_at(s, stood);
    if (o && o->leap) {          /* it looks different or stands elsewhere: it has to prove itself again */
        o->yes = 0;
        o->looks = min2(o->looks, TRUST);
    }
    weigh(s, g);
    o = held(s);
    if (!o)
        return;
    if (o->miss >= (proven && track ? QUIET_SEEN : QUIET) && o->dark >= 2) {          /* neither network has a word for it, and the image tracker has lost it too or has gone on alone for too long */
        if (o->yes >= SURE_LOOKS)
            lost_at(s, o->b);
        let_go(s, o);
        return;
    }
    if (o == was) {
        o->seen_by = .9 * o->seen_by + .1 * !o->miss;
        if (o->seen_by < .1) {
            o->looks = max2(o->looks - DEAF, -TOP);
            if (sum(s, o, 0) < SINK) {
                s->home_t = 0;
                let_go(s, o);
                return;
            }
        }
    }
    if (!o->miss)
        o->held_zoom = 1 / s->win.width;
    if (o != was || !o->length) {
        o->length = ext(o->b) * (o->cls == 1 ? 3 : 1);
        o->lengths = 0;
    } else if (!o->miss && !o->cut && o->dark)
        stretch(o, ext(o->b), LENGTH_FINDER);
    if (o != was)
        o->looks = max2(o->looks, 0) + TRUST;
}

/* The median of one of the three numbers of a way. */
static double middle(float (*w)[3], int k)
{
    int i = 0;

    for (; i < BIRD_TRAIL - 1; i++) {
        int low = 0, same = 0;

        for (int j = 0; j < BIRD_TRAIL; j++) {
            low += w[j][k] < w[i][k];
            same += w[j][k] == w[i][k];
        }
        if (low <= BIRD_TRAIL / 2 && BIRD_TRAIL / 2 < low + same)
            break;
    }
    return w[i][k];
}

/* The way of a thing over the ground: it is alive once the ends of that way lie apart. */
static void lives(struct bird *s, struct bird_thing *q)
{
    struct bird_point g = on_ground(s, mid(q->b)), a = { 0, 0 };
    double l = max2(ext(q->b), 1e-4), most = 1e-3;
    int n = q->ways, on = 0;

    if (q->cls == 1)
        return;
    if (n == BIRD_TRAIL)
        for (n = 0; n < BIRD_TRAIL - 1; n++)
            for (int i = 0; i < 3; i++)
                q->way[n][i] = q->way[n + 1][i];
    q->way[n][0] = g.x;
    q->way[n][1] = g.y;
    q->way[n++][2] = l;
    q->ways = n;
    if (n >= 6) {
        double w;

        for (int i = 0; i < n; i++)
            most = max2(most, q->way[i][2]);
        for (int i = 0; i < 3; i++) {
            a.x += ((double)q->way[i][0] - q->way[n - 1 - i][0]) / 3;
            a.y += ((double)q->way[i][1] - q->way[n - 1 - i][1]) / 3;
        }
        w = hyp(a.x, a.y / 1.5) / most;
        q->life = max2(q->life, w);
        if (q == held(s) && n == BIRD_TRAIL && w < STILL && !alive(q) && q->rates && q->rate < POOR) {          /* it did not move for a second and its looks said little: scenery, should a living bird be held elsewhere */
            s->was = 1;
            s->was_at = (struct bird_point){ middle(q->way, 0), middle(q->way, 1) };
            s->was_len = middle(q->way, 2);
        }
    }
    for (int i = 0; i < imin(s->nmoving, 2); i++)
        on |= has(q->b, mid(s->moving[i]), .1) && .3 < ext(s->moving[i]) / l && ext(s->moving[i]) / l < 2;
    q->stirs += .2 * (on - q->stirs);
}

/* While a living bird is held and seen, everything else that is hit stands for scenery. */
static void learn(struct bird *s, const struct bird_hit *d, int n)
{
    struct bird_thing *o = held(s);
    double l;

    if (!o || !alive(o) || o->miss || o->dark || o->yes < SURE_LOOKS)
        return;
    l = long_of(o);
    if (s->was && far(s->was_at, on_ground(s, mid(o->b))) > .75 * max2(s->was_len, l)) {
        int m = 0;

        for (int i = 0; i < s->nspot; i++)
            if (far(s->spot[i].at, s->was_at) >= STILL * s->was_len)
                s->spot[m++] = s->spot[i];
        s->nspot = m;
        add_spot(s, s->was_at, s->was_len, LEARNT);
    }
    s->was = 0;
    for (int i = 0; i < 2 * n; i++) {
        const struct bird_hit *h = d + i % n;
        struct bird_point m = mid(h->b), g = on_ground(s, m);
        struct bird_spot *p;
        int known = 0;

        if (!body(h->cls) || (h->out & HOP) != (i >= n) || h->score < WEAK || far(m, mid(o->b)) < .75 * max2(l, ext(h->b)) || has(h->b, mid(o->b), .1))
            continue;
        for (int j = 0; j < s->ncand; j++)
            if (has(cand(s, j)->b, m, 0)) {
                known = alive(cand(s, j));
                break;
            }
        if (known)
            continue;
        p = spot_at(s, h->b);
        if (!p) {
            for (int j = 1; j < s->nspot; j++)          /* those seen most come first; the last one makes room */
                for (int k = j; k > 0 && s->spot[k].n > s->spot[k - 1].n; k--) {
                    struct bird_spot x = s->spot[k];

                    s->spot[k] = s->spot[k - 1];
                    s->spot[k - 1] = x;
                }
            add_spot(s, g, ext(h->b), 1);
        } else if (p->t < s->t) {
            p->at.x += .2 * (g.x - p->at.x);
            p->at.y += .2 * (g.y - p->at.y);
            p->size += .2 * (ext(h->b) - p->size);
            p->n++;
            p->t = s->t;
        }
    }
}

/* A weak hit carries on a thing that this look has missed, each hit the one that it fits best; it brings no evidence. */
static void carry_on(struct bird *s, struct bird_thing *q, struct bird_hit *d, int n)
{
    struct bird_hit *best = 0;
    double top = 0, r;

    for (int i = 0; i < n; i++)
        if (body(d[i].cls) && d[i].score >= FAINT && (!best || iou(d[i].b, q->b) > top)) {
            best = d + i;
            top = iou(d[i].b, q->b);
        }
    if (!best || top < MATCH_AREA)
        return;
    r = ext(best->b) / max2(ext(q->b), 1e-3);
    if (!(1 / MATCH_SIZE < r && r < MATCH_SIZE))
        return;
    best->score = 0;
    q->b = best->b;
    q->mark = s->t;
    q->miss = 0;
    moved(s, q);
}

/* How steady a thing is: 1 where it was foretold and as large as before, 0 when it is not there; the mean over about eight looks. */
static void follows(struct bird *s, struct bird_thing *q, int now)
{
    struct bird_point g = on_ground(s, mid(q->b));
    double l = ext(q->b), v = 0;

    if (now && q->path_t) {
        double n = imax(s->t - q->path_t, 1), a, b;
        struct bird_point to = { q->path.x + q->path_v.x * n, q->path.y + q->path_v.y * n };

        a = min2(far(g, to), far(g, q->path)) / max2(max2(l, q->path_len), 1e-4) / .25;
        b = log_2(max2(l, 1e-4) / max2(q->path_len, 1e-4)) / .4;
        v = ex(-(a * a) - b * b);
        speed(&q->path_v, q->path, g, n);
        l = .6 * q->path_len + .4 * l;
    }
    if (now) {
        q->path = g;
        q->path_len = l;
        q->path_t = s->t;
    }
    q->steady += .12 * (v - q->steady);
}

/* Wide areas take birds that touch them; a followed one gets one more cell all round. */
int bird_in_area(const struct bird *s, struct bird_box b)
{
    struct bird_point m = mid(b);
    int n = s->main != 0;

    return !s->cells.x || (mag(m.x * 384 - (int)(s->point.x * 383)) < (s->cells.x / 2 + n) * 256 / 21.5 + (b.x1 - b.x0) * 192
        && mag(m.y * 256 - (int)(s->point.y * 255)) < (s->cells.y / 2 + n) * 288 / 21.5 + (b.y1 - b.y0) * 128);
}

/* A box of another length than the bird is another thing, and a head in it goes with it. */
static void other_things(struct bird *s, const struct bird_thing *o, struct bird_hit *d, int n)
{
    const struct bird_length *m = known_length(s, o);

    for (int i = 0; m && i < n; i++)
        if (body(d[i].cls) && other_length(s, d[i].b, m) > 0 && !opens(o, m, d[i].b, d, n) && near_bird(o, d + i, FITS))
            d[i].out = HOP;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n && d[i].cls == 1; j++)
            if (d[j].out == HOP && has(d[j].b, mid(d[i].b), 0) && !has(o->b, mid(d[i].b), .1))
                d[i].out = GONE;
}

/* The box of the bird in this look for the places on it; that of the image tracker where both disagree. */
static const struct bird_box *box_now(const struct bird_thing *o, const struct bird_hit *d, int n, const struct bird_box *track)
{
    const struct bird_box *b = 0;
    double key = 0;

    for (int i = 0; i < n; i++)
        if (!d[i].out && body(d[i].cls) && d[i].score >= 600 && odd(o, d[i].b) < FITS && (!b || odd(o, d[i].b) < key)) {
            b = &d[i].b;
            key = odd(o, *b);
        }
    return b && track && iou(*b, *track) <= .3 ? track : b;
}

void bird_step(struct bird *s, struct bird_sight *g, struct bird_view win, struct bird_hit *d, int n, const struct bird_box *track)
{
    struct bird_thing *kept[TRACKS + 1], *o = held(s);
    struct bird_box was[TRACKS + 1];
    int all = n, nkept, foretold = 0;

    n = 0;
    for (int i = 0; i < all; i++)
        if (bird_in_area(s, d[i].b)) {
            d[n] = d[i];
            d[n++].out = 0;
        }
    s->win = win;
    /* each of the best things foretells where it is in this look */
    nkept = best_things(s, kept);
    if (s->old >= 0 && s->t - s->old_t > UNDO_S * HZ)
        s->old = -1;
    for (int i = 0; i < nkept; i++) {
        struct bird_thing *q = kept[i];
        int unseen = imin(s->t + 1 - seen_last(q), 6);

        was[i] = q->b;
        q->live = 2;
        if (unseen > 1) {
            q->b = ahead(q, unseen);
            foretold |= 1 << i;
        }
    }
    if (o) {
        const struct bird_box *b;

        other_things(s, o, d, n);
        b = box_now(o, d, n, track);
        flies(s, g, o, b);
        vote(s, o, d, n, b);
    }
    walk(s, g);
    s->t++;
    expire(s->ban, &s->nban, s->t);
    hold(s, d, n, g, track);
    if (o && o == held(s))
        show(s, o);
    s->nsure = 0;
    for (int i = 0; i < n; i++)          /* the heads and eyes that the mark on the bird may use */
        if (!(d[i].out & ~SMALL) && !body(d[i].cls) && d[i].score >= EYE_SURE && s->nsure < BIRD_SURE
            && (d[i].cls != 1 || !o || o != held(s) || o->side < 0 || s->sides[o->side].led < 0 || is_shown(s, o, d[i].b)))
            s->sure[s->nsure++] = d[i];
    for (int i = 0; i < n; i++)
        if (d[i].out & HOP) {
            struct bird_thing *q = first_same(s, d[i].b);

            if (q)
                again(s, q, d + i);
            else if (d[i].score >= s->first[d[i].cls])
                q = new_thing(s, d + i, d[i].score, win.width);
            if (q)
                q->from = o->serial;
        }
    o = held(s);
    for (int i = 0; i < s->ncand; i++)
        if (cand(s, i)->mark == s->t)
            lives(s, cand(s, i));
    if (o && !o->miss)
        lives(s, o);
    learn(s, d, n);
    if (o && o->miss)
        carry_on(s, o, d, n);
    for (int i = 0; i < nkept; i++)
        if (kept[i] != o && kept[i]->mark != s->t)
            carry_on(s, kept[i], d, n);
    for (int i = 0; i < nkept; i++) {
        struct bird_thing *q = kept[i];

        if (q == o)
            continue;
        if (q->mark != s->t && foretold >> i & 1)
            q->b = was[i];
        if (!listed(s, q - s->pool))
            list(s, q - s->pool);
    }
    for (int i = 0; i < s->ncand; i++)
        follows(s, cand(s, i), cand(s, i)->mark == s->t);
    if (o)
        follows(s, o, !o->miss);
    sweep(s);
}

/* ---- the mark on head and eye, and the parts for the focus ---- */

/* The mark in this look: it goes along with the picture, an eye that the finder is sure of puts it right, a head that the finder is sure of elsewhere on the bird ends it. */
static int carry_mark(struct bird *s, struct bird_thing *o, int k, struct bird_point to, double fit)
{
    struct bird_mark *m = &s->mark;
    const struct bird_hit *e = 0, *h = 0, *on = 0;
    struct bird_point c = mid(shifted(m->head, m->at.x, m->at.y));
    double key = 0;

    if (!m->on || m->of != name(s, o) || k - m->k > MARK_LOOKS * s->every)
        return 0;
    if (m->j == k) {
        to = m->at;
        fit = m->fit;
    }
    for (int i = 0; i < s->nsure; i++) {
        const struct bird_hit *q = s->sure + i;
        struct bird_point p = mid(q->b);
        double r = ext(q->b) / max2(m->size, 1e-4);

        if (q->cls == 1) {
            if (far(p, c) <= m->size && .6 < r && r < 1.6 && (!h || q->score > h->score))
                h = q;
            if (has(o->b, p, 0) && (!on || q->score > on->score))
                on = q;
        } else if (m->eye && o->has_head && far(p, to) <= m->size && (!e || far(p, to) < key)) {
            e = q;
            key = far(p, to);
        }
    }
    if (e)
        to = mid(e->b);
    else {
        if (fit < FIT) {
            if (!h)
                return 0;
            to = (struct bird_point){ mid(h->b).x - (c.x - m->at.x), mid(h->b).y - (c.y - m->at.y) };
        }
        if (m->eye && on && far(mid(on->b), to) > APART * m->size)
            return 0;
    }
    if (k > m->j)
        m->v = (struct bird_point){ (to.x - m->at.x) / (k - m->j), (to.y - m->at.y) / (k - m->j) };
    m->at = to;
    m->j = k;
    m->fit = fit;
    return o->miss || has(o->b, to, .5);
}

static struct bird_part part_of(struct bird_box b, double score, int seen)
{
    return (struct bird_part){ (b.x0 + b.x1) * 192, (b.y0 + b.y1) * 128, (b.x1 - b.x0) * 384, (b.y1 - b.y0) * 256, (int)score, 1, seen };
}

static void mark_parts(struct bird *s, int seen)
{
    struct bird_mark *m = &s->mark;

    s->part[BIRD_HEAD] = part_of(shifted(m->head, m->at.x, m->at.y), 900, seen);
    s->part[BIRD_EYE_R].on = s->part[BIRD_EYE_L].on = 0;
    if (m->eye && seen)
        s->part[m->eye == 2 ? BIRD_EYE_L : BIRD_EYE_R] = part_of(shifted(m->eye_box, m->at.x, m->at.y), m->eye_score, 1);
}

static int asked(struct bird *s, int j, struct bird_point at, double size, struct bird_point v, int n)
{
    s->out[0] = j;
    s->out[1] = at.x;
    s->out[2] = at.y;
    s->out[3] = size;
    s->out[4] = v.x * n;
    s->out[5] = v.y * n;
    return 1;
}

int bird_ask(struct bird *s, int k)
{
    struct bird_thing *o = held(s);
    struct bird_mark *m = &s->mark;

    if (!m->on || !o || m->of != name(s, o) || k - m->k > MARK_LOOKS * s->every || m->j == k)
        return 0;
    return asked(s, m->j, m->at, m->size, m->v, k - m->j);
}

void bird_parts(struct bird *s, int k, struct bird_point to, double fit)
{
    struct bird_thing *o = held(s);

    s->main = 0;
    for (int i = 0; i < BIRD_PARTS; i++)
        s->part[i].on = 0;
    if (o) {
        const struct bird_hit *e = 0;

        s->part[BIRD_BODY] = part_of(o->b, o->score, !o->miss);
        if (o->has_head)
            s->part[BIRD_HEAD] = part_of(o->head, 900, !o->miss);
        s->mark.on = carry_mark(s, o, k, to, fit) && at_head(s, o, shifted(s->mark.head, s->mark.at.x, s->mark.at.y));          /* the picture may have slid along a wing */
        if (s->mark.on)
            mark_parts(s, !o->miss);
        else {
            for (int i = 0; i < s->nsure && o->has_head && !o->miss; i++)          /* an eye counts in a head that counts */
                if (eye(s->sure[i].cls) && has(o->head, mid(s->sure[i].b), 0) && (!e || s->sure[i].score > e->score))
                    e = s->sure + i;
            if (e)
                s->part[e->cls == 2 ? BIRD_EYE_L : BIRD_EYE_R] = part_of(e->b, e->score, 1);
        }
        s->main = name(s, o);
        if (s->of != s->main)
            s->v1 = (struct bird_point){ 0, 0 };
        s->of = s->main;
        s->j = k;
    }
    for (int i = 0; i < s->ncand; i++)
        name(s, cand(s, i));
}

/* The part by which the picture is followed: the eye, else the head, else the body. */
static int first_part(const struct bird *s)
{
    int i = BIRD_EYE_L;

    while (i > BIRD_BODY && !s->part[i].on)
        i--;
    return i;
}

static struct bird_point middle_of(const struct bird_part *p) { return (struct bird_point){ p->x / 384, p->y / 256 }; }

int bird_ask_glide(struct bird *s, int k)
{
    const int i = first_part(s);
    const struct bird_part *p = s->part + (s->part[BIRD_HEAD].on ? BIRD_HEAD : i), *bird = s->part + BIRD_BODY;
    const double size = max2(max2(p->w, GRASP * bird->w) / 384, max2(p->h, GRASP * bird->h) / 256 / 1.5);

    return s->main && asked(s, s->j, middle_of(s->part + i), size, s->v1, k - s->j);
}

int bird_glide(struct bird *s, int k, struct bird_point to, double fit)
{
    int i = first_part(s);
    struct bird_point p = middle_of(s->part + i);
    struct bird_mark *m = &s->mark;
    double x = to.x - p.x, y = to.y - p.y;

    if (fit < FIT)
        return 0;
    if (k > s->j)
        s->v1 = (struct bird_point){ x / (k - s->j), y / (k - s->j) };
    s->j = k;
    for (int j = 0; j < BIRD_PARTS; j++) {
        s->part[j].x += x * 384;
        s->part[j].y += y * 256;
    }
    if (m->on && i != BIRD_BODY) {
        m->at.x += x;
        m->at.y += y;
        m->v = s->v1;
        m->j = k;
        m->fit = fit;
    }
    return 1;
}

/* ---- where the examiner looks ---- */

/* The width of a look; n >= 0: the window in which the thing was seen, and others in turn after a silent look. */
static double window(const struct bird_thing *q, double l, int n)
{
    double least = LOOK_PX / (PAST * SOURCE_PX), whole = l * (1 + 2 * MARGIN), a;

    if (n >= 0 && q->seen_at)
        return clip(l * q->seen_at * AGAIN[n & 3], max2(least, whole), 1);
    a = clip(max2(LOOK_PX * l / BIRD_PX, whole + 2 * AHEAD * hyp(q->v.x, q->v.y / 1.5)), least, 1);
    return min2(a, max2(max2(1 / q->zoom, 1.5 * ext(q->b)), least));          /* never wider than the finder looked when it saw it */
}

/* Keeps what the answer will need: where the look is, and where its target stands in this picture. */
static int look_at(struct bird *s, struct bird_point p, double a, struct bird_thing *q, int k)
{
    struct bird_look *l = &s->look;

    l->win = (struct bird_view){ clip(p.x - a / 2, 0, 1 - a), clip(p.y - a / 2, 0, 1 - a), a };
    l->anchor = middle_of(s->part);
    l->kind = q ? AT_THING : AT_PICTURE;
    l->k = k;
    if (q) {
        l->there = mid(q->b);
        l->target = q - s->pool;
        l->serial = q->serial;
        l->age = q == held(s) ? 0 : age(s, q);
    }
    s->out[0] = p.x;
    s->out[1] = p.y;
    s->out[2] = a;
    return 1;
}

/* The look at the held bird: 1 it goes there, 0 this turn belongs to the candidates, -1 none is needed.  `all`: every turn is for the bird. */
static int look_at_bird(struct bird *s, struct bird_thing *o, int k, int all)
{
    int seen = 0, near = 0, good = 0;

    for (int i = 0; i < s->ncand; i++) {
        struct bird_thing *q = cand(s, i);

        seen |= q->mark == s->t;
        near |= s->t - q->mark <= 3 && !hopeless(s, q);
        good |= q->mark == s->t && sum(s, q, 0) >= GUEST;
    }
    if (!all) {
        if (s->t & 1 && ((o->miss && o->dark) || (seen && sum(s, o, 0) < 0) || (near && o->rates && o->rate < VIE_LOW)))
            return 0;
        if (o->yes >= SURE_LOOKS && !o->miss && s->t % EVERY)
            return good ? 0 : -1;
    }
    return look_at(s, mid(o->b), min2(1, window(o, long_of(o), o->dark - 1) * (1 + WIDEN * imin(o->miss, 4))), o, k);
}

/* A look at something that moves against the ground, while nothing is held: every other time, or when there is no candidate. */
static int look_at_motion(struct bird *s, int k)
{
    int n = 0;

    s->moves++;
    for (int i = 0; i < s->ncand; i++)
        n += !hopeless(s, cand(s, i));
    for (int i = 0; i < s->nmoving; i++) {
        struct bird_box b = s->moving[i];
        int new = 1;

        for (int j = 0; j < s->ncand; j++)
            new &= hopeless(s, cand(s, j)) || !has(cand(s, j)->b, mid(b), .2);
        if (new)
            return (!n || !(s->moves & 1)) && look_at(s, mid(b), clip(ROOM * ext(b), ROOM_LEAST, 1), 0, k);
    }
    return 0;
}

/* The k-th tile of a search in rows and columns. */
static struct bird_point tile(int k)
{
    int n = IDLE_TILES, q = (n * n / 2 + k * (n + 1)) % (n * n);
    double e = .5 / IDLE_ZOOM, w = (1 - 2 * e) / (n - 1);

    return (struct bird_point){ e + q % n * w, e + q / n * w };
}

static int aim(struct bird *s, int k, int all)
{
    struct bird_thing *o = held(s), *q = 0;
    double key = 0;
    int seen = 0, n, r;

    s->look.kind = NO_LOOK;
    if (s->old >= 0 && o && !(s->t & 1) && listed(s, s->old))          /* while the lock may still go back, every other look goes to the bird that had it */
        q = s->pool + s->old;
    else {
        r = o ? look_at_bird(s, o, k, all) : s->nmoving && look_at_motion(s, k);
        if (r)
            return r > 0;
        for (int i = 0; i < s->ncand; i++)
            seen |= cand(s, i)->mark == s->t;
        for (int i = 0; i < s->ncand; i++) {
            struct bird_thing *c = cand(s, i);
            double v = c->score / 1000 + .5 * c->looks - .1 * (c->visits - 1) - .1 * c->miss;

            if (!hopeless(s, c) && (!seen || c->mark == s->t) && (!q || v > key)) {
                q = c;
                key = v;
            }
        }
    }
    if (s->area != BIRD_WIDE && (!q || sum(s, q, 0) < IDLE_BELOW)) {          /* a search look */
        if (s->area == BIRD_AUTO)
            return look_at(s, tile(++s->tile), 1 / IDLE_ZOOM, 0, k);
        return s->idle++ & 1 ? look_at(s, s->point, 1 / 1.5, 0, k) : look_at(s, (struct bird_point){ .5, .5 }, 1, 0, k);
    }
    if (!q)
        return 0;
    n = q->visits++;
    r = age(s, q);
    key = window(q, ext(q->b) * (q->cls == 1 ? 3 : 1), q->dark ? q->dark : n);
    if (!q->seen_at)
        key = min2(key * VIEWS[n & 1] * (1 + .2 * r), 1);
    return look_at(s, mid(ahead(q, r)), key, q, k);
}

int bird_aim(struct bird *s, int k)
{
    struct bird_thing *o = held(s);

    if (aim(s, k, 0) && s->every > 1 && o && o->yes >= SURE_LOOKS && s->look.kind == AT_THING && s->look.target == s->obj)
        s->look.kind = NO_LOOK;          /* a proven bird gets its look on the next picture */
    return s->look.kind != NO_LOOK;
}

int bird_between(struct bird *s, int k)
{
    struct bird_thing *o = held(s);
    struct bird_point m = middle_of(s->part), a;
    struct bird_box b;

    if (s->every < 2 || !o || k % s->every != s->every / 2 || !s->main || name(s, o) != s->main)
        return 0;
    b = o->b;
    a = mid(b);
    o->b = shifted(b, m.x - a.x, m.y - a.y);          /* where the image tracker has carried it */
    aim(s, k, 1);
    o->b = b;
    if (s->look.kind != AT_THING || s->look.target != s->obj)
        return s->look.kind = NO_LOOK;
    s->look.to = (struct bird_point){ m.x - a.x, m.y - a.y };
    return s->look.kind = BETWEEN;
}

/* ---- the answer of the examiner ---- */

struct said { double body, head; const struct bird_box *box, *skull; struct bird_point way; };          /* what a look says about one thing */

static struct said read_look(struct bird *s, const struct bird_hit *d, int n, const struct bird_thing *q, double steps)
{
    const struct bird_length *m = q == held(s) ? known_length(s, q) : 0;
    struct said a = { 0, 0, 0, 0, { 0, 0 } };
    struct bird_box b = ahead(q, steps), in = b;
    double l = max2(ext(b), 1e-4);
    int skull = q->cls == 1 && q != held(s);          /* a candidate that is a head alone */

    for (int i = 0; i < n; i++) {
        struct bird_box x = d[i].b;
        double r = ext(x) / l;

        if (body(d[i].cls) && (!a.box || d[i].score > a.body) && (!m || other_length(s, x, m) == 0 || opens(q, m, x, d, n))
            && (skull ? has(x, mid(b), 0) : iou(x, b) > .2 || (dist(x, b) < .5 * max2(l, ext(x)) && .33 < r && r < 3))) {
            a.box = &d[i].b;
            a.body = d[i].score;
            a.way = d[i].way;
        }
    }
    if (a.box && !skull)
        in = *a.box;
    for (int i = 0; i < n; i++)
        if (d[i].cls == 1 && (!a.skull || d[i].score > a.head) && has(in, mid(d[i].b), skull ? .5 : .1)) {
            a.skull = &d[i].b;
            a.head = d[i].score;
        }
    return a;
}

/* What a look adds.  The bonus for a large target is for a bird of unknown size at an unknown place. */
static void gain(struct bird *s, struct bird_thing *q, const struct said *a)
{
    const struct bird_length *m = known_length(s, q);
    const struct bird_spot *p;
    const double *w = s->examiner_says;
    double one = w[0] + w[1] * (a->body / 1000) + w[2] * (a->head / 1000) + w[3] * (max2(min2(a->body, a->head) - 750, 0) / 250), l = ext(q->b);

    if (m)
        l = min2(l, m->size);
    if (q->cls != 1 && !alive(q) && (p = spot_at(s, q->b)) && p->n >= LEARNT)
        l = min2(l, .1);
    q->rates++;
    q->rate += max2(.3, 1.0 / q->rates) * (max2(one, LEAST) - q->rate);
    one += w[4] * clip(log_2(max2(l, .1) / .1), 0, 2);
    q->looks = clip(q->looks + LOOK_SHARE * max2(one, LEAST), q == held(s) ? -TOP : LOW[s->how], TOP);
}

/* Hits that are not the target become candidates; the finder has not seen them, so its part of the sum stays low. */
static void found(struct bird *s, struct bird_hit *d, int n, double least)
{
    const struct bird_thing *o = held(s);

    for (int i = 0; i < n; i++)
        d[i].out = d[i].score < max2(s->first[d[i].cls], least) || (d[i].cls != 1 && ext(d[i].b) * LOOK_PX < 8);
    for (int i = 0; i < 2 * n; i++) {
        const struct bird_hit *h = starter(d, n, i);
        struct bird_thing *q;
        struct said a;

        if (!h || (o && near_bird(o, h, FITS)) || first_same(s, h->b))
            continue;
        q = new_thing(s, h, PLAIN, s->look.win.width);
        if (!q)
            return;
        q->hits = 0;
        a = read_look(s, d, n, q, 0);
        gain(s, q, &a);
    }
}

/* The length of the bird from a look that proved it, only without doubt: the finder sees it too, nothing else comes near, and no change of the lock is open. */
static void write_length(struct bird *s, struct bird_thing *o, double l)
{
    int mine = !s->known.n || s->known_of == o->serial || s->t - s->known.t > SIZE_KEEPS * HZ || alive(o);
    double least;

    if (o->miss || s->old >= 0)
        return;
    least = sum(s, o, 1) - QUARREL;
    for (int i = 0; i < s->ncand; i++)
        if (cand(s, i)->mark == s->t && dist(cand(s, i)->b, o->b) > .5 * long_of(o) && sum(s, cand(s, i), 1) > least)
            return;
    if (!o->known.n++)
        o->known.size = l;
    else
        o->known.size *= ex(max2(.15, 1.0 / o->known.n) * ln(l / o->known.size));
    o->known.t = s->t;
    if (mine) {          /* the bird that was known stays known until the new one has moved */
        s->known = o->known;
        s->known_of = o->serial;
    }
}

/* A bird does not fly backwards: what its speed has against the way its head points falls away. */
static void forward(struct bird_thing *o)
{
    double back = min2(o->v.x * o->nose.x + o->v.y / 1.5 * o->nose.y, 0);

    o->v.x -= back * o->nose.x;
    o->v.y -= back * o->nose.y * 1.5;
}

/* A look at the held bird. */
static void follow(struct bird *s, struct bird_thing *o, struct said *a)
{
    double score = max2(a->body, a->head);

    if (a->skull && !is_head(s, o, *a->skull, a->head))
        a->skull = 0;
    gain(s, o, a);
    if (score < LIVE) {
        if (o->yes < SURE_LOOKS && o->dark >= BLIND_LOOKS && sum(s, o, 0) <= OFF) {
            ban(s->ban, &s->nban, (struct bird_ban){ o->b, max2(o->top, o->score) + BAN_RISE, s->t + BAN_S * HZ });
            s->obj = -1;
        }
        return;
    }
    o->yes += score >= SURE_SCORE;
    if (a->box && a->body >= LIVE) {
        if (o->miss)
            found_at(o, *a->box);
        takes(o, *a->box);
        if (!cut_off(o->b, s->look.win))
            stretch(o, ext(o->b), LENGTH_EXAMINER);
    } else if (o->miss && a->skull && !has(o->b, mid(*a->skull), 0))
        drawn(o, *a->skull);
    o->miss = 0;
    if (a->head >= HEAD_KEEP && a->skull) {
        o->head = *a->skull;
        o->has_head = 1;
    }
}

/* A look at a candidate.  Others on the body that the examiner just boxed are the same thing. */
static void judge(struct bird *s, struct bird_thing *q, const struct said *a)
{
    gain(s, q, a);
    if (a->box && a->body >= LIVE) {
        struct bird_box b = *a->box;
        int n = 0;

        q->b = b;
        q->miss = 0;
        moved(s, q);
        for (int i = 0; i < s->ncand; i++) {
            struct bird_thing *c = cand(s, i);

            if (c != q && (c->cls == 1 ? has(b, mid(c->b), 0) : iou(c->b, b) > .3)) {
                q->looks = max2(q->looks, c->looks);
                q->top = max2(q->top, c->top);
            } else
                s->cand[n++] = s->cand[i];
        }
        s->ncand = n;
        if (q->cls == 1)
            q->cls = 4;
    }
    if (may_lock(s, q)) {
        if (a->box)
            q->b = *a->box;
        lock(s, q, a->head >= HEAD_KEEP ? a->skull : 0);
        q->yes = 1;
    }
}

static void look_said(struct bird *s, struct bird_thing *q, const struct bird_hit *d, int n)
{
    struct bird_thing *o = held(s), *old;
    const struct bird_box *b = 0;
    struct said a;
    double top = 0;

    if (q == o) {
        for (int i = 0; i < n; i++)
            if (body(d[i].cls) && d[i].score >= 600 && d[i].score > top && iou(d[i].b, o->b) > .3) {
                b = &d[i].b;
                top = d[i].score;
            }
        vote(s, o, d, n, b);
    }
    a = read_look(s, d, n, q, s->look.age);
    if (max2(a.body, a.head) >= LIVE) {
        q->dark = 0;
        q->seen_at = s->look.win.width / max2(ext(q->b), 1e-4);
    } else
        q->dark++;
    if (q == o) {
        follow(s, o, &a);
        forward(o);
    } else
        judge(s, q, &a);
    o = held(s);
    if (o == q) {
        show(s, o);
        if (a.box && a.body >= 800 && a.head >= 600 && o->yes >= SURE_LOOKS)
            write_length(s, o, ext(*a.box));
        if (a.box && a.body >= LIVE)
            o->nose = a.way;
    }
    if (o && o->back) {
        o->yes = imax(o->yes, o->back);
        o->back = 0;
    }
    if (s->old < 0)
        return;
    old = s->pool + s->old;
    q->fresh++;
    if (o && listed(s, s->old) && old->fresh && o->fresh && !old->dark && old->rate > o->rate + REGRET)
        lock(s, old, 0);
}

/* The head that the examiner has just seen becomes the mark; its eye stays a while longer than it is seen. */
static void set_mark(struct bird *s, struct bird_thing *o, const struct bird_hit *d, int n, int k)
{
    struct bird_mark *m = &s->mark;
    const struct bird_hit *h = 0, *e = 0;
    int same = m->on && m->of == name(s, o);

    for (int i = 0; i < n; i++)
        if (d[i].cls == 1 && has(o->b, mid(d[i].b), .1) && is_shown(s, o, d[i].b) && (!h || d[i].score > h->score))
            h = d + i;
    if (!h)
        return;
    for (int i = 0; i < n; i++)
        if (eye(d[i].cls) && d[i].score >= (same && m->eye ? EYE_STAYS : EYE_SURE) && has(h->b, mid(d[i].b), 0) && (!e || d[i].score > e->score))
            e = d + i;
    m->k = k;
    if (!e && same && m->eye && ++m->blind < MARK_BLIND)
        return;
    if (!same)
        m->v = (struct bird_point){ 0, 0 };
    m->on = 1;
    m->of = name(s, o);
    m->j = k;
    m->fit = 1;
    m->blind = m->eye = 0;
    m->size = ext(h->b);
    m->at = mid(e ? e->b : h->b);
    m->head = shifted(h->b, -m->at.x, -m->at.y);
    if (e) {
        m->eye = e->cls;
        m->eye_score = e->score;
        m->eye_box = shifted(e->b, -m->at.x, -m->at.y);
    }
}

/* A thing goes to another place and keeps its way. */
static void put(struct bird_thing *q, double x, double y, int at)
{
    q->b = shifted(q->b, x, y);
    q->head = shifted(q->head, x, y);
    if (at && q->at_t) {
        q->at.x += x;
        q->at.y += y;
    }
}

void bird_answer(struct bird *s, struct bird_hit *d, int n, int k)
{
    struct bird_look *l = &s->look;
    struct bird_thing *q = s->pool + l->target, *o;
    struct bird_part *part = s->part;
    int kind = l->kind, late = k != l->k;

    l->kind = NO_LOOK;
    for (int i = 0; i < n; i++)
        d[i].out = 0;
    if (kind == NO_LOOK)
        return;
    if (kind == AT_PICTURE || !q->live || q->serial != l->serial) {
        found(s, d, n, kind == AT_PICTURE ? 0 : ASIDE);
        sweep(s);
        return;
    }
    /* the target stands where it was in the picture of the look until the answer is weighed */
    if (late)
        l->to = (struct bird_point){ l->there.x - mid(q->b).x, l->there.y - mid(q->b).y };
    else if (kind != BETWEEN)
        l->to = (struct bird_point){ 0, 0 };
    put(q, l->to.x, l->to.y, late);
    look_said(s, q, d, n);
    q->live = 2;
    found(s, d, n, ASIDE);
    o = held(s);
    if (o) {
        struct bird_mark *m = &s->mark;
        double x = late ? middle_of(part).x - l->anchor.x : 0, y = late ? middle_of(part).y - l->anchor.y : 0;          /* the way of the bird since then */

        set_mark(s, o, d, n, l->k);
        if (late && m->on && m->k == l->k && m->j == l->k) {
            m->at.x += x;
            m->at.y += y;
            m->j = k;
        }
        if (kind == BETWEEN) {
            if (!o->dark) {
                s->seen_k = late ? k - 1 : k;
                s->seen_of = o->serial;
            }
            if (o == q) {
                *part = part_of(shifted(o->b, x, y), part->score, part->seen);
                if (m->on && m->k == l->k)
                    mark_parts(s, 1);
            }
        }
    }
    put(q, -l->to.x, -l->to.y, late);
    sweep(s);
}

/* ---- for the focus ---- */

static int worth_a_try(struct bird *s, const struct bird_thing *q, int rest)
{
    return s->t - seen_last(q) <= 3 && q->hits + (q->looks > 0) >= TRY_LOOKS && sum(s, q, 0) >= TRY_LEAST
        && !(rest && s->home_t && dist(q->b, s->home) >= TRY_NEAR * max2(ext(s->home), ext(q->b)));
}

/* While nothing is held the focus tries the candidates: a blurred bird cannot prove itself, so the picture has to become sharp there first.  `rest`: a bird was just lost and the focus stays with its place. */
int bird_trial(struct bird *s, int k, double fps, int rest)
{
    struct bird_try *t = &s->tried;
    struct bird_thing *q = 0;

    if (s->obj >= 0) {
        t->on = s->nrest = 0;
        return 0;
    }
    for (int i = 0; i < s->ncand && t->on && !q; i++)
        if ((cand(s, i)->serial == t->serial || on_place(cand(s, i)->b, t->b)) && worth_a_try(s, cand(s, i), rest))
            q = cand(s, i);
    if (!q || k - t->since >= TRY_S * fps) {          /* the next one, and this place later again */
        if (t->on)
            ban(s->rest, &s->nrest, (struct bird_ban){ t->b, 0, k + TRY_AGAIN_S * fps });
        expire(s->rest, &s->nrest, k);
        t->on = 0;
        q = 0;
        for (int i = 0; i < s->ncand; i++)
            if (worth_a_try(s, cand(s, i), rest) && !banned(s->rest, s->nrest, cand(s, i)->b) && (!q || sum(s, cand(s, i), 0) > sum(s, q, 0)))
                q = cand(s, i);
        if (!q)
            return 0;
        t->n++;
        t->since = k;
    }
    t->on = 1;
    t->serial = q->serial;
    t->b = q->b;
    s->out[0] = t->n;
    s->out[1] = q->b.x0;
    s->out[2] = q->b.y0;
    s->out[3] = q->b.x1;
    s->out[4] = q->b.y1;
    s->out[5] = q->score;
    return 1;
}

int bird_sighted(struct bird *s, int k)
{
    const struct bird_thing *o = held(s);

    if (!o)
        return 0;
    return (o->miss && o->dark) | (k && ((k - 1) % s->every ? s->seen_of == o->serial && s->seen_k == k - 1 : !o->miss)) << 1;
}

int bird_proven(const struct bird *s) { return s->obj >= 0 && s->pool[s->obj].yes >= SURE_LOOKS; }

int bird_stays(const struct bird *s)
{
    const struct bird_thing *o;

    if (!bird_proven(s))
        return 0;
    o = s->pool + s->obj;
    return o->miss <= 1 && o->dark <= 1 && o->rate >= VIE_LOW && bird_in_area(s, o->b) && (s->area != BIRD_3D || has(o->b, s->point, .2));
}

/* ---- the start ---- */

static void anew(struct bird *s, int area, int every)
{
    clear(s, __builtin_offsetof(struct bird, keep));
    s->area = area;
    s->every = every;
    s->obj = s->old = s->side = -1;
    s->tile = 1;
}

void bird_again(struct bird *s)
{
    struct bird_point point = s->point, cells = s->cells;
    int held = s->held, ids = s->ids;

    anew(s, s->area, s->every);
    s->point = point;
    s->cells = cells;
    s->held = held;
    s->ids = ids;
}

void bird_start(struct bird *s, const struct bird_net *net, int area, int every)
{
    anew(s, area, every);
    for (int i = 0; i < 6; i++) {
        s->keep[0][i] = net->keep[0][i];
        s->keep[1][i] = net->keep[1][i];
        s->first[i] = net->first[i];
    }
    for (int i = 0; i < 4; i++)
        s->finder_says[i] = net->finder_says[i] / 100.0;
    for (int i = 0; i < 5; i++)
        s->examiner_says[i] = net->examiner_says[i] / 100.0;
}
