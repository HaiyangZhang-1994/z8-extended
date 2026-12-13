/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1) SubjectPolicy v2 ABI (r111 Champion)
 *
 * 100% binary-compatible evolution of Z8SubjectPolicyState ('ZSP1', exact 384 B @ 0x0A11725000):
 *   - All existing offsets +0x000..+0x15B preserved identically!
 *   - Uses 4-byte-aligned lo/hi words for afb1_state_va (strict-align / UBSan clean!)
 *   - Uses reserved tail (+0x15C..+0x17F) for unified r111 4D kinematics, radial dz/dt velocity,
 *     step-jump spike guard, hierarchical anatomical pose lock, and AF-area counters.
 */
#ifndef Z8_SUBJECT_POLICY_V2_ABI_H
#define Z8_SUBJECT_POLICY_V2_ABI_H

#include "z8_subject_policy_abi.h"
#include "z8_af_b1_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* v2 feature bitmask extensions (high bits of Z8SubjectPolicyState.feature_mask) */
#define Z8_POL_V2_FEAT_USER_AF_CTR       (1u << 4) /* Use real user AF focus/wide-area center */
#define Z8_POL_V2_FEAT_DEPTH_PENALTY     (1u << 5) /* 37x25 PDAF bilateral depth-jump guard   */
#define Z8_POL_V2_FEAT_SPEED_ADAPT_P4    (1u << 6) /* Validity-gated Schmitt-trigger P4       */
#define Z8_POL_V2_FEAT_B1_COAST_SYNC     (1u << 7) /* Coordinate P2 coast & hints with B1     */
#define Z8_POL_V2_FEAT_ALL               (Z8_POL_FEAT_ALL | Z8_POL_V2_FEAT_USER_AF_CTR | \
                                          Z8_POL_V2_FEAT_DEPTH_PENALTY | \
                                          Z8_POL_V2_FEAT_SPEED_ADAPT_P4 | \
                                          Z8_POL_V2_FEAT_B1_COAST_SYNC)

/* Typed overlay on Z8SubjectPolicyState.reserved[24] (+0x120..+0x17F, exact 96 B, 4-byte aligned) */
typedef struct z8_pol_v2_ext {
    uint32_t afb1_state_va_lo;     /* +0x120: Z8AfB1State* anchor low 32b (0 -> default)   */
    uint32_t afb1_state_va_hi;     /* +0x124: Z8AfB1State* anchor high 32b                 */
    uint32_t depth_jump_bins;      /* +0x128: depth-bin jump threshold (default 3)         */
    int32_t  active_depth_bin;     /* +0x12C: current primary core depth bin (0..29, -1)   */
    int32_t  af_center_cx_q12;     /* +0x130: resolved user AF ROI center X (Q12)          */
    int32_t  af_center_cy_q12;     /* +0x134: resolved user AF ROI center Y (Q12)          */
    uint32_t depth_decoy_blocks;   /* +0x138: challengers penalized by >=depth_jump_bins   */
    uint32_t adaptive_part_fast;   /* +0x13C: instant P4 releases (expired/stale/pan/fast) */
    uint32_t adaptive_part_hold;   /* +0x140: live P4 blink/dip holds & Schmitt blocks     */
    uint32_t b1_coast_handoffs;    /* +0x144: P2 coast frames coordinated with Hook B1     */
    uint32_t v2_schema;            /* +0x148: 2 = SubjectPolicy v2 active                  */
    /* r104 extensions carved from reserved[13] (+0x14C..+0x15B, 16 B) */
    int32_t  active_depth_q4;      /* +0x14C: smoothed Q4 depth bin of locked subject (-1) */
    int32_t  part_up_cat;          /* +0x150: pending Face->Eye upward promotion cat (-1)  */
    uint32_t part_up_streak;       /* +0x154: consecutive frames confirming marginal eye   */
    uint32_t depth_valid_streak;   /* +0x158: consecutive frames with valid primary depth  */
    /* r111 unified 4D kinematic, dz/dt guard, anatomical lock & AF-area state (+0x15C..+0x17F, 36 B) */
    int16_t  kin_anchor_cx_q12;    /* +0x15C: last live observed center X in Q12           */
    int16_t  kin_anchor_cy_q12;    /* +0x15E: last live observed center Y in Q12           */
    int16_t  kin_scale_w_q12;      /* +0x160: normalized reference subject width in Q12    */
    int16_t  kin_scale_h_q12;      /* +0x162: normalized reference subject height in Q12   */
    int16_t  kin_fast_vx_q8;       /* +0x164: fast-response velocity X (Q8 of Q12/frame)   */
    int16_t  kin_fast_vy_q8;       /* +0x166: fast-response velocity Y (Q8 of Q12/frame)   */
    int16_t  active_vz_q4;         /* +0x168: smoothed radial depth velocity (Q4 bin/frame)*/
    uint8_t  anat_pose_lock;       /* +0x16A: bit0=seen Face/Eye, bit1=holding Head/Body   */
    uint8_t  vip_kin_armed;        /* +0x16B: 1 when active track was confirmed by VIP     */
    uint8_t  depth_spike_streak;   /* +0x16C: consecutive >=2.5-bin step-jump spike frames */
    uint8_t  bm_menu_cache;        /* +0x16D: bare-metal menu mode cache (0x80 | sen | md) */
    uint16_t _pad16e;              /* +0x16E: reference subject envelope area (Q12)        */
    uint32_t cross_gid_db_reacqs;  /* +0x170: SubjectDb-backed cross-GID re-acquisitions   */
    uint32_t anat_lock_holds;      /* +0x174: Head/Body anti-steal holds & 0f Eye promos   */
    uint32_t af_area_acqs;         /* +0x178: user AF-area directed acquisitions           */
    uint32_t reserved[1];          /* +0x17C..+0x17F (4 B free)                            */
} z8_pol_v2_ext_t;

_Static_assert(sizeof(z8_pol_v2_ext_t) == 96u, "z8_pol_v2_ext_t must match reserved[24] (96 B)");
_Static_assert(offsetof(z8_pol_v2_ext_t, afb1_state_va_lo) == 0x00u, "afb1_state_va_lo +0x00");
_Static_assert(offsetof(z8_pol_v2_ext_t, af_center_cx_q12) == 0x10u, "af_center_cx_q12 +0x10");
_Static_assert(offsetof(z8_pol_v2_ext_t, v2_schema)        == 0x28u, "v2_schema +0x28");
_Static_assert(offsetof(z8_pol_v2_ext_t, kin_anchor_cx_q12)== 0x3Cu, "kin_anchor_cx_q12 +0x3C");
_Static_assert(offsetof(z8_pol_v2_ext_t, reserved)         == 0x5Cu, "reserved +0x5C");

/* Default v2 depth-bin decoy jump threshold */
#define Z8_POL_V2_DEF_DEPTH_JUMP_BINS    3u

/* v2 host test extension (optional; binds depth grid, real AF ROI & Hook B1 state) */
#ifdef Z8_SUBJ_POLICY_HOST_TEST
typedef struct z8_policy_v2_host_ext {
    const z8_pdaf_depth_grid_t *depth_grid;
    int16_t                    *ss_af_area_q12_rect; /* 4 x int16_t: cx,cy,w,h in Q12 */
    int16_t                    *ss_af_grid_xy;       /* 2 x int16_t: gx,gy (-1 unset) */
    Z8AfB1State                *b1_state;            /* Hook B1 shared state          */
    const uint32_t             *ss_af_area_mode;     /* Optional explicit 0x1B44 mode */
    const uint32_t             *photo_af_area_mode;  /* Optional 0x0A03D484A0 SettingDB mode */
} z8_policy_v2_host_ext_t;

void z8_subject_policy_v2_set_host_ext(const z8_policy_v2_host_ext_t *ext);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_SUBJECT_POLICY_V2_ABI_H */
