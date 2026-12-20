/* SPDX-License-Identifier: GPL-3.0-only
 * Compatibility shim forwarding p0_reid_fsm.h -> p0_reid_body_fsm.h
 * (multimodal 5-regime BODYNP V1 + P0 Re-ID FSM, 100% pure-face compatible).
 */
#ifndef P0_REID_FSM_H
#define P0_REID_FSM_H

#include "p0_reid_body_fsm.h"

typedef p0_reid_body_ctx_t p0_reid_fsm_ctx_t;

#ifndef P0_REID_FSM_PURE_FACE_IMPL
static inline void p0_reid_fsm_init(p0_reid_fsm_ctx_t *ctx, const p0_reid_cfg_t *cfg) {
    p0_body_cfg_t bcfg;
    p0_body_cfg_compact89k_prod(&bcfg);
    p0_reid_body_fsm_init(ctx, cfg, &bcfg);
}

static inline void p0_reid_fsm_reset(p0_reid_fsm_ctx_t *ctx) {
    p0_reid_body_fsm_reset(ctx);
}

static inline void p0_reid_fsm_step(p0_reid_fsm_ctx_t *ctx, const p0_tick_in_t *in, p0_tick_out_t *out) {
    p0_reid_body_fsm_step(ctx, in, out);
}
#else
void p0_reid_fsm_init(p0_reid_fsm_ctx_t *ctx, const p0_reid_cfg_t *cfg);
void p0_reid_fsm_reset(p0_reid_fsm_ctx_t *ctx);
void p0_reid_fsm_step(p0_reid_fsm_ctx_t *ctx, const p0_tick_in_t *in, p0_tick_out_t *out);
#endif

#endif /* P0_REID_FSM_H */
