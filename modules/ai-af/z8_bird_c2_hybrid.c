/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c15 Phase 3) ARM64 EL1 — Dual-NPU Bird Hybrid AF Coordinator
 *
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - ZERO writable .data / .bss
 *   - ZERO FP / SIMD / LL-SC / libc / memcpy
 *   - Default-Off unless explicitly armed via \FWEXT\M1DIAG.REQ stage=4 model=bird|auto
 */
#include "z8_bird_c2_hybrid.h"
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
#include "z8_bird_caseb_veto.h"
#include "z8_bird_hd_crop.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BHAF_HOST_TEST)
#define BH_F2_SEC    __attribute__((noinline, section(".core2_hd.text.bhaf_b1")))
#define BH_B1_SEC    __attribute__((noinline, section(".ai_core.r111.bhaf_b1")))
#define BH_P0_SEC    __attribute__((noinline, section(".core2_hd.text.bhaf_p3")))
#define BH_GRID_SEC  __attribute__((noinline, section(".core2_hd.text.bhaf_grid")))
#define BH_EXT_SEC   __attribute__((noinline, section(".core2_hd.text.bhaf_ext")))
#define BH_FHRT_SEC  __attribute__((noinline, section(".core2_hd.text.bhaf_ppl")))
#define BH_B33_SEC   __attribute__((noinline, section(".core2_hd.text.bhaf_req")))
#define BH_FONT_SEC  __attribute__((noinline, section(".face_ux_font.text.bhaf")))
#define BH_FPM_SEC   __attribute__((noinline, section(".fp_f2_menu.text.bhaf")))
#define BH_LUTC_SEC  __attribute__((noinline, section(".v71r7_lut_core.text.bhaf")))
#define BH_R463_SEC  __attribute__((noinline, section(".r463_ext.bhaf")))
#define BH_LIVE_SEC  __attribute__((noinline, section(".live_extra.bhaf")))
#define BH_LUTM_SEC  __attribute__((noinline, section(".v71r7_lut_menu.bhaf")))
#define BH_AUX_SEC   __attribute__((noinline, section(".hil_ctrl.bhaf")))
#define BH_BNP_SEC   __attribute__((noinline, section(".enroll_ux.r110.bhaf")))
#define BH_NOINLINE  __attribute__((noinline))
#else
#define BH_F2_SEC    __attribute__((noinline))
#define BH_B1_SEC    __attribute__((noinline))
#define BH_P0_SEC    __attribute__((noinline))
#define BH_GRID_SEC  __attribute__((noinline))
#define BH_EXT_SEC   __attribute__((noinline))
#define BH_FHRT_SEC  __attribute__((noinline))
#define BH_B33_SEC   __attribute__((noinline))
#define BH_FONT_SEC  __attribute__((noinline))
#define BH_FPM_SEC   __attribute__((noinline))
#define BH_LUTC_SEC  __attribute__((noinline))
#define BH_R463_SEC  __attribute__((noinline))
#define BH_LIVE_SEC  __attribute__((noinline))
#define BH_LUTM_SEC  __attribute__((noinline))
#define BH_AUX_SEC   __attribute__((noinline))
#define BH_BNP_SEC   __attribute__((noinline))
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

/* ============================================================================
 * 1. Pure-Integer Math & Exact Nikon 744 Q16 Rank Curves (Zero FP, Zero .data)
 * ============================================================================ */

/* sigmoid(x) in Q16 for x in [-8.0, +8.0] step 0.125 (129 samples, max err < 2e-5) */
static const uint16_t k_sig_q16[129] = {
       22u,    25u,    28u,    32u,    36u,    41u,    47u,    53u,    60u,    68u,    77u,    87u,
       98u,   111u,   126u,   143u,   162u,   184u,   208u,   236u,   267u,   302u,   342u,   387u,
      439u,   497u,   562u,   636u,   720u,   815u,   922u,  1042u,  1179u,  1333u,  1506u,  1701u,
     1921u,  2168u,  2446u,  2758u,  3108u,  3500u,  3938u,  4427u,  4971u,  5577u,  6249u,  6992u,
     7812u,  8714u,  9702u, 10782u, 11955u, 13226u, 14595u, 16062u, 17625u, 19282u, 21025u, 22849u,
    24743u, 26695u, 28693u, 30723u, 32768u, 34813u, 36843u, 38841u, 40793u, 42687u, 44511u, 46254u,
    47911u, 49474u, 50941u, 52310u, 53581u, 54754u, 55834u, 56822u, 57724u, 58544u, 59287u, 59959u,
    60565u, 61109u, 61598u, 62036u, 62428u, 62778u, 63090u, 63368u, 63615u, 63835u, 64030u, 64203u,
    64357u, 64494u, 64614u, 64721u, 64816u, 64900u, 64974u, 65039u, 65097u, 65149u, 65194u, 65234u,
    65269u, 65300u, 65328u, 65352u, 65374u, 65393u, 65410u, 65425u, 65438u, 65449u, 65459u, 65468u,
    65476u, 65483u, 65489u, 65495u, 65500u, 65504u, 65508u, 65511u, 65514u
};

/* exp(x) in Q10 for x in [-4.0, +3.0] step 0.125 (57 samples) */
static const uint16_t k_exp_q10[57] = {
       19u,    21u,    24u,    27u,    31u,    35u,    40u,    45u,
       51u,    58u,    65u,    74u,    84u,    95u,   108u,   122u,
      139u,   157u,   178u,   202u,   229u,   259u,   294u,   333u,
      377u,   427u,   484u,   548u,   621u,   704u,   797u,   904u,
     1024u,  1160u,  1315u,  1490u,  1688u,  1913u,  2168u,  2456u,
     2783u,  3154u,  3574u,  4050u,  4589u,  5200u,  5892u,  6677u,
     7566u,  8573u,  9715u, 11008u, 12474u, 14135u, 16017u, 18149u,
    20568u
};

/* 8 active Nikon 744 rank curves in Q16: exact knots at rank = 300, 325, ..., 1000
 * (ranks 400, 600, 800 are exact knots; REye/LEye rank 801 stored exactly in k_eye801_q16). */
static const uint16_t k_rank_q16[8][29] = {
    /* 0: st=1 a=3 cls=0 (Body) */
    {5444u,5757u,6033u,6267u,6614u,7019u,7421u,8081u,8879u,9455u,10107u,10809u,11410u,12240u,13378u,14714u,16094u,17892u,19450u,20945u,22374u,24720u,27304u,30957u,36869u,41976u,47563u,54383u,59185u},
    /* 1: st=1 a=2 cls=4 (FullBody) */
    {1468u,1606u,1703u,1823u,1987u,2101u,2327u,2532u,2761u,3018u,3276u,3606u,4027u,4631u,5139u,5775u,6347u,6880u,7988u,9381u,11077u,13699u,17536u,24256u,32378u,40453u,54829u,65043u,65521u},
    /* 2: st=0 a=1 cls=1 (Head fine) */
    {4255u,4538u,4791u,5106u,5417u,5760u,6137u,6536u,7056u,7606u,8212u,8931u,9721u,10674u,11865u,13016u,14417u,15934u,17842u,20160u,22834u,25276u,28861u,32668u,36889u,41760u,47721u,53038u,57582u},
    /* 3: st=1 a=4 cls=1 (Head coarse) */
    {16854u,17124u,17405u,17696u,17999u,18316u,18646u,18992u,19354u,19735u,20137u,20562u,21013u,21492u,22005u,22556u,23150u,23797u,24505u,25288u,26163u,27156u,28301u,29656u,31314u,33452u,36465u,41616u,65535u},
    /* 4: st=0 a=0 cls=2 (REye) */
    {2950u,3160u,3335u,3569u,3868u,4165u,4531u,4839u,5271u,5754u,6299u,6853u,7557u,8223u,9065u,10102u,11355u,12843u,14630u,16307u,18752u,20950u,24463u,29274u,36264u,43678u,51914u,61320u,65535u},
    /* 5: st=0 a=0 cls=3 (LEye) */
    {2370u,2542u,2677u,2858u,3057u,3261u,3516u,3789u,4127u,4472u,4938u,5373u,6057u,6659u,7309u,8098u,9025u,10165u,11696u,13636u,15668u,18348u,22176u,26591u,30996u,38808u,47612u,56369u,64808u},
    /* 6: st=0 a=1 cls=5 (BodyAux fine) */
    {7741u,8131u,8437u,8778u,9085u,9682u,10120u,10699u,11213u,11996u,12800u,13557u,14914u,16005u,17708u,19582u,21797u,23418u,25714u,28407u,30912u,33043u,34278u,36828u,39669u,43942u,48045u,50604u,55440u},
    /* 7: st=1 a=4 cls=5 (BodyAux coarse) */
    {2735u,3083u,3445u,3821u,4212u,4620u,5047u,5492u,5960u,6452u,6970u,7518u,8099u,8718u,9379u,10090u,10857u,11691u,12605u,13615u,14744u,16024u,17502u,19250u,21389u,24147u,28034u,34679u,65535u}
};

static const uint16_t k_eye801_q16[2] = { 18807u, 15806u };
static const uint16_t k_anc_w[5]      = { 7u, 60u, 80u, 160u, 200u };
static const uint16_t k_anc_h[5]      = { 7u, 60u, 80u, 140u, 200u };
static const uint16_t k_p3_anc[2]     = { 5u, 28u };

static inline int32_t bh_abs32(int32_t v) { return (v < 0) ? -v : v; }
static inline int32_t bh_min32(int32_t a, int32_t b) { return (a < b) ? a : b; }
static inline int32_t bh_max32(int32_t a, int32_t b) { return (a > b) ? a : b; }
static inline int32_t bh_clamp32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static BH_LUTM_SEC void bh_zero(void *dst, uint32_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) p[i] = 0u;
}

static BH_NOINLINE void bh_copy_det(z8_bhaf_det_t *dst, const z8_bhaf_det_t *src) {
    dst->cx     = src->cx;
    dst->cy     = src->cy;
    dst->w      = src->w;
    dst->h      = src->h;
    dst->score  = src->score;
    dst->cls_id = src->cls_id;
    dst->src    = src->src;
}

static inline int32_t bh_scale_i16_q12(int16_t raw, uint32_t scale_q24) {
    int64_t p = (int64_t)raw * (int64_t)scale_q24;
    if (p >= 0) return (int32_t)((uint64_t)(p + 2048) >> 12);
    return -(int32_t)((uint64_t)((-p) + 2048) >> 12);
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

static uint32_t bh_sigmoid_q16(int32_t x_q12) {
    if (x_q12 <= -32768) return k_sig_q16[0];
    if (x_q12 >=  32767) return k_sig_q16[128];
    uint32_t u    = (uint32_t)(x_q12 + 32768); /* 0..65535 */
    uint32_t idx  = u >> 9;                    /* 0..127   */
    uint32_t frac = u & 511u;
    uint32_t y0   = k_sig_q16[idx];
    uint32_t y1   = k_sig_q16[idx + 1u];
    return y0 + (((y1 - y0) * frac + 256u) >> 9);
}

static uint32_t bh_exp_q10(int32_t x_q12) {
    if (x_q12 <= -16384) return k_exp_q10[0];
    if (x_q12 >=  12288) return k_exp_q10[56];
    uint32_t u    = (uint32_t)(x_q12 + 16384); /* 0..28672 */
    uint32_t idx  = u >> 9;                    /* 0..55    */
    uint32_t frac = u & 511u;
    if (idx >= 56u) return k_exp_q10[56];
    uint32_t y0   = k_exp_q10[idx];
    uint32_t y1   = k_exp_q10[idx + 1u];
    return y0 + (((y1 - y0) * frac + 256u) >> 9);
}

static uint16_t bh_rank_lookup_q16(uint32_t curve_idx, uint32_t prob_q16) {
    const uint16_t *tab = k_rank_q16[curve_idx];
    if (prob_q16 < 6554u) return 0u; /* scoregate = 0.1000 * 65536 = 6553.6 */
    if (prob_q16 <= tab[0]) return 300u;
    if (prob_q16 > tab[28]) return 1000u;
    uint32_t lo = 0u, hi = 28u;
    while (lo + 1u < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (prob_q16 > tab[mid]) lo = mid;
        else hi = mid;
    }
    uint32_t v0 = tab[lo], v1 = tab[lo + 1u];
    uint32_t base = 300u + lo * 25u;
    uint32_t r = base + 25u;
    if (v1 > v0) {
        r = base + (((prob_q16 - v0) * 25u + (v1 - v0) - 1u) / (v1 - v0));
    }
    if (r > 1000u) r = 1000u;
    /* Exact Nikon >801 boundary parity on REye (curve 4) & LEye (curve 5) */
    if ((curve_idx == 4u || curve_idx == 5u) && base == 800u) {
        uint32_t t801 = k_eye801_q16[curve_idx - 4u];
        if (prob_q16 <= t801) r = 801u;
        else if (r <= 801u)   r = 802u;
    }
    return (uint16_t)r;
}

/* ============================================================================
 * 2. Phase 3 Pure-Integer Utility Helpers (Zoom Cap, Req Parser, Deadline Sleep)
 * ============================================================================ */

BH_LUTC_SEC uint16_t z8_bhaf_compute_max_zoom_q8(uint32_t l0_w, uint32_t in_w, int32_t body_w) {
    if (in_w < 128u || in_w > 640u) in_w = 384u;
    if (l0_w < 384u) l0_w = 1024u;

    /* Native 1:1 pixel-matched zoom cap in Q8: round(l0_w * 256 / in_w) */
    uint32_t native_q8 = (l0_w * 256u + (in_w >> 1)) / in_w;
    uint32_t cap_q8 = native_q8;

    if (body_w > 0 && body_w < 40) {
        if (in_w <= 384u) {
            /* 4.0x fallback ONLY when tiny bird (body_w < 40 px) on 384x256 */
            cap_q8 = Z8_BAFSM_ZOOM_HD_CAP;
        } else if (in_w <= 480u) {
            /* 480x320: at most 1.25x gentle super-res for tiny birds (2.67x LCD / 3.33x EVF) */
            uint32_t boost = (native_q8 * 5u + 2u) / 4u;
            cap_q8 = (boost > Z8_BAFSM_ZOOM_EVF_CAP) ? Z8_BAFSM_ZOOM_EVF_CAP : boost;
        } else {
            /* 576x384: at most 1.25x gentle super-res (2.22x LCD / 2.78x EVF, never > 3.0x) */
            uint32_t boost = (native_q8 * 5u + 2u) / 4u;
            cap_q8 = (boost > 768u) ? 768u : boost;
        }
    }
    if (cap_q8 < Z8_BAFSM_ZOOM_1X) cap_q8 = Z8_BAFSM_ZOOM_1X;
    if (cap_q8 > Z8_BAFSM_ZOOM_HD_CAP) cap_q8 = Z8_BAFSM_ZOOM_HD_CAP;
    return (uint16_t)cap_q8;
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
 * 3. Pure-Integer MAX_CANDS=128 Parameterized HD + P3 Raw Head Decoder
 *    Exact single-rounding input_px anchor scaling + Q16 0-flip rank lookup
 * ============================================================================ */

BH_NOINLINE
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
) {
    if (!fine_i16 || !coarse_i16 || !out_dets || max_out == 0u ||
        in_w < 128u || in_h < 128u || (in_w & 31u) != 0u || (in_h & 31u) != 0u ||
        fine_scale_q24 == 0u || coarse_scale_q24 == 0u) {
        return 0u;
    }

    z8_bhaf_det_t cands[Z8_BHAF_MAX_CANDS];
    uint32_t n_cand = 0u;
    uint32_t n_stages = (p3_i16 != (const int16_t *)0 && p3_scale_q24 != 0u) ? 3u : 2u;

    /* Stage 0 = fine (stride 16, 2 anc); Stage 1 = coarse (stride 32, 3 anc); Stage 2 = P3 (stride 8, 2 anc) */
    for (uint32_t st = 0u; st < n_stages && n_cand < Z8_BHAF_MAX_CANDS; ++st) {
        const int16_t *base = (st == 0u) ? fine_i16 : ((st == 1u) ? coarse_i16 : p3_i16);
        uint32_t scale_q24  = (st == 0u) ? fine_scale_q24 : ((st == 1u) ? coarse_scale_q24 : p3_scale_q24);
        uint32_t gh         = (st == 0u) ? (in_h >> 4) : ((st == 1u) ? (in_h >> 5) : (in_h >> 3));
        uint32_t gw         = (st == 0u) ? (in_w >> 4) : ((st == 1u) ? (in_w >> 5) : (in_w >> 3));
        uint32_t n_anc      = (st == 1u) ? 3u : 2u;
        uint32_t plane      = gh * gw;
        uint64_t gw_q16     = (uint64_t)gw << 16;
        uint64_t gh_q16     = (uint64_t)gh << 16;
        uint64_t iw_q10     = (uint64_t)in_w << 10;
        uint64_t ih_q10     = (uint64_t)in_h << 10;
        int32_t min_obj_raw = (int32_t)(-((INT64_C(9050) << 12) / (int64_t)scale_q24)) - 2;

        for (uint32_t an = 0u; an < n_anc && n_cand < Z8_BHAF_MAX_CANDS; ++an) {
            uint32_t a = (st == 1u) ? (2u + an) : an;
            uint32_t aw = (st == 2u) ? (uint32_t)k_p3_anc[an] : (uint32_t)k_anc_w[a];
            uint32_t ah = (st == 2u) ? (uint32_t)k_p3_anc[an] : (uint32_t)k_anc_h[a];
            uint32_t ch_base = an * 11u;
            const int16_t *p_tx  = base + (ch_base + 0u) * plane;
            const int16_t *p_ty  = base + (ch_base + 1u) * plane;
            const int16_t *p_tw  = base + (ch_base + 2u) * plane;
            const int16_t *p_th  = base + (ch_base + 3u) * plane;
            const int16_t *p_obj = base + (ch_base + 4u) * plane;

            uint32_t c_ids[2], c_curves[2], n_cls;
            if (a == 0u)      { c_ids[0] = 2u; c_curves[0] = 4u; c_ids[1] = 3u; c_curves[1] = 5u; n_cls = 2u; }
            else if (a == 1u) { c_ids[0] = 1u; c_curves[0] = 2u; c_ids[1] = 5u; c_curves[1] = 6u; n_cls = 2u; }
            else if (a == 2u) { c_ids[0] = 4u; c_curves[0] = 1u; c_ids[1] = 0u; c_curves[1] = 0u; n_cls = 1u; }
            else if (a == 3u) { c_ids[0] = 0u; c_curves[0] = 0u; c_ids[1] = 0u; c_curves[1] = 0u; n_cls = 1u; }
            else              { c_ids[0] = 1u; c_curves[0] = 3u; c_ids[1] = 5u; c_curves[1] = 7u; n_cls = 2u; }

            for (uint32_t row = 0u; row < gh && n_cand < Z8_BHAF_MAX_CANDS; ++row) {
                uint32_t row_off = row * gw;
                for (uint32_t col = 0u; col < gw && n_cand < Z8_BHAF_MAX_CANDS; ++col) {
                    uint32_t idx = row_off + col;
                    int16_t raw_obj = p_obj[idx];
                    if ((int32_t)raw_obj < min_obj_raw) continue;
                    int32_t obj_q12 = bh_scale_i16_q12(raw_obj, scale_q24);
                    if (obj_q12 < -9050) continue;
                    uint32_t obj_q16 = bh_sigmoid_q16(obj_q12);
                    if (obj_q16 < 6554u) continue; /* objgate = 0.1000 */

                    uint16_t best_sc = 0u;
                    uint8_t  best_cl = 0u;
                    for (uint32_t k = 0u; k < n_cls; ++k) {
                        uint32_t cid = c_ids[k];
                        int32_t cq12 = bh_scale_i16_q12(base[(ch_base + 5u + cid) * plane + idx], scale_q24);
                        uint32_t cp  = bh_sigmoid_q16(cq12);
                        uint32_t comb = (obj_q16 * cp + 32768u) >> 16;
                        if (comb < 6554u) continue;
                        uint16_t rk = bh_rank_lookup_q16(c_curves[k], comb);
                        if (rk > best_sc) {
                            best_sc = rk;
                            best_cl = (uint8_t)cid;
                        }
                    }
                    if (best_sc == 0u) continue;

                    int32_t tx_q12 = bh_scale_i16_q12(p_tx[idx], scale_q24);
                    int32_t ty_q12 = bh_scale_i16_q12(p_ty[idx], scale_q24);
                    int32_t tw_q12 = bh_scale_i16_q12(p_tw[idx], scale_q24);
                    int32_t th_q12 = bh_scale_i16_q12(p_th[idx], scale_q24);

                    /* Exact single-rounding input_px -> 384x256 canonical mapping (matches nikon744_hd_decode.c!) */
                    uint64_t nx_num = ((uint64_t)bh_sigmoid_q16(tx_q12) + ((uint64_t)col << 16)) * 384u;
                    uint64_t ny_num = ((uint64_t)bh_sigmoid_q16(ty_q12) + ((uint64_t)row << 16)) * 256u;
                    uint64_t nw_num = (uint64_t)aw * (uint64_t)bh_exp_q10(tw_q12) * 384u;
                    uint64_t nh_num = (uint64_t)ah * (uint64_t)bh_exp_q10(th_q12) * 256u;

                    int32_t cx = (int32_t)((nx_num + (gw_q16 >> 1)) / gw_q16);
                    int32_t cy = (int32_t)((ny_num + (gh_q16 >> 1)) / gh_q16);
                    int32_t bw = (int32_t)((nw_num + (iw_q10 >> 1)) / iw_q10);
                    int32_t bh = (int32_t)((nh_num + (ih_q10 >> 1)) / ih_q10);

                    /* Store unclipped 384x256 coords for exact pre-clip Nikon NMS parity */
                    cands[n_cand].cx     = (int16_t)bh_clamp32(cx, -1024, 2048);
                    cands[n_cand].cy     = (int16_t)bh_clamp32(cy, -1024, 2048);
                    cands[n_cand].w      = (int16_t)bh_clamp32(bw, 0, 2048);
                    cands[n_cand].h      = (int16_t)bh_clamp32(bh, 0, 2048);
                    cands[n_cand].score  = best_sc;
                    cands[n_cand].cls_id = best_cl;
                    cands[n_cand].src    = 1u;
                    n_cand++;
                }
            }
        }
    }

    /* Exact Nikon 0.80 center-distance NMS (incl. cls 0 <-> cls 4 suppression) */
    for (uint32_t i = 0u; i < n_cand; ++i) {
        if (cands[i].score == 0u) continue;
        for (uint32_t j = i + 1u; j < n_cand; ++j) {
            if (cands[j].score == 0u) continue;
            uint8_t ca = cands[i].cls_id, cb = cands[j].cls_id;
            if (ca != cb && !((ca == 0u && cb == 4u) || (ca == 4u && cb == 0u))) continue;
            int32_t dx  = bh_abs32((int32_t)cands[i].cx - (int32_t)cands[j].cx);
            int32_t dy  = bh_abs32((int32_t)cands[i].cy - (int32_t)cands[j].cy);
            int32_t tx5 = 2 * ((int32_t)cands[i].w + (int32_t)cands[j].w);
            int32_t ty5 = 2 * ((int32_t)cands[i].h + (int32_t)cands[j].h);
            if (!(tx5 > dx * 5 && ty5 > dy * 5)) continue;
            if ((ca == 0u && cb == 4u) || (ca == cb && cands[j].score > cands[i].score)) {
                cands[i].score = 0u;
                break;
            }
            cands[j].score = 0u;
        }
    }

    /* Compact, selection-sort descending by score, then apply exact Nikon clip_384() */
    uint32_t n_act = 0u;
    for (uint32_t i = 0u; i < n_cand; ++i) {
        if (cands[i].score > 0u) {
            if (n_act != i) bh_copy_det(&cands[n_act], &cands[i]);
            n_act++;
        }
    }
    for (uint32_t i = 0u; i < n_act; ++i) {
        uint32_t best = i;
        for (uint32_t j = i + 1u; j < n_act; ++j) {
            if (cands[j].score > cands[best].score) best = j;
        }
        if (best != i) {
            z8_bhaf_det_t tmp;
            bh_copy_det(&tmp, &cands[i]);
            bh_copy_det(&cands[i], &cands[best]);
            bh_copy_det(&cands[best], &tmp);
        }
    }

    uint32_t n_out = 0u;
    for (uint32_t i = 0u; i < n_act && n_out < max_out; ++i) {
        int32_t cx = (int32_t)cands[i].cx, cy = (int32_t)cands[i].cy;
        int32_t bw = (int32_t)cands[i].w,  bh = (int32_t)cands[i].h;
        int32_t l = cx - (bw / 2), t = cy - (bh / 2);
        int32_t r = l + bw, bot = t + bh;
        if (r > 383) { bw -= (r - 383); cx = (383 - bw) + (bw / 2); }
        if (l < 0)   { bw += l; cx = bw / 2; }
        if (bot > 255) { bh -= (bot - 255); cy = (255 - bh) + (bh / 2); }
        if (t < 0)   { bh += t; cy = bh / 2; }
        if (cx < 0 || cx > 383 || cy < 0 || cy > 255 || bw < 1 || bw > 384 || bh < 1 || bh > 256) {
            continue;
        }
        out_dets[n_out].cx     = (int16_t)cx;
        out_dets[n_out].cy     = (int16_t)cy;
        out_dets[n_out].w      = (int16_t)bw;
        out_dets[n_out].h      = (int16_t)bh;
        out_dets[n_out].score  = cands[i].score;
        out_dets[n_out].cls_id = cands[i].cls_id;
        out_dets[n_out].src    = 1u;
        n_out++;
    }
    return n_out;
}

BH_NOINLINE
uint32_t z8_bhaf_decode_c2_heads_int(
    const int16_t *fine_i16,
    const int16_t *coarse_i16,
    uint32_t       fine_scale_q24,
    uint32_t       coarse_scale_q24,
    z8_bhaf_det_t *out_dets,
    uint32_t       max_out
) {
    return z8_bhaf_decode_c2_heads_hd_int(
        fine_i16, coarse_i16, (const int16_t *)0,
        384u, 256u, fine_scale_q24, coarse_scale_q24, 0u, out_dets, max_out
    );
}

BH_FONT_SEC void z8_bhaf_remap_crop_dets(
    z8_bhaf_det_t *dets,
    uint32_t       count,
    int32_t        crop_x0,
    int32_t        crop_y0,
    int32_t        crop_w,
    int32_t        crop_h
) {
    if (!dets || crop_w <= 0 || crop_h <= 0) return;
    for (uint32_t i = 0u; i < count; ++i) {
        int32_t cx = crop_x0 + (((int32_t)dets[i].cx * crop_w + 192) / 384);
        int32_t cy = crop_y0 + (((int32_t)dets[i].cy * crop_h + 128) / 256);
        int32_t bw = ((int32_t)dets[i].w * crop_w + 192) / 384;
        int32_t bh = ((int32_t)dets[i].h * crop_h + 128) / 256;
        if (bw < 2) bw = 2;
        if (bh < 2) bh = 2;
        dets[i].cx = (int16_t)bh_clamp32(cx, 0, 383);
        dets[i].cy = (int16_t)bh_clamp32(cy, 0, 255);
        dets[i].w  = (int16_t)bh_clamp32(bw, 2, 384);
        dets[i].h  = (int16_t)bh_clamp32(bh, 2, 256);
    }
}

/* ============================================================================
 * 4-5. Series 41 Track 4 Asymmetric Dual-NPU FSM & Crop Selector
 *      (Core 7-state FSM + Asymmetric Dual Gate provided by z8_bird_asym_gate.c)
 * ============================================================================ */

static uint8_t bafsm_is_primary_cls(uint8_t c) {
    return (c == Z8_BCLS_BODY || c == Z8_BCLS_HEAD || c == Z8_BCLS_FULLBODY) ? 1u : 0u;
}

static int16_t bafsm_regime_thr(uint8_t cls, uint8_t af_on) {
    if (cls == Z8_BCLS_REYE || cls == Z8_BCLS_LEYE) return 801;
    if (cls == Z8_BCLS_HEAD) return 800;
    if (!af_on) return 800;
    if (cls == Z8_BCLS_BODYAUX) return 400;
    return 600;
}

BH_FONT_SEC void z8_bhaf_select_hd_crop(
    z8_bhaf_state_t *st,
    int32_t         *out_x0,
    int32_t         *out_y0,
    int32_t         *out_w,
    int32_t         *out_h
) {
    int32_t x0 = 96, y0 = 64, cw = 192, ch = 128;
    if (st) {
        uint32_t cf = st->ctrl_flags;
        if ((cf & Z8_BHAF_CTRL_FULL_1X) != 0u) {
            x0 = 0; y0 = 0; cw = 384; ch = 256;
            st->reserved_tail[Z8_BHAF_RT_ZOOM_Q8] = Z8_BAFSM_ZOOM_1X;
        } else if (st->bafsm.next_crop_valid && st->bafsm.next_crop_w >= 96 && st->bafsm.next_crop_h >= 64) {
            x0 = st->bafsm.next_crop_x0;
            y0 = st->bafsm.next_crop_y0;
            cw = st->bafsm.next_crop_w;
            ch = st->bafsm.next_crop_h;
            st->reserved_tail[Z8_BHAF_RT_ZOOM_Q8] = st->bafsm.cur_zoom_q8;
        } else {
            /* Cold first frame before first fuse_and_publish: advance patrol via z8_bafsm_step */
            uint32_t in_w = st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W];
            uint32_t l0_w = st->last_l0_w ? st->last_l0_w : 1024u;
            uint16_t max_z = z8_bhaf_compute_max_zoom_q8(l0_w, in_w ? in_w : 384u, 0);
            st->reserved_tail[Z8_BHAF_RT_MAX_ZOOM_Q8] = max_z;
            z8_bafsm_cfg_t cfg;
            z8_bafsm_default_cfg(&cfg, (uint8_t)(st->last_af_on ? 1u : 0u), max_z);
            if ((cf & Z8_BHAF_CTRL_ADAPTIVE_ZOOM) == 0u) {
                cfg.crop_mode = Z8_BAFSM_CROP_FIXED_ZOOM;
                cfg.fixed_zoom_q8 = Z8_BAFSM_ZOOM_2X;
            }
            z8_bafsm_out_t cold_out;
            z8_bafsm_step(
                &st->bafsm, &cfg, st->bafsm.last_infer_seq + 1u,
                (const z8_bafsm_det_t *)0, 0u,
                (const z8_bafsm_det_t *)0, 0u,
                (const z8_bafsm_det_t *)0, 0u,
                (const z8_bafsm_bnp2_t *)0, &cold_out
            );
            x0 = cold_out.next_crop.x0;
            y0 = cold_out.next_crop.y0;
            cw = cold_out.next_crop.w;
            ch = cold_out.next_crop.h;
            st->bafsm.cur_zoom_q8 = cold_out.next_crop.zoom_q8;
            st->reserved_tail[Z8_BHAF_RT_ZOOM_Q8] = cold_out.next_crop.zoom_q8;
        }
    }
    *out_x0 = x0; *out_y0 = y0; *out_w = cw; *out_h = ch;
}

static void bh_build_bdet(z8_bafsm_det_t *dst, const z8_bhaf_det_t *src, uint8_t src_tag) {
    dst->cx     = src->cx;
    dst->cy     = src->cy;
    dst->w      = src->w;
    dst->h      = src->h;
    dst->score  = (int16_t)((src->score > 1000u) ? 1000u : src->score);
    dst->cls    = src->cls_id;
    dst->source = src_tag;
}

BH_BNP_SEC int z8_bhaf_mbox_read(const volatile z8_bhaf_mbox_t *src, z8_bhaf_mbox_t *dst) {
    if (!src || !dst) return 0;
    const uint32_t *wsrc = (const uint32_t *)(uintptr_t)src;
    uint32_t *wdst = (uint32_t *)dst;
    for (uint32_t t = 0u; t < 4u; ++t) {
        uint32_t s1 = __atomic_load_n(&wsrc[0], __ATOMIC_ACQUIRE);
        if (s1 == 0u || (s1 & 1u) != 0u) continue;
        wdst[0] = s1;
        for (uint32_t w = 1u; w < (uint32_t)(sizeof(z8_bhaf_mbox_t) / 4u); ++w) {
            wdst[w] = __atomic_load_n(&wsrc[w], __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&wsrc[0], __ATOMIC_ACQUIRE);
        if (s1 == s2) return 1;
    }
    return 0;
}

static BH_P0_SEC int bh_boxes_corrob_c2(const z8_bafsm_det_t *a, const z8_bafsm_det_t *b) {
    int32_t ax1 = (int32_t)a->cx - ((int32_t)a->w >> 1), ay1 = (int32_t)a->cy - ((int32_t)a->h >> 1);
    int32_t ax2 = (int32_t)a->cx + ((int32_t)a->w >> 1), ay2 = (int32_t)a->cy + ((int32_t)a->h >> 1);
    int32_t bx1 = (int32_t)b->cx - ((int32_t)b->w >> 1), by1 = (int32_t)b->cy - ((int32_t)b->h >> 1);
    int32_t bx2 = (int32_t)b->cx + ((int32_t)b->w >> 1), by2 = (int32_t)b->cy + ((int32_t)b->h >> 1);
    int32_t iw = bh_min32(ax2, bx2) - bh_max32(ax1, bx1);
    int32_t ih = bh_min32(ay2, by2) - bh_max32(ay1, by1);
    if (iw > 0 && ih > 0) {
        int64_t inter = (int64_t)iw * (int64_t)ih;
        int64_t uni = (int64_t)(ax2 - ax1) * (int64_t)(ay2 - ay1) +
                      (int64_t)(bx2 - bx1) * (int64_t)(by2 - by1) - inter;
        if (uni > 0 && inter * 1000 >= uni * 150) return 1;
    }
    int32_t dx = (int32_t)a->cx - (int32_t)b->cx;
    int32_t dy = (int32_t)a->cy - (int32_t)b->cy;
    int32_t ms = bh_max32(16, bh_max32(bh_max32((int32_t)a->w, (int32_t)a->h),
                                       bh_max32((int32_t)b->w, (int32_t)b->h)));
    int64_t lim = ((int64_t)ms * 65) / 100;
    return ((int64_t)dx * (int64_t)dx + (int64_t)dy * (int64_t)dy <= lim * lim) ? 1 : 0;
}

static BH_F2_SEC int bh_mbox_read_with_crop(
    const volatile z8_bhaf_state_t *st,
    z8_bhaf_mbox_t                 *out,
    int32_t                        *out_cx0,
    int32_t                        *out_cy0,
    int32_t                        *out_cw,
    int32_t                        *out_ch
) {
    if (!st || !out) return 0;
    const volatile uint32_t *wsrc = (const volatile uint32_t *)&st->mbox;
    uint32_t *wdst = (uint32_t *)out;
    for (uint32_t t = 0u; t < 4u; ++t) {
        uint32_t s1 = __atomic_load_n(&wsrc[0], __ATOMIC_ACQUIRE);
        if (s1 == 0u || (s1 & 1u) != 0u) continue;
        wdst[0] = s1;
        for (uint32_t w = 1u; w < (uint32_t)(sizeof(z8_bhaf_mbox_t) / 4u); ++w) {
            wdst[w] = __atomic_load_n(&wsrc[w], __ATOMIC_RELAXED);
        }
        uint32_t pxy = __atomic_load_n(&st->last_coarse_head_sample[Z8_BHAF_PUB_CROP_XY_IDX], __ATOMIC_RELAXED);
        uint32_t pwh = __atomic_load_n(&st->last_coarse_head_sample[Z8_BHAF_PUB_CROP_WH_IDX], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&wsrc[0], __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            if (out_cx0) *out_cx0 = (int32_t)(pxy & 0xFFFFu);
            if (out_cy0) *out_cy0 = (int32_t)((pxy >> 16) & 0xFFFFu);
            if (out_cw)  *out_cw  = (int32_t)(pwh & 0xFFFFu);
            if (out_ch)  *out_ch  = (int32_t)((pwh >> 16) & 0xFFFFu);
            return 1;
        }
    }
    return 0;
}

BH_P0_SEC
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
) {
    if (!st) return;
    if (st->bafsm.cur_zoom_q8 < Z8_BAFSM_ZOOM_1X) {
        z8_bafsm_init(&st->bafsm);
    }

    st->last_af_on      = af_on ? 1u : 0u;
    st->last_frame_luma = frame_luma;
    st->last_ipu_dets   = n_ipu;
    st->last_c2_dets    = n_c2;

    uint32_t cur_seq = ++st->last_infer_seq;
    uint32_t cf = st->ctrl_flags;
    uint32_t in_w = st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W];
    if (in_w < 128u || in_w > 640u) in_w = 384u;
    uint32_t l0_w = st->last_l0_w ? st->last_l0_w : 1024u;

    /* 1. Compute Core 2 raw top score & build raw IPU0 / Core 2 detection arrays */
    uint16_t c2_top = 0u;
    for (uint32_t i = 0u; i < n_c2; ++i) {
        if (c2_dets[i].score > c2_top) c2_top = c2_dets[i].score;
    }

    z8_bafsm_det_t ipu_raw[16], c2_raw[16];
    uint32_t ni_raw = 0u, nc_raw = 0u;
    int ipu_has_prim = 0, ipu_had_eye = 0;
    int32_t best_bw = 0;
    int16_t best_bscore = -1;

    for (uint32_t i = 0u; i < n_ipu && ni_raw < 16u; ++i) {
        bh_build_bdet(&ipu_raw[ni_raw], &ipu_dets[i], 0u);
        int16_t thr = bafsm_regime_thr(ipu_raw[ni_raw].cls, (uint8_t)af_on);
        if (ipu_raw[ni_raw].score > thr) {
            if (bafsm_is_primary_cls(ipu_raw[ni_raw].cls)) {
                ipu_has_prim = 1;
                if ((ipu_raw[ni_raw].cls == Z8_BCLS_BODY || ipu_raw[ni_raw].cls == Z8_BCLS_FULLBODY) &&
                    ipu_raw[ni_raw].score > best_bscore) {
                    best_bscore = ipu_raw[ni_raw].score;
                    best_bw = (int32_t)ipu_raw[ni_raw].w;
                }
            }
            if (ipu_raw[ni_raw].cls == Z8_BCLS_REYE || ipu_raw[ni_raw].cls == Z8_BCLS_LEYE) {
                ipu_had_eye = 1;
            }
        }
        ni_raw++;
    }

    int32_t crop_x0 = (int32_t)st->last_crop_x0;
    int32_t crop_y0 = (int32_t)st->last_crop_y0;
    int32_t crop_w  = (st->last_crop_w > 0u) ? (int32_t)st->last_crop_w : 192;
    int32_t crop_h  = (st->last_crop_h > 0u) ? (int32_t)st->last_crop_h : 128;
    int is_zoom_1x  = (crop_w >= 364) ? 1 : 0; /* zoom <= ~1.05x */

    /* Optional 480x320 score>=830 Case A 1x Idle rescue gate */
    int use_case_a_830 = (!ipu_has_prim && !af_on && is_zoom_1x &&
                          (((cf & Z8_BHAF_CTRL_CASE_A_830) != 0u) ||
                           (in_w == 480u && (cf & Z8_BHAF_CTRL_NO_AUTO_830) == 0u))) ? 1 : 0;

    for (uint32_t i = 0u; i < n_c2 && nc_raw < 16u; ++i) {
        z8_bafsm_det_t d;
        bh_build_bdet(&d, &c2_dets[i], is_zoom_1x ? 1u : 2u);
        int16_t thr = bafsm_regime_thr(d.cls, (uint8_t)af_on);
        if (use_case_a_830 && d.score > thr && d.cls != Z8_BCLS_HEAD && d.score < 830) {
            st->last_case_a_gates++;
            continue;
        }
        if (d.score > thr && (d.cls == Z8_BCLS_BODY || d.cls == Z8_BCLS_FULLBODY) && d.score > best_bscore) {
            best_bscore = d.score;
            best_bw = (int32_t)d.w;
        }
        c2_raw[nc_raw++] = d;
    }

    int eff_bnp2_veto = (has_bnp2_veto && frame_luma >= 58u) ? 1 : 0;
    if (eff_bnp2_veto) st->bnp2_vetoes++;

    /* Dynamic max_zoom_q8 from live Layer 0 width + bundle in_w + tracked/current body width */
    int32_t est_bw = (best_bw > 0) ? best_bw : (st->bafsm.has_body ? (int32_t)st->bafsm.body_box.w : 0);
    uint16_t max_z = z8_bhaf_compute_max_zoom_q8(l0_w, in_w, est_bw);
    st->reserved_tail[Z8_BHAF_RT_MAX_ZOOM_Q8] = max_z;

    z8_bafsm_cfg_t cfg;
    z8_bafsm_default_cfg(&cfg, (uint8_t)(af_on ? 1u : 0u), max_z);
    cfg.enable_dyn_bnp2 = 0u; /* Handled explicitly via eff_bnp2_veto + mammal guard */
    cfg.is_zoom_1x      = (uint8_t)is_zoom_1x;
    if ((cf & Z8_BHAF_CTRL_FULL_1X) != 0u) {
        cfg.crop_mode = Z8_BAFSM_CROP_FIXED_ZOOM;
        cfg.fixed_zoom_q8 = Z8_BAFSM_ZOOM_1X;
    } else if ((cf & Z8_BHAF_CTRL_ADAPTIVE_ZOOM) == 0u) {
        cfg.crop_mode = Z8_BAFSM_CROP_FIXED_ZOOM;
        cfg.fixed_zoom_q8 = Z8_BAFSM_ZOOM_2X;
    }

    z8_bafsm_bnp2_t bnp;
    bnp.bird_logit_q8 = eff_bnp2_veto ? (int16_t)(-384) : (int16_t)128;
    bnp.valid         = eff_bnp2_veto ? 1u : 0u;
    bnp.crop_luma     = frame_luma;
    bnp.crop_luma_std = 32u;
    bnp.frame_luma    = frame_luma;

    z8_bafsm_out_t fout;
    z8_bafsm_asym_pool_t apool;
    z8_bafsm_asym_frame_step(
        &st->bafsm, &cfg, cur_seq,
        ipu_raw, ni_raw, c2_raw, nc_raw,
        crop_x0, crop_y0, crop_w, crop_h,
        (uint8_t)(((cf & Z8_BHAF_CTRL_EYE_VETO_V2) != 0u) ? 1u : 0u),
        &bnp, &fout, &apool
    );
    st->reserved_tail[Z8_BHAF_RT_EYE_VETO_V2_CNT] += apool.eye_veto_v2_cnt;
    st->reserved_tail[Z8_BHAF_RT_CC_EYE_NMS_CNT]  += apool.cc_eye_nms_cnt;
    st->reserved_tail[Z8_BHAF_RT_ZOOM_Q8]          = fout.next_crop.zoom_q8;

    int ipu_eye_vetoed = (apool.ipu_eye_vetoed_v2 != 0u) || (ipu_had_eye && !fout.eye_emitted);
    if (ipu_eye_vetoed) st->xed_total_vetoes++;

    /* 6. Panasonic S5 Adaptive AF Zone + 14x14 tiny-eye PDAF floor (SKIP_DOWNSTREAM_SHRINK) */
    z8_bafsm_af_sensor_t sens = { 16, 0, 0u, 0u, 0u, 0u };
    z8_bafsm_af_zone_t zout;
    z8_bafsm_compute_adaptive_af_zone(&st->bafsm, &fout, &sens, &zout);

    /* Mirror legacy summary fields in +0x0C0..+0x0F7 for 100% probe compatibility */
    st->fsm_state       = st->bafsm.state;
    st->acq_confirm_cnt = st->bafsm.cand_confirm_cnt;
    st->eye_lr_side     = st->bafsm.eye_side;
    st->eye_lr_streak   = st->bafsm.eye_switch_cnt;
    st->miss_eye        = st->bafsm.eye_miss;
    st->miss_head       = st->bafsm.head_miss;
    st->miss_body       = st->bafsm.body_miss;
    st->patrol_idx      = st->bafsm.patrol_idx;
    st->trk_cx          = st->bafsm.body_box.cx; st->trk_cy = st->bafsm.body_box.cy;
    st->trk_w           = st->bafsm.body_box.w;  st->trk_h  = st->bafsm.body_box.h;
    st->trk_score       = (uint16_t)(st->bafsm.body_box.score > 0 ? st->bafsm.body_box.score : 0);
    st->head_cx         = st->bafsm.head_box.cx; st->head_cy = st->bafsm.head_box.cy;
    st->head_w          = st->bafsm.head_box.w;  st->head_h  = st->bafsm.head_box.h;
    st->head_score      = (uint16_t)(st->bafsm.head_box.score > 0 ? st->bafsm.head_box.score : 0);
    st->eye_cx          = st->bafsm.eye_box.cx;  st->eye_cy = st->bafsm.eye_box.cy;
    st->eye_w           = st->bafsm.eye_box.w;   st->eye_h  = st->bafsm.eye_box.h;
    st->eye_score       = (uint16_t)(st->bafsm.eye_box.score > 0 ? st->bafsm.eye_box.score : 0);
    st->anchor_cx       = st->bafsm.anchor_cx;   st->anchor_cy = st->bafsm.anchor_cy;
    st->has_head        = st->bafsm.has_head;
    st->has_eye         = st->bafsm.has_eye;
    st->has_anchor      = st->bafsm.has_anchor;

    /* 7. Build 64-byte mailbox locally, then publish atomically word-by-word (0 LL-SC, TSan clean!) */
    uint32_t fl = 0u;
    uint8_t ptype = 0u;
    int used_c2_rescue = (!ipu_has_prim && fout.has_real_nn && fout.real_nn_primary.source != 0u) ? 1 : 0;
    int c2_confirmed_prim = 0;
    if (fout.has_active_target && !fout.is_hold) {
        if (fout.has_real_nn && fout.real_nn_primary.source != 0u) {
            c2_confirmed_prim = 1;
        } else if (nc_raw > 0u) {
            const z8_bafsm_det_t *ref_t = st->bafsm.has_body ? &st->bafsm.body_box : &fout.active_target;
            for (uint32_t j = 0u; j < nc_raw; ++j) {
                if (bafsm_is_primary_cls(c2_raw[j].cls) && c2_raw[j].score >= 450 &&
                    (bh_boxes_corrob_c2(ref_t, &c2_raw[j]) ||
                     (fout.has_real_nn && bh_boxes_corrob_c2(&fout.real_nn_primary, &c2_raw[j])))) {
                    c2_confirmed_prim = 1;
                    break;
                }
            }
        }
    }

    if (fout.has_active_target) {
        fl |= Z8_BHAF_FLAG_HAS_PRIMARY;
        if (c2_confirmed_prim) fl |= Z8_BHAF_FLAG_C2_CONFIRMED_PRIM;
        if (used_c2_rescue)    fl |= Z8_BHAF_FLAG_C2_RESCUE;
        if (fout.is_hold)      fl |= Z8_BHAF_FLAG_HOLD_ONLY;
    }
    if (st->bafsm.has_head && !fout.is_hold) { fl |= Z8_BHAF_FLAG_HAS_HEAD; ptype = 1u; }
    if (fout.eye_emitted) {
        fl |= Z8_BHAF_FLAG_HAS_EYE;
        if (st->bafsm.eye_box.cls == Z8_BCLS_REYE) { fl |= Z8_BHAF_FLAG_RIGHT_EYE; ptype = 3u; }
        else ptype = 2u;
    }
    if (ipu_eye_vetoed)                                   fl |= Z8_BHAF_FLAG_XED_VETO_EYE;
    if (zout.zone_mode != 0u && zout.w > 0 && zout.h > 0) fl |= Z8_BHAF_FLAG_HAS_AF_ZONE;
    if ((fout.flags & Z8_BAFSM_FLAG_SKIP_DOWNSTREAM_SHRINK) != 0u || zout.skip_downstream_shrink) {
        fl |= Z8_BHAF_FLAG_SKIP_DOWNSTREAM_SHRINK;
    }
    if (fout.flags & Z8_BAFSM_FLAG_LOCAL_RESEARCH)       fl |= Z8_BHAF_FLAG_LOCAL_RESEARCH;
    if (fout.flags & Z8_BAFSM_FLAG_REVERSAL_WIDEN)       fl |= Z8_BHAF_FLAG_REVERSAL_WIDEN;
    if (fout.flags & Z8_BAFSM_FLAG_POST_OCCL_RAMP)       fl |= Z8_BHAF_FLAG_POST_OCCL_RAMP;
    if (fout.flags & Z8_BAFSM_FLAG_EYE_TO_HEAD_FALLBACK) fl |= Z8_BHAF_FLAG_EYE_TO_HEAD_FALLBACK;
    if (fout.flags & Z8_BAFSM_FLAG_DEPTH_FREEZE)         fl |= Z8_BHAF_FLAG_DEPTH_FREEZE;

    z8_bhaf_mbox_t loc;
    bh_zero(&loc, (uint32_t)sizeof(loc));
    loc.frame_id     = frame_id;
    loc.flags        = fl;
    loc.fsm_state    = st->bafsm.state;
    loc.part_type    = ptype;
    loc.frame_luma   = frame_luma;
    loc.tile_idx     = fout.next_crop.patrol_tile;
    loc.body_cx      = fout.is_hold ? fout.active_target.cx : st->bafsm.body_box.cx;
    loc.body_cy      = fout.is_hold ? fout.active_target.cy : st->bafsm.body_box.cy;
    loc.body_w       = st->bafsm.body_box.w;
    loc.body_h       = st->bafsm.body_box.h;
    loc.body_score   = st->trk_score;
    loc.head_cx      = st->bafsm.head_box.cx;
    loc.head_cy      = st->bafsm.head_box.cy;
    loc.head_w       = st->bafsm.head_box.w;
    loc.head_h       = st->bafsm.head_box.h;
    loc.head_score   = st->head_score;
    loc.eye_cx       = fout.eye_emitted ? st->bafsm.eye_box.cx : 0;
    loc.eye_cy       = fout.eye_emitted ? st->bafsm.eye_box.cy : 0;
    loc.eye_w        = fout.eye_emitted ? st->bafsm.eye_box.w  : 0;
    loc.eye_h        = fout.eye_emitted ? st->bafsm.eye_box.h  : 0;
    loc.eye_score    = fout.eye_emitted ? st->eye_score        : 0u;
    loc.af_cx        = zout.cx;
    loc.af_cy        = zout.cy;
    loc.af_w         = zout.w;
    loc.af_h         = zout.h;
    loc.c2_top_score = c2_top;
    loc.infer_seq    = cur_seq;
    loc.reserved0    = ((uint32_t)fout.next_crop.zoom_q8 & 0xFFFFu) |
                       (((uint32_t)zout.zone_mode & 0xFFu) << 16) |
                       (((uint32_t)zout.skip_downstream_shrink & 0xFFu) << 24);

    uint32_t *mdst = (uint32_t *)&st->mbox;
    const uint32_t *msrc = (const uint32_t *)&loc;
    uint32_t pub_xy = ((uint32_t)crop_x0 & 0xFFFFu) | (((uint32_t)crop_y0 & 0xFFFFu) << 16);
    uint32_t pub_wh = ((uint32_t)crop_w  & 0xFFFFu) | (((uint32_t)crop_h  & 0xFFFFu) << 16);
    uint32_t s = __atomic_load_n(&mdst[0], __ATOMIC_RELAXED);
    if ((s & 1u) != 0u) s++;
    __atomic_store_n(&mdst[0], s + 1u, __ATOMIC_RELEASE);
    for (uint32_t w = 1u; w < (uint32_t)(sizeof(z8_bhaf_mbox_t) / 4u); ++w) {
        __atomic_store_n(&mdst[w], msrc[w], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&st->last_coarse_head_sample[Z8_BHAF_PUB_CROP_XY_IDX], pub_xy, __ATOMIC_RELAXED);
    __atomic_store_n(&st->last_coarse_head_sample[Z8_BHAF_PUB_CROP_WH_IDX], pub_wh, __ATOMIC_RELAXED);
    __atomic_store_n(&mdst[0], s + 2u, __ATOMIC_RELEASE);
}

/* ============================================================================
 * 6. Hook B1 Integration (Host-Testable + Bare-Metal EL1, SKIP_DOWNSTREAM_SHRINK)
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

BH_F2_SEC
uint32_t z8_bhaf_b1_apply_with_state(
    volatile z8_bhaf_state_t *st,
    void                     *pkt_void,
    int32_t                  *io_final_slot,
    int32_t                   fw,
    int32_t                   fh,
    uint32_t                  ref_fid,
    int                       pan_now,
    uint32_t                  gyro_state
) {
    if (!st || !pkt_void || !io_final_slot || fw <= 0 || fh <= 0) return 0u;
    if (__atomic_load_n((const uint32_t *)&st->magic, __ATOMIC_ACQUIRE) != Z8_BHAF_MAGIC ||
        __atomic_load_n((const uint32_t *)&st->version, __ATOMIC_RELAXED) != Z8_BHAF_VERSION ||
        __atomic_load_n((const uint32_t *)&st->active, __ATOMIC_ACQUIRE) == 0u) {
        return 0u;
    }
    uint32_t cf = __atomic_load_n((const uint32_t *)&st->ctrl_flags, __ATOMIC_RELAXED);
    if ((cf & Z8_BHAF_CTRL_ARMED) == 0u || (cf & Z8_BHAF_CTRL_SHADOW_ONLY) != 0u) return 0u;

    z8_bhaf_mbox_t mb;
    int32_t pub_cx0 = 0, pub_cy0 = 0, pub_cw = 0, pub_ch = 0;
    if (!bh_mbox_read_with_crop(st, &mb, &pub_cx0, &pub_cy0, &pub_cw, &pub_ch)) return 0u;

    z8_af_subject_packet_t *pkt = (z8_af_subject_packet_t *)pkt_void;
    z8_af_subject_entry_t *e0 = &pkt->entries[0];
    int32_t cur_slot = *io_final_slot;
    volatile z8_async_af_telem_t *asy = z8_asy1_get();
    int32_t age = (int32_t)(ref_fid - mb.frame_id);
    /* j7 fix #2: Core 2 stamps mb.frame_id before ~21 ms crop+NPU+dec, and Nikon CV_GYRO_STATE
     * reports 1 (PAN) during AF-ON even on a tripod; tolerate 4 frames pan / 6 frames static so
     * normal 27.9 Hz vs 30 Hz beat (age 2..4) does not drop valid Core 2 arbitration as stale. */
    int32_t max_age = pan_now ? 4 : 6;
    uint32_t age_b = (uint32_t)(uint8_t)(int8_t)((age < -128) ? -128 : ((age > 127) ? 127 : age));
    uint32_t meta_base = age_b |
                         (((e0->subject_type & 0xFu) | ((e0->aux_code & 0xFu) << 4)) << 8) |
                         ((((uint32_t)cur_slot & 0xFu) | (((uint32_t)st->_pad_fsm[0] & 0xFu) << 4)) << 16) |
                         (pan_now ? (1u << 31) : 0u);
    if (age < -2 || age > max_age) {
        if (asy) {
            __atomic_store_n((uint32_t *)&asy->bird_stale_drops,
                             __atomic_load_n((const uint32_t *)&asy->bird_stale_drops, __ATOMIC_RELAXED) + 1u,
                             __ATOMIC_RELAXED);
            __atomic_store_n((uint32_t *)&asy->bird_b1_last_meta, meta_base | (1u << 24), __ATOMIC_RELAXED);
            __atomic_store_n((uint32_t *)&asy->bird_b1_last_confs, ((uint32_t)mb.c2_top_score << 16), __ATOMIC_RELAXED);
        }
        return 0u;
    }
    if ((mb.flags & Z8_BHAF_FLAG_HOLD_ONLY) != 0u && asy) {
        __atomic_store_n((uint32_t *)&asy->bird_b1_pred_hold_seen,
                         __atomic_load_n((const uint32_t *)&asy->bird_b1_pred_hold_seen, __ATOMIC_RELAXED) + 1u,
                         __ATOMIC_RELAXED);
    }

    uint32_t ret_flags = 0u;

    /* Track real-bird confirmation streak (st->_pad_fsm[0]) & empty streak (st->_pad_fsm[1]) for
     * j3/j7 subject-level confirmation veto with Sony-style hysteresis:
     *   - New unconfirmed subjects (confirmed_streak < 2) when Core 2 fresh real-NN sees 0 bird
     *     are rejected at the SUBJECT level (clearing twig Eye/Head/Body instead of Eye->Head fallback).
     *   - Confirmed real birds (confirmed_streak >= 2) retain low-threshold continuation & Eye->Head fallback. */
    if (cur_slot < 0 || cur_slot == 4) {
        uint8_t emp = st->_pad_fsm[1];
        if (emp < 16u) emp++;
        st->_pad_fsm[1] = emp;
        if (emp >= 4u) st->_pad_fsm[0] = 0u;
    }

    /* Case A: IPU0 missed (cur_slot < 0 or Unknown slot 4), Core 2 HD Rescue hit! */
    if ((cur_slot < 0 || cur_slot == 4) &&
        (cf & Z8_BHAF_CTRL_ALLOW_RESCUE) != 0u &&
        (mb.flags & Z8_BHAF_FLAG_HAS_PRIMARY) != 0u &&
        (mb.flags & Z8_BHAF_FLAG_C2_RESCUE) != 0u &&
        (mb.flags & Z8_BHAF_FLAG_HOLD_ONLY) == 0u) {
        if (pkt->entry_count == 0u) pkt->entry_count = 1u;
        bh_clear_entry_parts(e0);
        e0->group_id     = 31;
        e0->priority_inv = 0u;
        e0->subject_type = 1u; /* Stock ROM Bird/Animal (0x410FAC20 LUT[2] = 1) */
        e0->aux_code     = 2u; /* Bird (satisfies AfService 0x40DA4F98 & 0x40DA513C) */
        bh_set_part_scaled(&e0->head, mb.body_cx, mb.body_cy, mb.body_w, mb.body_h, fw, fh, mb.body_score);
        int32_t new_slot = 1;
        if (mb.flags & Z8_BHAF_FLAG_HAS_HEAD) {
            bh_set_part_scaled(&e0->face, mb.head_cx, mb.head_cy, mb.head_w, mb.head_h, fw, fh, mb.head_score);
            new_slot = 0;
        }
        if ((mb.flags & Z8_BHAF_FLAG_HAS_EYE) != 0u && mb.eye_w > 0 && mb.eye_h > 0) {
            int is_r = ((mb.flags & Z8_BHAF_FLAG_RIGHT_EYE) != 0u);
            z8_af_subject_part_t *ep = is_r ? &e0->eye_right : &e0->eye_left;
            bh_set_part_scaled(ep, mb.eye_cx, mb.eye_cy, mb.eye_w, mb.eye_h, fw, fh, mb.eye_score);
            new_slot = is_r ? 3 : 2;
            if ((mb.flags & Z8_BHAF_FLAG_SKIP_DOWNSTREAM_SHRINK) != 0u) {
                int32_t fw14 = bh_max32(12, (14 * fw + 192) / 384);
                int32_t fh14 = bh_max32(12, (14 * fh + 128) / 256);
                if (ep->w < fw14) ep->w = (int16_t)fw14;
                if (ep->h < fh14) ep->h = (int16_t)fh14;
                ret_flags |= Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK;
            }
        }
        uint64_t t_now = bh_now_us_safe();
        if (t_now != 0u) pkt->timestamp = t_now;
        *io_final_slot = new_slot;
        st->_pad_fsm[1] = 0u;
        if (st->_pad_fsm[0] < 16u) st->_pad_fsm[0]++;
        __atomic_store_n((uint32_t *)&st->b1_rescue_hits,
                         __atomic_load_n((const uint32_t *)&st->b1_rescue_hits, __ATOMIC_RELAXED) + 1u,
                         __ATOMIC_RELAXED);
        if (asy) {
            __atomic_store_n((uint32_t *)&asy->bird_b1_last_meta, meta_base | (1u << 25), __ATOMIC_RELAXED);
            __atomic_store_n((uint32_t *)&asy->bird_b1_last_confs, ((uint32_t)mb.c2_top_score << 16) | (uint32_t)mb.body_score, __ATOMIC_RELAXED);
        }
        ret_flags |= Z8_BHAF_B1_RET_MUTATED;
        return ret_flags;
    }

    /* Case B: IPU0 detected a bird -> Subject-confirm veto + Xed/Eye-Veto v2 + Core 2 HD Eye refine + S5 AF Zone.
     * j7 fix #1: Nikon ROM 0x410FAC20 LUT {0,1,1,2,2,2,2,3} encodes native Animal (aux=1) & Bird (aux=2)
     * as subject_type==1u, whereas B1 synthetic Bird/Animal uses subject_type==2u (aux=0|ANIMAL_ENTIRE|gid=31).
     * Strictly reject native Human (0,0), B1 Human (1,0), native Vehicle (2,3..6), and B1 Vehicle (3,*). */
    (void)gyro_state;
    if (cur_slot >= 0 && cur_slot != 4) {
        int is_native_bird = (e0->subject_type == 1u && (e0->aux_code == 1u || e0->aux_code == 2u));
        int is_b1_bird     = (e0->subject_type == 2u &&
                              (e0->aux_code == 0u ||
                               e0->aux_code == (uint32_t)Z8_CAT_ANIMAL_ENTIRE ||
                               e0->group_id == 31));
        if (!is_native_bird && !is_b1_bird) {
            if (asy) {
                __atomic_store_n((uint32_t *)&asy->bird_b1_nonbird_skips,
                                 __atomic_load_n((const uint32_t *)&asy->bird_b1_nonbird_skips, __ATOMIC_RELAXED) + 1u,
                                 __ATOMIC_RELAXED);
                __atomic_store_n((uint32_t *)&asy->bird_b1_last_meta, meta_base, __ATOMIC_RELAXED);
            }
            return 0u;
        }
        if (asy) {
            __atomic_store_n((uint32_t *)&asy->bird_b1_caseb_entries,
                             __atomic_load_n((const uint32_t *)&asy->bird_b1_caseb_entries, __ATOMIC_RELAXED) + 1u,
                             __ATOMIC_RELAXED);
        }
        st->_pad_fsm[1] = 0u; /* active subject -> clear empty streak */

        /* j7 fix #4: Unify native ROM vs B1 synthetic Head/Body slot semantics:
         *   - Native ROM Bird/Animal (0x410FAB74): face(slot 0)=AnimalH (Head), head(slot 1)=AnimalE (Body)
         *   - B1 semantic Bird/Animal:             face(slot 0)=AnimalH (Head), body(slot 5)=AnimalE (Body)
         *   - Legacy/CaseA synthetic Bird:         head(slot 1)=Head,           body(slot 5)=Body */
        z8_af_subject_part_t *bird_head = (z8_af_subject_part_t *)0;
        z8_af_subject_part_t *bird_body = (z8_af_subject_part_t *)0;
        int32_t bird_head_slot = -1;
        int32_t bird_body_slot = -1;
        if (is_native_bird) {
            if (e0->face.detect_status != 8u && e0->face.w > 0 && e0->face.h > 0) {
                bird_head = &e0->face; bird_head_slot = 0;
            }
            if (e0->head.detect_status != 8u && e0->head.w > 0 && e0->head.h > 0) {
                bird_body = &e0->head; bird_body_slot = 1;
            }
        } else {
            if (e0->face.detect_status != 8u && e0->face.w > 0 && e0->face.h > 0) {
                bird_head = &e0->face; bird_head_slot = 0;
            } else if (e0->head.detect_status != 8u && e0->head.w > 0 && e0->head.h > 0) {
                bird_head = &e0->head; bird_head_slot = 1;
            }
            if (e0->body.detect_status != 8u && e0->body.w > 0 && e0->body.h > 0) {
                bird_body = &e0->body; bird_body_slot = 5;
            }
        }
        int32_t head_conf = bird_head ? bird_head->conf : 0;
        int32_t body_conf = bird_body ? bird_body->conf : 0;
        int32_t max_hb_conf = (head_conf >= body_conf) ? head_conf : body_conf;
        uint32_t max_hb_u16 = (max_hb_conf <= 0) ? 0u : ((max_hb_conf > 65535) ? 65535u : (uint32_t)max_hb_conf);
        uint32_t act_bits = (1u << 26); /* bit26 = Case B entered */

        /* Multi-bird crop coverage guard (k6 Fix 3a): use the exact seqlock-published crop ROI
         * (pub_crop) that produced `mb` so async Core 2 crop updates for Frame N+1 NEVER tear
         * against Frame N's mailbox! Fallback to st->last_crop_* only if pub_cw==0 (legacy tests). */
        int e0_in_c2_crop = 1;
        {
            const z8_af_subject_part_t *ref_p = bird_head ? bird_head : bird_body;
            if (!ref_p && (cur_slot == 2 || cur_slot == 3)) {
                ref_p = (cur_slot == 2) ? &e0->eye_left : &e0->eye_right;
            }
            int32_t lc_x0 = (pub_cw > 0 && pub_ch > 0) ? pub_cx0 : (int32_t)st->last_crop_x0;
            int32_t lc_y0 = (pub_cw > 0 && pub_ch > 0) ? pub_cy0 : (int32_t)st->last_crop_y0;
            int32_t lc_w  = (pub_cw > 0 && pub_ch > 0) ? pub_cw  : (int32_t)st->last_crop_w;
            int32_t lc_h  = (pub_cw > 0 && pub_ch > 0) ? pub_ch  : (int32_t)st->last_crop_h;
            if (ref_p && ref_p->w > 0 && ref_p->h > 0 && lc_w > 0 && lc_h > 0 && lc_w < 380) {
                int32_t e0_cx = ((int32_t)ref_p->cx * 384 + (fw >> 1)) / fw;
                int32_t e0_cy = ((int32_t)ref_p->cy * 256 + (fh >> 1)) / fh;
                if (e0_cx < lc_x0 + 4 || e0_cx > lc_x0 + lc_w - 4 ||
                    e0_cy < lc_y0 + 4 || e0_cy > lc_y0 + lc_h - 4) {
                    e0_in_c2_crop = 0;
                }
            }
        }

        z8_bird_caseb_veto_in_t vin;
        vin.subj_veto_en   = ((cf & Z8_BHAF_CTRL_SUBJ_CONFIRM_VETO) != 0u) ? 1u : 0u;
        vin.c2_fresh_real  = (e0_in_c2_crop && age <= max_age && (mb.flags & Z8_BHAF_FLAG_HOLD_ONLY) == 0u) ? 1u : 0u;
        /* k6 Fix 5: require Z8_BHAF_FLAG_C2_CONFIRMED_PRIM so IPU0-only detections with Core 2 empty
         * NEVER falsely set c2_fresh_pos=1 or farm cstk>=2 immunity! */
        vin.c2_has_primary = ((mb.flags & Z8_BHAF_FLAG_C2_CONFIRMED_PRIM) != 0u) ? 1u : 0u;
        vin.cstk_in        = st->_pad_fsm[0];
        vin.c2_top_score   = mb.c2_top_score;
        vin.head_conf      = head_conf;
        vin.body_conf      = body_conf;

        z8_bird_caseb_veto_out_t vout;
        z8_bird_caseb_veto_step(&vin, &vout);

        /* k7 Fix 3: Large close-up bird dual-part protection (v5 misses 22.8% of >=240px birds!).
         * Require BOTH large Body (>=120 px @ >=840) AND valid Head (>=800), OR giant close-up
         * Head (>=90 px @ >=880) so close-up trunks/dogs/kites stay 100% vetoed while real giant
         * birds are never falsely cleared when Core 2 v5 drops out on feathers! */
        int32_t bw384 = bird_body ? (((int32_t)bird_body->w * 384 + (fw >> 1)) / fw) : 0;
        int32_t bh256 = bird_body ? (((int32_t)bird_body->h * 256 + (fh >> 1)) / fh) : 0;
        int32_t hw384 = bird_head ? (((int32_t)bird_head->w * 384 + (fw >> 1)) / fw) : 0;
        int32_t hh256 = bird_head ? (((int32_t)bird_head->h * 256 + (fh >> 1)) / fh) : 0;
        int32_t body_span384 = bh_max32(bw384, bh256);
        int32_t head_span384 = bh_max32(hw384, hh256);
        int large_bird_dual_part =
            ((body_span384 >= 120 && body_conf >= 840 && bird_head != (z8_af_subject_part_t *)0 && head_conf >= 800) ||
             (head_span384 >= 90  && head_conf >= 880)) ? 1 : 0;
        if (large_bird_dual_part && vout.veto_subject != 0u) {
            vout.veto_subject = 0u;
        }

        int c2_fresh_real   = (int)vin.c2_fresh_real;
        int c2_fresh_pos    = (int)vout.c2_fresh_pos;
        int c2_fresh_neg    = (int)vout.c2_fresh_neg;
        int strong_ipu_head = (bird_head != (z8_af_subject_part_t *)0 && bird_head->conf >= 880);
        int strong_ipu_body = (bird_body != (z8_af_subject_part_t *)0 && bird_body->conf >= 840);
        uint8_t cstk        = vout.cstk_out;
        st->_pad_fsm[0]     = cstk;
        meta_base = age_b |
                    (((e0->subject_type & 0xFu) | ((e0->aux_code & 0xFu) << 4)) << 8) |
                    ((((uint32_t)cur_slot & 0xFu) | (((uint32_t)cstk & 0xFu) << 4)) << 16) |
                    (pan_now ? (1u << 31) : 0u);
        if (asy) {
            __atomic_store_n((uint32_t *)&asy->bird_confirmed_streak, (uint32_t)cstk, __ATOMIC_RELAXED);
            __atomic_store_n((uint32_t *)&asy->bird_b1_last_confs,
                             ((uint32_t)mb.c2_top_score << 16) | max_hb_u16, __ATOMIC_RELAXED);
        }
        if (vout.veto_subject != 0u) {
            /* Subject-level twig veto: reject entire uncorroborated new subject (Eye/Head/Body)
             * rather than downgrading Eye -> false Head/Body! */
            bh_clear_entry_parts(e0);
            e0->priority_inv = 2u;
            *io_final_slot = -1;
            __atomic_store_n((uint32_t *)&st->b1_xed_vetoes,
                             __atomic_load_n((const uint32_t *)&st->b1_xed_vetoes, __ATOMIC_RELAXED) + 1u,
                             __ATOMIC_RELAXED);
            if (asy) {
                __atomic_store_n((uint32_t *)&asy->bird_strict_eye_vetoes,
                                 __atomic_load_n((const uint32_t *)&asy->bird_strict_eye_vetoes, __ATOMIC_RELAXED) + 1u,
                                 __ATOMIC_RELAXED);
                __atomic_store_n((uint32_t *)&asy->bird_subj_confirm_vetoes,
                                 __atomic_load_n((const uint32_t *)&asy->bird_subj_confirm_vetoes, __ATOMIC_RELAXED) + 1u,
                                 __ATOMIC_RELAXED);
                __atomic_store_n((uint32_t *)&asy->bird_b1_last_meta, meta_base | act_bits | (1u << 27), __ATOMIC_RELAXED);
            }
            ret_flags |= (Z8_BHAF_B1_RET_MUTATED | Z8_BHAF_B1_RET_EYE_VETOED);
            return ret_flags;
        }
        if ((cf & Z8_BHAF_CTRL_ALLOW_XED) != 0u) {
            if (cur_slot == 2 || cur_slot == 3) {
                z8_af_subject_part_t *ep = (cur_slot == 2) ? &e0->eye_left : &e0->eye_right;
                int geom_bad = 0;
                if (bird_head != (z8_af_subject_part_t *)0 && ep->w > 0 && ep->h > 0) {
                    int32_t dx = bh_abs32((int32_t)ep->cx - (int32_t)bird_head->cx);
                    int32_t dy = bh_abs32((int32_t)ep->cy - (int32_t)bird_head->cy);
                    int32_t elong = bh_max32(ep->w, ep->h), hlong = bh_max32(bird_head->w, bird_head->h);
                    if (dx > ((int32_t)bird_head->w >> 1) + (((int32_t)bird_head->w * 22) / 100) ||
                        dy > ((int32_t)bird_head->h >> 1) + (((int32_t)bird_head->h * 22) / 100) ||
                        (elong * 256 > hlong * 192)) {
                        geom_bad = 1;
                    }
                }
                int strict_eye_bad = 0;
                if (bird_head == (z8_af_subject_part_t *)0 &&
                    bird_body != (z8_af_subject_part_t *)0 &&
                    ep->w > 0 && ep->h > 0) {
                    int32_t bdx = bh_abs32((int32_t)ep->cx - (int32_t)bird_body->cx);
                    int32_t bdy = bh_abs32((int32_t)ep->cy - (int32_t)bird_body->cy);
                    if (bdx > ((int32_t)bird_body->w >> 1) + 8 || bdy > ((int32_t)bird_body->h >> 1) + 8) {
                        strict_eye_bad = 1;
                    } else if (body_span384 >= 110 && (mb.flags & Z8_BHAF_FLAG_HAS_HEAD) == 0u) {
                        /* k7 Fix 2: On large close-up birds (>=110 px) with NO Head box at all,
                         * reject body-only feather eyes and fall back cleanly to Body! */
                        strict_eye_bad = 1;
                    }
                }
                /* j7 fix #2: Match strict_eye age window to c2_fresh_real (<=max_age) instead of hardcoded <=2 */
                if ((cf & Z8_BHAF_CTRL_STRICT_EYE) != 0u &&
                    c2_fresh_real && (mb.flags & Z8_BHAF_FLAG_HAS_EYE) == 0u) {
                    if ((mb.flags & Z8_BHAF_FLAG_HAS_PRIMARY) != 0u &&
                        (mb.flags & Z8_BHAF_FLAG_EYE_TO_HEAD_FALLBACK) != 0u) {
                        strict_eye_bad = 1;
                    } else if (c2_fresh_neg) {
                        /* Core 2 fresh real-NN sees no bird & no eye: veto uncorroborated IPU0
                         * twig/AF-ON eyes unless IPU0 has a high-confidence head (>=880) or
                         * strong Idle-grade body (>=840). */
                        if (!strong_ipu_head && !strong_ipu_body) {
                            strict_eye_bad = 1;
                        }
                    }
                }
                /* k6 Fix 3b: XED_VETO_EYE only applies when e0 actually fell inside Core 2's crop! */
                if ((e0_in_c2_crop && (mb.flags & Z8_BHAF_FLAG_XED_VETO_EYE) != 0u) || geom_bad || strict_eye_bad) {
                    e0->eye_left.detect_status  = 8u;
                    e0->eye_right.detect_status = 8u;
                    if (bird_head_slot >= 0)      *io_final_slot = bird_head_slot;
                    else if (bird_body_slot >= 0) *io_final_slot = bird_body_slot;
                    else                          *io_final_slot = 4;
                    __atomic_store_n((uint32_t *)&st->b1_xed_vetoes,
                                     __atomic_load_n((const uint32_t *)&st->b1_xed_vetoes, __ATOMIC_RELAXED) + 1u,
                                     __ATOMIC_RELAXED);
                    if (asy) {
                        __atomic_store_n((uint32_t *)&asy->bird_eye_fallbacks,
                                         __atomic_load_n((const uint32_t *)&asy->bird_eye_fallbacks, __ATOMIC_RELAXED) + 1u,
                                         __ATOMIC_RELAXED);
                        if (strict_eye_bad) {
                            __atomic_store_n((uint32_t *)&asy->bird_strict_eye_vetoes,
                                             __atomic_load_n((const uint32_t *)&asy->bird_strict_eye_vetoes, __ATOMIC_RELAXED) + 1u,
                                             __ATOMIC_RELAXED);
                        }
                        __atomic_store_n((uint32_t *)&asy->bird_b1_last_meta, meta_base | act_bits | (1u << 28), __ATOMIC_RELAXED);
                    }
                    ret_flags |= (Z8_BHAF_B1_RET_MUTATED | Z8_BHAF_B1_RET_EYE_VETOED);
                    return ret_flags;
                }
            }
            if ((cur_slot == 0 || cur_slot == 1 || cur_slot == 5) &&
                (mb.flags & Z8_BHAF_FLAG_HAS_EYE) != 0u &&
                (mb.flags & Z8_BHAF_FLAG_HOLD_ONLY) == 0u &&
                mb.eye_w > 0 && mb.eye_h > 0 && age <= (pan_now ? 3 : 4)) {
                /* k7 Fix 2: Anchor Eye Refine strictly to bird_head when present; on large birds
                 * (>=110 px) without bird_head, require Core 2 HAS_HEAD so feather spots on a
                 * giant torso never hijack Eye AF! */
                int allow_refine = (bird_head != (z8_af_subject_part_t *)0 ||
                                    body_span384 < 110 ||
                                    (mb.flags & Z8_BHAF_FLAG_HAS_HEAD) != 0u) ? 1 : 0;
                z8_af_subject_part_t *sp = bird_head ? bird_head
                                         : ((cur_slot == 0) ? &e0->face
                                         :  (cur_slot == 1) ? &e0->head : &e0->body);
                int32_t ecx = ((int32_t)mb.eye_cx * fw + 192) / 384;
                int32_t ecy = ((int32_t)mb.eye_cy * fh + 128) / 256;
                int32_t dx = bh_abs32(ecx - (int32_t)sp->cx);
                int32_t dy = bh_abs32(ecy - (int32_t)sp->cy);
                if (allow_refine && sp->w > 0 && sp->h > 0 &&
                    dx <= ((int32_t)sp->w * 5) / 8 + 12 &&
                    dy <= ((int32_t)sp->h * 5) / 8 + 12) {
                    int is_r = ((mb.flags & Z8_BHAF_FLAG_RIGHT_EYE) != 0u);
                    z8_af_subject_part_t *ep = is_r ? &e0->eye_right : &e0->eye_left;
                    bh_set_part_scaled(ep, mb.eye_cx, mb.eye_cy, mb.eye_w, mb.eye_h, fw, fh, mb.eye_score);
                    *io_final_slot = is_r ? 3 : 2;
                    __atomic_store_n((uint32_t *)&st->b1_eye_refines,
                                     __atomic_load_n((const uint32_t *)&st->b1_eye_refines, __ATOMIC_RELAXED) + 1u,
                                     __ATOMIC_RELAXED);
                    if (asy) {
                        __atomic_store_n((uint32_t *)&asy->bird_b1_real_nn_applied,
                                         __atomic_load_n((const uint32_t *)&asy->bird_b1_real_nn_applied, __ATOMIC_RELAXED) + 1u,
                                         __ATOMIC_RELAXED);
                    }
                    act_bits |= (1u << 29);
                    ret_flags |= (Z8_BHAF_B1_RET_MUTATED | Z8_BHAF_B1_RET_EYE_REFINED);
                }
            }
        }

        /* Panasonic S5 Adaptive AF Zone + 14x14 Tiny-Eye Floor emitting SKIP_DOWNSTREAM_SHRINK.
         * k7 Fix 1:
         *   - NEVER let a tiny eye/sub-head mb.af_w overwrite a large Head/Body box! Only apply
         *     mb.af_w/h when mb.part_type matches the same part tier (Head<->Head or Body<->Body)
         *     and never crush sp below 0.72x of its original size.
         *   - ALWAYS emit Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK once AF_ZONE shrinks sp so Hook B1
         *     NEVER double-shrinks Body by 68% on top of 75%! */
        if ((cf & Z8_BHAF_CTRL_ALLOW_AF_ZONE) != 0u) {
            int32_t fs = *io_final_slot;
            if (fs == 0 || fs == 1 || fs == 5) {
                z8_af_subject_part_t *sp = (fs == 0) ? &e0->face : (fs == 1) ? &e0->head : &e0->body;
                int32_t min_d = (18 * fw + 192) / 384;
                int32_t thr_d = (28 * fw + 192) / 384;
                if (sp->w >= thr_d && sp->h >= thr_d) {
                    int32_t fl_w = bh_max32(min_d, ((int32_t)sp->w * 184 + 128) >> 8); /* >= 72% floor */
                    int32_t fl_h = bh_max32(min_d, ((int32_t)sp->h * 184 + 128) >> 8);
                    int32_t zw = bh_clamp32(((int32_t)sp->w * 192 + 128) >> 8, fl_w, fw);
                    int32_t zh = bh_clamp32(((int32_t)sp->h * 192 + 128) >> 8, fl_h, fh);
                    int same_tier = ((fs == bird_head_slot && mb.part_type == 1u) ||
                                     (fs == bird_body_slot && mb.part_type == 0u)) ? 1 : 0;
                    if (same_tier && (mb.flags & Z8_BHAF_FLAG_HAS_AF_ZONE) != 0u && mb.af_w > 0 && mb.af_h > 0) {
                        int32_t mzw = ((int32_t)mb.af_w * fw + 192) / 384;
                        int32_t mzh = ((int32_t)mb.af_h * fh + 128) / 256;
                        if (mzw >= fl_w && mzw < zw) zw = mzw;
                        if (mzh >= fl_h && mzh < zh) zh = mzh;
                    }
                    if (zw < sp->w || zh < sp->h) {
                        sp->w = (int16_t)zw; sp->h = (int16_t)zh;
                        __atomic_store_n((uint32_t *)&st->b1_afzone_hits,
                                         __atomic_load_n((const uint32_t *)&st->b1_afzone_hits, __ATOMIC_RELAXED) + 1u,
                                         __ATOMIC_RELAXED);
                        act_bits |= (1u << 30);
                        ret_flags |= (Z8_BHAF_B1_RET_MUTATED | Z8_BHAF_B1_RET_AFZONE_SHRUNK |
                                      Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK);
                    }
                }
            } else if (fs == 2 || fs == 3) {
                /* j7 fix #3: Never expand an uncorroborated IPU0-only eye (silent Core 2, cstk < 2)
                 * into a 14x14 PDAF box! Only apply tiny-eye floor when refined/confirmed. */
                int eye_corroborated = ((ret_flags & Z8_BHAF_B1_RET_EYE_REFINED) != 0u ||
                                        c2_fresh_pos || cstk >= 2u);
                if (eye_corroborated) {
                    z8_af_subject_part_t *sp = (fs == 2) ? &e0->eye_left : &e0->eye_right;
                    const z8_af_subject_part_t *clamp_ref = bird_head ? bird_head : bird_body;
                    int32_t floor_w = bh_max32(12, (14 * fw + 192) / 384);
                    int32_t floor_h = bh_max32(12, (14 * fh + 128) / 256);
                    int32_t ceil_w  = (24 * fw + 192) / 384;
                    int32_t ceil_h  = (24 * fh + 128) / 256;
                    if (sp->w > 0 && sp->h > 0 &&
                        (sp->w < floor_w || sp->h < floor_h || (mb.flags & Z8_BHAF_FLAG_SKIP_DOWNSTREAM_SHRINK) != 0u)) {
                        int32_t nw = (sp->w < floor_w) ? floor_w : (int32_t)sp->w;
                        int32_t nh = (sp->h < floor_h) ? floor_h : (int32_t)sp->h;
                        if (clamp_ref && clamp_ref->w >= floor_w && nw > clamp_ref->w) nw = clamp_ref->w;
                        if (clamp_ref && clamp_ref->h >= floor_h && nh > clamp_ref->h) nh = clamp_ref->h;
                        if (nw != sp->w || nh != sp->h) {
                            sp->w = (int16_t)nw; sp->h = (int16_t)nh;
                            __atomic_store_n((uint32_t *)&st->b1_afzone_hits,
                                             __atomic_load_n((const uint32_t *)&st->b1_afzone_hits, __ATOMIC_RELAXED) + 1u,
                                             __ATOMIC_RELAXED);
                            act_bits |= (1u << 30);
                            ret_flags |= (Z8_BHAF_B1_RET_MUTATED | Z8_BHAF_B1_RET_AFZONE_SHRUNK);
                        }
                        __atomic_store_n((uint32_t *)&st->last_skip_shrinks,
                                         __atomic_load_n((const uint32_t *)&st->last_skip_shrinks, __ATOMIC_RELAXED) + 1u,
                                         __ATOMIC_RELAXED);
                        ret_flags |= Z8_BHAF_B1_RET_SKIP_DOWNSTREAM_SHRINK;
                    } else if (sp->w > ceil_w || sp->h > ceil_h) {
                        int32_t hw = (clamp_ref && clamp_ref->w > 0) ? (int32_t)clamp_ref->w : (int32_t)sp->w;
                        int32_t hh = (clamp_ref && clamp_ref->h > 0) ? (int32_t)clamp_ref->h : (int32_t)sp->h;
                        int32_t nw = bh_clamp32((hw * 76 + 128) >> 8, floor_w, ceil_w);
                        int32_t nh = bh_clamp32((hh * 76 + 128) >> 8, floor_h, ceil_h);
                        if (nw < sp->w || nh < sp->h) {
                            sp->w = (int16_t)nw; sp->h = (int16_t)nh;
                            __atomic_store_n((uint32_t *)&st->b1_afzone_hits,
                                             __atomic_load_n((const uint32_t *)&st->b1_afzone_hits, __ATOMIC_RELAXED) + 1u,
                                             __ATOMIC_RELAXED);
                            act_bits |= (1u << 30);
                            ret_flags |= (Z8_BHAF_B1_RET_MUTATED | Z8_BHAF_B1_RET_AFZONE_SHRUNK);
                        }
                    }
                }
            }
        }
        if (asy) {
            __atomic_store_n((uint32_t *)&asy->bird_b1_last_meta, meta_base | act_bits, __ATOMIC_RELAXED);
        }
    }
    return ret_flags;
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
    e0->subject_type = 0u; /* Stock ROM Human (0x410FAC20 LUT[0] = 0; unlocks 0x40DA58B8 face gain) */
    e0->aux_code     = 0u;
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
 * 7. Bare-Metal Runtime: HIL Arming, Split-Strip HD Crop, Active Core 2 Slot 36 & Hook B1
 * ============================================================================ */

#ifndef Z8_BHAF_HOST_TEST

static volatile z8_bhaf_state_t *bh_state_get(void) {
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
    volatile z8_bhaf_state_t *st = bh_state_get();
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

/* Track 2 Bird-HD-Crop-30Hz Platform Callbacks (Phase A <150 us + Phase B L1-NEON 64B burst) */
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
static uint32_t bh_collect_ipu_bird_dets(
    const z8_subject_db_t *db,
    int32_t                cv_w,
    int32_t                cv_h,
    z8_bhaf_det_t         *out,
    uint32_t               max_out
) {
    if (!db || cv_w <= 0 || cv_h <= 0) return 0u;
    uint32_t n = 0u;
    static const uint8_t k_cats[4] = {
        Z8_CAT_ANIMAL_ENTIRE, Z8_CAT_ANIMAL_HEAD, Z8_CAT_ANIMAL_LEYE, Z8_CAT_ANIMAL_REYE
    };
    static const uint8_t k_cids[4] = {
        Z8_BHAF_CLS_BODY, Z8_BHAF_CLS_HEAD, Z8_BHAF_CLS_LEYE, Z8_BHAF_CLS_REYE
    };
    int32_t pri_gid = -1;
    const volatile uint32_t *zsp_p = (const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A11725000);
    if (zsp_p[0] == 0x3150535Au) pri_gid = (int32_t)zsp_p[0x40u / 4u];
    if (pri_gid < 0) {
        const volatile Z8AfB1State *b1p = (const volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
        if (b1p && b1p->magic == Z8_AF_B1_MAGIC && b1p->bias_gid >= 0) pri_gid = b1p->bias_gid;
    }
    /* Pass 0: emit locked primary bird first so multi-bird flocks never truncate it; Pass 1: remaining birds */
    for (uint32_t pass = 0u; pass < 2u && n < max_out; ++pass) {
        if (pass == 0u && pri_gid < 0) continue;
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS && n < max_out; ++g) {
            const z8_subject_group_t *grp = &db->groups[g];
            if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) continue;
            if (pass == 0u && grp->group_id != pri_gid) continue;
            if (pass == 1u && grp->group_id == pri_gid) continue;
            for (uint32_t k = 0u; k < 4u && n < max_out; ++k) {
                int8_t slot = grp->part_slot[k_cats[k]];
                if (slot < 0 || slot >= (int8_t)Z8_MAX_PARTS_PER_CAT) continue;
                const z8_subject_part_t *p = &db->banks[k_cats[k]].parts[(uint32_t)slot];
                if (p->state != Z8_SUBJ_STATE_ACTIVE || p->expired_flag != 0u) continue;
                z8_rect16_t r = z8_part_get_rect(p);
                if (r.w <= 0 || r.h <= 0) continue;
                int32_t sc = bh_clamp32(p->confidence_score, 0, 1000);
                out[n].cx     = (int16_t)bh_clamp32(((int32_t)r.x * 384) / cv_w, 0, 383);
                out[n].cy     = (int16_t)bh_clamp32(((int32_t)r.y * 256) / cv_h, 0, 255);
                out[n].w      = (int16_t)bh_clamp32(((int32_t)r.w * 384) / cv_w, 2, 384);
                out[n].h      = (int16_t)bh_clamp32(((int32_t)r.h * 256) / cv_h, 2, 256);
                out[n].score  = (uint16_t)sc;
                out[n].cls_id = k_cids[k];
                out[n].src    = 0u;
                n++;
            }
        }
    }
    return n;
}

BH_F2_SEC
static void bh_active_restore_slot29(volatile z8_bhaf_state_t *st) {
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
static void bh_cache_bundle_meta(volatile z8_bhaf_state_t *st, const Z8M1U384ArmState *m1, int reset_ring) {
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

BH_F2_SEC
int z8_bhaf_worker_tick(void) {
    volatile z8_bhaf_state_t *st = bh_state_get();
    if (!st) return 0;

    if ((st->ctrl_flags & Z8_BHAF_CTRL_DISARM_REQ) != 0u) {
        bh_active_restore_slot29(st);
        return 0;
    }
    if ((st->ctrl_flags & Z8_BHAF_CTRL_ARMED) == 0u) return 0;
    if ((st->ctrl_flags & Z8_BHAF_CTRL_PEOPLE_BENCH) != 0u &&
        (st->ctrl_flags & Z8_BHAF_CTRL_RUN_BIRD) == 0u) return 0;

    uint32_t pv   = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
    uint32_t subj = bh_read_subj_mode();
    st->last_subj_mode = subj;
    if (pv != 0u || subj != Z8_C2_SUBJ_BIRDS) {
        st->active = 0u;
        Z8M1U384ArmState *m1_chk = (Z8M1U384ArmState *)(uintptr_t)Z8_M1_ARM_STATE_VA;
        Z8Core2LoaderExtTelem *ext_chk = (Z8Core2LoaderExtTelem *)(uintptr_t)Z8_C2_EXT_TELEM_VA;
        if (pv == 0u && m1_chk->magic == Z8_M1_ARM_MAGIC && m1_chk->qdata_clobbered &&
            ext_chk->magic == Z8_C2_EXT_MAGIC &&
            ext_chk->active_model == Z8_C2_MODEL_BIRD_C2) {
            bh_active_restore_slot29(st);
        }
        return 0;
    }

    st->worker_ticks++;

    uint64_t pool_base = *(const volatile uint64_t *)(uintptr_t)Z8_M1_DSP_POOL_PTR_VA;
    if (pool_base < UINT64_C(0x0A00000000) || pool_base >= UINT64_C(0x0A80000000)) {
        st->last_err = 1u;
        return -1;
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
            return -3;
        }
    }

    if (!m1->active || ext->active_model != Z8_C2_MODEL_BIRD_C2) {
        uint32_t perr = pb_c2_prepare_model(Z8_C2_MODEL_BIRD_C2, Z8_C2_SUBJ_BIRDS, slot3_img_va);
        if (perr != Z8_M1_LERR_OK) {
            st->last_err = 0x100u | perr;
            return -4;
        }
        bh_cache_bundle_meta(st, m1, 1);
        st->model_ready = 1u;
    }
    if (st->fine_scale_q24 == 0u || st->coarse_scale_q24 == 0u ||
        st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W] == 0u) {
        bh_cache_bundle_meta(st, m1, 0);
    }
    st->active = 1u;

    uint32_t in_w       = st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W];
    uint32_t in_h       = st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_H];
    uint32_t n_regs     = st->reserved_tail[Z8_BHAF_RT_ACTIVE_N_REGS];
    uint32_t fine_c     = st->reserved_tail[Z8_BHAF_RT_ACTIVE_FINE_C];
    uint32_t coarse_c   = st->reserved_tail[Z8_BHAF_RT_ACTIVE_COARSE_C];
    uint32_t p3_c       = st->reserved_tail[Z8_BHAF_RT_ACTIVE_P3_C];
    uint32_t off_coarse = st->reserved_tail[Z8_BHAF_RT_OFF_COARSE];
    uint32_t off_fine   = st->reserved_tail[Z8_BHAF_RT_OFF_FINE];
    uint32_t off_p3     = st->reserved_tail[Z8_BHAF_RT_OFF_P3];
    uint32_t p3_scale   = st->reserved_tail[Z8_BHAF_RT_P3_SCALE_Q24];
    uint32_t img_bytes  = 3u * in_w * in_h;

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
    uint64_t arena_va = (gpriv_va + 0x18ULL + 63ULL) & ~63ULL;

    /* Conflict-free IOMMU-mapped input BGR buffer (Mode 0 for 384x256, Mode 3 CDNN arena overlay for 480/576) */
    uint64_t img_arm_va   = slot3_img_va;
    uint32_t img_dsp_va   = 0u;
    uint32_t img_buf_mode = 0u;
    if (img_bytes > 0x4E000u) {
        uint32_t sz_in = (((3u * in_h * in_w + in_w) * 2u) + 63u) & ~63u;
        uint32_t ovl_off = ((sz_in + 4095u) & ~4095u) + 0x1000u;
        if ((ovl_off + img_bytes) <= (3335872u - 64u)) {
            uint64_t cand_va = arena_va + (uint64_t)ovl_off;
            uint32_t d0 = 0u, d1 = 0u;
            if (m1_rom_arm2dsp(0x60u, cand_va, &d0) == 0u &&
                m1_rom_arm2dsp(0x60u, cand_va + (uint64_t)(img_bytes - 64u), &d1) == 0u &&
                d0 >= 0x40000000u && d1 == d0 + (img_bytes - 64u)) {
                img_arm_va = cand_va; img_dsp_va = d0; img_buf_mode = 3u;
            }
        }
    }
    if (img_dsp_va == 0u) {
        uint32_t d0 = 0u, d1 = 0u;
        if (img_bytes > 0x4E000u) img_buf_mode = 2u;
        if (img_bytes > 0x17E000u ||
            m1_rom_arm2dsp(0x60u, img_arm_va, &d0) != 0u ||
            m1_rom_arm2dsp(0x60u, img_arm_va + (uint64_t)(img_bytes - 64u), &d1) != 0u ||
            d0 < 0x40000000u || d1 != d0 + (img_bytes - 64u)) {
            st->last_err = 2u;
            return -2;
        }
        img_dsp_va = d0;
    }
    st->reserved_tail[Z8_BHAF_RT_IMG_BUF_MODE] = img_buf_mode;
    st->reserved_tail[Z8_BHAF_RT_IMG_ARM_LO]   = (uint32_t)(img_arm_va & 0xFFFFFFFFu);
    st->reserved_tail[Z8_BHAF_RT_IMG_DSP_VA]   = img_dsp_va;

    /* Snapshot live Layer 0 HD frame geometry (1024x682 LCD / 1280x852 EVF) */
    uint32_t tap_seq = 0u, l0_w = 0u, l0_h = 0u, cv_fid = 0u;
    int32_t cv_w = 384, cv_h = 256;
    if (!z8_fp_bird_snapshot_l0(&tap_seq, &l0_w, &l0_h, &cv_fid, &cv_w, &cv_h) ||
        l0_w < 384u || l0_h < 256u) {
        st->crop_skips++;
        return 0;
    }
    st->last_l0_w = l0_w;
    st->last_l0_h = l0_h;

    uint8_t *strip_scr = z8_fp_bird_get_strip_scratch();
    if (!strip_scr) { st->crop_skips++; return 0; }

    int32_t cx0 = 96, cy0 = 64, cw = 192, ch = 128;
    uint32_t zp = st->reserved_tail[Z8_BHAF_RT_ZOOM_PCT_OVERRIDE];
    if (zp >= 20u && zp <= 100u) {
        cw  = bh_max32(32, (int32_t)((384u * zp) / 100u));
        ch  = bh_max32(32, (int32_t)((256u * zp) / 100u));
        cx0 = (384 - cw) / 2;
        cy0 = (256 - ch) / 2;
        st->reserved_tail[Z8_BHAF_RT_ZOOM_Q8] = (uint32_t)((384u * 256u) / (uint32_t)cw);
    } else {
        z8_bhaf_select_hd_crop((z8_bhaf_state_t *)(uintptr_t)st, &cx0, &cy0, &cw, &ch);
        /* Multi-bird primary anchor: keep Core 2's HD crop centered on the currently locked
         * primary bird (ZSP1 active_gid / AFB1 bias_gid) instead of drifting to another bird! */
        if ((st->ctrl_flags & Z8_BHAF_CTRL_FULL_1X) == 0u) {
            int32_t pri_gid = -1;
            const volatile uint32_t *zsp_p = (const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A11725000);
            if (zsp_p[0] == 0x3150535Au) {
                pri_gid = (int32_t)zsp_p[0x40u / 4u];
            }
            if (pri_gid < 0) {
                const volatile Z8AfB1State *b1p = (const volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
                if (b1p && b1p->magic == Z8_AF_B1_MAGIC && b1p->bias_gid >= 0) {
                    pri_gid = b1p->bias_gid;
                }
            }
            if (pri_gid >= 0 && pri_gid < (int32_t)Z8_MAX_GROUPS) {
                uint64_t db_r0 = *(const volatile uint64_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
                if (db_r0 >= UINT64_C(0x0E00000000) && db_r0 < UINT64_C(0x0E80000000)) db_r0 -= UINT64_C(0x400000000);
                if (db_r0 >= UINT64_C(0x0A00000000) && db_r0 < UINT64_C(0x0A80000000)) {
                    const z8_subject_db_t *db0 = (const z8_subject_db_t *)(uintptr_t)db_r0;
                    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                        const z8_subject_group_t *grp = &db0->groups[g];
                        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id != pri_gid) continue;
                        z8_rect16_t pr = { 0, 0, 0, 0 };
                        int found_p = 0;
                        int8_t hs = grp->part_slot[Z8_CAT_ANIMAL_HEAD];
                        int8_t bs = grp->part_slot[Z8_CAT_ANIMAL_ENTIRE];
                        if (bs >= 0 && bs < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                            const z8_subject_part_t *bp = &db0->banks[Z8_CAT_ANIMAL_ENTIRE].parts[(uint32_t)bs];
                            if (bp->state == Z8_SUBJ_STATE_ACTIVE && bp->expired_flag == 0u) {
                                pr = z8_part_get_rect(bp);
                                if (pr.w > 0 && pr.h > 0) found_p = 1;
                            }
                        }
                        if (!found_p && hs >= 0 && hs < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                            const z8_subject_part_t *hp = &db0->banks[Z8_CAT_ANIMAL_HEAD].parts[(uint32_t)hs];
                            if (hp->state == Z8_SUBJ_STATE_ACTIVE && hp->expired_flag == 0u) {
                                pr = z8_part_get_rect(hp);
                                if (pr.w > 0 && pr.h > 0) found_p = 1;
                            }
                        }
                        if (found_p && cv_w > 0 && cv_h > 0) {
                            int32_t pcx = bh_clamp32(((int32_t)pr.x * 384) / cv_w, 0, 383);
                            int32_t pcy = bh_clamp32(((int32_t)pr.y * 256) / cv_h, 0, 255);
                            int32_t pw  = bh_clamp32(((int32_t)pr.w * 384) / cv_w, 8, 384);
                            int32_t ph  = bh_clamp32(((int32_t)pr.h * 256) / cv_h, 8, 256);
                            if (pcx < cx0 + 24 || pcx > cx0 + cw - 24 ||
                                pcy < cy0 + 16 || pcy > cy0 + ch - 16 ||
                                pw * 4 > cw * 3 || ph * 4 > ch * 3) {
                                int32_t need_w = bh_max32(192, (bh_max32(pw, (ph * 3) / 2) * 9) / 4);
                                if (need_w > 384) need_w = 384;
                                cw = need_w & ~1;
                                ch = bh_clamp32(((cw * 2) / 3 + 1) & ~1, 128, 256);
                                cx0 = bh_clamp32(pcx - (cw >> 1), 0, 384 - cw) & ~1;
                                cy0 = bh_clamp32(pcy - (ch >> 1), 0, 256 - ch) & ~1;
                            }
                        }
                        break;
                    }
                }
            }
        }
    }
    st->last_crop_x0 = (uint32_t)cx0;
    st->last_crop_y0 = (uint32_t)cy0;
    st->last_crop_w  = (uint32_t)cw;
    st->last_crop_h  = (uint32_t)ch;

    uint32_t strip_h = (in_w >= 576u) ? Z8_BHC_ALT_STRIP_H : Z8_BHC_DEFAULT_STRIP_H;
    uint32_t n_strips = in_h / strip_h;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_STRIPS] = n_strips;

    z8_bird_hd_crop_ops_t bhc_ops;
    bh_zero(&bhc_ops, (uint32_t)sizeof(bhc_ops));
    bhc_ops.snapshot_l0     = bh_crop_snapshot_l0_cb;
    bhc_ops.copy_strip_nv12 = bh_crop_copy_strip_nv12_cb;
    bhc_ops.dcache_civac    = bh_crop_civac_cb;
    bhc_ops.now_us          = bh_crop_now_us_cb;

    z8_bhc_req_t creq;
    bh_zero(&creq, (uint32_t)sizeof(creq));
    creq.cv_x0       = cx0;
    creq.cv_y0       = cy0;
    creq.cv_w        = cw;
    creq.cv_h        = ch;
    creq.dst_w       = in_w;
    creq.dst_h       = in_h;
    creq.strip_h     = strip_h;
    creq.max_retries = Z8_BHC_MAX_RETRIES;

    z8_bhc_result_t cres;
    uint8_t *bgr_dst = (uint8_t *)(uintptr_t)img_arm_va;
    if (z8_bird_hd_crop_frame(&bhc_ops, &creq, strip_scr, Z8_BHC_A1A_WS_BYTES, bgr_dst, &cres) != Z8_BHC_OK) {
        st->crop_skips++;
        return 0;
    }
    cv_fid        = cres.cv_fid;
    st->last_l0_w = cres.l0_w;
    st->last_l0_h = cres.l0_h;
    uint32_t crop_us      = cres.total_us;
    uint32_t max_shold_us = cres.max_strip_hold_us;
    st->reserved_tail[Z8_BHAF_RT_CROP_LAST_US]      = crop_us;
    st->reserved_tail[Z8_BHAF_RT_MAX_STRIP_HOLD_US] = max_shold_us;
    if (max_shold_us > st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US]) {
        st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US] = max_shold_us;
    }
    st->crop_ok++;
    uint8_t frame_luma = cres.frame_luma;

    /* Dispatch Core 2 Slot 36 */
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
    mreq->reserved[0]        = Z8_C2_MODEL_BIRD_C2;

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
        {
            volatile z8_async_af_telem_t *asy_pe = z8_asy1_get();
            if (asy_pe) asy_pe->ppl_c2_err_count++;
        }
        {
            volatile z8_async_af_telem_t *asy_e = z8_asy1_get();
            if (asy_e) asy_e->bird_c2_err_count++;
        }
        st->last_err = (s36_rc != 0) ? (uint32_t)(0x200u | ((uint32_t)(-s36_rc) & 0xFFu))
                                     : (dsp_st ? dsp_st : m1->resp.status);
        return -5;
    }

    if (!m1->rt_inited) ext->t_first_infer_us = dt_us;
    m1->rt_inited = 1u;
    m1->stage_reached = Z8_M1_STAGE_INFER;
    m1->frames_ok++;
    m1->slot36_completes++;
    ext->t_last_infer_us = dt_us;
    st->c2_completes++;

    volatile uint32_t *c2t = (volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171DC00);
    if (c2t[0] == 0x31543243u) c2t[4]++;

    const int16_t *coarse_p = (const int16_t *)(uintptr_t)(arena_va + off_coarse);
    const int16_t *fine_p   = (const int16_t *)(uintptr_t)(arena_va + off_fine);
    const int16_t *p3_p     = (n_regs == 6u && off_p3 != 0u && p3_c >= 22u)
                            ? (const int16_t *)(uintptr_t)(arena_va + off_p3) : (const int16_t *)0;

    uint64_t td0 = bh_now_us_safe();
    bh_civac((void *)(uintptr_t)coarse_p, coarse_c * (in_h >> 5) * (in_w >> 5) * 2u);
    bh_civac((void *)(uintptr_t)fine_p,   fine_c   * (in_h >> 4) * (in_w >> 4) * 2u);
    if (p3_p) bh_civac((void *)(uintptr_t)p3_p, p3_c * (in_h >> 3) * (in_w >> 3) * 2u);

    z8_bhaf_det_t c2_dets[16];
    uint32_t n_c2 = z8_bhaf_decode_c2_heads_hd_int(
        fine_p, coarse_p, p3_p, in_w, in_h,
        st->fine_scale_q24, st->coarse_scale_q24, p3_scale, c2_dets, 16u
    );
    z8_bhaf_remap_crop_dets(c2_dets, n_c2, cx0, cy0, cw, ch);
    uint32_t dec_us = (uint32_t)(bh_now_us_safe() - td0);
    st->dec_last_us = dec_us;
    m1->last_ani_cnt = n_c2;

    {
        volatile z8_bhaf_bench_ring_t *ring = (volatile z8_bhaf_bench_ring_t *)(uintptr_t)Z8_BHAF_RING_VA;
        if (ring->magic != Z8_BHAF_RING_MAGIC) {
            ring->write_idx = 0u; ring->version = Z8_BHAF_RING_VERSION; ring->magic = Z8_BHAF_RING_MAGIC;
        }
        ring->in_w = in_w; ring->in_h = in_h; ring->n_regs = n_regs;
        ring->bundle_crc32 = m1->bundle_crc32; ring->zoom_pct = zp;
        uint32_t widx = ring->write_idx;
        volatile z8_bhaf_ring_entry_t *ent = &ring->entries[widx & (Z8_BHAF_RING_CAP - 1u)];
        ent->seq               = widx + 1u;
        ent->c2_us             = dt_us;
        ent->crop_us           = (crop_us > 65535u) ? 65535u : (uint16_t)crop_us;
        ent->max_strip_hold_us = (max_shold_us > 65535u) ? 65535u : (uint16_t)max_shold_us;
        ent->dec_us            = (dec_us > 65535u) ? 65535u : (uint16_t)dec_us;
        uint32_t st_nib = (n_strips > 15u) ? 15u : n_strips;
        ent->meta              = (uint16_t)((n_c2 & 0xFFu) | ((st_nib & 0xFu) << 8) | ((img_buf_mode & 0xFu) << 12));
        __asm__ volatile("dmb ishst" ::: "memory");
        ring->write_idx = widx + 1u;
    }

    uint64_t db_raw = *(const volatile uint64_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
    if (db_raw >= UINT64_C(0x0E00000000) && db_raw < UINT64_C(0x0E80000000)) db_raw -= UINT64_C(0x400000000);
    const z8_subject_db_t *db = (db_raw >= UINT64_C(0x0A00000000) && db_raw < UINT64_C(0x0A80000000))
                              ? (const z8_subject_db_t *)(uintptr_t)db_raw : (const z8_subject_db_t *)0;
    z8_bhaf_det_t ipu_dets[16];
    uint32_t n_ipu = bh_collect_ipu_bird_dets(db, cv_w, cv_h, ipu_dets, 16u);

    uint32_t af_on = 0u;
    const volatile uint32_t *cvt = (const volatile uint32_t *)(uintptr_t)Z8_C2_CVT_STATE_VA;
    if (cvt[0] == Z8_C2_CVT_MAGIC) {
        af_on = (*(const volatile uint8_t *)(uintptr_t)(Z8_C2_CVT_STATE_VA + 0x52u) != 0u) ? 1u : 0u;
    }

    int has_bnp2_veto = 0;
    const volatile Z8AfB1State *afb1 = (const volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
    if (afb1 && afb1->magic == Z8_AF_B1_MAGIC &&
        (afb1->wave2_mbox.flags & Z8_B1_W2_FLAG_TWIG_VETO) != 0u &&
        (int32_t)(cv_fid - afb1->wave2_mbox.frame_id) <= 6) {
        has_bnp2_veto = 1;
    }

    z8_bhaf_fuse_and_publish(
        (z8_bhaf_state_t *)(uintptr_t)st,
        ipu_dets, n_ipu, c2_dets, n_c2,
        (cv_fid != 0u) ? cv_fid : (db ? db->frame_id : 0u),
        af_on, frame_luma, has_bnp2_veto
    );
    {
        volatile z8_async_af_telem_t *asy_p = z8_asy1_get();
        if (asy_p) {
            uint32_t tot_u = crop_us + dt_us + dec_us;
            uint32_t ew = asy_p->bird_ewma_total_us;
            asy_p->bird_ewma_total_us = (ew == 0u) ? tot_u : ((ew * 3u + tot_u) >> 2);
            if ((st->mbox.flags & Z8_BHAF_FLAG_HOLD_ONLY) != 0u) asy_p->bird_pred_hold_frames++;
            else if ((st->mbox.flags & Z8_BHAF_FLAG_HAS_PRIMARY) != 0u) asy_p->bird_real_nn_frames++;
        }
    }
    return 1;
}

BH_F2_SEC
uint32_t z8_bhaf_b1_apply(
    void    *pkt_void,
    int32_t *io_final_slot,
    int32_t  fw,
    int32_t  fh,
    uint32_t ref_fid,
    int      pan_now,
    uint32_t gyro_state
) {
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171B050) != 0u) return 0u;
    return z8_bhaf_b1_apply_with_state(
        (volatile z8_bhaf_state_t *)(uintptr_t)Z8_BHAF_STATE_VA,
        pkt_void, io_final_slot, fw, fh, ref_fid, pan_now, gyro_state
    );
}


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
    volatile z8_bhaf_state_t *st = bh_state_get();
    if (st) bh_active_restore_slot29(st);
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
    volatile z8_bhaf_state_t *st = bh_state_get();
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

    if (!m1->active || ext->active_model != Z8_C2_MODEL_FACE_C2) {
        uint32_t perr = pb_c2_prepare_model(Z8_C2_MODEL_FACE_C2, Z8_C2_SUBJ_PEOPLE, slot3_img_va);
        if (perr != Z8_M1_LERR_OK) {
            st->last_err = 0x100u | perr;
            return -5;
        }
        bh_cache_bundle_meta(st, m1, 1);
        st->model_ready = 1u;
    }
    if (st->fine_scale_q24 == 0u || st->coarse_scale_q24 == 0u ||
        st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W] == 0u) {
        bh_cache_bundle_meta(st, m1, 0);
    }

    uint32_t in_w       = st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_W];
    uint32_t in_h       = st->reserved_tail[Z8_BHAF_RT_ACTIVE_IN_H];
    uint32_t fine_c     = st->reserved_tail[Z8_BHAF_RT_ACTIVE_FINE_C];
    uint32_t coarse_c   = st->reserved_tail[Z8_BHAF_RT_ACTIVE_COARSE_C];
    uint32_t off_coarse = st->reserved_tail[Z8_BHAF_RT_OFF_COARSE];
    uint32_t off_fine   = st->reserved_tail[Z8_BHAF_RT_OFF_FINE];
    uint32_t img_bytes  = 3u * in_w * in_h;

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
    uint64_t arena_va = (gpriv_va + 0x18ULL + 63ULL) & ~63ULL;

    /* STRICT Mode 3 CDNN arena overlay ONLY (fail-closed: NEVER touch Slot 3 in People mode!) */
    uint32_t sz_in   = (((3u * in_h * in_w + in_w) * 2u) + 63u) & ~63u;
    uint32_t ovl_off = ((sz_in + 4095u) & ~4095u) + 0x1000u;
    if ((ovl_off + img_bytes) > (3335872u - 64u)) {
        st->last_err = 0x302u;
        return -7;
    }
    uint64_t img_arm_va = arena_va + (uint64_t)ovl_off;
    uint32_t d0 = 0u, d1 = 0u;
    if (m1_rom_arm2dsp(0x60u, img_arm_va, &d0) != 0u ||
        m1_rom_arm2dsp(0x60u, img_arm_va + (uint64_t)(img_bytes - 64u), &d1) != 0u ||
        d0 < 0x40000000u || d1 != d0 + (img_bytes - 64u)) {
        st->last_err = 0x303u;
        return -8;
    }
    uint32_t img_dsp_va = d0;
    st->reserved_tail[Z8_BHAF_RT_IMG_BUF_MODE] = 3u;
    st->reserved_tail[Z8_BHAF_RT_IMG_ARM_LO]   = (uint32_t)(img_arm_va & 0xFFFFFFFFu);
    st->reserved_tail[Z8_BHAF_RT_IMG_DSP_VA]   = img_dsp_va;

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

    st->last_crop_x0 = (uint32_t)cv_x0;
    st->last_crop_y0 = (uint32_t)cv_y0;
    st->last_crop_w  = (uint32_t)cv_w;
    st->last_crop_h  = (uint32_t)cv_h;

    uint32_t strip_h = (in_w >= 576u) ? Z8_BHC_ALT_STRIP_H : Z8_BHC_DEFAULT_STRIP_H;
    uint32_t n_strips = in_h / strip_h;
    st->reserved_tail[Z8_BHAF_RT_ACTIVE_STRIPS] = n_strips;

    z8_bird_hd_crop_ops_t bhc_ops;
    bh_zero(&bhc_ops, (uint32_t)sizeof(bhc_ops));
    bhc_ops.snapshot_l0     = bh_crop_snapshot_l0_cb;
    bhc_ops.copy_strip_nv12 = bh_crop_copy_strip_nv12_cb;
    bhc_ops.dcache_civac    = bh_crop_civac_cb;
    bhc_ops.now_us          = bh_crop_now_us_cb;

    z8_bhc_req_t creq;
    bh_zero(&creq, (uint32_t)sizeof(creq));
    creq.cv_x0       = cv_x0;
    creq.cv_y0       = cv_y0;
    creq.cv_w        = cv_w;
    creq.cv_h        = cv_h;
    creq.dst_w       = in_w;
    creq.dst_h       = in_h;
    creq.strip_h     = strip_h;
    creq.max_retries = Z8_BHC_MAX_RETRIES;

    z8_bhc_result_t cres;
    uint8_t *bgr_dst = (uint8_t *)(uintptr_t)img_arm_va;
    if (z8_bird_hd_crop_frame(&bhc_ops, &creq, strip_scr, Z8_BHC_A1A_WS_BYTES, bgr_dst, &cres) != Z8_BHC_OK) {
        st->crop_skips++;
        return 0;
    }
    st->last_l0_w = cres.l0_w;
    st->last_l0_h = cres.l0_h;
    uint32_t crop_us      = cres.total_us;
    uint32_t max_shold_us = cres.max_strip_hold_us;
    st->reserved_tail[Z8_BHAF_RT_CROP_LAST_US]      = crop_us;
    st->reserved_tail[Z8_BHAF_RT_MAX_STRIP_HOLD_US] = max_shold_us;
    if (max_shold_us > st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US]) {
        st->reserved_tail[Z8_BHAF_RT_PEAK_STRIP_HOLD_US] = max_shold_us;
    }
    st->crop_ok++;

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
