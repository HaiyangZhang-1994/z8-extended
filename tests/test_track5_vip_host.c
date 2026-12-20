/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 — Track 5 Comprehensive Host Verification Suite (ASan+UBSan & TSan)
 *
 * Covers:
 *   1. Full 1..8 VIPs x (1..4 manual + 0..4 shadow slots) GalleryV2 + Z8FaceVault
 *      (both 156x156 P0FaceVault156 and 64x64 Z8FaceVault) V3 -> V4 and V3 -> V5
 *      auto-migration: 100% migration success, 0x9 = 0, GalleryV2 CRC32 100%,
 *      Z8FaceVault raw bytes SHA-256 bit-for-bit zero change.
 *   2. Fault injection: corrupt/flat thumbnails, empty slots, single-slot inference
 *      failure, all-core-failed VIP fallback, vault CRC mismatch, and 4-reader
 *      concurrent TSan stress during live atomic migrations.
 *   3. Tier 1 (Motion-only anti-spoof): 0 false blue boxes, 0 false gallery/torso
 *      writes, 100% SCHED_BOOST (boost_gids[0] = active_gid).
 *   4. Tier 2 (Genuine fast recovery): 100% recovery to blue_box_authorized = 1
 *      within 1 valid dual-model probe cycle.
 *   5. Tier 3 (Same-template dual-model supplement & shadow enrollment gate):
 *      100% cross-template-split impostor rejection across all (i != j) slot pairs,
 *      100% genuine same-template acceptance across both p0_enroll_plan.c and
 *      z8_face_geom_v2.c (manual + shadow adaptive bank).
 */
#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p0_enroll_plan.h"
#include "p0_reid_fsm.h"
#include "p0_vault_auto_migrate.h"
#include "z8_ai_ui_abi.h"
#include "z8_face_geom_v2.h"
#include "z8_face_vault.h"

/* Host-test linkage hooks expected by z8_face_geom_v2.c and z8_face_vault.c */
uint32_t z8_ai_crc32_buf(const uint8_t *buf, uint32_t len) {
    return p0_vault_crc32(buf, len);
}

void z8_face_insp_release_heap_buf(void) {
    /* Host no-op */
}

#ifdef TRACK5_TEST_PURE_FACE_FSM
/* Pure-face standalone FSM symbols from p0_reid_fsm.c */
#define T5_FSM_INIT(ctx, cfg)  p0_reid_fsm_init((ctx), (cfg))
#define T5_FSM_STEP(ctx, i, o) p0_reid_fsm_step((ctx), (i), (o))
#define T5_FSM_NAME            "p0_reid_fsm.c (pure-face)"
#else
#define T5_FSM_INIT(ctx, cfg)  p0_reid_fsm_init((ctx), (cfg))
#define T5_FSM_STEP(ctx, i, o) p0_reid_fsm_step((ctx), (i), (o))
#define T5_FSM_NAME            "p0_reid_body_fsm.c (multimodal)"
#endif

/* ============================================================================
 * 1. Built-in FIPS 180-4 SHA-256 (Zero external dependencies)
 * ============================================================================ */

typedef struct {
    uint32_t h[8];
    uint64_t bits;
    uint8_t  buf[64];
    size_t   len;
} T5Sha256Ctx;

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffaU,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static void sha256_block(T5Sha256Ctx *c, const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], bb = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + k_sha256_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & bb) ^ (a & cc) ^ (bb & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = bb; bb = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += bb; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f;  c->h[6] += g;  c->h[7] += h;
}

static void sha256_hex(const void *data, size_t len, char out_hex[65]) {
    T5Sha256Ctx c;
    c.h[0] = 0x6a09e667u; c.h[1] = 0xbb67ae85u; c.h[2] = 0x3c6ef372u; c.h[3] = 0xa54ff53au;
    c.h[4] = 0x510e527fu; c.h[5] = 0x9b05688cu; c.h[6] = 0x1f83d9abu; c.h[7] = 0x5be0cd19u;
    c.bits = 0ULL;
    c.len  = 0u;
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0u) {
        size_t take = 64u - c.len;
        if (take > len) take = len;
        memcpy(c.buf + c.len, p, take);
        c.len += take;
        p += take;
        len -= take;
        c.bits += (uint64_t)take * 8ULL;
        if (c.len == 64u) {
            sha256_block(&c, c.buf);
            c.len = 0u;
        }
    }
    c.buf[c.len++] = 0x80u;
    if (c.len > 56u) {
        while (c.len < 64u) c.buf[c.len++] = 0u;
        sha256_block(&c, c.buf);
        c.len = 0u;
    }
    while (c.len < 56u) c.buf[c.len++] = 0u;
    for (int i = 0; i < 8; ++i) {
        c.buf[56 + i] = (uint8_t)(c.bits >> (56 - i * 8));
    }
    sha256_block(&c, c.buf);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            out_hex[i * 8 + j] = hex[(c.h[i] >> (28 - j * 4)) & 0xFu];
        }
    }
    out_hex[64] = '\0';
}

/* ============================================================================
 * 2. Synthetic Deterministic Thumbnails & Model-Versioned Embeddings
 * ============================================================================ */

#define FP_FACENP_V3  UINT32_C(0x33564E46) /* 'FNV3' */
#define FP_FACENP_V4  UINT32_C(0x34564E46) /* 'FNV4' */
#define FP_FACENP_V5  UINT32_C(0x35564E46) /* 'FNV5' */
#define FP_A1A_V1     UINT32_C(0x31413141) /* 'A1A1' */
#define FP_LAND5_V1   UINT32_C(0x31354E4C) /* 'LN51' */

static uint32_t xorshift32(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void fill_thumb_pattern(uint16_t *px, uint32_t w, uint32_t h, uint32_t vip, uint32_t slot) {
    uint32_t seed = UINT32_C(0xA5A50001) ^ ((vip + 1u) * 7919u) ^ ((slot + 1u) * 104729u);
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint32_t r = (x * 31u / w + vip * 3u) & 31u;
            uint32_t g = (y * 63u / h + slot * 7u) & 63u;
            uint32_t b = ((xorshift32(&seed) >> 16) ^ (x + y)) & 31u;
            px[y * w + x] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
}

/* Deterministic unit-norm Q7 embedding derived strictly from thumbnail pixels + model_fp.
 * Distinct model_fp (V3 / V4 / V5) produce orthogonal embedding spaces, just like real upgrades! */
static void compute_model_embed_from_thumb(
    const uint16_t *px,
    uint32_t        w,
    uint32_t        h,
    uint32_t        model_fp,
    uint32_t        dim,
    int8_t         *out_emb
) {
    /* Hash thumbnail pixels into a deterministic per-image digest */
    uint32_t h0 = UINT32_C(0x811C9DC5) ^ model_fp;
    uint32_t total = w * h;
    uint32_t step = (total > 512u) ? (total / 512u) : 1u;
    for (uint32_t i = 0u; i < total; i += step) {
        h0 ^= (uint32_t)px[i];
        h0 *= UINT32_C(0x01000193);
    }
    double vec[128];
    double sum2 = 0.0;
    uint32_t st = h0 ? h0 : 1u;
    for (uint32_t d = 0u; d < dim; ++d) {
        uint32_t r = xorshift32(&st);
        double v = ((double)(int32_t)(r & 0xFFFFu) - 32768.0) / 32768.0;
        vec[d] = v;
        sum2 += v * v;
    }
    double inv = 127.0 / sqrt(sum2 > 1e-9 ? sum2 : 1.0);
    for (uint32_t d = 0u; d < dim; ++d) {
        int32_t q = (int32_t)llround(vec[d] * inv);
        if (q > 127) q = 127;
        if (q < -127) q = -127;
        out_emb[d] = (int8_t)q;
    }
}

typedef struct {
    int fail_enable;
    uint32_t fail_person;
    uint32_t fail_slot;
    int fail_return_zero_norm; /* If 1, return rc=0 with all-zero vector to test norm2 guard */
    uint32_t calls;
} MockExtractCtx;

static int mock_extract_cb(
    void                   *user_ctx,
    const uint16_t         *thumb_rgb565,
    uint32_t                thumb_w,
    uint32_t                thumb_h,
    const Z8FaceSampleMeta *meta,
    uint32_t                person_idx,
    uint32_t                sample_slot,
    uint32_t                target_facenp_fp,
    uint32_t                target_embed_dim,
    int8_t                 *out_embed
) {
    (void)meta;
    MockExtractCtx *mc = (MockExtractCtx *)user_ctx;
    if (mc) {
        __atomic_fetch_add(&mc->calls, 1u, __ATOMIC_RELAXED);
        if (mc->fail_enable &&
            person_idx == mc->fail_person &&
            sample_slot == mc->fail_slot) {
            if (mc->fail_return_zero_norm) {
                memset(out_embed, 0, target_embed_dim);
                return 0; /* Must be caught by norm2 guard! */
            }
            return -7; /* Simulated NPU/inference error */
        }
    }
    compute_model_embed_from_thumb(thumb_rgb565, thumb_w, thumb_h,
                                   target_facenp_fp, target_embed_dim, out_embed);
    return 0;
}

/* ============================================================================
 * 3. Global Metrics Struct (for JSON report output)
 * ============================================================================ */

typedef struct {
    /* Migration metrics */
    uint32_t mig_v156_cases_run;
    uint32_t mig_v156_cases_passed;
    uint32_t mig_v64_cases_run;
    uint32_t mig_v64_cases_passed;
    uint32_t mig_pre_0x9_total;
    uint32_t mig_post_0x9_total;
    uint32_t mig_crc32_checks;
    uint32_t mig_crc32_passed;
    uint32_t mig_vault_sha256_checks;
    uint32_t mig_vault_sha256_matched;
    char     sample_v156_sha256_before[65];
    char     sample_v156_sha256_after[65];
    char     sample_v64_sha256_before[65];
    char     sample_v64_sha256_after[65];
    /* Fault injection + concurrent TSan stress */
    uint32_t fault_cases_passed;
    uint64_t conc_total_reads;
    uint32_t conc_migrations_published;
    uint32_t conc_crc_failures;
    uint32_t conc_torn_reads;
    /* Tier 1 */
    uint32_t tier1_scenarios;
    uint32_t tier1_unprobed_frames;
    uint32_t tier1_sched_boost_hits;
    uint32_t tier1_false_blue_boxes;
    uint32_t tier1_false_gallery_writes;
    uint32_t tier1_impostors_revoked;
    /* Tier 2 */
    uint32_t tier2_scenarios;
    uint32_t tier2_recovered_1probe;
    uint32_t tier2_max_recovery_probes;
    /* Tier 3 */
    uint32_t tier3_split_impostor_enroll_cases;
    uint32_t tier3_split_impostor_enroll_rejected;
    uint32_t tier3_split_impostor_shadow_cases;
    uint32_t tier3_split_impostor_shadow_rejected;
    uint32_t tier3_genuine_same_tmpl_cases;
    uint32_t tier3_genuine_same_tmpl_accepted;
} Track5Metrics;

static Track5Metrics g_m;

/* ============================================================================
 * 4. Suite 1: Full 1..8 VIPs x (1..4 Manual + 0..4 Shadow) V3 -> V4 & V3 -> V5
 * ============================================================================ */

static void populate_v3_gallery_and_v156(
    uint32_t         n_vips,
    Z8FaceGalleryV2 *gal,
    P0FaceVault156  *v156
) {
    z8_face_gallery_v2_init(gal, 128u, FP_FACENP_V3);
    p0_vault156_init(v156);

    uint16_t *thumb = (uint16_t *)malloc(P0_VAULT156_PIXELS * sizeof(uint16_t));
    assert(thumb != NULL);

    for (uint32_t p = 0u; p < n_vips; ++p) {
        /* Vary manual templates 1..4 and shadow slots 0..4 across VIPs */
        uint32_t n_manual = 1u + (p % 4u);
        uint32_t n_shadow = (p + 1u) % 5u; /* 1,2,3,4,0,1,2,3 */
        for (uint32_t s = 0u; s < n_manual; ++s) {
            fill_thumb_pattern(thumb, P0_VAULT156_W, P0_VAULT156_H, p, s);
            Z8FaceSampleMeta meta;
            memset(&meta, 0, sizeof(meta));
            meta.valid       = 1u;
            meta.source      = (uint8_t)s;
            meta.focus_flags = Z8_FSF_HW_EYE_LOCK | Z8_FSF_LAND5_OK | Z8_FSF_OCCL_PASS |
                               Z8_FSF_HAS_FACENP | Z8_FSF_HAS_A1A | Z8_FSF_MANUAL_CAP;
            meta.sharpness   = 120u;
            meta.face_px     = 156u;
            meta.yaw_deg     = (s == 1u) ? -25 : ((s == 2u) ? 25 : 0);
            assert(p0_vault156_record_sample(v156, p, s, &meta, thumb) == 1);

            int8_t emb_v3[128], emb_a1a[128];
            compute_model_embed_from_thumb(thumb, P0_VAULT156_W, P0_VAULT156_H, FP_FACENP_V3, 128u, emb_v3);
            compute_model_embed_from_thumb(thumb, P0_VAULT156_W, P0_VAULT156_H, FP_A1A_V1,    128u, emb_a1a);
            uint8_t pose_idx = (uint8_t)(s | ((s == 0u) ? Z8_FACE_TAG_FRONTAL_BIT : 0u));
            assert(z8_face_gallery_v2_upsert_dual(gal, p, emb_v3, emb_a1a, NULL, pose_idx) == 1);
        }
        for (uint32_t r = 0u; r < n_shadow; ++r) {
            uint32_t s = 4u + r;
            fill_thumb_pattern(thumb, P0_VAULT156_W, P0_VAULT156_H, p, s);
            Z8FaceSampleMeta meta;
            memset(&meta, 0, sizeof(meta));
            meta.valid       = 1u;
            meta.source      = Z8_FSRC_AUTO_LEARN;
            meta.focus_flags = Z8_FSF_LAND5_OK | Z8_FSF_OCCL_PASS | Z8_FSF_HAS_FACENP | Z8_FSF_HAS_A1A;
            meta.sharpness   = 95u;
            meta.face_px     = 156u;
            assert(p0_vault156_record_sample(v156, p, s, &meta, thumb) == 1);

            int8_t emb_v3[128], emb_a1a[128];
            compute_model_embed_from_thumb(thumb, P0_VAULT156_W, P0_VAULT156_H, FP_FACENP_V3, 128u, emb_v3);
            compute_model_embed_from_thumb(thumb, P0_VAULT156_W, P0_VAULT156_H, FP_A1A_V1,    128u, emb_a1a);
            assert(z8_face_gallery_v2_upsert_adaptive(gal, p, emb_v3, emb_a1a) > 0);
        }
    }
    /* Keep gal->reserved[2] == 0 so it authentically represents a legacy V3 gallery
     * that triggers exact 0x9 (Z8_FACE_BAUDIT_LEGACY_UNBOUND | Z8_FACE_BAUDIT_FN_MISMATCH)! */
    gal->model_fingerprint = FP_FACENP_V3;
    z8_face_gallery_v2_seal_crc(gal);
    assert(z8_face_gallery_v2_verify_crc(gal) == 1);
    free(thumb);
}

static void populate_v3_gallery_and_v64(
    uint32_t         n_vips,
    Z8FaceGalleryV2 *gal,
    Z8FaceVault     *v64
) {
    z8_face_gallery_v2_init(gal, 128u, FP_FACENP_V3);
    z8_face_vault_init(v64);
    uint16_t thumb[Z8_FACE_THUMB_PIXELS];

    for (uint32_t p = 0u; p < n_vips; ++p) {
        uint32_t n_manual = 1u + (p % 4u);
        uint32_t n_shadow = (p + 2u) % 5u;
        for (uint32_t s = 0u; s < n_manual; ++s) {
            fill_thumb_pattern(thumb, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, p, s);
            Z8FaceSampleMeta meta;
            memset(&meta, 0, sizeof(meta));
            meta.valid       = 1u;
            meta.source      = (uint8_t)s;
            meta.focus_flags = Z8_FSF_HW_EYE_LOCK | Z8_FSF_LAND5_OK | Z8_FSF_OCCL_PASS |
                               Z8_FSF_HAS_FACENP | Z8_FSF_HAS_A1A | Z8_FSF_MANUAL_CAP;
            meta.sharpness   = 110u;
            meta.face_px     = 96u;
            assert(z8_face_vault_record_sample(v64, p, s, &meta, thumb) == 1);

            int8_t emb_v3[128], emb_a1a[128];
            compute_model_embed_from_thumb(thumb, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, FP_FACENP_V3, 128u, emb_v3);
            compute_model_embed_from_thumb(thumb, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, FP_A1A_V1,    128u, emb_a1a);
            uint8_t pose_idx = (uint8_t)(s | ((s == 0u) ? Z8_FACE_TAG_FRONTAL_BIT : 0u));
            assert(z8_face_gallery_v2_upsert_dual(gal, p, emb_v3, emb_a1a, NULL, pose_idx) == 1);
        }
        for (uint32_t r = 0u; r < n_shadow; ++r) {
            uint32_t s = 4u + r;
            fill_thumb_pattern(thumb, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, p, s);
            Z8FaceSampleMeta meta;
            memset(&meta, 0, sizeof(meta));
            meta.valid       = 1u;
            meta.source      = Z8_FSRC_AUTO_LEARN;
            meta.focus_flags = Z8_FSF_LAND5_OK | Z8_FSF_OCCL_PASS | Z8_FSF_HAS_FACENP | Z8_FSF_HAS_A1A;
            meta.sharpness   = 90u;
            meta.face_px     = 84u;
            assert(z8_face_vault_record_sample(v64, p, s, &meta, thumb) == 1);

            int8_t emb_v3[128], emb_a1a[128];
            compute_model_embed_from_thumb(thumb, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, FP_FACENP_V3, 128u, emb_v3);
            compute_model_embed_from_thumb(thumb, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, FP_A1A_V1,    128u, emb_a1a);
            assert(z8_face_gallery_v2_upsert_adaptive(gal, p, emb_v3, emb_a1a) > 0);
        }
    }
    gal->model_fingerprint = FP_FACENP_V3;
    z8_face_gallery_v2_seal_crc(gal);
}

static void verify_migrated_embeddings_match(
    const Z8FaceGalleryV2    *gal,
    const P0VaultReadOnlyView *vr,
    uint32_t                  target_fp
) {
    for (uint32_t p = 0u; p < gal->person_count; ++p) {
        if (!gal->persons[p].enabled) continue;
        /* Verify 0x9 completely eliminated */
        z8_face_bundle_audit_t ba;
        z8_face_gallery_v2_audit_bundle(gal, p, target_fp, FP_A1A_V1, FP_LAND5_V1, &ba);
        assert(ba.fn_match == 1u);
        assert(ba.a1a_match == 1u);
        assert(ba.land5_match == 1u);
        assert(ba.trusted_for_enroll == 1u);
        assert(ba.status_flags == 0u);

        /* Verify every manual and shadow template matches the NEW model embedding (>= 0.99 Q15)
         * and A1A templates remain 100% preserved! */
        for (uint32_t s = 0u; s < 8u; ++s) {
            const uint16_t *px = NULL;
            uint32_t w = 0u, h = 0u;
            uint8_t valid = 0u;
            if (vr->kind == P0_VAULT_SRC_156) {
                valid = vr->v156->entries[p][s].meta.valid;
                px = vr->v156->entries[p][s].rgb565;
                w = P0_VAULT156_W; h = P0_VAULT156_H;
            } else {
                valid = vr->v64->entries[p][s].meta.valid;
                px = vr->v64->entries[p][s].rgb565;
                w = Z8_FACE_THUMB_W; h = Z8_FACE_THUMB_H;
            }
            if (!valid) continue;

            int8_t q_new[128], q_a1a[128];
            compute_model_embed_from_thumb(px, w, h, target_fp, 128u, q_new);
            compute_model_embed_from_thumb(px, w, h, FP_A1A_V1, 128u, q_a1a);

            int32_t s_fn = z8_face_gallery_v2_score_person_backend(
                gal, p, q_new, Z8_FACE_TAG_BACKEND_FACENP, NULL);
            int32_t s_a1 = z8_face_gallery_v2_score_person_backend(
                gal, p, q_a1a, Z8_FACE_TAG_BACKEND_A1A, NULL);
            assert(s_fn >= 32400); /* >= 0.988 Q15 exact match to re-extracted vector */
            assert(s_a1 >= 32400); /* A1A preserved bit-for-bit */
        }
    }
}

static void test_suite1_vault_auto_migrate_matrix(void) {
    printf("[Suite 1] Full 1..8 VIPs x (1..4 manual + 0..4 shadow) V3 -> V4 & V3 -> V5 Auto-Migration\n");

    Z8FaceGalleryV2 *gal_v3  = (Z8FaceGalleryV2 *)malloc(sizeof(Z8FaceGalleryV2));
    Z8FaceGalleryV2 *gal_out = (Z8FaceGalleryV2 *)malloc(sizeof(Z8FaceGalleryV2));
    P0FaceVault156  *v156    = (P0FaceVault156  *)malloc(sizeof(P0FaceVault156));
    Z8FaceVault     *v64     = (Z8FaceVault     *)malloc(sizeof(Z8FaceVault));
    assert(gal_v3 && gal_out && v156 && v64);

    const uint32_t targets[2] = { FP_FACENP_V4, FP_FACENP_V5 };

    /* 1A: 156x156 P0FaceVault156 across 1..8 VIPs x {V4, V5} */
    for (uint32_t n_vips = 1u; n_vips <= 8u; ++n_vips) {
        populate_v3_gallery_and_v156(n_vips, gal_v3, v156);
        char sha_before[65], sha_after[65];
        sha256_hex(v156, sizeof(*v156), sha_before);

        for (uint32_t ti = 0u; ti < 2u; ++ti) {
            uint32_t tgt_fp = targets[ti];
            /* Prove exact 0x9 invalidation BEFORE migration! */
            for (uint32_t p = 0u; p < n_vips; ++p) {
                z8_face_bundle_audit_t ba_pre;
                z8_face_gallery_v2_audit_bundle(gal_v3, p, tgt_fp, FP_A1A_V1, FP_LAND5_V1, &ba_pre);
                assert(ba_pre.status_flags == 0x9u);
                assert(ba_pre.fn_match == 0u);
                assert(ba_pre.trusted_for_enroll == 0u);
            }
            assert(p0_vault_auto_migrate_needed(gal_v3, tgt_fp, FP_A1A_V1, FP_LAND5_V1, 128u) == 1);

            P0VaultMigrateCfg mcfg;
            memset(&mcfg, 0, sizeof(mcfg));
            mcfg.target_facenp_fp     = tgt_fp;
            mcfg.target_a1a_fp        = FP_A1A_V1;
            mcfg.target_land5_fp      = FP_LAND5_V1;
            mcfg.target_embed_dim     = 128u;
            mcfg.migrate_shadow_slots = 1u;

            MockExtractCtx mc;
            memset(&mc, 0, sizeof(mc));
            P0VaultMigrateReport rep;
            int rc = p0_vault_auto_migrate_from_vault156(
                gal_v3, v156, &mcfg, mock_extract_cb, &mc, gal_out, &rep);

            g_m.mig_v156_cases_run++;
            g_m.mig_pre_0x9_total += rep.pre_audit_0x9_count;
            g_m.mig_post_0x9_total += rep.post_audit_0x9_count;
            assert(rc == P0_MIG_OK);
            assert(rep.vips_migrated == n_vips);
            assert(rep.vips_failed == 0u);
            assert(rep.pre_audit_0x9_count == n_vips);
            assert(rep.post_audit_0x9_count == 0u);
            assert(rep.post_crc_valid == 1u);
            assert(gal_out->model_fingerprint == tgt_fp);
            assert(z8_face_gallery_v2_verify_crc(gal_out) == 1);
            g_m.mig_crc32_checks++;
            g_m.mig_crc32_passed++;

            /* Verify SHA-256 of 156x156 vault is bit-for-bit UNCHANGED */
            sha256_hex(v156, sizeof(*v156), sha_after);
            g_m.mig_vault_sha256_checks++;
            assert(strcmp(sha_before, sha_after) == 0);
            g_m.mig_vault_sha256_matched++;
            if (n_vips == 8u && tgt_fp == FP_FACENP_V5) {
                memcpy(g_m.sample_v156_sha256_before, sha_before, 65u);
                memcpy(g_m.sample_v156_sha256_after,  sha_after,  65u);
            }

            P0VaultReadOnlyView vr;
            p0_vault_view_from_v156(v156, &vr);
            verify_migrated_embeddings_match(gal_out, &vr, tgt_fp);

            /* Idempotency check */
            assert(p0_vault_auto_migrate_needed(gal_out, tgt_fp, FP_A1A_V1, FP_LAND5_V1, 128u) == 0);
            P0VaultMigrateReport rep2;
            Z8FaceGalleryV2 gal_idem;
            int rc2 = p0_vault_auto_migrate_from_vault156(
                gal_out, v156, &mcfg, mock_extract_cb, &mc, &gal_idem, &rep2);
            assert(rc2 == P0_MIG_ALREADY_CURRENT);
            g_m.mig_v156_cases_passed++;
        }
    }

    /* 1B: 64x64 Z8FaceVault across 1..8 VIPs x {V4, V5} */
    for (uint32_t n_vips = 1u; n_vips <= 8u; ++n_vips) {
        populate_v3_gallery_and_v64(n_vips, gal_v3, v64);
        char sha_before[65], sha_after[65];
        sha256_hex(v64, sizeof(*v64), sha_before);

        for (uint32_t ti = 0u; ti < 2u; ++ti) {
            uint32_t tgt_fp = targets[ti];
            P0VaultMigrateCfg mcfg;
            memset(&mcfg, 0, sizeof(mcfg));
            mcfg.target_facenp_fp     = tgt_fp;
            mcfg.target_a1a_fp        = FP_A1A_V1;
            mcfg.target_land5_fp      = FP_LAND5_V1;
            mcfg.target_embed_dim     = 128u;
            mcfg.migrate_shadow_slots = 1u;

            MockExtractCtx mc;
            memset(&mc, 0, sizeof(mc));
            P0VaultMigrateReport rep;
            int rc = p0_vault_auto_migrate_from_vault64(
                gal_v3, v64, &mcfg, mock_extract_cb, &mc, gal_out, &rep);

            g_m.mig_v64_cases_run++;
            g_m.mig_pre_0x9_total += rep.pre_audit_0x9_count;
            g_m.mig_post_0x9_total += rep.post_audit_0x9_count;
            assert(rc == P0_MIG_OK);
            assert(rep.vips_migrated == n_vips);
            assert(rep.post_audit_0x9_count == 0u);
            assert(z8_face_gallery_v2_verify_crc(gal_out) == 1);
            g_m.mig_crc32_checks++;
            g_m.mig_crc32_passed++;

            sha256_hex(v64, sizeof(*v64), sha_after);
            g_m.mig_vault_sha256_checks++;
            assert(strcmp(sha_before, sha_after) == 0);
            g_m.mig_vault_sha256_matched++;
            if (n_vips == 8u && tgt_fp == FP_FACENP_V5) {
                memcpy(g_m.sample_v64_sha256_before, sha_before, 65u);
                memcpy(g_m.sample_v64_sha256_after,  sha_after,  65u);
            }

            P0VaultReadOnlyView vr;
            p0_vault_view_from_v64(v64, &vr);
            verify_migrated_embeddings_match(gal_out, &vr, tgt_fp);
            g_m.mig_v64_cases_passed++;
        }
    }

    free(gal_v3);
    free(gal_out);
    free(v156);
    free(v64);
    printf("  [PASS] 156x156 (%u/%u) + 64x64 (%u/%u) | pre_0x9=%u -> post_0x9=%u | CRC32=%u/%u | SHA256=%u/%u\n",
           g_m.mig_v156_cases_passed, g_m.mig_v156_cases_run,
           g_m.mig_v64_cases_passed, g_m.mig_v64_cases_run,
           g_m.mig_pre_0x9_total, g_m.mig_post_0x9_total,
           g_m.mig_crc32_passed, g_m.mig_crc32_checks,
           g_m.mig_vault_sha256_matched, g_m.mig_vault_sha256_checks);
}

/* ============================================================================
 * 5. Suite 2: Fault Injection + 4-Thread Concurrent Reader TSan Stress
 * ============================================================================ */

typedef struct {
    P0GalleryAtomicStore *store;
    uint32_t              reader_id;
    int                  *stop_flag;
    uint64_t              reads_done;
    uint32_t              crc_fails;
    uint32_t              torn_reads;
} ReaderThreadArg;

static void *concurrent_reader_thread(void *arg) {
    ReaderThreadArg *ra = (ReaderThreadArg *)arg;
    while (__atomic_load_n(ra->stop_flag, __ATOMIC_ACQUIRE) == 0) {
        const Z8FaceGalleryV2 *g = p0_gal_store_reader_acquire(ra->store, ra->reader_id);
        assert(g != NULL);
        if (!z8_face_gallery_v2_verify_crc(g)) {
            ra->crc_fails++;
        }
        /* Consistency invariant: model_fingerprint must be one of V3, V4, V5,
         * and person_count must always be 8 (never half-written or zeroed!) */
        uint32_t fp = g->model_fingerprint;
        if ((fp != FP_FACENP_V3 && fp != FP_FACENP_V4 && fp != FP_FACENP_V5) ||
            g->person_count != 8u || g->embed_dim != 128u) {
            ra->torn_reads++;
        }
        /* Perform a real matching read across all 8 VIPs while holding hazard pin */
        int8_t dummy_q[128];
        for (int i = 0; i < 128; ++i) dummy_q[i] = (int8_t)((i & 1) ? 11 : -11);
        z8_face_v2_match_t m;
        z8_face_gallery_v2_match_backend(g, dummy_q, Z8_FACE_TAG_BACKEND_FACENP, 18022, 2621, &m);
        p0_gal_store_reader_release(ra->store, ra->reader_id);
        ra->reads_done++;
    }
    return NULL;
}

static void test_suite2_fault_injection_and_tsan_concurrency(void) {
    printf("[Suite 2] Fault Injection (Corrupt/Empty/Infer-Fail/Vault-CRC) + 4-Reader TSan Stress\n");

    Z8FaceGalleryV2 *gal_v3  = (Z8FaceGalleryV2 *)malloc(sizeof(Z8FaceGalleryV2));
    Z8FaceGalleryV2 *gal_out = (Z8FaceGalleryV2 *)malloc(sizeof(Z8FaceGalleryV2));
    P0FaceVault156  *v156    = (P0FaceVault156  *)malloc(sizeof(P0FaceVault156));
    assert(gal_v3 && gal_out && v156);

    P0VaultMigrateCfg mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.target_facenp_fp     = FP_FACENP_V4;
    mcfg.target_a1a_fp        = FP_A1A_V1;
    mcfg.target_land5_fp      = FP_LAND5_V1;
    mcfg.target_embed_dim     = 128u;
    mcfg.migrate_shadow_slots = 1u;

    /* Fault A: Corrupt/flat pixel buffer on VIP 2 core slot 1 + empty vault slot on VIP 3 shadow slot 4 */
    populate_v3_gallery_and_v156(6u, gal_v3, v156);
    memset(v156->entries[2][1].rgb565, 0x00, sizeof(v156->entries[2][1].rgb565)); /* Flat all-zero corrupt */
    v156->entries[3][4].meta.valid = 0u; /* Missing/empty shadow slot */
    p0_vault156_seal_crc(v156);
    char sha_a0[65], sha_a1[65];
    sha256_hex(v156, sizeof(*v156), sha_a0);

    MockExtractCtx mc;
    memset(&mc, 0, sizeof(mc));
    P0VaultMigrateReport rep;
    int rc = p0_vault_auto_migrate_from_vault156(gal_v3, v156, &mcfg, mock_extract_cb, &mc, gal_out, &rep);
    assert(rc == P0_MIG_PARTIAL);
    assert(rep.core_slots_corrupt == 1u);
    assert(rep.shadow_slots_corrupt == 1u);
    assert(rep.vips_migrated == 6u);
    assert(rep.post_audit_0x9_count == 0u);
    assert(z8_face_gallery_v2_verify_crc(gal_out) == 1);
    sha256_hex(v156, sizeof(*v156), sha_a1);
    assert(strcmp(sha_a0, sha_a1) == 0);
    g_m.fault_cases_passed++;

    /* Fault B: Single-slot inference error + degenerate zero-norm output on another slot */
    populate_v3_gallery_and_v156(5u, gal_v3, v156);
    memset(&mc, 0, sizeof(mc));
    mc.fail_enable = 1;
    mc.fail_person = 1u;
    mc.fail_slot   = 1u; /* VIP 1 has 2 core slots (0,1); slot 1 fails, slot 0 succeeds */
    rc = p0_vault_auto_migrate_from_vault156(gal_v3, v156, &mcfg, mock_extract_cb, &mc, gal_out, &rep);
    assert(rc == P0_MIG_PARTIAL);
    assert(rep.core_slots_infer_failed == 1u);
    assert((rep.vip_flags[1] & (P0_MIG_VIP_OK | P0_MIG_VIP_SLOT_FAULT)) ==
           (P0_MIG_VIP_OK | P0_MIG_VIP_SLOT_FAULT));
    assert(rep.vips_migrated == 5u);
    assert(z8_face_gallery_v2_verify_crc(gal_out) == 1);
    g_m.fault_cases_passed++;

    mc.fail_return_zero_norm = 1; /* Returns rc=0 with all-zero embedding -> norm2 guard catches it! */
    rc = p0_vault_auto_migrate_from_vault156(gal_v3, v156, &mcfg, mock_extract_cb, &mc, gal_out, &rep);
    assert(rc == P0_MIG_PARTIAL);
    assert(rep.core_slots_infer_failed == 1u);
    assert(z8_face_gallery_v2_verify_crc(gal_out) == 1);
    g_m.fault_cases_passed++;

    /* Fault C: Sole core slot of VIP 0 fails inference -> VIP 0 NOT stamped V4, keeps A1A fallback, VIP 1..3 OK */
    populate_v3_gallery_and_v156(4u, gal_v3, v156);
    memset(&mc, 0, sizeof(mc));
    mc.fail_enable = 1;
    mc.fail_person = 0u;
    mc.fail_slot   = 0u; /* VIP 0 only has core slot 0! */
    rc = p0_vault_auto_migrate_from_vault156(gal_v3, v156, &mcfg, mock_extract_cb, &mc, gal_out, &rep);
    assert(rc == P0_MIG_PARTIAL);
    assert(rep.vips_failed == 1u);
    assert(rep.vips_migrated == 3u);
    assert((rep.vip_flags[0] & P0_MIG_VIP_NO_CORE) != 0u);
    assert(z8_face_gallery_v2_person_has_backend(gal_out, 0u, Z8_FACE_TAG_BACKEND_A1A) == 1);
    assert(z8_face_gallery_v2_person_has_backend(gal_out, 0u, Z8_FACE_TAG_BACKEND_FACENP) == 0);
    z8_face_bundle_audit_t ba0, ba1;
    z8_face_gallery_v2_audit_bundle(gal_out, 0u, FP_FACENP_V4, FP_A1A_V1, FP_LAND5_V1, &ba0);
    z8_face_gallery_v2_audit_bundle(gal_out, 1u, FP_FACENP_V4, FP_A1A_V1, FP_LAND5_V1, &ba1);
    assert(ba0.fn_match == 0u); /* Not falsely stamped! */
    assert(ba1.fn_match == 1u && ba1.status_flags == 0u);
    assert(z8_face_gallery_v2_verify_crc(gal_out) == 1);
    g_m.fault_cases_passed++;

    /* Fault D: Vault CRC mismatch fail-closed vs partial-allow */
    populate_v3_gallery_and_v156(4u, gal_v3, v156);
    v156->hdr.crc32 ^= 0xDEADBEEFu; /* Corrupt vault CRC */
    memset(&mc, 0, sizeof(mc));
    mcfg.allow_partial_on_vault_crc = 0u;
    rc = p0_vault_auto_migrate_from_vault156(gal_v3, v156, &mcfg, mock_extract_cb, &mc, gal_out, &rep);
    assert(rc == P0_MIG_ERR_VAULT_CRC);
    assert(rep.vault_crc_valid == 0u);
    mcfg.allow_partial_on_vault_crc = 1u;
    rc = p0_vault_auto_migrate_from_vault156(gal_v3, v156, &mcfg, mock_extract_cb, &mc, gal_out, &rep);
    assert(rc == P0_MIG_PARTIAL);
    assert(z8_face_gallery_v2_verify_crc(gal_out) == 1);
    mcfg.allow_partial_on_vault_crc = 0u;
    g_m.fault_cases_passed++;

    /* Fault E: 4-Reader Concurrent TSan Stress during 30 Live Atomic Migrations */
    populate_v3_gallery_and_v156(8u, gal_v3, v156);
    char sha_c0[65], sha_c1[65];
    sha256_hex(v156, sizeof(*v156), sha_c0);

    Z8FaceGalleryV2 *slot_pool = (Z8FaceGalleryV2 *)malloc(6u * sizeof(Z8FaceGalleryV2));
    assert(slot_pool != NULL);
    P0GalleryAtomicStore store;
    assert(p0_gal_store_init(&store, slot_pool, 6u, gal_v3) == 1);

    int stop_flag = 0;
    pthread_t tids[4];
    ReaderThreadArg rargs[4];
    for (uint32_t r = 0u; r < 4u; ++r) {
        memset(&rargs[r], 0, sizeof(rargs[r]));
        rargs[r].store     = &store;
        rargs[r].reader_id = r;
        rargs[r].stop_flag = &stop_flag;
        assert(pthread_create(&tids[r], NULL, concurrent_reader_thread, &rargs[r]) == 0);
    }

    P0VaultReadOnlyView vr;
    p0_vault_view_from_v156(v156, &vr);
    const uint32_t cycle_fps[3] = { FP_FACENP_V4, FP_FACENP_V5, FP_FACENP_V3 };
    uint32_t pub_ok = 0u;
    for (uint32_t iter = 0u; iter < 30u; ++iter) {
        P0VaultMigrateCfg c;
        memset(&c, 0, sizeof(c));
        c.target_facenp_fp     = cycle_fps[iter % 3u];
        c.target_a1a_fp        = FP_A1A_V1;
        c.target_land5_fp      = FP_LAND5_V1;
        c.target_embed_dim     = 128u;
        c.migrate_shadow_slots = 1u;
        memset(&mc, 0, sizeof(mc));
        int mrc = p0_vault_auto_migrate_store(&store, &vr, &c, mock_extract_cb, &mc, &rep);
        assert(mrc == P0_MIG_OK);
        assert(rep.post_audit_0x9_count == 0u);
        assert(rep.post_crc_valid == 1u);
        pub_ok++;
        sched_yield();
    }

    __atomic_store_n(&stop_flag, 1, __ATOMIC_RELEASE);
    uint64_t total_reads = 0ULL;
    uint32_t total_crc_fails = 0u, total_torn = 0u;
    for (uint32_t r = 0u; r < 4u; ++r) {
        assert(pthread_join(tids[r], NULL) == 0);
        total_reads     += rargs[r].reads_done;
        total_crc_fails += rargs[r].crc_fails;
        total_torn      += rargs[r].torn_reads;
    }

    sha256_hex(v156, sizeof(*v156), sha_c1);
    assert(strcmp(sha_c0, sha_c1) == 0);
    assert(total_reads > 1000ULL);
    assert(total_crc_fails == 0u);
    assert(total_torn == 0u);
    assert(p0_gal_store_publish_seq(&store) == 1u + pub_ok);
    g_m.fault_cases_passed++;
    g_m.conc_total_reads = total_reads;
    g_m.conc_migrations_published = pub_ok;
    g_m.conc_crc_failures = total_crc_fails;
    g_m.conc_torn_reads = total_torn;

    free(slot_pool);
    free(gal_v3);
    free(gal_out);
    free(v156);
    printf("  [PASS] %u fault cases + concurrent stress: %llu reads, %u live migrations, crc_fail=%u, torn=%u\n",
           g_m.fault_cases_passed, (unsigned long long)total_reads, pub_ok, total_crc_fails, total_torn);
}

/* ============================================================================
 * 6. Suite 3: Tier 1 (Motion-Only Anti-Spoof) & Tier 2 (1-Probe Fast Recovery)
 * ============================================================================ */

static p0_face_obs_t make_face(
    int32_t gid, uint16_t gen16, int16_t cx, int16_t cy, int16_t cv_wh, uint16_t lv_wh,
    uint8_t has_probe, uint32_t fid, uint64_t ts_us,
    int8_t person, int16_t fn_sim, int16_t a1a_sim, int16_t fused_sim,
    uint8_t a1a_checked, uint8_t a1a_vetoed
) {
    p0_face_obs_t f;
    memset(&f, 0, sizeof(f));
    f.gid           = gid;
    f.gen16         = gen16;
    f.cv_cx         = cx;
    f.cv_cy         = cy;
    f.cv_w          = cv_wh;
    f.cv_h          = cv_wh;
    f.lv_w          = lv_wh;
    f.lv_h          = lv_wh;
    f.iod_lv_px     = (uint16_t)(lv_wh / 3u);
    f.has_probe     = has_probe;
    f.probe_fid     = fid;
    f.probe_ts_us   = ts_us;
    f.top_person    = person;
    f.prio_rank     = (person >= 0) ? (uint8_t)person : 255u;
    f.fn_sim_q15    = fn_sim;
    f.a1a_sim_q15   = a1a_sim;
    f.fused_sim_q15 = fused_sim;
    f.second_sim_q15 = P0_REID_SIM_INVALID;
    f.a1a_checked   = a1a_checked;
    f.a1a_vetoed    = a1a_vetoed;
    f.has_5pt_align = 1u;
    return f;
}

static void lock_vip0_initially(p0_reid_fsm_ctx_t *ctx, uint32_t *fid, uint64_t *ts_us, uint16_t lv_wh) {
    p0_reid_cfg_t cfg;
    p0_reid_cfg_default(&cfg);
    cfg.allow_kin_reassoc = 1u;
    T5_FSM_INIT(ctx, &cfg);

    p0_tick_out_t out;
    /* Lock VIP 0 cleanly via 2 valid dual-model probes */
    for (int k = 0; k < 2; ++k) {
        (*fid)++;
        *ts_us += 33333ULL;
        p0_face_obs_t f = make_face(
            1, 10, 192, 128, 36, lv_wh, 1u, *fid, *ts_us,
            0, 24000, 25000, 24500, 1u, 0u);
        p0_tick_in_t in;
        memset(&in, 0, sizeof(in));
        in.now_us     = *ts_us;
        in.frame_id   = *fid;
        in.lv_frame_w = 1024u;
        in.cv_frame_w = 384u;
        in.face_count = 1u;
        in.faces      = &f;
        T5_FSM_STEP(ctx, &in, &out);
    }
    assert(out.state == P0_STATE_LOCKED);
    assert(out.active_gid == 1);
    assert(out.active_person == 0);
    assert(out.blue_box_authorized == 1u);
}

static void test_suite3_tier1_and_tier2_fsm_matrix(void) {
    printf("[Suite 3] Tier 1 (Motion-Only Anti-Spoof) & Tier 2 (1-Probe Fast Recovery) [%s]\n", T5_FSM_NAME);

    /* ---------- TIER 1 ADVERSARIAL MATRIX ----------
     * 32 scenarios: {Normal 96px, Small 48px} x {coast_frames 1, 3, 6, 10} x
     *               {4 impostor probe types: A1A-veto, deep-neg, wrong-VIP, FN-only-then-A1A-low}
     */
    const uint16_t lv_sizes[2]   = { 96u, 48u };
    const uint32_t coast_lens[4] = { 1u, 3u, 6u, 10u };

    for (uint32_t si = 0u; si < 2u; ++si) {
        for (uint32_t ci = 0u; ci < 4u; ++ci) {
            for (uint32_t mode = 0u; mode < 4u; ++mode) {
                p0_reid_fsm_ctx_t ctx;
                uint32_t fid = 100u;
                uint64_t ts  = 1000000ULL;
                lock_vip0_initially(&ctx, &fid, &ts, lv_sizes[si]);

                /* VIP leaves / turns away for coast_lens[ci] frames -> P0_STATE_COASTING */
                p0_tick_out_t out;
                for (uint32_t c = 0u; c < coast_lens[ci]; ++c) {
                    fid++; ts += 33333ULL;
                    p0_tick_in_t in;
                    memset(&in, 0, sizeof(in));
                    in.now_us = ts; in.frame_id = fid;
                    in.lv_frame_w = 1024u; in.cv_frame_w = 384u;
                    T5_FSM_STEP(&ctx, &in, &out);
                    assert(out.state == P0_STATE_COASTING);
                    assert(out.blue_box_authorized == 0u);
                }

                /* Impostor (gid=2, unprobed: has_probe=0, fresh_n=0) enters kinematic radius! */
                int8_t body_emb[64];
                uint8_t cloth[20];
                memset(body_emb, 16, sizeof(body_emb));
                memset(cloth, 42, sizeof(cloth));
                uint32_t tpl_updates_before = ctx.telem_body_tpl_updates;

                for (uint32_t uf = 0u; uf < 5u; ++uf) {
                    fid++; ts += 33333ULL;
                    p0_face_obs_t imp = make_face(
                        2, 20, (int16_t)(192 + (int16_t)uf), 128, 36, lv_sizes[si],
                        0u /* UNPROBED! */, 0u, 0ULL, -1,
                        P0_REID_SIM_INVALID, P0_REID_SIM_INVALID, P0_REID_SIM_INVALID, 0u, 0u);
                    p0_body_obs_t bobs;
                    memset(&bobs, 0, sizeof(bobs));
                    bobs.gid = 2; bobs.gen16 = 20; bobs.body_lv_h = 180u;
                    bobs.cv_cx = imp.cv_cx; bobs.cv_cy = imp.cv_cy; bobs.cv_w = 36; bobs.cv_h = 36;
                    bobs.has_body_probe = 1u; bobs.body_sim_q15 = 24000;
                    bobs.emb_q7 = body_emb; bobs.cloth_sig = cloth;

                    p0_tick_in_t in;
                    memset(&in, 0, sizeof(in));
                    in.now_us = ts; in.frame_id = fid;
                    in.lv_frame_w = 1024u; in.cv_frame_w = 384u;
                    in.face_count = 1u; in.faces = &imp;
                    in.body_count = 1u; in.bodies = &bobs;
                    T5_FSM_STEP(&ctx, &in, &out);

                    g_m.tier1_unprobed_frames++;
                    /* TIER 1 HARD INVARIANTS:
                     *   1. Tracking kept (active_gid == 2)
                     *   2. 100% P0_OUT_FLAG_SCHED_BOOST with boost_gids[0] == 2
                     *   3. blue_box_authorized == 0 (ZERO false blue boxes!)
                     *   4. ZERO gallery/torso writes! */
                    assert(out.state == P0_STATE_LOCKED);
                    assert(out.active_gid == 2);
                    assert((out.out_flags & P0_OUT_FLAG_SCHED_BOOST) != 0u);
                    assert((out.out_flags & P0_OUT_FLAG_KIN_UNVERIFIED) != 0u);
                    assert(out.boost_gids[0] == 2);
                    g_m.tier1_sched_boost_hits++;
                    if (out.blue_box_authorized != 0u) g_m.tier1_false_blue_boxes++;
                    assert(out.blue_box_authorized == 0u);
                    if ((out.out_flags & P0_OUT_FLAG_BODY_TPL_UPDATED) != 0u ||
                        ctx.telem_body_tpl_updates != tpl_updates_before) {
                        g_m.tier1_false_gallery_writes++;
                    }
                    assert((out.out_flags & P0_OUT_FLAG_BODY_TPL_UPDATED) == 0u);
                    assert(ctx.telem_body_tpl_updates == tpl_updates_before);
                }

                /* Now HD probe arrives for the impostor -> MUST reject with 0 false blue boxes! */
                fid++; ts += 33333ULL;
                p0_face_obs_t imp_probe;
                if (mode == 0u) {
                    /* A1A vetoed impostor */
                    imp_probe = make_face(2, 20, 196, 128, 36, lv_sizes[si], 1u, fid, ts,
                                          0, 19000, 4000, 11000, 1u, 1u);
                } else if (mode == 1u) {
                    /* Dual-model deep negative impostor */
                    imp_probe = make_face(2, 20, 196, 128, 36, lv_sizes[si], 1u, fid, ts,
                                          -1, 3000, 2500, 2800, 1u, 0u);
                } else if (mode == 2u) {
                    /* Wrong VIP (matches VIP 1 instead of active VIP 0) */
                    imp_probe = make_face(2, 20, 196, 128, 36, lv_sizes[si], 1u, fid, ts,
                                          1, 22000, 22000, 22000, 1u, 0u);
                } else {
                    /* Single-model FN-high without A1A -> MUST NOT authorize blue box!
                     * Then A1A arrives low -> immediately revoked! */
                    p0_face_obs_t partial = make_face(2, 20, 196, 128, 36, lv_sizes[si], 1u, fid, ts,
                                                      0, 21000, P0_REID_SIM_INVALID, 21000, 0u, 0u);
                    p0_tick_in_t pin;
                    memset(&pin, 0, sizeof(pin));
                    pin.now_us = ts; pin.frame_id = fid;
                    pin.lv_frame_w = 1024u; pin.cv_frame_w = 384u;
                    pin.face_count = 1u; pin.faces = &partial;
                    T5_FSM_STEP(&ctx, &pin, &out);
                    assert(out.blue_box_authorized == 0u);
                    assert((out.out_flags & P0_OUT_FLAG_SCHED_BOOST) != 0u);
                    assert(out.boost_gids[0] == 2);

                    fid++; ts += 33333ULL;
                    imp_probe = make_face(2, 20, 196, 128, 36, lv_sizes[si], 1u, fid, ts,
                                          0, 19000, 6000, 12000, 1u, 0u);
                }

                p0_tick_in_t in2;
                memset(&in2, 0, sizeof(in2));
                in2.now_us = ts; in2.frame_id = fid;
                in2.lv_frame_w = 1024u; in2.cv_frame_w = 384u;
                in2.face_count = 1u; in2.faces = &imp_probe;
                T5_FSM_STEP(&ctx, &in2, &out);
                assert(out.blue_box_authorized == 0u);
                assert((out.out_flags & P0_OUT_FLAG_REVOKED) != 0u);
                assert(out.state == P0_STATE_UNLOCKED);
                g_m.tier1_impostors_revoked++;
                g_m.tier1_scenarios++;
            }
        }
    }

    /* ---------- TIER 2 GENUINE FAST RECOVERY MATRIX ----------
     * 16 scenarios: {Normal 96px, Small 48px} x {coast 1, 4, 8, 12} x
     *               {path A: kin_reassoc unprobed -> 1 dual probe, path B: direct COASTING -> 1 dual probe}
     */
    const uint32_t t2_coasts[4] = { 1u, 4u, 8u, 12u };
    for (uint32_t si = 0u; si < 2u; ++si) {
        for (uint32_t ci = 0u; ci < 4u; ++ci) {
            for (uint32_t path = 0u; path < 2u; ++path) {
                p0_reid_fsm_ctx_t ctx;
                uint32_t fid = 200u;
                uint64_t ts  = 2000000ULL;
                lock_vip0_initially(&ctx, &fid, &ts, lv_sizes[si]);

                p0_tick_out_t out;
                for (uint32_t c = 0u; c < t2_coasts[ci]; ++c) {
                    fid++; ts += 33333ULL;
                    p0_tick_in_t in;
                    memset(&in, 0, sizeof(in));
                    in.now_us = ts; in.frame_id = fid;
                    in.lv_frame_w = 1024u; in.cv_frame_w = 384u;
                    T5_FSM_STEP(&ctx, &in, &out);
                    assert(out.state == P0_STATE_COASTING);
                    assert(out.blue_box_authorized == 0u);
                }

                if (path == 0u) {
                    /* First enter via motion-only kinematic reassoc (unprobed) */
                    fid++; ts += 33333ULL;
                    p0_face_obs_t unp = make_face(
                        3, 30, 193, 129, 36, lv_sizes[si], 0u, 0u, 0ULL, -1,
                        P0_REID_SIM_INVALID, P0_REID_SIM_INVALID, P0_REID_SIM_INVALID, 0u, 0u);
                    p0_tick_in_t in;
                    memset(&in, 0, sizeof(in));
                    in.now_us = ts; in.frame_id = fid;
                    in.lv_frame_w = 1024u; in.cv_frame_w = 384u;
                    in.face_count = 1u; in.faces = &unp;
                    T5_FSM_STEP(&ctx, &in, &out);
                    assert(out.active_gid == 3);
                    assert(out.blue_box_authorized == 0u);
                    assert((out.out_flags & P0_OUT_FLAG_SCHED_BOOST) != 0u);
                    assert(out.boost_gids[0] == 3);
                }

                /* Genuine VIP returns to valid angle -> 1 SINGLE valid dual-model probe cycle! */
                fid++; ts += 33333ULL;
                p0_face_obs_t vip_ret = make_face(
                    3, 30, 194, 129, 36, lv_sizes[si], 1u, fid, ts,
                    0, 22500, 23000, 22800, 1u, 0u);
                p0_tick_in_t in;
                memset(&in, 0, sizeof(in));
                in.now_us = ts; in.frame_id = fid;
                in.lv_frame_w = 1024u; in.cv_frame_w = 384u;
                in.face_count = 1u; in.faces = &vip_ret;
                T5_FSM_STEP(&ctx, &in, &out);

                g_m.tier2_scenarios++;
                assert(out.state == P0_STATE_LOCKED);
                assert(out.active_gid == 3);
                assert(out.active_person == 0);
                assert(out.blue_box_authorized == 1u);
                assert((out.out_flags & P0_OUT_FLAG_KIN_UNVERIFIED) == 0u);
                g_m.tier2_recovered_1probe++;
                if (1u > g_m.tier2_max_recovery_probes) g_m.tier2_max_recovery_probes = 1u;
            }
        }
    }

    printf("  [PASS] Tier 1: %u scenarios (%u unprobed frames), SCHED_BOOST=%u/%u, false_blue=%u, false_writes=%u, revoked=%u/%u\n",
           g_m.tier1_scenarios, g_m.tier1_unprobed_frames,
           g_m.tier1_sched_boost_hits, g_m.tier1_unprobed_frames,
           g_m.tier1_false_blue_boxes, g_m.tier1_false_gallery_writes,
           g_m.tier1_impostors_revoked, g_m.tier1_scenarios);
    printf("  [PASS] Tier 2: %u/%u genuine VIP returns recovered blue_box_authorized=1 in <= %u probe cycle\n",
           g_m.tier2_recovered_1probe, g_m.tier2_scenarios, g_m.tier2_max_recovery_probes);
}

/* ============================================================================
 * 7. Suite 4: Tier 3 (Same-Template Dual-Model Supplement & Shadow Gate)
 * ============================================================================ */

/* Construct mutually orthogonal 128-D Q7 basis vectors:
 * block_id in 0..15 occupies 8 disjoint coordinates [block_id*8 .. block_id*8 + 7]
 * with +/- 45 -> norm^2 = 8 * 45^2 = 16200 (perfectly centered in [8000, 26000]),
 * exact cosine = 1.0 (32767) with self and exact 0.0 (0) with any other block_id! */
static void make_ortho_vec(uint32_t block_id, int8_t out[128]) {
    memset(out, 0, 128u);
    uint32_t base = (block_id % 16u) * 8u;
    for (uint32_t k = 0u; k < 8u; ++k) {
        out[base + k] = (k & 1u) ? 45 : -45;
    }
}

/* Construct a vector with controlled cosine `cos_target` against block `b_hi` and
 * orthogonal remainder on `b_orth` (so cosine vs b_hi is exact, vs all other blocks is 0). */
static void make_mixed_vec(uint32_t b_hi, double cos_target, uint32_t b_orth, int8_t out[128]) {
    memset(out, 0, 128u);
    double s_orth = sqrt(1.0 - cos_target * cos_target);
    int32_t a = (int32_t)llround(45.0 * cos_target);
    int32_t b = (int32_t)llround(45.0 * s_orth);
    uint32_t base_a = (b_hi % 16u) * 8u;
    uint32_t base_b = (b_orth % 16u) * 8u;
    for (uint32_t k = 0u; k < 8u; ++k) {
        int8_t sgn = (k & 1u) ? 1 : -1;
        out[base_a + k] = (int8_t)(a * sgn);
        out[base_b + k] = (int8_t)(b * sgn);
    }
}

static void test_suite4_tier3_same_template_dual_gate(void) {
    printf("[Suite 4] Tier 3 Same-Template Dual-Model Gate (p0_enroll_plan.c + z8_face_geom_v2.c)\n");

    /* Build a VIP 0 with 4 distinct orthogonal templates (pose slots 0, 1, 2, 3)
     * AND VIP 1 with 1 orthogonal template (block 4) in BOTH P0GalleryLite and Z8FaceGalleryV2! */
    P0GalleryLite *glite = (P0GalleryLite *)malloc(sizeof(P0GalleryLite));
    Z8FaceGalleryV2 *gv2 = (Z8FaceGalleryV2 *)malloc(sizeof(Z8FaceGalleryV2));
    Z8FaceVault *vault   = (Z8FaceVault *)malloc(sizeof(Z8FaceVault));
    P0EnrollSession *sess = (P0EnrollSession *)malloc(sizeof(P0EnrollSession));
    assert(glite && gv2 && vault && sess);

    p0_gallery_init(glite, 128u, FP_FACENP_V4);
    z8_face_gallery_v2_init(gv2, 128u, FP_FACENP_V4);
    z8_face_vault_init(vault);

    /* VIP 0: 3 manual templates (slots 0, 1, 2) in glite so slot 3 is free for supplement test,
     * and 4 manual templates (slots 0, 1, 2, 3) in gv2 for full 12-pair cross-split shadow test! */
    for (uint32_t s = 0u; s < 4u; ++s) {
        int8_t fn_t[128], a1a_t[128];
        make_ortho_vec(s, fn_t);
        make_ortho_vec(s, a1a_t);
        if (s < 3u) {
            assert(p0_gallery_upsert_dual(glite, 0u, (uint8_t)s, fn_t, a1a_t, "VIP 1") == 1);
            uint16_t th[Z8_FACE_THUMB_PIXELS];
            fill_thumb_pattern(th, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, 0u, s);
            Z8FaceSampleMeta m;
            memset(&m, 0, sizeof(m));
            m.valid = 1u; m.source = (uint8_t)s; m.sharpness = 120u; m.face_px = 96u;
            assert(z8_face_vault_record_sample(vault, 0u, s, &m, th) == 1);
        }
        uint8_t ptag = (uint8_t)(s | ((s == 0u) ? Z8_FACE_TAG_FRONTAL_BIT : 0u));
        assert(z8_face_gallery_v2_upsert_dual(gv2, 0u, fn_t, a1a_t, NULL, ptag) == 1);
    }
    /* VIP 1 on disjoint orthogonal block 5 */
    {
        int8_t fn_v1[128], a1a_v1[128];
        make_ortho_vec(5u, fn_v1);
        make_ortho_vec(5u, a1a_v1);
        assert(p0_gallery_upsert_dual(glite, 1u, 0u, fn_v1, a1a_v1, "VIP 2") == 1);
        assert(z8_face_gallery_v2_upsert_dual(gv2, 1u, fn_v1, a1a_v1, NULL, Z8_FACE_TAG_FRONTAL_BIT) == 1);
    }
    z8_face_gallery_v2_stamp_bundle(gv2, 0u, FP_FACENP_V4, FP_A1A_V1, FP_LAND5_V1);
    z8_face_gallery_v2_stamp_bundle(gv2, 1u, FP_FACENP_V4, FP_A1A_V1, FP_LAND5_V1);
    z8_face_gallery_v2_seal_crc(gv2);

    const double attack_scores[3] = { 0.60, 0.78, 0.96 };
    uint16_t dummy_th[Z8_FACE_THUMB_PIXELS];
    fill_thumb_pattern(dummy_th, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H, 7u, 0u);

    /* 4A: Adversarial Cross-Template-Split Impostors on p0_enroll_plan.c
     * Every ordered pair (fn_slot != a1a_slot) across {0,1,2} x 3 score levels = 18 cases,
     * tested in BOTH auto-detect new-entry mode AND explicit target-VIP supplement mode! */
    for (uint32_t fn_s = 0u; fn_s < 3u; ++fn_s) {
        for (uint32_t a1_s = 0u; a1_s < 3u; ++a1_s) {
            if (fn_s == a1_s) continue;
            for (uint32_t si = 0u; si < 3u; ++si) {
                int8_t q_fn[128], q_a1a[128];
                make_mixed_vec(fn_s, attack_scores[si], 10u, q_fn);
                make_mixed_vec(a1_s, attack_scores[si], 11u, q_a1a);

                /* 1) Direct dual-model match MUST return -2 (REJECT!) */
                int32_t sim = 999;
                P0MatchDetail det;
                int32_t m = p0_dual_model_match(glite, q_fn, 128u, q_a1a,
                                                P0_PEND_MASK_BOTH, &sim, &det);
                g_m.tier3_split_impostor_enroll_cases++;
                assert(det.fn_person == 0);   /* Single-model FN DID match VIP 0! */
                assert(det.a1a_person == 0);  /* Single-model A1A DID match VIP 0! */
                assert(m == -2);              /* Tier-3 same-template gate REJECTED! */
                assert(det.result == -2);
                assert(sim == 0);

                /* 2) Full auto-detect session MUST reject with PBF_DUP_CONFLICT (0 writes!) */
                uint32_t gen_before = glite->gen;
                uint32_t crc_before = glite->crc32;
                p0_enroll_session_begin(sess, (uint32_t)P0_SRC_PHOTO_CAPTURE, -1, glite, vault);
                uint32_t rc_auto = p0_enroll_session_on_extracted(
                    sess, glite, vault, q_fn, 128u, q_a1a, P0_PEND_MASK_BOTH,
                    FP_FACENP_V4, 0u, 15, 120u, 96u, 10u, 25u, dummy_th);
                assert(rc_auto == PBF_DUP_CONFLICT);
                assert(sess->phase == P0_SESS_ERROR);
                assert(glite->gen == gen_before && glite->crc32 == crc_before);

                /* 3) Full explicit target VIP 0 supplement session MUST reject with PBF_WRONG_VIP! */
                p0_enroll_session_begin(sess, (uint32_t)P0_SRC_PHOTO_CAPTURE, 0, glite, vault);
                uint32_t rc_exp = p0_enroll_session_on_extracted(
                    sess, glite, vault, q_fn, 128u, q_a1a, P0_PEND_MASK_BOTH,
                    FP_FACENP_V4, 0u, 15, 120u, 96u, 10u, 25u, dummy_th);
                assert(rc_exp == PBF_WRONG_VIP);
                assert(sess->phase == P0_SESS_ERROR);
                assert(glite->gen == gen_before && glite->crc32 == crc_before);

                g_m.tier3_split_impostor_enroll_rejected++;
            }
        }
    }

    /* 4B: Adversarial Cross-Template-Split Impostors on z8_face_geom_v2.c (ALL 12 pairs i != j in 0..3 x 3 levels = 36 cases)
     * Explicitly includes the classic prompt case: FACENP >= 0.55 only on template #1, A1A >= 0.55 only on template #3! */
    for (uint32_t fn_s = 0u; fn_s < 4u; ++fn_s) {
        for (uint32_t a1_s = 0u; a1_s < 4u; ++a1_s) {
            if (fn_s == a1_s) continue;
            for (uint32_t si = 0u; si < 3u; ++si) {
                int8_t q_fn[128], q_a1a[128];
                make_mixed_vec(fn_s, attack_scores[si], 12u, q_fn);
                make_mixed_vec(a1_s, attack_scores[si], 13u, q_a1a);

                uint32_t gv2_crc_before = gv2->crc32;
                z8_face_v2_same_tmpl_t st;
                g_m.tier3_split_impostor_shadow_cases++;

                /* Verify same-template check rejects */
                int ok = z8_face_gallery_v2_verify_same_template_dual(
                    gv2, 0u, q_fn, q_a1a, P0_DUP_THRESH_Q15, P0_DUP_THRESH_Q15, 0, &st);
                assert(ok == 0 && st.passed == 0u);

                /* Verify dual matcher rejects with -2 */
                int32_t dm = z8_face_gallery_v2_match_dual_same_template(
                    gv2, q_fn, q_a1a, P0_DUP_THRESH_Q15, P0_DUP_MARGIN_Q15, 0, &st);
                assert(dm == -2);

                /* Verify gated shadow adaptive enrollment REJECTS with 0 gallery mutations! */
                int up = z8_face_gallery_v2_upsert_adaptive_gated(
                    gv2, 0u, q_fn, q_a1a, P0_DUP_THRESH_Q15, P0_DUP_THRESH_Q15, P0_DUP_MARGIN_Q15, &st);
                assert(up == 0);
                assert(z8_face_gallery_v2_adaptive_angle_count(gv2, 0u) == 0u);
                assert(gv2->crc32 == gv2_crc_before);
                g_m.tier3_split_impostor_shadow_rejected++;
            }
        }
    }

    /* 4C: Genuine Same-Template Dual-Model Samples (ALL slots 0..3 x 3 score levels)
     * MUST be 100% accepted in BOTH p0_enroll_plan.c AND z8_face_geom_v2.c! */
    for (uint32_t s = 0u; s < 4u; ++s) {
        for (uint32_t si = 0u; si < 3u; ++si) {
            int8_t q_fn[128], q_a1a[128];
            make_mixed_vec(s, attack_scores[si], 14u, q_fn);
            make_mixed_vec(s, attack_scores[si], 15u, q_a1a);

            g_m.tier3_genuine_same_tmpl_cases++;

            /* Check Z8FaceGalleryV2 same-template gate & gated shadow upsert */
            z8_face_v2_same_tmpl_t st;
            int ok = z8_face_gallery_v2_verify_same_template_dual(
                gv2, 0u, q_fn, q_a1a, P0_DUP_THRESH_Q15, P0_DUP_THRESH_Q15, 0, &st);
            assert(ok == 1 && st.passed == 1u && st.matched_slot == (int32_t)s);

            int32_t dm = z8_face_gallery_v2_match_dual_same_template(
                gv2, q_fn, q_a1a, P0_DUP_THRESH_Q15, P0_DUP_MARGIN_Q15, 0, &st);
            assert(dm == 0 && st.matched_slot == (int32_t)s);

            if (si == 1u) {
                int up = z8_face_gallery_v2_upsert_adaptive_gated(
                    gv2, 0u, q_fn, q_a1a, P0_DUP_THRESH_Q15, P0_DUP_THRESH_Q15, P0_DUP_MARGIN_Q15, &st);
                assert(up > 0);
                assert(z8_face_gallery_v2_verify_crc(gv2) == 1);
            }

            /* Check p0_enroll_plan.c for slots 0..2 present in glite */
            if (s < 3u) {
                int32_t sim = 0;
                P0MatchDetail det;
                int32_t m = p0_dual_model_match(glite, q_fn, 128u, q_a1a,
                                                P0_PEND_MASK_BOTH, &sim, &det);
                assert(m == 0 && det.result == 0 && sim >= P0_DUP_THRESH_Q15);

                /* On final slot s==2, si==2, commit genuine supplement into free slot 3! */
                if (s == 2u && si == 2u) {
                    p0_enroll_session_begin(sess, (uint32_t)P0_SRC_PHOTO_CAPTURE, -1, glite, vault);
                    uint32_t rc_e = p0_enroll_session_on_extracted(
                        sess, glite, vault, q_fn, 128u, q_a1a, P0_PEND_MASK_BOTH,
                        FP_FACENP_V4, 0u, 0, 130u, 96u, 8u, 28u, dummy_th);
                    assert(rc_e == PBF_OK);
                    assert(sess->phase == P0_SESS_CONFIRM_AUTO_SUPP);
                    assert(sess->plan.assigned_vip == 0 && sess->plan.pose_slot == 3u);
                    uint32_t rc_c = p0_enroll_session_confirm(sess, glite, vault, 1);
                    assert(rc_c == PBF_OK && sess->phase == P0_SESS_DONE);
                    assert(glite->persons[0].core_count == 4u);
                    assert(p0_gallery_verify_crc(glite) == 1);
                }
            }

            g_m.tier3_genuine_same_tmpl_accepted++;
        }
    }

    assert(z8_face_gallery_v2_adaptive_angle_count(gv2, 0u) == 4u);

    free(glite);
    free(gv2);
    free(vault);
    free(sess);
    printf("  [PASS] Tier 3: enroll split-impostor rejected=%u/%u | shadow split-impostor rejected=%u/%u | genuine same-tmpl accepted=%u/%u\n",
           g_m.tier3_split_impostor_enroll_rejected, g_m.tier3_split_impostor_enroll_cases,
           g_m.tier3_split_impostor_shadow_rejected, g_m.tier3_split_impostor_shadow_cases,
           g_m.tier3_genuine_same_tmpl_accepted, g_m.tier3_genuine_same_tmpl_cases);
}

/* ============================================================================
 * 8. Main & Optional JSON Metrics Output
 * ============================================================================ */

static void write_metrics_json(const char *path) {
    FILE *fp = fopen(path, "w");
    assert(fp != NULL);
    fprintf(fp,
        "{\n"
        "  \"fsm_impl\": \"%s\",\n"
        "  \"migration\": {\n"
        "    \"v156_cases_run\": %u,\n"
        "    \"v156_cases_passed\": %u,\n"
        "    \"v64_cases_run\": %u,\n"
        "    \"v64_cases_passed\": %u,\n"
        "    \"pre_audit_0x9_total\": %u,\n"
        "    \"post_audit_0x9_total\": %u,\n"
        "    \"crc32_checks\": %u,\n"
        "    \"crc32_passed\": %u,\n"
        "    \"vault_sha256_checks\": %u,\n"
        "    \"vault_sha256_matched\": %u,\n"
        "    \"sample_8vip_v156_sha256_before\": \"%s\",\n"
        "    \"sample_8vip_v156_sha256_after\": \"%s\",\n"
        "    \"sample_8vip_v64_sha256_before\": \"%s\",\n"
        "    \"sample_8vip_v64_sha256_after\": \"%s\"\n"
        "  },\n"
        "  \"fault_and_concurrency\": {\n"
        "    \"fault_cases_passed\": %u,\n"
        "    \"concurrent_total_reads\": %llu,\n"
        "    \"concurrent_migrations_published\": %u,\n"
        "    \"concurrent_crc_failures\": %u,\n"
        "    \"concurrent_torn_reads\": %u\n"
        "  },\n"
        "  \"tier1_motion_anti_spoof\": {\n"
        "    \"scenarios\": %u,\n"
        "    \"unprobed_frames\": %u,\n"
        "    \"sched_boost_hits\": %u,\n"
        "    \"false_blue_boxes\": %u,\n"
        "    \"false_gallery_writes\": %u,\n"
        "    \"impostors_revoked\": %u\n"
        "  },\n"
        "  \"tier2_genuine_fast_recovery\": {\n"
        "    \"scenarios\": %u,\n"
        "    \"recovered_within_1_probe\": %u,\n"
        "    \"max_recovery_probes\": %u\n"
        "  },\n"
        "  \"tier3_same_template_dual_gate\": {\n"
        "    \"enroll_split_impostor_cases\": %u,\n"
        "    \"enroll_split_impostor_rejected\": %u,\n"
        "    \"shadow_split_impostor_cases\": %u,\n"
        "    \"shadow_split_impostor_rejected\": %u,\n"
        "    \"genuine_same_tmpl_cases\": %u,\n"
        "    \"genuine_same_tmpl_accepted\": %u\n"
        "  }\n"
        "}\n",
        T5_FSM_NAME,
        g_m.mig_v156_cases_run, g_m.mig_v156_cases_passed,
        g_m.mig_v64_cases_run, g_m.mig_v64_cases_passed,
        g_m.mig_pre_0x9_total, g_m.mig_post_0x9_total,
        g_m.mig_crc32_checks, g_m.mig_crc32_passed,
        g_m.mig_vault_sha256_checks, g_m.mig_vault_sha256_matched,
        g_m.sample_v156_sha256_before, g_m.sample_v156_sha256_after,
        g_m.sample_v64_sha256_before, g_m.sample_v64_sha256_after,
        g_m.fault_cases_passed,
        (unsigned long long)g_m.conc_total_reads,
        g_m.conc_migrations_published,
        g_m.conc_crc_failures,
        g_m.conc_torn_reads,
        g_m.tier1_scenarios, g_m.tier1_unprobed_frames, g_m.tier1_sched_boost_hits,
        g_m.tier1_false_blue_boxes, g_m.tier1_false_gallery_writes, g_m.tier1_impostors_revoked,
        g_m.tier2_scenarios, g_m.tier2_recovered_1probe, g_m.tier2_max_recovery_probes,
        g_m.tier3_split_impostor_enroll_cases, g_m.tier3_split_impostor_enroll_rejected,
        g_m.tier3_split_impostor_shadow_cases, g_m.tier3_split_impostor_shadow_rejected,
        g_m.tier3_genuine_same_tmpl_cases, g_m.tier3_genuine_same_tmpl_accepted
    );
    fclose(fp);
}

int main(int argc, char **argv) {
    memset(&g_m, 0, sizeof(g_m));
    const char *json_out = NULL;
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--json-out") == 0) {
            json_out = argv[i + 1];
        }
    }

    printf("=== Track 5 Host Verification Suite (%s) ===\n", T5_FSM_NAME);
    test_suite1_vault_auto_migrate_matrix();
    test_suite2_fault_injection_and_tsan_concurrency();
    test_suite3_tier1_and_tier2_fsm_matrix();
    test_suite4_tier3_same_template_dual_gate();

    if (json_out) {
        write_metrics_json(json_out);
    }
    printf("=== ALL TRACK 5 VIP VAULT-MIGRATE & 3-TIER GATE TESTS PASSED 100%% ===\n");
    return 0;
}
