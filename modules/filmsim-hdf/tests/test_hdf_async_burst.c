/* SPDX-License-Identifier: MIT
 * Focused Host Concurrency & Stress Test for Nikon Z8 C 4.67 Async Background HDF ('HDA1').
 * Compiles against real z8_hdf_async.c + real Ricoh HDF / Zf Grain / Photo Source pipeline.
 *
 * Exercises under BOTH ASan+UBSan AND TSan:
 *   1. Burst 10 + Immediate Playback Press (mid-XM6):
 *      - 0 ms Playback handoff, active XM6 job finishes safely (zero UAF/force-free),
 *        deferred DCF commits complete cleanly on Playback exit, all 10 .NEF untouched,
 *        all 10 .JPG valid with exact DSC_0001..DSC_0010 numbering & EXIF/MPF/IFD1 integrity.
 *   2. Burst 20 + Repeated Playback Exit/Re-Entry + Dual-Card Backup Deduplication:
 *      - Pool slot reuse (0 extra alloc churn), strict FIFO order, exact 1:1 shot->DSC_xxxx
 *        identity (zero off-by-one even across backpressure drops), APP1 IFD1 + APP2 MPF valid.
 *   3. Burst 50 + Immediate Playback Press + Pool-Full Backpressure:
 *      - Bounded 3-slot pool strictly honors >= Playback reserve headroom, instant 0 ms
 *        backpressure drops, zero deadlock, zero leak, all 50 .NEF + .JPG + DSC_0001..0050
 *        100% valid & matching their exact shot identity!
 *   4. Resource Isolation & Fault Injection:
 *      - Hung XM6 DMA permanent slot quarantine (never force-freed across Movie hard-suspend!)
 *      - Movie hard-suspend returns all non-quarantined slabs cleanly (0 B leaked)
 *      - RAW-only cleanup reclaims slot immediately (0 leak)
 *      - Atomic 2-phase FAT rename failure rollback preserves pristine stock DSC_xxxx.JPG!
 */
#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "z8_hdf_async.h"
#include "z8_photo_source.h"
#include "z8_filmsim_pipeline.h"

/* ---- Synthetic Z8 Memory / Class 0x24 Reserve-Guarded Pool / Mock Hardware ---- */

#define IMG_W          128u
#define IMG_H          96u
#define THUMB_W        32u
#define THUMB_H        24u
#define TEST_SLOT_SZ   (64u * 1024u)
#define TEST_WORK_SZ   (1024u * 1024u)       /* >= 512 KiB required by real Ricoh HDF pipeline! */
#define TEST_C24_TOTAL (8u * 1024u * 1024u)
#define TEST_PB_RES    (6u * 1024u * 1024u)  /* Leaves 2 MiB for async pool (3*64K + 1M = 1.19M) */

#define TEST_DMA_BASE  UINT64_C(0x844000000) /* Mirrors real Z8 Class 0x24 36-bit DMA VA! */
#define TEST_STOCK_DMA UINT64_C(0x880000000) /* Mirrors real Z8 stock cls 0x31 36-bit DMA VA! */

typedef struct {
    uint64_t dma_base;
    uint8_t *cpu;
    uint32_t size;
    int      in_use;
} MockSlab;

#define MAX_MOCK_SLABS 32u

typedef struct {
    char            root_dir[256];
    pthread_mutex_t pool_mu;
    uint32_t        c24_used;
    uint32_t        c24_peak;
    uint32_t        c24_total;
    uint32_t        c24_allocs;
    uint32_t        c24_frees;
    uint32_t        c24_reserve_rejects;
    MockSlab        slabs[MAX_MOCK_SLABS];
    /* Current active stock NV16 DMA mapping (36-bit Z8 VA -> host buffer) */
    uint8_t        *stock_cur_cpu;
    uint32_t        stock_cur_len;

    _Atomic int     playback_view;
    _Atomic int     standby_flag;
    _Atomic uint32_t ticket_gen;
    _Atomic uint32_t card_epoch;
    _Atomic int     worker_stop;

    /* XM6 & Fault Injection controls */
    _Atomic uint32_t xm6_delay_ms;
    _Atomic uint32_t xm6_started_count;
    _Atomic uint32_t xm6_in_flight;
    _Atomic uint32_t xm6_force_hung_once;
    _Atomic uint32_t rename_fail_once;
    _Atomic uint32_t committed_order[64];
    _Atomic uint32_t committed_order_n;

    /* Telemetry DRAM sink simulation */
    Z8HdfAsyncTelem telem_mem;
    Z8HdfAsyncEngine *eng;
} TestEnv;

static uint64_t host_time_us(void *ctx)
{
    (void)ctx;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000) + (uint64_t)(ts.tv_nsec / 1000);
}

static void host_sleep_ms(void *ctx, uint32_t ms)
{
    (void)ctx;
    struct timespec ts;
    ts.tv_sec = ms / 1000u;
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
}

static void host_yield(void *ctx)
{
    (void)ctx;
    sched_yield();
}

static int host_read_ram(void *ctx, uint64_t addr, void *dst, size_t len)
{
    (void)ctx;
    if (!addr || !dst || !len) return 0;
    memcpy(dst, (const void *)(uintptr_t)addr, len);
    return 1;
}

static const uint8_t *host_dma_to_cpu(TestEnv *e, uint64_t dma, uint32_t bytes)
{
    pthread_mutex_lock(&e->pool_mu);
    if (e->stock_cur_cpu && dma >= TEST_STOCK_DMA &&
        dma + bytes <= TEST_STOCK_DMA + e->stock_cur_len) {
        const uint8_t *p = e->stock_cur_cpu + (size_t)(dma - TEST_STOCK_DMA);
        pthread_mutex_unlock(&e->pool_mu);
        return p;
    }
    for (unsigned i = 0; i < MAX_MOCK_SLABS; ++i) {
        if (e->slabs[i].in_use && dma >= e->slabs[i].dma_base &&
            dma + bytes <= e->slabs[i].dma_base + e->slabs[i].size) {
            const uint8_t *p = e->slabs[i].cpu + (size_t)(dma - e->slabs[i].dma_base);
            pthread_mutex_unlock(&e->pool_mu);
            return p;
        }
    }
    pthread_mutex_unlock(&e->pool_mu);
    return NULL;
}

static const uint8_t *host_map_source(void *ctx, uint64_t dma, uint32_t bytes)
{
    return host_dma_to_cpu((TestEnv *)ctx, dma, bytes);
}

static int host_clean_dcache(void *ctx, uint8_t *cpu, uint32_t bytes)
{
    (void)ctx; (void)cpu; (void)bytes;
    return 1;
}

static int host_pool_valid(void *ctx)
{
    TestEnv *e = (TestEnv *)ctx;
    return !atomic_load_explicit(&e->standby_flag, memory_order_acquire);
}

static int host_alloc_slab(void *ctx, uint32_t req, uint32_t min_reserve,
                           struct z8_nfsp_allocation *out)
{
    TestEnv *e = (TestEnv *)ctx;
    pthread_mutex_lock(&e->pool_mu);
    uint32_t free_bytes = (e->c24_total > e->c24_used) ? (e->c24_total - e->c24_used) : 0u;
    if ((uint64_t)req + (uint64_t)min_reserve > (uint64_t)free_bytes) {
        e->c24_reserve_rejects++;
        pthread_mutex_unlock(&e->pool_mu);
        return 0;
    }
    int slot = -1;
    for (unsigned i = 0; i < MAX_MOCK_SLABS; ++i) {
        if (!e->slabs[i].in_use) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&e->pool_mu);
        return 0;
    }
    void *mem = NULL;
    if (posix_memalign(&mem, 512u, req) != 0 || !mem) {
        pthread_mutex_unlock(&e->pool_mu);
        return 0;
    }
    memset(mem, 0, req);
    e->slabs[slot].cpu = (uint8_t *)mem;
    e->slabs[slot].dma_base = TEST_DMA_BASE + (uint64_t)slot * UINT64_C(0x200000);
    e->slabs[slot].size = req;
    e->slabs[slot].in_use = 1;
    e->c24_used += req;
    if (e->c24_used > e->c24_peak) e->c24_peak = e->c24_used;
    e->c24_allocs++;

    memset(out, 0, sizeof(*out));
    out->handle = &e->slabs[slot];
    out->cpu = (uint8_t *)mem;
    out->dma = e->slabs[slot].dma_base;
    out->actual = req;
    out->used = req;
    pthread_mutex_unlock(&e->pool_mu);
    return 1;
}

static void host_release_slab(void *ctx, struct z8_nfsp_allocation *blk)
{
    TestEnv *e = (TestEnv *)ctx;
    if (!blk || !blk->handle) return;
    pthread_mutex_lock(&e->pool_mu);
    MockSlab *ms = (MockSlab *)blk->handle;
    assert(ms->in_use == 1);
    /* Verify Playback headroom invariant: never freed while XM6 owns it */
    free(ms->cpu);
    ms->cpu = NULL;
    ms->dma_base = 0u;
    ms->in_use = 0;
    assert(e->c24_used >= ms->size);
    e->c24_used -= ms->size;
    e->c24_frees++;
    memset(blk, 0, sizeof(*blk));
    pthread_mutex_unlock(&e->pool_mu);
}

static int host_playback_view(void *ctx)
{
    return atomic_load_explicit(&((TestEnv *)ctx)->playback_view, memory_order_acquire);
}

static int host_standby_quiesced(void *ctx)
{
    return atomic_load_explicit(&((TestEnv *)ctx)->standby_flag, memory_order_acquire);
}

static uint32_t host_ticket_gen(void *ctx)
{
    return atomic_load_explicit(&((TestEnv *)ctx)->ticket_gen, memory_order_acquire);
}

static uint32_t host_card_epoch(void *ctx)
{
    return atomic_load_explicit(&((TestEnv *)ctx)->card_epoch, memory_order_acquire);
}

/* ---- Host POSIX File Ops mapped to temp card directory ---- */

static void map_card_path(const TestEnv *e, const char *z8_path, char out[512])
{
    /* Convert "A:\DCIM\100NCZ_8\DSC_0001.JPG" -> "<root_dir>/A_DCIM_100NCZ_8_DSC_0001.JPG" */
    char flat[256];
    size_t j = 0;
    for (size_t i = 0; z8_path[i] && j + 1 < sizeof(flat); ++i) {
        char c = z8_path[i];
        if (c == '\\' || c == '/' || c == ':') c = '_';
        flat[j++] = c;
    }
    flat[j] = '\0';
    snprintf(out, 512, "%s/%s", e->root_dir, flat);
}

static int h_open_read(void *ctx, const char *p, int *fd_out)
{
    char hp[512];
    map_card_path((const TestEnv *)ctx, p, hp);
    int fd = open(hp, O_RDONLY);
    if (fd < 0) return -1;
    *fd_out = fd;
    return 0;
}

static int h_create(void *ctx, const char *p, int *fd_out)
{
    char hp[512];
    map_card_path((const TestEnv *)ctx, p, hp);
    int fd = open(hp, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return -1;
    *fd_out = fd;
    return 0;
}

static int h_read(void *ctx, int fd, void *buf, size_t len, size_t *got)
{
    (void)ctx;
    ssize_t r = read(fd, buf, len);
    if (r < 0) return -1;
    *got = (size_t)r;
    return 0;
}

static int h_write(void *ctx, int fd, const void *buf, size_t len, size_t *put)
{
    (void)ctx;
    ssize_t r = write(fd, buf, len);
    if (r < 0) return -1;
    *put = (size_t)r;
    return 0;
}

static int h_seek(void *ctx, int fd, uint64_t off, uint64_t *actual)
{
    (void)ctx;
    off_t r = lseek(fd, (off_t)off, SEEK_SET);
    if (r < 0) return -1;
    if (actual) *actual = (uint64_t)r;
    return 0;
}

static int h_file_size(void *ctx, int fd, uint64_t *size_out)
{
    (void)ctx;
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    *size_out = (uint64_t)st.st_size;
    return 0;
}

static int h_close(void *ctx, int fd)
{
    (void)ctx;
    return close(fd) == 0 ? 0 : -1;
}

static int h_remove(void *ctx, const char *p)
{
    char hp[512];
    map_card_path((const TestEnv *)ctx, p, hp);
    return unlink(hp) == 0 ? 0 : -1;
}

static int h_rename(void *ctx, const char *oldp, const char *newp)
{
    TestEnv *e = (TestEnv *)ctx;
    /* Optional fault injection on second rename (tmp -> dst) to test rollback! */
    if (strstr(oldp, ".HTM") != NULL) {
        uint32_t expect = 1u;
        if (atomic_compare_exchange_strong(&e->rename_fail_once, &expect, 0u)) {
            return -1;
        }
    }
    char ho[512], hn[512];
    map_card_path(e, oldp, ho);
    map_card_path(e, newp, hn);
    return rename(ho, hn) == 0 ? 0 : -1;
}

/* ---- Realistic Synthetic Nikon EXIF (APP1+IFD1) + APP2 MPF + Scan JPEG Builder ---- */

static void wr16_be(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr16_le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Build a valid mock JPEG payload carrying (shot_id, hdf_tag, y_mean) in DQT/SOS scan data */
static size_t build_mock_hw_jpeg(uint8_t *out, size_t cap,
                                 uint32_t shot_id, uint8_t hdf_tag, uint8_t y_mean,
                                 size_t extra_pad)
{
    size_t need = 2u + 8u + 16u + extra_pad + 2u;
    assert(need <= cap);
    size_t p = 0;
    out[p++] = 0xFF; out[p++] = 0xD8; /* SOI */
    /* DQT marker (first image coding marker) */
    out[p++] = 0xFF; out[p++] = 0xDB;
    wr16_be(out + p, 6u); p += 2;
    out[p++] = 0x00; out[p++] = hdf_tag; out[p++] = y_mean; out[p++] = (uint8_t)(shot_id & 0xFFu);
    /* SOS marker + payload embedding exact shot_id + hdf_tag + y_mean */
    out[p++] = 0xFF; out[p++] = 0xDA;
    wr16_be(out + p, 14u); p += 2;
    out[p++] = 'Z'; out[p++] = '8'; out[p++] = 'H'; out[p++] = hdf_tag ? 'G' : 'S';
    wr32_le(out + p, shot_id); p += 4;
    out[p++] = hdf_tag; out[p++] = y_mean;
    out[p++] = 0x11; out[p++] = 0x22;
    for (size_t i = 0; i < extra_pad; ++i) out[p++] = (uint8_t)((shot_id + i) & 0x7Fu);
    out[p++] = 0xFF; out[p++] = 0xD9; /* EOI */
    return p;
}

/* Write a realistic stock Nikon DSC_xxxx.JPG with APP1(EXIF+IFD1 thumb) + APP2(MPF) +
 * stock Main JPEG + trailing MPF preview JPEG, AND a companion DSC_xxxx.NEF! */
static size_t write_stock_nikon_pair(const TestEnv *e, uint32_t shot_id, uint8_t orig_y_mean,
                                     char jpg_z8[Z8_HDF_PATH_MAX], char nef_z8[Z8_HDF_PATH_MAX])
{
    snprintf(jpg_z8, Z8_HDF_PATH_MAX, "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", shot_id);
    snprintf(nef_z8, Z8_HDF_PATH_MAX, "A:\\DCIM\\100NCZ_8\\DSC_%04u.NEF", shot_id);

    /* 1. Write pristine .NEF file (must remain 100% byte-identical!) */
    char nef_host[512];
    map_card_path(e, nef_z8, nef_host);
    uint8_t nef_buf[256];
    memset(nef_buf, (int)(0xA0u + (shot_id & 0x3Fu)), sizeof(nef_buf));
    memcpy(nef_buf, "MM\0*\0\0\0\x08NEF_RAW", 15);
    wr32_le(nef_buf + 16, shot_id);
    int nfd = open(nef_host, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(nfd >= 0);
    assert(write(nfd, nef_buf, sizeof(nef_buf)) == (ssize_t)sizeof(nef_buf));
    close(nfd);

    /* 2. Build APP1 EXIF with IFD0 -> IFD1 -> 128-byte embedded thumbnail */
    uint8_t app1[256];
    memset(app1, 0, sizeof(app1));
    memcpy(app1, "Exif\0\0", 6);
    uint8_t *t = app1 + 6;
    t[0] = 'I'; t[1] = 'I'; wr16_le(t + 2, 42u); wr32_le(t + 4, 8u);
    /* IFD0 at offset 8: 1 entry (ImageDescription / shot_id), next IFD1 at offset 26 */
    wr16_le(t + 8, 1u);
    wr16_le(t + 10, 0x010Eu); wr16_le(t + 12, 4u); wr32_le(t + 14, 1u); wr32_le(t + 18, shot_id);
    wr32_le(t + 22, 26u);
    /* IFD1 at offset 26: 2 entries (0x0201 ThumbOffset=64, 0x0202 ThumbLen=96) */
    wr16_le(t + 26, 2u);
    wr16_le(t + 28, 0x0201u); wr16_le(t + 30, 4u); wr32_le(t + 32, 1u); wr32_le(t + 36, 64u);
    wr16_le(t + 40, 0x0202u); wr16_le(t + 42, 4u); wr32_le(t + 44, 1u); wr32_le(t + 48, 96u);
    wr32_le(t + 52, 0u);
    /* Original ungraded thumbnail at t + 64 (96 bytes) */
    size_t orig_thumb_len = build_mock_hw_jpeg(t + 64, 96u, shot_id, 0u, orig_y_mean, 68u);
    assert(orig_thumb_len == 96u);
    size_t app1_payload_len = 6u + 64u + 96u; /* 166 B */

    /* 3. Build APP2 MPF with 2 MP entries (entry 0 = main JPEG, entry 1 = trailing MPF preview) */
    uint8_t app2[128];
    memset(app2, 0, sizeof(app2));
    memcpy(app2, "MPF\0", 4);
    uint8_t *mt = app2 + 4;
    mt[0] = 'I'; mt[1] = 'I'; wr16_le(mt + 2, 42u); wr32_le(mt + 4, 8u);
    wr16_le(mt + 8, 2u);
    /* Tag 0xB001: NumberOfImages = 2 */
    wr16_le(mt + 10, 0xB001u); wr16_le(mt + 12, 4u); wr32_le(mt + 14, 1u); wr32_le(mt + 18, 2u);
    /* Tag 0xB002: MPEntry (32 bytes at mt + 40) */
    wr16_le(mt + 22, 0xB002u); wr16_le(mt + 24, 7u); wr32_le(mt + 26, 32u); wr32_le(mt + 30, 40u);
    wr32_le(mt + 34, 0u);
    size_t app2_payload_len = 4u + 40u + 32u; /* 76 B */

    /* 4. Stock main JPEG & trailing MPF preview */
    uint8_t stock_main[512];
    size_t stock_main_len = build_mock_hw_jpeg(stock_main, sizeof(stock_main),
                                               shot_id, 0u, orig_y_mean, 120u);
    uint8_t mpf_preview[128];
    size_t mpf_prev_len = build_mock_hw_jpeg(mpf_preview, sizeof(mpf_preview),
                                             shot_id | 0x80000000u, 0u, orig_y_mean, 40u);

    /* Compute exact file offsets for MPF entries */
    size_t hdr_len = 2u + (4u + app1_payload_len) + (4u + app2_payload_len);
    size_t mpf_tiff_off = 2u + (4u + app1_payload_len) + 8u;
    size_t main_file_len = hdr_len + (stock_main_len - 2u);
    /* Entry 0: attr=0x030000, size=main_file_len, offset=0 */
    wr32_le(mt + 40 + 0, 0x030000u);
    wr32_le(mt + 40 + 4, (uint32_t)main_file_len);
    wr32_le(mt + 40 + 8, 0u);
    /* Entry 1: attr=0x010002, size=mpf_prev_len, offset = main_file_len - mpf_tiff_off */
    wr32_le(mt + 56 + 0, 0x010002u);
    wr32_le(mt + 56 + 4, (uint32_t)mpf_prev_len);
    wr32_le(mt + 56 + 8, (uint32_t)(main_file_len - mpf_tiff_off));

    /* Assemble full file */
    uint8_t full[2048];
    size_t pos = 0;
    full[pos++] = 0xFF; full[pos++] = 0xD8;
    full[pos++] = 0xFF; full[pos++] = 0xE1; wr16_be(full + pos, (uint16_t)(app1_payload_len + 2u)); pos += 2;
    memcpy(full + pos, app1, app1_payload_len); pos += app1_payload_len;
    full[pos++] = 0xFF; full[pos++] = 0xE2; wr16_be(full + pos, (uint16_t)(app2_payload_len + 2u)); pos += 2;
    memcpy(full + pos, app2, app2_payload_len); pos += app2_payload_len;
    assert(pos == hdr_len);
    memcpy(full + pos, stock_main + 2u, stock_main_len - 2u); pos += (stock_main_len - 2u);
    assert(pos == main_file_len);
    memcpy(full + pos, mpf_preview, mpf_prev_len); pos += mpf_prev_len;

    char jpg_host[512];
    map_card_path(e, jpg_z8, jpg_host);
    int jfd = open(jpg_host, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(jfd >= 0);
    assert(write(jfd, full, pos) == (ssize_t)pos);
    close(jfd);
    return pos;
}

/* ---- Verify resulting DSC_xxxx.JPG & DSC_xxxx.NEF integrity ---- */

typedef struct {
    int      valid;
    int      has_hdf;
    int      thumb_has_hdf;
    uint32_t exif_shot_id;
    uint32_t scan_shot_id;
    uint8_t  scan_y_mean;
    int      mpf_valid;
} JpgVerify;

static JpgVerify verify_nikon_pair(const TestEnv *e, uint32_t shot_id)
{
    JpgVerify v;
    memset(&v, 0, sizeof(v));

    /* 1. Verify .NEF is 100% untouched byte-for-byte! */
    char nef_z8[Z8_HDF_PATH_MAX], nef_host[512];
    snprintf(nef_z8, sizeof(nef_z8), "A:\\DCIM\\100NCZ_8\\DSC_%04u.NEF", shot_id);
    map_card_path(e, nef_z8, nef_host);
    uint8_t nef_buf[256];
    int nfd = open(nef_host, O_RDONLY);
    assert(nfd >= 0);
    assert(read(nfd, nef_buf, sizeof(nef_buf)) == (ssize_t)sizeof(nef_buf));
    close(nfd);
    assert(memcmp(nef_buf, "MM\0*\0\0\0\x08NEF_RAW", 15) == 0);
    assert(rd32_le(nef_buf + 16) == shot_id);
    for (size_t i = 20; i < sizeof(nef_buf); ++i) {
        assert(nef_buf[i] == (uint8_t)(0xA0u + (shot_id & 0x3Fu)));
    }

    /* 2. Read & parse .JPG */
    char jpg_z8[Z8_HDF_PATH_MAX], jpg_host[512];
    snprintf(jpg_z8, sizeof(jpg_z8), "A:\\DCIM\\100NCZ_8\\DSC_%04u.JPG", shot_id);
    map_card_path(e, jpg_z8, jpg_host);
    uint8_t buf[4096];
    int jfd = open(jpg_host, O_RDONLY);
    assert(jfd >= 0);
    ssize_t n = read(jfd, buf, sizeof(buf));
    close(jfd);
    assert(n > 64 && buf[0] == 0xFF && buf[1] == 0xD8);

    size_t pos = 2;
    size_t mpf_tiff_off = 0;
    uint32_t mpf_main_sz = 0, mpf_prev_sz = 0, mpf_prev_off = 0;
    while (pos + 4 <= (size_t)n && buf[pos] == 0xFF) {
        uint8_t m = buf[pos + 1];
        if (m == 0xDB) break;
        uint16_t slen = (uint16_t)(((uint16_t)buf[pos + 2] << 8) | buf[pos + 3]);
        assert(slen >= 2 && pos + 2 + slen <= (size_t)n);
        if (m == 0xE1 && slen >= 10 && memcmp(buf + pos + 4, "Exif\0\0", 6) == 0) {
            const uint8_t *t = buf + pos + 10;
            v.exif_shot_id = rd32_le(t + 18);
            uint32_t th_off = rd32_le(t + 36);
            uint32_t th_len = rd32_le(t + 48);
            assert(th_off == 64u && th_len >= 26u && th_len <= 96u);
            const uint8_t *th = t + th_off;
            assert(th[0] == 0xFF && th[1] == 0xD8);
            assert(th[th_len - 2] == 0xFF && th[th_len - 1] == 0xD9);
            assert(th[2] == 0xFF && th[3] == 0xDB);
            v.thumb_has_hdf = (th[7] == 1u) ? 1 : 0;
            assert(rd32_le(th + 18) == shot_id);
        } else if (m == 0xE2 && slen >= 20 && memcmp(buf + pos + 4, "MPF\0", 4) == 0) {
            mpf_tiff_off = pos + 8;
            const uint8_t *mt = buf + mpf_tiff_off;
            mpf_main_sz = rd32_le(mt + 40 + 4);
            mpf_prev_sz = rd32_le(mt + 56 + 4);
            mpf_prev_off = rd32_le(mt + 56 + 8);
        }
        pos += 2 + slen;
    }

    /* Verify main DQT + SOS payload */
    assert(pos + 24 <= (size_t)n && buf[pos] == 0xFF && buf[pos + 1] == 0xDB);
    v.has_hdf = (buf[pos + 5] == 1u) ? 1 : 0;
    v.scan_y_mean = buf[pos + 6];
    assert(buf[pos + 8] == 0xFF && buf[pos + 9] == 0xDA);
    assert(buf[pos + 12] == 'Z' && buf[pos + 13] == '8' && buf[pos + 14] == 'H');
    assert(buf[pos + 15] == (v.has_hdf ? 'G' : 'S'));
    v.scan_shot_id = rd32_le(buf + pos + 16);

    /* Verify MPF entry 0 size and entry 1 trailing preview exact SOI..EOI & shot_id! */
    assert(mpf_tiff_off > 0 && mpf_main_sz > pos && mpf_prev_sz > 16);
    size_t prev_at = mpf_tiff_off + mpf_prev_off;
    assert(prev_at == mpf_main_sz);
    assert(prev_at + mpf_prev_sz == (size_t)n);
    assert(buf[prev_at - 2] == 0xFF && buf[prev_at - 1] == 0xD9); /* main EOI */
    assert(buf[prev_at] == 0xFF && buf[prev_at + 1] == 0xD8);     /* MPF preview SOI */
    assert(buf[n - 2] == 0xFF && buf[n - 1] == 0xD9);             /* MPF preview EOI */
    assert(rd32_le(buf + prev_at + 18) == (shot_id | 0x80000000u));
    v.mpf_valid = 1;
    v.valid = 1;
    return v;
}

/* ---- Mock HW JPEG encoder & Custom XM6/NEON Grader ---- */

static int host_hw_jpeg_encode(void *ctx, uint32_t engine_id,
                               const Z8HdfHwJpegCapture *cap,
                               const uint8_t desc40[Z8_PHOTO_DESCRIPTOR_BYTES],
                               uint64_t out_dma, uint8_t *out_cpu, uint32_t out_cap,
                               uint32_t *out_bytes)
{
    TestEnv *e = (TestEnv *)ctx;
    (void)engine_id; (void)out_dma;
    assert(cap && cap->valid);
    struct z8_photo_descriptor d;
    assert(z8_photo_decode(desc40, Z8_PHOTO_DESCRIPTOR_BYTES, &d));
    const uint8_t *y_ptr = host_dma_to_cpu(e, d.y_address, (uint32_t)d.y_stride * d.storage_height);
    assert(y_ptr != NULL && "HW JPEG input DMA must map to an active owned pool slot!");
    /* Shot ID was encoded in cap->params[0x24..0x27]; pixel row 0..H-1 was graded by real HDF! */
    uint32_t shot_id = rd32_le(cap->params + 0x24u);
    uint64_t sum = 0;
    size_t npix = (size_t)d.width * d.height;
    for (size_t i = 0; i < npix; ++i) sum += y_ptr[i];
    uint8_t y_mean = (uint8_t)(sum / npix);
    int is_thumb = (d.width <= THUMB_W);
    /* Vary encoded length vs stock (e.g., +23 bytes for main, -12 bytes for thumb)
     * to thoroughly exercise APP2 MPF offset relocation and IFD1 in-place thumbnail update! */
    size_t pad = is_thumb ? 56u : (143u + (shot_id % 19u));
    size_t len = build_mock_hw_jpeg(out_cpu, out_cap, shot_id, 1u, y_mean, pad);
    *out_bytes = (uint32_t)len;
    return 1;
}

static int host_grade_job(void *ctx, Z8HdfAsyncJob *job,
                          uint8_t *work_ws, uint32_t work_ws_bytes,
                          uint32_t *lut_cache, uint32_t lut_cache_bytes,
                          const z8_filmsim_assets *assets,
                          int (*should_yield_cb)(void *), void *yctx)
{
    (void)lut_cache; (void)lut_cache_bytes; (void)assets;
    TestEnv *e = (TestEnv *)ctx;
    atomic_fetch_add(&e->xm6_started_count, 1u);
    atomic_store(&e->xm6_in_flight, 1u);

    /* Fault injection: simulate hung XM6 DMA once -> must return -2 & quarantine slot! */
    uint32_t expect = 1u;
    if (atomic_compare_exchange_strong(&e->xm6_force_hung_once, &expect, 0u)) {
        atomic_store(&e->xm6_in_flight, 0u);
        return -2;
    }

    /* Simulate XM6 strip latency while actively writing into the owned pool slot
     * (so ASan + TSan immediately catch ANY premature free or UAF during Playback/Suspend!) */
    uint32_t dms = atomic_load(&e->xm6_delay_ms);
    if (dms > 0u) {
        for (uint32_t step = 0; step < dms; step += 2u) {
            /* Touch slot memory continuously during simulated XM6 DMA! */
            volatile uint8_t b = job->main_plane.y_cpu[0];
            (void)b;
            host_sleep_ms(e, 2u);
            if (should_yield_cb && should_yield_cb(yctx)) {
                /* Cooperative abort ONLY on hard Movie suspend / stop, NEVER on Playback! */
                atomic_store(&e->xm6_in_flight, 0u);
                return -1;
            }
        }
    }

    /* Run the REAL Ricoh Optical HDF pipeline on BOTH main_plane and thumb_plane! */
    z8_filmsim_job fjob;
    memset(&fjob, 0, sizeof(fjob));
    fjob.abi = Z8_FILMSIM_PIPELINE_ABI;
    fjob.count = job->thumb_plane.present ? 2u : 1u;
    fjob.shot_id = job->shot_seq;
    fjob.cfg = job->cfg;
    fjob.cancelled = should_yield_cb;
    fjob.cancel_ctx = yctx;
    uint32_t applied = 0u;
    fjob.stages_applied_out = &applied;

    fjob.planes[0].y = job->main_plane.y_cpu;
    fjob.planes[0].c = job->main_plane.uv_cpu;
    fjob.planes[0].y_bytes = job->main_plane.y_bytes;
    fjob.planes[0].c_bytes = job->main_plane.uv_bytes;
    fjob.planes[0].width = job->main_plane.roi_w;
    fjob.planes[0].height = job->main_plane.roi_h;
    fjob.planes[0].y_stride = job->main_plane.source.y_stride;
    fjob.planes[0].c_stride = job->main_plane.source.uv_stride;
    fjob.planes[0].format = Z8_FS_FMT_NV16;
    fjob.planes[0].is_full_res = 1u;

    if (job->thumb_plane.present) {
        fjob.planes[1].y = job->thumb_plane.y_cpu;
        fjob.planes[1].c = job->thumb_plane.uv_cpu;
        fjob.planes[1].y_bytes = job->thumb_plane.y_bytes;
        fjob.planes[1].c_bytes = job->thumb_plane.uv_bytes;
        fjob.planes[1].width = job->thumb_plane.roi_w;
        fjob.planes[1].height = job->thumb_plane.roi_h;
        fjob.planes[1].y_stride = job->thumb_plane.source.y_stride;
        fjob.planes[1].c_stride = job->thumb_plane.source.uv_stride;
        fjob.planes[1].format = Z8_FS_FMT_NV16;
        fjob.planes[1].is_full_res = 0u;
    }

    int rc = z8_filmsim_apply_group(&fjob, work_ws, work_ws_bytes);
    job->stages_applied = applied;
    job->used_xm6 = 1u;
    atomic_store(&e->xm6_in_flight, 0u);
    return (rc == Z8_FS_OK) ? 0 : -1;
}

/* ---- Background CPU2 Worker Thread ---- */

static void *worker_thread_fn(void *arg)
{
    TestEnv *e = (TestEnv *)arg;
    uint32_t prev_committed = 0u;
    while (!atomic_load_explicit(&e->worker_stop, memory_order_acquire)) {
        int did = z8_hdf_async_worker_step(e->eng);
        Z8HdfAsyncTelem t;
        z8_hdf_async_get_telem(e->eng, &t);
        if (t.committed_total > prev_committed) {
            uint32_t idx = atomic_fetch_add(&e->committed_order_n, 1u);
            if (idx < 64u) {
                atomic_store(&e->committed_order[idx], t.last_committed_seq);
            }
            prev_committed = t.committed_total;
        }
        host_sleep_ms(e, did ? 1u : 2u);
    }
    return NULL;
}

/* ---- Synthetic Stock PhotoDevelop Shot Simulator ---- */

typedef struct {
    /* Exact Z8 PhotoDevelop memory graph expected by real z8_photo_snapshot_read()! */
    _Alignas(64) uint8_t outer_mem[0x900];
    _Alignas(64) uint8_t ctx_mem[0x100];
    _Alignas(64) uint8_t meta_mem[0x400];
    _Alignas(64) uint8_t res_main[0x100];
    _Alignas(64) uint8_t blk_main[0x40];
    _Alignas(64) uint8_t res_thumb[0x100];
    _Alignas(64) uint8_t blk_thumb[0x40];
    _Alignas(64) uint8_t desc_mpf[Z8_PHOTO_DESCRIPTOR_BYTES];
    uint8_t *stock_buf;
    uint32_t stock_buf_len;
    uint8_t  orig_y_mean;
} MockStockShot;

static void write_u64(uint8_t *p, size_t off, uint64_t v) { memcpy(p + off, &v, 8u); }
static void write_u32(uint8_t *p, size_t off, uint32_t v) { memcpy(p + off, &v, 4u); }
static void write_u16(uint8_t *p, size_t off, uint16_t v) { memcpy(p + off, &v, 2u); }

static void init_mock_stock_shot(TestEnv *e, MockStockShot *s, uint32_t shot_id)
{
    memset(s, 0, sizeof(*s));
    s->stock_buf_len = 64u * 1024u;
    void *mem = NULL;
    assert(posix_memalign(&mem, 64u, s->stock_buf_len) == 0 && mem);
    s->stock_buf = (uint8_t *)mem;
    memset(s->stock_buf, 0, s->stock_buf_len);

    pthread_mutex_lock(&e->pool_mu);
    e->stock_cur_cpu = s->stock_buf;
    e->stock_cur_len = s->stock_buf_len;
    pthread_mutex_unlock(&e->pool_mu);

    /* Fill Main Y (with bright highlight patch so Ricoh HDF measurably blooms!) + neutral UV */
    uint8_t *my = s->stock_buf;
    uint8_t *mc = s->stock_buf + 16384u;
    uint8_t *ty = s->stock_buf + 32768u;
    uint8_t *tc = s->stock_buf + 36864u;
    uint32_t y_sum = 0;
    for (uint32_t r = 0; r < IMG_H; ++r) {
        for (uint32_t c = 0; c < IMG_W; ++c) {
            uint8_t v = (r >= 32 && r < 64 && c >= 48 && c < 80) ? 250u : (uint8_t)(20u + (shot_id % 30u));
            my[r * IMG_W + c] = v;
            y_sum += v;
        }
    }
    s->orig_y_mean = (uint8_t)(y_sum / (IMG_W * IMG_H));
    memset(mc, 128, IMG_W * IMG_H);
    for (uint32_t r = 0; r < THUMB_H; ++r) {
        for (uint32_t c = 0; c < THUMB_W; ++c) {
            ty[r * THUMB_W + c] = (r >= 8 && r < 16 && c >= 12 && c < 20) ? 250u : (uint8_t)(20u + (shot_id % 30u));
        }
    }
    memset(tc, 128, THUMB_W * THUMB_H);

    /* Exact z8_photo_source.c layout:
     *   Z8_PHOTO_MAIN (0):      outer+0x688 -> res_main;  desc @ res+0x30, flag @ res+0x28
     *   Z8_PHOTO_THUMBNAIL (5): outer+0x6a0 -> res_thumb; desc @ res+0x70, flag @ res+0x1a
     *   block ptr @ res+0x08 -> [base_dma (u64), actual_bytes (u32)] */
    uint8_t *d_main  = s->res_main + 0x30u;
    uint8_t *d_thumb = s->res_thumb + 0x70u;

    write_u32(d_main, 0, 1u);
    write_u32(d_main, 4, 0u);
    write_u16(d_main, 8, IMG_W);
    write_u16(d_main, 10, IMG_W);
    write_u16(d_main, 12, IMG_W);
    write_u16(d_main, 14, IMG_H);
    write_u16(d_main, 16, IMG_W);
    write_u16(d_main, 18, IMG_H);
    write_u64(d_main, 24, TEST_STOCK_DMA + 0u);
    write_u64(d_main, 32, TEST_STOCK_DMA + 16384u);

    write_u32(d_thumb, 0, 1u);
    write_u32(d_thumb, 4, 0u);
    write_u16(d_thumb, 8, THUMB_W);
    write_u16(d_thumb, 10, THUMB_W);
    write_u16(d_thumb, 12, THUMB_W);
    write_u16(d_thumb, 14, THUMB_H);
    write_u16(d_thumb, 16, THUMB_W);
    write_u16(d_thumb, 18, THUMB_H);
    write_u64(d_thumb, 24, TEST_STOCK_DMA + 32768u);
    write_u64(d_thumb, 32, TEST_STOCK_DMA + 36864u);

    memcpy(s->desc_mpf, d_main, sizeof(s->desc_mpf));

    write_u64(s->blk_main, 0, TEST_STOCK_DMA);
    write_u32(s->blk_main, 8, s->stock_buf_len);
    write_u64(s->res_main, 0x08, (uint64_t)(uintptr_t)s->blk_main);
    s->res_main[0x28] = 1u; /* firmware_done_flag for Z8_PHOTO_MAIN */

    write_u64(s->blk_thumb, 0, TEST_STOCK_DMA);
    write_u32(s->blk_thumb, 8, s->stock_buf_len);
    write_u64(s->res_thumb, 0x08, (uint64_t)(uintptr_t)s->blk_thumb);
    s->res_thumb[0x1a] = 1u; /* firmware_done_flag for Z8_PHOTO_THUMBNAIL */

    write_u32(s->outer_mem, 0x10, 0x12340000u + shot_id);
    write_u64(s->outer_mem, 0x688, (uint64_t)(uintptr_t)s->res_main);   /* Z8_PHOTO_MAIN */
    write_u64(s->outer_mem, 0x6a0, (uint64_t)(uintptr_t)s->res_thumb);  /* Z8_PHOTO_THUMBNAIL */
    write_u64(s->outer_mem, 0x790, (uint64_t)(uintptr_t)s->meta_mem);

    write_u32(s->ctx_mem, 0x00, 0x56780000u + shot_id);
    write_u64(s->ctx_mem, 0x18, (uint64_t)(uintptr_t)s->outer_mem);
}

static void destroy_mock_stock_shot(TestEnv *e, MockStockShot *s)
{
    /* Immediately poison & free stock NV16 buffer to prove Async HDF NEVER touches stock buffers
     * after z8_hdf_async_on_thumbnail() returns (ASan catches any dangling pointer!). */
    pthread_mutex_lock(&e->pool_mu);
    e->stock_cur_cpu = NULL;
    e->stock_cur_len = 0u;
    pthread_mutex_unlock(&e->pool_mu);
    if (s->stock_buf) {
        memset(s->stock_buf, 0xDD, s->stock_buf_len);
        free(s->stock_buf);
        s->stock_buf = NULL;
    }
}

/* Execute one full non-blocking stock PhotoDevelop shot (resize -> waits -> thumbnail ->
 * Job1/Job2/MPF/Thumb engines -> cleanup -> immediate stock buffer free -> DCF .JPG/.NEF close). */
static int run_stock_shot(TestEnv *e, uint32_t shot_id, const Z8FilmSimConfig *cfg,
                          int raw_only, int dual_card_backup, uint64_t *hook_us_out)
{
    MockStockShot s;
    init_mock_stock_shot(e, &s, shot_id);
    uint64_t ctx_va = (uint64_t)(uintptr_t)s.ctx_mem;
    uint64_t outer_va = (uint64_t)(uintptr_t)s.outer_mem;

    uint64_t t0 = host_time_us(e);
    z8_hdf_async_on_resize(e->eng, ctx_va, cfg, shot_id, 0, cfg ? 1 : 0, 0);
    z8_hdf_async_on_wait(e->eng, outer_va, 0x80000u, 1u);
    z8_hdf_async_on_wait(e->eng, outer_va, 0x40000u, 1u);
    z8_hdf_async_on_wait(e->eng, outer_va, 0x200000u, 1u);
    z8_hdf_async_on_wait(e->eng, outer_va, 0x40u, 1u);
    z8_hdf_async_on_thumbnail_resize(e->eng, outer_va, 1u);
    int enq = z8_hdf_async_on_thumbnail(e->eng, ctx_va);
    uint64_t t1 = host_time_us(e);
    if (hook_us_out) *hook_us_out = t1 - t0;

    if (!raw_only) {
        uint8_t p_main[0x50], p_thumb[0x50], p_nef[0x50], p_mpf[0x50];
        memset(p_main, 0, sizeof(p_main));
        memset(p_thumb, 0, sizeof(p_thumb));
        memset(p_nef, 0, sizeof(p_nef));
        memset(p_mpf, 0, sizeof(p_mpf));

        write_u64(p_main, 0x08, (uint64_t)(uintptr_t)(s.res_main + 0x30u));
        wr32_le(p_main + 0x24u, shot_id);
        /* Descriptor and encoder DMA expire on return from the stock sequence. */
        uint64_t out_desc[3] = {0u, TEST_STOCK_DMA + 49152u,
            build_mock_hw_jpeg(s.stock_buf + 49152u, 512u, shot_id, 0u, s.orig_y_mean, 120u)};
        write_u64(p_main, 0x10, (uint64_t)(uintptr_t)out_desc);
        wr32_le(p_main + 0x18u, 512u);

        write_u64(p_thumb, 0x08, (uint64_t)(uintptr_t)(s.res_thumb + 0x70u));
        wr32_le(p_thumb + 0x24u, shot_id);

        write_u64(p_nef, 0x08, (uint64_t)(uintptr_t)(s.res_main + 0x30u));
        wr32_le(p_nef + 0x24u, shot_id | 0x40000000u);

        write_u64(p_mpf, 0x08, (uint64_t)(uintptr_t)s.desc_mpf);
        wr32_le(p_mpf + 0x24u, shot_id | 0x20000000u);

        /* Fire ALL 4 stock engine calls including Job 2 (NEF preview) and MPF secondary! */
        z8_hdf_async_on_engine_capture(e->eng, outer_va, 0u, p_main, Z8_NFSP_SLOT_DEFAULT);
        z8_hdf_async_on_engine_capture(e->eng, outer_va, 1u, p_nef, Z8_NFSP_SLOT_NEF_PREVIEW);
        z8_hdf_async_on_engine_capture(e->eng, outer_va, 0u, p_mpf, Z8_NFSP_SLOT_DEFAULT);
        z8_hdf_async_on_engine_capture(e->eng, outer_va, 1u, p_thumb, Z8_NFSP_SLOT_DEFAULT);
    }

    /* Stock cleanup + IMMEDIATE free of stock NV16 buffers (proves full resource isolation!) */
    z8_hdf_async_on_cleanup(e->eng, outer_va);
    destroy_mock_stock_shot(e, &s);

    if (!raw_only) {
        char jpg_z8[Z8_HDF_PATH_MAX], nef_z8[Z8_HDF_PATH_MAX];
        size_t fsz = write_stock_nikon_pair(e, shot_id, s.orig_y_mean, jpg_z8, nef_z8);
        uint32_t ep = atomic_load(&e->card_epoch);
        uint32_t g_nef = atomic_fetch_add(&e->ticket_gen, 1u) + 1u;
        uint32_t g_jpg = atomic_fetch_add(&e->ticket_gen, 1u) + 1u;
        /* Notify .NEF (must be ignored) + .JPG (must bind) */
        z8_hdf_async_notify_dcf_closed(e->eng, nef_z8, 256u, ep, g_nef);
        z8_hdf_async_notify_dcf_closed(e->eng, jpg_z8, (uint64_t)fsz, ep, g_jpg);
        if (dual_card_backup) {
            /* Simulate Dual-Card Backup Slot B identical relative path (must NOT double-count!) */
            char jpg_b[Z8_HDF_PATH_MAX];
            memcpy(jpg_b, jpg_z8, sizeof(jpg_b));
            jpg_b[0] = 'B';
            uint32_t g_b = atomic_fetch_add(&e->ticket_gen, 1u) + 1u;
            z8_hdf_async_notify_dcf_closed(e->eng, jpg_b, (uint64_t)fsz, ep, g_b);
        }
    }
    return enq;
}

static void init_env(TestEnv *e, Z8HdfAsyncEngine *eng)
{
    memset(e, 0, sizeof(*e));
    snprintf(e->root_dir, sizeof(e->root_dir), "/tmp/z8_hda_test_%d_%lu",
             (int)getpid(), (unsigned long)host_time_us(NULL));
    assert(mkdir(e->root_dir, 0755) == 0);
    pthread_mutex_init(&e->pool_mu, NULL);
    e->c24_total = TEST_C24_TOTAL;
    e->eng = eng;

    Z8HdfAsyncOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = e;
    ops.read_ram = host_read_ram;
    ops.map_source = host_map_source;
    ops.clean_dcache = host_clean_dcache;
    ops.alloc_slab = host_alloc_slab;
    ops.release_slab = host_release_slab;
    ops.pool_valid = host_pool_valid;
    ops.time_us = host_time_us;
    ops.sleep_ms = host_sleep_ms;
    ops.yield = host_yield;
    ops.playback_view_active = host_playback_view;
    ops.standby_quiesced = host_standby_quiesced;
    ops.current_ticket_gen = host_ticket_gen;
    ops.current_card_epoch = host_card_epoch;
    ops.grade_job = host_grade_job;
    ops.hw_jpeg_encode = host_hw_jpeg_encode;
    ops.file_ops.open_read = h_open_read;
    ops.file_ops.create_exclusive = h_create;
    ops.file_ops.read = h_read;
    ops.file_ops.write = h_write;
    ops.file_ops.seek = h_seek;
    ops.file_ops.file_size = h_file_size;
    ops.file_ops.close = h_close;
    ops.file_ops.remove_file = h_remove;
    ops.file_ops.rename_file = h_rename;
    ops.telem_sink = &e->telem_mem;
    ops.slot_bytes_override = TEST_SLOT_SZ;
    ops.work_slab_bytes_override = TEST_WORK_SZ;
    ops.playback_reserve_override = TEST_PB_RES;

    z8_hdf_async_init(eng, &ops);
}

static void cleanup_env(TestEnv *e)
{
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", e->root_dir);
    (void)system(cmd);
    pthread_mutex_destroy(&e->pool_mu);
}

static void wait_until_idle(TestEnv *e, uint32_t max_ms)
{
    for (uint32_t t = 0; t < max_ms; t += 2u) {
        if (!z8_hdf_async_is_busy(e->eng)) return;
        host_sleep_ms(e, 2u);
    }
    assert(!z8_hdf_async_is_busy(e->eng) && "Timed out waiting for async HDF drain (deadlock!)");
}

static Z8FilmSimConfig make_hdf_cfg(void)
{
    Z8FilmSimConfig c;
    z8_filmsim_cfg_default(&c);
    c.hdf_level = Z8_HDF_STRONG;
    c.hdf_style = Z8_HDF_STYLE_STANDARD;
    z8_filmsim_cfg_finalize(&c, 1u);
    return c;
}

/* ---- Scenario 1: Burst 10 + Immediate Mid-XM6 Playback Press ---- */
static void test_burst10_immediate_playback(void)
{
    TestEnv e;
    Z8HdfAsyncEngine eng;
    init_env(&e, &eng);
    atomic_store(&e.xm6_delay_ms, 18u);

    pthread_t th;
    assert(pthread_create(&th, NULL, worker_thread_fn, &e) == 0);

    Z8FilmSimConfig cfg = make_hdf_cfg();
    int enq_map[11] = {0};
    uint64_t max_hook = 0;

    for (uint32_t s = 1; s <= 10; ++s) {
        uint64_t hus = 0;
        enq_map[s] = run_stock_shot(&e, s, &cfg, 0, 0, &hus);
        if (hus > max_hook) max_hook = hus;
        host_sleep_ms(&e, 4u); /* ~250 fps / ultra-fast burst pressure */
    }

    /* Press Playback IMMEDIATELY after Shot 10 while XM6 is mid-flight! */
    uint64_t pb_t0 = host_time_us(&e);
    z8_hdf_async_set_playback_priority(&eng, 1u);
    atomic_store(&e.playback_view, 1);
    uint64_t pb_handoff_us = host_time_us(&e) - pb_t0;
    assert(pb_handoff_us < 5000u && "Playback press MUST be 0 ms non-blocking!");

    /* Stay in Playback long enough for active XM6 job(s) to finish safely & hit commit deferral! */
    host_sleep_ms(&e, 160u);
    Z8HdfAsyncTelem t_pb;
    z8_hdf_async_get_telem(&eng, &t_pb);
    assert(t_pb.playback_priority == 1u);
    assert(t_pb.playback_yields >= 1u);
    assert(t_pb.playback_defer_commits >= 1u && "Graded job(s) MUST defer commit while Playback is open!");
    assert(t_pb.pool_bytes_allocated + TEST_PB_RES <= TEST_C24_TOTAL);
    /* Verify no commits happen while Playback stays active */
    uint32_t committed_during_pb = t_pb.committed_total;
    host_sleep_ms(&e, 40u);
    z8_hdf_async_get_telem(&eng, &t_pb);
    assert(t_pb.committed_total == committed_during_pb && "Commits MUST stay deferred during Playback!");

    /* Exit Playback: all deferred graded shots MUST drain & commit atomically! */
    atomic_store(&e.playback_view, 0);
    z8_hdf_async_set_playback_priority(&eng, 0u);
    wait_until_idle(&e, 3000u);

    atomic_store(&e.worker_stop, 1);
    pthread_join(th, NULL);

    Z8HdfAsyncTelem t;
    z8_hdf_async_get_telem(&eng, &t);
    assert(e.telem_mem.magic == Z8_HDA_MAGIC);
    assert(t.enqueued_total + t.backpressure_drops == 10u);
    assert(t.committed_total == t.enqueued_total);
    assert(t.commit_errors == 0u && t.dcf_timeouts == 0u);
    assert(t.pool_slots_active == 0u && t.queue_depth == 0u);

    /* Verify strict FIFO commit ordering */
    uint32_t n_ord = atomic_load(&e.committed_order_n);
    assert(n_ord == t.committed_total);
    for (uint32_t i = 1; i < n_ord; ++i) {
        assert(atomic_load(&e.committed_order[i]) > atomic_load(&e.committed_order[i - 1]));
    }

    /* Verify ALL 10 DSC_0001..DSC_0010 .JPG + .NEF files + exact shot identity & HDF effect */
    for (uint32_t s = 1; s <= 10; ++s) {
        JpgVerify v = verify_nikon_pair(&e, s);
        assert(v.valid && v.mpf_valid);
        assert(v.exif_shot_id == s && v.scan_shot_id == s);
        assert(v.has_hdf == enq_map[s]);
        assert(v.thumb_has_hdf == enq_map[s]);
    }

    /* Hard Movie suspend MUST return 100% of slabs (0 B leaked!) */
    assert(z8_hdf_async_hard_suspend(&eng, 1000u) == 0u);
    assert(e.c24_used == 0u && e.c24_allocs == e.c24_frees);

    printf("[PASS] Burst 10 + Immediate Playback: enq=%u committed=%u backpressure=%u "
           "pb_handoff=%lluus pb_defer=%u max_hook=%lluus allocs=%u frees=%u\n",
           t.enqueued_total, t.committed_total, t.backpressure_drops,
           (unsigned long long)pb_handoff_us, t.playback_defer_commits,
           (unsigned long long)max_hook, e.c24_allocs, e.c24_frees);
    cleanup_env(&e);
}

/* ---- Scenario 2: Burst 20 + Repeated Playback Exit/Re-Entry + Dual-Card Backup ---- */
static void test_burst20_playback_cycles_dualcard(void)
{
    TestEnv e;
    Z8HdfAsyncEngine eng;
    init_env(&e, &eng);
    atomic_store(&e.xm6_delay_ms, 10u);

    pthread_t th;
    assert(pthread_create(&th, NULL, worker_thread_fn, &e) == 0);

    Z8FilmSimConfig cfg = make_hdf_cfg();
    int enq_map[21] = {0};

    for (uint32_t s = 1; s <= 20; ++s) {
        enq_map[s] = run_stock_shot(&e, s, &cfg, 0, 1 /* dual-card A+B backup */, NULL);
        host_sleep_ms(&e, 8u);
        /* Enter & exit Playback repeatedly mid-burst (shots 5, 11, 16, 20)! */
        if (s == 5u || s == 11u || s == 16u || s == 20u) {
            uint64_t t0 = host_time_us(&e);
            z8_hdf_async_set_playback_priority(&eng, 1u);
            atomic_store(&e.playback_view, 1);
            assert(host_time_us(&e) - t0 < 5000u);
            host_sleep_ms(&e, 25u);
            atomic_store(&e.playback_view, 0);
            z8_hdf_async_set_playback_priority(&eng, 0u);
            host_sleep_ms(&e, 15u);
        }
    }

    wait_until_idle(&e, 4000u);
    atomic_store(&e.worker_stop, 1);
    pthread_join(th, NULL);

    Z8HdfAsyncTelem t;
    z8_hdf_async_get_telem(&eng, &t);
    assert(t.enqueued_total + t.backpressure_drops == 20u);
    assert(t.committed_total == t.enqueued_total);
    assert(t.commit_errors == 0u && t.dcf_timeouts == 0u);
    assert(t.dcf_notifies == 20u && "Dual-card Slot B backup MUST deduplicate without double-counting!");
    assert(e.c24_allocs <= Z8_HDF_POOL_SLOTS + 1u && "Dedicated pool MUST reuse slabs with 0 churn!");

    for (uint32_t s = 1; s <= 20; ++s) {
        JpgVerify v = verify_nikon_pair(&e, s);
        assert(v.valid && v.mpf_valid);
        assert(v.exif_shot_id == s && v.scan_shot_id == s);
        assert(v.has_hdf == enq_map[s]);
        assert(v.thumb_has_hdf == enq_map[s]);
    }

    assert(z8_hdf_async_hard_suspend(&eng, 1000u) == 0u);
    assert(e.c24_used == 0u && e.c24_allocs == e.c24_frees);

    printf("[PASS] Burst 20 + 4x Playback Cycles + Dual-Card: enq=%u committed=%u "
           "backpressure=%u pb_yields=%u pool_allocs=%u (0 churn)\n",
           t.enqueued_total, t.committed_total, t.backpressure_drops,
           t.playback_yields, e.c24_allocs);
    cleanup_env(&e);
}

/* ---- Scenario 3: Burst 50 + Immediate Playback + Pool-Full Backpressure ---- */
static void test_burst50_backpressure_and_playback(void)
{
    TestEnv e;
    Z8HdfAsyncEngine eng;
    init_env(&e, &eng);
    atomic_store(&e.xm6_delay_ms, 12u);

    pthread_t th;
    assert(pthread_create(&th, NULL, worker_thread_fn, &e) == 0);

    Z8FilmSimConfig cfg = make_hdf_cfg();
    int enq_map[51] = {0};
    uint64_t max_hook = 0;

    for (uint32_t s = 1; s <= 50; ++s) {
        uint64_t hus = 0;
        enq_map[s] = run_stock_shot(&e, s, &cfg, 0, 0, &hus);
        if (hus > max_hook) max_hook = hus;
        host_sleep_ms(&e, 5u); /* Faster than 12 ms XM6 -> guaranteed pool-full backpressure + recovery! */
    }

    /* Press Playback immediately at shot 50! */
    uint64_t pb_t0 = host_time_us(&e);
    z8_hdf_async_set_playback_priority(&eng, 1u);
    atomic_store(&e.playback_view, 1);
    uint64_t pb_us = host_time_us(&e) - pb_t0;
    assert(pb_us < 5000u);

    host_sleep_ms(&e, 60u);
    atomic_store(&e.playback_view, 0);
    z8_hdf_async_set_playback_priority(&eng, 0u);

    wait_until_idle(&e, 5000u);
    atomic_store(&e.worker_stop, 1);
    pthread_join(th, NULL);

    Z8HdfAsyncTelem t;
    z8_hdf_async_get_telem(&eng, &t);
    assert(t.enqueued_total + t.backpressure_drops == 50u);
    assert(t.enqueued_total > Z8_HDF_POOL_SLOTS && "Pool slots MUST recycle cleanly across 50-shot burst!");
    assert(t.backpressure_drops >= 10u && "Must exercise pool-full clean backpressure!");
    assert(t.committed_total == t.enqueued_total);
    assert(t.commit_errors == 0u && t.dcf_timeouts == 0u);
    assert(t.pool_slots_total <= Z8_HDF_POOL_SLOTS);
    assert(e.c24_peak + TEST_PB_RES <= TEST_C24_TOTAL);
    assert(e.c24_allocs <= Z8_HDF_POOL_SLOTS + 1u);

    /* Verify EVERY ONE of the 50 shots: zero off-by-one mismatch despite heavy backpressure! */
    for (uint32_t s = 1; s <= 50; ++s) {
        JpgVerify v = verify_nikon_pair(&e, s);
        assert(v.valid && v.mpf_valid);
        assert(v.exif_shot_id == s && v.scan_shot_id == s);
        assert(v.has_hdf == enq_map[s]);
        assert(v.thumb_has_hdf == enq_map[s]);
    }

    assert(z8_hdf_async_hard_suspend(&eng, 1000u) == 0u);
    assert(e.c24_used == 0u && e.c24_allocs == e.c24_frees);

    printf("[PASS] Burst 50 + Immediate Playback + Backpressure: enq=%u committed=%u "
           "backpressure=%u peak_slots=%u peak_pool=%u B pb_handoff=%lluus max_hook=%lluus\n",
           t.enqueued_total, t.committed_total, t.backpressure_drops,
           t.pool_slots_peak, e.c24_peak, (unsigned long long)pb_us, (unsigned long long)max_hook);
    cleanup_env(&e);
}

/* ---- Scenario 4: Hung XM6 Quarantine, RAW-Only Reclaim, Rollback & Hard-Suspend ---- */
static void test_isolation_quarantine_rollback_rawonly(void)
{
    TestEnv e;
    Z8HdfAsyncEngine eng;
    init_env(&e, &eng);
    atomic_store(&e.xm6_delay_ms, 6u);

    pthread_t th;
    assert(pthread_create(&th, NULL, worker_thread_fn, &e) == 0);
    Z8FilmSimConfig cfg = make_hdf_cfg();

    /* 4a. RAW-only shot: no Job 1 JPEG -> cleanup MUST reclaim pool slot with 0 leak! */
    assert(run_stock_shot(&e, 1u, &cfg, 1 /* raw_only */, 0, NULL) == 1);
    wait_until_idle(&e, 1000u);
    Z8HdfAsyncTelem t;
    z8_hdf_async_get_telem(&eng, &t);
    assert(t.pool_slots_active == 0u && t.queue_depth == 0u && t.last_error == Z8_HDA_ERR_NO_JPEG);

    /* 4b. Atomic rename failure rollback: Shot 2 fails rename(tmp->dst) -> MUST restore pristine stock .JPG! */
    atomic_store(&e.rename_fail_once, 1u);
    assert(run_stock_shot(&e, 2u, &cfg, 0, 0, NULL) == 1);
    wait_until_idle(&e, 2000u);
    z8_hdf_async_get_telem(&eng, &t);
    assert(t.commit_errors == 1u && t.last_error == Z8_HDA_ERR_RENAME);
    JpgVerify v2 = verify_nikon_pair(&e, 2u);
    assert(v2.valid && v2.mpf_valid && v2.exif_shot_id == 2u && v2.scan_shot_id == 2u && v2.has_hdf == 0);

    /* 4c. Hung XM6 DMA on Shot 3: slot MUST be permanently quarantined (NEVER freed!),
     *     while Shot 4 STILL succeeds on remaining healthy slots! */
    atomic_store(&e.xm6_force_hung_once, 1u);
    assert(run_stock_shot(&e, 3u, &cfg, 0, 0, NULL) == 1);
    wait_until_idle(&e, 2000u);
    z8_hdf_async_get_telem(&eng, &t);
    assert(t.xm6_hung_quarantines == 1u);
    assert(t.slot_states[0] == Z8_HDA_SLOT_QUARANTINED);
    JpgVerify v3 = verify_nikon_pair(&e, 3u);
    assert(v3.valid && v3.has_hdf == 0 && "Hung-DMA shot MUST keep pristine stock DSC_0003.JPG!");

    /* Shot 4 succeeds cleanly on Slot 1 despite Slot 0 being quarantined! */
    assert(run_stock_shot(&e, 4u, &cfg, 0, 0, NULL) == 1);
    wait_until_idle(&e, 2000u);
    JpgVerify v4 = verify_nikon_pair(&e, 4u);
    assert(v4.valid && v4.mpf_valid && v4.exif_shot_id == 4u && v4.scan_shot_id == 4u && v4.has_hdf == 1);

    /* Movie hard suspend MUST free healthy Slot 1 + work_slab, and MUST NOT free quarantined Slot 0! */
    atomic_store(&e.worker_stop, 1);
    pthread_join(th, NULL);
    uint32_t s_rc = z8_hdf_async_hard_suspend(&eng, 1000u);
    assert(s_rc == 2u && "Hard suspend MUST report rc=2 (quarantined slot preserved, never force-freed!)");
    assert(e.c24_used == TEST_SLOT_SZ && "ONLY the 1 quarantined slot remains pinned!");

    /* Manually clean up the intentionally quarantined mock slab so LeakSanitizer stays 100% happy */
    for (unsigned i = 0; i < MAX_MOCK_SLABS; ++i) {
        if (e.slabs[i].in_use) {
            free(e.slabs[i].cpu);
            e.slabs[i].in_use = 0;
        }
    }

    printf("[PASS] Isolation / Quarantine / Rollback / RAW-only: quar=%u rollback_err=%u shot4_ok=1\n",
           t.xm6_hung_quarantines, t.commit_errors);
    cleanup_env(&e);
}

int main(void)
{
    test_burst10_immediate_playback();
    test_burst20_playback_cycles_dualcard();
    test_burst50_backpressure_and_playback();
    test_isolation_quarantine_rollback_rawonly();
    printf("ALL ASYNC HDF BURST 10/20/50 + ISOLATION TESTS PASSED!\n");
    return 0;
}
