/* SPDX-License-Identifier: GPL-3.0-only */
/* Boxes and the few functions that the bird code needs.  No libm. */
#ifndef BIRD_MATH_H
#define BIRD_MATH_H

#include "bird.h"

static inline double max2(double a, double b) { return b > a ? b : a; }
static inline double min2(double a, double b) { return b < a ? b : a; }
static inline double clip(double a, double low, double high) { return min2(max2(a, low), high); }
static inline int imax(int a, int b) { return b > a ? b : a; }
static inline int imin(int a, int b) { return b < a ? b : a; }
static inline int iclip(int a, int low, int high) { return imin(imax(a, low), high); }
static inline double mag(double a) { return __builtin_fabs(a); }
static inline double root(double a) { return __builtin_sqrt(a); }          /* one instruction */
static inline double hyp(double x, double y) { return root(x * x + y * y); }

/* 1 / n: a division takes as long as thirty other instructions. */
static const double PART[22] = { 0, 1, 1. / 2, 1. / 3, 1. / 4, 1. / 5, 1. / 6, 1. / 7, 1. / 8, 1. / 9, 1. / 10, 1. / 11, 1. / 12, 1. / 13, 1. / 14, 1. / 15, 1. / 16, 1. / 17, 1. / 18, 1. / 19, 1. / 20, 1. / 21 };

/* Natural logarithm of x > 0. */
static inline double ln(double x)
{
    union { double d; unsigned long u; } v = { x };
    long e = (long)(v.u >> 52) - 1023;
    double t, q, s = 0;

    v.u = (v.u & 0xFFFFFFFFFFFFFul) | 1023ul << 52;
    if (v.d > 1.4142135623730951) {
        v.d /= 2;
        e++;
    }
    t = (v.d - 1) / (v.d + 1);
    q = t * t;
    for (int k = 21; k > 0; k -= 2)
        s = s * q + PART[k];
    return 2 * t * s + (double)e * 0.6931471805599453;
}

static inline double log_2(double x) { return ln(x) / 0.6931471805599453; }

/* e to the power of x; 0 below -700, clamped above 700 (never overflows IEEE-754 exponent). */
static inline double ex(double x)
{
    union { unsigned long u; double d; } v;
    double r, s = 1;
    long k;

    if (!(x >= -700.0))
        return 0.0;
    if (x > 700.0)
        return 0x1p1020;
    k = (long)(x / 0.6931471805599453 + (x < 0 ? -0.5 : 0.5));
    r = x - (double)k * 0.6931471805599453;
    for (int i = 13; i > 0; i--)
        s = 1 + s * r * PART[i];
    v.u = (unsigned long)(k + 1023) << 52;
    return s * v.d;
}

/* Logistic sigmoid 1 / (1 + e^-x); 0 at or below -700, 1 at or above +700. */
static inline double share(double x)
{
    if (!(x > -700.0))
        return 0.0;
    if (x >= 700.0)
        return 1.0;
    return 1.0 / (1.0 + ex(-x));
}

/* Boxes are fractions of the picture, 3:2; lengths are fractions of its width. */
static inline struct bird_point mid(struct bird_box b) { return (struct bird_point){ (b.x0 + b.x1) / 2, (b.y0 + b.y1) / 2 }; }
static inline double ext(struct bird_box b) { return max2(b.x1 - b.x0, (b.y1 - b.y0) / 1.5); }
static inline double far(struct bird_point a, struct bird_point b) { return hyp(a.x - b.x, (a.y - b.y) / 1.5); }
static inline double dist(struct bird_box a, struct bird_box b) { return far(mid(a), mid(b)); }

static inline struct bird_box shifted(struct bird_box b, double x, double y)
{
    return (struct bird_box){ b.x0 + x, b.y0 + y, b.x1 + x, b.y1 + y };
}

static inline double iou(struct bird_box a, struct bird_box b)
{
    double i = max2(0, min2(a.x1, b.x1) - max2(a.x0, b.x0)) * max2(0, min2(a.y1, b.y1) - max2(a.y0, b.y0));

    return i / ((a.x1 - a.x0) * (a.y1 - a.y0) + (b.x1 - b.x0) * (b.y1 - b.y0) - i + 1e-12);
}

/* The point lies in the box, which is larger by the share g on every side. */
static inline int has(struct bird_box b, struct bird_point p, double g)
{
    double w = b.x1 - b.x0, h = b.y1 - b.y0;

    return b.x0 - g * w <= p.x && p.x <= b.x1 + g * w && b.y0 - g * h <= p.y && p.y <= b.y1 + g * h;
}

/* The box, larger by the share g on every side. */
static inline struct bird_box wider(struct bird_box b, double g)
{
    double w = b.x1 - b.x0, h = b.y1 - b.y0;

    return (struct bird_box){ b.x0 - g * w, b.y0 - g * h, b.x1 + g * w, b.y1 + g * h };
}

static inline int within(struct bird_box b, struct bird_point p) { return b.x0 < p.x && p.x < b.x1 && b.y0 < p.y && p.y < b.y1; }

/* Two hits of one thing. */
static inline int same_place(struct bird_box a, struct bird_box b)
{
    return iou(a, b) > .25 || dist(a, b) < .6 * max2(ext(a), ext(b));
}

/* How much two lengths differ: half the logarithm of their ratio. */
static inline double fold(double a, double b) { return .5 * mag(ln(max2(a, 1e-4) / b)); }

#endif
