/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / Pure-EL1) Universal Subject Policy Optimizer v2 (r111 Champion)
 *
 * Hook Site A1 (ROM 0x40FEAEC0 -> 0x40FF8174).
 * Pure integer C11, ZERO FP, ZERO SIMD, ZERO writable .data/.bss globals in bare-metal.
 *
 * r111 Unified Synthesis Upgrades (over r110):
 *   1. Non-early-return VIP coexistence + foreground/VIP-gated SubjectDb direct recovery when
 *      Stock's top-3 crowd cap or sparse sl_count==0 omits the target.
 *   2. Bilateral Q4 radial depth-velocity (dz/dt) predictor with >=2.5-bin step-jump spike guard,
 *      paired with follow-pan vs reframe-pan separation (0 lag on L2T1 animal whip-pans!).
 *   3. Dual-anchor speed-scaled 4D kinematic P2 coasting, bystander- & cut-in-verified pan-coasting,
 *      torso-to-head scale normalization, and SubjectDb cross-GID post-occlusion re-acquisition.
 *   4. Bounded & off-center user AF-area spatial prior (+750..+900 in-box, -950 far out) +
 *      defocus-start out-of-zone background-poster decoy suppression + unfocused P4 Schmitt guard.
 *   5. Hierarchical anatomical pose lock (Eye/Face -> Head/Body -> 0f Eye re-promotion) +
 *      8-frame static live blink & spectacle-glare hold.
 */

#include "z8_subject_policy_v2_abi.h"

/* ============================================================================
 * 1. Memory Access Abstraction (Bare-Metal Fixed DRAM vs Host Test Harness)
 * ============================================================================ */

#ifdef Z8_SUBJ_POLICY_HOST_TEST

static z8_policy_host_env_t    g_pol_host_env;
static z8_policy_v2_host_ext_t g_pol_v2_ext;

void z8_subject_policy_set_host_env(const z8_policy_host_env_t *env) {
    g_pol_host_env = *env;
}

void z8_subject_policy_v2_set_host_ext(const z8_policy_v2_host_ext_t *ext) {
    if (ext) {
        g_pol_v2_ext = *ext;
    } else {
        g_pol_v2_ext.depth_grid          = NULL;
        g_pol_v2_ext.ss_af_area_q12_rect = NULL;
        g_pol_v2_ext.ss_af_grid_xy       = NULL;
        g_pol_v2_ext.b1_state            = NULL;
        g_pol_v2_ext.ss_af_area_mode     = NULL;
    g_pol_v2_ext.photo_af_area_mode  = NULL;
    }
}

static inline volatile z8_nf_ctrl_view_t *pol_nf_ctrl(void) {
    return (volatile z8_nf_ctrl_view_t *)g_pol_host_env.nf_ctrl;
}
static inline volatile z8_subject_policy_state_t *pol_state(void) {
    return (volatile z8_subject_policy_state_t *)g_pol_host_env.pol_state;
}
static inline volatile const z8_faceprio_state_t *pol_fp_state(void) {
    return (volatile const z8_faceprio_state_t *)g_pol_host_env.fp_state;
}
static inline uint8_t pol_read_manual_active(void) {
    return g_pol_host_env.ss_manual_switch_active ? *g_pol_host_env.ss_manual_switch_active : 0u;
}
static inline uint32_t pol_read_manual_override(void) {
    return g_pol_host_env.ss_manual_override_state ? *g_pol_host_env.ss_manual_override_state : 0u;
}
static inline uint32_t pol_read_manual_reason(void) { return 2u; }
static inline uint32_t pol_read_switch_cmd(void) {
    return g_pol_host_env.ss_switch_cmd ? *g_pol_host_env.ss_switch_cmd : 0u;
}
static inline uint32_t pol_read_gyro_state(void) {
    return g_pol_host_env.cv_gyro_state ? *g_pol_host_env.cv_gyro_state : 0u;
}
static inline void pol_read_frame_dims(int32_t *out_w, int32_t *out_h) {
    int32_t w = 384, h = 256;
    if (g_pol_host_env.ss_frame_rect) {
        int32_t rw = (int32_t)g_pol_host_env.ss_frame_rect[2];
        int32_t rh = (int32_t)g_pol_host_env.ss_frame_rect[3];
        if (rw > 0 && rh > 0) { w = rw; h = rh; }
    }
    *out_w = w; *out_h = h;
}
static inline volatile int32_t *pol_ss_selected_gid(void) {
    return (volatile int32_t *)g_pol_host_env.ss_selected_group_id;
}
static inline volatile uint32_t *pol_ss_primary_cache_words(void) {
    return (volatile uint32_t *)g_pol_host_env.ss_primary_entry_cache;
}
static inline volatile uint32_t *pol_ss_primary_cache_valid(void) {
    return (volatile uint32_t *)g_pol_host_env.ss_primary_cache_valid;
}
static inline volatile z8_l2_ring_trace_t *pol_l2t_state(void) {
    return (volatile z8_l2_ring_trace_t *)g_pol_host_env.l2_trace;
}
static inline int pol_read_core1_running(void) {
    return (g_pol_host_env.dsp_core1_state && *g_pol_host_env.dsp_core1_state == 2u) ? 1 : 0;
}
static inline int pol_read_core2_running(void) {
    return (g_pol_host_env.dsp_core2_state && *g_pol_host_env.dsp_core2_state == 2u) ? 1 : 0;
}
static inline uint64_t pol_now_us(void) {
    return g_pol_host_env.now_us_fn ? g_pol_host_env.now_us_fn() : 0ULL;
}
static inline int pol_valid_dram_ptr(const void *p) { return (p != NULL) ? 1 : 0; }
static inline const z8_pdaf_depth_grid_t *pol_depth_grid(void) {
    return g_pol_v2_ext.depth_grid;
}
static inline const volatile int16_t *pol_af_area_q12_rect(void) {
    return (const volatile int16_t *)g_pol_v2_ext.ss_af_area_q12_rect;
}
static inline const volatile int16_t *pol_af_grid_xy(void) {
    return (const volatile int16_t *)g_pol_v2_ext.ss_af_grid_xy;
}
static inline uint32_t pol_read_af_area_mode(void) {
    if (g_pol_v2_ext.ss_af_area_mode != NULL) return *g_pol_v2_ext.ss_af_area_mode;
    const volatile int16_t *qr = g_pol_v2_ext.ss_af_area_q12_rect;
    if (qr && qr[2] > 0 && qr[3] > 0 && (qr[2] < 4000 || qr[3] < 4000)) return 2u;
    const volatile int16_t *gxy = g_pol_v2_ext.ss_af_grid_xy;
    if (gxy && gxy[0] >= 0 && gxy[1] >= 0) return 2u;
    return 0u;
}
static inline uint32_t pol_read_photo_af_area_setdb(void) {
    if (g_pol_v2_ext.photo_af_area_mode != NULL) {
        uint32_t m = *g_pol_v2_ext.photo_af_area_mode;
        return z8_setdb_af_area_is_valid(m) ? m : Z8_SETDB_AF_AREA_UNSET;
    }
    return Z8_SETDB_AF_AREA_UNSET;
}
static inline volatile Z8AfB1State *pol_afb1_state(const z8_subject_policy_state_t *st) {
    (void)st;
    return (volatile Z8AfB1State *)g_pol_v2_ext.b1_state;
}
static inline void pol_dmb_ish(void)   { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void pol_dmb_ishst(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }

#else /* Bare-metal Nikon Z8 EL1 */

static __attribute__((noinline)) int pol_valid_dram_ptr(const void *p) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    uint64_t hi = a >> 32;
    uint32_t lo = (uint32_t)a;
    return ((a & 3ULL) == 0ULL && (hi == 0x0AULL || hi == 0x0EULL) && lo < 0x3FFE0000u) ? 1 : 0;
}
static inline uintptr_t pol_ss_base(void) { return (uintptr_t)Z8_DRAM_SS_STATE; }
static inline volatile z8_nf_ctrl_view_t *pol_nf_ctrl(void) {
    return (volatile z8_nf_ctrl_view_t *)(uintptr_t)Z8_NF_CTRL_VA;
}
static inline volatile z8_subject_policy_state_t *pol_state(void) {
    return (volatile z8_subject_policy_state_t *)(uintptr_t)Z8_SUBJ_POLICY_STATE_VA;
}
static inline volatile const z8_faceprio_state_t *pol_fp_state(void) {
    return (volatile const z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
}
static inline uint8_t pol_read_manual_active(void)  { return *(const volatile uint8_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_ACTIVE; }
static inline uint32_t pol_read_manual_override(void) { return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_OVERRIDE_STATE; }
static inline uint32_t pol_read_manual_reason(void)   { return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_REASON; }
static inline uint32_t pol_read_switch_cmd(void)    { return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_SWITCH_CMD; }
static inline uint32_t pol_read_gyro_state(void)    { return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_CV_GYRO_STATE; }
static inline void pol_read_frame_dims(int32_t *out_w, int32_t *out_h) {
    const volatile int16_t *r = (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_FRAME_RECT;
    int32_t rw = r[2], rh = r[3];
    *out_w = (rw > 0 && rh > 0) ? rw : 384;
    *out_h = (rw > 0 && rh > 0) ? rh : 256;
}
static inline volatile int32_t *pol_ss_selected_gid(void)       { return (volatile int32_t *)(uintptr_t)Z8_DRAM_SS_SELECTED_GROUP_ID; }
static inline volatile uint32_t *pol_ss_primary_cache_words(void) { return (volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PRIMARY_ENTRY_CACHE; }
static inline volatile uint32_t *pol_ss_primary_cache_valid(void) { return (volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PRIMARY_CACHE_VALID; }
static inline volatile z8_l2_ring_trace_t *pol_l2t_state(void)  { return (volatile z8_l2_ring_trace_t *)(uintptr_t)Z8_L2_TRACE_VA; }
static inline int pol_read_core1_running(void) {
    return (*(const volatile uint32_t *)(uintptr_t)Z8_L2_DSP_CORE1_STATE_VA == 2u) ? 1 : 0;
}
static inline int pol_read_core2_running(void) {
    return (*(const volatile uint32_t *)(uintptr_t)Z8_L2_DSP_CORE2_STATE_VA == 2u) ? 1 : 0;
}
static uint64_t pol_now_us(void) {
    uint64_t t = 0ULL, f = 0ULL;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f) :: "memory");
    uint64_t mhz = f / UINT64_C(1000000);
    return t / (mhz ? mhz : 24ULL);
}
static inline const z8_pdaf_depth_grid_t *pol_depth_grid(void) {
    const void *p = (const void *)(uintptr_t)(*(const volatile uint64_t *)(uintptr_t)Z8_DRAM_PDAF_ACTIVE_GRID_PTR_VA);
    return pol_valid_dram_ptr(p) ? (const z8_pdaf_depth_grid_t *)p : NULL;
}
static inline const volatile int16_t *pol_af_area_q12_rect(void) {
    return (const volatile int16_t *)(pol_ss_base() + 0x1BC0u);
}
static inline const volatile int16_t *pol_af_grid_xy(void) {
    return (const volatile int16_t *)(pol_ss_base() + 0x8830u);
}
static inline uint32_t pol_read_af_area_mode(void) {
    return *(const volatile uint32_t *)(pol_ss_base() + 0x1B44u);
}
static inline uint32_t pol_read_photo_af_area_setdb(void) {
    if (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA != 0u) {
        return Z8_SETDB_AF_AREA_UNSET;
    }
    uint32_t m = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_AF_AREA_MODE_VA;
    return z8_setdb_af_area_is_valid(m) ? m : Z8_SETDB_AF_AREA_UNSET;
}
static inline volatile Z8AfB1State *pol_afb1_state(const z8_subject_policy_state_t *st) {
    uint64_t anchor = ((uint64_t)st->reserved[1] << 32) | (uint64_t)st->reserved[0];
    return pol_valid_dram_ptr((const void *)(uintptr_t)anchor)
           ? (volatile Z8AfB1State *)(uintptr_t)anchor
           : (volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
}
static inline void pol_dmb_ish(void)   { __asm__ volatile("dmb ish" ::: "memory"); }
static inline void pol_dmb_ishst(void) { __asm__ volatile("dmb ishst" ::: "memory"); }

#endif

static inline z8_pol_v2_ext_t *pol_v2_ext(z8_subject_policy_state_t *st) {
    return (z8_pol_v2_ext_t *)(uintptr_t)&st->reserved[0];
}

/* ============================================================================
 * 2. Read-Only Lookup Tables (.rodata ONLY — 0 writable .data/.bss!)
 * ============================================================================ */

static const uint8_t k_cat_to_family[Z8_NUM_CATEGORIES] = {
    Z8_POL_FAM_PEOPLE,  Z8_POL_FAM_PEOPLE,  Z8_POL_FAM_PEOPLE,  Z8_POL_FAM_OTHER,
    Z8_POL_FAM_PEOPLE,  Z8_POL_FAM_PEOPLE,  Z8_POL_FAM_ANIMAL,  Z8_POL_FAM_ANIMAL,
    Z8_POL_FAM_VEHICLE, Z8_POL_FAM_VEHICLE, Z8_POL_FAM_ANIMAL,  Z8_POL_FAM_ANIMAL,
    Z8_POL_FAM_VEHICLE, Z8_POL_FAM_VEHICLE
};

static const uint8_t k_cat_to_tier[Z8_NUM_CATEGORIES] = {
    2u, 0u, 1u, 0u, 3u, 3u, 2u, 0u, 2u, 0u, 3u, 3u, 3u, 3u
};

static const int16_t k_profile_fam_bonus[5][4] = {
    {   90,   60,   30,    0 }, /* 0: STOCK             */
    {  150, 1450,  100,    0 }, /* 1: BIRD_ANIMAL_FIRST */
    { 1450,  150,  100,    0 }, /* 2: PEOPLE_FIRST      */
    {  150,  100, 1450,    0 }, /* 3: VEHICLE_FIRST     */
    {    0,    0,    0,    0 }  /* 4: FOREGROUND/SPORT  */
};

static const uint8_t k_geom_part_order[10] = {
    Z8_CAT_FACE_IND, Z8_CAT_ANIMAL_HEAD, Z8_CAT_VEHICLE_MAIN, Z8_CAT_HEAD_IND,
    Z8_CAT_PLANE_COCKPIT, Z8_CAT_RIDER_HELMET, Z8_CAT_ANIMAL_ENTIRE,
    Z8_CAT_BODY_IND, Z8_CAT_VEHICLE_SUB, Z8_CAT_UNKNOWN
};

static const uint8_t k_part_pref_order[Z8_NUM_CATEGORIES] = {
    Z8_CAT_LEYE_IND, Z8_CAT_REYE_IND, Z8_CAT_ANIMAL_LEYE, Z8_CAT_ANIMAL_REYE,
    Z8_CAT_PLANE_COCKPIT, Z8_CAT_RIDER_HELMET, Z8_CAT_FACE_IND, Z8_CAT_ANIMAL_HEAD,
    Z8_CAT_VEHICLE_MAIN, Z8_CAT_HEAD_IND, Z8_CAT_ANIMAL_ENTIRE, Z8_CAT_BODY_IND,
    Z8_CAT_VEHICLE_SUB, Z8_CAT_UNKNOWN
};

/* ============================================================================
 * 3. Pure-Integer Utility & Sensor Helpers
 * ============================================================================ */

static inline int32_t pol_abs32(int32_t v) { return (v < 0) ? -v : v; }

static inline int32_t pol_clamp32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int32_t pol_oct_dist(int32_t dx, int32_t dy) {
    int32_t ax = pol_abs32(dx), ay = pol_abs32(dy);
    return (ax >= ay) ? (ax + (ay >> 1)) : (ay + (ax >> 1));
}

static int32_t pol_to_q12(int32_t v, int32_t dim) {
    return pol_clamp32((v * 4096) / dim, 0, 4096);
}

static void pol_zero_words(void *dst, uint32_t n) {
    uint32_t *d = (uint32_t *)dst;
    while (n--) *d++ = 0u;
}

static uint32_t pol_isqrt32(uint32_t x) {
    if (x == 0u) return 0u;
    uint32_t r = 0u, bit = 1u << 16;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        uint32_t t = r + bit;
        if (x >= t) { x -= t; r = (r >> 1) + bit; } else { r >>= 1; }
        bit >>= 2;
    }
    return r;
}

uint32_t z8_subject_policy_cat_to_family(int32_t cat) {
    if (cat < 0 || cat >= (int32_t)Z8_NUM_CATEGORIES) return Z8_POL_FAM_OTHER;
    return (uint32_t)k_cat_to_family[cat];
}

static inline uint32_t pol_cat_tier(int32_t cat) {
    if (cat < 0 || cat >= (int32_t)Z8_NUM_CATEGORIES) return 0u;
    return (uint32_t)k_cat_to_tier[cat];
}

static int32_t pol_norm_conf(int32_t raw_conf) {
    if (raw_conf <= 0) return 0;
    if (raw_conf <= 1000) return raw_conf;
    int32_t extra = (raw_conf - 1000) >> 5;
    return 850 + ((extra > 150) ? 150 : extra);
}

static void pol_copy_entry_words(volatile uint32_t *dst, const z8_selection_entry_t *src) {
    const uint32_t *s = (const uint32_t *)src;
    for (uint32_t i = 0u; i < (sizeof(z8_selection_entry_t) / 4u); ++i) dst[i] = s[i];
}

static void pol_read_user_af_rect_q12(
    int use_real_af, uint32_t setdb_area, int32_t *out_cx, int32_t *out_cy, int32_t *out_w, int32_t *out_h
) {
    int32_t cx = 2048, cy = 2048, w = 0, h = 0;
    if (use_real_af) {
        if (setdb_area == Z8_SETDB_AF_AREA_AUTO) {
            /* r121: Authoritative Photo Auto-Area AF (SettingDB 0x0A03D484A0 == 6 / PTP 0x8011):
             * ALWAYS full-frame unbounded, even when Nikon's saliency fallback sets 0x1B44 == 3! */
            *out_cx = 2048; *out_cy = 2048; *out_w = 0; *out_h = 0;
            return;
        }
        if (z8_setdb_af_area_is_bounded(setdb_area)) {
            /* r121: Authoritative Bounded Photo AF-Area (Pinpoint/Single/Dynamic/Wide-S/L/C1/C2/3D):
             * Nikon leaves 0x1B44 == 0 in Single & Wide-S/L/C1/C2, so SettingDB is mandatory! */
            z8_setdb_af_area_box_q12(setdb_area, pol_af_area_q12_rect(), pol_af_grid_xy(),
                                     out_cx, out_cy, out_w, out_h);
            return;
        }
        /* Fallback for Video mode or legacy host tests (setdb_area == Z8_SETDB_AF_AREA_UNSET) */
        uint32_t area_mode = pol_read_af_area_mode();
        uint32_t sw_cmd    = pol_read_switch_cmd();
        uint32_t man_ovr   = pol_read_manual_override();
        int is_auto_saliency_fb = (area_mode == 3u && man_ovr == 1u && (sw_cmd == Z8_SW_CMD_TOUCH_OR_AREA || (sw_cmd == Z8_SW_CMD_AF_POINT && pol_read_manual_reason() == 2u)));
        if (area_mode != 0u && !is_auto_saliency_fb) {
            const volatile int16_t *qr = pol_af_area_q12_rect();
            if (qr && qr[2] > 0 && qr[3] > 0 && (uint32_t)(qr[0] - 1) < 4095u && (uint32_t)(qr[1] - 1) < 4095u) {
                *out_cx = qr[0]; *out_cy = qr[1];
                *out_w  = qr[2]; *out_h  = qr[3];
                return;
            }
            const volatile int16_t *gxy = pol_af_grid_xy();
            if (gxy && (uint32_t)gxy[0] < Z8_PDAF_GRID_COLS && (uint32_t)gxy[1] < Z8_PDAF_GRID_ROWS) {
                cx = ((gxy[0] * 2 + 1) * 2048) / (int32_t)Z8_PDAF_GRID_COLS;
                cy = ((gxy[1] * 2 + 1) * 2048) / (int32_t)Z8_PDAF_GRID_ROWS;
                w  = 320;
                h  = 320;
            }
        }
    }
    *out_cx = cx; *out_cy = cy;
    *out_w  = w;  *out_h  = h;
}

static int32_t pol_hist_percentile_bin(const uint16_t hist[30], uint32_t valid, uint32_t pct_num) {
    if (valid == 0u) return -1;
    uint32_t target = (valid * pct_num) / 100u;
    uint32_t acc = 0u;
    for (int32_t b = 0; b < 30; ++b) {
        acc += hist[b];
        if (acc > target) return b;
    }
    return 29;
}

/* Robust inner-core median PDAF depth bin (immune to edge twigs & single-cell outliers!) */
static int32_t pol_sample_cand_depth_bin(
    const z8_pdaf_depth_grid_t *grid,
    int32_t cx_q12, int32_t cy_q12, int32_t w_q12, int32_t h_q12
) {
    if (!grid || w_q12 <= 0 || h_q12 <= 0) return -1;
    int32_t hw = w_q12 >> 1, hh = h_q12 >> 1;
    int32_t c0, c1, r0, r1;
    if (grid->cell_w > 0 && grid->cell_h > 0 &&
        ((int32_t)grid->cell_w * 37 > 2048 || (int32_t)grid->cell_h * 25 > 2048)) {
        int32_t cw = (int32_t)grid->cell_w, ch = (int32_t)grid->cell_h;
        int32_t hcw = cw >> 1, hch = ch >> 1;
        int32_t dx0 = (cx_q12 - hw) - (int32_t)grid->origin_x;
        int32_t dx1 = (cx_q12 + hw) - (int32_t)grid->origin_x;
        int32_t dy0 = (cy_q12 - hh) - (int32_t)grid->origin_y;
        int32_t dy1 = (cy_q12 + hh) - (int32_t)grid->origin_y;
        c0 = pol_clamp32((dx0 >= 0 ? (dx0 + hcw) : (dx0 - hcw)) / cw, 0, 36);
        c1 = pol_clamp32((dx1 >= 0 ? (dx1 + hcw) : (dx1 - hcw)) / cw, c0, 36);
        r0 = pol_clamp32((dy0 >= 0 ? (dy0 + hch) : (dy0 - hch)) / ch, 0, 24);
        r1 = pol_clamp32((dy1 >= 0 ? (dy1 + hch) : (dy1 - hch)) / ch, r0, 24);
    } else {
        c0 = pol_clamp32(((cx_q12 - hw) * 37) >> 12, 0, 36);
        c1 = pol_clamp32(((cx_q12 + hw) * 37) >> 12, c0, 36);
        r0 = pol_clamp32(((cy_q12 - hh) * 25) >> 12, 0, 24);
        r1 = pol_clamp32(((cy_q12 + hh) * 25) >> 12, r0, 24);
    }

    int32_t cw_n = c1 - c0 + 1, rh_n = r1 - r0 + 1;
    int32_t ic0 = c0 + (cw_n >> 2), ic1 = c1 - (cw_n >> 2);
    int32_t ir0 = r0 + (rh_n >> 2), ir1 = r1 - (rh_n >> 2);
    if (ic0 > ic1) { ic0 = c0; ic1 = c1; }
    if (ir0 > ir1) { ir0 = r0; ir1 = r1; }

    _Alignas(4) uint16_t chist[32];
    _Alignas(4) uint16_t fhist[32];
    pol_zero_words(chist, 16u);
    pol_zero_words(fhist, 16u);
    uint32_t cvalid = 0u, fvalid = 0u;

    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];

    for (int32_t r = r0; r <= r1; ++r) {
        int32_t base = r * 37;
        int in_r = (r >= ir0 && r <= ir1);
        for (int32_t c = c0; c <= c1; ++c) {
            int32_t i = base + c;
            uint8_t b = dbin[i];
            if (invf[i] || b >= 30u) continue;
            fhist[b]++; fvalid++;
            if (in_r && c >= ic0 && c <= ic1) {
                chist[b]++; cvalid++;
            }
        }
    }
    if (cvalid >= 2u) return pol_hist_percentile_bin(chist, cvalid, 45u);
    if (fvalid > 0u)  return pol_hist_percentile_bin(fhist, fvalid, 25u);
    return -1;
}

/* Publish coast status + robust depth/family hints to Hook B1 */
static void pol_sync_b1_coast(z8_subject_policy_state_t *st, int32_t pred_cx_q12, int32_t pred_cy_q12) {
    if (!(st->feature_mask & Z8_POL_V2_FEAT_B1_COAST_SYNC)) return;
    volatile Z8AfB1State *b1 = pol_afb1_state(st);
    if (!b1 || b1->magic != Z8_AF_B1_MAGIC) return;
    z8_pol_v2_ext_t *v2 = pol_v2_ext(st);

    uint8_t coast = (uint8_t)(st->coast_active != 0u);
    b1->pol_coast_gid   = st->active_gid;
    b1->pol_pred_cx_q12 = (int16_t)pred_cx_q12;
    b1->pol_pred_cy_q12 = (int16_t)pred_cy_q12;
    b1->pol_pan_active  = (uint8_t)(st->pan_active != 0u);

    /* Pack (pol_family_hint << 24 | pol_depth_hint << 16) into upper 16b of b1->filt_y_q8 */
    uint32_t fy = (uint32_t)b1->filt_y_q8 & 0x0000FFFFu;
    uint32_t dhint = (v2->active_depth_bin >= 0 && v2->active_depth_bin < 30)
                     ? (uint32_t)v2->active_depth_bin : 0xFFu;
    uint32_t fhint = (st->active_family & 0x0Fu);
    b1->filt_y_q8 = (int32_t)(fy | (dhint << 16) | (fhint << 24));

    pol_dmb_ishst();
    b1->pol_coast_active = coast;
    if (coast) v2->b1_coast_handoffs++;
}

/* v2->reserved[0] bitfields (32b, ZERO extra DRAM bytes):
 *   bits  0.. 3 (4b): recede_streak (0..15)
 *   bit       4 (1b): occl_fg_seen  (0..1)
 *   bits  5.. 9 (5b): df_mode_mask  (persists across tracking resets)
 *   bits 10..14 (5b): df_pend_mask  (persists across tracking resets)
 *   bits 15..17 (3b): df_chg_streak (persists across tracking resets)
 *   bits 18..31 (14b): pose_ref_score (0..16383)
 */
#define POL_R0_REC_MASK       0x0000000Fu
#define POL_R0_OCCL_FG_BIT    0x00000010u
#define POL_R0_DF_PERSIST     0x0003FFE0u
#define POL_R0_POSE_SHIFT     18u

static void pol_reset_tracking_state(z8_subject_policy_state_t *st) {
    z8_pol_v2_ext_t *v2 = pol_v2_ext(st);
    uint32_t keep_df = v2->reserved[0] & POL_R0_DF_PERSIST;
    uint8_t  keep_bm = v2->bm_menu_cache;
    pol_zero_words(&st->active_gid, 21u);
    st->active_gid       = -1;
    st->active_family    = Z8_POL_FAM_OTHER;
    st->pending_gid      = -1;
    st->last_chosen_gid  = -1;
    st->part_active_cat  = Z8_CAT_NONE;
    st->part_pending_cat = Z8_CAT_NONE;
    st->pre_occl_count   = 0u;
    for (uint32_t i = 0u; i < Z8_POL_MAX_PRE_OCCL_GIDS; ++i) st->pre_occl_gids[i] = -1;
    v2->active_depth_bin   = -1;
    v2->active_depth_q4    = -1;
    v2->part_up_cat        = Z8_CAT_NONE;
    v2->part_up_streak     = 0u;
    v2->depth_valid_streak = 0u;
    v2->kin_anchor_cx_q12  = 0;
    v2->kin_anchor_cy_q12  = 0;
    v2->kin_scale_w_q12    = 0;
    v2->kin_scale_h_q12    = 0;
    v2->kin_fast_vx_q8     = 0;
    v2->kin_fast_vy_q8     = 0;
    v2->active_vz_q4       = 0;
    v2->anat_pose_lock     = 0u;
    v2->vip_kin_armed      = 0u;
    v2->depth_spike_streak = 0u;
    v2->bm_menu_cache      = keep_bm;
    v2->_pad16e            = 0u;
    v2->reserved[0]        = keep_df;
}

void z8_subject_policy_init_defaults(volatile z8_subject_policy_state_t *vst) {
    if (!vst) return;
    z8_subject_policy_state_t *st = (z8_subject_policy_state_t *)vst;
    pol_zero_words(st, (uint32_t)(sizeof(z8_subject_policy_state_t) / 4u));
    st->version               = Z8_SUBJ_POLICY_VERSION;
    st->enabled               = 0u;
    st->profile               = Z8_POL_PROFILE_STOCK;
    st->feature_mask          = Z8_POL_V2_FEAT_ALL;
    st->flags                 = Z8_POL_FLAG_DEFAULT_MASK;
    st->hyst_margin_pct       = Z8_POL_DEF_HYST_MARGIN_PCT;
    st->normal_confirm_frames = Z8_POL_DEF_NORMAL_CONFIRM;
    st->decoy_confirm_frames  = 12u;
    st->pan_confirm_frames    = Z8_POL_DEF_PAN_CONFIRM;
    st->coast_max_frames      = 24u;  /* ~400ms @ 60Hz */
    st->part_downgrade_frames = 4u;   /* ONLY applied to LIVE non-expired non-stale eyes! */
    st->pan_shift_thresh_q12  = Z8_POL_DEF_PAN_SHIFT_Q12;
    st->reacq_gate_base_q12   = Z8_POL_DEF_REACQ_BASE_Q12;
    st->reacq_gate_step_q12   = Z8_POL_DEF_REACQ_STEP_Q12;
    st->last_chosen_gid       = -1;
    st->last_orig_primary_gid = -1;
    for (uint32_t i = 0u; i < Z8_POL_MAX_MOTION_SAMPLES; ++i) st->prev_samples[i].gid = -1;
    z8_pol_v2_ext_t *v2 = pol_v2_ext(st);
    v2->depth_jump_bins  = Z8_POL_V2_DEF_DEPTH_JUMP_BINS;
    v2->active_depth_bin = -1;
    v2->active_depth_q4  = -1;
    v2->part_up_cat      = Z8_CAT_NONE;
    v2->af_center_cx_q12 = 2048;
    v2->af_center_cy_q12 = 2048;
    v2->v2_schema        = 2u;
    pol_reset_tracking_state(st);
    pol_dmb_ishst();
    __atomic_store_n(&vst->magic, Z8_SUBJ_POLICY_MAGIC, __ATOMIC_RELEASE);
}

static void pol_lazy_init(z8_subject_policy_state_t *st) {
    if (st->magic == Z8_SUBJ_POLICY_MAGIC && st->version == Z8_SUBJ_POLICY_VERSION) {
        z8_pol_v2_ext_t *v2 = pol_v2_ext(st);
        if (v2->v2_schema != 2u) {
            if (v2->depth_jump_bins == 0u) v2->depth_jump_bins = Z8_POL_V2_DEF_DEPTH_JUMP_BINS;
            v2->active_depth_bin   = -1;
            v2->active_depth_q4    = -1;
            v2->part_up_cat        = Z8_CAT_NONE;
            v2->part_up_streak     = 0u;
            v2->depth_valid_streak = 0u;
            v2->af_center_cx_q12   = 2048;
            v2->af_center_cy_q12   = 2048;
            v2->v2_schema          = 2u;
        }
        return;
    }
    uint32_t prev_en = st->enabled, prev_prof = st->profile;
    uint32_t prev_feat = st->feature_mask, prev_flg = st->flags;
    z8_subject_policy_init_defaults(st);
    if (prev_en != 0u)   st->enabled      = prev_en;
    if (prev_prof != 0u) st->profile      = prev_prof;
    if (prev_feat != 0u) st->feature_mask = prev_feat;
    if (prev_flg != 0u)  st->flags        = prev_flg;
}

static int pol_nf_is_safe_bypass(const z8_subject_policy_state_t *st) {
    if (st && (st->flags & Z8_POL_FLAG_STANDALONE_NO_NF) != 0u) return 0;
    volatile z8_nf_ctrl_view_t *ctrl = pol_nf_ctrl();
    return (ctrl && ctrl->magic == Z8_NF_CTRL_MAGIC && ctrl->safe_bypass != 0u) ? 1 : 0;
}

static int pol_nf_allowed(const z8_subject_policy_state_t *st) {
    if ((st->flags & Z8_POL_FLAG_STANDALONE_NO_NF) != 0u) return 1;
    volatile z8_nf_ctrl_view_t *ctrl = pol_nf_ctrl();
    if (!ctrl || ctrl->magic != Z8_NF_CTRL_MAGIC || ctrl->safe_bypass != 0u) return 0;
    return ((ctrl->enabled_mask & Z8_NF_MOD_SUBJ_POLICY) != 0u) ? 1 : 0;
}

int32_t z8_subject_policy_check_invariants(const z8_selection_list_t *sl) {
    if (!sl) return -1;
    if (sl->count < 1 || sl->count > (int32_t)Z8_MAX_SELECTION_ENTRIES) return -6;
    int32_t n_pri = 0, n_sec = 0;
    for (int32_t i = 0; i < sl->count; ++i) {
        uint32_t r = sl->entries[i].selection_rank;
        if (r == Z8_RANK_PRIMARY) { if (++n_pri > 1) return -7; }
        else if (r == Z8_RANK_SECONDARY) { if (++n_sec > 2) return -8; }
    }
    return 0;
}

/* ============================================================================
 * 4. Candidate Extraction, User AF Zone Prior & Bilateral Depth-Jump Scoring
 * ============================================================================ */

typedef struct pol_cand {
    int32_t  sl_idx, gid, score;
    uint32_t stock_rank, family, detect_streak;
    int32_t  cx_q12, cy_q12, w_q12, h_q12, area_q12, dist_q12, conf_norm;
    int32_t  env_w_q12, env_h_q12, env_area_q12;
    int16_t  ref_w_q12, ref_h_q12;
    int16_t  prev_dist_q12, cand_dx_q12;
    int8_t   depth_bin;
    uint8_t  all_expired, any_stale, suppress_eye, best_tier;
    uint8_t  has_prev, geom_cat_u8, _pad_cand;
    const z8_subject_group_t *grp;
} pol_cand_t;

/* C 4.60: after L0 tap, 44 private cache lines. Old CF80 crossed into CVT1 at candidate 25. */
#define Z8_POL_CANDS_VA UINT64_C(0x0A1171E900)
_Static_assert(Z8_POL_CANDS_VA >= UINT64_C(0x0A1171E880) && (Z8_POL_CANDS_VA & 63u) == 0u,
               "candidate scratch must follow L0 tap and be cache-line aligned");
_Static_assert(Z8_POL_CANDS_VA + sizeof(pol_cand_t) * Z8_MAX_SELECTION_ENTRIES <= UINT64_C(0x0A1171F400),
               "candidate scratch exceeds 2816 B reservation");

static const z8_subject_group_t *pol_find_group(const z8_subject_db_t *db, int32_t gid) {
    if (!db || gid < 0) return NULL;
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) {
        if (db->groups[i].state == Z8_SUBJ_STATE_ACTIVE && db->groups[i].group_id == gid) return &db->groups[i];
    }
    return NULL;
}

static const z8_subject_part_t *pol_get_part(
    const z8_subject_db_t *db, const z8_subject_group_t *grp, int32_t cat
) {
    if (!db || !grp || cat < 0 || cat >= (int32_t)Z8_NUM_CATEGORIES) return NULL;
    int8_t slot = grp->part_slot[cat];
    if (slot < 0 || slot >= (int8_t)Z8_MAX_PARTS_PER_CAT) return NULL;
    const z8_subject_part_t *p = &db->banks[cat].parts[(uint32_t)slot];
    return (p->state == Z8_SUBJ_STATE_ACTIVE) ? p : NULL;
}

static int pol_part_get_rect_safe(const z8_subject_part_t *p, z8_rect16_t *out) {
    if (!p || !out) return 0;
    z8_rect16_t r = z8_part_get_rect(p);
    if (r.w > 0 && r.h > 0) { *out = r; return 1; }
    if (p->det_w > 0 && p->det_h > 0) { out->x = p->det_cx; out->y = p->det_cy; out->w = p->det_w; out->h = p->det_h; return 1; }
    if (p->trk_w > 0 && p->trk_h > 0) { out->x = p->trk_cx; out->y = p->trk_cy; out->w = p->trk_w; out->h = p->trk_h; return 1; }
    if (p->pred_w > 0 && p->pred_h > 0) { out->x = p->pred_cx; out->y = p->pred_cy; out->w = p->pred_w; out->h = p->pred_h; return 1; }
    return 0;
}

static inline int pol_is_eye_cat(int32_t cat) {
    return ((uint32_t)cat < 16u && (((1u << (uint32_t)cat) & ((1u << Z8_CAT_LEYE_IND) | (1u << Z8_CAT_REYE_IND) |
                                                               (1u << Z8_CAT_ANIMAL_LEYE) | (1u << Z8_CAT_ANIMAL_REYE))) != 0u));
}

typedef struct pol_frame_ctx {
    const z8_subject_db_t      *db;
    const z8_pdaf_depth_grid_t *grid;
    int32_t fw, fh, af_cx, af_cy, af_w, af_h;
    int     has_bounded_af;
} pol_frame_ctx_t;

static __attribute__((noinline)) void pol_extract_cand(
    const pol_frame_ctx_t *fc, const z8_selection_entry_t *e, int32_t sl_idx, pol_cand_t *out
) {
    const z8_subject_db_t *db = fc->db;
    out->sl_idx = sl_idx; out->gid = e->group_id; out->stock_rank = e->selection_rank;
    out->family = z8_subject_policy_cat_to_family(e->input_cat);
    out->cx_q12 = fc->af_cx; out->cy_q12 = fc->af_cy;
    out->w_q12 = 0; out->h_q12 = 0; out->area_q12 = 0; out->dist_q12 = 0;
    out->env_w_q12 = 0; out->env_h_q12 = 0; out->env_area_q12 = 0;
    out->ref_w_q12 = 0; out->ref_h_q12 = 0;
    out->prev_dist_q12 = -1; out->cand_dx_q12 = 0;
    out->conf_norm = 500; out->detect_streak = 0u; out->depth_bin = -1;
    out->all_expired = 0u; out->any_stale = 0u; out->suppress_eye = 0u; out->best_tier = 0u;
    out->has_prev = 0u; out->geom_cat_u8 = (uint8_t)Z8_CAT_UNKNOWN; out->_pad_cand = 0u;
    out->score = 0; out->grp = pol_find_group(db, e->group_id);

    int32_t cx = 0, cy = 0, rw = 0, rh = 0, got_geom = 0, geom_cat = e->input_cat;
    int32_t env_cx = 0, env_cy = 0, env_w = 0, env_h = 0, env_area_px = 0;

    if (out->grp != NULL) {
        out->all_expired = out->grp->all_parts_expired ? 1u : 0u;
        int32_t max_conf = 0;
        uint32_t max_streak = 0u, live_parts = 0u, fam_found = Z8_POL_FAM_OTHER, max_tier = 0u;

        for (uint32_t k = 0u; k < 10u; ++k) {
            int32_t cat = (int32_t)k_geom_part_order[k];
            const z8_subject_part_t *p = pol_get_part(db, out->grp, cat);
            if (!p) continue;
            uint32_t f = z8_subject_policy_cat_to_family(cat);
            if (fam_found == Z8_POL_FAM_OTHER && f != Z8_POL_FAM_OTHER) fam_found = f;
            if ((cat == Z8_CAT_FACE_IND || cat == Z8_CAT_ANIMAL_HEAD) && p->suppress_eye != 0u) {
                out->suppress_eye = 1u;
            }
            if (p->expired_flag == 0u) {
                live_parts++;
                uint32_t ptier = pol_cat_tier(cat);
                if (p->stale_flag == 0u && ptier > max_tier) max_tier = ptier;
                int32_t cn = pol_norm_conf(p->confidence_score);
                if (cn > max_conf) max_conf = cn;
                if ((uint32_t)p->detect_streak > max_streak) max_streak = (uint32_t)p->detect_streak;
                z8_rect16_t r;
                if (pol_part_get_rect_safe(p, &r)) {
                    int32_t pa = (int32_t)r.w * (int32_t)r.h;
                    if (pa > env_area_px) {
                        env_area_px = pa;
                        env_cx = r.x; env_cy = r.y; env_w = r.w; env_h = r.h;
                    }
                    if (!got_geom) {
                        cx = r.x; cy = r.y; rw = r.w; rh = r.h;
                        geom_cat = cat;
                        out->any_stale = p->stale_flag ? 1u : 0u;
                        got_geom = 1;
                    }
                }
            }
        }
        if (!out->suppress_eye) {
            static const uint8_t k_eye_cats[4] = {
                Z8_CAT_LEYE_IND, Z8_CAT_REYE_IND, Z8_CAT_ANIMAL_LEYE, Z8_CAT_ANIMAL_REYE
            };
            for (uint32_t ek = 0u; ek < 4u; ++ek) {
                const z8_subject_part_t *ep = pol_get_part(db, out->grp, (int32_t)k_eye_cats[ek]);
                if (ep && ep->expired_flag == 0u && ep->stale_flag == 0u &&
                    ep->occluded_flag == 0u && (ep->confidence_score <= 0 || ep->confidence_score >= 450)) {
                    max_tier = 3u;
                    live_parts++;
                    break;
                }
            }
        }
        if (!got_geom) {
            for (uint32_t k = 0u; k <= Z8_NUM_CATEGORIES; ++k) {
                int32_t cat = (k == 0u) ? e->selected_part_cat : (int32_t)k_part_pref_order[k - 1u];
                const z8_subject_part_t *p = pol_get_part(db, out->grp, cat);
                z8_rect16_t r;
                if (p && pol_part_get_rect_safe(p, &r)) {
                    cx = r.x; cy = r.y; rw = r.w; rh = r.h;
                    geom_cat = cat;
                    out->any_stale = (p->stale_flag != 0u);
                    if (fam_found == Z8_POL_FAM_OTHER) {
                        uint32_t pf = z8_subject_policy_cat_to_family(cat);
                        if (pf != Z8_POL_FAM_OTHER) fam_found = pf;
                    }
                    got_geom = 1; break;
                }
            }
        }
        if (fam_found != Z8_POL_FAM_OTHER || got_geom) out->family = fam_found;
        if (live_parts == 0u) out->all_expired = 1u;
        out->conf_norm = max_conf; out->detect_streak = max_streak;
        out->best_tier = (uint8_t)max_tier;
    }

    if (e->rect_w > 0 && e->rect_h > 0) {
        int32_t ea = (int32_t)e->rect_w * (int32_t)e->rect_h;
        if (ea > env_area_px) {
            env_area_px = ea;
            env_cx = (int32_t)e->rect_x + ((int32_t)e->rect_w / 2);
            env_cy = (int32_t)e->rect_y + ((int32_t)e->rect_h / 2);
            env_w  = (int32_t)e->rect_w;
            env_h  = (int32_t)e->rect_h;
        }
        if (!got_geom) {
            cx = (int32_t)e->rect_x + ((int32_t)e->rect_w / 2);
            cy = (int32_t)e->rect_y + ((int32_t)e->rect_h / 2);
            rw = (int32_t)e->rect_w; rh = (int32_t)e->rect_h;
            got_geom = 1;
        }
    }

    if (got_geom) {
        out->geom_cat_u8 = (uint8_t)(((uint32_t)geom_cat < Z8_NUM_CATEGORIES) ? geom_cat : Z8_CAT_UNKNOWN);
        out->cx_q12   = pol_to_q12(cx, fc->fw);
        out->cy_q12   = pol_to_q12(cy, fc->fh);
        out->w_q12    = pol_to_q12(rw, fc->fw);
        out->h_q12    = pol_to_q12(rh, fc->fh);
        out->area_q12 = (out->w_q12 * out->h_q12) >> 12;
        out->env_w_q12 = (env_w > rw) ? pol_to_q12(env_w, fc->fw) : out->w_q12;
        out->env_h_q12 = (env_h > rh) ? pol_to_q12(env_h, fc->fh) : out->h_q12;
        out->env_area_q12 = (out->env_w_q12 * out->env_h_q12) >> 12;
        if (out->env_area_q12 < out->area_q12) out->env_area_q12 = out->area_q12;
        out->dist_q12 = pol_oct_dist(out->cx_q12 - fc->af_cx, out->cy_q12 - fc->af_cy);
        /* Normalize human torso-only scale to head/face reference scale (~9/16) for cross-pose consistency */
        if (geom_cat == Z8_CAT_BODY_IND) {
            out->ref_w_q12 = (int16_t)((out->w_q12 * 9) >> 4);
            out->ref_h_q12 = (int16_t)((out->h_q12 * 9) >> 4);
        } else {
            out->ref_w_q12 = (int16_t)out->w_q12;
            out->ref_h_q12 = (int16_t)out->h_q12;
        }
        if (fc->grid) {
            int32_t dbin = pol_sample_cand_depth_bin(fc->grid, out->cx_q12, out->cy_q12, out->w_q12, out->h_q12);
            /* Sub-cell distant sports head fallback: sample full body/subject core when head < 1.3 PDAF cells */
            if ((out->w_q12 < 140 || out->h_q12 < 160) && env_w > 0 && env_h > 0 &&
                out->env_area_q12 > out->area_q12 * 2) {
                int32_t ecx = pol_to_q12(env_cx, fc->fw);
                int32_t ecy = pol_to_q12(env_cy, fc->fh);
                int32_t edb = pol_sample_cand_depth_bin(fc->grid, ecx, ecy, out->env_w_q12, out->env_h_q12);
                if (dbin < 0 || (edb >= 0 && edb < dbin)) dbin = edb;
            }
            out->depth_bin = (int8_t)dbin;
        }
    }
}

/* Synthesize a SelectionEntry from an active SubjectDb group omitted by Stock's top-3 cap */
static __attribute__((noinline)) int32_t pol_inject_db_group_to_sl(
    z8_selection_list_t *sl, const pol_frame_ctx_t *fc, int32_t target_gid
) {
    if (!sl || !fc || !fc->db || target_gid < 0) return -1;
    const z8_subject_group_t *grp = pol_find_group(fc->db, target_gid);
    if (!grp || grp->all_parts_expired != 0u) return -1;

    int32_t n = sl->count;
    if (n < 0) n = 0;
    if (n > (int32_t)Z8_MAX_SELECTION_ENTRIES) n = (int32_t)Z8_MAX_SELECTION_ENTRIES;
    for (int32_t i = 0; i < n; ++i) {
        if (sl->entries[i].action_mode != 0u && sl->entries[i].group_id == target_gid) return i;
    }

    int32_t cx = 0, cy = 0, rw = 0, rh = 0, icat = -1;
    for (uint32_t k = 0u; k < 10u; ++k) {
        int32_t cat = (int32_t)k_geom_part_order[k];
        const z8_subject_part_t *p = pol_get_part(fc->db, grp, cat);
        z8_rect16_t r;
        if (p && p->expired_flag == 0u && pol_part_get_rect_safe(p, &r)) {
            cx = r.x; cy = r.y; rw = r.w; rh = r.h; icat = cat;
            break;
        }
    }
    if (icat < 0) return -1;

    int32_t ins = -1;
    if (n < (int32_t)Z8_MAX_SELECTION_ENTRIES) {
        ins = n;
        sl->count = n + 1;
    } else {
        for (int32_t i = n - 1; i >= 0; --i) {
            if (sl->entries[i].selection_rank == Z8_RANK_CANDIDATE) { ins = i; break; }
        }
    }
    if (ins < 0) return -1;

    z8_selection_entry_t *e = &sl->entries[ins];
    pol_zero_words(e, (uint32_t)(sizeof(*e) / 4u));
    e->action_mode       = 2u;
    e->group_id          = target_gid;
    e->input_cat         = icat;
    e->selection_rank    = Z8_RANK_CANDIDATE;
    e->selected_part_cat = Z8_CAT_NONE;
    e->rect_w            = (int16_t)pol_clamp32(rw, 1, fc->fw);
    e->rect_h            = (int16_t)pol_clamp32(rh, 1, fc->fh);
    e->rect_x            = (int16_t)pol_clamp32(cx - (rw >> 1), 0, fc->fw - 1);
    e->rect_y            = (int16_t)pol_clamp32(cy - (rh >> 1), 0, fc->fh - 1);
    return ins;
}

static inline int pol_cand_in_af_box(const pol_cand_t *c, const pol_frame_ctx_t *fc) {
    int32_t hw = (fc->af_w > 0) ? (fc->af_w >> 1) : 400;
    int32_t hh = (fc->af_h > 0) ? (fc->af_h >> 1) : 400;
    return (pol_abs32(c->cx_q12 - fc->af_cx) <= hw + 96 &&
            pol_abs32(c->cy_q12 - fc->af_cy) <= hh + 96) ? 1 : 0;
}

static inline int pol_cand_far_out_af_box(const pol_cand_t *c, const pol_frame_ctx_t *fc) {
    int32_t aw = (fc->af_w > 0) ? fc->af_w : 800;
    int32_t ah = (fc->af_h > 0) ? fc->af_h : 800;
    return (pol_abs32(c->cx_q12 - fc->af_cx) > aw + 128 ||
            pol_abs32(c->cy_q12 - fc->af_cy) > ah + 128) ? 1 : 0;
}

static inline int pol_cand_allowed_in_strict_box(
    int32_t ci, const pol_cand_t *c, int32_t stock_pri_ci, const pol_frame_ctx_t *fc
) {
    if (z8_af_box_overlaps_q12(c->cx_q12, c->cy_q12, c->w_q12, c->h_q12,
                               fc->af_cx, fc->af_cy, fc->af_w, fc->af_h)) {
        return 1;
    }
    /* Never suppress a real non-Unknown subject that Nikon itself already validated as PRIMARY
     * (e.g. user customized Wide-C1/C2 wider than factory default). Only block AI breakout! */
    if (ci >= 0 && ci == stock_pri_ci && c->family != (uint32_t)Z8_POL_FAM_OTHER) {
        return 1;
    }
    return 0;
}

static int32_t pol_score_candidate(
    const pol_cand_t *c, const pol_frame_ctx_t *fc, uint32_t profile, int use_profile,
    int32_t active_gid, uint32_t active_family, int32_t active_depth_bin, uint32_t depth_jump_bins,
    int use_depth, int pan_reframe, uint32_t active_seen_frames, int32_t active_dist_q12
) {
    uint32_t prof_idx = (use_profile && profile <= (uint32_t)Z8_POL_PROFILE_FOREGROUND)
                        ? profile : (uint32_t)Z8_POL_PROFILE_STOCK;
    uint32_t fam_idx  = (c->family < 4u) ? c->family : (uint32_t)Z8_POL_FAM_OTHER;

    int32_t score = (int32_t)k_profile_fam_bonus[prof_idx][fam_idx];
    int32_t env_norm = (c->env_area_q12 + 3) >> 2;
    int32_t eff_area = (c->area_q12 >= env_norm) ? c->area_q12 : env_norm;
    int32_t size_lin = (int32_t)pol_isqrt32((uint32_t)(eff_area > 0 ? eff_area : 0));
    int32_t area_pts = size_lin * ((prof_idx == (uint32_t)Z8_POL_PROFILE_FOREGROUND) ? 40 : 24);
    score += (area_pts > 1100) ? 1100 : area_pts;
    score += (c->dist_q12 < 2800) ? ((2800 - c->dist_q12) >> 2) : 0;
    score += (c->conf_norm * 3) / 10;

    if (c->detect_streak >= 7u && c->conf_norm > 699) score += 120;
    else if (c->detect_streak >= 3u) score += 50;

    if ((!fc || !fc->has_bounded_af) && prof_idx == (uint32_t)Z8_POL_PROFILE_STOCK &&
        (active_gid < 0 || pan_reframe) && c->stock_rank == Z8_RANK_PRIMARY) {
        score += 120;
    }
    if (pan_reframe && c->has_prev != 0u && (!fc || !fc->has_bounded_af)) {
        int32_t dd = c->dist_q12 - (int32_t)c->prev_dist_q12;
        if (dd <= -28)     score += 95;
        else if (dd >= 28) score -= 115;
    }

    /* Bounded / Off-Center User AF-Area Spatial Prior:
     * Overrides Stock's central-giant bias on group acquisition & guards defocus-start zones! */
    if (fc && fc->has_bounded_af) {
        int32_t hw = (fc->af_w > 0) ? (fc->af_w >> 1) : 400;
        int32_t hh = (fc->af_h > 0) ? (fc->af_h >> 1) : 400;
        int32_t adx = pol_abs32(c->cx_q12 - fc->af_cx);
        int32_t ady = pol_abs32(c->cy_q12 - fc->af_cy);
        if (adx <= hw + 96 && ady <= hh + 96) {
            int32_t bonus = 720;
            if (adx <= hw && ady <= hh) bonus += ((hw - adx + hh - ady) >> 3);
            score += (bonus > 920) ? 920 : bonus;
        } else if (adx <= hw + (c->w_q12 >> 1) && ady <= hh + (c->h_q12 >> 1)) {
            score += 220;
        } else if (pol_cand_far_out_af_box(c, fc)) {
            score -= 950;
        } else {
            score -= 460;
        }
    }

    /* Bilateral 37x25 PDAF depth-jump & slow-pan cut-in guard! */
    if (use_depth && active_gid >= 0 && c->gid != active_gid &&
        active_depth_bin >= 0 && c->depth_bin >= 0) {
        int32_t dbin = (int32_t)c->depth_bin - active_depth_bin;
        if (dbin >= (int32_t)depth_jump_bins) {
            score -= 480;
        } else if ((!pan_reframe || (c->family == active_family &&
                                     active_seen_frames >= 12u && c->detect_streak <= 16u)) &&
                   active_seen_frames >= 5u && (-dbin) >= (int32_t)depth_jump_bins &&
                   !(active_depth_bin >= 16 && c->dist_q12 < 750 && c->area_q12 >= 160) &&
                   !(prof_idx == (uint32_t)Z8_POL_PROFILE_FOREGROUND &&
                     active_dist_q12 >= 850 && c->dist_q12 < 600 && c->area_q12 >= 18)) {
            score -= 480;
        }
    }

    if (c->any_stale != 0u)   score -= 300;
    if (c->all_expired != 0u) score -= 1500;
    return score;
}

static int pol_coldstart_prof_override(
    const pol_cand_t *best, const pol_cand_t *stock_pri,
    uint32_t active_prof, int use_p3, int use_depth, uint32_t depth_jump_bins
) {
    if (!use_p3 || active_prof == (uint32_t)Z8_POL_PROFILE_STOCK || !best) return 0;
    if (!stock_pri || stock_pri->all_expired != 0u) return 1;
    if (best->gid == stock_pri->gid) return 0;
    if (active_prof == (uint32_t)Z8_POL_PROFILE_FOREGROUND) {
        int depth_closer = (use_depth && stock_pri->depth_bin >= 0 && best->depth_bin >= 0 &&
                            ((int32_t)stock_pri->depth_bin - (int32_t)best->depth_bin) >= (int32_t)depth_jump_bins);
        if (depth_closer && (best->area_q12 >= stock_pri->area_q12 * 2 ||
                             (best->dist_q12 + 300 < stock_pri->dist_q12 &&
                              best->area_q12 * 4 >= stock_pri->area_q12 * 5))) {
            return 1;
        }
        if (stock_pri->dist_q12 >= 850 && best->dist_q12 < 600 &&
            best->env_area_q12 >= 24 && best->env_area_q12 * 4 >= stock_pri->env_area_q12 * 5 &&
            !(use_depth && stock_pri->depth_bin >= 0 && best->depth_bin >= 0 &&
              (int32_t)best->depth_bin > (int32_t)stock_pri->depth_bin + 1)) {
            return 1;
        }
        return 0;
    }
    uint32_t bf = (best->family < 4u) ? best->family : (uint32_t)Z8_POL_FAM_OTHER;
    uint32_t sf = (stock_pri->family < 4u) ? stock_pri->family : (uint32_t)Z8_POL_FAM_OTHER;
    return ((int32_t)k_profile_fam_bonus[active_prof][bf] >
            (int32_t)k_profile_fam_bonus[active_prof][sf]) ? 1 : 0;
}

static int pol_is_pre_occl_decoy(const z8_subject_policy_state_t *st, int32_t gid) {
    uint32_t n = st->pre_occl_count;
    if (n > Z8_POL_MAX_PRE_OCCL_GIDS) n = Z8_POL_MAX_PRE_OCCL_GIDS;
    for (uint32_t i = 0u; i < n; ++i) {
        if (st->pre_occl_gids[i] == gid) return 1;
    }
    return 0;
}

/* Minimum octogonal distance from (cx, cy) to 5-point trajectory corridor [anch .. pred] */
static int32_t pol_seg_oct_dist(
    int32_t cx, int32_t cy, int32_t ax, int32_t ay, int32_t px, int32_t py
) {
    int32_t dx = px - ax, dy = py - ay;
    int32_t best = pol_oct_dist(cx - ax, cy - ay);
    for (int32_t m = 1; m <= 4; ++m) {
        int32_t sx = ax + ((dx * m) >> 2);
        int32_t sy = ay + ((dy * m) >> 2);
        int32_t d  = pol_oct_dist(cx - sx, cy - sy);
        if (d < best) best = d;
    }
    return best;
}

/* ============================================================================
 * 5. P4: Validity-Gated Schmitt-Trigger Eye <-> Face & Glare Stabilization
 * ============================================================================ */

static int32_t pol_resolve_best_live_part_cat(
    const z8_subject_db_t *db, const z8_subject_group_t *grp, uint8_t suppress_eye
) {
    if (!db || !grp) return Z8_CAT_NONE;
    for (uint32_t i = 0u; i < Z8_NUM_CATEGORIES; ++i) {
        int32_t cat = (int32_t)k_part_pref_order[i];
        int is_eye = pol_is_eye_cat(cat);
        if (suppress_eye != 0u && is_eye) continue;
        const z8_subject_part_t *p = pol_get_part(db, grp, cat);
        z8_rect16_t r;
        if (!p || p->expired_flag != 0u || p->stale_flag != 0u || p->occluded_flag != 0u ||
            !pol_part_get_rect_safe(p, &r)) {
            continue;
        }
        if (is_eye && p->confidence_score > 0 && p->confidence_score < 450) continue;
        return cat;
    }
    return Z8_CAT_NONE;
}

static void pol_set_part_cat(z8_subject_policy_state_t *st, int32_t cat) {
    st->part_active_cat  = cat;
    st->part_pending_cat = Z8_CAT_NONE;
    st->part_down_streak = 0u;
    st->part_lat_streak  = 0u;
    z8_pol_v2_ext_t *v2 = pol_v2_ext(st);
    v2->part_up_cat      = Z8_CAT_NONE;
    v2->part_up_streak   = 0u;
}

static int pol_eye_inside_parent(
    const z8_subject_db_t *db, const z8_subject_group_t *grp, const z8_rect16_t *eye_r
) {
    const z8_subject_part_t *fp = pol_get_part(db, grp, Z8_CAT_FACE_IND);
    if (!fp || fp->expired_flag != 0u) fp = pol_get_part(db, grp, Z8_CAT_ANIMAL_HEAD);
    if (!fp || fp->expired_flag != 0u) fp = pol_get_part(db, grp, Z8_CAT_HEAD_IND);
    if (!fp || fp->expired_flag != 0u) return 1;
    z8_rect16_t fr;
    if (!pol_part_get_rect_safe(fp, &fr) || fr.w <= 0 || fr.h <= 0) return 1;
    int32_t dx = pol_abs32((int32_t)eye_r->x - (int32_t)fr.x);
    int32_t dy = pol_abs32((int32_t)eye_r->y - (int32_t)fr.y);
    return (dx * 2 <= fr.w + 4 && dy * 2 <= fr.h + 4) ? 1 : 0;
}

static __attribute__((noinline)) int pol_apply_part_stabilization(
    z8_subject_policy_state_t *st,
    const z8_subject_db_t *db,
    const pol_cand_t *pri_cand,
    z8_selection_entry_t *entry,
    int primary_changed,
    uint32_t gyro,
    uint32_t dt_frames,
    int use_speed_adapt,
    int af_unfocused
) {
    int32_t stock_sel = entry->selected_part_cat;
    int32_t desired = ((uint32_t)stock_sel < Z8_NUM_CATEGORIES)
                      ? stock_sel : pol_resolve_best_live_part_cat(db, pri_cand->grp, pri_cand->suppress_eye);
    z8_pol_v2_ext_t *v2 = pol_v2_ext(st);

    if (primary_changed || (uint32_t)st->part_active_cat >= Z8_NUM_CATEGORIES) {
        pol_set_part_cat(st, desired);
        if (stock_sel < 0 && (desired == Z8_CAT_RIDER_HELMET || desired == Z8_CAT_PLANE_COCKPIT)) {
            entry->selected_part_cat = desired;
            return 1;
        }
        return 0;
    }
    if (desired < 0) return 0;

    int32_t cur_cat = st->part_active_cat;
    uint32_t cur_tier = pol_cat_tier(cur_cat), des_tier = pol_cat_tier(desired);

    if (desired == cur_cat) {
        pol_set_part_cat(st, desired);
        return 0;
    }

    int fast_pan = (st->pan_active != 0u || gyro == Z8_GYRO_STATE_PAN) ? 1 : 0;
    int32_t spd_q12 = (pol_abs32(st->track_vx_q8) + pol_abs32(st->track_vy_q8)) >> 8;
    int in_motion = (fast_pan || gyro == Z8_GYRO_STATE_SLOW || spd_q12 >= 48) ? 1 : 0;

    /* (A) Upward promotion (e.g. Face/Head -> Eye):
     *     - 0-frame instant Eye re-promotion after head turn (from_head_turn) or in_motion
     *     - Unfocused Schmitt guard (720 vs 600) avoids premature eye shrink during initial defocus */
    if (des_tier > cur_tier) {
        if (pol_is_eye_cat(desired) && use_speed_adapt) {
            const z8_subject_part_t *dp = pol_get_part(db, pri_cand->grp, desired);
            if (!dp || dp->expired_flag != 0u || dp->stale_flag != 0u ||
                dp->occluded_flag != 0u || pri_cand->suppress_eye != 0u) {
                entry->selected_part_cat = cur_cat;
                st->part_stabilizations++;
                v2->adaptive_part_hold++;
                return 1;
            }
            if (!in_motion) {
                int from_head_turn = ((v2->anat_pose_lock & 18u) != 0u || cur_tier <= 1u);
                int32_t conf_req = af_unfocused ? 720 : 600;
                int32_t turn_conf_req = (cur_tier <= 1u) ? 450 : 530;
                int strong_eye = (dp->confidence_score <= 0 || dp->confidence_score >= conf_req ||
                                  dp->detect_streak >= 3u ||
                                  (!af_unfocused && from_head_turn && dp->confidence_score >= turn_conf_req));
                if (!strong_eye) {
                    if (v2->part_up_cat != desired) {
                        v2->part_up_cat    = desired;
                        v2->part_up_streak = (dt_frames > 0u) ? dt_frames : 1u;
                    } else if (dt_frames > 0u) {
                        v2->part_up_streak += dt_frames;
                    }
                    if (v2->part_up_streak < 3u) {
                        entry->selected_part_cat = cur_cat;
                        st->part_stabilizations++;
                        v2->adaptive_part_hold++;
                        return 1;
                    }
                } else if (from_head_turn) {
                    v2->anat_lock_holds++;
                }
            }
            v2->anat_pose_lock &= (uint8_t)~16u;
        }
        pol_set_part_cat(st, desired);
        return 0;
    }

    v2->part_up_cat    = Z8_CAT_NONE;
    v2->part_up_streak = 0u;

    /* (B) Strict validity check on prev_part: NEVER hold expired, stale, occluded, or suppressed parts! */
    const z8_subject_part_t *prev_part = pol_get_part(db, pri_cand->grp, cur_cat);
    z8_rect16_t pr;
    int prev_ok = (prev_part != NULL &&
                   prev_part->expired_flag == 0u &&
                   prev_part->stale_flag == 0u &&
                   prev_part->occluded_flag == 0u &&
                   pol_part_get_rect_safe(prev_part, &pr));
    if (prev_ok && pol_is_eye_cat(cur_cat)) {
        if (pri_cand->suppress_eye != 0u || fast_pan || !pol_eye_inside_parent(db, pri_cand->grp, &pr)) {
            prev_ok = 0;
        }
    }

    /* Lateral switch (e.g. LEye <-> REye) */
    if (des_tier == cur_tier) {
        if (!prev_ok) { pol_set_part_cat(st, desired); return 0; }
        if (st->part_pending_cat != desired) {
            st->part_pending_cat = desired;
            st->part_lat_streak  = (dt_frames > 0u) ? dt_frames : 1u;
        } else if (dt_frames > 0u) {
            st->part_lat_streak += dt_frames;
        }
        uint32_t lat_req = fast_pan ? 1u : (in_motion ? 2u : 3u);
        if (st->part_lat_streak >= lat_req) { pol_set_part_cat(st, desired); return 0; }
        entry->selected_part_cat = cur_cat;
        st->part_stabilizations++;
        return 1;
    }

    /* (C) Downgrade (e.g. Eye -> Face):
     *     Instant 0-frame release if expired/stale/suppressed or panning;
     *     Hold live spatially-valid eyes across 3..7f blinks & mild spectacle glare dips! */
    if (!prev_ok) {
        v2->adaptive_part_fast++;
        pol_set_part_cat(st, desired);
        return 0;
    }

    uint32_t base_hold = st->part_downgrade_frames ? st->part_downgrade_frames : 4u;
    if (base_hold > 6u) base_hold = 6u;
    uint32_t hold_limit = base_hold;
    int fast_mode = 0, static_ext = 0;
    if (use_speed_adapt) {
        if (fast_pan || (gyro != Z8_GYRO_STATE_STATIC && spd_q12 >= 72) || spd_q12 >= 200) {
            hold_limit = 0u; fast_mode = 1;
        } else if (gyro == Z8_GYRO_STATE_SLOW || spd_q12 >= 96) {
            hold_limit = (base_hold > 2u) ? (base_hold >> 1) : 1u; fast_mode = 1;
        } else if (gyro == Z8_GYRO_STATE_STATIC && spd_q12 < 64) {
            int live_glare_ok = (prev_part->confidence_score == 0 || prev_part->confidence_score >= 280);
            uint32_t ext_cap = live_glare_ok ? 8u : 6u;
            hold_limit = (base_hold + 4u <= ext_cap) ? (base_hold + 4u) : ext_cap;
            static_ext = 1;
        }
    }

    if (dt_frames > 0u) st->part_down_streak += dt_frames;
    if (st->part_down_streak < hold_limit) {
        entry->selected_part_cat = cur_cat;
        st->part_stabilizations++;
        if (static_ext && st->part_down_streak >= base_hold) v2->adaptive_part_hold++;
        return 1;
    }
    if (fast_mode) v2->adaptive_part_fast++;
    pol_set_part_cat(st, desired);
    return 0;
}

static __attribute__((noinline)) uint8_t pol_l2t_sat_age(uint32_t cur_fid, uint32_t src_fid) {
    if ((!src_fid && cur_fid) || cur_fid < src_fid) return 255u;
    uint32_t d = cur_fid - src_fid;
    return (d > 255u) ? 255u : (uint8_t)d;
}

static void pol_copy_u32(void *dst, const void *src, uint32_t n) {
    uint32_t *d = (uint32_t *)dst;
    const uint32_t *s = (const uint32_t *)src;
    while (n--) *d++ = *s++;
}

static __attribute__((noinline)) void pol_l2t_pack_subj(
    z8_l2_trace_subj_t *out, const z8_subject_db_t *db,
    const z8_subject_group_t *grp, const z8_selection_entry_t *entry, uint32_t cur_fid
) {
    int32_t gid          = entry ? entry->group_id : grp->group_id;
    uint8_t stock_rank   = (uint8_t)(entry ? entry->selection_rank : grp->selection_rank);
    int32_t sel_part_cat = entry ? entry->selected_part_cat : grp->selected_part_cat;
    out->group_id = gid; out->part_cat = -1;
    out->sel_part_cat = ((uint32_t)(sel_part_cat + 1) <= Z8_NUM_CATEGORIES) ? (int8_t)sel_part_cat : -1;
    out->stock_rank = stock_rank;
    out->group_state = grp ? (uint8_t)grp->state : 0u;

    const z8_subject_part_t *p = NULL, *best_fb = NULL;
    int32_t chosen_cat = -1, fb_cat = -1;

    if (db && grp) {
        uint16_t mask = 0u;
        for (uint32_t k = 0u; k < Z8_NUM_CATEGORIES; ++k) {
            int32_t cat = (int32_t)k_part_pref_order[k];
            const z8_subject_part_t *cand = pol_get_part(db, grp, cat);
            if (!cand) continue;
            mask |= (uint16_t)(1u << cat);
            if (!best_fb || (best_fb->expired_flag && !cand->expired_flag)) { best_fb = cand; fb_cat = cat; }
        }
        out->part_mask = mask;
        p = pol_get_part(db, grp, sel_part_cat);
        if (p) { chosen_cat = sel_part_cat; }
        else if ((p = pol_get_part(db, grp, grp->selected_part_cat)) != NULL) { chosen_cat = grp->selected_part_cat; }
        else { p = best_fb; chosen_cat = fb_cat; }
    }

    if (p) {
        out->part_cat         = (int8_t)chosen_cat;
        out->confidence_score = (int16_t)pol_clamp32(p->confidence_score, -32768, 32767);
        out->pos_size_src     = (uint8_t)((p->pos_src_mode & 0x0Fu) | ((p->size_src_mode & 0x0Fu) << 4));
        out->detect_streak    = p->detect_streak;
        out->detect_state     = (uint8_t)p->detect_state;
        out->flags = (uint8_t)((p->expired_flag ? Z8_L2T_SFLAG_EXPIRED : 0u) |
                               (p->tracking_active ? Z8_L2T_SFLAG_TRACKING : 0u) |
                               (p->hold_active ? Z8_L2T_SFLAG_HOLD : 0u) |
                               (p->occluded_flag ? Z8_L2T_SFLAG_OCCLUDED : 0u) |
                               (p->stale_flag ? Z8_L2T_SFLAG_STALE : 0u) |
                               (p->suppress_eye ? Z8_L2T_SFLAG_SUPPRESS_EYE : 0u) |
                               ((grp && grp->all_parts_expired) ? Z8_L2T_SFLAG_ALL_PARTS_EXP : 0u) |
                               (p->trk_converged ? Z8_L2T_SFLAG_TRK_CONVERGED : 0u));
        out->yaw            = p->yaw_or_angle_05f;
        out->pitch          = p->pitch_or_angle_060;
        out->miss_count_sat = (p->miss_count >= 255u) ? 255u : (uint8_t)p->miss_count;
        pol_copy_u32(&out->det_cx,  &p->det_cx,  2u);
        out->trk_cx = p->trk_cx; out->trk_cy = p->trk_cy; out->trk_w = p->trk_w; out->trk_h = p->trk_h;
        pol_copy_u32(&out->pred_cx, &p->pred_cx, 2u);
        out->det_conf  = (uint16_t)p->det_conf;
        out->det_valid = p->det_valid;
        out->det_age   = pol_l2t_sat_age(cur_fid, p->det_frame_id);
        out->trk_age   = pol_l2t_sat_age(cur_fid, p->trk_frame_id);
        out->pred_age  = pol_l2t_sat_age(cur_fid, p->pred_frame_id);
        out->hit_count = p->hit_count;
        out->part_uid  = p->part_uid;
    } else if (entry) {
        out->part_cat = ((uint32_t)(entry->input_cat + 1) <= Z8_NUM_CATEGORIES) ? (int8_t)entry->input_cat : -1;
        if (entry->rect_w > 0 && entry->rect_h > 0) {
            out->det_cx = (int16_t)(entry->rect_x + (entry->rect_w >> 1));
            out->det_cy = (int16_t)(entry->rect_y + (entry->rect_h >> 1));
            out->det_w  = entry->rect_w; out->det_h = entry->rect_h;
        }
        out->det_age = 255u; out->trk_age = 255u; out->pred_age = 255u;
    }
}

static int pol_seen_add(int32_t *seen, uint32_t *n, int32_t gid) {
    if (*n >= Z8_L2_TRACE_MAX_SUBJ) return 0;
    for (uint32_t s = 0u; s < *n; ++s) if (seen[s] == gid) return 0;
    seen[(*n)++] = gid;
    return 1;
}

static __attribute__((noinline)) int32_t pol_l2t_begin_frame(
    z8_l2_ring_trace_t *tr, const z8_commit_ctx_t *ctx
) {
    if (!tr || !ctx) return -1;
    const z8_subject_db_t *db = pol_valid_dram_ptr(ctx->db) ? ctx->db : NULL;
    const z8_selection_list_t *sl = pol_valid_dram_ptr(ctx->selection_list) ? ctx->selection_list : NULL;
    uint32_t fid = (ctx->frame_id != 0u) ? ctx->frame_id : (db ? db->frame_id : 0u);
    uint32_t prev_cb = tr->hdr.total_callbacks;
    tr->hdr.total_callbacks = prev_cb + 1u;
    if (prev_cb > 0u && fid == tr->hdr.last_frame_id) { tr->hdr.dup_frame_skips++; return -1; }
    tr->hdr.last_frame_id = fid;

    int32_t sl_cnt = sl ? pol_clamp32(sl->count, 0, (int32_t)Z8_MAX_SELECTION_ENTRIES) : 0;
    if (tr->hdr.state == (uint32_t)Z8_L2T_STATE_ARMED_WAIT) {
        int has_live = (db && db->group_count > 0u) ? 1 : 0;
        if (!has_live && sl) {
            for (int32_t i = 0; i < sl_cnt; ++i) {
                if (sl->entries[i].action_mode != 0u && sl->entries[i].group_id >= 0) { has_live = 1; break; }
            }
        }
        if (!has_live) { tr->hdr.wait_skips++; return -1; }
        tr->hdr.state = (uint32_t)Z8_L2T_STATE_RECORDING;
    }
    uint32_t stride = (uint32_t)pol_clamp32((int32_t)tr->hdr.stride, 1, 8);
    if (stride > 1u && ((tr->hdr.frames_written + tr->hdr.stride_skips) % stride)) {
        tr->hdr.stride_skips++; return -1;
    }
    uint32_t cap = (tr->hdr.max_frames - 1u < Z8_L2_TRACE_MAX_FRAMES) ? tr->hdr.max_frames : Z8_L2_TRACE_MAX_FRAMES;

    uint32_t slot = (tr->hdr.write_idx < cap) ? tr->hdr.write_idx : 0u;
    z8_l2_trace_frame_t *fr = &tr->frames[slot];
    pol_zero_words(fr, (uint32_t)(sizeof(z8_l2_trace_frame_t) / 4u));

    uint64_t now_us = pol_now_us();
    if (!tr->hdr.frames_written) { tr->hdr.start_ts_us = now_us; tr->hdr.first_frame_id = fid; }
    tr->hdr.end_ts_us = now_us;
    uint64_t rel_us = (now_us >= tr->hdr.start_ts_us) ? (now_us - tr->hdr.start_ts_us) : 0ULL;

    int32_t fw_px = 384, fh_px = 256;
    pol_read_frame_dims(&fw_px, &fh_px);
    tr->hdr.cv_w = (int16_t)fw_px; tr->hdr.cv_h = (int16_t)fh_px;

    fr->frame_id      = fid;
    fr->ts_rel_us     = (uint32_t)rel_us;
    fr->gyro_state    = pol_read_gyro_state();
    fr->manual_packed = ((pol_read_switch_cmd() & 0xFFu) << 16) |
                        ((pol_read_manual_override() & 0xFFu) << 8) | (uint32_t)pol_read_manual_active();
    if (db) {
        for (uint32_t d = 0u; d < 5u; ++d) fr->detector_flags[d] = db->detector_flags[d];
        fr->db_group_count = (db->group_count > 255u) ? 255u : (uint8_t)db->group_count;
    }
    fr->sl_count = (uint8_t)sl_cnt;
    fr->stock_pri_gid = -1; fr->final_pri_gid = -1;
    fr->stock_pri_part = -1; fr->final_pri_part = -1;
    fr->cv_h_div2 = (uint8_t)(fh_px >> 1);
    fr->pol_flags = (uint8_t)((pol_read_core1_running() ? Z8_L2T_PFLAG_CORE1_RUNNING : 0u) |
                              (pol_read_core2_running() ? Z8_L2T_PFLAG_CORE2_RUNNING : 0u));

    for (uint32_t k = 0u; k < Z8_L2_TRACE_MAX_SUBJ; ++k) {
        fr->subj[k].group_id = -1; fr->subj[k].part_cat = -1; fr->subj[k].sel_part_cat = -1;
    }

    int32_t seen_gids[Z8_L2_TRACE_MAX_SUBJ];
    uint32_t n_subj = 0u;
    if (sl) {
        for (int32_t wr = (int32_t)Z8_RANK_PRIMARY; wr >= 0; --wr) {
            for (int32_t i = 0; i < sl_cnt; ++i) {
                const z8_selection_entry_t *e = &sl->entries[i];
                if (e->action_mode == 0u || e->group_id < 0 || (int32_t)e->selection_rank != wr) continue;
                if (wr == (int32_t)Z8_RANK_PRIMARY && fr->stock_pri_gid < 0) {
                    fr->stock_pri_gid  = (int16_t)e->group_id;
                    fr->stock_pri_part = (e->selected_part_cat >= -1 && e->selected_part_cat < (int32_t)Z8_NUM_CATEGORIES)
                                         ? (int8_t)e->selected_part_cat : -1;
                }
                if (!pol_seen_add(seen_gids, &n_subj, e->group_id)) continue;
                pol_l2t_pack_subj(&fr->subj[n_subj - 1u], db, pol_find_group(db, e->group_id), e, fid);
            }
        }
    }
    if (db && n_subj < Z8_L2_TRACE_MAX_SUBJ) {
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS && n_subj < Z8_L2_TRACE_MAX_SUBJ; ++g) {
            const z8_subject_group_t *grp = &db->groups[g];
            if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->group_id < 0) continue;
            if (!pol_seen_add(seen_gids, &n_subj, grp->group_id)) continue;
            pol_l2t_pack_subj(&fr->subj[n_subj - 1u], db, grp, NULL, fid);
        }
    }
    fr->subj_count = (uint8_t)n_subj;
    return (int32_t)slot;
}

static __attribute__((noinline)) void pol_l2t_end_frame(
    z8_l2_ring_trace_t *tr, const z8_commit_ctx_t *ctx, int32_t slot, uint8_t pol_out_flags
) {
    if (!tr || slot < 0 || slot >= (int32_t)Z8_L2_TRACE_MAX_FRAMES) return;
    z8_l2_trace_frame_t *fr = &tr->frames[(uint32_t)slot];
    int16_t f_gid = -1; int8_t f_part = -1;
    if (ctx && pol_valid_dram_ptr(ctx->selection_list)) {
        const z8_selection_list_t *sl = ctx->selection_list;
        int32_t n = pol_clamp32(sl->count, 0, (int32_t)Z8_MAX_SELECTION_ENTRIES);
        for (int32_t i = 0; i < n; ++i) {
            const z8_selection_entry_t *e = &sl->entries[i];
            if (e->action_mode != 0u && e->group_id >= 0 && e->selection_rank == Z8_RANK_PRIMARY) {
                f_gid = (int16_t)e->group_id;
                f_part = (e->selected_part_cat >= -1 && e->selected_part_cat < (int32_t)Z8_NUM_CATEGORIES)
                         ? (int8_t)e->selected_part_cat : -1;
                break;
            }
        }
    }
    fr->final_pri_gid = f_gid; fr->final_pri_part = f_part; fr->pol_flags |= pol_out_flags;
    uint32_t cap = tr->hdr.max_frames;
    if (cap == 0u || cap > Z8_L2_TRACE_MAX_FRAMES) cap = Z8_L2_TRACE_MAX_FRAMES;
    tr->hdr.last_written_slot = (uint32_t)slot;
    tr->hdr.write_idx = ((uint32_t)slot + 1u >= cap) ? 0u : ((uint32_t)slot + 1u);
    uint32_t nw = tr->hdr.frames_written + 1u;
    tr->hdr.frames_written = nw;
    pol_dmb_ishst();
    if (tr->hdr.mode == (uint32_t)Z8_L2T_MODE_ONESHOT_FREEZE && nw >= cap) {
        __atomic_store_n(&tr->hdr.state, (uint32_t)Z8_L2T_STATE_DONE, __ATOMIC_RELEASE);
        __atomic_store_n(&tr->hdr.armed, 0u, __ATOMIC_RELEASE);
    }
}

/* ============================================================================
 * 6. Hook Site A1 (0x40FEAEC0) Pre-Commit Core (r111 Champion)
 * ============================================================================ */

static uint8_t pol_on_commit_core(z8_subject_policy_state_t *st, z8_commit_ctx_t *ctx) {
    if (!pol_nf_allowed(st)) {
        st->bypass_disabled++;
        st->coast_active = 0u;
        return 0u;
    }
    volatile const z8_faceprio_state_t *en_fp = pol_fp_state();
    if (en_fp && en_fp->magic == Z8_FACEPRIO_STATE_MAGIC &&
        en_fp->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG]) {
        pol_reset_tracking_state(st);
        return 0u;
    }
    if (st->enabled == 0u || st->feature_mask == 0u) {
        st->bypass_disabled++;
        st->coast_active = 0u;
        return 0u;
    }
    if (!ctx || !ctx->selection_list) {
        st->bypass_empty++;
        return Z8_L2T_PFLAG_POL_ENABLED;
    }
    z8_selection_list_t *sl = ctx->selection_list;
    int32_t n_entries = sl->count;
    if (n_entries < 0 || n_entries > (int32_t)Z8_MAX_SELECTION_ENTRIES) {
        st->bypass_empty++;
        return Z8_L2T_PFLAG_POL_ENABLED;
    }

    int32_t vip_gid = -1;
    if ((st->flags & Z8_POL_FLAG_RESPECT_VIP) != 0u) {
        volatile const z8_faceprio_state_t *fp = pol_fp_state();
        if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC &&
            fp->mode == Z8_FP_MODE_REID && fp->hyst_active_gid >= 0) {
            vip_gid = fp->hyst_active_gid;
        }
    }

    volatile const Z8AfB1State *b1_ro = pol_afb1_state(st);
    int af_unfocused = (b1_ro && b1_ro->magic == Z8_AF_B1_MAGIC && b1_ro->last_af_in_focus == 0u) ? 1 : 0;

    uint32_t feat = st->feature_mask;
    int use_real_af = ((feat & Z8_POL_V2_FEAT_USER_AF_CTR) != 0u);
    uint32_t setdb_area = pol_read_photo_af_area_setdb();
    const int custom = z8_setdb_af_area_is_custom(setdb_area);
    int strict_user_box = custom || (use_real_af && z8_setdb_af_area_is_bounded(setdb_area));
    int32_t af_cx_q12 = 2048, af_cy_q12 = 2048, af_w_q12 = 0, af_h_q12 = 0;
    pol_read_user_af_rect_q12(use_real_af, setdb_area, &af_cx_q12, &af_cy_q12, &af_w_q12, &af_h_q12);
    int has_bounded_af = strict_user_box
                         ? (custom || (af_w_q12 > 0 && af_h_q12 > 0))
                         : ((use_real_af &&
                             ((af_w_q12 > 0 && af_w_q12 <= 1250 && af_h_q12 > 0 && af_h_q12 <= 1250) ||
                              pol_oct_dist(af_cx_q12 - 2048, af_cy_q12 - 2048) >= 240)) ? 1 : 0);

    z8_pol_v2_ext_t *v2_pre = pol_v2_ext(st);
    int active_db_ok = ((!af_unfocused || !has_bounded_af) &&
                        st->active_gid >= 0 && st->active_seen_frames >= 2u &&
                        (v2_pre->vip_kin_armed != 0u ||
                         (st->track_last_dist_q12 <= 1050 &&
                          (v2_pre->active_depth_bin < 0 || v2_pre->active_depth_bin < 16))));
    int can_recover_db = (ctx->db != NULL && ctx->db->group_count > 0u &&
                          (vip_gid >= 0 || active_db_ok));
    if (custom && n_entries == 0) {
        pol_reset_tracking_state(st);
        st->bypass_empty++;
        return Z8_L2T_PFLAG_POL_ENABLED;
    }
    if (n_entries == 0 && !can_recover_db && st->coast_active == 0u && st->active_gid < 0) {
        st->bypass_empty++;
        return Z8_L2T_PFLAG_POL_ENABLED;
    }

    /* 100% Instant Manual L/R Multi-Selector Yield */
    uint8_t  man_active = pol_read_manual_active();
    uint32_t man_ovr    = pol_read_manual_override();
    uint32_t man_reason = pol_read_manual_reason();
    uint32_t sw_cmd     = pol_read_switch_cmd();
    st->last_manual_flags = (int32_t)(((man_reason & 0xFFu) << 24) | ((sw_cmd & 0xFFu) << 16) |
                                      ((man_ovr & 0xFFu) << 8) | (uint32_t)man_active);

    if ((st->flags & Z8_POL_FLAG_RESPECT_MANUAL) != 0u &&
        (man_active != 0u || (man_ovr == 2u && man_reason == 2u) || (sw_cmd < 16u && (((1u << sw_cmd) & 0x24Cu) != 0u)))) {
        pol_reset_tracking_state(st);
        st->last_frame_id = ctx->frame_id;
        st->bypass_manual++;
        return (uint8_t)(Z8_L2T_PFLAG_POL_ENABLED | Z8_L2T_PFLAG_MANUAL_BYPASS);
    }

    /* Exact frame_id deduplication & hard scene-cut / session-restart guard */
    uint32_t dt_frames = 1u;
    if (st->last_frame_id != 0u && ctx->frame_id != 0u) {
        if (ctx->frame_id == st->last_frame_id) {
            dt_frames = 0u;
        } else if (ctx->frame_id > st->last_frame_id) {
            uint32_t diff = ctx->frame_id - st->last_frame_id;
            if (diff > 60u) {
                pol_reset_tracking_state(st);
                dt_frames = 1u;
            } else {
                dt_frames = (diff <= 4u) ? diff : 4u;
            }
        } else {
            pol_reset_tracking_state(st);
            dt_frames = 1u;
        }
    }
    st->last_frame_id = ctx->frame_id;

    /* Real-Z8 Silicon Subject Detection Menu Switch Flush (bare-metal menu reg + db->detector_flags[0..4]):
     * Distinguishes Auto-mode detector time-multiplexing (1..2f interleave) from genuine
     * menu mode transitions (People <-> Birds <-> Animal <-> Vehicle <-> Auto <-> Off). */
#if !defined(Z8_SUBJ_POLICY_HOST_TEST) && !defined(Z8_SUBJ_POL_HOST_TEST)
    {
        z8_pol_v2_ext_t *v2_bm = pol_v2_ext(st);
        uint32_t pv  = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
        uintptr_t mva = (pv != 0u) ? (uintptr_t)Z8_DRAM_VIDEO_SUBJ_DETECT_VA
                                   : (uintptr_t)Z8_DRAM_PHOTO_SUBJ_DETECT_VA;
        uint32_t md  = *(const volatile uint32_t *)mva & 0x0Fu;
        uint32_t sen = (*(const volatile uint8_t *)(uintptr_t)Z8_DRAM_SS_SUBJ_DET_ENABLE != 0u) ? 0x10u : 0u;
        uint8_t cur_bm = (uint8_t)(0x80u | sen | md);
        if ((v2_bm->bm_menu_cache & 0x80u) != 0u && v2_bm->bm_menu_cache != cur_bm) {
            v2_bm->bm_menu_cache = cur_bm;
            v2_bm->reserved[0] &= ~POL_R0_DF_PERSIST;
            pol_reset_tracking_state(st);
        } else {
            v2_bm->bm_menu_cache = cur_bm;
        }
    }
#endif
    if (ctx->db != NULL && dt_frames > 0u) {
        uint32_t cur_df = 0u;
        for (uint32_t d = 0u; d < 5u; ++d) {
            if (ctx->db->detector_flags[d] != 0u) cur_df |= (1u << d);
        }
        if (cur_df != 0u) {
            z8_pol_v2_ext_t *v2_df = pol_v2_ext(st);
            uint32_t r0       = v2_df->reserved[0];
            uint32_t df_mode  = (r0 >> 5)  & 0x1Fu;
            uint32_t df_pend  = (r0 >> 10) & 0x1Fu;
            uint32_t df_chg   = (r0 >> 15) & 0x07u;
            int      do_flush = 0;

            if (df_mode == 0u) {
                df_mode = cur_df;
                df_pend = 0u;
                df_chg  = 0u;
            } else if ((cur_df & df_mode) != 0u) {
                if (df_chg > 0u && df_chg <= 2u && df_pend != 0u) {
                    /* Returned to prior detector within <=2 frames: Auto time-multiplexing! */
                    df_mode |= df_pend;
                }
                df_pend = 0u;
                df_chg  = 0u;
            } else {
                /* Disjoint detector bank fired! Immediate flush if Bird/Animal bank (0x12) activates
                 * while tracking a non-Animal subject, or once sustained >= 4 detector frames. */
                df_pend |= cur_df;
                if (df_chg < 7u) df_chg++;
                int instant_menu_cut = (((cur_df & 0x12u) != 0u && (df_mode & 0x12u) == 0u &&
                                         st->active_gid >= 0 && st->active_family != (uint32_t)Z8_POL_FAM_ANIMAL) ||
                                        ((df_mode & 0x12u) != 0u && (cur_df & 0x12u) == 0u &&
                                         st->active_gid >= 0 && st->active_family == (uint32_t)Z8_POL_FAM_ANIMAL &&
                                         df_chg >= 2u));
                if (instant_menu_cut || df_chg >= 4u) {
                    df_mode  = cur_df;
                    df_pend  = 0u;
                    df_chg   = 0u;
                    do_flush = 1;
                }
            }
            v2_df->reserved[0] = (r0 & ~POL_R0_DF_PERSIST) |
                                 ((df_mode & 0x1Fu) << 5) |
                                 ((df_pend & 0x1Fu) << 10) |
                                 ((df_chg  & 0x07u) << 15);
            if (do_flush) {
                pol_reset_tracking_state(st);
            }
        }
    }

    int32_t frame_w = 384, frame_h = 256;
    pol_read_frame_dims(&frame_w, &frame_h);

    z8_pol_v2_ext_t *v2 = pol_v2_ext(st);
    int use_depth = ((feat & Z8_POL_V2_FEAT_DEPTH_PENALTY) != 0u);
    v2->af_center_cx_q12 = af_cx_q12;
    v2->af_center_cy_q12 = af_cy_q12;

    const z8_pdaf_depth_grid_t *grid = use_depth ? pol_depth_grid() : NULL;
    uint32_t depth_jump_bins = v2->depth_jump_bins ? v2->depth_jump_bins : Z8_POL_V2_DEF_DEPTH_JUMP_BINS;
    pol_frame_ctx_t fc = { ctx->db, grid, frame_w, frame_h, af_cx_q12, af_cy_q12, af_w_q12, af_h_q12, has_bounded_af };

#if defined(__aarch64__) && !defined(Z8_SUBJ_POLICY_HOST_TEST) && !defined(Z8_SUBJ_POL_HOST_TEST) && !defined(Z8_AF_B1_HOST_TEST)
    /* Relocate candidate array from CvAlgorithmService EL1 stack into boot-cleared DRAM reserve */
    pol_cand_t *cands = (pol_cand_t *)(uintptr_t)Z8_POL_CANDS_VA;
    const int allow_synth_sl = 0; /* Real-silicon 0x40FF8174 rejects zeroed _reserved10; Hook A0 cmd=6 handles DB->SL */
#else
    pol_cand_t cands_stack[Z8_MAX_SELECTION_ENTRIES];
    pol_cand_t *cands = cands_stack;
#if defined(Z8_SUBJ_POLICY_HOST_TEST) && !defined(Z8_SILICON_EXACT_REPLAY)
    const int allow_synth_sl = 1;
#else
    const int allow_synth_sl = 0;
#endif
#endif
    const uint32_t cur_area_mode = pol_read_af_area_mode();
    const int is_auto_area_af = (setdb_area == Z8_SETDB_AF_AREA_AUTO) ? 1
        : (strict_user_box ? 0
           : (!has_bounded_af &&
              (cur_area_mode == 0u ||
               (cur_area_mode == 3u && man_ovr == 1u && (sw_cmd == Z8_SW_CMD_TOUCH_OR_AREA || (sw_cmd == Z8_SW_CMD_AF_POINT && man_reason == 2u))))));

    /* Recover active VIP or established foreground subject from SubjectDb when Stock's top-3 cap omits it */
    int32_t want_db_gid = (vip_gid >= 0) ? vip_gid : (active_db_ok ? st->active_gid : -1);
    if (!custom && allow_synth_sl && want_db_gid >= 0 && ctx->db != NULL) {
        int present_in_sl = 0;
        for (int32_t i = 0; i < n_entries; ++i) {
            if (sl->entries[i].action_mode != 0u && sl->entries[i].group_id == want_db_gid) {
                present_in_sl = 1;
                break;
            }
        }
        if (!present_in_sl) {
            int32_t inj_sl = pol_inject_db_group_to_sl(sl, &fc, want_db_gid);
            if (inj_sl >= 0) n_entries = sl->count;
        }
    }

    int32_t n_cands = 0, old_pri_sl = -1, sec_cnt = 0, stock_pri_ci = -1, vip_ci = -1;

    for (int32_t i = 0; i < n_entries; ++i) {
        const z8_selection_entry_t *e = &sl->entries[i];
        if (e->selection_rank == Z8_RANK_PRIMARY) old_pri_sl = i;
        else if (e->selection_rank == Z8_RANK_SECONDARY) sec_cnt++;
        if (e->action_mode == 0u || e->group_id < 0) continue;

        int32_t dup_ci = -1;
        for (int32_t k = 0; k < n_cands; ++k) {
            if (cands[k].gid == e->group_id) { dup_ci = k; break; }
        }
        if (dup_ci >= 0 && e->selection_rank <= cands[dup_ci].stock_rank) continue;
        int32_t ti = (dup_ci >= 0) ? dup_ci : n_cands++;
        pol_extract_cand(&fc, e, i, &cands[ti]);
        if (e->selection_rank == Z8_RANK_PRIMARY) stock_pri_ci = ti;
        if (vip_gid >= 0 && e->group_id == vip_gid) vip_ci = ti;
    }

    int32_t b1_ver_pb = -1;
    {
        volatile Z8AfB1State *vb1 = pol_afb1_state(st);
        if (vb1 && vb1->magic == Z8_AF_B1_MAGIC && st->active_gid >= 0 && vb1->bias_gid == st->active_gid) {
            uint32_t r6 = vb1->reserved[6];
            uint32_t sq4_p1 = (r6 >> 8) & 0xFFFFu;
            uint32_t vstk_b = (r6 >> 24) & 0xFFu;
            if (vstk_b >= 3u && sq4_p1 > 0u && sq4_p1 <= 480u) {
                b1_ver_pb = (int32_t)(((sq4_p1 - 1u) + 8u) >> 4);
            }
        }
    }

    st->last_orig_primary_gid = (old_pri_sl >= 0) ? sl->entries[old_pri_sl].group_id : -1;
    if (custom && (stock_pri_ci < 0 || cands[stock_pri_ci].all_expired ||
                   cands[stock_pri_ci].family == Z8_POL_FAM_OTHER)) {
        /* A candidate alone does not prove that it is in the custom area. */
        pol_reset_tracking_state(st);
        return Z8_L2T_PFLAG_POL_ENABLED;
    }
    if (n_cands == 0) {
        int occl_empty_ok = (!has_bounded_af) && ((v2->reserved[0] & POL_R0_OCCL_FG_BIT) != 0u);
        int32_t ref_empty_db = v2->active_depth_bin;
        if (st->active_family == (uint32_t)Z8_POL_FAM_ANIMAL &&
            b1_ver_pb >= 0 && b1_ver_pb < 30 && ref_empty_db >= b1_ver_pb + 4) {
            ref_empty_db = b1_ver_pb;
        }
        if (!occl_empty_ok && use_depth && grid != NULL &&
            ref_empty_db >= 0 && st->track_valid != 0u && !has_bounded_af) {
            int32_t g_ae = pol_sample_cand_depth_bin(grid, (int32_t)v2->kin_anchor_cx_q12,
                                                     (int32_t)v2->kin_anchor_cy_q12, 180, 220);
            if (g_ae >= 0 && (ref_empty_db - g_ae) >= (int32_t)depth_jump_bins) {
                v2->reserved[0] |= POL_R0_OCCL_FG_BIT;
                occl_empty_ok = 1;
            }
        }
        int can_coast_empty = ((!af_unfocused || occl_empty_ok) &&
                               ((feat & Z8_POL_FEAT_COAST_REACQ) != 0u) &&
                               st->active_gid >= 0 &&
                               st->track_valid != 0u &&
                               st->active_seen_frames >= 3u);
        if (!can_coast_empty) {
            if (st->coast_active != 0u || st->active_gid >= 0) {
                pol_reset_tracking_state(st);
            }
            st->bypass_empty++;
            return Z8_L2T_PFLAG_POL_ENABLED;
        }
        uint32_t empty_cmax = st->coast_max_frames ? st->coast_max_frames : 24u;
        if ((v2->reserved[0] & POL_R0_OCCL_FG_BIT) != 0u) {
            if (st->active_family != (uint32_t)Z8_POL_FAM_ANIMAL && empty_cmax < 42u) {
                empty_cmax = 42u;
            }
        } else if (empty_cmax > 4u) {
            /* r123: Person vanished into empty air without a foreground PDAF occluder —
             * bridge 1..4f flicker (~133 ms @ 30 Hz) then release cleanly (no ghost box linger!). */
            empty_cmax = 4u;
        }
        if (st->coast_frames + dt_frames > empty_cmax) {
            pol_reset_tracking_state(st);
            st->bypass_empty++;
            return Z8_L2T_PFLAG_POL_ENABLED;
        }
    }

    /* Real-Z8 Silicon GYRO Polarity: 3=STATIC, 2=SLOW (+shift), 1=PAN, 0=OFF */
    uint32_t gyro = pol_read_gyro_state();
    int32_t pan_thresh = (int32_t)(st->pan_shift_thresh_q12 ? st->pan_shift_thresh_q12 : Z8_POL_DEF_PAN_SHIFT_Q12);
    int pan_detected = (gyro == Z8_GYRO_STATE_PAN) ? 1 : 0;

    if (!pan_detected && gyro == Z8_GYRO_STATE_SLOW && st->prev_sample_count > 0u && dt_frames > 0u) {
        int32_t sum_dx = 0, sum_dy = 0, sum_abs = 0, matched = 0;
        uint32_t n_prev = st->prev_sample_count;
        if (n_prev > Z8_POL_MAX_MOTION_SAMPLES) n_prev = Z8_POL_MAX_MOTION_SAMPLES;
        for (uint32_t p = 0u; p < n_prev; ++p) {
            int32_t pgid = st->prev_samples[p].gid;
            if (pgid < 0) continue;
            for (int32_t k = 0; k < n_cands; ++k) {
                if (cands[k].gid == pgid && cands[k].all_expired == 0u) {
                    int32_t dx = cands[k].cx_q12 - (int32_t)st->prev_samples[p].cx_q12;
                    int32_t dy = cands[k].cy_q12 - (int32_t)st->prev_samples[p].cy_q12;
                    sum_dx += dx; sum_dy += dy; sum_abs += pol_abs32(dx) + pol_abs32(dy);
                    matched++; break;
                }
            }
        }
        if (matched >= 2) {
            int32_t net_shift = pol_abs32(sum_dx) + pol_abs32(sum_dy);
            if (net_shift * 4 >= sum_abs * 3 && net_shift >= matched * pan_thresh) pan_detected = 1;
        } else if (matched == 1 && (pol_abs32(sum_dx) + pol_abs32(sum_dy)) >= (pan_thresh * 2)) {
            pan_detected = 1;
        }
    } else if (dt_frames == 0u && st->pan_active != 0u) {
        pan_detected = 1;
    }
    st->pan_active = (uint32_t)pan_detected;

    if (dt_frames > 0u) {
        if (st->prev_sample_count > 0u) {
            uint32_t np = st->prev_sample_count;
            if (np > Z8_POL_MAX_MOTION_SAMPLES) np = Z8_POL_MAX_MOTION_SAMPLES;
            for (int32_t k = 0; k < n_cands; ++k) {
                if (cands[k].all_expired != 0u) continue;
                for (uint32_t p = 0u; p < np; ++p) {
                    if (st->prev_samples[p].gid == cands[k].gid) {
                        int32_t pcx = (int32_t)st->prev_samples[p].cx_q12;
                        int32_t pcy = (int32_t)st->prev_samples[p].cy_q12;
                        cands[k].has_prev      = 1u;
                        cands[k].prev_dist_q12 = (int16_t)pol_clamp32(
                            pol_oct_dist(pcx - af_cx_q12, pcy - af_cy_q12), 0, 32000);
                        cands[k].cand_dx_q12   = (int16_t)pol_clamp32(cands[k].cx_q12 - pcx, -4096, 4096);
                        break;
                    }
                }
            }
        }
        uint32_t nsamp = 0u;
        for (int32_t k = 0; k < n_cands && nsamp < Z8_POL_MAX_MOTION_SAMPLES; ++k) {
            if (cands[k].all_expired == 0u) {
                st->prev_samples[nsamp].gid    = cands[k].gid;
                st->prev_samples[nsamp].cx_q12 = (int16_t)cands[k].cx_q12;
                st->prev_samples[nsamp].cy_q12 = (int16_t)cands[k].cy_q12;
                nsamp++;
            }
        }
        st->prev_sample_count = nsamp;
    }

    /* Real-Z8 Silicon GID-Recycle Guard + dz/dt-Guarded Q4 Depth Trajectory:
     * If Expeed 7 recycles active_gid across a hard scene cut or detector switch (incompatible
     * category family OR impossible 1-2 frame spatial teleport > max(3*max(w,h), 115) CV px),
     * immediately invalidate active_gid & coast state before scoring! */
    int32_t active_ci = -1;
    for (int32_t k = 0; k < n_cands; ++k) {
        if (cands[k].gid == st->active_gid) {
            if (cands[k].all_expired == 0u && st->track_valid != 0u) {
                int fam_mismatch = (st->active_family != (uint32_t)Z8_POL_FAM_OTHER &&
                                    cands[k].family != (uint32_t)Z8_POL_FAM_OTHER &&
                                    cands[k].family != st->active_family);
                int teleported = 0;
                if (st->coast_frames <= 2u && frame_w > 0 && frame_h > 0) {
                    int32_t last_cx_q12 = st->track_cx_q8 >> 8;
                    int32_t last_cy_q12 = st->track_cy_q8 >> 8;
                    int32_t dx_px = (pol_abs32(cands[k].cx_q12 - last_cx_q12) * frame_w) >> 12;
                    int32_t dy_px = (pol_abs32(cands[k].cy_q12 - last_cy_q12) * frame_h) >> 12;
                    int32_t lw_px = (st->track_w_q12 * frame_w) >> 12;
                    int32_t lh_px = (st->track_h_q12 * frame_h) >> 12;
                    int32_t mwh   = (lw_px >= lh_px) ? lw_px : lh_px;
                    int32_t lim   = mwh * 3;
                    if (lim < 115) lim = 115;
                    if ((dx_px + dy_px) > lim) teleported = 1;
                }
                if (fam_mismatch || teleported) {
                    pol_reset_tracking_state(st);
                    break;
                }
            }
            active_ci = k;
            if (cands[k].all_expired == 0u && cands[k].depth_bin >= 0) {
                int32_t eff_db = (int32_t)cands[k].depth_bin;
                /* Guard fast-moving Animal track against lagged CV boxes sampling far background wall */
                if (cands[k].family == (uint32_t)Z8_POL_FAM_ANIMAL &&
                    b1_ver_pb >= 0 && b1_ver_pb < 30 && eff_db >= b1_ver_pb + 4) {
                    eff_db = b1_ver_pb;
                }
                int32_t db_q4 = eff_db << 4;
                if (v2->active_depth_q4 < 0 || v2->depth_valid_streak == 0u) {
                    v2->active_depth_q4    = db_q4;
                    v2->active_vz_q4       = 0;
                    v2->depth_spike_streak = 0u;
                } else if (dt_frames > 0u) {
                    int32_t dz_q4   = (int32_t)v2->active_vz_q4;
                    int32_t pred_q4 = pol_clamp32(v2->active_depth_q4 + dz_q4 * (int32_t)dt_frames, 0, 29 << 4);
                    int32_t err_q4  = db_q4 - pred_q4;
                    /* Bilateral dz/dt Step-Jump Guard:
                     * Protects multi-subject tracks against pre-occlusion depth pull when a closer
                     * occluder grazes the ROI edge (only bypassed inside bounded defocus-recovery zones
                     * or erratic wildlife where rapid Z-steps must re-anchor immediately). */
                    if ((!af_unfocused || !has_bounded_af) &&
                        cands[k].family != (uint32_t)Z8_POL_FAM_ANIMAL &&
                        v2->depth_valid_streak >= 4u && pol_abs32(err_q4) >= 40) {
                        uint32_t nspk = (uint32_t)v2->depth_spike_streak + dt_frames;
                        if (nspk >= 8u) {
                            v2->active_depth_q4    = db_q4;
                            v2->active_vz_q4       = 0;
                            v2->depth_spike_streak = 0u;
                        } else {
                            v2->active_depth_q4    = pred_q4;
                            v2->depth_spike_streak = (uint8_t)(nspk > 255u ? 255u : nspk);
                        }
                    } else {
                        int32_t step_dz = pol_clamp32((db_q4 - v2->active_depth_q4) / (int32_t)dt_frames, -6, 6);
                        dz_q4 = (dz_q4 * 3 + step_dz) / 4;
                        v2->active_vz_q4       = (int16_t)dz_q4;
                        v2->depth_spike_streak = 0u;
                        v2->active_depth_q4    = (pred_q4 * 3 + db_q4 + 2) >> 2;
                    }
                }
                v2->active_depth_bin = (v2->active_depth_q4 + 8) >> 4;
                if (dt_frames > 0u && v2->depth_valid_streak < 1000u) v2->depth_valid_streak += dt_frames;
            }
            break;
        }
    }

    /* VIP precedence and the user's selected AF region take priority. */
    uint32_t style_mask = (b1_ro && b1_ro->magic == Z8_AF_B1_MAGIC &&
        vip_gid < 0 && !v2->vip_kin_armed && !has_bounded_af) ? b1_ro->feature_mask : 0u;
    int depth_style = (style_mask & (1u << 30)) && (style_mask & Z8_B1_FEAT_DEPTH_SHRINK);
    int motion_style = (style_mask >> 31) != 0u;
    int use_p1 = ((feat & Z8_POL_FEAT_STICKY) != 0u);
    int use_p2 = ((feat & Z8_POL_FEAT_COAST_REACQ) != 0u);
    int use_p3 = ((feat & Z8_POL_FEAT_CAT_PROFILE) != 0u);
    int use_p4 = ((feat & Z8_POL_FEAT_PART_STAB) != 0u);
    uint32_t active_prof = use_p3 ? st->profile : (uint32_t)Z8_POL_PROFILE_STOCK;
#if !defined(Z8_SUBJ_POLICY_HOST_TEST) && !defined(Z8_SUBJ_POL_HOST_TEST)
    if (use_p3 && active_prof != (uint32_t)Z8_POL_PROFILE_FOREGROUND && (v2->bm_menu_cache & 0x80u) != 0u) {
        uint32_t bm_en = (v2->bm_menu_cache & 0x10u);
        uint32_t bm_md = (v2->bm_menu_cache & 0x0Fu);
        if (bm_en == 0u || bm_md == 0u)              active_prof = (uint32_t)Z8_POL_PROFILE_STOCK;
        else if (bm_md == 2u)                        active_prof = (uint32_t)Z8_POL_PROFILE_PEOPLE;
        else if (bm_md == 3u || bm_md == 5u)         active_prof = (uint32_t)Z8_POL_PROFILE_BIRD_ANIMAL;
        else if (bm_md == 4u || bm_md == 6u)         active_prof = (uint32_t)Z8_POL_PROFILE_VEHICLE;
    }
#endif
    int active_is_live = (active_ci >= 0 && cands[active_ci].all_expired == 0u);

    /* Separate genuine camera reframe pan from smooth follow-panning AND Nikon Z8's
     * stationary/AF-ON gyro==1 false-PAN reading:
     *   - Only allow bird whip-pan bypass when the locked bird is actually leaving center
     *     (or already absent), so multi-bird scenes keep full stickiness when steady! */
    int is_animal_whip = 0;
    int pan_reframe = pan_detected;
    if (pan_detected && active_is_live && st->active_seen_frames >= 5u) {
        const pol_cand_t *ac = &cands[active_ci];
        int sp_entering = (stock_pri_ci >= 0 && stock_pri_ci != active_ci &&
                           cands[stock_pri_ci].has_prev != 0u &&
                           cands[stock_pri_ci].dist_q12 + 32 < (int32_t)cands[stock_pri_ci].prev_dist_q12);
        int leaving_center = (ac->dist_q12 > 1050 && ac->dist_q12 > st->track_last_dist_q12 + 24) ||
                             (sp_entering && ac->dist_q12 > 460 && ac->dist_q12 > st->track_last_dist_q12 + 32);
        if (!leaving_center) {
            pan_reframe = 0;
        } else if (st->active_family == (uint32_t)Z8_POL_FAM_ANIMAL && gyro == Z8_GYRO_STATE_PAN) {
            is_animal_whip = 1;
        }
    } else if (st->active_family == (uint32_t)Z8_POL_FAM_ANIMAL && gyro == Z8_GYRO_STATE_PAN && !active_is_live) {
        is_animal_whip = 1;
    }

    int32_t best_ci = -1;
    int any_cand_in_af = 0;
    for (int32_t k = 0; k < n_cands; ++k) {
        cands[k].score = pol_score_candidate(
            &cands[k], &fc, active_prof, use_p3,
            st->active_gid, st->active_family, v2->active_depth_bin, depth_jump_bins,
            use_depth, pan_reframe, st->active_seen_frames, (int32_t)st->track_last_dist_q12);
        if (cands[k].all_expired == 0u) {
            int in_box_ok = !strict_user_box || pol_cand_allowed_in_strict_box(k, &cands[k], stock_pri_ci, &fc);
            if (has_bounded_af && (strict_user_box ? in_box_ok : pol_cand_in_af_box(&cands[k], &fc))) {
                any_cand_in_af = 1;
            }
            if (in_box_ok && (best_ci < 0 || cands[k].score > cands[best_ci].score)) {
                best_ci = k;
            }
        }
    }

    if (strict_user_box && active_is_live && active_ci >= 0 &&
        !pol_cand_allowed_in_strict_box(active_ci, &cands[active_ci], stock_pri_ci, &fc)) {
        /* User moved Wide/Single AF box away from prior subject: release stale out-of-box track! */
        pol_reset_tracking_state(st);
        active_ci = -1;
        active_is_live = 0;
    }

    int32_t prev_active_gid = st->active_gid;
    int32_t chosen_ci = -1;
    int suppress_primary = 0;
    int vip_handled = 0;
    int did_cross_gid_reacq = 0;

    int vip_box_ok = (vip_ci >= 0 && cands[vip_ci].all_expired == 0u &&
                      (!strict_user_box ||
                       (!z8_setdb_af_area_is_point_only(setdb_area) &&
                        pol_cand_allowed_in_strict_box(vip_ci, &cands[vip_ci], stock_pri_ci, &fc))));
    if (custom) {
        /* Never suppress a new native PRIMARY as a pre-occlusion decoy.
         * Keep same-subject part stabilization and the usual cache protocol. */
        chosen_ci = stock_pri_ci;
        if (st->active_gid != cands[chosen_ci].gid) pol_reset_tracking_state(st);
        st->active_gid = cands[chosen_ci].gid;
        st->coast_active = st->coast_frames = 0u;
        st->pending_gid = -1;
        st->pending_streak = 0u;
    } else if (vip_box_ok) {
        /* VIP Re-ID Coexistence + Unified 4D Kinematic & Blink Stabilization */
        chosen_ci          = vip_ci;
        st->active_gid     = cands[vip_ci].gid;
        st->coast_active   = 0u;
        st->coast_frames   = 0u;
        st->pending_gid    = -1;
        st->pending_streak = 0u;
        st->bypass_vip++;
        v2->vip_kin_armed  = 1u;
        vip_handled        = 1;
    } else if (st->active_gid >= 0 && !active_is_live && use_p2 &&
               st->track_valid != 0u &&
               (st->active_seen_frames >= 3u ||
                (has_bounded_af && !any_cand_in_af && st->active_seen_frames >= 1u && st->track_last_dist_q12 <= 650))) {
        /* P2: 4D Kinematic Coast & Dual-Anchor SubjectDb Cross-GID Re-Acquisition */
        st->coast_active = 1u;
        st->coast_frames += dt_frames;

        for (uint32_t step = 0u; step < dt_frames; ++step) {
            st->track_cx_q8 = pol_clamp32(st->track_cx_q8 + st->track_vx_q8, 0, 4096 << 8);
            st->track_cy_q8 = pol_clamp32(st->track_cy_q8 + st->track_vy_q8, 0, 4096 << 8);
            st->track_vx_q8 = (st->track_vx_q8 * 15) / 16;
            st->track_vy_q8 = (st->track_vy_q8 * 15) / 16;
            if (v2->active_depth_q4 >= 0) {
                int32_t dz_q4 = (int32_t)v2->active_vz_q4;
                v2->active_depth_q4 = pol_clamp32(v2->active_depth_q4 + dz_q4, 0, 29 << 4);
                v2->active_vz_q4 = (int16_t)((dz_q4 * 3) / 4);
                v2->active_depth_bin = (v2->active_depth_q4 + 8) >> 4;
            }
        }
        int32_t pred_cx = st->track_cx_q8 >> 8;
        int32_t pred_cy = st->track_cy_q8 >> 8;
        int32_t anch_cx = (int32_t)v2->kin_anchor_cx_q12;
        int32_t anch_cy = (int32_t)v2->kin_anchor_cy_q12;
        int32_t ref_depth_bin = v2->active_depth_bin;
        if (st->active_family == (uint32_t)Z8_POL_FAM_ANIMAL &&
            b1_ver_pb >= 0 && b1_ver_pb < 30 && ref_depth_bin >= b1_ver_pb + 4) {
            ref_depth_bin = b1_ver_pb;
        }

        int anch_still_occluded = 0;
        if (use_depth && grid != NULL && ref_depth_bin >= 0 && !(af_unfocused && has_bounded_af)) {
            int32_t g_anch = pol_sample_cand_depth_bin(grid, anch_cx, anch_cy, 180, 220);
            int32_t g_pred = pol_sample_cand_depth_bin(grid, pred_cx, pred_cy, 180, 220);
            if (g_anch >= 0 && (ref_depth_bin - g_anch) >= (int32_t)depth_jump_bins) {
                anch_still_occluded = 1;
                v2->reserved[0] |= POL_R0_OCCL_FG_BIT;
            }
            if (g_pred >= 0 && (ref_depth_bin - g_pred) >= (int32_t)depth_jump_bins) {
                v2->reserved[0] |= POL_R0_OCCL_FG_BIT;
            }
        }

        int32_t fast_spd_q12 = (pol_abs32(v2->kin_fast_vx_q8) + pol_abs32(v2->kin_fast_vy_q8)) >> 8;
        int32_t smth_spd_q12 = (pol_abs32(st->track_vx_q8) + pol_abs32(st->track_vy_q8)) >> 8;
        int32_t max_spd_q12  = (fast_spd_q12 > smth_spd_q12) ? fast_spd_q12 : smth_spd_q12;
        int32_t anim_step    = (int32_t)(st->reacq_gate_step_q12 ? st->reacq_gate_step_q12 : Z8_POL_DEF_REACQ_STEP_Q12)
                             + ((max_spd_q12 * 3) >> 2);
        int32_t anim_gate    = (int32_t)(st->reacq_gate_base_q12 ? st->reacq_gate_base_q12 : Z8_POL_DEF_REACQ_BASE_Q12)
                             + (int32_t)st->coast_frames * anim_step;
        int32_t anim_cap     = (max_spd_q12 >= 64) ? 2200 : 1450;
        if (anim_gate > anim_cap) anim_gate = anim_cap;

        int is_anim_track      = (st->active_family == (uint32_t)Z8_POL_FAM_ANIMAL);
        int is_veh_track       = (st->active_family == (uint32_t)Z8_POL_FAM_VEHICLE);
        int32_t same_gid_gate  = is_anim_track ? anim_gate : (520 + pol_clamp32((int32_t)st->coast_frames * 16, 0, 480));
        int32_t cross_gid_gate = is_anim_track ? anim_gate
                               : (is_veh_track ? (480 + pol_clamp32((int32_t)st->coast_frames * (24 + (max_spd_q12 >> 1)), 0, 680))
                                               : (340 + pol_clamp32((int32_t)st->coast_frames * 10, 0, 220)));

        int32_t reacq_ci = -1, reacq_best_dist = 10000;
        int n_live = 0, has_non_pre_occl = 0, has_near_cutin = 0, n_fam_non_decoy = 0;

        for (int32_t k = 0; k < n_cands; ++k) {
            if (cands[k].all_expired != 0u) continue;
            n_live++;
            if (st->active_family != (uint32_t)Z8_POL_FAM_OTHER && cands[k].family == st->active_family &&
                (cands[k].gid == st->active_gid || !pol_is_pre_occl_decoy(st, cands[k].gid))) {
                n_fam_non_decoy++;
            }
            if (use_depth && ref_depth_bin >= 0 && cands[k].depth_bin >= 0 &&
                (ref_depth_bin - (int32_t)cands[k].depth_bin) >= (int32_t)depth_jump_bins) {
                int32_t half_ew = (cands[k].env_w_q12 >> 1) + 260;
                int ov_anch = (pol_abs32(cands[k].cx_q12 - anch_cx) <= half_ew);
                int ov_pred = (pol_abs32(cands[k].cx_q12 - pred_cx) <= half_ew);
                if (ov_anch) anch_still_occluded = 1;
                if (ov_anch || ov_pred ||
                    (cands[k].family == st->active_family && cands[k].detect_streak <= 16u)) {
                    has_near_cutin = 1;
                    v2->reserved[0] |= POL_R0_OCCL_FG_BIT;
                }
            }
        }

        for (int32_t k = 0; k < n_cands; ++k) {
            if (cands[k].all_expired != 0u) continue;
            int is_same_gid = (cands[k].gid == st->active_gid);
            int is_pre_decoy = (!is_same_gid && pol_is_pre_occl_decoy(st, cands[k].gid));
            if (!is_pre_decoy) has_non_pre_occl = 1;
            if (st->active_family != (uint32_t)Z8_POL_FAM_OTHER && cands[k].family != st->active_family) continue;
            if (is_pre_decoy) continue;
            int zstep_same_in_af = (is_same_gid && af_unfocused && has_bounded_af && pol_cand_in_af_box(&cands[k], &fc));
            if (use_depth && ref_depth_bin >= 0 && cands[k].depth_bin >= 0 && !zstep_same_in_af) {
                int32_t dbin = (int32_t)cands[k].depth_bin - ref_depth_bin;
                int32_t near_tol = (int32_t)depth_jump_bins + ((st->coast_frames > 10u) ? 1 : 0);
                int32_t far_tol  = (int32_t)depth_jump_bins + 1 + ((st->coast_frames > 6u) ? 1 : 0);
                int solo_anim_bg_bypass = (is_anim_track && n_fam_non_decoy == 1 && ref_depth_bin >= 12);
                if ((!is_anim_track && dbin >= far_tol) || (!solo_anim_bg_bypass && (-dbin) >= near_tol)) {
                    v2->depth_decoy_blocks++;
                    continue;
                }
            }
            if (st->track_area_q12 > 0) {
                int32_t cand_ref_area = ((int32_t)cands[k].ref_w_q12 * (int32_t)cands[k].ref_h_q12) >> 12;
                if (cand_ref_area <= 0) cand_ref_area = cands[k].area_q12;
                if (cand_ref_area * 3 < st->track_area_q12 ||
                    cand_ref_area > st->track_area_q12 * 3 + 32) continue;
            }
            int32_t d_pred = pol_oct_dist(cands[k].cx_q12 - pred_cx, cands[k].cy_q12 - pred_cy);
            int32_t d_anch = pol_oct_dist(cands[k].cx_q12 - anch_cx, cands[k].cy_q12 - anch_cy);
            int32_t d_eff  = pol_seg_oct_dist(cands[k].cx_q12, cands[k].cy_q12, anch_cx, anch_cy, pred_cx, pred_cy);
            if (st->active_family == (uint32_t)Z8_POL_FAM_PEOPLE &&
                (v2->anat_pose_lock & 1u) != 0u && cands[k].geom_cat_u8 == (uint8_t)Z8_CAT_BODY_IND) {
                int32_t hcy = cands[k].cy_q12 - ((cands[k].h_q12 * 3) >> 3);
                int32_t d_hd = pol_seg_oct_dist(cands[k].cx_q12, hcy, anch_cx, anch_cy, pred_cx, pred_cy);
                if (d_hd < d_eff) d_eff = d_hd;
            }
            int32_t eff_gate = is_same_gid ? same_gid_gate : cross_gid_gate;
            if (is_anim_track && n_fam_non_decoy == 1 && eff_gate < 2200) {
                eff_gate = 2200;
            }
            if (!is_same_gid && !is_anim_track) {
                if ((cands[k].cx_q12 < 720 || cands[k].cx_q12 > 3376) && d_anch > 520) continue;
                if (anch_still_occluded && d_pred > (is_veh_track ? 560 : 260)) continue;
                int32_t ref_vx = (pol_abs32(v2->kin_fast_vx_q8) >= pol_abs32(st->track_vx_q8))
                                 ? (int32_t)v2->kin_fast_vx_q8 : st->track_vx_q8;
                if (cands[k].has_prev != 0u && pol_abs32(ref_vx) >= (6 << 8) &&
                    ((int32_t)cands[k].cand_dx_q12 * ref_vx < 0) &&
                    pol_abs32((int32_t)cands[k].cand_dx_q12) >= 20) {
                    continue;
                }
            }
            if (d_eff <= eff_gate && d_eff < reacq_best_dist) {
                reacq_best_dist = d_eff; reacq_ci = k;
            }
        }

        /* SubjectDb Cross-GID Re-Acquisition when Stock's top-3 cap omitted post-occlusion group */
        if (allow_synth_sl && reacq_ci < 0 && ctx->db != NULL && n_cands < (int32_t)Z8_MAX_SELECTION_ENTRIES) {
            int32_t best_db_gid = -1;
            for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                const z8_subject_group_t *grp = &ctx->db->groups[g];
                if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) continue;
                int32_t ggid = grp->group_id;
                int is_same_gid = (ggid == st->active_gid);
                if (!is_same_gid && pol_is_pre_occl_decoy(st, ggid)) continue;
                int already = 0;
                for (int32_t k = 0; k < n_cands; ++k) {
                    if (cands[k].gid == ggid) { already = 1; break; }
                }
                if (already) continue;

                z8_selection_entry_t tmp_e;
                pol_zero_words(&tmp_e, (uint32_t)(sizeof(tmp_e) / 4u));
                tmp_e.action_mode = 2u; tmp_e.group_id = ggid; tmp_e.selected_part_cat = Z8_CAT_NONE;
                pol_cand_t tc;
                pol_extract_cand(&fc, &tmp_e, -1, &tc);
                if (tc.all_expired != 0u) continue;
                if (st->active_family != (uint32_t)Z8_POL_FAM_OTHER && tc.family != st->active_family) continue;
                if (use_depth && ref_depth_bin >= 0 && tc.depth_bin >= 0) {
                    int32_t dbin = (int32_t)tc.depth_bin - ref_depth_bin;
                    int32_t near_tol = (int32_t)depth_jump_bins + ((st->coast_frames > 10u) ? 1 : 0);
                    int32_t far_tol  = (int32_t)depth_jump_bins + 1 + ((st->coast_frames > 6u) ? 1 : 0);
                    if ((!is_anim_track && dbin >= far_tol) || (-dbin) >= near_tol) continue;
                }
                if (st->track_area_q12 > 0) {
                    int32_t tc_ref_area = ((int32_t)tc.ref_w_q12 * (int32_t)tc.ref_h_q12) >> 12;
                    if (tc_ref_area <= 0) tc_ref_area = tc.area_q12;
                    if (tc_ref_area * 3 < st->track_area_q12 ||
                        tc_ref_area > st->track_area_q12 * 3 + 32) continue;
                }
                int32_t d_pred = pol_oct_dist(tc.cx_q12 - pred_cx, tc.cy_q12 - pred_cy);
                int32_t d_anch = pol_oct_dist(tc.cx_q12 - anch_cx, tc.cy_q12 - anch_cy);
                int32_t d_eff  = pol_seg_oct_dist(tc.cx_q12, tc.cy_q12, anch_cx, anch_cy, pred_cx, pred_cy);
                if (st->active_family == (uint32_t)Z8_POL_FAM_PEOPLE &&
                    (v2->anat_pose_lock & 1u) != 0u && tc.geom_cat_u8 == (uint8_t)Z8_CAT_BODY_IND) {
                    int32_t hcy = tc.cy_q12 - ((tc.h_q12 * 3) >> 3);
                    int32_t d_hd = pol_seg_oct_dist(tc.cx_q12, hcy, anch_cx, anch_cy, pred_cx, pred_cy);
                    if (d_hd < d_eff) d_eff = d_hd;
                }
                int32_t eff_gate = is_same_gid ? same_gid_gate : cross_gid_gate;
            if (is_anim_track && n_fam_non_decoy == 1 && eff_gate < 2200) {
                eff_gate = 2200;
            }
                if (!is_same_gid && !is_anim_track) {
                    if ((tc.cx_q12 < 720 || tc.cx_q12 > 3376) && d_anch > 520) continue;
                    if (anch_still_occluded && d_pred > (is_veh_track ? 560 : 260)) continue;
                }
                if (d_eff <= eff_gate && d_eff < reacq_best_dist) {
                    reacq_best_dist = d_eff;
                    best_db_gid = ggid;
                }
            }
            if (best_db_gid >= 0) {
                int32_t inj_sl = pol_inject_db_group_to_sl(sl, &fc, best_db_gid);
                if (inj_sl >= 0 && n_cands < (int32_t)Z8_MAX_SELECTION_ENTRIES) {
                    n_entries = sl->count;
                    pol_extract_cand(&fc, &sl->entries[inj_sl], inj_sl, &cands[n_cands]);
                    cands[n_cands].score = pol_score_candidate(
                        &cands[n_cands], &fc, active_prof, use_p3,
                        st->active_gid, st->active_family, v2->active_depth_bin, depth_jump_bins,
                        use_depth, pan_reframe, st->active_seen_frames, (int32_t)st->track_last_dist_q12);
                    reacq_ci = n_cands++;
                    v2->cross_gid_db_reacqs++;
                }
            }
        }

        int occl_fg_seen = ((v2->reserved[0] & POL_R0_OCCL_FG_BIT) != 0u);
        uint32_t coast_max = st->coast_max_frames ? st->coast_max_frames : 24u;
        if (occl_fg_seen && !is_anim_track && coast_max < 42u) coast_max = 42u;
        int exited_frame_edge = ((pred_cx < 180 || pred_cx > 3916 || pred_cy < 160 || pred_cy > 3936) && n_live > 0);
        if (exited_frame_edge && coast_max > 3u) coast_max = 3u;
        /* Bystander- & Foreground-Occluder-Verified Pan Coasting */
        int allow_pan_coast = (!pan_detected) ? 1 : 0;
        if (!allow_pan_coast && gyro == Z8_GYRO_STATE_SLOW && occl_fg_seen && st->active_seen_frames >= 5u) {
            allow_pan_coast = 1;
        } else if (!allow_pan_coast && st->coast_frames <= 12u &&
                   st->active_seen_frames >= 5u && st->track_last_dist_q12 <= 1450) {
            if ((n_live == 0) || (!has_non_pre_occl) || has_near_cutin || occl_fg_seen) {
                allow_pan_coast = 1;
            }
        }

        if (reacq_ci >= 0) {
            chosen_ci = reacq_ci;
            st->active_gid = cands[reacq_ci].gid;
            st->coast_active = 0u; st->coast_frames = 0u;
            st->pending_gid = -1; st->pending_streak = 0u;
            st->coast_reacqs++;
            did_cross_gid_reacq = 1;
        } else if (st->coast_frames <= coast_max && allow_pan_coast) {
            /* r122 S10/S20 fix: do NOT suppress a live non-Unknown Auto-Area subject for 22 frames
             * (733 ms) when an un-occluded, non-VIP track was immature (<8 frames), tiny (<=13x13 px)
             * vs a >=3x larger live subject, or exited across subject families (e.g. Vehicle->People).
             * Mature same-family / VIP / depth-occluded / pre-occlusion-decoy tracks keep full 22-42f hold! */
            int fast_unoccl_release = 0;
            if (is_auto_area_af && active_ci < 0 && best_ci >= 0 &&
                !occl_fg_seen && !has_near_cutin && v2->vip_kin_armed == 0u &&
                cands[best_ci].family != (uint32_t)Z8_POL_FAM_OTHER &&
                st->coast_frames >= 3u) {
                int32_t tr_env_area = (int32_t)v2->_pad16e;
                if (tr_env_area <= 0) {
                    tr_env_area = (st->track_w_q12 * st->track_h_q12) >> 12;
                }
                int immature_track = (st->active_seen_frames < 8u);
                int tiny_vs_dom    = (tr_env_area > 0 && tr_env_area <= 14 &&
                                      cands[best_ci].env_area_q12 >= tr_env_area * 4);
                int cross_fam_exit = (st->active_family != (uint32_t)Z8_POL_FAM_OTHER &&
                                      cands[best_ci].family != st->active_family);
                /* r123: Also release cleanly at 6f (~200 ms) when the lost subject exited near
                 * a frame edge (e.g. V1 S05 defender leaving left edge) OR when the live subject
                 * is a newly entered non-decoy subject (never eroding mature in-frame decoy holds!). */
                int32_t tr_cx_q12 = st->track_cx_q8 >> 8;
                int32_t tr_cy_q12 = st->track_cy_q8 >> 8;
                int edge_exit = (st->coast_frames >= 6u &&
                                 (tr_cx_q12 <= 600 || tr_cx_q12 >= 3496 ||
                                  tr_cy_q12 <= 440 || tr_cy_q12 >= 3656));
                int fresh_non_decoy = (st->coast_frames >= 6u &&
                                       !pol_is_pre_occl_decoy(st, cands[best_ci].gid));
                if (immature_track || tiny_vs_dom || cross_fam_exit || edge_exit || fresh_non_decoy) {
                    fast_unoccl_release = 1;
                }
            }
            st->coast_holds++;
            if (active_ci >= 0) {
                chosen_ci = active_ci;
            } else if (fast_unoccl_release ||
                       (is_auto_area_af && best_ci >= 0 &&
                        !occl_fg_seen && !has_near_cutin && st->coast_frames >= 22u &&
                        !pol_is_pre_occl_decoy(st, cands[best_ci].gid))) {
                /* Genuine un-occluded scene change / immature transient exit: cleanly acquire new subject
                 * and reset coast state (never hand PRIMARY to a cut-in occluder on frame 1 of coast!) */
                pol_reset_tracking_state(st);
                chosen_ci = best_ci;
                st->active_gid = cands[best_ci].gid;
            } else {
                suppress_primary = 1;
                if (stock_pri_ci >= 0) st->decoy_blocks++;
            }
        } else {
            pol_reset_tracking_state(st);
            const pol_cand_t *sp_ptr = (stock_pri_ci >= 0) ? &cands[stock_pri_ci] : NULL;
            const pol_cand_t *bp_ptr = (best_ci >= 0) ? &cands[best_ci] : NULL;
            int do_ovr = has_bounded_af ||
                         pol_coldstart_prof_override(bp_ptr, sp_ptr, active_prof, use_p3, use_depth, depth_jump_bins);
            if (!do_ovr && stock_pri_ci >= 0 && cands[stock_pri_ci].all_expired == 0u) {
                chosen_ci = stock_pri_ci;
            } else if (best_ci >= 0 && (stock_pri_ci >= 0 || cands[best_ci].family != (uint32_t)Z8_POL_FAM_OTHER)) {
                chosen_ci = best_ci;
            } else {
                chosen_ci = -1;
            }
            if (af_unfocused && has_bounded_af && !any_cand_in_af && chosen_ci >= 0 &&
                !(strict_user_box && chosen_ci == stock_pri_ci) &&
                pol_cand_far_out_af_box(&cands[chosen_ci], &fc)) {
                chosen_ci = -1;
                suppress_primary = 1;
                st->decoy_blocks++;
            } else if (chosen_ci >= 0) {
                st->active_gid = cands[chosen_ci].gid;
            }
        }
    } else if (active_is_live) {
        st->coast_active = 0u; st->coast_frames = 0u;

        if (!use_p1) {
            if (use_p3 && active_prof != (uint32_t)Z8_POL_PROFILE_STOCK && best_ci >= 0) {
                chosen_ci = best_ci;
                if (stock_pri_ci >= 0 && chosen_ci != stock_pri_ci) st->profile_overrides++;
            } else {
                chosen_ci = (stock_pri_ci >= 0) ? stock_pri_ci : active_ci;
            }
            if (chosen_ci >= 0) st->active_gid = cands[chosen_ci].gid;
        } else if (best_ci < 0 || best_ci == active_ci) {
            chosen_ci = active_ci; st->pending_gid = -1; st->pending_streak = 0u;
            v2->reserved[0] &= ~POL_R0_REC_MASK;
            if (stock_pri_ci >= 0 && stock_pri_ci != active_ci) st->sticky_holds++;
        } else {
            const pol_cand_t *cur = &cands[active_ci];
            const pol_cand_t *chl = &cands[best_ci];

            int32_t ref_dbin = (v2->active_depth_bin >= 0) ? v2->active_depth_bin : (int32_t)cur->depth_bin;
            int near_border = (cur->cx_q12 < 280 || cur->cx_q12 > 3816 ||
                               cur->cy_q12 < 240 || cur->cy_q12 > 3856);
            int outward_border = near_border &&
                                 ((cur->cx_q12 < 280 && st->track_vx_q8 <= 0) ||
                                  (cur->cx_q12 > 3816 && st->track_vx_q8 >= 0) ||
                                  (cur->cy_q12 < 240 && st->track_vy_q8 <= 0) ||
                                  (cur->cy_q12 > 3856 && st->track_vy_q8 >= 0));
            int closer_cutin = (use_depth && ref_dbin >= 0 && chl->depth_bin >= 0 &&
                                (ref_dbin - (int32_t)chl->depth_bin) >= (int32_t)depth_jump_bins &&
                                !(ref_dbin >= 16 && cur->dist_q12 > 850 && chl->dist_q12 < 750));
            int farther_bg   = (use_depth && ref_dbin >= 0 && chl->depth_bin >= 0 &&
                                ((int32_t)chl->depth_bin - ref_dbin) >= 2 && !near_border);
            int primary_exited = !farther_bg && outward_border &&
                                 (chl->dist_q12 < 750 && chl->env_area_q12 * 2 >= cur->env_area_q12);
            int32_t ref_env  = (int32_t)v2->_pad16e;
            int dist_shrunk_25 = (ref_env > 0 && cur->env_area_q12 * 4 <= ref_env * 3);
            int pose_downgraded = (((v2->anat_pose_lock & 3u) == 3u) &&
                                   !(dist_shrunk_25 && cur->best_tier >= 1u));
            int fg_central_reacq = (!fc.has_bounded_af && v2->vip_kin_armed == 0u &&
                                    active_prof == (uint32_t)Z8_POL_PROFILE_FOREGROUND &&
                                    cur->dist_q12 >= 850 && chl->dist_q12 < 600 &&
                                    chl->env_area_q12 >= 24 && chl->env_area_q12 * 4 >= cur->env_area_q12 * 5 &&
                                    (!use_depth || ref_dbin < 0 || chl->depth_bin < 0 ||
                                     (int32_t)chl->depth_bin <= ref_dbin));
            int anat_head_hold  = ((pose_downgraded || v2->vip_kin_armed != 0u) &&
                                   !pan_reframe && !fg_central_reacq);
            int32_t eff_djump   = anat_head_hold ? 2 : (int32_t)depth_jump_bins;
            int depth_jump = (use_depth && ref_dbin >= 0 && chl->depth_bin >= 0 &&
                              pol_abs32((int32_t)chl->depth_bin - ref_dbin) >= eff_djump);

            /* Instant 1-frame preemption when an in-box subject appears inside bounded user AF area
             * while current lock was an out-of-zone fallback decoy (e.g. defocus-start wall poster) */
            int in_af_preempt = (fc.has_bounded_af && !pol_cand_in_af_box(cur, &fc) &&
                                 pol_cand_in_af_box(chl, &fc));

            /* Receding off-center pre-scene bystander handover to sustained approaching primary */
            uint32_t rec_stk = v2->reserved[0] & POL_R0_REC_MASK;
            int cur_outward_vx = ((cur->cx_q12 > 2248 && st->track_vx_q8 > (2 << 8)) ||
                                  (cur->cx_q12 < 1848 && st->track_vx_q8 < -(2 << 8)));
            int chl_outgrew_cur = (chl->env_area_q12 >= cur->env_area_q12 &&
                                   chl->dist_q12 + 220 < cur->dist_q12 && cur_outward_vx);
            int cur_shrinking = dist_shrunk_25 ||
                                (ref_env > 0 && chl_outgrew_cur && cur->env_area_q12 * 8 <= ref_env * 7);
            int32_t rdx = cur->cx_q12 - 2048, rdy = cur->cy_q12 - 2048;
            int32_t rdot = rdx * (st->track_vx_q8 >> 6) + rdy * (st->track_vy_q8 >> 6);
            int cur_not_inward = (st->track_valid != 0u && st->active_seen_frames >= 4u)
                                 ? (rdot >= -2048)
                                 : !(cur->has_prev != 0u && cur->dist_q12 + 36 < (int32_t)cur->prev_dist_q12);
            cur_not_inward = cur_not_inward &&
                             !((cur->cx_q12 > 2248 && st->track_vx_q8 < -(2 << 8)) ||
                               (cur->cx_q12 < 1848 && st->track_vx_q8 >  (2 << 8)));
            int cur_off_center = (cur->dist_q12 >= 1120) || (cur->dist_q12 >= 760 && cur_outward_vx);
            int chl_size_ok = (chl->env_area_q12 >= cur->env_area_q12) ||
                              (cur->dist_q12 >= 1120 && chl->dist_q12 + 380 < cur->dist_q12 &&
                               chl->env_area_q12 * 4 >= cur->env_area_q12 * 3);
            int chl_approaching_pri = (!pan_reframe && !fc.has_bounded_af && !anat_head_hold &&
                                       active_prof == (uint32_t)Z8_POL_PROFILE_STOCK &&
                                       chl->family == cur->family &&
                                       chl->stock_rank == Z8_RANK_PRIMARY &&
                                       chl->detect_streak >= 8u &&
                                       !closer_cutin && !farther_bg && !depth_jump &&
                                       chl->dist_q12 + 160 < cur->dist_q12 &&
                                       chl_size_ok);
            if (cur_shrinking && cur_not_inward && cur_off_center && chl_approaching_pri) {
                if (dt_frames > 0u) {
                    rec_stk += dt_frames;
                    if (rec_stk > 15u) rec_stk = 15u;
                }
            } else if (dt_frames > 0u) {
                rec_stk = 0u;
            }
            v2->reserved[0] = (v2->reserved[0] & ~POL_R0_REC_MASK) | (rec_stk & POL_R0_REC_MASK);
            int receding_handover = (rec_stk >= 5u) ? 1 : 0;

            int opp_cross_steal = (!pan_reframe && !receding_handover && !in_af_preempt &&
                                   st->active_seen_frames >= 6u &&
                                   chl->has_prev != 0u && pol_abs32(st->track_vx_q8) >= (12 << 8) &&
                                   ((int32_t)chl->cand_dx_q12 * st->track_vx_q8 < 0) &&
                                   pol_abs32((int32_t)chl->cand_dx_q12) >= 28);

            int reframe_intent = ((pan_reframe && (is_animal_whip || !depth_jump || chl->dist_q12 + 300 < cur->dist_q12)) ||
                                  primary_exited || receding_handover || in_af_preempt) ? 1 : 0;
            int prof_upgrade = (cur->family == (uint32_t)Z8_POL_FAM_OTHER &&
                                chl->family != (uint32_t)Z8_POL_FAM_OTHER) ? 1 : 0;
            if (!prof_upgrade && use_p3 && active_prof != (uint32_t)Z8_POL_PROFILE_STOCK &&
                active_prof != (uint32_t)Z8_POL_PROFILE_FOREGROUND) {
                if ((int32_t)k_profile_fam_bonus[active_prof][chl->family] >
                    (int32_t)k_profile_fam_bonus[active_prof][cur->family] + 500) {
                    prof_upgrade = 1;
                }
            }
            int is_bg_decoy = (!reframe_intent && !prof_upgrade && !fg_central_reacq) &&
                              (anat_head_hold || depth_jump || opp_cross_steal ||
                               (chl->env_area_q12 * 4 < cur->env_area_q12 * 3) ||
                               (chl->dist_q12 > cur->dist_q12 + 200));

            uint32_t base_margin = st->hyst_margin_pct ? st->hyst_margin_pct : Z8_POL_DEF_HYST_MARGIN_PCT;
            uint32_t req_margin  = base_margin;
            uint32_t req_confirm = st->normal_confirm_frames ? st->normal_confirm_frames : Z8_POL_DEF_NORMAL_CONFIRM;

            if (in_af_preempt) {
                req_margin  = 0u;
                req_confirm = 1u;
            } else if (reframe_intent) {
                req_margin = 4u;
                req_confirm = ((st->active_family == (uint32_t)Z8_POL_FAM_ANIMAL) ||
                               (st->active_seen_frames <= 3u && cur->dist_q12 > 900 &&
                                chl->dist_q12 < 600 && chl->env_area_q12 >= cur->env_area_q12 * 2))
                              ? 1u : (st->pan_confirm_frames ? st->pan_confirm_frames : Z8_POL_DEF_PAN_CONFIRM);
            } else if (prof_upgrade) {
                req_margin = 0u;
                req_confirm = 1u;
            } else if (fg_central_reacq) {
                req_margin = 0u;
            } else if (is_bg_decoy) {
                req_margin = base_margin + (anat_head_hold ? 32u : 20u);
                req_confirm = st->decoy_confirm_frames ? st->decoy_confirm_frames : Z8_POL_DEF_DECOY_CONFIRM;
                if (anat_head_hold && req_confirm < 18u) req_confirm = 18u;
            }

            /* Multi-bird flock stability: when locked onto an in-frame bird and another bird
             * challenges without a genuine reframe, enforce >=30% margin and >=6 frames (~200 ms)
             * confirmation so the AF box never ping-pongs randomly across a flock. */
            if (!reframe_intent && !in_af_preempt && !prof_upgrade && !near_border &&
                cur->family == (uint32_t)Z8_POL_FAM_ANIMAL &&
                chl->family == (uint32_t)Z8_POL_FAM_ANIMAL) {
                if (req_margin < 30u) req_margin = 30u;
                if (req_confirm < 6u) req_confirm = 6u;
            }

            /* Never relax a decoy/occluder guard, explicit reframe or category change. */
            if (!reframe_intent && !prof_upgrade && !fg_central_reacq && !anat_head_hold &&
                !opp_cross_steal && !closer_cutin && cur->family == chl->family) {
                if (depth_style && farther_bg && v2->depth_valid_streak >= 3u && req_confirm < 18u)
                    req_confirm += 2u;
                else if (motion_style && !is_bg_decoy && !farther_bg && !depth_jump &&
                         chl->detect_streak >= 4u && chl->dist_q12 + 240 < cur->dist_q12 &&
                         chl->env_area_q12 >= cur->env_area_q12 && req_confirm > 2u &&
                         (!depth_style || (use_depth && ref_dbin >= 0 && chl->depth_bin >= 0 &&
                          pol_abs32(ref_dbin - (int32_t)chl->depth_bin) <= 1)))
                    --req_confirm;
            }
            int32_t base_cur_score = cur->score;
            if (pose_downgraded && !pan_reframe && !fg_central_reacq) {
                int32_t pfloor = (int32_t)(v2->reserved[0] >> POL_R0_POSE_SHIFT);
                if (pfloor > base_cur_score) base_cur_score = pfloor;
            }
            int32_t eff_cur_score = base_cur_score + (anat_head_hold ? 340 : 0);
            int32_t cur_thresh = (eff_cur_score > 0) ? ((eff_cur_score * (int32_t)(100u + req_margin)) / 100) : 0;
            int beats = (in_af_preempt || fg_central_reacq ||
                         (prof_upgrade && cur->family == (uint32_t)Z8_POL_FAM_OTHER) ||
                         chl->score >= cur_thresh) ? 1 : 0;
            if (!beats && reframe_intent && (is_animal_whip || !closer_cutin) &&
                chl->dist_q12 + 150 < cur->dist_q12 && chl->env_area_q12 * 2 >= cur->env_area_q12) {
                beats = 1;
            }

            int switched = 0;
            if (beats) {
                if (st->pending_gid != chl->gid) {
                    st->pending_gid    = chl->gid;
                    st->pending_streak = (dt_frames > 0u) ? dt_frames : 1u;
                } else if (dt_frames > 0u) {
                    st->pending_streak += dt_frames;
                }
                if (st->pending_streak >= req_confirm) {
                    chosen_ci = best_ci;
                    st->active_gid = chl->gid; st->pending_gid = -1; st->pending_streak = 0u;
                    st->active_seen_frames = 0u; st->track_valid = 0u;
                    v2->active_depth_q4 = -1; v2->active_vz_q4 = 0;
                    v2->depth_valid_streak = 0u; v2->depth_spike_streak = 0u;
                    v2->anat_pose_lock = 0u; v2->vip_kin_armed = 0u;
                    v2->_pad16e = 0u;
                    v2->reserved[0] &= POL_R0_DF_PERSIST;
                    if (reframe_intent) st->pan_switches++;
                    if (prof_upgrade)   st->profile_overrides++;
                    switched = 1;
                }
            } else {
                st->pending_gid = -1; st->pending_streak = 0u;
            }
            if (!switched) {
                chosen_ci = active_ci;
                if (stock_pri_ci >= 0 && stock_pri_ci != active_ci) st->sticky_holds++;
                if (anat_head_hold) v2->anat_lock_holds++;
                if (is_bg_decoy) { st->decoy_blocks++; if (depth_jump) v2->depth_decoy_blocks++; }
            }
        }
    } else {
        st->coast_active = 0u; st->coast_frames = 0u;
        const pol_cand_t *sp_ptr = (stock_pri_ci >= 0) ? &cands[stock_pri_ci] : NULL;
        const pol_cand_t *bp_ptr = (best_ci >= 0) ? &cands[best_ci] : NULL;
        int do_prof_ovr = pol_coldstart_prof_override(bp_ptr, sp_ptr, active_prof, use_p3, use_depth, depth_jump_bins);
        if ((has_bounded_af || do_prof_ovr) && best_ci >= 0 &&
            (stock_pri_ci >= 0 || cands[best_ci].family != (uint32_t)Z8_POL_FAM_OTHER)) {
            chosen_ci = best_ci;
            if (stock_pri_ci >= 0 && chosen_ci != stock_pri_ci) {
                if (has_bounded_af) v2->af_area_acqs++;
                else st->profile_overrides++;
            }
        } else if (stock_pri_ci >= 0 && cands[stock_pri_ci].all_expired == 0u) {
            chosen_ci = stock_pri_ci;
        } else if (best_ci >= 0 && cands[best_ci].family != (uint32_t)Z8_POL_FAM_OTHER) {
            chosen_ci = best_ci;
        } else {
            chosen_ci = -1;
        }
        /* Defocus-Start Fast Recovery: while lens is out-of-focus inside a bounded user AF area,
         * suppress solitary out-of-zone background posters so L4 zone PDAF snaps onto the foreground!
         * Under strict_user_box, preserve Nikon's own in-box stock_pri_ci (e.g. Unknown point) untouched. */
        if (af_unfocused && has_bounded_af && !any_cand_in_af && chosen_ci >= 0 &&
            !(strict_user_box && chosen_ci == stock_pri_ci) &&
            pol_cand_far_out_af_box(&cands[chosen_ci], &fc)) {
            pol_reset_tracking_state(st);
            chosen_ci = -1;
            suppress_primary = 1;
            st->decoy_blocks++;
        } else if (chosen_ci >= 0) {
            st->active_gid = cands[chosen_ci].gid; st->active_seen_frames = 0u; st->track_valid = 0u;
            v2->active_depth_q4 = -1; v2->active_vz_q4 = 0;
            v2->depth_valid_streak = 0u; v2->depth_spike_streak = 0u;
            v2->anat_pose_lock = 0u; v2->vip_kin_armed = 0u;
            v2->_pad16e = 0u;
            v2->reserved[0] &= POL_R0_DF_PERSIST;
        } else if (st->active_gid >= 0 || st->coast_active != 0u) {
            pol_reset_tracking_state(st);
        }
    }

    if (!suppress_primary && chosen_ci >= 0 && cands[chosen_ci].all_expired == 0u) {
        const pol_cand_t *ch = &cands[chosen_ci];
        v2->reserved[0] &= ~POL_R0_OCCL_FG_BIT; /* Clear occl_fg_seen once live primary is active */
        if (!did_cross_gid_reacq && ch->gid != prev_active_gid) {
            v2->_pad16e = (uint16_t)pol_clamp32(ch->env_area_q12, 0, 65000);
        } else if (ch->env_area_q12 > (int32_t)v2->_pad16e) {
            int32_t nenv = (((int32_t)v2->_pad16e * 3) + ch->env_area_q12 + 2) >> 2;
            v2->_pad16e = (uint16_t)pol_clamp32(nenv, 0, 65000);
        }
        int32_t cur_cx_q8 = ch->cx_q12 << 8, cur_cy_q8 = ch->cy_q12 << 8;
        if (st->track_valid != 0u && ch->gid == prev_active_gid) {
            if (dt_frames > 0u) {
                int32_t dcx_q8 = cur_cx_q8 - st->track_cx_q8;
                int32_t dcy_q8 = cur_cy_q8 - st->track_cy_q8;
                if ((af_unfocused || ch->conf_norm < 650) && ch->detect_streak <= 1u &&
                    (pol_abs32(dcx_q8) > (180 << 8) || pol_abs32(dcy_q8) > (180 << 8))) {
                    st->track_vx_q8 = 0; st->track_vy_q8 = 0;
                    v2->kin_fast_vx_q8 = 0; v2->kin_fast_vy_q8 = 0;
                } else {
                    int32_t raw_vx = pol_clamp32(dcx_q8 / (int32_t)dt_frames, -(256 << 8), 256 << 8);
                    int32_t raw_vy = pol_clamp32(dcy_q8 / (int32_t)dt_frames, -(256 << 8), 256 << 8);
                    st->track_vx_q8 = (st->track_vx_q8 * 3 + raw_vx) / 4;
                    st->track_vy_q8 = (st->track_vy_q8 * 3 + raw_vy) / 4;
                    int32_t fvx = ((raw_vx ^ (int32_t)v2->kin_fast_vx_q8) < 0)
                                  ? (raw_vx / 2) : (((int32_t)v2->kin_fast_vx_q8 + raw_vx) / 2);
                    int32_t fvy = ((raw_vy ^ (int32_t)v2->kin_fast_vy_q8) < 0)
                                  ? (raw_vy / 2) : (((int32_t)v2->kin_fast_vy_q8 + raw_vy) / 2);
                    v2->kin_fast_vx_q8 = (int16_t)pol_clamp32(fvx, -32760, 32760);
                    v2->kin_fast_vy_q8 = (int16_t)pol_clamp32(fvy, -32760, 32760);
                }
            }
        } else if (did_cross_gid_reacq) {
            st->track_vx_q8 = st->track_vx_q8 / 2;
            st->track_vy_q8 = st->track_vy_q8 / 2;
            v2->kin_fast_vx_q8 = v2->kin_fast_vx_q8 / 2;
            v2->kin_fast_vy_q8 = v2->kin_fast_vy_q8 / 2;
            st->track_valid = 1u;
            if (st->active_seen_frames < 6u) st->active_seen_frames = 6u;
        } else {
            st->track_vx_q8 = 0; st->track_vy_q8 = 0; st->track_valid = 1u;
            v2->kin_fast_vx_q8 = 0; v2->kin_fast_vy_q8 = 0;
        }
        st->track_cx_q8 = cur_cx_q8; st->track_cy_q8 = cur_cy_q8;
        v2->kin_anchor_cx_q12 = (int16_t)ch->cx_q12;
        v2->kin_anchor_cy_q12 = (int16_t)ch->cy_q12;
        v2->kin_scale_w_q12   = ch->ref_w_q12;
        v2->kin_scale_h_q12   = ch->ref_h_q12;
        st->track_w_q12 = ch->w_q12; st->track_h_q12 = ch->h_q12;
        st->track_area_q12 = ((int32_t)ch->ref_w_q12 * (int32_t)ch->ref_h_q12) >> 12;
        if (st->track_area_q12 <= 0) st->track_area_q12 = ch->area_q12;
        st->track_last_dist_q12 = ch->dist_q12;
        st->active_family = ch->family;

        /* Update Hierarchical Anatomical Lock state (Eye -> Face -> Head -> Body -> 0f Eye) */
        uint32_t peak_tier = ((uint32_t)v2->anat_pose_lock >> 2) & 3u;
        uint32_t had_turn  = (uint32_t)v2->anat_pose_lock & 16u;
        if (!did_cross_gid_reacq && ch->gid != prev_active_gid) {
            peak_tier = 0u;
            had_turn  = 0u;
            v2->reserved[0] &= ((1u << POL_R0_POSE_SHIFT) - 1u);
        }
        if (ch->suppress_eye != 0u) had_turn = 16u;
        if ((uint32_t)ch->best_tier >= peak_tier) {
            peak_tier = (uint32_t)ch->best_tier;
            if (peak_tier >= 1u && !pan_reframe && ch->score > 0) {
                uint32_t ps = (uint32_t)pol_clamp32(ch->score, 0, 16000);
                uint32_t prev_ps = v2->reserved[0] >> POL_R0_POSE_SHIFT;
                if (ps > prev_ps) {
                    v2->reserved[0] = (v2->reserved[0] & ((1u << POL_R0_POSE_SHIFT) - 1u)) |
                                      (ps << POL_R0_POSE_SHIFT);
                }
            }
            v2->anat_pose_lock = (uint8_t)((peak_tier >= 1u ? 1u : 0u) | (peak_tier << 2) | had_turn);
        } else if (peak_tier >= 1u) {
            v2->anat_pose_lock = (uint8_t)(3u | (peak_tier << 2) | 16u);
        }

        if (ch->depth_bin >= 0) {
            int32_t db_q4 = (int32_t)ch->depth_bin << 4;
            if (v2->active_depth_q4 < 0 || (!did_cross_gid_reacq && ch->gid != prev_active_gid)) {
                v2->active_depth_q4    = db_q4;
                v2->active_vz_q4       = 0;
                v2->depth_spike_streak = 0u;
                v2->depth_valid_streak = (dt_frames > 0u) ? dt_frames : 1u;
            } else if (did_cross_gid_reacq && pol_abs32(db_q4 - v2->active_depth_q4) <= 40) {
                v2->active_depth_q4 = (v2->active_depth_q4 + db_q4 + 1) >> 1;
            }
            v2->active_depth_bin = (v2->active_depth_q4 + 8) >> 4;
        }
        if (dt_frames > 0u && st->active_seen_frames < 1000000u) st->active_seen_frames += dt_frames;

        uint32_t bg_n = 0u;
        for (int32_t k = 0; k < n_cands && bg_n < Z8_POL_MAX_PRE_OCCL_GIDS; ++k) {
            if (k != chosen_ci && cands[k].all_expired == 0u && cands[k].gid != ch->gid) {
                st->pre_occl_gids[bg_n++] = cands[k].gid;
            }
        }
        st->pre_occl_count = bg_n;
    }

    int mutated = 0;
    int32_t final_pri_sl = old_pri_sl;

    if (suppress_primary || (chosen_ci >= 0 && cands[chosen_ci].sl_idx != old_pri_sl)) {
        if (old_pri_sl >= 0) {
            int can_sec = (sec_cnt < 2) || (!suppress_primary && sl->entries[cands[chosen_ci].sl_idx].selection_rank == Z8_RANK_SECONDARY);
            sl->entries[old_pri_sl].selection_rank = can_sec ? Z8_RANK_SECONDARY : Z8_RANK_CANDIDATE;
            if (!can_sec) st->invariant_demotes++;
            sl->entries[old_pri_sl].priority_flag = 0u;
            mutated = 1;
        }
    }
    if (suppress_primary) {
        final_pri_sl = -1; st->last_chosen_gid = -1;
        if ((st->flags & Z8_POL_FLAG_SYNC_SS_CACHE) != 0u) {
            volatile uint32_t *ss_valid = pol_ss_primary_cache_valid();
            if (ss_valid) *ss_valid = 0u;
        }
    } else if (chosen_ci >= 0) {
        int32_t target_sl = cands[chosen_ci].sl_idx;
        int32_t target_gid = cands[chosen_ci].gid;
        st->last_chosen_gid = target_gid;

        if (target_sl != old_pri_sl) {
            sl->entries[target_sl].selection_rank    = Z8_RANK_PRIMARY;
            sl->entries[target_sl].priority_flag     = 1u;
            sl->entries[target_sl].selected_part_cat = Z8_CAT_NONE;
            st->promotions++;
            mutated = 1;
        }
        final_pri_sl = target_sl;

        if (use_p4 && final_pri_sl >= 0) {
            int pri_changed = (target_gid != prev_active_gid) ? 1 : 0;
            int use_spd = ((feat & Z8_POL_V2_FEAT_SPEED_ADAPT_P4) != 0u);
            if (pol_apply_part_stabilization(st, ctx->db, &cands[chosen_ci],
                                             &sl->entries[final_pri_sl], pri_changed, gyro, dt_frames,
                                             use_spd, af_unfocused)) {
                mutated = 1;
            }
        }

        if (mutated && (st->flags & Z8_POL_FLAG_SYNC_SS_CACHE) != 0u) {
            /* r123: NEVER forge SS+0x1C08 (MAIN_TRACK_ENTRY.group_id); keep it 100% Nikon-owned
             * so ROM 0x410EDF6C never skips Hook A0b cmd=6! */
            (void)pol_ss_selected_gid;
            volatile uint32_t *ss_cache = pol_ss_primary_cache_words();
            volatile uint32_t *ss_valid = pol_ss_primary_cache_valid();
            if (ss_cache) pol_copy_entry_words(ss_cache, &sl->entries[final_pri_sl]);
            if (ss_valid) *ss_valid = 1u;
        }
    }

    if (mutated) pol_dmb_ish();

    uint8_t out_flags = Z8_L2T_PFLAG_POL_ENABLED;
    if (vip_handled)            out_flags |= Z8_L2T_PFLAG_VIP_BYPASS;
    if (mutated)                out_flags |= Z8_L2T_PFLAG_POL_MUTATED;
    if (st->coast_active != 0u) out_flags |= Z8_L2T_PFLAG_POL_COAST_ACTIVE;
    if (st->pan_active != 0u)   out_flags |= Z8_L2T_PFLAG_POL_PAN_ACTIVE;
    return out_flags;
}

void z8_subject_policy_on_commit(z8_commit_ctx_t *ctx) {
    volatile z8_subject_policy_state_t *vst = pol_state();
    if (!vst) return;
    z8_subject_policy_state_t *st = (z8_subject_policy_state_t *)vst;

    pol_lazy_init(st);
    st->hook_calls++;

    volatile z8_l2_ring_trace_t *vtr = pol_l2t_state();
    int32_t l2t_slot = -1;
    if (vtr && vtr->hdr.magic == Z8_L2_TRACE_MAGIC &&
        __atomic_load_n(&vtr->hdr.armed, __ATOMIC_ACQUIRE) != 0u) {
        if (!pol_nf_is_safe_bypass(st)) l2t_slot = pol_l2t_begin_frame((z8_l2_ring_trace_t *)vtr, ctx);
    }

    uint8_t pol_out_flags = pol_on_commit_core(st, ctx);
    z8_pol_v2_ext_t *v2 = pol_v2_ext(st);
    pol_sync_b1_coast(st, st->track_valid ? (st->track_cx_q8 >> 8) : v2->af_center_cx_q12,
                          st->track_valid ? (st->track_cy_q8 >> 8) : v2->af_center_cy_q12);
    if (l2t_slot >= 0) pol_l2t_end_frame((z8_l2_ring_trace_t *)vtr, ctx, l2t_slot, pol_out_flags);
}
