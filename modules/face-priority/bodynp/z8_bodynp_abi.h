/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 BODYNP V1 ('Z8BD') Binary Container & Cross-Core Mailbox ('P0BD') ABI
 *
 * Bare-metal Cortex-A53 EL1 invariants:
 *   - ZERO floating-point types or operations
 *   - ZERO dynamic allocation (all buffers caller/static-DRAM backed)
 *   - ZERO writable .data/.bss globals
 *   - ZERO LL/SC instructions (strict 64 B cache-line single-writer + Seqlock)
 *   - Strict natural alignment (-mstrict-align) with compile-time _Static_assert checks
 */
#ifndef Z8_BODYNP_ABI_H
#define Z8_BODYNP_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. 'Z8BD' INT8 Binary Container ABI (100% Aligned with eval_bodynp_v1_release.py)
 * ============================================================================ */

#define Z8_BODYNP_MAGIC              0x4442385Au /* 'Z8BD' little-endian */
#define Z8_BODYNP_VERSION            1u
#define Z8_BODYNP_FLAG_HAS_S3B       (1u << 0)

#define Z8_BODYNP_IN_W               48u
#define Z8_BODYNP_IN_H               96u
#define Z8_BODYNP_IN_C               4u          /* RGB0 padded */
#define Z8_BODYNP_INPUT_BYTES        (Z8_BODYNP_IN_W * Z8_BODYNP_IN_H * Z8_BODYNP_IN_C) /* 18,432 B */
#define Z8_BODYNP_EMB_DIM            64u

#define Z8_BODYNP_Q31_MIN            0x40000000
#define Z8_BODYNP_Q31_MAX            0x7FFFFFFF
#define Z8_BODYNP_SHIFT_MIN          (-31)
#define Z8_BODYNP_SHIFT_MAX          15

/* Exact container sizes for validated Nikon Z8 BODYNP V1 release variants */
#define Z8_BODYNP_COMPACT89K_BYTES   91744u      /* 48x96_compact124k (16 layers, 1,152 ch) */
#define Z8_BODYNP_STD142K_BYTES      145184u     /* 48x96_64d         (19 layers, 1,664 ch) */

/* Permanent People-mode Slot 3 co-residence window (proven 0 B corrupt across 496 frames!)
 * Disjoint from FACENP V3 I/O (+0x001000..+0x02E7FF) and FACENP.BIN (+0x050000..+0x179A00). */
#define Z8_BODYNP_SLOT3_LOAD_OFFSET  0x00031000u /* 0x0A02321000 (+35.2 KiB spare headroom) */
#define Z8_BODYNP_SLOT3_MAX_BYTES    0x0001F000u /* 126,976 B (124 KiB gap before FACENP)   */

/* Scratchpad budget: ZERO Pool 0 growth (reuses AIH1 65,600 B bounce / a1a_ws 66,560 B)
 *   buf_a = 18,432 B (48x24x16 stem peak)
 *   buf_b = 18,432 B (ping-pong)
 *   res   =  9,216 B (24x12x32 s1 residual peak)
 *   Total scratch = 46,080 B; combined w/ 18,432 B RGB0 input = 64,512 B (<= 64,512 B cap!). */
#define Z8_BODYNP_SCRATCH_BUF_A_OFF  0u
#define Z8_BODYNP_SCRATCH_BUF_B_OFF  18432u
#define Z8_BODYNP_SCRATCH_RES_OFF    36864u
#define Z8_BODYNP_SCRATCH_BYTES      46080u
#define Z8_BODYNP_MAX_WS_BYTES       64512u      /* 18,432 B input + 46,080 B scratch */

typedef struct z8_bodynp_hdr {
    uint32_t magic;       /* +0x00: 'Z8BD' (0x4442385A)                      */
    uint32_t version;     /* +0x04: 1                                        */
    uint32_t crc32;       /* +0x08: IEEE 802.3 CRC32 over bytes [32 .. end)  */
    uint32_t total_bytes; /* +0x0C: Exact file size in bytes                 */
    uint32_t in_w;        /* +0x10: 48                                       */
    uint32_t in_h;        /* +0x14: 96                                       */
    uint32_t emb_dim;     /* +0x18: 64                                       */
    uint32_t flags;       /* +0x1C: bit0 = has_s3b (0=COMPACT89K, 1=STD142K) */
} z8_bodynp_hdr_t;

_Static_assert(sizeof(z8_bodynp_hdr_t) == 32u, "z8_bodynp_hdr_t must be 32 B");

typedef struct z8_bodynp_qparam {
    int32_t bias;         /* INT32 bias added before Q31 scaling             */
    int32_t mult_q31;     /* Q31 multiplier in [0x40000000 .. 0x7FFFFFFF]    */
} z8_bodynp_qparam_t;

_Static_assert(sizeof(z8_bodynp_qparam_t) == 8u, "z8_bodynp_qparam_t must be 8 B");

/* ============================================================================
 * 2. P0_BODY_MBOX ('P0BD' @ 0x0A1171FA00, 1,024 B = 16 x 64 B Cache Lines)
 *
 * Placement: Clean Normal-WB Inner-Shareable static DRAM gap
 *            0x0A1171FA00..0x0A1171FDFF (leaves 17,920 B free before HIL1 @ FA4400;
 *            strictly < 0x0A1172B000 stock RTOS Heap 1).
 *
 * Strict Zero-LL/SC single-writer cache-line ownership:
 *   Line 0       (+0x000,  64 B): Writer = CPU0 / USB  (cfg_gen release)
 *   Line 1       (+0x040,  64 B): Writer = CPU1        (req_seq release)
 *   Lines 2..7   (+0x080, 384 B): Writer = CPU2        (even/odd Seqlock resp_seq)
 *   Lines 8..9   (+0x200, 128 B): Writer = CPU1        (session-temp VIP torso tpl)
 *   Lines 10..15 (+0x280, 384 B): Reserved for future multi-VIP / 3-part extension
 * ============================================================================ */

#define Z8_P0_BODY_MBOX_VA           UINT64_C(0x0A11722900) /* Relocated clear of P0A0/P0DC/FPF2/C2L3/FHB1/FC2Z! */
#define Z8_P0_BODY_MBOX_END_LIMIT    UINT64_C(0x0A11724400) /* Strictly before HIL1 @ 0x0A11724400 */
#define Z8_P0_BODY_MBOX_MAGIC        0x44423050u /* 'P0BD' little-endian */
#define Z8_P0_BODY_MBOX_ABI_VER      1u
#define Z8_P0_BODY_MBOX_SIZE         1024u
#define Z8_P0_BODY_MBOX_MAX_CANDS    3u
#define Z8_P0_BODY_CLOTH_SIG_BYTES   20u

/* Default Q15 thresholds for BODYNP V1 + dual-signal clothing gate */
#define Z8_BODY_DEF_T_KEEP_Q15       17039 /* 0.520 */
#define Z8_BODY_DEF_T_REACQ_Q15      19005 /* 0.580 */
#define Z8_BODY_DEF_T_CLOTH_HIST_Q15 16384 /* 0.500 */
#define Z8_BODY_DEF_T_CLOTH_EMB_Q15  17039 /* 0.520 */
#define Z8_BODY_DEF_MARGIN_Q15       3277  /* 0.100 */
#define Z8_BODY_DEF_MAX_BACK_HOLD_MS 2500u /* 2.5 s hard cap */
#define Z8_BODY_DEF_MIN_LV_H         96u   /* Standard full-frame minimum Layer-0 body height px */
#define Z8_BODY_DEF_MIN_LV_H_HD_ZOOM 64u   /* Track F finding: HD local-zoom active -> 64 px (unlocks 180px crossings!) */

/* Calibrated COMPACT89K production dual-signal thresholds (0.00% P2b twin FAR, <0.6% P1 FP) */
#define Z8_BODY_PROD_T_KEEP_Q15       22282 /* 0.680 */
#define Z8_BODY_PROD_T_REACQ_Q15      24248 /* 0.740 */
#define Z8_BODY_PROD_T_CLOTH_HIST_Q15 22282 /* 0.680 */
#define Z8_BODY_PROD_T_CLOTH_EMB_Q15  22282 /* 0.680 */
#define Z8_BODY_PROD_MARGIN_Q15       4915  /* 0.150 */

/* Enable & mode flags */
#define Z8_BODY_EN_RUNTIME           (1u << 0)
#define Z8_BODY_EN_SIDE_FUSE         (1u << 1)
#define Z8_BODY_EN_BACK_HOLD         (1u << 2)
#define Z8_BODY_EN_DUAL_CLOTH_GATE   (1u << 3)

#define Z8_BODY_REQ_MODE_TPL_CAPTURE (1u << 0)
#define Z8_BODY_REQ_MODE_CROSS_VERIF (1u << 1)
#define Z8_BODY_REQ_MODE_BACK_TRACK  (1u << 2)

#define Z8_BODY_MODEL_STATE_UNLOADED 0u
#define Z8_BODY_MODEL_STATE_READY    1u
#define Z8_BODY_MODEL_STATE_EVICTED  2u
#define Z8_BODY_MODEL_STATE_ERROR    3u

/* Per-candidate request descriptor (12 B) */
typedef struct z8_body_req_cand {
    int32_t  gid;
    uint16_t gen16;
    uint16_t lv_x0;
    uint16_t lv_y0;
    uint16_t lv_x1;
    uint16_t lv_y1;
    uint16_t _pad;
} z8_body_req_cand_t;

/* Compact 12-B request cand packed to fit 3 cands + header in one 64 B cache line */
typedef struct z8_body_req_cand12 {
    int16_t  gid;      /* SubjectGroup.group_id (-1 or 0..25) */
    uint16_t gen16;    /* Low 16 bits of generation_id        */
    uint16_t lv_x0;    /* Layer-0 body ROI x0                 */
    uint16_t lv_y0;    /* Layer-0 body ROI y0                 */
    uint16_t lv_x1;    /* Layer-0 body ROI x1                 */
    uint16_t lv_y1;    /* Layer-0 body ROI y1                 */
} z8_body_req_cand12_t;

_Static_assert(sizeof(z8_body_req_cand12_t) == 12u, "z8_body_req_cand12_t must be 12 B");

/* Line 0 (+0x000, 64 B): Writer = CPU0 / USB */
typedef struct z8_body_mbox_cfg_line {
    uint32_t magic;            /* 'P0BD' */
    uint32_t abi_ver;          /* 1      */
    uint32_t cfg_gen;          /* Release-published generation counter */
    uint32_t enable_flags;
    int16_t  t_body_keep_q15;
    int16_t  t_body_reacq_q15;
    int16_t  t_cloth_hist_q15;
    int16_t  t_cloth_emb_q15;
    int16_t  margin_body_q15;
    uint16_t max_back_hold_ms;
    uint16_t min_body_lv_h;
    uint16_t _pad0;
    uint32_t _reserved[8];
} z8_body_mbox_cfg_line_t;

_Static_assert(sizeof(z8_body_mbox_cfg_line_t) == 64u, "cfg line must be 64 B");

/* Line 1 (+0x040, 64 B): Writer = CPU1 (ReID Worker) */
typedef struct z8_body_mbox_req_line {
    uint32_t             req_seq;       /* Release-published monotonic sequence */
    uint32_t             frame_id;
    uint64_t             now_us;
    int32_t              active_person;
    uint32_t             mode_flags;
    uint8_t              cand_count;    /* 0..3 */
    uint8_t              _pad[3];
    z8_body_req_cand12_t cands[Z8_P0_BODY_MBOX_MAX_CANDS]; /* 36 B */
} z8_body_mbox_req_line_t;

_Static_assert(sizeof(z8_body_mbox_req_line_t) == 64u, "req line must be 64 B");

/* Lines 2..3 (+0x080, 128 B): Writer = CPU2 (BODYNP Worker), even/odd Seqlock */
typedef struct z8_body_mbox_resp_hdr {
    uint32_t resp_seq;         /* Even = consistent snapshot, Odd = writer in progress */
    uint32_t ack_req_seq;
    uint32_t frame_id;
    uint32_t infer_us;
    uint8_t  model_state;      /* Z8_BODY_MODEL_STATE_* */
    uint8_t  cand_count;       /* 0..3 */
    uint8_t  cloth_ambig_flag; /* 1 = dual-signal clothing similarity gate active */
    uint8_t  _pad0;
    int16_t  cand_gid[Z8_P0_BODY_MBOX_MAX_CANDS];
    uint16_t cand_gen16[Z8_P0_BODY_MBOX_MAX_CANDS];
    int16_t  body_sim_q15[Z8_P0_BODY_MBOX_MAX_CANDS];
    int16_t  hist_sim_q15[Z8_P0_BODY_MBOX_MAX_CANDS];
    int16_t  peer_hist_max_q15;
    int16_t  peer_emb_max_q15;
    uint32_t stat_infers;
    uint32_t stat_ambig_gates;
    uint32_t stat_back_holds;
    uint32_t stat_skips_io_busy;
    uint32_t _reserved[16];
} z8_body_mbox_resp_hdr_t;

_Static_assert(sizeof(z8_body_mbox_resp_hdr_t) == 128u, "resp hdr must be 128 B");

/* Lines 4..7 (+0x100, 256 B): Writer = CPU2 (covered by resp_seq Seqlock) */
typedef struct z8_body_mbox_resp_vec {
    int8_t   cand_emb_q7[Z8_P0_BODY_MBOX_MAX_CANDS][Z8_BODYNP_EMB_DIM];            /* 192 B */
    uint8_t  cand_cloth_sig[Z8_P0_BODY_MBOX_MAX_CANDS][Z8_P0_BODY_CLOTH_SIG_BYTES];/*  60 B */
    uint32_t _pad;                                                                 /*   4 B */
} z8_body_mbox_resp_vec_t;

_Static_assert(sizeof(z8_body_mbox_resp_vec_t) == 256u, "resp vec must be 256 B");

/* Lines 8..9 (+0x200, 128 B): Writer = CPU1 (Session-temporary VIP torso template;
 * NEVER persisted to GalleryV2! Cleared on scene reset / power off.) */
typedef struct z8_body_mbox_tpl {
    uint64_t tpl_last_ts_us;
    int32_t  tpl_person;
    uint32_t tpl_updates;
    uint8_t  tpl_valid;
    uint8_t  peer_sig_valid;
    uint8_t  _pad0[6];
    int8_t   vip_body_q7[Z8_BODYNP_EMB_DIM];               /* 64 B */
    uint8_t  vip_cloth_sig[Z8_P0_BODY_CLOTH_SIG_BYTES];    /* 20 B */
    uint8_t  peer_cloth_sig[Z8_P0_BODY_CLOTH_SIG_BYTES];   /* 20 B */
} z8_body_mbox_tpl_t;

_Static_assert(sizeof(z8_body_mbox_tpl_t) == 128u, "tpl block must be 128 B");

/* Master 1,024 B Cross-Core Mailbox @ 0x0A1171FA00 */
typedef struct z8_p0_body_mbox {
    z8_body_mbox_cfg_line_t cfg;      /* +0x000..+0x03F ( 64 B, CPU0/USB) */
    z8_body_mbox_req_line_t req;      /* +0x040..+0x07F ( 64 B, CPU1)     */
    z8_body_mbox_resp_hdr_t resp_hdr; /* +0x080..+0x0FF (128 B, CPU2)     */
    z8_body_mbox_resp_vec_t resp_vec; /* +0x100..+0x1FF (256 B, CPU2)     */
    z8_body_mbox_tpl_t      tpl;      /* +0x200..+0x27F (128 B, CPU1)     */
    uint32_t                reserved[96]; /* +0x280..+0x3FF (384 B)       */
} z8_p0_body_mbox_t;

_Static_assert(offsetof(z8_p0_body_mbox_t, cfg)      == 0x000u, "cfg offset 0x000");
_Static_assert(offsetof(z8_p0_body_mbox_t, req)      == 0x040u, "req offset 0x040");
_Static_assert(offsetof(z8_p0_body_mbox_t, resp_hdr) == 0x080u, "resp_hdr offset 0x080");
_Static_assert(offsetof(z8_p0_body_mbox_t, resp_vec) == 0x100u, "resp_vec offset 0x100");
_Static_assert(offsetof(z8_p0_body_mbox_t, tpl)      == 0x200u, "tpl offset 0x200");
_Static_assert(offsetof(z8_p0_body_mbox_t, reserved) == 0x280u, "reserved offset 0x280");
_Static_assert(sizeof(z8_p0_body_mbox_t) == Z8_P0_BODY_MBOX_SIZE, "z8_p0_body_mbox_t must be 1024 B");

/* Consistent snapshot extracted from CPU2 Seqlock lines (+0x080..+0x1FF) */
typedef struct z8_body_resp_snapshot {
    z8_body_mbox_resp_hdr_t hdr;
    z8_body_mbox_resp_vec_t vec;
} z8_body_resp_snapshot_t;

#ifdef __cplusplus
}
#endif

#endif /* Z8_BODYNP_ABI_H */
