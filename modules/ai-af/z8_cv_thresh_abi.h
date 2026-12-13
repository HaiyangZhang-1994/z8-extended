/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1)
 * ARM CV Consumer Per-Mode Threshold Table & SubjectDb Admission Hook ABI ('CVT1').
 *
 * Disassembly-verified on z8-c311-main.bin (VA_BASE = 0x40160000):
 *   All 6 RODATA score threshold tables and the dynamic eye threshold ([bucket+0x144])
 *   live inside a single ARM CV Consumer function 0x40FEEDF4 (sole caller 0x40FE9E8C):
 *
 *   1. Stage 1 Candidate Pre-Filter (convergence hook @ 0x40FF033C, orig 0x52807D32 = mov w18, #0x3e9):
 *      - Branch A (Tracking same category): 0x440070DC (Row 0) / 0x440071CC (Row 1, Birds+AF-ON)
 *      - Branch B (Start / Acquisition):    0x44005A88 + mode_row * 0xF0 (5 rows x 60 int32)
 *      - Branch C (Dynamic eye/sub-part, part_type in {3,4,5,10,11} = 0xC38): ldrh w0, [bucket+0x144]
 *      - Admission comparison (0x40FF0360/0378): score >= threshold (b.lt reject).
 *
 *   2. Stage 2 New-Track / SubjectDb Slot Admission (hook @ 0x40FF1194, orig 0x94002D1F = bl 0x40ffc610):
 *      - Table 0x440062D0 (2 rows x 60 int32): state[0x176AD] != 0
 *      - Table 0x440064B0 (2 rows x 60 int32): matched tracked category
 *      - Table 0x44006690 (5 rows x 60 int32): fresh track creation
 *      - Admission comparison (0x40FF11C0): score > threshold (b.le reject -> 800 requires >= 801!).
 *
 *   Fixed Zero-Collision DRAM Placement:
 *     0x0A1171D800..0x0A1171DBFF (exact 1,024 B inside 27,936 B free gap 0x0A1171D6E0..0x0A117243FF).
 *
 * Hard Zero-Fenestra Pure EL1 invariants:
 *   - 0 writable .data/.bss globals in ROM
 *   - 0 FP / 0 SIMD / 0 Q-spills / 0 ARMv8.2+ / 0 LL/SC
 *   - 100% opt-in (enabled == 0 or SAFE.FLAG -> exact stock passthrough)
 */
#ifndef Z8_CV_THRESH_ABI_H
#define Z8_CV_THRESH_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Disassembly-Verified Nikon Z8 C3.11 ROM Addresses & Constants
 * ============================================================================ */

#define Z8_CVT_STATE_VA                  UINT64_C(0x0A1171D800) /* Exact 1,024 B (..0x0A1171DBFF) */
#define Z8_CVT_MAGIC                     UINT32_C(0x31545643)   /* 'CVT1'                         */
#define Z8_CVT_VERSION                   1u

/* Hook sites inside 0x40FEEDF4 (sole caller 0x40FE9E8C) */
#define Z8_CVT_HOOK_S1_VA                UINT64_C(0x40FF033C)   /* orig 0x52807D32: mov w18,#0x3e9*/
#define Z8_CVT_HOOK_S1_ORIG_INSN         UINT32_C(0x52807D32)
#define Z8_CVT_HOOK_S2_VA                UINT64_C(0x40FF1194)   /* orig 0x94002D1F: bl 0x40ffc610 */
#define Z8_CVT_HOOK_S2_ORIG_INSN         UINT32_C(0x94002D1F)
#define Z8_CVT_FN_S2_RESUME_VA           UINT64_C(0x40FFC610)

/* Stock ARM CV Consumer RODATA threshold tables (each row = 5 groups x 12 sub_cls = 60 int32 = 0xF0 B) */
#define Z8_CVT_ROM_TBL_S1_START_VA       UINT64_C(0x44005A88)   /* 5 rows x 0xF0 B (0x44005A88..5F37) */
#define Z8_CVT_ROM_TBL_S1_TRACK_R0_VA    UINT64_C(0x440070DC)   /* 1 row  x 0xF0 B (0x440070DC..71CB) */
#define Z8_CVT_ROM_TBL_S1_TRACK_R1_VA    UINT64_C(0x440071CC)   /* 1 row  x 0xF0 B (0x440071CC..72BB) */
#define Z8_CVT_ROM_TBL_S2_176AD_VA       UINT64_C(0x440062D0)   /* 2 rows x 0xF0 B (0x440062D0..64AF) */
#define Z8_CVT_ROM_TBL_S2_MATCH_VA       UINT64_C(0x440064B0)   /* 2 rows x 0xF0 B (0x440064B0..668F) */
#define Z8_CVT_ROM_TBL_S2_FRESH_VA       UINT64_C(0x44006690)   /* 5 rows x 0xF0 B (0x44006690..6B3F) */
#define Z8_CVT_ROM_PART_TO_GRP_VA        UINT64_C(0x44005F38)   /* uint32_t[15]: part_type -> group 0..4 */
#define Z8_CVT_ROM_CAT_MAP_VA            UINT64_C(0x440059F8)   /* int32_t[3][12]: cat_grp,sub -> cat_id */
#define Z8_CVT_TBL_ROW_STRIDE            0xF0u
#define Z8_CVT_TBL_COLS                  60u

/* CV consumer runtime state pointer & flags */
#define Z8_CVT_CV_STATE_PTR_VA           UINT64_C(0x0A03BD4D50) /* *(void**) -> cv_state          */
#define Z8_CVT_CV_STATE_OFF_176AD        0x176ADu               /* uint8_t: Stage-2 62D0 selector */
#define Z8_CVT_CV_STATE_OFF_BIRDS_AFON   0x176AEu               /* uint8_t: Birds AF-ON 600/400!  */

/* Subject detection mode values at [ctx_arg + 0xD8] (matches Nikon SettingDB 0..6) */
#define Z8_CVT_SUBJ_OFF                  0u
#define Z8_CVT_SUBJ_AUTO                 1u
#define Z8_CVT_SUBJ_PEOPLE               2u
#define Z8_CVT_SUBJ_ANIMAL               3u
#define Z8_CVT_SUBJ_VEHICLE              4u
#define Z8_CVT_SUBJ_BIRDS                5u
#define Z8_CVT_SUBJ_AIRPLANES            6u
#define Z8_CVT_SUBJ_TRAINS               7u

/* Table IDs reported in telemetry & matched by fine-grained rules */
#define Z8_CVT_TBL_ANY                   0u
#define Z8_CVT_TBL_S1_START              1u /* 0x44005A88 (5 rows) */
#define Z8_CVT_TBL_S1_TRACK              2u /* 0x440070DC / 0x440071CC */
#define Z8_CVT_TBL_S1_DYN_EYE            3u /* [bucket + 0x144] for part_type in 0xC38 */
#define Z8_CVT_TBL_S2_176AD              4u /* 0x440062D0 (2 rows) */
#define Z8_CVT_TBL_S2_MATCH              5u /* 0x440064B0 (2 rows) */
#define Z8_CVT_TBL_S2_FRESH              6u /* 0x44006690 (5 rows) */

/* Stage bitmask for rules */
#define Z8_CVT_STAGE_S1                  (1u << 0)
#define Z8_CVT_STAGE_S2                  (1u << 1)
#define Z8_CVT_STAGE_BOTH                (Z8_CVT_STAGE_S1 | Z8_CVT_STAGE_S2)

/* Control flags in Z8CvThreshState.flags */
#define Z8_CVT_FLAG_SHADOW_ONLY          (1u << 0) /* Count deltas only; return exact stock thresh */
#define Z8_CVT_FLAG_FORCE_BIRDS_AFON     (1u << 1) /* Force Birds Row-1 (600/400) even in standby  */
#define Z8_CVT_FLAG_DISABLE_BIRDS_AFON   (1u << 2) /* Keep Birds Row-0 (800) even during AF-ON!    */
#define Z8_CVT_FLAG_STANDALONE_NO_NF     (1u << 3) /* Bypass Z8NfControlState gate (tests/PoC)     */
#define Z8_CVT_FLAG_APPLY_NAMED_TO_S2    (1u << 4) /* Also apply named slots to Stage 2 (as T-1)   */
#define Z8_CVT_FLAG_DEFAULT              (Z8_CVT_FLAG_APPLY_NAMED_TO_S2)

/* Hard score bounds (Nikon CV scores are 0..1000; 1001 = overlap-boosted pass; 1002 = hard reject) */
#define Z8_CVT_THRESH_MIN                0
#define Z8_CVT_THRESH_MAX                1002

/* ============================================================================
 * 2. Named Quick-Tune Slot Indices (int16_t named[24]; <0 = stock passthrough)
 * ============================================================================ */

#define Z8_CVT_NAMED_COUNT               24u

enum Z8CvThreshNamedSlot {
    Z8_CVT_N_PEOPLE_TORSO      = 0u,  /* idx 0:      People torso/body      (stock 300) */
    Z8_CVT_N_PEOPLE_HEAD_FACE  = 1u,  /* idx 1..2:   People head/face       (stock 600) */
    Z8_CVT_N_PEOPLE_EYE        = 2u,  /* part 4..5:  Human eye dyn/table    (stock dyn/600) */
    Z8_CVT_N_ANIMAL_START      = 3u,  /* mode 3 idx 24..25: Animal start    (stock 900) */
    Z8_CVT_N_ANIMAL_AUTO_START = 4u,  /* mode 1 idx 24..25: Auto animal     (stock 950) */
    Z8_CVT_N_ANIMAL_TRACK      = 5u,  /* track  idx 24..25: Animal track    (stock 800) */
    Z8_CVT_N_ANIMAL_EYE        = 6u,  /* idx 26..29: Animal eye dyn/table   (stock dyn/800) */
    Z8_CVT_N_BIRD_BODY_START   = 7u,  /* mode 5 standby idx 30,34           (stock 800) */
    Z8_CVT_N_BIRD_BODY_AFON    = 8u,  /* mode 5 AF-ON   idx 30,34           (stock 600/S2 700) */
    Z8_CVT_N_BIRD_WHOLE_START  = 9u,  /* mode 5 standby idx 35 (part 14)    (stock 800) */
    Z8_CVT_N_BIRD_WHOLE_AFON   = 10u, /* mode 5 AF-ON   idx 35 (part 14)    (stock 400) */
    Z8_CVT_N_BIRD_HEAD         = 11u, /* mode 5 idx 31: Bird head           (stock 800) */
    Z8_CVT_N_BIRD_EYE          = 12u, /* idx 32..33: Bird eye               (stock dyn/801) */
    Z8_CVT_N_BIRD_TRACK        = 13u, /* mode 5 standby tracking idx 30..35 (stock 800) */
    Z8_CVT_N_VEH_START         = 14u, /* mode 4 idx 36..43: Vehicle start   (stock 950) */
    Z8_CVT_N_VEH_TRACK         = 15u, /* mode 4 track idx 36..43            (stock 800) */
    Z8_CVT_N_PLANE_BODY_START  = 16u, /* mode 6 idx 36..40: Airplane body   (stock 950) */
    Z8_CVT_N_PLANE_NOSE_START  = 17u, /* mode 6 idx 41..43: Plane nose/cock (stock 950) */
    Z8_CVT_N_PLANE_TRACK       = 18u, /* mode 6 track idx 36..43            (stock 800) */
    Z8_CVT_N_AUTO_VEH_START    = 19u, /* mode 1 idx 36..43: Auto vehicle    (stock 950) */
    Z8_CVT_N_AUTO_BIRD_START   = 20u, /* mode 1 idx 30..35: Auto bird       (stock 950) */
    Z8_CVT_N_RESERVED_21       = 21u,
    Z8_CVT_N_RESERVED_22       = 22u,
    Z8_CVT_N_RESERVED_23       = 23u
};

/* ============================================================================
 * 3. Fine-Grained Per-Table Rule Entry (exact 16 B; 32 rules = 512 B)
 * ============================================================================ */

#define Z8_CVT_MAX_RULES                 32u
#define Z8_CVT_WILD_U8                   0xFFu

typedef struct z8_cvt_rule {
    uint8_t  stage_mask;       /* +0x00: 0=inactive, bit0=S1, bit1=S2                 */
    uint8_t  tbl_id;           /* +0x01: 0=any, or Z8_CVT_TBL_* (1..6)                */
    uint8_t  row_match;        /* +0x02: 0xFF=any, or table row (0..4)                */
    uint8_t  subj_mode_match;  /* +0x03: 0xFF=any, or subj_mode (0..7)                */
    uint8_t  part_match;       /* +0x04: 0xFF=any, or part_type (0..14)               */
    uint8_t  idx_match;        /* +0x05: 0xFF=any, or 0..59 (group*12 + sub_cls)      */
    uint8_t  afon_match;       /* +0x06: 0xFF=any, 0=standby, 1=Birds AF-ON active    */
    uint8_t  track_match;      /* +0x07: 0xFF=any, 0=start, 1=tracking                */
    int16_t  thresh_abs;       /* +0x08: >=0: raw override (0..1002); <0: use bias    */
    int16_t  thresh_bias;      /* +0x0A: signed delta added to stock when abs < 0     */
    uint32_t hit_count;        /* +0x0C: cumulative matches of this rule              */
} z8_cvt_rule_t;

_Static_assert(sizeof(z8_cvt_rule_t) == 16u, "z8_cvt_rule_t must be exact 16 B");

/* ============================================================================
 * 4. Fixed Boot-Cleared DRAM Control Block: Z8CvThreshState (exact 1,024 B)
 * ============================================================================ */

typedef struct Z8CvThreshState {
    /* 0x000..0x04F (80 B): Control Header & Admission Counters */
    uint32_t magic;              /* +0x000: 'CVT1' (0x31545643)                       */
    uint32_t version;            /* +0x004: 1                                         */
    uint32_t enabled;            /* +0x008: 0=stock passthrough (telemetry ok), 1=ON  */
    uint32_t flags;              /* +0x00C: Z8_CVT_FLAG_*                             */
    uint32_t generation;         /* +0x010: incremented on every live update          */
    uint32_t s1_calls;           /* +0x014: total Stage-1 evaluations                 */
    uint32_t s1_overrides;       /* +0x018: Stage-1 evaluations where eff != stock    */
    uint32_t s1_admits;          /* +0x01C: Stage-1 score >= eff_th                   */
    uint32_t s1_rejects;         /* +0x020: Stage-1 score < eff_th                    */
    uint32_t s1_delta_admits;    /* +0x024: Stage-1 newly admitted by override        */
    uint32_t s1_delta_rejects;   /* +0x028: Stage-1 newly rejected by override        */
    uint32_t s2_calls;           /* +0x02C: total Stage-2 evaluations                 */
    uint32_t s2_overrides;       /* +0x030: Stage-2 evaluations where eff != stock    */
    uint32_t s2_admits;          /* +0x034: Stage-2 score > eff_th                    */
    uint32_t s2_rejects;         /* +0x038: Stage-2 score <= eff_th                   */
    uint32_t s2_delta_admits;    /* +0x03C: Stage-2 newly admitted by override        */
    uint32_t s2_delta_rejects;   /* +0x040: Stage-2 newly rejected by override        */
    uint32_t active_rules_mask;  /* +0x044: bitmask of active rules[0..31]            */
    uint32_t named_active_mask;  /* +0x048: bitmask of named[0..23] >= 0              */
    uint32_t reserved_hdr;       /* +0x04C                                            */

    /* 0x050..0x08F (64 B): Live Last-Evaluation Snapshot (HIL/USB observability!) */
    uint8_t  last_subj_mode;     /* +0x050: raw [ctx_arg + 0xD8] (0..7)               */
    uint8_t  last_mode_row;      /* +0x051: Stage-1 mode_row (0..4)                   */
    uint8_t  last_birds_afon;    /* +0x052: raw state[0x176AE] (0/1)                  */
    uint8_t  last_state_176ad;   /* +0x053: raw state[0x176AD] (0/1)                  */
    uint8_t  last_s1_tbl;        /* +0x054: Z8_CVT_TBL_* (1..3)                       */
    uint8_t  last_s1_part;       /* +0x055: part_type (0..14)                         */
    uint8_t  last_s1_subcls;     /* +0x056: sub_cls (0..11)                           */
    uint8_t  last_s1_idx;        /* +0x057: group*12 + sub_cls (0..59)                */
    int16_t  last_s1_stock_th;   /* +0x058: stock threshold at 0x40FF033C             */
    int16_t  last_s1_eff_th;     /* +0x05A: effective threshold returned              */
    int16_t  last_s1_score;      /* +0x05C: candidate score                           */
    uint8_t  last_s1_is_track;   /* +0x05E: 1 if Tracking branch, 0 if Start          */
    uint8_t  last_s1_row;        /* +0x05F: effective row used (0..4)                 */
    uint8_t  last_s2_tbl;        /* +0x060: Z8_CVT_TBL_* (4..6)                       */
    uint8_t  last_s2_part;       /* +0x061: part_type (0..14)                         */
    uint8_t  last_s2_subcls;     /* +0x062: sub_cls (0..11)                           */
    uint8_t  last_s2_idx;        /* +0x063: group*12 + sub_cls (0..59)                */
    int16_t  last_s2_stock_th;   /* +0x064: stock threshold at 0x40FF1194             */
    int16_t  last_s2_eff_th;     /* +0x066: effective threshold written to w21        */
    int16_t  last_s2_score;      /* +0x068: candidate score                           */
    uint8_t  last_s2_row;        /* +0x06A: row decoded from ROM entry VA             */
    uint8_t  last_s2_pad;        /* +0x06B                                            */
    uint32_t birds_afon_frames;  /* +0x06C: Stage-1 evals observed with 0x176AE != 0  */
    uint32_t reserved_snap[8];   /* +0x070..+0x08F (32 B)                             */

    /* 0x090..0x0BF (48 B): 24 Named Quick-Tune Slots (<0 = stock passthrough) */
    int16_t  named[Z8_CVT_NAMED_COUNT];

    /* 0x0C0..0x0FF (64 B): Per-Subject-Mode Live Counters (0..7) */
    uint32_t mode_s1_calls[8];   /* +0x0C0..+0x0DF: Stage-1 calls per subj_mode 0..7  */
    uint32_t mode_s2_admits[8];  /* +0x0E0..+0x0FF: Stage-2 admits per subj_mode 0..7 */

    /* 0x100..0x2FF (512 B): 32 Fine-Grained Per-Table Override Rules */
    z8_cvt_rule_t rules[Z8_CVT_MAX_RULES];

    /* 0x300..0x3FF (256 B): Reserved Tail */
    uint32_t reserved_tail[64];
} Z8CvThreshState;

_Static_assert(sizeof(Z8CvThreshState) == 1024u, "Z8CvThreshState must be exact 1,024 B");
_Static_assert(offsetof(Z8CvThreshState, last_subj_mode) == 0x050u, "last_subj_mode +0x050");
_Static_assert(offsetof(Z8CvThreshState, named)          == 0x090u, "named +0x090");
_Static_assert(offsetof(Z8CvThreshState, mode_s1_calls)  == 0x0C0u, "mode_s1_calls +0x0C0");
_Static_assert(offsetof(Z8CvThreshState, rules)          == 0x100u, "rules +0x100");
_Static_assert(offsetof(Z8CvThreshState, reserved_tail)  == 0x300u, "reserved_tail +0x300");

/* ============================================================================
 * 5. HIL PTP Subop 13 (Z8_HIL_SUB_CV_THRESH) Command Codes
 * ============================================================================ */

enum Z8CvtPtpCmd {
    Z8_CVT_CMD_GET_STATUS  = 0u, /* 0 B args -> 96 B live CVT1 telemetry & named summary */
    Z8_CVT_CMD_SET_CTRL    = 1u, /* 8 B args: u32 enabled, u32 flags                     */
    Z8_CVT_CMD_SET_NAMED   = 2u, /* 8 B args: u32 slot (0..23), i32 value (-1 or 0..1002)*/
    Z8_CVT_CMD_SET_RULE    = 3u, /* 16 B args: u8 slot(0..31), u8 stage_mask, u8 tbl_id,
                                  *   u8 row, u8 subj_mode, u8 part, u8 idx, u8 afon,
                                  *   u8 track, u8 pad, i16 abs, i16 bias, u16 pad       */
    Z8_CVT_CMD_RESET_ALL   = 4u, /* 0 B args: clear all named(-1)/rules(0)/counters, en=0*/
    Z8_CVT_CMD_RESET_STATS = 5u  /* 0 B args: zero counters only (keep config/rules)     */
};

/* ============================================================================
 * 6. Public EL1 & Host Entry Points
 * ============================================================================ */

volatile Z8CvThreshState *z8_cv_thresh_state(void);
volatile Z8CvThreshState *z8_cv_thresh_ensure_init(void);
void     z8_cv_thresh_reset_dormant(void);
void     z8_cv_thresh_quiesce_stock(void);

int32_t  z8_cv_thresh_eval_s1(int32_t stock_th, uint32_t packed_meta, uint32_t packed_track,
                              const void *det_subcls_ptr, uint64_t cv_state_va, int32_t score);
int32_t  z8_cv_thresh_eval_s2(int32_t stock_th, uint64_t rom_entry_va, uint32_t part_type,
                              const void *det, const void *ctx_arg);

uint32_t z8_cv_thresh_ptp_handle(const uint8_t *pay, uint32_t plen, uint8_t *out, uint32_t *count);

#ifdef Z8_CV_THRESH_HOST_TEST
void z8_cv_thresh_host_set_state(Z8CvThreshState *st);
void z8_cv_thresh_host_set_cv_flags(uint8_t state_176ad, uint8_t birds_afon_176ae);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_CV_THRESH_ABI_H */
