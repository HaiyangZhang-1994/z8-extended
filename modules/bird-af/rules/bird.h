/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Birds on the Z8: recognition with two networks, and the focus on the bird.
 *
 * The finder is the network of the camera; it looks at the whole picture or at
 * a part of it.  The examiner runs on the second accelerator and looks at an
 * enlarged crop.  What both say is collected as evidence (log-odds) for each
 * thing in the picture; the one that gathers enough takes the lock.
 *
 * Every picture:
 *   bird_patch_find -> bird_goes            the image tracker takes the bird along
 * Whenever a network has something to say, or nothing to do:
 *   finder -> bird_step
 *   examiner -> bird_answer
 *   bird_aim, else bird_between             the next look of the examiner
 *   bird_window, bird_trial                 what the finder and the focus do next
 * One reading of the phase cells:
 *   bird_read -> bird_follow
 *
 * Without an answer of the examiner the lock, the head and the focus go on
 * with what is known.
 *
 * All memory belongs to the caller: zeroed once, then started with bird_start
 * and bird_focus_start.  The code has no data of its own, does
 * not wait, and calls nothing.  Boxes are fractions of the picture (3:2).
 */
#ifndef BIRD_H
#define BIRD_H

#define BIRD_INVALID 0x7FFFFFFF          /* no distance, as in the firmware */

struct bird_point { double x, y; };
struct bird_box { double x0, y0, x1, y1; };

/* 0 4 5 body, 1 head, 2 3 eye; `out` is scratch; score 0..1000; blur: how far out of focus the examiner sees it, lengths of the bird. */
struct bird_hit { int cls, out; double score; struct bird_box b; double blur; };

#ifndef BIRD_ROOM
#define BIRD_ROOM 48          /* things known at once; the one unseen for longest makes room */
#endif
enum { BIRD_POOL = BIRD_ROOM, BIRD_RESTS = 16 };
enum { BIRD_AUTO, BIRD_3D, BIRD_WIDE };          /* AF area */
enum { BIRD_BODY, BIRD_HEAD, BIRD_EYE_R, BIRD_EYE_L, BIRD_PARTS };          /* parts 7, 6, 10, 11 of the firmware */

/* Everything known about one thing in the picture. */
struct bird_thing {
    struct bird_box b, head, eye_box;       /* head and eye: where they were seen last */
    double score, top;                      /* last and best score of the finder */
    double w, h;                            /* mean size */
    struct bird_point v, at;                /* way per look, of the held bird what the image tracker did not see of it; place at step at_t */
    double zoom;                            /* of the look that saw it last */
    double looks, rate;                     /* evidence: sum of the examiner's looks, and their mean */
    double here, seen_by;                   /* log-odds that the held bird is still there; share of the finder's looks that saw it */
    double seen_at;                         /* window in lengths in which the examiner saw it */
    struct bird_point skull;                /* place of the head on the bird, lengths from its middle, and what speaks for it */
    double says, eye_score;
    double blur;                            /* mean of the last looks of the examiner, lengths */
    int at_t, mark, serial, id, headed, eyed;          /* steps; 0: never */
    short hits, count, miss, asks, visits, rates, yes, dark;
    signed char live;                       /* 1: in use, 2: and needed until the call ends */
    signed char cls, cut, followed, has_head, eye;          /* followed: the image tracker saw the held bird go to this picture; has_head, eye: the last look showed them */
};

struct bird_part { double x, y, w, h, score; int on; };          /* middle and size in px of 384 x 256 */
struct bird_view { double x, y, width; };
struct bird_look { struct bird_view win; double age; int kind, target, serial, t; };          /* t: the look of the finder before it */
struct bird_try { struct bird_box b; int on, serial, since, n; };
struct bird_rest { struct bird_box b; double until; };

/*
 * What belongs to the two networks and comes with them, at 0x200 of the file of
 * the examiner: scores in thousandths, evidence in hundredths of log-odds, and
 * how the examiner is run and read.  Offsets are those of the work memory; the
 * picture lies at 0.  A part whose input is not where its source left it gets
 * that source halved, the largest of each 2 x 2.
 *
 * An output has `channels` planes: for each of its `anchors` boxes, `step`
 * planes apart, place, size, whether something is there, and the six classes.
 * What lies behind them is left alone, `way` with it.
 */
enum { BIRD_NET_TAG = 0x31464142, BIRD_NET_VERSION = 3, BIRD_NET_PARTS = 6, BIRD_NET_READ = 11 };          /* 'BAF1'; planes that are read of each box */
struct bird_net_part { unsigned int in, out, in_row, in_plane, out_row, out_plane, source, planes; };
struct bird_net_out { unsigned int at, row, plane; unsigned short w, h, channels, anchors, step, spare; float scale; };
struct bird_net {
    unsigned int tag, version, finder, room;          /* CRC-32 of the finder that the numbers were found with; bytes of work memory */
    short keep[2][6];                       /* score that keeps a bird, by class: AF released, held */
    short first[6];                         /* score that makes a candidate */
    short finder_says[4];                   /* 1, score, above 850, head alone */
    short examiner_says[5];                 /* 1, body, head, both strong; the last one is not used */
    unsigned short w, h, parts, way;        /* the picture that the examiner takes, how many parts it has, and a plane */
    struct bird_net_out fine, coarse;       /* cells of 16 and of 32 px */
    struct bird_net_part part[BIRD_NET_PARTS];
};

struct bird {
    double out[8];                          /* what the last call hands back */
    struct bird_view win;                   /* window of the finder */
    double ask[2];                          /* mean size asked for, px */
    struct bird_point point, cells;         /* AF point; size of a wide area in phase cells */
    int area, every, held, how, t;          /* pictures from look to look; AF-ON; the settings in force; looks of the finder */
    int corner, tile, idle, made, ids;
    int obj, main, seen_k;                  /* the held bird, its place in the pool and its number; the last picture in which a network saw it */
    int ncand, nrest;
    struct bird_look look;
    struct bird_try tried;
    struct bird_part part[BIRD_PARTS];
    struct bird_rest rest[BIRD_RESTS];      /* places that the focus has tried */
    signed char cand[BIRD_POOL];
    struct bird_thing pool[BIRD_POOL];
    double keep[2][6], first[6], finder_says[4], examiner_says[4];          /* from struct bird_net; stay when all else starts anew */
};

/* A picture: the luma plane, where the fraction 0 lies in it, and how many of its pixels make the whole width and height. */
struct bird_plane { const unsigned char *y; int w, h, stride; double x0, y0, sx, sy; };

enum { PATCH = 24, AREA = 2 * PATCH, TAPS = 24 };
struct bird_patch { unsigned char t[PATCH * PATCH], area[AREA * AREA], line[TAPS][AREA]; int weight[AREA][TAPS]; double half; };          /* line, weight: work of the scaling */

/* The focus. */
enum { CELLS_X = 29, CELLS_Y = 17, CELLS = CELLS_X * CELLS_Y, POOLED = 3, LAYERS = 32 };

struct bird_map { int d[CELLS]; unsigned char rank[CELLS + 3]; struct bird_box b; double move; };          /* the phase cells of one picture, the box of the bird, px of the sensor, and how far the bird has gone since, um */
struct bird_cell { double d, in, out; };          /* um; weight on the bird and around it */
struct bird_focus {
    int of, k, maps, known, started, doubts, against;
    int wait, back;                         /* how the bird is followed: see bird_follow_as */
    double swing, gate;                     /* how much its speed changes; the gate when the doubt began, um */
    double noise, spread, way;              /* scatter of one cell and of a reading; how far the bird has flown since the last one; um */
    double t, x, v, xx, xv, vv;             /* place and speed, um and um/s, and their scatter */
    double other, since;                    /* the layer in doubt, and since when, ms */
    double off, read;                       /* how far the readings of the last moments lie off the place, and when the last one was, ms */
    struct bird_map map[POOLED];
    struct bird_cell cell[POOLED * CELLS + 1];          /* work */
};

void bird_start(struct bird *s, const struct bird_net *net, int area, int every);
void bird_again(struct bird *s);                                            /* AF-ON was let go or pressed once more: nothing of the bird before counts ... */
int bird_stays(const struct bird *s);                                       /* ... but for one that is proven, was seen in the last look and lies where the AF area asks for it: then nothing starts anew */
int bird_proven(const struct bird *s);                                      /* a bird is held and the examiner has seen it often enough */
void bird_window(struct bird *s);                                           /* out: middle and zoom of the next look of the finder */
struct bird_point bird_speed(const struct bird *s);                         /* how far the bird that has just taken the lock went from one look of the finder to the next */
void bird_goes(struct bird *s, int followed, struct bird_point way);        /* a new picture: whether the image tracker saw the held bird go, and how far */
int bird_step(struct bird *s, struct bird_view win, struct bird_hit *d, int n, int k);           /* the hits of the finder in picture k; 1: they show the held bird */
int bird_aim(struct bird *s);                                               /* 1: a look of the examiner; out: middle and width */
int bird_between(struct bird *s);                                           /* the same while no new look of the finder is there */
int bird_answer(struct bird *s, struct bird_hit *d, int n, int k);          /* the hits of the examiner, whenever they come, in picture k; 1: they show the held bird */
int bird_trial(struct bird *s, int k, double fps);                          /* 1: a candidate for the focus while nothing is held; out: its number, box and score */
int bird_in_area(const struct bird *s, struct bird_box b);                  /* the box touches the wide area, or there is none */
double bird_blur(const struct bird *s);                                     /* how far out of focus the examiner sees the held bird, lengths of it */

void bird_patch_cut(struct bird_patch *p, const struct bird_plane *v, struct bird_point at, double size);
double bird_patch_find(struct bird_patch *p, const struct bird_plane *v, struct bird_point at, struct bird_point way, struct bird_point *to);

void bird_focus_start(struct bird_focus *f);
int bird_read(struct bird_focus *f, int of, const struct bird_box *b, const struct bird_box *aim, const int *d, const unsigned char *rank, int v);
void bird_follow_start(struct bird_focus *f);                                /* the next reading starts anew */
void bird_follow(struct bird_focus *f, double ms, double sent, int d, double most, double *out);
void bird_follow_as(struct bird_focus *f, int wait, int back, int steady);
int bird_agrees(const struct bird_focus *f, double ms);                      /* the readings of the last moments lie where the order leads */
int bird_in_focus(const struct bird_focus *f, double ms, double way, int was);          /* the bird is in focus; way: from the lens to the order, um; was: the answer before */

#endif
