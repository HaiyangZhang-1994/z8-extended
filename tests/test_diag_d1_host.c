/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan / UBSan / TSan Test Suite for Nikon Z8 Diagnostic Firmware 04.71.d1 (Phase 1)
 *
 * Covers Phase 1 Fault Black-Box host invariants:
 *   1. Compile-time ABI offset checks against real firmware headers
 *   2. Early ZDG1 24-slot capture -> heap drain, OOM disable, SAFE.FLAG dormancy
 *   3. All 4 rows of §4.3 session table + corrupt SESS CRC fallback
 *   4. 5-second error deduplication (incl. t=0 edge) + ENR_ORIGIN vs ENR_FAIL
 *   5. ERR_0..7.BIN rotation (strict remove-before-rename FAT check), boot .TMP
 *      recovery/deletion, IO_ERR on write-protect, short-codes & 5s NOT_SAVED token
 *   6. Strict privacy whitelist (Z8AiUiState / Z8FaceGallery / ZFV1 canaries) &
 *      DCF path scrub to basename stem only ("DSC_9815")
 *   7. §5.4 post-save recovery (c2!=2 first, H7 latch clear, H6 unsafe skip,
 *      breaker/reason6 skip, subcode 5..10 requeue, NO_HEAL.REQ disable),
 *      1 Hz module delta poll, 5 s STALL detection, and 60 s warning idle flush
 *   8. 4-thread concurrent lock-free ring stress test + busy-slot drop counting
 */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z8_diag_d1.h"
#include "z8_nf_shared.h"
#include "z8_p0_dcf_cap.h"
#include "z8_pbface.h"
#include "z8_ai_ui_abi.h"
#include "v71r7_lut_abi.h"
#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_allinone_probe.h"
#include "z8_p0_ux_bridge.h"
#include "z8_faceprio_abi.h"
#include "z8_hdf_async.h"
#include "sq_engine.h"

/* ============================================================================
 * 1. Compile-Time ABI Offset Verification Against Real Firmware Headers
 * ============================================================================ */
_Static_assert(offsetof(Z8AiHubState, loader_state)           == 0x008u, "AIH1 loader_state");
_Static_assert(offsetof(Z8AiHubState, total_chunks_read)      == 0x054u, "AIH1 total_chunks_read");
_Static_assert(offsetof(Z8AiHubState, quiesce_busy_waits)     == 0x060u, "AIH1 quiesce_busy_waits");
_Static_assert(offsetof(Z8AiHubState, commit_total)           == 0x064u, "AIH1 commit_total");
_Static_assert(offsetof(Z8AiHubState, rollback_total)         == 0x068u, "AIH1 rollback_total");
_Static_assert(offsetof(Z8AiHubState, safe_rollback_latched)  == 0x078u, "AIH1 safe_rollback_latched");
_Static_assert(offsetof(Z8AiHubState, router_last_reason)     == 0x084u, "AIH1 router_last_reason");
_Static_assert(offsetof(Z8AiHubState, router_breaker_tripped) == 0x0A4u, "AIH1 router_breaker_tripped");
_Static_assert(offsetof(Z8AiHubState, snap_reserved[3])       == 0x124u, "AIH1 queue_mask");
_Static_assert(offsetof(Z8AiHubState, snap_reserved[4])       == 0x128u, "AIH1 queue_drive");
_Static_assert(offsetof(Z8AiHubState, slots)                  == 0x140u, "AIH1 slots");
_Static_assert(sizeof(Z8AiSlotDesc)                           == 0x060u, "AIH1 slot stride");
_Static_assert(offsetof(Z8AiSlotDesc, state)                  == 0x004u, "AIH1 slot.state");
_Static_assert(offsetof(Z8AiSlotDesc, last_err)               == 0x00Cu, "AIH1 slot.last_err");
_Static_assert(offsetof(Z8AiSlotDesc, payload_bytes)          == 0x02Cu, "AIH1 slot.payload_bytes");
_Static_assert(offsetof(Z8AiSlotDesc, computed_crc32)         == 0x03Cu, "AIH1 slot.computed_crc32");
_Static_assert(offsetof(Z8AiSlotDesc, rollback_pending)       == 0x054u, "AIH1 slot.rollback_pending");

_Static_assert(offsetof(Z8AiExtSlotsState, slots)             == 0x020u, "AIE1 slots");
_Static_assert(sizeof(Z8AiExtSlotDesc)                        == 0x038u, "AIE1 slot stride");
_Static_assert(offsetof(Z8AiExtSlotDesc, state)               == 0x008u, "AIE1 slot.state");
_Static_assert(offsetof(Z8AiExtSlotDesc, payload_bytes)       == 0x020u, "AIE1 slot.payload_bytes");
_Static_assert(offsetof(Z8AiExtSlotDesc, computed_crc32)      == 0x02Cu, "AIE1 slot.computed_crc32");
_Static_assert(offsetof(Z8AiExtSlotDesc, rollback_pending)    == 0x036u, "AIE1 slot.rollback_pending");
_Static_assert(offsetof(Z8AiExtSlotDesc, last_err)            == 0x037u, "AIE1 slot.last_err");

_Static_assert(offsetof(Z8AiResGuardState, c2_quarantine_active) == 0x08u, "RG45 c2_quarantine");
_Static_assert(offsetof(Z8AiResGuardState, quarantine_trips)     == 0xDCu, "RG45 quarantine_trips");
_Static_assert(offsetof(Z8AiResGuardState, m1_inflight_seq)      == 0xF4u, "RG45 m1_inflight_seq");
_Static_assert(offsetof(Z8AiResGuardState, c2_active_slot35_seq) == 0xFCu, "RG45 c2_active_slot35_seq");

_Static_assert(offsetof(Z8HdfAsyncTelem, queue_depth)            == 0x28u, "HDA1 queue_depth");
_Static_assert(offsetof(Z8HdfAsyncTelem, completed_total)        == 0x3Cu, "HDA1 completed_total");
_Static_assert(offsetof(Z8HdfAsyncTelem, backpressure_drops)     == 0x44u, "HDA1 bp_drops");
_Static_assert(offsetof(Z8HdfAsyncTelem, commit_errors)          == 0x4Cu, "HDA1 commit_errors");
_Static_assert(offsetof(Z8HdfAsyncTelem, xm6_hung_quarantines)   == 0x68u, "HDA1 xm6_quar");
_Static_assert(offsetof(Z8HdfAsyncTelem, last_error)             == 0x80u, "HDA1 last_error");
_Static_assert(offsetof(Z8HdfAsyncTelem, deferred_completed)     == 0xE8u, "HDA1 deferred_completed");

_Static_assert(offsetof(Z8FaceP0UxMbox, c0.magic)               == 0x00u, "P0UX magic");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1.reserved[0])         == 0x70u, "P0UX c1.res0");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1.reserved[1])         == 0x74u, "P0UX c1.res1");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1.reserved[2])         == 0x78u, "P0UX c1.res2");
_Static_assert(offsetof(Z8FaceP0UxMbox, c1.reserved[3])         == 0x7Cu, "P0UX c1.res3");
_Static_assert(offsetof(Z8FaceP0UxMbox, c2.pb_face_count)       == 0x88u, "P0UX pb_face_count");
_Static_assert(offsetof(Z8P0DcfCapMbox, dcf.path)               == 0x70u, "P0DC dcf.path");
_Static_assert(offsetof(Z8P0DcfCapMbox, c2.npu_latch_meta)      == 0xDCu, "P0DC npu_latch_meta");

_Static_assert(offsetof(Z8AiUiState, fp_blue_box_on)            == 0x08u, "ZAU1 fp_blue_box_on");
_Static_assert(offsetof(Z8AiUiState, af_master_on)              == 0x40u, "ZAU1 af_master_on");
_Static_assert(offsetof(Z8AiUiState, af_preset)                 == 0x44u, "ZAU1 af_preset");
_Static_assert(offsetof(Z8AiUiState, enroll_state)              == 0x80u, "ZAU1 enroll_state");
_Static_assert(offsetof(Z8AiUiState, enroll_reserved[0])        == 0xE8u, "ZAU1 auto_learn");
_Static_assert(offsetof(Z8AiUiState, enroll_trigger_mode)       == 0xFCu, "ZAU1 trigger_mode");
_Static_assert(offsetof(Z8AiUiState, person_count)              == 0x104u,"ZAU1 person_count");
_Static_assert(offsetof(Z8AiUiState, active_models_mask)        == 0x108u,"ZAU1 active_models_mask");
_Static_assert(offsetof(Z8AiUiState, persons)                   == 0x120u,"ZAU1 persons start");

_Static_assert(offsetof(z8_faceprio_state_t, mode)                        == 0x08u, "ZFP1 mode");
_Static_assert(offsetof(z8_faceprio_state_t, confirm_frames)              == 0x10u, "ZFP1 confirm");
_Static_assert(offsetof(z8_faceprio_state_t, hold_frames)                 == 0x14u, "ZFP1 hold");
_Static_assert(offsetof(z8_faceprio_state_t, sim_thresh_q15)              == 0x30u, "ZFP1 sim_thresh");
_Static_assert(offsetof(z8_faceprio_state_t, margin_q15)                  == 0x34u, "ZFP1 margin");
_Static_assert(offsetof(z8_faceprio_state_t, reid_out.worker_runs)        == 0xB8u, "ZFP1 worker_runs");
_Static_assert(offsetof(z8_faceprio_state_t, reserved[Z8_FP_RES_TICK_COUNT]) == 0xE8u, "ZFP1 tick_count");

_Static_assert(offsetof(Z8SqRuntimeState, mode)                 == 0x04u, "ZSQ1 mode");
_Static_assert(offsetof(Z8SqRuntimeState, isp_dropped)          == 0x34u, "ZSQ1 isp_dropped");
_Static_assert(offsetof(Z8SqRuntimeState, rec_orient_blocked)   == 0x88u, "ZSQ1 rec_orient_blocked");

_Static_assert(offsetof(FxZ8FlightRecord, seq)                  == 0x0Cu, "FX seq");
_Static_assert(offsetof(FxZ8FlightRecord, reserved)             == 0x1Cu, "FX reserved");
_Static_assert(sizeof(FxZ8FlightRecord)                         == 32u,   "FX rec size");
_Static_assert(sizeof(FxZ8WatchdogStatus)                       == 32u,   "FX wd size");

/* ============================================================================
 * 2. Virtual FAT Filesystem & Mock Harness
 * ============================================================================ */

#define VFS_MAX_FILES 32
#define VFS_MAX_BYTES 32768
#define VFS_MAX_FDS   16

typedef struct {
    int      used;
    char     path[64];
    uint8_t  data[VFS_MAX_BYTES];
    uint32_t size;
} VfsFile;

typedef struct {
    int      used;
    int      file_idx;
    int      writable;
    uint32_t pos;
} VfsFd;

typedef struct {
    pthread_mutex_t mu;
    VfsFile  files[VFS_MAX_FILES];
    VfsFd    fds[VFS_MAX_FDS];
    int      write_protect;
    int      fail_rename;
    uint32_t fail_write_after; /* 0 = unlimited */
    uint32_t writes_total;
    uint32_t removes_total;
    uint32_t renames_total;
    uint32_t mkdirs_total;

    /* Clock, Heap & Callbacks */
    uint64_t now_us;
    int      fail_heap_alloc;
    uint32_t heap_alloc_calls;
    void    *allocs[16];
    uint32_t alloc_cnt;
    uint32_t requeue_calls;
    char     last_requeue_drv;

    /* Mock DRAM blocks */
    Z8DiagAnchor      anchor;
    Z8NfControlState  nf_ctrl;
    uint32_t          csl1[20];       /* 80 B */
    uint32_t          stby_words[7];  /* 28 B */
    Z8AiHubState      hub;
    Z8AiExtSlotsState ext_slots;
    Z8AiResGuardState rg45;
    uint8_t           ldr_meta[64];
    uint8_t           c2v1[64];
    uint32_t          c2l3[64];       /* 256 B */
    Z8FaceP0UxMbox    p0ux;
    Z8P0DcfCapMbox    p0dc;
    uint8_t           afb1[256];
    uint8_t           bhaf[512];
    Z8HdfAsyncTelem   hda1;
    uint8_t           fpt1[256];
    Z8SqRuntimeState  sq_state;
    z8_faceprio_state_t fp_state;
    Z8AiUiState       ai_ui;
    uint32_t          slot3_telem[8];
    FxZ8FlightRecord  fx_ring[64];
    uint64_t          fx_head;
    uint8_t           fx_hb[256];
    FxZ8WatchdogStatus fx_wd;
    uint8_t           live_rt[20480];
    uint32_t          c2_state;
    uint8_t           c2_fw2;
    uint8_t           c2_fault;
    uint32_t          c2_mb[4];
    uint32_t          photo_vid;
    uint32_t          subj_photo;
    uint32_t          subj_video;
    uint32_t          af_area;

    /* Phase 1.1 mock fields */
    uint32_t          phys_reg_a;
    uint32_t          phys_reg_b;
    Z8FpF2State       fpf2;
    uint32_t          focus_mode;
    uint32_t          pic_review;
    uint32_t          c64_photo_pc;
    uint32_t          c64_video_pc;
    uint8_t           af_in_focus;
    uint32_t          usb_conn;
    uint32_t          standby_kept;
    uint32_t          pb_io_inflight;
    uint32_t          crash_log_calls;
    char              last_crash_reason[32];

    Z8DiagHostOps     ops;
} TestEnv;

static uint32_t host_crc32(const uint8_t *p, uint32_t n) {
    uint32_t c = UINT32_C(0xFFFFFFFF);
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (int b = 0; b < 8; ++b) c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xEDB88320));
    }
    return ~c;
}

static VfsFile *vfs_find(TestEnv *e, const char *path) {
    for (int i = 0; i < VFS_MAX_FILES; ++i) {
        if (e->files[i].used && strcmp(e->files[i].path, path) == 0) return &e->files[i];
    }
    return NULL;
}

static void vfs_put(TestEnv *e, const char *path, const void *data, uint32_t size) {
    pthread_mutex_lock(&e->mu);
    VfsFile *f = vfs_find(e, path);
    if (!f) {
        for (int i = 0; i < VFS_MAX_FILES; ++i) {
            if (!e->files[i].used) { f = &e->files[i]; f->used = 1; strncpy(f->path, path, 63); f->path[63] = '\0'; break; }
        }
    }
    assert(f != NULL && size <= VFS_MAX_BYTES);
    if (size) memcpy(f->data, data, size);
    f->size = size;
    pthread_mutex_unlock(&e->mu);
}

static uint64_t mock_now_us(void *ctx) {
    TestEnv *e = (TestEnv *)ctx;
    return __atomic_load_n(&e->now_us, __ATOMIC_RELAXED);
}

static uint16_t mock_read_core(void *ctx) { (void)ctx; return 1u; }
static char     mock_active_drv(void *ctx) { (void)ctx; return 'A'; }
static uint32_t mock_build_id(void *ctx) { (void)ctx; return UINT32_C(0xD1470001); }

static void *mock_heap_alloc(void *ctx, uint32_t bytes) {
    TestEnv *e = (TestEnv *)ctx;
    e->heap_alloc_calls++;
    if (e->fail_heap_alloc) return NULL;
    void *p = malloc(bytes);
    assert(p != NULL && e->alloc_cnt < 16u);
    e->allocs[e->alloc_cnt++] = p;
    return p;
}

static void mock_dly_ms(void *ctx, uint32_t ms) {
    TestEnv *e = (TestEnv *)ctx;
    __atomic_fetch_add(&e->now_us, (uint64_t)ms * 1000ULL, __ATOMIC_RELAXED);
}

static void mock_requeue(void *ctx, char drv) {
    TestEnv *e = (TestEnv *)ctx;
    e->requeue_calls++;
    e->last_requeue_drv = drv;
}

static uint32_t mock_mkdir(void *ctx, const char *path) {
    TestEnv *e = (TestEnv *)ctx;
    (void)path;
    pthread_mutex_lock(&e->mu);
    e->mkdirs_total++;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static int32_t mock_open(void *ctx, const char *path, uint32_t flags, uint32_t mode) {
    TestEnv *e = (TestEnv *)ctx;
    (void)mode;
    int writable = (flags & 0x301u) != 0u;
    pthread_mutex_lock(&e->mu);
    if (writable && e->write_protect) { pthread_mutex_unlock(&e->mu); return -1; }
    int fidx = -1;
    for (int i = 0; i < VFS_MAX_FILES; ++i) {
        if (e->files[i].used && strcmp(e->files[i].path, path) == 0) { fidx = i; break; }
    }
    if (fidx < 0) {
        if (!writable) { pthread_mutex_unlock(&e->mu); return -1; }
        for (int i = 0; i < VFS_MAX_FILES; ++i) {
            if (!e->files[i].used) {
                fidx = i;
                e->files[i].used = 1;
                strncpy(e->files[i].path, path, 63);
                e->files[i].path[63] = '\0';
                e->files[i].size = 0u;
                break;
            }
        }
        if (fidx < 0) { pthread_mutex_unlock(&e->mu); return -1; }
    } else if (writable) {
        e->files[fidx].size = 0u; /* O_TRUNC */
    }
    int fd = -1;
    for (int i = 0; i < VFS_MAX_FDS; ++i) {
        if (!e->fds[i].used) {
            fd = i;
            e->fds[i].used = 1;
            e->fds[i].file_idx = fidx;
            e->fds[i].writable = writable;
            e->fds[i].pos = 0u;
            break;
        }
    }
    pthread_mutex_unlock(&e->mu);
    return fd;
}

static uint32_t mock_read(void *ctx, int32_t fd, void *buf, uint32_t bytes, uint32_t *got) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    assert(fd >= 0 && fd < VFS_MAX_FDS && e->fds[fd].used);
    VfsFd *d = &e->fds[fd];
    VfsFile *f = &e->files[d->file_idx];
    uint32_t rem = (d->pos < f->size) ? (f->size - d->pos) : 0u;
    uint32_t n = (bytes < rem) ? bytes : rem;
    if (n) memcpy(buf, f->data + d->pos, n);
    d->pos += n;
    *got = n;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static uint32_t mock_write(void *ctx, int32_t fd, const void *buf, uint32_t bytes, uint32_t *done) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    assert(fd >= 0 && fd < VFS_MAX_FDS && e->fds[fd].used && e->fds[fd].writable);
    VfsFd *d = &e->fds[fd];
    VfsFile *f = &e->files[d->file_idx];
    if (e->write_protect || d->pos + bytes > VFS_MAX_BYTES) {
        *done = 0u;
        pthread_mutex_unlock(&e->mu);
        return 0xE010u;
    }
    if (e->fail_write_after && d->pos + bytes > e->fail_write_after) {
        uint32_t allow = (e->fail_write_after > d->pos) ? (e->fail_write_after - d->pos) : 0u;
        if (allow) { memcpy(f->data + d->pos, buf, allow); d->pos += allow; f->size = d->pos; }
        *done = allow;
        pthread_mutex_unlock(&e->mu);
        return 0xE011u;
    }
    memcpy(f->data + d->pos, buf, bytes);
    d->pos += bytes;
    if (d->pos > f->size) f->size = d->pos;
    *done = bytes;
    e->writes_total++;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static uint32_t mock_close(void *ctx, int32_t fd) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    assert(fd >= 0 && fd < VFS_MAX_FDS && e->fds[fd].used);
    e->fds[fd].used = 0;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static uint32_t mock_remove(void *ctx, const char *path) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    VfsFile *f = vfs_find(e, path);
    if (!f) { pthread_mutex_unlock(&e->mu); return 1u; }
    f->used = 0;
    e->removes_total++;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

/* Strict FAT rename: FAILS if target 'to' already exists (proves remove-before-rename!) */
static uint32_t mock_rename(void *ctx, const char *from, const char *to) {
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->mu);
    if (e->fail_rename || e->write_protect) { pthread_mutex_unlock(&e->mu); return 0xE020u; }
    VfsFile *src = vfs_find(e, from);
    VfsFile *dst = vfs_find(e, to);
    if (!src || dst != NULL) { pthread_mutex_unlock(&e->mu); return 0xE021u; }
    strncpy(src->path, to, 63);
    src->path[63] = '\0';
    e->renames_total++;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static int mock_phys_dir_exists(void *ctx, const char *path) {
    TestEnv *e = (TestEnv *)ctx;
    size_t plen = strlen(path);
    pthread_mutex_lock(&e->mu);
    int found = 0;
    for (int i = 0; i < VFS_MAX_FILES; ++i) {
        if (!e->files[i].used) continue;
        if (strcmp(e->files[i].path, path) == 0) { found = 1; break; }
        if (strncmp(e->files[i].path, path, plen) == 0 &&
            (path[plen - 1] == '\\' || e->files[i].path[plen] == '\\')) {
            found = 1; break;
        }
    }
    pthread_mutex_unlock(&e->mu);
    return found;
}

static void mock_ecfg_fill(void *ctx, Z8DiagTlvEcfg *out) {
    (void)ctx;
    out->fs_film_style      = 2u;
    out->fs_hdf_level       = 1u;
    out->fs_raw_apply       = 2u;
    out->lut_master_on      = 1u;
    out->lut_stage_mask     = 7u;
    out->lp_requested       = 1u;
    out->lp_mute            = 1u;
    out->lp_pb_key          = 9u;
    out->lp_storage_target  = 0u;
}

static void mock_flight_crash(void *ctx, const char *reason) {
    TestEnv *e = (TestEnv *)ctx;
    e->crash_log_calls++;
    strncpy(e->last_crash_reason, reason ? reason : "", sizeof(e->last_crash_reason) - 1u);
    e->last_crash_reason[sizeof(e->last_crash_reason) - 1u] = '\0';
}

static void env_init(TestEnv *e) {
    memset(e, 0, sizeof(*e));
    pthread_mutex_init(&e->mu, NULL);
    e->nf_ctrl.magic        = Z8_NF_CTRL_MAGIC;
    e->nf_ctrl.active_drive = 1u; /* 'A' */
    e->nf_ctrl.enabled_mask = Z8_NF_MOD_ALL;
    e->csl1[0]              = UINT32_C(0x314C5343); /* 'CSL1' */
    e->hub.magic            = UINT32_C(0x31484941); /* 'AIH1' */
    e->ext_slots.magic      = UINT32_C(0x31454941); /* 'AIE1' */
    e->rg45.magic           = UINT32_C(0x35344752); /* 'RG45' */
    e->c2l3[0]              = UINT32_C(0x334C3243); /* 'C2L3' */
    e->p0ux.c0.magic        = UINT32_C(0x58553050); /* 'P0UX' */
    e->p0dc.c0.magic        = UINT32_C(0x43443050); /* 'P0DC' */
    e->hda1.magic           = UINT32_C(0x31414448); /* 'HDA1' */
    e->sq_state.magic       = UINT32_C(0x3151535A); /* 'ZSQ1' */
    e->fp_state.magic       = UINT32_C(0x3150465A); /* 'ZFP1' */
    e->ai_ui.magic          = UINT32_C(0x3155415A); /* 'ZAU1' */
    e->fx_wd.magic          = UINT32_C(0x56373137); /* 'V717' */
    uint32_t lar1 = UINT32_C(0x4C415231);
    memcpy(e->live_rt, &lar1, 4u);

    e->ops.ctx                 = e;
    e->ops.now_us              = mock_now_us;
    e->ops.read_core           = mock_read_core;
    e->ops.active_drive        = mock_active_drv;
    e->ops.read_build_id       = mock_build_id;
    e->ops.heap_alloc          = mock_heap_alloc;
    e->ops.dly_ms              = mock_dly_ms;
    e->ops.requeue_face_models = mock_requeue;
    e->ops.card_mkdir          = mock_mkdir;
    e->ops.card_open           = mock_open;
    e->ops.card_read           = mock_read;
    e->ops.card_write          = mock_write;
    e->ops.card_close          = mock_close;
    e->ops.card_remove         = mock_remove;
    e->ops.card_rename         = mock_rename;
    e->ops.anchor              = &e->anchor;
    e->ops.nf_ctrl             = &e->nf_ctrl;
    e->ops.csl1                = e->csl1;
    e->ops.stby_words          = e->stby_words;
    e->ops.hub                 = &e->hub;
    e->ops.ext_slots           = &e->ext_slots;
    e->ops.rg45                = &e->rg45;
    e->ops.ldr_meta            = e->ldr_meta;
    e->ops.c2v1                = e->c2v1;
    e->ops.c2l3                = e->c2l3;
    e->ops.p0ux                = &e->p0ux;
    e->ops.p0dc                = &e->p0dc;
    e->ops.afb1                = e->afb1;
    e->ops.bhaf                = e->bhaf;
    e->ops.hda1                = &e->hda1;
    e->ops.fpt1                = e->fpt1;
    e->ops.sq_state            = &e->sq_state;
    e->ops.fp_state            = &e->fp_state;
    e->ops.ai_ui               = &e->ai_ui;
    e->ops.slot3_telem         = e->slot3_telem;
    e->ops.fx_ring             = e->fx_ring;
    e->ops.fx_head             = &e->fx_head;
    e->ops.fx_hb               = e->fx_hb;
    e->ops.fx_wd               = &e->fx_wd;
    e->ops.live_rt             = e->live_rt;
    e->ops.c2_state_ptr        = &e->c2_state;
    e->ops.c2_fw2_ptr          = &e->c2_fw2;
    e->ops.c2_fault_ptr        = &e->c2_fault;
    e->ops.c2_mb_ptr           = e->c2_mb;
    e->ops.photo_vid_ptr       = &e->photo_vid;
    e->ops.subj_photo_ptr      = &e->subj_photo;
    e->ops.subj_video_ptr      = &e->subj_video;
    e->ops.af_area_ptr         = &e->af_area;
    e->phys_reg_a              = 2u; /* A physically inserted */
    e->phys_reg_b              = 1u; /* B absent */
    e->fpf2.magic              = Z8_FP_F2_STATE_MAGIC;
    e->fpf2.f2_btn_mask[0]     = 0x0015u;
    e->fpf2.heal_count         = 2u;
    e->ops.card_phys_open      = mock_open;
    e->ops.card_phys_dir_exists= mock_phys_dir_exists;
    e->ops.ecfg_fill           = mock_ecfg_fill;
    e->ops.flight_write_crash  = mock_flight_crash;
    e->ops.phys_reg_a_ptr      = &e->phys_reg_a;
    e->ops.phys_reg_b_ptr      = &e->phys_reg_b;
    e->ops.fpf2                = &e->fpf2;
    e->ops.focus_mode_ptr      = &e->focus_mode;
    e->ops.pic_review_ptr      = &e->pic_review;
    e->ops.c64_photo_pc_ptr    = &e->c64_photo_pc;
    e->ops.c64_video_pc_ptr    = &e->c64_video_pc;
    e->ops.af_in_focus_ptr     = &e->af_in_focus;
    e->ops.usb_conn_ptr        = &e->usb_conn;
    e->ops.standby_kept_ptr    = &e->standby_kept;
    e->ops.pb_io_inflight_ptr  = &e->pb_io_inflight;

    z8_diag_set_host_ops(&e->ops);
}

static void env_free(TestEnv *e) {
    z8_diag_set_host_ops(NULL);
    for (uint32_t i = 0u; i < e->alloc_cnt; ++i) free(e->allocs[i]);
    pthread_mutex_destroy(&e->mu);
}

static void simulate_cold_power_cycle(TestEnv *e) {
    for (uint32_t i = 0u; i < e->alloc_cnt; ++i) free(e->allocs[i]);
    e->alloc_cnt = 0u;
    memset(&e->anchor, 0, sizeof(e->anchor));
}

/* ============================================================================
 * 3. Test Cases
 * ============================================================================ */

static void test_early_drain_oom_and_safeflag(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);

    /* 1a. Early 16-slot capture + overflow drops + heap drain */
    env_init(e);
    e->now_us = 100000ULL;
    for (uint32_t i = 0u; i < Z8_DIAG_EARLY_RING_CAP + 2u; ++i) {
        e->now_us += 1000ULL;
        z8_diag_ev(Z8_DIAG_EV_ENR_START, (uint16_t)i, i + 100u, 0xAAu, 0xBBu);
    }
    assert(e->anchor.magic == Z8_DIAG_ANCHOR_MAGIC);
    assert(e->anchor.heap_ready == 0u);
    assert(e->anchor.eva_drops == 2u);

    assert(z8_diag_init_heap() == 1);
    assert(e->anchor.heap_ready == 1u);
    assert((e->anchor.eva_va & 63u) == 0u);
    assert((e->anchor.io_buf_va & 63u) == 0u);
    assert(e->anchor.early_drained == Z8_DIAG_EARLY_RING_CAP);

    Z8DiagEvA snap[32];
    uint32_t n = z8_diag_snapshot_eva(snap, 32u);
    assert(n == Z8_DIAG_EARLY_RING_CAP);
    for (uint32_t i = 0u; i < Z8_DIAG_EARLY_RING_CAP; ++i) {
        assert(snap[i].seq == i + 1u);
        assert(snap[i].id == Z8_DIAG_EV_ENR_START);
        assert(snap[i].arg16 == i);
        assert(snap[i].a == i + 100u);
        assert((snap[i].flags & Z8_DIAG_EVF_EARLY_BOOT) != 0u);
    }
    env_free(e);

    /* 1b. Heap alloc failure -> graceful permanent disable, no retry */
    env_init(e);
    e->fail_heap_alloc = 1;
    assert(z8_diag_init_heap() == 0);
    assert(e->anchor.heap_alloc_failed == 1u);
    assert(e->anchor.diag_enabled == 0u);
    assert(e->heap_alloc_calls == 1u);
    assert(z8_diag_init_heap() == 0);
    assert(e->heap_alloc_calls == 1u); /* NEVER retries */
    z8_diag_set_enabled(1u);
    assert(e->anchor.diag_enabled == 0u); /* stays disabled after OOM */
    z8_diag_ev(Z8_DIAG_EV_ENR_START, 0u, 1u, 2u, 3u);
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 2000000ULL);
    assert(e->writes_total == 0u);
    env_free(e);

    /* 1c. SAFE.FLAG -> completely dormant (0 heap alloc, 0 card writes) */
    env_init(e);
    e->nf_ctrl.safe_bypass = 1u;
    e->nf_ctrl.bypass_reason = Z8_NF_BYPASS_SAFE_FLAG;
    z8_diag_on_boot_card_ready('A', 1000000ULL);
    assert(z8_diag_init_heap() == 0);
    z8_diag_ev(Z8_DIAG_EV_ENR_START, 0u, 1u, 2u, 3u);
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 2000000ULL);
    assert(e->heap_alloc_calls == 0u);
    assert(e->writes_total == 0u);
    assert(e->mkdirs_total == 0u);
    env_free(e);
    free(e);
    printf("[PASS] test_early_drain_oom_and_safeflag\n");
}

static void test_session_4rows_and_corrupt_crc(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* Row 4: First boot (no SESS_0/1) -> COLD_FIRST, writes SESS_0 OPEN (rec_seq=1) */
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_FIRST);
    assert(e->anchor.prev_sess_state == Z8_DIAG_SESS_NONE);
    assert(e->anchor.boot_seq == 1u);
    assert(e->anchor.sess_active_slot == 0u);
    VfsFile *s0 = vfs_find(e, "A:\\FWEXT\\DIAG\\SESS_0.BIN");
    assert(s0 != NULL && s0->size == sizeof(Z8DiagSessRec));
    Z8DiagSessRec r0;
    memcpy(&r0, s0->data, sizeof(r0));
    assert(r0.magic == Z8_DIAG_SESS_MAGIC && r0.state == Z8_DIAG_SESS_OPEN && r0.rec_seq == 1u);
    assert(r0.crc32 == host_crc32(s0->data, offsetof(Z8DiagSessRec, crc32)));

    /* Row 1: Warm resume (ZDG1 intact) -> WARM_RESUME, warm_resume_count++, 0 card writes */
    uint32_t w_before = e->writes_total;
    z8_diag_on_standby_resume();
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_WARM_RESUME);
    assert(e->anchor.warm_resume_count == 1u);
    assert(e->writes_total == w_before);

    /* Clean shutdown -> writes SESS_1 CLEAN (rec_seq=2), SESS_0 untouched */
    e->now_us = 5000000ULL;
    e->ops.dly_ms = NULL; /* immediate return in single-thread test before worker tick */
    z8_diag_pre_shutdown_flush();
    assert((e->nf_ctrl.save_dirty_mask & Z8_NF_ACT_DIAG_FLUSH) != 0u);
    z8_diag_worker_tick('A', e->now_us);
    assert(e->anchor.shutdown_flush_ack == 1u);
    assert(e->anchor.sess_active_slot == 1u);
    VfsFile *s1 = vfs_find(e, "A:\\FWEXT\\DIAG\\SESS_1.BIN");
    assert(s1 != NULL && s1->size == sizeof(Z8DiagSessRec));
    Z8DiagSessRec r1;
    memcpy(&r1, s1->data, sizeof(r1));
    assert(r1.state == Z8_DIAG_SESS_CLEAN && r1.rec_seq == 2u && r1.warm_resumes == 1u);

    /* Row 2: Cold boot after CLEAN -> COLD_CLEAN, boot_seq=2, writes SESS_0 OPEN (rec_seq=3) */
    simulate_cold_power_cycle(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_CLEAN);
    assert(e->anchor.prev_sess_state == Z8_DIAG_SESS_CLEAN);
    assert(e->anchor.boot_seq == 2u);
    assert(e->anchor.sess_active_slot == 0u);
    assert(e->anchor.sess_rec_seq == 3u);

    /* Row 3: Cold boot after OPEN (no shutdown flush) -> COLD_ABNORMAL, boot_seq=3, writes SESS_1 OPEN (rec_seq=4) */
    simulate_cold_power_cycle(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_ABNORMAL);
    assert(e->anchor.prev_sess_state == Z8_DIAG_SESS_OPEN);
    assert(e->anchor.boot_seq == 3u);
    assert(e->anchor.sess_active_slot == 1u);
    assert(e->anchor.sess_rec_seq == 4u);

    /* Corrupt CRC fallback: write CLEAN to SESS_0 (rec_seq=5) then corrupt a byte -> boot falls back to SESS_1 (rec_seq=4, OPEN) */
    z8_diag_pre_shutdown_flush();
    z8_diag_worker_tick('A', 2000000ULL);
    s0 = vfs_find(e, "A:\\FWEXT\\DIAG\\SESS_0.BIN");
    assert(s0 != NULL);
    s0->data[20] ^= 0xFFu; /* simulate mid-write corruption */

    simulate_cold_power_cycle(e);
    z8_diag_on_boot_card_ready('A', 1000000ULL);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_ABNORMAL);
    assert(e->anchor.boot_seq == 4u);
    assert(e->anchor.sess_active_slot == 0u); /* overwrites corrupt slot 0! */
    assert(e->anchor.sess_rec_seq == 5u);

    env_free(e);
    free(e);
    printf("[PASS] test_session_4rows_and_corrupt_crc\n");
}

static void test_dedup_and_origin_vs_fail(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);
    z8_diag_init_heap();

    /* Edge case t=0 ms dedup */
    e->now_us = 0ULL;
    z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, 7u, NULL, 0u, 0);
    assert(e->anchor.evb_head == 1u);
    assert(e->anchor.err_active == 0u);
    assert((e->nf_ctrl.save_dirty_mask & Z8_NF_ACT_DIAG_FLUSH) == 0u);

    z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, 7u, NULL, 0u, 0); /* suppressed at t=0 */
    assert(e->anchor.evb_head == 1u);

    e->now_us = 5000000ULL; /* exact +5,000 ms */
    z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, 7u, NULL, 0u, 0);
    assert(e->anchor.evb_head == 2u);
    Z8DiagEvB rows[8];
    assert(z8_diag_snapshot_evb(rows, 8u) == 2u);
    assert(rows[1].suppr_cnt == 1u);

    /* ENR_FAIL with 5s dedup & different subcode bypass */
    e->now_us = 10000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    assert(e->anchor.evb_head == 3u);
    assert(e->anchor.err_active == 1u);
    assert((e->nf_ctrl.save_dirty_mask & Z8_NF_ACT_DIAG_FLUSH) != 0u);

    e->now_us = 11000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    e->now_us = 12000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    e->now_us = 14999000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    assert(e->anchor.evb_head == 3u); /* all 3 suppressed */

    e->now_us = 12500000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Cu, NULL, 0u); /* different subcode */
    assert(e->anchor.evb_head == 4u);

    e->now_us = 15000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    assert(e->anchor.evb_head == 5u);
    assert(z8_diag_snapshot_evb(rows, 8u) == 5u);
    assert(rows[4].suppr_cnt == 3u);

    env_free(e);
    free(e);
    printf("[PASS] test_dedup_and_origin_vs_fail\n");
}

static void test_err_rotation_tmp_recovery_and_shortcodes(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_on_standby_resume();
    z8_diag_on_standby_resume(); /* warm_resume_count == 2 */

    /* Shortcode: NONE before any error */
    char sc[64];
    z8_diag_format_shortcode(sc, sizeof(sc), e->now_us);
    assert(strcmp(sc, "NONE") == 0);

    /* Trigger PBF_MODEL (6) subcode 0x0B with R2 C2:0 S3:Z8NP W2 */
    e->hub.router_last_reason = 2u;
    e->c2_state = 0u;
    e->slot3_telem[0] = UINT32_C(0x504E385A); /* 'Z8NP' */
    e->now_us = 10000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);

    uint32_t tok_wait = z8_diag_ui_refresh_token(11000000ULL);
    z8_diag_format_shortcode(sc, sizeof(sc), 11000000ULL);
    assert(strcmp(sc, "E06.0B R2 C2:0 S3:Z8NP W2 WAIT") == 0);
    assert(z8_diag_ui_refresh_token(14999999ULL) == tok_wait);

    /* Exact 5,000 ms NOT_SAVED timeout transitions BOTH shortcode AND refresh token */
    uint32_t tok_tmo = z8_diag_ui_refresh_token(15000000ULL);
    assert(tok_tmo != tok_wait);
    z8_diag_format_shortcode(sc, sizeof(sc), 15000000ULL);
    assert(strcmp(sc, "E06.0B R2 C2:0 S3:Z8NP W2 NOT_SAVED") == 0);

    /* Flush to card -> SAVED + token changes again */
    z8_diag_worker_tick('A', 15100000ULL);
    uint32_t tok_saved = z8_diag_ui_refresh_token(15100000ULL);
    assert(tok_saved != tok_tmo);
    z8_diag_format_shortcode(sc, sizeof(sc), 15100000ULL);
    assert(strcmp(sc, "E06.0B R2 C2:0 S3:Z8NP W2 SAVED") == 0);

    /* Multi-face PBF_MULTI_FACE (20 = 0x14): E14.00 N2 L0 M3 W2 SAVED */
    e->p0ux.c2.pb_face_count = 2u;
    e->p0dc.c2.npu_latch_meta = (3u << Z8_P0_NPU_LATCH_MISS_SH); /* L0 M3 */
    e->now_us = 21000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MULTI_FACE, 0u, NULL, 0u);
    z8_diag_worker_tick('A', 21100000ULL);
    z8_diag_format_shortcode(sc, sizeof(sc), 21100000ULL);
    assert(strcmp(sc, "E14.00 N2 L0 M3 W2 SAVED") == 0);

    /* Non-printable slot3_magic -> S3:0000 */
    e->slot3_telem[0] = UINT32_C(0x00010203);
    e->now_us = 30000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x05u, NULL, 0u);
    z8_diag_worker_tick('A', 30100000ULL);
    z8_diag_format_shortcode(sc, sizeof(sc), 30100000ULL);
    assert(strcmp(sc, "E06.05 R2 C2:0 S3:0000 W2 SAVED") == 0);

    /* Rotate through 10 total ERR dumps (slots 0..7 -> wraps back to 0, 1, 2!) */
    for (uint32_t i = 3u; i < 11u; ++i) {
        e->now_us += 6000000ULL;
        z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, i, NULL, 0u);
        z8_diag_worker_tick('A', e->now_us + 10000ULL);
        assert(e->anchor.save_status == Z8_DIAG_SAVE_SAVED);
    }
    assert(e->anchor.err_dumps_total == 11u);
    assert(e->anchor.last_err_slot == 2u); /* 0..7, 0, 1, 2 */
    for (uint32_t s = 0u; s < 8u; ++s) {
        char path[48];
        snprintf(path, sizeof(path), "A:\\FWEXT\\DIAG\\ERR_%u.BIN", s);
        VfsFile *f = vfs_find(e, path);
        assert(f != NULL && f->size >= sizeof(Z8DiagErrHeader) && f->size <= Z8_DIAG_ERR_PKG_MAX_BYTES);
        Z8DiagErrHeader hdr;
        memcpy(&hdr, f->data, sizeof(hdr));
        assert(hdr.magic == Z8_DIAG_ERR_MAGIC && hdr.format_ver == Z8_DIAG_ERR_VER);
        assert(hdr.hdr_bytes == sizeof(Z8DiagErrHeader) && hdr.total_bytes == f->size);
        assert(hdr.err_slot_idx == s);
        assert(hdr.payload_crc32 == host_crc32(f->data + 16u, f->size - 16u));
    }
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP") == NULL);

    /* Write-protected card -> IO_ERR + refresh token update */
    e->write_protect = 1;
    e->now_us += 6000000ULL;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Du, NULL, 0u);
    uint32_t tok_pre_io = z8_diag_ui_refresh_token(e->now_us);
    z8_diag_worker_tick('A', e->now_us + 50000ULL);
    assert(e->anchor.save_status == Z8_DIAG_SAVE_IO_ERR);
    assert(z8_diag_ui_refresh_token(e->now_us + 50000ULL) != tok_pre_io);
    z8_diag_format_shortcode(sc, sizeof(sc), e->now_us + 50000ULL);
    assert(strstr(sc, " IO_ERR") != NULL);
    e->write_protect = 0;

    /* Boot recovery of VALID complete ERR_NEW.TMP targeting slot 3 */
    VfsFile *ref3 = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_3.BIN");
    assert(ref3 != NULL);
    uint8_t valid_tmp[VFS_MAX_BYTES];
    uint32_t valid_sz = ref3->size;
    memcpy(valid_tmp, ref3->data, valid_sz);
    vfs_put(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP", valid_tmp, valid_sz);

    simulate_cold_power_cycle(e);
    z8_diag_on_boot_card_ready('A', 1000000ULL);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP") == NULL);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_3.BIN") != NULL);
    /* After .TMP recovers slot 3, COLD_ABNORMAL boot also writes PREV_CRASH post-mortem into slot 4 */
    assert(e->anchor.last_err_slot == 4u);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_4.BIN") != NULL);
    Z8DiagEvA evs[16];
    uint32_t en = z8_diag_snapshot_eva(evs, 16u);
    int found_ok = 0;
    for (uint32_t i = 0u; i < en; ++i) {
        if (evs[i].id == Z8_DIAG_EV_TMP_RECOVERED && evs[i].arg16 == 1u && evs[i].a == 3u) found_ok = 1;
    }
    assert(found_ok == 1);

    /* Boot deletion of CORRUPT / truncated ERR_NEW.TMP */
    valid_tmp[valid_sz - 1u] ^= 0x55u;
    vfs_put(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP", valid_tmp, valid_sz - 10u);
    simulate_cold_power_cycle(e);
    z8_diag_on_boot_card_ready('A', 1000000ULL);
    assert(vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_NEW.TMP") == NULL);
    en = z8_diag_snapshot_eva(evs, 16u);
    int found_del = 0;
    for (uint32_t i = 0u; i < en; ++i) {
        if (evs[i].id == Z8_DIAG_EV_TMP_RECOVERED && evs[i].arg16 == 0u) found_del = 1;
    }
    assert(found_del == 1);

    env_free(e);
    free(e);
    printf("[PASS] test_err_rotation_tmp_recovery_and_shortcodes\n");
}

static int mem_contains(const uint8_t *hay, uint32_t hlen, const void *needle, uint32_t nlen) {
    if (nlen == 0u || nlen > hlen) return 0;
    for (uint32_t i = 0u; i + nlen <= hlen; ++i) {
        if (memcmp(hay + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static void test_privacy_whitelist_and_dcf_scrub(void) {
    /* 1. Compile-time & runtime VA range assertions */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171B000), 112u) == 1); /* CSL1/ZNF1 ok */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171B9F0), 16u)  == 1); /* ends at BA00 ok */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171B9F0), 17u)  == 0); /* crosses into ZAU1 */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171BA00), 512u) == 0); /* ZAU1 (person labels!) */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171BC00), 4480u)== 0); /* Z8FaceGallery */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171CD7F), 1u)   == 0); /* last byte of gallery */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171CD80), 64u)  == 1); /* right after gallery */
    assert(z8_diag_va_allowed(UINT64_C(0x0A11724800), 1024u)== 0); /* ZFV1 + EnrollShared */
    assert(z8_diag_va_allowed(UINT64_C(0x0A11724BFF), 1u)   == 0);
    assert(z8_diag_va_allowed(UINT64_C(0x0A11724C00), 1024u)== 1); /* AIH1 right after ZFV1 */
    assert(z8_diag_va_allowed(UINT64_C(0x0A1171B000), 0u)   == 0); /* zero len rejected */

    /* 2. Full ERR_0.BIN canary & DCF path scrub check */
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* Populate person name inside Z8AiUiState + sensitive canary bytes in adjacent gallery simulation */
    e->ai_ui.af_master_on = 1u;
    e->ai_ui.af_preset    = 3u;
    strncpy(e->ai_ui.persons[0].label, "SECRET_ALICE", 15);
    strncpy(e->ai_ui.persons[1].label, "FACEGAL2_CANARY", 15);
    uint32_t fake_gallery[64];
    for (int i = 0; i < 64; ++i) fake_gallery[i] = (i & 1) ? UINT32_C(0xCAFEBABE) : UINT32_C(0xDEADBEEF);
    (void)fake_gallery;

    /* Populate DCF full path */
    strncpy(e->p0dc.dcf.path, "B:\\DCIM\\100NCZ_8\\DSC_9815.NEF", sizeof(e->p0dc.dcf.path) - 1u);

    /* Populate FXCRASH record to confirm FXCRASH dump works */
    e->fx_head = 1u;
    e->fx_ring[0].tick = 12345ULL;
    e->fx_ring[0].event = 7u;
    e->fx_ring[0].seq = 1u;
    e->fx_ring[0].reserved = 0u;

    e->now_us = 2000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 0x0Bu, NULL, 0u);
    z8_diag_worker_tick('A', 2100000ULL);

    VfsFile *f = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN");
    assert(f != NULL && f->size <= Z8_DIAG_ERR_PKG_MAX_BYTES);

    Z8DiagErrHeader hdr;
    memcpy(&hdr, f->data, sizeof(hdr));
    assert(hdr.af_master_on == 1u && hdr.af_preset == 3u);
    assert(hdr.tlv_count == 21u); /* 20 Phase 1.1 TLVs + PHRP (64 B) */
    assert(hdr.fx_rec_count == 1u && hdr.fx_hb_count == 8u && hdr.fx_wd_present == 1u);

    /* Assert ZERO privacy leaks anywhere in ERR_0.BIN */
    const uint32_t c1 = UINT32_C(0xDEADBEEF), c2 = UINT32_C(0xCAFEBABE);
    assert(!mem_contains(f->data, f->size, "SECRET_ALICE", 12u));
    assert(!mem_contains(f->data, f->size, "FACEGAL2", 8u));
    assert(!mem_contains(f->data, f->size, &c1, 4u));
    assert(!mem_contains(f->data, f->size, &c2, 4u));
    assert(!mem_contains(f->data, f->size, "DCIM", 4u));
    assert(!mem_contains(f->data, f->size, "100NCZ_8", 8u));
    assert(!mem_contains(f->data, f->size, ".NEF", 4u));

    /* Walk TLVs and verify P0DC path is scrubbed strictly to "DSC_9815" */
    uint32_t off = hdr.tlv_offset;
    int found_p0dc = 0;
    for (uint32_t i = 0u; i < hdr.tlv_count; ++i) {
        Z8DiagTlvHdr th;
        memcpy(&th, f->data + off, sizeof(th));
        off += (uint32_t)sizeof(th);
        if (th.tag == Z8_DIAG_TLV_P0DC) {
            assert(th.len == sizeof(Z8P0DcfCapMbox));
            assert((th.flags & 1u) == 1u);
            Z8P0DcfCapMbox p0;
            memcpy(&p0, f->data + off, sizeof(p0));
            assert(strcmp(p0.dcf.path, "DSC_9815") == 0);
            for (size_t k = 8; k < sizeof(p0.dcf.path); ++k) assert(p0.dcf.path[k] == '\0');
            found_p0dc = 1;
        }
        off += th.len;
    }
    assert(found_p0dc == 1 && off == f->size);

    env_free(e);
    free(e);
    printf("[PASS] test_privacy_whitelist_and_dcf_scrub\n");
}

static int has_eva_id(TestEnv *e, uint16_t id, uint16_t *arg_out) {
    (void)e;
    Z8DiagEvA rows[128];
    uint32_t n = z8_diag_snapshot_eva(rows, 128u);
    for (int i = (int)n - 1; i >= 0; --i) {
        if (rows[i].id == id) {
            if (arg_out) *arg_out = rows[i].arg16;
            return 1;
        }
    }
    return 0;
}

static void test_post_save_heal_and_1hz_poll_stalls(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);

    /* Case A: c2_state != 2 checked FIRST even when latch==1 & IDLE */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 0u;
    e->hub.loader_state = 0u; /* IDLE */
    e->hub.safe_rollback_latched = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->anchor.heal_hint_need_lv == 1u);
    assert(e->hub.safe_rollback_latched == 1u); /* NOT cleared */
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_NEED_LV, NULL));
    env_free(e);

    /* Case B: H7 (c2==2, IDLE, latch==1, no rollback_pending, !bypass) -> clears latch + requeues */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->hub.safe_rollback_latched == 0u);
    assert(e->requeue_calls == 1u && e->last_requeue_drv == 'A');
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_CLEAR_LATCH, NULL));
    env_free(e);

    /* Case C1: H6 (WAIT_QUIESCE_ROLLBACK) -> MUST NOT clear latch */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 4u; /* WAIT_QUIESCE_ROLLBACK */
    e->hub.safe_rollback_latched = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    uint16_t harg = 0u;
    assert(e->hub.safe_rollback_latched == 1u);
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_SKIP_UNSAFE, &harg) && harg == 1u);
    env_free(e);

    /* Case C2: H6 via ext_slots[1].rollback_pending == 1 -> MUST NOT clear latch */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 1u;
    e->ext_slots.slots[1].rollback_pending = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->hub.safe_rollback_latched == 1u);
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_SKIP_UNSAFE, &harg) && harg == 1u);
    env_free(e);

    /* Case D: router_breaker_tripped == 1 -> MUST NOT clear latch or breaker */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 1u;
    e->hub.router_breaker_tripped = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->hub.safe_rollback_latched == 1u);
    assert(e->hub.router_breaker_tripped == 1u);
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_SKIP_UNSAFE, &harg) && harg == 2u);
    env_free(e);

    /* Case E: subcode 5..10 with latch==0 -> HEAL_REQUEUE */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 0u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 8u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->requeue_calls == 1u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_REQUEUE, NULL));
    env_free(e);

    /* Case F: NO_HEAL.REQ disables recovery */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    vfs_put(e, "A:\\FWEXT\\NO_HEAL.REQ", "1", 1u);
    e->c2_state = 2u;
    e->hub.loader_state = 0u;
    e->hub.safe_rollback_latched = 1u;
    z8_diag_err(Z8_DIAG_EV_ENR_FAIL, PBF_MODEL, 11u, NULL, 0u);
    z8_diag_worker_tick('A', 1100000ULL);
    assert(e->hub.safe_rollback_latched == 1u);
    assert(e->requeue_calls == 0u);
    assert(has_eva_id(e, Z8_DIAG_EV_HEAL_DISABLED, NULL));
    env_free(e);

    /* 1 Hz delta poll + 5 s STALL detection + 60 s idle warning dump */
    env_init(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_worker_tick('A', 1000000ULL); /* seeds poll baseline */
    uint64_t head0 = e->anchor.eva_head;

    /* Unchanged at t=2s -> 0 events */
    z8_diag_worker_tick('A', 2000000ULL);
    assert(e->anchor.eva_head == head0);

    /* Mutate cfg_saves_err, c2_state, HDA1.commit_errors, SQ drop_count */
    e->nf_ctrl.cfg_saves_err = 3u;
    e->c2_state = 2u;
    e->hda1.commit_errors = 2u;
    e->sq_state.isp_dropped = 5u;
    e->now_us = 3000000ULL;
    z8_diag_worker_tick('A', 3000000ULL);
    assert(has_eva_id(e, Z8_DIAG_EV_MOD_CFG_ERR, NULL));
    assert(has_eva_id(e, Z8_DIAG_EV_C2_STATE, NULL));
    assert(has_eva_id(e, Z8_DIAG_EV_MOD_HDA1_ERR, NULL));
    assert(has_eva_id(e, Z8_DIAG_EV_MOD_SQ_CHG, NULL));

    /* Freeze all 3 workers non-idle at t=10s -> stalls trigger IMMEDIATELY at t=15s (EVB + Z8_DIAG_FREQ_STALL) */
    e->fp_state.mode = 1u;
    e->fp_state.reserved[Z8_FP_RES_TICK_COUNT] = 42u;
    e->hub.loader_state = 2u; /* LOADING */
    e->hub.total_chunks_read = 10u;
    uint32_t one = 1u;
    memcpy(e->live_rt + 1784u, &one, 4u); /* writer_active = 1 */
    e->now_us = 10000000ULL;
    z8_diag_worker_tick('A', 10000000ULL);
    e->now_us = 14000000ULL;
    z8_diag_worker_tick('A', 14000000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) == 0u);

    e->now_us = 15000000ULL;
    z8_diag_worker_tick('A', 15000000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) != 0u);
    uint32_t dumps_before_stall = e->anchor.err_dumps_total;
    z8_diag_worker_tick('A', 15100000ULL);
    assert(e->anchor.err_dumps_total == dumps_before_stall + 1u);

    /* 10 s idle warning dump triggers at t=25s (15s + 10s), NOT at t=24s */
    z8_diag_warn(Z8_DIAG_EV_WARN, 1u, 11u, 22u, 33u);
    assert(e->anchor.warn_dirty == 1u);
    uint32_t dumps_before = e->anchor.err_dumps_total;
    e->now_us = 24900000ULL;
    z8_diag_worker_tick('A', 24900000ULL);
    assert(e->anchor.err_dumps_total == dumps_before);
    e->now_us = 25200000ULL;
    z8_diag_worker_tick('A', 25200000ULL);
    assert(e->anchor.err_dumps_total == dumps_before + 1u);

    env_free(e);
    free(e);
    printf("[PASS] test_post_save_heal_and_1hz_poll_stalls\n");
}

typedef struct {
    TestEnv *env;
    uint32_t tid;
    volatile int *stop;
} ThreadArg;

static void *writer_thread(void *arg) {
    ThreadArg *ta = (ThreadArg *)arg;
    for (uint32_t i = 0u; i < 4000u; ++i) {
        __atomic_fetch_add(&ta->env->now_us, 100ULL, __ATOMIC_RELAXED);
        uint32_t magic = (ta->tid << 24u) | i;
        z8_diag_ev_ex(Z8_DIAG_EV_ENR_WAIT, (uint16_t)ta->tid, 0u,
                      magic, magic ^ UINT32_C(0xA5A55A5A), ~magic, i, ta->tid, 1u, 2u, 3u);
        if ((i & 31u) == 0u) {
            Z8DiagEnrDetail d;
            memset(&d, 0, sizeof(d));
            d.request_seq = magic;
            d.err_code    = PBF_MODEL;
            d.subcode     = (i >> 5u) & 0xFFu;
            d.slot3_magic = UINT32_C(0x504E385A);
            z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, (ta->tid << 4u) | (i & 15u),
                           &d, sizeof(d), 0);
        }
    }
    return NULL;
}

static void *reader_thread(void *arg) {
    ThreadArg *ta = (ThreadArg *)arg;
    Z8DiagEvA eva[64];
    Z8DiagEvB evb[32];
    char sc[64];
    while (!__atomic_load_n(ta->stop, __ATOMIC_ACQUIRE)) {
        uint32_t na = z8_diag_snapshot_eva(eva, 64u);
        uint32_t prev_seq = 0u;
        for (uint32_t i = 0u; i < na; ++i) {
            /* Tear-free invariant check: b == a ^ 0xA5A55A5A and c == ~a */
            assert((eva[i].seq & Z8_DIAG_SEQ_BUSY32) == 0u);
            assert(eva[i].seq > prev_seq);
            prev_seq = eva[i].seq;
            if (eva[i].id == Z8_DIAG_EV_ENR_WAIT) {
                assert(eva[i].b == (eva[i].a ^ UINT32_C(0xA5A55A5A)));
                assert(eva[i].c == ~eva[i].a);
            }
        }
        uint32_t nb = z8_diag_snapshot_evb(evb, 32u);
        for (uint32_t i = 0u; i < nb; ++i) {
            assert((evb[i].seq & Z8_DIAG_SEQ_BUSY32) == 0u);
            if (evb[i].detail_len == sizeof(Z8DiagEnrDetail)) {
                Z8DiagEnrDetail d;
                memcpy(&d, evb[i].detail, sizeof(d));
                assert(d.err_code == PBF_MODEL && d.slot3_magic == UINT32_C(0x504E385A));
            }
        }
        uint64_t now = __atomic_load_n(&ta->env->now_us, __ATOMIC_RELAXED);
        (void)z8_diag_ui_refresh_token(now);
        (void)z8_diag_format_shortcode(sc, sizeof(sc), now);
    }
    return NULL;
}

static void test_concurrency_and_busy_drops(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);
    assert(z8_diag_init_heap() == 1);

    /* 1. Explicit busy-slot contention drop test (0 spinning) */
    Z8DiagEvA *eva_ring = (Z8DiagEvA *)(uintptr_t)e->anchor.eva_va;
    Z8DiagEvB *evb_ring = (Z8DiagEvB *)(uintptr_t)e->anchor.evb_va;
    __atomic_store_n(&eva_ring[0].seq, Z8_DIAG_SEQ_BUSY32 | 1u, __ATOMIC_RELEASE);
    z8_diag_ev(Z8_DIAG_EV_ENR_START, 0u, 1u, 2u, 3u);
    assert(e->anchor.eva_drops == 1u);
    __atomic_store_n(&eva_ring[0].seq, 0u, __ATOMIC_RELEASE);

    __atomic_store_n(&evb_ring[0].seq, Z8_DIAG_SEQ_BUSY32 | 1u, __ATOMIC_RELEASE);
    z8_diag_err_ex(Z8_DIAG_EV_ENR_ORIGIN, PBF_MODEL, 1u, NULL, 0u, 0);
    assert(e->anchor.evb_drops == 1u);
    __atomic_store_n(&evb_ring[0].seq, 0u, __ATOMIC_RELEASE);

    /* 2. 4-thread TSan stress test (3 writers + 1 snapshot/UI reader) */
    volatile int stop = 0;
    pthread_t w[3], r;
    ThreadArg wa[3], ra = { e, 99u, &stop };
    assert(pthread_create(&r, NULL, reader_thread, &ra) == 0);
    for (uint32_t i = 0u; i < 3u; ++i) {
        wa[i].env = e; wa[i].tid = i + 1u; wa[i].stop = &stop;
        assert(pthread_create(&w[i], NULL, writer_thread, &wa[i]) == 0);
    }
    for (uint32_t i = 0u; i < 3u; ++i) pthread_join(w[i], NULL);
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_join(r, NULL);

    assert(e->anchor.eva_head >= 12000u);
    env_free(e);
    free(e);
    printf("[PASS] test_concurrency_and_busy_drops\n");
}

static const uint8_t *find_tlv_in_pkg(const VfsFile *f, uint32_t tag, uint16_t *out_len) {
    Z8DiagErrHeader hdr;
    memcpy(&hdr, f->data, sizeof(hdr));
    uint32_t off = hdr.tlv_offset;
    for (uint32_t i = 0u; i < hdr.tlv_count; ++i) {
        Z8DiagTlvHdr th;
        memcpy(&th, f->data + off, sizeof(th));
        if (th.tag == tag) {
            if (out_len) *out_len = th.len;
            return f->data + off + sizeof(th);
        }
        off += (uint32_t)sizeof(th) + th.len;
    }
    return NULL;
}

static void test_phase11_card_ecfg_nbod_mfbx(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* Dual-card conflict simulation: A has empty FWEXT + double-nested FWEXT\FWEXT + misplaced A:\FACENP.BIN;
     * B has FWEXT\FACENP.BIN + FACEMDL_A1A.BIN + SLTCARD1.CFG + FENESTRA\PCNNP744.BIN */
    e->phys_reg_a = 2u; /* A inserted */
    e->phys_reg_b = 0u; /* B inserted (active low bit0=0) */
    vfs_put(e, "A:\\FWEXT\\FWEXT\\DUMMY.BIN", "x", 1u);
    vfs_put(e, "A:\\FACENP.BIN", "x", 1u);
    vfs_put(e, "B:\\FWEXT\\FACENP.BIN", "x", 1u);
    vfs_put(e, "B:\\FWEXT\\FACEMDL_A1A.BIN", "x", 1u);
    vfs_put(e, "B:\\FWEXT\\SLTCARD1.CFG", "x", 1u);
    vfs_put(e, "B:\\FENESTRA\\PCNNP744.BIN", "x", 1u);

    /* Plant privacy canary in Z8AiUiState.persons[0].label — MUST NEVER leak into ERR_0.BIN! */
    const char *canary = "VIP_SECRET_NAME!";
    memcpy((void *)&e->ai_ui.persons[0], canary, 16u);
    e->ai_ui.fp_blue_box_on      = 1u;
    e->ai_ui.fp_sensitivity      = 2u;
    e->ai_ui.enroll_trigger_mode = 1u;
    e->ai_ui.enroll_reserved[0]  = 1u; /* auto_learn_on */
    e->ai_ui.person_count        = 3u;
    e->focus_mode                = 2u;
    e->pic_review                = 1u;
    e->c64_photo_pc              = 12u;
    e->c64_video_pc              = 4u;
    e->af_in_focus               = 1u;
    e->usb_conn                  = 1u;
    e->standby_kept              = 5u;

    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_breadcrumb(Z8_DIAG_LANE_PB_DECODE, 1u, 77u);

    /* Record shoot detection + trigger PBF_MULTI_FACE with 'MFBX' snapshot */
    Z8PbfBox raw_boxes[3] = { { 100, 110, 140, 150 }, { 320, 130, 120, 125 }, { 10, 20, 60, 60 } };
    Z8PbfBox latch = { 98, 108, 144, 152 };
    z8_diag_record_shoot_det(77u, 1u, 2u, 1u, 1u, raw_boxes, 3u);
    z8_diag_on_dir_err_det(77u, PBF_MULTI_FACE, Z8_DIAG_DET_SUB_INTRUSION_OUTER,
                           2u, 540u, 540u, 6u, 1u, &latch, raw_boxes, 2u);
    z8_diag_worker_tick('A', 1100000ULL);

    VfsFile *ef = vfs_find(e, "A:\\FWEXT\\DIAG\\ERR_0.BIN");
    assert(ef != NULL && ef->size <= Z8_DIAG_ERR_PKG_MAX_BYTES);
    Z8DiagErrHeader hdr;
    memcpy(&hdr, ef->data, sizeof(hdr));
    assert(hdr.magic == Z8_DIAG_ERR_MAGIC);
    assert(hdr.payload_crc32 == host_crc32(ef->data + 16u, ef->size - 16u));

    /* Verify 0 privacy leak of person name canary */
    for (uint32_t i = 0u; i + 16u <= ef->size; ++i) {
        assert(memcmp(ef->data + i, canary, 16u) != 0);
    }

    /* Verify CARD TLV */
    uint16_t len = 0u;
    const uint8_t *p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_CARD, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvCard));
    Z8DiagTlvCard card;
    memcpy(&card, p, sizeof(card));
    assert(card.slot[0].phys_present == 1u && card.slot[1].phys_present == 1u);
    assert((card.slot[0].dir_mask & Z8_DIAG_CARD_DIR_DOUBLE_FW) != 0u);
    assert((card.slot[0].misplaced_root_mask & Z8_DIAG_CARD_MIS_FACENP) != 0u);
    assert((card.slot[1].fwext_file_mask & (Z8_DIAG_CARD_F_FACENP | Z8_DIAG_CARD_F_FACEMDL_A1A | Z8_DIAG_CARD_F_SLTCARD_CFG)) ==
           (Z8_DIAG_CARD_F_FACENP | Z8_DIAG_CARD_F_FACEMDL_A1A | Z8_DIAG_CARD_F_SLTCARD_CFG));
    assert((card.slot[1].fenestra_file_mask & Z8_DIAG_CARD_F_PCNNP744) != 0u);

    /* Verify ECFG TLV */
    p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_ECFG, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvEcfg));
    Z8DiagTlvEcfg ecfg;
    memcpy(&ecfg, p, sizeof(ecfg));
    assert(ecfg.fp_sensitivity == 2u && ecfg.auto_learn_on == 1u && ecfg.person_count == 3u);
    assert(ecfg.fs_film_style == 2u && ecfg.fs_raw_apply == 2u && ecfg.lut_master_on == 1u);
    Z8FpF2State f2;
    memcpy(&f2, ecfg.fpf2, sizeof(f2));
    assert(f2.magic == Z8_FP_F2_STATE_MAGIC && f2.f2_btn_mask[0] == 0x0015u && f2.heal_count == 2u);

    /* Verify NBOD TLV */
    p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_NBOD, &len);
    assert(p != NULL && len == sizeof(Z8DiagTlvNbod));
    Z8DiagTlvNbod nbod;
    memcpy(&nbod, p, sizeof(nbod));
    assert(nbod.focus_mode == 2u && nbod.picture_review == 1u && nbod.c64_photo_pc == 12u);
    assert(nbod.af_in_focus == 1u && nbod.usb_connected == 1u && nbod.standby_kept == 5u);

    /* Verify BRDC TLV */
    p = find_tlv_in_pkg(ef, Z8_DIAG_TLV_BRDC, &len);
    assert(p != NULL && len == sizeof(Z8DiagBreadcrumb) * Z8_DIAG_LANE_COUNT);
    Z8DiagBreadcrumb brdc[Z8_DIAG_LANE_COUNT];
    memcpy(brdc, p, sizeof(brdc));
    assert(brdc[Z8_DIAG_LANE_PB_DECODE].stage == 1u && brdc[Z8_DIAG_LANE_PB_DECODE].arg0 == 77u);

    /* Verify 'MFBX' Z8DiagDetSnap inside EVB[0] */
    assert(hdr.evb_count == 1u);
    Z8DiagEvB evb0;
    memcpy(&evb0, ef->data + hdr.evb_offset, sizeof(evb0));
    assert(evb0.err_code == PBF_MULTI_FACE && evb0.subcode == Z8_DIAG_DET_SUB_INTRUSION_OUTER);
    Z8DiagEnrDetail ed;
    memcpy(&ed, evb0.detail, sizeof(ed));
    Z8DiagDetSnap ds;
    memcpy(&ds, ed.pbf_diag, sizeof(ds));
    assert(ds.magic == Z8_DIAG_DET_SNAP_MAGIC && ds.sub_reason == Z8_DIAG_DET_SUB_INTRUSION_OUTER);
    assert(ds.npu_n == 1u && ds.cpu_n == 2u && ds.filtered_fp_n == 1u && ds.orient == 6u);
    assert(ds.latched_box.x == 98 && ds.boxes[0].x == 100 && ds.boxes[1].x == 320);

    env_free(e);
    free(e);
    printf("[PASS] test_phase11_card_ecfg_nbod_mfbx\n");
}

static void test_phase11_stalls_cpu2_watchdog_and_prev_crash(void) {
    TestEnv *e = calloc(1, sizeof(TestEnv));
    assert(e != NULL);
    env_init(e);

    /* 1. Boot, begin high-risk FACE_START op (writes LAST_OP.BIN with in_progress=1) */
    e->now_us = 2000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    z8_diag_worker_tick('A', 2000000ULL); /* seeds baselines + cpu2_last_alive_us */
    z8_diag_last_op_begin('A', Z8_DIAG_OP_FACE_START, 1u, 99u, 2u, 2500000ULL);
    VfsFile *lop = vfs_find(e, "A:\\FWEXT\\DIAG\\LAST_OP.BIN");
    assert(lop != NULL && lop->size == sizeof(Z8DiagLastOp));

    /* 2. Test HDA1 (6s), PB_DECODE (6s), CORE2 (2s) immediate stall flushes */
    e->hda1.queue_depth = 2u;
    e->hda1.completed_total = 5u;
    e->pb_io_inflight = 1u;
    e->rg45.c2_active_slot35_seq = 123u;
    e->now_us = 3000000ULL;
    z8_diag_worker_tick('A', 3000000ULL);
    e->now_us = 5100000ULL; /* +2.1s -> CORE2 stall fires immediately! */
    z8_diag_worker_tick('A', 5100000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) != 0u);
    uint32_t d0 = e->anchor.err_dumps_total;
    z8_diag_worker_tick('A', 5200000ULL);
    assert(e->anchor.err_dumps_total == d0 + 1u);

    e->now_us = 9100000ULL; /* +6.1s -> HDA1 & PB_DECODE stalls fire */
    z8_diag_worker_tick('A', 9100000ULL);
    assert((e->anchor.flush_req_mask & Z8_DIAG_FREQ_STALL) != 0u);

    /* 3. CPU2 Cross-Thread Watchdog: CSL1.lock==1 skips crash log; lock==0 writes CPU2_HUNG */
    e->csl1[18] = 1u; /* CSL1.lock busy */
    z8_diag_pb_check_cpu2_stall(9100000ULL + 9000000ULL);
    assert(e->crash_log_calls == 0u);
    e->anchor.cpu2_stall_reported = 0u;
    e->csl1[18] = 0u; /* CSL1.lock free */
    z8_diag_pb_check_cpu2_stall(9100000ULL + 9000000ULL);
    assert(e->crash_log_calls == 1u && strcmp(e->last_crash_reason, "CPU2_HUNG") == 0);

    /* 4. Simulate total hard freeze + battery pull (SESS remains OPEN, LAST_OP has in_progress=1) */
    simulate_cold_power_cycle(e);
    e->now_us = 1000000ULL;
    z8_diag_on_boot_card_ready('A', e->now_us);
    assert(e->anchor.boot_kind == Z8_DIAG_BOOT_COLD_ABNORMAL);
    assert(e->anchor.err_dumps_total == 1u);
    uint32_t pslot = e->anchor.last_err_slot;
    char epath[32];
    snprintf(epath, sizeof(epath), "A:\\FWEXT\\DIAG\\ERR_%u.BIN", pslot);
    VfsFile *pm = vfs_find(e, epath);
    assert(pm != NULL);
    Z8DiagErrHeader phdr;
    memcpy(&phdr, pm->data, sizeof(phdr));
    assert(phdr.trigger_kind == Z8_DIAG_TRIG_PREV_CRASH);
    assert(phdr.payload_crc32 == host_crc32(pm->data + 16u, pm->size - 16u));
    uint16_t plen = 0u;
    const uint8_t *pp = find_tlv_in_pkg(pm, Z8_DIAG_TLV_PCRS, &plen);
    assert(pp != NULL && plen == sizeof(Z8DiagTlvPcrs));
    Z8DiagTlvPcrs pcrs;
    memcpy(&pcrs, pp, sizeof(pcrs));
    assert(pcrs.prev_sess.magic == Z8_DIAG_SESS_MAGIC && pcrs.prev_sess.state == Z8_DIAG_SESS_OPEN);
    assert(pcrs.last_op.magic == Z8_DIAG_LAST_OP_MAGIC && pcrs.last_op.op_id == Z8_DIAG_OP_FACE_START);
    assert(pcrs.last_op.in_progress == 1u && pcrs.last_op.arg0 == 99u && pcrs.last_op.arg1 == 2u);

    env_free(e);
    free(e);
    printf("[PASS] test_phase11_stalls_cpu2_watchdog_and_prev_crash\n");
}

int main(void) {
    test_early_drain_oom_and_safeflag();
    test_session_4rows_and_corrupt_crc();
    test_dedup_and_origin_vs_fail();
    test_err_rotation_tmp_recovery_and_shortcodes();
    test_privacy_whitelist_and_dcf_scrub();
    test_post_save_heal_and_1hz_poll_stalls();
    test_concurrency_and_busy_drops();
    test_phase11_card_ecfg_nbod_mfbx();
    test_phase11_stalls_cpu2_watchdog_and_prev_crash();
    printf("ALL 04.71.d1 PHASE 1.1 HOST TESTS PASSED!\n");
    return 0;
}
