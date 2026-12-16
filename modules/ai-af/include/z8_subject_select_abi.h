/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 (C3.11 / Pure-EL1) SubjectSelectService & CvAlgorithmService ABI
 *
 * Reverse-engineered directly from official z8-c311-main.bin (VA = 0x40160000 + file_offset).
 * Every address, size, enum, and field offset below has been verified against ARM64 disassembly
 * of CvAlgorithmService (0x04160000, 0x40FE2000..0x41016000) and
 * SubjectSelectService (0x04150000, 0x410ED000..0x41109000).
 *
 * Target: AArch64 little-endian (LP64), C11 / GNU11.
 */
#ifndef Z8_SUBJECT_SELECT_ABI_H
#define Z8_SUBJECT_SELECT_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Service IDs & Inter-Service Message Codes (RODATA 0x44E2B8F8..0x44E2BA10)
 * ============================================================================ */

#define Z8_SVC_SUBJECT_SELECT            0x04150000u  /* SubjectSelectService (0x410ED000..0x41109000) */
#define Z8_SVC_CV_ALGORITHM              0x04160000u  /* CvAlgorithmService   (0x40FE2000..0x41016000) */
#define Z8_SVC_AF                        0x04200000u  /* AfService                                     */

/* CvAlgorithmService -> SubjectSelectService callbacks (via 0x410ED8A8) */
#define Z8_MSG_CV_INPUT_TRACKER_SYNC     0x04160001u  /* External control / tracker sync               */
#define Z8_MSG_CV_INPUT_AF_CTRL          0x04160002u  /* AF / User ctrl block (0x778 B -> +0x238)      */
#define Z8_MSG_CV_INPUT_FRAME_READY      0x04160003u  /* New LiveView CV frame trigger                 */
#define Z8_MSG_CV_INPUT_STOP             0x04160004u  /* Stop / flush CV pipeline                      */
#define Z8_MSG_CV_PUB_PHASE0             0x04160005u  /* Pre-pass publish (0x40FEB6B4)                 */
#define Z8_MSG_CV_PUB_PHASE1             0x04160006u  /* Mid-pass publish -> 0x04150003 OSD (0x40FE9CFC)*/
#define Z8_MSG_CV_PUB_PHASE2             0x04160007u  /* Main frame publish -> 0x04150002/03 (0x40FE9EEC)*/
#define Z8_MSG_CV_PUB_HW_AUX             0x04160008u  /* Aux / IPU result notify (0x40FEA6E0)          */
#define Z8_MSG_CV_REQ_SUBJECT_SELECT     0x04160009u  /* Sync callback: fill 0xB84 B SelectionList!    */
#define Z8_MSG_CV_HW_EVENT_A             0x04161101u  /* Internal event bit 0x200 (IPU/3D tracking)    */
#define Z8_MSG_CV_HW_EVENT_B             0x04161102u  /* Internal event bit 0x400                      */

/* SubjectSelectService -> AfService / GUI / OSD outputs (via [0x0A04842B00 + 0x58]) */
#define Z8_MSG_SS_PUB_STATUS             0x04150001u
#define Z8_MSG_SS_PUB_AF_TARGETS         0x04150002u  /* 0x1D28 B z8_af_subject_packet_t (0x410FA878)  */
#define Z8_MSG_SS_PUB_OSD_BOXES          0x04150003u  /* OSD boxes + L/R switch arrows (0x410FB4C0)    */
#define Z8_MSG_SS_PUB_PREPARE            0x04150006u  /* Pre-publish notify (0x410EDC7C)               */
#define Z8_MSG_SS_CMD_START              0x04151001u
#define Z8_MSG_SS_CMD_STOP               0x04151002u
#define Z8_MSG_SS_CMD_DONE               0x04151003u
#define Z8_MSG_AF_TO_SS_FRAME_SYNC       0x04200012u  /* AfService -> SubjectSelectService (0x410ED694)*/

/* ============================================================================
 * 2. Verified Fixed DRAM Global Addresses (Nikon Z8 C3.11)
 * ============================================================================ */

#define Z8_DRAM_CV_AUX_SINGLETON         0x0A03BD07F0ULL /* Aux IPU / event callback singleton         */
#define Z8_DRAM_CV_SVC_STATE             0x0A03BD25D0ULL /* CvAlgorithmService master state            */
#define Z8_DRAM_CV_AF_CTRL_BUF           0x0A03BD2808ULL /* 0x0A03BD25D0 + 0x238 (0x778 B AF ctrl)     */
#define Z8_DRAM_CV_SELECTION_LIST        0x0A03BD2F80ULL /* 0x0A03BD25D0 + 0x9B0 (0xB84 B ranked list) */
#define Z8_DRAM_SUBJECT_DB_PTR           0x0A03BD4338ULL /* z8_subject_db_t** (points to 0x41F40 B DB) */
#define Z8_DRAM_CV_RING_HISTORY          0x0A03BD4340ULL /* 0x9C8 B recent frame metadata ring         */
#define Z8_DRAM_CV_GYRO_STATE            0x0A03BD4D08ULL /* uint32_t camera motion / gyro flag         */
#define Z8_DRAM_CV_PRIMARY_SNAPSHOT_PTR  0x0A03BD4D10ULL /* Base ptr; +0x1041D0 holds 0x2E0 primary    */
#define Z8_DRAM_CV_TRACKER_WORK_PTR      0x0A03BD4D50ULL /* Multi-frame association workspace ptr      */
#define Z8_DRAM_CV_COORD_CTX             0x0A03BD78D0ULL /* Coord space (+0x1C..+0x26) & input buffer  */

#define Z8_DRAM_SS_STATE                 0x0A04842B00ULL /* SubjectSelectService master singleton      */
#define Z8_DRAM_SS_OSD_OUT_BUF           0x0A04848750ULL /* 0x0A04842B00 + 0x5C50 (0x04150003 OSD buf) */
#define Z8_DRAM_SS_HELPER                0x0A04851C68ULL /* SubjectSelectService switch/coord helper   */
#define Z8_DRAM_SS_SWITCH_JUMP_TBL       0x0A029D6878ULL /* 10-entry switch table (ROM fo=0x4CE1878)   */

/* Key scalar & tracker field addresses inside Z8_DRAM_SS_STATE (0x0A04842B00) */
#define Z8_DRAM_SS_MANUAL_OVERRIDE_STATE (Z8_DRAM_SS_STATE + 0x1564ULL) /* uint32_t: 2 on auto-keep OR manual */
#define Z8_DRAM_SS_MANUAL_LOCK_GROUP_ID  (Z8_DRAM_SS_STATE + 0x1568ULL) /* int32_t: locked group_id           */
#define Z8_DRAM_SS_MANUAL_SWITCH_REASON  (Z8_DRAM_SS_STATE + 0x159CULL) /* uint32_t: 2 ONLY on real manual L/R (0x410EDF88), 0 on auto-continue (0x410EE080) */
#define Z8_DRAM_SS_LIVE_PART_TRACK_672   (Z8_DRAM_SS_STATE + 0x15C0ULL) /* 0x2A0 B (672 B): 6-part live track */
#define Z8_DRAM_SS_EYE_HOLD_SNAP_672     (Z8_DRAM_SS_STATE + 0x1860ULL) /* 0x2A0 B (672 B): SW1 eye-hold snap */
#define Z8_DRAM_SS_EYE_HOLD_GEN          (Z8_DRAM_SS_STATE + 0x1B08ULL) /* int32_t: SW1 hold generation_id    */
#define Z8_DRAM_SS_EYE_HOLD_GID          (Z8_DRAM_SS_STATE + 0x1B0CULL) /* int32_t: SW1 hold group_id         */
#define Z8_DRAM_SS_SUBJ_DET_ENABLE       (Z8_DRAM_SS_STATE + 0x1B10ULL) /* uint8_t: 1 when subject det active */
#define Z8_DRAM_SS_MAIN_TRACK_ENTRY      (Z8_DRAM_SS_STATE + 0x1B38ULL) /* 0x100 B: primary tracker (+0xD0=gid)*/
#define Z8_DRAM_SS_SELECTED_GROUP_ID     (Z8_DRAM_SS_STATE + 0x1C08ULL) /* int32_t: current primary id        */
#define Z8_DRAM_SS_SLOT_TRACK_BASE       (Z8_DRAM_SS_STATE + 0x1C38ULL) /* 8 * 0x100 B: area-slot trackers    */
#define Z8_DRAM_SS_SLOT0_GROUP_ID        (Z8_DRAM_SS_STATE + 0x1D08ULL) /* int32_t: slot[s] gid (+s*0x100)    */
#define Z8_DRAM_SS_PRIMARY_ENTRY_CACHE   (Z8_DRAM_SS_STATE + 0x85D8ULL) /* z8_selection_entry_t (0x5C) */
#define Z8_DRAM_SS_PRIMARY_CACHE_VALID   (Z8_DRAM_SS_STATE + 0x8690ULL) /* uint32_t: 1 if valid        */
#define Z8_DRAM_SS_RUN_STATE             (Z8_DRAM_SS_STATE + 0x881CULL) /* uint32_t: 2 when SS running */
#define Z8_DRAM_SS_SWITCH_CMD            (Z8_DRAM_SS_STATE + 0x8824ULL) /* uint32_t: 0..9 switch cmd   */
#define Z8_DRAM_SS_SWITCH_SLOT           (Z8_DRAM_SS_STATE + 0x8828ULL) /* int32_t: 0..7 area slot idx */
#define Z8_DRAM_SS_DIRECT_TARGET_GID     (Z8_DRAM_SS_STATE + 0x882CULL) /* int32_t: target gid for cmd=6 (0x410EDF0C) */
#define Z8_DRAM_SS_PREV_TRACK_SNAP       (Z8_DRAM_SS_STATE + 0x8A80ULL) /* 0x100 B: prev-frame tracker snap   */
#define Z8_DRAM_SS_ACTIVE_TRACK_STATE    (Z8_DRAM_SS_STATE + 0x8B80ULL) /* uint32_t: 0..3 track state  */
#define Z8_DRAM_SS_ACTIVE_PART_CAT       (Z8_DRAM_SS_STATE + 0x8B8CULL) /* int32_t: active category    */
#define Z8_DRAM_SS_ACTIVE_GROUP_ID       (Z8_DRAM_SS_STATE + 0x8B94ULL) /* int32_t: tracked group_id   */

/* Key scalar field addresses inside Z8_DRAM_SS_HELPER (0x0A04851C68) */
#define Z8_DRAM_SS_FRAME_RECT            (Z8_DRAM_SS_HELPER + 0x001CULL) /* i16 x0,y0,w,h (+0x20/+0x22) */
#define Z8_DRAM_SS_LEFT_NEIGHBOR_GID     (Z8_DRAM_SS_HELPER + 0x0098ULL) /* int32_t: L-arrow target id  */
#define Z8_DRAM_SS_RIGHT_NEIGHBOR_GID    (Z8_DRAM_SS_HELPER + 0x00C8ULL) /* int32_t: R-arrow target id  */
#define Z8_DRAM_SS_MANUAL_SWITCH_ACTIVE  (Z8_DRAM_SS_HELPER + 0x0138ULL) /* uint8_t: 1=user L/R locked  */
#define Z8_DRAM_SS_MANUAL_SWITCH_DIR     (Z8_DRAM_SS_HELPER + 0x013CULL) /* uint32_t: 0=none,1=R,2=L    */

/* ============================================================================
 * 3. Verified ROM Function Addresses & Candidate EL1 Hook Sites (C3.11)
 * ============================================================================ */

#define Z8_ROM_BASE                      0x40160000ULL

/* CvAlgorithmService helpers & pipeline */
#define Z8_FN_CV_PROCESS_FRAME           0x40FE9D3CULL /* Per-frame detect/track/publish pipeline      */
#define Z8_FN_CV_SELECT_AND_COMMIT       0x40FEAE04ULL /* Fires 0x04160009 then commits via 0x40FF8174 */
#define Z8_FN_CV_PUBLISH_MSG             0x40FECA84ULL /* Publishes 0x04160005/06/07 with SubjectDb*   */
#define Z8_FN_GET_SUBJECT_DB             0x40FECD48ULL /* Returns *(z8_subject_db_t**)0x0A03BD4338     */
#define Z8_FN_GET_SUBJECT_BANKS          0x40FECD60ULL /* Returns &db->banks[0] (db + 0x848)           */
#define Z8_FN_GET_PART_RECT              0x40FECD7CULL /* Extracts active (cx,cy),(w,h) from 0x2E0     */
#define Z8_FN_FIND_PRIMARY_GROUP         0x40FECE00ULL /* Finds group with state==2 && rank==2         */
#define Z8_FN_GET_PRI_SEC_GROUPS         0x40FECE40ULL /* Populates out[3] = {primary, sec1, sec2}     */
#define Z8_FN_FIND_GROUP_BY_ID           0x40FECE98ULL /* Finds group by group_id (group + 0x10)       */
#define Z8_FN_GET_PART_RECORD            0x40FECEC4ULL /* (group, cat) -> &db->banks[cat].parts[slot]  */
#define Z8_FN_CV_MULTI_FRAME_FUSE        0x40FEEDF4ULL /* Multi-frame IoU association & grouping       */
#define Z8_FN_CV_COMMIT_SELECTION        0x40FF8174ULL /* Validates & writes SelectionList -> SubjectDb*/

/* SubjectSelectService core functions */
#define Z8_FN_SS_CALLBACK_DISPATCH       0x410ED8A8ULL /* Handles 0x04160005..0x04160009 from CvAlgo   */
#define Z8_FN_SS_SELECT_04160009         0x410EDA2CULL /* Builds 0xB84 B SelectionList in [x29]        */
#define Z8_FN_SS_AUTO_WINNER_PICKER      0x410F48B0ULL /* Auto-selection candidate winner picker       */
#define Z8_FN_SS_PACK_AF_TARGETS         0x410FA878ULL /* Packs 0x1D28 B 0x04150002 -> AfService       */
#define Z8_FN_SS_PACK_AF_ENTRY           0x410FAB74ULL /* Packs one 0xE8 B subject entry               */
#define Z8_FN_SS_PACK_OSD_BOXES          0x410FB4C0ULL /* Packs 0x04150003 OSD + L/R neighbor IDs      */
#define Z8_FN_SS_MANUAL_LR_SWITCH        0x410FD2C8ULL /* Handles L/R/Toggle/Cancel manual switching   */
#define Z8_FN_SS_EXTRACT_CLAMPED_RECT    0x410FD6A0ULL /* Extracts & clamps part rect in pixel coords  */
#define Z8_FN_SS_EXTRACT_Q12_RECT        0x410F3494ULL /* Converts part rect to Q12 (0..4096) coords   */

/* Candidate EL1 Hook Sites (verified raw 32-bit instruction words in z8-c311-main.bin) */
#define Z8_FN_SS_SYNC_CTRL_COPY          0x40DAF2C4ULL /* Copies 0x1B4 B ctrl block into SS+0x8694     */

#define Z8_HOOK_SITE_A0_VA               0x40FEAE50ULL /* r110: blr x8 (0x04160009 SubjectSelect wrap)  */
#define Z8_HOOK_SITE_A0_INSN             0xD63F0100u   /* Exact original instruction at 0x40FEAE50     */

#define Z8_HOOK_SITE_A0B_VA              0x410EDA58ULL /* r123: bl #0x40daf2c4 (post-memcpy cmd=6 inj) */
#define Z8_HOOK_SITE_A0B_INSN            0x97F3061Bu   /* Exact original instruction at 0x410EDA58     */

#define Z8_HOOK_SITE_A1_VA               0x40FEAEC0ULL /* RECOMMENDED: bl #0x40ff8174 (primary commit) */
#define Z8_HOOK_SITE_A1_INSN             0x940034ADu   /* Exact original instruction at 0x40FEAEC0     */

#define Z8_HOOK_SITE_A2_VA               0x40FF8174ULL /* ALT: commitSubjectSelection entry            */
#define Z8_HOOK_SITE_A2_INSN             0xD101C3FFu   /* sub sp, sp, #0x70                            */

#define Z8_HOOK_SITE_B1_VA               0x410EF7F0ULL /* ALT: SS 0x04160009 tail before primary cache */
#define Z8_HOOK_SITE_B1_INSN             0x5290D20Au   /* mov w10, #0x8690                             */

#define Z8_HOOK_SITE_C1_VA               0x410F20E0ULL /* ALT: SS auto-winner call bl #0x410f48b0      */
#define Z8_HOOK_SITE_C1_INSN             0x940009F4u   /* bl #0x410f48b0                               */

/* ============================================================================
 * 4. Enumerations (14 Categories, Selection Ranks, Coordinate Source Modes)
 * ============================================================================ */

#define Z8_MAX_GROUPS                    26u /* 0x1A max composite subjects per frame */
#define Z8_MAX_PARTS_PER_CAT             26u /* 0x1A max detections per category bank */
#define Z8_NUM_CATEGORIES                14u /* 0x0E subject part categories          */
#define Z8_MAX_SELECTION_ENTRIES         32u /* 0x20 max entries in SelectionList     */

/* 14 Subject Part Categories (verified from RODATA 0x440074A4 & 0x40FF7D00..0x40FF7FC0) */
typedef enum z8_subject_category {
    Z8_CAT_FACE_IND       = 0,  /* "FaceInd" — Human Face                             */
    Z8_CAT_BODY_IND       = 1,  /* "BodyInd" — Human Body / Upper Body                */
    Z8_CAT_HEAD_IND       = 2,  /* "HeadInd" — Human Head                             */
    Z8_CAT_UNKNOWN        = 3,  /* "Unknown" — Reserved / Generic Human Torso         */
    Z8_CAT_LEYE_IND       = 4,  /* "LEyeInd" — Human Left Eye                         */
    Z8_CAT_REYE_IND       = 5,  /* "REyeInd" — Human Right Eye                        */
    Z8_CAT_ANIMAL_HEAD    = 6,  /* "AnimalH" — Animal / Bird Head                     */
    Z8_CAT_ANIMAL_ENTIRE  = 7,  /* "AnimalE" — Animal / Bird Body                     */
    Z8_CAT_VEHICLE_MAIN   = 8,  /* "Vehicle" — Vehicle Main / Front (Car/Plane/Train) */
    Z8_CAT_VEHICLE_SUB    = 9,  /* "Vehicle" — Vehicle Secondary / Whole              */
    Z8_CAT_ANIMAL_LEYE    = 10, /* "AnimalL" — Animal / Bird Left Eye                 */
    Z8_CAT_ANIMAL_REYE    = 11, /* "AnimalR" — Animal / Bird Right Eye                */
    Z8_CAT_PLANE_COCKPIT  = 12, /* "PlaneCo" — Airplane Cockpit / Train Cab           */
    Z8_CAT_RIDER_HELMET   = 13, /* "RiderHe" — Motorcycle Rider Helmet                */
    Z8_CAT_NONE           = -1
} z8_subject_category_t;

/* Lifecycle state in SubjectGroup.state (+0x34) and SubjectPart.state (+0x2C8) */
typedef enum z8_subject_state {
    Z8_SUBJ_STATE_EMPTY   = 0,
    Z8_SUBJ_STATE_INIT    = 1,
    Z8_SUBJ_STATE_ACTIVE  = 2,  /* Valid live subject/part                            */
    Z8_SUBJ_STATE_EXPIRED = 3
} z8_subject_state_t;

/* Selection rank in SubjectGroup.selection_rank (+0x14) and SelectionEntry.selection_rank (+0x38) */
typedef enum z8_selection_rank {
    Z8_RANK_CANDIDATE     = 0,  /* Active non-selected candidate (gray box)           */
    Z8_RANK_SECONDARY     = 1,  /* Secondary / sub-priority candidate (max 2)         */
    Z8_RANK_PRIMARY       = 2   /* Primary AF target (white box + eye box, max 1)     */
} z8_selection_rank_t;

/* Coordinate source selector in SubjectPart.pos_src_mode (+0x2A0) and size_src_mode (+0x298) */
typedef enum z8_coord_src_mode {
    Z8_COORD_SRC_TRACKED   = 0, /* Use +0x234/+0x236 (pos) and +0x230/+0x232 (size)   */
    Z8_COORD_SRC_DETECTED  = 1, /* Use +0x0D0/+0x0D2 (pos) and +0x0D4/+0x0D6 (size)   */
    Z8_COORD_SRC_PREDICTED = 2  /* Use +0x260/+0x262 (pos) and +0x264/+0x266 (size)   */
} z8_coord_src_mode_t;

/* Manual switch commands at Z8_DRAM_SS_SWITCH_CMD (0x0A04842B00 + 0x8824) */
typedef enum z8_switch_cmd {
    Z8_SW_CMD_AUTO_KEEP     = 0, /* Normal auto / keep current primary (0x410EE01C)   */
    Z8_SW_CMD_TOUCH_OR_AREA = 1, /* Area/index pick (0x410EDDC8)                      */
    Z8_SW_CMD_SWITCH_LEFT   = 2, /* Multi-selector Left -> 0x410FD2C8(cmd=1)          */
    Z8_SW_CMD_SWITCH_RIGHT  = 3, /* Multi-selector Right -> 0x410FD2C8(cmd=2)         */
    Z8_SW_CMD_AF_POINT      = 4, /* Explicit AF grid coord (0x410EDE28)               */
    Z8_SW_CMD_RESET_LOCK    = 5, /* Release lock (0x410EE05C)                         */
    Z8_SW_CMD_DIRECT_GID    = 6, /* Select explicit group_id at +0x882C (0x410EDF0C)  */
    Z8_SW_CMD_EYE_HOLD      = 7, /* Hold / verify tracked eye (0x410EDE6C)            */
    Z8_SW_CMD_CLEAR_MANUAL  = 8, /* Clear manual state -> auto (0x410EDEFC)           */
    Z8_SW_CMD_TOGGLE_LR     = 9  /* Toggle L/R -> 0x410FD2C8(cmd=3)                   */
} z8_switch_cmd_t;

/* ============================================================================
 * 5. Core Subject Database Structures (*0x0A03BD4338, Total Size = 0x41F40 B)
 * ============================================================================ */

typedef struct z8_point16 {
    int16_t x;
    int16_t y;
} z8_point16_t;

typedef struct z8_size16 {
    int16_t w;
    int16_t h;
} z8_size16_t;

typedef struct z8_rect16 {
    int16_t x;  /* Center X or Left X depending on context; in SubjectPart it is Center X! */
    int16_t y;  /* Center Y or Top Y depending on context; in SubjectPart it is Center Y!  */
    int16_t w;
    int16_t h;
} z8_rect16_t;

/*
 * Composite Subject Group (stride = 0x50 = 80 bytes).
 * Stored at SubjectDb + 0x20 + group_idx * 0x50 (26 entries: +0x0020 .. +0x083F).
 * Links up to 14 body/face/eye/head/animal/vehicle parts belonging to one physical subject.
 */
typedef struct z8_subject_group {
    int8_t   part_slot[Z8_NUM_CATEGORIES]; /* +0x00..+0x0D: slot index 0..25 in banks[cat], or -1  */
    uint8_t  all_parts_expired;            /* +0x0E: 1 if every linked part expired (0x40FED2A8)   */
    uint8_t  _pad0f;                       /* +0x0F                                                */
    int32_t  group_id;                     /* +0x10: persistent composite subject ID (0..25 / UID) */
    uint32_t selection_rank;               /* +0x14: z8_selection_rank_t (2=PRIMARY,1=SEC,0=CAND)  */
    uint32_t priority_flag;                /* +0x18: sub-priority / tie-break flag (from 0x40FF8174)*/
    int32_t  selected_part_cat;            /* +0x1C: active part z8_subject_category_t (or -1)     */
    union {
        uint8_t  _reserved20[0x14];        /* +0x20..+0x33: legacy raw slice                       */
        struct {
            uint8_t  _unused20[8];         /* +0x20..+0x27: unused / zero-filled (0x4100064C)      */
            uint32_t family_detect_counts[3]; /* +0x28..+0x33: [0]=Human,[1]=Animal,[2]=Vehicle    */
        };
    };
    uint32_t state;                        /* +0x34: z8_subject_state_t (2 = ACTIVE)               */
    int32_t  generation_id;                /* +0x38: monotonic group creation/generation counter   */
    uint32_t _reserved3c;                  /* +0x3C                                                */
    uint64_t last_seen_ts;                 /* +0x40: timestamp (used in 0x410FCA30)                */
    void    *aux_track_ptr;                /* +0x48: heap pointer to per-group tracker (0x40FEF1F8)*/
} z8_subject_group_t;

_Static_assert(sizeof(z8_subject_group_t) == 0x50, "z8_subject_group_t must be 0x50 bytes");
_Static_assert(offsetof(z8_subject_group_t, all_parts_expired) == 0x0E, "group+0x0E");
_Static_assert(offsetof(z8_subject_group_t, group_id) == 0x10, "group+0x10");
_Static_assert(offsetof(z8_subject_group_t, selection_rank) == 0x14, "group+0x14");
_Static_assert(offsetof(z8_subject_group_t, priority_flag) == 0x18, "group+0x18");
_Static_assert(offsetof(z8_subject_group_t, selected_part_cat) == 0x1C, "group+0x1C");
_Static_assert(offsetof(z8_subject_group_t, state) == 0x34, "group+0x34");
_Static_assert(offsetof(z8_subject_group_t, generation_id) == 0x38, "group+0x38");
_Static_assert(offsetof(z8_subject_group_t, aux_track_ptr) == 0x48, "group+0x48");

/*
 * Individual Subject Part Record (stride = 0x2E0 = 736 bytes).
 * Stored at SubjectDb + 0x848 + cat * 0x4AC8 + slot * 0x2E0.
 *
 * Coordinate convention (verified in 0x40FECD7C, 0x410FD6A0, 0x410F3494):
 *   - All (x, y) coordinates are BOX CENTER in sensor/CV pixel space [0..frame_w, 0..frame_h],
 *     where (frame_w, frame_h) is stored at Z8_DRAM_CV_COORD_CTX+0x20/+0x22 and
 *     Z8_DRAM_SS_HELPER+0x20/+0x22 (typically 640x426 or 1024x682 depending on LV feed).
 *   - Top-left corner is computed by 0x410FD8A0..0x410FD8B4 as:
 *       left = cx - (w / 2),  top = cy - (h / 2)
 */
typedef struct z8_subject_part {
    /* 0x000..0x04F: Lifecycle, detection freshness & expiry timers */
    uint8_t  expired_flag;         /* +0x000: 1 if timed out / expired (0x40FED11C, 0x40FE6E58) */
    uint8_t  _flags_001[7];        /* +0x001..+0x007: sub-flags serialized at 0x4100CFF0..00C   */
    uint64_t last_hit_ts;          /* +0x008: timestamp of last detection hit (0x410FCB5C)      */
    uint8_t  detect_streak;        /* +0x010: consecutive detection count (checked >= 7!)       */
    uint8_t  _pad011[3];           /* +0x011..+0x013                                            */
    uint32_t detect_state;         /* +0x014: 0=none, 1=init, 2=detected, 3=lost (0x40FED1E4)   */
    uint64_t detect_ts;            /* +0x018: detection update timestamp (0x40FED218)           */
    union {
        uint8_t  tracking_active;  /* Legacy alias; true +0x020 is occluded / lost-hold (re_01) */
        uint8_t  occluded_020;     /* +0x020: 1 if occluded / lost-hold (0x41009D38/9E60/9F98)  */
    };
    uint8_t  _pad021[7];           /* +0x021..+0x027                                            */
    uint64_t track_ts;             /* +0x028: tracker update timestamp (0x40FED23C)             */
    union {
        uint8_t  hold_active;      /* Legacy alias; true +0x030 is KLT drift_flag (re_01)       */
        uint8_t  klt_drift_030;    /* +0x030: KLT drift_flag (0=clean, 1=hold, 2=severe drift)  */
    };
    uint8_t  occluded_flag;        /* +0x031: secondary overlap/drift flag (0x40FED260)         */
    uint8_t  _pad032[6];           /* +0x032..+0x037                                            */
    uint64_t coast_ts;             /* +0x038: coast/lost timer timestamp (0x40FED0DC)           */
    uint8_t  stale_flag;           /* +0x040: 1 if stale/unreliable (0x40FED120, 0x410F08A8)    */
    uint8_t  _pad041[15];          /* +0x041..+0x04F                                            */

    /* 0x050..0x0CF: Detector score, pose/attributes, sub-point */
    int32_t  confidence_score;     /* +0x050: detection score (high-conf threshold > 0x2BB=699) */
    int8_t   score_attr_054;       /* +0x054                                                    */
    uint8_t  _pad055[8];           /* +0x055..+0x05C                                            */
    uint8_t  attr_05d;             /* +0x05D: packed into telemetry bitfield (0x4100CDC0)       */
    uint8_t  attr_05e;             /* +0x05E                                                    */
    int8_t   yaw_or_angle_05f;     /* +0x05F: face pose / orientation byte (0x410021E4)         */
    int8_t   pitch_or_angle_060;   /* +0x060: face pose / orientation byte (0x410021FC)         */
    uint8_t  _pad061[11];          /* +0x061..+0x06B                                            */
    int32_t  score_aux_06c;        /* +0x06C                                                    */
    uint8_t  _pad070[8];           /* +0x070..+0x077                                            */
    uint8_t  meta_078[14];         /* +0x078..+0x085                                            */
    int16_t  sub_attr_086[2];      /* +0x086..+0x089                                            */
    uint8_t  _pad08a[2];           /* +0x08A..+0x08B                                            */
    int16_t  anchor_cx;            /* +0x08C: refined center X override if != -1 (0x4100AD98)   */
    int16_t  anchor_cy;            /* +0x08E: refined center Y override if != -1 (0x4100ADB0)   */
    uint8_t  _pad090[4];           /* +0x090..+0x093                                            */
    uint8_t  eye_open_state_094;   /* +0x094: 3-bit state (0x4100CEA0)                          */
    uint8_t  eye_open_state_095;   /* +0x095: 3-bit state (0x4100CEB0)                          */
    uint8_t  _pad096;              /* +0x096                                                    */
    uint8_t  eye_open_state_097;   /* +0x097: 2-bit state (0x4100CEC8)                          */
    union {
        uint8_t  _pad098[4];       /* Legacy alias; true +0x098 is KLT drift_mismatch_count     */
        uint32_t klt_drift_cnt_098;/* +0x098: KLT drift mismatch counter (0x41009150/95D4)      */
    };
    uint16_t aux_buf_len;          /* +0x09C: length of heap buffer at +0x0A0 (0x40FF88A0)      */
    uint16_t _pad09e;              /* +0x09E                                                    */
    void    *aux_feature_ptr;      /* +0x0A0: optional heap feature/history ptr (0x40FF887C)    */
    union {
        uint32_t age_frames;       /* Legacy alias; true +0x0A8 is color-hist EMD (re_01)       */
        int32_t  hist_emd_0a8;     /* +0x0A8: color-hist EMD (drift thresh >= 9176 / 0x23D8)    */
    };
    uint32_t _pad0ac;              /* +0x0AC                                                    */
    int16_t  sub_pt_raw_x;         /* +0x0B0: AnimalE sub-point raw X (0x41010DBC)              */
    int16_t  sub_pt_raw_y;         /* +0x0B2: AnimalE sub-point raw Y (0x41010DB8)              */
    uint32_t sub_pt_meta;          /* +0x0B4                                                    */
    uint32_t sub_pt_valid;         /* +0x0B8: AnimalE sub-point valid flag (0x41010D94)         */
    uint8_t  sub_pt_flag_bc;       /* +0x0BC                                                    */
    uint8_t  _pad0bd[3];           /* +0x0BD..+0x0BF                                            */
    int16_t  sub_pt_x;             /* +0x0C0: tracked sub-point X (0x41010E5C)                  */
    int16_t  sub_pt_y;             /* +0x0C2: tracked sub-point Y (0x41010E74)                  */
    uint32_t sub_pt_frame_a;       /* +0x0C4                                                    */
    uint32_t sub_pt_frame_b;       /* +0x0C8                                                    */
    uint8_t  sub_pt_updated;       /* +0x0CC                                                    */
    uint8_t  _pad0cd[3];           /* +0x0CD..+0x0CF                                            */

    /* 0x0D0..0x0EF: Raw Detected Bounding Box (used when pos_src_mode / size_src_mode == 1) */
    int16_t  det_cx;               /* +0x0D0: detected center X (0x40FECD90)                    */
    int16_t  det_cy;               /* +0x0D2: detected center Y (0x40FECD94)                    */
    int16_t  det_w;                /* +0x0D4: detected width    (0x40FECDD0)                    */
    int16_t  det_h;                /* +0x0D6: detected height   (0x40FECDD4)                    */
    int16_t  det_conf;             /* +0x0D8: detected confidence / angle (0x410FD844)          */
    uint16_t det_valid;            /* +0x0DA: 1 if detected on current frame (0x410FD9A4)       */
    uint32_t det_frame_id;         /* +0x0DC: frame_id of last detection (0x410110FC)           */
    uint64_t det_timestamp;        /* +0x0E0: detection timestamp                               */
    uint64_t tracker_token;        /* +0x0E8: copied from input pkt +0x4D0 (0x410114DC)         */

    /* 0x0F0..0x22F: Template/Optical Tracker Payload (0x140 B copied from input +0xA8 at 0x410114E0) */
    uint8_t  tracker_payload[0x140]; /* +0x0F0..+0x22F                                          */

    /* 0x230..0x25F: Tracked / Motion-Propagated Box (used when pos_src_mode / size_src_mode == 0) */
    int16_t  trk_w;                /* +0x230: tracked width    (0x40FECDE8, 0x410114F4)         */
    int16_t  trk_h;                /* +0x232: tracked height   (0x40FECDEC)                     */
    int16_t  trk_cx;               /* +0x234: tracked center X (0x40FECDA8, 0x410114F8)         */
    int16_t  trk_cy;               /* +0x236: tracked center Y (0x40FECDAC)                     */
    uint64_t trk_meta_238;         /* +0x238: copied from input +0x94/+0x98 (0x41011530)        */
    uint32_t trk_status;           /* +0x240: 1 = tracker converged (0x41011520)                */
    uint8_t  trk_updated;          /* +0x244: 1 when updated this frame (0x410114FC)            */
    uint8_t  trk_converged;        /* +0x245: (trk_status == 1) (0x41011534, 0x410FD9BC)        */
    uint8_t  _pad246;              /* +0x246                                                    */
    uint8_t  trk_fallback_flag;    /* +0x247: (0x410FD9C4)                                      */
    uint8_t  trk_quality;          /* +0x248: copied from input +0xA4 (0x41011524)              */
    uint8_t  _pad249[3];           /* +0x249..+0x24B                                            */
    uint32_t trk_score;            /* +0x24C: copied from input +0x264 (0x41011528)             */
    uint32_t trk_frame_id;         /* +0x250: frame_id of tracker update (0x4101152C)           */
    uint32_t _pad254;              /* +0x254                                                    */
    uint64_t _reserved258;         /* +0x258                                                    */

    /* 0x260..0x297: Predicted / Kalman-Smoothed Box (used when pos_src_mode / size_src_mode == 2) */
    int16_t  pred_cx;              /* +0x260: predicted center X (0x40FECD9C, 0x40FF881C)       */
    int16_t  pred_cy;              /* +0x262: predicted center Y (0x40FECDA0)                   */
    int16_t  pred_w;               /* +0x264: predicted width    (0x40FECDDC)                   */
    int16_t  pred_h;               /* +0x266: predicted height   (0x40FECDE0)                   */
    int16_t  pred_conf;            /* +0x268: predicted confidence (0x410FD85C)                 */
    uint8_t  pred_extra[0x1A];     /* +0x26A..+0x283: 0x24 B block copied at 0x40FF8824         */
    uint32_t pred_frame_id;        /* +0x284: frame_id of prediction (0x40FF8834)               */
    uint8_t  _pad288[8];           /* +0x288..+0x28F                                            */
    int16_t  eye_aux_290;          /* +0x290 (0x40FF8ABC)                                       */
    int16_t  eye_aux_292;          /* +0x292 (0x40FF8AAC)                                       */
    uint32_t eye_aux_294;          /* +0x294 (0x40FF8AB0)                                       */

    /* 0x298..0x2DF: Source Selectors, Parent/Child Links, Category & Lifecycle State */
    uint32_t size_src_mode;        /* +0x298: z8_coord_src_mode_t for (w, h)                    */
    uint32_t size_frame_id;        /* +0x29C: frame_id of last size update                      */
    uint32_t pos_src_mode;         /* +0x2A0: z8_coord_src_mode_t for (cx, cy)                  */
    uint32_t pos_frame_id;         /* +0x2A4: frame_id of last position update                  */
    int8_t   child_slot_a;         /* +0x2A8: Face->LEye / AnimalH->AnimalL slot (or -1)        */
    int8_t   child_slot_b;         /* +0x2A9: Face->REye / AnimalH->AnimalR slot (or -1)        */
    int8_t   child_slot_c;         /* +0x2AA: Vehicle->PlaneCo slot (or -1)                     */
    uint8_t  _pad2ab;              /* +0x2AB                                                    */
    int32_t  group_id;             /* +0x2AC: owning z8_subject_group_t.group_id (0x40FF7FF8)   */
    int32_t  category_id;          /* +0x2B0: z8_subject_category_t (0..13) (0x41010BA8)        */
    union {
        uint32_t miss_count;       /* Legacy alias; true +0x2B4 is sub_species_id (re_01)       */
        int32_t  sub_species_id;   /* +0x2B4: 1=Bird,2/3=Dog/Cat,4/5=Car/Moto,6=Train,7=Plane   */
    };
    uint16_t hit_count;            /* +0x2B8: cumulative detection hit count (0x4100B130)       */
    uint8_t  _pad2ba[14];          /* +0x2BA..+0x2C7                                            */
    uint32_t state;                /* +0x2C8: z8_subject_state_t (2 = ACTIVE) (0x40FF7FE4)      */
    uint8_t  reset_needed;         /* +0x2CC: set to 1 on primary/secondary change (0x40FF85B0) */
    uint8_t  suppress_eye;         /* +0x2CD: suppress eye box flag (0x410FCBC8)                */
    uint8_t  _pad2ce[6];           /* +0x2CE..+0x2D3                                            */
    uint32_t part_uid;             /* +0x2D4: unique part instance ID (0x40FF8CC4)              */
    uint64_t created_ts;           /* +0x2D8: creation timestamp (0x410F22C8)                   */
} z8_subject_part_t;

_Static_assert(sizeof(z8_subject_part_t) == 0x2E0, "z8_subject_part_t must be 0x2E0 bytes");
_Static_assert(offsetof(z8_subject_part_t, confidence_score) == 0x050, "part+0x050");
_Static_assert(offsetof(z8_subject_part_t, det_cx) == 0x0D0, "part+0x0D0");
_Static_assert(offsetof(z8_subject_part_t, det_w) == 0x0D4, "part+0x0D4");
_Static_assert(offsetof(z8_subject_part_t, det_frame_id) == 0x0DC, "part+0x0DC");
_Static_assert(offsetof(z8_subject_part_t, tracker_payload) == 0x0F0, "part+0x0F0");
_Static_assert(offsetof(z8_subject_part_t, trk_w) == 0x230, "part+0x230");
_Static_assert(offsetof(z8_subject_part_t, trk_cx) == 0x234, "part+0x234");
_Static_assert(offsetof(z8_subject_part_t, trk_frame_id) == 0x250, "part+0x250");
_Static_assert(offsetof(z8_subject_part_t, pred_cx) == 0x260, "part+0x260");
_Static_assert(offsetof(z8_subject_part_t, pred_w) == 0x264, "part+0x264");
_Static_assert(offsetof(z8_subject_part_t, size_src_mode) == 0x298, "part+0x298");
_Static_assert(offsetof(z8_subject_part_t, pos_src_mode) == 0x2A0, "part+0x2A0");
_Static_assert(offsetof(z8_subject_part_t, group_id) == 0x2AC, "part+0x2AC");
_Static_assert(offsetof(z8_subject_part_t, category_id) == 0x2B0, "part+0x2B0");
_Static_assert(offsetof(z8_subject_part_t, state) == 0x2C8, "part+0x2C8");
_Static_assert(offsetof(z8_subject_part_t, part_uid) == 0x2D4, "part+0x2D4");

/*
 * Per-Category Bank (stride = 0x4AC8 = 19,144 bytes).
 * 26 * 0x2E0 = 0x4AC0 bytes + 4-byte active_count + 4-byte padding.
 */
typedef struct z8_subject_cat_bank {
    z8_subject_part_t parts[Z8_MAX_PARTS_PER_CAT]; /* +0x0000..+0x4ABF (0x4AC0 B)        */
    uint32_t          active_count;                /* +0x4AC0: count of parts state == 2 */
    uint32_t          _pad4ac4;                    /* +0x4AC4                            */
} z8_subject_cat_bank_t;

_Static_assert(sizeof(z8_subject_cat_bank_t) == 0x4AC8, "z8_subject_cat_bank_t must be 0x4AC8 bytes");
_Static_assert(offsetof(z8_subject_cat_bank_t, active_count) == 0x4AC0, "bank+0x4AC0");

/*
 * Master Subject Database (*0x0A03BD4338, exact size 0x41F40 = 270,144 bytes,
 * verified directly by 0x40FED48C returning 0x41F40).
 */
typedef struct z8_subject_db {
    /* 0x0000..0x001F: Header (copied at 0x40FF7B3C..0x40FF7B64 & read by 0x410FA930) */
    uint8_t               detector_flags[5];          /* +0x0000..+0x0004: 5 detector active flags */
    uint8_t               _pad05[3];                  /* +0x0005..+0x0007                          */
    uint32_t              detector_frame_ids[5];      /* +0x0008..+0x001B: per-detector frame IDs  */
    uint32_t              _pad1c;                     /* +0x001C..+0x001F                          */

    /* 0x0020..0x083F: 26 Composite Subject Groups (26 * 0x50 = 0x820 B) */
    z8_subject_group_t    groups[Z8_MAX_GROUPS];      /* +0x0020..+0x083F                          */

    /* 0x0840..0x0847: Global Group Count & Frame ID */
    uint32_t              group_count;                /* +0x0840: active groups (state == 2)       */
    uint32_t              frame_id;                   /* +0x0844: current CV frame sequence ID     */

    /* 0x0848..0x41F37: 14 Category Banks (14 * 0x4AC8 = 0x416F0 B) */
    z8_subject_cat_bank_t banks[Z8_NUM_CATEGORIES];   /* +0x0848..+0x41F37                         */

    /* 0x41F38..0x41F3F: Last Update Timestamp */
    uint64_t              last_update_ts;             /* +0x41F38 (0x40FED2D0)                     */
} z8_subject_db_t;

_Static_assert(sizeof(z8_subject_db_t) == 0x41F40, "z8_subject_db_t must be 0x41F40 bytes");
_Static_assert(offsetof(z8_subject_db_t, groups) == 0x0020, "db+0x0020");
_Static_assert(offsetof(z8_subject_db_t, group_count) == 0x0840, "db+0x0840");
_Static_assert(offsetof(z8_subject_db_t, frame_id) == 0x0844, "db+0x0844");
_Static_assert(offsetof(z8_subject_db_t, banks) == 0x0848, "db+0x0848");
_Static_assert(offsetof(z8_subject_db_t, last_update_ts) == 0x41F38, "db+0x41F38");

/* ============================================================================
 * 6. Synchronous Selection Exchange (0x04160009 -> 0x40FF8174 Commit Chokepoint)
 * ============================================================================ */

/*
 * One ranked subject command written by SubjectSelectService into
 * Z8_DRAM_CV_SELECTION_LIST (0x0A03BD25D0 + 0x9B0 + 4 + i * 0x5C).
 * Validated and applied to SubjectDb by CvAlgorithmService 0x40FF8174.
 */
typedef struct z8_selection_entry {
    uint32_t action_mode;       /* +0x00: 0=skip, 1=add/create, 2=update existing group    */
    int32_t  group_id;          /* +0x04: target SubjectGroup.group_id (0..25)             */
    int16_t  rect_x;            /* +0x08: box X (scaled to frame_w at 0x410EF63C)          */
    int16_t  rect_y;            /* +0x0A: box Y (scaled to frame_h at 0x410EF6AC)          */
    int16_t  rect_w;            /* +0x0C: box W (0x410EF6B0)                               */
    int16_t  rect_h;            /* +0x0E: box H (0x410EF6B4)                               */
    uint8_t  _reserved10[0x20]; /* +0x10..+0x2F: extra tracking/scoring metadata           */
    int32_t  input_cat;         /* +0x30: category_id (0..13, checked < 0xE at 0x40FF8308) */
    uint32_t _reserved34;       /* +0x34                                                   */
    uint32_t selection_rank;    /* +0x38: 2=PRIMARY (max 1!), 1=SECONDARY (max 2!), 0=CAND */
    int32_t  selected_part_cat; /* +0x3C: preferred part cat (0..13) or -1 for auto-pick   */
    int32_t  suppress_cats[3];  /* +0x40..+0x4B: categories to clear/suppress (0x40FF8930) */
    uint8_t  suppress_count;    /* +0x4C: number of entries in suppress_cats               */
    uint8_t  _pad4d[3];         /* +0x4D..+0x4F                                            */
    uint32_t priority_flag;     /* +0x50: copied to SubjectGroup.priority_flag (+0x18)     */
    int32_t  resolved_group_id; /* +0x54: written back by 0x40FF84CC                       */
    uint8_t  extra_flags[4];    /* +0x58..+0x5B: +0x58 set to 1 if matched at 0x410EF924   */
} z8_selection_entry_t;

_Static_assert(sizeof(z8_selection_entry_t) == 0x5C, "z8_selection_entry_t must be 0x5C bytes");
_Static_assert(offsetof(z8_selection_entry_t, group_id) == 0x04, "entry+0x04 (list+0x08)");
_Static_assert(offsetof(z8_selection_entry_t, input_cat) == 0x30, "entry+0x30 (list+0x34)");
_Static_assert(offsetof(z8_selection_entry_t, selection_rank) == 0x38, "entry+0x38 (list+0x3C)");
_Static_assert(offsetof(z8_selection_entry_t, selected_part_cat) == 0x3C, "entry+0x3C (list+0x40)");
_Static_assert(offsetof(z8_selection_entry_t, priority_flag) == 0x50, "entry+0x50 (list+0x54)");
_Static_assert(offsetof(z8_selection_entry_t, resolved_group_id) == 0x54, "entry+0x54 (list+0x58)");

/*
 * SelectionList buffer at Z8_DRAM_CV_SELECTION_LIST (0x0A03BD25D0 + 0x9B0, size 0xB84 B).
 * NOTE: 0x40FF81DC enforces:
 *   - 1 <= count <= 32 (else status = -6)
 *   - count(selection_rank == 2) <= 1 (else status = -7)
 *   - count(selection_rank == 1) <= 2 (else status = -8)
 */
typedef struct z8_selection_list {
    int32_t              count;                              /* +0x000: 0..32 entries  */
    z8_selection_entry_t entries[Z8_MAX_SELECTION_ENTRIES];  /* +0x004..+0xB83         */
} z8_selection_list_t;

_Static_assert(sizeof(z8_selection_list_t) == 0xB84, "z8_selection_list_t must be 0xB84 bytes");

/*
 * Stack context passed in X0 to 0x40FF8174 (CvAlgorithmService::commitSubjectSelection)
 * at Z8_HOOK_SITE_A1_VA (0x40FEAEC0). Exact size 0x48 bytes (cleared at 0x40FEAE54).
 */
typedef struct z8_commit_ctx {
    uint32_t              frame_id;           /* +0x00: current CV frame ID                  */
    uint32_t              _pad04;             /* +0x04                                       */
    uint64_t              timestamp;          /* +0x08: frame timestamp                      */
    z8_subject_group_t   *prev_primary;       /* +0x10: previous frame rank==2 group         */
    z8_subject_group_t   *prev_secondary[2];  /* +0x18..+0x27: previous frame rank==1 groups */
    z8_subject_db_t      *db;                 /* +0x28: *0x0A03BD4338                        */
    z8_subject_cat_bank_t *banks;             /* +0x30: *0x0A03BD4338 + 0x848                */
    z8_selection_list_t  *selection_list;     /* +0x38: 0x0A03BD25D0 + 0x9B0                 */
    int32_t               status;             /* +0x40: 0=OK, -1..-8=validation error        */
    uint32_t              _pad44;             /* +0x44                                       */
} z8_commit_ctx_t;

_Static_assert(sizeof(z8_commit_ctx_t) == 0x48, "z8_commit_ctx_t must be 0x48 bytes");

/* ============================================================================
 * 7. SubjectSelectService -> AfService Output Packet (0x04150002, 0x1D28 B)
 *    Packed by 0x410FA878 / 0x410FAB74 / 0x410FDBD0
 * ============================================================================ */

typedef struct z8_af_subject_part {
    uint32_t detect_status;    /* +0x00: 0..8 (8 = absent/zeroed by 0x410FDBF0) */
    int16_t  cx;               /* +0x04: clamped center X (pixel space)         */
    int16_t  cy;               /* +0x06: clamped center Y (pixel space)         */
    int16_t  w;                /* +0x08: clamped width                          */
    int16_t  h;                /* +0x0A: clamped height                         */
    int32_t  conf;             /* +0x0C: confidence / angle                     */
    uint32_t _zero[5];         /* +0x10..+0x23: zeroed by 0x410FDC20..0x410FDC28*/
} z8_af_subject_part_t;

_Static_assert(sizeof(z8_af_subject_part_t) == 0x24, "z8_af_subject_part_t must be 0x24 bytes");

/* Packed per subject by 0x410FAB74 (stride = 0xE8 = 232 bytes) */
typedef struct z8_af_subject_entry {
    int32_t              group_id;      /* +0x00: SubjectGroup.group_id                      */
    uint32_t             priority_inv;  /* +0x04: 2 - selection_rank (0=PRIMARY,1=SEC,2=CAND)*/
    uint32_t             subject_type;  /* +0x08: species/family code from 0x410FAC20        */
    uint32_t             aux_code;      /* +0x0C: from 0x410FAC20                            */
    z8_af_subject_part_t face;          /* +0x10: part slot 3 (Face / AnimalH / Vehicle)     */
    z8_af_subject_part_t head;          /* +0x34: part slot 4 (Head / AnimalE / VehicleSub)  */
    z8_af_subject_part_t eye_left;      /* +0x58: part slot 1 (Left Eye / Cockpit)           */
    z8_af_subject_part_t eye_right;     /* +0x7C: part slot 2 (Right Eye)                    */
    z8_af_subject_part_t body_alt;      /* +0xA0: part slot 6 (Upper Body / Unknown)         */
    z8_af_subject_part_t body;          /* +0xC4: part slot 5 (Body / RiderHelmet)           */
} z8_af_subject_entry_t;

_Static_assert(sizeof(z8_af_subject_entry_t) == 0xE8, "z8_af_subject_entry_t must be 0xE8 bytes");

typedef struct z8_af_subject_packet {
    uint32_t              frame_id;          /* +0x0000: SubjectDb.frame_id               */
    uint32_t              _pad04;            /* +0x0004                                   */
    uint64_t              timestamp;         /* +0x0008                                   */
    uint8_t               db_flags[3];       /* +0x0010..+0x0012: db->detector_flags[0,2,3]*/
    uint8_t               _pad13;            /* +0x0013                                   */
    uint32_t              status_flags;      /* +0x0014: from [0x0A04842B00 + 0x8BA0]     */
    uint32_t              entry_count;       /* +0x0018: number of valid entries (0..32)  */
    z8_af_subject_entry_t entries[32];       /* +0x001C..+0x1D1B: primary is entries[0]!  */
    uint8_t               flag_848;          /* +0x1D1C                                   */
    uint8_t               flag_849;          /* +0x1D1D                                   */
    uint8_t               flag_1dfc;         /* +0x1D1E                                   */
    uint8_t               _pad1d1f;          /* +0x1D1F                                   */
    /* Nikon SS_FRAME_RECT copied by 0x410FA8B0 and consumed by 0x4103D154 -> 0x0A03EE3D70
     * (+0x1D20 byte = frame_rect_valid, +0x1D24/+0x1D26 = 384x256 frame_w/h): DO NOT MUTATE! */
    int16_t               roi_x;             /* +0x1D20: SS_FRAME_RECT valid/x (READ-ONLY) */
    int16_t               roi_y;             /* +0x1D22: SS_FRAME_RECT y       (READ-ONLY) */
    int16_t               roi_w;             /* +0x1D24: SS_FRAME_RECT frame_w (READ-ONLY) */
    int16_t               roi_h;             /* +0x1D26: SS_FRAME_RECT frame_h (READ-ONLY) */
} z8_af_subject_packet_t;

_Static_assert(sizeof(z8_af_subject_packet_t) == 0x1D28, "z8_af_subject_packet_t must be 0x1D28 bytes");

/* ============================================================================
 * 8. Inline Geometry Helpers (Exact Firmware Semantics)
 * ============================================================================ */

/*
 * Resolve active center-based (cx, cy, w, h) from a SubjectPart record.
 * Exact C equivalent of 0x40FECD7C (Z8_FN_GET_PART_RECT).
 */
static inline z8_rect16_t z8_part_get_rect(const z8_subject_part_t *p) {
    z8_rect16_t r;
    if (p->pos_src_mode == Z8_COORD_SRC_DETECTED) {
        r.x = p->det_cx;
        r.y = p->det_cy;
    } else if (p->pos_src_mode == Z8_COORD_SRC_PREDICTED) {
        r.x = p->pred_cx;
        r.y = p->pred_cy;
    } else {
        r.x = p->trk_cx;
        r.y = p->trk_cy;
    }

    if (p->size_src_mode == Z8_COORD_SRC_DETECTED) {
        r.w = p->det_w;
        r.h = p->det_h;
    } else if (p->size_src_mode == Z8_COORD_SRC_PREDICTED) {
        r.w = p->pred_w;
        r.h = p->pred_h;
    } else {
        r.w = p->trk_w;
        r.h = p->trk_h;
    }
    return r;
}

/*
 * Map a SubjectPart center-based rect (in CV frame_w x frame_h space) to
 * top-left bounding box (x0, y0, x1, y1) in LiveView Layer 0 NV12 pixel space
 * (e.g. lv_w=1024, lv_h=682 for LCD or lv_w=1280, lv_h=852 for EVF).
 *
 * NOTE: For 16:9 video modes (where LiveView is vertically cropped from 3:2),
 * adjust y by the active crop window (see SUBJECT_SELECT_SPEC.md Section 5).
 */
static inline void z8_part_to_lv_bbox(
    const z8_subject_part_t *p,
    int32_t cv_frame_w,
    int32_t cv_frame_h,
    int32_t lv_w,
    int32_t lv_h,
    int32_t *out_x0,
    int32_t *out_y0,
    int32_t *out_x1,
    int32_t *out_y1
) {
    z8_rect16_t r = z8_part_get_rect(p);
    int32_t left = (int32_t)r.x - ((int32_t)r.w / 2);
    int32_t top  = (int32_t)r.y - ((int32_t)r.h / 2);
    int32_t x0 = (cv_frame_w > 0) ? (left * lv_w) / cv_frame_w : 0;
    int32_t y0 = (cv_frame_h > 0) ? (top * lv_h) / cv_frame_h : 0;
    int32_t x1 = (cv_frame_w > 0) ? ((left + (int32_t)r.w) * lv_w) / cv_frame_w : 0;
    int32_t y1 = (cv_frame_h > 0) ? ((top + (int32_t)r.h) * lv_h) / cv_frame_h : 0;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > lv_w) x1 = lv_w;
    if (y1 > lv_h) y1 = lv_h;

    *out_x0 = x0;
    *out_y0 = y0;
    *out_x1 = x1;
    *out_y1 = y1;
}

#ifdef __cplusplus
}
#endif

#endif /* Z8_SUBJECT_SELECT_ABI_H */
