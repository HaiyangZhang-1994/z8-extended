/* SPDX-License-Identifier: GPL-3.0-only */
/* CL / CH pre-capture: functions and data of the stock Z8 C 3.11 firmware, and the module's state. */
#ifndef BP_FW_H
#define BP_FW_H

#include <stddef.h>
#include <stdint.h>
#include "bp_window.h"
#include "z8_nf_shared.h"

#define R8(a)       (*(const volatile uint8_t *)(uintptr_t)(a))
#define R32(a)      (*(const volatile uint32_t *)(uintptr_t)(a))
#define R64(a)      (*(const volatile uint64_t *)(uintptr_t)(a))
#define W8(a, v)    (*(volatile uint8_t *)(uintptr_t)(a) = (uint8_t)(v))
#define W32(a, v)   (*(volatile uint32_t *)(uintptr_t)(a) = (uint32_t)(v))
#define W64(a, v)   (*(volatile uint64_t *)(uintptr_t)(a) = (uint64_t)(v))
#define FW(type, at) ((type)(uintptr_t)(at))

/* ---- settings ---- */
#define SET_PHOTO       0x00002200u         /* 1 = photo mode */
#define SET_MODE        0x06000108u         /* 1 = continuous */
#define SET_KIND        0x0600010Au         /* 0 = CL, 1 = CH, others = C modes */
#define SET_SPEED       0x040021BEu         /* effective CL / CH speed: frames per second - 1 */
#define SET_PRE         0x02001C11u         /* d3 pre-release burst: 0 off, 1..3 = 0.3 / 0.5 / 1 s */
#define SET_TIME_KIND   0x06000305u         /* 2 = bulb, 3 = time */
#define SET_TIME        0x00002108u         /* effective shutter speed: { steps per EV, value }, 1 s = 0 */
#define SET_FLASH       0x04002B01u         /* a flash is ready */
#define SET_BRACKETING  0x0000212Bu
#define SET_MULTIPLE    0x0700050Eu         /* multiple exposure */
#define SET_HDR         0x07000685u
#define SET_PIXEL_SHIFT 0x06006200u
#define SET_MAX_SHOTS   0x06001722u         /* d2 maximum shots per burst */
#define KIND_CH         1u
#define SPEED_MAX       20u
#define fw_setting(id)  FW(uint32_t (*)(uint32_t, uint64_t, uint32_t), 0x41012C84)(id, 0x4417945A, 1)
#define fw_setting_block(id, to, size) \
    FW(uint32_t (*)(uint32_t, void *, uint32_t, uint64_t, uint32_t), 0x41012D68)(id, to, size, 0x4417945A, 1)
#define fw_interval_on  FW(uint32_t (*)(void), 0x40FB3488)      /* interval timer is running */
#define fw_focus_on     FW(uint32_t (*)(void), 0x40FB4758)      /* focus shift is running */
#define fw_timelapse_on FW(uint32_t (*)(void), 0x40FB5F64)

/* ---- shutter ---- */
#define fw_line         FW(void (*)(uint64_t, uint64_t), 0x40FD9350)
#define PIN_HALF        0x3Bu
#define PIN_FULL        0x3Cu
#define LINES           0x0D15100Cull       /* bit 4: half-press line */
#define CONTACTS        0xA0320169Cull      /* bit 31: half-press contact, follows a release by 42..110 ms */
#define CSC_HALF        0xA03BD055Cull      /* the levels the capture state control has been given */
#define CSC_FULL        0xA03BD0560ull
#define EV_HALF_ON      0x0408001Au
#define EV_PHOTO_DONE   0x040D0017u

/* ---- GUI timer: one-shot, 32-byte slots ---- */
#define fw_timer        FW(uint32_t (*)(uint32_t, uint32_t, void (*)(void)), 0x403D7084)
#define TIMER_SLOT      0x2Eu               /* never used by the stock firmware */
#define TIMER_AT        (0xA032B4860ull + TIMER_SLOT * 32u)

/* ---- still pipeline ---- */
#define fw_submit       FW(uint32_t (*)(uint64_t), 0x40D16950)
#define fw_aborted      FW(uint32_t (*)(uint64_t), 0x40EA6A2C)
#define fw_engine_event FW(void (*)(uint64_t, uint32_t), 0x40C00348)
enum { CTX_ENGINE = 0x08, CTX_ABORT = 0x10, CTX_RECORD = 0x18, RECORD_PHOTO = 0x790, JOB_NODE = 0x10, NODE_NEXT = 0x08 };

/* ---- shooting display, sound, buttons ---- */
#define fw_pre_icon     FW(uint32_t (*)(void), 0x40F7AFEC)
#define fw_area_busy    FW(uint32_t (*)(void), 0x40FDE5EC)
#define fw_area_freeze  FW(void (*)(uint32_t), 0x40ECFCFC)
#define AREA_HANDOFF_RETURN 0x40FB960Cu
#define AREA_LIVE       0xA03B9921Cull      /* AF-area button: wanted now / latched by the burst */
#define AREA_LATCHED    0xA03B99224ull

/* The screen's current view: 1 menu, 2 playback or the review of a new photo, 3 shooting, 0 while it changes. */
#define VIEW_POINTER    0xA032280C8ull
#define VIEW_ID         0x54u
#define VIEW_READY      0xD0u               /* 1: the view is up */
#define VIEW_MENU       1u
#define VIEW_PLAYBACK   2u
#define VIEW_SHOOTING   3u
#define fw_page         FW(uint64_t (*)(void), 0x403DBDB4)      /* the topmost page; its first word: id << 16 */
#define PAGE_SHOOTING   0x5D7u              /* others in the shooting view: the i menu 0x5D8, settings overlays */
#define PLAYBACK_MEMORY 0xA03F31A6Cull      /* not 0: real playback, not the review */

/* Session of one half-press.  Two free ranges of the boot-cleared block of
 * z8_nf_shared.h; a standby keeps the contents, see bp_session_ours(). */
typedef struct {
    uint32_t state;             /* BP_* below, anything else = idle */
    uint32_t pre_ms;
    uint64_t t_start, t_tick, t_release, t_end;
    uint32_t pressed;           /* a full press has come in this session */
    uint32_t exposure_ms;       /* upper limit of the exposure time */
    uint32_t sound, area;
    uint64_t t_sound;
    uint64_t engine;            /* still pipeline with waiting photos */
    uint32_t held;              /* key of the photo the gate has just sent back, 0 = none */
    uint32_t waiting;           /* photos may be waiting for a wake-up */
    uint32_t n_keep, n_drop, n_unknown, n_wake;
    uint32_t tail;              /* photos of the last session may still be submitted */
    uint32_t reserved;
    uint64_t t_screen;          /* a half-press waits for the shooting screen: last seen without it */
    uint64_t t_half;            /* that half-press */
    uint32_t reserved2[2];
    bp_presses presses;
} bp_state;

#define BP_STATE_VA    UINT64_C(0xA1171D080)
#define BP_STATE_END   UINT64_C(0xA1171D200)
#define BP_STAMPS_VA   UINT64_C(0xA1171D3A0)      /* behind bird-af's anchor at 0xA1171D380 */
#define BP_STAMPS_END  UINT64_C(0xA1171D800)
_Static_assert(BP_STATE_VA + sizeof(bp_state) <= BP_STATE_END, "burst-precapture state overlaps RG45");
_Static_assert(BP_STAMPS_VA + sizeof(bp_stamps) <= BP_STAMPS_END, "burst-precapture stamps overlap CVT1");
#define S       ((volatile bp_state *)(uintptr_t)BP_STATE_VA)
#define STAMPS  ((volatile bp_stamps *)(uintptr_t)BP_STAMPS_VA)

#define BP_MAGIC       0x42500000u         /* 'BP' */
#define BP_ACTIVE      (BP_MAGIC | 1u)
#define BP_RELEASING   (BP_MAGIC | 2u)    /* half-press line dropped: a release once the contact is open */
#define BP_STARTING    0x5354u             /* no session yet: one of two tasks is starting it */

static inline uint64_t now_ticks(void)
{
    uint64_t v;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v >> 4;
}

uint32_t bp_exposure_ms(void);
int bp_too_early(void);
uint32_t bp_pre_ms(uint32_t *exposure_ms);
uint32_t bp_phase(void);            /* 0 = no session, 1 = buffering, 2 = the full press is held */

#endif
