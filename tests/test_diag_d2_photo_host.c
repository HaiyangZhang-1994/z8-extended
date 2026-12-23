/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan / UBSan / TSan Test Suite for Nikon Z8 Diagnostic Firmware 04.71.d4 (Phase 2)
 *
 * Covers Phase 2 Photo AF Trajectory & Recipe Replay:
 *   1. 132 KiB lazy heap alloc, OOM no-retry, SAFE.FLAG dormancy, VIEW_DIAG toggle,
 *      SNAP*.REQ & external one-shot AFTRACE.REQ / L2TRACE.REQ coexistence.
 *   2. Concurrent 30 Hz L2T1 + AFT1 + AFX1(B1+L4) + Shutter/Open + CPU2 200 ms merger
 *      under ThreadSanitizer (0 data races!).
 *   3. 95+ minute uptime wrap/saturation test: L2T1.ts_rel_us saturated at 0xFFFFFFFF and
 *      AFT1.ts_rel_us wrapped past 2^32 us TWICE -> monotonic uptime_ms within 1 ms!
 *   4. Missing-source & frame-ID gap test: cleared src_valid_mask bits, zeroed fields
 *      (ZERO stale carry-over!), and Z8_DIAG_TRKF_TRACE_GAP on frame-ID jumps.
 *   5. Multi-format & Dual-Card strict file_id + same-exposure pairing:
 *      RAW, JPG, HEIF, RAW+JPG, Motion Photo (MP02), Dual-Card Backup (A+B),
 *      Dual-Card Split (A:NEF + B:JPG), and out-of-order 20 fps burst opens -> 0 mismatches!
 *   6. Quiet-window gate (S1/S2, HDA1, <300 ms), 4 x 1 MiB SHOTS_00..03.BIN rotation with
 *      per-file dedup reset, IEEE CRC32 check, MARK_LOST/TRACE_LOST, 40-col SHOT_IDX.CSV,
 *      and PHRP (64 B) TLV inside ERR_0.BIN.
 */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z8_diag_d1.h"
#include "z8_nf_shared.h"
#include "z8_af_b1_abi.h"
#include "z8_l2_ring_trace_abi.h"
#include "z8_ai_hub_abi.h"
#include "z8_filmsim_abi.h"

#define VFS_MAX_FILES 32u
#define VFS_MAX_FDS   16u

typedef struct {
    int      used;
    char     path[64];
    uint8_t *data;
    uint32_t size;
    uint32_t cap;
} VfsFile;

typedef struct {
    int      open;
    int      file_idx;
    uint32_t pos;
    int      is_append;
} VfsFd;

typedef struct {
    Z8DiagHostOps       ops;
    Z8DiagAnchor        anchor;
    Z8NfControlState    nf_ctrl;
    Z8AiHubState        hub;
    Z8AfB1State         afb1;
    uint8_t             hda1[256];
    z8_aft1_ring_t      aft1;
    z8_l2_ring_trace_t  l2t1;

    uint64_t now_us;
    uint32_t slot13_loaded;
    uint32_t af_area_val;
    uint32_t focus_mode_val;
    uint32_t subj_photo_val;
    uint32_t photo_vid_val;
    uint32_t c64_photo_val;
    uint8_t  af_in_focus_val;
    uint32_t keymgr_w0;
    uint32_t stby_words[8];
    int      dcf_burst_active_val;

    int      fail_photo_alloc;
    uint32_t alloc_calls;
    void    *allocs[16];
    uint32_t alloc_cnt;

    VfsFile  files[VFS_MAX_FILES];
    VfsFd    fds[VFS_MAX_FDS];
    pthread_mutex_t vfs_mu;
} P2Env;

static uint32_t ref_crc32_upd(uint32_t c, const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b) c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xEDB88320));
    }
    return c;
}

static uint32_t ref_crc32(const uint8_t *p, uint32_t n) {
    return ~ref_crc32_upd(UINT32_C(0xFFFFFFFF), p, n);
}

static VfsFile *vfs_find(P2Env *e, const char *path) {
    for (uint32_t i = 0u; i < VFS_MAX_FILES; ++i) {
        if (e->files[i].used && strcmp(e->files[i].path, path) == 0) return &e->files[i];
    }
    return NULL;
}

static int vfs_find_or_create(P2Env *e, const char *path, int create) {
    for (uint32_t i = 0u; i < VFS_MAX_FILES; ++i) {
        if (e->files[i].used && strcmp(e->files[i].path, path) == 0) return (int)i;
    }
    if (!create) return -1;
    for (uint32_t i = 0u; i < VFS_MAX_FILES; ++i) {
        if (!e->files[i].used) {
            e->files[i].used = 1;
            snprintf(e->files[i].path, sizeof(e->files[i].path), "%s", path);
            e->files[i].data = NULL;
            e->files[i].size = 0u;
            e->files[i].cap  = 0u;
            return (int)i;
        }
    }
    return -1;
}

static uint64_t mock_now_us(void *ctx) {
    P2Env *e = (P2Env *)ctx;
    return __atomic_load_n(&e->now_us, __ATOMIC_ACQUIRE);
}
static uint16_t mock_core(void *ctx) { (void)ctx; return 2u; }
static char     mock_drv(void *ctx)  { (void)ctx; return 'A'; }
static uint32_t mock_bid(void *ctx)  { (void)ctx; return UINT32_C(0xD3470003); }

static void *mock_alloc(void *ctx, uint32_t bytes) {
    P2Env *e = (P2Env *)ctx;
    e->alloc_calls++;
    if (e->fail_photo_alloc && bytes >= Z8_DIAG_PHOTO_HEAP_BYTES) return NULL;
    void *p = malloc(bytes);
    assert(p != NULL && e->alloc_cnt < 16u);
    e->allocs[e->alloc_cnt++] = p;
    return p;
}

static void mock_keymgr(void *ctx, uint32_t w[11]) {
    P2Env *e = (P2Env *)ctx;
    memset(w, 0, 44u);
    w[0] = __atomic_load_n(&e->keymgr_w0, __ATOMIC_ACQUIRE);
}

static int mock_dcf_burst_active(void *ctx, uint64_t now_us, uint32_t quiet_ms) {
    P2Env *e = (P2Env *)ctx;
    (void)now_us; (void)quiet_ms;
    return __atomic_load_n(&e->dcf_burst_active_val, __ATOMIC_ACQUIRE);
}

static uint32_t mock_mkdir(void *ctx, const char *path) { (void)ctx; (void)path; return 0u; }

static int32_t mock_open(void *ctx, const char *path, uint32_t flags, uint32_t mode) {
    P2Env *e = (P2Env *)ctx; (void)mode;
    pthread_mutex_lock(&e->vfs_mu);
    int is_creat  = ((flags & 0x100u) != 0u);
    int is_trunc  = ((flags & 0x200u) != 0u);
    int is_append = ((flags & 0x008u) != 0u);
    int fi = vfs_find_or_create(e, path, is_creat);
    if (fi < 0) { pthread_mutex_unlock(&e->vfs_mu); return -1; }
    if (is_trunc) e->files[fi].size = 0u;
    int fd = -1;
    for (uint32_t i = 0u; i < VFS_MAX_FDS; ++i) {
        if (!e->fds[i].open) {
            e->fds[i].open      = 1;
            e->fds[i].file_idx  = fi;
            e->fds[i].pos       = is_append ? e->files[fi].size : 0u;
            e->fds[i].is_append = is_append;
            fd = (int)i;
            break;
        }
    }
    pthread_mutex_unlock(&e->vfs_mu);
    return fd;
}

static uint32_t mock_seek(void *ctx, int32_t fd, int64_t off, uint32_t whence, uint64_t *pos_out) {
    P2Env *e = (P2Env *)ctx;
    pthread_mutex_lock(&e->vfs_mu);
    if (fd < 0 || (uint32_t)fd >= VFS_MAX_FDS || !e->fds[fd].open) { pthread_mutex_unlock(&e->vfs_mu); return 0u; }
    VfsFile *f = &e->files[e->fds[fd].file_idx];
    int64_t base = (whence == 2u) ? (int64_t)f->size : ((whence == 1u) ? (int64_t)e->fds[fd].pos : 0);
    int64_t np = base + off;
    if (np < 0) np = 0;
    e->fds[fd].pos = (uint32_t)np;
    if (pos_out) *pos_out = (uint64_t)np;
    pthread_mutex_unlock(&e->vfs_mu);
    return 1u; /* Nikon ROM seek returns non-zero on success */
}

static uint32_t mock_read(void *ctx, int32_t fd, void *buf, uint32_t bytes, uint32_t *got) {
    P2Env *e = (P2Env *)ctx;
    pthread_mutex_lock(&e->vfs_mu);
    if (fd < 0 || (uint32_t)fd >= VFS_MAX_FDS || !e->fds[fd].open) { pthread_mutex_unlock(&e->vfs_mu); return 1u; }
    VfsFile *f = &e->files[e->fds[fd].file_idx];
    uint32_t avail = (e->fds[fd].pos < f->size) ? (f->size - e->fds[fd].pos) : 0u;
    uint32_t n = (bytes < avail) ? bytes : avail;
    if (n) memcpy(buf, f->data + e->fds[fd].pos, n);
    e->fds[fd].pos += n;
    if (got) *got = n;
    pthread_mutex_unlock(&e->vfs_mu);
    return 0u;
}

static uint32_t mock_write(void *ctx, int32_t fd, const void *buf, uint32_t bytes, uint32_t *done) {
    P2Env *e = (P2Env *)ctx;
    pthread_mutex_lock(&e->vfs_mu);
    if (fd < 0 || (uint32_t)fd >= VFS_MAX_FDS || !e->fds[fd].open) { pthread_mutex_unlock(&e->vfs_mu); return 1u; }
    VfsFile *f = &e->files[e->fds[fd].file_idx];
    if (e->fds[fd].is_append) e->fds[fd].pos = f->size;
    uint32_t end = e->fds[fd].pos + bytes;
    if (end > f->cap) {
        uint32_t nc = f->cap ? f->cap : 4096u;
        while (nc < end) nc *= 2u;
        uint8_t *nd = realloc(f->data, nc);
        assert(nd != NULL);
        f->data = nd;
        f->cap  = nc;
    }
    memcpy(f->data + e->fds[fd].pos, buf, bytes);
    e->fds[fd].pos = end;
    if (end > f->size) f->size = end;
    if (done) *done = bytes;
    pthread_mutex_unlock(&e->vfs_mu);
    return 0u;
}

static uint32_t mock_close(void *ctx, int32_t fd) {
    P2Env *e = (P2Env *)ctx;
    pthread_mutex_lock(&e->vfs_mu);
    if (fd >= 0 && (uint32_t)fd < VFS_MAX_FDS) e->fds[fd].open = 0;
    pthread_mutex_unlock(&e->vfs_mu);
    return 0u;
}

static uint32_t mock_remove(void *ctx, const char *path) {
    P2Env *e = (P2Env *)ctx;
    pthread_mutex_lock(&e->vfs_mu);
    VfsFile *f = vfs_find(e, path);
    if (f) { free(f->data); memset(f, 0, sizeof(*f)); }
    pthread_mutex_unlock(&e->vfs_mu);
    return 0u;
}

static uint32_t mock_rename(void *ctx, const char *from, const char *to) {
    P2Env *e = (P2Env *)ctx;
    pthread_mutex_lock(&e->vfs_mu);
    VfsFile *sf = vfs_find(e, from);
    if (!sf) { pthread_mutex_unlock(&e->vfs_mu); return 1u; }
    VfsFile *df = vfs_find(e, to);
    if (df) { free(df->data); memset(df, 0, sizeof(*df)); }
    snprintf(sf->path, sizeof(sf->path), "%s", to);
    pthread_mutex_unlock(&e->vfs_mu);
    return 0u;
}

static void p2_init(P2Env *e) {
    memset(e, 0, sizeof(*e));
    pthread_mutex_init(&e->vfs_mu, NULL);
    e->nf_ctrl.magic        = Z8_NF_CTRL_MAGIC;
    e->nf_ctrl.boot_phase   = Z8_NF_BOOT_ACTIVE;
    e->nf_ctrl.active_drive = 1u;
    e->hub.magic            = Z8_AI_HUB_MAGIC;
    e->afb1.magic           = Z8_AF_B1_MAGIC;
    e->afb1.version         = Z8_AF_B1_VERSION;
    e->afb1.enabled         = 1u;
    *(uint32_t *)(void *)e->hda1 = UINT32_C(0x31414448); /* 'HDA1' */
    e->af_area_val          = 6u; /* SettingDB 6 -> Auto 0x8011 -> low8 0x11 */
    e->focus_mode_val       = 2u; /* AF-C */
    e->subj_photo_val       = 4u; /* Birds */
    e->c64_photo_val        = 12u;
    e->af_in_focus_val      = 1u;
    e->now_us               = UINT64_C(1000000);

    e->ops.ctx               = e;
    e->ops.now_us            = mock_now_us;
    e->ops.read_core         = mock_core;
    e->ops.active_drive      = mock_drv;
    e->ops.read_build_id     = mock_bid;
    e->ops.heap_alloc        = mock_alloc;
    e->ops.card_mkdir        = mock_mkdir;
    e->ops.card_open         = mock_open;
    e->ops.card_seek         = mock_seek;
    e->ops.card_read         = mock_read;
    e->ops.card_write        = mock_write;
    e->ops.card_close        = mock_close;
    e->ops.card_remove       = mock_remove;
    e->ops.card_rename       = mock_rename;
    e->ops.read_keymgr       = mock_keymgr;
    e->ops.dcf_burst_active  = mock_dcf_burst_active;
    e->ops.anchor            = &e->anchor;
    e->ops.stby_words        = e->stby_words;
    e->ops.nf_ctrl           = &e->nf_ctrl;
    e->ops.hub               = &e->hub;
    e->ops.afb1              = &e->afb1;
    e->ops.hda1              = e->hda1;
    e->ops.aft1_ring         = &e->aft1;
    e->ops.l2t1_ring         = &e->l2t1;
    e->ops.slot13_loaded_ptr = &e->slot13_loaded;
    e->ops.af_area_ptr       = &e->af_area_val;
    e->ops.focus_mode_ptr    = &e->focus_mode_val;
    e->ops.subj_photo_ptr    = &e->subj_photo_val;
    e->ops.photo_vid_ptr     = &e->photo_vid_val;
    e->ops.c64_photo_pc_ptr  = &e->c64_photo_val;
    e->ops.af_in_focus_ptr   = &e->af_in_focus_val;

    z8_diag_set_host_ops(&e->ops);
}

static void p2_free(P2Env *e) {
    z8_diag_set_host_ops(NULL);
    for (uint32_t i = 0u; i < e->alloc_cnt; ++i) free(e->allocs[i]);
    for (uint32_t i = 0u; i < VFS_MAX_FILES; ++i) free(e->files[i].data);
    pthread_mutex_destroy(&e->vfs_mu);
}

/* Lock-free atomic writers mirroring real firmware B1 / A1 / L4 producers */
static void push_aft1(P2Env *e, uint32_t fid, uint64_t ts_us, int16_t cx, int16_t cy,
                      int8_t nbin, int8_t fbin, uint8_t b1_flg, uint8_t pos_src, uint8_t in_foc) {
    z8_aft1_ring_t *r = &e->aft1;
    uint32_t cap = r->hdr.max_frames ? r->hdr.max_frames : Z8_AFT1_MAX_FRAMES;
    uint32_t w = __atomic_load_n(&r->hdr.frames_written, __ATOMIC_RELAXED);
    if (w == 0u) __atomic_store_n(&r->hdr.start_ts_us, ts_us, __ATOMIC_RELAXED);
    uint64_t st = __atomic_load_n(&r->hdr.start_ts_us, __ATOMIC_RELAXED);
    __atomic_store_n(&r->hdr.end_ts_us, ts_us, __ATOMIC_RELAXED);
    __atomic_store_n(&r->hdr.cv_w, 384, __ATOMIC_RELAXED);
    __atomic_store_n(&r->hdr.cv_h, 256, __ATOMIC_RELAXED);

    z8_aft1_frame_t loc;
    memset(&loc, 0, sizeof(loc));
    loc.frame_id         = fid;
    loc.ts_rel_us        = (uint32_t)(ts_us - st); /* Exact 32-bit wrap! */
    loc.gyro_state       = 3u;
    loc.pri_gid          = 5;
    loc.active_part_slot = 2u;
    loc.pos_src_mode     = pos_src;
    loc.af_in_focus      = in_foc;
    loc.b1_flags         = b1_flg;
    loc.pre_cx           = cx; loc.pre_cy = cy; loc.pre_w = 24; loc.pre_h = 24;
    loc.post_cx          = cx; loc.post_cy = cy; loc.post_w = 18; loc.post_h = 18;
    loc.pri_conf         = 880;
    loc.near_bin         = nbin;
    loc.far_bin          = fbin;
    loc.bin_gap          = (nbin >= 0 && fbin > nbin) ? (uint8_t)(fbin - nbin) : 0u;
    loc.depth_valid_cnt  = (nbin >= 0) ? 40u : 0u;
    loc.depth_near_cnt   = (nbin >= 0) ? 18u : 0u;
    loc.depth_far_cnt    = (fbin >= 0) ? 12u : 0u;
    loc.bias_x_q8        = 32;
    loc.bias_y_q8        = -16;

    volatile uint32_t *dw = (volatile uint32_t *)(void *)&r->frames[w % cap];
    const uint32_t *sw = (const uint32_t *)(const void *)&loc;
    for (uint32_t k = 0u; k < (uint32_t)(sizeof(loc) / 4u); ++k) {
        __atomic_store_n(&dw[k], sw[k], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&r->hdr.frames_written, w + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&e->afb1.last_frame_id, fid, __ATOMIC_RELEASE);
}

static void push_l2t1(P2Env *e, uint32_t fid, uint32_t ts_rel_sat, int16_t det_cx, int16_t trk_cx, uint8_t pflg) {
    z8_l2_ring_trace_t *r = &e->l2t1;
    uint32_t cap = r->hdr.max_frames ? r->hdr.max_frames : Z8_L2_TRACE_MAX_FRAMES;
    uint32_t w = __atomic_load_n(&r->hdr.frames_written, __ATOMIC_RELAXED);
    __atomic_store_n(&r->hdr.cv_w, 384, __ATOMIC_RELAXED);
    __atomic_store_n(&r->hdr.cv_h, 256, __ATOMIC_RELAXED);

    z8_l2_trace_frame_t loc;
    memset(&loc, 0, sizeof(loc));
    loc.frame_id       = fid;
    loc.ts_rel_us      = ts_rel_sat;
    loc.gyro_state     = 3u;
    loc.subj_count     = 1u;
    loc.stock_pri_gid  = 5;
    loc.final_pri_gid  = 5;
    loc.stock_pri_part = 1;
    loc.final_pri_part = 2;
    loc.pol_flags      = pflg;
    loc.cv_h_div2      = 128u;
    loc.subj[0].group_id         = 5;
    loc.subj[0].confidence_score = 910;
    loc.subj[0].det_cx  = det_cx; loc.subj[0].det_cy = 120; loc.subj[0].det_w = 22; loc.subj[0].det_h = 22;
    loc.subj[0].trk_cx  = trk_cx; loc.subj[0].trk_cy = 121; loc.subj[0].trk_w = 22; loc.subj[0].trk_h = 22;
    loc.subj[0].pred_cx = trk_cx; loc.subj[0].pred_cy = 122; loc.subj[0].pred_w = 20; loc.subj[0].pred_h = 20;
    loc.subj[0].det_age = 1u;
    loc.subj[0].trk_age = 0u;

    volatile uint32_t *dw = (volatile uint32_t *)(void *)&r->frames[w % cap];
    const uint32_t *sw = (const uint32_t *)(const void *)&loc;
    for (uint32_t k = 0u; k < (uint32_t)(sizeof(loc) / 4u); ++k) {
        __atomic_store_n(&dw[k], sw[k], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&r->hdr.frames_written, w + 1u, __ATOMIC_RELEASE);
}

static void push_afx_b1(P2Env *e, uint32_t fid, int8_t vip_id, int16_t vip_sc,
                        uint8_t bird_fsm, uint8_t c2_kind, uint16_t zoom_q8, uint16_t conf) {
    uint64_t va = __atomic_load_n(&e->anchor.afx_b1_va, __ATOMIC_ACQUIRE);
    if (!va) return;
    Z8DiagAfxB1 loc;
    memset(&loc, 0, sizeof(loc));
    loc.frame_id       = fid;
    loc.vip_score_q15  = vip_sc;
    loc.vip_id         = vip_id;
    loc.bird_fsm_state = bird_fsm;
    loc.c2_kind        = c2_kind;
    loc.c2_zoom_q8     = zoom_q8;
    loc.c2_conf        = conf;
    loc.b1_ext_flags   = (uint8_t)((vip_id >= 0 ? 1u : 0u) | (c2_kind ? 8u : 0u));

    volatile uint32_t *dw = (volatile uint32_t *)(uintptr_t)(va + (uint64_t)(fid & 127u) * 16u);
    const uint32_t *sw = (const uint32_t *)(const void *)&loc;
    __atomic_store_n(&dw[0], 0u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&dw[1], sw[1], __ATOMIC_RELAXED);
    __atomic_store_n(&dw[2], sw[2], __ATOMIC_RELAXED);
    __atomic_store_n(&dw[3], sw[3], __ATOMIC_RELAXED);
    __atomic_store_n(&dw[0], fid, __ATOMIC_RELEASE);
}

static void push_afx_l4(P2Env *e, uint32_t fid, int16_t scx, int16_t scy, int16_t sw, int16_t sh,
                        uint8_t sel, uint8_t flg) {
    uint64_t va = __atomic_load_n(&e->anchor.afx_l4_va, __ATOMIC_ACQUIRE);
    if (!va) return;
    Z8DiagAfxL4 loc;
    memset(&loc, 0, sizeof(loc));
    loc.frame_id = fid;
    loc.l4_scx = scx; loc.l4_scy = scy; loc.l4_sw = sw; loc.l4_sh = sh;
    loc.l4_sel = sel; loc.l4_flags = flg; loc.l4_score = 920u;

    volatile uint32_t *dw = (volatile uint32_t *)(uintptr_t)(va + (uint64_t)(fid & 127u) * 16u);
    const uint32_t *swp = (const uint32_t *)(const void *)&loc;
    __atomic_store_n(&dw[0], 0u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&dw[1], swp[1], __ATOMIC_RELAXED);
    __atomic_store_n(&dw[2], swp[2], __ATOMIC_RELAXED);
    __atomic_store_n(&dw[3], swp[3], __ATOMIC_RELAXED);
    __atomic_store_n(&dw[0], fid, __ATOMIC_RELEASE);
}

/* ============================================================================
 * Test 1: Heap Allocation, OOM No-Retry, Toggle, SAFE.FLAG & SNAP*.REQ Guard
 * ============================================================================ */
static void test_heap_toggle_and_snap_coexistence(void) {
    P2Env *e = calloc(1, sizeof(P2Env));
    assert(e != NULL);

    /* 1a. Disabled photo_replay -> 0 Phase 2 heap alloc */
    p2_init(e);
    z8_diag_init_early();
    z8_diag_set_photo_replay(0u);
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.heap_ready == 1u);
    assert(e->anchor.photo_heap_ready == 0u);
    assert(e->alloc_calls == 1u); /* Phase 1 48 KiB only! */
    assert(e->afb1.trace_armed == 0u && e->l2t1.hdr.armed == 0u);

    /* Toggle ON -> allocates 132 KiB once & arms rolling AFT1 + L2T1 */
    z8_diag_set_photo_replay(1u);
    z8_diag_worker_tick('A', e->now_us + 100000ULL);
    assert(e->anchor.photo_heap_ready == 1u);
    assert(e->alloc_calls == 2u);
    assert(e->afb1.trace_armed == 1u && e->aft1.hdr.mode == 1u);
    assert(e->l2t1.hdr.armed == 1u && e->l2t1.hdr.mode == 1u);
    assert(e->anchor.diag_owns_aft1 == 1u && e->anchor.diag_owns_l2t1 == 1u);

    /* Toggle OFF -> immediately disarms owned AFT1 + L2T1 */
    z8_diag_set_photo_replay(0u);
    assert(e->afb1.trace_armed == 0u && e->aft1.hdr.armed == 0u);
    assert(e->l2t1.hdr.armed == 0u);
    p2_free(e);

    /* 1b. External SNAP744.REQ active -> snap_req_suspended==1 & AFT1 NOT clobbered */
    p2_init(e);
    e->hub.snap_reserved[0] = 744u; /* SNAP744.REQ pending */
    e->aft1.hdr.magic = UINT32_C(0x31535049); /* 'IPS1' snapshot marker */
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.photo_heap_ready == 1u);
    assert(e->anchor.snap_req_suspended == 1u);
    assert(e->afb1.trace_armed == 0u);
    assert(e->aft1.hdr.magic == UINT32_C(0x31535049)); /* untouched! */
    assert(e->l2t1.hdr.armed == 1u); /* L2T1 still runs independently */
    p2_free(e);

    /* 1c. External one-shot AFTRACE.REQ / L2TRACE.REQ -> NOT overwritten or disarmed! */
    p2_init(e);
    e->aft1.hdr.magic = Z8_AFT1_MAGIC; e->aft1.hdr.mode = 0u; e->aft1.hdr.armed = 1u;
    e->afb1.trace_armed = 1u;
    e->l2t1.hdr.magic = Z8_L2_TRACE_MAGIC; e->l2t1.hdr.mode = 0u; e->l2t1.hdr.armed = 1u;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.snap_req_suspended == 1u);
    assert(e->anchor.diag_owns_aft1 == 0u && e->anchor.diag_owns_l2t1 == 0u);
    z8_diag_set_photo_replay(0u);
    assert(e->afb1.trace_armed == 1u && e->aft1.hdr.armed == 1u && e->l2t1.hdr.armed == 1u);
    p2_free(e);

    /* 1d. 132 KiB OOM -> photo_heap_oom=1, never retries, Phase 1 stays healthy */
    p2_init(e);
    e->fail_photo_alloc = 1;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.heap_ready == 1u);
    assert(e->anchor.photo_heap_ready == 0u);
    assert(e->anchor.photo_heap_oom == 1u);
    assert(e->anchor.photo_replay_enabled == 0u);
    uint32_t calls_after_oom = e->alloc_calls;
    z8_diag_set_photo_replay(1u);
    z8_diag_worker_tick('A', e->now_us + 500000ULL);
    assert(e->alloc_calls == calls_after_oom); /* NEVER retries */
    assert(e->anchor.photo_replay_enabled == 0u);
    p2_free(e);

    /* 1e. SAFE.FLAG -> 0 alloc, 0 arm */
    p2_init(e);
    e->nf_ctrl.safe_bypass = 1u;
    e->nf_ctrl.bypass_reason = Z8_NF_BYPASS_SAFE_FLAG;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_worker_tick('A', e->now_us + 500000ULL);
    assert(e->alloc_calls == 0u && e->anchor.photo_heap_ready == 0u);
    p2_free(e);

    free(e);
    printf("[PASS] test_heap_toggle_and_snap_coexistence\n");
}

/* ============================================================================
 * Test 2: 95+ Minute Uptime Wrap & L2T1 Saturation Test (§8.3)
 * ============================================================================ */
static void test_95min_wrap_and_saturation(void) {
    P2Env *e = calloc(1, sizeof(P2Env));
    assert(e != NULL);
    p2_init(e);
    e->now_us = UINT64_C(1000000); /* boot_ts_us = 1.000 s */
    z8_diag_on_boot_card_ready('A', e->now_us);

    /* Timestamps crossing TWO 32-bit us wraps (71.58 min & 143.16 min):
     * 10 s, 71.5 min, 71.6 min (wrap #1), 95.0 min, 145.0 min (wrap #2)! */
    const uint64_t times_us[] = {
        UINT64_C(11000000),
        UINT64_C(4291000000),
        UINT64_C(4297000000),
        UINT64_C(5701000000),
        UINT64_C(8701000000)
    };
    uint32_t prev_up = 0u;
    uint32_t fid = 10u;
    for (uint32_t t = 0u; t < 5u; ++t) {
        /* Push 3 consecutive 33.333 ms frames at each epoch, with L2T1 saturated at 0xFFFFFFFF */
        for (uint32_t k = 0u; k < 3u; ++k) {
            uint64_t ts = times_us[t] + (uint64_t)k * 33333ULL;
            __atomic_store_n(&e->now_us, ts, __ATOMIC_RELEASE);
            push_l2t1(e, fid, UINT32_C(0xFFFFFFFF), 192, 190, 0u);
            push_afx_b1(e, fid, 2, 24500, 4u, 1u, 512u, 910u);
            push_afx_l4(e, fid, 4120, 2750, 320, 320, 1u, 0x0Bu);
            push_aft1(e, fid, ts, 192, 128, 8, 18, Z8_AFT1_FFLAG_DEPTH_SHRUNK, 1u, 1u);
            fid++;
        }
        uint32_t got = z8_diag_photo_merge_now(times_us[t] + 100000ULL);
        assert(got == 3u);
        const Z8DiagTrkFrame *trk = (const Z8DiagTrkFrame *)(uintptr_t)e->anchor.trk_va;
        uint32_t th = e->anchor.trk_head;
        for (uint32_t k = 0u; k < 3u; ++k) {
            const Z8DiagTrkFrame *f = &trk[(th - 3u + k) & (Z8_DIAG_TRK_CAP - 1u)];
            uint64_t expected_ms = ((times_us[t] + (uint64_t)k * 33333ULL) - UINT64_C(1000000)) / 1000ULL;
            int64_t diff = (int64_t)f->uptime_ms - (int64_t)expected_ms;
            assert(diff >= -1 && diff <= 1);
            assert(f->uptime_ms > prev_up);
            prev_up = f->uptime_ms;
        }
    }
    p2_free(e);
    free(e);
    printf("[PASS] test_95min_wrap_and_saturation (0 -> 145 min, 2 wraps, <=1 ms accuracy)\n");
}

/* ============================================================================
 * Test 3: Missing-Source Zeroing (No Stale Carry-Over!) & Frame-ID Gap Flag
 * ============================================================================ */
static void test_missing_sources_and_gaps(void) {
    P2Env *e = calloc(1, sizeof(P2Env));
    assert(e != NULL);
    p2_init(e);
    e->c64_photo_val = 5u;
    z8_diag_on_boot_card_ready('A', e->now_us);

    uint64_t ts0 = UINT64_C(2000000);
    /* Frame 100: ALL 5 sources present */
    push_l2t1(e, 100u, 1000u, 150, 148, Z8_L2T_PFLAG_POL_PAN_ACTIVE);
    push_afx_b1(e, 100u, 3, 22000, 4u, 2u, 640u, 850u);
    push_afx_l4(e, 100u, 4000, 2600, 300, 300, 1u, 0x0Bu);
    push_aft1(e, 100u, ts0, 150, 120, 6, 15, Z8_AFT1_FFLAG_PART_TIGHTENED, 1u, 1u);

    /* Frame 101: L2T1 & AFX_L4 MISSING -> must clear bits & zero fields (no carry-over!) */
    push_afx_b1(e, 101u, 3, 21000, 4u, 2u, 640u, 840u);
    push_aft1(e, 101u, ts0 + 33333ULL, 155, 122, 6, 15, 0u, 0u, 1u);

    /* Frame 105: Frame-ID jump (101 -> 105) + AFX_B1 & PDAF missing -> TRACE_GAP + zeroed */
    push_l2t1(e, 105u, 5000u, 180, 178, 0u);
    push_afx_l4(e, 105u, 4200, 2800, 280, 280, 3u, 0x09u);
    push_aft1(e, 105u, ts0 + 166666ULL, 180, 130, -1, -1, 0u, 2u, 0u);

    assert(z8_diag_photo_merge_now(ts0 + 200000ULL) == 3u);
    const Z8DiagTrkFrame *trk = (const Z8DiagTrkFrame *)(uintptr_t)e->anchor.trk_va;

    const Z8DiagTrkFrame *f0 = &trk[0];
    assert(f0->frame_id == 100u);
    assert(f0->src_valid_mask == (Z8_DIAG_SRCV_L2T1 | Z8_DIAG_SRCV_AFT1 | Z8_DIAG_SRCV_AFX_B1 | Z8_DIAG_SRCV_AFX_L4 | Z8_DIAG_SRCV_PDAF_DEPTH));
    assert(f0->det_cx == 150 && f0->l4_scx == 4000 && f0->vip_id == 3 && f0->near_bin == 6);
    assert((f0->trk_flags & Z8_DIAG_TRKF_TRACE_GAP) == 0u);

    const Z8DiagTrkFrame *f1 = &trk[1];
    assert(f1->frame_id == 101u);
    assert((f1->src_valid_mask & Z8_DIAG_SRCV_L2T1) == 0u);
    assert((f1->src_valid_mask & Z8_DIAG_SRCV_AFX_L4) == 0u);
    assert(f1->det_cx == 0 && f1->det_w == 0 && f1->trk_cx == 0 && f1->pred_cx == 0);
    assert(f1->l4_scx == 0 && f1->l4_scy == 0 && f1->l4_sw == 0 && f1->l4_sh == 0 && f1->l4_sel_flags == 0u);
    assert((f1->trk_flags & Z8_DIAG_TRKF_TRACE_GAP) == 0u);

    const Z8DiagTrkFrame *f2 = &trk[2];
    assert(f2->frame_id == 105u);
    assert((f2->trk_flags & Z8_DIAG_TRKF_TRACE_GAP) != 0u);
    assert(e->anchor.trk_gap_events == 1u);
    assert((f2->src_valid_mask & Z8_DIAG_SRCV_AFX_B1) == 0u);
    assert((f2->src_valid_mask & Z8_DIAG_SRCV_PDAF_DEPTH) == 0u);
    assert(f2->vip_id == -1 && f2->vip_score_q15 == 0 && f2->bird_c2_pack == 0 && f2->c2_zoom_q8 == 0);
    assert(f2->near_bin == -1 && f2->far_bin == -1 && f2->bin_gap == 0u);

    p2_free(e);
    free(e);
    printf("[PASS] test_missing_sources_and_gaps\n");
}

/* ============================================================================
 * Test 4: Multi-Format, Dual-Card & Out-of-Order 20 fps Burst Pairing + CSV
 * ============================================================================ */
static uint32_t count_csv_cols(const char *line) {
    uint32_t c = 1u;
    for (const char *p = line; *p && *p != '\n'; ++p) if (*p == ',') c++;
    return c;
}

static void test_multiformat_dualcard_and_burst_pairing(void) {
    P2Env *e = calloc(1, sizeof(P2Env));
    assert(e != NULL);
    p2_init(e);
    e->c64_photo_val = 5u;
    z8_diag_on_boot_card_ready('A', e->now_us);

    Z8FilmSimConfig fsc;
    memset(&fsc, 0, sizeof(fsc));
    fsc.film_style = 1u; fsc.hdf_level = 2u; fsc.hdf_style = 1u;
    fsc.zf_intensity = 25u; fsc.zf_size = 1u; fsc.raw_apply = 1u; fsc.xm6_mode = 1u;

    /* Feed steady 30 Hz AF trajectory from t=2.0 s to t=6.0 s */
    uint32_t fid = 500u;
    for (uint32_t i = 0u; i < 60u; ++i) {
        uint64_t ts = UINT64_C(2000000) + (uint64_t)i * 33333ULL;
        push_l2t1(e, fid, i * 33333u, 192, 191, 0u);
        push_afx_b1(e, fid, 1, 23456, 3u, 1u, 512u, 880u);
        push_afx_l4(e, fid, 4128, 2752, 340, 340, 1u, 0x0Bu);
        push_aft1(e, fid, ts, 192, 128, 7, 16, Z8_AFT1_FFLAG_DEPTH_SHRUNK, 1u, 1u);
        fid++;
    }
    assert(z8_diag_photo_merge_now(UINT64_C(4000000)) == 60u);

    /* Shot 1: Single RAW */
    e->now_us = UINT64_C(2500000); z8_diag_on_photo_press(); z8_diag_on_photo_resize(1u, 0u, &fsc, 1, 1);
    z8_diag_on_photo_file_open_ex(1001u, "A:\\DCIM\\100NCZ_8\\DSC_0001.NEF", 29u, e->now_us + 20000ULL);
    /* Shot 2: Single JPG */
    e->now_us = UINT64_C(2600000); z8_diag_on_photo_resize(3u, 0u, &fsc, 1, 0);
    z8_diag_on_photo_file_open_ex(1002u, "A:\\DCIM\\100NCZ_8\\DSC_0002.JPG", 29u, e->now_us + 25000ULL);
    /* Shot 3: HEIF */
    e->now_us = UINT64_C(2700000); z8_diag_on_photo_resize(3u, 1u, &fsc, 0, 0);
    z8_diag_on_photo_file_open_ex(1003u, "A:\\DCIM\\100NCZ_8\\DSC_0003.HIF", 29u, e->now_us + 30000ULL);
    /* Shot 4: RAW+JPG shared file_id */
    e->now_us = UINT64_C(2800000); z8_diag_on_photo_resize(0u, 0u, &fsc, 1, 0);
    z8_diag_on_photo_file_open_ex(1004u, "A:\\DCIM\\100NCZ_8\\DSC_0004.NEF", 29u, e->now_us + 15000ULL);
    z8_diag_on_photo_file_open_ex(1004u, "A:\\DCIM\\100NCZ_8\\DSC_0004.JPG", 29u, e->now_us + 35000ULL);
    /* Shot 5: Motion Photo (MP02) */
    e->now_us = UINT64_C(2900000); z8_diag_on_photo_resize(3u, 0u, &fsc, 1, 0);
    z8_diag_on_photo_file_open_ex(1005u, "A:\\DCIM\\100NCZ_8\\DSC_0005.JPG", 29u, e->now_us + 15000ULL);
    z8_diag_on_photo_mp02_attached(1005u, "A:\\DCIM\\100NCZ_8\\DSC_0005.JPG");
    /* Shot 6: Dual-Card Backup (same file_id on A: and B:) */
    e->now_us = UINT64_C(3000000); z8_diag_on_photo_resize(1u, 0u, &fsc, 0, 0);
    z8_diag_on_photo_file_open_ex(1006u, "A:\\DCIM\\100NCZ_8\\DSC_0006.NEF", 29u, e->now_us + 10000ULL);
    z8_diag_on_photo_file_open_ex(1006u, "B:\\DCIM\\100NCZ_8\\DSC_0006.NEF", 29u, e->now_us + 45000ULL);
    /* Shot 7: Dual-Card Split (A:NEF id=1007 + B:JPG id=1008, same stem!) */
    e->now_us = UINT64_C(3100000); z8_diag_on_photo_resize(0u, 0u, &fsc, 1, 0);
    z8_diag_on_photo_file_open_ex(1007u, "A:\\DCIM\\100NCZ_8\\DSC_0007.NEF", 29u, e->now_us + 12000ULL);
    z8_diag_on_photo_file_open_ex(1008u, "B:\\DCIM\\100NCZ_8\\DSC_0007.JPG", 29u, e->now_us + 40000ULL);
    /* Shots 8, 9, 10: 20 fps burst (50 ms apart) with OUT-OF-ORDER file opens! */
    e->now_us = UINT64_C(3200000); z8_diag_on_photo_resize(0u, 0u, &fsc, 1, 0);
    e->now_us = UINT64_C(3250000); z8_diag_on_photo_resize(0u, 0u, &fsc, 1, 0);
    e->now_us = UINT64_C(3300000); z8_diag_on_photo_resize(0u, 0u, &fsc, 1, 0);
    z8_diag_on_photo_file_open_ex(1009u, "A:\\DCIM\\100NCZ_8\\DSC_0008.NEF", 29u, UINT64_C(3220000));
    z8_diag_on_photo_file_open_ex(1010u, "A:\\DCIM\\100NCZ_8\\DSC_0009.NEF", 29u, UINT64_C(3270000));
    z8_diag_on_photo_file_open_ex(1009u, "A:\\DCIM\\100NCZ_8\\DSC_0008.JPG", 29u, UINT64_C(3290000)); /* out-of-order! */
    z8_diag_on_photo_file_open_ex(1011u, "A:\\DCIM\\100NCZ_8\\DSC_0010.NEF", 29u, UINT64_C(3320000));
    z8_diag_on_photo_file_open_ex(1010u, "B:\\DCIM\\100NCZ_8\\DSC_0009.NEF", 29u, UINT64_C(3340000));
    z8_diag_on_photo_file_open_ex(1010u, "A:\\DCIM\\100NCZ_8\\DSC_0009.JPG", 29u, UINT64_C(3350000));
    z8_diag_on_photo_file_open_ex(1011u, "A:\\DCIM\\100NCZ_8\\DSC_0010.JPG", 29u, UINT64_C(3360000));

    assert(e->anchor.e1_unpaired_opens == 0u);
    assert(e->anchor.mrk_shots_total == 10u);

    /* Verify quiet-window gate blocks flush while S1/S2 held, HDA1 busy, or <1500 ms */
    e->keymgr_w0 = UINT32_C(0x80000000); /* S1 held */
    assert(z8_diag_photo_flush_now('A', UINT64_C(5000000)) == 0u);
    e->keymgr_w0 = UINT32_C(0x40000000); /* S2 held */
    assert(z8_diag_photo_flush_now('A', UINT64_C(5000000)) == 0u);
    e->keymgr_w0 = 0u;
    *(uint32_t *)(void *)(e->hda1 + 0x28u) = 2u; /* HDA1 queue_depth == 2 */
    assert(z8_diag_photo_flush_now('A', UINT64_C(5000000)) == 0u);
    *(uint32_t *)(void *)(e->hda1 + 0x28u) = 0u;
    assert(z8_diag_photo_flush_now('A', UINT64_C(3500000)) == 0u); /* only 140 ms since last open */
    assert(z8_diag_photo_flush_now('A', UINT64_C(4360000)) == 0u); /* 1000 ms < 1500 ms SD-stall quiet window */

    /* Quiet window satisfied at t=5.0 s -> flush all 10 shots (max 2/tick -> 5 ticks) */
    uint32_t fl_tot = 0u;
    for (uint32_t k = 0u; k < 5u; ++k) {
        uint32_t fl = z8_diag_photo_flush_now('A', UINT64_C(5000000) + (uint64_t)k * 50000ULL);
        assert(fl == 2u);
        fl_tot += fl;
    }
    assert(fl_tot == 10u);
    assert(e->anchor.mrk_flushed_total == 10u);

    /* Validate SHOT_IDX.CSV exact 40-column header & every row */
    VfsFile *csv = vfs_find(e, "A:\\FWEXT\\DIAG\\SHOT_IDX.CSV");
    assert(csv != NULL && csv->size > 200u);
    char *txt = malloc(csv->size + 1u);
    memcpy(txt, csv->data, csv->size);
    txt[csv->size] = '\0';

    const char *exp_hdr =
        "boot_seq,shot_seq,uptime_ms,dcf_stem,files,cards,file_id,open_dt_ms,frame_id,"
        "af_area,focus_mode,subj_mode,in_focus,target_src,final_gid,final_part,"
        "l4_cx,l4_cy,l4_w,l4_h,l4_mut,pdaf_near,pdaf_far,pdaf_gap,vip_id,vip_score,"
        "bird_fsm,c2_zoom_x100,c2_conf,c64_slot,film_style,hdf,grain,lut_on,raw_apply,"
        "livephoto,bin_slot,bin_off,trk_frames,status";
    char *nl = strchr(txt, '\n');
    assert(nl != NULL);
    *nl = '\0';
    assert(strcmp(txt, exp_hdr) == 0);
    assert(count_csv_cols(txt) == 40u);

    const char *exp_rows[10] = {
        ",DSC_0001,NEF,A,1001,",
        ",DSC_0002,JPG,A,1002,",
        ",DSC_0003,HIF,A,1003,",
        ",DSC_0004,NEF+JPG,A,1004,",
        ",DSC_0005,JPG+MP02,A,1005,",
        ",DSC_0006,NEF,A+B,1006,",
        ",DSC_0007,NEF+JPG,A+B,1007,",
        ",DSC_0008,NEF+JPG,A,1009,",
        ",DSC_0009,NEF+JPG,A+B,1010,",
        ",DSC_0010,NEF+JPG,A,1011,"
    };
    char *cur = nl + 1;
    for (uint32_t i = 0u; i < 10u; ++i) {
        char *eol = strchr(cur, '\n');
        assert(eol != NULL);
        *eol = '\0';
        assert(count_csv_cols(cur) == 40u);
        assert(strstr(cur, exp_rows[i]) != NULL);
        assert(strstr(cur, ",OK") != NULL);
        cur = eol + 1;
    }
    free(txt);

    /* Validate SHOTS_00.BIN file header + all 10 chunks + IEEE CRC32 + burst dedup! */
    VfsFile *s0 = vfs_find(e, "A:\\FWEXT\\DIAG\\SHOTS_00.BIN");
    assert(s0 != NULL && s0->size > sizeof(Z8DiagShotsFileHdr));
    Z8DiagShotsFileHdr fh;
    memcpy(&fh, s0->data, sizeof(fh));
    assert(fh.magic == Z8_DIAG_SHOTS_FILE_MAGIC && fh.version == 1u && fh.file_slot == 0u && fh.file_gen == 1u);

    uint32_t off = (uint32_t)sizeof(fh);
    uint32_t chunks = 0u, tot_frames = 0u;
    while (off < s0->size) {
        Z8DiagShotChunkHdr ch;
        assert(off + sizeof(ch) <= s0->size);
        memcpy(&ch, s0->data + off, sizeof(ch));
        assert(ch.magic == Z8_DIAG_SHOTS_CHUNK_MAGIC && ch.version == 1u);
        uint32_t flen = (uint32_t)ch.frame_count * (uint32_t)sizeof(Z8DiagTrkFrame);
        assert(off + sizeof(ch) + flen <= s0->size);
        uint32_t crc = UINT32_C(0xFFFFFFFF);
        crc = ref_crc32_upd(crc, s0->data + off + 0x08u, 52u);
        if (flen) crc = ref_crc32_upd(crc, s0->data + off + sizeof(ch), flen);
        assert((~crc) == ch.payload_crc32);
        tot_frames += ch.frame_count;
        off += (uint32_t)sizeof(ch) + flen;
        chunks++;
    }
    assert(off == s0->size && chunks == 10u);
    assert(tot_frames <= 60u && tot_frames >= 50u); /* Burst deduplication proven! */

    /* Also verify ERR_0.BIN includes valid 64 B PHRP TLV! */
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, 6u, 0x0Bu, NULL, 0u);
    z8_diag_worker_tick('A', UINT64_C(5200000));
    VfsFile *err0 = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN");
    assert(err0 != NULL);
    Z8DiagErrHeader eh;
    memcpy(&eh, err0->data, sizeof(eh));
    assert(strcmp(eh.fw_ver, Z8_DIAG_FW_VER_STR) == 0);
    assert(ref_crc32(err0->data + 16u, err0->size - 16u) == eh.payload_crc32);
    int found_phrp = 0;
    uint32_t toff = eh.tlv_offset;
    for (uint32_t i = 0u; i < eh.tlv_count; ++i) {
        Z8DiagTlvHdr th;
        memcpy(&th, err0->data + toff, sizeof(th));
        toff += (uint32_t)sizeof(th);
        if (th.tag == Z8_DIAG_TLV_PHRP) {
            assert(th.len == sizeof(Z8DiagTlvPhrp));
            Z8DiagTlvPhrp phrp;
            memcpy(&phrp, err0->data + toff, sizeof(phrp));
            assert(phrp.photo_replay_enabled == 1u && phrp.photo_heap_ready == 1u && phrp.photo_heap_oom == 0u);
            assert(phrp.mrk_shots_total == 10u && phrp.mrk_flushed_total == 10u && phrp.e1_unpaired_opens == 0u);
            found_phrp = 1;
        }
        toff += th.len;
    }
    assert(found_phrp == 1);

    p2_free(e);
    free(e);
    printf("[PASS] test_multiformat_dualcard_and_burst_pairing (10 shots, 0 mismatches, dedup=%u/60 frames)\n", tot_frames);
}

/* ============================================================================
 * Test 5: 4 x 1 MiB Rotation + Self-Contained Dedup Reset + MARK_LOST/TRACE_LOST
 * ============================================================================ */
static void test_rotation_and_overflow_loss(void) {
    P2Env *e = calloc(1, sizeof(P2Env));
    assert(e != NULL);
    p2_init(e);
    e->c64_photo_val = 5u;
    z8_diag_on_boot_card_ready('A', e->now_us);

    /* Force rapid rotation across SHOTS_00..03 -> SHOTS_00 (file_gen >= 5) by shooting
     * spaced shots that each carry ~60 frames (~5,824 B) + fast-forwarding offset near 1 MiB */
    uint32_t fid = 1000u;
    uint64_t ts = UINT64_C(5000000);
    for (uint32_t rot = 0u; rot < 5u; ++rot) {
        /* Push 20 frames around shot time */
        for (uint32_t k = 0u; k < 20u; ++k) {
            ts += 33333ULL;
            push_aft1(e, fid++, ts, 192, 128, 5, 14, 0u, 1u, 1u);
        }
        z8_diag_photo_merge_now(ts);
        e->now_us = ts;
        z8_diag_on_photo_resize(3u, 0u, NULL, 0, 0);
        char pbuf[48];
        snprintf(pbuf, sizeof(pbuf), "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", rot + 1u);
        z8_diag_on_photo_file_open_ex(2000u + rot, pbuf, (uint32_t)strlen(pbuf), ts + 10000ULL);
        /* Fast-forward shots_file_off near 1 MiB after first shot so each shot triggers rotation! */
        if (rot > 0u) e->anchor.shots_file_off = Z8_DIAG_SHOTS_FILE_MAX_BYTES - 128u;
        assert(z8_diag_photo_flush_now('A', ts + 1600000ULL) == 1u);
        ts += 2000000ULL;
        assert(e->anchor.shots_active_slot == (rot & 3u));
        assert(e->anchor.shots_file_gen == rot + 1u);

        /* Verify the newly rotated file starts with valid ZSHF header & self-contained chunk! */
        char spath[40];
        snprintf(spath, sizeof(spath), "A:\\FWEXT\\DIAG\\SHOTS_0%u.BIN", rot & 3u);
        VfsFile *sf = vfs_find(e, spath);
        assert(sf != NULL && sf->size > sizeof(Z8DiagShotsFileHdr) + sizeof(Z8DiagShotChunkHdr));
        Z8DiagShotsFileHdr fh;
        memcpy(&fh, sf->data, sizeof(fh));
        assert(fh.magic == Z8_DIAG_SHOTS_FILE_MAGIC && fh.file_slot == (rot & 3u) && fh.file_gen == rot + 1u);
        Z8DiagShotChunkHdr ch;
        memcpy(&ch, sf->data + sizeof(fh), sizeof(ch));
        assert(ch.magic == Z8_DIAG_SHOTS_CHUNK_MAGIC && ch.frame_count >= 10u); /* Dedup reset worked! */
        uint32_t flen = (uint32_t)ch.frame_count * (uint32_t)sizeof(Z8DiagTrkFrame);
        uint32_t crc = ref_crc32_upd(UINT32_C(0xFFFFFFFF), sf->data + sizeof(fh) + 0x08u, 52u);
        crc = ref_crc32_upd(crc, sf->data + sizeof(fh) + sizeof(ch), flen);
        assert((~crc) == ch.payload_crc32);
    }

    /* Overflow >512 MRK shots + >1024 TRK frames before quiet window -> MARK_LOST & TRACE_LOST */
    for (uint32_t i = 0u; i < 520u; ++i) {
        ts += 50000ULL;
        e->now_us = ts;
        z8_diag_on_photo_resize(3u, 0u, NULL, 0, 0);
        char pbuf[48];
        snprintf(pbuf, sizeof(pbuf), "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", 3000u + i);
        z8_diag_on_photo_file_open_ex(3000u + i, pbuf, (uint32_t)strlen(pbuf), ts + 5000ULL);
    }
    assert(e->anchor.mrk_lost_total == 8u);
    /* Advance TRK ring past 1,100 frames so earliest surviving MRK's -1.5 s window is gone */
    for (uint32_t k = 0u; k < 1100u; ++k) {
        ts += 33333ULL;
        push_aft1(e, fid++, ts, 192, 128, 5, 14, 0u, 1u, 1u);
        if ((k & 31u) == 31u) z8_diag_photo_merge_now(ts);
    }
    z8_diag_photo_merge_now(ts);
    assert(z8_diag_photo_flush_now('A', ts + 2000000ULL) >= 1u);
    assert(e->anchor.trk_lost_total >= 1u);

    VfsFile *csv = vfs_find(e, "A:\\FWEXT\\DIAG\\SHOT_IDX.CSV");
    assert(csv != NULL);
    char *txt = malloc(csv->size + 1u);
    memcpy(txt, csv->data, csv->size);
    txt[csv->size] = '\0';
    assert(strstr(txt, "TRACE_LOST") != NULL);
    free(txt);

    p2_free(e);
    free(e);
    printf("[PASS] test_rotation_and_overflow_loss (4x1MiB wrap gen=5, MARK_LOST & TRACE_LOST verified)\n");
}

/* ============================================================================
 * Test 6: Concurrent Multi-Thread TSan Stress (30 Hz Writers + CPU2 Merger)
 * ============================================================================ */
typedef struct {
    P2Env *e;
    int    stop;
} ConcArg;

static void *th_b1_writer(void *arg) {
    ConcArg *a = (ConcArg *)arg;
    for (uint32_t i = 1u; i <= 300u; ++i) {
        uint64_t ts = UINT64_C(2000000) + (uint64_t)i * 33333ULL;
        __atomic_store_n(&a->e->now_us, ts, __ATOMIC_RELEASE);
        push_afx_b1(a->e, i, (int8_t)(i & 7u), 20000, 4u, 1u, 512u, 890u);
        push_aft1(a->e, i, ts, (int16_t)(100 + (i & 63u)), 128, 6, 15, Z8_AFT1_FFLAG_PART_TIGHTENED, 1u, 1u);
    }
    return NULL;
}

static void *th_l2_writer(void *arg) {
    ConcArg *a = (ConcArg *)arg;
    for (uint32_t i = 1u; i <= 300u; ++i) {
        push_l2t1(a->e, i, i * 33333u, (int16_t)(100 + (i & 63u)), (int16_t)(99 + (i & 63u)), 0u);
    }
    return NULL;
}

static void *th_l4_writer(void *arg) {
    ConcArg *a = (ConcArg *)arg;
    for (uint32_t i = 1u; i <= 300u; ++i) {
        push_afx_l4(a->e, i, 4100, 2700, 320, 320, 1u, 0x0Bu);
    }
    return NULL;
}

static void *th_shutter_writer(void *arg) {
    ConcArg *a = (ConcArg *)arg;
    for (uint32_t s = 1u; s <= 40u; ++s) {
        z8_diag_on_photo_press();
        z8_diag_on_photo_resize(0u, 0u, NULL, 1, 0);
        uint64_t ts = __atomic_load_n(&a->e->now_us, __ATOMIC_ACQUIRE);
        char pbuf[48];
        snprintf(pbuf, sizeof(pbuf), "A:\\DCIM\\100NCZ_8\\DSC_%04u.NEF", 5000u + s);
        z8_diag_on_photo_file_open_ex(5000u + s, pbuf, (uint32_t)strlen(pbuf), ts + 5000ULL);
        snprintf(pbuf, sizeof(pbuf), "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", 5000u + s);
        z8_diag_on_photo_file_open_ex(5000u + s, pbuf, (uint32_t)strlen(pbuf), ts + 10000ULL);
    }
    return NULL;
}

static void test_concurrent_tsan_stress(void) {
    P2Env *e = calloc(1, sizeof(P2Env));
    assert(e != NULL);
    p2_init(e);
    e->c64_photo_val = 5u;
    z8_diag_on_boot_card_ready('A', e->now_us);

    ConcArg arg = { .e = e, .stop = 0 };
    pthread_t t_b1, t_l2, t_l4, t_sh;
    assert(pthread_create(&t_b1, NULL, th_b1_writer, &arg) == 0);
    assert(pthread_create(&t_l2, NULL, th_l2_writer, &arg) == 0);
    assert(pthread_create(&t_l4, NULL, th_l4_writer, &arg) == 0);
    assert(pthread_create(&t_sh, NULL, th_shutter_writer, &arg) == 0);

    for (uint32_t tick = 0u; tick < 80u; ++tick) {
        uint64_t ts = __atomic_load_n(&e->now_us, __ATOMIC_ACQUIRE);
        z8_diag_worker_tick('A', ts + 250000ULL * (uint64_t)tick);
    }

    pthread_join(t_b1, NULL);
    pthread_join(t_l2, NULL);
    pthread_join(t_l4, NULL);
    pthread_join(t_sh, NULL);

    /* Final drain in quiet window (max 2 shots/tick -> 20+ ticks for 40 shots) */
    uint64_t end_ts = UINT64_C(20000000);
    __atomic_store_n(&e->now_us, end_ts, __ATOMIC_RELEASE);
    for (uint32_t k = 0u; k < 25u; ++k) z8_diag_worker_tick('A', end_ts + (uint64_t)k * 250000ULL);

    assert(e->anchor.trk_merged_total >= 1u);
    assert(e->anchor.mrk_shots_total == 40u);
    assert(e->anchor.mrk_flushed_total == 40u);
    assert(e->anchor.e1_unpaired_opens == 0u);
    p2_free(e);
    free(e);
    printf("[PASS] test_concurrent_tsan_stress (4 writers + CPU2 merger/flusher, 0 data races)\n");
}

/* ============================================================================
 * Test 7: Real-Silicon 04.71.d4 Regressions (BUG-D3-1 Slot-B bit-29 + BUG-D3-2 fs_active==0)
 * ============================================================================ */
static void test_d4_silicon_regressions(void) {
    P2Env *e = calloc(1, sizeof(P2Env));
    assert(e != NULL);
    p2_init(e);
    e->c64_photo_val = 5u;
    z8_diag_on_boot_card_ready('A', e->now_us);

    /* Push 10 AF frames so each shot has an anchor frame */
    for (uint32_t i = 1u; i <= 10u; ++i) {
        uint64_t ts = UINT64_C(2000000) + (uint64_t)i * 33333ULL;
        push_aft1(e, i, ts, 192, 128, -1, -1, 0u, 1u, 1u);
    }
    z8_diag_photo_merge_now(UINT64_C(2400000));

    /* Poisoned "uninitialized" stack Z8FilmSimConfig passed while fs_active == 0 (BUG-D3-2) */
    Z8FilmSimConfig junk_cfg;
    memset(&junk_cfg, 0x5Au, sizeof(junk_cfg));
    junk_cfg.film_style = 7u;
    junk_cfg.hdf_level = 9u;
    junk_cfg.hdf_style = 3u;
    junk_cfg.zf_intensity = 31u;
    junk_cfg.zf_size = 2u;
    junk_cfg.raw_apply = 1u;
    junk_cfg.xm6_mode = 1u;

    /* Case 1: Dual-Card Backup (A: 0x03708040 JPG, B: 0x23708040 JPG; diff = 0x20000000) + junk_cfg w/ fs_active=0 */
    e->now_us = UINT64_C(2500000);
    z8_diag_on_photo_press();
    z8_diag_on_photo_resize(0u, 0u, &junk_cfg, 0, 0);
    z8_diag_on_photo_file_open_ex(UINT32_C(0x03708040), "A:\\DCIM\\100NCZ_8\\DSC_1022.JPG", 29u, UINT64_C(2510000));
    z8_diag_on_photo_file_open_ex(UINT32_C(0x23708040), "B:\\DCIM\\100NCZ_8\\DSC_1022.JPG", 29u, UINT64_C(2525000));

    /* Case 2: Dual-Card RAW+JPEG Split (A: 0x03708082 NEF, B: 0x23708080 JPG; diff = 0x1FFFFFFE) */
    e->now_us = UINT64_C(2700000);
    z8_diag_on_photo_press();
    z8_diag_on_photo_resize(1u, 0u, &junk_cfg, 0, 0);
    z8_diag_on_photo_file_open_ex(UINT32_C(0x03708082), "A:\\DCIM\\100NCZ_8\\DSC_1024.NEF", 29u, UINT64_C(2710000));
    z8_diag_on_photo_file_open_ex(UINT32_C(0x23708080), "B:\\DCIM\\100NCZ_8\\DSC_1024.JPG", 29u, UINT64_C(2725000));

    /* Case 3: Reverse open order (Card B 0x237080A0 JPG opens BEFORE Card A 0x037080A2 NEF!) */
    e->now_us = UINT64_C(2900000);
    z8_diag_on_photo_press();
    z8_diag_on_photo_resize(1u, 0u, &junk_cfg, 0, 0);
    z8_diag_on_photo_file_open_ex(UINT32_C(0x237080A0), "B:\\DCIM\\100NCZ_8\\DSC_1025.JPG", 29u, UINT64_C(2910000));
    z8_diag_on_photo_file_open_ex(UINT32_C(0x037080A2), "A:\\DCIM\\100NCZ_8\\DSC_1025.NEF", 29u, UINT64_C(2925000));

    assert(e->anchor.mrk_shots_total == 3u);
    assert(e->anchor.e1_unpaired_opens == 0u);
    assert(e->anchor.e1_paired_files == 6u);

    uint32_t fl1 = z8_diag_photo_flush_now('A', UINT64_C(4500000));
    uint32_t fl2 = z8_diag_photo_flush_now('A', UINT64_C(4550000));
    assert(fl1 == 2u && fl2 == 1u);
    assert(e->anchor.mrk_flushed_total == 3u);

    VfsFile *csv = vfs_find(e, "A:\\FWEXT\\DIAG\\SHOT_IDX.CSV");
    assert(csv != NULL);
    char *txt = malloc(csv->size + 1u);
    memcpy(txt, csv->data, csv->size);
    txt[csv->size] = '\0';
    char *cur = strchr(txt, '\n');
    assert(cur != NULL);
    cur++;

    const char *exp[3] = {
        ",DSC_1022,JPG,A+B,57704512,",     /* 0x03708040 */
        ",DSC_1024,NEF+JPG,A+B,57704578,", /* 0x03708082 */
        ",DSC_1025,NEF+JPG,A+B,594575520," /* 0x237080A0 */
    };
    for (uint32_t i = 0u; i < 3u; ++i) {
        char *eol = strchr(cur, '\n');
        assert(eol != NULL);
        *eol = '\0';
        assert(count_csv_cols(cur) == 40u);
        assert(strstr(cur, exp[i]) != NULL);
        /* Verify BUG-D3-2: cols 30..36 (c64_slot=5, film_style=0, hdf=0, grain=0, lut_on=0, raw_apply=0, livephoto=0) */
        assert(strstr(cur, ",5,0,0,0,0,0,0,") != NULL);
        assert(strstr(cur, ",OK") != NULL);
        cur = eol + 1;
    }
    free(txt);
    p2_free(e);
    free(e);
    printf("[PASS] test_d4_silicon_regressions (BUG-D3-1 Slot-B bit-29 + reverse split + BUG-D3-2 fs_active==0 zeroing)\n");
}

/* ============================================================================
 * Test 8: 20 fps Dual-Card NEF Burst DCF Quiesce & 60s Warn Auto-Flush Gate
 * ============================================================================ */
static void test_burst_dcf_quiesce_and_warn_gate(void) {
    P2Env *e = calloc(1, sizeof(P2Env));
    assert(e != NULL);
    p2_init(e);
    e->c64_photo_val = 5u;
    z8_diag_on_boot_card_ready('A', e->now_us);

    for (uint32_t i = 1u; i <= 10u; ++i) {
        uint64_t ts = UINT64_C(2000000) + (uint64_t)i * 33333ULL;
        push_aft1(e, i, ts, 192, 128, -1, -1, 0u, 1u, 1u);
    }
    z8_diag_photo_merge_now(UINT64_C(2400000));

    /* Simulate 3 dual-card NEF shots opening at t=2.50..2.60 s */
    for (uint32_t s = 0u; s < 3u; ++s) {
        uint64_t t0 = UINT64_C(2500000) + (uint64_t)s * 50000ULL;
        e->now_us = t0;
        z8_diag_on_photo_press();
        z8_diag_on_photo_resize(0u, 0u, NULL, 0, 0);
        char pA[48], pB[48];
        snprintf(pA, sizeof(pA), "A:\\DCIM\\100NCZ_8\\CR7_%04u.NEF", 5200u + s);
        snprintf(pB, sizeof(pB), "B:\\DCIM\\100NCZ_8\\CR7_%04u.NEF", 5200u + s);
        z8_diag_on_photo_file_open_ex(0x03708100u + s * 2u, pA, (uint32_t)strlen(pA), t0 + 5000ULL);
        z8_diag_on_photo_file_open_ex(0x23708100u + s * 2u, pB, (uint32_t)strlen(pB), t0 + 10000ULL);
    }

    /* Trigger a WARN so warn_dirty=1 at t=2.61 s (would auto-flush at t>=62.61 s) */
    e->now_us = UINT64_C(2610000);
    z8_diag_warn(Z8_DIAG_EV_WARN, 1u, 0x22u, 0u, 0u);
    assert(e->anchor.warn_dirty == 1u);

    /* 1) Mid-burst 800 ms SD-card stall gap (real DIAG_(3) showed 536-767 ms gaps) -> MUST stay blocked */
    assert(z8_diag_photo_flush_now('A', UINT64_C(3410000)) == 0u);

    /* 2) Finalize/close activity at t=3.80 s resets the 1500 ms quiet timer -> blocked at t=4.90 s */
    e->now_us = UINT64_C(3800000);
    z8_diag_on_photo_dcf_activity();
    assert(z8_diag_photo_flush_now('A', UINT64_C(4900000)) == 0u);

    /* 3) Standby quiesce flag blocks flush even past 1500 ms */
    e->stby_words[0] = 1u;
    assert(z8_diag_photo_flush_now('A', UINT64_C(6000000)) == 0u);
    e->stby_words[0] = 0u;

    /* 4) Active DCF burst descriptor open at t=70 s (>60 s after warn) MUST block BOTH PHRP and warn_dirty ERR_0.BIN! */
    e->dcf_burst_active_val = 1;
    e->now_us = UINT64_C(70000000);
    z8_diag_worker_tick('A', UINT64_C(70000000));
    assert(e->anchor.warn_dirty == 1u);
    assert(e->anchor.mrk_flushed_total == 0u);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN") == NULL);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\SHOTS_00.BIN") == NULL);

    /* 5) Burst finishes & card settles -> warn_dirty flushes ERR_0.BIN and PHRP drains <=2 shots/tick */
    e->dcf_burst_active_val = 0;
    z8_diag_worker_tick('A', UINT64_C(70500000));
    assert(e->anchor.warn_dirty == 0u);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN") != NULL);
    assert(e->anchor.mrk_flushed_total == 2u); /* capped at 2 shots/tick */
    z8_diag_worker_tick('A', UINT64_C(70750000));
    assert(e->anchor.mrk_flushed_total == 3u);

    p2_free(e);
    free(e);
    printf("[PASS] test_burst_dcf_quiesce_and_warn_gate (1500ms quiet + DCF activity + standby + 60s warn gate + 2/tick)\n");
}

int main(void) {
    test_heap_toggle_and_snap_coexistence();
    test_95min_wrap_and_saturation();
    test_missing_sources_and_gaps();
    test_multiformat_dualcard_and_burst_pairing();
    test_rotation_and_overflow_loss();
    test_concurrent_tsan_stress();
    test_d4_silicon_regressions();
    test_burst_dcf_quiesce_and_warn_gate();
    printf("ALL 04.71.d4 PHASE 2 PHOTO-AF REPLAY HOST TESTS PASSED!\n");
    return 0;
}
