/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Stage 6c-1: Zero-Heap 23.5 KiB Tail L2 Frame-by-Frame Ring Trace ABI ('L2T1').
 *
 * Placement inside verified boot-zeroed free DRAM tail (0x0A11724C00..0x0A1172B000):
 *   0x0A11724C00..0x0A11724FFF ( 1,024 B): Z8AiHubState         ('AIH1')
 *   0x0A11725000..0x0A1172517F (   384 B): Z8SubjectPolicyState ('ZSP1')
 *   0x0A11725180..0x0A117251FF (   128 B): 64B-aligned guard padding
 *   0x0A11725200..0x0A1172AEFF (23,808 B): Z8L2RingTrace        ('L2T1')
 *   0x0A1172AF00..0x0A1172AFFF (   256 B): Tail guard before 0x0A1172B000
 *
 * Hard No-Fenestra Pure EL1 Invariants:
 *   - 0 writable .data / .bss in ROM, 0 heap allocation, 0 card writes
 *   - 100% opt-in via \FENESTRA\L2TRACE.REQ (disarmed fast-path: single armed==0 check)
 *   - Natural alignment on every field (-mstrict-align clean), 0 FP / 0 SIMD
 *   - Tear-free one-shot freeze (92 frames = ~3.07 s @ 30 fps at stride=1; up to
 *     ~24.5 s at stride=8) with deferred IEEE CRC32 finalized off the Hook A1 hot path.
 */
#ifndef Z8_L2_RING_TRACE_ABI_H
#define Z8_L2_RING_TRACE_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Fixed DRAM Placement, Constants & Core 1/Core 2 Telemetry Addresses
 * ============================================================================ */

#define Z8_L2_TRACE_VA               0x0A11725200ULL /* 23,808 B (0x5D00), ends @ 0x0A1172AF00 */
#define Z8_L2_TRACE_MAGIC            0x3154324Cu     /* 'L2T1'                                 */
#define Z8_L2_TRACE_VERSION          1u
#define Z8_L2_TRACE_MAX_FRAMES       92u             /* 92 x 256 B = 23,552 B                  */
#define Z8_L2_TRACE_MAX_SUBJ         4u              /* Top 4 subjects per frame (56 B each)   */
#define Z8_L2_TRACE_HDR_BYTES        256u
#define Z8_L2_TRACE_FRAME_BYTES      256u
#define Z8_L2_TRACE_TOTAL_BYTES      (Z8_L2_TRACE_HDR_BYTES + \
                                      Z8_L2_TRACE_MAX_FRAMES * Z8_L2_TRACE_FRAME_BYTES)

/* Disassembly-verified XM6 Core 1 / Core 2 control state addresses (g_core_ctrl @ 0x0A02E7E6D0, stride 0x998) */
#define Z8_L2_DSP_CORE1_STATE_VA     0x0A02E7F0CCULL /* uint32_t: 2=RUN (ELF#1 KLT/MDCSK)      */
#define Z8_L2_DSP_CORE2_STATE_VA     0x0A02E7FA64ULL /* uint32_t: 2=RUN, 0=Video OFF (ELF#2)   */

/* Trace lifecycle states (hdr.state) */
typedef enum z8_l2_trace_state {
    Z8_L2T_STATE_DISARMED   = 0u,
    Z8_L2T_STATE_ARMED_WAIT = 1u, /* Armed, waiting for first live subject (if wait_subject=1) */
    Z8_L2T_STATE_RECORDING  = 2u, /* Actively writing frames                                    */
    Z8_L2T_STATE_DONE       = 3u, /* One-shot burst complete & frozen (ready for USB peek)      */
    Z8_L2T_STATE_STOPPED    = 4u  /* Disarmed by SAFE.FLAG / card eject                         */
} z8_l2_trace_state_t;

/* Capture modes (hdr.mode) */
typedef enum z8_l2_trace_mode {
    Z8_L2T_MODE_ONESHOT_FREEZE = 0u, /* Record max_frames then freeze for tear-free USB readout */
    Z8_L2T_MODE_ROLLING_RING   = 1u  /* Overwrite modulo max_frames until SAFE.FLAG / disarm    */
} z8_l2_trace_mode_t;

/* Bitmasks for z8_l2_trace_subj_t.flags */
#define Z8_L2T_SFLAG_EXPIRED           (1u << 0)
#define Z8_L2T_SFLAG_TRACKING          (1u << 1)
#define Z8_L2T_SFLAG_HOLD              (1u << 2)
#define Z8_L2T_SFLAG_OCCLUDED          (1u << 3)
#define Z8_L2T_SFLAG_STALE             (1u << 4)
#define Z8_L2T_SFLAG_SUPPRESS_EYE      (1u << 5)
#define Z8_L2T_SFLAG_ALL_PARTS_EXP     (1u << 6)
#define Z8_L2T_SFLAG_TRK_CONVERGED     (1u << 7)

/* Bitmasks for z8_l2_trace_frame_t.pol_flags */
#define Z8_L2T_PFLAG_POL_ENABLED       (1u << 0)
#define Z8_L2T_PFLAG_POL_MUTATED       (1u << 1)
#define Z8_L2T_PFLAG_POL_COAST_ACTIVE  (1u << 2)
#define Z8_L2T_PFLAG_POL_PAN_ACTIVE    (1u << 3)
#define Z8_L2T_PFLAG_CORE1_RUNNING     (1u << 4)
#define Z8_L2T_PFLAG_CORE2_RUNNING     (1u << 5)
#define Z8_L2T_PFLAG_MANUAL_BYPASS     (1u << 6)
#define Z8_L2T_PFLAG_VIP_BYPASS        (1u << 7)

/* ============================================================================
 * 2. Per-Subject 3-Source Record (Exact 56 B, Natural Alignment)
 * ============================================================================ */

typedef struct z8_l2_trace_subj {
    /* 0x00..0x0F (16 B) */
    int32_t  group_id;          /* +0x00: SubjectGroup.group_id (-1 = unused)          */
    int16_t  confidence_score;  /* +0x04: clamped [-32768..32767] part->confidence     */
    int8_t   part_cat;          /* +0x06: sampled SubjectPart category (0..13, -1=none)*/
    int8_t   sel_part_cat;      /* +0x07: SelectionEntry.selected_part_cat (-1..13)    */
    uint8_t  stock_rank;        /* +0x08: SelectionEntry.selection_rank before policy  */
    uint8_t  pos_size_src;      /* +0x09: [3:0]=pos_src_mode, [7:4]=size_src_mode      */
    uint8_t  detect_streak;     /* +0x0A: part->detect_streak                          */
    uint8_t  detect_state;      /* +0x0B: (uint8_t)part->detect_state (2=det, 3=lost)  */
    uint8_t  flags;             /* +0x0C: Z8_L2T_SFLAG_* bitmask                       */
    int8_t   yaw;               /* +0x0D: part->yaw_or_angle_05f                       */
    int8_t   pitch;             /* +0x0E: part->pitch_or_angle_060                     */
    uint8_t  miss_count_sat;    /* +0x0F: saturated part->miss_count (0..254, 255=u32m)*/

    /* 0x10..0x17 (8 B): L1 Raw Detected Rect (part +0x0D0..+0x0D7) */
    int16_t  det_cx;            /* +0x10 */
    int16_t  det_cy;            /* +0x12 */
    int16_t  det_w;             /* +0x14 */
    int16_t  det_h;             /* +0x16 */

    /* 0x18..0x1F (8 B): L2 Optical/KLT Tracked Rect (part +0x230..+0x237 reordered) */
    int16_t  trk_cx;            /* +0x18 */
    int16_t  trk_cy;            /* +0x1A */
    int16_t  trk_w;             /* +0x1C */
    int16_t  trk_h;             /* +0x1E */

    /* 0x20..0x27 (8 B): L2 Kalman Predicted Rect (part +0x260..+0x267) */
    int16_t  pred_cx;           /* +0x20 */
    int16_t  pred_cy;           /* +0x22 */
    int16_t  pred_w;            /* +0x24 */
    int16_t  pred_h;            /* +0x26 */

    /* 0x28..0x37 (16 B): Raw detector conf/valid, group part presence mask, frame ages, UID */
    uint16_t det_conf;          /* +0x28: part->det_conf (+0x0D8)                      */
    uint16_t det_valid;         /* +0x2A: part->det_valid (+0x0DA)                     */
    uint16_t part_mask;         /* +0x2C: bit[cat]=1 iff group->part_slot[cat] >= 0    */
    uint8_t  det_age;           /* +0x2E: sat(db_fid - det_frame_id, 0..255)           */
    uint8_t  trk_age;           /* +0x2F: sat(db_fid - trk_frame_id, 0..255)           */
    uint8_t  pred_age;          /* +0x30: sat(db_fid - pred_frame_id, 0..255)          */
    uint8_t  group_state;       /* +0x31: group->state (0..3)                          */
    uint16_t hit_count;         /* +0x32: part->hit_count (+0x2B8)                     */
    uint32_t part_uid;          /* +0x34: part->part_uid (+0x2D4)                      */
} z8_l2_trace_subj_t;

_Static_assert(sizeof(z8_l2_trace_subj_t) == 56u, "z8_l2_trace_subj_t must be 56 B");
_Static_assert(offsetof(z8_l2_trace_subj_t, det_cx) == 0x10u, "det_cx +0x10");
_Static_assert(offsetof(z8_l2_trace_subj_t, trk_cx) == 0x18u, "trk_cx +0x18");
_Static_assert(offsetof(z8_l2_trace_subj_t, pred_cx) == 0x20u, "pred_cx +0x20");
_Static_assert(offsetof(z8_l2_trace_subj_t, part_uid) == 0x34u, "part_uid +0x34");

/* ============================================================================
 * 3. Per-Frame Record (Exact 256 B = 32 B Header + 4 x 56 B Subjects)
 * ============================================================================ */

typedef struct z8_l2_trace_frame {
    /* 0x00..0x1F (32 B) */
    uint32_t frame_id;          /* +0x00: CV frame_id                                  */
    uint32_t ts_rel_us;         /* +0x04: elapsed microseconds from trace start_ts_us  */
    uint32_t gyro_state;        /* +0x08: Z8_DRAM_CV_GYRO_STATE                        */
    uint32_t manual_packed;     /* +0x0C: (sw_cmd<<16) | (man_ovr<<8) | man_active     */
    uint8_t  detector_flags[5]; /* +0x10..+0x14: db->detector_flags[0..4]              */
    uint8_t  sl_count;          /* +0x15: SelectionList.count                          */
    uint8_t  db_group_count;    /* +0x16: SubjectDb.group_count                        */
    uint8_t  subj_count;        /* +0x17: valid entries in subj[0..3]                  */
    int16_t  stock_pri_gid;     /* +0x18: stock PRIMARY group_id before policy (-1)    */
    int16_t  final_pri_gid;     /* +0x1A: final PRIMARY group_id after policy (-1)     */
    int8_t   stock_pri_part;    /* +0x1C: stock PRIMARY selected_part_cat              */
    int8_t   final_pri_part;    /* +0x1D: final PRIMARY selected_part_cat              */
    uint8_t  pol_flags;         /* +0x1E: Z8_L2T_PFLAG_* bitmask                       */
    uint8_t  cv_h_div2;         /* +0x1F: cv_h >> 1 (128=256 photo, 108=216 video)     */

    /* 0x20..0xFF (224 B) */
    z8_l2_trace_subj_t subj[Z8_L2_TRACE_MAX_SUBJ];
} z8_l2_trace_frame_t;

_Static_assert(sizeof(z8_l2_trace_frame_t) == 256u, "z8_l2_trace_frame_t must be 256 B");
_Static_assert(offsetof(z8_l2_trace_frame_t, subj) == 0x20u, "subj +0x20");

/* ============================================================================
 * 4. Master Header (Exact 256 B) & Full Fixed Buffer (Exact 23,808 B = 0x5D00)
 * ============================================================================ */

typedef struct z8_l2_trace_hdr {
    uint32_t magic;             /* +0x00: 'L2T1' (0x3154324C)                          */
    uint32_t version;           /* +0x04: 1                                            */
    uint32_t armed;             /* +0x08: 0=disarmed, 1=armed (checked first at A1!)   */
    uint32_t state;             /* +0x0C: z8_l2_trace_state_t (0..4)                   */
    uint32_t mode;              /* +0x10: z8_l2_trace_mode_t (0=oneshot, 1=rolling)    */
    uint32_t wait_subject;      /* +0x14: 1=wait for first live subject before rec     */
    uint32_t stride;            /* +0x18: record every Nth unique frame_id (1..8)      */
    uint32_t max_frames;        /* +0x1C: 1..92 (default 92)                           */
    uint32_t frames_written;    /* +0x20: frames written (capped at max_frames mode 0) */
    uint32_t write_idx;         /* +0x24: next frame ring slot (0..max_frames-1)       */
    uint32_t total_callbacks;   /* +0x28: Hook A1 calls observed while armed           */
    uint32_t dup_frame_skips;   /* +0x2C: duplicate frame_id calls skipped             */
    uint32_t wait_skips;        /* +0x30: empty-scene waits while wait_subject==1      */
    uint32_t stride_skips;      /* +0x34: frames skipped due to stride > 1             */
    uint32_t last_frame_id;     /* +0x38: last unique frame_id seen while armed        */
    int16_t  cv_w;              /* +0x3C: CV coordinate width (typically 384)          */
    int16_t  cv_h;              /* +0x3E: CV coordinate height (256 photo / 216 video) */
    uint64_t start_ts_us;       /* +0x40: monotonic us timestamp of first recorded fr  */
    uint64_t end_ts_us;         /* +0x48: monotonic us timestamp of last recorded fr   */
    uint32_t first_frame_id;    /* +0x50: frame_id of first recorded frame             */
    uint32_t last_written_slot; /* +0x54: slot index of latest written frame (or ~0u)  */
    uint32_t crc_ready;         /* +0x58: 1 once worker finalized CRCs in DONE state   */
    uint32_t frames_crc32;      /* +0x5C: IEEE CRC32 over recorded frame slots         */
    uint32_t header_crc32;      /* +0x60: IEEE CRC32 over hdr bytes [0x00..0x5F]       */
    uint32_t reserved[39];      /* +0x64..+0xFF: zero-reserved (156 B)                 */
} z8_l2_trace_hdr_t;

_Static_assert(sizeof(z8_l2_trace_hdr_t) == 256u, "z8_l2_trace_hdr_t must be 256 B");
_Static_assert(offsetof(z8_l2_trace_hdr_t, armed) == 0x08u, "armed +0x08");
_Static_assert(offsetof(z8_l2_trace_hdr_t, start_ts_us) == 0x40u, "start_ts_us +0x40");
_Static_assert(offsetof(z8_l2_trace_hdr_t, header_crc32) == 0x60u, "header_crc32 +0x60");

typedef struct z8_l2_ring_trace {
    z8_l2_trace_hdr_t   hdr;
    z8_l2_trace_frame_t frames[Z8_L2_TRACE_MAX_FRAMES];
} z8_l2_ring_trace_t;

_Static_assert(sizeof(z8_l2_ring_trace_t) == Z8_L2_TRACE_TOTAL_BYTES, "z8_l2_ring_trace_t must be 23,808 B");
_Static_assert((Z8_L2_TRACE_VA + sizeof(z8_l2_ring_trace_t)) <= 0x0A1172B000ULL,
               "Z8L2RingTrace must fit inside verified free DRAM tail <= 0x0A1172B000");

/* ============================================================================
 * 5. Coordinator Lifecycle Helpers (Implemented in z8_allinone_probe.c)
 * ============================================================================ */

void z8_l2_trace_init_defaults(volatile z8_l2_ring_trace_t *tr);
void z8_l2_trace_arm(volatile z8_l2_ring_trace_t *tr,
                     uint32_t mode,
                     uint32_t wait_subject,
                     uint32_t stride,
                     uint32_t max_frames);
void z8_l2_trace_arm_from_cfg(volatile z8_l2_ring_trace_t *tr,
                              const uint8_t *buf,
                              uint32_t got);
void z8_l2_trace_disarm(volatile z8_l2_ring_trace_t *tr);
void z8_l2_trace_finalize_crc(volatile z8_l2_ring_trace_t *tr);

#ifdef __cplusplus
}
#endif

#endif /* Z8_L2_RING_TRACE_ABI_H */
