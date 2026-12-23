/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Birds: the turns of the worker on CPU 1.
 *
 * Every other turn takes a look of the finder (main path), the turns between
 * them only look closer at the bird with the examiner (second accelerator).
 * The pictures come from the live view.  Without a picture, or without an
 * answer of the examiner, the rules go on with what they know.
 */
#include "z8_bird_af.h"
#include "bird_link.h"
#include "rules/bird_math.h"
#include "m1/z8_m1_u384_arm64.h"
#include "z8_ai_hub_abi.h"
#include "z8_c2_hd.h"
#include "z8_hd_crop.h"
#include "z8_xm6_c2_probe.h"
#include <arm_neon.h>

enum { EVERY = 2, FPS = 30, TURN = 33, WAIT = 5, REST = 100, RETRY = 2000 };          /* turns from look to look, turns per s; ms */
enum { AREA_WIDE_S = 3, AREA_WIDE_L = 4, AREA_3D = 5, AREA_AUTO = 6, AREA_TRACKING = 11 };          /* AF areas of the firmware */

extern int z8_fp_bird_snapshot_l0(uint32_t *seq, uint32_t *w, uint32_t *h, uint32_t *cv_fid, int32_t *cv_w, int32_t *cv_h);
extern int z8_fp_bird_copy_strip_nv12_hd(uint32_t seq, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t dst_w, uint32_t dst_h, int32_t strip_y, int32_t strip_h, uint8_t *out_y, uint8_t *out_uv, uint32_t *hold_us);
extern uint8_t *z8_fp_bird_get_strip_scratch(void);
extern uint8_t *z8_fp_bird_get_picture_room(uint32_t bytes);
extern int m1_rom_civac(void *addr, uint32_t bytes);

static inline volatile Z8AiSlotDesc *finder(void) { return ((volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA)->slots; }
static inline Z8M1U384ArmState *examiner(void) { return (Z8M1U384ArmState *)(uintptr_t)Z8_M1_ARM_STATE_VA; }
static inline int second_runs(void) { return *(const volatile uint32_t *)(uintptr_t)0x0A02E7FA64u == 2u; }          /* the second accelerator sleeps in between */

/* ---- the pictures ---- */

struct view { uint32_t seq, w, h, ms; const uint8_t *y; };          /* the picture on the display: its count, its size, when it was taken, and our copy of its grey, 0: there is none */
enum { OWN_W = 576, OWN_H = 384, STRIP = 48 };          /* px of the copy, and rows that are copied at once */

/* The newest picture. */
static int look_up(struct view *v)
{
    v->y = 0;
    v->ms = bird_ms();
    return z8_fp_bird_snapshot_l0(&v->seq, &v->w, &v->h, 0, 0, 0);
}

/* Takes it along.  A turn lasts longer than the camera leaves a picture alone, and all that a turn does has to see the same one.  A newer picture ends a copy; the next copy then has all the time until the one after it. */
static void keep_picture(struct view *v)
{
    uint8_t *room = z8_fp_bird_get_picture_room(0), *colour = z8_fp_bird_get_strip_scratch();
    uint32_t hold;

    for (int i = 0; room && colour && i < 3; i++) {
        int at = 0;

        if (i && !look_up(v))
            continue;
        while (at < OWN_H && z8_fp_bird_copy_strip_nv12_hd(v->seq, 0, 0, (int)v->w, (int)v->h, OWN_W, OWN_H, at, STRIP, room + at * OWN_W, colour, &hold))
            at += STRIP;
        if (at >= OWN_H) {
            v->y = room;
            return;
        }
    }
}

/* The picture for the motion: the mean of each 3 x 3 in eighths of a grey. */
static void grey(const struct view *v, struct bird_sight *g)
{
    unsigned short *to = bird_grey(g);

    for (int i = 0; i < OWN_H / 3; i++)
        for (int j = 0; j < OWN_W / 3; j++) {
            const uint8_t *p = v->y + i * 3 * OWN_W + j * 3;
            int sum = 0;

            for (int r = 0; r < 3; r++, p += OWN_W)
                sum += p[0] + p[1] + p[2];
            *to++ = (unsigned short)((sum * 8 + 4) / 9);
        }
}

static struct bird_plane plane(const struct view *v)
{
    return (struct bird_plane){ .y = v->y, .w = OWN_W, .h = OWN_H, .stride = OWN_W, .sx = OWN_W, .sy = OWN_H };
}

#define PAST .4                         /* what a picture counts against the one after it when the speed is told */
#define SAME .5                         /* how well the body has to fit ... */
#define ASTRAY .8                       /* ... and more for each of its lengths off the place where it should be */

#define DETAIL .5                       /* how much the greys of a patch have to change from one to the next, across and down */

/* Keeps the patch around a place of this picture.  One without detail, or with stripes alone, fits everywhere along them. */
static void cut_out(struct bird_cut *c, const struct view *v, struct bird_point at, double size, int k)
{
    struct bird_patch *patch = &BIRD_PICTURES->patch;
    struct bird_plane p = plane(v);
    int across = 0, down = 0;

    if (!v->y)
        return;
    bird_patch_cut(patch, &p, at, size);
    for (int i = 0; i < PATCH * PATCH; i++) {
        c->t[i] = patch->t[i];
        across += i % PATCH ? __builtin_abs(patch->t[i] - patch->t[i - 1]) : 0;
        down += i >= PATCH ? __builtin_abs(patch->t[i] - patch->t[i - PATCH]) : 0;
    }
    c->half = patch->half;
    c->k = imin(across, down) > DETAIL * PATCH * PATCH ? k : -1;
}

/* Where the patch of picture k has gone, and how well it fits; 0: nothing to go by. */
static double find(const struct bird_cut *c, const struct view *v, int k, struct bird_point at, struct bird_point way, struct bird_point *to)
{
    struct bird_patch *patch = &BIRD_PICTURES->patch;
    struct bird_plane p = plane(v);

    *to = at;
    if (!v->y || c->k != k)
        return 0;
    for (int i = 0; i < PATCH * PATCH; i++)
        patch->t[i] = c->t[i];
    patch->half = c->half;
    return bird_patch_find(patch, &p, at, way, to);
}

/* The same for what the rules ask for.  `way`: how far the bird has gone since the last turn, where that is known better than by the rules; or 0. */
static double find_asked(const struct bird_cut *c, const struct view *v, const double *asked, const struct bird_point *way, struct bird_point *to)
{
    return find(c, v, (int)asked[0], (struct bird_point){ asked[1], asked[2] }, way ? *way : (struct bird_point){ asked[4], asked[5] }, to);
}

/* How far the body of the held bird has gone since the last look; `way`: how far it should have.  0: lost sight of.  The ground around a bird fits as well as the bird: the farther off, the better it has to fit. */
static int follow(const struct bird *s, const struct bird_work *t, const struct view *v, struct bird_point *way)
{
    struct bird_point to;
    double fit;

    if (!s->held || s->obj < 0 || BIRD_PICTURES->whole.k != t->k - EVERY)
        return 0;
    fit = find(&BIRD_PICTURES->whole, v, t->k - EVERY, t->body, *way, &to);
    to.x -= t->body.x;
    to.y -= t->body.y;
    if (fit < SAME + ASTRAY * far(to, *way) / ext(s->pool[s->obj].b))
        return 0;
    *way = to;
    return 1;
}

/* Keeps the patches that the next turns will ask for: the part by which the bird is followed, and after a look that saw it its body. */
static void keep_patches(struct bird *s, struct bird_work *t, const struct view *v, int followed, int k)
{
    const int seen = s->obj >= 0 && !s->pool[s->obj].miss;          /* where no look has seen it and nothing followed it lies the ground, which fits again and again */

    if ((followed || seen || !s->main) && ((s->held && bird_ask_glide(s, k + 1)) || bird_ask(s, k + EVERY - k % EVERY)) && (int)s->out[0] == k)
        cut_out(&BIRD_PICTURES->part, v, (struct bird_point){ s->out[1], s->out[2] }, s->out[3], k);
    if (k % EVERY == 0 && seen) {
        struct bird_box b = s->pool[s->obj].b;

        t->body = mid(b);
        t->gone = t->path.now;
        cut_out(&BIRD_PICTURES->whole, v, t->body, ext(b), k);
    }
}

/* ---- the way of the bird ---- */

/* How far the bird had gone when an earlier picture was taken; `to`: how far it has gone in picture `now`. */
static struct bird_point gone_by(const struct bird_path *q, uint32_t seq, uint32_t now, struct bird_point to)
{
    for (int i = q->n - 1; i >= 0; now = q->seq[i], to = q->at[i], i--)
        if ((int32_t)(seq - q->seq[i]) >= 0) {
            const double part = now != q->seq[i] ? min2((double)(seq - q->seq[i]) / (now - q->seq[i]), 1) : 1;

            return (struct bird_point){ q->at[i].x + part * (to.x - q->at[i].x), q->at[i].y + part * (to.y - q->at[i].y) };
        }
    return to;
}

/* Its speed, shares of the picture per ms, mostly from the last three pictures: a hand that holds a long lens turns round several times a second.  0: too little to go by. */
static struct bird_point speed_of(const struct bird_path *q)
{
    double w = 0, t = 0, x = 0, y = 0, tt = 0, tx = 0, ty = 0, u = 1;

    for (int i = q->n - 1; i >= 0 && q->ms[q->n - 1] - q->ms[i] <= 250; i--, u *= PAST) {
        const double ms = -(double)(q->ms[q->n - 1] - q->ms[i]), a = q->at[i].x - q->now.x, b = q->at[i].y - q->now.y;

        w += u;
        t += u * ms;
        x += u * a;
        y += u * b;
        tt += u * ms * ms;
        tx += u * ms * a;
        ty += u * ms * b;
    }
    tt = w * tt - t * t;
    if (q->n < 3 || tt < 100 * w * w)          /* 10 ms of scatter in time at least */
        return (struct bird_point){ 0, 0 };
    return (struct bird_point){ (w * tx - t * x) / tt, (w * ty - t * y) / tt };
}

/* The bird has gone `way` since the last picture, as the image tracker saw it or as its speed foretold. */
static void went(struct bird_path *q, const struct bird *s, const struct view *v, struct bird_point way)
{
    if (!s->main || s->main != q->of) {
        q->of = s->main;
        q->n = 0;
        q->now = way = (struct bird_point){ 0, 0 };
    }
    q->step = way;
    q->now = (struct bird_point){ q->now.x + way.x, q->now.y + way.y };
    if (!s->main || !v->w || (q->n && q->seq[q->n - 1] == v->seq))
        return;
    if (q->n == BIRD_PATH)
        for (q->n = 0; q->n < BIRD_PATH - 1; q->n++) {
            q->seq[q->n] = q->seq[q->n + 1];
            q->ms[q->n] = q->ms[q->n + 1];
            q->at[q->n] = q->at[q->n + 1];
        }
    q->seq[q->n] = v->seq;
    q->ms[q->n] = v->ms;
    q->at[q->n++] = q->now;
}

/* It has gone further by this than its speed foretold. */
static void put_right(struct bird_path *q, struct bird_point by)
{
    q->step = (struct bird_point){ q->step.x + by.x, q->step.y + by.y };
    q->now = (struct bird_point){ q->now.x + by.x, q->now.y + by.y };
    if (q->n)
        q->at[q->n - 1] = q->now;
}

/* What was seen of the bird in another picture goes to where it is in this one; `by`: its way in between. */
static void bring(const struct bird *s, struct bird_hit *hit, int n, struct bird_point by)
{
    const struct bird_part *p = s->part + BIRD_BODY;
    const struct bird_box then = { (p->x - .8 * p->w) / 384 - by.x, (p->y - .8 * p->h) / 256 - by.y, (p->x + .8 * p->w) / 384 - by.x, (p->y + .8 * p->h) / 256 - by.y };

    for (int i = 0; i < n && s->main; i++)
        if (has(then, mid(hit[i].b), 0))
            hit[i].b = shifted(hit[i].b, by.x, by.y);
}

/* ---- the examiner ---- */

static void flush(uintptr_t at, uint32_t bytes)
{
    for (uint32_t n; bytes; at += n, bytes -= n) {
        n = bytes > 0x80000u ? 0x80000u : bytes;
        (void)m1_rom_civac((void *)at, n);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* The bytes of the picture lie behind the place of its planes, which hold 128 times as much; the memory is not cached. */
static void widen(uintptr_t mem, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 64) {
        uint8x16x4_t v = vld1q_u8_x4((const uint8_t *)(mem + n + i));
        int16_t *to = (int16_t *)mem + i;

        for (int j = 0; j < 4; j++, to += 16) {
            vst1q_s16(to, vreinterpretq_s16_u16(vshll_n_u8(vget_low_u8(v.val[j]), 7)));
            vst1q_s16(to + 8, vreinterpretq_s16_u16(vshll_n_u8(vget_high_u8(v.val[j]), 7)));
        }
    }
}

/* The largest of each 2 x 2 of what a part left behind, as the input of another. */
static void halve(uintptr_t mem, const struct bird_net_part *p)
{
    const int16_t *in = (const int16_t *)(mem + p->source);
    int16_t *out = (int16_t *)(mem + p->in);
    const unsigned w = p->in_row, size = p->in_plane;

    flush(mem + p->source, p->planes * size * 8u);
    for (unsigned c = 0; c < p->planes; c++)
        for (unsigned y = 0; y < size / w; y++)
            for (unsigned x = 0; x < w; x += 4) {
                const int16_t *q = in + c * size * 4u + y * w * 4u + x * 2u;
                int16x8_t v = vmaxq_s16(vld1q_s16(q), vld1q_s16(q + w * 2u));

                vst1_s16(out + c * size + y * w + x, vpmax_s16(vget_low_s16(v), vget_high_s16(v)));
            }
    flush(mem + p->in, p->planes * size * 2u);
}

/* The parts one after the other; 0: one of them failed. */
static int run(const struct bird_net *net, uintptr_t mem)
{
    const Z8M1U384ArmState *m = examiner();
    const uint32_t *file = (const uint32_t *)(uintptr_t)m->bundle_arm_va;
    const uint32_t dsp = z8_c2_hd_dsp_va(mem, (net->room + 63u) & ~63u);

    if (!dsp)
        return 0;
    for (int i = 0; i < net->parts; i++) {
        const struct bird_net_part *p = net->part + i;

        if (p->in != p->source)
            halve(mem, p);
        if (z8_xm6_c2_dispatch_neupro_registry(m->bundle_dsp_va + file[32 + 16 * i], dsp + p->in, dsp + p->out, p->in_row, p->in_plane, p->out_row, p->out_plane))
            return 0;
    }
    return 1;
}

/* What a score is worth: the tables of the stock decoder, by class and box. */
static int worth(int token, float v)
{
    const uint16_t *tokens = (const uint16_t *)(uintptr_t)0x41F87A44u;
    const float *curve = (const float *)(uintptr_t)0x41F87A74u;
    int low = 298, high = 1000;

    for (int i = 0; tokens[i] != token; i++, curve += 1000)
        if (i == 23)
            return 0;
    while (low < high) {
        int m = (low + high) / 2;

        if (curve[m] < v)
            low = m + 1;
        else
            high = m;
    }
    return low;
}

enum { FOUND = 32, BIRD_AND_WHOLE = 4, OBJECT = 4, CLASSES = 5 };          /* classes 0 and 4 both stand for a bird: 4 wins */
struct found { int cls, score; double x, y, w, h; };          /* px of the look */

static double share(double x) { return 1 / (1 + ex(-x)); }

/* The first 32 cells with something in them. */
static int cells(const struct bird_net *net, uintptr_t mem, struct found *f)
{
    static const uint8_t box[2][3][2] = { { { 7, 7 }, { 60, 60 } }, { { 80, 80 }, { 160, 140 }, { 200, 200 } } };
    int n = 0;

    for (int stage = 0; stage < 2; stage++) {
        const struct bird_net_out *o = stage ? &net->coarse : &net->fine;

        for (int a = 0; a < o->anchors; a++) {
            const int16_t *q = (const int16_t *)(mem + o->at) + a * o->step * o->plane;
            const double scale = o->scale;

            for (int i = 0; i < o->w * o->h; i++) {
                const int16_t *at = q + i / o->w * (int)o->row + i % o->w;
                struct found b = { 0, 0, 0, 0, 0, 0 };
                double thing = at[OBJECT * o->plane] * scale;

                if (thing < -2.1972245773362196)          /* a share of a tenth */
                    continue;
                thing = share(thing);
                for (int c = 0; c < 6; c++) {
                    double v = share(at[(CLASSES + c) * o->plane] * scale) * thing;
                    int score = v < .1f ? 0 : worth(c << 8 | stage << 4 | (2 * stage + a), (float)v);

                    if (score > b.score) {
                        b.score = score;
                        b.cls = c;
                    }
                }
                if (!b.score)
                    continue;
                b.x = (share(at[0] * scale) + i % o->w) / o->w * net->w;
                b.y = (share(at[o->plane] * scale) + i / o->w) / o->h * net->h;
                b.w = box[stage][a][0] * ex(min2(at[2 * o->plane] * scale, 20));
                b.h = box[stage][a][1] * ex(min2(at[3 * o->plane] * scale, 20));
                f[n++] = b;
                if (n == FOUND)
                    return n;
            }
        }
    }
    return n;
}

/* The hits of the examiner in px of its look, the best first; every thing once. */
int z8_bird_decode(const struct bird_net *net, uintptr_t mem, struct found *f)
{
    int n = cells(net, mem, f), kept = 0;

    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n && f[i].score; j++) {
            const struct found *a = f + i, *b = f + j;
            int both = a->cls + b->cls == BIRD_AND_WHOLE && a->cls * b->cls == 0;

            if (!b->score || (a->cls != b->cls && !both) || mag(a->x - b->x) >= .4 * (a->w + b->w) || mag(a->y - b->y) >= .4 * (a->h + b->h))
                continue;
            f[both ? (a->cls ? j : i) : b->score > a->score ? i : j].score = 0;
        }
    for (int i = 0; i < n; i++) {
        struct found b = f[i];
        int j = kept;

        if (!b.score)
            continue;
        for (; j > 0 && f[j - 1].score < b.score; j--)
            f[j] = f[j - 1];
        f[j] = b;
        kept++;
    }
    return imin(kept, BIRD_HITS);
}

/* A hit smaller than this in its look is noise, px by class. */
static int too_small(int cls, double size)
{
    static const uint8_t least[6] = { 4, 6, 1, 1, 4, 4 };

    return size < least[cls];
}

static struct bird_hit hit_of(int cls, int score, double x, double y, double w, double h)
{
    return (struct bird_hit){ .cls = cls, .out = -1, .score = score, .b = { x - w / 2, y - h / 2, x + w / 2, y + h / 2 } };
}

/* Where the head of a body points, by the coarse cells whose middle lies in its box, at least the one that holds its middle; 0: the examiner is not sure. */
static struct bird_point way_of(const struct bird_net *net, uintptr_t mem, const struct found *f)
{
    const struct bird_net_out *o = &net->coarse;
    const int16_t *q = (const int16_t *)(mem + o->at) + net->way * o->plane;
    const double s = (double)o->w / net->w;
    double sum[3] = { 0, 0, 0 }, l;

    for (int i = 0; net->way && i < o->w * o->h; i++) {
        const int x = i % o->w, y = i / o->w;

        if (mag(x + .5 - f->x * s) <= max2(f->w * s / 2, .5) && mag(y + .5 - f->y * s) <= max2(f->h * s / 2, .5))
            for (int j = 0; j < 3; j++)
                sum[j] += q[j * (int)o->plane + y * (int)o->row + x];
    }
    l = hyp(sum[0], sum[1]);
    return sum[2] > 0 && l > 0 ? (struct bird_point){ sum[0] / l, sum[1] / l } : (struct bird_point){ 0, 0 };
}

/* One look of the examiner: middle and width in shares of the picture; `seq`: the picture that it saw, a newer one than ours perhaps.  Below 0: no answer. */
static int examine(struct bird_work *t, const double *asked, struct bird_hit *hit, uint32_t *seq)
{
    const struct bird_net *net = &t->net;
    const uint32_t bytes = 3u * net->w * net->h;
    const int w = iclip((int)(asked[2] * 384 + .5), 12, 384), h = iclip((int)(asked[2] * 256 + .5), 8, 256);
    const int x = iclip((int)(asked[0] * 384 - w / 2. + .5), 0, 384 - w), y = iclip((int)(asked[1] * 256 - h / 2. + .5), 0, 256 - h);
    volatile z8_bhaf_state_t *st = z8_c2_hd_state();
    struct found f[FOUND];
    z8_bhc_result_t crop;
    uint64_t mem;
    int n, kept = 0;

    if (!st || !second_runs() || (t->paused && bird_ms() - t->paused < RETRY))
        return -1;
    t->paused = 0;
    if (z8_c2_hd_open(st, Z8_C2_MODEL_BIRD, BIRD_SUBJECT, &mem) < 0) {
        t->paused = bird_ms() | 1u;
        return -1;
    }
    if (!z8_c2_hd_crop(st, x, y, w, h, net->w, net->h, (uint8_t *)(uintptr_t)(mem + bytes), &crop))
        return -1;
    *seq = crop.tap_seq;
    widen(mem, bytes);
    flush(mem, 2u * bytes);
    if (!run(net, mem))
        return -1;
    flush(mem + net->fine.at, net->fine.channels * net->fine.plane * 2u);
    flush(mem + net->coarse.at, net->coarse.channels * net->coarse.plane * 2u);
    n = z8_bird_decode(net, mem, f);
    for (int i = 0; i < n; i++) {
        if (too_small(f[i].cls, max2(f[i].w, f[i].h)))
            continue;
        hit[kept] = hit_of(f[i].cls, f[i].score, (x + f[i].x / net->w * w) / 384, (y + f[i].y / net->h * h) / 256, f[i].w / net->w * w / 384, f[i].h / net->h * h / 256);
        if (f[i].cls == 0 || f[i].cls >= 4)
            hit[kept].way = way_of(net, mem, f + i);
        kept++;
    }
    return kept;
}

/* ---- the networks ---- */

enum { ROOM = 3335872 - 64 };          /* what the second accelerator has as work memory */

static int fits(const struct bird_net *q, const struct bird_net_out *o, int anchors)
{
    return o->anchors == anchors && o->step >= BIRD_NET_READ && o->step * anchors <= o->channels && o->w && o->h && o->row >= o->w && o->plane >= o->row * o->h
        && o->at % 2 == 0 && o->at < q->room && (uint64_t)o->channels * o->plane * 2u <= q->room - o->at && o->scale > 0;
}

/* The file of the examiner says how it is run and read, and which finder it belongs to. */
static int usable(const struct bird_net *q)
{
    if (q->tag != BIRD_NET_TAG || q->version != BIRD_NET_VERSION || q->finder != finder()->computed_crc32 || !q->parts || q->parts > BIRD_NET_PARTS
        || q->w < 128 || q->w > 640 || q->w % 32 || q->h < 128 || q->h > 480 || q->h % 32 || q->room > ROOM || q->room < 6u * q->w * q->h || !fits(q, &q->fine, 2) || !fits(q, &q->coarse, 3) || q->way + 3 > q->coarse.channels)
        return 0;
    for (int i = 0; i < q->parts; i++) {
        const struct bird_net_part *p = q->part + i;
        uint64_t in = (uint64_t)p->planes * p->in_plane * 2u;

        if (!p->in_row || p->in_row % 4 || p->in + in > q->room || p->source + (p->in == p->source ? in : in * 4u) > q->room || p->out >= q->room)
            return 0;
    }
    return 1;
}

/* Both networks are in place. */
static int ready(struct bird_work *t)
{
    volatile z8_bhaf_state_t *st = z8_c2_hd_state();
    const uint32_t *from;
    uint64_t mem;

    if (!st || finder()->state != Z8_AI_SLOT_COMMITTED || !second_runs() || (t->tried && bird_ms() - t->tried < RETRY))
        return 0;
    t->tried = bird_ms() | 1u;
    if (z8_c2_hd_open(st, Z8_C2_MODEL_BIRD, BIRD_SUBJECT, &mem) < 0)
        return 0;
    (void)z8_fp_bird_get_picture_room(OWN_W * OWN_H);
    from = (const uint32_t *)(uintptr_t)(examiner()->bundle_arm_va + 0x200u);
    for (unsigned i = 0; i < sizeof t->net / 4u; i++)
        ((uint32_t *)&t->net)[i] = from[i];
    return usable(&t->net);
}

/* The second accelerator gets the stock networks back for whoever comes next. */
static void give_back(void)
{
    volatile z8_bhaf_state_t *st = z8_c2_hd_state();

    if (st && second_runs() && examiner()->qdata_clobbered && ((Z8Core2LoaderExtTelem *)(uintptr_t)Z8_C2_EXT_TELEM_VA)->active_model == Z8_C2_MODEL_BIRD)
        z8_c2_hd_restore_slot29(st);
}

/* ---- a turn ---- */

static struct bird_box box_of(const struct bird_shown *p)
{
    return hit_of(0, 0, p->x / 384, p->y / 256, p->w / 384, p->h / 256).b;
}

#define FORESEE .5                      /* share of the speed by which the frame runs ahead: with all of it, it overshoots whenever the hand turns round */
enum { KEEP = 10, LINGER = 12, TURNED = 4 };          /* turns for which a part stays that no look shows, and the frame of a proven bird that was just lost; looks that make a left eye a right one */
#define TAKES .25                       /* what one look counts against the image tracker, for place and size ... */
#define TAKES_ALONE .6                  /* ... and against a mere forecast */
#define ASIDE .18                       /* lengths of the bird within which looks scatter: 0.05 each on the camera */

/* A part moves towards where this look has it.  Hands back by how much. */
static struct bird_point draw(struct bird_shown *q, const struct bird_part *p, double near, int followed, int k)
{
    const double x = p->x - q->x, y = p->y - q->y;
    double way = followed ? TAKES : TAKES_ALONE, size = mag(ln(max2(p->w * p->h, 1) / max2(q->w * q->h, 1))) < 1 ? TAKES : 1;

    if (!q->on)
        way = size = 1;
    else if (hyp(x, y) > near) {          /* somewhere else: at once when nothing followed it there, else when a second look says the same */
        way = !followed ? 1 : q->apart && hyp(x - q->ax, y - q->ay) <= near ? TAKES_ALONE : 0;
        q->apart = !(way > 0);
        q->ax = x;
        q->ay = y;
    } else
        q->apart = 0;
    if (way > 0) {
        q->w += size * (p->w - q->w);
        q->h += size * (p->h - q->h);
    }
    q->x += way * x;
    q->y += way * y;
    q->on = 1;
    q->score = (int)p->score;
    q->k = k;
    return (struct bird_point){ way * x / 384, way * y / 256 };
}

/* The middle of p lies on q, up to this share of its size off the middle. */
static int lies_on(const struct bird_shown *p, const struct bird_shown *q, double share)
{
    return mag(p->x - q->x) <= share * q->w && mag(p->y - q->y) <= share * q->h;
}

/* What the display and the focus get.  Every part goes along with the picture around it; the looks of the two networks scatter around the bird and draw it there by and by.  So neither the networks nor a wing that beats make the frame twitch.  `followed`: the image tracker saw the bird go. */
static void steady(struct bird_work *t, const struct bird *s, int followed, int k)
{
    struct bird_shown *q = t->shown, *eye;
    const struct bird_part *p = s->part + (s->part[BIRD_EYE_L].on ? BIRD_EYE_L : BIRD_EYE_R);
    double near;

    for (int i = 0; i < BIRD_PARTS; i++) {
        if (s->main != t->shown_of)
            q[i].on = q[i].apart = 0;
        q[i].x += t->path.step.x * 384;
        q[i].y += t->path.step.y * 256;
    }
    t->shown_of = s->main;
    near = max2(ASIDE * max2(s->part[BIRD_BODY].w, s->part[BIRD_BODY].h), 4);
    if (s->part[BIRD_BODY].on) {
        const int new = !q->on;
        const double off = hyp(s->part[BIRD_BODY].x - q->x, s->part[BIRD_BODY].y - q->y);
        struct bird_point by;

        followed &= off <= (q->apart ? near : 2 * near);          /* else what the picture was followed by is not the bird */
        by = draw(q, s->part + BIRD_BODY, near, followed, k);

        if (!followed && !new) {
            put_right(&t->path, by);
            for (int i = BIRD_HEAD; i < BIRD_PARTS; i++) {
                q[i].x += by.x * 384;
                q[i].y += by.y * 256;
            }
        }
    } else
        q->on = 0;
    if (s->part[BIRD_HEAD].on)
        draw(q + BIRD_HEAD, s->part + BIRD_HEAD, near, 1, k);
    if (p->on) {          /* the two networks do not always agree which eye it is */
        const int side = p - s->part;

        t->turned = q[t->side].on && side != t->side ? t->turned + 1 : 0;
        if (!q[t->side].on || t->turned >= TURNED) {
            if (side != t->side) {
                q[side] = q[t->side];
                q[t->side].on = 0;
            }
            t->side = side;
            t->turned = 0;
        }
        draw(q + t->side, p, near, 1, k);
    }
    eye = q + t->side;
    for (struct bird_shown *i = q + BIRD_HEAD; i < q + BIRD_PARTS; i++)
        if (k - i->k > KEEP || !lies_on(i, q, .6) || (i > q + BIRD_HEAD && (i != eye || (q[BIRD_HEAD].on && !lies_on(i, q + BIRD_HEAD, 1)))))
            i->on = i->apart = 0;
}

/* How far one goes at this speed, 1/65536 px of 384 x 256 per ms. */
static void foresee(struct bird_target *q, struct bird_point way, double size)
{
    q->vx = q->vy = 0;
    if (hyp(way.x * 384, way.y * 256) * 100 > .05 * size) {          /* else it stands still */
        q->vx = (int)(FORESEE * way.x * 384 * 65536);
        q->vy = (int)(FORESEE * way.y * 256 * 65536);
    }
}

/* What the focus and the display go by until the next turn. */
static void tell(struct bird_memory *m, int k, const struct view *v)
{
    struct bird_work *t = &m->work;
    const struct bird_shown *p = t->shown;
    const volatile struct bird_lens_state *lens = &m->lens;
    struct bird *s = &m->rules;
    struct bird_target q = { .run = t->run, .beat = bird_ms(), .area = t->area, .k = k + 1, .ms = v->ms };

    if (s->main) {
        if (bird_proven(s))
            t->sure = k;
        foresee(&q, speed_of(&t->path), max2(p->w, p->h));
    }
    if (s->main && bird_in_area(s, box_of(p + (p[BIRD_HEAD].on && !bird_in_area(s, box_of(p + BIRD_BODY)) ? BIRD_HEAD : BIRD_BODY)))) {
        int eye = p[BIRD_EYE_L].on && (!p[BIRD_EYE_R].on || p[BIRD_EYE_L].score > p[BIRD_EYE_R].score) ? BIRD_EYE_L : BIRD_EYE_R;

        q.kind = BIRD_HELD;
        q.id = q.shown = s->main;
        q.sighted = bird_sighted(s, k + 1);
        q.body = box_of(p + BIRD_BODY);
        q.aim = box_of(p + (p[eye].on ? eye : p[BIRD_HEAD].on ? BIRD_HEAD : BIRD_BODY));
    } else if (!s->main && s->held && t->area == AREA_AUTO && bird_trial(s, k + 1, FPS, lens->run == t->run && lens->rest)) {
        q.kind = BIRD_TRIED;
        q.id = (int)s->out[0];
        q.body = q.aim = (struct bird_box){ s->out[1], s->out[2], s->out[3], s->out[4] };
    }
    if (!s->main && s->held && t->shown_of && t->sure >= 0 && k - t->sure <= LINGER)          /* a proven bird is mostly found again at once */
        q.shown = t->shown_of;
    for (int i = 0; i < BIRD_PARTS && q.shown; i++) {
        q.part[i].on = p[i].on;
        q.part[i].score = p[i].score;
        q.part[i].x = (int16_t)(p[i].x + .5);
        q.part[i].y = (int16_t)(p[i].y + .5);
        q.part[i].w = (int16_t)max2(p[i].w + .5, 1);
        q.part[i].h = (int16_t)max2(p[i].h + .5, 1);
    }
    bird_put(&m->target, &q, sizeof q);
}

/* The image tracker has seen where the bird is now: display and focus need not wait until the networks have looked too, which takes most of a turn. */
static void tell_place(struct bird_memory *m, const struct view *v, struct bird_point way)
{
    struct bird_path path = m->work.path;
    struct bird_target q = m->target;

    if (!q.shown || q.shown != (uint32_t)m->rules.main)
        return;
    went(&path, &m->rules, v, way);
    foresee(&q, speed_of(&path), imax(q.part[BIRD_BODY].w, q.part[BIRD_BODY].h));
    q.beat = bird_ms();
    q.ms = v->ms;
    q.body = shifted(q.body, way.x, way.y);
    q.aim = shifted(q.aim, way.x, way.y);
    for (int i = 0; i < BIRD_PARTS; i++) {
        const struct bird_shown *p = m->work.shown + i;

        q.part[i].x = (int16_t)(p->x + way.x * 384 + .5);
        q.part[i].y = (int16_t)(p->y + way.y * 256 + .5);
    }
    bird_put(&m->target, &q, sizeof q);
}

/* The next look of the finder. */
static void ask_finder(struct bird_memory *m)
{
    struct bird *s = &m->rules;
    struct bird_wanted q;

    bird_window(s);
    q.x = (int)(s->out[0] * 384 + .5);
    q.y = (int)(s->out[1] * 256 + .5);
    q.scale = (int)(1024 / s->out[2] + .5);
    bird_put(&m->wanted, &q, sizeof q);
}

static void start(struct bird_memory *m, uint32_t area)
{
    struct bird_work *t = &m->work;

    t->area = area;
    t->run = t->run + 1u ? t->run + 1u : 1u;
    t->number = m->looks.number;
    t->used = t->seq = 0;
    t->k = 0;
    BIRD_PICTURES->part.k = BIRD_PICTURES->whole.k = t->sure = -1;
    t->path.of = t->path.n = t->shown_of = t->turned = 0;
    t->side = BIRD_EYE_R;
    bird_start(&m->rules, &t->net, area == AREA_AUTO ? BIRD_AUTO : area == AREA_WIDE_S || area == AREA_WIDE_L ? BIRD_WIDE : BIRD_3D, EVERY);
    bird_sight_start(&BIRD_PICTURES->sight);
}

/* The hits of the finder as the rules want them. */
static int hits_of(const struct bird_looks *l, struct bird_hit *hit)
{
    int n = 0;

    for (unsigned i = 0; i < l->n; i++) {
        const struct bird_look_hit *q = l->hit + i;

        if (!too_small(q->cls, imax(q->w, q->h) * 1024. / (double)l->scale))
            hit[n++] = hit_of(q->cls, q->score, q->x / 384., q->y / 256., q->w / 384., q->h / 256.);
    }
    return n;
}

/* A turn with the look `l` of the finder, or, without one, a turn between two looks. */
static void turn(struct bird_memory *m, const struct bird_looks *l, struct view *v)
{
    struct bird_work *t = &m->work;
    struct bird *s = &m->rules;
    struct bird_sight *g = &BIRD_PICTURES->sight;
    struct bird_hit hit[BIRD_HITS];
    struct bird_point to = { 0, 0 }, way = { 0, 0 }, now;
    const int k = t->k;
    const uint32_t before = t->path.n ? t->path.ms[t->path.n - 1] : 0;
    uint32_t seq;
    double fit;
    int n, ask, went_on = 0;

    if (l && l->held != (uint32_t)s->held) {          /* AF-ON: a proven bird that is seen stays, whoever lets go or presses again.  Else what was found before the first press counts, nothing more */
        if (!bird_stays(s) && (s->held || t->used)) {
            bird_again(s);
            t->run++;
            BIRD_PICTURES->part.k = BIRD_PICTURES->whole.k = t->sure = -1;
        }
        t->used = 1;
        s->held = (int)l->held;
    }
    if (v->w && (l || s->obj >= 0))
        keep_picture(v);
    if (s->held && s->main && bird_ask_glide(s, k)) {
        const struct bird_point at = { s->out[1], s->out[2] };

        fit = find_asked(&BIRD_PICTURES->part, v, s->out, 0, &to);
        went_on = bird_glide(s, k, to, fit);
        way = (struct bird_point){ to.x - at.x, to.y - at.y };
        if (went_on)
            tell_place(m, v, way);
    }
    if (!went_on && t->path.of == s->main) {          /* it goes on as before */
        const double ms = min2(v->ms - before, 120);

        now = speed_of(&t->path);
        way = (struct bird_point){ now.x * ms, now.y * ms };
    }
    now = (struct bird_point){ t->path.now.x + way.x, t->path.now.y + way.y };
    if (l) {
        const struct bird_view win = { l->x / 393216., l->y / 262144., l->scale / 1024. };
        struct bird_point then, since = { now.x - t->gone.x, now.y - t->gone.y };
        struct bird_box track;
        int moved = v->y && v->seq != t->seq, tracked = went_on && s->obj >= 0, jerk = 0;

        if (!tracked && t->path.of == s->main && follow(s, t, v, &since)) {          /* a jerk of the hand: too far for the part, not for the body.  Then the part is where the body has gone */
            now = (struct bird_point){ t->gone.x + since.x, t->gone.y + since.y };
            way = (struct bird_point){ now.x - t->path.now.x, now.y - t->path.now.y };
            tracked = went_on = jerk = 1;
            if (s->main && bird_ask_glide(s, k) && (int)s->out[0] == k - 1) {
                fit = find_asked(&BIRD_PICTURES->part, v, s->out, &way, &to);
                bird_glide(s, k, to, fit);
            }
        }
        if (tracked)
            track = shifted(s->pool[s->obj].b, since.x, since.y);
        then = gone_by(&t->path, l->picture, v->seq, now);
        if (moved) {
            grey(v, g);
            moved = bird_picture(g);
        }
        n = hits_of(l, hit);
        if (t->path.of == s->main && (int32_t)(l->picture - v->seq) < 0)
            bring(s, hit, n, (struct bird_point){ now.x - then.x, now.y - then.y });
        bird_step(s, moved ? g : 0, win, hit, n, tracked ? &track : 0);
        fit = bird_ask(s, k) ? find_asked(&BIRD_PICTURES->part, v, s->out, jerk && (int)s->out[0] == k - 1 ? &way : 0, &to) : 0;
        bird_parts(s, k, to, fit);
        ask = bird_aim(s, k);
    } else
        ask = bird_between(s, k);
    seq = v->seq;
    if (ask && (n = examine(t, s->out, hit, &seq)) >= 0) {
        if (seq != v->seq && t->path.of == s->main && t->path.n && v->seq != t->path.seq[t->path.n - 1]) {
            const double part = -(double)(seq - v->seq) / (v->seq - t->path.seq[t->path.n - 1]);

            bring(s, hit, n, (struct bird_point){ part * way.x, part * way.y });
        }
        bird_answer(s, hit, n, k);
    }
    if (l)
        ask_finder(m);
    went(&t->path, s, v, way);
    if (s->main)
        steady(t, s, went_on, k);
    keep_patches(s, t, v, went_on, k);
    tell(m, k, v);
    t->k = k + 1;
}

uint32_t z8_bird_af_turn(void)
{
    struct bird_memory *m = BIRD;
    struct bird_work *t = &m->work;
    const uint32_t now = bird_ms(), epoch = *(const volatile uint32_t *)Z8_NF_STANDBY_EPOCH_VA;
    struct bird_asked a = { .area = 0 };
    struct bird_looks l;
    struct view v = { 0, 0, 0, now, 0 };
    uint32_t took;
    int look, ours;

    if (!z8_bird_af_on()) {
        t->on = 0;
        give_back();
        return 0;
    }
    if (!t->on || t->epoch != epoch || finder()->state != Z8_AI_SLOT_COMMITTED) {
        t->on = 0;
        m->target.beat = now - BIRD_NONE_MS;
        if (!ready(t))
            return REST;
        t->on = 1;
        t->epoch = epoch;
        t->area = 0;
    }
    (void)bird_get(&a, &m->asked, sizeof a);
    ours = a.area == AREA_AUTO || a.area == AREA_3D || a.area == AREA_TRACKING || a.area == AREA_WIDE_S || a.area == AREA_WIDE_L;
    if (!ours || a.area != (int)t->area) {
        if (ours)
            start(m, (uint32_t)a.area);
        else
            t->area = 0;
        m->rules.main = 0;
        t->sure = -1;
        tell(m, 0, &v);
        if (!ours)
            return REST;
        ask_finder(m);
    }
    m->rules.point = a.area == AREA_AUTO ? (struct bird_point){ .5, .5 } : (struct bird_point){ (a.x + .25) / 383, (a.y + .25) / 255 };
    m->rules.cells = a.area == AREA_WIDE_S ? (struct bird_point){ 3, 3 } : a.area == AREA_WIDE_L ? (struct bird_point){ 9, 5 } : (struct bird_point){ 0, 0 };
    m->target.beat = now;

    look = t->k % EVERY == 0;
    if (look && (!bird_get(&l, &m->looks, sizeof l) || l.number == t->number))
        return WAIT;
    if (!look_up(&v))
        v.w = 0;
    if (!look && v.seq == t->seq && now - t->done < 2 * TURN)
        return WAIT;          /* the same picture as in the last turn */
    turn(m, look ? &l : 0, &v);
    if (look)
        t->number = l.number;
    t->seq = v.seq;
    t->done = bird_ms();
    took = t->done - now;
    return took + WAIT < TURN ? TURN - took : WAIT;
}
