/* SPDX-License-Identifier: GPL-3.0-only */
/* Motion in the picture, from blocks of two pictures in a row, and a patch that is followed from picture to picture. */
#include <arm_neon.h>
#include "bird_inside.h"

#define MIDDLE(i) (4 * (i) + 4)          /* of a block, px */

enum { ROW = SIGHT_W + 2 * SIGHT_REACH + 4, CELLS_W = SIGHT_W / 4, GREY = 512, CAP = 24 * GREY, TEXTURE = GREY * 3 / 2, CLEAR_TEXTURE = 2 * GREY };          /* sums over a block count 512 per grey */

/* ---- pictures and blocks ---- */

/* The next picture goes here before bird_picture, 192 x 128 in eighths of a grey: the end of the room of the older of the two. */
unsigned short *bird_grey(struct bird_sight *g) { return (unsigned short *)g->pic[g->now ^ 1] + SIGHT_H * (ROW - SIGHT_W); }

static void add_row(int *sum, const short *row, int sign)
{
    for (int x = 0; x < SIGHT_W; x += 8) {
        int16x8_t v = vld1q_s16(row + x);

        vst1q_s32(sum + x, vmlal_n_s16(vld1q_s32(sum + x), vget_low_s16(v), sign));
        vst1q_s32(sum + x + 4, vmlal_high_n_s16(vld1q_s32(sum + x + 4), v, sign));
    }
}

/* Without its slow part, the mean over 15 x 15 px, a picture keeps no exposure and no clouds.  Row by row in place: `last` keeps the rows that are gone and still count. */
PIXELS int bird_picture(struct bird_sight *g)
{
    const short *grey = (const short *)bird_grey(g);
    short last[8][SIGHT_W], *out = g->pic[g->now ^= 1];
    int room[8 + SIGHT_W + 8], *col = room + 8;          /* sums over 15 rows, and nothing on both sides */

    clear(room, sizeof room);
    for (int y = 0; y < 7; y++)
        add_row(col, grey + y * SIGHT_W, 1);
    for (int y = 0; y < SIGHT_H; y++, out += ROW) {
        short *in = last[y & 7];
        int sum = 0, wide = 7;
        unsigned int rows = imin(y + 8, SIGHT_H) - imax(y - 7, 0);

        if (y + 7 < SIGHT_H)
            add_row(col, grey + (y + 7) * SIGHT_W, 1);
        if (y > 7)
            add_row(col, in, -1);
        for (int x = 0; x < SIGHT_W; x += 8)
            vst1q_s16(in + x, vld1q_s16(grey + y * SIGHT_W + x));
        for (int x = 0; x < 7; x++)
            sum += col[x];
        for (int x = 0; x < SIGHT_W; x++) {
            unsigned int n;

            sum += col[x + 7] - col[x - 8];
            wide += (x + 7 < SIGHT_W) - (x > 7);
            n = rows * wide;
            out[SIGHT_REACH + x] = in[x] - (sum + (n - 1) / 2) / n;
        }
        for (int x = 0; x < SIGHT_REACH; x++) {
            out[x] = out[SIGHT_REACH];
            out[SIGHT_REACH + SIGHT_W + x] = out[SIGHT_REACH + SIGHT_W - 1];
        }
    }
    g->fitted = -1;
    return g->pictures++ > 0;
}

/* Adds how far 32 px are from 32 others. */
static inline __attribute__((always_inline)) int16x8x4_t apart_by(int16x8x4_t sum, const short *a, const short *b)
{
    int16x8x4_t v = vld1q_s16_x4(a), w = vld1q_s16_x4(b);

    return (int16x8x4_t){ { vabaq_s16(sum.val[0], v.val[0], w.val[0]), vabaq_s16(sum.val[1], v.val[1], w.val[1]), vabaq_s16(sum.val[2], v.val[2], w.val[2]), vabaq_s16(sum.val[3], v.val[3], w.val[3]) } };
}

/* How far each block of the last picture is from the one before at this step; step < 0: from nothing, its texture. */
static void match(const struct bird_sight *g, int step, unsigned short *out)
{
    const short *b = g->pic[g->now] + SIGHT_REACH, *a = step < 0 ? 0 : g->pic[g->now ^ 1] + step % SIGHT_SIDE;
    unsigned short cell[2][CELLS_W + 8];          /* sums over 4 x 4 px, this row of them and the one above */
    short none[SIGHT_W];
    int down = step / SIGHT_SIDE - SIGHT_REACH;

    clear(none, sizeof none);
    cell[0][CELLS_W] = cell[1][CELLS_W] = 0;
    for (int r = 0; r < SIGHT_H / 4; r++, b += 4 * ROW) {
        unsigned short *here = cell[r & 1], *above = cell[~r & 1];
        const short *from[4];

        for (int y = 0; y < 4; y++)
            from[y] = step < 0 ? none : a + iclip(4 * r + y + down, 0, SIGHT_H - 1) * ROW;
        for (int x = 0; x < SIGHT_W; x += 32) {
            int16x8x4_t s = { { vdupq_n_s16(0), vdupq_n_s16(0), vdupq_n_s16(0), vdupq_n_s16(0) } };

            s = apart_by(s, b + x, from[0] + x);
            s = apart_by(s, b + ROW + x, from[1] + x);
            s = apart_by(s, b + 2 * ROW + x, from[2] + x);
            s = apart_by(s, b + 3 * ROW + x, from[3] + x);
            vst1q_u16(here + x / 4, vreinterpretq_u16_s16(vpaddq_s16(vpaddq_s16(s.val[0], s.val[1]), vpaddq_s16(s.val[2], s.val[3]))));
        }
        for (int c = 0; r && c < SIGHT_COLS; c += 8)
            vst1q_u16(out + c, vqaddq_u16(vqaddq_u16(vld1q_u16(above + c), vld1q_u16(above + c + 1)), vqaddq_u16(vld1q_u16(here + c), vld1q_u16(here + c + 1))));
        out += r ? SIGHT_COLS : 0;
    }
}

static int least_of(const unsigned int *cost)
{
    int best = 0;

    for (int i = 1; i < SIGHT_STEPS; i++)
        if (cost[i] < cost[best])
            best = i;
    return best;
}

/* The value at a share of the sorted ones; their order is lost. */
static double ranked(unsigned short *v, int n, double share)
{
    int k, low = 0, high = n - 1, next = 65536;
    double t = between(share, n, &k);

    while (low < high) {
        int p = v[(low + high) / 2], i = low, j = high;

        while (i <= j) {
            while (v[i] < p)
                i++;
            while (v[j] > p)
                j--;
            if (i <= j) {
                unsigned short x = v[i];

                v[i++] = v[j];
                v[j--] = x;
            }
        }
        if (k <= j)
            high = j;
        else if (k >= i)
            low = i;
        else
            break;
    }
    for (int i = k + 1; i < n; i++)
        next = imin(next, v[i]);
    return mix(v[k], n > 1 ? next : v[k], t);
}

/* The same from counts of the values 0, 1, 2 ... */
static double counted(const unsigned short *count, int n, double share)
{
    int k, i = 0, j, below = 0;
    double t = between(share, n, &k);

    while (below + count[i] <= k)
        below += count[i++];
    j = i;
    if (n > 1 && below + count[i] <= k + 1)
        while (!count[++j])
            ;
    return mix(i, j, t);
}

/* ---- the ground, and what moves against it ---- */

/* Places that fit the ground badly, the strongest three. */
static int places(struct bird_sight *g, struct bird_box *box)
{
    int at = least_of(g->cost[1]), n = 0, found = 0, top[BIRD_MOVING];
    double usual;

    for (int i = 0; i < SIGHT_ROOM; i++)
        g->fit[i] = 65535;
    for (int j = imax(at / SIGHT_SIDE - 1, 0); j <= imin(at / SIGHT_SIDE + 1, SIGHT_SIDE - 1); j++)
        for (int i = imax(at % SIGHT_SIDE - 1, 0); i <= imin(at % SIGHT_SIDE + 1, SIGHT_SIDE - 1); i++) {
            match(g, j * SIGHT_SIDE + i, g->work);
            for (int b = 0; b < SIGHT_ROOM; b += 8)
                vst1q_u16(g->fit + b, vminq_u16(vld1q_u16(g->fit + b), vld1q_u16(g->work + b)));
        }
    g->fitted = -1;
    for (int i = 0; i < SIGHT_BLOCKS; i++)
        if (g->tex[i] > TEXTURE)
            g->work[n++] = g->fit[i];
    usual = ranked(g->work, n, .6) / GREY + .4;
    for (int i = 0; i < SIGHT_BLOCKS; i++) {
        double x = g->tex[i] > TEXTURE ? ln(((double)g->fit[i] / GREY + .4) / usual) * 1024 + .5 : 0;

        g->loose[i] = (int)x - (x < (int)x);
    }
    for (int i = 0; i < SIGHT_BLOCKS; i++) {          /* over nine blocks */
        int s = 0;

        for (int b = -1; b < 2; b++)
            for (int a = -1; a < 2; a++)
                s += g->loose[iclip(i / SIGHT_COLS + b, 0, SIGHT_ROWS - 1) * SIGHT_COLS + iclip(i % SIGHT_COLS + a, 0, SIGHT_COLS - 1)];
        g->fit[i] = imax(s, 0);
        g->kind[i] = s > 9 * 1024 * .7;
    }
    for (int i = 0; i < SIGHT_BLOCKS; i++) {          /* blocks that touch are one place */
        unsigned short across[SIGHT_COLS], down[SIGHT_ROWS];
        int sum = 0, k = 0;

        if (!g->kind[i])
            continue;
        for (int a = 0; a < SIGHT_COLS; a++)
            across[a] = 0;
        for (int b = 0; b < SIGHT_ROWS; b++)
            down[b] = 0;
        g->work[0] = i;
        g->kind[i] = 0;
        for (n = 1; k < n; k++) {
            int y = g->work[k] / SIGHT_COLS, x = g->work[k] % SIGHT_COLS;

            sum += g->fit[g->work[k]];
            across[x]++;
            down[y]++;
            for (int b = imax(y - 1, 0); b <= imin(y + 1, SIGHT_ROWS - 1); b++)
                for (int a = imax(x - 1, 0); a <= imin(x + 1, SIGHT_COLS - 1); a++)
                    if (g->kind[b * SIGHT_COLS + a]) {
                        g->kind[b * SIGHT_COLS + a] = 0;
                        g->work[n++] = b * SIGHT_COLS + a;
                    }
        }
        if (n < 4)
            continue;
        for (k = found; k > 0 && sum > top[k - 1]; k--)
            if (k < BIRD_MOVING) {
                top[k] = top[k - 1];
                box[k] = box[k - 1];
            }
        if (k == BIRD_MOVING)
            continue;
        top[k] = sum;
        box[k] = (struct bird_box){ counted(across, n, .05) * 4 / SIGHT_W, counted(down, n, .05) * 4 / SIGHT_H, (counted(across, n, .95) * 4 + 8) / SIGHT_W, (counted(down, n, .95) * 4 + 8) / SIGHT_H };
        found = imin(found + 1, BIRD_MOVING);
    }
    return found;
}

/* Where between two steps the best one lies. */
static double finer(double a, double b, double c) { return clip((a - c) / (2 * (a - 2 * b + c) + 1e-6), -.5, .5); }

/* The step of the ground since the last picture, from the blocks with texture outside the boxes `leave`, and what moves against it. */
static int sight_match(struct bird_sight *g, const struct bird_box *leave, int n, double *step, struct bird_box *moving, int *nmoving)
{
    unsigned short *ground = g->fit, *all = g->work, now[SIGHT_ROOM];
    const unsigned int *c = g->cost[0];
    double unit;
    int count = 0, i, j;

    g->fitted = -1;
    match(g, -1, g->tex);
    for (int b = 0; b < SIGHT_ROOM; b++) {
        ground[b] = all[b] = -(b < SIGHT_BLOCKS && g->tex[b] > TEXTURE);
        g->least[b] = 65535;
        g->step[b] = 0;
    }
    for (; n--; leave++)
        for (int y = 0; y < SIGHT_ROWS; y++)
            for (int x = 0; x < SIGHT_COLS && MIDDLE(y) > leave->y0 * SIGHT_H - 6 && MIDDLE(y) < leave->y1 * SIGHT_H + 6; x++)
                if (MIDDLE(x) > leave->x0 * SIGHT_W - 6 && MIDDLE(x) < leave->x1 * SIGHT_W + 6)
                    ground[y * SIGHT_COLS + x] = 0;
    for (int b = 0; b < SIGHT_BLOCKS; b++)
        count += ground[b] & 1;
    for (int s = 0; s < SIGHT_STEPS; s++) {
        uint32x4_t a = vdupq_n_u32(0), b = a;

        match(g, s, now);
        for (int k = 0; k < SIGHT_ROOM; k += 8) {
            uint16x8_t v = vld1q_u16(now + k), most = vminq_u16(v, vdupq_n_u16(CAP)), old = vld1q_u16(g->least + k), better = vcltq_u16(v, old);

            a = vpadalq_u16(a, vandq_u16(most, vld1q_u16(ground + k)));
            b = vpadalq_u16(b, vandq_u16(most, vld1q_u16(all + k)));
            vst1q_u16(g->least + k, vminq_u16(v, old));
            vst1q_u16(g->step + k, vbslq_u16(better, vdupq_n_u16(s), vld1q_u16(g->step + k)));
        }
        g->cost[0][s] = vaddvq_u32(a);
        g->cost[1][s] = vaddvq_u32(b);
    }
    if (count < 20)
        return SIGHT_NONE;
    *nmoving = places(g, moving);
    i = least_of(c);
    j = i / SIGHT_SIDE;
    c += i;
    i %= SIGHT_SIDE;
    if (i < 1 || i > SIGHT_SIDE - 2 || j < 1 || j > SIGHT_SIDE - 2)
        return SIGHT_FAST;
    unit = (double)GREY * count;
    step[0] = (i + finer(c[-1] / unit, c[0] / unit, c[1] / unit) - SIGHT_REACH) / SIGHT_W;
    step[1] = (j + finer(c[-SIGHT_SIDE] / unit, c[0] / unit, c[SIGHT_SIDE] / unit) - SIGHT_REACH) / SIGHT_H;
    return SIGHT_STEP;
}

/*
 * The step of the ground since the last picture when a pan goes too far for the
 * blocks: 48 x 30 cells of 4 px, up to 44 px across and 36 px up and down,
 * without the bird in either picture.  1: one step fits far better than the
 * others.  The numbers of the blocks are lost.
 */
PIXELS static int sight_far(struct bird_sight *g, struct bird_box before, struct bird_box now, double *step)
{
    enum { W = SIGHT_W / 4, H = 30, FAR_X = 11, FAR_Y = 9, FEW = 200 };
    short *cell[2] = { (short *)g->work, g->loose };          /* of the last picture and of the one before */
    unsigned short *use[2] = { g->fit, g->least };
    double best = 1e9, sum = 0;
    int at = 0, n = 0;

    g->fitted = -1;
    for (int k = 0; k < 2; k++) {
        const short *p = g->pic[g->now ^ k] + 4 * ROW + SIGHT_REACH;
        const struct bird_box b = k ? before : now;

        for (int y = 0; y < H; y++, p += 4 * ROW)
            for (int x = 0; x < W; x++) {
                int s = 0;

                for (int i = 0; i < 4; i++)
                    for (int j = 0; j < 4; j++)
                        s += p[i * ROW + 4 * x + j];
                cell[k][y * W + x] = s >> 2;
                use[k][y * W + x] = x + 2 > b.x0 * W && x - 1 < b.x1 * W && y + 3 > b.y0 * (H + 2) && y < b.y1 * (H + 2) ? 0 : 65535;
            }
    }
    for (int s = 0; s < (2 * FAR_X + 1) * (2 * FAR_Y + 1); s++) {
        const int dx = s % (2 * FAR_X + 1) - FAR_X, dy = s / (2 * FAR_X + 1) - FAR_Y, wide = W - imax(dx, -dx);
        uint32x4_t cost = vdupq_n_u32(0), count = cost;
        double c;

        for (int y = imax(dy, 0); y < H + imin(dy, 0); y++) {
            const int b = y * W + imax(dx, 0), a = (y - dy) * W + imax(-dx, 0);

            for (int x = 0; x < wide; x += 8) {
                static const unsigned short LANE[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
                uint16x8_t on = vcltq_u16(vld1q_u16(LANE), vdupq_n_u16(wide - x));

                on = vandq_u16(on, vandq_u16(vld1q_u16(use[0] + b + x), vld1q_u16(use[1] + a + x)));
                cost = vpadalq_u16(cost, vandq_u16(on, vreinterpretq_u16_s16(vabdq_s16(vld1q_s16(cell[0] + b + x), vld1q_s16(cell[1] + a + x)))));
                count = vpadalq_u16(count, vshrq_n_u16(on, 15));
            }
        }
        if (vaddvq_u32(count) < FEW)
            continue;
        c = (double)vaddvq_u32(cost) / vaddvq_u32(count);
        sum += c;
        n++;
        if (c < best) {
            best = c;
            at = s;
            step[0] = (double)dx / W;
            step[1] = (double)dy / (H + 2);
        }
    }
    return n > FAR_X * FAR_Y && sum > 64 * n && best * n < .6 * sum          /* two greys: a sky says nothing */
        && at % (2 * FAR_X + 1) % (2 * FAR_X) && at / (2 * FAR_X + 1) % (2 * FAR_Y);
}

/* How freely the box moves against what surrounds it: 0 as they do, 1 about three times as well with a step of its own, as a logarithm. */
static double sight_loose(struct bird_sight *g, struct bird_box b)
{
    enum { IN = 1, AROUND = 2, EDGE_ON = 4, NEXT = 8 };          /* by column and by row: in the box; up to 24 px and up to 5 px beyond it; at its middle */
    double r[2];
    unsigned short count[2][SIGHT_SIDE];
    unsigned char zone[2][SIGHT_COLS];
    int on = 0, by = 0, step = 0, any[2] = { 0, 0 }, in;

    for (int k = 0; k < 2; k++) {
        double low = k ? b.y0 * SIGHT_H : b.x0 * SIGHT_W, high = k ? b.y1 * SIGHT_H : b.x1 * SIGHT_W, half = max2(high - low, 8) / 2;

        for (int i = 0; i < SIGHT_COLS; i++) {
            double u = mag(MIDDLE(i) - (low + high) / 2);

            zone[k][i] = (u <= half) * IN | (u <= half + 24) * AROUND | (u <= half + 5) * EDGE_ON | (u <= 4) * NEXT;
            any[k] |= i < (k ? SIGHT_ROWS : SIGHT_COLS) ? zone[k][i] : 0;
        }
    }
    in = any[0] & any[1] & IN ? IN : NEXT;          /* smaller than a block: the one at its middle */
    for (int all = 0; by < 4 && all < 2; all++) {          /* what surrounds it, else the whole picture */
        on = by = 0;
        for (int i = 0; i < SIGHT_BLOCKS; i++) {
            int z = zone[0][i % SIGHT_COLS] & zone[1][i / SIGHT_COLS];

            g->kind[i] = z & in ? 1 : g->tex[i] > CLEAR_TEXTURE && (all || (z & (AROUND | EDGE_ON)) == AROUND) ? 2 : 0;
            on += g->kind[i] & 1;
            by += g->kind[i] >> 1;
        }
    }
    if (by < 4 || !on)
        return 0;
    for (int i = 0; i < SIGHT_SIDE; i++)
        count[0][i] = count[1][i] = 0;
    for (int i = 0; i < SIGHT_BLOCKS; i++)
        if (g->kind[i] & 2) {
            count[0][g->step[i] % SIGHT_SIDE]++;
            count[1][g->step[i] / SIGHT_SIDE]++;
        }
    for (int i = 1; i >= 0; i--)          /* the median step of the surroundings; a half goes to the even one */
        step = step * SIGHT_SIDE + (int)__builtin_rint(counted(count[i], by, .5));
    if (g->fitted != step)
        match(g, step, g->fit);
    g->fitted = step;
    for (int k = 0; k < 2; k++) {
        int n = 0;

        for (int i = 0; i < SIGHT_BLOCKS; i++)
            if (g->kind[i] & (k + 1))
                g->work[n++] = g->fit[i] - g->least[i];
        r[k] = ranked(g->work, n, k ? .9 : .75) / GREY + .4;
    }
    return ln(r[0] / r[1]);
}

void bird_sight_start(struct bird_sight *g)
{
    g->pictures = g->now = 0;
    g->fitted = -1;
}

/* ---- a patch ---- */

enum { BITS = 22 };

/* The weights of one sample, a triangle as wide as a sample is large; hands back the first pixel.  Their number is a multiple of `by`. */
static int taps(double from, double pitch, int i, int size, int by, int *weight, int *n)
{
    double wide = max2(pitch, 1), at = clip(from + (i + .5) * pitch, 0.0, (double)size - 1e-6), sum = 0;
    int low = imax((int)(at - wide + .5), 0);
    int raw = imin(imin((int)(at + wide + .5), size) - low, TAPS);

    *n = imax((imax(raw, 1) + by - 1) / by * by, by);
    if (*n > size)
        *n = size / by * by;
    low = iclip(low, 0, size - *n);
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < *n; k++) {
            double w = max2(1 - mag((k + low - at + .5) / wide), 0);

            if (pass)
                weight[k] = sum > 0 ? (int)(w / sum * (1 << BITS) + .5) : (k == 0 ? (1 << BITS) : 0);
            else
                sum += w;
        }
    return low;
}

static int rounded(int v) { return iclip((v + (1 << (BITS - 1))) >> BITS, 0, 255); }

/* A row of the plane in n samples; the weights come in fours. */
static void squeeze(const unsigned char *in, int n, int (*weight)[TAPS], const int *from, const int *len, unsigned char *out)
{
    for (int i = 0; i < n; i++) {
        int32x4_t sum = vdupq_n_s32(0);

        for (int k = 0; k < len[i]; k += 4) {
            unsigned int four;

            __builtin_memcpy(&four, in + from[i] + k, 4);
            sum = vmlaq_s32(sum, vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8(four))))), vld1q_s32(weight[i] + k));
        }
        out[i] = rounded(vaddvq_s32(sum));
    }
}

/* n x n samples of the square of half width `half` px (of 384) around a place; n is a multiple of eight. */
PIXELS static void cut(struct bird_patch *p, const struct bird_plane *v, struct bird_point at, double half, int n, unsigned char *out)
{
    int down[TAPS], from[AREA], len[AREA], sum[AREA], held[TAPS];
    double fx = v->sx / 384, fy = v->sy / 256;
    float x0 = (float)((at.x * 384 - half) * fx + v->x0), x1 = (float)((at.x * 384 + half) * fx + v->x0), y0 = (float)((at.y * 256 - half) * fy + v->y0), y1 = (float)((at.y * 256 + half) * fy + v->y0);

    for (int i = 0; i < n; i++)
        from[i] = taps(x0, (double)(x1 - x0) / n, i, v->w, 4, p->weight[i], len + i);
    for (int r = 0; r < TAPS; r++)
        held[r] = -1;
    for (int j = 0; j < n; j++) {
        int rows, top = taps(y0, (double)(y1 - y0) / n, j, v->h, 1, down, &rows);

        for (int i = 0; i < n; i++)
            sum[i] = 0;
        for (int r = 0; r < rows; r++) {
            int at_row = (top + r) % TAPS;
            const unsigned char *in = p->line[at_row];

            if (held[at_row] != top + r) {          /* else the last samples had this row too */
                held[at_row] = top + r;
                squeeze(v->y + (long)(top + r) * v->stride, n, p->weight, from, len, p->line[at_row]);
            }
            for (int i = 0; i < n; i += 8) {
                uint16x8_t x = vmovl_u8(vld1_u8(in + i));

                vst1q_s32(sum + i, vmlaq_n_s32(vld1q_s32(sum + i), vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(x))), down[r]));
                vst1q_s32(sum + i + 4, vmlaq_n_s32(vld1q_s32(sum + i + 4), vreinterpretq_s32_u32(vmovl_high_u16(x)), down[r]));
            }
        }
        for (int i = 0; i < n; i++)
            *out++ = rounded(sum[i]);
    }
}

static struct bird_point inside(struct bird_point p) { return (struct bird_point){ clip(p.x, 0, 1), clip(p.y, 0, 1) }; }

/* Keeps the patch around a place of this picture; `size` is that of the head, a fraction of the width. */
void bird_patch_cut(struct bird_patch *p, const struct bird_plane *v, struct bird_point at, double size)
{
    p->half = clip(size * 384 / 2, 3, 60);
    cut(p, v, inside(at), p->half, PATCH, p->t);
}

/* Where the patch is in this picture, and how well it fits: searched one head around its place and around the place where its last step leads. */
PIXELS double bird_patch_find(struct bird_patch *p, const struct bird_plane *v, struct bird_point at, struct bird_point way, struct bird_point *to)
{
    const long n = PATCH * PATCH;
    long st = 0, vt = 0;
    double best = -9;

    for (int i = 0; i < n; i++) {
        st += p->t[i];
        vt += p->t[i] * p->t[i];
    }
    vt = n * vt - st * st;
    vt = vt < n * n ? n * n : vt;          /* a grey of scatter at least */
    for (int still = max2(mag(way.x), mag(way.y)) <= 1e-4; still < 2; still++) {
        struct bird_point mid_of = inside(still ? at : (struct bird_point){ at.x + way.x, at.y + way.y });
        int one[AREA], two[AREA];

        cut(p, v, mid_of, 3 * p->half, AREA, p->area);
        for (int x = 0; x < AREA; x++)
            one[x] = two[x] = 0;
        for (int y = -PATCH; y <= AREA - PATCH; y++) {
            long s = 0, q = 0;

            for (int x = 0; x < AREA; x++) {
                int a = y + PATCH - 1 >= 0 && y > -PATCH ? p->area[(y + PATCH - 1) * AREA + x] : 0, b = y > 0 ? p->area[(y - 1) * AREA + x] : 0;

                one[x] += a - b;
                two[x] += a * a - b * b;
            }
            for (int x = 0; x < PATCH - 1; x++) {
                s += one[x];
                q += two[x];
            }
            for (int x = 0; y >= 0 && x <= AREA - PATCH; x++) {
                const unsigned char *in = p->area + y * AREA;
                uint32x4_t sum = vdupq_n_u32(0);
                double r;
                long c, d;

                s += one[x + PATCH - 1] - (x ? one[x - 1] : 0);
                q += two[x + PATCH - 1] - (x ? two[x - 1] : 0);
                for (int j = 0; j < PATCH; j++) {
                    uint8x8x3_t a = vld1_u8_x3(p->t + j * PATCH), b = vld1_u8_x3(in + j * AREA + x);

                    sum = vpadalq_u16(sum, vmull_u8(a.val[0], b.val[0]));
                    sum = vpadalq_u16(sum, vmull_u8(a.val[1], b.val[1]));
                    sum = vpadalq_u16(sum, vmull_u8(a.val[2], b.val[2]));
                }
                c = n * vaddvq_u32(sum) - s * st;
                d = n * q - s * s;
                r = (double)c / root((double)(d < n * n ? n * n : d) * (double)vt);
                if (r > best) {
                    best = r;
                    *to = (struct bird_point){ mid_of.x + (x - PATCH) * p->half / 12 / 384, mid_of.y + (y - PATCH) * p->half / 12 / 256 };
                }
            }
        }
    }
    return best;
}
