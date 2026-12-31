/* SPDX-License-Identifier: GPL-3.0-only */
/* C15 / C30 / C60 / C120 bursts: the decisions, without any camera address. */
#ifndef CB_RULES_H
#define CB_RULES_H

#include <stdint.h>

#define CB_C30          3u          /* C30 3, C120 4, C60 5, C15 6 */
#define CB_C120         4u
#define CB_C60          5u
#define CB_NO_COUNT     0x7FFFFFFF
#define CB_SOUND_GAP_US 45000u      /* from the expected end of one sound to the next */
#define CB_SHOWN_SLACK  8           /* photos on their way do not make the number jump */

typedef struct {
    uint32_t mode;                  /* C mode of the burst */
    uint32_t quality;               /* 0 RAW + JPEG, 1 RAW, others without RAW */
    int32_t pending;                /* photos taken but not submitted yet */
    int32_t room;                   /* min(buffer, card), in photos */
    int32_t buffer;                 /* buffer, also cut by the limit */
    int32_t card;                   /* card, in photos */
    int32_t free;                   /* free photos of the pool at this moment. Not known: CB_NO_COUNT */
    int32_t limit;                  /* photos left until the limit of 1 to 3 seconds after the full press. None: 0x7FFFFFFF */
} cb_burst;

/* The burst may wait for the buffer. The limit after the full press still ends it as in stock. */
static inline int cb_waits(const cb_burst *b)
{
    return b->mode - CB_C30 <= 3u && b->quality <= 1u && b->limit > b->pending;
}

/* The free photos that the stop test sees. Stock stops at room <= pending. A full card still stops, also
 * when the buffer is full too: then no photo may leave the buffer any more. */
static inline int32_t cb_room_seen(const cb_burst *b)
{
    int card_full = b->card <= b->pending || b->room < b->buffer;   /* the second: the card cut the room */

    return cb_waits(b) && b->buffer <= b->pending && !card_full ? b->pending + 1 : b->room;
}

/* Photos that stay free: those of about 33 ms, because the counts may be late by some frames. */
static inline int32_t cb_margin(uint32_t mode)
{
    return mode == CB_C120 ? 4 : mode == CB_C60 ? 2 : 1;
}

/* The buffer cannot take the photo of this frame. `no_room`: one of the flags 0x55 and 0x56. */
static inline int cb_full(const cb_burst *b, int no_room)
{
    int32_t least = b->pending + cb_margin(b->mode);

    if (no_room || b->room <= b->pending || b->free <= least) return 1;
    /* The late count has the margin only while the buffer is what limits the burst. Otherwise the
     * limit or the end of the card would never be reached. */
    return b->buffer <= least && b->limit > b->buffer && b->room == b->buffer;
}

/* Offset of a BL instruction in bytes, 0 if the word is none. */
static inline int32_t cb_call_offset(uint32_t word)
{
    return word >> 26 == 0x25u ? (int32_t)(word << 6) >> 4 : 0;
}

/* The stock sound of one photo in CL and CH, for shutter sound type A to E. 0: no such type. */
static inline uint32_t cb_sound(uint32_t type)
{
    return type > 4u ? 0u : type ? type * 4u + 7u : 1u;
}

/* `due`: expected end of the last sound. A value far ahead is from another start of the clock. */
static inline int cb_sound_due(uint64_t now, uint64_t due)
{
    return now >= due + CB_SOUND_GAP_US || now + 1000000u <= due;
}

/* The number on the display. `count`: the exact number behind the one that stock rounds up to tens.
 * `free`: free photos of the pool if the half-press shows a calculated number, else -1. */
static inline int32_t cb_shown(int32_t count, int32_t free)
{
    if (count == 0 || free < 0 || free + CB_SHOWN_SLACK >= count) return count;
    return free > 0 ? free : 1;     /* 0 would mean that no photo can be taken */
}

#endif /* CB_RULES_H */
