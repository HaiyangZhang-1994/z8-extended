/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 (C3.11 / Pure-EL1) Universal Subject Policy Optimizer
 *
 * Hook Site A1 (ROM 0x40FEAEC0: bl #0x40ff8174 -> CvAlgorithmService::commitSubjectSelection).
 *
 * Bare-Metal EL1 Build Flags:
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Guaranteed Static & Runtime Properties:
 *   - 0 writable .data/.bss in ROM (all mutable state in 384 B boot-zeroed DRAM)
 *   - 0 FP instructions, 0 SIMD instructions, 0 Q-spills, 0 ARMv8.2+, 0 Split LL/SC
 *   - Strict O(1) bounded work (< 5 us worst case on Cortex-A53, N <= 32)
 *   - 100% instant manual L/R multi-selector yield & Face-Priority VIP coexistence
 *   - Strictly preserves 0x40FF8174 invariants: count(rank==2) <= 1, count(rank==1) <= 2
 */

#include "z8_subject_policy_abi.h"

/* ============================================================================
 * 1. Memory Access Abstraction (Bare-Metal Fixed DRAM vs Host Test/Benchmark)
 * ============================================================================ */

#ifdef Z8_SUBJ_POLICY_HOST_TEST

static z8_policy_host_env_t g_pol_host_env;

void z8_subject_policy_set_host_env(const z8_policy_host_env_t *env) {
    g_pol_host_env = *env;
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
static inline uint32_t pol_read_switch_cmd(void) {
    return g_pol_host_env.ss_switch_cmd ? *g_pol_host_env.ss_switch_cmd : 0u;
}
static inline uint32_t pol_read_gyro_state(void) {
    return g_pol_host_env.cv_gyro_state ? *g_pol_host_env.cv_gyro_state : 0u;
}
static inline void pol_read_frame_dims(int32_t *out_w, int32_t *out_h) {
    int32_t w = 384;
    int32_t h = 256;
    if (g_pol_host_env.ss_frame_rect) {
        int32_t rw = (int32_t)g_pol_host_env.ss_frame_rect[2];
        int32_t rh = (int32_t)g_pol_host_env.ss_frame_rect[3];
        if (rw > 0 && rh > 0) {
            w = rw;
            h = rh;
        }
    }
    *out_w = w;
    *out_h = h;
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
static inline void pol_dmb_ish(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
static inline void pol_dmb_ishst(void) {
    __atomic_thread_fence(__ATOMIC_RELEASE);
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
static inline int pol_valid_dram_ptr(const void *p, uint64_t bytes) {
    (void)bytes;
    return (p != NULL) ? 1 : 0;
}

#else /* Bare-metal Nikon Z8 EL1 */

static inline volatile z8_nf_ctrl_view_t *pol_nf_ctrl(void) {
    return (volatile z8_nf_ctrl_view_t *)(uintptr_t)Z8_NF_CTRL_VA;
}
static inline volatile z8_subject_policy_state_t *pol_state(void) {
    return (volatile z8_subject_policy_state_t *)(uintptr_t)Z8_SUBJ_POLICY_STATE_VA;
}
static inline volatile const z8_faceprio_state_t *pol_fp_state(void) {
    return (volatile const z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
}
static inline uint8_t pol_read_manual_active(void) {
    return *(const volatile uint8_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_SWITCH_ACTIVE;
}
static inline uint32_t pol_read_manual_override(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_MANUAL_OVERRIDE_STATE;
}
static inline uint32_t pol_read_switch_cmd(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_SWITCH_CMD;
}
static inline uint32_t pol_read_gyro_state(void) {
    return *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_CV_GYRO_STATE;
}
static inline void pol_read_frame_dims(int32_t *out_w, int32_t *out_h) {
    const volatile int16_t *r = (const volatile int16_t *)(uintptr_t)Z8_DRAM_SS_FRAME_RECT;
    int32_t rw = (int32_t)r[2];
    int32_t rh = (int32_t)r[3];
    if (rw > 0 && rh > 0) {
        *out_w = rw;
        *out_h = rh;
    } else {
        *out_w = 384;
        *out_h = 256;
    }
}
static inline volatile int32_t *pol_ss_selected_gid(void) {
    return (volatile int32_t *)(uintptr_t)Z8_DRAM_SS_SELECTED_GROUP_ID;
}
static inline volatile uint32_t *pol_ss_primary_cache_words(void) {
    return (volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PRIMARY_ENTRY_CACHE;
}
static inline volatile uint32_t *pol_ss_primary_cache_valid(void) {
    return (volatile uint32_t *)(uintptr_t)Z8_DRAM_SS_PRIMARY_CACHE_VALID;
}
static inline void pol_dmb_ish(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}
static inline void pol_dmb_ishst(void) {
    __asm__ volatile("dmb ishst" ::: "memory");
}
static inline volatile z8_l2_ring_trace_t *pol_l2t_state(void) {
    return (volatile z8_l2_ring_trace_t *)(uintptr_t)Z8_L2_TRACE_VA;
}
static inline int pol_read_core1_running(void) {
    return (*(const volatile uint32_t *)(uintptr_t)Z8_L2_DSP_CORE1_STATE_VA == 2u) ? 1 : 0;
}
static inline int pol_read_core2_running(void) {
    return (*(const volatile uint32_t *)(uintptr_t)Z8_L2_DSP_CORE2_STATE_VA == 2u) ? 1 : 0;
}
static inline uint64_t pol_now_us(void) {
    uint64_t t = 0ULL, f = 0ULL;
    __asm__ volatile("isb; mrs %0, cntvct_el0; mrs %1, cntfrq_el0"
                     : "=r"(t), "=r"(f) :: "memory");
    if (f == 0ULL) f = 24000000ULL;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}
static inline int pol_valid_dram_ptr(const void *p, uint64_t bytes) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (a == 0ULL || (a & 3ULL) != 0ULL) return 0;
    if (a >= 0x0A00000000ULL && a < 0x0B00000000ULL && bytes <= (0x0B00000000ULL - a)) return 1;
    if (a >= 0x0E00000000ULL && a < 0x0F00000000ULL && bytes <= (0x0F00000000ULL - a)) return 1;
    return 0;
}

#endif

/* ============================================================================
 * 2. Read-Only Lookup Tables (.rodata ONLY — 0 writable .data/.bss!)
 * ============================================================================ */

/* Map Nikon 14 categories (0..13) -> 4 super-families (People, Animal, Vehicle, Other) */
static const uint8_t k_cat_to_family[Z8_NUM_CATEGORIES] = {
    Z8_POL_FAM_PEOPLE,  /* 0: FaceInd      */
    Z8_POL_FAM_PEOPLE,  /* 1: BodyInd      */
    Z8_POL_FAM_PEOPLE,  /* 2: HeadInd      */
    Z8_POL_FAM_OTHER,   /* 3: Unknown      */
    Z8_POL_FAM_PEOPLE,  /* 4: LEyeInd      */
    Z8_POL_FAM_PEOPLE,  /* 5: REyeInd      */
    Z8_POL_FAM_ANIMAL,  /* 6: AnimalH      */
    Z8_POL_FAM_ANIMAL,  /* 7: AnimalE      */
    Z8_POL_FAM_VEHICLE, /* 8: VehicleMain  */
    Z8_POL_FAM_VEHICLE, /* 9: VehicleSub   */
    Z8_POL_FAM_ANIMAL,  /* 10: AnimalL     */
    Z8_POL_FAM_ANIMAL,  /* 11: AnimalR     */
    Z8_POL_FAM_VEHICLE, /* 12: PlaneCo     */
    Z8_POL_FAM_VEHICLE  /* 13: RiderHe     */
};

/* Part refinement tier (higher = finer AF target: Eye/Cockpit=3 > Face/AnimH/VehMain=2 > Head=1 > Body=0) */
static const uint8_t k_cat_to_tier[Z8_NUM_CATEGORIES] = {
    2u, /* 0: FaceInd      */
    0u, /* 1: BodyInd      */
    1u, /* 2: HeadInd      */
    0u, /* 3: Unknown      */
    3u, /* 4: LEyeInd      */
    3u, /* 5: REyeInd      */
    2u, /* 6: AnimalH      */
    0u, /* 7: AnimalE      */
    2u, /* 8: VehicleMain  */
    0u, /* 9: VehicleSub   */
    3u, /* 10: AnimalL     */
    3u, /* 11: AnimalR     */
    3u, /* 12: PlaneCo     */
    3u  /* 13: RiderHe     */
};

/* P3: Category family priority bonus table [profile 0..4][family 0..3] */
static const int16_t k_profile_fam_bonus[5][4] = {
    /* PEOPLE, ANIMAL, VEHICLE, OTHER */
    {   90,   60,   30,    0 }, /* 0: STOCK (mirrors 0x41100724 tie-break People>Animal>Veh) */
    {  150, 1450,  100,    0 }, /* 1: BIRD_ANIMAL_FIRST                                      */
    { 1450,  150,  100,    0 }, /* 2: PEOPLE_FIRST                                           */
    {  150,  100, 1450,    0 }, /* 3: VEHICLE_FIRST                                          */
    {    0,    0,    0,    0 }  /* 4: CLOSEST_LARGEST_FOREGROUND                             */
};

/* Representative body/head/face part priority order for extracting candidate geometry */
static const uint8_t k_geom_part_order[10] = {
    Z8_CAT_FACE_IND,
    Z8_CAT_ANIMAL_HEAD,
    Z8_CAT_VEHICLE_MAIN,
    Z8_CAT_HEAD_IND,
    Z8_CAT_PLANE_COCKPIT,
    Z8_CAT_RIDER_HELMET,
    Z8_CAT_ANIMAL_ENTIRE,
    Z8_CAT_BODY_IND,
    Z8_CAT_VEHICLE_SUB,
    Z8_CAT_UNKNOWN
};

/* Fine-to-coarse part order for P4 part availability check */
static const uint8_t k_part_pref_order[Z8_NUM_CATEGORIES] = {
    Z8_CAT_LEYE_IND,
    Z8_CAT_REYE_IND,
    Z8_CAT_ANIMAL_LEYE,
    Z8_CAT_ANIMAL_REYE,
    Z8_CAT_PLANE_COCKPIT,
    Z8_CAT_RIDER_HELMET,
    Z8_CAT_FACE_IND,
    Z8_CAT_ANIMAL_HEAD,
    Z8_CAT_VEHICLE_MAIN,
    Z8_CAT_HEAD_IND,
    Z8_CAT_ANIMAL_ENTIRE,
    Z8_CAT_BODY_IND,
    Z8_CAT_VEHICLE_SUB,
    Z8_CAT_UNKNOWN
};

/* ============================================================================
 * 3. Pure-Integer Utility Helpers (Zero FP, Zero Libc Calls)
 * ============================================================================ */

static inline int32_t pol_abs32(int32_t v) {
    return (v < 0) ? -v : v;
}

static inline int32_t pol_clamp32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Fast octagonal Euclidean distance approximation: max(|dx|,|dy|) + min(|dx|,|dy|)/2 */
static inline int32_t pol_oct_dist(int32_t dx, int32_t dy) {
    int32_t ax = pol_abs32(dx);
    int32_t ay = pol_abs32(dy);
    return (ax >= ay) ? (ax + (ay >> 1)) : (ay + (ax >> 1));
}

/* Bounded pure-integer floor(sqrt(x)) for x in [0 .. 65536] (<= 8 iterations) */
static uint32_t pol_isqrt32(uint32_t x) {
    if (x == 0u) return 0u;
    uint32_t r = 0u;
    uint32_t bit = 1u << 16; /* Sufficient for area_q12 <= 4096 (even up to 65535) */
    while (bit > x) {
        bit >>= 2;
    }
    while (bit != 0u) {
        uint32_t t = r + bit;
        if (x >= t) {
            x -= t;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

uint32_t z8_subject_policy_cat_to_family(int32_t cat) {
    if (cat < 0 || cat >= (int32_t)Z8_NUM_CATEGORIES) {
        return Z8_POL_FAM_OTHER;
    }
    return (uint32_t)k_cat_to_family[cat];
}

static inline uint32_t pol_cat_tier(int32_t cat) {
    if (cat < 0 || cat >= (int32_t)Z8_NUM_CATEGORIES) {
        return 0u;
    }
    return (uint32_t)k_cat_to_tier[cat];
}

/* Normalize both NeuPro-S (0..1000) and real Z8 IPU (4000..5500+) confidence scales to 0..1000 */
static int32_t pol_norm_conf(int32_t raw_conf) {
    if (raw_conf <= 0) {
        return 0;
    }
    if (raw_conf <= 1000) {
        return raw_conf;
    }
    int32_t extra = (raw_conf - 1000) >> 5;
    if (extra > 150) {
        extra = 150;
    }
    return 850 + extra;
}

/* Strict-aligned word-by-word copy of 0x5C B (23 u32 words) with zero SIMD/memcpy */
static void pol_copy_entry_words(volatile uint32_t *dst, const z8_selection_entry_t *src) {
    const uint32_t *s = (const uint32_t *)src;
    for (uint32_t i = 0u; i < (sizeof(z8_selection_entry_t) / 4u); ++i) {
        dst[i] = s[i];
    }
}

static void pol_reset_tracking_state(volatile z8_subject_policy_state_t *st) {
    st->active_gid          = -1;
    st->active_family       = Z8_POL_FAM_OTHER;
    st->active_seen_frames  = 0u;
    st->pending_gid         = -1;
    st->pending_streak      = 0u;
    st->coast_active        = 0u;
    st->coast_frames        = 0u;
    st->track_valid         = 0u;
    st->track_cx_q8         = 0;
    st->track_cy_q8         = 0;
    st->track_vx_q8         = 0;
    st->track_vy_q8         = 0;
    st->track_w_q12         = 0;
    st->track_h_q12         = 0;
    st->track_area_q12      = 0;
    st->track_last_dist_q12 = 0;
    st->part_active_cat     = Z8_CAT_NONE;
    st->part_pending_cat    = Z8_CAT_NONE;
    st->part_down_streak    = 0u;
    st->part_lat_streak     = 0u;
    st->pan_active          = 0u;
    st->pre_occl_count      = 0u;
    for (uint32_t i = 0u; i < Z8_POL_MAX_PRE_OCCL_GIDS; ++i) {
        st->pre_occl_gids[i] = -1;
    }
}

void z8_subject_policy_init_defaults(volatile z8_subject_policy_state_t *st) {
    if (!st) return;
    volatile uint32_t *w = (volatile uint32_t *)st;
    for (uint32_t i = 0u; i < (sizeof(z8_subject_policy_state_t) / 4u); ++i) {
        w[i] = 0u;
    }
    st->version               = Z8_SUBJ_POLICY_VERSION;
    st->enabled               = 0u; /* Opt-in default: 100% passthrough until SUBJPOL.CFG */
    st->profile               = Z8_POL_PROFILE_STOCK;
    st->feature_mask          = Z8_POL_FEAT_ALL;
    st->flags                 = Z8_POL_FLAG_DEFAULT_MASK;
    st->hyst_margin_pct       = Z8_POL_DEF_HYST_MARGIN_PCT;
    st->normal_confirm_frames = Z8_POL_DEF_NORMAL_CONFIRM;
    st->decoy_confirm_frames  = Z8_POL_DEF_DECOY_CONFIRM;
    st->pan_confirm_frames    = Z8_POL_DEF_PAN_CONFIRM;
    st->coast_max_frames      = Z8_POL_DEF_COAST_MAX_FRAMES;
    st->part_downgrade_frames = Z8_POL_DEF_PART_DOWN_FRAMES;
    st->pan_shift_thresh_q12  = Z8_POL_DEF_PAN_SHIFT_Q12;
    st->reacq_gate_base_q12   = Z8_POL_DEF_REACQ_BASE_Q12;
    st->reacq_gate_step_q12   = Z8_POL_DEF_REACQ_STEP_Q12;
    st->last_chosen_gid       = -1;
    st->last_orig_primary_gid = -1;
    for (uint32_t i = 0u; i < Z8_POL_MAX_MOTION_SAMPLES; ++i) {
        st->prev_samples[i].gid    = -1;
        st->prev_samples[i].cx_q12 = 0;
        st->prev_samples[i].cy_q12 = 0;
    }
    pol_reset_tracking_state(st);
    pol_dmb_ishst();
    st->magic = Z8_SUBJ_POLICY_MAGIC;
}

static void pol_lazy_init(volatile z8_subject_policy_state_t *st) {
    if (st->magic == Z8_SUBJ_POLICY_MAGIC && st->version == Z8_SUBJ_POLICY_VERSION) {
        return;
    }
    /* Preserve any pre-populated config fields written before first hook call */
    uint32_t prev_en   = st->enabled;
    uint32_t prev_prof = st->profile;
    uint32_t prev_feat = st->feature_mask;
    uint32_t prev_flg  = st->flags;
    z8_subject_policy_init_defaults(st);
    if (prev_en != 0u)   st->enabled      = prev_en;
    if (prev_prof != 0u) st->profile      = prev_prof;
    if (prev_feat != 0u) st->feature_mask = prev_feat;
    if (prev_flg != 0u)  st->flags        = prev_flg;
}

static int pol_nf_is_safe_bypass(volatile const z8_subject_policy_state_t *st) {
    if (st && (st->flags & Z8_POL_FLAG_STANDALONE_NO_NF) != 0u) {
        return 0;
    }
    volatile z8_nf_ctrl_view_t *ctrl = pol_nf_ctrl();
    if (!ctrl) return 0;
    if (ctrl->magic == Z8_NF_CTRL_MAGIC && ctrl->safe_bypass != 0u) {
        return 1;
    }
    return 0;
}

static int pol_nf_allowed(volatile const z8_subject_policy_state_t *st) {
    if ((st->flags & Z8_POL_FLAG_STANDALONE_NO_NF) != 0u) {
        return 1;
    }
    volatile z8_nf_ctrl_view_t *ctrl = pol_nf_ctrl();
    if (!ctrl) return 0;
    if (ctrl->magic != Z8_NF_CTRL_MAGIC) return 0;
    if (ctrl->safe_bypass != 0u) return 0;
    return ((ctrl->enabled_mask & Z8_NF_MOD_SUBJ_POLICY) != 0u) ? 1 : 0;
}

int32_t z8_subject_policy_check_invariants(const z8_selection_list_t *sl) {
    if (!sl) return -1;
    if (sl->count < 1 || sl->count > (int32_t)Z8_MAX_SELECTION_ENTRIES) {
        return -6;
    }
    int32_t n_pri = 0;
    int32_t n_sec = 0;
    for (int32_t i = 0; i < sl->count; ++i) {
        uint32_t r = sl->entries[i].selection_rank;
        if (r == Z8_RANK_PRIMARY) {
            if (n_pri >= 1) return -7;
            n_pri++;
        } else if (r == Z8_RANK_SECONDARY) {
            if (n_sec >= 2) return -8;
            n_sec++;
        }
    }
    return 0;
}

/* ============================================================================
 * 4. Candidate Extraction & SubjectDb Inspection (O(1) Bounded)
 * ============================================================================ */

typedef struct pol_cand {
    int32_t  sl_idx;         /* Index inside SelectionList->entries[]        */
    int32_t  gid;            /* SubjectGroup.group_id                        */
    uint32_t stock_rank;     /* Original SelectionEntry.selection_rank       */
    uint32_t family;         /* z8_policy_family_t (0..3)                    */
    int32_t  cx_q12;         /* Normalized center X [0..4096]                */
    int32_t  cy_q12;         /* Normalized center Y [0..4096]                */
    int32_t  w_q12;          /* Normalized width  [0..4096]                  */
    int32_t  h_q12;          /* Normalized height [0..4096]                  */
    int32_t  area_q12;       /* (w_q12 * h_q12) >> 12 [0..4096]              */
    int32_t  dist_q12;       /* Octagonal distance from center (2048, 2048)  */
    int32_t  conf_norm;      /* Normalized confidence [0..1000]              */
    uint32_t detect_streak;  /* Max consecutive detection streak             */
    uint8_t  all_expired;    /* 1 if group->all_parts_expired or no live pt  */
    uint8_t  any_stale;      /* 1 if representative part has stale_flag != 0 */
    uint8_t  suppress_eye;   /* 1 if Face/AnimalH has suppress_eye (+0x2CD)  */
    uint8_t  _pad;
    int32_t  score;          /* Composite integer policy score               */
    const z8_subject_group_t *grp; /* Pointer into SubjectDb (or NULL)       */
} pol_cand_t;

static const z8_subject_group_t *pol_find_group(const z8_subject_db_t *db, int32_t gid) {
    if (!db || gid < 0) return NULL;
    if (gid < (int32_t)Z8_MAX_GROUPS) {
        const z8_subject_group_t *g = &db->groups[(uint32_t)gid];
        if (g->state == Z8_SUBJ_STATE_ACTIVE && g->group_id == gid) {
            return g;
        }
    }
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) {
        const z8_subject_group_t *g = &db->groups[i];
        if (g->state == Z8_SUBJ_STATE_ACTIVE && g->group_id == gid) {
            return g;
        }
    }
    return NULL;
}

static const z8_subject_part_t *pol_get_part(
    const z8_subject_db_t *db,
    const z8_subject_group_t *grp,
    int32_t cat
) {
    if (!db || !grp || cat < 0 || cat >= (int32_t)Z8_NUM_CATEGORIES) {
        return NULL;
    }
    int8_t slot = grp->part_slot[cat];
    if (slot < 0 || slot >= (int8_t)Z8_MAX_PARTS_PER_CAT) {
        return NULL;
    }
    const z8_subject_part_t *p = &db->banks[cat].parts[(uint32_t)slot];
    if (p->state != Z8_SUBJ_STATE_ACTIVE) {
        return NULL;
    }
    return p;
}

static int pol_part_get_rect_safe(const z8_subject_part_t *p, z8_rect16_t *out) {
    if (!p || !out) return 0;
    z8_rect16_t r = z8_part_get_rect(p);
    if (r.w > 0 && r.h > 0) {
        *out = r;
        return 1;
    }
    /* Real Z8 Bird/Animal parts can report pos/size_src_mode pointing at a zero rect
     * while another of the 3 sources (det / trk / pred) holds valid live coordinates! */
    if (p->det_w > 0 && p->det_h > 0) {
        out->x = p->det_cx; out->y = p->det_cy; out->w = p->det_w; out->h = p->det_h;
        return 1;
    }
    if (p->trk_w > 0 && p->trk_h > 0) {
        out->x = p->trk_cx; out->y = p->trk_cy; out->w = p->trk_w; out->h = p->trk_h;
        return 1;
    }
    if (p->pred_w > 0 && p->pred_h > 0) {
        out->x = p->pred_cx; out->y = p->pred_cy; out->w = p->pred_w; out->h = p->pred_h;
        return 1;
    }
    return 0;
}

static int pol_part_has_valid_box(const z8_subject_part_t *p) {
    z8_rect16_t r;
    return pol_part_get_rect_safe(p, &r);
}

static int pol_is_eye_cat(int32_t cat) {
    return (cat == Z8_CAT_LEYE_IND || cat == Z8_CAT_REYE_IND ||
            cat == Z8_CAT_ANIMAL_LEYE || cat == Z8_CAT_ANIMAL_REYE) ? 1 : 0;
}

static void pol_extract_cand(
    const z8_subject_db_t *db,
    const z8_selection_entry_t *e,
    int32_t sl_idx,
    int32_t frame_w,
    int32_t frame_h,
    pol_cand_t *out
) {
    out->sl_idx        = sl_idx;
    out->gid           = e->group_id;
    out->stock_rank    = e->selection_rank;
    out->family        = z8_subject_policy_cat_to_family(e->input_cat);
    out->cx_q12        = 2048;
    out->cy_q12        = 2048;
    out->w_q12         = 0;
    out->h_q12         = 0;
    out->area_q12      = 0;
    out->dist_q12      = 0;
    out->conf_norm     = 500;
    out->detect_streak = 0u;
    out->all_expired   = 0u;
    out->any_stale     = 0u;
    out->suppress_eye  = 0u;
    out->_pad          = 0u;
    out->score         = 0;
    out->grp           = pol_find_group(db, e->group_id);

    int32_t cx = 0;
    int32_t cy = 0;
    int32_t rw = 0;
    int32_t rh = 0;
    int got_geom = 0;

    if (out->grp != NULL) {
        out->all_expired = out->grp->all_parts_expired ? 1u : 0u;

        /* Determine family & collect max confidence/streak across all linked parts */
        int32_t max_conf = 0;
        uint32_t max_streak = 0u;
        uint32_t live_parts = 0u;
        uint32_t fam_found = Z8_POL_FAM_OTHER;

        for (uint32_t k = 0u; k < 10u; ++k) {
            int32_t cat = (int32_t)k_geom_part_order[k];
            const z8_subject_part_t *p = pol_get_part(db, out->grp, cat);
            if (!p) continue;
            uint32_t f = z8_subject_policy_cat_to_family(cat);
            if (fam_found == Z8_POL_FAM_OTHER && f != Z8_POL_FAM_OTHER) {
                fam_found = f;
            }
            if ((cat == Z8_CAT_FACE_IND || cat == Z8_CAT_ANIMAL_HEAD) && p->suppress_eye != 0u) {
                out->suppress_eye = 1u;
            }
            if (p->expired_flag == 0u) {
                live_parts++;
                int32_t cn = pol_norm_conf(p->confidence_score);
                if (cn > max_conf) max_conf = cn;
                if ((uint32_t)p->detect_streak > max_streak) max_streak = (uint32_t)p->detect_streak;
            }
            if (!got_geom && p->expired_flag == 0u) {
                z8_rect16_t r;
                if (pol_part_get_rect_safe(p, &r)) {
                    cx = (int32_t)r.x;
                    cy = (int32_t)r.y;
                    rw = (int32_t)r.w;
                    rh = (int32_t)r.h;
                    out->any_stale = p->stale_flag ? 1u : 0u;
                    got_geom = 1;
                }
            }
        }
        if (!got_geom && e->selected_part_cat >= 0 && e->selected_part_cat < (int32_t)Z8_NUM_CATEGORIES) {
            const z8_subject_part_t *sp = pol_get_part(db, out->grp, e->selected_part_cat);
            z8_rect16_t r;
            if (sp && pol_part_get_rect_safe(sp, &r)) {
                cx = (int32_t)r.x;
                cy = (int32_t)r.y;
                rw = (int32_t)r.w;
                rh = (int32_t)r.h;
                out->any_stale = sp->stale_flag ? 1u : 0u;
                if (fam_found == Z8_POL_FAM_OTHER) {
                    uint32_t sf = z8_subject_policy_cat_to_family(e->selected_part_cat);
                    if (sf != Z8_POL_FAM_OTHER) fam_found = sf;
                }
                got_geom = 1;
            }
        }
        if (!got_geom) {
            /* Fallback to expired or eye/fine part geometry if primary geom parts were absent */
            for (uint32_t k = 0u; k < Z8_NUM_CATEGORIES; ++k) {
                int32_t cat = (int32_t)k_part_pref_order[k];
                const z8_subject_part_t *p = pol_get_part(db, out->grp, cat);
                if (!p) continue;
                z8_rect16_t r;
                if (pol_part_get_rect_safe(p, &r)) {
                    cx = (int32_t)r.x;
                    cy = (int32_t)r.y;
                    rw = (int32_t)r.w;
                    rh = (int32_t)r.h;
                    out->any_stale = p->stale_flag ? 1u : 0u;
                    if (fam_found == Z8_POL_FAM_OTHER) {
                        uint32_t pf = z8_subject_policy_cat_to_family(cat);
                        if (pf != Z8_POL_FAM_OTHER) fam_found = pf;
                    }
                    got_geom = 1;
                    break;
                }
            }
        }
        if (fam_found != Z8_POL_FAM_OTHER) {
            out->family = fam_found;
        }
        if (live_parts == 0u) {
            out->all_expired = 1u;
        }
        out->conf_norm     = max_conf;
        out->detect_streak = max_streak;
    }

    if (!got_geom && e->rect_w > 0 && e->rect_h > 0) {
        cx = (int32_t)e->rect_x + ((int32_t)e->rect_w / 2);
        cy = (int32_t)e->rect_y + ((int32_t)e->rect_h / 2);
        rw = (int32_t)e->rect_w;
        rh = (int32_t)e->rect_h;
        got_geom = 1;
    }

    if (got_geom) {
        out->cx_q12   = pol_clamp32((cx * 4096) / frame_w, 0, 4096);
        out->cy_q12   = pol_clamp32((cy * 4096) / frame_h, 0, 4096);
        out->w_q12    = pol_clamp32((rw * 4096) / frame_w, 0, 4096);
        out->h_q12    = pol_clamp32((rh * 4096) / frame_h, 0, 4096);
        out->area_q12 = (out->w_q12 * out->h_q12) >> 12;
        out->dist_q12 = pol_oct_dist(out->cx_q12 - 2048, out->cy_q12 - 2048);
    }
}

static int32_t pol_score_candidate(
    const pol_cand_t *c,
    uint32_t profile,
    int use_profile
) {
    uint32_t prof_idx = (use_profile && profile <= (uint32_t)Z8_POL_PROFILE_FOREGROUND)
                        ? profile : (uint32_t)Z8_POL_PROFILE_STOCK;
    uint32_t fam_idx  = (c->family < 4u) ? c->family : (uint32_t)Z8_POL_FAM_OTHER;

    int32_t score = (int32_t)k_profile_fam_bonus[prof_idx][fam_idx];

    /* Linear foreground size term (mirrors 0x411046A8 physical-size depth priority) */
    int32_t size_lin = (int32_t)pol_isqrt32((uint32_t)(c->area_q12 > 0 ? c->area_q12 : 0));
    int32_t size_mul = (prof_idx == (uint32_t)Z8_POL_PROFILE_FOREGROUND) ? 40 : 24;
    int32_t area_pts = size_lin * size_mul;
    if (area_pts > 1100) area_pts = 1100;
    score += area_pts;

    /* Center proximity term: up to +700 at frame center (2048, 2048) */
    int32_t center_pts = (c->dist_q12 < 2800) ? ((2800 - c->dist_q12) >> 2) : 0;
    score += center_pts;

    /* Bounded confidence contribution: 0..300 (prevents single-frame decoy spike hijacks) */
    score += (c->conf_norm * 3) / 10;

    /* Stability bonus mirroring stock 0x410F08E8 (streak >= 7) & 0x410F0904 (conf > 699) */
    if (c->detect_streak >= 7u && c->conf_norm > 699) {
        score += 120;
    } else if (c->detect_streak >= 3u) {
        score += 50;
    }

    if (c->any_stale != 0u) {
        score -= 300;
    }
    if (c->all_expired != 0u) {
        score -= 1500;
    }
    return score;
}

static int pol_is_pre_occl_decoy(volatile const z8_subject_policy_state_t *st, int32_t gid) {
    uint32_t n = st->pre_occl_count;
    if (n > Z8_POL_MAX_PRE_OCCL_GIDS) n = Z8_POL_MAX_PRE_OCCL_GIDS;
    for (uint32_t i = 0u; i < n; ++i) {
        if (st->pre_occl_gids[i] == gid) {
            return 1;
        }
    }
    return 0;
}

/* ============================================================================
 * 5. P4: Eye / Head / Face / Body Anti-Flicker Stabilization
 * ============================================================================ */

static int32_t pol_resolve_best_live_part_cat(
    const z8_subject_db_t *db,
    const z8_subject_group_t *grp,
    uint8_t suppress_eye
) {
    if (!db || !grp) return Z8_CAT_NONE;
    for (uint32_t i = 0u; i < Z8_NUM_CATEGORIES; ++i) {
        int32_t cat = (int32_t)k_part_pref_order[i];
        if (suppress_eye != 0u && pol_is_eye_cat(cat)) {
            continue;
        }
        const z8_subject_part_t *p = pol_get_part(db, grp, cat);
        if (!p || p->expired_flag != 0u || p->stale_flag != 0u) {
            continue;
        }
        if (!pol_part_has_valid_box(p)) {
            continue;
        }
        /* Eyes on real Z8 hardware can legitimately report confidence_score == 0 with streak > 0;
         * only filter non-eye parts or explicitly low non-zero confidence (< 350). */
        if (p->confidence_score > 0 && p->confidence_score < 350) {
            continue;
        }
        return cat;
    }
    return Z8_CAT_NONE;
}

static int pol_apply_part_stabilization(
    volatile z8_subject_policy_state_t *st,
    const z8_subject_db_t *db,
    const pol_cand_t *pri_cand,
    z8_selection_entry_t *entry,
    int primary_changed
) {
    int32_t stock_sel = entry->selected_part_cat;
    int32_t desired = (stock_sel >= 0 && stock_sel < (int32_t)Z8_NUM_CATEGORIES)
                      ? stock_sel
                      : pol_resolve_best_live_part_cat(db, pri_cand->grp, pri_cand->suppress_eye);

    if (primary_changed || st->part_active_cat < 0 || st->part_active_cat >= (int32_t)Z8_NUM_CATEGORIES) {
        st->part_active_cat  = desired;
        st->part_pending_cat = Z8_CAT_NONE;
        st->part_down_streak = 0u;
        st->part_lat_streak  = 0u;
        return 0;
    }

    if (desired < 0) {
        return 0;
    }

    int32_t cur_cat = st->part_active_cat;
    uint32_t cur_tier = pol_cat_tier(cur_cat);
    uint32_t des_tier = pol_cat_tier(desired);

    /* Case 1: Same part -> steady lock */
    if (desired == cur_cat) {
        st->part_pending_cat = Z8_CAT_NONE;
        st->part_down_streak = 0u;
        st->part_lat_streak  = 0u;
        return 0;
    }

    /* Case 2: Upward escalation (e.g., Body -> Head -> Face -> Eye) -> INSTANT (0 lag!) */
    if (des_tier > cur_tier) {
        st->part_active_cat  = desired;
        st->part_pending_cat = Z8_CAT_NONE;
        st->part_down_streak = 0u;
        st->part_lat_streak  = 0u;
        return 0;
    }

    /* Check if the previously locked finer part still has a live/valid box in SubjectDb */
    const z8_subject_part_t *prev_part = pol_get_part(db, pri_cand->grp, cur_cat);
    int prev_box_valid = (prev_part != NULL && pol_part_has_valid_box(prev_part));

    /* Case 3: Lateral switch within same tier (e.g., LEye <-> REye) -> 3-frame debounce */
    if (des_tier == cur_tier) {
        if (!prev_box_valid) {
            st->part_active_cat  = desired;
            st->part_pending_cat = Z8_CAT_NONE;
            st->part_lat_streak  = 0u;
            return 0;
        }
        if (st->part_pending_cat == desired) {
            st->part_lat_streak++;
        } else {
            st->part_pending_cat = desired;
            st->part_lat_streak  = 1u;
        }
        if (st->part_lat_streak >= 3u) {
            st->part_active_cat  = desired;
            st->part_pending_cat = Z8_CAT_NONE;
            st->part_lat_streak  = 0u;
            return 0;
        }
        entry->selected_part_cat = cur_cat;
        st->part_stabilizations++;
        return 1;
    }

    /* Case 4: Downward de-escalation (e.g., Eye -> Face -> Head -> Body)
     * Hold finer part for up to part_downgrade_frames during brief 1-3 frame low-light dips! */
    uint32_t hold_limit = st->part_downgrade_frames ? st->part_downgrade_frames : Z8_POL_DEF_PART_DOWN_FRAMES;
    st->part_down_streak++;

    if (prev_box_valid && st->part_down_streak < hold_limit) {
        entry->selected_part_cat = cur_cat;
        st->part_stabilizations++;
        return 1;
    }

    /* Sustained loss -> commit clean downgrade */
    st->part_active_cat  = desired;
    st->part_pending_cat = Z8_CAT_NONE;
    st->part_down_streak = 0u;
    st->part_lat_streak  = 0u;
    return 0;
}

/* ============================================================================
 * 5b. Stage 6c-1 Zero-Heap L2 Frame-by-Frame Ring Trace ('L2T1' @ 0x0A11725200)
 * ============================================================================ */

static inline uint8_t pol_l2t_sat_age(uint32_t cur_fid, uint32_t src_fid) {
    if (src_fid == 0u && cur_fid > 0u) {
        return 255u;
    }
    if (cur_fid < src_fid) {
        return 255u;
    }
    uint32_t d = cur_fid - src_fid;
    return (d > 255u) ? 255u : (uint8_t)d;
}

static void pol_l2t_pack_subj(
    volatile z8_l2_trace_subj_t *out,
    const z8_subject_db_t       *db,
    const z8_subject_group_t    *grp,
    const z8_selection_entry_t  *entry,
    int32_t                      gid,
    uint8_t                      stock_rank,
    int32_t                      sel_part_cat,
    uint32_t                     cur_fid
) {
    out->group_id     = gid;
    out->part_cat     = -1;
    out->sel_part_cat = (sel_part_cat >= -1 && sel_part_cat < (int32_t)Z8_NUM_CATEGORIES)
                        ? (int8_t)sel_part_cat : -1;
    out->stock_rank   = stock_rank;
    out->group_state  = grp ? (uint8_t)(grp->state & 0xFFu) : 0u;

    const z8_subject_part_t *p = NULL;
    int32_t chosen_cat = -1;

    if (db != NULL && grp != NULL) {
        uint16_t mask = 0u;
        for (uint32_t cat = 0u; cat < Z8_NUM_CATEGORIES; ++cat) {
            if (pol_get_part(db, grp, (int32_t)cat) != NULL) {
                mask |= (uint16_t)(1u << cat);
            }
        }
        out->part_mask = mask;

        if (sel_part_cat >= 0 && sel_part_cat < (int32_t)Z8_NUM_CATEGORIES) {
            p = pol_get_part(db, grp, sel_part_cat);
            if (p != NULL) chosen_cat = sel_part_cat;
        }
        if (p == NULL && grp->selected_part_cat >= 0 &&
            grp->selected_part_cat < (int32_t)Z8_NUM_CATEGORIES) {
            p = pol_get_part(db, grp, grp->selected_part_cat);
            if (p != NULL) chosen_cat = grp->selected_part_cat;
        }
        if (p == NULL) {
            for (uint32_t k = 0u; k < 10u; ++k) {
                int32_t cat = (int32_t)k_geom_part_order[k];
                const z8_subject_part_t *cand = pol_get_part(db, grp, cat);
                if (cand != NULL && cand->expired_flag == 0u) {
                    p = cand;
                    chosen_cat = cat;
                    break;
                }
            }
        }
        if (p == NULL) {
            for (uint32_t k = 0u; k < 10u; ++k) {
                int32_t cat = (int32_t)k_geom_part_order[k];
                const z8_subject_part_t *cand = pol_get_part(db, grp, cat);
                if (cand != NULL) {
                    p = cand;
                    chosen_cat = cat;
                    break;
                }
            }
        }
        if (p == NULL) {
            for (uint32_t k = 0u; k < Z8_NUM_CATEGORIES; ++k) {
                int32_t cat = (int32_t)k_part_pref_order[k];
                const z8_subject_part_t *cand = pol_get_part(db, grp, cat);
                if (cand != NULL) {
                    p = cand;
                    chosen_cat = cat;
                    break;
                }
            }
        }
    }

    if (p != NULL) {
        out->part_cat         = (int8_t)chosen_cat;
        out->confidence_score = (int16_t)pol_clamp32(p->confidence_score, -32768, 32767);
        out->pos_size_src     = (uint8_t)((p->pos_src_mode & 0x0Fu) |
                                          ((p->size_src_mode & 0x0Fu) << 4));
        out->detect_streak    = p->detect_streak;
        out->detect_state     = (uint8_t)(p->detect_state & 0xFFu);

        uint8_t fl = 0u;
        if (p->expired_flag != 0u)          fl |= Z8_L2T_SFLAG_EXPIRED;
        if (p->tracking_active != 0u)       fl |= Z8_L2T_SFLAG_TRACKING;
        if (p->hold_active != 0u)           fl |= Z8_L2T_SFLAG_HOLD;
        if (p->occluded_flag != 0u)         fl |= Z8_L2T_SFLAG_OCCLUDED;
        if (p->stale_flag != 0u)            fl |= Z8_L2T_SFLAG_STALE;
        if (p->suppress_eye != 0u)          fl |= Z8_L2T_SFLAG_SUPPRESS_EYE;
        if (grp && grp->all_parts_expired)  fl |= Z8_L2T_SFLAG_ALL_PARTS_EXP;
        if (p->trk_converged != 0u)         fl |= Z8_L2T_SFLAG_TRK_CONVERGED;
        out->flags          = fl;
        out->yaw            = p->yaw_or_angle_05f;
        out->pitch          = p->pitch_or_angle_060;
        out->miss_count_sat = (p->miss_count >= 255u) ? 255u : (uint8_t)p->miss_count;

        out->det_cx   = p->det_cx;
        out->det_cy   = p->det_cy;
        out->det_w    = p->det_w;
        out->det_h    = p->det_h;

        out->trk_cx   = p->trk_cx;
        out->trk_cy   = p->trk_cy;
        out->trk_w    = p->trk_w;
        out->trk_h    = p->trk_h;

        out->pred_cx  = p->pred_cx;
        out->pred_cy  = p->pred_cy;
        out->pred_w   = p->pred_w;
        out->pred_h   = p->pred_h;

        out->det_conf  = (uint16_t)p->det_conf;
        out->det_valid = p->det_valid;
        out->det_age   = pol_l2t_sat_age(cur_fid, p->det_frame_id);
        out->trk_age   = pol_l2t_sat_age(cur_fid, p->trk_frame_id);
        out->pred_age  = pol_l2t_sat_age(cur_fid, p->pred_frame_id);
        out->hit_count = p->hit_count;
        out->part_uid  = p->part_uid;
    } else if (entry != NULL) {
        out->part_cat = (entry->input_cat >= -1 && entry->input_cat < (int32_t)Z8_NUM_CATEGORIES)
                        ? (int8_t)entry->input_cat : -1;
        if (entry->rect_w > 0 && entry->rect_h > 0) {
            out->det_cx = (int16_t)(entry->rect_x + (entry->rect_w / 2));
            out->det_cy = (int16_t)(entry->rect_y + (entry->rect_h / 2));
            out->det_w  = entry->rect_w;
            out->det_h  = entry->rect_h;
        }
        out->det_age  = 255u;
        out->trk_age  = 255u;
        out->pred_age = 255u;
    }
}

static __attribute__((noinline)) int32_t pol_l2t_begin_frame(
    volatile z8_l2_ring_trace_t *tr,
    const z8_commit_ctx_t       *ctx
) {
    if (!tr || !ctx) {
        return -1;
    }
    const z8_subject_db_t *db = pol_valid_dram_ptr(ctx->db, sizeof(z8_subject_db_t))
                                ? ctx->db : NULL;
    const z8_selection_list_t *sl = pol_valid_dram_ptr(ctx->selection_list, sizeof(z8_selection_list_t))
                                    ? ctx->selection_list : NULL;

    uint32_t fid = ctx->frame_id;
    if (fid == 0u && db != NULL) {
        fid = db->frame_id;
    }

    uint32_t prev_cb = tr->hdr.total_callbacks;
    tr->hdr.total_callbacks = prev_cb + 1u;
    if (prev_cb > 0u && fid == tr->hdr.last_frame_id) {
        tr->hdr.dup_frame_skips++;
        return -1;
    }
    tr->hdr.last_frame_id = fid;

    int32_t sl_cnt = 0;
    if (sl != NULL) {
        sl_cnt = sl->count;
        if (sl_cnt < 0) sl_cnt = 0;
        if (sl_cnt > (int32_t)Z8_MAX_SELECTION_ENTRIES) sl_cnt = (int32_t)Z8_MAX_SELECTION_ENTRIES;
    }

    if (tr->hdr.state == (uint32_t)Z8_L2T_STATE_ARMED_WAIT) {
        int has_live = 0;
        if (sl != NULL) {
            for (int32_t i = 0; i < sl_cnt; ++i) {
                if (sl->entries[i].action_mode != 0u && sl->entries[i].group_id >= 0) {
                    has_live = 1;
                    break;
                }
            }
        }
        if (!has_live && db != NULL) {
            if (db->group_count > 0u) {
                has_live = 1;
            } else {
                for (uint32_t g = 0u; g < Z8_MAX_GROUPS; ++g) {
                    if (db->groups[g].state == Z8_SUBJ_STATE_ACTIVE && db->groups[g].group_id >= 0) {
                        has_live = 1;
                        break;
                    }
                }
            }
        }
        if (!has_live) {
            tr->hdr.wait_skips++;
            return -1;
        }
        tr->hdr.state = (uint32_t)Z8_L2T_STATE_RECORDING;
    }

    uint32_t stride = tr->hdr.stride;
    if (stride < 1u) stride = 1u;
    if (stride > 8u) stride = 8u;
    if (stride > 1u) {
        uint32_t rec_seen = tr->hdr.frames_written + tr->hdr.stride_skips;
        if ((rec_seen % stride) != 0u) {
            tr->hdr.stride_skips++;
            return -1;
        }
    }

    uint32_t cap = tr->hdr.max_frames;
    if (cap == 0u || cap > Z8_L2_TRACE_MAX_FRAMES) {
        cap = Z8_L2_TRACE_MAX_FRAMES;
    }
    if (tr->hdr.mode == (uint32_t)Z8_L2T_MODE_ONESHOT_FREEZE && tr->hdr.frames_written >= cap) {
        __atomic_store_n(&tr->hdr.state, (uint32_t)Z8_L2T_STATE_DONE, __ATOMIC_RELEASE);
        __atomic_store_n(&tr->hdr.armed, 0u, __ATOMIC_RELEASE);
        return -1;
    }

    uint32_t slot = tr->hdr.write_idx;
    if (slot >= cap) slot = 0u;

    volatile z8_l2_trace_frame_t *fr = &tr->frames[slot];
    volatile uint32_t *fw = (volatile uint32_t *)fr;
    for (uint32_t i = 0u; i < (sizeof(z8_l2_trace_frame_t) / 4u); ++i) {
        fw[i] = 0u;
    }

    uint64_t now_us = pol_now_us();
    if (tr->hdr.frames_written == 0u) {
        tr->hdr.start_ts_us    = now_us;
        tr->hdr.first_frame_id = fid;
    }
    tr->hdr.end_ts_us = now_us;
    uint64_t rel_us = (now_us >= tr->hdr.start_ts_us) ? (now_us - tr->hdr.start_ts_us) : 0ULL;

    int32_t fw_px = 384, fh_px = 256;
    pol_read_frame_dims(&fw_px, &fh_px);
    tr->hdr.cv_w = (int16_t)fw_px;
    tr->hdr.cv_h = (int16_t)fh_px;

    uint8_t  man_act = pol_read_manual_active();
    uint32_t man_ovr = pol_read_manual_override();
    uint32_t sw_cmd  = pol_read_switch_cmd();

    fr->frame_id      = fid;
    fr->ts_rel_us     = (rel_us > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)rel_us;
    fr->gyro_state    = pol_read_gyro_state();
    fr->manual_packed = ((sw_cmd & 0xFFu) << 16) | ((man_ovr & 0xFFu) << 8) | (uint32_t)man_act;
    if (db != NULL) {
        for (uint32_t d = 0u; d < 5u; ++d) {
            fr->detector_flags[d] = db->detector_flags[d];
        }
        fr->db_group_count = (db->group_count > 255u) ? 255u : (uint8_t)db->group_count;
    }
    fr->sl_count       = (uint8_t)sl_cnt;
    fr->stock_pri_gid  = -1;
    fr->final_pri_gid  = -1;
    fr->stock_pri_part = -1;
    fr->final_pri_part = -1;
    fr->cv_h_div2      = (uint8_t)((fh_px > 0 && (fh_px >> 1) <= 255) ? (fh_px >> 1) : 128);

    uint8_t pflags = 0u;
    if (pol_read_core1_running()) pflags |= Z8_L2T_PFLAG_CORE1_RUNNING;
    if (pol_read_core2_running()) pflags |= Z8_L2T_PFLAG_CORE2_RUNNING;
    fr->pol_flags = pflags;

    for (uint32_t k = 0u; k < Z8_L2_TRACE_MAX_SUBJ; ++k) {
        fr->subj[k].group_id     = -1;
        fr->subj[k].part_cat     = -1;
        fr->subj[k].sel_part_cat = -1;
    }

    int32_t seen_gids[Z8_L2_TRACE_MAX_SUBJ];
    uint32_t n_subj = 0u;

    /* Pass 1: Capture SelectionList subjects ordered PRIMARY(2) -> SECONDARY(1) -> CANDIDATE(0) */
    if (sl != NULL) {
        for (int32_t want_rank = (int32_t)Z8_RANK_PRIMARY; want_rank >= 0; --want_rank) {
            for (int32_t i = 0; i < sl_cnt; ++i) {
                const z8_selection_entry_t *e = &sl->entries[i];
                if (e->action_mode == 0u || e->group_id < 0) continue;
                if ((int32_t)e->selection_rank != want_rank) continue;

                if (want_rank == (int32_t)Z8_RANK_PRIMARY && fr->stock_pri_gid < 0) {
                    fr->stock_pri_gid  = (int16_t)e->group_id;
                    fr->stock_pri_part = (e->selected_part_cat >= -1 &&
                                          e->selected_part_cat < (int32_t)Z8_NUM_CATEGORIES)
                                         ? (int8_t)e->selected_part_cat : -1;
                }

                if (n_subj >= Z8_L2_TRACE_MAX_SUBJ) continue;
                int dup = 0;
                for (uint32_t s = 0u; s < n_subj; ++s) {
                    if (seen_gids[s] == e->group_id) {
                        dup = 1;
                        break;
                    }
                }
                if (dup) continue;

                seen_gids[n_subj] = e->group_id;
                const z8_subject_group_t *grp = pol_find_group(db, e->group_id);
                pol_l2t_pack_subj(
                    &fr->subj[n_subj], db, grp, e, e->group_id,
                    (uint8_t)e->selection_rank, e->selected_part_cat, fid
                );
                n_subj++;
            }
        }
    }

    /* Pass 2: Fallback scan of SubjectDb groups (captures occluded/coasting targets absent from SL) */
    if (db != NULL && n_subj < Z8_L2_TRACE_MAX_SUBJ) {
        for (uint32_t g = 0u; g < Z8_MAX_GROUPS && n_subj < Z8_L2_TRACE_MAX_SUBJ; ++g) {
            const z8_subject_group_t *grp = &db->groups[g];
            if (grp->state != Z8_SUBJ_STATE_ACTIVE || grp->group_id < 0) continue;
            int dup = 0;
            for (uint32_t s = 0u; s < n_subj; ++s) {
                if (seen_gids[s] == grp->group_id) {
                    dup = 1;
                    break;
                }
            }
            if (dup) continue;

            seen_gids[n_subj] = grp->group_id;
            pol_l2t_pack_subj(
                &fr->subj[n_subj], db, grp, NULL, grp->group_id,
                (uint8_t)(grp->selection_rank & 0xFFu), grp->selected_part_cat, fid
            );
            n_subj++;
        }
    }

    fr->subj_count = (uint8_t)n_subj;
    return (int32_t)slot;
}

static __attribute__((noinline)) void pol_l2t_end_frame(
    volatile z8_l2_ring_trace_t  *tr,
    const z8_commit_ctx_t        *ctx,
    int32_t                       slot,
    uint8_t                       pol_out_flags
) {
    if (!tr || slot < 0 || slot >= (int32_t)Z8_L2_TRACE_MAX_FRAMES) {
        return;
    }
    volatile z8_l2_trace_frame_t *fr = &tr->frames[(uint32_t)slot];

    int16_t f_gid  = -1;
    int8_t  f_part = -1;
    if (ctx != NULL && pol_valid_dram_ptr(ctx->selection_list, sizeof(z8_selection_list_t))) {
        const z8_selection_list_t *sl = ctx->selection_list;
        int32_t sl_cnt = sl->count;
        if (sl_cnt > (int32_t)Z8_MAX_SELECTION_ENTRIES) sl_cnt = (int32_t)Z8_MAX_SELECTION_ENTRIES;
        for (int32_t i = 0; i < sl_cnt; ++i) {
            const z8_selection_entry_t *e = &sl->entries[i];
            if (e->action_mode != 0u && e->group_id >= 0 && e->selection_rank == Z8_RANK_PRIMARY) {
                f_gid  = (int16_t)e->group_id;
                f_part = (e->selected_part_cat >= -1 &&
                          e->selected_part_cat < (int32_t)Z8_NUM_CATEGORIES)
                         ? (int8_t)e->selected_part_cat : -1;
                break;
            }
        }
    }

    fr->final_pri_gid  = f_gid;
    fr->final_pri_part = f_part;
    fr->pol_flags     |= pol_out_flags;

    uint32_t cap = tr->hdr.max_frames;
    if (cap == 0u || cap > Z8_L2_TRACE_MAX_FRAMES) {
        cap = Z8_L2_TRACE_MAX_FRAMES;
    }
    tr->hdr.last_written_slot = (uint32_t)slot;
    uint32_t next_idx = ((uint32_t)slot + 1u >= cap) ? 0u : ((uint32_t)slot + 1u);
    tr->hdr.write_idx = next_idx;
    uint32_t nw = tr->hdr.frames_written + 1u;
    tr->hdr.frames_written = nw;
    pol_dmb_ishst();

    if (tr->hdr.mode == (uint32_t)Z8_L2T_MODE_ONESHOT_FREEZE && nw >= cap) {
        __atomic_store_n(&tr->hdr.state, (uint32_t)Z8_L2T_STATE_DONE, __ATOMIC_RELEASE);
        __atomic_store_n(&tr->hdr.armed, 0u, __ATOMIC_RELEASE);
    }
}

/* ============================================================================
 * 6. Hook Site A1 (0x40FEAEC0) Pre-Commit Entrypoint
 * ============================================================================ */

static uint8_t pol_on_commit_core(
    volatile z8_subject_policy_state_t *st,
    z8_commit_ctx_t                    *ctx
) {
    /* 1. Safe-bypass & enable gate */
    if (!pol_nf_allowed(st) || st->enabled == 0u || st->feature_mask == 0u) {
        st->bypass_disabled++;
        return 0u;
    }
    if (!ctx || !ctx->selection_list) {
        st->bypass_empty++;
        return Z8_L2T_PFLAG_POL_ENABLED;
    }

    z8_selection_list_t *sl = ctx->selection_list;
    int32_t n_entries = sl->count;
    if (n_entries < 1 || n_entries > (int32_t)Z8_MAX_SELECTION_ENTRIES) {
        st->bypass_empty++;
        return Z8_L2T_PFLAG_POL_ENABLED;
    }

    /* 2. 100% Instant Manual L/R Multi-Selector Yield (never fights user!) */
    uint8_t  man_active = pol_read_manual_active();
    uint32_t man_ovr    = pol_read_manual_override();
    uint32_t sw_cmd     = pol_read_switch_cmd();
    st->last_manual_flags = (int32_t)(((sw_cmd & 0xFFu) << 16) |
                                      ((man_ovr & 0xFFu) << 8) |
                                      (uint32_t)man_active);

    if ((st->flags & Z8_POL_FLAG_RESPECT_MANUAL) != 0u) {
        /* Real Z8 idle wide-area can report sw_cmd == 1 (TOUCH_OR_AREA) with manual_active == 0;
         * only yield on manual_active != 0, manual_override == 2, or explicit L/R/direct cmds. */
        int explicit_sw = (sw_cmd == Z8_SW_CMD_SWITCH_LEFT  ||
                           sw_cmd == Z8_SW_CMD_SWITCH_RIGHT ||
                           sw_cmd == Z8_SW_CMD_DIRECT_GID   ||
                           sw_cmd == Z8_SW_CMD_TOGGLE_LR);
        if (man_active != 0u || man_ovr == 2u || explicit_sw) {
            pol_reset_tracking_state(st);
            st->last_frame_id = ctx->frame_id;
            st->bypass_manual++;
            return (uint8_t)(Z8_L2T_PFLAG_POL_ENABLED | Z8_L2T_PFLAG_MANUAL_BYPASS);
        }
    }

    /* 3. Face-Priority VIP Re-ID Coexistence (VIP always outranks generic policy) */
    if ((st->flags & Z8_POL_FLAG_RESPECT_VIP) != 0u) {
        volatile const z8_faceprio_state_t *fp = pol_fp_state();
        if (fp && fp->magic == Z8_FACEPRIO_STATE_MAGIC &&
            fp->mode == Z8_FP_MODE_REID && fp->hyst_active_gid >= 0) {
            int32_t vip_gid = fp->hyst_active_gid;
            for (int32_t i = 0; i < n_entries; ++i) {
                if (sl->entries[i].action_mode != 0u && sl->entries[i].group_id == vip_gid) {
                    st->active_gid   = vip_gid;
                    st->coast_active = 0u;
                    st->coast_frames = 0u;
                    st->last_frame_id = ctx->frame_id;
                    st->bypass_vip++;
                    return (uint8_t)(Z8_L2T_PFLAG_POL_ENABLED | Z8_L2T_PFLAG_VIP_BYPASS);
                }
            }
        }
    }

    /* 4. Frame delta & deduplicated candidate extraction */
    uint32_t dt_frames = 1u;
    if (st->last_frame_id != 0u && ctx->frame_id > st->last_frame_id) {
        uint32_t diff = ctx->frame_id - st->last_frame_id;
        dt_frames = (diff <= 4u) ? diff : 4u;
    }
    st->last_frame_id = ctx->frame_id;

    int32_t frame_w = 384;
    int32_t frame_h = 256;
    pol_read_frame_dims(&frame_w, &frame_h);

    pol_cand_t cands[Z8_MAX_SELECTION_ENTRIES];
    int32_t n_cands = 0;
    int32_t old_pri_sl = -1;
    int32_t sec_cnt = 0;
    int32_t stock_pri_ci = -1;

    for (int32_t i = 0; i < n_entries; ++i) {
        const z8_selection_entry_t *e = &sl->entries[i];
        if (e->selection_rank == Z8_RANK_PRIMARY) {
            old_pri_sl = i;
        } else if (e->selection_rank == Z8_RANK_SECONDARY) {
            sec_cnt++;
        }
        if (e->action_mode == 0u || e->group_id < 0) {
            continue;
        }
        /* Deduplicate duplicate group_id entries (prefer highest rank) */
        int32_t dup_ci = -1;
        for (int32_t k = 0; k < n_cands; ++k) {
            if (cands[k].gid == e->group_id) {
                dup_ci = k;
                break;
            }
        }
        if (dup_ci >= 0) {
            if (e->selection_rank > cands[dup_ci].stock_rank) {
                pol_extract_cand(ctx->db, e, i, frame_w, frame_h, &cands[dup_ci]);
                if (e->selection_rank == Z8_RANK_PRIMARY) {
                    stock_pri_ci = dup_ci;
                }
            }
            continue;
        }
        pol_extract_cand(ctx->db, e, i, frame_w, frame_h, &cands[n_cands]);
        if (e->selection_rank == Z8_RANK_PRIMARY) {
            stock_pri_ci = n_cands;
        }
        n_cands++;
    }

    st->last_orig_primary_gid = (old_pri_sl >= 0) ? sl->entries[old_pri_sl].group_id : -1;
    if (n_cands == 0) {
        st->bypass_empty++;
        return Z8_L2T_PFLAG_POL_ENABLED;
    }

    /* 5. Camera Pan Detection (Real-Z8 Silicon Polarity: 3=STATIC, 2=SLOW, 1=PAN, 0=OFF)
     *    - gyro == 1 (PAN):  fast/whip pan -> pan_detected = 1 immediately
     *    - gyro == 2 (SLOW): slow pan -> pan_detected = 1 iff coherent scene centroid shift >= thresh
     *    - gyro == 3 (STATIC) or gyro == 0 (OFF): NEVER triggers gyro_pan! */
    uint32_t gyro = pol_read_gyro_state();
    int32_t pan_thresh = (int32_t)(st->pan_shift_thresh_q12 ? st->pan_shift_thresh_q12 : Z8_POL_DEF_PAN_SHIFT_Q12);
    int pan_detected = (gyro == Z8_GYRO_STATE_PAN) ? 1 : 0;

    if (!pan_detected && gyro == Z8_GYRO_STATE_SLOW && st->prev_sample_count > 0u) {
        int32_t sum_dx = 0;
        int32_t sum_dy = 0;
        int32_t sum_abs = 0;
        int32_t matched = 0;
        uint32_t n_prev = st->prev_sample_count;
        if (n_prev > Z8_POL_MAX_MOTION_SAMPLES) n_prev = Z8_POL_MAX_MOTION_SAMPLES;

        for (uint32_t p = 0u; p < n_prev; ++p) {
            int32_t pgid = st->prev_samples[p].gid;
            if (pgid < 0) continue;
            for (int32_t k = 0; k < n_cands; ++k) {
                if (cands[k].gid == pgid && cands[k].all_expired == 0u) {
                    int32_t dx = cands[k].cx_q12 - (int32_t)st->prev_samples[p].cx_q12;
                    int32_t dy = cands[k].cy_q12 - (int32_t)st->prev_samples[p].cy_q12;
                    sum_dx  += dx;
                    sum_dy  += dy;
                    sum_abs += pol_abs32(dx) + pol_abs32(dy);
                    matched++;
                    break;
                }
            }
        }
        if (matched >= 2) {
            int32_t net_shift = pol_abs32(sum_dx) + pol_abs32(sum_dy);
            /* Coherent pan: net displacement >= 75% of sum of individual displacements AND >= thresh */
            if (net_shift * 4 >= sum_abs * 3 && net_shift >= matched * pan_thresh) {
                pan_detected = 1;
            }
        } else if (matched == 1 && (pol_abs32(sum_dx) + pol_abs32(sum_dy)) >= (pan_thresh * 2)) {
            pan_detected = 1;
        }
    }
    st->pan_active = (uint32_t)pan_detected;

    /* Record up to 4 live samples for next frame's pan estimator */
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

    /* 6. Score all candidates (P3 profile weights + foreground geometry + confidence) */
    uint32_t feat        = st->feature_mask;
    int      use_p1      = ((feat & Z8_POL_FEAT_STICKY) != 0u);
    int      use_p2      = ((feat & Z8_POL_FEAT_COAST_REACQ) != 0u);
    int      use_p3      = ((feat & Z8_POL_FEAT_CAT_PROFILE) != 0u);
    int      use_p4      = ((feat & Z8_POL_FEAT_PART_STAB) != 0u);
    uint32_t active_prof = use_p3 ? st->profile : (uint32_t)Z8_POL_PROFILE_STOCK;

    int32_t best_ci = -1;
    int32_t active_ci = -1;
    for (int32_t k = 0; k < n_cands; ++k) {
        cands[k].score = pol_score_candidate(&cands[k], active_prof, use_p3);
        if (cands[k].gid == st->active_gid) {
            active_ci = k;
        }
        if (cands[k].all_expired == 0u) {
            if (best_ci < 0 || cands[k].score > cands[best_ci].score) {
                best_ci = k;
            }
        }
    }

    /* 7. Core Selection Decision: P2 (Coast/Re-Acq) -> P1 (Sticky/Pan) -> P3 (Profile) */
    int32_t prev_active_gid = st->active_gid;
    int32_t chosen_ci = -1;
    int suppress_primary = 0;

    int active_is_live = (active_ci >= 0 && cands[active_ci].all_expired == 0u);

    if (st->active_gid >= 0 && !active_is_live && use_p2 &&
        st->track_valid != 0u && st->active_seen_frames >= 3u) {
        /* ---------- P2: Occlusion Coast & Cross-group_id Re-Acquisition ---------- */
        st->coast_active = 1u;
        st->coast_frames += dt_frames;

        /* Constant-velocity trajectory prediction with gentle damping (*15/16) */
        for (uint32_t step = 0u; step < dt_frames; ++step) {
            st->track_cx_q8 = pol_clamp32(st->track_cx_q8 + st->track_vx_q8, 0, 4096 << 8);
            st->track_cy_q8 = pol_clamp32(st->track_cy_q8 + st->track_vy_q8, 0, 4096 << 8);
            st->track_vx_q8 = (st->track_vx_q8 * 15) / 16;
            st->track_vy_q8 = (st->track_vy_q8 * 15) / 16;
        }

        int32_t pred_cx = st->track_cx_q8 >> 8;
        int32_t pred_cy = st->track_cy_q8 >> 8;
        int32_t gate = (int32_t)(st->reacq_gate_base_q12 ? st->reacq_gate_base_q12 : Z8_POL_DEF_REACQ_BASE_Q12)
                     + (int32_t)st->coast_frames * (int32_t)(st->reacq_gate_step_q12 ? st->reacq_gate_step_q12 : Z8_POL_DEF_REACQ_STEP_Q12);
        if (gate > 1600) gate = 1600;

        /* Scan for re-appearing target (same OR brand-new group_id!) */
        int32_t reacq_ci = -1;
        int32_t reacq_best_dist = gate + 1;
        for (int32_t k = 0; k < n_cands; ++k) {
            if (cands[k].all_expired != 0u) continue;
            if (st->active_family != (uint32_t)Z8_POL_FAM_OTHER &&
                cands[k].family != st->active_family) {
                continue;
            }
            /* Reject pre-existing background decoys that were already visible before occlusion */
            if (cands[k].gid != st->active_gid && pol_is_pre_occl_decoy(st, cands[k].gid)) {
                continue;
            }
            /* Compatible size ratio (~0.33x .. 3.0x of pre-occlusion area) */
            if (st->track_area_q12 > 0) {
                if (cands[k].area_q12 * 3 < st->track_area_q12 ||
                    cands[k].area_q12 > st->track_area_q12 * 3 + 24) {
                    continue;
                }
            }
            int32_t d_pred = pol_oct_dist(cands[k].cx_q12 - pred_cx, cands[k].cy_q12 - pred_cy);
            if (d_pred <= gate && d_pred < reacq_best_dist) {
                reacq_best_dist = d_pred;
                reacq_ci = k;
            }
        }

        uint32_t coast_max = st->coast_max_frames ? st->coast_max_frames : Z8_POL_DEF_COAST_MAX_FRAMES;
        if (reacq_ci >= 0) {
            /* Instant cross-group_id re-acquisition! */
            chosen_ci        = reacq_ci;
            st->active_gid   = cands[reacq_ci].gid;
            st->coast_active = 0u;
            st->coast_frames = 0u;
            st->pending_gid  = -1;
            st->pending_streak = 0u;
            st->coast_reacqs++;
        } else if (st->coast_frames <= coast_max && !pan_detected) {
            /* Hold focus plane during brief occlusion instead of jumping to background decoys */
            st->coast_holds++;
            if (active_ci >= 0) {
                chosen_ci = active_ci; /* Keep ghost/coasting slot as PRIMARY */
            } else {
                suppress_primary = 1;
                if (stock_pri_ci >= 0) {
                    st->decoy_blocks++;
                }
            }
        } else {
            /* Coast window expired or intentional pan -> release cleanly */
            pol_reset_tracking_state(st);
            chosen_ci = (active_prof == (uint32_t)Z8_POL_PROFILE_STOCK && stock_pri_ci >= 0 &&
                         cands[stock_pri_ci].all_expired == 0u)
                        ? stock_pri_ci : best_ci;
            if (chosen_ci >= 0) {
                st->active_gid = cands[chosen_ci].gid;
            }
        }
    } else if (active_is_live) {
        /* ---------- Active Primary Present: P1 Sticky + Pan-Aware Hysteresis ---------- */
        st->coast_active = 0u;
        st->coast_frames = 0u;

        if (!use_p1) {
            if (use_p3 && active_prof != (uint32_t)Z8_POL_PROFILE_STOCK && best_ci >= 0) {
                chosen_ci = best_ci;
                if (stock_pri_ci >= 0 && chosen_ci != stock_pri_ci) {
                    st->profile_overrides++;
                }
            } else {
                chosen_ci = (stock_pri_ci >= 0) ? stock_pri_ci : active_ci;
            }
            if (chosen_ci >= 0) {
                st->active_gid = cands[chosen_ci].gid;
            }
        } else if (best_ci < 0 || best_ci == active_ci) {
            chosen_ci          = active_ci;
            st->pending_gid    = -1;
            st->pending_streak = 0u;
            if (stock_pri_ci >= 0 && stock_pri_ci != active_ci) {
                st->sticky_holds++;
            }
        } else {
            const pol_cand_t *cur = &cands[active_ci];
            const pol_cand_t *chl = &cands[best_ci];

            /* Check intentional pan / reframe:
             * (a) gyro / coherent scene shift, OR
             * (b) old primary exited central zone (>22%) while comparable foreground entered center (<16%) */
            int primary_exited = (cur->dist_q12 > 900 && chl->dist_q12 < 650 &&
                                  chl->area_q12 * 2 >= cur->area_q12);
            int reframe_intent = (pan_detected || primary_exited) ? 1 : 0;

            /* P3 preferred-category upgrade (e.g. Bird appears while People was locked in Bird-First mode) */
            int prof_upgrade = 0;
            if (use_p3 && active_prof != (uint32_t)Z8_POL_PROFILE_STOCK &&
                active_prof != (uint32_t)Z8_POL_PROFILE_FOREGROUND) {
                if ((int32_t)k_profile_fam_bonus[active_prof][chl->family] >
                    (int32_t)k_profile_fam_bonus[active_prof][cur->family] + 500) {
                    prof_upgrade = 1;
                }
            }

            /* Classify background decoy: noticeably smaller or farther from center without pan */
            int is_bg_decoy = (!reframe_intent && !prof_upgrade) &&
                              ((chl->area_q12 * 4 < cur->area_q12 * 3) ||
                               (chl->dist_q12 > cur->dist_q12 + 200));

            uint32_t base_margin = st->hyst_margin_pct ? st->hyst_margin_pct : Z8_POL_DEF_HYST_MARGIN_PCT;
            uint32_t req_margin  = base_margin;
            uint32_t req_confirm = st->normal_confirm_frames ? st->normal_confirm_frames : Z8_POL_DEF_NORMAL_CONFIRM;

            if (reframe_intent) {
                req_margin  = 4u;
                req_confirm = st->pan_confirm_frames ? st->pan_confirm_frames : Z8_POL_DEF_PAN_CONFIRM;
            } else if (prof_upgrade) {
                req_margin  = 0u;
                req_confirm = st->pan_confirm_frames ? st->pan_confirm_frames : Z8_POL_DEF_PAN_CONFIRM;
            } else if (is_bg_decoy) {
                req_margin  = base_margin + 20u;
                req_confirm = st->decoy_confirm_frames ? st->decoy_confirm_frames : Z8_POL_DEF_DECOY_CONFIRM;
            }

            /* Pure-integer hysteresis comparison: chl->score >= cur->score * (100 + req_margin) / 100 */
            int32_t cur_thresh = (cur->score > 0)
                                 ? ((cur->score * (int32_t)(100u + req_margin)) / 100)
                                 : 0;
            int beats = (chl->score >= cur_thresh) ? 1 : 0;
            /* During explicit camera pan where challenger is centered and primary drifted off-center,
             * allow fast reframe as soon as challenger is closer to center and comparable in size. */
            if (!beats && pan_detected && chl->dist_q12 + 150 < cur->dist_q12 &&
                chl->area_q12 * 2 >= cur->area_q12) {
                beats = 1;
            }

            if (beats) {
                if (st->pending_gid == chl->gid) {
                    st->pending_streak += dt_frames;
                } else {
                    st->pending_gid    = chl->gid;
                    st->pending_streak = dt_frames;
                }
                if (st->pending_streak >= req_confirm) {
                    chosen_ci              = best_ci;
                    st->active_gid         = chl->gid;
                    st->pending_gid        = -1;
                    st->pending_streak     = 0u;
                    st->active_seen_frames = 0u;
                    st->track_valid        = 0u;
                    if (reframe_intent) st->pan_switches++;
                    if (prof_upgrade)   st->profile_overrides++;
                } else {
                    chosen_ci = active_ci;
                    if (stock_pri_ci >= 0 && stock_pri_ci != active_ci) st->sticky_holds++;
                    if (is_bg_decoy) st->decoy_blocks++;
                }
            } else {
                st->pending_gid    = -1;
                st->pending_streak = 0u;
                chosen_ci          = active_ci;
                if (stock_pri_ci >= 0 && stock_pri_ci != active_ci) st->sticky_holds++;
                if (is_bg_decoy) st->decoy_blocks++;
            }
        }
    } else {
        /* ---------- Cold Acquisition (no prior active track) ---------- */
        st->coast_active = 0u;
        st->coast_frames = 0u;
        if (use_p3 && active_prof != (uint32_t)Z8_POL_PROFILE_STOCK && best_ci >= 0) {
            chosen_ci = best_ci;
            if (stock_pri_ci >= 0 && chosen_ci != stock_pri_ci) {
                st->profile_overrides++;
            }
        } else if (stock_pri_ci >= 0 && cands[stock_pri_ci].all_expired == 0u) {
            chosen_ci = stock_pri_ci;
        } else {
            chosen_ci = best_ci;
        }
        if (chosen_ci >= 0) {
            st->active_gid         = cands[chosen_ci].gid;
            st->active_seen_frames = 0u;
            st->track_valid        = 0u;
        }
    }

    /* 8. Update P2 Constant-Velocity Motion Track & Pre-Occlusion Background Decoy Snapshot */
    if (!suppress_primary && chosen_ci >= 0 && cands[chosen_ci].all_expired == 0u) {
        const pol_cand_t *ch = &cands[chosen_ci];
        int32_t cur_cx_q8 = ch->cx_q12 << 8;
        int32_t cur_cy_q8 = ch->cy_q12 << 8;
        if (st->track_valid != 0u && ch->gid == prev_active_gid) {
            int32_t raw_vx = (cur_cx_q8 - st->track_cx_q8) / (int32_t)dt_frames;
            int32_t raw_vy = (cur_cy_q8 - st->track_cy_q8) / (int32_t)dt_frames;
            raw_vx = pol_clamp32(raw_vx, -(256 << 8), 256 << 8);
            raw_vy = pol_clamp32(raw_vy, -(256 << 8), 256 << 8);
            st->track_vx_q8 = (st->track_vx_q8 + raw_vx) / 2;
            st->track_vy_q8 = (st->track_vy_q8 + raw_vy) / 2;
        } else {
            st->track_vx_q8 = 0;
            st->track_vy_q8 = 0;
            st->track_valid = 1u;
        }
        st->track_cx_q8         = cur_cx_q8;
        st->track_cy_q8         = cur_cy_q8;
        st->track_w_q12         = ch->w_q12;
        st->track_h_q12         = ch->h_q12;
        st->track_area_q12      = ch->area_q12;
        st->track_last_dist_q12 = ch->dist_q12;
        st->active_family       = ch->family;
        if (st->active_seen_frames < 1000000u) {
            st->active_seen_frames += dt_frames;
        }

        /* Snapshot other simultaneous live subjects as known pre-occlusion decoys */
        uint32_t bg_n = 0u;
        for (int32_t k = 0; k < n_cands && bg_n < Z8_POL_MAX_PRE_OCCL_GIDS; ++k) {
            if (k != chosen_ci && cands[k].all_expired == 0u && cands[k].gid != ch->gid) {
                st->pre_occl_gids[bg_n++] = cands[k].gid;
            }
        }
        st->pre_occl_count = bg_n;
    }

    /* 9. Apply Rank & Part Mutations Strictly Preserving 0x40FF8174 Hard Invariants */
    int mutated = 0;
    int32_t final_pri_sl = old_pri_sl;

    if (suppress_primary) {
        /* Suppress background jump during active occlusion coast: 0 PRIMARY entries is valid in 0x40FF8174 */
        if (old_pri_sl >= 0) {
            if (sec_cnt < 2) {
                sl->entries[old_pri_sl].selection_rank = Z8_RANK_SECONDARY;
            } else {
                sl->entries[old_pri_sl].selection_rank = Z8_RANK_CANDIDATE;
                st->invariant_demotes++;
            }
            sl->entries[old_pri_sl].priority_flag = 0u;
            mutated = 1;
        }
        final_pri_sl        = -1;
        st->last_chosen_gid = -1;
        if ((st->flags & Z8_POL_FLAG_SYNC_SS_CACHE) != 0u) {
            volatile uint32_t *ss_valid = pol_ss_primary_cache_valid();
            if (ss_valid) *ss_valid = 0u;
        }
    } else if (chosen_ci >= 0) {
        int32_t target_sl = cands[chosen_ci].sl_idx;
        int32_t target_gid = cands[chosen_ci].gid;
        st->last_chosen_gid = target_gid;

        if (target_sl != old_pri_sl) {
            uint32_t prev_target_rank = sl->entries[target_sl].selection_rank;
            if (old_pri_sl >= 0) {
                if (prev_target_rank == Z8_RANK_SECONDARY || sec_cnt < 2) {
                    sl->entries[old_pri_sl].selection_rank = Z8_RANK_SECONDARY;
                } else {
                    sl->entries[old_pri_sl].selection_rank = Z8_RANK_CANDIDATE;
                    st->invariant_demotes++;
                }
                sl->entries[old_pri_sl].priority_flag = 0u;
            }
            sl->entries[target_sl].selection_rank    = Z8_RANK_PRIMARY;
            sl->entries[target_sl].priority_flag     = 1u;
            sl->entries[target_sl].selected_part_cat = Z8_CAT_NONE;
            st->promotions++;
            mutated = 1;
        }
        final_pri_sl = target_sl;

        /* 10. P4: Eye / Head / Face / Body Anti-Flicker Stabilization on final PRIMARY */
        if (use_p4 && final_pri_sl >= 0) {
            int pri_changed = (target_gid != prev_active_gid) ? 1 : 0;
            if (pol_apply_part_stabilization(st, ctx->db, &cands[chosen_ci],
                                             &sl->entries[final_pri_sl], pri_changed)) {
                mutated = 1;
            }
        }

        /* 11. Mirror updated primary into SubjectSelectService cache */
        if (mutated && (st->flags & Z8_POL_FLAG_SYNC_SS_CACHE) != 0u) {
            volatile int32_t  *ss_gid   = pol_ss_selected_gid();
            volatile uint32_t *ss_cache = pol_ss_primary_cache_words();
            volatile uint32_t *ss_valid = pol_ss_primary_cache_valid();
            if (ss_gid)   *ss_gid = target_gid;
            if (ss_cache) pol_copy_entry_words(ss_cache, &sl->entries[final_pri_sl]);
            if (ss_valid) *ss_valid = 1u;
        }
    }

    if (mutated) {
        pol_dmb_ish();
    }

    uint8_t out_flags = Z8_L2T_PFLAG_POL_ENABLED;
    if (mutated)                out_flags |= Z8_L2T_PFLAG_POL_MUTATED;
    if (st->coast_active != 0u) out_flags |= Z8_L2T_PFLAG_POL_COAST_ACTIVE;
    if (st->pan_active != 0u)   out_flags |= Z8_L2T_PFLAG_POL_PAN_ACTIVE;
    return out_flags;
}

void z8_subject_policy_on_commit(z8_commit_ctx_t *ctx) {
    volatile z8_subject_policy_state_t *st = pol_state();
    if (!st) return;

    pol_lazy_init(st);
    st->hook_calls++;

    /* Stage 6c-1 opt-in L2 Ring Trace pre-policy capture (disarmed fast-path: 1 load + branch) */
    volatile z8_l2_ring_trace_t *tr = pol_l2t_state();
    int32_t l2t_slot = -1;
    if (tr && tr->hdr.magic == Z8_L2_TRACE_MAGIC &&
        __atomic_load_n(&tr->hdr.armed, __ATOMIC_ACQUIRE) != 0u) {
        if (!pol_nf_is_safe_bypass(st)) {
            l2t_slot = pol_l2t_begin_frame(tr, ctx);
        }
    }

    uint8_t pol_out_flags = pol_on_commit_core(st, ctx);

    if (l2t_slot >= 0) {
        pol_l2t_end_frame(tr, ctx, l2t_slot, pol_out_flags);
    }
}
