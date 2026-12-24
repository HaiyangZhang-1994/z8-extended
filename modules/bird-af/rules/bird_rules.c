/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Which of the things in the picture is the bird, and where both networks look next.
 *
 * The box of the held bird always lies in the picture of now: the image tracker
 * takes it along, and the hits of the finder, whose picture is older, come
 * already moved to where they would be now.
 */
#include "bird_inside.h"

enum { NO_LOOK, AT_THING, AT_PICTURE };

static int body(int cls) { return cls == 0 || cls >= 4; }
static int eye(int cls) { return cls == 2 || cls == 3; }
static struct bird_thing *held(struct bird *s) { return s->obj < 0 ? 0 : s->pool + s->obj; }
static struct bird_thing *cand(struct bird *s, int i) { return s->pool + s->cand[i]; }
static double long_of(const struct bird_thing *o) { return max2(o->w, o->h / 1.5); }
static int proven(const struct bird_thing *o) { return o->yes >= SURE_LOOKS; }
static int out_of_sight(const struct bird *s, const struct bird_thing *o, double ms) { return s->ms - o->seen >= ms; }
static int age(const struct bird *s, const struct bird_thing *q) { return q->at_t ? imin(s->t - q->at_t, 6) : 0; }          /* steps since its place was known */
static struct bird_box ahead(const struct bird_thing *q, double n) { return shifted(q->b, q->v.x * n, q->v.y * n); }

/* ---- the list of candidates ---- */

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

        if (!c->live || (c->live == 1 && c->mark < s->t && i != s->obj && (!q || c->mark < q->mark)))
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
    q->zoom = 1 / width;
    q->mark = s->t;
    q->serial = ++s->made;
    list(s, q - s->pool);
    return q;
}

static void sweep(struct bird *s)
{
    for (int i = 0; i < BIRD_POOL; i++)
        s->pool[i].live = i == s->obj;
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
    if (h->cls != 1 || q->cls == 1)          /* a head on it leaves the body where the examiner has seen it */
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
    double l = max2(max2(ext(o->b), long_of(o)), .01), n = o->miss + 1, u = o->v.x * n, v = o->v.y * n;
    struct bird_point m = mid(b), a = mid(o->b);
    double x = m.x - a.x, y = m.y - a.y;

    return min2(hyp(x, y / 1.5), hyp(x - u, (y - v) / 1.5) + PATH * hyp(u, v / 1.5)) / l + fold(ext(b), l);
}

/*
 * The body among the hits that is the held bird, the best fit first; `keep`:
 * the score that it needs unless it lies on the bird, by class, or 0.
 * A hit of another size is a neighbour, or both in one box, and so is one at
 * another place where the image tracker has just seen the bird go: it counts
 * once two looks in a row have not shown the bird itself.
 */
static const struct bird_hit *body_of(const struct bird_thing *o, const struct bird_hit *d, int n, const double *keep)
{
    const int sure = o->miss < LEAP;
    const double most = sure && o->followed ? TIE : FITS;
    const struct bird_hit *best = 0;
    double key = 0;

    for (int i = 0; i < n; i++) {
        const struct bird_hit *h = d + i;
        const double e = odd(o, h->b), v = e - .0005 * h->score, r = ext(h->b) / max2(long_of(o), 1e-3);

        if (!h->out && body(h->cls) && e < most && (!sure || (1 / ALIKE < r && r < ALIKE)) && (!keep || h->score >= keep[h->cls] || iou(h->b, o->b) >= .4) && (!best || v < key)) {
            best = h;
            key = v;
        }
    }
    return best;
}

static int near_bird(const struct bird_thing *o, const struct bird_hit *d, double least)
{
    return iou(d->b, o->b) >= .33 || odd(o, d->b) < least || (d->cls == 1 && within(o->b, mid(d->b)));
}

/* A place that the focus has tried. */
static int on_place(struct bird_box b, struct bird_box x) { return dist(x, b) / max2(max2(ext(x), ext(b)), 1e-4) + fold(ext(b), max2(ext(x), 1e-4)) < .6; }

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

/* A head that touches a body of the same look, one that may start a candidate itself. */
static int on_a_body(const struct bird *s, const struct bird_hit *h, const struct bird_hit *d, int n)
{
    while (n--)
        if (!d[n].out && body(d[n].cls) && d[n].score >= s->first[d[n].cls] && iou(h->b, d[n].b) > 0)
            return 1;
    return 0;
}

/* The i-th of 2 n hits that may start a candidate, bodies before heads without one; 0: this one may not. */
static const struct bird_hit *starter(const struct bird *s, const struct bird_hit *d, int n, int i)
{
    const struct bird_hit *h = d + i % n;

    return h->out || (i < n ? !body(h->cls) : h->cls != 1 || on_a_body(s, h, d, n)) ? 0 : h;
}

/* ---- the evidence ---- */

/* That this is the bird: the best hit of the finder and all looks of the examiner. */
static double sum(const struct bird *s, const struct bird_thing *q)
{
    const double *w = s->finder_says;

    return q->looks + FINDER_SHARE * (w[0] + w[1] * (q->top / 1000) + w[2] * (max2(q->top - 850, 0) / 100) + w[3] * (q->cls == 1));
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

/* The box is that of the held bird; one that looks different or stands elsewhere has to prove itself again.  What the image tracker did not see of its way gives its speed; a whole box gives its size, slowly, for wings open and close. */
static void takes(struct bird_thing *o, struct bird_box b, int whole)
{
    if (odd(o, b) > TIE)
        o->rates = o->yes = o->certain = 0;
    speed(&o->v, mid(o->b), mid(b), o->miss + 1);
    o->b = b;
    if (whole) {
        o->w += SIZE_PACE * (b.x1 - b.x0 - o->w);
        o->h += SIZE_PACE * (b.y1 - b.y0 - o->h);
    }
}

/* ---- the lock ---- */

/* A candidate in the area takes the lock with enough evidence.  From a held bird it does when its looks say more in the mean, by VIE_AHEAD and over as many looks, for single ones go up and down; not in the sum: the held one gets more looks.  What has had no look yet has no mean, and gets its look first.  One that is certain and in sight is not up for it: a bird that turns its back says less than its neighbour that shows its face. */
static int may_lock(struct bird *s, const struct bird_thing *q)
{
    const struct bird_thing *o = held(s);

    if (sum(s, q) < YES || !bird_in_area(s, q->b))
        return 0;
    return !o || ((!o->certain || out_of_sight(s, o, COVERED_MS)) && o->rates && q->rates >= imin(o->rates, SURE_LOOKS) && q->rate > o->rate + VIE_AHEAD);
}

/* The held bird is one of the candidates again, with what speaks against it. */
static void let_go(struct bird *s)
{
    struct bird_thing *o = held(s);

    if (!o)
        return;
    o->looks = min2(o->looks, 0);
    o->miss = 0;
    o->hits = o->count = 1;
    o->mark = s->t;
    list(s, s->obj);
    s->obj = -1;
}

static void lock(struct bird *s, struct bird_thing *q)
{
    let_go(s);
    s->obj = q - s->pool;
    drop(s, s->obj);
    q->w = q->b.x1 - q->b.x0;
    q->h = q->b.y1 - q->b.y0;
    if (q->cls == 1) {          /* a head alone: the bird is about three times as long */
        q->w *= 3;
        q->h *= 3;
    }
    q->miss = q->yes = q->dark = 0;
    q->has_head = q->eye = 0;
    q->looks = max2(q->looks, 0) + TRUST;
    q->seen = s->ms;
}

/* ---- the head ---- */

static struct bird_point on_bird(struct bird_box b, struct bird_box bird, double l)
{
    struct bird_point m = mid(b), a = mid(bird);

    l = max2(l, 1e-3);
    return (struct bird_point){ (m.x - a.x) / l, (m.y - a.y) / 1.5 / l };
}

static double apart(struct bird_point a, struct bird_point b) { return hyp(a.x - b.x, a.y - b.y); }

/* The bird can hardly have turned its head since then. */
static int fresh(const struct bird *s, unsigned int then) { return then && s->ms - then <= TURNS_MS / 2; }

/* The best eye in a head; 0: none. */
static const struct bird_hit *eye_in(const struct bird_hit *h, const struct bird_hit *d, int n)
{
    const struct bird_hit *e = 0;

    for (int i = 0; i < n; i++)
        if (eye(d[i].cls) && has(h->b, mid(d[i].b), 0) && (!e || d[i].score > e->score))
            e = d + i;
    return e;
}

/* What a look says for the eye, and against it, log-odds. */
static double eye_says(const struct bird_hit *e, int by) { return clip(((e ? e->score : 0) - EYE_EVEN[by]) / EYE_STEP, -EYE_NONE[by], EYE_LOOK); }

/* What a head counts by itself; an eye in it says as much again. */
static double speaks(const struct bird_hit *h, const struct bird_hit *d, int n, int by)
{
    return min2(SPEAKS * (h->score - HEAD_KEEP) + SPEAKS_SURE * max2(h->score - SURE_HEAD, 0), SPEAKS_MOST) + clip(eye_says(eye_in(h, d, n), by), 0, 1);
}

/*
 * The head has one place on the bird, in lengths from its middle.  A head seen
 * there, or where the picture has carried the last one, speaks for the place
 * and moves it; one seen elsewhere speaks against it, and takes over once
 * nothing is left.  So a wing that looks like a head for one look changes
 * nothing, and a bird that turns round has its head back after two.  While two
 * heads contradict each other the body decides.  The eye comes and goes when all
 * looks together say so, never by one alone: its score goes up and down from look
 * to look.  by: 0 the finder, 1 the examiner.
 */
static void find_head(struct bird *s, struct bird_thing *o, const struct bird_hit *d, int n, int by)
{
    const double l = max2(long_of(o), 1e-3);
    const struct bird_point carried = fresh(s, o->headed) ? on_bird(o->head, o->b, l) : o->skull;
    const struct bird_hit *is = 0, *rival = 0, *e = 0;
    struct bird_point at = o->skull, to = at;
    double one = 0, other = 0;
    int heads = 0;

    for (int i = 0; i < n; i++) {
        const struct bird_hit *h = d + i;
        const struct bird_point a = on_bird(h->b, o->b, l);
        const double r = ext(h->b) / l;
        double w;

        if (h->cls != 1 || h->score < HEAD_KEEP || r > .75 || !has(o->b, mid(h->b), .15))
            continue;
        heads++;
        w = speaks(h, d, n, by);
        if (o->says > 0 && min2(apart(a, o->skull), apart(a, carried)) < SIDE_NEAR) {
            if (!is || w > one) {
                is = h;
                one = w;
                at = a;
            }
        } else if (!rival || w > other) {
            rival = h;
            other = w;
            to = a;
        }
    }
    if (heads == 1 && (is ? is : rival)->score >= LONE_HEAD) {          /* a faint one counts where nothing else looks like a head */
        one = is ? max2(one, ALONE) : 0;
        other = rival ? max2(other, ALONE) : 0;
    }
    o->says = min2(o->says * SIDE_STAYS + one, SIDE_TOP) - other;
    if (is) {
        const double r = SIDE_GOES * min2(one / SPEAKS_LOW, 1);

        o->skull.x += r * (at.x - o->skull.x);
        o->skull.y += r * (at.y - o->skull.y);
    }
    if (rival && o->says <= 0) {
        o->says = min2(max2(-o->says, .5 * other), other);
        o->skull = to;
        o->eye_sum = o->eye_on = 0;
        o->turned = s->ms;
        is = rival;
    }
    if (!is)
        return;
    o->head = is->b;
    o->headed = s->ms;
    if (o->says < LEADS)
        return;
    o->has_head = 1;
    e = eye_in(is, d, n);
    one = eye_says(e, by);
    o->eye_sum = clip(o->eye_sum + (o->eye_sum ? EYE_SHARE : 1) * one, -EYE_SURE, EYE_SURE);          /* the first look at a head counts whole */
    if (mag(o->eye_sum) >= EYE_SURE)
        o->eye_on = o->eye_sum > 0;
    if (o->eye_on && one > 0) {
        o->eye = e->cls;
        o->eye_box = e->b;
        o->eye_score = e->score;
    }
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

            if (c->cls != 1 && (!q || c->score > q->score) && (!c->asks || sum(s, c) >= VISIT))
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
    } else if (o && o->miss & 1)          /* the zoom of the last hit */
        z = limit(o->zoom, o);
    s->out[0] = p.x;
    s->out[1] = p.y;
    s->out[2] = z;
}

/* ---- the answer of the finder ---- */

/* The held bird in this look; 0: missed. */
static int find_bird(struct bird *s, struct bird_thing *o, const struct bird_hit *d, int n)
{
    const double *keep = s->keep[s->how];
    const struct bird_box from = fresh(s, o->headed) ? o->head : o->b;
    const struct bird_hit *best = body_of(o, d, n, keep);
    double key = 0;

    if (best) {
        o->cut = cut_off(best->b, s->win);
        takes(o, best->b, !o->cut);
        o->score = best->score;
        o->top = max2(o->top, best->score);
        o->mark = s->t;
        o->zoom = 1 / s->win.width;
        return 1;
    }
    for (int i = 0; i < n; i++)          /* a head alone keeps it: one on the bird, or one near the last head, which takes the box along */
        if (d[i].cls == 1 && !d[i].out && d[i].score >= keep[1] && (!best || dist(d[i].b, from) < key)) {
            best = d + i;
            key = dist(d[i].b, from);
        }
    if (!best)
        return 0;
    if (!within(o->b, mid(best->b))) {
        const struct bird_point a = mid(best->b), b = mid(from);

        if (!fresh(s, o->headed) || key > NOD * long_of(o) * (1 + o->miss))
            return 0;
        o->b = shifted(o->b, a.x - b.x, a.y - b.y);
    }
    return 1;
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
        const struct bird_hit *h = starter(s, d, n, i);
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

/* The evidence fades, and who has gathered enough takes the lock. */
static void weigh(struct bird *s)
{
    const double left = s->before ? ex(-(double)(s->ms - s->before) / FORGETS_MS) : 1;

    s->before = s->ms;
    if (held(s))
        held(s)->looks *= left;
    for (int i = 0; i < s->ncand; i++) {
        struct bird_thing *q = cand(s, i);

        q->looks *= left;
        if (q->mark == s->t)
            moved(s, q);
    }
    for (int i = 0; i < s->ncand; i++)
        if (cand(s, i)->mark == s->t && may_lock(s, cand(s, i))) {
            lock(s, cand(s, i));
            return;
        }
}

/* Wide areas take birds that touch them; a followed one gets one more cell all round. */
int bird_in_area(const struct bird *s, struct bird_box b)
{
    struct bird_point m = mid(b);
    int n = s->main != 0;

    return !s->cells.x || (mag(m.x * 384 - (int)(s->point.x * 383)) < (s->cells.x / 2 + n) * 256 / 21.5 + (b.x1 - b.x0) * 192
        && mag(m.y * 256 - (int)(s->point.y * 255)) < (s->cells.y / 2 + n) * 288 / 21.5 + (b.y1 - b.y0) * 128);
}

static struct bird_part part_of(struct bird_box b, double score)
{
    return (struct bird_part){ (b.x0 + b.x1) * 192, (b.y0 + b.y1) * 128, (b.x1 - b.x0) * 384, (b.y1 - b.y0) * 256, (int)score, 1 };
}

/* What the display, the focus and the image tracker get from the last look. */
static void show(struct bird *s)
{
    struct bird_thing *o = held(s);

    s->main = o ? name(s, o) : 0;
    for (int i = 0; i < BIRD_PARTS; i++)
        s->part[i].on = 0;
    if (!o)
        return;
    s->part[BIRD_BODY] = part_of(o->b, o->score);
    if (o->has_head)
        s->part[BIRD_HEAD] = part_of(o->head, 900);
    if (o->has_head && o->eye)
        s->part[o->eye == 2 ? BIRD_EYE_L : BIRD_EYE_R] = part_of(o->eye_box, o->eye_score);
}

int bird_step(struct bird *s, struct bird_view win, struct bird_hit *d, int n, unsigned int ms)
{
    struct bird_thing *o = held(s);
    const struct bird_thing *was = o;
    int all = n, saw = 0;

    n = 0;
    for (int i = 0; i < all; i++)
        if (bird_in_area(s, d[i].b)) {
            d[n] = d[i];
            d[n].out = max2((d[i].b.x1 - d[i].b.x0) * 384, (d[i].b.y1 - d[i].b.y0) * 256) < SMALLEST[d[i].cls];
            n++;
        }
    s->win = win;
    s->ms = ms;
    s->t++;
    if (o) {
        const int seen = saw = find_bird(s, o, d, n);

        o->has_head = o->eye = 0;
        o->miss = seen ? 0 : o->miss + 1;
        if (seen)
            o->seen = ms;
    }
    find_others(s, d, n);
    weigh(s);
    if (o == held(s) && o && out_of_sight(s, o, HIDDEN_MS))
        let_go(s);
    o = held(s);
    saw = o && (saw || o != was);          /* one that has just taken the lock was seen, too */
    if (o && !o->miss)
        find_head(s, o, d, n, 0);
    show(s);
    sweep(s);
    return saw;
}

struct bird_point bird_speed(const struct bird *s) { return s->obj < 0 ? (struct bird_point){ 0, 0 } : s->pool[s->obj].v; }

void bird_goes(struct bird *s, int followed, struct bird_point way)
{
    struct bird_thing *o = held(s);

    if (!o)
        return;
    o->followed = (signed char)followed;
    o->b = shifted(o->b, way.x, way.y);
    o->head = shifted(o->head, way.x, way.y);
    o->eye_box = shifted(o->eye_box, way.x, way.y);
    for (int i = 0; i < BIRD_PARTS; i++) {
        s->part[i].x += way.x * 384;
        s->part[i].y += way.y * 256;
    }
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

/* The k-th tile of a search in rows and columns. */
static struct bird_point tile(int k)
{
    int n = IDLE_TILES, q = (n * n / 2 + k * (n + 1)) % (n * n);
    double e = .5 / IDLE_ZOOM, w = (1 - 2 * e) / (n - 1);

    return (struct bird_point){ e + q % n * w, e + q / n * w };
}

/* Keeps what the answer will need: it may come after the next look of the finder. */
static int look_at(struct bird *s, struct bird_point p, double a, struct bird_thing *q)
{
    struct bird_look *l = &s->look;

    l->t = s->t;
    l->win = (struct bird_view){ clip(p.x - a / 2, 0, 1 - a), clip(p.y - a / 2, 0, 1 - a), a };
    l->kind = q ? AT_THING : AT_PICTURE;
    if (q) {
        l->target = q - s->pool;
        l->serial = q->serial;
        l->age = q == held(s) ? 0 : age(s, q);
    }
    s->out[0] = p.x;
    s->out[1] = p.y;
    s->out[2] = a;
    return 1;
}

static int look_at_bird(struct bird *s, struct bird_thing *o)
{
    return look_at(s, mid(o->b), min2(1, window(o, long_of(o), o->dark - 1) * (1 + WIDEN * imin(o->miss, 4))), o);
}

/* With a look of the finder: the bird until it is proven, and every other time the best of the others; beside a bird that is certain, one that may be a bird as well.  Without a bird the best candidate, or a search. */
int bird_aim(struct bird *s)
{
    struct bird_thing *o = held(s), *q = 0;
    double key = 0;
    int seen = 0, n, r;

    s->look.kind = NO_LOOK;
    for (int i = 0; i < s->ncand; i++)
        seen |= cand(s, i)->mark == s->t;
    for (int i = 0; i < s->ncand; i++) {
        struct bird_thing *c = cand(s, i);
        double v = c->score / 1000 + .5 * c->looks + !c->rates - .1 * (c->visits - 1) - .1 * c->miss;          /* one that has had no look yet goes before one that is no sure bird */

        if ((!seen || c->mark == s->t) && (!q || v > key)) {
            q = c;
            key = v;
        }
    }
    if (o && !(q && seen && s->t & 1 && (!o->certain || sum(s, q) >= GUEST)))
        return (s->every < 2 || !proven(o)) && look_at_bird(s, o);          /* a proven bird gets its look on the next picture */
    if (!q) {
        if (s->area == BIRD_WIDE)
            return 0;
        if (s->area == BIRD_AUTO)
            return look_at(s, tile(++s->tile), 1 / IDLE_ZOOM, 0);
        return s->idle++ & 1 ? look_at(s, s->point, 1 / 1.5, 0) : look_at(s, (struct bird_point){ .5, .5 }, 1, 0);
    }
    n = q->visits++;
    r = age(s, q);
    key = window(q, ext(q->b) * (q->cls == 1 ? 3 : 1), q->dark ? q->dark : n);
    if (!q->seen_at)
        key = min2(key * VIEWS[n & 1] * (1 + .2 * r), 1);
    return look_at(s, mid(ahead(q, r)), key, q);
}

/* On a picture between two looks of the finder: the bird. */
int bird_between(struct bird *s)
{
    struct bird_thing *o = held(s);

    s->look.kind = NO_LOOK;
    return o && look_at_bird(s, o);
}

/* ---- the answer of the examiner ---- */

struct said { double body, head, blur; const struct bird_box *box, *skull; };          /* what a look says about one thing */

static struct said read_look(struct bird *s, const struct bird_hit *d, int n, const struct bird_thing *q, double steps)
{
    const struct bird_hit *own = q == held(s) ? body_of(q, d, n, 0) : 0;
    struct said a = { own ? own->score : 0, 0, own ? own->blur : 0, own ? &own->b : 0, 0 };
    struct bird_box b = ahead(q, steps), in = b;
    double l = max2(ext(b), 1e-4);
    const int skull = q->cls == 1 && q != held(s);          /* a candidate that is a head alone */

    for (int i = 0; i < n && q != held(s); i++) {
        struct bird_box x = d[i].b;
        double r = ext(x) / l;

        if (body(d[i].cls) && (!a.box || d[i].score > a.body) && (skull ? has(x, mid(b), 0) : iou(x, b) > .2 || (dist(x, b) < .5 * max2(l, ext(x)) && .33 < r && r < 3))) {
            a.box = &d[i].b;
            a.body = d[i].score;
            a.blur = d[i].blur;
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

/* What a look adds. */
static void gain(struct bird *s, struct bird_thing *q, const struct said *a)
{
    const double *w = s->examiner_says;
    const double one = max2(w[0] + w[1] * (a->body / 1000) + w[2] * (a->head / 1000) + w[3] * (max2(min2(a->body, a->head) - 750, 0) / 250), LEAST);

    if (a->box && a->body >= LIVE)
        q->blur += BLUR_PACE * (a->blur - q->blur);
    q->rates++;
    q->rate += max2(.3, 1.0 / q->rates) * (one - q->rate);
    q->certain |= q->rates >= SURE_LOOKS && q->rate >= SURELY;
    q->looks = clip(q->looks + LOOK_SHARE * one, q == held(s) ? -TOP : LOW[s->how], TOP);
}

/* Hits that are not the target become candidates; the finder has not seen them, so its part of the sum stays low. */
static void found(struct bird *s, struct bird_hit *d, int n, double least)
{
    const struct bird_thing *o = held(s);

    for (int i = 0; i < n; i++)
        d[i].out = d[i].score < max2(s->first[d[i].cls], least) || (d[i].cls != 1 && ext(d[i].b) * LOOK_PX < 8);
    for (int i = 0; i < 2 * n; i++) {
        const struct bird_hit *h = starter(s, d, n, i);
        struct bird_thing *q;
        struct said a;

        if (!h || !bird_in_area(s, h->b) || (o && near_bird(o, h, FITS)) || first_same(s, h->b))
            continue;
        q = new_thing(s, h, PLAIN, s->look.win.width);
        if (!q)
            return;
        q->hits = 0;
        a = read_look(s, d, n, q, 0);
        gain(s, q, &a);
    }
}

/* A look at the held bird. */
static int follow(struct bird *s, struct bird_thing *o, const struct said *a, const struct bird_hit *d, int n)
{
    const double score = max2(a->body, a->head);

    o->has_head = o->eye = 0;
    gain(s, o, a);
    o->yes += score >= SURE_SCORE;
    if (score < LIVE) {
        if (out_of_sight(s, o, HIDDEN_MS) || (!proven(o) && o->dark >= BLIND_LOOKS && sum(s, o) <= OFF))
            let_go(s);
        return 0;
    }
    o->seen = s->ms;
    if (a->body >= LIVE)
        takes(o, *a->box, !cut_off(*a->box, s->look.win));
    else if (o->miss && !has(o->b, mid(*a->skull), 0)) {
        const struct bird_point x = mid(*a->skull), y = mid(o->headed ? o->head : o->b);

        o->b = shifted(o->b, x.x - y.x, x.y - y.y);
    }
    o->miss = 0;
    find_head(s, o, d, n, 1);
    return 1;
}

/* A look at a candidate; 1: it takes the lock, which nothing can that the look does not show.  Others on the body that the examiner just boxed are the same thing. */
static int judge(struct bird *s, struct bird_thing *q, const struct said *a)
{
    gain(s, q, a);
    if (max2(a->body, a->head) < LIVE)
        return 0;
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
    if (!may_lock(s, q))
        return 0;
    if (a->box)
        q->b = *a->box;
    lock(s, q);
    q->yes = max2(a->body, a->head) >= SURE_SCORE;
    return 1;
}

int bird_answer(struct bird *s, struct bird_hit *d, int n, unsigned int ms)
{
    struct bird_look *l = &s->look;
    struct bird_thing *q = s->pool + l->target;
    const int kind = l->kind, late = s->t - l->t;
    int saw = 0;

    l->kind = NO_LOOK;
    s->ms = ms;
    for (int i = 0; i < n; i++)
        d[i].out = 0;
    if (kind == NO_LOOK)
        return 0;
    if (kind == AT_THING && q->live && q->serial == l->serial) {
        struct said a;

        for (int i = 0; i < n && q != held(s); i++)          /* the finder has looked again since then, and the candidate has gone on; the held bird is brought along by the picture */
            d[i].b = shifted(d[i].b, q->v.x * late, q->v.y * late);
        a = read_look(s, d, n, q, q == held(s) || !late ? l->age : age(s, q));

        if (max2(a.body, a.head) >= LIVE) {
            q->dark = 0;
            q->seen_at = l->win.width / max2(ext(q->b), 1e-4);
        } else
            q->dark++;
        saw = q == held(s) ? follow(s, q, &a, d, n) : judge(s, q, &a);
        q->live = 2;
        found(s, d, n, ASIDE);
        show(s);
    } else
        found(s, d, n, kind == AT_PICTURE ? 0 : ASIDE);
    sweep(s);
    return saw;
}

/* ---- for the focus ---- */

static int worth_a_try(struct bird *s, const struct bird_thing *q)
{
    return bird_in_area(s, q->b) && s->t - imax(q->at_t, q->mark) <= 3 && q->hits + (q->looks > 0) >= TRY_LOOKS && sum(s, q) >= TRY_LEAST;
}

/* While nothing is held the focus tries the candidates: a blurred bird cannot prove itself, so the picture has to become sharp there first. */
int bird_trial(struct bird *s, int k, double fps)
{
    struct bird_try *t = &s->tried;
    struct bird_thing *q = 0;
    int m = 0;

    if (s->obj >= 0) {
        t->on = s->nrest = 0;
        return 0;
    }
    for (int i = 0; i < s->ncand && t->on && !q; i++)
        if ((cand(s, i)->serial == t->serial || on_place(cand(s, i)->b, t->b)) && worth_a_try(s, cand(s, i)))
            q = cand(s, i);
    if (!q || k - t->since >= TRY_S * fps) {          /* the next one, and this place later again */
        for (int i = 0; i < s->nrest; i++)
            if (s->rest[i].until > k)
                s->rest[m++] = s->rest[i];
        s->nrest = m;
        if (t->on)
            s->rest[s->nrest < BIRD_RESTS ? s->nrest++ : 0] = (struct bird_rest){ t->b, k + TRY_AGAIN_S * fps };
        t->on = 0;
        q = 0;
        for (int i = 0; i < s->ncand; i++) {
            struct bird_thing *c = cand(s, i);
            int free = worth_a_try(s, c);

            for (int j = 0; j < s->nrest; j++)
                free &= !on_place(c->b, s->rest[j].b);
            if (free && (!q || sum(s, c) > sum(s, q)))
                q = c;
        }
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

double bird_blur(const struct bird *s) { return s->obj >= 0 ? s->pool[s->obj].blur : 0; }

int bird_in_sight(const struct bird *s) { return s->obj >= 0 && !out_of_sight(s, s->pool + s->obj, COVERED_MS); }

int bird_proven(const struct bird *s) { return s->obj >= 0 && proven(s->pool + s->obj); }

int bird_stays(const struct bird *s)
{
    const struct bird_thing *o;

    if (!bird_proven(s))
        return 0;
    o = s->pool + s->obj;
    return bird_in_sight(s) && o->rate >= SURELY && bird_in_area(s, o->b) && (s->area != BIRD_3D || has(o->b, s->point, .2));
}

/* ---- the start ---- */

static void anew(struct bird *s, int area, int every)
{
    clear(s, __builtin_offsetof(struct bird, keep));
    s->area = area;
    s->every = every;
    s->obj = -1;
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
    for (int i = 0; i < 4; i++)
        s->examiner_says[i] = net->examiner_says[i] / 100.0;
}
