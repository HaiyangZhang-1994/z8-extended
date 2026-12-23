/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C3.11 / Pure-EL1)
 * Hook Site B1 (ROM 0x410EDCDC) AF-ROI Optimizer (r111 Champion)
 *
 * r111 Unified Synthesis Upgrades (over r110):
 *   1. Disjoint Z8AfB1State.reserved[0..7] layout preserving 100% of filt_x_q8/filt_y_q8 depth &
 *      DET-TRK bias state alongside zero-overshoot motion lead & low-SNR jitter damping!
 *   2. Innovation-consistent zero-overshoot velocity lead across People, Animals & Vehicles
 *      (2-frame sawtooth-cancelling 1.25x lead, slew=8 acceleration limiter, instant braking cut,
 *      sharp-stop deceleration brake on erratic pets, and unmodified r104/r110 ABI unit compliance).
 *   3. RiderHelmet (slot 5) active promotion with VehicleMain parent clamp, in-place edge-pole trim,
 *      and unoccluded parent-lobe fallback under full helmet pole occlusion; plus AnimalEye closer-
 *      occluder parent shift.
 *   4. Servo-aware 37x25 PDAF contiguous obstacle-free column lobe isolation (prior-protected b_subj,
 *      obs_side-anchored min_roi, 0% animal perturbation) + focused backlit-glare FaceInd isolation.
 *   5. Pole-aware <=220ms COAST_REFRESH with 96x68 local neighborhood unoccluded target-depth search.
 *   6. SNR-gated stationary low-light portrait jitter damper (zero effect on high-SNR portraits!).
 */

#include "z8_af_b1_abi.h"
#include "z8_subject_policy_v2_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_diag_d1.h"
#include "z8_bird_af.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_AF_B1_HOST_TEST)
#define B1_R117_AUX_SECTION  __attribute__((section(".hil_ctrl.r117"), noinline))
#define B1_R117_LUT_SECTION  __attribute__((section(".v71r7_lut_menu.r117"), noinline))
#define B1_R118_CORE_SECTION __attribute__((section(".v71r7_lut_core.text.r118"), noinline))
#define B1_R118_FS_SECTION   __attribute__((section(".filmsim.r118"), noinline))
#define B1_R124_HIL_SECTION  __attribute__((section(".af_r113.r116.r124"), noinline))
#define B1_R137_FV_SECTION   __attribute__((section(".face_vault.r137"), noinline))
#define B1_AHD_AUX_SECTION   __attribute__((section(".auto_hd_aux.text.b1"), noinline))
#define B1_L5_EYE_SECTION    __attribute__((section(".reserve_slot_a.b1_l5eye"), noinline, minsize))
#define B1_REID_AUX_SECTION  __attribute__((section(".face_reid_p0.text.b1_k8"), noinline, minsize))
#define B1_LANGB_AUX_SECTION __attribute__((section(".reserve_lang_b.b1_lead"), noinline, minsize))
#define B1_AFX1_SECTION      __attribute__((section(".reserve_slot_a.b1_afx1"), noinline, minsize))
#define B1_AFX1_B1_SECTION   __attribute__((section(".v71r7_lut_menu.b1_afx1"), noinline, minsize))
#else
#define B1_R117_AUX_SECTION  __attribute__((noinline))
#define B1_R117_LUT_SECTION  __attribute__((noinline))
#define B1_R118_CORE_SECTION __attribute__((noinline))
#define B1_R118_FS_SECTION   __attribute__((noinline))
#define B1_R124_HIL_SECTION  __attribute__((noinline))
#define B1_R137_FV_SECTION   __attribute__((noinline))
#define B1_AHD_AUX_SECTION   __attribute__((noinline))
#define B1_L5_EYE_SECTION    __attribute__((noinline))
#define B1_REID_AUX_SECTION  __attribute__((noinline))
#define B1_LANGB_AUX_SECTION __attribute__((noinline))
#define B1_AFX1_SECTION      __attribute__((noinline))
#define B1_AFX1_B1_SECTION   __attribute__((noinline))
#endif

/* r124 runtime toggle in Z8AfB1State.flags (+0x10): bit 3 = 0 (default ON) enforces
 * (gid, generation_id) + active HUMAN (subject_type==1, pre_slot!=4) decoy quarantine;
 * set bit 3 = 1 via USB to revert to legacy r123 gid-only quarantine for A/B ablation. */
#ifndef Z8_B1_FLAG_DISABLE_DECOY_GEN_GUARD
#define Z8_B1_FLAG_DISABLE_DECOY_GEN_GUARD (1u << 3)
#endif
#ifndef Z8_FP_QUAR_GEN_VA
#define Z8_FP_QUAR_GEN_VA    0x0A1171CDA0ULL
#endif
#ifndef Z8_FP_QUAR_GEN_MAGIC
#define Z8_FP_QUAR_GEN_MAGIC 0x47515046u /* 'FPQG' */
#endif
typedef struct z8_b1_quar_gen {
    uint32_t magic;      /* +0x00: 'FPQG'                                     */
    uint32_t valid_mask; /* +0x04: bit g = gen16[g] recorded for bystander g  */
    uint16_t gen16[26];  /* +0x08..+0x3B: low-16 of SubjectGroup.generation_id*/
    uint32_t _pad;       /* +0x3C                                             */
} z8_b1_quar_gen_t;
_Static_assert(sizeof(z8_b1_quar_gen_t) == 64u, "z8_b1_quar_gen_t must be 64 B");

_Static_assert(offsetof(z8_af_subject_entry_t, face) == 0x10u, "face +0x10");
_Static_assert(offsetof(z8_af_subject_entry_t, body) == 0xC4u, "body +0xC4");
_Static_assert(offsetof(z8_aft1_frame_t, near_bin)   == 0x40u, "aft1 near_bin +0x40");
_Static_assert(offsetof(z8_aft1_frame_t, hist_15)    == 0x58u, "aft1 hist_15 +0x58");
_Static_assert(offsetof(z8_subject_policy_state_t, reserved) + offsetof(z8_pol_v2_ext_t, afb1_state_va_lo) == 0x120u, "afb1_state_va +0x120");
_Static_assert(offsetof(z8_subject_policy_state_t, reserved) + offsetof(z8_pol_v2_ext_t, af_center_cx_q12) == 0x130u, "af_center_cx_q12 +0x130");

/* ============================================================================
 * 1. Memory Access Abstraction (Bare-Metal Fixed DRAM vs Host Test Harness)
 * ============================================================================ */

#ifdef Z8_AF_B1_HOST_TEST

static z8_af_b1_host_env_t g_b1_host_env;
static z8_fp_l5_eye_mbox_t   *g_b1_host_l5_eye_ptr   = (z8_fp_l5_eye_mbox_t *)0;
static uint8_t               *g_b1_host_l4_hdr_ptr   = (uint8_t *)0;
static const uint16_t        *g_b1_host_l4_grid4_ptr = (const uint16_t *)0;
static z8_b1_l4_sync_mbox_t  *g_b1_host_l4_mbox_ptr  = (z8_b1_l4_sync_mbox_t *)0;
static z8_b1_l4_sync_telem_t *g_b1_host_l4_telem_ptr = (z8_b1_l4_sync_telem_t *)0;

void z8_af_b1_set_host_env(const z8_af_b1_host_env_t *env) {
    g_b1_host_env = *env;
    g_b1_host_l5_eye_ptr   = (z8_fp_l5_eye_mbox_t *)0;
    g_b1_host_l4_hdr_ptr   = (uint8_t *)0;
    g_b1_host_l4_grid4_ptr = (const uint16_t *)0;
    g_b1_host_l4_mbox_ptr  = (z8_b1_l4_sync_mbox_t *)0;
    g_b1_host_l4_telem_ptr = (z8_b1_l4_sync_telem_t *)0;
}

void z8_af_b1_set_host_l5_eye_mbox(z8_fp_l5_eye_mbox_t *l5) {
    g_b1_host_l5_eye_ptr = l5;
}

void z8_af_b1_set_host_l4_buffers(
    uint8_t *l4_hdr_buf,
    const uint16_t *l4_grid_rect4,
    z8_b1_l4_sync_mbox_t *sync_mbox,
    z8_b1_l4_sync_telem_t *sync_telem
) {
    g_b1_host_l4_hdr_ptr   = l4_hdr_buf;
    g_b1_host_l4_grid4_ptr = l4_grid_rect4;
    g_b1_host_l4_mbox_ptr  = sync_mbox;
    g_b1_host_l4_telem_ptr = sync_telem;
}

static inline const volatile z8_fp_l5_eye_mbox_t *b1_l5_eye_mbox(void) {
    return (const volatile z8_fp_l5_eye_mbox_t *)g_b1_host_l5_eye_ptr;
}
static inline volatile uint8_t *b1_l4_hdr_buf(void) {
    return (volatile uint8_t *)g_b1_host_l4_hdr_ptr;
}
static inline const volatile uint16_t *b1_l4_grid_rect4(void) {
    return (const volatile uint16_t *)g_b1_host_l4_grid4_ptr;
}
static inline volatile z8_b1_l4_sync_mbox_t *b1_l4_sync_mbox(void) {
    return (volatile z8_b1_l4_sync_mbox_t *)g_b1_host_l4_mbox_ptr;
}
static inline volatile z8_b1_l4_sync_telem_t *b1_l4_sync_telem(void) {
    return (volatile z8_b1_l4_sync_telem_t *)g_b1_host_l4_telem_ptr;
}

void z8_af_b1_read_user_af_center_q12(int32_t *out_cx_q12, int32_t *out_cy_q12) {
    int32_t cx = 2048, cy = 2048;
    const int16_t *qr = g_b1_host_env.ss_af_area_q12_rect;
    if (qr && qr[2] > 0 && qr[3] > 0 && (uint32_t)(qr[0] - 1) < 4095u && (uint32_t)(qr[1] - 1) < 4095u) {
        cx = qr[0]; cy = qr[1];
    } else if (g_b1_host_env.ss_af_grid_xy) {
        int32_t gx = g_b1_host_env.ss_af_grid_xy[0], gy = g_b1_host_env.ss_af_grid_xy[1];
        if ((uint32_t)gx < Z8_PDAF_GRID_COLS && (uint32_t)gy < Z8_PDAF_GRID_ROWS) {
            cx = ((gx * 2 + 1) * 2048) / (int32_t)Z8_PDAF_GRID_COLS;
            cy = ((gy * 2 + 1) * 2048) / (int32_t)Z8_PDAF_GRID_ROWS;
        }
    }
    *out_cx_q12 = cx; *out_cy_q12 = cy;
}

static int b1_valid_dram_ptr(uint64_t a) { return (a != 0ULL); }
static inline volatile z8_nf_ctrl_view_t *b1_nf_ctrl(void) { return (volatile z8_nf_ctrl_view_t *)g_b1_host_env.nf_ctrl; }
static inline Z8AfB1State *b1_state(void) { return g_b1_host_env.b1_state; }
static inline const z8_subject_db_t *b1_subject_db(void) { return g_b1_host_env.subject_db; }
static inline const z8_pdaf_depth_grid_t *b1_depth_grid(void) { return g_b1_host_env.depth_grid; }
static inline uint8_t b1_read_manual_active(void) {
    return g_b1_host_env.ss_manual_switch_active ? *g_b1_host_env.ss_manual_switch_active : 0u;
}
static inline uint32_t b1_read_manual_override(void) {
    return g_b1_host_env.ss_manual_override_state ? *g_b1_host_env.ss_manual_override_state : 0u;
}
static inline uint32_t b1_read_manual_reason(void) { return 2u; }
static inline uint32_t b1_read_switch_cmd(void) {
    return g_b1_host_env.ss_switch_cmd ? *g_b1_host_env.ss_switch_cmd : 0u;
}
static inline uint32_t b1_read_gyro_state(void) {
    return g_b1_host_env.cv_gyro_state ? *g_b1_host_env.cv_gyro_state : 0u;
}
static inline uint8_t b1_read_af_in_focus(void) {
    return g_b1_host_env.l4_af_in_focus ? *g_b1_host_env.l4_af_in_focus : 0u;
}
static inline void b1_read_frame_dims(int32_t *out_w, int32_t *out_h) {
    int32_t w = 384, h = 256;
    if (g_b1_host_env.ss_frame_rect && g_b1_host_env.ss_frame_rect[2] > 0 && g_b1_host_env.ss_frame_rect[3] > 0) {
        w = g_b1_host_env.ss_frame_rect[2]; h = g_b1_host_env.ss_frame_rect[3];
    }
    *out_w = w; *out_h = h;
}
static inline void b1_read_af_center_fast(int16_t *cx, int16_t *cy) {
    int32_t x, y; z8_af_b1_read_user_af_center_q12(&x, &y);
    *cx = (int16_t)x; *cy = (int16_t)y;
}
static inline __attribute__((always_inline)) uint32_t b1_read_photo_af_area_setdb(void) {
    if (g_b1_host_env.photo_af_area_mode != NULL) {
        uint32_t m = *g_b1_host_env.photo_af_area_mode;
        return z8_setdb_af_area_is_valid(m) ? m : Z8_SETDB_AF_AREA_UNSET;
    }
    return Z8_SETDB_AF_AREA_UNSET;
}
static inline const volatile int16_t *b1_af_area_q12_rect(void) {
    return (const volatile int16_t *)g_b1_host_env.ss_af_area_q12_rect;
}
static inline const volatile int16_t *b1_af_grid_xy(void) {
    return (const volatile int16_t *)g_b1_host_env.ss_af_grid_xy;
}
static inline uint64_t b1_now_us(void) {
    return g_b1_host_env.now_us_fn ? g_b1_host_env.now_us_fn() : 0ULL;
}
static inline void b1_dmb_ish(void)   { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void b1_dmb_ishst(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static inline volatile Z8AiHubState *b1_ai_hub(void) {
    return (volatile Z8AiHubState *)g_b1_host_env.ai_hub;
}
#if !defined(Z8_B1_TEST_PRE_OVERRIDE) && !defined(Z8_SILICON_EXACT_REPLAY)
static inline const volatile z8_subject_policy_state_t *b1_pol_state_ro(void) { return NULL; }
static inline const volatile z8_faceprio_state_t       *b1_fp_state_ro(void)  { return NULL; }
static inline const volatile void                      *b1_a0_state_ro(void)  { return NULL; }
static inline const volatile void                      *b1_dv_mbox_ro(void)   { return NULL; }
static inline const volatile void                      *b1_quar_gen_ro(void)  { return NULL; }
#endif

#else /* Bare-metal Nikon Z8 EL1 */

static __attribute__((noinline)) int b1_valid_dram_ptr(uint64_t a) {
    uint64_t hi = a >> 32;
    uint32_t lo = (uint32_t)a;
    return ((a & 3ULL) == 0ULL && (hi == 0x0AULL || hi == 0x0EULL) && lo < 0x3FFF0000u);
}
static inline volatile z8_nf_ctrl_view_t *b1_nf_ctrl(void) {
    return (volatile z8_nf_ctrl_view_t *)(uintptr_t)Z8_NF_CTRL_VA;
}
static inline Z8AfB1State *b1_state(void) {
    const volatile uint32_t *anc = (const volatile uint32_t *)(uintptr_t)(Z8_SUBJ_POLICY_STATE_VA + 0x120ULL);
    uint64_t a = ((uint64_t)anc[1] << 32) | (uint64_t)anc[0];
    return b1_valid_dram_ptr(a) ? (Z8AfB1State *)(uintptr_t)a : (Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
}
static inline volatile Z8AiHubState *b1_ai_hub(void) {
    return (volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
}
static inline const z8_subject_db_t *b1_subject_db(void) {
    uint64_t p = *(const volatile uint64_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
    return b1_valid_dram_ptr(p) ? (const z8_subject_db_t *)(uintptr_t)p : NULL;
}
static inline const z8_pdaf_depth_grid_t *b1_depth_grid(void) {
    uint64_t p = *(const volatile uint64_t *)(uintptr_t)Z8_DRAM_PDAF_ACTIVE_GRID_PTR_VA;
    return b1_valid_dram_ptr(p) ? (const z8_pdaf_depth_grid_t *)(uintptr_t)p : NULL;
}
static inline const volatile z8_fp_l5_eye_mbox_t *b1_l5_eye_mbox(void) {
    return (const volatile z8_fp_l5_eye_mbox_t *)(uintptr_t)Z8_FP_L5_EYE_MBOX_VA;
}
static inline volatile uint8_t *b1_l4_hdr_buf(void) {
    return (volatile uint8_t *)(uintptr_t)Z8_DRAM_L4_HDR_VA;
}
static inline const volatile uint16_t *b1_l4_grid_rect4(void) {
    return (const volatile uint16_t *)(uintptr_t)Z8_DRAM_L4_GRID_RECT_VA;
}
static inline volatile z8_b1_l4_sync_mbox_t *b1_l4_sync_mbox(void) {
    return (volatile z8_b1_l4_sync_mbox_t *)(uintptr_t)Z8_B1_L4_SYNC_VA;
}
static inline volatile z8_b1_l4_sync_telem_t *b1_l4_sync_telem(void) {
    return (volatile z8_b1_l4_sync_telem_t *)(uintptr_t)Z8_B1_L4_TELEM_VA;
}
static inline uint8_t b1_read_manual_active(void)  { return *(const volatile uint8_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_ACTIVE; }
static inline uint32_t b1_read_manual_override(void) { return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_OVERRIDE_STATE; }
static inline uint32_t b1_read_manual_reason(void)   { return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_REASON; }
static inline uint32_t b1_read_switch_cmd(void)    { return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_SWITCH_CMD; }
static inline uint32_t b1_read_gyro_state(void)    { return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_CV_GYRO_STATE; }
static inline uint8_t b1_read_af_in_focus(void)    { return *(const volatile uint8_t *)(uintptr_t)Z8_DRAM_L4_AF_IN_FOCUS_VA; }
static inline void b1_read_frame_dims(int32_t *out_w, int32_t *out_h) {
    const volatile int16_t *r = (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_FRAME_RECT;
    int32_t rw = r[2], rh = r[3];
    *out_w = (rw > 0 && rh > 0) ? rw : 384;
    *out_h = (rw > 0 && rh > 0) ? rh : 256;
}
static inline __attribute__((always_inline)) uint32_t b1_read_photo_af_area_setdb(void) {
    if (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA != 0u) {
        return Z8_SETDB_AF_AREA_UNSET;
    }
    uint32_t m = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_AF_AREA_MODE_VA;
    return z8_setdb_af_area_is_valid(m) ? m : Z8_SETDB_AF_AREA_UNSET;
}
static inline const volatile int16_t *b1_af_area_q12_rect(void) {
    return (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_AF_AREA_Q12_RECT_VA;
}
static inline const volatile int16_t *b1_af_grid_xy(void) {
    return (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_AF_GRID_XY_VA;
}
static inline void b1_read_af_center_fast(int16_t *cx, int16_t *cy) {
    const volatile int32_t *zsp = (const volatile int32_t *)(uintptr_t)(Z8_SUBJ_POLICY_STATE_VA + 0x130ULL);
    int32_t x = zsp[0], y = zsp[1];
    *cx = (int16_t)((uint32_t)(x - 1) < 4095u ? x : 2048);
    *cy = (int16_t)((uint32_t)(y - 1) < 4095u ? y : 2048);
}
static __attribute__((noinline)) uint64_t b1_now_us(void) {
    uint64_t t = 0ULL, f = 0ULL;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f) :: "memory");
    uint64_t mhz = f / UINT64_C(1000000);
    return t / (mhz ? mhz : 24ULL);
}
static inline void b1_dmb_ish(void)   { __asm__ volatile("dmb ish" ::: "memory"); }
static inline void b1_dmb_ishst(void) { __asm__ volatile("dmb ishst" ::: "memory"); }

#endif

/* ============================================================================
 * 2. Pure-Integer Utility Helpers (Zero FP, Zero SIMD, Zero Libc Calls)
 * ============================================================================ */

static inline int32_t b1_abs32(int32_t v) { return (v < 0) ? -v : v; }

static inline int32_t b1_clamp32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline int32_t b1_round_q8(int32_t q8) {
    return (q8 >= 0) ? ((q8 + 128) >> 8) : -(((-q8) + 128) >> 8);
}

static void b1_zero_words(void *dst, uint32_t n) {
    uint32_t *d = (uint32_t *)dst;
    while (n--) *d++ = 0u;
}

#ifndef Z8_AF_B1_HOST_TEST
extern uint32_t z8_fc2z_b1_apply(
    void *pkt_void, int32_t *io_final_slot, int32_t fw, int32_t fh,
    uint32_t ref_fid, int pan_now
);
extern void z8_asy1_bump_b1_funnel(int non_shadow);
#endif

static void b1_copy_words(void *dst, const void *src, uint32_t n) {
    uint32_t *d = (uint32_t *)dst;
    const uint32_t *s = (const uint32_t *)src;
    while (n--) *d++ = *s++;
}

static uint32_t b1_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len) {
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        c ^= (uint32_t)buf[i];
        for (uint32_t b = 0u; b < 8u; ++b) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

static inline z8_af_subject_part_t *b1_part(z8_af_subject_entry_t *e, uint32_t s) { return &(&e->face)[s]; }
static inline int b1_part_valid(const z8_af_subject_part_t *p) { return (p->detect_status != 8u && p->w > 0 && p->h > 0); }

/* Unified Dual-ABI Subject Family Classifier (Stock Nikon Z8 ROM 0x410FAC20 + Legacy 1-Based Host Tests):
 *   - Stock ROM 0x410FAC20 LUT 0x0A029D72D0 = {0,1,1,2,2,2,2,3}:
 *       Human       = (st=0, aux=0)   [slot 0=Face, 1=Body, 2/3=Eye, 5=Head]
 *       Animal/Bird = (st=1, aux=1|2) [slot 0=AnimH, 1=AnimE, 2/3=AnimEye; live Bird=(1,2)]
 *       Vehicle     = (st=2, aux=3..6)[3=Car/Moto, 4=Airplane(+slot 2 Cockpit), 5=RiderHelmet(slot 0), 6=Train]
 *       Unknown     = (st=3, aux=7)   [slot 4=Unknown]
 *   - Legacy 1-based synthetic/host-test packets:
 *       Unknown=(0,0,slot=4), Human=(1,0,slot!=4), Animal/Bird=(2,0|6|7|10|11|gid=31), Vehicle=(3,aux!=7). */
static inline uint32_t b1_classify_entry_family(uint32_t st, uint32_t aux, int32_t slot, int32_t gid) {
    if ((st == 3u && aux == 7u) || (st == 0u && aux == 0u && slot == 4)) {
        return (uint32_t)Z8_POL_FAM_OTHER;
    }
    if (slot != 4 && ((st == 0u && aux == 0u) || (st == 1u && aux == 0u))) {
        return (uint32_t)Z8_POL_FAM_PEOPLE;
    }
    if ((st == 1u && (aux == 1u || aux == 2u)) ||
        (st == 2u && (aux <= 2u ||
                      aux == (uint32_t)Z8_CAT_ANIMAL_HEAD ||
                      aux == (uint32_t)Z8_CAT_ANIMAL_ENTIRE ||
                      aux == (uint32_t)Z8_CAT_ANIMAL_LEYE ||
                      aux == (uint32_t)Z8_CAT_ANIMAL_REYE ||
                      gid == 31))) {
        return (uint32_t)Z8_POL_FAM_ANIMAL;
    }
    if ((st == 2u && aux >= 3u && aux <= 6u) || (st == 3u && aux != 7u)) {
        return (uint32_t)Z8_POL_FAM_VEHICLE;
    }
    return (uint32_t)Z8_POL_FAM_OTHER;
}

static inline uint32_t b1_classify_coast_family(const z8_b1_coast_cache_t *cc) {
    if (!cc) return (uint32_t)Z8_POL_FAM_OTHER;
    return b1_classify_entry_family(cc->subject_type, cc->aux_code, (int32_t)cc->active_slot, cc->group_id);
}

static inline int b1_is_people_entry(const z8_af_subject_entry_t *e, int32_t slot) {
    return e != NULL && b1_classify_entry_family(e->subject_type, e->aux_code, slot, e->group_id) == (uint32_t)Z8_POL_FAM_PEOPLE;
}
static inline int b1_is_animal_entry(const z8_af_subject_entry_t *e, int32_t slot) {
    return e != NULL && b1_classify_entry_family(e->subject_type, e->aux_code, slot, e->group_id) == (uint32_t)Z8_POL_FAM_ANIMAL;
}
static inline int b1_is_vehicle_entry(const z8_af_subject_entry_t *e, int32_t slot) {
    return e != NULL && b1_classify_entry_family(e->subject_type, e->aux_code, slot, e->group_id) == (uint32_t)Z8_POL_FAM_VEHICLE;
}
static inline int b1_is_unknown_entry(const z8_af_subject_entry_t *e, int32_t slot) {
    return e == NULL || b1_classify_entry_family(e->subject_type, e->aux_code, slot, e->group_id) == (uint32_t)Z8_POL_FAM_OTHER;
}
static inline int b1_is_rider_helmet(const z8_af_subject_entry_t *e, uint32_t slot) {
    if (!e) return 0;
    if (slot == 0u && e->subject_type == 2u && e->aux_code == 5u) return 1;
    if (slot == 5u && ((e->subject_type == 2u && e->aux_code == 5u) ||
                       (e->subject_type == 3u && e->aux_code != 7u))) return 1;
    return 0;
}
static inline int b1_is_plane_cockpit(const z8_af_subject_entry_t *e, uint32_t slot) {
    return (slot == 2u && b1_is_vehicle_entry(e, 2));
}
static inline int b1_is_veh_main_slot(const z8_af_subject_entry_t *e, uint32_t slot) {
    if (!e) return 0;
    if (e->subject_type == 2u && e->aux_code >= 3u && e->aux_code <= 6u) {
        return (slot == 0u && e->aux_code != 5u) || (slot == 1u);
    }
    return (slot == 1u && e->subject_type == 3u && e->aux_code != 7u);
}
static inline int32_t b1_bird_eye_floor_w(int32_t fw) {
    int32_t v = (14 * fw + 192) / 384;
    return (v < 12) ? 12 : v;
}
static inline int32_t b1_bird_eye_floor_h(int32_t fh) {
    int32_t v = (14 * fh + 128) / 256;
    return (v < 12) ? 12 : v;
}

static int32_t b1_pick_active_slot(z8_af_subject_entry_t *e) {
    static const uint8_t k_order[6] = { 2u, 3u, 0u, 1u, 4u, 5u };
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (b1_part_valid(b1_part(e, k_order[i]))) return (int32_t)k_order[i];
    }
    return -1;
}

static void b1_clear_all_parts(z8_af_subject_entry_t *e) {
    b1_zero_words(&e->face, (uint32_t)(6u * sizeof(z8_af_subject_part_t) / 4u));
    for (uint32_t s = 0u; s < 6u; ++s) b1_part(e, s)->detect_status = 8u;
}

B1_R124_HIL_SECTION static void b1_clamp_part_box(z8_af_subject_part_t *p, int32_t fw, int32_t fh) {
    int32_t w = b1_clamp32(p->w, 1, fw), h = b1_clamp32(p->h, 1, fh);
    p->cx = (int16_t)b1_clamp32(p->cx, w >> 1, fw - (w >> 1));
    p->cy = (int16_t)b1_clamp32(p->cy, h >> 1, fh - (h >> 1));
    p->w = (int16_t)w; p->h = (int16_t)h;
}

/* Compact packing inside Z8AfB1State.filt_x_q8, filt_y_q8 & reserved[0..7] (0 ABI size/offset change!)
 *   filt_x_q8: [7:0]=ds_active, [15:8]=ds_enter, [23:16]=ds_exit, [31:24]=ds_subj_bin (0xFF=none)
 *   filt_y_q8: [7:0]=last_slot, [15:8]=bias_det_cnt, [23:16]=pol_depth_hint, [31:24]=pol_family_hint
 *   reserved[0..2]: b1_motion_lead_step (prev_raw_xy, prev_dxy|coh_xy, last_lxy|inited)
 *   reserved[3..5]: b1_low_snr_jitter_damper (q4_xy, inited, prev_raw_xy)
 *   reserved[6]:    [7:0]=step_jump_streak, [23:8]=subj_depth_q4+1 (0=unset), [31:24]=subj_valid_streak
 *   reserved[7]:    [0]=focused-lock latch, [1]=ref_valid, [19:8]=ref_cx, [31:20]=ref_cy */
static inline uint32_t b1_get_byte(int32_t word, uint32_t shift) { return ((uint32_t)word >> shift) & 0xFFu; }
static inline int32_t  b1_set_byte(int32_t word, uint32_t shift, uint32_t val) {
    uint32_t mask = 0xFFu << shift;
    return (int32_t)(((uint32_t)word & ~mask) | ((val & 0xFFu) << shift));
}

static inline int32_t b1_resolve_prior_bin(const Z8AfB1State *st) {
    uint32_t sq4_p1 = (st->reserved[6] >> 8) & 0xFFFFu;
    if (sq4_p1 > 0u && sq4_p1 <= 480u) {
        return (int32_t)(((sq4_p1 - 1u) + 8u) >> 4);
    }
    uint32_t ds_sbin = b1_get_byte(st->filt_x_q8, 24u);
    if (ds_sbin < 30u) return (int32_t)ds_sbin;
    uint32_t pol_dbin = b1_get_byte(st->filt_y_q8, 16u);
    return (pol_dbin < 30u) ? (int32_t)pol_dbin : -1;
}

static inline int b1_is_q12_grid(const z8_pdaf_depth_grid_t *g, int32_t fw, int32_t fh) {
    return (g->cell_w > 0 && g->cell_h > 0 &&
            ((int32_t)g->cell_w * 37 > fw * 2 || (int32_t)g->cell_h * 25 > fh * 2));
}

static inline int32_t b1_div_round(int32_t num, int32_t den) {
    int32_t half = den >> 1;
    return (num >= 0) ? ((num + half) / den) : ((num - half) / den);
}

static inline void b1_cell_center_px(
    const z8_pdaf_depth_grid_t *g, uint32_t r, uint32_t c,
    int32_t fw, int32_t fh, int is_q12, int32_t *out_x, int32_t *out_y
) {
    if (is_q12 && g->cell_w > 0 && g->cell_h > 0) {
        int32_t qx = (int32_t)g->origin_x + (int32_t)c * (int32_t)g->cell_w;
        int32_t qy = (int32_t)g->origin_y + (int32_t)r * (int32_t)g->cell_h;
        *out_x = (qx * fw + 2048) >> 12;
        *out_y = (qy * fh + 2048) >> 12;
    } else if (g->cell_w > 0 && g->cell_h > 0) {
        *out_x = (int32_t)g->origin_x + (int32_t)c * (int32_t)g->cell_w + ((int32_t)g->cell_w >> 1);
        *out_y = (int32_t)g->origin_y + (int32_t)r * (int32_t)g->cell_h + ((int32_t)g->cell_h >> 1);
    } else {
        *out_x = ((int32_t)(c * 2u + 1u) * fw) / 74;
        *out_y = ((int32_t)(r * 2u + 1u) * fh) / 50;
    }
}

B1_R118_FS_SECTION static void b1_span_cells(
    int32_t c, int32_t sz, int32_t o, int32_t cs, int32_t fd, int32_t n,
    int is_q12, uint8_t *o0, uint8_t *o1
) {
    int32_t v0 = c - (sz >> 1), v = v0;
    int32_t idx[2];
    for (int k = 0; k < 2; ++k) {
        int32_t i;
        if (is_q12 && cs > 0) {
            i = b1_div_round(((v * 4096) / fd) - o, cs);
        } else {
            int32_t off = (cs > 0) ? o : 0, mul = (cs > 0) ? 1 : n, den = (cs > 0) ? cs : fd;
            i = ((v - off) * mul) / den;
        }
        idx[k] = b1_clamp32(i, k ? idx[0] : 0, n - 1);
        v = v0 + sz - 1;
    }
    *o0 = (uint8_t)idx[0];
    *o1 = (uint8_t)idx[1];
}

static void b1_fg_span(
    int32_t c0, int32_t c1, int32_t o, int32_t cs, int32_t fd, int32_t n_q12,
    int32_t orig_c, int32_t orig_sz, int32_t *out_0, int32_t *out_1
) {
    int32_t v0, v1, n = n_q12 & 0xFF;
    if (n_q12 & 0x100) {
        int32_t h = cs >> 1;
        int32_t q0 = b1_clamp32(o + c0 * cs - h, 0, 4096);
        int32_t q1 = b1_clamp32(o + c1 * cs + h, q0, 4096);
        v0 = (q0 * fd) >> 12; v1 = (q1 * fd) >> 12;
    } else if (cs > 0) {
        v0 = o + c0 * cs; v1 = o + (c1 + 1) * cs;
    } else {
        v0 = (c0 * fd) / n; v1 = ((c1 + 1) * fd) / n;
    }
    int32_t o0 = orig_c - (orig_sz >> 1), o1 = o0 + orig_sz;
    v0 = b1_clamp32(v0, o0, o1);
    *out_0 = v0;
    *out_1 = b1_clamp32(v1, v0, o1);
}

static __attribute__((noinline)) int b1_apply_fg_box(
    const z8_pdaf_depth_grid_t *g, const z8_b1_depth_stats_t *ds,
    int32_t fw, int32_t fh, int32_t min_d, uint8_t obs_side, z8_af_subject_part_t *sp
) {
    int32_t qf = b1_is_q12_grid(g, fw, fh) ? 0x100 : 0;
    int32_t x0, x1, y0, y1;
    b1_fg_span(ds->fg_col0, ds->fg_col1, g->origin_x, g->cell_w, fw, 37 | qf, sp->cx, sp->w, &x0, &x1);
    b1_fg_span(ds->fg_row0, ds->fg_row1, g->origin_y, g->cell_h, fh, 25 | qf, sp->cy, sp->h, &y0, &y1);

    int32_t fl_w = (sp->w < min_d) ? sp->w : min_d;
    int32_t fl_h = (sp->h < min_d) ? sp->h : min_d;
    int32_t span_w = x1 - x0, span_h = y1 - y0;
    int16_t nw = (int16_t)b1_clamp32(span_w, fl_w, sp->w);
    int16_t nh = (int16_t)b1_clamp32(span_h, fl_h, sp->h);
    int16_t ncx = sp->cx;
    int16_t ncy = sp->cy;

    int32_t cpx_x = (g->cell_w > 0) ? (qf ? ((g->cell_w * fw) >> 12) : g->cell_w) : (fw / 37);
    int32_t cpx_y = (g->cell_h > 0) ? (qf ? ((g->cell_h * fh) >> 12) : g->cell_h) : (fh / 25);

    if (nw < sp->w) {
        int32_t ncx32 = (x0 + x1) >> 1;
        if (nw > span_w) {
            if ((obs_side & 3u) == 2u) ncx32 = x1 - (nw >> 1);
            else if ((obs_side & 3u) == 1u) ncx32 = x0 + (nw >> 1);
        } else if ((obs_side & 0x13u) == 0u) {
            /* No horizontal occluder: blend halfway toward CV center within strict half-cell
             * safety margin (never crossing excluded background cell centers at x0-cpx/2, x1+cpx/2). */
            int32_t max_sh = (cpx_x >> 1) - 1;
            if (max_sh > 4) max_sh = 4;
            if (max_sh > 0) {
                int32_t dmx = (int32_t)sp->cx - ncx32;
                ncx32 += b1_clamp32(dmx / 2, -max_sh, max_sh);
            }
        }
        int32_t ox0 = (int32_t)sp->cx - (sp->w >> 1), ox1 = ox0 + sp->w;
        int32_t xlo = ox0 + (nw >> 1), xhi = ox1 - ((nw + 1) >> 1);
        if (xhi < xlo) xhi = xlo;
        ncx = (int16_t)b1_clamp32(ncx32, xlo, xhi);
    }
    if (nh < sp->h) {
        int32_t ncy32 = (y0 + y1) >> 1;
        if (nh > span_h) {
            if ((obs_side & 12u) == 8u) ncy32 = y1 - (nh >> 1);
            else if ((obs_side & 12u) == 4u) ncy32 = y0 + (nh >> 1);
        } else if ((obs_side & 0x1Cu) == 0u) {
            int32_t max_sh = (cpx_y >> 1) - 1;
            if (max_sh > 4) max_sh = 4;
            if (max_sh > 0) {
                int32_t dmy = (int32_t)sp->cy - ncy32;
                ncy32 += b1_clamp32(dmy / 2, -max_sh, max_sh);
            }
        }
        int32_t oy0 = (int32_t)sp->cy - (sp->h >> 1), oy1 = oy0 + sp->h;
        int32_t ylo = oy0 + (nh >> 1), yhi = oy1 - ((nh + 1) >> 1);
        if (yhi < ylo) yhi = ylo;
        ncy = (int16_t)b1_clamp32(ncy32, ylo, yhi);
    }

    if (nw >= sp->w && nh >= sp->h && ncx == sp->cx && ncy == sp->cy) return 0;
    sp->cx = ncx; sp->cy = ncy; sp->w = nw; sp->h = nh;
    return 1;
}

static int16_t b1_shrink_dim(int16_t cur, int32_t pct, int32_t min_d) {
    int32_t fl = (cur < min_d) ? cur : min_d;
    return (int16_t)b1_clamp32(((int32_t)cur * pct) / 100, fl, cur);
}

/* ============================================================================
 * 3. Public Lifecycle
 * ============================================================================ */

void z8_af_b1_init_defaults(volatile Z8AfB1State *vst) {
    if (!vst) return;
    Z8AfB1State *st = (Z8AfB1State *)vst;
    b1_zero_words(st, (uint32_t)(sizeof(Z8AfB1State) / 4u));
    st->version = Z8_AF_B1_VERSION; st->feature_mask = Z8_B1_FEAT_ALL;
    st->flags = Z8_B1_FLAG_DEFAULT_MASK;
    st->body_shrink_pct = 68u;
    st->head_shrink_pct = 100u;
    st->depth_gap_bins  = 3u;
    st->min_roi_px      = 12u;
    st->coast_cap_us    = 600000u;
    st->bias_gid        = -1;
    st->pol_coast_gid   = -1;
    st->filt_x_q8       = (int32_t)(0xFFu << 24);
    st->filt_y_q8       = (int32_t)((0xFFu << 24) | (0xFFu << 16) | 0xFFu);
    st->reserved[2]     = 0xFF000000u;
    st->coast_cache.group_id = -1; st->wave2_mbox.group_id = -1;
    st->last_near_bin = -1; st->last_far_bin = -1;
    b1_dmb_ishst();
    __atomic_store_n(&vst->magic, Z8_AF_B1_MAGIC, __ATOMIC_RELEASE);
}

/* ============================================================================
 * 4. Servo-Aware 2D Tracked-Depth-Consistent 37x25 PDAF Lobe Isolation
 * ============================================================================ */

/* Pure-integer 1D-first (zero vertical row-chop jitter!) + 2D-fallback obstacle-free sub-lobe finder:
 *   1. First tries a 1D contiguous obstacle-free column span [bc0..bc1] across the full [r0..r1] row span
 *      (eliminating vertical poles, twigs, crossing defenders/pedestrians with ZERO vertical row jitter!).
 *   2. Only if 1D column trimming cannot clear obs_max (horizontal branch / row-stratified flock bird),
 *      falls back to 2D sub-rectangle search [bc0..bc1] x [br0..br1]. */
B1_R117_LUT_SECTION static int b1_find_clean_2d_lobe(
    const z8_pdaf_depth_grid_t *grid,
    uint32_t c0, uint32_t c1, uint32_t r0, uint32_t r1,
    int32_t fg_lo, int32_t fg_hi, int32_t obs_max, int32_t bg_min,
    uint32_t min_fg, uint32_t mode_flags,
    uint8_t *out_c0, uint8_t *out_c1, uint8_t *out_r0, uint8_t *out_r1,
    uint8_t *out_oside
) {
    if (!grid || c0 > c1 || r0 > r1 || c1 >= 37u || r1 >= 25u) return 0;
    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];

    _Alignas(4) uint8_t s_buf[120];
    uint8_t *s_fg  = s_buf;
    uint8_t *s_obs = s_buf + 40;
    uint8_t *s_bg  = s_buf + 80;

    int32_t tc2 = (mode_flags >> 8) ? (int32_t)((mode_flags >> 8) & 0xFFu) : (int32_t)(c0 + c1);
    int32_t tr2 = (int32_t)(r0 + r1);
    uint32_t bc0 = c0, bc1 = c1, br0 = r0, br1 = r1;
    int found = 0;
    uint32_t bg_mul = (mode_flags & 4u) ? 1u : 2u;

    /* Pass 1: 1D contiguous obstacle-free column run over [r0..r1] (preserves full vertical height!) */
    if (mode_flags & 1u) {
        b1_zero_words(s_buf, 30u);
        for (uint32_t r = r0; r <= r1; ++r) {
            uint32_t base = r * 37u;
            for (uint32_t c = c0; c <= c1; ++c) {
                uint32_t i = base + c;
                if (invf[i] || dbin[i] >= 30u) continue;
                int32_t db = (int32_t)dbin[i];
                if (db >= fg_lo && db <= fg_hi) s_fg[c]++;
                else if (db <= obs_max)         s_obs[c]++;
                else if (db >= bg_min)          s_bg[c]++;
            }
        }
        int32_t best_1d = -1000000;
        uint32_t cur = c0;
        while (cur <= c1) {
            while (cur <= c1 && (s_obs[cur] > 0u || s_fg[cur] == 0u || s_bg[cur] > (uint32_t)s_fg[cur] * bg_mul)) cur++;
            if (cur > c1) break;
            uint32_t ca = cur, s1 = cur, cb = cur;
            uint32_t tot_fg = 0u, tot_bg = 0u, run_fg = 0u, run_bg = 0u;
            while (s1 <= c1 && s_obs[s1] == 0u) {
                run_fg += s_fg[s1];
                run_bg += s_bg[s1];
                if (s_fg[s1] > 0u && s_bg[s1] <= (uint32_t)s_fg[s1] * bg_mul) {
                    cb = s1;
                    tot_fg = run_fg;
                    tot_bg = run_bg;
                }
                s1++;
            }
            if (tot_fg >= min_fg && tot_bg <= tot_fg * bg_mul) {
                /* On wide boxes (>= 7 cols: VehicleMain split by vertical pole -> 1..2 clean cols >= 4 fg cells
                 * to minimize left/right pole flip & overshoot; wide AnimalEntire -> 3 clean cols >= 6 fg cells). */
                if ((c1 - c0) >= 6u) {
                    uint32_t min_cols = (mode_flags & 2u) ? 1u : 3u;
                    uint32_t min_keep = (mode_flags & 2u) ? 4u : 6u;
                    while ((cb - ca + 1u) > min_cols) {
                        int32_t d_cur = b1_abs32((int32_t)(ca + cb) - tc2);
                        int32_t d_l   = b1_abs32((int32_t)(ca + 1u + cb) - tc2);
                        int32_t d_r   = b1_abs32((int32_t)(ca + cb - 1u) - tc2);
                        if (d_l < d_cur && d_l <= d_r && tot_fg >= (uint32_t)s_fg[ca] + min_keep) {
                            tot_fg -= s_fg[ca];
                            tot_bg -= s_bg[ca];
                            ca++;
                        } else if (d_r < d_cur && tot_fg >= (uint32_t)s_fg[cb] + min_keep) {
                            tot_fg -= s_fg[cb];
                            tot_bg -= s_bg[cb];
                            cb--;
                        } else {
                            break;
                        }
                    }
                }
                int32_t dist = b1_abs32((int32_t)(ca + cb) - tc2);
                int32_t sc;
                if (mode_flags & 2u) {
                    uint32_t c_fg = (tot_fg > 8u) ? 8u : tot_fg;
                    sc = (int32_t)(c_fg * 24u) - (int32_t)(tot_bg * 6u) - dist * 24;
                } else {
                    sc = (int32_t)(tot_fg * 24u) - (int32_t)(tot_bg * 6u) - dist * 5;
                }
                if (sc > best_1d) {
                    best_1d = sc;
                    bc0 = ca; bc1 = cb; br0 = r0; br1 = r1;
                    found = 1;
                }
            }
            cur = s1 + 1u;
        }
    }

    /* Pass 2: 2D sub-rectangle fallback when 1D column trim could not eliminate the occluder */
    if (!found) {
        uint32_t max_rh = ((r1 - r0 + 1u) * (c1 - c0 + 1u) > 180u) ? 12u : 25u;
        int32_t best_sc = -1000000;
        for (uint32_t ra = r0; ra <= r1; ++ra) {
            b1_zero_words(s_buf, 30u);
            uint32_t rb_lim = (ra + max_rh - 1u < r1) ? (ra + max_rh - 1u) : r1;
            for (uint32_t rb = ra; rb <= rb_lim; ++rb) {
                uint32_t base = rb * 37u;
                for (uint32_t c = c0; c <= c1; ++c) {
                    uint32_t i = base + c;
                    if (invf[i] || dbin[i] >= 30u) continue;
                    int32_t db = (int32_t)dbin[i];
                    if (db >= fg_lo && db <= fg_hi) s_fg[c]++;
                    else if (db <= obs_max)         s_obs[c]++;
                    else if (db >= bg_min)          s_bg[c]++;
                }

                uint32_t cur = c0;
                while (cur <= c1) {
                    while (cur <= c1 && (s_obs[cur] > 0u || s_fg[cur] == 0u || s_bg[cur] > s_fg[cur])) {
                        cur++;
                    }
                    if (cur > c1) break;
                    uint32_t ca = cur, s1 = cur, cb = cur;
                    uint32_t tot_fg = 0u, tot_bg = 0u, run_fg = 0u, run_bg = 0u;
                    while (s1 <= c1 && s_obs[s1] == 0u && s_bg[s1] <= (uint32_t)s_fg[s1] * 2u) {
                        run_fg += s_fg[s1];
                        run_bg += s_bg[s1];
                        if (s_fg[s1] > 0u && s_bg[s1] <= s_fg[s1]) {
                            cb = s1;
                            tot_fg = run_fg;
                            tot_bg = run_bg;
                        }
                        s1++;
                    }
                    if (tot_fg >= min_fg && tot_bg <= tot_fg) {
                        int32_t dist = b1_abs32((int32_t)(ca + cb) - tc2) + b1_abs32((int32_t)(ra + rb) - tr2);
                        int32_t sc = (int32_t)(tot_fg * 24u) - (int32_t)(tot_bg * 8u) - dist * 3;
                        if (sc > best_sc) {
                            best_sc = sc;
                            bc0 = ca; bc1 = cb; br0 = ra; br1 = rb;
                            found = 1;
                        }
                    }
                    cur = s1 + 1u;
                }
            }
        }
        if (!found) return 0;

        uint32_t nc0 = bc1, nc1 = bc0, nr0 = br1, nr1 = br0;
        for (uint32_t r = br0; r <= br1; ++r) {
            uint32_t base = r * 37u;
            for (uint32_t c = bc0; c <= bc1; ++c) {
                uint32_t i = base + c;
                if (!invf[i] && (int32_t)dbin[i] >= fg_lo && (int32_t)dbin[i] <= fg_hi) {
                    if (c < nc0) nc0 = c;
                    if (c > nc1) nc1 = c;
                    if (r < nr0) nr0 = r;
                    if (r > nr1) nr1 = r;
                }
            }
        }
        if (nc0 <= nc1 && nr0 <= nr1) {
            bc0 = nc0; bc1 = nc1; br0 = nr0; br1 = nr1;
        }
    }

    uint8_t oside = 0u;
    if (bc0 > c0) {
        for (uint32_t r = br0; r <= br1; ++r) {
            uint32_t i = r * 37u + (bc0 - 1u);
            if (!invf[i] && dbin[i] < 30u && (int32_t)dbin[i] <= obs_max) { oside |= 1u; break; }
        }
    }
    if (bc1 < c1) {
        for (uint32_t r = br0; r <= br1; ++r) {
            uint32_t i = r * 37u + (bc1 + 1u);
            if (!invf[i] && dbin[i] < 30u && (int32_t)dbin[i] <= obs_max) { oside |= 2u; break; }
        }
    }
    if (br0 > r0) {
        uint32_t base = (br0 - 1u) * 37u;
        for (uint32_t c = bc0; c <= bc1; ++c) {
            uint32_t i = base + c;
            if (!invf[i] && dbin[i] < 30u && (int32_t)dbin[i] <= obs_max) { oside |= 4u; break; }
        }
    }
    if (br1 < r1) {
        uint32_t base = (br1 + 1u) * 37u;
        for (uint32_t c = bc0; c <= bc1; ++c) {
            uint32_t i = base + c;
            if (!invf[i] && dbin[i] < 30u && (int32_t)dbin[i] <= obs_max) { oside |= 8u; break; }
        }
    }

    *out_c0 = (uint8_t)bc0; *out_c1 = (uint8_t)bc1;
    *out_r0 = (uint8_t)br0; *out_r1 = (uint8_t)br1;
    if (out_oside) *out_oside = oside;
    return 1;
}

static __attribute__((noinline)) int b1_analyze_box_ex(
    const z8_pdaf_depth_grid_t *grid, const z8_af_subject_part_t *p,
    uint32_t dims_gap, int32_t prior_bin, uint32_t split_obs_pct,
    z8_b1_depth_stats_t *out, uint16_t *out_twig_cnt, uint8_t *out_obs_side
) {
    if (out_twig_cnt) *out_twig_cnt = 0u;
    if (out_obs_side) *out_obs_side = 0u;
    if (!out) return 0;
    b1_zero_words(out, (uint32_t)(sizeof(*out) / 4u));
    out->near_bin = -1; out->far_bin = -1;
    out->min_depth_i16 = (int16_t)Z8_PDAF_DEPTH_INVALID_I16;
    out->max_depth_i16 = (int16_t)(-32767);
    int32_t fw = (int32_t)(dims_gap & 0xFFFu), fh = (int32_t)((dims_gap >> 12) & 0xFFFu);
    uint32_t gap = (dims_gap >> 24) & 0xFFu;
    if (!grid || !p || p->w <= 0 || p->h <= 0 || fw <= 0 || fh <= 0) return 0;
    if (!gap) gap = 3u;

    int is_q12 = b1_is_q12_grid(grid, fw, fh);
    b1_span_cells(p->cx, p->w, grid->origin_x, grid->cell_w, fw, 37, is_q12, &out->col0, &out->col1);
    b1_span_cells(p->cy, p->h, grid->origin_y, grid->cell_h, fh, 25, is_q12, &out->row0, &out->row1);
    uint32_t c0 = out->col0, c1 = out->col1, r0 = out->row0, r1 = out->row1;

    uint32_t cm = ((c1 - c0 + 1u) * 5u) >> 4, rm = ((r1 - r0 + 1u) * 5u) >> 4;
    uint32_t ic0 = c0 + cm, ic1 = c1 - cm, ir0 = r0 + rm, ir1 = r1 - rm;
    if (ic0 > ic1) { ic0 = c0; ic1 = c1; }
    if (ir0 > ir1) { ir0 = r0; ir1 = r1; }

    _Alignas(4) uint16_t hbuf[64];
    b1_zero_words(hbuf, 32u);
    uint16_t *hist = hbuf, *chist = hbuf + 32;

    const int16_t *dval = &grid->depth_val[0][0];
    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];
    uint16_t valid = 0u, cvalid = 0u;
    int32_t min_d = Z8_PDAF_DEPTH_INVALID_I16, max_d = -32768;

    for (uint32_t r = r0; r <= r1; ++r) {
        uint32_t base = r * 37u;
        int in_r = (r >= ir0 && r <= ir1);
        for (uint32_t c = c0; c <= c1; ++c) {
            uint32_t i = base + c;
            int32_t dv = dval[i]; uint8_t b = dbin[i];
            if (invf[i] || dv == Z8_PDAF_DEPTH_INVALID_I16 || b >= 30u) continue;
            hist[b]++; valid++;
            if (in_r && c >= ic0 && c <= ic1) { chist[b]++; cvalid++; }
            if (dv < min_d) min_d = dv;
            if (dv > max_d) max_d = dv;
        }
    }
    if (!valid) return 0;
    out->valid_cnt = valid; out->min_depth_i16 = (int16_t)min_d; out->max_depth_i16 = (int16_t)max_d;

    uint16_t min_sup = (valid >= 6u) ? 2u : 1u;
    int32_t b_near = -1, b_first = -1, b_far = 0;
    for (int32_t b = 0; b < 30; ++b) {
        uint32_t pair = (uint32_t)hist[b] + hist[b + 1];
        if (!(b & 1)) out->hist_15[b >> 1] = (pair > 255u) ? 255u : (uint8_t)pair;
        if (!hist[b]) continue;
        if (b_first < 0) b_first = b;
        b_far = b;
        if (b_near < 0 && pair >= min_sup) b_near = b;
    }
    if (b_near < 0) b_near = b_first;

    uint32_t trim_wide_flag = (split_obs_pct & 0x100u) ? 2u : 0u;
    uint32_t has_ov_flag    = (split_obs_pct & 0x200u);
    split_obs_pct &= 0xFFu;
    uint32_t prior_tight_sup = 0u, prior_core_sup = 0u;
    if (prior_bin >= 0 && prior_bin < 30) {
        int32_t p0 = (prior_bin > 0) ? (prior_bin - 1) : 0;
        int32_t p1 = (prior_bin < 29) ? (prior_bin + 1) : 29;
        for (int32_t b = p0; b <= p1; ++b) {
            prior_tight_sup += hist[b];
            prior_core_sup  += chist[b];
        }
        /* Guard against background-poisoned prior_bin ONLY when no other SubjectDb group overlaps this
         * box (!has_ov_flag) AND no deeper background plane exists behind prior_bin (b_far <= prior_bin + 2)! */
        if (cvalid >= 4u && !has_ov_flag && b_far <= prior_bin + 2) {
            for (int32_t b2 = 0; b2 + (int32_t)gap <= prior_bin; ++b2) {
                uint32_t c2 = (uint32_t)chist[b2] + chist[b2 + 1];
                if (c2 >= 3u && c2 * 5u >= cvalid * 2u && c2 > prior_core_sup * 2u) {
                    prior_bin = -1;
                    prior_tight_sup = 0u;
                    break;
                }
            }
        }
    }

    int32_t b_subj = b_near;
    if (cvalid >= 3u) {
        int32_t best_b = -1, best_sc = -100000;
        for (int32_t b = 0; b < 29; ++b) {
            uint32_t cpair = (uint32_t)chist[b] + chist[b + 1];
            uint32_t tpair = (uint32_t)hist[b] + hist[b + 1];
            int exact_prior = (prior_bin >= 0 && prior_bin < 30 && (b == prior_bin || b + 1 == prior_bin));
            int adj_prior   = (!exact_prior && prior_bin >= 0 && prior_bin < 30 &&
                               (b == prior_bin + 1 || b + 1 == prior_bin - 1));
            int near_prior  = (exact_prior || adj_prior);
            int guard_cutin = (near_prior && split_obs_pct > 0u);
            if (tpair < min_sup) continue;
            if (guard_cutin ? (cpair < 1u && tpair < 3u) : (cpair < 2u)) continue;

            int behind_strong_fg = 0;
            for (int32_t b2 = 0; b2 + (int32_t)gap <= b; ++b2) {
                if (guard_cutin && b2 <= prior_bin - 2) continue;
                uint32_t c2 = (uint32_t)chist[b2] + chist[b2 + 1];
                uint32_t t2 = (uint32_t)hist[b2] + hist[b2 + 1];
                if ((c2 >= cpair && c2 * 3u >= cvalid) ||
                    (split_obs_pct > 0u && !near_prior && c2 >= 2u && c2 * 4u >= cvalid && t2 * 3u >= valid)) {
                    behind_strong_fg = 1;
                    break;
                }
            }
            if (behind_strong_fg) continue;

            int32_t sc = (int32_t)(cpair * 12u + tpair);
            if (exact_prior) {
                sc += (split_obs_pct ? 120 : 48);
            } else if (adj_prior) {
                sc += (split_obs_pct ? 56 : 32);
            } else if (split_obs_pct && prior_bin >= 0 && prior_bin < 30) {
                if (b <= prior_bin - 3) sc -= 120;
                else if (b + 1 <= prior_bin - 1 && prior_tight_sup >= min_sup) sc -= 96;
            }
            if (sc > best_sc) { best_sc = sc; best_b = b; }
        }
        if (best_b >= 0) b_subj = best_b;
    }
    if (split_obs_pct && prior_bin >= 0 && prior_bin < 29 &&
        (b_subj <= prior_bin - 3 || (b_subj + 1 <= prior_bin - 1 && prior_tight_sup >= 3u))) {
        int32_t pb_best = -1; uint32_t pb_sup = 0u;
        int32_t p0 = (prior_bin >= 1) ? (prior_bin - 1) : 0;
        int32_t p1 = (prior_bin + 1 <= 28) ? (prior_bin + 1) : 28;
        for (int32_t b = p0; b <= p1; ++b) {
            uint32_t tpair = (uint32_t)hist[b] + hist[b + 1];
            if (tpair >= min_sup && tpair > pb_sup) { pb_sup = tpair; pb_best = b; }
        }
        if (pb_best < 0 && b_subj <= prior_bin - 3) {
            p0 = (prior_bin >= 2) ? (prior_bin - 2) : 0;
            p1 = (prior_bin + 2 <= 28) ? (prior_bin + 2) : 28;
            for (int32_t b = p0; b <= p1; ++b) {
                uint32_t tpair = (uint32_t)hist[b] + hist[b + 1];
                if (tpair >= min_sup && tpair > pb_sup) { pb_sup = tpair; pb_best = b; }
            }
        }
        if (pb_best >= 0) b_subj = pb_best;
    }

    int32_t b_peak = (chist[b_subj + 1] > chist[b_subj] || (chist[b_subj + 1] == chist[b_subj] && hist[b_subj + 1] > hist[b_subj]))
                     ? (b_subj + 1) : b_subj;
    int32_t b_lo = b_subj;
    int32_t b_hi = b_subj + 1;
    if (b_peak == b_subj && b_lo >= 2 && hist[b_lo - 1] > 0u &&
        (hist[b_lo - 2] == 0u || hist[b_lo - 1] >= hist[b_lo - 2]) &&
        (uint32_t)hist[b_lo - 1] * 2u < (uint32_t)hist[b_lo]) {
        b_lo--;
    } else if (b_peak == b_subj + 1 && b_hi < 29 && hist[b_hi + 1] > 0u &&
               (b_hi + 1) < b_subj + (int32_t)gap &&
               (uint32_t)hist[b_hi + 1] * 2u < (uint32_t)hist[b_hi]) {
        b_hi++;
    }

    int32_t obs_max = (b_lo - 2 < b_subj - 2) ? (b_lo - 2) : (b_subj - 2);
    if (split_obs_pct && prior_bin >= 2 && b_lo == prior_bin && prior_tight_sup >= 3u) {
        obs_max = prior_bin - 2;
    }

    uint16_t subj_cnt = 0u, far_cnt = 0u, twig_cnt = 0u;
    for (int32_t b = 0; b < 30; ++b) {
        uint16_t hb = hist[b];
        if (b >= b_lo && b <= b_hi)      subj_cnt = (uint16_t)(subj_cnt + hb);
        if (b >= b_subj + (int32_t)gap)  far_cnt  = (uint16_t)(far_cnt + hb);
        if (b <= obs_max)                twig_cnt = (uint16_t)(twig_cnt + hb);
    }
    if (out_twig_cnt) *out_twig_cnt = twig_cnt;

    out->near_bin = (int8_t)b_subj;
    out->far_bin  = (int8_t)b_far;
    out->gap_bins = (b_far > b_subj) ? (uint8_t)(b_far - b_subj) : 0u;
    out->near_cnt = subj_cnt;
    out->far_cnt  = far_cnt;

    int has_bg_split   = ((b_far - b_subj) >= (int32_t)gap && far_cnt >= min_sup);
    int has_twig_split = (twig_cnt >= 2u && b_first <= obs_max);
    if (subj_cnt >= min_sup && (has_bg_split || has_twig_split)) {
        uint32_t fc0 = c1, fc1 = c0, fr0 = r1, fr1 = r0;
        for (uint32_t r = r0; r <= r1; ++r) {
            uint32_t base = r * 37u;
            for (uint32_t c = c0; c <= c1; ++c) {
                uint32_t i = base + c;
                if (invf[i] || dbin[i] >= 30u) continue;
                int32_t db = (int32_t)dbin[i];
                if (db >= b_lo && db <= b_hi) {
                    if (c < fc0) fc0 = c;
                    if (c > fc1) fc1 = c;
                    if (r < fr0) fr0 = r;
                    if (r > fr1) fr1 = r;
                }
            }
        }

        uint8_t oside = 0u;
        if (fc0 <= fc1 && fr0 <= fr1 && split_obs_pct > 0u && twig_cnt >= 2u) {
            uint32_t rem_obs = 0u, rem_val = 0u;
            for (uint32_t r = fr0; r <= fr1; ++r) {
                uint32_t base = r * 37u;
                for (uint32_t c = fc0; c <= fc1; ++c) {
                    uint32_t i = base + c;
                    if (invf[i] || dbin[i] >= 30u) continue;
                    rem_val++;
                    if ((int32_t)dbin[i] <= obs_max) rem_obs++;
                }
            }
            if (rem_obs >= 1u && (rem_obs * 100u >= split_obs_pct * (rem_val ? rem_val : 1u) || rem_val <= 5u)) {
                uint8_t lc0 = 0u, lc1 = 0u, lr0 = 0u, lr1 = 0u, los = 0u;
                uint32_t lobe_flags = 1u | trim_wide_flag | (((c0 + c1) & 0xFFu) << 8);
                if (b1_find_clean_2d_lobe(grid, fc0, fc1, fr0, fr1,
                                          b_lo, b_hi, obs_max, b_subj + (int32_t)gap,
                                          min_sup, lobe_flags, &lc0, &lc1, &lr0, &lr1, &los)) {
                    fc0 = lc0; fc1 = lc1; fr0 = lr0; fr1 = lr1;
                    oside = los;
                }
            }
        }

        if (fc0 <= fc1 && fr0 <= fr1) {
            if (has_twig_split && oside == 0u) oside = 0x10u;
            out->bimodal = 1u;
            out->fg_col0 = (uint8_t)fc0; out->fg_col1 = (uint8_t)fc1;
            out->fg_row0 = (uint8_t)fr0; out->fg_row1 = (uint8_t)fr1;
            if (out_obs_side) *out_obs_side = oside;
        }
    }
    return 1;
}

int z8_af_b1_analyze_depth_box(
    const z8_pdaf_depth_grid_t *grid,
    int32_t cx, int32_t cy, int32_t w, int32_t h,
    int32_t fw, int32_t fh, uint32_t gap, z8_b1_depth_stats_t *out
) {
    z8_af_subject_part_t tmp;
    tmp.cx = (int16_t)cx; tmp.cy = (int16_t)cy; tmp.w = (int16_t)w; tmp.h = (int16_t)h;
    uint32_t dg = ((uint32_t)(fw > 0 ? fw : 0) & 0xFFFu) |
                  (((uint32_t)(fh > 0 ? fh : 0) & 0xFFFu) << 12) |
                  ((gap & 0xFFu) << 24);
    return b1_analyze_box_ex(grid, &tmp, dg, -1, 0u, out, NULL, NULL);
}

/* Probe 37x25 PDAF cells overlapping (or nearest to) a candidate box [cx,cy,w,h] */
static __attribute__((noinline)) void b1_probe_box_cells(
    const z8_pdaf_depth_grid_t *grid,
    int32_t cx, int32_t cy, int32_t w, int32_t h,
    int32_t fw, int32_t fh, int32_t prior_bin,
    uint32_t *out_valid, uint32_t *out_subj, uint32_t *out_occl, uint32_t *out_far_bg
) {
    uint32_t val = 0u, subj = 0u, occl = 0u, fbg = 0u;
    if (grid && prior_bin >= 0 && prior_bin < 30) {
        int is_q12 = b1_is_q12_grid(grid, fw, fh);
        int32_t ew = (w < 8) ? 8 : w;
        int32_t eh = (h < 8) ? 8 : h;
        uint8_t c0 = 0u, c1 = 0u, r0 = 0u, r1 = 0u;
        b1_span_cells(cx, ew, grid->origin_x, grid->cell_w, fw, 37, is_q12, &c0, &c1);
        b1_span_cells(cy, eh, grid->origin_y, grid->cell_h, fh, 25, is_q12, &r0, &r1);
        const uint8_t *dbin = &grid->depth_bin[0][0];
        const uint8_t *invf = &grid->invalid_flag[0][0];
        for (uint32_t r = r0; r <= r1; ++r) {
            uint32_t base = r * 37u;
            for (uint32_t c = c0; c <= c1; ++c) {
                uint32_t i = base + c;
                uint8_t b = dbin[i];
                if (invf[i] || b >= 30u) continue;
                val++;
                int32_t db = (int32_t)b;
                if (db <= prior_bin - 3) occl++;
                else if (b1_abs32(db - prior_bin) <= 2) subj++;
                else if (db >= prior_bin + 4) fbg++;
            }
        }
    }
    *out_valid  = val;
    *out_subj   = subj;
    *out_occl   = occl;
    *out_far_bg = fbg;
}

/* r137. Only contract a measured, stationary eye when the remaining
 * window has two supporting depth cells and no other valid depth.
 * Never shift its centre or enlarge a small detection. */
static B1_R137_FV_SECTION int
b1_eye_window_r137(const z8_pdaf_depth_grid_t *grid, z8_af_subject_part_t *p,
                   int32_t fw, int32_t fh, int32_t prior, int32_t floor_px) {
    if (p->detect_status != 1u || p->w <= floor_px || p->h <= floor_px ||
        prior < 0 || prior >= 30) return 0;
    int32_t w = (p->w * 3 + 3) >> 2, h = (p->h * 3 + 3) >> 2;
    if (w < floor_px) w = floor_px;
    if (h < floor_px) h = floor_px;
    uint32_t n, same, occ, bg;
    b1_probe_box_cells(grid, p->cx, p->cy, w, h, fw, fh, prior, &n, &same, &occ, &bg);
    if (same < 2 || n != same) return 0;
    p->w = (int16_t)w;
    p->h = (int16_t)h;
    return 1;
}

static inline uint32_t b1_part_cap_r137(uint32_t feat, uint32_t slot, uint32_t limit) {
    if (!(feat & (1u << 31)) || slot > 5u) return limit;
    uint32_t cap = (slot == 2u || slot == 3u) ? 100000u :
                   (slot <= 1u ? 200000u : 300000u);
    return cap < limit ? cap : limit;
}

/* Return single nearest valid 37x25 PDAF cell depth_bin (or -1 if invalid) to pixel (cx, cy) */
static int32_t b1_nearest_cell_bin(
    const z8_pdaf_depth_grid_t *grid, int32_t cx, int32_t cy, int32_t fw, int32_t fh
) {
    if (!grid) return -1;
    int is_q12 = b1_is_q12_grid(grid, fw, fh);
    uint8_t c0 = 0u, c1 = 0u, r0 = 0u, r1 = 0u;
    b1_span_cells(cx, 1, grid->origin_x, grid->cell_w, fw, 37, is_q12, &c0, &c1);
    b1_span_cells(cy, 1, grid->origin_y, grid->cell_h, fh, 25, is_q12, &r0, &r1);
    uint32_t idx = (uint32_t)r0 * 37u + (uint32_t)c0;
    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];
    if (invf[idx] || dbin[idx] >= 30u) return -1;
    return (int32_t)dbin[idx];
}

/* Exact L4-matching cell-center containment probe for small precision ROIs (with nearest-cell fallback when n==0) */
static __attribute__((noinline)) void b1_probe_exact_roi(
    const z8_pdaf_depth_grid_t *grid,
    int32_t cx, int32_t cy, int32_t w, int32_t h,
    int32_t fw, int32_t fh, int32_t prior_bin,
    uint32_t *out_valid, uint32_t *out_subj, uint32_t *out_occl, uint32_t *out_far_bg
) {
    uint32_t val = 0u, subj = 0u, occl = 0u, fbg = 0u;
    if (grid && prior_bin >= 0 && prior_bin < 30 && w > 0 && h > 0) {
        int is_q12 = b1_is_q12_grid(grid, fw, fh);
        int32_t x0 = cx - (w >> 1), x1 = cx + ((w + 1) >> 1);
        int32_t y0 = cy - (h >> 1), y1 = cy + ((h + 1) >> 1);
        uint8_t c0 = 0u, c1 = 0u, r0 = 0u, r1 = 0u;
        b1_span_cells(cx, w + 12, grid->origin_x, grid->cell_w, fw, 37, is_q12, &c0, &c1);
        b1_span_cells(cy, h + 12, grid->origin_y, grid->cell_h, fh, 25, is_q12, &r0, &r1);
        const uint8_t *dbin = &grid->depth_bin[0][0];
        const uint8_t *invf = &grid->invalid_flag[0][0];
        uint32_t in_cnt = 0u;
        int32_t best_d2 = 1000000, near_db = -1;
        for (uint32_t r = r0; r <= r1; ++r) {
            uint32_t base = r * 37u;
            for (uint32_t c = c0; c <= c1; ++c) {
                uint32_t i = base + c;
                uint8_t b = dbin[i];
                if (invf[i] || b >= 30u) continue;
                int32_t gx = 0, gy = 0;
                b1_cell_center_px(grid, r, c, fw, fh, is_q12, &gx, &gy);
                int32_t dx = gx - cx, dy = gy - cy;
                int32_t d2 = dx * dx + dy * dy;
                if (d2 < best_d2) { best_d2 = d2; near_db = (int32_t)b; }
                if (gx >= x0 && gx <= x1 && gy >= y0 && gy <= y1) {
                    in_cnt++;
                    val++;
                    int32_t db_c = (int32_t)b;
                    if (db_c <= prior_bin - 3) occl++;
                    else if (b1_abs32(db_c - prior_bin) <= 2) subj++;
                    else if (db_c >= prior_bin + 4) fbg++;
                }
            }
        }
        if (in_cnt == 0u && near_db >= 0) {
            val = 1u;
            if (near_db <= prior_bin - 3) occl = 1u;
            else if (b1_abs32(near_db - prior_bin) <= 2) subj = 1u;
            else if (near_db >= prior_bin + 4) fbg = 1u;
        }
    }
    *out_valid  = val;
    *out_subj   = subj;
    *out_occl   = occl;
    *out_far_bg = fbg;
}

/* Check whether a specific group_id is still active & non-expired in SubjectDb */
static int b1_gid_is_live(const z8_subject_db_t *db, int32_t gid) {
    if (!db || gid < 0) return 0;
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) {
        const z8_subject_group_t *g = &db->groups[i];
        if (g->state == Z8_SUBJ_STATE_ACTIVE && !g->all_parts_expired && g->group_id == gid) {
            return 1;
        }
    }
    return 0;
}

/* Check whether another active subject group in SubjectDb spatially overlaps refp (crossing occluder!) */
static int b1_has_overlapping_other_subj(
    const z8_subject_db_t *db, int32_t self_gid, const z8_af_subject_part_t *refp
) {
    if (!db || !refp || refp->w <= 0 || refp->h <= 0) return 0;
    static const uint8_t k_cats[6] = {
        (uint8_t)Z8_CAT_FACE_IND,    (uint8_t)Z8_CAT_HEAD_IND,
        (uint8_t)Z8_CAT_BODY_IND,    (uint8_t)Z8_CAT_ANIMAL_HEAD,
        (uint8_t)Z8_CAT_ANIMAL_ENTIRE, (uint8_t)Z8_CAT_VEHICLE_MAIN
    };
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) {
        const z8_subject_group_t *g = &db->groups[i];
        if (g->state != Z8_SUBJ_STATE_ACTIVE || g->all_parts_expired || g->group_id == self_gid) continue;
        for (uint32_t k = 0u; k < 6u; ++k) {
            uint32_t c = (uint32_t)k_cats[k];
            int8_t ps = g->part_slot[c];
            if ((uint32_t)ps >= Z8_MAX_PARTS_PER_CAT) continue;
            const z8_subject_part_t *p = &db->banks[c].parts[(uint32_t)ps];
            if (p->state != Z8_SUBJ_STATE_ACTIVE || p->expired_flag) continue;
            int32_t ox = (p->det_w > 0) ? p->det_cx : p->trk_cx;
            int32_t oy = (p->det_w > 0) ? p->det_cy : p->trk_cy;
            int32_t ow = (p->det_w > 0) ? p->det_w  : p->trk_w;
            int32_t oh = (p->det_w > 0) ? p->det_h  : p->trk_h;
            if (ow <= 0 || oh <= 0) continue;
            if (self_gid == 30 &&
                b1_abs32(ox - (int32_t)refp->cx) <= 16 &&
                b1_abs32(oy - (int32_t)refp->cy) <= 16) {
                break;
            }
            if (b1_abs32(ox - (int32_t)refp->cx) * 2 <= (ow + (int32_t)refp->w + 20) &&
                b1_abs32(oy - (int32_t)refp->cy) * 2 <= (oh + (int32_t)refp->h + 20)) {
                return 1;
            }
        }
    }
    return 0;
}

/* Count cells matching [target_bin - 2 .. target_bin + 2] across any valid part on e0 */
static __attribute__((noinline)) uint32_t b1_count_e0_prior_cells(
    const z8_pdaf_depth_grid_t *grid,
    const z8_af_subject_entry_t *e0,
    const z8_af_subject_part_t *orig_head,
    int32_t fw, int32_t fh, int32_t target_bin
) {
    if (!grid || !e0 || target_bin < 0 || target_bin >= 30) return 0u;
    const z8_af_subject_part_t *boxes[3];
    boxes[0] = b1_part_valid(&e0->face) ? &e0->face : NULL;
    boxes[1] = (orig_head && b1_part_valid(orig_head)) ? orig_head
             : (b1_part_valid(&e0->head) ? &e0->head : NULL);
    boxes[2] = b1_part_valid(&e0->body) ? &e0->body : NULL;
    uint32_t best = 0u;
    for (uint32_t k = 0u; k < 3u; ++k) {
        if (!boxes[k]) continue;
        uint32_t v = 0u, s = 0u, o = 0u, bg = 0u;
        b1_probe_box_cells(grid, boxes[k]->cx, boxes[k]->cy, boxes[k]->w, boxes[k]->h, fw, fh, target_bin, &v, &s, &o, &bg);
        if (s > best) best = s;
    }
    return best;
}

/* Zero-Jitter Nearest-Clean-Cell Occluder Rescue for Precision ROIs (Eye, AnimalEye, Helmet, Cockpit)
 * AND 100%-Occluded Face/Head boxes (e.g. cut-in defender or transient pole/passerby pass-through!):
 *   1. Verified 3-plane bimodal or SubjectDb crossing-occluder proof so single-subject radial walks,
 *      defocus recovery, and fast whip-pans NEVER false-fire.
 *   2. Shifts onto opposite eye (if unoccluded) or the SINGLE NEAREST clean subject-depth cell (br, bc)
 *      inside Face -> Head -> Body (plus 1-cell halo during full pass-through), minimizing ErrPx & JitPx! */
B1_REID_AUX_SECTION static int b1_rescue_occluded_prec_roi(
    const Z8AfB1State *st,
    const z8_pdaf_depth_grid_t *grid,
    const z8_subject_db_t *db,
    z8_af_subject_entry_t *e0,
    const z8_af_subject_part_t *orig_head,
    uint32_t slot,
    z8_af_subject_part_t *sp,
    int32_t fw, int32_t fh, uint32_t dg, int32_t min_roi, int32_t prior_bin,
    uint32_t vstk, uint8_t af_lock_flags
) {
    int no_shrink = ((af_lock_flags & 0x80u) != 0u);
    uint8_t af_lock = (uint8_t)(af_lock_flags & 0x7Fu);
    if (!grid || !e0 || !sp || vstk < 3u || prior_bin < 2 || prior_bin >= 26) return 0;
    int is_eye  = (slot == 2u || slot == 3u);
    int is_helm = b1_is_rider_helmet(e0, slot);
    int is_prec = (is_eye || is_helm);
    int is_anim = b1_is_animal_entry(e0, (int32_t)slot);
    int32_t eye_fl = (no_shrink || is_anim) ? b1_bird_eye_floor_w(fw) : ((e0->group_id == 30) ? 12 : 8);

    uint32_t val = 0u, subj = 0u, occl = 0u, fbg = 0u;
    if (is_prec) {
        b1_probe_exact_roi(grid, sp->cx, sp->cy, sp->w, sp->h, fw, fh, prior_bin, &val, &subj, &occl, &fbg);
    } else {
        b1_probe_box_cells(grid, sp->cx, sp->cy, sp->w, sp->h, fw, fh, prior_bin, &val, &subj, &occl, &fbg);
    }
    if (val == 0u) return 0;
    int is_fbg_rescue = (is_eye && occl == 0u && subj == 0u && fbg > 0u && prior_bin <= 22 && (af_lock != 0u || vstk >= 4u));
    if (!is_fbg_rescue) {
        if (occl == 0u) return 0;
        if (is_prec) {
            if (occl * 100u < 22u * val) return 0;
        } else {
            /* For Face/Head, bimodal lobe isolation handles partial overlap (subj >= 2);
             * rescue here whenever >= 60% occluded and <= 1 clean subject cell remains inside the box! */
            if (subj >= 2u || occl * 100u < 60u * val) return 0;
        }
    }

    const z8_af_subject_part_t *ov_ref = b1_part_valid(&e0->face) ? &e0->face
                                       : ((orig_head && b1_part_valid(orig_head)) ? orig_head : sp);
    uint32_t e0_prior = (subj > 0u) ? subj : b1_count_e0_prior_cells(grid, e0, orig_head, fw, fh, prior_bin);
    int has_overlap = 0;
    if (is_fbg_rescue) {
        if (e0_prior == 0u) return 0;
    } else {
        has_overlap = b1_has_overlapping_other_subj(db, e0->group_id, ov_ref);
        if (!af_lock && !has_overlap && !is_helm) return 0;
        if (!has_overlap) {
            if (b1_is_people_entry(e0, (int32_t)slot) || e0_prior == 0u) return 0;
            z8_b1_depth_stats_t ov_ds;
            uint16_t ov_twig = 0u;
            int three_plane_ok = (b1_analyze_box_ex(grid, ov_ref, dg, prior_bin, 18u, &ov_ds, &ov_twig, NULL) &&
                                  ov_ds.valid_cnt > 0u && ov_twig >= 2u &&
                                  ov_ds.far_bin >= prior_bin + 3);
            if (!three_plane_ok && !is_helm) {
                return 0;
            }
        }
    }
    int has_cross = has_overlap;

    int is_q12 = b1_is_q12_grid(grid, fw, fh);

    /* 1. For multi-cell precision boxes (>= 14px, e.g. RiderHelmet / wide Eye), try in-place clean lobe trim */
    if (!is_fbg_rescue && is_prec && subj > 0u && (sp->w >= 14 || sp->h >= 14)) {
        uint8_t c0 = 0u, c1 = 0u, r0 = 0u, r1 = 0u;
        b1_span_cells(sp->cx, sp->w, grid->origin_x, grid->cell_w, fw, 37, is_q12, &c0, &c1);
        b1_span_cells(sp->cy, sp->h, grid->origin_y, grid->cell_h, fh, 25, is_q12, &r0, &r1);
        uint8_t lc0 = 0u, lc1 = 0u, lr0 = 0u, lr1 = 0u, los = 0u;
        if (b1_find_clean_2d_lobe(grid, c0, c1, r0, r1,
                                  prior_bin - 2, prior_bin + 2, prior_bin - 3, prior_bin + 4,
                                  1u, 1u, &lc0, &lc1, &lr0, &lr1, &los)) {
            z8_b1_depth_stats_t tmp_ds;
            b1_zero_words(&tmp_ds, (uint32_t)(sizeof(tmp_ds) / 4u));
            tmp_ds.fg_col0 = lc0; tmp_ds.fg_col1 = lc1;
            tmp_ds.fg_row0 = lr0; tmp_ds.fg_row1 = lr1;
            int32_t md = is_eye ? eye_fl : min_roi;
            if (b1_apply_fg_box(grid, &tmp_ds, fw, fh, md, los, sp)) return 1;
        }
    }

    /* 2. If eye slot, switch to opposite eye when unoccluded (skip on fbg_rescue to avoid 21px glare jump!) */
    if (!is_fbg_rescue && is_eye && !b1_is_plane_cockpit(e0, slot)) {
        uint32_t oslot = (slot == 2u) ? 3u : 2u;
        const z8_af_subject_part_t *oep = b1_part(e0, oslot);
        if (b1_part_valid(oep)) {
            uint32_t ov = 0u, os = 0u, oo = 0u, ob = 0u;
            b1_probe_exact_roi(grid, oep->cx, oep->cy, oep->w, oep->h, fw, fh, prior_bin, &ov, &os, &oo, &ob);
            if (ov > 0u && oo == 0u && os > 0u) {
                sp->cx = oep->cx; sp->cy = oep->cy;
                sp->w  = (is_anim && oep->w < eye_fl) ? (int16_t)eye_fl : oep->w;
                sp->h  = (is_anim && oep->h < eye_fl) ? (int16_t)eye_fl : oep->h;
                return 1;
            }
        }
    }

    /* 3. Nearest-clean-cell search across Face -> Head/VehicleMain -> Body (+ 1-cell halo on 100% pass-through);
     *    for RiderHelmet, search Helmet itself BEFORE wider VehicleMain! */
    const z8_af_subject_part_t *parents[4];
    z8_af_subject_part_t halo_box;
    int is_helm_slot = is_helm;
    if (is_helm_slot) {
        parents[0] = b1_part_valid(sp) ? sp : NULL;
        parents[1] = (orig_head && b1_part_valid(orig_head)) ? orig_head : (b1_part_valid(&e0->head) ? &e0->head : NULL);
        parents[2] = NULL;
    } else {
        parents[0] = b1_part_valid(&e0->face) ? &e0->face : NULL;
        parents[1] = (orig_head && b1_part_valid(orig_head)) ? orig_head : (b1_part_valid(&e0->head) ? &e0->head : NULL);
        parents[2] = (!is_fbg_rescue && b1_part_valid(&e0->body)) ? &e0->body : NULL;
    }
    parents[3] = NULL;
    if (!is_fbg_rescue && e0_prior == 0u && has_cross) {
        b1_copy_words(&halo_box, ov_ref, 4u);
        halo_box.w = (int16_t)(halo_box.w + 24);
        halo_box.h = (int16_t)(halo_box.h + 22);
        b1_clamp_part_box(&halo_box, fw, fh);
        parents[3] = &halo_box;
    }

    int have_prev_c = (!is_fbg_rescue && st && st->coast_cache.valid && st->coast_cache.group_id == e0->group_id);
    int32_t prev_cx = have_prev_c ? (int32_t)st->coast_cache.cx : (int32_t)sp->cx;
    int32_t prev_cy = have_prev_c ? (int32_t)st->coast_cache.cy : (int32_t)sp->cy;

    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];
    int32_t box_d = is_eye ? eye_fl : (min_roi < 10 ? 10 : min_roi);

    for (uint32_t pk = 0u; pk < 4u; ++pk) {
        const z8_af_subject_part_t *pb = parents[pk];
        if (!pb) continue;
        uint8_t c0 = 0u, c1 = 0u, r0 = 0u, r1 = 0u;
        b1_span_cells(pb->cx, pb->w, grid->origin_x, grid->cell_w, fw, 37, is_q12, &c0, &c1);
        b1_span_cells(pb->cy, pb->h, grid->origin_y, grid->cell_h, fh, 25, is_q12, &r0, &r1);

        int32_t best_cost = 1000000;
        int32_t best_gx = 0, best_gy = 0;
        int hit = 0;

        for (uint32_t r = r0; r <= r1; ++r) {
            uint32_t base = r * 37u;
            for (uint32_t c = c0; c <= c1; ++c) {
                uint32_t i = base + c;
                if (invf[i] || dbin[i] >= 30u) continue;
                int32_t db_c = (int32_t)dbin[i];
                int32_t z_err = b1_abs32(db_c - prior_bin);
                if (z_err > (has_cross ? 1 : 2)) continue;

                int32_t gx = 0, gy = 0;
                b1_cell_center_px(grid, r, c, fw, fh, is_q12, &gx, &gy);
                int32_t px0 = (int32_t)pb->cx - (pb->w >> 1) + (box_d >> 1);
                int32_t px1 = (int32_t)pb->cx + (pb->w >> 1) - (box_d >> 1);
                int32_t py0 = (int32_t)pb->cy - (pb->h >> 1) + (box_d >> 1);
                int32_t py1 = (int32_t)pb->cy + (pb->h >> 1) - (box_d >> 1);
                if (px1 >= px0) gx = b1_clamp32(gx, px0, px1);
                if (py1 >= py0) gy = b1_clamp32(gy, py0, py1);

                if (is_fbg_rescue && (b1_abs32(gx - (int32_t)sp->cx) > 22 || b1_abs32(gy - (int32_t)sp->cy) > 22)) {
                    continue;
                }
                if (!is_fbg_rescue && pk == 3u &&
                    (b1_abs32(gx - (int32_t)sp->cx) + b1_abs32(gy - (int32_t)sp->cy)) > 26) {
                    continue;
                }

                uint32_t cv = 0u, cs = 0u, co = 0u, cbg = 0u;
                b1_probe_exact_roi(grid, gx, gy, box_d, box_d, fw, fh, prior_bin, &cv, &cs, &co, &cbg);
                if (co > 0u || cs == 0u || (is_fbg_rescue && cbg > 0u)) continue;

                int32_t cost = b1_abs32(gx - (int32_t)sp->cx) + b1_abs32(gy - (int32_t)sp->cy)
                             + z_err * 6 + (int32_t)(cbg * 12u);
                if (have_prev_c) {
                    cost += (b1_abs32(gx - prev_cx) + b1_abs32(gy - prev_cy)) >> 1;
                }
                if (cost < best_cost) {
                    best_cost = cost;
                    best_gx = gx;
                    best_gy = gy;
                    hit = 1;
                }
            }
        }

        if (hit) {
            if (is_fbg_rescue) {
                /* Zero-jitter in-place aperture expansion: widen ROI just enough to include nearest
                 * clean prior_bin cell (best_gx, best_gy) with <= 2 px center nudge so L4's 20th-pct
                 * PDAF locks onto the subject plane without lateral box-center jitter spikes! */
                int32_t dx = best_gx - (int32_t)sp->cx;
                int32_t dy = best_gy - (int32_t)sp->cy;
                int32_t ncx = (int32_t)sp->cx + b1_clamp32(dx, -2, 2);
                int32_t ncy = (int32_t)sp->cy + b1_clamp32(dy, -2, 2);
                int32_t cap_w = ((int32_t)pb->w < 20) ? (int32_t)pb->w : 20;
                int32_t cap_h = ((int32_t)pb->h < 18) ? (int32_t)pb->h : 18;
                if (cap_w < (int32_t)sp->w) cap_w = (int32_t)sp->w;
                if (cap_h < (int32_t)sp->h) cap_h = (int32_t)sp->h;
                int32_t nw = b1_clamp32(b1_abs32(best_gx - ncx) * 2 + 6, (int32_t)sp->w, cap_w);
                int32_t nh = b1_clamp32(b1_abs32(best_gy - ncy) * 2 + 6, (int32_t)sp->h, cap_h);
                uint32_t nv = 0u, ns = 0u, no = 0u, nbg = 0u;
                b1_probe_exact_roi(grid, ncx, ncy, nw, nh, fw, fh, prior_bin, &nv, &ns, &no, &nbg);
                if (ns > 0u && no == 0u) {
                    sp->cx = (int16_t)ncx;
                    sp->cy = (int16_t)ncy;
                    sp->w  = (int16_t)nw;
                    sp->h  = (int16_t)nh;
                    return 1;
                }
                continue;
            }
            /* Pull rescued center slightly back toward original ROI (up to +-3 px) while keeping
             * exact PDAF containment clean (co == 0 && cs > 0) to minimize ErrPx & JitPx! */
            int32_t rdx = (int32_t)sp->cx - best_gx;
            int32_t rdy = (int32_t)sp->cy - best_gy;
            int32_t tx = best_gx + b1_clamp32(rdx, -3, 3);
            int32_t ty = best_gy + b1_clamp32(rdy, -3, 3);
            if (tx != best_gx || ty != best_gy) {
                uint32_t tv = 0u, ts = 0u, to = 0u, tbg = 0u;
                b1_probe_exact_roi(grid, tx, ty, box_d, box_d, fw, fh, prior_bin, &tv, &ts, &to, &tbg);
                if (to == 0u && ts > 0u) {
                    best_gx = tx;
                    best_gy = ty;
                }
            }
            sp->cx = (int16_t)best_gx;
            sp->cy = (int16_t)best_gy;
            if (!is_eye || (!no_shrink && sp->w > eye_fl)) {
                if (sp->w > box_d) sp->w = (int16_t)box_d;
                if (sp->h > box_d) sp->h = (int16_t)box_d;
            }
            return 1;
        }
    }
    return 0;
}

/* Update continuous Q4 subject depth tracker (reserved[6]):
 *   - Tracks unimodal radial motion (e.g. f/1.2 walking approach) with 0.5-alpha zero-lag response
 *     anchored to crisp eye plane when available.
 *   - Freezes sq4 against >=3-bin closer crossing occluders as long as ANY part on e0 still has
 *     prior_bin cells (or up to 24 frames when another SubjectDb group overlaps e0; 3 frames for poles). */
static void b1_update_subj_depth_q4(
    Z8AfB1State *st,
    const z8_pdaf_depth_grid_t *grid,
    const z8_subject_db_t *db,
    const z8_af_subject_entry_t *e0,
    const z8_af_subject_part_t *orig_head,
    const z8_af_subject_part_t *sp,
    uint32_t slot,
    uint32_t dg,
    uint8_t af_lock,
    int is_moving_cam
) {
    if (!grid || !e0 || !sp) return;
    int32_t fw = (int32_t)(dg & 0xFFFu), fh = (int32_t)((dg >> 12) & 0xFFFu);
    const z8_af_subject_part_t *refp = sp;
    if (b1_part_valid(&e0->face) && e0->face.w >= 18 && e0->face.h >= 18) {
        refp = &e0->face;
    } else if (orig_head && b1_part_valid(orig_head) && orig_head->w >= 18 && orig_head->h >= 18) {
        refp = orig_head;
    } else if (b1_part_valid(&e0->body) && e0->body.w >= 18 && e0->body.h >= 18) {
        refp = &e0->body;
    }

    uint32_t r6 = st->reserved[6];
    uint32_t jmp = r6 & 0xFFu;
    uint32_t sq4_p1 = (r6 >> 8) & 0xFFFFu;
    uint32_t vstk = (r6 >> 24) & 0xFFu;
    int32_t cur_est = (sq4_p1 > 0u && sq4_p1 <= 480u) ? (int32_t)(((sq4_p1 - 1u) + 8u) >> 4) : -1;
    int has_ov = (cur_est >= 0) ? b1_has_overlapping_other_subj(db, e0->group_id, refp) : 0;

    int32_t prior_bin = b1_resolve_prior_bin(st);
    z8_b1_depth_stats_t rds;
    uint16_t rtwig = 0u;
    if (!b1_analyze_box_ex(grid, refp, dg, prior_bin, 18u | (has_ov ? 0x200u : 0u), &rds, &rtwig, NULL) ||
        rds.valid_cnt == 0u || rds.near_bin < 0 || rds.near_bin >= 30) {
        return;
    }

    int32_t obs_b = (int32_t)rds.near_bin;
    /* Anchor directly to crisp unoccluded eye plane (NEVER let crossing occluder ratchet sq4 down!) */
    if (slot == 2u || slot == 3u) {
        int32_t eb = b1_nearest_cell_bin(grid, sp->cx, sp->cy, fw, fh);
        if (eb >= 0) {
            if (cur_est < 0) {
                if (eb < obs_b) obs_b = eb;
            } else if (b1_abs32(eb - cur_est) <= 2 && !(has_ov && vstk >= 3u && eb < cur_est && rtwig > 0u)) {
                obs_b = eb;
            }
        }
    }

    int32_t sq4;
    if (sq4_p1 == 0u || sq4_p1 > 480u) {
        /* Never latch initial depth onto a far background wall (>= 20) while defocused! */
        if (!af_lock && obs_b >= 20) return;
        sq4  = obs_b << 4;
        jmp  = 0u;
        vstk = 1u;
    } else {
        sq4 = (int32_t)(sq4_p1 - 1u);
        int32_t cur_bin = (sq4 + 8) >> 4;
        int ov_protected = (has_ov && vstk >= 3u && cur_bin <= 16);
        int ov_near_occl = (ov_protected && obs_b <= cur_bin - 2);
        if (!ov_near_occl && b1_abs32(obs_b - cur_bin) <= 2) {
            if (ov_protected && obs_b < cur_bin) {
                /* Freeze downward sq4 ratchet whenever a closer occluder is present (rtwig > 0),
                 * while allowing genuine sustained unimodal 1-bin approach (e.g. couple walking
                 * forward, rtwig == 0) after 5 consecutive frames! */
                if (rtwig == 0u) {
                    jmp++;
                    if (jmp >= 5u) {
                        sq4 = obs_b * 16;
                        jmp = 0u;
                    }
                } else {
                    jmp = 0u;
                }
            } else {
                sq4 = (sq4 + (obs_b * 16) + 1) >> 1;
                jmp = 0u;
            }
            if (vstk < 250u) vstk++;
        } else if (obs_b <= cur_bin - 3 || ov_near_occl) {
            /* If cur_bin has NO deeper background plane behind it AND no overlapping SubjectDb group,
             * cur_bin was latched onto a background wall -> snap immediately to foreground obs_b!
             * Under verified SubjectDb crossing overlap (ov_protected), hold sq4 even when the crossing
             * passerby fills e0->face (leaving 0 background cells inside e0->face)!
             * Only count e0_prior when obs_b <= cur_bin - 3 so a cur_bin - 2 plane never self-validates. */
            uint32_t e0_prior = (obs_b <= cur_bin - 3)
                                ? b1_count_e0_prior_cells(grid, e0, orig_head, fw, fh, cur_bin) : 0u;
            int hold_occl_unlocked = (vstk >= 3u && (ov_protected || (rds.far_bin > cur_bin + 2 && e0_prior >= 2u)));
            if ((!af_lock && !hold_occl_unlocked) || (!ov_protected && rds.far_bin <= cur_bin + 2)) {
                sq4  = obs_b * 16;
                jmp  = 0u;
                vstk = 1u;
            } else {
                if (e0_prior >= (ov_protected ? 1u : 2u)) {
                    jmp = 0u;
                    if (vstk < 250u) vstk++;
                } else {
                    uint32_t jmp_lim = has_ov ? 45u : 3u;
                    jmp++;
                    if (jmp >= jmp_lim) {
                        sq4  = obs_b * 16;
                        jmp  = 0u;
                        vstk = 1u;
                    }
                }
            }
        } else {
            /* obs_b >= cur_bin + 3: reject unimodal background wall when CV box lags during whip-pan! */
            if (!rds.bimodal && (is_moving_cam || !af_lock) && obs_b >= 17) {
                jmp = 0u;
            } else {
                jmp++;
                if (jmp >= 4u) {
                    sq4  = obs_b * 16;
                    jmp  = 0u;
                    vstk = 1u;
                }
            }
        }
    }
    sq4 = b1_clamp32(sq4, 0, 479);
    st->reserved[6] = (jmp & 0xFFu) | (((uint32_t)(sq4 + 1) & 0xFFFFu) << 8) | ((vstk & 0xFFu) << 24);
    st->filt_x_q8   = b1_set_byte(st->filt_x_q8, 24u, (uint32_t)((sq4 + 8) >> 4));
}

/* Stabilize sub-box PDAF aperture:
 *   1. Multi-cell support floor (>= 24x20 px -> >= 6 cells, 20th-pct target >= 1) on tiny non-eye/non-helmet parts.
 *   2. -1-bin front phase-noise trim on wide close-up eyes (>= 20w or >= 16h) & compact sub-boxes.
 *   3. Wide wingspan/flock AnimalHead (w >= 2*h && w >= 48) row-stratified closer-flock isolation via AnimalEntire. */
static __attribute__((noinline)) int b1_stabilize_subbox_aperture(
    const z8_pdaf_depth_grid_t *grid,
    z8_af_subject_entry_t *e0,
    const z8_af_subject_part_t *orig_head,
    uint32_t slot,
    z8_af_subject_part_t *sp,
    int32_t fw, int32_t fh, uint32_t dg, int32_t prior_bin, uint32_t vstk
) {
    if (!grid || !e0 || !sp || !b1_part_valid(sp)) return 0;
    int is_human_or_anim_eye = ((slot == 2u || slot == 3u) && !b1_is_vehicle_entry(e0, (int32_t)slot));
    int is_helmet            = b1_is_rider_helmet(e0, slot);
    const z8_af_subject_part_t *par = NULL;
    if (is_human_or_anim_eye) {
        par = b1_part_valid(&e0->face) ? &e0->face : (b1_part_valid(&e0->head) ? &e0->head : NULL);
    } else if (slot == 0u) {
        par = (orig_head && b1_part_valid(orig_head) && orig_head->w > sp->w) ? orig_head
            : (b1_part_valid(&e0->body) && e0->body.w >= sp->w ? &e0->body : NULL);
    } else {
        par = (orig_head && b1_part_valid(orig_head) && orig_head != sp && orig_head->w >= sp->w) ? orig_head
            : (b1_part_valid(&e0->body) && &e0->body != sp && e0->body.w >= sp->w ? &e0->body : NULL);
    }
    if (!par || (par->w <= sp->w && par->h <= sp->h)) return 0;

    int mod = 0;
    int is_q12 = b1_is_q12_grid(grid, fw, fh);
    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];

    /* (1) Wide flock AnimalHead (w >= 2*h && w >= 48): if upper head strip hits a -2-bin closer flock neighbor,
     *     steer onto the clean tracked-depth 2D sub-lobe inside AnimalEntire (body slot 5 or native head slot 1)! */
    const z8_af_subject_part_t *anim_ent = b1_part_valid(&e0->body) ? &e0->body
                                         : ((orig_head && b1_part_valid(orig_head)) ? orig_head
                                         : (b1_part_valid(&e0->head) ? &e0->head : NULL));
    if (slot == 0u && b1_is_animal_entry(e0, 0) && sp->w >= sp->h * 2 && sp->w >= 48 &&
        prior_bin >= 2 && vstk >= 3u && anim_ent != NULL) {
        uint8_t sc0 = 0u, sc1 = 0u, sr0 = 0u, sr1 = 0u;
        b1_span_cells(sp->cx, sp->w, grid->origin_x, grid->cell_w, fw, 37, is_q12, &sc0, &sc1);
        b1_span_cells(sp->cy, sp->h, grid->origin_y, grid->cell_h, fh, 25, is_q12, &sr0, &sr1);
        uint32_t sv = 0u, s_nearer = 0u;
        for (uint32_t r = sr0; r <= sr1; ++r) {
            uint32_t base = r * 37u;
            for (uint32_t c = sc0; c <= sc1; ++c) {
                uint32_t i = base + c;
                if (!invf[i] && dbin[i] < 30u) {
                    sv++;
                    if ((int32_t)dbin[i] <= prior_bin - 2) s_nearer++;
                }
            }
        }
        if (sv >= 4u && s_nearer * 100u >= 20u * sv) {
            uint8_t bc0 = 0u, bc1 = 0u, br0 = 0u, br1 = 0u;
            b1_span_cells(anim_ent->cx, anim_ent->w, grid->origin_x, grid->cell_w, fw, 37, is_q12, &bc0, &bc1);
            b1_span_cells(anim_ent->cy, anim_ent->h, grid->origin_y, grid->cell_h, fh, 25, is_q12, &br0, &br1);
            uint8_t lc0 = 0u, lc1 = 0u, lr0 = 0u, lr1 = 0u, los = 0u;
            if (b1_find_clean_2d_lobe(grid, bc0, bc1, br0, br1,
                                      prior_bin, prior_bin + 1, prior_bin - 2, prior_bin + 3,
                                      3u, 0u, &lc0, &lc1, &lr0, &lr1, &los)) {
                z8_af_subject_part_t ev;
                b1_copy_words(&ev, anim_ent, 4u);
                z8_b1_depth_stats_t tds;
                b1_zero_words(&tds, (uint32_t)(sizeof(tds) / 4u));
                tds.fg_col0 = lc0; tds.fg_col1 = lc1;
                tds.fg_row0 = lr0; tds.fg_row1 = lr1;
                if (b1_apply_fg_box(grid, &tds, fw, fh, 12, los, &ev)) {
                    sp->cx = ev.cx; sp->cy = ev.cy;
                    sp->w  = ev.w;  sp->h  = ev.h;
                    return 1;
                }
            }
        }
    }

    /* (2) Multi-cell PDAF support floor (>= 24x20 -> >= 6 cells) for tiny non-eye, non-helmet sub-parts */
    if (!is_human_or_anim_eye && !is_helmet && (sp->w < 24 || sp->h < 20)) {
        z8_b1_depth_stats_t pds;
        uint16_t ptwig = 0u;
        if (b1_analyze_box_ex(grid, par, dg, prior_bin, 0u, &pds, &ptwig, NULL) &&
            pds.valid_cnt >= 3u && ptwig == 0u &&
            (uint32_t)pds.far_cnt * 100u < 38u * (uint32_t)pds.valid_cnt) {
            int32_t tw = (par->w < 24) ? par->w : 24;
            int32_t th = (par->h < 20) ? par->h : 20;
            int16_t nw = (sp->w < tw) ? (int16_t)tw : sp->w;
            int16_t nh = (sp->h < th) ? (int16_t)th : sp->h;
            if (nw > sp->w || nh > sp->h) {
                int32_t px0 = (int32_t)par->cx - (par->w >> 1), px1 = px0 + par->w;
                int32_t py0 = (int32_t)par->cy - (par->h >> 1), py1 = py0 + par->h;
                int32_t xlo = px0 + (nw >> 1), xhi = px1 - ((nw + 1) >> 1);
                int32_t ylo = py0 + (nh >> 1), yhi = py1 - ((nh + 1) >> 1);
                if (xhi < xlo) xhi = xlo;
                if (yhi < ylo) yhi = ylo;
                int32_t old_cx = (int32_t)sp->cx, old_cy = (int32_t)sp->cy;
                int32_t dx_lim = ((int32_t)nw - (int32_t)sp->w + 1) >> 1;
                int32_t dy_lim = ((int32_t)nh - (int32_t)sp->h + 1) >> 1;
                int32_t ncx = b1_clamp32(old_cx, xlo, xhi);
                int32_t ncy = b1_clamp32(old_cy, ylo, yhi);
                ncx = b1_clamp32(ncx, old_cx - dx_lim, old_cx + dx_lim);
                ncy = b1_clamp32(ncy, old_cy - dy_lim, old_cy + dy_lim);
                sp->cx = (int16_t)b1_clamp32(ncx, nw >> 1, fw - ((nw + 1) >> 1));
                sp->cy = (int16_t)b1_clamp32(ncy, nh >> 1, fh - ((nh + 1) >> 1));
                sp->w  = nw;
                sp->h  = nh;
                mod = 1;
            }
        }
    }

    /* (3) -1-bin front phase-noise trim when parent confirms flat subject mode (0 bench_v2 eyes have w>=20||h>=16!) */
    int check_front_noise = is_human_or_anim_eye ? (sp->w >= 20 || sp->h >= 16)
                                                 : (!is_helmet && sp->w <= 28 && sp->h <= 34);
    if (check_front_noise) {
        uint8_t pc0 = 0u, pc1 = 0u, pr0 = 0u, pr1 = 0u;
        b1_span_cells(par->cx, par->w, grid->origin_x, grid->cell_w, fw, 37, is_q12, &pc0, &pc1);
        b1_span_cells(par->cy, par->h, grid->origin_y, grid->cell_h, fh, 25, is_q12, &pr0, &pr1);
        _Alignas(4) uint16_t phist[32];
        b1_zero_words(phist, 16u);
        uint32_t pval = 0u;
        for (uint32_t r = pr0; r <= pr1; ++r) {
            uint32_t base = r * 37u;
            for (uint32_t c = pc0; c <= pc1; ++c) {
                uint32_t i = base + c;
                if (!invf[i] && dbin[i] < 30u) { phist[dbin[i]]++; pval++; }
            }
        }
        int32_t b_mode = -1;
        uint16_t b_cnt = 0u;
        for (int32_t b = 1; b < 29; ++b) {
            if (phist[b] > b_cnt) { b_cnt = phist[b]; b_mode = b; }
        }
        if (pval >= 6u && b_mode >= 1 && b_cnt * 2u >= pval &&
            (uint32_t)b_cnt * 2u >= (uint32_t)phist[b_mode - 1] * 3u &&
            (b_mode < 2 || phist[b_mode - 2] <= 1u) &&
            (prior_bin < 0 || b1_abs32(b_mode - prior_bin) <= 1)) {
            uint8_t sc0 = 0u, sc1 = 0u, sr0 = 0u, sr1 = 0u;
            b1_span_cells(sp->cx, sp->w, grid->origin_x, grid->cell_w, fw, 37, is_q12, &sc0, &sc1);
            b1_span_cells(sp->cy, sp->h, grid->origin_y, grid->cell_h, fh, 25, is_q12, &sr0, &sr1);
            uint32_t sval = 0u, s_m1 = 0u;
            for (uint32_t r = sr0; r <= sr1; ++r) {
                uint32_t base = r * 37u;
                for (uint32_t c = sc0; c <= sc1; ++c) {
                    uint32_t i = base + c;
                    if (!invf[i] && dbin[i] < 30u) {
                        sval++;
                        if ((int32_t)dbin[i] <= b_mode - 1) s_m1++;
                    }
                }
            }
            if (sval >= 3u && s_m1 > 0u && s_m1 * 100u >= 19u * sval) {
                uint8_t lc0 = 0u, lc1 = 0u, lr0 = 0u, lr1 = 0u, los = 0u;
                if (b1_find_clean_2d_lobe(grid, sc0, sc1, sr0, sr1,
                                          b_mode, b_mode + 1, b_mode - 1, b_mode + 3,
                                          2u, 0u, &lc0, &lc1, &lr0, &lr1, &los)) {
                    z8_b1_depth_stats_t tds;
                    b1_zero_words(&tds, (uint32_t)(sizeof(tds) / 4u));
                    tds.fg_col0 = lc0; tds.fg_col1 = lc1;
                    tds.fg_row0 = lr0; tds.fg_row1 = lr1;
                    int32_t fn_min = (e0->group_id == 30) ? 12 : 8;
                    if (b1_apply_fg_box(grid, &tds, fw, fh, fn_min, los, sp)) mod = 1;
                }
            }
        }
    }
    return mod;
}

/* Sample foreground, nearer-obstacle, and far-background cell counts inside the core of a candidate ROI */
B1_R118_FS_SECTION static void b1_core_depth_cells(
    const z8_pdaf_depth_grid_t *grid, int32_t cx, int32_t cy, int32_t w, int32_t h,
    int32_t fw, int32_t fh, int32_t prior_bin,
    uint32_t *out_fg, uint32_t *out_near_obs, uint32_t *out_far_bg
) {
    *out_fg = 0u;
    *out_near_obs = 0u;
    *out_far_bg = 0u;
    if (!grid || prior_bin < 0 || prior_bin >= 30 || fw <= 0 || fh <= 0) {
        *out_fg = 1u;
        return;
    }
    int32_t cw = b1_clamp32(w >> 1, 12, 22);
    int32_t ch = b1_clamp32(h >> 1, 12, 22);
    int32_t ccx = b1_clamp32(cx, cw >> 1, fw - (cw >> 1));
    int32_t ccy = b1_clamp32(cy, ch >> 1, fh - (ch >> 1));
    int is_q12 = b1_is_q12_grid(grid, fw, fh);
    uint8_t c0 = 0u, c1 = 0u, r0 = 0u, r1 = 0u;
    b1_span_cells(ccx, cw, grid->origin_x, grid->cell_w, fw, 37, is_q12, &c0, &c1);
    b1_span_cells(ccy, ch, grid->origin_y, grid->cell_h, fh, 25, is_q12, &r0, &r1);
    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];
    uint32_t fg = 0u, nobs = 0u, fbg = 0u;
    for (uint32_t r = r0; r <= r1; ++r) {
        uint32_t base = r * 37u;
        for (uint32_t c = c0; c <= c1; ++c) {
            uint32_t i = base + c;
            uint8_t b = dbin[i];
            if (invf[i] || b >= 30u) continue;
            int32_t diff = (int32_t)b - prior_bin;
            if (diff >= -2 && diff <= 3) fg++;
            else if (diff < -2) nobs++;
            else fbg++;
        }
    }
    *out_fg = fg;
    *out_near_obs = nobs;
    *out_far_bg = fbg;
}

/* Pole-aware 37x25 PDAF optical lead clamp & reversal recoil */
static int b1_lead_pos_ok(
    const z8_pdaf_depth_grid_t *grid, const z8_af_subject_part_t *ep,
    int32_t sx, int32_t sy, int32_t fw, int32_t fh, int32_t prior_bin,
    int small_box, uint32_t *out_fg, uint32_t *out_fbg
) {
    uint32_t fg = 0u, nobs = 0u, fbg = 0u;
    b1_core_depth_cells(grid, sx, sy, ep->w, ep->h, fw, fh, prior_bin, &fg, &nobs, &fbg);
    if (out_fg)  *out_fg  = fg;
    if (out_fbg) *out_fbg = fbg;
    if (small_box) {
        uint32_t ev = 0u, es = 0u, eo = 0u, ebg = 0u;
        b1_probe_exact_roi(grid, sx, sy, ep->w, ep->h, fw, fh, prior_bin, &ev, &es, &eo, &ebg);
        if (ev > 0u && es == 0u && ebg > 0u) return -1;
    }
    return ((fg > 0u && fg >= fbg) || (nobs > 0u && fbg == 0u)) ? 1 : 0;
}

B1_R118_CORE_SECTION static int b1_clamp_lead_pdaf(
    const z8_pdaf_depth_grid_t *grid, const z8_af_subject_part_t *ep,
    int32_t fw, int32_t fh, int32_t prior_bin, int allow_recoil,
    int32_t *io_lx, int32_t *io_ly
) {
    int32_t lx = *io_lx, ly = *io_ly;
    if ((!lx && !ly) || !grid || prior_bin < 0 || prior_bin >= 30) return 1;
    int small_box = (ep->w < 12 || ep->h < 12);

    if (b1_lead_pos_ok(grid, ep, (int32_t)ep->cx + lx, (int32_t)ep->cy + ly,
                       fw, fh, prior_bin, small_box, NULL, NULL) == 1) {
        return 1;
    }

    int32_t best_num = 0;
    uint32_t best_fg = 0u, fg0 = 0u, fbg0 = 0u;
    for (int32_t num = 3; num >= 0; --num) {
        int32_t slx = (lx * num) / 4;
        int32_t sly = (ly * num) / 4;
        uint32_t fgs = 0u, fbgs = 0u;
        int ok = b1_lead_pos_ok(grid, ep, (int32_t)ep->cx + slx, (int32_t)ep->cy + sly,
                                fw, fh, prior_bin, small_box, &fgs, &fbgs);
        if (num == 0) { fg0 = fgs; fbg0 = fbgs; }
        if (ok == 1) {
            *io_lx = slx;
            *io_ly = sly;
            return (num > 0) ? 1 : 0;
        }
        if (ok == 0 && fgs > best_fg) {
            best_fg  = fgs;
            best_num = num;
        }
    }

    if (allow_recoil && fg0 == 0u && fbg0 >= 2u && (b1_abs32(lx) >= 8 || b1_abs32(ly) >= 8)) {
        int32_t rlx = -(lx >> 1);
        int32_t rly = -(ly >> 1);
        uint32_t fgr = 0u, nobsr = 0u, fbgr = 0u;
        b1_core_depth_cells(grid, (int32_t)ep->cx + rlx, (int32_t)ep->cy + rly,
                            ep->w, ep->h, fw, fh, prior_bin, &fgr, &nobsr, &fbgr);
        if (fgr >= 2u && fbgr == 0u) {
            *io_lx = rlx;
            *io_ly = rly;
            return 1;
        }
    }

    *io_lx = (lx * best_num) / 4;
    *io_ly = (ly * best_num) / 4;
    return (best_num > 0) ? 1 : 0;
}

/* Critically-Damped Q4 Zero-Lag Alpha-Beta Sawtooth Filter (placed in .v71r7_lut_core.text.r118) */
B1_R118_CORE_SECTION static void b1_pdaf_ab_step(
    Z8AfB1State *st, int32_t mx_q4, int32_t my_q4, int32_t *out_fx, int32_t *out_fy, int32_t *out_vx, int32_t *out_vy
) {
    int32_t fx = mx_q4, fy = my_q4, vx = 0, vy = 0;
    if ((st->reserved[4] & (1u << 25)) != 0u) {
        int32_t pfx = (int32_t)(int16_t)(st->reserved[3] & 0xFFFFu);
        int32_t pfy = (int32_t)(int16_t)(st->reserved[3] >> 16);
        int32_t pvx = (int32_t)(int16_t)(st->reserved[5] & 0xFFFFu);
        int32_t pvy = (int32_t)(int16_t)(st->reserved[5] >> 16);
        if (b1_abs32(mx_q4 - pfx) <= 720 && b1_abs32(my_q4 - pfy) <= 720) {
            int32_t pred_x = pfx + pvx;
            int32_t pred_y = pfy + pvy;
            int32_t rx = mx_q4 - pred_x;
            int32_t ry = my_q4 - pred_y;
            int32_t ar = (b1_abs32(rx) >= b1_abs32(ry)) ? b1_abs32(rx) : b1_abs32(ry);
            if (ar <= 48) {
                /* Smooth 10-px PDAF grid sawtooth while tracking continuous accelerations with 0 lag */
                fx = pred_x + b1_div_round(rx * 3, 8);
                fy = pred_y + b1_div_round(ry * 3, 8);
                vx = b1_clamp32(pvx + b1_div_round(rx, 4), -480, 480);
                vy = b1_clamp32(pvy + b1_div_round(ry, 4), -480, 480);
            } else if (ar <= 96) {
                fx = pred_x + b1_div_round(rx * 5, 8);
                fy = pred_y + b1_div_round(ry * 5, 8);
                vx = b1_clamp32(pvx + b1_div_round(rx, 2), -480, 480);
                vy = b1_clamp32(pvy + b1_div_round(ry, 2), -480, 480);
            } else {
                fx = mx_q4;
                fy = my_q4;
                vx = b1_clamp32(mx_q4 - pfx, -480, 480);
                vy = b1_clamp32(my_q4 - pfy, -480, 480);
            }
        }
    }
    *out_fx = fx; *out_fy = fy; *out_vx = vx; *out_vy = vy;
}

/* Zero-Latency 37x25 PDAF 3D Foreground-Silhouette Translation Tracker (placed in .hil_ctrl.r117):
 *   Sensor-rate 37x25 PDAF depth grid has 0-frame latency vs CV's 1.4..2.2f NPU pipeline lag.
 *   Uses O(1) closed-form overlap-subtracted CV center (0 inner loops!), 4-neighbor invalid-hole
 *   inpainting, AND a strict Real-3D Rigid-Translation Edge Guard so stationary human necks/shoulders
 *   or adjacent props NEVER bias the eye ROI off the face/eye! */
B1_R117_AUX_SECTION static int b1_pdaf_zero_lag_refine(
    Z8AfB1State *st,
    const z8_pdaf_depth_grid_t *grid,
    const z8_subject_db_t *db,
    const z8_af_subject_entry_t *e0,
    const z8_af_subject_part_t *orig_head,
    const z8_af_subject_part_t *sp,
    int32_t raw_cx, int32_t raw_cy,
    int32_t fw, int32_t fh, int32_t prior_bin,
    int active_motion,
    int32_t *io_lx, int32_t *io_ly
) {
    int is_veh_helm = (e0 && b1_is_vehicle_entry(e0, 5) && sp == &e0->body && orig_head && b1_part_valid(orig_head));
    if (!st || !grid || !e0 || !sp || prior_bin < 1 || prior_bin > 22 ||
        b1_is_unknown_entry(e0, -1) || (b1_is_vehicle_entry(e0, -1) && !is_veh_helm)) {
        return 0;
    }

    int static_off_subj = 0;
    if (!active_motion) {
        uint32_t rv = 0u, rs = 0u, ro = 0u, rbg = 0u;
        b1_probe_exact_roi(grid, raw_cx, raw_cy, sp->w, sp->h, fw, fh, prior_bin, &rv, &rs, &ro, &rbg);
        static_off_subj = (rv > 0u && rs == 0u && rbg >= 1u);
    }

    const z8_af_subject_part_t *c0p = is_veh_helm ? orig_head
        : (b1_part_valid(&e0->face) ? &e0->face
        : ((orig_head && b1_part_valid(orig_head)) ? orig_head : sp));
    const z8_af_subject_part_t *c1p = (!is_veh_helm && b1_part_valid(&e0->body) && &e0->body != c0p) ? &e0->body : NULL;
    if (!c0p || c0p->w < 16 || c0p->h < 16) return 0;
    if (b1_is_people_entry(e0, -1)) {
        if (b1_has_overlapping_other_subj(db, e0->group_id, c0p)) return 0;
        if (c1p && b1_has_overlapping_other_subj(db, e0->group_id, c1p)) return 0;
    }

    int32_t c0x = (c0p == sp) ? raw_cx : (int32_t)c0p->cx;
    int32_t c0y = (c0p == sp) ? raw_cy : (int32_t)c0p->cy;
    int32_t rx0 = b1_clamp32((c0p->w * 45) / 100, 6, 120);
    int32_t ry0 = b1_clamp32((c0p->h * 45) / 100, 6, 100);
    int32_t ux0 = c0x - rx0, ux1 = c0x + rx0;
    int32_t uy0 = c0y - ry0, uy1 = c0y + ry0;

    /* O(1) closed-form CV silhouette centroid + expected 37x25 cell count */
    int32_t cv_cx_q4 = c0x * 16, cv_cy_q4 = c0y * 16;
    uint32_t cv_cnt = (uint32_t)b1_clamp32((rx0 * ry0 * 3) / 100, 4, 200);
    if (c1p) {
        int32_t c1x = (c1p == sp) ? raw_cx : (int32_t)c1p->cx;
        int32_t c1y = (c1p == sp) ? raw_cy : (int32_t)c1p->cy;
        int32_t rx1 = b1_clamp32((c1p->w * 45) / 100, 6, 140);
        int32_t ry1 = b1_clamp32((c1p->h * 45) / 100, 6, 120);
        if (c1x - rx1 < ux0) ux0 = c1x - rx1;
        if (c1x + rx1 > ux1) ux1 = c1x + rx1;
        if (c1y - ry1 < uy0) uy0 = c1y - ry1;
        if (c1y + ry1 > uy1) uy1 = c1y + ry1;
        int32_t a0 = rx0 * ry0, a1 = rx1 * ry1;
        int32_t ox0 = (c0x - rx0 > c1x - rx1) ? (c0x - rx0) : (c1x - rx1);
        int32_t ox1 = (c0x + rx0 < c1x + rx1) ? (c0x + rx0) : (c1x + rx1);
        int32_t oy0 = (c0y - ry0 > c1y - ry1) ? (c0y - ry0) : (c1y - ry1);
        int32_t oy1 = (c0y + ry0 < c1y + ry1) ? (c0y + ry0) : (c1y + ry1);
        int32_t aov = (ox1 > ox0 && oy1 > oy0) ? (((ox1 - ox0) * (oy1 - oy0)) / 5) : 0;
        int32_t atot = a0 + a1 - aov;
        if (atot < a0) atot = a0;
        if (atot < a1) atot = a1;
        int32_t ocx = (ox0 + ox1) >> 1, ocy = (oy0 + oy1) >> 1;
        cv_cx_q4 = b1_div_round((a0 * c0x + a1 * c1x - aov * ocx) * 16, atot);
        cv_cy_q4 = b1_div_round((a0 * c0y + a1 * c1y - aov * ocy) * 16, atot);
        cv_cnt   = (uint32_t)b1_clamp32((atot * 3) / 100, 5, 240);
    }

    int32_t uw = ux1 - ux0, uh = uy1 - uy0;
    if (uw < 12 || uh < 12 || uw > 180 || uh > 150) return 0;

    int is_q12 = b1_is_q12_grid(grid, fw, fh);
    int32_t cv_cx = (cv_cx_q4 + 8) >> 4;
    int32_t cv_cy = (cv_cy_q4 + 8) >> 4;

    uint8_t sc0 = 0u, sc1 = 0u, sr0 = 0u, sr1 = 0u;
    b1_span_cells(cv_cx, uw + 88, grid->origin_x, grid->cell_w, fw, 37, is_q12, &sc0, &sc1);
    b1_span_cells(cv_cy, uh + 76, grid->origin_y, grid->cell_h, fh, 25, is_q12, &sr0, &sr1);
    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];

    int q12_lin = (is_q12 && grid->cell_w > 0 && grid->cell_h > 0);
    int32_t step_x_px = q12_lin ? (((int32_t)grid->cell_w * fw + 2048) >> 12) : (fw / 37);
    int32_t step_y_px = q12_lin ? (((int32_t)grid->cell_h * fh + 2048) >> 12) : (fh / 25);

    /* Pass 1: Scan local 3D search window for isolated prior_bin foreground */
    int32_t p1_sx = 0, p1_sy = 0;
    uint32_t fg_cnt = 0u, obs_cnt = 0u, bg_cnt = 0u, bdr_fg = 0u, bdr_bg = 0u;
    for (uint32_t r = sr0; r <= sr1; ++r) {
        uint32_t base = r * 37u;
        int on_rb = (r == sr0 || r == sr1);
        int32_t gy = q12_lin ? ((((int32_t)grid->origin_y + (int32_t)r * (int32_t)grid->cell_h) * fh + 2048) >> 12) : 0;
        for (uint32_t c = sc0; c <= sc1; ++c) {
            uint32_t i = base + c;
            uint8_t b = dbin[i];
            if (invf[i] || b >= 30u) continue;
            int on_bdr = (on_rb || c == sc0 || c == sc1);
            int32_t diff = (int32_t)b - prior_bin;
            if (diff >= -2 && diff <= 2) {
                int32_t gx = q12_lin ? ((((int32_t)grid->origin_x + (int32_t)c * (int32_t)grid->cell_w) * fw + 2048) >> 12) : 0;
                if (!q12_lin) b1_cell_center_px(grid, r, c, fw, fh, is_q12, &gx, &gy);
                p1_sx += gx; p1_sy += gy;
                fg_cnt++;
                if (on_bdr) bdr_fg++;
            } else if (diff <= -3) {
                obs_cnt++;
            } else if (diff >= 3) {
                bg_cnt++;
                if (on_bdr) bdr_bg++;
            }
        }
    }
    if (fg_cnt < 5u || bg_cnt < 10u) return 0;
    if (is_veh_helm ? (obs_cnt > 0u) : (obs_cnt > 1u && obs_cnt * 16u >= fg_cnt)) return 0;
    if (bdr_fg * 3u > (bdr_fg + bdr_bg)) return 0;
    if (fg_cnt * 100u < cv_cnt * 45u || fg_cnt * 100u > cv_cnt * 195u) return 0;

    int32_t p1_cx = b1_div_round(p1_sx, (int32_t)fg_cnt);
    int32_t p1_cy = b1_div_round(p1_sy, (int32_t)fg_cnt);

    /* Pass 2: Outlier-rejected tight Q4 centroid + 4-neighbor cardinal hole-inpainting */
    int32_t hx = (uw >> 1) + 14;
    int32_t hy = (uh >> 1) + 14;
    int32_t p2_sx_q4 = 0, p2_sy_q4 = 0;
    uint32_t p2_cnt = 0u;
    uint32_t lc0 = 36u, lc1 = 0u, lr0 = 24u, lr1 = 0u;
    for (uint32_t r = sr0; r <= sr1; ++r) {
        uint32_t base = r * 37u;
        int32_t gyq4 = q12_lin ? ((((int32_t)grid->origin_y + (int32_t)r * (int32_t)grid->cell_h) * fh + 128) >> 8) : 0;
        for (uint32_t c = sc0; c <= sc1; ++c) {
            uint32_t i = base + c;
            uint8_t b = dbin[i];
            int is_fg = 0;
            if (!invf[i] && b < 30u) {
                is_fg = (b1_abs32((int32_t)b - prior_bin) <= 2);
            } else if (invf[i]) {
                uint32_t nfg = 0u;
                if (c > sc0 && !invf[i - 1u]  && dbin[i - 1u]  < 30u && b1_abs32((int32_t)dbin[i - 1u]  - prior_bin) <= 2) nfg++;
                if (c < sc1 && !invf[i + 1u]  && dbin[i + 1u]  < 30u && b1_abs32((int32_t)dbin[i + 1u]  - prior_bin) <= 2) nfg++;
                if (r > sr0 && !invf[i - 37u] && dbin[i - 37u] < 30u && b1_abs32((int32_t)dbin[i - 37u] - prior_bin) <= 2) nfg++;
                if (r < sr1 && !invf[i + 37u] && dbin[i + 37u] < 30u && b1_abs32((int32_t)dbin[i + 37u] - prior_bin) <= 2) nfg++;
                if (nfg >= 2u) is_fg = 1;
            }
            if (!is_fg) continue;
            int32_t gxq4 = q12_lin ? ((((int32_t)grid->origin_x + (int32_t)c * (int32_t)grid->cell_w) * fw + 128) >> 8) : 0;
            if (!q12_lin) {
                int32_t gx0 = 0, gy0 = 0;
                b1_cell_center_px(grid, r, c, fw, fh, is_q12, &gx0, &gy0);
                gxq4 = gx0 * 16; gyq4 = gy0 * 16;
            }
            int32_t gx = (gxq4 + 8) >> 4, gy = (gyq4 + 8) >> 4;
            if (b1_abs32(gx - p1_cx) <= hx && b1_abs32(gy - p1_cy) <= hy) {
                p2_sx_q4 += gxq4; p2_sy_q4 += gyq4;
                p2_cnt++;
                if (c < lc0) lc0 = c;
                if (c > lc1) lc1 = c;
                if (r < lr0) lr0 = r;
                if (r > lr1) lr1 = r;
            }
        }
    }
    if (p2_cnt < 5u || p2_cnt * 100u < cv_cnt * 45u || p2_cnt * 100u > cv_cnt * 195u) return 0;

    int32_t live_cx_q4 = b1_div_round(p2_sx_q4, (int32_t)p2_cnt);
    int32_t live_cy_q4 = b1_div_round(p2_sy_q4, (int32_t)p2_cnt);
    int use_x = (lc0 > 0u && lc1 < 36u);
    int use_y = (lr0 > 0u && lr1 < 24u);

    int32_t max_lx = is_veh_helm ? 18 : 44;
    int32_t max_ly = is_veh_helm ? 14 : 36;
    int32_t klx = *io_lx, kly = *io_ly;
    int32_t pd_lx = use_x ? b1_clamp32(b1_div_round(live_cx_q4 - cv_cx_q4, 16), -max_lx, max_lx) : klx;
    int32_t pd_ly = use_y ? b1_clamp32(b1_div_round(live_cy_q4 - cv_cy_q4, 16), -max_ly, max_ly) : kly;

    /* Real-3D Rigid-Translation Edge Guard:
     * Reject asymmetric single-edge blob inflation (e.g., stationary neck/shoulders under a face
     * with no e0->body, or an adjacent arm/chair at similar depth) while allowing true rigid shifts! */
    int32_t bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    b1_cell_center_px(grid, lr0, lc0, fw, fh, is_q12, &bx0, &by0);
    b1_cell_center_px(grid, lr1, lc1, fw, fh, is_q12, &bx1, &by1);
    bx0 -= (step_x_px >> 1); bx1 += (step_x_px >> 1);
    by0 -= (step_y_px >> 1); by1 += (step_y_px >> 1);
    int32_t bw = bx1 - bx0, bh = by1 - by0;
    if (use_x && bw > uw + 8 &&
        ((pd_lx > 2 && (bx0 - ux0) <= 3) || (pd_lx < -2 && (bx1 - ux1) >= -3))) {
        use_x = 0;
        pd_lx = klx;
    }
    if (use_y && bh > uh + 8 &&
        ((pd_ly > 2 && (by0 - uy0) <= 3) || (pd_ly < -2 && (by1 - uy1) >= -3))) {
        use_y = 0;
        pd_ly = kly;
    }
    if (!use_x && !use_y) return 0;

    /* On static camera with no kinematic motion yet, require either ROI already off-subject OR
     * strict BOTH-EDGE rigid translation (rmin=5/edge>=3 for nimble animals; rmin=8/edge>=5 for static people
     * so stationary portraits incur 0.000 px perturbation while sudden pet darts & bounces lock on frame 1!). */
    if (!active_motion && !static_off_subj) {
        int is_anim_z = b1_is_animal_entry(e0, -1);
        int32_t rmin = is_anim_z ? 5 : 8;
        int32_t emin = is_anim_z ? 3 : 5;
        int rigid_x = (use_x && bw <= uw + 6 && b1_abs32(pd_lx) >= rmin &&
                       ((pd_lx > 0 && (bx0 - ux0) >= emin && (bx1 - ux1) >= emin) ||
                        (pd_lx < 0 && (bx0 - ux0) <= -emin && (bx1 - ux1) <= -emin)));
        int rigid_y = (use_y && bh <= uh + 6 && b1_abs32(pd_ly) >= rmin &&
                       ((pd_ly > 0 && (by0 - uy0) >= emin && (by1 - uy1) >= emin) ||
                        (pd_ly < 0 && (by0 - uy0) <= -emin && (by1 - uy1) <= -emin)));
        if (!rigid_x && !rigid_y) return 0;
    }

    /* On static camera with no kinematic lead yet, require genuine pipeline lag so still/breathing
     * portraits never absorb 1-3 px PDAF grid quantization jitter! */
    if (active_motion != 1 && klx == 0 && kly == 0) {
        int32_t min_d = (active_motion == 0) ? 5 : 4;
        if (b1_abs32(pd_lx) < min_d && b1_abs32(pd_ly) < min_d) return 0;
    }

    int32_t max_lx_q4 = max_lx * 16;
    int32_t max_ly_q4 = max_ly * 16;
    int32_t mx_q4 = use_x ? ((raw_cx * 16) + b1_clamp32(live_cx_q4 - cv_cx_q4, -max_lx_q4, max_lx_q4)) : ((raw_cx + klx) * 16);
    int32_t my_q4 = use_y ? ((raw_cy * 16) + b1_clamp32(live_cy_q4 - cv_cy_q4, -max_ly_q4, max_ly_q4)) : ((raw_cy + kly) * 16);
    int32_t fx_q4 = 0, fy_q4 = 0, vx_q4 = 0, vy_q4 = 0;
    b1_pdaf_ab_step(st, mx_q4, my_q4, &fx_q4, &fy_q4, &vx_q4, &vy_q4);

    int32_t out_lx = use_x ? b1_clamp32(b1_div_round(fx_q4 - (raw_cx * 16), 16), -max_lx, max_lx) : klx;
    int32_t out_ly = use_y ? b1_clamp32(b1_div_round(fy_q4 - (raw_cy * 16), 16), -max_ly, max_ly) : kly;

    uint32_t tv = 0u, ts = 0u, to = 0u, tbg = 0u;
    b1_probe_exact_roi(grid, raw_cx + out_lx, raw_cy + out_ly, sp->w, sp->h, fw, fh, prior_bin, &tv, &ts, &to, &tbg);
    if (to > 0u || (tv > 0u && ts == 0u && tbg > 0u)) {
        b1_probe_exact_roi(grid, raw_cx + pd_lx, raw_cy + pd_ly, sp->w, sp->h, fw, fh, prior_bin, &tv, &ts, &to, &tbg);
        if (to > 0u || (tv > 0u && ts == 0u && tbg > 0u)) return 0;
        out_lx = pd_lx;
        out_ly = pd_ly;
        fx_q4  = (raw_cx + pd_lx) * 16;
        fy_q4  = (raw_cy + pd_ly) * 16;
        vx_q4  = 0;
        vy_q4  = 0;
    }

    fx_q4 = b1_clamp32(fx_q4, -32000, 32000);
    fy_q4 = b1_clamp32(fy_q4, -32000, 32000);
    st->reserved[3] = ((uint32_t)(uint16_t)fx_q4) | (((uint32_t)(uint16_t)fy_q4) << 16);
    st->reserved[5] = ((uint32_t)(uint16_t)vx_q4) | (((uint32_t)(uint16_t)vy_q4) << 16);
    st->reserved[4] = (st->reserved[4] & ~1u) | (1u << 25);

    *io_lx = out_lx;
    *io_ly = out_ly;
    return 1;
}

/* Sample nearest supported foreground bin (< 25) inside led ROI core for isolated lead_fg_bin */
static uint32_t b1_sample_lead_fg_bin(
    const z8_pdaf_depth_grid_t *grid, const z8_af_subject_part_t *ep, int32_t fw, int32_t fh
) {
    if (!grid || !ep || fw <= 0 || fh <= 0) return 0xFFu;
    int32_t cw = b1_clamp32(ep->w, 12, 24);
    int32_t ch = b1_clamp32(ep->h, 12, 24);
    int32_t ccx = b1_clamp32(ep->cx, cw >> 1, fw - (cw >> 1));
    int32_t ccy = b1_clamp32(ep->cy, ch >> 1, fh - (ch >> 1));
    int is_q12 = b1_is_q12_grid(grid, fw, fh);
    uint8_t c0 = 0u, c1 = 0u, r0 = 0u, r1 = 0u;
    b1_span_cells(ccx, cw, grid->origin_x, grid->cell_w, fw, 37, is_q12, &c0, &c1);
    b1_span_cells(ccy, ch, grid->origin_y, grid->cell_h, fh, 25, is_q12, &r0, &r1);
    _Alignas(4) uint16_t hist[32];
    b1_zero_words(hist, 16u);
    const uint8_t *dbin = &grid->depth_bin[0][0];
    const uint8_t *invf = &grid->invalid_flag[0][0];
    uint32_t valid = 0u;
    for (uint32_t r = r0; r <= r1; ++r) {
        uint32_t base = r * 37u;
        for (uint32_t c = c0; c <= c1; ++c) {
            uint32_t i = base + c;
            uint8_t b = dbin[i];
            if (!invf[i] && b < 30u) { hist[b]++; valid++; }
        }
    }
    if (!valid) return 0xFFu;
    uint32_t min_sup = (valid >= 4u) ? 2u : 1u;
    for (int32_t b = 0; b < 24; ++b) {
        uint32_t pr = (uint32_t)hist[b] + hist[b + 1];
        if (pr >= min_sup) return (uint32_t)b;
    }
    return 0xFFu;
}

/* Locate a newly re-emerged live Animal SubjectDb group matching cached PDAF depth after occlusion */
static int b1_find_reemerged_same_depth_group(
    const z8_subject_db_t *db, const z8_pdaf_depth_grid_t *grid,
    int32_t dead_gid, uint32_t subj_fam, int32_t ref_cx, int32_t ref_cy,
    int32_t fw, int32_t fh, int32_t prior_bin,
    int32_t *out_gid, uint32_t *out_slot, z8_af_subject_part_t *out_part, uint32_t *out_aux
) {
    if (!db || !grid || subj_fam != (uint32_t)Z8_POL_FAM_ANIMAL || prior_bin < 0 || prior_bin >= 30) return 0;
    if (b1_gid_is_live(db, dead_gid)) return 0;
    static const int8_t k_anim_cats[3][2] = {
        { Z8_CAT_ANIMAL_LEYE, 2 }, { Z8_CAT_ANIMAL_HEAD, 0 }, { Z8_CAT_ANIMAL_ENTIRE, 5 }
    };

    int32_t best_d = 165;
    int found = 0;
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) {
        const z8_subject_group_t *grp = &db->groups[i];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired || grp->group_id < 0) continue;
        for (uint32_t k = 0u; k < 3u; ++k) {
            int32_t cat = (int32_t)k_anim_cats[k][0];
            uint32_t sl = (uint32_t)k_anim_cats[k][1];
            int8_t ps = grp->part_slot[cat];
            if (ps < 0 || (uint32_t)ps >= Z8_MAX_PARTS_PER_CAT) continue;
            const z8_subject_part_t *p = &db->banks[cat].parts[(uint32_t)ps];
            if (p->state != Z8_SUBJ_STATE_ACTIVE || p->expired_flag || p->stale_flag) continue;
            if (cat == Z8_CAT_ANIMAL_LEYE && p->confidence_score > 0 && p->confidence_score < 450) continue;
            int16_t cx = (p->det_w > 0) ? p->det_cx : p->trk_cx;
            int16_t cy = (p->det_h > 0) ? p->det_cy : p->trk_cy;
            int16_t pw = (p->det_w > 0) ? p->det_w  : p->trk_w;
            int16_t ph = (p->det_h > 0) ? p->det_h  : p->trk_h;
            if (pw <= 0 || ph <= 0) continue;
            int32_t ax = b1_abs32((int32_t)cx - ref_cx), ay = b1_abs32((int32_t)cy - ref_cy);
            int32_t dist = (ax >= ay) ? (ax + (ay >> 1)) : (ay + (ax >> 1));
            if (dist > best_d) break;
            uint32_t fg = 0u, nobs = 0u, fbg = 0u;
            b1_core_depth_cells(grid, cx, cy, pw, ph, fw, fh, prior_bin, &fg, &nobs, &fbg);
            if (fg >= 1u && nobs == 0u && fg >= fbg) {
                best_d    = dist;
                *out_gid  = grp->group_id;
                *out_slot = sl;
                *out_aux  = (p->sub_species_id == 1) ? 1u : 2u;
                out_part->detect_status = 1u;
                out_part->cx   = cx;
                out_part->cy   = cy;
                out_part->w    = pw;
                out_part->h    = ph;
                out_part->conf = p->confidence_score;
                found = 1;
            }
            break;
        }
    }
    return found;
}

/* ============================================================================
 * 5. Exact Per-Slot SubjectDb Lookup & Read-Only Opt-In 'AFT1' Tracer
 * ============================================================================ */

static B1_AHD_AUX_SECTION const z8_subject_part_t *b1_find_db_part_for_slot(
    const z8_subject_db_t *db, int32_t gid, int32_t slot
) {
    if (!db || gid < 0 || slot < 0 || slot >= 6) return NULL;
    const z8_subject_group_t *grp = NULL;
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) {
        if (db->groups[i].state == Z8_SUBJ_STATE_ACTIVE && db->groups[i].group_id == gid) { grp = &db->groups[i]; break; }
    }
    if (!grp) return NULL;
    static const int8_t k_slot_cats[6][5] = {
        { Z8_CAT_FACE_IND,  Z8_CAT_ANIMAL_HEAD,   Z8_CAT_VEHICLE_MAIN, Z8_CAT_RIDER_HELMET, Z8_CAT_NONE        }, /* 0: face/head/veh/helm */
        { Z8_CAT_HEAD_IND,  Z8_CAT_BODY_IND,      Z8_CAT_ANIMAL_ENTIRE,Z8_CAT_VEHICLE_MAIN, Z8_CAT_VEHICLE_SUB }, /* 1: head/body/animE/veh */
        { Z8_CAT_LEYE_IND,  Z8_CAT_ANIMAL_LEYE,   Z8_CAT_PLANE_COCKPIT,Z8_CAT_NONE,         Z8_CAT_NONE        }, /* 2: eye_left/cockpit */
        { Z8_CAT_REYE_IND,  Z8_CAT_ANIMAL_REYE,   Z8_CAT_NONE,         Z8_CAT_NONE,         Z8_CAT_NONE        }, /* 3: eye_right */
        { Z8_CAT_UNKNOWN,   Z8_CAT_VEHICLE_SUB,   Z8_CAT_NONE,         Z8_CAT_NONE,         Z8_CAT_NONE        }, /* 4: body_alt */
        { Z8_CAT_BODY_IND,  Z8_CAT_HEAD_IND,      Z8_CAT_ANIMAL_ENTIRE,Z8_CAT_RIDER_HELMET, Z8_CAT_NONE        }  /* 5: body/head/helm */
    };
    for (uint32_t k = 0u; k < 5u; ++k) {
        int32_t c = (int32_t)k_slot_cats[slot][k];
        if (c < 0) continue;
        int8_t ps = grp->part_slot[c];
        if ((uint32_t)ps < Z8_MAX_PARTS_PER_CAT && db->banks[c].parts[(uint32_t)ps].state == Z8_SUBJ_STATE_ACTIVE) {
            return &db->banks[c].parts[(uint32_t)ps];
        }
    }
    return NULL;
}

static __attribute__((noinline)) void b1_record_aft1_frame(
    Z8AfB1State *st, const z8_af_subject_packet_t *pkt,
    const z8_af_subject_part_t *pre_p, const z8_pdaf_depth_grid_t *grid,
    uint32_t meta, uint32_t dg
) {
    uint64_t va = st->trace_buf_va;
    if (st->trace_buf_bytes < sizeof(z8_aft1_ring_t) || !b1_valid_dram_ptr(va)) return;
    z8_aft1_ring_t *r = (z8_aft1_ring_t *)(uintptr_t)va;
    if (r->hdr.magic != Z8_AFT1_MAGIC || !__atomic_load_n(&r->hdr.armed, __ATOMIC_ACQUIRE)) return;

    uint32_t cb = r->hdr.total_callbacks++;
    if (cb && pkt->frame_id == r->hdr.last_frame_id) return;
    r->hdr.last_frame_id = pkt->frame_id;
    if (r->hdr.stride > 1u && (cb % r->hdr.stride)) return;

    uint64_t now_us = b1_now_us();
    uint32_t cap = (r->hdr.max_frames - 1u < Z8_AFT1_MAX_FRAMES) ? r->hdr.max_frames : Z8_AFT1_MAX_FRAMES;
    r->hdr.state = (uint32_t)Z8_AFT1_RECORDING;
    if (!r->hdr.frames_written) r->hdr.start_ts_us = now_us;
    r->hdr.end_ts_us = now_us;
    r->hdr.cv_w = (int16_t)(dg & 0xFFFu); r->hdr.cv_h = (int16_t)((dg >> 12) & 0xFFFu);

    uint32_t slot = (r->hdr.write_idx < cap) ? r->hdr.write_idx : 0u;
    z8_aft1_frame_t *f = &r->frames[slot];
    b1_zero_words(f, (uint32_t)(sizeof(*f) / 4u));

    uint32_t rel = (uint32_t)((now_us >= r->hdr.start_ts_us) ? (now_us - r->hdr.start_ts_us) : 0ULL);
    uint8_t fslot  = (uint8_t)(meta & 0xFFu);
    uint8_t b1_flg = (uint8_t)((meta >> 16) & 0xFFu);
    uint8_t af_lck = (uint8_t)(st->last_af_in_focus != 0u);
    const z8_af_subject_part_t *post_p = (fslot < 6u) ? b1_part((z8_af_subject_entry_t *)&pkt->entries[0], fslot) : NULL;

    z8_b1_depth_stats_t pre_ds, pds;
    int have_pre = (pre_p && grid) ? b1_analyze_box_ex(grid, pre_p, dg, -1, 0u, &pre_ds, NULL, NULL) : 0;
    if (have_pre) {
        st->last_near_bin = pre_ds.near_bin; st->last_far_bin = pre_ds.far_bin;
        if (pre_ds.bimodal) b1_flg |= Z8_AFT1_FFLAG_BIMODAL_SCENE;
        b1_copy_words(&f->near_bin, &pre_ds, 10u);
    } else {
        f->near_bin = -1; f->far_bin = -1;
    }
    if (grid) {
        uint32_t dc0 = have_pre ? (uint32_t)f->grid_col0 : 16u;
        uint32_t dc1 = have_pre ? (uint32_t)f->grid_col1 : 20u;
        uint32_t dr0 = have_pre ? (uint32_t)f->grid_row0 : 10u;
        uint32_t dr1 = have_pre ? (uint32_t)f->grid_row1 : 14u;
        if (dc1 >= 37u) dc1 = 36u;
        if (dr1 >= 25u) dr1 = 24u;
        int32_t dsum = 0, dcnt = 0;
        for (uint32_t rr = dr0; rr <= dr1; ++rr) {
            for (uint32_t cc = dc0; cc <= dc1; ++cc) {
                if (!grid->invalid_flag[rr][cc] && grid->depth_bin[rr][cc] < 30u) {
                    dsum += (int32_t)grid->depth_val[rr][cc];
                    dcnt++;
                }
            }
        }
        f->reserved_u16 = (dcnt > 0) ? (uint16_t)(int16_t)(dsum / dcnt) : (uint16_t)0x8000u;
    } else {
        f->reserved_u16 = (uint16_t)0x8000u;
    }

    f->frame_id = pkt->frame_id;
    f->ts_rel_us = rel;
    f->gyro_state = b1_read_gyro_state();
    f->pkt_status_flags = pkt->status_flags;
    f->entry_count = (pkt->entry_count > 32u) ? 32u : (uint8_t)pkt->entry_count;
    f->pri_gid = pkt->entry_count ? pkt->entries[0].group_id : -1;
    f->pri_prio_inv = pkt->entry_count ? (uint8_t)pkt->entries[0].priority_inv : 0xFFu;
    f->active_part_slot = fslot;
    f->detect_status = post_p ? (uint8_t)post_p->detect_status : 8u;
    f->pos_src_mode = (uint8_t)((meta >> 8) & 0xFFu);
    f->af_in_focus = af_lck;
    f->b1_flags = b1_flg | (af_lck ? Z8_AFT1_FFLAG_AF_IN_FOCUS : 0u);
    f->manual_active = (uint8_t)((meta >> 24) & 1u);
    b1_read_af_center_fast(&f->af_roi_cx_q12, &f->af_roi_cy_q12);
    if (pre_p)  b1_copy_words(&f->pre_cx, &pre_p->cx, 2u);
    if (post_p) { b1_copy_words(&f->post_cx, &post_p->cx, 2u); f->pri_conf = post_p->conf; }
    b1_copy_words(&f->pkt_roi_x, &pkt->roi_x, 2u);
    f->bias_x_q8 = (int16_t)st->bias_x_q8;
    f->bias_y_q8 = (int16_t)st->bias_y_q8;
    f->coast_active = st->pol_coast_active;

    const z8_b1_depth_stats_t *pdp = (b1_flg & Z8_AFT1_FFLAG_SHADOW_ONLY) ? (have_pre ? &pre_ds : NULL)
        : ((post_p && grid && b1_analyze_box_ex(grid, post_p, dg, -1, 0u, &pds, NULL, NULL)) ? &pds : NULL);
    if (pdp) { f->post_near_cnt = pdp->near_cnt; f->post_far_cnt = pdp->far_cnt; }

    r->hdr.write_idx = (slot + 1u >= cap) ? 0u : (slot + 1u);
    uint32_t nw = ++r->hdr.frames_written;
    st->trace_frames_written = nw;
    b1_dmb_ishst();

    if (!r->hdr.mode && nw >= cap) {
        r->hdr.frames_crc32 = b1_crc32_update(0u, (const uint8_t *)&r->frames[0], cap * (uint32_t)sizeof(*f));
        r->hdr.crc_ready = 1u; r->hdr.state = (uint32_t)Z8_AFT1_DONE; r->hdr.armed = 0u;
        r->hdr.header_crc32 = b1_crc32_update(0u, (const uint8_t *)&r->hdr, (uint32_t)offsetof(z8_aft1_hdr_t, header_crc32));
        b1_dmb_ishst();
        __atomic_store_n(&st->trace_armed, 0u, __ATOMIC_RELEASE);
    }
}

/* ============================================================================
 * 6. Hook Site B1 (0x410EDCDC) Main Entrypoint (r111 Champion)
 * ============================================================================ */

static __attribute__((noinline)) void b1_lazy_init(Z8AfB1State *st) {
    uint32_t pe = st->enabled, pf = st->feature_mask, pg = st->flags;
    z8_af_b1_init_defaults(st);
    if (pe) st->enabled = pe;
    if (pf) st->feature_mask = pf;
    if (pg) st->flags = pg;
}

/* Unified Kinematic Feedforward Predictor + PDAF Optical Reversal Brake + Cranial Sub-Cell Clamp + Fresh DET/TRK Override.
 *   meta: [0]=is_dup, [1]=is_static, [2]=use_pred_refresh, [3]=is_people,
 *         [4]=is_prec_or_veh, [5]=is_whip_or_anim_head, [6]=suppress_lead, [7]=is_pan,
 *         [8]=slot_switched_with_ref_delta, [9]=have_par_vel_in_ref_dxy
 *   ref_dxy: packed int16_t (ref_dx | (ref_dy << 16))
 *   Uses Z8AfB1State.reserved[0..2] (disjoint from filt_x_q8, reserved[6], reserved[7]!). */
B1_LANGB_AUX_SECTION static int b1_motion_lead_step(
    Z8AfB1State *st,
    const z8_subject_db_t *db,
    const z8_af_subject_entry_t *e0,
    const z8_af_subject_part_t *orig_head,
    z8_af_subject_part_t *ep, const z8_af_subject_part_t *par_opt,
    const z8_subject_part_t *db_part, const z8_pdaf_depth_grid_t *grid,
    uint32_t fid, uint32_t meta, uint32_t ref_dxy,
    int32_t fw, int32_t fh, uint32_t subj_fam, int32_t prior_bin
) {
    int is_static_sub = (((meta & 2u) != 0u) && ((meta & 8u) != 0u) && par_opt != NULL && ep->w <= 7 && ep->h <= 7);
    int have_par_vel  = ((meta & 512u) != 0u);
    int32_t par_dx    = (int32_t)(int16_t)(ref_dxy & 0xFFFFu);
    int32_t par_dy    = (int32_t)(int16_t)(ref_dxy >> 16);
    int par_stationary = (have_par_vel && b1_abs32(par_dx) <= 2 && b1_abs32(par_dy) <= 2);
    int32_t fx0 = ep->w >> 1, fx1 = fw - (ep->w >> 1);
    int32_t fy0 = ep->h >> 1, fy1 = fh - (ep->h >> 1);
    if (fx0 < 1) fx0 = 1;
    if (fy0 < 1) fy0 = 1;
    if (fx1 < fx0) fx1 = fx0;
    if (fy1 < fy0) fy1 = fy0;

    int32_t px0 = fx0, px1 = fx1, py0 = fy0, py1 = fy1;
    if (par_opt) {
        int32_t hw = is_static_sub ? ((par_opt->w * 3) >> 3) : (par_opt->w >> 1);
        int32_t hh = is_static_sub ? ((par_opt->h * 3) >> 3) : (par_opt->h >> 1);
        px0 = (int32_t)par_opt->cx - hw; px1 = (int32_t)par_opt->cx + hw;
        py0 = (int32_t)par_opt->cy - hh; py1 = (int32_t)par_opt->cy + hh;
        if (px0 < 1) px0 = 1;
        if (py0 < 1) py0 = 1;
        if (px1 < px0) px1 = px0;
        if (py1 < py0) py1 = py0;
    }
    int mod = 0;
    int fresh_ok = 0;

    if ((meta & 4u) && db_part && !(db_part->expired_flag | db_part->stale_flag)) {
        const int16_t *fp = (db_part->det_valid && db_part->det_frame_id == fid && db_part->det_w > 0) ? &db_part->det_cx
                          : ((db_part->trk_updated && db_part->trk_frame_id == fid && db_part->trk_w > 0) ? &db_part->trk_cx : NULL);
        if (fp && fp[0] >= px0 && fp[0] <= px1 && fp[1] >= py0 && fp[1] <= py1) {
            ep->cx = fp[0]; ep->cy = fp[1]; mod = 1; fresh_ok = 1;
        }
    }
    if (((meta & 4u) && !fresh_ok) || (meta & 64u)) {
        st->reserved[2] &= 0xFFFF0000u;
        return mod;
    }

    int is_prec     = ((meta & 16u) != 0u);
    int is_dyn_head = ((meta & 32u) != 0u);
    if (!is_prec && !is_dyn_head) {
        return mod;
    }

    uint32_t lead_fbin = (st->reserved[2] >> 24) & 0xFFu;
    uint32_t vstk_l    = (st->reserved[6] >> 24) & 0xFFu;
    int32_t eff_prior  = prior_bin;
    if (lead_fbin < 24u && (eff_prior < 0 || ((subj_fam != (uint32_t)Z8_POL_FAM_VEHICLE || vstk_l < 3u || eff_prior >= 16) &&
                                              (int32_t)lead_fbin + 3 <= eff_prior))) {
        eff_prior = (int32_t)lead_fbin;
    }

    int32_t lx = 0, ly = 0;
    if (meta & 1u) {
        uint32_t r2 = st->reserved[2];
        lx = (int32_t)(int8_t)(r2 & 0xFFu);
        ly = (int32_t)(int8_t)((r2 >> 8) & 0xFFu);
    } else {
        int32_t rcx = ep->cx, rcy = ep->cy;
        uint32_t r0 = st->reserved[0], r1 = st->reserved[1], r2 = st->reserved[2];
        uint32_t inited = (r2 >> 16) & 0xFFu;
        uint32_t inited_prev = inited;
        int32_t prev_lx = (int32_t)(int8_t)(r2 & 0xFFu);
        int32_t prev_ly = (int32_t)(int8_t)((r2 >> 8) & 0xFFu);
        int32_t dx, dy;
        if ((meta & 256u) != 0u && inited >= 1u) {
            dx = par_dx;
            dy = par_dy;
        } else {
            dx = rcx - (int32_t)(int16_t)(r0 & 0xFFFFu);
            dy = rcy - (int32_t)(int16_t)(r0 >> 16);
        }
        int32_t adx = b1_abs32(dx), ady = b1_abs32(dy);

        int is_static = ((meta & 2u) != 0u);
        int is_people = ((meta & 8u) != 0u);
        int is_pan    = ((meta & 128u) != 0u);
        int is_animal = (subj_fam == (uint32_t)Z8_POL_FAM_ANIMAL);
        int static_coh_fast = 0;

        if (!inited || adx > 56 || ady > 56) {
            st->reserved[1] = 0u;
            inited = 1u;
            if ((!is_static || is_pan || is_animal) && !(is_prec && par_stationary)) {
                static_coh_fast = 1;
            }
        } else {
            int32_t pdx = (int32_t)(int8_t)(r1 & 0xFFu);
            int32_t pdy = (int32_t)(int8_t)((r1 >> 8) & 0xFFu);
            uint32_t coh_x = (r1 >> 16) & 0xFFu;
            uint32_t coh_y = (r1 >> 24) & 0xFFu;
            int rev_x = (inited_prev >= 2u && pdx != 0 && ((dx ^ pdx) < 0));
            int rev_y = (inited_prev >= 2u && pdy != 0 && ((dy ^ pdy) < 0));

            if (dx == 0 || (is_prec && par_stationary && adx >= 4)) coh_x = 0u;
            else if (pdx != 0 && ((dx ^ pdx) < 0)) coh_x = 1u;
            else if (coh_x < 250u) coh_x++;

            if (dy == 0 || (is_prec && par_stationary && ady >= 4)) coh_y = 0u;
            else if (pdy != 0 && ((dy ^ pdy) < 0)) coh_y = 1u;
            else if (coh_y < 250u) coh_y++;

            int allow_recoil = (subj_fam != (uint32_t)Z8_POL_FAM_VEHICLE);

            /* Bug 3 guard: suppress precision-slot kinematic lead when parent head/face is stationary
             * (|par_dx| <= 2 && |par_dy| <= 2), preventing stationary bird eye <-> cheek-spot jumps
             * or AF-ON gyro==1 tripod noise from flinging the eye ROI off the bird! */
            if (!(is_prec && par_stationary) && inited >= 2u && (dx * pdx + dy * pdy > 0)) {
                int32_t dz;
                if (!is_prec) {
                    dz = is_animal ? 6 : 7;
                } else if (is_people) {
                    dz = is_static ? 5 : 3;
                } else {
                    dz = is_static ? 3 : 2;
                }

                int32_t apx = b1_abs32(pdx), apy = b1_abs32(pdy);
                int32_t raw_min_x = (adx < apx) ? adx : apx;
                int32_t raw_min_y = (ady < apy) ? ady : apy;
                uint32_t req_coh = (is_people && is_static && raw_min_x < 8 && raw_min_y < 8) ? 3u : 2u;

                int ok_x = (((dx ^ pdx) >= 0) && coh_x >= req_coh && (adx * 5 > apx * 2));
                int ok_y = (((dy ^ pdy) >= 0) && coh_y >= req_coh && (ady * 5 > apy * 2));
                if (is_prec && have_par_vel) {
                    if (b1_abs32(par_dx) >= 2 && ((dx ^ par_dx) < 0)) ok_x = 0;
                    if (b1_abs32(par_dy) >= 2 && ((dy ^ par_dy) < 0)) ok_y = 0;
                }
                int32_t min_x = ok_x ? raw_min_x : 0;
                int32_t min_y = ok_y ? raw_min_y : 0;

                if (min_x >= dz || min_y >= dz) {
                    int32_t cap_x = is_static_sub ? (par_opt->w >> 2) : (is_pan ? 24 : 30);
                    int32_t cap_y = is_static_sub ? (par_opt->h >> 2) : (is_pan ? 24 : 30);
                    if (is_prec && have_par_vel) {
                        int32_t p_cap_x = b1_abs32(par_dx) * 2 + 4;
                        int32_t p_cap_y = b1_abs32(par_dy) * 2 + 4;
                        if (p_cap_x < cap_x) cap_x = p_cap_x;
                        if (p_cap_y < cap_y) cap_y = p_cap_y;
                    }
                    if (cap_x < 4) cap_x = 4;
                    if (cap_y < 4) cap_y = 4;
                    int have_pdaf_ver = (grid != NULL && eff_prior >= 0 && eff_prior < 30);
                    int32_t lead_num = !have_pdaf_ver ? 10 : (is_pan ? 11 : 13);
                    int32_t mx = 0, my = 0;
                    if (ok_x) {
                        if (adx >= apx) {
                            mx = ((adx + apx) * lead_num + 8) >> 4;
                            if (mx > adx * 2) mx = adx * 2;
                        } else {
                            mx = (adx * 5 - apx * 2 + 1) >> 1;
                        }
                        if (mx < 0) mx = 0;
                        if (mx > cap_x) mx = cap_x;
                    }
                    if (ok_y) {
                        if (ady >= apy) {
                            my = ((ady + apy) * lead_num + 8) >> 4;
                            if (my > ady * 2) my = ady * 2;
                        } else {
                            my = (ady * 5 - apy * 2 + 1) >> 1;
                        }
                        if (my < 0) my = 0;
                        if (my > cap_y) my = cap_y;
                    }
                    lx = (dx < 0) ? -mx : mx;
                    ly = (dy < 0) ? -my : my;

                    if (subj_fam != (uint32_t)Z8_POL_FAM_OTHER) {
                        int32_t max_step_x = is_static_sub ? 8 : ((min_x >= 10) ? 18 : 10);
                        int32_t max_step_y = is_static_sub ? 8 : ((min_y >= 10) ? 18 : 10);
                        if (lx > 0) {
                            int32_t base_x = (prev_lx > 0) ? prev_lx : 0;
                            if (lx > base_x + max_step_x) lx = base_x + max_step_x;
                        } else if (lx < 0) {
                            int32_t base_x = (prev_lx < 0) ? prev_lx : 0;
                            if (lx < base_x - max_step_x) lx = base_x - max_step_x;
                        }
                        if (ly > 0) {
                            int32_t base_y = (prev_ly > 0) ? prev_ly : 0;
                            if (ly > base_y + max_step_y) ly = base_y + max_step_y;
                        } else if (ly < 0) {
                            int32_t base_y = (prev_ly < 0) ? prev_ly : 0;
                            if (ly < base_y - max_step_y) ly = base_y - max_step_y;
                        }
                    }

                    /* Pole-aware real-time 37x25 PDAF clamp & whip-reversal recoil */
                    (void)b1_clamp_lead_pdaf(grid, ep, fw, fh, eff_prior, allow_recoil, &lx, &ly);
                }
            }

            /* Bug 3 guard on allow_step1:
             *   1. Never fire single-step jump lead when parent head/face is stationary (par_stationary).
             *   2. Never fire single-step jump lead on an axis that just reversed sign (rev_x / rev_y: x_A <-> x_B ping-pong!).
             *   3. When parent velocity is known on is_prec, require parent direction agreement (|par_d| >= 3)
             *      and cap effective step jump to |par_d| + 3. */
            int allow_step1 = (!is_static_sub && !(is_prec && par_stationary) &&
                               (is_pan || (is_prec && inited_prev == 1u && !is_static)));
            if (!lx && !ly && allow_step1 && grid != NULL && eff_prior >= 0 && eff_prior < 30 &&
                subj_fam != (uint32_t)Z8_POL_FAM_VEHICLE) {
                int32_t step_thr = is_pan ? 7 : 9;
                int32_t eff_adx = rev_x ? 0 : adx;
                int32_t eff_ady = rev_y ? 0 : ady;
                if (prev_lx != 0 && ((dx ^ prev_lx) < 0)) eff_adx = 0;
                if (prev_ly != 0 && ((dy ^ prev_ly) < 0)) eff_ady = 0;
                if (is_prec && have_par_vel) {
                    if (b1_abs32(par_dx) < 3 || ((dx ^ par_dx) < 0)) eff_adx = 0;
                    else if (eff_adx > b1_abs32(par_dx) + 3) eff_adx = b1_abs32(par_dx) + 3;
                    if (b1_abs32(par_dy) < 3 || ((dy ^ par_dy) < 0)) eff_ady = 0;
                    else if (eff_ady > b1_abs32(par_dy) + 3) eff_ady = b1_abs32(par_dy) + 3;
                }
                if (eff_adx >= step_thr || eff_ady >= step_thr) {
                    int32_t cap1 = is_pan ? 22 : 24;
                    int32_t sx = (eff_adx >= step_thr) ? b1_clamp32((eff_adx * 9 + 4) >> 3, 0, cap1) : 0;
                    int32_t sy = (eff_ady >= step_thr) ? b1_clamp32((eff_ady * 9 + 4) >> 3, 0, cap1) : 0;
                    int32_t tlx = (dx < 0) ? -sx : sx;
                    int32_t tly = (dy < 0) ? -sy : sy;
                    uint32_t fgs = 0u, nobss = 0u, fbgs = 0u;
                    b1_core_depth_cells(grid, (int32_t)ep->cx + tlx, (int32_t)ep->cy + tly,
                                        ep->w, ep->h, fw, fh, eff_prior, &fgs, &nobss, &fbgs);
                    if (fgs >= 2u && fbgs == 0u) {
                        lx = tlx;
                        ly = tly;
                    } else if (is_pan &&
                               b1_clamp_lead_pdaf(grid, ep, fw, fh, eff_prior, allow_recoil, &tlx, &tly) &&
                               (tlx || tly)) {
                        lx = tlx;
                        ly = tly;
                    }
                }
            }

            if (is_prec && par_stationary) {
                static_coh_fast = 0;
            } else {
                static_coh_fast = (((dx ^ pdx) >= 0 && coh_x >= 2u && adx >= 3 && b1_abs32(pdx) >= 3) ||
                                   ((dy ^ pdy) >= 0 && coh_y >= 2u && ady >= 3 && b1_abs32(pdy) >= 3) ||
                                   (!rev_x && adx >= 6) || (!rev_y && ady >= 6) ||
                                   (b1_abs32(prev_lx) + b1_abs32(prev_ly) >= 3) ||
                                   (lx != 0 || ly != 0));
            }

            int32_t cdx = b1_clamp32(dx, -64, 64), cdy = b1_clamp32(dy, -64, 64);
            st->reserved[1] = ((uint32_t)(uint8_t)(int8_t)cdx) |
                              (((uint32_t)(uint8_t)(int8_t)cdy) << 8) |
                              ((coh_x & 0xFFu) << 16) |
                              ((coh_y & 0xFFu) << 24);
            inited = 2u;
        }

        /* Zero-Latency 37x25 PDAF 3D Foreground-Silhouette Refinement (also active on frame-0 /
         * post-occlusion re-acq when genuine >= 4 px lag exists, leaving still/low-SNR portraits untouched!) */
        {
            int low_snr_static_ppl = ((is_static || par_stationary) && is_people &&
                                      ((ep->conf > 0 && ep->conf < 760) ||
                                       (e0 && b1_part_valid(&e0->face) && e0->face.conf > 0 && e0->face.conf < 780)));
            int active_m = (is_prec && par_stationary) ? 0 : ((!is_static || is_pan) ? 1 : (static_coh_fast ? 2 : 0));
            int zlag_ok = 0;
            if (!is_static_sub && !low_snr_static_ppl && grid != NULL && eff_prior >= 1 && eff_prior <= 22) {
                zlag_ok = b1_pdaf_zero_lag_refine(st, grid, db, e0, orig_head, ep, rcx, rcy,
                                                  fw, fh, eff_prior, active_m, &lx, &ly);
            }
            if (!zlag_ok) {
                st->reserved[4] &= ~(1u << 25);
            }
        }

        st->reserved[0] = ((uint32_t)(uint16_t)rcx) | (((uint32_t)(uint16_t)rcy) << 16);
        st->reserved[2] = ((uint32_t)(uint8_t)(int8_t)lx) |
                          (((uint32_t)(uint8_t)(int8_t)ly) << 8) |
                          ((inited & 0xFFu) << 16) |
                          ((lead_fbin & 0xFFu) << 24);
    }

    if (lx || ly) {
        int32_t cx0 = fx0, cx1 = fx1, cy0 = fy0, cy1 = fy1;
        if (par_opt) {
            int pdaf_verified_shift = (!is_static_sub && !par_stationary && grid != NULL && eff_prior >= 0 && eff_prior < 30);
            int32_t hw = is_static_sub ? ((par_opt->w * 3) >> 3) : (par_opt->w >> 1);
            int32_t hh = is_static_sub ? ((par_opt->h * 3) >> 3) : (par_opt->h >> 1);
            int32_t lpx0 = pdaf_verified_shift ? ((int32_t)par_opt->cx + lx - hw) : ((int32_t)par_opt->cx - hw);
            int32_t lpx1 = pdaf_verified_shift ? ((int32_t)par_opt->cx + lx + hw) : ((int32_t)par_opt->cx + hw);
            int32_t lpy0 = pdaf_verified_shift ? ((int32_t)par_opt->cy + ly - hh) : ((int32_t)par_opt->cy - hh);
            int32_t lpy1 = pdaf_verified_shift ? ((int32_t)par_opt->cy + ly + hh) : ((int32_t)par_opt->cy + hh);
            if (lpx0 > cx0) cx0 = lpx0;
            if (lpx1 < cx1) cx1 = lpx1;
            if (lpy0 > cy0) cy0 = lpy0;
            if (lpy1 < cy1) cy1 = lpy1;
            if (cx1 < cx0) { cx0 = fx0; cx1 = fx1; }
            if (cy1 < cy0) { cy0 = fy0; cy1 = fy1; }
        }
        ep->cx = (int16_t)b1_clamp32((int32_t)ep->cx + lx, cx0, cx1);
        ep->cy = (int16_t)b1_clamp32((int32_t)ep->cy + ly, cy0, cy1);
        mod = 1;
    }
    if (!(meta & 1u) && grid != NULL) {
        uint32_t nfbin = b1_sample_lead_fg_bin(grid, ep, fw, fh);
        if (nfbin < 24u) {
            st->reserved[2] = (st->reserved[2] & 0x00FFFFFFu) | (nfbin << 24);
        }
    }
    return mod;
}

/* SNR-Gated Stationary Low-Light Portrait Box Jitter Damper:
 *   Active ONLY on Face/Eye slots (0, 2, 3) when parent Face SNR is low (< 780) and eye is not
 *   head-turn-suppressed, leaving high-SNR / profile / head-turn portraits 100% untouched! */
B1_R117_LUT_SECTION static int b1_low_snr_jitter_damper(
    Z8AfB1State *st, const z8_af_subject_entry_t *e0, const z8_subject_part_t *db_part,
    uint32_t slot, z8_af_subject_part_t *sp, int is_dup_frame
) {
    if ((slot != 0u && slot != 2u && slot != 3u) ||
        sp->conf <= 0 || sp->conf >= 760 ||
        (db_part && db_part->suppress_eye != 0u) ||
        !b1_part_valid(&e0->face) || e0->face.conf >= 780) {
        st->reserved[4] &= ~1u;
        return 0;
    }
    uint32_t r3 = st->reserved[3];
    uint32_t r4 = st->reserved[4] & 1u;

    if (is_dup_frame) {
        if (!r4) return 0;
        int16_t ox = (int16_t)(((int32_t)(int16_t)(r3 & 0xFFFFu) + 8) >> 4);
        int16_t oy = (int16_t)(((int32_t)(int16_t)(r3 >> 16) + 8) >> 4);
        if (ox == sp->cx && oy == sp->cy) return 0;
        sp->cx = ox; sp->cy = oy;
        return 1;
    }

    int32_t rx = sp->cx, ry = sp->cy;
    if (!r4) {
        st->reserved[3] = ((uint32_t)(uint16_t)(rx * 16)) | (((uint32_t)(uint16_t)(ry * 16)) << 16);
        st->reserved[4] = (st->reserved[4] & ~(1u << 25)) | 1u;
        st->reserved[5] = ((uint32_t)(uint16_t)rx) | (((uint32_t)(uint16_t)ry) << 16);
        return 0;
    }

    uint32_t r5 = st->reserved[5];
    int32_t prx = (int32_t)(int16_t)(r5 & 0xFFFFu);
    int32_t pry = (int32_t)(int16_t)(r5 >> 16);
    int32_t qx  = (int32_t)(int16_t)(r3 & 0xFFFFu);
    int32_t qy  = (int32_t)(int16_t)(r3 >> 16);
    int32_t rx_q4 = rx * 16, ry_q4 = ry * 16;

    if (b1_abs32(rx - prx) <= 3 && b1_abs32(ry - pry) <= 3 &&
        b1_abs32(rx_q4 - qx) <= 64 && b1_abs32(ry_q4 - qy) <= 64) {
        if (b1_abs32(rx_q4 - qx) > 10) qx = (10 * qx + 6 * rx_q4 + 8) >> 4;
        if (b1_abs32(ry_q4 - qy) > 10) qy = (10 * qy + 6 * ry_q4 + 8) >> 4;
    } else {
        qx = rx_q4;
        qy = ry_q4;
    }

    st->reserved[3] = ((uint32_t)(uint16_t)qx) | (((uint32_t)(uint16_t)qy) << 16);
    st->reserved[4] |= 1u;
    st->reserved[5] = ((uint32_t)(uint16_t)rx) | (((uint32_t)(uint16_t)ry) << 16);

    int16_t ox = (int16_t)((qx + 8) >> 4);
    int16_t oy = (int16_t)((qy + 8) >> 4);
    if (ox == sp->cx && oy == sp->cy) return 0;
    sp->cx = ox; sp->cy = oy;
    return 1;
}

static void b1_reset_temporal(
    Z8AfB1State *st,
    const z8_pdaf_depth_grid_t *grid,
    const z8_subject_db_t *db,
    const z8_af_subject_entry_t *e0,
    const z8_af_subject_part_t *orig_head,
    const z8_af_subject_part_t *sp,
    int32_t fw, int32_t fh,
    int32_t gid, uint32_t slot, int keep_prior, int keep_vel
) {
    int same_gid = (st->bias_gid == gid && gid >= 0);
    int same_prior = (same_gid && keep_prior);
    int inherit_reid_depth = 0;
    if (!same_prior && keep_prior && grid && e0 && sp && st->coast_cache.valid &&
        b1_classify_coast_family(&st->coast_cache) ==
            b1_classify_entry_family(e0->subject_type, e0->aux_code, (int32_t)slot, e0->group_id) &&
        !b1_gid_is_live(db, st->coast_cache.group_id) &&
        b1_abs32((int32_t)sp->cx - (int32_t)st->coast_cache.cx) <= 84 &&
        b1_abs32((int32_t)sp->cy - (int32_t)st->coast_cache.cy) <= 64) {
        int32_t prev_pb = b1_resolve_prior_bin(st);
        if (prev_pb >= 0 && prev_pb < 30 &&
            b1_count_e0_prior_cells(grid, e0, orig_head, fw, fh, prev_pb) >= 1u) {
            inherit_reid_depth = 1;
        }
    }
    uint32_t keep_sbin = (same_prior || inherit_reid_depth)
                         ? ((uint32_t)st->filt_x_q8 & 0xFF000000u) : (0xFFu << 24);
    st->bias_gid    = gid;
    st->bias_x_q8   = 0;
    st->bias_y_q8   = 0;
    st->bias_inited = 0u;
    st->filt_x_q8   = (int32_t)keep_sbin;
    st->filt_y_q8   = (int32_t)(((uint32_t)st->filt_y_q8 & 0xFFFF0000u) | (slot & 0xFFu));
    if (!(same_gid && keep_vel)) {
        st->reserved[0] = 0u;
        st->reserved[1] = 0u;
        st->reserved[2] = (same_gid || inherit_reid_depth) ? (st->reserved[2] & 0xFF000000u) : 0xFF000000u;
    }
    st->reserved[3] = 0u;
    st->reserved[4] &= ~(1u | (1u << 25));
    st->reserved[5] = 0u;
    if (!same_gid) {
        st->reserved[7] &= 1u;
    }
    if (!same_prior && !inherit_reid_depth) {
        uint32_t pol_dbin = b1_get_byte(st->filt_y_q8, 16u);
        if (pol_dbin < 30u) {
            uint32_t sq4 = (pol_dbin << 4);
            st->reserved[6] = ((sq4 + 1u) << 8) | (3u << 24);
            st->filt_x_q8   = b1_set_byte(st->filt_x_q8, 24u, pol_dbin);
        } else {
            st->reserved[6] = 0u;
        }
    }
}

#ifndef Z8_B1_MODE_VIP_PASSTHROUGH
#define Z8_B1_MODE_VIP_PASSTHROUGH 2u
#endif

#if !defined(Z8_AF_B1_HOST_TEST) || defined(Z8_B1_TEST_PRE_OVERRIDE) || defined(Z8_SILICON_EXACT_REPLAY)
#define B1_HAS_POL_STATE_RO 1
static inline const volatile z8_subject_policy_state_t *b1_pol_state_ro(void);
#endif

/* r123: Distinguish genuine foreground occlusion / 180-deg human turnaround from sudden
 * disappearance into empty air (lives in .hil_ctrl.r117 -> 0 B growth in .af_r113!). */
B1_REID_AUX_SECTION static void b1_r123_coast_occl_or_human(
    const Z8AfB1State *st, const z8_pdaf_depth_grid_t *grid,
    const z8_subject_db_t *db,
    int32_t cx, int32_t cy, int32_t w, int32_t h, int32_t fw, int32_t fh,
    int *out_occl_fg, int *out_has_human
) {
    int occl_fg = 0;
#ifdef B1_HAS_POL_STATE_RO
    const volatile z8_subject_policy_state_t *pol = b1_pol_state_ro();
    if (pol && pol->magic == Z8_SUBJ_POLICY_MAGIC) {
        const volatile z8_pol_v2_ext_t *v2 =
            (const volatile z8_pol_v2_ext_t *)(const volatile void *)pol->reserved;
        if ((v2->reserved[0] & 0x00000010u) != 0u) { /* POL_R0_OCCL_FG_BIT */
            occl_fg = 1;
        }
    }
#endif
    if (!occl_fg && grid != NULL) {
        int32_t prior_bin = b1_resolve_prior_bin(st);
        if (prior_bin >= 3 && prior_bin < 30) {
            uint32_t fg = 0u, nobs = 0u, fbg = 0u;
            int32_t pw = (w >= 12) ? w : 16;
            int32_t ph = (h >= 12) ? h : 16;
            b1_core_depth_cells(grid, cx, cy, pw, ph, fw, fh, prior_bin, &fg, &nobs, &fbg);
            if (nobs > 0u && nobs >= fg) {
                occl_fg = 1;
            }
        }
    }
    int has_human = 0;
    if (db != NULL) {
        const uint32_t hum_mask =
            (1u << (uint32_t)Z8_CAT_FACE_IND) |
            (1u << (uint32_t)Z8_CAT_BODY_IND) |
            (1u << (uint32_t)Z8_CAT_HEAD_IND) |
            (1u << (uint32_t)Z8_CAT_LEYE_IND) |
            (1u << (uint32_t)Z8_CAT_REYE_IND);
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
            const z8_subject_group_t *grp = &db->groups[g];
            if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) {
                continue;
            }
            for (uint32_t cat = 0u; cat < Z8_NUM_CATEGORIES; ++cat) {
                if ((hum_mask & (1u << cat)) == 0u) continue;
                int8_t s = grp->part_slot[cat];
                if (s >= 0 && s < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                    const z8_subject_part_t *p = &db->banks[cat].parts[(uint32_t)s];
                    if (p->state == Z8_SUBJ_STATE_ACTIVE && p->expired_flag == 0u) {
                        has_human = 1;
                        break;
                    }
                }
            }
            if (has_human) break;
        }
    }
    if (out_occl_fg)   *out_occl_fg   = occl_fg;
    if (out_has_human) *out_has_human = has_human;
}

#if !defined(Z8_AF_B1_HOST_TEST) || defined(Z8_B1_TEST_PRE_OVERRIDE) || defined(Z8_SILICON_EXACT_REPLAY)
#if defined(Z8_AF_B1_HOST_TEST) && (defined(Z8_B1_TEST_PRE_OVERRIDE) || defined(Z8_SILICON_EXACT_REPLAY))
static const z8_faceprio_state_t       *g_b1_test_fp_ptr  = NULL;
static const z8_fp_a0_state_t          *g_b1_test_a0_ptr  = NULL;
static const z8_fp_dv_mbox_t           *g_b1_test_dv_ptr  = NULL;
static const z8_subject_policy_state_t *g_b1_test_pol_ptr = NULL;
static const z8_b1_quar_gen_t          *g_b1_test_qg_ptr  = NULL;

void z8_b1_test_set_pre_override_ptrs(
    const void *fp, const void *a0, const void *dv, const void *pol
);
void z8_b1_test_set_pre_override_ptrs(
    const void *fp, const void *a0, const void *dv, const void *pol
) {
    g_b1_test_fp_ptr  = (const z8_faceprio_state_t *)fp;
    g_b1_test_a0_ptr  = (const z8_fp_a0_state_t *)a0;
    g_b1_test_dv_ptr  = (const z8_fp_dv_mbox_t *)dv;
    g_b1_test_pol_ptr = (const z8_subject_policy_state_t *)pol;
    g_b1_test_qg_ptr  = NULL;
}
void z8_b1_test_set_quar_gen_ptr(const void *qg);
void z8_b1_test_set_quar_gen_ptr(const void *qg) {
    g_b1_test_qg_ptr = (const z8_b1_quar_gen_t *)qg;
}

static inline const volatile z8_faceprio_state_t *b1_fp_state_ro(void) {
    return (const volatile z8_faceprio_state_t *)g_b1_test_fp_ptr;
}
static inline const volatile z8_fp_a0_state_t *b1_a0_state_ro(void) {
    return (const volatile z8_fp_a0_state_t *)g_b1_test_a0_ptr;
}
static inline const volatile z8_fp_dv_mbox_t *b1_dv_mbox_ro(void) {
    return (const volatile z8_fp_dv_mbox_t *)g_b1_test_dv_ptr;
}
static inline const volatile z8_subject_policy_state_t *b1_pol_state_ro(void) {
    return (const volatile z8_subject_policy_state_t *)g_b1_test_pol_ptr;
}
static inline const volatile z8_b1_quar_gen_t *b1_quar_gen_ro(void) {
    return (const volatile z8_b1_quar_gen_t *)g_b1_test_qg_ptr;
}
#else
static inline const volatile z8_faceprio_state_t *b1_fp_state_ro(void) {
    return (const volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
}
static inline const volatile z8_fp_a0_state_t *b1_a0_state_ro(void) {
    return (const volatile z8_fp_a0_state_t *)(uintptr_t)Z8_FP_A0_STATE_VA;
}
static inline const volatile z8_fp_dv_mbox_t *b1_dv_mbox_ro(void) {
    return (const volatile z8_fp_dv_mbox_t *)(uintptr_t)Z8_FP_DV_MBOX_VA;
}
static inline const volatile z8_subject_policy_state_t *b1_pol_state_ro(void) {
    return (const volatile z8_subject_policy_state_t *)(uintptr_t)Z8_SUBJ_POLICY_STATE_VA;
}
static inline const volatile z8_b1_quar_gen_t *b1_quar_gen_ro(void) {
    return (const volatile z8_b1_quar_gen_t *)(uintptr_t)Z8_FP_QUAR_GEN_VA;
}
#endif

/* r124 (gid, generation_id) + active HUMAN decoy quarantine verifier.
 * Prevents black-screen Unknown saliency boxes (slot 4, subject_type 0/3) OR newly spawned
 * humans that recycled an old bystander group_id (new generation_id!) from unlocking the
 * 24-frame bystander shadow coast or being skipped as decoys during DV snapping. */
B1_R124_HIL_SECTION static int b1_r124_is_quarantined_decoy_ex(
    const Z8AfB1State           *st,
    const z8_subject_db_t       *db,
    uint32_t                     quarantined_mask,
    int32_t                      cur_g,
    const z8_af_subject_entry_t *pkt_e0,
    int32_t                      pre_slot
) {
    if (cur_g < 0 || cur_g >= 26) return 0;
    uint32_t bit = (1u << (uint32_t)cur_g);
    if ((quarantined_mask & bit) == 0u) return 0;
    if (st && (st->flags & Z8_B1_FLAG_DISABLE_DECOY_GEN_GUARD) != 0u) {
        return 1; /* Runtime toggle OFF -> legacy r123 gid-only behavior */
    }
    if (pkt_e0 != NULL) {
        if (!b1_is_people_entry(pkt_e0, pre_slot) || pre_slot == 4) {
            return 0; /* Reject Unknown saliency (slot 4 / type 0/3) & non-human */
        }
    }
    const volatile z8_b1_quar_gen_t *qg = b1_quar_gen_ro();
    int have_gen = (qg && qg->magic == Z8_FP_QUAR_GEN_MAGIC &&
                    (qg->valid_mask & bit) != 0u) ? 1 : 0;
    if (db != NULL) {
        const z8_subject_group_t *found = NULL;
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
            const z8_subject_group_t *grp = &db->groups[g];
            if (grp->state == Z8_SUBJ_STATE_ACTIVE &&
                grp->all_parts_expired == 0u &&
                grp->group_id == cur_g) {
                found = grp;
                break;
            }
        }
        if (found != NULL) {
            /* Must be an active human group (not Unknown-only recycling cur_g) */
            int has_human_part = (found->part_slot[Z8_CAT_FACE_IND] >= 0 ||
                                  found->part_slot[Z8_CAT_HEAD_IND] >= 0 ||
                                  found->part_slot[Z8_CAT_BODY_IND] >= 0 ||
                                  found->part_slot[Z8_CAT_LEYE_IND] >= 0 ||
                                  found->part_slot[Z8_CAT_REYE_IND] >= 0);
            if (!has_human_part) return 0;
            if (have_gen && qg->gen16[cur_g] != (uint16_t)(uint32_t)found->generation_id) {
                return 0; /* Recycled gid with new generation_id -> NOT the old bystander! */
            }
        } else if (have_gen) {
            return 0; /* Bystander left SubjectDb completely (e.g. black screen) */
        }
    }
    return 1;
}

static int b1_extract_db_part_box(
    const z8_subject_part_t *p, int32_t fw, int32_t fh, z8_af_subject_part_t *dst
) {
    if (!p || p->state != Z8_SUBJ_STATE_ACTIVE || p->expired_flag != 0u) return 0;
    z8_rect16_t r = z8_part_get_rect(p);
    int16_t cx = r.x, cy = r.y, pw = r.w, ph = r.h;
    if (pw <= 0 || ph <= 0) {
        if (p->det_w > 0 && p->det_h > 0)      { cx = p->det_cx;  cy = p->det_cy;  pw = p->det_w;  ph = p->det_h; }
        else if (p->trk_w > 0 && p->trk_h > 0) { cx = p->trk_cx;  cy = p->trk_cy;  pw = p->trk_w;  ph = p->trk_h; }
        else if (p->pred_w > 0 && p->pred_h > 0){ cx = p->pred_cx; cy = p->pred_cy; pw = p->pred_w; ph = p->pred_h; }
    }
    if (pw <= 0 || ph <= 0) return 0;
    dst->detect_status = 1u;
    dst->cx   = cx;
    dst->cy   = cy;
    dst->w    = pw;
    dst->h    = ph;
    dst->conf = p->confidence_score;
    b1_clamp_part_box(dst, fw, fh);
    return 1;
}

static int b1_build_semantic_entry_from_group(
    const z8_subject_db_t *db,
    const z8_subject_group_t *grp,
    int32_t fw, int32_t fh,
    z8_af_subject_entry_t *out_entry,
    int32_t *out_slot,
    int32_t *out_score
) {
    if (!db || !grp || grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u) return 0;
    static const uint8_t k_sem[13][3] = {
        { Z8_CAT_LEYE_IND,      2u, 1u },
        { Z8_CAT_REYE_IND,      3u, 1u },
        { Z8_CAT_ANIMAL_LEYE,   2u, 2u },
        { Z8_CAT_ANIMAL_REYE,   3u, 2u },
        { Z8_CAT_PLANE_COCKPIT, 2u, 3u },
        { Z8_CAT_RIDER_HELMET,  5u, 3u },
        { Z8_CAT_FACE_IND,      0u, 1u },
        { Z8_CAT_ANIMAL_HEAD,   0u, 2u },
        { Z8_CAT_HEAD_IND,      1u, 1u },
        { Z8_CAT_VEHICLE_MAIN,  1u, 3u },
        { Z8_CAT_ANIMAL_ENTIRE, 5u, 2u },
        { Z8_CAT_BODY_IND,      5u, 1u },
        { Z8_CAT_VEHICLE_SUB,   4u, 3u }
    };
    z8_af_subject_entry_t tmp;
    b1_zero_words(&tmp, (uint32_t)(sizeof(tmp) / 4u));
    b1_clear_all_parts(&tmp);
    tmp.group_id     = grp->group_id;
    tmp.priority_inv = 0u;
    tmp.subject_type = 0u;
    tmp.aux_code     = 0u;

    int any_ok = 0;
    uint32_t chosen_fam = 0u;
    int32_t best_conf = 0;
    int32_t best_area = 0;
    for (uint32_t k = 0u; k < 13u; ++k) {
        uint32_t cat = k_sem[k][0], slt = k_sem[k][1], fam = k_sem[k][2];
        int8_t ps = grp->part_slot[cat];
        if (ps < 0 || (uint32_t)ps >= Z8_MAX_PARTS_PER_CAT) continue;
        if (cat == Z8_CAT_BODY_IND && any_ok) continue;
        z8_af_subject_part_t *dp = b1_part(&tmp, slt);
        if (b1_part_valid(dp)) continue;
        const z8_subject_part_t *p = &db->banks[cat].parts[(uint32_t)ps];
        if (b1_extract_db_part_box(p, fw, fh, dp)) {
            if (chosen_fam == 0u) {
                chosen_fam = fam;
                if (fam == 1u) {
                    tmp.subject_type = 0u; /* Stock ROM Human (0, 0) */
                    tmp.aux_code     = 0u;
                } else if (fam == 2u) {
                    tmp.subject_type = 1u; /* Stock ROM Animal/Bird (1, 1|2) */
                    tmp.aux_code     = (p->sub_species_id == 1) ? 1u : 2u;
                } else {
                    tmp.subject_type = 2u; /* Stock ROM Vehicle (2, 3..6) */
                    tmp.aux_code     = (cat == Z8_CAT_RIDER_HELMET) ? 5u
                                     : ((cat == Z8_CAT_PLANE_COCKPIT || p->sub_species_id == 7) ? 4u
                                     : ((p->sub_species_id == 6) ? 6u : 3u));
                }
            } else if (chosen_fam == 3u && cat == Z8_CAT_RIDER_HELMET) {
                tmp.aux_code = 5u;
            } else if (chosen_fam == 3u && cat == Z8_CAT_PLANE_COCKPIT && tmp.aux_code != 5u) {
                tmp.aux_code = 4u;
            }
            if (cat == Z8_CAT_BODY_IND) {
                int32_t cw = ((int32_t)dp->w + 1) >> 1;
                int32_t ch = (dp->h > dp->w) ? (((int32_t)dp->h * 3 + 4) >> 3) : (((int32_t)dp->h + 1) >> 1);
                int32_t cy = (dp->h > dp->w)
                           ? ((int32_t)dp->cy - (((int32_t)dp->h * 28) / 100))
                           : ((int32_t)dp->cy - ((int32_t)dp->h >> 2));
                dp->cy = (int16_t)b1_clamp32(cy, 1, fh - 1);
                dp->w  = (int16_t)b1_clamp32(cw, 6, fw);
                dp->h  = (int16_t)b1_clamp32(ch, 6, fh);
                b1_clamp_part_box(dp, fw, fh);
            }
            if ((int32_t)dp->conf > best_conf) best_conf = (int32_t)dp->conf;
            int32_t ar = (int32_t)dp->w * (int32_t)dp->h;
            if (ar > best_area) best_area = ar;
            any_ok = 1;
        }
    }
    if (!any_ok) return 0;
    int32_t nslot = b1_pick_active_slot(&tmp);
    if (nslot < 0) return 0;
    if (out_entry) b1_copy_words(out_entry, &tmp, (uint32_t)(sizeof(tmp) / 4u));
    if (out_slot)  *out_slot = nslot;
    if (out_score) {
        const z8_af_subject_part_t *ap_s = b1_part(&tmp, (uint32_t)nslot);
        int32_t dcx_pen = b1_abs32((int32_t)ap_s->cx - (fw >> 1)) * 6;
        *out_score = best_conf * 4 + b1_clamp32(best_area, 0, 8192) - dcx_pen;
    }
    return 1;
}

B1_R118_FS_SECTION static void b1_install_override_entry(
    z8_af_subject_packet_t *pkt,
    const z8_af_subject_entry_t *src_entry,
    int32_t nslot,
    int *io_has_pri, int32_t *io_pre_slot
) {
    uint32_t n = pkt->entry_count;
    if (n == 0u) {
        pkt->entry_count = 1u;
    } else if (n < 32u && pkt->entries[0].group_id != src_entry->group_id) {
        b1_copy_words(&pkt->entries[n], &pkt->entries[0], (uint32_t)(sizeof(z8_af_subject_entry_t) / 4u));
        if (pkt->entries[n].priority_inv == 0u) pkt->entries[n].priority_inv = 1u;
        pkt->entry_count = n + 1u;
    }
    b1_copy_words(&pkt->entries[0], src_entry, (uint32_t)(sizeof(*src_entry) / 4u));
    /* NOTE: pkt + 0x1D20..0x1D27 (roi_x/y/w/h) is Nikon's SS_FRAME_RECT (frame_rect_valid + 384x256
     * persisted into 0x0A03EE3D70 by 0x4103D154). NEVER mutate those 8 bytes! */
    uint64_t t_now = b1_now_us();
    if (t_now) pkt->timestamp = t_now;
    *io_has_pri  = 1;
    *io_pre_slot = nslot;
}

static int b1_profile_allows_subj(int pol_on, uint32_t prof, uint32_t subj_fam) {
    if (!pol_on) return (subj_fam != (uint32_t)Z8_POL_FAM_OTHER);
    if (prof == (uint32_t)Z8_POL_PROFILE_PEOPLE)      return (subj_fam == (uint32_t)Z8_POL_FAM_PEOPLE);
    if (prof == (uint32_t)Z8_POL_PROFILE_BIRD_ANIMAL) return (subj_fam == (uint32_t)Z8_POL_FAM_ANIMAL);
    if (prof == (uint32_t)Z8_POL_PROFILE_VEHICLE)     return (subj_fam == (uint32_t)Z8_POL_FAM_VEHICLE);
    return (subj_fam != (uint32_t)Z8_POL_FAM_OTHER);
}

B1_R117_AUX_SECTION static int b1_cv_box_allowed_in_user_af_area(
    int32_t cv_cx, int32_t cv_cy, int32_t cv_w, int32_t cv_h,
    int32_t fw, int32_t fh, int is_unk_or_empty
) {
    uint32_t setdb_area = b1_read_photo_af_area_setdb();
    if (!z8_setdb_af_area_is_bounded(setdb_area)) return 1;
    if (is_unk_or_empty && z8_setdb_af_area_is_point_only(setdb_area)) return 0;
    int32_t af_cx, af_cy, af_w, af_h;
    z8_setdb_af_area_box_q12(setdb_area, b1_af_area_q12_rect(), b1_af_grid_xy(),
                             &af_cx, &af_cy, &af_w, &af_h);
    return z8_af_cv_box_overlaps_q12(cv_cx, cv_cy, cv_w, cv_h, fw, fh,
                                     af_cx, af_cy, af_w, af_h);
}

B1_R117_AUX_SECTION static int b1_baremetal_pre_override(
    Z8AfB1State *st, z8_af_subject_packet_t *pkt,
    int32_t fw, int32_t fh, int is_dup_frame,
    int *io_has_pri, int32_t *io_pre_slot, uint8_t *io_b1_flags,
    int vip_only_mode, int native_only
) {
    const z8_subject_db_t *db = b1_subject_db();
    volatile z8_nf_ctrl_view_t *ctrl = b1_nf_ctrl();
    uint32_t cur_epoch = 0u;
    int ctrl_valid = (ctrl != NULL && __atomic_load_n(&ctrl->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC);
    if (ctrl_valid) {
        cur_epoch = __atomic_load_n(&ctrl->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE);
        uint32_t ep16 = cur_epoch & 0xFFFFu;
        uint32_t r4 = st->reserved[4];
        if ((r4 & (1u << 24)) == 0u) {
            st->reserved[4] = (r4 & ~(0xFFFFu << 8)) | (ep16 << 8) | (1u << 24);
        } else if (((r4 >> 8) & 0xFFFFu) != ep16) {
            /* Scene-boundary / mode-switch AF_RESET_EPOCH bump: flush stale coast & temporal state! */
            b1_zero_words(&st->coast_cache, (uint32_t)(sizeof(st->coast_cache) / 4u));
            st->coast_cache.group_id = -1;
            st->coast_start_us       = 0ULL;
            st->pol_coast_active     = 0u;
            st->pol_coast_gid        = -1;
            st->bias_gid             = -1;
            st->bias_inited          = 0u;
            st->filt_inited          = 0u;
            st->filt_x_q8            = (int32_t)(0xFFu << 24);
            st->filt_y_q8            = (int32_t)((0xFFu << 24) | (0xFFu << 16) | 0xFFu);
            b1_zero_words(st->reserved, 8u);
            st->reserved[2]          = 0xFF000000u;
            st->reserved[4]          = (ep16 << 8) | (1u << 24);
        }
    }
    if (native_only) return 0; /* Preserve the epoch reset above. */
    int fp_on = ((st->flags & Z8_B1_FLAG_STANDALONE_NO_NF) != 0u) ||
                (ctrl_valid && __atomic_load_n(&ctrl->safe_bypass, __ATOMIC_ACQUIRE) == 0u &&
                 (__atomic_load_n(&ctrl->enabled_mask, __ATOMIC_ACQUIRE) & Z8_NF_MOD_FACEPRIO) != 0u);
    const volatile z8_faceprio_state_t       *fp     = b1_fp_state_ro();
    const volatile z8_fp_a0_state_t          *a0     = b1_a0_state_ro();
    const volatile z8_fp_dv_mbox_t           *dv_src = b1_dv_mbox_ro();
    const volatile z8_subject_policy_state_t *pol    = b1_pol_state_ro();

    uint32_t quarantined_mask = 0u;
    int vip_shadow_live = 0;
    int32_t vip_gid = -1;
    int fp_reid_active = (fp_on && fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC &&
                          fp->mode == Z8_FP_MODE_REID &&
                          fp->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] == 0u);

    if (fp_reid_active) {
        if (a0 && a0->magic == Z8_FP_A0_STATE_MAGIC &&
            ((a0->shadow_coast_age >= 1u && a0->shadow_coast_age <= 32u) ||
             (a0->shadow_coast_age == 0u && a0->shadow_w_h2 > 0u))) {
            /* r116 S01 fix: ANY group_id already recorded in shadow_bystander_mask while VIP was
             * visible is a confirmed non-VIP bystander regardless of screen distance (near OR far)! */
            quarantined_mask = a0->shadow_bystander_mask & 0x03FFFFFFu;
            vip_shadow_live  = 1;
        }

        uint32_t ref_fid = (db != NULL && db->frame_id != 0u) ? db->frame_id : pkt->frame_id;
        z8_fp_dv_mbox_t dv;
        int dv_ok = 0;
        if (dv_src) {
            for (uint32_t t = 0u; t < 2u; ++t) {
                uint32_t seq1 = __atomic_load_n(&dv_src->seq, __ATOMIC_ACQUIRE);
                if ((seq1 & 1u) != 0u) break;
                b1_copy_words(&dv, (const void *)(uintptr_t)dv_src, (uint32_t)(sizeof(dv) / 4u));
                b1_dmb_ish();
                uint32_t seq2 = __atomic_load_n(&dv_src->seq, __ATOMIC_ACQUIRE);
                if (seq1 == seq2) {
                    int32_t dv_age = (int32_t)(ref_fid - dv.frame_id);
                    if (dv.magic == Z8_FP_DV_MBOX_MAGIC &&
                        dv.active == 1u &&
                        dv.person_idx >= 0 &&
                        dv.prio_rank < 16u &&
                        dv.birth_epoch == cur_epoch &&
                        !dv.miss_streak && dv_age >= -2 && dv_age <= Z8_FP_DV_COORD_MAX_AGE &&
                        dv.w >= 8 && dv.h >= 8) {
                        dv_ok = 1;
                    }
                    break;
                }
            }
        }

        vip_gid = fp->hyst_active_gid;
        uint32_t vip_rank = (vip_gid >= 0) ? (fp->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] & 0xFFu) : 255u;
        z8_af_subject_entry_t db_vip_entry;
        int32_t db_vip_slot = -1;
        int have_db_vip = 0;
        if (vip_gid >= 0 && db != NULL) {
            for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE &&
                    db->groups[g].all_parts_expired == 0u &&
                    db->groups[g].group_id == vip_gid) {
                    if (b1_build_semantic_entry_from_group(db, &db->groups[g], fw, fh,
                                                           &db_vip_entry, &db_vip_slot, NULL)) {
                        have_db_vip = 1;
                    }
                    break;
                }
            }
        }

        /* Priority-arbitrated Direct-Vision VIP override:
         *   1. Bridges SubjectDb dropouts on small off-center VIPs (S01: !have_db_vip).
         *   2. Overrides lower-priority SubjectDb VIP #2 when Direct-Vision Scout locks
         *      unreported higher-priority VIP #1 (S05/S09: dv.prio_rank < vip_rank)! */
        if (dv_ok && !b1_cv_box_allowed_in_user_af_area((int32_t)dv.cx, (int32_t)dv.cy,
                                                        (int32_t)dv.w, (int32_t)dv.h, fw, fh, 1)) {
            dv_ok = 0;
        }
        if (have_db_vip && db_vip_slot >= 0) {
            const z8_af_subject_part_t *vp = b1_part(&db_vip_entry, (uint32_t)db_vip_slot);
            if (!b1_cv_box_allowed_in_user_af_area((int32_t)vp->cx, (int32_t)vp->cy,
                                                   (int32_t)vp->w, (int32_t)vp->h, fw, fh, 1)) {
                have_db_vip = 0;
            }
        }
        if (dv_ok && (!have_db_vip || (uint32_t)dv.prio_rank < vip_rank)) {
            if (db != NULL) {
                for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                    int32_t cg = db->groups[g].group_id;
                    if (cg < 0 || b1_r124_is_quarantined_decoy_ex(st, db, quarantined_mask, cg, NULL, -1)) continue;
                    if (have_db_vip && cg == vip_gid && (uint32_t)dv.prio_rank < vip_rank) continue;
                    z8_af_subject_entry_t ctmp;
                    int32_t cslot = -1;
                    if (!b1_build_semantic_entry_from_group(db, &db->groups[g], fw, fh, &ctmp, &cslot, NULL)) continue;
                    if (!b1_is_people_entry(&ctmp, cslot)) continue;
                    if (!b1_part_valid(&ctmp.face) && !b1_part_valid(&ctmp.head)) continue;
                    if (dv.has_eye != 0u && dv.eye_w >= 8 && dv.eye_h >= 8 &&
                        cslot != 2 && cslot != 3) {
                        continue;
                    }
                    const z8_af_subject_part_t *fref = b1_part_valid(&ctmp.face) ? &ctmp.face
                                                     : b1_part(&ctmp, (uint32_t)cslot);
                    if (b1_abs32((int32_t)fref->cx - (int32_t)dv.cx) <= 18 &&
                        b1_abs32((int32_t)fref->cy - (int32_t)dv.cy) <= 18) {
                        b1_install_override_entry(pkt, &ctmp, cslot, io_has_pri, io_pre_slot);
                        *io_b1_flags |= Z8_AFT1_FFLAG_PART_TIGHTENED;
                        return 1;
                    }
                }
            }
            z8_af_subject_entry_t dtmp;
            b1_zero_words(&dtmp, (uint32_t)(sizeof(dtmp) / 4u));
            b1_clear_all_parts(&dtmp);
            dtmp.group_id     = 30;
            dtmp.priority_inv = 0u;
            dtmp.subject_type = 0u; /* Stock ROM Human (0, 0) */
            dtmp.aux_code     = 0u;
            z8_af_subject_part_t *fp0 = b1_part(&dtmp, 0u);
            fp0->detect_status = 1u;
            fp0->cx   = dv.cx;
            fp0->cy   = dv.cy;
            fp0->w    = dv.w;
            fp0->h    = dv.h;
            fp0->conf = 850;
            b1_clamp_part_box(fp0, fw, fh);
            int32_t dslot = 0;
            if (dv.has_eye != 0u && dv.eye_w >= 8 && dv.eye_h >= 8) {
                z8_af_subject_part_t *ep0 = b1_part(&dtmp, 2u);
                ep0->detect_status = 1u;
                ep0->cx   = dv.eye_cx;
                ep0->cy   = dv.eye_cy;
                ep0->w    = (dv.eye_w < 12) ? 12 : dv.eye_w;
                ep0->h    = (dv.eye_h < 12) ? 12 : dv.eye_h;
                ep0->conf = 850;
                b1_clamp_part_box(ep0, fw, fh);
                /* Keep entries[0].face populated (status=2) so Nikon AfService 0x40DFFB80 updates
                 * subject magnification gain at 0x0A037D9420 while selecting eye_left (dslot=2)! */
                fp0->detect_status = 2u;
                dslot = 2;
            }
            b1_install_override_entry(pkt, &dtmp, dslot, io_has_pri, io_pre_slot);
            *io_b1_flags |= Z8_AFT1_FFLAG_PART_TIGHTENED;
            return 1;
        } else if (have_db_vip) {
            int already_vip = (*io_has_pri && *io_pre_slot >= 0 &&
                               !b1_is_unknown_entry(&pkt->entries[0], *io_pre_slot) &&
                               pkt->entries[0].group_id == vip_gid);
            if (!already_vip) {
                b1_install_override_entry(pkt, &db_vip_entry, db_vip_slot, io_has_pri, io_pre_slot);
                *io_b1_flags |= Z8_AFT1_FFLAG_PART_TIGHTENED;
                return 1;
            }
            return 0;
        } else if (a0 && a0->magic == Z8_FP_A0_STATE_MAGIC &&
                   a0->shadow_coast_age >= 1u && a0->shadow_coast_age <= 32u) {
            int32_t scx = ((int32_t)a0->shadow_cx_q2 + 2) >> 2;
            int32_t scy = ((int32_t)a0->shadow_cy_q2 + 2) >> 2;
            int32_t sw  = b1_clamp32((int32_t)a0->shadow_w_h2 * 2, 12, fw);
            int32_t sh  = b1_clamp32((int32_t)a0->shadow_h_h2 * 2, 12, fh);
            int32_t cur_g = (pkt->entry_count > 0u) ? pkt->entries[0].group_id : -1;
            int is_quarantined_decoy = b1_r124_is_quarantined_decoy_ex(
                st, db, quarantined_mask, cur_g,
                (pkt->entry_count > 0u) ? &pkt->entries[0] : NULL, *io_pre_slot
            );
            int shadow_occl_fg = 0;
            if (!is_quarantined_decoy) {
                b1_r123_coast_occl_or_human(st, b1_depth_grid(), (const z8_subject_db_t *)0,
                                            scx, scy, sw, sh, fw, fh, &shadow_occl_fg, (int *)0);
            }
            /* r123: Full 24f VIP Shadow Coast when occluded by a bystander decoy or foreground
             * pillar (S01/S02); cap empty-air disappearance ghost box to 5f (~167 ms @ 30 Hz)! */
            uint8_t shadow_max_age = (is_quarantined_decoy || shadow_occl_fg) ? 24u : 5u;
            if (a0->shadow_coast_age <= shadow_max_age &&
                b1_cv_box_allowed_in_user_af_area(scx, scy, sw, sh, fw, fh, 1) &&
                (!(*io_has_pri) || *io_pre_slot < 0 || is_quarantined_decoy)) {
                int32_t sgid = (int32_t)((a0->shadow_bystander_mask >> 26u) & 0x1Fu);
                if (sgid >= 26) sgid = 30;
                z8_af_subject_entry_t stmp;
                b1_zero_words(&stmp, (uint32_t)(sizeof(stmp) / 4u));
                b1_clear_all_parts(&stmp);
                stmp.group_id     = sgid;
                stmp.priority_inv = 0u;
                stmp.subject_type = 0u; /* Stock ROM Human (0, 0) */
                stmp.aux_code     = 0u;
                z8_af_subject_part_t *cp = b1_part(&stmp, 0u);
                cp->detect_status = 1u;
                cp->cx   = (int16_t)scx;
                cp->cy   = (int16_t)scy;
                cp->w    = (int16_t)sw;
                cp->h    = (int16_t)sh;
                cp->conf = 750;
                b1_clamp_part_box(cp, fw, fh);
                b1_install_override_entry(pkt, &stmp, 0, io_has_pri, io_pre_slot);
                st->coast_refresh_hits++;
                *io_b1_flags |= Z8_AFT1_FFLAG_COAST_REFRESHED;
                return 3; /* r123: synthetic VIP shadow coast must NOT re-seed coast_cache! */
            }
            if (*io_has_pri && is_quarantined_decoy) {
                pkt->entry_count = 0u;
                *io_has_pri  = 0;
                *io_pre_slot = -1;
                if (vip_only_mode) return 1;
            }
        }
    }

    if (vip_only_mode) {
        return 0;
    }

    uint32_t sw_pre = b1_read_switch_cmd();
    /* Real Nikon Z8 ROM 0x410FAC20 + 0x0A029D72D0 encodes Z8_CAT_UNKNOWN in slot 4 with
     * subject_type == 3u && aux_code == 7u (while VehicleSub has aux_code 3..6 or host aux_code 0).
     * Never override user Wide-L / Touch area picks (sw_pre == Z8_SW_CMD_TOUCH_OR_AREA), EXCEPT
     * when Photo SettingDB is Auto-Area AF (Z8_SETDB_AF_AREA_AUTO == 6) in automatic KLT saliency
     * fallback (man_ovr == 1 && man_act == 0, e.g. S04 R02/R04 af_area_mode==3 Unknown 32x32). */
    int auto_area_klt_fb = (b1_read_photo_af_area_setdb() == Z8_SETDB_AF_AREA_AUTO &&
                            b1_read_manual_override() == 1u &&
                            b1_read_manual_active() == 0u);
    int sw_not_user_touch = (sw_pre != (uint32_t)Z8_SW_CMD_TOUCH_OR_AREA) || auto_area_klt_fb;
    int pkt_is_unk = (*io_has_pri && *io_pre_slot == 4 &&
                      (pkt->entries[0].subject_type == 0u ||
                       (sw_not_user_touch &&
                        pkt->entries[0].subject_type == 3u &&
                        pkt->entries[0].aux_code == 7u)));
    if (!pkt_is_unk && *io_has_pri && *io_pre_slot == 4 &&
        sw_not_user_touch &&
        !b1_is_vehicle_entry(&pkt->entries[0], *io_pre_slot) &&
        db != NULL && pkt->entries[0].group_id >= 0) {
        int32_t pg0 = pkt->entries[0].group_id;
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
            if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE && db->groups[g].group_id == pg0) {
                if (db->groups[g].part_slot[Z8_CAT_UNKNOWN] >= 0 &&
                    db->groups[g].part_slot[Z8_CAT_VEHICLE_SUB] < 0) {
                    pkt_is_unk = 1;
                }
                break;
            }
        }
    }
    if (*io_has_pri && *io_pre_slot >= 0 && !pkt_is_unk) {
        /* Real Nikon PRIMARY arrived: reset synthetic empty_pri turnaround budget */
        st->reserved[4] &= ~(0x7Fu << 1);
    }
    if ((!(*io_has_pri) || *io_pre_slot < 0 || pkt_is_unk) && db != NULL) {
        int pol_on = (pol && pol->magic == Z8_SUBJ_POLICY_MAGIC && pol->enabled != 0u);
        uint32_t pol_prof = pol_on ? pol->profile : (uint32_t)Z8_POL_PROFILE_STOCK;
        int empty_pri = !(*io_has_pri);
        int32_t pol_live_gid = (pol_on && pol->coast_active == 0u && pol->last_chosen_gid >= 0)
                             ? pol->active_gid : -1;
        int32_t pol_chosen_gid = (pol_on && pol->coast_active == 0u && pol->last_chosen_gid >= 0)
                               ? pol->last_chosen_gid : -1;
        int32_t pref_gids[4] = {
            (*io_has_pri && !pkt_is_unk) ? pkt->entries[0].group_id : -1,
            (fp_reid_active && vip_gid >= 0) ? vip_gid : -1,
            pol_live_gid,
            pol_chosen_gid
        };
        for (uint32_t pi = 0u; pi < 4u; ++pi) {
            int32_t pg = pref_gids[pi];
            if (pg < 0) continue;
            if (pg < 26 && (quarantined_mask & (1u << (uint32_t)pg)) != 0u) continue;
            for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                if (db->groups[g].group_id == pg) {
                    z8_af_subject_entry_t tmp;
                    int32_t nslot = -1;
                    if (b1_build_semantic_entry_from_group(db, &db->groups[g], fw, fh, &tmp, &nslot, NULL)) {
                        uint32_t tfam = b1_classify_entry_family(tmp.subject_type, tmp.aux_code, nslot, tmp.group_id);
                        if (empty_pri && pi >= 2u && !b1_profile_allows_subj(pol_on, pol_prof, tfam)) {
                            break;
                        }
                        const z8_af_subject_part_t *pp = b1_part(&tmp, (uint32_t)nslot);
                        if ((empty_pri || pkt_is_unk) &&
                            !b1_cv_box_allowed_in_user_af_area((int32_t)pp->cx, (int32_t)pp->cy,
                                                               (int32_t)pp->w, (int32_t)pp->h, fw, fh, 1)) {
                            break;
                        }
                        b1_install_override_entry(pkt, &tmp, nslot, io_has_pri, io_pre_slot);
                        if (pkt_is_unk) *io_b1_flags |= Z8_AFT1_FFLAG_PART_TIGHTENED;
                        return 1;
                    }
                    break;
                }
            }
        }

        /* When empty_pri == 1:
         *   (1) Bounded turnaround re-lock (<= 20 synthetic frames AND within 1.5 s of coast_start_us)
         *       within <= 28 CV px of coast_cache, strictly profile-matched so S04 decoys NEVER lock
         *       infinitely while genuine 450..1500 ms 180-deg headturns (Gate 2 Phase C) re-lock on frame 1!
         *   (2) Cold-start profile-matched solitary/central non-human recovery (BIRD_ANIMAL / VEHICLE)
         *       for timid Nikon SubjectDb CANDIDATEs (S15/S16/S23), NEVER promoting FaceInd or slot=4! */
        uint32_t synth_cnt = (st->reserved[4] >> 1) & 0x7Fu;
        uint64_t now_us_pre = b1_now_us();
        int turn_anchor_fresh = (st->coast_cache.valid != 0u) ||
                                (st->coast_start_us != 0ULL && now_us_pre >= st->coast_start_us &&
                                 (now_us_pre - st->coast_start_us) <= 1500000ULL);
        if (empty_pri && (synth_cnt >= 20u || !turn_anchor_fresh) && st->coast_cache.w > 0) {
            st->coast_cache.valid    = 0u;
            st->coast_cache.group_id = -1;
            st->coast_cache.w        = 0;
            st->coast_start_us       = 0ULL;
        }
        uint32_t turn_cc_fam = b1_classify_coast_family(&st->coast_cache);
        int have_turn_cc = (turn_anchor_fresh &&
                            synth_cnt < 20u &&
                            st->coast_cache.w > 0 &&
                            st->coast_cache.group_id >= 0 &&
                            st->coast_cache.group_id < (int32_t)Z8_MAX_GROUPS &&
                            b1_profile_allows_subj(pol_on, pol_prof, turn_cc_fam));
        int cc_gid_dead  = (have_turn_cc && !b1_gid_is_live(db, st->coast_cache.group_id));
        int allow_nonhuman_cold = (empty_pri && !have_turn_cc && pol_on &&
                                   (pol_prof == (uint32_t)Z8_POL_PROFILE_BIRD_ANIMAL ||
                                    pol_prof == (uint32_t)Z8_POL_PROFILE_VEHICLE));
        int allow_afon_cold     = (empty_pri && !have_turn_cc && !allow_nonhuman_cold &&
                                   pol_on && sw_pre == 10u);
        if (!empty_pri || have_turn_cc || allow_nonhuman_cold || allow_afon_cold) {
            /* r129 (re_01 + live readonly audit): When !empty_pri && pkt_is_unk reaches the
             * fallback scan (AFTER pref_gids[0..3] already handled any registered VIP or active
             * Policy target!), Nikon's 32x32 Auto-Area KLT fallback box may be tracking a real
             * turning subject (e.g. S04 dancer, R2 S08 backlit face). Live silicon readonly
             * audit confirmed drift_030 / hist_emd_0a8 stay 0 in Auto-Area AF, so do NOT branch
             * on them; instead enforce a clean 52 px Euclidean radius for human candidates
             * (preserves 97% of S06 lagging KLT recovery at d=45..47 px while blocking 99.9% of
             * S04/S08/S05/S07 cross-frame decoy teleports at 90..171 px; non-human exempt for
             * S11/R120-2) and pick NEAREST to PRE (d2 ascending) instead of global scr! */
            int unk_prox_mode = (!empty_pri && pkt_is_unk && *io_pre_slot == 4 &&
                                 b1_part_valid(&pkt->entries[0].body_alt));
            int32_t pre_unk_cx = unk_prox_mode ? (int32_t)pkt->entries[0].body_alt.cx : 0;
            int32_t pre_unk_cy = unk_prox_mode ? (int32_t)pkt->entries[0].body_alt.cy : 0;
            z8_af_subject_entry_t best_entry;
            int32_t best_slot = -1;
            int32_t best_scr = -1000000;
            int32_t best_d2  = 0x7FFFFFFF;
            uint32_t cold_cnt = 0u;
            uint32_t total_prof_grps = 0u;
            for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                int32_t gid = db->groups[g].group_id;
                if (gid < 0 || (gid < 26 && (quarantined_mask & (1u << (uint32_t)gid)) != 0u)) continue;
                z8_af_subject_entry_t tmp;
                int32_t nslot = -1, scr = 0;
                if (!b1_build_semantic_entry_from_group(db, &db->groups[g], fw, fh, &tmp, &nslot, &scr)) continue;
                uint32_t tmp_fam = b1_classify_entry_family(tmp.subject_type, tmp.aux_code, nslot, tmp.group_id);
                int tmp_is_ppl = (tmp_fam == (uint32_t)Z8_POL_FAM_PEOPLE);
                if ((empty_pri || pkt_is_unk) && !b1_profile_allows_subj(pol_on, pol_prof, tmp_fam)) continue;
                total_prof_grps++;
                const z8_af_subject_part_t *ap = b1_part(&tmp, (uint32_t)nslot);
                if (!b1_cv_box_allowed_in_user_af_area((int32_t)ap->cx, (int32_t)ap->cy,
                                                       (int32_t)ap->w, (int32_t)ap->h, fw, fh, 1)) {
                    continue;
                }
                int32_t cand_d2 = 0x7FFFFFFF;
                if (unk_prox_mode && tmp_is_ppl) {
                    int32_t udx = (int32_t)ap->cx - pre_unk_cx;
                    int32_t udy = (int32_t)ap->cy - pre_unk_cy;
                    cand_d2 = udx * udx + udy * udy;
                    if (cand_d2 > (52 * 52)) {
                        continue;
                    }
                }
                if (empty_pri && have_turn_cc) {
                    int id_ok = (gid == st->bias_gid || gid == st->coast_cache.group_id ||
                                 (cc_gid_dead && (int32_t)ap->w * 3 >= (int32_t)st->coast_cache.w * 2));
                    if (!id_ok ||
                        tmp_fam != turn_cc_fam ||
                        b1_abs32((int32_t)ap->cx - (int32_t)st->coast_cache.cx) > 28 ||
                        b1_abs32((int32_t)ap->cy - (int32_t)st->coast_cache.cy) > 28) {
                        continue;
                    }
                } else if (allow_nonhuman_cold) {
                    int32_t nh_cmin = (ap->w >= 48 || ap->h >= 48) ? 400 : 600;
                    if (nslot == 4 || ap->conf < nh_cmin ||
                        b1_abs32((int32_t)ap->cx - (fw >> 1)) > ((fw * 3) >> 3) ||
                        b1_abs32((int32_t)ap->cy - (fh >> 1)) > ((fh * 3) >> 3)) {
                        continue;
                    }
                    cold_cnt++;
                } else if (allow_afon_cold) {
                    int32_t dx_c = b1_abs32((int32_t)ap->cx - (fw >> 1));
                    int32_t dy_c = b1_abs32((int32_t)ap->cy - (fh >> 1));
                    if (nslot == 4 || ap->conf < 450) continue;
                    if (pol_prof == (uint32_t)Z8_POL_PROFILE_PEOPLE) {
                        /* Solitary close-up portrait only (V2 S02/S03/S04); NEVER fire when VIP
                         * shadow/quarantine is active or >1 human group exists in SubjectDb! */
                        if (quarantined_mask != 0u || vip_shadow_live || nslot > 3 ||
                            ap->w < 44 || ap->h < 44 || dx_c > (fw >> 2) || dy_c > (fh >> 2)) {
                            continue;
                        }
                    } else {
                        /* Surgical prominent human recovery under AF-ON sw=10: rejects V1 S05 cut-in
                         * defender (<=32px), V2 S08/S20 dense crowds (>3), V2 S23 AnimalE decoys & S04 edge! */
                        if (!tmp_is_ppl) continue;
                        int ok = 0;
                        if ((nslot == 0 || nslot == 2 || nslot == 3) &&
                            ap->w >= 34 && ap->h >= 34 && dx_c <= 56 && dy_c <= 48) {
                            ok = 1;
                        } else if (pol_prof == (uint32_t)Z8_POL_PROFILE_FOREGROUND &&
                                   nslot == 5 && ap->w >= 18 && ap->h >= 16 &&
                                   dx_c <= 40 && dy_c <= 56 && ap->conf >= 600) {
                            ok = 1;
                        } else if (pol_prof == (uint32_t)Z8_POL_PROFILE_STOCK &&
                                   nslot <= 3 && ap->conf >= 1200 &&
                                   ap->w >= 14 && ap->h >= 14 && dx_c <= 36 && dy_c <= 48) {
                            ok = 1;
                        }
                        if (!ok) continue;
                    }
                    cold_cnt++;
                }
                int take_cand = 0;
                if (unk_prox_mode && tmp_is_ppl) {
                    if (best_slot < 0 || cand_d2 + 100 < best_d2 ||
                        (b1_abs32(cand_d2 - best_d2) <= 100 && scr > best_scr)) {
                        take_cand = 1;
                    }
                } else if (scr > best_scr) {
                    take_cand = 1;
                }
                if (take_cand) {
                    best_scr = scr;
                    best_d2  = cand_d2;
                    best_slot = nslot;
                    b1_copy_words(&best_entry, &tmp, (uint32_t)(sizeof(tmp) / 4u));
                }
            }
            int cold_ok = 1;
            if (allow_nonhuman_cold) {
                cold_ok = (cold_cnt <= 2u);
            } else if (allow_afon_cold) {
                if (pol_prof == (uint32_t)Z8_POL_PROFILE_PEOPLE) {
                    cold_ok = (total_prof_grps == 1u && cold_cnt == 1u);
                } else if (pol_prof == (uint32_t)Z8_POL_PROFILE_STOCK) {
                    cold_ok = (total_prof_grps <= 2u && cold_cnt >= 1u);
                } else {
                    cold_ok = (total_prof_grps <= 3u && cold_cnt >= 1u);
                }
            }
            if (best_slot >= 0 && cold_ok) {
                b1_install_override_entry(pkt, &best_entry, best_slot, io_has_pri, io_pre_slot);
                if (pkt_is_unk) *io_b1_flags |= Z8_AFT1_FFLAG_PART_TIGHTENED;
                if (empty_pri && have_turn_cc) {
                    if (!is_dup_frame && synth_cnt < 127u) synth_cnt++;
                    st->reserved[4] = (st->reserved[4] & ~(0x7Fu << 1)) | ((synth_cnt & 0x7Fu) << 1);
                    return 2;
                }
                return 1;
            }
        }

        if (*io_has_pri && *io_pre_slot < 0 && !st->pol_coast_active && pkt->entries[0].group_id >= 0) {
            int32_t pgid = pkt->entries[0].group_id;
            if (!(pgid < 26 && (quarantined_mask & (1u << (uint32_t)pgid)) != 0u)) {
                for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                    if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE && db->groups[g].group_id == pgid) {
                        int8_t ps = db->groups[g].part_slot[Z8_CAT_UNKNOWN];
                        if (ps >= 0 && (uint32_t)ps < Z8_MAX_PARTS_PER_CAT) {
                            z8_af_subject_entry_t *e0 = &pkt->entries[0];
                            z8_af_subject_part_t *dp = b1_part(e0, 4u);
                            if (b1_extract_db_part_box(&db->banks[Z8_CAT_UNKNOWN].parts[(uint32_t)ps], fw, fh, dp)) {
                                *io_pre_slot = 4;
                                return 1;
                            }
                        }
                        break;
                    }
                }
            }
        }
    }
    return 0;
}

B1_REID_AUX_SECTION static void b1_vip_passthrough_only(
    Z8AfB1State *st, z8_af_subject_packet_t *pkt,
    int32_t fw, int32_t fh, int manual_yield,
    int *io_has_pri, int32_t *io_pre_slot, int32_t *io_final_slot,
    uint8_t *io_pos_src, uint8_t *io_b1_flags
) {
    st->coast_cache.valid = 0u;
    st->coast_start_us    = 0ULL;
    if (manual_yield) {
        *io_b1_flags |= Z8_AFT1_FFLAG_SHADOW_ONLY;
        return;
    }
    if (b1_baremetal_pre_override(st, pkt, fw, fh, 0, io_has_pri, io_pre_slot, io_b1_flags, 1, 0)) {
        *io_final_slot = *io_pre_slot;
        const z8_subject_part_t *vp = (*io_has_pri && *io_pre_slot >= 0 &&
                                       pkt->entries[0].group_id < (int32_t)Z8_MAX_GROUPS)
            ? b1_find_db_part_for_slot(b1_subject_db(), pkt->entries[0].group_id, *io_pre_slot)
            : NULL;
        *io_pos_src = vp ? (uint8_t)(vp->pos_src_mode & 0x0Fu) : (uint8_t)Z8_COORD_SRC_DETECTED;
        b1_dmb_ish();
    }
#ifndef Z8_AF_B1_HOST_TEST
    {
        const z8_subject_db_t *fc_db = b1_subject_db();
        uint32_t fc_fid = (fc_db != NULL && fc_db->frame_id != 0u) ? fc_db->frame_id : pkt->frame_id;
        uint32_t fc_gyro = b1_read_gyro_state();
        int fc_pan = (fc_gyro == Z8_GYRO_STATE_PAN || st->pol_pan_active != 0u);
        if (z8_fc2z_b1_apply(pkt, io_final_slot, fw, fh, fc_fid, fc_pan) != 0u) {
            *io_b1_flags |= Z8_AFT1_FFLAG_WAVE2_APPLIED;
            *io_pos_src = (uint8_t)Z8_COORD_SRC_DETECTED;
        }
    }
#endif
}
#endif

static B1_L5_EYE_SECTION int b1_l5_eye_rescue(
    z8_af_subject_packet_t *pkt,
    int32_t                *io_final_slot,
    int32_t                 fw,
    int32_t                 fh,
    uint32_t                ref_fid,
    int                     pan_now
) {
    if (!pkt || !io_final_slot || *io_final_slot != 0 || fw <= 0 || fh <= 0) return 0;
    z8_af_subject_entry_t *e0 = &pkt->entries[0];
    int is_human_e0 = (e0->subject_type == 0u) ||
                      (e0->subject_type == 1u &&
                       (e0->aux_code == 0u || e0->aux_code == (uint32_t)Z8_CAT_FACE_IND));
    if (!is_human_e0 || e0->group_id < 0) return 0;
    if (e0->face.detect_status == 8u || e0->face.w < 12 || e0->face.h < 12) return 0;

    const volatile z8_fp_l5_eye_mbox_t *src = b1_l5_eye_mbox();
    if (!src) return 0;
    z8_fp_l5_eye_mbox_t snap;
    int got = 0;
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) continue;
        if (src->magic != Z8_FP_L5_EYE_MAGIC) return 0;
        snap.seq      = s1;
        snap.magic    = src->magic;
        snap.frame_id = src->frame_id;
        snap.count    = src->count;
        for (uint32_t k = 0u; k < Z8_FP_L5_EYE_MAX_SLOTS; ++k) {
            snap.entries[k] = src->entries[k];
        }
        if (__atomic_load_n(&src->seq, __ATOMIC_ACQUIRE) == s1) {
            got = (snap.count > 0u && snap.count <= Z8_FP_L5_EYE_MAX_SLOTS) ? 1 : 0;
            break;
        }
    }
    if (!got) return 0;

    (void)pan_now;
    const z8_fp_l5_eye_entry_t *ent = NULL;
    for (uint32_t k = 0u; k < (uint32_t)snap.count; ++k) {
        const z8_fp_l5_eye_entry_t *ce = &snap.entries[k];
        if (ce->gid != e0->group_id) continue;
        if ((ce->flags & (Z8_FP_L5_FL_VALID | Z8_FP_L5_FL_RESCUE_OK)) !=
                (Z8_FP_L5_FL_VALID | Z8_FP_L5_FL_RESCUE_OK)) continue;
        if (ref_fid != 0u && ce->frame_id != 0u) {
            int32_t age = (int32_t)(ref_fid - ce->frame_id);
            if (age < -4 || age > 48) continue;
        }
        ent = ce;
        break;
    }
    if (!ent || ent->eye_dim <= 0) return 0;

    /* Scale CV 384x256 -> AF packet (fw, fh) with live Face (dx, dy) motion compensation */
    int32_t fcx = (int32_t)e0->face.cx, fcy = (int32_t)e0->face.cy;
    int32_t f_w = (int32_t)e0->face.w,  f_h = (int32_t)e0->face.h;
    int32_t nx = ((int32_t)ent->near_cx * fw + 192) / 384;
    int32_t ny = ((int32_t)ent->near_cy * fh + 128) / 256;
    if ((ent->flags & Z8_FP_L5_FL_HAS_FACE_REF) != 0u) {
        int32_t rfx = ((int32_t)ent->face_cx * fw + 192) / 384;
        int32_t rfy = ((int32_t)ent->face_cy * fh + 128) / 256;
        int32_t dx = fcx - rfx, dy = fcy - rfy;
        int32_t adx = (dx < 0) ? -dx : dx, ady = (dy < 0) ? -dy : dy;
        if (adx > (f_w * 5) / 10 + 12 || ady > (f_h * 5) / 10 + 12) return 0;
        nx += dx;
        ny += dy;
    }
    int32_t ew = ((int32_t)ent->eye_dim * fw + 192) / 384;
    int32_t eh = ((int32_t)ent->eye_dim * fh + 128) / 256;
    int32_t fx0 = fcx - (f_w >> 1), fx1 = fx0 + f_w;
    int32_t fy0 = fcy - (f_h >> 1), fy1 = fy0 + f_h;
    int32_t mx = f_w / 10, my = f_h / 10;
    if (nx < fx0 + mx || nx > fx1 - mx || ny < fy0 + my || ny > fy1 - my) return 0;
    if (ent->rot_mode == 0u && ny > fy0 + (f_h * 68) / 100) return 0;

    int32_t fl_w = (fw * 3 + 63) >> 6;
    int32_t fl_h = (fh * 3 + 63) >> 6;
    if (fl_w < 12) fl_w = 12;
    if (fl_h < 12) fl_h = 12;
    if (ew < fl_w) ew = fl_w;
    if (eh < fl_h) eh = fl_h;
    if (ew > (f_w >> 1)) ew = f_w >> 1;
    if (eh > (f_h >> 1)) eh = f_h >> 1;
    if (ew < 12) ew = 12;
    if (eh < 12) eh = 12;

    int is_r = ((ent->flags & Z8_FP_L5_FL_NEAR_RIGHT) != 0u) ? 1 : 0;
    z8_af_subject_part_t *ep = is_r ? &e0->eye_right : &e0->eye_left;
    ep->detect_status = 1u;
    ep->cx            = (int16_t)nx;
    ep->cy            = (int16_t)ny;
    ep->w             = (int16_t)ew;
    ep->h             = (int16_t)eh;
    ep->conf          = 800;
    b1_clamp_part_box(ep, fw, fh);
    *io_final_slot = is_r ? 3 : 2;
    return 1;
}

/* Publish post-B1 lock-free seqlock snapshot ('B1L4', 32 B @ 0x0A11723700) for L4 (0x40DFF990) */
static B1_L5_EYE_SECTION void b1_publish_l4_sync(
    const z8_af_subject_packet_t *pkt,
    int32_t orig_pre_gid,
    int32_t orig_pre_slot,
    const z8_af_subject_part_t *orig_pre_p,
    int32_t final_slot,
    int32_t fw,
    int32_t fh
) {
    volatile z8_b1_l4_sync_mbox_t *mb = b1_l4_sync_mbox();
    if (!mb || !pkt) return;
    int post_has_pri = (final_slot >= 0 && final_slot < 6 &&
                        pkt->entry_count > 0u && pkt->entries[0].priority_inv == 0u);
    const z8_af_subject_entry_t *e0 = post_has_pri ? &pkt->entries[0] : (const z8_af_subject_entry_t *)0;
    const z8_af_subject_part_t  *pp = post_has_pri ? b1_part((z8_af_subject_entry_t *)e0, (uint32_t)final_slot)
                                                   : (const z8_af_subject_part_t *)0;
    if (pp && !b1_part_valid(pp)) {
        post_has_pri = 0;
        e0 = (const z8_af_subject_entry_t *)0;
        pp = (const z8_af_subject_part_t *)0;
    }
    int vetoed   = (orig_pre_slot >= 0 && !post_has_pri);
    int same_grp = (orig_pre_slot >= 0 && orig_pre_gid >= 0 && post_has_pri && e0->group_id == orig_pre_gid);
    int mutated  = vetoed;
    if (!mutated && post_has_pri) {
        if (!same_grp || final_slot != orig_pre_slot || !orig_pre_p ||
            pp->cx != orig_pre_p->cx || pp->cy != orig_pre_p->cy ||
            pp->w  != orig_pre_p->w  || pp->h  != orig_pre_p->h) {
            mutated = 1;
        } else if (same_grp && (final_slot == 2 || final_slot == 3) && b1_is_animal_entry(e0, final_slot)) {
            /* Ensure L4 small-bird downgrades (0x410F4074) also sync confirmed B1 bird eyes */
            mutated = 1;
        }
    }
    uint32_t oslot_enc = (orig_pre_slot >= 0 && orig_pre_slot < 6) ? (uint32_t)orig_pre_slot : Z8_B1_L4_ORIG_SLOT_NONE;
    uint8_t fl = (uint8_t)(Z8_B1_L4_FL_VALID |
                           (mutated  ? Z8_B1_L4_FL_MUTATED  : 0u) |
                           (vetoed   ? Z8_B1_L4_FL_VETOED   : 0u) |
                           (same_grp ? Z8_B1_L4_FL_SAME_GRP : 0u) |
                           (oslot_enc << Z8_B1_L4_ORIG_SLOT_SHIFT));

    z8_b1_l4_sync_mbox_t loc;
    loc.seq        = 0u;
    loc.magic      = Z8_B1_L4_SYNC_MAGIC;
    loc.frame_id   = pkt->frame_id;
    loc.flags      = fl;
    loc.subj_type  = e0 ? (uint8_t)e0->subject_type : 0u;
    loc.aux_code   = e0 ? (uint8_t)e0->aux_code     : 0u;
    loc.final_slot = post_has_pri ? (int8_t)final_slot : (int8_t)-1;
    loc.post_cx    = pp ? pp->cx : 0;
    loc.post_cy    = pp ? pp->cy : 0;
    loc.post_w     = pp ? pp->w  : 0;
    loc.post_h     = pp ? pp->h  : 0;
    loc.pre_cx     = orig_pre_p ? orig_pre_p->cx : 0;
    loc.pre_cy     = orig_pre_p ? orig_pre_p->cy : 0;
    loc.cv_w       = (int16_t)fw;
    loc.cv_h       = (int16_t)fh;

    const uint32_t *lw = (const uint32_t *)&loc;
    volatile uint32_t *dw = (volatile uint32_t *)mb;
    uint32_t s0 = (__atomic_load_n(&mb->seq, __ATOMIC_RELAXED) + 1u) | 1u;
    __atomic_store_n(&mb->seq, s0, __ATOMIC_RELEASE);
    b1_dmb_ishst();
    for (uint32_t k = 1u; k < 8u; ++k) {
        __atomic_store_n(&dw[k], lw[k], __ATOMIC_RELAXED);
    }
    b1_dmb_ishst();
    __atomic_store_n(&mb->seq, s0 + 1u, __ATOMIC_RELEASE);
}

static B1_L5_EYE_SECTION void b1_apply_l4_rec_update(
    volatile uint8_t *rec,
    uint32_t orig_slot,
    uint32_t fslot,
    int32_t scx, int32_t scy, int32_t sw, int32_t sh,
    uint16_t fallback_score
) {
    static const uint8_t k_l4_off[6] = { 0x20u, 0x34u, 0x5Cu, 0x70u, 0x48u, 0x84u };
    static const uint8_t k_l4_sel[6] = { 3u,    4u,    1u,    2u,    5u,    6u    };
    volatile uint8_t *tp = rec + k_l4_off[fslot];
    uint32_t cur_st = *(const volatile uint32_t *)(tp + 0x00u);
    if (cur_st == 0u || cur_st > 3u) {
        *(volatile uint32_t *)(tp + 0x00u) = 2u;
    }
    *(volatile int16_t *)(tp + 0x04u) = (int16_t)scx;
    *(volatile int16_t *)(tp + 0x06u) = (int16_t)scy;
    *(volatile int16_t *)(tp + 0x08u) = (int16_t)sw;
    *(volatile int16_t *)(tp + 0x0Au) = (int16_t)sh;
    if (*(const volatile uint16_t *)(tp + 0x0Cu) == 0u) {
        *(volatile uint16_t *)(tp + 0x0Cu) = fallback_score ? fallback_score : 800u;
    }
    tp[0x0Eu] = 1u;
    *(volatile uint32_t *)(rec + 0x14u) = (uint32_t)k_l4_sel[fslot];
    if (orig_slot < 6u && orig_slot != fslot &&
        (orig_slot == 2u || orig_slot == 3u) && fslot != 2u && fslot != 3u) {
        /* B1 vetoed an eye slot and fell back to Head/Body -> clear stale eye in L4 */
        volatile uint8_t *op = rec + k_l4_off[orig_slot];
        *(volatile uint32_t *)(op + 0x00u) = 0u;
        *(volatile int16_t  *)(op + 0x08u) = 0;
        *(volatile int16_t  *)(op + 0x0Au) = 0;
        op[0x0Eu] = 0u;
    }
}

/* Phase 2 AFX1 single-writer lock-free ring hooks (placed in .reserve_slot_a; 0 B in .ai_ext!) */
#ifdef Z8_AF_B1_HOST_TEST
static volatile Z8DiagAnchor *g_b1_host_diag_anchor = NULL;
void z8_af_b1_set_host_diag_anchor(volatile Z8DiagAnchor *anc) { g_b1_host_diag_anchor = anc; }
static inline const volatile Z8DiagAnchor *b1_diag_anc_ro(void) { return g_b1_host_diag_anchor; }
#else
static inline const volatile Z8DiagAnchor *b1_diag_anc_ro(void) {
    return (const volatile Z8DiagAnchor *)(uintptr_t)Z8_DIAG_ANCHOR_VA;
}
#endif

static B1_AFX1_SECTION void b1_afx1_publish16(uint64_t va, uint32_t fid, const void *loc) {
    volatile uint32_t *dw = (volatile uint32_t *)(uintptr_t)(va + (uint64_t)(fid & (Z8_DIAG_AFX_CAP - 1u)) * 16u);
    const uint32_t *lw = (const uint32_t *)loc;
    __atomic_store_n(&dw[0], 0u, __ATOMIC_RELAXED);
    b1_dmb_ishst();
    __atomic_store_n(&dw[1], lw[1], __ATOMIC_RELAXED);
    __atomic_store_n(&dw[2], lw[2], __ATOMIC_RELAXED);
    __atomic_store_n(&dw[3], lw[3], __ATOMIC_RELAXED);
    b1_dmb_ishst();
    __atomic_store_n(&dw[0], fid, __ATOMIC_RELEASE);
}

static B1_AFX1_B1_SECTION void b1_record_afx1_b1(
    const z8_af_subject_packet_t *pkt,
    uint8_t b1_flags
) {
    const volatile Z8DiagAnchor *anc = b1_diag_anc_ro();
    if (!anc || __atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) != Z8_DIAG_ANCHOR_MAGIC) return;
    if (!__atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_RELAXED)) return;
    uint64_t va = __atomic_load_n(&anc->afx_b1_va, __ATOMIC_ACQUIRE);
    if (!va || !pkt || !pkt->frame_id) return;

    uint32_t fid = pkt->frame_id;
    int8_t vip_id = -1;
    int16_t vip_sc = 0;
    uint8_t fp_st = 0u, bird_fsm = 0u, c2_kind = 0u, ext_flg = 0u;
    uint16_t c2_zm = 0u, c2_cf = 0u;

#if !defined(Z8_AF_B1_HOST_TEST) || defined(Z8_B1_TEST_PRE_OVERRIDE) || defined(Z8_SILICON_EXACT_REPLAY)
    const volatile z8_faceprio_state_t *fp = b1_fp_state_ro();
    if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
        fp_st = (uint8_t)(fp->mode & 3u);
        if (fp->hyst_active_gid >= 0) {
            fp_st |= (1u << 2u);
            if (fp->reid_out.matched_person >= 0 && fp->reid_out.matched_person < 8) {
                vip_id = (int8_t)fp->reid_out.matched_person;
                int32_t s = fp->reid_out.matched_sim_q15;
                vip_sc = (s < -32768) ? -32768 : (s > 32767 ? 32767 : (int16_t)s);
            }
        }
    }
    const volatile z8_fp_dv_mbox_t *dv = b1_dv_mbox_ro();
    if (dv && dv->magic == Z8_FP_DV_MBOX_MAGIC && dv->active) {
        fp_st |= (1u << 3u);
        if (vip_id < 0 && dv->person_idx >= 0 && dv->person_idx < 8) {
            vip_id = (int8_t)dv->person_idx;
            int32_t s = dv->sim_q15;
            vip_sc = (s < -32768) ? -32768 : (s > 32767 ? 32767 : (int16_t)s);
        }
    }
#endif
#ifndef Z8_AF_B1_HOST_TEST
    /* Single base pointer 0x0A1171B000 for BHAF (+0x5000), FC2Z (+0x7700), AC2Z (+0x9000),
     * M1B1 (+0x3400), PLN1 (+0x8780), ZSP1 (+0xA000), CVT1 (+0x2800). */
    const volatile uint8_t *tail = (const volatile uint8_t *)(uintptr_t)0x0A1171B000ULL;
    const volatile uint8_t *bh = tail + 0x5000u;
    const volatile uint8_t *fc = tail + 0x7700u;
    const volatile uint8_t *ac = tail + 0x9000u;
    const volatile uint8_t *m1 = tail + 0x3400u;
    if (*(const volatile uint32_t *)bh == 0x46414842u && *(const volatile uint32_t *)(bh + 0x0Cu)) {
        bird_fsm = bh[0xC0u] & 7u;
        c2_kind  = 1u;
        c2_zm    = *(const volatile uint16_t *)(bh + 0x7Cu);
        if (!c2_zm) c2_zm = 256u;
        c2_cf    = *(const volatile uint16_t *)(bh + 0x76u);
        ext_flg |= (uint8_t)(Z8_DIAG_B1EXT_C2_ACTIVE | ((*(const volatile uint32_t *)(bh + 0x08u) & 1u) << 2u));
    } else if (*(const volatile uint32_t *)fc == 0x5A324346u && *(const volatile uint32_t *)(fc + 0x0Cu)) {
        c2_kind = 2u;
        c2_zm   = *(const volatile uint16_t *)(fc + 0x8Cu);
        if (fc[0x8Au] > 0u) {
            uint16_t es = *(const volatile uint16_t *)(fc + 0xA0u);
            c2_cf = es ? es : *(const volatile uint16_t *)(fc + 0x9Eu);
            if (*(const volatile uint16_t *)(fc + 0x9Cu) & (1u << 4u)) {
                ext_flg |= Z8_DIAG_B1EXT_RESCUE_OR_HOLD;
            }
        }
        ext_flg |= Z8_DIAG_B1EXT_C2_ACTIVE;
    } else if (*(const volatile uint32_t *)ac == 0x5A324341u && *(const volatile uint32_t *)(ac + 0x0Cu)) {
        c2_kind = 4u;
        c2_zm   = *(const volatile uint16_t *)(ac + 0x8Cu);
        if (!c2_zm) c2_zm = 256u;
        if (ac[0x8Au] > 0u) {
            uint16_t es = *(const volatile uint16_t *)(ac + 0xA2u);
            uint16_t hs = *(const volatile uint16_t *)(ac + 0xA0u);
            c2_cf = es ? es : (hs ? hs : *(const volatile uint16_t *)(ac + 0x9Eu));
            if (*(const volatile uint16_t *)(ac + 0x9Cu) & (1u << 4u)) {
                ext_flg |= Z8_DIAG_B1EXT_RESCUE_OR_HOLD;
            }
        }
        ext_flg |= Z8_DIAG_B1EXT_C2_ACTIVE;
    } else if (*(const volatile uint32_t *)m1 == 0x3142314Du && *(const volatile uint32_t *)(m1 + 0x08u)) {
        c2_kind = 3u;
        c2_zm   = 256u;
        c2_cf   = (*(const volatile uint32_t *)(m1 + 0x48u) || *(const volatile uint32_t *)(m1 + 0x4Cu)) ? 800u : 0u;
        ext_flg |= Z8_DIAG_B1EXT_C2_ACTIVE;
    }
    if (c2_zm > 256u) ext_flg |= Z8_DIAG_B1EXT_C2_ZOOM;
    const volatile uint8_t *pl = tail + 0x8780u;
    if (*(const volatile uint32_t *)pl == 0x314E4C50u &&
        *(const volatile uint32_t *)(pl + 0x08u) == fid && pl[0x25u] > 0u) {
        ext_flg |= Z8_DIAG_B1EXT_RESCUE_OR_HOLD;
    }
    const volatile uint8_t *zsp = tail + 0xA000u;
    if (*(const volatile uint32_t *)zsp == 0x3150535Au &&
        (zsp[0x16Au] != 0u || zsp[0x16Cu] != 0u)) {
        ext_flg |= Z8_DIAG_B1EXT_POL_GUARD;
    }
    const volatile uint8_t *cvt = tail + 0x2800u;
    if (*(const volatile uint32_t *)cvt == 0x31545643u &&
        (*(const volatile uint32_t *)(cvt + 0x08u) != 0u || cvt[0x52u] != 0u)) {
        ext_flg |= Z8_DIAG_B1EXT_CVT_ACTIVE;
    }
#endif
    if (vip_id >= 0) ext_flg |= Z8_DIAG_B1EXT_VIP_LOCKED;
    if (b1_flags & Z8_AFT1_FFLAG_WAVE2_APPLIED) ext_flg |= Z8_DIAG_B1EXT_L5_EYE;

    uint8_t fam = 0u;
    if (pkt->entry_count > 0u && pkt->entries[0].priority_inv == 0u) {
        fam = (uint8_t)((pkt->entries[0].subject_type & 0xFu) | ((pkt->entries[0].aux_code & 0xFu) << 4u));
    }

    Z8DiagAfxB1 loc;
    loc.frame_id       = fid;
    loc.vip_score_q15  = vip_sc;
    loc.vip_id         = vip_id;
    loc.fp_state       = fp_st;
    loc.bird_fsm_state = bird_fsm;
    loc.c2_kind        = c2_kind;
    loc.c2_zoom_q8     = c2_zm;
    loc.c2_conf        = c2_cf;
    loc.subj_family    = fam;
    loc.b1_ext_flags   = ext_flg;
    b1_afx1_publish16(va, fid, &loc);
}

static B1_AFX1_SECTION void b1_record_afx1_l4(uint32_t l4_act_flags) {
    const volatile Z8DiagAnchor *anc = b1_diag_anc_ro();
    if (!anc || __atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) != Z8_DIAG_ANCHOR_MAGIC) return;
    if (!__atomic_load_n(&anc->photo_replay_enabled, __ATOMIC_RELAXED)) return;
    uint64_t va = __atomic_load_n(&anc->afx_l4_va, __ATOMIC_ACQUIRE);
    volatile uint8_t *l4_hdr = b1_l4_hdr_buf();
    if (!va || !l4_hdr) return;

    uint32_t fid = *(const volatile uint32_t *)(l4_hdr + 0x04u);
    if (!fid) return;

    static const uint8_t k_sel_off[7] = { 0u, 0x5Cu, 0x70u, 0x20u, 0x34u, 0x48u, 0x84u };
    const volatile uint8_t *rec = l4_hdr + 0x10u;
    int pri_ok = (l4_hdr[0x08u] != 0u && rec[0x08u] == 0u) ? 1 : 0;
    const volatile uint16_t *g4 = b1_l4_grid_rect4();
    uint8_t fl = (uint8_t)((pri_ok ? 1u : 0u) |
                           (l4_act_flags & 6u) |
                           (b1_read_af_in_focus() ? 8u : 0u) |
                           ((g4 != NULL && g4[2] > 2000u && g4[2] < 6600u) ? 16u : 0u));

    Z8DiagAfxL4 loc;
    loc.frame_id = fid;
    loc.l4_scx = 0; loc.l4_scy = 0; loc.l4_sw = 0; loc.l4_sh = 0;
    loc.l4_sel = 0u; loc.l4_flags = fl; loc.l4_score = 0u;
    if (pri_ok) {
        uint32_t sel = *(const volatile uint32_t *)(rec + 0x14u);
        if (sel >= 1u && sel <= 6u) {
            const volatile uint8_t *tp = rec + k_sel_off[sel];
            loc.l4_scx   = *(const volatile int16_t  *)(tp + 0x04u);
            loc.l4_scy   = *(const volatile int16_t  *)(tp + 0x06u);
            loc.l4_sw    = *(const volatile int16_t  *)(tp + 0x08u);
            loc.l4_sh    = *(const volatile int16_t  *)(tp + 0x0Au);
            loc.l4_score = *(const volatile uint16_t *)(tp + 0x0Cu);
            loc.l4_sel   = (uint8_t)sel;
        }
    }
    b1_afx1_publish16(va, fid, &loc);
}

/* Post-memcpy L4 (0x40DFF990 -> 0x0A037D3D50) Sync Core */
static B1_L5_EYE_SECTION uint32_t b1_l4_post_copy_sync_core(void) {
    volatile z8_b1_l4_sync_telem_t *tm = b1_l4_sync_telem();
    if (tm) tm->l4_hook_calls++;

    Z8AfB1State *st = b1_state();
    if (!st || st->magic != Z8_AF_B1_MAGIC || st->version != Z8_AF_B1_VERSION) return 0u;
    uint32_t flg = st->flags;
    if ((flg & Z8_B1_FLAG_SHADOW_ONLY) != 0u) return 0u;
    if (!(flg & Z8_B1_FLAG_STANDALONE_NO_NF)) {
        volatile z8_nf_ctrl_view_t *ctrl = b1_nf_ctrl();
        if (!ctrl ||
            __atomic_load_n(&ctrl->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC ||
            __atomic_load_n(&ctrl->safe_bypass, __ATOMIC_ACQUIRE) != 0u) {
            return 0u;
        }
        uint32_t em = __atomic_load_n(&ctrl->enabled_mask, __ATOMIC_ACQUIRE);
        int mod_on = ((em & Z8_NF_MOD_AF_B1) != 0u && st->enabled != 0u);
        int fp_on  = ((em & Z8_NF_MOD_FACEPRIO) != 0u);
        if (!mod_on && !fp_on) return 0u;
    } else if (st->enabled == 0u) {
        return 0u;
    }

    volatile uint8_t *l4_hdr = b1_l4_hdr_buf();
    const volatile z8_b1_l4_sync_mbox_t *src = b1_l4_sync_mbox();
    if (!l4_hdr || !src) return 0u;
    uint8_t pri_valid = l4_hdr[0x08u];
    uint8_t sec_valid = l4_hdr[0x09u];
    if (!pri_valid && !sec_valid) return 0u;

    z8_b1_l4_sync_mbox_t snap;
    uint32_t *dst_w = (uint32_t *)&snap;
    const volatile uint32_t *src_w = (const volatile uint32_t *)src;
    int got = 0;
    for (uint32_t t = 0u; t < 2u; ++t) {
        uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u || s1 == 0u) break;
        dst_w[0] = s1;
        for (uint32_t k = 1u; k < 8u; ++k) {
            dst_w[k] = __atomic_load_n(&src_w[k], __ATOMIC_RELAXED);
        }
        b1_dmb_ish();
        if (s1 == __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE)) {
            got = 1;
            break;
        }
    }
    if (!got || snap.magic != Z8_B1_L4_SYNC_MAGIC) return 0u;
    if ((snap.flags & (Z8_B1_L4_FL_VALID | Z8_B1_L4_FL_MUTATED)) !=
        (Z8_B1_L4_FL_VALID | Z8_B1_L4_FL_MUTATED)) {
        return 0u;
    }

    uint32_t l4_fid = *(const volatile uint32_t *)(l4_hdr + 0x04u);
    int32_t fid_diff = (int32_t)(l4_fid - snap.frame_id);

    /* Case 1: B1 vetoed Nikon's primary false-positive (exact same frame_id only!) */
    if ((snap.flags & Z8_B1_L4_FL_VETOED) != 0u) {
        if (fid_diff == 0 && pri_valid) {
            volatile uint8_t *rec = l4_hdr + 0x10u;
            l4_hdr[0x08u] = 0u;
            rec[0x08u]    = 1u;
            if (tm) tm->l4_sync_hits++;
            return 6u; /* bit1=mutated, bit2=vetoed */
        }
        return 0u;
    }

    /* Case 2: B1 refined/expanded/led an active Nikon primary record (Z8_B1_L4_FL_SAME_GRP) */
    if ((snap.flags & Z8_B1_L4_FL_SAME_GRP) == 0u || snap.final_slot < 0 || snap.final_slot >= 6) return 0u;
    uint32_t fslot = (uint32_t)snap.final_slot;
    uint32_t orig_slot = ((uint32_t)snap.flags >> Z8_B1_L4_ORIG_SLOT_SHIFT) & 7u;
    if (orig_slot >= 6u) return 0u;
    if (fid_diff != 0 && !(fid_diff == 1 && (fslot == 2u || fslot == 3u))) return 0u;

    int32_t cv_w = (snap.cv_w > 0) ? (int32_t)snap.cv_w : 384;
    int32_t cv_h = (snap.cv_h > 0) ? (int32_t)snap.cv_h : 256;
    if (snap.post_w <= 0 || snap.post_h <= 0) return 0u;

    /* Nikon 0x41057C78 full-sensor readout is 8280 x 5520 (active 8256 x 5504; 8280/384 = 21.5625) */
    int32_t fx_span_w = 8280;
    int32_t fx_span_h = (cv_h <= 220) ? 4658 : 5520;
    const volatile uint16_t *g4 = b1_l4_grid_rect4();
    int is_dx_grid = (g4 != NULL && g4[2] > 2000u && g4[2] < 6600u);
    int32_t span_w = is_dx_grid ? 5400 : fx_span_w;
    int32_t span_h = is_dx_grid ? ((cv_h <= 220) ? 3038 : 3600) : fx_span_h;

    int32_t exp_pre_scx = ((int32_t)snap.pre_cx * span_w + (cv_w >> 1)) / cv_w;
    int32_t exp_pre_scy = ((int32_t)snap.pre_cy * span_h + (cv_h >> 1)) / cv_h;

    static const uint8_t k_l4_off[6] = { 0x20u, 0x34u, 0x5Cu, 0x70u, 0x48u, 0x84u };
    int have_pri_anc = 0;
    int32_t pri_orig_scx = 0, pri_orig_scy = 0;
    int32_t scx = 0, scy = 0, sw = 0, sh = 0;
    int synced_any = 0;

    if (pri_valid) {
        volatile uint8_t *rec = l4_hdr + 0x10u;
        if (rec[0x08u] == 0u) {
            const volatile uint8_t *op = rec + k_l4_off[orig_slot];
            int32_t o_scx = (int32_t)*(const volatile int16_t *)(op + 0x04u);
            int32_t o_scy = (int32_t)*(const volatile int16_t *)(op + 0x06u);
            int32_t o_sw  = (int32_t)*(const volatile int16_t *)(op + 0x08u);
            int32_t o_sh  = (int32_t)*(const volatile int16_t *)(op + 0x0Au);
            uint16_t o_sc = *(const volatile uint16_t *)(op + 0x0Cu);

            int ok_pri = (fid_diff == 0);
            if (!ok_pri && o_sw > 0 && o_sh > 0 &&
                b1_abs32(o_scx - exp_pre_scx) <= 260 && b1_abs32(o_scy - exp_pre_scy) <= 260) {
                ok_pri = 1;
            }
            if (ok_pri) {
                if (!is_dx_grid && o_sw > 0 && o_sh > 0 &&
                    (b1_abs32(o_scx - exp_pre_scx) > 360 || b1_abs32(o_scy - exp_pre_scy) > 360)) {
                    /* DX / 1:1 crop active while grid rect wasn't narrowed */
                    span_w = 5400;
                    span_h = (cv_h <= 220) ? 3038 : 3600;
                }
                sw = b1_clamp32(((int32_t)snap.post_w * span_w + (cv_w >> 1)) / cv_w, 16, 8256);
                sh = b1_clamp32(((int32_t)snap.post_h * span_h + (cv_h >> 1)) / cv_h, 16, 5504);
                if (o_sw > 0 && o_sh > 0) {
                    have_pri_anc = 1;
                    pri_orig_scx = o_scx;
                    pri_orig_scy = o_scy;
                    scx = o_scx + (((int32_t)snap.post_cx - (int32_t)snap.pre_cx) * span_w) / cv_w;
                    scy = o_scy + (((int32_t)snap.post_cy - (int32_t)snap.pre_cy) * span_h) / cv_h;
                } else {
                    scx = ((int32_t)snap.post_cx * span_w + (cv_w >> 1)) / cv_w;
                    scy = ((int32_t)snap.post_cy * span_h + (cv_h >> 1)) / cv_h;
                }
                scx = b1_clamp32(scx, sw >> 1, 8256 - (sw >> 1));
                scy = b1_clamp32(scy, sh >> 1, 5504 - (sh >> 1));
                b1_apply_l4_rec_update(rec, orig_slot, fslot, scx, scy, sw, sh, o_sc);
                synced_any = 1;
            }
        }
    }

    if (sec_valid && fid_diff == 0) {
        if (!synced_any) {
            sw = b1_clamp32(((int32_t)snap.post_w * span_w + (cv_w >> 1)) / cv_w, 16, 8256);
            sh = b1_clamp32(((int32_t)snap.post_h * span_h + (cv_h >> 1)) / cv_h, 16, 5504);
        }
        for (uint32_t i = 0u; i < 12u; ++i) {
            volatile uint8_t *srec = l4_hdr + 0x110u + i * 0x100u;
            if (srec[0x08u] != 0u) continue;
            const volatile uint8_t *sop = srec + k_l4_off[orig_slot];
            int32_t so_scx = (int32_t)*(const volatile int16_t *)(sop + 0x04u);
            int32_t so_scy = (int32_t)*(const volatile int16_t *)(sop + 0x06u);
            int32_t so_sw  = (int32_t)*(const volatile int16_t *)(sop + 0x08u);
            int32_t so_sh  = (int32_t)*(const volatile int16_t *)(sop + 0x0Au);
            uint16_t so_sc = *(const volatile uint16_t *)(sop + 0x0Cu);
            if (so_sw <= 0 || so_sh <= 0) continue;
            int match_sec = have_pri_anc
                ? (b1_abs32(so_scx - pri_orig_scx) <= 64 && b1_abs32(so_scy - pri_orig_scy) <= 64)
                : (b1_abs32(so_scx - exp_pre_scx) <= 180 && b1_abs32(so_scy - exp_pre_scy) <= 180);
            if (!match_sec) continue;
            int32_t sscx = b1_clamp32(so_scx + (((int32_t)snap.post_cx - (int32_t)snap.pre_cx) * span_w) / cv_w,
                                      sw >> 1, 8256 - (sw >> 1));
            int32_t sscy = b1_clamp32(so_scy + (((int32_t)snap.post_cy - (int32_t)snap.pre_cy) * span_h) / cv_h,
                                      sh >> 1, 5504 - (sh >> 1));
            b1_apply_l4_rec_update(srec, orig_slot, fslot, sscx, sscy, sw, sh, so_sc);
            if (!synced_any) { scx = sscx; scy = sscy; }
            synced_any = 1;
            break;
        }
    }

    if (synced_any && tm) {
        tm->l4_sync_hits++;
        tm->l4_last_sens_wh = ((uint32_t)(uint16_t)sw) | (((uint32_t)(uint16_t)sh) << 16);
        if ((fslot == 2u || fslot == 3u) && sh >= (int32_t)Z8_L4_EYE_MIN_L4_DIM) {
            tm->l4_eye_floor_hits++;
        }
    }
    (void)scx; (void)scy;
    return synced_any ? 2u : 0u; /* bit1=b1_mutated */
}

B1_L5_EYE_SECTION void z8_l4_post_copy_sync(void) {
    uint32_t act = b1_l4_post_copy_sync_core();
    b1_record_afx1_l4(act);
}

void z8_hook_b1_on_af_packet(z8_af_subject_packet_t *pkt) {
    Z8AfB1State *st = b1_state();
    if (!st || !pkt) return;
    if (st->magic != Z8_AF_B1_MAGIC || st->version != Z8_AF_B1_VERSION) b1_lazy_init(st);

    int trace_on = (__atomic_load_n(&st->trace_armed, __ATOMIC_ACQUIRE) != 0u);
    z8_af_subject_part_t bird_pre_snap;
    const z8_af_subject_part_t *bird_pre_ptr = NULL;
    if (trace_on) {
        b1_zero_words(&bird_pre_snap, 4u);
        int has_pre = (pkt->entry_count > 0u && pkt->entries[0].priority_inv == 0u);
        int32_t ps = has_pre ? b1_pick_active_slot(&pkt->entries[0]) : -1;
        if (ps >= 0) {
            const z8_af_subject_part_t *pp = b1_part(&pkt->entries[0], (uint32_t)ps);
            b1_copy_words(&bird_pre_snap, pp, 4u);
            bird_pre_ptr = &bird_pre_snap;
            st->last_pre_w = pp->w;
        }
    }
    if (z8_bird_af_packet(pkt)) {
        st->hook_calls++;
        st->last_frame_id    = pkt->frame_id;
        st->last_af_in_focus = b1_read_af_in_focus();
        int has_post = (pkt->entry_count > 0u && pkt->entries[0].priority_inv == 0u);
        int32_t post_slot = has_post ? b1_pick_active_slot(&pkt->entries[0]) : -1;
        if (post_slot >= 0) st->last_post_w = b1_part(&pkt->entries[0], (uint32_t)post_slot)->w;
        if (trace_on) {
            int32_t fw = 384, fh = 256;
            b1_read_frame_dims(&fw, &fh);
            uint32_t gap = st->depth_gap_bins ? (uint32_t)st->depth_gap_bins : 3u;
            uint32_t dg = ((uint32_t)fw & 0xFFFu) | (((uint32_t)fh & 0xFFFu) << 12) | ((gap & 0xFFu) << 24);
            uint8_t man_act = b1_read_manual_active();
            uint32_t meta = ((post_slot >= 0 ? (uint32_t)post_slot : 0xFFu)) |
                            ((uint32_t)Z8_COORD_SRC_DETECTED << 8) |
                            ((uint32_t)Z8_AFT1_FFLAG_WAVE2_APPLIED << 16) |
                            (((uint32_t)(man_act != 0u)) << 24);
            b1_record_aft1_frame(st, pkt, bird_pre_ptr, b1_depth_grid(), meta, dg);
        }
        return;
    }

    st->hook_calls++;
    uint32_t flg = st->flags;
    int mod_on = 1;
    int fp_mod_on = 1;
    if (!(flg & Z8_B1_FLAG_STANDALONE_NO_NF)) {
        volatile z8_nf_ctrl_view_t *ctrl = b1_nf_ctrl();
        if (!ctrl ||
            __atomic_load_n(&ctrl->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC ||
            __atomic_load_n(&ctrl->safe_bypass, __ATOMIC_ACQUIRE) != 0u) {
            st->bypass_disabled++;
            return;
        }
        uint32_t em = __atomic_load_n(&ctrl->enabled_mask, __ATOMIC_ACQUIRE);
        mod_on    = ((em & Z8_NF_MOD_AF_B1) != 0u) ? 1 : 0;
        fp_mod_on = ((em & Z8_NF_MOD_FACEPRIO) != 0u) ? 1 : 0;
    }
    int eff_en = (st->enabled != 0u && mod_on != 0);
    int vip_passthrough = 0;
#if !defined(Z8_AF_B1_HOST_TEST) || defined(Z8_B1_TEST_PRE_OVERRIDE) || defined(Z8_SILICON_EXACT_REPLAY)
    const volatile z8_faceprio_state_t *en_fp = b1_fp_state_ro();
    int enrolling = en_fp && en_fp->magic == Z8_FACEPRIO_STATE_MAGIC &&
                    en_fp->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG];
    if (enrolling) {
        /* Shadow only: keep focus sampling, discard pre-enrollment predictions. */
        eff_en = 0;
        st->coast_cache.valid = 0u;
        st->coast_cache.group_id = st->bias_gid = -1;
        st->coast_start_us = 0;
        st->bias_inited = st->filt_inited = st->pol_coast_active = 0;
        st->reserved[7] &= ~1u;
        st->last_af_in_focus = b1_read_af_in_focus();
    }
    if (!enrolling && !eff_en && fp_mod_on && !(flg & Z8_B1_FLAG_SHADOW_ONLY)) {
        const volatile z8_faceprio_state_t *fp_chk = b1_fp_state_ro();
        if (fp_chk && fp_chk->magic == Z8_FACEPRIO_STATE_MAGIC &&
            fp_chk->mode == Z8_FP_MODE_REID) {
            vip_passthrough = 1;
        }
    }
#else
    (void)fp_mod_on;
#endif
    if (!eff_en && !vip_passthrough && !trace_on) { st->bypass_disabled++; return; }

    int32_t fw = 384, fh = 256;
    b1_read_frame_dims(&fw, &fh);

    uint8_t man_act = b1_read_manual_active();
    uint32_t sw = b1_read_switch_cmd();
    int manual_yield = 0;
    if ((flg & Z8_B1_FLAG_RESPECT_MANUAL) &&
        (man_act || (b1_read_manual_override() == 2u && b1_read_manual_reason() == 2u) || (sw < 16u && (((1u << sw) & 0x24Cu) != 0u)))) {
        manual_yield = 1;
        st->coast_cache.valid = 0u; st->coast_cache.group_id = -1; st->coast_cache.w = 0;
        st->coast_start_us = 0ULL; st->bias_gid = -1;
        st->filt_inited = 0u;
        st->bypass_manual++;
    }

    uint8_t af_lock = b1_read_af_in_focus();
    st->last_af_in_focus = af_lock;

    int is_dup_frame = (pkt->frame_id != 0u && pkt->frame_id == st->last_frame_id);
    st->last_frame_id = pkt->frame_id;

    /* In a custom area the primary is chosen by Nikon. Never substitute a
     * full-frame DB, Direct Vision or coast target for that decision. */
    int custom = z8_setdb_af_area_is_custom(b1_read_photo_af_area_setdb());
    if (custom) vip_passthrough = 0;
    int shadow = (!eff_en || (flg & Z8_B1_FLAG_SHADOW_ONLY) || manual_yield);
    if (shadow && eff_en && !manual_yield) st->shadow_only_calls++;
#ifndef Z8_AF_B1_HOST_TEST
    z8_asy1_bump_b1_funnel((!shadow || (!eff_en && vip_passthrough && !manual_yield)) ? 1 : 0);
#endif

    uint32_t feat = st->feature_mask;
    uint32_t gap = st->depth_gap_bins ? (uint32_t)st->depth_gap_bins : 3u;
    uint32_t dg = ((uint32_t)fw & 0xFFFu) | (((uint32_t)fh & 0xFFFu) << 12) | ((gap & 0xFFu) << 24);
    int32_t min_roi = st->min_roi_px ? (int32_t)st->min_roi_px : 12;
    const z8_pdaf_depth_grid_t *grid = b1_depth_grid();
    uint32_t gyro = b1_read_gyro_state();
    int pan_now = (gyro == Z8_GYRO_STATE_PAN || st->pol_pan_active != 0u);

    uint8_t b1_flags = shadow ? Z8_AFT1_FFLAG_SHADOW_ONLY : 0u;
    int has_pri_hdr = (pkt->entry_count > 0u && pkt->entries[0].priority_inv == 0u);
    int32_t pre_slot = has_pri_hdr ? b1_pick_active_slot(&pkt->entries[0]) : -1;

    if (custom && pre_slot < 0) {
        st->coast_cache.valid = 0u;
        st->coast_cache.group_id = -1;
        st->coast_start_us = 0u;
        st->reserved[7] &= ~1u;
    }

    int32_t orig_pre_gid  = has_pri_hdr ? pkt->entries[0].group_id : -1;
    int32_t orig_pre_slot = pre_slot;
    z8_af_subject_part_t pre_snap;
    b1_zero_words(&pre_snap, 4u);
    const z8_af_subject_part_t *pre_ptr = NULL;
    if (pre_slot >= 0) {
        const z8_af_subject_part_t *pp = b1_part(&pkt->entries[0], (uint32_t)pre_slot);
        b1_copy_words(&pre_snap, pp, 4u);
        pre_ptr = &pre_snap;
        st->last_pre_w = pp->w;
    }

    uint8_t pos_src = 1u;
    const z8_subject_part_t *db_part = (has_pri_hdr && pre_slot >= 0)
        ? b1_find_db_part_for_slot(b1_subject_db(), pkt->entries[0].group_id, pre_slot) : NULL;
    if (db_part) pos_src = (uint8_t)(db_part->pos_src_mode & 0x0Fu);

    int32_t final_slot = pre_slot;
#if !defined(Z8_AF_B1_HOST_TEST) || defined(Z8_B1_TEST_PRE_OVERRIDE) || defined(Z8_SILICON_EXACT_REPLAY)
    if (!eff_en && vip_passthrough) {
        b1_flags = 0u;
        b1_vip_passthrough_only(st, pkt, fw, fh, manual_yield,
                                &has_pri_hdr, &pre_slot, &final_slot, &pos_src, &b1_flags);
        if (final_slot >= 0) st->last_post_w = b1_part(&pkt->entries[0], (uint32_t)final_slot)->w;
        if (!manual_yield) {
            b1_publish_l4_sync(pkt, orig_pre_gid, orig_pre_slot, pre_ptr, final_slot, fw, fh);
        }
        if (trace_on) {
            uint32_t meta = ((final_slot >= 0 ? (uint32_t)final_slot : 0xFFu)) |
                            ((uint32_t)pos_src << 8) | ((uint32_t)b1_flags << 16) |
                            (((uint32_t)(man_act != 0u)) << 24);
            b1_record_aft1_frame(st, pkt, pre_ptr, grid, meta, dg);
        }
        b1_record_afx1_b1(pkt, b1_flags);
        return;
    }
#endif
    int synth_turn_promo = 0;
    if (!shadow) {
#if !defined(Z8_AF_B1_HOST_TEST) || defined(Z8_B1_TEST_PRE_OVERRIDE) || defined(Z8_SILICON_EXACT_REPLAY)
        int pre_ovr_rc = b1_baremetal_pre_override(st, pkt, fw, fh, is_dup_frame,
                                                       &has_pri_hdr, &pre_slot, &b1_flags, 0, custom);
        if (pre_ovr_rc) {
            synth_turn_promo = (pre_ovr_rc == 2 || pre_ovr_rc == 3);
            final_slot = pre_slot;
            db_part = (has_pri_hdr && pre_slot >= 0 && pkt->entries[0].group_id < (int32_t)Z8_MAX_GROUPS)
                ? b1_find_db_part_for_slot(b1_subject_db(), pkt->entries[0].group_id, pre_slot) : NULL;
            pos_src = db_part ? (uint8_t)(db_part->pos_src_mode & 0x0Fu) : (uint8_t)Z8_COORD_SRC_DETECTED;
        }
#endif
        if (has_pri_hdr && pkt->entries[0].group_id == 30) {
            pos_src = (uint8_t)Z8_COORD_SRC_DETECTED;
        }
        int valid_cc_gid = (st->coast_cache.valid != 0u &&
                            st->coast_cache.group_id >= 0 &&
                            st->coast_cache.group_id < (int32_t)Z8_MAX_GROUPS);
        int pol_pan_coast_ok = (st->pol_coast_gid >= 0 && st->pol_coast_gid == st->coast_cache.group_id);
        int b1_occl_fg_now = 0, b1_db_has_human = 0;
        if (pre_slot < 0 && valid_cc_gid) {
            b1_r123_coast_occl_or_human(
                st, grid, b1_subject_db(),
                (int32_t)st->coast_cache.cx, (int32_t)st->coast_cache.cy,
                (int32_t)st->coast_cache.w,  (int32_t)st->coast_cache.h,
                fw, fh, &b1_occl_fg_now, &b1_db_has_human
            );
        }
        int empty_air_vanish = (!b1_occl_fg_now && !b1_db_has_human &&
                                (b1_subject_db() != NULL || grid != NULL));
        uint32_t cc_fam = valid_cc_gid ? b1_classify_coast_family(&st->coast_cache) : (uint32_t)Z8_POL_FAM_OTHER;
        int human_turn_coast_ok = (!pan_now &&
                                   (gyro == Z8_GYRO_STATE_STATIC || gyro == Z8_GYRO_STATE_OFF) &&
                                   valid_cc_gid && cc_fam == (uint32_t)Z8_POL_FAM_PEOPLE &&
                                   (st->coast_cache.w >= 20 || st->coast_cache.h >= 20) &&
                                   st->coast_cache.conf >= 450 &&
                                   b1_abs32((int32_t)st->coast_cache.cx - (fw >> 1)) <= ((fw * 3) >> 4));
        if (pre_slot < 0 && (feat & Z8_B1_FEAT_COAST_REFRESH) &&
            ((st->pol_coast_active && (!pan_now || pol_pan_coast_ok) && valid_cc_gid &&
              (af_lock != 0u || (st->reserved[7] & 1u) != 0u)) ||
             human_turn_coast_ok)) {
            /* (A) Shake- & Pole-Aware Focus-Gated L4 Short-Horizon Coast Refresh + Turnaround Hold */
            st->reserved[4] &= ~(1u << 25);
            if (af_lock != 0u) st->reserved[7] |= 1u;
            uint64_t now_us = b1_now_us();
            if (!st->coast_start_us) st->coast_start_us = now_us;
            uint32_t cap_us = st->coast_cap_us ? st->coast_cap_us : 600000u;
            if (empty_air_vanish && cap_us > 120000u) {
                /* r123: Person vanished into empty air (no foreground occluder, 0 live human
                 * groups in SubjectDb) -> cap synthetic coast to 120 ms instead of 450..600 ms! */
                cap_us = 120000u;
            }
            if (pan_now && cap_us > 220000u) cap_us = 220000u;
            if (!af_lock) {
                uint32_t cvstk_u = (st->reserved[6] >> 24) & 0xFFu;
                int active_occl_coast = (st->pol_coast_active != 0u && pol_pan_coast_ok && cvstk_u >= 3u);
                uint32_t unlocked_cap = (human_turn_coast_ok || active_occl_coast) ? 450000u : 150000u;
                if (cap_us > unlocked_cap) cap_us = unlocked_cap;
            }
            /* Empty scene: shorten unsupported prediction. Never extend a cap. */
            if ((feat >> 31) && cc_fam == (uint32_t)Z8_POL_FAM_PEOPLE && empty_air_vanish && !af_lock && cap_us > 80000u)
                cap_us = 80000u;
            cap_us = b1_part_cap_r137(feat, st->coast_cache.active_slot, cap_us);
            if (cap_us > Z8_B1_COAST_HARD_CAP_US) cap_us = Z8_B1_COAST_HARD_CAP_US;
            if (now_us >= st->coast_start_us && (now_us - st->coast_start_us) > (uint64_t)cap_us) {
                /* Stop emitting synthetic coast boxes after cap_us, while preserving coast_cache
                 * location & coast_start_us for up to 1.5 s turnaround re-lock (Gate 2 Phase C)! */
                st->coast_cache.valid = 0u;
                st->pol_coast_active  = 0u;
                st->filt_inited       = 0u;
                st->reserved[7]      &= ~1u;
                st->coast_cap_releases++;
            } else {
                int32_t prior_bin_c = b1_resolve_prior_bin(st);

                int32_t ncx = st->coast_cache.cx, ncy = st->coast_cache.cy;
                if (st->pol_coast_active != 0u && pol_pan_coast_ok &&
                    st->pol_pred_cx_q12 > 0 && st->pol_pred_cy_q12 > 0) {
                    if (st->filt_inited) {
                        int32_t dqx = (int32_t)st->pol_pred_cx_q12 - (int32_t)st->vel_x_q8;
                        int32_t dqy = (int32_t)st->pol_pred_cy_q12 - (int32_t)st->vel_y_q8;
                        ncx += (dqx * fw) >> 12;
                        ncy += (dqy * fh) >> 12;
                    } else {
                        ncx = ((int32_t)st->pol_pred_cx_q12 * fw) >> 12;
                        ncy = ((int32_t)st->pol_pred_cy_q12 * fh) >> 12;
                    }
                }

                /* With evidence of foreground occlusion, bound extrapolation
                 * from the last observed point before testing reappearance. */
                if ((feat >> 31) && !pan_now && !af_lock && b1_occl_fg_now &&
                    pol_pan_coast_ok && st->pol_coast_active) {
                    int32_t dx = st->coast_cache.w > 12 ? st->coast_cache.w : 12;
                    int32_t dy = st->coast_cache.h > 12 ? st->coast_cache.h : 12;
                    ncx = b1_clamp32(ncx, st->coast_cache.cx-dx, st->coast_cache.cx+dx);
                    ncy = b1_clamp32(ncy, st->coast_cache.cy-dy, st->coast_cache.cy+dy);
                }
                int32_t re_gid = -1;
                uint32_t re_slot = 0u, re_aux = 0u;
                z8_af_subject_part_t re_part;
                int re_hit = (st->coast_cache.active_slot == 2u || st->coast_cache.active_slot == 3u)
                    ? b1_find_reemerged_same_depth_group(
                        b1_subject_db(), grid, st->coast_cache.group_id, cc_fam,
                        ncx, ncy, fw, fh, prior_bin_c, &re_gid, &re_slot, &re_part, &re_aux)
                    : 0;

                uint32_t n = pkt->entry_count;
                if (n < 32u) {
                    if (n) b1_copy_words(&pkt->entries[n], &pkt->entries[0], (uint32_t)(sizeof(z8_af_subject_entry_t) / 4u));
                    pkt->entry_count = n + 1u;
                }
                z8_af_subject_entry_t *e0 = &pkt->entries[0];
                b1_clear_all_parts(e0);
                uint32_t cslot;
                z8_af_subject_part_t *cp;
                if (re_hit) {
                    e0->group_id = re_gid; e0->priority_inv = 0u;
                    e0->subject_type = 1u; /* Stock ROM Animal/Bird */
                    e0->aux_code = (st->coast_cache.subject_type == 1u &&
                                    (st->coast_cache.aux_code == 1u || st->coast_cache.aux_code == 2u))
                                 ? st->coast_cache.aux_code : re_aux;
                    cslot = (re_slot < 6u) ? re_slot : 0u;
                    cp = b1_part(e0, cslot);
                    b1_copy_words(cp, &re_part, 4u);
                    b1_clamp_part_box(cp, fw, fh);
                } else {
                    e0->group_id = st->coast_cache.group_id; e0->priority_inv = 0u;
                    e0->subject_type = st->coast_cache.subject_type; e0->aux_code = st->coast_cache.aux_code;
                    cslot = (st->coast_cache.active_slot < 6u) ? st->coast_cache.active_slot : 0u;
                    cp = b1_part(e0, cslot);
                    cp->detect_status = 1u;
                    cp->cx = (int16_t)ncx; cp->cy = (int16_t)ncy;
                    cp->w = st->coast_cache.w; cp->h = st->coast_cache.h; cp->conf = st->coast_cache.conf;
                    b1_clamp_part_box(cp, fw, fh);
                }

                if (!re_hit && (feat & Z8_B1_FEAT_DEPTH_SHRINK) != 0u && grid != NULL) {
                    int32_t prior_bin = prior_bin_c;
                    if (prior_bin >= 0) {
                        z8_b1_depth_stats_t cds;
                        uint16_t ctwig = 0u;
                        uint8_t  coside = 0u;
                        if (b1_analyze_box_ex(grid, cp, dg, prior_bin, 18u, &cds, &ctwig, &coside)) {
                            uint32_t cv = cds.valid_cnt ? (uint32_t)cds.valid_cnt : 1u;
                            uint32_t pv = 0u, ps = 0u, po = 0u, pbg = 0u;
                            b1_probe_box_cells(grid, cp->cx, cp->cy, cp->w, cp->h, fw, fh, prior_bin, &pv, &ps, &po, &pbg);
                            uint32_t ev = 0u, es = 0u, eo = 0u, ebg = 0u;
                            b1_probe_exact_roi(grid, cp->cx, cp->cy, cp->w, cp->h, fw, fh, prior_bin, &ev, &es, &eo, &ebg);
                            uint32_t cvstk = (st->reserved[6] >> 24) & 0xFFu;
                            int cp_occluded = (af_lock != 0u || cvstk >= 3u) &&
                                              (cds.near_bin < 0 || cds.near_bin <= prior_bin - 3 ||
                                               ctwig * 100u >= 18u * cv ||
                                               (pv > 0u && po * 100u >= 22u * pv));
                            int cp_bg_wall  = (cvstk >= 3u &&
                                               ((pv > 0u && ps == 0u && pbg * 100u >= 65u * pv) ||
                                                (ev > 0u && es == 0u && ebg > 0u)));
                            uint32_t e0_cfam = b1_classify_entry_family(e0->subject_type, e0->aux_code, (int32_t)cslot, e0->group_id);
                            if (cp_occluded || cp_bg_wall) {
                                int is_q12 = b1_is_q12_grid(grid, fw, fh);
                                z8_af_subject_part_t sbox;
                                b1_copy_words(&sbox, cp, 4u);
                                int16_t min_sw = (e0_cfam == (uint32_t)Z8_POL_FAM_ANIMAL) ? 148 : 112;
                                int16_t min_sh = (e0_cfam == (uint32_t)Z8_POL_FAM_ANIMAL) ? 108
                                               : ((e0_cfam == (uint32_t)Z8_POL_FAM_VEHICLE) ? 60 : 80);
                                if (sbox.w < min_sw) sbox.w = min_sw;
                                if (sbox.h < min_sh) sbox.h = min_sh;
                                b1_clamp_part_box(&sbox, fw, fh);
                                uint8_t sc0 = 0u, sc1 = 0u, sr0 = 0u, sr1 = 0u;
                                b1_span_cells(sbox.cx, sbox.w, grid->origin_x, grid->cell_w, fw, 37, is_q12, &sc0, &sc1);
                                b1_span_cells(sbox.cy, sbox.h, grid->origin_y, grid->cell_h, fh, 25, is_q12, &sr0, &sr1);
                                uint8_t lc0 = 0u, lc1 = 0u, lr0 = 0u, lr1 = 0u, los = 0u;
                                int32_t c_fg_lo = cp_occluded ? (prior_bin - 1) : (prior_bin - 2);
                                if (b1_find_clean_2d_lobe(grid, sc0, sc1, sr0, sr1,
                                                          c_fg_lo, prior_bin + 2, prior_bin - 3, prior_bin + 4,
                                                          2u, 5u, &lc0, &lc1, &lr0, &lr1, &los)) {
                                    z8_b1_depth_stats_t sds;
                                    b1_zero_words(&sds, (uint32_t)(sizeof(sds) / 4u));
                                    sds.fg_col0 = lc0; sds.fg_col1 = lc1;
                                    sds.fg_row0 = lr0; sds.fg_row1 = lr1;

                                    /* A depth-led coast must not enlarge a tiny eye onto
                                     * a disconnected foreground lobe. Validate a copy. */
                                    int guard_eye = (feat & (1u << 30)) && (cslot == 2u || cslot == 3u);
                                    if (!guard_eye) b1_copy_words(cp, &sbox, 4u);
                                    z8_af_subject_part_t proposal = sbox;
                                    if (b1_apply_fg_box(grid, &sds, fw, fh, 8, los, &proposal) &&
                                        (!guard_eye ||
                                         (proposal.w <= 2 * st->coast_cache.w &&
                                          proposal.h <= 2 * st->coast_cache.h &&
                                          b1_abs32(proposal.cx - ncx) <= min_roi &&
                                          b1_abs32(proposal.cy - ncy) <= min_roi))) {
                                        *cp = proposal;
                                        b1_clamp_part_box(cp, fw, fh);
                                        st->depth_shrink_hits++;
                                        b1_flags |= Z8_AFT1_FFLAG_DEPTH_SHRUNK;
                                    }
                                } else if (cp_bg_wall) {
                                    /* Prevent coast drift onto far background wall (z>=prior+4) by snapping back to last anchor */
                                    cp->cx = st->coast_cache.cx;
                                    cp->cy = st->coast_cache.cy;
                                    b1_clamp_part_box(cp, fw, fh);
                                }
                            } else if (cslot != 2u && cslot != 3u && cds.bimodal &&
                                       ((af_lock != 0u && (cds.far_cnt * 100u >= 35u * cv || ctwig >= 2u)) ||
                                        (cslot == 0u && e0_cfam == (uint32_t)Z8_POL_FAM_PEOPLE && !pan_now && gyro == Z8_GYRO_STATE_STATIC &&
                                         cp->w >= 64 && cp->h >= 70 && cp->conf < 650 &&
                                         cds.gap_bins >= 6u && cds.far_cnt * 100u >= 35u * cv))) {
                                if (b1_apply_fg_box(grid, &cds, fw, fh, min_roi, coside, cp)) {
                                    b1_clamp_part_box(cp, fw, fh);
                                    st->depth_shrink_hits++;
                                    b1_flags |= Z8_AFT1_FFLAG_DEPTH_SHRUNK;
                                }
                            }
                        }
                    }
                }

                if (now_us) pkt->timestamp = now_us;
                final_slot = (int32_t)cslot;
                st->coast_refresh_hits++; b1_flags |= Z8_AFT1_FFLAG_COAST_REFRESHED;
            }
        } else if (pre_slot < 0) {
            st->reserved[4] &= ~(1u << 25);
            if (st->coast_cache.valid != 0u) st->coast_start_us = 0ULL;
            if (pan_now && !st->pol_coast_active) {
                st->coast_cache.valid = 0u; st->filt_inited = 0u; st->reserved[7] &= ~1u;
            }
#ifndef Z8_AF_B1_HOST_TEST
            {
                const z8_subject_db_t *bh_db = b1_subject_db();
                uint32_t bh_fid = (bh_db != NULL && bh_db->frame_id != 0u) ? bh_db->frame_id : pkt->frame_id;
                if (z8_fc2z_b1_apply(pkt, &final_slot, fw, fh, bh_fid, pan_now) != 0u) {
                    b1_flags |= Z8_AFT1_FFLAG_WAVE2_APPLIED;
                    pos_src = (uint8_t)Z8_COORD_SRC_DETECTED;
                }
            }
#endif
        } else {
            if (!synth_turn_promo) st->coast_start_us = 0ULL;
            z8_af_subject_entry_t *e0 = &pkt->entries[0];
            z8_af_subject_part_t orig_head;
            b1_copy_words(&orig_head, &e0->head, 4u);

            /* Unshadow RiderHelmet (slot 5) from larger VehicleMain (slot 1) while preserving parent clamp
             * ONLY when the helmet spans >= 14x14 px (> 1.3x PDAF grid cell), avoiding single-cell DPDD noise! */
            if ((feat & Z8_B1_FEAT_PART_TIGHTEN) != 0u &&
                pre_slot == 1 &&
                ((e0->subject_type == 2u && e0->aux_code == 5u) ||
                 (e0->subject_type == 3u && e0->aux_code == (uint32_t)Z8_CAT_RIDER_HELMET)) &&
                b1_part_valid(&e0->body) &&
                e0->body.w >= 14 && e0->body.h >= 14) {
                e0->face.detect_status     = 8u;
                e0->head.detect_status     = 8u;
                e0->body_alt.detect_status = 8u;
                final_slot = 5;
                db_part = b1_find_db_part_for_slot(b1_subject_db(), e0->group_id, 5);
                if (db_part) pos_src = (uint8_t)(db_part->pos_src_mode & 0x0Fu);
                st->part_tighten_hits++;
                b1_flags |= Z8_AFT1_FFLAG_PART_TIGHTENED;
            }

            /* (B) Wave 2 Core 2 Seqlock Mailbox (Eye Refinement) */
            int w2_eye_applied = 0;
            if (feat & Z8_B1_FEAT_WAVE2_MBOX) {
                const volatile z8_b1_wave2_mbox_t *src = &st->wave2_mbox;
                z8_b1_wave2_mbox_t mb;
                int ok = 0;
                for (uint32_t t = 0u; t < 2u; ++t) {
                    uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
                    if ((s1 & 1u) || !s1) break;
                    b1_copy_words(&mb, (const void *)(uintptr_t)src, (uint32_t)(sizeof(mb) / 4u));
                    b1_dmb_ish();
                    if (s1 == __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE)) {
                        ok = 1; break;
                    }
                }
                /* Stage 4: reject stale Wave 2 mailbox if Loader is quiescing or SLOT3_EPOCH moved */
                if (ok) {
                    volatile Z8AiHubState *w2_hub = b1_ai_hub();
                    if (w2_hub && __atomic_load_n(&w2_hub->magic, __ATOMIC_ACQUIRE) == Z8_AI_HUB_MAGIC) {
                        volatile Z8AiResGuardState *w2_rg = z8_ai_rg_state();
                        uint32_t w2_lq = __atomic_load_n(
                            &w2_hub->router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_SEQ_CST);
                        uint32_t w2_cur_ep = __atomic_load_n(
                            &w2_hub->router_reserved[Z8_AI_ROUTER_RES_SLOT3_EPOCH], __ATOMIC_SEQ_CST);
                        uint32_t w2_pub_ep = __atomic_load_n(&w2_rg->wave2_pub_epoch, __ATOMIC_ACQUIRE);
                        if (w2_lq != 0u || (w2_cur_ep != 0u && w2_pub_ep != w2_cur_ep)) {
                            uint32_t sd = __atomic_load_n(&w2_rg->stale_result_dropped, __ATOMIC_RELAXED);
                            __atomic_store_n(&w2_rg->stale_result_dropped, sd + 1u, __ATOMIC_RELAXED);
                            ok = 0;
                        }
                    }
                }
                const z8_subject_db_t *w2_db = b1_subject_db();
                uint32_t ref_fid = (w2_db != NULL && w2_db->frame_id != 0u) ? w2_db->frame_id : pkt->frame_id;
                int32_t w2_age = ok ? (int32_t)(ref_fid - mb.frame_id) : 1000;
                if (ok && mb.group_id == e0->group_id && w2_age >= -2 && w2_age <= 12) {
                    if ((mb.flags & Z8_B1_W2_FLAG_EYE_VALID) && mb.eye_w > 0 && mb.eye_h > 0 &&
                        !pan_now && gyro == Z8_GYRO_STATE_STATIC && w2_age <= ((feat >> 31) ? 2 : 4)) {
                        uint32_t eslot = (mb.flags & Z8_B1_W2_FLAG_RIGHT_EYE) ? 3u : 2u;
                        z8_af_subject_part_t *ep = b1_part(e0, eslot);
                        uint32_t r1w = st->reserved[1];
                        uint32_t ps  = b1_get_byte(st->filt_y_q8, 0u);
                        int eye_moving = (st->bias_gid == e0->group_id && (ps == 2u || ps == 3u) &&
                                          (b1_abs32((int32_t)(int8_t)r1w) + b1_abs32((int32_t)(int8_t)(r1w >> 8))) >= 3);
                        int spatial_ok = !b1_part_valid(ep) ||
                            ((uint32_t)((int32_t)mb.eye_cx - (int32_t)ep->cx + 10) <= 20u &&
                             (uint32_t)((int32_t)mb.eye_cy - (int32_t)ep->cy + 10) <= 20u);
                        if (!eye_moving && spatial_ok) {
                            int32_t fl_w = (fw * 3 + 63) >> 6, fl_h = (fh * 3 + 63) >> 6;
                            ep->detect_status = 1u; ep->cx = mb.eye_cx; ep->cy = mb.eye_cy;
                            ep->w = (int16_t)((mb.eye_w < fl_w) ? fl_w : mb.eye_w);
                            ep->h = (int16_t)((mb.eye_h < fl_h) ? fl_h : mb.eye_h);
                            ep->conf = (int32_t)mb.eye_conf_q15;
                            b1_clamp_part_box(ep, fw, fh);
                            final_slot = (int32_t)eslot;
                            w2_eye_applied = 1;
                            st->wave2_eye_hits++; b1_flags |= Z8_AFT1_FFLAG_WAVE2_APPLIED;
                        }
                    }
                }
            }

            int bh_skip_shrink = 0;
#ifndef Z8_AF_B1_HOST_TEST
            {
                const z8_subject_db_t *bh_db2 = b1_subject_db();
                uint32_t bh_fid2 = (bh_db2 != NULL && bh_db2->frame_id != 0u) ? bh_db2->frame_id : pkt->frame_id;
                uint32_t fc_ret = z8_fc2z_b1_apply(pkt, &final_slot, fw, fh, bh_fid2, pan_now);
                if (fc_ret != 0u) {
                    b1_flags |= Z8_AFT1_FFLAG_WAVE2_APPLIED;
                    if ((fc_ret & 0x10u) != 0u) bh_skip_shrink = 1;
                }
            }
#endif
            /* Layer B: Zero-cost LAND5 verified real-eye AF rescue when Face has no active eye
             * (e.g. glasses occlusion or temple false-eye suppressed in Hook A0). */
            if (final_slot == 0) {
                const z8_subject_db_t *l5_db = b1_subject_db();
                uint32_t l5_fid = (l5_db != NULL && l5_db->frame_id != 0u) ? l5_db->frame_id : pkt->frame_id;
                if (b1_l5_eye_rescue(pkt, &final_slot, fw, fh, l5_fid, pan_now)) {
                    b1_flags |= Z8_AFT1_FFLAG_WAVE2_APPLIED;
                    bh_skip_shrink = 1;
                }
            }

            if (final_slot >= 0) {
                uint32_t s = (uint32_t)final_slot;
                uint32_t e0_fam = b1_classify_entry_family(e0->subject_type, e0->aux_code, (int32_t)s, e0->group_id);
                int is_eye = (s == 2u || s == 3u);
                int is_helmet = b1_is_rider_helmet(e0, s);
                int is_veh_main = b1_is_veh_main_slot(e0, s);
                int is_prec_slot = (is_eye || is_helmet);
                z8_af_subject_part_t *sp = b1_part(e0, s);

                /* Single-NPU / non-BHAF Bird/Animal Tiny-Eye 14x14 PDAF Floor:
                 * When BHAF did not already expand the eye (e.g. single-NPU Stock mode or host),
                 * expand head-corroborated bird/animal eyes (face.conf >= 750) to >= 14x14 CV px
                 * (~302x302 sensor px >= 0xC0) so L4 0x40E094E0 never drops eye PDAF! */
                if (!bh_skip_shrink && is_eye && e0_fam == (uint32_t)Z8_POL_FAM_ANIMAL &&
                    (feat & Z8_B1_FEAT_PART_TIGHTEN) != 0u && b1_part_valid(sp) &&
                    b1_part_valid(&e0->face) && e0->face.conf >= 750) {
                    int32_t fl_w = b1_bird_eye_floor_w(fw);
                    int32_t fl_h = b1_bird_eye_floor_h(fh);
                    if (sp->w < fl_w || sp->h < fl_h) {
                        if (sp->w < fl_w) sp->w = (int16_t)fl_w;
                        if (sp->h < fl_h) sp->h = (int16_t)fl_h;
                        b1_clamp_part_box(sp, fw, fh);
                        st->part_tighten_hits++;
                        b1_flags |= Z8_AFT1_FFLAG_PART_TIGHTENED;
                    }
                    bh_skip_shrink = 1;
                }

                const z8_af_subject_part_t *lead_par = NULL;
                if (is_eye) {
                    lead_par = b1_part_valid(&e0->face) ? &e0->face : (b1_part_valid(&e0->head) ? &e0->head : NULL);
                } else if (is_helmet && s == 5u && b1_part_valid(&orig_head)) {
                    lead_par = &orig_head;
                }

                const z8_subject_db_t *cur_db = b1_subject_db();
                uint32_t ref_kind = b1_part_valid(&e0->face) ? 1u : (b1_part_valid(&orig_head) ? 2u : 3u);
                const z8_af_subject_part_t *ref_anc = (ref_kind == 1u) ? &e0->face
                    : ((ref_kind == 2u) ? &orig_head : sp);
                int32_t cur_ref_x = b1_clamp32(ref_anc->cx, 0, 4095);
                int32_t cur_ref_y = b1_clamp32(ref_anc->cy, 0, 4095);
                uint32_t prev_r7  = st->reserved[7];
                uint32_t prev_ref_kind = (prev_r7 >> 2) & 3u;
                int same_ref_kind = (prev_ref_kind == 0u || prev_ref_kind == ref_kind);
                int have_prev_ref = (st->bias_gid == e0->group_id && e0->group_id >= 0 &&
                                     ((prev_r7 & 2u) != 0u) && same_ref_kind);
                int32_t prev_ref_x = (int32_t)((prev_r7 >> 8) & 0xFFFu);
                int32_t prev_ref_y = (int32_t)((prev_r7 >> 20) & 0xFFFu);
                uint32_t ref_dxy = ((uint32_t)(uint16_t)(int16_t)(cur_ref_x - prev_ref_x)) |
                                   (((uint32_t)(uint16_t)(int16_t)(cur_ref_y - prev_ref_y)) << 16);

                int slot_switched_ref = 0;
                if (st->bias_gid != e0->group_id || b1_get_byte(st->filt_y_q8, 0u) != s) {
                    int same_gid = (st->bias_gid == e0->group_id && e0->group_id >= 0);
                    int keep_p = (s != 4u);
                    int keep_v = (same_gid && have_prev_ref && s != 4u);
                    b1_reset_temporal(st, grid, cur_db, e0, &orig_head, sp, fw, fh, e0->group_id, s, keep_p, keep_v);
                    if (keep_v) slot_switched_ref = 1;
                }
                if (!is_dup_frame && e0_fam != (uint32_t)Z8_POL_FAM_OTHER) {
                    st->reserved[7] = (st->reserved[7] & 1u) | 2u | (ref_kind << 2) |
                                      (((uint32_t)cur_ref_x & 0xFFFu) << 8) |
                                      (((uint32_t)cur_ref_y & 0xFFFu) << 20);
                }

                if (!is_dup_frame && (feat & Z8_B1_FEAT_DEPTH_SHRINK) != 0u && grid != NULL) {
                    int moving_cam = (pan_now || gyro != Z8_GYRO_STATE_STATIC);
                    b1_update_subj_depth_q4(st, grid, cur_db, e0, &orig_head, sp, s, dg, af_lock, moving_cam);
                }
                int32_t prior_bin = b1_resolve_prior_bin(st);
                uint32_t subj_vstk = (st->reserved[6] >> 24) & 0xFFu;

                /* (C) Unified Kinematic Feedforward + PDAF Reversal Brake + Cranial Clamp + Damper + Bias
                 *     (Skipped for Direct-Vision group_id == 30 to avoid 14 Hz vs 120 Hz staircase pan spikes!) */
                if ((feat & Z8_B1_FEAT_BIAS_CANCEL) != 0u && e0->group_id != 30) {
                    int b_hit = 0;
                    int is_static_calm = (gyro == Z8_GYRO_STATE_STATIC && !pan_now);
                    uint32_t pol_fam_e = b1_get_byte(st->filt_y_q8, 24u);
                    int is_people = (e0_fam == (uint32_t)Z8_POL_FAM_PEOPLE) ||
                                    (e0_fam == (uint32_t)Z8_POL_FAM_OTHER && pol_fam_e == (uint32_t)Z8_POL_FAM_PEOPLE);
                    int suppress_lead = (e0_fam == (uint32_t)Z8_POL_FAM_OTHER && pol_fam_e == (uint32_t)Z8_POL_FAM_PEOPLE);
                    int is_dyn_head = (s == 0u && ((is_people && grid != NULL && prior_bin >= 1 && sp->w <= 64 &&
                                                    !b1_has_overlapping_other_subj(cur_db, e0->group_id, sp)) ||
                                                   (e0_fam == (uint32_t)Z8_POL_FAM_ANIMAL && sp->w <= 48 &&
                                                    grid != NULL && prior_bin >= 0)));
                    int do_veh_lead = (is_veh_main && pan_now);
                    int have_par_vel = (have_prev_ref && lead_par != NULL && ref_anc == lead_par);
                    uint32_t em = ((uint32_t)(is_dup_frame != 0)) |
                                  ((uint32_t)(is_static_calm != 0) << 1) |
                                  ((uint32_t)(pos_src == (uint8_t)Z8_COORD_SRC_PREDICTED) << 2) |
                                  ((uint32_t)(is_people != 0) << 3) |
                                  ((uint32_t)((is_prec_slot || do_veh_lead) != 0) << 4) |
                                  ((uint32_t)(is_dyn_head != 0) << 5) |
                                  ((uint32_t)(suppress_lead != 0) << 6) |
                                  ((uint32_t)((gyro == Z8_GYRO_STATE_PAN) != 0) << 7) |
                                  ((uint32_t)(slot_switched_ref != 0) << 8) |
                                  ((uint32_t)(have_par_vel != 0) << 9);

                    if (is_prec_slot) {
                        if (!w2_eye_applied) {
                            b_hit = b1_motion_lead_step(st, cur_db, e0, &orig_head, sp, lead_par, db_part, grid, pkt->frame_id,
                                                        em, ref_dxy, fw, fh, e0_fam, prior_bin);
                            if (!b_hit && is_people && is_static_calm) {
                                b_hit = b1_low_snr_jitter_damper(st, e0, db_part, s, sp, is_dup_frame);
                            } else if (b_hit && !is_dup_frame) {
                                st->reserved[4] &= ~1u;
                            }
                        }
                    } else {
                        int run_lead = (is_dyn_head || do_veh_lead);
                        if (!run_lead && !is_dup_frame) {
                            st->reserved[2] &= 0xFF000000u;
                            st->reserved[4] &= ~(1u << 25);
                        }
                        int lead_hit = run_lead
                            ? b1_motion_lead_step(st, cur_db, e0, &orig_head, sp, NULL, db_part, grid, pkt->frame_id,
                                                  em, ref_dxy, fw, fh, e0_fam, prior_bin)
                            : 0;
                        if (lead_hit) {
                            b_hit = 1;
                            st->bias_x_q8 = 0; st->bias_y_q8 = 0; st->bias_inited = 0u;
                            st->filt_y_q8 = b1_set_byte(st->filt_y_q8, 8u, 0u);
                            st->reserved[4] &= ~1u;
                        } else if (pan_now) {
                            st->bias_x_q8 = 0; st->bias_y_q8 = 0; st->bias_inited = 0u;
                            st->filt_y_q8 = b1_set_byte(st->filt_y_q8, 8u, 0u);
                            st->reserved[4] &= ~1u;
                        } else if (db_part && !(db_part->expired_flag | db_part->stale_flag)) {
                            int det = (pos_src == (uint8_t)Z8_COORD_SRC_DETECTED);
                            uint32_t det_cnt = b1_get_byte(st->filt_y_q8, 8u);
                            if (det && !is_dup_frame && db_part->det_w > 0 && db_part->trk_w > 0) {
                                int32_t ex = b1_clamp32((int32_t)db_part->det_cx - (int32_t)db_part->trk_cx, -8, 8) * 256;
                                int32_t ey = b1_clamp32((int32_t)db_part->det_cy - (int32_t)db_part->trk_cy, -8, 8) * 256;
                                st->bias_x_q8 = st->bias_inited ? ((3 * st->bias_x_q8 + ex) >> 2) : ex;
                                st->bias_y_q8 = st->bias_inited ? ((3 * st->bias_y_q8 + ey) >> 2) : ey;
                                st->bias_inited = 1u;
                                if (det_cnt < 255u) det_cnt++;
                                st->filt_y_q8 = b1_set_byte(st->filt_y_q8, 8u, det_cnt);
                            } else if (pos_src == (uint8_t)Z8_COORD_SRC_TRACKED && st->bias_inited && det_cnt >= 2u) {
                                int32_t sx = b1_round_q8(st->bias_x_q8);
                                int32_t sy = b1_round_q8(st->bias_y_q8);
                                if (sx || sy) {
                                    sp->cx = (int16_t)(sp->cx + sx);
                                    sp->cy = (int16_t)(sp->cy + sy);
                                    b_hit = 1;
                                }
                            }
                            if (is_people && is_static_calm && b1_low_snr_jitter_damper(st, e0, db_part, s, sp, is_dup_frame)) {
                                b_hit = 1;
                            }
                        }
                    }

                    if (b_hit) {
                        b1_clamp_part_box(sp, fw, fh);
                        st->bias_cancel_hits++;
                        b1_flags |= Z8_AFT1_FFLAG_BIAS_CANCELLED;
                    }
                }

                /* (D) Servo-Aware 1D/2D Tracked-Depth Lobe Isolation + Nearest-Cell Occluder Rescue + Turn-Around Core */
                int do_t = ((feat & Z8_B1_FEAT_PART_TIGHTEN) != 0u) && !bh_skip_shrink;
                int do_d = ((feat & Z8_B1_FEAT_DEPTH_SHRINK) != 0u && grid != NULL);
                if (do_t || do_d) {
                    if (do_t && is_prec_slot) st->eye_floor_guards++;

                    int is_body_slot = ((s == 4u || s == 5u) && !is_helmet);
                    uint32_t pol_fam = b1_get_byte(st->filt_y_q8, 24u);
                    int is_animal = (e0_fam == (uint32_t)Z8_POL_FAM_ANIMAL) ||
                                    (e0_fam == (uint32_t)Z8_POL_FAM_OTHER && pol_fam == (uint32_t)Z8_POL_FAM_ANIMAL);
                    int is_human_face = (e0_fam == (uint32_t)Z8_POL_FAM_PEOPLE && s == 0u);
                    int large_enough_bg = (sp->w >= 20 || sp->h >= 20);

                    int eligible_depth = is_body_slot || (s == 1u) ||
                                         (is_animal && s == 0u && (sp->w >= 22 || sp->h >= 22)) ||
                                         (is_human_face && sp->w >= 18 && sp->h >= 18);
                    int t_hit = 0, d_hit = 0;
                    uint8_t af_lock_ns = (uint8_t)((af_lock & 0x7Fu) | (bh_skip_shrink ? 0x80u : 0u));

                    if (do_d && is_prec_slot && b1_part_valid(sp)) {
                        if (b1_rescue_occluded_prec_roi(st, grid, cur_db, e0, &orig_head, s, sp, fw, fh, dg, min_roi,
                                                        prior_bin, subj_vstk, af_lock_ns)) {
                            d_hit = 1;
                        } else if (!bh_skip_shrink && b1_stabilize_subbox_aperture(grid, e0, &orig_head, s, sp, fw, fh, dg, prior_bin, subj_vstk)) {
                            d_hit = 1;
                        }
                    } else if (do_d && !is_prec_slot && b1_part_valid(sp)) {
                        if (b1_rescue_occluded_prec_roi(st, grid, cur_db, e0, &orig_head, s, sp, fw, fh, dg, min_roi,
                                                        prior_bin, subj_vstk, af_lock_ns)) {
                            d_hit = 1;
                        } else if ((sp->w < 24 || sp->h < 20 || (sp->w <= 28 && sp->h <= 34) ||
                                    (s == 0u && e0_fam == (uint32_t)Z8_POL_FAM_ANIMAL && sp->w >= sp->h * 2 && sp->w >= 48)) &&
                                   b1_stabilize_subbox_aperture(grid, e0, &orig_head, s, sp, fw, fh, dg, prior_bin, subj_vstk)) {
                            d_hit = 1;
                        }
                        if (!d_hit && eligible_depth) {
                            int32_t fxw = st->filt_x_q8;
                            uint32_t ds_act   = b1_get_byte(fxw, 0u);
                            uint32_t ds_enter = b1_get_byte(fxw, 8u);
                            uint32_t ds_exit  = b1_get_byte(fxw, 16u);
                            uint32_t ds_sbin  = b1_get_byte(fxw, 24u);
                            int hface_ov       = is_human_face ? b1_has_overlapping_other_subj(cur_db, e0->group_id, sp) : 0;
                            uint32_t split_pct = (is_body_slot ? 10u : (is_human_face ? 18u : 17u))
                                               | (is_veh_main ? 0x100u : 0u)
                                               | (hface_ov ? 0x200u : 0u);

                            z8_b1_depth_stats_t ds;
                            uint16_t twig_cnt = 0u;
                            uint8_t  obs_side = 0u;
                            if (b1_analyze_box_ex(grid, sp, dg, prior_bin, split_pct, &ds, &twig_cnt, &obs_side)) {
                                st->last_near_bin = ds.near_bin;
                                st->last_far_bin  = ds.far_bin;
                                if (ds.near_bin >= 0 && ds.near_bin < 30 && !is_dup_frame && prior_bin < 0) {
                                    ds_sbin = (uint32_t)ds.near_bin;
                                }
                                uint32_t v = ds.valid_cnt ? (uint32_t)ds.valid_cnt : 1u;
                                uint32_t f100 = (uint32_t)ds.far_cnt * 100u;
                                uint32_t t100 = (uint32_t)twig_cnt * 100u;

                                int anim_head_bg_ok = (!is_animal || s != 0u ||
                                                       (sp->w >= 72 && sp->h >= 64) ||
                                                       (sp->w >= sp->h * 2 && ds.gap_bins >= 6u));
                                int hface_defoc_bg  = (is_human_face && !pan_now && gyro == Z8_GYRO_STATE_STATIC &&
                                                       sp->w >= 64 && sp->h >= 70 &&
                                                       (pos_src == (uint8_t)Z8_COORD_SRC_PREDICTED || sp->conf < 650) &&
                                                       ds.bimodal && ds.gap_bins >= 6u && f100 >= 35u * v);
                                int hface_bg_ok     = (!is_human_face ||
                                                       (!pan_now && gyro == Z8_GYRO_STATE_STATIC &&
                                                        af_lock != 0u && sp->w >= 48 && sp->h >= 48));
                                int bg_threat = hface_defoc_bg ||
                                    (ds.bimodal && large_enough_bg && anim_head_bg_ok && hface_bg_ok &&
                                     (is_body_slot    ? (f100 >= 28u * v)
                                      : (is_human_face ? (ds.gap_bins >= 8u && f100 >= 64u * v)
                                                       : (ds.gap_bins >= 5u && f100 >= 38u * v))));
                                int hface_twig_ok   = (!is_human_face ||
                                                       (af_lock != 0u && !pan_now && gyro == Z8_GYRO_STATE_STATIC) ||
                                                       (hface_ov && (af_lock != 0u || subj_vstk >= 3u)));
                                int twig_threat = ds.bimodal && twig_cnt >= 2u &&
                                    (is_body_slot    ? (t100 >= 10u * v)
                                     : (prior_bin >= 0 && hface_twig_ok && t100 >= 16u * v));
                                int threat_now = (bg_threat || twig_threat);
                                int strong_now = ds.bimodal &&
                                    (is_body_slot    ? ((f100 + t100) >= 40u * v)
                                     : (is_human_face ? (bg_threat || (twig_threat && t100 >= 18u * v))
                                                      : ((bg_threat && f100 >= 48u * v) ||
                                                         (twig_threat && t100 >= 16u * v))));

                                if (!is_dup_frame) {
                                    if (threat_now) {
                                        if (ds_enter < 255u) ds_enter++;
                                        ds_exit = 0u;
                                        if (ds_enter >= 2u || strong_now) ds_act = 1u;
                                    } else {
                                        if (ds_exit < 255u) ds_exit++;
                                        ds_enter = 0u;
                                        if (is_human_face || ds_exit >= 3u) ds_act = 0u;
                                    }
                                    st->filt_x_q8 = (int32_t)((ds_act & 0xFFu) | ((ds_enter & 0xFFu) << 8) |
                                                              ((ds_exit & 0xFFu) << 16) | ((ds_sbin & 0xFFu) << 24));
                                }

                                if (ds.bimodal) b1_flags |= Z8_AFT1_FFLAG_BIMODAL_SCENE;
                                if (ds_act && threat_now && b1_apply_fg_box(grid, &ds, fw, fh, min_roi, obs_side, sp)) d_hit = 1;
                            }
                        }
                    }

                    /* r122 S18 fix: never shrink Nikon's generic Unknown saliency fallback 32x32 box
                     * (slot 4 with subject_type==0 or subject_type==3 && aux_code==7) down to 21x21. */
                    int is_unk_slot = (s == 4u && (e0->subject_type == 0u ||
                                                   (e0->subject_type == 3u && e0->aux_code == 7u)));
                    if (do_t && !d_hit && !is_prec_slot && !is_unk_slot && b1_part_valid(sp)) {
                        int is_human_upright_torso = (is_body_slot && e0_fam == (uint32_t)Z8_POL_FAM_PEOPLE && sp->h > sp->w);
                        int32_t pct_w = is_human_upright_torso ? 62
                                      : (is_body_slot ? b1_clamp32(st->body_shrink_pct, 55, 100)
                                                      : b1_clamp32(st->head_shrink_pct, 65, 100));
                        int32_t pct_h = is_body_slot ? b1_clamp32(st->body_shrink_pct, 55, 100)
                                                     : b1_clamp32(st->head_shrink_pct, 65, 100);
                        if (pct_w < 100 || pct_h < 100) {
                            const z8_af_subject_part_t *refp = b1_part_valid(&e0->head) ? &e0->head
                                                             : (b1_part_valid(&e0->face) ? &e0->face : NULL);
                            int16_t orig_h = sp->h;
                            int16_t nw = b1_shrink_dim(sp->w, pct_w, min_roi);
                            int16_t nh = b1_shrink_dim(sp->h, pct_h, min_roi);
                            if (nw != sp->w || nh != sp->h) {
                                sp->w = nw; sp->h = nh;
                                if (is_body_slot && refp) {
                                    sp->cx = (int16_t)(((int32_t)sp->cx * 5 + (int32_t)refp->cx * 3 + 4) >> 3);
                                    sp->cy = (int16_t)(((int32_t)sp->cy * 5 + (int32_t)refp->cy * 3 + 4) >> 3);
                                } else if (is_human_upright_torso) {
                                    sp->cy = (int16_t)((int32_t)sp->cy - ((orig_h - nh) >> 2));
                                }
                                t_hit = 1;
                            }
                        }
                    }

                    if ((feat & (1u << 30)) && do_d && do_t && !d_hit && is_eye &&
                        (e0_fam == (uint32_t)Z8_POL_FAM_PEOPLE || e0_fam == (uint32_t)Z8_POL_FAM_ANIMAL) &&
                        !is_dup_frame && !pan_now && gyro == Z8_GYRO_STATE_STATIC &&
                        b1_part_valid(sp)) {
                        d_hit = b1_eye_window_r137(grid, sp, fw, fh, prior_bin,
                                                    min_roi > 12 ? min_roi : 12);
                    }
                    if (d_hit || t_hit) b1_clamp_part_box(sp, fw, fh);
                    if (t_hit) { st->part_tighten_hits++; b1_flags |= Z8_AFT1_FFLAG_PART_TIGHTENED; }
                    if (d_hit) { st->depth_shrink_hits++; b1_flags |= Z8_AFT1_FFLAG_DEPTH_SHRUNK; }
                }

                /* (E) Live 37x25 PDAF-Confirmed KLT & L2T1 L4 Keep-Alive */
                if ((feat & Z8_B1_FEAT_COAST_REFRESH) != 0u &&
                    sp->detect_status == 2u &&
                    db_part != NULL &&
                    !(db_part->expired_flag | db_part->stale_flag | db_part->occluded_flag) &&
                    grid != NULL && prior_bin >= 0) {
                    if (pos_src == (uint8_t)Z8_COORD_SRC_TRACKED && sp->conf >= 550) {
                        uint32_t kv = 0u, ks = 0u, ko = 0u, kbg = 0u;
                        b1_probe_box_cells(grid, sp->cx, sp->cy, sp->w, sp->h, fw, fh, prior_bin, &kv, &ks, &ko, &kbg);
                        if (ks >= 1u) {
                            sp->detect_status = 1u;
                            st->coast_refresh_hits++;
                            b1_flags |= Z8_AFT1_FFLAG_COAST_REFRESHED;
                        }
                    } else if (!is_eye && pos_src == 0u && db_part->confidence_score >= 650 &&
                               db_part->trk_frame_id == pkt->frame_id) {
                        uint32_t kfg = 0u, knobs = 0u, kfbg = 0u;
                        b1_core_depth_cells(grid, sp->cx, sp->cy, sp->w, sp->h, fw, fh, prior_bin, &kfg, &knobs, &kfbg);
                        if (kfg >= 2u && kfg >= kfbg) {
                            uint64_t t_now = b1_now_us();
                            sp->detect_status = 1u;
                            if (t_now) pkt->timestamp = t_now;
                        }
                    }
                }

                int cache_slot_ok = (s != 4u || (af_lock != 0u && sp->conf >= 650));
                if (e0->group_id >= 0 && e0->group_id < (int32_t)Z8_MAX_GROUPS && cache_slot_ok) {
                    if (!synth_turn_promo) {
                        if (st->coast_cache.group_id != e0->group_id) {
                            st->reserved[7] &= ~1u;
                        }
                        if (af_lock != 0u ||
                            (prior_bin >= 11 && prior_bin <= 17 && pos_src != (uint8_t)Z8_COORD_SRC_PREDICTED && sp->conf >= 450)) {
                            st->reserved[7] |= 1u;
                        } else if (pos_src == (uint8_t)Z8_COORD_SRC_PREDICTED || sp->conf < 650) {
                            st->reserved[7] &= ~1u;
                        }
                        st->coast_cache.group_id = e0->group_id; st->coast_cache.subject_type = e0->subject_type;
                        st->coast_cache.aux_code = e0->aux_code; st->coast_cache.active_slot = s;
                        b1_copy_words(&st->coast_cache.cx, &sp->cx, 2u);
                        st->coast_cache.conf = sp->conf; st->coast_cache.valid = 1u;
                        if (st->pol_pred_cx_q12 > 0 && st->pol_pred_cy_q12 > 0) {
                            st->vel_x_q8    = st->pol_pred_cx_q12;
                            st->vel_y_q8    = st->pol_pred_cy_q12;
                            st->filt_inited = 1u;
                        } else {
                            st->filt_inited = 0u;
                        }
                    }
                } else {
                    st->coast_cache.valid    = 0u;
                    st->coast_cache.group_id = -1;
                    st->coast_cache.w        = 0;
                    st->reserved[7]         &= ~1u;
                    st->filt_inited          = 0u;
                }
            }
        }
        b1_publish_l4_sync(pkt, orig_pre_gid, orig_pre_slot, pre_ptr, final_slot, fw, fh);
        b1_dmb_ish();
    }

    if (final_slot >= 0) st->last_post_w = b1_part(&pkt->entries[0], (uint32_t)final_slot)->w;

    if (trace_on) {
        uint32_t meta = ((final_slot >= 0 ? (uint32_t)final_slot : 0xFFu)) |
                        ((uint32_t)pos_src << 8) | ((uint32_t)b1_flags << 16) |
                        (((uint32_t)(man_act != 0u)) << 24);
        b1_record_aft1_frame(st, pkt, pre_ptr, grid, meta, dg);
    }
    b1_record_afx1_b1(pkt, b1_flags);
}
