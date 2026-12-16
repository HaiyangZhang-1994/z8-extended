/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.50 / r133+) ARM64 EL1 <-> CEVA-XM6 Core 2 (ELF#2) Slot 36 (0x24)
 * M1_Unified_384 Mode B (30 Hz Full-Rate Unified Animal+Vehicle) Shared ABI.
 *
 * Compiles cleanly on BOTH:
 *   - ARM64 bare-metal EL1: clang --target=aarch64-none-elf -mcpu=cortex-a53 -mgeneral-regs-only
 *   - CEVA-XM6 DSP:         CEVA-ToolBox V18.0.3 clang.exe --target=cevaxm6-unknown-unknown-elf
 *   - Host ASan/UBSan tests
 */
#ifndef Z8_M1_U384_SLOT36_ABI_H
#define Z8_M1_U384_SLOT36_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_M1_CORE2_SLOT_ID             36u         /* 0x24: raw-u32 pass-through slot */
#define Z8_M1_SLOT36_ENTRY_VMA          0x42126000u /* Inside PHDR[11] (.text.z8c2reid) */
#define Z8_M1_ELF2_GPRIVATE_PTR_VA      0x421F0008u /* *(uint32_t*)0x421F0008 = g_pPrivate */

#define Z8_M1_REQ_MAGIC                 0x5152314Du /* 'M1RQ' */
#define Z8_M1_RESP_MAGIC                0x5352314Du /* 'M1RS' */
#define Z8_M1_ABI_VERSION               1u

/* Request flags */
#define Z8_M1_REQ_FLAG_INIT_RT          (1u << 0)   /* Construct+set+initDevice at runtime_obj_dsp_va */
#define Z8_M1_REQ_FLAG_PING             (1u << 1)   /* Liveness echo only (no NeuPro/postproc)        */
#define Z8_M1_REQ_FLAG_CHECK_VTABLE     (1u << 2)   /* Verify vtable == 0x4221C918                    */

/* Compact 12-byte OutBox (matches Z8Elf2OutBox & ARM64 parsers 0x40FE76A8 / 0x40FE7E68) */
#ifndef Z8_M1_U384_XM6_RUNTIME_H
typedef struct z8_elf2_out_box {
    uint16_t cx;
    uint16_t cy;
    uint16_t w;
    uint16_t h;
    uint16_t cv_score;
    uint16_t cls_id;
} Z8Elf2OutBox;

typedef struct z8_m1_u384_dual_result {
    uint16_t     ani_det_count;
    uint16_t     veh_det_count;
    Z8Elf2OutBox ani_boxes[16];
    Z8Elf2OutBox veh_boxes[16];
} Z8M1U384DualResult;
#endif

/* 64-byte ARM64 -> Core 2 Slot 36 Request (64B-aligned) */
typedef struct z8_m1_u384_mode_b_req {
    uint32_t magic;              /* +0x00: Z8_M1_REQ_MAGIC ('M1RQ')                      */
    uint32_t version;            /* +0x04: Z8_M1_ABI_VERSION (1)                         */
    uint32_t flags;              /* +0x08: Z8_M1_REQ_FLAG_*                              */
    uint32_t seq;                /* +0x0C: monotonic frame sequence number               */
    uint32_t in_img_dsp_va;      /* +0x10: Core 2 DSP32 VA of [3,256,384] BGR uint8      */
    uint32_t bundle_dsp_va;      /* +0x14: Core 2 DSP32 VA of M1U384.BIN (+0xC70000)     */
    uint32_t bundle_bytes;       /* +0x18: exact byte length of M1U384.BIN               */
    uint32_t runtime_obj_dsp_va; /* +0x1C: persistent 256 B area (176B RT + 64B Ctx)     */
    uint32_t reserved[8];        /* +0x20..+0x3F                                         */
} Z8M1U384ModeBReq;

/* 448-byte Core 2 Slot 36 -> ARM64 Response (64B-aligned, 7 cache lines) */
typedef struct z8_m1_u384_mode_b_resp {
    uint32_t           magic;       /* +0x000: Z8_M1_RESP_MAGIC ('M1RS')                 */
    uint32_t           version;     /* +0x004: Z8_M1_ABI_VERSION (1)                     */
    uint32_t           status;      /* +0x008: Z8M1U384Status (0 = OK)                   */
    uint32_t           seq;         /* +0x00C: echoed req->seq                           */
    uint32_t           neupro_rc;   /* +0x010: last NeuPro::CNNHARuntime rc              */
    uint32_t           step_stage;  /* +0x014: live breadcrumb stage                     */
    uint32_t           g_private_va;/* +0x018: sampled *(u32*)0x421F0008                 */
    uint32_t           reserved0;   /* +0x01C                                            */
    Z8M1U384DualResult dual;        /* +0x020..+0x1A3 (388 B: counts + 16 ani + 16 veh)  */
    uint32_t           reserved1[7];/* +0x1A4..+0x1BF (pad to exact 448 B)               */
} Z8M1U384ModeBResp;

_Static_assert(sizeof(Z8M1U384ModeBReq) == 64u, "Z8M1U384ModeBReq must be 64 B");
_Static_assert(sizeof(Z8M1U384ModeBResp) == 448u, "Z8M1U384ModeBResp must be 448 B");
_Static_assert(offsetof(Z8M1U384ModeBResp, dual) == 0x20u, "dual offset must be 0x20");

#ifdef __cplusplus
}
#endif

#endif /* Z8_M1_U384_SLOT36_ABI_H */
