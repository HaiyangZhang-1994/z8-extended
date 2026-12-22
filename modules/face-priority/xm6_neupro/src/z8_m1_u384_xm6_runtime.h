/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c12hd) EXPEED 7 CEVA-XM6 Core 2 (ELF#2 PHDR[11])
 * Unified & Parameterized HD + P3 NeuPro-S Core 2 Runtime & Bridge ABI.
 *
 * Supports:
 *   - Legacy M1U384.BIN ('M1U3' v1, 384x256, 5 regs, 16/32/64/128/160, dual postproc)
 *   - Legacy BIRD_C2.BIN ('BC2U' v1..v4, 384x256, 5 regs, 16/32/64/128/160)
 *   - Parameterized HD BIRD_C2.BIN ('BC2U' v5: 5-reg HD; 'BC2U' v6: 6-reg HD + P3):
 *       * Arbitrary 32-aligned (in_w, in_h) in [128..640]x[128..480] (384x256, 480x320, 576x384)
 *       * Arbitrary backbone channel layout (C2v5 16/32/64/128/160 & V4Light 16/24/48/64/96)
 *       * Optional padded head channels (22->24, 33->40 for multi-tile logical_cout % 8 == 0)
 *       * Optional Reg 5 P3 top-down FPN merge (Bridge 5) + P3 head
 *
 * Strictly freestanding C11/C++11 (zero libc, zero .data, zero .bss, zero .rodata).
 */
#ifndef Z8_M1_U384_XM6_RUNTIME_H
#define Z8_M1_U384_XM6_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Unified Container ABI (Exact 1,024 B Header, 100% Backwards-Compatible)
 * ============================================================================ */

#define Z8_M1U384_MAGIC                0x3355314Du /* 'M1U3' */
#define Z8_BIRD_C2_MAGIC               0x55324342u /* 'BC2U' */
#define Z8_M1U384_VERSION              1u
#define Z8_BIRD_C2_VER_HD5             5u          /* Parameterized HD 5-reg */
#define Z8_BIRD_C2_VER_HD6_P3          6u          /* Parameterized HD 6-reg + P3 */
#define Z8_M1U384_HEADER_BYTES         1024u
#define Z8_M1U384_NUM_REGS             5u
#define Z8_M1U384_MAX_REGS             6u
#define Z8_M1U384_NEUPRO_MAGIC         0x5AA5A55Au
#define Z8_M1U384_SLOT31_32_BUDGET     3735552u    /* 3.5625 MiB (+0xC70000..+0xFFFFFF) */
#define Z8_M1U384_CDNN_HEAP_BYTES      3335872u    /* g_pPrivate + 0x18 (3.18 MiB)      */
#define Z8_BIRD_C2_PACKED_C            55u
#define Z8_BIRD_C2_FINE_C              22u
#define Z8_BIRD_C2_COARSE_C            33u

/* Granular live Core 2 step_stage breadcrumbs (written to live_out->step_stage) */
#define Z8_M1_STEP_INIT_REG            0x41u
#define Z8_M1_STEP_PREPROC             0x42u
#define Z8_M1_STEP_REG0                0x43u
#define Z8_M1_STEP_REG1                0x44u
#define Z8_M1_STEP_REG2                0x45u
#define Z8_M1_STEP_REG3                0x46u
#define Z8_M1_STEP_REG4                0x47u
#define Z8_M1_STEP_POSTPROC            0x48u
#define Z8_M1_STEP_REG5                0x49u
#define Z8_M1_STEP_DONE                0x05u

/* Verified ELF#2 Postprocess & Private DRAM Constants (C3.11) */
#define Z8_ELF2_ANI_POSTPROC_VA        0x41D147A0u /* CAnimalDetectionPostprocess_Main  */
#define Z8_ELF2_VEH_POSTPROC_VA        0x41D17B40u /* CVehicleDetectionPostprocess_Main */
#define Z8_ELF2_FW_APP_WORKBUF_VA      0x00009000u /* 65,536 B shared IDM workbuf       */
#define Z8_ELF2_FW_APP_WORKBUF_BYTES   65536u
#define Z8_ELF2_GPRIVATE_OUT_OFF       0x00376C00u /* Shared float32 tail output base   */
#define Z8_ELF2_GPRIVATE_ANI_FINE_OFF  0x00376C00u /* [30,16,24] f32 = 46,080 B         */
#define Z8_ELF2_GPRIVATE_ANI_CRS_OFF   0x00382000u /* [30, 8,12] f32 = 11,520 B         */
#define Z8_ELF2_GPRIVATE_VEH_FINE_OFF  0x00376C00u /* [26,16,24] f32 = 39,936 B         */
#define Z8_ELF2_GPRIVATE_VEH_CRS_OFF   0x00380800u /* [26, 8,12] f32 =  9,984 B         */

/* FW_APP_WORKBUF offsets for Animal & Vehicle Postprocess_Main */
#define Z8_WORKBUF_ANI_POUTMAP0_OFF    0xE120u
#define Z8_WORKBUF_ANI_POUTMAP1_OFF    0xE124u
#define Z8_WORKBUF_ANI_TMP_CNT_OFF     0xE3D8u
#define Z8_WORKBUF_ANI_OUTBOX_OFF      0xE3DAu
#define Z8_WORKBUF_ANI_OUT_CNT_OFF     0xE49Au

#define Z8_WORKBUF_VEH_POUTMAP0_OFF    0xC320u
#define Z8_WORKBUF_VEH_POUTMAP1_OFF    0xC324u
#define Z8_WORKBUF_VEH_TMP_CNT_OFF     0xC628u
#define Z8_WORKBUF_VEH_OUTBOX_OFF      0xC62Au
#define Z8_WORKBUF_VEH_OUT_CNT_OFF     0xC6EAu

/* Legacy 384x256 tensor geometry constants (kept for M1U3 v1 & host test compat) */
#define Z8_M1_IN_W                     384u
#define Z8_M1_IN_H                     256u
#define Z8_M1_IN_C                     3u
#define Z8_M1_FINE_W                   24u
#define Z8_M1_FINE_H                   16u
#define Z8_M1_COARSE_W                 12u
#define Z8_M1_COARSE_H                 8u
#define Z8_M1_PACKED_C                 56u
#define Z8_M1_ANI_C                    30u
#define Z8_M1_VEH_C                    26u
#define Z8_M1_MAX_OUTBOXES             16u

/* ============================================================================
 * 2. Legacy 384x256 Ping-Pong Arena Offsets + Dynamic Layout Struct
 * ============================================================================ */

#define Z8_M1_OFF_BUF_IN               0x000000u /* 590,592 B (3*256*384*2 + 384*2)   */
#define Z8_M1_OFF_BUF_STEM             0x090400u /* 786,816 B (16*128*192*2 + 192*2)  */
#define Z8_M1_OFF_BUF_S2C              0x000000u /* 393,408 B (32*64*96*2 + 96*2)     */
#define Z8_M1_OFF_BUF_X_S3             0x090400u /* 196,704 B (64*32*48*2 + 48*2)     */
#define Z8_M1_OFF_BUF_S3_C2            0x000000u /* 196,608 B (64*32*48*2)            */
#define Z8_M1_OFF_BUF_S3_OUT           0x090400u /* 196,704 B (in-place Bridge 1)     */
#define Z8_M1_OFF_BUF_P4_IN            0x000000u /*  98,304 B (128*16*24*2)           */
#define Z8_M1_OFF_BUF_S4_C             0x018000u /*  98,304 B (128*16*24*2)           */
#define Z8_M1_OFF_BUF_P4               0x000000u /*  98,304 B (in-place Bridge 2)     */
#define Z8_M1_OFF_BUF_P5_IN            0x018000u /*  30,720 B (160*8*12*2)            */
#define Z8_M1_OFF_BUF_S5_C             0x020000u /*  30,720 B (160*8*12*2)            */
#define Z8_M1_OFF_BUF_P5               0x018000u /*  30,720 B (in-place Bridge 3)     */
#define Z8_M1_OFF_BUF_FPN_LAT          0x020000u /*  24,576 B (128*8*12*2)            */
#define Z8_M1_OFF_BUF_COARSE56         0x026000u /*  10,752 B (56*8*12*2)             */
#define Z8_M1_OFF_BUF_P4_PLUS          0x000000u /*  98,304 B (in-place Bridge 4)     */
#define Z8_M1_OFF_BUF_FINE56           0x029000u /*  43,008 B (56*16*24*2)            */
#define Z8_M1_ARENA_REQUIRED_BYTES     0x150600u /* 1,377,792 B (1.314 MiB <= 3.18 M) */

typedef struct z8_m1_arena_layout {
    uint32_t in_w, in_h;
    uint32_t w1, h1, w2, h2, w3, h3, w4, h4, w5, h5;
    uint32_t ch_stem, ch_s2, ch_s3, ch_s4, ch_s5;
    uint32_t fine_c, coarse_c, p3_c;
    uint32_t with_p3;
    uint32_t off_buf_in;
    uint32_t off_buf_stem;
    uint32_t off_buf_s2c;
    uint32_t off_buf_x_s3;
    uint32_t off_buf_s3_c2;
    uint32_t off_buf_s3_out;
    uint32_t off_buf_p4_in;
    uint32_t off_buf_s4_c;
    uint32_t off_buf_p4;
    uint32_t off_buf_p5_in;
    uint32_t off_buf_s5_c;
    uint32_t off_buf_p5;
    uint32_t off_buf_fpn_lat;
    uint32_t off_buf_p3_lat;
    uint32_t off_buf_coarse;
    uint32_t off_buf_p4_plus;
    uint32_t off_buf_fine;
    uint32_t off_buf_p3_out;
    uint32_t peak_bytes;
} Z8M1ArenaLayout;

/* ============================================================================
 * 3. Packed Container & Detection Box Structs
 * ============================================================================ */

typedef struct z8_m1_u384_reg_entry {
    uint32_t offset;
    uint32_t size;
    uint32_t crc32;
    uint32_t n_tasks;
    uint32_t n_tiles;
    uint32_t n_groups;
    uint32_t weight_bytes;
    uint32_t flags;
    uint8_t  sha256[32];
} Z8M1U384RegEntry;

typedef struct z8_m1_u384_bundle_header {
    uint32_t magic;                /* +0x000: 'M1U3' or 'BC2U' */
    uint32_t version;              /* +0x004: 1..4 legacy, 5=HD5, 6=HD6+P3 */
    uint32_t header_bytes;         /* +0x008: 1024 */
    uint32_t total_bytes;          /* +0x00C */
    uint32_t header_crc32;         /* +0x010 */
    uint32_t payload_crc32;        /* +0x014 */
    uint32_t n_registries;         /* +0x018: 5 or 6 */
    uint32_t n_tasks_total;        /* +0x01C */
    uint32_t n_tiles_total;        /* +0x020 */
    uint32_t reg_align_bytes;      /* +0x024: 256 */

    uint16_t in_w;                 /* +0x028: 384 / 480 / 576 */
    uint16_t in_h;                 /* +0x02A: 256 / 320 / 384 */
    uint16_t in_c;                 /* +0x02C: 3 */
    uint16_t packed_out_c;         /* +0x02E: M1=56, Bird=fine_c+coarse_c(+p3_c) */
    uint16_t ani_c;                /* +0x030: M1=30, Bird=fine_c (22 or 24) */
    uint16_t veh_c;                /* +0x032: M1=26, Bird=coarse_c (33 or 40) */
    uint16_t fine_w;               /* +0x034: in_w / 16 */
    uint16_t fine_h;               /* +0x036: in_h / 16 */
    uint16_t coarse_w;             /* +0x038: in_w / 32 */
    uint16_t coarse_h;             /* +0x03A: in_h / 32 */
    uint32_t bridge_flags;         /* +0x03C: 0x0F (5-reg) or 0x1F (6-reg +P3) */

    float    data_scale_in;        /* +0x040 */
    float    fine_out_scale;       /* +0x044 */
    float    coarse_out_scale;     /* +0x048 */
    float    s3_common_scale;      /* +0x04C */
    float    p4_common_scale;      /* +0x050 */
    float    p5_common_scale;      /* +0x054 */

    int32_t  bridge_leaky_shift;   /* +0x058: 3 */
    int32_t  bridge_clamp_min;     /* +0x05C: -32767 */
    int32_t  bridge_clamp_max;     /* +0x060: +32767 */
    uint32_t peak_working_dram;    /* +0x064 */

    /* +0x068..+0x07F (24 B = legacy reserved0[6], all 0 in v1..4!) */
    float    p3_out_scale;         /* +0x068 */
    uint16_t ch_stem;              /* +0x06C */
    uint16_t ch_s2;                /* +0x06E */
    uint16_t ch_s3;                /* +0x070 */
    uint16_t ch_s4;                /* +0x072 */
    uint16_t ch_s5;                /* +0x074 */
    uint16_t p3_c;                 /* +0x076 */
    uint32_t off_buf_coarse;       /* +0x078 */
    uint32_t off_buf_fine;         /* +0x07C */

    /* +0x080..+0x1FF (384 B = legacy regs[5] + reserved1[16]): contiguous 6 reg entries! */
    Z8M1U384RegEntry regs[Z8_M1U384_MAX_REGS];
    int16_t  input_lut[256];       /* +0x200..+0x3FF (512 B) */
} Z8M1U384BundleHeader;

_Static_assert(sizeof(Z8M1U384RegEntry) == 64u, "Z8M1U384RegEntry must be 64 B");
_Static_assert(sizeof(Z8M1U384BundleHeader) == 1024u, "Z8M1U384BundleHeader must be 1024 B");
_Static_assert(offsetof(Z8M1U384BundleHeader, p3_out_scale) == 0x68u, "p3_out_scale offset must be 0x68");
_Static_assert(offsetof(Z8M1U384BundleHeader, off_buf_coarse) == 0x78u, "off_buf_coarse offset must be 0x78");
_Static_assert(offsetof(Z8M1U384BundleHeader, regs) == 0x80u, "regs offset must be 0x80");
_Static_assert(offsetof(Z8M1U384BundleHeader, input_lut) == 0x200u, "input_lut offset must be 0x200");

/* Exact 12-byte ELF#2 OutBox layout (CAnimalDetectionPostprocess_Main / CVehicleDetectionPostprocess_Main) */
typedef struct z8_elf2_out_box {
    uint16_t cx;
    uint16_t cy;
    uint16_t w;
    uint16_t h;
    uint16_t cv_score;
    uint16_t cls_id;
} Z8Elf2OutBox;

_Static_assert(sizeof(Z8Elf2OutBox) == 12u, "Z8Elf2OutBox must be 12 B");

/* Mode B Dual-Head Output Result (zero clobber between Animal and Vehicle!) */
typedef struct z8_m1_u384_dual_result {
    uint16_t     ani_det_count;
    uint16_t     veh_det_count;
    Z8Elf2OutBox ani_boxes[Z8_M1_MAX_OUTBOXES]; /* 192 B */
    Z8Elf2OutBox veh_boxes[Z8_M1_MAX_OUTBOXES]; /* 192 B */
} Z8M1U384DualResult;

/* ============================================================================
 * 4. Runtime Status Codes & Hardware Ops Abstraction
 * ============================================================================ */

typedef enum z8_m1_u384_status {
    Z8_M1_OK                   = 0u,
    Z8_M1_ERR_BAD_PARAM        = 1u,
    Z8_M1_ERR_BAD_MAGIC        = 2u,
    Z8_M1_ERR_BAD_VERSION      = 3u,
    Z8_M1_ERR_BAD_SIZE         = 4u,
    Z8_M1_ERR_HDR_CRC          = 5u,
    Z8_M1_ERR_PAYLOAD_CRC      = 6u,
    Z8_M1_ERR_REG_CRC          = 7u,
    Z8_M1_ERR_REG_MAGIC        = 8u,
    Z8_M1_ERR_ARENA_TOO_SMALL  = 9u,
    Z8_M1_ERR_INIT_REG         = 10u,
    Z8_M1_ERR_SET_REG          = 11u,
    Z8_M1_ERR_UPD_BUF          = 12u,
    Z8_M1_ERR_EXEC_TASK        = 13u,
    Z8_M1_ERR_WAIT_TASK        = 14u
} Z8M1U384Status;

typedef struct z8_m1_u384_runtime_ops {
    uint32_t (*init_registry)(void *user, uint32_t reg_idx, void *reg_base);
    uint32_t (*set_registry)(void *user, uint32_t reg_idx, void *reg_base);
    uint32_t (*update_task_buffers)(
        void          *user,
        uint32_t       reg_idx,
        uint32_t       task_id,
        const uint8_t *in_ptr,
        uint32_t       in_w,
        uint32_t       in_ch_stride,
        uint8_t       *out_ptr,
        uint32_t       out_w,
        uint32_t       out_ch_stride
    );
    uint32_t (*execute_task)(void *user, uint32_t reg_idx, uint32_t task_id);
    uint32_t (*wait_task)(void *user, uint32_t reg_idx);

    /* Native ELF#2 Postprocess_Main entry points (r0 = FW_APP_WORKBUF) */
    void (*animal_postprocess)(void *user, void *workbuf);
    void (*vehicle_postprocess)(void *user, void *workbuf);
    void *user;
} Z8M1U384RuntimeOps;

typedef struct z8_m1_u384_context {
    uint8_t              *bundle_base;
    uint32_t              bundle_bytes;
    uint8_t              *arena_base;       /* CDNN DRAM heap <= 3.18 MiB */
    uint32_t              arena_bytes;
    uint8_t              *g_private_base;   /* Base for +0x376C00 float32 out */
    uint8_t              *fw_app_workbuf;   /* 64 KiB FW_APP_WORKBUF (0x9000) */
    uint8_t               regs_initialized; /* 1 after init_registries passes */
    uint8_t               pad[3];
    volatile uint32_t    *step_stage_ptr;   /* Optional live_out->step_stage pointer */
} Z8M1U384Context;

/* ============================================================================
 * 5. Public Pure-C API (Zero-FP Bridges, Bundle Validator, Mode B Driver)
 * ============================================================================ */

/* Compute deterministic 64B-aligned ping-pong arena layout from bundle header */
void z8_m1_compute_arena_layout(
    const Z8M1U384BundleHeader *hdr,
    Z8M1ArenaLayout            *out
);

/* Bitwise IEEE CRC32 (0 B .rodata!) */
uint32_t z8_m1_u384_crc32(const uint8_t *data, uint32_t len);

/* Validate M1U384.BIN / BIRD_C2.BIN header, CRCs, and 5/6 registries */
uint32_t z8_m1_u384_validate_bundle(
    const uint8_t *bundle_base,
    uint32_t       bundle_bytes,
    int            check_payload_crc
);

/* Read native task buffer strides directly from a 0x5AA5A55A registry's task_desc */
void z8_m1_u384_read_task_strides(
    const uint8_t *reg_base,
    uint32_t       task_idx,
    uint32_t      *out_in_w,
    uint32_t      *out_in_ch,
    uint32_t      *out_out_w,
    uint32_t      *out_out_ch
);

/* Zero-FP 0-LSB uint8 [3,H,W] -> int16 [3,H,W] + guard row via 256-entry LUT */
void z8_m1_u384_u8_to_i16_chw(
    int16_t       *dst_i16,
    const uint8_t *src_u8,
    const int16_t  lut[256],
    uint32_t       n_elems,
    uint32_t       guard_elems
);

/* Zero-FP 0-LSB XM6 Bridge 1..3: saturating int16 add (clamp [-32767,+32767]) + optional floor >> 3 */
void z8_m1_u384_bridge_add_leaky(
    int16_t       *dst,
    const int16_t *a,
    const int16_t *b,
    uint32_t       n_elems,
    int            apply_leaky
);

/* Zero-FP 0-LSB XM6 Bridge 4 & 5: 2x nearest upsample [C,H,W]->[C,2H,2W] + saturating int16 add */
void z8_m1_u384_bridge_nearest2x_add(
    int16_t       *dst,
    const int16_t *p_hi,
    const int16_t *fpn_lat,
    uint32_t       channels,
    uint32_t       in_h,
    uint32_t       in_w
);

/* One-time boot/init relocation of all 5 or 6 registries */
uint32_t z8_m1_u384_init_registries(
    Z8M1U384Context          *ctx,
    const Z8M1U384RuntimeOps *ops
);

/* Run full 5- or 6-registry + 4- or 5-XM6-bridge inference */
uint32_t z8_m1_u384_run_inference(
    Z8M1U384Context          *ctx,
    const Z8M1U384RuntimeOps *ops,
    const uint8_t            *in_bgr_u8_chw
);

/* Safe zero-clobber dual postprocess handoff (Animal [0:30] then Vehicle [30:56]; skipped for BC2U) */
uint32_t z8_m1_u384_run_dual_postprocess(
    const Z8M1U384Context    *ctx,
    const Z8M1U384RuntimeOps *ops,
    Z8M1U384DualResult       *out_result
);

/* Full Mode B unified frame entry point (Inference + Dual Postprocess) */
uint32_t z8_m1_u384_run_mode_b_frame(
    Z8M1U384Context          *ctx,
    const Z8M1U384RuntimeOps *ops,
    const uint8_t            *in_bgr_u8_chw,
    Z8M1U384DualResult       *out_result
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_M1_U384_XM6_RUNTIME_H */
