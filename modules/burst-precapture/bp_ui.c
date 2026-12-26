/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * What the camera shows, sounds and allows while CL or CH buffers.
 *
 * Derived from Born2Ski/NikonFirmwarePatch photo-tools v18.3 (z8nvme/nvme.c,
 * GPL-3.0), changed for this module on 2026-12-25 and 2026-12-26.  Before the
 * first full press a session looks like the pre-capture of the C modes: no
 * shutter sound, no release indicator, the PRE icon.
 */
#include "bp_fw.h"

enum { SOUND_NONE, SOUND_SHOT, SOUND_ENDED };
enum { SHOT_STOCK = 0, SHOT_SILENT = 1, SHOT_END = 2, SHOT_NONE = 3 };
#define SOUND_FRESH     BP_MS(1500)      /* longer than the slowest frame, 1 per second */

static int sound_fresh(uint64_t now) { return now >= S->t_sound && now - S->t_sound < SOUND_FRESH; }

/* The last photos of a session whose end sound has been posted; the next press of the button ends that. */
static int trailing(uint64_t now) { return S->tail && S->sound == SOUND_ENDED && sound_fresh(now); }

/* The sound task plays a burst as a loop that only its end event stops, and a
 * silent shot after a loud one would cancel that end.  So shots are silent
 * only until the first full press; when the button is let go of later, the end
 * is posted once and nothing after it. */
uint32_t bp_shot_sound(void)
{
    uint64_t now = now_ticks();
    uint32_t phase = bp_phase();

    if (phase == 2u) { S->sound = SOUND_SHOT; S->t_sound = now; return SHOT_STOCK; }
    if (phase && !S->pressed) return SHOT_SILENT;
    if (!phase && !trailing(now)) return SHOT_STOCK;
    if (S->sound == SOUND_SHOT && sound_fresh(now)) { S->sound = SOUND_ENDED; S->t_sound = now; return SHOT_END; }
    if (S->sound == SOUND_ENDED) S->t_sound = now;
    return SHOT_NONE;
}

/* 1 = no release indicator for this photo. */
uint32_t bp_shot_dark(void)
{
    uint32_t phase = bp_phase();

    return phase == 1u || (!phase && trailing(now_ticks()));
}

/* The end of the burst: 1 = without its sound, which has been posted already. */
uint32_t bp_end_sound(uint32_t quiet)
{
    if (S->sound == SOUND_ENDED && sound_fresh(now_ticks())) quiet = 1;
    S->sound = SOUND_NONE;
    return quiet;
}

/* PRE icon: 0 none, 2 white, 3 with the green dot. */
uint32_t bp_icon(void)
{
    static const uint8_t icon[3] = { 2, 3, 0 };
    uint32_t v = fw_pre_icon();

    return v || !bp_pre_ms(0) ? v : icon[bp_phase()];
}

/* The hand-off of the AF area by a button stays possible during the pre-capture;
 * the stock firmware refuses it during a burst in three places. */
uint32_t bp_area_busy(uint64_t caller)
{
    uint32_t busy = fw_area_busy();

    return (busy & 1u) && (uint32_t)caller == AREA_HANDOFF_RETURN && bp_phase() == 1u ? 0u : busy;
}

/* A press of a button, `function` = what it is assigned to: 0 / 1 = ask the
 * stock check with this argument, 2 = refuse.  The stock flag has gaps of some
 * milliseconds between two photos, in which a dial would get through. */
uint32_t bp_button(uint32_t allowed, uint32_t function)
{
    uint32_t phase = bp_phase();

    allowed &= 1u;
    if (!phase) return allowed;
    if (phase == 1u && function - 0x29u < 2u) return 1;     /* AF-area mode, AF-area mode + AF-ON */
    return allowed ? 1u : 2u;
}

/* The settings are committed after every photo, but the AF area is frozen
 * until the burst ends: lift that when the button has changed it, once per
 * change and again after ten photos if it did not take. */
void bp_photo_end(void)
{
    uint32_t wanted, key, n;

    if (bp_phase() != 1u) return;
    wanted = R32(AREA_LIVE) != 0u;
    if (wanted == (uint32_t)(R32(AREA_LATCHED) == 1u)) { S->area = 0; return; }
    key = 0x100u | wanted;
    n = (S->area & 0x101u) == key ? (S->area >> 4 & 15u) + 1u : 10u;
    if (n < 10u) { S->area = key | n << 4; return; }
    S->area = key;
    fw_area_freeze(0);
}
