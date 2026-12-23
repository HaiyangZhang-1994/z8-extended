/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71 P0 r4 — Independent Shoot-Photo DCF Write-Complete Mailbox ('P0DC')
 *
 * Placement inside verified boot-cleared static DRAM gap (0x0A1171FC00..0x0A1171FCFF, 256 B):
 *   - Clear of P0_A0_TELEM (0x0A1171FA00..FABF) AND clear of Core2 'C2L3' (0x0A1171FE00..FEFF).
 *   - Strictly 0 LL/SC (pure ldar/stlr + dmb), single-writer per 64 B cache line:
 *       Line 0 (+0x00..0x3F): Writer = CPU0/Menu (z8_fp_photo_session arm/disarm)
 *       Line 1 (+0x40..0x7F): Writer = DCF Writer Task (src-fix37 open/finalize/event/close)
 *       Line 2 (+0x80..0xBF): Writer = CPU2 Worker (z8_fp_album_tick & pb_face_work match telemetry)
 *       Line 3 (+0xC0..0xFF): Reserved (zeroed)
 */
#ifndef Z8_P0_DCF_CAP_H
#define Z8_P0_DCF_CAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_P0_DCF_CAP_VA      UINT64_C(0x0A1171FC00)
#define Z8_P0_DCF_CAP_MAGIC   UINT32_C(0x43443050) /* 'P0DC' */
#define Z8_P0_DCF_CAP_VER     1u

typedef struct z8_p0_dcf_cap_c0 {
    uint32_t magic;            /* +0x00: 'P0DC' */
    uint32_t ver;              /* +0x04: 1 */
    uint32_t arm_seq;          /* +0x08: matches Z8EnrollSharedBlock.pb_req_seq */
    uint32_t arm_active;       /* +0x0C: 1 while Shoot-Photo (photo_capture==1) armed */
    uint32_t _res[12];         /* +0x10..0x3F -> 64 B */
} Z8P0DcfCapC0;

typedef struct z8_p0_dcf_cap_dcf {
    uint32_t open_req_seq;     /* +0x00: arm_seq when DCF file opened */
    uint32_t closed_req_seq;   /* +0x04: stlr published ONLY after finalize + close/event */
    uint32_t open_fd;          /* +0x08: native fd */
    uint32_t open_file_id;     /* +0x0C: native file_id (+0x28) */
    uint64_t open_desc;        /* +0x10: native descriptor VA */
    uint64_t file_size;        /* +0x18: finalized byte size (>= 4096) */
    uint64_t closed_us;        /* +0x20: cntpct timestamp (us) at write-complete */
    uint32_t total_closed;     /* +0x28: monotonic counter of completed captures */
    uint32_t open_flags;       /* +0x2C: bit0=finalized, bit1=event_ok, bit2=closed */
    char     path[32];         /* +0x30..0x4F: e.g. "A:\\DCIM\\100NCZ_8\\DSC_9815.JPG" */
    uint64_t last_activity_us; /* +0x50: latest photo DCF open/finalize/event timestamp (burst quiesce) */
    uint32_t burst_extra_cnt;  /* +0x58: extra distinct-stem photo opens during armed seq */
    uint32_t _pad_u32;         /* +0x5C */
    uint8_t  _pad[32];         /* +0x60..0x7F -> 128 B (Lines 1 & 2, single writer = DCF task!) */
} Z8P0DcfCapDcf;

#define Z8_P0_NPU_LATCH_VALID     (1u << 0)
#define Z8_P0_NPU_LATCH_HAS_EYES  (1u << 1)
#define Z8_P0_NPU_LATCH_HAS_HEAD  (1u << 2)
#define Z8_P0_NPU_LATCH_MISS_SH   8u
#define Z8_P0_NPU_LATCH_MISS_MASK 0xFFu
#define Z8_P0_NPU_LATCH_GID_SH    16u

typedef struct z8_p0_dcf_cap_c2 {
    uint32_t pb_kicked_seq;    /* +0x00: req_seq for which 0x403b1bb0 auto-PB was issued */
    uint32_t pb_boot_kicks;    /* +0x04: times z8_fp_album_tick ensured pb_boot() */
    uint32_t stem_match_cnt;   /* +0x08: new-photo stem matches confirmed before extract */
    uint32_t stem_wait_cnt;    /* +0x0C: stale-photo waits skipped while DCF index caught up */
    uint32_t auto_open_cnt;    /* +0x10: worker-driven PBK_OPEN auto-triggers */
    uint32_t npu_latch_seq;    /* +0x14: even/odd seqlock (writer = CPU2 guide_tick/album_tick) */
    uint32_t npu_latch_req;    /* +0x18: pb_req_seq for which NPU face+eye latch is valid */
    uint32_t npu_latch_meta;   /* +0x1C: bit0=valid, bit1=has_eyes, [15:8]=miss_cnt, [23:16]=gid */
    uint32_t npu_face_xy;      /* +0x20: x | (y << 16) in 540x540 center-50% sensor space */
    uint32_t npu_face_wh;      /* +0x24: w | (h << 16) in 540x540 center-50% sensor space */
    uint32_t npu_leye_xy;      /* +0x28: eye0 x | (y << 16) in 540x540 sensor space */
    uint32_t npu_reye_xy;      /* +0x2C: eye1 x | (y << 16) in 540x540 sensor space */
    uint32_t dec_orient;       /* +0x30: EXIF orientation (1/3/6/8) from last center decode */
    uint32_t npu_head_xy;      /* +0x34: head x | (y << 16) in 540x540 center-50% sensor space */
    uint32_t npu_head_wh;      /* +0x38: head w | (h << 16) in 540x540 center-50% sensor space */
    uint32_t _res[1];          /* +0x3C..0x3F -> 64 B (Line 3, single writer = CPU2) */
} Z8P0DcfCapC2;

typedef struct z8_p0_dcf_cap_mbox {
    Z8P0DcfCapC0  c0;   /* +0x000..0x03F (64 B)  */
    Z8P0DcfCapDcf dcf;  /* +0x040..0x0BF (128 B) */
    Z8P0DcfCapC2  c2;   /* +0x0C0..0x0FF (64 B)  */
} Z8P0DcfCapMbox;

_Static_assert(sizeof(Z8P0DcfCapC0) == 64u, "Z8P0DcfCapC0 must be 64 B");
_Static_assert(sizeof(Z8P0DcfCapDcf) == 128u, "Z8P0DcfCapDcf must be 128 B");
_Static_assert(sizeof(Z8P0DcfCapC2) == 64u, "Z8P0DcfCapC2 must be 64 B");
_Static_assert(sizeof(Z8P0DcfCapMbox) == 256u, "Z8P0DcfCapMbox must be 256 B");

#if defined(V71R7_HOST_TEST) || defined(Z8_FACEPRIO_HOST_TEST) || \
    defined(Z8_ENROLL_HOST_TEST) || defined(P0_UX_HOST_TEST) || defined(Z8_CONC_HOST_TEST)
extern Z8P0DcfCapMbox z8_p0_dcf_cap_host_mbox;
static inline volatile Z8P0DcfCapMbox *z8_p0_dcf_cap_mbox(void) {
    return (volatile Z8P0DcfCapMbox *)&z8_p0_dcf_cap_host_mbox;
}
#else
static inline volatile Z8P0DcfCapMbox *z8_p0_dcf_cap_mbox(void) {
    return (volatile Z8P0DcfCapMbox *)(uintptr_t)Z8_P0_DCF_CAP_VA;
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_P0_DCF_CAP_H */
