/* SPDX-License-Identifier: GPL-3.0-only */
/* C20 pre-capture: functions and data of the stock Z8 C 3.11 firmware, and the module's state. */
#ifndef C20_FW_H
#define C20_FW_H

#include <stddef.h>
#include <stdint.h>
#include "c20_window.h"
#include "z8_nf_shared.h"

#define R8(a)       (*(const volatile uint8_t *)(uintptr_t)(a))
#define R32(a)      (*(const volatile uint32_t *)(uintptr_t)(a))
#define R64(a)      (*(const volatile uint64_t *)(uintptr_t)(a))
#define W8(a, v)    (*(volatile uint8_t *)(uintptr_t)(a) = (uint8_t)(v))
#define W32(a, v)   (*(volatile uint32_t *)(uintptr_t)(a) = (uint32_t)(v))
#define W64(a, v)   (*(volatile uint64_t *)(uintptr_t)(a) = (uint64_t)(v))
#define FW(type, at) ((type)(uintptr_t)(at))

/* ---- settings ---- */
#define SET_MODE        0x06000108u         /* 1 = continuous */
#define SET_KIND        0x0600010Au         /* 1 = CH, 6 = C15 */
#define SET_KIND_ALIAS  0x0600010Cu
#define SET_CH_SPEED    0x040021BEu         /* effective CH speed, 19 = 20 fps */
#define SET_PRE         0x02001C11u         /* d3 pre-release burst: 0 off, 1..3 = 0.3 / 0.5 / 1 s */
#define KIND_CH         1u
#define KIND_C15        6u
#define SPEED_20FPS     19u
#define fw_setting(id)  FW(uint32_t (*)(uint32_t, uint64_t, uint32_t), 0x41012C84)(id, 0x4417945A, 1)
#define fw_rule         FW(uint32_t (*)(uint32_t, uint32_t, uint64_t), 0x410EA70C)
#define fw_store        FW(uint32_t (*)(uint32_t, uint32_t, uint8_t *), 0x41015D6C)
#define fw_batch        FW(uint32_t (*)(const uint32_t *, uint32_t *, uint32_t), 0x406B594C)
#define fw_speed        FW(uint32_t (*)(uint32_t, uint64_t), 0x40F11320)
#define fw_put_derived  FW(uint32_t (*)(uint32_t, volatile uint32_t *, volatile uint32_t *, uint64_t), 0x40ED3E24)
#define fw_dial_table   FW(const c20_position *(*)(uint32_t *), 0x40D4E2CC)
#define fw_dial_get     FW(uint32_t (*)(uint32_t), 0x40D52784)
#define DIAL_AT         0xA0321EFF0ull      /* remembered position of the release-mode dial */
#define MIRROR          0xA03B98570ull      /* shooting settings: +0x6C mode, +0x80 kind, +0x874 CH speed */
/* Spare byte of the saved settings: 0x80 valid, 0x40 C20 chosen.  Same place
 * and bits as Born2Ski's photo-tools, whose other bits are left alone. */
#define SAVED           0xA03D732A5ull
#define SAVED_VALID     0x80u
#define SAVED_C20       0x40u
#define SAVED_DEFAULT   0x3Eu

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

typedef struct { uint32_t mode, kind, x, usable; } c20_position;

/* Session of one half-press.  Two free ranges of the boot-cleared block of
 * z8_nf_shared.h; a standby keeps the contents, see c20_session_ours(). */
typedef struct {
    uint32_t state;             /* C20_* below, anything else = idle */
    uint32_t pre_ms;
    uint64_t t_start, t_tick, t_release, t_end;
    uint32_t pressed;           /* a full press has come in this session */
    uint32_t request;           /* c20_rule -> c20_store */
    uint32_t sound, area;
    uint64_t t_sound;
    uint64_t engine;            /* still pipeline with waiting photos */
    uint32_t held;              /* key of the photo the gate has just sent back, 0 = none */
    uint32_t waiting;           /* photos may be waiting for a wake-up */
    uint32_t n_keep, n_drop, n_unknown, n_wake;
    uint32_t tail;              /* photos of the last session may still be submitted */
    uint32_t reserved[7];
    c20_presses presses;
} c20_state;

#define C20_STATE_VA    UINT64_C(0xA1171D080)
#define C20_STATE_END   UINT64_C(0xA1171D200)
#define C20_STAMPS_VA   UINT64_C(0xA1171D3A0)      /* behind bird-af's anchor at 0xA1171D380 */
#define C20_STAMPS_END  UINT64_C(0xA1171D800)
_Static_assert(C20_STATE_VA + sizeof(c20_state) <= C20_STATE_END, "C20 state overlaps RG45");
_Static_assert(C20_STAMPS_VA + sizeof(c20_stamps) <= C20_STAMPS_END, "C20 stamps overlap CVT1");
#define S       ((volatile c20_state *)(uintptr_t)C20_STATE_VA)
#define STAMPS  ((volatile c20_stamps *)(uintptr_t)C20_STAMPS_VA)

#define C20_MAGIC       0x43320000u         /* 'C2' */
#define C20_ACTIVE      (C20_MAGIC | 1u)
#define C20_RELEASING   (C20_MAGIC | 2u)    /* half-press line dropped, contact not checked yet */
#define C20_CONTACT     (C20_MAGIC | 3u)    /* line dropped, contact still closed: not a release */

static inline uint64_t now_ticks(void)
{
    uint64_t v;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v >> 4;
}

/* Safe Bypass: SAFE.FLAG, or no card with FWEXT.  Before the cards have been
 * probed the chosen release mode counts, since the camera derives the CH speed
 * at start-up. */
static inline int c20_bypassed(void)
{
    const volatile Z8NfControlState *c = z8_nf_ctrl();

    return __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC
        && __atomic_load_n(&c->boot_phase, __ATOMIC_ACQUIRE) == Z8_NF_BOOT_BYPASS;
}

uint32_t c20_chosen(uint32_t mode, uint32_t kind);
uint32_t c20_pre_ms(void);

#endif
