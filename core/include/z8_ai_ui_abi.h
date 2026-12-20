/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / Pure-EL1)
 * Unified AI/Face Menu UI, Native Plane 3 Blue Focus Box, Photo LiveView Hotkey
 * (default OFF; opt-in Fn2/Fn3), On-Camera Direct Face Enrollment & Dual-Slot Config ABI.
 *
 * Lives in boot-cleared DRAM at Z8_AI_UI_STATE_VA = 0x0A1171BA00 (exact 512 B).
 * Strictly zero writable .data/.bss in ROM, pure integer, natural alignment.
 */
#ifndef Z8_AI_UI_ABI_H
#define Z8_AI_UI_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_AI_UI_STATE_VA          0x0A1171BA00ULL /* Exact 512 B (0xA1171BA00..0xA1171BBFF) */
#define Z8_AI_UI_STATE_MAGIC       0x3155415Au     /* 'ZAU1' */
#define Z8_AI_UI_STATE_VERSION     1u

/* ============================================================================
 * 1. Face Priority UI Controls & Photo Hotkey (Default OFF!)
 * ============================================================================ */

/* Recognition sensitivity presets (r105 calibrated for FACENP_V2 + A1a consensus) */
#define Z8_FP_SENS_LOOSE           0u /* thresh=0.40 (13107), margin=0.06 (1966) */
#define Z8_FP_SENS_STANDARD        1u /* thresh=0.46 (15073), margin=0.08 (2621) - DEFAULT */
#define Z8_FP_SENS_STRICT          2u /* thresh=0.54 (17695), margin=0.10 (3277) */
#define Z8_FP_SENS_COUNT           3u

/* Multi-VIP tie-break policy when >= 2 registered VIPs appear in frame simultaneously */
#define Z8_FP_VIP_POLICY_ORDER     0u /* List order = priority (#1 beats #2..#8) - DEFAULT */
#define Z8_FP_VIP_POLICY_BEST      1u /* Highest confidence / primary similarity wins */
#define Z8_FP_VIP_POLICY_COUNT     2u

/* Photo LiveView quick hotkey (short press = toggle Face Priority; long press >= 600ms = enroll) */
#define Z8_FP_HOTKEY_OFF           0u /* DEFAULT OFF — zero interception until user selects Fn2/Fn3! */
#define Z8_FP_HOTKEY_FN2           1u /* decoded_words[2] & 0x00004000 */
#define Z8_FP_HOTKEY_FN3           2u /* decoded_words[2] & 0x00002000 */
#define Z8_FP_HOTKEY_COUNT         3u

#define Z8_FP_HOTKEY_LONG_US       UINT64_C(600000)  /* 600 ms long-press threshold */
#define Z8_FP_TOAST_DURATION_US    UINT64_C(1800000) /* 1.8 s OSD status pill       */

/* Dual-backend pose_tags[] bit tagging inside Z8FacePersonV2.pose_tags[0..7] */
#define Z8_FACE_TAG_BACKEND_MASK   0xC0u
#define Z8_FACE_TAG_BACKEND_LEGACY 0x00u /* Legacy 64-D Z8FaceNet / external import */
#define Z8_FACE_TAG_BACKEND_FACENP 0x40u /* FACENP_V2 (Core 2 / CPU1 128-D)         */
#define Z8_FACE_TAG_BACKEND_A1A    0x80u /* FACEMDL_A1A (ARM NEON 128-D)            */
#define Z8_FACE_TAG_ADAPTIVE       0x20u /* Auto-learned shadow adaptive bank tag   */
#define Z8_FACE_TAG_FRONTAL_BIT    0x10u /* Bit 4: frontal anchor template (core slots 0..3) */
#define Z8_FACE_TAG_POSE_MASK      0x1Fu /* Lower 5 bits = Z8_FACE_POSE_* (0..7)    */

/* ============================================================================
 * 2. AI AF Optimization Scene Presets
 * ============================================================================ */

#define Z8_AF_PRESET_BIRD          0u /* Wildlife/Bird: AnimalFirst + full P1-P4 + B1 + Wave2 */
#define Z8_AF_PRESET_PORTRAIT      1u /* Portrait/Event: PeopleFirst + EyeStab + gentle B1    */
#define Z8_AF_PRESET_SPORTS        2u /* Sports/Action: Foreground + fast pan/coast + B1      */
#define Z8_AF_PRESET_VEHICLE       3u /* Motorsport/Air: VehicleFirst + fast pan/coast + B1   */
#define Z8_AF_PRESET_CUSTOM        4u /* Custom CFG (preserves card SUBJPOL.CFG tuning)       */
#define Z8_AF_PRESET_COUNT         5u

/* Core 2 Slot 36 HD Sub-NPU menu modes (persisted in AFOPT0/1.CFG +0x1D) */
#define Z8_AF_C2_OFF               0u /* Off (stock Slot 31/32 only; Slot 29 lossless restore) */
#define Z8_AF_C2_AUTO              1u /* Auto (Photo: Auto480 + BirdC2 + FaceC2; Video: Off)   */
#define Z8_AF_C2_BIRDS             2u /* Birds only (Photo Birds -> BIRD_C2 + Track 1/2/4)     */
#define Z8_AF_C2_PEOPLE            3u /* People only (Photo People -> FACE_C2 + BODYNP)        */
#define Z8_AF_C2_AUTO480           4u /* Auto HD 480 only (Photo Auto -> M1U480 30 Hz)         */
#define Z8_AF_C2_COUNT             5u

/* Bird IPU0 main detector menu modes (persisted in AFOPT0/1.CFG +0x1E) */
#define Z8_AF_BIRD_MDL_BALANCED    0u /* Balanced solo V4 (\FWEXT\PCNNP744.BIN)                */
#define Z8_AF_BIRD_MDL_RADAR       1u /* High-Recall Radar (\FWEXT\PCNNP74R.BIN, auto BirdsC2) */
#define Z8_AF_BIRD_MDL_COUNT       2u

/* r137: AFOPT v1 stores strategy in the unused top two B1 mask bits.
 * Legacy low masks select Standard. Keep feature defaults independent. */
#define Z8_AF_STRATEGY_SHIFT       30u
#define Z8_AF_STRATEGY_MASK        (3u << Z8_AF_STRATEGY_SHIFT)
#define Z8_AF_B1_CONFIG_MASK       (Z8_B1_FEAT_ALL | Z8_AF_STRATEGY_MASK)
#define Z8_AF_DEPTH_VETO           (1u << 29) /* UI only, never sent to B1 */
#define Z8_AF_UI_MASK              (Z8_AF_B1_CONFIG_MASK | Z8_AF_DEPTH_VETO)
#define Z8_AF_DEPTH_PAIR           (Z8_B1_FEAT_PART_TIGHTEN | Z8_B1_FEAT_DEPTH_SHRINK)
/* The portrait default omits depth. A manual Off survives style changes.
 * A scene change reloads its defaults. Leave custom and partial masks alone. */
#define Z8_AF_EFFECTIVE_B1(p,m) (((m) & Z8_AF_B1_CONFIG_MASK) | \
    (((p)==Z8_AF_PRESET_PORTRAIT && ((m)&(1u<<30)) && ((m)&Z8_B1_FEAT_ALL) && \
      !((m)&(Z8_AF_DEPTH_VETO | Z8_AF_DEPTH_PAIR))) ? Z8_AF_DEPTH_PAIR : 0u))

/* ============================================================================
 * 3. On-Camera Face Enrollment State Machine & HUD Codes
 * ============================================================================ */

#define Z8_ENROLL_IDLE             0u
#define Z8_ENROLL_ARMED            1u /* LiveView framing active: waiting for OK/Sub-C snap */
#define Z8_ENROLL_CAPTURING        2u /* Sampling up to 5 frames to select sharpest crop    */
#define Z8_ENROLL_EXTRACTING       3u /* Running Land5 + FACENP_V2 + A1a dual extraction    */
#define Z8_ENROLL_SAVING           4u /* Waiting for CPU2 atomic chunked FACEGAL2.BIN write */
#define Z8_ENROLL_SUCCESS          5u /* Brief confirmation -> auto IDLE + REID ON          */
#define Z8_ENROLL_DUP_WARN         6u /* Similar to existing person: OK=merge, MENU=cancel  */
#define Z8_ENROLL_ERROR            7u /* Brief error feedback -> returns to ARMED/IDLE      */

#define Z8_ENROLL_FACE_NONE        0u /* No face detected in LiveView */
#define Z8_ENROLL_FACE_SMALL       1u /* Face box too small (< 24 px) */
#define Z8_ENROLL_FACE_MULTI       2u /* Multiple faces -> frames primary/largest */
#define Z8_ENROLL_FACE_READY       3u /* Single clear sharp face locked -> Blue box! */

#define Z8_ENROLL_ERR_OK           0u
#define Z8_ENROLL_ERR_NO_MODEL     1u /* No Re-ID model on card */
#define Z8_ENROLL_ERR_NO_FACE      2u /* No usable face captured */
#define Z8_ENROLL_ERR_TOO_SMALL    3u /* Face too small (< min_face_px) */
#define Z8_ENROLL_ERR_FULL         4u /* All 8 UI slots full */
#define Z8_ENROLL_ERR_SAVE         5u /* Card write / verify failed */
#define Z8_ENROLL_ERR_EXTRACT      6u /* Embedding extraction failed */
#define Z8_ENROLL_ERR_VIDEO_MODE   7u /* Must switch to photo mode */
#define Z8_ENROLL_ERR_POSE         8u /* Burst/eval rejected: head pose mismatch / wrong dir */
#define Z8_ENROLL_ERR_BLUR         9u /* Burst/eval rejected: blurry / motion */
#define Z8_ENROLL_ERR_OCCLUDED     10u /* Burst/eval rejected: face/eyes occluded */
#define Z8_ENROLL_ERR_ID_MISMATCH  11u /* Burst/extract rejected: different person vs frontal */

/* Multi-person enroll target matching method telemetry (stored in dbg_match_method) */
#define Z8_ENROLL_MATCH_NONE           0u
#define Z8_ENROLL_MATCH_MANUAL_LR      1u /* User manually selected via Multi-Selector L/R */
#define Z8_ENROLL_MATCH_AF_GID         2u /* Exact Nikon ss_selected_gid match */
#define Z8_ENROLL_MATCH_HEAD_FACE_IOU  3u /* Spatial overlap between Nikon HeadInd/AF box & FaceInd */
#define Z8_ENROLL_MATCH_LOCKED_GID     4u /* Session/burst locked group_id continuity */
#define Z8_ENROLL_MATCH_LOCKED_SPATIAL 5u /* Re-associated by spatial proximity / Step-0 Re-ID */
#define Z8_ENROLL_MATCH_SOLO_LARGEST   6u /* Unambiguous single / dominant face fallback */

#define Z8_ENROLL_MAX_UI_PERSONS   8u /* Menu manages up to 8 VIPs (list order = priority!) */
#define Z8_ENROLL_MAX_ANGLES       4u /* 4 dual-backend pose slots per person (0..3 FN, 4..7 A1a) */
#define Z8_ENROLL_BURST_FRAMES     5u /* Pick sharpest crop out of up to 5 frames */

/* Pending gallery mutation ops from GUI -> CPU1/CPU2 worker */
#define Z8_GAL_OP_NONE             0u
#define Z8_GAL_OP_TOGGLE_ENABLE    1u /* arg = slot 0..7 */
#define Z8_GAL_OP_MOVE_UP          2u /* arg = slot 1..7 -> swap with slot-1 */
#define Z8_GAL_OP_MOVE_DOWN        3u /* arg = slot 0..6 -> swap with slot+1 */
#define Z8_GAL_OP_PIN_TOP          4u /* arg = slot 1..7 -> move to slot 0 (#1 priority) */
#define Z8_GAL_OP_DELETE           5u /* arg = slot 0..7 -> delete & compact list */
#define Z8_GAL_OP_RESET_ADAPTIVE   6u /* arg = slot 0..7 -> wipe auto-learned shadow bank */
#define Z8_GAL_OP_DEL_SAMPLE       7u /* arg = (person_slot << 4) | sample_slot (0..7) */

/* Enrollment capture trigger mode (menu Row 10: 手动OK/快门 / 合焦自动) */
#define Z8_ENROLL_TRIG_MANUAL      0u /* 手动OK/快门 (DEFAULT): 半按合焦后按OK或全按快门确认 */
#define Z8_ENROLL_TRIG_AF_AUTO     1u /* 保留旧枚举值，稳定后需 OK 或快门确认 */
#define Z8_ENROLL_TRIG_COUNT       2u

/* Z8AiUiState.enroll_reserved[] indices (keeps sizeof(Z8AiUiState) == 512 B exact!) */
#define Z8_AI_UI_RES_SEEN_LV        0u
#define Z8_AI_UI_RES_AUTO_LEARN_ON  1u /* 1 = Online anchor-verified auto-learning ON (default 0) */
#define Z8_AI_UI_RES_LEARN_UPDATES  2u /* Cumulative auto-learned samples accepted */
#define Z8_AI_UI_RES_A1A_VETOES     3u /* Cumulative borderline FACENP hits vetoed by A1a */
#define Z8_AI_UI_RES_R124_FEAT_MASK 4u /* r124 (+0x0F8, VA 0x0A1171BAF8): runtime USB ablation toggle!
                                        *   0 (bit31==0) = ALL r124 features ON (default!).
                                        *   Set Z8_ENROLL_R124_FEAT_VALID | mask to toggle individually. */

/* r124 Runtime USB Feature Toggle Bits (in enroll_reserved[Z8_AI_UI_RES_R124_FEAT_MASK]) */
#define Z8_ENROLL_R124_FEAT_EYE_AXIS    (1u << 0) /* Eye-axis projected yaw/pitch (90° portrait + >25° roll) */
#define Z8_ENROLL_R124_FEAT_EITHER_SIDE (1u << 1) /* Order-independent Step 2/3 + WRONG_DIR cue */
#define Z8_ENROLL_R124_FEAT_BASE_REL    (1u << 2) /* Frontal-baseline-relative yaw/pitch */
#define Z8_ENROLL_R124_FEAT_96PX_POSE   (1u << 3) /* 96px live pose crop resolution */
#define Z8_ENROLL_R124_FEAT_MULTI_LOCK  (1u << 4) /* Multi-person priority + burst lock + 26-group collector */
#define Z8_ENROLL_R124_FEAT_SIDE_RELAX  (1u << 5) /* Relaxed side-profile occlusion/mouth/ID check */
#define Z8_ENROLL_R124_FEAT_ATOM_MBOX   (1u << 6) /* Zero-LL/SC single-writer atomic button mailbox */
#define Z8_ENROLL_R124_FEAT_TRUE_PITCH  (1u << 7) /* 4-step true vertical pitch look-up check */
#define Z8_ENROLL_R124_FEAT_ALL         0x00FFu
#define Z8_ENROLL_R124_FEAT_VALID       UINT32_C(0x80000000)

static inline int z8_enroll_r124_feat_bit_on(uint32_t raw_mask, uint32_t bit) {
    if ((raw_mask & Z8_ENROLL_R124_FEAT_VALID) == 0u) return 1; /* 0-init => all r124 features ON! */
    return ((raw_mask & bit) != 0u) ? 1 : 0;
}

/* r110/r124 Z8AiUiState.af_reserved[] indices (+0x05C..+0x07F, keeps sizeof == 512 B exact!) */
#define Z8_AI_AF_RES_LV_AF_HELD      0u /* +0x05C: 1 while S1/AF-ON/V-AF is held in Photo LV */
#define Z8_AI_AF_RES_LV_AF_SINCE_MS  1u /* +0x060: monotonic ms when S1/AF-ON started */
#define Z8_AI_AF_RES_LV_AF_REL_MS    2u /* +0x064: monotonic ms when >=250ms S1/AF-ON released */
#define Z8_AI_AF_RES_MANUAL_LEASE_MS 3u /* +0x068: monotonic ms deadline for user L/R switch (6.0 s) */
#define Z8_AI_AF_RES_LV_LR_PREV      4u /* +0x06C: edge detector for Multi-Selector Left/Right */
#define Z8_AI_AF_RES_ENROLL_DBG0     5u /* +0x070 (VA 0x0A1171BA70): [15:0]=s16 dbg_yaw_q8, [31:16]=s16 dbg_pitch_q8 */
#define Z8_AI_AF_RES_ENROLL_DBG1     6u /* +0x074 (VA 0x0A1171BA74): [15:0]=s16 dbg_mouth_q8, [23:16]=u8 dbg_flip_err, [31:24]=u8 dbg_reject_reason */
#define Z8_AI_AF_RES_ENROLL_DBG2     7u /* +0x078 (VA 0x0A1171BA78): [7:0]=s8 dbg_af_sel_gid, [15:8]=s8 dbg_locked_gid, [23:16]=u8 dbg_match_method, [31:24]=u8 dbg_flags */
#define Z8_AI_AF_RES_ENROLL_TARGET   8u /* +0x07C (VA 0x0A1171BA7C): [7:0]=s8 locked_gid, [15:8]=s8 matched_ss_gid, [23:16]=u8 tgt_flags, [31:24]=u8 pub_seq */
#define Z8_FP_MANUAL_LEASE_MS        6000u
#define Z8_FP_MANUAL_HOLD_EXT_MS     2500u

/* Z8_AI_AF_RES_ENROLL_DBG2 [31:24] dbg_flags bit definitions */
#define Z8_ENROLL_DBG_FLAG_AF_LR_CAP   (1u << 0) /* 1 = Auto/Wide AF (L/R switches faces), 0 = Single/Dyn */
#define Z8_ENROLL_DBG_FLAG_MANUAL_LR   (1u << 1) /* 1 = user explicitly selected target via L/R */
#define Z8_ENROLL_DBG_FLAG_PORTRAIT_90 (1u << 2) /* 1 = |ey| > |ex| (portrait / >45 deg roll) */
#define Z8_ENROLL_DBG_FLAG_HAS_BASE    (1u << 3) /* 1 = Step 0 frontal baseline active */
#define Z8_ENROLL_DBG_CAND_SHIFT       4u        /* [7:4] = min(cand_count, 15) */

/* Z8_AI_AF_RES_ENROLL_TARGET [23:16] target_flags bit definitions (CPU1 worker -> CPU0 Plane 3 Blue Box) */
#define Z8_ENROLL_TGT_READY_BLUE       (1u << 0) /* 1 = locked enroll target is pose+AF ready (blue) */
#define Z8_ENROLL_TGT_AF_ALIGNED       (1u << 1) /* 1 = Nikon primary AF box matches locked target (gid or Head/Face overlap) */
#define Z8_ENROLL_TGT_LOCKED           (1u << 2) /* 1 = enroll session has locked onto locked_gid */
#define Z8_ENROLL_TGT_NO_LR_AF         (1u << 3) /* 1 = Single-Point/Pinpoint/Dynamic AF (L/R cannot switch faces) */

/* Zero-LL/SC inline packers/unpackers for Z8AiUiState enroll debug telemetry & target alignment */
static inline uint32_t z8_ai_pack_enroll_dbg0(int16_t yaw_q8, int16_t pitch_q8) {
    return ((uint32_t)(uint16_t)yaw_q8) | (((uint32_t)(uint16_t)pitch_q8) << 16u);
}
static inline uint32_t z8_ai_pack_enroll_dbg1(int16_t mouth_q8, uint8_t flip_err, uint8_t reject_reason) {
    return ((uint32_t)(uint16_t)mouth_q8) |
           (((uint32_t)flip_err) << 16u) |
           (((uint32_t)reject_reason) << 24u);
}
static inline uint32_t z8_ai_pack_enroll_dbg2(int8_t af_sel_gid, int8_t locked_gid,
                                              uint8_t match_method, uint8_t dbg_flags) {
    return ((uint32_t)(uint8_t)af_sel_gid) |
           (((uint32_t)(uint8_t)locked_gid) << 8u) |
           (((uint32_t)match_method) << 16u) |
           (((uint32_t)dbg_flags) << 24u);
}
static inline uint32_t z8_ai_pack_enroll_target(int8_t locked_gid, int8_t matched_ss_gid,
                                                uint8_t tgt_flags, uint8_t pub_seq) {
    return ((uint32_t)(uint8_t)locked_gid) |
           (((uint32_t)(uint8_t)matched_ss_gid) << 8u) |
           (((uint32_t)tgt_flags) << 16u) |
           (((uint32_t)pub_seq) << 24u);
}
static inline int8_t z8_ai_enroll_target_gid(uint32_t packed) {
    return (int8_t)(packed & 0xFFu);
}
static inline int8_t z8_ai_enroll_target_matched_ss_gid(uint32_t packed) {
    return (int8_t)((packed >> 8u) & 0xFFu);
}
static inline uint8_t z8_ai_enroll_target_flags(uint32_t packed) {
    return (uint8_t)((packed >> 16u) & 0xFFu);
}

/* LiveView HUD status badge / panel codes (rendered in live_ui.c) */
#define Z8_AI_HUD_FP_ICON_SIZE     60u                  /* 60x60 RGBA8 Nikon-native Face Priority icon */
#define Z8_AI_HUD_ENROLL_CARD_BIT  UINT32_C(0x20000000) /* Bit 29: 384x96 Chinese enrollment card */
#define Z8_AI_HUD_INSPECTOR_BIT    UINT32_C(0x10000000) /* Bit 28: 600x380 Sample Inspector Wall  */
#define Z8_AI_HUD_NONE             0u
#define Z8_AI_HUD_FP_ON            1u /* "FACE VIP: ON"            */
#define Z8_AI_HUD_FP_OFF           2u /* "FACE VIP: OFF"           */
#define Z8_AI_HUD_ENROLL_AIM       3u /* "REG P# [a/4] AIM FACE"   */
#define Z8_AI_HUD_ENROLL_READY     4u /* "REG P# [a/4] OK:SNAP"    */
#define Z8_AI_HUD_ENROLL_BUSY      5u /* "REG P# CAPTURING..."     */
#define Z8_AI_HUD_ENROLL_DUP       6u /* "MATCH P#? OK:ADD MENU:X" */
#define Z8_AI_HUD_ENROLL_SAVED     7u /* "REG P# SAVED! (BLUE)"    */
#define Z8_AI_HUD_ENROLL_ERR       8u /* "REG ERR: NO MODEL/FACE"  */

/* Active loaded AI model bitmask */
#define Z8_AI_MDL_R3               (1u << 0)
#define Z8_AI_MDL_A1A              (1u << 1)
#define Z8_AI_MDL_LAND5            (1u << 2)
#define Z8_AI_MDL_FACENP_V2        (1u << 3)
#define Z8_AI_MDL_BIRDNP           (1u << 4)

/* ============================================================================
 * 4. Compact Lock-Free Person Summary (28 B x 8 = 224 B inside Z8AiUiState)
 * ============================================================================ */

typedef struct z8_ai_person_summary {
    uint8_t  enabled;         /* +0x00: 1 = active */
    uint8_t  priority_rank;   /* +0x01: 0 = #1 highest priority */
    uint8_t  template_count;  /* +0x02: total templates (0..8) */
    uint8_t  angle_count;     /* +0x03: distinct pose angles (1..4) */
    uint8_t  facenp_cnt;      /* +0x04: FACENP_V2 templates (0..4) */
    uint8_t  a1a_cnt;         /* +0x05: A1a templates (0..4) */
    uint8_t  legacy_cnt;      /* +0x06: legacy/r3 templates (0..8) */
    uint8_t  valid;           /* +0x07: 1 = slot occupied */
    char     label[16];       /* +0x08..+0x17: ASCII name (e.g. "VIP 1") */
    uint32_t flags;           /* +0x18..+0x1B: reserved */
} Z8AiPersonSummary;

_Static_assert(sizeof(Z8AiPersonSummary) == 28u, "Z8AiPersonSummary must be 28 B");

/* ============================================================================
 * 5. Master Shared AI UI / Blue Box / Enrollment State (Exact 512 B @ 0xA1171BA00)
 * ============================================================================ */

typedef struct z8_ai_ui_state {
    /* 0x000..0x03F (64 B): Identity, Face Priority Settings & Blue Box Live Signal */
    uint32_t magic;                  /* +0x000: 'ZAU1' (0x3155415A)                   */
    uint32_t version;                /* +0x004: 1                                     */
    uint32_t fp_blue_box_on;         /* +0x008: 1 = Sky-Blue box for VIP (default 1)  */
    uint32_t fp_sensitivity;         /* +0x00C: Z8_FP_SENS_* (default 1 = Standard)   */
    uint32_t fp_multi_vip_policy;    /* +0x010: Z8_FP_VIP_POLICY_* (default 0 = Order)*/
    uint32_t fp_hotkey_btn;          /* +0x014: Z8_FP_HOTKEY_* (DEFAULT 0 = OFF!)     */
    uint32_t fp_active_vip_blue;     /* +0x018: LIVE 1 = Plane 3 turns yellow->blue!  */
    int32_t  fp_active_vip_person;   /* +0x01C: 0..15 matched VIP index, or -1        */
    int32_t  fp_active_vip_gid;      /* +0x020: matched SubjectGroup.group_id, or -1  */
    uint32_t fp_active_vip_rank;     /* +0x024: priority_rank (0..15, 255=none)       */
    uint32_t fp_blue_recolor_frames; /* +0x028: Plane 3 frames recolored sky-blue     */
    uint32_t fp_blue_clut_hits;      /* +0x02C: Plane 3 CLUT hook calls               */
    uint32_t fp_hotkey_toggles;      /* +0x030: Photo hotkey short-press count        */
    uint32_t fp_hotkey_enrolls;      /* +0x034: Photo hotkey long-press count         */
    uint32_t fp_gallery_dirty_gen;   /* +0x038: bumped on in-memory gallery mutation  */
    uint32_t fp_gallery_saved_gen;   /* +0x03C: synced by CPU2 after atomic DMA save  */

    /* 0x040..0x07F (64 B): AI AF Optimization UI Settings */
    uint32_t af_master_on;           /* +0x040: 0 = Off (stock), 1 = Active           */
    uint32_t af_preset;              /* +0x044: Z8_AF_PRESET_* (0..4)                 */
    uint32_t af_pol_feat_mask;       /* +0x048: SubjectPolicy v2 feature_mask         */
    uint32_t af_b1_feat_mask;        /* +0x04C: Hook B1 feature_mask                  */
    uint32_t af_wave2_on;            /* +0x050: 1 = Wave 2 BIRDNP/FACENP_V2 mbox on   */
    uint32_t af_cfg_override_active; /* +0x054: 1 = card SUBJPOL.CFG custom active    */
    uint32_t af_b1_enabled;          /* +0x058: mirror of Z8AfB1State.enabled         */
    uint32_t af_reserved[9];         /* +0x05C..+0x07F                                */

    /* 0x080..0x0FF (128 B): On-Camera Direct Face Enrollment FSM & Hotkey Timing */
    uint32_t enroll_state;           /* +0x080: Z8_ENROLL_*                           */
    int32_t  enroll_target_person;   /* +0x084: 0..7 or -1 = auto next free slot      */
    uint32_t enroll_pose_idx;        /* +0x088: 0..3 current pose slot                */
    uint32_t enroll_angles_done;     /* +0x08C: 0..4 angles saved this session        */
    uint32_t enroll_capture_req;     /* +0x090: set 1 by OK/Sub-C key press           */
    uint32_t enroll_cancel_req;      /* +0x094: set 1 by MENU/DISP key press          */
    uint32_t enroll_finish_req;      /* +0x098: set 1 to finish & save after >=1 snap */
    uint32_t enroll_face_ready;      /* +0x09C: Z8_ENROLL_FACE_* (3 = blue lock!)     */
    uint32_t enroll_best_sharpness;  /* +0x0A0: integer Laplacian sharpness score     */
    uint32_t enroll_last_err;        /* +0x0A4: Z8_ENROLL_ERR_*                       */
    int32_t  enroll_dup_person;      /* +0x0A8: existing slot if duplicate detected   */
    int32_t  enroll_dup_sim_q15;     /* +0x0AC: similarity of duplicate match         */
    uint32_t enroll_samples_taken;   /* +0x0B0: 0..5 burst progress                   */
    uint32_t enroll_hud_code;        /* +0x0B4: Z8_AI_HUD_*                           */
    uint64_t enroll_hud_until_us;    /* +0x0B8: toast expiry timestamp (0=persistent) */
    uint64_t hotkey_down_us;         /* +0x0C0: Fn2/Fn3 press-start timestamp         */
    uint32_t hotkey_state;           /* +0x0C8: 0=idle, 1=down, 2=long_triggered      */
    uint32_t hotkey_prev_down;       /* +0x0CC: edge detector                         */
    uint32_t hotkey_toast_code;      /* +0x0D0: Z8_AI_HUD_* short toast               */
    uint32_t enroll_total_saved;     /* +0x0D4: cumulative on-camera enrollments      */
    uint64_t hotkey_toast_until_us;  /* +0x0D8: toast expiry timestamp                */
    uint32_t enroll_dup_confirm;     /* +0x0E0: 1 = user confirmed merge into dup     */
    uint32_t enroll_prev_fp_mode;    /* +0x0E4: restored if canceled without saving   */
    uint32_t enroll_reserved[5];     /* +0x0E8..+0x0FB                                */
    uint32_t enroll_trigger_mode;    /* +0x0FC: Z8_ENROLL_TRIG_* (0=AF Auto, 1=Manual)*/

    /* 0x100..0x1FF (256 B): Lock-Free Person List Mirror & Gallery Edit Queue */
    uint32_t person_mirror_seq;      /* +0x100: seqlock / generation counter          */
    uint32_t person_count;           /* +0x104: total persons in gallery (0..16)      */
    uint32_t active_models_mask;     /* +0x108: Z8_AI_MDL_* bitmask                   */
    uint32_t pending_gal_op;         /* +0x10C: Z8_GAL_OP_* (GUI -> worker)           */
    uint32_t pending_gal_arg;        /* +0x110: slot index 0..7                       */
    uint32_t gal_save_status;        /* +0x114: 0=idle, 1=saving, 2=ok, 3=err         */
    uint32_t gal_ops_done;           /* +0x118: cumulative completed gallery ops      */
    uint32_t worker_alive_ticks;     /* +0x11C: mirrored CPU1 heartbeat               */
    Z8AiPersonSummary persons[Z8_ENROLL_MAX_UI_PERSONS]; /* +0x120..+0x1FF (224 B)   */
} Z8AiUiState;

_Static_assert(sizeof(Z8AiUiState) == 512u, "Z8AiUiState must be exact 512 B");
_Static_assert(offsetof(Z8AiUiState, af_master_on) == 0x040u, "af_master_on +0x40");
_Static_assert(offsetof(Z8AiUiState, af_reserved) == 0x05Cu, "af_reserved +0x5C");
_Static_assert(offsetof(Z8AiUiState, enroll_state) == 0x080u, "enroll_state +0x80");
_Static_assert(offsetof(Z8AiUiState, enroll_reserved) == 0x0E8u, "enroll_reserved +0xE8");
_Static_assert(offsetof(Z8AiUiState, enroll_trigger_mode) == 0x0FCu, "enroll_trigger_mode +0xFC");
_Static_assert(offsetof(Z8AiUiState, person_mirror_seq) == 0x100u, "person_mirror_seq +0x100");
_Static_assert(offsetof(Z8AiUiState, persons) == 0x120u, "persons +0x120");

/* ============================================================================
 * 6. Dual-Slot CRC32 Card Config Records (64 B each, 64B-aligned DMA safe)
 * ============================================================================ */

/* FACECFG0.CFG / FACECFG1.CFG (64 B) */
#define EXT_FACEPRIO_CFG_MAGIC     0x3250465Au /* 'ZFP2' */
#define EXT_FACEPRIO_CFG_VERSION   2u
#define EXT_FACEPRIO_CFG_BYTES     64u

typedef struct ext_faceprio_cfg {
    uint32_t magic;            /* +0x00: 'ZFP2' */
    uint16_t version;          /* +0x04: 2 */
    uint16_t bytes;            /* +0x06: 64 */
    uint32_t seq;              /* +0x08: monotonic generation */
    uint32_t crc32;            /* +0x0C: IEEE CRC32 (with crc32 field zeroed) */
    uint8_t  mode;             /* +0x10: 0=Off, 1=Left, 2=Right, 3=REID */
    uint8_t  blue_box_on;      /* +0x11: 0=Off, 1=On (default 1) */
    uint8_t  sensitivity;      /* +0x12: 0=Loose, 1=Std (def), 2=Strict */
    uint8_t  multi_vip_policy; /* +0x13: 0=Order (def), 1=Closest/Best */
    uint8_t  hotkey_btn;       /* +0x14: 0=OFF (DEFAULT!), 1=Fn2, 2=Fn3 */
    uint8_t  confirm_frames;   /* +0x15: 1..10 (default 3) */
    uint8_t  hold_frames;      /* +0x16: 5..45 (default 15) */
    uint8_t  reserved0;        /* +0x17: 0 */
    uint8_t  reserved[40];     /* +0x18..+0x3F: [0]=voice_mode (0..2), [1]=learn (0=legacy,1=OFF,2=opt-in), [2]=trigger (0=manual,1=steady+OK), [3..39]=0 */
} ExtFacePrioCfg;

_Static_assert(sizeof(ExtFacePrioCfg) == EXT_FACEPRIO_CFG_BYTES, "ExtFacePrioCfg must be 64 B");

/* AFOPT0.CFG / AFOPT1.CFG (64 B) */
#define EXT_AFOPT_CFG_MAGIC        0x3146415Au /* 'ZAF1' */
#define EXT_AFOPT_CFG_VERSION      1u
#define EXT_AFOPT_CFG_BYTES        64u

typedef struct ext_afopt_cfg {
    uint32_t magic;            /* +0x00: 'ZAF1' */
    uint16_t version;          /* +0x04: 1 */
    uint16_t bytes;            /* +0x06: 64 */
    uint32_t seq;              /* +0x08: monotonic generation */
    uint32_t crc32;            /* +0x0C: IEEE CRC32 (with crc32 field zeroed) */
    uint8_t  master_on;        /* +0x10: 0=Off, 1=On */
    uint8_t  preset;           /* +0x11: Z8_AF_PRESET_* (0..4) */
    uint8_t  wave2_on;         /* +0x12: 0=Off, 1=On */
    uint8_t  b1_enabled;       /* +0x13: 0=Off, 1=On */
    uint32_t pol_feat_mask;    /* +0x14: SubjectPolicy v2 feature_mask */
    uint32_t b1_feat_mask;     /* +0x18: Hook B1 feature_mask */
    uint8_t  follow_subject;   /* +0x1C: legacy zero = manual */
    uint8_t  c2_hd_mode;       /* +0x1D: Z8_AF_C2_* (legacy zero = Off) */
    uint8_t  bird_model_mode;  /* +0x1E: Z8_AF_BIRD_MDL_* (legacy zero = Balanced V4) */
    uint8_t  reserved[33];     /* +0x1F..+0x3F: zero */
} ExtAfOptCfg;

_Static_assert(sizeof(ExtAfOptCfg) == EXT_AFOPT_CFG_BYTES, "ExtAfOptCfg must be 64 B");

#ifdef V71R7_HOST_TEST
extern Z8AiUiState z8_ai_ui_host_state;
static inline volatile Z8AiUiState *z8_ai_ui_state(void) {
    return &z8_ai_ui_host_state;
}
#else
static inline volatile Z8AiUiState *z8_ai_ui_state(void) {
    return (volatile Z8AiUiState *)(uintptr_t)Z8_AI_UI_STATE_VA;
}
#endif

static inline int z8_ai_ui_r124_feat_enabled(const volatile Z8AiUiState *u, uint32_t bit) {
    if (!u) return 1;
    uint32_t v = __atomic_load_n(&u->enroll_reserved[Z8_AI_UI_RES_R124_FEAT_MASK], __ATOMIC_ACQUIRE);
    return z8_enroll_r124_feat_bit_on(v, bit);
}

/* ============================================================================
 * 7. Public Cross-Module Entry Points (Implemented in z8_ai_bluebox.c / ext_cfg.c)
 * ============================================================================ */

void z8_ai_ui_ensure_init(void);
void z8_ai_ui_reset_dormant(void);

/* Sensitivity helper: returns Q15 threshold and margin for preset 0..2 */
void z8_fp_sensitivity_params(uint32_t sens, int32_t *out_thresh_q15, int32_t *out_margin_q15);

/* AF Preset helper: fills SubjectPolicy v2 profile/features & Hook B1 masks for preset 0..3 */
void z8_af_preset_params(uint32_t preset, uint32_t *out_pol_profile,
                         uint32_t *out_pol_feat, uint32_t *out_b1_feat,
                         uint8_t *out_wave2);

/* Photo LiveView hotkey + enrollment key hook (called from sq_on_key_decode @ 0x41020F80) */
void z8_fp_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words);

/* LiveView HUD status query + RGBA8 pill compositor (called from live_ui.c in Photo LV) */
uint32_t z8_ai_hud_status(void);
void     z8_ai_hud_compose_rgba(uint32_t hud_status, uint32_t rot_mode, uint8_t *rgba_out);

/* Native Plane 3 Blue Focus Box hooks (0x403EE36C CLUT & 0x40380A9C box wrapper) */
const uint32_t *z8_fp_plane3_clut_c(void);
int             z8_fp_plane3_should_be_blue(void);

/* Arm/cancel on-camera enrollment from Menu, Sample Inspector Wall, or Photo Hotkey */
void z8_face_enroll_start(int32_t target_person_slot);
void z8_face_enroll_start_slot(int32_t target_person_slot, int32_t target_sample_slot);
void z8_face_enroll_cancel(void);

/* Pure config codecs (host ASan/UBSan tested!) */
void ext_fp_cfg_default(ExtFacePrioCfg *c);
void ext_fp_cfg_finalize(ExtFacePrioCfg *c, uint32_t seq);
int  ext_fp_cfg_valid(const ExtFacePrioCfg *c);
void ext_af_cfg_default(ExtAfOptCfg *c);
void ext_af_cfg_finalize(ExtAfOptCfg *c, uint32_t seq);
int  ext_af_cfg_valid(const ExtAfOptCfg *c);

#ifdef __cplusplus
}
#endif

#endif /* Z8_AI_UI_ABI_H */
