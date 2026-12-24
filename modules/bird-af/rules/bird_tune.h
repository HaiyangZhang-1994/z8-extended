/* SPDX-License-Identifier: GPL-3.0-only */
/* The settings of the bird recognition and focus.  They were found together, on films and photos.  Those that belong to the networks come with them: struct bird_net in bird.h. */
#ifndef BIRD_TUNE_H
#define BIRD_TUNE_H

#define LOOK_PX 384.0                   /* px across one look */
#define SOURCE_PX 1024.0                /* px across the picture that looks are cut from */

/* The finder; first value while AF is released, second while it is held.  By class where there are six */
static const double LOW[2] = { -5, -1 };               /* least sum of the looks at a candidate */
static const double SMALLEST[6] = { 8, 8, 1, 1, 8, 8 };                      /* px of 384 x 256 */
#define SLACK 15                        /* misses of a candidate */
#define TRIES 9                         /* scores after which a miss ends it */
#define FITS 1.2                        /* oddness up to which a hit can be the bird */
#define TIE .7                          /* ... and up to which it is the bird without doubt */
#define ALIKE 1.6                       /* ... and as long, up to this factor */
#define LEAP 2                          /* looks that must have missed the bird before another hit counts */
#define PATH .3                         /* share of its way that a hit on the path of the bird costs */
#define NOD .4                          /* lengths per look that a head alone takes the box along */
#define SIZE_PACE .3                    /* how fast the size of the held bird follows its boxes */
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
#define OFF -1.0                        /* sum that ends an unproven one, after so many silent looks */
#define BLIND_LOOKS 2
#define VISIT -1.5                      /* least sum for a visit of the finder; the first one is free */
#define VIE_AHEAD .6                    /* mean of the looks by which a candidate has to be ahead of a held bird */
#define PLAIN 500.0                     /* what a hit of the examiner alone counts for the finder */
#define VIE_PROVEN 3                    /* looks that it takes against a proven bird */
#define SURE_LOOKS 3                    /* looks that prove a bird */
#define RATED 1.5                       /* mean of the looks at a bird that stays when AF-ON is pressed again */
#define SURE_SCORE 700.0
#define LIVE 450.0                      /* score at which a look has seen something */

/* Is the held bird still there, log-odds: full with every hit of the finder, gone at 0 */
#define HERE 6.0
#define MISS_LEAST .2                   /* what a miss of the finder takes at least; else the share of its looks that saw this bird */
#define SEEN_PACE .03
#define SILENT 1.0                      /* what a silent look of the examiner takes, and what one gives that saw it: less than a finder that knew the bird takes, so the examiner alone does not hold on to a twig */
#define SPOKEN .3

/* The looks of the examiner */
#define BIRD_PX 120.0                   /* length of the bird in a look */
#define PAST 2.0                        /* the most that a look enlarges */
#define AHEAD 2.0                       /* window: the bird, so many times its way ... */
#define MARGIN .25                      /* ... and this share of its length on both sides */
#define WIDEN .5                        /* wider with each miss */
#define GUEST 0.0                       /* sum of a candidate that is looked at beside a proven bird */
#define ASIDE 600.0                     /* score from which other hits of a look become candidates */
#define IDLE_ZOOM 2.5                   /* a search look, and tiles across and down */
#define IDLE_TILES 3
static const double AGAIN[4] = { 1, .75, 1.35, 1.8 };          /* windows after a silent look */
static const double VIEWS[2] = { 1, .7 };

/* The disk of the lens, as the examiner sees it, lengths of the bird */
#define BLUR_PACE .5                    /* what a look changes of the mean */

/* The head */
#define HEAD_KEEP 500.0                 /* score from which a hit may be the head */
#define HEAD_FRESH 5                    /* steps for which the place of the last head and eye in the picture says something */
#define SIDE_NEAR .22                   /* lengths within which two heads are one place on the bird: the tips of open wings are .25 off its middle */
#define SIDE_TOP 4.0                    /* the most that speaks for a place: two sure heads in a row elsewhere take it */
#define SIDE_STAYS .95
#define SIDE_GOES .3                    /* how far a place goes to a head that counts this much or more */
#define SPEAKS_LOW .1
#define SURE_HEAD 750.0                 /* a head below this score is as often a wing or the tail: it hardly counts */
#define SPEAKS .0004                    /* what each point of a score above HEAD_KEEP counts, and each above SURE_HEAD */
#define SPEAKS_SURE .016
#define SPEAKS_MOST 2.5
#define LONE_HEAD 600.0                 /* a head from this score counts ALONE where nothing else on the bird looks like one: four looks make it sure */
#define ALONE .4
#define LEADS 1.2                       /* what must speak for a place before the head is shown */
#define EYE_SURE 800.0                  /* score that makes an eye, and that keeps one */
#define EYE_STAYS 600.0

/* Trials of the focus while nothing is held */
#define TRY_LEAST -2.0
#define TRY_LOOKS 2
#define TRY_S .4
#define TRY_AGAIN_S 4.0

/* The reading of the phase cells, um */
static const double RANK[3] = { 1, .7, .3 };          /* weight of a cell by its rank */
#define RING 1.6                        /* cells around the box */
#define SHRINK .85
#define TOL 110.0
#define GROUP_LEAST .5
#define GROUP_SHARE .12
#define SOFT .1
#define OLD .6                          /* what a picture counts against the one after it */
#define NARROW 1.2                      /* width of a group and distance of two, in scatters */
#define NOISE_FIRST 40.0
#define NOISE_LEAST 16.0
#define NOISE_MOST 700.0
#define NOISE_PACE .3
#define REACH 2.0                       /* cells near the part that decides: its size times this ... */
#define REACH_NOISE 60.0                /* ... and more from this scatter on, up to REACH_MOST */
#define REACH_MOST 2.5
#define SPREAD 1.7                      /* scatter of a whole reading in scatters of one cell: the cells of a picture err together, and more of them do not take that away */
#define SPREAD_LEAST 16.0

/* The filter over time */
#define SWING 2000.0                    /* um/s2 per root s by which the speed of a bird changes ... */
#define STEADY 1000.0                   /* ... and of one that flies steadily */
#define FAST 1000.0                     /* um/s that it may have at the start */
#define GATE 4.0
#define GATE_LEAST 80.0
#define TIGHT .5                        /* what is left of the gate while the bird is known: else its own scatter lets something in front through */
#define SOON 30.0                       /* ms that a nearer and a farther jump have to last before the bird is known */
#define LATE 300.0
#define AGREE 120.0
#define BRAKE .8                        /* what a picture without a reading leaves of the speed */
#define DEADBAND 30.0                   /* um for which the lens stays where it is: less than half of what a sharp picture allows */
#define OFF_PACE .12                    /* the mean of the last eight readings or so ... */
#define AGREES 37.0                     /* ... lies this close to the place that the lens goes by, um, and the last one is this young, ms: in focus */
#define AGREES_MS 100.0
#define FOCUSED 50.0                    /* the bird is in focus from here on, um, both ways ... */
#define FOCUSED_MOST 110.0              /* ... until the lens is this far from the order, or no reading for so many ms */
#define FOCUSED_MS 500.0

#endif
