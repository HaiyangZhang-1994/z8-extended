/* SPDX-License-Identifier: GPL-3.0-only
 * Stage M0.2-A + r133 Mode B: ARM64 Core 2 (Slot 31/32/36) Timing & Mode B Hook.
 * Lives in pb_fix37 (0 B .ai_ext impact!).
 * Strictly freestanding C11, scalar-only, ZERO .data/.bss/.rodata/FP/SIMD/LL-SC.
 */
#include <stdint.h>
#include "z8_m1_u384_arm64.h"

#define Z8_C2T_STATE_VA        UINT64_C(0x0A1171DC00)
#define Z8_C2T_SAFE_BYPASS_VA  UINT64_C(0x0A1171B050)
#define Z8_C2T_DAG_BASE_VA     UINT64_C(0x0A04851C68)
#define Z8_C2T_AUTO_PARITY_VA  UINT64_C(0x0A03BD3B8C) /* 0x0A03BD25D0 + 0x15BC */

#define Z8_C2T_MAGIC           0x31543243u /* 'C2T1' */
#define Z8_C2T_VERSION         1u
#define Z8_C2T_RING_CAP        28u

typedef struct z8_c2t_slot_stats {
    uint32_t submits;
    uint32_t completes;
    uint32_t aborts_or_err;
    uint32_t last_us;
    uint32_t min_us;
    uint32_t max_us;
    uint64_t sum_us;
    uint64_t inflight_t0_cnt;
    uint64_t inflight_img_va;
    uint32_t inflight_dag_mode;
    uint32_t inflight_active;
    uint32_t _pad[2];
} Z8C2SlotStats;

typedef struct z8_c2t_ring_entry {
    uint32_t seq;
    uint32_t slot_id;
    uint32_t delta_us;
    uint32_t dsp_status;
    uint32_t dag_mode;
    uint32_t auto_parity;
    uint32_t det_count;
    uint32_t sub_cnt;
    uint64_t submit_us;
    uint64_t done_us;
    uint64_t in_img_va;
    uint32_t cb_code;
    uint32_t _pad3c;
} Z8C2RingEntry;

typedef struct z8_c2t_state {
    uint32_t magic;
    uint32_t version;
    uint32_t enabled;
    uint32_t cntfrq_hz;
    uint32_t total_completes;
    uint32_t upstream_busy_skips;
    uint32_t unmatched_completes;
    uint32_t other_slot_cbs;
    uint32_t reserved_hdr[24];
    Z8C2SlotStats slot31_animal;
    Z8C2SlotStats slot32_vehicle;
    Z8C2RingEntry ring[Z8_C2T_RING_CAP];
} Z8C2TimingState;

_Static_assert(sizeof(Z8C2SlotStats) == 64u, "Z8C2SlotStats must be 64 B");
_Static_assert(sizeof(Z8C2RingEntry) == 64u, "Z8C2RingEntry must be 64 B");
_Static_assert(sizeof(Z8C2TimingState) == 2048u, "Z8C2TimingState must be 2048 B");

static inline uint64_t c2t_read_cntvct(uint32_t *out_frq) {
    uint64_t cnt = 0u, frq = 0u;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0"
                     : "=r"(cnt), "=r"(frq));
    uint32_t f = (uint32_t)frq;
    if (f == 0u) f = 24000000u;
    if (out_frq) *out_frq = f;
    return cnt;
}

static inline uint64_t c2t_cnt_to_us(uint64_t dt, uint32_t frq) {
    uint64_t sec = dt / (uint64_t)frq;
    uint64_t rem = dt % (uint64_t)frq;
    return sec * UINT64_C(1000000) + (rem * UINT64_C(1000000)) / (uint64_t)frq;
}

static inline int c2t_ptr_dram_ok(uint64_t p) {
    return (p >= UINT64_C(0x0A00000000) && p < UINT64_C(0x0A40000000)) ? 1 : 0;
}

static inline volatile Z8C2TimingState *c2t_get_state(uint32_t frq) {
    if (*(const volatile uint32_t *)(uintptr_t)Z8_C2T_SAFE_BYPASS_VA != 0u) {
        return (volatile Z8C2TimingState *)0;
    }
    volatile Z8C2TimingState *st = (volatile Z8C2TimingState *)(uintptr_t)Z8_C2T_STATE_VA;
    if (st->magic != Z8_C2T_MAGIC) {
        volatile uint32_t *w = (volatile uint32_t *)st;
        for (uint32_t i = 0u; i < (sizeof(Z8C2TimingState) / 4u); ++i) w[i] = 0u;
        st->version   = Z8_C2T_VERSION;
        st->enabled   = 1u;
        st->cntfrq_hz = frq;
        st->magic     = Z8_C2T_MAGIC;
    }
    return st;
}

void pb_c2t_on_submit(void *req_ptr) {
    uint32_t frq = 0u;
    uint64_t t0 = c2t_read_cntvct(&frq);
    volatile Z8C2TimingState *st = c2t_get_state(frq);
    if (!st || !req_ptr) return;

    const volatile uint8_t *rq = (const volatile uint8_t *)req_ptr;
    uint32_t slot_id = *(const volatile uint32_t *)(rq + 0x08u);
    volatile Z8C2SlotStats *ss = (slot_id == 31u) ? &st->slot31_animal
                               : (slot_id == 32u) ? &st->slot32_vehicle
                               : (volatile Z8C2SlotStats *)0;
    if (!ss) return;

    uint64_t in_p = *(const volatile uint64_t *)(rq + 0x10u);
    uint64_t img_va = c2t_ptr_dram_ok(in_p) ? *(const volatile uint64_t *)(uintptr_t)in_p : 0u;
    uint32_t dag_mode = *(const volatile uint32_t *)(uintptr_t)(Z8_C2T_DAG_BASE_VA + 0x2Cu);

    /* Mode B: load M1U384.BIN lazily after Slot 29 & redirect Slot 31/32 -> Slot 36 */
    pb_m1_on_submit(req_ptr);

    /* Re-read t0 after potential one-time boot load so frame latency excludes card I/O */
    t0 = c2t_read_cntvct(&frq);
    ss->submits++;
    ss->inflight_t0_cnt   = t0;
    ss->inflight_img_va   = img_va;
    ss->inflight_dag_mode = dag_mode;
    ss->inflight_active   = 1u;
}

void pb_c2t_on_complete(uint32_t cb_code, void *req_ptr) {
    uint32_t frq = 0u;
    uint64_t t1 = c2t_read_cntvct(&frq);
    volatile Z8C2TimingState *st = c2t_get_state(frq);
    if (!st || !req_ptr) return;

    /* Mode B: restore Slot 36 -> 31/32 & populate BOTH Animal + Vehicle out_params */
    uint32_t eff_slot = pb_m1_on_complete(cb_code, req_ptr);

    const volatile uint8_t *rq = (const volatile uint8_t *)req_ptr;
    uint32_t slot_id = *(const volatile uint32_t *)(rq + 0x08u);
    volatile Z8C2SlotStats *ss = (slot_id == 31u) ? &st->slot31_animal
                               : (slot_id == 32u) ? &st->slot32_vehicle
                               : (volatile Z8C2SlotStats *)0;
    if (!ss) {
        st->other_slot_cbs++;
        return;
    }
    if (ss->inflight_active == 0u) {
        st->unmatched_completes++;
        return;
    }

    uint64_t t0 = ss->inflight_t0_cnt;
    uint64_t dt_cnt = (t1 >= t0) ? (t1 - t0) : 0u;
    uint32_t dt_us = (uint32_t)c2t_cnt_to_us(dt_cnt, frq);
    uint32_t dsp_st = *(const volatile uint32_t *)(rq + 0x30u);

    ss->inflight_active = 0u;
    ss->completes++;
    if (dsp_st != 0u) ss->aborts_or_err++;
    ss->last_us = dt_us;
    if (ss->min_us == 0u || dt_us < ss->min_us) ss->min_us = dt_us;
    if (dt_us > ss->max_us) ss->max_us = dt_us;
    ss->sum_us += (uint64_t)dt_us;

    uint32_t seq = st->total_completes;
    st->total_completes = seq + 1u;
    volatile Z8C2RingEntry *re = &st->ring[seq % Z8_C2T_RING_CAP];

    uint64_t out_p = *(const volatile uint64_t *)(rq + 0x18u);
    uint32_t det_cnt = c2t_ptr_dram_ok(out_p) ? (uint32_t)(*(const volatile uint16_t *)(uintptr_t)out_p) : 0u;
    uint32_t sub_cnt = *(const volatile uint32_t *)(uintptr_t)(Z8_C2T_DAG_BASE_VA + 0x30u);
    uint32_t parity  = *(const volatile uint32_t *)(uintptr_t)Z8_C2T_AUTO_PARITY_VA;

    re->seq         = seq + 1u;
    re->slot_id     = eff_slot; /* 36 when Mode B ran, 31/32 when stock ran */
    re->delta_us    = dt_us;
    re->dsp_status  = dsp_st;
    re->dag_mode    = ss->inflight_dag_mode;
    re->auto_parity = parity;
    re->det_count   = det_cnt;
    re->sub_cnt     = sub_cnt;
    re->submit_us   = c2t_cnt_to_us(t0, frq);
    re->done_us     = c2t_cnt_to_us(t1, frq);
    re->in_img_va   = ss->inflight_img_va;
    re->cb_code     = cb_code;
}
