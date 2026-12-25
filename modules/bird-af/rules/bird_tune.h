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
#define FORGETS_MS 1000.0               /* so long what a look has said of a place counts: a bird that comes, goes or is taken over by another is judged anew within a second */
#define LEAST -1.8                      /* the most that one look says against a bird */
#define TOP 5.0
#define TRUST 1.0                       /* what a lock brings along */
#define YES 0.0                         /* sum that takes the lock */
#define OFF -1.0                        /* sum that ends the one of a thing that is not proven, after so many looks in a row that saw nothing there */
#define BLIND_LOOKS 2                   /* a look that sees nothing says 50 to 1 that there is no bird.  One that sees something and gives it a low score says 7 to 10 to 1, and says so of a bird that is hard to see each time: low scores alone end no lock */
#define VISIT -1.5                      /* least sum for a visit of the finder; the first one is free */
#define PLAIN 500.0                     /* what a hit of the examiner alone counts for the finder */
#define SURE_LOOKS 3                    /* looks that prove a bird: it is held for as long as it is in sight */
#define SURE_SCORE 700.0                /* ... each with this score for body or head: 96 % of the looks at birds have it, and 12 % of those at leaves, trunks and stones that a finder took for one.  Losing a bird is worse than holding a leaf, which any bird in the picture takes the lock from */
#define SURELY 1.5                      /* mean of the looks at a bird that nothing takes the lock from while it is in sight, and that stays when AF-ON is pressed again.  From here on 720 birds had each mean ten times as often as 350 leaves, trunks and stones: 84 % of the birds come to it and 2 % of the others; 0.3 is a trunk as often as a bird */
#define VIE_AHEAD .6                    /* mean of the looks by which another has to be ahead */
#define LIVE 450.0                      /* score at which a look has seen something */

/* How long the held bird may be out of sight */
#define COVERED_MS 250.0                /* a wing or a twig in front hides a bird or its head that is still there: the slowest wings beat twice a second and hide it for half a beat.  After that another bird may take the lock */
#define HIDDEN_MS 500.0                 /* after that the bird loses the lock: as long as the camera lets the focus wait when something comes between, custom setting a3 at 3 */

/* The looks of the examiner */
#define BIRD_PX 120.0                   /* length of the bird in a look */
#define PAST 2.0                        /* the most that a look enlarges */
#define AHEAD 2.0                       /* window: the bird, so many times its way ... */
#define MARGIN .25                      /* ... and this share of its length on both sides */
#define WIDEN .5                        /* wider with each miss */
#define GUEST 0.0                       /* sum of a candidate that is looked at beside a bird that is certain */
#define ASIDE 600.0                     /* score from which other hits of a look become candidates */
#define IDLE_ZOOM 2.5                   /* a search look, and tiles across and down */
#define IDLE_TILES 3
static const double AGAIN[4] = { 1, .75, 1.35, 1.8 };          /* windows after a silent look */
static const double VIEWS[2] = { 1, .7 };

/* The disk of the lens, as the examiner sees it, lengths of the bird */
#define BLUR_PACE .5                    /* what a look changes of the mean */

/* The head */
#define TURNS_MS 1000.0                 /* a bird on a perch turns its head about once a second: an estimate, not measured on the camera.  Half as long the place of the last head says something */
#define HEAD_KEEP 500.0                 /* score from which a hit may be the head */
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
/* The eye, finder and examiner.  From photos of 250 birds that show it and 98 that turn it away, sharp and as soft as motion and a lens on its way leave them, by the scores of the camera: both kinds of heads get EYE_EVEN equally often, and with each step above it the odds rise by e.  Below it a score says no more than no eye at all, for faint eyes are seen on heads of both kinds: EYE_NONE against it */
static const double EYE_EVEN[2] = { 875, 845 };
static const double EYE_NONE[2] = { .9, 1.5 };
#define EYE_STEP 27.0
#define EYE_SHARE .4                    /* what each look after the first adds: one agrees with the next by .45, whether they are right or wrong */
#define EYE_SURE 2.3                    /* ten to one for or against the eye moves the frame, and nothing below */
#define EYE_LOOK 3.0                    /* the most that one look says for it: four of them bring the frame back to an eye that was gone for sure */

/* Trials of the focus while nothing is held */
#define TRY_LEAST -2.0
#define TRY_LOOKS 2
#define TRY_S .4
#define TRY_AGAIN_S 4.0

/* The reading of the phase cells, um */
#define RING 1.6                        /* cells around the box */
#define SHRINK .85
#define PX 4.35                         /* um: a pixel of the sensor */
#define SHORTEST 100000.0               /* um: no bird is shorter, the smallest with its tail is 9 to 10 cm long; this says how large it can be in the picture where the lens does not */
#define ROUND .08                       /* radius of the head in lengths of the bird: 0.05 of a heron or a duck, 0.07 of a tit, 0.1 of an owl, and more of one that comes towards the camera; its body has three times that */
#define ROUNDER .35                     /* by so much of it a head is rounder or flatter than that: the span of those birds */
#define NECK_NEAR .4                    /* the head is nearer than the body by that much of the length of the bird at most: the stretched neck of one that comes */
#define NECK_FAR 1.4                    /* and farther by that much of it: one that looks away has its head .55 of its length behind the near side of its body, and appears .4 of that long */
#define NARROW 1.2                      /* half a layer, in scatters of a cell: width of a group and distance of two */
#define GROUP_LEAST .5
#define GROUP_SHARE .12
#define SOFT .1
#define OLD .6                          /* what a picture counts against the one after it.  By pictures and not by time: the way of the bird is taken out, and where they are rare each is needed most */
#define KEEP 2.5                        /* scatters between two cells from which a leap parts them: chance does it one time in eighty */
#define SHAPE 330.0                     /* ms from which the shape of the bird is learned: about as long as it holds its head between two turns */
#define NOISE_FIRST 72.0                /* scatter of one cell until the cells have told it: that of a camera at rest in daylight, 70 to 73 ... */
#define NOISE_TRUST 2                   /* ... which counts as so many pairs of cells: it can be off by more than half */
#define NOISE_LEAST 16.0                /* 20 is the least of two cameras ... */
#define NOISE_MOST 700.0                /* ... and 416 the most, at ISO 16000 */
#define NOISE_PAIRS 300                 /* pairs of cells, of late, that it is the mean of: then it is known to 7 % */
#define TREMOR 30.0                     /* um by which all cells of a picture err together, which no number of them takes away: 28 to 31 on two cameras, whether a cell scatters by 20 or by 72 */

/* The filter over time */
/* The next five are of the bird itself, um/s; in the focus they are that times the square of the magnification */
#define SWING 1e6                       /* by which the speed of a bird changes within a second: 1 m/s, a tenth of 1 g all the time, as in level flight ... */
#define STEADY 5e5                      /* ... half of it for one that flies steadily */
#define TURNS 4.5e6                     /* ... at most: 1 g for a fifth of a second */
#define CALM 1e4                        /* ... and at least, for one that sits: the photographer who holds the camera sways by some 5 mm/s, twice a second; what the bird does itself the readings show */
#define FLIGHT 1e7                      /* what is read for the first time may have: a bird at 10 m/s */
#define GATE 6.0                        /* scatters of the forecast, while the bird is not known: a small one at a magnification of 0.06 that comes at 3 m/s is 0.18 mm nearer after two pictures, five of a good reading */
#define TIGHT .5                        /* what is left of the gate once it is: three scatters, one reading in 370 by chance; more lets something in front through */
#define SOON 30.0                       /* ms that a nearer and a farther jump have to last before the bird is known */
#define LATE 300.0
#define BRAKE 40.0                      /* ms without a reading that leave 1/e of the speed: what is not seen where it was expected has gone another way */
#define OFF_PACE .12                    /* the same: the mean of the last sixteen readings or so */

/* Sharp or not */
#define SHARP (3 * PX)                  /* um of focus per f-number, both ways: a disk of 3 px */
#define SURE 1.28                       /* scatters of its place that count against the bird before it is called sharp: one place in ten lies farther off than that to one side */
#define SURE_STAYS .5                   /* ... and while it is called so: three in ten.  Well below the other, else the answer goes on and off with every reading */
#define DEADBAND .2                     /* of it, for which the lens stays where it is: a disk of 0.6 px, which nobody sees */
#define AGREES_MS 100.0                 /* ms: a reading that is older says nothing about now */

#endif
