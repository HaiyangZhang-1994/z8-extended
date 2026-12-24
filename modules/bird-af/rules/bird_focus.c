/* SPDX-License-Identifier: GPL-3.0-only */
/* The distance of the bird from the phase cells, and its way over time.  One cell scatters by 0.1 mm in daylight and 0.4 mm in the dark, a sharp picture needs 0.075 mm: no cell decides alone. */
#include "bird_inside.h"

enum { CELL_W = 256, CELL_H = 288, LEFT = (8256 - CELLS_X * CELL_W) / 2, ABOVE = (5504 - CELLS_Y * CELL_H) / 2 };          /* px of the sensor */

struct layer { double in, out, d; };
#define SHARE(age) ((age) ? (age) > 1 ? OLD * OLD : OLD : 1)          /* what a picture counts against those after it */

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

/* Cell i of a map against the box b, px of the sensor; 0: it says nothing. */
static int weigh_cell(const struct bird_map *m, struct bird_box b, int i, struct bird_cell *c)
{
    struct bird_point p = corner(i), a = mid(b);
    double w = (b.x1 - b.x0) / 2 * SHRINK, h = (b.y1 - b.y0) / 2 * SHRINK, t;

    if (m->rank[i] > 2 || !usable(m->d[i]) || !touch(p.y, CELL_H, b.y0 - RING * CELL_H, b.y1 + RING * CELL_H) || !touch(p.x, CELL_W, b.x0 - RING * CELL_W, b.x1 + RING * CELL_W))
        return 0;
    t = RANK[m->rank[i]];
    c->d = m->d[i] / 256.;
    c->in = part(p.y, CELL_H, a.y - h, a.y + h) * part(p.x, CELL_W, a.x - w, a.x + w) * t;
    c->out = touch(p.y, CELL_H, b.y0, b.y1) && touch(p.x, CELL_W, b.x0, b.x1) ? 0 : t;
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

/* The scatter of one cell: from the same cells in the picture before, for the first picture from neighbours, whose lower quarter holds pairs on one surface. */
static void scatter(struct bird_focus *f, const struct bird_map *now, const struct bird_map *before)
{
    struct bird_cell *v = f->cell;
    double x = 0, m;
    int n = 0;

    for (int i = 0; i < CELLS && before; i++)
        if (now->rank[i] < 2 && usable(now->d[i]) && before->rank[i] < 2 && usable(before->d[i]))
            v[n++].d = (now->d[i] - before->d[i]) / 256.;
    if (n >= 8) {
        m = at_share(v, n, .5);
        for (int i = 0; i < n; i++)
            v[i].d = mag(v[i].d - m);
        x = at_share(v, n, .5) * 1.4826;
    } else if (!f->known) {
        n = 0;
        for (int i = CELLS_X; i < CELLS; i++)
            if (now->rank[i] < 2 && usable(now->d[i]) && now->rank[i - CELLS_X] < 2 && usable(now->d[i - CELLS_X]))
                v[n++].d = mag((now->d[i] - now->d[i - CELLS_X]) / 256.);
        if (n >= 8)
            x = at_share(v, n, .25) / .3186;
    }
    if (n < 8)
        return;
    f->noise += max2(NOISE_PACE, 1.0 / (f->known + 1)) * (clip(x / 1.4142135623730951, NOISE_LEAST, NOISE_MOST) - f->noise);
    f->known = imin(f->known + 1, 1000);
}

/* Sorts n cells by distance; their weights become sums over all cells before each of them, and one more holds the whole. */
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

/* The distance of the bird: cells of one distance are a layer; one that is frequent on the box and rare around it is the bird.  0: there is none. */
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
            if (!(c[i + 1].in - c[i].in > .15 * OLD * OLD))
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

static double near(double d, double wide) { return ex(-.5 * min2(d / wide * (d / wide), 50)); }

/* The mean of the bird's cells in the last pictures, by the share with which each belongs to its layer, near the part that decides. */
static double refine(struct bird_focus *f, struct bird_box aim, double best)
{
    const double n = f->noise * 1.25, reach = REACH * clip(f->noise / REACH_NOISE, 1, REACH_MOST), w = reach * max2(aim.x1 - aim.x0, CELL_W), h = reach * max2(aim.y1 - aim.y0, CELL_H);
    struct bird_cell *on = f->cell, x;
    double now = best;
    int k = 0;

    for (int age = 0; age < f->maps; age++) {
        const struct bird_map *m = f->map + (f->k - 1 - age + POOLED) % POOLED;

        for (int i = 0; i < CELLS; i++) {
            const double u = (corner(i).x + CELL_W / 2 - mid(aim).x) / w, v = (corner(i).y + CELL_H / 2 - mid(aim).y) / h;

            if (weigh_cell(m, m->b, i, &x) && x.in > 0)
                on[k++] = (struct bird_cell){ x.d + m->move, SHARE(age) * x.in * x.in * ex(-.5 * (u * u + v * v)), 0 };          /* a cell that lies half in the box counts a quarter */
        }
    }
    for (int turn = 0; turn < 3; turn++) {
        double mean = 0, total = 0;

        for (int i = 0; i < k; i++) {
            const double t = on[i].in * near(on[i].d - now, n);

            total += t;
            mean += t * on[i].d;
        }
        if (total < 1e-3)
            return best;
        now = mean / total;
    }
    return now;
}

/* The distance of the bird in its box `b`, where `aim` is the part that decides; v is that of the camera, for the first reading.  BIRD_INVALID: none, the focus goes on as before. */
int bird_read(struct bird_focus *f, int of, const struct bird_box *b, const struct bird_box *aim, const int *d, const unsigned char *rank, int v)
{
    struct bird_map *now = f->map + f->k++ % POOLED;
    const double move = of == f->of ? f->way : 0;
    double best;
    int n = 0;

    for (int i = 0; i < CELLS; i++) {
        now->d[i] = d[i];
        now->rank[i] = rank[i];
    }
    now->b = on_sensor(*b);
    now->move = 0;
    scatter(f, now, f->k > 1 ? f->map + (f->k + POOLED - 2) % POOLED : 0);
    f->maps = of == f->of ? imin(f->maps + 1, POOLED) : 1;
    f->of = of;
    f->way = 0;
    f->spread = max2(SPREAD * f->noise, SPREAD_LEAST);
    /* the cells of the last pictures count together, those of the older ones moved along with the bird; sums over them by distance */
    for (int age = 0; age < f->maps; age++) {
        struct bird_map *m = f->map + (f->k - 1 - age + POOLED) % POOLED;
        const double share = SHARE(age);

        if (age)
            m->move += move;
        for (int i = 0; i < CELLS; i++)
            if (weigh_cell(m, m->b, i, f->cell + n)) {
                f->cell[n].d += m->move;
                f->cell[n].in *= share;
                f->cell[n++].out *= share;
            }
    }
    pool(f->cell, n);
    if (!layer_of_bird(f, n, max2(TOL, NARROW * f->noise), &best))
        return f->started ? BIRD_INVALID : v;
    return (int)(refine(f, on_sensor(*aim), best) * 256);
}

/* ---- over time ---- */

void bird_follow_start(struct bird_focus *f) { f->started = f->doubts = 0; f->way = 0; }

static void begin(struct bird_focus *f, double d, double noise)
{
    f->x = d;
    f->v = f->xv = 0;
    f->xx = noise * noise;
    f->vv = FAST * FAST;
    f->started = 1;
    f->doubts = 0;
    f->off = 0;
}

/*
 * How the photographer wants the bird followed.  wait: ms that something
 * nearer or farther has to last before it counts, once the bird is known;
 * 0: it is not yet.  back: something nearer has taken the lens, and the way
 * back to the bird is open.  steady: it flies steadily.
 */
void bird_follow_as(struct bird_focus *f, int wait, int back, int steady)
{
    f->wait = wait;
    f->back = back;
    f->swing = steady ? STEADY : SWING;
}

/* A reading far from the forecast is another layer.  It counts once it has lasted; before the bird is known sooner towards the camera than away from it: what lies behind a bird shows through whenever the box slips.  Beyond `most` it does not count, but may last.  1: it counts. */
static int jumped(struct bird_focus *f, double ms, double d, double noise, double most)
{
    if (f->doubts && mag(d - f->other) <= max2(AGREE, 3 * noise)) {
        f->other += (d - f->other) / imin(++f->doubts, 4);
        f->against = 0;
    } else if (!f->doubts || ++f->against > 1) {          /* one stray reading does not end it */
        f->other = d;
        f->since = ms;
        f->doubts = 1;
        f->against = 0;
    }
    return f->doubts > 2 && f->other <= most && ms - f->since >= (f->back && f->other > f->x ? SOON : f->wait ? f->wait : f->other < f->x ? SOON : LATE);
}

/* Place and speed of the bird.  sent: where the last order leads the lens by now; most: the farthest place that the bird can have reached; both um x 256.  out: place for the lens, its speed per ms, both um x 256. */
void bird_follow(struct bird_focus *f, double ms, double sent, int dist, double most, double *out)
{
    const double noise = f->spread, n = noise * noise, h = max2((ms - f->t) / 1000, 0), a = f->swing * f->swing, d = dist / 256., beyond = most / 256 + max2(AGREE, 3 * noise);
    const int ok = dist != BIRD_INVALID;
    double gate;

    f->t = ms;
    out[0] = ok ? dist : sent;
    out[1] = 0;
    if (ok)
        f->read = ms;
    if (!f->started) {
        if (ok)
            begin(f, d, noise);
        return;
    }
    f->x += h * f->v;
    f->xx += 2 * h * f->xv + h * h * f->vv + h * h * h / 3 * a;
    f->xv += h * f->vv + h * h / 2 * a;
    f->vv += h * a;
    gate = GATE * root(f->xx + n);
    if (!f->doubts)
        f->gate = gate;          /* it grows with every reading that does not count, and would let the other layer in before its time */
    if (ok && d <= beyond && mag(d - f->x) <= max2(f->wait ? TIGHT * min2(f->gate, gate) : gate, GATE_LEAST)) {
        const double e = d - f->x, s = f->xx + n, x = f->xx / s, v = f->xv / s;

        f->x += x * e;
        f->v += v * e;
        f->vv -= v * f->xv;
        f->xv -= v * f->xx;
        f->xx -= x * f->xx;
        f->doubts = 0;
        f->off += OFF_PACE * (e - f->off);
    } else if (ok && jumped(f, ms, d, noise, beyond))
        begin(f, f->other, noise);
    else
        f->v *= BRAKE;          /* nothing to go by */
    f->way += h * f->v;
    out[0] = sent;
    if (mag(f->x - sent / 256) > DEADBAND || mag(f->v) * .05 > DEADBAND) {
        out[0] = f->x * 256;
        out[1] = f->v * 256 / 1000;
    }
}

int bird_agrees(const struct bird_focus *f, double ms) { return f->started && !f->doubts && ms - f->read <= AGREES_MS && mag(f->off) <= AGREES; }

int bird_in_focus(const struct bird_focus *f, double ms, double way, int was)
{
    if (!f->started)
        return 0;
    if (!f->doubts && ms - f->read <= AGREES_MS && mag(way) <= FOCUSED && mag(f->off) <= FOCUSED)
        return 1;
    return was && f->doubts < 3 && ms - f->read <= FOCUSED_MS && mag(way) <= FOCUSED_MOST && mag(f->off) <= 2 * FOCUSED;
}

void bird_focus_start(struct bird_focus *f)
{
    clear(f, sizeof *f);
    f->noise = f->spread = NOISE_FIRST;
    f->swing = SWING;
}
