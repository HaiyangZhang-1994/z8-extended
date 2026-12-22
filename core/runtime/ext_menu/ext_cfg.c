/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 Pure-EL1 Config Persistence, Safe Bypass & C64 Sync.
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
 *        - PORT0.CFG / PORT1.CFG ('ZPT1', 32 B; 8.3 FAT32-safe, legacy PORTRAIT0/1.CFG read fallback)
 *   3. Pure-EL1 C64 Picture Control Store (SC*.REC via slotcard.c):
 *        - Loads extended C10..C64 slots into 0xA1166B080, sets SLOTS_LIMIT_WORD
 *          (0xA116D3400 = 32 or 64), invalidates cache (0x40B53400), publishes
 *          SLOTS_PROXY_WORDS, restores saved selector, and auto-commits dirty slots.
 *   4. Zero writable statics (.data/.bss == 0 in ROM). All state on kernel heap.
 */
#include "ext_menu.h"
#include "z8_diag_d1.h"
#ifndef V71R7_HOST_TEST
#include "z8_hil_ctrl.h"
#endif
#include <string.h>

#ifndef V71R7_HOST_TEST
#include "z8_voice_prompt.h"
#include "z8_enroll_hud_card.h"
#include "z8_pbface.h"
#include "z8_face_vault.h"
#include "z8_p0_ux_bridge.h"
#include "z8_faceprio_abi.h"
#include "z8_faceprio_worker.h"
#include "z8_ai_hub_abi.h"
#include "z8_subject_policy_abi.h"
#include "z8_subject_policy_v2_abi.h"
#include "z8_af_b1_abi.h"
#include "z8_face_geom_v2.h"
#include "z8_allinone_probe.h"
#include "af_follow.h"
_Static_assert(Z8_POL_V2_FEAT_ALL == 255u && Z8_B1_FEAT_ALL == 31u, "update AF packing");
#if defined(__aarch64__)
#define ENROLL_WIRE_SECTION __attribute__((section(".enroll_ux.wire"), noinline))
#else
#define ENROLL_WIRE_SECTION
#endif
#endif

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

void ext_lp_cfg_encode_v2(uint8_t out[EXT_LP_CFG_BYTES], uint64_t gen,
                          uint32_t req, uint32_t mute, uint32_t pb_key_cfg,
                          uint32_t storage_target, uint32_t format) {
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
    out[40u] = (uint8_t)(format < EXT_LP_FMT_COUNT ? format : EXT_LP_FMT_APPLE);
    wr_u32(out + 60u, ext_crc32_ieee(out, 60u));
}

void ext_lp_cfg_encode_ex(uint8_t out[EXT_LP_CFG_BYTES], uint64_t gen,
                          uint32_t req, uint32_t mute, uint32_t pb_key_cfg,
                          uint32_t storage_target) {
    ext_lp_cfg_encode_v2(out, gen, req, mute, pb_key_cfg, storage_target, EXT_LP_FMT_APPLE);
}

void ext_lp_cfg_encode(uint8_t out[EXT_LP_CFG_BYTES], uint64_t gen,
                       uint32_t req, uint32_t mute, uint32_t pb_key_cfg) {
    ext_lp_cfg_encode_ex(out, gen, req, mute, pb_key_cfg, 0u);
}

int ext_lp_cfg_decode_v2(const uint8_t *p, uint32_t bytes, uint64_t *gen,
                         uint32_t *req, uint32_t *mute, uint32_t *pb_key_cfg,
                         uint32_t *storage_target, uint32_t *format) {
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
    if (format) *format = (p[40u] < EXT_LP_FMT_COUNT) ? (uint32_t)p[40u] : EXT_LP_FMT_APPLE;
    return 1;
}

int ext_lp_cfg_decode_ex(const uint8_t *p, uint32_t bytes, uint64_t *gen,
                         uint32_t *req, uint32_t *mute, uint32_t *pb_key_cfg,
                         uint32_t *storage_target) {
    return ext_lp_cfg_decode_v2(p, bytes, gen, req, mute, pb_key_cfg, storage_target, NULL);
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
    if (c->raw_apply > Z8_RAW_APPLY_MAX) c->raw_apply = Z8_RAW_APPLY_OFF;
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
        c->raw_apply > Z8_RAW_APPLY_MAX ||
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
    c->raw_apply       = Z8_RAW_APPLY_OFF;
    c->live_link       = Z8_LIVE_LINK_OFF;
    c->apply_mode      = Z8_FS_APPLY_GLOBAL;
    c->xm6_mode        = Z8_XM6_MODE_AUTO;
    c->wysiwyg_preview = Z8_WYSIWYG_OFF;
    fs_cfg_finalize(c, 0u);
}

static int fs_cfg_is_dormant_global_auto(const Z8FilmSimConfig *c) {
    if (!c) return 0;
    int needs_grain = ((c->film_style == Z8_STYLE_NIKON_ZF ||
                        c->film_style == Z8_STYLE_FUJI_ZF) &&
                       c->zf_intensity > 0u);
    int needs_hdf = (c->hdf_level >= Z8_HDF_WEAK &&
                     c->hdf_level <= Z8_HDF_STRONG);
    return !needs_grain && !needs_hdf &&
           c->apply_mode == Z8_FS_APPLY_GLOBAL &&
           c->xm6_mode == Z8_XM6_MODE_AUTO;
}

static int fs_cfg_is_exact_default(const Z8FilmSimConfig *c) {
    if (!c || c->seq != 0u) return 0;
    Z8FilmSimConfig def;
    fs_cfg_default(&def);
    return memcmp(c, &def, sizeof(def)) == 0;
}

static void fs_cfg_resolve_snapshot(Z8FilmSimConfig *out,
                                    int get_rc,
                                    const Z8FilmSimConfig *rt_cfg,
                                    uint32_t rt_status_flags,
                                    const Z8FilmSimConfig *cached_cfg) {
    if (!out) return;
    int cached_ok = (cached_cfg && fs_cfg_valid(cached_cfg));
    if (get_rc != 0 || !rt_cfg || !fs_cfg_valid(rt_cfg)) {
        if (cached_ok) {
            *out = *cached_cfg;
        } else {
            fs_cfg_default(out);
        }
        return;
    }
    /* When filmsim_runtime_context is still NULL (0-byte cold-boot dormant invariant),
     * Z8_FS_OP_GET returns exact z8_filmsim_cfg_default (seq==0) and Z8_FS_OP_STATUS
     * reports Z8_FS_FLAG_DORMANT. Preserve the authoritative cached dormant config
     * (raw_apply, zf_size, zf_blur_mode, hdf_style, live_link, wysiwyg_preview, or
     * saved inactive grain intensity) from ExtCfgCtx so menu edits and FLMSIM0/1.CFG
     * loads are never clobbered before FilmSim wakes up. */
    if (cached_ok &&
        (rt_status_flags & Z8_FS_FLAG_DORMANT) != 0u &&
        fs_cfg_is_exact_default(rt_cfg) &&
        fs_cfg_is_dormant_global_auto(cached_cfg)) {
        *out = *cached_cfg;
        return;
    }
    if (out != rt_cfg) {
        *out = *rt_cfg;
    }
}

#ifdef V71R7_HOST_TEST
void ext_fs_cfg_finalize_host(Z8FilmSimConfig *c, uint32_t seq) { fs_cfg_finalize(c, seq); }
int  ext_fs_cfg_valid_host(const Z8FilmSimConfig *c)            { return fs_cfg_valid(c); }
void ext_fs_cfg_default_host(Z8FilmSimConfig *c)                { fs_cfg_default(c); }
void ext_fs_cfg_resolve_snapshot_host(Z8FilmSimConfig *out,
                                      int get_rc,
                                      const Z8FilmSimConfig *rt_cfg,
                                      uint32_t rt_status_flags,
                                      const Z8FilmSimConfig *cached_cfg) {
    fs_cfg_resolve_snapshot(out, get_rc, rt_cfg, rt_status_flags, cached_cfg);
}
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
#define ROM_RAW_OPEN    FN(0x401fe300, int32_t  (*)(const char *, uint32_t, uint32_t))
#define ROM_HEAP_ALLOC  FN(0x40d2c408, void *(*)(uint32_t, uint32_t))
#define ROM_HEAP_FREE   FN(0x40d2c448, void (*)(void *))
#define ROM_DLY_TSK     FN(0x40187b00, int32_t (*)(uint32_t))

#define SLOTS_RECORDS_VA   UINT64_C(0xa1166b080)
#define SLOTS_PROXY_VA     (Z8_NF_SLOTS_LIMIT_VA + 0x10u)
#define SLOTS_SELECTORS_VA UINT64_C(0xa02983cf8)
#define SLOTS_NATIVE_SEL   FN(0x403f96a8, uint32_t (*)(uint32_t))
#define SLOTS_DELETE_FN    FN(0x403f9e8c, uint32_t (*)(uint32_t))
#define SLOTS_PHOTO_SEL_FN FN(0x410a7bcc, uint32_t (*)(uint32_t))
#define SLOTS_MOVIE_SEL_FN FN(0x410a7d84, uint32_t (*)(uint32_t))
#define SLOTS_REPUBLISH_FN FN(0x410d951c, void (*)(void))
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
    uint8_t  lp_format; /* 0 = Apple, 1 = Android, 2 = Dual (uses existing padding) */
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

    /* Face Priority & Blue Focus Box cached config + dual-slot state */
    ExtFacePrioCfg fp_cfg;
    uint32_t fp_seq;
    uint8_t  fp_slot;

    /* AI AF Optimization cached config + dual-slot state */
    ExtAfOptCfg af_cfg;
    uint64_t af_request;
    uint32_t af_applied;
    uint32_t custom_profile, custom_body, custom_head;
    uint32_t af_seq;
    uint8_t  af_slot;

    /* C64 store (heap-allocated lazily ONLY when active & FENESTRA/ present!) */
    Sc      *sc;
    uint32_t sc_loaded;
    uint32_t sc_base_crc[SC_SLOTS];
    uint32_t sc_last_sel[2];
    uint32_t sc_legal[2];
    uint32_t sc_pending_sel[2];
    uint64_t sc_poll_after, sc_save_after;
    uint32_t sc_flush_ack;

    /* 64B-aligned DMA scratch buffers */
    uint8_t  dma_buf[128] __attribute__((aligned(64)));
    uint8_t  dir_buf[0x280] __attribute__((aligned(64)));
    void    *self_raw;

    /* Voice-guided enrollment engine (0 B static ROM; VOICE.BIN loaded lazily on CPU2) */
    Z8VoiceCtx voice_ctx;
    void      *voice_blob_raw;
    uint8_t   *voice_blob;
    uint32_t   voice_blob_bytes;
    uint32_t   voice_last_req_seq;
    uint8_t    voice_inited;
    uint8_t    voice_was_active;
    uint8_t    voice_pad[2];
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
    ctx->pt_cfg.portrait_on = 1u;
    ext_pt_cfg_finalize(&ctx->pt_cfg, 0u);
    ext_sq_cfg_default(&ctx->sq_cfg);
    ext_fp_cfg_default(&ctx->fp_cfg);
    ext_af_cfg_default(&ctx->af_cfg);
    __atomic_store_n(&ctx->magic, EXT_CFG_CTX_MAGIC, __ATOMIC_RELEASE);
    __atomic_store_n(&c->ext_cfg_ctx, (uintptr_t)ctx, __ATOMIC_RELEASE);
    return ctx;
}

static void make_fen_path(char out[64], char drv, const char *name) {
    out[0] = (drv == 'B') ? 'B' : 'A';
    out[1] = ':'; out[2] = '\\';
    out[3] = 'F'; out[4] = 'W'; out[5] = 'E'; out[6] = 'X'; out[7] = 'T';
    uint32_t at = 8u;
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

Z8_DIAG_SEC_EXT static int phys_file_exists_raw(const char *path) {
    int32_t fd = ROM_RAW_OPEN(path, 0u, 0x20u);
    if (fd >= 0 && (uint32_t)fd != 0x7fff0000u) {
        (void)ROM_CARD_CLOSE(fd);
        return 1;
    }
    return 0;
}

Z8_DIAG_SEC_EXT static int phys_has_core_models(char drv) {
    char p[32];
    p[0] = drv; p[1] = ':'; p[2] = '\\';
    const char *rels[4] = {
        "FWEXT\\FACENP.BIN", "FWEXT\\PCNNP744.BIN",
        "FENESTRA\\FACENP.BIN", "FENESTRA\\PCNNP744.BIN"
    };
    for (uint32_t i = 0u; i < 4u; ++i) {
        const char *s = rels[i];
        uint32_t k = 3u;
        while (*s && k < 31u) p[k++] = *s++;
        p[k] = '\0';
        if (phys_file_exists_raw(p)) return 1;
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

/* Chunked 4 KiB 64B-aligned DMA file writer (used for 17,024 B FACEGAL2.BIN). */
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
__attribute__((section(".face_vault.pair"),noinline))
#endif
static int write_chunked_file(const char *path, const uint8_t *src_64b_aligned, uint32_t bytes) {
    int32_t fd = ROM_CARD_OPEN(path, 0x301u, 0x20u);
    if (fd < 0 || (uint32_t)fd == 0x7fff0000u) return 0;
    uint32_t off = 0u;
    int ok = 1;
    while (off < bytes) {
        if (nf_quiesced()) { ok = 0; break; }
        uint32_t chunk = bytes - off;
        if (chunk > 4096u) chunk = 4096u;
        nf_dcache_clean(src_64b_aligned + off, chunk);
        uint32_t done = 0u;
        uint32_t wr = ROM_CARD_WRITE(fd, src_64b_aligned + off, chunk, &done, NULL);
        if (wr != 0u || done != chunk) { ok = 0; break; }
        off += chunk;
    }
    uint32_t cl = ROM_CARD_CLOSE(fd);
    return (ok && cl == 0u) ? 1 : 0;
}

/* Streaming byte-exact readback verification using a 4 KiB chunk buffer. */
#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
__attribute__((section(".face_vault.pair"),noinline))
#endif
static int verify_chunked_file(const char *path, const uint8_t *expected, uint32_t bytes,
                               uint8_t *vbuf_4k) {
    int32_t fd = ROM_CARD_OPEN(path, 0u, 0x20u);
    if (fd < 0 || (uint32_t)fd == 0x7fff0000u) return 0;
    uint32_t off = 0u;
    int ok = 1;
    while (off < bytes) {
        if (nf_quiesced()) { ok = 0; break; }
        uint32_t want = bytes - off;
        if (want > 4096u) want = 4096u;
        uint32_t got = 0u;
        uint32_t rc = ROM_CARD_READ(fd, vbuf_4k, want, &got);
        if (rc != 0u || got != want || memcmp(vbuf_4k, expected + off, want) != 0) {
            ok = 0;
            break;
        }
        off += want;
    }
    uint32_t cl = ROM_CARD_CLOSE(fd);
    return (ok && cl == 0u) ? 1 : 0;
}

/* CPU2 is the sole card writer. A complete, verified FACEPAIR.TXN
 * is replayable until both primary and backup copies read back clean. */
typedef struct {
    Z8FaceGalleryV2 gallery;
    Z8FaceVault vault;
    uint32_t seal[16];
} FacePair;
_Static_assert(sizeof(FacePair) == 17024u + 528448u + 64u, "FacePair layout");
static int pair_materialize(char drv, const FacePair *pair, uint8_t *scratch) {
    char path[64];
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *src = (i & 1u) ? (const uint8_t *)&pair->vault : (const uint8_t *)&pair->gallery;
        uint32_t len = (i & 1u) ? sizeof(pair->vault) : sizeof(pair->gallery);
        make_fen_path(path, drv, i == 0 ? "FACEGAL2.BIN" : i == 1 ? "FACETHM.BIN" :
                                 i == 2 ? "FACEGAL2.BAK" : "FACETHM.BAK");
        if (!write_chunked_file(path, src, len) || !verify_chunked_file(path, src, len, scratch))
            return 0;
    }
    return 1;
}

#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
__attribute__((section(".face_vault.pair"),noinline))
#endif
static int pair_transaction(char drv, volatile Z8AiUiState *ui, uint32_t gen) {
    char path[64];
    make_fen_path(path, drv, "FACEPAIR.TXN");
    if (!ui && !file_exists_raw(path)) return 1;
    void *raw = ROM_HEAP_ALLOC(sizeof(FacePair) + 64u + 4096u, 0u);
    if (!raw) return 0;
    FacePair *p = (FacePair *)(((uintptr_t)raw + 63u) & ~(uintptr_t)63u);
    uint8_t *scratch = (uint8_t *)(p + 1);
    uint32_t vgen = 0;
    int ok = 0;
    volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    if (!ui) {
        /* An interrupted short prepare cannot have reached either BIN. */
        int32_t fd = ROM_CARD_OPEN(path, 0u, 0x20u);
        if (fd < 0 || (uint32_t)fd == 0x7fff0000u) goto done;
        uint32_t off = 0;
        int good = 1;
        while (off < sizeof(*p)) {
            uint32_t n = sizeof(*p) - off, got = 0;
            if (n > 4096u) n = 4096u;
            if (nf_quiesced() || ROM_CARD_READ(fd, (uint8_t *)p + off, n, &got) || got > n) {
                good = 0;
                break;
            }
            if (!got) break;
            off += got;
        }
        if (ROM_CARD_CLOSE(fd) || !good) goto done;
        if (off != sizeof(*p)) {
            ok = ROM_CARD_REMOVE(path) == 0u;
            goto done;
        }
        if (p->seal[0] != UINT32_C(0x3150465a) ||
            p->seal[1] != ext_crc32_ieee((const uint8_t *)p, sizeof(*p) - sizeof(p->seal)) ||
            !z8_face_gallery_v2_verify_crc(&p->gallery) || !z8_face_vault_verify_crc(&p->vault))
            goto done;
    } else {
        const Z8FaceVault *v = z8_face_vault_get(0);
        if (!v || vc->magic != Z8_FACE_VAULT_CTRL_MAGIC || !vc->vault_loaded) goto done;
        vgen = __atomic_load_n(&vc->vault_dirty_gen, __ATOMIC_ACQUIRE);
        if (!z8_faceprio_copy_gallery_v2(&p->gallery)) goto done;
        memcpy(&p->vault, v, sizeof(p->vault));
        if (!z8_face_gallery_v2_verify_crc(&p->gallery) || !z8_face_vault_verify_crc(&p->vault) ||
            vgen != __atomic_load_n(&vc->vault_dirty_gen, __ATOMIC_ACQUIRE) ||
            gen != __atomic_load_n(&ui->fp_gallery_dirty_gen, __ATOMIC_ACQUIRE)) goto done;
        memset(p->seal, 0, sizeof(p->seal));
        p->seal[0] = UINT32_C(0x3150465a);
        p->seal[1] = ext_crc32_ieee((const uint8_t *)p, sizeof(*p) - sizeof(p->seal));
        if (!write_chunked_file(path, (const uint8_t *)p, sizeof(*p)) ||
            !verify_chunked_file(path, (const uint8_t *)p, sizeof(*p), scratch)) goto done;
    }
    if (!pair_materialize(drv, p, scratch) || ROM_CARD_REMOVE(path) != 0u) goto done;
    if (ui) {
        if (gen != __atomic_load_n(&ui->fp_gallery_dirty_gen, __ATOMIC_ACQUIRE) ||
            vgen != __atomic_load_n(&vc->vault_dirty_gen, __ATOMIC_ACQUIRE)) goto done;
        __atomic_store_n(&vc->vault_saved_gen, vgen, __ATOMIC_RELEASE);
        vc->vault_saves_ok++;
    }
    ok = 1;
done:
    ROM_HEAP_FREE(raw);
    return ok;
}
static int pair_recover(char drv) {
    return pair_transaction(drv, NULL, 0u);
}

static char active_drv_char(void) {
    uint32_t d = __atomic_load_n(&z8_nf_ctrl()->active_drive, __ATOMIC_ACQUIRE);
    return (d == 2u) ? 'B' : 'A';
}

/* ============================================================================
 * 2b. Voice-Guided Enrollment Engine Integration (.enroll_ux.wire bank!)
 * ============================================================================ */
ENROLL_WIRE_SECTION static void ext_cfg_lp_suspend_cb(void *user, int suspend) {
    ExtCfgCtx *ctx = (ExtCfgCtx *)user;
    if (!ctx || ctx->lp_req == 0u) return;
    LivePhotoIpcSetCfg set = {
        .magic = LP_IPC_MAGIC,
        .requested = suspend ? 0u : 1u,
        .mute = 0u,
        .pb_key = 0u,
        .apply_mask = LP_SET_MASK_REQUESTED,
        .storage_target = 0u,
        .pad_storage = { 0u, 0u, 0u },
        .reserved1 = 0u
    };
    uint32_t rsz = 0u;
    (void)live_ipc_service_call(LP_OP_SET_CFG, &set, sizeof(set), NULL, &rsz);
}

ENROLL_WIRE_SECTION static int ext_cfg_lp_active_cb(void *user) {
    ExtCfgCtx *ctx = (ExtCfgCtx *)user;
    if (ctx && ctx->lp_req != 0u) return 1;
    return (*(const volatile uint32_t *)(uintptr_t)Z8_PB_AUDIO_DRIVER_VA == 5u) ? 1 : 0;
}

ENROLL_WIRE_SECTION static void ext_cfg_voice_shutdown(ExtCfgCtx *ctx) {
    if (!ctx) return;
    if (ctx->voice_inited) {
        z8_voice_shutdown(&ctx->voice_ctx);
        ctx->voice_was_active = 0u;
    }
    if (ctx->voice_blob_raw) {
        ROM_HEAP_FREE(ctx->voice_blob_raw);
        ctx->voice_blob_raw   = NULL;
        ctx->voice_blob       = NULL;
        ctx->voice_blob_bytes = 0u;
    }
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC) {
        __atomic_store_n(&sh->voice_pack_ready, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&sh->voice_clip_count, 0u, __ATOMIC_RELEASE);
    }
}

ENROLL_WIRE_SECTION static void ext_cfg_voice_load_pack(ExtCfgCtx *ctx, char drv) {
    if (!ctx) return;
    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    if (!ctx->voice_inited) {
        Z8VoiceHostOps ops;
        z8_voice_get_native_ops(&ops);
        ops.user                = ctx;
        ops.livephoto_suspend   = ext_cfg_lp_suspend_cb;
        ops.livephoto_is_active = ext_cfg_lp_active_cb;
        z8_voice_init(&ctx->voice_ctx, &ops);
        ctx->voice_inited = 1u;
    }
    uint32_t vmode = ctx->fp_cfg.reserved[0];
    if (vmode >= Z8_VOICE_MODE_COUNT) vmode = Z8_VOICE_MODE_VOICE;
    __atomic_store_n(&sh->voice_mode, vmode, __ATOMIC_RELEASE);
    z8_voice_set_mode(&ctx->voice_ctx, vmode);

    z8_voice_detach_pack(&ctx->voice_ctx);
    if (ctx->voice_blob_raw) {
        ROM_HEAP_FREE(ctx->voice_blob_raw);
        ctx->voice_blob_raw   = NULL;
        ctx->voice_blob       = NULL;
        ctx->voice_blob_bytes = 0u;
    }
    __atomic_store_n(&sh->voice_pack_ready, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&sh->voice_clip_count, 0u, __ATOMIC_RELEASE);

    char vp[64];
    make_fen_path(vp, drv, "VOICE.BIN");
    int32_t fd = ROM_CARD_OPEN(vp, 0u, 0x20u);
    if (fd < 0 || (uint32_t)fd == 0x7fff0000u) return;

    Z8VoiceBinHeader hdr;
    uint32_t got = 0u;
    uint32_t rc = ROM_CARD_READ(fd, &hdr, sizeof(hdr), &got);
    if (rc != 0u || got != sizeof(hdr) ||
        hdr.magic != Z8_VOICE_BIN_MAGIC || hdr.version != Z8_VOICE_BIN_VERSION ||
        hdr.total_bytes < sizeof(hdr) || hdr.total_bytes > 524288u) {
        (void)ROM_CARD_CLOSE(fd);
        return;
    }

    void *raw = ROM_HEAP_ALLOC(hdr.total_bytes + 64u, 0u);
    if (!raw) {
        (void)ROM_CARD_CLOSE(fd);
        return;
    }
    uint8_t *buf = (uint8_t *)(((uintptr_t)raw + 63u) & ~(uintptr_t)63u);
    memcpy(buf, &hdr, sizeof(hdr));
    uint32_t off = (uint32_t)sizeof(hdr);
    int read_ok = 1;
    while (off < hdr.total_bytes) {
        if (nf_quiesced()) { read_ok = 0; break; }
        uint32_t want = hdr.total_bytes - off;
        if (want > 4096u) want = 4096u;
        uint32_t chunk = 0u;
        if (ROM_CARD_READ(fd, buf + off, want, &chunk) != 0u || chunk == 0u) {
            read_ok = 0;
            break;
        }
        off += chunk;
    }
    (void)ROM_CARD_CLOSE(fd);

    if (read_ok && off == hdr.total_bytes &&
        z8_voice_attach_pack(&ctx->voice_ctx, buf, hdr.total_bytes)) {
        ctx->voice_blob_raw   = raw;
        ctx->voice_blob       = buf;
        ctx->voice_blob_bytes = hdr.total_bytes;
        __atomic_store_n(&sh->voice_clip_count, ctx->voice_ctx.pack_clip_count, __ATOMIC_RELEASE);
        __atomic_store_n(&sh->voice_pack_ready, 1u, __ATOMIC_RELEASE);
    } else {
        ROM_HEAP_FREE(raw);
    }
}

ENROLL_WIRE_SECTION static void ext_cfg_voice_poll_step(ExtCfgCtx *ctx) {
    if (!ctx || !ctx->voice_inited) return;
    volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
    if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) != Z8_ENROLL_SHARED_MAGIC) {
        z8_voice_tick(&ctx->voice_ctx);
        return;
    }

    uint32_t vmode = __atomic_load_n(&sh->voice_mode, __ATOMIC_ACQUIRE);
    if (vmode < Z8_VOICE_MODE_COUNT && ctx->voice_ctx.mode != vmode) {
        z8_voice_set_mode(&ctx->voice_ctx, vmode);
    }

    uint32_t act = __atomic_load_n(&sh->enroll_audio_active, __ATOMIC_ACQUIRE) ? 1u : 0u;
    if (act && !ctx->voice_was_active) {
        ctx->voice_was_active = 1u;
        z8_voice_on_enroll_enter(&ctx->voice_ctx);
    } else if (!act && ctx->voice_was_active) {
        ctx->voice_was_active = 0u;
        z8_voice_on_enroll_exit(&ctx->voice_ctx);
    }

    uint32_t req_seq = __atomic_load_n(&sh->voice_req_seq, __ATOMIC_ACQUIRE);
    if (req_seq != ctx->voice_last_req_seq) {
        uint32_t clip = __atomic_load_n(&sh->voice_req_clip, __ATOMIC_ACQUIRE);
        ctx->voice_last_req_seq = req_seq;
        __atomic_store_n(&sh->voice_ack_seq, req_seq, __ATOMIC_RELEASE);
        if (clip == Z8_VOICE_CLIP_NONE) {
            z8_voice_stop(&ctx->voice_ctx);
        } else {
            (void)z8_voice_play_clip(&ctx->voice_ctx, clip);
        }
    }

    z8_voice_tick(&ctx->voice_ctx);
    __atomic_store_n(&sh->voice_plays_mirror, ctx->voice_ctx.voice_plays, __ATOMIC_RELAXED);
}

ENROLL_WIRE_SECTION static int ext_cfg_vault_load(char drv) {
    Z8FaceVault *v = z8_face_vault_get(1);
    if (!v) return 0;
    int present=0;
    static const char *const k_vnames[2] = { "FACETHM.BIN", "FACETHM.BAK" };
    int loaded = 0;
    for (uint32_t k = 0u; k < 2u && !loaded; ++k) {
        char vp[64];
        make_fen_path(vp, drv, k_vnames[k]);
        int32_t fd = ROM_CARD_OPEN(vp, 0u, 0x20u);
        if (fd < 0 || (uint32_t)fd == 0x7fff0000u) continue;
        present=1;
        uint8_t *dst = (uint8_t *)v;
        uint32_t total = (uint32_t)sizeof(Z8FaceVault);
        uint32_t off = 0u;
        int ok = 1;
        while (off < total) {
            if (nf_quiesced()) { ok = 0; break; }
            uint32_t want = total - off;
            if (want > 4096u) want = 4096u;
            uint32_t got = 0u;
            if (ROM_CARD_READ(fd, dst + off, want, &got) != 0u || got == 0u) {
                ok = 0;
                break;
            }
            off += got;
        }
        (void)ROM_CARD_CLOSE(fd);
        if (ok && off == total && z8_face_vault_verify_crc(v)) {
            loaded = 1;
        }
    }
    if (!loaded) {
        z8_face_vault_init(v);
    }
    volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    if (vc->magic == Z8_FACE_VAULT_CTRL_MAGIC) {
        __atomic_store_n(&vc->vault_loaded, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&vc->insp_dirty_seq, vc->insp_dirty_seq + 1u, __ATOMIC_RELEASE);
    }
    return loaded || !present;
}

/* Privacy: no automatically exported cleartext BMPs by default. */
#if defined(Z8_ENABLE_FACE_BMP_EXPORT) && Z8_ENABLE_FACE_BMP_EXPORT
ENROLL_WIRE_SECTION static void ext_cfg_export_bmp(char drv) {
    volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    uint64_t bmask = vc->bmp_dirty_mask;
    Z8FaceVault *v = z8_face_vault_get(0);
    if (!v) return;
    /* 2. Lossless 24-bit PC-viewable BMP export/cleanup under FENESTRA\FACES\ */
    if (bmask != 0ULL) {
        vc->bmp_dirty_mask &= ~bmask;
        char fdir[64];
        make_fen_path(fdir, drv, "FACES");
        if (!dir_exists_raw(fdir)) {
            (void)ROM_CARD_MKDIR(fdir);
        }
        void *braw = ROM_HEAP_ALLOC(Z8_FACE_BMP24_BYTES + 64u, 0u);
        if (braw) {
            uint8_t *bmp = (uint8_t *)(((uintptr_t)braw + 63u) & ~(uintptr_t)63u);
            for (uint32_t idx = 0u; idx < 64u; ++idx) {
                if ((bmask & (UINT64_C(1) << idx)) == 0ULL) continue;
                if (nf_quiesced()) break;
                uint32_t ps = idx >> 3u;
                uint32_t ss = idx & 7u;
                char rel[32], full[64];
                z8_face_vault_bmp_relpath(ps, ss, rel);
                make_fen_path(full, drv, rel);
                if (v->entries[ps][ss].meta.valid) {
                    uint32_t nb = z8_face_vault_encode_bmp24(v->entries[ps][ss].rgb565, bmp);
                    if (nb == Z8_FACE_BMP24_BYTES && write_chunked_file(full, bmp, nb)) {
                        vc->bmp_exports_ok++;
                    }
                } else {
                    (void)ROM_CARD_REMOVE(full);
                }
            }
            ROM_HEAP_FREE(braw);
        }
    }
}

#endif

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

static void hw_set_c64_hide_c20(uint32_t on, int republish) {
    uint32_t v = on ? 1u : 0u;
    __atomic_store_n((volatile uint32_t *)(uintptr_t)Z8_NF_SLOTS_HIDE_C20_VA, v, __ATOMIC_RELEASE);
    __asm__ volatile("dmb ish" ::: "memory");
    if (v && republish) {
        const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS_VA;
        uint32_t p = sel[0], m = sel[1];
        if (p >= 11u && p <= 30u) (void)SLOTS_PHOTO_SEL_FN(1u);
        if (m >= 61u && m <= 80u) (void)SLOTS_MOVIE_SEL_FN(51u);
    }
    if (republish) {
        SLOTS_REPUBLISH_FN();
        SLOTS_INVAL_FN();
    }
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

static int save_sc_sel_cfg(ExtCfgCtx *ctx, char drv) {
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
        return 1;
    }
    __atomic_fetch_add(&z8_nf_ctrl()->cfg_saves_err, 1u, __ATOMIC_RELAXED);
    return 0;
}

/* Only restore over the stock value that was left for this selection. */
static int c64_restore_ok(uint32_t current, uint32_t proxy, uint32_t want, uint32_t base) {
    return current == proxy && proxy < 0x1000u && want >= base + 9u && want < base + 64u;
}

static void c64_save_choice(ExtCfgCtx *ctx, char drv, uint32_t photo, uint32_t movie) {
    ctx->sc_sel_cfg.still_sel = photo;
    ctx->sc_sel_cfg.video_sel = movie;
    ctx->sc_sel_cfg.still_proxy = ctx->sc_legal[0];
    ctx->sc_sel_cfg.video_proxy = ctx->sc_legal[1];
    if (save_sc_sel_cfg(ctx, drv)) {
        ctx->sc_last_sel[0] = photo;
        ctx->sc_last_sel[1] = movie;
    }
}

/* CPU2 only. Immediate synchronous flush requested by ev=7 before quiesce/proxy swap. */
static void c64_flush_choice_now(ExtCfgCtx *ctx, char drv) {
    if (!ctx->sc_loaded || z8_nf_is_safe_bypass()) return;
    if (__atomic_load_n(&z8_nf_ctrl()->c64_limit, __ATOMIC_ACQUIRE) <= 9u) return;
    const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS_VA;
    uint32_t p = sel[0], v = sel[1];
    if (p < 0x1000u) ctx->sc_legal[0] = p;
    if (v < 0x1000u) ctx->sc_legal[1] = v;
    hw_set_proxy(ctx->sc_legal[0], ctx->sc_legal[1]);
    ctx->sc_pending_sel[0] = p;
    ctx->sc_pending_sel[1] = v;
    if (p != ctx->sc_last_sel[0] || v != ctx->sc_last_sel[1]) {
        c64_save_choice(ctx, drv, p, v);
    }
}

/* CPU2 only. Debounce two words separately from the large record CRC scan. */
static void c64_watch_choice(ExtCfgCtx *ctx, char drv, uint64_t now) {
    if (!ctx->sc_loaded || now < ctx->sc_poll_after) return;
    ctx->sc_poll_after = now + UINT64_C(100000);
    const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS_VA;
    uint32_t p = sel[0], v = sel[1];
    if (p != ctx->sc_pending_sel[0] || v != ctx->sc_pending_sel[1]) {
        ctx->sc_pending_sel[0] = p;
        ctx->sc_pending_sel[1] = v;
        ctx->sc_save_after = now + UINT64_C(250000);
        return;
    }
    if (now < ctx->sc_save_after || (p == ctx->sc_last_sel[0] && v == ctx->sc_last_sel[1])) return;
    if (nf_quiesced() || p != sel[0] || v != sel[1]) return;
    if (p < 0x1000u) ctx->sc_legal[0] = p;
    if (v < 0x1000u) ctx->sc_legal[1] = v;
    hw_set_proxy(ctx->sc_legal[0], ctx->sc_legal[1]);
    ctx->sc_save_after = now + UINT64_C(2500000);
    c64_save_choice(ctx, drv, p, v);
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
    /* A selector journal predating the current slot generation is stale. */
    int sel_matches_store = has_sel && best_sel.store_id == ctx->sc->store_id &&
                            best_sel.base_gen == ctx->sc->head;
    uint32_t px0 = sel_matches_store ? best_sel.still_proxy : ctx->sc->proxy[0];
    uint32_t px1 = sel_matches_store ? best_sel.video_proxy : ctx->sc->proxy[1];
    uint32_t want0 = sel_matches_store ? best_sel.still_sel : ctx->sc->selection[0];
    uint32_t want1 = sel_matches_store ? best_sel.video_sel : ctx->sc->selection[1];
    if (c64_restore_ok(cur_photo, px0, want0, 0x1000u)) (void)hw_apply_selector(0u, want0);
    if (c64_restore_ok(cur_movie, px1, want1, 0x2000u)) (void)hw_apply_selector(1u, want1);
    hw_set_c64_hide_c20((ctx->sc->flags & SC_FLAG_HIDE_C20) ? 1u : 0u, 1);
    hw_set_proxy(ctx->sc_legal[0], ctx->sc_legal[1]);
    ctx->sc_poll_after = ctx->sc_save_after = 0u;
    ctx->sc_pending_sel[0] = ctx->sc_last_sel[0] = sel[0];
    ctx->sc_pending_sel[1] = ctx->sc_last_sel[1] = sel[1];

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
        if (slot < 9u) continue;
        const uint8_t *rec = hw_slot_rec(i);
        uint32_t crc = sc_crc32(0u, rec, SC_RECORD);
        if (slot < lim && rd_u32(rec) == 1u) ++used;
        if (crc != ctx->sc_base_crc[i]) {
            if (slot < lim && hw_slot_rec_valid(i, rec)) {
                sc_put_record(ctx->sc, i, rec);
                ctx->sc_base_crc[i] = crc;
                ++dirty_cnt;
            } else if (rd_u32(rec) == 0u && (ctx->sc->used[i] || ctx->sc->table[i] != 0u)) {
                sc_delete_record(ctx->sc, i);
                ctx->sc_base_crc[i] = crc;
                ++dirty_cnt;
            }
        }
    }

    uint32_t hide_c20 = __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_NF_SLOTS_HIDE_C20_VA,
                                        __ATOMIC_ACQUIRE) ? SC_FLAG_HIDE_C20 : 0u;
    int flags_changed = ((ctx->sc->flags & SC_FLAG_HIDE_C20) != hide_c20);

    const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS_VA;
    uint32_t s0 = sel[0], s1 = sel[1];
    int sel_changed = (s0 != ctx->sc_last_sel[0] || s1 != ctx->sc_last_sel[1]);
    if (s0 < 0x1000u) ctx->sc_legal[0] = s0;
    if (s1 < 0x1000u) ctx->sc_legal[1] = s1;
    hw_set_proxy(ctx->sc_legal[0], ctx->sc_legal[1]);

    if (dirty_cnt > 0u || force_limit_commit || flags_changed) {
        ctx->sc->next_selection[0] = s0;
        ctx->sc->next_selection[1] = s1;
        ctx->sc->next_proxy[0] = ctx->sc_legal[0];
        ctx->sc->next_proxy[1] = ctx->sc_legal[1];
        ctx->sc->next_limit = lim;
        ctx->sc->next_flags = hide_c20;
        sc_begin_commit(ctx->sc);
        run_sc_machine(ctx, drv);
        if (ctx->sc->status == SC_OK) {
            __atomic_fetch_add(&c->c64_commits, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&c->c64_head_gen, ctx->sc->head, __ATOMIC_RELEASE);
            __atomic_store_n(&c->c64_status, Z8_NF_C64_READY, __ATOMIC_RELEASE);
        }
    }

    if (sel_changed || dirty_cnt > 0u || force_limit_commit || flags_changed) {
        c64_save_choice(ctx, drv, s0, s1);
    }
    __atomic_store_n(&c->c64_used_slots, used, __ATOMIC_RELEASE);
    ctx->c64_dirty_pending = 0u;
}

/* ============================================================================
 * 5. Dual-Slot Config Load & Save Helpers
 * ============================================================================ */
static uint32_t af_mode(void) {
    uint32_t video = *(const volatile uint32_t *)(uintptr_t)Z8_DRAM_PHOTO_VIDEO_SW_VA;
    uintptr_t address = video ? Z8_DRAM_VIDEO_SUBJ_DETECT_VA : Z8_DRAM_PHOTO_SUBJ_DETECT_VA;
    return *(const volatile uint32_t *)address & 15u;
}

/* Worker only. Preserve the card profile and both crop settings before a
 * linked scene can replace them. A mode transition never reloads the card. */
static void ext_cfg_publish_c2_word(uint32_t c2_mode, uint32_t bird_mode,
                                    int bump_epoch, int req_bird_reload) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    if (c2_mode >= Z8_AF_C2_COUNT) c2_mode = Z8_AF_C2_OFF;
    if (bird_mode >= Z8_AF_BIRD_MDL_COUNT) bird_mode = Z8_AF_BIRD_MDL_BALANCED;
    uint32_t old = __atomic_load_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
    uint32_t ep = z8_nf_c2_word_epoch(old);
    if (bump_epoch) {
        ep = (ep + 1u) & 0xFFu;
        if (ep == 0u) ep = 1u;
    }
    uint32_t keep = old & (Z8_NF_C2_BIT_REQ_OVRD | Z8_NF_C2_BIT_BIRD_RELOAD);
    if (!req_bird_reload) {
        keep |= old & (Z8_NF_C2_BIT_RADAR_FB | Z8_NF_C2_BIT_RADAR_LIVE);
    } else {
        keep |= Z8_NF_C2_BIT_BIRD_RELOAD;
    }
    uint32_t nw = (c2_mode & Z8_NF_C2_MODE_MASK) |
                  ((bird_mode << Z8_NF_C2_BIRD_MDL_SHIFT) & Z8_NF_C2_BIRD_MDL_MASK) |
                  keep |
                  ((ep << Z8_NF_C2_EPOCH_SHIFT) & Z8_NF_C2_EPOCH_MASK);
    __atomic_store_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], nw, __ATOMIC_RELEASE);
}

static void af_load_card(ExtCfgCtx *ctx, char drv) {
    z8_ai_ui_state()->af_cfg_override_active = 0;
    z8_allinone_cfg_load(drv, read_small_file);
    volatile Z8AfB1State *b = (volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
    ctx->custom_profile = ((volatile z8_subject_policy_state_t *)(uintptr_t)Z8_SUBJ_POLICY_STATE_VA)->profile;
    ctx->custom_body = b->body_shrink_pct;
    ctx->custom_head = b->head_shrink_pct;
    ctx->af_applied = 0;
}

static void af_update(ExtCfgCtx *ctx) {
    uint64_t req = __atomic_load_n(&ctx->af_request, __ATOMIC_ACQUIRE);
    if (!req || (req == ctx->af_applied && !(req & AF_LINK))) return;
    uint32_t mode = af_mode();
    if ((req >> 32) && ((req >> 52) & 15u) != mode) {
        if (!__atomic_compare_exchange_n(&ctx->af_request, &req, (uint32_t)req, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
        req = (uint32_t)req;
    }
    uint32_t v = af_resolve(req, mode);
    if (v == ctx->af_applied) return;
    if (af_scene(v) == Z8_AF_PRESET_CUSTOM && z8_ai_ui_state()->af_cfg_override_active) {
        volatile Z8AfB1State *b = (volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
        b->body_shrink_pct = ctx->custom_body;
        b->head_shrink_pct = ctx->custom_head;
        ((volatile z8_subject_policy_state_t *)(uintptr_t)Z8_SUBJ_POLICY_STATE_VA)->profile = ctx->custom_profile;
    }
    z8_allinone_apply_af_ui(v & 1u, af_scene(v), af_pol(v), af_b1(v), af_wave(v));
    ctx->af_applied = v;
}

static void load_all_configs(ExtCfgCtx *ctx, char drv) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    uint32_t loaded_bits = 0u;
    z8_ai_ui_ensure_init();

    /* 1. Live Photo: live-z8.0 / live-z8.1 */
    {
        uint64_t best_gen = 0u;
        uint32_t b_req = 0u, b_mute = 0u, b_pbk = 2u, b_st = 0u, b_slot = 0u, b_fmt = 0u;
        int found = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char p[64];
            uint8_t buf[EXT_LP_CFG_BYTES];
            uint32_t got = 0u;
            uint64_t g = 0u;
            uint32_t r = 0u, m = 0u, k = 0u, st = 0u, fm = 0u;
            make_fen_path(p, drv, s ? "live-z8.1" : "live-z8.0");
            if (read_small_file(p, buf, sizeof(buf), &got) &&
                ext_lp_cfg_decode_v2(buf, got, &g, &r, &m, &k, &st, &fm) &&
                (!found || g > best_gen)) {
                best_gen = g; b_req = r; b_mute = m; b_pbk = k; b_st = st; b_slot = s; b_fmt = fm;
                found = 1;
            }
        }
        ctx->lp_gen = best_gen;
        ctx->lp_slot = (uint8_t)b_slot;
        ctx->lp_req = (uint8_t)b_req;
        ctx->lp_mute = (uint8_t)b_mute;
        ctx->lp_pb_key = (b_pbk == 1u) ? 0u : 9u;
        ctx->lp_storage = (uint8_t)(b_st == 2u ? 2u : 0u);
        __atomic_store_n(&ctx->lp_format, (uint8_t)(b_fmt < EXT_LP_FMT_COUNT ? b_fmt : 0u), __ATOMIC_RELEASE);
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

    /* 4. Portrait Video: PORT0.CFG / PORT1.CFG (8.3 FAT32-safe, legacy PORTRAIT0/1.CFG read fallback) */
    {
        static const char *const k_pt_names[4] = {
            "PORT0.CFG", "PORT1.CFG", "PORTRAIT0.CFG", "PORTRAIT1.CFG"
        };
        ExtPortraitCfg best;
        memset(&best, 0, sizeof(best));
        best.portrait_on = 1u;
        ext_pt_cfg_finalize(&best, 0u);
        uint32_t best_seq = 0u, best_slot = 0u;
        int found = 0;
        for (uint32_t i = 0u; i < 4u; ++i) {
            char p[64];
            ExtPortraitCfg tmp;
            uint32_t got = 0u;
            make_fen_path(p, drv, k_pt_names[i]);
            if (read_small_file(p, &tmp, sizeof(tmp), &got) && got == sizeof(tmp) &&
                ext_pt_cfg_valid(&tmp) && (!found || tmp.seq > best_seq)) {
                best = tmp; best_seq = tmp.seq; best_slot = i & 1u; found = 1;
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

    /* 4c. Face Priority, Blue Focus Box & Gallery: FACEPRIO.CFG (legacy) + FACECFG0/1.CFG */
    {
        int pair_ok = pair_recover(drv);
        uint32_t leg_mode = pair_ok ? z8_faceprio_cfg_load(drv, read_small_file) : Z8_FP_MODE_OFF;
        ExtFacePrioCfg best;
        ext_fp_cfg_default(&best);
        uint32_t best_seq = 0u, best_slot = 0u;
        int found = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char p[64];
            ExtFacePrioCfg tmp;
            uint32_t got = 0u;
            make_fen_path(p, drv, s ? "FACECFG1.CFG" : "FACECFG0.CFG");
            if (read_small_file(p, &tmp, sizeof(tmp), &got) && got == sizeof(tmp) &&
                ext_fp_cfg_valid(&tmp) && (!found || tmp.seq > best_seq)) {
                best = tmp; best_seq = tmp.seq; best_slot = s; found = 1;
            }
        }
        if (!found && leg_mode != Z8_FP_MODE_OFF && leg_mode <= Z8_FP_MODE_REID) {
            best.mode = (uint8_t)leg_mode;
            ext_fp_cfg_finalize(&best, 0u);
        }
        ctx->fp_cfg  = best;
        ctx->fp_seq  = best_seq;
        ctx->fp_slot = (uint8_t)best_slot;
        if (found) loaded_bits |= Z8_NF_SAVE_FACEPRIO;

        volatile Z8AiUiState *ui = z8_ai_ui_state();
        __atomic_store_n(&ui->fp_blue_box_on, best.blue_box_on, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->fp_sensitivity, best.sensitivity, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->fp_multi_vip_policy, best.multi_vip_policy, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->fp_hotkey_btn, best.hotkey_btn, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON],
                         (best.reserved[1] == 2u) ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&ui->enroll_trigger_mode,
                         (best.reserved[2] < Z8_ENROLL_TRIG_COUNT) ? best.reserved[2] : Z8_ENROLL_TRIG_MANUAL,
                         __ATOMIC_RELEASE);

        /* Native Photo f2 Custom Controls bindings: reserved[4..11] (4x u16 LE) -> Z8FpF2State */
        z8_fp_f2_ensure_init();
        volatile Z8FpF2State *f2st = z8_fp_f2_state();
        for (uint32_t b = 0u; b < 4u; ++b) {
            uint32_t m = (uint32_t)best.reserved[4u + 2u * b] |
                         ((uint32_t)best.reserved[5u + 2u * b] << 8u);
            __atomic_store_n(&f2st->f2_btn_mask[b], m & Z8_FP_F2_BTN_VALID_MASK, __ATOMIC_RELEASE);
        }

        volatile z8_faceprio_state_t *fp = (volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
        if (fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
            /* Post-4/4 Bug #2a fix: ALWAYS sync sensitivity thresholds & hysteresis on boot
             * even on a fresh card where FACECFG0/1.CFG does not yet exist! */
            int32_t th = 15073, mg = 2621;
            z8_fp_sensitivity_params(best.sensitivity, &th, &mg);
            fp->sim_thresh_q15   = th;
            fp->margin_q15       = mg;
            /* r105 seamless migration: upgrade legacy r103/r104 defaults (3 / 15) to 120Hz-safe (2 / 45) */
            fp->confirm_frames   = (best.confirm_frames == 3u) ? Z8_FP_DEFAULT_CONFIRM_FRAMES : best.confirm_frames;
            fp->hold_frames      = (best.hold_frames <= 15u)   ? Z8_FP_DEFAULT_HOLD_FRAMES    : best.hold_frames;
            fp->max_stale_frames = Z8_FP_DEFAULT_MAX_STALE_FRAMES;
            fp->reserved[Z8_FP_RES_EFF_THRESH_Q15] = (uint32_t)th;
            if (found || leg_mode != Z8_FP_MODE_OFF) {
                __atomic_store_n(&fp->mode, best.mode, __ATOMIC_RELEASE);
                __atomic_store_n(&c->reserved[0], best.mode, __ATOMIC_RELEASE);
            }
        }

        /* Initialize voice guidance engine & lazily load VOICE.BIN if present on card */
        ext_cfg_voice_load_pack(ctx, drv);

        /* Load gallery & populate person mirror if REID active or gallery exists on card */
        char pg2[64], pgb[64], pg1[64];
        make_fen_path(pg2, drv, "FACEGAL2.BIN");
        make_fen_path(pgb, drv, "FACEGAL2.BAK");
        make_fen_path(pg1, drv, "FACEGAL.BIN");
        if (pair_ok && (best.mode == Z8_FP_MODE_REID || file_exists_raw(pg2) || file_exists_raw(pgb) || file_exists_raw(pg1))) {
            (void)z8_faceprio_ensure_ready(drv, read_small_file);
            ext_cfg_vault_load(drv);
        }
    }

    /* 4d. AFOPT0/1.CFG BEFORE All-in-One AI Hub so af_master_on gates optional PCNNP*.BIN! */
    {
        ExtAfOptCfg best;
        ext_af_cfg_default(&best);
        uint32_t best_seq = 0u, best_slot = 0u;
        int found = 0;
        for (uint32_t s = 0u; s < 2u; ++s) {
            char p[64];
            ExtAfOptCfg tmp;
            uint32_t got = 0u;
            make_fen_path(p, drv, s ? "AFOPT1.CFG" : "AFOPT0.CFG");
            if (read_small_file(p, &tmp, sizeof(tmp), &got) && got == sizeof(tmp) &&
                ext_af_cfg_valid(&tmp) && (!found || tmp.seq > best_seq)) {
                best = tmp; best_seq = tmp.seq; best_slot = s; found = 1;
            }
        }
        z8_ai_ui_ensure_init();
        volatile Z8AiUiState *ui = z8_ai_ui_state();
        if (found) {
            ui->af_master_on = best.master_on ? 1u : 0u;
        } else {
            ui->af_master_on = 0u;
        }

        af_load_card(ctx, drv);

        if (found) {
            ctx->af_cfg  = best;
            ctx->af_seq  = best_seq;
            ctx->af_slot = (uint8_t)best_slot;
            loaded_bits |= Z8_NF_SAVE_AFOPT;
        }
        if (ui->af_cfg_override_active && (!found || best.preset == Z8_AF_PRESET_CUSTOM)) {
            best.pol_feat_mask = ui->af_pol_feat_mask;
            best.b1_feat_mask = (ui->af_b1_feat_mask & Z8_B1_FEAT_ALL) |
                                (best.b1_feat_mask & (Z8_AF_STRATEGY_MASK | Z8_AF_DEPTH_VETO));
            if (!found) {
                best.master_on = ui->af_master_on;
                best.preset = ui->af_preset;
                best.wave2_on = ui->af_wave2_on;
            }
        }
        uint32_t v = af_pack(best.master_on, best.preset, best.pol_feat_mask,
                             best.b1_feat_mask, best.wave2_on);
        __atomic_store_n(&ctx->af_request, v | (best.follow_subject ? AF_LINK : 0u), __ATOMIC_RELEASE);
        af_update(ctx);
        if (best.bird_model_mode == Z8_AF_BIRD_MDL_RADAR && best.c2_hd_mode == Z8_AF_C2_OFF) {
            best.c2_hd_mode = Z8_AF_C2_AUTO;
            ctx->af_cfg.c2_hd_mode = Z8_AF_C2_AUTO;
        }
        ext_cfg_publish_c2_word(best.c2_hd_mode, best.bird_model_mode, 1, 0);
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

    if (dirty & Z8_NF_ACT_DIAG_FLUSH) {
        z8_diag_worker_tick(drv, nf_now_us());
    }

    if (dirty & Z8_NF_ACT_C64_SEL_FLUSH) {
        c64_flush_choice_now(ctx, drv);
        __atomic_fetch_add(&ctx->sc_flush_ack, 1u, __ATOMIC_RELEASE);
    }

    if (dirty & Z8_NF_ACT_INIT_DIR) {
        __atomic_store_n((volatile uint32_t *)(uintptr_t)Z8_NF_DRIVE_OVERRIDE_VA, 0u, __ATOMIC_RELEASE);
        volatile uint32_t *cs = (volatile uint32_t *)(uintptr_t)Z8_NF_CARDSLOT_VA;
        if (__atomic_load_n(&cs[0], __ATOMIC_ACQUIRE) == UINT32_C(0x314c5343)) {
            __atomic_store_n(&cs[19], 0u, __ATOMIC_RELEASE); /* per-slot directory choices */
            __atomic_store_n(&cs[1], 0u, __ATOMIC_RELEASE);
        }
        uint32_t rc = ROM_CARD_MKDIR("A:\\FWEXT");
        if (rc != 0u) rc = ROM_CARD_MKDIR("B:\\FWEXT");
        __atomic_store_n(&c->init_dir_err, rc, __ATOMIC_RELEASE);
        ctx->probed = 0u;
        ctx->probe_start_us = 0u;
        return;
    }

    if (dirty & Z8_NF_ACT_REPROBE) {
        __atomic_store_n((volatile uint32_t *)(uintptr_t)Z8_NF_DRIVE_OVERRIDE_VA, 0u, __ATOMIC_RELEASE);
        volatile uint32_t *cs = (volatile uint32_t *)(uintptr_t)Z8_NF_CARDSLOT_VA;
        if (__atomic_load_n(&cs[0], __ATOMIC_ACQUIRE) == UINT32_C(0x314c5343)) {
            __atomic_store_n(&cs[19], 0u, __ATOMIC_RELEASE); /* per-slot directory choices */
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
        __atomic_store_n(&ctx->lp_format, 0u, __ATOMIC_RELEASE);
        Z8FilmSimConfig fs_def;
        fs_cfg_default(&fs_def);
        ext_cfg_apply_filmsim(&fs_def);
        ext_cfg_apply_lut(1u, 1u, 1u, 1u);
        ext_cfg_clear_lut();
        ext_cfg_apply_portrait(1u);
        ext_cfg_apply_sq_reset_all();
        ext_cfg_apply_faceprio(Z8_FP_MODE_OFF, 1u, Z8_FP_SENS_STANDARD,
                               Z8_FP_VIP_POLICY_ORDER, Z8_FP_HOTKEY_OFF);
        z8_fp_f2_ensure_init();
        for (uint32_t b = 0u; b < 4u; ++b) {
            __atomic_store_n(&z8_fp_f2_state()->f2_btn_mask[b], 0u, __ATOMIC_RELEASE);
            ctx->fp_cfg.reserved[4u + 2u * b] = 0u;
            ctx->fp_cfg.reserved[5u + 2u * b] = 0u;
        }
        ext_cfg_apply_face_voice_mode(Z8_VOICE_MODE_VOICE);
        ext_cfg_apply_face_auto_learn(0u);
        ext_cfg_apply_face_trigger_mode(Z8_ENROLL_TRIG_MANUAL);
        __atomic_store_n(&ctx->af_request, af_pack(0, Z8_AF_PRESET_BIRD, Z8_POL_V2_FEAT_ALL,
                                                   Z8_B1_FEAT_ALL, 1), __ATOMIC_RELEASE);
        ctx->af_cfg.c2_hd_mode = Z8_AF_C2_AUTO;
        ctx->af_cfg.bird_model_mode = Z8_AF_BIRD_MDL_BALANCED;
        ext_cfg_publish_c2_word(Z8_AF_C2_AUTO, Z8_AF_BIRD_MDL_BALANCED, 1, 1);
        ext_cfg_apply_pref_drive(SC_DRIVE_AUTO);
        ext_cfg_apply_c64_limit(64u);
        ext_cfg_apply_c64_hide_c20(0u);
        dirty |= Z8_NF_SAVE_LIVEPHOTO | Z8_NF_SAVE_FILMSIM | Z8_NF_SAVE_LUT |
                 Z8_NF_SAVE_PORTRAIT | Z8_NF_SAVE_SQ | Z8_NF_SAVE_FACEPRIO |
                 Z8_NF_SAVE_AFOPT | Z8_NF_SAVE_SLTCARD | Z8_NF_ACT_C64_SYNC;
    }

    if (dirty & Z8_NF_SAVE_LIVEPHOTO) {
        uint8_t buf[EXT_LP_CFG_BYTES];
        uint32_t ns = ctx->lp_slot ^ 1u;
        ctx->lp_gen++;
        uint32_t pbk = (ctx->lp_pb_key == 0u) ? 1u : 2u;
        uint32_t fmt = __atomic_load_n(&ctx->lp_format, __ATOMIC_ACQUIRE);
        ext_lp_cfg_encode_v2(buf, ctx->lp_gen, ctx->lp_req, ctx->lp_mute, pbk, ctx->lp_storage, fmt);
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
        Z8FilmSimConfig snap = ctx->fs_cfg;
        fs_cfg_finalize(&snap, ctx->fs_seq);
        ctx->fs_cfg = snap;
        make_fen_path(p, drv, ns ? "FLMSIM1.CFG" : "FLMSIM0.CFG");
        if (write_small_file(ctx, p, &snap, sizeof(snap))) {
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
        make_fen_path(p, drv, ns ? "PORT1.CFG" : "PORT0.CFG");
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

    /* Post-4/4 Bug #3c fix: ALWAYS flush Z8_NF_SAVE_FACEGAL BEFORE FACE_START/RELOAD_FACE
     * so an in-flight gallery save is never clobbered by a concurrent reload! */
    int pair_ok = 1;
    if (dirty & (Z8_NF_SAVE_FACEGAL | Z8_NF_SAVE_FACEVAULT)) {
        (void)z8_faceprio_process_gal_ops();
        volatile Z8AiUiState *ui = z8_ai_ui_state();
        uint32_t dgen = (__atomic_load_n(&ui->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC)
                      ? __atomic_load_n(&ui->fp_gallery_dirty_gen, __ATOMIC_ACQUIRE) : 0u;
        if (ui->magic == Z8_AI_UI_STATE_MAGIC) {
            __atomic_store_n(&ui->gal_save_status, 1u, __ATOMIC_RELEASE);
        }
        uint64_t save_t0 = nf_now_us();
        volatile Z8EnrollSharedBlock *guard_sh=z8_enroll_shared_state();
        Z8Pbf *gp=guard_sh->magic==Z8_ENROLL_SHARED_MAGIC && guard_sh->version==Z8_ENROLL_SHARED_VERSION?(Z8Pbf *)PBF_GET(guard_sh->pbf):0;
        int target_ok=!gp || !PBF_GET(gp->guard) || (gp->drive==(unsigned)drv && gp->guard_epoch==PBF_GET(*gp->media));
        int rec_ok = (target_ok && ui->magic == Z8_AI_UI_STATE_MAGIC) ? pair_recover(drv) : 0;
        int txn_ok = rec_ok ? pair_transaction(drv, ui, dgen) : 0;
        int gok = txn_ok;
        uint64_t save_t1 = nf_now_us();
        uint32_t save_ms = (save_t1 >= save_t0) ? (uint32_t)((save_t1 - save_t0) / 1000u) : 0u;
        z8_diag_ev(Z8_DIAG_EV_ENR_SAVE, (uint16_t)(gok ? 0u : 1u),
                   (uint32_t)target_ok | ((uint32_t)rec_ok << 1u) | ((uint32_t)txn_ok << 2u) | (((uint32_t)(uint8_t)drv) << 8u),
                   dgen, save_ms);
        if(gok && gp)PBF_SET(gp->guard,0);
        pair_ok = gok;
#if defined(Z8_ENABLE_FACE_BMP_EXPORT) && Z8_ENABLE_FACE_BMP_EXPORT
        if (gok) ext_cfg_export_bmp(drv);
#endif
        if (gok) {
            if (ui->magic == Z8_AI_UI_STATE_MAGIC) {
                __atomic_store_n(&ui->fp_gallery_saved_gen, dgen, __ATOMIC_RELEASE);
                __atomic_store_n(&ui->gal_save_status, 2u, __ATOMIC_RELEASE);
            }
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            if (ui->magic == Z8_AI_UI_STATE_MAGIC) {
                __atomic_store_n(&ui->gal_save_status, 3u, __ATOMIC_RELEASE);
            }
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }


    if (dirty & (Z8_NF_ACT_FACE_START | Z8_NF_ACT_RELOAD_FACE)) {
        uint32_t op_id = (dirty & Z8_NF_ACT_RELOAD_FACE) ? Z8_DIAG_OP_RELOAD_FACE : Z8_DIAG_OP_FACE_START;
        uint64_t op_now = nf_now_us();
        z8_diag_cpu2_heartbeat(Z8_DIAG_C2STAGE_FACE_START, dirty, op_now);
        if (dirty & Z8_NF_ACT_RELOAD_FACE) {
            z8_diag_last_op_begin(drv, Z8_DIAG_OP_RELOAD_FACE, 1u, (uint32_t)(uint8_t)drv, 0u, op_now);
            ext_cfg_voice_load_pack(ctx, drv);
        }
        volatile Z8EnrollSharedBlock *psh=z8_enroll_shared_state();
        Z8Pbf *pbf=psh->magic==Z8_ENROLL_SHARED_MAGIC && psh->version==Z8_ENROLL_SHARED_VERSION?(Z8Pbf *)PBF_GET(psh->pbf):0;
        uint32_t old=PBJ_LOAD;
        int claimed=pbf && __atomic_compare_exchange_n(&pbf->job,&old,PBJ_WRITING,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
        /* An unrelated reload must not mutate the gallery under CPU1. */
        if (!pbf || claimed || old==PBJ_IDLE || old==PBJ_REPLY) {
        if (claimed) {
            __atomic_store_n(&z8_p0_ux_mbox()->c1.reserved[0], 0u, __ATOMIC_RELEASE);
            z8_diag_last_op_begin(drv, Z8_DIAG_OP_FACE_START, 1u, pbf->request_seq, pbf->target, op_now);
        }
        pair_ok = pair_ok && pair_recover(drv);
        if (pair_ok) z8_allinone_ensure_face_models_queued(drv);
        int fp_ready = pair_ok && z8_faceprio_ensure_ready(drv, read_small_file);
        int vault_ok = pair_ok && ext_cfg_vault_load(drv);
        int ready = fp_ready;
        if(claimed) {
            pbf->drive=drv;
            char pg[64];
            make_fen_path(pg,drv,"FACEGAL2.BIN");
            pbf->existing=file_exists_raw(pg);
            make_fen_path(pg,drv,"FACEGAL2.BAK");
            pbf->existing|=file_exists_raw(pg);
            int cancelled = PBF_GET(pbf->cancel) ? 1 : 0;
            ready = fp_ready && vault_ok && !cancelled;
            if (!ready) {
                uint32_t sub = !pair_ok ? Z8_DIAG_PBF_SUB_PAIR_FAIL
                             : !fp_ready ? Z8_DIAG_PBF_SUB_MOD_NOT_RDY
                             : !vault_ok ? Z8_DIAG_PBF_SUB_VAULT_FAIL
                                         : Z8_DIAG_PBF_SUB_USER_CANCEL;
                __atomic_store_n(&z8_p0_ux_mbox()->c1.reserved[0], sub, __ATOMIC_RELEASE);
                z8_diag_enr_incident(Z8_DIAG_EV_ENR_ORIGIN, pbf->request_seq, PBF_MODEL, sub,
                                     &pbf->diag, (uint32_t)(uint8_t)drv, (uint32_t)pbf->existing, 0);
            }
            pbf->result=ready?0:PBF_MODEL;
            PBF_SET(pbf->job,ready?PBJ_QUEUE:PBJ_REPLY);
        }
        if (claimed || (dirty & Z8_NF_ACT_RELOAD_FACE)) {
            z8_diag_last_op_end(drv, op_id, nf_now_us());
        }
        if (!ready) {
            /* Do NOT latch NO_MODEL while the async AI model loader is actively loading! */
            const volatile Z8AiHubState *hub =
                (const volatile Z8AiHubState *)(uintptr_t)Z8_AI_HUB_STATE_VA;
            int hub_loading = (hub->magic == Z8_AI_HUB_MAGIC &&
                               (hub->loader_state != Z8_AI_LDR_IDLE || hub->snap_reserved[3] != 0u));
            volatile Z8AiUiState *ui = z8_ai_ui_state();
            if ((!hub_loading || !pair_ok) &&
                __atomic_load_n(&ui->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC &&
                __atomic_load_n(&ui->enroll_state, __ATOMIC_ACQUIRE) == Z8_ENROLL_ARMED) {
                ui->enroll_last_err     = pair_ok ? Z8_ENROLL_ERR_NO_MODEL : Z8_ENROLL_ERR_SAVE;
                ui->enroll_hud_code     = Z8_AI_HUD_ENROLL_ERR;
                ui->enroll_hud_until_us = nf_now_us() + Z8_FP_TOAST_DURATION_US;
                __atomic_store_n(&ui->enroll_state, Z8_ENROLL_ERROR, __ATOMIC_RELEASE);
            }
        }
        }
    }

    if (dirty & Z8_NF_SAVE_FACEPRIO) {
        const volatile z8_faceprio_state_t *fp =
            (const volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
        const volatile Z8AiUiState *ui = z8_ai_ui_state();
        const volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
        if (fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
            ctx->fp_cfg.mode           = (uint8_t)__atomic_load_n(&fp->mode, __ATOMIC_ACQUIRE);
            ctx->fp_cfg.confirm_frames = (uint8_t)fp->confirm_frames;
            ctx->fp_cfg.hold_frames    = (uint8_t)fp->hold_frames;
        }
        if (__atomic_load_n(&ui->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC) {
            ctx->fp_cfg.blue_box_on      = (uint8_t)(ui->fp_blue_box_on ? 1u : 0u);
            ctx->fp_cfg.sensitivity      = (uint8_t)ui->fp_sensitivity;
            ctx->fp_cfg.multi_vip_policy = (uint8_t)ui->fp_multi_vip_policy;
            ctx->fp_cfg.hotkey_btn       = (uint8_t)ui->fp_hotkey_btn;
            ctx->fp_cfg.reserved[1]      = __atomic_load_n(&ui->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON],
                                                           __ATOMIC_ACQUIRE) ? 2u : 1u;
            uint32_t tm = __atomic_load_n(&ui->enroll_trigger_mode, __ATOMIC_ACQUIRE);
            ctx->fp_cfg.reserved[2]      = (uint8_t)((tm < Z8_ENROLL_TRIG_COUNT) ? tm : Z8_ENROLL_TRIG_MANUAL);
        }
        if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC) {
            uint32_t vm = __atomic_load_n(&sh->voice_mode, __ATOMIC_ACQUIRE);
            ctx->fp_cfg.reserved[0] = (uint8_t)((vm < Z8_VOICE_MODE_COUNT) ? vm : 0u);
        }
        const volatile Z8FpF2State *f2st = z8_fp_f2_state();
        if (__atomic_load_n(&f2st->magic, __ATOMIC_ACQUIRE) == Z8_FP_F2_STATE_MAGIC) {
            for (uint32_t b = 0u; b < 4u; ++b) {
                uint32_t m = __atomic_load_n(&f2st->f2_btn_mask[b], __ATOMIC_ACQUIRE) & Z8_FP_F2_BTN_VALID_MASK;
                ctx->fp_cfg.reserved[4u + 2u * b] = (uint8_t)(m & 0xFFu);
                ctx->fp_cfg.reserved[5u + 2u * b] = (uint8_t)((m >> 8u) & 0xFFu);
            }
        }
        uint32_t ns = ctx->fp_slot ^ 1u;
        ctx->fp_seq++;
        ext_fp_cfg_finalize(&ctx->fp_cfg, ctx->fp_seq);
        make_fen_path(p, drv, ns ? "FACECFG1.CFG" : "FACECFG0.CFG");
        if (write_small_file(ctx, p, &ctx->fp_cfg, sizeof(ctx->fp_cfg))) {
            ctx->fp_slot = (uint8_t)ns;
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }

    if (dirty & Z8_NF_SAVE_AFOPT) {
        uint32_t v = (uint32_t)__atomic_load_n(&ctx->af_request, __ATOMIC_ACQUIRE);
        ctx->af_cfg.master_on = v & 1u;
        ctx->af_cfg.follow_subject = !!(v & AF_LINK);
        ctx->af_cfg.preset = af_scene(v);
        ctx->af_cfg.wave2_on = af_wave(v);
        ctx->af_cfg.pol_feat_mask = af_pol(v);
        ctx->af_cfg.b1_feat_mask = af_b1(v);
        ctx->af_cfg.b1_enabled = (v & 1u) && (af_b1(v) & Z8_B1_FEAT_ALL);
        if ((v & 1u) && !(ctx->af_applied & 1u)) {
            __atomic_store_n(&z8_ai_ui_state()->af_master_on, 1u, __ATOMIC_RELEASE);
            af_load_card(ctx, drv);
        }
        af_update(ctx);
        uint32_t ns = ctx->af_slot ^ 1u;
        ctx->af_seq++;
        ext_af_cfg_finalize(&ctx->af_cfg, ctx->af_seq);
        make_fen_path(p, drv, ns ? "AFOPT1.CFG" : "AFOPT0.CFG");
        if (write_small_file(ctx, p, &ctx->af_cfg, sizeof(ctx->af_cfg))) {
            ctx->af_slot = (uint8_t)ns;
            __atomic_fetch_add(&c->cfg_saves_ok, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&c->cfg_saves_err, 1u, __ATOMIC_RELAXED);
        }
    }

    if (dirty & Z8_NF_ACT_C64_SYNC) {
        uint64_t t_c64 = nf_now_us();
        z8_diag_cpu2_heartbeat(Z8_DIAG_C2STAGE_C64, 0u, t_c64);
        z8_diag_last_op_begin(drv, Z8_DIAG_OP_C64_SYNC, 1u, (uint32_t)(uint8_t)drv, 0u, t_c64);
        c64_commit_dirty(ctx, drv, 1);
        z8_diag_last_op_end(drv, Z8_DIAG_OP_C64_SYNC, nf_now_us());
    }

    if (dirty & Z8_NF_ACT_XM6_DIAG) {
        uint64_t t_xm6 = nf_now_us();
        z8_diag_cpu2_heartbeat(Z8_DIAG_C2STAGE_XM6_DIAG, 0u, t_xm6);
        z8_diag_last_op_begin(drv, Z8_DIAG_OP_XM6_DIAG, 1u, (uint32_t)(uint8_t)drv, 0u, t_xm6);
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
        z8_diag_last_op_end(drv, Z8_DIAG_OP_XM6_DIAG, nf_now_us());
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
    if (file_exists_raw("A:\\SAFE.FLAG") || file_exists_raw("A:\\FWEXT\\SAFE.FLAG") ||
        file_exists_raw("B:\\SAFE.FLAG") || file_exists_raw("B:\\FWEXT\\SAFE.FLAG")) {
        hw_set_portrait(0u);
        hw_set_c64_limit(9u);
        hw_set_c64_hide_c20(0u, 0);
        z8_sq_runtime_reset_dormant();
        z8_faceprio_reset_dormant();
        z8_allinone_on_safe_or_eject();
        ext_cfg_voice_shutdown(ctx);
        z8_face_vault_reset_dormant();
        z8_ai_ui_reset_dormant();
        z8_hil_reset_dormant();
        z8_fp_f2_reset_dormant();
        __atomic_store_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&c->safe_bypass, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&c->bypass_reason, Z8_NF_BYPASS_SAFE_FLAG, __ATOMIC_RELEASE);
        __atomic_store_n(&c->enabled_mask, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&c->boot_phase, Z8_NF_BOOT_BYPASS, __ATOMIC_RELEASE);
        __atomic_store_n(&c->magic, Z8_NF_CTRL_MAGIC, __ATOMIC_RELEASE);
        ctx->probed = 1u;
        return;
    }

    /* 2. Check card presence & FWEXT/ directory on A: and B: */
    int has_a = dir_exists_raw("A:\\FWEXT");
    int has_b = dir_exists_raw("B:\\FWEXT");
    /* Note: cardslot.c redirects "A:\\FWEXT" to B if A lacks it & B has it.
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
            z8_faceprio_reset_dormant();
            z8_allinone_on_safe_or_eject();
            z8_face_vault_reset_dormant();
            z8_ai_ui_reset_dormant();
            z8_hil_reset_dormant();
        z8_fp_f2_reset_dormant();
            __atomic_store_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], 0u, __ATOMIC_RELEASE);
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

    /* 3. Determine active drive (check SLTCARD0/1.CFG preference + NO_HEAL.REQ + smart dual-card fallback) */
    int phys_no_heal = (phys_file_exists_raw("A:\\FWEXT\\NO_HEAL.REQ") ||
                        phys_file_exists_raw("B:\\FWEXT\\NO_HEAL.REQ")) ? 1 : 0;
    z8_diag_set_no_heal_req((uint32_t)phys_no_heal);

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
    } else if (!phys_no_heal && real_a && real_b && dcfg.drive_mode == SC_DRIVE_AUTO &&
               !phys_has_core_models('A') && phys_has_core_models('B')) {
        /* Phase 1.1 Bug 1C fix: Auto dual-card fallback A -> B when A lacks AI models & B has them */
        chosen_drv = 'B';
        ov = 2u;
        z8_diag_ev(Z8_DIAG_EV_HEAL_CARD_FALLBACK, 0u, (uint32_t)'A', (uint32_t)'B', cs_drive);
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

    /* 6. Phase 1 Diagnostics boot card-ready (dormant under SAFE.FLAG) */
    if (!z8_nf_is_safe_bypass()) {
        (void)z8_diag_init_heap();
        z8_diag_on_boot_card_ready(chosen_drv, now);
    }
}

void v71nf_ext_cfg_on_card_change(void) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    uint32_t old_drv = __atomic_load_n(&c->active_drive, __ATOMIC_ACQUIRE);
    uint32_t seen = __atomic_fetch_add(&c->card_change_seen, 1u, __ATOMIC_RELAXED) + 1u;
    z8_diag_ev(Z8_DIAG_EV_CARD_CHANGE, 1u, old_drv, 0u, seen);
    __atomic_fetch_or(&c->save_dirty_mask, Z8_NF_ACT_REPROBE, __ATOMIC_RELEASE);
}

/* Called on ev=7 (BSShutdown) BEFORE live_runtime_power_off_sync() and fx_slots_shutdown():
 * mirrors Nikon's Phase-1 shutdown flush by delegating any pending C64 selector change
 * synchronously to the CPU2 card-I/O worker (0ms fast-path when already saved; <=150ms cap). */
void v71nf_ext_cfg_c64_pre_shutdown_flush(void) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_NF_CTRL_MAGIC) return;
    if (__atomic_load_n(&c->safe_bypass, __ATOMIC_ACQUIRE) != 0u) return;
    if (__atomic_load_n(&c->c64_limit, __ATOMIC_ACQUIRE) <= 9u) return;
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (!ctx || !ctx->sc_loaded) return;
    const volatile uint32_t *sel = (const volatile uint32_t *)(uintptr_t)SLOTS_SELECTORS_VA;
    uint32_t p = sel[0], v = sel[1];
    if (p == ctx->sc_last_sel[0] && v == ctx->sc_last_sel[1]) return;
    uint32_t before = __atomic_load_n(&ctx->sc_flush_ack, __ATOMIC_ACQUIRE);
    __atomic_fetch_or(&c->save_dirty_mask, Z8_NF_ACT_C64_SEL_FLUSH, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < 150u; ++i) {
        if (__atomic_load_n(&ctx->sc_flush_ack, __ATOMIC_ACQUIRE) != before) break;
        (void)ROM_DLY_TSK(1u);
    }
}

void v71nf_ext_cfg_worker_step(void) {
    /* Non-blocking 50 Hz album-entry stage FSM (CPU2 single writer, 0 LL/SC; clears stage on standby) */
    z8_fp_album_tick();
    if (nf_quiesced()) return;
    ExtCfgCtx *ctx = cfg_ctx_get(1);
    if (!ctx) return;

    uint64_t now = nf_now_us();

    /* Process pending explicit actions (including init_dir / reprobe under Safe Bypass) */
    if (__atomic_load_n(&z8_nf_ctrl()->save_dirty_mask, __ATOMIC_ACQUIRE) != 0u) {
        flush_dirty_saves(ctx);
    }

    if (!ctx->probed) {
        z8_diag_cpu2_heartbeat(Z8_DIAG_C2STAGE_BOOT_PROBE, 0u, now);
        z8_allinone_ensure_init();
        boot_probe_step(ctx, now);
        return;
    }

    /* Run allinone worker BEFORE safe_bypass early-return so SAFE.FLAG / card-eject
     * True Quiesce ROM 0x42310000 rollback always completes cleanly! */
    z8_diag_cpu2_heartbeat(Z8_DIAG_C2STAGE_LOADER, 0u, now);
    z8_allinone_worker_step();

    if (z8_nf_is_safe_bypass()) return;

    /* Phase 1 Black-Box Diagnostics periodic tick (1 Hz delta poll, 5 s STALL, 60 s warn flush) */
    z8_diag_worker_tick(active_drv_char(), now);

    af_update(ctx);

    /* Keep gallery menu edits responsive even before CPU1 worker spawns */
    (void)z8_faceprio_process_gal_ops();

    /* Non-blocking voice prompt AudioApplicationService FSM & mailbox poll */
    ext_cfg_voice_poll_step(ctx);

    /* USB HIL file stager, CRC32 verifier & auto-update sequencer */
    z8_hil_worker_step(active_drv_char());

    if (ctx->sc_loaded && __atomic_load_n(&z8_nf_ctrl()->c64_limit, __ATOMIC_ACQUIRE) > 9u)
        c64_watch_choice(ctx, active_drv_char(), now);

    /* Only the bulk record scan needs the long write delay. */
    if (ctx->sc_loaded && (!ctx->last_c64_poll_us || now - ctx->last_c64_poll_us >= UINT64_C(2500000))) {
        ctx->last_c64_poll_us = now;
        uint32_t lim = __atomic_load_n(&z8_nf_ctrl()->c64_limit, __ATOMIC_ACQUIRE);
        if (lim > 9u) {
            int dirty = 0;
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
/* Sanitized read-only extension config filler for Z8_DIAG_TLV_ECFG (0 IPC, 0 PII) */
Z8_DIAG_SEC_EXT void ext_cfg_diag_fill_ecfg(Z8DiagTlvEcfg *out) {
    if (!out) return;
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        out->fs_film_style      = ctx->fs_cfg.film_style;
        out->fs_hdf_level       = ctx->fs_cfg.hdf_level;
        out->fs_hdf_style       = ctx->fs_cfg.hdf_style;
        out->fs_zf_intensity    = ctx->fs_cfg.zf_intensity;
        out->fs_zf_size         = ctx->fs_cfg.zf_size;
        out->fs_apply_mode      = ctx->fs_cfg.apply_mode;
        out->fs_xm6_mode        = ctx->fs_cfg.xm6_mode;
        out->fs_wysiwyg_preview = ctx->fs_cfg.wysiwyg_preview;
        out->fs_raw_apply       = ctx->fs_cfg.raw_apply;
        out->fs_live_link       = ctx->fs_cfg.live_link;
        out->lp_requested       = ctx->lp_req;
        out->lp_mute            = ctx->lp_mute;
        out->lp_pb_key          = ctx->lp_pb_key;
        out->lp_storage_target  = ctx->lp_storage;
    }
    out->lut_master_on  = v71r7_lut_effective_master_on();
    out->lut_stage_mask = v71r7_lut_effective_stage_mask();
}

void ext_cfg_snapshot(ExtSnapshot *out) {
    memset(out, 0, sizeof(*out));
    const volatile Z8NfControlState *c = z8_nf_ctrl();
    out->safe_bypass    = z8_nf_is_safe_bypass() ? 1u : 0u;
    out->bypass_reason  = __atomic_load_n(&c->bypass_reason, __ATOMIC_ACQUIRE);
    out->active_drive   = __atomic_load_n(&c->active_drive, __ATOMIC_ACQUIRE);
    out->pref_drive     = __atomic_load_n(&c->preferred_drive, __ATOMIC_ACQUIRE);
    out->c64_limit      = __atomic_load_n(&c->c64_limit, __ATOMIC_ACQUIRE);
    out->c64_hide_c20   = __atomic_load_n((const volatile uint32_t *)(uintptr_t)Z8_NF_SLOTS_HIDE_C20_VA,
                                          __ATOMIC_ACQUIRE) ? 1u : 0u;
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
    out->live_format = ext_cfg_get_live_format();

    uint32_t ssz = sizeof(out->fs_status);
    (void)filmsim_runtime_service_call(Z8_FS_OP_STATUS, NULL, 0u, &out->fs_status, &ssz);

    uint32_t fsz = sizeof(out->fs_cfg);
    int fs_rc = filmsim_runtime_service_call(Z8_FS_OP_GET, NULL, 0u, &out->fs_cfg, &fsz);
    ExtCfgCtx *cfg_ctx = cfg_ctx_get(0);
    Z8FilmSimConfig cached_fs_cfg;
    const Z8FilmSimConfig *cached_ptr = NULL;
    if (cfg_ctx) {
        cached_fs_cfg = cfg_ctx->fs_cfg;
        cached_ptr = &cached_fs_cfg;
    }
    fs_cfg_resolve_snapshot(&out->fs_cfg, fs_rc, &out->fs_cfg,
                            out->fs_status.flags, cached_ptr);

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

    /* Face Priority, Native Blue Focus Box & Registered Person List */
    const volatile z8_faceprio_state_t *fp =
        (const volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
    if (fp->magic == Z8_FACEPRIO_STATE_MAGIC) {
        out->fp_mode       = __atomic_load_n(&fp->mode, __ATOMIC_ACQUIRE);
        out->fp_promotions = __atomic_load_n(&fp->promotions, __ATOMIC_RELAXED);
    }
    const volatile Z8AiUiState *ui = z8_ai_ui_state();
    if (__atomic_load_n(&ui->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC) {
        out->fp_blue_box_on       = __atomic_load_n(&ui->fp_blue_box_on, __ATOMIC_ACQUIRE);
        out->fp_sensitivity       = __atomic_load_n(&ui->fp_sensitivity, __ATOMIC_ACQUIRE);
        out->fp_multi_vip_policy  = __atomic_load_n(&ui->fp_multi_vip_policy, __ATOMIC_ACQUIRE);
        out->fp_hotkey_btn        = __atomic_load_n(&ui->fp_hotkey_btn, __ATOMIC_ACQUIRE);
        out->fp_active_vip_blue   = __atomic_load_n(&ui->fp_active_vip_blue, __ATOMIC_ACQUIRE);
        out->fp_active_vip_person = __atomic_load_n(&ui->fp_active_vip_person, __ATOMIC_ACQUIRE);
        out->fp_blue_recolors     = __atomic_load_n(&ui->fp_blue_recolor_frames, __ATOMIC_RELAXED);
        out->fp_models_mask       = __atomic_load_n(&ui->active_models_mask, __ATOMIC_ACQUIRE);
        out->fp_person_count      = __atomic_load_n(&ui->person_count, __ATOMIC_ACQUIRE);
        out->fp_enroll_state      = __atomic_load_n(&ui->enroll_state, __ATOMIC_ACQUIRE);
        out->fp_enroll_err        = __atomic_load_n(&ui->enroll_last_err, __ATOMIC_ACQUIRE);
        out->fp_gal_save_status    = __atomic_load_n(&ui->gal_save_status, __ATOMIC_ACQUIRE);
        out->fp_auto_learn_on      = __atomic_load_n(&ui->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON], __ATOMIC_ACQUIRE) ? 1u : 0u;
        out->fp_auto_learn_updates = __atomic_load_n(&ui->enroll_reserved[Z8_AI_UI_RES_LEARN_UPDATES], __ATOMIC_RELAXED);
        out->fp_enroll_trigger_mode = __atomic_load_n(&ui->enroll_trigger_mode, __ATOMIC_ACQUIRE);
        const volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
        out->fp_voice_mode = (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC)
                           ? __atomic_load_n(&sh->voice_mode, __ATOMIC_ACQUIRE) : Z8_VOICE_MODE_VOICE;
        for (uint32_t i = 0u; i < Z8_ENROLL_MAX_UI_PERSONS; ++i) {
            const volatile uint8_t *sp = (const volatile uint8_t *)&ui->persons[i];
            uint8_t *dp = (uint8_t *)&out->fp_persons[i];
            for (uint32_t k = 0u; k < sizeof(Z8AiPersonSummary); ++k) dp[k] = sp[k];
        }

        out->af_master_on     = __atomic_load_n(&ui->af_master_on, __ATOMIC_ACQUIRE);
        out->af_preset        = __atomic_load_n(&ui->af_preset, __ATOMIC_ACQUIRE);
        out->af_pol_feat_mask = __atomic_load_n(&ui->af_pol_feat_mask, __ATOMIC_ACQUIRE);
        out->af_b1_feat_mask  = __atomic_load_n(&ui->af_b1_feat_mask, __ATOMIC_ACQUIRE);
        out->af_wave2_on      = __atomic_load_n(&ui->af_wave2_on, __ATOMIC_ACQUIRE);
        out->af_b1_enabled    = __atomic_load_n(&ui->af_b1_enabled, __ATOMIC_ACQUIRE);
        out->af_cfg_override  = __atomic_load_n(&ui->af_cfg_override_active, __ATOMIC_ACQUIRE);
    } else {
        out->fp_blue_box_on       = 1u;
        out->fp_sensitivity       = Z8_FP_SENS_STANDARD;
        out->fp_active_vip_person = -1;
        out->af_pol_feat_mask     = Z8_POL_V2_FEAT_ALL;
        out->af_b1_feat_mask      = Z8_B1_FEAT_ALL;
        out->af_wave2_on          = 1u;
    }

    ExtCfgCtx *af = cfg_ctx_get(0);
    uint64_t request = af ? __atomic_load_n(&af->af_request, __ATOMIC_ACQUIRE) : 0;
    if (request) {
        uint32_t v = af_resolve(request, af_mode());
        out->af_follow_subject = !!(v & AF_LINK);
        out->af_master_on = v & 1u;
        out->af_preset = af_scene(v);
        out->af_pol_feat_mask = af_pol(v);
        out->af_b1_feat_mask = af_b1(v);
        out->af_wave2_on = af_wave(v);
    }

    const volatile z8_subject_policy_state_t *pol =
        (const volatile z8_subject_policy_state_t *)(uintptr_t)Z8_SUBJ_POLICY_STATE_VA;
    if (pol->magic == Z8_SUBJ_POLICY_MAGIC) {
        out->af_pol_hits = pol->sticky_holds + pol->coast_holds + pol->part_stabilizations + pol->promotions;
    }
    const volatile Z8AfB1State *b1 = (const volatile Z8AfB1State *)(uintptr_t)Z8_AF_B1_STATE_VA;
    if (b1->magic == Z8_AF_B1_MAGIC) {
        out->af_b1_hits = b1->part_tighten_hits + b1->depth_shrink_hits + b1->bias_cancel_hits + b1->coast_refresh_hits;
        out->af_w2_hits = b1->wave2_eye_hits + b1->wave2_twig_vetoes;
    }

    uint32_t c2w = __atomic_load_n(&c->reserved[Z8_NF_RES_C2_MENU_WORD], __ATOMIC_ACQUIRE);
    out->af_c2_hd_mode          = z8_nf_c2_word_mode(c2w);
    out->af_bird_model_mode     = z8_nf_c2_word_bird_mdl(c2w);
    out->af_bird_radar_fallback = (c2w & Z8_NF_C2_BIT_RADAR_FB) ? 1u : 0u;
    out->af_bird_radar_loaded   = (c2w & Z8_NF_C2_BIT_RADAR_LIVE) ? 1u : 0u;
    if (af) {
        if (out->af_c2_hd_mode >= Z8_AF_C2_COUNT) out->af_c2_hd_mode = af->af_cfg.c2_hd_mode;
        if (out->af_bird_model_mode >= Z8_AF_BIRD_MDL_COUNT) out->af_bird_model_mode = af->af_cfg.bird_model_mode;
    }
    {
        uint32_t c2_cnt = 0u;
        const volatile uint32_t *bhaf = (const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A11720000);
        if (__atomic_load_n(&bhaf[0], __ATOMIC_ACQUIRE) == UINT32_C(0x46414842)) { /* 'BHAF' */
            c2_cnt += __atomic_load_n(&bhaf[0x090u / 4u], __ATOMIC_RELAXED); /* c2_completes */
        }
        const volatile uint32_t *m1 = (const volatile uint32_t *)(uintptr_t)UINT64_C(0x0A1171E400);
        if (__atomic_load_n(&m1[0], __ATOMIC_ACQUIRE) == UINT32_C(0x3142314D)) { /* 'M1B1' */
            c2_cnt += __atomic_load_n(&m1[0x0F4u / 4u], __ATOMIC_RELAXED); /* slot36_completes */
        }
        out->af_c2_submits = c2_cnt;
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

uint32_t ext_cfg_get_live_format(void) {
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    uint32_t f = ctx ? (uint32_t)__atomic_load_n(&ctx->lp_format, __ATOMIC_ACQUIRE) : 0u;
    return (f < EXT_LP_FMT_COUNT) ? f : 0u;
}

void ext_cfg_apply_live_format(uint8_t format) {
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (!ctx || format >= EXT_LP_FMT_COUNT) return;
    __atomic_store_n(&ctx->lp_format, format, __ATOMIC_RELEASE);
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

void ext_cfg_apply_faceprio(uint32_t mode, uint32_t blue_box_on, uint32_t sensitivity,
                            uint32_t multi_vip_policy, uint32_t hotkey_btn) {
    if (mode > Z8_FP_MODE_REID) mode = Z8_FP_MODE_OFF;
    uint32_t bb = blue_box_on ? 1u : 0u;
    if (sensitivity >= Z8_FP_SENS_COUNT) sensitivity = Z8_FP_SENS_STANDARD;
    if (multi_vip_policy >= Z8_FP_VIP_POLICY_COUNT) multi_vip_policy = Z8_FP_VIP_POLICY_ORDER;
    if (hotkey_btn >= Z8_FP_HOTKEY_COUNT) hotkey_btn = Z8_FP_HOTKEY_OFF;

    z8_ai_ui_ensure_init();
    volatile Z8AiUiState *ui = z8_ai_ui_state();
    __atomic_store_n(&ui->fp_blue_box_on, bb, __ATOMIC_RELEASE);
    __atomic_store_n(&ui->fp_sensitivity, sensitivity, __ATOMIC_RELEASE);
    __atomic_store_n(&ui->fp_multi_vip_policy, multi_vip_policy, __ATOMIC_RELEASE);
    __atomic_store_n(&ui->fp_hotkey_btn, hotkey_btn, __ATOMIC_RELEASE);
    ui->hotkey_toast_until_us = 0u;
    __atomic_store_n(&ui->hotkey_toast_code, Z8_AI_HUD_NONE, __ATOMIC_RELEASE);
    if (mode != Z8_FP_MODE_REID || bb == 0u) {
        __atomic_store_n(&ui->fp_active_vip_blue, 0u, __ATOMIC_RELEASE);
    }

    int32_t th = 15073, mg = 2621;
    z8_fp_sensitivity_params(sensitivity, &th, &mg);

    volatile z8_faceprio_state_t *fp =
        (volatile z8_faceprio_state_t *)(uintptr_t)Z8_FACEPRIO_STATE_VA;
    if (fp->magic != Z8_FACEPRIO_STATE_MAGIC) {
        for (uint32_t i = 0u; i < sizeof(z8_faceprio_state_t) / 4u; ++i)
            ((volatile uint32_t *)fp)[i] = 0u;
        fp->version          = Z8_FACEPRIO_STATE_VERSION;
        fp->flags            = Z8_FP_FLAG_DEFAULT_MASK;
        fp->confirm_frames   = Z8_FP_DEFAULT_CONFIRM_FRAMES;
        fp->hold_frames      = Z8_FP_DEFAULT_HOLD_FRAMES;
        fp->max_stale_frames = Z8_FP_DEFAULT_MAX_STALE_FRAMES;
        fp->hyst_pending_gid = -1;
        fp->hyst_active_gid  = -1;
        fp->reid_out.matched_gid = -1;
        fp->reid_out.matched_person = -1;
        fp->reserved[Z8_FP_RES_MATCHED_PRIO_RANK] = 255u;
        fp->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK]  = 255u;
        __atomic_store_n(&fp->magic, Z8_FACEPRIO_STATE_MAGIC, __ATOMIC_RELEASE);
    }
    uint32_t prev_mode = __atomic_load_n(&fp->mode, __ATOMIC_ACQUIRE);
    fp->sim_thresh_q15 = th;
    fp->margin_q15     = mg;
    if (fp->reserved[Z8_FP_RES_EFF_THRESH_Q15] != 0u) {
        fp->reserved[Z8_FP_RES_EFF_THRESH_Q15] = (uint32_t)th;
    }
    if (prev_mode != mode) {
        fp->hyst_pending_gid    = -1;
        fp->hyst_confirm_streak = 0u;
        fp->hyst_active_gid     = -1;
        fp->hyst_hold_remaining = 0u;
        fp->reserved[Z8_FP_RES_ACTIVE_PRIO_RANK] = 255u;
    }
    __atomic_store_n(&fp->mode, mode, __ATOMIC_RELEASE);
    __atomic_store_n(&z8_nf_ctrl()->reserved[0], mode, __ATOMIC_RELEASE);

    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        ctx->fp_cfg.mode             = (uint8_t)mode;
        ctx->fp_cfg.blue_box_on      = (uint8_t)bb;
        ctx->fp_cfg.sensitivity      = (uint8_t)sensitivity;
        ctx->fp_cfg.multi_vip_policy = (uint8_t)multi_vip_policy;
        ctx->fp_cfg.hotkey_btn       = (uint8_t)hotkey_btn;
    }

    uint32_t act = Z8_NF_SAVE_FACEPRIO;
    if (mode == Z8_FP_MODE_REID) act |= Z8_NF_ACT_FACE_START;
    ext_cfg_request_action(act);
}

ENROLL_WIRE_SECTION void ext_cfg_apply_face_voice_mode(uint32_t voice_mode) {
    if (voice_mode >= Z8_VOICE_MODE_COUNT) voice_mode = Z8_VOICE_MODE_VOICE;
    Z8EnrollSharedBlock *sh = z8_enroll_shared_ensure_init();
    __atomic_store_n(&sh->voice_mode, voice_mode, __ATOMIC_RELEASE);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        ctx->fp_cfg.reserved[0] = (uint8_t)voice_mode;
        if (ctx->voice_inited) {
            z8_voice_set_mode(&ctx->voice_ctx, voice_mode);
        }
    }
    ext_cfg_request_action(Z8_NF_SAVE_FACEPRIO);
}

ENROLL_WIRE_SECTION void ext_cfg_apply_face_auto_learn(uint32_t auto_learn_on) {
    uint32_t on = auto_learn_on ? 1u : 0u;
    z8_ai_ui_ensure_init();
    volatile Z8AiUiState *ui = z8_ai_ui_state();
    __atomic_store_n(&ui->enroll_reserved[Z8_AI_UI_RES_AUTO_LEARN_ON], on, __ATOMIC_RELEASE);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        ctx->fp_cfg.reserved[1] = on ? 2u : 1u;
    }
    ext_cfg_request_action(Z8_NF_SAVE_FACEPRIO);
}

ENROLL_WIRE_SECTION void ext_cfg_apply_face_trigger_mode(uint32_t trigger_mode) {
    if (trigger_mode >= Z8_ENROLL_TRIG_COUNT) trigger_mode = Z8_ENROLL_TRIG_MANUAL;
    z8_ai_ui_ensure_init();
    volatile Z8AiUiState *ui = z8_ai_ui_state();
    __atomic_store_n(&ui->enroll_trigger_mode, trigger_mode, __ATOMIC_RELEASE);
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (ctx) {
        ctx->fp_cfg.reserved[2] = (uint8_t)trigger_mode;
    }
    ext_cfg_request_action(Z8_NF_SAVE_FACEPRIO);
}

void ext_cfg_apply_face_gal_op(uint32_t op, uint32_t slot) {
    if (op == Z8_GAL_OP_NONE || slot >= Z8_ENROLL_MAX_UI_PERSONS) return;
    z8_ai_ui_ensure_init();
    volatile Z8AiUiState *ui = z8_ai_ui_state();
    __atomic_store_n(&ui->pending_gal_arg, slot, __ATOMIC_RELEASE);
    __atomic_store_n(&ui->pending_gal_op, op, __ATOMIC_RELEASE);
    ext_cfg_request_action(Z8_NF_SAVE_FACEGAL);
}

void ext_cfg_apply_af_opt(uint32_t master_on, uint32_t preset, uint32_t pol_feat_mask,
                          uint32_t b1_feat_mask, uint32_t wave2_on) {
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (!ctx) return;
    uint64_t old = __atomic_load_n(&ctx->af_request, __ATOMIC_ACQUIRE);
    uint32_t v = af_pack(master_on, preset, pol_feat_mask, b1_feat_mask, wave2_on);
    uint64_t next = af_edit(old, af_mode(), v);
    __atomic_store_n(&ctx->af_request, next, __ATOMIC_RELEASE);
    if ((uint32_t)next != (uint32_t)old) ext_cfg_request_action(Z8_NF_SAVE_AFOPT);
}

void ext_cfg_apply_af_c2(uint32_t c2_hd_mode, uint32_t bird_model_mode) {
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (!ctx) return;
    if (c2_hd_mode >= Z8_AF_C2_COUNT) c2_hd_mode = Z8_AF_C2_AUTO;
    if (bird_model_mode >= Z8_AF_BIRD_MDL_COUNT) bird_model_mode = Z8_AF_BIRD_MDL_BALANCED;
    if (bird_model_mode == Z8_AF_BIRD_MDL_RADAR && c2_hd_mode == Z8_AF_C2_OFF) {
        if (ctx->af_cfg.bird_model_mode == Z8_AF_BIRD_MDL_RADAR) {
            /* User explicitly turned Core 2 HD Off -> step Bird Main Model safely back to Balanced */
            bird_model_mode = Z8_AF_BIRD_MDL_BALANCED;
        } else {
            /* User turned Bird Radar On while Core 2 HD was Off -> auto-enable On (Auto) */
            c2_hd_mode = Z8_AF_C2_AUTO;
        }
    }
    int bird_changed = (ctx->af_cfg.bird_model_mode != (uint8_t)bird_model_mode) ? 1 : 0;
    ctx->af_cfg.c2_hd_mode      = (uint8_t)c2_hd_mode;
    ctx->af_cfg.bird_model_mode = (uint8_t)bird_model_mode;
    ext_cfg_publish_c2_word(c2_hd_mode, bird_model_mode, 1, bird_changed);
    ext_cfg_request_action(Z8_NF_SAVE_AFOPT);
}

void ext_cfg_follow_subject(uint32_t on) {
    ExtCfgCtx *ctx = cfg_ctx_get(0);
    if (!ctx) return;
    uint32_t manual = (uint32_t)__atomic_load_n(&ctx->af_request, __ATOMIC_ACQUIRE);
    if (!manual) return;
    __atomic_store_n(&ctx->af_request, (manual & ~AF_LINK) | (on ? AF_LINK : 0u), __ATOMIC_RELEASE);
    ext_cfg_request_action(Z8_NF_SAVE_AFOPT);
}

void ext_cfg_apply_c64_limit(uint32_t limit) {
    if (limit != 9u && limit != 32u && limit != 64u) limit = 64u;
    hw_set_c64_limit(limit);
    ext_cfg_request_action(Z8_NF_ACT_C64_SYNC);
}

void ext_cfg_apply_c64_hide_c20(uint32_t on) {
    hw_set_c64_hide_c20(on ? 1u : 0u, 1);
    ext_cfg_request_action(Z8_NF_ACT_C64_SYNC);
}

uint32_t ext_cfg_list_c64_slots(ExtC64SlotSummary *out, uint32_t cap) {
    uint32_t lim = __atomic_load_n(&z8_nf_ctrl()->c64_limit, __ATOMIC_ACQUIRE);
    if (lim < 9u || lim > 64u) lim = 64u;
    uint32_t found = 0u;
    for (uint32_t bank = 0u; bank < 2u; ++bank) {
        for (uint32_t slot = 9u; slot < lim; ++slot) {
            uint32_t idx = bank * 64u + slot;
            const uint8_t *rec = hw_slot_rec(idx);
            if (!hw_slot_rec_valid(idx, rec)) continue;
            if (out && found < cap) {
                ExtC64SlotSummary *e = &out[found];
                e->idx = (uint8_t)idx;
                e->bank = (uint8_t)bank;
                e->slot_num = (uint8_t)(slot + 1u);
                uint32_t ptype = (uint32_t)rec[0x120] | ((uint32_t)rec[0x121] << 8u);
                e->is_fc = (ptype == 0x20u) ? 1u : 0u;
                uint32_t n = 0u;
                for (; n < 20u; ++n) {
                    uint8_t ch = rec[0x10u + n];
                    if (ch == 0u) break;
                    e->name[n] = (ch >= 0x20u && ch <= 0x7eu) ? (char)ch : ' ';
                }
                while (n > 0u && e->name[n - 1u] == ' ') --n;
                e->name[n] = '\0';
            }
            ++found;
        }
    }
    return found;
}

int ext_cfg_delete_c64_slot(uint32_t idx) {
    if (idx >= SC_SLOTS || (idx % 64u) < 9u) return 0;
    uint32_t sel = sc_selector_of(idx);
    uint32_t ok = SLOTS_DELETE_FN(sel);
    if (!ok) return 0;
    uint32_t used = ext_cfg_list_c64_slots(NULL, 0u);
    __atomic_store_n(&z8_nf_ctrl()->c64_used_slots, used, __ATOMIC_RELEASE);
    ext_cfg_request_action(Z8_NF_ACT_C64_SYNC);
    return 1;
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
