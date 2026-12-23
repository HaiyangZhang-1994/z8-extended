/* SPDX-License-Identifier: GPL-3.0-only
 * Core 2 HD: enlarged crops of the live view on the second accelerator (Slot 36).
 *   - state, arming by menu or M1DIAG.REQ, the bundle in place, the crop, Slot 29 given back
 *   - FACE_C2 for people, and what its answer does to the AF packet (Hook B1)
 * The state block 'BHAF' @ 0x0A11720000 keeps its layout for the probes.
 */
#ifndef Z8_C2_HD_H
#define Z8_C2_HD_H

#include <stddef.h>
#include <stdint.h>
#include "z8_hd_crop.h"
#include "z8_m1_u384_arm64.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed Boot-Zeroed Static DRAM Control Block ('BHAF' @ 0x0A11720000)
 *    Strictly inside verified free gap 0x0A11720000..0x0A117243FF (after C2L3 @ FE00, before 0x0A11724400 4400)
 * ============================================================================ */

#include "../../core/include/z8_af_photo_layout.h"
#define Z8_BHAF_STATE_VA Z8_NF_BHAF_STATE_VA
#define Z8_BHAF_MAGIC               0x46414842u /* 'BHAF' */
#define Z8_BHAF_VERSION             1u          /* Kept 1 for 100% probe backwards-compatibility */

/* Slot 3 arena temporary [3, 256, 384] BGR planar uint8 input buffer (294,912 B = 0x48000 B)
 * Lives strictly inside +0x001000..+0x048FFF (< +0x050000 FACENP.BIN load offset, 0 overlap!) */
#define Z8_BHAF_SLOT3_IMG_OFF       0x001000u
#define Z8_BHAF_SLOT3_IMG_BYTES     (3u * 256u * 384u) /* 294,912 B = 0x48000 */

/* Slot 36 int16 output offsets inside arena_aligned for bundles that do not name them (v4) */
#define Z8_BHAF_OFF_COARSE_I16      0x026000u /* [33, 8, 12] int16 = 6,336 B  */
#define Z8_BHAF_OFF_FINE_I16        0x029000u /* [22, 16, 24] int16 = 16,896 B */

/* Control bits (z8_bhaf_state_t.ctrl_flags) */
#define Z8_BHAF_CTRL_ARMED          (1u << 0)  /* Armed by the menu or M1DIAG.REQ stage=4 model=face */
#define Z8_BHAF_CTRL_DISARM_REQ     (1u << 5)  /* Disarm & run Scheme A Slot 29 restore        */
#define Z8_BHAF_CTRL_PEOPLE_BENCH   (1u << 12) /* C 4.71r6c15: People mode Slot 36 (FACE_C2_384.BIN) */
#define Z8_BHAF_CTRL_RUN_BODYNP     (1u << 13) /* C 4.71r6c15: Enable BODYNP V1 in People serial loop */
#define Z8_BHAF_CTRL_PEOPLE_DEADLINE (1u << 14)/* C 4.71r6c15: Deadline-paced 30 Hz People worker */
#define Z8_BHAF_CTRL_FORCE_ZOOM     (1u << 15)
#define Z8_BHAF_CTRL_ASYNC_SPLIT    (1u << 16) /* Phase 3: Split-frame 30 Hz async scheduler */

/* Persistent 512-byte 'BHAF' state block @ 0x0A11720000 (0 ROM globals!) */
typedef struct z8_bhaf_state {
    /* +0x000..+0x03F: Identity & Control */
    uint32_t magic;            /* +0x000: 'BHAF'                                     */
    uint32_t version;          /* +0x004: 1                                          */
    uint32_t ctrl_flags;       /* +0x008: Z8_BHAF_CTRL_*                             */
    uint32_t active;           /* +0x00C: 1 while a bundle runs on Slot 36           */
    uint32_t last_hil_gen;     /* +0x010: last processed req reload epoch            */
    uint32_t model_ready;      /* +0x014: 1 once the bundle is committed & rt_inited */
    uint32_t last_err;         /* +0x018: 0=OK or negative/loader error code         */
    uint32_t last_subj_mode;   /* +0x01C: last observed CVT1 subj_mode               */
    uint32_t reserved0[2];
    uint32_t last_crop_x0;     /* +0x028: active HD crop ROI in 384x256 space        */
    uint32_t last_crop_y0;     /* +0x02C */
    uint32_t last_crop_w;      /* +0x030 */
    uint32_t last_crop_h;      /* +0x034 */
    uint32_t fine_scale_q24;   /* +0x038: cached bundle fine_out_scale * 2^24        */
    uint32_t coarse_scale_q24; /* +0x03C: cached bundle coarse_out_scale * 2^24      */
    uint32_t reserved1[16];

    /* +0x080..+0x0BF: Live Counters */
    uint32_t worker_ticks;     /* +0x080 */
    uint32_t crop_ok;          /* +0x084 */
    uint32_t crop_skips;       /* +0x088 */
    uint32_t c2_submits;       /* +0x08C */
    uint32_t c2_completes;     /* +0x090 */
    uint32_t c2_errors;        /* +0x094 */
    uint32_t c2_last_us;       /* +0x098: Core 2 Slot 36 inference round-trip us     */
    uint32_t dec_last_us;      /* +0x09C: ARM64 pure-integer head decode duration us */
    uint32_t reserved2;
    uint32_t last_c2_dets;     /* +0x0A4 */
    uint32_t reserved3[4];
    uint32_t restore_ok_cnt;   /* +0x0B8: Active Scheme A Slot 29 restores completed */
    uint32_t last_dsp_st;      /* +0x0BC */
    uint32_t reserved4[16];
    uint32_t last_l0_w;        /* +0x100: live Layer 0 width (1024 LCD / 1280 EVF)   */
    uint32_t last_l0_h;        /* +0x104: live Layer 0 height (682 LCD / 852 EVF)    */
    uint32_t reserved5[2];
    uint32_t menu_sync;        /* +0x110: 1<<16 | menu mode<<8 | menu epoch applied  */
    uint32_t reserved6[3];

    uint32_t reserved_tail[24]; /* +0x120..+0x17F: Z8_BHAF_RT_*                      */
    uint32_t reserved7[32];
} z8_bhaf_state_t;

/* Per-frame microsecond benchmark telemetry ring ('BHR1' @ 0x0A11720200, 4,128 B)
 * Strictly inside verified free static DRAM gap 0x0A11720200..0x0A117243FF! */
#define Z8_BHAF_RING_VA             UINT64_C(0x0A11720200)
#define Z8_BHAF_RING_MAGIC          0x31524842u /* 'BHR1' */
#define Z8_BHAF_RING_VERSION        1u
#define Z8_BHAF_RING_CAP            256u

typedef struct z8_bhaf_ring_entry {
    uint32_t seq;               /* +0x00: monotonic frame seq within current bundle load */
    uint32_t c2_us;             /* +0x04: exact Core 2 Slot 36 round-trip us             */
    uint16_t crop_us;           /* +0x08: total NV12->BGR + CIVAC duration us            */
    uint16_t max_strip_hold_us; /* +0x0A: peak POOL_MUTEX hold across all strips us      */
    uint16_t dec_us;            /* +0x0C: ARM64 pure-integer head decode duration us     */
    uint16_t meta;              /* +0x0E: [7:0]=n_dets, [11:8]=strips, [15:12]=img_mode  */
} z8_bhaf_ring_entry_t;

_Static_assert(sizeof(z8_bhaf_ring_entry_t) == 16u, "z8_bhaf_ring_entry_t must be 16 B");

typedef struct z8_bhaf_bench_ring {
    uint32_t magic;             /* +0x00: 'BHR1' */
    uint32_t version;           /* +0x04: 1 */
    uint32_t write_idx;         /* +0x08: monotonic write count */
    uint32_t in_w;              /* +0x0C */
    uint32_t in_h;              /* +0x10 */
    uint32_t n_regs;            /* +0x14 */
    uint32_t bundle_crc32;      /* +0x18 */
    uint32_t zoom_pct;          /* +0x1C */
    z8_bhaf_ring_entry_t entries[Z8_BHAF_RING_CAP];
} z8_bhaf_bench_ring_t;

_Static_assert(sizeof(z8_bhaf_bench_ring_t) == 4128u, "z8_bhaf_bench_ring_t must be 4128 B");
_Static_assert((Z8_BHAF_RING_VA + sizeof(z8_bhaf_bench_ring_t)) <= UINT64_C(0x0A11724400),
               "BHR1 must fit strictly before reserved tail @ 0x0A11724400");

/* Named indices inside z8_bhaf_state_t.reserved_tail[24] (+0x120..+0x17F) */
#define Z8_BHAF_RT_CROP_LAST_US        0u
#define Z8_BHAF_RT_MAX_STRIP_HOLD_US   1u
#define Z8_BHAF_RT_ACTIVE_IN_W         2u
#define Z8_BHAF_RT_ACTIVE_IN_H         3u
#define Z8_BHAF_RT_ACTIVE_N_REGS       4u
#define Z8_BHAF_RT_ACTIVE_STRIPS       5u
#define Z8_BHAF_RT_IMG_BUF_MODE        6u /* 0=slot3_low_384, 2=slot3_full, 3=cdnn_arena_ovl */
#define Z8_BHAF_RT_ZOOM_PCT_OVERRIDE   7u /* 0=FSM/mode crop, 20..100=fixed center zoom sweep */
#define Z8_BHAF_RT_LAST_NEUPRO_RC      8u
#define Z8_BHAF_RT_ACTIVE_FINE_C       9u
#define Z8_BHAF_RT_ACTIVE_COARSE_C     10u
#define Z8_BHAF_RT_ACTIVE_P3_C         11u
#define Z8_BHAF_RT_OFF_COARSE          12u
#define Z8_BHAF_RT_OFF_FINE            13u
#define Z8_BHAF_RT_OFF_P3              14u
#define Z8_BHAF_RT_P3_SCALE_Q24        15u
#define Z8_BHAF_RT_PEAK_ARENA          16u
#define Z8_BHAF_RT_IMG_ARM_LO          17u
#define Z8_BHAF_RT_IMG_DSP_VA          18u
#define Z8_BHAF_RT_PEAK_STRIP_HOLD_US  19u

_Static_assert(sizeof(z8_bhaf_state_t) == 512u, "z8_bhaf_state_t must be exact 512 B");
_Static_assert(offsetof(z8_bhaf_state_t, worker_ticks) == 0x080u, "counters must be at +0x80");
_Static_assert(offsetof(z8_bhaf_state_t, reserved_tail) == 0x120u, "reserved_tail must be at +0x120");
_Static_assert((Z8_BHAF_STATE_VA + sizeof(z8_bhaf_state_t)) <= UINT64_C(0x0A11724400),
               "BHAF must fit strictly before reserved tail @ 0x0A11724400");

/* ============================================================================
 * 2. Pure-Integer Core APIs (Testable on Host ASan/UBSan/TSan & Bare-Metal EL1)
 * ============================================================================ */

uint32_t z8_bhaf_f32_bits_to_q24(uint32_t bits);

/* Parse M1DIAG.REQ tokens (stage=4|0, model=face, bodynp=0, deadline=0, force_zoom=1, async_split=0,
 * zoom_pct=20..100). Returns 1 if armed, -1 if stage=0 disarm, 0 if unrelated. */
int z8_bhaf_parse_req_flags(
    const char *buf,
    uint32_t    len,
    uint32_t   *out_ctrl_flags,
    uint32_t   *out_zoom_pct
);

/* Deadline-paced 30 Hz worker sleep calculator (wrap-around & overrun safe, clamped >= min_yield_ms). */
uint32_t z8_bhaf_deadline_sleep_ms(
    uint64_t start_us,
    uint64_t end_us,
    uint32_t target_period_us,
    uint32_t min_yield_ms
);

/* Bare-metal runtime entrypoints (no-op unless armed) */
void z8_bhaf_poll_hil_arm(void);
int  z8_bhaf_is_armed(void);
/* The state block, set up on first use; 0 while the camera goes to standby. */
volatile z8_bhaf_state_t *z8_c2_hd_state(void);
/* Slot 29 gets its own bundle back. */
void z8_c2_hd_restore_slot29(volatile z8_bhaf_state_t *st);
/* The same once after a disarm request. */
void z8_c2_hd_finish_disarm(void);
/* Puts the bundle of `model` in place and finds the work memory of the accelerator; below 0: st->last_err says why. */
int  z8_c2_hd_open(volatile z8_bhaf_state_t *st, uint32_t model, uint32_t subj, uint64_t *arena_va);
void z8_c2_hd_cache_bundle_meta(volatile z8_bhaf_state_t *st, const Z8M1U384ArmState *m1, int reset_ring);
/* DSP address of a piece of memory that the accelerator sees in one run; 0: it does not. */
uint32_t z8_c2_hd_dsp_va(uint64_t arm_va, uint32_t bytes);
/* Cuts [x0, y0, w, h] of the 384x256 picture out of the live view: in_w x in_h, planes B, G, R.  0: no picture. */
int  z8_c2_hd_crop(volatile z8_bhaf_state_t *st, int32_t x0, int32_t y0, int32_t w, int32_t h,
                   uint32_t in_w, uint32_t in_h, uint8_t *dst, z8_bhc_result_t *res);

int  z8_bhaf_people_serial_active(void);
int  z8_bhaf_people_deadline_active(void);
int  z8_bhaf_people_force_zoom_active(void);
void z8_bhaf_people_active_restore_slot29(void);
int  z8_bhaf_people_slot36_exec_crop(
    int32_t         cv_x0,
    int32_t         cv_y0,
    int32_t         cv_w,
    int32_t         cv_h,
    const int16_t **out_fine_i16,
    const int16_t **out_coarse_i16,
    uint32_t       *out_fine_scale_q24,
    uint32_t       *out_coarse_scale_q24,
    uint32_t       *out_crop_us,
    uint32_t       *out_c2_us,
    uint32_t       *out_ovl_off
);

/* j3: Host-testable + bare-metal Hook B1 bridge for People FACE_C2 ('FC2Z' @ 0x0A11722700):
 * Converts FACE_C2 HD face/eye detections into native AF (RC1/blur rescue + existing-person eye refine)
 * with strict inside-face eye geometry guard and 14x14 tiny-eye PDAF floor. */
#define Z8_FC2Z_B1_RET_MUTATED                (1u << 0)
#define Z8_FC2Z_B1_RET_RC1_RESCUED            (1u << 1)
#define Z8_FC2Z_B1_RET_EYE_REFINED            (1u << 2)
#define Z8_FC2Z_B1_RET_SKIP_DOWNSTREAM_SHRINK (1u << 4)

uint32_t z8_fc2z_b1_apply_with_state(
    volatile void *fc2z_state_void,
    void          *pkt_void,
    int32_t       *io_final_slot,
    int32_t        fw,
    int32_t        fh,
    uint32_t       ref_fid,
    int            pan_now
);

uint32_t z8_fc2z_b1_apply(
    void    *pkt_void,
    int32_t *io_final_slot,
    int32_t  fw,
    int32_t  fh,
    uint32_t ref_fid,
    int      pan_now
);

void z8_asy1_bump_b1_funnel(int non_shadow);

#ifdef __cplusplus
}
#endif

#endif /* Z8_C2_HD_H */
