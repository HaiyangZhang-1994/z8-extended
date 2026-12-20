/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c15) Unified People-Mode Runtime Coordinator:
 *   - Permanent Slot 3 +0x031000 BODYNP V1 (BODYNP.BIN / BODYMDL.BIN) loader & multi-person prober
 *   - People-Mode Slot 36 (FACE_C2_384.BIN, Mode 3 CDNN arena overlay) via Track H z8_face_c2_zoom
 *   - FC2Z -> worker geom_res[] live RC1 rescue & box refinement bridge
 *   - P0BD @ 0x0A11722900 live BODYNP V1 -> p0_reid_body_fsm observation & telemetry feeder
 *   - FHB1 @ 0x0A11721300 always-on FACENP V3 NEON timing & 128-entry coexistence timing ring
 *
 * Lives exclusively in Bank #33 .face_hd_rt (0x40B0B000..0x40B0D000, 8 KiB reserve_b0b).
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align, 0 FP/SIMD/LL-SC/.data/.bss/libc).
 */
#ifndef Z8_FACE_HD_BENCH_H
#define Z8_FACE_HD_BENCH_H

#include <stddef.h>
#include <stdint.h>
#include "bodynp/z8_bodynp_runtime.h"
#include "p0_reid_body_fsm.h"
#include "z8_face_geom_v2.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed boot-zeroed static DRAM telemetry & ring ('FHB1' @ 0x0A11721300, 4,928 B)
 * Strictly inside free static DRAM gap (after BHR1 @ 0x0A11720200..121F, before FC2Z @ 2700 & HIL1 @ 4400). */
#define Z8_FHB1_STATE_VA            UINT64_C(0x0A11721300)
#define Z8_FHB1_MAGIC               0x31424846u /* 'FHB1' */
#define Z8_FHB1_VERSION             1u
#define Z8_FHB1_RING_CAP            128u

/* Permanent Slot 3 spare offset for BODYMDL_V1_COMPACT89K.BIN (91,744 B <= 124 KiB)
 * Strictly disjoint from FACENP V3 I/O (+0x001000..+0x02E7FF) and weights (+0x050000..+0x179A00). */
#define Z8_FHB1_BODY_SLOT3_OFF      0x00031000u
#define Z8_FHB1_BODY_SLOT3_MAX      0x0001F000u /* 126,976 B (124 KiB) */

/* Ring entry flags */
#define Z8_FHB1_FL_S36_OK           (1u << 0)
#define Z8_FHB1_FL_FACENP_OK        (1u << 1)
#define Z8_FHB1_FL_A1A_OK           (1u << 2)
#define Z8_FHB1_FL_BODYNP_OK        (1u << 3)
#define Z8_FHB1_FL_LAND5_OK         (1u << 4)
#define Z8_FHB1_FL_BODY_HIST_OK     (1u << 5)
#define Z8_FHB1_FL_FC2Z_RESCUE      (1u << 6)

typedef struct z8_fhb1_entry {
    uint32_t seq;            /* +0x00 */
    uint32_t t_slot36_us;    /* +0x04: Core 2 Slot 36 round-trip us */
    uint32_t t_facenp_us;    /* +0x08: FACENP V3 e2e (NEON stem + Core 2 Slot 35) us */
    uint32_t t_total_us;     /* +0x0C: Full serial CPU1 tick total us */
    uint16_t t_crop_us;      /* +0x10: Layer 0 split-strip crop for Slot 36 us */
    uint16_t t_dec_us;       /* +0x12: Slot 36 head decode us */
    uint16_t t_land5_us;     /* +0x14: LAND5MDL 48x48 NEON us */
    uint16_t t_a1a_us;       /* +0x16: FACEMDL_A1A NEON us */
    uint16_t t_face_tick_us; /* +0x18: Full z8_faceprio_cpu1_worker_tick us */
    uint16_t t_body_crop_us; /* +0x1A: Layer 0 48x96 torso crop us */
    uint16_t t_body_inf_us;  /* +0x1C: BODYMDL_V1_COMPACT89K Cortex-A53 NEON us */
    uint16_t flags;          /* +0x1E: Z8_FHB1_FL_* | ((img_buf_mode & 0xF) << 8) */
} z8_fhb1_entry_t;

_Static_assert(sizeof(z8_fhb1_entry_t) == 32u, "z8_fhb1_entry_t must be exact 32 B");

typedef struct z8_fhb1_state {
    /* +0x000..+0x0FF (256 B): Header & live summary */
    uint32_t magic;               /* +0x00 */
    uint32_t version;             /* +0x04 */
    uint32_t write_idx;           /* +0x08 */
    uint32_t serial_ticks;        /* +0x0C */
    uint32_t body_model_ready;    /* +0x10 */
    uint32_t body_model_crc32;    /* +0x14 */
    uint32_t body_model_bytes;    /* +0x18 */
    int32_t  body_model_err;      /* +0x1C */
    uint32_t body_runs;           /* +0x20 */
    uint32_t body_errors;         /* +0x24 */
    uint32_t cur_land5_us;        /* +0x28 */
    uint32_t cur_facenp_us;       /* +0x2C */
    uint32_t cur_a1a_us;          /* +0x30 */
    uint32_t cur_face_tick_us;    /* +0x34 */
    uint32_t cur_flags;           /* +0x38 */
    uint32_t last_total_us;       /* +0x3C */
    uint32_t last_body_box[4];    /* +0x40..+0x4F: Layer 0 (x0, y0, w, h) */
    uint32_t last_body_crop_us;   /* +0x50 */
    uint32_t last_body_inf_us;    /* +0x54 */
    uint32_t last_body_hist_us;   /* +0x58 */
    uint32_t last_body_hold_us;   /* +0x5C */
    uint64_t tick_t0_us;          /* +0x60 */
    uint32_t body_slot3_va_lo;    /* +0x68 */
    uint32_t body_cached_va_lo;   /* +0x6C */
    uint32_t body_from_subj_db;   /* +0x70: 1 if box came from SubjectDb Body/Face */
    uint32_t last_body_gid;       /* +0x74 */
    uint32_t last_facenp_any_us;  /* +0x78: ALWAYS-ON last FACENP V3 NEON duration us */
    uint32_t facenp_any_runs;     /* +0x7C: ALWAYS-ON FACENP V3 NEON call count */
    int8_t   last_body_emb_q7[64];/* +0x80..+0xBF */
    uint8_t  last_body_sig20[20]; /* +0xC0..+0xD3 */
    uint32_t last_hil_fgen_seen;  /* +0xD4: hot-reload BODYNP.BIN on card reload epoch */
    uint32_t fc2z_inject_count;   /* +0xD8: count of FC2Z RC1 rescues / refinements fed to worker */
    uint32_t last_s36_crop_us;    /* +0xDC */
    uint32_t last_s36_exec_us;    /* +0xE0 */
    uint32_t last_s36_dec_us;     /* +0xE4 */
    uint32_t facenp_any_ring[6];  /* +0xE8..+0xFF: last 6 always-on FACENP V3 NEON durations (us) */

    /* +0x100..+0x33F (576 B): Cached zero-copy BODYNP model view */
    union {
        z8_bodynp_model_view_t view;
        uint8_t                raw[576];
    } body_cache;

    /* +0x340..+0x133F (4,096 B): 128-entry per-frame microsecond timing ring */
    z8_fhb1_entry_t entries[Z8_FHB1_RING_CAP];
} z8_fhb1_state_t;

_Static_assert(sizeof(z8_bodynp_model_view_t) <= 576u, "z8_bodynp_model_view_t must fit 576 B");
_Static_assert(offsetof(z8_fhb1_state_t, body_cache) == 0x100u, "body_cache at +0x100");
_Static_assert(offsetof(z8_fhb1_state_t, entries) == 0x340u, "entries at +0x340");
_Static_assert(sizeof(z8_fhb1_state_t) == 0x1340u, "z8_fhb1_state_t must be 4928 B");
_Static_assert((Z8_FHB1_STATE_VA + sizeof(z8_fhb1_state_t)) <= UINT64_C(0x0A11722700),
               "FHB1 must sit strictly before FC2Z @ 0x0A11722700");

void z8_fhb1_reset_on_arm(void);
void z8_fhb1_on_disarm_req(void);
void z8_fhb1_on_tick_begin(void);
void z8_fhb1_on_land5_done(uint32_t dt_us, int ok);
void z8_fhb1_on_facenp_done(uint32_t dt_us, int ok);
void z8_fhb1_on_a1a_done(uint32_t dt_us, int ok);
void z8_fhb1_on_face_tick_done(uint32_t dt_us);

/* Run People-mode Slot 36 (FACE_C2_384.BIN via Track H z8_face_c2_zoom) + lifecycle/Slot29 restore */
int  z8_fhb1_people_slot36_tick(void);

/* Run BODYNP V1 multi-person prober (populates P0BD @ 0x0A11722900) and commit FHB1 ring entry */
void z8_fhb1_run_bodynp_and_commit(int s36_rc, int face_rc, uint32_t *out_elapsed_us);

/* Always-on lightweight BODYNP prober when BODYNP.BIN is present even without Slot 36 armed */
void z8_fhb1_ensure_bodynp_probes(const void *db_void, uint64_t now_us, int32_t vip_gid);

/* Returns 1 when FC2Z People HD Local-Zoom is actively running (sets P0_TICK_FLAG_HD_ZOOM_ACTIVE!) */
int  z8_fhb1_fc2z_is_active(void);

/* Apply fresh FC2Z rescued/refined Layer 0 faces directly into worker geom_res[] before LAND5/FACENP! */
void z8_fhb1_apply_fc2z_to_geom(
    uint32_t               db_frame_id,
    uint8_t                camera_rot,
    uint32_t               l0_w,
    uint32_t               l0_h,
    z8_face_geom_result_t *geom_res,
    uint32_t              *io_cand_count,
    uint32_t               max_cands
);

/* Fill p0_body_obs_t[] from P0BD cached live BODYNP V1 probes for p0_reid_body_fsm_step() */
uint32_t z8_fhb1_fill_p0_body_obs(
    const p0_reid_body_ctx_t *p0_ctx,
    p0_body_obs_t            *out_bodies,
    uint32_t                  max_bodies,
    uint64_t                  now_us
);

/* Mirror p0_reid_body_fsm multimodal outputs & session VIP torso template to P0BD @ 0x0A11722900 */
void z8_fhb1_publish_p0_body_telem(
    const p0_reid_body_ctx_t *p0_ctx,
    const p0_tick_out_t      *out,
    uint64_t                  now_us
);

/* Combined lean People worker hook (keeps z8_faceprio_worker_main in .filmsim ultra-compact!) */
int z8_fhb1_people_worker_step(
    int     *io_rc,
    int    (*face_tick_fn)(void),
    uint32_t *out_sleep_ms
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACE_HD_BENCH_H */
