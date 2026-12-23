/* SPDX-License-Identifier: GPL-3.0-only */
/* The distance of the bird from the phase cells, and its way over time.  One cell scatters by 0.1 mm in daylight and 0.4 mm in the dark, a sharp picture needs 0.075 mm: no cell decides alone. */
#include "bird_inside.h"

enum { CELL_W = 256, CELL_H = 288, LEFT = (8256 - CELLS_X * CELL_W) / 2, ABOVE = (5504 - CELLS_Y * CELL_H) / 2 };          /* px of the sensor */

struct layer { double in, out, d; };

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
static int layer_of_bird(struct bird_focus *f, int n, double tol, double same, double *best)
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
            double s = l.in / all, v = s * ln((s + SOFT) / ((around > 0 ? l.out / around : 0) + SOFT)) + (f->has_last && mag(l.d - f->last) < same ? STAY : 0);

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

/* How much farther the bird reads at a place on it, in lengths from the part that decides. */
static double lean(const struct bird_focus *f, double u, double v) { return clip(f->tilt[0] * u + f->tilt[1] * v, -LEAN, LEAN); }

/* The mean of the bird's cells in this picture, by the share with which each belongs to it, near the part that decides.  How much farther the bird reads along its length is learnt on the way. */
static double refine(struct bird_focus *f, const struct bird_map *m, struct bird_box b, struct bird_box aim, double best)
{
    struct bird_cell *on = f->cell, *around = on + CELLS, x;          /* on: `d` without the lean, `out` the weight by its place */
    double n = f->noise * 1.25, reach = REACH * clip(f->noise / REACH_NOISE, 1, REACH_MOST), size = max2(max2(b.x1 - b.x0, b.y1 - b.y0), 1.0), old = best, now = best, ground = 0, total = 0, square = 0, most = 1e-6;
    double sum[4][4] = { { 0 } }, unit, a, c, e, det;          /* over the cells: weight, place along both sides, distance, each times each */
    int non = 0, naround = 0;

#define PLACE(i) (corner(i).x + CELL_W / 2 - mid(aim).x) / size, (corner(i).y + CELL_H / 2 - mid(aim).y) / size
    for (int i = 0; i < CELLS; i++) {
        double p[2] = { PLACE(i) }, u = p[0] * size / (reach * max2(aim.x1 - aim.x0, CELL_W)), v = p[1] * size / (reach * max2(aim.y1 - aim.y0, CELL_H));

        if (!weigh_cell(m, b, i, &x))
            continue;
        x.in *= x.in;          /* a cell that lies half in the box counts a quarter */
        if (x.in > 0)
            on[non++] = (struct bird_cell){ x.d - lean(f, p[0], p[1]), x.in, x.in * ex(-.5 * (u * u + v * v)) };
        else if (mag(x.d - best) > 2 * n)
            around[naround++] = x;
    }
    if (naround >= 3)
        ground = at_share(around, naround, .5);
    for (int turn = 0; turn < 3; turn++) {
        double mean = 0;

        old = now;
        total = square = 0;
        for (int i = 0; i < non; i++) {
            double k, q, t;

            if (mag(on[i].d - old) > 3 * n)
                continue;
            k = on[i].in * near(on[i].d - old, n);
            q = naround >= 3 ? near(on[i].d - ground, n) * max2(1 - on[i].in, .05) : 0;
            t = on[i].out * k / (k + q + .02);
            total += t;
            mean += t * on[i].d;
            square += t * t;
        }
        if (total < 1e-3) {
            f->spread = f->noise;
            return best;
        }
        now = mean / total;
    }
    f->spread = f->noise * root(square) / total;
    for (int i = 0; i < CELLS; i++) {
        double p[4] = { 1, PLACE(i) }, d, k;

        if (!weigh_cell(m, b, i, &x) || !(x.in > 0))
            continue;
        d = x.d - lean(f, p[1], p[2]);
        if (mag(d - now) > 3 * n)
            continue;
        k = x.in * x.in * near(d - old, n);
        most = max2(most, k);
        p[3] = x.d - now;
        for (int r = 0; r < 16; r++)
            sum[r / 4][r % 4] += k * p[r / 4] * p[r % 4];
    }
    for (int i = 0; i < 3; i++)
        f->slope[i] *= LEAN_KEEP;
    if (sum[0][0] > 0) {
        unit = 1 / (f->noise * f->noise * most);
#define SCATTER(r, c) (unit * (sum[r][c] - sum[0][r] * sum[0][c] / sum[0][0]))
        f->slope[0] += SCATTER(1, 1);
        f->slope[1] += SCATTER(1, 2);
        f->slope[2] += SCATTER(2, 2);
        f->turn[0] = f->turn[0] * LEAN_KEEP + SCATTER(1, 3);
        f->turn[1] = f->turn[1] * LEAN_KEEP + SCATTER(2, 3);
    }
    a = f->slope[0] + 1 / (LEAN * LEAN);
    c = f->slope[1];
    e = f->slope[2] + 1 / (LEAN * LEAN);
    det = a * e - c * c;
    f->tilt[0] = (e * f->turn[0] - c * f->turn[1]) / det;
    f->tilt[1] = (a * f->turn[1] - c * f->turn[0]) / det;
    return now;
}

/* The distance of the bird in its box `b`, where `aim` is the part that decides; v is that of the camera.  BIRD_INVALID: none, the focus goes on as before. */
int bird_read(struct bird_focus *f, int of, const struct bird_box *b, const struct bird_box *aim, const int *d, const unsigned char *rank, int v, int pred, int fresh, int sighted, int k)
{
    struct bird_map *now = f->map + f->k++ % POOLED;
    double move = of == f->of ? f->way : 0, tol, same, best;
    int n = 0;

    if (sighted & 2)
        f->seen = k - 1;
    for (int i = 0; i < CELLS; i++) {
        now->d[i] = d[i];
        now->rank[i] = rank[i];
    }
    now->b = on_sensor(*b);
    now->move = 0;
    scatter(f, now, f->k > 1 ? f->map + (f->k + POOLED - 2) % POOLED : 0);
    if (of != f->of) {
        f->of = of;
        f->has_last = f->maps = 0;
        f->slope[0] = f->slope[1] = f->slope[2] = f->turn[0] = f->turn[1] = f->tilt[0] = f->tilt[1] = 0;
    }
    f->last += move;
    f->way = 0;
    f->maps = imin(f->maps + 1, POOLED);
    f->spread = max2(1.7 * f->noise, 16);
    tol = max2(TOL, NARROW * f->noise);
    same = max2(SAME, ASUNDER * f->noise);
    /* the cells of the last pictures count together, those of the older ones moved along with the bird; sums over them by distance */
    for (int age = 0; age < f->maps; age++) {
        struct bird_map *m = f->map + (f->k - 1 - age + POOLED) % POOLED;
        double share = age ? age > 1 ? OLD * OLD : OLD : 1;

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
    if (!layer_of_bird(f, n, tol, same, &best))
        return fresh || (v != BIRD_INVALID && mag(v - pred) < 768 * f->noise) ? v : BIRD_INVALID;
    if (f->has_last && mag(best - f->last) > same) {
        if (sighted & 1)
            return BIRD_INVALID;          /* while no network sees the bird its box has no say over another layer */
        if (best > f->last) {          /* a farther layer counts once a network has seen the bird after it first showed: a box that the bird has just left reads the background */
            f->since = f->since ? f->since : k;
            if (f->seen < f->since)
                return BIRD_INVALID;
        }
    }
    f->last = best;
    f->has_last = 1;
    f->since = 0;
    best = refine(f, now, now->b, on_sensor(*aim), best);
    f->spread = max2(f->spread, 8);
    return (int)(best * 256);
}

/* ---- over time ---- */

void bird_follow_start(struct bird_focus *f) { f->started = f->doubts = 0; f->way = 0; }

static void begin(struct bird_focus *f, double d, double v, double noise)
{
    for (int i = 0; i < 2; i++) {
        struct bird_filter *q = f->filter + i;

        q->x = d;
        q->v = v;
        q->s = q->xv = q->vs = 0;
        q->xx = noise * noise + f->sway;
        q->ss = f->sway;
        q->xs = -f->sway;
        q->vv = i ? 1500. * 1500 : 300. * 300;
        q->w = .5;
    }
    f->started = 1;
    f->doubts = f->missed = 0;
}

/* All cells of a picture err together too, by the light, the motion within the exposure, the shutter.  How much is told by how far a reading lies off the line through the two before it. */
static void tremble(struct bird_focus *f, double ms, double d)
{
    double (*r)[2] = f->recent, a = ms - r[0][0], b = r[0][0] - r[1][0];

    if (f->readings == 2 && a > 0 && b > 0 && a < TREMOR_MS && b < TREMOR_MS) {
        double q = a / b, e = d - r[0][1] - q * (r[0][1] - r[1][1]);

        e = min2(e * e / (1 + (1 + q) * (1 + q) + q * q), 9 * f->tremor);          /* a jump to another layer is none of it */
        f->tremor = clip(f->tremor + TREMOR_PACE * (e - f->tremor), 4, TREMOR_MOST * TREMOR_MOST);
    }
    f->readings = imin(f->readings + 1, 2);
    r[1][0] = r[0][0];
    r[1][1] = r[0][1];
    r[0][0] = ms;
    r[0][1] = d;
}

/* A part of that lasts for a tenth of a second and longer: the cells read another place of the bird, the light flickers.  It looks like a bird that moves, but comes back.  How much there is, is told by three readings 0.1 s apart. */
static void sway(struct bird_focus *f, double ms, double d)
{
    double (*r)[2] = f->past, a, b, q, e;

    if (f->pasts && ms - r[0][0] < SWAY_MS / 3 - 4)
        return;
    f->pasts = f->pasts && ms - r[0][0] > SWAY_MS ? 1 : imin(f->pasts + 1, SWAYS);
    for (int i = SWAYS - 1; i > 0; i--) {
        r[i][0] = r[i - 1][0];
        r[i][1] = r[i - 1][1];
    }
    r[0][0] = ms;
    r[0][1] = d;
    if (f->pasts < SWAYS)
        return;
    a = ms - r[SWAYS / 2][0];
    b = r[SWAYS / 2][0] - r[SWAYS - 1][0];
    if (!(a > 0 && b > 0))
        return;
    q = a / b;
    e = d - r[SWAYS / 2][1] - q * (r[SWAYS / 2][1] - r[SWAYS - 1][1]);
    q = 1 + (1 + q) * (1 + q) + q * q;
    e = (e * e / q - f->tremor) / SWAY_SEEN;
    f->sway = clip(f->sway + SWAY_PACE * (clip(e, -9 * f->sway, 9 * f->sway) - f->sway), SWAY_LEAST * SWAY_LEAST, SWAY_MOST * SWAY_MOST);
}

/* Two filters over place, speed and slow error at once, one for a bird that stays and one for a bird that flies, weighed by how well each foretold the last readings.  A reading far from the forecast is held in doubt until enough agree with it, sooner towards the camera than away from it; one that flies on a line counts at once.
   sent: where the last order leads the lens by now, um x 256.  out: place for the lens, its speed per ms, both um x 256; hands back for how many ms a jump has been held in doubt, or -1. */
int bird_follow(struct bird_focus *f, double ms, double sent, int dist, double *out)
{
    double noise, n, band, h = max2((ms - f->t) / 1000, 0.0), change = min2(h * CHANGE, .1), d = dist / 256., x, v, y, most = 0, w[2];
    struct bird_filter *q = f->filter, old[2] = { q[0], q[1] };
    int ok = dist != BIRD_INVALID, held = -1;

    if (ok) {
        tremble(f, ms, d);
        sway(f, ms, d);
    }
    noise = max2(max2(f->spread, f->noise < 30 ? FILTER_NOISE : 8), root(f->tremor));
    n = noise * noise;
    band = clip(DEADBAND_SHARE * noise, DEADBAND, DEADBAND_MOST);
    f->t = ms;
    out[0] = ok ? dist : sent;
    out[1] = 0;
    if (!f->started) {
        if (ok) {
            int there = mag(d - sent / 256) < THERE * noise;          /* in focus as far as one reading can tell */

            begin(f, there ? sent / 256 : d, 0, noise);
            out[0] = there ? sent : dist;
        }
        return -1;
    }
    for (int j = 0; j < 2; j++) {
        double a = j ? FLIGHT_ACC * FLIGHT_ACC : REST_ACC * REST_ACC, m[2], xx = 0, xv = 0, vv = 0, xs = 0, vs = 0, ss = 0, s, k = ex(-h / SWAY_S);

        w[j] = old[j].w * (1 - change) + old[!j].w * change;
        m[j] = (1 - change) * old[j].w / w[j];
        m[!j] = change * old[!j].w / w[j];
        x = m[0] * old[0].x + m[1] * old[1].x;
        v = m[0] * old[0].v + m[1] * old[1].v;
        s = m[0] * old[0].s + m[1] * old[1].s;
        for (int i = 0; i < 2; i++) {
            double e = old[i].x - x, u = old[i].v - v, g = old[i].s - s;

            xx += m[i] * (old[i].xx + e * e);
            xv += m[i] * (old[i].xv + e * u);
            vv += m[i] * (old[i].vv + u * u);
            xs += m[i] * (old[i].xs + e * g);
            vs += m[i] * (old[i].vs + u * g);
            ss += m[i] * (old[i].ss + g * g);
        }
        q[j] = (struct bird_filter){ x + h * v, v, k * s, xx + 2 * h * xv + h * h * vv + h * h * h / 3 * a, xv + h * vv + h * h / 2 * a, vv + h * a, k * (xs + h * vs), k * vs, k * k * ss + (1 - k * k) * f->sway, w[j] };
        most = max2(most, q[j].xx + 2 * q[j].xs + q[j].ss);
    }
    x = w[0] * q[0].x + w[1] * q[1].x;
    v = w[0] * q[0].v + w[1] * q[1].v;
    y = d - x - w[0] * q[0].s - w[1] * q[1].s;
    if (ok && mag(y) <= max2(GATE * root(most + n), GATE_LEAST)) {
        for (int j = 0; j < 2; j++) {
            double e = d - q[j].x - q[j].s, a = q[j].xx + q[j].xs, b = q[j].xv + q[j].vs, g = q[j].xs + q[j].ss, s = a + g + n;

            q[j].x += a / s * e;
            q[j].v += b / s * e;
            q[j].s += g / s * e;
            q[j].w *= ex(-.5 * min2(e * e / s, 50)) / root(s) + 1e-12;
            q[j].xx -= a * a / s;
            q[j].xv -= a * b / s;
            q[j].vv -= b * b / s;
            q[j].xs -= a * g / s;
            q[j].vs -= b * g / s;
            q[j].ss -= g * g / s;
        }
        most = q[0].w + q[1].w;
        q[0].w /= most;
        q[1].w /= most;
        f->doubts = f->missed = 0;
        x = q[0].w * q[0].x + q[1].w * q[1].x;
        v = q[0].w * q[0].v + q[1].w * q[1].v;
    } else if (ok) {
        double last[3] = { 0, 0, 0 }, first = ms, wide = max2(AGREE, 3 * noise), fly;
        int k = 0, agree = 0, line;

        for (int i = f->doubts == DOUBTS; i < f->doubts; i++)
            if (ms - f->doubt[i][0] <= DOUBT_MS) {
                f->doubt[k][0] = f->doubt[i][0];
                f->doubt[k++][1] = f->doubt[i][1];
            }
        f->doubt[k][0] = ms;
        f->doubt[k++][1] = d;
        f->doubts = k;
        {
            double dt = ms - f->doubt[0][0];

            fly = k > 1 && dt > 0 ? (d - f->doubt[0][1]) / dt : 0;          /* um per ms */
            line = k >= LINE && dt > 0 && mag(d - f->doubt[0][1]) > wide;
        }
        for (int i = 0; i < k; i++) {
            line &= mag(f->doubt[i][1] + fly * (ms - f->doubt[i][0]) - d) <= wide;
            if (mag(f->doubt[i][1] - d) <= wide) {
                first = agree ? first : f->doubt[i][0];
                last[agree++ % 3] = f->doubt[i][1];
            }
        }
        held = (int)(ms - first);
        if (line || (agree > 1 && held >= (y < 0 ? SOON : LATE) && 2 * agree > k)) {
            x = line ? d : (last[0] + last[1] + last[2]) / imin(agree, 3);
            v = line ? fly * 1000 : 0;
            begin(f, x, v, noise);
            held = -1;
        }
    }
    if (!ok || held >= 0) {
        double keep = !ok && f->missed < COASTS && old[1].w > .5 ? COAST : BRAKE;

        q[0].v *= keep;
        q[1].v *= keep;
        f->missed += !ok;
    }
    f->way += h * (q[0].w * q[0].v + q[1].w * q[1].v);
    out[0] = sent;
    if (mag(x + v * h - sent / 256) > band || mag(v) * .05 > band) {
        out[0] = x * 256;
        out[1] = v * 256 / 1000;
    }
    return held;
}

void bird_focus_start(struct bird_focus *f)
{
    clear(f, sizeof *f);
    f->noise = f->spread = NOISE_FIRST;
    f->tremor = TREMOR_FIRST * TREMOR_FIRST;
    f->sway = SWAY_FIRST * SWAY_FIRST;
}
