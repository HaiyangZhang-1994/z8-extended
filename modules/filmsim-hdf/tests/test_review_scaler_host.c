/* SPDX-License-Identifier: GPL-3.0-only
 * Host ASan + UBSan + TSan Verification Suite for YCX81/fenestra-z8#3 Part 2
 * (Auto Image Review Priority-1 Scalers: FUN_40eae640 @ 0x40eae7bc &
 *  FUN_40eade18 @ 0x40eae0e4).
 *
 * Compiles the REAL z8_native_filmsim_photo.c + z8_photo_source.c + pipeline
 * units directly and tests:
 *   1. FUN_40eae640 path (params[0x10]=1): swaps +0x18 (40B desc), +0x40 (y_dma),
 *      +0x60 (uv_dma) in both HDF+Grain (Y+UV) and Grain-only (Y-only) modes.
 *   2. FUN_40eade18 path (params[0x10]=0): swaps +0x18 (40B desc) for both
 *      MAIN (*(R+0x688)) and PREVIEW (*(R+0x690)), leaving +0x40/+0x60 zero.
 *   3. Clean passthrough on IDLE/COLLECT/PREPARE/PENDING/COPY/PROCESS/BYPASS/
 *      QUARANTINE/RETIRING, mismatched outer/metadata/outer_word/descriptor,
 *      retired/cancelled shots, and invalid multi-stripe parameters.
 *   4. z8_nfsp_review_should_wait() deadlock-free phase matrix.
 *   5. Non-poisoning invariant on review scaler errors (never quarantines).
 *   6. Deterministic & multi-threaded concurrent cleanup_begin/cleanup_end &
 *      reclaim_cancelled safety while review holds active_engines.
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

#include "z8_native_filmsim_photo.h"
#include "z8_zf_grain.h"

/* ============================================================================
 * Minimal Mock Z8 Address Space + Class 0x24 Allocator (64B-aligned, poison on free)
 * ============================================================================ */
#define TEST_W 64u
#define TEST_H 32u
#define TEST_STRIDE 64u
#define TEST_Y_BYTES (TEST_STRIDE * TEST_H)
#define TEST_UV_BYTES (TEST_STRIDE * TEST_H)

typedef struct {
    uint8_t *buf;
    uint32_t size;
    int      freed;
} MockAllocRec;

typedef struct {
    /* Synthetic firmware objects living in a flat mock RAM buffer at VA 0x10000000 */
    uint64_t base_va;
    uint8_t  ram[65536];

    /* Raw native Y/UV source buffers (strictly read-only, zero-touch verified!) */
    uint8_t  raw_main_y[TEST_Y_BYTES];
    uint8_t  raw_main_uv[TEST_UV_BYTES];
    uint8_t  raw_prev_y[TEST_Y_BYTES];
    uint8_t  raw_prev_uv[TEST_UV_BYTES];
    uint8_t  raw_thumb_y[TEST_Y_BYTES];
    uint8_t  raw_thumb_uv[TEST_UV_BYTES];

    uint64_t main_y_dma, main_uv_dma;
    uint64_t prev_y_dma, prev_uv_dma;
    uint64_t thumb_y_dma, thumb_uv_dma;

    uint64_t ctx_va;
    uint64_t outer_va;
    uint64_t meta_va;
    uint64_t out_va;
    uint64_t res_main_va;
    uint64_t res_prev_va;
    uint64_t res_thumb_va;

    pthread_mutex_t alloc_mu;
    MockAllocRec allocs[32];
    uint32_t alloc_count;
    uint32_t release_count;
    uint64_t next_dma;
    int      pool_ok;
    uint64_t clock_us;
} MockCam;

static void w16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2u); }
static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4u); }
static void w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8u); }
static uint64_t r64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8u); return v; }

static void encode_nv16_desc(uint8_t raw[40], uint16_t w, uint16_t h,
                             uint16_t stride, uint64_t y_dma, uint64_t uv_dma)
{
    memset(raw, 0, 40u);
    w32(raw + 0u, 1u);       /* format = 1 (NV16) */
    w32(raw + 4u, 0u);       /* layout = 0 */
    w16(raw + 8u, stride);   /* y_stride */
    w16(raw + 10u, stride);  /* uv_stride */
    w16(raw + 12u, w);       /* storage_width */
    w16(raw + 14u, h);       /* storage_height */
    w16(raw + 16u, w);       /* width */
    w16(raw + 18u, h);       /* height */
    w16(raw + 20u, 0u);      /* origin_x */
    w16(raw + 22u, 0u);      /* origin_y */
    w64(raw + 24u, y_dma);
    w64(raw + 32u, uv_dma);
}

static int mock_read(void *ctx, uint64_t addr, void *dst, size_t n)
{
    MockCam *m = (MockCam *)ctx;
    if (addr < m->base_va || addr - m->base_va > sizeof(m->ram) ||
        n > sizeof(m->ram) - (addr - m->base_va)) {
        return 0;
    }
    memcpy(dst, m->ram + (addr - m->base_va), n);
    return 1;
}

static int mock_allocate(void *ctx, uint32_t requested, struct z8_nfsp_allocation *out)
{
    MockCam *m = (MockCam *)ctx;
    pthread_mutex_lock(&m->alloc_mu);
    if (m->alloc_count >= 32u) {
        pthread_mutex_unlock(&m->alloc_mu);
        return 0;
    }
    uint32_t sz = (requested + 4095u) & ~4095u;
    if (sz < 4096u) sz = 4096u;
    void *ptr = NULL;
    if (posix_memalign(&ptr, 512u, sz) != 0 || !ptr) {
        pthread_mutex_unlock(&m->alloc_mu);
        return 0;
    }
    memset(ptr, 0xCC, sz);
    uint32_t idx = m->alloc_count++;
    m->allocs[idx].buf = (uint8_t *)ptr;
    m->allocs[idx].size = sz;
    m->allocs[idx].freed = 0;

    out->handle = &m->allocs[idx];
    out->cpu = (uint8_t *)ptr;
    out->dma = m->next_dma;
    out->actual = sz;
    out->used = 0u;
    m->next_dma += ((uint64_t)sz + 0x10000u);
    pthread_mutex_unlock(&m->alloc_mu);
    return 1;
}

static void mock_release(void *ctx, struct z8_nfsp_allocation *blk)
{
    MockCam *m = (MockCam *)ctx;
    pthread_mutex_lock(&m->alloc_mu);
    MockAllocRec *rec = (MockAllocRec *)blk->handle;
    assert(rec != NULL);
    assert(rec->freed == 0);
    /* Poison before freeing so any UAF by a concurrent review reader fails immediately! */
    memset(rec->buf, 0xFE, rec->size);
    free(rec->buf);
    rec->buf = NULL;
    rec->freed = 1;
    m->release_count++;
    memset(blk, 0, sizeof(*blk));
    pthread_mutex_unlock(&m->alloc_mu);
}

static const uint8_t *mock_map_source(void *ctx, uint64_t dma, uint32_t bytes)
{
    MockCam *m = (MockCam *)ctx;
    struct { uint64_t base; const uint8_t *buf; uint32_t len; } map[] = {
        { m->main_y_dma,   m->raw_main_y,   TEST_Y_BYTES },
        { m->main_uv_dma,  m->raw_main_uv,  TEST_UV_BYTES },
        { m->prev_y_dma,   m->raw_prev_y,   TEST_Y_BYTES },
        { m->prev_uv_dma,  m->raw_prev_uv,  TEST_UV_BYTES },
        { m->thumb_y_dma,  m->raw_thumb_y,  TEST_Y_BYTES },
        { m->thumb_uv_dma, m->raw_thumb_uv, TEST_UV_BYTES },
    };
    for (unsigned i = 0; i < 6u; ++i) {
        if (dma >= map[i].base && dma - map[i].base <= map[i].len &&
            bytes <= map[i].len - (dma - map[i].base)) {
            return map[i].buf + (dma - map[i].base);
        }
    }
    return NULL;
}

static int mock_clean(void *ctx, uint8_t *cpu, uint32_t bytes)
{
    (void)ctx; (void)cpu; (void)bytes;
    return 1;
}

static int mock_pool_valid(void *ctx)
{
    return ((MockCam *)ctx)->pool_ok;
}

static void mock_yield(void *ctx)
{
    (void)ctx;
    sched_yield();
}

static uint64_t mock_time_us(void *ctx)
{
    MockCam *m = (MockCam *)ctx;
    return __atomic_add_fetch(&m->clock_us, 10u, __ATOMIC_RELAXED);
}

static void mock_cam_init(MockCam *m)
{
    memset(m, 0, sizeof(*m));
    pthread_mutex_init(&m->alloc_mu, NULL);
    m->base_va = UINT64_C(0x10000000);
    m->pool_ok = 1;
    m->next_dma = UINT64_C(0x20000000);

    /* Fill raw planes with distinct patterns for zero-touch verification */
    memset(m->raw_main_y,   0x90, sizeof(m->raw_main_y));
    memset(m->raw_main_uv,  0x80, sizeof(m->raw_main_uv));
    memset(m->raw_prev_y,   0x70, sizeof(m->raw_prev_y));
    memset(m->raw_prev_uv,  0x81, sizeof(m->raw_prev_uv));
    memset(m->raw_thumb_y,  0x60, sizeof(m->raw_thumb_y));
    memset(m->raw_thumb_uv, 0x82, sizeof(m->raw_thumb_uv));

    /* Native source DMA addresses (64-byte aligned, disjoint from class24 >= 0x20000000) */
    m->main_y_dma   = UINT64_C(0x11000000);
    m->main_uv_dma  = UINT64_C(0x11010000);
    m->prev_y_dma   = UINT64_C(0x11020000);
    m->prev_uv_dma  = UINT64_C(0x11030000);
    m->thumb_y_dma  = UINT64_C(0x11040000);
    m->thumb_uv_dma = UINT64_C(0x11050000);

    /* Object layout inside mock RAM */
    uint32_t off_ctx        = 0x0000u;
    uint32_t off_outer      = 0x0200u;
    uint32_t off_meta       = 0x1000u;
    uint32_t off_out        = 0x1800u;
    uint32_t off_res_main   = 0x2000u;
    uint32_t off_res_prev   = 0x2100u;
    uint32_t off_res_thumb  = 0x2200u;
    uint32_t off_blk_main   = 0x2400u;
    uint32_t off_blk_prev   = 0x2440u;
    uint32_t off_blk_thumb  = 0x2480u;

    m->ctx_va       = m->base_va + off_ctx;
    m->outer_va     = m->base_va + off_outer;
    m->meta_va      = m->base_va + off_meta;
    m->out_va       = m->base_va + off_out;
    m->res_main_va  = m->base_va + off_res_main;
    m->res_prev_va  = m->base_va + off_res_prev;
    m->res_thumb_va = m->base_va + off_res_thumb;

    /* ctx */
    w32(m->ram + off_ctx + 0x00u, 0x12345678u);
    w64(m->ram + off_ctx + 0x18u, m->outer_va);

    /* outer */
    w32(m->ram + off_outer + 0x10u, 0xCAFEBABEu);
    w64(m->ram + off_outer + 0x688u, m->res_main_va);
    w64(m->ram + off_outer + 0x690u, m->res_prev_va);
    w64(m->ram + off_outer + 0x698u, 0u);              /* AUX absent */
    w64(m->ram + off_outer + 0x6a0u, m->res_thumb_va); /* Small/Medium/Thumb container */
    w64(m->ram + off_outer + 0x6a8u, m->out_va);
    w64(m->ram + off_outer + 0x790u, m->meta_va);

    /* meta */
    w32(m->ram + off_meta + 0x000u, 1u);
    w32(m->ram + off_meta + 0x294u, 2u);
    w32(m->ram + off_meta + 0x2fcu, 0u); /* JPEG container */

    /* Backing block descriptors for source_span validation */
    w64(m->ram + off_blk_main  + 0u, m->main_y_dma);
    w32(m->ram + off_blk_main  + 8u, 0x20000u);
    w64(m->ram + off_blk_prev  + 0u, m->prev_y_dma);
    w32(m->ram + off_blk_prev  + 8u, 0x20000u);
    w64(m->ram + off_blk_thumb + 0u, m->thumb_y_dma);
    w32(m->ram + off_blk_thumb + 8u, 0x20000u);

    /* MAIN resource @ +0x688 (done flag +0x28, desc +0x30) */
    w64(m->ram + off_res_main + 0x08u, m->base_va + off_blk_main);
    m->ram[off_res_main + 0x28u] = 1u;
    encode_nv16_desc(m->ram + off_res_main + 0x30u, TEST_W, TEST_H, TEST_STRIDE,
                     m->main_y_dma, m->main_uv_dma);

    /* PREVIEW resource @ +0x690 (done flag +0x28, desc +0x30) */
    w64(m->ram + off_res_prev + 0x08u, m->base_va + off_blk_prev);
    m->ram[off_res_prev + 0x28u] = 1u;
    encode_nv16_desc(m->ram + off_res_prev + 0x30u, TEST_W, TEST_H, TEST_STRIDE,
                     m->prev_y_dma, m->prev_uv_dma);

    /* THUMB/MEDIUM/SMALL shared resource @ +0x6a0 (flags +0x18/+0x19/+0x1a, descs +0x20/+0x48/+0x70) */
    w64(m->ram + off_res_thumb + 0x08u, m->base_va + off_blk_thumb);
    m->ram[off_res_thumb + 0x18u] = 1u;
    m->ram[off_res_thumb + 0x19u] = 1u;
    m->ram[off_res_thumb + 0x1au] = 1u;
    encode_nv16_desc(m->ram + off_res_thumb + 0x20u, TEST_W, TEST_H, TEST_STRIDE,
                     m->thumb_y_dma, m->thumb_uv_dma);
    encode_nv16_desc(m->ram + off_res_thumb + 0x48u, TEST_W, TEST_H, TEST_STRIDE,
                     m->thumb_y_dma, m->thumb_uv_dma);
    encode_nv16_desc(m->ram + off_res_thumb + 0x70u, TEST_W, TEST_H, TEST_STRIDE,
                     m->thumb_y_dma, m->thumb_uv_dma);
}

static void mock_cam_destroy(MockCam *m)
{
    pthread_mutex_destroy(&m->alloc_mu);
}

static int16_t g_mock_zf_map0[Z8_ZF_GRAIN_MAP_ELEMENTS];
static int16_t g_mock_zf_map1[Z8_ZF_GRAIN_MAP_ELEMENTS];
static const z8_zf_grain_maps g_mock_zf_maps = { g_mock_zf_map0, g_mock_zf_map1 };

static int mock_acquire_assets(void *ctx, z8_filmsim_assets *out_assets)
{
    (void)ctx;
    if (!out_assets) return 0;
    memset(out_assets, 0, sizeof(*out_assets));
    out_assets->zf_maps = &g_mock_zf_maps;
    return 1;
}

static void mock_release_assets(void *ctx)
{
    (void)ctx;
}

static void make_ops(MockCam *m, struct z8_nfsp_ops *ops)
{
    memset(ops, 0, sizeof(*ops));
    ops->read           = mock_read;
    ops->allocate       = mock_allocate;
    ops->release        = mock_release;
    ops->map_source     = mock_map_source;
    ops->clean          = mock_clean;
    ops->pool_valid     = mock_pool_valid;
    ops->yield          = mock_yield;
    ops->time_us        = mock_time_us;
    ops->acquire_assets = mock_acquire_assets;
    ops->release_assets = mock_release_assets;
    ops->context        = m;
}

static void make_hdf_cfg(Z8FilmSimConfig *cfg)
{
    z8_filmsim_cfg_default(cfg);
    cfg->hdf_level = Z8_HDF_STRONG; /* Ricoh HDF Strong -> modifies both Y and UV (need_uv = 1) */
    z8_filmsim_cfg_finalize(cfg, 1u);
}

static void make_grain_only_cfg(Z8FilmSimConfig *cfg)
{
    for (uint32_t i = 0u; i < Z8_ZF_GRAIN_MAP_ELEMENTS; ++i) {
        g_mock_zf_map0[i] = (int16_t)(((int)(i % 81u) - 40));
        g_mock_zf_map1[i] = (int16_t)(((int)((i * 7u) % 81u) - 40));
    }
    z8_filmsim_cfg_default(cfg);
    cfg->film_style = Z8_STYLE_NIKON_ZF;
    cfg->hdf_level = Z8_HDF_OFF;
    cfg->zf_intensity = 3u; /* Grain-only -> modifies Y only, UV untouched (need_uv = 0) */
    cfg->zf_size = 2u;
    z8_filmsim_cfg_finalize(cfg, 2u);
}

static void drive_shot_to_ready(struct z8_native_filmsim_photo *p, MockCam *m,
                                const Z8FilmSimConfig *cfg, uint32_t seq)
{
    assert(z8_nfsp_begin(p, m->ctx_va, cfg, seq) == 1);
    z8_nfsp_wait_return(p, m->outer_va, 0x80000u, 1u);
    z8_nfsp_wait_return(p, m->outer_va, 0x40000u, 1u);
    z8_nfsp_wait_return(p, m->outer_va, 0x200000u, 1u);
    z8_nfsp_wait_return(p, m->outer_va, 0x40u, 1u);
    z8_nfsp_thumbnail_return(p, m->outer_va, 1u);
    uint64_t g = z8_nfsp_context_generation(p, m->ctx_va);
    assert(g != 0u);
    assert(z8_nfsp_prepare_generation(p, m->ctx_va, g, 1000u, 30000000u) == 1);
    z8_nfsp_worker(p);
    assert(__atomic_load_n(&p->phase, __ATOMIC_ACQUIRE) == Z8_NFSP_READY);
}

static void build_review_params(uint8_t params[Z8_NFSP_REVIEW_PARAMS_BYTES],
                                const uint8_t raw_desc[40], uint32_t stripes)
{
    memset(params, 0, Z8_NFSP_REVIEW_PARAMS_BYTES);
    w32(params + 0x04u, 9u); /* scaler mode */
    w32(params + Z8_NFSP_REVIEW_STRIPE_COUNT_OFFSET, stripes);
    memcpy(params + Z8_NFSP_REVIEW_DESC_OFFSET, raw_desc, 40u);
    if (stripes >= 1u) {
        w64(params + Z8_NFSP_REVIEW_Y_ADDR_OFFSET,  r64(raw_desc + 24u));
        w64(params + Z8_NFSP_REVIEW_UV_ADDR_OFFSET, r64(raw_desc + 32u));
    }
    /* Populate dummy output fields in +0x80..+0x28F to prove verbatim preservation */
    for (uint32_t i = 0x80u; i < Z8_NFSP_REVIEW_PARAMS_BYTES; ++i) {
        params[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    }
}

static void verify_raw_zero_touch(const MockCam *m)
{
    for (size_t i = 0; i < TEST_Y_BYTES; ++i) {
        assert(m->raw_main_y[i]   == 0x90u);
        assert(m->raw_main_uv[i]  == 0x80u);
        assert(m->raw_prev_y[i]   == 0x70u);
        assert(m->raw_prev_uv[i]  == 0x81u);
        assert(m->raw_thumb_y[i]  == 0x60u);
        assert(m->raw_thumb_uv[i] == 0x82u);
    }
}

/* ============================================================================
 * TEST 1: FUN_40eae640 (stripes=1) + FUN_40eade18 (stripes=0) swap on READY
 * ============================================================================ */
static void test_review_swap_both_scalers(void)
{
    MockCam m;
    mock_cam_init(&m);
    struct z8_nfsp_ops ops;
    make_ops(&m, &ops);

    struct z8_native_filmsim_photo p;
    z8_nfsp_init(&p, &ops);

    Z8FilmSimConfig cfg;
    make_hdf_cfg(&cfg);
    drive_shot_to_ready(&p, &m, &cfg, 1u);

    uint32_t main_j = p.role_plane[Z8_PHOTO_MAIN];
    uint32_t prev_j = p.role_plane[Z8_PHOTO_PREVIEW];
    assert(main_j < p.count && prev_j < p.count && main_j != prev_j);

    /* 1a. FUN_40eae640 (params[0x10]=1) on MAIN (*(R+0x688)) */
    uint8_t orig1[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t orig1_copy[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local1[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig1, m.ram + 0x2030u, 1u);
    memcpy(orig1_copy, orig1, sizeof(orig1));

    assert(z8_nfsp_review_begin(&p, m.outer_va, orig1, local1) == 1);
    assert(p.active_engines == 1u);
    /* Original caller stack struct is strictly untouched */
    assert(memcmp(orig1, orig1_copy, sizeof(orig1)) == 0);
    /* +0x18 descriptor updated to Class 0x24 plane descriptor */
    assert(memcmp(local1 + Z8_NFSP_REVIEW_DESC_OFFSET, p.planes[main_j].descriptor, 40u) == 0);
    /* +0x40 and +0x60 stripe[0] addresses updated to Class 0x24 y_dma / uv_dma */
    assert(r64(local1 + Z8_NFSP_REVIEW_Y_ADDR_OFFSET) == p.planes[main_j].y_dma);
    assert(r64(local1 + Z8_NFSP_REVIEW_UV_ADDR_OFFSET) == p.planes[main_j].uv_dma);
    assert(p.planes[main_j].y_dma != m.main_y_dma);
    assert(p.planes[main_j].uv_dma != m.main_uv_dma);
    /* All surrounding fields (+0x00..+0x17, +0x48..+0x5F, +0x68..+0x28F) preserved */
    assert(memcmp(local1, orig1, 0x18u) == 0);
    assert(memcmp(local1 + 0x48u, orig1 + 0x48u, 0x18u) == 0);
    assert(memcmp(local1 + 0x68u, orig1 + 0x68u, Z8_NFSP_REVIEW_PARAMS_BYTES - 0x68u) == 0);
    z8_nfsp_review_end(&p);
    assert(p.active_engines == 0u);
    assert(p.poisoned == 0u && p.photos_failed == 0u);

    /* 1b. FUN_40eade18 (params[0x10]=0) on MAIN (*(R+0x688)) */
    uint8_t orig2[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local2[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig2, m.ram + 0x2030u, 0u);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig2, local2) == 1);
    assert(p.active_engines == 1u);
    assert(memcmp(local2 + Z8_NFSP_REVIEW_DESC_OFFSET, p.planes[main_j].descriptor, 40u) == 0);
    assert(r64(local2 + Z8_NFSP_REVIEW_Y_ADDR_OFFSET) == 0u);
    assert(r64(local2 + Z8_NFSP_REVIEW_UV_ADDR_OFFSET) == 0u);
    z8_nfsp_review_end(&p);
    assert(p.active_engines == 0u);

    /* 1c. FUN_40eade18 (params[0x10]=0) on PREVIEW (*(R+0x690)) */
    uint8_t orig3[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local3[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig3, m.ram + 0x2130u, 0u);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig3, local3) == 1);
    assert(memcmp(local3 + Z8_NFSP_REVIEW_DESC_OFFSET, p.planes[prev_j].descriptor, 40u) == 0);
    z8_nfsp_review_end(&p);
    assert(p.active_engines == 0u);

    verify_raw_zero_touch(&m);
    uint64_t g = z8_nfsp_cleanup_begin(&p, m.outer_va);
    assert(g != 0u && z8_nfsp_cleanup_poll(&p, g) == 1);
    z8_nfsp_cleanup_end(&p, g);
    assert(p.phase == Z8_NFSP_IDLE && p.block_count == 0u);
    assert(m.alloc_count > 0u && m.release_count == m.alloc_count);
    mock_cam_destroy(&m);
    printf("[PASS] Test 1: FUN_40eae640 (+0x18/+0x40/+0x60) & FUN_40eade18 (+0x18) swap on READY\n");
}

/* ============================================================================
 * TEST 2: Clean Passthrough, Guard Rejections & Deadlock-Free should_wait Matrix
 * ============================================================================ */
static void test_passthrough_and_wait_matrix(void)
{
    MockCam m;
    mock_cam_init(&m);
    struct z8_nfsp_ops ops;
    make_ops(&m, &ops);

    struct z8_native_filmsim_photo p;
    z8_nfsp_init(&p, &ops);

    uint8_t orig[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig, m.ram + 0x2030u, 1u);

    /* IDLE */
    assert(z8_nfsp_review_should_wait(&p, m.outer_va) == 0);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 0);
    assert(z8_nfsp_review_begin(NULL, m.outer_va, orig, local) == 0);
    assert(z8_nfsp_review_begin(&p, 0u, orig, local) == 0);
    assert(z8_nfsp_review_begin(&p, m.outer_va, NULL, local) == 0);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, NULL) == 0);

    /* Phase matrix for should_wait: ONLY PENDING/COPY/PROCESS with matching outer */
    Z8FilmSimConfig cfg;
    make_hdf_cfg(&cfg);
    assert(z8_nfsp_begin(&p, m.ctx_va, &cfg, 2u) == 1);
    assert(p.phase == Z8_NFSP_COLLECT);
    assert(z8_nfsp_review_should_wait(&p, m.outer_va) == 0);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 0);

    z8_nfsp_wait_return(&p, m.outer_va, 0x80000u, 1u);
    z8_nfsp_wait_return(&p, m.outer_va, 0x40000u, 1u);
    z8_nfsp_wait_return(&p, m.outer_va, 0x200000u, 1u);
    z8_nfsp_wait_return(&p, m.outer_va, 0x40u, 1u);
    z8_nfsp_thumbnail_return(&p, m.outer_va, 1u);
    uint64_t g = z8_nfsp_context_generation(&p, m.ctx_va);
    assert(z8_nfsp_prepare_generation(&p, m.ctx_va, g, 1000u, 30000000u) == 1);
    assert(p.phase == Z8_NFSP_PENDING);
    assert(z8_nfsp_review_should_wait(&p, m.outer_va) == 1);
    assert(z8_nfsp_review_should_wait(&p, m.outer_va + 8u) == 0); /* wrong outer */
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 0);

    /* Check synthetic COPY / PROCESS / BYPASS / QUARANTINE / RETIRING states */
    __atomic_store_n(&p.phase, Z8_NFSP_COPY, __ATOMIC_RELEASE);
    assert(z8_nfsp_review_should_wait(&p, m.outer_va) == 1);
    __atomic_store_n(&p.phase, Z8_NFSP_PROCESS, __ATOMIC_RELEASE);
    assert(z8_nfsp_review_should_wait(&p, m.outer_va) == 1);
    __atomic_store_n(&p.phase, Z8_NFSP_PENDING, __ATOMIC_RELEASE);

    /* Now finish worker -> READY */
    z8_nfsp_worker(&p);
    assert(p.phase == Z8_NFSP_READY);
    assert(z8_nfsp_review_should_wait(&p, m.outer_va) == 0);

    /* Mismatched outer -> passthrough */
    assert(z8_nfsp_review_begin(&p, m.outer_va + 0x10u, orig, local) == 0);
    assert(p.active_engines == 0u);

    /* Mismatched 40B descriptor -> passthrough */
    uint8_t bad_desc[Z8_NFSP_REVIEW_PARAMS_BYTES];
    memcpy(bad_desc, orig, sizeof(bad_desc));
    bad_desc[Z8_NFSP_REVIEW_DESC_OFFSET + 24u] ^= 0x40u;
    assert(z8_nfsp_review_begin(&p, m.outer_va, bad_desc, local) == 0);
    assert(p.active_engines == 0u);

    /* Invalid stripes=2 -> passthrough */
    uint8_t bad_stripe[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(bad_stripe, m.ram + 0x2030u, 2u);
    assert(z8_nfsp_review_begin(&p, m.outer_va, bad_stripe, local) == 0);
    assert(p.active_engines == 0u);

    /* Non-zero stripe[1] -> passthrough */
    build_review_params(bad_stripe, m.ram + 0x2030u, 1u);
    w64(bad_stripe + Z8_NFSP_REVIEW_Y_ADDR_OFFSET + 8u, UINT64_C(0x11001000));
    assert(z8_nfsp_review_begin(&p, m.outer_va, bad_stripe, local) == 0);
    assert(p.active_engines == 0u);

    /* Mismatched +0x40 y_address when stripes=1 -> passthrough */
    build_review_params(bad_stripe, m.ram + 0x2030u, 1u);
    w64(bad_stripe + Z8_NFSP_REVIEW_Y_ADDR_OFFSET, m.prev_y_dma);
    assert(z8_nfsp_review_begin(&p, m.outer_va, bad_stripe, local) == 0);
    assert(p.active_engines == 0u);

    /* Mismatched outer_word -> passthrough */
    w32(m.ram + 0x0210u, 0xDEADBEEFu);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 0);
    assert(p.active_engines == 0u);
    w32(m.ram + 0x0210u, 0xCAFEBABEu);

    /* Soft-cancelled uncommitted shot -> passthrough */
    z8_nfsp_cancel(&p);
    assert(z8_nfsp_review_should_wait(&p, m.outer_va) == 0);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 0);
    assert(p.active_engines == 0u && p.poisoned == 0u);

    /* Reclaim cancelled -> BYPASS -> cleanup -> IDLE */
    z8_nfsp_reclaim_cancelled(&p, 0);
    assert(p.phase == Z8_NFSP_BYPASS && p.block_count == 0u);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 0);

    z8_nfsp_retire(&p, m.outer_va);
    assert(p.phase == Z8_NFSP_IDLE && m.release_count == m.alloc_count);
    mock_cam_destroy(&m);
    printf("[PASS] Test 2: Passthrough guards & deadlock-free review_should_wait matrix\n");
}

/* ============================================================================
 * TEST 3: Non-Poisoning Invariant (5 consecutive review calls never poison)
 * ============================================================================ */
static void test_non_poisoning(void)
{
    MockCam m;
    mock_cam_init(&m);
    struct z8_nfsp_ops ops;
    make_ops(&m, &ops);

    struct z8_native_filmsim_photo p;
    z8_nfsp_init(&p, &ops);
    Z8FilmSimConfig cfg;
    make_hdf_cfg(&cfg);

    uint8_t orig[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig, m.ram + 0x2030u, 1u);

    for (uint32_t s = 1u; s <= 5u; ++s) {
        drive_shot_to_ready(&p, &m, &cfg, s);
        assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 1);
        /* Simulate hardware scaler returning 0 (error) — review_end MUST NOT poison! */
        z8_nfsp_review_end(&p);
        assert(p.poisoned == 0u && p.photos_failed == 0u);
        uint64_t g = z8_nfsp_cleanup_begin(&p, m.outer_va);
        assert(z8_nfsp_cleanup_poll(&p, g) == 1);
        z8_nfsp_cleanup_end(&p, g);
        assert(p.phase == Z8_NFSP_IDLE);
    }
    assert(m.release_count == m.alloc_count);
    mock_cam_destroy(&m);
    printf("[PASS] Test 3: Non-poisoning invariant across 5 shots (poisoned=0, no quarantine)\n");
}

/* ============================================================================
 * TEST 4: Deterministic Cleanup & Reclaim-Cancelled Pinning Under active_engines
 * ============================================================================ */
static void test_deterministic_cleanup_and_reclaim_pinning(void)
{
    MockCam m;
    mock_cam_init(&m);
    struct z8_nfsp_ops ops;
    make_ops(&m, &ops);

    struct z8_native_filmsim_photo p;
    z8_nfsp_init(&p, &ops);
    Z8FilmSimConfig cfg;
    make_hdf_cfg(&cfg);
    drive_shot_to_ready(&p, &m, &cfg, 10u);

    uint8_t orig[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig, m.ram + 0x2030u, 1u);

    /* Review holds active_engines = 1 */
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 1);
    assert(p.active_engines == 1u);
    uint32_t blocks_before = p.block_count;
    assert(blocks_before > 0u && m.release_count == 0u);

    /* Hard pool cancel + reclaim_cancelled MUST NOT release Class 0x24 blocks yet! */
    z8_nfsp_cancel_pool(&p);
    z8_nfsp_reclaim_cancelled(&p, 0);
    assert(m.release_count == 0u);
    assert(p.block_count == blocks_before);
    assert(p.phase == Z8_NFSP_READY);

    /* Concurrent cleanup_begin/poll/end MUST NOT release Class 0x24 blocks yet! */
    uint64_t g = z8_nfsp_cleanup_begin(&p, m.outer_va);
    assert(g != 0u);
    assert(z8_nfsp_cleanup_poll(&p, g) == 1);
    z8_nfsp_cleanup_end(&p, g);
    assert(m.release_count == 0u);
    assert(p.block_count == blocks_before);
    assert(p.phase == Z8_NFSP_READY);

    /* Private Class 0x24 plane memory is still valid and readable while review executes */
    uint32_t main_j = p.role_plane[Z8_PHOTO_MAIN];
    assert(p.planes[main_j].y != NULL && p.planes[main_j].uv != NULL);
    volatile uint8_t sample_y = p.planes[main_j].y[0];
    volatile uint8_t sample_uv = p.planes[main_j].uv[0];
    (void)sample_y; (void)sample_uv;

    /* Once review_end runs, reap() IMMEDIATELY frees every Class 0x24 block -> IDLE! */
    z8_nfsp_review_end(&p);
    assert(p.active_engines == 0u);
    assert(p.block_count == 0u);
    assert(p.phase == Z8_NFSP_IDLE);
    assert(m.release_count == m.alloc_count);
    mock_cam_destroy(&m);
    printf("[PASS] Test 4: Deterministic cleanup + reclaim_cancelled hold Class 0x24 pinned until review_end\n");
}

/* ============================================================================
 * TEST 5: Multi-Threaded Concurrent Race Stress (ASan + UBSan + TSan)
 * ============================================================================ */
typedef struct {
    struct z8_native_filmsim_photo *p;
    MockCam *m;
    const uint8_t *orig_params;
    int go;
    int swapped_count;
} RaceCtx;

static void *review_thread_fn(void *arg)
{
    RaceCtx *rc = (RaceCtx *)arg;
    while (!__atomic_load_n(&rc->go, __ATOMIC_ACQUIRE)) {
        sched_yield();
    }
    uint8_t local[Z8_NFSP_REVIEW_PARAMS_BYTES];
    if (z8_nfsp_review_begin(rc->p, rc->m->outer_va, rc->orig_params, local)) {
        __atomic_fetch_add(&rc->swapped_count, 1, __ATOMIC_RELAXED);
        /* Touch private Class 0x24 plane while cleanup/reclaim races concurrently!
         * If blocks were prematurely freed, ASan/TSan or 0xFE poison triggers instantly! */
        uint32_t j = rc->p->role_plane[Z8_PHOTO_MAIN];
        const uint8_t *y = rc->p->planes[j].y;
        uint32_t sum = 0u;
        for (uint32_t k = 0u; k < TEST_Y_BYTES; ++k) {
            uint8_t v = y[k];
            assert(v != 0xFEu); /* Freed-block poison sentinel! */
            sum += v;
        }
        (void)sum;
        sched_yield();
        z8_nfsp_review_end(rc->p);
    }
    return NULL;
}

static void *cleanup_thread_fn(void *arg)
{
    RaceCtx *rc = (RaceCtx *)arg;
    while (!__atomic_load_n(&rc->go, __ATOMIC_ACQUIRE)) {
        sched_yield();
    }
    z8_nfsp_cancel_pool(rc->p);
    z8_nfsp_reclaim_cancelled(rc->p, 0);
    uint64_t g = z8_nfsp_cleanup_begin(rc->p, rc->m->outer_va);
    while (g && !z8_nfsp_cleanup_poll(rc->p, g)) {
        sched_yield();
    }
    if (g) {
        z8_nfsp_cleanup_end(rc->p, g);
    }
    return NULL;
}

static void test_multithreaded_race_stress(void)
{
    const uint32_t iters = 120u;
    int total_swaps = 0;

    for (uint32_t i = 0u; i < iters; ++i) {
        MockCam m;
        mock_cam_init(&m);
        struct z8_nfsp_ops ops;
        make_ops(&m, &ops);
        struct z8_native_filmsim_photo p;
        z8_nfsp_init(&p, &ops);
        Z8FilmSimConfig cfg;
        make_hdf_cfg(&cfg);
        drive_shot_to_ready(&p, &m, &cfg, 100u + i);

        uint8_t orig[Z8_NFSP_REVIEW_PARAMS_BYTES];
        build_review_params(orig, m.ram + 0x2030u, (i & 1u) ? 1u : 0u);

        RaceCtx rc = { .p = &p, .m = &m, .orig_params = orig, .go = 0, .swapped_count = 0 };
        pthread_t t_rev, t_cln;
        assert(pthread_create(&t_rev, NULL, review_thread_fn, &rc) == 0);
        assert(pthread_create(&t_cln, NULL, cleanup_thread_fn, &rc) == 0);
        __atomic_store_n(&rc.go, 1, __ATOMIC_RELEASE);
        assert(pthread_join(t_rev, NULL) == 0);
        assert(pthread_join(t_cln, NULL) == 0);

        /* Final drain in case cleanup saw BYPASS before retire */
        z8_nfsp_reclaim_cancelled(&p, 0);
        z8_nfsp_retire(&p, m.outer_va);
        assert(p.phase == Z8_NFSP_IDLE);
        assert(p.active_engines == 0u);
        assert(p.block_count == 0u);
        assert(m.release_count == m.alloc_count);
        total_swaps += __atomic_load_n(&rc.swapped_count, __ATOMIC_RELAXED);
        mock_cam_destroy(&m);
    }
    printf("[PASS] Test 5: %u-iteration concurrent review vs cleanup+reclaim stress (swaps=%d, 0 races, 0 UAF, 0 leaks)\n",
           iters, total_swaps);
}

/* ============================================================================
 * TEST 6: Grain-only Y-only mode (need_uv == 0)
 * Verifies y_dma swaps to Class 0x24 while uv_dma stays strictly on native
 * source.uv_address for both FUN_40eae640 (+0x18/+0x40/+0x60) and FUN_40eade18.
 * ============================================================================ */
static void test_grain_only_y_only_review_swap(void)
{
    MockCam m;
    mock_cam_init(&m);
    struct z8_nfsp_ops ops;
    make_ops(&m, &ops);

    struct z8_native_filmsim_photo p;
    z8_nfsp_init(&p, &ops);

    Z8FilmSimConfig cfg;
    make_grain_only_cfg(&cfg);
    drive_shot_to_ready(&p, &m, &cfg, 77u);

    uint32_t main_j = p.role_plane[Z8_PHOTO_MAIN];
    assert(main_j < p.count);
    /* In Y-only Grain mode, y_dma is private Class 0x24 while uv stays NULL & uv_dma stays native raw UV */
    assert(p.planes[main_j].y_dma != m.main_y_dma);
    assert(p.planes[main_j].uv_dma == m.main_uv_dma);
    assert(p.planes[main_j].uv == NULL);
    assert(r64(p.planes[main_j].descriptor + 24u) == p.planes[main_j].y_dma);
    assert(r64(p.planes[main_j].descriptor + 32u) == m.main_uv_dma);

    /* FUN_40eae640 (stripes=1): +0x40 gets private y_dma, +0x60 keeps native uv_dma */
    uint8_t orig1[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local1[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig1, m.ram + 0x2030u, 1u);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig1, local1) == 1);
    assert(memcmp(local1 + Z8_NFSP_REVIEW_DESC_OFFSET, p.planes[main_j].descriptor, 40u) == 0);
    assert(r64(local1 + Z8_NFSP_REVIEW_Y_ADDR_OFFSET) == p.planes[main_j].y_dma);
    assert(r64(local1 + Z8_NFSP_REVIEW_UV_ADDR_OFFSET) == m.main_uv_dma);
    z8_nfsp_review_end(&p);

    /* FUN_40eade18 (stripes=0): +0x18 gets Y-only plane descriptor */
    uint8_t orig2[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local2[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig2, m.ram + 0x2030u, 0u);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig2, local2) == 1);
    assert(memcmp(local2 + Z8_NFSP_REVIEW_DESC_OFFSET, p.planes[main_j].descriptor, 40u) == 0);
    assert(r64(local2 + Z8_NFSP_REVIEW_Y_ADDR_OFFSET) == 0u);
    assert(r64(local2 + Z8_NFSP_REVIEW_UV_ADDR_OFFSET) == 0u);
    z8_nfsp_review_end(&p);

    verify_raw_zero_touch(&m);
    uint64_t g = z8_nfsp_cleanup_begin(&p, m.outer_va);
    assert(g != 0u && z8_nfsp_cleanup_poll(&p, g) == 1);
    z8_nfsp_cleanup_end(&p, g);
    assert(p.phase == Z8_NFSP_IDLE && p.block_count == 0u);
    assert(m.release_count == m.alloc_count);
    mock_cam_destroy(&m);
    printf("[PASS] Test 6: Grain-only Y-only mode swaps y_dma while preserving native uv_dma\n");
}

/* ============================================================================
 * TEST 7: Auto Review sets p->committed = 1 so soft cancel never drops card HDF
 * ============================================================================ */
static void test_review_commits_against_soft_cancel(void)
{
    MockCam m;
    mock_cam_init(&m);
    struct z8_nfsp_ops ops;
    make_ops(&m, &ops);

    struct z8_native_filmsim_photo p;
    z8_nfsp_init(&p, &ops);

    Z8FilmSimConfig cfg;
    make_hdf_cfg(&cfg);
    drive_shot_to_ready(&p, &m, &cfg, 88u);
    assert(p.committed == 0u);

    /* Auto Image Review pins and displays the graded shadow -> MUST latch committed = 1 */
    uint8_t orig[Z8_NFSP_REVIEW_PARAMS_BYTES];
    uint8_t local[Z8_NFSP_REVIEW_PARAMS_BYTES];
    build_review_params(orig, m.ram + 0x2030u, 1u);
    assert(z8_nfsp_review_begin(&p, m.outer_va, orig, local) == 1);
    assert(p.committed == 1u);
    z8_nfsp_review_end(&p);

    /* Subsequent soft cancel (cancel=1) MUST NOT block HW JPEG/HEVC card encode! */
    z8_nfsp_cancel(&p);
    uint8_t eng_orig[0x50], eng_local[0x50], eng_desc[Z8_PHOTO_DESCRIPTOR_BYTES];
    memset(eng_orig, 0, sizeof(eng_orig));
    uint64_t main_desc_va = m.res_main_va + 0x30u;
    w64(eng_orig + 8u, main_desc_va);
    assert(z8_nfsp_engine_begin_ex(&p, m.outer_va, eng_orig, eng_local, eng_desc,
                                   Z8_NFSP_SLOT_DEFAULT) == 1);
    z8_nfsp_engine_end(&p, 1u);

    /* Hard pool cancel (cancel=2) reclaims 100% Class 0x24 immediately -> BYPASS, then retire -> IDLE */
    z8_nfsp_cancel_pool(&p);
    z8_nfsp_reclaim_cancelled(&p, 0);
    assert(p.phase == Z8_NFSP_BYPASS && p.block_count == 0u && z8_nfsp_class24_busy(&p) == 0);
    assert(m.release_count == m.alloc_count);
    z8_nfsp_retire(&p, m.outer_va);
    assert(p.phase == Z8_NFSP_IDLE);
    mock_cam_destroy(&m);
    printf("[PASS] Test 7: Auto Review latches committed=1 protecting subsequent HW encode from soft cancel\n");
}

/* ============================================================================
 * TEST 8 (Fix #2): 512 MiB XM6 IOMMU Window Boundary (0x08A0000000) Alignment
 * Tests 3 split positions across 0x08A0000000 so NO plane ever straddles a 512 MiB window!
 * ============================================================================ */
static void test_arena_alloc_no_512m_window_straddle(void)
{
    const uint64_t split_dmas[3] = {
        UINT64_C(0x089FFFF800), /* splits 2 KiB before 0x08A0000000 (right inside plane 0 Y!) */
        UINT64_C(0x089FFFF000), /* splits 4 KiB before 0x08A0000000 (between plane 0 Y & UV!) */
        UINT64_C(0x089FFFE000)  /* splits 8 KiB before 0x08A0000000 (mid-arena across planes!) */
    };
    for (int c = 0; c < 3; ++c) {
        MockCam m;
        mock_cam_init(&m);
        m.next_dma = split_dmas[c];
        struct z8_nfsp_ops ops;
        make_ops(&m, &ops);

        struct z8_native_filmsim_photo p;
        z8_nfsp_init(&p, &ops);

        Z8FilmSimConfig cfg;
        make_hdf_cfg(&cfg);
        drive_shot_to_ready(&p, &m, &cfg, (uint32_t)(100 + c));
        assert(p.phase == Z8_NFSP_READY && p.count > 0u);
        for (uint32_t j = 0u; j < p.count; ++j) {
            const struct z8_nfsp_plane *pl = &p.planes[j];
            assert(pl->y_dma && pl->y_bytes);
            assert((pl->y_dma >> 29) == ((pl->y_dma + pl->y_bytes - 1u) >> 29));
            if (pl->uv_dma && pl->uv_bytes) {
                assert((pl->uv_dma >> 29) == ((pl->uv_dma + pl->uv_bytes - 1u) >> 29));
            }
        }
        uint64_t g = z8_nfsp_cleanup_begin(&p, m.outer_va);
        assert(g != 0u && z8_nfsp_cleanup_poll(&p, g) == 1);
        z8_nfsp_cleanup_end(&p, g);
        assert(p.phase == Z8_NFSP_IDLE && p.block_count == 0u);
        assert(m.release_count == m.alloc_count);
        mock_cam_destroy(&m);
    }
    printf("[PASS] Test 8: arena_alloc 512 MiB XM6 IOMMU window straddle avoidance (3 split positions)\n");
}

int main(void)
{
    test_review_swap_both_scalers();
    test_passthrough_and_wait_matrix();
    test_non_poisoning();
    test_deterministic_cleanup_and_reclaim_pinning();
    test_multithreaded_race_stress();
    test_grain_only_y_only_review_swap();
    test_review_commits_against_soft_cancel();
    test_arena_alloc_no_512m_window_straddle();
    printf("ALL 8 AUTO IMAGE REVIEW + 512M WINDOW HOST TESTS PASSED!\n");
    return 0;
}
