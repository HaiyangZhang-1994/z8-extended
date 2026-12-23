/* SPDX-License-Identifier: GPL-3.0-only
 * Host C11 ASan + UBSan + TSan Regression Suite for Hook B1 & L4 3-Bug Silicon Audit:
 *   - Bug 1: Stock Nikon Z8 ROM 0x410FAC20 (subject_type, aux_code) ABI alignment across all B1
 *            branches + synthetic emitters (Human=(0,0), Animal/Bird=(1,1|2), Vehicle=(2,3..6),
 *            Unknown=(3,7)) while preserving legacy 1-based host-test compatibility.
 *   - Bug 2: Post-B1 'B1L4' lock-free seqlock mailbox -> z8_l4_post_copy_sync() (0x40DFF990)
 *            propagating 14x14 CV (~302x302 sensor px >= 0xC0) Tiny-Eye Floor & B1 overrides/vetoes
 *            into AfService L4 (0x0A037D3D50 / 0x0A037D3D60) + concurrent TSan race proof.
 *   - Bug 3: Stationary Bird Dual-Candidate Eye <-> Cheek-Spot Oscillation under AF-ON gyro==1
 *            (exact Run 2 #32..#36 & Run 1 #3 silicon trace replay -> 0 false lead) while
 *            preserving genuine moving-bird panning feedforward lead.
 */

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "z8_af_b1_abi.h"
#include "z8_c2_hd.h"
#include "z8_face_c2_zoom.h"
#include "z8_subject_policy_v2_abi.h"

extern void z8_b1_test_set_pre_override_ptrs(
    const void *fp, const void *a0, const void *dv, const void *pol
);

static uint64_t g_test_now_us = 1000000ULL;
static uint64_t test_now_us_fn(void) { return g_test_now_us; }

static void init_uniform_grid(z8_pdaf_depth_grid_t *g, uint8_t bin_val) {
    memset(g, 0, sizeof(*g));
    g->origin_x = 55;
    g->origin_y = 82;
    g->cell_w   = 110;
    g->cell_h   = 164;
    for (uint32_t r = 0u; r < Z8_PDAF_GRID_ROWS; ++r) {
        for (uint32_t c = 0u; c < Z8_PDAF_GRID_COLS; ++c) {
            g->depth_bin[r][c]    = bin_val;
            g->depth_val[r][c]    = (int16_t)(bin_val * 64);
            g->invalid_flag[r][c] = 0u;
        }
    }
}

static void write_l4_part(uint8_t *rec, uint32_t off, uint32_t state,
                          int16_t cx, int16_t cy, int16_t w, int16_t h, uint16_t score) {
    *(uint32_t *)(rec + off + 0x00u) = state;
    *(int16_t  *)(rec + off + 0x04u) = cx;
    *(int16_t  *)(rec + off + 0x06u) = cy;
    *(int16_t  *)(rec + off + 0x08u) = w;
    *(int16_t  *)(rec + off + 0x0Au) = h;
    *(uint16_t *)(rec + off + 0x0Cu) = score;
    rec[off + 0x0Eu] = (state != 0u) ? 1u : 0u;
}

/* ============================================================================
 * Bug 1: Native ROM (st, aux) ABI Alignment & Twig Occlusion Rescue on Birds
 * ============================================================================ */
static void test_bug1_native_rom_subject_abi(void) {
    Z8AfB1State st;
    z8_pdaf_depth_grid_t grid;
    z8_subject_db_t db;
    uint32_t gyro = Z8_GYRO_STATE_STATIC;
    uint8_t af_in_focus = 1u;
    uint32_t area_mode = Z8_SETDB_AF_AREA_AUTO;

    /* 1A. Native Bird (subject_type=1, aux_code=2):
     *   - Must NOT trigger human low-SNR jitter damper (even with conf=700 < 760 on static camera!)
     *   - Must NOT be blocked by L1214 (e0->subject_type == 1u) during 3-plane twig occlusion rescue,
     *     AND rescued eye MUST retain >= 14x14 CV floor (never shrunk back down to 8x8!). */
    z8_af_b1_init_defaults(&st);
    st.enabled = 1u;
    st.flags  |= Z8_B1_FLAG_STANDALONE_NO_NF;
    init_uniform_grid(&grid, 20u); /* Far background trees at bin 20 */
    memset(&db, 0, sizeof(db));

    z8_af_b1_host_env_t env = {
        .b1_state           = &st,
        .subject_db         = &db,
        .depth_grid         = &grid,
        .cv_gyro_state      = &gyro,
        .l4_af_in_focus     = &af_in_focus,
        .now_us_fn          = test_now_us_fn,
        .photo_af_area_mode = &area_mode,
    };
    z8_af_b1_set_host_env(&env);
    z8_b1_test_set_pre_override_ptrs(NULL, NULL, NULL, NULL);

    /* Populate bird plane (bin 12) in center cells [r=10..14, c=17..20] */
    for (uint32_t r = 10u; r <= 14u; ++r) {
        for (uint32_t c = 17u; c <= 20u; ++c) {
            grid.depth_bin[r][c] = 12u;
            grid.depth_val[r][c] = 12 * 64;
        }
    }

    z8_af_subject_packet_t pkt;
    for (uint32_t f = 1u; f <= 4u; ++f) {
        memset(&pkt, 0, sizeof(pkt));
        pkt.frame_id = f;
        pkt.entry_count = 1u;
        pkt.entries[0].group_id     = 5;
        pkt.entries[0].priority_inv = 0u;
        pkt.entries[0].subject_type = 1u; /* Native Nikon ROM Animal/Bird */
        pkt.entries[0].aux_code     = 2u; /* Native Nikon ROM Bird */
        pkt.entries[0].face.detect_status = 1u; /* AnimalH = Bird Head */
        pkt.entries[0].face.cx = 192; pkt.entries[0].face.cy = 128;
        pkt.entries[0].face.w  = 42;  pkt.entries[0].face.h  = 38;
        pkt.entries[0].face.conf = 755; /* < 780 human low-SNR threshold, >= 750 bird head corroboration */
        pkt.entries[0].head.detect_status = 8u;
        pkt.entries[0].body_alt.detect_status = 8u;
        pkt.entries[0].body.detect_status = 8u;
        pkt.entries[0].eye_right.detect_status = 8u;
        pkt.entries[0].eye_left.detect_status = 1u;
        pkt.entries[0].eye_left.cx = (int16_t)(186 + (f & 1u)); /* 1 px dither */
        pkt.entries[0].eye_left.cy = 124;
        pkt.entries[0].eye_left.w  = 7;
        pkt.entries[0].eye_left.h  = 7;
        pkt.entries[0].eye_left.conf = 710;
        z8_hook_b1_on_af_packet(&pkt);
        /* Low-SNR human damper bit (reserved[4] & 1) MUST remain 0 on native Birds! */
        assert((st.reserved[4] & 1u) == 0u);
        assert(pkt.entries[0].eye_left.w >= 14 && pkt.entries[0].eye_left.h >= 14);
    }

    /* Frame 5: Place a 3-plane foreground twig (bin 6 <= prior_bin 12 - 3) directly over eye_left
     * (cols 17..18 -> cx ~180..191), while cols 19..20 (cx ~202..212) inside bird head stay clean at bin 12
     * and outer head border has far background bin 20! */
    for (uint32_t r = 10u; r <= 14u; ++r) {
        grid.depth_bin[r][17] = 6u;
        grid.depth_bin[r][18] = 6u;
    }
    memset(&pkt, 0, sizeof(pkt));
    pkt.frame_id = 5u;
    pkt.entry_count = 1u;
    pkt.entries[0].group_id     = 5;
    pkt.entries[0].priority_inv = 0u;
    pkt.entries[0].subject_type = 1u;
    pkt.entries[0].aux_code     = 2u;
    pkt.entries[0].face.detect_status = 1u;
    pkt.entries[0].face.cx = 196; pkt.entries[0].face.cy = 128;
    pkt.entries[0].face.w  = 52;  pkt.entries[0].face.h  = 46;
    pkt.entries[0].face.conf = 820;
    pkt.entries[0].head.detect_status = 8u;
    pkt.entries[0].body_alt.detect_status = 8u;
    pkt.entries[0].body.detect_status = 8u;
    pkt.entries[0].eye_right.detect_status = 8u;
    pkt.entries[0].eye_left.detect_status = 1u;
    pkt.entries[0].eye_left.cx = 186; /* Occluded by bin-6 twig! */
    pkt.entries[0].eye_left.cy = 128;
    pkt.entries[0].eye_left.w  = 14;
    pkt.entries[0].eye_left.h  = 14;
    pkt.entries[0].eye_left.conf = 810;
    z8_hook_b1_on_af_packet(&pkt);
    /* Native Bird MUST rescue onto unoccluded bird-depth cols 19..20 (cx > 192) AND keep >= 14x14! */
    assert(pkt.entries[0].eye_left.cx > 192 && "Native Bird (1,2) twig occlusion rescue MUST NOT be blocked!");
    assert(pkt.entries[0].eye_left.w >= 14 && pkt.entries[0].eye_left.h >= 14 &&
           "Rescued Bird eye MUST NOT shrink below 14x14!");

    /* 1B. Custom Wide C1 (mode=12) MUST keep Native Bird (1,2) primary intact with >= 14x14 eye floor */
    area_mode = 12u;
    pkt.frame_id = 6u;
    pkt.entries[0].face.detect_status = 1u;
    pkt.entries[0].eye_left.detect_status = 1u;
    pkt.entries[0].eye_left.cx = 196;
    pkt.entries[0].eye_left.cy = 128;
    pkt.entries[0].eye_left.w  = 7;
    pkt.entries[0].eye_left.h  = 7;
    z8_hook_b1_on_af_packet(&pkt);
    assert(pkt.entries[0].priority_inv == 0u && pkt.entries[0].group_id == 5);
    assert(pkt.entries[0].eye_left.w >= 14 && pkt.entries[0].eye_left.h >= 14);

    /* 1C. Native Human (subject_type=0, aux_code=0) with Policy v2 PEOPLE hint:
     *   Previously suppress_lead = (subject_type == 0 && pol_fam_e == PEOPLE) killed 100% of lead!
     *   Verify moving native Human eye gets non-zero kinematic lead AND prev-ref anchor (reserved[7] & 2). */
    area_mode = Z8_SETDB_AF_AREA_AUTO;
    z8_af_b1_init_defaults(&st);
    st.enabled = 1u;
    st.flags  |= Z8_B1_FLAG_STANDALONE_NO_NF;
    /* Simulate Policy v2 writing Z8_POL_FAM_PEOPLE into high byte of filt_y_q8 */
    st.filt_y_q8 = (int32_t)(((uint32_t)Z8_POL_FAM_PEOPLE << 24) | (12u << 16) | 0xFFu);
    init_uniform_grid(&grid, 12u);
    gyro = Z8_GYRO_STATE_PAN;
    z8_af_b1_set_host_env(&env);

    int16_t last_out_cx = 0;
    int16_t last_raw_cx = 0;
    for (uint32_t f = 10u; f <= 13u; ++f) {
        int16_t step_cx = (int16_t)(120 + (int32_t)(f - 10u) * 10);
        memset(&pkt, 0, sizeof(pkt));
        pkt.frame_id = f;
        pkt.entry_count = 1u;
        pkt.entries[0].group_id     = 2;
        pkt.entries[0].priority_inv = 0u;
        pkt.entries[0].subject_type = 0u; /* Stock ROM Human (0, 0) */
        pkt.entries[0].aux_code     = 0u;
        pkt.entries[0].face.detect_status = 1u;
        pkt.entries[0].face.cx = (int16_t)(step_cx + 4);
        pkt.entries[0].face.cy = 120;
        pkt.entries[0].face.w  = 44;
        pkt.entries[0].face.h  = 48;
        pkt.entries[0].face.conf = 880;
        pkt.entries[0].head.detect_status = 8u;
        pkt.entries[0].body_alt.detect_status = 8u;
        pkt.entries[0].body.detect_status = 8u;
        pkt.entries[0].eye_right.detect_status = 8u;
        pkt.entries[0].eye_left.detect_status = 1u;
        pkt.entries[0].eye_left.cx = step_cx;
        pkt.entries[0].eye_left.cy = 116;
        pkt.entries[0].eye_left.w  = 12;
        pkt.entries[0].eye_left.h  = 12;
        pkt.entries[0].eye_left.conf = 900;
        last_raw_cx = step_cx;
        z8_hook_b1_on_af_packet(&pkt);
        last_out_cx = pkt.entries[0].eye_left.cx;
    }
    assert((st.reserved[7] & 2u) != 0u && "Native Human (0,0) MUST update reserved[7] prev-ref anchor!");
    assert(last_out_cx > last_raw_cx && "Native Human (0,0) moving pan MUST NOT have lead suppressed!");

    /* 1D. FACE_C2 People RC1 rescue emits stock ROM Human (subject_type=0, aux_code=0) with 14x14 eye floor */
    z8_fc2z_state_t fc;
    memset(&fc, 0, sizeof(fc));
    fc.magic = Z8_FC2Z_MAGIC; fc.version = Z8_FC2Z_VERSION;
    fc.enabled = 1u; fc.active = 1u;
    fc.mbox.seq = 2u; fc.mbox.frame_id = 50u; fc.mbox.active = 1u; fc.mbox.person_count = 1u;
    fc.mbox.persons[0].matched_gid = -1;
    fc.mbox.persons[0].flags = Z8_FC2Z_PFL_HAS_FACE | Z8_FC2Z_PFL_HAS_LEYE;
    fc.mbox.persons[0].face_score = 340u; fc.mbox.persons[0].eye_score = 240u;
    fc.mbox.persons[0].face_cv_cx = 196; fc.mbox.persons[0].face_cv_cy = 122;
    fc.mbox.persons[0].face_cv_w  = 34;  fc.mbox.persons[0].face_cv_h  = 42;
    fc.mbox.persons[0].leye_cv_cx = 190; fc.mbox.persons[0].leye_cv_cy = 116;
    fc.mbox.persons[0].leye_cv_w  = 7;   fc.mbox.persons[0].leye_cv_h  = 7;
    memset(&pkt, 0, sizeof(pkt));
    int32_t fslot = -1;
    uint32_t frc = z8_fc2z_b1_apply_with_state(&fc, &pkt, &fslot, 384, 256, 51u, 0);
    assert((frc & (Z8_FC2Z_B1_RET_MUTATED | Z8_FC2Z_B1_RET_RC1_RESCUED | Z8_FC2Z_B1_RET_EYE_REFINED)) ==
           (Z8_FC2Z_B1_RET_MUTATED | Z8_FC2Z_B1_RET_RC1_RESCUED | Z8_FC2Z_B1_RET_EYE_REFINED));
    assert(fslot == 2);
    assert(pkt.entries[0].subject_type == 0u && pkt.entries[0].aux_code == 0u);
    assert(pkt.entries[0].eye_left.w == 14 && pkt.entries[0].eye_left.h == 14);

    printf("  [PASS] Bug 1: Native ROM (st,aux) ABI alignment + Bird twig rescue + Human lead unblock + FC2Z (0,0)\n");
}

/* ============================================================================
 * Bug 2: Post-B1 'B1L4' Mailbox -> L4 (0x0A037D3D50) Sync + TSan Concurrency
 * ============================================================================ */
typedef struct l4_tsan_ctx {
    Z8AfB1State            st;
    z8_b1_l4_sync_mbox_t   mbox;
    z8_b1_l4_sync_telem_t  telem;
    uint8_t                l4_buf[0x2B68];
    uint16_t               grid_rect[4];
    uint32_t               gyro;
    uint32_t               cur_fid;
    uint8_t                af_lock;
} l4_tsan_ctx_t;

static void *tsan_b1_writer_thread(void *arg) {
    l4_tsan_ctx_t *c = (l4_tsan_ctx_t *)arg;
    for (uint32_t i = 1u; i <= 2500u; ++i) {
        z8_af_subject_packet_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.frame_id = i;
        pkt.entry_count = 1u;
        pkt.entries[0].group_id = 3;
        pkt.entries[0].priority_inv = 0u;
        pkt.entries[0].subject_type = 1u;
        pkt.entries[0].aux_code = 2u;
        pkt.entries[0].face.detect_status = 1u;
        pkt.entries[0].face.cx = 190; pkt.entries[0].face.cy = 82;
        pkt.entries[0].face.w  = 26;  pkt.entries[0].face.h  = 24;
        pkt.entries[0].face.conf = 880;
        pkt.entries[0].head.detect_status = 8u;
        pkt.entries[0].body_alt.detect_status = 8u;
        pkt.entries[0].body.detect_status = 8u;
        pkt.entries[0].eye_right.detect_status = 8u;
        pkt.entries[0].eye_left.detect_status = 1u;
        pkt.entries[0].eye_left.cx = 188; pkt.entries[0].eye_left.cy = 81;
        pkt.entries[0].eye_left.w  = 7;   pkt.entries[0].eye_left.h  = 7;
        pkt.entries[0].eye_left.conf = 840;
        z8_hook_b1_on_af_packet(&pkt);
        __atomic_store_n(&c->cur_fid, i, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void *tsan_l4_reader_thread(void *arg) {
    l4_tsan_ctx_t *c = (l4_tsan_ctx_t *)arg;
    while (__atomic_load_n(&c->cur_fid, __ATOMIC_ACQUIRE) == 0u) {}
    for (uint32_t i = 1u; i <= 5000u; ++i) {
        uint32_t fid = __atomic_load_n(&c->cur_fid, __ATOMIC_ACQUIRE);
        *(uint32_t *)(c->l4_buf + 0x00u) = 2u;
        *(uint32_t *)(c->l4_buf + 0x04u) = fid;
        c->l4_buf[0x08u] = 1u;
        c->l4_buf[0x09u] = 0u;
        uint8_t *rec = c->l4_buf + 0x10u;
        rec[0x08u] = 0u;
        *(uint32_t *)(rec + 0x0Cu) = 1u;
        *(uint32_t *)(rec + 0x10u) = 2u;
        *(uint32_t *)(rec + 0x14u) = 1u;
        write_l4_part(rec, 0x5Cu, 2u, 4054, 1746, 150, 150, 840u);
        z8_l4_post_copy_sync();
        int16_t w = *(int16_t *)(rec + 0x64u);
        int16_t h = *(int16_t *)(rec + 0x66u);
        assert((w == 150 && h == 150) || (w >= 300 && w <= 304 && h >= 300 && h <= 304));
    }
    return NULL;
}

static void test_bug2_b1_to_l4_sync_bridge(void) {
    Z8AfB1State st;
    z8_b1_l4_sync_mbox_t mbox;
    z8_b1_l4_sync_telem_t telem;
    uint8_t l4_buf[0x2B68];
    const uint16_t grid_rect[4] = { 0x01A8u, 0x0138u, 0x1EA8u, 0x1458u }; /* Live Z8 FX bounds */
    uint32_t gyro = Z8_GYRO_STATE_PAN;
    uint8_t af_lock = 1u;

    z8_af_b1_init_defaults(&st);
    st.enabled = 1u;
    st.flags  |= Z8_B1_FLAG_STANDALONE_NO_NF;
    memset(&mbox, 0, sizeof(mbox));
    memset(&telem, 0, sizeof(telem));
    memset(l4_buf, 0, sizeof(l4_buf));

    z8_af_b1_host_env_t env = {
        .b1_state      = &st,
        .cv_gyro_state = &gyro,
        .l4_af_in_focus= &af_lock,
        .now_us_fn     = test_now_us_fn,
    };
    z8_af_b1_set_host_env(&env);
    z8_af_b1_set_host_l4_buffers(l4_buf, grid_rect, &mbox, &telem);
    z8_b1_test_set_pre_override_ptrs(NULL, NULL, NULL, NULL);

    /* 2A. Simulate exact Run 2 #17: Nikon L4 packed 7x7 Bird eye as 144x150 sensor px (< 0xC0 = 192!),
     *     plus secondary record #3 (matching bird) and #5 (distractor bird at far right). */
    *(uint32_t *)(l4_buf + 0x00u) = 2u;
    *(uint32_t *)(l4_buf + 0x04u) = 1700u;
    l4_buf[0x08u] = 1u;
    l4_buf[0x09u] = 1u;
    uint8_t *pri_rec = l4_buf + 0x10u;
    *(uint32_t *)(pri_rec + 0x0Cu) = 1u; /* Animal/Bird */
    *(uint32_t *)(pri_rec + 0x10u) = 2u; /* Bird */
    *(uint32_t *)(pri_rec + 0x14u) = 4u; /* Even if 0x410F4074 downgraded selected_part to Body (4)! */
    write_l4_part(pri_rec, 0x20u, 2u, 4097, 1768, 560, 518, 880u); /* Head */
    write_l4_part(pri_rec, 0x5Cu, 2u, 4054, 1746, 144, 150, 840u); /* EyeL 144x150 < 192! */

    uint8_t *sec_match = l4_buf + 0x110u + 3u * 0x100u;
    memcpy(sec_match, pri_rec, 0x100u);
    uint8_t *sec_other = l4_buf + 0x110u + 5u * 0x100u;
    memcpy(sec_other, pri_rec, 0x100u);
    write_l4_part(sec_other, 0x5Cu, 2u, 6800, 3200, 144, 150, 810u); /* Different bird */

    z8_af_subject_packet_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.frame_id = 1700u;
    pkt.entry_count = 1u;
    pkt.entries[0].group_id     = 4;
    pkt.entries[0].priority_inv = 0u;
    pkt.entries[0].subject_type = 1u;
    pkt.entries[0].aux_code     = 2u;
    pkt.entries[0].face.detect_status = 1u;
    pkt.entries[0].face.cx = 190; pkt.entries[0].face.cy = 82;
    pkt.entries[0].face.w  = 26;  pkt.entries[0].face.h  = 24;
    pkt.entries[0].face.conf = 880;
    pkt.entries[0].head.detect_status = 8u;
    pkt.entries[0].body_alt.detect_status = 8u;
    pkt.entries[0].body.detect_status = 8u;
    pkt.entries[0].eye_right.detect_status = 8u;
    pkt.entries[0].eye_left.detect_status = 1u;
    pkt.entries[0].eye_left.cx = 188; pkt.entries[0].eye_left.cy = 81;
    pkt.entries[0].eye_left.w  = 7;   pkt.entries[0].eye_left.h  = 7;
    pkt.entries[0].eye_left.conf = 840;

    z8_hook_b1_on_af_packet(&pkt);
    assert(pkt.entries[0].eye_left.w == 14 && pkt.entries[0].eye_left.h == 14);
    assert(mbox.magic == Z8_B1_L4_SYNC_MAGIC && (mbox.seq & 1u) == 0u && mbox.frame_id == 1700u);

    z8_l4_post_copy_sync();
    int16_t l4_scx = *(int16_t *)(pri_rec + 0x60u);
    int16_t l4_scy = *(int16_t *)(pri_rec + 0x62u);
    int16_t l4_sw  = *(int16_t *)(pri_rec + 0x64u);
    int16_t l4_sh  = *(int16_t *)(pri_rec + 0x66u);
    assert(l4_scx == 4054 && l4_scy == 1746 && "Zero center drift when CV eye center is unchanged!");
    assert(l4_sw == 302 && l4_sh == 302 && "L4 eye box MUST reach ~302x302 (>= 0xC0 = 192 & > 288 strip pitch)!");
    assert(*(uint32_t *)(pri_rec + 0x14u) == 1u && "L4 selected_part MUST sync to EyeL (1)!");
    assert(*(int16_t *)(sec_match + 0x64u) == 302 && *(int16_t *)(sec_match + 0x66u) == 302);
    assert(*(int16_t *)(sec_other + 0x64u) == 144 && *(int16_t *)(sec_other + 0x66u) == 150 &&
           "Distractor secondary bird MUST remain untouched!");
    assert(telem.l4_sync_hits == 1u && telem.l4_eye_floor_hits == 1u);

    /* 2B. Veto propagation: 'B1L4' veto mailbox on frame 1701 clears L4 primary_valid,
     *     while mismatched frame 1705 is ignored! */
    mbox.seq       += 2u;
    mbox.magic      = Z8_B1_L4_SYNC_MAGIC;
    mbox.frame_id   = 1701u;
    mbox.flags      = (uint8_t)(Z8_B1_L4_FL_VALID | Z8_B1_L4_FL_MUTATED | Z8_B1_L4_FL_VETOED);
    mbox.final_slot = -1;

    /* Mismatched frame 1705 MUST NOT be vetoed by frame 1701's mailbox! */
    *(uint32_t *)(l4_buf + 0x04u) = 1705u;
    l4_buf[0x08u] = 1u;
    pri_rec[0x08u] = 0u;
    z8_l4_post_copy_sync();
    assert(l4_buf[0x08u] == 1u && pri_rec[0x08u] == 0u);

    /* Exact frame 1701 MUST clear L4 primary_valid! */
    *(uint32_t *)(l4_buf + 0x04u) = 1701u;
    z8_l4_post_copy_sync();
    assert(l4_buf[0x08u] == 0u && pri_rec[0x08u] == 1u);

    /* 2C. Concurrent TSan writer/reader stress test (60 Hz B1 vs 120 Hz AfService L4) */
    static l4_tsan_ctx_t tctx;
    memset(&tctx, 0, sizeof(tctx));
    z8_af_b1_init_defaults(&tctx.st);
    tctx.st.enabled = 1u;
    tctx.st.flags  |= Z8_B1_FLAG_STANDALONE_NO_NF;
    tctx.grid_rect[0] = 0x01A8u; tctx.grid_rect[1] = 0x0138u;
    tctx.grid_rect[2] = 0x1EA8u; tctx.grid_rect[3] = 0x1458u;
    tctx.gyro = Z8_GYRO_STATE_PAN;
    tctx.af_lock = 1u;
    z8_af_b1_host_env_t tenv = {
        .b1_state      = &tctx.st,
        .cv_gyro_state = &tctx.gyro,
        .l4_af_in_focus= &tctx.af_lock,
        .now_us_fn     = test_now_us_fn,
    };
    z8_af_b1_set_host_env(&tenv);
    z8_af_b1_set_host_l4_buffers(tctx.l4_buf, tctx.grid_rect, &tctx.mbox, &tctx.telem);

    pthread_t tw, tr;
    assert(pthread_create(&tw, NULL, tsan_b1_writer_thread, &tctx) == 0);
    assert(pthread_create(&tr, NULL, tsan_l4_reader_thread, &tctx) == 0);
    assert(pthread_join(tw, NULL) == 0);
    assert(pthread_join(tr, NULL) == 0);
    assert(tctx.telem.l4_hook_calls == 5000u && tctx.telem.l4_eye_floor_hits > 0u);

    printf("  [PASS] Bug 2: 'B1L4' -> L4 (0x40DFF990) 302x302 sync + veto + TSan 0-race proof\n");
}

/* ============================================================================
 * Bug 3: Stationary Bird Eye <-> Cheek-Spot Oscillation under gyro==1 (PAN)
 * ============================================================================ */
static void test_bug3_stationary_eye_oscillation_and_pan_lead(void) {
    Z8AfB1State st;
    z8_pdaf_depth_grid_t grid;
    uint32_t gyro = Z8_GYRO_STATE_PAN; /* Real Z8 silicon reads gyro=1 during AF-ON even on tripod! */
    uint8_t af_lock = 1u;

    z8_af_b1_init_defaults(&st);
    st.enabled = 1u;
    st.flags  |= Z8_B1_FLAG_STANDALONE_NO_NF;
    init_uniform_grid(&grid, 12u);

    z8_af_b1_host_env_t env = {
        .b1_state      = &st,
        .depth_grid    = &grid,
        .cv_gyro_state = &gyro,
        .l4_af_in_focus= &af_lock,
        .now_us_fn     = test_now_us_fn,
    };
    z8_af_b1_set_host_env(&env);
    z8_b1_test_set_pre_override_ptrs(NULL, NULL, NULL, NULL);

    /* 3A. Exact silicon trace replay of Run 2 #32..#36 + Run 1 #3:
     *   Parent bird head face=(190,82) is 100% stationary, while eyeL oscillates between
     *   True Eye (187..188, 81) and Black Cheek Spot (198..199, 82..83) under gyro==1! */
    static const int16_t k_run2_trace[6][4] = {
        /* face_cx, face_cy, eye_cx, eye_cy */
        { 190, 82, 196, 82 }, /* #1: warm start */
        { 190, 82, 187, 81 }, /* Run 1 #3 style first jump dx=-9 (previously flung lead_lx = -10!) */
        { 190, 82, 188, 81 }, /* Run 2 #32: True Eye */
        { 190, 82, 199, 83 }, /* Run 2 #33: Black Cheek Spot (dx=+11) */
        { 190, 82, 187, 81 }, /* Run 2 #35: True Eye (dx=-12) */
        { 190, 82, 198, 82 }, /* Run 2 #36: Black Cheek Spot (dx=+11, pdx=-12 -> previously flung +12!) */
    };
    for (uint32_t i = 0u; i < 6u; ++i) {
        z8_af_subject_packet_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.frame_id = 31u + i;
        pkt.entry_count = 1u;
        pkt.entries[0].group_id     = 1;
        pkt.entries[0].priority_inv = 0u;
        pkt.entries[0].subject_type = 1u; /* Native ROM Bird (1, 2) */
        pkt.entries[0].aux_code     = 2u;
        pkt.entries[0].face.detect_status = 1u;
        pkt.entries[0].face.cx = k_run2_trace[i][0];
        pkt.entries[0].face.cy = k_run2_trace[i][1];
        pkt.entries[0].face.w  = 28;
        pkt.entries[0].face.h  = 24;
        pkt.entries[0].face.conf = 890;
        pkt.entries[0].head.detect_status = 8u;
        pkt.entries[0].body_alt.detect_status = 8u;
        pkt.entries[0].body.detect_status = 8u;
        pkt.entries[0].eye_right.detect_status = 8u;
        pkt.entries[0].eye_left.detect_status = 1u;
        pkt.entries[0].eye_left.cx = k_run2_trace[i][2];
        pkt.entries[0].eye_left.cy = k_run2_trace[i][3];
        pkt.entries[0].eye_left.w  = 14;
        pkt.entries[0].eye_left.h  = 14;
        pkt.entries[0].eye_left.conf = 850;
        z8_hook_b1_on_af_packet(&pkt);

        int32_t lead_lx = (int32_t)(int8_t)(st.reserved[2] & 0xFFu);
        int32_t lead_ly = (int32_t)(int8_t)((st.reserved[2] >> 8) & 0xFFu);
        assert(lead_lx == 0 && lead_ly == 0 &&
               "Stationary bird dual-candidate eye oscillation MUST inject 0 false lead!");
        assert(pkt.entries[0].eye_left.cx == k_run2_trace[i][2]);
        assert(pkt.entries[0].eye_left.cy == k_run2_trace[i][3]);
    }

    /* 3B. Sign-reversal guard EVEN without parent box (e.g. headless slot 0 ping-pong 180 -> 168 -> 179):
     *   allow_step1 MUST NOT fire on the -12 -> +11 direction reversal! */
    z8_af_b1_init_defaults(&st);
    st.enabled = 1u;
    st.flags  |= Z8_B1_FLAG_STANDALONE_NO_NF;
    const int16_t k_head_pingpong[3] = { 180, 168, 179 };
    for (uint32_t i = 0u; i < 3u; ++i) {
        z8_af_subject_packet_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.frame_id = 100u + i;
        pkt.entry_count = 1u;
        pkt.entries[0].group_id     = 9;
        pkt.entries[0].priority_inv = 0u;
        pkt.entries[0].subject_type = 1u;
        pkt.entries[0].aux_code     = 2u;
        pkt.entries[0].face.detect_status = 1u;
        pkt.entries[0].face.cx = k_head_pingpong[i];
        pkt.entries[0].face.cy = 120;
        pkt.entries[0].face.w  = 26;
        pkt.entries[0].face.h  = 24;
        pkt.entries[0].face.conf = 880;
        pkt.entries[0].head.detect_status = 8u;
        pkt.entries[0].body_alt.detect_status = 8u;
        pkt.entries[0].body.detect_status = 8u;
        pkt.entries[0].eye_left.detect_status = 8u;
        pkt.entries[0].eye_right.detect_status = 8u;
        z8_hook_b1_on_af_packet(&pkt);
        if (i == 2u) {
            int32_t lead_lx = (int32_t)(int8_t)(st.reserved[2] & 0xFFu);
            assert(lead_lx == 0 && "Sign reversal (-12 -> +11) MUST NOT trigger allow_step1!");
        }
    }

    /* 3C. Genuine flying/panning bird (both face & eye moving +10 px/frame coherently under gyro==1):
     *   Feedforward lead MUST fire cleanly (lead_lx > 0)! */
    z8_af_b1_init_defaults(&st);
    st.enabled = 1u;
    st.flags  |= Z8_B1_FLAG_STANDALONE_NO_NF;
    int32_t final_lx = 0;
    int16_t raw_last = 0, post_last = 0;
    for (uint32_t i = 0u; i < 4u; ++i) {
        int16_t cx = (int16_t)(120 + (int32_t)i * 10);
        z8_af_subject_packet_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.frame_id = 200u + i;
        pkt.entry_count = 1u;
        pkt.entries[0].group_id     = 11;
        pkt.entries[0].priority_inv = 0u;
        pkt.entries[0].subject_type = 1u;
        pkt.entries[0].aux_code     = 2u;
        pkt.entries[0].face.detect_status = 1u;
        pkt.entries[0].face.cx = (int16_t)(cx + 2);
        pkt.entries[0].face.cy = 100;
        pkt.entries[0].face.w  = 28;
        pkt.entries[0].face.h  = 24;
        pkt.entries[0].face.conf = 900;
        pkt.entries[0].head.detect_status = 8u;
        pkt.entries[0].body_alt.detect_status = 8u;
        pkt.entries[0].body.detect_status = 8u;
        pkt.entries[0].eye_right.detect_status = 8u;
        pkt.entries[0].eye_left.detect_status = 1u;
        pkt.entries[0].eye_left.cx = cx;
        pkt.entries[0].eye_left.cy = 99;
        pkt.entries[0].eye_left.w  = 14;
        pkt.entries[0].eye_left.h  = 14;
        pkt.entries[0].eye_left.conf = 880;
        raw_last = cx;
        z8_hook_b1_on_af_packet(&pkt);
        post_last = pkt.entries[0].eye_left.cx;
        final_lx  = (int32_t)(int8_t)(st.reserved[2] & 0xFFu);
    }
    assert(final_lx > 0 && post_last > raw_last &&
           "Genuine moving bird pan MUST retain positive kinematic feedforward lead!");
    printf("  [PASS] Bug 3: Stationary eye<->cheek oscillation 0-lead + genuine BIF pan lead preserved\n");
}

int main(void) {
    printf("Running Hook B1 & L4 3-Bug Silicon Audit Regression Suite...\n");
    test_bug1_native_rom_subject_abi();
    test_bug2_b1_to_l4_sync_bridge();
    test_bug3_stationary_eye_oscillation_and_pan_lead();
    printf("ALL 3 HOOK B1 & L4 SILICON BUG TESTS PASSED!\n");
    return 0;
}
