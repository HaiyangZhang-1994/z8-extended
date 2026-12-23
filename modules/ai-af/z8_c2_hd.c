/* SPDX-License-Identifier: GPL-3.0-only
 * Core 2 HD: enlarged crops of the live view on the second accelerator, shared by every subject that uses Slot 36,
 * and FACE_C2 for people with its bridge into the AF packet.  Scalar C, no data of its own.
 */

#include "z8_c2_hd.h"
#include "z8_nf_shared.h"
#include "z8_ai_ui_abi.h"
#include "z8_async_af_telem.h"
#include "z8_m1_u384_arm64.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_af_b1_abi.h"
#include "z8_subject_select_abi.h"
#include "z8_faceprio_abi.h"
#include "z8_xm6_reid_abi.h"
#include "../face-priority/integration/z8_face_c2_zoom.h"
#include "z8_hd_crop.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BHAF_HOST_TEST)
#define BH_F2_SEC    __attribute__((noinline, section(".core2_hd.text.bhaf_b1")))
#define BH_B1_SEC    __attribute__((noinline, section(".ai_core.r111.bhaf_b1")))
#define BH_FHRT_SEC  __attribute__((noinline, section(".core2_hd.text.bhaf_ppl")))
#define BH_FONT_SEC  __attribute__((noinline, section(".face_ux_font.text.bhaf")))
#define BH_R463_SEC  __attribute__((noinline, section(".r463_ext.bhaf")))
#define BH_LIVE_SEC  __attribute__((noinline, section(".live_extra.bhaf")))
#define BH_LUTM_SEC  __attribute__((noinline, section(".v71r7_lut_menu.bhaf")))
#define BH_NOINLINE  __attribute__((noinline))
#else
#define BH_F2_SEC    __attribute__((noinline))
#define BH_B1_SEC    __attribute__((noinline))
#define BH_FHRT_SEC  __attribute__((noinline))
#define BH_FONT_SEC  __attribute__((noinline))
#define BH_R463_SEC  __attribute__((noinline))
#define BH_LIVE_SEC  __attribute__((noinline))
#define BH_LUTM_SEC  __attribute__((noinline))
#define BH_NOINLINE  __attribute__((noinline))
#endif

#ifndef Z8_BHAF_HOST_TEST
extern int32_t  m1_rom_open(const char *path, uint32_t flags, uint32_t attr);
extern uint32_t m1_rom_close(int32_t fd);
extern uint32_t m1_rom_read(int32_t fd, void *dst, uint32_t n, uint32_t *got);
extern int      m1_rom_civac(void *addr, uint32_t bytes);
extern uint32_t m1_rom_arm2dsp(uint32_t win, uint64_t arm_va, uint32_t *out_dsp);
extern int      z8_faceprio_worker_start_once(void);
extern void     z8_fhb1_reset_on_arm(void);
extern void     z8_fhb1_on_disarm_req(void);
extern int      z8_xm6_c2_submit_slot36_sync(
    uint32_t req_dsp_va, uint32_t resp_dsp_va,
    void *req_arm_va, void *resp_arm_va,
    uint32_t *out_us, uint32_t *out_dsp_status
);
extern int      z8_xm6_c2_submit_slot29_sync(
    uint64_t s29_in_param_arm_va,
    uint32_t *out_us, uint32_t *out_dsp_status
);
extern int      z8_fp_bird_copy_strip_nv12_hd(
    uint32_t  expect_tap_seq,
    int32_t   src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
    uint32_t  dst_w,  uint32_t dst_h,
    int32_t   strip_y0, int32_t strip_h,
    uint8_t  *out_y,  uint8_t *out_uv,
    uint32_t *out_hold_us
);
extern int      z8_fp_bird_snapshot_l0(
    uint32_t *out_seq, uint32_t *out_w, uint32_t *out_h,
    uint32_t *out_cv_fid, int32_t *out_cv_w, int32_t *out_cv_h
);
extern uint8_t *z8_fp_bird_get_strip_scratch(void);
#endif

static inline int32_t bh_abs32(int32_t v) { return (v < 0) ? -v : v; }
static inline int32_t bh_max32(int32_t a, int32_t b) { return (a > b) ? a : b; }
static inline int32_t bh_clamp32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static BH_LUTM_SEC void bh_zero(void *dst, uint32_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) p[i] = 0u;
}

/* Convert raw IEEE-754 binary32 bits to positive Q24 integer (0 FP instructions!). */
BH_R463_SEC uint32_t z8_bhaf_f32_bits_to_q24(uint32_t bits) {
    if ((bits & 0x80000000u) != 0u) return 0u;
    uint32_t exp = (bits >> 23) & 0xFFu;
    uint32_t man = (bits & 0x7FFFFFu) | 0x800000u; /* 1.mant in Q23 */
    if (exp == 0u || exp == 0xFFu) return 0u;
    int32_t sh = (int32_t)exp - 126;
    if (sh >= 0) {
        if (sh >= 8) return 0xFFFFFFFFu;
        return man << (uint32_t)sh;
    }
    uint32_t rsh = (uint32_t)(-sh);
    if (rsh >= 31u) return 0u;
    return (man + (1u << (rsh - 1u))) >> rsh;
}

static BH_FONT_SEC int bh_contains_tok(const char *buf, uint32_t len, const char *tok, uint32_t tlen) {
    if (!buf || !tok || len < tlen) return 0;
    for (uint32_t i = 0u; i + tlen <= len; ++i) {
        uint32_t k = 0u;
        while (k < tlen && buf[i + k] == tok[k]) ++k;
        if (k == tlen) return 1;
    }
    return 0;
}

BH_B1_SEC
int z8_bhaf_parse_req_flags(
    const char *buf,
    uint32_t    len,
    uint32_t   *out_ctrl_flags,
    uint32_t   *out_zoom_pct
) {
    if (!buf || len == 0u || !out_ctrl_flags || !out_zoom_pct) return 0;
    *out_zoom_pct = 0u;

    if (bh_contains_tok(buf, len, "stage=4", 7u) &&
        (bh_contains_tok(buf, len, "model=bird", 10u) ||
         bh_contains_tok(buf, len, "model=auto", 10u))) {
        uint32_t cf = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_ALLOW_RESCUE |
                      Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_ALLOW_AF_ZONE |
                      Z8_BHAF_CTRL_ADAPTIVE_ZOOM | Z8_BHAF_CTRL_EYE_VETO_V2 |
                      Z8_BHAF_CTRL_STRICT_EYE;
        if (bh_contains_tok(buf, len, "strict_eye=0", 12u)) cf &= ~Z8_BHAF_CTRL_STRICT_EYE;
        if (bh_contains_tok(buf, len, "subj_veto=1", 11u))  cf |= Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
        if (bh_contains_tok(buf, len, "subj_veto=0", 11u))  cf &= ~Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
        if (bh_contains_tok(buf, len, "shadow=1", 8u))  cf |= Z8_BHAF_CTRL_SHADOW_ONLY;
        if (bh_contains_tok(buf, len, "zoom=fix2", 9u)) cf &= ~(Z8_BHAF_CTRL_ADAPTIVE_ZOOM | Z8_BHAF_CTRL_FULL_1X);
        if (bh_contains_tok(buf, len, "zoom=adp", 8u))  { cf |= Z8_BHAF_CTRL_ADAPTIVE_ZOOM; cf &= ~Z8_BHAF_CTRL_FULL_1X; }
        if (bh_contains_tok(buf, len, "zoom=1x", 7u))   { cf &= ~Z8_BHAF_CTRL_ADAPTIVE_ZOOM; cf |= Z8_BHAF_CTRL_FULL_1X; }
        if (bh_contains_tok(buf, len, "veto=0", 6u))    cf &= ~Z8_BHAF_CTRL_EYE_VETO_V2;
        if (bh_contains_tok(buf, len, "veto=1", 6u))    cf |= Z8_BHAF_CTRL_EYE_VETO_V2;
        if (bh_contains_tok(buf, len, "gate830=1", 9u)) { cf |= Z8_BHAF_CTRL_CASE_A_830; cf &= ~Z8_BHAF_CTRL_NO_AUTO_830; }
        if (bh_contains_tok(buf, len, "gate830=0", 9u)) { cf &= ~Z8_BHAF_CTRL_CASE_A_830; cf |= Z8_BHAF_CTRL_NO_AUTO_830; }

        uint32_t zp = 0u;
        for (uint32_t zi = 0u; zi + 10u <= len; ++zi) {
            if (buf[zi+0]=='z' && buf[zi+1]=='o' && buf[zi+2]=='o' && buf[zi+3]=='m' &&
                buf[zi+4]=='_' && buf[zi+5]=='p' && buf[zi+6]=='c' && buf[zi+7]=='t' && buf[zi+8]=='=') {
                uint32_t v = 0u;
                for (uint32_t dk = zi + 9u; dk < len && buf[dk] >= '0' && buf[dk] <= '9'; ++dk) {
                    v = v * 10u + (uint32_t)(buf[dk] - '0');
                }
                if (v >= 20u && v <= 100u) zp = v;
                break;
            }
        }
        *out_ctrl_flags = cf;
        *out_zoom_pct   = zp;
        return 1;
    }
    if (bh_contains_tok(buf, len, "stage=4", 7u) &&
        bh_contains_tok(buf, len, "model=face", 10u)) {
        uint32_t cf = Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_PEOPLE_BENCH |
                      Z8_BHAF_CTRL_RUN_BODYNP | Z8_BHAF_CTRL_PEOPLE_DEADLINE |
                      Z8_BHAF_CTRL_ASYNC_SPLIT;
        if (bh_contains_tok(buf, len, "bodynp=0", 8u))      cf &= ~Z8_BHAF_CTRL_RUN_BODYNP;
        if (bh_contains_tok(buf, len, "deadline=0", 10u))   cf &= ~Z8_BHAF_CTRL_PEOPLE_DEADLINE;
        if (bh_contains_tok(buf, len, "force_zoom=1", 12u)) cf |= Z8_BHAF_CTRL_FORCE_ZOOM;
        if (bh_contains_tok(buf, len, "async_split=0", 13u)) cf &= ~Z8_BHAF_CTRL_ASYNC_SPLIT;
        uint32_t zp = 0u;
        for (uint32_t zi = 0u; zi + 10u <= len; ++zi) {
            if (buf[zi+0]=='z' && buf[zi+1]=='o' && buf[zi+2]=='o' && buf[zi+3]=='m' &&
                buf[zi+4]=='_' && buf[zi+5]=='p' && buf[zi+6]=='c' && buf[zi+7]=='t' && buf[zi+8]=='=') {
                uint32_t v = 0u;
                for (uint32_t dk = zi + 9u; dk < len && buf[dk] >= '0' && buf[dk] <= '9'; ++dk) {
                    v = v * 10u + (uint32_t)(buf[dk] - '0');
                }
                if (v >= 20u && v <= 100u) zp = v;
                break;
            }
        }
        *out_ctrl_flags = cf;
        *out_zoom_pct   = zp;
        return 1;
    }
    if (bh_contains_tok(buf, len, "stage=0", 7u)) {
        *out_ctrl_flags = Z8_BHAF_CTRL_DISARM_REQ;
        return -1;
    }
    return 0;
}

BH_LUTM_SEC uint32_t z8_bhaf_deadline_sleep_ms(
    uint64_t start_us,
    uint64_t end_us,
    uint32_t target_period_us,
    uint32_t min_yield_ms
) {
    if (min_yield_ms < 1u) min_yield_ms = 1u;
    if (target_period_us < 1000u) return min_yield_ms;
    uint32_t max_ms = (target_period_us + 999u) / 1000u;
    if (max_ms < min_yield_ms) max_ms = min_yield_ms;

    /* Unsigned modular subtraction is exact across 64-bit wrap-around! */
    uint64_t elapsed_us = end_us - start_us;
    /* Guard against non-monotonic backward clock glitch (> 60 s impossible for single tick) */
    if (elapsed_us > UINT64_C(60000000)) {
        return max_ms;
    }
    if (elapsed_us >= (uint64_t)target_period_us) {
        return min_yield_ms;
    }
    uint32_t rem_us = target_period_us - (uint32_t)elapsed_us;
    uint32_t rem_ms = (rem_us + 500u) / 1000u;
    if (rem_ms < min_yield_ms) rem_ms = min_yield_ms;
    if (rem_ms > max_ms)       rem_ms = max_ms;
    return rem_ms;
}

/* ============================================================================
 * FACE_C2 into the AF packet (Hook B1)
 * ============================================================================ */

static void bh_clear_entry_parts(z8_af_subject_entry_t *e) {
    e->face.detect_status = 8u; e->head.detect_status = 8u;
    e->eye_left.detect_status = 8u; e->eye_right.detect_status = 8u;
    e->body_alt.detect_status = 8u; e->body.detect_status = 8u;
}

static BH_LIVE_SEC void bh_set_part_scaled(
    z8_af_subject_part_t *p, int16_t cx384, int16_t cy256, int16_t w384, int16_t h256,
    int32_t fw, int32_t fh, uint16_t sc
) {
    int32_t cx = ((int32_t)cx384 * fw + 192) / 384;
    int32_t cy = ((int32_t)cy256 * fh + 128) / 256;
    int32_t w  = ((int32_t)w384  * fw + 192) / 384;
    int32_t h  = ((int32_t)h256  * fh + 128) / 256;
    if (w < 12) w = 12;
    if (h < 12) h = 12;
    p->detect_status = 1u;
    p->cx   = (int16_t)bh_clamp32(cx, 0, fw - 1);
    p->cy   = (int16_t)bh_clamp32(cy, 0, fh - 1);
    p->w    = (int16_t)bh_clamp32(w, 12, fw);
    p->h    = (int16_t)bh_clamp32(h, 12, fh);
    p->conf = (int32_t)sc;
}

static BH_LIVE_SEC uint64_t bh_now_us_safe(void) {
#ifndef Z8_BHAF_HOST_TEST
    uint64_t cnt = 0u, frq = 0u;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0" : "=r"(cnt), "=r"(frq));
    uint32_t f = (uint32_t)frq;
    if (f == 0u) f = 24000000u;
    return (cnt / (uint64_t)f) * UINT64_C(1000000) + ((cnt % (uint64_t)f) * UINT64_C(1000000)) / (uint64_t)f;
#else
    return 0u;
#endif
}

/* Lock-free seqlock reader for 'FC2Z' mailbox (self-contained inside ai-af for zero cross-module link deps) */
static int bh_fc2z_mbox_read(const volatile z8_fc2z_mbox_t *src, z8_fc2z_mbox_t *out) {
    if (!src || !out) return 0;
    for (uint32_t t = 0u; t < 2u; ++t) {
        uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u || s1 == 0u) return 0;
        const volatile uint32_t *sp = (const volatile uint32_t *)src;
        uint32_t *dp = (uint32_t *)out;
        for (uint32_t i = 0u; i < (uint32_t)(sizeof(z8_fc2z_mbox_t) / 4u); ++i) dp[i] = sp[i];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (s1 == __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE)) return 1;
    }
    return 0;
}

static BH_R463_SEC int bh_fc2z_eye_geom_ok(
    int32_t ecx, int32_t ecy, int32_t ew, int32_t eh,
    int32_t fcx, int32_t fcy, int32_t fw_cv, int32_t fh_cv
) {
    if (fw_cv < 6 || fh_cv < 6 || ew <= 0 || eh <= 0) return 0;
    int32_t dx = bh_abs32(ecx - fcx);
    int32_t dy = bh_abs32(ecy - fcy);
    if (dx > (fw_cv >> 1) + 2 || dy > (fh_cv >> 1) + 2) return 0;
    int32_t flong = bh_max32(fw_cv, fh_cv);
    int32_t elong = bh_max32(ew, eh);
    if (elong * 10 > flong * 7) return 0;
    return 1;
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BHAF_HOST_TEST)
#define BH_J4_AUX_SEC __attribute__((noinline, section(".core2_hd_aux.j4")))
#else
#define BH_J4_AUX_SEC
#endif

static inline void bh_asy1_inc(volatile uint32_t *p) {
    if (p) {
        __atomic_store_n((uint32_t *)p,
                         __atomic_load_n((const uint32_t *)p, __ATOMIC_RELAXED) + 1u,
                         __ATOMIC_RELAXED);
    }
}

static inline void bh_asy1_bump_drop_byte(volatile z8_async_af_telem_t *asy, uint32_t shift) {
    if (!asy) return;
    uint32_t v = __atomic_load_n((const uint32_t *)&asy->ppl_fc2z_b1_drop_packed, __ATOMIC_RELAXED);
    uint32_t b = (v >> shift) & 0xFFu;
    if (b < 255u) {
        v = (v & ~(0xFFu << shift)) | ((b + 1u) << shift);
        __atomic_store_n((uint32_t *)&asy->ppl_fc2z_b1_drop_packed, v, __ATOMIC_RELAXED);
    }
}

BH_J4_AUX_SEC
void z8_asy1_bump_b1_funnel(int non_shadow) {
    volatile z8_async_af_telem_t *asy = z8_asy1_get();
    if (!asy) return;
    bh_asy1_inc(&asy->ppl_b1_hook_calls);
    if (non_shadow) bh_asy1_inc(&asy->ppl_b1_non_shadow_calls);
}

static BH_J4_AUX_SEC int bh_fc2z_apply_eye(
    z8_af_subject_entry_t *e0,
    const z8_fc2z_person_out_t *po,
    int32_t fw,
    int32_t fh,
    volatile z8_async_af_telem_t *asy
) {
    int has_l = ((po->flags & Z8_FC2Z_PFL_HAS_LEYE) != 0u) &&
                bh_fc2z_eye_geom_ok(po->leye_cv_cx, po->leye_cv_cy, po->leye_cv_w, po->leye_cv_h,
                                    po->face_cv_cx, po->face_cv_cy, po->face_cv_w, po->face_cv_h);
    int has_r = ((po->flags & Z8_FC2Z_PFL_HAS_REYE) != 0u) &&
                bh_fc2z_eye_geom_ok(po->reye_cv_cx, po->reye_cv_cy, po->reye_cv_w, po->reye_cv_h,
                                    po->face_cv_cx, po->face_cv_cy, po->face_cv_w, po->face_cv_h);
    if (!has_l && !has_r) {
        if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_geom_rejects);
        return -1;
    }
    if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_geom_ok);
    int use_r = (!has_l) ? 1 : 0;
    z8_af_subject_part_t *ep = use_r ? &e0->eye_right : &e0->eye_left;
    if (use_r) bh_set_part_scaled(ep, po->reye_cv_cx, po->reye_cv_cy, po->reye_cv_w, po->reye_cv_h, fw, fh, po->eye_score);
    else       bh_set_part_scaled(ep, po->leye_cv_cx, po->leye_cv_cy, po->leye_cv_w, po->leye_cv_h, fw, fh, po->eye_score);
    int32_t fl_w = bh_max32(12, (14 * fw + 192) / 384);
    int32_t fl_h = bh_max32(12, (14 * fh + 128) / 256);
    if (ep->w < fl_w) ep->w = (int16_t)fl_w;
    if (ep->h < fl_h) ep->h = (int16_t)fl_h;
    return use_r ? 3 : 2;
}

BH_F2_SEC
uint32_t z8_fc2z_b1_apply_with_state(
    volatile void *fc2z_state_void,
    void          *pkt_void,
    int32_t       *io_final_slot,
    int32_t        fw,
    int32_t        fh,
    uint32_t       ref_fid,
    int            pan_now
) {
    volatile z8_async_af_telem_t *asy = z8_asy1_get();
    if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_entries);
    if (!fc2z_state_void || !pkt_void || !io_final_slot || fw <= 0 || fh <= 0) return 0u;
    const volatile z8_fc2z_state_t *fc = (const volatile z8_fc2z_state_t *)fc2z_state_void;
    if (__atomic_load_n(&fc->magic, __ATOMIC_ACQUIRE) != Z8_FC2Z_MAGIC ||
        __atomic_load_n(&fc->version, __ATOMIC_RELAXED) != Z8_FC2Z_VERSION ||
        __atomic_load_n(&fc->enabled, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&fc->active, __ATOMIC_ACQUIRE) == 0u) {
        return 0u;
    }

    z8_fc2z_mbox_t snap;
    if (!bh_fc2z_mbox_read(&fc->mbox, &snap) || !snap.active || snap.person_count == 0u) return 0u;
    if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_mbox_valid);

    /* j4 P0 fix: Nikon CV_GYRO_STATE reads 1 (PAN) during AF-ON focus search even on a tripod.
     * Mirror z8_bhaf_b1_apply_with_state: tighten max_age under pan_now (2 vs 6) instead of aborting! */
    int32_t max_age = pan_now ? 2 : 6;
    int32_t age = (int32_t)(ref_fid - snap.frame_id);
    if (age < -2 || age > max_age) {
        bh_asy1_bump_drop_byte(asy, 16u);
        return 0u;
    }
    if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_age_ok);

    z8_af_subject_packet_t *pkt = (z8_af_subject_packet_t *)pkt_void;
    z8_af_subject_entry_t  *e0  = &pkt->entries[0];
    int32_t cur_slot = *io_final_slot;

    /* Never overwrite a native eye lock (slots 2/3) or non-human subjects (birds/animals/vehicles) */
    if (cur_slot == 2 || cur_slot == 3) {
        bh_asy1_bump_drop_byte(asy, 0u);
        return 0u;
    }
    /* Never overwrite a native eye lock (slots 2/3) or non-human subjects (birds/animals/vehicles).
     * Nikon ROM 0x410FAC20 maps aux_code 0..7 -> subject_type via LUT 0x0A029D72D0 {0,1,1,2,2,2,2,3}:
     *   - Native Nikon ROM Human: subject_type == 0 (aux_code == 0)
     *   - B1 synthetic Human (b1_populate_entry_from_db / Path B): subject_type == 1, aux_code == 0 or Z8_CAT_FACE_IND
     *   - Native Animal (1,1) / Bird (1,2) / Vehicle (2,3..6) / B1 Animal (2,0) / B1 Vehicle (3,*): REJECT! */
    if (cur_slot >= 0 && cur_slot != 4) {
        int is_human_e0 = (e0->subject_type == 0u) ||
                          (e0->subject_type == 1u &&
                           (e0->aux_code == 0u || e0->aux_code == (uint32_t)Z8_CAT_FACE_IND));
        if (!is_human_e0) {
            bh_asy1_bump_drop_byte(asy, 8u);
            return 0u;
        }
    }

    uint32_t n_p = (snap.person_count > 2u) ? 2u : (uint32_t)snap.person_count;
    const z8_fc2z_person_out_t *po = (const z8_fc2z_person_out_t *)0;

    if (cur_slot >= 0 && cur_slot != 4) {
        /* Path A: Existing native person (Face/Head/Body) -> refine to Eye when spatially matched */
        const z8_af_subject_part_t *sp = (cur_slot == 0) ? &e0->face
                                       : (cur_slot == 1) ? &e0->head : &e0->body;
        if (sp->detect_status == 8u || sp->w <= 0 || sp->h <= 0) {
            bh_asy1_bump_drop_byte(asy, 24u);
            return 0u;
        }
        int32_t sp_cx384 = ((int32_t)sp->cx * 384 + (fw >> 1)) / fw;
        int32_t sp_cy256 = ((int32_t)sp->cy * 256 + (fh >> 1)) / fh;
        int32_t sp_w384  = ((int32_t)sp->w  * 384 + (fw >> 1)) / fw;
        int32_t sp_h256  = ((int32_t)sp->h  * 256 + (fh >> 1)) / fh;
        for (uint32_t i = 0u; i < n_p; ++i) {
            const z8_fc2z_person_out_t *cand = &snap.persons[i];
            if ((cand->flags & Z8_FC2Z_PFL_HAS_FACE) == 0u) continue;
            if ((cand->flags & (Z8_FC2Z_PFL_HAS_LEYE | Z8_FC2Z_PFL_HAS_REYE)) == 0u) continue;
            if (cand->eye_score < 180u) continue;
            int gid_ok = (cand->matched_gid >= 0 && cand->matched_gid == e0->group_id);
            int32_t dx = bh_abs32((int32_t)cand->face_cv_cx - sp_cx384);
            int32_t dy = bh_abs32((int32_t)cand->face_cv_cy - sp_cy256);
            int sp_ok  = (dx <= ((sp_w384 * 7) >> 3) + 14 && dy <= ((sp_h256 * 7) >> 3) + 14);
            if (gid_ok || sp_ok) { po = cand; break; }
        }
        if (!po) {
            bh_asy1_bump_drop_byte(asy, 24u);
            return 0u;
        }
        if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_subj_matched);

        int eye_slot = bh_fc2z_apply_eye(e0, po, fw, fh, asy);
        if (eye_slot < 0) return 0u;
        *io_final_slot = eye_slot;
        if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_eye_refines);
        return Z8_FC2Z_B1_RET_MUTATED | Z8_FC2Z_B1_RET_EYE_REFINED | Z8_FC2Z_B1_RET_SKIP_DOWNSTREAM_SHRINK;
    }

    /* Path B: Native PCNNP700 missed completely (cur_slot < 0 or Unknown 4, e.g. K19 blur / BA180 RC1)
     * -> Inject rescued Face (and geometrically validated Eye if present) into pkt->entries[0]! */
    for (uint32_t i = 0u; i < n_p; ++i) {
        const z8_fc2z_person_out_t *cand = &snap.persons[i];
        if ((cand->flags & Z8_FC2Z_PFL_HAS_FACE) != 0u &&
            cand->face_score >= 220u &&
            cand->face_cv_w >= 6 && cand->face_cv_h >= 6) {
            if (!po || cand->face_score > po->face_score) po = cand;
        }
    }
    if (!po) {
        bh_asy1_bump_drop_byte(asy, 24u);
        return 0u;
    }
    if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_subj_matched);

    if (pkt->entry_count == 0u) pkt->entry_count = 1u;
    bh_clear_entry_parts(e0);
    e0->group_id     = (po->matched_gid >= 0) ? po->matched_gid : 29;
    e0->priority_inv = 0u;
    e0->subject_type = 1u; /* People */
    e0->aux_code     = (uint32_t)Z8_CAT_FACE_IND;
    bh_set_part_scaled(&e0->face, po->face_cv_cx, po->face_cv_cy, po->face_cv_w, po->face_cv_h, fw, fh, po->face_score);
    int32_t new_slot = 0; /* Face fallback */
    uint32_t ret = Z8_FC2Z_B1_RET_MUTATED | Z8_FC2Z_B1_RET_RC1_RESCUED;

    if ((po->flags & (Z8_FC2Z_PFL_HAS_LEYE | Z8_FC2Z_PFL_HAS_REYE)) != 0u && po->eye_score >= 180u) {
        int eye_slot = bh_fc2z_apply_eye(e0, po, fw, fh, asy);
        if (eye_slot >= 0) {
            new_slot = eye_slot;
            ret |= Z8_FC2Z_B1_RET_EYE_REFINED | Z8_FC2Z_B1_RET_SKIP_DOWNSTREAM_SHRINK;
        }
    }
    uint64_t t_now = bh_now_us_safe();
    if (t_now != 0u) pkt->timestamp = t_now;
    *io_final_slot = new_slot;
    if (asy) bh_asy1_inc(&asy->ppl_fc2z_b1_rescues);
    return ret;
}

BH_J4_AUX_SEC
uint32_t z8_fc2z_b1_apply(
    void    *pkt_void,
    int32_t *io_final_slot,
    int32_t  fw,
    int32_t  fh,
    uint32_t ref_fid,
    int      pan_now
) {
#ifndef Z8_BHAF_HOST_TEST
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) return 0u;
    volatile z8_fc2z_state_t *fc = (volatile z8_fc2z_state_t *)(uintptr_t)Z8_FC2Z_STATE_VA;
    return z8_fc2z_b1_apply_with_state(fc, pkt_void, io_final_slot, fw, fh, ref_fid, pan_now);
#else
    (void)pkt_void; (void)io_final_slot; (void)fw; (void)fh; (void)ref_fid; (void)pan_now;
    return 0u;
#endif
}

/* ============================================================================
 * Runtime: arming, bundle, crop, Slot 36
 * ============================================================================ */

#ifndef Z8_BHAF_HOST_TEST

static BH_NOINLINE void bh_civac(void *addr, uint32_t bytes) {
    if (!addr || !bytes) return;
    uintptr_t s = (uintptr_t)addr & ~(uintptr_t)63u;
    uintptr_t e = ((uintptr_t)addr + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u;
    uint8_t *cur = (uint8_t *)s;
    uintptr_t rem = e - s;
    while (rem > 0u) {
        uint32_t n = (rem > 0x80000u) ? 0x80000u : (uint32_t)rem;
        (void)m1_rom_civac(cur, n);
        cur += n; rem -= n;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t bh_read_subj_mode(void) {
    uint32_t pv = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
    uintptr_t va = (pv != 0u) ? (uintptr_t)Z8_DRAM_VIDEO_SUBJ_DETECT_VA
                              : (uintptr_t)Z8_DRAM_PHOTO_SUBJ_DETECT_VA;
    return *(const volatile uint32_t *)va & 0x0Fu;
}

volatile z8_bhaf_state_t *z8_c2_hd_state(void) {
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) {
        return (volatile z8_bhaf_state_t *)0;
    }
    volatile z8_bhaf_state_t *st = (volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA;
    if (st->magic != Z8_BHAF_MAGIC || st->version != Z8_BHAF_VERSION) {
        bh_zero((void *)(uintptr_t)st, (uint32_t)sizeof(z8_bhaf_state_t));
        z8_bafsm_init((z8_bafsm_state_t *)(uintptr_t)&st->bafsm);
        st->version = Z8_BHAF_VERSION;
        st->magic   = Z8_BHAF_MAGIC;
    }
    return st;
}

static int bh_str_eq_n(const volatile char *a, const char *b, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

__attribute__((weak))
uint32_t z8_c2_req_reload_epoch(char *out_drive, char *out_name, uint32_t name_cap) {
    (void)out_drive; (void)out_name; (void)name_cap;
    return 0u;
}

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BHAF_HOST_TEST)
__attribute__((noinline, section(".reserve_font_b.bhaf_menu")))
#else
BH_NOINLINE
#endif
static void bh_apply_menu_c2_mode(volatile z8_bhaf_state_t *st, uint32_t c2_mode) {
    if (!st) return;
    const uint32_t bird_flags =
        Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_RUN_BIRD |
        Z8_BHAF_CTRL_ALLOW_RESCUE | Z8_BHAF_CTRL_ALLOW_XED | Z8_BHAF_CTRL_ALLOW_AF_ZONE |
        Z8_BHAF_CTRL_ADAPTIVE_ZOOM | Z8_BHAF_CTRL_EYE_VETO_V2 |
        Z8_BHAF_CTRL_STRICT_EYE | Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO;
    const uint32_t ppl_flags =
        Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_PEOPLE_BENCH |
        Z8_BHAF_CTRL_RUN_BODYNP | Z8_BHAF_CTRL_PEOPLE_DEADLINE | Z8_BHAF_CTRL_ASYNC_SPLIT;

    uint32_t want_cf = 0u;
    if (c2_mode == Z8_AF_C2_AUTO) {
        want_cf = bird_flags | ppl_flags;
    } else if (c2_mode == Z8_AF_C2_BIRDS) {
        want_cf = bird_flags;
    } else if (c2_mode == Z8_AF_C2_PEOPLE) {
        want_cf = ppl_flags;
    }

    if (want_cf != 0u) {
        st->reserved_tail[Z8_BHAF_RT_ZOOM_PCT_OVERRIDE]  = 0u;
        st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US] = 0u;
        st->reserved_tail[Z8_BHAF_RT_EYE_VETO_V2_CNT]    = 0u;
        st->reserved_tail[Z8_BHAF_RT_CC_EYE_NMS_CNT]     = 0u;
        st->last_case_a_gates = 0u;
        st->last_skip_shrinks = 0u;
        z8_bafsm_init((z8_bafsm_state_t *)(uintptr_t)&st->bafsm);
        st->ctrl_flags = want_cf;
        st->last_err   = 0u;
        if ((want_cf & Z8_BHAF_CTRL_PEOPLE_BENCH) != 0u) {
            z8_fhb1_reset_on_arm();
        } else {
            z8_fhb1_on_disarm_req();
        }
        (void)z8_faceprio_worker_start_once();
    } else {
        if ((st->ctrl_flags & Z8_BHAF_CTRL_ARMED) != 0u) {
            st->ctrl_flags = Z8_BHAF_CTRL_DISARM_REQ;
        }
        st->active     = 0u;
        st->mbox.flags = 0u;
        z8_fhb1_on_disarm_req();
        if (c2_mode == Z8_AF_C2_AUTO480) {
            (void)z8_faceprio_worker_start_once();
        }
    }
}

BH_F2_SEC
void z8_bhaf_poll_hil_arm(void) {
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) return;
    volatile z8_bhaf_state_t *st = z8_c2_hd_state();
    if (!st) return;
    volatile Z8NfControlState *nfc = z8_nf_ctrl();
    int nfc_ready = (nfc && __atomic_load_n(&nfc->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC) ? 1 : 0;
    if (nfc_ready && __atomic_load_n(&nfc->safe_bypass, __ATOMIC_ACQUIRE) != 0u) {
        if ((st->ctrl_flags & Z8_BHAF_CTRL_ARMED) != 0u) {
            st->ctrl_flags = Z8_BHAF_CTRL_DISARM_REQ;
            st->active     = 0u;
            st->mbox.flags = 0u;
            z8_fhb1_on_disarm_req();
        }
        return;
    }

    char drv = 'A';
    char fn[24];
    bh_zero(fn, (uint32_t)sizeof(fn));
    uint32_t fgen = z8_c2_req_reload_epoch(&drv, fn, (uint32_t)sizeof(fn));
    int check_req = 0;
    if (fgen == 0u) {
        /* Standalone clean build (no USB hot-reload): probe M1DIAG.REQ once after boot, then latch. */
        if (st->last_hil_gen == 0u) {
            st->last_hil_gen = 0xFFFFFFFFu;
            check_req = 1;
        }
    } else if (bh_str_eq_n(fn, "M1DIAG.REQ", 11u) && st->last_hil_gen != fgen) {
        st->last_hil_gen = fgen;
        check_req = 1;
    }

    if (check_req) {
        char path[32] = "A:\\FWEXT\\M1DIAG.REQ";
        if (drv == 'B') path[0] = 'B';
        int32_t fd = m1_rom_open(path, 0u, 0x20u);
        if ((uint32_t)fd != 0x7FFF0000u && fd >= 0) {
            char buf[256];
            uint32_t got = 0u;
            bh_zero(buf, sizeof(buf));
            bh_civac(buf, 255u);
            uint32_t rrc = m1_rom_read(fd, buf, 255u, &got);
            bh_civac(buf, 255u);
            (void)m1_rom_close(fd);
            if (!rrc && got > 0u) {
                if (got > 255u) got = 255u;
                uint32_t cf = 0u, zp = 0u;
                int prc = z8_bhaf_parse_req_flags(buf, got, &cf, &zp);
                if (prc > 0) {
                    st->reserved_tail[Z8_BHAF_RT_ZOOM_PCT_OVERRIDE]  = zp;
                    st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US] = 0u;
                    st->reserved_tail[Z8_BHAF_RT_EYE_VETO_V2_CNT]    = 0u;
                    st->reserved_tail[Z8_BHAF_RT_CC_EYE_NMS_CNT]     = 0u;
                    st->last_case_a_gates = 0u;
                    st->last_skip_shrinks = 0u;
                    z8_bafsm_init((z8_bafsm_state_t *)(uintptr_t)&st->bafsm);

                    volatile z8_bhaf_bench_ring_t *ring = (volatile z8_bhaf_bench_ring_t *)(uintptr_t)Z8_BHAF_RING_VA;
                    ring->write_idx = 0u;
                    ring->zoom_pct  = zp;
                    ring->version   = Z8_BHAF_RING_VERSION;
                    ring->magic     = Z8_BHAF_RING_MAGIC;

                    st->ctrl_flags = cf;
                    st->last_err   = 0u;
                    if ((cf & Z8_BHAF_CTRL_PEOPLE_BENCH) != 0u) {
                        z8_fhb1_reset_on_arm();
                    }
                    if (nfc_ready) {
                        uint32_t w = __atomic_load_n(&nfc->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
                        __atomic_store_n(&nfc->reserved[Z8_NF_RES_C2_MENU_WORD], w | Z8_NF_C2_BIT_REQ_OVRD, __ATOMIC_RELEASE);
                    }
                    (void)z8_faceprio_worker_start_once();
                    volatile z8_faceprio_state_t *fp = (volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
                    if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
                        fp->flags |= Z8_FP_FLAG_BIRDNP_TAP;
                    }
                    return;
                } else if (prc < 0) {
                    if (nfc_ready) {
                        uint32_t w = __atomic_load_n(&nfc->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
                        __atomic_store_n(&nfc->reserved[Z8_NF_RES_C2_MENU_WORD], w & ~Z8_NF_C2_BIT_REQ_OVRD, __ATOMIC_RELEASE);
                    }
                    st->ctrl_flags = Z8_BHAF_CTRL_DISARM_REQ;
                    st->active     = 0u;
                    st->mbox.flags = 0u;
                    z8_fhb1_on_disarm_req();
                    return;
                }
            }
        }
    }

    /* Native Page 0x5D5 menu-driven Core 2 HD Sub-NPU sync (when no lab M1DIAG.REQ override).
     * k6 Fix 8: store (mep, mode) in dedicated last_coarse_head_sample[Z8_BHAF_MENU_SYNC_IDX]
     * instead of _pad_fsm[1..2], which Hook B1 overwrites with empty_streak=0 on every bird frame! */
    if (nfc_ready) {
        uint32_t c2w = __atomic_load_n(&nfc->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
        if ((c2w & Z8_NF_C2_BIT_REQ_OVRD) == 0u) {
            uint8_t mep  = (uint8_t)z8_nf_c2_word_epoch(c2w);
            uint8_t mode = (uint8_t)z8_nf_c2_word_mode(c2w);
            uint32_t want_sync = ((uint32_t)mep & 0xFFu) | (((uint32_t)mode & 0xFFu) << 8) | (1u << 16);
            if (st->last_coarse_head_sample[Z8_BHAF_MENU_SYNC_IDX] != want_sync) {
                st->last_coarse_head_sample[Z8_BHAF_MENU_SYNC_IDX] = want_sync;
                bh_apply_menu_c2_mode(st, (uint32_t)mode);
            }
        }
    }
}

int z8_bhaf_is_armed(void) {
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) return 0;
    const volatile z8_bhaf_state_t *st = (const volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA;
    if (st->magic != Z8_BHAF_MAGIC || st->version != Z8_BHAF_VERSION) return 0;
    return ((st->ctrl_flags & (Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_DISARM_REQ)) != 0u) ? 1 : 0;
}

/* HD crop platform callbacks (Phase A <150 us + Phase B L1-NEON 64B burst) */
BH_F2_SEC
static int bh_crop_snapshot_l0_cb(void *user, z8_bhc_l0_snap_t *out_snap) {
    (void)user;
    if (!out_snap) return 0;
    return z8_fp_bird_snapshot_l0(
        &out_snap->tap_seq, &out_snap->l0_w, &out_snap->l0_h,
        &out_snap->cv_fid, &out_snap->cv_w, &out_snap->cv_h
    );
}

BH_F2_SEC
static int bh_crop_copy_strip_nv12_cb(
    void     *user,
    uint32_t  expect_tap_seq,
    int32_t   src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
    uint32_t  dst_w,  uint32_t dst_h,
    int32_t   strip_y0, int32_t strip_h,
    uint8_t  *out_y, uint8_t *out_uv,
    uint32_t *out_hold_us
) {
    (void)user;
    return z8_fp_bird_copy_strip_nv12_hd(
        expect_tap_seq, src_x0, src_y0, src_w, src_h,
        dst_w, dst_h, strip_y0, strip_h, out_y, out_uv, out_hold_us
    );
}

BH_F2_SEC
static void bh_crop_civac_cb(void *user, void *addr, uint32_t bytes) {
    (void)user;
    bh_civac(addr, bytes);
}

BH_F2_SEC
static uint64_t bh_crop_now_us_cb(void *user) {
    (void)user;
    return bh_now_us_safe();
}

BH_F2_SEC
void z8_c2_hd_restore_slot29(volatile z8_bhaf_state_t *st) {
    Z8M1U384ArmState *m1 = (Z8M1U384ArmState *)(uintptr_t)Z8_M1_ARM_STATE_VA;
    Z8Core2LoaderExtTelem *ext = (Z8Core2LoaderExtTelem *)(uintptr_t)Z8_C2_EXT_TELEM_VA;
    if (m1->magic != Z8_M1_ARM_MAGIC || !m1->qdata_clobbered) {
        st->ctrl_flags &= ~Z8_BHAF_CTRL_DISARM_REQ;
        st->model_ready = 0u;
        return;
    }
    uint32_t rerr = pb_c2_restore_qdata_now(Z8_M1_RREASON_MANUAL_DISARM);
    if (rerr != Z8_M1_RERR_OK) {
        st->last_err = 0xE100u | rerr;
        return;
    }
    uint64_t raw_s29 = *(const volatile uint64_t *)(uintptr_t)Z8_M1_CORE2_MGR_VA;
    uint64_t s29_va = (raw_s29 >= UINT64_C(0x0E00000000) && raw_s29 < UINT64_C(0x0E80000000))
                    ? (raw_s29 - UINT64_C(0x400000000)) : raw_s29;
    if (s29_va < UINT64_C(0x0A00000000) || s29_va >= UINT64_C(0x0A80000000)) {
        st->last_err = 0xE107u;
        return;
    }
    uint32_t dt_us = 0u, dsp_st = 0xDEADBEEFu;
    int rc = z8_xm6_c2_submit_slot29_sync(s29_va, &dt_us, &dsp_st);
    st->last_dsp_st = dsp_st;
    if (rc == 0 && dsp_st == 0u) {
        m1->qdata_clobbered   = 0u;
        m1->safe_bypass_ping  = 0u;
        m1->active            = 0u;
        m1->rt_inited         = 0u;
        ext->active_model     = Z8_C2_MODEL_NONE;
        ext->restore_pending  = 0u;
        ext->restore_state    = Z8_M1_RESTORE_OK;
        ext->restore_err      = Z8_M1_RERR_OK;
        ext->restore_ok_cnt++;
        ext->restore_slot29_ok++;
        ext->t_restore_slot29_us = dt_us;
        st->restore_ok_cnt++;
        st->model_ready = 0u;
        st->active      = 0u;
        st->ctrl_flags &= ~Z8_BHAF_CTRL_DISARM_REQ;
    } else {
        st->last_err = (uint32_t)(0xE200u | ((uint32_t)(-rc) & 0xFFu));
    }
}

BH_F2_SEC
void z8_c2_hd_cache_bundle_meta(volatile z8_bhaf_state_t *st, const Z8M1U384ArmState *m1, int reset_ring) {
    const volatile uint32_t *bhdr = (const volatile uint32_t *)(uintptr_t)m1->bundle_arm_va;
    uint32_t bver   = bhdr[0x04u / 4u];
    uint32_t n_regs = bhdr[0x18u / 4u];
    uint32_t wh     = bhdr[0x28u / 4u];
    uint32_t in_w   = wh & 0xFFFFu;
    uint32_t in_h   = (wh >> 16) & 0xFFFFu;
    if (in_w < 128u || in_w > 640u || (in_w & 31u) != 0u) in_w = 384u;
    if (in_h < 128u || in_h > 480u || (in_h & 31u) != 0u) in_h = 256u;

    uint32_t fc_cc  = bhdr[0x30u / 4u];
    uint32_t fine_c = fc_cc & 0xFFFFu;
    uint32_t crs_c  = (fc_cc >> 16) & 0xFFFFu;
    if (fine_c < 22u || fine_c > 32u) fine_c = 22u;
    if (crs_c  < 33u || crs_c  > 48u) crs_c  = 33u;

    uint32_t is_p3  = (bver == 6u && n_regs == 6u) ? 1u : 0u;
    uint32_t p3_c   = is_p3 ? ((bhdr[0x74u / 4u] >> 16) & 0xFFFFu) : 0u;
    if (is_p3 && (p3_c < 22u || p3_c > 32u)) p3_c = 22u;

    uint32_t peak_arena = (bver >= 5u && bhdr[0x64u / 4u] >= 0x100000u) ? bhdr[0x64u / 4u] : 0x150600u;
    uint32_t off_coarse = (bver >= 5u && bhdr[0x78u / 4u] != 0u) ? bhdr[0x78u / 4u] : Z8_BHAF_OFF_COARSE_I16;
    uint32_t off_fine   = (bver >= 5u && bhdr[0x7Cu / 4u] != 0u) ? bhdr[0x7Cu / 4u] : Z8_BHAF_OFF_FINE_I16;
    uint32_t sz_fine    = ((fine_c * (in_h >> 4) * (in_w >> 4) * 2u) + 63u) & ~63u;
    uint32_t off_p3     = is_p3 ? ((off_fine + sz_fine + 63u) & ~63u) : 0u;

    st->fine_scale_q24   = z8_bhaf_f32_bits_to_q24(bhdr[0x44u / 4u]);
    st->coarse_scale_q24 = z8_bhaf_f32_bits_to_q24(bhdr[0x48u / 4u]);
    st->reserved_tail[Z8_BHAF_RT_P3_SCALE_Q24]    = is_p3 ? z8_bhaf_f32_bits_to_q24(bhdr[0x68u / 4u]) : 0u;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W]     = in_w;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_H]     = in_h;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_N_REGS]   = is_p3 ? 6u : 5u;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_FINE_C]   = fine_c;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_COARSE_C] = crs_c;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_P3_C]     = p3_c;
    st->reserved_tail[Z8_BHAF_RT_OFF_COARSE]      = off_coarse;
    st->reserved_tail[Z8_BHAF_RT_OFF_FINE]        = off_fine;
    st->reserved_tail[Z8_BHAF_RT_OFF_P3]          = off_p3;
    st->reserved_tail[Z8_BHAF_RT_PEAK_ARENA]      = peak_arena;
    if (reset_ring) {
        st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US] = 0u;
        volatile z8_bhaf_bench_ring_t *ring = (volatile z8_bhaf_bench_ring_t *)(uintptr_t)Z8_BHAF_RING_VA;
        ring->write_idx    = 0u;
        ring->in_w         = in_w;
        ring->in_h         = in_h;
        ring->n_regs       = is_p3 ? 6u : 5u;
        ring->bundle_crc32 = m1->bundle_crc32;
        ring->zoom_pct     = st->reserved_tail[Z8_BHAF_RT_ZOOM_PCT_OVERRIDE];
        ring->version      = Z8_BHAF_RING_VERSION;
        ring->magic        = Z8_BHAF_RING_MAGIC;
    }
}

/* ---- what every bundle of Slot 36 needs ---- */

BH_F2_SEC
int z8_c2_hd_open(volatile z8_bhaf_state_t *st, uint32_t model, uint32_t subj, uint64_t *arena_va) {
    uint64_t pool_base = *(const volatile uint64_t *)(uintptr_t)Z8_M1_DSP_POOL_PTR_VA;
    if (pool_base < UINT64_C(0x0A00000000) || pool_base >= UINT64_C(0x0A80000000)) {
        st->last_err = 1u;
        return -3;
    }
    uint64_t slot3_img_va = pool_base + (uint64_t)Z8_XM6_CORE2_UNUSED_QDATA_OFFSET + (uint64_t)Z8_BHAF_SLOT3_IMG_OFF;

    Z8M1U384ArmState *m1 = (Z8M1U384ArmState *)(uintptr_t)Z8_M1_ARM_STATE_VA;
    Z8Core2LoaderExtTelem *ext = (Z8Core2LoaderExtTelem *)(uintptr_t)Z8_C2_EXT_TELEM_VA;
    if (!m1 || m1->magic != Z8_M1_ARM_MAGIC || !m1->slot29_done) {
        uint64_t raw_s29 = *(const volatile uint64_t *)(uintptr_t)Z8_M1_CORE2_MGR_VA;
        uint64_t s29_va = (raw_s29 >= UINT64_C(0x0E00000000) && raw_s29 < UINT64_C(0x0E80000000))
                        ? (raw_s29 - UINT64_C(0x400000000)) : raw_s29;
        if (s29_va >= UINT64_C(0x0A00000000) && s29_va < UINT64_C(0x0A80000000) &&
            *(const volatile uint32_t *)(uintptr_t)s29_va == Z8_C2_SLOT29_MAGIC_SIZE) {
            if (m1->magic != Z8_M1_ARM_MAGIC) {
                bh_zero(m1, (uint32_t)sizeof(Z8M1U384ArmState));
                m1->version = Z8_M1_ARM_VERSION;
                m1->magic   = Z8_M1_ARM_MAGIC;
            }
            m1->slot29_done = 1u;
        } else {
            st->last_err = 3u;
            return -4;
        }
    }

    if (!m1->active || ext->active_model != model) {
        uint32_t perr = pb_c2_prepare_model(model, subj, slot3_img_va);
        if (perr != Z8_M1_LERR_OK) {
            st->last_err = 0x100u | perr;
            return -5;
        }
        z8_c2_hd_cache_bundle_meta(st, m1, 1);
        st->model_ready = 1u;
    }
    if (st->fine_scale_q24 == 0u || st->coarse_scale_q24 == 0u ||
        st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W] == 0u) {
        z8_c2_hd_cache_bundle_meta(st, m1, 0);
    }

    uint64_t raw_s29 = *(const volatile uint64_t *)(uintptr_t)Z8_M1_CORE2_MGR_VA;
    uint64_t s29_va = (raw_s29 >= UINT64_C(0x0E00000000) && raw_s29 < UINT64_C(0x0E80000000))
                    ? (raw_s29 - UINT64_C(0x400000000)) : raw_s29;
    uint64_t raw_gpriv = *(const volatile uint64_t *)(uintptr_t)(s29_va + 0x38u);
    uint64_t gpriv_va  = (raw_gpriv >= UINT64_C(0x0E00000000) && raw_gpriv < UINT64_C(0x0E80000000))
                       ? (raw_gpriv - UINT64_C(0x400000000)) : raw_gpriv;
    if (gpriv_va < UINT64_C(0x0A00000000) || gpriv_va >= UINT64_C(0x0A80000000)) {
        st->last_err = 0x301u;
        return -6;
    }
    *arena_va = (gpriv_va + 0x18ULL + 63ULL) & ~63ULL;
    return 0;
}

BH_F2_SEC
uint32_t z8_c2_hd_dsp_va(uint64_t arm_va, uint32_t bytes) {
    uint32_t d0 = 0u, d1 = 0u;
    if (m1_rom_arm2dsp(0x60u, arm_va, &d0) != 0u ||
        m1_rom_arm2dsp(0x60u, arm_va + (uint64_t)(bytes - 64u), &d1) != 0u ||
        d0 < 0x40000000u || d1 != d0 + (bytes - 64u)) return 0u;
    return d0;
}

BH_F2_SEC
int z8_c2_hd_crop(volatile z8_bhaf_state_t *st, int32_t x0, int32_t y0, int32_t w, int32_t h,
                  uint32_t in_w, uint32_t in_h, uint8_t *dst, z8_bhc_result_t *res) {
    uint32_t tap_seq = 0u, l0_w = 0u, l0_h = 0u, cv_fid = 0u;
    int32_t cv_fw = 384, cv_fh = 256;
    if (!z8_fp_bird_snapshot_l0(&tap_seq, &l0_w, &l0_h, &cv_fid, &cv_fw, &cv_fh) ||
        l0_w < 384u || l0_h < 256u) {
        st->crop_skips++;
        return 0;
    }
    st->last_l0_w = l0_w;
    st->last_l0_h = l0_h;
    uint8_t *strip_scr = z8_fp_bird_get_strip_scratch();
    if (!strip_scr) { st->crop_skips++; return 0; }

    st->last_crop_x0 = (uint32_t)x0;
    st->last_crop_y0 = (uint32_t)y0;
    st->last_crop_w  = (uint32_t)w;
    st->last_crop_h  = (uint32_t)h;

    uint32_t strip_h = (in_w >= 576u) ? Z8_BHC_ALT_STRIP_H : Z8_BHC_DEFAULT_STRIP_H;
    uint32_t n_strips = in_h / strip_h;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_STRIPS] = n_strips;

    z8_hd_crop_ops_t bhc_ops;
    bh_zero(&bhc_ops, (uint32_t)sizeof(bhc_ops));
    bhc_ops.snapshot_l0     = bh_crop_snapshot_l0_cb;
    bhc_ops.copy_strip_nv12 = bh_crop_copy_strip_nv12_cb;
    bhc_ops.dcache_civac    = bh_crop_civac_cb;
    bhc_ops.now_us          = bh_crop_now_us_cb;

    z8_bhc_req_t creq;
    bh_zero(&creq, (uint32_t)sizeof(creq));
    creq.cv_x0       = x0;
    creq.cv_y0       = y0;
    creq.cv_w        = w;
    creq.cv_h        = h;
    creq.dst_w       = in_w;
    creq.dst_h       = in_h;
    creq.strip_h     = strip_h;
    creq.max_retries = Z8_BHC_MAX_RETRIES;

    if (z8_hd_crop_frame(&bhc_ops, &creq, strip_scr, Z8_BHC_A1A_WS_BYTES, dst, res) != Z8_BHC_OK) {
        st->crop_skips++;
        return 0;
    }
    st->last_l0_w = res->l0_w;
    st->last_l0_h = res->l0_h;
    uint32_t max_shold_us = res->max_strip_hold_us;
    st->reserved_tail[Z8_BHAF_RT_CROP_LAST_US]      = res->total_us;
    st->reserved_tail[Z8_BHAF_RT_MAX_STRIP_HOLD_US] = max_shold_us;
    if (max_shold_us > st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US]) {
        st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US] = max_shold_us;
    }
    st->crop_ok++;
    return 1;
}

/* ---- people ---- */

BH_FHRT_SEC
int z8_bhaf_people_serial_active(void) {
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) return 0;
    const volatile z8_bhaf_state_t *st = (const volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA;
    if (st->magic != Z8_BHAF_MAGIC || st->version != Z8_BHAF_VERSION) return 0;
    if ((st->ctrl_flags & (Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_PEOPLE_BENCH)) !=
        (Z8_BHAF_CTRL_ARMED | Z8_BHAF_CTRL_PEOPLE_BENCH)) return 0;
    uint32_t pv   = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
    uint32_t subj = bh_read_subj_mode();
    return ((pv == 0u || pv == 1u) && subj == Z8_C2_SUBJ_PEOPLE) ? 1 : 0;
}

BH_FHRT_SEC
int z8_bhaf_people_deadline_active(void) {
    const volatile z8_bhaf_state_t *st = (const volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA;
    return (st->magic == Z8_BHAF_MAGIC && (st->ctrl_flags & Z8_BHAF_CTRL_PEOPLE_DEADLINE) != 0u) ? 1 : 0;
}

BH_FHRT_SEC
int z8_bhaf_people_force_zoom_active(void) {
    const volatile z8_bhaf_state_t *st = (const volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA;
    return (st->magic == Z8_BHAF_MAGIC && (st->ctrl_flags & Z8_BHAF_CTRL_FORCE_ZOOM) != 0u) ? 1 : 0;
}

BH_FHRT_SEC
void z8_bhaf_people_active_restore_slot29(void) {
    volatile z8_bhaf_state_t *st = z8_c2_hd_state();
    if (st) z8_c2_hd_restore_slot29(st);
}

BH_FHRT_SEC
int z8_bhaf_people_slot36_exec_crop(
    int32_t         cv_x0,
    int32_t         cv_y0,
    int32_t         cv_w,
    int32_t         cv_h,
    const int16_t **out_fine_i16,
    const int16_t **out_coarse_i16,
    uint32_t       *out_fine_scale_q24,
    uint32_t       *out_coarse_scale_q24,
    uint32_t       *out_crop_us,
    uint32_t       *out_c2_us,
    uint32_t       *out_ovl_off
) {
    volatile z8_bhaf_state_t *st = z8_c2_hd_state();
    if (!st || !out_fine_i16 || !out_coarse_i16) return -1;
    *out_fine_i16   = (const int16_t *)0;
    *out_coarse_i16 = (const int16_t *)0;

    uint32_t pv   = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
    uint32_t subj = bh_read_subj_mode();
    st->last_subj_mode = subj;
    if ((pv != 0u && pv != 1u) || subj != Z8_C2_SUBJ_PEOPLE) {
        st->active = 0u;
        return -2;
    }
    /* Fail-closed while XM6 Core 2 is asleep or waking up (e.g., Video mode transition) */
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A02E7FA64) != 2u) {
        return 0;
    }

    uint64_t arena_va = 0u;
    int orc = z8_c2_hd_open(st, Z8_C2_MODEL_FACE_C2, Z8_C2_SUBJ_PEOPLE, &arena_va);
    if (orc < 0) return orc;
    Z8M1U384ArmState *m1 = (Z8M1U384ArmState *)(uintptr_t)Z8_M1_ARM_STATE_VA;
    Z8Core2LoaderExtTelem *ext = (Z8Core2LoaderExtTelem *)(uintptr_t)Z8_C2_EXT_TELEM_VA;

    uint32_t in_w       = st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W];
    uint32_t in_h       = st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_H];
    uint32_t fine_c     = st->reserved_tail[Z8_BHAF_RT_ACTIVE_FINE_C];
    uint32_t coarse_c   = st->reserved_tail[Z8_BHAF_RT_ACTIVE_COARSE_C];
    uint32_t off_coarse = st->reserved_tail[Z8_BHAF_RT_OFF_COARSE];
    uint32_t off_fine   = st->reserved_tail[Z8_BHAF_RT_OFF_FINE];
    uint32_t img_bytes  = 3u * in_w * in_h;

    /* STRICT Mode 3 CDNN arena overlay ONLY (fail-closed: NEVER touch Slot 3 in People mode!) */
    uint32_t sz_in   = (((3u * in_h * in_w + in_w) * 2u) + 63u) & ~63u;
    uint32_t ovl_off = ((sz_in + 4095u) & ~4095u) + 0x1000u;
    if ((ovl_off + img_bytes) > (3335872u - 64u)) {
        st->last_err = 0x302u;
        return -7;
    }
    uint64_t img_arm_va = arena_va + (uint64_t)ovl_off;
    uint32_t img_dsp_va = z8_c2_hd_dsp_va(img_arm_va, img_bytes);
    if (img_dsp_va == 0u) {
        st->last_err = 0x303u;
        return -8;
    }
    st->reserved_tail[Z8_BHAF_RT_IMG_BUF_MODE] = 3u;
    st->reserved_tail[Z8_BHAF_RT_IMG_ARM_LO]   = (uint32_t)(img_arm_va & 0xFFFFFFFFu);
    st->reserved_tail[Z8_BHAF_RT_IMG_DSP_VA]   = img_dsp_va;

    z8_bhc_result_t cres;
    if (!z8_c2_hd_crop(st, cv_x0, cv_y0, cv_w, cv_h, in_w, in_h, (uint8_t *)(uintptr_t)img_arm_va, &cres)) return 0;
    uint32_t crop_us = cres.total_us;

    uint32_t next_seq = m1->seq + 1u;
    if (next_seq == 0u) next_seq = 1u;
    m1->seq = next_seq;
    Z8M1U384ModeBReq *mreq = &m1->req;
    bh_zero(mreq, (uint32_t)sizeof(Z8M1U384ModeBReq));
    mreq->magic              = Z8_M1_REQ_MAGIC;
    mreq->version            = Z8_M1_ABI_VERSION;
    mreq->seq                = next_seq;
    mreq->flags              = Z8_M1_REQ_FLAG_CHECK_VTABLE |
                               (m1->rt_inited ? 0u : Z8_M1_REQ_FLAG_INIT_RT);
    mreq->in_img_dsp_va      = img_dsp_va;
    mreq->bundle_dsp_va      = m1->bundle_dsp_va;
    mreq->bundle_bytes       = m1->bundle_bytes;
    mreq->runtime_obj_dsp_va = m1->state_dsp_va + 0x300u;
    mreq->reserved[0]        = Z8_C2_MODEL_BIRD_C2; /* Identical BC2U 5-reg XM6 ABI */

    uint32_t req_dsp = m1->state_dsp_va + 0x100u, resp_dsp = m1->state_dsp_va + 0x140u;
    uint32_t dt_us = 0u, dsp_st = 0xDEADBEEFu;
    st->c2_submits++;
    m1->slot36_submits++;
    int s36_rc = z8_xm6_c2_submit_slot36_sync(req_dsp, resp_dsp, &m1->req, &m1->resp, &dt_us, &dsp_st);
    st->last_dsp_st = dsp_st;
    st->c2_last_us  = dt_us;
    st->reserved_tail[Z8_BHAF_RT_LAST_NEUPRO_RC] = m1->resp.neupro_rc;
    if (s36_rc != 0 || dsp_st != 0u || m1->resp.magic != Z8_M1_RESP_MAGIC || m1->resp.status != 0u) {
        st->c2_errors++;
        m1->frames_err++;
        st->last_err = (s36_rc != 0) ? (uint32_t)(0x200u | ((uint32_t)(-s36_rc) & 0xFFu))
                                     : (dsp_st ? dsp_st : m1->resp.status);
        return -9;
    }

    if (!m1->rt_inited) ext->t_first_infer_us = dt_us;
    m1->rt_inited = 1u;
    m1->stage_reached = Z8_M1_STAGE_INFER;
    m1->frames_ok++;
    m1->slot36_completes++;
    ext->t_last_infer_us = dt_us;
    st->c2_completes++;
    st->worker_ticks++;
    st->active = 1u;

    const int16_t *coarse_p = (const int16_t *)(uintptr_t)(arena_va + off_coarse);
    const int16_t *fine_p   = (const int16_t *)(uintptr_t)(arena_va + off_fine);
    bh_civac((void *)(uintptr_t)coarse_p, coarse_c * (in_h >> 5) * (in_w >> 5) * 2u);
    bh_civac((void *)(uintptr_t)fine_p,   fine_c   * (in_h >> 4) * (in_w >> 4) * 2u);

    *out_fine_i16   = fine_p;
    *out_coarse_i16 = coarse_p;
    if (out_fine_scale_q24)   *out_fine_scale_q24   = st->fine_scale_q24;
    if (out_coarse_scale_q24) *out_coarse_scale_q24 = st->coarse_scale_q24;
    if (out_crop_us)          *out_crop_us          = crop_us;
    if (out_c2_us)            *out_c2_us            = dt_us;
    if (out_ovl_off)          *out_ovl_off          = ovl_off;
    return 1;
}

#endif /* !Z8_BHAF_HOST_TEST */
