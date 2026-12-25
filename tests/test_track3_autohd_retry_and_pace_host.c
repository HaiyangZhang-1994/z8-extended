/* SPDX-License-Identifier: GPL-3.0-only
 * Track 3 (AutoHD-480-30Hz) Comprehensive Host Verification Suite.
 *
 * Tests the REAL production Track 3 z8_m1_u384_arm64.c + REAL z8_auto_hd_decode.c
 * + REAL RG45 z8_ai_res_guard.h under BOTH:
 *   1. -fsanitize=address,undefined -fno-sanitize-recover=all
 *   2. -fsanitize=thread (TSan)
 *
 * Test A: G05 73.05 Hz 60s simulation
 *   - Reproduces 73.05 Hz Layer 0 write windows (period 13,689 us, odd seqlock window
 *     3,473 us = 25.37% duty matching real G05 171/674 = 25.37% fake tears).
 *   - Verifies auto_hd_tear_skips drops from 25.4% (171/674) to < 0.5%, with
 *     ahd1.l0_strip_retry_cnt accurately incrementing and 0 >20ms spikes.
 *
 * Test B: 5,000-iteration concurrent Active 30 Hz vs Async 8-15 Hz Stock Slot 31/32 stress
 *   - Real 2-thread pthread stress: Active worker calls z8_m1_u384_active_tick() for
 *     5,000 frames while Stock AF thread fires async pb_m1_on_submit(31/32) +
 *     pb_m1_on_complete() at randomized 8-15 Hz.
 *   - Verifies RG45 quarantine triggers == 0, concurrent Core 2 overlap errors == 0,
 *     effective inference throughput >= 28.0 Hz, and T3.3 stock-on-stock quarantine
 *     compatibility preserved.
 *
 * Test C: Lossless Scheme A Slot 29 recovery at arbitrary mid-cycle states
 *   - Synthesizes real 1,042,864 B Vehicle QDATA (exact IEEE CRC32 0xFD956B23) and
 *     1,083,248 B Animal QDATA (exact IEEE CRC32 0xF956EE21) with all 6 stock
 *     NeuPro-S registries (magic 0x5AA5A55A, pre[14] == 0).
 *   - Triggers stage=0, Auto->People, Auto->Birds, Auto->Off, and SAFE.FLAG (both
 *     safe_bypass register and A:\SAFE.FLAG file) at arbitrary mid-cycle states
 *     (post-commit idle, mid-active-inference, mid-stock-async, post-COPY_DONE).
 *   - Verifies veh_crc32 == 0xFD956B23, ani_crc32 == 0xF956EE21, all 6 stock
 *     registries 100% restored, g_cdnn_inited cleared & Slot 29 completed every time.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "z8_ai_hub_abi.h"
#include "z8_ai_res_guard.h"
#include "z8_async_af_telem.h"
#include "z8_auto_hd_decode.h"
#include "z8_m1_u384_arm64.h"

/* Required globals for Z8_CONC_HOST_TEST in z8_ai_res_guard.h */
Z8AiResGuardState *z8_ai_rg_host_ptr = NULL;
void (*z8_conc_inject_hook_fn)(uint32_t point_id, uint32_t arg0, uint32_t arg1) = NULL;

/* ============================================================================
 * 1. IEEE-802.3 CRC32 + Exact 4-Byte Forging Helper for Authentic Stock QDATA
 * ============================================================================ */

static uint32_t host_crc32_raw(uint32_t crc, const uint8_t *buf, uint32_t len, int mask_hdr) {
    for (uint32_t i = 0u; i < len; ++i) {
        uint8_t b = (mask_hdr && i >= 0x10u && i < 0x14u) ? 0u : buf[i];
        crc ^= (uint32_t)b;
        for (uint32_t k = 0u; k < 8u; ++k) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return crc;
}

static uint32_t host_crc32(const uint8_t *buf, uint32_t len) {
    return ~host_crc32_raw(0xFFFFFFFFu, buf, len, 0);
}

/* Patch 4 bytes at buf[len - 4 .. len - 1] so host_crc32(buf, len) == target_crc exactly.
 * Uses GF(2) inverse of 32 steps of reflected CRC32 polynomial 0xEDB88320 (reverse poly 0xDB710641). */
static void host_forge_crc32_tail(uint8_t *buf, uint32_t len, uint32_t target_crc) {
    assert(len >= 8u);
    uint32_t prefix_crc = host_crc32_raw(0xFFFFFFFFu, buf, len - 4u, 0);
    uint32_t want_state = ~target_crc;
    /* Step backwards 32 bits from want_state to find the 32-bit value XORed into prefix_crc */
    uint32_t inv = want_state;
    for (int i = 0; i < 32; ++i) {
        if (inv & 0x80000000u) {
            inv = ((inv ^ 0xEDB88320u) << 1) | 1u;
        } else {
            inv <<= 1;
        }
    }
    uint32_t patch = prefix_crc ^ inv;
    buf[len - 4u] = (uint8_t)(patch & 0xFFu);
    buf[len - 3u] = (uint8_t)((patch >> 8) & 0xFFu);
    buf[len - 2u] = (uint8_t)((patch >> 16) & 0xFFu);
    buf[len - 1u] = (uint8_t)((patch >> 24) & 0xFFu);
    assert(host_crc32(buf, len) == target_crc);
}

static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0])
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void wr_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

/* Build authentic factory Stock Vehicle (1,042,864 B, CRC32 0xFD956B23) or
 * Stock Animal (1,083,248 B, CRC32 0xF956EE21) ROM QDATA with all 6 registries. */
static uint8_t *build_stock_rom_qdata(int is_animal) {
    uint32_t len = is_animal ? Z8_C2_STOCK_ANI_BYTES : Z8_C2_STOCK_VEH_BYTES;
    uint32_t crc = is_animal ? Z8_C2_STOCK_ANI_CRC32 : Z8_C2_STOCK_VEH_CRC32;
    uint8_t *buf = (uint8_t *)calloc(1u, len);
    assert(buf != NULL);

    /* Deterministic non-zero fill */
    for (uint32_t i = 0x50u; i < len - 4u; ++i) {
        buf[i] = (uint8_t)((i * 131u + (is_animal ? 0x5Au : 0xA5u)) & 0xFFu);
    }

    /* 64-byte QData v9 header: version=9, "XM6NeuPro\0" */
    wr_u32_le(buf + 0x00u, 9u);
    wr_u32_le(buf + 0x04u, 0x4E364D58u);
    wr_u32_le(buf + 0x08u, 0x72507565u);
    wr_u32_le(buf + 0x0Cu, 0x0000006Fu);

    uint32_t graph_sz = 0x4000u;
    uint32_t data_sz  = len - 0x40u - graph_sz;
    wr_u32_le(buf + 0x40u, graph_sz);
    wr_u32_le(buf + 0x44u, data_sz);

    uint32_t offs[3];
    if (is_animal) {
        offs[0] = Z8_C2_ANI_REG0_OFF;
        offs[1] = Z8_C2_ANI_REG1_OFF;
        offs[2] = Z8_C2_ANI_REG2_OFF;
    } else {
        offs[0] = Z8_C2_VEH_REG0_OFF;
        offs[1] = Z8_C2_VEH_REG1_OFF;
        offs[2] = Z8_C2_VEH_REG2_OFF;
    }
    for (int r = 0; r < 3; ++r) {
        memset(buf + offs[r], 0, 0x40u);
        wr_u32_le(buf + offs[r] + 0x00u, (uint32_t)(0x100u + r));
        wr_u32_le(buf + offs[r] + 0x38u, 0u); /* pre[14] == 0 (unrelocated!) */
        wr_u32_le(buf + offs[r] + 0x3Cu, Z8_M1_NEUPRO_MAGIC);
    }

    host_forge_crc32_tail(buf, len, crc);
    return buf;
}

/* Build authentic v5 Mode 3 480x320 M1U480.BIN bundle (header + payload with valid CRC32s) */
static uint8_t *build_m1u480_v5_bundle(uint32_t *out_len) {
    uint32_t tot = 65536u + 1024u;
    uint8_t *b = (uint8_t *)calloc(1u, tot);
    assert(b != NULL);

    for (uint32_t i = Z8_M1_HDR_BYTES; i < tot; ++i) {
        b[i] = (uint8_t)((i * 73u + 0x3Cu) & 0xFFu);
    }
    uint32_t pay_crc = host_crc32(b + Z8_M1_HDR_BYTES, tot - Z8_M1_HDR_BYTES);

    wr_u32_le(b + 0x00u, Z8_M1_BUNDLE_MAGIC); /* 'M1U3' */
    wr_u32_le(b + 0x04u, 5u);                 /* v5 Mode 3 HD */
    wr_u32_le(b + 0x08u, Z8_M1_HDR_BYTES);
    wr_u32_le(b + 0x0Cu, tot);
    wr_u32_le(b + 0x14u, pay_crc);
    wr_u32_le(b + 0x18u, Z8_M1_NUM_REGS);     /* 5 regs */
    wr_u16_le(b + 0x28u, 480u);               /* in_w = 480 */
    wr_u16_le(b + 0x2Au, 320u);               /* in_h = 320 */
    /* IEEE-754 float32 scale = 0.00390625f (1/256 -> 0x3B800000) */
    wr_u32_le(b + 0x44u, 0x3B800000u);        /* fine_scale */
    wr_u32_le(b + 0x48u, 0x3B800000u);        /* coarse_scale */
    wr_u32_le(b + 0x64u, 0x00180000u);        /* peak arena = 1.5 MiB */
    wr_u32_le(b + 0x78u, 0x00010000u);        /* off_coarse in arena */
    wr_u32_le(b + 0x7Cu, 0x00020000u);        /* off_fine   in arena */

    uint32_t hdr_crc = ~host_crc32_raw(0xFFFFFFFFu, b, Z8_M1_HDR_BYTES, 1);
    wr_u32_le(b + 0x10u, hdr_crc);

    *out_len = tot;
    return b;
}

/* ============================================================================
 * 2. Simulated Z8 Core 2, Layer 0 Seqlock (73.05 Hz) & Virtual File System
 * ============================================================================ */

#define SIM_DSP_POOL_BYTES     (24u * 1024u * 1024u) /* 24 MiB simulated dsp_pool */
#define SIM_GPRIV_OFF          0x01200000u           /* g_pPrivate inside dsp_pool */
#define SIM_GPRIV_BYTES        0x00400000u           /* 4 MiB (>= 0x384D00) */
#define SIM_S29_PARAM_OFF      0x00100000u           /* Slot 29 in_param inside dsp_pool */
#define SIM_STOCK_IMG_OFF      0x00200000u           /* 384x256 stock img */
#define SIM_VFS_MAX_FILES      16
#define SIM_VFS_MAX_FDS        16

typedef struct sim_vfs_file {
    char     path[64];
    uint8_t *data;
    uint32_t len;
    int      present;
} sim_vfs_file_t;

typedef struct sim_vfs_fd {
    int      in_use;
    int      file_idx;
    uint32_t pos;
} sim_vfs_fd_t;

typedef struct sim_env {
    pthread_mutex_t mu;
    uint64_t        sim_now_us;

    /* Simulated hardware blocks */
    uint8_t               *dsp_pool;
    uint8_t               *rom_veh;
    uint8_t               *rom_ani;
    uint8_t               *m1u480_bin;
    uint32_t               m1u480_len;
    uint8_t                mgr[2048];
    uint64_t               stock_in_param[4];
    uint8_t                stock_out_ani_param[32];
    uint8_t                stock_out_veh_param[32];
    Z8Elf2OutBox           stock_ani_boxes[16];
    Z8Elf2OutBox           stock_veh_boxes[16];

    Z8AiHubState           hub;
    Z8AiResGuardState      rg;
    Z8M1U384ArmState       m1_st;
    Z8Core2LoaderExtTelem  c2_ext;
    z8_async_af_telem_t    asy;
    z8_ahd1_ring_t         ahd1;
    Z8M1Arm64HostOps       ops;

    /* VFS */
    sim_vfs_file_t         files[SIM_VFS_MAX_FILES];
    sim_vfs_fd_t           fds[SIM_VFS_MAX_FDS];
    uint32_t               reload_epoch;
    char                   reload_name[24];

    /* Control registers (atomic for TSan-clean concurrent mutation) */
    uint32_t               safe_bypass;
    uint32_t               subj_mode;

    /* Layer 0 73.05 Hz seqlock model */
    uint32_t               l0_period_us;      /* 13,689 us = 73.05 Hz */
    uint32_t               l0_odd_window_us;  /* 3,473 us = 25.37% duty */
    uint32_t               strip_copy_us;     /* 61 us/strip (~2,440 us / 40 strips) */
    uint32_t               neon_conv_us;      /* 23 us/strip (~920 us / 40 strips) */
    uint32_t               neon_burst_us;     /* 9 us/strip (~360 us / 40 strips) */
    uint32_t               c2_infer_us;       /* 26,000 us */
    uint32_t               c2_ping_us;        /* 210 us */
    uint32_t               c2_slot29_us;      /* 21,880 us */
    uint32_t               decode_sim_us;     /* 1,460 us */
    int                    l0_enabled;
    int                    real_concurrency_yields; /* 1 during Test B pthread stress */

    /* Hardware concurrency overlap detector */
    uint32_t               c2_hw_busy;
    uint32_t               overlap_errors;
    int                    slot29_fault;
    uint32_t               slot29_exec_count;
    uint32_t               slot29_saw_ginit_zero;
    uint32_t               slot29_pre_veh_crc;
    uint32_t               slot29_pre_ani_crc;
    int                    slot29_pre_regs_ok;

    /* Mid-inference hook for Test C mid-cycle triggers */
    void                 (*mid_s36_hook)(struct sim_env *env);

    /* Tracked heap allocations for clean teardown under ASan */
    void                  *allocs[64];
    uint32_t               n_allocs;
} sim_env_t;

static uint64_t sim_now(sim_env_t *e) {
    pthread_mutex_lock(&e->mu);
    uint64_t t = e->sim_now_us;
    pthread_mutex_unlock(&e->mu);
    return t;
}

static void sim_advance_us(sim_env_t *e, uint64_t dt) {
    pthread_mutex_lock(&e->mu);
    e->sim_now_us += dt;
    pthread_mutex_unlock(&e->mu);
}

static uint64_t op_now_us(void *u) {
    return sim_now((sim_env_t *)u);
}

static void sim_vfs_put(sim_env_t *e, const char *path, const void *data, uint32_t len) {
    pthread_mutex_lock(&e->mu);
    int slot = -1;
    for (int i = 0; i < SIM_VFS_MAX_FILES; ++i) {
        if (e->files[i].present && strcmp(e->files[i].path, path) == 0) {
            slot = i;
            break;
        }
        if (!e->files[i].present && slot < 0) slot = i;
    }
    assert(slot >= 0);
    free(e->files[slot].data);
    e->files[slot].data = (uint8_t *)malloc(len ? len : 1u);
    assert(e->files[slot].data != NULL);
    if (len) memcpy(e->files[slot].data, data, len);
    strncpy(e->files[slot].path, path, sizeof(e->files[slot].path) - 1u);
    e->files[slot].path[sizeof(e->files[slot].path) - 1u] = '\0';
    e->files[slot].len = len;
    e->files[slot].present = 1;
    pthread_mutex_unlock(&e->mu);
}

static void sim_vfs_del(sim_env_t *e, const char *path) {
    pthread_mutex_lock(&e->mu);
    for (int i = 0; i < SIM_VFS_MAX_FILES; ++i) {
        if (e->files[i].present && strcmp(e->files[i].path, path) == 0) {
            free(e->files[i].data);
            e->files[i].data = NULL;
            e->files[i].len = 0u;
            e->files[i].present = 0;
        }
    }
    pthread_mutex_unlock(&e->mu);
}

static void sim_trigger_reload(sim_env_t *e, const char *name) {
    pthread_mutex_lock(&e->mu);
    e->reload_epoch++;
    strncpy(e->reload_name, name, sizeof(e->reload_name) - 1u);
    e->reload_name[sizeof(e->reload_name) - 1u] = '\0';
    pthread_mutex_unlock(&e->mu);
}

static int32_t op_card_open(void *u, const char *path) {
    sim_env_t *e = (sim_env_t *)u;
    pthread_mutex_lock(&e->mu);
    int fi = -1;
    for (int i = 0; i < SIM_VFS_MAX_FILES; ++i) {
        if (e->files[i].present && strcmp(e->files[i].path, path) == 0) {
            fi = i;
            break;
        }
    }
    if (fi < 0) {
        pthread_mutex_unlock(&e->mu);
        return -1;
    }
    int fd = -1;
    for (int i = 0; i < SIM_VFS_MAX_FDS; ++i) {
        if (!e->fds[i].in_use) {
            e->fds[i].in_use = 1;
            e->fds[i].file_idx = fi;
            e->fds[i].pos = 0u;
            fd = i;
            break;
        }
    }
    pthread_mutex_unlock(&e->mu);
    return (int32_t)fd;
}

static uint32_t op_card_read(void *u, int32_t fd, void *dst, uint32_t n, uint32_t *got) {
    sim_env_t *e = (sim_env_t *)u;
    pthread_mutex_lock(&e->mu);
    if (fd < 0 || fd >= SIM_VFS_MAX_FDS || !e->fds[fd].in_use) {
        pthread_mutex_unlock(&e->mu);
        *got = 0u;
        return 1u;
    }
    sim_vfs_file_t *f = &e->files[e->fds[fd].file_idx];
    uint32_t rem = (e->fds[fd].pos < f->len) ? (f->len - e->fds[fd].pos) : 0u;
    uint32_t take = (n < rem) ? n : rem;
    if (take) memcpy(dst, f->data + e->fds[fd].pos, take);
    e->fds[fd].pos += take;
    *got = take;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static uint32_t op_card_close(void *u, int32_t fd) {
    sim_env_t *e = (sim_env_t *)u;
    pthread_mutex_lock(&e->mu);
    if (fd >= 0 && fd < SIM_VFS_MAX_FDS) e->fds[fd].in_use = 0;
    pthread_mutex_unlock(&e->mu);
    return 0u;
}

static void op_cache_noop(void *u, void *addr, uint32_t bytes) {
    (void)u; (void)addr; (void)bytes;
}

static void *op_heap_alloc(void *u, uint32_t bytes) {
    sim_env_t *e = (sim_env_t *)u;
    void *p = calloc(1u, bytes);
    pthread_mutex_lock(&e->mu);
    if (p && e->n_allocs < 64u) e->allocs[e->n_allocs++] = p;
    pthread_mutex_unlock(&e->mu);
    return p;
}

static void op_heap_free(void *u, void *ptr) {
    sim_env_t *e = (sim_env_t *)u;
    pthread_mutex_lock(&e->mu);
    for (uint32_t i = 0u; i < e->n_allocs; ++i) {
        if (e->allocs[i] == ptr) {
            e->allocs[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&e->mu);
    free(ptr);
}

static int op_arm_to_dsp32(void *u, uint64_t arm_va, uint32_t span, uint32_t *out_dsp) {
    (void)u;
    if (arm_va == 0u || span < 64u) return 0;
    /* Deterministic non-zero DSP32 mapping in >= 0x40000000 */
    *out_dsp = 0x41000000u + (uint32_t)((arm_va & 0x00FFFFFFu));
    return 1;
}

static int op_is_safe_bypass(void *u) {
    sim_env_t *e = (sim_env_t *)u;
    return (__atomic_load_n(&e->safe_bypass, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

static uint64_t op_get_dsp_pool(void *u) {
    sim_env_t *e = (sim_env_t *)u;
    return (uint64_t)(uintptr_t)e->dsp_pool;
}

static uint8_t *op_get_mgr_base(void *u) {
    sim_env_t *e = (sim_env_t *)u;
    return e->mgr;
}

static uint32_t op_get_subj_mode(void *u) {
    sim_env_t *e = (sim_env_t *)u;
    return __atomic_load_n(&e->subj_mode, __ATOMIC_ACQUIRE);
}

static const uint8_t *op_get_rom_veh(void *u, uint32_t *out_bytes, uint32_t *out_crc32) {
    sim_env_t *e = (sim_env_t *)u;
    *out_bytes = Z8_C2_STOCK_VEH_BYTES;
    *out_crc32 = Z8_C2_STOCK_VEH_CRC32;
    return e->rom_veh;
}

static const uint8_t *op_get_rom_ani(void *u, uint32_t *out_bytes, uint32_t *out_crc32) {
    sim_env_t *e = (sim_env_t *)u;
    *out_bytes = Z8_C2_STOCK_ANI_BYTES;
    *out_crc32 = Z8_C2_STOCK_ANI_CRC32;
    return e->rom_ani;
}

static uint32_t op_req_reload_epoch(void *u, char *out_drive, char *out_name, uint32_t cap) {
    sim_env_t *e = (sim_env_t *)u;
    pthread_mutex_lock(&e->mu);
    uint32_t ep = e->reload_epoch;
    if (out_drive) *out_drive = 'A';
    if (out_name && cap > 0u) {
        strncpy(out_name, e->reload_name, cap - 1u);
        out_name[cap - 1u] = '\0';
    }
    pthread_mutex_unlock(&e->mu);
    return ep;
}

/* Compute exact Layer 0 seqlock state at virtual time t_us:
 * Every period_us (13,689 us = 73.05 Hz):
 *   - phase in [0, odd_window_us): writer active -> ODD seqlock (2*k + 1)
 *   - phase in [odd_window_us, period_us): stable even frame -> EVEN seqlock (2*k + 2) */
static uint32_t sim_l0_seq_at(const sim_env_t *e, uint64_t t_us) {
    uint64_t frame_idx = t_us / (uint64_t)e->l0_period_us;
    uint32_t phase     = (uint32_t)(t_us % (uint64_t)e->l0_period_us);
    if (phase < e->l0_odd_window_us) {
        return (uint32_t)(frame_idx * 2u + 1u); /* ODD: write window! */
    }
    return (uint32_t)(frame_idx * 2u + 2u);     /* EVEN: stable frame */
}

static int op_snapshot_l0(void *u, uint32_t *out_seq, uint32_t *out_w, uint32_t *out_h,
                          uint32_t *out_cv_fid, int32_t *out_cv_w, int32_t *out_cv_h) {
    sim_env_t *e = (sim_env_t *)u;
    if (!e->l0_enabled) return 0;
    uint64_t now = sim_now(e);
    uint32_t s = sim_l0_seq_at(e, now);
    if ((s & 1u) != 0u) {
        /* Transient odd seqlock -> fp_snapshot_l0_tap returns 0! */
        return 0;
    }
    if (out_seq)    *out_seq    = s;
    if (out_w)      *out_w      = 1024u;
    if (out_h)      *out_h      = 682u;
    if (out_cv_fid) *out_cv_fid = s >> 1;
    if (out_cv_w)   *out_cv_w   = 384;
    if (out_cv_h)   *out_cv_h   = 256;
    return 1;
}

static int op_copy_strip_nv12_hd(void *u, uint32_t expect_tap_seq,
                                 int32_t src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
                                 uint32_t dst_w, uint32_t dst_h,
                                 int32_t strip_y0, int32_t strip_h,
                                 uint8_t *out_y, uint8_t *out_uv, uint32_t *out_hold_us) {
    sim_env_t *e = (sim_env_t *)u;
    (void)src_x0; (void)src_y0; (void)src_w; (void)src_h; (void)dst_h;
    uint64_t t0 = sim_now(e);
    if (sim_l0_seq_at(e, t0) != expect_tap_seq) return 0;

    /* Fill deterministic NV12 pixels */
    memset(out_y, (uint8_t)(0x40 + (strip_y0 & 0x3F)), (size_t)dst_w * (size_t)strip_h);
    memset(out_uv, 0x80, (size_t)dst_w * (size_t)(strip_h >> 1));

    sim_advance_us(e, e->strip_copy_us);
    uint64_t t1 = sim_now(e);
    if (out_hold_us) *out_hold_us = e->strip_copy_us - 10u;

    /* Exact match to z8_fp_bird_copy_strip_nv12_hd: fails if L0 flipped mid-strip! */
    return (sim_l0_seq_at(e, t1) == expect_tap_seq) ? 1 : 0;
}

static void op_nv12_to_bgr_neon(void *u, const uint8_t *y_strip, const uint8_t *uv_strip,
                                uint32_t w, uint32_t h,
                                uint8_t *dst_b, uint8_t *dst_g, uint8_t *dst_r) {
    sim_env_t *e = (sim_env_t *)u;
    uint32_t n = w * h;
    memcpy(dst_b, y_strip, n);
    memcpy(dst_g, y_strip, n);
    memcpy(dst_r, y_strip, n);
    (void)uv_strip;
    sim_advance_us(e, e->neon_conv_us);
}

static void op_memcpy64_nc_neon(void *u, void *dst, const void *src, uint32_t bytes) {
    sim_env_t *e = (sim_env_t *)u;
    memcpy(dst, src, bytes);
    sim_advance_us(e, e->neon_burst_us / 3u);
}

static void op_micro_settle_us(void *u, uint32_t us) {
    sim_env_t *e = (sim_env_t *)u;
    sim_advance_us(e, us);
}

static void op_handoff_wait_step(void *u) {
    sim_env_t *e = (sim_env_t *)u;
    if (e->real_concurrency_yields) {
        struct timespec ts = { 0, 20000L }; /* 20 us real yield under TSan/ASan */
        nanosleep(&ts, NULL);
    } else {
        sched_yield();
    }
}

/* Populate synthetic 56-channel Mode 3 int16 head tensors in CDNN arena so REAL
 * z8_auto_hd_decode_56ch_i16() decodes authentic Animal & Vehicle detections! */
static void sim_write_synthetic_hd_tensors(sim_env_t *e, uint32_t seq) {
    uint64_t gpriv_va = (uint64_t)(uintptr_t)(e->dsp_pool + SIM_GPRIV_OFF);
    uint64_t arena_va = (gpriv_va + 0x18u + 63u) & ~(uint64_t)63u;
    int16_t *coarse = (int16_t *)(uintptr_t)(arena_va + 0x00010000u);
    int16_t *fine   = (int16_t *)(uintptr_t)(arena_va + 0x00020000u);

    uint32_t fw = 480u >> 4, fh = 320u >> 4; /* 30 x 20 */
    uint32_t cw = 480u >> 5, ch = 320u >> 5; /* 15 x 10 */
    uint32_t fplane = fw * fh;
    uint32_t cplane = cw * ch;

    /* Background logits = -4000 (sigmoid ~ 0.0 -> 0 background candidates) */
    for (uint32_t i = 0u; i < 56u * cplane; ++i) coarse[i] = -4000;
    for (uint32_t i = 0u; i < 56u * fplane; ++i) fine[i]   = -4000;

    /* Plant 1 strong Animal detection (ch 0..14, anchor 0, cid=2 valid on m=0,a=0) at fine cell (10, 15) */
    uint32_t af_idx = (10u + (seq & 1u)) * fw + 15u;
    fine[0u * fplane + af_idx] = 0;
    fine[1u * fplane + af_idx] = 0;
    fine[2u * fplane + af_idx] = 256;
    fine[3u * fplane + af_idx] = 256;
    fine[4u * fplane + af_idx] = 4000; /* high obj logit -> prob ~1.0 */
    fine[7u * fplane + af_idx] = 4000; /* cid=2 high logit -> cv_score=1000 */

    /* Plant 1 strong Vehicle detection (ch 30..42, anchor 0) at coarse cell (5, 7) */
    uint32_t vc_idx = 5u * cw + (7u + (seq & 1u));
    coarse[(30u + 0u) * cplane + vc_idx] = 0;
    coarse[(30u + 1u) * cplane + vc_idx] = 0;
    coarse[(30u + 2u) * cplane + vc_idx] = 256;
    coarse[(30u + 3u) * cplane + vc_idx] = 256;
    coarse[(30u + 4u) * cplane + vc_idx] = 4000; /* high obj logit */
    coarse[(30u + 5u) * cplane + vc_idx] = 4000; /* class 0 high logit -> cv_score=1000 */
}

/* Verify all 6 stock NeuPro-S registries directly in dsp_pool */
static int sim_verify_all_6_stock_regs(const uint8_t *dsp_pool) {
    const uint8_t *veh = dsp_pool + Z8_C2_STOCK_VEH_OFF;
    const uint8_t *ani = dsp_pool + Z8_C2_STOCK_ANI_OFF;
    const uint32_t voffs[3] = { Z8_C2_VEH_REG0_OFF, Z8_C2_VEH_REG1_OFF, Z8_C2_VEH_REG2_OFF };
    const uint32_t aoffs[3] = { Z8_C2_ANI_REG0_OFF, Z8_C2_ANI_REG1_OFF, Z8_C2_ANI_REG2_OFF };
    for (int i = 0; i < 3; ++i) {
        if (rd_u32_le(veh + voffs[i] + 0x3Cu) != Z8_M1_NEUPRO_MAGIC) return 0;
        if (rd_u32_le(veh + voffs[i] + 0x38u) != 0u) return 0;
        if (rd_u32_le(ani + aoffs[i] + 0x3Cu) != Z8_M1_NEUPRO_MAGIC) return 0;
        if (rd_u32_le(ani + aoffs[i] + 0x38u) != 0u) return 0;
    }
    return 1;
}

/* Simulated Core 2 Slot 36 execution (used by BOTH sync active_tick & async stock path!) */
static int sim_execute_slot36(sim_env_t *e, const Z8M1U384ModeBReq *req,
                              Z8M1U384ModeBResp *resp, uint32_t *out_us, uint32_t *out_dsp_st) {
    /* Atomic overlap detector: MUST NEVER see two overlapping Core 2 executions! */
    if (__atomic_exchange_n(&e->c2_hw_busy, 1u, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_fetch_add(&e->overlap_errors, 1u, __ATOMIC_SEQ_CST);
    }

    int is_ping = ((req->flags & Z8_M1_REQ_FLAG_PING) != 0u) ? 1 : 0;
    uint32_t dur_us = is_ping ? e->c2_ping_us : e->c2_infer_us;

    if (e->real_concurrency_yields) {
        int steps = is_ping ? 2 : 10;
        uint32_t chunk = dur_us / (uint32_t)steps;
        for (int s = 0; s < steps; ++s) {
            sim_advance_us(e, chunk);
            if (s == steps / 2 && e->mid_s36_hook) {
                e->mid_s36_hook(e);
            }
            sched_yield();
        }
    } else {
        sim_advance_us(e, dur_us / 2u);
        if (e->mid_s36_hook) {
            e->mid_s36_hook(e);
        }
        sim_advance_us(e, dur_us - (dur_us / 2u));
    }

    /* Echo Slot 36 header (preserving resp->dual on PING, matching real XM6 Slot 36!) */
    resp->magic        = Z8_M1_RESP_MAGIC;
    resp->version      = Z8_M1_ABI_VERSION;
    resp->status       = 0u;
    resp->seq          = req->seq;
    resp->neupro_rc    = 0u;
    resp->step_stage   = is_ping ? 1u : 5u;
    resp->g_private_va = 0x42200000u;

    if (!is_ping) {
        sim_write_synthetic_hd_tensors(e, req->seq);
        /* Also account realistic ARM64 decode duration */
        sim_advance_us(e, e->decode_sim_us);
    }

    __atomic_store_n(&e->c2_hw_busy, 0u, __ATOMIC_SEQ_CST);
    if (out_us) *out_us = dur_us;
    if (out_dsp_st) *out_dsp_st = 0u;
    return 0;
}

/* Simulated Core 2 Slot 29 recovery execution */
static int sim_execute_slot29(sim_env_t *e, uint64_t s29_in, uint32_t *out_us, uint32_t *out_dsp_st) {
    if (__atomic_exchange_n(&e->c2_hw_busy, 1u, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_fetch_add(&e->overlap_errors, 1u, __ATOMIC_SEQ_CST);
    }
    assert(s29_in == (uint64_t)(uintptr_t)(e->dsp_pool + SIM_S29_PARAM_OFF));

    /* Verify g_cdnn_inited was cleared to 0 and QDATA + 6 registries are pristine */
    volatile uint8_t *ginit = e->dsp_pool + Z8_C2_ELF2_CDNN_INIT_OFF;
    e->slot29_saw_ginit_zero = (*ginit == 0u) ? 1u : 0u;
    e->slot29_pre_veh_crc    = host_crc32(e->dsp_pool + Z8_C2_STOCK_VEH_OFF, Z8_C2_STOCK_VEH_BYTES);
    e->slot29_pre_ani_crc    = host_crc32(e->dsp_pool + Z8_C2_STOCK_ANI_OFF, Z8_C2_STOCK_ANI_BYTES);
    e->slot29_pre_regs_ok    = sim_verify_all_6_stock_regs(e->dsp_pool);

    sim_advance_us(e, e->c2_slot29_us);
    *ginit = 1u; /* Core 2 marks CDNN initialized */
    e->slot29_exec_count++;

    __atomic_store_n(&e->c2_hw_busy, 0u, __ATOMIC_SEQ_CST);
    if (out_us) *out_us = e->c2_slot29_us;
    if (out_dsp_st) *out_dsp_st = 0u;
    return 0;
}

static int op_submit_slot36_sync(void *u, uint32_t req_dsp, uint32_t resp_dsp,
                                 void *req_arm, void *resp_arm,
                                 uint32_t *out_us, uint32_t *out_dsp_st) {
    (void)req_dsp; (void)resp_dsp;
    return sim_execute_slot36((sim_env_t *)u, (const Z8M1U384ModeBReq *)req_arm,
                              (Z8M1U384ModeBResp *)resp_arm, out_us, out_dsp_st);
}

static int op_submit_slot29_sync(void *u, uint64_t s29_in, uint32_t *out_us, uint32_t *out_dsp_st) {
    sim_env_t *e = (sim_env_t *)u;
    if (e->slot29_fault) {
        if (e->slot29_fault == -15) *out_dsp_st = 0x42u;
        return e->slot29_fault;
    }
    return sim_execute_slot29(e, s29_in, out_us, out_dsp_st);
}

static void sim_env_init(sim_env_t *e) {
    memset(e, 0, sizeof(*e));
    pthread_mutex_init(&e->mu, NULL);

    e->dsp_pool   = (uint8_t *)calloc(1u, SIM_DSP_POOL_BYTES);
    e->rom_veh    = build_stock_rom_qdata(0);
    e->rom_ani    = build_stock_rom_qdata(1);
    e->m1u480_bin = build_m1u480_v5_bundle(&e->m1u480_len);
    assert(e->dsp_pool && e->rom_veh && e->rom_ani && e->m1u480_bin);

    /* Start with factory stock Vehicle & Animal QDATA in dsp_pool + g_cdnn_inited = 1 */
    memcpy(e->dsp_pool + Z8_C2_STOCK_VEH_OFF, e->rom_veh, Z8_C2_STOCK_VEH_BYTES);
    memcpy(e->dsp_pool + Z8_C2_STOCK_ANI_OFF, e->rom_ani, Z8_C2_STOCK_ANI_BYTES);
    e->dsp_pool[Z8_C2_ELF2_CDNN_INIT_OFF] = 1u;

    /* Populate factory Slot 29 in_param struct at dsp_pool + SIM_S29_PARAM_OFF */
    uint8_t *s29 = e->dsp_pool + SIM_S29_PARAM_OFF;
    wr_u32_le(s29 + 0x00u, Z8_C2_SLOT29_MAGIC_SIZE);
    uint64_t veh_va   = (uint64_t)(uintptr_t)(e->dsp_pool + Z8_C2_STOCK_VEH_OFF);
    uint64_t ani_va   = (uint64_t)(uintptr_t)(e->dsp_pool + Z8_C2_STOCK_ANI_OFF);
    uint64_t gpriv_va = (uint64_t)(uintptr_t)(e->dsp_pool + SIM_GPRIV_OFF);
    memcpy(s29 + 0x08u, &veh_va, 8u);
    wr_u32_le(s29 + 0x10u, Z8_C2_STOCK_VEH_BYTES);
    memcpy(s29 + 0x18u, &ani_va, 8u);
    wr_u32_le(s29 + 0x20u, Z8_C2_STOCK_ANI_BYTES);
    memcpy(s29 + 0x38u, &gpriv_va, 8u);
    wr_u32_le(s29 + 0x40u, SIM_GPRIV_BYTES);

    /* Core 2 manager struct */
    uint64_t s29_va = (uint64_t)(uintptr_t)s29;
    memcpy(e->mgr + 0x00u, &s29_va, 8u);
    e->stock_in_param[0] = (uint64_t)(uintptr_t)(e->dsp_pool + SIM_STOCK_IMG_OFF);
    uint64_t ani_boxes_va = (uint64_t)(uintptr_t)e->stock_ani_boxes;
    uint64_t veh_boxes_va = (uint64_t)(uintptr_t)e->stock_veh_boxes;
    memcpy(e->stock_out_ani_param + 0x08u, &ani_boxes_va, 8u);
    memcpy(e->stock_out_veh_param + 0x08u, &veh_boxes_va, 8u);
    uint64_t ani_op_va = (uint64_t)(uintptr_t)e->stock_out_ani_param;
    uint64_t veh_op_va = (uint64_t)(uintptr_t)e->stock_out_veh_param;
    memcpy(e->mgr + 1040u, &ani_op_va, 8u);
    memcpy(e->mgr + 1496u, &veh_op_va, 8u);

    /* Init AIH1, RG45, ASY1, AHD1 */
    e->hub.magic        = Z8_AI_HUB_MAGIC;
    e->hub.version      = Z8_AI_HUB_VERSION;
    e->hub.loader_state = Z8_AI_LDR_IDLE;
    z8_ai_rg_host_ptr   = &e->rg;
    z8_ai_rg_reset_all(&e->rg);
    e->asy.magic   = Z8_ASY1_MAGIC;
    e->asy.version = Z8_ASY1_VERSION;
    e->ahd1.magic   = Z8_AHD1_MAGIC;
    e->ahd1.version = Z8_AHD1_VERSION;

    /* Silicon-accurate G05 timing defaults */
    e->l0_period_us     = 13689u; /* 73.05 Hz */
    e->l0_odd_window_us = 3473u;  /* 25.37% odd seqlock duty (matching 171/674 = 25.37%) */
    e->strip_copy_us    = 61u;    /* 40 strips * 61 us = 2,440 us */
    e->neon_conv_us     = 23u;    /* 40 strips * 23 us = 920 us */
    e->neon_burst_us    = 9u;     /* 40 strips * 9 us  = 360 us */
    e->c2_infer_us      = 26000u; /* 26.0 ms Core 2 M1U480 */
    e->c2_ping_us       = 210u;   /* 0.21 ms Slot 36 PING */
    e->c2_slot29_us     = 21880u; /* 21.88 ms recovery Slot 29 */
    e->decode_sim_us    = 1460u;  /* 1.46 ms ARM64 56ch decode */
    e->l0_enabled       = 1;
    e->subj_mode        = Z8_C2_SUBJ_AUTO;
    e->sim_now_us       = 1000000ULL;

    /* Wire HostOps */
    e->ops.card_open         = op_card_open;
    e->ops.card_read         = op_card_read;
    e->ops.card_close        = op_card_close;
    e->ops.dcache_civac      = op_cache_noop;
    e->ops.fw_clean          = op_cache_noop;
    e->ops.heap_alloc        = op_heap_alloc;
    e->ops.heap_free         = op_heap_free;
    e->ops.arm_to_dsp32      = op_arm_to_dsp32;
    e->ops.is_safe_bypass    = op_is_safe_bypass;
    e->ops.get_dsp_pool      = op_get_dsp_pool;
    e->ops.get_mgr_base      = op_get_mgr_base;
    e->ops.now_us            = op_now_us;
    e->ops.user              = e;
    e->ops.get_subj_mode     = op_get_subj_mode;
    e->ops.get_rom_veh       = op_get_rom_veh;
    e->ops.get_rom_ani       = op_get_rom_ani;
    e->ops.ext_telem         = &e->c2_ext;
    e->ops.snapshot_l0       = op_snapshot_l0;
    e->ops.copy_strip_nv12_hd = op_copy_strip_nv12_hd;
    e->ops.nv12_to_bgr_neon  = op_nv12_to_bgr_neon;
    e->ops.memcpy64_nc_neon  = op_memcpy64_nc_neon;
    e->ops.micro_settle_us   = op_micro_settle_us;
    e->ops.handoff_wait_step = op_handoff_wait_step;
    e->ops.submit_slot36_sync = op_submit_slot36_sync;
    e->ops.submit_slot29_sync = op_submit_slot29_sync;
    e->ops.req_reload_epoch  = op_req_reload_epoch;
    e->ops.asy_telem         = &e->asy;
    e->ops.ahd1_ring         = &e->ahd1;

    pb_m1_set_host_hub(&e->hub);
    pb_m1_set_host_env(&e->m1_st, &e->ops);

    /* Put M1U480.BIN & Stage 4 continuous M1DIAG.REQ into VFS */
    sim_vfs_put(e, "A:\\FWEXT\\M1U480.BIN", e->m1u480_bin, e->m1u480_len);
    const char *req_txt = "stage=4 continuous=1 striph=8 outmode=l1\n";
    sim_vfs_put(e, "A:\\FWEXT\\M1DIAG.REQ", req_txt, (uint32_t)strlen(req_txt));

    /* Simulate factory boot Slot 29 completion */
    uint8_t s29_req[64];
    memset(s29_req, 0, sizeof(s29_req));
    wr_u32_le(s29_req + 0x08u, 29u);
    wr_u32_le(s29_req + 0x30u, 0u);
    assert(pb_m1_on_complete(0u, s29_req) == 29u);
    assert(e->m1_st.slot29_done == 1u);
}

static void sim_env_destroy(sim_env_t *e) {
    for (int i = 0; i < SIM_VFS_MAX_FILES; ++i) {
        free(e->files[i].data);
    }
    for (uint32_t i = 0u; i < e->n_allocs; ++i) {
        free(e->allocs[i]);
    }
    free(e->dsp_pool);
    free(e->rom_veh);
    free(e->rom_ani);
    free(e->m1u480_bin);
    pthread_mutex_destroy(&e->mu);
}

/* Dispatch one full async Stock Slot 31/32 cycle (pb_m1_on_submit -> Core 2 -> pb_m1_on_complete) */
static uint32_t sim_run_stock_slot_cycle(sim_env_t *e, uint32_t orig_slot) {
    uint8_t rq[64];
    memset(rq, 0, sizeof(rq));
    wr_u32_le(rq + 0x08u, orig_slot);
    uint64_t in_va  = (uint64_t)(uintptr_t)e->stock_in_param;
    uint64_t out_va = (orig_slot == 31u) ? (uint64_t)(uintptr_t)e->stock_out_ani_param
                                         : (uint64_t)(uintptr_t)e->stock_out_veh_param;
    memcpy(rq + 0x10u, &in_va, 8u);
    memcpy(rq + 0x18u, &out_va, 8u);

    pb_m1_on_submit(rq);

    uint32_t eff_slot = rd_u32_le(rq + 0x08u);
    uint32_t dt_us = 0u, dsp_st = 0u;
    if (eff_slot == Z8_M1_CORE2_SLOT_ID) {
        sim_execute_slot36(e, &e->m1_st.req, &e->m1_st.resp, &dt_us, &dsp_st);
    } else if (eff_slot == 29u) {
        uint64_t s29_in = 0u;
        memcpy(&s29_in, rq + 0x10u, 8u);
        sim_execute_slot29(e, s29_in, &dt_us, &dsp_st);
    } else {
        /* Unmodified stock Slot 31/32 */
        sim_advance_us(e, 18000u);
    }
    wr_u32_le(rq + 0x30u, dsp_st);
    return pb_m1_on_complete(0u, rq);
}

/* ============================================================================
 * Metrics Summary Struct (for JSON report emission)
 * ============================================================================ */

typedef struct track3_metrics {
    /* Test A */
    uint32_t ta_baseline_attempts;
    uint32_t ta_baseline_tear_skips;
    double   ta_baseline_tear_pct;
    uint32_t ta_fixed_stock_attempts;
    uint32_t ta_fixed_stock_ok;
    uint32_t ta_fixed_stock_tear_skips;
    double   ta_fixed_stock_tear_pct;
    uint32_t ta_fixed_stock_retries;
    uint32_t ta_fixed_30hz_ok;
    uint32_t ta_fixed_30hz_tear_skips;
    double   ta_fixed_30hz_tear_pct;
    uint32_t ta_fixed_30hz_retries;
    uint32_t ta_fixed_30hz_spikes_gt20ms;
    double   ta_fixed_30hz_hz;

    /* Test B */
    uint32_t tb_active_iters;
    uint32_t tb_stock_calls;
    uint32_t tb_stock_coalesced;
    uint32_t tb_handoff_defers;
    uint32_t tb_rg45_quarantine_trips;
    uint32_t tb_overlap_errors;
    uint32_t tb_frames_err;
    double   tb_sim_elapsed_s;
    double   tb_effective_hz;
    int      tb_t33_compat_ok;

    /* Test C */
    uint32_t tc_scenarios_run;
    uint32_t tc_scenarios_passed;
    uint32_t tc_last_veh_crc32;
    uint32_t tc_last_ani_crc32;
    uint32_t tc_slot29_ok_total;
    uint32_t tc_reg_checks_ok_total;
    int      tc_all_6_regs_ok;
} track3_metrics_t;

/* ============================================================================
 * TEST A: G05 73.05 Hz 60-Second Simulation (Baseline vs Fixed Stock & Active 30 Hz)
 * ============================================================================ */

static void run_test_a_g05_60s(track3_metrics_t *m) {
    /* Part A0: Analytical baseline reproduction of j8 immediate-break bug (674 frames @ 11.23 Hz) */
    uint32_t base_attempts = 674u;
    uint32_t base_tears = 0u;
    uint64_t t_b = 1000000ULL;
    for (uint32_t i = 0u; i < base_attempts; ++i) {
        uint32_t phase = (uint32_t)(t_b % 13689ULL);
        if (phase < 3473u) base_tears++; /* Immediate break on odd seqlock -> strip_retry_cnt == 0 */
        t_b += 89035ULL; /* 60.01s / 674 = 89.035 ms */
    }
    m->ta_baseline_attempts   = base_attempts;
    m->ta_baseline_tear_skips = base_tears;
    m->ta_baseline_tear_pct   = 100.0 * (double)base_tears / (double)base_attempts;

    /* Part A1: Fixed z8_m1_u384_arm64.c under identical 60 s stock 11.23 Hz arrival cadence */
    sim_env_t env1;
    sim_env_init(&env1);
    uint64_t t0_1 = sim_now(&env1);
    uint64_t next_due = t0_1;
    uint32_t stock_attempts = 0u;
    while (sim_now(&env1) - t0_1 < 60000000ULL) {
        if (sim_now(&env1) < next_due) sim_advance_us(&env1, next_due - sim_now(&env1));
        uint32_t eff = sim_run_stock_slot_cycle(&env1, 31u);
        assert(eff == Z8_M1_CORE2_SLOT_ID);
        stock_attempts++;
        next_due += 89035ULL; /* Exact G05 11.23 Hz cadence */
    }
    m->ta_fixed_stock_attempts   = stock_attempts;
    m->ta_fixed_stock_ok         = env1.asy.auto_hd_frames_ok;
    m->ta_fixed_stock_tear_skips = env1.asy.auto_hd_tear_skips;
    m->ta_fixed_stock_tear_pct   = 100.0 * (double)env1.asy.auto_hd_tear_skips / (double)stock_attempts;
    m->ta_fixed_stock_retries    = env1.ahd1.l0_strip_retry_cnt;

    assert(env1.m1_st.frames_err == 0u);
    assert(m->ta_fixed_stock_tear_pct < 0.5);
    assert(m->ta_fixed_stock_retries > 100u); /* Proves retries actually fired on odd windows! */
    assert(env1.ahd1.spikes_gt20ms == 0u);
    assert(env1.m1_st.last_ani_cnt >= 1u && env1.m1_st.last_veh_cnt >= 1u);
    sim_env_destroy(&env1);

    /* Part A2: Fixed z8_m1_u384_arm64.c under Active 30 Hz progression over 60 simulated seconds */
    sim_env_t env2;
    sim_env_init(&env2);
    uint64_t t0_2 = sim_now(&env2);
    while (sim_now(&env2) - t0_2 < 60000000ULL) {
        uint32_t sleep_ms = 0u;
        int rc = z8_m1_u384_active_tick(&sleep_ms);
        assert(rc >= 0);
        if (sleep_ms > 0u) sim_advance_us(&env2, (uint64_t)sleep_ms * 1000ULL);
    }
    double wall_s = (double)(sim_now(&env2) - t0_2) / 1e6;
    uint32_t total_att2 = env2.asy.auto_hd_frames_ok + env2.asy.auto_hd_tear_skips;
    m->ta_fixed_30hz_ok            = env2.asy.auto_hd_frames_ok;
    m->ta_fixed_30hz_tear_skips    = env2.asy.auto_hd_tear_skips;
    m->ta_fixed_30hz_tear_pct      = 100.0 * (double)env2.asy.auto_hd_tear_skips / (double)(total_att2 ? total_att2 : 1u);
    m->ta_fixed_30hz_retries       = env2.ahd1.l0_strip_retry_cnt;
    m->ta_fixed_30hz_spikes_gt20ms = env2.ahd1.spikes_gt20ms;
    m->ta_fixed_30hz_hz            = (double)env2.asy.auto_hd_frames_ok / wall_s;

    assert(env2.m1_st.frames_err == 0u);
    assert(m->ta_fixed_30hz_tear_pct < 0.5);
    assert(m->ta_fixed_30hz_retries > 200u);
    assert(m->ta_fixed_30hz_spikes_gt20ms == 0u);
    assert(m->ta_fixed_30hz_hz >= 28.0);
    assert(env2.rg.quarantine_trips == 0u);
    assert(env2.overlap_errors == 0u);
    sim_env_destroy(&env2);

    printf("[PASS] Test A (G05 73.05 Hz 60s): baseline tear=%.2f%% (%u/%u) -> fixed_stock=%.2f%% (%u/%u, retries=%u), fixed_30hz=%.2f%% (%u/%u, retries=%u, spikes=%u, rate=%.2f Hz)\n",
           m->ta_baseline_tear_pct, m->ta_baseline_tear_skips, m->ta_baseline_attempts,
           m->ta_fixed_stock_tear_pct, m->ta_fixed_stock_tear_skips, m->ta_fixed_stock_attempts, m->ta_fixed_stock_retries,
           m->ta_fixed_30hz_tear_pct, m->ta_fixed_30hz_tear_skips, m->ta_fixed_30hz_ok + m->ta_fixed_30hz_tear_skips,
           m->ta_fixed_30hz_retries, m->ta_fixed_30hz_spikes_gt20ms, m->ta_fixed_30hz_hz);
}

/* ============================================================================
 * TEST B: 5,000-Iteration Concurrent Active 30 Hz vs Async 8-15 Hz Stock Stress
 * ============================================================================ */

typedef struct tb_stock_ctx {
    sim_env_t *env;
    uint32_t   stop_flag;
    uint32_t   stock_calls;
} tb_stock_ctx_t;

static void *tb_stock_async_thread(void *arg) {
    tb_stock_ctx_t *ctx = (tb_stock_ctx_t *)arg;
    sim_env_t *e = ctx->env;
    uint32_t rng = 0x13579BDFu;
    uint64_t next_due_us = sim_now(e) + 70000ULL;

    while (__atomic_load_n(&ctx->stop_flag, __ATOMIC_ACQUIRE) == 0u) {
        if (sim_now(e) < next_due_us) {
            struct timespec ts = { 0, 15000L };
            nanosleep(&ts, NULL);
            continue;
        }
        /* Randomized 8..15 Hz period: 66,667 .. 125,000 us */
        rng = rng * 1664525u + 1013904223u;
        uint32_t period_us = 66667u + (rng % 58334u);
        next_due_us = sim_now(e) + (uint64_t)period_us;

        uint32_t slot = ((ctx->stock_calls & 1u) == 0u) ? 31u : 32u;
        uint32_t eff = sim_run_stock_slot_cycle(e, slot);
        assert(eff == Z8_M1_CORE2_SLOT_ID);
        ctx->stock_calls++;
    }
    return NULL;
}

static void run_test_b_5000_concurrent_stress(track3_metrics_t *m) {
    sim_env_t env;
    sim_env_init(&env);
    env.real_concurrency_yields = 1;

    /* Bootstrap M1U480 cleanly on first tick before spawning concurrent stock thread */
    uint32_t init_sleep = 0u;
    assert(z8_m1_u384_active_tick(&init_sleep) == 1);
    assert(env.m1_st.active == 1u && env.m1_st.rt_inited == 1u);
    assert(z8_m1_u384_active_is_armed() == 1);

    /* Reset counters for clean 5,000-iteration concurrent stress window */
    env.c2_ext.reserved[Z8_C2_RES_ACTIVE_TICKS_OK] = 1u; /* Keep active-30Hz coalescing armed */
    env.c2_ext.reserved[Z8_C2_RES_STOCK_COALESCED] = 0u;
    env.c2_ext.reserved[Z8_C2_RES_HANDOFF_DEFERS]  = 0u;
    uint32_t start_active_ok = env.c2_ext.reserved[Z8_C2_RES_ACTIVE_TICKS_OK];
    uint64_t t_start = sim_now(&env);

    tb_stock_ctx_t sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.env = &env;

    pthread_t stock_thr;
    assert(pthread_create(&stock_thr, NULL, tb_stock_async_thread, &sctx) == 0);

    const uint32_t target_iters = 5000u;
    uint32_t completed = 0u;
    while (completed < target_iters) {
        uint32_t sleep_ms = 0u;
        int rc = z8_m1_u384_active_tick(&sleep_ms);
        assert(rc >= 0);
        if (rc == 1) {
            completed++;
        }
        if (sleep_ms > 0u) {
            sim_advance_us(&env, (uint64_t)sleep_ms * 1000ULL);
        }
    }

    __atomic_store_n(&sctx.stop_flag, 1u, __ATOMIC_RELEASE);
    assert(pthread_join(stock_thr, NULL) == 0);

    uint64_t t_end = sim_now(&env);
    double elapsed_s = (double)(t_end - t_start) / 1e6;
    uint32_t active_done = env.c2_ext.reserved[Z8_C2_RES_ACTIVE_TICKS_OK] - start_active_ok;
    double eff_hz = (double)active_done / elapsed_s;

    m->tb_active_iters         = active_done;
    m->tb_stock_calls          = sctx.stock_calls;
    m->tb_stock_coalesced      = env.c2_ext.reserved[Z8_C2_RES_STOCK_COALESCED];
    m->tb_handoff_defers       = env.c2_ext.reserved[Z8_C2_RES_HANDOFF_DEFERS];
    m->tb_rg45_quarantine_trips = env.rg.quarantine_trips;
    m->tb_overlap_errors       = env.overlap_errors;
    m->tb_frames_err           = env.m1_st.frames_err;
    m->tb_sim_elapsed_s        = elapsed_s;
    m->tb_effective_hz         = eff_hz;

    assert(active_done == target_iters);
    assert(sctx.stock_calls > 100u);
    assert(m->tb_stock_coalesced == sctx.stock_calls);
    assert(m->tb_rg45_quarantine_trips == 0u);
    assert(env.rg.m1_quarantine_active == 0u);
    assert(m->tb_overlap_errors == 0u);
    assert(m->tb_frames_err == 0u);
    assert(env.rg.owner_lease[Z8_AI_OWN_C2_M1] == 0u);
    assert(eff_hz >= 28.0);
    /* Verify coalesced stock PINGs actually delivered valid cached Animal & Vehicle boxes */
    uint16_t ani_cnt = 0u, veh_cnt = 0u;
    memcpy(&ani_cnt, env.stock_out_ani_param, 2u);
    memcpy(&veh_cnt, env.stock_out_veh_param, 2u);
    assert(ani_cnt >= 1u && veh_cnt >= 1u);
    sim_env_destroy(&env);

    /* Sub-check: T3.3 backwards compatibility (genuine stock-on-stock async overlap STILL quarantines!) */
    sim_env_t env_q;
    sim_env_init(&env_q);
    uint8_t rq1[64], rq2[64];
    memset(rq1, 0, sizeof(rq1));
    wr_u32_le(rq1 + 0x08u, 31u);
    uint64_t in_va  = (uint64_t)(uintptr_t)env_q.stock_in_param;
    uint64_t out_va = (uint64_t)(uintptr_t)env_q.stock_out_ani_param;
    memcpy(rq1 + 0x10u, &in_va, 8u);
    memcpy(rq1 + 0x18u, &out_va, 8u);
    memcpy(rq2, rq1, sizeof(rq2));

    pb_m1_on_submit(rq1);
    assert(rd_u32_le(rq1 + 0x08u) == Z8_M1_CORE2_SLOT_ID);
    uint32_t seq1 = env_q.m1_st.req.seq;
    /* Overlapping stock submit rq2 before rq1 completes -> MUST enter RG45 quarantine! */
    pb_m1_on_submit(rq2);
    assert(rd_u32_le(rq2 + 0x08u) == 31u);
    assert(env_q.m1_st.req.seq == seq1);
    assert(env_q.rg.m1_quarantine_active == 1u);
    assert(env_q.rg.quarantine_trips == 1u);
    /* Late completion drains quarantine cleanly */
    env_q.m1_st.resp.magic = Z8_M1_RESP_MAGIC;
    env_q.m1_st.resp.seq   = seq1;
    env_q.m1_st.resp.status = 0u;
    wr_u32_le(rq1 + 0x30u, 0u);
    assert(pb_m1_on_complete(0u, rq1) == Z8_M1_CORE2_SLOT_ID);
    assert(env_q.rg.m1_quarantine_active == 0u);
    assert(env_q.rg.quarantine_clears == 1u);
    assert(env_q.rg.owner_lease[Z8_AI_OWN_C2_M1] == 0u);
    m->tb_t33_compat_ok = 1;
    sim_env_destroy(&env_q);

    printf("[PASS] Test B (5,000-iter concurrent stress): active=%u, stock_coalesced=%u/%u, defers=%u, RG45_quar=%u, overlaps=%u, rate=%.2f Hz (%.2fs sim), T3.3_compat=%d\n",
           m->tb_active_iters, m->tb_stock_coalesced, m->tb_stock_calls, m->tb_handoff_defers,
           m->tb_rg45_quarantine_trips, m->tb_overlap_errors, m->tb_effective_hz, m->tb_sim_elapsed_s,
           m->tb_t33_compat_ok);
}

/* ============================================================================
 * TEST C: Lossless Scheme A Slot 29 Recovery Across Arbitrary Mid-Cycle States
 * ============================================================================ */

static void assert_scheme_a_100pct_restored(sim_env_t *e, const char *label) {
    assert(e->c2_ext.restore_state == Z8_M1_RESTORE_OK);
    assert(e->c2_ext.restore_err == Z8_M1_RERR_OK);
    assert(e->m1_st.qdata_clobbered == 0u);
    assert(e->m1_st.active == 0u);
    assert(e->c2_ext.active_model == Z8_C2_MODEL_NONE);
    assert(e->c2_ext.restored_veh_crc32 == Z8_C2_STOCK_VEH_CRC32);
    assert(e->c2_ext.restored_ani_crc32 == Z8_C2_STOCK_ANI_CRC32);
    assert(e->c2_ext.restored_veh_bytes == Z8_C2_STOCK_VEH_BYTES);
    assert(e->c2_ext.restored_ani_bytes == Z8_C2_STOCK_ANI_BYTES);
    assert(e->rg.owner_lease[Z8_AI_OWN_C2_M1] == 0u);
    assert(e->rg.m1_quarantine_active == 0u);
    assert(e->overlap_errors == 0u);

    /* Independent verification directly on dsp_pool DRAM + Slot 29 execution */
    uint32_t live_veh_crc = host_crc32(e->dsp_pool + Z8_C2_STOCK_VEH_OFF, Z8_C2_STOCK_VEH_BYTES);
    uint32_t live_ani_crc = host_crc32(e->dsp_pool + Z8_C2_STOCK_ANI_OFF, Z8_C2_STOCK_ANI_BYTES);
    assert(live_veh_crc == Z8_C2_STOCK_VEH_CRC32);
    assert(live_ani_crc == Z8_C2_STOCK_ANI_CRC32);
    assert(sim_verify_all_6_stock_regs(e->dsp_pool) == 1);
    assert(e->slot29_saw_ginit_zero == 1u);
    assert(e->slot29_pre_veh_crc == Z8_C2_STOCK_VEH_CRC32);
    assert(e->slot29_pre_ani_crc == Z8_C2_STOCK_ANI_CRC32);
    assert(e->slot29_pre_regs_ok == 1);
    assert(e->dsp_pool[Z8_C2_ELF2_CDNN_INIT_OFF] == 1u);
    (void)label;
}

static void assert_clobbered_active(sim_env_t *e) {
    assert(e->m1_st.active == 1u);
    assert(e->m1_st.qdata_clobbered == 1u);
    assert(e->c2_ext.active_model == Z8_C2_MODEL_M1U384);
    /* Confirm dsp_pool Vehicle QDATA is genuinely overwritten (not stock!) */
    uint32_t clob_crc = host_crc32(e->dsp_pool + Z8_C2_STOCK_VEH_OFF, Z8_C2_STOCK_VEH_BYTES);
    assert(clob_crc != Z8_C2_STOCK_VEH_CRC32);
}

/* Mid-inference hooks for Test C */
static void hook_mid_stage0(sim_env_t *e) {
    const char *off_req = "stage=0\n";
    sim_vfs_put(e, "A:\\FWEXT\\M1DIAG.REQ", off_req, (uint32_t)strlen(off_req));
    sim_trigger_reload(e, "M1DIAG.REQ");
    e->mid_s36_hook = NULL;
}

static void hook_mid_safe_bypass(sim_env_t *e) {
    __atomic_store_n(&e->safe_bypass, 1u, __ATOMIC_RELEASE);
    e->mid_s36_hook = NULL;
}

static void hook_mid_safe_file(sim_env_t *e) {
    sim_vfs_put(e, "A:\\SAFE.FLAG", "1", 1u);
    sim_trigger_reload(e, "SAFE.FLAG");
    e->mid_s36_hook = NULL;
}

static void hook_mid_mode_people(sim_env_t *e) {
    __atomic_store_n(&e->subj_mode, Z8_C2_SUBJ_PEOPLE, __ATOMIC_RELEASE);
    e->mid_s36_hook = NULL;
}

static void rearm_m1u480(sim_env_t *e) {
    __atomic_store_n(&e->safe_bypass, 0u, __ATOMIC_RELEASE);
    sim_vfs_del(e, "A:\\SAFE.FLAG");
    __atomic_store_n(&e->subj_mode, Z8_C2_SUBJ_AUTO, __ATOMIC_RELEASE);
    const char *req_txt = "stage=4 continuous=1 striph=8 outmode=l1\n";
    sim_vfs_put(e, "A:\\FWEXT\\M1DIAG.REQ", req_txt, (uint32_t)strlen(req_txt));
    sim_trigger_reload(e, "M1DIAG.REQ");
    uint32_t sl = 0u;
    int rc = z8_m1_u384_active_tick(&sl);
    assert(rc == 1);
    assert_clobbered_active(e);
}

/* Reproduce the two quiesce windows when switching away from a custom model. */
static void test_slot29_deferred_restore(void) {
    sim_env_t env;
    sim_env_init(&env);
    rearm_m1u480(&env);
    Z8Core2LoaderExtTelem *ext = &env.c2_ext;
    uint32_t reason = Z8_M1_RREASON_MANUAL_DISARM, dsp = 0u;

    /* A stale failure must not override this call's lease rejection. */
    ext->restore_err = Z8_M1_RERR_SLOT29_FAIL;
    env.hub.loader_state = Z8_AI_LDR_WAIT_QUIESCE_ROLLBACK;
    assert(pb_c2_restore_slot29_sync(reason, &dsp) == Z8_M1_LERR_BUSY_SKIP);
    assert(dsp == 0xDEADBEEFu && ext->restore_attempts == 0u);
    assert_clobbered_active(&env);
    env.hub.loader_state = Z8_AI_LDR_IDLE;

    /* The second lease is requested after the copy. Repeated denials must
     * neither recopy QDATA nor count a request that never reached the DSP. */
    env.slot29_fault = Z8_AI_C2_SLOT29_DEFERRED;
    for (int i = 0; i < 2; ++i) {
        assert(pb_c2_restore_slot29_sync(reason, &dsp) == Z8_M1_LERR_BUSY_SKIP);
        assert(!env.m1_st.active && !env.m1_st.rt_inited && !env.m1_st.dual_fresh);
        assert(env.m1_st.qdata_clobbered && !env.m1_st.safe_bypass_ping);
        assert(ext->restore_pending && !ext->restore_inflight);
        assert(ext->restore_state == Z8_M1_RESTORE_COPY_DONE);
        assert(ext->restore_attempts == 1u && !ext->restore_slot29_submits);
        assert(!ext->restore_err && !ext->restore_err_cnt && !ext->restore_slot29_err);
        assert(!env.rg.m1_inflight_seq && !env.rg.owner_lease[Z8_AI_OWN_C2_M1]);
        assert(!env.slot29_exec_count && dsp == 0xDEADBEEFu);
    }
    env.slot29_fault = 0;
    assert(pb_c2_restore_slot29_sync(reason, &dsp) == Z8_M1_RERR_OK);
    assert_scheme_a_100pct_restored(&env, "delayed Slot 29");
    assert(dsp == 0u && !ext->restore_pending && !ext->restore_inflight);
    assert(ext->restore_attempts == 1u && ext->restore_slot29_submits == 1u);
    assert(env.slot29_exec_count == 1u && ext->restore_slot29_ok == 1u);
    sim_env_destroy(&env);

    /* Breaker, reset, timeout and DSP errors must still fail closed. */
    const int faults[] = { -4, -5, -14, -15 };
    for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); ++i) {
        sim_env_init(&env);
        rearm_m1u480(&env);
        env.slot29_fault = faults[i];
        assert(pb_c2_restore_slot29_sync(reason, &dsp) == Z8_M1_RERR_SLOT29_FAIL);
        assert(ext->restore_state == Z8_M1_RESTORE_FAILED && !ext->restore_pending);
        assert(ext->restore_err_cnt == 1u && ext->restore_slot29_err == 1u);
        assert(env.m1_st.safe_bypass_ping && env.m1_st.qdata_clobbered);
        assert(!env.rg.m1_inflight_seq && !env.rg.owner_lease[Z8_AI_OWN_C2_M1]);
        if (faults[i] == -15) assert(dsp == 0x42u);
        sim_env_destroy(&env);
    }
    puts("[PASS] Slot 29 deferred recovery and hard failures");
}

static void run_test_c_lossless_scheme_a(track3_metrics_t *m) {
    sim_env_t env;
    sim_env_init(&env);

    uint32_t scenarios = 0u;
    uint32_t sl = 0u;

    /* Scenario 1: stage=0 via M1DIAG.REQ reload when idle between frames (active_tick path) */
    rearm_m1u480(&env);
    hook_mid_stage0(&env);
    assert(z8_m1_u384_active_tick(&sl) == 0);
    assert_scheme_a_100pct_restored(&env, "C1: stage=0 idle (active)");
    scenarios++;

    /* Scenario 2: stage=0 triggered MID-INFERENCE during active_tick Slot 36! */
    rearm_m1u480(&env);
    env.mid_s36_hook = hook_mid_stage0;
    assert(z8_m1_u384_active_tick(&sl) == 1);
    /* Post-inference recovery check inside active_tick restores IMMEDIATELY on same tick! */
    assert_scheme_a_100pct_restored(&env, "C2: stage=0 mid-active-infer");
    scenarios++;

    /* Scenario 3: stage=0 via stock pb_m1_on_submit / pb_m1_on_complete path */
    rearm_m1u480(&env);
    hook_mid_stage0(&env);
    assert(sim_run_stock_slot_cycle(&env, 31u) == 29u);
    assert_scheme_a_100pct_restored(&env, "C3: stage=0 (stock Slot 31 path)");
    scenarios++;

    /* Scenario 4: Auto -> People (subj_mode 1 -> 2), ZERO stock Slot 31/32 after exit */
    rearm_m1u480(&env);
    __atomic_store_n(&env.subj_mode, Z8_C2_SUBJ_PEOPLE, __ATOMIC_RELEASE);
    assert(z8_m1_u384_active_tick(&sl) == 0);
    assert_scheme_a_100pct_restored(&env, "C4: Auto->People (active)");
    scenarios++;

    /* Scenario 5: Auto -> People triggered MID-INFERENCE during active_tick! */
    rearm_m1u480(&env);
    env.mid_s36_hook = hook_mid_mode_people;
    assert(z8_m1_u384_active_tick(&sl) == 1);
    /* Next tick catches mode exit immediately even with 0 stock submits */
    assert(z8_m1_u384_active_tick(&sl) == 0);
    assert_scheme_a_100pct_restored(&env, "C5: Auto->People mid-infer");
    scenarios++;

    /* Scenario 6: Auto -> Birds (subj_mode 1 -> 5), ZERO stock Slot 31/32 after exit */
    rearm_m1u480(&env);
    __atomic_store_n(&env.subj_mode, Z8_C2_SUBJ_BIRDS, __ATOMIC_RELEASE);
    assert(z8_m1_u384_active_tick(&sl) == 0);
    assert_scheme_a_100pct_restored(&env, "C6: Auto->Birds (active)");
    scenarios++;

    /* Scenario 7: Auto -> Off (subj_mode 1 -> 0), ZERO stock Slot 31/32 after exit */
    rearm_m1u480(&env);
    __atomic_store_n(&env.subj_mode, Z8_C2_SUBJ_OFF, __ATOMIC_RELEASE);
    assert(z8_m1_u384_active_tick(&sl) == 0);
    assert_scheme_a_100pct_restored(&env, "C7: Auto->Off (active)");
    scenarios++;

    /* Scenario 8: SAFE.FLAG via M1_SAFE_BYPASS_VA triggered MID-INFERENCE! */
    rearm_m1u480(&env);
    env.mid_s36_hook = hook_mid_safe_bypass;
    assert(z8_m1_u384_active_tick(&sl) == 1);
    assert_scheme_a_100pct_restored(&env, "C8: SAFE.FLAG bypass mid-active-infer");
    scenarios++;

    /* Scenario 9: SAFE.FLAG file (A:\SAFE.FLAG) dropped MID-INFERENCE! */
    rearm_m1u480(&env);
    env.mid_s36_hook = hook_mid_safe_file;
    assert(z8_m1_u384_active_tick(&sl) == 1);
    assert_scheme_a_100pct_restored(&env, "C9: A:\\SAFE.FLAG file mid-active-infer");
    scenarios++;

    /* Scenario 10: SAFE.FLAG via stock pb_m1_on_submit path while mid-cycle */
    rearm_m1u480(&env);
    __atomic_store_n(&env.safe_bypass, 1u, __ATOMIC_RELEASE);
    assert(sim_run_stock_slot_cycle(&env, 32u) == 29u);
    assert_scheme_a_100pct_restored(&env, "C10: SAFE.FLAG (stock Slot 32 path)");
    scenarios++;

    /* Scenario 11: Mid-cycle COPY_DONE via pb_c2_restore_qdata_now -> active_tick finishes Slot 29 */
    rearm_m1u480(&env);
    assert(pb_c2_restore_qdata_now(Z8_M1_RREASON_MANUAL_DISARM) == Z8_M1_RERR_OK);
    assert(env.c2_ext.restore_state == Z8_M1_RESTORE_COPY_DONE);
    assert(z8_m1_u384_active_tick(&sl) == 0);
    assert_scheme_a_100pct_restored(&env, "C11: mid-cycle COPY_DONE -> Slot 29");
    scenarios++;

    /* Scenario 12: Seamless re-arm after 11 restorations -> confirms zero state leak! */
    rearm_m1u480(&env);
    assert(z8_m1_u384_active_tick(&sl) == 1);
    assert(env.m1_st.frames_err == 0u);
    /* Final clean disarm */
    assert(pb_c2_request_restore(Z8_M1_RREASON_MANUAL_DISARM) == Z8_M1_RERR_OK);
    assert(z8_m1_u384_active_tick(&sl) == 0);
    assert_scheme_a_100pct_restored(&env, "C12: post-rearm pb_c2_request_restore");
    scenarios++;

    m->tc_scenarios_run       = scenarios;
    m->tc_scenarios_passed    = scenarios;
    m->tc_last_veh_crc32      = env.c2_ext.restored_veh_crc32;
    m->tc_last_ani_crc32      = env.c2_ext.restored_ani_crc32;
    m->tc_slot29_ok_total     = env.c2_ext.restore_slot29_ok;
    m->tc_reg_checks_ok_total = env.c2_ext.restore_reg_checks_ok;
    m->tc_all_6_regs_ok       = 1;

    assert(env.c2_ext.restore_ok_cnt == scenarios);
    assert(env.c2_ext.restore_slot29_ok == scenarios);
    assert(env.c2_ext.restore_err_cnt == 0u);
    assert(env.c2_ext.restore_reg_checks_ok == scenarios);
    assert(env.slot29_exec_count == scenarios);
    sim_env_destroy(&env);

    printf("[PASS] Test C (Scheme A Slot 29 recovery): %u/%u scenarios 100%% restored (veh_crc32=0x%08x, ani_crc32=0x%08x, 6/6 stock regs ok, slot29_ok=%u, err=0)\n",
           m->tc_scenarios_passed, m->tc_scenarios_run,
           m->tc_last_veh_crc32, m->tc_last_ani_crc32, m->tc_slot29_ok_total);
}

int main(int argc, char **argv) {
    const char *json_out = NULL;
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--json") == 0) json_out = argv[i + 1];
    }

    track3_metrics_t m;
    memset(&m, 0, sizeof(m));

    run_test_a_g05_60s(&m);
    run_test_b_5000_concurrent_stress(&m);
    run_test_c_lossless_scheme_a(&m);
    test_slot29_deferred_restore();

    if (json_out) {
        FILE *fp = fopen(json_out, "w");
        assert(fp != NULL);
        fprintf(fp,
            "{\n"
            "  \"test_a_g05_60s\": {\n"
            "    \"l0_hz\": 73.05,\n"
            "    \"baseline_attempts\": %u,\n"
            "    \"baseline_tear_skips\": %u,\n"
            "    \"baseline_tear_pct\": %.4f,\n"
            "    \"fixed_stock_attempts\": %u,\n"
            "    \"fixed_stock_ok\": %u,\n"
            "    \"fixed_stock_tear_skips\": %u,\n"
            "    \"fixed_stock_tear_pct\": %.4f,\n"
            "    \"fixed_stock_l0_strip_retry_cnt\": %u,\n"
            "    \"fixed_30hz_ok\": %u,\n"
            "    \"fixed_30hz_tear_skips\": %u,\n"
            "    \"fixed_30hz_tear_pct\": %.4f,\n"
            "    \"fixed_30hz_l0_strip_retry_cnt\": %u,\n"
            "    \"fixed_30hz_spikes_gt20ms\": %u,\n"
            "    \"fixed_30hz_sustained_hz\": %.4f\n"
            "  },\n"
            "  \"test_b_5000_concurrent_stress\": {\n"
            "    \"active_iterations\": %u,\n"
            "    \"stock_async_calls\": %u,\n"
            "    \"stock_coalesced_pings\": %u,\n"
            "    \"handoff_defers\": %u,\n"
            "    \"rg45_quarantine_triggers\": %u,\n"
            "    \"concurrent_overlap_errors\": %u,\n"
            "    \"frames_err\": %u,\n"
            "    \"sim_elapsed_s\": %.4f,\n"
            "    \"effective_throughput_hz\": %.4f,\n"
            "    \"t33_stock_overlap_quarantine_compat\": %s\n"
            "  },\n"
            "  \"test_c_scheme_a_slot29_recovery\": {\n"
            "    \"scenarios_run\": %u,\n"
            "    \"scenarios_passed\": %u,\n"
            "    \"restored_veh_crc32\": \"0x%08x\",\n"
            "    \"restored_ani_crc32\": \"0x%08x\",\n"
            "    \"slot29_ok_total\": %u,\n"
            "    \"reg_checks_ok_total\": %u,\n"
            "    \"all_6_stock_registries_ok\": %s\n"
            "  }\n"
            "}\n",
            m.ta_baseline_attempts, m.ta_baseline_tear_skips, m.ta_baseline_tear_pct,
            m.ta_fixed_stock_attempts, m.ta_fixed_stock_ok, m.ta_fixed_stock_tear_skips,
            m.ta_fixed_stock_tear_pct, m.ta_fixed_stock_retries,
            m.ta_fixed_30hz_ok, m.ta_fixed_30hz_tear_skips, m.ta_fixed_30hz_tear_pct,
            m.ta_fixed_30hz_retries, m.ta_fixed_30hz_spikes_gt20ms, m.ta_fixed_30hz_hz,
            m.tb_active_iters, m.tb_stock_calls, m.tb_stock_coalesced, m.tb_handoff_defers,
            m.tb_rg45_quarantine_trips, m.tb_overlap_errors, m.tb_frames_err,
            m.tb_sim_elapsed_s, m.tb_effective_hz,
            m.tb_t33_compat_ok ? "true" : "false",
            m.tc_scenarios_run, m.tc_scenarios_passed,
            m.tc_last_veh_crc32, m.tc_last_ani_crc32,
            m.tc_slot29_ok_total, m.tc_reg_checks_ok_total,
            m.tc_all_6_regs_ok ? "true" : "false"
        );
        fclose(fp);
    }

    printf("ALL TRACK 3 TESTS (A, B, C) PASSED 100%%!\n");
    return 0;
}
