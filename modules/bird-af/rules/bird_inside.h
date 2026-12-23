/* SPDX-License-Identifier: GPL-3.0-only */
/* What the files of the bird code share. */
#ifndef BIRD_INSIDE_H
#define BIRD_INSIDE_H

#include "bird_math.h"
#include "bird_tune.h"

/* The size is a multiple of eight. */
static inline void clear(void *p, unsigned long size)
{
    for (unsigned long *q = p; size; size -= 8)
        *q++ = 0;
}

/* The value at a share of n sorted ones, between two of them. */
static inline double between(double share, int n, int *k)
{
    double at = share * (n - 1);

    *k = imax(imin((int)at, n - 2), 0);
    return at - *k;
}

static inline double mix(double a, double b, double t) { return t >= .5 ? b - (b - a) * (1 - t) : a + (b - a) * t; }

/* The work on pixels lies in the bank birdnp_v2: that of the rules is full. */
#ifdef Z8_BIRD_AF_HOST_TEST
#define PIXELS __attribute__((noinline))
#else
#define PIXELS __attribute__((noinline, section(".bird_pixels")))
#endif

enum { SIGHT_NONE, SIGHT_STEP, SIGHT_FAST };

static int sight_match(struct bird_sight *g, const struct bird_box *leave, int n, double *step, struct bird_box *moving, int *nmoving);
static int sight_far(struct bird_sight *g, struct bird_box before, struct bird_box now, double *step);
static double sight_loose(struct bird_sight *g, struct bird_box b);

#endif
