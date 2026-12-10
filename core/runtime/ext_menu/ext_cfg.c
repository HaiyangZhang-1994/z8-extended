/* SPDX-License-Identifier: MIT
 * Nikon Z8 C3.11 Zero-Fenestra Pure-EL1 Config Persistence, Safe Bypass & C64 Sync.
 *
 * Runs cooperatively inside CPU2 prio-30 photo_worker_task_entry() via
 * v71nf_ext_cfg_worker_step() — ZERO extra threads, ZERO prio-28 threads, ZERO EL0!
 *
 * Features:
 *   1. Physical Safe Bypass:
 *        - Checks A:\SAFE.FLAG, A:\FENESTRA\SAFE.FLAG, B:\SAFE.FLAG, B:\FENESTRA\SAFE.FLAG.
 *        - Checks A:\FENESTRA and B:\FENESTRA presence (bounded 3s mount wait).
 *        - Under SAFE.FLAG or No-Card/No-FENESTRA: safe_bypass=1, enabled_mask=0,
 *          0 B C64/Live/FilmSim/LUT pool allocated, C64 limit stays stock 9, Portrait=0.
 *   2. 100% Backward-Compatible Dual-Slot CRC32 Persistence (A/B card aware):
 *        - live-z8.0 / live-z8.1       ('FLP1', 64 B)
 *        - FLMSIM0.CFG / FLMSIM1.CFG   ('ZFS1', 64 B)
 *        - FXLUT0.CFG / FXLUT1.CFG     ('ZLT1', 32 B)
 *        - SLTCARD0.CFG / SLTCARD1.CFG ('SCD1', 32 B)
 *        - SCSEL0.CFG / SCSEL1.CFG     ('SCS1', 32 B)
 *        - PORTRAIT0.CFG / PORTRAIT1.CFG ('ZPT1', 32 B)
 *   3. Pure-EL1 C64 Picture Control Store (SC*.REC via slotcard.c):
 *        - Loads extended C10..C64 slots into 0xA1166B080, sets SLOTS_LIMIT_WORD
 *          (0xA116D3400 = 32 or 64), invalidates cache (0x40B53400), publishes
 *          SLOTS_PROXY_WORDS, restores saved selector, and auto-commits dirty slots.
 *   4. Zero writable statics (.data/.bss == 0 in ROM). All state on kernel heap.
 */
#include "ext_menu.h"
#include <string.h>

#ifndef V71R7_HOST_TEST
extern int live_ipc_service_call(uint32_t raw_op, const void *req, uint32_t req_bytes,
                                 void *resp, uint32_t *resp_bytes);
extern int filmsim_runtime_service_call(uint32_t op, const void *req, uint32_t req_bytes,
                                        void *resp, uint32_t *resp_bytes);
extern int v71r7_lut_ipc_service_call(uint32_t op, const void *req, uint32_t req_bytes,
                                      void *resp, uint32_t *resp_bytes);
#else
int live_ipc_service_call(uint32_t raw_op, const void *req, uint32_t req_bytes,
                          void *resp, uint32_t *resp_bytes);
int filmsim_runtime_service_call(uint32_t op, const void *req, uint32_t req_bytes,
                                 void *resp, uint32_t *resp_bytes);
int v71r7_lut_ipc_service_call(uint32_t op, const void *req, uint32_t req_bytes,
                               void *resp, uint32_t *resp_bytes);
#endif

/* ============================================================================
 * 1. Pure CRC32 & Dual-Slot Config Codecs (also host unit-tested!)
 * ============================================================================ */
uint32_t ext_crc32_ieee(const uint8_t *p, uint32_t n) {
    uint32_t c = UINT32_C(0xffffffff);
    for (uint32_t i = 0u; i < n; ++i) {
        c ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            c = (c >> 1u) ^ ((0u - (c & 1u)) & UINT32_C(0xedb88320));
        }
    }
    return ~c;
}

static inline uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static inline void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8u);
    p[2] = (uint8_t)(v >> 16u);
    p[3] = (uint8_t)(v >> 24u);
}

void ext_lp_cfg_encode_ex(uint8_t out[EXT_LP_CFG_BYTES], uint64_t gen,
                          uint32_t req, uint32_t mute, uint32_t pb_key_cfg,
                          uint32_t storage_target) {
    memset(out, 0, EXT_LP_CFG_BYTES);
    wr_u32(out + 0u,  EXT_LP_CFG_MAGIC);
    wr_u32(out + 4u,  EXT_LP_CFG_VERSION);
    wr_u32(out + 8u,  EXT_LP_CFG_MODEL);
    wr_u32(out + 12u, EXT_LP_CFG_BYTES);
    wr_u32(out + 16u, (uint32_t)gen);
    wr_u32(out + 20u, (uint32_t)(gen >> 32u));
    wr_u32(out + 24u, req ? 1u : 0u);
    wr_u32(out + 28u, mute ? 1u : 0u);
    wr_u32(out + 32u, pb_key_cfg <= 2u ? pb_key_cfg : 2u);
    wr_u32(out + 36u, storage_target <= 2u ? storage_target : 0u);
    wr_u32(out + 60u, ext_crc32_ieee(out, 60u));
}

void ext_lp_cfg_encode(uint8_t out[EXT_LP_CFG_BYTES], uint64_t gen,
                       uint32_t req, uint32_t mute, uint32_t pb_key_cfg) {
    ext_lp_cfg_encode_ex(out, gen, req, mute, pb_key_cfg, 0u);
}

int ext_lp_cfg_decode_ex(const uint8_t *p, uint32_t bytes, uint64_t *gen,
                         uint32_t *req, uint32_t *mute, uint32_t *pb_key_cfg,
                         uint32_t *storage_target) {
    if (!p || bytes != EXT_LP_CFG_BYTES) return 0;
    if (rd_u32(p + 0u)  != EXT_LP_CFG_MAGIC ||
        rd_u32(p + 4u)  != EXT_LP_CFG_VERSION ||
        rd_u32(p + 8u)  != EXT_LP_CFG_MODEL ||
        rd_u32(p + 12u) != EXT_LP_CFG_BYTES)
        return 0;
    uint32_t r = rd_u32(p + 24u);
    uint32_t m = rd_u32(p + 28u);
    uint32_t k = rd_u32(p + 32u);
    uint32_t st = rd_u32(p + 36u);
    if (r > 1u || m > 1u || k > 2u || st > 2u) return 0;
    if (rd_u32(p + 60u) != ext_crc32_ieee(p, 60u)) return 0;
    if (gen) *gen = (uint64_t)rd_u32(p + 16u) | ((uint64_t)rd_u32(p + 20u) << 32u);
    if (req) *req = r;
    if (mute) *mute = m;
    if (pb_key_cfg) *pb_key_cfg = k;
    if (storage_target) *storage_target = st;
    return 1;
}

int ext_lp_cfg_decode(const uint8_t *p, uint32_t bytes, uint64_t *gen,
                      uint32_t *req, uint32_t *mute, uint32_t *pb_key_cfg) {
    return ext_lp_cfg_decode_ex(p, bytes, gen, req, mute, pb_key_cfg, NULL);
}

static uint32_t lut_cfg_crc(const ExtLutCfg *c) {
    uint8_t raw[EXT_LUT_CFG_BYTES];
    memcpy(raw, c, sizeof(raw));
    raw[12] = raw[13] = raw[14] = raw[15] = 0u;
    return ext_crc32_ieee(raw, EXT_LUT_CFG_BYTES);
}

void ext_lut_cfg_finalize(ExtLutCfg *c, uint32_t seq) {
    c->magic      = EXT_LUT_CFG_MAGIC;
    c->version    = EXT_LUT_CFG_VERSION;
    c->bytes      = EXT_LUT_CFG_BYTES;
    c->seq        = seq;
    c->master_on  = c->master_on  ? 1u : 0u;
    c->preview_on = c->preview_on ? 1u : 0u;
    c->still_on   = c->still_on   ? 1u : 0u;
    c->live_on    = c->live_on    ? 1u : 0u;
    memset(c->reserved, 0, sizeof(c->reserved));
    c->crc32 = 0u;
    c->crc32 = lut_cfg_crc(c);
}

int ext_lut_cfg_valid(const ExtLutCfg *c) {
    if (!c) return 0;
    if (c->magic != EXT_LUT_CFG_MAGIC || c->version != EXT_LUT_CFG_VERSION ||
        c->bytes != EXT_LUT_CFG_BYTES)
        return 0;
    if (c->master_on > 1u || c->preview_on > 1u || c->still_on > 1u || c->live_on > 1u)
        return 0;
    for (uint32_t i = 0u; i < sizeof(c->reserved); ++i)
        if (c->reserved[i] != 0u) return 0;
    return c->crc32 == lut_cfg_crc(c);
}

static uint32_t pt_cfg_crc(const ExtPortraitCfg *c) {
    uint8_t raw[EXT_PT_CFG_BYTES];
    memcpy(raw, c, sizeof(raw));
    raw[12] = raw[13] = raw[14] = raw[15] = 0u;
    return ext_crc32_ieee(raw, EXT_PT_CFG_BYTES);
}

void ext_pt_cfg_finalize(ExtPortraitCfg *c, uint32_t seq) {
    c->magic       = EXT_PT_CFG_MAGIC;
    c->version     = EXT_PT_CFG_VERSION;
    c->bytes       = EXT_PT_CFG_BYTES;
    c->seq         = seq;
    c->portrait_on = c->portrait_on ? 1u : 0u;
    memset(c->reserved, 0, sizeof(c->reserved));
    c->crc32 = 0u;
    c->crc32 = pt_cfg_crc(c);
}

int ext_pt_cfg_valid(const ExtPortraitCfg *c) {
    if (!c) return 0;
    if (c->magic != EXT_PT_CFG_MAGIC || c->version != EXT_PT_CFG_VERSION ||
        c->bytes != EXT_PT_CFG_BYTES || c->portrait_on > 1u)
        return 0;
    for (uint32_t i = 0u; i < sizeof(c->reserved); ++i)
        if (c->reserved[i] != 0u) return 0;
    return c->crc32 == pt_cfg_crc(c);
}

static uint32_t fs_cfg_crc(const Z8FilmSimConfig *c) {
    uint8_t raw[Z8_FILMSIM_CFG_BYTES];
    memcpy(raw, c, sizeof(raw));
    raw[12] = raw[13] = raw[14] = raw[15] = 0u;
    return ext_crc32_ieee(raw, Z8_FILMSIM_CFG_BYTES);
}

static void fs_cfg_finalize(Z8FilmSimConfig *c, uint32_t seq) {
    c->magic   = Z8_FILMSIM_CFG_MAGIC;
    c->version = Z8_FILMSIM_CFG_VERSION;
    c->bytes   = Z8_FILMSIM_CFG_BYTES;
    c->seq     = seq;
    if (c->film_style > Z8_STYLE_FUJI_ZF) c->film_style = Z8_STYLE_OFF;
    if (c->film_style == Z8_STYLE_FUJIFILM) c->film_style = Z8_STYLE_OFF;
    if (c->film_style == Z8_STYLE_FUJI_ZF) c->film_style = Z8_STYLE_NIKON_ZF;
    if (c->zf_intensity > Z8_ZF_INTENSITY_MAX) c->zf_intensity = Z8_ZF_INTENSITY_MAX;
    if (c->zf_size < Z8_ZF_SIZE_MIN || c->zf_size > Z8_ZF_SIZE_MAX) c->zf_size = Z8_ZF_SIZE_DEFAULT;
    if (c->zf_blur_mode > Z8_ZF_BLUR_SHARP) c->zf_blur_mode = Z8_ZF_BLUR_DEFAULT;
    if (c->hdf_level > Z8_HDF_STRONG) c->hdf_level = Z8_HDF_OFF;
    if (c->hdf_style > Z8_HDF_STYLE_MAX) c->hdf_style = Z8_HDF_STYLE_STANDARD;
    c->live_link       = c->live_link ? 1u : 0u;
    c->apply_mode      = c->apply_mode ? 1u : 0u;
    c->xm6_mode        = c->xm6_mode ? 1u : 0u;
    c->wysiwyg_preview = c->wysiwyg_preview ? 1u : 0u;
    c->fuji_chrome = 0u;
    c->fuji_fx_blue = 0u;
    c->fuji_lut_slot = 0u;
    c->fuji_lut_strength = Z8_FUJI_LUT_STRENGTH_DEFAULT;
    c->fuji_grain = 0u;
    memset(c->reserved, 0, sizeof(c->reserved));
    c->crc32 = 0u;
    c->crc32 = fs_cfg_crc(c);
}

static int fs_cfg_valid(const Z8FilmSimConfig *c) {
    if (!c) return 0;
    if (c->magic != Z8_FILMSIM_CFG_MAGIC || c->version != Z8_FILMSIM_CFG_VERSION ||
        c->bytes != Z8_FILMSIM_CFG_BYTES)
        return 0;
    if (c->film_style > Z8_STYLE_FUJI_ZF || c->zf_intensity > Z8_ZF_INTENSITY_MAX ||
        c->zf_size < Z8_ZF_SIZE_MIN || c->zf_size > Z8_ZF_SIZE_MAX ||
        c->zf_blur_mode > 1u || c->hdf_level > Z8_HDF_STRONG ||
        c->hdf_style > Z8_HDF_STYLE_MAX ||
        c->live_link > 1u || c->apply_mode > 1u || c->xm6_mode > 1u ||
        c->wysiwyg_preview > 1u)
        return 0;
    return c->crc32 == fs_cfg_crc(c);
}

static void fs_cfg_default(Z8FilmSimConfig *c) {
    memset(c, 0, sizeof(*c));
    c->film_style      = Z8_STYLE_OFF;
    c->zf_intensity    = 0u;
    c->zf_size         = Z8_ZF_SIZE_DEFAULT;
    c->zf_blur_mode    = Z8_ZF_BLUR_DEFAULT;
    c->hdf_level       = Z8_HDF_OFF;
    c->hdf_style       = Z8_HDF_STYLE_STANDARD;
    c->live_link       = Z8_LIVE_LINK_OFF;
    c->apply_mode      = Z8_FS_APPLY_GLOBAL;
    c->xm6_mode        = Z8_XM6_MODE_AUTO;
    c->wysiwyg_preview = Z8_WYSIWYG_OFF;
    fs_cfg_finalize(c, 0u);
}

#ifdef V71R7_HOST_TEST
void ext_fs_cfg_finalize_host(Z8FilmSimConfig *c, uint32_t seq) { fs_cfg_finalize(c, seq); }
int  ext_fs_cfg_valid_host(const Z8FilmSimConfig *c)            { return fs_cfg_valid(c); }
void ext_fs_cfg_default_host(Z8FilmSimConfig *c)                { fs_cfg_default(c); }
#endif

/* ============================================================================
 * 2. Platform ROM Bindings (bare-metal AArch64; stubbed in host codec tests)
 * ============================================================================ */
#ifndef V71R7_HOST_TEST

#define FN(a, t) ((t)(uintptr_t)UINT64_C(a))
#define ROM_CARD_OPEN   FN(0x402dd4f8, int32_t  (*)(const char *, uint32_t, uint32_t))
#define ROM_CARD_CLOSE  FN(0x402dd558, uint32_t (*)(int32_t))
#define ROM_CARD_READ   FN(0x402dd6c8, uint32_t (*)(int32_t, void *, uint32_t, uint32_t *))
#define ROM_CARD_WRITE  FN(0x402dd78c, uint32_t (*)(int32_t, const void *, uint32_t, uint32_t *, void *))
#define ROM_CARD_REMOVE FN(0x402dda4c, uint32_t (*)(const char *))
#define ROM_CARD_MKDIR  FN(0x402ddbdc, uint32_t (*)(const char *))
#define ROM_DIR_OPEN    FN(0x402ddc6c, uint32_t (*)(const char *, int32_t *))
#define ROM_DIR_NEXT    FN(0x402ddd1c, uint32_t (*)(int32_t, void *))
#define ROM_DIR_CLOSE   FN(0x402ddd6c, uint32_t (*)(int32_t))
#define ROM_HEAP_ALLOC  FN(0x40d2c408, void *(*)(uint32_t, uint32_t))
#define ROM_HEAP_FREE   FN(0x40d2c448, void (*)(void *))

#define SLOTS_RECORDS_VA   UINT64_C(0xa1166b080)
#define SLOTS_PROXY_VA     (Z8_NF_SLOTS_LIMIT_VA + 0x10u)
#define SLOTS_SELECTORS_VA UINT64_C(0xa02983cf8)
#define SLOTS_NATIVE_SEL   FN(0x403f96a8, uint32_t (*)(uint32_t))
#define SLOTS_NATIVE_GET   FN(0x410df224, uint32_t (*)(uint32_t))
#define SLOTS_NATIVE_SET   FN(0x41015d6c, uint32_t (*)(uint32_t, uint32_t, void *))
#define SLOTS_INVAL_FN     ((void (*)(void))(uintptr_t)Z8_NF_SLOTS_INVALIDATE)
#define SLOTS_INHERIT_KEY  0x0300122cu
#define NATIVE_ENOENT      0x80000010u
#define NATIVE_DIR_EOF     0x80000030u

#define EXT_CFG_CTX_MAGIC  UINT32_C(0x3143464E) /* 'NFC1' */

typedef struct {
    uint32_t magic;
    uint32_t probed;
    uint64_t probe_start_us;
    uint64_t last_probe_us;
    uint64_t last_c64_poll_us;
    uint64_t c64_dirty_since_us;
    uint32_t c64_dirty_pending;
    uint32_t card_change_ack;

    /* Live Photo cached config + dual-slot state */
    uint8_t  lp_req;
    uint8_t  lp_mute;
    uint8_t  lp_pb_key;
    uint8_t  lp_slot;
    uint8_t  lp_storage;
    uint64_t lp_gen;

    /* FilmSim cached config + dual-slot state */
    Z8FilmSimConfig fs_cfg;
    uint32_t fs_seq;
    uint8_t  fs_slot;

    /* LUT cached config + dual-slot state */
    ExtLutCfg lut_cfg;
    uint32_t lut_seq;
    uint8_t  lut_slot;

    /* SlotCard drive preference + dual-slot state */
    SlotCardDriveCfg sc_drv_cfg;
    uint32_t sc_drv_seq;
    uint8_t  sc_drv_slot;

    /* SlotCard selection + dual-slot state */
    SlotCardSelCfg sc_sel_cfg;
    uint32_t sc_sel_seq;
    uint8_t  sc_sel_slot;

    /* Portrait Video cached config + dual-slot state */
    ExtPortraitCfg pt_cfg;
    uint32_t pt_seq;
    uint8_t  pt_slot;

    /* Slow & Quick Motion (S&Q) cached config + dual-slot state */
    ExtSqCfg sq_cfg;
    uint32_t sq_seq;
    uint8_t  sq_slot;

    /* C64 store (heap-allocated lazily ONLY when active & FENESTRA/ present!) */
    Sc      *sc;
    uint32_t sc_loaded;
    uint32_t sc_base_crc[SC_SLOTS];
    uint32_t sc_last_sel[2];
    uint32_t sc_legal[2];

    /* 64B-aligned DMA scratch buffers */
    uint8_t  dma_buf[128] __attribute__((aligned(64)));
    uint8_t  dir_buf[0x280] __attribute__((aligned(64)));
    void    *self_raw;
} ExtCfgCtx;

static inline uint64_t nf_now_us(void) {
    uint64_t t, f;
    __asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f));
    if (!f) f = 24000000u;
    return (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f;
}

static inline void nf_dcache_clean(const void *buf, uint32_t n) {
    uintptr_t p = (uintptr_t)buf & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)buf + n;
    for (; p < end; p += 64u)
        __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
}

static inline int nf_quiesced(void) {
    return __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_NF_STANDBY_QUIESCE_VA,
                           __ATOMIC_ACQUIRE) != 0u;
}

static ExtCfgCtx *cfg_ctx_get(int create) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    uintptr_t p = __atomic_load_n(&c->ext_cfg_ctx, __ATOMIC_ACQUIRE);
    if (p > 1u) {
        ExtCfgCtx *ctx = (ExtCfgCtx *)p;
        return (ctx->magic == EXT_CFG_CTX_MAGIC) ? ctx : NULL;
    }
    if (!create || p == 1u) return NULL;
    uintptr_t exp = 0u;
    if (!__atomic_compare_exchange_n(&c->ext_cfg_ctx, &exp, (uintptr_t)1u,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return NULL;
    }
    void *raw = ROM_HEAP_ALLOC((uint32_t)(sizeof(ExtCfgCtx) + 64u), 0u);
    if (!raw) {
        __atomic_store_n(&c->ext_cfg_ctx, 0u, __ATOMIC_RELEASE);
        return NULL;
    }
    uintptr_t aligned = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
    ExtCfgCtx *ctx = (ExtCfgCtx *)aligned;
    memset(ctx, 0, sizeof(*ctx));
    ctx->self_raw = raw;
    ctx->lp_pb_key = 9u;
    fs_cfg_default(&ctx->fs_cfg);
    ctx->lut_cfg.master_on = 1u;
    ctx->lut_cfg.preview_on = 1u;
    ctx->lut_cfg.still_on = 1u;
    ctx->lut_cfg.live_on = 1u;
    ext_lut_cfg_finalize(&ctx->lut_cfg, 0u);
    sc_cfg_finalize(&ctx->sc_drv_cfg, 0u, SC_DRIVE_AUTO);
    sc_sel_finalize(&ctx->sc_sel_cfg, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    ext_pt_cfg_finalize(&ctx->pt_cfg, 0u);
    ext_sq_cfg_default(&ctx->sq_cfg);
    __atomic_store_n(&ctx->magic, EXT_CFG_CTX_MAGIC, __ATOMIC_RELEASE);
    __atomic_store_n(&c->ext_cfg_ctx, (uintptr_t)ctx, __ATOMIC_RELEASE);
    return ctx;
}

static void make_fen_path(char out[64], char drv, const char *name) {
    out[0] = (drv == 'B') ? 'B' : 'A';
    out[1] = ':'; out[2] = '\\';
    out[3] = 'F'; out[4] = 'E'; out[5] = 'N'; out[6] = 'E';
    out[7] = 'S'; out[8] = 'T'; out[9] = 'R'; out[10] = 'A';
    uint32_t at = 11u;
    if (name && name[0]) {
        out[at++] = '\\';
        while (*name && at < 63u) out[at++] = *name++;
    }
    out[at] = '\0';
}

static int file_exists_raw(const char *path) {
    int32_t fd = ROM_CARD_OPEN(path, 0u, 0x20u);
    if (fd >= 0 && (uint32_t)fd != 0x7fff0000u) {
        (void)ROM_CARD_CLOSE(fd);
        return 1;
    }
    return 0;
}

static int dir_exists_raw(const char *path) {
    int32_t fd = -1;
    uint32_t rc = ROM_DIR_OPEN(path, &fd);
    if (rc == 0u && fd >= 0) {
        (void)ROM_DIR_CLOSE(fd);
        return 1;
    }
    return 0;
}

static int read_small_file(const char *path, void *dst, uint32_t cap, uint32_t *got_out) {
    if (got_out) *got_out = 0u;
    int32_t fd = ROM_CARD_OPEN(path, 0u, 0x20u);
    if (fd < 0 || (uint32_t)fd == 0x7fff0000u) return 0;
    uint32_t total = 0u;
    while (total < cap) {
        uint32_t got = 0u;
        uint32_t rc = ROM_CARD_READ(fd, (uint8_t *)dst + total, cap - total, &got);
        if (rc != 0u) { (void)ROM_CARD_CLOSE(fd); return 0; }
        if (got == 0u) break;
        total += got;
    }
    uint32_t crc = ROM_CARD_CLOSE(fd);
    if (got_out) *got_out = total;
    return (crc == 0u);
}

static int write_small_file(ExtCfgCtx *ctx, const char *path, const void *src, uint32_t bytes) {
    if (bytes > sizeof(ctx->dma_buf)) return 0;
    memcpy(ctx->dma_buf, src, bytes);
    nf_dcache_clean(ctx->dma_buf, bytes);
    int32_t fd = ROM_CARD_OPEN(path, 0x301u, 0x20u);
    if (fd < 0 || (uint32_t)fd == 0x7fff0000u) return 0;
    uint32_t done = 0u;
    uint32_t wr = ROM_CARD_WRITE(fd, ctx->dma_buf, bytes, &done, NULL);
    uint32_t cl = ROM_CARD_CLOSE(fd);
    return (wr == 0u && done == bytes && cl == 0u);
}

static char active_drv_char(void) {
    uint32_t d = __atomic_load_n(&z8_nf_ctrl()->active_drive, __ATOMIC_ACQUIRE);
    return (d == 2u) ? 'B' : 'A';
}

/* ============================================================================
 * 3. Direct EL1 Portrait & C64 Hardware Access Helpers
 * ============================================================================ */
static void hw_set_portrait(uint32_t on) {
    uint32_t v = on ? 1u : 0u;
    __atomic_store_n((volatile uint32_t *)(uintptr_t)Z8_NF_PORTRAIT_GATE_VA, v, __ATOMIC_RELEASE);
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&z8_nf_ctrl()->portrait_on, v, __ATOMIC_RELEASE);
}

static void hw_set_c64_limit(uint32_t limit) {
    if (limit != 9u && limit != 32u && limit != 64u) limit = 64u;
    __atomic_store_n((volatile uint32_t *)(uintptr_t)Z8_NF_SLOTS_LIMIT_VA, limit, __ATOMIC_RELEASE);
    __asm__ volatile("dmb ish" ::: "memory");
    SLOTS_INVAL_FN();
    __atomic_store_n(&z8_nf_ctrl()->c64_limit, limit, __ATOMIC_RELEASE);
}

static uint8_t *hw_slot_rec(uint32_t idx) {
    return (uint8_t *)(uintptr_t)(SLOTS_RECORDS_VA + (uint64_t)idx * SC_RECORD);
}

static void hw_slot_keys(uint32_t idx, uint32_t keys[3]) {
    uint32_t bank = idx / 64u, slot = idx % 64u;
    for (uint32_t part = 0u; part < 3u; ++part)
        keys[part] = (part == 1u ? 0u : UINT32_C(0x01000000)) | ((0x7cu + bank) << 8u) | (slot << 2u) | part;
}

static int hw_slot_rec_valid(uint32_t idx, const uint8_t *rec) {
    uint32_t keys[3];
    hw_slot_keys(idx, keys);
    if (rd_u32(rec) != 1u) return 0;
    for (uint32_t p = 0u; p < 3u; ++p)
        if (rd_u32(rec + 4u + 4u * p) != keys[p]) return 0;
    return 1;
}

static void hw_set_proxy(uint32_t photo_proxy, uint32_t movie_proxy) {
    volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)SLOTS_PROXY_VA;
    if (photo_proxy < 0x1000u)
        __atomic_store_n(&w[0], photo_proxy | UINT32_C(0x80000000), __ATOMIC_RELEASE);
    if (movie_proxy < 0x1000u)
        __atomic_store_n(&w[1], movie_proxy | UINT32_C(0x80000000), __ATOMIC_RELEASE);
}

static int hw_apply_selector(uint32_t bank, uint32_t selector) {
    uint32_t base = selector & 0xf000u;
    uint32_t idx = (selector & 0xfffu) + (base == 0x2000u ? 64u : 0u);
    uint32_t lim = __atomic_load_n((volatile uint32_t *)(uintptr_t)Z8_NF_SLOTS_LIMIT_VA, __ATOMIC_ACQUIRE);
    if (bank > 1u || (bank ? base != 0x2000u : base != 0x1000u)) return 0;
    if (idx >= 128u || (idx % 64u) < 9u || (idx % 64u) >= lim) return 0;
    if (rd_u32(hw_slot_rec(idx)) != 1u) return 0;
    if (bank == 1u) {
        uint32_t scratch[4] = { 0u, 0u, 0u, 0u };
        if (!(SLOTS_NATIVE_SET(SLOTS_INHERIT_KEY, 0u, scratch) & 1u)) return 0;
    }
    return SLOTS_NATIVE_SEL(selector) == 1u;
}

/* ============================================================================
 * 4. Pure-EL1 Sc (SC*.REC) Synchronous Driver (runs on CPU2 prio-30 worker)
 * ============================================================================ */
static int parse_sc_rec_gen(const uint8_t entry[0x280], uint32_t *gen_out) {
    unsigned attrs = entry[0x20eu];
    if ((attrs & 8u) || (attrs & 16u)) return 0;
    char name[32];
    int lfn = (entry[0x0eu] || entry[0x0fu]);
    uint32_t lim = lfn ? 31u : 13u, n = 0u;
    for (; n < lim; ++n) {
        unsigned c = lfn ? ((unsigned)entry[14u + 2u * n] | ((unsigned)entry[15u + 2u * n] << 8u))
                         : (unsigned)entry[n];
        if (!c) break;
        if (c > 127u) return 0;
        if (c >= 'A' && c <= 'Z') c += ('a' - 'A');
        name[n] = (char)c;
    }
    if (n != 14u) return 0;
    if (name[0] != 's' || name[1] != 'c' || name[10] != '.' ||
        name[11] != 'r' || name[12] != 'e' || name[13] != 'c')
        return 0;
    uint32_t g = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        char ch = name[2u + i];
        uint32_t d;
        if (ch >= '0' && ch <= '9') d = (uint32_t)(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = 10u + (uint32_t)(ch - 'a');
        else return 0;
        g = (g << 4u) | d;
    }
    if (g == 0u || g > SC_MAX_GEN) return 0;
    *gen_out = g;
    return 1;
}

static uint32_t scan_highest_sc_gen(ExtCfgCtx *ctx, char drv) {
    char dirp[64];
    make_fen_path(dirp, drv, NULL);
    int32_t dfd = -1;
    if (ROM_DIR_OPEN(dirp, &dfd) != 0u || dfd < 0) return 0u;
    uint32_t best = 0u;
    for (uint32_t guard = 0u; guard < 2048u; ++guard) {
        if (nf_quiesced()) break;
        memset(ctx->dir_buf, 0, sizeof(ctx->dir_buf));
        uint32_t rc = ROM_DIR_NEXT(dfd, ctx->dir_buf);
        if (rc != 0u) break;
        uint32_t g = 0u;
        if (parse_sc_rec_gen(ctx->dir_buf, &g) && g > best) best = g;
    }
    (void)ROM_DIR_CLOSE(dfd);
    return best;
}

static void run_sc_machine(ExtCfgCtx *ctx, char drv) {
    Sc *s = ctx->sc;
    if (!s) return;
    ScIo io;
    ScReply rep;
    memset(&rep, 0, sizeof(rep));
    int32_t fd = -1;
    char path[64], fname[16];

    for (uint32_t steps = 0u; steps < 8192u; ++steps) {
        if (nf_quiesced()) {
            if (fd >= 0) { (void)ROM_CARD_CLOSE(fd); fd = -1; }
            s->status = SC_NO_MEDIA;
            return;
        }
        if (sc_next(s, &rep, &io) == SC_DONE) {
            if (fd >= 0) { (void)ROM_CARD_CLOSE(fd); fd = -1; }
            return;
        }
        memset(&rep, 0, sizeof(rep));
        switch (io.op) {
        case SC_IO_SCAN:
            rep.value = scan_highest_sc_gen(ctx, drv);
            rep.result = SC_R_OK;
            break;
        case SC_IO_OPEN_READ:
            sc_name(io.gen, fname);
            make_fen_path(path, drv, fname);
            fd = ROM_CARD_OPEN(path, 0u, 0x20u);
            if (fd >= 0 && (uint32_t)fd != 0x7fff0000u) {
                rep.result = SC_R_OK;
            } else {
                rep.result = ((uint32_t)fd == NATIVE_ENOENT) ? SC_R_MISSING : SC_R_FAILED;
                fd = -1;
            }
            break;
        case SC_IO_CREATE:
            sc_name(io.gen, fname);
            make_fen_path(path, drv, fname);
            fd = ROM_CARD_OPEN(path, 0x101u, 0x20u);
            if (fd >= 0 && (uint32_t)fd != 0x7fff0000u) {
                rep.result = SC_R_OK;
            } else {
                rep.result = SC_R_FAILED;
                fd = -1;
            }
            break;
        case SC_IO_READ:
            if (fd < 0) { rep.result = SC_R_FAILED; break; }
            {
                uint32_t got = 0u;
                uint32_t rc = ROM_CARD_READ(fd, io.read, io.bytes, &got);
                rep.done = got;
                rep.result = (rc == 0u) ? SC_R_OK : SC_R_FAILED;
            }
            break;
        case SC_IO_WRITE:
            if (fd < 0) { rep.result = SC_R_FAILED; break; }
            {
                uint32_t done = 0u;
                nf_dcache_clean(io.write, io.bytes);
                uint32_t rc = ROM_CARD_WRITE(fd, io.write, io.bytes, &done, NULL);
                rep.done = done;
                rep.result = (rc == 0u && done == io.bytes) ? SC_R_OK : SC_R_FAILED;
            }
            break;
        case SC_IO_CLOSE:
            if (fd >= 0) {
                uint32_t rc = ROM_CARD_CLOSE(fd);
                fd = -1;
                rep.result = (rc == 0u) ? SC_R_OK : SC_R_FAILED;
            } else {
                rep.result = SC_R_OK;
            }
            break;
        case SC_IO_DELETE:
            sc_name(io.gen, fname);
            make_fen_path(path, drv, fname);
            rep.result = (ROM_CARD_REMOVE(path) == 0u) ? SC_R_OK : SC_R_FAILED;
            break;
        default:
            rep.result = SC_R_FAILED;
            break;
        }
    }
    if (fd >= 0) (void)ROM_CARD_CLOSE(fd);
}

static void save_sc_sel_cfg(ExtCfgCtx *ctx, char drv) {
    char p[64];
    uint32_t next_slot = ctx->sc_sel_slot ^ 1u;
    ctx->sc_sel_seq++;
    uint32_t base_gen = ctx->sc ? ctx->sc->head : 0u;
    uint64_t store_id = ctx->sc ? ctx->sc->store_id : 0u;
    sc_sel_finalize(&ctx->sc_sel_cfg, ctx->sc_sel_seq, base_gen, store_id,
                    ctx->sc_sel_cfg.still_sel, ctx->sc_sel_cfg.video_sel,
                    ctx->sc_sel_cfg.still_proxy, ctx->sc_sel_cfg.video_proxy);
    make_fen_path(p, drv, next_slot ? "SCSEL1.CFG" : "SCSEL0.CFG");
    if (write_small_file(ctx, p, &ctx->sc_sel_cfg, sizeof(ctx->sc_sel_cfg))) {
        ctx->sc_sel_slot = (uint8_t)next_slot;
        __atomic_fetch_add(&z8_nf_ctrl()->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&z8_nf_ctrl()->cfg_saves_err, 1u, __ATOMIC_RELAXED);
    }
}

static void c64_boot_load(ExtCfgCtx *ctx, char drv) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    if (!ctx->sc) {
        ctx->sc = (Sc *)ROM_HEAP_ALLOC((uint32_t)sizeof(Sc), 0u);
        if (!ctx->sc) {
            __atomic_store_n(&c->c64_status, Z8_NF_C64_ERR, __ATOMIC_RELEASE);
            return;
        }
    }
    __atomic_store_n(&c->c64_status, Z8_NF_C64_LOADING, __ATOMIC_RELEASE);

    /* Load SCSEL0/1.CFG (dual-slot selection) */
    SlotCardSelCfg best_sel;
    sc_sel_finalize(&best_sel, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    int has_sel = 0;
    uint32_t best_sel_seq = 0u, best_sel_slot = 0u;
    for (uint32_t s = 0u; s < 2u; ++s) {
        char p[64];
        SlotCardSelCfg tmp;
        uint32_t got = 0u;
        make_fen_path(p, drv, s ? "SCSEL1.CFG" : "SCSEL0.CFG");
        if (read_small_file(p, &tmp, sizeof(tmp), &got) && got == sizeof(tmp) &&
            sc_sel_valid(&tmp) && (!has_sel || tmp.seq > best_sel_seq)) {
            best_sel = tmp;
            best_sel_seq = tmp.seq;
            best_sel_slot = s;
            has_sel = 1;
        }
    }
    ctx->sc_sel_cfg = best_sel;
    ctx->sc_sel_seq = best_sel_seq;
    ctx->sc_sel_slot = (uint8_t)best_sel_slot;

    /* Run slotcard.c SC*.REC store loader */
    sc_init(ctx->sc, nf_now_us() ^ UINT64_C(0x5a38c640), 1u);
    sc_begin_load(ctx->sc);
    run_sc_machine(ctx, drv);

    uint32_t desired_limit = 64u;
    if (ctx->sc->limit == 9u || ctx->sc->limit == 32u || ctx->sc->limit == 64u) {
        desired_limit = ctx->sc->limit;
    }
    /* Set limit word BEFORE injecting records into 0xA1166B080 */
    hw_set_c64_limit(desired_limit);

    uint32_t used = 0u;
    for (uint32_t i = 0u; i < SC_SLOTS; ++i) {
        uint32_t slot = i % 64u;
        if (slot < 9u || slot >= desired_limit) continue;
        if (ctx->sc->used[i] && hw_slot_rec_valid(i, ctx->sc->records[i])) {
            memcpy(hw_slot_rec(i), ctx->sc->records[i], SC_RECORD);
            ctx->sc_base_crc[i] = sc_crc32(0u, ctx->sc->records[i], SC_RECORD);
            ++used;
        } else {
            ctx->sc_base_crc[i] = sc_crc32(0u, hw_slot_rec(i), SC_RECORD);
        }
    }
    SLOTS_INVAL_FN();

    /* Establish stock-legal shutdown proxies & restore saved extended selector */
    const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS_VA;
    uint32_t cur_photo = sel[0], cur_movie = sel[1];
    ctx->sc_legal[0] = (cur_photo < 0x1000u) ? cur_photo : 0x258u;
    ctx->sc_legal[1] = (cur_movie < 0x1000u) ? cur_movie : 0u;
    int sel_matches_store = (has_sel &&
                             (best_sel.store_id == 0u || best_sel.store_id == ctx->sc->store_id));
    uint32_t px0 = (sel_matches_store && best_sel.still_proxy < 0x1000u)
                       ? best_sel.still_proxy : ctx->sc_legal[0];
    uint32_t px1 = (sel_matches_store && best_sel.video_proxy < 0x1000u)
                       ? best_sel.video_proxy : ctx->sc_legal[1];
    hw_set_proxy(px0, px1);

    uint32_t want0 = sel_matches_store ? best_sel.still_sel : ctx->sc->selection[0];
    uint32_t want1 = sel_matches_store ? best_sel.video_sel : ctx->sc->selection[1];
    if (want0 >= 0x1000u && cur_photo < 0x1000u) (void)hw_apply_selector(0u, want0);
    if (want1 >= 0x2000u && cur_movie < 0x1000u) (void)hw_apply_selector(1u, want1);
    ctx->sc_last_sel[0] = sel[0];
    ctx->sc_last_sel[1] = sel[1];

    ctx->sc_loaded = 1u;
    __atomic_store_n(&c->c64_used_slots, used, __ATOMIC_RELEASE);
    __atomic_store_n(&c->c64_head_gen, ctx->sc->head, __ATOMIC_RELEASE);
    __atomic_store_n(&c->c64_status,
                     (ctx->sc->status == SC_OK) ? Z8_NF_C64_READY :
                     (ctx->sc->status == SC_EMPTY_STORE) ? Z8_NF_C64_EMPTY : Z8_NF_C64_ERR,
                     __ATOMIC_RELEASE);
}

static void c64_commit_dirty(ExtCfgCtx *ctx, char drv, int force_limit_commit) {
    if (!ctx->sc || !ctx->sc_loaded || nf_quiesced()) return;
    volatile Z8NfControlState *c = z8_nf_ctrl();
    uint32_t lim = __atomic_load_n(&c->c64_limit, __ATOMIC_ACQUIRE);
    if (lim < 9u) return;

    uint32_t dirty_cnt = 0u, used = 0u;
    for (uint32_t i = 0u; i < SC_SLOTS; ++i) {
        uint32_t slot = i % 64u;
        if (slot < 9u || slot >= lim) continue;
        const uint8_t *rec = hw_slot_rec(i);
        uint32_t crc = sc_crc32(0u, rec, SC_RECORD);
        if (rd_u32(rec) == 1u) ++used;
        if (crc != ctx->sc_base_crc[i]) {
            if (hw_slot_rec_valid(i, rec)) {
                sc_put_record(ctx->sc, i, rec);
                ctx->sc_base_crc[i] = crc;
                ++dirty_cnt;
            }
        }
    }

    const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS_VA;
    uint32_t s0 = sel[0], s1 = sel[1];
    int sel_changed = (s0 != ctx->sc_last_sel[0] || s1 != ctx->sc_last_sel[1]);
    if (s0 < 0x1000u) ctx->sc_legal[0] = s0;
    if (s1 < 0x1000u) ctx->sc_legal[1] = s1;
    hw_set_proxy(ctx->sc_legal[0], ctx->sc_legal[1]);

    if (dirty_cnt > 0u || force_limit_commit) {
        ctx->sc->next_selection[0] = s0;
        ctx->sc->next_selection[1] = s1;
        ctx->sc->next_proxy[0] = ctx->sc_legal[0];
        ctx->sc->next_proxy[1] = ctx->sc_legal[1];
        ctx->sc->next_limit = lim;
        sc_begin_commit(ctx->sc);
        run_sc_machine(ctx, drv);
        if (ctx->sc->status == SC_OK) {
            __atomic_fetch_add(&c->c64_commits, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&c->c64_head_gen, ctx->sc->head, __ATOMIC_RELEASE);
            __atomic_store_n(&c->c64_status, Z8_NF_C64_READY, __ATOMIC_RELEASE);
        }
    }

    if (sel_changed || dirty_cnt > 0u || force_limit_commit) {
        ctx->sc_last_sel[0] = s0;
        ctx->sc_last_sel[1] = s1;
        ctx->sc_sel_cfg.still_sel   = s0;
        ctx->sc_sel_cfg.video_sel   = s1;
        ctx->sc_sel_cfg.still_proxy = ctx->sc_legal[0];
        ctx->sc_sel_cfg.video_proxy = ctx->sc_legal[1];
        save_sc_sel_cfg(ctx, drv);
    }
    __atomic_store_n(&c->c64_used_slots, used, __ATOMIC_RELEASE);
    ctx->c64_dirty_pending = 0u;
}

/* ============================================================================
 * 5. Dual-Slot Config Load & Save Helpers
 * ============================================================================ */
static void load_all_configs(ExtCfgCtx *ctx, char drv) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    uint32_t loaded_bits = 0u;

    /* 1. Live Photo: live-z8.0 / live-z8.1 */
    {
        uint64_t best_gen = 0u;
        uint32_t b_req = 0u, b_mute = 0u, b_pbk = 2u, b_st = 0u, b_slot = 0u;
        int found = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char p[64];
            uint8_t buf[EXT_LP_CFG_BYTES];
            uint32_t got = 0u;
            uint64_t g = 0u;
            uint32_t r = 0u, m = 0u, k = 0u, st = 0u;
            make_fen_path(p, drv, s ? "live-z8.1" : "live-z8.0");
            if (read_small_file(p, buf, sizeof(buf), &got) &&
                ext_lp_cfg_decode_ex(buf, got, &g, &r, &m, &k, &st) &&
                (!found || g > best_gen)) {
                best_gen = g; b_req = r; b_mute = m; b_pbk = k; b_st = st; b_slot = s;
                found = 1;
            }
        }
        ctx->lp_gen = best_gen;
        ctx->lp_slot = (uint8_t)b_slot;
        ctx->lp_req = (uint8_t)b_req;
        ctx->lp_mute = (uint8_t)b_mute;
        ctx->lp_pb_key = (b_pbk == 1u) ? 0u : 9u;
        ctx->lp_storage = (uint8_t)(b_st == 2u ? 2u : 0u);
        if (found) loaded_bits |= Z8_NF_SAVE_LIVEPHOTO;

        LivePhotoIpcSetCfg set = {
            .magic = LP_IPC_MAGIC,
            .requested = ctx->lp_req,
            .mute = ctx->lp_mute,
            .pb_key = ctx->lp_pb_key,
            .apply_mask = (uint8_t)(LP_SET_MASK_ALL | LP_SET_MASK_STORAGE),
            .storage_target = ctx->lp_storage,
            .pad_storage = { 0u, 0u, 0u },
            .reserved1 = 0u
        };
        uint32_t rsz = 0u;
        (void)live_ipc_service_call(LP_OP_SET_CFG, &set, sizeof(set), NULL, &rsz);
    }

    /* 2. FilmSim: FLMSIM0.CFG / FLMSIM1.CFG */
    {
        Z8FilmSimConfig best;
        fs_cfg_default(&best);
        uint32_t best_seq = 0u, best_slot = 0u;
        int found = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char p[64];
            Z8FilmSimConfig tmp;
            uint32_t got = 0u;
            make_fen_path(p, drv, s ? "FLMSIM1.CFG" : "FLMSIM0.CFG");
            if (read_small_file(p, &tmp, sizeof(tmp), &got) && got == sizeof(tmp) &&
                fs_cfg_valid(&tmp) && (!found || tmp.seq > best_seq)) {
                best = tmp; best_seq = tmp.seq; best_slot = s; found = 1;
            }
        }
        fs_cfg_finalize(&best, best_seq);
        ctx->fs_cfg = best;
        ctx->fs_seq = best_seq;
        ctx->fs_slot = (uint8_t)best_slot;
        if (found) loaded_bits |= Z8_NF_SAVE_FILMSIM;

        uint32_t rsz = 0u;
        (void)filmsim_runtime_service_call(Z8_FS_OP_SET, &ctx->fs_cfg, sizeof(ctx->fs_cfg), NULL, &rsz);
    }

    /* 3. 3D LUT gates: FXLUT0.CFG / FXLUT1.CFG */
    {
        ExtLutCfg best;
        memset(&best, 0, sizeof(best));
        best.master_on = 1u; best.preview_on = 1u; best.still_on = 1u; best.live_on = 1u;
        ext_lut_cfg_finalize(&best, 0u);
        uint32_t best_seq = 0u, best_slot = 0u;
        int found = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char p[64];
            ExtLutCfg tmp;
            uint32_t got = 0u;
            make_fen_path(p, drv, s ? "FXLUT1.CFG" : "FXLUT0.CFG");
            if (read_small_file(p, &tmp, sizeof(tmp), &got) && got == sizeof(tmp) &&
                ext_lut_cfg_valid(&tmp) && (!found || tmp.seq > best_seq)) {
                best = tmp; best_seq = tmp.seq; best_slot = s; found = 1;
            }
        }
        ctx->lut_cfg = best;
        ctx->lut_seq = best_seq;
        ctx->lut_slot = (uint8_t)best_slot;
        if (found) loaded_bits |= Z8_NF_SAVE_LUT;

        uint8_t smask = (uint8_t)((best.preview_on ? V71R7_LUT_STAGE_PREVIEW : 0u) |
                                  (best.still_on   ? V71R7_LUT_STAGE_STILL   : 0u) |
                                  (best.live_on    ? V71R7_LUT_STAGE_LIVE    : 0u));
        V71r7LutIpcSetCfg set = {
            .magic = V71R7_LUT_IPC_MAGIC,
            .version = V71R7_LUT_IPC_VERSION,
            .bytes = (uint16_t)sizeof(V71r7LutIpcSetCfg),
            .master_on = best.master_on,
            .stage_mask = smask,
            .reserved = { 0u, 0u, 0u, 0u, 0u, 0u }
        };
        uint32_t rsz = 0u;
        (void)v71r7_lut_ipc_service_call(V71R7_LUT_OP_SET_CFG, &set, sizeof(set), NULL, &rsz);
    }

    /* 4. Portrait Video: PORTRAIT0.CFG / PORTRAIT1.CFG (defaults Off) */
    {
        ExtPortraitCfg best;
        memset(&best, 0, sizeof(best));
        ext_pt_cfg_finalize(&best, 0u);
        uint32_t best_seq = 0u, best_slot = 0u;
        int found = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char p[64];
            ExtPortraitCfg tmp;
            uint32_t got = 0u;
            make_fen_path(p, drv, s ? "PORTRAIT1.CFG" : "PORTRAIT0.CFG");
            if (read_small_file(p, &tmp, sizeof(tmp), &got) && got == sizeof(tmp) &&
                ext_pt_cfg_valid(&tmp) && (!found || tmp.seq > best_seq)) {
                best = tmp; best_seq = tmp.seq; best_slot = s; found = 1;
            }
        }
        ctx->pt_cfg = best;
        ctx->pt_seq = best_seq;
        ctx->pt_slot = (uint8_t)best_slot;
        if (found) loaded_bits |= Z8_NF_SAVE_PORTRAIT;
        hw_set_portrait(best.portrait_on);
    }

    /* 4b. Slow & Quick Motion (S&Q): SQ0.CFG / SQ1.CFG (v2 + seamless v1 migration) */
    {
        ExtSqCfg best;
        ext_sq_cfg_default(&best);
        uint32_t best_seq = 0u, best_slot = 0u;
        int found = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char p[64];
            uint8_t raw[EXT_SQ_CFG_BYTES];
            ExtSqCfg tmp;
            uint32_t got = 0u;
            make_fen_path(p, drv, s ? "SQ1.CFG" : "SQ0.CFG");
            if (read_small_file(p, raw, sizeof(raw), &got) && got == sizeof(raw) &&
                ext_sq_cfg_decode_compat(raw, &tmp) && (!found || tmp.seq > best_seq)) {
                best = tmp; best_seq = tmp.seq; best_slot = s; found = 1;
            }
        }
        ctx->sq_cfg = best;
        ctx->sq_seq = best_seq;
        ctx->sq_slot = (uint8_t)best_slot;
        if (found) loaded_bits |= Z8_NF_SAVE_SQ;
        z8_sq_runtime_apply_v2(&best);
    }

    __atomic_store_n(&c->boot_cfg_loaded, loaded_bits, __ATOMIC_RELEASE);

    /* 5. C64 Picture Control store */
    c64_boot_load(ctx, drv);
}

static void flush_dirty_saves(ExtCfgCtx *ctx) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    uint32_t dirty = __atomic_exchange_n(&c->save_dirty_mask, 0u, __ATOMIC_ACQ_REL);
    if (!dirty) return;

    char drv = active_drv_char();
    char p[64];

    if (dirty & Z8_NF_ACT_INIT_DIR) {
        __atomic_store_n((volatile uint32_t *)(uintptr_t)Z8_NF_DRIVE_OVERRIDE_VA, 0u, __ATOMIC_RELEASE);
        volatile uint32_t *cs = (volatile uint32_t *)(uintptr_t)Z8_NF_CARDSLOT_VA;
        if (__atomic_load_n(&cs[0], __ATOMIC_ACQUIRE) == UINT32_C(0x314c5343)) {
            __atomic_store_n(&cs[1], 0u, __ATOMIC_RELEASE);
        }
        uint32_t rc = ROM_CARD_MKDIR("A:\\FENESTRA");
        if (rc != 0u) rc = ROM_CARD_MKDIR("B:\\FENESTRA");
        __atomic_store_n(&c->init_dir_err, rc, __ATOMIC_RELEASE);
        ctx->probed = 0u;
        ctx->probe_start_us = 0u;
        return;
    }

    if (dirty & Z8_NF_ACT_REPROBE) {
        __atomic_store_n((volatile uint32_t *)(uintptr_t)Z8_NF_DRIVE_OVERRIDE_VA, 0u, __ATOMIC_RELEASE);
        volatile uint32_t *cs = (volatile uint32_t *)(uintptr_t)Z8_NF_CARDSLOT_VA;
        if (__atomic_load_n(&cs[0], __ATOMIC_ACQUIRE) == UINT32_C(0x314c5343)) {
            __atomic_store_n(&cs[1], 0u, __ATOMIC_RELEASE);
        }
        ctx->probed = 0u;
        ctx->probe_start_us = 0u;
        return;
    }

    if (z8_nf_is_safe_bypass()) return;

    if (dirty & Z8_NF_ACT_RESET_ALL) {
        ext_cfg_apply_live(0u, 0u, 9u);
        ext_cfg_apply_live_storage(0u);
        Z8FilmSimConfig fs_def;
        fs_cfg_default(&fs_def);
        ext_cfg_apply_filmsim(&fs_def);
        ext_cfg_apply_lut(1u, 1u, 1u, 1u);
        ext_cfg_clear_lut();
        ext_cfg_apply_portrait(0u);
        ext_cfg_apply_sq_reset_all();
        ext_cfg_apply_pref_drive(SC_DRIVE_AUTO);
        ext_cfg_apply_c64_limit(64u);
        dirty |= Z8_NF_SAVE_LIVEPHOTO | Z8_NF_SAVE_FILMSIM | Z8_NF_SAVE_LUT |
                 Z8_NF_SAVE_PORTRAIT | Z8_NF_SAVE_SQ | Z8_NF_SAVE_SLTCARD | Z8_NF_ACT_C64_SYNC;
    }

    if (dirty & Z8_NF_SAVE_LIVEPHOTO) {
        uint8_t buf[EXT_LP_CFG_BYTES];
        uint32_t ns = ctx->lp_slot ^ 1u;
        ctx->lp_gen++;
        uint32_t pbk = (ctx->lp_pb_key == 0u) ? 1u : 2u;
        ext_lp_cfg_encode_ex(buf, ctx->lp_gen, ctx->lp_req, ctx->lp_mute, pbk, ctx->lp_storage);
        make_fen_path(p, drv, ns ? "live-z8.1" : "live-z8.0");
        if (write_small_file(ctx, p, buf, sizeof(buf))) {
            ctx->lp_slot = (uint8_t)ns;
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }

    if (dirty & Z8_NF_SAVE_FILMSIM) {
        uint32_t ns = ctx->fs_slot ^ 1u;
        ctx->fs_seq++;
        fs_cfg_finalize(&ctx->fs_cfg, ctx->fs_seq);
        make_fen_path(p, drv, ns ? "FLMSIM1.CFG" : "FLMSIM0.CFG");
        if (write_small_file(ctx, p, &ctx->fs_cfg, sizeof(ctx->fs_cfg))) {
            ctx->fs_slot = (uint8_t)ns;
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }

    if (dirty & Z8_NF_SAVE_LUT) {
        uint32_t ns = ctx->lut_slot ^ 1u;
        ctx->lut_seq++;
        ext_lut_cfg_finalize(&ctx->lut_cfg, ctx->lut_seq);
        make_fen_path(p, drv, ns ? "FXLUT1.CFG" : "FXLUT0.CFG");
        if (write_small_file(ctx, p, &ctx->lut_cfg, sizeof(ctx->lut_cfg))) {
            ctx->lut_slot = (uint8_t)ns;
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }

    if (dirty & Z8_NF_SAVE_PORTRAIT) {
        uint32_t ns = ctx->pt_slot ^ 1u;
        ctx->pt_seq++;
        ext_pt_cfg_finalize(&ctx->pt_cfg, ctx->pt_seq);
        make_fen_path(p, drv, ns ? "PORTRAIT1.CFG" : "PORTRAIT0.CFG");
        if (write_small_file(ctx, p, &ctx->pt_cfg, sizeof(ctx->pt_cfg))) {
            ctx->pt_slot = (uint8_t)ns;
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }

    if (dirty & Z8_NF_SAVE_SQ) {
        const volatile Z8SqRuntimeState *sq = z8_sq_state();
        if (__atomic_load_n(&sq->magic, __ATOMIC_ACQUIRE) == EXT_SQ_CFG_MAGIC) {
            ctx->sq_cfg.mode         = (uint8_t)__atomic_load_n(&sq->mode, __ATOMIC_ACQUIRE);
            ctx->sq_cfg.mute_on      = (uint8_t)__atomic_load_n(&sq->mute_on, __ATOMIC_ACQUIRE);
            ctx->sq_cfg.master_on    = (uint8_t)__atomic_load_n(&sq->master_on, __ATOMIC_ACQUIRE);
            ctx->sq_cfg.g1_slot_mask = (uint16_t)(__atomic_load_n(&sq->g1_slot_mask, __ATOMIC_ACQUIRE) & 0x0FFFu);
            for (uint32_t b = 0u; b < 4u; ++b) {
                ctx->sq_cfg.g2_btn_mask[b] = (uint16_t)__atomic_load_n(&sq->g2_btn_mask[b], __ATOMIC_ACQUIRE);
            }
        }
        uint32_t ns = ctx->sq_slot ^ 1u;
        ctx->sq_seq++;
        ext_sq_cfg_finalize(&ctx->sq_cfg, ctx->sq_seq);
        make_fen_path(p, drv, ns ? "SQ1.CFG" : "SQ0.CFG");
        if (write_small_file(ctx, p, &ctx->sq_cfg, sizeof(ctx->sq_cfg))) {
            ctx->sq_slot = (uint8_t)ns;
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }

    if (dirty & Z8_NF_SAVE_SLTCARD) {
        uint32_t ns = ctx->sc_drv_slot ^ 1u;
        ctx->sc_drv_seq++;
        sc_cfg_finalize(&ctx->sc_drv_cfg, ctx->sc_drv_seq, ctx->sc_drv_cfg.drive_mode);
        make_fen_path(p, drv, ns ? "SLTCARD1.CFG" : "SLTCARD0.CFG");
        if (write_small_file(ctx, p, &ctx->sc_drv_cfg, sizeof(ctx->sc_drv_cfg))) {
            ctx->sc_drv_slot = (uint8_t)ns;
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }

    if (dirty & Z8_NF_ACT_C64_SYNC) {
        c64_commit_dirty(ctx, drv, 1);
    }

    if (dirty & Z8_NF_ACT_XM6_DIAG) {
        __atomic_store_n(&c->xm6_diag_state, Z8_NF_XM6_DIAG_RUNNING, __ATOMIC_RELEASE);
        Z8Xm6DiagResult diag;
        memset(&diag, 0, sizeof(diag));
        uint32_t rsz = sizeof(diag);
        int rc = filmsim_runtime_service_call(Z8_FS_OP_XM6_DIAG, NULL, 0u, &diag, &rsz);
        uint32_t pmask = (rc == 0) ? (uint32_t)diag.passed_mask : 0u;
        __atomic_store_n(&c->xm6_diag_mask, pmask, __ATOMIC_RELEASE);
        __atomic_store_n(&c->xm6_diag_state,
                         (rc == 0 && pmask == Z8_XM6_DIAG_ALL_MASK)
                             ? Z8_NF_XM6_DIAG_PASS : Z8_NF_XM6_DIAG_FAIL,
                         __ATOMIC_RELEASE);
    }

    if (dirty & Z8_NF_ACT_FLUSH_LP_LOG) {
        uint32_t rsz = 0u;
        (void)live_ipc_service_call(LP_OP_FLUSH_LOG, NULL, 0u, NULL, &rsz);
    }
}

/* ============================================================================
 * 6. Boot Probe & Periodic Worker Step (called from photo_worker_task_entry)
 * ============================================================================ */
static void boot_probe_step(ExtCfgCtx *ctx, uint64_t now) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    if (!ctx->probe_start_us) {
        ctx->probe_start_us = now;
        __atomic_store_n(&c->boot_phase, Z8_NF_BOOT_PROBING, __ATOMIC_RELEASE);
    }
    if (ctx->last_probe_us && now - ctx->last_probe_us < UINT64_C(150000)) return;
    ctx->last_probe_us = now;

    /* 1. Check SAFE.FLAG on BOTH cards first (unconditional physical override!) */
    if (file_exists_raw("A:\\SAFE.FLAG") || file_exists_raw("A:\\FENESTRA\\SAFE.FLAG") ||
        file_exists_raw("B:\\SAFE.FLAG") || file_exists_raw("B:\\FENESTRA\\SAFE.FLAG")) {
        hw_set_portrait(0u);
        hw_set_c64_limit(9u);
        z8_sq_runtime_reset_dormant();
        __atomic_store_n(&c->safe_bypass, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&c->bypass_reason, Z8_NF_BYPASS_SAFE_FLAG, __ATOMIC_RELEASE);
        __atomic_store_n(&c->enabled_mask, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&c->boot_phase, Z8_NF_BOOT_BYPASS, __ATOMIC_RELEASE);
        __atomic_store_n(&c->magic, Z8_NF_CTRL_MAGIC, __ATOMIC_RELEASE);
        ctx->probed = 1u;
        return;
    }

    /* 2. Check card presence & FENESTRA/ directory on A: and B: */
    int has_a = dir_exists_raw("A:\\FENESTRA");
    int has_b = dir_exists_raw("B:\\FENESTRA");
    /* Note: cardslot.c redirects "A:\\FENESTRA" to B if A lacks it & B has it.
     * Inspect CSL1 state (0xA1171B000) to see exact per-card classification! */
    const volatile uint32_t *cs = (const volatile uint32_t *)(uintptr_t)Z8_NF_CARDSLOT_VA;
    uint32_t cs_magic = __atomic_load_n(&cs[0], __ATOMIC_ACQUIRE);
    uint32_t cs_drive = __atomic_load_n(&cs[1], __ATOMIC_ACQUIRE);
    uint32_t cs_cls_a = __atomic_load_n(&cs[16], __ATOMIC_ACQUIRE);
    uint32_t cs_cls_b = __atomic_load_n(&cs[17], __ATOMIC_ACQUIRE);

    int real_a = (cs_magic == UINT32_C(0x314c5343) && cs_drive == 2u) ? (cs_cls_a == 1u) : has_a;
    int real_b = has_b || (cs_magic == UINT32_C(0x314c5343) && cs_cls_b == 1u);

    if (!real_a && !real_b) {
        /* If physically-inserted cards are still mounting, wait until ALL present cards
         * finish mounting (bounded by 3.0s) before latching No-Card Safe Bypass so dual-card
         * cold boot (e.g. fast CFB A: mounting before slower SD B: holding FENESTRA/) never
         * falsely triggers Safe Bypass! */
        uint32_t ra = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x17a00044);
        uint32_t rb = *(const volatile uint32_t *)(uintptr_t)UINT64_C(0x17a0000c);
        int phys_a = ((ra >> 1u) & 1u) != 0u;
        int phys_b = (rb & 1u) == 0u;
        int any_phys = phys_a || phys_b;
        int root_a = dir_exists_raw("A:\\");
        int root_b = dir_exists_raw("B:\\");
        int all_mounted = (!phys_a || root_a) && (!phys_b || root_b);
        int timed_out = (now - ctx->probe_start_us >= UINT64_C(3000000));
        if (!any_phys || all_mounted || timed_out) {
            hw_set_portrait(0u);
            hw_set_c64_limit(9u);
            z8_sq_runtime_reset_dormant();
            __atomic_store_n(&c->active_drive, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&c->safe_bypass, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&c->bypass_reason, Z8_NF_BYPASS_NO_CARD, __ATOMIC_RELEASE);
            __atomic_store_n(&c->enabled_mask, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&c->boot_phase, Z8_NF_BOOT_BYPASS, __ATOMIC_RELEASE);
            __atomic_store_n(&c->magic, Z8_NF_CTRL_MAGIC, __ATOMIC_RELEASE);
            ctx->probed = 1u;
        }
        return;
    }

    /* 3. Determine active drive (check SLTCARD0/1.CFG preference on auto-detected boot card) */
    char boot_drv = (real_a && (!real_b || cs_drive != 2u)) ? 'A' : 'B';
    SlotCardDriveCfg dcfg;
    sc_cfg_finalize(&dcfg, 0u, SC_DRIVE_AUTO);
    uint32_t best_dseq = 0u, best_dslot = 0u;
    int has_dcfg = 0;
    for (uint32_t s = 0u; s < 2u; ++s) {
        char p[64];
        SlotCardDriveCfg tmp;
        uint32_t got = 0u;
        make_fen_path(p, boot_drv, s ? "SLTCARD1.CFG" : "SLTCARD0.CFG");
        if (read_small_file(p, &tmp, sizeof(tmp), &got) && got == sizeof(tmp) &&
            sc_cfg_valid(&tmp) && (!has_dcfg || tmp.seq > best_dseq)) {
            dcfg = tmp; best_dseq = tmp.seq; best_dslot = s; has_dcfg = 1;
        }
    }
    ctx->sc_drv_cfg = dcfg;
    ctx->sc_drv_seq = best_dseq;
    ctx->sc_drv_slot = (uint8_t)best_dslot;

    char chosen_drv = boot_drv;
    uint32_t ov = 0u;
    if (dcfg.drive_mode == SC_DRIVE_A && real_a) {
        chosen_drv = 'A';
        ov = 1u;
    } else if (dcfg.drive_mode == SC_DRIVE_B && real_b) {
        chosen_drv = 'B';
        ov = 2u;
    }
    __atomic_store_n((volatile uint32_t *)(uintptr_t)Z8_NF_DRIVE_OVERRIDE_VA, ov, __ATOMIC_RELEASE);
    __atomic_store_n(&c->preferred_drive, dcfg.drive_mode, __ATOMIC_RELEASE);
    __atomic_store_n(&c->active_drive, (chosen_drv == 'B') ? 2u : 1u, __ATOMIC_RELEASE);

    /* 4. Publish ACTIVE before calling live_ipc/filmsim/lut apply so gates admit cleanly! */
    __atomic_store_n(&c->safe_bypass, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&c->bypass_reason, Z8_NF_BYPASS_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&c->enabled_mask, Z8_NF_MOD_ALL, __ATOMIC_RELEASE);
    __atomic_store_n(&c->boot_phase, Z8_NF_BOOT_ACTIVE, __ATOMIC_RELEASE);
    __atomic_store_n(&c->magic, Z8_NF_CTRL_MAGIC, __ATOMIC_RELEASE);
    ctx->probed = 1u;

    /* 5. Load & apply all dual-slot configs + C64 SC*.REC store */
    load_all_configs(ctx, chosen_drv);
}

void v71nf_ext_cfg_on_card_change(void) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    __atomic_fetch_add(&c->card_change_seen, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_or(&c->save_dirty_mask, Z8_NF_ACT_REPROBE, __ATOMIC_RELEASE);
}

void v71nf_ext_cfg_worker_step(void) {
    if (nf_quiesced()) return;
    ExtCfgCtx *ctx = cfg_ctx_get(1);
    if (!ctx) return;

    uint64_t now = nf_now_us();

    /* Process pending explicit actions (including init_dir / reprobe under Safe Bypass) */
    if (__atomic_load_n(&z8_nf_ctrl()->save_dirty_mask, __ATOMIC_ACQUIRE) != 0u) {
        flush_dirty_saves(ctx);
    }

    if (!ctx->probed) {
        boot_probe_step(ctx, now);
        return;
    }

    if (z8_nf_is_safe_bypass()) return;

    /* Gentle 2.5s C64 dirty-record & selector watch (0 overhead during shooting/movie!) */
    if (ctx->sc_loaded && (!ctx->last_c64_poll_us || now - ctx->last_c64_poll_us >= UINT64_C(2500000))) {
        ctx->last_c64_poll_us = now;
        uint32_t lim = __atomic_load_n(&z8_nf_ctrl()->c64_limit, __ATOMIC_ACQUIRE);
        if (lim > 9u) {
            int dirty = 0;
            const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS_VA;
            if (sel[0] != ctx->sc_last_sel[0] || sel[1] != ctx->sc_last_sel[1]) dirty = 1;
            for (uint32_t i = 0u; !dirty && i < SC_SLOTS; ++i) {
                uint32_t slot = i % 64u;
                if (slot < 9u || slot >= lim) continue;
                if (sc_crc32(0u, hw_slot_rec(i), SC_RECORD) != ctx->sc_base_crc[i]) dirty = 1;
            }
            if (dirty) {
                if (!ctx->c64_dirty_pending) {
                    ctx->c64_dirty_pending = 1u;
                    ctx->c64_dirty_since_us = now;
                } else if (now - ctx->c64_dirty_since_us >= UINT64_C(5000000)) {
                    c64_commit_dirty(ctx, active_drv_char(), 0);
                }
            }
        }
    }
}

/* ============================================================================
 * 7. GUI-Safe Snapshot & Instant EL1 Apply Helpers (0 Card I/O on GUI Thread!)
 * ============================================================================ */
void ext_cfg_snapshot(ExtSnapshot *out) {
    memset(out, 0, sizeof(*out));
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    out->safe_bypass    = z8_nf_is_safe_bypass() ? 1u : 0u;
    out->bypass_reason  = __atomic_load_n(&c->bypass_reason, __ATOMIC_ACQUIRE);
    out->active_drive   = __atomic_load_n(&c->active_drive, __ATOMIC_ACQUIRE);
    out->pref_drive     = __atomic_load_n(&c->preferred_drive, __ATOMIC_ACQUIRE);
    out->c64_limit      = __atomic_load_n(&c->c64_limit, __ATOMIC_ACQUIRE);
    out->c64_used_slots = __atomic_load_n(&c->c64_used_slots, __ATOMIC_ACQUIRE);
    out->c64_head_gen   = __atomic_load_n(&c->c64_head_gen, __ATOMIC_ACQUIRE);
    out->c64_commits    = __atomic_load_n(&c->c64_commits, __ATOMIC_ACQUIRE);
    out->c64_status     = __atomic_load_n(&c->c64_status, __ATOMIC_ACQUIRE);
    out->portrait_on    = __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_NF_PORTRAIT_GATE_VA,
                                          __ATOMIC_ACQUIRE) ? 1u : 0u;
    out->xm6_diag_state = __atomic_load_n(&c->xm6_diag_state, __ATOMIC_ACQUIRE);
    out->xm6_diag_mask  = __atomic_load_n(&c->xm6_diag_mask, __ATOMIC_ACQUIRE);
    out->cfg_saves_ok   = __atomic_load_n(&c->cfg_saves_ok, __ATOMIC_ACQUIRE);
    out->cfg_saves_err  = __atomic_load_n(&c->cfg_saves_err, __ATOMIC_ACQUIRE);
    out->init_dir_err   = __atomic_load_n(&c->init_dir_err, __ATOMIC_ACQUIRE);

    LivePhotoIpcState lp;
    uint32_t lsz = sizeof(lp);
    if (live_ipc_service_call(LP_OP_GET_STATE, NULL, 0u, &lp, &lsz) == 0) {
        out->live_req       = lp.requested;
        out->live_mute      = lp.mute;
        out->live_pb_key    = lp.pb_key;
        out->live_phase     = lp.ui_phase;
        out->live_storage   = lp.storage_target;
        out->live_tx        = lp.tx_count;
        out->live_tx_err    = lp.tx_err;
        out->live_encoded   = lp.encoded;
        out->live_pb_frames = lp.pb_frames;
    } else {
        out->live_pb_key = 9u;
    }

    uint32_t fsz = sizeof(out->fs_cfg);
    if (filmsim_runtime_service_call(Z8_FS_OP_GET, NULL, 0u, &out->fs_cfg, &fsz) != 0) {
        fs_cfg_default(&out->fs_cfg);
    }
    uint32_t ssz = sizeof(out->fs_status);
    (void)filmsim_runtime_service_call(Z8_FS_OP_STATUS, NULL, 0u, &out->fs_status, &ssz);

    uint32_t luts = sizeof(out->lut_state);
    (void)v71r7_lut_ipc_service_call(V71R7_LUT_OP_GET_STATE, NULL, 0u, &out->lut_state, &luts);

    const volatile Z8SqRuntimeState *sq = z8_sq_state();
    if (__atomic_load_n(&sq->magic, __ATOMIC_ACQUIRE) == EXT_SQ_CFG_MAGIC) {
        out->sq_master_on     = __atomic_load_n(&sq->master_on, __ATOMIC_ACQUIRE);
        out->sq_mode          = __atomic_load_n(&sq->mode, __ATOMIC_ACQUIRE);
        out->sq_mute_on       = __atomic_load_n(&sq->mute_on, __ATOMIC_ACQUIRE);
        out->sq_g1_slot_mask  = __atomic_load_n(&sq->g1_slot_mask, __ATOMIC_ACQUIRE) & 0x0FFFu;
        for (uint32_t b = 0u; b < 4u; ++b) {
            out->sq_g2_btn_mask[b] = __atomic_load_n(&sq->g2_btn_mask[b], __ATOMIC_ACQUIRE) & 0xFFFFu;
        }
        out->sq_active_bank   = __atomic_load_n(&sq->active_bank, __ATOMIC_ACQUIRE) & 3u;
        out->sq_f6_on         = __atomic_load_n(&sq->f6_on, __ATOMIC_ACQUIRE) ? 1u : 0u;
        out->sq_sessions      = __atomic_load_n(&sq->sessions, __ATOMIC_RELAXED);
        out->sq_vui_patched   = __atomic_load_n(&sq->vui_patched, __ATOMIC_RELAXED);
        out->sq_audio_muted   = __atomic_load_n(&sq->audio_muted, __ATOMIC_RELAXED);
        out->sq_isp_seen      = __atomic_load_n(&sq->isp_seen, __ATOMIC_RELAXED);
        out->sq_isp_kept      = __atomic_load_n(&sq->isp_kept, __ATOMIC_RELAXED);
        out->sq_isp_dropped   = __atomic_load_n(&sq->isp_dropped, __ATOMIC_RELAXED);
        out->sq_w5_padded     = __atomic_load_n(&sq->w5_padded, __ATOMIC_RELAXED);
        out->sq_hotkey_cycles = __atomic_load_n(&sq->hotkey_cycles, __ATOMIC_RELAXED);
        out->sq_dial_steps    = __atomic_load_n(&sq->dial_steps, __ATOMIC_RELAXED);
        out->sq_imenu_hits    = __atomic_load_n(&sq->imenu_hits, __ATOMIC_RELAXED);
        out->sq_last_cap_num  = __atomic_load_n(&sq->last_cap_num, __ATOMIC_RELAXED);
        out->sq_last_cap_den  = __atomic_load_n(&sq->last_cap_den, __ATOMIC_RELAXED);
        out->sq_last_out_num  = __atomic_load_n(&sq->last_out_num, __ATOMIC_RELAXED);
        out->sq_last_out_den  = __atomic_load_n(&sq->last_out_den, __ATOMIC_RELAXED);
    } else {
        out->sq_master_on = 1u;
        out->sq_mute_on   = 1u;
    }
}

void ext_cfg_apply_live(uint8_t req, uint8_t mute, uint8_t pb_key) {
    LivePhotoIpcSetCfg set = {
        .magic = LP_IPC_MAGIC,
        .requested = req ? 1u : 0u,
        .mute = mute ? 1u : 0u,
        .pb_key = (pb_key == 0u) ? 0u : 9u,
        .apply_mask = LP_SET_MASK_ALL,
        .storage_target = 0u,
        .pad_storage = { 0u, 0u, 0u },
        .reserved1 = 0u
    };
    uint32_t rsz = 0u;
    (void)live_ipc_service_call(LP_OP_SET_CFG, &set, sizeof(set), NULL, &rsz);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        ctx->lp_req = set.requested;
        ctx->lp_mute = set.mute;
        ctx->lp_pb_key = set.pb_key;
    }
    ext_cfg_request_action(Z8_NF_SAVE_LIVEPHOTO);
}

void ext_cfg_apply_live_storage(uint8_t storage_target) {
    uint8_t norm = (storage_target == 2u) ? 2u : 0u;
    LivePhotoIpcSetCfg set = {
        .magic = LP_IPC_MAGIC,
        .requested = 0u,
        .mute = 0u,
        .pb_key = 0u,
        .apply_mask = LP_SET_MASK_STORAGE,
        .storage_target = norm,
        .pad_storage = { 0u, 0u, 0u },
        .reserved1 = 0u
    };
    uint32_t rsz = 0u;
    (void)live_ipc_service_call(LP_OP_SET_CFG, &set, sizeof(set), NULL, &rsz);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) ctx->lp_storage = norm;
    ext_cfg_request_action(Z8_NF_SAVE_LIVEPHOTO);
}

void ext_cfg_apply_filmsim(const Z8FilmSimConfig *cfg) {
    if (!cfg) return;
    Z8FilmSimConfig norm = *cfg;
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    fs_cfg_finalize(&norm, ctx ? ctx->fs_seq : 0u);
    uint32_t rsz = 0u;
    (void)filmsim_runtime_service_call(Z8_FS_OP_SET, &norm, sizeof(norm), NULL, &rsz);
    if (ctx) ctx->fs_cfg = norm;
    ext_cfg_request_action(Z8_NF_SAVE_FILMSIM);
}

void ext_cfg_apply_lut(uint8_t master_on, uint8_t preview_on, uint8_t still_on, uint8_t live_on) {
    uint8_t smask = (uint8_t)((preview_on ? V71R7_LUT_STAGE_PREVIEW : 0u) |
                              (still_on   ? V71R7_LUT_STAGE_STILL   : 0u) |
                              (live_on    ? V71R7_LUT_STAGE_LIVE    : 0u));
    V71r7LutIpcSetCfg set = {
        .magic = V71R7_LUT_IPC_MAGIC,
        .version = V71R7_LUT_IPC_VERSION,
        .bytes = (uint16_t)sizeof(V71r7LutIpcSetCfg),
        .master_on = master_on ? 1u : 0u,
        .stage_mask = smask,
        .reserved = { 0u, 0u, 0u, 0u, 0u, 0u }
    };
    uint32_t rsz = 0u;
    (void)v71r7_lut_ipc_service_call(V71R7_LUT_OP_SET_CFG, &set, sizeof(set), NULL, &rsz);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        ctx->lut_cfg.master_on  = set.master_on;
        ctx->lut_cfg.preview_on = preview_on ? 1u : 0u;
        ctx->lut_cfg.still_on   = still_on   ? 1u : 0u;
        ctx->lut_cfg.live_on    = live_on    ? 1u : 0u;
    }
    ext_cfg_request_action(Z8_NF_SAVE_LUT);
}

void ext_cfg_clear_lut(void) {
    uint32_t rsz = 0u;
    (void)v71r7_lut_ipc_service_call(V71R7_LUT_OP_CLEAR_LUT, NULL, 0u, NULL, &rsz);
}

void ext_cfg_reset_lut_preview(void) {
    uint32_t rsz = 0u;
    (void)v71r7_lut_ipc_service_call(V71R7_LUT_OP_RESET_PREVIEW, NULL, 0u, NULL, &rsz);
}

void ext_cfg_apply_portrait(uint32_t on) {
    uint32_t v = on ? 1u : 0u;
    hw_set_portrait(v);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) ctx->pt_cfg.portrait_on = (uint8_t)v;
    ext_cfg_request_action(Z8_NF_SAVE_PORTRAIT);
}

void ext_cfg_apply_sq_master(uint32_t master_on) {
    uint32_t m = master_on ? 1u : 0u;
    z8_sq_runtime_set_master(m);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) ctx->sq_cfg.master_on = (uint8_t)m;
    ext_cfg_request_action(Z8_NF_SAVE_SQ);
}

void ext_cfg_apply_sq_mode_mute(uint32_t mode, uint32_t mute_on) {
    if (mode >= Z8_SQ_MODE_COUNT) mode = Z8_SQ_MODE_OFF;
    uint32_t m = mute_on ? 1u : 0u;
    z8_sq_runtime_set_mode_mute(mode, m);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        ctx->sq_cfg.mode    = (uint8_t)mode;
        ctx->sq_cfg.mute_on = (uint8_t)m;
    }
    ext_cfg_request_action(Z8_NF_SAVE_SQ);
}

void ext_cfg_apply_sq_reset_mode(void) {
    const volatile Z8SqRuntimeState *sq = z8_sq_state();
    uint32_t mute = (__atomic_load_n(&sq->magic, __ATOMIC_ACQUIRE) == EXT_SQ_CFG_MAGIC)
                        ? __atomic_load_n(&sq->mute_on, __ATOMIC_ACQUIRE) : 1u;
    ext_cfg_apply_sq_mode_mute(Z8_SQ_MODE_OFF, mute);
}

void ext_cfg_apply_sq_reset_all(void) {
    ExtSqCfg def;
    ext_sq_cfg_default(&def);
    z8_sq_runtime_apply_v2(&def);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        ctx->sq_cfg.mode         = def.mode;
        ctx->sq_cfg.mute_on      = def.mute_on;
        ctx->sq_cfg.master_on    = def.master_on;
        ctx->sq_cfg.g1_slot_mask = def.g1_slot_mask;
        for (uint32_t b = 0u; b < 4u; ++b) ctx->sq_cfg.g2_btn_mask[b] = def.g2_btn_mask[b];
    }
    ext_cfg_request_action(Z8_NF_SAVE_SQ);
}

void ext_cfg_apply_c64_limit(uint32_t limit) {
    if (limit != 9u && limit != 32u && limit != 64u) limit = 64u;
    hw_set_c64_limit(limit);
    ext_cfg_request_action(Z8_NF_ACT_C64_SYNC);
}

void ext_cfg_apply_pref_drive(uint32_t pref_drive) {
    if (pref_drive > SC_DRIVE_B) pref_drive = SC_DRIVE_AUTO;
    __atomic_store_n(&z8_nf_ctrl()->preferred_drive, pref_drive, __ATOMIC_RELEASE);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) ctx->sc_drv_cfg.drive_mode = (uint8_t)pref_drive;
    ext_cfg_request_action(Z8_NF_SAVE_SLTCARD);
}

void ext_cfg_request_action(uint32_t act_bit) {
    __atomic_fetch_or(&z8_nf_ctrl()->save_dirty_mask, act_bit, __ATOMIC_RELEASE);
}

#endif /* !V71R7_HOST_TEST */
