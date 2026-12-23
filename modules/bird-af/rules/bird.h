/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Birds on the Z8: recognition with two networks, and the focus on the bird.
 *
 * The finder is the network of the camera; it looks at the whole picture or at
 * a part of it.  The examiner runs on the second accelerator and looks at an
 * enlarged crop.  What both say is collected as evidence (log-odds) for each
 * thing in the picture; the one that gathers enough takes the lock.
 *
 * One look of the finder:
 *   bird_window -> finder -> bird_picture -> bird_step -> bird_ask -> bird_patch_find
 *   -> bird_parts -> bird_aim -> examiner -> bird_answer
 * One picture between two looks:
 *   bird_ask_glide -> bird_patch_find -> bird_glide;  bird_between -> examiner -> bird_answer
 * One reading of the phase cells:
 *   bird_trial, bird_sighted -> bird_read -> bird_follow
 *
 * An answer of the examiner may come some pictures late or never: a late one
 * counts for the place where its bird has gone since, and without one the lock,
 * the head and the focus go on with what is known.
 *
 * All memory belongs to the caller: zeroed once, then started with bird_start,
 * bird_sight_start and bird_focus_start.  The code has no data of its own, does
 * not wait, and calls nothing.  Boxes are fractions of the picture (3:2).
 */
#ifndef BIRD_H
#define BIRD_H

#define BIRD_INVALID 0x7FFFFFFF          /* no distance, as in the firmware */

struct bird_point { double x, y; };
struct bird_box { double x0, y0, x1, y1; };

/* 0 4 5 body, 1 head, 2 3 eye; `out` is scratch; score 0..1000; `way`: of a body that the examiner boxed, a step of length 1 to where its head points, 0: not known. */
struct bird_hit { int cls, out; double score; struct bird_box b; struct bird_point way; };

#ifndef BIRD_ROOM
#define BIRD_ROOM 48          /* things known at once; the one unseen for longest makes room */
#endif
enum { BIRD_POOL = BIRD_ROOM, BIRD_BANS = 16, BIRD_TRAIL = 15, BIRD_PLACES = 5, BIRD_SIDES = 8, BIRD_SPOTS = 12, BIRD_MOVING = 3, BIRD_SURE = 24 };
enum { BIRD_AUTO, BIRD_3D, BIRD_WIDE };          /* AF area */
enum { BIRD_BODY, BIRD_HEAD, BIRD_EYE_R, BIRD_EYE_L, BIRD_PARTS };          /* parts 7, 6, 10, 11 of the firmware */

/* The length of a bird: n looks have proved it, the last one at step t. */
struct bird_length { double size; int n, t; };

/* Everything known about one thing in the picture. */
struct bird_thing {
    struct bird_box b, head;
    double score, top;                      /* last and best score of the finder */
    double w, h;                            /* mean size */
    struct bird_point v, at;                /* way per look; place at step at_t */
    double zoom, held_zoom;                 /* zoom of the look that found it, and of the last hit while held */
    double looks, loose, rate;              /* evidence: sum of the examiner's looks, motion of its own, mean of the looks */
    double seen_at, seen_by;                /* window in lengths in which the examiner saw it; share of the finder's looks that did */
    double length;                          /* from whole boxes; 0: none */
    double skull;                           /* the head that counts: size, place, place on the bird; and a new one */
    struct bird_point skull_at, skull_on, new_at;
    struct bird_point nose;                 /* where the head pointed in the last look that boxed the bird; 0: not known */
    struct bird_point path, path_v;         /* the way over the ground, one step ahead */
    double path_len, steady, stood, life, stirs;
    struct bird_length known;
    float way[BIRD_TRAIL][3];               /* places on the ground and lengths */
    int at_t, mark, serial, id, skull_t, new_t, path_t;          /* steps; 0: never */
    int from;                               /* the held thing from which it parted */
    short hits, count, miss, asks, visits, rates, yes, dark, back, fresh, lengths, new_n;
    signed char live;                       /* 1: in use, 2: and needed until the call ends */
    signed char cls, has_head, cut, leap, side, ways;
};

struct bird_ban { struct bird_box b; double top, until; };
struct bird_side { struct bird_point at[BIRD_PLACES]; double weight[BIRD_PLACES]; struct bird_box head; struct bird_point call; int n, led, now, sure, called; };          /* places of the head on one bird, the leading one first at `led`; `sure`: it is far enough ahead of the others to be shown; `now`: the last look showed `head` there; `called`: it showed a strong one at `call` alone */
struct bird_spot { struct bird_point at; double size; int n, t; };
struct bird_mark { struct bird_box head, eye_box; struct bird_point at, v; double size, eye_score, fit; int on, eye, of, k, j, blind; };          /* boxes against `at`, which holds in picture j */
struct bird_part { double x, y, w, h, score; int on, seen; };          /* middle and size in px of 384 x 256 */
struct bird_view { double x, y, width; };
struct bird_look { struct bird_view win; struct bird_point to, there, anchor; double age; int kind, target, serial, k; };
struct bird_try { struct bird_box b; int on, serial, since, n; };

/*
 * What belongs to the two networks and comes with them, at 0x200 of the file of
 * the examiner: scores in thousandths, evidence in hundredths of log-odds, and
 * how the examiner is run and read.  Offsets are those of the work memory; the
 * picture lies at 0.  A part whose input is not where its source left it gets
 * that source halved, the largest of each 2 x 2.
 *
 * An output has `channels` planes: for each of its `anchors` boxes, `step`
 * planes apart, place, size, whether something is there, and the six classes.
 * Behind them lies what the examiner says beside its boxes.  `way` is the first
 * of three planes of `coarse`: the way to the head of the bird, right and down,
 * and the trust in it; 0: it does not say so.  The rest is left alone.
 */
enum { BIRD_NET_TAG = 0x31464142, BIRD_NET_VERSION = 3, BIRD_NET_PARTS = 6, BIRD_NET_READ = 11 };          /* 'BAF1'; planes that are read of each box */
struct bird_net_part { unsigned int in, out, in_row, in_plane, out_row, out_plane, source, planes; };
struct bird_net_out { unsigned int at, row, plane; unsigned short w, h, channels, anchors, step, spare; float scale; };
struct bird_net {
    unsigned int tag, version, finder, room;          /* CRC-32 of the finder that the numbers were found with; bytes of work memory */
    short keep[2][6];                       /* score that keeps a bird, by class: AF released, held */
    short first[6];                         /* score that makes a candidate */
    short finder_says[4];                   /* 1, score, above 850, head alone */
    short examiner_says[5];                 /* 1, body, head, both strong, doublings of the length above a tenth */
    unsigned short w, h, parts, way;        /* the picture that the examiner takes, how many parts it has, and a plane */
    struct bird_net_out fine, coarse;       /* cells of 16 and of 32 px */
    struct bird_net_part part[BIRD_NET_PARTS];
};

struct bird {
    double out[8];                          /* what the last call hands back */
    struct bird_view win;                   /* window of the finder */
    double ask[2];                          /* mean size asked for, px */
    struct bird_point point, cells, pan;    /* AF point; size of a wide area in phase cells; how far the ground has moved */
    int area, every, held, how, t;          /* pictures from look to look; AF-ON; the settings in force; looks of the finder */
    int corner, tile, idle, moves, made, ids, main, of, j, seen_k, seen_of;
    int obj, old, old_t, home_t, was, known_of, side;
    int ncand, nban, nspot, nmoving, nsure, nrest;
    struct bird_box home;                   /* where a proven bird stood when it was lost */
    struct bird_point was_at, v1, flown;    /* flown: the way of the held bird over the ground, 1 once some looks in a row agree on it */
    struct bird_box flew;                   /* its box at the last look, `flew_t`, and whose */
    int flew_t, flew_of;
    double was_len;
    struct bird_length known;
    struct bird_box moving[BIRD_MOVING];
    struct bird_mark mark;
    struct bird_look look;
    struct bird_try tried;
    struct bird_part part[BIRD_PARTS];
    struct bird_side sides[BIRD_SIDES];
    struct bird_spot spot[BIRD_SPOTS];
    struct bird_ban ban[BIRD_BANS], rest[BIRD_BANS];          /* places that were turned down, and that the focus has tried */
    struct bird_hit sure[BIRD_SURE];        /* heads and eyes of the finder that count */
    signed char cand[BIRD_POOL];
    struct bird_thing pool[BIRD_POOL];
    double keep[2][6], first[6], finder_says[4], examiner_says[5];          /* from struct bird_net; stay when all else starts anew */
};

/* Motion in the picture: blocks of 8 px, every 4 px, up to 6 px to every side. */
enum { SIGHT_W = 192, SIGHT_H = 128, SIGHT_REACH = 6, SIGHT_SIDE = 2 * SIGHT_REACH + 1, SIGHT_STEPS = SIGHT_SIDE * SIGHT_SIDE, SIGHT_COLS = 47, SIGHT_ROWS = 31, SIGHT_BLOCKS = SIGHT_COLS * SIGHT_ROWS, SIGHT_ROOM = (SIGHT_BLOCKS + 7) & ~7 };

struct bird_sight {
    short pic[2][SIGHT_H * (SIGHT_W + 2 * SIGHT_REACH + 4)];          /* the last two pictures without their slow part, eighths of a grey, with their edge around them */
    unsigned short tex[SIGHT_ROOM], least[SIGHT_ROOM], step[SIGHT_ROOM], fit[SIGHT_ROOM], work[SIGHT_ROOM];          /* by block: texture, best misfit and its step, misfit at one step */
    short loose[SIGHT_ROOM];
    unsigned char kind[SIGHT_ROOM];
    unsigned int cost[2][SIGHT_STEPS];          /* misfit of the ground and of the whole picture by step */
    int pictures, now, fitted;
};

/* A picture: the luma plane, where the fraction 0 lies in it, and how many of its pixels make the whole width and height. */
struct bird_plane { const unsigned char *y; int w, h, stride; double x0, y0, sx, sy; };

enum { PATCH = 24, AREA = 3 * PATCH, TAPS = 24 };
struct bird_patch { unsigned char t[PATCH * PATCH], area[AREA * AREA], line[TAPS][AREA]; int weight[AREA][TAPS]; double half; };          /* line, weight: work of the scaling */

/* The focus. */
enum { CELLS_X = 29, CELLS_Y = 17, CELLS = CELLS_X * CELLS_Y, POOLED = 3, LAYERS = 32, DOUBTS = 64, SWAYS = 7 };

struct bird_map { int d[CELLS]; unsigned char rank[CELLS + 3]; struct bird_box b; double move; };          /* the phase cells of one picture, the box of the bird, px of the sensor, and how far the bird has gone since, um */
struct bird_cell { double d, in, out; };          /* um; weight on the bird and around it */
struct bird_filter { double x, v, s, xx, xv, vv, xs, vs, ss, w; };          /* place and speed, um and um/s, the slow error of the readings, um, their scatter, and the weight of this filter */
struct bird_focus {
    int of, k, maps, known, seen, since, has_last, started, doubts, missed;
    double noise, spread, last, way;        /* scatter of one cell and of the reading; distance of the bird, and how far it has flown since that was read; um */
    double slope[3], turn[2], tilt[2];      /* how much farther the bird reads along its length */
    double t, doubt[DOUBTS][2];
    double tremor, recent[2][2];            /* scatter of whole readings, um squared; ms and um of the last two */
    double sway, past[SWAYS][2];            /* the slow part of it, um squared; ms and um of some readings, the newest first */
    int readings, pasts;
    struct bird_filter filter[2];
    struct bird_map map[POOLED];
    struct bird_cell cell[POOLED * CELLS + 1];          /* work */
};

void bird_start(struct bird *s, const struct bird_net *net, int area, int every);
void bird_again(struct bird *s);                                            /* AF-ON was let go or pressed once more: nothing of the bird before counts ... */
int bird_stays(const struct bird *s);                                       /* ... but for one that is proven, was seen in the last look and lies where the AF area asks for it: then nothing starts anew */
int bird_proven(const struct bird *s);                                      /* a bird is held and the examiner has seen it often enough */
void bird_window(struct bird *s);                                           /* out: middle and zoom of the next look of the finder */
void bird_step(struct bird *s, struct bird_sight *g, struct bird_view win, struct bird_hit *d, int n, const struct bird_box *track);          /* g: the motion of this look, or 0; track: the box of the image tracker, or 0 */
int bird_ask(struct bird *s, int k);                                        /* 1: follow the mark; out: picture, place, size, way */
void bird_parts(struct bird *s, int k, struct bird_point to, double fit);
int bird_aim(struct bird *s, int k);                                        /* 1: a look of the examiner; out: middle and width */
int bird_between(struct bird *s, int k);                                    /* the same on a picture between two looks of the finder */
void bird_answer(struct bird *s, struct bird_hit *d, int n, int k);          /* k: the picture of now, that of the look or a later one */
int bird_ask_glide(struct bird *s, int k);
int bird_glide(struct bird *s, int k, struct bird_point to, double fit);          /* 1: the parts have gone along */
int bird_trial(struct bird *s, int k, double fps, int rest);                /* 1: a candidate for the focus while nothing is held; out: its number, box and score */
int bird_in_area(const struct bird *s, struct bird_box b);                  /* the box touches the wide area, or there is none */
int bird_sighted(struct bird *s, int k);                                    /* bit 0: no network saw the bird in its last look; bit 1: one saw it in the last picture */

void bird_sight_start(struct bird_sight *g);
unsigned short *bird_grey(struct bird_sight *g);                            /* where the next picture goes: 192 x 128 in eighths of a grey */
int bird_picture(struct bird_sight *g);                                     /* it is there; 1: there is a picture before it, so bird_step may use g */

void bird_patch_cut(struct bird_patch *p, const struct bird_plane *v, struct bird_point at, double size);
double bird_patch_find(struct bird_patch *p, const struct bird_plane *v, struct bird_point at, struct bird_point way, struct bird_point *to);

void bird_focus_start(struct bird_focus *f);
int bird_read(struct bird_focus *f, int of, const struct bird_box *b, const struct bird_box *aim, const int *d, const unsigned char *rank, int v, int pred, int fresh, int sighted, int k);
void bird_follow_start(struct bird_focus *f);                                /* the next reading starts anew */
int bird_follow(struct bird_focus *f, double ms, double sent, int d, double *out);

#endif
