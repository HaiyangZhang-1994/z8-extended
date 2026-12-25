/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Birds: the turns of the worker on CPU 1, and the examiner's task on CPU 2.
 *
 * Every turn takes the bird along with the picture.  Fifteen times a second it
 * also has a look of the finder (main path).  The examiner (second accelerator) works
 * at the same time: a turn takes the answer to the look before and asks for
 * the next one, and waits for neither.  What a network says is about an
 * earlier picture, so it is brought to where the bird is now.
 * The pictures come from the live view.  Without a picture, or without an
 * answer of the examiner, the rules go on with what they know.
 */
#include "z8_bird_af.h"
#include "bird_link.h"
#include "rules/bird_inside.h"
#include "m1/z8_m1_u384_arm64.h"
#include "z8_ai_hub_abi.h"
#include "z8_c2_hd.h"
#include "z8_hd_crop.h"
#include "z8_xm6_c2_probe.h"
#include <arm_neon.h>

#ifndef BIRD_TURN
#define BIRD_TURN 16                    /* ms from turn to turn at least: one for every picture of a live view of 60 a second */
#endif
enum { TURN = BIRD_TURN, LOOK = 58, WAIT = 2, REST = 100, RETRY = 2000 };          /* ms; LOOK: from one look of the finder to the next, which come 30 times a second */
enum { AREA_WIDE_S = 3, AREA_WIDE_L = 4, AREA_3D = 5, AREA_AUTO = 6, AREA_TRACKING = 11, AREA_C1 = 12, AREA_C2 = 13 };          /* AF areas of the firmware */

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
enum { OWN_W = BIRD_OWN_W, OWN_H = BIRD_OWN_H, STRIP = 48 };          /* px of the copy, and rows that are copied at once */

/* Allocate one combined 64B-aligned cached heap buffer for picture plane + bird_memory + bird_pictures and publish its pointer in the fixed DRAM anchor. */
static struct bird_memory *bird_ensure_mem(void)
{
    struct bird_memory *m = bird_mem();

    if (m)
        return m;
#ifdef Z8_BIRD_AF_HOST_TEST
    return m;
#else
    {
        uint8_t *base = z8_fp_bird_get_picture_room(BIRD_HEAP_TOTAL_BYTES);
        const int whole = base != 0;
        struct bird_pictures *pics;
        volatile struct bird_anchor *a = bird_anchor();

        if (!base)
            base = z8_fp_bird_get_picture_room(BIRD_HEAP_LEAST_BYTES);
        if (!base)
            return (struct bird_memory *)0;
        m = (struct bird_memory *)(base + BIRD_HEAP_MEM_OFF);
        pics = (struct bird_pictures *)(base + BIRD_HEAP_PIC_OFF);
        for (uint64_t *p = (uint64_t *)m; p < (uint64_t *)((uint8_t *)m + BIRD_HEAP_MEM_SIZE); p++)
            *p = 0;
        for (uint64_t *p = (uint64_t *)pics; p < (uint64_t *)((uint8_t *)pics + BIRD_HEAP_PIC_SIZE); p++)
            *p = 0;
        m->work.planes = whole ? 2 : 1;
        m->exam.task = whole ? 0 : -1;
        __atomic_store_n(&a->mem_ptr, (uint64_t)(uintptr_t)m, __ATOMIC_RELEASE);
        __atomic_store_n(&a->magic, BIRD_ANCHOR_MAGIC, __ATOMIC_RELEASE);
        return m;
    }
#endif
}

/* The newest picture. */
static int look_up(struct view *v)
{
    v->y = 0;
    v->ms = bird_ms();
    return z8_fp_bird_snapshot_l0(&v->seq, &v->w, &v->h, 0, 0, 0);
}

static uint8_t *room_of(struct bird_memory *m, int i) { return (uint8_t *)m - BIRD_HEAP_MEM_OFF + (i ? BIRD_HEAP_OLDER_OFF : BIRD_HEAP_PLANE_OFF); }

/* Takes it along, in place of the older one of the two that we have.  A turn lasts longer than the camera leaves a picture alone, and all that a turn does has to see the same one.  A newer picture ends a copy; the next copy then has all the time until the one after it. */
static void keep_picture(struct bird_memory *m, struct view *v)
{
    struct bird_work *t = &m->work;
    const int to = t->planes > 1 && !t->newest;
    uint8_t *room = room_of(m, to), *colour = z8_fp_bird_get_strip_scratch();
    uint32_t hold;

    t->kept[to] = 0;
    for (int i = 0; colour && i < 3; i++) {
        int at = 0;

        if (i && !look_up(v))
            continue;
        while (at < OWN_H && z8_fp_bird_copy_strip_nv12_hd(v->seq, 0, 0, (int)v->w, (int)v->h, OWN_W, OWN_H, at, STRIP, room + at * OWN_W, colour, &hold))
            at += STRIP;
        if (at >= OWN_H) {
            v->y = room;
            t->kept[to] = v->seq;
            t->took[to] = v->ms;
            t->newest = to;
            return;
        }
    }
}

static struct bird_plane plane(const struct view *v)
{
    return (struct bird_plane){ .y = v->y, .w = OWN_W, .h = OWN_H, .stride = OWN_W, .sx = OWN_W, .sy = OWN_H };
}

#define DETAIL .5                       /* how much the greys of a patch have to change from one to the next, across and down.  They are whole numbers, and rounding alone, a variance of 1/12, leaves a fainter patch a fit below FIT at its own place, in any light */
#define FIT .7                          /* how well it has to fit */
#define GRASP .3                        /* lengths of the bird that the patch around its head takes in at least: a head at the edge of a wing alone slides along it */
enum { LASTS = 150 };                   /* ms that a patch lasts without a network that sees the bird, and the frame without the patch: three looks of the examiner */
enum { LOST, FOLLOWED, RECKONED };

/*
 * For so many ms the bird keeps its speed in the picture: of an eagle that beats
 * its wings, in two recordings of a Z8, the speed is worth 70 to 110 ms, and
 * after 130 ms the last place foretells better than it.  A bird that glides
 * keeps it for longer; the next look, 50 ms on, says so.
 */
#define KEEPS 90.0

/* The way of the bird within `ms`, while its speed fades. */
static struct bird_point way_in(const struct bird_cut *c, double ms)
{
    const double n = KEEPS * (1 - ex(-ms / KEEPS));

    return (struct bird_point){ c->speed.x * n, c->speed.y * n };
}

/* The image tracker takes the part that a network has just seen, the eye, else the head, else the body.  Never what it has followed itself: once it has slid to the ground it would keep to that.  A patch without detail, or with stripes alone, fits everywhere along them.  `by`: from where the rules have the bird to where it is in this picture. */
static void cut_out(struct bird_pictures *pics, const struct bird *s, const struct view *v, struct bird_point by)
{
    const struct bird_part *p = s->part + BIRD_EYE_L, *big, *bird = s->part + BIRD_BODY;
    struct bird_cut *c = &pics->part;
    struct bird_patch *patch = &pics->patch;
    struct bird_plane q = plane(v);
    int across = 0, down = 0;

    while (p > bird && !p->on)
        p--;
    big = s->part[BIRD_HEAD].on ? s->part + BIRD_HEAD : p;
    c->at = (struct bird_point){ p->x / 384 + by.x, p->y / 256 + by.y };
    c->gone = (struct bird_point){ 0, 0 };
    bird_patch_cut(patch, &q, c->at, max2(max2(big->w, GRASP * bird->w) / 384, max2(big->h, GRASP * bird->h) / 256 / 1.5));
    for (int i = 0; i < PATCH * PATCH; i++) {
        c->t[i] = patch->t[i];
        across += i % PATCH ? __builtin_abs(patch->t[i] - patch->t[i - 1]) : 0;
        down += i >= PATCH ? __builtin_abs(patch->t[i] - patch->t[i - PATCH]) : 0;
    }
    c->half = patch->half;
    c->ms = c->was = v->ms;
    c->on = imin(across, down) > DETAIL * PATCH * PATCH;
}

/* How far the frame has to go for this picture.  A bird that is not found, behind a twig or because it has turned, flies on: for a moment the frame does too. */
static int follow(struct bird_pictures *pics, const struct view *v, struct bird_point *way)
{
    struct bird_cut *c = &pics->part;
    struct bird_patch *patch = &pics->patch;
    struct bird_plane p = plane(v);
    const double ms = max2((int32_t)(v->ms - c->was), 1), new = 1 - ex(-ms / KEEPS);
    const struct bird_point on = way_in(c, ms);
    struct bird_point to = { c->at.x + on.x, c->at.y + on.y }, seen;
    int found = 0;

    if (v->y && c->on && v->ms - c->ms <= LASTS) {
        for (int i = 0; i < PATCH * PATCH; i++)
            patch->t[i] = c->t[i];
        patch->half = c->half;
        found = bird_patch_find(patch, &p, c->at, on, &seen) >= FIT;
    }
    if (found)
        to = seen;
    else if (ms > LASTS)
        return LOST;
    *way = (struct bird_point){ to.x - c->at.x - c->gone.x, to.y - c->at.y - c->gone.y };
    if (!found) {
        c->gone = on;
        return RECKONED;
    }
    c->speed.x += new * ((to.x - c->at.x) / ms - c->speed.x);
    c->speed.y += new * ((to.y - c->at.y) / ms - c->speed.y);
    c->at = to;
    c->gone = (struct bird_point){ 0, 0 };
    c->was = v->ms;
    return FOLLOWED;
}

/* ---- the way of the bird ---- */

/* The bird has gone `way` since the last picture; one in which it was lost begins a new path. */
static void went(struct bird_path *q, int bird, const struct view *v, int how, struct bird_point way)
{
    struct bird_point at = { 0, 0 };

    if (how == LOST || bird != q->of)
        q->n = 0;
    q->of = bird;
    if (!v->w)
        return;
    if (q->n)
        at = (struct bird_point){ q->at[q->n - 1].x + way.x, q->at[q->n - 1].y + way.y };
    if (q->n == BIRD_PATH)
        for (q->n = 0; q->n < BIRD_PATH - 1; q->n++) {
            q->seq[q->n] = q->seq[q->n + 1];
            q->ms[q->n] = q->ms[q->n + 1];
            q->at[q->n] = q->at[q->n + 1];
        }
    q->seq[q->n] = v->seq;
    q->ms[q->n] = v->ms;
    q->at[q->n++] = at;
}

/* The way of the bird since `then`, as far back as it was followed: `when` is the count of the pictures or their time. */
static struct bird_point since(const struct bird_path *q, const uint32_t *when, uint32_t then)
{
    struct bird_point now, at;
    int i = q->n - 1;

    if (i < 0)
        return (struct bird_point){ 0, 0 };
    now = at = q->at[i];
    for (; i >= 0; i--) {
        const double part = i + 1 < q->n && (int32_t)(then - when[i]) > 0 && when[i + 1] != when[i] ? min2((double)(then - when[i]) / (when[i + 1] - when[i]), 1) : 0;

        at = (struct bird_point){ q->at[i].x + part * (at.x - q->at[i].x), q->at[i].y + part * (at.y - q->at[i].y) };
        if ((int32_t)(then - when[i]) >= 0)
            break;
    }
    return (struct bird_point){ now.x - at.x, now.y - at.y };
}

/* What the finder saw of the bird in an earlier picture goes to where it is in this one. */
static void bring(const struct bird *s, struct bird_hit *hit, int n, struct bird_point by)
{
    const struct bird_part *p = s->part + BIRD_BODY;
    const struct bird_box then = { (p->x - .8 * p->w) / 384 - by.x, (p->y - .8 * p->h) / 256 - by.y, (p->x + .8 * p->w) / 384 - by.x, (p->y + .8 * p->h) / 256 - by.y };

    for (int i = 0; i < n && s->main; i++)
        if (has(then, mid(hit[i].b), 0))
            hit[i].b = shifted(hit[i].b, by.x, by.y);
}

/*
 * A network has seen the bird in picture `seq`, and nothing has followed it
 * since: it has just taken the lock, or was out of sight.  The patch comes from
 * the one of our pictures that is nearest to that one, where the bird was then,
 * and is looked for in the newest.  A patch of the new picture at the old place
 * would hold the ground that the bird has left.  Between that look and our
 * pictures a new bird goes on as fast as it went from look to look.  LOST and
 * RECKONED: not found, and the next turn looks for the same patch again.
 */
static int catch_up(struct bird_memory *m, const struct view *v, uint32_t seq, struct bird_point *way)
{
    struct bird_work *t = &m->work;
    struct bird_pictures *pics = bird_pics(m);
    struct bird_cut *c = &pics->part;
    const int new = m->rules.main != t->path.of;
    const struct bird_point fast = bird_speed(&m->rules);
    struct bird_point speed = c->speed, by;
    struct view then = *v;
    int at = t->newest, how;

    c->on = 0;
    if (new)
        c->speed = c->gone = speed = (struct bird_point){ 0, 0 };
    if (!v->y)
        return LOST;
    if (t->kept[!at] && __builtin_abs((int32_t)(seq - t->kept[!at])) < __builtin_abs((int32_t)(seq - t->kept[at])))
        at = !at;
    then.y = room_of(m, at);
    then.seq = t->kept[at];
    then.ms = t->took[at];
    by = since(&t->path, t->path.seq, then.seq);
    by = (struct bird_point){ -by.x, -by.y };
    if (new) {
        const double looks = t->apart ? clip((double)(int32_t)(then.seq - seq) / t->apart, -1, 1) : 0, turn = t->apart ? min2((double)(v->seq - then.seq) / t->apart, 1) : 0;

        by = (struct bird_point){ fast.x * looks, fast.y * looks };
        if (v->ms != then.ms)
            speed = (struct bird_point){ fast.x * turn / (v->ms - then.ms), fast.y * turn / (v->ms - then.ms) };
    }
    cut_out(pics, &m->rules, &then, by);
    c->ms = v->ms;
    c->speed = speed;
    *way = by;
    how = c->on ? FOLLOWED : RECKONED;
    went(&t->path, m->rules.main, &then, LOST, by);
    if (at != t->newest) {
        c->gone = (struct bird_point){ -by.x, -by.y };
        how = follow(pics, v, way);
        went(&t->path, m->rules.main, v, how, (struct bird_point){ way->x - by.x, way->y - by.y });
    }
    return how;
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

static int ours(void) { return examiner()->active && ((Z8Core2LoaderExtTelem *)(uintptr_t)Z8_C2_EXT_TELEM_VA)->active_model == Z8_C2_MODEL_BIRD; }          /* the second accelerator has the network of the birds */
static int busy(const struct bird_exam *e) { return __atomic_load_n(&e->state, __ATOMIC_ACQUIRE) == EXAM_ASKED; }

/* Asks for a look: middle and width in shares of the picture.  The picture is cut here, for two tasks must not copy from the live view at the same time. */
static void ask_examiner(struct bird_memory *m, const double *asked)
{
    struct bird_work *t = &m->work;
    struct bird_exam *e = &m->exam;
    const struct bird_net *net = &t->net;
    volatile z8_bhaf_state_t *st = z8_c2_hd_state();
    z8_bhc_result_t crop;

    if (!st || !second_runs() || (t->paused && bird_ms() - t->paused < RETRY))
        return;
    t->paused = 0;
    if (z8_c2_hd_open(st, Z8_C2_MODEL_BIRD, BIRD_SUBJECT, &e->mem) < 0) {
        t->paused = bird_ms() | 1u;
        return;
    }
    e->w = iclip((int)(asked[2] * 384 + .5), 12, 384);
    e->h = iclip((int)(asked[2] * 256 + .5), 8, 256);
    e->x = iclip((int)(asked[0] * 384 - e->w / 2. + .5), 0, 384 - e->w);
    e->y = iclip((int)(asked[1] * 256 - e->h / 2. + .5), 0, 256 - e->h);
    if (!z8_c2_hd_crop(st, e->x, e->y, e->w, e->h, net->w, net->h, (uint8_t *)(uintptr_t)(e->mem + 3u * net->w * net->h), &crop))
        return;
    e->picture = crop.tap_seq;
    __atomic_store_n(&e->state, EXAM_ASKED, __ATOMIC_RELEASE);
    if (e->task < 0)
        z8_bird_af_exam();
}

/* The answer to the last look, once.  Below 0: there is none, or not yet. */
static int answer(struct bird_exam *e, struct bird_hit *hit)
{
    int n;

    if (__atomic_load_n(&e->state, __ATOMIC_ACQUIRE) != EXAM_DONE)
        return -1;
    n = e->n;
    for (int i = 0; i < n; i++)
        hit[i] = e->hit[i];
    __atomic_store_n(&e->state, EXAM_FREE, __ATOMIC_RELEASE);
    return n;
}

/* How far out of focus the examiner sees what lies in a box, px of its look: the disk of the lens in lengths of the bird, the mean of the coarse cells on it.  0: the network does not say. */
static double blur_of(const struct bird_net *net, uintptr_t mem, const struct found *b)
{
    const struct bird_net_out *o = &net->coarse;
    const unsigned at = net->way + 3u;
    const int16_t *q = (const int16_t *)(mem + o->at) + at * o->plane;
    const double sx = (double)o->w / net->w, sy = (double)o->h / net->h;
    const int x0 = iclip((int)((b->x - b->w / 2) * sx), 0, o->w - 1), x1 = iclip((int)((b->x + b->w / 2) * sx), x0, o->w - 1), y0 = iclip((int)((b->y - b->h / 2) * sy), 0, o->h - 1), y1 = iclip((int)((b->y + b->h / 2) * sy), y0, o->h - 1);
    double v = 0;

    if (at >= o->channels)
        return 0;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++)
            v += q[y * (int)o->row + x];
    return v * o->scale / ((x1 - x0 + 1) * (y1 - y0 + 1));
}

/* The network looks.  Below 0: no answer. */
static int examine(const struct bird_net *net, const struct bird_exam *e, struct bird_hit *hit)
{
    const uint32_t bytes = 3u * net->w * net->h;
    const uint64_t mem = e->mem;
    const int x = e->x, y = e->y, w = e->w, h = e->h;
    struct found f[FOUND];
    int n, kept = 0;

    if (!second_runs() || !ours())
        return -1;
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
        hit[kept].blur = blur_of(net, mem, f + i);
        kept++;
    }
    return kept;
}

/* The work of the examiner's task: the look that the worker has asked for, if there is one. */
int z8_bird_af_exam(void)
{
    struct bird_memory *m = bird_mem();

    if (!m || !busy(&m->exam))
        return 0;
    m->exam.n = examine(&m->work.net, &m->exam, m->exam.hit);
    __atomic_store_n(&m->exam.state, EXAM_DONE, __ATOMIC_RELEASE);
    return 1;
}

/* C 3.11: how a task is made, and what makes one. */
struct task { uint32_t attributes, reserved; uintptr_t context, entry; uint32_t priority, reserved2; uint64_t stack_bytes; uintptr_t stack; uint32_t processor, affinity; };
_Static_assert(sizeof(struct task) == 56u && __builtin_offsetof(struct task, processor) == 48u, "task record of C 3.11");
#define ROM_CRE_TSK ((int32_t (*)(const struct task *))(uintptr_t)0x40185064u)
#define ROM_STA_TSK ((int32_t (*)(int32_t))(uintptr_t)0x401855E0u)
#define ROM_DLY_TSK ((int32_t (*)(uint32_t))(uintptr_t)0x40187B00u)

static void examiner_task(void *context)
{
    (void)context;
    for (;;) {
        const int worked = z8_bird_af_exam();
        const struct bird_memory *m = bird_mem();

        (void)ROM_DLY_TSK(worked ? 1u : m && *(const volatile uint32_t *)&m->work.on ? WAIT : REST);
    }
}

/* On the third processor, with the priority of the worker.  Without it the worker does its work, one after the other. */
static void make_task(struct bird_memory *m)
{
    const struct task q = {
        .entry = (uintptr_t)examiner_task, .priority = 30, .stack_bytes = BIRD_HEAP_STACK_SIZE,
        .stack = (uintptr_t)m - BIRD_HEAP_MEM_OFF + BIRD_HEAP_STACK_OFF, .processor = 3, .affinity = 4,
    };
    const int32_t id = ROM_CRE_TSK(&q);

    m->exam.task = id > 0 && !ROM_STA_TSK(id) ? id : -1;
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

/* ---- the AF area ---- */

static int custom(int area) { return area == AREA_C1 || area == AREA_C2; }
static int wide(int area) { return area == AREA_WIDE_S || area == AREA_WIDE_L || custom(area); }

/* Birds are ours in this area.  A custom one without a size is none. */
static int ours_in(const struct bird_asked *a)
{
    return a->area == AREA_AUTO || a->area == AREA_3D || a->area == AREA_TRACKING || (wide(a->area) && (!custom(a->area) || (a->w > 0 && a->h > 0)));
}

/* The size of a wide area in phase cells; the photographer sets that of C1 and C2. */
static struct bird_point cells_of(const struct bird_asked *a)
{
    if (custom(a->area))
        return (struct bird_point){ a->w * 21.5 / 256, a->h * 21.5 / 288 };
    return a->area == AREA_WIDE_S ? (struct bird_point){ 3, 3 } : a->area == AREA_WIDE_L ? (struct bird_point){ 9, 5 } : (struct bird_point){ 0, 0 };
}

/* ---- a turn ---- */

static struct bird_box box_of(const struct bird_shown *p)
{
    return hit_of(0, 0, p->x / 384, p->y / 256, p->w / 384, p->h / 256).b;
}

/*
 * The frame.  The image tracker carries every part from picture to picture;
 * the looks of the networks say where it is, and scatter.
 */
#define CALM_MS 200.0                   /* the looks of so many ms count together.  Shorter than a bird holds its head still between two turns (0.3 s and more, an estimate), longer than two looks (0.1 s on the camera), else there is no mean */
#define SURE_MS 100                     /* a look comes every 45 to 60 ms on the camera: one may miss the part, after two in a row nobody knows where it is */
enum { TOLD = 30 };                     /* the last looks by which the networks are known: their share is right to a tenth then, and the bird about as large as now */

/*
 * A part moves towards where a look has just seen it, and hands back by how
 * much, px.  What the look counts follows from the last looks themselves (Trigg
 * and Leach 1967): as long as they lie on all sides of the frame they scatter,
 * and each counts little; once they lie on one side the frame is off, and they
 * count in full.  So the scatter is that of this part of this bird, whatever
 * its size, the lens and the light.  It is known from the looks before this
 * one: a single look elsewhere counts as scatter, the next one there brings
 * the frame over.  The first looks at a part count as a mean.
 * Where the image tracker has not followed the bird nothing speaks for the
 * frame: the nearer the look comes to half of the part, the more it counts, and
 * from there on the frame is not on the part and it counts in full.
 */
static struct bird_point draw(struct bird_shown *q, const struct bird_part *p, int followed, uint32_t ms)
{
    const double e[4] = { p->x - q->x, p->y - q->y, (p->w - q->w) / 2, (p->h - q->h) / 2 }, pace = 1 - ex(-(double)(ms - q->ms) / CALM_MS);
    double way = 1. / (q->saw + 1), one = 0, all = 0;

    for (int i = 0; i < 4; i++) {
        all += q->lean[i] * q->lean[i];
        q->lean[i] = q->on ? q->lean[i] + pace * (e[i] - q->lean[i]) : 0;
        one += e[i] * e[i];
    }
    if (q->apart > 0)
        way = max2(way, min2(root(all) / q->apart, 1));
    if (!followed)
        way = max2(way, min2(hyp(e[0], e[1]) / (max2(q->w, q->h) / 2), 1));
    if (q->on)
        q->apart += max2(pace, 1 / q->saw) * (root(one) - q->apart);
    else {
        way = 1;
        q->open = 0;          /* what missed a part that was gone was right */
    }
    q->x += way * e[0];
    q->y += way * e[1];
    q->w += way * 2 * e[2];
    q->h += way * 2 * e[3];
    q->on = 1;
    q->score = (int)p->score;
    q->in = (1 - way) * mag(e[0]) <= q->w / 2 && (1 - way) * mag(e[1]) <= q->h / 2;
    q->ms = ms;
    q->saw++;
    q->not += q->open;
    q->open = 0;
    if (q->saw + q->not > TOLD) {
        q->saw /= 2;
        q->not /= 2;
    }
    return (struct bird_point){ way * e[0], way * e[1] };
}

/*
 * A look shows the bird and not its head.  Has something covered the head for
 * good, or has the look missed it?  How often looks miss it on this bird is
 * known, and so is how likely the bird has turned it away since it was seen
 * last.  Misses come in runs, behind a wing or in a blur, so the second one says
 * less than is reckoned here; and a head that is given up by mistake moves frame
 * and lens there and back.  So 1 only when a turn is ten times as likely as a
 * miss, an estimate.  A head that is seen in two looks of three or more could go
 * after 0.15 to 0.2 s, and stays until nothing can cover it any longer, COVERED_MS;
 * one that is seen in every other goes after 0.3 s; one that is seen in every
 * third, on a small bird far away, after 0.4 s.
 */
static int gone(struct bird_shown *q, uint32_t ms)
{
    q->open++;
    return 10 * ex(q->open * ln((q->not + 1) / (q->saw + q->not + 2))) < (ms - q->ms) / TURNS_MS;
}

/* The part that decides frame and focus: the eye, else the head, else the body. */
static int decides(const struct bird_work *t) { return t->shown[t->side].on ? t->side : t->shown[BIRD_HEAD].on ? BIRD_HEAD : BIRD_BODY; }

/* Until when, ms, that part counts as being in its box: a look has just shown it there, or the image tracker has found it again since and no look has missed it, nor the head that carries it.  A box that lags behind the bird does not count. */
static uint32_t sure(struct bird_work *t, int followed, uint32_t ms)
{
    const struct bird_shown *q = t->shown + decides(t), *head = t->shown + BIRD_HEAD;

    if (q->in && (q->ms == ms || (followed && !q->open && (q < head || !head->open))))
        t->sure = ms;
    return t->sure + SURE_MS;
}

/*
 * What the display and the focus get.  Every part goes along with the bird, and
 * the looks that see it draw it to its place.  p: what the last look of this
 * turn that saw the bird has shown, or 0.  Whether the bird has turned its head,
 * and whether it shows an eye, is for find_head() to say.  A look that shows no
 * head, behind a wing or a twig, says nothing about the eye: that stays with the
 * head for as long as something can cover it, and so does the focus, but nobody
 * calls it in focus.
 */
static void steady(struct bird_work *t, const struct bird *s, const struct bird_part *p, int followed, struct bird_point way, uint32_t ms)
{
    struct bird_shown *q = t->shown;

    if (s->main != t->shown_of)
        clear(q, sizeof t->shown);
    t->shown_of = s->main;
    for (int i = 0; i < BIRD_PARTS; i++) {
        q[i].x += way.x * 384;
        q[i].y += way.y * 256;
    }
    if (!s->main)
        return;
    if (!p && !q->on)
        p = s->part;
    if (p) {
        const int was = q->on, eye = p[BIRD_EYE_L].on ? BIRD_EYE_L : p[BIRD_EYE_R].on ? BIRD_EYE_R : 0;
        const struct bird_thing *o = s->pool + s->obj;
        const struct bird_point on = draw(q, p, followed, ms);

        if (eye && eye != t->side) {          /* the two networks do not always agree which eye it is */
            q[eye] = q[t->side];
            q[t->side].on = 0;
            t->side = eye;
        }
        for (int i = BIRD_HEAD; i < BIRD_PARTS && was && !followed; i++) {
            q[i].x += on.x;
            q[i].y += on.y;
        }
        if (o->turned == s->ms)
            q[BIRD_HEAD].on = q[t->side].on = 0;
        if (p[BIRD_HEAD].on) {
            draw(q + BIRD_HEAD, p + BIRD_HEAD, followed, ms);
            if (eye)
                draw(q + eye, p + eye, followed, ms);
            else if (q[t->side].on) {
                q[t->side].open++;
                q[t->side].on = o->eye_on && has(box_of(q + BIRD_HEAD), mid(box_of(q + t->side)), 0);
            }
        } else if (q[BIRD_HEAD].on)
            q[BIRD_HEAD].on = !gone(q + BIRD_HEAD, ms) || ms - q[BIRD_HEAD].ms <= COVERED_MS;
    }
    for (int i = BIRD_HEAD; i < BIRD_PARTS; i++)
        q[i].on &= q[BIRD_HEAD].on && mag(q[i].x - q->x) <= .5 * q->w && mag(q[i].y - q->y) <= .5 * q->h;
}

/* The distances that come in now were read some pictures ago: where the bird was then. */
static void remember(struct bird_target *q, const struct bird_path *path)
{
    for (int i = 0; i < BIRD_PAST; i++)
        q->past[i] = since(path, path->ms, q->ms - (uint32_t)(i + 1) * BIRD_PAST_MS);
}

/* What the focus and the display go by until the next turn. */
static void tell(struct bird_memory *m, int k, const struct view *v)
{
    struct bird_work *t = &m->work;
    const struct bird_shown *p = t->shown;
    const volatile struct bird_lens_state *lens = &m->lens;
    struct bird *s = &m->rules;
    struct bird_target q = { .run = t->run, .beat = bird_ms(), .area = t->area, .k = k + 1, .ms = v->ms };

    if (s->main && bird_in_area(s, box_of(p + (p[BIRD_HEAD].on && !bird_in_area(s, box_of(p + BIRD_BODY)) ? BIRD_HEAD : BIRD_BODY)))) {
        q.kind = BIRD_HELD;
        q.id = s->main;
        q.shown = bird_in_sight(s) ? s->main : 0;          /* no frame where nothing is seen; the focus waits */
        q.blur = (int32_t)(1000 * bird_blur(s));
        q.body = box_of(p + BIRD_BODY);
        q.by = imin(decides(t), BIRD_EYE_R);
        q.aim = box_of(p + decides(t));
        q.till = sure(t, 0, q.ms);
        remember(&q, &t->path);
    } else if (!s->main && s->held && (t->area == AREA_AUTO || wide((int)t->area)) && !(lens->run == t->run && lens->rest) && bird_trial(s, (int)q.beat, 1000)) {          /* not while the focus waits for a bird that was just lost */
        q.kind = BIRD_TRIED;
        q.id = (int)s->out[0];
        q.body = q.aim = (struct bird_box){ s->out[1], s->out[2], s->out[3], s->out[4] };
    }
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

/* Where the bird is now: display and focus need not wait for the rest of the turn. */
static void tell_place(struct bird_memory *m, const struct view *v, int followed, struct bird_point way)
{
    struct bird_target q = m->target;

    if (!q.shown || q.shown != (uint32_t)m->rules.main)
        return;
    q.beat = bird_ms();
    q.ms = v->ms;
    q.body = shifted(q.body, way.x, way.y);
    q.aim = shifted(q.aim, way.x, way.y);
    q.till = sure(&m->work, followed, v->ms);
    remember(&q, &m->work.path);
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
    t->used = t->seq = t->heard = 0;
    t->k = t->due = 0;
    t->looked = bird_ms() - LOOK;
    bird_pics(m)->part.on = 0;
    t->path.of = t->path.n = t->shown_of = 0;
    t->side = BIRD_EYE_R;
    bird_start(&m->rules, &t->net, area == AREA_AUTO ? BIRD_AUTO : wide((int)area) ? BIRD_WIDE : BIRD_3D, 2);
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

/* What the examiner says about its last look; its hits lie where the bird was then.  0, or the picture in which it saw the bird. */
static uint32_t hear_examiner(struct bird_memory *m, uint32_t ms)
{
    struct bird_hit hit[BIRD_HITS];
    const uint32_t seq = m->exam.picture;
    const int n = answer(&m->exam, hit);

    if (n < 0)
        return 0;
    bring(&m->rules, hit, n, since(&m->work.path, m->work.path.seq, seq));
    return bird_answer(&m->rules, hit, n, ms) ? seq : 0;
}

/* The same for a look of the finder. */
static uint32_t hear_finder(struct bird_memory *m, const struct bird_looks *l, uint32_t ms)
{
    const struct bird_view win = { l->x / 393216., l->y / 262144., l->scale / 1024. };
    struct bird_hit hit[BIRD_HITS];
    const int n = hits_of(l, hit);

    m->work.apart = m->work.heard ? l->picture - m->work.heard : 0;
    m->work.heard = l->picture;
    bring(&m->rules, hit, n, since(&m->work.path, m->work.path.seq, l->picture));
    return bird_step(&m->rules, win, hit, n, ms) ? l->picture : 0;
}

/* A turn with the look `l` of the finder, or, without one, a turn between two looks. */
static void turn(struct bird_memory *m, const struct bird_looks *l, struct view *v)
{
    struct bird_work *t = &m->work;
    struct bird *s = &m->rules;
    struct bird_pictures *pics = bird_pics(m);
    struct bird_point way = { 0, 0 };
    struct bird_part said[BIRD_PARTS];
    const int k = t->k;
    int was, first, how, followed, along, looked = 0, spoke = 0;

    if (l && l->held != (uint32_t)s->held) {          /* AF-ON: a proven bird that is seen stays, whoever lets go or presses again.  Else what was found before the first press counts, nothing more */
        if (!bird_stays(s) && (s->held || t->used)) {
            bird_again(s);
            t->run++;
            pics->part.on = 0;
        }
        t->used = 1;
        s->held = (int)l->held;
    }
    was = s->main;
    first = !was;          /* without a bird the examiner speaks first: it has seen the candidates of the look before this one */
    if (v->w && (l || s->main || s->ncand))
        keep_picture(m, v);
    how = s->main ? follow(pics, v, &way) : LOST;
    along = followed = how == FOLLOWED;
    bird_goes(s, followed, way);
    went(&t->path, s->main, v, how, way);
    if (how != LOST)
        tell_place(m, v, followed, way);
    for (int i = 0; i < 2; i++) {
        const int by_examiner = i != first;
        const uint32_t seq = by_examiner ? hear_examiner(m, v->ms) : l ? hear_finder(m, l, v->ms) : 0;
        struct bird_point on = { 0, 0 };

        if (!seq)
            continue;
        if (along && s->main == was)
            looked |= by_examiner;
        else {
            was = s->main;
            along = catch_up(m, v, seq, &on) == FOLLOWED;
            bird_goes(s, along, on);
        }
        spoke = 1;
        for (int j = 0; j < BIRD_PARTS; j++)          /* a silent look after this one says nothing about its parts */
            said[j] = s->part[j];
    }
    steady(t, s, spoke ? said : 0, followed, way, v->ms);
    if (looked && s->main && s->main == was)          /* the examiner is the better judge of the place: what the finder saw is the second choice */
        cut_out(pics, s, v, (struct bird_point){ 0, 0 });
    tell(m, k, v);
    if (l) {
        ask_finder(m);
        t->looked = v->ms;
        t->due = 1;
    }
    if (__atomic_load_n(&m->exam.state, __ATOMIC_ACQUIRE) == EXAM_FREE) {          /* last, for it takes a while, and the display has its frame by now */
        if ((t->due && bird_aim(s)) || bird_between(s))
            ask_examiner(m, s->out);
        t->due = 0;
    }
    t->k = k + 1;
}

uint32_t z8_bird_af_turn(void)
{
    struct bird_memory *m = bird_mem();
    struct bird_work *t;
    const uint32_t now = bird_ms(), epoch = *(const volatile uint32_t *)Z8_NF_STANDBY_EPOCH_VA;
    struct bird_asked a = { .area = 0 };
    struct bird_looks l;
    struct view v = { 0, 0, 0, now, 0 };
    uint32_t took;
    int look, here;

    if (!z8_bird_af_on()) {
        if (m)
            m->work.on = 0;
        if (m && busy(&m->exam))
            return WAIT;          /* the second accelerator still works for us */
        give_back();
        return 0;
    }
    if (!m) {
        if (finder()->state != Z8_AI_SLOT_COMMITTED || !second_runs())
            return REST;
        m = bird_ensure_mem();
        if (!m)
            return REST;
    }
    if (!m->exam.task)
        make_task(m);
    t = &m->work;
    if (!t->on || t->epoch != epoch || finder()->state != Z8_AI_SLOT_COMMITTED) {
        t->on = 0;
        m->target.beat = now - BIRD_NONE_MS;
        if (busy(&m->exam))
            return WAIT;
        if (!ready(t))
            return REST;
        t->on = 1;
        t->epoch = epoch;
        t->area = 0;
    }
    (void)bird_get(&a, &m->asked, sizeof a);
    here = ours_in(&a);
    if (!here || a.area != (int)t->area) {
        if (here)
            start(m, (uint32_t)a.area);
        else
            t->area = 0;
        m->rules.main = 0;
        tell(m, 0, &v);
        if (!here)
            return REST;
        ask_finder(m);
    }
    m->rules.point = a.area == AREA_AUTO ? (struct bird_point){ .5, .5 } : (struct bird_point){ (a.x + .25) / 383, (a.y + .25) / 255 };
    m->rules.cells = cells_of(&a);
    m->target.beat = now;

    look = now - t->looked >= LOOK && bird_get(&l, &m->looks, sizeof l) && l.number != t->number;
    if (!look_up(&v))
        v.w = 0;
    if (!look && v.seq == t->seq && now - t->done < LOOK)
        return WAIT;          /* the same picture as in the last turn */
    turn(m, look ? &l : 0, &v);
    if (look)
        t->number = l.number;
    t->seq = v.seq;
    t->done = bird_ms();
    took = t->done - now;
    return took + WAIT < TURN ? TURN - took : WAIT;
}

/* ---- the order to the lens (called from z8_bird_lens on the RTOS focus task) ---- */

typedef uint64_t (*lens_stock_call)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
#define LENS_STOCK(at) ((lens_stock_call)(uintptr_t)(at))

static inline int32_t lens_word(uintptr_t at) { return *(const volatile int32_t *)at; }
static inline int64_t lens_wide(uintptr_t at) { return *(const volatile int64_t *)at; }
static inline int lens_half(uintptr_t at) { return *(const volatile int16_t *)at; }
static inline int lens_byte(uintptr_t at) { return *(const volatile uint8_t *)at; }
static inline int lens_in_dram(uintptr_t at) { return (at >= 0xA00000000u && at < 0xA80000000u) || (at >= 0xE00000000u && at < 0xE80000000u); }

/* The stock routine 0x40E0F660 takes an order when the byte at 0xB00 is set.  It chooses its formula by the speed at 0xB04, and leads a slow order by one more picture with the finer speed at 0xB08; ours is for now already. */
enum { LENS_STATES = 0x19F0, LENS_ORDER = 0xB00, LENS_SPEED = 0xB04, LENS_DRIFT = 0xB08, LENS_PLACE = 0x1900, LENS_NEW_PRESS = 200 };
#define LENS_STATE_AT 0xA037DBF50u
#define LENS_BLIND 500                  /* ms without a distance after which the stock firmware goes on */
#define LENS_ZOOMED 50                  /* the focal length has changed by a part of so many: what was measured before says nothing any more */
#define LENS_FORGIVE 3000               /* ms that the focus waits where it was when the bird is lost, and no longer than it was right */
#define LENS_FLIES 30                   /* m/s, or mm per ms: no bird flies away faster */
#define LENS_ANYWHERE 1e12
#define LENS_KNOWN 200                  /* ms in focus after which the bird is known */
#define LENS_BLURRED 100                /* 1/1000 of its length: true of 1 % of the birds in focus, of half of those with a disk of .15 to .25 and of 78 % of those with more */

/* The box as it lies on the 29 x 17 cells of the full sensor: the rules know those, and a smaller part of the sensor has its own. */
static struct bird_box lens_on_cells(struct bird_box b)
{
    const volatile int32_t *q = (const volatile int32_t *)(((uintptr_t (*)(void))(uintptr_t)0x40E20E70)() + 0x1CFC);          /* middle cell and the one after it, 1/256 of 1/4096 of the picture */
    double x = q[0] / 1048576., y = q[1] / 1048576., w = q[2] / 1048576. - x, h = q[3] / 1048576. - y;
    const double W = 256 / 8256., H = 288 / 5504.;

    if (w < .01 || w > .1 || h < .02 || h > .2)
        return b;
    return (struct bird_box){ .5 + (b.x0 - x) / w * W, .5 + (b.y0 - y) / h * H, .5 + (b.x1 - x) / w * W, .5 + (b.y1 - y) / h * H };
}

/* What the photographer has set.  Custom setting a3: how long the focus waits when something comes between, 1 quick to 5 delayed, and whether the subject moves erratically.  The limiter: that of the menu and the switch on the lens. */
enum { LENS_SET = 0x1188, SET_LIMITED = 0x2C, SET_WAIT = 0x48, SET_ERRATIC = 0x4C, SET_LIMITER = 0x128, SET_NEAR = 0x12C, SET_FAR = 0x130, SET_HAS_NEAR = 0x134, SET_HAS_FAR = 0x135, LENS_SWITCH = 0x48, LENS_SWITCHED = 0xC0, LENS_FAR = 0xC4, LENS_NEAR = 0xC8 };
static const short WAITS[5] = { 200, 300, 500, 700, 1000 };          /* ms, as the stock firmware has them */

/* The camera state that the order is made from. */
enum { LENS_NUMBER = 0x4E, LENS_FOCAL = 0x58, LENS_LOWEST = 0x70, LENS_HIGHEST = 0x78, LENS_FACTORS = 0x19C, LENS_ONE_TO_ONE = 256000, LENS_LEAST = 1000, LENS_TRIM = 0x11F8 };

static double lens_um_of(uintptr_t camera, double steps) { return steps * 256 * LENS_ONE_TO_ONE / lens_word(camera + LENS_FACTORS + 8); }

/* Steps x 256 for a way in um x 256, as the stock firmware reckons them. */
static double lens_steps_of(uintptr_t camera, double um)
{
    int32_t mm = (int32_t)(um / 1000), out = 0;

    if (mm && (int)LENS_STOCK(0x40DB76B0)(camera + LENS_FACTORS, (uint32_t)mm, (uintptr_t)&out, 0, 0, 0, 0, 0) == 1)
        return out * (um / 1000 / mm);
    return um * lens_word(camera + LENS_FACTORS + 8) / LENS_ONE_TO_ONE;
}

/* The zero of the exposure, um x 256: where the phase cells read a sharp picture at this aperture.  The stock firmware adds it, and the fine tuning at LENS_TRIM, to the phase of a cell (0x40E15E58). */
static int32_t lens_shift(uintptr_t me)
{
    uintptr_t table = (uintptr_t)LENS_STOCK(0x40DB2A1C)(0, 0, 0, 0, 0, 0, 0, 0);

    return lens_in_dram(table) ? lens_half(table + 0x20) * lens_word(me + 0x10) / 256 : 0;
}

/*
 * The zero that the stock firmware has put into cell i of its map, um x 256.
 * 0x40DF2E18 writes phase + zero of the cell + fine tuning: a zero for the
 * place in the picture, which makes the cells comparable among each other and
 * is not that of the exposure.  0x40E047A8 takes it off again before it uses
 * a cell, and so do we.  Each cell has an entry in one of two tables, whose
 * addresses stand at the head of `me`; a flag says in which.
 */
enum { MAP_FLAGS = 0, MAP_FIRST = 8, MAP_DENSE = 16, IS_DENSE = 8, NO_ENTRY = 0xFFFF, ENTRY = 0x3BC, ENTRY_ZERO = 0x50 };
#define LENS_MAP_AT 0xA037D9720u          /* where the flags and both lists of entries are */

static int32_t lens_cell_zero(uintptr_t me, uintptr_t flags, uintptr_t first, uintptr_t dense, int i)
{
    const int other = lens_byte(flags + (unsigned)i) & IS_DENSE;
    const int entry = *(const volatile uint16_t *)((other ? dense : first) + 2u * (unsigned)i);

    return entry == NO_ENTRY ? BIRD_INVALID : lens_word((uintptr_t)lens_wide(me + (other ? 8 : 0)) + (unsigned)entry * (uintptr_t)ENTRY + ENTRY_ZERO);
}

/*
 * How large a bird that comes into focus at `x`, um x 256 on the scale of the
 * rules, is on the sensor against its size in the hand: the way of the lens from
 * there to its far end over the focal length.  That end lies a little beyond the
 * infinite, so the bird counts as nearer and larger than it is.  0: the lens
 * does not tell.
 */
static double lens_magnifies(uintptr_t camera, const struct bird_lens_place *p, double x)
{
    const int32_t low = lens_word(camera + LENS_LOWEST), f = lens_word(camera + LENS_FOCAL);

    return low < lens_word(camera + LENS_HIGHEST) && f > 0 ? max2((p->um + lens_um_of(camera, p->steps - low) - x) / (2560 * (double)f), 0) : 0;
}

/* What the lens says to the rules: its f-number, and the magnification of what is at `x`; 1, more than any has, where that is not known. */
static void lens_says(struct bird_focus *q, uintptr_t camera, const struct bird_lens_place *p, double x)
{
    const double m = lens_magnifies(camera, p, x);

    bird_lens(q, *(const volatile uint16_t *)(camera + LENS_NUMBER) / 256., m > 0 ? m : 1);
}

/* The farthest place that a bird at `x` can have reached after `ms`, um x 256 on the scale of the rules: at the magnification m it is f / m away. */
static double lens_reach(uintptr_t camera, const struct bird_lens_place *p, double x, int32_t ms)
{
    const double f = lens_word(camera + LENS_FOCAL) / 100., m = lens_magnifies(camera, p, x);          /* mm */

    return m > 0 ? x + 256000 * f * (m - m / (1 + m * LENS_FLIES * ms / f)) : LENS_ANYWHERE;
}

/* The ends of the way of the lens, steps, with what the limiter leaves of it: as 0x40E0F0D8 cuts the order. */
static void lens_ends(uintptr_t camera, int32_t *low, int32_t *high)
{
    const uintptr_t set = camera + LENS_SET;
    const int menu = lens_byte(set + SET_LIMITER);
    int32_t far = BIRD_INVALID, near = BIRD_INVALID;          /* no such end */

    *low = lens_word(camera + LENS_LOWEST);
    *high = lens_word(camera + LENS_HIGHEST);
    if (lens_word(set + SET_LIMITED) != 1 || (!menu && !lens_half(camera + LENS_SWITCH)))
        return;
    if (lens_word(camera + LENS_SWITCHED) == 1) {
        far = lens_word(camera + LENS_FAR);
        near = lens_word(camera + LENS_NEAR);
    } else if (menu) {
        if (lens_byte(set + SET_HAS_FAR))
            far = lens_word(set + SET_FAR);
        if (lens_byte(set + SET_HAS_NEAR))
            near = lens_word(set + SET_NEAR);
    }
    if (far != BIRD_INVALID)
        *low = imax(*low, far);
    if (near != BIRD_INVALID)
        *high = imin(*high, near);
}

/* How far the bird has gone since `ms`. */
static struct bird_point gone_since(const struct bird_target *t, uint32_t ms)
{
    const double steps = clip((double)(int32_t)(t->ms - ms) / BIRD_PAST_MS, 0, BIRD_PAST);
    const int i = (int)steps;
    const struct bird_point a = i ? t->past[i - 1] : (struct bird_point){ 0, 0 }, b = i < BIRD_PAST ? t->past[i] : a;

    return (struct bird_point){ a.x + (steps - i) * (b.x - a.x), a.y + (steps - i) * (b.y - a.y) };
}

/* The distance that counts, um x 256 on the scale of the rules, read at `ms`; `zero`: where on it a cell lies that reads its own zero; v: the distance of the stock firmware on the same scale. */
static int lens_distance(struct bird_memory *m, struct bird_lens_state *s, const struct bird_target *t, uintptr_t me, int32_t v, int32_t zero, uint32_t ms)
{
    const volatile int32_t *d = (const volatile int32_t *)(uintptr_t)lens_wide(0xA037D9710);
    const volatile uint8_t *q = (const volatile uint8_t *)(uintptr_t)lens_wide(0xA037D9718);
    const uintptr_t flags = (uintptr_t)lens_wide(LENS_MAP_AT + MAP_FLAGS), first = (uintptr_t)lens_wide(LENS_MAP_AT + MAP_FIRST), dense = (uintptr_t)lens_wide(LENS_MAP_AT + MAP_DENSE);
    const struct bird_point way = gone_since(t, ms);
    const struct bird_box body = lens_on_cells(shifted(t->body, -way.x, -way.y)), aim = lens_on_cells(shifted(t->aim, -way.x, -way.y));
    unsigned char rank[CELLS];
    int cell[CELLS];

    if (t->kind == BIRD_FREE)
        return s->rest ? BIRD_INVALID : v;
    if (!lens_in_dram((uintptr_t)d) || !lens_in_dram((uintptr_t)q) || !lens_in_dram(flags) || !lens_in_dram(first) || !lens_in_dram(dense) || !lens_in_dram((uintptr_t)lens_wide(me)) || !lens_in_dram((uintptr_t)lens_wide(me + 8)))
        return v;
    for (int i = 0; i < CELLS; i++) {
        const int32_t own = d[i] == BIRD_INVALID ? BIRD_INVALID : lens_cell_zero(me, flags, first, dense, i);

        cell[i] = own == BIRD_INVALID ? BIRD_INVALID : d[i] - own + zero;
        rank[i] = q[i];
    }
    return bird_read(&m->focus, ms, t->kind == BIRD_TRIED ? -t->id : t->id, t->by, &body, &aim, cell, rank, t->kind == BIRD_TRIED ? BIRD_INVALID : v);
}

int z8_bird_lens_order(struct bird_memory *m, uintptr_t in, uintptr_t me)
{
    if (!m)
        return -1;
    struct bird_lens_state *s = &m->lens;
    struct bird_target *t = &s->target;
    struct bird_focus *q = &m->focus;
    struct bird_lens_place *p = &m->place;
    uintptr_t at = LENS_STATE_AT + (lens_word(in + 0x18) & 0xFF) * (uintptr_t)LENS_STATES, camera = (uintptr_t)lens_wide(in);
    int32_t now = lens_word(me + 0x24), steps = lens_word(me + 0x20), v = lens_word(me + 0x18), lens, zero, d, tried, stands, anew, goal, low, high, held, same, known;
    double to[2], forecast, speed, way, most = LENS_ANYWHERE;

    bird_get(t, &m->target, sizeof *t);          /* else that of the last reading */
    if (!t->area || !lens_in_dram(camera) || lens_word(camera + LENS_FACTORS + 8) < LENS_LEAST)
        return -1;
    anew = s->run != t->run || (uint32_t)(now - s->t) > LENS_NEW_PRESS || mag(lens_word(camera + LENS_FOCAL) - p->focal) * LENS_ZOOMED > p->focal;          /* AF-ON has just been pressed, or the lens zooms */
    if (anew) {
        p->focal = lens_word(camera + LENS_FOCAL);
        p->um = -lens_um_of(camera, steps);
        p->ours = p->blind = p->focused = 0;
    } else
        p->um -= lens_um_of(camera, steps - p->steps);
    p->steps = steps;
    lens = (int32_t)p->um;
    zero = lens + lens_shift(me);
    v = lens_word(me + 0x14) || v == BIRD_INVALID ? BIRD_INVALID : v + zero + lens_word(camera + LENS_TRIM);          /* a phase alone; the cells of the map hold the fine tuning already */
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
    if (s->fresh)
        bird_follow_start(q);
    lens_says(q, camera, p, q->started ? q->is.x * 256 : BIRD_INVALID);
    d = lens_distance(m, s, t, me, v, zero, (uint32_t)now);
    if (!q->started)
        lens_says(q, camera, p, d);
    held = t->kind == BIRD_HELD;
    same = t->id == s->of;
    if (held && !same) {
        s->of = t->id;
        s->since = now;
        q->side = 0;
    }
    if (held && t->blur < LENS_BLURRED && !s->lost && now - s->had < imin(LENS_FORGIVE, imin(s->good, s->had - s->since)))          /* this bird was in focus a moment ago: what lies farther than it can fly is the ground behind it.  For as long as it had been in focus, and not when it looks blurred there, for that may have been something else */
        most = lens_reach(camera, p, q->is.x * 256, now - s->had);
    if (q->side && now - q->left >= LENS_FORGIVE)
        q->side = 0;
    if (q->side)          /* back to where it was */
        most = max2(most, lens_reach(camera, p, q->from * 256, now - (int32_t)q->left));
    known = held && !s->lost && now - s->had < LENS_FORGIVE && s->good > LENS_KNOWN;
    bird_follow_as(q, known ? WAITS[iclip(lens_byte(camera + LENS_SET + SET_WAIT), 0, 4)] : 0, !lens_byte(camera + LENS_SET + SET_ERRATIC));
    s->fresh = 0;
    bird_follow(q, now, forecast, d, most, to);          /* against the last order, not the lens: that is still on its way there, and to stop it where it was measured would turn it back */
    s->z = to[0];
    s->v = to[1];
    s->t = now;
    if (held && d != BIRD_INVALID && q->started && !q->doubts && mag(q->is.x * 256 - lens) <= q->sharp * 256) {
        s->good = !s->lost && now - s->had < LENS_BLIND ? s->good + now - s->had : 0;
        s->had = now;
        s->lost = 0;
    }
    *(volatile uint32_t *)&s->rest = !held && !s->lost && now - s->had < imin(LENS_FORGIVE, s->good);

    /* No distance where it counts, and none that was right a moment ago: far out of focus.  The stock firmware goes on, which can search, and the next distance counts at once. */
    p->blind = d != BIRD_INVALID || (!s->lost && now - s->had < LENS_FORGIVE) ? 0 : p->blind ? p->blind : now | 1;
    if (p->blind && (!p->ours || now - p->blind >= LENS_BLIND)) {
        p->ours = 0;
        s->fresh = 1;
        s->z = lens;
        s->v = 0;
    } else
        p->ours = 1;
    speed = -lens_steps_of(camera, s->v);
    way = -lens_steps_of(camera, s->z - lens) / 256;
    goal = steps + (int32_t)(way + (way > 0 ? .5 : -.5));
    p->focused = held && (int32_t)(t->till - now) >= 0 && p->ours && !p->blind && t->blur < LENS_BLURRED && bird_in_focus(q, now, lens / 256., same && p->focused);          /* two witnesses: the readings, which cannot tell the bird from the ground that it stands before, and the examiner, who sees the bird itself */
    stands = p->focused && mag(s->z - lens) <= q->still * 256;          /* and the lens is where the bird is: an order that is carried out says nothing yet */
    lens_ends(camera, &low, &high);
    if (low < high && (goal < low || goal > high)) {
        goal = iclip(goal, low, high);
        speed = 0;
        s->z = lens - lens_um_of(camera, goal - steps);
        s->v = 0;
    }
    if (!p->ours)
        return -1;
    *(volatile uint8_t *)(at + LENS_ORDER) = 1;
    *(volatile int32_t *)(at + LENS_SPEED) = (int32_t)speed;
    *(volatile int32_t *)(at + LENS_DRIFT) = 0;
    ((volatile int32_t *)(at + LENS_PLACE))[0] = 0;
    ((volatile int32_t *)(at + LENS_PLACE))[1] = (int32_t)speed;
    ((volatile int32_t *)(at + LENS_PLACE))[2] = goal;
    ((volatile int32_t *)(at + LENS_PLACE))[3] = now;
    *(volatile uint8_t *)(in + 0x20) = !stands;
    return t->kind == BIRD_FREE && !s->rest ? -1 : p->focused;          /* without a bird the readings are those of the stock firmware, and so is the answer */
}
