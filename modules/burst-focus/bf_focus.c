/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * CL and CH bursts: the subject detection and the autofocus get more of the
 * frames that the sensor delivers.  Nothing about how they judge a frame or
 * drive the lens is changed.
 *
 * Detection.  At 120 frames a second the stock firmware spreads one detection
 * over four frames.  The states used here do it in one, as the stock firmware
 * itself does at low frame rates.  Idea and state numbers: "Detection 60/s"
 * of Born2Ski/NikonFirmwarePatch photo-tools v19.0 beta 2 (z8nvme/detrate.inc,
 * GPL-3.0), rewritten and reduced to the states of CL and CH, 2026-12-27.
 *
 * Autofocus.  A frame that comes while the autofocus task still works on the
 * one before is dropped by the stock firmware, and the task then sleeps until
 * the next.  Here that frame waits, and the task gets it when it is done.
 *
 * Both also run while modules/bird-af leads, and change nothing in it.  Its
 * focus reckons by the time of each reading, and in a half-press it gets up to
 * 120 readings a second already.  Measured on a camera at CH 20: more rounds of
 * the focus and a steadier lock, and as few looks used by its rules as before;
 * see docs/features-and-usage.md.
 */
#include "bf_fw.h"

#define FRESH_US  7000u         /* a waiting frame must be younger; frames are 8.3 ms apart */
#define WAKE_US   300u          /* by so much the lines of the same frame may begin after it was announced */

static inline uint32_t word(uint64_t at) { return *(const volatile uint32_t *)(uintptr_t)at; }

static inline uint32_t now_us(void)
{
    uint64_t v;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return (uint32_t)(v / 24u);
}

static int active(void)
{
    return (word(HALF_PRESS) & 1u) && word(RELEASE_MODE) == CONTINUOUS && word(BURST_KIND) <= KIND_CH
        && !word(Z8_DRAM_PHOTO_VIDEO_SW_VA) && !z8_nf_is_safe_bypass() && !word(Z8_NF_STANDBY_QUIESCE_VA);
}

/* 0x410FA1BC: the detection state for this frame. */
uint32_t bf_detection(uint64_t frame)
{
    const uint32_t state = fw_detection_state(frame);

    /* 0x206: four frames.  0x20B, 0x20C: the frames before a photo, without a detection. */
    if ((state != 0x206u && state != 0x20Bu && state != 0x20Cu) || !active())
        return state;
    S->n_detections++;
    return 0x208u;
}

/* 0x40DAEF80: the sensor driver begins to count the lines of a new frame, and those of the one before are gone. */
void bf_lines(void)
{
    S->t_lines = now_us();
}

/* 0x40DABAA0: a new frame has come; is the task busy?  0: the caller gives it the frame, else the frame is dropped. */
uint32_t bf_arrival(uint32_t count, const volatile uint64_t *part)
{
    uint32_t busy;

    if (!active())
        return fw_focus_busy();
    fw_lock(FOCUS_MUTEX);
    busy = word(FOCUS_BUSY);
    S->waiting = 0;                                     /* this one is newer */
    if (busy && count - 1u < PARTS) {
        for (uint32_t i = 0; i < count; i++)
            S->part[i] = part[i];
        S->count = count;
        S->t = now_us();
        S->waiting = 1;
    }
    fw_unlock(FOCUS_MUTEX);
    return busy;
}

/* 0x40E2B594: the task is done and goes to sleep.  It gets the waiting frame only while the lines of that frame are the ones being counted. */
void bf_done(void)
{
    uint64_t part[PARTS];
    uint32_t count = 0, t, age;

    if (!S->waiting || !active())
        return;
    fw_lock(FOCUS_MUTEX);
    if (S->waiting && !word(FOCUS_BUSY)) {
        S->waiting = 0;
        t = S->t;
        age = now_us() - t;
        if (age < FRESH_US && (int32_t)(S->t_lines - t) <= (int32_t)WAKE_US) {
            count = S->count;
            for (uint32_t i = 0; i < count; i++)
                part[i] = S->part[i];
            *(volatile uint32_t *)(uintptr_t)FOCUS_BUSY = 1;
            S->n_given++;
        } else {
            S->n_late++;
        }
    }
    fw_unlock(FOCUS_MUTEX);
    if (count)
        fw_give(count, part);
}
