/* SPDX-License-Identifier: GPL-3.0-only */
/* Burst focus: functions and data of the stock Z8 C 3.11 firmware, and the module's state. */
#ifndef BF_FW_H
#define BF_FW_H

#include <stdint.h>
#include "z8_faceprio_abi.h"
#include "z8_nf_shared.h"

#define FW(type, at) ((type)(uintptr_t)(at))

/* ---- when ---- */
#define RELEASE_MODE    UINT64_C(0xA03D47ADC)   /* setting 0x06000108: 1 = continuous */
#define CONTINUOUS      1u
#define BURST_KIND      UINT64_C(0xA03D47AE4)   /* setting 0x0600010A, kept in the other release modes: 0 CL, 1 CH, 3 C30, 4 C120, 5 C60, 6 C15 */
#define KIND_CH         1u
#define HALF_PRESS      UINT64_C(0xA03BD055C)   /* the level the capture state control has been given; also 1 during a full press */

/* ---- subject detection ---- */
#define fw_detection_state FW(uint32_t (*)(uint64_t), 0x410F9EC4)

/* ---- autofocus task (0x40E2B328) ---- */
#define FOCUS_BUSY      UINT64_C(0xA037567D4)   /* not 0: the task has a frame; read and written under FOCUS_MUTEX */
#define FOCUS_MUTEX     UINT64_C(0xA03751380)
#define fw_focus_busy   FW(uint32_t (*)(void), 0x40DB3CE0)
#define fw_lock         FW(uint32_t (*)(uint64_t), 0x40D2C674)
#define fw_unlock       FW(uint32_t (*)(uint64_t), 0x40D2C660)
/* Gives the task a frame: how many parts (1 to 4), and where they are. */
#define fw_give         FW(void (*)(uint32_t, const uint64_t *), 0x40E2B988)
#define PARTS           4u

/* The newest frame that came while the task was busy.  Boot-cleared DRAM of z8_nf_shared.h. */
typedef struct {
    uint32_t waiting;           /* 1: `part` holds a frame; under FOCUS_MUTEX, as t, count and part */
    uint32_t t;                 /* us, when it came */
    uint32_t count;
    uint32_t t_lines;           /* us, when the sensor driver last began to count the lines of a new frame */
    uint64_t part[PARTS];
    uint32_t n_given, n_late;   /* frames given to the task by us, and those that had waited too long */
    uint32_t n_detections;      /* answers of the state selector that were changed */
    uint32_t reserved;
} bf_state;

#define BF_STATE_VA     UINT64_C(0xA1171E880)
#define BF_STATE_END    UINT64_C(0xA1171E900)   /* ZSP1 candidates */
_Static_assert(sizeof(bf_state) == 64u && BF_STATE_VA + sizeof(bf_state) <= BF_STATE_END, "burst-focus state overlaps ZSP1");
#define S               ((volatile bf_state *)(uintptr_t)BF_STATE_VA)

#endif
