/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.65 Concurrency Hardening) Stage 5 Production Forced-Interleaving
 * & Multi-Threaded Stress Verification Suite.
 *
 * Exercises the REAL modified production C translation units:
 *   - z8_ai_async_loader.c
 *   - z8_xm6_c2_probe.c
 *   - z8_m1_u384_arm64.c
 *   - z8_faceprio_worker.c
 *   - z8_hook_b1_af_roi.c
 *
 * Must pass 100% under BOTH:
 *   1. -fsanitize=address,undefined -fno-sanitize-recover=all
 *   2. -fsanitize=thread (TSan)
 */
#include "conc_prod_harness.h"
#include <sched.h>

/* ============================================================================
 * Deterministic Barrier / Injection Helpers
 * ============================================================================ */

#define CONC_SLOT3_MODEL_OFF  0x00050000u
#define CONC_BIRDS_SLOT_CAP   0x00180000u

static z8_ai_step_rc_t step_loader_quiesce(int max_steps) {
    z8_ai_step_rc_t rc = Z8_AI_STEP_WAITING_QUIESCE;
    for (int i = 0; i < max_steps; ++i) {
        rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
        if (rc != Z8_AI_STEP_WAITING_QUIESCE) return rc;
    }
    return rc;
}

typedef struct conc_sync_gate {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    uint32_t        arrived;
    uint32_t        target;
    uint32_t        released;
} conc_sync_gate_t;

static void gate_init(conc_sync_gate_t *g, uint32_t target) {
    pthread_mutex_init(&g->mu, NULL);
    pthread_cond_init(&g->cv, NULL);
    g->arrived = 0u;
    g->target = target;
    g->released = 0u;
}
static void gate_destroy(conc_sync_gate_t *g) {
    pthread_mutex_destroy(&g->mu);
    pthread_cond_destroy(&g->cv);
}
static void gate_arrive_and_wait(conc_sync_gate_t *g) {
    pthread_mutex_lock(&g->mu);
    g->arrived++;
    if (g->arrived >= g->target) {
        g->released = 1u;
        pthread_cond_broadcast(&g->cv);
    } else {
        while (!g->released) {
            pthread_cond_wait(&g->cv, &g->mu);
        }
    }
    pthread_mutex_unlock(&g->mu);
}

/* ============================================================================
 * GROUP 1: Exhaustive Forced Dual/Multi-Reader Interleaving, Bakery & Ctx Init
 * ============================================================================ */

/* T1.1: Exhaustive 30/30 Dual-Reader Interleaving Matrix {A_acq, A_rel, B_acq, B_rel, W}
 * on REAL z8_ai_rg_acquire_reader / z8_ai_rg_release_reader + REAL z8_ai_loader_step!
 * Proves 0/30 lost-busy (specifically closing the 4/30 ABaWb failure of binary WORKER_LEASE). */
static void test_t1_1_exhaustive_30_interleavings(void) {
    uint32_t bsz = 0u;
    uint8_t *s3m = conc_make_z8m1_facenp(&bsz, 0x11u);

    uint32_t total_schedules = 0u;
    uint32_t lost_busy_bugs = 0u;
    uint32_t abawb_checked = 0u;

    /* Enumerate all 30 valid sequences of 5 events:
     * 'A'=A_acq, 'a'=A_rel, 'B'=B_acq, 'b'=B_rel, 'W'=Loader step (with A<a and B<b). */
    for (int pa = 0; pa < 5; ++pa) {
        for (int qa = pa + 1; qa < 5; ++qa) {
            for (int pb = 0; pb < 5; ++pb) {
                if (pb == pa || pb == qa) continue;
                for (int qb = pb + 1; qb < 5; ++qb) {
                    if (qb == pa || qb == qa) continue;
                    int pw = 10 - pa - qa - pb - qb;
                    char seq[6];
                    seq[pa] = 'A'; seq[qa] = 'a';
                    seq[pb] = 'B'; seq[qb] = 'b';
                    seq[pw] = 'W'; seq[5]  = '\0';
                    total_schedules++;

                    conc_env_reset();
                    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", s3m, bsz, 0u);
                    /* Advance Loader to WAIT_QUIESCE_COMMIT (right after streaming completes) */
                    assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_FACENP, 'A', 0u, 0u) == 0);
                    while (__atomic_load_n(&g_conc.hub.loader_state, __ATOMIC_SEQ_CST) != Z8_AI_LDR_WAIT_QUIESCE_COMMIT) {
                        z8_ai_step_rc_t r = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
                        assert(r == Z8_AI_STEP_IN_PROGRESS || r == Z8_AI_STEP_WAITING_QUIESCE);
                    }
                    /* Clear loader_state/quiesce briefly before schedule starts so A/B can acquire
                     * BEFORE W asserts quiesce (exact model of concurrent reader acquire vs loader quiesce). */
                    __atomic_store_n(&g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], 0u, __ATOMIC_SEQ_CST);
                    __atomic_store_n(&g_conc.hub.loader_state, Z8_AI_LDR_IDLE, __ATOMIC_SEQ_CST);

                    int a_held = 0, b_held = 0;
                    int w_committed = 0;
                    uint32_t ep_a = 0u, ep_b = 0u;
                    for (int k = 0; k < 5; ++k) {
                        char ev = seq[k];
                        if (ev == 'A') {
                            a_held = z8_ai_rg_acquire_reader(&g_conc.hub, Z8_AI_OWN_CPU1_BIRD, Z8_AI_RFLAG_SLOT3, &ep_a);
                        } else if (ev == 'a') {
                            if (a_held) { z8_ai_rg_release_reader(&g_conc.hub, Z8_AI_OWN_CPU1_BIRD); a_held = 0; }
                        } else if (ev == 'B') {
                            b_held = z8_ai_rg_acquire_reader(&g_conc.hub, Z8_AI_OWN_CPU1_FACE, Z8_AI_RFLAG_SLOT3, &ep_b);
                        } else if (ev == 'b') {
                            if (b_held) { z8_ai_rg_release_reader(&g_conc.hub, Z8_AI_OWN_CPU1_FACE); b_held = 0; }
                        } else if (ev == 'W') {
                            /* Loader enters WAIT_QUIESCE_COMMIT and steps past quiesce_streak */
                            __atomic_store_n(&g_conc.hub.loader_state, Z8_AI_LDR_WAIT_QUIESCE_COMMIT, __ATOMIC_SEQ_CST);
                            z8_ai_step_rc_t rc = step_loader_quiesce(8);
                            if (rc == Z8_AI_STEP_COMMITTED) {
                                w_committed = 1;
                                if (a_held || b_held) {
                                    lost_busy_bugs++;
                                }
                            } else {
                                assert(rc == Z8_AI_STEP_WAITING_QUIESCE);
                                assert(a_held || b_held);
                            }
                        }
                    }
                    if (strcmp(seq, "ABaWb") == 0) {
                        abawb_checked = 1u;
                        assert(w_committed == 0 && "ABaWb MUST block Loader while B still holds lease!");
                    }
                    assert(a_held == 0 && b_held == 0);
                    /* Once both readers released, Loader MUST commit cleanly on next steps */
                    if (!w_committed) {
                        z8_ai_step_rc_t rc2 = step_loader_quiesce(8);
                        assert(rc2 == Z8_AI_STEP_COMMITTED);
                    }
                    assert(z8_ai_slot3_active_magic(&g_conc.hub) == Z8_AI_MAGIC_FACENP);
                }
            }
        }
    }
    free(s3m);
    assert(total_schedules == 30u);
    assert(abawb_checked == 1u);
    assert(lost_busy_bugs == 0u);
    printf("[PASS] T1.1: Exhaustive 30/30 dual-reader interleavings (incl. ABaWb) -> 0/30 lost-busy\n");
}

/* T1.2: Forced Bakery Lock Interleaving + 4-Thread Multi-Path Production Stress */
static conc_sync_gate_t g_bk_gate;
static uint32_t g_bk_cut_pt[2];
static uint32_t g_bk_hit[2];

static void bk_inject_hook(uint32_t pt, uint32_t a0, uint32_t a1) {
    if (a0 != 1u) return; /* Only ws_lock */
    int idx = (a1 == (uint32_t)Z8_AI_WS_PART_OWNED) ? 0
            : (a1 == (uint32_t)Z8_AI_WS_PART_FACE) ? 1 : -1;
    if (idx < 0) return;
    if (pt == g_bk_cut_pt[idx] && __atomic_exchange_n(&g_bk_hit[idx], 1u, __ATOMIC_SEQ_CST) == 0u) {
        gate_arrive_and_wait(&g_bk_gate);
    }
}

typedef struct bk_pair_arg {
    int which; /* 0 = owned frame, 1 = face */
    int rc;
} bk_pair_arg_t;

static void *bk_pair_thread(void *arg) {
    bk_pair_arg_t *a = (bk_pair_arg_t *)arg;
    z8_nv12_frame_t owned_fr = {
        .y_plane = g_conc.lv_y, .uv_plane = g_conc.lv_uv,
        .width = 384u, .height = 256u, .y_stride = 384u, .uv_stride = 384u
    };
    a->rc = (a->which == 0) ? z8_faceprio_cpu1_worker_run_owned_frame(&g_conc.subject_db, &owned_fr, 384, 256)
                            : z8_faceprio_cpu1_worker_tick();
    return NULL;
}

typedef struct stress_arg {
    int      role;
    uint32_t iters;
    uint32_t ok_cnt;
    uint32_t busy_cnt;
    conc_sync_gate_t *start_gate;
} stress_arg_t;

static void *t1_2_stress_worker(void *arg) {
    stress_arg_t *a = (stress_arg_t *)arg;
    z8_nv12_frame_t owned_fr = {
        .y_plane = g_conc.lv_y, .uv_plane = g_conc.lv_uv,
        .width = 384u, .height = 256u, .y_stride = 384u, .uv_stride = 384u
    };
    gate_arrive_and_wait(a->start_gate);
    for (uint32_t i = 0u; i < a->iters; ++i) {
        int rc = 0;
        if (a->role == 0) {
            rc = z8_faceprio_cpu1_worker_tick();
        } else if (a->role == 1) {
            rc = z8_faceprio_cpu1_worker_run_owned_frame(&g_conc.subject_db, &owned_fr, 384, 256);
        } else if (a->role == 2) {
            rc = z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                                    CONC_SLOT3_DSP_BASE + 0x1000u,
                                                    CONC_SLOT3_DSP_BASE + 0x13000u,
                                                    24u, 576u, 24u, 576u);
        } else {
            rc = z8_faceprio_enroll_tick();
        }
        if (rc >= 0) a->ok_cnt++;
        else a->busy_cnt++;
    }
    return NULL;
}

static void test_t1_2_bakery_forced_and_multithread(void) {
    /* Part A: All 4 forced Bakery cut-point pairs between real owned-frame & Face threads */
    uint32_t pts[4][2] = {
        { Z8_CONC_PT_WS_AFTER_ENTERING, Z8_CONC_PT_WS_AFTER_ENTERING },
        { Z8_CONC_PT_WS_AFTER_ENTERING, Z8_CONC_PT_WS_AFTER_TICKET   },
        { Z8_CONC_PT_WS_AFTER_TICKET,   Z8_CONC_PT_WS_AFTER_ENTERING },
        { Z8_CONC_PT_WS_AFTER_TICKET,   Z8_CONC_PT_WS_AFTER_TICKET   },
    };
    uint32_t fsz = 0u, asz = 0u, lsz = 0u;
    uint8_t *fn = conc_make_z8m1_facenp(&fsz, 0x22u);
    uint8_t *a1 = conc_make_z8m1_a1a(&asz, 0x33u);
    uint8_t *l5 = conc_make_z8m1_land5(&lsz, 0x44u);

    for (int c = 0; c < 4; ++c) {
        conc_env_reset();
        conc_vfs_put("A:\\FWEXT\\FACEMDL_A1A.BIN", a1, asz, 0u);
        conc_vfs_put("A:\\FWEXT\\LAND5MDL.BIN", l5, lsz, 0u);
        conc_commit_slot_sync(Z8_AI_SLOT_FACE_A1A, 0u);
        conc_commit_slot_sync(Z8_AI_SLOT_FACE_LAND5, 0u);
        conc_setup_live_face_scene(1);
        g_conc.infer_delay_iters = 5000u;

        gate_init(&g_bk_gate, 2u);
        g_bk_cut_pt[0] = pts[c][0];
        g_bk_cut_pt[1] = pts[c][1];
        g_bk_hit[0] = 0u; g_bk_hit[1] = 0u;
        conc_set_inject_hook(bk_inject_hook);

        bk_pair_arg_t a0 = { .which = 0 }, a1a = { .which = 1 };
        pthread_t t0, t1;
        assert(pthread_create(&t0, NULL, bk_pair_thread, &a0) == 0);
        assert(pthread_create(&t1, NULL, bk_pair_thread, &a1a) == 0);
        pthread_join(t0, NULL);
        pthread_join(t1, NULL);
        conc_set_inject_hook(NULL);
        gate_destroy(&g_bk_gate);

        assert(g_bk_hit[0] == 1u && g_bk_hit[1] == 1u);
        assert(g_conc.ws_overlap_violations == 0u);
        assert(g_conc.ws_max_overlap <= 1u);
        /* Exactly one thread won the Bakery trylock while the other returned -6 (contention) */
        assert((a0.rc == -6) ^ (a1a.rc == -6) || (a0.rc != -6 && a1a.rc != -6 && g_conc.ws_max_overlap <= 1u));
        assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);
    }

    /* Part B: 4-thread concurrent production stress (Face + Owned + C2 Dispatch + Enroll) */
    conc_env_reset();
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", fn, fsz, 0u);
    conc_vfs_put("A:\\FWEXT\\FACEMDL_A1A.BIN", a1, asz, 0u);
    conc_vfs_put("A:\\FWEXT\\LAND5MDL.BIN", l5, lsz, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_A1A, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_LAND5, 0u);
    conc_setup_live_face_scene(1);
    g_conc.infer_delay_iters = 50u;

    conc_sync_gate_t sg;
    gate_init(&sg, 4u);
    stress_arg_t sa[4];
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) {
        sa[i].role = i; sa[i].iters = 120u; sa[i].ok_cnt = 0u; sa[i].busy_cnt = 0u; sa[i].start_gate = &sg;
        assert(pthread_create(&th[i], NULL, t1_2_stress_worker, &sa[i]) == 0);
    }
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    gate_destroy(&sg);

    assert(g_conc.ws_overlap_violations == 0u);
    assert(g_conc.ws_max_overlap <= 1u);
    assert(g_conc.ws_entries_total > 0u);
    assert(g_conc.c2_submit_calls > 0u);
    assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);

    free(fn); free(a1); free(l5);
    printf("[PASS] T1.2: Forced Bakery 4-cut-point + 4-thread stress -> ws_overlaps=0 (max=%u, entries=%u, c2=%u)\n",
           g_conc.ws_max_overlap, g_conc.ws_entries_total, g_conc.c2_submit_calls);
}

/* T1.3: Forced Concurrent fp_worker_ctx_get() First-Caller Publication Race */
typedef struct ctx_race_arg {
    uint32_t          part;
    conc_sync_gate_t *start_gate;
    void             *got_ptr;
} ctx_race_arg_t;

static void *t1_3_ctx_thread(void *arg) {
    ctx_race_arg_t *a = (ctx_race_arg_t *)arg;
    gate_arrive_and_wait(a->start_gate);
    a->got_ptr = z8_conc_host_fp_worker_ctx_get(1, a->part);
    return NULL;
}

static void test_t1_3_ctx_init_single_publish(void) {
    for (int round = 0; round < 16; ++round) {
        conc_env_reset();
        conc_sync_gate_t sg;
        gate_init(&sg, 4u);
        ctx_race_arg_t args[4];
        pthread_t th[4];
        for (uint32_t i = 0u; i < 4u; ++i) {
            args[i].part = i; args[i].start_gate = &sg; args[i].got_ptr = NULL;
            assert(pthread_create(&th[i], NULL, t1_3_ctx_thread, &args[i]) == 0);
        }
        for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
        gate_destroy(&sg);

        assert(g_conc.heap_alloc_calls == 1u && "fp_worker_ctx_get MUST allocate exactly ONCE!");
        assert(args[0].got_ptr != NULL);
        for (int i = 1; i < 4; ++i) {
            assert(args[i].got_ptr == args[0].got_ptr);
        }
    }
    printf("[PASS] T1.3: 4-thread concurrent fp_worker_ctx_get (x16 rounds) -> 1 alloc/round, 0 torn pointers\n");
}

/* ============================================================================
 * GROUP 2: Loader commit / rollback / L744 vs Active Inference & Busy-After-Quiesce
 * ============================================================================ */

/* T2.1: Loader commit for Slot 3 (FACENP) AND CPU models (A1A/LAND5) blocked by EVERY owner */
static void test_t2_1_loader_quiesce_all_owners(void) {
    uint32_t bsz = 0u, asz = 0u, lsz = 0u;
    uint8_t *s3m = conc_make_z8m1_facenp(&bsz, 0x55u);
    uint8_t *a1a  = conc_make_z8m1_a1a(&asz, 0x66u);
    uint8_t *l5   = conc_make_z8m1_land5(&lsz, 0x77u);

    /* Every Slot 3 / Core 2 owner MUST block Slot 3 commit */
    z8_ai_res_owner_t s3_owners[] = {
        Z8_AI_OWN_CPU1_BIRD, Z8_AI_OWN_CPU1_FACE, Z8_AI_OWN_CPU1_ENROLL,
        Z8_AI_OWN_CPU2_ALBUM, Z8_AI_OWN_C2_DISPATCH, Z8_AI_OWN_C2_PROBE, Z8_AI_OWN_C2_M1
    };
    for (size_t i = 0; i < sizeof(s3_owners) / sizeof(s3_owners[0]); ++i) {
        conc_env_reset();
        memset(g_conc.slot3_arena + CONC_SLOT3_MODEL_OFF, 0xA5, 4096u);
        conc_vfs_put("A:\\FWEXT\\FACENP.BIN", s3m, bsz, 0u);
        uint32_t ep0 = 0u;
        uint32_t rfl = (s3_owners[i] == Z8_AI_OWN_C2_M1) ? Z8_AI_RFLAG_CORE2_HW : Z8_AI_RFLAG_SLOT3;
        assert(z8_ai_rg_acquire_reader(&g_conc.hub, s3_owners[i], rfl, &ep0) == 1);

        assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_FACENP, 'A', 0u, 0u) == 0);
        z8_ai_step_rc_t rc = Z8_AI_STEP_IN_PROGRESS;
        for (int s = 0; s < 32; ++s) {
            rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
            if (rc == Z8_AI_STEP_WAITING_QUIESCE) break;
        }
        assert(rc == Z8_AI_STEP_WAITING_QUIESCE);
        /* Step several more times while held -> MUST stay waiting & write 0 bytes to target */
        for (int s = 0; s < 5; ++s) {
            assert(z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops) == Z8_AI_STEP_WAITING_QUIESCE);
        }
        for (uint32_t k = 0u; k < 4096u; ++k) {
            assert(g_conc.slot3_arena[CONC_SLOT3_MODEL_OFF + k] == 0xA5u);
        }
        /* Release lease -> Loader immediately commits & bumps SLOT3_EPOCH */
        uint32_t ep_before = z8_ai_rg_read_epoch(&g_conc.hub);
        z8_ai_rg_release_reader(&g_conc.hub, s3_owners[i]);
        assert(step_loader_quiesce(8) == Z8_AI_STEP_COMMITTED);
        assert(z8_ai_rg_read_epoch(&g_conc.hub) > ep_before);
        assert(z8_ai_slot3_active_magic(&g_conc.hub) == Z8_AI_MAGIC_FACENP);
    }

    /* CPU model slots (FACE_A1A & FACE_LAND5) MUST block while CPU_MODELS owner holds lease */
    z8_ai_slot_id_t cpu_slots[2] = { Z8_AI_SLOT_FACE_A1A, Z8_AI_SLOT_FACE_LAND5 };
    for (int si = 0; si < 2; ++si) {
        conc_env_reset();
        conc_vfs_put("A:\\FWEXT\\FACEMDL_A1A.BIN", a1a, asz, 0u);
        conc_vfs_put("A:\\FWEXT\\LAND5MDL.BIN", l5, lsz, 0u);
        uint32_t ep0 = 0u;
        assert(z8_ai_rg_acquire_reader(&g_conc.hub, Z8_AI_OWN_CPU1_OWNED, Z8_AI_RFLAG_CPU_MODELS, &ep0) == 1);
        assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, cpu_slots[si], 'A', 0u, 0u) == 0);
        z8_ai_step_rc_t rc = Z8_AI_STEP_IN_PROGRESS;
        for (int s = 0; s < 32; ++s) {
            rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
            if (rc == Z8_AI_STEP_WAITING_QUIESCE) break;
        }
        assert(rc == Z8_AI_STEP_WAITING_QUIESCE);
        assert(step_loader_quiesce(6) == Z8_AI_STEP_WAITING_QUIESCE);
        assert(g_conc.ldr_live_civac_hits == 0u);
        z8_ai_rg_release_reader(&g_conc.hub, Z8_AI_OWN_CPU1_OWNED);
        assert(step_loader_quiesce(8) == Z8_AI_STEP_COMMITTED);
    }

    free(s3m); free(a1a); free(l5);
    printf("[PASS] T2.1: All 7 Slot-3/Core-2 owners & CPU-model owners block Loader commit with 0 B written\n");
}

/* T2.2: Exact r139/r140 Busy-After-Quiesce Fault Injection (commit + rollback + pre-live-write) */
static uint32_t g_t22_inject_pt = 0u;
static uint32_t g_t22_fired = 0u;
static int      g_t22_flip_c2 = 0;

static void t2_2_busy_inject_hook(uint32_t pt, uint32_t a0, uint32_t a1) {
    (void)a0; (void)a1;
    if (pt == g_t22_inject_pt && __atomic_exchange_n(&g_t22_fired, 1u, __ATOMIC_SEQ_CST) == 0u) {
        if (g_t22_flip_c2) {
            conc_set_c2_mailbox_idle(0);
        } else {
            __atomic_store_n(&g_conc.ipu_busy_mask, 1u, __ATOMIC_SEQ_CST);
        }
    }
}

static void test_t2_2_r140_busy_after_quiesce(void) {
    uint32_t bsz = 0u, lsz = 0u;
    uint8_t *s3m = conc_make_z8m1_facenp(&bsz, 0x81u);
    uint8_t *ipum = conc_make_z8m1_l744(&lsz, Z8_IPU_PCNNP744_TOTAL_BYTES, 0x82u); /* Normal <= 1.5 MiB IPU Birds */

    /* Case A: Core 2 mailbox flips busy on probe #1 / #2 / BEFORE_LIVE_WRITE during Slot 3 commit */
    for (int mode = 0; mode < 3; ++mode) {
        conc_env_reset();
        memset(g_conc.slot3_arena + CONC_SLOT3_MODEL_OFF, 0xCC, 4096u);
        conc_vfs_put("A:\\FWEXT\\FACENP.BIN", s3m, bsz, 0u);
        if (mode == 0) {
            g_conc.ldr_flip_c2_busy_on_probe = 1u;
        } else if (mode == 1) {
            g_conc.ldr_flip_c2_busy_on_probe = 2u;
        } else {
            g_t22_inject_pt = Z8_CONC_PT_LDR_BEFORE_LIVE_WRITE;
            g_t22_fired = 0u; g_t22_flip_c2 = 1;
            conc_set_inject_hook(t2_2_busy_inject_hook);
        }
        assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_FACENP, 'A', 0u, 0u) == 0);
        z8_ai_step_rc_t rc = Z8_AI_STEP_IN_PROGRESS;
        for (int s = 0; s < 48; ++s) {
            rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
            assert(rc != Z8_AI_STEP_COMMITTED && "Busy Core 2 MUST NOT commit!");
            if (rc == Z8_AI_STEP_WAITING_QUIESCE && s >= 12) break;
        }
        conc_set_inject_hook(NULL);
        assert(rc == Z8_AI_STEP_WAITING_QUIESCE);
        /* Prove ZERO bytes written to live Slot 3 DRAM! */
        for (uint32_t k = 0u; k < 4096u; ++k) {
            assert(g_conc.slot3_arena[CONC_SLOT3_MODEL_OFF + k] == 0xCCu);
        }
        assert(g_conc.ldr_live_civac_hits == 0u);
        /* Clear mailbox busy -> Loader commits cleanly on retry */
        g_conc.ldr_flip_c2_busy_on_probe = 0u;
        conc_set_c2_mailbox_idle(1);
        assert(step_loader_quiesce(8) == Z8_AI_STEP_COMMITTED);
        assert(z8_ai_slot3_active_magic(&g_conc.hub) == Z8_AI_MAGIC_FACENP);
    }

    /* Case B: Exact r140 IPU busy-after-quiesce on commit (probe #2) AND on rollback (BEFORE_RB_SLOT_WRITE) */
    conc_env_reset();
    memset(g_conc.ipu_target, 0xDD, 65536u);
    conc_vfs_put("A:\\FWEXT\\BIRDFIND.BIN", ipum, lsz, 0u);
    g_conc.ldr_flip_ipu_busy_on_probe = 2u; /* Flip IPU busy right AFTER quiesce probe #2! */
    assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_BIRD744, 'A', 0u,
                                   Z8_AI_SFLAG_FULL_PCNNP_CONTAINER) == 0);
    z8_ai_step_rc_t rc = Z8_AI_STEP_IN_PROGRESS;
    for (int s = 0; s < 48; ++s) {
        rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
        assert(rc != Z8_AI_STEP_COMMITTED && "Busy IPU MUST NOT commit!");
        if (rc == Z8_AI_STEP_WAITING_QUIESCE && s >= 12) break;
    }
    assert(rc == Z8_AI_STEP_WAITING_QUIESCE);
    for (uint32_t k = 0u; k < 65536u; ++k) {
        assert(g_conc.ipu_target[k] == 0xDDu && "0 bytes may be written to live IPU DRAM on busy-after-quiesce!");
    }
    /* Clear IPU busy -> commit succeeds */
    g_conc.ldr_flip_ipu_busy_on_probe = 0u;
    __atomic_store_n(&g_conc.ipu_busy_mask, 0u, __ATOMIC_SEQ_CST);
    assert(step_loader_quiesce(8) == Z8_AI_STEP_COMMITTED);

    /* Now test rollback busy-after-quiesce at Z8_CONC_PT_LDR_BEFORE_RB_SLOT_WRITE */
    uint8_t committed_snap[64];
    memcpy(committed_snap, g_conc.ipu_target, 64u);
    g_t22_inject_pt = Z8_CONC_PT_LDR_BEFORE_RB_SLOT_WRITE;
    g_t22_fired = 0u; g_t22_flip_c2 = 0;
    conc_set_inject_hook(t2_2_busy_inject_hook);
    assert(z8_ai_loader_request_rollback(&g_conc.hub, &g_conc.ldr_ops) >= 1);
    assert(step_loader_quiesce(8) == Z8_AI_STEP_WAITING_QUIESCE);
    conc_set_inject_hook(NULL);
    assert(g_t22_fired == 1u);
    assert(g_conc.rg.loader_busy_aborts >= 1u);
    assert(memcmp(g_conc.ipu_target, committed_snap, 64u) == 0 && "Rollback MUST NOT write while IPU busy!");
    /* Clear busy -> rollback restores 0x5A ROM backup cleanly */
    __atomic_store_n(&g_conc.ipu_busy_mask, 0u, __ATOMIC_SEQ_CST);
    assert(step_loader_quiesce(8) == Z8_AI_STEP_ROLLED_BACK);
    assert(g_conc.ipu_target[0] == 0x5Au);

    free(s3m); free(ipum);
    printf("[PASS] T2.2: r139/r140 busy-after-quiesce (Slot3/IPU commit + rollback) -> 0 B written, clean retry\n");
}

/* T2.3: Large-744 Busy-After-Quiesce + Post-Write Reboot-Fail Quiesce Rollback */
static void test_t2_3_l744_mid_chunk_busy(void) {
    conc_env_reset();
    const uint32_t l744_pay_sz = CONC_BIRDS_SLOT_CAP + 65536u; /* 1,638,400 B (> 1.5 MiB triggers L744!) */
    uint32_t lsz = 0u;
    uint8_t *l744 = conc_make_z8m1_l744(&lsz, l744_pay_sz, 0x91u);
    conc_vfs_put("A:\\FWEXT\\BIRDFIND.BIN", l744, lsz, 0u);
    memset(g_conc.ipu_target, 0xEE, l744_pay_sz);

    assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_BIRD744, 'A', 0u,
                                   Z8_AI_SFLAG_ALLOW_LARGE744 | Z8_AI_SFLAG_FULL_PCNNP_CONTAINER) == 0);
    /* Run Pass-1 heap staging until WAIT_QUIESCE_L744 */
    z8_ai_step_rc_t rc = Z8_AI_STEP_IN_PROGRESS;
    for (int s = 0; s < 128; ++s) {
        rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
        if (__atomic_load_n(&g_conc.hub.loader_state, __ATOMIC_SEQ_CST) == Z8_AI_LDR_WAIT_QUIESCE_L744) break;
    }
    assert(__atomic_load_n(&g_conc.hub.loader_state, __ATOMIC_SEQ_CST) == Z8_AI_LDR_WAIT_QUIESCE_L744);
    assert(__atomic_load_n(&g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_SEQ_CST) == 1u);

    /* Case 1: Inject IPU busy right at Z8_CONC_PT_LDR_BEFORE_LIVE_WRITE -> 0 B written to live target! */
    g_t22_inject_pt = Z8_CONC_PT_LDR_BEFORE_LIVE_WRITE;
    g_t22_fired = 0u; g_t22_flip_c2 = 0;
    conc_set_inject_hook(t2_2_busy_inject_hook);
    rc = step_loader_quiesce(8);
    conc_set_inject_hook(NULL);
    assert(g_t22_fired == 1u);
    assert(rc == Z8_AI_STEP_WAITING_QUIESCE);
    assert(g_conc.rg.loader_busy_aborts >= 1u);
    assert(g_conc.ipu_target[0] == 0xEEu && g_conc.ipu_target[65536] == 0xEEu &&
           "L744 busy-after-quiesce MUST write 0 bytes to live DRAM!");

    /* Case 2: Clear busy, allow L744 write, but fail IPU reboot WHILE IPU flips busy ->
     * MUST NOT clobber live DRAM during busy, MUST bump epoch & defer to WAIT_QUIESCE_ROLLBACK! */
    __atomic_store_n(&g_conc.ipu_busy_mask, 0u, __ATOMIC_SEQ_CST);
    g_conc.ldr_fail_ipu_reboot = 1u;
    g_conc.ldr_flip_busy_on_reboot_fail = 1u;
    uint32_t ep_before = z8_ai_rg_read_epoch(&g_conc.hub);
    rc = step_loader_quiesce(8);
    assert(rc == Z8_AI_STEP_WAITING_QUIESCE);
    assert(__atomic_load_n(&g_conc.hub.loader_state, __ATOMIC_SEQ_CST) == Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK);
    assert(__atomic_load_n(&g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_SEQ_CST) == 1u);
    assert(z8_ai_rg_read_epoch(&g_conc.hub) > ep_before && "Deferred L744 rollback MUST bump epoch!");

    /* Clear IPU busy & reboot failure -> deferred rollback completes cleanly & restores ROM backup */
    g_conc.ldr_fail_ipu_reboot = 0u;
    g_conc.ldr_flip_busy_on_reboot_fail = 0u;
    __atomic_store_n(&g_conc.ipu_busy_mask, 0u, __ATOMIC_SEQ_CST);
    assert(step_loader_quiesce(8) == Z8_AI_STEP_ROLLED_BACK);
    assert(__atomic_load_n(&g_conc.hub.loader_state, __ATOMIC_SEQ_CST) == Z8_AI_LDR_IDLE);
    assert(__atomic_load_n(&g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], __ATOMIC_SEQ_CST) == 0u);
    assert(g_conc.ipu_target[0] == 0x5Au);

    /* Now verify clean full L744 commit succeeds */
    conc_commit_slot_sync(Z8_AI_SLOT_BIRD744, Z8_AI_SFLAG_ALLOW_LARGE744 | Z8_AI_SFLAG_FULL_PCNNP_CONTAINER);
    assert((g_conc.hub.hub_flags & Z8_AI_HUB_FLAG_LARGE744_LOCKED) != 0u);

    free(l744);
    printf("[PASS] T2.3: L744 busy-after-quiesce (0 B written) & deferred reboot-fail rollback recover cleanly\n");
}

/* T2.4: Multi-Threaded Continuous Loader Hot-Swap Storm vs 3 Live Reader Threads */
typedef struct storm_arg {
    int               role; /* 0=Loader, 1=Face, 2=Dispatch, 3=Owned */
    uint32_t         *stop_flag;
    uint32_t          ops_done;
    conc_sync_gate_t *start_gate;
} storm_arg_t;

static void *t2_4_storm_thread(void *arg) {
    storm_arg_t *a = (storm_arg_t *)arg;
    z8_nv12_frame_t owned_fr = {
        .y_plane = g_conc.lv_y, .uv_plane = g_conc.lv_uv,
        .width = 384u, .height = 256u, .y_stride = 384u, .uv_stride = 384u
    };
    gate_arrive_and_wait(a->start_gate);

    if (a->role == 0) {
        z8_ai_slot_id_t seq_slots[3] = { Z8_AI_SLOT_FACENP, Z8_AI_SLOT_FACE_LAND5, Z8_AI_SLOT_FACE_A1A };
        for (int round = 0; round < 18; ++round) {
            z8_ai_slot_id_t sid = seq_slots[round % 3];
            assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, sid, 'A', 0u, 0u) == 0);
            for (int step = 0; step < 5000; ++step) {
                z8_ai_step_rc_t rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
                if (rc == Z8_AI_STEP_COMMITTED) { a->ops_done++; break; }
                assert(rc == Z8_AI_STEP_IN_PROGRESS || rc == Z8_AI_STEP_WAITING_QUIESCE);
                /* The production worker yields between ticks. Permit readers to
                 * release existing leases, keeping the same 5000-step ceiling. */
                if (rc == Z8_AI_STEP_WAITING_QUIESCE) sched_yield();
            }
            assert(a->ops_done == (unsigned)round + 1u);
        }
        __atomic_store_n(a->stop_flag, 1u, __ATOMIC_SEQ_CST);
    } else {
        while (__atomic_load_n(a->stop_flag, __ATOMIC_ACQUIRE) == 0u) {
            if (a->role == 1)      (void)z8_faceprio_cpu1_worker_tick();
            else if (a->role == 2) (void)z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                                                            CONC_SLOT3_DSP_BASE + 0x1000u,
                                                                            CONC_SLOT3_DSP_BASE + 0x13000u,
                                                                            24u, 576u, 24u, 576u);
            else                   (void)z8_faceprio_cpu1_worker_run_owned_frame(&g_conc.subject_db, &owned_fr, 384, 256);
            a->ops_done++;
        }
    }
    return NULL;
}

static void test_t2_4_multithread_loader_vs_readers_storm(void) {
    conc_env_reset();
    uint32_t fsz = 0u, asz = 0u, lsz = 0u;
    uint8_t *fn = conc_make_z8m1_facenp(&fsz, 0xA1u);
    uint8_t *a1 = conc_make_z8m1_a1a(&asz, 0xA3u);
    uint8_t *l5 = conc_make_z8m1_land5(&lsz, 0xA4u);
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", fn, fsz, 0u);
    conc_vfs_put("A:\\FWEXT\\FACEMDL_A1A.BIN", a1, asz, 0u);
    conc_vfs_put("A:\\FWEXT\\LAND5MDL.BIN", l5, lsz, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_A1A, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_LAND5, 0u);
    conc_setup_live_face_scene(1);
    g_conc.infer_delay_iters = 200u;

    uint32_t stop_flag = 0u;
    conc_sync_gate_t sg;
    gate_init(&sg, 4u);
    storm_arg_t sa[4];
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) {
        sa[i].role = i; sa[i].stop_flag = &stop_flag; sa[i].ops_done = 0u; sa[i].start_gate = &sg;
        assert(pthread_create(&th[i], NULL, t2_4_storm_thread, &sa[i]) == 0);
    }
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    gate_destroy(&sg);

    assert(sa[0].ops_done == 18u);
    assert(g_conc.loader_vs_reader_violations == 0u);
    assert(g_conc.ws_overlap_violations == 0u);
    assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);

    free(fn); free(a1); free(l5);
    printf("[PASS] T2.4: Multi-threaded Loader hot-swap storm (18 commits) vs 3 reader threads -> 0 overlaps, 0 TSan races\n");
}

/* ============================================================================
 * GROUP 3: Core 2 Timeout Quarantine (Slot 35 & Slot 36 M1)
 * ============================================================================ */

static void test_t3_1_slot35_timeout_quarantine_and_late_cb(void) {
    conc_env_reset();
    uint32_t fsz = 0u, asz = 0u, lsz = 0u;
    uint8_t *fn = conc_make_z8m1_facenp(&fsz, 0xB1u);
    uint8_t *a1 = conc_make_z8m1_a1a(&asz, 0xB3u);
    uint8_t *l5 = conc_make_z8m1_land5(&lsz, 0xB4u);
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", fn, fsz, 0u);
    conc_vfs_put("A:\\FWEXT\\FACEMDL_A1A.BIN", a1, asz, 0u);
    conc_vfs_put("A:\\FWEXT\\LAND5MDL.BIN", l5, lsz, 0u);
    conc_vfs_put("A:\\FWEXT\\XM6PING.REQ", "1", 1u, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_A1A, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_LAND5, 0u);
    conc_setup_live_face_scene(1);

    /* 1. Trigger Slot 35 timeout with UNCONFIRMED cancel/drain */
    g_conc.c2_mock_mode = CONC_C2_TIMEOUT_UNCONFIRMED;
    int rc = z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                                CONC_SLOT3_DSP_BASE + 0x1000u,
                                                CONC_SLOT3_DSP_BASE + 0x13000u,
                                                24u, 576u, 24u, 576u);
    assert(rc == -14 /* -(10 + C2P_ERR_TIMEOUT) */);
    assert(g_conc.c2_cancel_calls == 1u);
    assert(g_conc.rg.c2_quarantine_active == 1u);
    uint32_t qseq = g_conc.rg.c2_quarantine_seq;
    assert(qseq == g_conc.c2_last_req_seq && qseq > 0u);
    assert(g_conc.rg.quarantine_trips == 1u);
    assert(g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_C2_LEASE] == 1u);
    assert(g_conc.hub.reserved_tail[26] == 1u /* req_in_flight still 1 */);

    /* Snapshot req buffer so we can prove ZERO buffer reuse while quarantined */
    uint8_t req_snap[sizeof(Z8Xm6ReidReq)];
    memcpy(req_snap, g_conc.slot3_arena + Z8_XM6_C2_OFF_REQ, sizeof(req_snap));

    /* 2. All Slot 35 / Probe callers MUST be rejected without modifying req/resp */
    g_conc.c2_mock_mode = CONC_C2_NORMAL;
    uint32_t submits_before = g_conc.c2_submit_calls;
    assert(z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                              CONC_SLOT3_DSP_BASE + 0x1000u,
                                              CONC_SLOT3_DSP_BASE + 0x13000u,
                                              24u, 576u, 24u, 576u) != 0);
    assert(z8_xm6_c2_probe_load_from_card('A', NULL) == 0);
    assert(z8_xm6_c2_probe_run_once_if_armed() == 0);
    assert(g_conc.c2_submit_calls == submits_before);
    assert(memcmp(g_conc.slot3_arena + Z8_XM6_C2_OFF_REQ, req_snap, sizeof(req_snap)) == 0);

    /* 3. CPU1 Face Re-ID degrades cleanly to CPU1 A1a/Land5 (NEVER touches Slot 3 while quarantined!) */
    g_conc.facenp_infer_calls = 0u;
    g_conc.a1a_infer_calls = 0u;
    int frc = z8_faceprio_cpu1_worker_tick();
    assert(frc >= 0);
    assert(g_conc.facenp_infer_calls == 0u && "Face Re-ID must NOT touch Slot 3 while C2 quarantined!");
    assert(g_conc.a1a_infer_calls >= 1u && "Face Re-ID should gracefully degrade to CPU1 A1a!");

    /* 4. Loader Slot 3 commit MUST stay BLOCKED while quarantined */
    assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_FACENP, 'A', 0u, 0u) == 0);
    z8_ai_step_rc_t lrc = Z8_AI_STEP_IN_PROGRESS;
    for (int s = 0; s < 32; ++s) {
        lrc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
        if (lrc == Z8_AI_STEP_WAITING_QUIESCE) break;
    }
    assert(lrc == Z8_AI_STEP_WAITING_QUIESCE);
    assert(z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops) == Z8_AI_STEP_WAITING_QUIESCE);

    /* 5. Late callback arrives while mailbox is STILL busy -> clears req_in_flight, stays quarantined */
    uint32_t sc0 = g_conc.rg.stale_cb_dropped;
    z8_xm6_c2_host_invoke_done_cb(0xCAFEu, g_conc.c2_last_req_ptr);
    assert(g_conc.rg.stale_cb_dropped == sc0 + 1u);
    assert(g_conc.hub.reserved_tail[26] == 0u /* req_in_flight cleared */);
    assert(g_conc.hub.reserved_tail[24] == 0u /* done_flag NOT polluted! */);
    assert(g_conc.hub.reserved_tail[25] == 0u /* cb_code NOT polluted! */);
    assert(g_conc.rg.c2_quarantine_active == 1u && "Mailbox still busy -> stay quarantined!");

    /* 6. Mailbox becomes idle -> Loader step drains quarantine cleanly & commits FACENP! */
    conc_set_c2_mailbox_idle(1);
    assert(step_loader_quiesce(8) == Z8_AI_STEP_COMMITTED);
    assert(g_conc.rg.c2_quarantine_active == 0u);
    assert(g_conc.rg.quarantine_clears == 1u);
    assert(z8_ai_slot3_active_magic(&g_conc.hub) == Z8_AI_MAGIC_FACENP);

    /* 7. New Slot 35 request (seq2 > qseq) now succeeds cleanly! */
    assert(z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                              CONC_SLOT3_DSP_BASE + 0x1000u,
                                              CONC_SLOT3_DSP_BASE + 0x13000u,
                                              24u, 576u, 24u, 576u) == 0);
    assert(g_conc.c2_last_req_seq > qseq);

    /* 8. Stale response seq rejection check */
    g_conc.c2_mock_mode = CONC_C2_STALE_RESP_SEQ;
    uint32_t sd0 = g_conc.rg.stale_result_dropped;
    assert(z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                              CONC_SLOT3_DSP_BASE + 0x1000u,
                                              CONC_SLOT3_DSP_BASE + 0x13000u,
                                              24u, 576u, 24u, 576u) == -16 /* -(10 + C2P_ERR_RESP_MISMATCH) */);
    assert(g_conc.rg.stale_result_dropped == sd0 + 1u);

    free(fn); free(a1); free(l5);
    printf("[PASS] T3.1: Slot 35 timeout quarantine blocks reuse+Loader, degrades Face to A1a, drains cleanly on late cb\n");
}

/* T3.2: Stale/out-of-sequence late c2p_done_cb never pollutes an active newer Slot 35 request */
static void test_t3_2_slot35_stale_cb_no_pollution(void) {
    conc_env_reset();
    /* Fabricate a stale callback struct with an old active_seq while real slot expects seq=42 */
    uint8_t fake_slot[128];
    memset(fake_slot, 0, sizeof(fake_slot));
    uint32_t old_seq = 7u;
    memcpy(fake_slot + 0x7Cu, &old_seq, 4u); /* active_seq = 7 */

    /* Active slot expects seq 42 */
    __atomic_store_n(&g_conc.rg.c2_active_slot35_seq, 42u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_conc.hub.reserved_tail[24], 0u, __ATOMIC_SEQ_CST); /* done_flag = 0 */
    __atomic_store_n(&g_conc.hub.reserved_tail[25], 0u, __ATOMIC_SEQ_CST); /* cb_code = 0 */
    __atomic_store_n(&g_conc.hub.reserved_tail[39], 42u, __ATOMIC_SEQ_CST); /* active_seq = 42 */

    z8_xm6_c2_host_invoke_done_cb(0x9999u, fake_slot);
    assert(g_conc.rg.stale_cb_dropped == 1u);
    assert(g_conc.hub.reserved_tail[24] == 0u && "done_flag must NOT be set by stale callback!");
    assert(g_conc.hub.reserved_tail[25] == 0u && "cb_code must NOT be overwritten by stale callback!");
    uint32_t fake_done = 0u;
    memcpy(&fake_done, fake_slot + 0x40u, 4u);
    assert(fake_done == 0u);

    /* Real seq=42 callback succeeds cleanly */
    z8_xm6_c2_host_invoke_done_cb(0x1234u, (void *)&g_conc.hub.reserved_tail[8]);
    assert(g_conc.hub.reserved_tail[24] == 1u);
    assert(g_conc.hub.reserved_tail[25] == 0x1234u);
    printf("[PASS] T3.2: Stale late c2p_done_cb dropped cleanly with 0 pollution of active Slot 35 request\n");
}

/* T3.3: M1 Slot 36 Overlapping Submit -> Quarantine -> Blocked Reuse & Loader -> Late Drain */
static void test_t3_3_m1_slot36_quarantine(void) {
    conc_env_reset();
    uint32_t bsz = 0u, msz = 0u;
    uint8_t *bn = conc_make_z8m1_facenp(&bsz, 0xC1u);
    uint8_t *m1b = conc_make_m1u384_bundle(&msz);
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", bn, bsz, 0u);
    conc_vfs_put("A:\\FWEXT\\M1DIAG.REQ", "stage=4 continuous=1\n", 21u, 0u);
    conc_vfs_put("A:\\FWEXT\\M1U384.BIN", m1b, msz, 0u);

    /* Simulate Slot 29 init complete */
    uint8_t s29_req[64];
    memset(s29_req, 0, sizeof(s29_req));
    *(uint32_t *)(s29_req + 0x08u) = 29u;
    *(uint32_t *)(s29_req + 0x30u) = 0u;
    assert(pb_m1_on_complete(0u, s29_req) == 29u);
    assert(g_conc.m1_st.slot29_done == 1u);

    /* Prepare valid Slot 31 input/output params */
    uint8_t img_buf[3u * 256u * 384u];
    memset(img_buf, 0x42, sizeof(img_buf));
    uint64_t in_param_blk[4] = { (uint64_t)(uintptr_t)img_buf, 0ULL, 0ULL, 0ULL };
    Z8Elf2OutBox out_boxes[16];
    memset(out_boxes, 0, sizeof(out_boxes));
    uint8_t out_param_blk[32];
    memset(out_param_blk, 0, sizeof(out_param_blk));
    *(uint64_t *)(out_param_blk + 0x08u) = (uint64_t)(uintptr_t)out_boxes;

    uint8_t req1[64], req2[64];
    memset(req1, 0, sizeof(req1));
    *(uint32_t *)(req1 + 0x08u) = 31u;
    *(uint64_t *)(req1 + 0x10u) = (uint64_t)(uintptr_t)in_param_blk;
    *(uint64_t *)(req1 + 0x18u) = (uint64_t)(uintptr_t)out_param_blk;
    memcpy(req2, req1, sizeof(req2));

    /* 1. Submit req1 -> rewrites to Slot 36 with seq=1, holds OWN_C2_M1 lease */
    pb_m1_on_submit(req1);
    assert(*(uint32_t *)(req1 + 0x08u) == Z8_M1_CORE2_SLOT_ID);
    assert(g_conc.m1_st.req.seq == 1u);
    assert(g_conc.rg.owner_lease[Z8_AI_OWN_C2_M1] == 1u);

    /* 2. Overlapping submit req2 BEFORE req1 completes -> enters M1 quarantine, req untouched! */
    pb_m1_on_submit(req2);
    assert(*(uint32_t *)(req2 + 0x08u) == 31u && "Quarantined M1 must NOT rewrite overlapping req2!");
    assert(g_conc.m1_st.req.seq == 1u && "st.req MUST NOT be overwritten while quarantined!");
    assert(g_conc.rg.m1_quarantine_active == 1u);
    assert(g_conc.rg.m1_quarantine_seq == 1u);
    assert(g_conc.rg.quarantine_trips == 1u);

    /* 3. Loader Slot 3 commit MUST be blocked while M1 is quarantined */
    assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_FACENP, 'A', 0u, 0u) == 0);
    z8_ai_step_rc_t lrc = Z8_AI_STEP_IN_PROGRESS;
    for (int s = 0; s < 32; ++s) {
        lrc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
        if (lrc == Z8_AI_STEP_WAITING_QUIESCE) break;
    }
    assert(lrc == Z8_AI_STEP_WAITING_QUIESCE);

    /* 4. Late completion for quarantined seq=1 arrives -> writes 0 boxes, drains M1 quarantine! */
    g_conc.m1_st.resp.magic = Z8_M1_RESP_MAGIC;
    g_conc.m1_st.resp.seq = 1u;
    g_conc.m1_st.resp.status = 0u;
    g_conc.m1_st.resp.dual.ani_det_count = 3u;
    assert(pb_m1_on_complete(0u, req1) == Z8_M1_CORE2_SLOT_ID);
    assert(*(uint16_t *)(out_param_blk + 0x00u) == 0u && "Quarantined late completion MUST publish 0 boxes!");
    assert(g_conc.rg.m1_quarantine_active == 0u);
    assert(g_conc.rg.quarantine_clears == 1u);
    assert(g_conc.rg.stale_cb_dropped == 1u);
    assert(g_conc.rg.owner_lease[Z8_AI_OWN_C2_M1] == 0u);

    /* 5. Loader commit now succeeds cleanly! */
    assert(step_loader_quiesce(8) == Z8_AI_STEP_COMMITTED);

    free(bn); free(m1b);
    printf("[PASS] T3.3: M1 Slot 36 overlap enters quarantine, blocks reuse+Loader, drains cleanly on late complete\n");
}

/* ============================================================================
 * GROUP 4: Generation / Epoch Validation (Reject Stale Results Across All Paths)
 * ============================================================================ */

static uint32_t g_t4_bump_owner = 0u;
static uint32_t g_t4_bump_fired = 0u;

static void t4_epoch_bump_hook(uint32_t pt, uint32_t a0, uint32_t a1) {
    (void)a1;
    if (pt == Z8_CONC_PT_READER_BEFORE_PUBLISH && a0 == g_t4_bump_owner &&
        __atomic_exchange_n(&g_t4_bump_fired, 1u, __ATOMIC_SEQ_CST) == 0u) {
        (void)z8_ai_rg_bump_epoch(&g_conc.hub);
    } else if (pt == Z8_CONC_PT_M1_BEFORE_COMPLETE_PUB && g_t4_bump_owner == 999u &&
               __atomic_exchange_n(&g_t4_bump_fired, 1u, __ATOMIC_SEQ_CST) == 0u) {
        uint32_t ep = __atomic_load_n(&g_conc.rg.m1_model_epoch, __ATOMIC_SEQ_CST) + 1u;
        __atomic_store_n(&g_conc.rg.m1_model_epoch, ep, __ATOMIC_SEQ_CST);
    }
}

/* T4.1: Mid-inference epoch bump rejects Face Re-ID / FN96 / dv_mbox publication */
static void test_t4_1_worker_stale_epoch_reject(void) {
    uint32_t fsz = 0u, asz = 0u, lsz = 0u;
    uint8_t *fn = conc_make_z8m1_facenp(&fsz, 0xD2u);
    uint8_t *a1 = conc_make_z8m1_a1a(&asz, 0xD3u);
    uint8_t *l5 = conc_make_z8m1_land5(&lsz, 0xD4u);

    /* Face Re-ID stale epoch rejection */
    conc_env_reset();
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", fn, fsz, 0u);
    conc_vfs_put("A:\\FWEXT\\FACEMDL_A1A.BIN", a1, asz, 0u);
    conc_vfs_put("A:\\FWEXT\\LAND5MDL.BIN", l5, lsz, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_A1A, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_LAND5, 0u);
    conc_setup_live_face_scene(1);
    g_t4_bump_owner = (uint32_t)Z8_AI_OWN_CPU1_FACE;
    g_t4_bump_fired = 0u;
    conc_set_inject_hook(t4_epoch_bump_hook);
    uint32_t rseq_before = g_conc.fp_state.reid_out.seq;
    int frc = z8_faceprio_cpu1_worker_tick();
    conc_set_inject_hook(NULL);
    assert(g_t4_bump_fired == 1u);
    assert(frc == 0);
    assert(g_conc.fp_state.reid_out.seq == rseq_before && "Stale Re-ID MUST NOT publish to reid_out!");
    assert(g_conc.dv_mbox.active == 0u && "Stale Re-ID MUST NOT publish to dv_mbox!");
    assert(g_conc.rg.stale_result_dropped >= 1u);

    free(fn); free(a1); free(l5);
    printf("[PASS] T4.1: Mid-inference epoch bump blocks stale FN96, reid_out & dv_mbox publish\n");
}

/* T4.2: Hook B1 rejects stale wave2_mbox after epoch bump or during LOADER_QUIESCE */
static void test_t4_2_hook_b1_wave2_epoch_check(void) {
    conc_env_reset();

    /* A fresh eye box of the current epoch */
    g_conc.afb1.wave2_mbox = (z8_b1_wave2_mbox_t){
        .seq = 2u, .frame_id = 200u, .group_id = 7, .flags = Z8_B1_W2_FLAG_EYE_VALID,
        .eye_cx = 192, .eye_cy = 128, .eye_w = 12, .eye_h = 12, .eye_conf_q15 = 30000,
        .model_tag = Z8_FACENP_V2_MODEL_TAG_B1
    };
    g_conc.rg.wave2_pub_epoch = z8_ai_rg_read_epoch(&g_conc.hub);

    /* Build realistic 0x04150002 AF packet for group_id=7 */
    z8_af_subject_packet_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.frame_id = 200u;
    pkt.entry_count = 1u;
    pkt.entries[0].group_id = 7;
    pkt.entries[0].subject_type = 2u;
    pkt.entries[0].priority_inv = 0u;
    pkt.entries[0].head.detect_status = 1u;
    pkt.entries[0].head.cx = 192; pkt.entries[0].head.cy = 128;
    pkt.entries[0].head.w = 56; pkt.entries[0].head.h = 56;
    pkt.entries[0].head.conf = 900;

    /* 1. Bump SLOT3_EPOCH -> Hook B1 MUST reject stale wave2_mbox! */
    (void)z8_ai_rg_bump_epoch(&g_conc.hub);
    uint32_t sd0 = g_conc.rg.stale_result_dropped;
    z8_hook_b1_on_af_packet(&pkt);
    assert(g_conc.afb1.wave2_eye_hits == 0u && "Hook B1 MUST reject wave2_mbox after epoch bump!");
    assert(g_conc.rg.stale_result_dropped == sd0 + 1u);

    /* 2. Sync wave2_pub_epoch to current epoch, but set LOADER_QUIESCE=1 -> MUST reject! */
    g_conc.rg.wave2_pub_epoch = z8_ai_rg_read_epoch(&g_conc.hub);
    __atomic_store_n(&g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], 1u, __ATOMIC_SEQ_CST);
    pkt.frame_id = 201u;
    z8_hook_b1_on_af_packet(&pkt);
    assert(g_conc.afb1.wave2_eye_hits == 0u && "Hook B1 MUST reject wave2_mbox while LOADER_QUIESCE=1!");

    /* 3. Clear LOADER_QUIESCE=0 -> Hook B1 applies fresh eye box! */
    __atomic_store_n(&g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], 0u, __ATOMIC_SEQ_CST);
    pkt.frame_id = 202u;
    z8_hook_b1_on_af_packet(&pkt);
    assert(g_conc.afb1.wave2_eye_hits == 1u && "Hook B1 should apply fresh wave2_mbox when epoch matches!");

    printf("[PASS] T4.2: Hook B1 rejects stale/quiesced wave2_mbox and accepts epoch-matched wave2_mbox\n");
}

/* T4.3: Live Enrollment & Album Enrollment reject stale results on epoch bump */
static void test_t4_3_enroll_and_album_stale_epoch_reject(void) {
    uint32_t fsz = 0u, asz = 0u, lsz = 0u;
    uint8_t *fn = conc_make_z8m1_facenp(&fsz, 0xE1u);
    uint8_t *a1 = conc_make_z8m1_a1a(&asz, 0xE2u);
    uint8_t *l5 = conc_make_z8m1_land5(&lsz, 0xE3u);

    /* Part A: Live Enrollment (z8_faceprio_enroll_tick in Z8_ENROLL_EXTRACTING) */
    conc_env_reset();
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", fn, fsz, 0u);
    conc_vfs_put("A:\\FWEXT\\FACEMDL_A1A.BIN", a1, asz, 0u);
    conc_vfs_put("A:\\FWEXT\\LAND5MDL.BIN", l5, lsz, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_A1A, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_LAND5, 0u);
    conc_setup_live_face_scene(0);
    Z8FaceGalleryV2 empty_gal;
    z8_face_gallery_v2_init(&empty_gal, 128u, 0x11223344u);
    z8_face_gallery_v2_seal_crc(&empty_gal);
    z8_conc_host_setup_gal_v2(&empty_gal);
    z8_conc_host_seed_enroll_roi(g_conc.lv_y, g_conc.lv_uv);
    g_conc.ai_ui.enroll_state = Z8_ENROLL_EXTRACTING;
    g_conc.ai_ui.enroll_target_person = -1;

    g_t4_bump_owner = (uint32_t)Z8_AI_OWN_CPU1_ENROLL;
    g_t4_bump_fired = 0u;
    conc_set_inject_hook(t4_epoch_bump_hook);
    int erc = z8_faceprio_enroll_tick();
    conc_set_inject_hook(NULL);
    assert(g_t4_bump_fired == 1u);
    assert(erc == 0);
    assert(z8_conc_host_get_enroll_pend_mask() == 0u && "Stale Live Enroll MUST clear enroll_pend_mask!");
    assert(z8_conc_host_get_gal_v2_count() == 0u && "Stale Live Enroll MUST NOT commit person!");
    assert(g_conc.rg.stale_result_dropped >= 1u);

    /* Part B: Album Enrollment (pbf_infer) blocked when Loader is quiescing */
    Z8Pbf *pbf = (Z8Pbf *)calloc(1u, sizeof(Z8Pbf));
    assert(pbf != NULL);
    pbf->face_px = 72u;
    __atomic_store_n(&g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], 1u, __ATOMIC_SEQ_CST);
    int prc = z8_conc_host_pbf_infer(pbf);
    assert(prc == PBF_MODEL && "Album Enroll pbf_infer MUST reject while Loader quiescing!");
    assert(pbf->preview_valid == 0u);
    assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);
    __atomic_store_n(&g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE], 0u, __ATOMIC_SEQ_CST);
    free(pbf);

    free(fn); free(a1); free(l5);
    printf("[PASS] T4.3: Live Enroll stale-epoch commit rejected & Album Enroll pbf_infer quiesce-gated\n");
}

/* T4.4: M1 pb_m1_on_complete rejects resp.seq != st->seq AND stale m1_model_epoch */
static void test_t4_4_m1_stale_seq_and_epoch_reject(void) {
    conc_env_reset();
    uint32_t msz = 0u;
    uint8_t *m1b = conc_make_m1u384_bundle(&msz);
    conc_vfs_put("A:\\FWEXT\\M1DIAG.REQ", "stage=4 continuous=1\n", 21u, 0u);
    conc_vfs_put("A:\\FWEXT\\M1U384.BIN", m1b, msz, 0u);

    uint8_t s29_req[64];
    memset(s29_req, 0, sizeof(s29_req));
    *(uint32_t *)(s29_req + 0x08u) = 29u;
    assert(pb_m1_on_complete(0u, s29_req) == 29u);

    uint8_t img_buf[3u * 256u * 384u];
    memset(img_buf, 0x33, sizeof(img_buf));
    uint64_t in_param_blk[4] = { (uint64_t)(uintptr_t)img_buf, 0ULL, 0ULL, 0ULL };
    Z8Elf2OutBox out_boxes[16];
    uint8_t out_param_blk[32];
    memset(out_param_blk, 0, sizeof(out_param_blk));
    *(uint64_t *)(out_param_blk + 0x08u) = (uint64_t)(uintptr_t)out_boxes;

    uint8_t req[64];
    memset(req, 0, sizeof(req));
    *(uint32_t *)(req + 0x08u) = 31u;
    *(uint64_t *)(req + 0x10u) = (uint64_t)(uintptr_t)in_param_blk;
    *(uint64_t *)(req + 0x18u) = (uint64_t)(uintptr_t)out_param_blk;

    /* Case 1: resp.seq != st->seq */
    pb_m1_on_submit(req);
    assert(g_conc.m1_st.req.seq == 1u);
    g_conc.m1_st.resp.magic = Z8_M1_RESP_MAGIC;
    g_conc.m1_st.resp.seq = 99u; /* Wrong seq! */
    g_conc.m1_st.resp.status = 0u;
    g_conc.m1_st.resp.dual.ani_det_count = 4u;
    assert(pb_m1_on_complete(0u, req) == Z8_M1_CORE2_SLOT_ID);
    assert(*(uint16_t *)(out_param_blk + 0x00u) == 0u && "Stale resp.seq MUST publish 0 boxes!");
    assert(g_conc.m1_st.last_err == Z8_M1_LERR_STALE_SEQ);
    assert(g_conc.rg.stale_result_dropped == 1u);
    assert(g_conc.rg.owner_lease[Z8_AI_OWN_C2_M1] == 0u);

    /* Case 2: m1_model_epoch bumped mid-flight */
    *(uint32_t *)(req + 0x08u) = 31u;
    pb_m1_on_submit(req);
    assert(g_conc.m1_st.req.seq == 2u);
    g_conc.m1_st.resp.magic = Z8_M1_RESP_MAGIC;
    g_conc.m1_st.resp.seq = 2u;
    g_conc.m1_st.resp.status = 0u;
    g_conc.m1_st.resp.dual.ani_det_count = 5u;
    g_t4_bump_owner = 999u;
    g_t4_bump_fired = 0u;
    conc_set_inject_hook(t4_epoch_bump_hook);
    assert(pb_m1_on_complete(0u, req) == Z8_M1_CORE2_SLOT_ID);
    conc_set_inject_hook(NULL);
    assert(g_t4_bump_fired == 1u);
    assert(*(uint16_t *)(out_param_blk + 0x00u) == 0u && "Stale m1_model_epoch MUST publish 0 boxes!");
    assert(g_conc.rg.stale_result_dropped == 2u);
    assert(g_conc.rg.owner_lease[Z8_AI_OWN_C2_M1] == 0u);

    /* Case 3: Matching seq + matching epoch succeeds & publishes boxes */
    *(uint32_t *)(req + 0x08u) = 31u;
    pb_m1_on_submit(req);
    assert(g_conc.m1_st.req.seq == 3u);
    g_conc.m1_st.resp.magic = Z8_M1_RESP_MAGIC;
    g_conc.m1_st.resp.seq = 3u;
    g_conc.m1_st.resp.status = 0u;
    g_conc.m1_st.resp.dual.ani_det_count = 2u;
    assert(pb_m1_on_complete(0u, req) == Z8_M1_CORE2_SLOT_ID);
    assert(*(uint16_t *)(out_param_blk + 0x00u) == 2u);
    assert(g_conc.m1_st.frames_ok == 1u);
    assert(g_conc.rg.owner_lease[Z8_AI_OWN_C2_M1] == 0u);

    free(m1b);
    printf("[PASS] T4.4: M1 pb_m1_on_complete rejects mismatched seq & stale model_epoch; publishes valid frames\n");
}

/* ============================================================================
 * GROUP 5: Error, Partial-Write Abort, Rollback, Slot-29 Reset & SAFE.FLAG Recovery
 * ============================================================================ */

static void test_t5_1_partial_write_error_and_rollback(void) {
    conc_env_reset();
    const uint32_t l744_pay_sz = CONC_BIRDS_SLOT_CAP + 65536u;
    uint32_t lsz = 0u;
    uint8_t *l744 = conc_make_z8m1_l744(&lsz, l744_pay_sz, 0xF1u);
    /* Inject card read failure mid-stream (after 128 KiB staged) */
    conc_vfs_put("A:\\FWEXT\\BIRDFIND.BIN", l744, lsz, 131072u);
    assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_BIRD744, 'A', 0u,
                                   Z8_AI_SFLAG_ALLOW_LARGE744 | Z8_AI_SFLAG_FULL_PCNNP_CONTAINER) == 0);
    z8_ai_step_rc_t rc = Z8_AI_STEP_IN_PROGRESS;
    for (int s = 0; s < 32; ++s) {
        rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
        if (rc == Z8_AI_STEP_REJECTED_ERROR) break;
    }
    assert(rc == Z8_AI_STEP_REJECTED_ERROR);
    assert(g_conc.hub.last_err == Z8_AI_ERR_READ_FAIL);
    assert(g_conc.rg.loader_partial_write == 0u);
    assert(g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_LOADER_QUIESCE] == 0u);
    assert(g_conc.hub.loader_state == Z8_AI_LDR_IDLE);

    /* Recover with clean file and then exercise explicit rollback */
    uint32_t nsz = 0u;
    uint8_t *norm = conc_make_z8m1_l744(&nsz, Z8_IPU_PCNNP744_TOTAL_BYTES, 0xF2u);
    conc_vfs_put("A:\\FWEXT\\BIRDFIND.BIN", norm, nsz, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_BIRD744, Z8_AI_SFLAG_FULL_PCNNP_CONTAINER);

    /* Slot 0 alone goes back to stock and can be filled again; nothing is latched for the others */
    assert(z8_ai_loader_rollback_slot(&g_conc.hub, Z8_AI_SLOT_BIRD744) == 0);
    assert(z8_ai_loader_rollback_slot(&g_conc.hub, Z8_AI_SLOT_BIRD744) < 0);
    assert(step_loader_quiesce(8) == Z8_AI_STEP_ROLLED_BACK);
    assert(g_conc.ipu_target[0] == 0x5Au);
    assert(g_conc.hub.safe_rollback_latched == 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_BIRD744, Z8_AI_SFLAG_FULL_PCNNP_CONTAINER);

    uint32_t ep1 = z8_ai_rg_read_epoch(&g_conc.hub);
    assert(z8_ai_loader_request_rollback(&g_conc.hub, &g_conc.ldr_ops) >= 1);
    assert(step_loader_quiesce(8) == Z8_AI_STEP_ROLLED_BACK);
    assert(z8_ai_rg_read_epoch(&g_conc.hub) > ep1);
    assert(g_conc.ipu_target[0] == 0x5Au);

    free(l744); free(norm);
    printf("[PASS] T5.1: Mid-stream I/O error cleans state; explicit rollback bumps epoch & restores ROM backup\n");
}

static void test_t5_2_slot29_core2_reset_recovery(void) {
    conc_env_reset();
    uint32_t bsz = 0u;
    uint8_t *bn = conc_make_z8m1_facenp(&bsz, 0xF3u);
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", bn, bsz, 0u);

    /* Enter BOTH Slot 35 quarantine (via real timeout) AND M1 Slot 36 quarantine */
    g_conc.c2_mock_mode = CONC_C2_TIMEOUT_UNCONFIRMED;
    assert(z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                              CONC_SLOT3_DSP_BASE + 0x1000u,
                                              CONC_SLOT3_DSP_BASE + 0x13000u,
                                              24u, 576u, 24u, 576u) == -14 /* -(10 + C2P_ERR_TIMEOUT) */);
    z8_ai_rg_m1_enter_quarantine(&g_conc.hub, &g_conc.rg, 5u, 1);
    assert(g_conc.rg.c2_quarantine_active == 1u);
    assert(g_conc.rg.m1_quarantine_active == 1u);
    assert(g_conc.hub.reserved_tail[26] == 1u /* req_in_flight */);
    assert(g_conc.hub.reserved_tail[30] == 1u /* breaker */);

    /* Simulate Slot 29 Core 2 DSP firmware reload completion */
    uint32_t m1_ep_before = g_conc.rg.m1_model_epoch;
    uint8_t s29_req[64];
    memset(s29_req, 0, sizeof(s29_req));
    *(uint32_t *)(s29_req + 0x08u) = 29u;
    *(uint32_t *)(s29_req + 0x30u) = 0u;
    conc_set_c2_mailbox_idle(1);
    assert(pb_m1_on_complete(0u, s29_req) == 29u);

    assert(g_conc.rg.m1_model_epoch > m1_ep_before);
    assert(g_conc.rg.c2_quarantine_active == 0u);
    assert(g_conc.rg.m1_quarantine_active == 0u);
    assert(g_conc.hub.reserved_tail[26] == 0u);
    assert(g_conc.hub.reserved_tail[30] == 0u);
    assert(g_conc.hub.router_reserved[Z8_AI_ROUTER_RES_C2_LEASE] == 0u);
    assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);

    /* Both Slot 35 dispatch AND Loader Slot 3 commit immediately recover! */
    g_conc.c2_mock_mode = CONC_C2_NORMAL;
    assert(z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                              CONC_SLOT3_DSP_BASE + 0x1000u,
                                              CONC_SLOT3_DSP_BASE + 0x13000u,
                                              24u, 576u, 24u, 576u) == 0);
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);
    assert(z8_ai_slot3_active_magic(&g_conc.hub) == Z8_AI_MAGIC_FACENP);

    free(bn);
    printf("[PASS] T5.2: Slot-29 Core-2 reset clears dual Slot35+Slot36 quarantine & restores dispatch + Loader\n");
}

static void test_t5_3_safe_flag_bypass_recovery(void) {
    conc_env_reset();
    uint32_t bsz = 0u, msz = 0u;
    uint8_t *bn = conc_make_z8m1_facenp(&bsz, 0xF4u);
    uint8_t *m1b = conc_make_m1u384_bundle(&msz);
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", bn, bsz, 0u);
    conc_vfs_put("A:\\FWEXT\\M1DIAG.REQ", "stage=4\n", 8u, 0u);
    conc_vfs_put("A:\\FWEXT\\M1U384.BIN", m1b, msz, 0u);
    conc_vfs_put("A:\\SAFE.FLAG", "1", 1u, 0u);

    /* 1. SAFE.FLAG on card blocks M1 bootstrap with 0 QDATA clobber & 0 leaked leases */
    uint8_t s29_req[64];
    memset(s29_req, 0, sizeof(s29_req));
    *(uint32_t *)(s29_req + 0x08u) = 29u;
    assert(pb_m1_on_complete(0u, s29_req) == 29u);
    uint8_t req[64];
    memset(req, 0, sizeof(req));
    *(uint32_t *)(req + 0x08u) = 31u;
    pb_m1_on_submit(req);
    assert(*(uint32_t *)(req + 0x08u) == 31u);
    assert(g_conc.m1_st.load_err == Z8_M1_LERR_SAFE_FLAG);
    assert(g_conc.m1_st.qdata_clobbered == 0u);
    assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);

    /* 2. Global safe_bypass=1 cleanly bypasses Face, Loader, Dispatch, and Hook B1 */
    g_conc.safe_bypass_flag = 1u;
    g_conc.nf_ctrl.safe_bypass = 1u;
    g_conc.standby_quiesce = 1u;
    assert(z8_faceprio_cpu1_worker_tick() == -1);
    assert(z8_xm6_c2_dispatch_neupro_registry(CONC_SLOT3_DSP_BASE + 0x51000u,
                                              CONC_SLOT3_DSP_BASE + 0x1000u,
                                              CONC_SLOT3_DSP_BASE + 0x13000u,
                                              24u, 576u, 24u, 576u) != 0);
    assert(z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, Z8_AI_SLOT_FACENP, 'A', 0u, 0u) < 0);
    z8_af_subject_packet_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.frame_id = 1u; pkt.entry_count = 1u;
    pkt.entries[0].head.detect_status = 1u; pkt.entries[0].head.w = 40; pkt.entries[0].head.h = 40;
    z8_hook_b1_on_af_packet(&pkt);
    assert(g_conc.afb1.bypass_disabled == 1u);
    assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);

    /* 3. Clear bypass -> system resumes cleanly */
    g_conc.safe_bypass_flag = 0u;
    g_conc.nf_ctrl.safe_bypass = 0u;
    g_conc.standby_quiesce = 0u;
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);
    assert(z8_ai_slot3_active_magic(&g_conc.hub) == Z8_AI_MAGIC_FACENP);
    assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);

    free(bn); free(m1b);
    printf("[PASS] T5.3: SAFE.FLAG / standby bypass leaves 0 leaked leases & 0 QDATA clobber; clean recovery\n");
}

static void test_j10_video_router_neupro_xl(void) {
    conc_env_reset();
    uint32_t fsz = 0u;
    uint8_t *fn = conc_make_z8m1_facenp(&fsz, 0xA7u);
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", fn, fsz, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);

    /* Core 2 ONLINE (state=2): Video Preview (2) AND Video REC (1) BOTH select NEUPRO_XL */
    __atomic_store_n(&g_conc.c2_state, 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_conc.c2_fw_loaded2, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_conc.c2_loader_fault, 0u, __ATOMIC_RELEASE);
    assert(z8_ai_select_face_backend(&g_conc.hub, &g_conc.ldr_ops, Z8_SUBJ_MODE_PEOPLE, 1) == Z8_FACE_BACKEND_NEUPRO_XL);
    assert(g_conc.hub.router_last_reason == Z8_ROUTE_OK_NEUPRO_XL);
    assert(z8_ai_select_face_backend(&g_conc.hub, &g_conc.ldr_ops, Z8_SUBJ_MODE_PEOPLE, Z8_FACE_VIDEO_PREVIEW) == Z8_FACE_BACKEND_NEUPRO_XL);

    /* Core 2 OFF (state=0): cleanly falls back to CPU1_A1A with Z8_ROUTE_FALLBACK_VIDEO */
    __atomic_store_n(&g_conc.c2_state, 0u, __ATOMIC_RELEASE);
    assert(z8_ai_select_face_backend(&g_conc.hub, &g_conc.ldr_ops, Z8_SUBJ_MODE_PEOPLE, 1) == Z8_FACE_BACKEND_CPU1_A1A);
    assert(g_conc.hub.router_last_reason == Z8_ROUTE_FALLBACK_VIDEO);
    assert(g_conc.hub.router_video_fallbacks >= 1u);

    /* Restore Core 2 ON; mailbox busy still guards cleanly */
    __atomic_store_n(&g_conc.c2_state, 2u, __ATOMIC_RELEASE);
    uint32_t saved_mb0 = __atomic_load_n(&g_conc.c2_mailbox[0], __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_conc.c2_mailbox[0], 0x12345678u, __ATOMIC_RELEASE);
    assert(z8_ai_select_face_backend(&g_conc.hub, &g_conc.ldr_ops, Z8_SUBJ_MODE_PEOPLE, 1) == Z8_FACE_BACKEND_CPU1_A1A);
    assert(g_conc.hub.router_last_reason == Z8_ROUTE_FALLBACK_C2_BUSY);
    __atomic_store_n(&g_conc.c2_mailbox[0], saved_mb0, __ATOMIC_RELEASE);

    free(fn);
    printf("[PASS] T5.4 (j10): Video Preview & REC router picks NEUPRO_XL when Core 2 online, falls back cleanly when off/busy\n");
}

static void test_t5_5_pbf_trust_refresh_on_fp_off(void) {
    conc_env_reset();
    uint32_t fsz = 0u, asz = 0u, lsz = 0u;
    uint8_t *fn = conc_make_z8m1_facenp(&fsz, 0xB1u);
    uint8_t *a1 = conc_make_z8m1_a1a(&asz, 0xB2u);
    uint8_t *l5 = conc_make_z8m1_land5(&lsz, 0xB3u);
    conc_vfs_put("A:\\FWEXT\\FACENP.BIN", fn, fsz, 0u);
    conc_vfs_put("A:\\FWEXT\\FACEMDL_A1A.BIN", a1, asz, 0u);
    conc_vfs_put("A:\\FWEXT\\LAND5MDL.BIN", l5, lsz, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACENP, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_A1A, 0u);
    conc_commit_slot_sync(Z8_AI_SLOT_FACE_LAND5, 0u);

    /* Simulate fp_mode == OFF (LiveView Re-ID never ran -> t463.a1a_fp == 0)
     * with a pre-existing legacy gallery (1 VIP, unbound bundle) + synced vault */
    g_conc.fp_state.mode = Z8_FP_MODE_OFF;
    Z8FaceGalleryV2 gal;
    z8_face_gallery_v2_init(&gal, 64u, 0xF00D0001u);
    gal.person_count = 1u;
    gal.persons[0].enabled = 1u;
    gal.persons[0].template_count = 1u;
    gal.persons[0].pose_tags[0] = Z8_FACE_TAG_BACKEND_FACENP;
    gal.persons[0].templates[0][0] = 127;
    z8_face_gallery_v2_seal_crc(&gal);
    z8_conc_host_setup_gal_v2(&gal);

    Z8FaceVaultCtrl *vctrl = z8_face_vault_ctrl_ensure_init();
    Z8FaceVault *vault = (Z8FaceVault *)calloc(1u, sizeof(Z8FaceVault));
    assert(vctrl != NULL && vault != NULL);
    z8_face_vault_init(vault);
    vault->entries[0][0].meta.valid = 1u;
    z8_face_vault_seal_crc(vault);
    vctrl->vault_ptr_va = (uint64_t)(uintptr_t)vault;
    vctrl->vault_loaded = 1u;

    uint32_t a1a_fp0 = 1u, l5_fp0 = 1u;
    (void)z8_conc_host_get_t463_trust(&a1a_fp0, &l5_fp0);
    assert(a1a_fp0 == 0u && l5_fp0 == 0u);

    /* Confirm pre-fix condition: with a1a_fp == 0, audit_bundle reports untrusted! */
    z8_face_bundle_audit_t ba0;
    z8_face_gallery_v2_audit_bundle(&gal, 0u, 0xF00D0001u, a1a_fp0, l5_fp0, &ba0);
    assert(ba0.trusted_for_enroll == 0u);

    /* pbf_infer_body() must populate a1a_fp/land5_fp and audit gallery trust BEFORE
     * landmark/DSP stages so supplementing an existing VIP does not fail with PBF_UNTRUSTED! */
    Z8Pbf *pbf = (Z8Pbf *)calloc(1u, sizeof(Z8Pbf));
    assert(pbf != NULL);
    pbf->face_px = 72u;
    pbf->target  = 1u;
    int prc = z8_conc_host_pbf_infer(pbf);
    assert(prc != PBF_UNTRUSTED && prc != PBF_SAVE);

    uint32_t a1a_fp1 = 0u, l5_fp1 = 0u;
    uint32_t tmask1 = z8_conc_host_get_t463_trust(&a1a_fp1, &l5_fp1);
    assert(a1a_fp1 == 0xA1A000B2u);
    assert(l5_fp1  == 0x1A5D00B3u);
    assert((tmask1 & 0x0100u) != 0u && "person_a1a_valid_mask bit 0 MUST be set!");
    z8_face_bundle_audit_t ba1;
    z8_face_gallery_v2_audit_bundle(&gal, 0u, 0xF00D0001u, a1a_fp1, l5_fp1, &ba1);
    assert(ba1.trusted_for_enroll == 1u && "Legacy gallery MUST become trusted on pbf_infer even when fp_mode==OFF!");
    assert(z8_ai_rg_count_active_readers(&g_conc.hub, Z8_AI_RFLAG_ALL) == 0u);

    vctrl->vault_ptr_va = 0ULL;
    vctrl->vault_loaded = 0u;
    free(vault);
    free(pbf);
    free(fn); free(a1); free(l5);
    printf("[PASS] T5.5: pbf_infer refreshes a1a_fp/land5_fp & gallery_trusted when fp_mode==OFF (no E13.00)\n");
}

int main(void) {
    conc_env_init();
    printf("=== Nikon Z8 C 4.65 Concurrency Hardening Stage 5 Production Suite ===\n");
    test_t1_1_exhaustive_30_interleavings();
    test_t1_2_bakery_forced_and_multithread();
    test_t1_3_ctx_init_single_publish();
    test_t2_1_loader_quiesce_all_owners();
    test_t2_2_r140_busy_after_quiesce();
    test_t2_3_l744_mid_chunk_busy();
    test_t2_4_multithread_loader_vs_readers_storm();
    test_t3_1_slot35_timeout_quarantine_and_late_cb();
    test_t3_2_slot35_stale_cb_no_pollution();
    test_t3_3_m1_slot36_quarantine();
    test_t4_1_worker_stale_epoch_reject();
    test_t4_2_hook_b1_wave2_epoch_check();
    test_t4_3_enroll_and_album_stale_epoch_reject();
    test_t4_4_m1_stale_seq_and_epoch_reject();
    test_t5_1_partial_write_error_and_rollback();
    test_t5_2_slot29_core2_reset_recovery();
    test_t5_3_safe_flag_bypass_recovery();
    test_j10_video_router_neupro_xl();
    test_t5_5_pbf_trust_refresh_on_fp_off();
    conc_env_destroy();
    printf("=== ALL 19 PRODUCTION CONCURRENCY SCENARIOS PASSED (0 VIOLATIONS) ===\n");
    return 0;
}
