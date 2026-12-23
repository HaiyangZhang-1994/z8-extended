/* SPDX-License-Identifier: GPL-3.0-only */
/* The settings of the bird recognition and focus.  They were found together, on films and photos.  Those that belong to the networks come with them: struct bird_net in bird.h. */
#ifndef BIRD_TUNE_H
#define BIRD_TUNE_H

#define HZ 15                           /* looks of the finder per second */
#define LOOK_PX 384.0                   /* px across one look */
#define SOURCE_PX 1024.0                /* px across the picture that looks are cut from */

/* The finder; first value while AF is released, second while it is held.  By class where there are six */
static const int HOLD_LOOKS[2] = { 9, 1485 };          /* misses that end a lock */
static const double LOW[2] = { -5, -1 };               /* least sum of the looks at a candidate */
static const double SMALLEST[6] = { 8, 8, 1, 1, 8, 8 };                      /* px of 384 x 256 */
#define SLACK 15                        /* misses of a candidate */
#define TRIES 9                         /* scores after which a miss ends it */
#define FITS 1.2                        /* oddness up to which a hit can be the bird */
#define TIE .7                          /* ... and above which it has to prove itself again */
#define LEAP 2                          /* misses until such a hit counts */
#define PATH .3                         /* share of its way that a hit on the path of the bird costs */
#define NOD .4                          /* lengths per look that a head alone takes the box along */
#define VISIT_ZOOM 1.5
#define FOLLOW_FILL 3.0                 /* the bird gets this part of the window */
#define FOLLOW_ZOOM 1.5

/* The evidence, log-odds */
#define FINDER_SHARE .5
#define LOOK_SHARE .7
#define FADE .9                         /* what a step leaves of the looks */
#define LEAST -1.8                      /* the most that one look says against a bird */
#define TOP 5.0
#define TRUST 1.0                       /* what a lock brings along */
#define YES 0.0                         /* sum that takes the lock */
#define OFF -1.0                        /* sum that ends an unproven one */
#define SINK -2.0                       /* sum that ends any that the finder does not see */
#define DEAF 1.0                        /* what a step takes from a bird that the finder has not seen in nine of ten looks */
#define VISIT -1.5                      /* least sum for a visit of the finder; the first one is free */
#define EDGE 1.0                        /* sum by which a candidate has to be ahead of a held bird */
#define SWAP 99                         /* misses after which it need not */
#define STALE .9                        /* what a step without a hit leaves of the best score ... */
#define PLAIN 500.0                     /* ... down to this one, which a hit of the examiner alone gets too */
#define MOVES .6                        /* motion of its own that counts, and the most of it */
#define MOVES_MOST 1.3
#define VIE_LOW 1.5                     /* mean of the looks under which the held bird shares its looks */
#define VIE_AHEAD .6                    /* mean by which a candidate has to be ahead */
#define VIE_LOOKS 1
#define VIE_PROVEN 3                    /* looks that it takes against a proven bird ... */
#define VIE_MISSES 3                    /* ... that the finder has seen in one of its last looks: a small bird without detail rates low for a while, and a twig rates high for one look */
#define HOME 1.5                        /* what a candidate gets where a proven bird was lost, for so many seconds */
#define HOME_S 3
#define BAN_S .5                        /* s for which a place that was turned down stays out */
#define BAN_RISE 150.0
#define SURE_LOOKS 3                    /* looks that prove a bird */
#define SURE_SCORE 700.0
#define LIVE 450.0                      /* score at which a look has seen something */
#define QUIET 4                         /* misses after which a bird that the examiner does not see either is let go */
#define QUIET_SEEN 10                   /* ... and the same for a proven one while the image tracker still sees it */
#define BLIND_LOOKS 2

/* The looks of the examiner */
#define BIRD_PX 120.0                   /* length of the bird in a look */
#define PAST 2.0                        /* the most that a look enlarges */
#define AHEAD 2.0                       /* window: the bird, so many times its way ... */
#define MARGIN .25                      /* ... and this share of its length on both sides */
#define WIDEN .5                        /* wider with each miss */
#define EVERY 3                         /* a proven bird is looked at in every third step ... */
#define GUEST 0.0                       /* ... unless no candidate has this sum */
#define ASIDE 600.0                     /* score from which other hits of a look become candidates */
#define IDLE_BELOW -9.0
#define IDLE_ZOOM 2.5                   /* a search look, and tiles across and down */
#define IDLE_TILES 3
static const double AGAIN[4] = { 1, .75, 1.35, 1.8 };          /* windows after a silent look */
static const double VIEWS[2] = { 1, .7 };

/* The length of the bird */
#define LENGTH_EXAMINER .3              /* how fast it follows */
#define LENGTH_FINDER .1
#define FIRM 1.4                        /* factor from which a hit does not take the box of a proven bird ... */
#define FIRM_MISSES 3                   /* ... for so many misses */

/* The head */
#define HEAD_START 700.0                /* score that starts one, that keeps one, and hits that a head elsewhere needs */
#define HEAD_KEEP 500.0
#define HEAD_AGAIN 2
#define SIDE_NEAR .22                   /* lengths within which two heads are one place on the bird: the tips of open wings are .25 off its middle */
#define SIDE_TOP 8.0
#define SIDE_STAYS .95
#define JUMPS .25                       /* how far the box is from its usual size, as a logarithm, when its middle says nothing about the head */
#define SIDE_GOES .3                    /* how far a place goes to a head that counts this much or more */
#define SPEAKS_LOW .1
#define SURE_HEAD 750.0                 /* a head below this score is as often a wing or the tail: it hardly counts */
#define SPEAKS .0004                    /* what each point of a score above HEAD_KEEP counts, and each above SURE_HEAD */
#define SPEAKS_SURE .016
#define SPEAKS_MOST 2.5
#define LONE_HEAD 600.0                 /* a head from this score counts ALONE where nothing else on the bird looks like one: four looks make it sure */
#define ALONE .4
#define LOUD 1.0                        /* what a head must count that takes the lead at once when two looks in a row show it */
#define IN_FRONT 2.0                    /* times that of two heads in one look, by the way the bird flies */
#define BEHIND .25
#define FLIES .08                       /* lengths over the ground from look to look with which it flies */
#define FLIES_COUNTS .4                 /* what one look counts in the way, and how long it must be: three looks that agree */
#define FLIES_SURE .7
#define DENIED .85                      /* what the place that leads keeps when a look shows a sure head elsewhere alone */
#define TURN_TIMES 1.5                  /* what another place needs against the one that leads */
#define TURN_PLUS .5
#define LEADS 1.2                       /* weight from which a place is sure, and how many times that of the next one */
#define CERTAIN 1.5
#define GRASP .3                        /* lengths of the bird that the patch around its head takes in at least: a head at the edge of a wing alone slides along it */

/* The record */
#define LIFE 1.5                        /* evidence for a living thing */
#define TRAVEL .6                       /* lengths over the ground that prove one */
#define STIRS .5                        /* share of the looks with something moving on it that does so too */
#define SCENERY 2.0                     /* evidence against a known place */
#define STILL .3                        /* lengths within which a hit is that place, and factor of its length */
#define ALIKE 1.6
#define LEARNT 8                        /* looks until it counts in full */
#define WEAK 300.0
#define POOR .5
#define SIZE 1.5                        /* evidence against each doubling of the length outside the tolerance */
#define SIZE_NEAR 2.0
#define SIZE_WIDEN .25                  /* tolerance gained per second */
#define SIZE_KEEPS 5                    /* s that a length is known */
#define PROOFS 4
#define WINGS 4.0                       /* times this length that a box may reach when the bird opens its wings */
#define DEAD_LOOKS 2                    /* a candidate that was looked at so often with a mean below DEAD_RATE gets no more looks */
#define DEAD_RATE -1.0
#define DEAD_UNSEEN 2
#define ROOM 2.5                        /* window around something that moves */
#define ROOM_LEAST .25

/* Several things at once */
#define TRACKS 3                        /* things that keep their record unseen */
#define UNSEEN_S 2
#define TRACK_RATE .5
#define STEADY .5
#define UNDO_S 2                        /* s in which the lock may go back */
#define REGRET .4                       /* mean by which the old bird has to be ahead */
#define QUARREL 1.5                     /* the length is learnt while the best rival stays this far behind */
#define FAINT 300.0                     /* score that carries a thing on */
#define MATCH_AREA .3
#define MATCH_SIZE 1.6

/* The mark on head and eye */
#define MARK_LOOKS 3                    /* looks that it lives without the examiner */
#define MARK_BLIND 2                    /* looks at the head without the eye that end the eye */
#define EYE_SURE 800.0                  /* score that makes one, and that keeps one */
#define EYE_STAYS 600.0
#define FIT .8                          /* how well the picture has to fit */
#define APART .5                        /* heads between the mark and a sure head of the finder that end it */

/* Trials of the focus while nothing is held */
#define TRY_LEAST -2.0
#define TRY_LOOKS 2
#define TRY_S .4
#define TRY_AGAIN_S 4.0
#define TRY_NEAR 1.5

/* The reading of the phase cells, um */
static const double RANK[3] = { 1, .7, .3 };          /* weight of a cell by its rank */
#define RING 1.6                        /* cells around the box */
#define SHRINK .85
#define TOL 110.0
#define SAME 350.0
#define GROUP_LEAST .5
#define GROUP_SHARE .12
#define SOFT .1
#define STAY .06
#define OLD .6                          /* what a picture counts against the one after it */
#define NARROW 1.2                      /* width of a group and distance of two, in scatters */
#define ASUNDER 3.0
#define NOISE_FIRST 40.0
#define NOISE_LEAST 16.0
#define NOISE_MOST 700.0
#define NOISE_PACE .3
#define REACH 2.0                       /* cells near the part that decides: its size times this ... */
#define REACH_NOISE 60.0                /* ... and more from this scatter on, up to REACH_MOST */
#define REACH_MOST 2.5
#define LEAN_KEEP .97
#define LEAN 150.0                      /* um per length */

/* The filter over time */
#define REST_ACC 60.0                   /* um/s2 per root s of a bird at rest and in flight */
#define FLIGHT_ACC 2000.0
#define CHANGE .2                       /* from one to the other, share per second */
#define GATE 4.0
#define GATE_LEAST 80.0
#define SOON 30.0                       /* ms that a nearer and a farther jump have to last */
#define LATE 300.0
#define AGREE 120.0
#define DOUBT_MS 500.0
#define LINE 4                          /* readings in doubt that count at once when they fly on a line */
#define BRAKE .5                        /* what a picture without a reading leaves of the speed ... */
#define COAST .85                       /* ... and what each of the first COASTS leaves while the bird flies */
#define COASTS 3
#define FILTER_NOISE 16.0
#define DEADBAND 8.0                    /* the lens stays where it is for less than this ... */
#define DEADBAND_SHARE .4               /* ... or this share of the scatter ... */
#define DEADBAND_MOST 30.0              /* ... up to this one */
#define TREMOR_FIRST 20.0               /* scatter that whole readings share, which no number of cells takes away: on the camera 40 to 60 */
#define TREMOR_MOST 100.0
#define TREMOR_PACE .08
#define TREMOR_MS 80.0                  /* readings further apart say nothing about it */
#define SWAY_FIRST 40.0                 /* the part of it that lasts, which looks like a bird that moves: 70 to 90 on the camera */
#define SWAY_LEAST 4.0
#define SWAY_MOST 120.0
#define SWAY_S .1                       /* how long it lasts */
#define SWAY_MS 100.0                   /* what it is measured over, twice, and how much of it shows there */
#define SWAY_SEEN .55
#define SWAY_PACE .08
#define THERE 2.0                       /* scatters within which the first reading leaves the lens alone */

#endif
