/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * When a half-press pre-captures: in CL and CH at every speed, for the time of
 * d3 (pre-release burst).  With d3 off, and in every case listed below, the
 * release modes are stock.
 */
#include "bp_fw.h"

#define SLOWEST_EV      3               /* 1/8 s */

/* Something else decides what the shutter does, or a half-press must not shoot. */
static uint32_t excluded(void)
{
    static const uint32_t off[] = { SET_FLASH, SET_BRACKETING, SET_MULTIPLE, SET_HDR, SET_PIXEL_SHIFT };

    for (uint32_t k = 0; k < sizeof(off) / sizeof(off[0]); k++)
        if (fw_setting(off[k])) return 1;
    return fw_setting(SET_TIME_KIND) > 1u
        || (fw_interval_on() & 1u) || (fw_focus_on() & 1u) || (fw_timelapse_on() & 1u);
}

/* Upper limit of the exposure time, at most twice the real one; 0 = too long. */
static uint32_t exposure(void)
{
    int32_t time[2] = { 0, 0 }, ev;

    fw_setting_block(SET_TIME, time, sizeof time);
    if (time[0] < 1 || time[0] > 0x400) return 1;               /* not metered yet */
    ev = time[1] / time[0];
    if (time[1] < SLOWEST_EV * time[0]) return 0;
    return ev > 9 ? 1u : 1000u >> ev;
}

/* Pre-capture time of a half-press now, 0 = none. */
uint32_t bp_pre_ms(uint32_t *exposure_ms)
{
    static const uint16_t d3[4] = { 0, 300, 500, 1000 };
    uint32_t pre, speed, ms;

    if (bp_bypassed()) return 0;
    pre = fw_setting(SET_PRE);
    if (pre - 1u > 2u || fw_setting(SET_PHOTO) != 1u) return 0;
    if (fw_setting(SET_MODE) != 1u || fw_setting(SET_KIND) > KIND_CH) return 0;
    speed = fw_setting(SET_SPEED) + 1u;
    if (speed - 1u >= SPEED_MAX || excluded()) return 0;
    ms = exposure();
    if (!ms) return 0;
    if (exposure_ms) *exposure_ms = ms;
    return bp_window_ms(d3[pre], speed, ms);
}

/* d2 does not end the burst of a half-press, which may last for minutes. */
uint32_t bp_max_shots(uint32_t stock)
{
    return bp_phase() ? 0x7FFFFFFFu : stock;
}
