/* SPDX-License-Identifier: GPL-3.0-only */
/* c-burst: the stop test, the choice of the frame, the sound and the number, against the stock rules. */
#include <assert.h>
#include <stdio.h>

#include "cb_rules.h"

#define NO_LIMIT 0x7FFFFFFF

static int32_t least(int32_t a, int32_t b) { return a < b ? a : b; }

/* `free`: free photos of the pool. The camera cuts the buffer at the limit, and the room also at the card. */
static cb_burst burst(uint32_t mode, uint32_t quality, int32_t pending, int32_t free, int32_t card, int32_t limit)
{
    cb_burst b = {mode, quality, pending, 0, least(free, limit), card, free, limit};

    b.room = least(b.buffer, card);
    return b;
}

static void stops(void)
{
    for (uint32_t mode = 0; mode < 12; mode++)
        for (uint32_t quality = 0; quality < 5; quality++)
            for (int32_t pending = 0; pending < 4; pending++)
                for (int32_t free = 0; free < 9; free++)
                    for (int32_t card = 0; card < 9; card++)
                        for (int32_t k = 0; k < 9; k++) {
                            int32_t limit = k == 8 ? NO_LIMIT : k;
                            cb_burst b = burst(mode, quality, pending, free, card, limit);
                            int raw_c = mode >= 3 && mode <= 6 && quality <= 1;
                            int stop = cb_room_seen(&b) <= pending;

                            assert(cb_waits(&b) == (raw_c && limit > pending));
                            if (!raw_c || limit <= pending) {
                                assert(cb_room_seen(&b) == b.room);         /* stock */
                                continue;
                            }
                            assert(stop == (card <= pending));              /* a full card stops, with a full buffer too */
                            if (free <= pending) assert(cb_full(&b, 0));    /* no photo without a place */
                            if (!stop && !cb_full(&b, 0)) assert(b.room > pending);  /* a photo has its place */
                            assert(cb_full(&b, 1));
                        }
}

static void margin(void)
{
    static const struct { uint32_t mode; int32_t margin; } modes[] = {{6, 1}, {CB_C30, 1}, {CB_C60, 2}, {CB_C120, 4}};
    cb_burst b;

    for (unsigned i = 0; i < 4; i++) {
        int32_t least = 1 + modes[i].margin;

        b = burst(modes[i].mode, 1, 1, least, 999, NO_LIMIT);
        assert(cb_full(&b, 0));
        b = burst(modes[i].mode, 1, 1, least + 1, 999, NO_LIMIT);
        assert(!cb_full(&b, 0));
        b.free = least;                             /* the pool knows it before the count does */
        assert(cb_full(&b, 0));
        b.free = CB_NO_COUNT;
        assert(!cb_full(&b, 0));
        b.buffer = b.room = least;                  /* the pool cannot be asked: the count decides */
        assert(cb_full(&b, 0));
    }
    b = burst(CB_C120, 1, 1, 100, 999, 3);          /* the last photos before the limit are taken */
    assert(!cb_full(&b, 0));
    b = burst(CB_C120, 1, 1, 100, 3, NO_LIMIT);     /* and those before the card is full */
    assert(!cb_full(&b, 0));
}

static void calls(void)
{
    assert(cb_call_offset(0x94000001u) == 4 && cb_call_offset(0x97FFFFFFu) == -4);
    assert(cb_call_offset(0x14000001u) == 0 && cb_call_offset(0xD503201Fu) == 0 && cb_call_offset(0) == 0);
}

static void sounds(void)
{
    static const uint32_t type[] = {1, 11, 15, 19, 23, 0, 0};

    for (unsigned i = 0; i < 7; i++) assert(cb_sound(i) == type[i]);
    assert(cb_sound(0xFFFFFFFFu) == 0);
    assert(!cb_sound_due(5000000, 5000000) && !cb_sound_due(5000000 + CB_SOUND_GAP_US - 1, 5000000));
    assert(cb_sound_due(5000000 + CB_SOUND_GAP_US, 5000000));
    assert(!cb_sound_due(5000000, 5050000));        /* still plays */
    assert(cb_sound_due(5000000, 6000000) && cb_sound_due(0, 5000000));     /* the clock was set back */
}

static void numbers(void)
{
    for (int32_t count = 0; count <= 450; count++) {
        assert(cb_shown(count, -1) == count);
        for (int32_t free = 0; free <= 450; free++) {
            int32_t n = cb_shown(count, free);

            assert((n == 0) == (count == 0) && n <= count);
            if (free + CB_SHOWN_SLACK >= count) assert(n == count);
            else assert(n == (free ? free : 1));
        }
    }
}

int main(void)
{
    stops();
    margin();
    calls();
    sounds();
    numbers();
    puts("c-burst: rules passed");
    return 0;
}
