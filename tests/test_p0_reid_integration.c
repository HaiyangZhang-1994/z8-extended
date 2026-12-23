/* SPDX-License-Identifier: GPL-3.0-only
 * Phase 2A End-to-End Integration Test (Host ASan+UBSan):
 *   Real z8_faceprio_worker.c + p0_reid_fsm.c + z8_faceprio_hook.c + Z8FaceP0ReidMbox
 *
 * Verifies:
 *   P0-1. ABI & layout invariants (P0_UX_MBOX=256B, P0_REID_MBOX=512B, P0_GRID_VIEW=256B,
 *         p0_reid_fsm_ctx_t=904B embedded in z8_fp_worker_ctx_t with 0 extra heap allocs).
 *   P0-2. RC3 Zero-Lag Handover: 2-face scene -> on the VERY FIRST CV frame after p0_reid_fsm
 *         authorizes LOCKED on gid=1, Hook A0 + A0b switch ss_direct_target_gid=1,
 *         hyst_active_gid=1, chosen_gid=1, and blue=1 in 1 CV frame (even with confirm_frames=3!).
 *   P0-3. T_track [0.36..0.46) Hold (AB220 regression): VIP FACENP score drops to ~0.415
 *         (< T_lock 0.46, >= T_track 0.36) for 5 consecutive ticks -> remains P0_STATE_LOCKED
 *         with 0 blue-box drops in both worker and Hook A0.
 *   P0-4. Crossing CONFLICT_PAUSE + Shadow Preservation + Post-Cross 1-Frame Re-Lock:
 *         overlapping faces with score tie -> P0_STATE_CONFLICT_PAUSE pauses blue box while
 *         preserving a0_state.shadow_coast_age != 0xFF; post-cross separation -> 1-frame re-lock!
 *   P0-5. Runtime P0_REID_MBOX cfg_gen hot-tune & AF_RESET_EPOCH cross-core isolation.
 */
#include "fp_worker_harness.h"
#include "z8_af_b1_abi.h"
#include "z8_p0_dcf_cap.h"

extern void z8_b1_test_set_pre_override_ptrs(const void *, const void *, const void *, const void *);
extern void z8_faceprio_worker_set_host_rot_mode(uint8_t rot_mode);
extern void z8_faceprio_worker_set_host_open_gate(uint8_t og_on);

/* Start with a bystander packet in both VIP-only and full AF modes. */
static uint32_t photo_area = Z8_SETDB_AF_AREA_AUTO;

static int32_t af_packet_primary(const z8_fp_dv_mbox_t *dv, uint32_t command) {
    Z8AfB1State state = { .enabled = !!(g_hw.nf_ctrl.enabled_mask & Z8_NF_MOD_AF_B1) };
    z8_af_b1_host_env_t env = {
        .nf_ctrl = &g_hw.nf_ctrl, .b1_state = &state, .subject_db = &g_hw.subject_db,
        .ss_switch_cmd = &command, .photo_af_area_mode = &photo_area
    };
    z8_af_b1_set_host_env(&env);
    z8_b1_test_set_pre_override_ptrs(&g_hw.fp_state, &g_hw.a0_state, dv, NULL);
    z8_af_subject_packet_t pkt = {0};
    pkt.entry_count = 1;
    pkt.frame_id = g_hw.subject_db.frame_id;
    pkt.entries[0].group_id = 0;
    pkt.entries[0].subject_type = 1;
    pkt.entries[0].face.detect_status = 1;
    pkt.entries[0].face.cx = 90;
    pkt.entries[0].face.cy = 128;
    pkt.entries[0].face.w = pkt.entries[0].face.h = 56;
    z8_hook_b1_on_af_packet(&pkt);
    if (pkt.entries[0].group_id == 1) assert(pkt.entries[0].face.cx == 290);
    return pkt.entries[0].group_id;
}

typedef struct z8_fp_host_env {
    z8_nf_ctrl_view_t     *nf_ctrl;
    z8_faceprio_state_t   *fp_state;
    uint8_t               *ss_manual_switch_active;
    uint32_t              *ss_manual_override_state;
    uint32_t              *ss_switch_cmd;
    int32_t               *ss_selected_group_id;
    z8_selection_entry_t  *ss_primary_entry_cache;
    uint32_t              *ss_primary_cache_valid;
    uint32_t              *ss_manual_switch_reason;
    const z8_subject_db_t *subject_db;
    int32_t               *ss_direct_target_gid;
    int32_t               *ss_switch_slot;
    int32_t               *ss_slot0_group_id;
    int32_t               *ss_eye_hold_gen;
    int32_t               *ss_eye_hold_gid;
    uint32_t              *host_now_ms;
    const uint32_t        *photo_af_area_mode;
    const int16_t         *ss_af_area_q12_rect;
    const int16_t         *ss_af_grid_xy;
    const int16_t         *ss_frame_rect;
} z8_fp_host_env_t;

extern void     z8_faceprio_set_host_env(const z8_fp_host_env_t *env);
extern void     z8_faceprio_hook_set_host_mailboxes(z8_fp_a0_state_t *a0, z8_fp_dv_mbox_t *dv);
extern void     z8_faceprio_hook_set_host_p0_reid_mbox(Z8FaceP0ReidMbox *mb);
extern void     z8_faceprio_hook_set_host_p0_a0_telem(Z8FaceP0A0Telem *tb);
extern uint64_t z8_faceprio_a0_wrap_c(uint32_t msg_id, void *sel_list_ptr, uintptr_t orig_cb, void *cb_ctx);
extern void     z8_faceprio_a0_post_sync_c(void);
extern void     z8_faceprio_a1_pre_c(z8_commit_ctx_t *ctx);

static void fill_sel_entry(z8_selection_entry_t *e, int32_t gid, uint32_t rank, int16_t cx) {
    memset(e, 0, sizeof(*e));
    e->action_mode = 2u;
    e->group_id    = gid;
    e->rect_x      = (int16_t)(cx - 28);
    e->rect_y      = 100;
    e->rect_w      = 56;
    e->rect_h      = 56;
    e->input_cat         = Z8_CAT_FACE_IND;
    e->selection_rank    = rank;
    e->selected_part_cat = Z8_CAT_FACE_IND;
}

static void seed_p0_vip_gallery(z8_fp_worker_ctx_t *ctx, uint32_t fn_fp,
                                const int8_t vip_fn[128], const int8_t vip_a1a[64]) {
    int8_t vip_fn_alt[128];
    hw463_make_unit_vec(vip_fn_alt, 128u, 0u, 110, 1u, 63);
    z8_face_gallery_v2_init(&ctx->gallery_v2, 128u, fn_fp);
    ctx->gallery_v2.person_count = 1u;
    z8_face_person_v2_t *p0 = &ctx->gallery_v2.persons[0];
    p0->enabled       = 1u;
    p0->priority_rank = 0u;
    p0->embed_dim     = 128u;
    strcpy(p0->label, "VIP_A");
    p0->pose_tags[0] = (uint8_t)(Z8_FACE_TAG_BACKEND_FACENP | Z8_FACE_TAG_FRONTAL_BIT | 0u);
    memcpy(p0->templates[0], vip_fn, 128u);
    p0->pose_tags[1] = (uint8_t)(Z8_FACE_TAG_BACKEND_FACENP | 1u);
    memcpy(p0->templates[1], vip_fn_alt, 128u);
    p0->pose_tags[2] = (uint8_t)(Z8_FACE_TAG_BACKEND_A1A | Z8_FACE_TAG_FRONTAL_BIT | 0u);
    memcpy(p0->templates[2], vip_a1a, 64u);
    p0->template_count = 3u;
    z8_face_gallery_v2_seal_crc(&ctx->gallery_v2);
    ctx->gal_v2_loaded = 1u;
    g_hw.fp_state.gallery_persons = 1u;
}

typedef struct hook_rig {
    uint8_t              man_act;
    uint32_t             man_ovr;
    uint32_t             man_reason;
    uint32_t             sw_cmd;
    uint32_t             cache_v;
    uint32_t             now_ms;
    int32_t              sel_gid;
    int32_t              direct_gid;
    int32_t              sw_slot;
    int32_t              slot0_gid;
    int32_t              eye_gen;
    int32_t              eye_gid;
    int preserve_cmd, diverge, manual_right;
    int32_t committed_gid;
    uint32_t             cb_seen_cmd;
    int32_t              cb_seen_direct_gid;
    z8_selection_entry_t cache_e;
    Z8FaceP0ReidMbox     p0_mbox;
    Z8FaceP0A0Telem      p0_a0_telem;
} hook_rig_t;

static hook_rig_t *g_active_rig = NULL;

static uint64_t mock_a0_cb(uint32_t msg_id, void *sel_list_ptr) {
    (void)msg_id;
    z8_selection_list_t *sl = (z8_selection_list_t *)sel_list_ptr;
    /* Simulate Nikon ROM 0x40DAF2C4 mailbox sync overwriting sw_cmd=0,
     * followed immediately by Hook A0b (0x410EDA58) re-injecting cmd=6,
     * followed by Nikon 0x410EDF0C reading sw_cmd & direct_target_gid! */
    if (g_active_rig) {
        if (!g_active_rig->preserve_cmd) g_active_rig->sw_cmd = Z8_SW_CMD_AUTO_KEEP;
        if (g_active_rig->manual_right) g_active_rig->sw_cmd = Z8_SW_CMD_SWITCH_RIGHT;
        z8_faceprio_a0_post_sync_c();
        g_active_rig->cb_seen_cmd        = g_active_rig->sw_cmd;
        g_active_rig->cb_seen_direct_gid = g_active_rig->direct_gid;
        if (g_active_rig->sw_cmd == Z8_SW_CMD_DIRECT_GID && g_active_rig->direct_gid >= 0) {
            g_active_rig->sel_gid = g_active_rig->direct_gid;
        }
        /* Reflect ss_selected_group_id as PRIMARY in SelectionList like Nikon SubjectSelect */
        if (sl) {
            for (int32_t i = 0; i < sl->count; ++i) {
                sl->entries[i].selection_rank =
                    (sl->entries[i].group_id == g_active_rig->sel_gid) ? Z8_RANK_PRIMARY : Z8_RANK_CANDIDATE;
            }
        }
    }
    return 0ULL;
}

static void init_hook_rig(hook_rig_t *r) {
    memset(r, 0, sizeof(*r));
    r->sw_cmd     = 1u;
    r->now_ms     = 5000u;
    r->sel_gid    = 0;
    r->direct_gid = -1;
    r->eye_gen    = 1;

    z8_fp_host_env_t henv;
    memset(&henv, 0, sizeof(henv));
    henv.photo_af_area_mode = &photo_area;
    henv.nf_ctrl                  = &g_hw.nf_ctrl;
    henv.fp_state                 = &g_hw.fp_state;
    henv.ss_manual_switch_active  = &r->man_act;
    henv.ss_manual_override_state = &r->man_ovr;
    henv.ss_switch_cmd            = &r->sw_cmd;
    henv.ss_selected_group_id     = &r->sel_gid;
    henv.ss_primary_entry_cache   = &r->cache_e;
    henv.ss_primary_cache_valid   = &r->cache_v;
    henv.ss_manual_switch_reason  = &r->man_reason;
    henv.subject_db               = &g_hw.subject_db;
    henv.ss_direct_target_gid     = &r->direct_gid;
    henv.ss_switch_slot           = &r->sw_slot;
    henv.ss_slot0_group_id        = &r->slot0_gid;
    henv.ss_eye_hold_gen          = &r->eye_gen;
    henv.ss_eye_hold_gid          = &r->eye_gid;
    henv.host_now_ms              = &r->now_ms;
    z8_faceprio_set_host_env(&henv);
    z8_faceprio_hook_set_host_mailboxes(&g_hw.a0_state, &g_hw.dv_mbox);
    z8_faceprio_worker_set_host_p0_reid_mbox(&r->p0_mbox);
    z8_faceprio_hook_set_host_p0_reid_mbox(&r->p0_mbox);
    z8_faceprio_hook_set_host_p0_a0_telem(&r->p0_a0_telem);
}

static void clear_db_groups(void) {
    uint32_t fid = g_hw.subject_db.frame_id;
    memset(&g_hw.subject_db, 0, sizeof(g_hw.subject_db));
    g_hw.subject_db.frame_id = fid;
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) {
        g_hw.subject_db.groups[i].group_id = -1;
    }
}

static void run_hook_a0_frame(hook_rig_t *r, int32_t g0, int16_t cx0, int32_t g1, int16_t cx1) {
    z8_selection_list_t sl;
    memset(&sl, 0, sizeof(sl));
    sl.count = 2;
    fill_sel_entry(&sl.entries[0], g0, 0u, cx0);
    fill_sel_entry(&sl.entries[1], g1, 1u, cx1);
    r->sw_cmd             = Z8_SW_CMD_AUTO_KEEP;
    r->direct_gid         = -1;
    r->cb_seen_cmd        = 0u;
    r->cb_seen_direct_gid = -1;
    r->now_ms            += 16u;
    g_active_rig          = r;
    z8_faceprio_a0_wrap_c(Z8_MSG_CV_REQ_SUBJECT_SELECT, &sl, (uintptr_t)mock_a0_cb, NULL);
    g_active_rig          = NULL;

    z8_commit_ctx_t cctx;
    memset(&cctx, 0, sizeof(cctx));
    cctx.db             = &g_hw.subject_db;
    cctx.selection_list = &sl;
    cctx.frame_id       = g_hw.subject_db.frame_id;
    if (r->diverge) {
        sl.entries[0].selection_rank = Z8_RANK_PRIMARY;
        sl.entries[1].selection_rank = Z8_RANK_CANDIDATE;
    }
    z8_faceprio_a1_pre_c(&cctx);
    r->committed_gid = -1;
    for (int i = 0; i < sl.count; ++i) {
        if (sl.entries[i].selection_rank == Z8_RANK_PRIMARY) {
            assert(r->committed_gid < 0);
            r->committed_gid = sl.entries[i].group_id;
        }
    }
}

static void test_p0_abi_and_end_to_end(int manual_case) {
    /* P0-1: ABI & layout checks */
    _Static_assert(sizeof(Z8FaceP0UxMbox) == 256u, "P0_UX_MBOX must be 256 B");
    _Static_assert(sizeof(Z8FaceP0ReidMbox) == 512u, "P0_REID_MBOX must be 512 B");
    _Static_assert(sizeof(Z8FaceP0A0Telem) == 192u, "P0_A0_TELEM must be 192 B (3 x 64 B lines)");
    _Static_assert(sizeof(Z8FaceP0GridState) == 256u, "P0_GRID_VIEW must be 256 B");
    _Static_assert(sizeof(p0_reid_fsm_ctx_t) == 1104u, "p0_reid_fsm_ctx_t (multimodal) must be 1104 B");
    _Static_assert(sizeof(z8_fp_a0_state_t) == 64u, "Z8FpA0State must remain 64 B");
    _Static_assert(sizeof(z8_fp_face_telem_t) == 256u, "FPST must remain 256 B");

    hw463_reset(640u, 426u);
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    z8_ai_ui_state()->fp_blue_box_on = 1u;

    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
    assert(ctx != NULL);
    /* Verify p0_reid lives directly inside ctx (0 extra heap allocations!) */
    assert((uintptr_t)&ctx->p0_reid > (uintptr_t)ctx);
    assert((uintptr_t)&ctx->p0_reid + sizeof(ctx->p0_reid) <= (uintptr_t)ctx + sizeof(*ctx));

    uint32_t fn_sz = 0u;
    uint8_t *fn_blob = hw463_build_synth_facenp_v3(16u, 0, &fn_sz);
    const uint32_t fn_fp = 0x50300001u;
    hw463_mount_models(fn_blob, fn_sz, fn_fp, 1, 1);

    int8_t vip_fn[128], vip_a1a[64], byst_fn[128], byst_a1a[64];
    hw463_make_unit_vec(vip_fn,   128u, 0u, 127, 1u, 0);
    hw463_make_unit_vec(vip_a1a,   64u, 2u, 127, 3u, 0);
    hw463_make_unit_vec(byst_fn,  128u, 10u, 127, 11u, 0);
    hw463_make_unit_vec(byst_a1a,  64u, 12u, 127, 13u, 0);
    seed_p0_vip_gallery(ctx, fn_fp, vip_fn, vip_a1a);

    hook_rig_t rig;
    init_hook_rig(&rig);
    /* Explicitly set legacy confirm_frames=3 so we PROVE RC3 bypasses duplicate confirm lag! */
    g_hw.fp_state.confirm_frames = 3u;

    /* P0-2: RC3 Zero-Lag Handover on 2-face scene (gid=0 bystander, gid=1 VIP A) */
    memcpy(g_hw.fn_v3_embed[0], byst_fn, 128u);
    memcpy(g_hw.a1a_embed[0],   byst_a1a, 64u);
    memcpy(g_hw.fn_v3_embed[1], vip_fn,  128u);
    memcpy(g_hw.a1a_embed[1],   vip_a1a, 64u);

    int locked_at_tick = -1;
    for (int step = 0; step < 6; ++step) {
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 0, 10u, 90,  128, 56, 56, 0, 1);
        hw463_add_face(1u, 1, 20u, 290, 128, 56, 56, 1, 1);
        z8_faceprio_cpu1_worker_tick();
        if (rig.p0_mbox.magic == Z8_P0_REID_MBOX_MAGIC &&
            rig.p0_mbox.out.state == (uint8_t)P0_STATE_LOCKED &&
            rig.p0_mbox.out.blue_box_authorized == 1u) {
            locked_at_tick = step;
            break;
        }
    }
    assert(locked_at_tick >= 0);
    assert(rig.p0_mbox.out.active_gid == 1);
    assert(rig.p0_mbox.out.active_person == 0);
    assert(g_hw.fp_state.reid_out.matched_gid == 1);
    assert((g_hw.fp_state.reserved[Z8_FP_RES_MATCHED_PRIO_RANK] & Z8_FP_MR_FLAG_P0_CONFIRMED) != 0u);

    if (z8_setdb_af_area_is_custom(photo_area)) {
        /* A registered face elsewhere must not steal a custom-area subject. */
        for (int selected = 0; selected <= 1; ++selected) {
            rig.sel_gid = selected;
            run_hook_a0_frame(&rig, 0, 90, 1, 290);
            assert(rig.cb_seen_cmd == Z8_SW_CMD_AUTO_KEEP);
            assert(rig.committed_gid == selected);
            assert(z8_ai_ui_state()->fp_active_vip_blue == (uint32_t)selected);
            assert(af_packet_primary(NULL, Z8_SW_CMD_AUTO_KEEP) == 0);
        }
        hw463_free_all();
        puts("[PASS] Custom wide keeps the native subject and marks only the selected VIP");
        return;
    }

    /* SINGLE CV frame call to Hook A0 + A0b -> MUST switch ss_direct_target_gid=1 immediately (0 lag!) */
    rig.sel_gid = 0; /* Nikon initially on bystander gid=0 */
    run_hook_a0_frame(&rig, 0, 90, 1, 290);
    assert(rig.cb_seen_cmd == Z8_SW_CMD_DIRECT_GID);
    assert(rig.cb_seen_direct_gid == 1);
    assert(rig.sel_gid == 1);
    assert(g_hw.fp_state.hyst_active_gid == 1);
    assert(g_hw.a0_state.chosen_gid == 1);
    assert(z8_ai_ui_state()->fp_active_vip_blue == 1u);
    assert(z8_ai_ui_state()->fp_active_vip_gid == 1);
    if (!manual_case) printf("[PASS] P0-2: RC3 Zero-Lag Handover (locked_tick=%d, 1-CV-frame ss_gid=1, blue=1)\n", locked_at_tick);

    /* Nikon may rebuild the selection list during AF even when SS still names VIP. */
    z8_ai_ui_state()->af_reserved[Z8_AI_AF_RES_LV_AF_HELD] = 1;
    if (manual_case) {
        rig.manual_right = 1;
        rig.sel_gid = 0;
        run_hook_a0_frame(&rig, 0, 90, 1, 290);
        assert(rig.sw_cmd == Z8_SW_CMD_SWITCH_RIGHT && rig.committed_gid == 0);
        assert(g_hw.a0_state.lease_until_ms > rig.now_ms);
        assert(!z8_ai_ui_state()->fp_active_vip_blue);
        puts("[PASS] Real manual selection during AF keeps the bystander primary");
        hw463_free_all();
        return;
    }
    rig.diverge = 1;
    run_hook_a0_frame(&rig, 0, 90, 1, 290);
    assert(rig.committed_gid == 1);
    assert(af_packet_primary(NULL, Z8_SW_CMD_AUTO_KEEP) == 1);
    assert(af_packet_primary(NULL, Z8_SW_CMD_SWITCH_RIGHT) == 0);
    g_hw.nf_ctrl.enabled_mask |= Z8_NF_MOD_AF_B1;
    assert(af_packet_primary(NULL, Z8_SW_CMD_AUTO_KEEP) == 1);
    g_hw.nf_ctrl.enabled_mask &= ~Z8_NF_MOD_AF_B1;
    rig.diverge = 0;
    rig.preserve_cmd = 1;
    run_hook_a0_frame(&rig, 0, 90, 1, 290);
    assert(rig.sw_cmd == Z8_SW_CMD_AUTO_KEEP && rig.direct_gid == -1);
    assert(!g_hw.a0_state.lease_until_ms && g_hw.fp_state.hyst_active_gid == 1);
    puts("[PASS] Held AF reconciles native primary, VIP ROI and command ownership");
    rig.preserve_cmd = 0;
    z8_ai_ui_state()->af_reserved[Z8_AI_AF_RES_LV_AF_HELD] = 0;

    /* P0-3: T_track [0.36..0.46) Hold (AB220 regression)
     * Mix BOTH FACENP and A1A vectors at cos ~ 0.415 (53/127 along VIP axis, 115/127 orthogonal)
     * -> BOTH fn_sim_q15 AND fused active_avg_sim_q15 ~= 13700 (< T_lock 15073, >= T_track 11796)! */
    int8_t vip_fn_mid[128], vip_a1a_mid[64];
    hw463_make_unit_vec(vip_fn_mid,  128u, 0u, 53, 5u, 115);
    hw463_make_unit_vec(vip_a1a_mid,  64u, 2u, 53, 6u, 115);
    memcpy(g_hw.fn_v3_embed[1], vip_fn_mid,  128u);
    memcpy(g_hw.a1a_embed[1],   vip_a1a_mid,  64u);

    for (int step = 0; step < 5; ++step) {
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 0, 10u, 90,  128, 56, 56, 0, 1);
        hw463_add_face(1u, 1, 20u, 290, 128, 56, 56, 1, 1);
        z8_faceprio_cpu1_worker_tick();
        assert(rig.p0_mbox.out.state == (uint8_t)P0_STATE_LOCKED);
        assert(rig.p0_mbox.out.blue_box_authorized == 1u);
        assert(rig.p0_mbox.out.active_gid == 1);

        run_hook_a0_frame(&rig, 0, 90, 1, 290);
        assert(g_hw.fp_state.hyst_active_gid == 1);
        assert(g_hw.a0_state.chosen_gid == 1);
        assert(z8_ai_ui_state()->fp_active_vip_blue == 1u);
    }
    assert(rig.p0_mbox.out.active_avg_sim_q15 >= 11796 && rig.p0_mbox.out.active_avg_sim_q15 < 15073);
    printf("[PASS] P0-3: T_track [0.36..0.46) Hold (5/5 ticks locked, fused avg_q15=%d < T_lock 15073, 0 blue drops)\n",
           (int)rig.p0_mbox.out.active_avg_sim_q15);

    /* P0-4: Crossing CONFLICT_PAUSE + Shadow Preservation + Post-Cross 1-Frame Re-Lock
     * First restore frontal VIP score for 2 ticks so gid=1 ring is healthy before crossing. */
    memcpy(g_hw.fn_v3_embed[1], vip_fn,  128u);
    memcpy(g_hw.a1a_embed[1],   vip_a1a,  64u);
    for (int step = 0; step < 3; ++step) {
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 0, 10u, 90,  128, 56, 56, 0, 1);
        hw463_add_face(1u, 1, 20u, 290, 128, 56, 56, 1, 1);
        z8_faceprio_cpu1_worker_tick();
        run_hook_a0_frame(&rig, 0, 90, 1, 290);
    }
    int8_t tie_fn_a[128], tie_fn_b[128];
    hw463_make_unit_vec(tie_fn_a, 128u, 0u, 100, 6u, 78); /* ~0.787 */
    hw463_make_unit_vec(tie_fn_b, 128u, 0u, 98,  7u, 80); /* ~0.772 -> delta ~0.015 < conflict_margin */
    memcpy(g_hw.fn_v3_embed[0], tie_fn_b, 128u);
    memcpy(g_hw.a1a_embed[0],   vip_a1a,  64u);
    memcpy(g_hw.fn_v3_embed[1], tie_fn_a, 128u);
    memcpy(g_hw.a1a_embed[1],   vip_a1a,  64u);

    /* Ensure Hook A0 has populated a valid shadow anchor for gid=1 before crossing */
    assert(g_hw.a0_state.shadow_coast_age == 0u);

    int conflict_hit = 0;
    for (int step = 0; step < 5; ++step) {
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        /* Overlapping crossing boxes: dx=16 < 1.2 * 56 = 67 */
        hw463_add_face(0u, 0, 10u, 184, 128, 56, 56, 0, 1);
        hw463_add_face(1u, 1, 20u, 200, 128, 56, 56, 1, 1);
        z8_faceprio_cpu1_worker_tick();
        if (rig.p0_mbox.out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE) {
            conflict_hit = 1;
            break;
        }
    }
    assert(conflict_hit == 1);
    assert(rig.p0_mbox.out.blue_box_authorized == 0u);
    assert(rig.p0_mbox.telem_conflict_pauses >= 1u);

    /* Hook A0 MUST pause blue box immediately while PRESERVING shadow_coast_age != 0xFF! */
    run_hook_a0_frame(&rig, 0, 184, 1, 200);
    assert(g_hw.fp_state.hyst_active_gid == -1);
    assert(z8_ai_ui_state()->fp_active_vip_blue == 0u);
    assert(g_hw.a0_state.shadow_coast_age != 0xFFu);

    /* Post-cross separation: VIP emerges on new gid=2 at left (cx=110), bystander on gid=0 at right (cx=290) */
    memcpy(g_hw.fn_v3_embed[0], byst_fn, 128u);
    memcpy(g_hw.a1a_embed[0],   byst_a1a, 64u);
    memcpy(g_hw.fn_v3_embed[2], vip_fn,  128u);
    memcpy(g_hw.a1a_embed[2],   vip_a1a, 64u);

    int relocked_tick = -1;
    for (int step = 0; step < 6; ++step) {
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 0, 10u, 290, 128, 56, 56, 0, 1);
        hw463_add_face(1u, 2, 30u, 110, 128, 56, 56, 2, 1);
        z8_faceprio_cpu1_worker_tick();
        if (rig.p0_mbox.out.state == (uint8_t)P0_STATE_LOCKED &&
            rig.p0_mbox.out.blue_box_authorized == 1u &&
            rig.p0_mbox.out.active_gid == 2) {
            relocked_tick = step;
            break;
        }
    }
    assert(relocked_tick >= 0);
    rig.sel_gid = 0;
    run_hook_a0_frame(&rig, 0, 290, 2, 110);
    assert(rig.cb_seen_cmd == Z8_SW_CMD_DIRECT_GID);
    assert(rig.cb_seen_direct_gid == 2);
    assert(rig.sel_gid == 2);
    assert(g_hw.fp_state.hyst_active_gid == 2);
    assert(g_hw.a0_state.chosen_gid == 2);
    assert(z8_ai_ui_state()->fp_active_vip_blue == 1u);
    assert(z8_ai_ui_state()->fp_active_vip_gid == 2);
    printf("[PASS] P0-4: Crossing CONFLICT_PAUSE (shadow preserved) + Post-Cross 1-Frame Re-Lock (gid=2, tick=%d)\n",
           relocked_tick);

    /* P0-5: Runtime cfg_gen Hot-Tune + AF_RESET_EPOCH Cross-Core Isolation */
    rig.p0_mbox.cfg.t_lock_q15  = 16000;
    rig.p0_mbox.cfg.t_track_q15 = 12500;
    rig.p0_mbox.cfg_enable_mask = Z8_P0_REID_CFG_EN_OVERRIDE;
    rig.p0_mbox.cfg_gen++;
    hw463_advance_tick(60000ULL, 0);
    clear_db_groups();
    hw463_add_face(0u, 0, 10u, 290, 128, 56, 56, 0, 1);
    hw463_add_face(1u, 2, 30u, 110, 128, 56, 56, 2, 1);
    z8_faceprio_cpu1_worker_tick();
    assert(ctx->p0_reid.cfg.t_lock_q15 == 16000);
    assert(ctx->p0_reid.cfg.t_track_q15 == 12500);

    /* Bump AF_RESET_EPOCH: Hook A0 must reject stale decision immediately, worker must clear P0_REID_MBOX */
    uint32_t new_ep = g_hw.nf_ctrl.reserved[Z8_NF_RES_AF_RESET_EPOCH] + 1u;
    g_hw.nf_ctrl.reserved[Z8_NF_RES_AF_RESET_EPOCH] = new_ep;
    z8_p0_reid_dec_snap_t snap_before;
    assert(z8_p0_reid_mbox_read_dec(&rig.p0_mbox, &snap_before) == 1);
    assert(snap_before.birth_epoch != new_ep);

    /* Run 1 worker tick with empty DB so reset path clears P0_REID_MBOX */
    hw463_advance_tick(60000ULL, 0);
    clear_db_groups();
    z8_faceprio_cpu1_worker_tick();
    assert(ctx->p0_reid.state == (uint8_t)P0_STATE_UNLOCKED);
    assert(rig.p0_mbox.out.active_gid == -1);
    assert(rig.p0_mbox.out.blue_box_authorized == 0u);
    assert(rig.p0_mbox.birth_epoch == new_ep);
    printf("[PASS] P0-5: Runtime cfg_gen hot-tune (16000/12500) + AF_RESET_EPOCH=%u isolation\n", new_ep);

    /* P0-6 (r3): Dedicated single-writer 'P0A0' native frame-level telemetry & reset handshake */
    assert(rig.p0_a0_telem.magic == Z8_P0_A0_TELEM_MAGIC);
    assert(rig.p0_a0_telem.unique_fids >= 1u);
    assert(rig.p0_a0_telem.p0_locked_fids >= 1u);
    assert(rig.p0_a0_telem.a0_promoted_fids >= 1u);
    assert(rig.p0_a0_telem.ss_disagree_fids == 0u);
    assert(rig.p0_a0_telem.max_consec_disagree == 0u);
    assert(rig.p0_mbox.telem_reserved[2] >= 1u); /* CPU1 lock_commits recorded on Line 2 */
    /* Test duplicate frame_id deduplication + USB reset_req_seq handshake on Line 2 */
    rig.p0_a0_telem.reset_req_seq++;
    clear_db_groups();
    hw463_add_face(0u, 0, 10u, 110, 128, 56, 56, 0, 1);
    hw463_add_face(1u, 1, 20u, 290, 128, 56, 56, 1, 1);
    run_hook_a0_frame(&rig, 0, 110, 1, 290);
    run_hook_a0_frame(&rig, 0, 110, 1, 290); /* Same frame_id -> must increment hook_calls but NOT unique_fids */
    assert(rig.p0_a0_telem.reset_ack_seq == rig.p0_a0_telem.reset_req_seq);
    assert(rig.p0_a0_telem.hook_calls == 2u);
    assert(rig.p0_a0_telem.unique_fids == 1u);
    printf("[PASS] P0-6: 'P0A0' single-writer telemetry (dedup 2->1, ss_disagree=0, cpu1_lock_commits=%u, reset_ack=%u)\n",
           rig.p0_mbox.telem_reserved[2], rig.p0_a0_telem.reset_ack_seq);

    /* P0-7 (Module B): Sensitivity-linked threshold full sync (Strict <-> Standard <-> Loose <-> Override) */
    {
        volatile Z8AiUiState *ui_b = &g_hw.ai_ui;
        /* Exit P0-5 override first */
        rig.p0_mbox.cfg_enable_mask = 0u;
        rig.p0_mbox.cfg_gen++;

        /* 1. Strict mode -> 17695 / 12780 / 15073 */
        ui_b->fp_sensitivity = Z8_FP_SENS_STRICT;
        g_hw.fp_state.sim_thresh_q15 = 17695;
        g_hw.fp_state.margin_q15     = 3277;
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 2, 30u, 110, 128, 56, 56, 2, 1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->p0_reid.cfg.t_lock_q15  == 17695);
        assert(ctx->p0_reid.cfg.t_track_q15 == 12780);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == 15073);
        assert(ctx->p0_reid.cfg.margin_q15  == 3277);

        /* 2. Switch back to Standard -> zero residual Strict thresholds! */
        ui_b->fp_sensitivity = Z8_FP_SENS_STANDARD;
        g_hw.fp_state.sim_thresh_q15 = Z8_FP_DEFAULT_SIM_THRESH_Q15;
        g_hw.fp_state.margin_q15     = Z8_FP_DEFAULT_MARGIN_Q15;
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 2, 30u, 110, 128, 56, 56, 2, 1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->p0_reid.cfg.t_lock_q15  == P0_DEF_T_LOCK_Q15);
        assert(ctx->p0_reid.cfg.t_track_q15 == P0_DEF_T_TRACK_Q15);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == P0_DEF_T_REACQ_Q15);
        assert(ctx->p0_reid.cfg.margin_q15  == Z8_FP_DEFAULT_MARGIN_Q15);

        /* 3. Loose mode -> 13107 / 11796 / 13107 (t_reacq clamped <= t_lock) */
        ui_b->fp_sensitivity = Z8_FP_SENS_LOOSE;
        g_hw.fp_state.sim_thresh_q15 = 13107;
        g_hw.fp_state.margin_q15     = 1966;
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 2, 30u, 110, 128, 56, 56, 2, 1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->p0_reid.cfg.t_lock_q15  == 13107);
        assert(ctx->p0_reid.cfg.t_track_q15 == 11796);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == 13107);

        /* 4. External override -> clear override -> cleanly restores active UI sensitivity (Strict) */
        rig.p0_mbox.cfg.t_lock_q15  = 16200;
        rig.p0_mbox.cfg.t_track_q15 = 12300;
        rig.p0_mbox.cfg.t_reacq_q15 = 14800;
        rig.p0_mbox.cfg_enable_mask = Z8_P0_REID_CFG_EN_OVERRIDE;
        rig.p0_mbox.cfg_gen++;
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 2, 30u, 110, 128, 56, 56, 2, 1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->p0_reid.cfg.t_lock_q15  == 16200);
        assert(ctx->p0_reid.cfg.t_track_q15 == 12300);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == 14800);

        ui_b->fp_sensitivity = Z8_FP_SENS_STRICT;
        g_hw.fp_state.sim_thresh_q15 = 17695;
        rig.p0_mbox.cfg_enable_mask = 0u;
        rig.p0_mbox.cfg_gen++;
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 2, 30u, 110, 128, 56, 56, 2, 1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->p0_reid.cfg.t_lock_q15  == 17695);
        assert(ctx->p0_reid.cfg.t_track_q15 == 12780);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == 15073);

        ui_b->fp_sensitivity = Z8_FP_SENS_STANDARD;
        g_hw.fp_state.sim_thresh_q15 = Z8_FP_DEFAULT_SIM_THRESH_Q15;
        g_hw.fp_state.margin_q15     = Z8_FP_DEFAULT_MARGIN_Q15;
        printf("[PASS] P0-7 (Module B): Strict/Standard/Loose/Override full sync & zero-residual restore\n");
    }

    /* fn_blob is owned by hw463_heap_alloc -> freed cleanly by hw463_free_all() */
    hw463_free_all();
}

static p0_face_obs_t make_fsm_obs(int32_t gid, uint16_t gen16, int16_t cx, int16_t cy,
                                  int16_t fused, int16_t fn_sim, int16_t a1a_sim,
                                  int8_t person, uint8_t has_probe, uint32_t fid, uint64_t ts) {
    p0_face_obs_t o;
    memset(&o, 0, sizeof(o));
    o.gid            = gid;
    o.gen16          = gen16;
    o.cv_cx          = cx;
    o.cv_cy          = cy;
    o.cv_w           = 48;
    o.cv_h           = 48;
    o.lv_w           = 128;
    o.lv_h           = 128;
    o.iod_lv_px      = 40;
    o.fused_sim_q15  = fused;
    o.second_sim_q15 = P0_REID_SIM_INVALID;
    o.fn_sim_q15     = fn_sim;
    o.a1a_sim_q15    = a1a_sim;
    o.top_person     = person;
    o.prio_rank      = 0u;
    o.has_probe      = has_probe;
    o.a1a_checked    = (a1a_sim > P0_REID_SIM_INVALID) ? 1u : 0u;
    o.has_5pt_align  = 1u;
    o.probe_fid      = fid;
    o.probe_ts_us    = ts;
    return o;
}

static void setup_conflict_pause_fsm(p0_reid_fsm_ctx_t *fsm, uint64_t *now_io, uint32_t *fid_io) {
    p0_reid_fsm_init(fsm, NULL);
    p0_tick_out_t out;
    p0_face_obs_t faces[2];
    /* Lock VIP on gid=1, gen=10 at cx=100 */
    *now_io += 33000ULL; (*fid_io)++;
    faces[0] = make_fsm_obs(1, 10u, 100, 128, 26000, 26000, 26000, 0, 1u, *fid_io, *now_io);
    p0_tick_in_t in = { *now_io, *fid_io, 1024u, 384u, P0_GYRO_STATIC, 1u, 0u, 0u, faces, NULL };
    p0_reid_fsm_step(fsm, &in, &out);
    assert(out.state == (uint8_t)P0_STATE_LOCKED && out.active_gid == 1);
    assert(fsm->active_gen_valid == 1u && fsm->active_gen16 == 10u);
    /* Force crossing tie -> enters CONFLICT_PAUSE with last_vip_gid=1, active_gen16=10, shadow at cx=100 */
    for (int k = 0; k < 3 && fsm->state != (uint8_t)P0_STATE_CONFLICT_PAUSE; ++k) {
        *now_io += 33000ULL; (*fid_io)++;
        faces[0] = make_fsm_obs(1, 10u, 100, 128, 22000, 22000, 22000, 0, 1u, *fid_io, *now_io);
        faces[1] = make_fsm_obs(2, 20u, 112, 128, 21800, 21800, 21800, 0, 1u, *fid_io, *now_io);
        in.now_us = *now_io; in.frame_id = *fid_io; in.face_count = 2u;
        p0_reid_fsm_step(fsm, &in, &out);
    }
    assert(fsm->state == (uint8_t)P0_STATE_CONFLICT_PAUSE);
    assert(fsm->last_vip_gid == 1 && fsm->active_gen16 == 10u && fsm->shadow.valid == 1u);
}

static void test_module_a_conflict_pause_hardening(void) {
    p0_reid_fsm_ctx_t fsm;
    p0_tick_out_t out;
    p0_face_obs_t faces[2];
    uint64_t now = 1000000ULL;
    uint32_t fid = 100u;

    /* A1: Distant stranger at t_reacq (0.44 < t_lock 0.46) when original VIP vanishes -> MUST NOT lock */
    setup_conflict_pause_fsm(&fsm, &now, &fid);
    now += 33000ULL; fid++;
    faces[0] = make_fsm_obs(4, 40u, 320, 128, 14418, 14418, 14418, 0, 1u, fid, now);
    p0_tick_in_t in = { now, fid, 1024u, 384u, P0_GYRO_STATIC, 1u, 0u, 0u, faces, NULL };
    p0_reid_fsm_step(&fsm, &in, &out);
    assert(out.state != (uint8_t)P0_STATE_LOCKED && out.blue_box_authorized == 0u);

    /* A2: Distant candidate >= t_lock (0.50) requires 2 INDEPENDENT probes (cached reads never advance streak) */
    setup_conflict_pause_fsm(&fsm, &now, &fid);
    now += 33000ULL; fid++;
    faces[0] = make_fsm_obs(4, 40u, 320, 128, 16384, 16384, 16384, 0, 1u, fid, now);
    in.now_us = now; in.frame_id = fid; in.face_count = 1u;
    p0_reid_fsm_step(&fsm, &in, &out);
    assert(out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE && fsm.pend_streak == 1u);
    /* Two cached (has_probe=0) reads must NOT advance pend_streak or lock! */
    for (int k = 0; k < 2; ++k) {
        now += 33000ULL; fid++;
        faces[0] = make_fsm_obs(4, 40u, 320, 128, 16384, 16384, 16384, 0, 0u, fid - 1u, now - 33000ULL);
        in.now_us = now; in.frame_id = fid;
        p0_reid_fsm_step(&fsm, &in, &out);
        assert(out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE && fsm.pend_streak == 1u);
    }
    /* Second independent probe -> now allowed to lock */
    now += 33000ULL; fid++;
    faces[0] = make_fsm_obs(4, 40u, 320, 128, 16384, 16384, 16384, 0, 1u, fid, now);
    in.now_us = now; in.frame_id = fid;
    p0_reid_fsm_step(&fsm, &in, &out);
    assert(out.state == (uint8_t)P0_STATE_LOCKED && out.active_gid == 4 && (out.out_flags & P0_OUT_FLAG_SWAPPED));

    /* A3: Quarantined bystander (high score but weak A1A -> not dual_strong) filtered BEFORE ranking,
     * so genuine VIP (gid=1, gen=10) at lower score recovers cleanly instead of being blocked by c1! */
    setup_conflict_pause_fsm(&fsm, &now, &fid);
    fsm.shadow.bystander_mask     |= (1u << 3u);
    fsm.shadow.quar_gen16[3]       = 50u;
    fsm.shadow.quar_valid_mask    |= (1u << 3u);
    now += 33000ULL; fid++;
    faces[0] = make_fsm_obs(3, 50u, 110, 128, 17200, 21000, 12000, 0, 1u, fid, now); /* quarantined, weak A1A */
    faces[1] = make_fsm_obs(1, 10u, 100, 128, 15200, 15200, 15200, 0, 1u, fid, now); /* genuine VIP */
    in.now_us = now; in.frame_id = fid; in.face_count = 2u;
    p0_reid_fsm_step(&fsm, &in, &out);
    assert(out.state == (uint8_t)P0_STATE_LOCKED && out.active_gid == 1);

    /* A4: GID recycling during CONFLICT_PAUSE (gid=1, gen=10 -> gen=11):
     * MUST NOT fast-reacquire on 1 probe, and MUST NOT anchor shadow to teleported recycled gid=1! */
    setup_conflict_pause_fsm(&fsm, &now, &fid);
    int16_t orig_pred_cx = (int16_t)(((int32_t)fsm.shadow.cx_q2 + 2) >> 2);
    now += 33000ULL; fid++;
    faces[0] = make_fsm_obs(1, 11u, 320, 128, 14500, 14500, 14500, 0, 1u, fid, now);
    in.now_us = now; in.frame_id = fid; in.face_count = 1u;
    p0_reid_fsm_step(&fsm, &in, &out);
    assert(out.state != (uint8_t)P0_STATE_LOCKED);
    assert((((int32_t)fsm.shadow.cx_q2 + 2) >> 2) < orig_pred_cx + 30); /* shadow not anchored to cx=320 */
    /* Recycled gid=1 near pred (cx=100) still requires >= 2 independent probes (never 1-frame original restore) */
    setup_conflict_pause_fsm(&fsm, &now, &fid);
    now += 33000ULL; fid++;
    faces[0] = make_fsm_obs(1, 11u, 100, 128, 14500, 14500, 14500, 0, 1u, fid, now);
    in.now_us = now; in.frame_id = fid; in.face_count = 1u;
    p0_reid_fsm_step(&fsm, &in, &out);
    assert(out.state == (uint8_t)P0_STATE_CONFLICT_PAUSE && fsm.pend_streak == 1u);

    /* A5: Invalid shadow (post-PAN) forbids position-relaxed t_reacq for new GID (requires t_lock) */
    setup_conflict_pause_fsm(&fsm, &now, &fid);
    now += 33000ULL; fid++;
    faces[0] = make_fsm_obs(5, 60u, 100, 128, 14500, 14500, 14500, 0, 1u, fid, now);
    in.now_us = now; in.frame_id = fid; in.gyro_state = P0_GYRO_PAN; in.face_count = 1u;
    p0_reid_fsm_step(&fsm, &in, &out);
    assert(fsm.shadow.valid == 0u);
    assert(out.state != (uint8_t)P0_STATE_LOCKED && out.blue_box_authorized == 0u);

    printf("[PASS] P0-8 (Module A): CONFLICT_PAUSE distant/quarantine/gen16-recycle/cached-probe/no-shadow guards\n");
}

extern int z8_test_dv_overlay(void *);
extern void z8_ai_bluebox_set_host_route_c(const z8_subject_db_t *, const z8_fp_dv_mbox_t *, int32_t, int32_t);

extern void z8_ai_bluebox_set_host_af_area(uint32_t, uint32_t);
extern void z8_ai_bluebox_set_host_rot_mode(uint8_t);
extern void z8_ai_bluebox_set_host_open_gate(uint8_t);
extern void z8_fp_plane3_box_recolor_apply(void *, uint8_t *, uint32_t *, uint32_t *, uint32_t *);
extern void z8_fp_plane3_arrow_recolor_apply(void *, uint8_t *, uint8_t *);
extern void z8_fp_plane3_box_recolor_restore(void *, const uint8_t *, uint32_t, uint32_t);

static void check_wide_draw(uint32_t mode, uint32_t slot, uint32_t width,
                            uint32_t color, uint32_t expected) {
    uint32_t frame[0x248/4] = { [0]=mode, [3]=(512u<<16)|768u, [8]=slot+1 };
    uint32_t boxes[12] = {0}, old_frame[0x248/4], old_boxes[12];
    uint32_t *base = mode == 7 ? frame + 14 : boxes;
    uintptr_t arr = (uintptr_t)boxes;
    memcpy(frame+6, &arr, sizeof(arr));
    uint32_t *r = base + slot*4;
    r[0] = width;
    r[1] = (200u << 16) | 328u;
    r[2] = (112u << 16) | 112u;
    r[3] = color;
    if (slot) {
        memcpy(base, r, 16); /* overlapping area, then empty XY/WH delimiter */
        base[3] = 7;
        base[7] = 0xAB00u; /* unrelated record must survive restore intact */
    }
    uint32_t arrows[17] = { [0]=1, [9]=7 };
    uintptr_t arrow_addr = (uintptr_t)arrows;
    memcpy(frame+10, &arrow_addr, sizeof(arrow_addr));
    memcpy(old_frame, frame, sizeof(frame));
    memcpy(old_boxes, boxes, sizeof(boxes));
    assert(!z8_test_dv_overlay(frame));
    uint32_t n, inl, changed;
    uint8_t saved[32];
    z8_fp_plane3_box_recolor_apply(frame, saved, &n, &inl, &changed);
    assert(changed == (color != expected));
    assert(r[3] == expected);
    if (slot) assert(base[3] == 7);
    if (changed) {
        uint8_t arrows_saved[4], mask;
        z8_fp_plane3_arrow_recolor_apply(frame, arrows_saved, &mask);
        assert(mask == 0 && arrows[9] == 7);
        z8_fp_plane3_box_recolor_restore(frame, saved, n, inl);
    }
    assert(!memcmp(frame, old_frame, sizeof(frame)));
    assert(!memcmp(boxes, old_boxes, sizeof(boxes)));
}

static void test_wide_plane3(void) {
    const unsigned areas[] = { Z8_SETDB_AF_AREA_WIDE_S, Z8_SETDB_AF_AREA_WIDE_L,
                               Z8_SETDB_AF_AREA_WIDE_C1, Z8_SETDB_AF_AREA_WIDE_C2 };
    hw463_reset(640,426);
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    hw463_add_face(0, 0, 10, 192, 128, 56, 56, 0, 0);
    g_hw.subject_db.frame_id = 100;
    g_hw.fp_state.hyst_active_gid = 0;
    volatile Z8AiUiState *u = z8_ai_ui_state();
    u->fp_blue_box_on = 1;
    u->fp_active_vip_gid = 0;
    u->fp_active_vip_rank = 1;
    z8_fp_dv_mbox_t dv = { .magic=Z8_FP_DV_MBOX_MAGIC, .active=1, .frame_id=100,
        .ts_us=z8_ai_host_now_us, .cx=300, .cy=120, .w=36, .h=36 };
    z8_ai_bluebox_set_host_route_c(&g_hw.subject_db, &dv, 384, 256);
    for (unsigned i=0; i<4; ++i) for (unsigned held=0; held<2; ++held)
    for (unsigned subject=1; subject<=2; ++subject) {
        z8_ai_bluebox_set_host_af_area(areas[i], subject);
        u->af_reserved[Z8_AI_AF_RES_LV_AF_HELD] = held;
        for (unsigned k=0; k<8; ++k) {
            dv.miss_streak = k & 1;
            u->fp_active_vip_blue = (k >> 1) & 1;
            check_wide_draw(4, 0, 2, 6, 6);
            check_wide_draw(5, 0, 2, 7, 7);
            check_wide_draw(3, 0, 2, 7, 7);
            check_wide_draw(6, 0, 2, 6, 6);
            check_wide_draw(7, 0, 2, 6, 6);
            check_wide_draw(7, 2, 2, 26, 26);
            check_wide_draw(3, 0, 2, 1, 1);
            check_wide_draw(2, 0, 2, 20, 20);
        }
        check_wide_draw(2, 0, 0, 6, 6);
        check_wide_draw(3, 0, 60, 6, 6);
        check_wide_draw(2, 0, 2, 6, 11);
        check_wide_draw(3, 0, 2, 25, 30);
        check_wide_draw(7, 2, 2, 6, 11);
        check_wide_draw(7, 2, 2, 2, 2);
    }
    dv.miss_streak = 0;
    z8_ai_bluebox_set_host_af_area(Z8_SETDB_AF_AREA_3D, 2);
    uint32_t frame[24] = { [0]=7, [3]=(512u<<16)|768u, [8]=1 };
    assert(!z8_test_dv_overlay(frame));
    z8_ai_bluebox_set_host_af_area(Z8_SETDB_AF_AREA_AUTO, 2);
    assert(z8_test_dv_overlay(frame));
    z8_ai_ui_reset_dormant();
    puts("[PASS] Wide S/L/C1/C2 idle + AF held: area, red and fill protected, VIP outline retained");
}

static void test_dv_cut(void) {
    hw463_reset(640u, 426u);
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    z8_ai_ui_state()->fp_blue_box_on = 1;
    uint32_t frame[24] = { [0]=7, [3]=(512u<<16)|768u, [8]=1 };
    uint32_t before[24];
    memcpy(before, frame, sizeof(frame));
    g_hw.subject_db.frame_id = 100;
    z8_fp_dv_mbox_t dv = { .magic=Z8_FP_DV_MBOX_MAGIC, .active=1, .frame_id=100,
        .ts_us=z8_ai_host_now_us, .cx=300, .cy=120, .w=36, .h=36 };
    z8_ai_bluebox_set_host_route_c(&g_hw.subject_db, &dv, 384, 256);
    assert(z8_test_dv_overlay(frame));
    assert(af_packet_primary(&dv, Z8_SW_CMD_AUTO_KEEP) == 30);
    assert(!memcmp(frame, before, sizeof(frame)));
    dv.miss_streak = 1;
    assert(af_packet_primary(&dv, Z8_SW_CMD_AUTO_KEEP) == 0);
    assert(!z8_test_dv_overlay(frame));
    dv.miss_streak = 0;
    dv.frame_id -= 3;
    assert(af_packet_primary(&dv, Z8_SW_CMD_AUTO_KEEP) == 0);
    assert(!z8_test_dv_overlay(frame));
    dv.frame_id += 3;
    dv.ts_us -= 200000;
    assert(!z8_test_dv_overlay(frame));
    z8_ai_bluebox_set_host_route_c(NULL, NULL, 384, 256);
    puts("[PASS] Direct-Vision overlay restore, miss, age and frozen frame rejection");
}

static void test_j10_video_c2_hooks(void) {
    Z8C2VideoState c2v;
    z8_nf_ctrl_view_t ctrl;
    z8_faceprio_state_t fp;
    Z8AiHubState hub;
    Z8AiResGuardState rg;
    memset(&c2v, 0, sizeof(c2v));
    memset(&ctrl, 0, sizeof(ctrl));
    memset(&fp, 0, sizeof(fp));
    memset(&hub, 0, sizeof(hub));
    memset(&rg, 0, sizeof(rg));

    ctrl.magic = Z8_NF_CTRL_MAGIC;
    ctrl.safe_bypass = 0u;
    ctrl.enabled_mask = Z8_NF_MOD_FACEPRIO;
    fp.magic = Z8_FACEPRIO_STATE_MAGIC;
    fp.mode = Z8_FP_MODE_REID;
    hub.magic = Z8_AI_HUB_MAGIC;
    hub.loader_state = Z8_AI_LDR_IDLE;
    rg.magic = Z8_AI_RES_GUARD_MAGIC;

    z8_c2_video_env_t env = {
        .c2v = &c2v, .ctrl = &ctrl, .fp = &fp, .hub = &hub, .rg = &rg,
        .standby_quiesce = 0u, .vid_subj = 2u /* People */,
        .c2_state = 0u, .fw2 = 1u, .fault = 0u, .mb_idle = 1u, ._pad = 0u
    };

    /* 1. Photo passthrough: Hook 2 returns stock_ret untouched & never clears cv_applied */
    uint8_t applied = 1u;
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x206u, &applied, 0u, 1u) == 1u);
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x212u, &applied, 0u, 0u) == 0u);
    assert(applied == 1u);

    /* 2. Video + VIP ON + People/Auto: Hook 1 keeps Core 2 ON (returns 1 -> StartCore(2)),
     *    and Hook 2 ALWAYS masks pol_flg to 0 even when stock_ret==1 (Slot 31/32 blocked!). */
    assert(z8_c2_video_eval_hook1_with_env(&env) == 1);
    assert(c2v.magic == Z8_C2_VIDEO_MAGIC && c2v.hook1_start_core == 1u && c2v.transition_cd == 15u);
    env.vid_subj = 1u; /* Auto */
    assert(z8_c2_video_eval_hook1_with_env(&env) == 1);
    assert(c2v.hook1_start_core == 2u);
    env.c2_state = 2u;
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 0u, 1u) == 0u);
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x221u, &applied, 0u, 1u) == 0u);
    assert(applied == 1u && c2v.hook2_video_frames == 2u);

    /* 3. Hook 1 busy defer when Core 2 is ON and Slot 35 / CORE2_HW reader is active */
    fp.mode = Z8_FP_MODE_OFF;
    rg.c2_active_slot35_seq = 7u;
    assert(z8_c2_video_eval_hook1_with_env(&env) == -1);
    assert(c2v.hook1_busy_defers == 1u);
    rg.c2_active_slot35_seq = 0u;
    env.mb_idle = 0u;
    assert(z8_c2_video_eval_hook1_with_env(&env) == -1);
    assert(c2v.hook1_busy_defers == 2u);
    env.mb_idle = 1u;

    /* 4. Hook 1 poweroff for VIP OFF, Birds (6), SAFE.FLAG, standby, breaker */
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    assert(c2v.hook1_poweroff_core == 1u);
    fp.mode = Z8_FP_MODE_REID;
    env.vid_subj = 6u; /* Birds */
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    env.vid_subj = 2u;
    ctrl.safe_bypass = 1u;
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    ctrl.safe_bypass = 0u;
    env.standby_quiesce = 1u;
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    env.standby_quiesce = 0u;
    hub.router_breaker_tripped = 1u;
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    hub.router_breaker_tripped = 0u;
    assert(c2v.hook1_poweroff_core == 5u);

    /* 5. Hook 2 dynamic wake (VIP OFF->ON while already in Video):
     *    blocked during transition_cd, slot29_busy==1, or c2_state==1; triggers once clear! */
    c2v.transition_cd = 1u;
    env.c2_state = 0u;
    applied = 1u;
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 0u, 1u) == 0u);
    assert(applied == 1u && c2v.transition_cd == 0u);
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 1u /* s29 busy */, 1u) == 0u);
    assert(applied == 1u);
    env.c2_state = 1u; /* booting */
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 0u, 1u) == 0u);
    assert(applied == 1u);
    env.c2_state = 0u;
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 0u, 1u) == 0u);
    assert(applied == 0u && c2v.hook2_wake_triggers == 1u && c2v.transition_cd == 15u);

    /* 6. Hook 2 dynamic sleep (VIP ON->OFF while in Video):
     *    requires 4 consecutive idle frames & refuses while CORE2_HW reader is active! */
    c2v.transition_cd = 0u;
    applied = 1u;
    env.c2_state = 2u;
    fp.mode = Z8_FP_MODE_OFF;
    rg.owner_lease[Z8_AI_OWN_C2_DISPATCH] = 1u;
    rg.owner_rflags[Z8_AI_OWN_C2_DISPATCH] = Z8_AI_RFLAG_CORE2_HW;
    for (unsigned k = 0; k < 6u; ++k) {
        assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 0u, 1u) == 0u);
        assert(applied == 1u && c2v.off_idle_streak == 0u);
    }
    rg.owner_lease[Z8_AI_OWN_C2_DISPATCH] = 0u;
    for (unsigned k = 1; k <= 3u; ++k) {
        assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 0u, 1u) == 0u);
        assert(applied == 1u && c2v.off_idle_streak == k);
    }
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 0u, 1u) == 0u);
    assert(applied == 0u && c2v.hook2_sleep_triggers == 1u && c2v.off_idle_streak == 0u);

    /* 7. SAFE.FLAG passthrough in Hook 2: zero DRAM writes to cv_applied */
    applied = 1u;
    env.c2_state = 0u;
    ctrl.safe_bypass = 1u;
    assert(z8_c2_video_eval_hook2_with_env(&env, 0x217u, &applied, 0u, 0u) == 0u);
    assert(applied == 1u);

    /* 8. 04.71.k4 Video People Core 2 HD (FACE_C2 + BODYNP) keeps Core 2 ON even when VIP=OFF,
     *    strictly when Video Subject Detection == People (2) and c2_hd_mode in {Auto, People}! */
    ctrl.safe_bypass = 0u;
    fp.mode = Z8_FP_MODE_OFF;
    env.c2_state = 0u;
    env.vid_subj = 2u; /* People */
    ctrl.reserved[2] = Z8_AF_C2_AUTO;
    assert(z8_c2_video_eval_hook1_with_env(&env) == 1);
    ctrl.reserved[2] = Z8_AF_C2_PEOPLE;
    assert(z8_c2_video_eval_hook1_with_env(&env) == 1);
    /* Non-People Video subjects (Auto=1, Birds=6) and Photo-only modes (retired=2, Auto480=4) stay OFF! */
    env.vid_subj = 1u; /* Auto */
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    env.vid_subj = 6u; /* Birds */
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    env.vid_subj = 2u; /* People */
    ctrl.reserved[2] = Z8_AF_C2_RETIRED;
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    ctrl.reserved[2] = Z8_AF_C2_AUTO480;
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    /* Safe bypass still overrides Video People Core 2 HD */
    ctrl.reserved[2] = Z8_AF_C2_PEOPLE;
    ctrl.safe_bypass = 1u;
    assert(z8_c2_video_eval_hook1_with_env(&env) == 0);
    puts("[PASS] j10+k4 Video Core 2 ROM hooks (VIP + Video People FACE_C2/BODYNP + Slot31-32 mask + safe bypass)");
}

static void test_video_reid(void) {
    hw463_reset(640,360);
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    z8_ai_ui_state()->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON] = 1u;
    g_hw.photo_video_sw=1;
    g_hw.backend_override=Z8_FACE_BACKEND_NEUPRO_XL;
    z8_fp_worker_ctx_t *ctx=fp_worker_ctx_get(0);
    uint32_t size=0;
    uint8_t *fn=hw463_build_synth_facenp_v3(16,0,&size);
    hw463_mount_models(fn,size,0x50300001u,1,1);
    int8_t vf[128],va[64];
    hw463_make_unit_vec(vf,128,0,127,1,0);
    hw463_make_unit_vec(va,64,2,127,3,0);
    seed_p0_vip_gallery(ctx,0x50300001u,vf,va);
    hw463_make_unit_vec(g_hw.fn_v3_embed[1],128,0,127,5,0);
    hw463_make_unit_vec(g_hw.a1a_embed[1],64,2,127,6,0);

    /* Phase 1 (i=0..3): Core 2 OFF -> clean j9 pure-A1A fallback (0 FACENP runs, 0.420 threshold) */
    for (unsigned i=0; i<4; ++i) {
        g_hw.hub.router_core2_state = 0u;
        fp_test_recording = 0;
        uint32_t fn_before = ctx->facenp_runs;
        hw463_advance_tick(130000,0);
        clear_db_groups();
        hw463_add_face(0,1,20,120,108,56,56,1,1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->facenp_runs == fn_before);
        if (i==3) {
            assert(ctx->a1a_runs > 0u);
            assert(ctx->p0_reid.cfg.t_lock_q15 == 13762);
        }
    }

    /* Phase 2 (i=4..11): Core 2 LIVE in Video Preview -> Photo-cadence FACENP V3 + A1A EVERY tick!
     * Keep 2 valid in-frame faces (VIP gid=1 @ x=120, bystander gid=2 @ x=280) so rank0_steady=0
     * and 40 ms cadence exercises full Photo speed. */
    hw463_make_unit_vec(g_hw.fn_v3_embed[2],128,40,127,41,0);
    hw463_make_unit_vec(g_hw.a1a_embed[2],64,20,127,21,0);
    uint32_t fn_preview_start = ctx->facenp_runs;
    for (unsigned i=4; i<12; ++i) {
        g_hw.hub.router_core2_state = 2u;
        fp_test_recording = 0;
        uint32_t fn_before = ctx->facenp_runs;
        hw463_advance_tick(40000,0);
        clear_db_groups();
        hw463_add_face(0,1,20,120,108,56,56,1,1);
        hw463_add_face(1,2,20,280,108,56,56,2,1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->facenp_runs > fn_before);
        assert(ctx->p0_reid.cfg.t_lock_q15 == 15073);
    }
    assert((ctx->facenp_runs - fn_preview_start) >= 8u);

    /* Phase 3 (i=12..19): Core 2 LIVE during Video REC -> STILL runs FACENP V3 + A1A at 40 ms
     * (< 100 ms old recording floor!), publishes cleanly, and keeps auto_learn strictly OFF! */
    uint32_t fn_rec_start = ctx->facenp_runs;
    for (unsigned i=12; i<20; ++i) {
        g_hw.hub.router_core2_state = 2u;
        fp_test_recording = 1;
        uint32_t fn_before = ctx->facenp_runs;
        hw463_advance_tick(40000,0);
        clear_db_groups();
        hw463_add_face(0,1,20,120,108,56,56,1,1);
        hw463_add_face(1,2,20,280,108,56,56,2,1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->facenp_runs > fn_before);
        assert(ctx->p0_reid.cfg.t_lock_q15 == 15073);
        assert(ctx->learn_streak_cnt == 0u);
    }
    assert((ctx->facenp_runs - fn_rec_start) >= 8u);
    assert(ctx->p0_reid.state == (uint8_t)P0_STATE_LOCKED && ctx->p0_reid.active_gid == 1);
    assert(w_p0_reid_mbox()->out.active_gid == 1 && w_p0_reid_mbox()->out.blue_box_authorized == 1u);

    /* Phase 4: 16:9 bounded scout recovery (with Core 2 OFF fallback + REC) */
    g_hw.hub.router_core2_state = 0u;
    fp_clear_dv_mbox(w_dv_mbox());
    hw463_advance_tick(500000,0);
    clear_db_groups();
    z8_faceprio_cpu1_worker_tick();
    assert(ctx->dv_last_scout_us && ctx->rois[4].roi_step==5);
    uint64_t scout = ctx->dv_last_scout_us;
    hw463_advance_tick(2100000,0);
    clear_db_groups();
    z8_faceprio_cpu1_worker_tick();
    assert(ctx->dv_last_scout_us==scout && !ctx->dv_prop_count);
    fp_test_recording = 0;
    hw463_free_all();
    puts("[PASS] j10 Video ReID: Core 2 OFF pure-A1A fallback, Preview & REC Photo-cadence FACENP V3 + A1A, 0 REC auto-learn");
}

static void test_portrait_live_rotation_and_unrot_cv(void) {
    int8_t vip_fn[128], vip_a1a[64];
    hw463_make_unit_vec(vip_fn, 128u, 0u, 110, 1u, 63);
    hw463_make_unit_vec(vip_a1a, 64u, 2u, 110, 3u, 63);

    for (uint8_t rmode = 1u; rmode <= 2u; ++rmode) {
        hw463_reset(640u, 426u);
        z8_ai_ui_reset_dormant();
        z8_ai_ui_ensure_init();
        z8_ai_ui_state()->fp_blue_box_on = 1u;

        z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
        assert(ctx != NULL);
        uint32_t fn_sz = 0u;
        uint8_t *fn_blob = hw463_build_synth_facenp_v3(16u, 0, &fn_sz);
        const uint32_t fn_fp = 0x50300010u + rmode;
        hw463_mount_models(fn_blob, fn_sz, fn_fp, 1, 1);
        seed_p0_vip_gallery(ctx, fn_fp, vip_fn, vip_a1a);
        for (int tg = 0; tg < (int)HW463_MAX_TAGS; ++tg) {
            memcpy(g_hw.fn_v3_embed[tg], vip_fn, 128u);
            memcpy(g_hw.a1a_embed[tg], vip_a1a, 64u);
        }

        hook_rig_t rig;
        init_hook_rig(&rig);
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 5, 50u, 192, 128, 36, 36, 0, 0);

        /* Override painted face region with vertical gradient along sensor X:
         * sensor +X half = bright (210), sensor -X half = dark (50).
         * After CCW90 (rot=2), sensor +X must land on upright TOP (v < roi_h/3).
         * After CW90  (rot=1), sensor -X must land on upright TOP (v < roi_h/3). */
        int32_t lv_fcx = 320;
        memset(g_hw.raw_y, 96, sizeof(g_hw.raw_y));
        memset(g_hw.raw_uv, 128, sizeof(g_hw.raw_uv));
        for (int32_t y = 100; y < 326; ++y) {
            for (int32_t x = 200; x < 440; ++x) {
                g_hw.raw_y[(size_t)y * 640u + (size_t)x] = (x >= lv_fcx) ? 210u : 50u;
            }
        }
        hw463_poison_cached();

        z8_faceprio_worker_set_host_rot_mode(rmode);
        z8_faceprio_cpu1_worker_tick();
        /* Rotated slot in ctx->rois[4] must have exact rot_mode and upright top polarity */
        assert(ctx->rois[4].rot_mode == rmode);
        assert(ctx->rois[4].roi_w >= 16u && ctx->rois[4].roi_h >= 16u);
        uint32_t top_sum = 0u, bot_sum = 0u, cnt = 0u;
        uint32_t rw = ctx->rois[4].roi_w, rh = ctx->rois[4].roi_h;
        for (uint32_t u = rw / 4u; u < (rw * 3u) / 4u; ++u) {
            top_sum += ctx->rois[4].y_buf[(rh / 6u) * rw + u];
            bot_sum += ctx->rois[4].y_buf[((rh * 5u) / 6u) * rw + u];
            cnt++;
        }
        assert(cnt > 0u);
        if (rmode == 2u) {
            assert(top_sum > bot_sum); /* EXIF 8: sensor +X (210) -> upright top */
        } else {
            assert(top_sum < bot_sum); /* EXIF 6: sensor -X (50)  -> upright top */
        }
        /* Unrotated CV face & eye coords in cand_cache must reflect true portrait axis in raw CV space */
        const fp_cand_cache_entry_t *ce = &ctx->t463.cand_cache[0];
        assert(ce->valid == 1u && ce->gid == 5 && ce->dv_has_eye == 1u);
        if (rmode == 2u) {
            assert(ce->dv_eye_cx > ce->cv_cx); /* upright eyes at top -> sensor +X in CV */
        } else {
            assert(ce->dv_eye_cx < ce->cv_cx); /* upright eyes at top -> sensor -X in CV */
        }
        assert(ce->cv_cx >= 160 && ce->cv_cx <= 224);
        assert(ce->cv_cy >= 100 && ce->cv_cy <= 156);
    }
    z8_faceprio_worker_set_host_rot_mode(0u);
    puts("[PASS] Portrait live rot_mode=1/2 NV12 rotation polarity & CV landmark inverse mapping");
}

static void test_portrait_fallback_edges(void) {
    z8_face_coord_cfg_t cfg;
    assert(z8_face_coord_init(&cfg, 384, 256, 1280, 852, 0, 0));
    z8_fp_roi_slot_t in = {0}, rot = {0};
    in.roi_w = 60; in.roi_h = 56;
    in.roi_rx0 = 400; in.roi_ry0 = 180;
    for (int step = 1; step <= 8; ++step) {
        in.roi_step = step;
        for (int edge = 0; edge < 2; ++edge) {
            in.local_req.x0 = edge ? 0 : 10;
            in.local_req.x1 = edge ? 60 : 49;
            in.local_req.y0 = edge ? 0 : 8;
            in.local_req.y1 = edge ? 56 : 48;
            for (uint8_t m = 1; m <= 2; ++m) {
                assert(fp_enroll_rotate_nv12_slot(&in, &rot, m));
                int16_t cx, cy, w, h, x, y, u, v;
                uint8_t eye;
                fp_slot_to_cv_face_eye(&rot, &cfg, 0, NULL, NULL, 0, NULL,
                                       &cx, &cy, &w, &h, &eye, &x, &y, &u, &v);
                int32_t x0, y0, x1, y1;
                fp_lv_q12_to_cv(&cfg, (400LL + step * in.local_req.x0) << 12,
                                (180LL + step * in.local_req.y0) << 12, &x0, &y0);
                fp_lv_q12_to_cv(&cfg, (400LL + step * in.local_req.x1) << 12,
                                (180LL + step * in.local_req.y1) << 12, &x1, &y1);
                int32_t bw = fp_clamp_i32(x1 - x0, 16, cfg.cv_w >> 1);
                assert(!eye && w == bw && h == fp_clamp_i32(y1 - y0, 16, cfg.cv_h >> 1));
                assert(cx == (x0 + x1) / 2 + (m == 1 ? 1 : -1) * ((bw * 14) / 100));
                assert(cy == (y0 + y1) / 2);
            }
        }
    }
    puts("[PASS] Portrait fallback ROI edges, both rotations and steps 1..8");
}

static void test_loose_cold_acquisition(void) {
    hw463_reset(640u, 426u);
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    g_hw.fp_state.sim_thresh_q15 = 13107;
    g_hw.fp_state.margin_q15 = 1966;
    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
    assert(ctx);
    uint32_t sz = 0;
    uint8_t *blob = hw463_build_synth_facenp_v3(16u, 0, &sz);
    hw463_mount_models(blob, sz, 0x50300001u, 1, 1);
    int8_t fn[128], aux[64];
    hw463_make_unit_vec(fn, 128u, 0u, 127, 1u, 0);
    hw463_make_unit_vec(aux, 64u, 2u, 127, 3u, 0);
    seed_p0_vip_gallery(ctx, 0x50300001u, fn, aux);
    hook_rig_t rig;
    init_hook_rig(&rig);
    hw463_make_unit_vec(g_hw.fn_v3_embed[0], 128u, 0u, 53, 5u, 115);
    hw463_make_unit_vec(g_hw.a1a_embed[0], 64u, 2u, 53, 6u, 115);
    g_hw.ai_ui.fp_sensitivity = Z8_FP_SENS_LOOSE;
    ctx->p0_reid.cfg.t_lock_q15 = 13107;
    assert(fp_acquire_dual_floor(ctx, 0, 15072, 13107, 9830) == 15073);
    assert(fp_acquire_dual_floor(ctx, 0, 15073, 13107, 9830) == 9830);
    assert(fp_acquire_dual_floor(ctx, 0, 14000, 15073, 11796) == 11796);
    assert(fp_acquire_dual_floor(ctx, 0, 14000, 17695, 13762) == 13762);
    ctx->gallery_v2.persons[0].custom_thresh_q15 = 13500;
    assert(fp_acquire_dual_floor(ctx, 0, 14000, 13107, 9830) == 9830);
    ctx->gallery_v2.persons[0].custom_thresh_q15 = 0;
    ctx->p0_reid.cfg.t_lock_q15 = 14000;
    assert(fp_acquire_dual_floor(ctx, 0, 14000, 13107, 9830) == 9830);
    ctx->p0_reid.cfg.t_lock_q15 = 13107;
    /* Both scores near 0.42 for repeated ticks, then strong A1A only,
     * then the same weak pair must sustain an existing lock. */
    for (int tick = 0; tick < 18; ++tick) {
        if (tick == 6) memcpy(g_hw.a1a_embed[0], aux, sizeof(aux));
        if (tick == 12) hw463_make_unit_vec(g_hw.a1a_embed[0], 64u, 2u, 53, 6u, 115);
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 0, 10u, 192, 128, 56, 56, 0, 1);
        z8_faceprio_cpu1_worker_tick();
        if (tick < 6) {
            assert(ctx->p0_reid.state == P0_STATE_UNLOCKED);
            assert(!rig.p0_mbox.out.blue_box_authorized);
        }
        if (tick == 5) assert(ctx->t463.telem_a1a_vetoes > 0);
        if (tick >= 11) {
            assert(ctx->p0_reid.state == P0_STATE_LOCKED);
            assert(rig.p0_mbox.out.active_gid == 0);
        }
    }
    hw463_free_all();
    puts("[PASS] Loose dual verification rejects repeated weak acquisition, preserves hold");
}

static void test_rescue_rotation(void) {
    z8_face_geom_result_t g = {0};
    g.face_lv.x0 = g.face_lv.y0 = 100;
    g.face_lv.x1 = g.face_lv.y1 = 200;
    assert(z8_face_resolve_rotation(1, &g, 175, 125, 175, 175) == 1);
    assert(z8_face_resolve_rotation(2, &g, 125, 125, 125, 175) == 2);
    assert(z8_face_resolve_rotation(0, &g, 175, 125, 175, 175) == 2);
    assert(z8_face_resolve_rotation(0, &g, 125, 125, 125, 175) == 1);
    assert(z8_face_resolve_rotation(0, &g, 125, 125, 125, 126) == 0);
    assert(z8_face_resolve_rotation(0, &g, 400, 125, 400, 175) == 0);
    puts("[PASS] HD rescue rotation honors pose and rejects implausible eyes");
}

static void test_portrait_video_pure_a1a_and_bluebox(void) {
    /* 1. Portrait 16:9 Video Pure-A1A (Core 2 OFF, ext_cfg default sim_thresh_q15=15073):
     *    - Pure-A1A thresholds sync to 0.420 / 0.340 / 0.390 (Standard),
     *      0.380 / 0.320 / 0.360 (Loose), 0.480 / 0.380 / 0.440 (Strict).
     *    - VIP at a1a ~ 0.440 cold-locks cleanly (no [0.420, 0.460) dead zone).
     *    - Locked VIP dipping to a1a ~ 0.380 holds lock via Path B t_track hysteresis (0 revokes).
     *    - Bystander at a1a ~ 0.350 is strictly rejected.
     *    - Photo mode restores FACENP thresholds 0.460 / 0.360 / 0.420 untouched. */
    int8_t vip_fn[128], vip_a1a[64], a1a_lock[64], a1a_hold[64], a1a_byst[64];
    hw463_make_unit_vec(vip_fn,   128u, 0u, 127, 1u, 0);
    hw463_make_unit_vec(vip_a1a,   64u, 2u, 127, 3u, 0);
    hw463_make_unit_vec(a1a_lock,  64u, 2u,  56, 6u, 114); /* cos ~ 0.441 (in [0.420, 0.460)) */
    hw463_make_unit_vec(a1a_hold,  64u, 2u,  48, 6u, 118); /* cos ~ 0.377 (in [0.340, 0.420)) */
    hw463_make_unit_vec(a1a_byst,  64u, 2u,  44, 6u, 119); /* cos ~ 0.347 (< 0.420) */

    for (uint8_t rmode = 1u; rmode <= 2u; ++rmode) {
        hw463_reset(640u, 360u);
        z8_ai_ui_reset_dormant();
        z8_ai_ui_ensure_init();
        g_hw.photo_video_sw = 1u; /* Video mode */
        g_hw.hub.router_core2_state = 0u; /* Core 2 OFF in Video */
        g_hw.ai_ui.fp_blue_box_on = 1u;
        g_hw.ai_ui.fp_sensitivity = Z8_FP_SENS_STANDARD;
        /* Match real camera ext_cfg.c setting st->sim_thresh_q15 = 15073 for Standard! */
        g_hw.fp_state.sim_thresh_q15 = 15073;
        g_hw.fp_state.margin_q15     = 2621;

        z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
        assert(ctx != NULL);
        uint32_t fn_sz = 0u;
        uint8_t *fn_blob = hw463_build_synth_facenp_v3(16u, 0, &fn_sz);
        hw463_mount_models(fn_blob, fn_sz, 0x50300090u + rmode, 1, 1);
        seed_p0_vip_gallery(ctx, 0x50300090u + rmode, vip_fn, vip_a1a);

        hook_rig_t rig;
        init_hook_rig(&rig);
        z8_faceprio_worker_set_host_rot_mode(rmode);

        /* Verify Loose / Strict / Standard pure-A1A threshold table sync */
        g_hw.ai_ui.fp_sensitivity = Z8_FP_SENS_LOOSE;
        g_hw.fp_state.sim_thresh_q15 = 13107;
        hw463_advance_tick(130000ULL, 0);
        clear_db_groups();
        memcpy(g_hw.a1a_embed[0], a1a_byst, 64u);
        hw463_add_face(0u, 0, 10u, 110, 108, 32, 32, 0, 1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->facenp_runs == 0u && ctx->a1a_runs > 0u);
        assert(ctx->p0_reid.cfg.t_lock_q15  == 12452);
        assert(ctx->p0_reid.cfg.t_track_q15 == 10486);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == 11796);
        assert(ctx->p0_reid.state == (uint8_t)P0_STATE_UNLOCKED);

        g_hw.ai_ui.fp_sensitivity = Z8_FP_SENS_STRICT;
        g_hw.fp_state.sim_thresh_q15 = 17695;
        uint32_t a1a_before_strict = ctx->a1a_runs;
        for (int s = 0; s < 3 && ctx->a1a_runs == a1a_before_strict; ++s) {
            hw463_advance_tick(130000ULL, 0);
            clear_db_groups();
            hw463_add_face(0u, 0, 10u, 110, 108, 32, 32, 0, 1);
            z8_faceprio_cpu1_worker_tick();
        }
        assert(ctx->a1a_runs > a1a_before_strict);
        assert(ctx->p0_reid.cfg.t_lock_q15  == 15728);
        assert(ctx->p0_reid.cfg.t_track_q15 == 12452);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == 14418);

        /* Switch to Standard (15073 in ext_cfg -> 13762 / 11141 / 12780 pure-A1A) */
        g_hw.ai_ui.fp_sensitivity = Z8_FP_SENS_STANDARD;
        g_hw.fp_state.sim_thresh_q15 = 15073;
        memcpy(g_hw.a1a_embed[0], a1a_byst, 64u);
        memcpy(g_hw.a1a_embed[1], a1a_lock, 64u);
        int locked = 0;
        for (int s = 0; s < 6; ++s) {
            hw463_advance_tick(130000ULL, 0);
            clear_db_groups();
            hw463_add_face(0u, 0, 10u, 90,  108, 32, 32, 0, 1);
            hw463_add_face(1u, 1, 20u, 290, 108, 32, 32, 1, 1);
            z8_faceprio_cpu1_worker_tick();
            if (rig.p0_mbox.out.state == (uint8_t)P0_STATE_LOCKED &&
                rig.p0_mbox.out.active_gid == 1 &&
                rig.p0_mbox.out.blue_box_authorized == 1u) {
                locked = 1;
                break;
            }
        }
        assert(locked == 1);
        assert(ctx->facenp_runs == 0u);
        assert(ctx->p0_reid.cfg.t_lock_q15  == 13762);
        assert(ctx->p0_reid.cfg.t_track_q15 == 11141);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == 12780);
        assert(rig.p0_mbox.telem_revokes == 0u);

        /* Dip locked VIP gid=1 into [0.340, 0.420) (~0.377) for 5 ticks -> Path B t_track holds! */
        memcpy(g_hw.a1a_embed[1], a1a_hold, 64u);
        for (int s = 0; s < 5; ++s) {
            hw463_advance_tick(130000ULL, 0);
            clear_db_groups();
            hw463_add_face(0u, 0, 10u, 90,  108, 32, 32, 0, 1);
            hw463_add_face(1u, 1, 20u, 290, 108, 32, 32, 1, 1);
            z8_faceprio_cpu1_worker_tick();
            assert(rig.p0_mbox.out.state == (uint8_t)P0_STATE_LOCKED);
            assert(rig.p0_mbox.out.active_gid == 1);
            assert(rig.p0_mbox.out.blue_box_authorized == 1u);
        }
        assert(rig.p0_mbox.telem_revokes == 0u);
        assert(rig.p0_mbox.out.active_avg_sim_q15 >= 11141 && rig.p0_mbox.out.active_avg_sim_q15 < 13762);

        /* Switch back to Photo mode -> FACENP active restores 15073 / 11796 / 13762 */
        g_hw.photo_video_sw = 0u;
        hw463_advance_tick(130000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 1, 20u, 290, 108, 32, 32, 1, 1);
        z8_faceprio_cpu1_worker_tick();
        assert(ctx->facenp_runs > 0u);
        assert(ctx->p0_reid.cfg.t_lock_q15  == 15073);
        assert(ctx->p0_reid.cfg.t_track_q15 == 11796);
        assert(ctx->p0_reid.cfg.t_reacq_q15 == 13762);

        z8_faceprio_worker_set_host_rot_mode(0u);
        hw463_free_all();
    }

    /* 2. Plane 3 Blue-Box Tier-3 Portrait Eye Fallback vs Tier-2 Face Box (no LEYE/REYE parts):
     *    VIP face centered at CV (192,128) size 56x56 -> disp 768x512 rect (328..440, 200..312).
     *    frame has 2 boxes: box[0] = Face (328,200,112x112, Tier 2 dist=0),
     *    box[1] = Eye-sized candidate (20x20). When Tier 3 matches box[1], box[1] MUST beat box[0]
     *    (r1[3]==11, r0[3]==6); otherwise box[0] wins Tier 2 (r0[3]==11, r1[3]==6). */
    hw463_reset(640u, 426u);
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    hw463_add_face(0u, 0, 10u, 192, 128, 56, 56, 0, 0);
    g_hw.subject_db.frame_id = 100u;
    g_hw.fp_state.hyst_active_gid = 0;
    volatile Z8AiUiState *u = z8_ai_ui_state();
    u->fp_blue_box_on      = 1u;
    u->fp_active_vip_blue  = 1u;
    u->fp_active_vip_gid   = 0;
    u->fp_active_vip_rank  = 1u;
    z8_ai_bluebox_set_host_af_area(Z8_SETDB_AF_AREA_AUTO, 2u);
    z8_ai_bluebox_set_host_route_c(&g_hw.subject_db, NULL, 384, 256);

    const struct { uint8_t rot; uint16_t bx; uint16_t by; uint32_t exp_eye_wins; } cases[] = {
        { 0u, 402u, 284u, 0u }, /* rot=0: bottom-right (84% Y > 70% Y) must NOT win Tier 3 */
        { 0u, 374u, 226u, 1u }, /* rot=0: top-center (32% Y <= 70% Y) wins Tier 3 */
        { 2u, 402u, 284u, 1u }, /* rot=2 (UP=+X): right-70% X (75% X) at 84% Y wins Tier 3 */
        { 2u, 336u, 284u, 0u }, /* rot=2 (UP=+X): chin side (16% X < 30% X) must NOT win Tier 3 */
        { 1u, 346u, 284u, 1u }, /* rot=1 (UP=-X): left-70% X (25% X) at 84% Y wins Tier 3 */
        { 1u, 412u, 284u, 0u }, /* rot=1 (UP=-X): chin side (84% X > 70% X) must NOT win Tier 3 */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        z8_ai_bluebox_set_host_rot_mode(cases[i].rot);
        uint32_t frame[0x248 / 4] = { [0] = 7u, [3] = (512u << 16) | 768u, [8] = 2u };
        uint32_t *r0 = frame + 14;     /* Face box: centered (328, 200, 112x112) */
        uint32_t *r1 = frame + 14 + 4; /* Eye box: 20x20 at (bx, by) */
        r0[0] = 2u; r0[1] = (200u << 16) | 328u; r0[2] = (112u << 16) | 112u; r0[3] = 6u;
        r1[0] = 2u; r1[1] = ((uint32_t)cases[i].by << 16) | (uint32_t)cases[i].bx;
        r1[2] = (20u << 16) | 20u; r1[3] = 6u;
        uint32_t n = 0u, inl = 0u, changed = 0u;
        uint8_t saved[32];
        z8_fp_plane3_box_recolor_apply(frame, saved, &n, &inl, &changed);
        assert(changed == 1u);
        if (cases[i].exp_eye_wins) {
            assert(r0[3] == 6u && r1[3] == 11u);
        } else {
            assert(r0[3] == 11u && r1[3] == 6u);
        }
        z8_fp_plane3_box_recolor_restore(frame, saved, n, inl);
        assert(r0[3] == 6u && r1[3] == 6u);
    }
    z8_ai_ui_reset_dormant();
    hw463_free_all();

    /* 3. NFP Open Gate 3:2 (SS_RECT=384x216, L0=1024x682, og_flag=1):
     *    Off-center face at CV (192, 36) size 32x27 (true full-3:2 LV y=113, NOT letterboxed y=149!):
     *    - Worker coord_cfg uses lv_crop_y0=0, lv_crop_h=682 -> ROI crops around y=113 (within 20 px!).
     *    - Plane 3 Blue-Box matches an AF box at full-3:2 disp (512, 113) when og=1 (and rejects
     *      the phantom-letterbox position when separated). */
    hw463_reset(640u, 426u);
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    g_hw.photo_video_sw = 1u;
    g_hw.hub.router_core2_state = 0u;
    g_hw.fp_state.sim_thresh_q15 = 15073;
    g_hw.fp_state.margin_q15     = 2621;
    g_fp_worker_host_env.cv_frame_w = 384;
    g_fp_worker_host_env.cv_frame_h = 216;
    z8_fp_worker_ctx_t *og_ctx = fp_worker_ctx_get(0);
    assert(og_ctx != NULL);
    uint32_t og_fn_sz = 0u;
    uint8_t *og_fn = hw463_build_synth_facenp_v3(16u, 0, &og_fn_sz);
    hw463_mount_models(og_fn, og_fn_sz, 0x50300099u, 1, 1);
    seed_p0_vip_gallery(og_ctx, 0x50300099u, vip_fn, vip_a1a);
    memcpy(g_hw.a1a_embed[0], a1a_lock, 64u);
    z8_faceprio_worker_set_host_open_gate(1u);
    z8_faceprio_worker_set_host_rot_mode(2u);
    hw463_advance_tick(130000ULL, 0);
    clear_db_groups();
    /* Paint tag 0 at top of 640x426 full-3:2 L0: y_cv=28 -> true y_lv = 28*426/216 = 55
     * (phantom 16:9 letterbox would map y_cv=28 to 33 + 28*360/216 = 80, shifted +25 px!). */
    hw463_add_face(0u, 7, 70u, 192, 28, 30, 26, 0, 0);
    z8_faceprio_cpu1_worker_tick();
    {
        /* Original unrotated ROI in rois[0] must center near y_lv=55 (NOT 80!) */
        int32_t roi_cy = og_ctx->rois[0].roi_ry0 +
                         ((og_ctx->rois[0].local_req.y0 + og_ctx->rois[0].local_req.y1) / 2) *
                         og_ctx->rois[0].roi_step;
        assert(roi_cy >= 35 && roi_cy <= 68);
    }
    z8_faceprio_worker_set_host_open_gate(0u);
    z8_faceprio_worker_set_host_rot_mode(0u);

    /* Plane 3 Blue-Box under Open Gate 3:2 (disp=1024x682, cv=384x216, VIP at y_cv=18 -> y_disp=57):
     * With og=1, AF box at y_disp=57 (top edge of 3:2) matches; with og=0, off_y=53 puts face at y=101
     * so an AF box at y=20..70 would be outside or beaten by a decoy at y=101! */
    g_hw.subject_db.frame_id = 100u;
    g_hw.fp_state.hyst_active_gid = 7;
    u->fp_blue_box_on     = 1u;
    u->fp_active_vip_blue = 1u;
    u->fp_active_vip_gid  = 7;
    u->fp_active_vip_rank = 1u;
    clear_db_groups();
    hw463_add_face(0u, 7, 70u, 192, 18, 28, 24, 0, 0);
    z8_ai_bluebox_set_host_af_area(Z8_SETDB_AF_AREA_AUTO, 2u);
    z8_ai_bluebox_set_host_route_c(&g_hw.subject_db, NULL, 384, 216);
    {
        /* box[0] at true 3:2 y=57 (y0=20, h=74); box[1] at phantom 16:9 letterbox y=101 (y0=64, h=74) */
        uint32_t frame[0x248 / 4] = { [0] = 7u, [3] = (682u << 16) | 1024u, [8] = 2u };
        uint32_t *r0 = frame + 14;
        uint32_t *r1 = frame + 14 + 4;
        r0[0] = 2u; r0[1] = (20u << 16) | 475u; r0[2] = (74u << 16) | 74u; r0[3] = 6u;
        r1[0] = 2u; r1[1] = (64u << 16) | 475u; r1[2] = (74u << 16) | 74u; r1[3] = 6u;
        uint32_t n = 0u, inl = 0u, changed = 0u;
        uint8_t saved[32];
        z8_ai_bluebox_set_host_open_gate(1u);
        z8_fp_plane3_box_recolor_apply(frame, saved, &n, &inl, &changed);
        assert(changed == 1u && r0[3] == 11u && r1[3] == 6u);
        z8_fp_plane3_box_recolor_restore(frame, saved, n, inl);
        z8_ai_bluebox_set_host_open_gate(0u);
        z8_fp_plane3_box_recolor_apply(frame, saved, &n, &inl, &changed);
        assert(changed == 1u && r1[3] == 11u && r0[3] == 6u);
        z8_fp_plane3_box_recolor_restore(frame, saved, n, inl);
    }
    z8_ai_ui_reset_dormant();
    hw463_free_all();
    puts("[PASS] Portrait 16:9 Video Pure-A1A, Plane 3 portrait eye fallback & Open Gate 3:2 full-frame mapping");
}

static uint64_t g_stale_c0_seq = 100ULL;
static uint64_t g_stale_c0_us  = 1000000ULL;
static int host_stale_c0_submit(uint64_t *out_seq, uint64_t *out_us) {
    if (out_seq) *out_seq = g_stale_c0_seq;
    if (out_us)  *out_us  = g_stale_c0_us;
    return 1;
}

static void test_portrait_120p_grayzone_and_cadence(void) {
    /* 1. Exact real-silicon REC_5/6/7 repro:
     *    2-VIP gallery, gid=0 locked on VIP 0 in Portrait Video (Core 2 ON).
     *    Then gid=0 (same gen16) shifts onto an unregistered lookalike bystander scoring
     *    FACENP ~0.54 vs ~0.53 (margin ~0.01 < 0.08 -> fn_p == -1) while A1A rejects (~0.0).
     *    Worker MUST force A1A cross-verify on active_gid and P0 MUST revoke within <= 2 ticks! */
    hw463_reset(640u, 360u);
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    g_hw.photo_video_sw = 1u;
    g_hw.hub.router_core2_state = 2u; /* Core 2 ON in Video */
    g_hw.ai_ui.fp_blue_box_on = 1u;
    g_hw.ai_ui.fp_sensitivity = Z8_FP_SENS_STANDARD;
    g_hw.fp_state.sim_thresh_q15 = 15073;
    g_hw.fp_state.margin_q15     = 2621;

    z8_fp_worker_ctx_t *ctx = fp_worker_ctx_get(0);
    assert(ctx != NULL);
    uint32_t fn_sz = 0u;
    uint8_t *fn_blob = hw463_build_synth_facenp_v3(16u, 0, &fn_sz);
    hw463_mount_models(fn_blob, fn_sz, 0x503000AAu, 1, 1);

    int8_t v0_fn[128], v1_fn[128], v0_a1a[64], v1_a1a[64];
    hw463_make_unit_vec(v0_fn,  128u, 0u, 127, 1u, 0);
    hw463_make_unit_vec(v1_fn,  128u, 1u, 127, 0u, 0);
    hw463_make_unit_vec(v0_a1a,  64u, 2u, 127, 3u, 0);
    hw463_make_unit_vec(v1_a1a,  64u, 3u, 127, 2u, 0);
    seed_p0_vip_gallery(ctx, 0x503000AAu, v0_fn, v0_a1a);
    /* Add VIP 1 (rank 1) so lookalike bystander triggers FACENP margin failure! */
    ctx->gallery_v2.person_count = 2u;
    {
        z8_face_person_v2_t *p1 = &ctx->gallery_v2.persons[1];
        p1->enabled       = 1u;
        p1->priority_rank = 1u;
        p1->embed_dim     = 128u;
        strcpy(p1->label, "VIP_B");
        p1->pose_tags[0] = (uint8_t)(Z8_FACE_TAG_BACKEND_FACENP | Z8_FACE_TAG_FRONTAL_BIT | 0u);
        memcpy(p1->templates[0], v1_fn, 128u);
        p1->pose_tags[1] = (uint8_t)(Z8_FACE_TAG_BACKEND_A1A | Z8_FACE_TAG_FRONTAL_BIT | 0u);
        memcpy(p1->templates[1], v1_a1a, 64u);
        p1->template_count = 2u;
    }
    z8_face_gallery_v2_seal_crc(&ctx->gallery_v2);
    g_hw.fp_state.gallery_persons = 2u;
    fp_audit_gallery_facenp_trust(&ctx->t463, &ctx->gallery_v2, ctx->gal_v2_loaded, 1);

    hook_rig_t rig;
    init_hook_rig(&rig);
    z8_faceprio_worker_set_host_rot_mode(1u);

    /* Cold-lock VIP 0 on gid=0 (gen16=10) */
    memcpy(g_hw.fn_v3_embed[0], v0_fn, 128u);
    memcpy(g_hw.a1a_embed[0],  v0_a1a, 64u);
    int locked = 0;
    for (int s = 0; s < 4; ++s) {
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 0, 10u, 150, 90, 44, 44, 0, 1);
        z8_faceprio_cpu1_worker_tick();
        if (ctx->p0_reid.state == (uint8_t)P0_STATE_LOCKED &&
            rig.p0_mbox.out.blue_box_authorized == 1u &&
            rig.p0_mbox.out.active_gid == 0) {
            locked = 1;
            break;
        }
    }
    assert(locked == 1);

    /* Now switch gid=0 (SAME gen16=10!) to ambiguous lookalike bystander:
     * FACENP cos(VIP0)=69/127=0.543, cos(VIP1)=67/127=0.528 -> margin=0.015 < 0.08 -> fn_p=-1;
     * A1A orthogonal -> cos=0.0 (veto!). */
    int8_t gray_fn[128], rej_a1a[64];
    memset(gray_fn, 0, sizeof(gray_fn));
    gray_fn[0] = 69; gray_fn[1] = 67; gray_fn[5] = 84; /* norm ~= 127.8 */
    hw463_make_unit_vec(rej_a1a, 64u, 8u, 127, 9u, 0);
    memcpy(g_hw.fn_v3_embed[0], gray_fn, 128u);
    memcpy(g_hw.a1a_embed[0],  rej_a1a,  64u);

    uint32_t vetoes_before = ctx->t463.telem_a1a_vetoes;
    int revoked_tick = -1;
    for (int s = 0; s < 4; ++s) {
        hw463_advance_tick(60000ULL, 0);
        clear_db_groups();
        hw463_add_face(0u, 0, 10u, 150, 90, 44, 44, 0, 1);
        z8_faceprio_cpu1_worker_tick();
        if (ctx->p0_reid.state == (uint8_t)P0_STATE_UNLOCKED &&
            rig.p0_mbox.out.blue_box_authorized == 0u) {
            revoked_tick = s + 1;
            break;
        }
    }
    assert(ctx->t463.telem_a1a_vetoes > vetoes_before);
    assert(revoked_tick >= 1 && revoked_tick <= 2);
    assert(g_hw.fp_state.reid_out.matched_gid == -1);
    puts("[PASS] REC_5/6/7 repro: active-GID gray-zone forces A1A veto and revokes in <= 2 ticks");

    /* 2. Direct P0 FSM test: gray-zone margin failure WITHOUT A1A revokes in 3 ticks,
     *    while A1A confirmation rescues a genuine locked VIP without flicker. */
    {
        p0_reid_fsm_ctx_t fsm;
        p0_reid_fsm_init(&fsm, NULL);
        p0_tick_in_t tin;
        p0_face_obs_t obs;
        p0_tick_out_t tout;
        uint64_t ts = 1000000ULL;
        uint32_t fid = 10u;

        /* Lock gid=0 as person 0 */
        for (int k = 0; k < 2; ++k) {
            memset(&tin, 0, sizeof(tin));
            memset(&obs, 0, sizeof(obs));
            tin.now_us = ts; tin.frame_id = fid; tin.face_count = 1u; tin.faces = &obs;
            obs.gid = 0; obs.gen16 = 10u;
            obs.cv_cx = 150; obs.cv_cy = 90;
            obs.cv_w = 44; obs.cv_h = 44;
            obs.lv_w = 120; obs.lv_h = 120;
            obs.has_probe = 1u; obs.probe_fid = fid; obs.probe_ts_us = ts;
            obs.top_person = 0; obs.prio_rank = 0u;
            obs.fused_sim_q15 = 26000; obs.second_sim_q15 = 12000;
            obs.fn_sim_q15 = 26000; obs.a1a_sim_q15 = 26000;
            obs.a1a_checked = 1u;
            p0_reid_fsm_step(&fsm, &tin, &tout);
            ts += 50000ULL; fid += 2u;
        }
        assert(fsm.state == (uint8_t)P0_STATE_LOCKED && tout.blue_box_authorized == 1u);

        /* 2a. 3 consecutive unmatched gray-zone probes without A1A -> MUST revoke! */
        for (int k = 0; k < 3; ++k) {
            memset(&tin, 0, sizeof(tin));
            memset(&obs, 0, sizeof(obs));
            tin.now_us = ts; tin.frame_id = fid; tin.face_count = 1u; tin.faces = &obs;
            obs.gid = 0; obs.gen16 = 10u;
            obs.cv_cx = 150; obs.cv_cy = 90;
            obs.cv_w = 44; obs.cv_h = 44;
            obs.lv_w = 120; obs.lv_h = 120;
            obs.has_probe = 1u; obs.probe_fid = fid; obs.probe_ts_us = ts;
            obs.top_person = -1; obs.prio_rank = P0_REID_RANK_NONE;
            obs.fused_sim_q15 = 17500; obs.second_sim_q15 = 17000;
            obs.fn_sim_q15 = 17500; obs.a1a_sim_q15 = P0_REID_SIM_INVALID;
            obs.a1a_checked = 0u;
            p0_reid_fsm_step(&fsm, &tin, &tout);
            ts += 50000ULL; fid += 2u;
        }
        assert(fsm.state == (uint8_t)P0_STATE_UNLOCKED && tout.blue_box_authorized == 0u);

        /* 2b. Re-lock and verify A1A confirmation preserves genuine locked VIP despite tight FN margin */
        for (int k = 0; k < 2; ++k) {
            memset(&tin, 0, sizeof(tin));
            memset(&obs, 0, sizeof(obs));
            tin.now_us = ts; tin.frame_id = fid; tin.face_count = 1u; tin.faces = &obs;
            obs.gid = 0; obs.gen16 = 10u;
            obs.cv_cx = 150; obs.cv_cy = 90;
            obs.cv_w = 44; obs.cv_h = 44;
            obs.lv_w = 120; obs.lv_h = 120;
            obs.has_probe = 1u; obs.probe_fid = fid; obs.probe_ts_us = ts;
            obs.top_person = 0; obs.prio_rank = 0u;
            obs.fused_sim_q15 = 26000; obs.second_sim_q15 = 12000;
            obs.fn_sim_q15 = 26000; obs.a1a_sim_q15 = 26000;
            obs.a1a_checked = 1u;
            p0_reid_fsm_step(&fsm, &tin, &tout);
            ts += 50000ULL; fid += 2u;
        }
        assert(fsm.state == (uint8_t)P0_STATE_LOCKED);
        for (int k = 0; k < 4; ++k) {
            memset(&tin, 0, sizeof(tin));
            memset(&obs, 0, sizeof(obs));
            tin.now_us = ts; tin.frame_id = fid; tin.face_count = 1u; tin.faces = &obs;
            obs.gid = 0; obs.gen16 = 10u;
            obs.cv_cx = 150; obs.cv_cy = 90;
            obs.cv_w = 44; obs.cv_h = 44;
            obs.lv_w = 120; obs.lv_h = 120;
            obs.has_probe = 1u; obs.probe_fid = fid; obs.probe_ts_us = ts;
            obs.top_person = -1; obs.prio_rank = P0_REID_RANK_NONE;
            obs.fused_sim_q15 = 19000; obs.second_sim_q15 = 17000;
            obs.fn_sim_q15 = 17500; obs.a1a_sim_q15 = 21000;
            obs.a1a_checked = 1u; obs.a1a_vetoed = 0u;
            p0_reid_fsm_step(&fsm, &tin, &tout);
            assert(fsm.state == (uint8_t)P0_STATE_LOCKED && tout.blue_box_authorized == 1u);
            ts += 50000ULL; fid += 2u;
        }
    }
    puts("[PASS] P0 FSM revokes gray-zone margin failure without A1A (3 ticks) & honors A1A rescue");

    /* 3. Video 120p stale-C0 fallback to st->tap_frames detects 120 Hz & exits cleanly at 60 Hz */
    {
        g_hw.clock_us = 2000000ULL;
        g_stale_c0_seq = 500ULL;
        g_stale_c0_us  = 1500000ULL; /* Stale by 500 ms > 200 ms (Video mode after Photo!) */
        int (*saved_c0_fn)(uint64_t *, uint64_t *) = g_fp_worker_host_env.read_c0_submit;
        g_fp_worker_host_env.read_c0_submit = host_stale_c0_submit;
        ctx->c0_prev_seq = 500ULL;
        ctx->c0_prev_us  = 1500000ULL;
        ctx->c0_frame_interval_us = 33362u;
        ctx->is_120hz_halfpress = 0u;
        ctx->tap_prev_us = 0ULL;
        g_hw.fp_state.tap_frames = 1000u;

        int have_c0 = 0; uint64_t c0_u = 0u, now_u = 0u;
        /* Seed anchor */
        fp_sample_c0_cadence(&g_hw.fp_state, ctx, &have_c0, &c0_u, &now_u);
        assert(ctx->is_120hz_halfpress == 0u);
        /* Advance 100 ms with 12 taps (120 Hz -> 8,333 us/frame < 14,000 us) */
        g_hw.clock_us += 100000ULL;
        g_hw.fp_state.tap_frames += 12u;
        fp_sample_c0_cadence(&g_hw.fp_state, ctx, &have_c0, &c0_u, &now_u);
        assert(ctx->is_120hz_halfpress == 1u);
        assert(ctx->c0_frame_interval_us >= 8000u && ctx->c0_frame_interval_us <= 9000u);
        /* Drop back to 60 Hz (+6 taps / 100 ms -> 16,667 us/frame) across 2 windows */
        for (int w = 0; w < 2; ++w) {
            g_hw.clock_us += 100000ULL;
            g_hw.fp_state.tap_frames += 6u;
            fp_sample_c0_cadence(&g_hw.fp_state, ctx, &have_c0, &c0_u, &now_u);
        }
        assert(ctx->is_120hz_halfpress == 0u);
        assert(ctx->c0_frame_interval_us >= 16000u && ctx->c0_frame_interval_us <= 17000u);
        g_fp_worker_host_env.read_c0_submit = saved_c0_fn;
    }
    puts("[PASS] Video 120p stale-C0 tap_frames fallback detects 120 Hz and exits cleanly at 60 Hz");

    /* 4. Portrait rot_mode=1/2 DV_SCOUT torso exclusion & forehead shift */
    {
        z8_fp_roi_slot_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.roi_w = 96u; sc.roi_h = 64u; sc.roi_rx0 = 0; sc.roi_ry0 = 0; sc.roi_step = 10;
        memset(sc.y_buf, 30, sizeof(sc.y_buf));
        memset(sc.uv_buf, 128, sizeof(sc.uv_buf));
        /* Paint two skin-colored textured blobs in 96x64 thumbnail (step=10 -> lv=960x640):
         *   Blob A at ux=24, uy=15 -> lv=(490, 310) (+X torso of detected face at (340, 310))
         *   Blob B at ux=16, uy=23 -> lv=(330, 470) (+Y adjacent person under rot_mode=1) */
        const int blobs[2][2] = { {24, 15}, {16, 23} };
        for (int b = 0; b < 2; ++b) {
            int cxu = blobs[b][0], cyu = blobs[b][1];
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    int ux = cxu + dx, uy = cyu + dy;
                    sc.uv_buf[(uint32_t)uy * 96u + (uint32_t)ux * 2u]     = 112u; /* Cb skin */
                    sc.uv_buf[(uint32_t)uy * 96u + (uint32_t)ux * 2u + 1] = 152u; /* Cr skin */
                    for (int py = 0; py < 2; ++py) {
                        for (int px = 0; px < 2; ++px) {
                            uint8_t yv = ((px + py + dx + dy) & 1) ? 165u : 135u;
                            sc.y_buf[(uint32_t)(uy * 2 + py) * 96u + (uint32_t)(ux * 2 + px)] = yv;
                        }
                    }
                }
            }
        }
        z8_face_geom_result_t g0;
        memset(&g0, 0, sizeof(g0));
        g0.group_id = 0;
        g0.face_lv.x0 = 300; g0.face_lv.y0 = 270;
        g0.face_lv.x1 = 380; g0.face_lv.y1 = 350; /* 80x80 face centered at (340, 310) */

        z8_face_coord_cfg_t ccfg;
        memset(&ccfg, 0, sizeof(ccfg));
        ccfg.lv_w = 1024; ccfg.lv_h = 576; ccfg.cv_w = 384; ccfg.cv_crop_h = 216; ccfg.lv_crop_h = 576;

        /* Landscape (rot_mode=0): Blob B (+Y) excluded as torso -> Blob A (+X) proposed */
        ccfg.rot_mode = 0u;
        fp_dv_extract_scout_proposals(ctx, &sc, &g0, 1u, &ccfg, NULL);
        assert(ctx->dv_prop_count >= 1u);
        int32_t px0 = (ctx->dv_prop_lv_x0[0] + ctx->dv_prop_lv_x1[0]) / 2;
        int32_t py0 = (ctx->dv_prop_lv_y0[0] + ctx->dv_prop_lv_y1[0]) / 2;
        assert(px0 > 440 && py0 < 360);

        /* Portrait CW90 (rot_mode=1): Blob A (+X) excluded as torso -> Blob B (+Y) proposed & shifted -X! */
        ccfg.rot_mode = 1u;
        fp_dv_extract_scout_proposals(ctx, &sc, &g0, 1u, &ccfg, NULL);
        assert(ctx->dv_prop_count >= 1u);
        int32_t px1 = (ctx->dv_prop_lv_x0[0] + ctx->dv_prop_lv_x1[0]) / 2;
        int32_t py1 = (ctx->dv_prop_lv_y0[0] + ctx->dv_prop_lv_y1[0]) / 2;
        assert(py1 > 420 && px1 < 330);
    }
    puts("[PASS] Portrait rot_mode=1/2 DV_SCOUT excludes true torso axis & shifts toward forehead");

    z8_faceprio_worker_set_host_rot_mode(0u);
    z8_ai_ui_reset_dormant();
    hw463_free_all();
}

extern uint32_t z8_enroll_s2_intercept_c(uint32_t full_down);

static void test_burst_s2_and_quiesce(void) {
    z8_ai_ui_reset_dormant();
    z8_ai_ui_ensure_init();
    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    assert(sh != NULL);
    volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    volatile Z8P0DcfCapMbox *dc = z8_p0_dcf_cap_mbox();
    memset((void *)gv, 0, sizeof(*gv));
    memset((void *)dc, 0, sizeof(*dc));
    z8_p0_grid_view_ensure_init();
    z8_p0_ux_mbox_ensure_init();

    sh->photo_capture = 1u;
    sh->pb_req_seq    = 7u;
    sh->pb_abort_seq  = 0u;

    assert(z8_enroll_s2_intercept_c(1u) == 0u);
    assert(sh->key_filter.s2_phys_down == 1u);
    assert(sh->key_filter.s2_native_held == 1u);
    assert(sh->key_filter.s2_swallow_latched == 0u);

    gv->dir_c2.direct_phase = (uint32_t)Z8_P0_DIR_EXTRACTING;
    assert(z8_p0_direct_is_active() == 1);
    assert(z8_enroll_s2_intercept_c(1u) == 0u);
    assert(sh->key_filter.s2_swallow_latched == 0u);
    assert(z8_enroll_s2_intercept_c(0u) == 0u);
    assert(sh->key_filter.s2_phys_down == 0u);
    assert(sh->key_filter.s2_native_held == 0u);
    assert(sh->key_filter.s2_swallow_latched == 0u);

    assert(z8_enroll_s2_intercept_c(1u) == 1u);
    assert(sh->key_filter.s2_phys_down == 1u);
    assert(sh->key_filter.s2_native_held == 0u);
    assert(sh->key_filter.s2_swallow_latched == 1u);
    assert(z8_enroll_s2_intercept_c(0u) == 1u);
    assert(sh->key_filter.s2_phys_down == 0u);
    assert(sh->key_filter.s2_swallow_latched == 0u);

    gv->dir_c2.direct_phase = (uint32_t)Z8_P0_DIR_IDLE;
    dc->c0.magic = Z8_P0_DCF_CAP_MAGIC;
    dc->c0.ver = Z8_P0_DCF_CAP_VER;
    dc->c0.arm_seq = 7u;
    dc->c0.arm_active = 1u;
    dc->dcf.open_req_seq = 7u;
    dc->dcf.closed_req_seq = 7u;
    dc->dcf.closed_us = UINT64_C(1000000);
    dc->dcf.last_activity_us = UINT64_C(1000000);
    dc->dcf.burst_extra_cnt = 0u;
    memcpy((void *)dc->dcf.path, "A:\\DCIM\\100NCZ_8\\DSC_1674.NEF", 30u);

    uint32_t media_epoch = 1u;
    Z8Pbf pbf;
    memset(&pbf, 0, sizeof(pbf));
    pbf.media = &media_epoch;
    char out_path[32];
    memset(out_path, 0, sizeof(out_path));

    assert(z8_p0_direct_poll(&pbf, UINT64_C(1040000), 0, out_path) == 1);
    assert(gv->dir_c2.direct_phase == (uint32_t)Z8_P0_DIR_IDLE);
    assert(z8_p0_direct_poll(&pbf, UINT64_C(1055000), 0, out_path) == 2);
    assert(gv->dir_c2.direct_phase == (uint32_t)Z8_P0_DIR_EXTRACTING);
    assert(strcmp(out_path, "A:\\DCIM\\100NCZ_8\\DSC_1674.NEF") == 0);

    gv->dir_c2.direct_phase = (uint32_t)Z8_P0_DIR_IDLE;
    sh->pb_req_seq = 8u;
    dc->c0.arm_seq = 8u;
    dc->dcf.open_req_seq = 8u;
    dc->dcf.closed_req_seq = 8u;
    dc->dcf.closed_us = UINT64_C(2000000);
    dc->dcf.last_activity_us = UINT64_C(2400000);
    dc->dcf.burst_extra_cnt = 6u;
    sh->key_filter.s2_phys_down = 1u;
    pbf.job = PBJ_IDLE;
    assert(z8_p0_direct_poll(&pbf, UINT64_C(3000000), 0, out_path) == 1);
    assert(gv->dir_c2.direct_phase == (uint32_t)Z8_P0_DIR_IDLE);
    sh->key_filter.s2_phys_down = 0u;
    assert(z8_p0_direct_poll(&pbf, UINT64_C(2600000), 0, out_path) == 1);
    assert(gv->dir_c2.direct_phase == (uint32_t)Z8_P0_DIR_IDLE);
    assert(z8_p0_direct_poll(&pbf, UINT64_C(2660000), 0, out_path) == 2);
    assert(gv->dir_c2.direct_phase == (uint32_t)Z8_P0_DIR_EXTRACTING);

    gv->dir_c2.direct_phase = (uint32_t)Z8_P0_DIR_IDLE;
    sh->pb_req_seq = 9u;
    dc->c0.arm_seq = 9u;
    dc->dcf.open_req_seq = 9u;
    dc->dcf.closed_req_seq = 9u;
    dc->dcf.closed_us = UINT64_C(10000000);
    dc->dcf.last_activity_us = UINT64_C(10300000);
    dc->dcf.burst_extra_cnt = 3u;
    sh->key_filter.s2_phys_down = 1u;
    pbf.job = PBJ_IDLE;
    assert(z8_p0_direct_poll(&pbf, UINT64_C(18500000), 0, out_path) == 2);
    assert(gv->dir_c2.direct_phase == (uint32_t)Z8_P0_DIR_EXTRACTING);

    puts("[PASS] burst S2 edge-pairing & DCF quiesce (50ms single / 250ms burst / stale-S2 cap)");
    gv->dir_c2.direct_phase = (uint32_t)Z8_P0_DIR_IDLE;
    sh->key_filter.s2_phys_down = 0u;
    sh->key_filter.s2_native_held = 0u;
    z8_ai_ui_reset_dormant();
}

int main(void) {
    test_rescue_rotation();
    test_portrait_fallback_edges();
    printf("=== Phase 2A P0 ReID FSM + RC3 Zero-Lag + P0_REID_MBOX Integration Suite ===\n");
    test_wide_plane3();
    test_dv_cut();
    test_j10_video_c2_hooks();
    test_video_reid();
    test_portrait_live_rotation_and_unrot_cv();
    test_portrait_video_pure_a1a_and_bluebox();
    test_portrait_120p_grayzone_and_cadence();
    photo_area = Z8_SETDB_AF_AREA_WIDE_C1;
    test_p0_abi_and_end_to_end(0);
    photo_area = Z8_SETDB_AF_AREA_WIDE_C2;
    test_p0_abi_and_end_to_end(0);
    photo_area = Z8_SETDB_AF_AREA_AUTO;
    test_p0_abi_and_end_to_end(1);
    test_p0_abi_and_end_to_end(0);
    test_module_a_conflict_pause_hardening();
    test_loose_cold_acquisition();
    test_burst_s2_and_quiesce();
    printf("=== ALL PHASE 2A P0 INTEGRATION TESTS PASSED ===\n");
    return 0;
}
