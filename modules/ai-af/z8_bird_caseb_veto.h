/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * z8_bird_caseb_veto.h — Track 1 Pure-Integer Case B Subject-Level Veto Header
 *
 * Drop-in replacement for the vulnerable Case B strong-IPU0 bypass in
 * z8_bird_c2_hybrid.c (lines 1981-2022):
 *
 *   Legacy bug #1 (Backdoor bypass):
 *     allow_strong_bypass = (strong_ipu_subj && (!c2_fresh_neg || mb.c2_top_score >= 400u));
 *     This allowed unconfirmed IPU0 Head>=880 or Body>=840 detections to bypass
 *     Core 2's fresh negative veto whenever c2_top_score was in [400, 549], and
 *     also allowed unilateral IPU0 detections to artificially inflate cstk!
 *
 *   Legacy bug #2 (Premature cstk decrement before veto check):
 *     Decrementing cstk BEFORE checking (cstk < 2u) caused a Core-2-confirmed real
 *     bird at cstk == 2 to be falsely cleared on the very first single-frame
 *     foliage occlusion (2 -> 1 -> veto!).
 *
 * Hard firmware constraints guaranteed by this header:
 *   - Pure C11 integer arithmetic (0 float/double, 0 SIMD/NEON, 0 malloc)
 *   - Zero writable .data / .bss (all functions static inline, constants enum)
 *   - Clean compilation under AArch64 `-mgeneral-regs-only -Oz`
 *
 * Drop-in integration into z8_bird_c2_hybrid.c (lines 1976-2022):
 *
 *   z8_bird_caseb_veto_in_t vin;
 *   vin.subj_veto_en   = ((cf & Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO) != 0u) ? 1u : 0u;
 *   vin.c2_fresh_real  = (age <= max_age && (mb.flags & Z8_BHAF_FLAG_HOLD_ONLY) == 0u) ? 1u : 0u;
 *   vin.c2_has_primary = ((mb.flags & Z8_BHAF_FLAG_C2_CONFIRMED_PRIM) != 0u) ? 1u : 0u;
 *   (so IPU0-only detections with Core 2 empty NEVER falsely set pos=1 or farm cstk)
 *   vin.cstk_in        = st->_pad_fsm[0];
 *   vin.c2_top_score   = mb.c2_top_score;
 *   vin.head_conf      = head_conf;
 *   vin.body_conf      = body_conf;
 *
 *   z8_bird_caseb_veto_out_t vout;
 *   z8_bird_caseb_veto_step(&vin, &vout);
 *   int c2_fresh_real = (int)vin.c2_fresh_real;
 *   int c2_fresh_pos  = (int)vout.c2_fresh_pos;
 *   int c2_fresh_neg  = (int)vout.c2_fresh_neg;
 *   uint8_t cstk      = vout.cstk_out;
 *   st->_pad_fsm[0]   = cstk;
 *   ...
 *   if (vout.veto_subject != 0u) {
 *       bh_clear_entry_parts(e0);
 *       e0->priority_inv = 2u;
 *       *io_final_slot = -1;
 *       ...
 *       ret_flags |= (Z8_BHAF_B1_RET_MUTATED | Z8_BHAF_B1_RET_EYE_VETOED);
 *       return ret_flags;
 *   }
 */

#ifndef Z8_BIRD_CASEB_VETO_H
#define Z8_BIRD_CASEB_VETO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    Z8_CASEB_C2_POS_THR         = 550u, /* Core 2 fresh positive score floor */
    Z8_CASEB_CONFIRM_STREAK_MIN = 2u,   /* Minimum Core-2 confirmations for occlusion immunity */
    Z8_CASEB_CONFIRM_STREAK_MAX = 16u,  /* Saturation cap for cstk */
    Z8_CASEB_STRONG_HEAD_THR    = 880,  /* Legacy IPU0 strong Head threshold (audited only) */
    Z8_CASEB_STRONG_BODY_THR    = 840   /* Legacy IPU0 strong Body threshold (audited only) */
};

enum {
    Z8_CASEB_REASON_NONE             = 0u,
    Z8_CASEB_REASON_VETOED           = (1u << 0), /* Subject-level veto asserted */
    Z8_CASEB_REASON_BACKDOOR_BLOCKED = (1u << 1), /* Strong IPU0 (>=880H/>=840B) blocked from bypass */
    Z8_CASEB_REASON_CONFIRMED_KEEP   = (1u << 2), /* Confirmed bird (cstk>=2) kept across transient neg */
    Z8_CASEB_REASON_C2_POS_INC       = (1u << 3), /* Core 2 fresh positive incremented cstk */
    Z8_CASEB_REASON_C2_NEG_DEC       = (1u << 4), /* Core 2 fresh negative decayed/reset cstk */
    Z8_CASEB_REASON_C2_STALE_HOLD    = (1u << 5), /* Core 2 stale/hold-only: cstk held unchanged */
    Z8_CASEB_REASON_VETO_DISABLED    = (1u << 6)  /* subj_veto_en == 0: veto suppressed by ctrl flag */
};

typedef struct z8_bird_caseb_veto_in {
    uint8_t  subj_veto_en;   /* 1 if Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO is enabled */
    uint8_t  c2_fresh_real;  /* 1 if age <= max_age && !(flags & HOLD_ONLY) */
    uint8_t  c2_has_primary; /* 1 if (flags & Z8_BHAF_FLAG_C2_CONFIRMED_PRIM) != 0 */
    uint8_t  cstk_in;        /* Previous Core-2 confirmation streak (st->_pad_fsm[0]) */
    uint16_t c2_top_score;   /* Core 2 top score in [0, 1000] */
    int32_t  head_conf;      /* IPU0 Bird Head confidence (0 if absent) */
    int32_t  body_conf;      /* IPU0 Bird Body confidence (0 if absent) */
} z8_bird_caseb_veto_in_t;

typedef struct z8_bird_caseb_veto_out {
    uint8_t  c2_fresh_pos;        /* 1 if Core 2 fresh positive */
    uint8_t  c2_fresh_neg;        /* 1 if Core 2 fresh negative (<550 & !has_primary) */
    uint8_t  strong_ipu_subj;     /* 1 if Head>=880 or Body>=840 (telemetry only) */
    uint8_t  allow_strong_bypass; /* Always 0 under fresh Core 2 negative (backdoor removed) */
    uint8_t  veto_subject;        /* 1 => clear entire subject (Eye/Head/Body), slot=-1 */
    uint8_t  cstk_out;            /* Updated Core-2 confirmation streak */
    uint32_t reason_bits;         /* Diagnostic bitmask (Z8_CASEB_REASON_*) */
} z8_bird_caseb_veto_out_t;

/* Pure-integer Case B subject-level veto evaluator.
 *
 * Guarantees:
 *   1. When subj_veto_en == 1, c2_fresh_neg == 1 (c2_top_score < 550 && !c2_has_primary),
 *      and cstk_in < 2: veto_subject is ALWAYS 1 (100% interception across all
 *      head_conf in [0..999] and body_conf in [0..999]), and cstk_out is reset to 0.
 *   2. When cstk_in >= 2 (Core-2-confirmed real bird): transient c2_fresh_neg NEVER
 *      triggers veto_subject (0 false clears on brief foliage occlusion), and cstk
 *      decays gracefully by 1.
 *   3. Unilateral IPU0 strong_ipu_subj NEVER increments cstk and NEVER bypasses a
 *      fresh Core 2 negative.
 */
static inline void z8_bird_caseb_veto_step(
    const z8_bird_caseb_veto_in_t *in,
    z8_bird_caseb_veto_out_t *out)
{
    uint8_t fresh;
    uint8_t pos;
    uint8_t neg;
    uint8_t strong_head;
    uint8_t strong_body;
    uint8_t strong_subj;
    uint8_t cstk_prev;
    uint8_t confirmed;
    uint8_t veto;
    uint8_t cstk_next;
    uint32_t reason;

    if (in == (const z8_bird_caseb_veto_in_t *)0 ||
        out == (z8_bird_caseb_veto_out_t *)0) {
        return;
    }

    fresh = (in->c2_fresh_real != 0u) ? 1u : 0u;
    pos = (fresh != 0u &&
           (in->c2_has_primary != 0u ||
            in->c2_top_score >= (uint16_t)Z8_CASEB_C2_POS_THR))
              ? 1u
              : 0u;
    neg = (fresh != 0u &&
           in->c2_has_primary == 0u &&
           in->c2_top_score < (uint16_t)Z8_CASEB_C2_POS_THR)
              ? 1u
              : 0u;

    strong_head = (in->head_conf >= (int32_t)Z8_CASEB_STRONG_HEAD_THR) ? 1u : 0u;
    strong_body = (in->body_conf >= (int32_t)Z8_CASEB_STRONG_BODY_THR) ? 1u : 0u;
    strong_subj = (strong_head != 0u || strong_body != 0u) ? 1u : 0u;

    cstk_prev = in->cstk_in;
    if (cstk_prev > (uint8_t)Z8_CASEB_CONFIRM_STREAK_MAX) {
        cstk_prev = (uint8_t)Z8_CASEB_CONFIRM_STREAK_MAX;
    }
    confirmed = (cstk_prev >= (uint8_t)Z8_CASEB_CONFIRM_STREAK_MIN) ? 1u : 0u;

    veto = 0u;
    cstk_next = cstk_prev;
    reason = Z8_CASEB_REASON_NONE;

    if (pos != 0u) {
        if (cstk_next < (uint8_t)Z8_CASEB_CONFIRM_STREAK_MAX) {
            cstk_next = (uint8_t)(cstk_next + 1u);
        }
        reason |= Z8_CASEB_REASON_C2_POS_INC;
    } else if (neg != 0u) {
        if (in->subj_veto_en == 0u) {
            reason |= Z8_CASEB_REASON_VETO_DISABLED;
            if (cstk_next > 0u) {
                cstk_next = (uint8_t)(cstk_next - 1u);
                reason |= Z8_CASEB_REASON_C2_NEG_DEC;
            }
        } else if (confirmed == 0u) {
            /* Unconfirmed target + fresh Core 2 negative => authoritative veto!
             * No Head>=880 / Body>=840 bypass allowed regardless of c2_top_score < 550. */
            veto = 1u;
            cstk_next = 0u;
            reason |= Z8_CASEB_REASON_VETOED | Z8_CASEB_REASON_C2_NEG_DEC;
            if (strong_subj != 0u) {
                reason |= Z8_CASEB_REASON_BACKDOOR_BLOCKED;
            }
        } else {
            /* Core-2-confirmed real bird (cstk_prev >= 2) under transient occlusion:
             * preserve tracking continuity (veto = 0) and decay streak by 1. */
            veto = 0u;
            cstk_next = (uint8_t)(cstk_prev - 1u);
            reason |= Z8_CASEB_REASON_CONFIRMED_KEEP | Z8_CASEB_REASON_C2_NEG_DEC;
        }
    } else {
        /* Core 2 stale / hold-only: hold confirmation streak without unilateral IPU0 inflation. */
        reason |= Z8_CASEB_REASON_C2_STALE_HOLD;
    }

    out->c2_fresh_pos        = pos;
    out->c2_fresh_neg        = neg;
    out->strong_ipu_subj     = strong_subj;
    out->allow_strong_bypass = 0u;
    out->veto_subject        = veto;
    out->cstk_out            = cstk_next;
    out->reason_bits         = reason;
}

/* Explicit-flag convenience wrapper when caller already holds c2_fresh_neg/pos. */
static inline void z8_bird_caseb_veto_eval_explicit(
    uint8_t subj_veto_en,
    uint8_t c2_fresh_neg,
    uint16_t c2_top_score,
    int32_t head_conf,
    int32_t body_conf,
    uint8_t cstk_in,
    z8_bird_caseb_veto_out_t *out)
{
    z8_bird_caseb_veto_in_t in;
    in.subj_veto_en = (subj_veto_en != 0u) ? 1u : 0u;
    if (c2_fresh_neg != 0u) {
        in.c2_fresh_real  = 1u;
        in.c2_has_primary = 0u;
        in.c2_top_score   = (c2_top_score < (uint16_t)Z8_CASEB_C2_POS_THR)
                                ? c2_top_score
                                : (uint16_t)(Z8_CASEB_C2_POS_THR - 1u);
    } else if (c2_top_score >= (uint16_t)Z8_CASEB_C2_POS_THR) {
        in.c2_fresh_real  = 1u;
        in.c2_has_primary = 1u;
        in.c2_top_score   = c2_top_score;
    } else {
        in.c2_fresh_real  = 0u;
        in.c2_has_primary = 0u;
        in.c2_top_score   = c2_top_score;
    }
    in.cstk_in   = cstk_in;
    in.head_conf = head_conf;
    in.body_conf = body_conf;
    z8_bird_caseb_veto_step(&in, out);
}

#ifdef __cplusplus
}
#endif

#endif /* Z8_BIRD_CASEB_VETO_H */
