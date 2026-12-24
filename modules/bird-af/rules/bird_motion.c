/* SPDX-License-Identifier: GPL-3.0-only */
/* A patch that is followed from picture to picture. */
#include <arm_neon.h>
#include "bird_inside.h"

enum { BITS = 22 };
enum { BORDER = (AREA - PATCH) / 2, STRAY = 10 };          /* samples, 24 to the patch: from the corner of the area to its middle; how far from there it is looked for.  Of the matches farther off, three in four were something else, of the nearer ones two in a hundred. */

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

/* Where the patch is in this picture, and how well it fits: searched close around its place and around the place where its last step leads. */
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

        cut(p, v, mid_of, p->half * AREA / PATCH, AREA, p->area);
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
                if ((x - BORDER) * (x - BORDER) + (y - BORDER) * (y - BORDER) > STRAY * STRAY)
                    continue;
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
                    *to = (struct bird_point){ mid_of.x + (x - BORDER) * p->half * 2 / PATCH / 384, mid_of.y + (y - BORDER) * p->half * 2 / PATCH / 256 };
                }
            }
        }
    }
    return best;
}
