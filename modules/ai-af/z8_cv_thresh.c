/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / Zero-Fenestra Pure EL1)
 * ARM CV Consumer Per-Mode Threshold Table & SubjectDb Admission Hook ('CVT1').
 *
 * Hooks the two exact admission convergence sites in 0x40FEEDF4:
 *   - Stage 1 (0x40FF033C): pre-filter across 0x44005A88, 0x440070DC/71CC, and dynamic eye [bucket+0x144]
 *   - Stage 2 (0x40FF1194): new-track SubjectDb admission across 0x440062D0, 0x440064B0, 0x44006690
 *
 * Bare-metal build contract:
 *   - 0 writable .data/.bss globals in ROM
 *   - 0 FP / 0 SIMD / 0 Q-spills (-mgeneral-regs-only -mstrict-align -Oz)
 *   - 0 ARMv8.2+ / 0 LL/SC (acquire/release loads & stores only; single CV thread counters)
 *   - 100% opt-in: SAFE.FLAG or enabled==0 preserves stock thresholds bit-for-bit
 */
#include "z8_cv_thresh_abi.h"
#include "z8_nf_shared.h"
#include "z8_nf_ptp.h"

/* ============================================================================
 * 1. Platform Bindings & Stock Mapping Tables (RO const, 0 writable ROM data)
 * ============================================================================ */

/* Exact mirror of ROM 0x44005F38 (part_type 0..14 -> group 0..4) */
static const uint8_t k_part_to_grp[15] = {
    0u, 0u, 0u, 0u, 4u, 4u, 2u, 2u, 3u, 3u, 2u, 2u, 3u, 3u, 2u
};

/* Exact mirror of ROM 0x440059F8 (cat_grp 0..2 x sub_cls 0..11 -> tracked_cat_id) */
static const int8_t k_cat_map[3][12] = {
    { 0, 0, 0, -1, -1, -1, -1, -1, -1, -1, -1, -1 },
    { 1, 1, 1,  1,  1,  1,  2,  2,  2,  2,  3,  2 },
    { 4, 5, 6,  7, -1,  6,  7,  7, -1, -1, -1, -1 }
};

#ifdef Z8_CV_THRESH_HOST_TEST
static Z8CvThreshState *g_cvt_host_state = NULL;
static uint8_t          g_cvt_host_176ad = 0u;
static uint8_t          g_cvt_host_176ae = 0u;

void z8_cv_thresh_host_set_state(Z8CvThreshState *st) {
    g_cvt_host_state = st;
}

void z8_cv_thresh_host_set_cv_flags(uint8_t state_176ad, uint8_t birds_afon_176ae) {
    g_cvt_host_176ad = state_176ad;
    g_cvt_host_176ae = birds_afon_176ae;
}

volatile Z8CvThreshState *z8_cv_thresh_state(void) {
    return g_cvt_host_state;
}

static inline uint8_t cvt_read_176ad(uint64_t cv_state_va) {
    (void)cv_state_va;
    return g_cvt_host_176ad;
}

static inline uint8_t cvt_read_birds_afon(uint64_t cv_state_va) {
    (void)cv_state_va;
    return g_cvt_host_176ae;
}

static inline int cvt_safe_bypass_active(void) {
    return 0;
}

/* Host fallback for Birds AF-ON force/disable stock-row swap (exact values from 0x44005A88/5B78/70DC/71CC) */
static inline int32_t cvt_stock_birds_row_val(uint32_t is_track, uint32_t row_0_or_1, uint32_t idx, int32_t fallback) {
    (void)is_track;
    if (idx == 30u || idx == 34u) return row_0_or_1 ? 600 : 800;
    if (idx == 35u)               return row_0_or_1 ? 400 : 800;
    return fallback;
}
#else /* Bare-metal Nikon Z8 C3.11 EL1 */

volatile Z8CvThreshState *z8_cv_thresh_state(void) {
    return (volatile Z8CvThreshState *)(uintptr_t)Z8_CVT_STATE_VA;
}

static inline int cvt_valid_ram(uint64_t va, uint64_t sz) {
    if (va >= UINT64_C(0x0A00000000) && va <= UINT64_C(0x0A40000000) - sz) return 1;
    if (va >= UINT64_C(0x0E00000000) && va <= UINT64_C(0x0E40000000) - sz) return 1;
    return 0;
}

static inline uint64_t cvt_load_cv_state_va(uint64_t hint_va) {
    if (hint_va != 0ULL && cvt_valid_ram(hint_va, 0x17700ULL)) return hint_va;
    uint64_t p = *(const volatile uint64_t *)(uintptr_t)Z8_CVT_CV_STATE_PTR_VA;
    return cvt_valid_ram(p, 0x17700ULL) ? p : 0ULL;
}

static inline uint8_t cvt_read_176ad(uint64_t cv_state_va) {
    uint64_t p = cvt_load_cv_state_va(cv_state_va);
    if (!p) return 0u;
    return *(const volatile uint8_t *)(uintptr_t)(p + Z8_CVT_CV_STATE_OFF_176AD);
}

static inline uint8_t cvt_read_birds_afon(uint64_t cv_state_va) {
    uint64_t p = cvt_load_cv_state_va(cv_state_va);
    if (!p) return 0u;
    return *(const volatile uint8_t *)(uintptr_t)(p + Z8_CVT_CV_STATE_OFF_BIRDS_AFON);
}

static inline int cvt_safe_bypass_active(void) {
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC) return 0;
    return __atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE) != 0u;
}

static inline int32_t cvt_stock_birds_row_val(uint32_t is_track, uint32_t row_0_or_1, uint32_t idx, int32_t fallback) {
    if (idx >= Z8_CVT_TBL_COLS) return fallback;
    uint64_t base;
    if (is_track) {
        base = row_0_or_1 ? Z8_CVT_ROM_TBL_S1_TRACK_R1_VA : Z8_CVT_ROM_TBL_S1_TRACK_R0_VA;
    } else {
        base = Z8_CVT_ROM_TBL_S1_START_VA + (uint64_t)(row_0_or_1 ? 1u : 0u) * Z8_CVT_TBL_ROW_STRIDE;
    }
    return *(const int32_t *)(uintptr_t)(base + (uint64_t)idx * 4ULL);
}
#endif

/* ============================================================================
 * 2. Initialization, Dormant Reset & Stock Quiesce
 * ============================================================================ */

static void cvt_clear_defaults(volatile Z8CvThreshState *st) {
    volatile uint32_t *w = (volatile uint32_t *)st;
    for (uint32_t i = 0u; i < sizeof(Z8CvThreshState) / 4u; ++i) {
        w[i] = 0u;
    }
    for (uint32_t i = 0u; i < Z8_CVT_NAMED_COUNT; ++i) {
        st->named[i] = -1;
    }
    st->version = Z8_CVT_VERSION;
    st->flags   = Z8_CVT_FLAG_DEFAULT;
    __atomic_store_n(&st->magic, Z8_CVT_MAGIC, __ATOMIC_RELEASE);
}

volatile Z8CvThreshState *z8_cv_thresh_ensure_init(void) {
    volatile Z8CvThreshState *st = z8_cv_thresh_state();
    if (!st) return (volatile Z8CvThreshState *)0;
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_CVT_MAGIC) {
        cvt_clear_defaults(st);
    }
    return st;
}

void z8_cv_thresh_reset_dormant(void) {
    volatile Z8CvThreshState *st = z8_cv_thresh_state();
    if (!st) return;
    __atomic_store_n(&st->enabled, 0u, __ATOMIC_RELEASE);
    volatile uint32_t *w = (volatile uint32_t *)st;
    for (uint32_t i = 0u; i < sizeof(Z8CvThreshState) / 4u; ++i) {
        w[i] = 0u;
    }
}

void z8_cv_thresh_quiesce_stock(void) {
    volatile Z8CvThreshState *st = z8_cv_thresh_state();
    if (!st) return;
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z8_CVT_MAGIC) {
        __atomic_store_n(&st->enabled, 0u, __ATOMIC_RELEASE);
    }
}

/* ============================================================================
 * 3. Shared Threshold Resolver (Rules -> Named Quick-Tune -> AF-ON Override -> Stock)
 * ============================================================================ */

static inline int32_t cvt_clamp_th(int32_t v) {
    if (v < Z8_CVT_THRESH_MIN) return Z8_CVT_THRESH_MIN;
    if (v > Z8_CVT_THRESH_MAX) return Z8_CVT_THRESH_MAX;
    return v;
}

static inline int32_t cvt_named_for_stage(int16_t raw_val, uint32_t is_s2) {
    int32_t v = (int32_t)raw_val;
    if (is_s2) {
        /* Stage 2 tests `score > w21` (strict >): convert min-score T -> T - 1 so score >= T passes! */
        return (v <= 0) ? -1 : (v - 1);
    }
    return v;
}

static int cvt_resolve_named(const volatile Z8CvThreshState *st,
                             uint32_t is_s2,
                             uint32_t subj_mode,
                             uint32_t part_type,
                             uint32_t idx,
                             uint32_t is_track,
                             uint32_t is_dyn_eye,
                             uint32_t eff_afon,
                             int32_t *out_th) {
    uint32_t nmask = __atomic_load_n(&st->named_active_mask, __ATOMIC_ACQUIRE);
    if (nmask == 0u) return 0;

    int slot = -1;
    if (idx == 0u) {
        slot = (int)Z8_CVT_N_PEOPLE_TORSO;
    } else if (idx == 1u || idx == 2u) {
        slot = (int)Z8_CVT_N_PEOPLE_HEAD_FACE;
    } else if (part_type == 4u || part_type == 5u || idx == 48u || idx == 49u) {
        slot = (int)Z8_CVT_N_PEOPLE_EYE;
    } else if (idx == 24u || idx == 25u) {
        if (is_track) {
            slot = (int)Z8_CVT_N_ANIMAL_TRACK;
        } else if (subj_mode == Z8_CVT_SUBJ_AUTO) {
            slot = (int)Z8_CVT_N_ANIMAL_AUTO_START;
        } else {
            slot = (int)Z8_CVT_N_ANIMAL_START;
        }
    } else if (idx >= 26u && idx <= 29u) {
        slot = (int)Z8_CVT_N_ANIMAL_EYE;
    } else if (idx == 32u || idx == 33u) {
        slot = (int)Z8_CVT_N_BIRD_EYE;
    } else if (idx >= 30u && idx <= 35u) {
        if (subj_mode == Z8_CVT_SUBJ_AUTO && !is_track) {
            slot = (int)Z8_CVT_N_AUTO_BIRD_START;
        } else if (idx == 31u) {
            slot = (int)Z8_CVT_N_BIRD_HEAD;
        } else if (idx == 35u) {
            if (eff_afon && (nmask & (1u << Z8_CVT_N_BIRD_WHOLE_AFON))) {
                slot = (int)Z8_CVT_N_BIRD_WHOLE_AFON;
            } else if (is_track && !eff_afon && (nmask & (1u << Z8_CVT_N_BIRD_TRACK))) {
                slot = (int)Z8_CVT_N_BIRD_TRACK;
            } else {
                slot = (int)Z8_CVT_N_BIRD_WHOLE_START;
            }
        } else { /* idx 30 or 34: Bird body */
            if (eff_afon && (nmask & (1u << Z8_CVT_N_BIRD_BODY_AFON))) {
                slot = (int)Z8_CVT_N_BIRD_BODY_AFON;
            } else if (is_track && !eff_afon && (nmask & (1u << Z8_CVT_N_BIRD_TRACK))) {
                slot = (int)Z8_CVT_N_BIRD_TRACK;
            } else {
                slot = (int)Z8_CVT_N_BIRD_BODY_START;
            }
        }
    } else if (idx >= 36u && idx <= 43u) {
        if (subj_mode == Z8_CVT_SUBJ_AIRPLANES) {
            if (is_track) {
                slot = (int)Z8_CVT_N_PLANE_TRACK;
            } else if (idx >= 41u) {
                slot = (int)Z8_CVT_N_PLANE_NOSE_START;
            } else {
                slot = (int)Z8_CVT_N_PLANE_BODY_START;
            }
        } else if (subj_mode == Z8_CVT_SUBJ_AUTO && !is_track) {
            slot = (int)Z8_CVT_N_AUTO_VEH_START;
        } else {
            slot = is_track ? (int)Z8_CVT_N_VEH_TRACK : (int)Z8_CVT_N_VEH_START;
        }
    }
    (void)is_dyn_eye;

    if (slot < 0 || (uint32_t)slot >= Z8_CVT_NAMED_COUNT) return 0;
    if ((nmask & (1u << (uint32_t)slot)) == 0u) return 0;
    int16_t val = st->named[slot];
    if (val < 0) return 0;
    *out_th = cvt_named_for_stage(val, is_s2);
    return 1;
}

static int cvt_resolve_rules(volatile Z8CvThreshState *st,
                             uint32_t stage_bit,
                             uint32_t tbl_id,
                             uint32_t row,
                             uint32_t subj_mode,
                             uint32_t part_type,
                             uint32_t idx,
                             uint32_t raw_afon,
                             uint32_t is_track,
                             int32_t stock_th,
                             int32_t *out_th) {
    uint32_t rmask = __atomic_load_n(&st->active_rules_mask, __ATOMIC_ACQUIRE);
    while (rmask != 0u) {
        uint32_t r = (uint32_t)__builtin_ctz(rmask);
        rmask &= (rmask - 1u);
        volatile z8_cvt_rule_t *rl = &st->rules[r];
        if ((rl->stage_mask & stage_bit) == 0u) continue;
        if (rl->tbl_id != Z8_CVT_TBL_ANY && rl->tbl_id != tbl_id) continue;
        if (rl->row_match != Z8_CVT_WILD_U8 && rl->row_match != row) continue;
        if (rl->subj_mode_match != Z8_CVT_WILD_U8 && rl->subj_mode_match != subj_mode) continue;
        if (rl->part_match != Z8_CVT_WILD_U8 && rl->part_match != part_type) continue;
        if (rl->idx_match != Z8_CVT_WILD_U8 && rl->idx_match != idx) continue;
        if (rl->afon_match != Z8_CVT_WILD_U8 && rl->afon_match != raw_afon) continue;
        if (rl->track_match != Z8_CVT_WILD_U8 && rl->track_match != is_track) continue;

        int32_t v = (rl->thresh_abs >= 0) ? (int32_t)rl->thresh_abs
                                          : cvt_clamp_th(stock_th + (int32_t)rl->thresh_bias);
        rl->hit_count += 1u;
        *out_th = v;
        return 1;
    }
    return 0;
}

/* ============================================================================
 * 4. Stage 1 Hook C Entry (called from 0x40FF033C via z8_cv_thresh_s1_trampoline)
 * ============================================================================ */

int32_t z8_cv_thresh_eval_s1(int32_t stock_th,
                             uint32_t packed_meta,
                             uint32_t packed_track,
                             const void *det_subcls_ptr,
                             uint64_t cv_state_va,
                             int32_t score) {
    volatile Z8CvThreshState *st = z8_cv_thresh_state();
    if (!st) return stock_th;

    uint32_t flags = __atomic_load_n(&st->flags, __ATOMIC_ACQUIRE);
    if ((flags & Z8_CVT_FLAG_STANDALONE_NO_NF) == 0u && cvt_safe_bypass_active()) {
        return stock_th;
    }
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_CVT_MAGIC) {
        cvt_clear_defaults(st);
        flags = st->flags;
    }

    uint32_t part_type  =  packed_meta         & 0xFFu;
    uint32_t mode_row   = (packed_meta >> 8u)  & 0xFFu;
    uint32_t subj_mode  = (packed_meta >> 16u) & 0xFFu;
    uint32_t is_dyn_bit = (packed_meta >> 24u) & 1u;

    uint32_t sub_cls = 0u;
    if (det_subcls_ptr != (const void *)0) {
        sub_cls = *(const uint32_t *)det_subcls_ptr;
    }
    uint32_t grp = (part_type < 15u) ? (uint32_t)k_part_to_grp[part_type] : 0u;
    uint32_t idx = (sub_cls < 12u) ? (grp * 12u + sub_cls) : 59u;

    /* Reconstruct exact Stage-1 branch (Branch A = Tracking, Branch B = Start, Branch C = Dyn-Eye) */
    uint32_t has_tracked =  packed_track         & 1u;
    int32_t  cat_grp     = (int32_t)(int8_t)((packed_track >> 8u) & 0xFFu);
    int32_t  tracked_cat = (int32_t)(int8_t)((packed_track >> 16u) & 0xFFu);
    uint32_t is_track    = 0u;
    if (has_tracked && cat_grp >= 0 && cat_grp < 3 && sub_cls < 12u) {
        if ((int32_t)k_cat_map[cat_grp][sub_cls] == tracked_cat) {
            is_track = 1u;
        }
    }
    uint32_t is_dyn_eye = (!is_track && is_dyn_bit) ? 1u : 0u;
    uint32_t raw_afon   = cvt_read_birds_afon(cv_state_va) ? 1u : 0u;
    uint32_t raw_176ad  = cvt_read_176ad(cv_state_va) ? 1u : 0u;
    uint32_t tbl_id     = is_track ? Z8_CVT_TBL_S1_TRACK
                                   : (is_dyn_eye ? Z8_CVT_TBL_S1_DYN_EYE : Z8_CVT_TBL_S1_START);
    uint32_t eff_row    = is_track
                              ? ((mode_row == 1u && raw_afon) ? 1u : 0u)
                              : ((mode_row == 1u) ? (raw_afon ? 1u : 0u) : mode_row);

    /* Compute effective Birds AF-ON flag after optional FORCE/DISABLE override */
    uint32_t eff_afon = raw_afon;
    if (subj_mode == Z8_CVT_SUBJ_BIRDS) {
        if (flags & Z8_CVT_FLAG_DISABLE_BIRDS_AFON)     eff_afon = 0u;
        else if (flags & Z8_CVT_FLAG_FORCE_BIRDS_AFON)  eff_afon = 1u;
    }

    int32_t cand_th = stock_th;
    uint32_t en = __atomic_load_n(&st->enabled, __ATOMIC_ACQUIRE);
    if (en != 0u) {
        int32_t ovr = stock_th;
        if (cvt_resolve_rules(st, Z8_CVT_STAGE_S1, tbl_id, eff_row, subj_mode, part_type, idx,
                              raw_afon, is_track, stock_th, &ovr)) {
            cand_th = ovr;
        } else if (cvt_resolve_named(st, 0u, subj_mode, part_type, idx, is_track, is_dyn_eye,
                                     eff_afon, &ovr)) {
            cand_th = ovr;
        } else if (subj_mode == Z8_CVT_SUBJ_BIRDS && !is_dyn_eye && eff_afon != raw_afon) {
            cand_th = cvt_stock_birds_row_val(is_track, eff_afon, idx, stock_th);
        }
    }

    int32_t ret_th = (en != 0u && (flags & Z8_CVT_FLAG_SHADOW_ONLY) == 0u) ? cand_th : stock_th;

    /* Update single-writer CV-thread telemetry */
    st->s1_calls += 1u;
    if (subj_mode < 8u) st->mode_s1_calls[subj_mode] += 1u;
    if (raw_afon) st->birds_afon_frames += 1u;
    if (cand_th != stock_th) st->s1_overrides += 1u;

    int stock_pass = (score >= stock_th) ? 1 : 0;
    int cand_pass  = (score >= cand_th)  ? 1 : 0;
    int eff_pass   = (score >= ret_th)   ? 1 : 0;
    if (eff_pass) st->s1_admits += 1u;
    else          st->s1_rejects += 1u;
    if (!stock_pass && cand_pass) st->s1_delta_admits += 1u;
    if (stock_pass && !cand_pass) st->s1_delta_rejects += 1u;

    st->last_subj_mode   = (uint8_t)subj_mode;
    st->last_mode_row    = (uint8_t)mode_row;
    st->last_birds_afon  = (uint8_t)raw_afon;
    st->last_state_176ad = (uint8_t)raw_176ad;
    st->last_s1_tbl      = (uint8_t)tbl_id;
    st->last_s1_part     = (uint8_t)part_type;
    st->last_s1_subcls   = (uint8_t)sub_cls;
    st->last_s1_idx      = (uint8_t)idx;
    st->last_s1_stock_th = (int16_t)((stock_th > 32767) ? 32767 : stock_th);
    st->last_s1_eff_th   = (int16_t)((ret_th > 32767) ? 32767 : ret_th);
    st->last_s1_score    = (int16_t)((score > 32767) ? 32767 : score);
    st->last_s1_is_track = (uint8_t)is_track;
    st->last_s1_row      = (uint8_t)eff_row;

    return ret_th;
}

/* ============================================================================
 * 5. Stage 2 Hook C Entry (called from 0x40FF1194 via z8_cv_thresh_s2_trampoline)
 * ============================================================================ */

static void cvt_decode_s2_rom_va(uint64_t rom_va, uint32_t *tbl_out, uint32_t *row_out, uint32_t *idx_out) {
    uint64_t base = 0ULL;
    uint32_t tbl  = 0u;
    if (rom_va >= Z8_CVT_ROM_TBL_S2_176AD_VA &&
        rom_va < Z8_CVT_ROM_TBL_S2_176AD_VA + 2ULL * Z8_CVT_TBL_ROW_STRIDE) {
        base = Z8_CVT_ROM_TBL_S2_176AD_VA;
        tbl  = Z8_CVT_TBL_S2_176AD;
    } else if (rom_va >= Z8_CVT_ROM_TBL_S2_MATCH_VA &&
               rom_va < Z8_CVT_ROM_TBL_S2_MATCH_VA + 2ULL * Z8_CVT_TBL_ROW_STRIDE) {
        base = Z8_CVT_ROM_TBL_S2_MATCH_VA;
        tbl  = Z8_CVT_TBL_S2_MATCH;
    } else if (rom_va >= Z8_CVT_ROM_TBL_S2_FRESH_VA &&
               rom_va < Z8_CVT_ROM_TBL_S2_FRESH_VA + 5ULL * Z8_CVT_TBL_ROW_STRIDE) {
        base = Z8_CVT_ROM_TBL_S2_FRESH_VA;
        tbl  = Z8_CVT_TBL_S2_FRESH;
    }
    *tbl_out = tbl;
    if (tbl != 0u) {
        uint32_t rel = (uint32_t)(rom_va - base);
        *row_out = rel / Z8_CVT_TBL_ROW_STRIDE;
        *idx_out = (rel % Z8_CVT_TBL_ROW_STRIDE) >> 2u;
    } else {
        *row_out = 0u;
        *idx_out = 59u;
    }
}

int32_t z8_cv_thresh_eval_s2(int32_t stock_th,
                             uint64_t rom_entry_va,
                             uint32_t part_type,
                             const void *det,
                             const void *ctx_arg) {
    volatile Z8CvThreshState *st = z8_cv_thresh_state();
    if (!st) return stock_th;

    uint32_t flags = __atomic_load_n(&st->flags, __ATOMIC_ACQUIRE);
    if ((flags & Z8_CVT_FLAG_STANDALONE_NO_NF) == 0u && cvt_safe_bypass_active()) {
        return stock_th;
    }
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) != Z8_CVT_MAGIC) {
        cvt_clear_defaults(st);
        flags = st->flags;
    }

    uint32_t tbl_id = 0u, row = 0u, idx = 59u;
    cvt_decode_s2_rom_va(rom_entry_va, &tbl_id, &row, &idx);

    int32_t  score   = 0;
    uint32_t sub_cls = 0u;
    if (det != (const void *)0) {
        const uint8_t *dp = (const uint8_t *)det;
        score   = *(const int32_t *)(dp + 0x14u);
        sub_cls = *(const uint32_t *)(dp + 0x1Cu);
    }
    if (tbl_id == 0u) {
        uint32_t grp = (part_type < 15u) ? (uint32_t)k_part_to_grp[part_type] : 0u;
        idx = (sub_cls < 12u) ? (grp * 12u + sub_cls) : 59u;
    }

    uint32_t subj_mode = 0u;
    if (ctx_arg != (const void *)0) {
        subj_mode = *(const uint32_t *)((const uint8_t *)ctx_arg + 0xD8u);
    }
    uint32_t raw_afon = cvt_read_birds_afon(0ULL) ? 1u : 0u;
    uint32_t is_track = (tbl_id == Z8_CVT_TBL_S2_176AD || tbl_id == Z8_CVT_TBL_S2_MATCH) ? 1u : 0u;
    uint32_t eff_afon = raw_afon;
    if (subj_mode == Z8_CVT_SUBJ_BIRDS) {
        if (flags & Z8_CVT_FLAG_DISABLE_BIRDS_AFON)     eff_afon = 0u;
        else if (flags & Z8_CVT_FLAG_FORCE_BIRDS_AFON)  eff_afon = 1u;
    }

    int32_t cand_th = stock_th;
    uint32_t en = __atomic_load_n(&st->enabled, __ATOMIC_ACQUIRE);
    if (en != 0u) {
        int32_t ovr = stock_th;
        if (cvt_resolve_rules(st, Z8_CVT_STAGE_S2, tbl_id, row, subj_mode, part_type, idx,
                              raw_afon, is_track, stock_th, &ovr)) {
            cand_th = ovr;
        } else if ((flags & Z8_CVT_FLAG_APPLY_NAMED_TO_S2) != 0u &&
                   cvt_resolve_named(st, 1u, subj_mode, part_type, idx, is_track, 0u,
                                     eff_afon, &ovr)) {
            cand_th = ovr;
        } else if (subj_mode == Z8_CVT_SUBJ_BIRDS &&
                   eff_afon != raw_afon &&
                   (idx == 30u || idx == 34u || idx == 35u)) {
            /* Symmetric Stage-2 Birds AF-ON Row-0 (800) <-> Row-1 (700/700/400) override across 62D0/64B0/6690 */
            cand_th = eff_afon ? ((idx == 35u) ? 400 : 700) : 800;
        }
    }

    int32_t ret_th = (en != 0u && (flags & Z8_CVT_FLAG_SHADOW_ONLY) == 0u) ? cand_th : stock_th;

    st->s2_calls += 1u;
    if (cand_th != stock_th) st->s2_overrides += 1u;

    /* Stage 2 uses strict `score > threshold` (0x40FF11C0: cmp w8, w21; b.le reject) */
    int stock_pass = (score > stock_th) ? 1 : 0;
    int cand_pass  = (score > cand_th)  ? 1 : 0;
    int eff_pass   = (score > ret_th)   ? 1 : 0;
    if (eff_pass) {
        st->s2_admits += 1u;
        if (subj_mode < 8u) st->mode_s2_admits[subj_mode] += 1u;
    } else {
        st->s2_rejects += 1u;
    }
    if (!stock_pass && cand_pass) st->s2_delta_admits += 1u;
    if (stock_pass && !cand_pass) st->s2_delta_rejects += 1u;

    st->last_subj_mode   = (uint8_t)subj_mode;
    st->last_birds_afon  = (uint8_t)raw_afon;
    st->last_s2_tbl      = (uint8_t)tbl_id;
    st->last_s2_part     = (uint8_t)part_type;
    st->last_s2_subcls   = (uint8_t)sub_cls;
    st->last_s2_idx      = (uint8_t)idx;
    st->last_s2_stock_th = (int16_t)((stock_th > 32767) ? 32767 : stock_th);
    st->last_s2_eff_th   = (int16_t)((ret_th > 32767) ? 32767 : ret_th);
    st->last_s2_score    = (int16_t)((score > 32767) ? 32767 : score);
    st->last_s2_row      = (uint8_t)row;

    return ret_th;
}

/* ============================================================================
 * 6. USB HIL Subop 13 (Z8_HIL_SUB_CV_THRESH) Live Control & Telemetry Handler
 *    Placed in .enroll_ux.r111 (2.8 KiB headroom) so .ai_ext & .hil_ctrl stay lean!
 * ============================================================================ */

static inline uint32_t cvt_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}
static inline int16_t cvt_rds16(const uint8_t *p) {
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}
static inline void cvt_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}
static inline void cvt_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);         p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu); p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

#ifndef Z8_CV_THRESH_HOST_TEST
__attribute__((section(".enroll_ux.r111")))
#endif
static void cvt_fill_status_resp(const volatile Z8CvThreshState *st, uint8_t out[96]) {
    cvt_wr32(out + 0u,  st->magic);
    cvt_wr32(out + 4u,  st->enabled);
    cvt_wr32(out + 8u,  st->flags);
    cvt_wr32(out + 12u, st->generation);
    cvt_wr32(out + 16u, st->s1_calls);
    cvt_wr32(out + 20u, st->s1_overrides);
    cvt_wr32(out + 24u, st->s1_admits);
    cvt_wr32(out + 28u, st->s1_rejects);
    cvt_wr32(out + 32u, st->s1_delta_admits);
    cvt_wr32(out + 36u, st->s1_delta_rejects);
    cvt_wr32(out + 40u, st->s2_calls);
    cvt_wr32(out + 44u, st->s2_overrides);
    cvt_wr32(out + 48u, st->s2_admits);
    cvt_wr32(out + 52u, st->s2_rejects);
    cvt_wr32(out + 56u, st->s2_delta_admits);
    cvt_wr32(out + 60u, st->s2_delta_rejects);
    cvt_wr32(out + 64u, st->active_rules_mask);
    cvt_wr32(out + 68u, st->named_active_mask);
    out[72] = st->last_subj_mode;
    out[73] = st->last_mode_row;
    out[74] = st->last_birds_afon;
    out[75] = st->last_state_176ad;
    out[76] = st->last_s1_tbl;
    out[77] = st->last_s1_part;
    out[78] = st->last_s1_subcls;
    out[79] = st->last_s1_idx;
    cvt_wr16(out + 80u, (uint16_t)st->last_s1_stock_th);
    cvt_wr16(out + 82u, (uint16_t)st->last_s1_eff_th);
    cvt_wr16(out + 84u, (uint16_t)st->last_s1_score);
    out[86] = st->last_s2_tbl;
    out[87] = st->last_s2_idx;
    cvt_wr16(out + 88u, (uint16_t)st->last_s2_stock_th);
    cvt_wr16(out + 90u, (uint16_t)st->last_s2_eff_th);
    cvt_wr32(out + 92u, st->birds_afon_frames);
}

#ifndef Z8_CV_THRESH_HOST_TEST
__attribute__((section(".enroll_ux.r111")))
#endif
uint32_t z8_cv_thresh_ptp_handle(const uint8_t *pay, uint32_t plen, uint8_t *out, uint32_t *count) {
    if (!pay || !out || !count || plen < 4u || *count < 96u) {
        if (count) *count = 0u;
        return NF_PTP_ARGUMENT;
    }
    volatile Z8CvThreshState *st = z8_cv_thresh_ensure_init();
    if (!st) {
        *count = 0u;
        return NF_PTP_ARGUMENT;
    }

    uint32_t cmd = cvt_rd32(pay);
    const uint8_t *arg = pay + 4u;
    uint32_t alen = plen - 4u;

    if (cmd == Z8_CVT_CMD_GET_STATUS) {
        if (alen != 0u) return NF_PTP_ARGUMENT;
    } else if (cmd == Z8_CVT_CMD_SET_CTRL) {
        if (alen != 8u) return NF_PTP_ARGUMENT;
        uint32_t en = cvt_rd32(arg + 0u) ? 1u : 0u;
        uint32_t fl = cvt_rd32(arg + 4u) & 0x1Fu;
        __atomic_store_n(&st->flags, fl, __ATOMIC_RELEASE);
        __atomic_store_n(&st->enabled, en, __ATOMIC_RELEASE);
        st->generation += 1u;
    } else if (cmd == Z8_CVT_CMD_SET_NAMED) {
        if (alen != 8u) return NF_PTP_ARGUMENT;
        uint32_t slot = cvt_rd32(arg + 0u);
        int32_t  val  = (int32_t)cvt_rd32(arg + 4u);
        if (slot >= Z8_CVT_NAMED_COUNT) return NF_PTP_ARGUMENT;
        if (val < -1 || val > Z8_CVT_THRESH_MAX) return NF_PTP_ARGUMENT;
        st->named[slot] = (int16_t)val;
        uint32_t nmask = st->named_active_mask;
        if (val >= 0) nmask |= (1u << slot);
        else          nmask &= ~(1u << slot);
        __atomic_store_n(&st->named_active_mask, nmask, __ATOMIC_RELEASE);
        st->generation += 1u;
    } else if (cmd == Z8_CVT_CMD_SET_RULE) {
        if (alen != 16u) return NF_PTP_ARGUMENT;
        uint32_t slot = arg[0];
        if (slot >= Z8_CVT_MAX_RULES) return NF_PTP_ARGUMENT;
        uint8_t stage_mask = arg[1] & Z8_CVT_STAGE_BOTH;
        int16_t tabs = cvt_rds16(arg + 10u);
        int16_t tbia = cvt_rds16(arg + 12u);
        if (tabs > Z8_CVT_THRESH_MAX || tabs < -1) return NF_PTP_ARGUMENT;
        if (tbia < -1002 || tbia > 1002) return NF_PTP_ARGUMENT;
        /* Deactivate bit first, write fields, then publish bit with release semantics */
        uint32_t rmask = st->active_rules_mask & ~(1u << slot);
        __atomic_store_n(&st->active_rules_mask, rmask, __ATOMIC_RELEASE);
        volatile z8_cvt_rule_t *rl = &st->rules[slot];
        rl->stage_mask      = stage_mask;
        rl->tbl_id          = arg[2];
        rl->row_match       = arg[3];
        rl->subj_mode_match = arg[4];
        rl->part_match      = arg[5];
        rl->idx_match       = arg[6];
        rl->afon_match      = arg[7];
        rl->track_match     = arg[8];
        rl->thresh_abs      = tabs;
        rl->thresh_bias     = tbia;
        rl->hit_count       = 0u;
        if (stage_mask != 0u) {
            rmask |= (1u << slot);
            __atomic_store_n(&st->active_rules_mask, rmask, __ATOMIC_RELEASE);
        }
        st->generation += 1u;
    } else if (cmd == Z8_CVT_CMD_RESET_ALL) {
        if (alen != 0u) return NF_PTP_ARGUMENT;
        cvt_clear_defaults(st);
    } else if (cmd == Z8_CVT_CMD_RESET_STATS) {
        if (alen != 0u) return NF_PTP_ARGUMENT;
        st->s1_calls = st->s1_overrides = st->s1_admits = st->s1_rejects = 0u;
        st->s1_delta_admits = st->s1_delta_rejects = 0u;
        st->s2_calls = st->s2_overrides = st->s2_admits = st->s2_rejects = 0u;
        st->s2_delta_admits = st->s2_delta_rejects = 0u;
        st->birds_afon_frames = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            st->mode_s1_calls[i] = 0u;
            st->mode_s2_admits[i] = 0u;
        }
        for (uint32_t i = 0u; i < Z8_CVT_MAX_RULES; ++i) {
            st->rules[i].hit_count = 0u;
        }
    } else {
        *count = 0u;
        return NF_PTP_ARGUMENT;
    }

    cvt_fill_status_resp(st, out);
    *count = 96u;
    return NF_PTP_OK;
}
