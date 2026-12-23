/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 (C3.11 / V71.7 Pure-EL1) Hook Site A1 Handler & Layer 0 Tap
 *
 * Build flags for Z8 bare-metal EL1:
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Hard Guarantees:
 *   - 0 writable .data/.bss in ROM (all state lives in boot-cleared DRAM 0x0A1171B880)
 *   - 0 FP instructions, 0 SIMD instructions, 0 Q-spills, 0 Split LL/SC
 *   - O(1) bounded execution (< 50 us worst case, < 1 us typical), strictly non-blocking
 *   - Never fights user manual L/R multi-selector override
 *   - Strictly preserves 0x40FF8174 invariants: count(rank==2) <= 1, count(rank==1) <= 2
 */

#include "z8_subject_select_abi.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_faceprio_abi.h"
#include "z8_diag_d1.h"
#if !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
#include "z8_enroll_hud_card.h"
#include "z8_pbface.h"
#endif
#include "z8_p0_mbox_abi.h"
#include "z8_ai_ui_abi.h"
#include "z8_enroll_hud_card.h"
#include "z8_bird_af.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACEPRIO_HOST_TEST)
#define FP_R110_SECTION        __attribute__((section(".face_vault.r110"), noinline))
#define FP_ENROLL_R111_SECTION __attribute__((section(".enroll_ux.r110"), noinline))
#define FP_R116_HOOK_SECTION   __attribute__((section(".af_r113.r116"), noinline))
#define FP_R121_HIL_SECTION    __attribute__((section(".hil_ctrl.r121"), noinline))
#define FP_R123_HIL_SECTION    __attribute__((section(".hil_ctrl.r123"), noinline))
#define FP_R124_HIL_SECTION    __attribute__((section(".af_r113.r116.r124"), noinline))
#define FP_R126_RC_SECTION     __attribute__((section(".af_r113.r116.r126"), noinline))
#define FP_P0_REID_HOOK_SEC    __attribute__((section(".face_reid_p0.text.hook"), noinline, minsize))
#define FP_C2VID_HOOK_SEC      __attribute__((section(".menu_aux.c2vid"), minsize))
#else
#define FP_R110_SECTION
#define FP_ENROLL_R111_SECTION
#define FP_R116_HOOK_SECTION
#define FP_R121_HIL_SECTION
#define FP_R123_HIL_SECTION
#define FP_R124_HIL_SECTION    __attribute__((noinline))
#define FP_R126_RC_SECTION     __attribute__((noinline))
#define FP_P0_REID_HOOK_SEC    __attribute__((noinline))
#define FP_C2VID_HOOK_SEC
#endif

/* r124 live-ablation diagnostic bits in zfp1.flags (+0x0C, bits 6..8 are unused by
 * Z8_FP_FLAG_*): poke via USB to run 4-way {A0b OFF/ON} x {A1 swap OFF/ON} + hysteresis RR
 * ablation without reflashing. All three default to 0 (= r124 feature ON). */
#ifndef Z8_FP_FLAG_DIAG_DISABLE_A0B
#define Z8_FP_FLAG_DIAG_DISABLE_A0B         (1u << 6) /* Hook A0b (0x410EDA58) skips cmd=6 re-inject */
#endif
#ifndef Z8_FP_FLAG_DIAG_DISABLE_A1_SWAP
#define Z8_FP_FLAG_DIAG_DISABLE_A1_SWAP     (1u << 7) /* Hook A1 skips SelectionList rank swap       */
#endif
#ifndef Z8_FP_FLAG_DIAG_DISABLE_HYST_RR_FIX
#define Z8_FP_FLAG_DIAG_DISABLE_HYST_RR_FIX (1u << 8) /* 1 = legacy r123 wipe-on-other-face behavior */
#endif

/* r124 (gid, generation_id) bystander quarantine table (64 B @ 0x0A1171CDA0, boot-cleared DRAM
 * gap between Z8FpA0bHandoff [CD80..CD9F] and Z8AfB1State [CE00..CEFF]; zero ABI/static cost). */
#ifndef Z8_FP_QUAR_GEN_VA
#define Z8_FP_QUAR_GEN_VA    0x0A1171CDA0ULL
#endif
#ifndef Z8_FP_QUAR_GEN_MAGIC
#define Z8_FP_QUAR_GEN_MAGIC 0x47515046u /* 'FPQG' */
#endif
typedef struct z8_fp_quar_gen {
    uint32_t magic;      /* +0x00: 'FPQG'                                     */
    uint32_t valid_mask; /* +0x04: bit g = gen16[g] recorded for bystander g  */
    uint16_t gen16[26];  /* +0x08..+0x3B: low-16 of SubjectGroup.generation_id*/
    uint32_t pending_meta; /* +0x3C: A0/A1 pending rank and miss counter, independent of valid_mask */
} z8_fp_quar_gen_t;
_Static_assert(sizeof(z8_fp_quar_gen_t) == 64u, "z8_fp_quar_gen_t must be 64 B");

#ifndef Z8_NF_MOD_AF_B1
#define Z8_NF_MOD_AF_B1        (1u << 8)
#endif

/* ============================================================================
 * Memory Access Abstraction (Bare-Metal Fixed DRAM vs Host ASan/UBSan Test)
 * ============================================================================ */

#ifdef Z8_FACEPRIO_HOST_TEST

typedef struct z8_fp_host_env {
    z8_nf_ctrl_view_t    *nf_ctrl;
    z8_faceprio_state_t  *fp_state;
    uint8_t              *ss_manual_switch_active;
    uint32_t             *ss_manual_override_state;
    uint32_t             *ss_switch_cmd;
    int32_t              *ss_selected_group_id;
    z8_selection_entry_t *ss_primary_entry_cache;
    uint32_t             *ss_primary_cache_valid;
    uint32_t             *ss_manual_switch_reason;
    /* r110 optional A0 host test bindings (zero-init compatible!) */
    const z8_subject_db_t *subject_db;
    int32_t              *ss_direct_target_gid;
    int32_t              *ss_switch_slot;
    int32_t              *ss_slot0_group_id;
    int32_t              *ss_eye_hold_gen;
    int32_t              *ss_eye_hold_gid;
    uint32_t             *host_now_ms;
    /* r121 optional Photo AF-Area boundary bindings (zero-init compatible!) */
    const uint32_t       *photo_af_area_mode;
    const int16_t        *ss_af_area_q12_rect;
    const int16_t        *ss_af_grid_xy;
    const int16_t        *ss_frame_rect;
} z8_fp_host_env_t;

static z8_fp_host_env_t g_host_env;
static z8_fp_a0_state_t g_host_a0_state;
static z8_fp_dv_mbox_t  g_host_dv_mbox;
static z8_fp_a0b_handoff_t g_host_a0b_handoff;
static z8_fp_quar_gen_t g_host_quar_gen;
static z8_fp_a0_state_t *g_host_a0_ptr = &g_host_a0_state;
static z8_fp_dv_mbox_t  *g_host_dv_ptr = &g_host_dv_mbox;
static Z8FaceP0ReidMbox *g_host_p0_reid_ptr = (Z8FaceP0ReidMbox *)0;
static Z8FaceP0A0Telem   g_host_p0_a0_telem_fallback;
static Z8FaceP0A0Telem  *g_host_p0_a0_telem_ptr = &g_host_p0_a0_telem_fallback;
static z8_fp_l5_eye_mbox_t *g_host_l5_eye_ptr = (z8_fp_l5_eye_mbox_t *)0;
static z8_fp_l5_eye_hyst_t  g_host_l5_hyst;
static uint8_t              g_host_rot_mode   = 0u;

void z8_faceprio_set_host_env(const z8_fp_host_env_t *env) {
    g_host_env = *env;
    for (uint32_t i = 0u; i < sizeof(g_host_a0_state) / 4u; ++i) {
        ((uint32_t *)&g_host_a0_state)[i] = 0u;
    }
    for (uint32_t i = 0u; i < sizeof(g_host_dv_mbox) / 4u; ++i) {
        ((uint32_t *)&g_host_dv_mbox)[i] = 0u;
    }
    for (uint32_t i = 0u; i < sizeof(g_host_a0b_handoff) / 4u; ++i) {
        ((uint32_t *)&g_host_a0b_handoff)[i] = 0u;
    }
    for (uint32_t i = 0u; i < sizeof(g_host_quar_gen) / 4u; ++i) {
        ((uint32_t *)&g_host_quar_gen)[i] = 0u;
    }
    g_host_a0_state.handled_frame_id = 0xFFFFFFFFu;
    g_host_a0_state.shadow_coast_age = 0xFFu;
    g_host_a0_ptr = &g_host_a0_state;
    g_host_dv_ptr = &g_host_dv_mbox;
    g_host_p0_reid_ptr = (Z8FaceP0ReidMbox *)0;
    for (uint32_t i = 0u; i < sizeof(g_host_p0_a0_telem_fallback) / 4u; ++i) {
        ((uint32_t *)&g_host_p0_a0_telem_fallback)[i] = 0u;
    }
    g_host_p0_a0_telem_ptr = &g_host_p0_a0_telem_fallback;
    g_host_l5_eye_ptr = (z8_fp_l5_eye_mbox_t *)0;
    for (uint32_t i = 0u; i < sizeof(g_host_l5_hyst) / 4u; ++i) {
        ((uint32_t *)&g_host_l5_hyst)[i] = 0u;
    }
    g_host_rot_mode   = 0u;
}

void z8_faceprio_hook_set_host_mailboxes(z8_fp_a0_state_t *a0, z8_fp_dv_mbox_t *dv) {
    g_host_a0_ptr = a0 ? a0 : &g_host_a0_state;
    g_host_dv_ptr = dv ? dv : &g_host_dv_mbox;
}

void z8_faceprio_hook_set_host_l5_eye_mbox(z8_fp_l5_eye_mbox_t *l5) {
    g_host_l5_eye_ptr = l5;
}

void z8_faceprio_hook_set_host_rot_mode(uint8_t rot_mode) {
    g_host_rot_mode = (rot_mode <= 2u) ? rot_mode : 0u;
}

void z8_faceprio_hook_set_host_p0_reid_mbox(Z8FaceP0ReidMbox *mb) {
    g_host_p0_reid_ptr = mb;
}

void z8_faceprio_hook_set_host_p0_a0_telem(Z8FaceP0A0Telem *tb) {
    g_host_p0_a0_telem_ptr = tb ? tb : &g_host_p0_a0_telem_fallback;
}

static inline const volatile Z8FaceP0ReidMbox *fp_p0_reid_mbox(void) {
    return (const volatile Z8FaceP0ReidMbox *)g_host_p0_reid_ptr;
}

static inline volatile Z8FaceP0A0Telem *fp_p0_a0_telem(void) {
    return (volatile Z8FaceP0A0Telem *)g_host_p0_a0_telem_ptr;
}

z8_fp_a0b_handoff_t *z8_faceprio_host_a0b_handoff(void) {
    return &g_host_a0b_handoff;
}

void *z8_faceprio_host_quar_gen(void) {
    return &g_host_quar_gen;
}

static inline z8_fp_quar_gen_t *fp_quar_gen(void) {
    return &g_host_quar_gen;
}

static inline z8_fp_a0_state_t *fp_a0_state(void) {
    return g_host_a0_ptr;
}
static inline volatile z8_fp_a0b_handoff_t *fp_a0b_handoff(void) {
    return (volatile z8_fp_a0b_handoff_t *)&g_host_a0b_handoff;
}
static inline volatile const z8_fp_dv_mbox_t *fp_dv_mbox(void) {
    return (volatile const z8_fp_dv_mbox_t *)g_host_dv_ptr;
}
static inline const volatile z8_fp_l5_eye_mbox_t *fp_l5_eye_mbox(void) {
    return (const volatile z8_fp_l5_eye_mbox_t *)g_host_l5_eye_ptr;
}
static inline z8_fp_l5_eye_hyst_t *fp_l5_eye_hyst(void) {
    return &g_host_l5_hyst;
}
static inline uint8_t fp_read_camera_rot_mode(void) {
    return g_host_rot_mode;
}

static inline volatile z8_nf_ctrl_view_t *fp_nf_ctrl(void) {
    return (volatile z8_nf_ctrl_view_t *)g_host_env.nf_ctrl;
}
static inline volatile z8_faceprio_state_t *fp_state(void) {
    return (volatile z8_faceprio_state_t *)g_host_env.fp_state;
}
static inline uint8_t fp_read_manual_active(void) {
    return g_host_env.ss_manual_switch_active ? *g_host_env.ss_manual_switch_active : 0u;
}
static inline uint32_t fp_read_manual_override(void) {
    return g_host_env.ss_manual_override_state ? *g_host_env.ss_manual_override_state : 0u;
}
static inline uint32_t fp_read_manual_reason(void) {
    return g_host_env.ss_manual_switch_reason ? *g_host_env.ss_manual_switch_reason : 2u;
}
static inline uint32_t fp_read_switch_cmd(void) {
    return g_host_env.ss_switch_cmd ? *g_host_env.ss_switch_cmd : 0u;
}
static inline uint32_t fp_read_af_area_mode(void) {
    return 0u;
}
static inline __attribute__((always_inline)) uint32_t fp_read_photo_af_area_setdb(void) {
    if (g_host_env.photo_af_area_mode != NULL) {
        uint32_t m = *g_host_env.photo_af_area_mode;
        return z8_setdb_af_area_is_valid(m) ? m : Z8_SETDB_AF_AREA_UNSET;
    }
    return Z8_SETDB_AF_AREA_UNSET;
}
static inline const volatile int16_t *fp_af_area_q12_rect(void) {
    return (const volatile int16_t *)g_host_env.ss_af_area_q12_rect;
}
static inline const volatile int16_t *fp_af_grid_xy(void) {
    return (const volatile int16_t *)g_host_env.ss_af_grid_xy;
}
static inline void fp_read_frame_dims(int32_t *out_w, int32_t *out_h) {
    if (g_host_env.ss_frame_rect && g_host_env.ss_frame_rect[2] > 0 && g_host_env.ss_frame_rect[3] > 0) {
        *out_w = g_host_env.ss_frame_rect[2];
        *out_h = g_host_env.ss_frame_rect[3];
    } else {
        *out_w = 384;
        *out_h = 256;
    }
}
static inline volatile int32_t *fp_ss_selected_gid(void) {
    return (volatile int32_t *)g_host_env.ss_selected_group_id;
}
static inline volatile uint32_t *fp_ss_primary_cache_words(void) {
    return (volatile uint32_t *)g_host_env.ss_primary_entry_cache;
}
static inline volatile uint32_t *fp_ss_primary_cache_valid(void) {
    return (volatile uint32_t *)g_host_env.ss_primary_cache_valid;
}
static inline volatile Z8AiUiState *fp_ai_ui(void) {
#ifdef V71R7_HOST_TEST
    volatile Z8AiUiState *u = z8_ai_ui_state();
    return (u->magic == Z8_AI_UI_STATE_MAGIC) ? u : (volatile Z8AiUiState *)0;
#else
    return (volatile Z8AiUiState *)0;
#endif
}
static inline void fp_dmb_ish(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
static inline void fp_dmb_ishst(void) {
    __atomic_thread_fence(__ATOMIC_RELEASE);
}
static inline void fp_dmb_ishld(void) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}
static inline uint32_t fp_now_ms(void) {
    return g_host_env.host_now_ms ? *g_host_env.host_now_ms : 1000u;
}
static inline const z8_subject_db_t *fp_read_subject_db(void) {
    return g_host_env.subject_db;
}
static inline int fp_ss_is_running(void) {
    return 1;
}
static inline void fp_write_switch_cmd(uint32_t cmd) {
    if (g_host_env.ss_switch_cmd) *g_host_env.ss_switch_cmd = cmd;
}
static inline int32_t fp_read_switch_slot(void) {
    return g_host_env.ss_switch_slot ? *g_host_env.ss_switch_slot : 0;
}
static inline int32_t fp_read_direct_target_gid(void) {
    return g_host_env.ss_direct_target_gid ? *g_host_env.ss_direct_target_gid : -1;
}
static inline void fp_write_direct_target_gid(int32_t gid) {
    if (g_host_env.ss_direct_target_gid) *g_host_env.ss_direct_target_gid = gid;
}
static inline void fp_clear_ss_manual_latch(void) {
    if (g_host_env.ss_manual_switch_active) *g_host_env.ss_manual_switch_active = 0u;
    if (g_host_env.ss_manual_switch_reason) *g_host_env.ss_manual_switch_reason = 0u;
}
static inline void fp_sync_ss_post_direct_gid(uint32_t orig_cmd, int32_t orig_slot,
                                              const z8_subject_group_t *grp, int32_t target_gid) {
    if (g_host_env.ss_manual_switch_reason) *g_host_env.ss_manual_switch_reason = 0u;
    if (g_host_env.ss_manual_switch_active) *g_host_env.ss_manual_switch_active = 0u;
    if (orig_cmd == Z8_SW_CMD_TOUCH_OR_AREA && (uint32_t)orig_slot == 0u && g_host_env.ss_slot0_group_id) {
        *g_host_env.ss_slot0_group_id = target_gid;
    }
    if (orig_cmd == Z8_SW_CMD_EYE_HOLD && grp) {
        if (g_host_env.ss_eye_hold_gen) *g_host_env.ss_eye_hold_gen = grp->generation_id;
        if (g_host_env.ss_eye_hold_gid) *g_host_env.ss_eye_hold_gid = target_gid;
    }
}

#else /* Bare-metal Nikon Z8 EL1 */

static inline z8_fp_a0_state_t *fp_a0_state(void) {
    return (z8_fp_a0_state_t *)(uintptr_t)Z8_FP_A0_STATE_VA;
}
static inline volatile z8_fp_a0b_handoff_t *fp_a0b_handoff(void) {
    return (volatile z8_fp_a0b_handoff_t *)(uintptr_t)Z8_FP_A0B_HANDOFF_VA;
}
static inline volatile const z8_fp_dv_mbox_t *fp_dv_mbox(void) {
    return (volatile const z8_fp_dv_mbox_t *)(uintptr_t)Z8_FP_DV_MBOX_VA;
}
static inline const volatile z8_fp_l5_eye_mbox_t *fp_l5_eye_mbox(void) {
    return (const volatile z8_fp_l5_eye_mbox_t *)(uintptr_t)Z8_FP_L5_EYE_MBOX_VA;
}
static inline z8_fp_l5_eye_hyst_t *fp_l5_eye_hyst(void) {
    return (z8_fp_l5_eye_hyst_t *)(uintptr_t)Z8_FP_L5_EYE_HYST_VA;
}
static inline uint8_t fp_read_camera_rot_mode(void) {
    uint32_t pose = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A032B7B40);
    if (pose == 1u) return 2u;
    if (pose == 2u) return 1u;
    return 0u;
}
static inline z8_fp_quar_gen_t *fp_quar_gen(void) {
    return (z8_fp_quar_gen_t *)(uintptr_t)Z8_FP_QUAR_GEN_VA;
}
static inline const volatile Z8FaceP0ReidMbox *fp_p0_reid_mbox(void) {
    return (const volatile Z8FaceP0ReidMbox *)(uintptr_t)Z8_P0_REID_MBOX_VA;
}
static inline volatile Z8FaceP0A0Telem *fp_p0_a0_telem(void) {
    return (volatile Z8FaceP0A0Telem *)(uintptr_t)Z8_P0_A0_TELEM_VA;
}

static inline volatile z8_nf_ctrl_view_t *fp_nf_ctrl(void) {
    return (volatile z8_nf_ctrl_view_t *)(uintptr_t)Z8_NF_CTRL_VA;
}
static inline volatile z8_faceprio_state_t *fp_state(void) {
    return (volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
}
static inline uint8_t fp_read_manual_active(void) {
    return *(const volatile uint8_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_ACTIVE;
}
static inline uint32_t fp_read_manual_override(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_OVERRIDE_STATE;
}
static inline uint32_t fp_read_manual_reason(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_REASON;
}
static inline uint32_t fp_read_switch_cmd(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_SWITCH_CMD;
}
static inline uint32_t fp_read_af_area_mode(void) {
    return *(const volatile uint32_t *)(uintptr_t)(Z8_DRAM_SS_STATE + 0x1B44ULL);
}
static inline __attribute__((always_inline)) uint32_t fp_read_photo_af_area_setdb(void) {
    if (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA != 0u) {
        return Z8_SETDB_AF_AREA_UNSET;
    }
    uint32_t m = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_AF_AREA_MODE_VA;
    return z8_setdb_af_area_is_valid(m) ? m : Z8_SETDB_AF_AREA_UNSET;
}
static inline const volatile int16_t *fp_af_area_q12_rect(void) {
    return (const volatile int16_t *)(uintptr_t)(Z8_DRAM_SS_STATE + 0x1BC0ULL);
}
static inline const volatile int16_t *fp_af_grid_xy(void) {
    return (const volatile int16_t *)(uintptr_t)(Z8_DRAM_SS_STATE + 0x8830ULL);
}
static inline void fp_read_frame_dims(int32_t *out_w, int32_t *out_h) {
    const volatile int16_t *r = (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_FRAME_RECT;
    int32_t rw = r[2], rh = r[3];
    *out_w = (rw > 0 && rh > 0) ? rw : 384;
    *out_h = (rw > 0 && rh > 0) ? rh : 256;
}
static inline volatile int32_t *fp_ss_selected_gid(void) {
    return (volatile int32_t *)(uintptr_t)Z8_DRAM_SS_SELECTED_GROUP_ID;
}
static inline volatile uint32_t *fp_ss_primary_cache_words(void) {
    return (volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PRIMARY_ENTRY_CACHE;
}
static inline volatile uint32_t *fp_ss_primary_cache_valid(void) {
    return (volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PRIMARY_CACHE_VALID;
}
static inline volatile Z8AiUiState *fp_ai_ui(void) {
    volatile Z8AiUiState *u = (volatile Z8AiUiState *)(uintptr_t)Z8_AI_UI_STATE_VA;
    return (u->magic == Z8_AI_UI_STATE_MAGIC) ? u : (volatile Z8AiUiState *)0;
}
static inline void fp_dmb_ish(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}
static inline void fp_dmb_ishst(void) {
    __asm__ volatile("dmb ishst" ::: "memory");
}
static inline void fp_dmb_ishld(void) {
    __asm__ volatile("dmb ishld" ::: "memory");
}
static inline uint32_t fp_now_ms(void) {
    uint64_t t, f;
    __asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f));
    if (!f) f = 24000000u;
    uint32_t ms = (uint32_t)((t / f) * UINT64_C(1000) + ((t % f) * UINT64_C(1000)) / f);
    return ms ? ms : 1u;
}
static inline const z8_subject_db_t *fp_read_subject_db(void) {
    uintptr_t p = *(const volatile uintptr_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
    if ((p & 7u) != 0u) return (const z8_subject_db_t *)0;
    if (p >= UINT64_C(0x0A00000000) && p <= UINT64_C(0x0A40000000) - sizeof(z8_subject_db_t)) {
        return (const z8_subject_db_t *)p;
    }
    if (p >= UINT64_C(0x0E00000000) && p <= UINT64_C(0x0E40000000) - sizeof(z8_subject_db_t)) {
        return (const z8_subject_db_t *)p;
    }
    return (const z8_subject_db_t *)0;
}
static inline int fp_ss_is_running(void) {
    if (*(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_RUN_STATE != 2u) return 0;
    if (*(const volatile uint8_t *)(uintptr_t)Z8_DRAM_SS_SUBJ_DET_ENABLE == 0u) return 0;
    return 1;
}
static inline void fp_write_switch_cmd(uint32_t cmd) {
    *(volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_SWITCH_CMD = cmd;
}
static inline int32_t fp_read_switch_slot(void) {
    return *(const volatile int32_t *)(uintptr_t)Z8_DRAM_SS_SWITCH_SLOT;
}
static inline int32_t fp_read_direct_target_gid(void) {
    return *(const volatile int32_t *)(uintptr_t)Z8_DRAM_SS_DIRECT_TARGET_GID;
}
static inline void fp_write_direct_target_gid(int32_t gid) {
    *(volatile int32_t *)(uintptr_t)Z8_DRAM_SS_DIRECT_TARGET_GID = gid;
}
static inline void fp_clear_ss_manual_latch(void) {
    /* Exact subset of 0x410FD4FC..0x410FD514 clearing sticky L/R latch in SS_HELPER + SS_STATE */
    uintptr_t h = (uintptr_t)Z8_DRAM_SS_HELPER;
    *(volatile uint64_t *)(h + 0x108u) = 0ULL;
    *(volatile uint64_t *)(h + 0x110u) = 0ULL;
    *(volatile uint64_t *)(h + 0x128u) = 0ULL;
    *(volatile uint64_t *)(h + 0x130u) = 0ULL;
    *(volatile uint16_t *)(h + 0x138u) = 0u;
    *(volatile uint32_t *)(h + 0x13Cu) = 0u;
    *(volatile int32_t  *)(h + 0x0F8u) = -1;
    *(volatile int32_t  *)(h + 0x118u) = -1;
    *(volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_REASON = 0u;
}
static inline void fp_copy_u32_words(volatile uint32_t *dst, const volatile uint32_t *src, uint32_t n_words) {
    for (uint32_t i = 0u; i < n_words; ++i) {
        dst[i] = src[i];
    }
}
static inline void fp_sync_ss_post_direct_gid(uint32_t orig_cmd, int32_t orig_slot,
                                              const z8_subject_group_t *grp, int32_t target_gid) {
    /* Clear manual_reason written by 0x410EDF88 during cmd==6 so auto-mode never thinks user pressed L/R */
    *(volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_REASON = 0u;
    *(volatile uint16_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_ACTIVE = 0u;
    const volatile uint32_t *main_trk = (const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MAIN_TRACK_ENTRY;
    if (orig_cmd == Z8_SW_CMD_AUTO_KEEP) {
        /* 0x410EF874: copy 0x100 B from +0x1B38 to +0x8A80 */
        fp_copy_u32_words((volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PREV_TRACK_SNAP, main_trk, 64u);
    } else if (orig_cmd == Z8_SW_CMD_TOUCH_OR_AREA && (uint32_t)orig_slot < 8u) {
        /* 0x410EF854: sync area-slot tracker (+0x1C38 + slot*0x100, +0x1D08) & +0x8A80 */
        uintptr_t slot_va = (uintptr_t)Z8_DRAM_SS_SLOT_TRACK_BASE + ((uintptr_t)(uint32_t)orig_slot << 8u);
        fp_copy_u32_words((volatile uint32_t *)slot_va, main_trk, 64u);
        *(volatile int32_t *)(slot_va + 0xD0u) = target_gid;
        fp_copy_u32_words((volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PREV_TRACK_SNAP, main_trk, 64u);
    } else if (orig_cmd == Z8_SW_CMD_EYE_HOLD && grp != NULL) {
        /* 0x410EDF98..0x410EDFD4: sync 672 B SW1 eye-hold snapshot (+0x1860, +0x1B08, +0x1B0C) */
        fp_copy_u32_words((volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_EYE_HOLD_SNAP_672,
                          (const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_LIVE_PART_TRACK_672,
                          168u);
        *(volatile int32_t *)(uintptr_t)Z8_DRAM_SS_EYE_HOLD_GEN = grp->generation_id;
        *(volatile int32_t *)(uintptr_t)Z8_DRAM_SS_EYE_HOLD_GID = target_gid;
    }
}

#endif

/* ============================================================================
 * Internal Pure-Scalar Helpers (Zero FP, Zero SIMD, Zero Writable Statics)
 * ============================================================================ */

#ifndef Z8_FP_INITIAL_MODE
#define Z8_FP_INITIAL_MODE   Z8_FP_MODE_OFF
#endif
#ifndef Z8_FP_INITIAL_FLAGS
#define Z8_FP_INITIAL_FLAGS  Z8_FP_FLAG_DEFAULT_MASK
#endif

static void fp_lazy_init(volatile z8_faceprio_state_t *st) {
    if (st->magic == Z8_FACEPRIO_STATE_MAGIC && st->version == Z8_FACEPRIO_STATE_VERSION) {
        return;
    }
    st->version = Z8_FACEPRIO_STATE_VERSION;
    if (st->mode == 0u && Z8_FP_INITIAL_MODE != 0u) {
        st->mode = Z8_FP_INITIAL_MODE;
    }
    if (st->flags == 0u) {
        st->flags = Z8_FP_INITIAL_FLAGS;
    }
    if (st->confirm_frames == 0u) {
        st->confirm_frames = Z8_FP_DEFAULT_CONFIRM_FRAMES;
    }
    if (st->hold_frames == 0u) {
        st->hold_frames = Z8_FP_DEFAULT_HOLD_FRAMES;
    }
    if (st->max_stale_frames == 0u) {
        st->max_stale_frames = Z8_FP_DEFAULT_MAX_STALE_FRAMES;
    }
    if (st->sim_thresh_q15 == 0) {
        st->sim_thresh_q15 = Z8_FP_DEFAULT_SIM_THRESH_Q15;
    }
    if (st->margin_q15 == 0 && st->reid_out.seq == 0u) {
        st->margin_q15 = Z8_FP_DEFAULT_MARGIN_Q15;
    }
    st->hyst_pending_gid      = -1;
    st->hyst_active_gid       = -1;
    st->last_orig_primary_gid = -1;
    st->last_chosen_gid       = -1;
    st->reserved[Z8_FP_RES_MATCHED_PRIO_RANK] = 255u;
    st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK]  = 255u;
    /* Preserve reid_out if CPU1 worker already published a result before first hook call */
    if (st->reid_out.seq == 0u) {
        st->reid_out.matched_gid    = -1;
        st->reid_out.matched_person = -1;
    }
    fp_dmb_ishst();
    st->magic = Z8_FACEPRIO_STATE_MAGIC;
}

/* Exact Pure-EL1 safe-bypass gate (3 loads, O(1)) */
static int fp_nf_allowed(volatile z8_faceprio_state_t *st) {
    if ((st->flags & Z8_FP_FLAG_STANDALONE_NO_NF) != 0u) {
        return 1;
    }
    volatile z8_nf_ctrl_view_t *ctrl = fp_nf_ctrl();
    if (!ctrl) {
        return 0;
    }
    if (ctrl->magic != Z8_NF_CTRL_MAGIC) {
        return 0;
    }
    if (ctrl->safe_bypass != 0u) {
        return 0;
    }
    return ((ctrl->enabled_mask & Z8_NF_MOD_FACEPRIO) != 0u) ? 1 : 0;
}

static int fp_nf_allowed_tap(volatile const z8_faceprio_state_t *st) {
    if ((st->flags & Z8_FP_FLAG_STANDALONE_NO_NF) != 0u) {
        return 1;
    }
    volatile z8_nf_ctrl_view_t *ctrl = fp_nf_ctrl();
    if (!ctrl || ctrl->magic != Z8_NF_CTRL_MAGIC || ctrl->safe_bypass != 0u) {
        return 0;
    }
    return ((ctrl->enabled_mask & (Z8_NF_MOD_FACEPRIO | Z8_NF_MOD_AF_B1)) != 0u) ? 1 : 0;
}

static int fp_find_entry_by_gid(const z8_selection_list_t *sl, int32_t gid) {
    int32_t n = sl->count;
    if (n > (int32_t)Z8_MAX_SELECTION_ENTRIES) {
        n = (int32_t)Z8_MAX_SELECTION_ENTRIES;
    }
    /* Real Z8 SelectionList can hold multiple entries for the same group_id (e.g. cand=5
     * for 4 active groups). Prefer the entry with the highest selection_rank so an
     * already-PRIMARY target hits already_primary instead of re-promoting a duplicate! */
    int best_idx = -1;
    uint32_t best_rank = 0u;
    for (int32_t i = 0; i < n; ++i) {
        if (sl->entries[i].action_mode != 0u && sl->entries[i].group_id == gid) {
            uint32_t r = sl->entries[i].selection_rank;
            if (best_idx < 0 || r > best_rank) {
                best_idx = (int)i;
                best_rank = r;
                if (r == Z8_RANK_PRIMARY) {
                    return best_idx;
                }
            }
        }
    }
    return best_idx;
}

/*
 * Resolve active FaceInd (fallback HeadInd, fallback entry rect) center X in CV pixels.
 * Returns 1 if a valid human face/head candidate is found, 0 otherwise.
 */
static int fp_resolve_face_cx(
    const z8_subject_db_t *db,
    const z8_selection_entry_t *entry,
    int32_t *out_cx
) {
    if (db != NULL && entry->group_id >= 0) {
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
            const z8_subject_group_t *grp = &db->groups[g];
            if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->group_id != entry->group_id) {
                continue;
            }
            if (grp->all_parts_expired != 0u) {
                return 0;
            }
            /* Prefer FaceInd (cat 0), then HeadInd (cat 2) */
            const uint32_t pref_cats[2] = { Z8_CAT_FACE_IND, Z8_CAT_HEAD_IND };
            for (uint32_t k = 0u; k < 2u; ++k) {
                uint32_t cat = pref_cats[k];
                int8_t slot = grp->part_slot[cat];
                if (slot < 0 || slot >= (int8_t)Z8_MAX_PARTS_PER_CAT) {
                    continue;
                }
                const z8_subject_part_t *part = &db->banks[cat].parts[(uint32_t)slot];
                if (part->state != Z8_SUBJ_STATE_ACTIVE || part->expired_flag != 0u) {
                    continue;
                }
                z8_rect16_t r = z8_part_get_rect(part);
                if (r.w > 0 && r.h > 0) {
                    *out_cx = (int32_t)r.x;
                    return 1;
                }
            }
            /* Group exists in DB without active face/head (e.g. animal/vehicle) */
            break;
        }
    }

    /* Fallback to SelectionEntry box if input_cat is human face/head/eye */
    if (entry->input_cat == Z8_CAT_FACE_IND ||
        entry->input_cat == Z8_CAT_HEAD_IND ||
        entry->input_cat == Z8_CAT_LEYE_IND ||
        entry->input_cat == Z8_CAT_REYE_IND) {
        if (entry->rect_w > 0 && entry->rect_h > 0) {
            *out_cx = (int32_t)entry->rect_x + ((int32_t)entry->rect_w / 2);
            return 1;
        }
    }
    return 0;
}

/* Mode 1 (LEFTMOST) / Mode 2 (RIGHTMOST) deterministic target selector */
static int fp_select_extreme_x(
    const z8_commit_ctx_t *ctx,
    int pick_rightmost,
    int32_t *out_cx
) {
    const z8_selection_list_t *sl = ctx->selection_list;
    int32_t n = sl->count;
    if (n > (int32_t)Z8_MAX_SELECTION_ENTRIES) {
        n = (int32_t)Z8_MAX_SELECTION_ENTRIES;
    }

    int best_idx = -1;
    int32_t best_cx = 0;
    int32_t best_gid = 0;

    for (int32_t i = 0; i < n; ++i) {
        const z8_selection_entry_t *e = &sl->entries[i];
        if (e->action_mode == 0u || e->group_id < 0) {
            continue;
        }
        int32_t cx = 0;
        if (!fp_resolve_face_cx(ctx->db, e, &cx)) {
            continue;
        }
        if (best_idx < 0) {
            best_idx = (int)i;
            best_cx  = cx;
            best_gid = e->group_id;
        } else {
            int better = 0;
            if (pick_rightmost) {
                better = (cx > best_cx) || (cx == best_cx && e->group_id < best_gid);
            } else {
                better = (cx < best_cx) || (cx == best_cx && e->group_id < best_gid);
            }
            if (better) {
                best_idx = (int)i;
                best_cx  = cx;
                best_gid = e->group_id;
            }
        }
    }

    if (best_idx >= 0) {
        *out_cx = best_cx;
    }
    return best_idx;
}

/* Lock-free bounded seqlock read of CPU1 Re-ID output (max 4 retries, NEVER spins!) */
static int fp_snapshot_reid_out(
    volatile const z8_reid_publish_t *src,
    z8_reid_publish_t *dst
) {
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        uint32_t s1 = src->seq;
        if ((s1 & 1u) != 0u) {
            continue;
        }
        fp_dmb_ishld();
        dst->seq              = s1;
        dst->matched_frame_id = src->matched_frame_id;
        dst->matched_gid      = src->matched_gid;
        dst->matched_person   = src->matched_person;
        dst->matched_sim_q15  = src->matched_sim_q15;
        dst->second_sim_q15   = src->second_sim_q15;
        dst->worker_runs      = src->worker_runs;
        dst->worker_last_us   = src->worker_last_us;
        fp_dmb_ishld();
        if (src->seq == s1) {
            return 1;
        }
    }
    return 0;
}

static inline void fp_release_ss_gid_if_owned(volatile z8_faceprio_state_t *st, int32_t owned_gid) {
    /* r123: NEVER forge/overwrite SS+0x1C08 (MAIN_TRACK_ENTRY.group_id)! Only Nikon ROM
     * 0x410F0BA0/0x410F29E8/0x410F38C8 may write SS+0x1C08; mutating it from our hooks
     * desyncs MAIN_TRACK_ENTRY and causes ROM 0x410EDF6C to skip cmd=6! */
    (void)st;
    (void)owned_gid;
}

static FP_R116_HOOK_SECTION void fp_publish_blue_status(int active, int32_t person, int32_t gid, uint32_t rank) {
    volatile Z8AiUiState *u = fp_ai_ui();
    if (!u) return;
    if (active) {
        volatile const z8_fp_dv_mbox_t *dvm = fp_dv_mbox();
        if (dvm) {
            uint32_t s1 = __atomic_load_n(&dvm->seq, __ATOMIC_ACQUIRE);
            if ((s1 & 1u) == 0u) {
                uint32_t dm_magic = dvm->magic;
                uint8_t  dm_act   = dvm->active;
                uint8_t  dm_rank  = dvm->prio_rank;
                uint8_t  missed   = dvm->miss_streak;
                uint32_t dm_fid   = dvm->frame_id;
                uint32_t dm_epoch = dvm->birth_epoch;
                fp_dmb_ishld();
                uint32_t s2 = __atomic_load_n(&dvm->seq, __ATOMIC_ACQUIRE);
                if (s1 == s2 && dm_magic == Z8_FP_DV_MBOX_MAGIC && dm_act == 1u &&
                    (uint32_t)dm_rank < rank) {
                    const volatile z8_nf_ctrl_view_t *c = fp_nf_ctrl();
                    uint32_t cur_ep = (c && __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC)
                                    ? __atomic_load_n(&c->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE)
                                    : 0u;
                    const z8_subject_db_t *db = fp_read_subject_db();
                    int32_t age = (db && db->frame_id != 0u) ? (int32_t)(db->frame_id - dm_fid) : 0;
                    if (!missed && dm_epoch == cur_ep && age >= -2 && age <= Z8_FP_DV_COORD_MAX_AGE) {
                        active = 0;
                    }
                }
            }
        }
    }
    if (active && __atomic_load_n(&u->fp_blue_box_on, __ATOMIC_ACQUIRE) != 0u) {
        u->fp_active_vip_person = person;
        u->fp_active_vip_gid    = gid;
        u->fp_active_vip_rank   = rank;
        fp_dmb_ishst();
        __atomic_store_n(&u->fp_active_vip_blue, 1u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&u->fp_active_vip_blue, 0u, __ATOMIC_RELEASE);
        u->fp_active_vip_person = -1;
        u->fp_active_vip_gid    = -1;
        u->fp_active_vip_rank   = 255u;
    }
}

/* r124 S09 dual-VIP / 3-person round-robin fix.
 * CPU1 Re-ID publishes ONE evaluated face per tick (Trump -> VIP2 -> bystander -> Trump ...).
 * r123 wiped hyst_pending_gid on every tick that re-confirmed the lower-priority active VIP or
 * matched nobody, so VIP #1 could never collect confirm_frames=2. Pending is now cleared ONLY
 * when it (a) left SelectionList/SubjectDb, (b) itself failed Re-ID, (c) went stale after
 * Z8_FP_PEND_MAX_MISS_TICKS distinct publishes without re-confirmation (the worker pins
 * pending_gid for re-evaluation, so this is >= 3 real retries), (d) cannot out-rank a visible
 * active VIP, or (e) was replaced by a strictly higher-priority candidate. False-positive
 * protection is unchanged: promotion still needs confirm_frames DISTINCT valid matches of the
 * SAME gid (each passing sim threshold + margin + freshness).
 * Pending meta lives in FPQG.pending_meta. Rank bits [15:8] belong to active_gen.
 *   [3:0] = publishes since pending was last (re)confirmed, [7:4] = ~pending_rank nibble
 *   (all-zero after any external reset == lowest priority 15). */
#define Z8_FP_PEND_MAX_MISS_TICKS 6u

static const z8_subject_group_t *fp_db_find_active_human_group(
    const z8_subject_db_t *db, int32_t gid, int32_t *out_cx);

/* Returns 1 when cand_gid has just reached eff_confirm and must be promoted by the caller.
 * ctl: [0] = is_new_reid, [1] = active VIP still visible, [2] = have_snap,
 *      [15:8] = active_rank (255 = none). */
FP_R124_HIL_SECTION static int fp_hyst_pending_update(
    volatile z8_faceprio_state_t *st,
    const z8_selection_list_t    *sl,
    const z8_subject_db_t        *db,
    int32_t                       cand_gid,
    uint32_t                      cand_rank,
    int32_t                       snap_gid,
    uint32_t                      eff_confirm,
    uint32_t                      ctl
) {
    z8_fp_quar_gen_t *qg = fp_quar_gen();
    uint32_t meta      = st->hyst_pending_gid >= 0 ? qg->pending_meta : 0u;
    uint32_t miss      = meta & 0xFu;
    uint32_t prank     = (~meta >> 4u) & 0xFu;
    uint32_t crank     = (cand_rank < 15u) ? cand_rank : 15u;
    uint32_t arank     = (ctl >> 8u) & 0xFFu;
    int      fresh     = (int)(ctl & 1u);
    int      act_vis   = (int)((ctl >> 1u) & 1u);
    int      have_snap = (int)((ctl >> 2u) & 1u);
    int32_t  act       = st->hyst_active_gid;
    int32_t  pend      = st->hyst_pending_gid;
    uint32_t streak    = st->hyst_confirm_streak;
    int      promote   = 0;

    if ((st->flags & Z8_FP_FLAG_DIAG_DISABLE_HYST_RR_FIX) != 0u) {
        /* Runtime A/B toggle: exact legacy r123 wipe-on-other-face behavior */
        if (cand_gid >= 0) {
            if (cand_gid == act) {
                pend   = -1;
                streak = 0u;
            } else if (!(act >= 0 && act_vis && arank < cand_rank) && fresh) {
                if (cand_gid == pend) {
                    streak++;
                } else {
                    pend   = cand_gid;
                    streak = 1u;
                }
                if (streak >= eff_confirm) {
                    promote = 1;
                    pend    = -1;
                    streak  = 0u;
                }
            }
        } else if (fresh || !have_snap) {
            pend   = -1;
            streak = 0u;
        }
        st->hyst_pending_gid    = pend;
        st->hyst_confirm_streak = streak;
        qg->pending_meta = 0u;
        return promote;
    }

    if (pend >= 0) {
        int present = sl ? (fp_find_entry_by_gid(sl, pend) >= 0)
                         : (fp_db_find_active_human_group(db, pend, (int32_t *)0) != NULL);
        if (!present || pend == act ||
            (fresh && snap_gid == pend && cand_gid != pend) ||
            (act >= 0 && act_vis && prank > arank)) {
            pend = -1;
        }
    }
    if (fresh) {
        int demoting = (act >= 0 && act_vis && arank < cand_rank);
        if (cand_gid >= 0 && cand_gid != act && !demoting) {
            if (cand_gid == pend) {
                streak++;
                miss = 0u;
            } else if (pend < 0 || crank < prank) {
                pend   = cand_gid;
                streak = 1u;
                miss   = 0u;
                prank  = crank;
            } else {
                miss++;
            }
            if (pend == cand_gid && streak >= eff_confirm) {
                promote = 1;
                pend    = -1;
            }
        } else if (pend >= 0) {
            miss++;
        }
        if (miss >= Z8_FP_PEND_MAX_MISS_TICKS) pend = -1;
    }
    if (pend < 0) {
        streak = 0u;
        miss   = 0u;
        prank  = 15u;
    }
    st->hyst_pending_gid    = pend;
    st->hyst_confirm_streak = streak;
    qg->pending_meta = (uint8_t)(miss | (((~prank) & 0xFu) << 4u));
    return promote;
}

FP_R124_HIL_SECTION static void fp_quar_gen_record(
    const z8_subject_db_t *db,
    uint32_t               mask,
    int                    replace
) {
    z8_fp_quar_gen_t *qg = fp_quar_gen();
    if (!qg) return;
    if (replace || qg->magic != Z8_FP_QUAR_GEN_MAGIC) {
        qg->valid_mask = 0u;
        qg->magic      = Z8_FP_QUAR_GEN_MAGIC;
    }
    if (!db || (mask & 0x03FFFFFFu) == 0u) return;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u) continue;
        int32_t gid = grp->group_id;
        if (gid < 0 || gid >= 26) continue;
        uint32_t bit = (1u << (uint32_t)gid);
        if ((mask & bit) != 0u && (replace || (qg->valid_mask & bit) == 0u)) {
            qg->gen16[gid]  = (uint16_t)(uint32_t)grp->generation_id;
            qg->valid_mask |= bit;
        }
    }
}

FP_R124_HIL_SECTION static int fp_quar_gen_blocks_reassoc(int32_t gid, int32_t gen_id) {
    if (gid < 0 || gid >= 26) return 1;
    const z8_fp_quar_gen_t *qg = fp_quar_gen();
    if (!qg || qg->magic != Z8_FP_QUAR_GEN_MAGIC) return 1;
    uint32_t bit = (1u << (uint32_t)gid);
    if ((qg->valid_mask & bit) == 0u) return 1;
    return (qg->gen16[gid] == (uint16_t)(uint32_t)gen_id) ? 1 : 0;
}

FP_R110_SECTION static inline void fp_shadow_reset(z8_fp_a0_state_t *a0) {
    a0->shadow_coast_age      = 0xFFu;
    a0->shadow_meta           = 0xFFu;
    a0->shadow_cx_q2          = 0;
    a0->shadow_cy_q2          = 0;
    a0->shadow_vx_q2          = 0;
    a0->shadow_vy_q2          = 0;
    a0->shadow_w_h2           = 0u;
    a0->shadow_h_h2           = 0u;
    a0->shadow_bystander_mask = (31u << 26u);
    fp_quar_gen_record((const z8_subject_db_t *)0, 0u, 1);
}

/* P0 RC3 Zero-Lag Handover Reader (linked into .face_reid_p0.text.hook):
 * Reads CPU1 p0_reid_fsm's authoritative decision from P0_REID_MBOX (Zero-LL/SC seqlock),
 * checking reset-epoch and frame freshness so Hook A0/A1 can promote confirmed locks in
 * 1 CV frame (eliminating duplicate confirm_frames=2 lag & preserving T_track holds). */
FP_P0_REID_HOOK_SEC static int fp_p0_try_read_decision(
    volatile const z8_faceprio_state_t *st,
    uint32_t                            frame_id,
    z8_p0_reid_dec_snap_t              *out
) {
    if (!z8_p0_reid_mbox_read_dec(fp_p0_reid_mbox(), out)) {
        return 0;
    }
    const volatile z8_nf_ctrl_view_t *c = fp_nf_ctrl();
    if (c && __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC) {
        uint32_t cur_ep = __atomic_load_n(&c->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE);
        if (out->birth_epoch != cur_ep) {
            return 0;
        }
    }
    uint32_t age = frame_id - out->frame_id;
    uint32_t max_stale = (st && st->max_stale_frames) ? st->max_stale_frames : Z8_FP_DEFAULT_MAX_STALE_FRAMES;
    uint32_t max_act_stale = (max_stale <= 0x7FFFFFFFu) ? (max_stale * 2u) : 0xFFFFFFFFu;
    if (age <= max_stale) {
        return 1;
    }
    if (st && st->hyst_active_gid >= 0 &&
        out->out.state == (uint8_t)P0_STATE_LOCKED &&
        out->out.active_gid == st->hyst_active_gid &&
        age <= max_act_stale) {
        return 1;
    }
    return 0;
}

/* P0 r3 Native Camera-Frame Hook A0 Telemetry (linked into .face_reid_p0.text.hook):
 * Exclusively writes Lines 0..1 of Z8FaceP0A0Telem ('P0A0' @ 0x0A1171FA00);
 * NEVER writes to CPU1-owned Z8FaceP0ReidMbox! Deduplicates all counters strictly by
 * frame_id so real camera FPS, promotion success, HeadInd redirect, true SS disagreement,
 * max consecutive disagree streak, and lock-to-SS latency are measured at full native rate. */
FP_P0_REID_HOOK_SEC static void fp_p0_a0_telem_record(
    volatile const z8_faceprio_state_t *st,
    uint32_t                            frame_id,
    uint32_t                            now_ms,
    int32_t                             target_gid,
    int32_t                             inject_gid,
    int32_t                             post_ss_gid,
    int                                 promoted_ok
) {
    volatile Z8FaceP0A0Telem *tb = fp_p0_a0_telem();
    if (!tb) return;

    uint32_t req = z8_p0_ldar_u32(&tb->reset_req_seq);
    uint32_t need_init = (z8_p0_ldar_u32(&tb->magic) != Z8_P0_A0_TELEM_MAGIC ||
                          tb->reset_ack_seq != req) ? 1u : 0u;
    uint32_t s = need_init ? 0u : z8_p0_ldar_u32(&tb->telem_seq);
    z8_p0_stlr_u32(&tb->telem_seq, (s + 1u) | 1u);
    z8_p0_dmb_ishst();

    if (need_init) {
        tb->abi_ver              = Z8_P0_MBOX_ABI_VER;
        tb->reset_ack_seq        = req;
        tb->hook_calls           = 0u;
        tb->unique_fids          = 0u;
        tb->p0_locked_fids       = 0u;
        tb->a0_promoted_fids     = 0u;
        tb->head_redirect_fids   = 0u;
        tb->ss_disagree_fids     = 0u;
        tb->cur_consec_disagree  = 0u;
        tb->max_consec_disagree  = 0u;
        tb->last_lock_to_ss_fids = 0u;
        tb->max_lock_to_ss_fids  = 0u;
        tb->last_fid             = 0xFFFFFFFFu;
        tb->first_ts_ms          = now_ms;
        tb->last_ts_ms           = now_ms;
        tb->last_lock_dec_seq    = 0u;
        tb->lock_synced_dec_seq  = 0u;
        tb->last_p0_gid          = -1;
        tb->last_inject_gid      = -1;
        tb->last_post_ss_gid     = -1;
        tb->p0_unlocked_fids     = 0u;
        tb->p0_pause_fids        = 0u;
        tb->p0_coast_fids        = 0u;
        tb->lock_sync_events     = 0u;
        tb->magic                = Z8_P0_A0_TELEM_MAGIC;
    }

    tb->hook_calls++;
    if (frame_id != tb->last_fid) {
        tb->last_fid = frame_id;
        tb->unique_fids++;
        if (tb->first_ts_ms == 0u) tb->first_ts_ms = now_ms;
        tb->last_ts_ms       = now_ms;
        tb->last_inject_gid  = inject_gid;
        tb->last_post_ss_gid = post_ss_gid;

        z8_p0_reid_dec_snap_t p0d;
        int have_p0 = fp_p0_try_read_decision(st, frame_id, &p0d);
        if (have_p0) {
            if (p0d.out.state == (uint8_t)P0_STATE_LOCKED &&
                p0d.out.blue_box_authorized != 0u &&
                p0d.out.active_gid >= 0) {
                tb->p0_locked_fids++;
                tb->last_p0_gid = p0d.out.active_gid;
                if (tb->last_lock_dec_seq != p0d.dec_seq &&
                    tb->lock_synced_dec_seq != p0d.dec_seq) {
                    tb->last_lock_dec_seq = p0d.dec_seq;
                }
                if (target_gid >= 0 && inject_gid >= 0 && inject_gid != target_gid) {
                    tb->head_redirect_fids++;
                }
                int ss_agree = (promoted_ok != 0 && target_gid == p0d.out.active_gid) ? 1 : 0;
                if (ss_agree) {
                    tb->a0_promoted_fids++;
                    tb->cur_consec_disagree = 0u;
                    if (tb->lock_synced_dec_seq != p0d.dec_seq) {
                        uint32_t lag = (frame_id >= p0d.frame_id) ? (frame_id - p0d.frame_id) : 0u;
                        if (lag <= 1000u) {
                            tb->last_lock_to_ss_fids = lag;
                            if (lag > tb->max_lock_to_ss_fids) tb->max_lock_to_ss_fids = lag;
                            tb->lock_sync_events++;
                        }
                        tb->lock_synced_dec_seq = p0d.dec_seq;
                    }
                } else {
                    tb->ss_disagree_fids++;
                    tb->cur_consec_disagree++;
                    if (tb->cur_consec_disagree > tb->max_consec_disagree) {
                        tb->max_consec_disagree = tb->cur_consec_disagree;
                    }
                }
            } else {
                tb->last_p0_gid         = -1;
                tb->cur_consec_disagree = 0u;
                if (p0d.out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE) tb->p0_pause_fids++;
                else if (p0d.out.state == (uint8_t)P0_STATE_COASTING)  tb->p0_coast_fids++;
                else                                                   tb->p0_unlocked_fids++;
            }
        }
    }

    z8_p0_dmb_ishst();
    z8_p0_stlr_u32(&tb->telem_seq, (s + 2u) & ~1u);
}

/* P0 RC3 Zero-Lag Fast Path helpers (linked into .face_reid_p0.text.hook so
 * .af_r113 and .face_ux grow by < 48 B total!) */
FP_P0_REID_HOOK_SEC static int fp_p0_a1_fast_path(
    volatile z8_faceprio_state_t *st,
    const z8_commit_ctx_t        *ctx,
    int32_t                      *out_cx,
    int32_t                      *out_person,
    uint32_t                     *out_rank,
    int                          *out_idx
) {
    z8_p0_reid_dec_snap_t p0d;
    if (!fp_p0_try_read_decision(st, ctx->frame_id, &p0d)) {
        return 0;
    }
    const z8_selection_list_t *sl = ctx->selection_list;
    uint32_t p0_tag = ((((p0d.dec_seq & 0xFFu) << 8u) | (p0d.frame_id & 0xFFu)) | 1u) & 0xFFFFu;
    uint32_t packed_ar0 = st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK];
    uint32_t prev_tag0  = (packed_ar0 >> 16u) & 0xFFFFu;
    uint32_t max_hold0  = st->hold_frames ? st->hold_frames : Z8_FP_DEFAULT_HOLD_FRAMES;
    if (p0d.out.state == (uint8_t)P0_STATE_LOCKED &&
        p0d.out.blue_box_authorized != 0u &&
        p0d.out.active_gid >= 0) {
        int p0_idx = fp_find_entry_by_gid(sl, p0d.out.active_gid);
        if (p0_idx >= 0) {
            st->hyst_active_gid     = p0d.out.active_gid;
            st->hyst_pending_gid    = -1;
            st->hyst_confirm_streak = 0u;
            st->hyst_hold_remaining = max_hold0;
            z8_fp_quar_gen_t *qg = fp_quar_gen();
            if (qg) qg->pending_meta = 0u;
            st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] =
                ((p0_tag & 0xFFFFu) << 16u) |
                (packed_ar0 & 0xFF00u) |
                ((uint32_t)p0d.out.active_prio_rank & 0xFFu);
            int32_t cx = 0;
            if (fp_resolve_face_cx(ctx->db, &sl->entries[p0_idx], &cx)) {
                *out_cx = cx;
            } else {
                *out_cx = (int32_t)sl->entries[p0_idx].rect_x + ((int32_t)sl->entries[p0_idx].rect_w / 2);
            }
            if (out_person) *out_person = p0d.out.active_person;
            if (out_rank)   *out_rank   = (uint32_t)p0d.out.active_prio_rank;
            *out_idx = p0_idx;
            return 1;
        }
    } else if (p0d.out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE ||
               (p0d.out.state == (uint8_t)P0_STATE_UNLOCKED && p0_tag != prev_tag0 &&
                (p0d.out.out_flags & (P0_OUT_FLAG_CONFLICT_PAUSE | P0_OUT_FLAG_REVOKED |
                                      P0_OUT_FLAG_GEN_RECYCLED | P0_OUT_FLAG_TELEPORT_REJ)) != 0u)) {
        st->hyst_active_gid     = -1;
        st->hyst_pending_gid    = -1;
        st->hyst_confirm_streak = 0u;
        st->hyst_hold_remaining = 0u;
        z8_fp_quar_gen_t *qg = fp_quar_gen();
        if (qg) qg->pending_meta = 0u;
        if (p0d.out.state != (uint8_t)P0_STATE_CONFLICT_PAUSE) {
            z8_fp_a0_state_t *a0h = fp_a0_state();
            if (a0h && a0h->magic == Z8_FP_A0_STATE_MAGIC) fp_shadow_reset(a0h);
        }
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((p0_tag & 0xFFFFu) << 16u) | 255u;
        fp_publish_blue_status(0, -1, -1, 255u);
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        *out_idx = -1;
        return 1;
    }
    return 0;
}

/* Mode 3 (REID) target selector with asymmetric priority hysteresis:
 *   - Fast promote (confirm_frames, default 3) when a higher-priority VIP appears.
 *   - Hold-protected demote: NEVER switch down to a lower-priority VIP while the
 *     currently locked higher-priority VIP still has hold_remaining > 0 (brief head turn!). */
FP_R116_HOOK_SECTION static int fp_select_reid_hysteresis(
    volatile z8_faceprio_state_t *st,
    const z8_commit_ctx_t *ctx,
    int is_new_fid,
    int32_t *out_cx,
    int32_t *out_person,
    uint32_t *out_rank
) {
    const z8_selection_list_t *sl = ctx->selection_list;
    int p0_idx = -1;
    if (fp_p0_a1_fast_path(st, ctx, out_cx, out_person, out_rank, &p0_idx)) {
        return p0_idx;
    }
    z8_reid_publish_t snap;
    int valid_match = 0;
    int32_t cand_gid = -1;
    int32_t cand_person = -1;
    uint32_t cand_rank = 255u;
    uint32_t cur_reid_tag = 0u;
    uint32_t mr_word = 0u;
    int      have_snap = fp_snapshot_reid_out(&st->reid_out, &snap);
    int      strong_cold_reid = 0;

    if (have_snap) {
        /* Deduplicate 120 Hz Hook A1 calls against CPU1's ~5-10 Hz publish cadence so
         * a single marginal false-positive snapshot can NEVER satisfy confirm_frames! */
        cur_reid_tag = ((((snap.seq & 0xFFu) << 8u) | (snap.matched_frame_id & 0xFFu)) | 1u) & 0xFFFFu;
        mr_word = st->reserved[Z8_FP_RES_MATCHED_PRIO_RANK];
        uint32_t age = ctx->frame_id - snap.matched_frame_id;
        uint32_t max_stale = st->max_stale_frames ? st->max_stale_frames : Z8_FP_DEFAULT_MAX_STALE_FRAMES;
        uint32_t max_act_stale = (max_stale <= 0x7FFFFFFFu) ? (max_stale * 2u) : 0xFFFFFFFFu;
        int32_t margin = snap.matched_sim_q15 - snap.second_sim_q15;
        int32_t eff_th = st->sim_thresh_q15;
        if (eff_th == Z8_FP_DEFAULT_SIM_THRESH_Q15) {
            uint32_t w_th = st->reserved[Z8_FP_RES_EFF_THRESH_Q15];
            if (w_th >= 6554u && w_th <= 30000u) {
                eff_th = (int32_t)w_th;
            } else if (st->active_backend == Z8_FP_BACKEND_XM6_NEUPRO) {
                eff_th = Z8_FP_R8_DEFAULT_SIM_THRESH_Q15; /* 15073 = 0.460 */
            }
        }
        if ((mr_word & (Z8_FP_MR_FLAG_CONFLICT_REJECT | Z8_FP_MR_FLAG_HARD_REVOKE)) == 0u &&
            snap.matched_gid >= 0 &&
            snap.matched_sim_q15 >= eff_th &&
            margin >= st->margin_q15 &&
            fp_find_entry_by_gid(sl, snap.matched_gid) >= 0) {
            if (age <= max_stale ||
                (st->hyst_active_gid >= 0 && snap.matched_gid == st->hyst_active_gid && age <= max_act_stale)) {
                valid_match = 1;
                cand_gid    = snap.matched_gid;
                cand_person = snap.matched_person;
                cand_rank   = mr_word & 0xFFu;
                if (cand_rank > 255u) cand_rank = 255u;
                if (age <= 4u &&
                    snap.second_sim_q15 > -32768 &&
                    snap.matched_sim_q15 >= eff_th + 3277 &&
                    margin >= (st->margin_q15 > 0 ? st->margin_q15 * 2 : 3277)) {
                    int other_human = 0;
                    int32_t sn = sl->count;
                    if (sn > (int32_t)Z8_MAX_SELECTION_ENTRIES) sn = (int32_t)Z8_MAX_SELECTION_ENTRIES;
                    for (int32_t si = 0; si < sn; ++si) {
                        int32_t dummy_cx = 0;
                        if (sl->entries[si].action_mode != 0u &&
                            sl->entries[si].group_id != snap.matched_gid &&
                            fp_resolve_face_cx(ctx->db, &sl->entries[si], &dummy_cx)) {
                            other_human = 1;
                            break;
                        }
                    }
                    if (!other_human) {
                        strong_cold_reid = 1;
                    }
                }
            }
        }
    }

    uint32_t req_confirm = st->confirm_frames ? st->confirm_frames : Z8_FP_DEFAULT_CONFIRM_FRAMES;
    uint32_t max_hold    = st->hold_frames    ? st->hold_frames    : Z8_FP_DEFAULT_HOLD_FRAMES;
    uint32_t packed_ar   = st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK];
    uint32_t active_rank = packed_ar & 0xFFu;
    uint32_t prev_tag    = (packed_ar >> 16u) & 0xFFFFu;
    int      is_new_reid = (have_snap && cur_reid_tag != prev_tag) ? 1 : 0;
    if (st->hyst_active_gid < 0) active_rank = 255u;

    if (have_snap && is_new_reid && snap.matched_gid < 0 &&
        (mr_word & (Z8_FP_MR_FLAG_CONFLICT_REJECT | Z8_FP_MR_FLAG_HARD_REVOKE)) != 0u) {
        int32_t old_act = st->hyst_active_gid;
        st->hyst_active_gid     = -1;
        st->hyst_pending_gid    = -1;
        st->hyst_confirm_streak = 0u;
        st->hyst_hold_remaining = 0u;
        {
            z8_fp_quar_gen_t *qg = fp_quar_gen();
            if (qg) qg->pending_meta = 0u;
        }
        {
            z8_fp_a0_state_t *a0h = fp_a0_state();
            if (a0h && a0h->magic == Z8_FP_A0_STATE_MAGIC) {
                fp_shadow_reset(a0h);
            }
        }
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((cur_reid_tag & 0xFFFFu) << 16u) | 255u;
        fp_release_ss_gid_if_owned(st, old_act);
        fp_publish_blue_status(0, -1, -1, 255u);
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        return -1;
    }

    int active_still_in_sl = (st->hyst_active_gid >= 0 &&
                              fp_find_entry_by_gid(sl, st->hyst_active_gid) >= 0);

    (void)strong_cold_reid;
    if (valid_match) {
        if (cand_gid == st->hyst_active_gid) {
            st->hyst_hold_remaining = max_hold;
            active_rank = cand_rank;
        } else if (active_still_in_sl && active_rank < cand_rank) {
            /* Asymmetric priority protection: while a higher-priority VIP remains continuously
             * visible in SelectionList, NEVER demote down to a lower-priority VIP! */
            if (st->hyst_hold_remaining > 1u && is_new_fid) {
                st->hyst_hold_remaining--;
            } else if (st->hyst_hold_remaining == 0u) {
                st->hyst_hold_remaining = 1u;
            }
        }
    } else {
        if (st->hyst_active_gid >= 0) {
            if (active_still_in_sl) {
                /* 120 Hz half-press persistence: never expire a continuously visible VIP */
                if (st->hyst_hold_remaining > 1u && is_new_fid) {
                    st->hyst_hold_remaining--;
                } else if (st->hyst_hold_remaining == 0u) {
                    st->hyst_hold_remaining = 1u;
                }
            } else if (st->hyst_hold_remaining > 0u) {
                if (is_new_fid) st->hyst_hold_remaining--;
            } else {
                int32_t old_act = st->hyst_active_gid;
                st->hyst_active_gid = -1;
                active_rank = 255u;
                fp_release_ss_gid_if_owned(st, old_act);
            }
        }
    }
    if (fp_hyst_pending_update(st, sl, (const z8_subject_db_t *)0,
                               valid_match ? cand_gid : -1, cand_rank,
                               have_snap ? snap.matched_gid : -1,
                               ((mr_word & Z8_FP_MR_FLAG_P0_CONFIRMED) != 0u) ? 1u : req_confirm,
                               (uint32_t)is_new_reid | ((uint32_t)active_still_in_sl << 1u) |
                               ((uint32_t)have_snap << 2u) | ((active_rank & 0xFFu) << 8u))) {
        st->hyst_active_gid     = cand_gid;
        st->hyst_hold_remaining = max_hold;
        active_rank = cand_rank;
    }

    uint32_t save_tag = have_snap ? cur_reid_tag : prev_tag;
    st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((save_tag & 0xFFFFu) << 16u) |
                                               (st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] & 0xFF00u) |
                                               (active_rank & 0xFFu);

    if (st->hyst_active_gid < 0) {
        if (out_person) *out_person = -1;
        if (out_rank) *out_rank = 255u;
        return -1;
    }

    int idx = fp_find_entry_by_gid(sl, st->hyst_active_gid);
    if (idx < 0) {
        /* Active target left SelectionList completely -> release hold cleanly */
        int32_t old_act = st->hyst_active_gid;
        st->hyst_active_gid     = -1;
        st->hyst_hold_remaining = 0u;
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((save_tag & 0xFFFFu) << 16u) |
                                                   (st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] & 0xFF00u) | 255u;
        fp_release_ss_gid_if_owned(st, old_act);
        if (out_person) *out_person = -1;
        if (out_rank) *out_rank = 255u;
        return -1;
    }

    int32_t cx = 0;
    if (fp_resolve_face_cx(ctx->db, &sl->entries[idx], &cx)) {
        *out_cx = cx;
    } else {
        *out_cx = (int32_t)sl->entries[idx].rect_x + ((int32_t)sl->entries[idx].rect_w / 2);
    }
    if (out_person) *out_person = (cand_gid == st->hyst_active_gid) ? cand_person : snap.matched_person;
    if (out_rank) *out_rank = active_rank;
    return idx;
}

/* Strict-aligned word-by-word copy of 0x5C B (23 u32 words) without SIMD/memcpy */
static void fp_copy_entry_words(volatile uint32_t *dst, const z8_selection_entry_t *src) {
    const uint32_t *s = (const uint32_t *)src;
    for (uint32_t i = 0u; i < (sizeof(z8_selection_entry_t) / 4u); ++i) {
        dst[i] = s[i];
    }
}

/* ============================================================================
 * r110 Hook Site A0 (0x40FEAE50): SubjectDb-Backed Multi-Person VIP Wrapper
 * Linked into .face_vault.r110 (0x40A14000, 0 B .ai_core pressure!)
 * ============================================================================ */

FP_R110_SECTION static inline int32_t fp_abs32(int32_t v) {
    return (v < 0) ? -v : v;
}

FP_R110_SECTION static inline int32_t fp_clamp32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

FP_R110_SECTION static inline int32_t fp_oct_dist(int32_t dx, int32_t dy) {
    int32_t ax = fp_abs32(dx), ay = fp_abs32(dy);
    return (ax >= ay) ? (ax + (ay >> 1)) : (ay + (ax >> 1));
}

FP_R110_SECTION static int fp_det_mode_changed(z8_fp_a0_state_t *a0, const z8_subject_db_t *db) {
    if (!a0 || !db) return 0;
    /* Pack detector_flags rolling state in upper 30 bits of a0->handled_valid (bit 0 = handled_valid):
     *   [5:1]   = cur 16-pulse union mask (5b)
     *   [10:6]  = pulse count 0..16 (5b)
     *   [15:11] = committed mode mask (5b)
     *   [20:16] = all-zero streak 0..16 (5b)
     *   [21]    = committed_inited (1b)
     *   [29:22] = bare-metal menu reg snapshot (8b) */
    uint32_t hv = a0->handled_valid;
    uint32_t hv_low = hv & 3u;
    uint32_t bm_reg = (hv >> 22u) & 0xFFu;
    int changed = 0;
#ifndef Z8_FACEPRIO_HOST_TEST
    {
        /* r131: On real Z8 hardware, subject-detection menu registers + SS_SUBJ_DET_ENABLE
         * are the exact authoritative mode-change signal. Never feed native Auto-mode
         * detector_flags[] rotation into c_mask (that caused 7-9 Hz blue<->white/yellow
         * flicker in Auto mode by repeatedly calling fp_reset_reid_hyst_and_epoch!). */
        (void)db;
        uint32_t pv  = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
        uintptr_t mva = (pv != 0u) ? (uintptr_t)Z8_DRAM_VIDEO_SUBJ_DETECT_VA
                                   : (uintptr_t)Z8_DRAM_PHOTO_SUBJ_DETECT_VA;
        uint32_t md  = *(const volatile uint32_t *)mva & 0x0Fu;
        uint32_t sen = *(const volatile uint8_t *)(uintptr_t)Z8_DRAM_SS_SUBJ_DET_ENABLE ? 0x10u : 0u;
        uint32_t cur_bm = 0x80u | sen | md;
        if ((bm_reg & 0x80u) != 0u && bm_reg != cur_bm) {
            changed = 1;
        }
        a0->handled_valid = hv_low | ((cur_bm & 0xFFu) << 22u);
        return changed;
    }
#else
    /* 4.63: Keep host rolling detector_flags state in bits [22:2] so bit 1 (Route C1) never collides! */
    uint32_t w_mask = (hv >> 2u)  & 0x1Fu;
    uint32_t w_cnt  = (hv >> 7u)  & 0x1Fu;
    uint32_t c_mask = (hv >> 12u) & 0x1Fu;
    uint32_t z_cnt  = (hv >> 17u) & 0x1Fu;
    uint32_t c_init = (hv >> 22u) & 1u;
    (void)bm_reg;
    uint32_t cur_m = ((db->detector_flags[0] != 0u) ? 1u  : 0u) |
                     ((db->detector_flags[1] != 0u) ? 2u  : 0u) |
                     ((db->detector_flags[2] != 0u) ? 4u  : 0u) |
                     ((db->detector_flags[3] != 0u) ? 8u  : 0u) |
                     ((db->detector_flags[4] != 0u) ? 16u : 0u);
    if (cur_m != 0u) {
        z_cnt = 0u;
        if (c_init && (cur_m & ~c_mask) != 0u) {
            changed = 1;
            c_mask  = cur_m;
            w_mask  = cur_m;
            w_cnt   = 1u;
        } else {
            w_mask |= cur_m;
            w_cnt++;
            if (w_cnt >= 16u) {
                if (c_init && w_mask != c_mask) changed = 1;
                c_mask = w_mask;
                c_init = 1u;
                w_mask = 0u;
                w_cnt  = 0u;
            }
        }
    } else if (c_init && c_mask != 0u) {
        if (z_cnt < 16u) z_cnt++;
        if (z_cnt >= 16u) {
            changed = 1;
            c_mask  = 0u;
            w_mask  = 0u;
            w_cnt   = 0u;
        }
    }

    a0->handled_valid = hv_low |
                        ((w_mask & 0x1Fu) << 2u)  |
                        ((w_cnt  & 0x1Fu) << 7u)  |
                        ((c_mask & 0x1Fu) << 12u) |
                        ((z_cnt  & 0x1Fu) << 17u) |
                        ((c_init & 1u)    << 22u);
    return changed;
#endif
}

/* fp_shadow_reset moved above fp_select_reid_hysteresis for shared A0/A1 hard-revoke cleanup */

/* Single-writer FPDV & hysteresis transition invalidator (0 LL/SC, linked in .af_r113.r116) */
FP_R116_HOOK_SECTION static void fp_reset_reid_hyst_and_epoch(
    volatile z8_faceprio_state_t *st,
    int                           force_epoch
) {
    z8_fp_a0_state_t *a0 = fp_a0_state();
    int a0_was_reid = 0;
    if (a0) {
        if (a0->magic != Z8_FP_A0_STATE_MAGIC) {
            for (uint32_t i = 0u; i < sizeof(*a0) / 4u; ++i) {
                ((uint32_t *)a0)[i] = 0u;
            }
            a0->handled_frame_id = 0xFFFFFFFFu;
            a0->orig_primary_gid = -1;
            a0->chosen_gid       = -1;
            a0->matched_person   = -1;
            a0->matched_rank     = 255u;
            fp_shadow_reset(a0);
            a0->magic            = Z8_FP_A0_STATE_MAGIC;
            a0_was_reid          = 1;
        } else {
            a0_was_reid = ((a0->prev_enroll_active & 2u) != 0u) ? 1 : 0;
            a0->prev_enroll_active = (uint8_t)(a0->prev_enroll_active & ~2u);
            fp_shadow_reset(a0);
        }
    }

    int hyst_dirty = (st->hyst_active_gid >= 0 ||
                      st->hyst_pending_gid >= 0 ||
                      st->hyst_confirm_streak != 0u ||
                      st->hyst_hold_remaining != 0u ||
                      st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] != 255u);
    fp_release_ss_gid_if_owned(st, st->hyst_active_gid);
    st->hyst_active_gid                      = -1;
    st->hyst_pending_gid                     = -1;
    st->hyst_confirm_streak                  = 0u;
    st->hyst_hold_remaining                  = 0u;
    st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = 255u;

    volatile z8_nf_ctrl_view_t *ctrl = fp_nf_ctrl();
    if (ctrl && ctrl->magic == Z8_NF_CTRL_MAGIC) {
        uint32_t cur_ep = __atomic_load_n(&ctrl->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE);
        volatile const z8_fp_dv_mbox_t *dv = fp_dv_mbox();
        int dv_live = (dv && dv->magic == Z8_FP_DV_MBOX_MAGIC &&
                       dv->active != 0u && dv->birth_epoch == cur_ep) ? 1 : 0;
        if (force_epoch || a0_was_reid || hyst_dirty || dv_live) {
            __atomic_store_n(&ctrl->reserved[Z8_NF_RES_AF_RESET_EPOCH], cur_ep + 1u, __ATOMIC_RELEASE);
        }
    }
}

FP_R110_SECTION static const z8_subject_group_t *fp_db_find_human_geom_ex(
    const z8_subject_db_t *db,
    int32_t                gid,
    int                    allow_torso,
    z8_rect16_t           *out_rect,
    uint32_t              *out_is_head
) {
    if (!db || gid < 0) return (const z8_subject_group_t *)0;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id != gid) {
            continue;
        }
        for (uint32_t k = 0u; k < 2u; ++k) {
            uint32_t cat = (k == 0u) ? (uint32_t)Z8_CAT_FACE_IND : (uint32_t)Z8_CAT_HEAD_IND;
            int8_t slot = grp->part_slot[cat];
            if (slot < 0 || slot >= (int8_t)Z8_MAX_PARTS_PER_CAT) continue;
            const z8_subject_part_t *part = &db->banks[cat].parts[(uint32_t)slot];
            if (part->state != Z8_SUBJ_STATE_ACTIVE || part->expired_flag != 0u) continue;
            z8_rect16_t r = z8_part_get_rect(part);
            if (r.w > 0 && r.h > 0) {
                if (out_rect)    *out_rect    = r;
                if (out_is_head) *out_is_head = (k == 1u) ? 1u : 0u;
                return grp;
            }
        }
        if (allow_torso) {
            /* 180-degree back-view VIP persistence: synthesize upper-cranial head anchor from BodyInd */
            int8_t bslot = grp->part_slot[Z8_CAT_BODY_IND];
            if (bslot >= 0 && bslot < (int8_t)Z8_MAX_PARTS_PER_CAT) {
                const z8_subject_part_t *bpart = &db->banks[Z8_CAT_BODY_IND].parts[(uint32_t)bslot];
                if (bpart->state == Z8_SUBJ_STATE_ACTIVE && bpart->expired_flag == 0u) {
                    z8_rect16_t br = z8_part_get_rect(bpart);
                    if (br.w > 0 && br.h > 0) {
                        if (out_rect) {
                            int32_t cw = ((int32_t)br.w + 1) >> 1;
                            int32_t ch = (br.h > br.w) ? (((int32_t)br.h * 3 + 4) >> 3) : (((int32_t)br.h + 1) >> 1);
                            int32_t max_ch = (cw * 3) >> 1;
                            if (ch > max_ch && max_ch > 0) ch = max_ch;
                            int32_t cy = (br.h > br.w)
                                       ? ((int32_t)br.y - (((int32_t)br.h * 28) / 100))
                                       : ((int32_t)br.y - ((int32_t)br.h >> 2));
                            out_rect->x = br.x;
                            out_rect->y = (int16_t)(cy > 1 ? cy : 1);
                            out_rect->w = (int16_t)(cw > 2 ? cw : 2);
                            out_rect->h = (int16_t)(ch > 2 ? ch : 2);
                        }
                        if (out_is_head) *out_is_head = 1u;
                        return grp;
                    }
                }
            }
        }
        break;
    }
    return (const z8_subject_group_t *)0;
}

FP_R110_SECTION static const z8_subject_group_t *fp_db_find_human_geom(
    const z8_subject_db_t *db,
    int32_t                gid,
    z8_rect16_t           *out_rect,
    uint32_t              *out_is_head
) {
    return fp_db_find_human_geom_ex(db, gid, 0, out_rect, out_is_head);
}

FP_R110_SECTION static const z8_subject_group_t *fp_db_find_active_human_group(
    const z8_subject_db_t *db,
    int32_t                gid,
    int32_t               *out_cx
) {
    z8_rect16_t r;
    const z8_subject_group_t *grp = fp_db_find_human_geom_ex(db, gid, 0, &r, (uint32_t *)0);
    if (grp && out_cx) {
        *out_cx = (int32_t)r.x;
    }
    return grp;
}

FP_R110_SECTION static uint32_t fp_db_active_bystander_mask(
    const z8_subject_db_t *db,
    int32_t                exclude_gid
) {
    uint32_t mask = 0u;
    if (!db) return 0u;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u) continue;
        int32_t gid = grp->group_id;
        if (gid < 0 || gid == exclude_gid || (uint32_t)gid >= 26u) continue;
        /* Quarantine both frontal and back-turned (BodyInd-only) human bystanders! */
        if (fp_db_find_human_geom_ex(db, gid, 1, (z8_rect16_t *)0, (uint32_t *)0) != NULL) {
            mask |= (1u << (uint32_t)gid);
        }
    }
    return mask;
}

FP_R110_SECTION static uint32_t fp_db_count_and_select_extreme(
    const z8_subject_db_t *db,
    int                    pick_rightmost,
    int32_t               *out_best_gid,
    int32_t               *out_best_cx
) {
    uint32_t cnt = 0u;
    int32_t best_gid = -1;
    int32_t best_cx  = 0;
    if (!db) {
        if (out_best_gid) *out_best_gid = -1;
        return 0u;
    }
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u || grp->group_id < 0) {
            continue;
        }
        int32_t cx = 0;
        if (!fp_db_find_active_human_group(db, grp->group_id, &cx)) {
            continue;
        }
        cnt++;
        if (best_gid < 0) {
            best_gid = grp->group_id;
            best_cx  = cx;
        } else {
            int better = pick_rightmost
                ? ((cx > best_cx) || (cx == best_cx && grp->group_id < best_gid))
                : ((cx < best_cx) || (cx == best_cx && grp->group_id < best_gid));
            if (better) {
                best_gid = grp->group_id;
                best_cx  = cx;
            }
        }
    }
    if (out_best_gid) *out_best_gid = best_gid;
    if (out_best_cx)  *out_best_cx  = best_cx;
    return cnt;
}

#define Z8_FP_SHADOW_MAX_COAST_FRAMES 32u

static __attribute__((noinline)) int fp_sync_shadow_from_dv(
    volatile z8_faceprio_state_t *st,
    z8_fp_a0_state_t             *a0,
    const z8_subject_db_t        *db,
    uint32_t                      frame_id,
    uint32_t                      base_by_mask,
    int                           is_cold
) {
    volatile const z8_fp_dv_mbox_t *dvm = fp_dv_mbox();
    if (!dvm) return 0;
    const volatile z8_nf_ctrl_view_t *c = fp_nf_ctrl();
    uint32_t cur_ep = (c && __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_NF_CTRL_MAGIC)
                    ? __atomic_load_n(&c->reserved[Z8_NF_RES_AF_RESET_EPOCH], __ATOMIC_ACQUIRE)
                    : 0u;
    int dv_ok = 0;
    int16_t dcx = 0, dcy = 0, dw = 0, dh = 0;
    int8_t  dpidx = -1;
    uint8_t drank = 255u;
    for (uint32_t t = 0u; t < 2u; ++t) {
        uint32_t s1 = __atomic_load_n(&dvm->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) break;
        uint32_t dm_magic = dvm->magic;
        uint8_t  dm_act   = dvm->active;
        int8_t   dm_pidx  = dvm->person_idx;
        uint8_t  dm_rank  = dvm->prio_rank;
        uint32_t dm_fid   = dvm->frame_id;
        uint32_t dm_epoch = dvm->birth_epoch;
        dcx = dvm->cx; dcy = dvm->cy; dw = dvm->w; dh = dvm->h;
        fp_dmb_ishld();
        uint32_t s2 = __atomic_load_n(&dvm->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            int32_t age = (int32_t)(frame_id - dm_fid);
            if (dm_magic == Z8_FP_DV_MBOX_MAGIC && dm_act == 1u &&
                dm_pidx >= 0 && dm_rank < 16u && dm_epoch == cur_ep &&
                age >= -2 && age <= (int32_t)Z8_FP_DV_MAX_FRAME_AGE &&
                dw >= 8 && dh >= 8) {
                dpidx = dm_pidx;
                drank = dm_rank;
                dv_ok = 1;
            }
            break;
        }
    }
    if (!dv_ok) return 0;

    /* Never quarantine a SubjectDb group that Re-ID already recognized as a gallery VIP (S05/S09)! */
    int32_t reid_vip_gid = -1;
    z8_reid_publish_t rsnap;
    if (fp_snapshot_reid_out(&st->reid_out, &rsnap) &&
        rsnap.matched_gid >= 0 && rsnap.matched_person >= 0 &&
        (frame_id - rsnap.matched_frame_id) <= 24u) {
        reid_vip_gid = rsnap.matched_gid;
    }

    uint32_t by_m = base_by_mask & 0x03FFFFFFu;
    int32_t sep_w = (dw > 24) ? (int32_t)dw : 24;
    int32_t sep_h = (dh > 24) ? (int32_t)dh : 24;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *grp = &db->groups[g];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u) continue;
        int32_t gid = grp->group_id;
        if (gid < 0 || (uint32_t)gid >= 26u || gid == reid_vip_gid) continue;
        z8_rect16_t rr;
        if (fp_db_find_human_geom_ex(db, gid, 1, &rr, (uint32_t *)0) != NULL) {
            if (fp_abs32((int32_t)rr.x - (int32_t)dcx) > sep_w ||
                fp_abs32((int32_t)rr.y - (int32_t)dcy) > sep_h) {
                by_m |= (1u << (uint32_t)gid);
            }
        }
    }
    uint32_t hi_bits = is_cold ? (30u << 26u) : (a0->shadow_bystander_mask & ~0x03FFFFFFu);
    uint32_t p_nib = (dpidx >= 0 && dpidx < 15) ? (uint32_t)dpidx : 15u;
    uint32_t r_nib = (drank < 15u) ? (uint32_t)drank : 15u;
    a0->shadow_meta           = (uint8_t)((r_nib << 4u) | p_nib);
    a0->shadow_bystander_mask = hi_bits | by_m;
    fp_quar_gen_record(db, by_m, is_cold ? 1 : 0);
    a0->shadow_cx_q2 = (int16_t)fp_clamp32((int32_t)dcx * 4, 0, 2048 * 4);
    a0->shadow_cy_q2 = (int16_t)fp_clamp32((int32_t)dcy * 4, 0, 2048 * 4);
    a0->shadow_vx_q2 = 0;
    a0->shadow_vy_q2 = 0;
    a0->shadow_w_h2  = (uint8_t)fp_clamp32(((int32_t)dw + 1) >> 1, 1, 255);
    a0->shadow_h_h2  = (uint8_t)fp_clamp32(((int32_t)dh + 1) >> 1, 1, 255);
    /* Pin age near the 24f B1 shadow coast cap (22u warm = 2f blink bridge, 23u cold = 1f blink bridge)
     * so bystander quarantine endures indefinitely while FPDV is live, yet exits <= 2 ticks when VIP leaves! */
    a0->shadow_coast_age = is_cold ? 23u : 22u;
    return 1;
}

typedef struct fp_p0_a0_io {
    uint32_t frame_id;
    uint32_t max_hold;
    uint32_t prev_tag;
    uint32_t active_rank;
    uint32_t active_gen;
    uint32_t save_tag;
    int32_t  resolved_person;
    int      reassoc_hit;
} fp_p0_a0_io_t;

/* Returns: 0 = fall through to legacy reid_out, 1 = P0 locked & promoted, -1 = P0 paused/revoked */
FP_P0_REID_HOOK_SEC static int fp_p0_a0_fast_path(
    volatile z8_faceprio_state_t *st,
    z8_fp_a0_state_t             *a0,
    const z8_subject_db_t        *db,
    fp_p0_a0_io_t                *io,
    int32_t                      *out_person,
    uint32_t                     *out_rank
) {
    z8_p0_reid_dec_snap_t p0d;
    if (!fp_p0_try_read_decision(st, io->frame_id, &p0d)) {
        return 0;
    }
    uint32_t p0_tag = ((((p0d.dec_seq & 0xFFu) << 8u) | (p0d.frame_id & 0xFFu)) | 1u) & 0xFFFFu;
    int p0_is_new = (p0_tag != io->prev_tag) ? 1 : 0;
    io->save_tag = p0_tag;
    if (p0d.out.state == (uint8_t)P0_STATE_LOCKED &&
        p0d.out.blue_box_authorized != 0u &&
        p0d.out.active_gid >= 0) {
        const z8_subject_group_t *p0_grp =
            fp_db_find_human_geom_ex(db, p0d.out.active_gid, 1, (z8_rect16_t *)0, (uint32_t *)0);
        int p0_gen_ok = 1;
        if (p0_grp && p0d.active_gen_valid != 0u &&
            (p0_grp->generation_id & 0xFFFFu) != (uint32_t)p0d.active_gen16) {
            p0_gen_ok = 0;
        }
        if (p0_grp != NULL && p0_gen_ok) {
            int switched_gid = (st->hyst_active_gid != p0d.out.active_gid) ? 1 : 0;
            st->hyst_active_gid     = p0d.out.active_gid;
            st->hyst_hold_remaining = io->max_hold;
            st->hyst_pending_gid    = -1;
            st->hyst_confirm_streak = 0u;
            io->active_rank         = (uint32_t)p0d.out.active_prio_rank;
            z8_fp_quar_gen_t *qg = fp_quar_gen();
            if (qg) qg->pending_meta = 0u;
            if (switched_gid) {
                io->active_gen  = 0u;
                fp_shadow_reset(a0);
                io->reassoc_hit = 0;
            }
            io->resolved_person = p0d.out.active_person;
            return 1;
        }
    } else if (p0d.out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE) {
        int32_t old_act = st->hyst_active_gid;
        st->hyst_active_gid     = -1;
        st->hyst_pending_gid    = -1;
        st->hyst_confirm_streak = 0u;
        st->hyst_hold_remaining = 0u;
        z8_fp_quar_gen_t *qg = fp_quar_gen();
        if (qg) qg->pending_meta = 0u;
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((p0_tag & 0xFFFFu) << 16u) | 255u;
        fp_release_ss_gid_if_owned(st, old_act);
        fp_publish_blue_status(0, -1, -1, 255u);
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        return -1;
    } else if (p0d.out.state == (uint8_t)P0_STATE_UNLOCKED && p0_is_new &&
               (p0d.out.out_flags & (P0_OUT_FLAG_REVOKED | P0_OUT_FLAG_GEN_RECYCLED |
                                     P0_OUT_FLAG_TELEPORT_REJ | P0_OUT_FLAG_CONFLICT_PAUSE)) != 0u) {
        int32_t old_act = st->hyst_active_gid;
        st->hyst_active_gid     = -1;
        st->hyst_pending_gid    = -1;
        st->hyst_confirm_streak = 0u;
        st->hyst_hold_remaining = 0u;
        z8_fp_quar_gen_t *qg = fp_quar_gen();
        if (qg) qg->pending_meta = 0u;
        fp_shadow_reset(a0);
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((p0_tag & 0xFFFFu) << 16u) | 255u;
        fp_release_ss_gid_if_owned(st, old_act);
        fp_publish_blue_status(0, -1, -1, 255u);
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        return -1;
    } else if (p0d.out.state == (uint8_t)P0_STATE_UNLOCKED &&
               p0d.out.blue_box_authorized == 0u &&
               st->hyst_active_gid < 0) {
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((p0_tag & 0xFFFFu) << 16u) | 255u;
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        return -1;
    }
    return 0;
}

FP_ENROLL_R111_SECTION static int32_t fp_db_select_reid_hysteresis(
    volatile z8_faceprio_state_t *st,
    z8_fp_a0_state_t             *a0,
    const z8_subject_db_t        *db,
    uint32_t                      frame_id,
    int                           is_new_fid,
    uint32_t                      human_cnt,
    int32_t                      *out_cx,
    int32_t                      *out_person,
    uint32_t                     *out_rank
) {
    uint32_t req_confirm = st->confirm_frames ? st->confirm_frames : Z8_FP_DEFAULT_CONFIRM_FRAMES;
    uint32_t max_hold    = st->hold_frames    ? st->hold_frames    : Z8_FP_DEFAULT_HOLD_FRAMES;
    uint32_t packed_ar   = st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK];
    uint32_t active_rank = packed_ar & 0xFFu;
    uint32_t active_gen  = (packed_ar >> 8u) & 0xFFu;
    uint32_t prev_tag    = (packed_ar >> 16u) & 0xFFFFu;
    if (st->hyst_active_gid < 0) {
        active_rank = 255u;
        active_gen  = 0u;
    }

    /* Guard against external resets/mutations of st->hyst_active_gid */
    uint32_t sh_prev_gid = (a0->shadow_bystander_mask >> 26u) & 0x1Fu;
    if (st->hyst_active_gid < 0 && a0->shadow_coast_age == 0u) {
        fp_shadow_reset(a0);
        sh_prev_gid = 31u;
    } else if (st->hyst_active_gid >= 0 && (uint32_t)st->hyst_active_gid < 26u &&
               a0->shadow_coast_age != 0xFFu && sh_prev_gid != (uint32_t)st->hyst_active_gid) {
        fp_shadow_reset(a0);
        sh_prev_gid = 31u;
    }

    /* Post-Occlusion Cross-GID VIP Continuity:
     * If a confirmed VIP briefly disappeared behind an occluder (1..32 frames) and re-emerges
     * at the predicted trajectory with a new Nikon group_id before slow 4 Hz CPU1 Re-ID runs,
     * immediately re-associate hyst_active_gid while strictly rejecting all known bystanders! */
    int reassoc_hit = 0;
#ifndef Z8_FACEPRIO_HOST_TEST
    /* r132: Rapid camera PAN (gyro==1) invalidates shadow_coast so panning to a new
     * person never paints a stranger blue before FACENP Re-ID runs! */
    if (st->hyst_active_gid < 0 &&
        a0->shadow_coast_age >= 1u &&
        a0->shadow_coast_age <= Z8_FP_SHADOW_MAX_COAST_FRAMES &&
        *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_CV_GYRO_STATE == 1u) {
        fp_shadow_reset(a0);
    }
#endif
    if (st->hyst_active_gid < 0 &&
        a0->shadow_coast_age >= 1u &&
        a0->shadow_coast_age <= Z8_FP_SHADOW_MAX_COAST_FRAMES &&
        db != NULL) {
        if (is_new_fid) {
            int32_t ncx = (int32_t)a0->shadow_cx_q2 + (int32_t)a0->shadow_vx_q2;
            int32_t ncy = (int32_t)a0->shadow_cy_q2 + (int32_t)a0->shadow_vy_q2;
            a0->shadow_cx_q2 = (int16_t)fp_clamp32(ncx, 0, 2048 * 4);
            a0->shadow_cy_q2 = (int16_t)fp_clamp32(ncy, 0, 2048 * 4);
            a0->shadow_vx_q2 = (int8_t)(((int32_t)a0->shadow_vx_q2 * 15) / 16);
            a0->shadow_vy_q2 = (int8_t)(((int32_t)a0->shadow_vy_q2 * 15) / 16);
        }

        int32_t  pred_cx    = ((int32_t)a0->shadow_cx_q2 + 2) >> 2;
        int32_t  pred_cy    = ((int32_t)a0->shadow_cy_q2 + 2) >> 2;
        int32_t  trk_w      = (int32_t)a0->shadow_w_h2 * 2;
        int32_t  trk_h      = (int32_t)a0->shadow_h_h2 * 2;
        uint32_t prev_head  = (a0->shadow_bystander_mask >> 31u) & 1u;
        uint32_t by_mask    = a0->shadow_bystander_mask & 0x03FFFFFFu;
        int32_t  gate_px    = fp_clamp32(((trk_w * 3) >> 2) + (int32_t)a0->shadow_coast_age + 8, 20, 56);
        int32_t  best_gid   = -1;
        int32_t  best_dist  = gate_px + 1;
        uint32_t new_strang = 0u;

        for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
            const z8_subject_group_t *grp = &db->groups[g];
            if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u) continue;
            int32_t gid = grp->group_id;
            if (gid < 0 || (uint32_t)gid >= 26u) continue;

            int is_same_gid = ((uint32_t)gid == sh_prev_gid);
            if (!is_same_gid && (by_mask & (1u << (uint32_t)gid)) != 0u &&
                fp_quar_gen_blocks_reassoc(gid, grp->generation_id)) {
                continue;
            }

            z8_rect16_t r;
            uint32_t is_head = 0u;
            int used_torso = 0;
            if (!fp_db_find_human_geom(db, gid, &r, &is_head)) {
                if ((is_same_gid || a0->shadow_coast_age <= 8u) &&
                    fp_db_find_human_geom_ex(db, gid, 1, &r, &is_head) != NULL) {
                    used_torso = 1;
                } else {
                    continue;
                }
            }

            int scale_ok = 1;
            if (trk_w > 0 && trk_h > 0) {
                if (is_head == prev_head && !used_torso) {
                    scale_ok = ((int32_t)r.w * 3 >= trk_w * 2 - 4 && (int32_t)r.w * 2 <= trk_w * 3 + 6 &&
                                (int32_t)r.h * 3 >= trk_h * 2 - 4 && (int32_t)r.h * 2 <= trk_h * 3 + 6);
                } else {
                    scale_ok = ((int32_t)r.w * 2 >= trk_w - 4 && (int32_t)r.w <= trk_w * 2 + 6 &&
                                (int32_t)r.h * 2 >= trk_h - 4 && (int32_t)r.h <= trk_h * 2 + 6);
                }
            }
            int32_t d = fp_oct_dist((int32_t)r.x - pred_cx, (int32_t)r.y - pred_cy);
            int32_t eff_gate = is_same_gid ? (gate_px + 12) : (used_torso ? ((gate_px * 2) / 3) : gate_px);
            if (scale_ok && d <= eff_gate) {
                if (d < best_dist) {
                    best_dist = d;
                    best_gid  = gid;
                }
            } else if (!is_same_gid) {
                /* New entrant far from VIP trajectory -> quarantine as bystander! */
                new_strang |= (1u << (uint32_t)gid);
            }
        }

        if (best_gid >= 0) {
            uint32_t r_nib = (a0->shadow_meta >> 4u) & 0x0Fu;
            st->hyst_active_gid     = best_gid;
            st->hyst_hold_remaining = max_hold;
            st->hyst_pending_gid    = -1;
            st->hyst_confirm_streak = 0u;
            active_rank             = (r_nib < 15u) ? r_nib : 255u;
            active_gen              = 0u;
            a0->shadow_coast_age    = 0u;
            reassoc_hit             = 1;
        } else if (!fp_sync_shadow_from_dv(st, a0, db, frame_id, by_mask | new_strang, 0)) {
            by_mask |= new_strang;
            a0->shadow_bystander_mask = (a0->shadow_bystander_mask & ~0x03FFFFFFu) | (by_mask & 0x03FFFFFFu);
            if (new_strang != 0u) fp_quar_gen_record(db, new_strang, 0);
            if (is_new_fid) {
                if (a0->shadow_coast_age < Z8_FP_SHADOW_MAX_COAST_FRAMES) {
                    a0->shadow_coast_age++;
                } else {
                    fp_shadow_reset(a0);
                }
            }
        }
    } else if (st->hyst_active_gid < 0 && a0->shadow_coast_age == 0xFFu && db != NULL) {
        (void)fp_sync_shadow_from_dv(st, a0, db, frame_id, 0u, 1);
    }

    z8_reid_publish_t snap;
    int      valid_match  = 0;
    int32_t  cand_gid     = -1;
    int32_t  cand_person  = -1;
    uint32_t cand_rank    = 255u;
    uint32_t cur_reid_tag = 0u;
    uint32_t packed_mr    = 0u;
    int      have_snap        = fp_snapshot_reid_out(&st->reid_out, &snap);
    int      strong_cold_reid = 0;
    int      p0_handled       = 0;
    uint32_t p0_save_tag      = prev_tag;
    int32_t  p0_resolved_person = -1;

    /* P0 RC3 Zero-Lag Fast Path (Hook A0, out-of-line in .face_reid_p0.text.hook) */
    {
        fp_p0_a0_io_t pio = { frame_id, max_hold, prev_tag, active_rank, active_gen, prev_tag, -1, reassoc_hit };
        int p0_rc = fp_p0_a0_fast_path(st, a0, db, &pio, out_person, out_rank);
        if (p0_rc < 0) return -1;
        if (p0_rc > 0) {
            active_rank        = pio.active_rank;
            active_gen         = pio.active_gen;
            reassoc_hit        = pio.reassoc_hit;
            p0_save_tag        = pio.save_tag;
            p0_resolved_person = pio.resolved_person;
            p0_handled         = 1;
        }
    }

    if (!p0_handled && have_snap) {
        cur_reid_tag = ((((snap.seq & 0xFFu) << 8u) | (snap.matched_frame_id & 0xFFu)) | 1u) & 0xFFFFu;
        packed_mr = st->reserved[Z8_FP_RES_MATCHED_PRIO_RANK];
        uint32_t age = frame_id - snap.matched_frame_id;
        uint32_t max_stale = st->max_stale_frames ? st->max_stale_frames : Z8_FP_DEFAULT_MAX_STALE_FRAMES;
        uint32_t max_act_stale = (max_stale <= 0x7FFFFFFFu) ? (max_stale * 2u) : 0xFFFFFFFFu;
        int32_t margin = snap.matched_sim_q15 - snap.second_sim_q15;
        int32_t eff_th = st->sim_thresh_q15;
        if (eff_th == Z8_FP_DEFAULT_SIM_THRESH_Q15) {
            uint32_t w_th = st->reserved[Z8_FP_RES_EFF_THRESH_Q15];
            if (w_th >= 6554u && w_th <= 30000u) {
                eff_th = (int32_t)w_th;
            } else if (st->active_backend == Z8_FP_BACKEND_XM6_NEUPRO) {
                eff_th = Z8_FP_R8_DEFAULT_SIM_THRESH_Q15;
            }
        }
        const z8_subject_group_t *snap_grp =
            (snap.matched_gid >= 0) ? fp_db_find_active_human_group(db, snap.matched_gid, (int32_t *)0)
                                    : (const z8_subject_group_t *)0;
        int snap_gen_ok = 1;
        if (snap_grp && (packed_mr & 0x01000000u) != 0u) {
            if ((snap_grp->generation_id & 0xFFFFu) != ((packed_mr >> 8u) & 0xFFFFu)) {
                snap_gen_ok = 0; /* r132: reject recycled GID after rapid scene cut! */
            }
        }
        if ((packed_mr & (Z8_FP_MR_FLAG_CONFLICT_REJECT | Z8_FP_MR_FLAG_HARD_REVOKE)) == 0u &&
            snap.matched_gid >= 0 &&
            snap.matched_sim_q15 >= eff_th &&
            margin >= st->margin_q15 &&
            snap_grp != NULL &&
            snap_gen_ok) {
            if (age <= max_stale ||
                (st->hyst_active_gid >= 0 && snap.matched_gid == st->hyst_active_gid && age <= max_act_stale)) {
                valid_match = 1;
                cand_gid    = snap.matched_gid;
                cand_person = snap.matched_person;
                cand_rank   = packed_mr & 0xFFu;
                if (age <= 4u &&
                    human_cnt <= 1u &&
                    snap.second_sim_q15 > -32768 &&
                    snap.matched_sim_q15 >= eff_th + 3277 &&
                    margin >= (st->margin_q15 > 0 ? st->margin_q15 * 2 : 3277)) {
                    strong_cold_reid = 1;
                }
            }
        }
    }

    int is_new_reid  = (!p0_handled && have_snap && cur_reid_tag != prev_tag) ? 1 : 0;
    if (!p0_handled && have_snap && is_new_reid && snap.matched_gid < 0 &&
        (packed_mr & (Z8_FP_MR_FLAG_CONFLICT_REJECT | Z8_FP_MR_FLAG_HARD_REVOKE)) != 0u) {
        int32_t old_act = st->hyst_active_gid;
        st->hyst_active_gid     = -1;
        st->hyst_pending_gid    = -1;
        st->hyst_confirm_streak = 0u;
        st->hyst_hold_remaining = 0u;
        {
            z8_fp_quar_gen_t *qg = fp_quar_gen();
            if (qg) qg->pending_meta = 0u;
        }
        fp_shadow_reset(a0);
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((cur_reid_tag & 0xFFFFu) << 16u) | 255u;
        fp_release_ss_gid_if_owned(st, old_act);
        fp_publish_blue_status(0, -1, -1, 255u);
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        return -1;
    }
    if (!p0_handled) {
        int active_in_db = (st->hyst_active_gid >= 0 &&
                            fp_db_find_human_geom_ex(db, st->hyst_active_gid, 1, (z8_rect16_t *)0, (uint32_t *)0) != NULL);

        uint32_t eff_confirm = (((packed_mr & Z8_FP_MR_FLAG_P0_CONFIRMED) != 0u) ||
                                (st->hyst_active_gid < 0 &&
                                 a0->shadow_coast_age == 0xFFu &&
                                 strong_cold_reid)) ? 1u : req_confirm;
        if (valid_match) {
            if (cand_gid == st->hyst_active_gid) {
                st->hyst_hold_remaining = max_hold;
                active_rank = cand_rank;
            } else if (active_in_db && active_rank < cand_rank) {
                /* Asymmetric priority protection: while a higher-priority VIP remains continuously
                 * visible in SubjectDb, NEVER demote down to a lower-priority VIP! */
                if (st->hyst_hold_remaining > 1u && is_new_fid) {
                    st->hyst_hold_remaining--;
                } else if (st->hyst_hold_remaining == 0u) {
                    st->hyst_hold_remaining = 1u;
                }
            }
        } else {
            if (st->hyst_active_gid >= 0) {
                if (active_in_db) {
                    /* 120 Hz half-press persistence: never expire a continuously visible VIP */
                    if (st->hyst_hold_remaining > 1u && is_new_fid) {
                        st->hyst_hold_remaining--;
                    } else if (st->hyst_hold_remaining == 0u) {
                        st->hyst_hold_remaining = 1u;
                    }
                } else if (st->hyst_hold_remaining > 0u) {
                    if (is_new_fid) st->hyst_hold_remaining--;
                } else {
                    int32_t old_act = st->hyst_active_gid;
                    st->hyst_active_gid = -1;
                    active_rank = 255u;
                    fp_release_ss_gid_if_owned(st, old_act);
                }
            }
        }
        if (fp_hyst_pending_update(st, (const z8_selection_list_t *)0, db,
                                   valid_match ? cand_gid : -1, cand_rank,
                                   have_snap ? snap.matched_gid : -1, eff_confirm,
                                   (uint32_t)is_new_reid | ((uint32_t)active_in_db << 1u) |
                                   ((uint32_t)have_snap << 2u) | ((active_rank & 0xFFu) << 8u))) {
            st->hyst_active_gid     = cand_gid;
            st->hyst_hold_remaining = max_hold;
            active_rank             = cand_rank;
            active_gen              = 0u;
            fp_shadow_reset(a0);
            reassoc_hit             = 0;
        }
    }

    uint32_t save_tag = p0_handled ? p0_save_tag : (have_snap ? cur_reid_tag : prev_tag);
    st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((save_tag & 0xFFFFu) << 16u) |
                                               ((active_gen & 0xFFu) << 8u) |
                                               (active_rank & 0xFFu);

    if (st->hyst_active_gid < 0) {
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        return -1;
    }

    z8_rect16_t vip_r;
    uint32_t vip_is_head = 0u;
    const z8_subject_group_t *vip_grp = fp_db_find_human_geom_ex(db, st->hyst_active_gid, 1, &vip_r, &vip_is_head);
    int vip_geom_ok = (vip_grp != NULL);

    /* r132 Real-silicon recycled group_id guard: generation_id mismatch OR 1-frame impossible teleport! */
    int gen_recycled = (vip_geom_ok && (active_gen & 0x80u) != 0u && !reassoc_hit &&
                        (vip_grp->generation_id & 0x7Fu) != (active_gen & 0x7Fu) &&
                        !(valid_match && cand_gid == st->hyst_active_gid && snap.matched_frame_id == frame_id));
    if (gen_recycled) {
        int32_t old_act = st->hyst_active_gid;
        st->hyst_active_gid     = -1;
        st->hyst_hold_remaining = 0u;
        st->hyst_pending_gid    = -1;
        st->hyst_confirm_streak = 0u;
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((save_tag & 0xFFFFu) << 16u) | 255u;
        fp_shadow_reset(a0);
        fp_release_ss_gid_if_owned(st, old_act);
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        return -1;
    }
    if (vip_geom_ok) {
        active_gen = 0x80u | (vip_grp->generation_id & 0x7Fu);
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((save_tag & 0xFFFFu) << 16u) |
                                                   ((active_gen & 0xFFu) << 8u) |
                                                   (active_rank & 0xFFu);
    }

    /* Real-silicon recycled group_id guard: reject 1-frame impossible spatial teleports on same gid! */
    if (vip_geom_ok && a0->shadow_coast_age == 0u && !reassoc_hit &&
        ((a0->shadow_bystander_mask >> 26u) & 0x1Fu) == (uint32_t)st->hyst_active_gid &&
        !(valid_match && cand_gid == st->hyst_active_gid && snap.matched_frame_id == frame_id)) {
        int32_t last_cx = ((int32_t)a0->shadow_cx_q2 + 2) >> 2;
        int32_t last_cy = ((int32_t)a0->shadow_cy_q2 + 2) >> 2;
        int32_t last_w  = (int32_t)a0->shadow_w_h2 * 2;
        int32_t last_h  = (int32_t)a0->shadow_h_h2 * 2;
        int32_t max_wh  = (last_w > last_h) ? last_w : last_h;
        int32_t tp_lim  = (3 * max_wh > 115) ? (3 * max_wh) : 115;
        int32_t jump_px = fp_abs32((int32_t)vip_r.x - last_cx) + fp_abs32((int32_t)vip_r.y - last_cy);
        if (jump_px > tp_lim) {
            int32_t old_act = st->hyst_active_gid;
            st->hyst_active_gid     = -1;
            st->hyst_hold_remaining = 0u;
            st->hyst_pending_gid    = -1;
            st->hyst_confirm_streak = 0u;
            st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((save_tag & 0xFFFFu) << 16u) | 255u;
            fp_shadow_reset(a0);
            fp_release_ss_gid_if_owned(st, old_act);
            if (out_person) *out_person = -1;
            if (out_rank)   *out_rank   = 255u;
            return -1;
        }
    }

    if (!vip_geom_ok) {
        /* Active VIP just left SubjectDb -> enter Spatio-Temporal Shadow Coast! */
        if (a0->shadow_coast_age == 0u && (uint32_t)st->hyst_active_gid < 26u) {
            a0->shadow_coast_age = 1u;
            if (is_new_fid) {
                int32_t ncx = (int32_t)a0->shadow_cx_q2 + (int32_t)a0->shadow_vx_q2;
                int32_t ncy = (int32_t)a0->shadow_cy_q2 + (int32_t)a0->shadow_vy_q2;
                a0->shadow_cx_q2 = (int16_t)fp_clamp32(ncx, 0, 2048 * 4);
                a0->shadow_cy_q2 = (int16_t)fp_clamp32(ncy, 0, 2048 * 4);
            }
            /* Also add any bystander that newly appeared on the occlusion-onset frame */
            uint32_t cur_by = fp_db_active_bystander_mask(db, st->hyst_active_gid);
            a0->shadow_bystander_mask = (a0->shadow_bystander_mask & ~0x03FFFFFFu) |
                                        ((a0->shadow_bystander_mask | cur_by) & 0x03FFFFFFu);
            if (cur_by != 0u) fp_quar_gen_record(db, cur_by, 0);
        }
        int32_t old_act = st->hyst_active_gid;
        st->hyst_active_gid     = -1;
        st->hyst_hold_remaining = 0u;
        st->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = ((save_tag & 0xFFFFu) << 16u) | 255u;
        fp_release_ss_gid_if_owned(st, old_act);
        if (out_person) *out_person = -1;
        if (out_rank)   *out_rank   = 255u;
        return -1;
    }

    int32_t resolved_person;
    if (p0_handled) {
        resolved_person = p0_resolved_person;
    } else if (valid_match && cand_gid == st->hyst_active_gid) {
        resolved_person = cand_person;
    } else if (a0->shadow_coast_age == 0u && (a0->shadow_meta & 0x0Fu) < 15u) {
        resolved_person = (int32_t)(a0->shadow_meta & 0x0Fu);
    } else {
        resolved_person = snap.matched_person;
    }

    /* Update 60/120 Hz VIP Spatio-Temporal Shadow Tracker directly from live SubjectDb */
    if ((uint32_t)st->hyst_active_gid < 26u) {
        int32_t cur_cx_q2 = (int32_t)vip_r.x * 4;
        int32_t cur_cy_q2 = (int32_t)vip_r.y * 4;
        if (a0->shadow_coast_age == 0u && !reassoc_hit &&
            ((a0->shadow_bystander_mask >> 26u) & 0x1Fu) == (uint32_t)st->hyst_active_gid) {
            if (is_new_fid) {
                int32_t dvx = fp_clamp32(cur_cx_q2 - (int32_t)a0->shadow_cx_q2, -124, 124);
                int32_t dvy = fp_clamp32(cur_cy_q2 - (int32_t)a0->shadow_cy_q2, -124, 124);
                a0->shadow_vx_q2 = (int8_t)(((int32_t)a0->shadow_vx_q2 * 3 + dvx) / 4);
                a0->shadow_vy_q2 = (int8_t)(((int32_t)a0->shadow_vy_q2 * 3 + dvy) / 4);
                a0->shadow_cx_q2 = (int16_t)cur_cx_q2;
                a0->shadow_cy_q2 = (int16_t)cur_cy_q2;
            }
        } else {
            if (!reassoc_hit) {
                a0->shadow_vx_q2 = 0;
                a0->shadow_vy_q2 = 0;
            }
            a0->shadow_cx_q2     = (int16_t)cur_cx_q2;
            a0->shadow_cy_q2     = (int16_t)cur_cy_q2;
            a0->shadow_coast_age = 0u;
        }
        a0->shadow_w_h2 = (uint8_t)fp_clamp32(((int32_t)vip_r.w + 1) >> 1, 1, 255);
        a0->shadow_h_h2 = (uint8_t)fp_clamp32(((int32_t)vip_r.h + 1) >> 1, 1, 255);
        uint32_t p_nib  = (resolved_person >= 0 && resolved_person < 15) ? (uint32_t)resolved_person : 15u;
        uint32_t r_nib  = (active_rank < 15u) ? active_rank : 15u;
        a0->shadow_meta = (uint8_t)((r_nib << 4u) | p_nib);
        uint32_t by_m   = fp_db_active_bystander_mask(db, st->hyst_active_gid);
        a0->shadow_bystander_mask = (by_m & 0x03FFFFFFu) |
                                    (((uint32_t)st->hyst_active_gid & 0x1Fu) << 26u) |
                                    ((vip_is_head & 1u) << 31u);
        fp_quar_gen_record(db, by_m, 1);
    }

    if (out_cx)     *out_cx     = (int32_t)vip_r.x;
    if (out_person) *out_person = resolved_person;
    if (out_rank)   *out_rank   = active_rank;
    return st->hyst_active_gid;
}

FP_R110_SECTION static const z8_subject_group_t *fp_db_resolve_injectable_head_group(
    const z8_subject_db_t    *db,
    const z8_subject_group_t *grp,
    const z8_rect16_t        *face_r
) {
    if (!db || !grp) return (const z8_subject_group_t *)0;
    int8_t hs = grp->part_slot[Z8_CAT_HEAD_IND];
    if (hs >= 0 && hs < (int8_t)Z8_MAX_PARTS_PER_CAT) {
        const z8_subject_part_t *hp = &db->banks[Z8_CAT_HEAD_IND].parts[(uint32_t)hs];
        if (hp->state == Z8_SUBJ_STATE_ACTIVE && hp->expired_flag == 0u) {
            return grp;
        }
    }
    if (!face_r || face_r->w <= 0 || face_r->h <= 0) {
        return (const z8_subject_group_t *)0;
    }
    const z8_subject_group_t *best_grp = (const z8_subject_group_t *)0;
    int32_t best_d = 100000;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        const z8_subject_group_t *ag = &db->groups[g];
        if (ag->state != Z8_SUBJ_STATE_ACTIVE || ag->all_parts_expired != 0u || ag->group_id < 0) continue;
        int8_t ahs = ag->part_slot[Z8_CAT_HEAD_IND];
        if (ahs < 0 || ahs >= (int8_t)Z8_MAX_PARTS_PER_CAT) continue;
        const z8_subject_part_t *ahp = &db->banks[Z8_CAT_HEAD_IND].parts[(uint32_t)ahs];
        if (ahp->state != Z8_SUBJ_STATE_ACTIVE || ahp->expired_flag != 0u) continue;
        z8_rect16_t hr = z8_part_get_rect(ahp);
        if (hr.w <= 0 || hr.h <= 0) continue;
        int32_t dx = fp_abs32((int32_t)face_r->x - (int32_t)hr.x);
        int32_t dy = fp_abs32((int32_t)face_r->y - (int32_t)hr.y);
        if (dx * 2 <= (int32_t)hr.w + 8 && dy * 2 <= (int32_t)hr.h + 12) {
            int32_t d = dx + dy;
            if (d < best_d) {
                best_d = d;
                best_grp = ag;
            }
        }
    }
    return best_grp;
}

FP_R121_HIL_SECTION static int fp_a0_rect_in_user_af_area(const z8_rect16_t *r) {
    uint32_t setdb_area = fp_read_photo_af_area_setdb();
    if (!z8_setdb_af_area_is_bounded(setdb_area)) return 1;
    if (z8_setdb_af_area_is_point_only(setdb_area) || !r) return 0;
    int32_t af_cx, af_cy, af_w, af_h, fw = 384, fh = 256;
    fp_read_frame_dims(&fw, &fh);
    z8_setdb_af_area_box_q12(setdb_area, fp_af_area_q12_rect(), fp_af_grid_xy(),
                             &af_cx, &af_cy, &af_w, &af_h);
    return z8_af_cv_box_overlaps_q12(
        (int32_t)r->x, (int32_t)r->y, (int32_t)r->w, (int32_t)r->h,
        fw, fh, af_cx, af_cy, af_w, af_h);
}

/* r123 Hook Site A0b (ROM 0x410EDA58): called by z8_faceprio_a0_post_sync_trampoline
 * IMMEDIATELY AFTER stock 0x40DAF2C4 copies 0x1B4 B into SS+0x8694..0x8848 (which otherwise
 * wipes SS+0x8824 switch_cmd & SS+0x882C direct_target_gid back to 0 before cmd==6 runs!). */
FP_R123_HIL_SECTION void z8_faceprio_a0_post_sync_c(void) {
    volatile z8_fp_a0b_handoff_t *a0b = fp_a0b_handoff();
    if (a0b->magic != Z8_FP_A0B_HANDOFF_MAGIC || a0b->armed == 0u) {
        return;
    }
    a0b->armed = 0u; /* 1-shot consumption */
    {
        volatile z8_faceprio_state_t *dst = fp_state();
        if (dst && (dst->flags & Z8_FP_FLAG_DIAG_DISABLE_A0B) != 0u) {
            return; /* r124 live ablation: A0b OFF (A0 pre-call cmd=6 + Hook A1 still run) */
        }
    }

    uint32_t real_cmd  = fp_read_switch_cmd();
    int32_t  real_slot = fp_read_switch_slot();
    int32_t  real_arg  = fp_read_direct_target_gid();
    /* A mailbox sync can leave our own pre-call selection intact. Let ROM
     * consume it and let the wrapper restore the original command. */
    if (real_cmd == Z8_SW_CMD_DIRECT_GID && real_arg == a0b->inject_gid) return;
    a0b->saved_cmd  = real_cmd;
    a0b->saved_slot = real_slot;
    a0b->saved_arg  = real_arg;

    int explicit_lr = (real_cmd == Z8_SW_CMD_SWITCH_LEFT  ||
                       real_cmd == Z8_SW_CMD_SWITCH_RIGHT ||
                       real_cmd == Z8_SW_CMD_DIRECT_GID   ||
                       real_cmd == Z8_SW_CMD_TOGGLE_LR);
    if (explicit_lr) {
        a0b->yielded_manual = 1u;
        a0b->post_sync_yields = (uint16_t)(a0b->post_sync_yields + 1u);
        return;
    }

    uint32_t man_ovr = fp_read_manual_override();
    int is_auto_saliency_fb = (real_cmd == Z8_SW_CMD_TOUCH_OR_AREA &&
                               man_ovr == 1u &&
                               fp_read_af_area_mode() == 3u);
    if (!is_auto_saliency_fb &&
        (real_cmd == Z8_SW_CMD_AUTO_KEEP     ||
         real_cmd == Z8_SW_CMD_TOUCH_OR_AREA ||
         real_cmd == Z8_SW_CMD_EYE_HOLD)) {
        fp_write_direct_target_gid(a0b->inject_gid);
        fp_write_switch_cmd(Z8_SW_CMD_DIRECT_GID);
        fp_dmb_ishst();
        a0b->applied = 1u;
        a0b->post_sync_hits = (uint16_t)(a0b->post_sync_hits + 1u);
    }
}

/* Layer A (Head/Face back-of-head eccentricity + out-of-face) + Layer B (LAND5 dual-eye cross-check)
 * pure-integer temple/eyeglass false-eye filter. Runs in .face_reid_p0 (zero .ai_ext cost). */
static FP_P0_REID_HOOK_SEC int fp_snapshot_l5_eye_mbox(
    const volatile z8_fp_l5_eye_mbox_t *src,
    z8_fp_l5_eye_mbox_t                *dst
) {
    if (!src || !dst) return 0;
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) continue;
        fp_dmb_ishld();
        uint32_t mag = src->magic;
        if (mag != Z8_FP_L5_EYE_MAGIC) return 0;
        dst->seq      = s1;
        dst->magic    = mag;
        dst->frame_id = src->frame_id;
        dst->count    = src->count;
        for (uint32_t k = 0u; k < Z8_FP_L5_EYE_MAX_SLOTS; ++k) {
            dst->entries[k] = src->entries[k];
        }
        fp_dmb_ishld();
        if (__atomic_load_n(&src->seq, __ATOMIC_ACQUIRE) == s1) {
            return (dst->count > 0u && dst->count <= Z8_FP_L5_EYE_MAX_SLOTS) ? 1 : 0;
        }
    }
    return 0;
}

static FP_P0_REID_HOOK_SEC int fp_eye_is_temple_false_pos(
    const z8_rect16_t          *er,
    const z8_rect16_t          *fr,
    const z8_rect16_t          *hr,
    uint32_t                    eye_cnt,
    uint8_t                     rot_mode,
    const z8_fp_l5_eye_entry_t *l5,
    int                         in_hold
) {
    int32_t fw = (int32_t)fr->w, fh = (int32_t)fr->h;
    if (fw < 8 || fh < 8) return 0;
    int32_t fcx = (int32_t)fr->x, fcy = (int32_t)fr->y;
    int32_t fx0 = fcx - (fw >> 1), fx1 = fx0 + fw;
    int32_t fy0 = fcy - (fh >> 1), fy1 = fy0 + fh;
    int32_t ecx = (int32_t)er->x, ecy = (int32_t)er->y;

    /* Rule A1: Eye center strictly outside Face box (2 px rounding slack) */
    if (ecx < fx0 - 2 || ecx > fx1 + 2 || ecy < fy0 - 2 || ecy > fy1 + 2) {
        return 1;
    }

    /* Rule A2: Orientation-aware Head/Face back-of-head eccentricity guard (isolated single eye).
     * Uses 26% enter / 34% exit hysteresis to prevent 30 Hz Face<->Eye flicker on borderline temples. */
    int32_t edge_pct = in_hold ? 34 : 26;
    if (eye_cnt == 1u && hr != NULL && hr->w >= 8 && hr->h >= 8) {
        if (rot_mode == 0u) {
            int32_t dx_fh = fcx - (int32_t)hr->x;
            if (dx_fh > 0 && dx_fh * 100 >= fw * 18) {
                if ((ecx - fx0) * 100 < fw * edge_pct) return 1;
            } else if (dx_fh < 0 && (-dx_fh) * 100 >= fw * 18) {
                if ((fx1 - ecx) * 100 < fw * edge_pct) return 1;
            }
        } else {
            int32_t dy_fh = fcy - (int32_t)hr->y;
            if (dy_fh > 0 && dy_fh * 100 >= fh * 18) {
                if ((ecy - fy0) * 100 < fh * edge_pct) return 1;
            } else if (dy_fh < 0 && (-dy_fh) * 100 >= fh * 18) {
                if ((fy1 - ecy) * 100 < fh * edge_pct) return 1;
            }
        }
    }

    /* Rule B1: Zero-cost LAND5/FACENP dual-eye cross-check with live Face (dx, dy) motion compensation */
    if (l5 != NULL && (l5->flags & Z8_FP_L5_FL_VALID) != 0u && l5->iod_px >= 6u) {
        int32_t mdx = 0, mdy = 0;
        if ((l5->flags & Z8_FP_L5_FL_HAS_FACE_REF) != 0u) {
            mdx = fcx - (int32_t)l5->face_cx;
            mdy = fcy - (int32_t)l5->face_cy;
            /* Reject stale L5 if face jumped more than 60% of face size */
            int32_t amx = (mdx < 0) ? -mdx : mdx;
            int32_t amy = (mdy < 0) ? -mdy : mdy;
            if (amx > (fw * 6) / 10 + 16 || amy > (fh * 6) / 10 + 16) return 0;
        }
        int32_t l5_lx = (int32_t)l5->leye_cx + mdx;
        int32_t l5_ly = (int32_t)l5->leye_cy + mdy;
        int32_t l5_rx = (int32_t)l5->reye_cx + mdx;
        int32_t l5_ry = (int32_t)l5->reye_cy + mdy;
        int32_t d0x = ecx - l5_lx; if (d0x < 0) d0x = -d0x;
        int32_t d0y = ecy - l5_ly; if (d0y < 0) d0y = -d0y;
        int32_t d1x = ecx - l5_rx; if (d1x < 0) d1x = -d1x;
        int32_t d1y = ecy - l5_ry; if (d1y < 0) d1y = -d1y;
        int32_t d0 = d0x + d0y;
        int32_t d1 = d1x + d1y;
        int32_t dm = (d0 < d1) ? d0 : d1;
        int32_t face_span = (rot_mode != 0u) ? fh : fw;
        int32_t pct = (eye_cnt == 1u) ? (in_hold ? 28 : 36) : 48;
        int32_t tol = (face_span * pct) / 100;
        int32_t tol_min = (eye_cnt == 1u) ? 9 : 14;
        if (tol < tol_min) tol = tol_min;
        if (dm > tol) return 1;
    }

    return 0;
}

typedef struct fp_masked_eye_slot {
    uint8_t gi;
    uint8_t cat;
    int8_t  slot;
} fp_masked_eye_slot_t;

static FP_P0_REID_HOOK_SEC uint64_t fp_call_ss_cb_sanitized(
    uintptr_t                    fn_ptr,
    uint32_t                     msg_id,
    z8_selection_list_t         *sl,
    volatile z8_faceprio_state_t *st
) {
    typedef uint64_t (*z8_ss_cb_fn_t)(uint32_t, void *);
    if (msg_id != Z8_MSG_CV_REQ_SUBJECT_SELECT || !st || !fp_nf_allowed(st)) {
        return ((z8_ss_cb_fn_t)fn_ptr)(msg_id, sl);
    }
    const z8_subject_db_t *db_c = fp_read_subject_db();
    if (!db_c) {
        return ((z8_ss_cb_fn_t)fn_ptr)(msg_id, sl);
    }
    z8_subject_db_t *db = (z8_subject_db_t *)(uintptr_t)db_c;

    z8_fp_l5_eye_mbox_t l5_snap;
    int have_l5_mbox = fp_snapshot_l5_eye_mbox(fp_l5_eye_mbox(), &l5_snap);
    uint8_t rot_mode = fp_read_camera_rot_mode();

    z8_fp_l5_eye_hyst_t *hy = fp_l5_eye_hyst();
    if (hy->magic != Z8_FP_L5_HYST_MAGIC) {
        for (uint32_t i = 0u; i < 26u; ++i) hy->hold[i] = 0u;
        hy->magic = Z8_FP_L5_HYST_MAGIC;
    }

    fp_masked_eye_slot_t masked[16];
    uint32_t n_masked = 0u;

    for (uint32_t gi = 0u; gi < Z8_MAX_GROUPS; ++gi) {
        z8_subject_group_t *grp = &db->groups[gi];
        if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->all_parts_expired != 0u) {
            if (gi < 26u) hy->hold[gi] = 0u;
            continue;
        }
        int8_t fsl = grp->part_slot[Z8_CAT_FACE_IND];
        if (fsl < 0 || fsl >= (int8_t)Z8_MAX_PARTS_PER_CAT) continue;
        const z8_subject_part_t *fp = &db->banks[Z8_CAT_FACE_IND].parts[(uint32_t)fsl];
        if (fp->state != Z8_SUBJ_STATE_ACTIVE || fp->expired_flag != 0u) continue;
        z8_rect16_t fr = z8_part_get_rect(fp);
        if (fr.w < 8 || fr.h < 8) continue;

        int8_t lsl = grp->part_slot[Z8_CAT_LEYE_IND];
        int8_t rsl = grp->part_slot[Z8_CAT_REYE_IND];
        int has_le = (lsl >= 0 && lsl < (int8_t)Z8_MAX_PARTS_PER_CAT &&
                      db->banks[Z8_CAT_LEYE_IND].parts[(uint32_t)lsl].state == Z8_SUBJ_STATE_ACTIVE &&
                      db->banks[Z8_CAT_LEYE_IND].parts[(uint32_t)lsl].expired_flag == 0u);
        int has_re = (rsl >= 0 && rsl < (int8_t)Z8_MAX_PARTS_PER_CAT &&
                      db->banks[Z8_CAT_REYE_IND].parts[(uint32_t)rsl].state == Z8_SUBJ_STATE_ACTIVE &&
                      db->banks[Z8_CAT_REYE_IND].parts[(uint32_t)rsl].expired_flag == 0u);
        uint32_t eye_cnt = (uint32_t)(has_le + has_re);
        uint32_t hidx = ((uint32_t)grp->group_id < 26u) ? (uint32_t)grp->group_id : gi;
        if (eye_cnt == 0u) {
            if (hy->hold[hidx] > 0u) hy->hold[hidx]--;
            continue;
        }

        z8_rect16_t hr = { 0, 0, 0, 0 };
        int has_head = 0;
        int8_t hsl = grp->part_slot[Z8_CAT_HEAD_IND];
        if (hsl >= 0 && hsl < (int8_t)Z8_MAX_PARTS_PER_CAT) {
            const z8_subject_part_t *hp = &db->banks[Z8_CAT_HEAD_IND].parts[(uint32_t)hsl];
            if (hp->state == Z8_SUBJ_STATE_ACTIVE && hp->expired_flag == 0u) {
                hr = z8_part_get_rect(hp);
                if (hr.w >= 8 && hr.h >= 8) has_head = 1;
            }
        }

        const z8_fp_l5_eye_entry_t *l5_ent = NULL;
        if (have_l5_mbox) {
            uint16_t g16 = (uint16_t)grp->generation_id;
            for (uint32_t k = 0u; k < (uint32_t)l5_snap.count; ++k) {
                const z8_fp_l5_eye_entry_t *ce = &l5_snap.entries[k];
                if ((ce->flags & Z8_FP_L5_FL_VALID) == 0u || ce->gid != grp->group_id) continue;
                if (ce->gen16 != 0u && g16 != 0u && ce->gen16 != g16) continue;
                if (db->frame_id != 0u && ce->frame_id != 0u) {
                    int32_t age = (int32_t)(db->frame_id - ce->frame_id);
                    if (age < -4 || age > 60) continue;
                }
                l5_ent = ce;
                break;
            }
        }

        int in_hold = (hy->hold[hidx] > 0u) ? 1 : 0;
        int any_rejected = 0;
        const uint8_t ecats[2] = { (uint8_t)Z8_CAT_LEYE_IND, (uint8_t)Z8_CAT_REYE_IND };
        const int8_t  esls[2]  = { lsl, rsl };
        const int     eacts[2] = { has_le, has_re };
        for (uint32_t k = 0u; k < 2u; ++k) {
            if (!eacts[k]) continue;
            const z8_subject_part_t *ep = &db->banks[ecats[k]].parts[(uint32_t)esls[k]];
            z8_rect16_t er = z8_part_get_rect(ep);
            if (fp_eye_is_temple_false_pos(&er, &fr, has_head ? &hr : NULL, eye_cnt, rot_mode, l5_ent, in_hold)) {
                any_rejected = 1;
                if (n_masked < 16u) {
                    masked[n_masked].gi   = (uint8_t)gi;
                    masked[n_masked].cat  = ecats[k];
                    masked[n_masked].slot = esls[k];
                    n_masked++;
                    /* ONLY transiently unlink during 0x04160009 (AF + OSD) and restore immediately!
                     * NEVER mutate ep->expired_flag or ep->last_hit_ts (corrupts native KLT tracker!). */
                    grp->part_slot[ecats[k]] = -1;
                }
            }
        }
        if (any_rejected) {
            hy->hold[hidx] = 10u;
        } else if (hy->hold[hidx] > 0u) {
            hy->hold[hidx]--;
        }
    }

    uint64_t ret = ((z8_ss_cb_fn_t)fn_ptr)(msg_id, sl);

    /* Immediately restore part_slot[] so SubjectDb stays 100% unmutated for CvAlgorithmService */
    for (uint32_t k = 0u; k < n_masked; ++k) {
        db->groups[masked[k].gi].part_slot[masked[k].cat] = masked[k].slot;
    }
    return ret;
}

FP_R123_HIL_SECTION uint64_t z8_faceprio_a0_wrap_c(
    uint32_t             msg_id,
    z8_selection_list_t *sl,
    uintptr_t            fn_ptr,
    const void          *cv_self
) {
    if (fn_ptr == 0u) {
        return 0ULL;
    }

    z8_fp_a0_state_t *a0 = fp_a0_state();
    if (a0->magic != Z8_FP_A0_STATE_MAGIC) {
        for (uint32_t i = 0u; i < sizeof(*a0) / 4u; ++i) {
            ((uint32_t *)a0)[i] = 0u;
        }
        a0->handled_frame_id = 0xFFFFFFFFu;
        a0->orig_primary_gid = -1;
        a0->chosen_gid       = -1;
        a0->matched_person   = -1;
        a0->matched_rank     = 255u;
        fp_shadow_reset(a0);
        a0->magic            = Z8_FP_A0_STATE_MAGIC;
    }
    a0->handled_valid &= ~3u;

    volatile z8_faceprio_state_t *st = fp_state();
    /* Let native selection resolve custom-area membership before A1 checks
     * whether the chosen subject is a registered face. No preselection. */
    if (!st || msg_id != Z8_MSG_CV_REQ_SUBJECT_SELECT || !sl ||
        z8_setdb_af_area_is_custom(fp_read_photo_af_area_setdb())) {
        return fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
    }

    if (st->magic != Z8_FACEPRIO_STATE_MAGIC || st->version != Z8_FACEPRIO_STATE_VERSION) {
        fp_shadow_reset(a0);
        a0->handled_frame_id = 0xFFFFFFFFu;
    }
    fp_lazy_init(st);

    /* Clear sticky L/R latch automatically when transitioning out of on-camera enrollment */
    uint8_t enroll_act = (st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] != 0u) ? 1u : 0u;
    if (enroll_act) {
        a0->prev_enroll_active = (uint8_t)((a0->prev_enroll_active & 0xFEu) | 1u);
        a0->lease_until_ms     = 0u;
        fp_reset_reid_hyst_and_epoch(st, 0);
        return fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
    }
    if ((a0->prev_enroll_active & 1u) != 0u) {
        a0->prev_enroll_active = (uint8_t)(a0->prev_enroll_active & 0xFEu);
        a0->prev_man_active    = 0u;
        a0->lease_until_ms     = 0u;
        fp_reset_reid_hyst_and_epoch(st, 1);
        fp_clear_ss_manual_latch();
    }

    uint32_t mode = st->mode;
    if (!fp_nf_allowed(st) || mode == Z8_FP_MODE_OFF || mode > Z8_FP_MODE_REID) {
        fp_reset_reid_hyst_and_epoch(st, 0);
        return fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
    }
    if (mode != Z8_FP_MODE_REID) {
        fp_reset_reid_hyst_and_epoch(st, 0);
    }

    const z8_subject_db_t *db = fp_read_subject_db();
    if (!db || !fp_ss_is_running()) {
        return fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
    }

    /* Bounded 6.0 s manual Multi-Selector L/R lease (prevents permanent man_active=1 self-kill!) */
    uint32_t now_ms     = fp_now_ms();
    uint8_t  man_active = fp_read_manual_active();
    uint32_t man_ovr    = fp_read_manual_override();
    uint32_t man_reason = fp_read_manual_reason();
    uint32_t orig_cmd   = fp_read_switch_cmd();

    if ((st->flags & Z8_FP_FLAG_RESPECT_MANUAL) != 0u) {
        volatile Z8AiUiState *ui = fp_ai_ui();
        uint32_t ui_lease = ui ? __atomic_load_n(&ui->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], __ATOMIC_ACQUIRE) : 0u;
        uint32_t af_held  = ui ? __atomic_load_n(&ui->af_reserved[Z8_AI_AF_RES_LV_AF_HELD], __ATOMIC_ACQUIRE) : 0u;
        int explicit_lr = (orig_cmd == Z8_SW_CMD_SWITCH_LEFT  ||
                           orig_cmd == Z8_SW_CMD_SWITCH_RIGHT ||
                           orig_cmd == Z8_SW_CMD_DIRECT_GID   ||
                           orig_cmd == Z8_SW_CMD_TOGGLE_LR);

        if (ui_lease != 0u && (int32_t)(ui_lease - now_ms) > 0) {
            a0->lease_until_ms = ui_lease;
        } else if (explicit_lr || (man_active != 0u && a0->prev_man_active == 0u)) {
            uint32_t dl = now_ms + Z8_FP_MANUAL_LEASE_MS;
            a0->lease_until_ms = dl ? dl : 1u;
        }

        if (a0->lease_until_ms != 0u) {
            if ((int32_t)(a0->lease_until_ms - now_ms) > 0) {
                if (af_held) {
                    uint32_t ext = now_ms + Z8_FP_MANUAL_HOLD_EXT_MS;
                    if (ext == 0u) ext = 1u;
                    if ((int32_t)(ext - a0->lease_until_ms) > 0) {
                        a0->lease_until_ms = ext;
                    }
                }
                fp_reset_reid_hyst_and_epoch(st, 0);
                a0->prev_man_active = man_active;
                return fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
            }
            /* Lease expired -> release Nikon's permanent SS_HELPER+0x138 latch cleanly! */
            a0->lease_until_ms = 0u;
            if (ui) {
                __atomic_store_n(&ui->af_reserved[Z8_AI_AF_RES_MANUAL_LEASE_MS], 0u, __ATOMIC_RELEASE);
            }
            if (man_active != 0u || (man_ovr == 2u && man_reason == 2u)) {
                fp_clear_ss_manual_latch();
                a0->lease_clears++;
                man_active = 0u;
            }
        } else if (man_active != 0u && a0->prev_man_active != 0u) {
            fp_clear_ss_manual_latch();
            a0->lease_clears++;
            man_active = 0u;
        }
        a0->prev_man_active = man_active;
    }

    uint32_t frame_id = db->frame_id;
#ifndef Z8_FACEPRIO_HOST_TEST
    if (cv_self != NULL) {
        uintptr_t fi = *(const volatile uintptr_t *)((const uint8_t *)cv_self + 0x58u);
        if ((fi & 3u) == 0u &&
            ((fi >= UINT64_C(0x0A00000000) && fi <= UINT64_C(0x0A40000000) - 0x40u) ||
             (fi >= UINT64_C(0x0E00000000) && fi <= UINT64_C(0x0E40000000) - 0x40u))) {
            frame_id = *(const volatile uint32_t *)(fi + 0x08u);
        }
    }
#else
    (void)cv_self;
#endif

    if (mode == Z8_FP_MODE_REID) {
        a0->prev_enroll_active = (uint8_t)(a0->prev_enroll_active | 2u);
    }
    int is_new_fid = (frame_id != a0->handled_frame_id) ? 1 : 0;
    if (is_new_fid && fp_det_mode_changed(a0, db)) {
        fp_reset_reid_hyst_and_epoch(st, 1);
        if (mode == Z8_FP_MODE_REID) {
            a0->prev_enroll_active = (uint8_t)(a0->prev_enroll_active | 2u);
        }
    }

    int32_t  ext_gid = -1, ext_cx = 0;
    uint32_t human_cnt = fp_db_count_and_select_extreme(
        db, (mode == Z8_FP_MODE_RIGHTMOST) ? 1 : 0, &ext_gid, &ext_cx
    );
    if (mode != Z8_FP_MODE_REID) {
        if (human_cnt <= 1u) {
            return fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
        }
    } else if (human_cnt == 0u &&
               st->hyst_active_gid < 0 &&
               !(a0->shadow_coast_age >= 1u && a0->shadow_coast_age <= Z8_FP_SHADOW_MAX_COAST_FRAMES)) {
        return fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
    }

    int32_t  target_gid     = -1;
    int32_t  chosen_cx      = 0;
    int32_t  matched_person = -1;
    uint32_t matched_rank   = 255u;

    if (mode == Z8_FP_MODE_LEFTMOST || mode == Z8_FP_MODE_RIGHTMOST) {
        target_gid = ext_gid;
        chosen_cx  = ext_cx;
    } else {
        target_gid = fp_db_select_reid_hysteresis(
            st, a0, db, frame_id, is_new_fid, human_cnt, &chosen_cx, &matched_person, &matched_rank
        );
        if (target_gid < 0 && human_cnt == 0u) {
            a0->handled_frame_id = frame_id;
            return fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
        }
    }

    volatile int32_t *ss_gid_ptr = fp_ss_selected_gid();
    int32_t orig_ss_gid = ss_gid_ptr ? *ss_gid_ptr : -1;

    if (target_gid < 0) {
        uint64_t ret = fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
        int32_t post_ss = ss_gid_ptr ? *ss_gid_ptr : -1;
        a0->handled_frame_id = frame_id;
        a0->was_promoted     = 0u;
        a0->orig_primary_gid = orig_ss_gid;
        a0->chosen_gid       = -1;
        a0->chosen_cx        = 0;
        a0->matched_person   = -1;
        a0->matched_rank     = 255u;
        a0->handled_valid |= 1u;
        if (mode == Z8_FP_MODE_REID) {
            fp_p0_a0_telem_record(st, frame_id, now_ms, -1, -1, post_ss, 0);
        }
        return ret;
    }

    z8_rect16_t tgt_r;
    tgt_r.x = 0; tgt_r.y = 0; tgt_r.w = 0; tgt_r.h = 0;
    const z8_subject_group_t *grp = fp_db_find_human_geom_ex(
        db, target_gid, (mode == Z8_FP_MODE_REID) ? 1 : 0, &tgt_r, (uint32_t *)0
    );
    if (grp) chosen_cx = (int32_t)tgt_r.x;
#if defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_SILICON_EXACT_REPLAY)
    const z8_subject_group_t *inj_grp = grp;
    (void)fp_db_resolve_injectable_head_group;
#else
    const z8_subject_group_t *inj_grp = fp_db_resolve_injectable_head_group(db, grp, &tgt_r);
#endif
    int32_t inject_gid = inj_grp ? inj_grp->group_id : target_gid;
    /* Real-Z8 HIL fix:
     *   1. When Auto-Area AF drops to saliency fallback (area_mode==3, orig_cmd==1, man_ovr==1),
     *      let 0x410EDA2C consume cmd==1 cleanly.
     *   2. Never fire cmd=6 on a FaceInd-only group without HeadInd (prevents Nikon 0x410EDF0C
     *      from spawning immortal zombie gid=0 conf=5005 KLT saliency trackers!).
     *   3. If close-up FaceInd (gid A) and HeadInd (gid B) are split across two co-located groups,
     *      redirect cmd=6 to HeadInd group B; otherwise defer pure FaceInd VIPs to Hook A1/B1! */
    if (!fp_a0_rect_in_user_af_area(grp ? &tgt_r : (const z8_rect16_t *)0)) {
        uint64_t ret = fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
        a0->handled_frame_id = frame_id;
        a0->was_promoted     = 0u;
        a0->orig_primary_gid = orig_ss_gid;
        a0->chosen_gid       = -1;
        a0->chosen_cx        = 0;
        a0->matched_person   = -1;
        a0->matched_rank     = 255u;
        a0->handled_valid |= 1u;
        return ret;
    }
    int is_auto_saliency_fb = (orig_cmd == Z8_SW_CMD_TOUCH_OR_AREA && man_ovr == 1u && fp_read_af_area_mode() == 3u);
    int can_inject = (inj_grp != NULL) && !is_auto_saliency_fb &&
                     (orig_cmd == Z8_SW_CMD_AUTO_KEEP     ||
                      orig_cmd == Z8_SW_CMD_TOUCH_OR_AREA ||
                      orig_cmd == Z8_SW_CMD_EYE_HOLD);

    if (!can_inject || (human_cnt == 1u && orig_ss_gid == inject_gid)) {
        uint64_t ret = fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);
        int32_t post_ss = ss_gid_ptr ? *ss_gid_ptr : -1;
        int sl_idx = fp_find_entry_by_gid(sl, target_gid);
        int sl_is_pri = (sl_idx >= 0 && sl->entries[sl_idx].selection_rank == Z8_RANK_PRIMARY);
        a0->handled_frame_id = frame_id;
        a0->was_promoted     = 0u;
        a0->orig_primary_gid = orig_ss_gid;
        a0->chosen_gid       = target_gid;
        a0->chosen_cx        = chosen_cx;
        a0->matched_person   = matched_person;
        a0->matched_rank     = matched_rank;
        if (sl_is_pri) {
            a0->handled_valid |= 1u;
        } else if (!can_inject && !is_auto_saliency_fb && target_gid >= 0 && mode == Z8_FP_MODE_REID) {
            /* r126 Route C1: Pure FaceInd VIP (no HeadInd -> skipped cmd=6 to prevent
             * 0x410F32E8 KLT zombie!) — leave bit 0 clear & set bit 1 so Hook A1 activates
             * target_gid's SelectionList entry in-place (action_mode=2, rank=PRIMARY)
             * WITHOUT ever writing SS+0x1C08! */
            a0->handled_valid = (a0->handled_valid & ~1u) | 2u;
        } else if (sl_idx < 0) {
            a0->handled_valid |= 1u;
        }
        if (mode == Z8_FP_MODE_REID) {
            int ok_nocmd = (post_ss == inject_gid || sl_is_pri) ? 1 : 0;
            fp_p0_a0_telem_record(st, frame_id, now_ms, target_gid, inject_gid, post_ss, ok_nocmd);
        }
        return ret;
    }

    int32_t orig_slot = fp_read_switch_slot();
    int32_t orig_arg  = fp_read_direct_target_gid();

    volatile z8_fp_a0b_handoff_t *a0b = fp_a0b_handoff();
    a0b->magic          = Z8_FP_A0B_HANDOFF_MAGIC;
    a0b->inject_gid     = inject_gid;
    a0b->saved_cmd      = orig_cmd;
    a0b->saved_slot     = orig_slot;
    a0b->saved_arg      = orig_arg;
    a0b->applied        = 0u;
    a0b->yielded_manual = 0u;
    a0b->armed          = 1u;

    fp_write_direct_target_gid(inject_gid);
    fp_write_switch_cmd(Z8_SW_CMD_DIRECT_GID);
    fp_dmb_ishst();

    uint64_t ret = fp_call_ss_cb_sanitized(fn_ptr, msg_id, sl, st);

    a0b->armed = 0u; /* Always disarm on return */
    if (a0b->yielded_manual != 0u) {
        if ((st->flags & Z8_FP_FLAG_RESPECT_MANUAL) != 0u) {
            uint32_t dl = now_ms + Z8_FP_MANUAL_LEASE_MS;
            a0->lease_until_ms = dl ? dl : 1u;
        }
        fp_reset_reid_hyst_and_epoch(st, 0);
        a0->handled_frame_id = frame_id;
        a0->was_promoted     = 0u;
        a0->orig_primary_gid = orig_ss_gid;
        a0->chosen_gid       = -1;
        a0->chosen_cx        = 0;
        a0->matched_person   = -1;
        a0->matched_rank     = 255u;
        a0->handled_valid   |= 1u;
        return ret;
    }

    uint32_t rest_cmd  = (a0b->applied != 0u) ? a0b->saved_cmd  : orig_cmd;
    int32_t  rest_slot = (a0b->applied != 0u) ? a0b->saved_slot : orig_slot;
    int32_t  rest_arg  = (a0b->applied != 0u) ? a0b->saved_arg  : orig_arg;

    fp_write_switch_cmd(rest_cmd);
    fp_write_direct_target_gid(rest_arg);
    fp_sync_ss_post_direct_gid(rest_cmd, rest_slot, inj_grp, inject_gid);
    fp_dmb_ish();

    int32_t post_ss_gid = ss_gid_ptr ? *ss_gid_ptr : inject_gid;
    int sl_inj_idx = fp_find_entry_by_gid(sl, inject_gid);
#ifdef Z8_FACEPRIO_HOST_TEST
    int promoted_ok = (post_ss_gid == inject_gid ||
                       (sl_inj_idx >= 0 && sl->entries[sl_inj_idx].selection_rank == Z8_RANK_PRIMARY));
#else
    int promoted_ok = (post_ss_gid == inject_gid ||
                       (sl_inj_idx >= 0 && sl->entries[sl_inj_idx].selection_rank == Z8_RANK_PRIMARY));
#endif

    a0->a0_injections++;
    a0->handled_frame_id = frame_id;
    a0->was_promoted     = (promoted_ok && orig_ss_gid != inject_gid) ? 1u : 0u;
    a0->orig_primary_gid = orig_ss_gid;
    a0->chosen_gid       = promoted_ok ? inject_gid : target_gid;
    a0->chosen_cx        = chosen_cx;
    a0->matched_person   = matched_person;
    a0->matched_rank     = matched_rank;
    if (promoted_ok) {
        a0->handled_valid |= 1u;
    }
    if (mode == Z8_FP_MODE_REID) {
        fp_p0_a0_telem_record(st, frame_id, now_ms, target_gid, inject_gid, post_ss_gid, promoted_ok);
    }
    return ret;
}

FP_R121_HIL_SECTION static int fp_a1_target_in_user_af_area(
    const z8_commit_ctx_t *ctx, int target_idx, int32_t target_gid, uint32_t mode
);

/* r126 Route C1: Activate a pure FaceInd VIP's SelectionList entry in-place when Hook A0
 * intentionally skipped cmd=6 (no HeadInd -> avoids 0x410F32E8 KLT zombie!).
 * Strictly honors 0x40FF8174 invariants (count(rank==2)<=1, count(rank==1)<=2, grp->state==2,
 * input_cat<14) and NEVER writes SS+0x1C08 so native 0x40FF8174 + 0x410FB4C0 draw the primary
 * box on the VIP's face automatically while preserving future HeadInd A0b transitions! */
FP_R126_RC_SECTION static int fp_a1_route_c1_activate_sl(
    volatile z8_faceprio_state_t *st,
    const z8_commit_ctx_t        *ctx,
    z8_fp_a0_state_t             *a0,
    uint32_t                      mode
) {
    a0->handled_valid &= ~3u;
    int32_t target_gid = a0->chosen_gid;
    z8_selection_list_t *sl = ctx ? ctx->selection_list : (z8_selection_list_t *)0;
    const z8_subject_db_t *db = ctx ? ctx->db : (const z8_subject_db_t *)0;
    if (!sl || !db || target_gid < 0 || target_gid >= (int32_t)Z8_MAX_GROUPS) {
        return 0;
    }
    int32_t n = sl->count;
    if (n <= 0 || n > (int32_t)Z8_MAX_SELECTION_ENTRIES) {
        return 0;
    }
    /* Confirm target group is active & non-expired in SubjectDb (required by 0x40FF8348) */
    int db_active = 0;
    for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
        if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE &&
            db->groups[g].all_parts_expired == 0u &&
            db->groups[g].group_id == target_gid) {
            db_active = 1;
            break;
        }
    }
    if (!db_active) {
        st->last_chosen_gid = -1;
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_no_target++;
        return 1;
    }

    int target_idx = -1;
    uint32_t best_rank = 0u;
    int target_was_active = 0;
    int old_pri = -1;
    int sec_cnt = 0;
    for (int32_t i = 0; i < n; ++i) {
        const z8_selection_entry_t *e = &sl->entries[i];
        if (e->selection_rank == Z8_RANK_PRIMARY) {
            if (old_pri < 0 || e->action_mode != 0u) old_pri = (int)i;
        } else if (e->selection_rank == Z8_RANK_SECONDARY) {
            sec_cnt++;
        }
        if (e->group_id == target_gid) {
            int is_act = (e->action_mode != 0u) ? 1 : 0;
            if (target_idx < 0 ||
                (is_act && !target_was_active) ||
                (is_act == target_was_active && e->selection_rank > best_rank)) {
                target_idx        = (int)i;
                best_rank         = e->selection_rank;
                target_was_active = is_act;
            }
        }
    }

    st->last_orig_primary_gid = (old_pri >= 0) ? sl->entries[old_pri].group_id : a0->orig_primary_gid;
    if (target_idx < 0 || !fp_a1_target_in_user_af_area(ctx, target_idx, target_gid, mode)) {
        st->last_chosen_gid = -1;
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_no_target++;
        return 1;
    }

    st->last_chosen_gid = target_gid;
    st->last_chosen_cx  = a0->chosen_cx;
    if ((st->flags & Z8_FP_FLAG_DIAG_DISABLE_A1_SWAP) != 0u) {
        if (target_was_active && sl->entries[target_idx].selection_rank == Z8_RANK_PRIMARY) {
            if (mode == Z8_FP_MODE_REID) {
                fp_publish_blue_status(1, a0->matched_person, target_gid, a0->matched_rank);
            }
            st->already_primary++;
        } else {
            fp_publish_blue_status(0, -1, -1, 255u);
            st->bypass_no_target++;
        }
        return 1;
    }

    if (target_was_active && sl->entries[target_idx].selection_rank == Z8_RANK_PRIMARY) {
        if (mode == Z8_FP_MODE_REID) {
            fp_publish_blue_status(1, a0->matched_person, target_gid, a0->matched_rank);
        }
        st->already_primary++;
        return 1;
    }

    uint32_t prev_target_rank = sl->entries[target_idx].selection_rank;
    if (old_pri >= 0 && old_pri != target_idx) {
        if (prev_target_rank == Z8_RANK_SECONDARY || sec_cnt < 2) {
            sl->entries[old_pri].selection_rank = Z8_RANK_SECONDARY;
        } else {
            sl->entries[old_pri].selection_rank = Z8_RANK_CANDIDATE;
            st->invariant_demotes++;
        }
        sl->entries[old_pri].priority_flag = 0u;
    }

    if (sl->entries[target_idx].action_mode == 0u) {
        sl->entries[target_idx].action_mode    = 2u;
        sl->entries[target_idx].input_cat      = Z8_CAT_FACE_IND;
        sl->entries[target_idx].suppress_count = 0u;
    }
    sl->entries[target_idx].selection_rank    = Z8_RANK_PRIMARY;
    sl->entries[target_idx].priority_flag     = 1u;
    sl->entries[target_idx].selected_part_cat = Z8_CAT_NONE;

    if ((st->flags & Z8_FP_FLAG_SYNC_SS_CACHE) != 0u) {
        volatile uint32_t *ss_cache = fp_ss_primary_cache_words();
        volatile uint32_t *ss_valid = fp_ss_primary_cache_valid();
        if (ss_cache) fp_copy_entry_words(ss_cache, &sl->entries[target_idx]);
        if (ss_valid) *ss_valid = 1u;
    }

    if (mode == Z8_FP_MODE_REID) {
        fp_publish_blue_status(1, a0->matched_person, target_gid, a0->matched_rank);
    } else {
        fp_publish_blue_status(0, -1, -1, 255u);
    }
    fp_dmb_ish();
    st->promotions++;
    return 1;
}

FP_R126_RC_SECTION static int fp_a1_consume_a0_handoff(
    volatile z8_faceprio_state_t *st,
    const z8_commit_ctx_t        *ctx,
    uint32_t                      mode
) {
    z8_fp_a0_state_t *a0 = fp_a0_state();
    if (a0->magic != Z8_FP_A0_STATE_MAGIC || a0->handled_frame_id != ctx->frame_id) {
        return 0;
    }
    /* During AF the native selector can keep SS on the VIP while rebuilding
     * the commit list around a different subject. Reconcile the actual list
     * after the manual-switch gate, using only this frame's verified group. */
    const volatile Z8AiUiState *ui = fp_ai_ui();
    int held_vip = mode == Z8_FP_MODE_REID && a0->chosen_gid >= 0 &&
        a0->chosen_gid == st->hyst_active_gid && a0->matched_person >= 0 &&
        fp_read_photo_af_area_setdb() == Z8_SETDB_AF_AREA_AUTO && ui &&
        __atomic_load_n(&ui->af_reserved[Z8_AI_AF_RES_LV_AF_HELD], __ATOMIC_ACQUIRE);
    if ((a0->handled_valid & 2u) != 0u || (held_vip && (a0->handled_valid & 1u))) {
        return fp_a1_route_c1_activate_sl(st, ctx, a0, mode);
    }
    if ((a0->handled_valid & 1u) == 0u) {
        return 0;
    }
    a0->handled_valid &= ~3u;

    st->last_orig_primary_gid = a0->orig_primary_gid;
    st->last_chosen_gid       = a0->chosen_gid;
    st->last_chosen_cx        = a0->chosen_cx;

    if (a0->chosen_gid < 0) {
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_no_target++;
        return 1;
    }
    if (mode == Z8_FP_MODE_REID) {
        fp_publish_blue_status(1, a0->matched_person, a0->chosen_gid, a0->matched_rank);
    } else {
        fp_publish_blue_status(0, -1, -1, 255u);
    }
    if (a0->was_promoted) {
        st->promotions++;
    } else {
        st->already_primary++;
    }
    return 1;
}

/* ============================================================================
 * Exported Hook Site A1 Pre-Handler (Called by z8_faceprio_a1_trampoline)
 * ============================================================================ */

FP_R121_HIL_SECTION static int fp_a1_target_in_user_af_area(
    const z8_commit_ctx_t *ctx, int target_idx, int32_t target_gid, uint32_t mode
) {
    uint32_t setdb_area = fp_read_photo_af_area_setdb();
    if (!z8_setdb_af_area_is_bounded(setdb_area)) return 1;
    if (z8_setdb_af_area_is_custom(setdb_area)) {
        /* Report a matched native VIP without promoting another group. */
        return ctx && ctx->selection_list && target_idx >= 0 &&
               target_idx < ctx->selection_list->count &&
               ctx->selection_list->entries[target_idx].action_mode != 0u &&
               ctx->selection_list->entries[target_idx].selection_rank == Z8_RANK_PRIMARY;
    }
    if (z8_setdb_af_area_is_point_only(setdb_area)) return 0;

    z8_rect16_t r;
    r.x = 0; r.y = 0; r.w = 0; r.h = 0;
    int have_r = 0;
    if (ctx && ctx->db != NULL) {
        if (fp_db_find_human_geom_ex(ctx->db, target_gid, (mode == Z8_FP_MODE_REID) ? 1 : 0,
                                     &r, (uint32_t *)0) != NULL && r.w > 0 && r.h > 0) {
            have_r = 1;
        }
    }
    if (!have_r && ctx && ctx->selection_list && target_idx >= 0 &&
        target_idx < ctx->selection_list->count) {
        const z8_selection_entry_t *e = &ctx->selection_list->entries[target_idx];
        if (e->rect_w > 0 && e->rect_h > 0) {
            r.x = (int16_t)(e->rect_x + (e->rect_w >> 1));
            r.y = (int16_t)(e->rect_y + (e->rect_h >> 1));
            r.w = e->rect_w;
            r.h = e->rect_h;
            have_r = 1;
        }
    }
    if (!have_r) return 0;
    int32_t af_cx, af_cy, af_w, af_h, fw = 384, fh = 256;
    fp_read_frame_dims(&fw, &fh);
    z8_setdb_af_area_box_q12(setdb_area, fp_af_area_q12_rect(), fp_af_grid_xy(),
                             &af_cx, &af_cy, &af_w, &af_h);
    return z8_af_cv_box_overlaps_q12((int32_t)r.x, (int32_t)r.y, (int32_t)r.w, (int32_t)r.h,
                                     fw, fh, af_cx, af_cy, af_w, af_h);
}

void z8_faceprio_a1_pre_c(z8_commit_ctx_t *ctx) {
    volatile z8_faceprio_state_t *st = fp_state();
    if (!st) {
        return;
    }

    fp_lazy_init(st);
    st->hook_calls++;

    /* 1. Safe-bypass, enrollment yield & mode check */
    if (!fp_nf_allowed(st)) {
        fp_reset_reid_hyst_and_epoch(st, 0);
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_disabled++;
        return;
    }
    /* r108: Yield Hook A1 VIP promotion completely while on-camera enrollment is active so
     * native Nikon eye-AF & Multi-Selector L/R freely select ANY target in multi-person shots! */
    if (st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] != 0u) {
        fp_reset_reid_hyst_and_epoch(st, 0);
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_disabled++;
        return;
    }
    uint32_t mode = st->mode;
    if (mode == Z8_FP_MODE_OFF || mode > Z8_FP_MODE_REID) {
        fp_reset_reid_hyst_and_epoch(st, 0);
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_disabled++;
        return;
    }
    if (mode != Z8_FP_MODE_REID) {
        fp_reset_reid_hyst_and_epoch(st, 0);
    }

    if (ctx == NULL || ctx->selection_list == NULL) {
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_no_target++;
        return;
    }

    z8_selection_list_t *sl = ctx->selection_list;
    int a1_new_fid = (st->hook_calls <= 1u || ctx->frame_id != st->last_frame_id) ? 1 : 0;
    st->last_frame_id   = ctx->frame_id;
    st->last_cand_count = (uint32_t)(sl->count > 0 ? sl->count : 0);

    /* 2. Zero-overhead bypass if empty/invalid OR single candidate in LEFTMOST/RIGHTMOST mode.
     *    NOTE: In REID mode with 1 face, we STILL run hysteresis so the Native Plane 3 Blue
     *    Focus Box illuminates immediately for a solo registered VIP portrait! */
    if (sl->count <= 0 || sl->count > (int32_t)Z8_MAX_SELECTION_ENTRIES) {
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_single++;
        return;
    }
    if (sl->count == 1 && mode != Z8_FP_MODE_REID) {
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_single++;
        return;
    }

    /* 3. Anti-fight rule: yield immediately whenever user manually switched subject.
     *    r109 ROM-verified fix (SubjectSelectService::select 0x410EE07C vs 0x410EDF88):
     *    In Auto-Area AF standby (cmd==0), Nikon sets [SS+0x1564]=2 AND [SS+0x159C]=0 on EVERY
     *    normal frame whenever any primary exists! Only real manual L/R switches set [SS+0x159C]=2
     *    (and latch [SS_HELPER+0x138]=1 across frames). Require man_reason==2 for man_ovr==2! */
    uint8_t  man_active = fp_read_manual_active();
    uint32_t man_ovr    = fp_read_manual_override();
    uint32_t man_reason = fp_read_manual_reason();
    uint32_t sw_cmd     = fp_read_switch_cmd();
    st->last_manual_flags = (int32_t)(((man_reason & 0xFFu) << 24) |
                                      ((sw_cmd & 0xFFu) << 16) |
                                      ((man_ovr & 0xFFu) << 8) |
                                      (uint32_t)man_active);

    if ((st->flags & Z8_FP_FLAG_RESPECT_MANUAL) != 0u) {
        int explicit_sw = (sw_cmd == Z8_SW_CMD_SWITCH_LEFT  ||
                           sw_cmd == Z8_SW_CMD_SWITCH_RIGHT ||
                           sw_cmd == Z8_SW_CMD_DIRECT_GID   ||
                           sw_cmd == Z8_SW_CMD_TOGGLE_LR);
        if (man_active != 0u || (man_ovr == 2u && man_reason == 2u) || explicit_sw) {
            fp_reset_reid_hyst_and_epoch(st, 0);
            fp_publish_blue_status(0, -1, -1, 255u);
            st->bypass_manual++;
            return;
        }
    }

    if (mode == Z8_FP_MODE_REID) {
        z8_fp_a0_state_t *a0r = fp_a0_state();
        if (a0r && a0r->magic == Z8_FP_A0_STATE_MAGIC) {
            a0r->prev_enroll_active = (uint8_t)(a0r->prev_enroll_active | 2u);
        }
    }

    /* 3b. r110: Consume synchronous Hook A0 (0x40FEAE50) native cmd=6 promotion handoff */
    if (fp_a1_consume_a0_handoff(st, ctx, mode)) {
        return;
    }

    if (a1_new_fid && ctx->db != NULL) {
        z8_fp_a0_state_t *a0d = fp_a0_state();
        if (a0d->magic == Z8_FP_A0_STATE_MAGIC && fp_det_mode_changed(a0d, ctx->db)) {
            fp_reset_reid_hyst_and_epoch(st, 1);
            if (mode == Z8_FP_MODE_REID) {
                a0d->prev_enroll_active = (uint8_t)(a0d->prev_enroll_active | 2u);
            }
        }
    }

    /* 4. Locate current stock primary & secondary count for telemetry and invariants */
    int old_pri = -1;
    int sec_cnt = 0;
    for (int32_t i = 0; i < sl->count; ++i) {
        uint32_t r = sl->entries[i].selection_rank;
        if (r == Z8_RANK_PRIMARY) {
            old_pri = (int)i;
        } else if (r == Z8_RANK_SECONDARY) {
            sec_cnt++;
        }
    }
    st->last_orig_primary_gid = (old_pri >= 0) ? sl->entries[old_pri].group_id : -1;

    /* 5. Select target index according to active mode */
    int target_idx = -1;
    int32_t chosen_cx = 0;
    int32_t matched_person = -1;
    uint32_t matched_rank = 255u;
    if (mode == Z8_FP_MODE_LEFTMOST) {
        target_idx = fp_select_extreme_x(ctx, 0, &chosen_cx);
        fp_publish_blue_status(0, -1, -1, 255u);
    } else if (mode == Z8_FP_MODE_RIGHTMOST) {
        target_idx = fp_select_extreme_x(ctx, 1, &chosen_cx);
        fp_publish_blue_status(0, -1, -1, 255u);
    } else if (mode == Z8_FP_MODE_REID) {
        target_idx = fp_select_reid_hysteresis(st, ctx, a1_new_fid, &chosen_cx, &matched_person, &matched_rank);
    }

    if (target_idx < 0) {
        st->last_chosen_gid = -1;
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_no_target++;
        return;
    }

    int32_t target_gid = sl->entries[target_idx].group_id;
    if (!fp_a1_target_in_user_af_area(ctx, target_idx, target_gid, mode)) {
        st->last_chosen_gid = -1;
        fp_publish_blue_status(0, -1, -1, 255u);
        st->bypass_no_target++;
        return;
    }
    st->last_chosen_gid = target_gid;
    st->last_chosen_cx  = chosen_cx;
    if (mode == Z8_FP_MODE_REID) {
        fp_publish_blue_status(1, matched_person, target_gid, matched_rank);
    }

    if (sl->count <= 1 ||
        sl->entries[target_idx].selection_rank == Z8_RANK_PRIMARY ||
        (old_pri >= 0 && sl->entries[old_pri].group_id == target_gid)) {
        /* r123: Do NOT forge SS+0x1C08 here — let Nikon's native tracker own SS+0x1C08 so
         * ROM 0x410EDF6C never falsely skips Hook A0b cmd=6 and Plane 3 Blue Box stays honest! */
        st->already_primary++;
        return;
    }

    /* 6. Safe rank swap strictly preserving 0x40FF8174 hard invariants:
     *      count(selection_rank == 2) <= 1  (else status = -7)
     *      count(selection_rank == 1) <= 2  (else status = -8)
     */
    if ((st->flags & Z8_FP_FLAG_DIAG_DISABLE_A1_SWAP) != 0u) {
        st->bypass_no_target++; /* r124 live ablation: A1 swap OFF (Blue-Box status still published) */
        return;
    }
    uint32_t prev_target_rank = sl->entries[target_idx].selection_rank;
    if (old_pri >= 0) {
        if (prev_target_rank == Z8_RANK_SECONDARY || sec_cnt < 2) {
            sl->entries[old_pri].selection_rank = Z8_RANK_SECONDARY;
        } else {
            sl->entries[old_pri].selection_rank = Z8_RANK_CANDIDATE;
            st->invariant_demotes++;
        }
        sl->entries[old_pri].priority_flag = 0u;
    }

    sl->entries[target_idx].selection_rank    = Z8_RANK_PRIMARY;
    sl->entries[target_idx].priority_flag     = 1u;
    /* Let 0x40FF8174 auto-resolve LEyeInd / REyeInd / FaceInd on the newly promoted face! */
    sl->entries[target_idx].selected_part_cat = Z8_CAT_NONE;

    /* 7. Mirror primary entry cache ONLY (r123: NEVER write SS+0x1C08! Only Nikon ROM may
     * update SS+0x1C08 so 0x410EDF6C never falsely skips Hook A0b cmd=6 on the next frame!) */
    if ((st->flags & Z8_FP_FLAG_SYNC_SS_CACHE) != 0u) {
        volatile uint32_t *ss_cache = fp_ss_primary_cache_words();
        volatile uint32_t *ss_valid = fp_ss_primary_cache_valid();
        if (ss_cache) {
            fp_copy_entry_words(ss_cache, &sl->entries[target_idx]);
        }
        if (ss_valid) {
            *ss_valid = 1u;
        }
    }

    fp_dmb_ish();
    st->promotions++;
}

/* ============================================================================
 * Exported Layer 0 NV12 Lock-Free Tap (~20 ns, called at 0x40E9A540 entry
 * BEFORE layer0_is_dormant_fast so Re-ID works even when FilmSim/LUT are OFF)
 * ============================================================================ */

void z8_faceprio_layer0_tap_c(uint32_t route, const void *pkt) {
    volatile z8_faceprio_state_t *st = fp_state();
    if (!st || !pkt) {
        return;
    }
    if (st->magic != Z8_FACEPRIO_STATE_MAGIC) {
        return;
    }
    if ((st->flags & Z8_FP_FLAG_M1_AUTO_HD_TAP) != 0u) {
        volatile z8_nf_ctrl_view_t *ctrl = fp_nf_ctrl();
        if (ctrl && ctrl->magic == Z8_NF_CTRL_MAGIC && ctrl->safe_bypass != 0u) {
            return;
        }
    } else {
        volatile z8_nf_ctrl_view_t *ctrl = fp_nf_ctrl();
        uint32_t c2_cm = (ctrl && ctrl->magic == Z8_NF_CTRL_MAGIC && ctrl->safe_bypass == 0u)
                       ? (__atomic_load_n(&ctrl->reserved[2], __ATOMIC_ACQUIRE) & 0x0Fu)
                       : 0u;
        if (c2_cm == 0u && !z8_bird_af_on()) {
            if (!fp_nf_allowed_tap(st)) {
                return;
            }
            if (st->mode != Z8_FP_MODE_REID &&
                (st->flags & Z8_FP_FLAG_FACENP_V2_TAP) == 0u &&
                st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] == 0u) {
                return;
            }
        }
    }

    /* Read Layer 0 enqueue pkt fields strictly aligned (layer0_provider.c:1161-1168) */
    if (((uintptr_t)pkt & 7u) != 0u) {
        return;
    }
    const uint8_t  *b = (const uint8_t *)pkt;
    uint8_t fmt = b[0];
    if (fmt != 1u) { /* 1 = NV12 */
        return;
    }
    uint16_t y_stride  = *(const uint16_t *)(b + 0x10u);
    uint16_t uv_stride = *(const uint16_t *)(b + 0x12u);
    uint16_t width     = *(const uint16_t *)(b + 0x18u);
    uint16_t height    = *(const uint16_t *)(b + 0x1Au);
    uint64_t y_raw     = *(const uint64_t *)(b + 0x20u);
    uint64_t uv_raw    = *(const uint64_t *)(b + 0x28u);

    if (width == 0u || height == 0u || y_stride < width || uv_stride < width ||
        y_raw == 0u || uv_raw == 0u) {
        st->tap_drops++;
        return;
    }

    /* Seqlock write: odd -> store payload -> dmb ishst -> even */
    uint32_t seq = st->l0_tap.seq;
    st->l0_tap.seq = (seq + 1u) | 1u;
    fp_dmb_ishst();

    volatile Z8EnrollSharedBlock *en = z8_enroll_shared_state();
    if (en->magic == Z8_ENROLL_SHARED_MAGIC &&
        (st->reserved[Z8_FP_RES_ENROLL_ACTIVE_FLAG] || en->check_result==1u)) {
        const volatile z8_subject_db_t *db = fp_read_subject_db();
        en->tap_db_frame = db ? db->frame_id : 0u;
    } else if (en->magic == Z8_ENROLL_SHARED_MAGIC) {
        en->tap_db_frame = 0u;
    }
    st->l0_tap.route     = route;
    st->l0_tap.y_raw     = y_raw;
    st->l0_tap.uv_raw    = uv_raw;
    st->l0_tap.width     = width;
    st->l0_tap.height    = height;
    st->l0_tap.y_stride  = y_stride;
    st->l0_tap.uv_stride = uv_stride;

    fp_dmb_ishst();
    st->l0_tap.seq = (seq + 2u) & ~1u;
    st->tap_frames++;
}

#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST)
__attribute__((section(".face_vault")))
#endif
void z8_faceprio_layer0_tap_sync_c(uint32_t route, const void *pkt,
                                   int has_stamp, uint64_t source_stamp,
                                   uint64_t enqueue_us) {
#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST)
    volatile z8_faceprio_state_t *st = fp_state();
    if (!st || !pkt || st->magic != Z8_FACEPRIO_STATE_MAGIC) {
        return;
    }
    uint32_t tap_seq = st->l0_tap.seq;
    if (tap_seq == 0u || (tap_seq & 1u) != 0u) {
        return;
    }
    volatile z8_l0_tap_sync_t *sync = (volatile z8_l0_tap_sync_t *)(uintptr_t)Z8_L0_TAP_SYNC_VA;
    uint64_t prev_enq_us = sync->enqueue_us;
    uint64_t prev_stamp  = sync->source_stamp;
    uint32_t prev_route  = sync->route;
    uint32_t prev_count  = sync->enqueue_count;

    uint32_t cv_fid = st->last_frame_id;
    uintptr_t db_va = *(const volatile uintptr_t *)(uintptr_t)Z8_DRAM_SUBJECT_DB_PTR;
    const z8_subject_db_t *db = (db_va >= 0x0A00000000ULL && db_va < 0x0A40000000ULL && (db_va & 7ULL) == 0ULL)
        ? (const z8_subject_db_t *)db_va : (const z8_subject_db_t *)0;
    int has_cv = 0;
    if (db) {
        uint32_t df = db->frame_id;
        if (df != 0u) {
            cv_fid = df;
            has_cv = 1;
        }
    }
    uint32_t flags = 0u;
    if (has_stamp) {
        flags |= Z8_L0_SYNC_FLAG_HAS_STAMP;
        if (prev_count == 0u || source_stamp >= prev_stamp) {
            flags |= Z8_L0_SYNC_FLAG_STAMP_MONO;
        }
    }
    if (has_cv) {
        flags |= Z8_L0_SYNC_FLAG_HAS_CV_FID;
    }
    if (prev_count > 0u && prev_route != route) {
        flags |= Z8_L0_SYNC_FLAG_ROUTE_CHANGED;
    }
    uint32_t delta_us = 0u;
    if (prev_count > 0u && prev_route == route && enqueue_us >= prev_enq_us) {
        uint64_t d = enqueue_us - prev_enq_us;
        delta_us = (d > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)d;
    }
    uint32_t s = __atomic_load_n(&sync->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&sync->seq, (s + 1u) | 1u, __ATOMIC_RELEASE);
    fp_dmb_ishst();
    sync->magic            = Z8_L0_SYNC_MAGIC;
    sync->tap_seq          = tap_seq;
    sync->route            = route;
    sync->source_stamp     = has_stamp ? source_stamp : 0ULL;
    sync->enqueue_us       = enqueue_us;
    sync->cv_frame_id_enq  = cv_fid;
    sync->det_frame_id_enq = cv_fid;
    sync->y_raw_lo32       = (uint32_t)(st->l0_tap.y_raw & 0xFFFFFFFFULL);
    sync->delta_us         = delta_us;
    sync->flags            = flags;
    sync->enqueue_count    = prev_count + 1u;
    sync->reserved[0]      = 0u;
    sync->reserved[1]      = 0u;
    fp_dmb_ishst();
    __atomic_store_n(&sync->seq, (s + 2u) & ~1u, __ATOMIC_RELEASE);
#else
    (void)route; (void)pkt; (void)has_stamp; (void)source_stamp; (void)enqueue_us;
#endif
}

/* ============================================================================
 * j10 Video Core 2 Conditional Unlock & Slot 31/32 Masking (0x40FEBC68 / 88)
 *
 * Keeps XM6 Core 2 running in Video mode (Preview + REC) EXCLUSIVELY for
 * Slot 35 FACENP V3 when VIP Face Priority is active and Video Subject Detect
 * is Auto (1) or People (2), while:
 *   - NEVER touching 0x41033BD8/BE4/BF0 (system sleep/playback/shutdown).
 *   - ALWAYS forcing Hook 2 (0x40FEBC88) pol_flg return to 0 in Video mode
 *     (cv_mode > 0x212) so stock 0x40FEBC90 -> 0x40FEBCB0 clears bits 2 & 4
 *     of [x19,#0x28] (Slot 31 Animal & Slot 32 Vehicle 100% disabled).
 *   - Dynamically waking/powering-off Core 2 via *(u8*)(cv+0x15C8) = 0 when
 *     VIP or Subject Detect toggles live in Video mode, with atomic Core 2
 *     busy guards (active CORE2_HW readers, Slot 35/36 inflight, mailbox,
 *     loader, quarantine) + 4-frame idle debounce before requesting poweroff.
 * ============================================================================ */

#define Z8_C2V_CV_MODE_PHOTO_MAX   0x212u
#define Z8_C2V_CV_OFF_APPLIED      0x15C8u
#define Z8_C2V_CV_OFF_SLOT29_BUSY  0x1D50u
#define Z8_C2V_OFF_IDLE_DEBOUNCE   4u
#define Z8_C2V_TRANSITION_CD       15u

static FP_C2VID_HOOK_SEC void c2v_ensure_init(volatile Z8C2VideoState *c2v) {
    if (!c2v || c2v->magic == Z8_C2_VIDEO_MAGIC) return;
    volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)c2v;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(Z8C2VideoState) >> 2); ++i) {
        w[i] = 0u;
    }
    c2v->version = Z8_C2_VIDEO_VERSION;
    c2v->magic   = Z8_C2_VIDEO_MAGIC;
}

static FP_C2VID_HOOK_SEC int c2v_is_safe_bypass(const z8_c2_video_env_t *e) {
    if (!e || e->standby_quiesce != 0u) return 1;
    if (!e->ctrl || e->ctrl->magic != Z8_NF_CTRL_MAGIC || e->ctrl->safe_bypass != 0u) {
        return 1;
    }
    return 0;
}

static FP_C2VID_HOOK_SEC int c2v_want_keep_on(const z8_c2_video_env_t *e) {
    if (c2v_is_safe_bypass(e)) return 0;
    uint32_t em = __atomic_load_n(&e->ctrl->enabled_mask, __ATOMIC_ACQUIRE);
    uint32_t sd = e->vid_subj & 0x0Fu;
    int want_vip = ((em & Z8_NF_MOD_FACEPRIO) != 0u &&
                    e->fp && e->fp->magic == Z8_FACEPRIO_STATE_MAGIC &&
                    e->fp->mode == Z8_FP_MODE_REID &&
                    (sd == 1u /* Auto */ || sd == 2u /* People */)) ? 1 : 0;
#if !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
    /* Phase 1.1 Bug 1B fix: keep Core 2 powered on during active face enrollment even in Video mode
     * when fp->mode == OFF (first-time registrant) or Video Subject Detect != People! */
    if (!want_vip && (em & Z8_NF_MOD_FACEPRIO) != 0u && !z8_diag_no_heal_req()) {
        const volatile Z8EnrollSharedBlock *esh = z8_enroll_shared_state();
        if ((esh && __atomic_load_n(&esh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC &&
             __atomic_load_n(&esh->pb_stage, __ATOMIC_ACQUIRE) != 0u) ||
            z8_p0_direct_is_active()) {
            want_vip = 1;
        }
    }
#endif
    uint32_t c2w = __atomic_load_n(&e->ctrl->reserved[2], __ATOMIC_ACQUIRE);
    uint32_t cm  = c2w & 0x0Fu;
    int want_c2_ppl = ((cm == Z8_AF_C2_AUTO || cm == Z8_AF_C2_PEOPLE) &&
                       sd == 2u /* People */) ? 1 : 0;
    if (!want_vip && !want_c2_ppl) {
        return 0;
    }
    if (!e->hub || e->hub->magic != Z8_AI_HUB_MAGIC) return 0;
    if (__atomic_load_n(&e->hub->router_breaker_tripped, __ATOMIC_ACQUIRE) != 0u) return 0;
    if (e->rg && __atomic_load_n(&e->rg->c2_quarantine_active, __ATOMIC_SEQ_CST) != 0u) {
        return 0;
    }
    return 1;
}

static FP_C2VID_HOOK_SEC int c2v_core2_hw_busy(const z8_c2_video_env_t *e) {
    if (!e) return 1;
    if (!e->mb_idle) return 1;
    if (e->hub && e->hub->magic == Z8_AI_HUB_MAGIC) {
        if (__atomic_load_n(&e->hub->loader_state, __ATOMIC_ACQUIRE) != Z8_AI_LDR_IDLE ||
            __atomic_load_n(&e->hub->router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&e->hub->router_reserved[Z8_AI_ROUTER_RES_C2_LEASE], __ATOMIC_SEQ_CST) != 0u) {
            return 1;
        }
    }
    if (e->rg && e->rg->magic == Z8_AI_RES_GUARD_MAGIC) {
        if (__atomic_load_n(&e->rg->c2_active_slot35_seq, __ATOMIC_SEQ_CST) != 0u ||
            __atomic_load_n(&e->rg->m1_inflight_seq, __ATOMIC_SEQ_CST) != 0u ||
            __atomic_load_n(&e->rg->c2_quarantine_active, __ATOMIC_SEQ_CST) != 0u ||
            __atomic_load_n(&e->rg->m1_quarantine_active, __ATOMIC_SEQ_CST) != 0u) {
            return 1;
        }
        for (uint32_t i = 0u; i < (uint32_t)Z8_AI_OWN_COUNT; ++i) {
            if (__atomic_load_n(&e->rg->owner_lease[i], __ATOMIC_SEQ_CST) != 0u &&
                (__atomic_load_n(&e->rg->owner_rflags[i], __ATOMIC_ACQUIRE) & Z8_AI_RFLAG_CORE2_HW) != 0u) {
                return 1;
            }
        }
        for (uint32_t i = 0u; i < (uint32_t)Z8_AI_C2_PART_COUNT; ++i) {
            if (__atomic_load_n(&e->rg->c2_entering[i], __ATOMIC_SEQ_CST) != 0u ||
                __atomic_load_n(&e->rg->c2_ticket[i], __ATOMIC_SEQ_CST) != 0u) {
                return 1;
            }
        }
    }
    return 0;
}

FP_C2VID_HOOK_SEC int z8_c2_video_eval_hook1_with_env(const z8_c2_video_env_t *e) {
    if (!e) return 0;
    volatile Z8C2VideoState *c2v = e->c2v;
    c2v_ensure_init(c2v);
    int want = c2v_want_keep_on(e);
    int busy = (e->c2_state == 2u) ? c2v_core2_hw_busy(e) : 0;

    if (c2v) {
        c2v->hook1_calls++;
        c2v->last_want_on  = (uint32_t)want;
        c2v->last_c2_state = e->c2_state;
        c2v->last_vid_subj = e->vid_subj & 0x0Fu;
        c2v->off_idle_streak = 0u;
    }

    if (want) {
        if (e->c2_state == 2u && e->fw2 == 1u && e->fault == 0u && busy) {
            if (c2v) c2v->hook1_busy_defers++;
            return -1;
        }
        if (c2v) {
            c2v->hook1_start_core++;
            c2v->transition_cd = Z8_C2V_TRANSITION_CD;
        }
        return 1;
    }

    if (e->c2_state == 2u && busy) {
        if (c2v) c2v->hook1_busy_defers++;
        return -1;
    }
    if (c2v) {
        c2v->hook1_poweroff_core++;
        c2v->transition_cd = Z8_C2V_TRANSITION_CD;
    }
    return 0;
}

FP_C2VID_HOOK_SEC uint32_t z8_c2_video_eval_hook2_with_env(
    const z8_c2_video_env_t *e,
    uint32_t                 cv_mode,
    volatile uint8_t        *cv_applied,
    uint8_t                  slot29_busy,
    uint32_t                 stock_ret
) {
    if (!e) return stock_ret;
    volatile Z8C2VideoState *c2v = e->c2v;

    if (cv_mode <= Z8_C2V_CV_MODE_PHOTO_MAX) {
        if (c2v && c2v->magic == Z8_C2_VIDEO_MAGIC) {
            c2v->hook2_photo_passthrough++;
            c2v->off_idle_streak = 0u;
            c2v->last_cv_mode    = cv_mode;
        }
        return stock_ret;
    }

    /* SAFE.FLAG / standby passthrough: zero DRAM mutation to CvAlgorithmService */
    if (c2v_is_safe_bypass(e)) {
        if (e->c2_state == 0u) return stock_ret;
        return 0u;
    }

    c2v_ensure_init(c2v);
    int want = c2v_want_keep_on(e);
    if (c2v) {
        c2v->hook2_video_frames++;
        c2v->last_want_on  = (uint32_t)want;
        c2v->last_c2_state = e->c2_state;
        c2v->last_cv_mode  = cv_mode;
        c2v->last_vid_subj = e->vid_subj & 0x0Fu;
    }

    if (c2v && c2v->transition_cd > 0u) {
        c2v->transition_cd--;
        return 0u;
    }

    if (cv_applied && *cv_applied == 1u && slot29_busy == 0u) {
        if (want && e->c2_state == 0u) {
            if (c2v) {
                c2v->off_idle_streak = 0u;
                c2v->hook2_wake_triggers++;
                c2v->transition_cd = Z8_C2V_TRANSITION_CD;
            }
            *cv_applied = 0u;
        } else if (!want && e->c2_state == 2u) {
            if (!c2v_core2_hw_busy(e)) {
                uint32_t st = c2v ? (c2v->off_idle_streak + 1u) : Z8_C2V_OFF_IDLE_DEBOUNCE;
                if (st >= Z8_C2V_OFF_IDLE_DEBOUNCE) {
                    if (c2v) {
                        c2v->off_idle_streak = 0u;
                        c2v->hook2_sleep_triggers++;
                        c2v->transition_cd = Z8_C2V_TRANSITION_CD;
                    }
                    *cv_applied = 0u;
                } else if (c2v) {
                    c2v->off_idle_streak = st;
                }
            } else if (c2v) {
                c2v->off_idle_streak = 0u;
            }
        } else if (c2v) {
            c2v->off_idle_streak = 0u;
        }
    }

    /* ALWAYS return 0 in Video mode so stock 0x40FEBC90 -> 0x40FEBCB0 masks Slot 31 & Slot 32! */
    return 0u;
}

#if defined(__aarch64__) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(V71R7_HOST_TEST)
static FP_C2VID_HOOK_SEC void c2v_fill_baremetal_env(z8_c2_video_env_t *e) {
    e->c2v             = (volatile Z8C2VideoState *)(uintptr_t)Z8_C2_VIDEO_STATE_VA;
    e->ctrl            = fp_nf_ctrl();
    e->fp              = fp_state();
    e->hub             = (const volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
    e->rg              = (const volatile Z8AiResGuardState *)(uintptr_t)Z8_AI_RES_GUARD_VA;
    e->standby_quiesce = __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_AI_STANDBY_QUIESCE_VA,
                                         __ATOMIC_ACQUIRE);
    e->vid_subj        = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_VIDEO_SUBJ_DETECT_VA;
    e->c2_state        = *(const volatile uint32_t *)(uintptr_t)Z8_DSP_CORE2_STATE_VA;
    e->fw2             = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_CORE2_FW_LOADED_VA;
    e->fault           = *(const volatile uint8_t  *)(uintptr_t)Z8_DSP_LOADER_FAULT_VA;
    const volatile uint32_t *mb = (const volatile uint32_t *)(uintptr_t)Z8_DSP_CORE2_MAILBOX_VA;
    e->mb_idle         = (mb[0] == Z8_DSP_C2_MB_IDLE_W0 &&
                          mb[1] == Z8_DSP_C2_MB_IDLE_W1 &&
                          mb[2] == Z8_DSP_C2_MB_IDLE_W2 &&
                          mb[3] == Z8_DSP_C2_MB_IDLE_W3) ? 1u : 0u;
    e->_pad            = 0u;
}

FP_C2VID_HOOK_SEC int z8_c2_video_hook1_decide_c(void) {
    z8_c2_video_env_t env;
    c2v_fill_baremetal_env(&env);
    return z8_c2_video_eval_hook1_with_env(&env);
}

FP_C2VID_HOOK_SEC uint32_t z8_c2_video_hook2_pol_flg_c(
    void    *req_x19,
    void    *cv_x21,
    uint32_t stock_ret
) {
    uint32_t cv_mode = 0u;
    if (req_x19) {
        uintptr_t mptr = *(const volatile uintptr_t *)((const uint8_t *)req_x19 + 0x10u);
        if (mptr >= UINT64_C(0x0A00000000) && (mptr & 3u) == 0u) {
            cv_mode = *(const volatile uint32_t *)(mptr + 4u);
        }
    }
    volatile uint8_t *cv_applied = (volatile uint8_t *)0;
    uint8_t slot29_busy = 1u;
    if (cv_x21) {
        cv_applied  = (volatile uint8_t *)cv_x21 + Z8_C2V_CV_OFF_APPLIED;
        slot29_busy = *((const volatile uint8_t *)cv_x21 + Z8_C2V_CV_OFF_SLOT29_BUSY);
    }
    z8_c2_video_env_t env;
    c2v_fill_baremetal_env(&env);
    return z8_c2_video_eval_hook2_with_env(&env, cv_mode, cv_applied, slot29_busy, stock_ret);
}
#endif
