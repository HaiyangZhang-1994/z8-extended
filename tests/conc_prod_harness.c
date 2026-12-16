/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.65 Concurrency Hardening) Real-Production Host Test Harness Implementation.
 */
#include "conc_prod_harness.h"
#include "sq_engine.h"

/* Global shared pointers referenced by ALL 5 real production TUs under Z8_CONC_HOST_TEST */
Z8AiResGuardState *z8_ai_rg_host_ptr = NULL;
void (*z8_conc_inject_hook_fn)(uint32_t point_id, uint32_t arg0, uint32_t arg1) = NULL;

/* Host globals required by linked real EL1 helper TUs */
Z8NfControlState     z8_nf_host_ctrl;
Z8SqRuntimeState     z8_sq_host_state;
uint32_t             z8_sq_host_movie_mode = 0u;
uint32_t             z8_sq_host_liveview_ok = 1u;
uint32_t             z8_sq_host_imenu_open = 0u;
uint64_t             z8_ai_host_now_us = 1000000u;
z8_faceprio_state_t *z8_ai_host_fp_state = NULL;

conc_prod_env_t g_conc;
static int g_conc_inited = 0;

void conc_set_inject_hook(void (*fn)(uint32_t pt, uint32_t a0, uint32_t a1)) {
    __atomic_store_n(&z8_conc_inject_hook_fn, fn, __ATOMIC_SEQ_CST);
}

/* ============================================================================
 * 1. Atomic Overlap & Concurrency Detectors
 * ============================================================================ */

static void conc_ws_enter(uint32_t rflags) {
    uint32_t w = __atomic_add_fetch(&g_conc.ws_active_now, 1u, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_conc.ws_entries_total, 1u, __ATOMIC_RELAXED);
    uint32_t prev_max = __atomic_load_n(&g_conc.ws_max_overlap, __ATOMIC_RELAXED);
    while (w > prev_max) {
        if (__atomic_compare_exchange_n(&g_conc.ws_max_overlap, &prev_max, w, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
    if (w > 1u) {
        __atomic_add_fetch(&g_conc.ws_overlap_violations, 1u, __ATOMIC_SEQ_CST);
    }
    __atomic_add_fetch(&g_conc.reader_in_infer_now, 1u, __ATOMIC_SEQ_CST);
    if (rflags & Z8_AI_RFLAG_SLOT3)      __atomic_add_fetch(&g_conc.slot3_reader_now, 1u, __ATOMIC_SEQ_CST);
    if (rflags & Z8_AI_RFLAG_CPU_MODELS) __atomic_add_fetch(&g_conc.cpu_mdl_reader_now, 1u, __ATOMIC_SEQ_CST);

    if (__atomic_load_n(&g_conc.loader_live_write_now, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_add_fetch(&g_conc.loader_vs_reader_violations, 1u, __ATOMIC_SEQ_CST);
    }
    uint32_t delay = __atomic_load_n(&g_conc.infer_delay_iters, __ATOMIC_RELAXED);
    for (volatile uint32_t k = 0u; k < delay; ++k) {
        if (__atomic_load_n(&g_conc.loader_live_write_now, __ATOMIC_SEQ_CST) != 0u) {
            __atomic_add_fetch(&g_conc.loader_vs_reader_violations, 1u, __ATOMIC_SEQ_CST);
        }
    }
}

static void conc_ws_leave(uint32_t rflags) {
    if (__atomic_load_n(&g_conc.loader_live_write_now, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_add_fetch(&g_conc.loader_vs_reader_violations, 1u, __ATOMIC_SEQ_CST);
    }
    if (rflags & Z8_AI_RFLAG_SLOT3)      __atomic_sub_fetch(&g_conc.slot3_reader_now, 1u, __ATOMIC_SEQ_CST);
    if (rflags & Z8_AI_RFLAG_CPU_MODELS) __atomic_sub_fetch(&g_conc.cpu_mdl_reader_now, 1u, __ATOMIC_SEQ_CST);
    __atomic_sub_fetch(&g_conc.reader_in_infer_now, 1u, __ATOMIC_SEQ_CST);
    __atomic_sub_fetch(&g_conc.ws_active_now, 1u, __ATOMIC_SEQ_CST);
}

/* ============================================================================
 * 2. Virtual Filesystem (Thread-Safe)
 * ============================================================================ */

static int vfs_ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - 'a' + 'A');
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - 'a' + 'A');
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0');
}

void conc_vfs_clear(void) {
    pthread_mutex_lock(&g_conc.vfs_mu);
    for (uint32_t i = 0u; i < g_conc.vfs_file_count; ++i) {
        free(g_conc.vfs_files[i].data);
        g_conc.vfs_files[i].data = NULL;
    }
    g_conc.vfs_file_count = 0u;
    memset(g_conc.vfs_fds, 0, sizeof(g_conc.vfs_fds));
    pthread_mutex_unlock(&g_conc.vfs_mu);
}

void conc_vfs_put(const char *path, const void *data, uint32_t size, uint32_t fail_after_bytes) {
    pthread_mutex_lock(&g_conc.vfs_mu);
    int idx = -1;
    for (uint32_t i = 0u; i < g_conc.vfs_file_count; ++i) {
        if (vfs_ci_eq(g_conc.vfs_files[i].path, path)) {
            idx = (int)i;
            free(g_conc.vfs_files[i].data);
            g_conc.vfs_files[i].data = NULL;
            break;
        }
    }
    if (idx < 0) {
        assert(g_conc.vfs_file_count < CONC_VFS_MAX_FILES);
        idx = (int)g_conc.vfs_file_count++;
        strncpy(g_conc.vfs_files[idx].path, path, sizeof(g_conc.vfs_files[idx].path) - 1u);
        g_conc.vfs_files[idx].path[sizeof(g_conc.vfs_files[idx].path) - 1u] = '\0';
    }
    uint8_t *copy = (uint8_t *)malloc(size ? size : 1u);
    assert(copy != NULL);
    if (size && data) memcpy(copy, data, size);
    g_conc.vfs_files[idx].data = copy;
    g_conc.vfs_files[idx].size = size;
    g_conc.vfs_files[idx].fail_after_bytes = fail_after_bytes;
    pthread_mutex_unlock(&g_conc.vfs_mu);
}

static int32_t vfs_open_common(const char *path) {
    pthread_mutex_lock(&g_conc.vfs_mu);
    int fidx = -1;
    for (uint32_t i = 0u; i < g_conc.vfs_file_count; ++i) {
        if (vfs_ci_eq(g_conc.vfs_files[i].path, path)) {
            fidx = (int)i;
            break;
        }
    }
    if (fidx < 0) {
        pthread_mutex_unlock(&g_conc.vfs_mu);
        return -1;
    }
    int32_t fd = -1;
    for (uint32_t i = 0u; i < CONC_VFS_MAX_FDS; ++i) {
        if (!g_conc.vfs_fds[i].in_use) {
            g_conc.vfs_fds[i].in_use = 1;
            g_conc.vfs_fds[i].file_idx = fidx;
            g_conc.vfs_fds[i].pos = 0u;
            g_conc.vfs_fds[i].read_calls = 0u;
            fd = (int32_t)i;
            break;
        }
    }
    pthread_mutex_unlock(&g_conc.vfs_mu);
    return fd;
}

static uint32_t vfs_read_common(int32_t fd, void *dst, uint32_t n, uint32_t *got) {
    if (got) *got = 0u;
    pthread_mutex_lock(&g_conc.vfs_mu);
    if (fd < 0 || fd >= (int32_t)CONC_VFS_MAX_FDS || !g_conc.vfs_fds[fd].in_use) {
        pthread_mutex_unlock(&g_conc.vfs_mu);
        return 1u;
    }
    conc_vfs_fd_t *f = &g_conc.vfs_fds[fd];
    conc_vfs_file_t *vf = &g_conc.vfs_files[f->file_idx];
    uint32_t rnum = __atomic_add_fetch(&g_conc.ldr_card_reads_total, 1u, __ATOMIC_SEQ_CST);
    uint32_t flip_r = __atomic_load_n(&g_conc.ldr_flip_ipu_busy_on_read, __ATOMIC_ACQUIRE);
    if (flip_r != 0u && rnum == flip_r) {
        __atomic_store_n(&g_conc.ipu_busy_mask, 1u, __ATOMIC_SEQ_CST);
    }
    void (*cb)(uint32_t, const char *) = __atomic_load_n(&g_conc.on_card_read, __ATOMIC_ACQUIRE);
    char path_copy[96];
    strncpy(path_copy, vf->path, sizeof(path_copy) - 1u);
    path_copy[sizeof(path_copy) - 1u] = '\0';

    if (vf->fail_after_bytes > 0u && f->pos >= vf->fail_after_bytes) {
        pthread_mutex_unlock(&g_conc.vfs_mu);
        return 1u; /* Injected I/O failure */
    }
    uint32_t rem = (f->pos < vf->size) ? (vf->size - f->pos) : 0u;
    uint32_t take = (n < rem) ? n : rem;
    if (take > 0u && dst) {
        memcpy(dst, vf->data + f->pos, take);
        f->pos += take;
    }
    f->read_calls++;
    if (got) *got = take;
    pthread_mutex_unlock(&g_conc.vfs_mu);
    if (cb) cb(rnum, path_copy);
    return 0u;
}

static uint32_t vfs_close_common(int32_t fd) {
    pthread_mutex_lock(&g_conc.vfs_mu);
    if (fd >= 0 && fd < (int32_t)CONC_VFS_MAX_FDS) {
        g_conc.vfs_fds[fd].in_use = 0;
    }
    pthread_mutex_unlock(&g_conc.vfs_mu);
    return 0u;
}

/* ============================================================================
 * 3. Loader Ops, Core 2 Ops, M1 Ops, Worker Env & B1 Env Callbacks
 * ============================================================================ */

static uint64_t conc_now_us_raw(void) {
    return __atomic_add_fetch(&g_conc.clock_us, 1u, __ATOMIC_RELAXED);
}

static int32_t ldr_card_open(void *u, const char *p, uint32_t fl, uint32_t at) {
    (void)u; (void)fl; (void)at;
    return vfs_open_common(p);
}
static uint32_t ldr_card_read(void *u, int32_t fd, void *d, uint32_t n, uint32_t *g) {
    (void)u;
    return vfs_read_common(fd, d, n, g);
}
static uint32_t ldr_card_close(void *u, int32_t fd) {
    (void)u;
    return vfs_close_common(fd);
}
static int ldr_dcache_civac(void *u, void *addr, uint32_t bytes) {
    (void)u;
    uintptr_t a = (uintptr_t)addr;
    uintptr_t s3 = (uintptr_t)g_conc.slot3_arena;
    uintptr_t a1 = (uintptr_t)g_conc.a1a_target;
    uintptr_t l5 = (uintptr_t)g_conc.land5_target;
    uintptr_t ip = (uintptr_t)g_conc.ipu_target;
    int is_live_slot3 = (a >= s3 && a < s3 + CONC_SLOT3_ARENA_SZ);
    int is_live_cpu   = (a >= a1 && a < a1 + 262144u) || (a >= l5 && a < l5 + 131072u);
    int is_live_ipu   = (a >= ip && a < ip + CONC_L744_TARGET_SZ);
    if (is_live_slot3 || is_live_cpu || is_live_ipu) {
        __atomic_add_fetch(&g_conc.ldr_live_civac_hits, 1u, __ATOMIC_SEQ_CST);
        if (is_live_slot3 && __atomic_load_n(&g_conc.slot3_reader_now, __ATOMIC_SEQ_CST) != 0u) {
            __atomic_add_fetch(&g_conc.loader_vs_reader_violations, 1u, __ATOMIC_SEQ_CST);
        }
        if (is_live_cpu && __atomic_load_n(&g_conc.cpu_mdl_reader_now, __ATOMIC_SEQ_CST) != 0u) {
            __atomic_add_fetch(&g_conc.loader_vs_reader_violations, 1u, __ATOMIC_SEQ_CST);
        }
    }
    (void)bytes;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 0;
}
static int ldr_ipu_queues_empty(void *u, uint32_t *out_mask) {
    (void)u;
    uint32_t m = __atomic_load_n(&g_conc.ipu_busy_mask, __ATOMIC_SEQ_CST);
    if (out_mask) *out_mask = m;
    uint32_t p = __atomic_add_fetch(&g_conc.ldr_ipu_probe_count, 1u, __ATOMIC_SEQ_CST);
    uint32_t flip = __atomic_load_n(&g_conc.ldr_flip_ipu_busy_on_probe, __ATOMIC_ACQUIRE);
    if (m == 0u && flip != 0u && p == flip) {
        /* Exact r140 busy-after-quiesce fault: flip busy immediately AFTER sampling idle! */
        __atomic_store_n(&g_conc.ipu_busy_mask, 1u, __ATOMIC_SEQ_CST);
    }
    return (m == 0u) ? 1 : 0;
}
static int ldr_c2_mailbox_idle(void *u) {
    (void)u;
    int idle = (__atomic_load_n(&g_conc.c2_mailbox[0], __ATOMIC_SEQ_CST) == Z8_XM6_C2_MAILBOX_IDLE_W0 &&
                __atomic_load_n(&g_conc.c2_mailbox[1], __ATOMIC_SEQ_CST) == Z8_XM6_C2_MAILBOX_IDLE_W1 &&
                __atomic_load_n(&g_conc.c2_mailbox[2], __ATOMIC_SEQ_CST) == Z8_XM6_C2_MAILBOX_IDLE_W2 &&
                __atomic_load_n(&g_conc.c2_mailbox[3], __ATOMIC_SEQ_CST) == Z8_XM6_C2_MAILBOX_IDLE_W3);
    uint32_t p = __atomic_add_fetch(&g_conc.ldr_c2_probe_count, 1u, __ATOMIC_SEQ_CST);
    uint32_t flip = __atomic_load_n(&g_conc.ldr_flip_c2_busy_on_probe, __ATOMIC_ACQUIRE);
    if (idle && flip != 0u && p == flip) {
        __atomic_store_n(&g_conc.c2_mailbox[0], 0x11111111u, __ATOMIC_SEQ_CST);
    }
    return idle;
}
static void ldr_c2_hw_status(void *u, uint32_t *st, uint8_t *fw2, uint8_t *flt) {
    (void)u;
    if (st)  *st  = __atomic_load_n(&g_conc.c2_state, __ATOMIC_ACQUIRE);
    if (fw2) *fw2 = __atomic_load_n(&g_conc.c2_fw_loaded2, __ATOMIC_ACQUIRE);
    if (flt) *flt = __atomic_load_n(&g_conc.c2_loader_fault, __ATOMIC_ACQUIRE);
}
static int ldr_ipu_reboot(void *u) {
    (void)u;
    __atomic_add_fetch(&g_conc.ldr_ipu_reboot_calls, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_conc.ldr_fail_ipu_reboot, __ATOMIC_ACQUIRE) != 0u) {
        if (__atomic_load_n(&g_conc.ldr_flip_busy_on_reboot_fail, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&g_conc.ipu_busy_mask, 1u, __ATOMIC_SEQ_CST);
        }
        return 0; /* 0 = reboot failed */
    }
    volatile Z8IpuL744LockBlock *blk =
        (volatile Z8IpuL744LockBlock *)(uintptr_t)&g_conc.hub.reserved_tail[0];
    if (blk->magic == Z8_IPU_L744_LOCK_MAGIC && blk->active == 1u) {
        blk->reapply_count++;
        g_conc.ipu_dir6_entry = ((uint64_t)blk->locked_size << 32) | (uint64_t)blk->locked_off;
    } else {
        g_conc.ipu_dir6_entry = ((uint64_t)Z8_IPU_PCNNP744_SLOT_BYTES << 32) |
                                (uint64_t)Z8_IPU_PCNNP744_DRAM_OFFSET;
    }
    __atomic_store_n(&g_conc.ipu_ready_flag, 1u, __ATOMIC_RELEASE);
    return 1; /* 1 = reboot succeeded */
}
static uint64_t ldr_now_us(void *u) { (void)u; return conc_now_us_raw(); }
static int ldr_is_safe_bypass(void *u) {
    (void)u;
    return __atomic_load_n(&g_conc.safe_bypass_flag, __ATOMIC_ACQUIRE) != 0u;
}
static int ldr_resolve_slot_mem(
    void *u, z8_ai_slot_id_t sid,
    uint64_t *out_t, uint64_t *out_s, uint64_t *out_b, uint32_t *out_bsz
) {
    (void)u;
    *out_t = 0ULL; *out_s = 0ULL; *out_b = 0ULL; *out_bsz = 0u;
    if (sid == Z8_AI_SLOT_FACENP || sid == Z8_AI_SLOT_BIRDNP) {
        *out_t = (uint64_t)(uintptr_t)g_conc.slot3_arena;
        *out_s = (uint64_t)(uintptr_t)g_conc.slot3_staging;
        return 1;
    }
    if (sid == Z8_AI_SLOT_FACE_A1A) {
        *out_t = (uint64_t)(uintptr_t)g_conc.a1a_target;
        *out_s = (uint64_t)(uintptr_t)g_conc.a1a_staging;
        return 1;
    }
    if (sid == Z8_AI_SLOT_FACE_LAND5) {
        *out_t = (uint64_t)(uintptr_t)g_conc.land5_target;
        *out_s = (uint64_t)(uintptr_t)g_conc.land5_staging;
        return 1;
    }
    if (sid == Z8_AI_SLOT_BIRD744 || sid == Z8_AI_SLOT_PEOPLE700 ||
        sid == Z8_AI_SLOT_ANIMAL740 || sid == Z8_AI_SLOT_VEHICLE750 ||
        sid == Z8_AI_SLOT_AIRPLANE754) {
        *out_t   = (uint64_t)(uintptr_t)g_conc.ipu_target;
        *out_s   = (uint64_t)(uintptr_t)g_conc.ipu_staging;
        *out_b   = (uint64_t)(uintptr_t)g_conc.ipu_rom_bak;
        *out_bsz = Z8_IPU_PCNNP744_TOTAL_BYTES;
        return 1;
    }
    return 0;
}

/* Core 2 Slot 35 host ops */
static void c2_submit_async(void *u, struct z8_xm6_c2_dsp_req *req_hdr) {
    (void)u;
    __atomic_add_fetch(&g_conc.c2_submit_calls, 1u, __ATOMIC_SEQ_CST);
    Z8Xm6ReidReq  *req  = (Z8Xm6ReidReq *)(g_conc.slot3_arena + Z8_XM6_C2_OFF_REQ);
    Z8Xm6ReidResp *resp = (Z8Xm6ReidResp *)(g_conc.slot3_arena + Z8_XM6_C2_OFF_RESP);
    uint32_t mode = __atomic_load_n(&g_conc.c2_mock_mode, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_conc.c2_last_req_ptr, (void *)req_hdr, __ATOMIC_RELEASE);
    __atomic_store_n(&g_conc.c2_last_req_seq, req->seq, __ATOMIC_RELEASE);

    if (mode == CONC_C2_NORMAL) {
        resp->magic      = Z8_XM6_REID_RESP_MAGIC;
        resp->version    = Z8_XM6_REID_ABI_VERSION;
        resp->opcode     = req->opcode;
        resp->seq        = req->seq;
        resp->nonce_echo = req->nonce ^ 0xA55A5AA5u;
        resp->status     = Z8_XM6_REID_STATUS_OK;
        resp->step_stage = (req->opcode == Z8_XM6_REID_OP_PING) ? 0u : 5u;
        req_hdr->dsp_status = Z8_XM6_REID_STATUS_OK;
        z8_xm6_c2_host_invoke_done_cb(0u, req_hdr);
    } else if (mode == CONC_C2_STALE_RESP_SEQ) {
        resp->magic      = Z8_XM6_REID_RESP_MAGIC;
        resp->version    = Z8_XM6_REID_ABI_VERSION;
        resp->opcode     = req->opcode;
        resp->seq        = req->seq + 77u; /* Wrong/stale response seq! */
        resp->nonce_echo = req->nonce ^ 0xA55A5AA5u;
        resp->status     = Z8_XM6_REID_STATUS_OK;
        resp->step_stage = 5u;
        req_hdr->dsp_status = Z8_XM6_REID_STATUS_OK;
        z8_xm6_c2_host_invoke_done_cb(0u, req_hdr);
    } else if (mode == CONC_C2_DSP_ERROR) {
        resp->magic      = Z8_XM6_REID_RESP_MAGIC;
        resp->opcode     = req->opcode;
        resp->seq        = req->seq;
        resp->status     = 9u;
        req_hdr->dsp_status = 9u;
        z8_xm6_c2_host_invoke_done_cb(0u, req_hdr);
    } else if (mode == CONC_C2_TIMEOUT_UNCONFIRMED) {
        /* Leave callback uncalled AND mark mailbox BUSY so CancelAsync cannot drain */
        conc_set_c2_mailbox_idle(0);
    } else if (mode == CONC_C2_TIMEOUT_CONFIRM_CANCEL) {
        /* Leave callback uncalled until cancel_async fires */
    }
}
static void c2_cancel_async(void *u, struct z8_xm6_c2_dsp_req *req_hdr) {
    (void)u;
    __atomic_add_fetch(&g_conc.c2_cancel_calls, 1u, __ATOMIC_SEQ_CST);
    uint32_t mode = __atomic_load_n(&g_conc.c2_mock_mode, __ATOMIC_ACQUIRE);
    if (mode == CONC_C2_TIMEOUT_CONFIRM_CANCEL) {
        conc_set_c2_mailbox_idle(1);
        z8_xm6_c2_host_invoke_done_cb(1u, req_hdr);
    }
}
static void c2_dcache_civac(void *u, void *a, uint32_t b) {
    (void)u; (void)a; (void)b;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
static void c2_dly_tsk(void *u, uint32_t ms) {
    (void)u;
    __atomic_add_fetch(&g_conc.clock_us, (uint64_t)ms * 1000ULL, __ATOMIC_RELAXED);
}

/* M1 Slot 36 host ops */
static int32_t m1_card_open(void *u, const char *p) { (void)u; return vfs_open_common(p); }
static uint32_t m1_card_read(void *u, int32_t fd, void *d, uint32_t n, uint32_t *g) { (void)u; return vfs_read_common(fd, d, n, g); }
static uint32_t m1_card_close(void *u, int32_t fd) { (void)u; return vfs_close_common(fd); }
static void m1_civac(void *u, void *a, uint32_t b) { (void)u; (void)a; (void)b; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static void *m1_alloc(void *u, uint32_t b) { (void)u; return malloc(b ? b : 1u); }
static void m1_free(void *u, void *p) { (void)u; free(p); }
static int m1_arm2dsp(void *u, uint64_t va, uint32_t span, uint32_t *out_dsp) {
    (void)u; (void)span;
    if (!va || !out_dsp) return 0;
    *out_dsp = CONC_M1_DSP_BASE + (uint32_t)(va & 0x00FFFFFFu);
    return 1;
}
static int m1_is_safe(void *u) { (void)u; return __atomic_load_n(&g_conc.safe_bypass_flag, __ATOMIC_ACQUIRE) != 0u; }
static uint64_t m1_get_pool(void *u) { (void)u; return (uint64_t)(uintptr_t)g_conc.m1_dsp_pool; }
static uint8_t *m1_get_mgr(void *u) { (void)u; return g_conc.m1_mgr_buf; }
static uint64_t m1_now_us(void *u) { (void)u; return conc_now_us_raw(); }

/* Worker host env callbacks */
static void *wk_heap_alloc(uint32_t bytes, uint32_t flags) {
    (void)flags;
    __atomic_add_fetch(&g_conc.heap_alloc_calls, 1u, __ATOMIC_SEQ_CST);
    void *p = calloc(1u, bytes ? bytes : 1u);
    assert(p != NULL);
    pthread_mutex_lock(&g_conc.alloc_mu);
    assert(g_conc.tracked_alloc_cnt < 128u);
    g_conc.tracked_allocs[g_conc.tracked_alloc_cnt++] = p;
    pthread_mutex_unlock(&g_conc.alloc_mu);
    return p;
}
static int wk_pool_lock(uint32_t ms) { (void)ms; pthread_mutex_lock(&g_conc.pool_mu); return 1; }
static void wk_pool_unlock(void) { pthread_mutex_unlock(&g_conc.pool_mu); }
static int wk_pool_owns(uintptr_t y) { (void)y; return 1; }
static uint64_t wk_now_us(void) { return conc_now_us_raw(); }
static uint32_t wk_read_pv(void) { return __atomic_load_n(&g_conc.photo_video_sw, __ATOMIC_ACQUIRE); }
static uint32_t wk_read_sd(uint32_t iv) { (void)iv; return __atomic_load_n(&g_conc.photo_subj_detect, __ATOMIC_ACQUIRE); }
static int wk_read_c0(uint64_t *s, uint64_t *us) {
    if (s)  *s  = (uint64_t)__atomic_add_fetch(&g_conc.c0_seq_counter, 1u, __ATOMIC_RELAXED);
    if (us) *us = __atomic_load_n(&g_conc.clock_us, __ATOMIC_RELAXED);
    return 1;
}

static int wk_dsp_run_reg(
    void *user, uint32_t reg_idx, uint32_t reg_dsp_va,
    uint32_t in_dsp_va, uint32_t out_dsp_va,
    const void *reg_blob, uint32_t reg_bytes,
    const int16_t *in_arm, uint32_t in_bytes,
    int16_t *out_arm, uint32_t out_bytes
) {
    (void)user; (void)reg_idx; (void)reg_blob; (void)reg_bytes;
    (void)in_arm; (void)in_bytes; (void)out_arm; (void)out_bytes;
    __atomic_add_fetch(&g_conc.facenp_infer_calls, 1u, __ATOMIC_RELAXED);
    if (__atomic_load_n(&g_conc.c2_route_worker_to_real_dispatch, __ATOMIC_ACQUIRE)) {
        return z8_xm6_c2_dispatch_neupro_registry(reg_dsp_va, in_dsp_va, out_dsp_va, 24u, 576u, 24u, 576u);
    }
    return 0;
}
static const z8_facenp_dsp_ops_t g_wk_dsp_ops = {
    .run_registry = wk_dsp_run_reg,
    .dcache_civac = NULL,
    .user = NULL,
};

/* ============================================================================
 * 4. External Neural Inference Symbols Linked by Real z8_faceprio_worker.c
 *    (Instrumented with atomic workspace & loader overlap detectors!)
 * ============================================================================ */

uint32_t ext_crc32_ieee(const uint8_t *p, uint32_t n) {
    return z8_ai_crc32_buf(p, n);
}

void z8_facenet_infer_neon(const z8_facenet_model_t *m, const int8_t *in, int8_t *scr, int8_t out[64]) {
    (void)m; (void)in; (void)scr;
    conc_ws_enter(Z8_AI_RFLAG_CPU_MODELS);
    memset(out, 0, 64u);
    out[0] = 127;
    conc_ws_leave(Z8_AI_RFLAG_CPU_MODELS);
}

void z8_reid_match_gallery(
    const z8_face_gallery_t *g, const int8_t e[64], int32_t gt, int32_t mg, int32_t un, z8_reid_match_t *o
) {
    (void)g; (void)e; (void)gt; (void)mg; (void)un;
    if (o) {
        memset(o, 0, sizeof(*o));
        o->person_idx = 0;
        o->best_sim_q15 = 30000;
        o->second_sim_q15 = 10000;
        o->priority_rank = 0u;
    }
}

int z8_reid_worker_step(
    volatile z8_faceprio_state_t *st, const z8_subject_db_t *db,
    const z8_facenet_model_t *m, const z8_face_gallery_t *g,
    const z8_nv12_frame_t *f, int32_t w, int32_t h,
    int8_t *cb, int8_t *sc, int32_t un, uint32_t eu
) {
    (void)st; (void)db; (void)m; (void)g; (void)f; (void)w; (void)h;
    (void)cb; (void)sc; (void)un; (void)eu;
    conc_ws_enter(Z8_AI_RFLAG_CPU_MODELS);
    __atomic_add_fetch(&g_conc.reid_step_calls, 1u, __ATOMIC_RELAXED);
    conc_ws_leave(Z8_AI_RFLAG_CPU_MODELS);
    return 1;
}

int z8_nv12_sim_align_64x64_rgb0(
    const z8_nv12_frame_t *f, const int32_t lm[10], int8_t *out, z8_sim_xform_q12_t *xf
) {
    (void)f; (void)lm;
    if (xf) { memset(xf, 0, sizeof(*xf)); xf->a_q12 = 4096; xf->valid = 1u; }
    if (out) memset(out, 16, 64u * 64u * 4u);
    return 0;
}

int z8_nv12_sim_align_96x64_rgb(
    const z8_nv12_frame_t *f, const int32_t lm[10], int8_t *out, z8_sim_xform_q12_t *xf
) {
    (void)f; (void)lm;
    if (xf) { memset(xf, 0, sizeof(*xf)); xf->a_q12 = 4096; xf->valid = 1u; }
    if (out) memset(out, 16, 96u * 64u * 3u);
    return 0;
}

int z8_a1a_infer_neon(const z8_a1a_model_t *m, const int8_t *in, int8_t *scr, size_t sb, int8_t out[64]) {
    (void)m; (void)in; (void)scr; (void)sb;
    conc_ws_enter(Z8_AI_RFLAG_CPU_MODELS);
    __atomic_add_fetch(&g_conc.a1a_infer_calls, 1u, __ATOMIC_RELAXED);
    memset(out, 0, 64u);
    out[2] = 127;
    conc_ws_leave(Z8_AI_RFLAG_CPU_MODELS);
    return 0;
}

int z8_a1a_align_and_infer_nv12(
    const z8_land5_model_t *l5, const z8_a1a_model_t *a1,
    const z8_nv12_frame_t *f, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
    int ne, int8_t *ws, size_t wb, int8_t out[64], int32_t lmo[10]
) {
    (void)l5; (void)a1; (void)f; (void)x0; (void)y0; (void)x1; (void)y1;
    (void)ne; (void)ws; (void)wb;
    conc_ws_enter(Z8_AI_RFLAG_CPU_MODELS);
    __atomic_add_fetch(&g_conc.a1a_infer_calls, 1u, __ATOMIC_RELAXED);
    memset(out, 0, 64u);
    out[2] = 127;
    if (lmo) {
        lmo[0] = 28 * 256; lmo[1] = 36 * 256;
        lmo[2] = 68 * 256; lmo[3] = 36 * 256;
        lmo[4] = 48 * 256; lmo[5] = 52 * 256;
        lmo[6] = 34 * 256; lmo[7] = 70 * 256;
        lmo[8] = 62 * 256; lmo[9] = 70 * 256;
    }
    conc_ws_leave(Z8_AI_RFLAG_CPU_MODELS);
    return 0;
}

int z8_land5_infer_neon(const z8_land5_model_t *m, const int8_t *in, int8_t *scr, size_t sb, int32_t out[10]) {
    (void)m; (void)in; (void)scr; (void)sb;
    conc_ws_enter(Z8_AI_RFLAG_CPU_MODELS);
    __atomic_add_fetch(&g_conc.land5_infer_calls, 1u, __ATOMIC_RELAXED);
    /* Clean frontal upright 5-point landmarks inside 48x48 Q12 */
    out[0] = 1350; out[1] = 1550;
    out[2] = 2746; out[3] = 1550;
    out[4] = 2048; out[5] = 2250;
    out[6] = 1500; out[7] = 2950;
    out[8] = 2596; out[9] = 2950;
    conc_ws_leave(Z8_AI_RFLAG_CPU_MODELS);
    return 0;
}

int z8_nv12_crop_land5_roi_48x48_rgb0(
    const z8_nv12_frame_t *f, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
    int32_t ex, z8_land5_roi_t *box, int8_t *out
) {
    (void)f; (void)y1; (void)ex;
    if (box) {
        box->x0_q8   = x0 << 8;
        box->y0_q8   = y0 << 8;
        box->side_q8 = ((x1 > x0) ? (x1 - x0) : 48) << 8;
    }
    if (out) memset(out, 24, 48u * 48u * 4u);
    return 0;
}

void z8_land5_roi_q12_to_frame_q8(const z8_land5_roi_t *r, const int32_t in[10], int32_t out[10]) {
    for (int i = 0; i < 5; ++i) {
        out[2 * i]     = r->x0_q8 + (int32_t)(((int64_t)r->side_q8 * (int64_t)in[2 * i]) >> 12);
        out[2 * i + 1] = r->y0_q8 + (int32_t)(((int64_t)r->side_q8 * (int64_t)in[2 * i + 1]) >> 12);
    }
}

int z8_facenp_infer_e2e_v2(
    const void *b, uint32_t nb, uint32_t dv, const int8_t *in,
    int8_t *sc, uint32_t sb, void *ar, uint32_t ad,
    const z8_facenp_dsp_ops_t *ops, int8_t emb[64], int16_t lm[10], uint8_t *hl
) {
    (void)b; (void)nb; (void)dv; (void)in; (void)sc; (void)sb; (void)ar; (void)ad; (void)ops;
    conc_ws_enter(Z8_AI_RFLAG_SLOT3);
    __atomic_add_fetch(&g_conc.facenp_infer_calls, 1u, __ATOMIC_RELAXED);
    memset(emb, 0, 64u);
    emb[0] = 127;
    if (lm) {
        lm[0] = 1400; lm[1] = 1600;
        lm[2] = 2700; lm[3] = 1600;
        lm[4] = 2048; lm[5] = 2300;
        lm[6] = 1500; lm[7] = 3000;
        lm[8] = 2600; lm[9] = 3000;
    }
    if (hl) *hl = 1u;
    conc_ws_leave(Z8_AI_RFLAG_SLOT3);
    return Z8_FACENP_OK;
}

int z8_birdnp_validate_header_fast(const void *buf, uint32_t bytes) {
    if (!buf || bytes < (uint32_t)sizeof(Z8BirdNpHeader)) return -1;
    const Z8BirdNpHeader *h = (const Z8BirdNpHeader *)buf;
    return (h->magic == Z8_BIRDNP_MAGIC) ? Z8_BIRDNP_OK : -1;
}

int z8_birdnp_validate_container(const void *buf, uint32_t bytes) {
    return z8_birdnp_validate_header_fast(buf, bytes);
}

int z8_facenp_validate_container(const void *buf, uint32_t bytes) {
    if (!buf || bytes < (uint32_t)sizeof(Z8FaceNpHeader)) return -1;
    const Z8FaceNpHeader *h = (const Z8FaceNpHeader *)buf;
    return (h->magic == Z8_FACENP_MAGIC) ? Z8_FACENP_OK : -1;
}


int z8_birdnp_crop_96x64_nv12(
    const z8_nv12_frame_t *f, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
    int32_t ex, z8_birdnp_crop_box_t *box, int8_t *out
) {
    (void)f; (void)ex;
    if (box) {
        box->x0_q8 = x0 << 8; box->y0_q8 = y0 << 8;
        box->w_q8  = ((x1 > x0) ? (x1 - x0) : 32) << 8;
        box->h_q8  = ((y1 > y0) ? (y1 - y0) : 32) << 8;
    }
    if (out) memset(out, 10, 96u * 64u * 3u);
    return Z8_BIRDNP_OK;
}

int z8_birdnp_crop_nv12(
    const z8_nv12_frame_t *f, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
    int32_t ex, uint32_t iw, uint32_t ih, z8_birdnp_crop_box_t *box, int8_t *out
) {
    (void)iw; (void)ih;
    return z8_birdnp_crop_96x64_nv12(f, x0, y0, x1, y1, ex, box, out);
}

int z8_birdnp_infer_e2e(
    const void *b, uint32_t nb, uint32_t dv, const int8_t *in,
    int8_t *sc, uint32_t sb, void *ar, uint32_t ad,
    const z8_facenp_dsp_ops_t *ops, Z8BirdNpResult *res
) {
    (void)b; (void)nb; (void)dv; (void)in; (void)sc; (void)sb; (void)ar; (void)ad;
    conc_ws_enter(Z8_AI_RFLAG_SLOT3);
    __atomic_add_fetch(&g_conc.bird_infer_calls, 1u, __ATOMIC_RELAXED);
    if (__atomic_load_n(&g_conc.c2_route_worker_to_real_dispatch, __ATOMIC_ACQUIRE) && ops && ops->run_registry) {
        int drc = ops->run_registry(ops->user, 1u, dv + 0x1000u, ad + 0x1000u, ad + 0x13000u,
                                    (const uint8_t *)b, nb, NULL, 0u, NULL, 0u);
        if (drc != 0) {
            conc_ws_leave(Z8_AI_RFLAG_SLOT3);
            return -20;
        }
    }
    if (res) {
        memset(res, 0, sizeof(*res));
        res->is_bird = 1;
        res->bird_logit_q12 = 8192;
        res->re_visible = 1;
        res->re_vis_logit_q12 = 6000;
        res->re_x_q15 = 16384;
        res->re_y_q15 = 16384;
    }
    conc_ws_leave(Z8_AI_RFLAG_SLOT3);
    return Z8_BIRDNP_OK;
}

/* ============================================================================
 * 5. Synthetic Valid Model Payload Builders (Real Z8M1 Manifests + CRCs)
 * ============================================================================ */

static uint8_t *wrap_z8m1(uint32_t slot_id, uint32_t payload_magic, const uint8_t *pay, uint32_t pay_sz, uint32_t *out_sz) {
    uint32_t tot = (uint32_t)sizeof(Z8AiManifestHdr) + pay_sz;
    uint8_t *buf = (uint8_t *)calloc(1u, tot);
    assert(buf != NULL);
    Z8AiManifestHdr *m = (Z8AiManifestHdr *)buf;
    m->magic          = Z8_AI_MANIFEST_MAGIC;
    m->version        = Z8_AI_MANIFEST_VERSION;
    m->slot_id        = slot_id;
    m->payload_bytes  = pay_sz;
    m->payload_magic  = payload_magic;
    m->payload_crc32  = z8_ai_crc32_buf(pay, pay_sz);
    z8_ai_manifest_seal(m);
    memcpy(buf + sizeof(Z8AiManifestHdr), pay, pay_sz);
    *out_sz = tot;
    return buf;
}

uint8_t *conc_make_z8m1_facenp(uint32_t *out_sz, uint32_t tag_byte) {
    const uint32_t reg1_off = 0x1000u;
    const uint32_t reg1_sz  = 128u;
    const uint32_t reg2_off = 0x1100u;
    const uint32_t reg2_sz  = 128u;
    const uint32_t stem_off = 0x1200u;
    const uint32_t head_off = stem_off + Z8_FACENP_V3_STEM_BYTES;
    const uint32_t lm5_off  = head_off + Z8_FACENP_V3_HEAD_BYTES;
    const uint32_t pay_sz   = (lm5_off + Z8_FACENP_V3_LM5_BYTES + 63u) & ~63u;
    uint8_t *pay = (uint8_t *)calloc(1u, pay_sz);
    assert(pay != NULL);
    Z8FaceNpHeader *h = (Z8FaceNpHeader *)pay;
    h->magic = Z8_FACENP_MAGIC;
    h->version = Z8_FACENP_V3_VERSION;
    h->total_bytes = pay_sz;
    h->flags = Z8_FACENP_V2_FLAG_HAS_LM5_HEAD;
    h->stem_off = stem_off; h->stem_bytes = Z8_FACENP_V3_STEM_BYTES;
    h->reg1_off = reg1_off; h->reg1_bytes = reg1_sz;
    h->reg2_off = reg2_off; h->reg2_bytes = reg2_sz;
    h->head_off = head_off; h->head_bytes = Z8_FACENP_V3_HEAD_BYTES;
    h->lm5_head_off = lm5_off; h->lm5_head_bytes = Z8_FACENP_V3_LM5_BYTES;
    /* Valid NeuPro magic 0x5AA5A55A in Reg1 & Reg2 with pcs<=16 */
    uint32_t m_np = 0x5AA5A55Au;
    memcpy(pay + reg1_off, &m_np, 4u);
    memcpy(pay + reg2_off, &m_np, 4u);
    pay[stem_off] = (uint8_t)(tag_byte & 0xFFu);
    h->payload_crc32 = z8_ai_crc32_buf(pay + sizeof(Z8FaceNpHeader), pay_sz - (uint32_t)sizeof(Z8FaceNpHeader));
    h->header_crc32  = z8_ai_crc32_buf(pay, (uint32_t)offsetof(Z8FaceNpHeader, header_crc32));
    uint8_t *wrapped = wrap_z8m1(Z8_AI_SLOT_FACENP, Z8_AI_MAGIC_FACENP, pay, pay_sz, out_sz);
    free(pay);
    return wrapped;
}

uint8_t *conc_make_z8m1_birdnp(uint32_t *out_sz, uint32_t tag_byte) {
    const uint32_t pay_sz = 4096u;
    uint8_t *pay = (uint8_t *)calloc(1u, pay_sz);
    assert(pay != NULL);
    Z8BirdNpHeader *h = (Z8BirdNpHeader *)pay;
    h->magic = Z8_BIRDNP_MAGIC;
    h->version = 1u;
    h->total_bytes = pay_sz;
    h->in_w = 96u;
    h->in_h = 64u;
    pay[256] = (uint8_t)(tag_byte & 0xFFu);
    uint8_t *wrapped = wrap_z8m1(Z8_AI_SLOT_BIRDNP, Z8_AI_MAGIC_BIRDNP, pay, pay_sz, out_sz);
    free(pay);
    return wrapped;
}

uint8_t *conc_make_z8m1_a1a(uint32_t *out_sz, uint32_t tag_byte) {
    const uint32_t pay_sz = (uint32_t)sizeof(z8_a1a_model_t);
    uint8_t *pay = (uint8_t *)calloc(1u, pay_sz);
    assert(pay != NULL);
    z8_a1a_model_t *m = (z8_a1a_model_t *)pay;
    m->magic = Z8_A1A_MODEL_MAGIC;
    m->version = Z8_A1A_MODEL_VERSION;
    m->total_bytes = pay_sz;
    pay[256] = (uint8_t)(tag_byte & 0xFFu);
    uint8_t *wrapped = wrap_z8m1(Z8_AI_SLOT_FACE_A1A, Z8_A1A_MODEL_MAGIC, pay, pay_sz, out_sz);
    free(pay);
    return wrapped;
}

uint8_t *conc_make_z8m1_land5(uint32_t *out_sz, uint32_t tag_byte) {
    const uint32_t pay_sz = (uint32_t)sizeof(z8_land5_model_t);
    uint8_t *pay = (uint8_t *)calloc(1u, pay_sz);
    assert(pay != NULL);
    z8_land5_model_t *m = (z8_land5_model_t *)pay;
    m->magic = Z8_LAND5_MAGIC;
    m->version = Z8_LAND5_VERSION;
    m->total_bytes = pay_sz;
    pay[256] = (uint8_t)(tag_byte & 0xFFu);
    uint8_t *wrapped = wrap_z8m1(Z8_AI_SLOT_FACE_LAND5, Z8_LAND5_MAGIC, pay, pay_sz, out_sz);
    free(pay);
    return wrapped;
}

uint8_t *conc_make_z8m1_l744(uint32_t *out_sz, uint32_t payload_sz, uint32_t tag_byte) {
    uint8_t *pay = (uint8_t *)calloc(1u, payload_sz);
    assert(pay != NULL);
    uint32_t pm_lo = Z8_AI_MAGIC_PCNNP_LO;
    uint32_t pm_hi = Z8_AI_MAGIC_PCNNP_HI;
    memcpy(pay, &pm_lo, 4u);
    memcpy(pay + 4u, &pm_hi, 4u);
    for (uint32_t i = 8u; i < payload_sz; i += 4096u) {
        pay[i] = (uint8_t)((tag_byte + (i >> 12)) & 0xFFu);
    }
    uint8_t *wrapped = wrap_z8m1(Z8_AI_SLOT_BIRD744, Z8_AI_MAGIC_PCNNP_LO, pay, payload_sz, out_sz);
    free(pay);
    return wrapped;
}

static uint32_t m1_crc32_host(const uint8_t *buf, uint32_t len, int mask_hdr) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        uint8_t b = (mask_hdr && i >= 0x10u && i < 0x14u) ? 0u : buf[i];
        crc ^= (uint32_t)b;
        for (uint32_t k = 0u; k < 8u; ++k) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return ~crc;
}

uint8_t *conc_make_m1u384_bundle(uint32_t *out_sz) {
    const uint32_t tot = Z8_M1_HDR_BYTES + 4096u;
    uint8_t *buf = (uint8_t *)calloc(1u, tot);
    assert(buf != NULL);
    for (uint32_t i = Z8_M1_HDR_BYTES; i < tot; ++i) buf[i] = (uint8_t)((i * 13u) & 0xFFu);
    uint32_t *h = (uint32_t *)buf;
    h[0] = Z8_M1_BUNDLE_MAGIC;
    h[1] = 1u;
    h[2] = Z8_M1_HDR_BYTES;
    h[3] = tot;
    h[5] = m1_crc32_host(buf + Z8_M1_HDR_BYTES, tot - Z8_M1_HDR_BYTES, 0);
    h[6] = Z8_M1_NUM_REGS;
    h[4] = m1_crc32_host(buf, Z8_M1_HDR_BYTES, 1);
    *out_sz = tot;
    return buf;
}

/* ============================================================================
 * 6. Environment Lifecycle & Scene Setup
 * ============================================================================ */

void conc_set_c2_mailbox_idle(int idle) {
    if (idle) {
        __atomic_store_n(&g_conc.c2_mailbox[0], Z8_XM6_C2_MAILBOX_IDLE_W0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_conc.c2_mailbox[1], Z8_XM6_C2_MAILBOX_IDLE_W1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_conc.c2_mailbox[2], Z8_XM6_C2_MAILBOX_IDLE_W2, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_conc.c2_mailbox[3], Z8_XM6_C2_MAILBOX_IDLE_W3, __ATOMIC_SEQ_CST);
    } else {
        __atomic_store_n(&g_conc.c2_mailbox[0], 0xBEEF0001u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_conc.c2_mailbox[1], 0xBEEF0002u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_conc.c2_mailbox[2], 0xBEEF0003u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_conc.c2_mailbox[3], 0xBEEF0004u, __ATOMIC_SEQ_CST);
    }
}

static void conc_free_tracked(void) {
    pthread_mutex_lock(&g_conc.alloc_mu);
    for (uint32_t i = 0u; i < g_conc.tracked_alloc_cnt; ++i) {
        free(g_conc.tracked_allocs[i]);
        g_conc.tracked_allocs[i] = NULL;
    }
    g_conc.tracked_alloc_cnt = 0u;
    pthread_mutex_unlock(&g_conc.alloc_mu);
}

void conc_env_init(void) {
    if (g_conc_inited) return;
    memset(&g_conc, 0, sizeof(g_conc));
    pthread_mutex_init(&g_conc.vfs_mu, NULL);
    pthread_mutex_init(&g_conc.alloc_mu, NULL);
    pthread_mutex_init(&g_conc.pool_mu, NULL);

    g_conc.bounce_64k    = (uint8_t *)calloc(1u, 65536u);
    g_conc.slot3_arena   = (uint8_t *)calloc(1u, CONC_SLOT3_ARENA_SZ);
    g_conc.slot3_staging = (uint8_t *)calloc(1u, CONC_SLOT3_ARENA_SZ);
    g_conc.a1a_target    = (uint8_t *)calloc(1u, (uint32_t)sizeof(z8_a1a_model_t) + 65536u);
    g_conc.a1a_staging   = (uint8_t *)calloc(1u, (uint32_t)sizeof(z8_a1a_model_t) + 65536u);
    g_conc.land5_target  = (uint8_t *)calloc(1u, (uint32_t)sizeof(z8_land5_model_t) + 65536u);
    g_conc.land5_staging = (uint8_t *)calloc(1u, (uint32_t)sizeof(z8_land5_model_t) + 65536u);
    g_conc.ipu_target    = (uint8_t *)calloc(1u, CONC_L744_TARGET_SZ);
    g_conc.ipu_staging   = (uint8_t *)calloc(1u, CONC_L744_TARGET_SZ);
    g_conc.ipu_rom_bak   = (uint8_t *)calloc(1u, CONC_L744_TARGET_SZ);
    g_conc.m1_dsp_pool   = (uint8_t *)calloc(1u, CONC_M1_POOL_SZ);
    g_conc.lv_y          = (uint8_t *)calloc(1u, 384u * 256u);
    g_conc.lv_uv         = (uint8_t *)calloc(1u, 384u * 128u);
    assert(g_conc.bounce_64k && g_conc.slot3_arena && g_conc.ipu_target && g_conc.m1_dsp_pool);
    g_conc_inited = 1;
    conc_env_reset();
}

void conc_env_destroy(void) {
    if (!g_conc_inited) return;
    conc_set_inject_hook(NULL);
    conc_vfs_clear();
    conc_free_tracked();
    free(g_conc.bounce_64k);
    free(g_conc.slot3_arena);
    free(g_conc.slot3_staging);
    free(g_conc.a1a_target);
    free(g_conc.a1a_staging);
    free(g_conc.land5_target);
    free(g_conc.land5_staging);
    free(g_conc.ipu_target);
    free(g_conc.ipu_staging);
    free(g_conc.ipu_rom_bak);
    free(g_conc.m1_dsp_pool);
    free(g_conc.lv_y);
    free(g_conc.lv_uv);
    pthread_mutex_destroy(&g_conc.vfs_mu);
    pthread_mutex_destroy(&g_conc.alloc_mu);
    pthread_mutex_destroy(&g_conc.pool_mu);
    g_conc_inited = 0;
}

void conc_env_reset(void) {
    conc_set_inject_hook(NULL);
    conc_vfs_clear();
    conc_free_tracked();

    z8_ai_rg_host_ptr = &g_conc.rg;
    z8_ai_rg_reset_all(&g_conc.rg);

    memset(&g_conc.hub, 0, sizeof(g_conc.hub));
    memset(&g_conc.ext_slots, 0, sizeof(g_conc.ext_slots));
    memset(&g_conc.m1_st, 0, sizeof(g_conc.m1_st));
    memset(&g_conc.afb1, 0, sizeof(g_conc.afb1));
    memset(&g_conc.nf_ctrl, 0, sizeof(g_conc.nf_ctrl));
    memset(&g_conc.fp_state, 0, sizeof(g_conc.fp_state));
    memset(&g_conc.fp_gallery, 0, sizeof(g_conc.fp_gallery));
    memset(&g_conc.subject_db, 0, sizeof(g_conc.subject_db));
    memset(&g_conc.ai_ui, 0, sizeof(g_conc.ai_ui));
    memset(&g_conc.dv_mbox, 0, sizeof(g_conc.dv_mbox));
    memset(&g_conc.face_telem, 0, sizeof(g_conc.face_telem));
    memset(g_conc.slot3_arena, 0, CONC_SLOT3_ARENA_SZ);
    memset(g_conc.a1a_target, 0, sizeof(z8_a1a_model_t) + 65536u);
    memset(g_conc.land5_target, 0, sizeof(z8_land5_model_t) + 65536u);
    memset(g_conc.ipu_target, 0, CONC_L744_TARGET_SZ);
    memset(g_conc.ipu_rom_bak, 0x5A, CONC_L744_TARGET_SZ);
    memset(g_conc.m1_mgr_buf, 0, sizeof(g_conc.m1_mgr_buf));

    /* Fill high-contrast NV12 LiveView texture for sharpness gates */
    for (uint32_t y = 0u; y < 256u; ++y) {
        for (uint32_t x = 0u; x < 384u; ++x) {
            g_conc.lv_y[y * 384u + x] = (uint8_t)(((x ^ y) & 1u) ? 200u : 60u);
        }
    }
    memset(g_conc.lv_uv, 128, 384u * 128u);

    g_conc.c2_fw_loaded2 = 1u;
    g_conc.c2_loader_fault = 0u;
    g_conc.c2_state = 2u;
    conc_set_c2_mailbox_idle(1);
    g_conc.ipu_busy_mask = 0u;
    g_conc.ipu_ready_flag = 1u;
    g_conc.ipu_dir6_entry = 0ULL;
    g_conc.safe_bypass_flag = 0u;
    g_conc.standby_quiesce = 0u;
    g_conc.photo_video_sw = 0u;
    g_conc.photo_subj_detect = 2u; /* People */
    g_conc.clock_us = 1000000ULL;

    g_conc.c2_mock_mode = CONC_C2_NORMAL;
    g_conc.c2_submit_calls = 0u;
    g_conc.c2_cancel_calls = 0u;
    g_conc.c2_last_req_ptr = NULL;
    g_conc.c2_last_req_seq = 0u;
    g_conc.c2_route_worker_to_real_dispatch = 0u;
    g_conc.ldr_ipu_probe_count = 0u;
    g_conc.ldr_c2_probe_count = 0u;
    g_conc.ldr_flip_ipu_busy_on_probe = 0u;
    g_conc.ldr_flip_c2_busy_on_probe = 0u;
    g_conc.ldr_flip_ipu_busy_on_read = 0u;
    g_conc.ldr_card_reads_total = 0u;
    g_conc.ldr_live_civac_hits = 0u;
    g_conc.ldr_ipu_reboot_calls = 0u;
    g_conc.ldr_fail_ipu_reboot = 0u;
    g_conc.ldr_flip_busy_on_reboot_fail = 0u;
    g_conc.ws_active_now = 0u;
    g_conc.ws_max_overlap = 0u;
    g_conc.ws_overlap_violations = 0u;
    g_conc.ws_entries_total = 0u;
    g_conc.reader_in_infer_now = 0u;
    g_conc.slot3_reader_now = 0u;
    g_conc.cpu_mdl_reader_now = 0u;
    g_conc.loader_live_write_now = 0u;
    g_conc.loader_vs_reader_violations = 0u;
    g_conc.c2_inflight_overlap_violations = 0u;
    g_conc.heap_alloc_calls = 0u;
    g_conc.bird_infer_calls = 0u;
    g_conc.facenp_infer_calls = 0u;
    g_conc.a1a_infer_calls = 0u;
    g_conc.land5_infer_calls = 0u;
    g_conc.reid_step_calls = 0u;
    g_conc.infer_delay_iters = 0u;
    g_conc.on_card_read = NULL;

    /* Initialize AI Hub + Ext Slots */
    assert(z8_ai_hub_init(&g_conc.hub, g_conc.bounce_64k, 65536u) == 0);
    z8_ai_ext_slots_init(&g_conc.ext_slots);

    /* Wire Loader ops */
    memset(&g_conc.ldr_ops, 0, sizeof(g_conc.ldr_ops));
    g_conc.ldr_ops.card_open          = ldr_card_open;
    g_conc.ldr_ops.card_read          = ldr_card_read;
    g_conc.ldr_ops.card_close         = ldr_card_close;
    g_conc.ldr_ops.dcache_civac       = ldr_dcache_civac;
    g_conc.ldr_ops.ipu_queues_empty   = ldr_ipu_queues_empty;
    g_conc.ldr_ops.core2_mailbox_idle = ldr_c2_mailbox_idle;
    g_conc.ldr_ops.core2_hw_status    = ldr_c2_hw_status;
    g_conc.ldr_ops.ipu_reboot         = ldr_ipu_reboot;
    g_conc.ldr_ops.now_us             = ldr_now_us;
    g_conc.ldr_ops.is_safe_bypass     = ldr_is_safe_bypass;
    g_conc.ldr_ops.resolve_slot_mem   = ldr_resolve_slot_mem;
    g_conc.ldr_ops.ext_slots          = &g_conc.ext_slots;
    g_conc.ldr_ops.ipu_ready_flag     = &g_conc.ipu_ready_flag;
    g_conc.ldr_ops.ipu_dir6_entry     = &g_conc.ipu_dir6_entry;

    /* Wire NF control & AFB1 */
    g_conc.nf_ctrl.magic        = Z8_NF_CTRL_MAGIC;
    g_conc.nf_ctrl.boot_phase   = 2u;
    g_conc.nf_ctrl.enabled_mask = Z8_NF_MOD_ALL;
    g_conc.nf_ctrl.safe_bypass  = 0u;

    z8_af_b1_init_defaults(&g_conc.afb1);
    g_conc.afb1.enabled = 1u;
    g_conc.afb1.feature_mask = Z8_B1_FEAT_ALL;

    g_conc.b1_frame_rect[0] = 0; g_conc.b1_frame_rect[1] = 0;
    g_conc.b1_frame_rect[2] = 384; g_conc.b1_frame_rect[3] = 256;
    g_conc.b1_af_rect[0] = 2048; g_conc.b1_af_rect[1] = 2048;
    g_conc.b1_af_rect[2] = 1024; g_conc.b1_af_rect[3] = 1024;
    g_conc.b1_gyro_state = 3u; /* Z8_GYRO_STATE_STATIC */
    g_conc.b1_af_in_focus = 1u;
    g_conc.b1_photo_af_mode = Z8_SETDB_AF_AREA_AUTO;
    memset(&g_conc.b1_env, 0, sizeof(g_conc.b1_env));
    g_conc.b1_env.nf_ctrl                  = &g_conc.nf_ctrl;
    g_conc.b1_env.b1_state                 = &g_conc.afb1;
    g_conc.b1_env.subject_db               = &g_conc.subject_db;
    g_conc.b1_env.ss_manual_switch_active  = &g_conc.b1_manual_active;
    g_conc.b1_env.ss_manual_override_state = &g_conc.b1_manual_override;
    g_conc.b1_env.ss_switch_cmd            = &g_conc.b1_switch_cmd;
    g_conc.b1_env.ss_frame_rect            = g_conc.b1_frame_rect;
    g_conc.b1_env.ss_af_area_q12_rect      = g_conc.b1_af_rect;
    g_conc.b1_env.cv_gyro_state            = &g_conc.b1_gyro_state;
    g_conc.b1_env.l4_af_in_focus           = &g_conc.b1_af_in_focus;
    g_conc.b1_env.now_us_fn                = conc_now_us_raw;
    g_conc.b1_env.photo_af_area_mode       = &g_conc.b1_photo_af_mode;
    g_conc.b1_env.ai_hub                   = &g_conc.hub;
    z8_af_b1_set_host_env(&g_conc.b1_env);

    /* Wire Core 2 Probe ops */
    memset(&g_conc.c2_ops, 0, sizeof(g_conc.c2_ops));
    g_conc.c2_ops.hub             = &g_conc.hub;
    g_conc.c2_ops.nf_ctrl         = &g_conc.nf_ctrl;
    g_conc.c2_ops.standby_quiesce = &g_conc.standby_quiesce;
    g_conc.c2_ops.arena           = g_conc.slot3_arena;
    g_conc.c2_ops.arena_dsp_va    = CONC_SLOT3_DSP_BASE;
    g_conc.c2_ops.fw_loaded2      = &g_conc.c2_fw_loaded2;
    g_conc.c2_ops.loader_fault    = &g_conc.c2_loader_fault;
    g_conc.c2_ops.core2_state     = &g_conc.c2_state;
    g_conc.c2_ops.mailbox_words   = g_conc.c2_mailbox;
    g_conc.c2_ops.card_open       = ldr_card_open;
    g_conc.c2_ops.card_read       = ldr_card_read;
    g_conc.c2_ops.card_close      = ldr_card_close;
    g_conc.c2_ops.submit_async    = c2_submit_async;
    g_conc.c2_ops.cancel_async    = c2_cancel_async;
    g_conc.c2_ops.dcache_civac    = c2_dcache_civac;
    g_conc.c2_ops.dly_tsk         = c2_dly_tsk;
    g_conc.c2_ops.now_us          = ldr_now_us;
    g_conc.c2_ops.timeout_ms      = 4u;
    g_conc.c2_ops.drain_ms        = 4u;
    g_conc.c2_ops.idle_samples    = 2u;
    z8_xm6_c2_set_host_ops(&g_conc.c2_ops);

    /* Wire M1 Slot 36 ops */
    memset(&g_conc.m1_ops, 0, sizeof(g_conc.m1_ops));
    g_conc.m1_ops.card_open      = m1_card_open;
    g_conc.m1_ops.card_read      = m1_card_read;
    g_conc.m1_ops.card_close     = m1_card_close;
    g_conc.m1_ops.dcache_civac   = m1_civac;
    g_conc.m1_ops.fw_clean       = m1_civac;
    g_conc.m1_ops.heap_alloc     = m1_alloc;
    g_conc.m1_ops.heap_free      = m1_free;
    g_conc.m1_ops.arm_to_dsp32   = m1_arm2dsp;
    g_conc.m1_ops.is_safe_bypass = m1_is_safe;
    g_conc.m1_ops.get_dsp_pool   = m1_get_pool;
    g_conc.m1_ops.get_mgr_base   = m1_get_mgr;
    g_conc.m1_ops.now_us         = m1_now_us;
    pb_m1_set_host_env(&g_conc.m1_st, &g_conc.m1_ops);
    pb_m1_set_host_hub(&g_conc.hub);

    /* Wire Worker env */
    g_conc.fp_state.magic               = Z8_FACEPRIO_STATE_MAGIC;
    g_conc.fp_state.version             = 1u;
    g_conc.fp_state.mode                = Z8_FP_MODE_REID;
    g_conc.fp_state.flags               = Z8_FP_FLAG_FACENP_V2_TAP | Z8_FP_FLAG_BIRDNP_TAP;
    g_conc.fp_state.hyst_active_gid     = -1;
    g_conc.fp_state.reid_out.matched_gid = -1;
    g_conc.fp_state.reid_out.matched_person = -1;
    g_conc.fp_state.l0_tap.seq          = 2u;
    g_conc.fp_state.l0_tap.y_raw        = (uint64_t)(uintptr_t)g_conc.lv_y;
    g_conc.fp_state.l0_tap.uv_raw       = (uint64_t)(uintptr_t)g_conc.lv_uv;
    g_conc.fp_state.l0_tap.width        = 384u;
    g_conc.fp_state.l0_tap.height       = 256u;
    g_conc.fp_state.l0_tap.y_stride     = 384u;
    g_conc.fp_state.l0_tap.uv_stride    = 384u;

    g_conc.ai_ui.magic = Z8_AI_UI_STATE_MAGIC;
    g_conc.ai_ui.enroll_state = Z8_ENROLL_IDLE;
    g_conc.ai_ui.enroll_target_person = -1;
    g_conc.ai_ui.enroll_dup_person = -1;
    g_conc.ai_ui.fp_active_vip_person = -1;
    g_conc.ai_ui.fp_active_vip_gid = -1;

    g_conc.subject_db_ptr = &g_conc.subject_db;
    g_conc.ss_selected_gid = -1;
    z8_ai_host_fp_state = &g_conc.fp_state;

    z8_fp_worker_host_env_t wenv;
    memset(&wenv, 0, sizeof(wenv));
    wenv.nf_ctrl               = &g_conc.nf_ctrl;
    wenv.standby_quiesce       = &g_conc.standby_quiesce;
    wenv.fp_state              = &g_conc.fp_state;
    wenv.fp_gallery            = &g_conc.fp_gallery;
    wenv.fp_scratch_32k        = g_conc.fp_scratch_32k;
    wenv.subject_db_ptr        = &g_conc.subject_db_ptr;
    wenv.cv_frame_w            = 384;
    wenv.cv_frame_h            = 256;
    wenv.heap_alloc            = wk_heap_alloc;
    wenv.pool_lock_timed       = wk_pool_lock;
    wenv.pool_unlock           = wk_pool_unlock;
    wenv.pool_owns_source      = wk_pool_owns;
    wenv.now_us                = wk_now_us;
    wenv.hub                   = &g_conc.hub;
    wenv.afb1                  = &g_conc.afb1;
    wenv.slot3_arena_va        = g_conc.slot3_arena;
    wenv.slot3_arena_dsp_va    = CONC_SLOT3_DSP_BASE;
    wenv.dsp_ops               = &g_wk_dsp_ops;
    wenv.ss_selected_gid       = &g_conc.ss_selected_gid;
    wenv.ai_ui                 = &g_conc.ai_ui;
    wenv.read_photo_video_mode = wk_read_pv;
    wenv.read_subj_detect_mode = wk_read_sd;
    wenv.read_c0_submit        = wk_read_c0;
    z8_faceprio_worker_set_host_env(&wenv);
    z8_faceprio_worker_set_host_dv_mbox(&g_conc.dv_mbox);
    z8_faceprio_worker_set_host_face_telem(&g_conc.face_telem);
}

void conc_commit_slot_sync(z8_ai_slot_id_t slot_id, uint32_t flags) {
    int s_rc = z8_ai_loader_start_slot(&g_conc.hub, &g_conc.ldr_ops, slot_id, 'A', 0u, flags);
    if (s_rc != 0) {
        fprintf(stderr, "conc_commit_slot_sync start_slot(%u) failed rc=%d last_err=%u ls=%u\n",
                (unsigned)slot_id, s_rc, g_conc.hub.last_err, g_conc.hub.loader_state);
        assert(s_rc == 0);
    }
    for (int step = 0; step < 256; ++step) {
        z8_ai_step_rc_t rc = z8_ai_loader_step(&g_conc.hub, &g_conc.ldr_ops);
        if (rc == Z8_AI_STEP_COMMITTED) return;
        if (rc != Z8_AI_STEP_IN_PROGRESS && rc != Z8_AI_STEP_WAITING_QUIESCE) {
            fprintf(stderr, "conc_commit_slot_sync slot=%u step=%d rc=%d last_err=%u ls=%u\n",
                    (unsigned)slot_id, step, (int)rc, g_conc.hub.last_err, g_conc.hub.loader_state);
        }
        assert(rc == Z8_AI_STEP_IN_PROGRESS || rc == Z8_AI_STEP_WAITING_QUIESCE);
    }
    assert(!"conc_commit_slot_sync did not commit");
}

void conc_setup_live_face_scene(int with_vip_gal) {
    memset(&g_conc.subject_db, 0, sizeof(g_conc.subject_db));
    g_conc.subject_db.frame_id = 100u;
    g_conc.subject_db.detector_flags[1] = 1u; /* People */
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) g_conc.subject_db.groups[i].group_id = -1;

    z8_subject_group_t *g = &g_conc.subject_db.groups[0];
    g->state             = Z8_SUBJ_STATE_ACTIVE;
    g->group_id          = 0;
    g->generation_id     = 1u;
    g->selected_part_cat = Z8_CAT_FACE_IND;
    for (uint32_t c = 0u; c < Z8_NUM_CATEGORIES; ++c) g->part_slot[c] = -1;
    g->part_slot[Z8_CAT_FACE_IND] = 0;
    g->part_slot[Z8_CAT_HEAD_IND] = 0;
    g_conc.subject_db.group_count = 1u;

    z8_subject_part_t *p = &g_conc.subject_db.banks[Z8_CAT_FACE_IND].parts[0];
    p->state            = Z8_SUBJ_STATE_ACTIVE;
    p->confidence_score = 950;
    p->pos_src_mode     = Z8_COORD_SRC_DETECTED;
    p->size_src_mode    = Z8_COORD_SRC_DETECTED;
    p->det_cx = p->trk_cx = 192; p->det_cy = p->trk_cy = 128;
    p->det_w  = p->trk_w  = 64;  p->det_h  = p->trk_h  = 64;
    p->det_valid        = 1u;
    p->group_id         = 0;
    p->category_id      = Z8_CAT_FACE_IND;
    p->child_slot_a = p->child_slot_b = p->child_slot_c = -1;
    g_conc.subject_db.banks[Z8_CAT_FACE_IND].active_count = 1u;

    z8_subject_part_t *hp = &g_conc.subject_db.banks[Z8_CAT_HEAD_IND].parts[0];
    *hp = *p;
    hp->category_id = Z8_CAT_HEAD_IND;
    g_conc.subject_db.banks[Z8_CAT_HEAD_IND].active_count = 1u;

    if (with_vip_gal) {
        Z8FaceGalleryV2 gv2;
        z8_face_gallery_v2_init(&gv2, 128u, 0x11223344u);
        gv2.person_count = 1u;
        gv2.persons[0].enabled = 1u;
        gv2.persons[0].priority_rank = 0u;
        gv2.persons[0].embed_dim = 128u;
        strcpy(gv2.persons[0].label, "VIP0");
        gv2.persons[0].pose_tags[0] = (uint8_t)(Z8_FACE_TAG_BACKEND_FACENP | Z8_FACE_TAG_FRONTAL_BIT);
        gv2.persons[0].templates[0][0] = 127;
        gv2.persons[0].pose_tags[1] = (uint8_t)(Z8_FACE_TAG_BACKEND_A1A | Z8_FACE_TAG_FRONTAL_BIT);
        gv2.persons[0].templates[1][2] = 127;
        gv2.persons[0].template_count = 2u;
        z8_face_gallery_v2_seal_crc(&gv2);
        z8_conc_host_setup_gal_v2(&gv2);
        g_conc.fp_state.gallery_persons = 1u;
    }
}

void conc_setup_live_bird_scene(void) {
    memset(&g_conc.subject_db, 0, sizeof(g_conc.subject_db));
    g_conc.subject_db.frame_id = 200u;
    g_conc.subject_db.detector_flags[2] = 1u; /* Animal/Bird */
    for (uint32_t i = 0u; i < Z8_MAX_GROUPS; ++i) g_conc.subject_db.groups[i].group_id = -1;

    z8_subject_group_t *g = &g_conc.subject_db.groups[0];
    g->state             = Z8_SUBJ_STATE_ACTIVE;
    g->group_id          = 7;
    g->generation_id     = 3u;
    g->selected_part_cat = Z8_CAT_ANIMAL_HEAD;
    for (uint32_t c = 0u; c < Z8_NUM_CATEGORIES; ++c) g->part_slot[c] = -1;
    g->part_slot[Z8_CAT_ANIMAL_HEAD] = 0;
    g_conc.subject_db.group_count = 1u;

    z8_subject_part_t *p = &g_conc.subject_db.banks[Z8_CAT_ANIMAL_HEAD].parts[0];
    p->state            = Z8_SUBJ_STATE_ACTIVE;
    p->confidence_score = 900;
    p->pos_src_mode     = Z8_COORD_SRC_DETECTED;
    p->size_src_mode    = Z8_COORD_SRC_DETECTED;
    p->det_cx = p->trk_cx = 192; p->det_cy = p->trk_cy = 128;
    p->det_w  = p->trk_w  = 56;  p->det_h  = p->trk_h  = 56;
    p->det_valid        = 1u;
    p->group_id         = 7;
    p->category_id      = Z8_CAT_ANIMAL_HEAD;
    p->child_slot_a = p->child_slot_b = p->child_slot_c = -1;
    g_conc.subject_db.banks[Z8_CAT_ANIMAL_HEAD].active_count = 1u;
}
