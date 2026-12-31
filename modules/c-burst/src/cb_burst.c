/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * C15 / C30 / C60 / C120: exact remaining-shots number, bursts that slow down when the buffer is full,
 * and a shutter sound that follows them.
 *
 * Waiting for the buffer instead of stopping, and the four sites in the frame handler 0x40F80608, come from
 * Born2Ski/NikonFirmwarePatch photo-tools v18.3 (HN35, z8precapture/firmware.c, GPL-3.0). Written again for
 * this module and changed 2026-12-30 and 2026-12-31: C15 and C120, the limit after the full press still
 * ends the burst, so does a full card, a margin, and the free photos are asked from the pool.
 */
#include "cb_rules.h"
#include "z8_features.h"

#define R8(a)       (*(const volatile uint8_t *)(uintptr_t)(a))
#define R32(a)      (*(const volatile uint32_t *)(uintptr_t)(a))
#define R64(a)      (*(const volatile uint64_t *)(uintptr_t)(a))
#define FW(type, at) ((type)(uintptr_t)(at))

/* ---- burst ---- */
#define MODE            0xA03BC6BC8ull
#define QUALITY         0xA03D482C8ull
#define PENDING         0xA03BC5FE8ull
#define LIMIT           0xA0292BB68ull
#define ROOM            0xA0292BB90ull
#define BUFFER          0xA0292BB9Cull
#define FLAG_OBJECT     0xA03BC1E48ull      /* +0x20: reads a flag. 0x55, 0x56: no room */
#define fw_room         FW(uint32_t (*)(void), 0x40F97A7C)
#define fw_skip_frame   FW(uint32_t (*)(uint32_t, uint32_t), 0x40F84ECC)

/* ---- number on the display ---- */
#define HALF_PRESS      0xA03BC6B98ull      /* byte: pre-capture of a half-press runs */
#define COUNTED         0xA03BC6BA4ull      /* byte: 1 = the number comes from the pool, 0 = it is calculated */
#define SIZE_CALL       0x40F98C4Cull       /* bl <pool units of a photo>. NFP leads it to its own function for RAW */
#define POOL            0x39u
#define fw_pool_free    FW(uint32_t (*)(uint32_t, uint32_t), 0x4104D654)

/* ---- sound of a C burst ---- */
#define SOUND_STATE     0xA03BC7010ull      /* 0 silent, 1 plays, 2 stops */
#define SOUND_C         0xA03BC7009ull      /* byte: 1 = the running sound is the endless one of a C burst */
#define SOUND_END       0xA03BC7018ull      /* expected end in microseconds */
#define SOUND_LATE      0xA03BC2D60ull      /* byte: the endless sound waits until the last sound has ended */
#define BURST_PHASE     0xA03BC2AF4ull      /* 1 starts, 0 runs, its sound has been started, 2 and 3 ends */
#define SET_SOUND_TYPE  0x02006101u
#define fw_sound_stop   FW(void (*)(void), 0x40F9D00C)
#define fw_sound_play   FW(void (*)(uint32_t, uint32_t), 0x40F9CE60)
#define fw_micros       FW(void (*)(uint64_t *), 0x40C7C778)
#define fw_setting(id)  FW(uint32_t (*)(uint32_t, uint64_t, uint32_t), 0x41012C84)(id, 0xA029CAE6C, 1)

/* The count of the remaining shots writes it, next to ROOM and BUFFER. 0 before the first count, as they are. */
static volatile int32_t card_room;

/* These belong to the task that handles the frames of a C burst. */
static uint8_t was_full;                    /* the endless sound of this burst has been stopped */
static uint32_t photo_sound;                /* from then on: the sound of one photo, 0 = none */

/* Free photos of the pool now, for the picture size of the release mode. CB_NO_COUNT: cannot tell. */
static int32_t pool_free(uint32_t mode)
{
    int32_t offset = cb_call_offset(R32(SIZE_CALL));
    uint32_t units = offset ? FW(uint32_t (*)(uint32_t, uint32_t), SIZE_CALL + (int64_t)offset)(1, mode) : 0u;

    return units ? (int32_t)fw_pool_free(POOL, units) : CB_NO_COUNT;
}

static uint32_t no_room_flags(void)
{
    uint64_t object = R64(FLAG_OBJECT);
    uint32_t (*flag)(uint32_t);

    if (!object) return 0;
    flag = FW(uint32_t (*)(uint32_t), R64(object + 0x20u));
    return (flag(0x55u) | flag(0x56u)) & 1u;
}

static int read_burst(cb_burst *b)
{
    if (z8_system_state() != Z8_SYSTEM_READY) return 0;
    b->mode = R32(MODE);
    b->quality = R32(QUALITY);
    b->pending = (int32_t)R32(PENDING);
    b->room = (int32_t)R32(ROOM);
    b->buffer = (int32_t)R32(BUFFER);
    b->card = card_room;
    b->free = CB_NO_COUNT;
    b->limit = (int32_t)R32(LIMIT);
    return cb_waits(b);
}

/* Stop test, 0x40F80608: the free photos. */
uint32_t cb_room(void)
{
    uint32_t stock = fw_room();
    cb_burst b;

    if (!read_burst(&b)) return stock;
    b.room = (int32_t)stock;
    return (uint32_t)cb_room_seen(&b);
}

/* Stop test, 0x40F80668 and 0x40F8067C: the flags "no room". */
uint32_t cb_flag(uint32_t stock)
{
    cb_burst b;

    return read_burst(&b) ? 0u : stock;
}

/* The buffer is full. The stock sound of a C burst is one endless sound, which would go on evenly. */
static void sound_of_full_buffer(void)
{
    if (R32(BURST_PHASE) || R8(SOUND_C) != 1u || R32(SOUND_STATE) != 1u) return;
    was_full = 1;
    photo_sound = cb_sound(fw_setting(SET_SOUND_TYPE));
    fw_sound_stop();
}

/* From then on a photo has the sound of a photo in CH, which ends by itself. The endless one is never
 * started again in this burst. */
static void sound_of_photo(void)
{
    uint64_t now = 0;

    if (!was_full || !photo_sound || R8(SOUND_C) || R8(SOUND_LATE) || R32(SOUND_STATE)) return;
    fw_micros(&now);
    if (cb_sound_due(now, R64(SOUND_END))) fw_sound_play(photo_sound, 0);
}

/* 0x40F80A2C: bit 0 = no photo of this frame. */
uint32_t cb_frame(uint32_t rate, uint32_t mode)
{
    uint32_t skip;
    cb_burst b;

    if (R32(BURST_PHASE)) was_full = 0;     /* a burst starts or ends */
    if (!read_burst(&b)) return fw_skip_frame(rate, mode);
    b.free = pool_free(b.mode);
    if (cb_full(&b, (int)no_room_flags())) {
        sound_of_full_buffer();
        return 1;
    }
    skip = fw_skip_frame(rate, mode);
    if (!(skip & 1u)) sound_of_photo();
    return skip;
}

/* 0x40F99378: the number of a C mode. `rounded` is the stock result, `card` the photos that the card takes. */
uint32_t cb_number(uint32_t count, uint32_t rounded, uint32_t card)
{
    int32_t free = -1;

    card_room = (int32_t)card;
    if (z8_system_state() != Z8_SYSTEM_READY) return rounded;
    if (count && R8(HALF_PRESS) && !R8(COUNTED)) {
        free = pool_free(R32(MODE));
    }
    return (uint32_t)cb_shown((int32_t)count, free);
}
