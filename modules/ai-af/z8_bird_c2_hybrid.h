/* SPDX-License-Identifier: GPL-3.0-only
 * Bird hybrid AF: heads of BIRD_C2, fusion with IPU0, the 7-state crop window and Hook B1.
 * State, crop and scheduling are shared with people: z8_c2_hd.h.
 */
#ifndef Z8_BIRD_C2_HYBRID_H
#define Z8_BIRD_C2_HYBRID_H

#include "z8_c2_hd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Dynamic native zoom ceiling from live Layer 0 width (1024 LCD / 1280 EVF) & bundle in_w (384/480/576):
 *   - 384x256: 1024->683 (2.67x LCD), 1280->853 (3.33x EVF), 4.0x (1024) only when 0 < body_w < 40
 *   - 480x320: 1024->546 (2.13x LCD), 1280->683 (2.67x EVF), +25% mild super-res when 0 < body_w < 40
 *   - 576x384: 1024->455 (1.78x LCD), 1280->569 (2.22x EVF), +25% mild super-res (<=3.0x) when 0 < body_w < 40 */
uint16_t z8_bhaf_compute_max_zoom_q8(uint32_t l0_w, uint32_t in_w, int32_t body_w);

/* Parameterized HD + optional P3 head decoder (MAX_CANDS=128, Q16 exact rank thresholds,
 * supports 384x256 / 480x320 / 576x384, raw22/pad24). Outputs in 384x256 CV coordinates. */
uint32_t z8_bhaf_decode_c2_heads_hd_int(
    const int16_t *fine_i16,
    const int16_t *coarse_i16,
    const int16_t *p3_i16,
    uint32_t       in_w,
    uint32_t       in_h,
    uint32_t       fine_scale_q24,
    uint32_t       coarse_scale_q24,
    uint32_t       p3_scale_q24,
    z8_bhaf_det_t *out_dets,
    uint32_t       max_out
);

uint32_t z8_bhaf_decode_c2_heads_int(
    const int16_t *fine_i16,
    const int16_t *coarse_i16,
    uint32_t       fine_scale_q24,
    uint32_t       coarse_scale_q24,
    z8_bhaf_det_t *out_dets,
    uint32_t       max_out
);

/* Remap detections from Core 2 crop ROI [crop_x0, crop_y0, crop_w, crop_h] in 384x256 space
 * back into full-frame 384x256 coordinates. */
void z8_bhaf_remap_crop_dets(
    z8_bhaf_det_t *dets,
    uint32_t       count,
    int32_t        crop_x0,
    int32_t        crop_y0,
    int32_t        crop_w,
    int32_t        crop_h
);

/* Compute next crop box in 384x256 space (Adaptive 1x-4x FSM, Fixed 2x, or Fixed 1x). */
void z8_bhaf_select_hd_crop(
    z8_bhaf_state_t *st,
    int32_t         *out_x0,
    int32_t         *out_y0,
    int32_t         *out_w,
    int32_t         *out_h
);

/* Fuse IPU0 + Core 2 HD detections via Eye-Veto v2, Cross-Core Eye NMS (zoom==1.0),
 * 480x320 Case A 1x Idle >=830 gate, 7-state Adaptive-Zoom FSM, and Panasonic S5 AF zone
 * (with 14x14 tiny-eye SKIP_DOWNSTREAM_SHRINK), publishing lock-free to st->mbox. */
void z8_bhaf_fuse_and_publish(
    z8_bhaf_state_t     *st,
    const z8_bhaf_det_t *ipu_dets,
    uint32_t             n_ipu,
    const z8_bhaf_det_t *c2_dets,
    uint32_t             n_c2,
    uint32_t             frame_id,
    uint32_t             af_on,
    uint8_t              frame_luma,
    int                  has_bnp2_veto
);

/* Lock-free seqlock reader for z8_bhaf_mbox_t (zero LL-SC, TSan clean) */
int z8_bhaf_mbox_read(const volatile z8_bhaf_mbox_t *src, z8_bhaf_mbox_t *dst);

/* Host-testable + bare-metal Hook B1 integration core (returns Z8_BHAF_B1_RET_* bitmask,
 * including Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK to protect 14x14 tiny-eye PDAF floor!) */
uint32_t z8_bhaf_b1_apply_with_state(
    volatile z8_bhaf_state_t *st,
    void                     *pkt_void,
    int32_t                  *io_final_slot,
    int32_t                   fw,
    int32_t                   fh,
    uint32_t                  ref_fid,
    int                       pan_now,
    uint32_t                  gyro_state
);

int  z8_bhaf_worker_tick(void);

uint32_t z8_bhaf_b1_apply(
    void    *pkt_void,
    int32_t *io_final_slot,
    int32_t  fw,
    int32_t  fh,
    uint32_t ref_fid,
    int      pan_now,
    uint32_t gyro_state
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_BIRD_C2_HYBRID_H */
