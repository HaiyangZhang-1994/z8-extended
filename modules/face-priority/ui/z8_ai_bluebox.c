/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / Pure-EL1)
 * Native Plane 3 Sky-Blue Focus Box (0x403EE36C CLUT + 0x40380A9C Box Wrapper),
 * Photo LiveView Quick Hotkey (Default OFF; opt-in Fn2 / Fn3),
 * On-Camera Face Enrollment Key Handler & 144x64 RGBA8 LiveView HUD Compositor,
 * plus Host-Testable Dual-Slot CRC32 Config Codecs (FACECFG0/1 & AFOPT0/1).
 *
 * Strictly freestanding C11, scalar-only (-mgeneral-regs-only -mstrict-align -Oz),
 * ZERO FP, ZERO SIMD, ZERO writable .data/.bss in ROM, 100% SAFE.FLAG passthrough.
 */
#include "z8_ai_ui_abi.h"
#include "z8_nf_shared.h"
#include "z8_faceprio_abi.h"
#include "z8_subject_policy_v2_abi.h"
#include "z8_af_b1_abi.h"
#include "sq_engine.h"
#include "fp_f2_ui.h"
#include "z8_enroll_hud_card.h"
#include "z8_voice_prompt.h"
#ifndef Z8_VOICE_CLIP_ADD_SIDE
#define Z8_VOICE_CLIP_ADD_SIDE     8u
#endif
#include "z8_face_vault.h"
#include "z8_p0_ux_bridge.h"
#include "z8_p0_dcf_cap.h"
#include "z8_diag_d1.h"
#include <string.h>

#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
#define ENROLL_WIRE_SECTION __attribute__((section(".enroll_ux.wire"), noinline))
#define BB_R124_SECTION     __attribute__((section(".hil_ctrl.r124.bb"), noinline))
#define BB_R126_RC_SECTION  __attribute__((section(".filmsim.r126.bb"), noinline))
#define BB_AIEXT_SECTION    __attribute__((section(".r463_ext"), minsize, noinline))
#define BB_R113_SECTION     __attribute__((section(".r463_ext"), minsize, noinline))
#else
#define ENROLL_WIRE_SECTION
#define BB_R124_SECTION
#define BB_R126_RC_SECTION  __attribute__((noinline))
#define BB_AIEXT_SECTION    __attribute__((noinline))
#define BB_R113_SECTION     __attribute__((noinline))
#endif

extern uint32_t ext_crc32_ieee(const uint8_t *p, uint32_t n);

#ifdef V71R7_HOST_TEST
Z8AiUiState z8_ai_ui_host_state;
extern uint32_t z8_sq_host_movie_mode;
extern uint32_t z8_sq_host_liveview_ok;
extern uint32_t z8_sq_host_imenu_open;
extern uint64_t z8_ai_host_now_us;
extern z8_faceprio_state_t *z8_ai_host_fp_state;

static int32_t  bb_host_ss_gid_ov    = -1;
static uint8_t  bb_host_ss_gid_valid = 0u;
static uint32_t bb_host_af_area_ov   = Z8_SETDB_AF_AREA_AUTO;
static uint32_t bb_host_subj_det_ov  = 2u; /* People */
static const z8_subject_db_t *bb_host_subject_db = NULL;
static const z8_fp_dv_mbox_t *bb_host_dv_mbox    = NULL;
static int32_t                bb_host_cv_w       = 384;
static int32_t                bb_host_cv_h       = 256;
static uintptr_t              bb_host_cur_view   = 0u;
static uint8_t                bb_host_rot_mode   = 0u;
static uint8_t                bb_host_open_gate  = 0u;

void z8_ai_bluebox_set_host_cur_view(uintptr_t v) { bb_host_cur_view = v; }
void z8_ai_bluebox_set_host_rot_mode(uint8_t rot_mode) { bb_host_rot_mode = (rot_mode <= 2u) ? rot_mode : 0u; }
void z8_ai_bluebox_set_host_open_gate(uint8_t og_on) { bb_host_open_gate = og_on ? 1u : 0u; }

void z8_ai_bluebox_set_host_route_c(
    const z8_subject_db_t *db, const z8_fp_dv_mbox_t *dv, int32_t cv_w, int32_t cv_h
) {
    bb_host_subject_db = db;
    bb_host_dv_mbox    = dv;
    bb_host_cv_w       = (cv_w >= 64) ? cv_w : 384;
    bb_host_cv_h       = (cv_h >= 64) ? cv_h : 256;
}

void z8_ai_bluebox_set_host_ss_gid(int32_t ss_gid) {
    bb_host_ss_gid_ov    = ss_gid;
    bb_host_ss_gid_valid = 1u;
}
void z8_ai_bluebox_clear_host_ss_gid(void) {
    bb_host_ss_gid_ov    = -1;
    bb_host_ss_gid_valid = 0u;
}
void z8_ai_bluebox_set_host_af_area(uint32_t setdb_af_area, uint32_t subj_det) {
    bb_host_af_area_ov  = setdb_af_area;
    bb_host_subj_det_ov = subj_det;
}

static inline int32_t bb_read_ss_selected_gid(void) {
    return bb_host_ss_gid_valid ? bb_host_ss_gid_ov : -1;
}
BB_R124_SECTION static int bb_read_af_area_and_subj(uint8_t *out_af_area, uint8_t *out_subj_det) {
    if (z8_sq_host_movie_mode != 0u) {
        if (out_af_area)  *out_af_area  = 0xFFu;
        if (out_subj_det) *out_subj_det = 0xFFu;
        return 0;
    }
    uint32_t af = bb_host_af_area_ov;
    uint32_t sd = bb_host_subj_det_ov;
    if (out_af_area)  *out_af_area  = z8_setdb_af_area_is_valid(af) ? (uint8_t)af : 0xFFu;
    if (out_subj_det) *out_subj_det = (sd <= 6u) ? (uint8_t)sd : 0xFFu;
    int area_ok = z8_setdb_af_area_is_valid(af) &&
                  !z8_setdb_af_area_is_point_only(af) &&
                  (af != Z8_SETDB_AF_AREA_3D);
    int subj_ok = (sd == 1u || sd == 2u); /* Auto or People */
    return (area_ok && subj_ok) ? 1 : 0;
}

static inline volatile z8_faceprio_state_t *ai_fp_state(void) {
    return (volatile z8_faceprio_state_t *)z8_ai_host_fp_state;
}
static inline uint64_t ai_now_us(void) { return z8_ai_host_now_us; }
static inline int ai_in_photo_lv(void) {
    return (z8_sq_host_movie_mode == 0u && z8_sq_host_liveview_ok != 0u && z8_sq_host_imenu_open == 0u);
}
static inline int ai_in_any_lv(void) {
    return (z8_sq_host_liveview_ok != 0u && z8_sq_host_imenu_open == 0u);
}
static inline uintptr_t ai_current_view(void) { return bb_host_cur_view; }
static inline int ai_valid_ram_ptr(uintptr_t a, uint32_t sz) { (void)sz; return a != 0u; }
static inline const z8_subject_db_t *bb_read_subject_db(void) { return bb_host_subject_db; }
static inline const volatile z8_fp_dv_mbox_t *bb_read_dv_mbox(void) { return bb_host_dv_mbox; }
static inline void bb_read_cv_dims(int32_t *out_w, int32_t *out_h) {
    *out_w = bb_host_cv_w;
    *out_h = bb_host_cv_h;
}
static inline uint8_t bb_read_camera_rot_mode(void) { return bb_host_rot_mode; }
static inline int bb_is_open_gate_3x2(void) { return bb_host_open_gate ? 1 : 0; }
#else
static inline int32_t bb_read_ss_selected_gid(void) {
    return *(const volatile int32_t *)(uintptr_t)UINT64_C(0x0A04844708); /* Z8_DRAM_SS_SELECTED_GROUP_ID */
}
BB_R124_SECTION static int bb_read_af_area_and_subj(uint8_t *out_af_area, uint8_t *out_subj_det) {
    if (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA != 0u) {
        if (out_af_area)  *out_af_area  = 0xFFu;
        if (out_subj_det) *out_subj_det = 0xFFu;
        return 0;
    }
    uint32_t af = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_AF_AREA_MODE_VA;
    uint32_t sd = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_SUBJ_DETECT_VA;
    if (out_af_area)  *out_af_area  = z8_setdb_af_area_is_valid(af) ? (uint8_t)af : 0xFFu;
    if (out_subj_det) *out_subj_det = (sd <= 6u) ? (uint8_t)sd : 0xFFu;
    int area_ok = z8_setdb_af_area_is_valid(af) &&
                  !z8_setdb_af_area_is_point_only(af) &&
                  (af != Z8_SETDB_AF_AREA_3D);
    int subj_ok = (sd == 1u || sd == 2u); /* Auto or People */
    return (area_ok && subj_ok) ? 1 : 0;
}
static inline volatile z8_faceprio_state_t *ai_fp_state(void) {
    return (volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
}
static inline uint64_t ai_now_us(void) {
    uint64_t t, f;
    __asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f));
    if (!f) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}
static inline int ai_valid_ram_ptr(uintptr_t a, uint32_t sz) {
    if ((a & 3u) != 0u) return 0;
    if (a >= UINT64_C(0x0A00000000) && a <= UINT64_C(0x0A40000000) - sz) return 1;
    if (a >= UINT64_C(0x0E00000000) && a <= UINT64_C(0x0E40000000) - sz) return 1;
    return 0;
}
static inline int ai_in_any_lv(void) {
    void *pg = ((void *(*)(void))(uintptr_t)UINT64_C(0x403DBDB4))();
    if (ai_valid_ram_ptr((uintptr_t)pg, 0x60u)) {
        uint32_t pid = (*(const volatile uint32_t *)pg) >> 16u;
        if (pid != 0x5D7u) return 0;
    }
    uintptr_t v = *(const volatile uintptr_t *)(uintptr_t)UINT64_C(0xA032280C8);
    if (!ai_valid_ram_ptr(v, 0x100u)) return 0;
    uint32_t vid = *(const volatile uint32_t *)(v + 0x54u) & 0xFFFFu;
    uint32_t vst = *(const volatile uint32_t *)(v + 0xD0u);
    return (vid == 0x3u && vst == 1u) ? 1 : 0;
}
static inline int ai_in_photo_lv(void) {
    if (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA03BD062C) != 0u) return 0;
    return ai_in_any_lv();
}
static inline uintptr_t ai_current_view(void) {
    return *(const volatile uintptr_t *)(uintptr_t)UINT64_C(0xA032280C8);
}
static inline const z8_subject_db_t *bb_read_subject_db(void) {
    uintptr_t p = *(const volatile uintptr_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
    if ((p & 7u) != 0u) return (const z8_subject_db_t *)0;
    if (ai_valid_ram_ptr(p, (uint32_t)sizeof(z8_subject_db_t))) {
        return (const z8_subject_db_t *)p;
    }
    return (const z8_subject_db_t *)0;
}
static inline const volatile z8_fp_dv_mbox_t *bb_read_dv_mbox(void) {
    return (const volatile z8_fp_dv_mbox_t *)(uintptr_t)Z8_FP_DV_MBOX_VA;
}
static inline void bb_read_cv_dims(int32_t *out_w, int32_t *out_h) {
    const volatile int16_t *r = (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_FRAME_RECT;
    int32_t rw = (int32_t)r[2], rh = (int32_t)r[3];
    *out_w = (rw >= 64 && rw <= 4096) ? rw : 384;
    *out_h = (rh >= 64 && rh <= 4096) ? rh : 256;
}
static inline uint8_t bb_read_camera_rot_mode(void) {
    uint32_t pose = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A032B7B40);
    if (pose == 1u) return 2u;
    if (pose == 2u) return 1u;
    return 0u;
}
static inline int bb_is_open_gate_3x2(void) {
    return (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA != 0u &&
            *(const volatile uint8_t  *)(uintptr_t)UINT64_C(0x0A03D5C02B) == 1u) ? 1 : 0;
}
#endif

/* ============================================================================
 * 1. Shared AI UI State Initialization, Sensitivity & AF Preset Tables
 * ============================================================================ */

void z8_ai_ui_ensure_init(void) {
    volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC &&
        u->version == Z8_AI_UI_STATE_VERSION) {
        return;
    }
    uint32_t prev_clut_hits = u->fp_blue_clut_hits;
    for (uint32_t i = 0u; i < sizeof(Z8AiUiState) / 4u; ++i) {
        ((volatile uint32_t *)u)[i] = 0u;
    }
    u->fp_blue_clut_hits   = prev_clut_hits;
    u->version             = Z8_AI_UI_STATE_VERSION;
    u->fp_blue_box_on      = 1u;                  /* Sky-Blue VIP focus box ON by default */
    u->fp_sensitivity      = Z8_FP_SENS_STANDARD; /* Standard (0.40 / margin 0.06)        */
    u->fp_multi_vip_policy = Z8_FP_VIP_POLICY_ORDER; /* List order = priority             */
    u->fp_hotkey_btn       = Z8_FP_HOTKEY_OFF;    /* DEFAULT OFF (user picks Fn2/Fn3!)    */
    u->fp_active_vip_person = -1;
    u->fp_active_vip_gid    = -1;
    u->fp_active_vip_rank   = 255u;
    u->af_master_on         = 0u;
    u->af_preset            = Z8_AF_PRESET_BIRD;
    u->af_pol_feat_mask     = Z8_POL_V2_FEAT_ALL;
    u->af_b1_feat_mask      = Z8_B1_FEAT_ALL;
    u->af_wave2_on          = 1u;
    u->enroll_target_person = -1;
    u->enroll_dup_person    = -1;
    u->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON] = 0u; /* Background learning requires an explicit opt-in. */
    __atomic_store_n(&u->magic, Z8_AI_UI_STATE_MAGIC, __ATOMIC_RELEASE);
}

void z8_ai_ui_reset_dormant(void) {
    volatile Z8AiUiState *u = z8_ai_ui_state();
    for (uint32_t i = 0u; i < sizeof(Z8AiUiState) / 4u; ++i) {
        ((volatile uint32_t *)u)[i] = 0u;
    }
    u->fp_active_vip_person = -1;
    u->fp_active_vip_gid    = -1;
    u->fp_active_vip_rank   = 255u;
    u->enroll_target_person = -1;
    u->enroll_dup_person    = -1;
#ifdef V71R7_HOST_TEST
    bb_host_ss_gid_ov    = -1;
    bb_host_ss_gid_valid = 0u;
    bb_host_af_area_ov   = Z8_SETDB_AF_AREA_AUTO;
    bb_host_subj_det_ov  = 2u;
    bb_host_subject_db   = NULL;
    bb_host_dv_mbox      = NULL;
    bb_host_cv_w         = 384;
    bb_host_cv_h         = 256;
    bb_host_cur_view     = 0u;
    bb_host_rot_mode     = 0u;
    bb_host_open_gate    = 0u;
#endif
    z8_enroll_shared_reset_dormant();
    z8_face_insp_close();
    z8_p0_grid_close();
    z8_p0_direct_reset_dormant();
}

void z8_fp_sensitivity_params(uint32_t sens, int32_t *out_thresh_q15, int32_t *out_margin_q15) {
    int32_t th = 15073; /* 0.46 Standard (r105 calibrated against lookalike false-blues!) */
    int32_t mg = 2621;  /* 0.08 Standard */
    if (sens == Z8_FP_SENS_LOOSE) {
        th = 13107; /* 0.40 */
        mg = 1966;  /* 0.06 */
    } else if (sens == Z8_FP_SENS_STRICT) {
        th = 17695; /* 0.54 */
        mg = 3277;  /* 0.10 */
    }
    if (out_thresh_q15) *out_thresh_q15 = th;
    if (out_margin_q15) *out_margin_q15 = mg;
}

void z8_af_preset_params(uint32_t preset, uint32_t *out_pol_profile,
                         uint32_t *out_pol_feat, uint32_t *out_b1_feat,
                         uint8_t *out_wave2) {
    uint32_t prof = Z8_POL_PROFILE_BIRD_ANIMAL;
    uint32_t pfm  = Z8_POL_V2_FEAT_ALL;
    uint32_t bfm  = Z8_B1_FEAT_ALL;
    uint8_t  w2   = 1u;
    if (preset == Z8_AF_PRESET_PORTRAIT) {
        prof = Z8_POL_PROFILE_PEOPLE;
        pfm  = Z8_POL_V2_FEAT_ALL;
        bfm  = Z8_B1_FEAT_BIAS_CANCEL | Z8_B1_FEAT_COAST_REFRESH | Z8_B1_FEAT_WAVE2_MBOX;
        w2   = 1u;
    } else if (preset == Z8_AF_PRESET_SPORTS) {
        prof = Z8_POL_PROFILE_FOREGROUND;
        pfm  = Z8_POL_V2_FEAT_ALL;
        bfm  = Z8_B1_FEAT_PART_TIGHTEN | Z8_B1_FEAT_DEPTH_SHRINK |
               Z8_B1_FEAT_BIAS_CANCEL | Z8_B1_FEAT_COAST_REFRESH;
        w2   = 0u;
    } else if (preset == Z8_AF_PRESET_VEHICLE) {
        prof = Z8_POL_PROFILE_VEHICLE;
        pfm  = Z8_POL_V2_FEAT_ALL;
        bfm  = Z8_B1_FEAT_PART_TIGHTEN | Z8_B1_FEAT_DEPTH_SHRINK |
               Z8_B1_FEAT_BIAS_CANCEL | Z8_B1_FEAT_COAST_REFRESH;
        w2   = 0u;
    }
    if (out_pol_profile) *out_pol_profile = prof;
    if (out_pol_feat)    *out_pol_feat    = pfm;
    if (out_b1_feat)     *out_b1_feat     = bfm;
    if (out_wave2)       *out_wave2       = w2;
}

/* ============================================================================
 * 2. Dual-Slot CRC32 Config Codecs (FACECFG0/1.CFG & AFOPT0/1.CFG)
 * ============================================================================ */

static uint32_t fp_cfg_crc(const ExtFacePrioCfg *c) {
    uint8_t raw[EXT_FACEPRIO_CFG_BYTES];
    memcpy(raw, c, sizeof(raw));
    raw[12] = raw[13] = raw[14] = raw[15] = 0u;
    return ext_crc32_ieee(raw, EXT_FACEPRIO_CFG_BYTES);
}

void ext_fp_cfg_default(ExtFacePrioCfg *c) {
    memset(c, 0, sizeof(*c));
    c->mode             = Z8_FP_MODE_OFF;
    c->blue_box_on      = 1u;
    c->sensitivity      = Z8_FP_SENS_STANDARD;
    c->multi_vip_policy = Z8_FP_VIP_POLICY_ORDER;
    c->hotkey_btn       = Z8_FP_HOTKEY_OFF; /* DEFAULT OFF! */
    c->confirm_frames   = (uint8_t)Z8_FP_DEFAULT_CONFIRM_FRAMES;
    c->hold_frames      = (uint8_t)Z8_FP_DEFAULT_HOLD_FRAMES;
    c->reserved[1] = 1u;
    ext_fp_cfg_finalize(c, 0u);
}

void ext_fp_cfg_finalize(ExtFacePrioCfg *c, uint32_t seq) {
    c->magic   = EXT_FACEPRIO_CFG_MAGIC;
    c->version = EXT_FACEPRIO_CFG_VERSION;
    c->bytes   = EXT_FACEPRIO_CFG_BYTES;
    c->seq     = seq;
    if (c->mode > Z8_FP_MODE_REID) c->mode = Z8_FP_MODE_OFF;
    c->blue_box_on = c->blue_box_on ? 1u : 0u;
    if (c->sensitivity >= Z8_FP_SENS_COUNT) c->sensitivity = Z8_FP_SENS_STANDARD;
    if (c->multi_vip_policy >= Z8_FP_VIP_POLICY_COUNT) c->multi_vip_policy = Z8_FP_VIP_POLICY_ORDER;
    c->hotkey_btn = Z8_FP_HOTKEY_OFF; /* Legacy Fn2/Fn3 retired -> native Photo f2 reserved[4..11] */
    if (c->confirm_frames < 1u || c->confirm_frames > 10u) c->confirm_frames = (uint8_t)Z8_FP_DEFAULT_CONFIRM_FRAMES;
    if (c->hold_frames < 5u || c->hold_frames > 45u) c->hold_frames = (uint8_t)Z8_FP_DEFAULT_HOLD_FRAMES;
    c->reserved0 = 0u;
    uint8_t vmode  = (c->reserved[0] < Z8_VOICE_MODE_COUNT) ? c->reserved[0] : (uint8_t)Z8_VOICE_MODE_VOICE;
    uint8_t learn  = (c->reserved[1] == 2u) ? 2u : 1u; /* 0 legacy implicit ON -> OFF */
    uint8_t tmode  = (c->reserved[2] < Z8_ENROLL_TRIG_COUNT) ? c->reserved[2] : (uint8_t)Z8_ENROLL_TRIG_MANUAL;
    uint8_t f2_raw[8];
    memcpy(f2_raw, &c->reserved[4], sizeof(f2_raw));
    memset(c->reserved, 0, sizeof(c->reserved));
    c->reserved[0] = vmode;
    c->reserved[1] = learn;
    c->reserved[2] = tmode;
    memcpy(&c->reserved[4], f2_raw, sizeof(f2_raw));
    c->crc32 = 0u;
    c->crc32 = fp_cfg_crc(c);
}

int ext_fp_cfg_valid(const ExtFacePrioCfg *c) {
    if (!c) return 0;
    if (c->magic != EXT_FACEPRIO_CFG_MAGIC || c->version != EXT_FACEPRIO_CFG_VERSION ||
        c->bytes != EXT_FACEPRIO_CFG_BYTES) return 0;
    if (c->mode > Z8_FP_MODE_REID || c->blue_box_on > 1u ||
        c->sensitivity >= Z8_FP_SENS_COUNT || c->multi_vip_policy >= Z8_FP_VIP_POLICY_COUNT ||
        c->hotkey_btn >= Z8_FP_HOTKEY_COUNT || c->confirm_frames < 1u || c->confirm_frames > 10u ||
        c->hold_frames < 5u || c->hold_frames > 45u || c->reserved0 != 0u) return 0;
    if (c->reserved[0] >= Z8_VOICE_MODE_COUNT) return 0;
    if (c->reserved[1] > 2u) return 0;
    if (c->reserved[2] >= Z8_ENROLL_TRIG_COUNT) return 0;
    if (c->reserved[3] != 0u) return 0;
    for (uint32_t i = 12u; i < sizeof(c->reserved); ++i)
        if (c->reserved[i] != 0u) return 0;
    return c->crc32 == fp_cfg_crc(c);
}

static uint32_t af_cfg_crc(const ExtAfOptCfg *c) {
    uint8_t raw[EXT_AFOPT_CFG_BYTES];
    memcpy(raw, c, sizeof(raw));
    raw[12] = raw[13] = raw[14] = raw[15] = 0u;
    return ext_crc32_ieee(raw, EXT_AFOPT_CFG_BYTES);
}

void ext_af_cfg_default(ExtAfOptCfg *c) {
    memset(c, 0, sizeof(*c));
    c->master_on     = 0u; /* Opt-in OFF by default until user enables in menu or SUBJPOL.CFG */
    c->preset        = Z8_AF_PRESET_BIRD;
    c->wave2_on      = 1u;
    c->b1_enabled    = 1u;
    c->c2_hd_mode    = Z8_AF_C2_AUTO;
    c->pol_feat_mask = Z8_POL_V2_FEAT_ALL;
    c->b1_feat_mask  = Z8_B1_FEAT_ALL;
    ext_af_cfg_finalize(c, 0u);
}

void ext_af_cfg_finalize(ExtAfOptCfg *c, uint32_t seq) {
    c->magic      = EXT_AFOPT_CFG_MAGIC;
    c->version    = EXT_AFOPT_CFG_VERSION;
    c->bytes      = EXT_AFOPT_CFG_BYTES;
    c->seq        = seq;
    c->master_on  = c->master_on ? 1u : 0u;
    if (c->preset >= Z8_AF_PRESET_COUNT) c->preset = Z8_AF_PRESET_BIRD;
    c->wave2_on   = c->wave2_on ? 1u : 0u;
    c->b1_enabled = c->b1_enabled ? 1u : 0u;
    c->follow_subject = !!c->follow_subject;
    c->c2_hd_mode = (uint8_t)z8_af_c2_mode(c->c2_hd_mode);
    if (c->bird_af != EXT_AFOPT_BIRD_OFF) c->bird_af = 0u;
    c->pol_feat_mask &= Z8_POL_V2_FEAT_ALL;
    c->b1_feat_mask  &= Z8_AF_UI_MASK;
    memset(c->reserved, 0, sizeof(c->reserved));
    c->crc32 = 0u;
    c->crc32 = af_cfg_crc(c);
}

int ext_af_cfg_valid(const ExtAfOptCfg *c) {
    if (!c) return 0;
    if (c->magic != EXT_AFOPT_CFG_MAGIC || c->version != EXT_AFOPT_CFG_VERSION ||
        c->bytes != EXT_AFOPT_CFG_BYTES) return 0;
    if (c->master_on > 1u || c->preset >= Z8_AF_PRESET_COUNT ||
        c->wave2_on > 1u || c->follow_subject > 1u || c->b1_enabled > 1u ||
        c->c2_hd_mode >= Z8_AF_C2_COUNT || c->bird_af > EXT_AFOPT_BIRD_OFF) return 0;
    for (uint32_t i = 0u; i < sizeof(c->reserved); ++i)
        if (c->reserved[i] != 0u) return 0;
    return c->crc32 == af_cfg_crc(c);
}

/* ============================================================================
 * 3. Native Plane 3 Sky-Blue Focus Box (0x403EE36C CLUT + 0x40380A9C Wrapper)
 * ============================================================================ */

/* Exact Nikon Z8 C3.11 31-entry Plane 3 RGBA8888 CLUT (ROM 0x44B7BCD8) with
 * Vivid Electric Sky-Blue at [11] (#00B4FF) and 1/4-brightness Night Sky-Blue at [30]. */
static const uint32_t k_z8_plane3_clut[31] = {
    0x00000000u, /* [ 0] transparent */
    0xFF0000B3u, /* [ 1] semi-red */
    0x00FF00FFu, /* [ 2] GREEN (AF-S in-focus lock - untouched!) */
    0xFFFF00FFu, /* [ 3] YELLOW (unregistered active subject/face box) */
    0x808080FFu, /* [ 4] gray (secondary candidate) */
    0x000000FFu, /* [ 5] black outline */
    0xD8D8D8FFu, /* [ 6] white-gray (candidate face) */
    0xFF0000FFu, /* [ 7] red (single/wide AF point) */
    0xDCC855FFu, /* [ 8] warm gold */
    0xD8D8D8FFu, /* [ 9] light gray */
    0xC8C8C8FFu, /* [10] mid gray */
    0x00B4FFFFu, /* [11] VIVID ELECTRIC SKY-BLUE (#00B4FF) for Recognized VIP! */
    0xF7D723FFu, /* [12] Nikon yellow #F7D723 */
    0xD2D2D2FFu, /* [13] light gray */
    0x00000080u, /* [14] half-black */
    0xFFFFFFFFu, /* [15] white */
    0x330000FFu, /* [16] dark red */
    0x2F0000FFu, /* [17] dark red */
    0x000000CCu, /* [18] dark overlay */
    0xFFFFFF33u, /* [19] translucent white */
    0x3F0000B3u, /* [20] night semi-red */
    0x003F00FFu, /* [21] night green */
    0x3F3F00FFu, /* [22] night yellow */
    0x202020FFu, /* [23] night gray */
    0x000000FFu, /* [24] night black */
    0x363636FFu, /* [25] night white-gray */
    0x3F0000FFu, /* [26] night red */
    0x373215FFu, /* [27] night gold */
    0x000000FFu, /* [28] night black */
    0xFFFFFFFFu, /* [29] white */
    0x002D3FFFu, /* [30] NIGHT SKY-BLUE (1/4-brightness #00B4FF) for Recognized VIP! */
};

const uint32_t *z8_fp_plane3_clut_c(void) {
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    /* Only fall back to stock ROM CLUT once SAFE.FLAG / No-Card bypass is explicitly latched;
     * during early boot before CPU2 finishes probing the card (magic==0), pre-load our table
     * whose 29 stock entries [0..10,12..29] are bit-identical to 0x44B7BCD8 while slots [11]
     * and [30] carry Vivid/Night Sky-Blue ready from frame 0! */
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC &&
        __atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE) != 0u) {
#ifdef V71R7_HOST_TEST
        return k_z8_plane3_clut;
#else
        return (const uint32_t *)(uintptr_t)UINT64_C(0x44B7BCD8);
#endif
    }
    volatile Z8AiUiState *u = z8_ai_ui_state();
    __atomic_fetch_add(&u->fp_blue_clut_hits, 1u, __ATOMIC_RELAXED);
    return k_z8_plane3_clut;
}

/* Expose whether current Photo AF-Area + Subject Detection allows L/R multi-person face switching */
BB_R124_SECTION uint32_t z8_fp_af_area_supports_lr_select(void) {
    uint8_t af_area = 0xFFu, subj_det = 0xFFu;
    return (uint32_t)bb_read_af_area_and_subj(&af_area, &subj_det);
}

BB_R124_SECTION static void bb_publish_af_area_info(volatile Z8EnrollSharedBlock *sh) {
    if (!sh) return;
    uint8_t af_area = 0xFFu, subj_det = 0xFFu;
    int lr_avail = bb_read_af_area_and_subj(&af_area, &subj_det);
    uint32_t packed = z8_enroll_pack_af_area_info(af_area, subj_det, lr_avail);
    __atomic_store_n(&sh->af_area_info, packed, __ATOMIC_RELEASE);
}

/* Internal mode: 0 = stock, 1 = Case B VIP (yellow->blue), 2 = Case A Enroll Ready (yellow+AF-C red->blue) */
BB_R124_SECTION static int fp_plane3_blue_mode(void) {
    if (z8_nf_is_safe_bypass()) return 0;
    if (z8_p0_guide_is_active() || z8_p0_direct_is_active()) return 0;
    const volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) != Z8_AI_UI_STATE_MAGIC) return 0;

    /* Case A: On-camera enrollment framing lock -> Blue box confirms face ready!
     * Mode 2 also recolors AF-C active half-press RED eye boxes (CLUT 7/1, night 26/20) to Sky-Blue!
     * r124: Align Blue-Box strictly to worker's locked/selected enroll target gid (or its Head<->Face
     * matched Nikon ss_gid) so multi-person scenes NEVER paint the wrong person's box Sky-Blue! */
    uint32_t es = __atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE);
    if ((es == Z8_ENROLL_ARMED || es == Z8_ENROLL_CAPTURING || es == Z8_ENROLL_EXTRACTING) &&
        __atomic_load_n(&u->enroll_face_ready, __ATOMIC_ACQUIRE) == Z8_ENROLL_FACE_READY) {
        if (z8_ai_ui_r124_feat_enabled(u, Z8_ENROLL_R124_FEAT_MULTI_LOCK)) {
            uint32_t tgt = __atomic_load_n(&u->af_reserved[Z8_AI_AF_RES_ENROLL_TARGET], __ATOMIC_ACQUIRE);
            uint8_t  pub_seq = (uint8_t)((tgt >> 24u) & 0xFFu);
            if (pub_seq != 0u) {
                uint8_t tgt_flags = z8_ai_enroll_target_flags(tgt);
                if ((tgt_flags & Z8_ENROLL_TGT_READY_BLUE) == 0u) {
                    return 0;
                }
                int32_t ss_gid = bb_read_ss_selected_gid();
                if (ss_gid >= 0) {
                    int32_t locked_gid     = (int32_t)z8_ai_enroll_target_gid(tgt);
                    int32_t matched_ss_gid = (int32_t)z8_ai_enroll_target_matched_ss_gid(tgt);
                    if (locked_gid < 0) return 0;
                    int exact_ok = (ss_gid == locked_gid);
                    int split_ok = (matched_ss_gid >= 0 && ss_gid == matched_ss_gid);
                    if (!exact_ok && !split_ok) {
                        return 0; /* Nikon primary box is on a different subject -> do NOT paint Blue! */
                    }
                }
            }
        }
        return 2;
    }

    /* Case B: Recognized Registered VIP active in Face Priority REID mode */
    if (__atomic_load_n(&u->fp_blue_box_on, __ATOMIC_ACQUIRE) == 0u) return 0;
    if (__atomic_load_n(&u->fp_active_vip_blue, __ATOMIC_ACQUIRE) == 0u) return 0;
    const volatile z8_faceprio_state_t *fp = ai_fp_state();
    if (!fp || fp->magic != Z8_FACEPRIO_STATE_MAGIC) return 0;
    if (fp->mode != Z8_FP_MODE_REID || fp->hyst_active_gid < 0) return 0;
    int32_t vip_gid = u->fp_active_vip_gid;
    if (vip_gid < 0 || fp->hyst_active_gid != vip_gid) return 0;
    /* Never paint a different subject's primary yellow focus box sky-blue!
     * r126 Route C1: When a pure FaceInd VIP (no HeadInd) is promoted via Hook A1 ->
     * 0x40FF8174 (without cmd=6 / SS+0x1C08 mutation), allow Sky-Blue ONLY if SubjectDb
     * itself confirms that the active selection_rank==PRIMARY group IS vip_gid! */
    int32_t ss_gid = bb_read_ss_selected_gid();
    if (ss_gid >= 0 && ss_gid != vip_gid) {
        const z8_subject_db_t *db = bb_read_subject_db();
        int db_pri_is_vip = 0;
        if (db) {
            for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                const z8_subject_group_t *grp = &db->groups[g];
                if (grp->state == Z8_SUBJ_STATE_ACTIVE &&
                    grp->all_parts_expired == 0u &&
                    grp->selection_rank == Z8_RANK_PRIMARY) {
                    if (grp->group_id == vip_gid) db_pri_is_vip = 1;
                    break;
                }
            }
        }
        if (!db_pri_is_vip) {
            /* SS may still name a vanished group on re-entry. Only allow a
             * fresh identity and a single unambiguous human. Spatial binding
             * below still has to find the matching native box. */
            if (!db || fp->reid_out.matched_gid != vip_gid ||
                fp->reid_out.matched_person != u->fp_active_vip_person ||
                (uint32_t)(db->frame_id - fp->reid_out.matched_frame_id) > 6u) return 0;
            int found = 0;
            for (unsigned g=0; g<Z8_MAX_GROUPS; ++g) {
                const z8_subject_group_t *v=&db->groups[g];
                if (v->state!=Z8_SUBJ_STATE_ACTIVE || v->all_parts_expired) continue;
                if (v->group_id==ss_gid) return 0;
                if (v->part_slot[Z8_CAT_FACE_IND]<0 && v->part_slot[Z8_CAT_HEAD_IND]<0) continue;
                if (v->group_id!=vip_gid || found) return 0;
                found=1;
            }
            if (!found) return 0;
        }
    }
    return 1;
}

int z8_fp_plane3_should_be_blue(void) {
    return fp_plane3_blue_mode() != 0 ? 1 : 0;
}

static inline uint32_t map_box_color_to_blue(uint32_t c, int mode) {
    (void)mode;
    /* r109 ROM-verified Z8 C3.11 0x42AC0508 AF-box color state matrix:
     *   - Primary Auto-Area/Wide-Area standby eye/face box = state 5 -> CLUT [6] WHITE (Night [25])
     *   - Primary AF-C half-press tracking eye/face box    = state 6 -> CLUT [7]/[1] RED (Night [26]/[20])
     *   - Primary tracking-lock / legacy yellow box        = CLUT [3]/[8]/[12] YELLOW (Night [22]/[27])
     *   - Secondary unselected faces/eyes (0x403862d8)     = state 4 -> CLUT [4] GRAY (Night [23]) -> UNTOUCHED!
     *   - AF-S in-focus lock                               = CLUT [2] GREEN (Night [21]) -> UNTOUCHED!
     *   - Black outline                                    = CLUT [5] / [24] -> UNTOUCHED! */
    if (c == 3u || c == 6u || c == 8u || c == 12u || c == 7u || c == 1u) {
        return 11u; /* Day Active Box/Arrow -> Vivid Electric Sky-Blue (#00B4FF) */
    }
    if (c == 22u || c == 25u || c == 27u || c == 26u || c == 20u) {
        return 30u; /* Night Active Box/Arrow -> Night Sky-Blue (#002D3F) */
    }
    return c;
}

BB_R126_RC_SECTION static int bb_photo_wide(void) {
    uint8_t area;
    bb_read_af_area_and_subj(&area, NULL);
    return area == Z8_SETDB_AF_AREA_WIDE_S || area == Z8_SETDB_AF_AREA_WIDE_L ||
           area == Z8_SETDB_AF_AREA_WIDE_C1 || area == Z8_SETDB_AF_AREA_WIDE_C2;
}

/* Non-destructive save-and-restore Plane 3 subject-switch arrows (◀ ▶ ▲ ▼) at
 * *(uint8_t **)(af_frame + 0x28): flags at +0..+3, fill CLUT words at +36..+48,
 * black outline CLUT words at +52..+64 (verified from 0x40381CC4 & 0x403826E0). */
void z8_fp_plane3_arrow_recolor_apply(void *af_frame, uint8_t saved_arrows[4],
                                      uint8_t *out_arrow_mask) {
    *out_arrow_mask = 0u;
    if (!af_frame || !ai_valid_ram_ptr((uintptr_t)af_frame, 0x40u)) return;
    int blue_mode = fp_plane3_blue_mode();
    /* Wide arrows belong to the area layer, not the matched face record. */
    if (!blue_mode || bb_photo_wide()) return;

    uintptr_t arrow_va = *(const uintptr_t *)((const uint8_t *)af_frame + 0x28u);
    if (!ai_valid_ram_ptr(arrow_va, 68u)) return;
    uint8_t *arr = (uint8_t *)arrow_va;
    uint8_t mask = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint32_t *cp = (uint32_t *)(arr + 36u + i * 4u);
        uint32_t orig = *cp;
        saved_arrows[i] = (uint8_t)(orig & 0xFFu);
        if (arr[i] == 0u) continue;
        uint32_t nxt = map_box_color_to_blue(orig & 0xFFFFu, blue_mode);
        if (nxt != (orig & 0xFFFFu)) {
            *cp = (orig & 0xFFFF0000u) | nxt;
            mask |= (uint8_t)(1u << i);
        }
    }
    *out_arrow_mask = mask;
}

void z8_fp_plane3_arrow_recolor_restore(void *af_frame, const uint8_t saved_arrows[4],
                                        uint8_t arrow_mask) {
    if (!af_frame || arrow_mask == 0u || !ai_valid_ram_ptr((uintptr_t)af_frame, 0x40u)) return;
    uintptr_t arrow_va = *(const uintptr_t *)((const uint8_t *)af_frame + 0x28u);
    if (!ai_valid_ram_ptr(arrow_va, 68u)) return;
    uint8_t *arr = (uint8_t *)arrow_va;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if ((arrow_mask & (1u << i)) == 0u) continue;
        uint32_t *cp = (uint32_t *)(arr + 36u + i * 4u);
        *cp = (*cp & 0xFFFF0000u) | (uint32_t)saved_arrows[i];
    }
}

/* 4.63: Unique Spatial Blue-Box Binding (.ai_ext.bb463 -> .ai_ext bank, 0 B .ai_core growth!).
 * Hard invariant: selects AT MOST ONE OSD box spatially bound to the unique target_gid
 * (Tier 3 Eye > Tier 2 Face > Tier 1 Head), excludes outer Wide-Area AF frames, fail-closed (-1). */
typedef struct bb_disp_rect {
    int32_t x, y, w, h, cx, cy;
    uint8_t valid;
} bb_disp_rect_t;

typedef struct bb_proj_ctx {
    const z8_subject_db_t *db;
    int32_t cv_w, cv_h, off_x, off_y, act_w, act_h;
} bb_proj_ctx_t;

static inline int32_t bb_i32_abs(int32_t v) { return (v < 0) ? -v : v; }

BB_AIEXT_SECTION static void bb_project_part_to_disp(
    const bb_proj_ctx_t      *pc,
    const z8_subject_group_t *grp,
    uint32_t                  cat,
    bb_disp_rect_t           *out
) {
    if (!grp || out->valid) return;
    int8_t slot = grp->part_slot[cat];
    if (slot < 0 || (uint32_t)slot >= Z8_MAX_PARTS_PER_CAT) return;
    const z8_subject_part_t *p = &pc->db->banks[cat].parts[(uint32_t)slot];
    if (p->state != Z8_SUBJ_STATE_ACTIVE || p->expired_flag != 0u) return;
    z8_rect16_t r = z8_part_get_rect(p);
    if (r.w <= 0 || r.h <= 0) return;

    int32_t dw  = ((int32_t)r.w * pc->act_w + (pc->cv_w >> 1)) / pc->cv_w;
    int32_t dh  = ((int32_t)r.h * pc->act_h + (pc->cv_h >> 1)) / pc->cv_h;
    if (dw < 4) dw = 4;
    if (dh < 4) dh = 4;
    int32_t dcx = pc->off_x + ((int32_t)r.x * pc->act_w + (pc->cv_w >> 1)) / pc->cv_w;
    int32_t dcy = pc->off_y + ((int32_t)r.y * pc->act_h + (pc->cv_h >> 1)) / pc->cv_h;
    out->x     = dcx - (dw >> 1);
    out->y     = dcy - (dh >> 1);
    out->w     = dw;
    out->h     = dh;
    out->cx    = dcx;
    out->cy    = dcy;
    out->valid = 1u;
}

/* Keep the geometry helper in ai_core so the shared face_ux_grid
 * bank also fits the AF-HD layout with the wide-area checks. */
static __attribute__((noinline)) int bb_match_face_or_head(
    int32_t bx, int32_t by, int32_t bw, int32_t bh,
    int32_t bcx, int32_t bcy, const bb_disp_rect_t *ref, int32_t *out_dist
) {
    if (!ref->valid) return 0;
    if (bx > ref->x + ref->w || ref->x > bx + bw ||
        by > ref->y + ref->h || ref->y > by + bh) return 0;
    int32_t px = ((ref->w >> 1) > 24) ? (ref->w >> 1) : 24;
    int32_t py = ((ref->h >> 1) > 24) ? (ref->h >> 1) : 24;
    if (bcx < ref->x - px || bcx > ref->x + ref->w + px ||
        bcy < ref->y - py || bcy > ref->y + ref->h + py) return 0;
    *out_dist = bb_i32_abs(bcx - ref->cx) + bb_i32_abs(bcy - ref->cy) +
                ((bb_i32_abs(bw - ref->w) + bb_i32_abs(bh - ref->h)) >> 1);
    return 1;
}

/* C3.11: 0x40381810 selects the renderer. Only modes 2/3 and the
 * inline tail of mode 7 reach the individual outline path (0x403840b4).
 * Mode 7 starts after the last empty XY/WH separator, at least index 1
 * (0x40383e40..7c, 0x40384084). Never tint the area/fill pass. */
BB_R126_RC_SECTION static uint32_t bb_wide_first_outline(
    uint32_t mode, const uint8_t *base, uint32_t cnt
) {
    if (mode == 2u || mode == 3u) return 0u;
    if (mode != 7u) return cnt;
    while (cnt > 1u) {
        const uint32_t *r = (const uint32_t *)(const void *)(base + (cnt - 1u) * 16u);
        if (!(r[1] | r[2])) break;
        --cnt;
    }
    return cnt;
}

BB_R124_SECTION static int bb_match_portrait_eye_fallback(
    const bb_disp_rect_t *face, int32_t bcx, int32_t bcy, int32_t *out_dist
) {
    uint8_t rot = bb_read_camera_rot_mode();
    if (rot == 0u) {
        if (bcx >= face->x && bcx <= face->x + face->w &&
            bcy >= face->y && bcy <= face->y + (face->h * 7) / 10) {
            *out_dist = bb_i32_abs(bcx - face->cx) +
                        bb_i32_abs(bcy - (face->y + (face->h * 35) / 100)) + 16;
            return 1;
        }
        return 0;
    }
    if (bcy >= face->y && bcy <= face->y + face->h) {
        int32_t x_lo = (rot == 2u) ? (face->x + (face->w * 3) / 10) : face->x;
        int32_t x_hi = (rot == 2u) ? (face->x + face->w) : (face->x + (face->w * 7) / 10);
        if (bcx >= x_lo && bcx <= x_hi) {
            int32_t ref_x = face->x + (face->w * ((rot == 2u) ? 65 : 35)) / 100;
            *out_dist = bb_i32_abs(bcx - ref_x) + bb_i32_abs(bcy - face->cy) + 16;
            return 1;
        }
    }
    return 0;
}

BB_R113_SECTION static int32_t bb_spatial_pick_target_box(
    const uint8_t *f,
    const uint8_t *base,
    uint32_t       cnt,
    int            blue_mode
) {
    const volatile Z8AiUiState *u = z8_ai_ui_state();
    int32_t target_gid = -1;
    int32_t split_gid  = -1;

    if (blue_mode == 1) {
        const volatile z8_faceprio_state_t *fp = ai_fp_state();
        if (!fp || fp->magic != Z8_FACEPRIO_STATE_MAGIC || fp->mode != Z8_FP_MODE_REID) return -1;
        int32_t vip_gid = u->fp_active_vip_gid;
        if (vip_gid < 0 || fp->hyst_active_gid != vip_gid) return -1;
        target_gid = vip_gid;
    } else if (blue_mode == 2) {
        uint32_t tgt = __atomic_load_n(&u->af_reserved[Z8_AI_AF_RES_ENROLL_TARGET], __ATOMIC_ACQUIRE);
        if (((tgt >> 24u) & 0xFFu) != 0u) {
            if ((z8_ai_enroll_target_flags(tgt) & Z8_ENROLL_TGT_READY_BLUE) == 0u) return -1;
            int32_t lg = (int32_t)z8_ai_enroll_target_gid(tgt);
            int32_t mg = (int32_t)z8_ai_enroll_target_matched_ss_gid(tgt);
            target_gid = (lg >= 0) ? lg : mg;
            if (lg >= 0 && mg >= 0 && mg != lg) split_gid = mg;
        } else {
            target_gid = bb_read_ss_selected_gid();
        }
        if (target_gid < 0) return -1;
    } else {
        return -1;
    }

    int32_t disp_w = (int32_t)*(const int16_t *)(f + 0x0Cu);
    int32_t disp_h = (int32_t)*(const int16_t *)(f + 0x0Eu);
    if (disp_w < 320 || disp_w > 4096 || disp_h < 240 || disp_h > 2160) return -1;

    bb_proj_ctx_t pc;
    pc.db = bb_read_subject_db();
    if (!pc.db) return -1;
    pc.cv_w = 384; pc.cv_h = 256;
    bb_read_cv_dims(&pc.cv_w, &pc.cv_h);
    if (pc.cv_w < 64 || pc.cv_h < 64) return -1;

    const z8_subject_group_t *grp = (const z8_subject_group_t *)0;
    const z8_subject_group_t *gs  = (const z8_subject_group_t *)0;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *cand = &pc.db->groups[g];
        if (cand->state != Z8_SUBJ_STATE_ACTIVE || cand->all_parts_expired != 0u) continue;
        if (cand->group_id == target_gid) grp = cand;
        else if (split_gid >= 0 && cand->group_id == split_gid) gs = cand;
    }
    if (!grp && !gs) return -1;

    /* Pure 32-bit exact aspect-preserving projection (disp_w*cv_h <= 16.7M, *50 <= 838M < INT32_MAX).
     * In NFP Open Gate 3:2 video (og_flag == 1), CV stays 384x216 over the full 3:2 display
     * with zero top/bottom letterbox bars -> suppress phantom vertical letterbox when lhs < rhs. */
    int32_t lhs  = disp_w * pc.cv_h;
    int32_t rhs  = disp_h * pc.cv_w;
    int32_t diff = bb_i32_abs(lhs - rhs);
    pc.act_w = disp_w; pc.act_h = disp_h; pc.off_x = 0; pc.off_y = 0;
    if (!(bb_is_open_gate_3x2() && lhs < rhs) && diff * 50 > lhs) {
        if (lhs < rhs) {
            pc.act_h = (lhs + (pc.cv_w >> 1)) / pc.cv_w;
            if (pc.act_h < 1) pc.act_h = 1;
            pc.off_y = (disp_h - pc.act_h) >> 1;
        } else {
            pc.act_w = (rhs + (pc.cv_h >> 1)) / pc.cv_h;
            if (pc.act_w < 1) pc.act_w = 1;
            pc.off_x = (disp_w - pc.act_w) >> 1;
        }
    }

    static const uint8_t k_cats[4] = {
        (uint8_t)Z8_CAT_LEYE_IND, (uint8_t)Z8_CAT_REYE_IND,
        (uint8_t)Z8_CAT_FACE_IND, (uint8_t)Z8_CAT_HEAD_IND
    };
    bb_disp_rect_t dr[4];
    memset(dr, 0, sizeof(dr));
    for (uint32_t k = 0u; k < 4u; ++k) {
        bb_project_part_to_disp(&pc, grp, k_cats[k], &dr[k]);
        if (gs && (!grp || k == 3u)) bb_project_part_to_disp(&pc, gs, k_cats[k], &dr[k]);
    }
    if (!dr[0].valid && !dr[1].valid && !dr[2].valid && !dr[3].valid) return -1;

    int32_t max_tw = 0, max_th = 0;
    for (uint32_t k = 2u; k < 4u; ++k) {
        if (dr[k].valid) {
            if (dr[k].w > max_tw) max_tw = dr[k].w;
            if (dr[k].h > max_th) max_th = dr[k].h;
        }
    }

    int wide = bb_photo_wide();
    uint32_t first = wide ? bb_wide_first_outline(*(const uint32_t *)f, base, cnt) : 0u;
    int32_t best_i = -1, best_tier = 0, best_dist = 0x7FFFFFFF;
    for (uint32_t i = first; i < cnt; ++i) {
        const uint8_t *rec = base + i * 16u;
        uint32_t c = (*(const uint32_t *)(void *)(rec + 0x0Cu)) & 0xFFFFu;
        if (map_box_color_to_blue(c, blue_mode) == c) continue;

        int32_t bx = (int32_t)*(const int16_t *)(void *)(rec + 0x04u);
        int32_t by = (int32_t)*(const int16_t *)(void *)(rec + 0x06u);
        int32_t bw = (int32_t)*(const int16_t *)(void *)(rec + 0x08u);
        int32_t bh = (int32_t)*(const int16_t *)(void *)(rec + 0x0Au);
        if (bw <= 0 || bh <= 0) continue;
        if (wide) {
            /* Preserve Nikon red even at idle. Reject zero or oversized strokes
             * after the renderer's even rounding (0x40384228..50). */
            int32_t stroke = *(const int16_t *)(const void *)rec;
            if (c == 1u || c == 7u || c == 20u || c == 26u || stroke <= 0 ||
                2 * (stroke + (stroke & 1)) >= (bw < bh ? bw : bh)) continue;
        }
        if (bw > (disp_w * 3) / 4 || bh > (disp_h * 3) / 4) continue;
        if (max_tw > 0 && (bw > max_tw * 2 + 48 || bh > max_th * 2 + 48)) continue;
        if (max_tw == 0) {
            int32_t mew = (dr[0].valid && (!dr[1].valid || dr[0].w >= dr[1].w)) ? dr[0].w : dr[1].w;
            if (mew > 0 && bw > mew * 6 + 96) continue;
        }

        int32_t bcx = bx + (bw >> 1), bcy = by + (bh >> 1);
        int32_t tier = 0, dist = 0x7FFFFFFF;
        const bb_disp_rect_t *face = &dr[2];
        int eye_sized = face->valid ? (bw <= (face->w * 3) / 4 && bh <= (face->h * 3) / 4) : 1;

        for (uint32_t ei = 0u; ei < 2u; ++ei) {
            const bb_disp_rect_t *er = &dr[ei];
            if (!er->valid || !eye_sized) continue;
            if (!face->valid && (bw > er->w * 3 + 24 || bh > er->h * 3 + 24)) continue;
            int32_t ep_x = ((er->w >> 1) > 16) ? (er->w >> 1) : 16;
            int32_t ep_y = ((er->h >> 1) > 16) ? (er->h >> 1) : 16;
            if (bx <= er->x + er->w + ep_x && er->x - ep_x <= bx + bw &&
                by <= er->y + er->h + ep_y && er->y - ep_y <= by + bh) {
                int32_t d = bb_i32_abs(bcx - er->cx) + bb_i32_abs(bcy - er->cy);
                if (tier < 3 || d < dist) { tier = 3; dist = d; }
            }
        }
        if (tier == 0 && face->valid && eye_sized &&
            bb_match_portrait_eye_fallback(face, bcx, bcy, &dist)) {
            tier = 3;
        }
        if (tier == 0 && bb_match_face_or_head(bx, by, bw, bh, bcx, bcy, face, &dist)) {
            tier = 2;
        }
        if (tier == 0 && bb_match_face_or_head(bx, by, bw, bh, bcx, bcy, &dr[3], &dist)) {
            tier = 1;
        }
        if (tier > best_tier || (tier == best_tier && tier > 0 && dist < best_dist)) {
            best_tier = tier; best_dist = dist; best_i = (int32_t)i;
        }
    }
    return best_i;
}

/* Non-destructive save-and-restore Plane 3 AF box wrapper (called from 0x40380A9C).
 * 4.63: Strictly recolors AT MOST ONE spatially-bound box for the unique target_gid
 * (fail-closed if SubjectDb/display geometry unavailable or no spatial match!),
 * then restores the caller's original buffers untouched before returning! */
void z8_fp_plane3_box_recolor_apply(void *af_frame, uint8_t saved_colors[32],
                                    uint32_t *out_count, uint32_t *out_is_inline,
                                    uint32_t *out_changed) {
    *out_count     = 0u;
    *out_is_inline = 0u;
    *out_changed   = 0u;
    if (!af_frame || !ai_valid_ram_ptr((uintptr_t)af_frame, 0x40u)) return;
    int blue_mode = fp_plane3_blue_mode();
    if (!blue_mode) return;

    uint8_t *f = (uint8_t *)af_frame;
    uint32_t draw_mode = *(const uint32_t *)(f + 0x00u);
    uint16_t cnt       = *(const uint16_t *)(f + 0x20u);
    if (cnt == 0u || cnt > 32u) return;

    uint8_t *base = (uint8_t *)0;
    uint32_t is_inl = 0u;
    if (draw_mode == 7u) {
        base   = f + 0x38u;
        is_inl = 1u;
    } else {
        uintptr_t arr_va = *(const uintptr_t *)(f + 0x18u);
        if (!ai_valid_ram_ptr(arr_va, (uint32_t)cnt * 16u)) return;
        base   = (uint8_t *)arr_va;
        is_inl = 0u;
    }

    *out_is_inline = is_inl;
    *out_count     = cnt;
    for (uint32_t i = 0u; i < (uint32_t)cnt; ++i) {
        uint32_t orig = *(const uint32_t *)(void *)(base + i * 16u + 0x0Cu);
        saved_colors[i] = (uint8_t)(orig & 0xFFu);
    }

    int32_t best_i = bb_spatial_pick_target_box(f, base, (uint32_t)cnt, blue_mode);
    if (best_i < 0 || (uint32_t)best_i >= (uint32_t)cnt) return;

    uint32_t *cp   = (uint32_t *)(void *)(base + (uint32_t)best_i * 16u + 0x0Cu);
    uint32_t  orig = *cp;
    uint32_t  nxt  = map_box_color_to_blue(orig & 0xFFFFu, blue_mode);
    if (nxt == (orig & 0xFFFFu)) return;

    *cp = (orig & 0xFFFF0000u) | nxt;
    *out_changed = 1u;

    volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC) {
        uint32_t cur_f = __atomic_load_n(&u->fp_blue_recolor_frames, __ATOMIC_RELAXED);
        __atomic_store_n(&u->fp_blue_recolor_frames, cur_f + 1u, __ATOMIC_RELAXED);
    }
}

void z8_fp_plane3_box_recolor_restore(void *af_frame, const uint8_t saved_colors[32],
                                      uint32_t count, uint32_t is_inline) {
    if (!af_frame || count == 0u || count > 32u) return;
    uint8_t *f = (uint8_t *)af_frame;
    if (is_inline) {
        for (uint32_t i = 0u; i < count; ++i) {
            uint32_t *cp = (uint32_t *)(f + 0x44u + i * 16u);
            *cp = (*cp & 0xFFFFFF00u) | (uint32_t)saved_colors[i];
        }
    } else {
        uintptr_t arr_va = *(const uintptr_t *)(f + 0x18u);
        if (!ai_valid_ram_ptr(arr_va, count * 16u)) return;
        uint8_t *arr = (uint8_t *)arr_va;
        for (uint32_t i = 0u; i < count; ++i) {
            uint32_t *cp = (uint32_t *)(arr + i * 16u + 0x0Cu);
            *cp = (*cp & 0xFFFFFF00u) | (uint32_t)saved_colors[i];
        }
    }
}

/* r126 Route C Layer C2: Non-destructive save-and-restore Plane 3 Sky-Blue box overlay for
 * extreme-range FPDV Direct-View VIPs (gid = -2/-3/-4 not yet in SubjectDb, or strictly higher
 * priority than an in-DB VIP). Runs inside .filmsim.r126.bb (0 B in .ai_core/.ai_ext/.face_vault!). */
typedef struct z8_fp_p3_c2_save {
    uint8_t  active;
    uint8_t  is_inline;
    uint16_t count;
    uint32_t slot0_words[4];
    uint8_t  saved_colors[32];
    uint32_t demoted_mask;
} z8_fp_p3_c2_save_t;

BB_R126_RC_SECTION int z8_fp_plane3_fpdv_overlay_apply(
    void *af_frame, z8_fp_p3_c2_save_t *save
) {
    if (!save) return 0;
    save->active       = 0u;
    save->is_inline    = 0u;
    save->count        = 0u;
    save->demoted_mask = 0u;

    if (!af_frame || !ai_valid_ram_ptr((uintptr_t)af_frame, 0x40u)) return 0;
    if (z8_nf_is_safe_bypass()) return 0;
    if (z8_p0_guide_is_active() || z8_p0_direct_is_active()) return 0;

    volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) != Z8_AI_UI_STATE_MAGIC) return 0;
    if (__atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE) != Z8_ENROLL_IDLE) return 0;
    if (__atomic_load_n(&u->fp_blue_box_on, __ATOMIC_ACQUIRE) == 0u) return 0;

    const volatile z8_faceprio_state_t *fp = ai_fp_state();
    if (!fp || fp->magic != Z8_FACEPRIO_STATE_MAGIC) return 0;
    if (fp->mode != Z8_FP_MODE_REID) return 0;
    if (fp->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] != 0u) return 0;
    /* Wide S/L/C1/C2 own slot 0 in both standby and AF-C. A DV hit
     * must not resize that layer or demote the other native boxes. */
    uint8_t area;
    if (!bb_read_af_area_and_subj(&area, NULL) || area != Z8_SETDB_AF_AREA_AUTO) return 0;

    const volatile z8_fp_dv_mbox_t *dvm = bb_read_dv_mbox();
    if (!dvm) return 0;
    z8_fp_dv_mbox_t dm;
    int dm_ok = 0;
    for (uint32_t t = 0u; t < 2u; ++t) {
        uint32_t s1 = __atomic_load_n(&dvm->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) continue;
        const volatile uint32_t *sw = (const volatile uint32_t *)(uintptr_t)dvm;
        uint32_t *dw = (uint32_t *)(void *)&dm;
        for (uint32_t k = 0u; k < (uint32_t)(sizeof(dm) / 4u); ++k) dw[k] = sw[k];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (s1 == __atomic_load_n(&dvm->seq, __ATOMIC_ACQUIRE)) {
            dm_ok = 1;
            break;
        }
    }
    if (!dm_ok || dm.magic != Z8_FP_DV_MBOX_MAGIC || dm.active != 1u ||
        dm.person_idx < 0 || dm.prio_rank >= 16u || dm.w < 8 || dm.h < 8) {
        return 0;
    }

    /* Rendering requires a recent positive observation even if the CV clock stalls. */
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    uint32_t cur_ep = (c && __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC)
                    ? __atomic_load_n(&c->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE)
                    : 0u;
    if (dm.birth_epoch != cur_ep) return 0;

    const z8_subject_db_t *db = bb_read_subject_db();
    if (!db || db->frame_id == 0u) return 0;
    int32_t age = (int32_t)(db->frame_id - dm.frame_id);
    if (age < -2 || age > Z8_FP_DV_COORD_MAX_AGE || dm.miss_streak || !dm.ts_us ||
        ai_now_us() - dm.ts_us > UINT64_C(100000)) return 0;

    /* Yield to any in-DB VIP of equal or higher priority already handled by A0b / Route C1 */
    if (fp->hyst_active_gid >= 0 &&
        __atomic_load_n(&u->fp_active_vip_blue, __ATOMIC_ACQUIRE) != 0u &&
        u->fp_active_vip_gid == fp->hyst_active_gid &&
        u->fp_active_vip_rank <= (uint32_t)dm.prio_rank) {
        return 0;
    }

    uint8_t *f = (uint8_t *)af_frame;
    uint32_t draw_mode = *(const uint32_t *)(f + 0x00u);
    uint16_t cnt       = *(const uint16_t *)(f + 0x20u);
    if (cnt == 0u || cnt > 32u) return 0;

    int32_t disp_w = (int32_t)*(const int16_t *)(f + 0x0Cu);
    int32_t disp_h = (int32_t)*(const int16_t *)(f + 0x0Eu);
    if (disp_w < 160 || disp_w > 4096 || disp_h < 120 || disp_h > 4096) return 0;

    uint8_t *base = (uint8_t *)0;
    uint8_t  is_inl = 0u;
    if (draw_mode == 7u) {
        base   = f + 0x38u;
        is_inl = 1u;
    } else {
        uintptr_t arr_va = *(const uintptr_t *)(f + 0x18u);
        if (!ai_valid_ram_ptr(arr_va, (uint32_t)cnt * 16u)) return 0;
        base   = (uint8_t *)arr_va;
        is_inl = 0u;
    }

    int32_t cv_w = 384, cv_h = 256;
    bb_read_cv_dims(&cv_w, &cv_h);
    int32_t bw  = ((int32_t)dm.w * disp_w + (cv_w >> 1)) / cv_w;
    int32_t bh  = ((int32_t)dm.h * disp_h + (cv_h >> 1)) / cv_h;
    if (bw < 16) bw = 16;
    if (bh < 16) bh = 16;
    if (bw > disp_w) bw = disp_w;
    if (bh > disp_h) bh = disp_h;
    int32_t bcx = ((int32_t)dm.cx * disp_w + (cv_w >> 1)) / cv_w;
    int32_t bcy = ((int32_t)dm.cy * disp_h + (cv_h >> 1)) / cv_h;
    int32_t bx  = bcx - (bw >> 1);
    int32_t by  = bcy - (bh >> 1);
    if (bx < 0) bx = 0;
    if (by < 0) by = 0;
    if (bx + bw > disp_w) bx = disp_w - bw;
    if (by + bh > disp_h) by = disp_h - bh;

    uint32_t *s0 = (uint32_t *)(void *)base;
    for (uint32_t k = 0u; k < 4u; ++k) save->slot0_words[k] = s0[k];

    uint32_t orig_c0 = save->slot0_words[3] & 0xFFFFu;
    int is_night = (orig_c0 >= 20u && orig_c0 <= 29u) ? 1 : 0;
    uint32_t blue_clut = is_night ? 30u : 11u;
    uint32_t gray_clut = is_night ? 23u : 4u;

    /* Demote any other primary-colored bystander box to secondary gray during draw */
    for (uint32_t i = 1u; i < (uint32_t)cnt; ++i) {
        uint32_t *cp = (uint32_t *)(void *)(base + i * 16u + 0x0Cu);
        uint32_t orig = *cp;
        save->saved_colors[i] = (uint8_t)(orig & 0xFFu);
        uint32_t low = orig & 0xFFFFu;
        if (map_box_color_to_blue(low, 1) != low) {
            *cp = (orig & 0xFFFF0000u) | gray_clut;
            save->demoted_mask |= (1u << i);
        }
    }

    /* Replace slot 0 (16 B) with display-mapped FPDV VIP box + Sky-Blue CLUT 11/30 */
    *(int16_t *)(void *)(base + 0x04u)  = (int16_t)bx;
    *(int16_t *)(void *)(base + 0x06u)  = (int16_t)by;
    *(int16_t *)(void *)(base + 0x08u)  = (int16_t)bw;
    *(int16_t *)(void *)(base + 0x0Au)  = (int16_t)bh;
    *(uint32_t *)(void *)(base + 0x0Cu) = (save->slot0_words[3] & 0xFFFF0000u) | blue_clut;

    save->active    = 1u;
    save->is_inline = is_inl;
    save->count     = cnt;
    __atomic_fetch_add(&u->fp_blue_recolor_frames, 1u, __ATOMIC_RELAXED);
    return 1;
}

BB_R126_RC_SECTION void z8_fp_plane3_fpdv_overlay_restore(
    void *af_frame, const z8_fp_p3_c2_save_t *save
) {
    if (!af_frame || !save || save->active == 0u || save->count == 0u || save->count > 32u) return;
    uint8_t *f = (uint8_t *)af_frame;
    uint8_t *base = (uint8_t *)0;
    if (save->is_inline) {
        base = f + 0x38u;
    } else {
        uintptr_t arr_va = *(const uintptr_t *)(f + 0x18u);
        if (!ai_valid_ram_ptr(arr_va, (uint32_t)save->count * 16u)) return;
        base = (uint8_t *)arr_va;
    }
    for (uint32_t i = 1u; i < (uint32_t)save->count; ++i) {
        if ((save->demoted_mask & (1u << i)) == 0u) continue;
        uint32_t *cp = (uint32_t *)(void *)(base + i * 16u + 0x0Cu);
        *cp = (*cp & 0xFFFF0000u) | (uint32_t)save->saved_colors[i];
    }
    uint32_t *s0 = (uint32_t *)(void *)base;
    for (uint32_t k = 0u; k < 4u; ++k) s0[k] = save->slot0_words[k];
}

#ifdef V71R7_HOST_TEST
int z8_test_dv_overlay(void *frame) {
    z8_fp_p3_c2_save_t save;
    int drawn = z8_fp_plane3_fpdv_overlay_apply(frame, &save);
    if (drawn) z8_fp_plane3_fpdv_overlay_restore(frame, &save);
    return drawn;
}
#endif

#ifndef V71R7_HOST_TEST
void z8_fp_plane3_box_wrap_c(uint32_t dev_mask, void *af_frame) {
    uint8_t  saved[32];
    uint8_t  saved_arrows[4];
    uint8_t  arrow_mask = 0u;
    uint32_t cnt = 0u, is_inl = 0u, changed = 0u;
    z8_fp_p3_c2_save_t c2_save;
    int c2_applied = z8_fp_plane3_fpdv_overlay_apply(af_frame, &c2_save);
    if (!c2_applied) {
        z8_fp_plane3_box_recolor_apply(af_frame, saved, &cnt, &is_inl, &changed);
        if (changed != 0u) {
            z8_fp_plane3_arrow_recolor_apply(af_frame, saved_arrows, &arrow_mask);
        }
    }
    ((void (*)(uint32_t, void *))(uintptr_t)UINT64_C(0x4038171C))(dev_mask, af_frame);
    if (c2_applied) {
        z8_fp_plane3_fpdv_overlay_restore(af_frame, &c2_save);
    } else {
        if (arrow_mask) {
            z8_fp_plane3_arrow_recolor_restore(af_frame, saved_arrows, arrow_mask);
        }
        if (changed) {
            z8_fp_plane3_box_recolor_restore(af_frame, saved, cnt, is_inl);
        }
    }
}
#endif

/* ============================================================================
 * 4. On-Camera Enrollment Arming & Photo LiveView Hotkey (Default OFF!)
 * ============================================================================ */

ENROLL_WIRE_SECTION static uint32_t fp_pick_supplement_slot(
    int32_t                     person_slot,
    const volatile Z8AiUiState *u
) {
    /* Never route a supplement into the frontal anchor, even if missing. */
    static const uint8_t k_order[3] = { 3u, 2u, 1u };
    if (person_slot >= 0 && person_slot < (int32_t)Z8_FACE_VAULT_PERSONS) {
        const Z8FaceVault *v = z8_face_vault_get(0);
        if (v && v->hdr.magic == Z8_FACE_VAULT_MAGIC) {
            for (uint32_t i = 0u; i < 3u; ++i) {
                uint32_t s = (uint32_t)k_order[i];
                if (!v->entries[person_slot][s].meta.valid) return s;
            }
            return 3u;
        }
        if (u && (uint32_t)person_slot < Z8_ENROLL_MAX_UI_PERSONS) {
            uint32_t ac = u->persons[person_slot].angle_count;
            if (ac >= 1u && ac <= 3u) return ac;
        }
    }
    return 3u;
}

ENROLL_WIRE_SECTION void z8_face_enroll_start_slot(int32_t target_person_slot, int32_t target_sample_slot) {
    if (z8_nf_is_safe_bypass()) return;
    z8_ai_ui_ensure_init();
    volatile Z8AiUiState *u = z8_ai_ui_state();
    volatile z8_faceprio_state_t *fp = ai_fp_state();

    if (target_person_slot >= (int32_t)Z8_ENROLL_MAX_UI_PERSONS ||
        target_sample_slot >= (int32_t)Z8_FACE_VAULT_CORE_SLOTS) return;

    uint32_t pose_idx     = 0u;
    int      force_any    = 0;
    if (target_person_slot >= 0) {
        if (target_sample_slot >= 0 && target_sample_slot < (int32_t)Z8_FACE_VAULT_CORE_SLOTS) {
            pose_idx  = (uint32_t)target_sample_slot;
            force_any = (pose_idx != 0u) ? 1 : 0; /* Slot 0 = frontal anchor; Slots 1..3 accept any angle! */
        } else {
            pose_idx  = fp_pick_supplement_slot(target_person_slot, u);
            force_any = 1; /* Generic "补充侧面/角度" / auto-learn tile accepts any angle! */
        }
    }

    z8_enroll_shared_state()->check_result=0u;
    u->enroll_prev_fp_mode   = fp ? fp->mode : Z8_FP_MODE_OFF;
    u->enroll_target_person  = target_person_slot;
    u->enroll_pose_idx       = pose_idx;
    u->enroll_angles_done    = 0u;
    u->enroll_capture_req    = 0u;
    u->enroll_cancel_req     = 0u;
    u->enroll_finish_req     = 0u;
    u->enroll_face_ready     = Z8_ENROLL_FACE_NONE;
    u->enroll_best_sharpness = 0u;
    u->enroll_last_err       = Z8_ENROLL_ERR_OK;
    u->enroll_dup_person     = -1;
    u->enroll_dup_sim_q15    = 0;
    u->enroll_samples_taken  = 0u;
    u->enroll_hud_code       = Z8_AI_HUD_ENROLL_AIM;
    u->enroll_hud_until_us   = 0u;
    u->enroll_reserved[0]    = 0u; /* seen_photo_lv flag */
    __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_ENROLL_TARGET],   0u, __ATOMIC_RELEASE);
    u->af_reserved[Z8_AI_AF_RES_LV_LR_PREV] = 0u;

    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    if (!sh->key_filter.ok_swallow_latched) {
        z8_enroll_key_filter_init(&sh->key_filter);
    }
    int models_ready = ((__atomic_load_n(&u->active_models_mask, __ATOMIC_ACQUIRE) &
                         (Z8_AI_MDL_R3 | Z8_AI_MDL_A1A | Z8_AI_MDL_FACENP_V2)) != 0u) ? 1 : 0;
    uint32_t vclip = Z8_VOICE_CLIP_NONE;
    int auto_cap = (__atomic_load_n(&u->enroll_trigger_mode, __ATOMIC_ACQUIRE) == Z8_ENROLL_TRIG_AF_AUTO) ? 1 : 0;
    z8_enroll_ux_begin(&sh->ux, target_person_slot,
                       1u, /* One frontal burst. Supplements are separate sessions. */
                       auto_cap, models_ready, ai_now_us(), &vclip);
    sh->ux.r124_feat_mask = __atomic_load_n(&u->enroll_reserved[Z8_AI_UI_RES_R124_FEAT_MASK], __ATOMIC_ACQUIRE);
    if (target_person_slot >= 0) {
        sh->ux.step_idx     = (uint8_t)pose_idx;
        sh->ux.is_add_angle = force_any ? 1u : 0u;
        if (force_any) {
            vclip = models_ready ? Z8_VOICE_CLIP_ADD_SIDE : Z8_VOICE_CLIP_NONE;
        }
    }
    bb_publish_af_area_info(sh);
    z8_enroll_btn_mbox_sync_on_arm(u, sh);
    __atomic_store_n(&sh->enroll_audio_active, 1u, __ATOMIC_RELEASE);
    if (vclip != Z8_VOICE_CLIP_NONE) {
        z8_enroll_shared_post_voice(vclip);
    }
    z8_enroll_shared_publish_hud();

    if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
        fp->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 1u;
    }
    __atomic_store_n(&u->enroll_state, Z8_ENROLL_ARMED, __ATOMIC_RELEASE);
    /* Ensure CPU1 worker + models are lazily started by CPU2 without reboot! */
    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_ACT_FACE_START, __ATOMIC_RELEASE);
}

ENROLL_WIRE_SECTION void z8_face_enroll_start(int32_t target_person_slot) {
    z8_face_enroll_start_slot(target_person_slot, -1);
}

ENROLL_WIRE_SECTION void z8_face_enroll_cancel(void) {
    volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) != Z8_AI_UI_STATE_MAGIC) return;
    uint32_t es = __atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE);
    if (es == Z8_ENROLL_IDLE) return;
    if (es == Z8_ENROLL_ARMED && u->enroll_angles_done == 0u) {
        volatile z8_faceprio_state_t *fp = ai_fp_state();
        if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
            fp->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] = 0u;
        }
        Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
        sh->ux.phase = Z8_UX_IDLE;
        sh->ux.allow_case_b_reid = 1u;
        __atomic_store_n(&sh->enroll_audio_active, 0u, __ATOMIC_RELEASE);
        z8_enroll_shared_post_voice(Z8_VOICE_CLIP_NONE);
        z8_enroll_shared_publish_hud();
        u->enroll_face_ready   = Z8_ENROLL_FACE_NONE;
        u->enroll_hud_code     = Z8_AI_HUD_NONE;
        u->enroll_hud_until_us = 0u;
        __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_ENROLL_TARGET],   0u, __ATOMIC_RELEASE);
        __atomic_store_n(&u->enroll_state, Z8_ENROLL_IDLE, __ATOMIC_RELEASE);
        return;
    }
    if (z8_ai_ui_r124_feat_enabled(u, Z8_ENROLL_R124_FEAT_ATOM_MBOX)) {
        volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
        if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC) {
            z8_enroll_btn_mbox_post_cancel(u, sh);
            return;
        }
    }
    __atomic_store_n(&u->enroll_cancel_req, 1u, __ATOMIC_RELEASE);
}

ENROLL_WIRE_SECTION static uint32_t map_enroll_state_to_ux_phase(uint32_t es) {
    switch (es) {
    case Z8_ENROLL_ARMED:      return Z8_UX_ARMED;
    case Z8_ENROLL_CAPTURING:  return Z8_UX_CAPTURING;
    case Z8_ENROLL_EXTRACTING: return Z8_UX_EXTRACTING;
    case Z8_ENROLL_SAVING:     return Z8_UX_SAVING;
    case Z8_ENROLL_SUCCESS:    return Z8_UX_SUCCESS;
    case Z8_ENROLL_DUP_WARN:   return Z8_UX_DUP_WARN;
    case Z8_ENROLL_ERROR:      return Z8_UX_ERROR;
    default:                   return Z8_UX_IDLE;
    }
}

/* Post-4/4 Bug #1 fix + r124 Zero-LL/SC Single-Writer Button Mailbox (.hil_ctrl.r124.bb):
 *   - NEVER mutates sh->ux from CPU0 when Z8_ENROLL_R124_FEAT_ATOM_MBOX is ON (eliminates :695 race!).
 *   - Multi-Selector Left/Right keys remain 100% un-swallowed in decoded_words[] so Nikon natively switches people!
 *   - Publishes live AF-Area + Subject Detection L/R capability into sh->af_area_info every poll. */
BB_R124_SECTION static int z8_fp_handle_enroll_keys(
    volatile Z8AiUiState *u,
    int                   in_lv,
    const uint8_t        *raw_body,
    uint32_t             *decoded_words,
    uint64_t              now
) {
    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    uint32_t es = __atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE);
    uint32_t sh_phase = __atomic_load_n(&sh->ux.phase, __ATOMIC_ACQUIRE);
    uint32_t ux_phase = (es == Z8_ENROLL_IDLE) ? Z8_UX_IDLE
                      : ((sh_phase != Z8_UX_IDLE) ? sh_phase : map_enroll_state_to_ux_phase(es));
    uint32_t steps_done = (sh_phase != Z8_UX_IDLE)
                        ? (uint32_t)__atomic_load_n(&sh->ux.steps_done, __ATOMIC_ACQUIRE)
                        : __atomic_load_n(&u->enroll_angles_done, __ATOMIC_ACQUIRE);

    uint8_t prev_af_held = __atomic_load_n(&sh->key_filter.af_key_held, __ATOMIC_ACQUIRE);
    Z8EnrollKeyEvents kev;
    z8_enroll_key_filter(&sh->key_filter, ux_phase, steps_done, in_lv,
                         raw_body, decoded_words, now, &kev);
    uint8_t cur_af_held = __atomic_load_n(&sh->key_filter.af_key_held, __ATOMIC_ACQUIRE);
    if (cur_af_held != prev_af_held) {
        uint8_t eseq = __atomic_load_n(&sh->key_filter.af_key_edge_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&sh->key_filter.af_key_edge_seq, (uint8_t)(eseq + 1u), __ATOMIC_RELEASE);
    }
    if (ux_phase == Z8_UX_IDLE) {
        return 0; /* Any lingering latched/cooldown OK was already stripped above! */
    }
    bb_publish_af_area_info(sh);
    if (z8_ai_ui_r124_feat_enabled(u, Z8_ENROLL_R124_FEAT_ATOM_MBOX)) {
        z8_enroll_btn_mbox_post_keys(u, sh, &kev);
    } else {
        /* Legacy r123 fallback (runtime USB ablation toggle OFF) */
        z8_enroll_ux_feed_keys(&sh->ux, &kev);
        if (kev.ok_pressed)   __atomic_store_n(&u->enroll_capture_req, 1u, __ATOMIC_RELEASE);
        if (kev.disp_pressed) __atomic_store_n(&u->enroll_finish_req,  1u, __ATOMIC_RELEASE);
        if (kev.menu_pressed) __atomic_store_n(&u->enroll_cancel_req,  1u, __ATOMIC_RELEASE);
    }
    return 1;
}

/* Hook 20 (0x40D51974 -> full_request 0x40FB875C):
 * Intercepts physical Full-Shutter (S2) during face enrollment so S2 triggers
 * manual capture / dup-merge cleanly WITHOUT firing a real photo, while S1 half-press
 * autofocus remains 100% stock! Strictly O(1), 0 LL/SC, 0 heap, 0 mutexes (ISR-safe). */
ENROLL_WIRE_SECTION uint32_t z8_enroll_s2_intercept_c(uint32_t full_down) {
    if (z8_nf_is_safe_bypass()) return 0u;
    volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) != Z8_AI_UI_STATE_MAGIC) return 0u;
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) != Z8_ENROLL_SHARED_MAGIC) return 0u;

    uint32_t down = full_down & 1u;
    __atomic_store_n(&sh->key_filter.s2_phys_down, (uint8_t)down, __ATOMIC_RELEASE);
    uint8_t latched     = __atomic_load_n(&sh->key_filter.s2_swallow_latched, __ATOMIC_ACQUIRE);
    uint8_t native_held = __atomic_load_n(&sh->key_filter.s2_native_held, __ATOMIC_ACQUIRE);

    if (!down) {
        __atomic_store_n(&sh->key_filter.s2_native_held, 0u, __ATOMIC_RELEASE);
        if (latched) {
            __atomic_store_n(&sh->key_filter.s2_swallow_latched, 0u, __ATOMIC_RELEASE);
            return 1u; /* Swallow matching release ONLY when we swallowed the press */
        }
        return 0u; /* Always pass matching release through to Nikon's shutter release FSM */
    }

    /* If Nikon already owns this physical S2 hold (e.g. burst shooting during
     * Shoot-Photo face registration), NEVER latch swallow mid-hold — keep passing through
     * so Nikon's release FSM always receives the matching full_request(0) release! */
    if (native_held != 0u) {
        return 0u;
    }

    /* r5: Swallow fresh S2 press cleanly whenever Direct Confirm Dialog is active */
    if (z8_p0_direct_is_active()) {
        __atomic_store_n(&sh->key_filter.s2_swallow_latched, 1u, __ATOMIC_RELEASE);
        return 1u;
    }
    /* Observe native shutter without consuming it for photo-capture enroll. No I/O in key hook. */
    if (sh->version == Z8_ENROLL_SHARED_VERSION && sh->photo_capture &&
        u->enroll_state == Z8_ENROLL_IDLE && ai_in_photo_lv()) {
        uint32_t seq = __atomic_load_n(&sh->pb_req_seq, __ATOMIC_ACQUIRE);
        if (seq && sh->pb_abort_seq != seq)
            __atomic_store_n(&sh->photo_shot_seq, seq, __ATOMIC_RELEASE);
    }

    uint32_t es = __atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE);
    if (es != Z8_ENROLL_IDLE || latched != 0u) {
        __atomic_store_n(&sh->key_filter.s2_swallow_latched, 1u, __ATOMIC_RELEASE);
        if (!latched &&
            __atomic_load_n(&sh->key_filter.seen_photo_lv, __ATOMIC_ACQUIRE) != 0u &&
            (es == Z8_ENROLL_ARMED || es == Z8_ENROLL_DUP_WARN)) {
            if (z8_ai_ui_r124_feat_enabled(u, Z8_ENROLL_R124_FEAT_ATOM_MBOX)) {
                z8_enroll_btn_mbox_post_s2(u, sh);
            } else {
                __atomic_store_n(&u->enroll_capture_req, 1u, __ATOMIC_RELEASE);
            }
        }
        return 1u; /* Suppress real shutter actuation! */
    }
    /* Swallow S2 while 2x4 Avatar Grid is active so shutter never fires accidentally */
    if (z8_p0_grid_is_active()) {
        __atomic_store_n(&sh->key_filter.s2_swallow_latched, 1u, __ATOMIC_RELEASE);
        return 1u;
    }
    /* r4: S2 while Sample Inspector Wall is open -> open 2-entry Supplement Source Picker (no live enroll!) */
    if (z8_face_insp_is_active()) {
        volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
        __atomic_store_n(&sh->key_filter.s2_swallow_latched, 1u, __ATOMIC_RELEASE);
        if (vc->insp_seen_lv != 0u) {
            uint32_t ps = vc->insp_person_slot & 7u;
            uint32_t ss = vc->insp_sel_sample & 7u;
            if (ss >= Z8_FACE_VAULT_CORE_SLOTS || vc->insp_del_armed) return 1u;
            z8_face_insp_close();
            if (ai_in_photo_lv()) {
                z8_p0_grid_open_source_pick_slot((uint8_t)ps, (uint8_t)(ss + 1u));
            }
        }
        return 1u;
    }
    /* Passing this fresh S2 press through to Nikon -> mark native_held until physical release! */
    __atomic_store_n(&sh->key_filter.s2_native_held, 1u, __ATOMIC_RELEASE);
    return 0u;
}

/* r110: Continuous Photo-LV S1/AF-ON timing & bounded 6.0 s Multi-Selector L/R lease tracker.
 * Runs in .enroll_ux.wire (-> .face_vault bank, 0 B .ai_core growth) on every key poll! */
ENROLL_WIRE_SECTION static void z8_fp_track_lv_af_and_lr_lease(
    volatile Z8AiUiState *u,
    int                   in_lv,
    const uint8_t        *raw_body,
    const uint32_t       *decoded_words,
    uint64_t              now_us,
    int                   allow_lr_lease
) {
    uint32_t now_ms = (uint32_t)(now_us / UINT64_C(1000));
    if (now_ms == 0u) now_ms = 1u;

    if (!in_lv) {
        __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_HELD], 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_SINCE_MS], 0u, __ATOMIC_RELEASE);
        u->af_reserved[Z8_AI_AF_RES_LV_LR_PREV] = 0u;
        return;
    }

    uint32_t f2_af_mask = z8_fp_f2_active_mask();
    uint32_t af_w0_bits = UINT32_C(0x80300000);
    if ((f2_af_mask & (UINT32_C(1) << Z8_FP_F2_BIT_AF_ON)) != 0u) af_w0_bits &= ~UINT32_C(0x00200000);
    if ((f2_af_mask & (UINT32_C(1) << Z8_FP_F2_BIT_V_AF))  != 0u) af_w0_bits &= ~UINT32_C(0x00100000);
    uint32_t af_down = ((decoded_words[0] & af_w0_bits) != 0u) ? 1u : 0u;
    uint32_t was_held = __atomic_load_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_HELD], __ATOMIC_ACQUIRE);
    if (af_down) {
        if (!was_held) {
            __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_SINCE_MS], now_ms, __ATOMIC_RELEASE);
            __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_HELD], 1u, __ATOMIC_RELEASE);
        }
    } else if (was_held) {
        uint32_t since_ms = __atomic_load_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_SINCE_MS], __ATOMIC_ACQUIRE);
        if (since_ms != 0u && (uint32_t)(now_ms - since_ms) >= 250u) {
            __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_REL_MS], now_ms, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_HELD], 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_LV_AF_SINCE_MS], 0u, __ATOMIC_RELEASE);
    }

    uint32_t lr_mask = 0u;
    if ((raw_body[0x22u] != 0u) || ((decoded_words[0] & UINT32_C(0x00000080)) != 0u)) lr_mask |= 1u;
    if ((raw_body[0x23u] != 0u) || ((decoded_words[0] & UINT32_C(0x00000040)) != 0u)) lr_mask |= 2u;
    uint32_t lr_prev = u->af_reserved[Z8_AI_AF_RES_LV_LR_PREV] & 3u;
    u->af_reserved[Z8_AI_AF_RES_LV_LR_PREV] = lr_mask;

    if (!allow_lr_lease) {
        __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], 0u, __ATOMIC_RELEASE);
        return;
    }

    uint32_t lease_ms = __atomic_load_n(&u->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], __ATOMIC_ACQUIRE);
    if ((lr_mask & ~lr_prev) != 0u) {
        uint32_t dl = now_ms + Z8_FP_MANUAL_LEASE_MS;
        if (dl == 0u) dl = 1u;
        __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], dl, __ATOMIC_RELEASE);
    } else if (lease_ms != 0u) {
        if ((int32_t)(lease_ms - now_ms) <= 0) {
            __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], 0u, __ATOMIC_RELEASE);
        } else if (af_down) {
            uint32_t ext = now_ms + Z8_FP_MANUAL_HOLD_EXT_MS;
            if (ext == 0u) ext = 1u;
            if ((int32_t)(ext - lease_ms) > 0) {
                __atomic_store_n(&u->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], ext, __ATOMIC_RELEASE);
            }
        }
    }
}

/* Lock-free Photo LiveView Hotkey (DEFAULT OFF!) & On-Camera Enrollment Key Hook.
 * Called inside sq_on_key_decode (0x41020F80): ZERO mutexes, ZERO ROM setting reads! */
#include "z8_pbface.h"
/* Only the album menu opens playback enrollment. Publish a permanent
 * playback task allocation, never for a frame or an inspector allocation. */
PBF_CORE int z8_pbf_bind(Z8Pbf *p) {
    volatile Z8AiUiState *u=z8_ai_ui_state();
    volatile Z8EnrollSharedBlock *sh=z8_enroll_shared_state();
    if (!z8_nf_mod_enabled(Z8_NF_MOD_FACEPRIO) || u->magic!=Z8_AI_UI_STATE_MAGIC ||
        PBF_GET(sh->magic)!=Z8_ENROLL_SHARED_MAGIC || sh->version!=Z8_ENROLL_SHARED_VERSION ||
        u->enroll_state!=Z8_ENROLL_IDLE) return 0;
    uint32_t req=PBF_GET(sh->pb_req_seq);
    uint32_t ack=PBF_GET(sh->pb_seen_ms);
    uint32_t st=PBF_GET(sh->pb_stage);
    if (!st && (!req || req==ack)) return 0;
    if (req && PBF_GET(sh->pb_abort_seq)==req && !(p && PBF_GET(p->visible))) return 0;
    if (p) PBF_SET(z8_enroll_shared_ensure_init()->pbf,(uintptr_t)p);
    return 1;
}
static PBF_UI int pbf_interrupted(Z8Pbf *p){
    return !p || PBF_GET(p->cancel) || PBF_GET(p->event)==PBK_BACK ||
           !p->media || PBF_GET(*p->media)!=p->epoch;
}
static PBF_462 int pbf_key(Z8Pbf *p,uint32_t hk,const uint8_t *raw,uint32_t *d,uint64_t now) {
    if (!p) return 0;
    (void)hk;
    uint32_t visible=PBF_GET(p->visible);
    uint32_t keys=
        ((raw[0x23]||(d[0]&64))?2:0) | ((raw[0x22]||(d[0]&128))?4:0) |
        ((raw[0x2a]||raw[0x4a]||(d[0]&0x8000)||(d[1]&1)||(d[2]&0x8000))?8:0) |
        ((raw[0x24]||(d[0]&32))?32:0) | ((raw[0x25]||(d[0]&16))?64:0) |
        ((raw[0x43]||(d[1]&0x8002))?16:0);
    /* Keep captured keys out of the native decoder through release, even
     * after MENU has closed the overlay. Only debounce in the key task. */
    uint32_t old=p->held,edge=keys&~old;
    p->held=keys;
    if(visible==PBF_MOVE && (keys==2||keys==4||keys==32||keys==64)){
        if(edge)PBF_SET(p->repeat_at,now+350000);
        else if(now>=PBF_GET(p->repeat_at)){edge=keys;PBF_SET(p->repeat_at,now+85000);}
    }
    uint32_t target=PBF_GET(p->available);
    if (!visible && PBF_GET(p->batch_done_req) == PBF_GET(z8_enroll_shared_state()->pb_req_seq) &&
        PBF_GET(p->batch_done_req) != 0u) return 0;
    if (!visible && !keys && !old && target && p->media && !PBF_GET(p->event)) {
        if (z8_pbf_try_auto_open(p, target, PBF_GET(*p->media))) return 1;
    }
    if (!visible && !(old&256u) && (keys!=8 || !target || !p->media)) return 0;
    if (keys) p->held|=256u;
    d[2]&=~0x8000u;d[0]&=~0x80f0u;d[1]&=~0x8003u;
    if (!visible && (old&256u)) return 1;
    int dial=0;
    if (visible==PBF_MOVE || visible==PBF_SELECT || visible==PBF_ERROR) {dial=(int32_t)d[4];d[4]=0;}
    if (!keys && dial && PBF_GET(p->armed)==visible && !PBF_GET(p->event))
        PBF_SET(p->event,visible==PBF_MOVE?(dial>0?PBK_IN:PBK_OUT):PBK_OPEN);
    if (edge && edge==keys && !(edge&(edge-1)) && !PBF_GET(p->event)) {
        unsigned k=!visible?PBK_OPEN:edge==2?PBK_LEFT:edge==4?PBK_RIGHT:edge==8?PBK_OK:edge==16?PBK_BACK:edge==32?PBK_UP:PBK_DOWN;
        if (visible==PBF_MOVE && (old & keys)) k |= 16u; /* held direction */
        /* No key repeat while browsing. Stamp the image and card seen at
         * OK, before publishing OPEN. The consumer samples this word before
         * acknowledging the event, and ignores it once the overlay is up. */
        if (!visible) {
            p->opened_seq = PBF_GET(z8_enroll_shared_state()->pb_req_seq);
            PBF_SET(p->repeat_at, ((uint64_t)PBF_GET(*p->media) << 32) | target);
        }
        if ((!visible && k==PBK_OPEN) ||
            (visible && (visible!=PBF_ANALYZE || k==PBK_BACK) &&
             (k!=PBK_OPEN || visible==PBF_SELECT || visible==PBF_ERROR) &&
             (k==PBK_BACK || PBF_GET(p->armed)==visible)))
            PBF_SET(p->event,k);
    }
    return 1;
}
static PBF_UI int pbf_crop(Z8Pbf *p) {
    const Z8PbfView *v=&p->view;
    const Z8PbfImage *i=&v->image;
    p->diag.fail_code=0u;
    p->diag.fail_stage=0u;
    p->diag.src_detail=(uint8_t)v->detail;
    if (!v->count || v->count>8u || v->sel>=v->count || !i->y || !i->uv ||
        i->w<2u || i->h<2u || i->w>640u || i->h>640u || i->stride<i->w || i->stride>640u ||
        i->stride*i->h>307200u || ((i->w|i->h|i->stride)&1u)) {
        p->diag.fail_code=PBF_Q_CROP;
        p->diag.fail_stage=1u;
        p->diag.face_px=0u;
        return 0;
    }
    Z8PbfBox b=v->boxes[v->sel];
    p->diag.face_px=(b.w>0 && b.w<=65535)?(uint16_t)b.w:0u;
    if (b.x<0 || b.y<0 || b.w<1 || b.h<1 ||
        b.x>(int32_t)i->w-b.w || b.y>(int32_t)i->h-b.h) {
        p->diag.fail_code=PBF_Q_CROP;
        p->diag.fail_stage=1u;
        return 0;
    }
    if (!p->screening && (b.w<48 || b.h<48)) {
        p->diag.fail_code=PBF_Q_SMALL;
        p->diag.fail_stage=1u;
        return 0;
    }
    p->face_px=(uint32_t)b.w;
    Z8PbfCropGeom cg = p->crop_geom;
    if (!cg.valid || cg.side < 32 || cg.x0 < 0 || cg.y0 < 0 ||
        cg.x0 + cg.side > (int32_t)i->w || cg.y0 + cg.side > (int32_t)i->h) {
        Z8PbfBox zhead = { 0, 0, 0, 0 };
        cg = z8_pbf_compute_crop_geom(
            i->w, i->h, b, 0, zhead, 0, 0, 0, 0, 0, 0,
            (v->fixed && PBF_GET(z8_p0_ux_mbox()->c2.pb_override_used)) ? 1 : 0
        );
        if (!cg.valid) {
            p->diag.fail_code=PBF_Q_CROP;
            p->diag.fail_stage=1u;
            return 0;
        }
        p->crop_geom = cg;
    }
    int32_t side=cg.side;
    int32_t x0=cg.x0,y0=cg.y0;
    int32_t max_x_q8=((int32_t)i->w-1)*256;
    int32_t max_y_q8=((int32_t)i->h-1)*256;
    for (int32_t y=0;y<96;y++){
        int32_t sy_q8=y0*256+((2*y+1)*side*4)/3-128;
        if(sy_q8<0)sy_q8=0;
        if(sy_q8>max_y_q8)sy_q8=max_y_q8;
        int32_t iy0=sy_q8>>8,fy=sy_q8&255;
        int32_t iy1=(iy0+1<(int32_t)i->h)?(iy0+1):iy0;
        int32_t wy0=256-fy;
        const uint8_t *row0=i->y+(uint32_t)iy0*i->stride;
        const uint8_t *row1=i->y+(uint32_t)iy1*i->stride;
        int32_t uy=(sy_q8+128)>>8;
        if(uy>=(int32_t)i->h)uy=(int32_t)i->h-1;
        const uint8_t *uv_row=i->uv+(uint32_t)(uy>>1)*i->stride;
        for(int32_t x=0;x<96;x++){
            int32_t sx_q8=x0*256+((2*x+1)*side*4)/3-128;
            if(sx_q8<0)sx_q8=0;
            if(sx_q8>max_x_q8)sx_q8=max_x_q8;
            int32_t ix0=sx_q8>>8,fx=sx_q8&255;
            int32_t ix1=(ix0+1<(int32_t)i->w)?(ix0+1):ix0;
            int32_t wx0=256-fx;
            int32_t top=(int32_t)row0[ix0]*wx0+(int32_t)row0[ix1]*fx;
            int32_t bot=(int32_t)row1[ix0]*wx0+(int32_t)row1[ix1]*fx;
            p->tile[y*96+x]=(uint8_t)((top*wy0+bot*fy+32768)>>16);
            if (!(y&1)) {
                int32_t ux=(sx_q8+128)>>8;
                if(ux>=(int32_t)i->w)ux=(int32_t)i->w-1;
                p->tile[9216+(y/2)*96+x]=uv_row[((uint32_t)ux&~1u)+((uint32_t)x&1u)];
            }
        }
    }
    return 1;
}
P0_UX_FV_SEC int z8_pbf_crop_tile_pub(Z8Pbf *p) {
    return p ? pbf_crop(p) : 0;
}
static Z8_DIAG_SEC_EXT2 Z8_DIAG_NOINLINE void pbf_page(Z8Pbf *p,unsigned page,unsigned error){
    if (page == PBF_ERROR) {
        uint32_t sub = z8_p0_ux_mbox()->c1.reserved[0];
        if (!sub) {
            if (error == PBF_MULTI_FACE)      sub = Z8_DIAG_DET_SUB_ALBUM_MULTI;
            else if (error == PBF_NOFACE)     sub = Z8_DIAG_DET_SUB_ZERO_FACES;
            else if (error == PBF_SOURCE)     sub = Z8_DIAG_DET_SUB_DECODE_FAIL;
        }
        z8_diag_on_pbf_fail_det(p->request_seq, (uint32_t)error, sub, &p->diag,
                                p->view.image.w, p->view.image.h, p->view.boxes, p->view.count,
                                (uint32_t)p->view.count, (uint32_t)PBF_GET(p->job), 1);
    }
    PBF_SET(p->armed,0);
    p->seen=0;
    p->view.phase=page;p->view.error=error;p->dirty=1;
    PBF_SET(p->visible,page);
}
static PBF_462 void pbf_cancel(Z8Pbf *p){
    PBF_SET(p->cancel,1u);
    uint32_t s=PBF_GET(p->job);
    /* CFG owns WRITING. CPU1 releases pending embeddings on PBJ_ABORT.
     * Neither owner may observe a recycled slot. */
    if(s==PBJ_LOAD || s==PBJ_QUEUE || s==PBJ_REPLY)
        __atomic_compare_exchange_n(&p->job,&s,PBJ_IDLE,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
    else if(s==PBJ_READY)
        __atomic_compare_exchange_n(&p->job,&s,PBJ_ABORT,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
    p->auto_roi=0u;
    p->crop_geom.valid=0u;
    p->view.preview=0;
    pbf_page(p,0u,0u);
}
PBF_462 int z8_pbf_cas_job(Z8Pbf *p,uint32_t expected,uint32_t desired){
    if(!p)return 0;
    return __atomic_compare_exchange_n(&p->job,&expected,desired,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)?1:0;
}
PBF_462 void z8_pbf_kick_face_start(void){
    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask,Z8_NF_ACT_FACE_START,__ATOMIC_RELEASE);
}
/* Square in upright overview pixels. Changing the frame never touches the card. */
static PBF_462 int pbf_bound(int i,int hi){return i<0?0:i>hi?hi:i;}
static PBF_ZOOM void pbf_move(Z8Pbf *p,unsigned ev) {
    Z8PbfView *v=&p->view;
    int w=(int)v->image.w,h=(int)v->image.h,limit=w<h?w:h;
    Z8PbfBox b=v->rect;
    int side=b.w;
    if(ev==PBK_OPEN){
        b=(Z8PbfBox){0,0,w,h};side=limit/3;
        if(v->sel<v->count && v->count<=8u){
            b=v->boxes[v->sel];
            side=b.w*5/2;
        }
    }
    int x=b.x+b.w/2,y=b.y+b.h/2,step=(side+15)/16;
    if(ev&16u){step*=3;ev&=15u;}
    if(ev==PBK_LEFT)x-=step;
    if(ev==PBK_RIGHT)x+=step;
    if(ev==PBK_UP)y-=step;
    if(ev==PBK_DOWN)y+=step;
    if(ev==PBK_IN)side=side*7/8;
    if(ev==PBK_OUT)side=(side*8+6)/7;
    side=side<12?12:side>limit?limit:side;
    side&=~1;
    v->rect=(Z8PbfBox){pbf_bound(x-side/2,w-side),pbf_bound(y-side/2,h-side),side,side};
    v->zoom=(uint32_t)(w*10/side);
    pbf_page(p,PBF_MOVE,0u);
}
static PBF_ZOOM int pbf_start_analyze(Z8Pbf *p,uint64_t now) {
    /* Never silently substitute the overview when the main-image decode fails. */
    if (!p->screening && !p->view.hi_res) {
        pbf_page(p,PBF_ERROR,PBF_SOURCE);
        return 1;
    }
    p->crop_geom.valid=0u;
    if (!pbf_crop(p)) {
        pbf_page(p,PBF_ERROR,p->diag.fail_code?p->diag.fail_code:PBF_Q_SMALL);
        return 1;
    }
    volatile Z8AiUiState *u=z8_ai_ui_state();
    volatile Z8FaceVaultCtrl *vc=z8_face_vault_ctrl();
    p->gen=PBF_GET(u->fp_gallery_dirty_gen);
    p->vgen=PBF_GET(vc->vault_dirty_gen);
    if (p->request_seq!=PBF_GET(z8_enroll_shared_state()->pb_req_seq) ||
        p->request_gen!=p->gen || p->request_vgen!=p->vgen || u->pending_gal_op ||
        p->gen!=u->fp_gallery_saved_gen || p->vgen!=vc->vault_saved_gen ||
        u->enroll_state!=Z8_ENROLL_IDLE || PBF_GET(u->gal_save_status)==1u) {
        pbf_page(p,PBF_ERROR,PBF_BUSY);
        return 1;
    }
    p->started=now;
    PBF_SET(p->lease_us,now);
    p->result=0u;
    p->person=0u;
    PBF_SET(p->preview_valid,0u);
    p->view.preview=0;
    p->view.preview_w=0u;
    p->view.preview_h=0u;
    pbf_page(p,PBF_ANALYZE,0u);
    if(p->screening){
        unsigned loaded=p->screening==2u;
        p->screening=2u;
        if(loaded){PBF_SET(p->job,PBJ_QUEUE);return 1;}
    }
    PBF_SET(p->job,PBJ_LOAD);
    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask,Z8_NF_ACT_FACE_START,__ATOMIC_RELEASE);
    return 1;
}
static PBF_ZOOM void pbf_start_auto_roi(Z8Pbf *p,uint64_t now) {
    Z8PbfView *v=&p->view;
    int32_t w=(int32_t)v->image.w,h=(int32_t)v->image.h,limit=w<h?w:h;
    int32_t max_side=limit&~1;
    Z8PbfBox b=v->boxes[v->sel];
    int32_t dim=b.w>b.h?b.w:b.h;
    int32_t side=(dim*5)/2;
    if(side<dim+16)side=dim+16;
    if(side<48)side=48;
    if(side>max_side)side=max_side;
    side&=~1;
    if(w<160 || h<160 || side<8){
        v->auto_tried=1u;
        p->auto_roi=0u;
        (void)pbf_start_analyze(p,now);
        return;
    }
    p->overview=*v;
    p->auto_box=b;
    p->auto_roi=1u;
    p->sn_fallback_tried=0u;
    p->fast_tier=0u;
    int32_t cx=b.x+b.w/2,cy=b.y+b.h/2;
    int32_t rx=pbf_bound(cx-side/2,w-side);
    int32_t ry=pbf_bound(cy-side/2,h-side);
    v->rect=(Z8PbfBox){rx,ry,side,side};
    v->zoom=(uint32_t)((w*10)/side);
    p->reading_at=now;
    pbf_page(p,PBF_READING,0u);
}
/* PB task only. The two views point to disjoint retained buffers. */
PBF_ZOOM void z8_pbf_finish(Z8Pbf *p,int ok,int n){
    Z8PbfView *v=&p->view;
    if (v->fixed) {
        /* P0 STRICT SINGLE-FACE GATE: rejects n == 0 (PBF_NOFACE, never synthesizes a
         * fake 3/4 box!) and n >= 2 (PBF_MULTI_FACE); preserves real det_boxes[0] for n == 1! */
        uint32_t next_phase = PBF_ERROR, err = PBF_SOURCE;
        Z8PbfBox rect = v->rect;
        int rc = z8_p0_pb_finish_strict(v->phase, v->image.w, v->image.h, ok, n,
                                        v->boxes, &rect, &next_phase, &err);
        if (rc == 2) {
            p->overview = *v;
            v->rect = rect;
            pbf_page(p, PBF_READING, 0u);
            return;
        }
        if (rc == 1) {
            v->sel = 0u;
            v->count = v->hi_res = v->detail = v->auto_tried = 1u;
            p->auto_roi = 2u;
            pbf_page(p, PBF_ANALYZE, 0u);
            return;
        }
        pbf_page(p, PBF_ERROR, err);
        return;
    }
    if(p->auto_roi==1u){
        if(ok<0){
            *v=p->overview;
            p->auto_roi=0u;
            pbf_page(p,PBF_SELECT,0u);
            return;
        }
        /* r5: One-shot 45 MP Primary rescue if fast Screen-Nail returned n == 0 */
        if(ok>0 && n==0 && p->fast_tier==1u && !p->sn_fallback_tried){
            Z8PbfBox saved_rect=v->rect;
            *v=p->overview;
            v->rect=saved_rect;
            p->sn_fallback_tried=1u;
            p->fast_tier=0u;
            pbf_page(p,PBF_READING,0u);
            return;
        }
        if(ok>0 && n>=0 && n<=8 && v->image.w>=128u && v->image.w==v->image.h && v->rect.w>0){
            int32_t rw=(int32_t)v->image.w;
            Z8PbfBox r=v->rect,ab=p->auto_box;
            int32_t bx=((ab.x-r.x)*rw)/r.w;
            int32_t by=((ab.y-r.y)*rw)/r.w;
            int32_t bw=(ab.w*rw)/r.w;
            int32_t bh=(ab.h*rw)/r.w;
            if(bw<48){bx-=(48-bw)/2;bw=48;}
            if(bh<48){by-=(48-bh)/2;bh=48;}
            if(bw>rw)bw=rw;
            if(bh>rw)bh=rw;
            bx=pbf_bound(bx,rw-bw);
            by=pbf_bound(by,rw-bh);
            Z8PbfBox bp={bx,by,bw,bh};
            int best_i=-1;
            int64_t best_num=0,best_den=1;
            int64_t area_p=(int64_t)bp.w*(int64_t)bp.h;
            for(int i=0;i<n;++i){
                Z8PbfBox c=v->boxes[i];
                if(c.x<0 || c.y<0 || c.w<48 || c.h<48 ||
                   c.x>rw-c.w || c.y>rw-c.h) continue;
                int32_t ix0=bp.x>c.x?bp.x:c.x;
                int32_t iy0=bp.y>c.y?bp.y:c.y;
                int32_t ix1=(bp.x+bp.w<c.x+c.w)?(bp.x+bp.w):(c.x+c.w);
                int32_t iy1=(bp.y+bp.h<c.y+c.h)?(bp.y+bp.h):(c.y+c.h);
                if(ix1<=ix0 || iy1<=iy0) continue;
                int64_t inter=(int64_t)(ix1-ix0)*(int64_t)(iy1-iy0);
                int64_t uni=area_p+(int64_t)c.w*(int64_t)c.h-inter;
                if(uni>0 && inter*4>=uni){
                    if(best_i<0 || inter*best_den>best_num*uni){
                        best_i=i;best_num=inter;best_den=uni;
                    }
                }
            }
            v->boxes[0]=(best_i>=0)?v->boxes[best_i]:bp;
            v->count=1u;v->sel=0u;v->detail=1u;v->hi_res=1u;v->auto_tried=1u;
            v->preview=0;v->preview_w=0u;v->preview_h=0u;
            p->auto_roi=2u;
            pbf_page(p,PBF_ANALYZE,0u);
            return;
        }
        *v=p->overview;
        v->detail=0u;v->hi_res=0u;v->auto_tried=1u;
        v->preview=0;v->preview_w=0u;v->preview_h=0u;
        p->auto_fallback_done=1u;
        p->auto_roi=2u;
        pbf_page(p,PBF_ANALYZE,0u);
        return;
    }
    int local=v->phase==PBF_READING;
    if(ok<=0 || n<0 || n>8 || (local && (v->image.w<128u || v->image.w!=v->image.h))){
        if(local)*v=p->overview;
        pbf_page(p,local?PBF_MOVE:PBF_ERROR,ok<0?0u:PBF_SOURCE);
        return;
    }
    v->count=(uint32_t)n;v->sel=0u;v->detail=local?1u:0u;
    v->hi_res=local?1u:0u;v->auto_tried=local?1u:0u;
    v->preview=0;v->preview_w=0u;v->preview_h=0u;
    if(!n){
        if(!local){pbf_move(p,PBK_OPEN);return;}
        /* r5: One-shot 45 MP Primary rescue if manual ROI fast Screen-Nail returned n == 0 */
        if(p->fast_tier==1u && !p->sn_fallback_tried){
            Z8PbfBox saved_rect=v->rect;
            *v=p->overview;
            v->rect=saved_rect;
            p->sn_fallback_tried=1u;
            p->fast_tier=0u;
            pbf_page(p,PBF_READING,0u);
            return;
        }
        *v=p->overview;
        pbf_page(p,PBF_MOVE,PBF_NOFACE);
        return;
    }
    /* The UI must never see the unverified candidate array. */
    p->screening=1u;p->passed=0;
    pbf_page(p,PBF_ANALYZE,0u);
}

/* PBJ_REPLY publishes the outcome for exactly one copied 96x96 tile.
 * Compact in place, preserving left-to-right navigation across sources. */
static P0_UX_P0_SEC __attribute__((noinline)) int pbf_screen(Z8Pbf *p,unsigned job,uint64_t now){
    Z8PbfView *v=&p->view;
    if(job==PBJ_REPLY){
        unsigned err=p->result;
        PBF_SET(p->job,PBJ_IDLE);
        if(err && !PBF_IS_QUALITY_ERR(err)){
            p->screening=0;v->count=0;
            pbf_page(p,PBF_ERROR,err);return 1;
        }
        if(!err){
            Z8PbfBox b=v->boxes[v->sel];
            unsigned i=p->passed++;
            while(i && v->boxes[i-1].x*2+v->boxes[i-1].w>b.x*2+b.w){
                v->boxes[i]=v->boxes[i-1];i--;
            }
            v->boxes[i]=b;
        }
        v->sel++;
    }else if(job!=PBJ_IDLE){
        if(now-p->started>UINT64_C(6000000)){pbf_cancel(p);return -1;}
        return 1;
    }
    while(v->sel<v->count){
        /* A region can only suppress another proposal after verification. */
        Z8PbfBox b=v->boxes[v->sel];
        unsigned i=0;
        for(;i<p->passed;i++){
            Z8PbfBox a=v->boxes[i];
            int dx=2*(b.x-a.x)+b.w-a.w,dy=2*(b.y-a.y)+b.h-a.h;
            int r=(a.w+b.w)/3;
            if(dx*dx+dy*dy<r*r)break;
        }
        if(i<p->passed){v->sel++;continue;}
        p->crop_geom.valid=0;
        pbf_start_analyze(p,now);
        if(PBF_GET(p->job)!=PBJ_IDLE)return 1;
        if(!PBF_IS_QUALITY_ERR(v->error)){p->screening=0;v->count=0;return 1;}
        v->sel++;
    }
    p->screening=0;
    v->count=p->passed;
    uint32_t best=0u;
    for(uint32_t i=1u;i<v->count;i++){
        if(v->boxes[i].w>v->boxes[best].w)best=i;
    }
    v->sel=best;
    if(v->count)pbf_page(p,PBF_SELECT,0u);
    else if(v->detail){*v=p->overview;pbf_page(p,PBF_MOVE,PBF_NOFACE);}
    else pbf_move(p,PBK_OPEN);
    return 1;
}
/* Worker-only FSM. Return -1 detach, 0 native handling, 1 retain, 2 read snapshot, 3 read ROI. */
PBF_UI int z8_pbf_advance(Z8Pbf *p,uint32_t id,uint32_t epoch,uint32_t key,uint64_t now){
    Z8PbfView *v=&p->view;
    uint32_t event=PBF_GET(p->event);
    if(event){
        uint64_t ticket=PBF_GET(p->repeat_at);
        PBF_SET(p->event,0u);
        if(!v->phase && ticket!=(((uint64_t)epoch<<32)|id))return 0;
    }
    uint32_t job=PBF_GET(p->job);
    if (!v->phase) {
        if (job==PBJ_REPLY) { PBF_SET(p->job,PBJ_IDLE);job=PBJ_IDLE;}
        if (!id || event!=PBK_OPEN || job!=PBJ_IDLE || id!=PBF_GET(p->available)) return 0;
        volatile Z8EnrollSharedBlock *session = z8_enroll_shared_state();
        uint32_t request = PBF_GET(session->pb_req_seq);
        if (!request || request != session->pb_seen_ms || session->pb_stage < 2u ||
            session->pb_abort_seq == request || PBF_GET(p->batch_done_req) == request ||
            (session->photo_capture && session->photo_shot_seq != request)) return 0;
        p->screening=0;
        p->request_seq  = request;
        if (!session->photo_capture && p->batch_req_seq == request &&
            p->batch_target >= 1u && p->batch_target <= 8u) {
            p->request_gen         = p->batch_gen;
            p->request_vgen        = p->batch_vgen;
            p->target              = p->batch_target;
            p->replace_pose_1based = 0u;
            p->batch_active        = 1u;
        } else {
            const volatile Z8FaceP0UxMbox *um = z8_p0_ux_mbox();
            uint8_t repl = 0u, bnew = 0u;
            if (PBF_GET(um->c0.magic) == Z8_P0_UX_MBOX_MAGIC && um->c0.reserved[1] == request) {
                if (um->c0.reserved[0] <= 4u) repl = (uint8_t)um->c0.reserved[0];
                if ((um->c0.reserved[2] & Z8_P0_SESS_FLAG_BATCH_NEW) != 0u) bnew = 1u;
            }
            p->request_gen         = session->photo_gen;
            p->request_vgen        = session->photo_vgen;
            p->target              = session->photo_target;
            p->replace_pose_1based = repl;
            p->batch_active        = bnew;
        }
        if (p->target > 8u || request != PBF_GET(session->pb_req_seq)) return 0;
        v->target        = (uint8_t)p->target;
        v->fixed         = (uint8_t)(session->photo_capture ? 1u : 0u);
        v->auto_supp     = 0u;
        v->auto_core_cnt = 0u;
        v->batch_cont    = 0u;
        p->id=id;p->epoch=epoch;p->source_key=key;
        p->started=now;p->session_at=now;PBF_SET(p->lease_us,now);
        PBF_SET(p->cancel,0u);
        p->auto_roi=0u;p->auto_fallback_done=0u;
        p->sn_fallback_tried=0u;p->fast_tier=0u;
        PBF_SET(p->preview_valid,0u);
        v->sel=v->count=v->person=v->detail=0u;
        v->hi_res=v->auto_tried=0u;
        v->preview=0;v->preview_w=v->preview_h=0u;
        z8_diag_ev_enr_start(0u, p->target, p->request_seq);
        pbf_page(p,PBF_LOADING,0u);
        return 1;
    }
    int back_stays=(v->phase==PBF_SELECT && v->detail) ||
                   (v->phase==PBF_MOVE && v->count) ||
                   v->phase==PBF_READING || v->phase==PBF_ANALYZE ||
                   v->phase==PBF_CONFIRM || v->phase==PBF_SAVING;
    if (!id || id!=p->id || epoch!=p->epoch || p->source_key!=key ||
        now<p->session_at || now<p->started ||
        now-p->session_at>UINT64_C(90000000) ||
        (event==PBK_BACK && !back_stays)) {
        if (event==PBK_BACK && v->phase==PBF_DONE) {
            p->batch_req_seq = 0u;
            PBF_SET(p->batch_done_req, p->request_seq);
        }
        pbf_cancel(p);return -1;
    }
    if (v->fixed) {
        if (event == PBK_BACK && v->phase != PBF_SAVING) { pbf_cancel(p); return -1; }
        if (v->phase == PBF_READING && now - p->reading_at >= UINT64_C(9000000)) {
            pbf_page(p, PBF_ERROR, PBF_SOURCE); return 1;
        }
        if (v->phase == PBF_ERROR || v->phase == PBF_DONE) {
            if (event == PBK_OK && PBF_GET(p->armed) == v->phase) { pbf_cancel(p); return -1; }
            return 1;
        }
    }
    /* The GUI may detach or become obstructed after the key interrupt. */
    if (event!=PBK_BACK && PBF_GET(p->armed)!=v->phase) event=0u;
    if (v->phase == PBF_DONE) {
        if (event == PBK_OK) {
            if (!v->batch_cont) {
                p->batch_req_seq = 0u;
                PBF_SET(p->batch_done_req, p->request_seq);
            }
            pbf_cancel(p);
            return -1;
        }
        return 1;
    }
    if (v->phase == PBF_ERROR && PBF_IS_QUALITY_ERR(v->error) &&
        (event == PBK_OPEN || event == PBK_OK)) {
        /* The failed sample has not advanced the gallery. Reuse the
         * still-owned overview, never issue another read without OK.
         * Accepting OK as well as dial prevents dismissing into native
         * playback where OK toggles 100% zoom with no enrollment action. */
        if (v->detail && p->overview.image.y) *v = p->overview;
        if (v->image.y && v->image.w >= 160u && v->image.h >= 160u) {
            p->auto_roi = 0u;
            if (v->rect.w >= 12 && v->rect.w == v->rect.h && v->rect.x >= 0 && v->rect.y >= 0 &&
                v->rect.x <= (int32_t)v->image.w - v->rect.w &&
                v->rect.y <= (int32_t)v->image.h - v->rect.h)
                pbf_page(p, PBF_MOVE, 0u);
            else pbf_move(p, PBK_OPEN);
            return 1;
        }
        if (event == PBK_OK) { pbf_cancel(p); return -1; }
        return 1;
    }
    if (v->phase == PBF_ERROR && event == PBK_OK) {
        pbf_cancel(p);
        return -1;
    }
    if ((v->phase==PBF_SELECT || v->phase==PBF_CONFIRM) &&
        (v->count>8u || v->sel>=v->count)) {
        pbf_page(p,PBF_ERROR,PBF_NOFACE);return 1;
    }
    if (v->phase==PBF_LOADING) {
        if(now-p->started>=UINT64_C(3000000)) {pbf_cancel(p);return -1;}
        if (PBF_GET(p->armed)==PBF_LOADING){p->reading_at=now;return 2;}
    } else if(v->phase==PBF_MOVE) {
        if(event==PBK_BACK)pbf_page(p,PBF_SELECT,0u);
        else if(event==PBK_OK){p->auto_roi=0u;p->sn_fallback_tried=0u;p->fast_tier=0u;p->reading_at=now;p->overview=*v;pbf_page(p,PBF_READING,0u);}
        else if(event)pbf_move(p,event);
    } else if(v->phase==PBF_READING){
        if(event==PBK_BACK || now-p->reading_at>=UINT64_C(9000000)){
            if(p->auto_roi==1u){*v=p->overview;p->auto_roi=0u;pbf_page(p,PBF_SELECT,0u);}
            else pbf_page(p,PBF_MOVE,0u);
        } else if(PBF_GET(p->armed)==PBF_READING)return 3;
    } else if (v->phase==PBF_SELECT && v->count) {
        if(event==PBK_OPEN || event==PBK_BACK){
            p->auto_roi=0u;
            if(v->detail){
                *v=p->overview;
                if(v->rect.w>=12 && v->rect.w==v->rect.h)pbf_page(p,PBF_MOVE,0u);
                else pbf_move(p,PBK_OPEN);
            } else pbf_move(p,PBK_OPEN);
            return 1;
        }
        if(event==PBK_LEFT || event==PBK_RIGHT || event==PBK_UP || event==PBK_DOWN){
            int prev=(event==PBK_LEFT || event==PBK_UP);
            v->sel=(v->sel+(prev?v->count-1u:1u))%v->count;
            pbf_page(p,PBF_SELECT,0u);
        } else if(event==PBK_OK){
            if(!v->detail && !v->auto_tried){
                pbf_start_auto_roi(p,now);
                return 1;
            }
            if(job==PBJ_REPLY){PBF_SET(p->job,PBJ_IDLE);job=PBJ_IDLE;}
            if(job!=PBJ_IDLE){
                p->auto_roi=4u;p->started=now;
                pbf_page(p,PBF_ANALYZE,0u);
                return 1;
            }
            p->auto_roi=0u;
            return pbf_start_analyze(p,now);
        }
    } else if(v->phase==PBF_ANALYZE) {
        if(p->screening){
            if(event==PBK_BACK){pbf_cancel(p);return -1;}
            return pbf_screen(p,job,now);
        }
        if(p->auto_roi==2u || p->auto_roi==4u || p->auto_roi==5u){
            if(event==PBK_BACK){
                if((p->auto_roi==2u || p->auto_roi==5u) && v->hi_res)*v=p->overview;
                p->auto_roi=0u;
                pbf_page(p,PBF_SELECT,0u);
                return 1;
            }
            if(job==PBJ_REPLY){PBF_SET(p->job,PBJ_IDLE);job=PBJ_IDLE;}
            if(job==PBJ_IDLE){
                p->auto_roi=((p->auto_roi==2u || p->auto_roi==5u) && v->hi_res)?3u:0u;
                return pbf_start_analyze(p,now);
            }
            if(p->auto_roi==2u){p->auto_roi=5u;p->started=now;return 1;}
            if(now-p->started>=UINT64_C(1000000)){
                if(p->auto_roi==5u && v->hi_res)*v=p->overview;
                p->auto_roi=0u;
                pbf_page(p,PBF_ERROR,PBF_BUSY);
            }
            return 1;
        }
        if(event==PBK_BACK){
            uint32_t s=job;
            int aborted=(s==PBJ_IDLE || s==PBJ_ABORT);
            if(s==PBJ_LOAD || s==PBJ_QUEUE || s==PBJ_REPLY)
                aborted=__atomic_compare_exchange_n(&p->job,&s,PBJ_IDLE,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
            else if(s==PBJ_READY)
                aborted=__atomic_compare_exchange_n(&p->job,&s,PBJ_ABORT,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
            if(!aborted){pbf_cancel(p);return -1;}
            if(p->auto_roi==3u)*v=p->overview;
            p->auto_roi=0u;
            pbf_page(p,PBF_SELECT,0u);
            return 1;
        }
        if(job==PBJ_READY){
            if (v->fixed && (!PBF_GET(p->preview_valid) || p->preview_w < 16u || p->preview_h < 16u ||
                             p->preview_w > 96u || p->preview_h > 96u)) {
                pbf_cancel(p); pbf_page(p, PBF_ERROR, PBF_Q_CROP); return 1;
            }
            v->target = (uint8_t)p->target;
            v->pose   = (uint8_t)p->pose;
            v->person = p->person;
            v->preview=PBF_GET(p->preview_valid)?p->preview_rgb565:(const uint16_t *)0;
            v->preview_w=p->preview_w;
            v->preview_h=p->preview_h;
            PBF_SET(p->lease_us,now);
            pbf_page(p,PBF_CONFIRM,0u);
            return 1;
        }
        if(job==PBJ_REPLY){
            unsigned err=p->result;
            v->person=p->person;
            PBF_SET(p->job,PBJ_IDLE);
            /* r5: One-shot automatic 45 MP Primary rescue if fast Screen-Nail hit a quality error */
            if(PBF_IS_QUALITY_ERR(err) && p->fast_tier==1u && !p->sn_fallback_tried && !v->fixed){
                Z8PbfBox saved_rect=v->rect;
                *v=p->overview;
                v->rect=saved_rect;
                p->sn_fallback_tried=1u;
                p->fast_tier=0u;
                p->auto_roi=(p->auto_roi==3u)?1u:0u;
                p->reading_at=now;
                pbf_page(p,PBF_READING,0u);
                return 1;
            }
            if(PBF_IS_QUALITY_ERR(err) && !v->hi_res && !v->auto_tried && !p->auto_fallback_done){
                p->auto_fallback_done=1u;
                pbf_start_auto_roi(p,now);
                return 1;
            }
            pbf_page(p,PBF_ERROR,err?err:PBF_QUALITY);
            return 1;
        }
        if(now-p->started>UINT64_C(12000000)){
            z8_p0_ux_mbox()->c1.reserved[0] = (job & 0xFFu) | (3u << 16u);
            pbf_cancel(p);pbf_page(p,PBF_ERROR,PBF_BUSY);return 1;
        }
    } else if(v->phase==PBF_CONFIRM) {
        PBF_SET(p->lease_us,now);
        if(job==PBJ_REPLY){
            unsigned err=p->result;
            v->person=p->person;v->preview=0;
            PBF_SET(p->job,PBJ_IDLE);
            pbf_page(p,PBF_ERROR,err?err:PBF_CHANGED);
            return 1;
        }
        if(event==PBK_BACK){
            uint32_t rdy=PBJ_READY;
            __atomic_compare_exchange_n(&p->job,&rdy,PBJ_ABORT,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
            v->preview=0;
            if(p->auto_roi==3u)*v=p->overview;
            p->auto_roi=0u;
            pbf_page(p,PBF_SELECT,0u);
            return 1;
        }
        if(event==PBK_OK){
            volatile Z8AiUiState *u=z8_ai_ui_state();
            volatile Z8FaceVaultCtrl *vc=z8_face_vault_ctrl();
            if(p->gen!=u->fp_gallery_saved_gen || p->vgen!=vc->vault_saved_gen ||
               p->gen!=PBF_GET(u->fp_gallery_dirty_gen) || p->vgen!=PBF_GET(vc->vault_dirty_gen) ||
               u->enroll_state!=Z8_ENROLL_IDLE || PBF_GET(u->gal_save_status)==1u){
                uint32_t rdy=PBJ_READY;
                __atomic_compare_exchange_n(&p->job,&rdy,PBJ_ABORT,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
                v->preview=0;
                pbf_page(p,PBF_ERROR,PBF_BUSY);
                return 1;
            }
            PBF_SET(p->started,now);
            uint32_t rdy=PBJ_READY;
            if(__atomic_compare_exchange_n(&p->job,&rdy,PBJ_COMMIT,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)){
                v->preview=0;
                pbf_page(p,PBF_SAVING,0u);
                return 1;
            }
            v->preview=0;
            pbf_page(p,PBF_ERROR,PBF_CHANGED);
            return 1;
        }
    } else if(v->phase==PBF_SAVING) {
        if(job==PBJ_REPLY) {
            unsigned err=p->result;
            if (!err) {
                volatile Z8AiUiState *u=z8_ai_ui_state();
                volatile Z8FaceVaultCtrl *vc=z8_face_vault_ctrl();
                unsigned status=PBF_GET(u->gal_save_status);
                if (status==2u && vc->vault_loaded && vc->magic==Z8_FACE_VAULT_CTRL_MAGIC &&
                    u->fp_gallery_saved_gen==p->gen+1u && u->fp_gallery_dirty_gen==p->gen+1u &&
                    vc->vault_saved_gen==p->vgen+1u && vc->vault_dirty_gen==p->vgen+1u) {
                    uint32_t post_cnt = 1u;
                    if (p->person >= 1u && p->person <= 8u) {
                        const Z8FaceVault *vv = (const Z8FaceVault *)(uintptr_t)PBF_GET(vc->vault_ptr_va);
                        if (vv && vv->hdr.magic == Z8_FACE_VAULT_MAGIC) {
                            uint32_t cnt = 0u;
                            for (uint32_t si = 0u; si < Z8_FACE_VAULT_CORE_SLOTS; ++si) {
                                if (vv->entries[p->person - 1u][si].meta.valid) cnt++;
                            }
                            if (cnt >= 1u) post_cnt = cnt;
                        } else {
                            post_cnt = (uint32_t)(v->auto_core_cnt + 1u);
                            if (post_cnt > 4u) post_cnt = 4u;
                        }
                    }
                    v->person        = p->person;
                    v->pose          = (uint8_t)p->pose;
                    v->auto_core_cnt = (uint8_t)post_cnt;
                    if (!v->fixed && p->batch_active && !v->auto_supp && post_cnt < 4u &&
                        p->person >= 1u && p->person <= 8u) {
                        p->batch_req_seq = p->request_seq;
                        p->batch_target  = p->person;
                        p->batch_gen     = p->gen + 1u;
                        p->batch_vgen    = p->vgen + 1u;
                        p->batch_count   = (uint8_t)post_cnt;
                        v->batch_cont    = 1u;
                    } else {
                        p->batch_req_seq = 0u;
                        v->batch_cont    = 0u;
                    }
                    z8_p0_pb_publish_save_result((p->person >= 1u && p->person <= 8u) ? (int32_t)(p->person - 1u) : -1,
                                                 post_cnt, 0u, vc->vault_saved_gen);
                    pbf_page(p,PBF_DONE,0u);
                } else if(status==3u || now-p->started>UINT64_C(12000000)) err=PBF_SAVE;
                else return 1;
            } else {
                v->person=p->person;
            }
            PBF_SET(p->job,PBJ_IDLE);
            if (err) {
                z8_p0_pb_publish_save_result(-1, 0u, err, 0u);
                pbf_page(p,PBF_ERROR,err);
            }
        } else if (now-p->started>UINT64_C(12000000)) {
            pbf_cancel(p);pbf_page(p,PBF_ERROR,PBF_BUSY);
        }
    }
    return 1;
}

/* r4: Verify playback photo id strictly matches the newly written DCF photo stem (25 B)
 * recorded by src-fix37 ('P0DC'), preventing stale old-photo extraction after capture. */
static PBF_462 int p0_dcf_stem_matches_id(uint32_t id, uint32_t req) {
    volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
    if (PBF_GET(dc->c0.magic) != Z8_P0_DCF_CAP_MAGIC) return 1;
    if (PBF_GET(dc->dcf.closed_req_seq) != req || dc->dcf.path[0] == '\0') return 1;
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
    char cur_name[64];
    memset(cur_name, 0, sizeof(cur_name));
    if (((int (*)(uint32_t, char *))(uintptr_t)UINT64_C(0x407b95e4))(id, cur_name) != 0) {
        dc->c2.stem_wait_cnt = dc->c2.stem_wait_cnt + 1u;
        return 0;
    }
    for (uint32_t i = 0u; i < 25u; ++i) {
        if (cur_name[i] != dc->dcf.path[i]) {
            dc->c2.stem_wait_cnt = dc->c2.stem_wait_cnt + 1u;
            return 0;
        }
    }
    dc->c2.stem_match_cnt = dc->c2.stem_match_cnt + 1u;
#else
    (void)id;
#endif
    return 1;
}

/* r4: Worker-driven (200 Hz) auto-open for Shoot-Photo once Playback displays the newly shot photo,
 * eliminating dependency on key packets and verifying exact new-photo DCF stem match. */
PBF_462 int z8_pbf_try_auto_open(Z8Pbf *p, uint32_t id, uint32_t epoch) {
    if (!p || !id || !p->media || p->view.phase || PBF_GET(p->event) ||
        PBF_GET(p->visible) || PBF_GET(p->job) != PBJ_IDLE) return 0;
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (PBF_GET(sh->magic) != Z8_ENROLL_SHARED_MAGIC || sh->version != Z8_ENROLL_SHARED_VERSION) return 0;
    uint32_t req = PBF_GET(sh->pb_req_seq);
    if (!req || !sh->photo_capture || sh->pb_seen_ms != req || PBF_GET(sh->pb_stage) != 3u ||
        PBF_GET(sh->photo_shot_seq) != req || PBF_GET(sh->pb_abort_seq) == req || p->opened_seq == req) return 0;
    if (!p0_dcf_stem_matches_id(id, req)) return 0;
    p->opened_seq = req;
    PBF_SET(p->repeat_at, ((uint64_t)epoch << 32) | id);
    PBF_SET(p->event, PBK_OPEN);
    volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
    if (PBF_GET(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) {
        dc->c2.auto_open_cnt = dc->c2.auto_open_cnt + 1u;
    }
    return 1;
}

PBF_462 int z8_fp_photo_session_ex(uint32_t target, uint32_t capture,
                                   uint32_t replace_pose_1based, uint32_t session_flags) {
    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    if (sh) {
        volatile Z8AiUiState *ui = z8_ai_ui_state();
        volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
        if (target > 8u || (target && (target > ui->person_count || !ui->persons[target - 1u].valid)) ||
            ui->pending_gal_op || ui->enroll_state != Z8_ENROLL_IDLE) return 0;
        sh->photo_gen     = PBF_GET(ui->fp_gallery_dirty_gen);
        sh->photo_vgen    = PBF_GET(vc->vault_dirty_gen);
        sh->photo_target  = target;
        sh->photo_capture = capture;
        sh->pb_request_ms = (uint32_t)(ai_now_us() / 1000u);
        uint32_t nxt = sh->pb_req_seq + 1u;
        if (!nxt) nxt = 1u;
        /* r4/r5: Arm independent DCF write-complete mailbox ('P0DC') & reset Direct Confirm ('P0CF') */
        volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
        dc->c0.ver        = Z8_P0_DCF_CAP_VER;
        dc->c0.arm_seq    = nxt;
        PBF_SET(dc->c0.arm_active, capture ? 1u : 0u);
        PBF_SET(dc->c0.magic, Z8_P0_DCF_CAP_MAGIC);
        if (capture) {
            z8_p0_direct_arm_c0(nxt);
        }
        z8_p0_ux_mbox_ensure_init();
        volatile Z8FaceP0UxMbox *um = z8_p0_ux_mbox();
        um->c0.reserved[0] = (replace_pose_1based <= 4u) ? replace_pose_1based : 0u;
        um->c0.reserved[1] = nxt;
        um->c0.reserved[2] = session_flags;
        z8_p0_ux_publish_session_start((int32_t)target - 1,
                                       capture ? (uint32_t)P0_SRC_PHOTO_CAPTURE : (uint32_t)P0_SRC_ALBUM,
                                       Z8_P0_STRICT_FLAG_NONE);
        PBF_SET(sh->pb_req_seq, nxt);
        return 1;
    }
    return 0;
}

PBF_462 int z8_fp_photo_session(uint32_t target, uint32_t capture) {
    return z8_fp_photo_session_ex(target, capture, 0u,
                                  (target == 0u) ? Z8_P0_SESS_FLAG_BATCH_NEW : 0u);
}
/* Single-writer CPU0 key guard for direct Menu->Playback entry (0 LL/SC).
 * Only writes pb_ok_rel_seq / pb_abort_seq via stlr; never injects fake Play. */
static PBF_462 int pbf_album_key(int lv,const uint8_t *raw,uint32_t *d,uint64_t now){
    (void)lv;(void)now;
    volatile Z8EnrollSharedBlock *s=z8_enroll_shared_state();
    uint32_t req=PBF_GET(s->pb_req_seq);
    if(!req)return 0;
    uint32_t ack=PBF_GET(s->pb_seen_ms);
    uint32_t st=PBF_GET(s->pb_stage);
    uint32_t eff_st=(req!=ack)?1u:st;
    if(!eff_st || PBF_GET(s->pb_abort_seq)==req)return 0;
    int ok_down=(raw[0x2a] || raw[0x4a] || (d[0]&0x8000u) || (d[1]&1u) || (d[2]&0x8000u))?1:0;
    Z8Pbf *p=(Z8Pbf *)PBF_GET(s->pbf);
    unsigned visible=(p && PBF_GET(p->visible))?1u:0u;
    unsigned closing_drain=(eff_st>=2u && p && (p->held&256u))?1u:0u;
    if(!visible && !closing_drain && (raw[0x43] || raw[0x44] || (d[1]&0x8002u))){
        PBF_SET(s->pb_abort_seq,req);
        volatile Z8P0DcfCapMbox *dc_k = z8_p0_dcf_cap_mbox();
        if (PBF_GET(dc_k->c0.magic) == Z8_P0_DCF_CAP_MAGIC) {
            PBF_SET(dc_k->c0.arm_active, 0u);
        }
        /* r5: Dismissing Shoot-Photo Guide via MENU in LV stays cleanly in LV (no menu pop-up);
         * physical PLAY passes through so user enters Playback normally! */
        if (lv && s->photo_capture && (raw[0x43] || (d[1] & 0x8000u)) && !(raw[0x44] || (d[1] & 0x0002u))) {
            d[1] &= ~UINT32_C(0x00008000);
            return 1;
        }
        return 0;
    }
    if(eff_st==1u){
        if(ok_down){
            if(p)p->held|=264u;
            d[0]&=~0x8000u;d[1]&=~1u;d[2]&=~0x8000u;
            return 1;
        }
        if(p && !visible)p->held=0u;
        if(s->pb_ok_rel_seq!=req)PBF_SET(s->pb_ok_rel_seq,req);
    }
    return 0;
}

/* Called synchronously from the PB worker. Do not re-enter the GUI or
 * reinitialize the shared block while a file descriptor is held. */
PBF_UI int z8_pbf_interrupted(void){
    volatile Z8EnrollSharedBlock *sh=z8_enroll_shared_state();
    if(PBF_GET(sh->magic)!=Z8_ENROLL_SHARED_MAGIC || sh->version!=Z8_ENROLL_SHARED_VERSION)return 1;
    return pbf_interrupted((Z8Pbf *)PBF_GET(sh->pbf));
}

P0_UX_AFR_SEC int z8_p0_guide_is_active(void) {
    const volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (PBF_GET(sh->magic) != Z8_ENROLL_SHARED_MAGIC ||
        sh->version != Z8_ENROLL_SHARED_VERSION) return 0;
    uint32_t req = PBF_GET(sh->pb_req_seq);
    return (PBF_GET(sh->pb_stage) == 1u && sh->photo_capture &&
            req != 0u && req == PBF_GET(sh->pb_seen_ms) &&
            PBF_GET(sh->pb_abort_seq) != req &&
            PBF_GET(sh->photo_shot_seq) != req) ? 1 : 0;
}

static PBF_462 void p0_npu_latch_clear(volatile Z8P0DcfCapMbox *dc, uint32_t req) {
    if (!dc) return;
    uint32_t s = dc->c2.npu_latch_seq;
    PBF_SET(dc->c2.npu_latch_seq, (s + 1u) | 1u);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    dc->c2.npu_latch_req  = req;
    dc->c2.npu_latch_meta = 0u;
    dc->c2.npu_face_xy    = 0u;
    dc->c2.npu_face_wh    = 0u;
    dc->c2.npu_leye_xy    = 0u;
    dc->c2.npu_reye_xy    = 0u;
    dc->c2.npu_head_xy    = 0u;
    dc->c2.npu_head_wh    = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    PBF_SET(dc->c2.npu_latch_seq, (s + 2u) & ~1u);
}

/* Single-writer CPU2 50 Hz album-entry stage FSM (0 LL/SC on non-cacheable shared block).
 * Sole writer of pb_seen_ms, pb_stage, pb_since_ms, guide_frame, guide_track.
 * r5: Exact >=15% area-intersection check against [128,256)x[64,192) ignores dimmed-zone bystanders
 * and strictly blocks green lock on intruding/dual faces!
 * r7: Latches Nikon NPU face box + eyes on 3-frame green lock into P0DC.c2 (seqlock) so post-shutter
 * Shoot-Photo HD verification stays anchored to Nikon's NPU even when CPU Haar misses large/profile faces. */
static PBF_462 void guide_tick(volatile Z8EnrollSharedBlock *sh) {
    bb_proj_ctx_t pc = { .db = bb_read_subject_db(), .act_w = 384, .act_h = 256 };
    uint32_t old = PBF_GET(sh->guide_track), next = 0u;
    unsigned occupants = 0u;
    const z8_subject_group_t *locked_g = (const z8_subject_group_t *)0;
    bb_disp_rect_t locked_b = { 0 };
    bb_read_cv_dims(&pc.cv_w, &pc.cv_h);
    if (pc.db && pc.cv_w >= 64 && pc.cv_h >= 64 && pc.cv_w <= 4096 && pc.cv_h <= 4096) {
        uint32_t fid = PBF_GET(pc.db->frame_id);
        if (fid == sh->guide_frame) {
            if (old) PBF_SET(sh->guide_track, ((old >> 28) & 3u) == 3u ? 0u : old + (1u << 28));
            return;
        }
        sh->guide_frame = fid;
        for (unsigned i = 0u; i < Z8_MAX_GROUPS; i++) {
            const z8_subject_group_t *g = &pc.db->groups[i];
            if (g->state != Z8_SUBJ_STATE_ACTIVE || g->all_parts_expired) continue;
            bb_disp_rect_t b = { 0 };
            bb_project_part_to_disp(&pc, g, Z8_CAT_FACE_IND, &b);
            if (!b.valid || b.w <= 0 || b.h <= 0) continue;
            int32_t ix0 = (b.x > 128) ? b.x : 128;
            int32_t iy0 = (b.y >  64) ? b.y :  64;
            int32_t ix1 = (b.x + b.w < 256) ? (b.x + b.w) : 256;
            int32_t iy1 = (b.y + b.h < 192) ? (b.y + b.h) : 192;
            int32_t iw  = (ix1 > ix0) ? (ix1 - ix0) : 0;
            int32_t ih  = (iy1 > iy0) ? (iy1 - iy0) : 0;
            int32_t area  = b.w * b.h;
            int32_t inter = iw * ih;
            /* 1. Strictly ignore bystanders outside dimmed scrim (<15% bbox overlap with center box) */
            if (area <= 0 || inter * 100 < area * 15) continue;
            /* 2. Any occupant >=15%: dual/intruding face or poor centering/size blocks green lock */
            if (++occupants > 1u) { next = P0_MULTI; locked_g = (const z8_subject_group_t *)0; break; }
            /* Keep scanning even after a bad first face. A second face takes priority. */
            if (g->group_id < 0 || g->group_id > 255) continue;
            if (b.w > 124 || b.h > 124) { next = P0_LARGE; continue; }
            if (b.w < 46 || b.h < 46) { next = P0_SMALL; continue; }
            if (bb_i32_abs(b.cx - 192) > 24 || bb_i32_abs(b.cy - 128) > 24 ||
                b.x < 126 || b.y < 62 || b.x + b.w > 258 || b.y + b.h > 194) continue;
            unsigned x = (unsigned)(b.cx - 128), y = (unsigned)(b.cy - 64), size = (unsigned)((b.w + b.h) / 4);
            unsigned cnt = old >> 30;
            if (((old >> 20) & 255u) != (unsigned)g->group_id ||
                bb_i32_abs((int)(old & 127u) - (int)x) > 8 ||
                bb_i32_abs((int)((old >> 7) & 127u) - (int)y) > 8 ||
                bb_i32_abs((int)((old >> 14) & 63u) - (int)size) > 6) cnt = 0u;
            unsigned new_cnt = (cnt < 3u) ? (cnt + 1u) : 3u;
            next = x | (y << 7) | (size << 14) | ((unsigned)g->group_id << 20) | (new_cnt << 30);
            locked_g = g;
            locked_b = b;
        }
        if (fid != PBF_GET(pc.db->frame_id)) {
            next = 0u;
            locked_g = (const z8_subject_group_t *)0;
        } else {
            volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
            uint32_t req = PBF_GET(sh->pb_req_seq);
            if (next == P0_MULTI) {
                p0_npu_latch_clear(dc, req);
            } else if (locked_g && (next >> 30) == 3u) {
                int32_t fx = ((locked_b.x - 128) * 540 + 64) / 128;
                int32_t fy = ((locked_b.y -  64) * 540 + 64) / 128;
                int32_t fw = (locked_b.w * 540 + 64) / 128;
                int32_t fh = (locked_b.h * 540 + 64) / 128;
                if (fx < 0) { fw += fx; fx = 0; }
                if (fy < 0) { fh += fy; fy = 0; }
                if (fx + fw > 540) fw = 540 - fx;
                if (fy + fh > 540) fh = 540 - fy;
                if (fw >= 72 && fh >= 72) {
                    bb_disp_rect_t le = { 0 }, re = { 0 }, hb = { 0 };
                    bb_project_part_to_disp(&pc, locked_g, Z8_CAT_LEYE_IND, &le);
                    bb_project_part_to_disp(&pc, locked_g, Z8_CAT_REYE_IND, &re);
                    bb_project_part_to_disp(&pc, locked_g, Z8_CAT_HEAD_IND, &hb);
                    uint32_t has_eyes = 0u, has_head = 0u;
                    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
                    int32_t hx = 0, hy = 0, hw = 0, hh = 0;
                    if (le.valid && re.valid && fid == PBF_GET(pc.db->frame_id)) {
                        lx = ((le.cx - 128) * 540 + 64) / 128;
                        ly = ((le.cy -  64) * 540 + 64) / 128;
                        rx = ((re.cx - 128) * 540 + 64) / 128;
                        ry = ((re.cy -  64) * 540 + 64) / 128;
                        int32_t dx = rx - lx, dy = ry - ly;
                        int32_t d2 = dx * dx + dy * dy;
                        int32_t min_d = fw / 6;
                        if (lx >= 0 && lx < 540 && ly >= 0 && ly < 540 &&
                            rx >= 0 && rx < 540 && ry >= 0 && ry < 540 &&
                            d2 >= min_d * min_d) {
                            has_eyes = 1u;
                        }
                    }
                    if (hb.valid && hb.w > 0 && hb.h > 0 && fid == PBF_GET(pc.db->frame_id)) {
                        hx = ((hb.x - 128) * 540 + 64) / 128;
                        hy = ((hb.y -  64) * 540 + 64) / 128;
                        hw = (hb.w * 540 + 64) / 128;
                        hh = (hb.h * 540 + 64) / 128;
                        if (hx < 0) { hw += hx; hx = 0; }
                        if (hy < 0) { hh += hy; hy = 0; }
                        if (hx + hw > 540) hw = 540 - hx;
                        if (hy + hh > 540) hh = 540 - hy;
                        if (hw >= 48 && hh >= 48) {
                            has_head = 1u;
                        }
                    }
                    uint32_t s = dc->c2.npu_latch_seq;
                    PBF_SET(dc->c2.npu_latch_seq, (s + 1u) | 1u);
                    __atomic_thread_fence(__ATOMIC_RELEASE);
                    dc->c2.npu_latch_req  = req;
                    dc->c2.npu_latch_meta = Z8_P0_NPU_LATCH_VALID |
                                            (has_eyes ? Z8_P0_NPU_LATCH_HAS_EYES : 0u) |
                                            (has_head ? Z8_P0_NPU_LATCH_HAS_HEAD : 0u) |
                                            (((uint32_t)locked_g->group_id & 0xFFu) << Z8_P0_NPU_LATCH_GID_SH);
                    dc->c2.npu_face_xy    = ((uint32_t)fx & 0xFFFFu) | (((uint32_t)fy & 0xFFFFu) << 16u);
                    dc->c2.npu_face_wh    = ((uint32_t)fw & 0xFFFFu) | (((uint32_t)fh & 0xFFFFu) << 16u);
                    dc->c2.npu_leye_xy    = has_eyes ? (((uint32_t)lx & 0xFFFFu) | (((uint32_t)ly & 0xFFFFu) << 16u)) : 0u;
                    dc->c2.npu_reye_xy    = has_eyes ? (((uint32_t)rx & 0xFFFFu) | (((uint32_t)ry & 0xFFFFu) << 16u)) : 0u;
                    dc->c2.npu_head_xy    = has_head ? (((uint32_t)hx & 0xFFFFu) | (((uint32_t)hy & 0xFFFFu) << 16u)) : 0u;
                    dc->c2.npu_head_wh    = has_head ? (((uint32_t)hw & 0xFFFFu) | (((uint32_t)hh & 0xFFFFu) << 16u)) : 0u;
                    __atomic_thread_fence(__ATOMIC_RELEASE);
                    PBF_SET(dc->c2.npu_latch_seq, (s + 2u) & ~1u);
                }
            } else if (dc->c2.npu_latch_req == req &&
                       (dc->c2.npu_latch_meta & Z8_P0_NPU_LATCH_VALID) != 0u) {
                uint32_t meta = dc->c2.npu_latch_meta;
                uint32_t miss = ((meta >> Z8_P0_NPU_LATCH_MISS_SH) & Z8_P0_NPU_LATCH_MISS_MASK) + 1u;
                if (miss >= 10u) {
                    p0_npu_latch_clear(dc, req);
                } else {
                    uint32_t s = dc->c2.npu_latch_seq;
                    PBF_SET(dc->c2.npu_latch_seq, (s + 1u) | 1u);
                    __atomic_thread_fence(__ATOMIC_RELEASE);
                    dc->c2.npu_latch_meta = (meta & ~(Z8_P0_NPU_LATCH_MISS_MASK << Z8_P0_NPU_LATCH_MISS_SH)) |
                                            ((miss & Z8_P0_NPU_LATCH_MISS_MASK) << Z8_P0_NPU_LATCH_MISS_SH);
                    __atomic_thread_fence(__ATOMIC_RELEASE);
                    PBF_SET(dc->c2.npu_latch_seq, (s + 2u) & ~1u);
                }
            }
        }
    }
    PBF_SET(sh->guide_track, next);
}

#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
static P0_UX_AFR_SEC void p0_ensure_pb_worker_booted(void) {
    /* Cold-boot wakeup via FxRegistry.spare[3] (+0x38) so pb-fix37/worker() is alive
     * even when Playback has never been entered and 0 physical body keys were pressed!
     * (NOTE: spare[2] (+0x30) is owned by z8_nf_ptp.c Z8NfPtp*!) */
    uintptr_t reg_va = __atomic_load_n((const volatile uintptr_t *)(uintptr_t)Z8_NF_REGISTRY_ROOT_VA,
                                       __ATOMIC_ACQUIRE);
    if ((reg_va & 7u) != 0u || reg_va < UINT64_C(0xa00000000) || reg_va > UINT64_C(0xa40000000) - 64u) return;
    const volatile uint32_t *rh = (const volatile uint32_t *)reg_va;
    if (rh[0] != UINT32_C(0x47525846) /* 'FXRG' */) return;
    /* Only kick once while g->playback (+0x10) is still NULL */
    uintptr_t pb_rt = __atomic_load_n((const volatile uintptr_t *)(reg_va + 16u), __ATOMIC_ACQUIRE);
    if (pb_rt != 0u) return;
    uintptr_t fn = __atomic_load_n((const volatile uintptr_t *)(reg_va + 56u), __ATOMIC_ACQUIRE);
    if ((fn & 3u) != 0u || fn < UINT64_C(0x40196000) || fn >= UINT64_C(0x401a0000)) return;
    volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
    if (PBF_GET(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) {
        dc->c2.pb_boot_kicks = dc->c2.pb_boot_kicks + 1u;
    }
    ((void (*)(void))fn)();
}
#else
static inline void p0_ensure_pb_worker_booted(void) {}
#endif

PBF_462 void z8_fp_album_tick(void) {
    if (z8_nf_is_safe_bypass()) return;
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (PBF_GET(sh->magic) != Z8_ENROLL_SHARED_MAGIC ||
        sh->version != Z8_ENROLL_SHARED_VERSION) return;
    volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
    if (__atomic_load_n((const volatile uint32_t *)(uintptr_t)UINT64_C(0xa1171b050),
                        __ATOMIC_ACQUIRE) != 0u) {
        if (sh->pb_stage) PBF_SET(sh->pb_stage, 0u);
        if (PBF_GET(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) PBF_SET(dc->c0.arm_active, 0u);
        return;
    }
#endif
    uint32_t now_ms = (uint32_t)(ai_now_us() / 1000u);
    uint32_t req = PBF_GET(sh->pb_req_seq);
    if (req != sh->pb_seen_ms) {
        p0_npu_latch_clear(dc, req);
        sh->pb_since_ms = now_ms;
        sh->guide_frame = 0u;
        PBF_SET(sh->guide_track, 0u);
        PBF_SET(sh->pb_stage, 1u);
        PBF_SET(sh->pb_seen_ms, req);
    }
    uint32_t st = sh->pb_stage;
    if (!st) return;
    Z8Pbf *p = (Z8Pbf *)PBF_GET(sh->pbf);
    unsigned visible = (p && PBF_GET(p->visible)) ? 1u : 0u;
    if (!visible && !z8_p0_direct_is_active() && sh->pb_seen_ms != 0u &&
        PBF_GET(sh->pb_abort_seq) == sh->pb_seen_ms) {
        PBF_SET(sh->pb_stage, 0u);
        if (PBF_GET(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) PBF_SET(dc->c0.arm_active, 0u);
        return;
    }
    int lv = ai_in_photo_lv();
    int in_menu = (ai_current_view() == (uintptr_t)UINT64_C(0x0A02842828)) ? 1 : 0;
    if (visible) {
        sh->pb_since_ms = now_ms;
        return;
    }
    if (st == 4u) {
        /* r5 Zero-Playback Direct Confirm active in LiveView! */
        if (sh->photo_capture && PBF_GET(sh->pbf) == 0u) {
            p0_ensure_pb_worker_booted();
        }
        if (z8_p0_direct_is_active()) {
            sh->pb_since_ms = now_ms;
            return;
        }
        /* While burst shooting is still holding S2 or flushing DCF frames,
         * keep stage 4 armed so z8_p0_direct_poll() can start after burst quiesce. */
        {
            uint64_t now_u = ai_now_us();
            uint64_t last_act = (PBF_GET(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC)
                                ? PBF_GET(dc->dcf.last_activity_us) : 0ULL;
            if (__atomic_load_n(&sh->key_filter.s2_phys_down, __ATOMIC_ACQUIRE) != 0u ||
                (last_act != 0ULL && now_u >= last_act && (now_u - last_act) < UINT64_C(1000000))) {
                sh->pb_since_ms = now_ms;
                return;
            }
        }
        if ((p && p->opened_seq == req) || (uint32_t)(now_ms - sh->pb_since_ms) > 5000u) {
            PBF_SET(sh->pb_stage, 0u);
            if (PBF_GET(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) PBF_SET(dc->c0.arm_active, 0u);
        }
        return;
    }
    if (st == 1u && PBF_GET(sh->pbf) == 0u) {
        /* Guarantee CPU2 pb-fix37/worker() is alive on cold boot for BOTH Shoot & Album! */
        p0_ensure_pb_worker_booted();
    }
    if (st == 1u && sh->photo_capture) {
        int dc_ok    = (PBF_GET(dc->c0.magic) == Z8_P0_DCF_CAP_MAGIC) ? 1 : 0;
        int dcf_open = (dc_ok && PBF_GET(dc->dcf.open_req_seq) == req) ? 1 : 0;
        int dcf_done = (dc_ok && PBF_GET(dc->dcf.closed_req_seq) == req &&
                        dc->dcf.path[0] != '\0') ? 1 : 0;
        if (dcf_done) {
            if (PBF_GET(sh->photo_shot_seq) != req) {
                PBF_SET(sh->photo_shot_seq, req);
            }
            /* Zero Playback jump: stay in LiveView, hand directly to pb-fix37/worker()! */
            sh->pb_since_ms = now_ms;
            PBF_SET(sh->pb_stage, 4u);
            return;
        }
        if (PBF_GET(sh->photo_shot_seq) != req) {
            if (lv) {
                guide_tick(sh);
                sh->pb_since_ms = now_ms;
            }
            if ((uint32_t)(now_ms - sh->pb_request_ms) > 90000u ||
                (!lv && !in_menu && !dcf_open && (uint32_t)(now_ms - sh->pb_since_ms) > 6000u)) {
                PBF_SET(sh->pb_stage, 0u);
                if (dc_ok) PBF_SET(dc->c0.arm_active, 0u);
            }
            return;
        }
        /* Physical S2 observed -> wait cleanly in LiveView for DCF write-complete (NO PLAY pulse!) */
        if (!dcf_open && (uint32_t)(now_ms - sh->pb_since_ms) > 3000u) {
            /* Shutter blocked (e.g. AF-S focus priority) -> restore Guide automatically */
            PBF_SET(sh->photo_shot_seq, 0u);
            sh->pb_since_ms = now_ms;
        } else if ((uint32_t)(now_ms - sh->pb_since_ms) > 10000u) {
            PBF_SET(sh->pb_stage, 0u);
            if (dc_ok) PBF_SET(dc->c0.arm_active, 0u);
        }
        return;
    }
    uint32_t lim = (st == 3u) ? 90000u : (st == 2u) ? 12000u : 3500u;
    if ((uint32_t)(now_ms - sh->pb_since_ms) > lim) {
        PBF_SET(sh->pb_stage, 0u);
        return;
    }
    unsigned avail = (p && PBF_GET(p->available)) ? 1u : 0u;
    if (st == 1u) {
        int ok_rel = (PBF_GET(sh->pb_ok_rel_seq) == sh->pb_seen_ms) ? 1 : 0;
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
        uint32_t kbuf[11];
        memset(kbuf, 0, sizeof(kbuf));
        ((void (*)(void *))(uintptr_t)UINT64_C(0x40d27274))(kbuf);
        int ok_held = ((kbuf[0] & 0x8000u) || (kbuf[1] & 1u) || (kbuf[2] & 0x8000u)) ? 1 : 0;
        if (!in_menu && !lv && (!ok_held || ok_rel)) {
            sh->pb_since_ms = now_ms;
            PBF_SET(sh->pb_stage, avail ? 3u : 2u);
        }
#else
        if (!in_menu && !lv && ok_rel) {
            sh->pb_since_ms = now_ms;
            PBF_SET(sh->pb_stage, avail ? 3u : 2u);
        }
#endif
    } else if (st == 2u) {
        if (lv || in_menu) {
            PBF_SET(sh->pb_stage, 0u);
            return;
        }
        if (avail) {
            sh->pb_since_ms = now_ms;
            PBF_SET(sh->pb_stage, 3u);
        }
    } else if (st == 3u) {
        if (lv || in_menu) {
            PBF_SET(sh->pb_stage, 0u);
            return;
        }
    }
}

static void z8_fp_hotkey_sync_during_grid(volatile Z8AiUiState *u, uint32_t *decoded_words) {
    uint32_t st = __atomic_load_n(&u->hotkey_state, __ATOMIC_ACQUIRE);
    if (st == 0u && u->hotkey_prev_down == 0u) return;
    uint32_t f2_mask = z8_fp_f2_active_mask();
    uint32_t down = 0u;
    for (uint32_t b = 0u; b < Z8_FP_F2_BTN_COUNT; ++b) {
        if ((f2_mask & (UINT32_C(1) << b)) == 0u) continue;
        const Z8FpF2BtnInfo *bi = z8_fp_f2_btn_info(b);
        if (bi && (decoded_words[bi->word_idx] & bi->bit_mask) != 0u) {
            down = 1u;
            /* Suppress the long-pressed f2 trigger key ONLY until physical release so
             * holding Play/DISP/Sub-C past 600 ms never conflicts with the new grid,
             * while fresh presses after release still work normally inside the grid. */
            if (st == 2u) {
                decoded_words[bi->word_idx] &= ~bi->bit_mask;
            }
        }
    }
    u->hotkey_prev_down = down;
    if (!down && st != 0u) {
        __atomic_store_n(&u->hotkey_state, 0u, __ATOMIC_RELEASE);
    }
}

/* Poll pending f2 hotkey hold on the 200 Hz live_ui_poll() thread so real physical
 * body buttons (whose ExMCU SPI decoder @ 0x41020F80 only fires on press/release
 * edges, never periodically while held) reliably pop the 2x4 VIP Grid at 600 ms.
 * Placed in .ai_core (.text) so .face_ux grows by only a single 4 B BL! */
static __attribute__((noinline)) void z8_fp_hotkey_poll_long_press(void) {
    volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) != Z8_AI_UI_STATE_MAGIC) return;
    if (__atomic_load_n(&u->hotkey_state, __ATOMIC_ACQUIRE) != 1u) return;

    if (z8_fp_f2_active_mask() == 0u ||
        !ai_in_photo_lv() ||
        z8_p0_direct_is_active() ||
        z8_p0_grid_is_active() ||
        z8_face_insp_is_active() ||
        __atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE) != Z8_ENROLL_IDLE) {
        uint32_t exp = 1u;
        (void)__atomic_compare_exchange_n(&u->hotkey_state, &exp, 0u, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        return;
    }

    uint64_t down_us = __atomic_load_n(&u->hotkey_down_us, __ATOMIC_ACQUIRE);
    uint64_t now = ai_now_us();
    if (now < down_us || (now - down_us) < Z8_FP_HOTKEY_LONG_US) return;

    uint32_t exp = 1u;
    if (__atomic_compare_exchange_n(&u->hotkey_state, &exp, 2u, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&u->hotkey_down_us, __ATOMIC_ACQUIRE) != down_us) {
            /* Ultra-rare ABA guard if a new press began mid-preemption */
            uint32_t exp2 = 2u;
            (void)__atomic_compare_exchange_n(&u->hotkey_state, &exp2, 1u, 0,
                                              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            return;
        }
        __atomic_fetch_add(&u->fp_hotkey_enrolls, 1u, __ATOMIC_RELAXED);
        z8_p0_grid_open(0u);
    }
}

void z8_fp_on_key_decode(const uint8_t *raw_body, uint32_t *decoded_words) {
    if (!raw_body || !decoded_words) return;
    if (z8_nf_is_safe_bypass()) return;

    volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) != Z8_AI_UI_STATE_MAGIC) return;

    int in_lv = ai_in_photo_lv();
    uint64_t now = ai_now_us();

    /* --- Path 00: r5 Zero-Playback Direct Confirm Dialog (full-viewport over LiveView) --- */
    if (z8_p0_direct_is_active()) {
        z8_fp_track_lv_af_and_lr_lease(u, 0, raw_body, decoded_words, now, 0);
        if (z8_p0_direct_handle_keys(raw_body, decoded_words)) return;
    }

    volatile Z8EnrollSharedBlock *sh_pb = z8_enroll_shared_state();
    if (PBF_GET(sh_pb->magic) == Z8_ENROLL_SHARED_MAGIC &&
        sh_pb->version == Z8_ENROLL_SHARED_VERSION) {
        if (pbf_album_key(in_lv, raw_body, decoded_words, now)) return;
        if (!in_lv) {
            uint32_t req = PBF_GET(sh_pb->pb_req_seq);
            uint32_t st  = PBF_GET(sh_pb->pb_stage);
            Z8Pbf *p = (Z8Pbf *)PBF_GET(sh_pb->pbf);
            if (p && req != 0u && PBF_GET(sh_pb->pb_abort_seq) != req &&
                (st == 3u || (st == 2u && PBF_GET(p->available) && PBF_GET(sh_pb->pb_ok_rel_seq) == req)) &&
                pbf_key(p, u->fp_hotkey_btn, raw_body, decoded_words, now)) return;
        }
    }
    /* --- Path 0A: P0 2x4 Avatar Grid UI (reuses 600x380 Inspector Canvas, 0 extra heap!) --- */
    if (z8_p0_grid_is_active()) {
        z8_fp_hotkey_sync_during_grid(u, decoded_words);
        z8_fp_track_lv_af_and_lr_lease(u, 0, raw_body, decoded_words, now, 0);
        Z8P0GridDispatch disp;
        if (z8_p0_grid_handle_keys(ai_in_any_lv(), raw_body, decoded_words, now, &disp)) {
            if (disp.gal_op != Z8_GAL_OP_NONE) {
                __atomic_store_n(&u->pending_gal_arg, disp.gal_arg, __ATOMIC_RELEASE);
                __atomic_store_n(&u->pending_gal_op, disp.gal_op, __ATOMIC_RELEASE);
                if (disp.need_save_kick) {
                    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask,
                                      Z8_NF_SAVE_FACEGAL | Z8_NF_SAVE_FACEVAULT, __ATOMIC_RELEASE);
                }
            } else if (disp.open_inspector) {
                z8_face_insp_open((uint32_t)disp.ev.target_slot);
            } else if (disp.start_enroll && in_lv) {
                /* r4: Unified 2-entry dispatch (Shoot-Photo / From-Album only) + unified pre-flight checks! */
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
                int is_video_sw = (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0xA03BD062C) != 0u ||
                                   *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A03D7C94C) != 0u) ? 1 : 0;
                int play_ok = ((uint32_t (*)(void))(uintptr_t)UINT64_C(0x403ac964))() ? 1 : 0;
#else
                int is_video_sw = 0;
                int play_ok = 1;
#endif
                if (!is_video_sw) {
                    uint32_t t1 = (disp.ev.target_slot >= 0) ? (uint32_t)(disp.ev.target_slot + 1) : 0u;
                    uint32_t sflg = (t1 == 0u) ? Z8_P0_SESS_FLAG_BATCH_NEW : 0u;
                    if (disp.ev.enroll_source == (uint32_t)P0_SRC_PHOTO_CAPTURE) {
                        (void)z8_fp_photo_session_ex(t1, 1u, disp.replace_pose_1based, sflg);
                    } else if (disp.ev.enroll_source == (uint32_t)P0_SRC_ALBUM && play_ok) {
                        if (z8_fp_photo_session_ex(t1, 0u, disp.replace_pose_1based, sflg)) {
                            /* Never call Menu-only 0x403b1bb0() from LiveView/ExMCU key-decode:
                             * it hardcodes from_view=MenuView (corrupting Menu->state=2) and skips
                             * 0x404bf520(0x40000) so lv_stream stays stuck at 2 (black LCD).
                             * Inject Nikon's genuine PLAY press bit into decoded_words[1] so the
                             * LiveView GUI task stops lv_stream (2->4) and enters Playback cleanly. */
                            Z8Pbf *p_arm = (Z8Pbf *)PBF_GET(sh_pb->pbf);
                            if (p_arm) p_arm->held |= 264u;
                            decoded_words[1] |= UINT32_C(0x00000002);
                        }
                    }
                }
            }
            return;
        }
    }
    /* --- Path 0B: 600x380 Visual Face Sample Inspector Wall (works in Photo & Video LV!) --- */
    if (z8_face_insp_is_active()) {
        z8_fp_track_lv_af_and_lr_lease(u, 0, raw_body, decoded_words, now, 0);
        int32_t  reenter_slot = -1;
        uint32_t del_gal_arg  = UINT32_MAX;
        if (z8_face_insp_handle_keys(ai_in_any_lv(), raw_body, decoded_words,
                                     &reenter_slot, &del_gal_arg)) {
            if (del_gal_arg != UINT32_MAX) {
                __atomic_store_n(&u->pending_gal_arg, del_gal_arg, __ATOMIC_RELEASE);
                __atomic_store_n(&u->pending_gal_op, Z8_GAL_OP_DEL_SAMPLE, __ATOMIC_RELEASE);
                __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask,
                                  Z8_NF_SAVE_FACEGAL | Z8_NF_SAVE_FACEVAULT, __ATOMIC_RELEASE);
            }
            if (reenter_slot >= 0 && in_lv) {
                /* r4: Sample Inspector OK jumps directly to 2-entry Supplement/Replace Source Picker! */
                uint32_t sel_s = z8_face_vault_ctrl()->insp_sel_sample & 7u;
                z8_p0_grid_open_source_pick_slot((uint8_t)reenter_slot,
                    (sel_s < Z8_FACE_VAULT_CORE_SLOTS) ? (uint8_t)(sel_s + 1u) : 0u);
            }
            return;
        }
    }

    /* --- Path 1: On-Camera Face Enrollment + Physical-Release OK Anti-Leak Filter --- */
    if (z8_fp_handle_enroll_keys(u, in_lv, raw_body, decoded_words, now)) {
        z8_fp_track_lv_af_and_lr_lease(u, in_lv, raw_body, decoded_words, now, 0);
        return;
    }

    /* Track live Photo-LV S1/AF-ON & bounded manual L/R lease even when hotkey is OFF! */
    z8_fp_track_lv_af_and_lr_lease(u, in_lv, raw_body, decoded_words, now, 1);

    /* --- Path 2: Native Photo f2 Quick Hotkey (0..16 bound buttons; DEFAULT 0 -> immediate return!) --- */
    uint32_t f2_mask = z8_fp_f2_active_mask();
    if (f2_mask == 0u || !in_lv) {
        __atomic_store_n(&u->hotkey_state, 0u, __ATOMIC_RELEASE);
        u->hotkey_prev_down = 0u;
        return;
    }

    uint32_t down = 0u;
    for (uint32_t b = 0u; b < Z8_FP_F2_BTN_COUNT; ++b) {
        if ((f2_mask & (UINT32_C(1) << b)) == 0u) continue;
        const Z8FpF2BtnInfo *bi = z8_fp_f2_btn_info(b);
        if (bi && (decoded_words[bi->word_idx] & bi->bit_mask) != 0u) {
            down = 1u;
            /* Suppress bound button(s) ONLY while enabled & held in Photo LiveView! */
            decoded_words[bi->word_idx] &= ~bi->bit_mask;
        }
    }
    uint32_t prev = u->hotkey_prev_down;
    u->hotkey_prev_down = down;

    if (down && !prev) {
        __atomic_store_n(&u->hotkey_state, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&u->hotkey_down_us, now, __ATOMIC_RELEASE);
        __atomic_store_n(&u->hotkey_state, 1u, __ATOMIC_RELEASE);
    } else if (down && __atomic_load_n(&u->hotkey_state, __ATOMIC_ACQUIRE) == 1u) {
        uint64_t down_us = __atomic_load_n(&u->hotkey_down_us, __ATOMIC_ACQUIRE);
        if (now >= down_us && (now - down_us) >= Z8_FP_HOTKEY_LONG_US) {
            /* r4: Long press >= 600 ms -> Open 2x4 Avatar Grid directly in LiveView! */
            uint32_t exp = 1u;
            if (__atomic_compare_exchange_n(&u->hotkey_state, &exp, 2u, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_fetch_add(&u->fp_hotkey_enrolls, 1u, __ATOMIC_RELAXED);
                z8_p0_grid_open(0u);
            }
        }
    } else if (!down && prev) {
        uint32_t prev_st = __atomic_exchange_n(&u->hotkey_state, 0u, __ATOMIC_ACQ_REL);
        if (prev_st == 1u) {
            uint64_t down_us = __atomic_load_n(&u->hotkey_down_us, __ATOMIC_ACQUIRE);
            if (now >= down_us && (now - down_us) >= Z8_FP_HOTKEY_LONG_US) {
                /* Release arrived >= 600 ms before the 200 Hz poll tick: still open 2x4 Grid!
                 * Seed nav_prev with live key mask (typically 0) since no trailing release
                 * packet will arrive before the user's first nav/MENU press inside the grid. */
                __atomic_fetch_add(&u->fp_hotkey_enrolls, 1u, __ATOMIC_RELAXED);
                z8_p0_grid_open(0u);
                __atomic_store_n(&z8_p0_grid_view()->c0.grid.nav_prev,
                                 p0_face_grid_decode_hw_keys(raw_body, decoded_words, 0),
                                 __ATOMIC_RELEASE);
            } else {
                /* Short press < 600 ms -> Toggle Registered Face Priority ON <-> OFF */
                volatile z8_faceprio_state_t *fp = ai_fp_state();
                if (fp) {
                    uint32_t cur = __atomic_load_n(&fp->mode, __ATOMIC_ACQUIRE);
                    uint32_t nxt = (cur == Z8_FP_MODE_REID) ? Z8_FP_MODE_OFF : Z8_FP_MODE_REID;
                    __atomic_store_n(&fp->mode, nxt, __ATOMIC_RELEASE);
                    __atomic_store_n(&z8_nf_ctrl()->reserved[0], nxt, __ATOMIC_RELEASE);
                    if (nxt == Z8_FP_MODE_OFF) {
                        __atomic_store_n(&u->fp_active_vip_blue, 0u, __ATOMIC_RELEASE);
                    } else {
                        __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_ACT_FACE_START, __ATOMIC_RELEASE);
                    }
                    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, Z8_NF_SAVE_FACEPRIO, __ATOMIC_RELEASE);
                    __atomic_fetch_add(&u->fp_hotkey_toggles, 1u, __ATOMIC_RELAXED);
                    if (nxt == Z8_FP_MODE_REID) {
                        /* Persistent ON indicator takes over immediately; cancel any prior OFF toast. */
                        u->hotkey_toast_until_us = 0u;
                        __atomic_store_n(&u->hotkey_toast_code, Z8_AI_HUD_NONE, __ATOMIC_RELEASE);
                    } else {
                        u->hotkey_toast_until_us = now + Z8_FP_TOAST_DURATION_US;
                        __atomic_store_n(&u->hotkey_toast_code, Z8_AI_HUD_FP_OFF, __ATOMIC_RELEASE);
                    }
                }
            }
        }
    }
}

/* ============================================================================
 * 5. LiveView 60x60 Nikon-Native Face Priority HUD Badge (Zero ROM Assets)
 * ============================================================================ */

/* Encodes HUD status into non-zero u32 with bit 30 set (0x40000000, disjoint from S&Q 0x80000000).
 * Bit 29 (0x20000000) selects the 384x96 Chinese Nikon enrollment card;
 * Bit 28 (0x10000000) selects the 600x380 Grid/Inspector;
 * 0x48xxxxxx / 0x4Cxxxxxx select full-viewport Guide / Direct Confirm;
 * otherwise selects the compact 60x60 Face Priority ON/OFF badge! */
ENROLL_WIRE_SECTION uint32_t z8_ai_hud_status(void) {
    if (z8_nf_is_safe_bypass() || !z8_nf_mod_enabled(Z8_NF_MOD_FACEPRIO)) return 0u;
    z8_fp_hotkey_poll_long_press();
    if (z8_p0_direct_is_active()) {
        return z8_p0_direct_hud_status();
    }
    if (z8_p0_grid_is_active()) {
        return z8_p0_grid_hud_status();
    }
    if (z8_face_insp_is_active()) {
        const volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
        uint32_t dseq = __atomic_load_n(&vc->insp_dirty_seq, __ATOMIC_ACQUIRE);
        return UINT32_C(0x40000000) | Z8_AI_HUD_INSPECTOR_BIT |
               ((dseq & 0xFFFFFu) << 8u) | (vc->insp_sel_sample & 7u);
    }
    volatile Z8AiUiState *u = z8_ai_ui_state();
    if (__atomic_load_n(&u->magic, __ATOMIC_ACQUIRE) != Z8_AI_UI_STATE_MAGIC) return 0u;

    uint64_t now = ai_now_us();
    uint32_t es = __atomic_load_n(&u->enroll_state, __ATOMIC_ACQUIRE);
    if (es != Z8_ENROLL_IDLE) {
        uint32_t code = __atomic_load_n(&u->enroll_hud_code, __ATOMIC_ACQUIRE);
        if (code == Z8_AI_HUD_NONE) code = Z8_AI_HUD_ENROLL_AIM;
        const volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
        if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC &&
            sh->hud_view.phase != Z8_UX_IDLE) {
            uint32_t dseq = __atomic_load_n(&sh->hud_dirty_seq, __ATOMIC_ACQUIRE);
            uint32_t af_h = (__atomic_load_n(&sh->key_filter.af_key_held, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
            uint32_t aseq = (uint32_t)__atomic_load_n(&sh->key_filter.af_key_edge_seq, __ATOMIC_ACQUIRE);
            uint32_t mix  = (dseq + aseq) & 0x7FFFFu;
            return UINT32_C(0x40000000) | Z8_AI_HUD_ENROLL_CARD_BIT |
                   (af_h << 27u) | (mix << 8u) | (code & 0xFFu);
        }
    }

    const volatile Z8EnrollSharedBlock *guide = z8_enroll_shared_state();
    if (z8_p0_guide_is_active() && ai_in_photo_lv()) {
        uint32_t track = PBF_GET(guide->guide_track);
        uint32_t cue = (track >> 30) == 3u ? P0_READY :
                       (track >> 30) ? P0_STEADY : (track & 0xEu);
        uint32_t tgt   = PBF_GET(guide->photo_target) & 0xFu;
        return UINT32_C(0x48000000) | (tgt << 4u) | cue;
    }

    /* Brief OFF confirmation icon (1.8 s after toggling ON -> OFF via f2 hotkey) */
    uint32_t tc = __atomic_load_n(&u->hotkey_toast_code, __ATOMIC_ACQUIRE);
    if (tc != Z8_AI_HUD_NONE) {
        if (tc == Z8_AI_HUD_FP_OFF && u->hotkey_toast_until_us != 0u && now < u->hotkey_toast_until_us) {
            return ai_in_any_lv() ? (UINT32_C(0x40000000) | Z8_AI_HUD_FP_OFF) : 0u;
        }
        __atomic_store_n(&u->hotkey_toast_code, Z8_AI_HUD_NONE, __ATOMIC_RELEASE);
    }

    /* Persistent Face Priority active badge: stay lit across Photo & Video LiveView
     * for as long as Registered Face Priority (Z8_FP_MODE_REID) remains ON. */
    const volatile z8_faceprio_state_t *fp = ai_fp_state();
    if (fp &&
        __atomic_load_n(&fp->magic, __ATOMIC_ACQUIRE) == Z8_FACEPRIO_STATE_MAGIC &&
        __atomic_load_n(&fp->mode, __ATOMIC_ACQUIRE) == Z8_FP_MODE_REID &&
        ai_in_any_lv()) {
        return UINT32_C(0x40000000) | Z8_AI_HUD_FP_ON;
    }
    return 0u;
}

/* ============================================================================
 * 5b. Pillar 4: Nikon-Native Monochrome/Amber 60x60 Transparent HUD Icon
 *     Placed in .face_ux.text.hud (0 B in .ai_core, 0 bitmap font tables!)
 * ============================================================================ */

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST)
#define HUD_UX_TEXT   __attribute__((section(".face_ux.text.hud"), minsize, noinline))
#else
#define HUD_UX_TEXT
#endif

static inline int32_t hud_abs32(int32_t v) { return (v < 0) ? -v : v; }

/* Subpixel (4x4 supersampled, 240x240 -> scaled to mark space) Nikon vector mark evaluator:
 * returns 0=transparent, 1=white/grey bracket or slashed silhouette, 2=amber star/silhouette */
static HUD_UX_TEXT uint32_t hud_eval_subpx(int32_t qx, int32_t qy, int is_off) {
    /* Map 240x240 subpixel canvas (center 120) symmetrically onto mark box
     * [44..172] x [20..156] (center 110, 88; span ~136 -> ~196 subpx = 49 px ink + halo). */
    int32_t dx_c = qx - 120;
    int32_t dy_c = qy - 120;
    int32_t mx = 110 + ((dx_c >= 0) ? ((dx_c * 34 + 24) / 49) : -((-dx_c * 34 + 24) / 49));
    int32_t my =  88 + ((dy_c >= 0) ? ((dy_c * 34 + 24) / 49) : -((-dy_c * 34 + 24) / 49));

    if (mx < 44 || mx > 172 || my < 20 || my > 156) return 0u;

    if (is_off) {
        /* Crisp diagonal slash with clean knockout halo separating slash from icon */
        if (mx >= 48 && mx <= 162 && my >= 30 && my <= 146) {
            int32_t d = hud_abs32((mx - 48) - (my - 32));
            if (d <= 6) return 1u;
            if (d <= 12) return 0u;
        }
    } else {
        /* Top-right priority star with knockout around adjacent corner rail */
        int32_t sx = hud_abs32(mx - 151), sy = my - 20;
        if (sy <= 42 && ((sy < 16 && sx <= (sy + 1) / 2) ||
            (sy >= 16 && sy < 27 && sx <= 21 - (sy - 16)) ||
            (sy >= 27 && sx <= 10 + (sy - 27) / 4 && sx >= sy - 33))) return 2u;
    }

    /* AF corner brackets: outer box [48..168) x [24..152) */
    if (mx >= 48 && mx < 168 && my >= 24 && my < 152) {
        int32_t bx = mx - 48, by = my - 24;
        int in_br_gap = (!is_off && bx >= 84 && by < 42);
        if (!in_br_gap) {
            int near_h = (by < 9 || by >= 119) && (bx < 34 || bx >= 86);
            int near_v = (bx < 9 || bx >= 111) && (by < 34 || by >= 94);
            if (near_h || near_v) return 1u;
        }
    }

    /* Minimalist head circle: center (106, 64), r = 19q */
    int32_t hdx = mx - 106, hdy = my - 64;
    if (hdx * hdx + hdy * hdy <= 19 * 19) return is_off ? 1u : 2u;

    /* Shoulders dome: center (106, 138), r = 42q, y in [92..134] */
    if (my >= 92 && my <= 134 && mx >= 66 && mx <= 146) {
        int32_t bdx = mx - 106, bdy = my - 138;
        if (bdx * bdx + bdy * bdy <= 42 * 42) return is_off ? 1u : 2u;
    }
    return 0u;
}

HUD_UX_TEXT void z8_ai_hud_compose_rgba(uint32_t hud_status, uint32_t rot_mode, uint8_t *rgba_out) {
    (void)rot_mode;
    if (!rgba_out) return;
    const uint32_t W = Z8_AI_HUD_FP_ICON_SIZE;
    const uint32_t H = Z8_AI_HUD_FP_ICON_SIZE;
    memset(rgba_out, 0, W * H * 4u);

    uint32_t code = hud_status & 0xFFu;
    int is_off = (code == Z8_AI_HUD_FP_OFF) ? 1 : 0;

    /* Exact Nikon Z8 native OSD palette: white brackets + amber portrait/star when ON,
     * monochrome cool grey with diagonal slash when OFF. */
    uint8_t mr = is_off ? 184u : 255u;
    uint8_t mg = is_off ? 188u : 255u;
    uint8_t mb = is_off ? 196u : 255u;

    /* Pass 1: 4x4 supersampled AA foreground + 450 B ink bitmask for outer halo */
    uint8_t ink_mask[(Z8_AI_HUD_FP_ICON_SIZE * Z8_AI_HUD_FP_ICON_SIZE + 7u) / 8u];
    memset(ink_mask, 0, sizeof(ink_mask));

    for (uint32_t y = 0u; y < H; ++y) {
        for (uint32_t x = 0u; x < W; ++x) {
            uint32_t sr = 0u, sg = 0u, sb = 0u, sa = 0u, hits = 0u;
            for (uint32_t sy = 0u; sy < 4u; ++sy) {
                int32_t qy = (int32_t)(y * 4u + sy);
                for (uint32_t sx = 0u; sx < 4u; ++sx) {
                    int32_t qx = (int32_t)(x * 4u + sx);
                    uint32_t t = hud_eval_subpx(qx, qy, is_off);
                    if (t == 0u) continue;
                    hits++;
                    if (t == 1u) { sr += mr; sg += mg; sb += mb; sa += 255u; }
                    else         { sr += 247u; sg += 215u; sb += 35u; sa += 255u; }
                }
            }
            if (hits > 0u) {
                uint32_t idx = y * W + x;
                if (hits >= 4u) ink_mask[idx >> 3u] |= (uint8_t)(1u << (idx & 7u));
                uint8_t *o = rgba_out + idx * 4u;
                o[0] = (uint8_t)((sr + hits / 2u) / hits);
                o[1] = (uint8_t)((sg + hits / 2u) / hits);
                o[2] = (uint8_t)((sb + hits / 2u) / hits);
                o[3] = (uint8_t)((sa + 8u) / 16u);
            }
        }
    }

    /* Pass 2: Crisp 2.5 px pure-black outer halo composited BEHIND AA edges */
    for (int32_t y = 0; y < (int32_t)H; ++y) {
        for (int32_t x = 0; x < (int32_t)W; ++x) {
            uint8_t *o = rgba_out + ((uint32_t)y * W + (uint32_t)x) * 4u;
            if (o[3] == 255u) continue;
            uint32_t best_d2 = 99u;
            for (int32_t dy = -3; dy <= 3; ++dy) {
                int32_t ny = y + dy;
                if (ny < 0 || ny >= (int32_t)H) continue;
                for (int32_t dx = -3; dx <= 3; ++dx) {
                    int32_t nx = x + dx;
                    if (nx < 0 || nx >= (int32_t)W) continue;
                    uint32_t d2 = (uint32_t)(dx * dx + dy * dy);
                    if (d2 > 7u || d2 >= best_d2) continue;
                    uint32_t ni = (uint32_t)ny * W + (uint32_t)nx;
                    if ((ink_mask[ni >> 3u] & (1u << (ni & 7u))) != 0u) {
                        best_d2 = d2;
                    }
                }
            }
            if (best_d2 <= 7u) {
                uint32_t ha = (best_d2 <= 4u) ? 230u : 155u;
                uint32_t fa = o[3];
                uint32_t out_a = fa + ((ha * (255u - fa) + 127u) / 255u);
                if (out_a > 0u) {
                    o[0] = (uint8_t)((o[0] * fa) / out_a);
                    o[1] = (uint8_t)((o[1] * fa) / out_a);
                    o[2] = (uint8_t)((o[2] * fa) / out_a);
                    o[3] = (uint8_t)(out_a > 255u ? 255u : out_a);
                }
            }
        }
    }
}

#if (defined(__aarch64__) && !defined(V71R7_HOST_TEST)) || defined(PFR_TEST)
/* Z8 still playback, CPU2 only. Private 4:2:2 preview decoder generated
 * from src-fix37/codec/preview_reader.c. No LiveView or video surfaces. */
#include "z8_pbface.h"
#include <stddef.h>
#if defined(__aarch64__) && !defined(PFR_TEST)
#define PBF_FV __attribute__((section(".face_vault.playframe"),noinline,minsize))
#define PBF_LU __attribute__((section(".v71r7_lut_core.text.playframe"),noinline,minsize))
#else
#define PBF_FV
#define PBF_LU
#endif
typedef struct {int32_t maxcode[18];uint16_t first[17],offset[17];uint8_t vals[256];uint16_t look[512];} pfr_LpHuffman;
typedef struct {
    pfr_LpHuffman table[2][2]; uint16_t q[2][64];
    const uint8_t *p,*end; uint32_t acc; int bits,invalid;
} pfr_LpJpeg;
static const uint8_t pfr_zigzag[64]={0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,
    28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};
static PBF_FV int pfr_huffman(pfr_LpHuffman *t,const uint8_t *pfr_bits,const uint8_t *vals,uint32_t count){
    uint32_t code=0,k=0;
    for(uint32_t i=0;i<512u;i++)t->look[i]=0;
    for(uint32_t len=1;len<=16u;len++){
        uint32_t n=pfr_bits[len-1u];
        t->first[len]=(uint16_t)code;t->offset[len]=(uint16_t)k;
        if(k+n>count||code+n>=(1u<<len))return -1;
        for(uint32_t i=0;i<n;i++,k++,code++){
            t->vals[k]=vals[k];
            if(len<=9u)for(uint32_t f=0;f<(1u<<(9u-len));f++)t->look[(code<<(9u-len))|f]=(uint16_t)(len<<8|vals[k]);
        }
        t->maxcode[len]=n?(int32_t)code-1:-1;
        code<<=1;
    }
    return k==count?0:-1;
}
static PBF_FV void pfr_refill(pfr_LpJpeg *j){
    while(j->bits<=24){
        if(j->p==j->end) break;
        uint32_t b=*j->p++;
        if(b==255u && (j->p==j->end || *j->p++!=0u)) {
            j->invalid=1;break;
        }
        j->acc=(j->acc<<8)|b;j->bits+=8;
    }
}
static PBF_FV int32_t pfr_bits(pfr_LpJpeg *j,uint32_t n){
    pfr_refill(j);if(j->bits<(int)n){j->invalid=1;return 0;}j->bits-=(int)n;
    return (int32_t)((j->acc>>j->bits)&((1u<<n)-1u));
}
static PBF_FV int32_t pfr_symbol(pfr_LpJpeg *j,const pfr_LpHuffman *t){
    pfr_refill(j);
    if(j->bits>=9){
        uint32_t e=t->look[(j->acc>>(j->bits-9))&511u];
        if(e){j->bits-=(int)(e>>8);return (int32_t)(e&255u);}
    }
    for(int len=j->bits>=9?10:1;len<=16 && len<=j->bits;len++){
        int32_t code=(int32_t)((j->acc>>(j->bits-(int)len))&((1u<<len)-1u));
        if(code<=t->maxcode[len]){
            j->bits-=(int)len;
            return t->vals[(uint32_t)t->offset[len]+(uint32_t)code-t->first[len]];
        }
    }
    return -1;
}
static int32_t pfr_extend(int32_t v,uint32_t n){return v<(int32_t)(1u<<(n-1u))?v-(int32_t)((1u<<n)-1u):v;}
#define pfr_MUL(v,c) ((int64_t)(v)*(int64_t)(c))
static PBF_FV void pfr_idct_pass(int32_t *p,int step,int shift){
    int64_t z2=p[2*step],z3=p[6*step],z1=pfr_MUL(z2+z3,4433);
    int64_t t2=z1+pfr_MUL(z3,-15137),t3=z1+pfr_MUL(z2,6270);
    int64_t t0=((int64_t)p[0]+p[4*step])*8192,t1=((int64_t)p[0]-p[4*step])*8192;
    int64_t t10=t0+t3,t13=t0-t3,t11=t1+t2,t12=t1-t2;
    t0=p[7*step];t1=p[5*step];t2=p[3*step];t3=p[step];
    int64_t z4,z5;
    z1=t0+t3;z2=t1+t2;z3=t0+t2;z4=t1+t3;z5=pfr_MUL(z3+z4,9633);
    t0=pfr_MUL(t0,2446);t1=pfr_MUL(t1,16819);t2=pfr_MUL(t2,25172);t3=pfr_MUL(t3,12299);
    z1=pfr_MUL(z1,-7373);z2=pfr_MUL(z2,-20995);z3=pfr_MUL(z3,-16069)+z5;z4=pfr_MUL(z4,-3196)+z5;
    t0+=z1+z3;t1+=z2+z4;t2+=z2+z3;t3+=z1+z4;
    int64_t r=1<<(shift-1);
    p[0]=(t10+t3+r)>>shift;p[7*step]=(t10-t3+r)>>shift;
    p[step]=(t11+t2+r)>>shift;p[6*step]=(t11-t2+r)>>shift;
    p[2*step]=(t12+t1+r)>>shift;p[5*step]=(t12-t1+r)>>shift;
    p[3*step]=(t13+t0+r)>>shift;p[4*step]=(t13-t0+r)>>shift;
}
static uint8_t pfr_clamp8(int32_t v){return v<0?0u:v>255?255u:(uint8_t)v;}
/* One pfr_block into plane (w x h, cropped at the right and bottom edges). */
static PBF_LU int pfr_block(pfr_LpJpeg *j,const pfr_LpHuffman *dc,const pfr_LpHuffman *ac,const uint16_t *q,int32_t *pred,
                 uint8_t *plane){
    const uint32_t w=8,h=8,x0=0,y0=0;
    int32_t d[64];
    int32_t s=pfr_symbol(j,dc);
    if(s<0||s>11)return -1;
    if(s)*pred+=pfr_extend(pfr_bits(j,(uint32_t)s),(uint32_t)s);
    uint32_t last=0;
    if(plane)for(uint32_t i=1;i<64u;i++)d[i]=0;
    if (*pred< -2048 || *pred>2047) return -1;
    d[0]=*pred*(int32_t)q[0];
    for(uint32_t k=1;k<64u;){
        s=pfr_symbol(j,ac);
        if(s<0)return -1;
        uint32_t run=(uint32_t)s>>4,n=(uint32_t)s&15u;
        if(n>10)return -1;
        if(!n){if(!run)break;if(run!=15u||k>48u)return -1;k+=16u;continue;}
        k+=run;if(k>63u)return -1;
        int32_t val=pfr_bits(j,n);if(plane)d[pfr_zigzag[k]]=pfr_extend(val,n)*(int32_t)q[k];last=k;k++;
    }
    if(!plane)return 0;
    uint32_t cols=x0<w?(w-x0<8u?w-x0:8u):0u,rows=y0<h?(h-y0<8u?h-y0:8u):0u;
    if(!last){
        uint8_t v=pfr_clamp8(((d[0]+4)>>3)+128);
        for(uint32_t y=0;y<rows;y++){uint8_t *o=plane+(size_t)(y0+y)*w+x0;for(uint32_t x=0;x<cols;x++)o[x]=v;}
        return 0;
    }
    for(uint32_t i=0;i<8u;i++){
        int32_t *c=d+i;
        if(!(c[8]|c[16]|c[24]|c[32]|c[40]|c[48]|c[56])){int32_t v=c[0]*4;for(uint32_t r=0;r<8u;r++)c[8u*r]=v;}
        else pfr_idct_pass(c,8,11);
    }
    for(uint32_t y=0;y<rows;y++){
        pfr_idct_pass(d+8u*y,1,18);
        uint8_t *o=plane+(size_t)(y0+y)*w+x0;for(uint32_t x=0;x<cols;x++)o[x]=pfr_clamp8(d[8u*y+x]+128);
    }
    return 0;
}
#ifndef PFR_TEST
#define PFR_ROM(a,t) ((t)(uintptr_t)(a))
#define pfr_path PFR_ROM(0x407b95e4,int(*)(uint32_t,char*))
#define pfr_open PFR_ROM(0x402dd4f8,int32_t(*)(const char*,uint32_t,uint32_t))
#define pfr_close PFR_ROM(0x402dd558,uint32_t(*)(int32_t))
#define pfr_seek PFR_ROM(0x402dd8e8,uint32_t(*)(int32_t,int64_t,uint32_t,uint64_t*))
#define pfr_read PFR_ROM(0x402dd6c8,uint32_t(*)(int32_t,void*,uint32_t,uint32_t*))
#define pfr_alloc PFR_ROM(0x40d2c408,void*(*)(uint32_t,uint32_t))
#define pfr_free PFR_ROM(0x40d2c448,void(*)(void*))
#define pfr_paused() (__atomic_load_n((const uint32_t *)(uintptr_t)UINT64_C(0xa1171b050),__ATOMIC_ACQUIRE))
#endif
#if !defined(PFR_TEST)
extern int z8_pbf_interrupted(void);
#elif !defined(PFR_INTERRUPT)
#define z8_pbf_interrupted() 0
#endif
#define PFR_MAX (384u*1024u)
enum {
    PFR_STREAM_PREFIX     = 4u, /* MPF main scan cut short during transfer */
    PFR_STREAM_OVERVIEW   = 0u, /* 640x424 MPF[1] / NEF MakerNote preview (in-RAM) */
    PFR_STREAM_SCREENNAIL = 1u, /* 1620x1080 MPF[2] 0x40010002 / NEF SubIFD[2] (streamed) */
    PFR_STREAM_PRIMARY    = 2u  /* 45 MP MPF[0] / NEF SubIFD[0] / non-MPF primary (streamed) */
};
typedef struct {
    int32_t fd; uint32_t size;
    uint8_t *buf;
    uint32_t vw,vh,main,upto;
    uint32_t max_side;      /* 0 -> default 480; Shoot-Photo center-50% uses 540 */
    uint8_t  stream_mode;   /* PFR_STREAM_* */
    uint8_t  center_50;     /* 1 = exact centered 50% short-edge square */
    Z8PbfBox rect;
    uint64_t start;
} PfrFile;
static PBF_LU int pfr_get(PfrFile *file,uint32_t pos,uint32_t bytes);
#ifndef PFR_TEST
static inline uint64_t pfr_tick(void){uint64_t n;__asm__ volatile("mrs %0,cntpct_el0":"=r"(n));return n;}
static inline uint64_t pfr_freq(void){uint64_t f;__asm__ volatile("mrs %0,cntfrq_el0":"=r"(f));return f;}
#define pfr_yield() PFR_ROM(0x40187b00,int32_t(*)(uint32_t))(1)
#elif !defined(PFR_CLOCK)
#define pfr_tick() 0ull
#define pfr_freq() 1ull
#define pfr_yield() ((void)0)
#endif
static PBF_FV int pfr_stop(PfrFile *f){
    /* r4b: 8 s budget so full 45 MP 8256x5504 Fine* JPEG/NEF software ROI decode never times out on A53! */
    return pfr_paused() || z8_pbf_interrupted() || pfr_tick()-f->start>=pfr_freq()*8;
}
/* Baseline scans on the Z8 have no restart index. Preserve the predictor and
 * bit reservoir, and seek back over the unread end of the previous chunk.
 * The final EOI was checked separately. */
static PBF_LU int pfr_chunk(PfrFile *f,uint32_t at){
    uint32_t n=f->main-at;
    if(n>PFR_MAX)n=PFR_MAX;
    f->upto=at+n;
    return pfr_get(f,at,n)?(int)n:0;
}
/* Absolute bounds for the selected JPEG stream (Screen-Nail, MPF primary, or Nikon SubIFD).
 * Do not consult the rest of the container once this stream is selected. */
static PBF_LU int pfr_main(PfrFile *f,uint32_t off,uint32_t len){
    if(len<4096||len>67108864||off>f->size||len>f->size-off)return 0;
    f->main=off+len-2;
    if(!pfr_get(f,f->main,2)||f->buf[0]!=255||f->buf[1]!=217)return 0;
    return pfr_chunk(f,off);
}
#undef pfr_MUL
static inline uint32_t pfr_be(const uint8_t *p){return ((uint32_t)p[0]<<8)|p[1];}
static inline uint32_t pfr_le(const uint8_t *p){return ((uint32_t)p[1]<<8)|p[0];}
static inline uint32_t pfr_le32(const uint8_t *p){return pfr_le(p)|(pfr_le(p+2)<<16);}
/* A PTP copy can end inside the main scan when HDF grows a JPEG after
 * the camera cached its old size. Only publish rectangles for which every
 * required MCU decoded. No fabricated EOI, grey padding or partial rows. */
static __attribute__((noinline)) int pfr_prefix_crop(PfrFile *f,uint32_t w,uint32_t h,
    uint32_t o,uint32_t *left,uint32_t *top,uint32_t *sw,uint32_t *sh,uint32_t *step){
    if(w!=8256||h!=5504)return 0;
    if(f->center_50){
        /* Keep the true optical center. This narrower crop cannot reuse
         * the shutter latch projected on a 540-pixel screen nail. */
        *left=(w-640)/2;*top=(h-640)/2;*sw=*sh=320;*step=2;
        return 1;
    }
    /* The upper 3024 complete lines map to a 588 x 216 overview. */
    *left=12;*top=0;*sw=588;*sh=216;*step=14;
    if(!f->vw)return 1;
    uint32_t x=f->rect.x,y=f->rect.y,l=f->rect.w;
    if(f->vw!=(o>=6?216u:588u)||f->vh!=(o>=6?588u:216u))return 0;
    if(o==3||o==6)x=f->vw-x-l;
    if(o==3||o==8)y=f->vh-y-l;
    if(o>=6){uint32_t t=x;x=y;y=t;}
    if(l>216||x>588-l||y>216-l)return 0;
    *left+=x*14;*top=y*14;
    unsigned scale=(l*14+479)/480;
    *step=scale;*sw=*sh=(l*14/scale)&~1u;
    return *sw>=16;
}
static PBF_FV int pfr_decode(pfr_LpJpeg *j,PfrFile *f,uint32_t n,
    uint8_t *out,uint32_t cap,Z8PbfImage *im,uint32_t orient){
    const uint8_t *p=f->buf;
    if(n<10 || pfr_be(p)!=0xffd8 || (!f->main&&pfr_be(p+n-2)!=0xffd9))return 0;
    const uint8_t *end=p+n-(f->main?0:2);
    uint32_t flags=0,w=0,h=0;
    p+=2;
    while(1){
        if(end-p<4 || p[0]!=255)return 0;
        uint32_t tag=p[1],len=pfr_be(p+2);
        if(len<2||len>(uint32_t)(end-p)-2)return 0;
        const uint8_t *s=p+4,*e=p+2+len;p=e;
        if(tag==0xc0){
            if(len!=17||(flags&64)||s[0]!=8||s[5]!=3||s[6]!=1||s[7]!=0x21||s[8]!=0||
               s[9]!=2||s[10]!=0x11||s[11]!=1||s[12]!=3||s[13]!=0x11||s[14]!=1)return 0;
            w=pfr_be(s+3);h=pfr_be(s+1);
            if(w>8256||h>5504||w<240||h<160||((w|h)&1)||(!f->main&&(w>640||h>480)))return 0;
            flags|=64;
        }else if(tag==0xdb){
            while(s<e){
                uint32_t i=*s++;
                if(i>1||e-s<64||(flags&(1u<<i)))return 0;
                flags|=1u<<i;
                for(uint32_t k=0;k<64;k++){if(!*s)return 0;j->q[i][k]=*s++;}
            }
        }else if(tag==0xc4){
            while(s<e){
                uint32_t i=*s++,count=0;
                if((i&0xeeu) || e-s<16)return 0;
                uint32_t fbit=4u<<((i>>4)*2+(i&1));
                if(flags&fbit)return 0;
                flags|=fbit;
                for(uint32_t k=0;k<16;k++)count+=s[k];
                if(!count||count>256 || e-s<(int)count+16 ||
                   pfr_huffman(&j->table[i>>4][i&1],s,s+16,count))return 0;
                s+=16+count;
            }
        }else if(tag==0xda){
            if(flags!=127||len!=12||s[0]!=3||s[1]!=1||s[2]!=0||s[3]!=2||s[4]!=17||
               s[5]!=3||s[6]!=17||s[7]!=0||s[8]!=63||s[9]!=0)return 0;
            break;
        }else if((tag<0xe0 || tag>0xef) && tag!=0xfe)return 0;
    }
    int32_t pred[3]={0};
    j->p=p;j->end=end;j->bits=j->invalid=0;j->acc=0;
    uint32_t left=0,top=0,sw=w,sh=h,step=1;
    if(f->stream_mode==PFR_STREAM_PREFIX){
        if(!pfr_prefix_crop(f,w,h,orient,&left,&top,&sw,&sh,&step))return 0;
    }else if(f->main){
        uint32_t cap_side=f->max_side?f->max_side:480u;
        if(f->center_50){
            if(f->stream_mode==PFR_STREAM_SCREENNAIL && (w<960u||h<640u))return 0;
            uint32_t smin=(w<h)?w:h;
            uint32_t span=(smin/2u)&~1u;
            if(span<160u)return 0;
            step=(span+cap_side-1u)/cap_side;
            if(!step)step=1u;
            sw=sh=(span/step)&~1u;
            if(sw<160u)return 0;
            left=((w-sw*step)/2u)&~1u;
            top=((h-sh*step)/2u)&~1u;
        }else{
            uint32_t vw=f->vw,vh=f->vh,x=(uint32_t)f->rect.x,y=(uint32_t)f->rect.y,l=(uint32_t)f->rect.w;
            /* Invert the EXIF quarter turn, then sample on the stored chroma grid. */
            if(orient==3||orient==6)x=vw-x-l;
            if(orient==3||orient==8)y=vh-y-l;
            if(orient>=6){uint32_t t=x;x=y;y=t;t=vw;vw=vh;vh=t;}
            uint32_t a=vw*h,b=vh*w;
            if(w<=vw||h<=vh||(a>b?a-b:b-a)>b/50)return 0;
            uint32_t span=(l*w/vw)&~1u;
            if(l*h/vh<span)span=(l*h/vh)&~1u;
            if(span<16u)return 0;
            step=(span+cap_side-1u)/cap_side;
            if(!step)step=1u;
            sw=sh=(span/step)&~1u;
            if(sw<16u)return 0;
            uint32_t cx2=(2u*x+l)*w/vw;
            uint32_t cy2=(2u*y+l)*h/vh;
            uint32_t bw=sw*step,bh=sh*step;
            left=(cx2>bw)?(((cx2-bw)/2u)&~1u):0u;
            top=(cy2>bh)?(((cy2-bh)/2u)&~1u):0u;
            if(left+bw>w)left=(w-bw)&~1u;
            if(top+bh>h)top=(h-bh)&~1u;
        }
    }
    if(cap<sw*sh*3u/2u)return 0;
    uint32_t ow=(orient>=6)?sh:sw,bottom=top+sh*step,right=left+sw*step;
    for(uint32_t y=0;y<bottom;y+=8)for(uint32_t x=0;x<w;x+=16){
        uint8_t m[4][64];
        if(!x){
            if(y && !(y&127u))pfr_yield();
            if(pfr_stop(f))return 0;
        }
        if(f->main){
            if(f->upto<f->main && j->end-j->p<2048){
                int nread=pfr_chunk(f,f->upto-(uint32_t)(j->end-j->p));
                if(!nread)return 0;
                j->p=f->buf;j->end=j->p+nread;
            }
        }
        int hit=y+8>top && x+16>left && x<right;
        for(uint32_t i=0;i<4;i++){
            uint32_t chroma=i>=2;
            if(pfr_block(j,&j->table[0][chroma],&j->table[1][chroma],
                         j->q[chroma],&pred[chroma?i-1:0],hit?m[i]:0)||j->invalid)return 0;
        }
        if(!hit)continue;
        for(uint32_t v=0;v<8 && y+v<bottom;v++)for(uint32_t u=0;u<16 && x+u<right;u++){
            if(x+u<left || y+v<top)continue;
            uint32_t xx=(x+u-left),yy=(y+v-top);
            if(xx%step || yy%step)continue;
            xx/=step;yy/=step;
            uint32_t ox=(orient==6?sh-1-yy:orient==8?yy:orient==3?sw-1-xx:xx);
            uint32_t oy=(orient==6?xx:orient==8?sw-1-xx:orient==3?sh-1-yy:yy);
            out[oy*ow+ox]=(uint8_t)(16+(m[u/8][v*8+(u&7)]*219+127)/255);
            if(!((xx|yy)&1)){
                uint8_t *uv=out+sw*sh+(oy/2)*ow+(ox&~1u);
                for(unsigned c=0;c<2;c++){
                    unsigned k=v*8+u/2;
                    uv[c]=(uint8_t)(16+((m[2+c][k]+m[2+c][k+8])*112+127)/255);
                }
            }
        }
    }
    if(!f->main && (j->p!=end||j->bits>7||j->invalid))return 0;
    *im=(Z8PbfImage){out,out+sw*sh,ow,(orient>=6)?sw:sh,ow};
    return 1;
}
static PBF_LU int pfr_get(PfrFile *file,uint32_t pos,uint32_t bytes){
    uint64_t at=0;
    if(!bytes || bytes>PFR_MAX || pos>file->size || bytes>file->size-pos || pfr_stop(file)||
       !pfr_seek(file->fd,pos,0,&at) || at!=pos)return 0;
    /* Also check the final transfer before returning data to the parser. */
    for(uint32_t off=0;!pfr_stop(file);){
        if(off==bytes)return 1;
        uint32_t n=bytes-off,got=0;if(n>16384)n=16384;
        if(pfr_read(file->fd,file->buf+off,n,&got)||got!=n)return 0;
        off+=got;
    }
    return 0;
}
/* Little endian Nikon IFD. Return the inlined value or offset field. */
static PBF_LU uint32_t pfr_tag(const uint8_t *b,uint32_t n,uint32_t tag,uint32_t type){
    if(n<2)return 0;
    uint32_t count=pfr_le(b);
    if(count>128 || count*12+2>n)return 0;
    for(uint32_t k=0;k<count;k++){
        const uint8_t *e=b+2+12*k;
        if(pfr_le(e)==tag && pfr_le(e+2)==type && (type==7||pfr_le32(e+4)==(tag==0x14a?6u:1u)))
            return type==3?pfr_le(e+8):pfr_le32(e+8);
    }
    return 0;
}
static PBF_LU int pfr_tiff(const uint8_t *b){
    return pfr_le32(b)==0x002a4949u && pfr_le32(b+4)==8;
}
#include "pfr_hlg.h"
static PBF_FV int pfr_nef(PfrFile *f,uint32_t *orient){
    uint8_t *b=f->buf;
    if(!pfr_get(f,0,2048)||!pfr_tiff(b))return 0;
    *orient=pfr_tag(b+8,2040,0x112,3);
    if(f->stream_mode!=PFR_STREAM_OVERVIEW){
        /* Z8 TIFF: SubIFDs is six LONGs: SubIFD[0]=full JpgFromRaw, SubIFD[2]=1620x1080 Screen-Nail. */
        uint32_t list=pfr_tag(b+8,2040,0x14a,4);
        if(list<8||!pfr_get(f,list,24))return 0;
        uint32_t sub=(f->stream_mode==PFR_STREAM_SCREENNAIL)?pfr_le32(b+8):pfr_le32(b);
        if(sub<list+24||!pfr_get(f,sub,2048)||pfr_tag(b,2048,0x103,3)!=6)return 0;
        uint32_t start=pfr_tag(b,2048,0x201,4);
        if(start<sub+6+12*pfr_le(b)||start>=f->size)return 0;
        return pfr_main(f,start,pfr_tag(b,2048,0x202,4));
    }
    uint32_t ip=pfr_tag(b+8,2040,0x8769,4);
    if(!ip||!pfr_get(f,ip,2048))return 0;
    uint32_t mk=pfr_tag(b,2048,0x927c,7);
    if(!mk||!pfr_get(f,mk,2048)||memcmp(b,"Nikon\0\2",7)||!pfr_tiff(b+10))return 0;
    uint32_t rel=pfr_tag(b+18,2030,0x11,4);
    if(!rel || rel>f->size || !pfr_get(f,mk+10+rel,2048))return 0;
    uint32_t off=pfr_tag(b,2048,0x201,4),size=pfr_tag(b,2048,0x202,4);
    if(off<=rel||off>f->size||!pfr_get(f,mk+10+off,size))return 0;
    return (int)size;
}
static PBF_FV int pfr_jpg(PfrFile *f,uint32_t *orient){
    uint8_t *b=f->buf;
    if(!pfr_get(f,0,4096)||pfr_be(b)!=0xffd8||pfr_be(b+2)!=0xffe1||
       memcmp(b+6,"Exif\0\0",6)||!pfr_tiff(b+12))return 0;
    uint32_t first=pfr_be(b+4);
    if(first<32)return 0;
    *orient=pfr_tag(b+20,first<4092?first-16:4076,0x112,3);
    uint32_t pos=first+4;
    for(unsigned k=0;k<12;k++){
        if(!pfr_get(f,pos,512) || b[0]!=255 || b[1]<0xe0 || b[1]>0xef)break;
        uint32_t len=pfr_be(b+2);
        if(len<2)break;
        if(b[1]==0xe2 && len>=112 && !memcmp(b+4,"MPF\0",4) && pfr_tiff(b+8)){
            uint32_t n=len<510?len-14:496;
            uint32_t items=pfr_tag(b+16,n,0xb001,4),start=pfr_tag(b+16,n,0xb002,7);
            if(items!=3 || start<50 || start>n+8-48)break;
            const uint8_t *e=b+8+start;
            uint32_t main_len=pfr_le32(e+4),size1=pfr_le32(e+20),rel1=pfr_le32(e+24);
            uint32_t off1=pos+8+rel1;
            if(main_len>f->size&&main_len<=67108864u&&f->size>=main_len/2u&&
               rel1<=67108864u&&off1>=main_len&&off1-main_len<512u&&
               !pfr_le32(e+8)&&pfr_le32(e+16)==0x40010001u&&
               pfr_le32(e+32)==0x40010002u&&size1&&size1<=PFR_MAX){
                if(f->stream_mode==PFR_STREAM_SCREENNAIL)return 0;
                f->stream_mode=PFR_STREAM_PREFIX;
                f->main=f->size;
                return pfr_chunk(f,0);
            }
            if(rel1>f->size || main_len<pos+2+len || off1<main_len || pfr_le32(e+8)!=0 ||
               pfr_le32(e+16)!=0x40010001u || !size1 || off1>f->size || size1>f->size-off1)break;
            if(f->stream_mode==PFR_STREAM_SCREENNAIL){
                /* MPF[2] (0x40010002): 1620x1080 4:2:2 Full-HD Screen-Nail streamed via pfr_main */
                uint32_t type2=pfr_le32(e+32),size2=pfr_le32(e+36),rel2=pfr_le32(e+40);
                uint32_t off2=pos+8+rel2;
                if(type2!=0x40010002u || !size2 || rel2>f->size ||
                   off2<main_len || off2>f->size || size2>f->size-off2)return 0;
                return pfr_main(f,off2,size2);
            }
            if(f->stream_mode==PFR_STREAM_PRIMARY)return pfr_main(f,0,main_len);
            return pfr_get(f,off1,size1)?(int)size1:0;
        }
        pos+=2+len;
    }
    /* Non-MPF JPEG fallback (e.g. DSC_0002.JPG): stream primary JPEG 0..f->size */
    if(f->stream_mode==PFR_STREAM_PRIMARY){
        if(*orient==0u)*orient=1u;
        return pfr_main(f,0,f->size);
    }
    return 0;
}
static PBF_LU int pfr_name(const char *s){
    if((s[0]!='A'&&s[0]!='B')||memcmp(s+1,":\\DCIM\\",7)||s[16]!='\\'||s[25]!='.'||s[29])return 0;
    for(unsigned i=8;i<25;i++){
        if(i==16)continue;
        uint8_t c=(uint8_t)s[i];
        if(c>='0'&&c<='9')continue;
        if(i<11||i>=21||(!(c>='A'&&c<='Z')&&c!='_'))return 0;
    }
    if(s[8]=='0'||!memcmp(s+21,"0000",4))return 0;
    return !memcmp(s+26,"JPG",3)?1:!memcmp(s+26,"NEF",3)?2:!memcmp(s+26,"HIF",3)?3:0;
}
#ifdef PFR_TEST
static int pfr_name_or_host(const char *s){
    int t=pfr_name(s);
    if(t)return t;
    size_t len=strlen(s);
    if(len<5)return 0;
    const char *e=s+len-4;
    if(!memcmp(e,".HIF",4)||!memcmp(e,".hif",4))return 3;
    if((e[0]=='.')&&(e[1]=='J'||e[1]=='j')&&(e[2]=='P'||e[2]=='p')&&(e[3]=='G'||e[3]=='g'))return 1;
    if((e[0]=='.')&&(e[1]=='N'||e[1]=='n')&&(e[2]=='E'||e[2]=='e')&&(e[3]=='F'||e[3]=='f'))return 2;
    return 0;
}
#else
#define pfr_name_or_host(s) pfr_name(s)
#endif
static PBF_FV int pfr_decode_fd_twotier(pfr_LpJpeg *j,PfrFile *f,int type,int try_sn,
                                        uint8_t *dst,uint32_t cap,Z8PbfImage *view,
                                        uint8_t *out_tier,uint8_t *out_orient){
    if(out_tier)*out_tier=0u;
    if(out_orient)*out_orient=1u;
    if(type!=1){
        int rc=pfr_hlg_preview(f,type,dst,cap,view,out_tier,out_orient);
        if(rc>=0)return rc;
    }
    uint32_t orientation=0u;
    if(try_sn){
        f->stream_mode=PFR_STREAM_SCREENNAIL;
        f->main=0u;f->upto=0u;
        int n=(type==1)?pfr_jpg(f,&orientation):pfr_nef(f,&orientation);
        if(n>0&&(orientation==1u||orientation==3u||orientation==6u||orientation==8u)&&
           pfr_decode(j,f,(uint32_t)n,dst,cap,view,orientation)){
            if(out_tier)*out_tier=1u;
            if(out_orient)*out_orient=(uint8_t)orientation;
            return 1;
        }
        if(pfr_stop(f))return 0;
    }
    orientation=0u;
    f->stream_mode=PFR_STREAM_PRIMARY;
    f->main=0u;f->upto=0u;
    int n=(type==1)?pfr_jpg(f,&orientation):pfr_nef(f,&orientation);
    if(n>0&&(orientation==1u||orientation==3u||orientation==6u||orientation==8u)&&
       pfr_decode(j,f,(uint32_t)n,dst,cap,view,orientation)){
        if(out_tier)*out_tier=f->stream_mode==PFR_STREAM_PREFIX?4u:2u;
        if(out_orient)*out_orient=(uint8_t)orientation;
        return 1;
    }
    return 0;
}
/* r5 Pillar 1: Direct center-50% Shoot-Photo reader (single-open 2-tier: 1620x1080 Screen-Nail
 * native 1:1 540x540 -> automatic Primary fallback on the same fd). Zero Playback dependency! */
PBF_FV int z8_pbface_read_center_path(const char *path,uint8_t *dst,uint32_t cap,
                                      Z8PbfImage *image,uint8_t *out_tier){
    if(out_tier)*out_tier=0u;
    if(!image)return 0;
    *image=(Z8PbfImage){0};
    if(!path||!dst||!cap)return 0;
    int type=pfr_name_or_host(path);
    if(!type)return 0;
    PfrFile f={.max_side=540u,.center_50=1u,.start=pfr_tick()};
    if(pfr_stop(&f))return 0;
    pfr_LpJpeg *j=pfr_alloc((uint32_t)sizeof(*j)+PFR_MAX,0);
    if(!j)return 0;
    f.buf=(uint8_t*)(j+1);
    f.fd=pfr_stop(&f)?-1:pfr_open(path,0,0x20);
    Z8PbfImage view={0};
    uint8_t tier=0u,orient=1u;
    int ok=0;
    if(f.fd>=0 && (uint32_t)f.fd!=0x7fff0000u){
        uint64_t bytes=0;
        if(!pfr_stop(&f) && pfr_seek(f.fd,0,2,&bytes) && bytes>=4096 && bytes<=UINT32_C(268435456)){
            f.size=(uint32_t)bytes;
            ok=pfr_decode_fd_twotier(j,&f,type,1,dst,cap,&view,&tier,&orient);
        }
        if(pfr_close(f.fd))ok=0;
    }
    int good=ok && !pfr_stop(&f);
    pfr_free(j);
    if(good){
        *image=view;
        if(out_tier)*out_tier=tier;
        z8_p0_dcf_cap_mbox()->c2.dec_orient=(uint32_t)orient;
    }
    return good;
}
/* The CPU2 caller checks current DCF id and media/key epochs on both sides
 * and holds pb_io_enter until return. No borrowed pointer may escape. */
static PBF_FV int pfr_read_image(uint32_t id,uint8_t *dst,uint32_t cap,Z8PbfImage *image,
                                 Z8PbfBox rect,uint32_t vw,uint32_t vh,
                                 uint32_t max_side,int try_sn,uint8_t *out_tier){
    if(out_tier)*out_tier=0u;
    if(!image)return 0;
    *image=(Z8PbfImage){0};
    char name[64]={0},again[64]={0};
    /* One shared deadline, including path lookup and open. ROM calls may
     * block until return. Never start another request after expiry. */
    PfrFile f={.vw=vw,.vh=vh,.max_side=max_side,.rect=rect,.start=pfr_tick()};
    if(!id||!dst||!cap||((id>>29)&3u)>1u||pfr_stop(&f)||pfr_path(id,name))return 0;
    int type=pfr_name_or_host(name);
    if(!type)return 0;
    pfr_LpJpeg *j=pfr_alloc((uint32_t)sizeof(*j)+PFR_MAX,0);
    if(!j)return 0;
    f.buf=(uint8_t*)(j+1);
    f.fd=pfr_stop(&f)?-1:pfr_open(name,0,0x20);
    Z8PbfImage view={0};
    uint8_t tier=0u;
    int n=0;
    if(f.fd>=0 && (uint32_t)f.fd!=0x7fff0000u){
        uint64_t bytes=0;
        if(!pfr_stop(&f) && pfr_seek(f.fd,0,2,&bytes) && bytes>=4096 && bytes<=UINT32_C(268435456)){
            f.size=(uint32_t)bytes;
            if(vw||type==3){
                n=pfr_decode_fd_twotier(j,&f,type,try_sn,dst,cap,&view,&tier,(uint8_t *)0);
            }else{
                uint32_t orientation=0u;
                f.stream_mode=PFR_STREAM_OVERVIEW;
                int rd=(type==1)?pfr_jpg(&f,&orientation):pfr_nef(&f,&orientation);
                if(rd>0 && (orientation==1||orientation==3||orientation==6||orientation==8))
                    n=pfr_decode(j,&f,(uint32_t)rd,dst,cap,&view,orientation);
                if(!n&&type==2&&!pfr_stop(&f))
                    n=pfr_hlg_preview(&f,type,dst,cap,&view,&tier,0)>0;
            }
        }
        if(pfr_close(f.fd))n=0;
    }
    int good=n && !pfr_stop(&f) && !pfr_path(id,again) && !memcmp(name,again,sizeof(name)) && !pfr_stop(&f);
    pfr_free(j);
    if(good){*image=view;if(out_tier)*out_tier=tier;}
    return good;
}
PBF_LU int z8_pbface_read(uint32_t id,uint8_t *dst,uint32_t cap,Z8PbfImage *image){
    return pfr_read_image(id,dst,cap,image,(Z8PbfBox){0},0,0,0,0,0);
}
PBF_FV int z8_pbface_roi(uint32_t id,uint8_t *dst,uint32_t cap,Z8PbfImage *image,Z8PbfBox r,uint32_t w,uint32_t h){
    if(!image)return 0;
    *image=(Z8PbfImage){0};
    if(w>640||h>640||w<160||h<160||((w|h)&1)||r.x<0||r.y<0||r.w!=r.h||r.w<8||
        r.x>(int)w-r.w||r.y>(int)h-r.h)return 0;
    Z8Pbf *p=(Z8Pbf *)0;
#ifndef PFR_TEST
    volatile Z8EnrollSharedBlock *sh=z8_enroll_shared_state();
    if(PBF_GET(sh->magic)==Z8_ENROLL_SHARED_MAGIC && sh->version==Z8_ENROLL_SHARED_VERSION){
        p=(Z8Pbf *)PBF_GET(sh->pbf);
    }
#elif defined(PFR_TEST_GET_PBF)
    p=PFR_TEST_GET_PBF();
#endif
    uint32_t omax=(w>h)?w:h;
    int try_sn=0;
    if(p && p->sn_fallback_tried){
        try_sn=0; /* One-shot 45 MP Primary rescue */
    }else if(p && p->auto_roi==1u){
        uint32_t adim=(uint32_t)((p->auto_box.w>p->auto_box.h)?p->auto_box.w:p->auto_box.h);
        uint32_t face_sn=(omax>0u)?((adim*1620u)/omax):0u;
        try_sn=(face_sn>=160u)?1:0;
    }else{
        uint32_t span_sn=(omax>0u)?(((uint32_t)r.w*1620u)/omax):0u;
        try_sn=(span_sn>=400u)?1:0;
    }
    uint8_t tier=0u;
    int ok=pfr_read_image(id,dst,cap,image,r,w,h,480u,try_sn,&tier);
    if(p)p->fast_tier=ok?tier:0u;
    return ok;
}
#undef PBF_LU
#undef PBF_FV

#endif
