/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / No-Fenestra Pure EL1) Tear-Free 1-Shot IPU Diagnostic Snapshot.
 */
#ifndef Z8_IPU_ONESHOT_SNAP_H
#define Z8_IPU_ONESHOT_SNAP_H

#include "z8_ai_hub_abi.h"
#include "z8_subject_select_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_IPU_SNAP_MAGIC          0x31535049u /* 'IPS1'                           */
#define Z8_IPU_SNAP_VERSION        1u
#define Z8_IPU_SNAP_MAX_BOXES      32u

#define Z8_IPU_SNAP_OFF_HDR        0x000000u   /*   512 B: Z8IpuSnapHeader         */
#define Z8_IPU_SNAP_OFF_BOXES      0x000200u   /* 1,024 B: 32 x Z8IpuSnapBox (32B) */
#define Z8_IPU_SNAP_OFF_RGB        0x000600u   /* 294,912 B (0x48000): Planar RGB  */
#define Z8_IPU_SNAP_OFF_OUT_HEAD   0x048600u   /*  25,344 B (0x06300): FP16 output */
#define Z8_IPU_SNAP_TOTAL_BYTES    0x04E900u   /* 321,792 B (314.25 KiB) exact     */

typedef struct z8_ipu_snap_box {
    int32_t  group_id;
    int32_t  category_id;
    uint32_t selection_rank;
    int32_t  confidence_score;
    int16_t  cx;
    int16_t  cy;
    int16_t  w;
    int16_t  h;
    uint32_t part_uid;
    uint8_t  state;
    uint8_t  pos_src_mode;
    uint8_t  size_src_mode;
    uint8_t  flags;
} Z8IpuSnapBox;

_Static_assert(sizeof(Z8IpuSnapBox) == 32u, "Z8IpuSnapBox must be 32 B");

typedef struct z8_ipu_snap_header {
    uint32_t magic;
    uint32_t version;
    uint32_t model_id;
    uint32_t frame_id;
    uint64_t timestamp_us;
    uint64_t rgb_src_va;
    uint64_t out_src_va;
    uint32_t rgb_slot_idx;
    uint32_t rgb_bytes;
    uint32_t out_bytes;
    uint32_t boxes_offset;
    uint32_t rgb_offset;
    uint32_t out_offset;
    uint32_t total_bytes;
    uint32_t box_count;
    uint32_t db_group_count;
    uint32_t db_frame_id;
    int32_t  cv_w;
    int32_t  cv_h;
    uint32_t flags;
    uint32_t crc_ready;
    uint32_t rgb_crc32;
    uint32_t out_crc32;
    uint32_t boxes_crc32;
    uint32_t header_crc32;
    uint32_t capture_us;
    uint32_t reserved[99];
} Z8IpuSnapHeader;

_Static_assert(sizeof(Z8IpuSnapHeader) == 512u, "Z8IpuSnapHeader must be exact 512 B");
_Static_assert(offsetof(Z8IpuSnapHeader, header_crc32) == 0x6Cu, "header_crc32 +0x6C");

typedef struct z8_ipu_snap_ops {
    uint64_t (*now_us)(void *user);
    int      (*dcache_civac)(void *user, void *addr, uint32_t bytes);
    void    *user;
} z8_ipu_snap_ops_t;

int z8_ipu_oneshot_arm(
    volatile Z8AiHubState *hub,
    void                  *dst_buf,
    uint32_t               dst_cap_bytes,
    uint32_t               target_model_id,
    uint32_t               flags
);

void z8_ipu_oneshot_disarm(volatile Z8AiHubState *hub);

int z8_ipu_oneshot_on_complete_ex(
    volatile Z8AiHubState    *hub,
    const z8_ipu_snap_ops_t  *ops,
    uint32_t                  model_id,
    uint32_t                  frame_id,
    const void               *rgb_src_294912,
    const void               *out_head_src,
    uint32_t                  out_head_bytes,
    const z8_subject_db_t    *db,
    int32_t                   cv_w,
    int32_t                   cv_h
);

int z8_ipu_oneshot_on_complete(
    volatile Z8AiHubState    *hub,
    const z8_ipu_snap_ops_t  *ops,
    uint32_t                  model_id,
    uint32_t                  frame_id,
    const void               *rgb_src_294912,
    const void               *out_head_src_25344,
    const z8_subject_db_t    *db,
    int32_t                   cv_w,
    int32_t                   cv_h
);

int z8_ipu_oneshot_finalize_crc(
    volatile Z8AiHubState   *hub,
    const z8_ipu_snap_ops_t *ops
);

int z8_ipu_oneshot_verify_buffer(const void *buf, uint32_t cap_bytes);

#ifdef __cplusplus
}
#endif

#endif /* Z8_IPU_ONESHOT_SNAP_H */
