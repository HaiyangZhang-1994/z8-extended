/* SPDX-License-Identifier: GPL-3.0-only */
/* Where the frame stands, there the lens focuses: the distance of the bird at the middle of the part that the frame shows, from the phase cells, and its way over time.  One cell scatters by 0.07 mm in daylight and 0.4 mm in the dark, a sharp picture at f/5.6 needs 0.075 mm: no cell decides alone. */
#include "bird_inside.h"

enum { CELL_W = 256, CELL_H = 288, LEFT = (8256 - CELLS_X * CELL_W) / 2, ABOVE = (5504 - CELLS_Y * CELL_H) / 2 };          /* px of the sensor */
#define WIDE (CELL_W * PX)                /* um */
#define HIGH (CELL_H * PX)

struct layer { double in, out, d; };
#define SHARE(age) ((age) ? (age) > 1 ? OLD * OLD : OLD : 1)          /* what a picture counts against those after it */
enum { OTHER, OPEN, SEEN, BIRD_CELL };          /* what a cell belongs to */

/* The map of the last picture, or of an older one. */
static struct bird_map *past(struct bird_focus *f, int age) { return f->map + (f->k - 1 - age + POOLED) % POOLED; }

static double nine(double v) { return (double)(long)(v * 1e9 + .5) / 1e9; }
static int usable(int d) { return d < 1 << 30 && d > -(1 << 30); }

static struct bird_box on_sensor(struct bird_box b) { return (struct bird_box){ b.x0 * 8256, b.y0 * 5504, b.x1 * 8256, b.y1 * 5504 }; }

/* The part of a cell, or of what is smaller, that lies between two borders. */
static double part(double a, double n, double low, double high)
{
    return max2(min2(a + n, high) - max2(a, low), 0) / min2(n, max2(high - low, 1));
}

static int touch(double a, double n, double low, double high) { return min2(a + n, high) > max2(a, low); }

static struct bird_point corner(int i) { return (struct bird_point){ LEFT + CELL_W * (i % CELLS_X), ABOVE + CELL_H * (i / CELLS_X) }; }

/* The share of a cell that lies in the box b, of which `of` counts. */
static double share_of(struct bird_point p, struct bird_box b, double of)
{
    const struct bird_point a = mid(b);
    const double w = (b.x1 - b.x0) / 2 * of, h = (b.y1 - b.y0) / 2 * of;

    return part(p.y, CELL_H, a.y - h, a.y + h) * part(p.x, CELL_W, a.x - w, a.x + w);
}

/* Cell i touches the box, or lies within so many cells of it. */
static int touches(int i, struct bird_box b, double ring)
{
    const struct bird_point p = corner(i);

    return touch(p.y, CELL_H, b.y0 - ring * CELL_H, b.y1 + ring * CELL_H) && touch(p.x, CELL_W, b.x0 - ring * CELL_W, b.x1 + ring * CELL_W);
}

/* Whether cell i says anything: its rank is 0 or 1, as the stock firmware wants it.  All of them count alike.  The scatter is measured on them together, and to weigh the better ones more would gain a twentieth. */
static int has_read(const struct bird_map *m, int i) { return m->rank[i] < 2 && usable(m->d[i]); }
/* It does, and lies on the bird or beside it. */
static int counts(const struct bird_map *m, int i) { return has_read(m, i) && touches(i, m->b, RING); }

/*
 * The share of cell i that lies on the bird.  What lies on the part that decides
 * does, also at the edge of its box, as far as the head there fills a cell: one
 * that holds a small head and the sky beside it reads the sky.
 */
static double covered(const struct bird_map *m, int i)
{
    const double head = 2 * ROUND * max2(m->b.x1 - m->b.x0, m->b.y1 - m->b.y0), w = max2(m->aim.x1 - m->aim.x0, head) / CELL_W, h = max2(m->aim.y1 - m->aim.y0, head) / CELL_H;

    return max2(share_of(corner(i), m->b, SHRINK), min2(w, 1) * min2(h, 1) * share_of(corner(i), m->aim, 1));
}

/* Cell i of a map against the bird; 0: it says nothing. */
static int weigh_cell(const struct bird_map *m, int i, struct bird_cell *c)
{
    if (!counts(m, i))
        return 0;
    c->d = m->d[i] / 256.;
    c->in = covered(m, i);
    c->out = touches(i, m->b, 0) ? 0 : 1;
    return c->in > 0 || c->out > 0;
}

static void sort(struct bird_cell *c, int n)
{
    for (int gap = 701; gap; gap = gap > 1 ? imax(gap * 4 / 9, 1) : 0)
        for (int i = gap; i < n; i++) {
            struct bird_cell x = c[i];
            int j = i;

            for (; j >= gap && c[j - gap].d > x.d; j -= gap)
                c[j] = c[j - gap];
            c[j] = x;
        }
}

/* The distance at a share of the cells, which are sorted by it. */
static double at_share(struct bird_cell *c, int n, double share)
{
    int k;
    double t = between(share, n, &k);

    sort(c, n);
    return mix(c[k].d, c[imin(k + 1, n - 1)].d, t);
}

/*
 * The scatter of one cell of the bird, from the same cells in the picture
 * before: those of its box, and where these are few those beside it as well.
 * The rest of the picture says nothing about it: what is out of focus, or runs
 * past behind a bird that is followed, scatters twice as much.  What all of them
 * have in common is the way of the bird, and takes one pair to know.  Every
 * other one counts the same, whichever picture it is from: a large bird tells its
 * scatter at once, one that has two or three cells in the sky after some
 * pictures.  Without a picture before there is a guess, from cells one above the
 * other: the lower quarter of those pairs lies on one surface.
 */
static void scatter(struct bird_focus *f, const struct bird_map *before)
{
    const struct bird_map *now = f->last, *with = before ? before : now;
    const int up = before ? 0 : CELLS_X;
    struct bird_cell *v = f->cell;
    double m;
    int n = 0;

    for (int ring = 0; ring < 2 && n < 8; ring++) {
        n = 0;
        for (int i = up; i < CELLS; i++)
            if (has_read(now, i) && has_read(with, i - up) && touches(i, now->b, ring * RING) && touches(i - up, now->b, ring * RING))
                v[n++].d = (now->d[i] - with->d[i - up]) / 256.;
    }
    if (n < (before ? 2 : 8))
        return;
    m = before ? at_share(v, n, .5) : 0;
    for (int i = 0; i < n; i++)
        v[i].d = mag(v[i].d - m);
    if (!before) {
        f->noise = clip(at_share(v, n, .25) / .3186 / 1.4142135623730951, NOISE_LEAST, NOISE_MOST);
        return;
    }
    m = at_share(v, n, .5) * 1.4826 / 1.4142135623730951 * n / (n - .8);          /* the median of so few lies too near to their own middle */
    f->known = imin(f->known + n - 1, NOISE_PAIRS);
    f->noise += min2((n - 1.) / f->known, 1) * (clip(m, NOISE_LEAST, NOISE_MOST) - f->noise);
}

/* Running sums over the cells by distance: what lies before a cell. */
static void pool(struct bird_cell *c, int n)
{
    double in = 0, out = 0;

    sort(c, n);
    for (int i = 0; i <= n; i++) {
        struct bird_cell x = c[i];

        c[i].in = in;
        c[i].out = out;
        in += x.in;
        out += x.out;
    }
}

/* About where the bird is: cells of one distance are a layer; one that is frequent on the box and rare around it is the bird.  It tells the bird from twigs and background, and does not say where to focus.  0: there is none. */
static int layer_of_bird(struct bird_focus *f, int n, double tol, double *best)
{
    const struct bird_cell *c = f->cell;
    double chosen[LAYERS], top = 0, all = c[n].in, around = c[n].out;
    struct layer x;
    int k = 0, found = 0;

    if (!(all > 0))
        return 0;
    for (; k < LAYERS; k++) {          /* the largest first, each further than `tol` from those before it */
        struct layer l = { -1, 0, 0 };
        double way = 0;          /* weight times distance from a to b */

        for (int i = 0, a = 0, b = 0; i < n; i++) {
            int free = 1;

            for (; c[i].d - c[a].d > tol; a++)
                way -= (c[a + 1].in - c[a].in) * c[a].d;
            for (; b < n && c[b].d - c[i].d <= tol; b++)
                way += (c[b + 1].in - c[b].in) * c[b].d;
            if (!(c[i + 1].in - c[i].in > .15 * OLD * OLD))          /* it hardly touches the bird */
                continue;
            x = (struct layer){ nine(c[b].in - c[a].in), nine(c[b].out - c[a].out), way / (c[b].in - c[a].in) };
            for (int j = 0; j < k; j++)
                free &= mag(x.d - chosen[j]) > tol;
            if (free && (x.in > l.in || (x.in == l.in && (x.out > l.out || (x.out == l.out && x.d > l.d)))))
                l = x;
        }
        if (l.in < 0)
            break;
        chosen[k] = l.d;
        if (l.in >= GROUP_LEAST && l.in / all >= GROUP_SHARE) {
            double s = l.in / all, v = s * ln((s + SOFT) / ((around > 0 ? l.out / around : 0) + SOFT));

            if (!found || v > top) {
                found = 1;
                top = v;
                *best = l.d;
            }
        }
    }
    return found;
}

/*
 * The square of what a bird can go back beside a place, um of focus; r: the
 * square of the distance from there on the sensor.  Two things bound it.
 * At the magnification m, what lies z behind the eye comes into focus m * m * z
 * behind it, and what lies z beside it lies m * z beside it in the picture: a
 * slope of 45 degrees goes back by m um for each um across, which is `steep`.
 * And a ball looks as round in the focus as in the hand, however large it is in
 * the picture: r / (2 * radius), or `bow` * r for the head, and nothing on a
 * bird is rounder.
 */
static double bent(const struct bird_focus *f, double r) { return min2(f->bow * f->bow * r * r, f->steep * f->steep * r); }

/* `steep` and `bow`, from the magnification that the lens gives and from the bird, where there is one: it is not shorter than the shortest. */
static void leans(struct bird_focus *f)
{
    f->steep = max2(f->size > 0 ? min2(f->large, f->size / SHORTEST) : f->large, 1e-6);
    f->bow = f->steep / (2 * ROUND * max2(f->size, 1));
}

/* What a bird does at so many um/s, seen in the focus. */
static double seen_at(const struct bird_focus *f, double speed) { return speed * f->steep * f->steep; }

/* How far the middle of cell i lies from a place on the sensor, um; returns the square. */
static double aside(int i, struct bird_point from, double *u, double *v)
{
    *u = (corner(i).x + CELL_W / 2 - from.x) * PX;
    *v = (corner(i).y + CELL_H / 2 - from.y) * PX;
    return *u * *u + *v * *v;
}

/* What hangs together with cell `start` among the cells of the mark `from`: it goes from cell to cell without a leap.  They get the mark `to` and stand in f->line; gives how many. */
static int spread_from(struct bird_focus *f, int start, int from, int to)
{
    const struct bird_cell *c = f->cell;
    int n = 0;

    f->piece[start] = (unsigned char)to;
    f->line[n++] = (short)start;
    for (int k = 0; k < n; k++)
        for (int j = 0; j < 9; j++) {
            const int i = f->line[k], right = j % 3 - 1, down = j / 3 - 1, x = i % CELLS_X + right, y = i / CELLS_X + down, o = y * CELLS_X + x;

            if (x < 0 || x >= CELLS_X || y < 0 || y >= CELLS_Y || f->piece[o] != from)
                continue;
            if (mag(c[i].d - c[o].d) > KEEP * f->noise * root(1 / c[i].in + 1 / c[o].in) + root(bent(f, right * right * WIDE * WIDE + down * down * HIGH * HIGH)))
                continue;
            f->piece[o] = (unsigned char)to;
            f->line[n++] = (short)o;
        }
    return n;
}

/*
 * Which cells are the bird where the frame stands, by the mean of its last
 * pictures as far as they say the same.  None is farther off the layer of the
 * bird than a neck reaches; the others fall into pieces that hang together.  The
 * one with most of that layer is the body.  Another one is the head, or what a
 * twig leaves of it, when it ends with the box: what goes on beyond it at the
 * same distance is a twig or the ground.  Smaller than half a head and nearer
 * than the body it is a leaf.  Of the two the one nearer to the place counts, for
 * the other lies elsewhere in depth.  Gives its number of cells, 0 when no piece
 * is the bird.
 */
static int pieces(struct bird_focus *f, double about, double wide)
{
    const struct bird_point to = mid(f->last->aim);
    struct bird_cell *c = f->cell;
    const double deep = f->steep * f->size, ball = ROUND * f->size, head = 1.57 * ball * ball / (WIDE * HIGH), same = KEEP * KEEP * f->noise * f->noise;
    double body = 1e30, part = 1e30, u, v;
    int most = 0, start = -1, of_part = -1;

    for (int i = 0; i < CELLS; i++) {
        c[i] = (struct bird_cell){ 0, 0, 0 };          /* distance, weight, and how much of that lies outside the box, by more than its own error */
        for (int age = 0; age < f->maps; age++) {
            const struct bird_map *m = past(f, age);

            if (counts(m, i)) {
                const double t = SHARE(age), e = m->d[i] / 256. + m->move - c[i].d;

                if (c[i].in > 0 && e * e > 2 * same)
                    continue;
                c[i].in += t;
                c[i].d += t / c[i].in * e;
                c[i].out += touches(i, m->b, .5) ? 0 : t;
            }
        }
        u = c[i].d - about;
        v = root(same / max2(c[i].in, 1e-9));
        f->piece[i] = u >= -NECK_NEAR * deep - v && u <= NECK_FAR * deep + v && c[i].in > 0 ? OPEN : OTHER;
    }
    for (int i = 0; i < CELLS; i++) {
        double next = 1e30, beyond = 0, w = 0, e;
        int n, in = 0, layer = 0, first = i;

        if (f->piece[i] != OPEN)
            continue;
        n = spread_from(f, i, OPEN, SEEN);
        for (int k = 0; k < n; k++) {
            const int o = f->line[k];
            const double r = aside(o, to, &u, &v);

            if (c[o].out >= c[o].in) {
                beyond += c[o].in * c[o].d;
                w += c[o].in;
                continue;
            }
            in++;
            layer += mag(c[o].d - about) <= wide;
            if (r < next && covered(f->last, o) > 0) {
                next = r;
                first = o;
            }
        }
        e = w > 0 ? beyond / w - c[first].d : 1e30;          /* from its part at the place to that beyond the box */
        if (layer > most) {
            most = layer;
            body = next;
            start = i;
        }
        if (next < part && (in >= head || c[first].d >= about - wide) && e * e > same * (1 / c[first].in + 1 / max2(w, 1e-9))) {
            part = next;
            of_part = i;
        }
    }
    if (part < body)
        start = of_part;
    return start < 0 ? 0 : spread_from(f, start, SEEN, BIRD_CELL);
}

/*
 * The distance of the bird at the middle of the part in the frame.  Beside that
 * place the bird leans one way and goes back on all sides, so a mean of the
 * cells there lies behind it.  How it runs is one thing with three numbers, the
 * lean to the right, the lean down and the bow, and holds for longer than a
 * picture: it is learned over SHAPE ms, beginning with what any bird can have.
 * What this picture alone says is how far away that surface is.  A cell counts
 * by its scatter and by how far the bird can be off such a surface there, which
 * is the same in all its cells and in each of those pictures: in good light the
 * cells on the head decide, in the dark many.
 * Gives the square of its scatter, 0: no cell reads the bird; f->blind is the
 * square of what is not known of the shape, which no further reading takes away.
 */
static double surface(struct bird_focus *f, int cells, double *at)
{
    const struct bird_point to = mid(f->last->aim);
    const double ball = ROUND * f->size * (f->by == BIRD_BODY ? 3 : 1), bow = f->steep / (2 * ball);          /* the head or the body, um, and how round it is */
    const double lean = 4 / (f->steep * f->steep), first[3] = { lean, lean, 1 / (ROUNDER * bow * ROUNDER * bow) };          /* 1 / square of how far each number is off the first guess: a lean is 45 degrees at most, whichever way, all as likely: half of that in each direction */
    const double share = clip(f->apart, 8, SHAPE) / SHAPE;          /* of the time from which the shape is learned; the camera reads every 8 ms at most */
    double sum[4] = { 0 }, all = 0, err = 0, open = 0, a[3][5];

    for (int i = 0; i < CELLS; i++) {
        const struct bird_map *m = f->last;
        const double on = f->piece[i] == BIRD_CELL ? covered(m, i) : 0;
        double x[4], r, near, e, n, t;

        if (!(on > 0))
            continue;
        for (int age = 1; age < f->maps && !counts(m, i); age++)          /* its newest distance: a cell of a piece has one */
            m = past(f, age);
        r = root(aside(i, to, x, x + 1) + (WIDE * WIDE + HIGH * HIGH) / 12);          /* in the mean, for a cell reads its whole area */
        near = min2(ball / r, 1);          /* lean and bow end with the head ... */
        x[0] *= near;
        x[1] *= near;
        x[2] = min2(r, ball) * min2(r, ball);
        x[3] = m->d[i] / 256. + m->move - bow * x[2];
        e = f->steep / 2 * max2(r - ball, 0);          /* ... and what lies beyond can lean another way from there on */
        n = f->noise / on;
        t = 1 / (n * n + cells * e * e / share);          /* that errs the same way in every cell and reading */
        all += t;
        err += t * t * n * n;
        open += t * e;
        for (int j = 0; j < 4; j++) {
            sum[j] += t * x[j];
            for (int k = 0; k < 3; k++)
                f->shape[k][j] += t * x[k] * x[j];
        }
    }
    if (!(all > 0))
        return 0;
    for (int k = 0; k < 3; k++) {
        for (int j = 0; j < 4; j++)
            a[k][j] = f->shape[k][j] -= sum[k] * sum[j] / all;
        a[k][k] += first[k];
        a[k][4] = sum[k] / all;
    }
    for (int k = 0; k < 3; k++)
        for (int j = 0; j < 3; j++)
            for (int l = 4; j != k && l >= k; l--)
                a[j][l] -= a[j][k] / a[k][k] * a[k][l];
    *at = sum[3] / all;
    f->blind = open * open / (all * all);          /* the rest of the bird is one thing: it is off as a whole */
    for (int k = 0; k < 3; k++) {
        *at -= a[k][3] / a[k][k] * sum[k] / all;
        f->blind += a[k][4] / a[k][k] * sum[k] / all;
        for (int j = 0; j < 4; j++)
            f->shape[k][j] *= 1 - share;
    }
    return err / (all * all);
}

/* The distance of the bird in its box `b` at the middle of `aim`, the part `by` of it that the frame shows; v is that of the camera, for the first reading.  BIRD_INVALID: none, the focus goes on as before. */
int bird_read(struct bird_focus *f, double ms, int of, int by, const struct bird_box *b, const struct bird_box *aim, const int *d, const unsigned char *rank, int v)
{
    struct bird_map *now = f->last = f->map + f->k++ % POOLED;
    const struct bird_point was = mid(f->aim), is = mid(*aim);
    const double way = hyp((was.x - is.x) * 8256, (was.y - is.y) * 5504) * PX;          /* from the part before to this one */
    double about, wide, at, err;
    int n = 0;

    f->apart = ms - f->seen;
    f->seen = ms;
    for (int i = 0; i < CELLS; i++) {
        now->d[i] = d[i];
        now->rank[i] = rank[i];
    }
    now->b = on_sensor(*b);
    now->aim = on_sensor(*aim);
    now->move = 0;
    f->aim = *aim;
    f->size = max2(now->b.x1 - now->b.x0, now->b.y1 - now->b.y0) * PX;
    leans(f);
    scatter(f, f->k > 1 ? past(f, 1) : 0);
    f->maps = of == f->of ? imin(f->maps + 1, POOLED) : 1;
    if (of != f->of || by != f->by) {          /* another part: how it runs there is not known yet, and it can be nearer or farther than the one before by what a bird goes back on the way there */
        clear(f->shape, sizeof f->shape);
        f->is.xx += of == f->of ? bent(f, way * way) : 0;
    }
    f->of = of;
    f->by = by;
    /* the cells of the last pictures count together, those of the older ones moved along with the bird; sums over them by distance */
    for (int age = 0; age < f->maps; age++) {
        struct bird_map *m = past(f, age);

        m->move += age && f->started ? f->apart / 1000 * f->is.v : 0;
        for (int i = 0; i < CELLS; i++)
            if (weigh_cell(m, i, f->cell + n)) {
                f->cell[n].d += m->move;
                f->cell[n].in *= SHARE(age);
                f->cell[n++].out *= SHARE(age);
            }
    }
    f->spread = root(f->noise * f->noise + TREMOR * TREMOR);
    pool(f->cell, n);
    wide = max2(NARROW * f->noise, root(bent(f, HIGH * HIGH)));          /* what a bird goes back from one cell to the next is still one layer */
    if (!layer_of_bird(f, n, wide, &about))
        return f->started ? BIRD_INVALID : v;
    err = surface(f, pieces(f, about, wide), &at);
    if (!(err > 0))
        return f->started ? BIRD_INVALID : v;
    f->spread = root(err + TREMOR * TREMOR);
    return (int)(at * 256);
}

/* ---- over time ---- */

void bird_follow_start(struct bird_focus *f) { f->started = f->doubts = f->side = 0; }

/* What is read at d for the first time, and may fly already; n: the square of the scatter there. */
static struct bird_way way_from(const struct bird_focus *f, double d, double n)
{
    const double fast = seen_at(f, FLIGHT);

    return (struct bird_way){ d, 0, n, 0, fast * fast };
}

/* It goes on for h seconds; its speed changes by `swing` within one. */
static void goes(struct bird_way *w, double h, double swing)
{
    const double a = swing * swing;

    w->x += h * w->v;
    w->xx += 2 * h * w->xv + h * h * w->vv + h * h * h / 3 * a;
    w->xv += h * w->vv + h * h / 2 * a;
    w->vv += h * a;
}

/* The reading d is of it. */
static void reads(struct bird_way *w, double d, double n)
{
    const double e = d - w->x, s = w->xx + n, x = w->xx / s, v = w->xv / s;

    w->x += x * e;
    w->v += v * e;
    w->vv -= v * w->xv;
    w->xv -= v * w->xx;
    w->xx -= x * w->xx;
}

/*
 * How the photographer wants the bird followed.  wait: ms that something
 * nearer or farther has to last before it counts, once the bird is known;
 * 0: it is not yet.  steady: it flies steadily.
 */
void bird_follow_as(struct bird_focus *f, int wait, int steady)
{
    f->wait = wait;
    f->swing = steady ? STEADY : SWING;
}

/* The mean of the last readings lies off the place by chance: one time in six by more than the root of this. */
static double chance(const struct bird_focus *f) { return 2 * OFF_PACE / (2 - OFF_PACE) * (f->is.xx + f->spread * f->spread); }

/* By how much more they lie off it the place is late: the square of that. */
static double late(const struct bird_focus *f) { return max2(f->off * f->off - chance(f), 0); }

/*
 * Whether the bird, expected at `from`, can be at x after h seconds without a
 * reading: off by no more than it is deep and three scatters, those of the
 * place, of how late that is and of the turn that the bird can have made in the
 * time.
 */
static int can_be(const struct bird_focus *f, double x, double from, double h)
{
    const double turn = seen_at(f, TURNS), gate = TIGHT * f->gate;

    return mag(x - from) <= f->steep * f->size + root(gate * gate + 9 * late(f) + 3 * h * h * h * turn * turn);
}

/*
 * Whether the bird is back at x after something else took the lens: it can have
 * gone there, and it is not on the side where that stands.
 */
static int returns(const struct bird_focus *f, double x, double ms)
{
    return can_be(f, x, f->from, (ms - f->left) / 1000) && f->side * (x - f->from) <= f->steep * f->size + TIGHT * f->gate;
}

/*
 * A reading far from the forecast is followed for itself, and takes the place of
 * the bird once it has lasted.  Soon, when it is the bird: it began where that
 * can have gone since its last reading or since something else took the lens, or
 * it comes nearer or goes away by itself, which nothing does that stands before
 * a bird or behind it.  What stands farther shows through whenever the box slips
 * and has to last longer; what stands nearer has come between, and waits as the
 * photographer wants it.  Beyond `most` nothing counts, but it may last.
 * 0: not yet; 1: it is the bird; -1: it is something else.
 */
static int jumped(struct bird_focus *f, double ms, double d, double n, double most)
{
    struct bird_way *o = &f->other;
    double wait;
    int bird;

    if (f->doubts && mag(d - o->x) <= GATE * root(o->xx + n)) {
        reads(o, d, n);
        f->doubts++;
        f->against = 0;
    } else if (!f->doubts || ++f->against > 1) {          /* one stray reading does not end it */
        *o = way_from(f, d, n);
        f->itself = can_be(f, d, f->is.x, (ms - f->met) / 1000) || (f->side && returns(f, d, ms));
        f->since = ms;
        f->doubts = 1;
        f->against = 0;
    }
    bird = f->itself || mag(o->v) > 3 * root(o->vv);
    wait = bird ? SOON : o->x > f->is.x ? LATE : f->wait ? f->wait : SOON;
    return f->doubts > 2 && o->x <= most && ms - f->since >= wait ? bird ? 1 : -1 : 0;
}

/* Place and speed of the bird.  sent: where the last order leads the lens by now; most: the farthest place that the bird can have reached; both um x 256.  out: place for the lens, its speed per ms, both um x 256. */
void bird_follow(struct bird_focus *f, double ms, double sent, int dist, double most, double *out)
{
    const double noise = f->spread, n = noise * noise, h = max2((ms - f->t) / 1000, 0), d = dist / 256., beyond = most / 256 + 3 * noise;
    double gate;
    int what;
    const int ok = dist != BIRD_INVALID;

    f->t = ms;
    out[0] = ok ? dist : sent;
    out[1] = 0;
    if (ok)
        f->read = ms;
    if (!f->started) {
        if (ok) {
            f->is = way_from(f, d, n);
            f->met = ms;
            f->started = 1;
            f->doubts = 0;
            f->off = 0;
            f->stir = f->swing;          /* nobody knows yet whether it moves */
        }
        return;
    }
    /* how much the bird moves the readings say: below chance it goes more steadily than thought, and the place can be known better; above it the bird has gone another way.  One that flies can stop or turn within a second, however steadily it went */
    f->stir = clip(f->stir * ex(2 * OFF_PACE * min2(f->off * f->off / chance(f) - 1, 10)), CALM, TURNS);
    goes(&f->is, h, max2(seen_at(f, f->stir), mag(f->is.v)));
    if (f->doubts)
        goes(&f->other, h, max2(seen_at(f, f->swing), mag(f->other.v)));
    gate = GATE * root(f->is.xx + n);
    if (!f->doubts)
        f->gate = gate;          /* it grows with every reading that does not count, and would let the other layer in before its time */
    if (ok && d <= beyond && mag(d - f->is.x) <= (f->wait ? TIGHT * min2(f->gate, gate) : gate)) {
        f->off += OFF_PACE * (d - f->is.x - f->off);
        reads(&f->is, d, n);
        f->doubts = 0;
        f->met = ms;
        if (returns(f, f->is.x, ms))
            f->side = 0;
    } else if (ok && (what = jumped(f, ms, d, n, beyond))) {
        if (!f->side && what < 0 && f->wait) {          /* a bird that is known */
            f->side = f->other.x < f->is.x ? -1 : 1;
            f->from = f->is.x;
            f->left = ms;
        } else if (returns(f, f->other.x, ms))
            f->side = 0;
        f->is = f->other;
        f->met = ms;
        f->doubts = 0;
        f->off = 0;
        f->stir = f->swing;
    } else
        f->is.v *= ex(-1000 * h / BRAKE);          /* nothing to go by */
    out[0] = sent;
    if (mag(f->is.x - sent / 256) > f->still || mag(f->is.v) * .05 > f->still) {          /* or gone before the next order can answer: a reading is 35 to 48 ms old when it comes */
        out[0] = f->is.x * 256;
        out[1] = f->is.v * 256 / 1000;
    }
}

/* What the lens says: the f-number, and with it what the photographer sees as sharp, um of focus both ways; and the magnification, or more. */
void bird_lens(struct bird_focus *f, double number, double large)
{
    f->sharp = SHARP * clip(number, 1, 64);
    f->still = DEADBAND * f->sharp;
    f->large = large;
    leans(f);
}

/*
 * The part in the frame is in focus: the lens is off it by less than a sharp
 * picture allows, nine times of ten.  What is not known about its place
 * counts against it once each: the scatter, which goes with every reading, the
 * shape, which does not, and by how much the readings show that the place is
 * late.  A lens that stands right there can be off to either side, as if it
 * stood .4 scatters away.  lens: where it is, um; was: the answer before, which
 * goes only when seven times of ten are not left, or with the third reading
 * elsewhere.
 */
int bird_in_focus(const struct bird_focus *f, double ms, double lens, int was)
{
    const double s = root(f->is.xx + f->blind + late(f));

    return f->started && !f->side && f->doubts < (was ? 3 : 1) && ms - f->read <= AGREES_MS && max2(mag(f->is.x - lens), .4 * s) + (was ? SURE_STAYS : SURE) * s <= f->sharp;
}

void bird_focus_start(struct bird_focus *f)
{
    clear(f, sizeof *f);
    f->noise = f->spread = NOISE_FIRST;
    f->known = NOISE_TRUST;
    bird_lens(f, 1, 1);
    f->swing = SWING;
}
